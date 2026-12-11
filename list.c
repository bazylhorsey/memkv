/*
 * list.c - lists: elements in order, pushed and popped at either end.
 *
 * A list is a doubly linked list of nodes, an allocation each, with a small
 * header (KVList) in the key's entry: a push or a pop at either end is O(1),
 * and lrange walks from the nearer end to its first position. As with sorted
 * sets, everything is done under the key's lock in the index (exclusive to
 * change the list, shared to read it), a list has no size limit but
 * memkv.max_memory, and the last element popped takes the key with it.
 *
 * With memkv.transactional on, pushes wait for the commit (tx.c), and pops are
 * refused: a pop has to take its element when it runs, so that no other
 * session can take the same one.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include "catalog/pg_type.h"
#include "funcapi.h"
#include "utils/builtins.h"
#include "utils/tuplestore.h"

PG_FUNCTION_INFO_V1(kv_lpush);
PG_FUNCTION_INFO_V1(kv_rpush);
PG_FUNCTION_INFO_V1(kv_lpop);
PG_FUNCTION_INFO_V1(kv_rpop);
PG_FUNCTION_INFO_V1(kv_llen);
PG_FUNCTION_INFO_V1(kv_lrange);
PG_FUNCTION_INFO_V1(kv_lpush_many);
PG_FUNCTION_INFO_V1(kv_rpush_many);
PG_FUNCTION_INFO_V1(kv_lpop_many);
PG_FUNCTION_INFO_V1(kv_rpop_many);
PG_FUNCTION_INFO_V1(kv_lindex);
PG_FUNCTION_INFO_V1(kv_ltrim);

/* A node: this, then the element's bytes. */
typedef struct KVLNode
{
    dsa_pointer prev;               /* toward the head; invalid for the first */
    dsa_pointer next;               /* toward the tail; invalid for the last */
    uint32      len;
} KVLNode;

/* The header in the key's entry (copied in and out: it isn't aligned there). */
typedef struct KVList
{
    uint64      count;
    dsa_pointer head;               /* invalid when empty */
    dsa_pointer tail;
} KVList;

#define LN(p)   ((KVLNode *) dsa_get_address(kv_dsa, (p)))

static inline char *
ln_data(KVLNode *n)
{
    return (char *) n + MAXALIGN(sizeof(KVLNode));
}

static inline Size
ln_size(Size len)
{
    return MAXALIGN(sizeof(KVLNode)) + len;
}

/*
 * A node holding an element, not yet in any list. kv_alloc may evict, so no
 * lock may be held.
 */
dsa_pointer
kv_l_node_new(const char *data, Size len)
{
    dsa_pointer np = kv_alloc(ln_size(len));
    KVLNode    *n = LN(np);

    n->prev = InvalidDsaPointer;
    n->next = InvalidDsaPointer;
    n->len = (uint32) len;
    memcpy(ln_data(n), data, len);
    return np;
}

/* Give back a node that isn't in a list. */
void
kv_l_node_free(dsa_pointer np)
{
    kv_free(np, ln_size(LN(np)->len));
}

/* Give back every node of a list (its entry's value), for kv_blob_free. */
void
kv_l_free(const char *value)
{
    KVList      l;
    dsa_pointer p;

    memcpy(&l, value, sizeof(KVList));
    p = l.head;
    while (DsaPointerIsValid(p))
    {
        KVLNode    *n = LN(p);
        dsa_pointer next = n->next;

        kv_free(p, ln_size(n->len));
        p = next;
    }
}

/* ---------------------------------------------------------------------
 * Getting at a list
 * ---------------------------------------------------------------------
 */

/*
 * Lock a key's live list and copy its header out; NULL (with nothing locked)
 * if the key is missing or expired. Another kind of value is an error.
 */
static KVEntry *
kv_l_open(const KVKey *key, bool exclusive, KVList *l)
{
    KVEntry    *e = kv_find(key, exclusive);

    if (e == NULL)
        return NULL;
    if (kv_expired(e, GetCurrentTimestamp()))
    {
        kvh_release_lock(kv_index, e);
        if (exclusive)
            kv_remove_expired(key);
        return NULL;
    }
    if (e->type != KV_LIST)
    {
        kvh_release_lock(kv_index, e);
        kv_wrongtype();
    }
    memcpy(l, kv_entry_value(e), sizeof(KVList));
    return e;
}

/* Write a changed header back, and note the change. */
static void
kv_l_save(KVEntry *e, const KVList *l)
{
    memcpy(kv_entry_value(e), l, sizeof(KVList));
    e->version = kv_next_version();
    kv_touch(e, GetCurrentTimestamp());
}

/*
 * Make the key a new, empty list, unless it is one already (then do nothing),
 * with no lock held on return. The header is allocated before the key is
 * locked, so this may evict. Only kv_l_push_one makes one, and it locks the
 * key again straight after to put its element in: readers and pops can see
 * the empty list in between.
 */
static void
kv_l_create(const KVKey *key)
{
    Size        blen = KV_BLOB_LEN(key, sizeof(KVList));
    dsa_pointer blob = kv_alloc_blob(key, sizeof(KVList));
    KVList      l = {0, InvalidDsaPointer, InvalidDsaPointer};
    KVEntry    *e;
    bool        found;
    TimestampTz now;

    memcpy((char *) dsa_get_address(kv_dsa, blob) + KV_KEY_PREFIX + key->len,
           &l, sizeof(l));
    e = kv_insert(key, blob, blen, &found);     /* frees blob if it fails */
    now = GetCurrentTimestamp();
    if (found && !kv_expired(e, now))
    {
        /* someone else made the key meanwhile */
        bool        list = (e->type == KV_LIST);

        kvh_release_lock(kv_index, e);
        kv_free(blob, blen);
        if (!list)
            kv_wrongtype();
        return;
    }
    {
        KVBlob      old = kv_store(e, found, blob, key, sizeof(KVList), sizeof(KVList),
                                   KV_LIST, KV_FMT_TEXT, now);

        e->expires_at = KV_NEVER;
        kvh_release_lock(kv_index, e);
        kv_blob_free(old);
    }
}

/* Delete a key whose list has just become empty (still locked; released). */
static void
kv_l_drop(KVEntry *e)
{
    KVBlob      val = kv_entry_blob(e);

    kvh_delete_entry(kv_index, e);  /* also releases the lock */
    kv_blob_free(val);
}

/* ---------------------------------------------------------------------
 * Writes, straight to the store
 * ---------------------------------------------------------------------
 */

/*
 * Push one element at the head (left) or the tail; returns the list's length
 * after. The node is allocated, and may evict, before the key is locked, or
 * is prealloc, made by kv_l_node_new; either way it is this function's, and
 * an error gives it back.
 */
int64
kv_l_push_one(const KVKey *key, bool left, const char *data, Size len,
              dsa_pointer prealloc)
{
    volatile dsa_pointer np = prealloc;
    volatile bool linked = false;
    int64       count = 0;

    PG_TRY();
    {
        KVLNode    *n;

        if (!DsaPointerIsValid(np))
            np = kv_l_node_new(data, len);

        for (;;)
        {
            KVList      l;
            KVEntry    *e = kv_l_open(key, true, &l);

            if (e == NULL)
            {
                kv_l_create(key);
                continue;
            }
            n = LN(np);
            if (l.count == 0)
                l.head = l.tail = np;
            else if (left)
            {
                n->next = l.head;
                LN(l.head)->prev = np;
                l.head = np;
            }
            else
            {
                n->prev = l.tail;
                LN(l.tail)->next = np;
                l.tail = np;
            }
            l.count++;
            kv_l_save(e, &l);
            linked = true;
            count = (int64) l.count;
            kvh_release_lock(kv_index, e);
            break;
        }
    }
    PG_CATCH();
    {
        LWLockReleaseAll();
        if (DsaPointerIsValid(np) && !linked)
            kv_l_node_free(np);
        PG_RE_THROW();
    }
    PG_END_TRY();
    return count;
}

/* Pop the element at the head (left) or the tail; NULL if there is none. */
static text *
kv_l_pop_one(const KVKey *key, bool left)
{
    KVList      l;
    KVEntry    *e = kv_l_open(key, true, &l);
    dsa_pointer np;
    KVLNode    *n;
    text       *result;
    Size        nsize;

    if (e == NULL)
        return NULL;
    if (l.count == 0)
    {
        /* a push made the list and is about to put its element in */
        kvh_release_lock(kv_index, e);
        return NULL;
    }
    np = left ? l.head : l.tail;
    n = LN(np);
    nsize = ln_size(n->len);
    result = cstring_to_text_with_len(ln_data(n), (int) n->len);
    if (left)
    {
        l.head = n->next;
        if (DsaPointerIsValid(l.head))
            LN(l.head)->prev = InvalidDsaPointer;
    }
    else
    {
        l.tail = n->prev;
        if (DsaPointerIsValid(l.tail))
            LN(l.tail)->next = InvalidDsaPointer;
    }
    l.count--;
    if (l.count == 0)
        l.head = l.tail = InvalidDsaPointer;
    kv_l_save(e, &l);
    if (l.count == 0)
        kv_l_drop(e);
    else
        kvh_release_lock(kv_index, e);
    kv_free(np, nsize);
    return result;
}

/* The length of a key's list in the store; 0 if missing. */
int64
kv_l_len(const KVKey *key)
{
    KVList      l;
    KVEntry    *e = kv_l_open(key, false, &l);

    if (e == NULL)
        return 0;
    kvh_release_lock(kv_index, e);
    return (int64) l.count;
}

/* ---------------------------------------------------------------------
 * SQL
 * ---------------------------------------------------------------------
 */

static Datum
kv_push_common(FunctionCallInfo fcinfo, bool left)
{
    KVKey       key;
    text       *elem = PG_GETARG_TEXT_PP(1);

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_enabled())
        PG_RETURN_INT64(kv_tx_lpush(&key, left, VARDATA_ANY(elem),
                                    VARSIZE_ANY_EXHDR(elem)));
    PG_RETURN_INT64(kv_l_push_one(&key, left, VARDATA_ANY(elem),
                                  VARSIZE_ANY_EXHDR(elem), InvalidDsaPointer));
}

/* lpush(key, element) -> the list's length after */
Datum
kv_lpush(PG_FUNCTION_ARGS)
{
    return kv_push_common(fcinfo, true);
}

/* rpush(key, element) -> the list's length after */
Datum
kv_rpush(PG_FUNCTION_ARGS)
{
    return kv_push_common(fcinfo, false);
}

static Datum
kv_pop_common(FunctionCallInfo fcinfo, bool left)
{
    KVKey       key;
    text       *result;

    if (kv_tx_enabled())
        kv_refuse_in_tx("pop from a list");
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    result = kv_l_pop_one(&key, left);
    if (result == NULL)
    {
        kv_count_miss();
        PG_RETURN_NULL();
    }
    kv_count_hit();
    PG_RETURN_TEXT_P(result);
}

/* lpop(key) -> the first element, taken; NULL if the list is empty */
Datum
kv_lpop(PG_FUNCTION_ARGS)
{
    return kv_pop_common(fcinfo, true);
}

/* rpop(key) -> the last element, taken; NULL if the list is empty */
Datum
kv_rpop(PG_FUNCTION_ARGS)
{
    return kv_pop_common(fcinfo, false);
}

/* llen(key) -> how many elements, 0 if missing */
Datum
kv_llen(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       n;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (kv_tx_lcount(&key, &n))
        PG_RETURN_INT64(n);
    PG_RETURN_INT64(kv_l_len(&key));
}

static void
kv_l_emit(ReturnSetInfo *rsinfo, int64 pos, const char *data, Size len)
{
    Datum       values[2];
    bool        nulls[2] = {false, false};

    values[0] = Int64GetDatum(pos);
    values[1] = PointerGetDatum(cstring_to_text_with_len(data, (int) len));
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

/*
 * Emit the store list's elements at positions from..to (0-based, within the
 * list), numbered from base + from. l is locked.
 */
static void
kv_l_emit_range(ReturnSetInfo *rsinfo, const KVList *l, int64 from, int64 to,
                int64 base)
{
    dsa_pointer p;
    int64       i;

    if (from > to)
        return;
    /* walk to from, from the nearer end */
    if (from <= (int64) l->count - 1 - from)
        for (p = l->head, i = 0; i < from; i++)
            p = LN(p)->next;
    else
        for (p = l->tail, i = (int64) l->count - 1; i > from; i--)
            p = LN(p)->prev;
    for (i = from; i <= to && DsaPointerIsValid(p); i++, p = LN(p)->next)
        kv_l_emit(rsinfo, base + i, ln_data(LN(p)), LN(p)->len);
}

/*
 * lrange(key, start, stop) -> SETOF (pos, element): elements by position,
 * 0-based and inclusive at both ends, negative counting from the end (-1 is
 * the last), as Valkey's LRANGE.
 */
Datum
kv_lrange(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    int64       start = PG_GETARG_INT64(1);
    int64       stop = PG_GETARG_INT64(2);
    KVLView     view;
    KVList      l = {0, InvalidDsaPointer, InvalidDsaPointer};
    KVEntry    *e = NULL;
    bool        tx;
    int64       mid;
    int64       count;
    int64       r;

    InitMaterializedSRF(fcinfo, 0);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    tx = kv_tx_llookup(&key, &view);
    if (!tx)
    {
        view.store = true;
        view.nleft = view.nright = 0;
    }
    if (view.store)
        e = kv_l_open(&key, false, &l);
    mid = (int64) l.count;
    count = view.nleft + mid + view.nright;
    if (start < 0)
        start += count;
    if (stop < 0)
        stop += count;
    start = Max(start, 0);
    stop = Min(stop, count - 1);

    /* the transaction's pushes at the head, then the store's list, then the tail's */
    for (r = start; r <= stop && r < view.nleft; r++)
        kv_l_emit(rsinfo, r, view.left[r].data, view.left[r].len);
    if (e != NULL)
    {
        kv_l_emit_range(rsinfo, &l, Max(start - view.nleft, 0),
                        Min(stop - view.nleft, mid - 1), view.nleft);
        kv_touch(e, GetCurrentTimestamp());
        kvh_release_lock(kv_index, e);
    }
    for (r = Max(start, view.nleft + mid); r <= stop; r++)
    {
        KVLItem    *it = &view.right[r - view.nleft - mid];

        kv_l_emit(rsinfo, r, it->data, it->len);
    }
    return (Datum) 0;
}

/* lpush/rpush(key, elements text[]) -> the list's length after all of them */
static Datum
kv_push_many_common(FunctionCallInfo fcinfo, bool left)
{
    KVKey       key;
    Datum      *elems;
    int         n = kv_varlena_array(PG_GETARG_ARRAYTYPE_P(1), "elements", TEXTOID, &elems);
    int64       len = 0;
    int         i;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    for (i = 0; i < n; i++)
    {
        text       *elem = DatumGetTextPP(elems[i]);

        if (kv_tx_enabled())
            len = kv_tx_lpush(&key, left, VARDATA_ANY(elem), VARSIZE_ANY_EXHDR(elem));
        else
            len = kv_l_push_one(&key, left, VARDATA_ANY(elem), VARSIZE_ANY_EXHDR(elem),
                                InvalidDsaPointer);
    }
    if (n == 0 && !kv_tx_lcount(&key, &len))
        len = kv_l_len(&key);
    PG_RETURN_INT64(len);
}

/* As Valkey's LPUSH with several elements: the last one given ends up first. */
Datum
kv_lpush_many(PG_FUNCTION_ARGS)
{
    return kv_push_many_common(fcinfo, true);
}

Datum
kv_rpush_many(PG_FUNCTION_ARGS)
{
    return kv_push_many_common(fcinfo, false);
}

/* Free count nodes that have left a list, from first on (toward the tail if forward). */
static void
kv_l_free_chain(dsa_pointer first, int64 count, bool forward)
{
    dsa_pointer p = first;
    int64       i;

    for (i = 0; i < count; i++)
    {
        KVLNode    *n = LN(p);
        dsa_pointer next = forward ? n->next : n->prev;

        kv_free(p, ln_size(n->len));
        p = next;
    }
}

/*
 * lpop/rpop(key, count) -> SETOF element: up to count elements taken from the
 * head (the tail), in the order a pop at a time would take them
 */
static Datum
kv_pop_many_common(FunctionCallInfo fcinfo, bool left)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    KVKey       key;
    int64       count = PG_GETARG_INT64(1);
    KVList      l;
    KVEntry    *e;
    text      **taken;
    dsa_pointer first;
    dsa_pointer p;
    int64       k;
    int64       i;

    if (count < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv count cannot be negative")));
    if (kv_tx_enabled())
        kv_refuse_in_tx("pop from a list");
    InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC);
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    e = kv_l_open(&key, true, &l);
    if (e == NULL)
    {
        kv_count_miss();
        return (Datum) 0;
    }

    /* copy the elements out first: after that nothing can fail */
    k = Min(count, (int64) l.count);
    taken = palloc(sizeof(text *) * Max(k, 1));
    first = left ? l.head : l.tail;
    for (i = 0, p = first; i < k; i++)
    {
        KVLNode    *n = LN(p);

        taken[i] = cstring_to_text_with_len(ln_data(n), (int) n->len);
        p = left ? n->next : n->prev;
    }
    if (k > 0)
    {
        /* p is the first element that stays, if any */
        if (left)
            l.head = p;
        else
            l.tail = p;
        if (!DsaPointerIsValid(p))
            l.head = l.tail = InvalidDsaPointer;
        else if (left)
            LN(p)->prev = InvalidDsaPointer;
        else
            LN(p)->next = InvalidDsaPointer;
        l.count -= (uint64) k;
        kv_l_save(e, &l);
    }
    if (k > 0 && l.count == 0)
        kv_l_drop(e);
    else
        kvh_release_lock(kv_index, e);
    kv_l_free_chain(first, k, left);

    if (k > 0)
        kv_count_hit();
    else
        kv_count_miss();
    for (i = 0; i < k; i++)
    {
        Datum       value = PointerGetDatum(taken[i]);
        bool        isnull = false;

        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, &value, &isnull);
    }
    return (Datum) 0;
}

Datum
kv_lpop_many(PG_FUNCTION_ARGS)
{
    return kv_pop_many_common(fcinfo, true);
}

Datum
kv_rpop_many(PG_FUNCTION_ARGS)
{
    return kv_pop_many_common(fcinfo, false);
}

/*
 * lindex(key, pos) -> the element at a position (0-based, negative from the
 * end), NULL if the list has none there
 */
Datum
kv_lindex(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       pos = PG_GETARG_INT64(1);
    KVLView     view;
    KVList      l = {0, InvalidDsaPointer, InvalidDsaPointer};
    KVEntry    *e = NULL;
    text       *result = NULL;
    int64       mid;
    int64       count;

    kv_key(PG_GETARG_TEXT_PP(0), &key);
    if (!kv_tx_llookup(&key, &view))
    {
        view.store = true;
        view.nleft = view.nright = 0;
    }
    if (view.store)
        e = kv_l_open(&key, false, &l);
    mid = (int64) l.count;
    count = view.nleft + mid + view.nright;
    if (pos < 0)
        pos += count;
    if (pos >= 0 && pos < view.nleft)
        result = cstring_to_text_with_len(view.left[pos].data, (int) view.left[pos].len);
    else if (pos >= view.nleft + mid && pos < count)
    {
        KVLItem    *it = &view.right[pos - view.nleft - mid];

        result = cstring_to_text_with_len(it->data, (int) it->len);
    }
    else if (pos >= view.nleft && pos < view.nleft + mid)
    {
        /* in the store's list: walk from the nearer end */
        int64       at = pos - view.nleft;
        dsa_pointer p;
        int64       i;

        if (at <= mid - 1 - at)
            for (p = l.head, i = 0; i < at; i++)
                p = LN(p)->next;
        else
            for (p = l.tail, i = mid - 1; i > at; i--)
                p = LN(p)->prev;
        result = cstring_to_text_with_len(ln_data(LN(p)), (int) LN(p)->len);
    }
    if (e != NULL)
    {
        kv_touch(e, GetCurrentTimestamp());
        kvh_release_lock(kv_index, e);
    }
    if (result == NULL)
    {
        kv_count_miss();
        PG_RETURN_NULL();
    }
    kv_count_hit();
    PG_RETURN_TEXT_P(result);
}

/*
 * ltrim(key, start, stop) -> how many elements went: all but those at
 * positions start..stop, counted as lrange counts them. Trimming everything
 * away deletes the key. It acts on the list as it is when it runs, so like a
 * pop it is refused with memkv.transactional on.
 */
Datum
kv_ltrim(PG_FUNCTION_ARGS)
{
    KVKey       key;
    int64       start = PG_GETARG_INT64(1);
    int64       stop = PG_GETARG_INT64(2);
    KVList      l;
    KVEntry    *e;
    int64       count;
    int64       nhead;
    int64       ntail;
    dsa_pointer oldhead;
    dsa_pointer oldtail;
    dsa_pointer p;
    int64       i;

    if (kv_tx_enabled())
        kv_refuse_in_tx("trim a list");
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    e = kv_l_open(&key, true, &l);
    if (e == NULL)
        PG_RETURN_INT64(0);
    count = (int64) l.count;
    if (start < 0)
        start += count;
    if (stop < 0)
        stop += count;
    start = Max(start, 0);
    stop = Min(stop, count - 1);
    if (count == 0)
    {
        /* a push made the list and is about to put its element in */
        kvh_release_lock(kv_index, e);
        PG_RETURN_INT64(0);
    }
    if (start > stop)
    {
        kv_l_drop(e);                   /* nothing is kept: the key goes */
        PG_RETURN_INT64(count);
    }

    nhead = start;
    ntail = count - 1 - stop;
    oldhead = l.head;
    oldtail = l.tail;
    if (nhead > 0)
    {
        for (p = l.head, i = 0; i < nhead; i++)
            p = LN(p)->next;
        l.head = p;
        LN(p)->prev = InvalidDsaPointer;
    }
    if (ntail > 0)
    {
        for (p = l.tail, i = 0; i < ntail; i++)
            p = LN(p)->prev;
        l.tail = p;
        LN(p)->next = InvalidDsaPointer;
    }
    if (nhead + ntail > 0)
    {
        l.count -= (uint64) (nhead + ntail);
        kv_l_save(e, &l);
    }
    kvh_release_lock(kv_index, e);
    kv_l_free_chain(oldhead, nhead, true);
    kv_l_free_chain(oldtail, ntail, false);
    PG_RETURN_INT64(nhead + ntail);
}

/* ---------------------------------------------------------------------
 * verify()
 * ---------------------------------------------------------------------
 */

/*
 * Check one list: its links both ways, its count and its ends. Reports each
 * problem through report, and every node through node.
 */
void
kv_l_verify(const char *value, Size len,
            void (*report) (void *arg, const char *problem), void *arg,
            void (*node) (void *arg, dsa_pointer p), void *nodearg)
{
    KVList      l;
    dsa_pointer p;
    dsa_pointer prev = InvalidDsaPointer;
    uint64      n = 0;

    if (len != sizeof(KVList))
    {
        report(arg, "a list's header is the wrong size");
        return;
    }
    memcpy(&l, value, sizeof(l));
    if (l.count == 0 || !DsaPointerIsValid(l.head) || !DsaPointerIsValid(l.tail))
    {
        report(arg, "a list is empty");
        return;
    }
    for (p = l.head; DsaPointerIsValid(p); p = LN(p)->next)
    {
        if (++n > l.count)
        {
            report(arg, "a list has more elements than it counts");
            return;
        }
        node(nodearg, p);
        if (LN(p)->prev != prev)
            report(arg, "a list node's link back is wrong");
        prev = p;
    }
    if (n != l.count)
        report(arg, "a list's count is wrong");
    if (l.tail != prev)
        report(arg, "a list's tail is wrong");
}

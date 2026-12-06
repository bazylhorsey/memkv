/*
 * tx.c - writes that commit with the transaction (memkv.transactional).
 *
 * With memkv.transactional on, a write doesn't touch the store. It is recorded
 * in this backend, and the transaction's writes are applied when it commits,
 * in the order they were made, each under its key's lock, so an incr adds to
 * whatever the value is by then. If the transaction rolls back they are
 * dropped, and so are a savepoint's when it is rolled back to (or a PL/pgSQL
 * block's when it catches an error): other sessions never see a write from a
 * transaction that didn't commit.
 *
 * Reads in the same transaction see its own writes: a key with writes pending
 * reads as the store's value with those writes replayed on top. A write's
 * return value (whether nx set the key, what incr came to) is worked out the
 * same way, against what the transaction sees when it makes it.
 *
 * Errors. A write's own errors (the wrong kind of value, an integer that
 * would overflow) are raised when it is made, against what the transaction
 * sees. Memory for each set's value and each pushed list element is
 * allocated before the commit, while the transaction can still fail, so
 * "memkv is full" aborts it with nothing applied. What can still go wrong at commit, because another session changed
 * a key in between (made a counter a hash, say) or because the store is full
 * with nothing it may evict, can't fail a transaction that has committed: the
 * write is skipped with a WARNING, and a set that can't be applied deletes the
 * key instead, so that it never keeps a value the transaction replaced.
 *
 * Writes are applied one key at a time, so another session can see some of a
 * transaction's writes a moment before others. PREPARE TRANSACTION with writes
 * pending is refused: they live in this backend.
 *
 * Cost. A key's view is kept between writes (KVPending.c), together
 * with what in the store it was worked out from, so a write replays nothing
 * while the store's value stays as it was; for a set, a sorted set or a list
 * that means while it stays one, whatever is added to it, since a view holds
 * only its kind. A write to a member of a set or sorted set looks only at the
 * transaction's writes to that member (kv_tx_members) and at the ones that
 * empty the key or take a range of scores. Increments of a counter, and its
 * expiry, are folded into one write each (kv_tx_merge), so a counter that
 * other sessions keep changing is cheap to replay too. A per-row trigger that
 * writes the same key for every row costs the same for each row.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include <math.h>

#include "access/xact.h"
#include "common/hashfn.h"
#include "common/int.h"
#include "utils/float.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"

bool        kv_transactional = false;

typedef enum KVOpKind
{
    KV_OP_SET,
    KV_OP_DEL,
    KV_OP_INCR,
    KV_OP_EXPIRE,
    KV_OP_PERSIST,
    KV_OP_HSET,
    KV_OP_HDEL,
    KV_OP_HINCR,
    KV_OP_ZADD,                     /* zadd, zincrby, sadd (cond: KV_Z_ flags) */
    KV_OP_ZREM,                     /* zrem, srem */
    KV_OP_ZREMRANGE,                /* by score: score..score2 */
    KV_OP_LPUSH,
    KV_OP_RPUSH
} KVOpKind;

typedef struct KVPending KVPending;

/* One write, waiting for the commit. */
typedef struct KVOp
{
    KVOpKind    kind;
    uint8       fmt;                /* SET: KVFormat */
    uint8       cond;               /* SET: KVSetCond */
    uint8       vtype;              /* Z*: KV_ZSET or KV_SET; pushes: KV_LIST */
    SubTransactionId subid;         /* made in this subtransaction */
    KVPending  *pk;                 /* the key */
    int         prev;               /* the key's previous write, or -1 */
    char       *data;               /* SET: the value; H*: the field */
    Size        len;
    char       *data2;              /* HSET: the value */
    Size        len2;
    int64       amount;             /* INCR, HINCR */
    double      score;              /* ZADD; ZREMRANGE: min */
    double      score2;             /* ZREMRANGE: max */
    TimestampTz at;                 /* SET: expiry; EXPIRE: the new one */
    dsa_pointer prealloc;           /* SET, pushes: its allocation, made before commit */
    uint64      mhash;              /* ZADD, ZREM, H*: the member's or field's hash */
    int         mprev;              /* ZADD, ZREM, H*: the previous write naming it, or -1 */
    int         rprev;              /* SET, DEL, ZREMRANGE: the previous of those, or -1 */
    bool        zleaves;            /* ZADD, ZREM: leaves the member in the set, for sure */
} KVOp;

/* What a key's view was worked out from: the store's value, as far as it matters. */
typedef struct KVBaseId
{
    bool        exists;
    uint8       type;
    TimestampTz expires_at;
    uint64      version;            /* strings and hashes only: see kv_tx_identify */
} KVBaseId;

/*
 * A key's view, kept: its writes up to last replayed onto the store's value
 * that base identifies. For a list, also how many elements the transaction
 * has pushed at each end since the list was made, and whether the store's
 * list is under them.
 */
typedef struct KVTxCache
{
    bool        valid;
    int         last;
    KVBaseId    base;
    KVView      view;
    bool        store;
    int64       nl;
    int64       nr;
} KVTxCache;

/* A key with writes pending. The hash table is keyed by its 128-bit hash. */
struct KVPending
{
    KVHash      hash;               /* hash key: must be first */
    Oid         dboid;
    char       *key;
    Size        klen;
    int         last;               /* its latest write, or -1 */
    int         rlast;              /* its latest SET, DEL or ZREMRANGE, or -1 */

    /*
     * The key as this transaction sees it (kv_tx_view), its data in buf; and
     * the view from one other store value, kept only while it holds no data
     * (a set's or a list's), so that a store value that comes and goes (a
     * queue that others empty) doesn't make every write replay.
     */
    KVTxCache   c;
    char       *buf;
    Size        cap;
    KVTxCache   alt;

    /*
     * Sets: of the members the transaction's writes name since the key was
     * last set or deleted (zreset, the write's index, or -1), how many the
     * writes leave in the set for sure (zpresent) and how many they may leave
     * out (zabsent); zrange, the latest zremrange. kv_tx_settle uses them to
     * tell without counting that a set isn't empty. Worked out again after a
     * rollback (zcounted).
     */
    bool        zcounted;
    int         zreset;
    int         zrange;
    int64       zpresent;
    int64       zabsent;
};

/*
 * kv_tx_members: the latest write naming each member of a set or field of a
 * hash, by key and the member's hash
 */
typedef struct KVMemberKey
{
    KVHash      key;
    uint64      mhash;
} KVMemberKey;

typedef struct KVMemberLast
{
    KVMemberKey k;                  /* hash key: must be first */
    int         last;               /* the latest ZADD, ZREM or H*, or -1 */
} KVMemberLast;

static inline bool
kv_tx_hash_write(KVOpKind kind)
{
    return kind == KV_OP_HSET || kind == KV_OP_HDEL || kind == KV_OP_HINCR;
}

/* Is the write one that names a member or a field (indexed in kv_tx_members)? */
static inline bool
kv_tx_names_member(KVOpKind kind)
{
    return kind == KV_OP_ZADD || kind == KV_OP_ZREM || kv_tx_hash_write(kind);
}

/* Does the write name this member (or field)? */
static inline bool
kv_tx_same_member(const KVOp *op, const char *m, Size mlen)
{
    return op->len == mlen && memcmp(op->data, m, mlen) == 0;
}

/* The transaction's writes. All of it is in kv_tx_cxt, under TopTransactionContext. */
static MemoryContext kv_tx_cxt = NULL;
static HTAB *kv_tx_keys = NULL;
static HTAB *kv_tx_members = NULL;
static KVOp *kv_tx_ops = NULL;
static int  kv_tx_nops = 0;
static int  kv_tx_cap = 0;
static bool kv_tx_applying = false; /* at commit: writes go to the store */

static void kv_tx_xact_callback(XactEvent event, void *arg);
static void kv_tx_zmaterialize(KVPending *pk, const KVKey *key, KVType type,
                               KVZView *view, int upto);
static void kv_tx_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                                   SubTransactionId parentSubid, void *arg);

/* Called from _PG_init. */
void
kv_tx_init(void)
{
    RegisterXactCallback(kv_tx_xact_callback, NULL);
    RegisterSubXactCallback(kv_tx_subxact_callback, NULL);
}

/* Should a write made now wait for the commit? */
bool
kv_tx_enabled(void)
{
    return kv_transactional && !kv_tx_applying && IsTransactionState();
}

static void
kv_tx_forget(void)
{
    /* the memory goes with TopTransactionContext */
    kv_tx_cxt = NULL;
    kv_tx_keys = NULL;
    kv_tx_members = NULL;
    kv_tx_ops = NULL;
    kv_tx_nops = 0;
    kv_tx_cap = 0;
}

/* The pending state of a key, made if create; NULL if none. */
static KVPending *
kv_tx_key(const KVKey *key, bool create)
{
    KVPending  *pk;
    bool        found;

    if (kv_tx_keys == NULL)
    {
        HASHCTL     ctl;

        if (!create)
            return NULL;
        kv_tx_cxt = AllocSetContextCreate(TopTransactionContext,
                                          "memkv transactional writes",
                                          ALLOCSET_DEFAULT_SIZES);
        ctl.keysize = sizeof(KVHash);
        ctl.entrysize = sizeof(KVPending);
        ctl.hcxt = kv_tx_cxt;
        kv_tx_keys = hash_create("memkv pending keys", 64, &ctl,
                                 HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
    }
    pk = hash_search(kv_tx_keys, &key->hash, create ? HASH_ENTER : HASH_FIND,
                     &found);
    if (pk == NULL)
        return NULL;
    if (!found)
    {
        pk->dboid = key->dboid;
        pk->key = MemoryContextAlloc(kv_tx_cxt, Max(key->len, 1));
        memcpy(pk->key, key->data, key->len);
        pk->klen = key->len;
        pk->last = -1;
        pk->rlast = -1;
        pk->c.valid = false;
        pk->alt.valid = false;
        pk->buf = NULL;
        pk->cap = 0;
        pk->zcounted = true;
        pk->zreset = -1;
        pk->zrange = -1;
        pk->zpresent = 0;
        pk->zabsent = 0;
    }
    else if (pk->dboid != key->dboid || pk->klen != key->len ||
             memcmp(pk->key, key->data, key->len) != 0)
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("memkv key hash collision"),
                 errhint("Another key has the same 128-bit hash. "
                         "Use a different key.")));
    return pk;
}

static void
kv_tx_keyof(const KVPending *pk, KVKey *key)
{
    key->hash = pk->hash;
    key->dboid = pk->dboid;
    key->data = pk->key;
    key->len = pk->klen;
}

/* Append a write for the commit. */
static KVOp *
kv_tx_add(KVPending *pk, KVOpKind kind)
{
    KVOp       *op;

    if (kv_tx_nops == kv_tx_cap)
    {
        kv_tx_cap = kv_tx_cap ? kv_tx_cap * 2 : 64;
        kv_tx_ops = kv_tx_ops ?
            repalloc(kv_tx_ops, sizeof(KVOp) * kv_tx_cap) :
            MemoryContextAlloc(kv_tx_cxt, sizeof(KVOp) * kv_tx_cap);
    }
    op = &kv_tx_ops[kv_tx_nops];
    memset(op, 0, sizeof(KVOp));
    op->kind = kind;
    op->subid = GetCurrentSubTransactionId();
    op->pk = pk;
    op->prev = pk->last;
    op->prealloc = InvalidDsaPointer;
    op->mprev = -1;
    op->rprev = -1;
    pk->last = kv_tx_nops++;
    return op;
}

static char *
kv_tx_copy(const char *data, Size len)
{
    char       *p = MemoryContextAlloc(kv_tx_cxt, Max(len, 1));

    memcpy(p, data, len);
    return p;
}

/* A key's pending writes, oldest first, as indexes into kv_tx_ops. */
static int *
kv_tx_chain(KVPending *pk, int *n)
{
    int        *chain;
    int         i;
    int         k;

    *n = 0;
    for (i = pk->last; i >= 0; i = kv_tx_ops[i].prev)
        (*n)++;
    chain = palloc(sizeof(int) * Max(*n, 1));
    k = *n;
    for (i = pk->last; i >= 0; i = kv_tx_ops[i].prev)
        chain[--k] = i;
    return chain;
}

static uint64
kv_tx_mhash(const char *m, Size mlen)
{
    return hash_bytes_extended((const unsigned char *) m, (int) mlen, 0);
}

/* The latest write to a member of the key's set, made if create; NULL if none. */
static KVMemberLast *
kv_tx_member(const KVPending *pk, uint64 mhash, bool create)
{
    KVMemberKey mk;
    KVMemberLast *ml;
    bool        found;

    if (kv_tx_members == NULL)
    {
        HASHCTL     ctl;

        if (!create)
            return NULL;
        ctl.keysize = sizeof(KVMemberKey);
        ctl.entrysize = sizeof(KVMemberLast);
        ctl.hcxt = kv_tx_cxt;
        kv_tx_members = hash_create("memkv pending set members", 256, &ctl,
                                    HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
    }
    memset(&mk, 0, sizeof(mk));
    mk.key = pk->hash;
    mk.mhash = mhash;
    ml = hash_search(kv_tx_members, &mk, create ? HASH_ENTER : HASH_FIND, &found);
    if (ml != NULL && !found)
        ml->last = -1;
    return ml;
}

/* ---------------------------------------------------------------------
 * What the transaction sees of a key
 * ---------------------------------------------------------------------
 */

/*
 * What a view of an entry depends on: whether it is there, its kind and its
 * expiry, and for a string or a hash the value itself (its version). A view
 * of a set, a sorted set or a list holds only its kind, so writes to the
 * store's set don't change the view.
 */
static inline void
kv_tx_identify(const KVEntry *e, KVBaseId *id)
{
    id->exists = true;
    id->type = e->type;
    id->expires_at = e->expires_at;
    id->version = (e->type == KV_STRING || e->type == KV_HASH) ? e->version : 0;
}

static inline bool
kv_tx_same_base(const KVBaseId *a, const KVBaseId *b)
{
    if (a->exists != b->exists)
        return false;
    return !a->exists ||
        (a->type == b->type && a->expires_at == b->expires_at && a->version == b->version);
}

/*
 * The store's live value of a key, copied out (only its kind, for a set, a
 * sorted set or a list), and what identifies it.
 */
static void
kv_tx_base(const KVKey *key, KVView *v, KVBaseId *id)
{
    KVEntry    *e = kv_find(key, false);

    memset(v, 0, sizeof(KVView));
    memset(id, 0, sizeof(KVBaseId));
    if (e == NULL)
        return;
    if (kv_expired(e, GetCurrentTimestamp()))
    {
        kvh_release_lock(kv_index, e);
        return;
    }
    kv_tx_identify(e, id);
    v->exists = true;
    v->type = e->type;
    v->fmt = e->fmt;
    v->expires_at = e->expires_at;
    if (e->type == KV_STRING || e->type == KV_HASH)
    {
        v->len = e->len;
        v->data = palloc(Max(e->len, 1));
        memcpy(v->data, kv_entry_value(e), e->len);
    }
    kvh_release_lock(kv_index, e);
}

/* What identifies the store's live value of a key now. */
static void
kv_tx_probe(const KVKey *key, KVBaseId *id)
{
    KVEntry    *e = kv_find(key, false);

    memset(id, 0, sizeof(KVBaseId));
    if (e == NULL)
        return;
    if (!kv_expired(e, GetCurrentTimestamp()))
        kv_tx_identify(e, id);
    kvh_release_lock(kv_index, e);
}

pg_noreturn static void
kv_tx_not_int(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
             errmsg("memkv value is not an integer")));
}

pg_noreturn static void
kv_tx_overflow(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
             errmsg("memkv increment would overflow")));
}

/*
 * Apply one write to a view of its key. A write that can't be applied (the
 * wrong kind of value, say) raises its error when strict, and otherwise leaves
 * the view alone and returns false, which is how a replay skips a write that
 * a concurrent change has made impossible. *ok and *num are the write's
 * result: whether it did anything, and an incr's new value.
 */
static bool
kv_tx_apply_view(KVView *v, const KVOp *op, bool strict, bool *ok, int64 *num)
{
    *ok = true;
    switch (op->kind)
    {
        case KV_OP_SET:
            if ((op->cond == KV_SET_NX && v->exists) ||
                (op->cond == KV_SET_XX && !v->exists))
            {
                *ok = false;
                return true;
            }
            v->exists = true;
            v->type = KV_STRING;
            v->fmt = op->fmt;
            v->data = op->data;
            v->len = op->len;
            v->expires_at = op->at;
            v->maybe_empty = false;
            return true;

        case KV_OP_DEL:
            *ok = v->exists;
            v->exists = false;
            v->maybe_empty = false;
            return true;

        case KV_OP_INCR:
            {
                int64       cur = 0;
                int64       result;
                char        digits[KV_INT_BUF];
                Size        dlen;

                if (v->exists)
                {
                    if (v->type != KV_STRING || v->fmt == KV_FMT_JSONB)
                    {
                        if (strict)
                            kv_wrongtype();
                        return false;
                    }
                    if (!kv_parse_int64(v->data, v->len, &cur))
                    {
                        if (strict)
                            kv_tx_not_int();
                        return false;
                    }
                }
                if (pg_add_s64_overflow(cur, op->amount, &result))
                {
                    if (strict)
                        kv_tx_overflow();
                    return false;
                }
                dlen = pg_lltoa(result, digits);
                if (!v->exists)
                {
                    v->exists = true;
                    v->expires_at = KV_NEVER;
                }
                v->type = KV_STRING;
                v->fmt = KV_FMT_TEXT;
                v->data = pstrdup(digits);
                v->len = dlen;
                v->maybe_empty = false;
                *num = result;
                return true;
            }

        case KV_OP_EXPIRE:
            *ok = v->exists;
            if (v->exists)
                v->expires_at = op->at;
            return true;

        case KV_OP_PERSIST:
            *ok = v->exists && v->expires_at != KV_NEVER;
            if (v->exists)
                v->expires_at = KV_NEVER;
            return true;

        case KV_OP_ZADD:
        case KV_OP_ZREM:
        case KV_OP_ZREMRANGE:
        case KV_OP_LPUSH:
        case KV_OP_RPUSH:
            /*
             * This view doesn't hold a set's members or a list's elements
             * (kv_tx_zlookup and kv_tx_llookup do): only that the key is one.
             * A set it removes members from may become empty, and so go with
             * its last member, which the view can't tell: it notes that the
             * set may be empty, and kv_tx_settle counts when it matters.
             */
            if (v->exists && v->type != op->vtype)
            {
                if (strict)
                    kv_wrongtype();
                return false;
            }
            if (!v->exists)
            {
                /* a zadd with xx adds nothing to a set that isn't there */
                if (op->kind == KV_OP_ZREM || op->kind == KV_OP_ZREMRANGE ||
                    (op->kind == KV_OP_ZADD && (op->cond & KV_Z_XX)))
                    return true;
                v->exists = true;
                v->type = op->vtype;
                v->expires_at = KV_NEVER;
                v->data = NULL;
                v->len = 0;
                v->maybe_empty = false;
            }
            else if (op->kind == KV_OP_ZREM || op->kind == KV_OP_ZREMRANGE)
                v->maybe_empty = true;
            else if (op->kind == KV_OP_ZADD && !(op->cond & KV_Z_XX))
                v->maybe_empty = false;     /* the member is there now */
            return true;

        case KV_OP_HSET:
        case KV_OP_HDEL:
        case KV_OP_HINCR:
            {
                const char *val = op->data2;
                Size        vlen = op->len2;
                char        numbuf[KV_INT_BUF];
                char       *nb;
                Size        nlen;
                bool        existed;

                if (v->exists && v->type != KV_HASH)
                {
                    if (strict)
                        kv_wrongtype();
                    return false;
                }
                if (op->kind == KV_OP_HDEL && !v->exists)
                {
                    *ok = false;
                    return true;
                }
                if (op->kind == KV_OP_HINCR)
                {
                    const char *cv;
                    uint32      cvl;
                    int64       cur = 0;

                    if (v->exists &&
                        kv_h_lookup(v->data, v->len, op->data, (uint32) op->len, &cv, &cvl) &&
                        !kv_parse_int64(cv, cvl, &cur))
                    {
                        if (strict)
                            ereport(ERROR,
                                    (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
                                     errmsg("memkv hash field value is not an integer")));
                        return false;
                    }
                    if (pg_add_s64_overflow(cur, op->amount, num))
                    {
                        if (strict)
                            kv_tx_overflow();
                        return false;
                    }
                    vlen = pg_lltoa(*num, numbuf);
                    val = numbuf;
                }
                nb = kv_h_rewrite(v->exists ? v->data : NULL, v->exists ? v->len : 0,
                                  op->data, (uint32) op->len,
                                  op->kind == KV_OP_HDEL ? NULL : val, (uint32) vlen,
                                  &nlen, &existed);
                if (op->kind == KV_OP_HDEL)
                    *ok = existed;
                else if (op->kind == KV_OP_HSET)
                    *ok = !existed;
                if (kv_h_count(nb, nlen) == 0)
                {
                    v->exists = false;  /* its last field went */
                    return true;
                }
                if (!v->exists)
                {
                    v->exists = true;
                    v->expires_at = KV_NEVER;
                }
                v->maybe_empty = false;
                v->type = KV_HASH;
                v->data = nb;
                v->len = nlen;
                return true;
            }
    }
    return true;
}

/*
 * Does the write do something different to a key that is gone than to an
 * empty set of v's kind? Everything does but a del, a plain set, and a write
 * to a set of that kind (which only gives a set that is gone no expiry).
 */
static bool
kv_tx_presence_matters(const KVOp *op, const KVView *v)
{
    switch (op->kind)
    {
        case KV_OP_SET:
            return op->cond != KV_SET_ALWAYS;
        case KV_OP_DEL:
            return false;
        case KV_OP_ZADD:
            return op->vtype != v->type || v->expires_at != KV_NEVER;
        case KV_OP_ZREM:
        case KV_OP_ZREMRANGE:
            return op->vtype != v->type;
        default:
            return true;
    }
}

/* Is the view a set or sorted set that may be empty, and so gone? */
static inline bool
kv_tx_maybe_gone(const KVView *v)
{
    return v->exists && v->maybe_empty && (v->type == KV_SET || v->type == KV_ZSET);
}

/*
 * Is a key's set of this type empty as the transaction sees it after the
 * write at upto? Copies and counts it.
 */
static bool
kv_tx_set_empty_at(KVPending *pk, const KVKey *key, uint8 type, int upto)
{
    KVZView     zv;

    kv_tx_zmaterialize(pk, key, (KVType) type, &zv, upto);
    return zv.count == 0;
}

/* The member's write op leaves it in the set for sure: kv_tx_zcount_step. */
static void
kv_tx_zcount_step(KVPending *pk, KVOp *op)
{
    bool        was = false;
    bool        touched = false;
    int         p;

    for (p = op->mprev; p > pk->zreset; p = kv_tx_ops[p].mprev)
    {
        KVOp       *q = &kv_tx_ops[p];

        if ((q->kind == KV_OP_ZADD || q->kind == KV_OP_ZREM) &&
            kv_tx_same_member(q, op->data, op->len))
        {
            touched = true;
            was = q->zleaves;
            break;
        }
    }
    if (touched)
    {
        if (was)
            pk->zpresent--;
        else
            pk->zabsent--;
    }
    /*
     * A zadd leaves its member there. (One with xx is only kept if the member
     * was there when it was made, so it does, unless another session removes
     * the member meanwhile: the counts follow what the transaction saw.)
     */
    op->zleaves = (op->kind == KV_OP_ZADD);
    if (op->zleaves)
        pk->zpresent++;
    else
        pk->zabsent++;
}

/* Note a write in the key's set counts (kv_tx_added, kv_tx_zcount_rebuild). */
static void
kv_tx_zcount(KVPending *pk, KVOp *op)
{
    int         i = (int) (op - kv_tx_ops);

    if (op->kind == KV_OP_SET || op->kind == KV_OP_DEL)
    {
        pk->zreset = i;
        pk->zpresent = 0;
        pk->zabsent = 0;
    }
    else if (op->kind == KV_OP_ZREMRANGE)
        pk->zrange = i;
    else if (op->kind == KV_OP_ZADD || op->kind == KV_OP_ZREM)
        kv_tx_zcount_step(pk, op);
}

/* Work the set counts out afresh, after a rollback, up to the write at upto. */
static void
kv_tx_zcount_rebuild(KVPending *pk, int upto)
{
    int         n;
    int        *chain = kv_tx_chain(pk, &n);
    int         i;

    pk->zreset = -1;
    pk->zrange = -1;
    pk->zpresent = 0;
    pk->zabsent = 0;
    for (i = 0; i < n && chain[i] <= upto; i++)
        kv_tx_zcount(pk, &kv_tx_ops[chain[i]]);
    pfree(chain);
    pk->zcounted = true;
}

#define KV_TX_SMALL_SET 64          /* kv_tx_settle reads a store set this small */

/*
 * How many members of the store's set of this type no write of the
 * transaction's up to upto names, since the key was last set or deleted.
 */
static int64
kv_tx_unnamed(KVPending *pk, const KVKey *key, KVType type, int upto)
{
    KVZView     zv;
    int64       n = 0;
    int64       j;

    if (!kv_z_copy(key, &zv, type))
        return 0;
    for (j = 0; j < zv.count; j++)
    {
        KVZItem    *it = &zv.items[j];
        KVMemberLast *ml = kv_tx_member(pk, kv_tx_mhash(it->member, it->mlen), false);
        int         p = ml ? ml->last : -1;

        while (p > pk->zreset &&
               (p > upto ||
                !((kv_tx_ops[p].kind == KV_OP_ZADD || kv_tx_ops[p].kind == KV_OP_ZREM) &&
                  kv_tx_same_member(&kv_tx_ops[p], it->member, it->mlen))))
            p = kv_tx_ops[p].mprev;
        if (p <= pk->zreset)
            n++;
    }
    return n;
}

/*
 * The key's view (pk->c, with the writes up to pk->c.last: kv_tx_step settles
 * it before applying a write already appended) is a set that may be empty:
 * find out, and if it is, make it gone. Unless a zremrange came since the key was last
 * set or deleted, the counts tell without copying the set: it holds the
 * members the writes leave there (zpresent), and the store's members that no
 * write names. With none of the first, if the store's set is gone (or was
 * replaced since) the set is empty; if it has more members than the writes
 * took out, it isn't; and a small one is read to see which are left.
 */
static void
kv_tx_settle(KVPending *pk, const KVKey *key)
{
    KVView     *v = &pk->c.view;
    KVType      type = (KVType) v->type;
    bool        empty;

    if (!kv_tx_maybe_gone(v))
        return;
    if (!pk->zcounted)
        kv_tx_zcount_rebuild(pk, pk->c.last);     /* (kv_tx_added counts a new write after) */
    if (pk->zrange > pk->zreset)
        empty = kv_tx_set_empty_at(pk, key, type, pk->c.last);
    else if (pk->zpresent > 0)
        empty = false;
    else
    {
        int64       n = 0;

        if (pk->zreset < 0 && pk->c.base.exists && pk->c.base.type == type)
            n = kv_z_count(key, type);
        if (n == 0)
            empty = true;
        else if (n > pk->zabsent)
            empty = false;
        else if (n <= KV_TX_SMALL_SET)
            empty = kv_tx_unnamed(pk, key, type, pk->c.last) == 0;
        else
            empty = kv_tx_set_empty_at(pk, key, type, pk->c.last);
    }
    if (empty)
        v->exists = false;
    v->maybe_empty = false;
}

/* A list's part of a view, after a write has been applied to the view. */
static void
kv_tx_list_step(KVTxCache *c, const KVView *v, const KVOp *op)
{
    if (!v->exists || v->type != KV_LIST)
    {
        /* gone, or something else: a list made after this starts empty */
        c->store = false;
        c->nl = 0;
        c->nr = 0;
    }
    else if (op->kind == KV_OP_LPUSH)
        c->nl++;
    else if (op->kind == KV_OP_RPUSH)
        c->nr++;
}

/* Make v the key's view, copying its data into the view's buffer. */
static void
kv_tx_keep(KVPending *pk, const KVView *v)
{
    if (v->data != NULL && v->data != pk->buf)
    {
        if (v->len > pk->cap || pk->buf == NULL)
        {
            Size        cap = Max(Max(v->len, pk->cap * 2), 64);

            if (pk->buf)
                pfree(pk->buf);
            pk->buf = MemoryContextAlloc(kv_tx_cxt, cap);
            pk->cap = cap;
        }
        memcpy(pk->buf, v->data, v->len);
    }
    pk->c.view = *v;
    pk->c.view.data = v->data ? pk->buf : NULL;
}

/* Apply one more write to a kept view (pk->c or pk->alt), as a replay would. */
static void
kv_tx_step(KVPending *pk, KVTxCache *c, const KVOp *op)
{
    KVView      v;
    bool        ok;
    int64       num;

    if (kv_tx_maybe_gone(&c->view) && kv_tx_presence_matters(op, &c->view))
    {
        KVKey       key;

        if (c != &pk->c)
        {
            c->valid = false;       /* not worth counting for */
            return;
        }
        kv_tx_keyof(pk, &key);
        kv_tx_settle(pk, &key);
    }
    v = c->view;
    if (kv_tx_apply_view(&v, op, false, &ok, &num))
        kv_tx_list_step(c, &v, op);
    if (c == &pk->c)
        kv_tx_keep(pk, &v);
    else if (v.data == NULL)
        c->view = v;
    else
        c->valid = false;           /* the other view keeps no data */
}

/*
 * Work the key's view out afresh: the store's value with every pending write
 * replayed, oldest first, skipping one the commit would skip.
 */
static void
kv_tx_rebuild(KVPending *pk, const KVKey *key)
{
    KVTxCache  *c = &pk->c;
    KVView      v;
    char       *owned;              /* v.data, if this function allocated it */
    int         n;
    int        *chain;
    int         i;
    bool        ok;
    int64       num;

    kv_tx_base(key, &v, &c->base);
    owned = v.data;
    c->store = v.exists && v.type == KV_LIST;
    c->nl = 0;
    c->nr = 0;
    chain = kv_tx_chain(pk, &n);
    for (i = 0; i < n; i++)
    {
        KVOp       *op = &kv_tx_ops[chain[i]];
        char       *before = v.data;

        if (kv_tx_maybe_gone(&v) && kv_tx_presence_matters(op, &v))
        {
            if (kv_tx_set_empty_at(pk, key, v.type, chain[i - 1]))
                v.exists = false;
            v.maybe_empty = false;
        }
        if (kv_tx_apply_view(&v, op, false, &ok, &num))
            kv_tx_list_step(c, &v, op);
        if (v.data != before)
        {
            /* a hash's writes each make a new copy: don't keep them all */
            if (owned != NULL && owned == before)
                pfree(owned);
            owned = (v.data != op->data) ? v.data : NULL;
        }
    }
    pfree(chain);
    kv_tx_keep(pk, &v);
    if (owned != NULL)
        pfree(owned);
    c->last = pk->last;
    c->valid = true;
}

/*
 * The view a write of the key works from, and what a read sees: the store's
 * value with the transaction's pending writes replayed on top. It is kept, and
 * worked out again only when a write since was rolled back or the store's
 * value has changed in a way the view depends on. A value that has expired by
 * now reads as missing. The data is the kept view's: don't hold on to it.
 */
static void
kv_tx_view(KVPending *pk, const KVKey *key, KVView *v)
{
    KVBaseId    id;

    if (pk->c.valid && pk->c.last == pk->last)
    {
        kv_tx_probe(key, &id);
        if (kv_tx_same_base(&id, &pk->c.base))
            goto done;
        if (pk->alt.valid && pk->alt.last == pk->last &&
            kv_tx_same_base(&id, &pk->alt.base))
        {
            KVTxCache   t = pk->c;

            pk->c = pk->alt;        /* it has no data */
            pk->alt = t;
            pk->alt.valid = (t.view.data == NULL);
            goto done;
        }
        pk->alt = pk->c;
        pk->alt.valid = (pk->c.view.data == NULL);
    }
    kv_tx_rebuild(pk, key);
done:
    *v = pk->c.view;
    if (v->exists && v->expires_at <= GetCurrentTimestamp())
        v->exists = false;
}

/*
 * kv_tx_view, settled for a write like op (or for anything, if op is NULL):
 * if the key is a set the transaction may have emptied, and whether it is
 * gone matters, find out.
 */
static void
kv_tx_view_for(KVPending *pk, const KVKey *key, KVView *v, const KVOp *op)
{
    kv_tx_view(pk, key, v);
    if (kv_tx_maybe_gone(&pk->c.view) &&
        (op == NULL || kv_tx_presence_matters(op, &pk->c.view)))
    {
        kv_tx_settle(pk, key);
        *v = pk->c.view;
        if (v->exists && v->expires_at <= GetCurrentTimestamp())
            v->exists = false;
    }
}

/*
 * What this transaction sees of a key, as kv_tx_view, with the data copied
 * into the caller's memory. Returns false if it has no writes pending for the
 * key, so that the caller can read the store as usual; *v is then not set.
 */
bool
kv_tx_lookup(const KVKey *key, KVView *v)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    kv_tx_view_for(pk, key, v, NULL);
    if (v->data != NULL)
    {
        char       *copy = palloc(Max(v->len, 1));

        memcpy(copy, v->data, v->len);
        v->data = copy;
    }
    return true;
}

/*
 * A write has been appended and filled in: index it, and bring the key's view
 * up to date, if it was, so that the next write needn't replay.
 */
static void
kv_tx_added(KVPending *pk, KVOp *op)
{
    int         i = (int) (op - kv_tx_ops);

    if (kv_tx_names_member(op->kind))
    {
        KVMemberLast *ml = kv_tx_member(pk, op->mhash, true);

        op->mprev = ml->last;
        ml->last = i;
    }
    else if (op->kind == KV_OP_SET || op->kind == KV_OP_DEL || op->kind == KV_OP_ZREMRANGE)
    {
        op->rprev = pk->rlast;
        pk->rlast = i;
    }
    if (pk->c.valid && pk->c.last == op->prev)
    {
        kv_tx_step(pk, &pk->c, op);
        pk->c.last = i;
    }
    else
        pk->c.valid = false;
    if (pk->alt.valid && pk->alt.last == op->prev)
    {
        kv_tx_step(pk, &pk->alt, op);
        pk->alt.last = i;
    }
    else
        pk->alt.valid = false;
    if (pk->zcounted)
        kv_tx_zcount(pk, op);
}

/*
 * Fold a write into the key's latest one of its kind, if it may be, instead
 * of appending it: an incr into the latest incr (an expire or persist may
 * come between), an expire or persist into the latest expire or persist, an
 * hset or hincr into the latest write to the same field if it is one of the
 * same, unless a set or del of the key came since (writes to other fields
 * may come between: they don't interact). Only within one subtransaction,
 * so that a rollback takes the folded write whole. The commit does the same
 * either way: increments add up, and the value or expiry set last counts.
 * This keeps a key's writes few, so its view is cheap to work out again when
 * other sessions change the store's value. Returns whether it folded.
 */
static bool
kv_tx_merge(KVPending *pk, const KVOp *tmpl)
{
    SubTransactionId sub = GetCurrentSubTransactionId();
    KVOp       *last;
    KVOp       *into = NULL;
    int64       sum;

    if (pk->last < 0)
        return false;
    last = &kv_tx_ops[pk->last];
    if (last->subid != sub)
        return false;
    if (tmpl->kind == KV_OP_INCR)
    {
        if (last->kind == KV_OP_INCR)
            into = last;
        else if ((last->kind == KV_OP_EXPIRE || last->kind == KV_OP_PERSIST) &&
                 last->prev >= 0 && kv_tx_ops[last->prev].kind == KV_OP_INCR &&
                 kv_tx_ops[last->prev].subid == sub)
            into = &kv_tx_ops[last->prev];
        if (into == NULL || pg_add_s64_overflow(into->amount, tmpl->amount, &sum))
            return false;
        into->amount = sum;
    }
    else if (tmpl->kind == KV_OP_EXPIRE || tmpl->kind == KV_OP_PERSIST)
    {
        if (last->kind != KV_OP_EXPIRE && last->kind != KV_OP_PERSIST)
            return false;
        last->kind = tmpl->kind;
        last->at = tmpl->at;
    }
    else if (tmpl->kind == KV_OP_HSET || tmpl->kind == KV_OP_HINCR)
    {
        KVMemberLast *ml = kv_tx_member(pk, kv_tx_mhash(tmpl->data, tmpl->len), false);
        int         t = ml ? ml->last : -1;

        /* the latest write to this field (another may share its hash) */
        while (t >= 0 && !(kv_tx_hash_write(kv_tx_ops[t].kind) &&
                           kv_tx_same_member(&kv_tx_ops[t], tmpl->data, tmpl->len)))
            t = kv_tx_ops[t].mprev;
        if (t < 0 || t < pk->rlast)
            return false;
        into = &kv_tx_ops[t];
        if (into->subid != sub || into->kind != tmpl->kind)
            return false;
        if (tmpl->kind == KV_OP_HINCR)
        {
            if (pg_add_s64_overflow(into->amount, tmpl->amount, &sum))
                return false;
            into->amount = sum;
        }
        else
        {
            into->data2 = kv_tx_copy(tmpl->data2, tmpl->len2);
            into->len2 = tmpl->len2;
        }
    }
    else
        return false;

    /* the kept views: as if the write had been appended */
    if (pk->c.valid && pk->c.last == pk->last)
        kv_tx_step(pk, &pk->c, tmpl);
    else
        pk->c.valid = false;
    if (pk->alt.valid && pk->alt.last == pk->last)
        kv_tx_step(pk, &pk->alt, tmpl);
    else
        pk->alt.valid = false;
    return true;
}

/* ---------------------------------------------------------------------
 * Writes, recorded for the commit
 * ---------------------------------------------------------------------
 */

/* Record a write after working out its result, which raises its errors now. */
static void
kv_tx_record(const KVKey *key, KVOp *tmpl, bool needs_view, bool *ok, int64 *num)
{
    KVPending  *pk = kv_tx_key(key, true);
    KVOp       *op;
    KVView      v;

    *ok = true;
    if (needs_view)
    {
        /* its result may depend on whether a set the transaction emptied is gone */
        kv_tx_view_for(pk, key, &v, NULL);
        (void) kv_tx_apply_view(&v, tmpl, true, ok, num);
    }

    /*
     * A set that nx or xx stopped isn't kept: it said it did nothing, so it
     * mustn't do something at commit. Every other write is kept even when it
     * found nothing to change (a del of a missing key), because what it asks
     * for still holds at commit: no such key, whatever was written since.
     */
    if (tmpl->kind == KV_OP_SET && !*ok)
        return;
    if (kv_tx_merge(pk, tmpl))
        return;
    op = kv_tx_add(pk, tmpl->kind);
    op->fmt = tmpl->fmt;
    op->cond = tmpl->cond;
    op->vtype = tmpl->vtype;
    op->amount = tmpl->amount;
    op->score = tmpl->score;
    op->score2 = tmpl->score2;
    op->at = tmpl->at;
    if (tmpl->data)
    {
        op->data = kv_tx_copy(tmpl->data, tmpl->len);
        op->len = tmpl->len;
    }
    if (tmpl->data2)
    {
        op->data2 = kv_tx_copy(tmpl->data2, tmpl->len2);
        op->len2 = tmpl->len2;
    }
    if (kv_tx_names_member(op->kind))
        op->mhash = kv_tx_mhash(op->data, op->len);
    kv_tx_added(pk, op);
}

bool
kv_tx_set(const KVKey *key, const char *data, Size len, KVFormat fmt,
          TimestampTz expires_at, KVSetCond cond)
{
    KVOp        t = {0};
    bool        ok;
    int64       num;

    t.kind = KV_OP_SET;
    t.data = (char *) data;
    t.len = len;
    t.fmt = (uint8) fmt;
    t.cond = (uint8) cond;
    t.at = expires_at;
    /* a plain set needs no look at the store: it always takes effect */
    kv_tx_record(key, &t, cond != KV_SET_ALWAYS, &ok, &num);
    return ok;
}

bool
kv_tx_del(const KVKey *key)
{
    KVOp        t = {0};
    bool        ok;
    int64       num;

    t.kind = KV_OP_DEL;
    kv_tx_record(key, &t, true, &ok, &num);
    return ok;
}

int64
kv_tx_incr(const KVKey *key, int64 amount)
{
    KVOp        t = {0};
    bool        ok;
    int64       num = 0;

    t.kind = KV_OP_INCR;
    t.amount = amount;
    kv_tx_record(key, &t, true, &ok, &num);
    return num;
}

bool
kv_tx_expire(const KVKey *key, TimestampTz at)
{
    KVOp        t = {0};
    bool        ok;
    int64       num;

    t.kind = KV_OP_EXPIRE;
    t.at = at;
    kv_tx_record(key, &t, true, &ok, &num);
    return ok;
}

bool
kv_tx_persist(const KVKey *key)
{
    KVOp        t = {0};
    bool        ok;
    int64       num;

    t.kind = KV_OP_PERSIST;
    kv_tx_record(key, &t, true, &ok, &num);
    return ok;
}

/* hset, hdel and hincr: op is KV_H_SET, KV_H_DEL or KV_H_INCR. */
bool
kv_tx_hwrite(const KVKey *key, int hop, const char *field, Size flen,
             const char *val, Size vlen, int64 amount, int64 *incr_result)
{
    KVOp        t = {0};
    bool        ok;
    int64       num = 0;

    t.kind = hop == KV_H_SET ? KV_OP_HSET : hop == KV_H_DEL ? KV_OP_HDEL : KV_OP_HINCR;
    t.data = (char *) field;
    t.len = flen;
    t.data2 = (char *) val;
    t.len2 = vlen;
    t.amount = amount;
    kv_tx_record(key, &t, true, &ok, &num);
    if (incr_result)
        *incr_result = num;
    return ok;
}

/* ---------------------------------------------------------------------
 * Sorted sets and sets
 *
 * A set can be large, so a write to one in a transaction doesn't copy it to
 * work out its result: it looks at the one member, in the store, and replays
 * the transaction's writes that name that member or empty the key or take a
 * range of scores. Reads of a set this transaction has written do copy it,
 * members and all, and replay every write onto the copy.
 * ---------------------------------------------------------------------
 */

/*
 * Apply zadd's rules to a member: whether it changes and what its score
 * becomes. Returns whether the write does anything; *isnew and *result as
 * kv_z_add_one's.
 */
static bool
kv_tx_zadd_rules(bool exists, double cur, double score, int flags,
                 bool strict, bool *isnew, double *result)
{
    double      ns = (flags & KV_Z_INCR) && exists ? cur + score : score;

    *isnew = false;
    *result = get_float8_nan();
    if (exists)
    {
        if (isnan(ns))
        {
            if (strict)
                ereport(ERROR,
                        (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                         errmsg("memkv sorted set score would be NaN")));
            return false;
        }
        if (flags & KV_Z_NX)
            return false;
        if (((flags & KV_Z_GT) && !(ns > cur)) || ((flags & KV_Z_LT) && !(ns < cur)))
        {
            *result = cur;
            return false;
        }
        *result = ns;
        return true;
    }
    if (flags & KV_Z_XX)
        return false;
    *isnew = true;
    *result = ns;
    return true;
}

/*
 * What this transaction sees of one member of a key's set of this type
 * (KV_ZSET or KV_SET). Errors if the key holds another kind of value, as the
 * transaction sees it.
 *
 * The member's state is the store's, then the writes that name it, in order,
 * with the ones that empty the key (a set or a del) or take a range of its
 * scores. The transaction's other writes to the key don't change it: one that
 * makes the key something else would leave it something else (an error, as
 * above) unless a del came after, and the del empties the set anyway.
 */
static bool
kv_tx_zmember(KVPending *pk, const KVKey *key, KVType type, bool write,
              const char *m, Size mlen, double *score)
{
    KVOp        tmpl = {0};
    KVView      v;
    bool        exists = false;
    KVMemberLast *ml;
    int        *seq;
    int         cap = 16;
    int         n = 0;
    int         i;
    int         j;

    tmpl.kind = write ? KV_OP_ZADD : KV_OP_ZREM;
    tmpl.vtype = (uint8) type;
    kv_tx_view_for(pk, key, &v, &tmpl);
    if (v.exists && v.type != type)
        kv_wrongtype();
    if (!v.exists)
        return false;
    if (pk->c.base.exists && pk->c.base.type == type)
        exists = kv_z_member(key, m, mlen, score, type);

    /* both lists of writes run newest first: merge them, then go oldest first */
    ml = kv_tx_member(pk, kv_tx_mhash(m, mlen), false);
    i = ml ? ml->last : -1;
    j = pk->rlast;
    seq = palloc(sizeof(int) * cap);
    while (i >= 0 || j >= 0)
    {
        if (n == cap)
        {
            cap *= 2;
            seq = repalloc(seq, sizeof(int) * cap);
        }
        if (i > j)
        {
            seq[n++] = i;
            i = kv_tx_ops[i].mprev;
        }
        else
        {
            seq[n++] = j;
            j = kv_tx_ops[j].rprev;
        }
    }
    while (n-- > 0)
    {
        KVOp       *op = &kv_tx_ops[seq[n]];
        bool        isnew;
        double      r;

        switch (op->kind)
        {
            case KV_OP_SET:
            case KV_OP_DEL:
                exists = false;
                break;
            case KV_OP_ZREMRANGE:
                if (op->vtype == type && exists &&
                    *score >= op->score && *score <= op->score2)
                    exists = false;
                break;
            case KV_OP_ZADD:
                if (op->vtype == type && kv_tx_same_member(op, m, mlen) &&
                    kv_tx_zadd_rules(exists, *score, op->score, op->cond, false,
                                     &isnew, &r))
                {
                    exists = true;
                    *score = r;
                }
                break;
            case KV_OP_ZREM:
                if (op->vtype == type && kv_tx_same_member(op, m, mlen))
                    exists = false;
                break;
            default:
                break;
        }
    }
    pfree(seq);
    return exists;
}

/*
 * zadd, zincrby and sadd (what KV_ZW_ADD), and zrem and srem (KV_ZW_REM), to
 * a set of this type, recorded for commit.
 */
bool
kv_tx_zwrite(const KVKey *key, int what, const char *m, Size mlen,
             double score, int flags, double *result, KVType type)
{
    KVPending  *pk = kv_tx_key(key, true);
    double      cur = 0;
    bool        exists = kv_tx_zmember(pk, key, type, true, m, mlen, &cur);
    bool        isnew = false;
    KVOp       *op;

    *result = get_float8_nan();
    if (what == KV_ZW_ADD)
    {
        /* a zadd that nx, xx, gt or lt stopped isn't kept, as with set */
        if (!kv_tx_zadd_rules(exists, cur, score, flags, true, &isnew, result))
            return false;
        op = kv_tx_add(pk, KV_OP_ZADD);
        op->score = score;
        op->cond = (uint8) flags;
    }
    else
        op = kv_tx_add(pk, KV_OP_ZREM);
    op->vtype = (uint8) type;
    op->data = kv_tx_copy(m, mlen);
    op->len = mlen;
    op->mhash = kv_tx_mhash(m, mlen);
    kv_tx_added(pk, op);
    return what == KV_ZW_ADD ? isnew : exists;
}

static int
kv_tx_zitem_cmp(const void *a, const void *b)
{
    const KVZItem *x = a;
    const KVZItem *y = b;
    int         c;

    if (x->score != y->score)
        return x->score < y->score ? -1 : 1;
    c = memcmp(x->member, y->member, Min(x->mlen, y->mlen));
    if (c != 0)
        return c;
    return (x->mlen > y->mlen) - (x->mlen < y->mlen);
}

/*
 * Copy a key's set of this type out of the store and replay the transaction's
 * writes onto it, following the key's own state as kv_tx_zmember does.
 */
static void
kv_tx_zmaterialize(KVPending *pk, const KVKey *key, KVType type, KVZView *view,
                   int upto)
{
    KVView      v;
    KVBaseId    id;
    int64       cap;
    int         n;
    int        *chain;
    int         i;

    kv_tx_base(key, &v, &id);
    view->count = 0;
    view->items = NULL;
    if (v.exists && v.type == type)
        (void) kv_z_copy(key, view, type);
    /* kv_z_copy allocates for the members it copies: room for more */
    cap = Max(view->count, 4);
    if (view->items == NULL)
        view->items = palloc(sizeof(KVZItem) * cap);
    else if (cap > view->count)
        view->items = repalloc(view->items, sizeof(KVZItem) * cap);

    chain = kv_tx_chain(pk, &n);
    for (i = 0; i < n && chain[i] <= upto; i++)
    {
        KVOp       *op = &kv_tx_ops[chain[i]];
        int64       j;
        int64       k;
        bool        ok;
        int64       num;
        bool        isnew;
        double      r;

        /* a set the writes before emptied is gone, which may matter to this one */
        if (kv_tx_maybe_gone(&v) && kv_tx_presence_matters(op, &v))
        {
            if (v.type == type ? view->count == 0 :
                kv_tx_set_empty_at(pk, key, v.type, chain[i - 1]))
                v.exists = false;
            v.maybe_empty = false;
        }
        if (!kv_tx_apply_view(&v, op, false, &ok, &num))
            continue;
        if (!v.exists || v.type != type)
        {
            view->count = 0;
            continue;
        }
        switch (op->kind)
        {
            case KV_OP_ZADD:
                for (j = 0; j < view->count; j++)
                    if (view->items[j].mlen == op->len &&
                        memcmp(view->items[j].member, op->data, op->len) == 0)
                        break;
                if (!kv_tx_zadd_rules(j < view->count,
                                      j < view->count ? view->items[j].score : 0,
                                      op->score, op->cond, false, &isnew, &r))
                    break;
                if (j == view->count)
                {
                    if (view->count == cap)
                    {
                        cap *= 2;
                        view->items = repalloc(view->items, sizeof(KVZItem) * cap);
                    }
                    view->items[j].member = op->data;
                    view->items[j].mlen = op->len;
                    view->count++;
                }
                view->items[j].score = r;
                break;
            case KV_OP_ZREM:
            case KV_OP_ZREMRANGE:
                for (j = 0, k = 0; j < view->count; j++)
                {
                    bool        gone;

                    if (op->kind == KV_OP_ZREM)
                        gone = view->items[j].mlen == op->len &&
                            memcmp(view->items[j].member, op->data, op->len) == 0;
                    else
                        gone = view->items[j].score >= op->score &&
                            view->items[j].score <= op->score2;
                    if (!gone)
                        view->items[k++] = view->items[j];
                }
                view->count = k;
                break;
            default:
                break;              /* expire, persist */
        }
    }
    /* a set of another kind that the writes emptied is gone */
    if (v.exists && v.type != type && kv_tx_maybe_gone(&v) && i > 0 &&
        kv_tx_set_empty_at(pk, key, v.type, chain[i - 1]))
        v.exists = false;
    pfree(chain);
    if (v.exists && v.type != type)
        kv_wrongtype();
    qsort(view->items, view->count, sizeof(KVZItem), kv_tx_zitem_cmp);
}

/* zremrange_by_score, recorded for commit; *count is how many go now. */
void
kv_tx_zremrange(const KVKey *key, double min, double max, double *count)
{
    KVPending  *pk = kv_tx_key(key, true);
    KVZView     view;
    KVOp       *op;
    int64       i;

    kv_tx_zmaterialize(pk, key, KV_ZSET, &view, INT_MAX);
    *count = 0;
    for (i = 0; i < view.count; i++)
        if (view.items[i].score >= min && view.items[i].score <= max)
            (*count)++;
    op = kv_tx_add(pk, KV_OP_ZREMRANGE);
    op->vtype = KV_ZSET;
    op->score = min;
    op->score2 = max;
    kv_tx_added(pk, op);
}

/*
 * A set of this type as this transaction sees it, if it has writes pending for
 * the key; false if it has none (read the store). A missing key is an empty
 * set; another kind of value is an error.
 */
bool
kv_tx_zlookup(const KVKey *key, KVZView *view, KVType type)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    kv_tx_zmaterialize(pk, key, type, view, INT_MAX);
    return true;
}

/*
 * One member of a set of this type as this transaction sees it, if it has
 * writes pending for the key: then true, with *exists and *score. False if it
 * has none (read the store). Cheaper than kv_tx_zlookup: the set isn't copied.
 */
bool
kv_tx_zprobe(const KVKey *key, KVType type, const char *m, Size mlen,
             bool *exists, double *score)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    *score = 0;
    *exists = kv_tx_zmember(pk, key, type, false, m, mlen, score);
    return true;
}

/* ---------------------------------------------------------------------
 * Lists
 *
 * Only pushes wait for the commit (pops are refused), so a list as the
 * transaction sees it is the store's list, or none if the transaction has
 * deleted or replaced the key, with the transaction's pushes at its ends. The
 * store's part isn't copied: readers read it where it is.
 * ---------------------------------------------------------------------
 */

static void
kv_tx_lmaterialize(KVPending *pk, const KVKey *key, KVLView *view)
{
    KVView      v;
    KVBaseId    id;
    int         n;
    int        *chain;
    int         i;

    kv_tx_base(key, &v, &id);
    chain = kv_tx_chain(pk, &n);
    view->store = v.exists && v.type == KV_LIST;
    view->nleft = 0;
    view->nright = 0;
    view->left = palloc(sizeof(KVLItem) * Max(n, 1));
    view->right = palloc(sizeof(KVLItem) * Max(n, 1));
    for (i = 0; i < n; i++)
    {
        KVOp       *op = &kv_tx_ops[chain[i]];
        bool        ok;
        int64       num;

        if (kv_tx_maybe_gone(&v) && kv_tx_presence_matters(op, &v))
        {
            if (kv_tx_set_empty_at(pk, key, v.type, chain[i - 1]))
                v.exists = false;
            v.maybe_empty = false;
        }
        if (!kv_tx_apply_view(&v, op, false, &ok, &num))
            continue;
        if (!v.exists || v.type != KV_LIST)
        {
            /* gone, or something else: a list made after starts empty */
            view->store = false;
            view->nleft = 0;
            view->nright = 0;
            continue;
        }
        if (op->kind == KV_OP_LPUSH)
        {
            view->left[view->nleft].data = op->data;
            view->left[view->nleft].len = op->len;
            view->nleft++;
        }
        else if (op->kind == KV_OP_RPUSH)
        {
            view->right[view->nright].data = op->data;
            view->right[view->nright].len = op->len;
            view->nright++;
        }
    }
    if (kv_tx_maybe_gone(&v) && n > 0 && kv_tx_set_empty_at(pk, key, v.type, chain[n - 1]))
        v.exists = false;
    pfree(chain);
    if (v.exists && v.type != KV_LIST)
        kv_wrongtype();

    /* the latest push at the head comes first */
    for (i = 0; i < view->nleft / 2; i++)
    {
        KVLItem     t = view->left[i];

        view->left[i] = view->left[view->nleft - 1 - i];
        view->left[view->nleft - 1 - i] = t;
    }
}

/*
 * The length of a key's list as this transaction sees it, from its view
 * (pushes counted there) and the store's list. Errors if it isn't a list.
 */
static int64
kv_tx_llen(KVPending *pk, const KVKey *key)
{
    KVOp        tmpl = {0};
    KVView      v;
    int64       n;

    tmpl.kind = KV_OP_RPUSH;
    tmpl.vtype = KV_LIST;
    kv_tx_view_for(pk, key, &v, &tmpl);
    if (v.exists && v.type != KV_LIST)
        kv_wrongtype();
    if (!v.exists)
        return 0;
    n = pk->c.nl + pk->c.nr;
    if (pk->c.store)
        n += kv_l_len(key);
    return n;
}

/* lpush (left) and rpush, recorded for commit; the length the list comes to. */
int64
kv_tx_lpush(const KVKey *key, bool left, const char *data, Size len)
{
    KVPending  *pk = kv_tx_key(key, true);
    int64       n = kv_tx_llen(pk, key) + 1;
    KVOp       *op;

    op = kv_tx_add(pk, left ? KV_OP_LPUSH : KV_OP_RPUSH);
    op->vtype = KV_LIST;
    op->data = kv_tx_copy(data, len);
    op->len = len;
    kv_tx_added(pk, op);
    return n;
}

/*
 * The length of a list as this transaction sees it, if it has writes pending
 * for the key; false if it has none (read the store).
 */
bool
kv_tx_lcount(const KVKey *key, int64 *n)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    *n = kv_tx_llen(pk, key);
    return true;
}

/*
 * A list as this transaction sees it, if it has writes pending for the key;
 * false if it has none (read the store). A missing key is an empty list;
 * another kind of value is an error.
 */
bool
kv_tx_llookup(const KVKey *key, KVLView *view)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    kv_tx_lmaterialize(pk, key, view);
    return true;
}

/* ---------------------------------------------------------------------
 * Commit and rollback
 * ---------------------------------------------------------------------
 */

/*
 * Before the commit: allocate every set's value and every pushed element,
 * which may evict, or fail.
 */
static void
kv_tx_prepare(void)
{
    int         i;

    for (i = 0; i < kv_tx_nops; i++)
    {
        KVOp       *op = &kv_tx_ops[i];
        KVKey       key;

        if (DsaPointerIsValid(op->prealloc))
            continue;
        if (op->kind == KV_OP_SET)
        {
            kv_tx_keyof(op->pk, &key);
            op->prealloc = kv_alloc_copy(&key, op->data, op->len);
        }
        else if (op->kind == KV_OP_LPUSH || op->kind == KV_OP_RPUSH)
            op->prealloc = kv_l_node_new(op->data, op->len);
    }
}

/* Give back a write's allocation from kv_tx_prepare, if it has one. */
static void
kv_tx_free_prealloc(KVOp *op)
{
    if (!DsaPointerIsValid(op->prealloc))
        return;
    if (op->kind == KV_OP_SET)
    {
        KVKey       key;

        kv_tx_keyof(op->pk, &key);
        kv_free(op->prealloc, KV_BLOB_LEN(&key, op->len));
    }
    else
        kv_l_node_free(op->prealloc);
    op->prealloc = InvalidDsaPointer;
}

/* After an abort: give back what kv_tx_prepare allocated. */
static void
kv_tx_unprepare(void)
{
    int         i;

    for (i = 0; i < kv_tx_nops; i++)
        kv_tx_free_prealloc(&kv_tx_ops[i]);
}

/* A printable form of a key, for the WARNING about a write that failed. */
static char *
kv_tx_label(const KVPending *pk)
{
    Size        n = Min(pk->klen, 64);
    char       *s = palloc(n + 4);
    Size        i;

    for (i = 0; i < n; i++)
        s[i] = (pk->key[i] >= 0x20 && pk->key[i] < 0x7f) ? pk->key[i] : '?';
    if (pk->klen > n)
        memcpy(s + n, "...", 3), n += 3;
    s[n] = '\0';
    return s;
}

/* Apply one write to the store, as if it were being made now. */
static void
kv_tx_apply_one(KVOp *op)
{
    KVKey       key;
    dsa_pointer pre;

    kv_tx_keyof(op->pk, &key);
    switch (op->kind)
    {
        case KV_OP_SET:
            pre = op->prealloc;
            op->prealloc = InvalidDsaPointer;   /* kv_set_one owns it now */
            (void) kv_set_one(&key, op->data, op->len, (KVFormat) op->fmt,
                              op->at, (KVSetCond) op->cond, pre);
            break;
        case KV_OP_DEL:
            (void) kv_del_one(&key);
            break;
        case KV_OP_INCR:
            (void) kv_incr_one(&key, op->amount);
            break;
        case KV_OP_EXPIRE:
            (void) kv_expire_one(&key, op->at);
            break;
        case KV_OP_PERSIST:
            (void) kv_persist_one(&key);
            break;
        case KV_OP_HSET:
            (void) kv_h_write(&key, KV_H_SET, op->data, (uint32) op->len,
                              op->data2, (uint32) op->len2, 0, NULL);
            break;
        case KV_OP_HDEL:
            (void) kv_h_write(&key, KV_H_DEL, op->data, (uint32) op->len,
                              NULL, 0, 0, NULL);
            break;
        case KV_OP_HINCR:
            {
                int64       r;

                (void) kv_h_write(&key, KV_H_INCR, op->data, (uint32) op->len,
                                  NULL, 0, op->amount, &r);
            }
            break;
        case KV_OP_ZADD:
            {
                double      r;

                (void) kv_z_add_one(&key, op->data, op->len, op->score, op->cond, &r,
                                    (KVType) op->vtype);
            }
            break;
        case KV_OP_ZREM:
            (void) kv_z_rem_one(&key, op->data, op->len, (KVType) op->vtype);
            break;
        case KV_OP_ZREMRANGE:
            (void) kv_z_remrange_one(&key, op->score, op->score2);
            break;
        case KV_OP_LPUSH:
        case KV_OP_RPUSH:
            pre = op->prealloc;
            op->prealloc = InvalidDsaPointer;   /* kv_l_push_one owns it now */
            (void) kv_l_push_one(&key, op->kind == KV_OP_LPUSH, op->data, op->len, pre);
            break;
    }
}

/*
 * Delete a key whose set couldn't be applied at commit, so it doesn't keep the
 * value the set replaced. Returns whether that worked; an error is swallowed,
 * as kv_tx_apply_all does.
 */
static bool
kv_tx_delete_quietly(KVPending *pk, MemoryContext cxt)
{
    KVKey       key;
    bool        deleted = false;
    uint32      holdoff = InterruptHoldoffCount;
    uint32      cancel_holdoff = QueryCancelHoldoffCount;

    kv_tx_keyof(pk, &key);
    PG_TRY();
    {
        (void) kv_del_one(&key);
        deleted = true;
    }
    PG_CATCH();
    {
        LWLockReleaseAll();
        InterruptHoldoffCount = holdoff;
        QueryCancelHoldoffCount = cancel_holdoff;
        MemoryContextSwitchTo(cxt);
        FlushErrorState();
    }
    PG_END_TRY();
    return deleted;
}

/*
 * The transaction has committed: apply its writes. Nothing may fail now, so
 * a write that can't be applied is reported and skipped; a set that can't be
 * applied deletes its key instead, so the key doesn't keep the value the set
 * replaced. Interrupts are held off by the commit, so this can't be cancelled
 * part way.
 */
static void
kv_tx_apply_all(void)
{
    int         i;

    kv_attach_store();
    kv_tx_applying = true;
    for (i = 0; i < kv_tx_nops; i++)
    {
        KVOp       *op = &kv_tx_ops[i];
        MemoryContext cxt = CurrentMemoryContext;

        /*
         * An ERROR resets the interrupt holdoff counts (elog.c expects the
         * handler to be outside any holdoff), but the commit is holding
         * interrupts off around us and will resume them after: put the counts
         * back, after letting go of any LWLock the failed write held (memkv
         * raises its own errors with none held, but a palloc can fail in a
         * scan). The commit itself holds none by now.
         */
        uint32      holdoff = InterruptHoldoffCount;
        uint32      cancel_holdoff = QueryCancelHoldoffCount;

        PG_TRY();
        {
            kv_tx_apply_one(op);
        }
        PG_CATCH();
        {
            ErrorData  *edata;
            bool        deleted = false;

            LWLockReleaseAll();
            InterruptHoldoffCount = holdoff;
            QueryCancelHoldoffCount = cancel_holdoff;
            MemoryContextSwitchTo(cxt);
            edata = CopyErrorData();
            FlushErrorState();
            kv_tx_free_prealloc(op);
            if (op->kind == KV_OP_SET)
                deleted = kv_tx_delete_quietly(op->pk, cxt);
            ereport(WARNING,
                    (errcode(edata->sqlerrcode),
                     errmsg("memkv could not apply a write to key \"%s\" when the transaction committed: %s",
                            kv_tx_label(op->pk), edata->message),
                     deleted ? errdetail("The key was deleted instead.") :
                     errdetail("The write was skipped.")));
            FreeErrorData(edata);
        }
        PG_END_TRY();
    }
    kv_tx_applying = false;
}

static void
kv_tx_xact_callback(XactEvent event, void *arg)
{
    if (kv_tx_nops == 0 && kv_tx_keys == NULL)
        return;

    switch (event)
    {
        case XACT_EVENT_PRE_COMMIT:
            kv_tx_prepare();
            break;
        case XACT_EVENT_COMMIT:
            kv_tx_apply_all();
            kv_tx_forget();
            break;
        case XACT_EVENT_ABORT:
            kv_tx_applying = false;
            kv_tx_unprepare();
            kv_tx_forget();
            break;
        case XACT_EVENT_PRE_PREPARE:
            if (kv_tx_nops > 0)
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("cannot PREPARE a transaction with memkv writes waiting for its commit"),
                         errhint("Make them with memkv.transactional off.")));
            break;
        case XACT_EVENT_PREPARE:
            kv_tx_forget();
            break;
        default:
            break;
    }
}

/*
 * A subtransaction rolled back: drop its writes, and its children's. They are
 * the newest ones, since writes are appended as they are made and a
 * subtransaction's ID is higher than any made before it.
 */
static void
kv_tx_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                       SubTransactionId parentSubid, void *arg)
{
    if (event != SUBXACT_EVENT_ABORT_SUB || kv_tx_nops == 0)
        return;
    while (kv_tx_nops > 0 && kv_tx_ops[kv_tx_nops - 1].subid >= mySubid)
    {
        KVOp       *op = &kv_tx_ops[--kv_tx_nops];
        KVPending  *pk = op->pk;

        pk->last = op->prev;
        pk->c.valid = false;
        pk->alt.valid = false;
        pk->zcounted = false;
        if (kv_tx_names_member(op->kind))
        {
            KVMemberLast *ml = kv_tx_member(pk, op->mhash, false);

            if (ml != NULL)
                ml->last = op->mprev;
        }
        else if (op->kind == KV_OP_SET || op->kind == KV_OP_DEL ||
                 op->kind == KV_OP_ZREMRANGE)
            pk->rlast = op->rprev;
    }
}

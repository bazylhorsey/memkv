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
 * sees. Memory for each set's value is allocated before the commit, while the
 * transaction can still fail, so "memkv is full" aborts it with nothing
 * applied. What can still go wrong at commit, because another session changed
 * a key in between (made a counter a hash, say) or because the store is full
 * with nothing it may evict, can't fail a transaction that has committed: the
 * write is skipped with a WARNING, and a set that can't be applied deletes the
 * key instead, so that it never keeps a value the transaction replaced.
 *
 * Writes are applied one key at a time, so another session can see some of a
 * transaction's writes a moment before others. PREPARE TRANSACTION with writes
 * pending is refused: they live in this backend.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include <math.h>

#include "access/xact.h"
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
    KV_OP_ZADD,                     /* zadd and zincrby (cond: KV_Z_ flags) */
    KV_OP_ZREM,
    KV_OP_ZREMRANGE                 /* by score: score..score2 */
} KVOpKind;

typedef struct KVPending KVPending;

/* One write, waiting for the commit. */
typedef struct KVOp
{
    KVOpKind    kind;
    uint8       fmt;                /* SET: KVFormat */
    uint8       cond;               /* SET: KVSetCond */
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
    dsa_pointer prealloc;           /* SET: its allocation, made before commit */
} KVOp;

/* A key with writes pending. The hash table is keyed by its 128-bit hash. */
struct KVPending
{
    KVHash      hash;               /* hash key: must be first */
    Oid         dboid;
    char       *key;
    Size        klen;
    int         last;               /* its latest write, or -1 */
};

/* The transaction's writes. All of it is in kv_tx_cxt, under TopTransactionContext. */
static MemoryContext kv_tx_cxt = NULL;
static HTAB *kv_tx_keys = NULL;
static KVOp *kv_tx_ops = NULL;
static int  kv_tx_nops = 0;
static int  kv_tx_cap = 0;
static bool kv_tx_applying = false; /* at commit: writes go to the store */

static void kv_tx_xact_callback(XactEvent event, void *arg);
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

/* ---------------------------------------------------------------------
 * What the transaction sees of a key
 * ---------------------------------------------------------------------
 */

/* The store's live value of a key, copied out. */
static void
kv_tx_base(const KVKey *key, KVView *v)
{
    KVEntry    *e = kv_find(key, false);

    memset(v, 0, sizeof(KVView));
    if (e == NULL)
        return;
    if (kv_expired(e, GetCurrentTimestamp()))
    {
        kvh_release_lock(kv_index, e);
        return;
    }
    v->exists = true;
    v->type = e->type;
    v->fmt = e->fmt;
    v->expires_at = e->expires_at;
    v->len = e->len;
    v->data = palloc(Max(e->len, 1));
    memcpy(v->data, kv_entry_value(e), e->len);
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
            return true;

        case KV_OP_DEL:
            *ok = v->exists;
            v->exists = false;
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
            /*
             * This view doesn't hold a sorted set's members (kv_tx_zlookup
             * does): only that the key is one. A set whose last member this
             * transaction removes still shows as existing here.
             */
            if (v->exists && v->type != KV_ZSET)
            {
                if (strict)
                    kv_wrongtype();
                return false;
            }
            if (op->kind == KV_OP_ZADD && !v->exists)
            {
                v->exists = true;
                v->type = KV_ZSET;
                v->expires_at = KV_NEVER;
                v->data = NULL;
                v->len = 0;
            }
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
                v->type = KV_HASH;
                v->data = nb;
                v->len = nlen;
                return true;
            }
    }
    return true;
}

/* Replay a key's pending writes, oldest first, onto its view. */
static void
kv_tx_replay(KVPending *pk, KVView *v)
{
    int         n = 0;
    int        *chain;
    int         i;
    int         k;
    bool        ok;
    int64       num;

    for (i = pk->last; i >= 0; i = kv_tx_ops[i].prev)
        n++;
    if (n == 0)
        return;
    chain = palloc(sizeof(int) * n);
    k = n;
    for (i = pk->last; i >= 0; i = kv_tx_ops[i].prev)
        chain[--k] = i;
    for (k = 0; k < n; k++)
        (void) kv_tx_apply_view(v, &kv_tx_ops[chain[k]], false, &ok, &num);
    pfree(chain);
}

/*
 * What this transaction sees of a key: the store's value with the writes it
 * has pending replayed on top. Returns false if it has none pending for the
 * key, so that the caller can read the store as usual; *v is then not set.
 * A value that has expired by now reads as missing.
 */
bool
kv_tx_lookup(const KVKey *key, KVView *v)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    kv_tx_base(key, v);
    kv_tx_replay(pk, v);
    if (v->exists && v->expires_at <= GetCurrentTimestamp())
        v->exists = false;
    return true;
}

/* The view a new write of the key works from. */
static void
kv_tx_view(KVPending *pk, const KVKey *key, KVView *v)
{
    kv_tx_base(key, v);
    kv_tx_replay(pk, v);
    if (v->exists && v->expires_at <= GetCurrentTimestamp())
        v->exists = false;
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
        /* in the caller's memory: the view is thrown away */
        kv_tx_view(pk, key, &v);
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
    op = kv_tx_add(pk, tmpl->kind);
    op->fmt = tmpl->fmt;
    op->cond = tmpl->cond;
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
 * Sorted sets
 *
 * A sorted set can be large, so a write to one in a transaction doesn't copy
 * it to work out its result: it looks at the one member, in the store, and
 * replays the transaction's writes that touch that member (or the whole key).
 * Reads of a set this transaction has written do copy it, members and all,
 * and replay every write onto the copy.
 * ---------------------------------------------------------------------
 */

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

static inline bool
kv_tx_same_member(const KVOp *op, const char *m, Size mlen)
{
    return op->len == mlen && memcmp(op->data, m, mlen) == 0;
}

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
 * What this transaction sees of one member of a key's sorted set. Errors if
 * the key isn't a sorted set (or missing) as the transaction sees it.
 */
static bool
kv_tx_zmember(KVPending *pk, const KVKey *key, const char *m, Size mlen,
              double *score)
{
    KVView      v;
    bool        isset;              /* the key is a sorted set (or missing) */
    bool        exists = false;
    int         n;
    int        *chain;
    int         i;

    kv_tx_base(key, &v);
    isset = !v.exists || v.type == KV_ZSET;
    if (v.exists && v.type == KV_ZSET)
        exists = kv_z_member(key, m, mlen, score);

    chain = kv_tx_chain(pk, &n);
    for (i = 0; i < n; i++)
    {
        KVOp       *op = &kv_tx_ops[chain[i]];
        bool        isnew;
        double      r;

        switch (op->kind)
        {
            case KV_OP_ZADD:
                if (!isset || !kv_tx_same_member(op, m, mlen))
                    break;
                if (kv_tx_zadd_rules(exists, *score, op->score, op->cond, false, &isnew, &r))
                {
                    exists = true;
                    *score = r;
                }
                break;
            case KV_OP_ZREM:
                if (isset && kv_tx_same_member(op, m, mlen))
                    exists = false;
                break;
            case KV_OP_ZREMRANGE:
                if (isset && exists && *score >= op->score && *score <= op->score2)
                    exists = false;
                break;
            case KV_OP_DEL:
                isset = true;       /* the key is gone: an empty set from here */
                exists = false;
                break;
            case KV_OP_EXPIRE:
            case KV_OP_PERSIST:
                break;
            default:
                isset = false;      /* the key holds something else now */
                exists = false;
                break;
        }
    }
    pfree(chain);
    if (!isset)
        kv_wrongtype();
    return exists;
}

/* zadd, zincrby (what KV_ZW_ADD) and zrem (KV_ZW_REM), recorded for commit. */
bool
kv_tx_zwrite(const KVKey *key, int what, const char *m, Size mlen,
             double score, int flags, double *result)
{
    KVPending  *pk = kv_tx_key(key, true);
    double      cur = 0;
    bool        exists = kv_tx_zmember(pk, key, m, mlen, &cur);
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
    op->data = kv_tx_copy(m, mlen);
    op->len = mlen;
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

/* Copy a key's set out of the store and replay the transaction's writes. */
static void
kv_tx_zmaterialize(KVPending *pk, const KVKey *key, KVZView *view)
{
    KVView      v;
    bool        isset;
    int64       cap;
    int         n;
    int        *chain;
    int         i;

    kv_tx_base(key, &v);
    isset = !v.exists || v.type == KV_ZSET;
    view->count = 0;
    view->items = NULL;
    if (v.exists && v.type == KV_ZSET)
        (void) kv_z_copy(key, view);
    cap = Max(view->count, 4);
    if (view->items == NULL)
        view->items = palloc(sizeof(KVZItem) * cap);

    chain = kv_tx_chain(pk, &n);
    for (i = 0; i < n; i++)
    {
        KVOp       *op = &kv_tx_ops[chain[i]];
        int64       j;
        int64       k;
        bool        isnew;
        double      r;

        switch (op->kind)
        {
            case KV_OP_ZADD:
                if (!isset)
                    break;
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
                if (!isset)
                    break;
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
            case KV_OP_DEL:
                isset = true;
                view->count = 0;
                break;
            case KV_OP_EXPIRE:
            case KV_OP_PERSIST:
                break;
            default:
                isset = false;
                view->count = 0;
                break;
        }
    }
    pfree(chain);
    if (!isset)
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

    kv_tx_zmaterialize(pk, key, &view);
    *count = 0;
    for (i = 0; i < view.count; i++)
        if (view.items[i].score >= min && view.items[i].score <= max)
            (*count)++;
    op = kv_tx_add(pk, KV_OP_ZREMRANGE);
    op->score = min;
    op->score2 = max;
}

/*
 * A sorted set as this transaction sees it, if it has writes pending for the
 * key; false if it has none (read the store). A missing key is an empty set;
 * another kind of value is an error.
 */
bool
kv_tx_zlookup(const KVKey *key, KVZView *view)
{
    KVPending  *pk = kv_tx_key(key, false);

    if (pk == NULL || pk->last < 0)
        return false;
    kv_tx_zmaterialize(pk, key, view);
    return true;
}

/* ---------------------------------------------------------------------
 * Commit and rollback
 * ---------------------------------------------------------------------
 */

/* Before the commit: allocate every set's value, which may evict, or fail. */
static void
kv_tx_prepare(void)
{
    int         i;

    for (i = 0; i < kv_tx_nops; i++)
    {
        KVOp       *op = &kv_tx_ops[i];
        KVKey       key;

        if (op->kind != KV_OP_SET || DsaPointerIsValid(op->prealloc))
            continue;
        kv_tx_keyof(op->pk, &key);
        op->prealloc = kv_alloc_copy(&key, op->data, op->len);
    }
}

/* After an abort: give back what kv_tx_prepare allocated. */
static void
kv_tx_unprepare(void)
{
    int         i;

    for (i = 0; i < kv_tx_nops; i++)
    {
        KVOp       *op = &kv_tx_ops[i];

        if (DsaPointerIsValid(op->prealloc))
        {
            KVKey       key;

            kv_tx_keyof(op->pk, &key);
            kv_free(op->prealloc, KV_BLOB_LEN(&key, op->len));
            op->prealloc = InvalidDsaPointer;
        }
    }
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

                (void) kv_z_add_one(&key, op->data, op->len, op->score, op->cond, &r);
            }
            break;
        case KV_OP_ZREM:
            (void) kv_z_rem_one(&key, op->data, op->len);
            break;
        case KV_OP_ZREMRANGE:
            (void) kv_z_remrange_one(&key, op->score, op->score2);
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
            if (DsaPointerIsValid(op->prealloc))
            {
                KVKey       key;

                kv_tx_keyof(op->pk, &key);
                kv_free(op->prealloc, KV_BLOB_LEN(&key, op->len));
                op->prealloc = InvalidDsaPointer;
            }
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

        op->pk->last = op->prev;
    }
}

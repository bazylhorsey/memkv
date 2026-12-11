/*
 * memkv.h - what memkv's source files share.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#ifndef MEMKV_H
#define MEMKV_H

#include "postgres.h"

#include "fmgr.h"
#include "miscadmin.h"
#include "port/atomics.h"
#include "storage/lwlock.h"
#include "utils/array.h"
#include "utils/dsa.h"
#include "utils/timestamp.h"
#include "varatt.h"

#include "compat.h"
#include "kvhash.h"

#define KV_NEVER    PG_INT64_MAX    /* expires_at for keys with no TTL */
#define KV_LARGE_STORE 65536        /* keys: see kv_store_is_large() */
#define KV_SMALL_ALLOC 8192         /* bytes: up to this, the DSA's size classes */
#define KV_INT_BUF  32              /* room for any int64 as text */

/* Valkey's maxmemory-policy names, less the LFU ones. */
typedef enum KVEvictionPolicy
{
    KV_EVICT_NONE,                  /* error when full (after dropping expired) */
    KV_EVICT_ALLKEYS_LRU,           /* evict any key, least recently used first */
    KV_EVICT_VOLATILE_LRU,          /* the same, but only keys that have a TTL */
    KV_EVICT_VOLATILE_TTL,          /* keys with a TTL, the soonest to expire first */
    KV_EVICT_ALLKEYS_RANDOM,        /* any key, in no order */
    KV_EVICT_VOLATILE_RANDOM        /* keys with a TTL, in no order */
} KVEvictionPolicy;

typedef enum KVType
{
    KV_STRING = 0,
    KV_HASH = 1,
    KV_BUCKET = 2,                  /* a rate limiter: one int64 */
    KV_ZSET = 3,                    /* a sorted set: see zset.c */
    KV_SET = 4,                     /* a set: a sorted set whose scores are all 0 */
    KV_LIST = 5                     /* a list: see list.c */
} KVType;

#define KV_NTYPES 6

/* What a string was stored as, which decides how it reads back. */
typedef enum KVFormat
{
    KV_FMT_TEXT = 0,                /* text: valid in the database encoding */
    KV_FMT_BYTEA = 1,               /* bytes */
    KV_FMT_JSONB = 2                /* jsonb, in its binary form */
} KVFormat;

/* set's nx and xx */
typedef enum KVSetCond
{
    KV_SET_ALWAYS,
    KV_SET_NX,                      /* only if the key doesn't exist */
    KV_SET_XX                       /* only if the key exists */
} KVSetCond;

/* the writes to a hash */
typedef enum KVHashOp
{
    KV_H_SET,
    KV_H_DEL,
    KV_H_INCR
} KVHashOp;

/*
 * A key's value as a transaction sees it (tx.c): a copy, not the store's.
 * data is a string's bytes, a hash's blob, or a limiter's int64.
 */
typedef struct KVView
{
    bool        exists;
    uint8       type;               /* KVType */
    uint8       fmt;                /* KVFormat */
    char       *data;
    Size        len;
    TimestampTz expires_at;
    bool        maybe_empty;        /* tx.c: a set it has removed members from */
} KVView;

/* Whose keys a session sees: its database's, or the server's shared ones. */
typedef enum KVScope
{
    KV_SCOPE_DATABASE,
    KV_SCOPE_SERVER
} KVScope;

/*
 * The index key: a 128-bit hash of the key bytes, seeded per store. The full
 * key is kept next to the value and compared on every lookup.
 */
typedef struct KVHash
{
    uint64      w[2];
} KVHash;

/*
 * A key as the caller gave it, plus its hash. The bytes belong to the caller.
 * dboid is the database whose key it is, or InvalidOid for a key in the
 * server-wide scope: two databases can each have a key 'x', and they are two
 * keys.
 */
typedef struct KVKey
{
    KVHash      hash;
    Oid         dboid;
    const char *data;
    Size        len;
} KVKey;

/*
 * An entry's allocation holds the key's database, then the key's bytes, then
 * the value's space: KV_BLOB_LEN(key, vcap) bytes in all.
 */
#define KV_KEY_PREFIX       ((Size) sizeof(Oid))
#define KV_BLOB_LEN(key, vlen)  (KV_KEY_PREFIX + (key)->len + (Size) (vlen))

typedef struct KVEntry
{
    KVHash      hash;               /* hash key: must be first */
    dsa_pointer data;               /* key bytes, then value bytes, in kv_dsa */
    uint32      klen;               /* length of the key at the start of data */
    uint32      len;                /* length of the value after the key */
    uint32      vcap;               /* bytes allocated for the value (>= len) */
    uint8       type;               /* KVType */
    uint8       fmt;                /* KVFormat, for strings */
    TimestampTz expires_at;
    uint64      version;            /* changes whenever value changes */
    pg_atomic_uint64 atime;         /* last access; written under a shared lock */
} KVEntry;

/*
 * Counters that one backend updates often. Each backend has its own slot, on
 * its own cache line, indexed by its ProcNumber; only that backend writes it,
 * and readers add up all the slots. A slot keeps its counts when its backend
 * exits, so the sums never go backwards.
 */
typedef struct KVSlot
{
    pg_atomic_uint64 hits;
    pg_atomic_uint64 misses;
    pg_atomic_uint64 alloc_bytes;   /* allocated from the store, rounded as the DSA does */
    pg_atomic_uint64 freed_bytes;   /* given back to it */
    char        pad[PG_CACHE_LINE_SIZE - 4 * sizeof(pg_atomic_uint64)];
} KVSlot;

/*
 * Freed blocks of one size, kept for the next allocation of that size instead
 * of going back to the DSA. When memory is nearly full and keys are evicted in
 * no particular order, every DSA superblock ends up with a few free objects,
 * and the DSA then looks through all of them, under its lock, for nearly every
 * allocation. Taking a freed block from a list is constant time. Each size
 * class has a few lists, each with its own lock, so writers and the worker
 * don't queue on one. The first bytes of a free block point to the next.
 */
#define KV_NCLASSES         36      /* the DSA's size classes up to 8 kB */
#define KV_FREELIST_SHARDS  8

typedef struct KVFreeList
{
    LWLock      lock;
    dsa_pointer head;
    uint64      count;
} KVFreeList;

typedef union KVFreeListPadded
{
    KVFreeList  list;
    char        pad[PG_CACHE_LINE_SIZE];
} KVFreeListPadded;

/*
 * Server-wide state, in a small named DSM segment. The store itself is a DSA
 * that its creator makes and pins; everyone else attaches to it by handle.
 */
typedef struct KVShared
{
    pg_atomic_uint64 evicted;
    pg_atomic_uint64 expired;
    pg_atomic_uint64 version;       /* hands out blocks of KVEntry.version */
    uint64      hash_seed;          /* random, so nobody can craft collisions */
    dsa_handle  store_handle;       /* the DSA holding keys, values and index */
    kvh_handle  index_handle;       /* the index, which lives in that DSA */
    int         store_tranche;      /* LWLock tranches: the DSA's own, */
    int         index_tranche;      /* the index's partitions, */
    int         reclaim_tranche;    /* reclaim_lock's, */
    int         freelist_tranche;   /* and the free lists' */
    LWLock      reclaim_lock;       /* one backend at a time does a full round */
    pg_atomic_uint64 evict_hint;    /* live keys the last full scan saw */
    pg_atomic_uint32 evict_cursor;  /* next index partition a writer evicts from */

    /*
     * Memory pressure. A write that can't get memory counts itself here and
     * wakes the worker. fill_mark is how much was in use (by the byte counts
     * in the slots) the last time that happened: about as full as the store
     * gets under its current mix of sizes. The worker evicts to stay a little
     * under it. Zero until the store first fills up.
     */
    pg_atomic_uint64 alloc_fails;
    pg_atomic_uint64 fill_mark;
    pg_atomic_uint64 cap_bytes;         /* the cap the store was last set to */
    pg_atomic_uint64 used_approx;       /* bytes in use, give or take what
                                         * backends haven't added in yet */

    /* where evictions happen, for stats() and tuning */
    pg_atomic_uint64 slices;            /* slices writes evicted from */
    pg_atomic_uint64 rounds;            /* full rounds writes ran */
    pg_atomic_uint64 worker_evicted;    /* keys the worker evicted */

    /* the background worker (worker.c) */
    pg_atomic_uint32 worker_registered; /* a registration exists */
    pg_atomic_uint32 worker_pid;        /* the running worker, 0 if none */
    pg_atomic_uint32 worker_procno;     /* its ProcNumber, to wake it */
    pg_atomic_uint64 worker_retry_at;   /* don't register again before this */
    pg_atomic_uint64 sweeps;            /* full scans the worker has done */
    pg_atomic_uint64 last_sweep;        /* when the last one ended */
    pg_atomic_uint32 pause_requests;    /* backends that want the worker still */
    pg_atomic_uint32 worker_parked;     /* it is, and changes nothing */

    KVFreeListPadded freelists[KV_NCLASSES][KV_FREELIST_SHARDS];

    int         nslots;             /* entries in slots[] */
    KVSlot      slots[FLEXIBLE_ARRAY_MEMBER];
} KVShared;

/*
 * An entry's allocation, captured so that it can be given back once no lock is
 * held: the key bytes followed by the value's space.
 */
typedef struct KVBlob
{
    dsa_pointer p;                  /* InvalidDsaPointer: nothing to free */
    Size        len;                /* bytes it was allocated with */
    uint32      klen;               /* its key's length: the value is after it */
    uint8       type;               /* KVType of what it held */
} KVBlob;

/*
 * An eviction candidate, copied out of the index during a scan. atime is what
 * the policy orders candidates by, lowest first: for the LRU policies the
 * time the key was last used, and see kv_evict_rank() for the others.
 */
typedef struct KVCandidate
{
    TimestampTz atime;
    KVHash      hash;
} KVCandidate;

/* settings */
extern int  kv_max_memory_mb;
extern int  kv_eviction_policy;
extern int  kv_scope;
extern bool kv_worker_enabled;
extern int  kv_sweep_interval_ms;

/* the store, once attached */
extern dsa_area *kv_dsa;
extern kvh_table *kv_index;
extern KVShared *kv_shared;

/* memkv.c: the store */
extern void kv_attach(void);
extern void kv_attach_store(void);
extern KVSlot *kv_my_slot(void);
extern uint64 kv_next_version(void);
extern void kv_hash_bytes(Oid dboid, const char *data, Size len, KVHash *h);
extern void kv_key(text *t, KVKey *k);
extern void kv_key_bytes(const char *data, Size len, KVKey *k);
extern KVEntry *kv_find(const KVKey *key, bool exclusive);
extern KVEntry *kv_insert(const KVKey *key, dsa_pointer newval, Size newlen,
                          bool *found);
extern KVBlob kv_store(KVEntry *e, bool found, dsa_pointer newval,
                       const KVKey *key, Size len, Size vcap, KVType type,
                       KVFormat fmt, TimestampTz now);
extern void kv_remove_expired(const KVKey *key);
extern TimestampTz kv_expiry(Datum ttl);
extern bool kv_parse_int64(const char *s, Size len, int64 *out);
pg_noreturn extern void kv_wrongtype(void);
pg_noreturn extern void kv_refuse_in_tx(const char *what);

/* memkv.c: memory */
extern Size kv_dsa_size(Size request);
extern dsa_pointer kv_alloc(Size len);
extern dsa_pointer kv_alloc_blob(const KVKey *key, Size vlen);
extern dsa_pointer kv_alloc_copy(const KVKey *key, const char *data, Size len);
extern void kv_free(dsa_pointer p, Size len);
extern void kv_blob_free(KVBlob blob);
extern dsa_pointer kv_raw_alloc(Size size, int flags);
extern void kv_raw_free(dsa_pointer p, Size size);
extern int64 kv_freelists_drain(void);

/* memkv.c: eviction, also used by the worker */
typedef struct KVScan
{
    KVCandidate *pool;              /* max-heap, then sorted oldest first */
    int         pool_cap;
    int         npool;
    KVHash     *expired;            /* keys seen expired */
    int         nexpired;
    int         expired_cap;
    int64       neligible;          /* live keys the policy may evict */
    TimestampTz newer_than;         /* only offer keys used after this */
    uint64      salt;               /* the random policies: this scan's order */
} KVScan;

extern void kv_scan_init(KVScan *sc, int pool_cap);
extern void kv_scan_reset(KVScan *sc);
extern void kv_scan_partition(KVScan *sc, int partition, TimestampTz now);
extern void kv_scan_finish(KVScan *sc);
extern int64 kv_drop_expired(KVScan *sc);
extern int64 kv_evict_candidates(KVScan *sc, int *pos, int64 want);
extern void kv_scan_free(KVScan *sc);
extern int  kv_pool_size(void);
extern bool kv_store_is_large(void);
extern uint64 kv_used_bytes(void);
extern bool kv_policy_is_lru(void);
extern int64 kv_drop_gone_databases(void);
extern int64 kv_cardinality(const KVKey *key, uint8 *type);

/* strings.c: one key at a time, straight to the store */
extern bool kv_set_one(const KVKey *key, const char *data, Size len,
                       KVFormat fmt, TimestampTz expires_at, KVSetCond cond,
                       dsa_pointer prealloc);
extern bool kv_del_one(const KVKey *key);
extern int64 kv_incr_one(const KVKey *key, int64 amount);
extern bool kv_expire_one(const KVKey *key, TimestampTz at);
extern bool kv_persist_one(const KVKey *key);
extern text *kv_get_text_value(const KVKey *key);
extern struct varlena *kv_get_jsonb_value(const KVKey *key);  /* a Jsonb */
extern text *kv_get_text_lenient(const KVKey *key);
extern int  kv_varlena_array(ArrayType *arr, const char *what, Oid elmtype,
                             Datum **elems);
extern const char *kv_type_name(uint8 type);

/* zset.c */
#define KV_Z_NX     0x01            /* zadd: only add new members */
#define KV_Z_XX     0x02            /* only update existing ones */
#define KV_Z_GT     0x04            /* only raise a score */
#define KV_Z_LT     0x08            /* only lower one */
#define KV_Z_INCR   0x10            /* add the score to the current one (zincrby) */

#define KV_ZW_ADD   1               /* kv_tx_zwrite: zadd, zincrby */
#define KV_ZW_REM   2               /* zrem */

/* A sorted set's member, copied out of the store (for a transaction's view). */
typedef struct KVZItem
{
    double      score;
    char       *member;
    Size        mlen;
} KVZItem;

/* A sorted set as a transaction sees it: its members in order. */
typedef struct KVZView
{
    int64       count;
    KVZItem    *items;
} KVZView;

/* the type argument: KV_ZSET, or KV_SET for a set (scores all 0) */
extern bool kv_z_add_one(const KVKey *key, const char *m, Size mlen, double score,
                         int flags, double *result, KVType type);
extern bool kv_z_rem_one(const KVKey *key, const char *m, Size mlen, KVType type);
extern int64 kv_z_remrange_one(const KVKey *key, double min, double max);
extern bool kv_z_copy(const KVKey *key, KVZView *view, KVType type);
extern bool kv_z_member(const KVKey *key, const char *m, Size mlen, double *score,
                        KVType type);
extern int64 kv_z_count(const KVKey *key, KVType type);
extern void kv_z_free(const char *value);
extern void kv_z_verify(const char *value, Size len, KVType type,
                        void (*report) (void *arg, const char *problem), void *arg,
                        void (*node) (void *arg, dsa_pointer p), void *nodearg);
extern void kv_make_room_for(Size size);
extern int64 kv_z_count_between(const KVKey *key, double min, double max);

/* list.c */

/* A list element pushed in a transaction (for its view). */
typedef struct KVLItem
{
    char       *data;
    Size        len;
} KVLItem;

/*
 * A list as a transaction sees it: the store's list (if store; read it when
 * needed), with the elements the transaction has pushed at either end.
 */
typedef struct KVLView
{
    bool        store;              /* the store's list is in the middle */
    int64       nleft;              /* pushed at the head: left[0] comes first */
    KVLItem    *left;
    int64       nright;             /* pushed at the tail: right[nright - 1] comes last */
    KVLItem    *right;
} KVLView;

extern dsa_pointer kv_l_node_new(const char *data, Size len);
extern void kv_l_node_free(dsa_pointer np);
extern int64 kv_l_push_one(const KVKey *key, bool left, const char *data, Size len,
                           dsa_pointer prealloc);
extern int64 kv_l_len(const KVKey *key);
extern void kv_l_free(const char *value);
extern void kv_l_verify(const char *value, Size len,
                        void (*report) (void *arg, const char *problem), void *arg,
                        void (*node) (void *arg, dsa_pointer p), void *nodearg);

/* hashes.c */
extern bool kv_h_wellformed(const char *b, Size len);
extern uint32 kv_h_count(const char *b, Size len);
extern bool kv_h_lookup(const char *b, Size len, const char *field, uint32 flen,
                        const char **v, uint32 *vlen);
extern char *kv_h_rewrite(const char *b, Size len, const char *field, uint32 flen,
                          const char *v, uint32 vlen, Size *newlen, bool *existed);
extern bool kv_h_write(const KVKey *key, KVHashOp op, const char *field,
                       uint32 flen, const char *v, uint32 vlen, int64 amount,
                       int64 *incr_result);

/* tx.c: writes that wait for the commit */
extern bool kv_transactional;
extern void kv_tx_init(void);
extern bool kv_tx_enabled(void);
extern bool kv_tx_lookup(const KVKey *key, KVView *v);
extern bool kv_tx_set(const KVKey *key, const char *data, Size len,
                      KVFormat fmt, TimestampTz expires_at, KVSetCond cond);
extern bool kv_tx_del(const KVKey *key);
extern int64 kv_tx_incr(const KVKey *key, int64 amount);
extern bool kv_tx_expire(const KVKey *key, TimestampTz at);
extern bool kv_tx_persist(const KVKey *key);
extern bool kv_tx_hwrite(const KVKey *key, int hop, const char *field,
                         Size flen, const char *val, Size vlen, int64 amount,
                         int64 *incr_result);
extern bool kv_tx_zwrite(const KVKey *key, int what, const char *m, Size mlen,
                         double score, int flags, double *result, KVType type);
extern void kv_tx_zremrange(const KVKey *key, double min, double max,
                            double *count);
extern bool kv_tx_zlookup(const KVKey *key, KVZView *view, KVType type);
extern bool kv_tx_zprobe(const KVKey *key, KVType type, const char *m, Size mlen,
                         bool *exists, double *score);
extern int64 kv_tx_lpush(const KVKey *key, bool left, const char *data, Size len);
extern bool kv_tx_lcount(const KVKey *key, int64 *n);
extern bool kv_tx_llookup(const KVKey *key, KVLView *view);

/* worker.c */
extern void kv_worker_maybe_start(void);
extern void kv_worker_wake(void);
extern void kv_worker_pause(void);
extern void kv_worker_resume(void);
PGDLLEXPORT void memkv_worker_main(Datum arg);

/* counters */
static inline void
kv_count(pg_atomic_uint64 *counter, int64 n)
{
    if (n > 0)
        pg_atomic_fetch_add_u64(counter, (uint64) n);
}

/* Add to a counter in this backend's own slot: no atomic read-modify-write. */
static inline void
kv_slot_add(pg_atomic_uint64 *counter, uint64 n)
{
    pg_atomic_write_u64(counter, pg_atomic_read_u64(counter) + n);
}

static inline void
kv_count_hit(void)
{
    kv_slot_add(&kv_my_slot()->hits, 1);
}

static inline void
kv_count_miss(void)
{
    kv_slot_add(&kv_my_slot()->misses, 1);
}

static inline bool
kv_expired(const KVEntry *e, TimestampTz now)
{
    return e->expires_at <= now;
}

/*
 * Record an access. Safe under a shared lock: the store is atomic. A key used
 * again within a millisecond keeps its time: many backends reading one hot key
 * would otherwise all write its cache line, and a millisecond doesn't change
 * which keys are oldest.
 */
#define KV_TOUCH_US 1000

static inline void
kv_touch(KVEntry *e, TimestampTz now)
{
    if (now - (TimestampTz) pg_atomic_read_u64(&e->atime) >= KV_TOUCH_US)
        pg_atomic_write_u64(&e->atime, (uint64) now);
}

static inline TimestampTz
kv_atime(KVEntry *e)
{
    return (TimestampTz) pg_atomic_read_u64(&e->atime);
}

/* The database whose keys this session sees (InvalidOid: the server's). */
static inline Oid
kv_scope_dboid(void)
{
    return kv_scope == KV_SCOPE_SERVER ? InvalidOid : MyDatabaseId;
}

/* How many bytes an entry's allocation was made with. */
static inline Size
kv_entry_bloblen(const KVEntry *e)
{
    return KV_KEY_PREFIX + e->klen + e->vcap;
}

static inline KVBlob
kv_entry_blob(const KVEntry *e)
{
    KVBlob      b;

    b.p = e->data;
    b.len = kv_entry_bloblen(e);
    b.klen = e->klen;
    b.type = e->type;
    return b;
}

/* The start of an entry's allocation: its database, then key, then value. */
static inline char *
kv_entry_base(const KVEntry *e)
{
    return (char *) dsa_get_address(kv_dsa, e->data);
}

static inline Oid
kv_entry_dboid(const KVEntry *e)
{
    Oid         dboid;

    memcpy(&dboid, kv_entry_base(e), sizeof(Oid));
    return dboid;
}

static inline char *
kv_entry_key(const KVEntry *e)
{
    return kv_entry_base(e) + KV_KEY_PREFIX;
}

static inline char *
kv_entry_value(const KVEntry *e)
{
    return kv_entry_base(e) + KV_KEY_PREFIX + e->klen;
}

/*
 * Is this entry for this key, as opposed to another key with the same hash?
 * An entry with no allocation is one that was inserted and then never filled
 * in, because the write that made it raised an error first. Its fields are
 * zero, so it is already expired, and it is nobody's key.
 */
static inline bool
kv_entry_is(const KVEntry *e, const KVKey *key)
{
    const char *base;

    if (!DsaPointerIsValid(e->data))
        return false;
    base = kv_entry_base(e);
    return e->klen == key->len &&
        memcmp(base, &key->dboid, sizeof(Oid)) == 0 &&
        memcmp(base + KV_KEY_PREFIX, key->data, key->len) == 0;
}

/*
 * Fill in the start of a new allocation for a key, its database and bytes,
 * and return where the value goes.
 */
static inline char *
kv_blob_init(char *p, const KVKey *key)
{
    memcpy(p, &key->dboid, sizeof(Oid));
    memcpy(p + KV_KEY_PREFIX, key->data, key->len);
    return p + KV_KEY_PREFIX + key->len;
}

#endif                          /* MEMKV_H */

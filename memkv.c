/*
 * memkv.c - a key-value store in PostgreSQL shared memory: the store itself.
 *
 * Runs on PostgreSQL 17, 18 and 19, without shared_preload_libraries: the
 * store is found by name in the DSM registry and made by its first user.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 *
 * Everything lives in one DSA, so memkv.max_memory caps all of it. The index
 * is a hash table (kvhash.c, memkv's copy of PostgreSQL's dshash) keyed by a
 * 128-bit hash of the key, and each entry points at one allocation holding
 * the key bytes followed by the value bytes. The full key is compared on every
 * lookup, so a hash collision can never return or overwrite another key's
 * value.
 *
 * When the store is full, memkv drops expired keys first and then evicts the
 * least recently used keys the policy allows (memkv.eviction_policy). Most of
 * that is done ahead of time by a background worker (worker.c); this file has
 * what a write does when it can't wait for the worker.
 *
 * The commands are in strings.c, hashes.c and ratelimit.c.
 */
#include "memkv.h"

#include <limits.h>

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "common/hashfn.h"
#include "common/int.h"
#include "common/pg_prng.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/dsm_registry.h"
#include "storage/ipc.h"
#include "storage/proc.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"

PG_MODULE_MAGIC;

/*
 * The name of the store's shared state in the DSM registry. It changes
 * whenever the layout of anything in shared memory does, so that two builds
 * of memkv loaded in one server (an upgrade, with old backends still running)
 * never share a store they would read differently.
 */
#define KV_SEGMENT_NAME "memkv 0.2 store"

/*
 * Eviction tuning. An eviction round looks at keys, drops the expired ones,
 * and evicts about 1/16 of the keys the policy allows it to evict (at least
 * one), oldest first. Evicting a share rather than a fixed handful is what
 * keeps a store with millions of keys from scanning constantly.
 *
 * A write that can't get memory first evicts from slices of the index: one
 * lock partition, 1/128 of it, at a time, so that it never waits for more
 * than a slice to be scanned. The background worker normally keeps memory
 * free so that writes don't get here at all. Only if a few slices don't free
 * memory the write can use (a large value, or a mix of sizes that changed)
 * does it fall back to rounds over the whole index, one backend at a time,
 * doubling what each round evicts. Small stores skip the slices: a round over
 * all of them is quick, and evicts the oldest keys exactly.
 */
#define KV_EVICT_SHIFT      4       /* evict neligible >> 4 per round */
#define KV_EVICT_POOL_MIN   4096    /* fewest candidates a round can pick from */
#define KV_EVICT_POOL_MAX   262144  /* most (6 MB), so the heap stays modest */
#define KV_EVICT_STALLS     8       /* give up after this many empty rounds */
#define KV_SLICE_TRIES      4       /* slices a write tries before a full round */
#define KV_VERSION_BLOCK    1024    /* versions a backend takes at a time */

static const struct config_enum_entry kv_scope_options[] = {
    {"database", KV_SCOPE_DATABASE, false},
    {"server", KV_SCOPE_SERVER, false},
    {NULL, 0, false}
};

static const struct config_enum_entry kv_eviction_options[] = {
    {"noeviction", KV_EVICT_NONE, false},
    {"allkeys-lru", KV_EVICT_ALLKEYS_LRU, false},
    {"volatile-lru", KV_EVICT_VOLATILE_LRU, false},
    {"volatile-ttl", KV_EVICT_VOLATILE_TTL, false},
    {"allkeys-random", KV_EVICT_ALLKEYS_RANDOM, false},
    {"volatile-random", KV_EVICT_VOLATILE_RANDOM, false},
    {NULL, 0, false}
};

/* settings */
int         kv_max_memory_mb = 64;
int         kv_eviction_policy = KV_EVICT_ALLKEYS_LRU;
int         kv_scope = KV_SCOPE_DATABASE;
bool        kv_worker_enabled = true;
int         kv_sweep_interval_ms = 10000;

/* the store */
dsa_area   *kv_dsa = NULL;          /* keys, values and the index */
kvh_table  *kv_index = NULL;        /* key index */
KVShared   *kv_shared = NULL;       /* counters, seed, handles, slots */

static int  kv_applied_mb = -1;

/*
 * This backend's allocations less frees not yet added to used_approx. It is
 * added in every KV_USED_BATCH bytes, and when the backend exits, so the
 * shared figure is off by at most that much per backend.
 */
#define KV_USED_BATCH   16384
static int64 kv_used_local = 0;
static bool kv_used_exit_set = false;

/*
 * The store's LWLock tranches, in a separate small segment made before the
 * store's. Making the store can fail (no room in /dev/shm, say) and be tried
 * again; the tranches must be made only once, because each one made uses up
 * one of a fixed number the server has for every extension.
 */
typedef struct KVTranches
{
    int         store;
    int         index;
    int         reclaim;
    int         freelist;
} KVTranches;

static KVTranches *kv_tranches = NULL;

/*
 * The databases that have used the store, in a small segment of its own. Keys
 * belong to a database, and nothing tells memkv when one is dropped, so each
 * backend notes its database here the first time it makes a key, and the
 * worker (or sweep()) checks these against pg_database and deletes the keys of
 * the ones that are gone (kv_drop_gone_databases). 0 is an empty slot. If
 * there are ever more databases than slots, overflow is set, and the check
 * finds the databases by reading every key instead.
 *
 * It is not part of KVShared so that the store's layout, and with it
 * KV_SEGMENT_NAME, stays what 0.2 made it.
 */
#define KV_DB_SEGMENT_NAME  "memkv databases"
#define KV_DB_SLOTS         1024

typedef struct KVDatabases
{
    pg_atomic_uint32 overflow;
    pg_atomic_uint32 oids[KV_DB_SLOTS];
} KVDatabases;

static KVDatabases *kv_dbs = NULL;
static Oid  kv_db_noted = InvalidOid;   /* the database this backend has noted */
static uint64 kv_version_next = 0;  /* this backend's block of versions */
static uint64 kv_version_end = 0;

#ifdef USE_ASSERT_CHECKING
static bool kv_test_weak_hash = false;  /* test only: see _PG_init */
static int  kv_test_reclaim = 0;        /* test only: see _PG_init */
#endif

static dsa_pointer kv_index_alloc(size_t size, int flags, void *arg);
static void kv_index_free(dsa_pointer dp, size_t size, void *arg);

/* The key is already a good hash, so some of its bits will do for the index. */
static kvh_hash
kv_index_hash(const void *v, size_t size, void *arg)
{
    uint32      h;

    memcpy(&h, v, sizeof(h));
    return h;
}

static int
kv_index_cmp(const void *a, const void *b, size_t size, void *arg)
{
    return memcmp(a, b, size);
}

static void
kv_index_copy(void *dest, const void *src, size_t size, void *arg)
{
    memcpy(dest, src, size);
}

static const kvh_parameters kv_params = {
    .key_size = sizeof(KVHash),
    .entry_size = sizeof(KVEntry),
    .compare_function = kv_index_cmp,
    .hash_function = kv_index_hash,
    .copy_function = kv_index_copy,
    .alloc_function = kv_index_alloc,
    .free_function = kv_index_free,
    /* tranche_id comes from KVShared.index_tranche */
};

PG_FUNCTION_INFO_V1(kv_sweep);
PG_FUNCTION_INFO_V1(kv_flush);
PG_FUNCTION_INFO_V1(kv_stats);
PG_FUNCTION_INFO_V1(kv_info);
PG_FUNCTION_INFO_V1(kv_flushdb);
PG_FUNCTION_INFO_V1(kv_flushall);
PG_FUNCTION_INFO_V1(kv_scan);
PG_FUNCTION_INFO_V1(kv_keys);
PG_FUNCTION_INFO_V1(kv_dbsize);
PG_FUNCTION_INFO_V1(kv_verify);

void
_PG_init(void)
{
    DefineCustomIntVariable("memkv.max_memory",
                            "Cap on the shared memory memkv uses for keys, values and index.",
                            NULL, &kv_max_memory_mb,
                            64, 1, INT_MAX,
                            PGC_SIGHUP, GUC_UNIT_MB,
                            NULL, NULL, NULL);
    DefineCustomEnumVariable("memkv.eviction_policy",
                             "What memkv does when memkv.max_memory is reached.",
                             "noeviction errors; allkeys-lru evicts the least "
                             "recently used keys and allkeys-random any keys; "
                             "volatile-lru, volatile-random and volatile-ttl "
                             "(soonest to expire first) evict only keys that "
                             "have a TTL.",
                             &kv_eviction_policy,
                             KV_EVICT_ALLKEYS_LRU, kv_eviction_options,
                             PGC_SIGHUP, 0,
                             NULL, NULL, NULL);
    DefineCustomEnumVariable("memkv.scope",
                             "Whose keys a session sees: its database's, or "
                             "the server's.",
                             "database (the default) gives every database its "
                             "own keys; server is one set of keys that every "
                             "database with it set shares. Only a superuser "
                             "can change it, for example with ALTER DATABASE "
                             "or ALTER ROLE ... SET.",
                             &kv_scope,
                             KV_SCOPE_DATABASE, kv_scope_options,
                             PGC_SUSET, 0,
                             NULL, NULL, NULL);
    DefineCustomBoolVariable("memkv.transactional",
                             "Make memkv's writes take effect when the "
                             "transaction commits, and not at all if it rolls back.",
                             "Reads in the transaction see its own writes. "
                             "rate_limit() is never deferred.",
                             &kv_transactional, false,
                             PGC_USERSET, 0,
                             NULL, NULL, NULL);
    DefineCustomBoolVariable("memkv.worker",
                             "Run a background worker that drops expired keys "
                             "and evicts ahead of writes.",
                             "It is started on first use and needs one of "
                             "max_worker_processes. Without it, writes evict "
                             "for themselves and expired keys wait for sweep().",
                             &kv_worker_enabled, true,
                             PGC_SIGHUP, 0,
                             NULL, NULL, NULL);
    DefineCustomIntVariable("memkv.sweep_interval",
                            "How often the background worker drops expired keys.",
                            "0 turns the periodic sweep off; the worker still "
                            "evicts ahead of writes.",
                            &kv_sweep_interval_ms,
                            10000, 0, INT_MAX,
                            PGC_SIGHUP, GUC_UNIT_MS,
                            NULL, NULL, NULL);
#ifdef USE_ASSERT_CHECKING
    /*
     * Cut every key hash to one bit so that keys collide, to test collision
     * handling. Only exists in assertion builds. Flush the store before and
     * after changing it: entries made under another hash can't be found.
     */
    DefineCustomBoolVariable("memkv.test_weak_hash",
                             "Test only: keep one bit of each key hash.",
                             NULL, &kv_test_weak_hash, false,
                             PGC_SIGHUP, GUC_NOT_IN_SAMPLE,
                             NULL, NULL, NULL);

    /*
     * Make every eviction round behave as if keys kept expiring while it ran:
     * 1 pretends one key was dropped, 2 pretends the same and then frees
     * nothing at all, so a write that needs memory loops until it is
     * cancelled. For testing that such a loop ends or can be interrupted.
     */
    DefineCustomIntVariable("memkv.test_reclaim",
                            "Test only: make eviction rounds see phantom expiry.",
                            NULL, &kv_test_reclaim, 0, 0, 2,
                            PGC_USERSET, GUC_NOT_IN_SAMPLE,
                            NULL, NULL, NULL);
#endif
    MarkGUCPrefixReserved("memkv");
    kv_tx_init();
}

/* ---------------------------------------------------------------------
 * Making and attaching to the store
 * ---------------------------------------------------------------------
 */

static void
kv_tranches_init(KV_SEGMENT_INIT_ARGS)
{
    KVTranches *t = (KVTranches *) ptr;

    t->store = kv_new_tranche("memkv_store");
    t->index = kv_new_tranche("memkv_index");
    t->reclaim = kv_new_tranche("memkv_reclaim");
    t->freelist = kv_new_tranche("memkv_freelist");
}

/* Give the store's LWLock tranches their names in this backend (before PG 19). */
static void
kv_name_tranches(KVShared *s)
{
    kv_name_tranche(s->store_tranche, "memkv_store");
    kv_name_tranche(s->index_tranche, "memkv_index");
    kv_name_tranche(s->reclaim_tranche, "memkv_reclaim");
    kv_name_tranche(s->freelist_tranche, "memkv_freelist");
}

/* One slot for every process that can have a ProcNumber. */
static int
kv_nslots(void)
{
    return (int) ProcGlobal->allProcCount;
}

static Size
kv_shared_size(void)
{
    return add_size(offsetof(KVShared, slots),
                    mul_size(sizeof(KVSlot), kv_nslots()));
}

/*
 * Runs once per server, in the first backend to use the store, while that
 * backend holds the store's entry in the DSM registry. It makes the DSA that
 * holds everything, and the index inside it, so memkv.max_memory covers the
 * index too.
 *
 * If this fails, the registry forgets the segment and the next caller starts
 * again (from PostgreSQL 17.8 and 18.2, and in 19: older minor releases kept
 * a half-made segment, which memkv can't recover from without a restart);
 * the DSA is only pinned at the end, so a failed attempt doesn't leave one
 * behind. The callback runs in TopMemoryContext.
 */
static void
kv_shared_init(KV_SEGMENT_INIT_ARGS)
{
    KVShared   *s = (KVShared *) ptr;
    kvh_parameters params = kv_params;
    dsa_area   *area;
    kvh_table  *index;
    int         i;

    memset(s, 0, kv_shared_size());
    pg_atomic_init_u64(&s->evicted, 0);
    pg_atomic_init_u64(&s->expired, 0);
    pg_atomic_init_u64(&s->version, 0);
    pg_atomic_init_u64(&s->evict_hint, 0);
    pg_atomic_init_u32(&s->evict_cursor, 0);
    pg_atomic_init_u64(&s->alloc_fails, 0);
    pg_atomic_init_u64(&s->fill_mark, 0);
    pg_atomic_init_u64(&s->cap_bytes, (uint64) kv_max_memory_mb * 1024 * 1024);
    pg_atomic_init_u64(&s->used_approx, 0);
    pg_atomic_init_u64(&s->slices, 0);
    pg_atomic_init_u64(&s->rounds, 0);
    pg_atomic_init_u64(&s->worker_evicted, 0);
    pg_atomic_init_u32(&s->worker_registered, 0);
    pg_atomic_init_u32(&s->worker_pid, 0);
    pg_atomic_init_u32(&s->worker_procno, 0);
    pg_atomic_init_u64(&s->worker_retry_at, 0);
    pg_atomic_init_u64(&s->sweeps, 0);
    pg_atomic_init_u64(&s->last_sweep, 0);
    pg_atomic_init_u32(&s->pause_requests, 0);
    pg_atomic_init_u32(&s->worker_parked, 0);
    s->nslots = kv_nslots();
    for (i = 0; i < s->nslots; i++)
    {
        pg_atomic_init_u64(&s->slots[i].hits, 0);
        pg_atomic_init_u64(&s->slots[i].misses, 0);
        pg_atomic_init_u64(&s->slots[i].alloc_bytes, 0);
        pg_atomic_init_u64(&s->slots[i].freed_bytes, 0);
    }

    if (!pg_strong_random(&s->hash_seed, sizeof(s->hash_seed)))
        s->hash_seed = (uint64) GetCurrentTimestamp() ^
            ((uint64) MyProcPid << 32);

    s->store_tranche = kv_tranches->store;
    s->index_tranche = kv_tranches->index;
    s->reclaim_tranche = kv_tranches->reclaim;
    s->freelist_tranche = kv_tranches->freelist;
    kv_name_tranches(s);
    LWLockInitialize(&s->reclaim_lock, s->reclaim_tranche);
    for (i = 0; i < KV_NCLASSES; i++)
    {
        int         j;

        for (j = 0; j < KV_FREELIST_SHARDS; j++)
        {
            KVFreeList *fl = &s->freelists[i][j].list;

            LWLockInitialize(&fl->lock, s->freelist_tranche);
            fl->head = InvalidDsaPointer;
            fl->count = 0;
        }
    }

    area = dsa_create(s->store_tranche);
    dsa_set_size_limit(area, (size_t) kv_max_memory_mb * 1024 * 1024);

    /*
     * The index allocates through kv_raw_alloc(), which needs kv_shared and
     * kv_dsa. Set them while making it, and forget them if that fails: the
     * registry will start again with a new segment.
     */
    kv_shared = s;
    kv_dsa = area;
    PG_TRY();
    {
        params.tranche_id = s->index_tranche;
        index = kvh_create(area, &params, NULL);
    }
    PG_CATCH();
    {
        kv_shared = NULL;
        kv_dsa = NULL;
        PG_RE_THROW();
    }
    PG_END_TRY();

    s->store_handle = dsa_get_handle(area);
    s->index_handle = kvh_get_handle(index);
    dsa_pin(area);
    dsa_pin_mapping(area);

    kv_index = index;
    kv_applied_mb = kv_max_memory_mb;
}

/*
 * Attach to the shared store; the first caller on the server creates it.
 * This is all the background worker does: it doesn't start itself.
 */
void
kv_attach_store(void)
{
    bool        found;

    /* first the tranches: the store's callback can't go back to the registry */
    if (kv_tranches == NULL)
        kv_tranches = kv_named_segment(KV_SEGMENT_NAME " tranches", sizeof(KVTranches),
                                       kv_tranches_init, &found);
    if (kv_shared == NULL)
        kv_shared = kv_named_segment(KV_SEGMENT_NAME, kv_shared_size(),
                                     kv_shared_init, &found);
    if (kv_dsa == NULL)
    {
        /* not the creator: attach, keeping the local state for good */
        kvh_parameters params = kv_params;
        MemoryContext oldcontext = MemoryContextSwitchTo(TopMemoryContext);
        dsa_area   *area;

        kv_name_tranches(kv_shared);
        area = dsa_attach(kv_shared->store_handle);
        dsa_pin_mapping(area);
        params.tranche_id = kv_shared->index_tranche;
        kv_index = kvh_attach(area, &params, kv_shared->index_handle, NULL);
        kv_dsa = area;
        MemoryContextSwitchTo(oldcontext);
    }

    if (kv_applied_mb != kv_max_memory_mb)
    {
        uint64      cap = (uint64) kv_max_memory_mb * 1024 * 1024;

        /* the limit is the DSA's, in shared memory: every backend sets the same */
        dsa_set_size_limit(kv_dsa, (size_t) cap);
        kv_applied_mb = kv_max_memory_mb;
        /* a new cap: how full the store got under the old one means nothing */
        if (pg_atomic_exchange_u64(&kv_shared->cap_bytes, cap) != cap)
            pg_atomic_write_u64(&kv_shared->fill_mark, 0);
    }
}

/* Attach to the store, and see that its background worker is running. */
void
kv_attach(void)
{
    kv_attach_store();
    kv_worker_maybe_start();
}

static void
kv_dbs_init(KV_SEGMENT_INIT_ARGS)
{
    KVDatabases *d = ptr;
    int         i;

    pg_atomic_init_u32(&d->overflow, 0);
    for (i = 0; i < KV_DB_SLOTS; i++)
        pg_atomic_init_u32(&d->oids[i], 0);
}

static void
kv_dbs_attach(void)
{
    bool        found;

    if (kv_dbs == NULL)
        kv_dbs = kv_named_segment(KV_DB_SEGMENT_NAME, sizeof(KVDatabases),
                                  kv_dbs_init, &found);
}

/* Note that this database has keys (or soon will). Once per backend. */
static void
kv_note_database(Oid dboid)
{
    int         i;
    int         start = (int) (dboid % KV_DB_SLOTS);

    kv_dbs_attach();
    for (i = 0; i < KV_DB_SLOTS; i++)
    {
        pg_atomic_uint32 *slot = &kv_dbs->oids[(start + i) % KV_DB_SLOTS];
        uint32      cur = pg_atomic_read_u32(slot);

        if (cur == 0 && pg_atomic_compare_exchange_u32(slot, &cur, (uint32) dboid))
            break;
        if (cur == (uint32) dboid)
            break;
    }
    if (i == KV_DB_SLOTS)
        pg_atomic_write_u32(&kv_dbs->overflow, 1);
    kv_db_noted = dboid;
}

/* This backend's counters. */
KVSlot *
kv_my_slot(void)
{
    Assert(MyProcNumber >= 0 && MyProcNumber < kv_shared->nslots);
    return &kv_shared->slots[MyProcNumber];
}

/*
 * A version no entry has had before. Each backend takes a block of them at a
 * time from the shared counter, so writes don't all bump one atomic. Versions
 * stay unique for the life of the store, which the optimistic hash writes
 * rely on: a version can't come back to look unchanged.
 */
uint64
kv_next_version(void)
{
    if (kv_version_next == kv_version_end)
    {
        uint64      base = pg_atomic_fetch_add_u64(&kv_shared->version,
                                                   KV_VERSION_BLOCK);

        kv_version_next = base + 1;     /* 0 means no version */
        kv_version_end = base + KV_VERSION_BLOCK + 1;
    }
    return kv_version_next++;
}

pg_noreturn void
kv_wrongtype(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_WRONG_OBJECT_TYPE),
             errmsg("memkv key holds the wrong kind of value")));
}

/*
 * Pops and trims act on a value as it is when they run: a pop has to take
 * what it returns, so that no other session takes the same thing. They can't
 * wait for a commit, so with memkv.transactional on they are refused.
 */
pg_noreturn void
kv_refuse_in_tx(const char *what)
{
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("memkv cannot %s with memkv.transactional on", what),
             errdetail("It has to take effect when it runs, but with memkv.transactional on, writes wait for the commit."),
             errhint("Do it with memkv.transactional off: it takes effect at once, and stays done if the transaction rolls back.")));
}

/* ---------------------------------------------------------------------
 * Keys and entries
 * ---------------------------------------------------------------------
 */

/*
 * The 128-bit hash of a key in a database, as the index has it. Needs the
 * store's seed. The database goes into the seed, so the same bytes in two
 * databases are two unrelated hashes.
 */
void
kv_hash_bytes(Oid dboid, const char *data, Size len, KVHash *h)
{
    uint64      seed = kv_shared->hash_seed ^
        ((uint64) dboid * UINT64CONST(0xbf58476d1ce4e5b9));

    h->w[0] = hash_bytes_extended((const unsigned char *) data, (int) len, seed);
    h->w[1] = hash_bytes_extended((const unsigned char *) data, (int) len,
                                  seed ^ UINT64CONST(0x9e3779b97f4a7c15));
#ifdef USE_ASSERT_CHECKING
    if (kv_test_weak_hash)
    {
        h->w[0] &= 1;
        h->w[1] = 0;
    }
#endif
}

/*
 * Make a KVKey from the bytes of t, which must stay alive as long as the key
 * is used. Attaches to the store first, because the hash needs its seed.
 */
void
kv_key(text *t, KVKey *k)
{
    kv_key_bytes(VARDATA_ANY(t), VARSIZE_ANY_EXHDR(t), k);
}

/* The same, from bytes, in this session's scope. */
void
kv_key_bytes(const char *data, Size len, KVKey *k)
{
    kv_attach();
    k->dboid = kv_scope_dboid();
    if (k->dboid != kv_db_noted && OidIsValid(k->dboid))
        kv_note_database(k->dboid);
    k->data = data;
    k->len = len;
    kv_hash_bytes(k->dboid, k->data, k->len, &k->hash);
}

/*
 * Look the key up and lock its entry; NULL if there is none. An entry with
 * the same hash but a different key isn't ours, so it counts as missing.
 */
KVEntry *
kv_find(const KVKey *key, bool exclusive)
{
    KVEntry    *e = kvh_find(kv_index, &key->hash, exclusive);

    if (e != NULL && !kv_entry_is(e, key))
    {
        kvh_release_lock(kv_index, e);
        return NULL;
    }
    return e;
}

TimestampTz
kv_expiry(Datum ttl)
{
    TimestampTz now = GetCurrentTimestamp();
    TimestampTz at;

    at = DatumGetTimestampTz(DirectFunctionCall2(timestamptz_pl_interval,
                                                 TimestampTzGetDatum(now), ttl));
    if (at <= now)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv ttl must be positive")));
    return at;
}

/*
 * Point a locked entry at a new allocation holding len bytes of value, with
 * room for vcap. Returns the old allocation, to free once the lock is gone.
 */
KVBlob
kv_store(KVEntry *e, bool found, dsa_pointer newval, const KVKey *key,
         Size len, Size vcap, KVType type, KVFormat fmt, TimestampTz now)
{
    KVBlob      old = {InvalidDsaPointer, 0, 0};

    if (found)
        old = kv_entry_blob(e);
    e->data = newval;
    e->klen = (uint32) key->len;
    e->len = (uint32) len;
    e->vcap = (uint32) vcap;
    e->type = (uint8) type;
    e->fmt = (uint8) fmt;
    e->version = kv_next_version();
    pg_atomic_init_u64(&e->atime, (uint64) now);
    return old;
}

/* Remove a key seen as expired, re-checking under an exclusive lock. */
void
kv_remove_expired(const KVKey *key)
{
    KVEntry    *e = kv_find(key, true);
    KVBlob      val;

    if (e == NULL)
        return;
    if (!kv_expired(e, GetCurrentTimestamp()))
    {
        kvh_release_lock(kv_index, e);
        return;
    }
    val = kv_entry_blob(e);
    kvh_delete_entry(kv_index, e);      /* also releases the lock */
    kv_blob_free(val);
    kv_count(&kv_shared->expired, 1);
}

/*
 * Strict base-10 int64 parse that never throws (we may hold a lock). What
 * counts as an integer is what Valkey counts: digits, with a '-' in front for
 * a negative number, and nothing else: no '+', no spaces, no leading zeros,
 * and no "-0".
 */
bool
kv_parse_int64(const char *s, Size len, int64 *out)
{
    bool        neg = (len > 0 && s[0] == '-');
    Size        i = neg ? 1 : 0;
    int64       v = 0;

    if (i == len || len > 20)
        return false;
    if (s[i] == '0' && (neg || len - i > 1))
        return false;
    for (; i < len; i++)
    {
        if (s[i] < '0' || s[i] > '9')
            return false;
        /* accumulate as a negative number so INT64_MIN parses */
        if (pg_mul_s64_overflow(v, 10, &v) ||
            pg_sub_s64_overflow(v, s[i] - '0', &v))
            return false;
    }
    if (!neg)
    {
        if (v == PG_INT64_MIN)
            return false;
        v = -v;
    }
    *out = v;
    return true;
}

/* ---------------------------------------------------------------------
 * Memory
 *
 * Every allocation memkv makes from the store, and every free, is counted in
 * the slot of the backend that made it, rounded up the way the DSA rounds it.
 * The sum over all slots is how many bytes are in use, which the background
 * worker watches to evict before writes run out of memory.
 * ---------------------------------------------------------------------
 */

/*
 * The DSA's size classes (src/backend/utils/mmgr/dsa.c, the same in 17, 18 and
 * 19). Anything larger is a whole number of 4 kB pages.
 */
static const uint16 kv_dsa_classes[] = {
    8, 16, 24, 32, 40, 48, 56, 64,
    80, 96, 112, 128,
    160, 192, 224, 256,
    320, 384, 448, 512,
    640, 768, 896, 1024,
    1280, 1560, 1816, 2048,
    2616, 3120, 3640, 4096,
    5456, 6552, 7280, 8192
};

#define KV_DSA_PAGE 4096

/* How much of the store an allocation of this size really takes. */
Size
kv_dsa_size(Size request)
{
    int         lo = 0;
    int         hi = lengthof(kv_dsa_classes) - 1;

    request = Max(request, 1);
    if (request > kv_dsa_classes[hi])
        return TYPEALIGN(KV_DSA_PAGE, request);
    while (lo < hi)
    {
        int         mid = (lo + hi) / 2;

        if (kv_dsa_classes[mid] >= request)
            hi = mid;
        else
            lo = mid + 1;
    }
    return kv_dsa_classes[lo];
}

/* Bytes of the store in use: every slot's allocations less its frees. */
uint64
kv_used_bytes(void)
{
    uint64      alloc = 0;
    uint64      freed = 0;
    int         i;

    for (i = 0; i < kv_shared->nslots; i++)
    {
        alloc += pg_atomic_read_u64(&kv_shared->slots[i].alloc_bytes);
        freed += pg_atomic_read_u64(&kv_shared->slots[i].freed_bytes);
    }
    return alloc > freed ? alloc - freed : 0;
}

/* Add this backend's count into the shared one. */
static void
kv_used_flush(void)
{
    if (kv_used_local != 0 && kv_shared != NULL)
    {
        pg_atomic_fetch_add_u64(&kv_shared->used_approx, (uint64) kv_used_local);
        kv_used_local = 0;
    }
}

static void
kv_used_flush_at_exit(int code, Datum arg)
{
    kv_used_flush();
}

static inline void
kv_used_add(int64 delta)
{
    kv_used_local += delta;
    if (kv_used_local > KV_USED_BATCH || kv_used_local < -KV_USED_BATCH)
    {
        if (!kv_used_exit_set)
        {
            /* before_shmem_exit: the store is still mapped then */
            before_shmem_exit(kv_used_flush_at_exit, (Datum) 0);
            kv_used_exit_set = true;
        }
        kv_used_flush();
    }
}

/*
 * Would an allocation of this many bytes take the store over memkv.max_memory?
 * The DSA's own limit only stops it making new segments, and the ones it has
 * stay when the cap is lowered (or after a flush), so memkv also counts what
 * is in use and refuses to go over: lowering the cap takes effect for new
 * writes at once, which have to evict to fit under it.
 */
static inline bool
kv_over_cap(Size size)
{
    int64       used = (int64) pg_atomic_read_u64(&kv_shared->used_approx) + kv_used_local;

    return used + (int64) size > (int64) kv_max_memory_mb * 1024 * 1024;
}

/* The size class of a small allocation, or -1 for one of whole pages. */
static inline int
kv_class_of(Size size)
{
    int         lo = 0;
    int         hi = KV_NCLASSES - 1;

    size = Max(size, 1);
    if (size > kv_dsa_classes[hi])
        return -1;
    while (lo < hi)
    {
        int         mid = (lo + hi) / 2;

        if (kv_dsa_classes[mid] >= size)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

/* Pop a freed block of this class, trying every list; invalid if none. */
static dsa_pointer
kv_freelist_pop(int cls)
{
    int         start = MyProcNumber % KV_FREELIST_SHARDS;
    int         i;

    for (i = 0; i < KV_FREELIST_SHARDS; i++)
    {
        KVFreeList *fl = &kv_shared->freelists[cls][(start + i) % KV_FREELIST_SHARDS].list;
        dsa_pointer p;

        if (((volatile KVFreeList *) fl)->count == 0)
            continue;                   /* a stale look is fine: just a hint */
        LWLockAcquire(&fl->lock, LW_EXCLUSIVE);
        p = fl->head;
        if (DsaPointerIsValid(p))
        {
            fl->head = *(dsa_pointer *) dsa_get_address(kv_dsa, p);
            fl->count--;
        }
        LWLockRelease(&fl->lock);
        if (DsaPointerIsValid(p))
            return p;
    }
    return InvalidDsaPointer;
}

/* Keep a freed block for the next allocation of its class. */
static void
kv_freelist_push(int cls, dsa_pointer p)
{
    static uint32 next = 0;         /* spread this backend's frees over the lists */
    KVFreeList *fl = &kv_shared->freelists[cls][next++ % KV_FREELIST_SHARDS].list;
    dsa_pointer *link = (dsa_pointer *) dsa_get_address(kv_dsa, p);

    LWLockAcquire(&fl->lock, LW_EXCLUSIVE);
    *link = fl->head;
    fl->head = p;
    fl->count++;
    LWLockRelease(&fl->lock);
}

/*
 * Give every kept block back to the DSA, so that superblocks that are now
 * empty can go to other sizes (or, after a flush, back to the system). Returns
 * how many blocks went back.
 */
int64
kv_freelists_drain(void)
{
    int64       n = 0;
    int         c;
    int         j;

    /*
     * One block at a time, so that an error part way (mapping a segment, say)
     * loses nothing: every block is either still on its list or freed.
     */
    for (c = 0; c < KV_NCLASSES; c++)
        for (j = 0; j < KV_FREELIST_SHARDS; j++)
        {
            KVFreeList *fl = &kv_shared->freelists[c][j].list;

            while (((volatile KVFreeList *) fl)->count > 0)
            {
                dsa_pointer p;

                LWLockAcquire(&fl->lock, LW_EXCLUSIVE);
                p = fl->head;
                if (DsaPointerIsValid(p))
                {
                    fl->head = *(dsa_pointer *) dsa_get_address(kv_dsa, p);
                    fl->count--;
                }
                LWLockRelease(&fl->lock);
                if (!DsaPointerIsValid(p))
                    break;
                dsa_free(kv_dsa, p);
                n++;
            }
        }
    return n;
}

/*
 * Allocate size bytes from the store: a kept block of the right class if
 * there is one, else the DSA. flags are the DSA's: with DSA_ALLOC_NO_OOM this
 * returns InvalidDsaPointer when the store is out of room, otherwise it
 * errors. It never evicts. Counted in this backend's slot.
 */
dsa_pointer
kv_raw_alloc(Size size, int flags)
{
    int         cls = kv_class_of(size);
    dsa_pointer p = InvalidDsaPointer;
    Size        real = cls >= 0 ? kv_dsa_classes[cls] : TYPEALIGN(KV_DSA_PAGE, size);

    if (kv_over_cap(real))
    {
        if (flags & DSA_ALLOC_NO_OOM)
            return InvalidDsaPointer;
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),
                 errmsg("memkv is full"),
                 errdetail("Failed on a request of size %zu.", size)));
    }
    if (cls >= 0)
    {
        p = kv_freelist_pop(cls);
        if (DsaPointerIsValid(p))
        {
            if (flags & DSA_ALLOC_ZERO)
                memset(dsa_get_address(kv_dsa, p), 0, real);
        }
        else
            /* the whole class, so the block can serve any size in it later */
            p = dsa_allocate_extended(kv_dsa, real, flags | DSA_ALLOC_NO_OOM);
    }
    else
        p = dsa_allocate_extended(kv_dsa, size, flags | DSA_ALLOC_NO_OOM);

    if (!DsaPointerIsValid(p))
    {
        if (flags & DSA_ALLOC_NO_OOM)
            return InvalidDsaPointer;
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),
                 errmsg("memkv is full"),
                 errdetail("Failed on a request of size %zu.", size)));
    }
    kv_slot_add(&kv_my_slot()->alloc_bytes, real);
    kv_used_add((int64) real);
    return p;
}

/* Give back size bytes allocated by kv_raw_alloc(). */
void
kv_raw_free(dsa_pointer p, Size size)
{
    int         cls = kv_class_of(size);

    if (cls >= 0)
    {
        kv_freelist_push(cls, p);
        kv_slot_add(&kv_my_slot()->freed_bytes, kv_dsa_classes[cls]);
        kv_used_add(-(int64) kv_dsa_classes[cls]);
    }
    else
    {
        dsa_free(kv_dsa, p);
        kv_slot_add(&kv_my_slot()->freed_bytes, TYPEALIGN(KV_DSA_PAGE, size));
        kv_used_add(-(int64) TYPEALIGN(KV_DSA_PAGE, size));
    }
}

/* The index allocates its entries and buckets through these. */
static dsa_pointer
kv_index_alloc(size_t size, int flags, void *arg)
{
    return kv_raw_alloc(size, flags);
}

static void
kv_index_free(dsa_pointer dp, size_t size, void *arg)
{
    kv_raw_free(dp, size);
}

/* Allocate without erroring or evicting; InvalidDsaPointer if it can't. */
static dsa_pointer
kv_try_alloc(Size len)
{
    return kv_raw_alloc(len, DSA_ALLOC_NO_OOM);
}

/* Give back an allocation of len bytes made by kv_alloc(). */
void
kv_free(dsa_pointer p, Size len)
{
    kv_raw_free(p, len);
}

/*
 * Give back an entry's allocation, captured with kv_entry_blob(), and for a
 * set or a list everything it points to. Call it with no lock held where you
 * can: a large set or list takes a while to free.
 */
void
kv_blob_free(KVBlob blob)
{
    char       *value;

    if (!DsaPointerIsValid(blob.p))
        return;
    value = (char *) dsa_get_address(kv_dsa, blob.p) + KV_KEY_PREFIX + blob.klen;
    if (blob.type == KV_ZSET || blob.type == KV_SET)
        kv_z_free(value);
    else if (blob.type == KV_LIST)
        kv_l_free(value);
    kv_free(blob.p, blob.len);
}

/*
 * Make sure an allocation of this size can be made, evicting if need be, for
 * code that has to allocate while it holds an index lock and so can't evict:
 * it lets go of the lock, calls this, and tries again. Raises an error if the
 * store can't make the room.
 */
void
kv_make_room_for(Size size)
{
    dsa_pointer p = kv_alloc(size);

    kv_free(p, size);
}

/* ---------------------------------------------------------------------
 * Finding keys to evict
 * ---------------------------------------------------------------------
 */

/*
 * Candidate pool: a max-heap on atime holding the oldest keys seen so far,
 * so the root is the youngest candidate and is the one a better key replaces.
 */
static void
kv_pool_sift_down(KVCandidate *pool, int n, int i)
{
    for (;;)
    {
        int         l = 2 * i + 1;
        int         r = l + 1;
        int         top = i;
        KVCandidate tmp;

        if (l < n && pool[l].atime > pool[top].atime)
            top = l;
        if (r < n && pool[r].atime > pool[top].atime)
            top = r;
        if (top == i)
            return;
        tmp = pool[i];
        pool[i] = pool[top];
        pool[top] = tmp;
        i = top;
    }
}

/* Does the policy evict only keys that have a TTL? */
static inline bool
kv_policy_volatile(void)
{
    return kv_eviction_policy == KV_EVICT_VOLATILE_LRU ||
        kv_eviction_policy == KV_EVICT_VOLATILE_TTL ||
        kv_eviction_policy == KV_EVICT_VOLATILE_RANDOM;
}

/* Does it order keys by when they were last used? */
bool
kv_policy_is_lru(void)
{
    return kv_eviction_policy == KV_EVICT_ALLKEYS_LRU ||
        kv_eviction_policy == KV_EVICT_VOLATILE_LRU;
}

/* Scatter the bits of a 64-bit number (the finalizer of splitmix64). */
static inline uint64
kv_mix64(uint64 x)
{
    x ^= x >> 30;
    x *= UINT64CONST(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x *= UINT64CONST(0x94d049bb133111eb);
    x ^= x >> 31;
    return x;
}

/*
 * What the policy orders a key by, lowest evicted first: when it was last
 * used (LRU), when it expires (volatile-ttl), or for the random policies a
 * number made from its hash and the scan's salt, so that every scan takes the
 * keys in another order and no key is always first to go. A candidate is
 * evicted only if this is still what the scan saw, which for LRU means it
 * hasn't been used since, and for volatile-ttl that its expiry hasn't changed.
 */
static inline TimestampTz
kv_evict_rank(const KVScan *sc, KVEntry *e)
{
    switch ((KVEvictionPolicy) kv_eviction_policy)
    {
        case KV_EVICT_VOLATILE_TTL:
            return e->expires_at;
        case KV_EVICT_ALLKEYS_RANDOM:
        case KV_EVICT_VOLATILE_RANDOM:
            return (TimestampTz) (kv_mix64(e->hash.w[0] ^ sc->salt) >> 1);
        default:
            return kv_atime(e);
    }
}

static void
kv_pool_offer(KVCandidate *pool, int *n, int cap, const KVEntry *e,
              TimestampTz atime)
{
    int         i;

    if (*n < cap)
    {
        /* append and sift up */
        i = (*n)++;
        while (i > 0 && pool[(i - 1) / 2].atime < atime)
        {
            pool[i] = pool[(i - 1) / 2];
            i = (i - 1) / 2;
        }
    }
    else if (atime < pool[0].atime)
    {
        /* replace the youngest candidate */
        pool[0].atime = atime;
        pool[0].hash = e->hash;
        kv_pool_sift_down(pool, *n, 0);
        return;
    }
    else
        return;

    pool[i].atime = atime;
    pool[i].hash = e->hash;
}

static int
kv_candidate_cmp(const void *a, const void *b)
{
    TimestampTz x = ((const KVCandidate *) a)->atime;
    TimestampTz y = ((const KVCandidate *) b)->atime;

    return (x > y) - (x < y);
}

/*
 * How many candidates a full round should collect: a sixteenth of the keys
 * the last full scan could evict, within limits.
 */
int
kv_pool_size(void)
{
    uint64      hint = pg_atomic_read_u64(&kv_shared->evict_hint);

    return (int) Max(KV_EVICT_POOL_MIN, Min(hint >> KV_EVICT_SHIFT, KV_EVICT_POOL_MAX));
}

void
kv_scan_init(KVScan *sc, int pool_cap)
{
    memset(sc, 0, sizeof(KVScan));
    sc->pool_cap = Max(pool_cap, 1);
    sc->pool = palloc(sizeof(KVCandidate) * sc->pool_cap);
    sc->newer_than = DT_NOBEGIN;
    sc->salt = pg_prng_uint64(&pg_global_prng_state);
}

/* Forget the candidates of an earlier scan. */
void
kv_scan_reset(KVScan *sc)
{
    sc->npool = 0;
    sc->nexpired = 0;
    sc->neligible = 0;
    sc->salt = pg_prng_uint64(&pg_global_prng_state);
}

void
kv_scan_free(KVScan *sc)
{
    if (sc->pool)
        pfree(sc->pool);
    if (sc->expired)
        pfree(sc->expired);
    sc->pool = NULL;
    sc->expired = NULL;
}

/*
 * Look at every key in one lock partition of the index, under a shared lock
 * so that reads of those keys carry on: note the expired ones, and offer the
 * live ones the policy may evict to the candidate pool. Scanning every
 * partition in turn is a scan of the whole store. Never call while holding
 * an index lock.
 */
void
kv_scan_partition(KVScan *sc, int partition, TimestampTz now)
{
    kvh_seq_status status;
    KVEntry    *e;
    TimestampTz atime;

    kvh_seq_init_partition(&status, kv_index, partition, false);
    while ((e = kvh_seq_next(&status)) != NULL)
    {
        if (kv_expired(e, now))
        {
            if (sc->nexpired == sc->expired_cap)
            {
                /* palloc may error, which releases the lock: that's fine */
                sc->expired_cap = sc->expired_cap ? sc->expired_cap * 2 : 256;
                sc->expired = sc->expired ?
                    repalloc(sc->expired, sizeof(KVHash) * sc->expired_cap) :
                    palloc(sizeof(KVHash) * sc->expired_cap);
            }
            sc->expired[sc->nexpired++] = e->hash;
            continue;
        }
        if (kv_policy_volatile() && e->expires_at == KV_NEVER)
            continue;
        sc->neligible++;
        atime = kv_evict_rank(sc, e);
        if (atime >= sc->newer_than)    /* (ties at the edge: twice, not never) */
            kv_pool_offer(sc->pool, &sc->npool, sc->pool_cap, e, atime);
    }
    kvh_seq_term(&status);
}

/* Sort the candidates oldest first, ready for kv_evict_candidates(). */
void
kv_scan_finish(KVScan *sc)
{
    qsort(sc->pool, sc->npool, sizeof(KVCandidate), kv_candidate_cmp);
}

/*
 * Delete the keys a scan saw expired, if they still are, and forget them.
 * Returns how many went.
 */
int64
kv_drop_expired(KVScan *sc)
{
    int64       n = 0;
    int         i;

    for (i = 0; i < sc->nexpired; i++)
    {
        KVEntry    *e = kvh_find(kv_index, &sc->expired[i], true);
        KVBlob      val;

        if (e == NULL)
            continue;
        if (!kv_expired(e, GetCurrentTimestamp()))
        {
            kvh_release_lock(kv_index, e);  /* rewritten meanwhile */
            continue;
        }
        val = kv_entry_blob(e);
        kvh_delete_entry(kv_index, e);  /* also releases the lock */
        kv_blob_free(val);
        n++;
    }
    sc->nexpired = 0;
    kv_count(&kv_shared->expired, n);
    return n;
}

/*
 * Evict up to want of a finished scan's candidates, lowest rank first (the
 * oldest, for LRU), starting at *pos and moving it on. A candidate whose rank
 * has changed since the scan is skipped: for LRU, one used or rewritten since.
 * Returns how many keys were evicted.
 */
int64
kv_evict_candidates(KVScan *sc, int *pos, int64 want)
{
    int64       evicted = 0;

    while (evicted < want && *pos < sc->npool)
    {
        KVCandidate *c = &sc->pool[(*pos)++];
        KVEntry    *e = kvh_find(kv_index, &c->hash, true);
        KVBlob      val;

        if (e == NULL)
            continue;                   /* deleted meanwhile */
        if (kv_evict_rank(sc, e) != c->atime ||
            (kv_policy_volatile() && e->expires_at == KV_NEVER))
        {
            kvh_release_lock(kv_index, e);
            continue;
        }
        val = kv_entry_blob(e);
        kvh_delete_entry(kv_index, e);  /* also releases the lock */
        kv_blob_free(val);
        evicted++;
    }
    kv_count(&kv_shared->evicted, evicted);
    return evicted;
}

/*
 * Is the store large enough for a full eviction round to be slow? Below this,
 * a round takes a few milliseconds and evicts the oldest keys exactly, so
 * writes make room for themselves with full rounds and the worker leaves
 * eviction to them.
 */
bool
kv_store_is_large(void)
{
    return kvh_count_approx(kv_index) >= KV_LARGE_STORE;
}

/*
 * Delete expired entries, or all of one database's (in a scope: dboid), or
 * all; returns how many were removed.
 */
#define KV_PURGE_EXPIRED    0
#define KV_PURGE_SCOPE      1
#define KV_PURGE_ALL        2

static int64
kv_purge(int what, Oid dboid)
{
    kvh_seq_status status;
    KVEntry    *e;
    TimestampTz now = GetCurrentTimestamp();
    int64       n = 0;
    bool        only_expired = (what == KV_PURGE_EXPIRED);

    kvh_seq_init(&status, kv_index, true);
    while ((e = kvh_seq_next(&status)) != NULL)
    {
        KVBlob      val;

        if (only_expired && !kv_expired(e, now))
            continue;
        /* (an entry never filled in has no allocation, and is expired) */
        if (what == KV_PURGE_SCOPE && DsaPointerIsValid(e->data) &&
            kv_entry_dboid(e) != dboid)
            continue;
        val = kv_entry_blob(e);
        kvh_delete_current(&status);
        kv_blob_free(val);
        n++;
    }
    kvh_seq_term(&status);
    if (only_expired)
        kv_count(&kv_shared->expired, n);
    return n;
}

/* ---------------------------------------------------------------------
 * Freeing memory for a write
 * ---------------------------------------------------------------------
 */

/*
 * One slice of eviction: scan one lock partition, drop its expired keys, and
 * evict the oldest sixteenth of its keys the policy may evict (at least one).
 * Returns how many keys went. Takes no lock but the partition's, and that
 * only while it scans, so concurrent writers can each work on their own slice.
 */
static int64
kv_evict_slice(int partition)
{
    KVScan      sc;
    int         pos = 0;
    int64       n;
    uint64      hint = pg_atomic_read_u64(&kv_shared->evict_hint);
    int         cap;

    /* an eighth of a partition's share of the keys: twice what is evicted */
    cap = (int) Max(64, Min((hint / KVH_NUM_PARTITIONS) >> (KV_EVICT_SHIFT - 1),
                            KV_EVICT_POOL_MAX));
    pg_atomic_fetch_add_u64(&kv_shared->slices, 1);
    kv_scan_init(&sc, cap);
    kv_scan_partition(&sc, partition, GetCurrentTimestamp());
    n = kv_drop_expired(&sc);
    if (sc.npool > 0)
    {
        kv_scan_finish(&sc);
        n += kv_evict_candidates(&sc, &pos,
                                 Max(sc.neligible >> KV_EVICT_SHIFT, 1));
    }
    kv_scan_free(&sc);
    return n;
}

/*
 * One full eviction round. Scans the whole index, a partition at a time,
 * dropping expired keys as it goes and collecting the least recently used
 * eligible live keys. In the first round of an allocation, if any expired
 * keys were dropped it returns without evicting live ones, so the caller can
 * retry its allocation first. Later rounds evict regardless: keys that expire
 * while a round runs would otherwise put off evicting a live key for as long
 * as they kept expiring, and a write that needs more than scattered small
 * chunks (a large value, a bigger index) would never get its memory.
 *
 * Returns how many keys were removed; *ncand is how many live keys were
 * eligible for eviction. Must be called without holding any index lock.
 */
static int64
kv_evict_round(KVScan *sc, int round, int *ncand)
{
    TimestampTz now = GetCurrentTimestamp();
    int64       expired = 0;
    int64       want;
    int         pos = 0;
    int         p;

    pg_atomic_fetch_add_u64(&kv_shared->rounds, 1);
    kv_scan_reset(sc);
    for (p = 0; p < KVH_NUM_PARTITIONS; p++)
    {
        kv_scan_partition(sc, p, now);
        expired += kv_drop_expired(sc);
    }
    pg_atomic_write_u64(&kv_shared->evict_hint, (uint64) sc->neligible);

#ifdef USE_ASSERT_CHECKING
    if (kv_test_reclaim == 2)
        return 1;                       /* claim progress, free nothing */
    if (kv_test_reclaim == 1)
        expired++;                      /* a key "expired" while we scanned */
#endif

    *ncand = sc->npool;
    if ((expired > 0 && round == 0) || sc->npool == 0)
        return expired;

    want = Max(sc->neligible >> KV_EVICT_SHIFT, 1) << Min(round, 12);
    kv_scan_finish(sc);
    return expired + kv_evict_candidates(sc, &pos, want);
}

/* False when memkv.test_reclaim = 2 says nothing may be freed. */
static inline bool
kv_test_reclaim_frees(void)
{
#ifdef USE_ASSERT_CHECKING
    return kv_test_reclaim != 2;
#else
    return true;
#endif
}

/* State for a loop that frees memory until an allocation fits. */
typedef struct KVReclaim
{
    KVScan      scan;
    bool        started;
    int         round;
    int         stalls;
} KVReclaim;

pg_noreturn static void
kv_full_error(void)
{
    ereport(ERROR,
            (errcode(ERRCODE_OUT_OF_MEMORY),
             errmsg("memkv is full"),
             kv_policy_volatile() ?
             errhint("No keys with a TTL are left to evict. Add TTLs, "
                     "delete keys, or raise memkv.max_memory.") :
             errhint("Delete keys, add TTLs, or raise memkv.max_memory.")));
}

/*
 * Free some memory: drop expired keys, then evict as the policy allows.
 * Returns false when there is nothing more to free. Never call while holding
 * an index lock: this takes them. The caller holds reclaim_lock, so this can't
 * check for interrupts (holding an LWLock defers them): the caller does that
 * between rounds, with the lock released.
 */
static bool
kv_reclaim(KVReclaim *rc)
{
    int64       freed;
    int         ncand;

    if (kv_eviction_policy == KV_EVICT_NONE)
    {
        /* Drop expired keys once, then give up. */
        return rc->round++ == 0 && kv_purge(KV_PURGE_EXPIRED, InvalidOid) > 0;
    }

    if (!rc->started)
    {
        kv_scan_init(&rc->scan, kv_pool_size());
        rc->started = true;
    }
    freed = kv_evict_round(&rc->scan, rc->round++, &ncand);
    if (freed > 0)
        rc->stalls = 0;
    else if (ncand == 0 || ++rc->stalls >= KV_EVICT_STALLS)
        return false;                   /* nothing left we may evict */
    return true;
}

static void
kv_reclaim_done(KVReclaim *rc)
{
    if (rc->started)
        kv_scan_free(&rc->scan);
    rc->started = false;
}


/*
 * A write couldn't get memory: count it, and wake the worker so that it frees
 * some ahead of the next writes. If what failed was a small allocation, the
 * store is about as full as it gets under its current mix of sizes: remember
 * how full that is, for the worker to stay under. A large allocation (a value
 * over 8 kB, or the index growing) needs contiguous pages, and can fail long
 * before the store is full.
 */
static void
kv_note_pressure(bool small)
{
    pg_atomic_fetch_add_u64(&kv_shared->alloc_fails, 1);
    if (small)
        pg_atomic_write_u64(&kv_shared->fill_mark, kv_used_bytes());
    kv_worker_wake();
}


/* A failed allocation or insert to retry once memory has been freed. */
typedef bool (*KVRetry) (void *arg);

/*
 * Make room for an allocation that just failed, a slice at a time, without
 * waiting for anyone else. Returns whether retry() then succeeded; if not,
 * the caller goes on to full rounds. It checks for interrupts between slices:
 * a cancel, a statement timeout or a shutdown has to be able to end a write
 * that is stuck evicting.
 */
static bool
kv_make_room_quickly(KVRetry retry, void *arg)
{
    int         i;

    if (kv_eviction_policy == KV_EVICT_NONE || !kv_store_is_large())
        return false;

    for (i = 0; i < KV_SLICE_TRIES; i++)
    {
        int         part = (int) (pg_atomic_fetch_add_u32(&kv_shared->evict_cursor, 1) %
                                  KVH_NUM_PARTITIONS);

        if (kv_evict_slice(part) > 0 && retry(arg))
            return true;
        CHECK_FOR_INTERRUPTS();
    }
    return false;
}

/*
 * Make room the slow way: full rounds, one backend at a time. If every backend
 * that failed scanned the index at once they would all pick the same oldest
 * keys: one would evict them, and the rest would find nothing to evict, give
 * up and raise an error while the winner's memory sat free. So whoever gets
 * the lock first tries again, because someone else may have freed what it
 * needs while it waited, and only then evicts. One round per time holding the
 * lock, so that between rounds this backend can be cancelled (holding an
 * LWLock defers interrupts, so it checks with the lock released) and others
 * get their turn. Returns whether retry() succeeded in the end.
 */
static bool
kv_make_room(KVRetry retry, void *arg)
{
    KVReclaim   rc = {0};
    bool        ok = false;

    for (;;)
    {
        bool        more;

        LWLockAcquire(&kv_shared->reclaim_lock, LW_EXCLUSIVE);
        ok = retry(arg);
        if (!ok && kv_test_reclaim_frees() && kv_freelists_drain() > 0)
            ok = retry(arg);            /* kept blocks of other sizes may do */
        more = !ok && kv_reclaim(&rc);
        LWLockRelease(&kv_shared->reclaim_lock);

        if (ok || !more)
            break;
        /* the round just freed memory: try for it before queueing again */
        if ((ok = retry(arg)))
            break;
        CHECK_FOR_INTERRUPTS();
    }
    kv_reclaim_done(&rc);
    return ok;
}

/* kv_alloc's allocation, as a retry. */
typedef struct KVAllocTry
{
    Size        len;
    dsa_pointer p;
} KVAllocTry;

static bool
kv_alloc_try(void *arg)
{
    KVAllocTry *t = (KVAllocTry *) arg;

    t->p = kv_try_alloc(t->len);
    return DsaPointerIsValid(t->p);
}

/*
 * Allocate space for a key and value. Never call while holding an index
 * lock: when the store is full this sweeps expired keys and evicts others,
 * which takes those locks.
 */
dsa_pointer
kv_alloc(Size len)
{
    Size        limit = (Size) kv_max_memory_mb * 1024 * 1024;
    KVAllocTry  t = {len, InvalidDsaPointer};

    /* Don't wipe the store for an entry that could never fit. */
    if (len >= limit)
        ereport(ERROR,
                (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                 errmsg("memkv entry of %zu bytes does not fit in memkv.max_memory",
                        len)));

    if (kv_alloc_try(&t))
        return t.p;
    kv_note_pressure(len <= KV_SMALL_ALLOC);
    if (!kv_make_room_quickly(kv_alloc_try, &t) &&
        !kv_make_room(kv_alloc_try, &t))
        kv_full_error();
    return t.p;
}

/*
 * Allocate an entry for a key with room for vlen bytes of value
 * (KV_BLOB_LEN(key, vlen) in all), with the key filled in.
 */
dsa_pointer
kv_alloc_blob(const KVKey *key, Size vlen)
{
    dsa_pointer p = kv_alloc(KV_BLOB_LEN(key, vlen));

    kv_blob_init(dsa_get_address(kv_dsa, p), key);
    return p;
}

/* Allocate an entry's key and value and fill them in (no lock may be held). */
dsa_pointer
kv_alloc_copy(const KVKey *key, const char *data, Size len)
{
    dsa_pointer p = kv_alloc(KV_BLOB_LEN(key, len));

    memcpy(kv_blob_init(dsa_get_address(kv_dsa, p), key), data, len);
    return p;
}

/* kv_insert's insert into the index, as a retry. */
typedef struct KVInsertTry
{
    const KVKey *key;
    bool       *found;
    KVEntry    *e;
} KVInsertTry;

static bool
kv_insert_try(void *arg)
{
    KVInsertTry *t = (KVInsertTry *) arg;

    t->e = kvh_find_or_insert(kv_index, &t->key->hash, t->found,
                              KVH_INSERT_NO_OOM);
    return t->e != NULL;
}

/*
 * Find or insert the entry for a key, exclusively locked. newval, if valid,
 * is an allocation of newlen bytes we own that isn't attached yet; every error
 * path frees it.
 *
 * If the index has no room, make some the way kv_alloc does for values.
 * Under the cap that covers a full table and a bucket array that can't grow;
 * with KVH_INSERT_NO_OOM both come back as NULL instead of an error.
 *
 * Another live key with the same hash can't share the entry: that is an
 * error. If it has expired, we take its entry over and report it as new.
 */
KVEntry *
kv_insert(const KVKey *key, dsa_pointer newval, Size newlen, bool *found)
{
    KVInsertTry t = {key, found, NULL};

    /*
     * newval is ours until it is in an entry: on any error from here on,
     * whatever raises it (a palloc in a scan, a segment that can't be
     * mapped, maybe while a lock is held: the abort would release that
     * anyway), give it back.
     */
    PG_TRY();
    {
        if (!kv_insert_try(&t))
        {
            kv_note_pressure(!kvh_last_insert_needed_resize(kv_index));
            if (!kv_make_room_quickly(kv_insert_try, &t) &&
                !kv_make_room(kv_insert_try, &t))
                kv_full_error();
        }

        if (*found && !kv_entry_is(t.e, key))
        {
            if (!kv_expired(t.e, GetCurrentTimestamp()))
            {
                kvh_release_lock(kv_index, t.e);
                ereport(ERROR,
                        (errcode(ERRCODE_INTERNAL_ERROR),
                         errmsg("memkv key hash collision"),
                         errhint("Another key has the same 128-bit hash. "
                                 "Use a different key.")));
            }
            /* An expired key with the same hash: take its entry over. */
            kv_blob_free(kv_entry_blob(t.e));
            t.e->data = InvalidDsaPointer;
            t.e->klen = 0;
            t.e->vcap = 0;
            kv_count(&kv_shared->expired, 1);
            *found = false;
        }
    }
    PG_CATCH();
    {
        LWLockReleaseAll();
        if (DsaPointerIsValid(newval))
            kv_free(newval, newlen);
        PG_RE_THROW();
    }
    PG_END_TRY();
    return t.e;
}

/* ---------------------------------------------------------------------
 * Maintenance and stats
 * ---------------------------------------------------------------------
 */

/* sweep() -> how many expired keys it dropped, in every database */
Datum
kv_sweep(PG_FUNCTION_ARGS)
{
    int64       n;

    kv_attach();
    n = kv_purge(KV_PURGE_EXPIRED, InvalidOid);
    PG_RETURN_INT64(n + kv_drop_gone_databases());
}

/* ---------------------------------------------------------------------
 * Databases that have been dropped
 * ---------------------------------------------------------------------
 */

/* Add to a list of database OIDs, if it isn't there. */
static void
kv_oid_add(Oid **oids, int *n, int *cap, Oid oid)
{
    int         i;

    for (i = *n - 1; i >= 0; i--)       /* the latest are the likeliest */
        if ((*oids)[i] == oid)
            return;
    if (*n == *cap)
    {
        *cap = *cap ? *cap * 2 : 64;
        *oids = *oids ? repalloc(*oids, sizeof(Oid) * *cap) :
            palloc(sizeof(Oid) * *cap);
    }
    (*oids)[(*n)++] = oid;
}

/*
 * Delete the keys of databases that no longer exist; returns how many keys.
 * The databases to look at are the ones that noted themselves (see
 * KVDatabases), or, if there were ever too many for that, every database a
 * key in the store belongs to. Needs a transaction, to read pg_database.
 * Keys in the server's scope belong to no database and are never touched.
 */
int64
kv_drop_gone_databases(void)
{
    Oid        *oids = NULL;
    int         n = 0;
    int         cap = 0;
    int         i;
    int64       dropped = 0;
    bool        overflow;

    kv_dbs_attach();
    overflow = pg_atomic_read_u32(&kv_dbs->overflow) != 0;
    if (overflow)
    {
        kvh_seq_status status;
        KVEntry    *e;
        Oid         last = InvalidOid;

        kvh_seq_init(&status, kv_index, false);
        while ((e = kvh_seq_next(&status)) != NULL)
        {
            Oid         dboid;

            if (!DsaPointerIsValid(e->data))
                continue;               /* never filled in */
            dboid = kv_entry_dboid(e);
            if (dboid == last || !OidIsValid(dboid))
                continue;
            last = dboid;
            kv_oid_add(&oids, &n, &cap, dboid);
        }
        kvh_seq_term(&status);
    }
    else
    {
        for (i = 0; i < KV_DB_SLOTS; i++)
        {
            Oid         dboid = (Oid) pg_atomic_read_u32(&kv_dbs->oids[i]);

            if (OidIsValid(dboid))
                kv_oid_add(&oids, &n, &cap, dboid);
        }
    }

    for (i = 0; i < n; i++)
    {
        int         j;

        if (SearchSysCacheExists1(DATABASEOID, ObjectIdGetDatum(oids[i])))
            continue;
        dropped += kv_purge(KV_PURGE_SCOPE, oids[i]);
        for (j = 0; j < KV_DB_SLOTS; j++)
        {
            uint32      cur = (uint32) oids[i];

            pg_atomic_compare_exchange_u32(&kv_dbs->oids[j], &cur, 0);
        }
    }
    if (oids)
        pfree(oids);
    return dropped;
}

/*
 * flush(all_databases DEFAULT false) -> how many keys it deleted: this
 * session's scope's (its database's, or the server's), or, for a superuser,
 * every key in the store.
 */
static int64
kv_flush_keys(bool all)
{
    int64       n;

    if (all && !superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("only a superuser can flush every database's keys")));
    kv_attach();
    n = all ? kv_purge(KV_PURGE_ALL, InvalidOid) :
        kv_purge(KV_PURGE_SCOPE, kv_scope_dboid());

    /*
     * Give the kept blocks back, then the empty superblock the DSA keeps for
     * every size class it has used, so a flushed store has its whole cap again.
     */
    kv_freelists_drain();
    dsa_trim(kv_dsa);

    /* An empty store: how full it got before tells us nothing now. */
    pg_atomic_write_u64(&kv_shared->fill_mark, 0);
    pg_atomic_write_u64(&kv_shared->evict_hint, 0);
    return n;
}

Datum
kv_flush(PG_FUNCTION_ARGS)
{
    PG_RETURN_INT64(kv_flush_keys(!PG_ARGISNULL(0) && PG_GETARG_BOOL(0)));
}

/* flushdb() and flushall(): flush() and flush(true), under Valkey's names */
Datum
kv_flushdb(PG_FUNCTION_ARGS)
{
    PG_RETURN_INT64(kv_flush_keys(false));
}

Datum
kv_flushall(PG_FUNCTION_ARGS)
{
    PG_RETURN_INT64(kv_flush_keys(true));
}

/* How many live keys this session's scope has, and how many have a TTL. */
static int64
kv_count_scope(int64 *nttl)
{
    kvh_seq_status status;
    KVEntry    *e;
    TimestampTz now = GetCurrentTimestamp();
    Oid         dboid = kv_scope_dboid();
    int64       nkeys = 0;

    *nttl = 0;
    kvh_seq_init(&status, kv_index, false);
    while ((e = kvh_seq_next(&status)) != NULL)
    {
        if (kv_expired(e, now) || kv_entry_dboid(e) != dboid)
            continue;               /* (expired covers an entry never filled in) */
        nkeys++;
        if (e->expires_at != KV_NEVER)
            (*nttl)++;
    }
    kvh_seq_term(&status);
    return nkeys;
}

/* dbsize() -> how many live keys this session's scope has; scans the index */
Datum
kv_dbsize(PG_FUNCTION_ARGS)
{
    int64       nttl;

    kv_attach();
    PG_RETURN_INT64(kv_count_scope(&nttl));
}

/*
 * kv_stats() -> one row: this scope's live keys and keys with a TTL; then,
 * for the whole store, the memory its DSA holds (segments: keys, values, the
 * index and free space inside them), the bytes of it in use, the cap,
 * hit/miss/eviction/expiry counters since the store was made, and the
 * background worker's process ID. Counting keys scans the index, so this is
 * O(keys).
 */
Datum
kv_stats(PG_FUNCTION_ARGS)
{
    TupleDesc   tupdesc;
    Datum       values[10];
    bool        nulls[10] = {0};
    int64       nkeys;
    int64       nttl = 0;
    uint64      hits = 0;
    uint64      misses = 0;
    uint32      worker;
    int         i;

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "return type must be a row type");
    kv_attach();
    nkeys = kv_count_scope(&nttl);

    for (i = 0; i < kv_shared->nslots; i++)
    {
        hits += pg_atomic_read_u64(&kv_shared->slots[i].hits);
        misses += pg_atomic_read_u64(&kv_shared->slots[i].misses);
    }
    worker = pg_atomic_read_u32(&kv_shared->worker_pid);

    values[0] = Int64GetDatum(nkeys);
    values[1] = Int64GetDatum(nttl);
    values[2] = Int64GetDatum((int64) dsa_get_total_size(kv_dsa));
    values[3] = Int64GetDatum((int64) kv_used_bytes());
    values[4] = Int64GetDatum((int64) kv_max_memory_mb * 1024 * 1024);
    values[5] = Int64GetDatum((int64) hits);
    values[6] = Int64GetDatum((int64) misses);
    values[7] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->evicted));
    values[8] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->expired));
    values[9] = Int32GetDatum((int32) worker);
    nulls[9] = (worker == 0);

    tupdesc = BlessTupleDesc(tupdesc);
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * info() -> one row about the whole store, in constant time, for whatever
 * polls it: what stats() returns without the two counts that need a scan, and
 * total_keys, the entries the index holds for every database together
 * (expired keys not yet swept included), and the eviction policy.
 */
Datum
kv_info(PG_FUNCTION_ARGS)
{
    TupleDesc   tupdesc;
    Datum       values[10];
    bool        nulls[10] = {0};
    uint64      hits = 0;
    uint64      misses = 0;
    uint32      worker;
    const char *policy = "";
    int         i;

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "return type must be a row type");
    kv_attach();
    for (i = 0; i < kv_shared->nslots; i++)
    {
        hits += pg_atomic_read_u64(&kv_shared->slots[i].hits);
        misses += pg_atomic_read_u64(&kv_shared->slots[i].misses);
    }
    worker = pg_atomic_read_u32(&kv_shared->worker_pid);
    for (i = 0; kv_eviction_options[i].name != NULL; i++)
        if (kv_eviction_options[i].val == kv_eviction_policy)
            policy = kv_eviction_options[i].name;

    values[0] = Int64GetDatum((int64) kvh_count_approx(kv_index));
    values[1] = Int64GetDatum((int64) dsa_get_total_size(kv_dsa));
    values[2] = Int64GetDatum((int64) kv_used_bytes());
    values[3] = Int64GetDatum((int64) kv_max_memory_mb * 1024 * 1024);
    values[4] = Int64GetDatum((int64) hits);
    values[5] = Int64GetDatum((int64) misses);
    values[6] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->evicted));
    values[7] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->expired));
    values[8] = Int32GetDatum((int32) worker);
    nulls[8] = (worker == 0);
    values[9] = CStringGetTextDatum(policy);

    tupdesc = BlessTupleDesc(tupdesc);
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/* ---------------------------------------------------------------------
 * Listing keys
 * ---------------------------------------------------------------------
 */

/*
 * Does one byte match the pattern element at *pp (a literal, an escaped
 * byte, '?' or a [class])? Moves *pp past the element if it does.
 */
static bool
kv_glob_one(const char **pp, const char *pend, unsigned char c)
{
    const char *p = *pp;

    if (*p == '?')
        p++;
    else if (*p == '[')
    {
        bool        negate = false;
        bool        hit = false;

        p++;
        if (p < pend && *p == '^')
        {
            negate = true;
            p++;
        }
        /* up to the closing ']', or the end of the pattern if there is none */
        while (p < pend && *p != ']')
        {
            unsigned char lo;
            unsigned char hi;

            if (*p == '\\' && p + 1 < pend)
                p++;
            lo = hi = (unsigned char) *p++;
            if (p + 1 < pend && *p == '-' && p[1] != ']')
            {
                p++;
                if (*p == '\\' && p + 1 < pend)
                    p++;
                hi = (unsigned char) *p++;
            }
            if (lo > hi)
            {
                unsigned char t = lo;

                lo = hi;
                hi = t;
            }
            if (c >= lo && c <= hi)
                hit = true;
        }
        if (p < pend)
            p++;                        /* the ']' */
        if (hit == negate)
            return false;
    }
    else
    {
        if (*p == '\\' && p + 1 < pend)
            p++;
        if ((unsigned char) *p != c)
            return false;
        p++;
    }
    *pp = p;
    return true;
}

/*
 * Valkey's glob patterns, as KEYS and SCAN MATCH have them, on bytes: '*' is
 * any run of bytes, '?' any one, [abc] [a-z] [^a] a class, and a backslash
 * takes the next byte literally.
 */
static bool
kv_glob(const char *p, Size plen, const char *s, Size slen)
{
    const char *pend = p + plen;
    const char *send = s + slen;
    const char *star = NULL;        /* the pattern after the last '*' */
    const char *resume = NULL;      /* where in s that '*' last stopped */

    while (s < send)
    {
        if (p < pend && *p == '*')
        {
            star = ++p;
            resume = s;
        }
        else if (p < pend && kv_glob_one(&p, pend, (unsigned char) *s))
            s++;
        else if (star != NULL)
        {
            p = star;               /* let the '*' take one more byte */
            s = ++resume;
        }
        else
            return false;
    }
    while (p < pend && *p == '*')
        p++;
    return p == pend;
}

/*
 * Walk this session's scope's live keys, a lock partition at a time under a
 * shared lock, and emit those that match the pattern and the type (-1: any):
 * as (key, type, ttl) rows, or as key alone. Stops after lim keys. Not a
 * snapshot: a key written while this runs may or may not be seen.
 */
static void
kv_scan_keys(ReturnSetInfo *rsinfo, text *pattern, int type, int64 lim, bool rows)
{
    const char *pat = VARDATA_ANY(pattern);
    Size        plen = VARSIZE_ANY_EXHDR(pattern);
    bool        all = (plen == 1 && pat[0] == '*');
    Oid         dboid;
    TimestampTz now = GetCurrentTimestamp();
    int64       emitted = 0;
    int         part;

    kv_attach();
    dboid = kv_scope_dboid();
    for (part = 0; part < KVH_NUM_PARTITIONS && emitted < lim; part++)
    {
        kvh_seq_status status;
        KVEntry    *e;

        kvh_seq_init_partition(&status, kv_index, part, false);
        while (emitted < lim && (e = kvh_seq_next(&status)) != NULL)
        {
            Datum       values[3];
            bool        nulls[3] = {false, false, false};

            if (kv_expired(e, now) || kv_entry_dboid(e) != dboid)
                continue;               /* (expired covers an entry never filled in) */
            if (type >= 0 && e->type != type)
                continue;
            if (!all && !kv_glob(pat, plen, kv_entry_key(e), e->klen))
                continue;
            values[0] = PointerGetDatum(cstring_to_text_with_len(kv_entry_key(e),
                                                                 (int) e->klen));
            if (rows)
            {
                Interval   *ttl = (Interval *) palloc0(sizeof(Interval));

                if (e->expires_at == KV_NEVER)
                    INTERVAL_NOEND(ttl);
                else
                    ttl->time = e->expires_at - now;
                values[1] = CStringGetTextDatum(kv_type_name(e->type));
                values[2] = IntervalPGetDatum(ttl);
            }
            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
            emitted++;
        }
        kvh_seq_term(&status);
        CHECK_FOR_INTERRUPTS();
    }
}

/*
 * scan(pattern DEFAULT '*', type DEFAULT NULL, lim DEFAULT NULL)
 * -> SETOF (key, type, ttl)
 */
Datum
kv_scan(PG_FUNCTION_ARGS)
{
    int         type = -1;
    int64       lim = PG_ARGISNULL(2) ? PG_INT64_MAX : PG_GETARG_INT64(2);

    if (PG_ARGISNULL(0))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("memkv pattern cannot be null")));
    if (lim < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("memkv lim cannot be negative")));
    if (!PG_ARGISNULL(1))
    {
        char       *name = text_to_cstring(PG_GETARG_TEXT_PP(1));

        for (type = 0; type < KV_NTYPES; type++)
            if (strcmp(name, kv_type_name((uint8) type)) == 0)
                break;
        if (type == KV_NTYPES)
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("memkv has no kind of value called \"%s\"", name),
                     errhint("The kinds are string, hash, list, set, zset and ratelimit.")));
    }
    InitMaterializedSRF(fcinfo, 0);
    kv_scan_keys((ReturnSetInfo *) fcinfo->resultinfo, PG_GETARG_TEXT_PP(0), type,
                 lim, true);
    return (Datum) 0;
}

/* keys(pattern DEFAULT '*') -> SETOF key */
Datum
kv_keys(PG_FUNCTION_ARGS)
{
    InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC);
    kv_scan_keys((ReturnSetInfo *) fcinfo->resultinfo, PG_GETARG_TEXT_PP(0), -1,
                 PG_INT64_MAX, false);
    return (Datum) 0;
}

/*
 * For the planner (support.c): how many members, elements or fields the
 * collection under a key has in the store right now, and what kind it is; -1
 * if the key is missing or holds a string or a limiter. Raises nothing, and is
 * not a use of the key or a hit or a miss.
 */
int64
kv_cardinality(const KVKey *key, uint8 *type)
{
    KVEntry    *e = kv_find(key, false);
    int64       n = -1;

    if (e == NULL)
        return -1;
    if (!kv_expired(e, GetCurrentTimestamp()))
    {
        *type = e->type;
        switch ((KVType) e->type)
        {
            case KV_HASH:
                n = (int64) kv_h_count(kv_entry_value(e), e->len);
                break;
            case KV_ZSET:
            case KV_SET:
            case KV_LIST:
                {
                    /* both headers start with the count */
                    uint64      count;

                    memcpy(&count, kv_entry_value(e), sizeof(count));
                    n = (int64) count;
                }
                break;
            default:
                break;
        }
    }
    kvh_release_lock(kv_index, e);
    return n;
}

/* ---------------------------------------------------------------------
 * Self-check
 *
 * verify() walks the whole store and returns one row per inconsistency. It
 * compares entries with each other (shared allocations, repeated versions), so
 * it only means something while nothing else is writing: an entry freed and
 * reallocated mid-scan would look like a duplicate. Run it after a workload.
 * ---------------------------------------------------------------------
 */

static void kv_verify_report(ReturnSetInfo *rsinfo, const char *key,
                             const char *fmt,...)
            pg_attribute_printf(3, 4);

/* One row: the key (null when the problem isn't about one entry) and what is wrong. */
static void
kv_verify_report(ReturnSetInfo *rsinfo, const char *key, const char *fmt,...)
{
    char        buf[256];
    va_list     ap;
    Datum       values[2];
    bool        nulls[2];

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    nulls[0] = (key == NULL);
    values[0] = key ? PointerGetDatum(cstring_to_text(key)) : (Datum) 0;
    nulls[1] = false;
    values[1] = PointerGetDatum(cstring_to_text(buf));
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

static int
kv_u64_cmp(const void *a, const void *b)
{
    uint64      x = *(const uint64 *) a;
    uint64      y = *(const uint64 *) b;

    return (x > y) - (x < y);
}

/*
 * Up to 32 bytes of an entry's key, for messages; NULL for a key of another
 * scope (another database's, say), which this session has no business seeing.
 */
static char *
kv_key_label(const KVEntry *e)
{
    Size        n = Min(e->klen, 32);
    const char *k = kv_entry_key(e);
    char       *s;
    Size        i;

    if (kv_entry_dboid(e) != kv_scope_dboid())
        return NULL;
    s = palloc(n + 4);

    for (i = 0; i < n; i++)
        s[i] = (k[i] >= 0x20 && k[i] < 0x7f) ? k[i] : '?';
    if (e->klen > n)
    {
        s[n++] = '.';
        s[n++] = '.';
        s[n++] = '.';
    }
    s[n] = '\0';
    return s;
}

/* A growing list of allocations, for checking that none is shared. */
typedef struct KVPtrList
{
    uint64     *p;
    int64       n;
    int64       cap;
} KVPtrList;

static void
kv_ptrs_add(KVPtrList *l, uint64 v)
{
    if (l->n == l->cap)
    {
        l->cap = l->cap == 0 ? 1024 : l->cap * 2;
        l->p = l->p ? repalloc(l->p, sizeof(uint64) * l->cap) :
            palloc(sizeof(uint64) * l->cap);
    }
    l->p[l->n++] = v;
}

/* For kv_z_verify: its problems become rows for the set's key. */
typedef struct KVVerifyReport
{
    ReturnSetInfo *rsinfo;
    const char *label;
} KVVerifyReport;

static void
kv_verify_zproblem(void *arg, const char *problem)
{
    KVVerifyReport *vr = arg;

    kv_verify_report(vr->rsinfo, vr->label, "%s", problem);
}

static void
kv_verify_znode(void *arg, dsa_pointer p)
{
    kv_ptrs_add((KVPtrList *) arg, (uint64) p);
}

/* verify() -> (key, problem), one row per problem and none when the store is sound */
Datum
kv_verify(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    kvh_seq_status status;
    KVEntry    *e;
    KVPtrList   ptrs = {0};         /* every allocation: entries, nodes, free blocks */
    KVPtrList   vers = {0};         /* every entry's version */
    int64       i;
    int         c;
    int         j;
    uint64      total;

    InitMaterializedSRF(fcinfo, 0);
    kv_attach();
    total = dsa_get_total_size(kv_dsa);     /* no key or value is longer than the store */

    /*
     * verify() compares entries with each other and with the free lists, so
     * nothing may change the store while it looks. Callers see to it that they
     * don't write; the background worker is asked to stop and waited for.
     */
    kv_worker_pause();
    PG_TRY();
    {
        kvh_seq_init(&status, kv_index, false);
        while ((e = kvh_seq_next(&status)) != NULL)
        {
            KVHash      h;
            char       *label;

            if (e->type >= KV_NTYPES)
            {
                kv_verify_report(rsinfo, NULL, "an entry has an unknown type %d", (int) e->type);
                continue;
            }
            if (!DsaPointerIsValid(e->data) || e->klen > total ||
                e->len > total || e->vcap > total)
            {
                kv_verify_report(rsinfo, NULL, "an entry has an invalid pointer or length");
                continue;
            }

            label = kv_key_label(e);
            kv_hash_bytes(kv_entry_dboid(e), kv_entry_key(e), e->klen, &h);
            if (memcmp(&h, &e->hash, sizeof(h)) != 0)
                kv_verify_report(rsinfo, label, "the key bytes don't match the entry's hash");
            if (e->expires_at <= 0)
                kv_verify_report(rsinfo, label, "the expiry time is not valid");
            if (e->version == 0)
                kv_verify_report(rsinfo, label, "the entry has no version");
            if (e->len > e->vcap)
                kv_verify_report(rsinfo, label, "the value is longer than the space for it");
            if (e->type == KV_BUCKET && e->len != sizeof(int64))
                kv_verify_report(rsinfo, label, "a rate limiter is %zu bytes, not 8", (size_t) e->len);
            if (e->type == KV_HASH && !kv_h_wellformed(kv_entry_value(e), e->len))
                kv_verify_report(rsinfo, label, "the hash does not parse");
            if (e->type == KV_STRING && e->fmt > KV_FMT_JSONB)
                kv_verify_report(rsinfo, label, "a string has an unknown format %d", (int) e->fmt);
            if (e->type == KV_ZSET || e->type == KV_SET)
            {
                KVVerifyReport vr = {rsinfo, label};

                kv_z_verify(kv_entry_value(e), e->len, (KVType) e->type,
                            kv_verify_zproblem, &vr, kv_verify_znode, &ptrs);
            }
            if (e->type == KV_LIST)
            {
                KVVerifyReport vr = {rsinfo, label};

                kv_l_verify(kv_entry_value(e), e->len, kv_verify_zproblem, &vr,
                            kv_verify_znode, &ptrs);
            }
            if (label)
                pfree(label);

            kv_ptrs_add(&ptrs, (uint64) e->data);
            kv_ptrs_add(&vers, e->version);
        }
        kvh_seq_term(&status);

        /*
         * A block on a free list must not also be in use: that would be a
         * double free, and the next allocation would overwrite a live value.
         * Free blocks go into the allocation check with the entries' blocks,
         * and their lists are walked under their locks.
         */
        for (c = 0; c < KV_NCLASSES; c++)
            for (j = 0; j < KV_FREELIST_SHARDS; j++)
            {
                KVFreeList *fl = &kv_shared->freelists[c][j].list;
                dsa_pointer p;
                uint64      steps = 0;

                LWLockAcquire(&fl->lock, LW_SHARED);
                for (p = fl->head; DsaPointerIsValid(p) && steps <= fl->count;
                     p = *(dsa_pointer *) dsa_get_address(kv_dsa, p), steps++)
                    kv_ptrs_add(&ptrs, (uint64) p);
                if (steps != fl->count)
                    kv_verify_report(rsinfo, NULL, "a free list of %d-byte blocks holds %llu blocks, not the %llu it counts",
                                     (int) kv_dsa_classes[c], (unsigned long long) steps,
                                     (unsigned long long) fl->count);
                LWLockRelease(&fl->lock);
            }
    }
    PG_FINALLY();
    {
        kv_worker_resume();
    }
    PG_END_TRY();

    if (ptrs.n > 1)
        qsort(ptrs.p, ptrs.n, sizeof(uint64), kv_u64_cmp);
    for (i = 1; i < ptrs.n; i++)
        if (ptrs.p[i] == ptrs.p[i - 1] && (i == 1 || ptrs.p[i] != ptrs.p[i - 2]))
            kv_verify_report(rsinfo, NULL,
                             "two entries, or an entry and a free list, share one allocation (%llu)",
                             (unsigned long long) ptrs.p[i]);
    if (vers.n > 1)
        qsort(vers.p, vers.n, sizeof(uint64), kv_u64_cmp);
    for (i = 1; i < vers.n; i++)
        if (vers.p[i] == vers.p[i - 1] && (i == 1 || vers.p[i] != vers.p[i - 2]))
            kv_verify_report(rsinfo, NULL, "two entries have the version %llu",
                             (unsigned long long) vers.p[i]);
    return (Datum) 0;
}

/*
 * Tuning hook, not part of the extension script: create it by hand to see
 * where evictions happen.
 *   CREATE FUNCTION kv_debug_counters(OUT alloc_fails bigint, OUT slices bigint,
 *     OUT rounds bigint, OUT worker_evicted bigint, OUT evicted bigint,
 *     OUT sweeps bigint, OUT fill_mark bigint, OUT used_bytes bigint)
 *   AS '$libdir/memkv', 'kv_debug_counters' LANGUAGE C;
 */
PG_FUNCTION_INFO_V1(kv_debug_counters);

Datum
kv_debug_counters(PG_FUNCTION_ARGS)
{
    TupleDesc   tupdesc;
    Datum       values[8];
    bool        nulls[8] = {0};

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "return type must be a row type");
    kv_attach();
    values[0] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->alloc_fails));
    values[1] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->slices));
    values[2] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->rounds));
    values[3] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->worker_evicted));
    values[4] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->evicted));
    values[5] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->sweeps));
    values[6] = Int64GetDatum((int64) pg_atomic_read_u64(&kv_shared->fill_mark));
    values[7] = Int64GetDatum((int64) kv_used_bytes());
    tupdesc = BlessTupleDesc(tupdesc);
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

#ifdef USE_ASSERT_CHECKING
/*
 * Test hook, assertion builds only, not part of the extension script: the
 * stress test creates it by hand. Prints the allocator's internal state to the
 * server log, so a test can check that a flushed store holds nothing but the
 * index's own structures.
 */
PG_FUNCTION_INFO_V1(kv_debug_dsa);

Datum
kv_debug_dsa(PG_FUNCTION_ARGS)
{
    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("must be superuser to dump the memkv allocator")));
    kv_attach();
    dsa_dump(kv_dsa);
    PG_RETURN_VOID();
}

/*
 * Test hook, assertion builds only: damage one entry on purpose, so a test can
 * check that verify() notices. what is one of: hash (the key no longer matches
 * its hash), type (an unknown kind), len (a hash or limiter of the wrong size),
 * klen (the key length is off by one), cap (the value longer than its space),
 * freed (the value's block put on a free list while still in use; undo it with
 * unfree before anything else touches the store). The store should be flushed
 * afterwards.
 */
PG_FUNCTION_INFO_V1(kv_debug_corrupt);

static dsa_pointer kv_debug_freed = InvalidDsaPointer;  /* what "freed" freed */
static int  kv_debug_freed_class;
static char kv_debug_saved[sizeof(dsa_pointer)];

Datum
kv_debug_corrupt(PG_FUNCTION_ARGS)
{
    KVKey       key;
    char       *what = text_to_cstring(PG_GETARG_TEXT_PP(1));
    KVEntry    *e;

    if (!superuser())
        ereport(ERROR,
                (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                 errmsg("must be superuser to damage the memkv store")));
    kv_attach();
    if (strcmp(what, "unfree") == 0)
    {
        /* take the block "freed" put on a free list off it again, and repair it */
        int         j;

        if (!DsaPointerIsValid(kv_debug_freed))
            elog(ERROR, "nothing was freed");
        for (j = 0; j < KV_FREELIST_SHARDS; j++)
        {
            KVFreeList *fl = &kv_shared->freelists[kv_debug_freed_class][j].list;
            dsa_pointer *link = &fl->head;

            LWLockAcquire(&fl->lock, LW_EXCLUSIVE);
            while (DsaPointerIsValid(*link))
            {
                if (*link == kv_debug_freed)
                {
                    *link = *(dsa_pointer *) dsa_get_address(kv_dsa, kv_debug_freed);
                    fl->count--;
                    break;
                }
                link = (dsa_pointer *) dsa_get_address(kv_dsa, *link);
            }
            LWLockRelease(&fl->lock);
        }
        memcpy(dsa_get_address(kv_dsa, kv_debug_freed), kv_debug_saved,
               sizeof(kv_debug_saved));
        kv_debug_freed = InvalidDsaPointer;
        PG_RETURN_VOID();
    }
    kv_key(PG_GETARG_TEXT_PP(0), &key);
    e = kv_find(&key, true);
    if (e == NULL)
        ereport(ERROR,
                (errcode(ERRCODE_NO_DATA_FOUND),
                 errmsg("no such key")));
    if (strcmp(what, "hash") == 0)
        e->hash.w[0] ^= 1;
    else if (strcmp(what, "type") == 0)
        e->type = 99;
    else if (strcmp(what, "len") == 0)
        e->len -= 1;
    else if (strcmp(what, "klen") == 0)
        e->klen += 1;
    else if (strcmp(what, "cap") == 0)
        e->len = e->vcap + 1;
    else if (strcmp(what, "freed") == 0)
    {
        /*
         * Free the value's block while the entry still uses it. The free
         * list's link overwrites the block's first bytes, the start of the
         * key, so keep them for unfree.
         */
        kv_debug_freed = e->data;
        kv_debug_freed_class = kv_class_of(kv_entry_bloblen(e));
        memcpy(kv_debug_saved, kv_entry_base(e), sizeof(kv_debug_saved));
        kvh_release_lock(kv_index, e);
        kv_freelist_push(kv_debug_freed_class, kv_debug_freed);
        PG_RETURN_VOID();
    }
    else
    {
        kvh_release_lock(kv_index, e);
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("unknown kind of damage \"%s\"", what)));
    }
    kvh_release_lock(kv_index, e);
    PG_RETURN_VOID();
}
#endif

/*
 * worker.c - memkv's background worker.
 *
 * It takes the work of keeping the store tidy off the write path:
 *
 *  - Every memkv.sweep_interval it scans the whole index, a lock partition at
 *    a time and under shared locks, dropping expired keys. That replaces
 *    calling sweep() from pg_cron.
 *  - It keeps memory free ahead of writes. Writes that can't get memory
 *    record how full the store was (KVShared.fill_mark, from the byte counts
 *    every backend keeps); the worker watches the bytes in use and, as they
 *    approach that mark, evicts the least recently used keys until a sixty-
 *    fourth of it is free again, a little at a time. So a write rarely has to evict for itself,
 *    and when it does, it only scans a slice of the index (see memkv.c).
 *
 * The candidates it evicts come from its last full scan: the oldest eighth of
 * the keys the policy may evict, oldest first. It builds the next list one
 * partition at a time while it uses the current one, so that a scan never
 * keeps it from evicting, and starts that list where the current one ends.
 *
 * The worker is a dynamic background worker, so it too needs no preload: the
 * first backend to use the store registers it, and the postmaster restarts it
 * if it dies. It connects to no database, only to the store; it shows in
 * pg_stat_activity as backend_type 'memkv worker'. memkv.worker = off stops it.
 *
 * Copyright (c) 2026, Bazyl Horsey. PostgreSQL License; see LICENSE.
 */
#include "memkv.h"

#include "access/xact.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "postmaster/interrupt.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/proc.h"
#include "tcop/tcopprot.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/wait_event.h"

#define KV_WORKER_RESTART   10      /* seconds before the postmaster restarts it */
#define KV_WORKER_RETRY     60      /* seconds before registering again after a failure */
#define KV_HEADROOM_SHIFT   6       /* keep fill_mark >> 6 free */
#define KV_POLL_MS          1       /* how often to look at memory once the store is full */
#define KV_TOPUP_SHIFT      6       /* top up once headroom >> this is used */
#define KV_SCAN_STEPS       2       /* partitions scanned between pauses */
#define KV_SCAN_PAUSE_MS    1       /* the pause */
#define KV_IDLE_MS          1000    /* longest sleep otherwise */
#define KV_EVICT_BATCH      64      /* keys evicted between looks at the memory in use */
#define KV_MARK_DRIFT_MS    1000    /* raise fill_mark after this long without a failed write */
#define KV_WORKER_POOL_MAX  524288  /* candidates per list, at most (12 MB) */
#define KV_DBCHECK_MS       10000   /* how often to look for dropped databases */

/* What the worker keeps between rounds of its loop. */
typedef struct KVWorker
{
    KVScan      cur;                /* candidates being evicted, oldest first */
    int         cur_pos;            /* next one to try */
    KVScan      next;               /* the scan being built, or a finished one */
    TimestampTz cur_started;        /* when the scan that made cur began */
    TimestampTz next_started;       /* and next */
    bool        next_is_sweep;      /* next looks at every key, from the start */
    int         next_part;          /* next partition to scan; -1: no scan going */
    bool        next_ready;         /* next is finished, waiting for cur to run out */
    TimestampTz next_sweep;         /* when a full scan is due */
    TimestampTz idle_until;         /* found nothing to evict: don't look before */
    uint64      seen_fails;         /* alloc_fails when we last looked */
    TimestampTz last_drift;         /* when fill_mark last moved */
    TimestampTz next_dbcheck;       /* when to look for dropped databases */
} KVWorker;

static uint32 kv_wait_event = 0;

/* ---------------------------------------------------------------------
 * Starting and waking the worker, from backends
 * ---------------------------------------------------------------------
 */

/*
 * Register the worker if nothing has yet. Cheap enough to call on every use
 * of the store: once a worker is registered it is one atomic read.
 */
void
kv_worker_maybe_start(void)
{
    BackgroundWorker worker;
    uint32      expected = 0;
    TimestampTz now;

    if (!kv_worker_enabled || !IsUnderPostmaster || IsBinaryUpgrade ||
        pg_atomic_read_u32(&kv_shared->worker_registered) != 0)
        return;
    now = GetCurrentTimestamp();
    if (now < (TimestampTz) pg_atomic_read_u64(&kv_shared->worker_retry_at))
        return;
    if (!pg_atomic_compare_exchange_u32(&kv_shared->worker_registered,
                                        &expected, 1))
        return;                         /* someone else is registering it */

    memset(&worker, 0, sizeof(worker));
    /*
     * A connection to no database, like the logical replication launcher's:
     * it gives the worker a row in pg_stat_activity, with its wait events, but
     * keeps it out of every database.
     */
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_ConsistentState;
    worker.bgw_restart_time = KV_WORKER_RESTART;
    snprintf(worker.bgw_library_name, BGW_MAXLEN, "memkv");
    snprintf(worker.bgw_function_name, BGW_MAXLEN, "memkv_worker_main");
    snprintf(worker.bgw_name, BGW_MAXLEN, "memkv worker");
    snprintf(worker.bgw_type, BGW_MAXLEN, "memkv worker");
    worker.bgw_main_arg = (Datum) 0;
    worker.bgw_notify_pid = 0;

    if (!RegisterDynamicBackgroundWorker(&worker, NULL))
    {
        pg_atomic_write_u64(&kv_shared->worker_retry_at,
                            (uint64) TimestampTzPlusSeconds(now, KV_WORKER_RETRY));
        pg_atomic_write_u32(&kv_shared->worker_registered, 0);
        ereport(WARNING,
                (errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
                 errmsg("memkv could not start its background worker"),
                 errdetail("Until it runs, writes evict for themselves and "
                           "expired keys are only dropped when they are read "
                           "or by sweep()."),
                 errhint("Raise max_worker_processes, or set memkv.worker "
                         "to off.")));
    }
}

/* Wake the worker, if one is running. */
void
kv_worker_wake(void)
{
    if (pg_atomic_read_u32(&kv_shared->worker_pid) != 0)
    {
        uint32      procno = pg_atomic_read_u32(&kv_shared->worker_procno);

        SetLatch(&GetPGProcByNumber(procno)->procLatch);
    }
}

/*
 * Have the worker stop changing the store until kv_worker_resume(): wait until
 * it has parked at a point where it holds nothing in the middle of a change,
 * or isn't running. Interruptible; the caller must resume even on error.
 */
void
kv_worker_pause(void)
{
    pg_atomic_fetch_add_u32(&kv_shared->pause_requests, 1);
    kv_worker_wake();
    while (pg_atomic_read_u32(&kv_shared->worker_pid) != 0 &&
           pg_atomic_read_u32(&kv_shared->worker_parked) == 0)
    {
        CHECK_FOR_INTERRUPTS();
        pg_usleep(1000L);
    }
}

void
kv_worker_resume(void)
{
    if (pg_atomic_sub_fetch_u32(&kv_shared->pause_requests, 1) == 0)
        kv_worker_wake();
}

/* ---------------------------------------------------------------------
 * The worker
 * ---------------------------------------------------------------------
 */

/*
 * A safe point: if anyone asked the worker to pause, say so and wait until
 * nobody does. Called with nothing held, between changes.
 */
static void
kv_worker_park_if_asked(void)
{
    if (pg_atomic_read_u32(&kv_shared->pause_requests) == 0)
        return;
    pg_atomic_write_u32(&kv_shared->worker_parked, 1);
    while (pg_atomic_read_u32(&kv_shared->pause_requests) != 0)
    {
        (void) WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                         10, kv_wait_event);
        ResetLatch(MyLatch);
        CHECK_FOR_INTERRUPTS();
    }
    pg_atomic_write_u32(&kv_shared->worker_parked, 0);
}

/* Forget being the worker, on the way out. */
static void
kv_worker_exit(int code, Datum arg)
{
    uint32      me = (uint32) MyProcPid;

    pg_atomic_write_u32(&kv_shared->worker_parked, 0);
    pg_atomic_compare_exchange_u32(&kv_shared->worker_pid, &me, 0);
}

/*
 * Become the worker. Fails if another one is running already (two were
 * registered at once, say), in which case this one should just go.
 */
static bool
kv_worker_claim(void)
{
    uint32      expected = 0;

    if (!pg_atomic_compare_exchange_u32(&kv_shared->worker_pid, &expected,
                                        (uint32) MyProcPid))
        return false;
    pg_atomic_write_u32(&kv_shared->worker_procno, (uint32) MyProcNumber);
    pg_atomic_write_u32(&kv_shared->worker_registered, 1);
    /* before_shmem_exit: by on_shmem_exit time the store is unmapped */
    before_shmem_exit(kv_worker_exit, (Datum) 0);
    return true;
}

/*
 * Scan the next partition into ws->next, starting a scan if none is going
 * (dropping a finished one nobody used), and drop the partition's expired
 * keys. After the last partition the scan is complete and counts as a sweep;
 * its candidates wait in ws->next until the current ones run out.
 */
static void
kv_worker_scan_step(KVWorker *ws)
{
    kv_worker_park_if_asked();          /* the step drops expired keys */
    if (ws->next_part < 0)
    {
        kv_scan_free(&ws->next);
        kv_scan_init(&ws->next, Min(kv_pool_size() * 2, KV_WORKER_POOL_MAX));
        ws->next_started = GetCurrentTimestamp();

        /*
         * The keys left in the current list are the oldest there are (the
         * ones used since have newer times), so the next list starts where
         * they end instead of collecting them again. But not after the time
         * the current list's scan began: that scan took a while, partition by
         * partition, and keys written meanwhile into partitions it had already
         * passed weren't in it; starting any later would leave them out of
         * both lists, and so out of eviction. A sweep, every
         * memkv.sweep_interval, looks at every key regardless. So does every
         * scan under the policies that don't go by when a key was last used.
         */
        if (ws->cur_pos < ws->cur.npool && !ws->next_is_sweep && kv_policy_is_lru())
            ws->next.newer_than = Min(ws->cur.pool[ws->cur.npool - 1].atime,
                                      ws->cur_started);
        ws->next_part = 0;
        ws->next_ready = false;
    }
    kv_scan_partition(&ws->next, ws->next_part, GetCurrentTimestamp());
    kv_drop_expired(&ws->next);
    if (++ws->next_part < KVH_NUM_PARTITIONS)
        return;

    kv_scan_finish(&ws->next);
    pg_atomic_write_u64(&kv_shared->evict_hint, (uint64) ws->next.neligible);
    pg_atomic_fetch_add_u64(&kv_shared->sweeps, 1);
    pg_atomic_write_u64(&kv_shared->last_sweep, (uint64) GetCurrentTimestamp());
    ws->next_part = -1;
    ws->next_ready = true;
    ws->next_is_sweep = false;
    ws->next_sweep = kv_sweep_interval_ms > 0 ?
        TimestampTzPlusMilliseconds(GetCurrentTimestamp(), kv_sweep_interval_ms) :
        DT_NOEND;
}

/* The current candidates ran out: move on to a finished scan's. */
static void
kv_worker_swap(KVWorker *ws)
{
    KVScan      tmp = ws->cur;

    Assert(ws->next_ready);
    ws->cur = ws->next;
    ws->cur_pos = 0;
    ws->cur_started = ws->next_started;
    ws->next = tmp;
    ws->next_ready = false;
}

/*
 * The store has filled up before: evict until the bytes in use are a sixty-
 * fourth below the mark, if they have come within half that of it. Returns
 * whether it did any work.
 */
static bool
kv_worker_keep_headroom(KVWorker *ws)
{
    uint64      mark = pg_atomic_read_u64(&kv_shared->fill_mark);
    uint64      headroom;
    uint64      used;
    int         fruitless = 0;      /* full scans that let us evict nothing */
    int64       n;

    if (mark == 0 || kv_eviction_policy == KV_EVICT_NONE || !kv_store_is_large() ||
        GetCurrentTimestamp() < ws->idle_until)
        return false;
    headroom = mark >> KV_HEADROOM_SHIFT;
    used = kv_used_bytes();

    /*
     * Top the headroom up as soon as a little of it is gone: small, frequent
     * batches spread the worker's work out evenly, which matters most where
     * the server's CPU is capped.
     */
    if (used + headroom - (headroom >> KV_TOPUP_SHIFT) <= mark)
        return false;

    while (used + headroom > mark)
    {
        if (ws->cur_pos >= ws->cur.npool)
        {
            /* out of candidates: take a finished scan's, or make one */
            if (ws->next_ready)
            {
                kv_worker_swap(ws);
                if (ws->cur.npool == 0 || ++fruitless > 2)
                {
                    /*
                     * Nothing left the policy lets us evict (volatile-lru
                     * with no keys that have a TTL, say). Scanning again at
                     * once would find the same, so wait a while.
                     */
                    ws->idle_until = TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
                                                                 KV_IDLE_MS);
                    return true;
                }
            }
            else
                kv_worker_scan_step(ws);
            CHECK_FOR_INTERRUPTS();
            continue;
        }
        kv_worker_park_if_asked();
        n = kv_evict_candidates(&ws->cur, &ws->cur_pos, KV_EVICT_BATCH);
        if (n > 0)
        {
            fruitless = 0;
            pg_atomic_fetch_add_u64(&kv_shared->worker_evicted, (uint64) n);
        }
        used = kv_used_bytes();
        CHECK_FOR_INTERRUPTS();
    }

    /* half the candidates gone: start on the next list before they run out */
    if (ws->next_part < 0 && !ws->next_ready && ws->cur.npool > 0 &&
        ws->cur_pos * 2 >= ws->cur.npool)
        kv_worker_scan_step(ws);
    return true;
}

/*
 * Are the current candidates nearly gone, with no next list ready? Then a scan
 * under way should go on without pausing.
 */
static bool
kv_worker_scan_urgent(KVWorker *ws)
{
    return !ws->next_ready && ws->cur.npool > 0 &&
        (ws->cur.npool - ws->cur_pos) * 4 < ws->cur.npool;
}

/*
 * How full the store gets can change: the mark is set when a write fails,
 * and a mix of sizes that fragments less, or a flush, leaves it too low. So
 * while no write has failed for a while, raise it a little at a time; if it
 * gets too high, a write fails and sets it again.
 */
static void
kv_worker_drift_mark(KVWorker *ws, TimestampTz now)
{
    uint64      fails = pg_atomic_read_u64(&kv_shared->alloc_fails);
    uint64      mark;
    uint64      cap = (uint64) kv_max_memory_mb * 1024 * 1024;

    if (fails != ws->seen_fails)
    {
        ws->seen_fails = fails;
        ws->last_drift = now;
        return;
    }
    if (!TimestampDifferenceExceeds(ws->last_drift, now, KV_MARK_DRIFT_MS))
        return;
    ws->last_drift = now;
    mark = pg_atomic_read_u64(&kv_shared->fill_mark);
    if (mark > 0 && mark < cap)
        pg_atomic_write_u64(&kv_shared->fill_mark, Min(cap, mark + (mark >> 8) + 1));
}

/*
 * Delete the keys of databases that have been dropped. The worker is in no
 * database, but it can read the shared catalogs, pg_database among them, in a
 * transaction of its own.
 */
static void
kv_worker_check_databases(void)
{
    MemoryContext cxt = CurrentMemoryContext;
    int64       n;

    StartTransactionCommand();
    n = kv_drop_gone_databases();
    CommitTransactionCommand();
    MemoryContextSwitchTo(cxt);
    if (n > 0)
        elog(LOG, "memkv worker deleted " INT64_FORMAT " keys of dropped databases", n);
}

void
memkv_worker_main(Datum arg)
{
    KVWorker    ws;
    MemoryContext cxt;

    pqsignal(SIGHUP, SignalHandlerForConfigReload);
    pqsignal(SIGTERM, die);
    BackgroundWorkerUnblockSignals();
    BackgroundWorkerInitializeConnection(NULL, NULL, 0);

    kv_attach_store();
    if (!kv_worker_enabled)
    {
        /* turned off before we got going: leave it to a backend to restart */
        pg_atomic_write_u32(&kv_shared->worker_registered, 0);
        proc_exit(0);
    }
    if (!kv_worker_claim())
        proc_exit(0);                   /* another worker is running */

    kv_wait_event = WaitEventExtensionNew("MemkvWorkerMain");
    cxt = AllocSetContextCreate(TopMemoryContext, "memkv worker",
                                ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(cxt);

    memset(&ws, 0, sizeof(ws));
    kv_scan_init(&ws.cur, 1);
    kv_scan_init(&ws.next, 1);
    ws.next_part = -1;
    ws.next_ready = false;
    ws.seen_fails = pg_atomic_read_u64(&kv_shared->alloc_fails);
    ws.last_drift = GetCurrentTimestamp();
    ws.next_sweep = kv_sweep_interval_ms > 0 ?
        TimestampTzPlusMilliseconds(GetCurrentTimestamp(), kv_sweep_interval_ms) :
        DT_NOEND;

    elog(LOG, "memkv worker started");

    for (;;)
    {
        TimestampTz now;
        long        timeout;

        CHECK_FOR_INTERRUPTS();
        kv_worker_park_if_asked();
        if (ConfigReloadPending)
        {
            ConfigReloadPending = false;
            ProcessConfigFile(PGC_SIGHUP);
            if (!kv_worker_enabled)
            {
                /* turned off: go for good, and let a backend start one later */
                pg_atomic_write_u32(&kv_shared->worker_registered, 0);
                elog(LOG, "memkv worker stopping: memkv.worker is off");
                proc_exit(0);
            }
            ws.next_sweep = kv_sweep_interval_ms > 0 ?
                TimestampTzPlusMilliseconds(GetCurrentTimestamp(), kv_sweep_interval_ms) :
                DT_NOEND;
        }
        kv_attach_store();              /* picks up a new memkv.max_memory */

        now = GetCurrentTimestamp();
        if (now >= ws.next_dbcheck)
        {
            kv_worker_check_databases();
            ws.next_dbcheck = TimestampTzPlusMilliseconds(now, KV_DBCHECK_MS);
        }
        kv_worker_drift_mark(&ws, now);
        kv_worker_keep_headroom(&ws);

        /*
         * A scan under way goes on a few partitions at a time, with a short
         * pause in between, so that its work is spread out and keeping
         * headroom gets a look in; a due sweep starts one. If the current
         * candidates are nearly used up, the scan goes on without pausing.
         */
        timeout = -1;
        if (ws.next_part >= 0 || now >= ws.next_sweep)
        {
            int         i;

            if (ws.next_part < 0)
                ws.next_is_sweep = true;    /* a sweep starting: every key */

            for (i = 0; i < KV_SCAN_STEPS; i++)
            {
                kv_worker_scan_step(&ws);
                if (ws.next_part < 0)
                    break;              /* that was the last partition */
            }
            if (ws.next_part >= 0)
            {
                if (kv_worker_scan_urgent(&ws))
                    continue;
                timeout = KV_SCAN_PAUSE_MS;
            }
        }
        else if (ws.next_ready && ws.cur_pos >= ws.cur.npool)
            kv_worker_swap(&ws);

        if (timeout >= 0)
            ;                           /* pausing a scan */
        else if (pg_atomic_read_u64(&kv_shared->fill_mark) > 0)
            timeout = KV_POLL_MS;
        else if (ws.next_sweep == DT_NOEND)
            timeout = KV_IDLE_MS;
        else
            timeout = Max(1, Min(KV_IDLE_MS,
                                 TimestampDifferenceMilliseconds(now, ws.next_sweep)));

        (void) WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                         timeout, kv_wait_event);
        ResetLatch(MyLatch);
    }
}

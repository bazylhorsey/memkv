-- The background worker: it starts on first use, drops expired keys nobody
-- reads, evicts ahead of writes in a large store, and stops and starts again
-- with memkv.worker. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/worker.sql
-- It changes memkv.sweep_interval and memkv.max_memory while it runs.
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT count(*) > 0 AS have_dblink FROM pg_available_extensions WHERE name = 'dblink' \gset
\if :have_dblink
CREATE EXTENSION IF NOT EXISTS dblink;
\endif

-- Wait until a new session has these settings (memkv.worker, max_memory and
-- sweep_interval): pg_reload_conf() only asks the postmaster to reload, and a
-- session started before it has would still have the old ones. The probe
-- loads memkv, for its settings, without touching the store, so it can't start
-- the worker. Without dblink, it waits a second. (A function in public, not
-- pg_temp, because the test reconnects.)
CREATE OR REPLACE FUNCTION memkv_t_settled(want text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    conn text := format('host=%s port=%s dbname=%s',
                        split_part(current_setting('unix_socket_directories'), ',', 1),
                        current_setting('port'), current_database());
    got text;
BEGIN
    IF NOT EXISTS (SELECT 1 FROM pg_extension WHERE extname = 'dblink') THEN
        PERFORM pg_sleep(1);
        RETURN;
    END IF;
    FOR i IN 1..100 LOOP
        SELECT v INTO got FROM dblink(conn,
            $q$LOAD 'memkv';
               SELECT current_setting('memkv.worker') || ' ' || current_setting('memkv.max_memory') || ' ' ||
                      current_setting('memkv.sweep_interval')$q$) AS t(v text);
        IF got = want THEN
            RETURN;
        END IF;
        PERFORM pg_sleep(0.1);
    END LOOP;
    RAISE EXCEPTION 'the settings did not change to % (still %)', want, got;
END $$;

-- a failed run may have left the worker off or the cap small
ALTER SYSTEM RESET memkv.worker;
ALTER SYSTEM RESET memkv.max_memory;
ALTER SYSTEM SET memkv.sweep_interval = '200ms';
SELECT pg_reload_conf() \gset
SELECT memkv_t_settled('on 64MB 200ms') \gset
\c
SELECT memkv.flush() \gset

-- Wait up to five seconds for the worker to be running or gone.
-- (a function in public, not pg_temp, because the test reconnects)
CREATE OR REPLACE FUNCTION memkv_t_worker_running(want boolean) RETURNS boolean LANGUAGE plpgsql AS $$
DECLARE i int;
BEGIN
    FOR i IN 1..50 LOOP
        PERFORM pg_stat_clear_snapshot();   -- pg_stat_activity is a snapshot per transaction
        IF ((SELECT worker_pid FROM memkv.stats()) IS NOT NULL) = want AND
           (EXISTS (SELECT 1 FROM pg_stat_activity WHERE backend_type = 'memkv worker')) = want THEN
            RETURN true;
        END IF;
        PERFORM pg_sleep(0.1);
    END LOOP;
    RETURN false;
END $$;

DO $$
DECLARE
    e0 bigint;
BEGIN
    -- the first use of the store started it
    ASSERT memkv_t_worker_running(true), 'the worker did not start';
    ASSERT (SELECT pid FROM pg_stat_activity WHERE backend_type = 'memkv worker') =
           (SELECT worker_pid FROM memkv.stats()), 'stats() names the worker';

    -- expired keys go without anyone reading them
    SELECT expired INTO e0 FROM memkv.stats();
    PERFORM memkv.set('w' || g, 'x', interval '100 milliseconds') FROM generate_series(1, 1000) g;
    PERFORM pg_sleep(1.5);
    ASSERT (SELECT expired FROM memkv.stats()) >= e0 + 1000,
           format('the worker dropped %s of 1000 expired keys',
                  (SELECT expired FROM memkv.stats()) - e0);
END $$;

-- memkv.worker = off stops it, and nothing starts it again
ALTER SYSTEM SET memkv.worker = off;
SELECT pg_reload_conf() \gset
SELECT memkv_t_settled('off 64MB 200ms') \gset
\c
DO $$
BEGIN
    ASSERT memkv_t_worker_running(false), 'the worker did not stop';
    ASSERT memkv.set('a', 'b') AND memkv.get('a') = 'b', 'memkv works without it';
    PERFORM pg_sleep(0.5);
    ASSERT memkv_t_worker_running(false), 'something started the worker while it is off';
END $$;

-- and on again: the next use starts it
ALTER SYSTEM RESET memkv.worker;
SELECT pg_reload_conf() \gset
SELECT memkv_t_settled('on 64MB 200ms') \gset
\c
DO $$
BEGIN
    PERFORM memkv.get('a');
    ASSERT memkv_t_worker_running(true), 'the worker did not start again';
END $$;

-- In a store of more than 65536 keys the worker evicts ahead of the writes, so
-- that they rarely have to make room for themselves: a few writes that find
-- the store full teach it how full the store gets, and from then on it keeps a
-- little memory free. Small values, so that the index is most of the memory.
-- 9MB holds about 77,000 such keys, comfortably over 65536, and fills up
-- before the index needs its next, larger bucket array (a store where that is
-- what fails first never fills with small values, and never sets the mark).
ALTER SYSTEM SET memkv.max_memory = '9MB';
SELECT pg_reload_conf() \gset
SELECT memkv_t_settled('on 9MB 200ms') \gset
\c
SELECT memkv.flush() \gset
CREATE OR REPLACE FUNCTION memkv_t_counters(OUT alloc_fails bigint, OUT slices bigint,
    OUT rounds bigint, OUT worker_evicted bigint, OUT evicted bigint,
    OUT sweeps bigint, OUT fill_mark bigint, OUT used_bytes bigint)
AS '$libdir/memkv', 'kv_debug_counters' LANGUAGE C;
DO $$
DECLARE
    c0 record;
    c1 record;
    i int;
BEGIN
    -- fill it, past full
    FOR i IN 1..150000 LOOP
        PERFORM memkv.set('f' || i, 'v');
    END LOOP;
    ASSERT (SELECT keys FROM memkv.stats()) > 65536,
           format('the store is large: %s keys', (SELECT keys FROM memkv.stats()));
    PERFORM pg_sleep(0.3);
    SELECT * INTO c0 FROM memkv_t_counters();
    ASSERT c0.fill_mark > 0, 'a write that found the store full set the mark';

    -- then keep writing new keys: the worker does the evicting
    FOR i IN 150001..250000 LOOP
        PERFORM memkv.set('f' || i, 'v');
        IF i % 5000 = 0 THEN
            PERFORM pg_sleep(0.02);     -- the worker is paced; let it keep up
        END IF;
    END LOOP;
    SELECT * INTO c1 FROM memkv_t_counters();
    ASSERT c1.worker_evicted - c0.worker_evicted > 50000,
           format('the worker evicted %s keys', c1.worker_evicted - c0.worker_evicted);
    -- (a few do, more on a busy machine: the worker is paced, not instant)
    ASSERT c1.alloc_fails - c0.alloc_fails < 2000,
           format('%s of 100000 writes still had to make room', c1.alloc_fails - c0.alloc_fails);
    ASSERT c1.used_bytes <= c1.fill_mark, 'and it kept memory free';
    ASSERT memkv.get('f250000') = 'v' AND memkv.get('f1') IS NULL, 'the newest stay, the oldest went';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0, 'the store is sound';
END $$;

SELECT memkv.flush() \gset
ALTER SYSTEM RESET memkv.max_memory;
ALTER SYSTEM RESET memkv.sweep_interval;
SELECT pg_reload_conf() \gset
SELECT memkv_t_settled('on 64MB 10s') \gset
\c
DROP FUNCTION memkv_t_worker_running(boolean);
DROP FUNCTION memkv_t_counters();
DROP FUNCTION memkv_t_settled(text);

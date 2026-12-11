-- The eviction policies that don't go by when a key was last used:
-- volatile-ttl, allkeys-random and volatile-random. (allkeys-lru and
-- noeviction are in eviction.sql, volatile-lru in volatile.sql.) Every check
-- is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/policies.sql
-- It changes memkv.max_memory and memkv.eviction_policy while it runs.
CREATE EXTENSION IF NOT EXISTS memkv;

-- ---------------------------------------------------------------------
-- volatile-ttl: of the keys with a TTL, the soonest to expire go first
-- ---------------------------------------------------------------------
ALTER SYSTEM SET memkv.max_memory = '1MB';
ALTER SYSTEM SET memkv.eviction_policy = 'volatile-ttl';
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
SELECT memkv.flush() \gset
DO $$
DECLARE
    i int;
    e0 bigint;
    gone int;
    kept int;
    first_kept int;
    last_gone int;
BEGIN
    ASSERT current_setting('memkv.eviction_policy') = 'volatile-ttl';
    ASSERT (SELECT eviction_policy FROM memkv.info()) = 'volatile-ttl', 'info() names the policy';
    -- 200 keys with a TTL, written in an order that has nothing to do with
    -- when they expire: t1 expires first, t200 last
    FOR i IN SELECT g FROM generate_series(1, 200) g ORDER BY md5(g::text) LOOP
        PERFORM memkv.set('t' || i, repeat('t', 1000));
        PERFORM memkv.expire_at('t' || i, now() + interval '1 hour' + i * interval '1 minute');
    END LOOP;
    -- the ones that expire soonest are the most recently used: LRU would keep them
    PERFORM memkv.get('t' || g) FROM generate_series(1, 60) g;
    SELECT evicted INTO e0 FROM memkv.stats();

    -- then keys with no TTL, until some of the 200 have been evicted
    i := 0;
    LOOP
        i := i + 1;
        ASSERT i < 5000, 'the store never filled up';
        PERFORM memkv.set('p' || i, repeat('p', 1000));
        EXIT WHEN (SELECT evicted FROM memkv.stats()) >= e0 + 30;
    END LOOP;

    SELECT count(*) FILTER (WHERE NOT memkv.exists('t' || g)), count(*) FILTER (WHERE memkv.exists('t' || g)),
           min(g) FILTER (WHERE memkv.exists('t' || g)), max(g) FILTER (WHERE NOT memkv.exists('t' || g))
    INTO gone, kept, first_kept, last_gone FROM generate_series(1, 200) g;
    ASSERT gone >= 30 AND kept > 0, format('%s of the 200 were evicted', gone);
    ASSERT last_gone < first_kept,
           format('t%s was evicted though t%s, which expires sooner, was kept', last_gone, first_kept);
    ASSERT memkv.exists(ARRAY(SELECT 'p' || g FROM generate_series(1, i) g)) = i, 'a key without a TTL was evicted';

    -- a key whose expiry is pushed back goes to the back of the queue
    PERFORM memkv.expire_at('t' || first_kept, now() + interval '10 hours');
    SELECT evicted INTO e0 FROM memkv.stats();
    LOOP
        i := i + 1;
        ASSERT i < 5000, 'the store stopped evicting';
        PERFORM memkv.set('p' || i, repeat('p', 1000));
        EXIT WHEN (SELECT evicted FROM memkv.stats()) >= e0 + 20;
    END LOOP;
    ASSERT memkv.exists('t' || first_kept) AND NOT memkv.exists('t' || (first_kept + 1)),
           'the key with the later expiry outlives the next one';

    -- when no key with a TTL is left, the store is full
    BEGIN
        FOR j IN 1..5000 LOOP
            PERFORM memkv.set('q' || j, repeat('q', 1000));
        END LOOP;
        ASSERT false, 'a store of keys without TTLs must fill up under volatile-ttl';
    EXCEPTION WHEN out_of_memory THEN NULL;
    END;
    ASSERT memkv.exists(ARRAY(SELECT 'p' || g FROM generate_series(1, i) g)) = i, 'and no key without a TTL went';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- ---------------------------------------------------------------------
-- allkeys-random: any key, whenever it was used
-- ---------------------------------------------------------------------
ALTER SYSTEM SET memkv.eviction_policy = 'allkeys-random';
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
SELECT memkv.flush() \gset
DO $$
DECLARE
    old_kept int;
    new_gone int;
    live int;
BEGIN
    ASSERT current_setting('memkv.eviction_policy') = 'allkeys-random';
    -- three thousand keys into a store that holds about seven hundred, some with a TTL
    FOR i IN 1..3000 LOOP
        PERFORM memkv.set('k' || i, repeat('x', 1000), CASE WHEN i % 3 = 0 THEN interval '1 hour' END);
    END LOOP;
    SELECT count(*) INTO live FROM generate_series(1, 3000) g WHERE memkv.exists('k' || g);
    ASSERT live BETWEEN 300 AND 1000 AND (SELECT evicted FROM memkv.stats()) > 1500,
           format('%s keys live: the cap holds, by evicting', live);
    -- LRU would have kept exactly the newest: here some old keys are still
    -- there and some of the newest have gone
    SELECT count(*) INTO old_kept FROM generate_series(1, 2000) g WHERE memkv.exists('k' || g);
    SELECT count(*) INTO new_gone FROM generate_series(2701, 3000) g WHERE NOT memkv.exists('k' || g);
    ASSERT old_kept > 10, format('only %s of the first 2000 keys are left: that is not random', old_kept);
    ASSERT new_gone > 3, format('only %s of the last 300 keys went: that is not random', new_gone);
    -- keys with and without a TTL both go
    ASSERT (SELECT count(*) FROM generate_series(3, 3000, 3) g WHERE NOT memkv.exists('k' || g)) > 300 AND
           (SELECT count(*) FROM generate_series(1, 3000, 3) g WHERE NOT memkv.exists('k' || g)) > 300;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- ---------------------------------------------------------------------
-- volatile-random: only keys with a TTL, in no order
-- ---------------------------------------------------------------------
ALTER SYSTEM SET memkv.eviction_policy = 'volatile-random';
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
SELECT memkv.flush() \gset
DO $$
DECLARE
    i int;
    e0 bigint;
    kept int;
BEGIN
    ASSERT current_setting('memkv.eviction_policy') = 'volatile-random';
    PERFORM memkv.set('t' || g, repeat('t', 1000), interval '1 hour') FROM generate_series(1, 300) g;
    SELECT evicted INTO e0 FROM memkv.stats();
    i := 0;
    LOOP
        i := i + 1;
        ASSERT i < 5000, 'the store never filled up';
        PERFORM memkv.set('p' || i, repeat('p', 1000));
        EXIT WHEN (SELECT evicted FROM memkv.stats()) >= e0 + 100;
    END LOOP;
    SELECT count(*) INTO kept FROM generate_series(1, 300) g WHERE memkv.exists('t' || g);
    ASSERT kept BETWEEN 1 AND 200, format('%s of the 300 keys with a TTL are left', kept);
    -- not the oldest hundred: some of the first written survive, some of the last went
    ASSERT (SELECT count(*) FROM generate_series(1, 100) g WHERE memkv.exists('t' || g)) > 5 AND
           (SELECT count(*) FROM generate_series(201, 300) g WHERE NOT memkv.exists('t' || g)) > 5,
           'they went in no order';
    ASSERT memkv.exists(ARRAY(SELECT 'p' || g FROM generate_series(1, i) g)) = i, 'a key without a TTL was evicted';
    BEGIN
        FOR j IN 1..5000 LOOP
            PERFORM memkv.set('q' || j, repeat('q', 1000));
        END LOOP;
        ASSERT false, 'a store of keys without TTLs must fill up under volatile-random';
    EXCEPTION WHEN out_of_memory THEN NULL;
    END;
    ASSERT (SELECT count(*) FROM generate_series(1, 300) g WHERE memkv.exists('t' || g)) = 0,
           'every key with a TTL went first';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- ---------------------------------------------------------------------
-- In a large store, where the background worker evicts ahead of the writes:
-- the same policies, through the worker's lists of candidates.
-- ---------------------------------------------------------------------
CREATE OR REPLACE FUNCTION memkv_t_counters(OUT alloc_fails bigint, OUT slices bigint,
    OUT rounds bigint, OUT worker_evicted bigint, OUT evicted bigint,
    OUT sweeps bigint, OUT fill_mark bigint, OUT used_bytes bigint)
AS '$libdir/memkv', 'kv_debug_counters' LANGUAGE C;
-- Fill a 9MB store past full with small keys, then keep writing, and say how
-- many keys the worker evicted meanwhile. Odd keys get a TTL that grows with i.
CREATE OR REPLACE FUNCTION memkv_t_churn() RETURNS bigint LANGUAGE plpgsql AS $$
DECLARE
    c0 record;
    c1 record;
BEGIN
    FOR i IN 1..150000 LOOP
        PERFORM memkv.set('f' || i, 'v', CASE WHEN i % 2 = 1 THEN interval '1 hour' + i * interval '1 second' END);
    END LOOP;
    PERFORM pg_sleep(0.3);
    SELECT * INTO c0 FROM memkv_t_counters();
    ASSERT c0.fill_mark > 0, 'a write that found the store full set the mark';
    FOR i IN 150001..250000 LOOP
        PERFORM memkv.set('f' || i, 'v', CASE WHEN i % 2 = 1 THEN interval '1 hour' + i * interval '1 second' END);
        IF i % 5000 = 0 THEN
            PERFORM pg_sleep(0.02);     -- the worker is paced; let it keep up
        END IF;
    END LOOP;
    SELECT * INTO c1 FROM memkv_t_counters();
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0, 'the store is sound';
    RETURN c1.worker_evicted - c0.worker_evicted;
END $$;

ALTER SYSTEM SET memkv.max_memory = '9MB';
ALTER SYSTEM SET memkv.eviction_policy = 'allkeys-random';
SELECT pg_reload_conf() \gset
SELECT pg_sleep(1.5) \gset
\c
SELECT memkv.flush() \gset
DO $$
DECLARE
    n bigint := memkv_t_churn();
BEGIN
    ASSERT current_setting('memkv.eviction_policy') = 'allkeys-random' AND current_setting('memkv.max_memory') = '9MB';
    ASSERT n > 20000, format('allkeys-random: the worker evicted %s keys', n);
    ASSERT (SELECT count(*) FROM generate_series(1, 150000, 500) g WHERE memkv.exists('f' || g)) > 5,
           'some of the oldest keys are still there';
END $$;

ALTER SYSTEM SET memkv.eviction_policy = 'volatile-ttl';
SELECT pg_reload_conf() \gset
SELECT pg_sleep(1.5) \gset
\c
SELECT memkv.flush() \gset
DO $$
DECLARE
    n bigint;
    first_kept int;
    last_gone int;
BEGIN
    ASSERT current_setting('memkv.eviction_policy') = 'volatile-ttl';
    -- half the keys have no TTL and can't go, so the store fills with them
    -- sooner or later: stop there
    BEGIN
        n := memkv_t_churn();
    EXCEPTION WHEN out_of_memory THEN n := -1;
    END;
    ASSERT n <> 0, 'volatile-ttl: the worker evicted nothing';
    -- every key without a TTL that was written is still there
    ASSERT NOT EXISTS (SELECT 1 FROM generate_series(2, 60000, 2) g WHERE NOT memkv.exists('f' || g)),
           'a key without a TTL was evicted';
    -- of the keys with one, those that expire soonest went first
    SELECT min(g) FILTER (WHERE memkv.exists('f' || g)), max(g) FILTER (WHERE NOT memkv.exists('f' || g))
    INTO first_kept, last_gone FROM generate_series(1, 60001, 2) g;
    ASSERT last_gone IS NOT NULL, 'no key with a TTL was evicted';
    ASSERT first_kept IS NULL OR last_gone < first_kept + 4000,
           format('f%s went while f%s, which expires long before it, stayed', last_gone, first_kept);
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

SELECT memkv.flush() \gset
ALTER SYSTEM RESET memkv.max_memory;
ALTER SYSTEM RESET memkv.eviction_policy;
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
DROP FUNCTION memkv_t_churn();
DROP FUNCTION memkv_t_counters();

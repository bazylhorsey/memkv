-- memkv.transactional: writes that take effect when the transaction commits,
-- and not at all when it rolls back. A second session, through dblink, checks
-- what other sessions see. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/transactional.sql
-- It needs dblink (contrib), and skips itself without it.
SELECT count(*) > 0 AS have_dblink FROM pg_available_extensions WHERE name = 'dblink' \gset
\if :have_dblink

CREATE EXTENSION IF NOT EXISTS memkv;
CREATE EXTENSION IF NOT EXISTS dblink;
SELECT memkv.flush() \gset
-- a failed run may have left the store small or strict
ALTER SYSTEM RESET memkv.max_memory;
ALTER SYSTEM RESET memkv.eviction_policy;
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
SELECT dblink_connect('memkv_t', format('host=%s port=%s dbname=%s',
                      split_part(current_setting('unix_socket_directories'), ',', 1),
                      current_setting('port'), current_database())) \gset

-- what another session sees of a key, and a statement run there
CREATE FUNCTION pg_temp.other(q text) RETURNS text LANGUAGE sql AS
$$ SELECT v FROM dblink('memkv_t', q) AS t(v text) $$;

-- Wait until a new session has these settings: pg_reload_conf() only asks the
-- postmaster to reload, and under load \c can be quicker. (A function in
-- public, not pg_temp, because the test reconnects.)
CREATE OR REPLACE FUNCTION memkv_t_wait_settings(want text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    conn text := format('host=%s port=%s dbname=%s',
                        split_part(current_setting('unix_socket_directories'), ',', 1),
                        current_setting('port'), current_database());
    i int;
BEGIN
    FOR i IN 1..100 LOOP
        -- (memkv.exists loads memkv, so the settings are its, not placeholders)
        IF (SELECT v FROM dblink(conn, $q$SELECT current_setting('memkv.max_memory') || ' ' ||
                                          current_setting('memkv.eviction_policy')
                                          FROM (SELECT memkv.exists('memkv_t')) s$q$) AS t(v text)) = want THEN
            RETURN;
        END IF;
        PERFORM pg_sleep(0.1);
    END LOOP;
    RAISE EXCEPTION 'the settings did not change to %', want;
END $$;

SET memkv.transactional = on;

-- 1. A committed transaction's writes appear at commit, not before.
BEGIN;
DO $$
BEGIN
    ASSERT memkv.set('s', 'one') AND memkv.incr('n') = 1 AND memkv.incr('n', 4) = 5;
    PERFORM memkv.hset('h', 'f', 'v');
    PERFORM memkv.mset(ARRAY['m1', 'm2'], ARRAY['a', 'b']);
    PERFORM memkv.set('j', '{"x": 1}'::jsonb, interval '1 hour');

    -- this transaction sees its own writes
    ASSERT memkv.get('s') = 'one' AND memkv.get('n') = '5' AND memkv.exists('s'), 'reads its own writes';
    ASSERT memkv.hget('h', 'f') = 'v' AND memkv.hlen('h') = 1, 'hashes too';
    ASSERT memkv.mget(ARRAY['m1', 'm2', 'nope']) = ARRAY['a', 'b', NULL], 'and mget';
    ASSERT (SELECT array_agg(value ORDER BY key) FROM memkv.mget_rows(ARRAY['m1', 'm2'])) = ARRAY['a', 'b'], 'and mget_rows';
    ASSERT memkv.get_jsonb('j') ->> 'x' = '1' AND memkv.ttl('j') <= interval '1 hour', 'and jsonb with a TTL';

    -- nobody else does, and nothing is in the store yet
    ASSERT pg_temp.other($q$SELECT memkv.get('s')$q$) IS NULL, 'another session sees nothing yet';
    ASSERT pg_temp.other($q$SELECT memkv.hget('h', 'f')$q$) IS NULL;
    ASSERT (SELECT keys FROM memkv.stats()) = 0, 'the store is untouched';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT pg_temp.other($q$SELECT memkv.get('s')$q$) = 'one', 'after commit everyone sees it';
    ASSERT pg_temp.other($q$SELECT memkv.get('n')$q$) = '5';
    ASSERT pg_temp.other($q$SELECT memkv.hget('h', 'f')$q$) = 'v';
    ASSERT pg_temp.other($q$SELECT memkv.get('m2')$q$) = 'b';
    ASSERT pg_temp.other($q$SELECT memkv.get('j')$q$) = '{"x": 1}';
    ASSERT (SELECT keys FROM memkv.stats()) = 6;
END $$;

-- 2. A rolled-back transaction's writes never happen.
BEGIN;
DO $$
BEGIN
    PERFORM memkv.set('s', 'two');
    ASSERT memkv.del('n'), 'del of a key this transaction sees';
    ASSERT memkv.get('n') IS NULL AND NOT memkv.exists('n');
    PERFORM memkv.hdel('h', 'f');
    ASSERT memkv.hlen('h') = 0;
    PERFORM memkv.set('new', 'x');
    PERFORM memkv.expire('m1', interval '1 second');
END $$;
ROLLBACK;
DO $$
BEGIN
    ASSERT memkv.get('s') = 'one' AND memkv.get('n') = '5' AND memkv.hget('h', 'f') = 'v', 'rolled back';
    ASSERT NOT memkv.exists('new') AND memkv.ttl('m1') = 'infinity', 'nothing of it happened';
END $$;

-- 3. Savepoints: rolling back to one drops the writes made since, and keeps
-- the ones before; a PL/pgSQL block that catches an error drops its own.
BEGIN;
SELECT memkv.set('sp', 'before') \gset
SAVEPOINT a;
SELECT memkv.set('sp', 'inside'), memkv.set('sp2', 'inside') \gset
ROLLBACK TO SAVEPOINT a;
SELECT memkv.incr('spn') \gset
SAVEPOINT b;
SELECT memkv.incr('spn', 10) \gset
RELEASE SAVEPOINT b;
DO $$
BEGIN
    ASSERT memkv.get('sp') = 'before' AND NOT memkv.exists('sp2'), 'rolled back to the savepoint';
    ASSERT memkv.get('spn') = '11', 'a released savepoint keeps its writes';
    BEGIN
        PERFORM memkv.set('blk', 'x');
        PERFORM memkv.incr('spn');
        RAISE EXCEPTION 'undo';
    EXCEPTION WHEN raise_exception THEN NULL;
    END;
    ASSERT NOT memkv.exists('blk') AND memkv.get('spn') = '11', 'a failed block''s writes are gone';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT pg_temp.other($q$SELECT memkv.get('sp')$q$) = 'before';
    ASSERT pg_temp.other($q$SELECT memkv.get('spn')$q$) = '11';
    ASSERT pg_temp.other($q$SELECT memkv.get('sp2')$q$) IS NULL;
    ASSERT pg_temp.other($q$SELECT memkv.get('blk')$q$) IS NULL;
END $$;

-- 4. Writes apply to the value as it is at commit: increments add up with
-- other sessions' instead of overwriting them, and fields set elsewhere in
-- the meantime stay.
SELECT memkv.flush() \gset
BEGIN;
DO $$
BEGIN
    ASSERT memkv.incr('ctr') = 1, 'what this transaction sees';
    PERFORM memkv.hset('hh', 'mine', '1');
    PERFORM pg_temp.other($q$SELECT memkv.incr('ctr', 100)::text$q$);
    PERFORM pg_temp.other($q$SELECT memkv.hset('hh', 'theirs', '2')::text$q$);
    ASSERT memkv.get('ctr') = '101', 'its view is the store''s value with its own writes on top';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT memkv.get('ctr') = '101', 'the increments added up';
    ASSERT memkv.hget('hh', 'mine') = '1' AND memkv.hget('hh', 'theirs') = '2', 'both fields are there';
END $$;

-- 5. nx and xx are decided against what the transaction sees, and checked
-- again at commit.
BEGIN;
DO $$
BEGIN
    ASSERT memkv.set('lock', 'me', nx => true), 'nx on a missing key';
    ASSERT NOT memkv.set('lock', 'me again', nx => true), 'nx on a key this transaction set';
    ASSERT NOT memkv.set('ghost', 'x', xx => true), 'xx on a missing key';
    PERFORM pg_temp.other($q$SELECT memkv.set('lock', 'someone else')::text$q$);
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT memkv.get('lock') = 'someone else', 'someone set it first, so the nx set did nothing at commit';
    ASSERT NOT memkv.exists('ghost');
END $$;

-- 6. A write that can't apply at commit is skipped with a WARNING, and a set
-- that can't apply deletes its key, so no stale value is left.
SELECT memkv.flush() \gset
SELECT memkv.set('t', '1') \gset
BEGIN;
SELECT memkv.incr('t') \gset
SELECT pg_temp.other($q$SELECT memkv.del('t')::text || memkv.hset('t', 'f', 'v')::text$q$) \gset
COMMIT;
DO $$
BEGIN
    ASSERT memkv.hget('t', 'f') = 'v', 'the incr met a hash at commit and was skipped';
END $$;

-- 7. rate_limit is never deferred: a rolled-back transaction still used up
-- its calls, as it should.
BEGIN;
DO $$
BEGIN
    ASSERT memkv.rate_limit('rl', 1, interval '1 hour');
    ASSERT NOT memkv.rate_limit('rl', 1, interval '1 hour');
END $$;
ROLLBACK;
DO $$
BEGIN
    ASSERT NOT memkv.rate_limit('rl', 1, interval '1 hour'), 'the limiter is still used up';
END $$;

-- 8. fetch stores what it computed when the transaction commits.
BEGIN;
DO $$
BEGIN
    ASSERT memkv.fetch('f', 'SELECT 41 + 1') = '42', 'computed';
    ASSERT memkv.get('f') = '42', 'and seen in this transaction';
    ASSERT pg_temp.other($q$SELECT memkv.get('f')$q$) IS NULL, 'but nowhere else yet';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT pg_temp.other($q$SELECT memkv.get('f')$q$) = '42', 'stored at commit';
    ASSERT memkv.fetch('f', 'SELECT 1/0') = '42', 'a hit does not run the query';
END $$;
BEGIN;
SELECT memkv.fetch('f2', 'SELECT 7') \gset
ROLLBACK;
DO $$
BEGIN
    ASSERT NOT memkv.exists('f2'), 'a rolled back fetch stores nothing';
END $$;

-- 8b. Sorted sets: deferred like everything else, read with the transaction's
-- writes applied, and a zadd's return value and zincrby's score worked out
-- from the member as this transaction sees it.
SELECT memkv.flush() \gset
SELECT memkv.zadd('lb', 'ann', 10), memkv.zadd('lb', 'bob', 20), memkv.zadd('lb', 'cat', 30) \gset
BEGIN;
DO $$
BEGIN
    ASSERT memkv.zadd('lb', 'dan', 25), 'a new member';
    ASSERT NOT memkv.zadd('lb', 'ann', 40), 'an existing one';
    ASSERT memkv.zincrby('lb', 'bob', 100) = 120, 'zincrby on the store''s score';
    ASSERT memkv.zincrby('lb', 'dan', 1) = 26, 'zincrby on a pending member';
    ASSERT memkv.zrem('lb', 'cat');
    ASSERT NOT memkv.zadd('lb', 'bob', 1, gt => true), 'gt refuses a lower score';
    ASSERT memkv.zscore('lb', 'bob') = 120 AND memkv.zscore('lb', 'cat') IS NULL;
    ASSERT (SELECT array_agg(member ORDER BY rank) FROM memkv.zrange('lb', 0, -1)) = ARRAY['dan', 'ann', 'bob'],
           'this transaction sees its own order';
    ASSERT memkv.zrevrank('lb', 'bob') = 0 AND memkv.zcard('lb') = 3 AND memkv.zcount('lb', 20, 50) = 2;
    ASSERT pg_temp.other($q$SELECT string_agg(member, ',' ORDER BY rank) FROM memkv.zrange('lb', 0, -1)$q$) = 'ann,bob,cat',
           'others see the store as it was';
    -- meanwhile someone else adds a member
    PERFORM pg_temp.other($q$SELECT memkv.zadd('lb', 'eve', 5)::text$q$);
    ASSERT memkv.zrank('lb', 'eve') = 0, 'and this transaction sees that too';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT string_agg(member || '=' || score, ',' ORDER BY rank) FROM memkv.zrange('lb', 0, -1)) =
           'eve=5,dan=26,ann=40,bob=120', 'committed on top of the other session''s write';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;
BEGIN;
SELECT memkv.zremrange_by_score('lb', 0, 30) \gset
SELECT memkv.zadd('lb', 'zed', 1) \gset
ROLLBACK;
DO $$
BEGIN
    ASSERT memkv.zcard('lb') = 4 AND memkv.zscore('lb', 'zed') IS NULL, 'a rolled back zremrange and zadd did nothing';
END $$;

-- 9. A full store fails the transaction before it commits, so none of its
-- writes happen and the error is an error, not a warning. (Lowering the cap
-- doesn't shrink the memory the store already has, so the transaction writes
-- more than that.)
RESET memkv.transactional;
ALTER SYSTEM SET memkv.max_memory = '1MB';
ALTER SYSTEM SET memkv.eviction_policy = 'noeviction';
SELECT pg_reload_conf() \gset
SELECT memkv_t_wait_settings('1MB noeviction') \gset
\c
SELECT memkv.flush() \gset
SELECT (memory_bytes / 100000 + 30)::int AS nbig FROM memkv.stats() \gset
SET memkv.transactional = on;
\set ON_ERROR_STOP 0
\set VERBOSITY terse
BEGIN;
SELECT memkv.set('first', 'x') \gset
SELECT count(memkv.set('big' || g, repeat('x', 100000))) FROM generate_series(1, :nbig) g \gset
COMMIT;
\set ON_ERROR_STOP 1
RESET memkv.transactional;
DO $$
BEGIN
    ASSERT NOT memkv.exists('first'), 'the transaction that filled the store applied nothing';
    ASSERT (SELECT keys FROM memkv.stats()) = 0;
END $$;
ALTER SYSTEM RESET memkv.max_memory;
ALTER SYSTEM RESET memkv.eviction_policy;
SELECT pg_reload_conf() \gset
SELECT memkv_t_wait_settings('64MB allkeys-lru') \gset
\c

-- 10. PREPARE TRANSACTION with writes pending is refused.
SET memkv.transactional = on;
\set ON_ERROR_STOP 0
BEGIN;
SELECT memkv.set('prep', 'x') \gset
PREPARE TRANSACTION 'memkv_t';
\set ON_ERROR_STOP 1
RESET memkv.transactional;
DO $$
BEGIN
    ASSERT NOT memkv.exists('prep'), 'nothing of the refused transaction happened';
    ASSERT (SELECT count(*) FROM pg_prepared_xacts WHERE gid = 'memkv_t') = 0;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0, 'and the store is sound';
END $$;

SELECT memkv.flush() \gset
DROP FUNCTION memkv_t_wait_settings(text);

\else
\echo 'skipped: needs the dblink extension'
\endif

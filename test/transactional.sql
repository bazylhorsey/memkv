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

-- 8c. Sets and lists: sadd, srem, lpush and rpush wait for the commit too,
-- and their results are worked out from what the transaction sees. A pop is
-- refused: it has to take its element when it runs.
SELECT memkv.flush() \gset
SELECT memkv.sadd('tags', 'a'), memkv.sadd('tags', 'b'), memkv.rpush('q', 'j1'), memkv.rpush('q', 'j2') \gset
BEGIN;
DO $$
BEGIN
    ASSERT memkv.sadd('tags', 'c') AND NOT memkv.sadd('tags', 'a'), 'sadd against what the transaction sees';
    ASSERT memkv.srem('tags', 'b') AND NOT memkv.srem('tags', 'b');
    ASSERT memkv.sismember('tags', 'c') AND NOT memkv.sismember('tags', 'b') AND memkv.scard('tags') = 2;
    ASSERT (SELECT array_agg(member) FROM memkv.smembers('tags')) = ARRAY['a', 'c'];
    ASSERT memkv.rpush('q', 'j3') = 3 AND memkv.lpush('q', 'j0') = 4, 'lengths as the transaction sees them';
    ASSERT (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('q', 0, -1)) = ARRAY['j0', 'j1', 'j2', 'j3'];
    ASSERT (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('q', 1, -2)) = ARRAY['j1', 'j2'];
    ASSERT pg_temp.other($q$SELECT memkv.llen('q')::text$q$) = '2' AND
           pg_temp.other($q$SELECT memkv.scard('tags')::text$q$) = '2' AND
           pg_temp.other($q$SELECT memkv.sismember('tags', 'b')::text$q$) = 'true', 'others see the store as it was';
    -- meanwhile someone else takes a job and adds one
    ASSERT pg_temp.other($q$SELECT memkv.lpop('q')$q$) = 'j1';
    PERFORM pg_temp.other($q$SELECT memkv.rpush('q', 'k')::text$q$);
    ASSERT (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('q', 0, -1)) = ARRAY['j0', 'j2', 'k', 'j3'],
           'and this transaction sees that too';
    ASSERT memkv.llen('q') = 4 AND (SELECT array_agg(pos ORDER BY pos) FROM memkv.lrange('q', -3, 2)) = ARRAY[1, 2]::bigint[];
    BEGIN
        PERFORM memkv.lpop('q');
        ASSERT false, 'a pop must be refused';
    EXCEPTION WHEN feature_not_supported THEN NULL;
    END;
    BEGIN PERFORM memkv.rpush('tags', 'x'); ASSERT false, 'a push to a set'; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.sadd('q', 'x'); ASSERT false, 'sadd to a list'; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.zadd('tags', 'x', 1); ASSERT false, 'zadd to a set'; EXCEPTION WHEN wrong_object_type THEN NULL; END;
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT array_agg(member) FROM memkv.smembers('tags')) = ARRAY['a', 'c'];
    ASSERT (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('q', 0, -1)) = ARRAY['j0', 'j2', 'k', 'j3'],
           'committed on top of the other session''s pop and push';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;
-- a key's kind can change in a transaction: each write is checked against
-- the one before it
BEGIN;
DO $$
BEGIN
    ASSERT memkv.del('tags') AND memkv.rpush('tags', 'now a list') = 1, 'a deleted set can become a list';
    ASSERT memkv.set('q', 'now a string') AND memkv.get('q') = 'now a string';
    BEGIN PERFORM memkv.rpush('q', 'x'); ASSERT false, 'not a list any more'; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    ASSERT memkv.del('q') AND memkv.sadd('q', 'm') AND memkv.scard('q') = 1;
    ASSERT memkv.llen('tags') = 1 AND NOT EXISTS (SELECT 1 FROM memkv.lrange('tags', 1, -1));
END $$;
ROLLBACK;
DO $$
BEGIN
    ASSERT memkv.scard('tags') = 2 AND memkv.llen('q') = 4, 'a rolled back transaction left both alone';
END $$;
BEGIN;
SELECT memkv.del('tags'), memkv.rpush('tags', 'now a list'), memkv.del('q'), memkv.sadd('q', 'm') \gset
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT array_agg(element) FROM memkv.lrange('tags', 0, -1)) = ARRAY['now a list'];
    ASSERT (SELECT array_agg(member) FROM memkv.smembers('q')) = ARRAY['m'];
END $$;
-- a savepoint's pushes go with it
BEGIN;
SELECT memkv.rpush('q2', 'a') \gset
SAVEPOINT s;
SELECT memkv.rpush('q2', 'b'), memkv.sadd('s2', 'x') \gset
ROLLBACK TO SAVEPOINT s;
SELECT memkv.lpush('q2', 'c') \gset
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('q2', 0, -1)) = ARRAY['c', 'a'];
    ASSERT NOT memkv.exists('s2');
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- 8d. A set whose last member the transaction removes is gone, as it would
-- be without memkv.transactional: it doesn't exist, it can become something
-- else, and if it is made again it has no expiry.
SELECT memkv.flush() \gset
SELECT memkv.sadd('s', 'only'), memkv.expire('s', interval '1 hour'), memkv.zadd('z', 'a', 1), memkv.zadd('z', 'b', 2) \gset
BEGIN;
DO $$
BEGIN
    ASSERT memkv.srem('s', 'only') AND NOT memkv.exists('s') AND memkv.ttl('s') IS NULL, 'emptied is gone';
    ASSERT memkv.sadd('s', 'again') AND memkv.ttl('s') = 'infinity', 'made again, with no expiry';
    ASSERT memkv.srem('s', 'again') AND memkv.set('s', 'v', nx => true), 'nx sees it gone';
    ASSERT memkv.zremrange_by_score('z', 0, 10) = 2 AND memkv.rpush('z', 'e') = 1, 'a list where the sorted set was';
    ASSERT memkv.del('z') AND memkv.zadd('z', 'c', 3) AND NOT memkv.del('nothing');
    ASSERT memkv.zrem('z', 'c') AND NOT memkv.del('z'), 'del of an emptied set finds nothing';
END $$;
COMMIT;
-- a set that isn't emptied keeps its expiry, however few members are left
SELECT memkv.sadd('k', 'x'), memkv.sadd('k', 'y'), memkv.expire('k', interval '1 hour') \gset
BEGIN;
DO $$
BEGIN
    ASSERT memkv.srem('k', 'x') AND NOT memkv.srem('k', 'z') AND NOT memkv.sadd('k', 'y');
    ASSERT memkv.ttl('k') < interval '1 hour' AND memkv.scard('k') = 1, 'y is left, and the expiry';
    ASSERT memkv.srem('k', 'y') AND memkv.sadd('k', 'y') AND memkv.ttl('k') = 'infinity', 'emptied, then made again';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT memkv.get('s') = 'v' AND NOT memkv.exists('z');
    ASSERT memkv.ttl('k') = 'infinity' AND memkv.scard('k') = 1;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- 8e. A key's view is kept between writes, but what other sessions do to the
-- store in between still shows, as the store's value under the transaction's
-- writes.
SELECT memkv.flush() \gset
SELECT memkv.set('n', '10'), memkv.hset('h', 'a', '1'), memkv.rpush('q', 'x'), memkv.sadd('s', 'm1') \gset
BEGIN;
DO $$
BEGIN
    ASSERT memkv.incr('n') = 11 AND memkv.hincr('h', 'a') = 2 AND memkv.rpush('q', 'mine') = 2 AND memkv.sadd('s', 'm2');
    PERFORM pg_temp.other($q$SELECT memkv.incr('n', 100)::text$q$);
    PERFORM pg_temp.other($q$SELECT memkv.hset('h', 'b', 'other')::text$q$);
    PERFORM pg_temp.other($q$SELECT memkv.lpop('q')$q$);           -- the list goes
    PERFORM pg_temp.other($q$SELECT memkv.sadd('s', 'm3')::text$q$);
    ASSERT memkv.incr('n') = 112, 'the other session''s increments show';
    ASSERT memkv.hget('h', 'b') = 'other' AND memkv.hincr('h', 'a') = 3;
    ASSERT memkv.llen('q') = 1 AND memkv.rpush('q', 'mine2') = 2, 'the list went and came back';
    ASSERT memkv.sismember('s', 'm3') AND memkv.scard('s') = 3;
    PERFORM pg_temp.other($q$SELECT memkv.rpush('q', 'back')::text$q$);
    ASSERT (SELECT string_agg(element, ',' ORDER BY pos) FROM memkv.lrange('q', 0, -1)) = 'back,mine,mine2';
    PERFORM pg_temp.other($q$SELECT memkv.set('n', 'text')::text$q$);
    BEGIN
        PERFORM memkv.incr('n');
        ASSERT false, 'n is no longer an integer';
    EXCEPTION WHEN invalid_text_representation THEN NULL;
    END;
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT memkv.get('n') = 'text', 'the increments couldn''t apply at commit';
    ASSERT memkv.hget('h', 'a') = '3' AND memkv.hget('h', 'b') = 'other';
    ASSERT (SELECT string_agg(element, ',' ORDER BY pos) FROM memkv.lrange('q', 0, -1)) = 'back,mine,mine2';
    ASSERT (SELECT string_agg(member, ',') FROM memkv.smembers('s')) = 'm1,m2,m3';
END $$;

-- 8f. Each write costs the same however many came before it in the
-- transaction, so a statement that writes the same keys for every row isn't
-- quadratic. (Quadratic, 40000 rows would take minutes.)
SELECT memkv.flush() \gset
BEGIN;
DO $$
DECLARE
    t0 timestamptz := clock_timestamp();
BEGIN
    PERFORM memkv.incr('rows'), memkv.expire('rows', interval '1 hour'),
            memkv.hincr('by_mod', (g % 7)::text), memkv.sadd('seen', g::text),
            memkv.srem('seen', (g - 1)::text), memkv.zincrby('top', (g % 100)::text, 1),
            memkv.rpush('log', g::text)
    FROM generate_series(1, 40000) g;
    ASSERT memkv.get('rows') = '40000' AND memkv.scard('seen') = 1 AND memkv.llen('log') = 40000;
    ASSERT clock_timestamp() - t0 < interval '60 seconds', format('took %s', clock_timestamp() - t0);
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT memkv.get('rows') = '40000' AND memkv.hget('by_mod', '3') = '5714' AND memkv.zscore('top', '7') = 400;
    ASSERT (SELECT array_agg(member) FROM memkv.smembers('seen')) = ARRAY['40000'];
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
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

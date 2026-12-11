-- memkv as the planner sees it: its reads don't keep a query from running in
-- parallel, and its set-returning functions say how many rows they return.
-- Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/planner.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

-- The plan of a query, as text, and the rows its top node expects.
CREATE FUNCTION pg_temp.plan(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE
    line text;
    result text := '';
BEGIN
    FOR line IN EXECUTE 'EXPLAIN (COSTS OFF) ' || q LOOP
        result := result || line || E'\n';
    END LOOP;
    RETURN result;
END $$;

CREATE FUNCTION pg_temp.rows(q text) RETURNS numeric LANGUAGE plpgsql AS $$
DECLARE
    j json;
BEGIN
    EXECUTE 'EXPLAIN (FORMAT JSON) ' || q INTO j;
    RETURN (j -> 0 -> 'Plan' ->> 'Plan Rows')::numeric;
END $$;

-- ---------------------------------------------------------------------
-- Row estimates
-- ---------------------------------------------------------------------
DO $$
BEGIN
    PERFORM memkv.zadd_many('board', array_agg('p' || g), array_agg(g::float8)) FROM generate_series(1, 5000) g;
    PERFORM memkv.sadd('online', array_agg('u' || g)) FROM generate_series(1, 321) g;
    PERFORM memkv.rpush('queue', array_agg('j' || g)) FROM generate_series(1, 77) g;
    PERFORM memkv.hset('user:1', array_agg('f' || g), array_agg('v' || g)) FROM generate_series(1, 12) g;
    PERFORM memkv.set('str', 'v');

    -- a range of ranks or positions is that many rows, cut to what the key holds
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('board', 0, 9)$q$) = 10, 'zrange 0..9';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('board', 0, 9, rev => true)$q$) = 10;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrevrange('board', 10, 109)$q$) = 100;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('board', 0, -1)$q$) = 5000, 'the whole set';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('board', -20, -1)$q$) = 20, 'from the end';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('board', 4990, 6000)$q$) = 10, 'past the end';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.lrange('queue', 0, -1)$q$) = 77;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.lrange('queue', 70, 200)$q$) = 7;
    -- by score: what is in the range now, then off and lim
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange_by_score('board', 100, 199)$q$) = 100, 'by score';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange_by_score('board', '-infinity', 'infinity')$q$) = 5000;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange_by_score('board', 100, 199, lim => 25)$q$) = 25;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange_by_score('board', 100, 199, off => 90)$q$) = 10;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrangebyscore('board', 100, 199, lim => 500)$q$) = 100;
    -- whole collections: their size when the query is planned
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.smembers('online')$q$) = 321, 'smembers';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.hgetall('user:1')$q$) = 12 AND
           pg_temp.rows($q$SELECT * FROM memkv.hkeys('user:1')$q$) = 12 AND
           pg_temp.rows($q$SELECT * FROM memkv.hvals('user:1')$q$) = 12, 'hashes';
    PERFORM memkv.sadd('online', 'late');
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.smembers('online')$q$) = 322, 'the size now, each time';
    -- an array of keys
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.mget_rows(ARRAY['a', 'b', 'c'])$q$) = 3, 'mget_rows';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.mget_rows('{}')$q$) = 1, 'no keys: the planner never says 0';
    -- a count, cut to what the key holds
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.srandmember('online', 5)$q$) = 5 AND
           pg_temp.rows($q$SELECT * FROM memkv.srandmember('online', 5000)$q$) = 322 AND
           pg_temp.rows($q$SELECT * FROM memkv.zrandmember('board', 30)$q$) = 30 AND
           pg_temp.rows($q$SELECT * FROM memkv.zpopmin('board', 3)$q$) = 3 AND
           pg_temp.rows($q$SELECT * FROM memkv.lpop('queue', 100)$q$) = 77 AND
           pg_temp.rows($q$SELECT * FROM memkv.spop('online', 2)$q$) = 2, 'counts';
    -- a missing key, or one of another kind, is planned as returning nothing
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('missing', 0, 9)$q$) = 1 AND
           pg_temp.rows($q$SELECT * FROM memkv.smembers('missing')$q$) = 1 AND
           pg_temp.rows($q$SELECT * FROM memkv.smembers('board')$q$) = 1 AND
           pg_temp.rows($q$SELECT * FROM memkv.hgetall('str')$q$) = 1, 'missing or another kind';
    -- when the key isn't known, the arguments still say something
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange('bo' || (random() < 2)::int::text, 0, 9)$q$) = 10,
           'a key the planner cannot work out, a range it can';
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange_by_score(chr(98), 0, 1, lim => 7)$q$) IN (1, 7);
    -- and when nothing is known, the default stands
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.smembers(random()::text)$q$) = 1000;
    ASSERT pg_temp.rows($q$SELECT * FROM memkv.zrange(random()::text, 0, -1)$q$) = 1000;

    -- estimating is not a use of the key, nor a hit or a miss, and never an error
    PERFORM pg_sleep(0.05);
    PERFORM pg_temp.rows($q$SELECT * FROM memkv.smembers('online')$q$);
    ASSERT memkv.idle_time('online') >= interval '50 ms', 'planning is not a use';
END $$;

-- a prepared statement: its parameters count as constants while it gets a plan
-- of its own, and a generic plan, which knows neither, keeps the default
PREPARE top(text, bigint) AS SELECT member FROM memkv.zrange($1, 0, $2);
DO $$
BEGIN
    SET LOCAL plan_cache_mode = force_custom_plan;
    ASSERT pg_temp.rows($q$EXECUTE top('board', 4)$q$) = 5, 'a custom plan';
    SET LOCAL plan_cache_mode = force_generic_plan;
    ASSERT pg_temp.rows($q$EXECUTE top('board', 4)$q$) = 1000, 'a generic plan';
END $$;
DEALLOCATE top;

-- The estimate decides the join: ten rows from a leaderboard against a large
-- table is ten index probes, not a scan of the table.
CREATE TABLE memkv_t_players AS SELECT g AS id, 'player ' || g AS name, md5(g::text) AS v
                                 FROM generate_series(1, 200000) g;
ALTER TABLE memkv_t_players ADD PRIMARY KEY (id);
ANALYZE memkv_t_players;
DO $$
DECLARE
    p text;
BEGIN
    p := pg_temp.plan($q$SELECT pl.name, z.score FROM memkv.zrange('board', 0, 9, rev => true) z
                         JOIN memkv_t_players pl ON pl.id = substr(z.member, 2)::int$q$);
    ASSERT p LIKE '%Nested Loop%' AND p LIKE '%Index Scan%' AND p NOT LIKE '%Seq Scan%', 'top ten: ' || p;
END $$;

-- ---------------------------------------------------------------------
-- Parallel plans
-- ---------------------------------------------------------------------
SET max_parallel_workers_per_gather = 2;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SELECT memkv.set('label', 'committed') \gset
DO $$
DECLARE
    q1 text := $q$SELECT count(*), memkv.get('label') FROM memkv_t_players WHERE v LIKE 'a%'$q$;
    q2 text := $q$SELECT count(*) FROM memkv_t_players pl WHERE v LIKE 'a%' AND memkv.exists('label')
                  AND pl.id IN (SELECT substr(member, 2)::int FROM memkv.zrange('board', 0, -1))$q$;
    q3 text := $q$SELECT count(*), (SELECT count(*) FROM memkv.smembers('online')),
                         (SELECT total_keys > 0 FROM memkv.info()), memkv.type('board'), memkv.hget('user:1', 'f1')
                  FROM memkv_t_players WHERE v LIKE 'b%'$q$;
    serial1 record;
    serial3 record;
    serial2 bigint;
    r1 record;
    r3 record;
    r2 bigint;
BEGIN
    -- a memkv read in the query, and the scan of the table is still parallel
    ASSERT pg_temp.plan(q1) LIKE '%Gather%' AND pg_temp.plan(q1) LIKE '%Parallel Seq Scan%', pg_temp.plan(q1);
    ASSERT pg_temp.plan(q3) LIKE '%Gather%', pg_temp.plan(q3);
    -- a write still makes it serial: writes are not marked safe
    ASSERT pg_temp.plan($q$SELECT count(*), memkv.incr('n') FROM memkv_t_players WHERE v LIKE 'a%'$q$)
           NOT LIKE '%Gather%', 'a write in the query';

    SET LOCAL max_parallel_workers_per_gather = 0;
    EXECUTE q1 INTO serial1;
    EXECUTE q2 INTO serial2;
    EXECUTE q3 INTO serial3;
    SET LOCAL max_parallel_workers_per_gather = 2;
    EXECUTE q1 INTO r1;
    EXECUTE q2 INTO r2;
    EXECUTE q3 INTO r3;
    ASSERT r1 = serial1 AND r2 = serial2 AND r3 = serial3 AND r1.get = 'committed', 'parallel and serial agree';
END $$;

-- with a write pending in the transaction, the read in a parallel query sees it
BEGIN;
SET LOCAL memkv.transactional = on;
SELECT memkv.set('label', 'pending') \gset
DO $$
DECLARE
    r record;
BEGIN
    SELECT count(*) AS n, memkv.get('label') AS label INTO r FROM memkv_t_players WHERE v LIKE 'a%';
    ASSERT r.label = 'pending' AND r.n > 0, 'the leader reads its own pending write';
END $$;
ROLLBACK;

-- a session whose first use of memkv is inside a parallel query
\c
SET max_parallel_workers_per_gather = 2;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SELECT count(*) AS n, memkv.get('label') AS label FROM memkv_t_players WHERE v LIKE 'a%' \gset
DO $$ BEGIN ASSERT memkv.get('label') = 'committed'; END $$;
SELECT :'label' = 'committed' AND :n > 0 AS first_use_in_a_parallel_query \gset
\if :first_use_in_a_parallel_query
\else
    SELECT 1 / 0 AS the_first_use_in_a_parallel_query_went_wrong;
\endif

DROP TABLE memkv_t_players;
SELECT memkv.flush() \gset
SELECT keys = 0 AS empty_again FROM memkv.stats();

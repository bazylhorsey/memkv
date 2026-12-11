-- Updating from 0.2.0. In a database of its own, install 0.2.0 as it was
-- released, use it with the library that is installed now (people replace the
-- files before they run ALTER EXTENSION), update, and compare every function
-- with those of a new install in another database. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/upgrade.sql
SELECT current_database() AS home \gset
DROP DATABASE IF EXISTS memkv_t_old;
DROP DATABASE IF EXISTS memkv_t_new;
CREATE DATABASE memkv_t_old;
CREATE DATABASE memkv_t_new;

-- Everything about the extension's functions that an update could get wrong.
\set catalog 'SELECT md5(string_agg(format(''%s(%s) -> %s strict %s parallel %s volatile %s set %s support %s acl %s is %s'', proname, pg_get_function_arguments(oid), pg_get_function_result(oid), proisstrict, proparallel, provolatile, proretset, prosupport, proacl, prosrc), chr(10) ORDER BY proname, pg_get_function_identity_arguments(oid))) AS functions, count(*) AS n FROM pg_proc WHERE pronamespace = ''memkv''::regnamespace'

\c memkv_t_old
CREATE EXTENSION memkv VERSION '0.2.0';
SELECT extversion = '0.2.0' AS is_old FROM pg_extension WHERE extname = 'memkv' \gset
DO $$
DECLARE
    r record;
BEGIN
    -- 0.2.0's functions, as 0.2.0 declared them, on today's library
    ASSERT memkv.set('s', 'v', interval '1 hour') AND memkv.get('s') = 'v' AND memkv.incr('n', 5) = 5;
    ASSERT memkv.mget(ARRAY['s', 'nope', 'n']) = ARRAY['v', NULL, '5'];
    ASSERT memkv.hset('h', 'f', 'v') AND memkv.hincr('h', 'c', 2) = 2 AND memkv.hlen('h') = 2;
    ASSERT memkv.zadd_many('z', ARRAY['a', 'b', 'c'], ARRAY[1, 2, 3]) = 3, 'zadd_many, declared without flags';
    ASSERT memkv.zadd('z', 'a', 5, gt => true) = false AND memkv.zrank('z', 'a') = 2;
    ASSERT (SELECT array_agg(member ORDER BY rank) FROM memkv.zrange('z', 0, -1, rev => true)) = ARRAY['a', 'c', 'b'];
    ASSERT (SELECT count(*) FROM memkv.zrange_by_score('z', 2, 5, lim => 2)) = 2;
    ASSERT memkv.sadd('st', 'm') AND memkv.sismember('st', 'm') AND (SELECT count(*) FROM memkv.smembers('st')) = 1;
    ASSERT memkv.rpush('l', 'a') = 1 AND memkv.lpush('l', 'b') = 2 AND memkv.lpop('l') = 'b' AND memkv.llen('l') = 1;
    ASSERT memkv.rate_limit('rl', 2, interval '1 hour') AND memkv.fetch('f', 'SELECT 42') = '42';
    SELECT * INTO r FROM memkv.stats();
    ASSERT r.keys = 8 AND r.keys_with_ttl = 2, format('stats: %s keys, %s with a TTL', r.keys, r.keys_with_ttl);
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
    -- what 0.3.0 adds isn't there yet
    ASSERT to_regprocedure('memkv.getdel(text)') IS NULL AND to_regprocedure('memkv.info()') IS NULL;
    ASSERT (SELECT proparallel FROM pg_proc WHERE oid = 'memkv.get(text)'::regprocedure) = 'u';
END $$;

ALTER EXTENSION memkv UPDATE;
SELECT extversion AS updated_to FROM pg_extension WHERE extname = 'memkv' \gset
DO $$
BEGIN
    -- the keys written before the update are the same keys after it
    ASSERT memkv.get('s') = 'v' AND memkv.dbsize() = 8 AND memkv.type('z') = 'zset', 'the store is untouched';
    ASSERT memkv.getdel('s') = 'v' AND memkv.hmget('h', ARRAY['f', 'c']) = ARRAY['v', '2'];
    ASSERT memkv.zadd_many('z', ARRAY['a', 'd'], ARRAY[0, 9], nx => true) = 1 AND memkv.zscore('z', 'a') = 5,
           'zadd_many with flags';
    ASSERT (SELECT array_agg(member) FROM memkv.zpopmax('z')) = ARRAY['d'];
    ASSERT (SELECT proparallel FROM pg_proc WHERE oid = 'memkv.get(text)'::regprocedure) = 'r';
    ASSERT (SELECT total_keys FROM memkv.info()) >= 7;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
    PERFORM memkv.flush();
END $$;
:catalog \gset old_

\c memkv_t_new
CREATE EXTENSION memkv;
SELECT extversion AS installed FROM pg_extension WHERE extname = 'memkv' \gset
:catalog \gset new_

\c :home
SELECT set_config('memkv_t.was_old', :'is_old', false),
       set_config('memkv_t.same_version', (:'updated_to' = :'installed')::text, false),
       set_config('memkv_t.same_functions',
                  (:'old_functions' = :'new_functions' AND :old_n = :new_n)::text, false) \gset
DO $$
BEGIN
    ASSERT current_setting('memkv_t.was_old')::boolean, 'CREATE EXTENSION ... VERSION 0.2.0 did not install 0.2.0';
    ASSERT current_setting('memkv_t.same_version')::boolean, 'the update did not reach the version a new install has';
    ASSERT current_setting('memkv_t.same_functions')::boolean,
           'an updated database and a new one differ in their functions';
END $$;
DROP DATABASE memkv_t_old;
DROP DATABASE memkv_t_new;

-- A dropped database's keys don't stay in the store: sweep() deletes them, and
-- so does the background worker within a few seconds, by itself. Keys in the
-- server's scope belong to no database and stay. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/dropdb.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT current_database() AS home \gset
DROP DATABASE IF EXISTS memkv_t_gone1 WITH (FORCE);
DROP DATABASE IF EXISTS memkv_t_gone2 WITH (FORCE);
SELECT memkv.flush() \gset
SELECT memkv.sweep() \gset
SELECT memkv.set('stays', 'home') \gset
SELECT total_keys AS keys0, used_bytes AS used0 FROM memkv.info() \gset

-- 1. sweep()
CREATE DATABASE memkv_t_gone1;
\c memkv_t_gone1
CREATE EXTENSION memkv;
SELECT memkv.mset(array_agg('k' || g), array_agg(repeat('x', 100))) FROM generate_series(1, 5000) g \gset
SELECT memkv.hset('h', 'f', 'v'), memkv.zadd('z', 'm', 1), memkv.rpush('l', 'e'), memkv.sadd('s', 'm') \gset
-- and one key in the server's scope, written from this database
SET memkv.scope = server;
SELECT memkv.set('shared', 'by every database') \gset
RESET memkv.scope;
\c :home
SELECT total_keys - :keys0 AS written, used_bytes - :used0 AS grew FROM memkv.info() \gset
DROP DATABASE memkv_t_gone1 WITH (FORCE);
SELECT memkv.sweep() AS swept \gset
SELECT set_config('memkv_t.written', :'written', false), set_config('memkv_t.swept', :'swept', false),
       set_config('memkv_t.keys0', :'keys0', false), set_config('memkv_t.grew', :'grew', false) \gset
DO $$
BEGIN
    ASSERT current_setting('memkv_t.written')::bigint = 5005, 'the other database wrote 5004 keys, and one shared';
    ASSERT current_setting('memkv_t.grew')::bigint > 500000, 'and they took memory';
    ASSERT current_setting('memkv_t.swept')::bigint = 5004,
           format('sweep() deleted %s keys of the dropped database', current_setting('memkv_t.swept'));
    ASSERT (SELECT total_keys FROM memkv.info()) = current_setting('memkv_t.keys0')::bigint + 1,
           'only this database''s key and the shared one are left';
    ASSERT memkv.get('stays') = 'home', 'this database''s keys are untouched';
    ASSERT memkv.sweep() = 0, 'and a second sweep finds nothing';
    SET LOCAL memkv.scope = server;
    ASSERT memkv.get('shared') = 'by every database', 'a key in the server''s scope outlives the database that wrote it';
    ASSERT memkv.del('shared');
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- 2. the worker, with nobody asking
CREATE DATABASE memkv_t_gone2;
\c memkv_t_gone2
CREATE EXTENSION memkv;
SELECT memkv.mset(array_agg('k' || g), array_agg(repeat('x', 100))) FROM generate_series(1, 5000) g \gset
\c :home
DROP DATABASE memkv_t_gone2 WITH (FORCE);
SELECT set_config('memkv_t.keys0', :'keys0', false) \gset
DO $$
DECLARE
    n bigint;
BEGIN
    IF (SELECT worker_pid FROM memkv.info()) IS NULL THEN
        RAISE NOTICE 'the background worker is not running: skipped';
        PERFORM memkv.sweep();
        RETURN;
    END IF;
    ASSERT (SELECT total_keys FROM memkv.info()) = current_setting('memkv_t.keys0')::bigint + 5000;
    -- it looks every ten seconds
    FOR i IN 1..300 LOOP
        SELECT total_keys INTO n FROM memkv.info();
        EXIT WHEN n = current_setting('memkv_t.keys0')::bigint;
        PERFORM pg_sleep(0.1);
    END LOOP;
    ASSERT n = current_setting('memkv_t.keys0')::bigint,
           format('30 seconds after the drop, %s keys of the dropped database are still there',
                  n - current_setting('memkv_t.keys0')::bigint);
    ASSERT memkv.get('stays') = 'home';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

SELECT memkv.flush() \gset

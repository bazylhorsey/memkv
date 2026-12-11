-- fetch(): get, or compute and keep; one session computes a missing key at a
-- time. A second session, through dblink, races this one. Every check is an
-- ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/fetch.sql
-- It needs dblink (contrib), and skips itself without it.
SELECT count(*) > 0 AS have_dblink FROM pg_available_extensions WHERE name = 'dblink' \gset
\if :have_dblink

CREATE EXTENSION IF NOT EXISTS memkv;
CREATE EXTENSION IF NOT EXISTS dblink;
SELECT memkv.flush() \gset
SELECT dblink_connect('memkv_f', format('host=%s port=%s dbname=%s',
                      split_part(current_setting('unix_socket_directories'), ',', 1),
                      current_setting('port'), current_database())) \gset

DO $$
DECLARE
    v text;
BEGIN
    -- a miss computes, stores with the TTL, and returns
    ASSERT memkv.fetch('a', 'SELECT 6 * 7', interval '1 hour') = '42';
    ASSERT memkv.get('a') = '42' AND memkv.ttl('a') <= interval '1 hour', 'stored with its TTL';
    -- a hit doesn't run the query
    ASSERT memkv.fetch('a', 'SELECT 1/0') = '42', 'a hit';
    -- parameters are text, $1, $2, ...
    ASSERT memkv.fetch('p', 'SELECT $1::int + $2::int', args => ARRAY['40', '2']) = '42', 'args';
    -- nothing found stores nothing
    ASSERT memkv.fetch('none', 'SELECT 1 WHERE false') IS NULL AND NOT memkv.exists('none'), 'no row';
    ASSERT memkv.fetch('nul', 'SELECT NULL::text') IS NULL AND NOT memkv.exists('nul'), 'a NULL';
    -- jsonb, kept in binary form
    ASSERT memkv.fetch_jsonb('j', $q$SELECT jsonb_build_object('n', $1::int)$q$, args => ARRAY['5']) ->> 'n' = '5';
    ASSERT memkv.get_jsonb('j') = '{"n": 5}'::jsonb;
    -- a query that fails leaves nothing behind, and no lock
    BEGIN
        PERFORM memkv.fetch('bad', 'SELECT 1/0');
        ASSERT false, 'the query''s error';
    EXCEPTION WHEN division_by_zero THEN NULL;
    END;
    ASSERT NOT memkv.exists('bad') AND memkv.fetch('bad', 'SELECT 3') = '3', 'and the key can be fetched again';
    -- the key must be a string
    PERFORM memkv.hset('h', 'f', 'v');
    BEGIN
        PERFORM memkv.fetch('h', 'SELECT 1');
        ASSERT false;
    EXCEPTION WHEN wrong_object_type THEN NULL;
    END;
END $$;

-- Single flight: the other session starts computing a key slowly; this one
-- asks for the same key meanwhile, waits, and gets the other's value without
-- running its own query. 'runs' counts how many times a query ran.
SELECT dblink_send_query('memkv_f',
    $q$SELECT memkv.fetch('slow', 'SELECT memkv.incr(''runs'') || '':'' || pg_sleep(1)::text')$q$) = 1 AS sent \gset
\if :sent
\else
    \echo 'could not send the query'
    SELECT 1 / 0 AS this_check_failed;
\endif
SELECT pg_sleep(0.3) \gset
DO $$
DECLARE
    t0 timestamptz := clock_timestamp();
    v text;
BEGIN
    v := memkv.fetch('slow', 'SELECT memkv.incr(''runs'') || '':mine''');
    ASSERT v = '1:', format('got the other session''s value, not %s', v);
    ASSERT memkv.get('runs') = '1', 'the query ran once';
    ASSERT clock_timestamp() - t0 > interval '0.4 seconds', 'and this session waited for it';
END $$;
-- (a second dblink_get_result returns nothing, and frees the connection)
SELECT * FROM dblink_get_result('memkv_f') AS t(v text) \gset
SELECT count(*) FROM dblink_get_result('memkv_f') AS t(v text) \gset

-- The wait can be cancelled: lock_timeout applies.
SELECT dblink_send_query('memkv_f',
    $q$SELECT memkv.fetch('slow2', 'SELECT pg_sleep(2)::text')$q$) = 1 AS sent \gset
\if :sent
\else
    \echo 'could not send the query'
    SELECT 1 / 0 AS this_check_failed;
\endif
SELECT pg_sleep(0.3) \gset
DO $$
BEGIN
    SET LOCAL lock_timeout = '200ms';
    BEGIN
        PERFORM memkv.fetch('slow2', 'SELECT 1');
        ASSERT false, 'lock_timeout must end the wait';
    EXCEPTION WHEN lock_not_available THEN NULL;
    END;
END $$;
SELECT * FROM dblink_get_result('memkv_f') AS t(v text) \gset
SELECT count(*) FROM dblink_get_result('memkv_f') AS t(v text) \gset

SELECT dblink_disconnect('memkv_f') \gset
SELECT memkv.flush() \gset

\else
\echo 'skipped: needs the dblink extension'
\endif

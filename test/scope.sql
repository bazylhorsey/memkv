-- Every database has its own keys; memkv.scope = server is one set of keys
-- that every database can opt into. Run it as a superuser: it creates and
-- drops a database, memkv_t_other. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/scope.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT current_database() AS home \gset
DROP DATABASE IF EXISTS memkv_t_other;
CREATE DATABASE memkv_t_other;
SELECT memkv.flush(all_databases => true) \gset

-- this database's keys
DO $$
BEGIN
    ASSERT memkv.set('shared-name', 'home') AND memkv.incr('n') = 1;
    PERFORM memkv.hset('h', 'f', 'home');
    PERFORM memkv.rate_limit('lim', 1, interval '1 hour');
END $$;

\c memkv_t_other
CREATE EXTENSION memkv;
DO $$
BEGIN
    -- none of them are here, and the same names are free to use
    ASSERT memkv.get('shared-name') IS NULL AND NOT memkv.exists('n'), 'another database''s keys are invisible';
    ASSERT memkv.hget('h', 'f') IS NULL AND memkv.hlen('h') = 0;
    ASSERT memkv.rate_limit('lim', 1, interval '1 hour'), 'and so are its rate limiters';
    ASSERT memkv.set('shared-name', 'other') AND memkv.incr('n') = 1, 'the same key here is another key';
    ASSERT (SELECT keys FROM memkv.stats()) = 3, 'stats() counts this database''s keys';

    -- the server scope is shared, and separate from both databases
    SET LOCAL memkv.scope = 'server';
    ASSERT memkv.get('shared-name') IS NULL, 'the server scope starts empty';
    ASSERT memkv.set('everyone', 'from other');
    ASSERT (SELECT keys FROM memkv.stats()) = 1;
END $$;
-- flush() empties this database's keys, no others
DO $$
BEGIN
    ASSERT memkv.flush() = 3, 'flush deletes this database''s 3 keys';
    ASSERT (SELECT keys FROM memkv.stats()) = 0;
END $$;

\c :home
DO $$
BEGIN
    ASSERT memkv.get('shared-name') = 'home' AND memkv.get('n') = '1' AND memkv.hget('h', 'f') = 'home',
           'a flush in another database leaves ours alone';
    ASSERT NOT memkv.rate_limit('lim', 1, interval '1 hour'), 'our limiter is still used up';
    ASSERT (SELECT keys FROM memkv.stats()) = 4;

    SET LOCAL memkv.scope = 'server';
    ASSERT memkv.get('everyone') = 'from other', 'the server scope is the same in every database';
    ASSERT memkv.flush() = 1 AND memkv.get('everyone') IS NULL, 'and flush() in it empties it';
END $$;

-- only a superuser can change the scope, or flush every database
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname = 'memkv_t_scope') THEN
        DROP OWNED BY memkv_t_scope;
        DROP ROLE memkv_t_scope;
    END IF;
END $$;
CREATE ROLE memkv_t_scope;
GRANT USAGE ON SCHEMA memkv TO memkv_t_scope;
GRANT EXECUTE ON FUNCTION memkv.flush(boolean) TO memkv_t_scope;
DO $$
BEGIN
    SET LOCAL ROLE memkv_t_scope;
    BEGIN
        SET LOCAL memkv.scope = 'server';
        ASSERT false, 'a plain role must not switch to the server scope';
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
    BEGIN
        PERFORM memkv.flush(all_databases => true);
        ASSERT false, 'a plain role must not flush every database';
    EXCEPTION WHEN insufficient_privilege THEN NULL;
    END;
    ASSERT memkv.get('shared-name') = 'home', 'it sees this database''s keys';
END $$;
DROP OWNED BY memkv_t_scope;
DROP ROLE memkv_t_scope;

-- a superuser can empty the whole store
DO $$
BEGIN
    ASSERT memkv.flush(all_databases => true) = 4, 'flush everything';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;
DROP DATABASE memkv_t_other;

-- Hashes, checked against a model kept in a table: random writes of one field
-- and of several at once, and after each batch every read compared with what
-- SQL says the answer is; then the same reads inside a transaction with
-- memkv.transactional on. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/hashes.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

CREATE TEMP TABLE model (k text, f text, v text, PRIMARY KEY (k, f));

-- Compare every read of one hash with the model.
CREATE FUNCTION pg_temp.check(key text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    n bigint := (SELECT count(*) FROM model WHERE k = key);
    ask text[];
BEGIN
    ASSERT memkv.hlen(key) = n, format('%s: hlen %s, model %s', key, memkv.hlen(key), n);
    ASSERT memkv.exists(key) = (n > 0), format('%s: an empty hash is no key', key);
    ASSERT (SELECT coalesce(array_agg(field || '=' || value ORDER BY field), '{}') FROM memkv.hgetall(key)) =
           (SELECT coalesce(array_agg(f || '=' || v ORDER BY f), '{}') FROM model WHERE k = key),
           format('%s: hgetall', key);
    ASSERT (SELECT coalesce(array_agg(field ORDER BY field), '{}') FROM memkv.hkeys(key)) =
           (SELECT coalesce(array_agg(f ORDER BY f), '{}') FROM model WHERE k = key), format('%s: hkeys', key);
    ASSERT (SELECT coalesce(array_agg(value ORDER BY value), '{}') FROM memkv.hvals(key)) =
           (SELECT coalesce(array_agg(v ORDER BY v), '{}') FROM model WHERE k = key), format('%s: hvals', key);
    -- hkeys and hvals come in the same order as hgetall
    ASSERT (SELECT coalesce(array_agg(field ORDER BY o), '{}') FROM memkv.hkeys(key) WITH ORDINALITY t(field, o)) =
           (SELECT coalesce(array_agg(field ORDER BY o), '{}')
            FROM memkv.hgetall(key) WITH ORDINALITY t(field, value, o)), format('%s: hkeys order', key);
    ASSERT (SELECT coalesce(array_agg(value ORDER BY o), '{}') FROM memkv.hvals(key) WITH ORDINALITY t(value, o)) =
           (SELECT coalesce(array_agg(value ORDER BY o), '{}')
            FROM memkv.hgetall(key) WITH ORDINALITY t(field, value, o)), format('%s: hvals order', key);
    -- some fields that are there and some that aren't, asked about each way
    ask := (SELECT array_agg('f' || (random() * 60)::int) FROM generate_series(1, 12));
    ASSERT memkv.hmget(key, ask) IS NOT DISTINCT FROM
           (SELECT array_agg((SELECT v FROM model WHERE k = key AND f = a) ORDER BY o)
            FROM unnest(ask) WITH ORDINALITY t(a, o)), format('%s: hmget %s', key, ask);
    ASSERT NOT EXISTS (SELECT 1 FROM unnest(ask) a
                       WHERE memkv.hexists(key, a) <> EXISTS (SELECT 1 FROM model WHERE k = key AND f = a)
                          OR memkv.hget(key, a) IS DISTINCT FROM (SELECT v FROM model WHERE k = key AND f = a)
                          OR memkv.hstrlen(key, a) <>
                             coalesce((SELECT octet_length(v) FROM model WHERE k = key AND f = a), 0)),
           format('%s: hexists, hget or hstrlen of %s', key, ask);
END $$;

-- A batch of random writes to three hashes, each checked against the model.
CREATE FUNCTION pg_temp.batch(b int, steps int) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    keys text[] := ARRAY['h1', 'h2', 'h3'];
    vk text;
    fs text[];
    vs text[];
    got bigint;
    roll float8;
BEGIN
    FOR i IN 1..steps LOOP
        vk := keys[1 + floor(random() * 3)::int];
        -- a few fields, some of them twice
        fs := (SELECT array_agg('f' || (random() * 60)::int) FROM generate_series(1, 1 + (random() * 5)::int));
        vs := (SELECT array_agg(b || '.' || i || '.' || o || repeat('é', (random() * 5)::int) ORDER BY o)
               FROM unnest(fs) WITH ORDINALITY t(a, o));
        roll := random();
        IF roll < 0.25 THEN
            ASSERT memkv.hset(vk, fs[1], vs[1]) = NOT EXISTS (SELECT 1 FROM model WHERE k = vk AND f = fs[1]),
                   format('hset %s %s', vk, fs[1]);
            INSERT INTO model VALUES (vk, fs[1], vs[1]) ON CONFLICT (k, f) DO UPDATE SET v = EXCLUDED.v;
        ELSIF roll < 0.55 THEN
            got := memkv.hset(vk, fs, vs);
            ASSERT got = (SELECT count(DISTINCT a) FROM unnest(fs) a
                          WHERE NOT EXISTS (SELECT 1 FROM model WHERE k = vk AND f = a)),
                   format('hset %s %s: %s new', vk, fs, got);
            -- a field given twice keeps its last value
            INSERT INTO model
            SELECT DISTINCT ON (a) vk, a, v FROM unnest(fs, vs) WITH ORDINALITY t(a, v, o) ORDER BY a, o DESC
            ON CONFLICT (k, f) DO UPDATE SET v = EXCLUDED.v;
        ELSIF roll < 0.7 THEN
            ASSERT memkv.hdel(vk, fs[1]) = EXISTS (SELECT 1 FROM model WHERE k = vk AND f = fs[1]),
                   format('hdel %s %s', vk, fs[1]);
            DELETE FROM model WHERE k = vk AND f = fs[1];
        ELSE
            got := memkv.hdel(vk, fs);
            ASSERT got = (SELECT count(*) FROM model WHERE k = vk AND f = ANY (fs)),
                   format('hdel %s %s: %s gone', vk, fs, got);
            DELETE FROM model WHERE k = vk AND f = ANY (fs);
        END IF;
    END LOOP;
    FOREACH vk IN ARRAY keys LOOP
        PERFORM pg_temp.check(vk);
    END LOOP;
END $$;

SELECT count(pg_temp.batch(g, 600)) FROM generate_series(1, 5) g \gset
DO $$ BEGIN ASSERT (SELECT count(*) FROM memkv.verify()) = 0, 'verify() after the batches'; END $$;

-- The same with memkv.transactional on: reads see the transaction's own
-- writes, and a rollback leaves the store and (as the table rolls back too)
-- the model as they were.
BEGIN;
SET LOCAL memkv.transactional = on;
SELECT count(pg_temp.batch(g, 300)) FROM generate_series(6, 7) g \gset
ROLLBACK;
SELECT count(pg_temp.check(k)) FROM unnest(ARRAY['h1', 'h2', 'h3']) k \gset
BEGIN;
SET LOCAL memkv.transactional = on;
SELECT count(pg_temp.batch(g, 300)) FROM generate_series(8, 9) g \gset
COMMIT;
SELECT count(pg_temp.check(k)) FROM unnest(ARRAY['h1', 'h2', 'h3']) k \gset

-- Edges
DO $$
DECLARE
    v0 bigint;
BEGIN
    PERFORM memkv.flush();
    ASSERT memkv.hset('h', '{}'::text[], '{}'::text[]) = 0 AND NOT memkv.exists('h'), 'no fields: no key';
    ASSERT memkv.hdel('h', ARRAY['a']) = 0 AND memkv.hdel('h', '{}'::text[]) = 0, 'hdel on a missing key';
    ASSERT memkv.hmget('h', ARRAY['a', 'b']) = ARRAY[NULL, NULL]::text[] AND memkv.hmget('h', '{}') = '{}';
    ASSERT NOT memkv.hexists('h', 'a') AND memkv.hstrlen('h', 'a') = 0;
    ASSERT (SELECT count(*) FROM memkv.hkeys('h')) = 0 AND (SELECT count(*) FROM memkv.hvals('h')) = 0;
    -- empty fields and values are fields and values
    ASSERT memkv.hset('h', ARRAY['', 'e'], ARRAY['empty field', '']) = 2;
    ASSERT memkv.hexists('h', '') AND memkv.hget('h', 'e') = '' AND memkv.hstrlen('h', 'e') = 0 AND
           memkv.hstrlen('h', '') = 11;
    -- deleting every field deletes the key, and its TTL with it
    ASSERT memkv.expire('h', interval '1 hour') AND memkv.hdel('h', ARRAY['', 'e', 'nope']) = 2 AND
           NOT memkv.exists('h');
    ASSERT memkv.hset('h', ARRAY['a'], ARRAY['1']) = 1 AND memkv.ttl('h') = 'infinity', 'a new hash has no TTL';
    -- a write of several fields keeps the TTL, like a write of one
    ASSERT memkv.expire('h', interval '1 hour') AND memkv.hset('h', ARRAY['b', 'c'], ARRAY['2', '3']) = 2 AND
           memkv.ttl('h') < 'infinity';
    -- hexists and hstrlen don't count as a use; hmget does
    PERFORM pg_sleep(0.05);
    PERFORM memkv.hexists('h', 'a'), memkv.hstrlen('h', 'a'), memkv.hlen('h');
    ASSERT memkv.idle_time('h') >= interval '50 ms';
    PERFORM memkv.hmget('h', ARRAY['a']);
    ASSERT memkv.idle_time('h') < interval '40 ms';
    -- many fields in one call, and a large hash
    ASSERT memkv.hset('big', (SELECT array_agg('f' || g) FROM generate_series(1, 3000) g),
                      (SELECT array_agg(repeat('v', g % 50)) FROM generate_series(1, 3000) g)) = 3000;
    ASSERT memkv.hlen('big') = 3000 AND memkv.hstrlen('big', 'f49') = 49;
    ASSERT memkv.hdel('big', (SELECT array_agg('f' || g) FROM generate_series(1, 3000, 2) g)) = 1500 AND
           memkv.hlen('big') = 1500;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
    PERFORM memkv.flush();
END $$;

SELECT keys = 0 AS empty_again FROM memkv.stats();

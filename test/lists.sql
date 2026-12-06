-- Lists, checked against a model kept in a table: random pushes and pops at
-- both ends of a few lists, and after each batch every read compared with what
-- SQL says the answer is. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/lists.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

-- a list's elements by p, which falls at the head and rises at the tail
CREATE TEMP TABLE model (k text, p bigint, e text, PRIMARY KEY (k, p));

-- Compare every read of one list with the model.
CREATE FUNCTION pg_temp.check(key text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    n bigint := (SELECT count(*) FROM model WHERE k = key);
    a bigint;
    b bigint;
    na bigint;
    nb bigint;
BEGIN
    ASSERT memkv.llen(key) = n, format('%s: llen %s, model %s', key, memkv.llen(key), n);
    ASSERT memkv.exists(key) = (n > 0), format('%s: an empty list is no key', key);
    ASSERT (SELECT coalesce(array_agg(element ORDER BY pos), '{}') FROM memkv.lrange(key, 0, -1)) =
           (SELECT coalesce(array_agg(e ORDER BY p), '{}') FROM model WHERE k = key),
           format('%s: lrange', key);
    ASSERT NOT EXISTS (SELECT 1 FROM memkv.lrange(key, 0, -1) WITH ORDINALITY t(pos, element, o)
                       WHERE pos <> o - 1), format('%s: positions', key);
    -- slices, from either end, some past the ends
    FOR i IN 1..8 LOOP
        a := floor(random() * (n + 4))::bigint - 2;
        b := floor(random() * (n + 4))::bigint - 2;
        IF random() < 0.3 THEN a := a - n; END IF;
        IF random() < 0.3 THEN b := b - n; END IF;
        na := CASE WHEN a < 0 THEN a + n ELSE a END;
        nb := CASE WHEN b < 0 THEN b + n ELSE b END;
        ASSERT (SELECT coalesce(array_agg(element ORDER BY pos), '{}') FROM memkv.lrange(key, a, b)) =
               (SELECT coalesce(array_agg(e ORDER BY p), '{}')
                FROM (SELECT e, p, row_number() OVER (ORDER BY p) - 1 AS ix FROM model WHERE k = key) t
                WHERE ix BETWEEN na AND nb),
               format('%s: lrange %s %s of %s', key, a, b, n);
        ASSERT NOT EXISTS (SELECT 1 FROM memkv.lrange(key, a, b) l
                           JOIN (SELECT e, row_number() OVER (ORDER BY p) - 1 AS ix FROM model WHERE k = key) t
                             ON t.ix = l.pos
                           WHERE t.e <> l.element), format('%s: positions of lrange %s %s', key, a, b);
    END LOOP;
END $$;

DO $$
DECLARE
    keys text[] := ARRAY['l1', 'l2', 'l3'];
    vk text;
    ve text;
    got text;
    want text;
    n bigint;
    roll float8;
BEGIN
    FOR b IN 1..6 LOOP
        FOR i IN 1..3000 LOOP
            vk := keys[1 + floor(random() * 3)::int];
            ve := 'e' || b || '.' || i || repeat('x', (random() * 40)::int);
            roll := random();
            IF roll < 0.3 THEN
                n := memkv.lpush(vk, ve);
                INSERT INTO model SELECT vk, coalesce(min(p), 0) - 1, ve FROM model WHERE k = vk;
                ASSERT n = (SELECT count(*) FROM model WHERE k = vk), format('lpush %s: length', vk);
            ELSIF roll < 0.6 THEN
                n := memkv.rpush(vk, ve);
                INSERT INTO model SELECT vk, coalesce(max(p), 0) + 1, ve FROM model WHERE k = vk;
                ASSERT n = (SELECT count(*) FROM model WHERE k = vk), format('rpush %s: length', vk);
            ELSIF roll < 0.8 THEN
                got := memkv.lpop(vk);
                SELECT e INTO want FROM model WHERE k = vk ORDER BY p LIMIT 1;
                ASSERT got IS NOT DISTINCT FROM want, format('lpop %s: %s, model %s', vk, got, want);
                DELETE FROM model WHERE k = vk AND p = (SELECT min(p) FROM model WHERE k = vk);
            ELSE
                got := memkv.rpop(vk);
                SELECT e INTO want FROM model WHERE k = vk ORDER BY p DESC LIMIT 1;
                ASSERT got IS NOT DISTINCT FROM want, format('rpop %s: %s, model %s', vk, got, want);
                DELETE FROM model WHERE k = vk AND p = (SELECT max(p) FROM model WHERE k = vk);
            END IF;
        END LOOP;
        FOREACH vk IN ARRAY keys LOOP
            PERFORM pg_temp.check(vk);
        END LOOP;
        ASSERT (SELECT count(*) FROM memkv.verify()) = 0, format('verify() after batch %s', b);
    END LOOP;
    -- and emptied from both ends
    FOREACH vk IN ARRAY keys LOOP
        n := memkv.llen(vk);
        FOR i IN 1..n LOOP
            IF i % 2 = 0 THEN
                PERFORM memkv.lpop(vk);
            ELSE
                PERFORM memkv.rpop(vk);
            END IF;
        END LOOP;
        ASSERT NOT memkv.exists(vk) AND memkv.lpop(vk) IS NULL AND memkv.rpop(vk) IS NULL,
               'the last pop takes the key';
    END LOOP;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- A long list: a slice from the middle walks from the nearer end.
DO $$
BEGIN
    PERFORM memkv.rpush('long', g::text) FROM generate_series(1, 100000) g;
    ASSERT memkv.llen('long') = 100000;
    ASSERT (SELECT array_agg(element::int ORDER BY pos) FROM memkv.lrange('long', 70000, 70002)) = ARRAY[70001, 70002, 70003];
    ASSERT (SELECT array_agg(element::int ORDER BY pos) FROM memkv.lrange('long', -3, -1)) = ARRAY[99998, 99999, 100000];
    ASSERT (SELECT sum(element::bigint) FROM memkv.lrange('long', 0, -1)) = 5000050000;
    ASSERT memkv.del('long') AND memkv.llen('long') = 0, 'del takes a list with it';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- The other kinds of value, odd elements, and TTLs.
DO $$
BEGIN
    PERFORM memkv.set('str', 'x');
    BEGIN PERFORM memkv.lpush('str', 'e'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.lpop('str'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.llen('str'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.lrange('str', 0, -1); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    PERFORM memkv.rpush('l', 'e');
    BEGIN PERFORM memkv.get('l'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.incr('l'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.hset('l', 'f', 'v'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.zadd('l', 'm', 1); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.sadd('l', 'm'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    ASSERT memkv.set('l', 'now a string') AND memkv.get('l') = 'now a string', 'set replaces a list';
    -- an empty element, and a big one
    ASSERT memkv.rpush('odd', '') = 1 AND memkv.rpush('odd', repeat('y', 1000000)) = 2;
    ASSERT memkv.lpop('odd') = '' AND length(memkv.lpop('odd')) = 1000000;
    -- NULLs do nothing (the functions are strict)
    ASSERT memkv.rpush('odd', NULL) IS NULL AND NOT memkv.exists('odd');
    -- missing keys
    ASSERT memkv.llen('missing') = 0 AND memkv.lpop('missing') IS NULL AND
           NOT EXISTS (SELECT 1 FROM memkv.lrange('missing', 0, -1));
    -- a TTL applies to the whole list
    ASSERT memkv.rpush('ttl', 'a') = 1 AND memkv.expire('ttl', interval '1 hour') AND memkv.ttl('ttl') <= interval '1 hour';
    ASSERT memkv.rpush('ttl', 'b') = 2 AND memkv.ttl('ttl') <= interval '1 hour', 'a push keeps the TTL';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

SELECT memkv.flush() \gset

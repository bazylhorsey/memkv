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

-- Several elements pushed and popped at once, lindex and ltrim, against the
-- model again.
SELECT memkv.flush() \gset
TRUNCATE model;
DO $$
DECLARE
    keys text[] := ARRAY['m1', 'm2'];
    vk text;
    es text[];
    n bigint;
    got bigint;
    a bigint;
    z bigint;
    na bigint;
    nz bigint;
    want text[];
BEGIN
    FOR b IN 1..6 LOOP
        FOR i IN 1..400 LOOP
            vk := keys[1 + floor(random() * 2)::int];
            es := (SELECT array_agg('e' || b || '.' || i || '.' || g) FROM generate_series(1, (random() * 5)::int) g);
            es := coalesce(es, '{}');
            n := (SELECT count(*) FROM model WHERE k = vk);
            CASE (random() * 5)::int
            WHEN 0, 1 THEN
                got := memkv.rpush(vk, es);
                INSERT INTO model SELECT vk, coalesce((SELECT max(p) FROM model WHERE k = vk), 0) + o, e
                FROM unnest(es) WITH ORDINALITY t(e, o);
                ASSERT got = n + cardinality(es), format('rpush %s %s: length %s', vk, es, got);
            WHEN 2 THEN
                -- each goes in front of the one before it, as in Valkey
                got := memkv.lpush(vk, es);
                INSERT INTO model SELECT vk, coalesce((SELECT min(p) FROM model WHERE k = vk), 0) - o, e
                FROM unnest(es) WITH ORDINALITY t(e, o);
                ASSERT got = n + cardinality(es), format('lpush %s %s: length %s', vk, es, got);
            WHEN 3 THEN
                got := (random() * 4)::int;
                want := (SELECT coalesce(array_agg(e ORDER BY p), '{}')
                         FROM (SELECT e, p FROM model WHERE k = vk ORDER BY p LIMIT got) t);
                ASSERT (SELECT coalesce(array_agg(element), '{}') FROM memkv.lpop(vk, got)) = want,
                       format('lpop %s %s', vk, got);
                DELETE FROM model WHERE k = vk AND p IN (SELECT p FROM model WHERE k = vk ORDER BY p LIMIT got);
            WHEN 4 THEN
                got := (random() * 4)::int;
                want := (SELECT coalesce(array_agg(e ORDER BY p DESC), '{}')
                         FROM (SELECT e, p FROM model WHERE k = vk ORDER BY p DESC LIMIT got) t);
                ASSERT (SELECT coalesce(array_agg(element), '{}') FROM memkv.rpop(vk, got)) = want,
                       format('rpop %s %s', vk, got);
                DELETE FROM model WHERE k = vk AND p IN (SELECT p FROM model WHERE k = vk ORDER BY p DESC LIMIT got);
            ELSE
                -- lindex at a position, counted from either end, sometimes past the ends
                a := floor(random() * (n + 4))::bigint - 2;
                IF random() < 0.4 THEN a := a - n; END IF;
                na := CASE WHEN a < 0 THEN a + n ELSE a END;
                ASSERT memkv.lindex(vk, a) IS NOT DISTINCT FROM
                       (SELECT e FROM (SELECT e, row_number() OVER (ORDER BY p) - 1 AS ix FROM model WHERE k = vk) t
                        WHERE ix = na), format('lindex %s %s of %s', vk, a, n);
            END CASE;
        END LOOP;
        FOREACH vk IN ARRAY keys LOOP
            PERFORM pg_temp.check(vk);
            -- ltrim to a slice, counted from either end, sometimes past the ends or empty
            n := (SELECT count(*) FROM model WHERE k = vk);
            a := floor(random() * 6)::bigint - 2;
            z := n - floor(random() * 6)::bigint;
            IF random() < 0.3 THEN a := a - n; END IF;
            IF random() < 0.3 THEN z := z - n; END IF;
            IF random() < 0.1 THEN z := a - 1; END IF;
            na := CASE WHEN a < 0 THEN a + n ELSE a END;
            nz := CASE WHEN z < 0 THEN z + n ELSE z END;
            got := memkv.ltrim(vk, a, z);
            WITH numbered AS (SELECT p, row_number() OVER (ORDER BY p) - 1 AS ix FROM model WHERE k = vk),
                 gone AS (DELETE FROM model USING numbered
                          WHERE model.k = vk AND model.p = numbered.p AND NOT ix BETWEEN na AND nz RETURNING 1)
            SELECT count(*) INTO n FROM gone;
            ASSERT got = n, format('ltrim %s %s %s removed %s, model %s', vk, a, z, got, n);
            PERFORM pg_temp.check(vk);
        END LOOP;
        ASSERT (SELECT count(*) FROM memkv.verify()) = 0, format('verify() after batch %s', b);
    END LOOP;
END $$;

-- The last hundred of a stream of events: push, then trim.
DO $$
BEGIN
    PERFORM memkv.flush();
    FOR i IN 1..500 LOOP
        PERFORM memkv.lpush('recent', 'event ' || i), memkv.ltrim('recent', 0, 99);
    END LOOP;
    ASSERT memkv.llen('recent') = 100 AND memkv.lindex('recent', 0) = 'event 500' AND
           memkv.lindex('recent', -1) = 'event 401';
    -- edges
    ASSERT memkv.ltrim('recent', 0, -1) = 0 AND memkv.llen('recent') = 100, 'a trim to everything';
    ASSERT memkv.ltrim('recent', -1000, 1000) = 0 AND memkv.ltrim('missing', 0, 1) = 0;
    ASSERT memkv.ltrim('recent', 98, 500) = 98 AND memkv.lindex('recent', 0) = 'event 402' AND memkv.llen('recent') = 2;
    ASSERT memkv.expire('recent', interval '1 hour') AND memkv.ltrim('recent', 1, 1) = 1 AND
           memkv.ttl('recent') < 'infinity', 'a trim keeps the TTL';
    ASSERT memkv.ltrim('recent', 5, 2) = 1 AND NOT memkv.exists('recent'), 'a trim to nothing deletes the key';
    ASSERT memkv.rpush('l', '{}'::text[]) = 0 AND NOT memkv.exists('l'), 'pushing nothing makes no list';
    ASSERT memkv.rpush('l', ARRAY['a', 'b']) = 2 AND memkv.lpush('l', '{}'::text[]) = 2 AND
           memkv.lpush('l', ARRAY['x', 'y']) = 4 AND
           (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('l', 0, -1)) = ARRAY['y', 'x', 'a', 'b'];
    ASSERT (SELECT count(*) FROM memkv.lpop('l', 0)) = 0 AND (SELECT count(*) FROM memkv.lpop('missing', 3)) = 0;
    ASSERT (SELECT array_agg(element) FROM memkv.rpop('l', 99)) = ARRAY['b', 'a', 'x', 'y'] AND NOT memkv.exists('l');
    ASSERT memkv.lindex('missing', 0) IS NULL;
    -- an untyped literal is still one element
    ASSERT memkv.rpush('lit', '{a,b}') = 1 AND memkv.lindex('lit', 0) = '{a,b}';
    PERFORM memkv.set('str', 'x');
    BEGIN PERFORM memkv.ltrim('str', 0, 1); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.lindex('str', 0); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.lpop('str', 2); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.rpush('str', ARRAY['e']); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.lpop('lit', -1); ASSERT false; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN PERFORM memkv.rpush('lit', ARRAY['e', NULL]); ASSERT false; EXCEPTION WHEN null_value_not_allowed THEN NULL; END;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- With memkv.transactional on, pushes of several wait for the commit, lindex
-- sees them, and pops and trims are refused.
SELECT memkv.flush() \gset
SELECT memkv.rpush('q', ARRAY['s1', 's2', 's3']) \gset
BEGIN;
SET LOCAL memkv.transactional = on;
DO $$
BEGIN
    ASSERT memkv.rpush('q', ARRAY['r1', 'r2']) = 5 AND memkv.lpush('q', ARRAY['l1', 'l2']) = 7 AND
           memkv.rpush('q', '{}'::text[]) = 7;
    ASSERT (SELECT array_agg(memkv.lindex('q', g) ORDER BY g) FROM generate_series(-8, 7) g) IS NOT DISTINCT FROM
           ARRAY[NULL, 'l2', 'l1', 's1', 's2', 's3', 'r1', 'r2', 'l2', 'l1', 's1', 's2', 's3', 'r1', 'r2', NULL],
           'lindex over the pending pushes and the store';
    ASSERT memkv.rpush('fresh', ARRAY['a', 'b']) = 2 AND memkv.lindex('fresh', 1) = 'b' AND memkv.lindex('fresh', 2) IS NULL;
    BEGIN PERFORM * FROM memkv.lpop('q', 2); ASSERT false, 'a pop of several is refused';
    EXCEPTION WHEN feature_not_supported THEN NULL; END;
    BEGIN PERFORM memkv.ltrim('q', 0, 1); ASSERT false, 'and a trim'; EXCEPTION WHEN feature_not_supported THEN NULL; END;
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT array_agg(element ORDER BY pos) FROM memkv.lrange('q', 0, -1)) =
           ARRAY['l2', 'l1', 's1', 's2', 's3', 'r1', 'r2'] AND memkv.llen('fresh') = 2, 'the commit applies them';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

SELECT memkv.flush() \gset

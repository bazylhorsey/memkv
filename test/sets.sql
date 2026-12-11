-- Sets, checked against a model kept in a table: random sadd and srem on a
-- few sets, some large, and after each batch every read compared with what
-- SQL says the answer is. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/sets.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

CREATE TEMP TABLE model (k text, m text COLLATE "C", PRIMARY KEY (k, m));

-- Compare every read of one set with the model.
CREATE FUNCTION pg_temp.check(key text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    n bigint := (SELECT count(*) FROM model WHERE k = key);
    r record;
BEGIN
    ASSERT memkv.scard(key) = n, format('%s: scard %s, model %s', key, memkv.scard(key), n);
    ASSERT memkv.exists(key) = (n > 0), format('%s: an empty set is no key', key);
    -- smembers, in bytewise order
    ASSERT (SELECT coalesce(array_agg(member), '{}') FROM memkv.smembers(key)) =
           (SELECT coalesce(array_agg(m ORDER BY m), '{}') FROM model WHERE k = key),
           format('%s: smembers', key);
    FOR r IN SELECT m FROM model WHERE k = key ORDER BY random() LIMIT 25 LOOP
        ASSERT memkv.sismember(key, r.m), format('%s %s: sismember', key, r.m);
    END LOOP;
    ASSERT NOT memkv.sismember(key, 'not-a-member');
END $$;

DO $$
DECLARE
    keys text[] := ARRAY['small', 'mid', 'big'];
    sizes int[] := ARRAY[20, 400, 8000];
    kk int;
    vk text;
    vm text;
BEGIN
    FOR b IN 1..6 LOOP
        FOR i IN 1..4000 LOOP
            kk := 1 + floor(random() * 3)::int;
            vk := keys[kk];
            vm := 'm' || (random() * sizes[kk])::int;
            IF random() < 0.65 THEN
                ASSERT memkv.sadd(vk, vm) = NOT EXISTS (SELECT 1 FROM model WHERE k = vk AND m = vm),
                       format('sadd %s %s', vk, vm);
                INSERT INTO model VALUES (vk, vm) ON CONFLICT DO NOTHING;
            ELSE
                ASSERT memkv.srem(vk, vm) = EXISTS (SELECT 1 FROM model WHERE k = vk AND m = vm),
                       format('srem %s %s', vk, vm);
                DELETE FROM model WHERE k = vk AND m = vm;
            END IF;
        END LOOP;
        FOREACH vk IN ARRAY keys LOOP
            PERFORM pg_temp.check(vk);
        END LOOP;
        ASSERT (SELECT count(*) FROM memkv.verify()) = 0, format('verify() after batch %s', b);
    END LOOP;
END $$;

-- A set joined to a table: which of these users are online?
DO $$
BEGIN
    PERFORM memkv.sadd('online', 'u' || g) FROM generate_series(1, 1000, 3) g;
    ASSERT (SELECT count(*) FROM generate_series(1, 30) g
            JOIN memkv.smembers('online') s ON s.member = 'u' || g) = 10;
    ASSERT (SELECT count(*) FROM generate_series(1, 30) g WHERE memkv.sismember('online', 'u' || g)) = 10;
END $$;

-- The other kinds of value, and odd members.
DO $$
BEGIN
    PERFORM memkv.set('str', 'x');
    BEGIN PERFORM memkv.sadd('str', 'm'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.sismember('str', 'm'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.smembers('str'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    PERFORM memkv.zadd('z', 'm', 1);
    BEGIN PERFORM memkv.sadd('z', 'm'); ASSERT false, 'a sorted set is not a set'; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.scard('z'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    PERFORM memkv.sadd('s', 'm');
    BEGIN PERFORM memkv.zadd('s', 'm', 1); ASSERT false, 'nor a set a sorted set'; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.zscore('s', 'm'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.get('s'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.rpush('s', 'e'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    ASSERT memkv.set('s', 'now a string') AND memkv.get('s') = 'now a string', 'set replaces a set';
    -- the empty member, members that differ in case or only in length
    ASSERT memkv.sadd('odd', '') AND memkv.sadd('odd', 'a') AND memkv.sadd('odd', 'A') AND memkv.sadd('odd', 'aa');
    ASSERT (SELECT array_agg(member) FROM memkv.smembers('odd')) = ARRAY['', 'A', 'a', 'aa'];
    ASSERT memkv.sismember('odd', '') AND memkv.srem('odd', '') AND NOT memkv.sismember('odd', '');
    ASSERT memkv.sadd('odd', NULL) IS NULL, 'a NULL does nothing';
    ASSERT memkv.scard('missing') = 0 AND NOT memkv.sismember('missing', 'm') AND
           NOT EXISTS (SELECT 1 FROM memkv.smembers('missing'));
    ASSERT memkv.sadd('ttl', 'm') AND memkv.expire('ttl', interval '1 hour') AND memkv.ttl('ttl') <= interval '1 hour';
    ASSERT memkv.del('ttl') AND memkv.scard('ttl') = 0;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

-- Several members at once, random members, pops, and sets combined, against
-- the model again.
SELECT memkv.flush() \gset
TRUNCATE model;
DO $$
DECLARE
    keys text[] := ARRAY['a', 'b', 'c', 'tiny'];
    sizes int[] := ARRAY[300, 300, 40, 6];
    kk int;
    vk text;
    ms text[];
    got bigint;
    two text[];
    taken text[];
    n bigint;
BEGIN
    FOR b IN 1..5 LOOP
        FOR i IN 1..500 LOOP
            kk := 1 + floor(random() * 4)::int;
            vk := keys[kk];
            ms := (SELECT array_agg('m' || (random() * sizes[kk])::int) FROM generate_series(1, 1 + (random() * 6)::int));
            IF random() < 0.6 THEN
                got := memkv.sadd(vk, ms);
                ASSERT got = (SELECT count(DISTINCT a) FROM unnest(ms) a
                              WHERE NOT EXISTS (SELECT 1 FROM model WHERE k = vk AND m = a)),
                       format('sadd %s %s: %s new', vk, ms, got);
                INSERT INTO model SELECT vk, a FROM unnest(ms) a ON CONFLICT DO NOTHING;
            ELSE
                got := memkv.srem(vk, ms);
                ASSERT got = (SELECT count(*) FROM model WHERE k = vk AND m = ANY (ms)),
                       format('srem %s %s: %s gone', vk, ms, got);
                DELETE FROM model WHERE k = vk AND m = ANY (ms);
            END IF;
        END LOOP;

        FOREACH vk IN ARRAY keys LOOP
            PERFORM pg_temp.check(vk);
            ms := (SELECT array_agg('m' || (random() * 300)::int) FROM generate_series(1, 20));
            ASSERT memkv.smismember(vk, ms) =
                   (SELECT array_agg(EXISTS (SELECT 1 FROM model WHERE k = vk AND m = a) ORDER BY o)
                    FROM unnest(ms) WITH ORDINALITY t(a, o)), format('%s: smismember', vk);
            -- random members: all of them members, none twice, as many as asked for or as there are
            n := (SELECT count(*) FROM model WHERE k = vk);
            FOREACH got IN ARRAY ARRAY[0, 1, 5, 1000] LOOP
                ASSERT (SELECT count(*) = least(got, n) AND count(DISTINCT member) = least(got, n) AND
                               bool_and(EXISTS (SELECT 1 FROM model WHERE k = vk AND m = member)) IS NOT FALSE
                        FROM memkv.srandmember(vk, got)), format('%s: srandmember %s of %s', vk, got, n);
            END LOOP;
        END LOOP;

        -- every pair, and all four, combined each way
        FOR two IN SELECT ARRAY[x, y] FROM unnest(keys) x, unnest(keys || 'missing'::text) y
                   UNION ALL SELECT keys UNION ALL SELECT ARRAY['missing', 'a'] LOOP
            ASSERT (SELECT coalesce(array_agg(member), '{}') FROM memkv.sinter(two)) =
                   (SELECT coalesce(array_agg(m ORDER BY m), '{}')
                    FROM (SELECT m FROM model WHERE k = ANY (two) GROUP BY m
                          HAVING count(DISTINCT k) = (SELECT count(DISTINCT x) FROM unnest(two) x)) t),
                   format('sinter %s', two);
            ASSERT (SELECT coalesce(array_agg(member), '{}') FROM memkv.sunion(two)) =
                   (SELECT coalesce(array_agg(DISTINCT m ORDER BY m), '{}') FROM model WHERE k = ANY (two)),
                   format('sunion %s', two);
            ASSERT (SELECT coalesce(array_agg(member), '{}') FROM memkv.sdiff(two)) =
                   (SELECT coalesce(array_agg(m ORDER BY m), '{}') FROM model
                    WHERE k = two[1] AND m NOT IN (SELECT m FROM model WHERE k = ANY (two[2:]) AND k <> two[1])
                      AND NOT two[1] = ANY (two[2:])),
                   format('sdiff %s', two);
            ASSERT memkv.sintercard(two) = (SELECT count(*) FROM memkv.sinter(two)) AND
                   memkv.sintercard(two, 3) = least(3, (SELECT count(*) FROM memkv.sinter(two))),
                   format('sintercard %s', two);
        END LOOP;

        -- pops: what comes out was in the set, and isn't any more
        FOREACH vk IN ARRAY keys LOOP
            n := (SELECT count(*) FROM model WHERE k = vk);
            taken := (SELECT coalesce(array_agg(member), '{}') FROM memkv.spop(vk, 1 + (n / 4)));
            ASSERT cardinality(taken) = least(n, 1 + (n / 4)) AND
                   (SELECT count(DISTINCT t) FROM unnest(taken) t) = cardinality(taken) AND
                   NOT EXISTS (SELECT 1 FROM unnest(taken) t
                               WHERE NOT EXISTS (SELECT 1 FROM model WHERE k = vk AND m = t)),
                   format('%s: spop took %s of %s', vk, cardinality(taken), n);
            DELETE FROM model WHERE k = vk AND m = ANY (taken);
            PERFORM pg_temp.check(vk);
        END LOOP;
        ASSERT (SELECT count(*) FROM memkv.verify()) = 0, format('verify() after batch %s', b);
    END LOOP;

    -- popped until empty: the key goes with its last member
    ASSERT (SELECT count(*) FROM memkv.spop('a', 100000)) = (SELECT count(*) FROM model WHERE k = 'a') AND
           NOT memkv.exists('a') AND (SELECT count(*) FROM memkv.spop('a')) = 0, 'spop of everything';
    ASSERT (SELECT count(*) FROM memkv.spop('b', 0)) = 0 AND memkv.exists('b'), 'spop of none';
    -- random picks are spread over the set: each member of a small one turns up
    PERFORM memkv.sadd('dice', ARRAY['1', '2', '3', '4', '5', '6']);
    ASSERT (SELECT count(DISTINCT m) FROM generate_series(1, 300) g, LATERAL memkv.srandmember('dice', 1 + g * 0) m) = 6,
           'srandmember reaches every member';
END $$;

-- Sets combined are in order, take the other kinds of value as errors, and
-- see a transaction's own writes.
DO $$
BEGIN
    PERFORM memkv.flush();
    PERFORM memkv.sadd('x', ARRAY['b', 'a', 'c', '']), memkv.sadd('y', ARRAY['c', 'd', 'a']), memkv.set('str', 'v');
    ASSERT (SELECT array_agg(member) FROM memkv.sunion(ARRAY['y', 'x'])) = ARRAY['', 'a', 'b', 'c', 'd'], 'sunion order';
    ASSERT (SELECT array_agg(member) FROM memkv.sinter(ARRAY['x'])) = ARRAY['', 'a', 'b', 'c'], 'one set is itself';
    ASSERT (SELECT array_agg(member) FROM memkv.sdiff(ARRAY['x', 'y', 'x'])) IS NULL, 'a set less itself';
    BEGIN PERFORM * FROM memkv.sinter(ARRAY['x', 'str']); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.sinter(ARRAY['missing', 'str']); ASSERT false, 'even if the result is empty anyway';
    EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.sunion(ARRAY['str']); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.sdiff(ARRAY['x', 'str']); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.smismember('str', ARRAY['a']); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.spop('str'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.srandmember('str'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM * FROM memkv.sinter('{}'); ASSERT false, 'no sets'; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN PERFORM * FROM memkv.spop('x', -1); ASSERT false; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN PERFORM memkv.sadd('x', ARRAY['a', NULL]); ASSERT false; EXCEPTION WHEN null_value_not_allowed THEN NULL; END;
    ASSERT memkv.smismember('missing', ARRAY['a', 'b']) = ARRAY[false, false] AND memkv.smismember('x', '{}') = '{}';
    ASSERT memkv.sadd('x', '{}'::text[]) = 0 AND memkv.srem('missing', ARRAY['a']) = 0;
    -- an untyped literal is still one member
    ASSERT memkv.sadd('lit', '{a,b}') AND memkv.scard('lit') = 1 AND memkv.sismember('lit', '{a,b}');
END $$;

BEGIN;
SET LOCAL memkv.transactional = on;
DO $$
BEGIN
    ASSERT memkv.sadd('x', ARRAY['z', 'a']) = 1 AND memkv.srem('y', ARRAY['c', 'nope']) = 1;
    ASSERT memkv.smismember('x', ARRAY['z', 'q', 'a']) = ARRAY[true, false, true], 'smismember sees pending writes';
    ASSERT (SELECT array_agg(member) FROM memkv.sinter(ARRAY['x', 'y'])) = ARRAY['a'], 'sinter sees pending writes';
    ASSERT (SELECT array_agg(member) FROM memkv.sinter(ARRAY['y', 'x'])) = ARRAY['a'];
    ASSERT (SELECT array_agg(member) FROM memkv.sdiff(ARRAY['x', 'y'])) = ARRAY['', 'b', 'c', 'z'];
    ASSERT (SELECT array_agg(member) FROM memkv.sunion(ARRAY['y', 'new', 'x'])) = ARRAY['', 'a', 'b', 'c', 'd', 'z'];
    ASSERT memkv.sintercard(ARRAY['x', 'y']) = 1;
    ASSERT (SELECT count(*) = 3 AND bool_and(member IN ('', 'a', 'b', 'c', 'z')) FROM memkv.srandmember('x', 3)),
           'srandmember from a pending set';
    BEGIN PERFORM * FROM memkv.spop('x'); ASSERT false, 'a pop is refused';
    EXCEPTION WHEN feature_not_supported THEN NULL; END;
END $$;
ROLLBACK;
DO $$ BEGIN ASSERT memkv.scard('x') = 4 AND memkv.scard('y') = 3 AND (SELECT count(*) FROM memkv.verify()) = 0; END $$;

SELECT memkv.flush() \gset

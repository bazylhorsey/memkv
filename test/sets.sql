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

SELECT memkv.flush() \gset

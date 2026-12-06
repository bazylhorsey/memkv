-- Sorted sets, checked against a model kept in a table: random zadd, zincrby,
-- zrem and zremrange_by_score on a few sets, some large enough to have many
-- skiplist levels, and after each batch every read compared with what SQL
-- says the answer is. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/zset.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

CREATE TEMP TABLE model (k text, m text COLLATE "C", s float8, PRIMARY KEY (k, m));

-- Compare every read of one set with the model.
CREATE FUNCTION pg_temp.check(key text) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    n bigint := (SELECT count(*) FROM model WHERE k = key);
    r record;
    lo float8;
    hi float8;
BEGIN
    ASSERT memkv.zcard(key) = n, format('%s: zcard %s, model %s', key, memkv.zcard(key), n);
    -- the whole set, both ways, against the model's order
    ASSERT (SELECT coalesce(array_agg(member ORDER BY rank), '{}') FROM memkv.zrange(key, 0, -1)) =
           (SELECT coalesce(array_agg(m ORDER BY s, m), '{}') FROM model WHERE k = key),
           format('%s: zrange order', key);
    ASSERT (SELECT coalesce(array_agg(member ORDER BY rank), '{}') FROM memkv.zrange(key, 0, -1, rev => true)) =
           (SELECT coalesce(array_agg(m ORDER BY s DESC, m DESC), '{}') FROM model WHERE k = key),
           format('%s: zrange rev order', key);
    -- ranks and scores of a sample of members, and of one that isn't there
    FOR r IN SELECT m, s, row_number() OVER (ORDER BY s, m) - 1 AS rk FROM model WHERE k = key
             ORDER BY random() LIMIT 25 LOOP
        ASSERT memkv.zscore(key, r.m) = r.s, format('%s %s: zscore', key, r.m);
        ASSERT memkv.zrank(key, r.m) = r.rk, format('%s %s: zrank %s, model %s', key, r.m, memkv.zrank(key, r.m), r.rk);
        ASSERT memkv.zrevrank(key, r.m) = n - 1 - r.rk, format('%s %s: zrevrank', key, r.m);
    END LOOP;
    ASSERT memkv.zscore(key, 'not-a-member') IS NULL AND memkv.zrank(key, 'not-a-member') IS NULL;
    -- a slice by rank, from the middle, with negative indexes
    IF n > 0 THEN
        ASSERT (SELECT array_agg(member ORDER BY rank) FROM memkv.zrange(key, n / 3, -2)) IS NOT DISTINCT FROM
               (SELECT array_agg(m ORDER BY s, m) FROM (SELECT m, s, row_number() OVER (ORDER BY s, m) - 1 AS rk
                                                       FROM model WHERE k = key) t
                WHERE rk BETWEEN n / 3 AND n - 2),
               format('%s: zrange slice', key);
    END IF;
    -- counts and ranges by score, at random bounds
    FOR i IN 1..5 LOOP
        lo := round((random() * 1200 - 100)::numeric, 1);
        hi := lo + round((random() * 500)::numeric, 1);
        ASSERT memkv.zcount(key, lo, hi) = (SELECT count(*) FROM model WHERE k = key AND s BETWEEN lo AND hi),
               format('%s: zcount %s..%s', key, lo, hi);
        ASSERT (SELECT coalesce(array_agg(member ORDER BY rank), '{}')
                FROM memkv.zrange_by_score(key, lo, hi, lim => 7, off => 2)) =
               (SELECT coalesce(array_agg(m ORDER BY s, m), '{}')
                FROM (SELECT m, s FROM model WHERE k = key AND s BETWEEN lo AND hi
                      ORDER BY s, m OFFSET 2 LIMIT 7) t),
               format('%s: zrange_by_score %s..%s', key, lo, hi);
        ASSERT (SELECT coalesce(array_agg(member ORDER BY rank), '{}')
                FROM memkv.zrange_by_score(key, lo, hi, rev => true, lim => 5)) =
               (SELECT coalesce(array_agg(m ORDER BY s DESC, m DESC), '{}')
                FROM (SELECT m, s FROM model WHERE k = key AND s BETWEEN lo AND hi
                      ORDER BY s DESC, m DESC LIMIT 5) t),
               format('%s: zrange_by_score rev %s..%s', key, lo, hi);
        -- the ranks zrange_by_score reports are the members' own
        ASSERT NOT EXISTS (SELECT 1 FROM memkv.zrange_by_score(key, lo, hi) z
                           WHERE z.rank <> memkv.zrank(key, z.member)), format('%s: ranks by score', key);
    END LOOP;
END $$;

DO $$
DECLARE
    keys text[] := ARRAY['small', 'mid', 'big'];
    sizes int[] := ARRAY[20, 400, 6000];          -- the range members are drawn from
    i int;
    b int;
    vk text;
    kk int;
    vm text;
    vs float8;
    roll float8;
    isnew boolean;
    newscore float8;
    lo float8;
    hi float8;
    removed bigint;
BEGIN
    FOR b IN 1..6 LOOP
        FOR i IN 1..4000 LOOP
            kk := 1 + floor(random() * 3)::int;
            vk := keys[kk];
            vm := 'm' || (random() * sizes[kk])::int;
            -- scores are coarse, so that ties (broken by member) are common
            vs := round((random() * 1000)::numeric, 0);
            roll := random();
            IF roll < 0.55 THEN
                isnew := memkv.zadd(vk, vm, vs);
                ASSERT isnew = NOT EXISTS (SELECT 1 FROM model WHERE k = vk AND m = vm),
                       format('zadd %s %s: new %s', vk, vm, isnew);
                INSERT INTO model VALUES (vk, vm, vs) ON CONFLICT (k, m) DO UPDATE SET s = excluded.s;
            ELSIF roll < 0.70 THEN
                newscore := memkv.zincrby(vk, vm, vs - 500);
                INSERT INTO model VALUES (vk, vm, vs - 500)
                    ON CONFLICT (k, m) DO UPDATE SET s = model.s + excluded.s;
                ASSERT newscore = (SELECT s FROM model WHERE k = vk AND m = vm),
                       format('zincrby %s %s', vk, vm);
            ELSIF roll < 0.92 THEN
                ASSERT memkv.zrem(vk, vm) = EXISTS (SELECT 1 FROM model WHERE k = vk AND m = vm),
                       format('zrem %s %s', vk, vm);
                DELETE FROM model WHERE k = vk AND m = vm;
            ELSIF roll < 0.94 THEN
                lo := round((random() * 1000)::numeric, 0);
                hi := lo + round((random() * 30)::numeric, 0);
                removed := memkv.zremrange_by_score(vk, lo, hi);
                ASSERT removed = (SELECT count(*) FROM model WHERE k = vk AND s BETWEEN lo AND hi),
                       format('zremrange_by_score %s %s..%s', vk, lo, hi);
                DELETE FROM model WHERE k = vk AND s BETWEEN lo AND hi;
            ELSIF roll < 0.97 THEN
                -- gt and lt only move a score one way (and gt adds a new member)
                isnew := memkv.zadd(vk, vm, vs, gt => true);
                INSERT INTO model VALUES (vk, vm, vs) ON CONFLICT (k, m) DO UPDATE SET s = greatest(model.s, excluded.s);
                isnew := memkv.zadd(vk, vm, vs - 1, lt => true);
                UPDATE model SET s = least(s, vs - 1) WHERE k = vk AND m = vm;
            ELSE
                -- nx only adds; xx only updates
                isnew := memkv.zadd(vk, vm, vs, nx => true);
                INSERT INTO model VALUES (vk, vm, vs) ON CONFLICT (k, m) DO NOTHING;
                isnew := memkv.zadd(vk, vm || 'x', vs, xx => true);
                UPDATE model SET s = vs WHERE k = vk AND m = vm || 'x';
            END IF;
        END LOOP;
        FOREACH vk IN ARRAY keys LOOP
            PERFORM pg_temp.check(vk);
        END LOOP;
        ASSERT (SELECT count(*) FROM memkv.verify()) = 0, format('verify() after batch %s', b);
    END LOOP;
END $$;

-- A large set built in one go, then emptied: the key goes with its last member.
DO $$
DECLARE
    n bigint;
BEGIN
    SELECT memkv.zadd_many('bulk', array_agg('b' || g), array_agg((g * 7919 % 100003)::float8)) INTO n
    FROM generate_series(1, 50000) g;
    ASSERT n = 50000, 'every member is new';
    ASSERT memkv.zcard('bulk') = 50000;
    ASSERT memkv.zrank('bulk', 'b1') = (SELECT count(*) FROM generate_series(1, 50000) g
                                        WHERE (g * 7919 % 100003) < 7919), 'a rank in a large set';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0, 'a large set is sound';
    n := memkv.zremrange_by_score('bulk', '-infinity', 'infinity');
    ASSERT n = 50000 AND NOT memkv.exists('bulk'), 'removing every member removes the key';
END $$;

-- The other kinds of value, and bad arguments.
DO $$
BEGIN
    PERFORM memkv.set('str', 'x');
    BEGIN PERFORM memkv.zadd('str', 'm', 1); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.zscore('str', 'm'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    PERFORM memkv.zadd('z', 'm', 1);
    BEGIN PERFORM memkv.get('z'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.hset('z', 'f', 'v'); ASSERT false; EXCEPTION WHEN wrong_object_type THEN NULL; END;
    BEGIN PERFORM memkv.zadd('z', 'm', 'NaN'); ASSERT false; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN PERFORM memkv.zadd('z', 'm', 1, nx => true, xx => true); ASSERT false; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    PERFORM memkv.zadd('inf', 'top', 'infinity');
    ASSERT memkv.zincrby('inf', 'top', 1) = 'infinity';
    BEGIN PERFORM memkv.zincrby('inf', 'top', '-infinity'); ASSERT false, 'inf - inf';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    ASSERT memkv.set('z', 'now a string') AND memkv.get('z') = 'now a string', 'set replaces a sorted set';
    ASSERT memkv.zcard('missing') = 0 AND NOT EXISTS (SELECT 1 FROM memkv.zrange('missing', 0, -1));
    ASSERT memkv.zadd('ttl', 'm', 1) AND memkv.expire('ttl', interval '1 hour') AND memkv.ttl('ttl') <= interval '1 hour';
    ASSERT memkv.del('ttl') AND memkv.zcard('ttl') = 0;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

SELECT memkv.flush() \gset

-- Listing keys: scan(), keys(), dbsize(), and info(). Every check is an
-- ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/scan.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

-- Keys of every kind, checked against a table of what was written.
CREATE TEMP TABLE written (k text PRIMARY KEY, t text, has_ttl boolean);
DO $$
DECLARE
    vk text;
BEGIN
    FOR i IN 1..3000 LOOP
        vk := (ARRAY['user', 'session', 'job', 'Übung'])[1 + i % 4] || ':' || i ||
              (ARRAY['', ':a', ':b*', ':[x]', ':q?'])[1 + i % 5];
        CASE i % 6
        WHEN 0 THEN PERFORM memkv.set(vk, 'v');             INSERT INTO written VALUES (vk, 'string', false);
        WHEN 1 THEN PERFORM memkv.hset(vk, 'f', 'v');       INSERT INTO written VALUES (vk, 'hash', false);
        WHEN 2 THEN PERFORM memkv.rpush(vk, 'e');           INSERT INTO written VALUES (vk, 'list', false);
        WHEN 3 THEN PERFORM memkv.sadd(vk, 'm');            INSERT INTO written VALUES (vk, 'set', false);
        WHEN 4 THEN PERFORM memkv.zadd(vk, 'm', 1);         INSERT INTO written VALUES (vk, 'zset', false);
        ELSE        PERFORM memkv.set(vk, 'v', interval '1 hour'); INSERT INTO written VALUES (vk, 'string', true);
        END CASE;
    END LOOP;
    PERFORM memkv.rate_limit('limiter', 5, interval '1 hour');
    INSERT INTO written VALUES ('limiter', 'ratelimit', true);
    -- keys that have expired aren't listed, swept or not
    PERFORM memkv.set('expired:' || g, 'v', interval '1 ms') FROM generate_series(1, 50) g;
    PERFORM pg_sleep(0.02);

    ASSERT memkv.dbsize() = (SELECT count(*) FROM written) AND
           memkv.dbsize() = (SELECT keys FROM memkv.stats()), 'dbsize';
    ASSERT NOT EXISTS (SELECT 1 FROM memkv.scan() s FULL JOIN written w ON w.k = s.key
                       WHERE s.key IS NULL OR w.k IS NULL OR s.type <> w.t
                          OR (s.ttl < 'infinity') <> w.has_ttl), 'scan: every key once, with its type and TTL';
    ASSERT (SELECT count(*) FROM memkv.scan()) = (SELECT count(*) FROM written), 'scan: no key twice';
    ASSERT (SELECT array_agg(key ORDER BY key) FROM memkv.keys()) = (SELECT array_agg(k ORDER BY k) FROM written),
           'keys';
    ASSERT (SELECT bool_and(ttl BETWEEN interval '59 minutes' AND interval '1 hour')
            FROM memkv.scan(of_type => 'string') WHERE ttl < 'infinity'), 'a TTL is the time left';
    -- by type
    ASSERT NOT EXISTS (SELECT 1 FROM unnest(ARRAY['string', 'hash', 'list', 'set', 'zset', 'ratelimit']) ty
                       WHERE (SELECT count(*) FROM memkv.scan(of_type => ty)) <>
                             (SELECT count(*) FROM written WHERE t = ty)), 'scan of one type';
    -- lim
    ASSERT (SELECT count(*) FROM memkv.scan(lim => 17)) = 17 AND (SELECT count(*) FROM memkv.scan(lim => 0)) = 0 AND
           (SELECT count(*) FROM memkv.scan('user:*', 'string', 5)) = 5 AND
           (SELECT count(*) FROM memkv.scan(lim => 1000000)) = (SELECT count(*) FROM written), 'lim';
    -- rows compose: delete by pattern, count by type
    ASSERT (SELECT count(*) FROM (SELECT memkv.del(key) FROM memkv.scan('job:*')) d) =
           (SELECT count(*) FROM written WHERE k LIKE 'job:%');
    DELETE FROM written WHERE k LIKE 'job:%';
    ASSERT memkv.dbsize() = (SELECT count(*) FROM written) AND (SELECT count(*) FROM memkv.keys('job:*')) = 0;
    ASSERT (SELECT jsonb_object_agg(type, n) FROM (SELECT type, count(*) AS n FROM memkv.scan() GROUP BY type) s) =
           (SELECT jsonb_object_agg(t, n) FROM (SELECT t, count(*) AS n FROM written GROUP BY t) w);
END $$;

-- Patterns: Valkey's globs, checked against the same pattern written as a
-- regular expression over the table.
DO $$
DECLARE
    r record;
    got text[];
    want text[];
BEGIN
    FOR r IN SELECT * FROM (VALUES
        ('*',                   '^.*$'),
        ('user:*',              '^user:.*$'),
        ('*:a',                 '^.*:a$'),
        ('user:1?',             '^user:1.$'),
        ('user:1??:a',          '^user:1..:a$'),
        ('*:1*:*',              '^.*:1.*:.*$'),
        ('[us]*:[0-9][0-9]',    '^[us].*:[0-9][0-9]$'),
        ('[^uÜ\xc3]*:7',        '^[^uÜ].*:7$'),
        ('*:b\*',               '^.*:b\*$'),
        ('*:\[x\]',             '^.*:\[x\]$'),
        ('*:[[]x]',             '^.*:\[x\]$'),
        ('*:q\?',               '^.*:q\?$'),
        ('*:q?',                '^.*:q.$'),
        ('session:[1-3]*[5-9]', '^session:[1-3].*[5-9]$'),
        ('session:[3-1]*',      '^session:[1-3].*$'),
        ('user:*:*:*',          '^user:.*:.*:.*$'),
        ('**user**',            '^.*user.*$'),
        ('*r:*1*:[ab]*',        '^.*r:.*1.*:[ab].*$'),
        ('limiter',             '^limiter$'),
        ('limite',              '^limite$'),
        ('limiter?',            '^limiter.$'),
        ('',                    '^$'),
        ('user:[12',            '^user:[12]$'),
        ('Ü*',                  '^Ü.*$')) AS t(glob, re) LOOP
        got := (SELECT coalesce(array_agg(key ORDER BY key), '{}') FROM memkv.keys(r.glob));
        want := (SELECT coalesce(array_agg(k ORDER BY k), '{}') FROM written WHERE k ~ r.re);
        ASSERT got = want, format('keys(%L): %s keys, %s match %L', r.glob, cardinality(got), cardinality(want), r.re);
        ASSERT (SELECT count(*) FROM memkv.scan(r.glob)) = cardinality(want), format('scan(%L)', r.glob);
    END LOOP;
    -- a pattern is matched on bytes, as in Valkey: ? is one byte, and Ü is two in UTF-8
    IF getdatabaseencoding() = 'UTF8' THEN
        ASSERT (SELECT count(*) FROM memkv.keys('?bung:*')) = 0 AND
               (SELECT count(*) FROM memkv.keys('??bung:*')) = (SELECT count(*) FROM written WHERE k LIKE 'Übung:%'),
               'a multibyte character is several bytes to a pattern';
    END IF;
END $$;

-- Errors, missing arguments, and what a transaction's pending writes do.
DO $$
BEGIN
    BEGIN PERFORM * FROM memkv.scan(of_type => 'stream'); ASSERT false; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN PERFORM * FROM memkv.scan(lim => -1); ASSERT false; EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN PERFORM * FROM memkv.scan(NULL); ASSERT false; EXCEPTION WHEN null_value_not_allowed THEN NULL; END;
    ASSERT (SELECT count(*) FROM memkv.keys(NULL)) = 0, 'keys is strict';
END $$;
BEGIN;
SET LOCAL memkv.transactional = on;
DO $$
BEGIN
    PERFORM memkv.set('pending', 'v'), memkv.del('limiter');
    ASSERT memkv.exists('pending') AND NOT memkv.exists('limiter');
    ASSERT (SELECT count(*) FROM memkv.keys('pending')) = 0 AND (SELECT count(*) FROM memkv.keys('limiter')) = 1,
           'scan reads the store: writes that wait for the commit are not in it';
END $$;
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT count(*) FROM memkv.keys('pending')) = 1 AND (SELECT count(*) FROM memkv.keys('limiter')) = 0;
END $$;

-- info(): the store as a whole, without a scan.
DO $$
DECLARE
    i record;
    s record;
    n bigint;
BEGIN
    PERFORM memkv.sweep();
    SELECT * INTO i FROM memkv.info();
    SELECT * INTO s FROM memkv.stats();
    ASSERT i.total_keys >= s.keys, 'total_keys counts every database';
    ASSERT i.memory_bytes = s.memory_bytes AND i.max_memory_bytes = s.max_memory_bytes AND
           i.used_bytes > 0 AND i.hits >= s.hits AND i.misses >= s.misses AND i.evicted = s.evicted,
           'info agrees with stats';
    ASSERT i.eviction_policy = current_setting('memkv.eviction_policy');
    n := i.total_keys;
    PERFORM memkv.set('info:' || g, 'v') FROM generate_series(1, 100) g;
    ASSERT (SELECT total_keys FROM memkv.info()) = n + 100, 'total_keys follows writes';
    PERFORM memkv.del('info:' || g) FROM generate_series(1, 100) g;
    ASSERT (SELECT total_keys FROM memkv.info()) = n, 'and deletes';
END $$;

SELECT memkv.flush() \gset
SELECT keys = 0 AS empty_again FROM memkv.stats();

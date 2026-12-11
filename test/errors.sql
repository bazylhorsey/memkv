-- Every error memkv raises and the SQLSTATE it carries, so clients can map them
-- to exceptions without reading messages. Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/errors.sql
-- The hash collision error (XX000) is in test/collision.sql, which needs an
-- assertion build.
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

-- Run a statement; say 'ok' or the SQLSTATE it failed with.
CREATE FUNCTION pg_temp.state(q text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
    EXECUTE q;
    RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
    RETURN SQLSTATE;
END $$;

DO $$
BEGIN
    PERFORM memkv.hset('h', 'f', 'v');
    PERFORM memkv.set('s', 'abc');
    PERFORM memkv.set('big', '9223372036854775807');
    PERFORM memkv.rate_limit('b', 3, interval '1 hour');
    PERFORM memkv.hset('hbad', 'f', 'not a number');
    PERFORM memkv.hset('hbig', 'f', '9223372036854775807');

    -- 42809 wrong_object_type: the key holds another kind of value
    ASSERT pg_temp.state($q$SELECT memkv.get('h')$q$) = '42809', 'get on a hash';
    ASSERT pg_temp.state($q$SELECT memkv.incr('h')$q$) = '42809', 'incr on a hash';
    ASSERT pg_temp.state($q$SELECT memkv.hget('s', 'f')$q$) = '42809', 'hget on a string';
    ASSERT pg_temp.state($q$SELECT memkv.hset('s', 'f', 'v')$q$) = '42809', 'hset on a string';
    ASSERT pg_temp.state($q$SELECT memkv.hlen('b')$q$) = '42809', 'hlen on a limiter';
    ASSERT pg_temp.state($q$SELECT memkv.get('b')$q$) = '42809', 'get on a limiter';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('s', 3, interval '1 hour')$q$) = '42809', 'a limiter on a string';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('h', 3, interval '1 hour')$q$) = '42809', 'a limiter on a hash';
    PERFORM memkv.set('jn', '1'::jsonb);
    ASSERT pg_temp.state($q$SELECT memkv.incr('jn')$q$) = '42809', 'incr on jsonb';
    PERFORM memkv.rpush('l', 'e'), memkv.sadd('st', 'm'), memkv.zadd('z', 'm', 1);
    ASSERT pg_temp.state($q$SELECT memkv.sadd('l', 'm')$q$) = '42809', 'sadd on a list';
    ASSERT pg_temp.state($q$SELECT memkv.lpop('st')$q$) = '42809', 'lpop on a set';
    ASSERT pg_temp.state($q$SELECT memkv.zadd('st', 'm', 1)$q$) = '42809', 'zadd on a set';
    ASSERT pg_temp.state($q$SELECT memkv.smembers('z')$q$) = '42809', 'smembers on a sorted set';
    ASSERT pg_temp.state($q$SELECT memkv.getdel('h')$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.getset('l', 'v')$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.getex('z')$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.strlen('st')$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.decr('h')$q$) = '42809', 'the string functions on other kinds';
    ASSERT pg_temp.state($q$SELECT memkv.hmget('s', ARRAY['f'])$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.hexists('l', 'f')$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.hstrlen('z', 'f')$q$) = '42809' AND
           pg_temp.state($q$SELECT * FROM memkv.hkeys('st')$q$) = '42809' AND
           pg_temp.state($q$SELECT * FROM memkv.hvals('b')$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.hset('s', ARRAY['f'], ARRAY['v'])$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.hdel('s', ARRAY['f'])$q$) = '42809', 'the hash functions on other kinds';
    ASSERT pg_temp.state($q$SELECT memkv.sadd('z', ARRAY['m'])$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.zrem('st', ARRAY['m'])$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.smismember('l', ARRAY['m'])$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.zmscore('st', ARRAY['m'])$q$) = '42809' AND
           pg_temp.state($q$SELECT * FROM memkv.spop('z')$q$) = '42809' AND
           pg_temp.state($q$SELECT * FROM memkv.zpopmax('st')$q$) = '42809' AND
           pg_temp.state($q$SELECT * FROM memkv.sunion(ARRAY['st', 'z'])$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.zremrange_by_rank('l', 0, 1)$q$) = '42809', 'sets and sorted sets';
    ASSERT pg_temp.state($q$SELECT memkv.lindex('st', 0)$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.ltrim('z', 0, 1)$q$) = '42809' AND
           pg_temp.state($q$SELECT * FROM memkv.rpop('h', 2)$q$) = '42809' AND
           pg_temp.state($q$SELECT memkv.lpush('s', ARRAY['e'])$q$) = '42809', 'the list functions on other kinds';
    -- (type, exists, del, touch, idle_time, expire_time, scan and keys take any kind)
    ASSERT pg_temp.state($q$SELECT memkv.type('h'), memkv.touch('z'), memkv.idle_time('l'), memkv.expire_time('st')$q$) = 'ok';

    -- 22004 null_value_not_allowed
    ASSERT pg_temp.state($q$SELECT memkv.set(NULL, 'v')$q$) = '22004', 'set with a null key';
    ASSERT pg_temp.state($q$SELECT memkv.set('k', NULL)$q$) = '22004', 'set with a null value';
    ASSERT pg_temp.state($q$SELECT memkv.mset(NULL, ARRAY['a'])$q$) = '22004', 'mset with null keys';
    ASSERT pg_temp.state($q$SELECT memkv.mset(ARRAY['a', NULL], ARRAY['1', '2'])$q$) = '22004', 'mset with a null key';
    ASSERT pg_temp.state($q$SELECT memkv.mget(ARRAY['a', NULL])$q$) = '22004', 'mget with a null key';
    -- every function that isn't strict, with a NULL where it can't have one
    ASSERT pg_temp.state($q$SELECT * FROM memkv.zrange(NULL, 0, 1)$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.zrange('z', NULL, 1)$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.zrange('z', 0, NULL)$q$) = '22004', 'zrange';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.zrange_by_score(NULL, 0, 1)$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.zrange_by_score('z', NULL, 1)$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.zrangebyscore('z', 0, NULL)$q$) = '22004', 'zrange_by_score';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.zrange('z', 0, 1, NULL)$q$) = 'ok' AND
           pg_temp.state($q$SELECT * FROM memkv.zrange_by_score('z', 0, 1, NULL, NULL, NULL)$q$) = 'ok',
           'a NULL option is the default';
    ASSERT pg_temp.state($q$SELECT memkv.zadd(NULL, 'm', 1)$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.zadd('z', NULL, 1)$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.zadd('z', 'm', NULL)$q$) = '22004', 'zadd';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.zpopmin(NULL)$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.zpopmax('z', NULL)$q$) = '22004', 'zpopmin and zpopmax';
    ASSERT pg_temp.state($q$SELECT memkv.getex(NULL)$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.getset(NULL, 'v')$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.getset('s', NULL)$q$) = '22004', 'getex and getset';
    ASSERT pg_temp.state($q$SELECT memkv.sintercard(NULL)$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.scan(NULL)$q$) = '22004', 'sintercard and scan';
    ASSERT pg_temp.state($q$SELECT memkv.fetch(NULL, 'SELECT 1')$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.fetch('f', NULL)$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.fetch_jsonb(NULL, 'SELECT 1')$q$) = '22004', 'fetch';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit_check(NULL, 5, interval '1 hour')$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.rate_limit_check('x', NULL, interval '1 hour')$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.rate_limit_check('x', 5, NULL)$q$) = '22004', 'rate_limit_check';
    ASSERT pg_temp.state($q$SELECT memkv.mset(ARRAY['a'], NULL::text[])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.set(NULL, '1'::jsonb)$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.set('k', NULL::bytea)$q$) = '22004', 'set and mset, every overload';
    -- NULLs inside the arrays of the functions that take several
    ASSERT pg_temp.state($q$SELECT memkv.del(ARRAY['a', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.exists(ARRAY[NULL]::text[])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.touch(ARRAY['a', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.hset('hh', ARRAY['f', NULL], ARRAY['1', '2'])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.hset('hh', ARRAY['f', 'g'], ARRAY['1', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.hdel('hh', ARRAY[NULL]::text[])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.hmget('hh', ARRAY['f', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.sadd('ss', ARRAY['m', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.srem('ss', ARRAY[NULL]::text[])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.zrem('zz', ARRAY[NULL]::text[])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.smismember('ss', ARRAY['m', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.zmscore('zz', ARRAY[NULL]::text[])$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.rpush('ll', ARRAY['e', NULL])$q$) = '22004' AND
           pg_temp.state($q$SELECT * FROM memkv.sinter(ARRAY['ss', NULL])$q$) = '22004', 'a NULL in an array';
    ASSERT NOT memkv.exists(ARRAY['hh', 'ss', 'zz', 'll']) > 0, 'and none of those wrote anything';

    -- 22023 invalid_parameter_value
    ASSERT pg_temp.state($q$SELECT memkv.set('k', 'v', nx => true, xx => true)$q$) = '22023', 'nx and xx';
    ASSERT pg_temp.state($q$SELECT memkv.set('k', 'v', interval '0 seconds')$q$) = '22023', 'a TTL of zero';
    ASSERT pg_temp.state($q$SELECT memkv.set('k', 'v', interval '-1 second')$q$) = '22023', 'a negative TTL';
    ASSERT pg_temp.state($q$SELECT memkv.setex('k', interval '-1 second', 'v')$q$) = '22023' AND
           pg_temp.state($q$SELECT memkv.getex('s', interval '0')$q$) = '22023' AND
           pg_temp.state($q$SELECT memkv.getset('s', 'v', interval '0')$q$) = '22023', 'wherever a value gets a TTL';
    -- (expire and expire_at are different: a time that has passed deletes the key, as in Valkey)
    PERFORM memkv.set('passing', 'v');
    ASSERT pg_temp.state($q$SELECT memkv.expire('passing', interval '-1 second')$q$) = 'ok' AND
           NOT memkv.exists('passing'), 'expire with a negative TTL deletes';
    ASSERT pg_temp.state($q$SELECT memkv.getex('s', interval '1 hour', persist => true)$q$) = '22023', 'ttl and persist';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.lpop('l', -1)$q$) = '22023' AND
           pg_temp.state($q$SELECT * FROM memkv.spop('st', -1)$q$) = '22023' AND
           pg_temp.state($q$SELECT * FROM memkv.zpopmin('z', -1)$q$) = '22023' AND
           pg_temp.state($q$SELECT * FROM memkv.srandmember('st', -1)$q$) = '22023', 'a negative count';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.zpopmin('z', 1, 'NaN')$q$) = '22023', 'a NaN bound';
    ASSERT pg_temp.state($q$SELECT memkv.zadd_many('z', ARRAY['m'], ARRAY[1], nx => true, xx => true)$q$) = '22023',
           'zadd_many nx and xx';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.sinter('{}')$q$) = '22023' AND
           pg_temp.state($q$SELECT memkv.sintercard(ARRAY['st'], -1)$q$) = '22023', 'no sets; a negative lim';
    ASSERT pg_temp.state($q$SELECT * FROM memkv.scan(of_type => 'stream')$q$) = '22023' AND
           pg_temp.state($q$SELECT * FROM memkv.scan(lim => -1)$q$) = '22023', 'scan of a kind there is not';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('x', 0, interval '1 hour')$q$) = '22023', 'capacity 0';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('x', 5, interval '0 seconds')$q$) = '22023', 'period 0';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('x', 5, interval '1 hour', 0)$q$) = '22023', 'cost 0';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('x', 5, interval '1 hour', 6)$q$) = '22023', 'cost over capacity';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('x', 5, interval '-infinity')$q$) = '22023', 'a period of minus infinity';
    ASSERT pg_temp.state($q$SELECT memkv.rate_limit('x', 2000000, interval '1 second')$q$) = '22023', 'more than one request per microsecond';

    -- 22P02 invalid_text_representation: the value is not an integer, or not JSON
    ASSERT pg_temp.state($q$SELECT memkv.incr('s')$q$) = '22P02', 'incr on text';
    ASSERT pg_temp.state($q$SELECT memkv.hincr('hbad', 'f')$q$) = '22P02', 'hincr on text';
    ASSERT pg_temp.state($q$SELECT memkv.get_jsonb('s')$q$) = '22P02', 'get_jsonb on text that is not JSON';
    -- an integer is what Valkey takes for one: digits, a '-' for a negative number, nothing else
    ASSERT NOT EXISTS (SELECT 1 FROM unnest(ARRAY['007', '-0', '+5', ' 9', '9 ', '1.0', '0x10', '-', '', '1e3',
                                                  '-01', '00', '9223372036854775808']) v
                       WHERE memkv.set('odd', v) AND
                             (pg_temp.state($q$SELECT memkv.incr('odd')$q$) <> '22P02' OR
                              pg_temp.state($q$SELECT memkv.decr('odd')$q$) <> '22P02' OR memkv.get('odd') <> v)),
           'values that only look like integers';
    ASSERT NOT EXISTS (SELECT 1 FROM unnest(ARRAY['007', '-0', '+5', ' 9']) v
                       WHERE memkv.hset('hodd', 'f', v) IS NULL OR
                             pg_temp.state($q$SELECT memkv.hincr('hodd', 'f')$q$) <> '22P02'),
           'and the same in a hash field';
    ASSERT NOT EXISTS (SELECT 1 FROM (VALUES ('0', 1), ('-1', 0), ('10', 11), ('-9223372036854775808', -9223372036854775807),
                                             ('9223372036854775806', 9223372036854775807)) t(v, n)
                       WHERE memkv.set('odd', v) AND memkv.incr('odd') <> n), 'and values that are';
    ASSERT memkv.del(ARRAY['odd', 'hodd']) = 2;

    -- 22021 character_not_in_repertoire: bytes that aren't text in the database's encoding
    PERFORM memkv.set('raw', '\xff00'::bytea);
    ASSERT pg_temp.state($q$SELECT memkv.get('raw')$q$) = '22021', 'get on bytea that is not text';

    -- 22003 numeric_value_out_of_range
    ASSERT pg_temp.state($q$SELECT memkv.incr('big')$q$) = '22003', 'incr overflow';
    ASSERT pg_temp.state($q$SELECT memkv.hincr('hbig', 'f')$q$) = '22003', 'hincr overflow';

    -- 2202E array_subscript_error
    ASSERT pg_temp.state($q$SELECT memkv.mset(ARRAY['a', 'b'], ARRAY['1'])$q$) = '2202E', 'mset with different lengths';
    ASSERT pg_temp.state($q$SELECT memkv.mget('{{a},{b}}'::text[])$q$) = '2202E', 'mget with a 2-D array';
    ASSERT pg_temp.state($q$SELECT memkv.hset('hh', ARRAY['f', 'g'], ARRAY['1'])$q$) = '2202E', 'hset with different lengths';
    ASSERT pg_temp.state($q$SELECT memkv.sadd('ss', '{{a},{b}}'::text[])$q$) = '2202E' AND
           pg_temp.state($q$SELECT memkv.del('{{a},{b}}'::text[])$q$) = '2202E' AND
           pg_temp.state($q$SELECT memkv.hmget('h', '{{a},{b}}'::text[])$q$) = '2202E', 'a 2-D array anywhere';

    -- 0A000 feature_not_supported: a pop with memkv.transactional on
    ASSERT pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT memkv.lpop('l')$q$) = '0A000',
           'lpop with memkv.transactional on';
    ASSERT memkv.llen('l') = 1, 'and nothing was popped';
    ASSERT pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT * FROM memkv.lpop('l', 2)$q$) = '0A000' AND
           pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT * FROM memkv.rpop('l', 2)$q$) = '0A000' AND
           pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT * FROM memkv.spop('st')$q$) = '0A000' AND
           pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT * FROM memkv.zpopmin('z')$q$) = '0A000' AND
           pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT * FROM memkv.zpopmax('z')$q$) = '0A000' AND
           pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT memkv.ltrim('l', 0, 0)$q$) = '0A000' AND
           pg_temp.state($q$SET LOCAL memkv.transactional = on; SELECT memkv.zremrange_by_rank('z', 0, 0)$q$) = '0A000',
           'the other pops, and the trims';
    ASSERT memkv.llen('l') = 1 AND memkv.scard('st') = 1 AND memkv.zcard('z') = 1, 'and they took nothing';

    -- 54000 program_limit_exceeded: an entry that could never fit in the cap
    ASSERT pg_temp.state(format($q$SELECT memkv.set('toobig', repeat('x', %s))$q$,
                                (SELECT max_memory_bytes FROM memkv.stats()) + 1)) = '54000', 'larger than the cap';

    -- and the ones that succeed say so
    ASSERT pg_temp.state($q$SELECT memkv.get('s')$q$) = 'ok';
END $$;

-- 53200 out_of_memory: the store is full and the policy won't evict
ALTER SYSTEM SET memkv.max_memory = '1MB';
ALTER SYSTEM SET memkv.eviction_policy = 'noeviction';
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
SELECT memkv.flush() \gset
DO $$
DECLARE
    i int;
BEGIN
    FOR i IN 1..5000 LOOP
        PERFORM memkv.set('k' || i, repeat('x', 1000));
    END LOOP;
    ASSERT false, 'a 1 MB store with noeviction must fill up';
EXCEPTION WHEN out_of_memory THEN
    NULL;
END $$;
SELECT memkv.flush() \gset
ALTER SYSTEM RESET memkv.max_memory;
ALTER SYSTEM RESET memkv.eviction_policy;
SELECT pg_reload_conf() \gset
SELECT pg_sleep(0.5) \gset
\c
-- (a NULL argument to flush is the default: this database's keys)
SELECT memkv.flush(NULL) \gset

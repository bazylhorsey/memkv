-- Valkey's other names for set and incr, several keys in one call, asking
-- about a key, absolute expiry, and the read-and-change functions (getdel,
-- getex, getset), straight to the store and with memkv.transactional on.
-- Every check is an ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/strings.sql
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

-- Other names
DO $$
BEGIN
    ASSERT memkv.incrby('n', 5) = 5 AND memkv.incr('n') = 6, 'incrby is incr';
    ASSERT memkv.decr('n') = 5 AND memkv.decr('n', 2) = 3 AND memkv.decrby('n', 4) = -1, 'decr';
    ASSERT memkv.decr('new') = -1, 'decr makes the counter';
    ASSERT memkv.set('min', '-9223372036854775808');
    ASSERT pg_temp.state($q$SELECT memkv.decr('min')$q$) = '22003', 'decr below the smallest bigint';
    ASSERT pg_temp.state($q$SELECT memkv.decr('n', '-9223372036854775808')$q$) = '22003',
           'an amount whose negation does not fit';
    ASSERT memkv.get('n') = '-1', 'a decr that fails changes nothing';
    ASSERT memkv.hincrby('h', 'f', 4) = 4 AND memkv.hincr('h', 'f') = 5, 'hincrby is hincr';

    ASSERT memkv.setnx('lock', 'a') AND NOT memkv.setnx('lock', 'b') AND memkv.get('lock') = 'a', 'setnx';
    ASSERT memkv.setnx('lockb', '\x00ff'::bytea) AND memkv.get_bytea('lockb') = '\x00ff', 'setnx bytea';
    ASSERT memkv.setnx('lockj', '{"a": 1}'::jsonb) AND memkv.get_jsonb('lockj') ->> 'a' = '1', 'setnx jsonb';
    PERFORM memkv.setex('tmp', interval '1 hour', 'v');
    ASSERT memkv.get('tmp') = 'v' AND memkv.ttl('tmp') BETWEEN interval '59 minutes' AND interval '1 hour', 'setex';
    PERFORM memkv.setex('tmpj', interval '1 hour', '[1]'::jsonb);
    ASSERT memkv.get_jsonb('tmpj') = '[1]' AND memkv.ttl('tmpj') < 'infinity', 'setex jsonb';
    ASSERT pg_temp.state($q$SELECT memkv.setex('tmp', interval '0', 'v')$q$) = '22023', 'setex needs a TTL';
    ASSERT memkv.unlink('tmp') AND NOT memkv.unlink('tmp'), 'unlink is del';
    PERFORM memkv.flush();
END $$;

-- Several keys
DO $$
BEGIN
    PERFORM memkv.mset(ARRAY['a', 'b', 'c'], ARRAY['1', '2', '3']);
    PERFORM memkv.hset('h', 'f', 'v');
    ASSERT memkv.exists(ARRAY['a', 'b', 'nope', 'h', 'a']) = 4, 'exists counts a key each time it is named';
    ASSERT memkv.exists('{}'::text[]) = 0 AND memkv.del('{}'::text[]) = 0, 'empty arrays';
    ASSERT memkv.del(ARRAY['a', 'nope', 'h', 'a']) = 2, 'del of several, any kind of value';
    ASSERT memkv.mget(ARRAY['a', 'b', 'c']) = ARRAY[NULL, '2', '3'];
    ASSERT memkv.unlink(ARRAY['b', 'c']) = 2 AND memkv.dbsize() = 0;
    -- an untyped literal is one key, as before
    PERFORM memkv.set('{x,y}', 'v');
    ASSERT memkv.del('{x,y}') AND NOT memkv.exists('{x,y}'), 'del of a quoted literal is the one-key del';
    ASSERT pg_temp.state($q$SELECT memkv.del(ARRAY['a', NULL])$q$) = '22004', 'a NULL key in del';
    ASSERT pg_temp.state($q$SELECT memkv.exists(ARRAY[['a'], ['b']])$q$) = '2202E', 'a 2-D array in exists';
END $$;

-- What a key holds
DO $$
BEGIN
    PERFORM memkv.set('s', 'héllo'), memkv.set('sb', '\x000102'::bytea), memkv.set('sj', '{"a":   1}'::jsonb),
            memkv.hset('h', 'f', 'v'), memkv.sadd('st', 'm'), memkv.zadd('z', 'm', 1), memkv.rpush('l', 'e'),
            memkv.rate_limit('rl', 5, interval '1 minute');
    ASSERT memkv.type('s') = 'string' AND memkv.type('sb') = 'string' AND memkv.type('sj') = 'string';
    ASSERT memkv.type('h') = 'hash' AND memkv.type('st') = 'set' AND memkv.type('z') = 'zset' AND
           memkv.type('l') = 'list' AND memkv.type('rl') = 'ratelimit', 'type of each kind';
    ASSERT memkv.type('nope') IS NULL, 'type of a missing key';
    ASSERT memkv.strlen('s') = 6 AND memkv.strlen('sb') = 3 AND memkv.strlen('nope') = 0, 'strlen is in bytes';
    ASSERT memkv.strlen('sj') = length(memkv.get('sj')), 'strlen of jsonb is of its text';
    ASSERT pg_temp.state($q$SELECT memkv.strlen('h')$q$) = '42809', 'strlen on a hash';
    PERFORM memkv.set('gone', 'v', interval '1 hour');
    ASSERT memkv.expire_at('gone', now() - interval '1 second') AND memkv.type('gone') IS NULL;
    PERFORM memkv.flush();
END $$;

-- Last use: idle_time, touch, and what does and doesn't count as a use
DO $$
BEGIN
    PERFORM memkv.set('k', 'v'), memkv.set('k2', 'v');
    PERFORM pg_sleep(0.05);
    ASSERT memkv.idle_time('k') >= interval '50 ms', 'idle since it was set';
    ASSERT memkv.idle_time('nope') IS NULL;
    PERFORM memkv.type('k'), memkv.exists('k'), memkv.ttl('k'), memkv.idle_time('k'), memkv.expire_time('k');
    ASSERT memkv.idle_time('k') >= interval '50 ms', 'type, exists, ttl, idle_time and expire_time are not uses';
    ASSERT memkv.touch('k') AND memkv.idle_time('k') < interval '40 ms', 'touch is a use';
    ASSERT NOT memkv.touch('nope') AND memkv.touch(ARRAY['k', 'k2', 'nope']) = 2, 'touch counts the keys there';
    ASSERT memkv.idle_time('k2') < interval '40 ms', 'touch of several';
    PERFORM pg_sleep(0.05);
    PERFORM memkv.get('k');
    ASSERT memkv.idle_time('k') < interval '40 ms' AND memkv.idle_time('k2') >= interval '50 ms', 'get is a use';
    PERFORM memkv.flush();
END $$;

-- Absolute expiry, and times that have passed
DO $$
DECLARE
    at timestamptz := now() + interval '1 hour';
BEGIN
    PERFORM memkv.set('k', 'v');
    ASSERT memkv.expire_time('k') = 'infinity' AND memkv.expire_time('nope') IS NULL, 'expire_time with no TTL';
    ASSERT memkv.expire_at('k', at) AND memkv.expire_time('k') = at, 'expire_at sets the time, expire_time reads it';
    ASSERT memkv.ttl('k') BETWEEN interval '59 minutes' AND interval '1 hour';
    ASSERT NOT memkv.expire_at('nope', at), 'expire_at of a missing key';
    ASSERT memkv.expire_at('k', 'infinity') AND memkv.ttl('k') = 'infinity', 'expire_at infinity takes the TTL away';
    -- a time that has passed deletes the key, as Valkey's EXPIRE and EXPIREAT do
    ASSERT memkv.expire_at('k', now() - interval '1 second') AND NOT memkv.exists('k'), 'expire_at in the past';
    PERFORM memkv.set('k', 'v');
    ASSERT memkv.expire('k', interval '0') AND NOT memkv.exists('k'), 'expire with no time left';
    PERFORM memkv.hset('k', 'f', 'v');
    ASSERT memkv.expire('k', interval '-5 seconds') AND NOT memkv.exists('k'), 'a negative TTL, on a hash';
    ASSERT NOT memkv.expire('k', interval '-5 seconds'), 'and on a missing key';
    -- set still refuses a TTL that isn't positive, as Valkey's SET does
    ASSERT pg_temp.state($q$SELECT memkv.set('k', 'v', interval '0')$q$) = '22023';
    PERFORM memkv.flush();
END $$;

-- getdel, getex, getset
DO $$
BEGIN
    ASSERT memkv.getdel('nope') IS NULL AND memkv.getex('nope') IS NULL, 'a missing key';
    ASSERT memkv.getset('k', 'one') IS NULL AND memkv.get('k') = 'one', 'getset makes the key';
    ASSERT memkv.getset('k', 'two', interval '1 hour') = 'one' AND memkv.get('k') = 'two' AND
           memkv.ttl('k') < 'infinity', 'getset returns the old value and sets a TTL';
    ASSERT memkv.getset('k', 'three') = 'two' AND memkv.ttl('k') = 'infinity', 'getset without a TTL clears it';
    ASSERT memkv.getset('k', repeat('x', 100000)) = 'three' AND memkv.strlen('k') = 100000, 'a large value';
    ASSERT length(memkv.getset('k', 'small')) = 100000 AND memkv.get('k') = 'small';

    ASSERT memkv.getex('k') = 'small' AND memkv.ttl('k') = 'infinity', 'getex alone is get';
    ASSERT memkv.getex('k', interval '1 hour') = 'small' AND
           memkv.ttl('k') BETWEEN interval '59 minutes' AND interval '1 hour', 'getex sets the TTL';
    ASSERT memkv.getex('k', persist => true) = 'small' AND memkv.ttl('k') = 'infinity', 'getex persist';
    ASSERT pg_temp.state($q$SELECT memkv.getex('k', interval '1 hour', true)$q$) = '22023', 'ttl and persist';
    ASSERT pg_temp.state($q$SELECT memkv.getex('k', interval '0')$q$) = '22023', 'getex needs a positive TTL';
    ASSERT pg_temp.state($q$SELECT memkv.getex(NULL)$q$) = '22004';
    ASSERT pg_temp.state($q$SELECT memkv.getset(NULL, 'v')$q$) = '22004' AND
           pg_temp.state($q$SELECT memkv.getset('k', NULL)$q$) = '22004';

    ASSERT memkv.getdel('k') = 'small' AND NOT memkv.exists('k') AND memkv.getdel('k') IS NULL, 'getdel takes the key';

    -- the other formats read as get reads them
    PERFORM memkv.set('j', '{"a": 1}'::jsonb), memkv.set('b', 'bytes'::bytea);
    ASSERT memkv.getex('j') = '{"a": 1}' AND memkv.getset('j', 'text now') = '{"a": 1}' AND memkv.get('j') = 'text now';
    ASSERT memkv.getdel('b') = 'bytes';
    -- bytea that isn't text: an error, and nothing changes
    PERFORM memkv.set('bad', '\xff00ff'::bytea, interval '1 hour');
    ASSERT pg_temp.state($q$SELECT memkv.getdel('bad')$q$) = '22021' AND memkv.exists('bad'), 'getdel of bytes that are not text';
    ASSERT pg_temp.state($q$SELECT memkv.getset('bad', 'v')$q$) = '22021' AND memkv.get_bytea('bad') = '\xff00ff';
    ASSERT pg_temp.state($q$SELECT memkv.getex('bad', persist => true)$q$) = '22021' AND memkv.ttl('bad') < 'infinity';
    -- another kind of value: an error, and nothing changes
    PERFORM memkv.hset('h', 'f', 'v');
    ASSERT pg_temp.state($q$SELECT memkv.getdel('h')$q$) = '42809' AND memkv.hget('h', 'f') = 'v';
    ASSERT pg_temp.state($q$SELECT memkv.getset('h', 'v')$q$) = '42809' AND memkv.type('h') = 'hash';
    ASSERT pg_temp.state($q$SELECT memkv.getex('h', interval '1 hour')$q$) = '42809' AND memkv.ttl('h') = 'infinity';
    -- an expired key is a missing one
    PERFORM memkv.set('e', 'old', interval '10 ms');
    PERFORM pg_sleep(0.03);
    ASSERT memkv.getset('e', 'new') IS NULL AND memkv.get('e') = 'new' AND memkv.ttl('e') = 'infinity';
    PERFORM memkv.set('e', 'old', interval '10 ms');
    PERFORM pg_sleep(0.03);
    ASSERT memkv.getdel('e') IS NULL AND memkv.getex('e') IS NULL;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
    PERFORM memkv.flush();
END $$;

-- With memkv.transactional on: the value is what the transaction sees, and the
-- change waits for the commit.
SELECT memkv.set('t', 'committed'), memkv.set('u', 'kept', interval '1 hour'), memkv.set('gone', 'x') \gset
BEGIN;
SET LOCAL memkv.transactional = on;
DO $$
BEGIN
    ASSERT memkv.getset('t', 'mine') = 'committed' AND memkv.get('t') = 'mine', 'getset sees and makes a pending write';
    ASSERT memkv.getdel('t') = 'mine' AND memkv.get('t') IS NULL AND memkv.type('t') IS NULL, 'getdel of a pending value';
    ASSERT memkv.getdel('t') IS NULL;
    ASSERT memkv.getex('u', persist => true) = 'kept' AND memkv.ttl('u') = 'infinity' AND
           memkv.expire_time('u') = 'infinity', 'getex persist, pending';
    ASSERT memkv.expire_at('u', now() + interval '2 hours') AND memkv.ttl('u') > interval '1 hour';
    ASSERT memkv.expire('gone', interval '0') AND NOT memkv.exists('gone') AND memkv.exists(ARRAY['gone', 'u']) = 1,
           'an expire that deletes, pending';
    ASSERT memkv.del(ARRAY['gone', 'nope']) = 0, 'already deleted in this transaction';
    ASSERT memkv.decr('cnt', 3) = -3 AND memkv.incrby('cnt', 10) = 7 AND memkv.type('cnt') = 'string' AND
           memkv.strlen('cnt') = 1;
    ASSERT memkv.setnx('nx', 'first') AND NOT memkv.setnx('nx', 'second');
    ASSERT memkv.touch('cnt') AND memkv.idle_time('cnt') IS NOT NULL AND NOT memkv.touch('gone'),
           'a key made in this transaction can be touched and asked about';
END $$;
ROLLBACK;
DO $$
BEGIN
    ASSERT memkv.get('t') = 'committed' AND memkv.ttl('u') < 'infinity' AND memkv.exists('gone') AND
           NOT memkv.exists('cnt') AND NOT memkv.exists('nx'), 'a rollback leaves nothing of the transaction behind';
END $$;

BEGIN;
SET LOCAL memkv.transactional = on;
SELECT memkv.getset('t', 'mine'), memkv.getdel('gone'), memkv.getex('u', persist => true), memkv.decr('cnt') \gset
COMMIT;
DO $$
BEGIN
    ASSERT memkv.get('t') = 'mine' AND NOT memkv.exists('gone') AND memkv.ttl('u') = 'infinity' AND
           memkv.get('cnt') = '-1', 'the commit applies them';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;

SELECT memkv.flush() \gset
SELECT keys = 0 AS empty_again FROM memkv.stats();

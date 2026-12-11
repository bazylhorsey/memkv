\echo Use "ALTER EXTENSION memkv UPDATE TO '0.3.0'" to load this file. \quit

-- 0.3.0 adds to 0.2.0 and takes nothing away. A new database gets it by way of
-- memkv--0.2.0.sql and then this file, so an updated database and a new one
-- end up the same.
--
-- Two themes: the commands and names Valkey users expect, and working well as
-- part of PostgreSQL (parallel plans, row estimates, a constant-time info()).

-- ---------------------------------------------------------------------
-- Valkey's names for what was already here
-- ---------------------------------------------------------------------

CREATE FUNCTION incrby(key text, amount bigint) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_incr' LANGUAGE C STRICT;

CREATE FUNCTION decr(key text, amount bigint DEFAULT 1) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_decr' LANGUAGE C STRICT;

CREATE FUNCTION decrby(key text, amount bigint) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_decr' LANGUAGE C STRICT;

CREATE FUNCTION hincrby(key text, field text, amount bigint) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_hincr' LANGUAGE C STRICT;

-- set(..., nx => true)
CREATE FUNCTION setnx(key text, value text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_setnx' LANGUAGE C STRICT;

CREATE FUNCTION setnx(key text, value bytea) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_setnx_bytea' LANGUAGE C STRICT;

CREATE FUNCTION setnx(key text, value jsonb) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_setnx_jsonb' LANGUAGE C STRICT;

-- set with a TTL, in Valkey's argument order
CREATE FUNCTION setex(key text, ttl interval, value text) RETURNS void
AS 'MODULE_PATHNAME', 'kv_setex' LANGUAGE C STRICT;

CREATE FUNCTION setex(key text, ttl interval, value bytea) RETURNS void
AS 'MODULE_PATHNAME', 'kv_setex_bytea' LANGUAGE C STRICT;

CREATE FUNCTION setex(key text, ttl interval, value jsonb) RETURNS void
AS 'MODULE_PATHNAME', 'kv_setex_jsonb' LANGUAGE C STRICT;

-- zrange(..., rev => true)
CREATE FUNCTION zrevrange(key text, start bigint, stop bigint,
                          OUT rank bigint, OUT member text, OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zrevrange'
LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION zrangebyscore(key text, min double precision, max double precision,
                              rev boolean DEFAULT false, lim bigint DEFAULT NULL,
                              off bigint DEFAULT 0,
                              OUT rank bigint, OUT member text,
                              OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zrange_by_score'
LANGUAGE C PARALLEL RESTRICTED;

CREATE FUNCTION zremrangebyscore(key text, min double precision, max double precision)
RETURNS bigint AS 'MODULE_PATHNAME', 'kv_zremrange_by_score' LANGUAGE C STRICT;

CREATE FUNCTION unlink(key text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_del' LANGUAGE C STRICT;

-- flush() and flush(true); like flush, for the role that installed memkv
CREATE FUNCTION flushdb() RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_flushdb' LANGUAGE C;

CREATE FUNCTION flushall() RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_flushall' LANGUAGE C;

REVOKE ALL ON FUNCTION flushdb(), flushall() FROM PUBLIC;

-- ---------------------------------------------------------------------
-- Several keys, fields, members or elements in one call
--
-- An untyped literal is text, so del('a') is still the one-key del: pass
-- ARRAY[...] or a text[] value for these.
-- ---------------------------------------------------------------------

-- How many were there.
CREATE FUNCTION del(keys text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_del_many' LANGUAGE C STRICT;

CREATE FUNCTION unlink(keys text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_del_many' LANGUAGE C STRICT;

-- How many are there; a key named twice counts twice.
CREATE FUNCTION "exists"(keys text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_exists_many' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- How many fields are new. One write to the store however many fields.
CREATE FUNCTION hset(key text, fields text[], "values" text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_hset_many' LANGUAGE C STRICT;

-- How many fields went.
CREATE FUNCTION hdel(key text, fields text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_hdel_many' LANGUAGE C STRICT;

-- How many members are new (sadd) or were there (srem, zrem).
CREATE FUNCTION sadd(key text, members text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_sadd_many' LANGUAGE C STRICT;

CREATE FUNCTION srem(key text, members text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_srem_many' LANGUAGE C STRICT;

CREATE FUNCTION zrem(key text, members text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_zrem_many' LANGUAGE C STRICT;

-- The list's length after. As in Valkey, lpush of {a,b,c} leaves c first.
CREATE FUNCTION lpush(key text, elements text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_lpush_many' LANGUAGE C STRICT;

CREATE FUNCTION rpush(key text, elements text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_rpush_many' LANGUAGE C STRICT;

-- zadd_many gets zadd's nx, xx, gt and lt.
DROP FUNCTION zadd_many(text, text[], double precision[]);

CREATE FUNCTION zadd_many(key text, members text[], scores double precision[],
                          nx boolean DEFAULT false, xx boolean DEFAULT false,
                          gt boolean DEFAULT false, lt boolean DEFAULT false)
RETURNS bigint AS 'MODULE_PATHNAME', 'kv_zadd_many' LANGUAGE C STRICT;

-- ---------------------------------------------------------------------
-- Keys: what they hold, when they expire, when they were last used
-- ---------------------------------------------------------------------

-- 'string', 'hash', 'list', 'set', 'zset', 'ratelimit'; NULL if the key is
-- missing. Asking doesn't count as a use.
CREATE FUNCTION "type"(key text) RETURNS text
AS 'MODULE_PATHNAME', 'kv_type' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- The length in bytes of what get() returns; 0 if the key is missing.
CREATE FUNCTION strlen(key text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_strlen' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- How long since the key was last used; NULL if missing. Not a use itself.
CREATE FUNCTION idle_time(key text) RETURNS interval
AS 'MODULE_PATHNAME', 'kv_idle_time' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- Marks keys as just used, which exists() deliberately doesn't. True if the
-- key is there; for an array, how many are.
CREATE FUNCTION touch(key text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_touch_one' LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION touch(keys text[]) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_touch_many' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- expire with the time given outright. A time that has passed deletes the key
-- (and from 0.3.0 so does expire() with a TTL of zero or less), as in Valkey.
CREATE FUNCTION expire_at(key text, at timestamptz) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_expire_at' LANGUAGE C STRICT;

-- When the key expires: 'infinity' with no TTL, NULL if it is missing.
CREATE FUNCTION expire_time(key text) RETURNS timestamptz
AS 'MODULE_PATHNAME', 'kv_expire_time' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- Read and change in one step
--
-- Under the key's lock, so no other session reads the value in between. With
-- memkv.transactional on, the value is what the transaction sees and the
-- change waits for the commit.
-- ---------------------------------------------------------------------

-- The value, and the key is deleted.
CREATE FUNCTION getdel(key text) RETURNS text
AS 'MODULE_PATHNAME', 'kv_getdel' LANGUAGE C STRICT;

-- The value, with its TTL set (ttl) or taken away (persist).
CREATE FUNCTION getex(key text, ttl interval DEFAULT NULL, persist boolean DEFAULT false)
RETURNS text AS 'MODULE_PATHNAME', 'kv_getex' LANGUAGE C;

-- The value the key held (NULL if none), replaced by this one.
CREATE FUNCTION getset(key text, value text, ttl interval DEFAULT NULL)
RETURNS text AS 'MODULE_PATHNAME', 'kv_getset' LANGUAGE C;

-- ---------------------------------------------------------------------
-- Hashes
-- ---------------------------------------------------------------------

CREATE FUNCTION hexists(key text, field text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_hexists' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- The field's value's length in bytes; 0 if there is none.
CREATE FUNCTION hstrlen(key text, field text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_hstrlen' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- Values in the order of the fields given, NULL where the hash has no such
-- field.
CREATE FUNCTION hmget(key text, fields text[]) RETURNS text[]
AS 'MODULE_PATHNAME', 'kv_hmget' LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION hkeys(key text, OUT field text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_hkeys' LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION hvals(key text, OUT value text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_hvals' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- Pops, and trimming
--
-- These act on the value as it is when they run: a pop has to take what it
-- returns. So like lpop and rpop they are refused with memkv.transactional on.
-- ---------------------------------------------------------------------

-- Up to count elements, in the order one pop at a time would take them.
CREATE FUNCTION lpop(key text, count bigint, OUT element text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_lpop_many' LANGUAGE C STRICT;

CREATE FUNCTION rpop(key text, count bigint, OUT element text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_rpop_many' LANGUAGE C STRICT;

-- The members with the lowest (zpopmin) or highest (zpopmax) scores, taken out
-- of the set. With max_score (min_score), only members whose score is no more
-- (no less) than it: a worker pops the jobs that are due, and no others.
CREATE FUNCTION zpopmin(key text, count bigint DEFAULT 1,
                        max_score double precision DEFAULT NULL,
                        OUT member text, OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zpopmin' LANGUAGE C;

CREATE FUNCTION zpopmax(key text, count bigint DEFAULT 1,
                        min_score double precision DEFAULT NULL,
                        OUT member text, OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zpopmax' LANGUAGE C;

-- Random members, taken out of the set.
CREATE FUNCTION spop(key text, count bigint DEFAULT 1, OUT member text)
RETURNS SETOF text AS 'MODULE_PATHNAME', 'kv_spop' LANGUAGE C STRICT;

-- Keeps only the elements at positions start..stop (as lrange counts them);
-- returns how many went. ltrim('recent', 0, 99) keeps the first hundred.
CREATE FUNCTION ltrim(key text, start bigint, stop bigint) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_ltrim' LANGUAGE C STRICT;

-- Removes the members at ranks start..stop (as zrange counts them); returns
-- how many. zremrange_by_rank('board', 0, -1001) keeps the top thousand.
CREATE FUNCTION zremrange_by_rank(key text, start bigint, stop bigint) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_zremrange_by_rank' LANGUAGE C STRICT;

CREATE FUNCTION zremrangebyrank(key text, start bigint, stop bigint) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_zremrange_by_rank' LANGUAGE C STRICT;

-- The element at a position (0-based, negative from the end); NULL if none.
CREATE FUNCTION lindex(key text, pos bigint) RETURNS text
AS 'MODULE_PATHNAME', 'kv_lindex' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- Sets and sorted sets: several members, random members, sets combined
-- ---------------------------------------------------------------------

-- In the order of the members given.
CREATE FUNCTION smismember(key text, members text[]) RETURNS boolean[]
AS 'MODULE_PATHNAME', 'kv_smismember' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- NULL for a member that isn't there.
CREATE FUNCTION zmscore(key text, members text[]) RETURNS double precision[]
AS 'MODULE_PATHNAME', 'kv_zmscore' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- Up to count different members chosen at random, left where they are.
CREATE FUNCTION srandmember(key text, count bigint DEFAULT 1, OUT member text)
RETURNS SETOF text AS 'MODULE_PATHNAME', 'kv_srandmember'
LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION zrandmember(key text, count bigint DEFAULT 1,
                            OUT member text, OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zrandmember'
LANGUAGE C STRICT PARALLEL RESTRICTED;

-- The members every set has (sinter), any set has (sunion), or the first set
-- has and no other (sdiff), in bytewise order. Each set is read under its own
-- lock, one after another: not a snapshot of all of them at one moment.
CREATE FUNCTION sinter(keys text[], OUT member text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_sinter' LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION sunion(keys text[], OUT member text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_sunion' LANGUAGE C STRICT PARALLEL RESTRICTED;

CREATE FUNCTION sdiff(keys text[], OUT member text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_sdiff' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- How many members sinter would return, at most lim.
CREATE FUNCTION sintercard(keys text[], lim bigint DEFAULT NULL) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_sintercard' LANGUAGE C PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- Listing keys
-- ---------------------------------------------------------------------

-- The session's scope's keys that match a Valkey glob pattern (* ? [a-c] \),
-- of one kind if of_type is given, at most lim of them; ttl is 'infinity' for
-- a key with none. Rows, so they filter, join and aggregate:
--     SELECT count(memkv.del(key)) FROM memkv.scan('user:42:*');
-- Not a snapshot, and a transaction's writes that wait for the commit aren't
-- in it.
CREATE FUNCTION scan(pattern text DEFAULT '*', of_type text DEFAULT NULL,
                     lim bigint DEFAULT NULL,
                     OUT key text, OUT "type" text, OUT ttl interval)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_scan'
LANGUAGE C PARALLEL RESTRICTED;

CREATE FUNCTION keys(pattern text DEFAULT '*', OUT key text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_keys' LANGUAGE C STRICT PARALLEL RESTRICTED;

-- How many keys the session's scope has. Scans the index.
CREATE FUNCTION dbsize() RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_dbsize' LANGUAGE C PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- info(): stats() for polling
--
-- Constant time: no scan. total_keys is every database's entries together,
-- expired ones not yet swept included; the rest is as in stats().
-- ---------------------------------------------------------------------

CREATE FUNCTION info(OUT total_keys bigint,
                     OUT memory_bytes bigint, OUT used_bytes bigint,
                     OUT max_memory_bytes bigint,
                     OUT hits bigint, OUT misses bigint,
                     OUT evicted bigint, OUT expired bigint,
                     OUT worker_pid integer, OUT eviction_policy text)
AS 'MODULE_PATHNAME', 'kv_info' LANGUAGE C PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- Parallel plans
--
-- A function with no marking is PARALLEL UNSAFE, and one unsafe call anywhere
-- in a query keeps the whole query from using parallel workers. The reads are
-- RESTRICTED: they run in the leader, where the transaction's own pending
-- writes are, and the rest of the query can go parallel around them.
-- ---------------------------------------------------------------------

ALTER FUNCTION get(text) PARALLEL RESTRICTED;
ALTER FUNCTION get_bytea(text) PARALLEL RESTRICTED;
ALTER FUNCTION get_jsonb(text) PARALLEL RESTRICTED;
ALTER FUNCTION mget(text[]) PARALLEL RESTRICTED;
ALTER FUNCTION mget_rows(text[]) PARALLEL RESTRICTED;
ALTER FUNCTION "exists"(text) PARALLEL RESTRICTED;
ALTER FUNCTION ttl(text) PARALLEL RESTRICTED;
ALTER FUNCTION hget(text, text) PARALLEL RESTRICTED;
ALTER FUNCTION hlen(text) PARALLEL RESTRICTED;
ALTER FUNCTION hgetall(text) PARALLEL RESTRICTED;
ALTER FUNCTION zscore(text, text) PARALLEL RESTRICTED;
ALTER FUNCTION zrank(text, text) PARALLEL RESTRICTED;
ALTER FUNCTION zrevrank(text, text) PARALLEL RESTRICTED;
ALTER FUNCTION zcard(text) PARALLEL RESTRICTED;
ALTER FUNCTION zcount(text, double precision, double precision) PARALLEL RESTRICTED;
ALTER FUNCTION zrange(text, bigint, bigint, boolean) PARALLEL RESTRICTED;
ALTER FUNCTION zrange_by_score(text, double precision, double precision, boolean, bigint, bigint)
    PARALLEL RESTRICTED;
ALTER FUNCTION sismember(text, text) PARALLEL RESTRICTED;
ALTER FUNCTION scard(text) PARALLEL RESTRICTED;
ALTER FUNCTION smembers(text) PARALLEL RESTRICTED;
ALTER FUNCTION llen(text) PARALLEL RESTRICTED;
ALTER FUNCTION lrange(text, bigint, bigint) PARALLEL RESTRICTED;
ALTER FUNCTION stats() PARALLEL RESTRICTED;

-- ---------------------------------------------------------------------
-- Row estimates
--
-- A set-returning function is planned as returning 1000 rows unless it says
-- otherwise. These say: from their arguments where those are constants
-- (zrange(key, 0, 9) is ten rows), and from the size the key has when the
-- query is planned.
-- ---------------------------------------------------------------------

CREATE FUNCTION srf_support(internal) RETURNS internal
AS 'MODULE_PATHNAME', 'kv_srf_support' LANGUAGE C STRICT;

ALTER FUNCTION zrange(text, bigint, bigint, boolean) SUPPORT srf_support;
ALTER FUNCTION zrevrange(text, bigint, bigint) SUPPORT srf_support;
ALTER FUNCTION zrange_by_score(text, double precision, double precision, boolean, bigint, bigint)
    SUPPORT srf_support;
ALTER FUNCTION zrangebyscore(text, double precision, double precision, boolean, bigint, bigint)
    SUPPORT srf_support;
ALTER FUNCTION lrange(text, bigint, bigint) SUPPORT srf_support;
ALTER FUNCTION smembers(text) SUPPORT srf_support;
ALTER FUNCTION hgetall(text) SUPPORT srf_support;
ALTER FUNCTION hkeys(text) SUPPORT srf_support;
ALTER FUNCTION hvals(text) SUPPORT srf_support;
ALTER FUNCTION mget_rows(text[]) SUPPORT srf_support;
ALTER FUNCTION lpop(text, bigint) SUPPORT srf_support;
ALTER FUNCTION rpop(text, bigint) SUPPORT srf_support;
ALTER FUNCTION zpopmin(text, bigint, double precision) SUPPORT srf_support;
ALTER FUNCTION zpopmax(text, bigint, double precision) SUPPORT srf_support;
ALTER FUNCTION spop(text, bigint) SUPPORT srf_support;
ALTER FUNCTION srandmember(text, bigint) SUPPORT srf_support;
ALTER FUNCTION zrandmember(text, bigint) SUPPORT srf_support;

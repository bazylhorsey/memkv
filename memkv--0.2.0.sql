\echo Use "CREATE EXTENSION memkv" to load this file. \quit

-- Everything lives in the memkv schema. Using it takes USAGE on that schema,
-- which PostgreSQL gives nobody by default. The two functions that read or
-- empty the whole store, flush() and verify(), can only be run by the role that
-- installed the extension; GRANT EXECUTE on them to allow others.

-- Strings and keys
--
-- A value is text, bytea or jsonb, and remembers which. get() returns text (a
-- bytea value must be valid in the database encoding; jsonb is printed),
-- get_bytea() bytes, get_jsonb() jsonb (text is parsed). jsonb is kept in its
-- binary form, so get_jsonb() of a jsonb value doesn't parse anything.

-- Returns false when nx/xx stopped the write.
CREATE FUNCTION set(key text, value text, ttl interval DEFAULT NULL,
                    nx boolean DEFAULT false, xx boolean DEFAULT false)
RETURNS boolean AS 'MODULE_PATHNAME', 'kv_set' LANGUAGE C;

CREATE FUNCTION set(key text, value bytea, ttl interval DEFAULT NULL,
                    nx boolean DEFAULT false, xx boolean DEFAULT false)
RETURNS boolean AS 'MODULE_PATHNAME', 'kv_set_bytea' LANGUAGE C;

CREATE FUNCTION set(key text, value jsonb, ttl interval DEFAULT NULL,
                    nx boolean DEFAULT false, xx boolean DEFAULT false)
RETURNS boolean AS 'MODULE_PATHNAME', 'kv_set_jsonb' LANGUAGE C;

CREATE FUNCTION get(key text) RETURNS text
AS 'MODULE_PATHNAME', 'kv_get' LANGUAGE C STRICT;

CREATE FUNCTION get_bytea(key text) RETURNS bytea
AS 'MODULE_PATHNAME', 'kv_get_bytea' LANGUAGE C STRICT;

CREATE FUNCTION get_jsonb(key text) RETURNS jsonb
AS 'MODULE_PATHNAME', 'kv_get_jsonb' LANGUAGE C STRICT;

CREATE FUNCTION del(key text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_del' LANGUAGE C STRICT;

CREATE FUNCTION "exists"(key text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_exists' LANGUAGE C STRICT;

CREATE FUNCTION incr(key text, amount bigint DEFAULT 1) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_incr' LANGUAGE C STRICT;

CREATE FUNCTION expire(key text, ttl interval) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_expire' LANGUAGE C STRICT;

-- 'infinity' when the key has no TTL, NULL when it doesn't exist.
CREATE FUNCTION ttl(key text) RETURNS interval
AS 'MODULE_PATHNAME', 'kv_ttl' LANGUAGE C STRICT;

CREATE FUNCTION persist(key text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_persist' LANGUAGE C STRICT;

CREATE FUNCTION mget(keys text[]) RETURNS text[]
AS 'MODULE_PATHNAME', 'kv_mget' LANGUAGE C STRICT;

CREATE FUNCTION mset(keys text[], "values" text[], ttl interval DEFAULT NULL)
RETURNS void AS 'MODULE_PATHNAME', 'kv_mset' LANGUAGE C;

CREATE FUNCTION mset(keys text[], "values" bytea[], ttl interval DEFAULT NULL)
RETURNS void AS 'MODULE_PATHNAME', 'kv_mset_bytea' LANGUAGE C;

CREATE FUNCTION mset(keys text[], "values" jsonb[], ttl interval DEFAULT NULL)
RETURNS void AS 'MODULE_PATHNAME', 'kv_mset_jsonb' LANGUAGE C;

-- mget as rows, one per key in the order given (NULL where mget has one), for
-- joining to tables.
CREATE FUNCTION mget_rows(keys text[], OUT key text, OUT value text)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_mget_rows' LANGUAGE C STRICT;

-- Get, or compute and keep: if the key is missing, run the query (args are its
-- $1, $2, ... as text), store the first column of its first row with the TTL,
-- and return it. One session computes a missing key at a time; the others wait
-- for it, cancellably. A query that finds nothing stores nothing.
CREATE FUNCTION "fetch"(key text, query text, ttl interval DEFAULT NULL,
                        args text[] DEFAULT '{}')
RETURNS text AS 'MODULE_PATHNAME', 'kv_fetch' LANGUAGE C;

CREATE FUNCTION fetch_jsonb(key text, query text, ttl interval DEFAULT NULL,
                            args text[] DEFAULT '{}')
RETURNS jsonb AS 'MODULE_PATHNAME', 'kv_fetch_jsonb' LANGUAGE C;

-- Hashes

-- Returns true when the field is new.
CREATE FUNCTION hset(key text, field text, value text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_hset' LANGUAGE C STRICT;

CREATE FUNCTION hget(key text, field text) RETURNS text
AS 'MODULE_PATHNAME', 'kv_hget' LANGUAGE C STRICT;

CREATE FUNCTION hdel(key text, field text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_hdel' LANGUAGE C STRICT;

CREATE FUNCTION hlen(key text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_hlen' LANGUAGE C STRICT;

CREATE FUNCTION hincr(key text, field text, amount bigint DEFAULT 1)
RETURNS bigint AS 'MODULE_PATHNAME', 'kv_hincr' LANGUAGE C STRICT;

CREATE FUNCTION hgetall(key text, OUT field text, OUT value text)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_hgetall' LANGUAGE C STRICT;

-- Sorted sets: members with float8 scores, in score order (members break ties,
-- bytewise). Ranks are 0-based. The functions that return members return rows
-- of (rank, member, score), to join to tables.

-- true if the member is new. nx: only add new members; xx: only update
-- existing ones; gt / lt: only raise / lower a member's score.
CREATE FUNCTION zadd(key text, member text, score double precision,
                     nx boolean DEFAULT false, xx boolean DEFAULT false,
                     gt boolean DEFAULT false, lt boolean DEFAULT false)
RETURNS boolean AS 'MODULE_PATHNAME', 'kv_zadd' LANGUAGE C;

-- Several members at once; returns how many are new. (A name of its own: as an
-- overload of zadd, a call with a quoted score would be ambiguous.)
CREATE FUNCTION zadd_many(key text, members text[], scores double precision[])
RETURNS bigint AS 'MODULE_PATHNAME', 'kv_zadd_many' LANGUAGE C STRICT;

-- The new score.
CREATE FUNCTION zincrby(key text, member text, increment double precision)
RETURNS double precision AS 'MODULE_PATHNAME', 'kv_zincrby' LANGUAGE C STRICT;

CREATE FUNCTION zrem(key text, member text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_zrem' LANGUAGE C STRICT;

CREATE FUNCTION zscore(key text, member text) RETURNS double precision
AS 'MODULE_PATHNAME', 'kv_zscore' LANGUAGE C STRICT;

-- 0 is the lowest score (zrank) or the highest (zrevrank).
CREATE FUNCTION zrank(key text, member text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_zrank' LANGUAGE C STRICT;

CREATE FUNCTION zrevrank(key text, member text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_zrevrank' LANGUAGE C STRICT;

CREATE FUNCTION zcard(key text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_zcard' LANGUAGE C STRICT;

-- Members with min <= score <= max.
CREATE FUNCTION zcount(key text, min double precision, max double precision)
RETURNS bigint AS 'MODULE_PATHNAME', 'kv_zcount' LANGUAGE C STRICT;

-- By rank, both ends included; negative ranks count from the end (-1 is the
-- last). rev: from the highest score.
CREATE FUNCTION zrange(key text, start bigint, stop bigint, rev boolean DEFAULT false,
                       OUT rank bigint, OUT member text, OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zrange' LANGUAGE C;

-- By score, min <= score <= max, skipping off and returning at most lim.
CREATE FUNCTION zrange_by_score(key text, min double precision, max double precision,
                                rev boolean DEFAULT false, lim bigint DEFAULT NULL,
                                off bigint DEFAULT 0,
                                OUT rank bigint, OUT member text,
                                OUT score double precision)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_zrange_by_score' LANGUAGE C;

-- Removes members with min <= score <= max; returns how many.
CREATE FUNCTION zremrange_by_score(key text, min double precision, max double precision)
RETURNS bigint AS 'MODULE_PATHNAME', 'kv_zremrange_by_score' LANGUAGE C STRICT;

-- Sets: members without scores. smembers() returns them in bytewise order.

-- true if the member is new.
CREATE FUNCTION sadd(key text, member text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_sadd' LANGUAGE C STRICT;

-- true if the member was there.
CREATE FUNCTION srem(key text, member text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_srem' LANGUAGE C STRICT;

CREATE FUNCTION sismember(key text, member text) RETURNS boolean
AS 'MODULE_PATHNAME', 'kv_sismember' LANGUAGE C STRICT;

CREATE FUNCTION scard(key text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_scard' LANGUAGE C STRICT;

CREATE FUNCTION smembers(key text, OUT member text) RETURNS SETOF text
AS 'MODULE_PATHNAME', 'kv_smembers' LANGUAGE C STRICT;

-- Lists: elements in order, pushed and popped at either end.

-- The list's length after.
CREATE FUNCTION lpush(key text, element text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_lpush' LANGUAGE C STRICT;

CREATE FUNCTION rpush(key text, element text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_rpush' LANGUAGE C STRICT;

-- The element taken, or NULL if the list is empty. A pop takes its element
-- when it runs, so it is refused with memkv.transactional on.
CREATE FUNCTION lpop(key text) RETURNS text
AS 'MODULE_PATHNAME', 'kv_lpop' LANGUAGE C STRICT;

CREATE FUNCTION rpop(key text) RETURNS text
AS 'MODULE_PATHNAME', 'kv_rpop' LANGUAGE C STRICT;

CREATE FUNCTION llen(key text) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_llen' LANGUAGE C STRICT;

-- By position, 0-based, both ends included; negative positions count from the
-- end (-1 is the last).
CREATE FUNCTION lrange(key text, start bigint, stop bigint,
                       OUT pos bigint, OUT element text)
RETURNS SETOF record AS 'MODULE_PATHNAME', 'kv_lrange' LANGUAGE C STRICT;

-- Rate limiting: capacity requests per period, refilling smoothly (GCRA).
-- cost is how many requests one call counts for.

-- true when allowed
CREATE FUNCTION rate_limit(key text, capacity bigint, period interval,
                           cost bigint DEFAULT 1)
RETURNS boolean AS 'MODULE_PATHNAME', 'kv_rate_limit' LANGUAGE C STRICT;

-- Everything needed for Retry-After and X-RateLimit-* headers.
CREATE FUNCTION rate_limit_info(key text, capacity bigint, period interval,
                                cost bigint DEFAULT 1,
                                OUT allowed boolean, OUT remaining bigint,
                                OUT retry_after_ms bigint,
                                OUT reset_after_ms bigint)
AS 'MODULE_PATHNAME', 'kv_rate_limit_info' LANGUAGE C STRICT;

-- The same check as an error instead of false, for triggers and row-level
-- security policies. sqlstate is the error's SQLSTATE: 'PT429' makes PostgREST
-- answer HTTP 429. Not strict: a NULL argument is an error, not a pass.
CREATE FUNCTION rate_limit_check(key text, capacity bigint, period interval,
                                 cost bigint DEFAULT 1, sqlstate text DEFAULT 'P0001')
RETURNS void AS 'MODULE_PATHNAME', 'kv_rate_limit_check' LANGUAGE C;

-- Maintenance
--
-- Keys belong to the database that wrote them (memkv.scope = database, the
-- default), or to the whole server (memkv.scope = server). flush() and the key
-- counts in stats() are about the session's scope; sweep(), memory and the
-- counters are about the whole store.

-- Drops expired keys now, in every database; returns how many.
CREATE FUNCTION sweep() RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_sweep' LANGUAGE C;

-- Deletes the session's scope's keys; with all_databases (superusers only),
-- every key in the store.
CREATE FUNCTION flush(all_databases boolean DEFAULT false) RETURNS bigint
AS 'MODULE_PATHNAME', 'kv_flush' LANGUAGE C;

-- memory_bytes is what the store's shared memory segments hold, used_bytes how
-- much of that keys, values and the index take. worker_pid is the background
-- worker's process, NULL when none is running.
CREATE FUNCTION stats(OUT keys bigint, OUT keys_with_ttl bigint,
                      OUT memory_bytes bigint, OUT used_bytes bigint,
                      OUT max_memory_bytes bigint,
                      OUT hits bigint, OUT misses bigint,
                      OUT evicted bigint, OUT expired bigint,
                      OUT worker_pid integer)
AS 'MODULE_PATHNAME', 'kv_stats' LANGUAGE C;

-- One row per inconsistency, none when the store is sound. Run it while
-- nothing is writing: it compares entries with each other.
CREATE FUNCTION verify() RETURNS TABLE (key text, problem text)
AS 'MODULE_PATHNAME', 'kv_verify' LANGUAGE C;

REVOKE ALL ON FUNCTION flush(boolean), verify() FROM PUBLIC;

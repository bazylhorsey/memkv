# memkv

A key-value store inside PostgreSQL: strings, counters, hashes, sorted sets, sets, lists, TTLs, LRU eviction
and rate limiting, kept in shared memory and used from SQL. It runs on PostgreSQL 17, 18 and 19, without
`shared_preload_libraries` or a restart: the store is made on first use.

memkv is built around **one connection, one transaction**. Your application already talks to PostgreSQL; with
memkv the cache, the counters, the leaderboard and the rate limits are there too, and they change in the same
transaction as the rows they describe:

- **They commit together.** With `memkv.transactional` on, a write takes effect when the transaction commits,
  and not at all if it rolls back: no cache entry for an update that never happened, no count for an order
  that failed, no job queued for a row that isn't there.
- **They compose with SQL.** Functions that return several things return rows, so a leaderboard joins to the
  players table and a set filters a query.
- **They work where your rules are.** Count rows in a trigger, refuse the eleventh order of a minute in a
  trigger, limit reads in a row-level security policy: every client and service goes through them.

It is not a faster Valkey, and it doesn't try to cover all of one: see [What it doesn't do](#what-it-doesnt-do).
What it does have, it has under Valkey's names and with Valkey's behaviour, as far as SQL allows: see
[Coming from Redis or Valkey](#coming-from-redis-or-valkey).

## Try it

With Docker, on the official PostgreSQL image (19 by default; `--build-arg PG_MAJOR=17` or `18` for those):

```sh
docker build -t memkv .
docker run -d --name memkv --shm-size=256m -e POSTGRES_PASSWORD=postgres -p 5432:5432 memkv
psql -h localhost -U postgres -c "CREATE EXTENSION memkv" \
     -c "SELECT memkv.set('hello', 'world'), memkv.get('hello')"
```

From source, with the server dev package of your PostgreSQL (for example `postgresql-server-dev-19`):

```sh
make && sudo make install
```

```sql
CREATE EXTENSION memkv;

SELECT memkv.set('session:42', '{"user": 1}', interval '30 minutes');
SELECT memkv.get('session:42');         -- '{"user": 1}'
SELECT memkv.ttl('session:42');         -- time left
SELECT memkv.incr('views:post:7');      -- 1, 2, 3 …
SELECT memkv.hset('user:1', 'name', 'Ada');
SELECT memkv.hgetall('user:1');

-- 100 requests a minute per API key, refilling smoothly
SELECT memkv.rate_limit('api:' || api_key, 100, interval '1 minute');       -- true / false
```

Everything lives in the `memkv` schema. Use it as `memkv.get(...)`, or put the schema on your `search_path`. A
background worker, started on first use, drops expired keys and evicts ahead of writes; no pg_cron job needed.

## One connection, one transaction

### A row and its cache entry, changed together

Writing to a database and to a separate cache can't be one commit: a rollback, a crash or a lost connection
between the two leaves the cache holding a value the database never committed, or an old one. With memkv
there is one commit:

```sql
BEGIN;
SET LOCAL memkv.transactional = on;
UPDATE users SET name = 'Ada Lovelace' WHERE id = 1;
SELECT memkv.set('user:1', row_to_json(u)::text, interval '1 hour') FROM users u WHERE id = 1;
COMMIT;      -- the cache entry changes as the row does; after a ROLLBACK neither has

-- readers: the cached row, or (on a miss) the query's result, kept for an hour
SELECT memkv.fetch('user:' || $1, 'SELECT row_to_json(u)::text FROM users u WHERE id = $1::int',
                   interval '1 hour', args => ARRAY[$1::text]);
```

memkv applies a transaction's writes as it commits, so no session sees them before the commit, and none ever
does after a rollback. `fetch` computes a missing key in one session at a time while the others wait, so an
expiring popular key doesn't send every reader to the database. See [Transactional writes](#transactional-writes)
and [Get or compute](#get-or-compute).

### A leaderboard joined to your tables

```sql
-- points as they come in (or from a trigger on the scores table)
SELECT memkv.zincrby('board', player_id::text, points) FROM new_scores;

-- the top ten, with names from the players table
SELECT z.rank + 1 AS place, p.name, z.score
FROM memkv.zrange('board', 0, 9, rev => true) AS z
JOIN players p ON p.id = z.member::int
ORDER BY z.rank;
```

A rank is O(log n) (`memkv.zrevrank('board', '42')`), and the members come back as rows, so they join, filter
and aggregate like a table. See [Sorted sets](#sorted-sets).

### A rate limit in a trigger

```sql
CREATE FUNCTION limit_orders() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    PERFORM memkv.rate_limit_check('orders:' || NEW.customer_id, 10, interval '1 minute',
                                   sqlstate => 'PT429');
    RETURN NEW;
END $$;
CREATE TRIGGER limit_orders BEFORE INSERT ON orders FOR EACH ROW EXECUTE FUNCTION limit_orders();
```

```
INSERT INTO orders (customer_id) VALUES (7);   -- the eleventh in a minute:
ERROR:  rate limit exceeded
DETAIL:  Try again in 5400 ms.
```

Every insert is limited, whichever client or service makes it. Through PostgREST, the `PT429` SQLSTATE
answers HTTP 429. The same works in a row-level security policy, and counters in triggers count only the rows
that commit: see [In triggers and row-level security](#in-triggers-and-row-level-security).

## What it doesn't do

- **No persistence and no replication.** The data is in shared memory: it is gone when PostgreSQL restarts or
  crashes, and it isn't replicated. (A replica has a store of its own: see [Replicas](#replicas).) Keep in
  memkv what you can rebuild: caches, counters you can recount, limits, derived state.
- **No streams, pub/sub, Lua scripting, RESP wire protocol, or clustering.** memkv is reached through SQL only,
  on one server, within one server's memory (`memkv.max_memory`). For notifications PostgreSQL has
  `LISTEN`/`NOTIFY`.
- **No blocking or acknowledged queues.** There is no `BLPOP`, and a popped element is gone even if the
  worker's transaction rolls back.
- **Not Valkey's ceiling.** Each call is a SQL function call over a PostgreSQL connection. One call at a time
  per client, memkv keeps up with a Valkey on default settings, and with both sides sending sixteen at a time
  in a pipeline it stays within a factor of two (see [Benchmarks](#benchmarks) and [Batching](#batching)). With
  longer pipelines, and with I/O threads, Valkey goes further. What memkv saves is the second server and
  keeping the two consistent.
- **Not on most managed PostgreSQL**, which doesn't let you install C extensions.

## Functions

| Function | Valkey | Notes |
|---|---|---|
| `set(key, value, ttl => NULL, nx => false, xx => false)` | SET [EX] [NX\|XX] | `value` is text, bytea or jsonb. Returns false when `nx`/`xx` stopped the write. Replaces any value, including a hash. |
| `setnx(key, value)`, `setex(key, ttl, value)` | SETNX, SETEX | `set` with `nx`, and `set` with a TTL in Valkey's argument order. |
| `get(key)` | GET | Text. NULL if missing. Errors on a hash. |
| `get_bytea(key)`, `get_jsonb(key)` | GET | The value as bytea or jsonb. See Values. |
| `getset(key, value, ttl => NULL)` | SET ... GET, GETSET | Stores the value and returns what the key held before (NULL if nothing). See Read and change in one step. |
| `getdel(key)` | GETDEL | The value, and the key is deleted. |
| `getex(key, ttl => NULL, persist => false)` | GETEX | The value, with its TTL set to `ttl` or, with `persist`, taken away. |
| `strlen(key)` | STRLEN | The length in bytes of what `get` returns. 0 if missing. |
| `mget(keys text[])` | MGET | Array of values in key order, NULL for missing keys or hashes. |
| `mget_rows(keys text[])` | MGET | The same as rows of `(key, value)`, one per key in order, for joining to tables. |
| `fetch(key, query, ttl => NULL, args => '{}')` | | Get, or run `query` and keep its result. See Get or compute. |
| `fetch_jsonb(key, query, ttl => NULL, args => '{}')` | | The same, as jsonb. |
| `mset(keys text[], values text[] / bytea[] / jsonb[], ttl => NULL)` | MSET, MSETEX | Writes pairs one at a time, so not atomic like Valkey's. |
| `del(key)`, `del(keys text[])` | DEL | True if the key was there; for an array, how many were. Also as `unlink`. |
| `exists(key)`, `exists(keys text[])` | EXISTS | Doesn't count as a use for LRU. For an array, how many are there (a key named twice counts twice). |
| `touch(key)`, `touch(keys text[])` | TOUCH | Counts the keys as just used, which `exists` doesn't. True if the key is there; for an array, how many are. |
| `type(key)` | TYPE | `string`, `hash`, `list`, `set`, `zset`, or `ratelimit` for a limiter. NULL if missing. Not a use. |
| `idle_time(key)` | OBJECT IDLETIME | How long since the key was last used. NULL if missing. Not a use. |
| `incr(key, amount => 1)`, `incrby(key, amount)` | INCR, INCRBY | Keeps an existing TTL. |
| `decr(key, amount => 1)`, `decrby(key, amount)` | DECR, DECRBY | |
| `expire(key, ttl)`, `expire_at(key, timestamptz)` | EXPIRE, EXPIREAT | True if the key is there. A TTL of zero or less, or a time that has passed, deletes the key. |
| `ttl(key)`, `expire_time(key)` | TTL, EXPIRETIME | The interval left, or the time itself; `'infinity'` with no TTL, NULL if missing. |
| `persist(key)` | PERSIST | True if a TTL was removed. |
| `hset(key, field, value)` | HSET | True if the field is new. Creates the key. |
| `hset(key, fields text[], values text[])` | HSET, HMSET | How many fields are new. One write to the store, however many fields. |
| `hget(key, field)`, `hmget(key, fields text[])` | HGET, HMGET | `hmget` returns an array in field order, NULL where the hash has no such field. |
| `hexists(key, field)`, `hstrlen(key, field)` | HEXISTS, HSTRLEN | `hstrlen` is in bytes, 0 for a missing field. Neither counts as a use. |
| `hdel(key, field)`, `hdel(key, fields text[])` | HDEL | True if the field was there; for an array, how many were. Deletes the key when its last field goes. |
| `hlen(key)` | HLEN | |
| `hincr(key, field, amount => 1)`, `hincrby(key, field, amount)` | HINCRBY | |
| `hgetall(key)`, `hkeys(key)`, `hvals(key)` | HGETALL, HKEYS, HVALS | Rows of `(field, value)`, of `field`, of `value`. |
| `zadd(key, member, score, nx, xx, gt, lt)` | ZADD | True if the member is new. See Sorted sets. |
| `zadd_many(key, members text[], scores float8[], nx, xx, gt, lt)` | ZADD | Several at once; how many are new. |
| `zincrby(key, member, increment)` | ZINCRBY | The new score. |
| `zrem(key, member)`, `zrem(key, members text[])` | ZREM | True if it was there; for an array, how many were. The last member takes the key with it. |
| `zscore(key, member)`, `zmscore(key, members text[])` | ZSCORE, ZMSCORE | NULL if not a member; for an array, scores in member order. |
| `zrank(key, member)`, `zrevrank(key, member)` | ZRANK, ZREVRANK | 0-based, lowest (or highest) score first. O(log n). |
| `zcard(key)`, `zcount(key, min, max)` | ZCARD, ZCOUNT | `zcount` is O(log n). |
| `zrange(key, start, stop, rev => false)`, `zrevrange(key, start, stop)` | ZRANGE, ZREVRANGE | Rows of `(rank, member, score)` by rank; negative ranks count from the end. |
| `zrange_by_score(key, min, max, rev, lim, off)` | ZRANGE BYSCORE, ZRANGEBYSCORE | The same by score, with LIMIT-style `lim` and `off`. Also as `zrangebyscore`. |
| `zremrange_by_score(key, min, max)` | ZREMRANGEBYSCORE | How many went. Also as `zremrangebyscore`. |
| `zremrange_by_rank(key, start, stop)` | ZREMRANGEBYRANK | How many went. `zremrange_by_rank('board', 0, -1001)` keeps the top thousand. Also as `zremrangebyrank`. |
| `zpopmin(key, count => 1, max_score => NULL)`, `zpopmax(key, count => 1, min_score => NULL)` | ZPOPMIN, ZPOPMAX | Rows of `(member, score)`, lowest (or highest) first, taken out of the set. With the bound, only members within it. |
| `zrandmember(key, count => 1)` | ZRANDMEMBER | Rows of `(member, score)`: up to `count` different members, at random. |
| `sadd(key, member)`, `srem(key, member)` | SADD, SREM | True if added, or removed. The last member takes the key with it. See Sets and lists. |
| `sadd(key, members text[])`, `srem(key, members text[])` | SADD, SREM | How many were added, or removed. |
| `sismember(key, member)`, `smismember(key, members text[])`, `scard(key)` | SISMEMBER, SMISMEMBER, SCARD | `smismember` returns a boolean array in member order. |
| `smembers(key)` | SMEMBERS | Rows of `member`, in bytewise order. |
| `srandmember(key, count => 1)`, `spop(key, count => 1)` | SRANDMEMBER, SPOP | Rows of `member`: up to `count` different members at random, left in the set or taken out of it. |
| `sinter(keys text[])`, `sunion(keys text[])`, `sdiff(keys text[])` | SINTER, SUNION, SDIFF | Rows of `member`, in bytewise order. |
| `sintercard(keys text[], lim => NULL)` | SINTERCARD | How many members `sinter` would return, at most `lim`. |
| `lpush(key, element)`, `rpush(key, element)` | LPUSH, RPUSH | The list's length after. |
| `lpush(key, elements text[])`, `rpush(key, elements text[])` | LPUSH, RPUSH | The same for several. As in Valkey, `lpush` of `{a,b,c}` leaves `c` first. |
| `lpop(key)`, `rpop(key)` | LPOP, RPOP | The element taken; NULL if the list is empty. The last takes the key with it. |
| `lpop(key, count)`, `rpop(key, count)` | LPOP, RPOP | Rows of `element`: up to `count`, in the order a pop at a time would take them. |
| `llen(key)` | LLEN | |
| `lrange(key, start, stop)` | LRANGE | Rows of `(pos, element)`, both ends included; negative positions count from the end. |
| `lindex(key, pos)` | LINDEX | The element at a position; NULL if the list has none there. |
| `ltrim(key, start, stop)` | LTRIM | Keeps only the elements at those positions; returns how many went. |
| `rate_limit(key, capacity, period, cost => 1)` | | True when allowed. See below. |
| `rate_limit_info(key, capacity, period, cost => 1)` | | `allowed, remaining, retry_after_ms, reset_after_ms`. |
| `rate_limit_check(key, capacity, period, cost => 1, sqlstate => 'P0001')` | | Nothing, or an error when not allowed. For triggers and policies. |
| `scan(pattern => '*', of_type => NULL, lim => NULL)` | SCAN | Rows of `(key, type, ttl)` for this database's keys that match. See Listing keys. |
| `keys(pattern => '*')` | KEYS | The same as rows of `key`. |
| `dbsize()` | DBSIZE | How many keys this database has. Scans the whole index. |
| `sweep()` | | Drops expired keys now, in every database, and the keys of databases that have been dropped; returns how many. |
| `flush(all_databases => false)` | FLUSHDB / FLUSHALL | Deletes this database's keys (or the server scope's); every database's with `all_databases`, superusers only. Owner only, see Access control. Also as `flushdb()` and `flushall()`. |
| `stats()` | INFO / DBSIZE | `keys, keys_with_ttl, memory_bytes, used_bytes, max_memory_bytes, hits, misses, evicted, expired, worker_pid`. Counting keys scans the whole index. |
| `info()` | INFO | For polling: `total_keys, memory_bytes, used_bytes, max_memory_bytes, hits, misses, evicted, expired, worker_pid, eviction_policy`, in constant time. `total_keys` is every database's entries together. |
| `verify()` | | Checks the store's invariants. Owner only. See Checking the store. |

The functions that take an array are overloads of the ones that take one thing, and an untyped literal is text:
`del('a')` deletes the key `a`, and so does `del('{a,b}')` delete the one key `{a,b}`. Pass `ARRAY[...]` or a
`text[]` value for several.

Using a string function on a hash (or the reverse, or a set function on a list, and so on) errors with
`wrong_object_type`, like Valkey's WRONGTYPE. Keys can be any length. Keys, hash fields and values, members and
list elements are text.

## Coming from Redis or Valkey

memkv follows Valkey's commands: the same names, arguments in the same order, and the same answers. A few
things are different everywhere, because the caller is SQL:

- **Results are SQL values.** A boolean where Valkey returns 0 or 1, NULL where it returns nil, rows where it
  returns an array (so the result joins and filters), and an error with a SQLSTATE where it returns an error
  reply. `WRONGTYPE` is `wrong_object_type` (`42809`).
- **Times are intervals and timestamps.** `ttl` returns an interval, `'infinity'` for a key with no TTL and NULL
  for a missing key, where Valkey returns seconds, -1 and -2. There are no `P` variants (PEXPIRE, PTTL): an
  interval has microseconds.
- **Options are named arguments.** `set('k', 'v', nx => true)`, not `SET k v NX`.
- **Several of something is an array.** `del(ARRAY['a', 'b'])`, `sadd('s', ARRAY['x', 'y'])`.
- **Several keys are not one atomic step.** `mset`, `sinter` and the rest take each key's lock in turn. With
  `memkv.transactional` on, a transaction's writes do commit together.
- **A transaction's writes can wait for its commit** (`memkv.transactional`), which Valkey has nothing like. Off,
  which is the default, a write inside a transaction that rolls back still happened, as with Valkey.
- **Keys belong to a database.** There is no `SELECT <db>`, and no `MOVE`.
- **Eviction takes the oldest keys of a full scan**, not the oldest of a random sample.

Command by command, for the groups memkv covers. *Same* means the same behaviour under the name given, with
the differences above, and it is checked: `test/valkey/run.sh` sends the same random commands to a real Valkey
(9.1) and to memkv and compares every reply, WRONGTYPE errors, values that aren't integers, infinite scores and
positions past the ends included. The commands in the "same" rows are all in it but `SCAN`, `HMSET`, `OBJECT
IDLETIME` and the flushes.

**Strings**

| Valkey | memkv | |
|---|---|---|
| GET, SET, SETNX, SETEX, GETSET, GETDEL, GETEX, STRLEN | same | `SET`'s `GET` option is `getset`; `KEEPTTL`, `IFEQ` and `IFNE` aren't there ([issue #21](https://github.com/bazylhorsey/memkv/issues/21) is about `IFEQ`). A `set` always clears the TTL unless it gives one. |
| MGET, MSET | same | `mset` takes a TTL for all its pairs, like MSETEX without `NX`/`XX`. Not atomic. |
| INCR, INCRBY, DECR, DECRBY | same | An integer is what Valkey takes for one: `007`, `-0`, `+5` and ` 9` are not. |
| PSETEX | `setex` | An interval covers it. |
| APPEND, GETRANGE, SUBSTR, SETRANGE, LCS | not there | `get`, then SQL's own string functions, then `set`. |
| INCRBYFLOAT, INCREX | not there | Counters are integers. |
| MSETNX | not there | It needs every key's lock at once. |
| DELIFEQ, DELEX | not there | Planned with `set`'s `IFEQ`: [issue #21](https://github.com/bazylhorsey/memkv/issues/21). |

**Keys and expiry**

| Valkey | memkv | |
|---|---|---|
| DEL, UNLINK, EXISTS, TOUCH, TYPE | same | `type` returns NULL, not `none`, for a missing key, and `ratelimit` for a limiter. |
| EXPIRE, EXPIREAT, PERSIST, TTL, EXPIRETIME | same | `expire_at` and `expire_time` for the last two words. A time that has passed deletes the key, as in Valkey. `EXPIRE`'s `NX`, `XX`, `GT` and `LT` aren't there. |
| PEXPIRE, PEXPIREAT, PTTL, PEXPIRETIME | `expire`, `expire_at`, `ttl`, `expire_time` | Intervals and timestamps have microseconds. |
| KEYS, SCAN | same | `scan` has no cursor: it returns rows, and `LIMIT` or `lim` stops it. See Listing keys. |
| OBJECT IDLETIME | `idle_time` | |
| OBJECT ENCODING, OBJECT FREQ, OBJECT REFCOUNT | not there | There is one encoding per kind of value, and no LFU. |
| RENAME, RENAMENX, COPY, RANDOMKEY | not there | |
| SORT, SORT_RO | not there | `ORDER BY`. |
| DUMP, RESTORE, MIGRATE, MOVE, WAIT, WAITAOF | not there | No persistence, no replication, one keyspace per database. |

**Hashes**

| Valkey | memkv | |
|---|---|---|
| HSET, HMSET, HGET, HMGET, HDEL, HEXISTS, HLEN, HSTRLEN, HINCRBY, HGETALL, HKEYS, HVALS | same | `hincr` is the older name of `hincrby`. A hash is one blob, rewritten by every write: keep it to a few hundred fields. |
| HSETNX, HINCRBYFLOAT, HRANDFIELD, HGETDEL | not there | |
| HSCAN | not there | `hgetall` returns rows. |
| HEXPIRE, HEXPIREAT, HEXPIRETIME, HPERSIST, HPEXPIRE, HPEXPIREAT, HPEXPIRETIME, HTTL, HPTTL, HGETEX, HSETEX | not there | A field can't have a TTL of its own; the key can. |

**Lists**

| Valkey | memkv | |
|---|---|---|
| LPUSH, RPUSH, LPOP, RPOP, LLEN, LRANGE, LINDEX | same | |
| LTRIM | same | Returns how many elements went, where Valkey returns OK. |
| LSET, LREM, LINSERT, LPOS, LPUSHX, RPUSHX | not there | |
| LMOVE, RPOPLPUSH, LMPOP | not there | They take two keys' locks, or one of several keys. |
| BLPOP, BRPOP, BLMOVE, BRPOPLPUSH, BLMPOP | not there, on purpose | Nothing blocks. See [What it doesn't do](#what-it-doesnt-do). |

**Sets**

| Valkey | memkv | |
|---|---|---|
| SADD, SREM, SISMEMBER, SMISMEMBER, SCARD, SMEMBERS, SPOP, SINTER, SUNION, SDIFF, SINTERCARD | same | `smembers` and the three that combine sets return members in bytewise order, where Valkey promises none. `sintercard`'s `lim => 0` is 0, not "no limit". |
| SRANDMEMBER | same | Without Valkey's negative count, which lets a member come up twice. |
| SINTERSTORE, SUNIONSTORE, SDIFFSTORE, SMOVE | not there | `SELECT memkv.sadd('dest', array_agg(member)) FROM memkv.sinter(...)` does the first three, as two steps. |
| SSCAN | not there | `smembers` returns rows. |

**Sorted sets**

| Valkey | memkv | |
|---|---|---|
| ZADD | same | `nx`, `xx`, `gt`, `lt`; not `CH` or `INCR` (that is `zincrby`). Several members: `zadd_many`. |
| ZINCRBY, ZREM, ZSCORE, ZMSCORE, ZRANK, ZREVRANK, ZCARD, ZCOUNT, ZREMRANGEBYSCORE, ZREMRANGEBYRANK | same | Score ranges include both ends; there is no `(` for an open end. |
| ZRANGE, ZREVRANGE, ZRANGEBYSCORE, ZREVRANGEBYSCORE | same | By rank, `zrange` and `zrevrange`; by score, `zrange_by_score`, with `rev => true` for the last. Rows carry the rank and the score always. |
| ZPOPMIN, ZPOPMAX | same | Plus `max_score` and `min_score`, to pop only what is within a bound. |
| ZRANDMEMBER | same | Without the negative count. |
| ZRANGEBYLEX, ZREVRANGEBYLEX, ZLEXCOUNT, ZREMRANGEBYLEX | not there | |
| ZUNION, ZINTER, ZDIFF, ZINTERCARD, ZUNIONSTORE, ZINTERSTORE, ZDIFFSTORE, ZRANGESTORE, ZMPOP | not there | The functions return rows: join them. |
| ZSCAN | not there | `zrange` returns rows. |
| BZPOPMIN, BZPOPMAX, BZMPOP | not there, on purpose | Nothing blocks. |

**Server**

| Valkey | memkv | |
|---|---|---|
| DBSIZE, FLUSHDB, FLUSHALL | same | The flushes are for the role that installed memkv; `flushall` for a superuser. |
| INFO | `info()`, `stats()` | One row. |
| CONFIG GET, CONFIG SET | `SHOW`, `ALTER SYSTEM` | `maxmemory` is `memkv.max_memory`; `maxmemory-policy` is `memkv.eviction_policy`, with Valkey's names for the policies (no LFU). |

Not covered at all: streams, pub/sub, scripting, transactions (`MULTI`), bitmaps, HyperLogLog, geo, cluster
and the wire protocol. See [What it doesn't do](#what-it-doesnt-do).

## Transactional writes

With `memkv.transactional` on, memkv's writes become part of the transaction: they take effect when it commits,
and not at all if it rolls back. A rolled-back transaction can't leave a cache entry for data that never existed,
and a counter counts only the orders that committed.

```sql
BEGIN;
SET LOCAL memkv.transactional = on;
UPDATE accounts SET balance = balance - 100 WHERE id = 1;
SELECT memkv.set('account:1', (SELECT row_to_json(a)::text FROM accounts a WHERE id = 1));
SELECT memkv.incr('transfers:today');
COMMIT;   -- both appear here, together with the UPDATE; on ROLLBACK, neither does
```

- It covers every write but the ones named below: `set` under all its names, `mset`, `getset`, `del`, `getdel`,
  `incr` and `decr`, `expire`, `expire_at`, `getex`, `persist`, `hset`, `hdel`, `hincr`, `zadd`, `zadd_many`,
  `zincrby`, `zrem`, `zremrange_by_score`, `sadd`, `srem`, `lpush` and `rpush`, for one thing or an array of
  them. Set it per session,
  per transaction (`SET LOCAL`), per role or database (`ALTER ROLE ... SET`), or on a function
  (`CREATE FUNCTION ... SET memkv.transactional = on`), for example a trigger function.
- **Reads see the transaction's own writes:** `get`, `mget`, `exists`, `ttl`, `hget` and the rest return what
  the key will be after the commit; other sessions see nothing until then.
- **Writes apply to the value as it is at commit**, in the order they were made, one key at a time. An `incr`
  adds to whatever the counter holds by then, so concurrent transactions don't lose each other's counts, and
  an `hset` changes only its field. Return values (`incr`'s new value, whether `set ... nx` set the key) are
  worked out against what the transaction sees when it makes the call; `nx` and `xx` are checked again at
  commit, and a `set` that `nx` or `xx` refused is dropped.
- **Savepoints work:** `ROLLBACK TO SAVEPOINT`, and a PL/pgSQL block that catches an error, drop the writes made
  since.
- **Errors:** a write's own errors (the wrong kind of value, an integer that would overflow) are raised when it
  is made. Memory for every `set` and every pushed list element is allocated before the commit, so
  `memkv is full` aborts the transaction and nothing is applied. What can still go wrong after the commit (another session made the key a hash in the
  meantime, say) can't fail a committed transaction: that write is skipped with a WARNING, and a `set` that
  can't be applied deletes its key instead, so no stale value is left.
- **Not deferred:** `rate_limit` and `rate_limit_info` always take effect at once (a limit counts attempts,
  including the ones that roll back), and so do `flush` and `sweep`. Locks taken with `set ... nx` need the
  setting off, so that others see them straight away.
- **Refused:** pops (`lpop`, `rpop`, `spop`, `zpopmin`, `zpopmax`) and trims by position (`ltrim`,
  `zremrange_by_rank`), with `0A000`. A pop has to take its element when it runs, so that no other session
  takes the same one, and a trim goes by the positions as they are at that moment.
- **`getset`, `getdel` and `getex` return what the transaction sees** when they are called; their change waits
  for the commit like any other. `scan` and `keys` list what is in the store: a transaction's own writes aren't
  in it until it commits.
- **Cost:** a write costs about the same however many the transaction has made before it, so a per-row
  trigger can write the same keys for every row of a bulk insert. memkv keeps each key's view between writes,
  looks only at the transaction's writes to the member or field a write names, and folds repeated `incr`s,
  `hincr`s and `expire`s of a key into one. A hash is rewritten whole by each write, transactional or not, so
  keep hashes small.
- Another session can see some of a transaction's writes a moment before others. `PREPARE TRANSACTION` with
  writes pending is refused.

## Get or compute

`fetch(key, query, ttl, args)` returns the key's value, or, if it is missing, runs `query` (with `args` as its
`$1`, `$2`, ... text parameters), keeps the first column of its first row with the TTL, and returns that. A
query that returns no row or NULL keeps nothing.

```sql
SELECT memkv.fetch('user:' || $1,
                   'SELECT row_to_json(u)::text FROM users u WHERE id = $1::int',
                   ttl => interval '5 minutes', args => ARRAY[$1::text]);

SELECT memkv.fetch_jsonb('report:daily', 'SELECT jsonb_agg(r) FROM daily_report r', interval '1 hour') -> 0;
```

Only one session computes a missing key at a time: the others wait for it and read what it kept, so a popular
key expiring doesn't set off a stampede of identical queries. The wait is on a heavyweight lock (an advisory
lock with `objsubid` 27510 in `pg_locks`), so it can be cancelled, `lock_timeout` applies, and two fetches that
wait on each other are reported as a deadlock. With `memkv.transactional` on, the value is kept when the
transaction commits, and the others wait until then.

## Sorted sets

Members with float8 scores, kept in score order; members break ties, bytewise. Ranks are 0-based, as in Valkey.
The functions that return members return rows, so a sorted set joins to your tables:

```sql
SELECT memkv.zadd('board', player_id::text, points) FROM scores;     -- or zadd_many with two arrays

-- the top ten, with names from the players table
SELECT z.rank + 1 AS place, p.name, z.score
FROM memkv.zrange('board', 0, 9, rev => true) AS z
JOIN players p ON p.id = z.member::int
ORDER BY z.rank;

SELECT memkv.zrevrank('board', '42');    -- a player's place, without counting everyone ahead
```

- Each set is a skiplist with spans (as in Redis) plus a hash table from member to node: `zscore` is one lookup;
  `zadd`, `zincrby`, `zrem`, `zrank` and `zrevrank` are O(log n); `zrange` finds its first rank, or score, in
  O(log n) and then walks; `zcount` is two descents. A set holds as many members as `memkv.max_memory` allows.
- Each set is locked on its own (its key's lock), so different sets don't wait for each other.
- `zadd`'s `nx` only adds new members and `xx` only updates existing ones; `gt` and `lt` only raise or lower a
  score (and still add a new member). NaN is refused; `infinity` is fine. Use `'-infinity'` and `'infinity'`
  for open ends in `zcount`, `zrange_by_score` and `zremrange_by_score`.
- **A queue by score.** `zpopmin` takes the members with the lowest scores out of the set, under the set's
  lock, so each goes to one caller. With the time a job is due as its score, `max_score` pops only what is due,
  which in Valkey takes a script:

  ```sql
  SELECT memkv.zadd('jobs:due', job_id::text, extract(epoch FROM run_at)) FROM new_jobs;

  -- a worker: up to ten jobs whose time has come
  SELECT member AS job_id FROM memkv.zpopmin('jobs:due', 10, max_score => extract(epoch FROM now()));
  ```

- **A leaderboard that stays small.** `zremrange_by_rank('board', 0, -1001)` removes all but the top thousand.
- With `memkv.transactional`, `zadd`, `zincrby`, `zrem` and `zremrange_by_score` wait for the commit like the
  other writes; the pops and `zremrange_by_rank` are refused. A write works out its result from the one member it touches; reading a set this transaction has
  written (`zrange`, `zcard` and the rest) copies the set, so keep that to small sets.

## Sets and lists

A set is a sorted set without scores (the same structure, under a type of its own), so `sadd`, `srem` and
`sismember` are one hash lookup plus O(log n), and `smembers` returns the members in bytewise order. Like the
other functions that return several things, it returns rows:

```sql
SELECT memkv.sadd('online', user_id::text) FROM sessions WHERE last_seen > now() - interval '5 minutes';

SELECT u.name FROM users u JOIN memkv.smembers('online') o ON o.member = u.id::text;
```

Sets combine: `sinter`, `sunion` and `sdiff` return the members every set has, any set has, or the first has
and no other, as rows in bytewise order. An intersection starts from the smallest set and asks the others about
its members only, so a small set against a large one costs what the small one does. Each set is read under its
own lock, one after another: the result is not a snapshot of all of them at one moment.

```sql
-- who is online and follows this channel
SELECT u.name FROM memkv.sinter(ARRAY['online', 'followers:' || $1]) s JOIN users u ON u.id = s.member::int;
```

`srandmember` returns members chosen at random, and `spop` takes them out, each to one caller.

A list is a doubly linked list of elements: a push or a pop at either end is O(1), and `lrange` walks from the
nearer end to its first position. Use one as a queue, producers pushing at one end and workers popping at the
other:

```sql
-- in a trigger: the job is queued only if the order commits
CREATE FUNCTION queue_receipt() RETURNS trigger LANGUAGE plpgsql
SET memkv.transactional = on AS $$
BEGIN
    PERFORM memkv.rpush('jobs:receipts', NEW.id::text);
    RETURN NULL;
END $$;

-- a worker
SELECT memkv.lpop('jobs:receipts');
```

A popped element is gone, even if the worker's transaction then rolls back: memkv has no acknowledgements or
redelivery. When a job must not be lost, keep it in a table and use the list to say there is work.

`ltrim` keeps a list to a length: the last hundred events are a push and a trim.

```sql
SELECT memkv.lpush('recent:' || user_id, event), memkv.ltrim('recent:' || user_id, 0, 99) FROM new_events;
```

## Read and change in one step

`get` followed by `del` is two calls, and two sessions can both read a one-time token before either deletes it.
`getdel`, `getex` and `getset` read and change under the key's lock, so nothing comes between:

```sql
SELECT memkv.getdel('reset-token:' || $1);                        -- the token, once: the next caller gets NULL
SELECT memkv.getex('session:' || $1, ttl => interval '30 minutes');   -- read, and push the expiry back
SELECT memkv.getset('last-seen:' || $1, now()::text);             -- write, and get what was there
```

They return text, as `get` does; a value of another kind (a hash, a list) is an error and nothing changes.

## Listing keys

`scan(pattern, of_type, lim)` returns this database's keys as rows of `(key, type, ttl)`; `keys(pattern)`
returns the keys alone. The pattern is Valkey's: `*` any run of bytes, `?` any one, `[abc]`, `[a-z]` and
`[^a]` a class, and a backslash before a character that should stand for itself.

```sql
SELECT * FROM memkv.scan('session:*', lim => 100);
SELECT type, count(*) FROM memkv.scan() GROUP BY type;
SELECT count(memkv.del(key)) FROM memkv.scan('user:42:*');        -- delete by pattern
```

- There is no cursor: the result is rows, and `lim` or SQL's `LIMIT` stops it. `lim` stops the scan itself;
  `LIMIT` only stops reading its result.
- A scan walks the whole index, a slice at a time under a shared lock. It is not a snapshot: a key written or
  deleted while it runs may or may not be in it. Don't put one in a hot path.
- Patterns match bytes, so in UTF-8 a `?` is one byte of a longer character.
- `type`, `ttl`, `idle_time` and `strlen` tell you about one key; `dbsize()` counts them.

## Values

A value is text, bytea or jsonb, and remembers which. `set` takes any of them (an untyped literal is text, as
usual for PostgreSQL overloads). Reading is lenient where it can be exact:

| stored as | `get` (text) | `get_bytea` | `get_jsonb` |
|---|---|---|---|
| text | as is | its bytes | parsed (`22P02` if it isn't JSON) |
| bytea | if valid in the database encoding, else `22021` | as is | parsed, if valid text |
| jsonb | printed | the bytes of its text | as is |

jsonb is kept in PostgreSQL's binary form, so `get_jsonb` on a jsonb value parses nothing and its operators
work straight away: `memkv.get_jsonb('user:1') ->> 'name'`. `mget` returns text, with NULL for bytea that
isn't valid text. `incr` works on digits stored as text or bytea, not on jsonb.

Hashes are stored as one compact blob, like Valkey's listpack encoding for small hashes. That makes small
hashes cheap, but every write copies the whole hash, so keep them to a few hundred fields. Hash writes are
optimistic: concurrent writers to the same hash retry rather than block.

## Rate limiting

`rate_limit(key, capacity, period)` lets `capacity` calls through per `period`, refilling smoothly (GCRA, the
algorithm behind a leaky bucket). Bursts up to the capacity are allowed. `cost` is how many requests one call
counts for; a cost larger than the capacity can never pass and is an error.

```sql
SELECT memkv.rate_limit('api:' || api_key, 100, interval '1 minute');            -- true / false

-- everything needed for Retry-After and X-RateLimit-* headers
SELECT * FROM memkv.rate_limit_info('upload:' || user_id, 50, interval '1 hour', cost => 5);
--  allowed | remaining | retry_after_ms | reset_after_ms
```

- The decision is exact: it is made under the key's lock, so any number of sessions on one key together get
  exactly its capacity. The stress test has 32 clients race for 1000 slots and checks that 1000 get through.
- A limiter is one 8-byte value. An absent limiter counts as a full one, and its TTL is the moment it would be
  full again, so idle limiters expire by themselves.
- A limiter is never more than one period ahead of now. If you shorten the period, or the server's clock goes
  backwards, a limiter that was further ahead is pulled back, instead of staying shut for as long as the old
  period or the clock step was.
- Time is counted in microseconds and each request moves a limiter forward by the period divided by the capacity,
  rounded down, so a very fast limiter is slightly generous: by at most 1% at 10,000 requests a second on one key
  and 10% at 100,000. A capacity of more than one per microsecond is refused.
- `retry_after_ms` is 0 when allowed, otherwise how long until this same call would pass. `reset_after_ms` is
  how long until the bucket is full again.
- It is a kind of value like a string or a hash: `get` on it is `wrong_object_type`, and `set` replaces it.
- Under memory pressure a limiter can be evicted like any key, and an evicted limiter starts full.

## In triggers and row-level security

Counters and rate limits often belong in the database's own rules: count orders as they are inserted, refuse
the 101st API call of the minute, hide a table from a client that's over its limit.

```sql
-- count orders as they commit: the trigger function makes its own writes commit-coupled
CREATE FUNCTION count_order() RETURNS trigger LANGUAGE plpgsql
SET memkv.transactional = on AS $$
BEGIN
    PERFORM memkv.incr('orders:' || NEW.customer_id);
    RETURN NULL;
END $$;
CREATE TRIGGER count_order AFTER INSERT ON orders FOR EACH ROW EXECUTE FUNCTION count_order();

-- at most 10 orders a minute per customer; the error says when to try again
CREATE FUNCTION limit_orders() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    PERFORM memkv.rate_limit_check('orders:' || NEW.customer_id, 10, interval '1 minute');
    RETURN NEW;
END $$;
CREATE TRIGGER limit_orders BEFORE INSERT ON orders FOR EACH ROW EXECUTE FUNCTION limit_orders();

-- a read limit in a policy: 100 queries a minute per role
CREATE FUNCTION may_read() RETURNS boolean LANGUAGE sql SECURITY DEFINER SET search_path = pg_catalog AS
$$ SELECT memkv.rate_limit('reads:' || session_user, 100, interval '1 minute') $$;
CREATE POLICY rate_limited ON documents FOR SELECT USING ((SELECT may_read()));
```

- **Count with `memkv.transactional` on the trigger function**, as above: the counter moves when the row commits
  and not when it rolls back, and concurrent transactions' increments add up (the stress test has 32 clients
  insert through such a trigger, rolling a quarter back, and checks every counter against the committed rows).
  A statement-level trigger with a transition table can add `(SELECT count(*) FROM new_rows)` once.
- **Rate limits are never deferred**, so an attempt counts even if its transaction rolls back.
- **`rate_limit_check` raises** instead of returning false, with `Try again in N ms.` as its DETAIL. Its
  SQLSTATE defaults to `P0001` (as a PL/pgSQL `RAISE`); with `sqlstate => 'PT429'`, PostgREST answers HTTP 429.
- **In a policy, wrap the check in a scalar subquery**, `USING ((SELECT may_read()))`. A policy is evaluated for
  every row, so a bare `rate_limit` would count every row the query looks at; the subquery is run once per
  query. Inside the policy, `rate_limit` hides the rows when the limit is reached, `rate_limit_check` fails the
  query.
- **Roles don't need memkv themselves:** put the call in a `SECURITY DEFINER` function owned by a role that has
  `USAGE` on the `memkv` schema, with a fixed `search_path`.

## In queries: parallel plans and row estimates

memkv's functions are called from queries that also read tables, so what the planner knows about them matters.

- **A memkv read doesn't cost a query its parallel workers.** The functions that only read (`get`, `mget`,
  `exists`, `hget`, `zrange`, `smembers`, `lrange`, `scan` and the rest) are marked `PARALLEL RESTRICTED`: they
  run in the leader, where the transaction's own pending writes are, and the scan of a large table in the same
  query can still be spread over workers. The functions that write are not marked, so a query that calls one
  runs without workers, as with any function that writes.
- **Set-returning functions say how many rows to expect.** PostgreSQL assumes 1000 for a function that says
  nothing. `zrange('board', 0, 9)` is planned as ten rows, `mget_rows` as one per key, `zrange_by_score` with
  `lim` as at most `lim`, and a whole set, hash, list or score range as the size it has when the query is
  planned (one lookup, which doesn't count as a use of the key). That is what makes the top ten of a
  leaderboard joined to a large table a nested loop over an index and not a scan of the table.
- The size is an estimate like any other: it can change before the query runs, a transaction's own pending
  writes aren't counted, and a generic plan of a prepared statement, which is made without the key, keeps the
  default.

## Replicas

memkv's store is not replicated, and a hot standby can use memkv all the same: every server has a store of its
own. Nothing memkv does writes WAL or needs a transaction ID, so on a standby all of it works, in read-only
transactions: reads and writes, `memkv.transactional`, `fetch`, rate limits, and the background worker.

- **A cache where the reads are.** `fetch('report:' || id, 'SELECT ...', ttl)` on a replica runs the query on
  that replica and keeps the result there. Each server has its own `memkv.max_memory` and its own hit rate.
- **Nothing crosses between servers.** A `set` or `del` on the primary doesn't change a replica's store, so a
  replica's cache can't be invalidated from the primary: give its entries TTLs, or have the application tell the
  replicas (`LISTEN`/`NOTIFY` reaches the primary's listeners only).
- **Counters and limits are per server.** A rate limit of 100 a minute enforced on three replicas is three
  limits of 100.
- **A promotion changes nothing for memkv.** The standby's store, its worker and its connected sessions carry
  on as they were.
- A database dropped on the primary takes its keys with it on each replica too, once the drop is replayed there.

`ci/standby.sh` tests all of this with a primary and a streaming standby.

## Access control

- Using memkv takes `USAGE` on the `memkv` schema. PostgreSQL gives nobody that on a new schema, so grant it:

  ```sql
  GRANT USAGE ON SCHEMA memkv TO app_role;
  ```

- `flush()` empties a whole database's keys and `verify()` scans all of the store. Both are revoked from
  `PUBLIC` and can be run only by the role that installed the extension. Grant them to others if you want:
  `GRANT EXECUTE ON FUNCTION memkv.flush(boolean) TO ...`. `flush(all_databases => true)` takes a superuser.
  `flushdb()` and `flushall()` are functions of their own with the same rule, and a grant of their own.
- A role that can use memkv can list its database's keys (`scan`, `keys`), as it can read any of them by name.
- Keys belong to the database that wrote them, so roles in one database can't read or write another's. A
  superuser can put a database or role in the shared server scope (`memkv.scope`); a plain role can't change it.

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `memkv.max_memory` | `64MB` | Cap on the shared memory memkv uses: keys, values and the index. |
| `memkv.eviction_policy` | `allkeys-lru` | What happens when the cap is reached. `allkeys-lru`: the least recently used keys go. `allkeys-random`: any keys. `volatile-lru`, `volatile-random`, `volatile-ttl`: only keys with a TTL, the least recently used, any, or the soonest to expire. `noeviction`: an error. Valkey's names, without the LFU ones. |
| `memkv.transactional` | `off` | Make writes take effect at commit, and not at all on rollback. Any user, per session or transaction. |
| `memkv.scope` | `database` | Whose keys a session sees: its database's, or `server`, one set shared by every database that sets it. Superusers only (`ALTER DATABASE` / `ALTER ROLE ... SET`). |
| `memkv.worker` | `on` | Run the background worker (see Eviction). It takes one of `max_worker_processes`. |
| `memkv.sweep_interval` | `10s` | How often the worker drops expired keys. `0` turns that off. |

`memkv.transactional` can be set by anyone, anywhere; `memkv.scope` by superusers; the rest are `SIGHUP`
settings: change them with `ALTER SYSTEM` and `SELECT pg_reload_conf()`.

## Eviction

A background worker keeps the store tidy, so that writes don't have to. The first use of memkv starts it (it's a
dynamic background worker, so no preload); it connects to no database and shows in `pg_stat_activity` as
`memkv worker`, and the postmaster restarts it if it dies.

- **Expiry.** Every `memkv.sweep_interval` it scans the index and drops expired keys, a slice at a time under
  shared locks, so reads carry on. Expired keys are also dropped when they're read.
- **Eviction ahead of writes.** It watches how many bytes are in use (every backend counts what it allocates and
  frees) against how full the store got the last time a write couldn't get memory, and evicts the least
  recently used keys the policy allows to keep about 1/64 of that free. It takes them from a list of the oldest
  eighth of the keys, which it rebuilds from a full scan while it uses the last one.
- **When a write still can't get memory**, it counts that, wakes the worker, and makes room itself: in a store of
  more than 65,536 keys it evicts the oldest sixteenth of one slice of the index (1/128 of it) at a time, so it
  never waits for more than a slice to be scanned. If a few slices don't do it (a large value needing contiguous
  space, or a mix of sizes that changed), or in a smaller store, it runs rounds over the whole index, one
  backend at a time, each evicting the oldest sixteenth of the keys and every further round twice that. The lock
  is let go between rounds, so a stuck write can be cancelled, for example by `statement_timeout`. It errors
  with `memkv is full` when nothing evictable is left.
- Freed blocks go on memkv's own free lists, sorted by size, and the next allocation of that size takes one. A
  full store that keeps evicting in no particular order would otherwise leave a few free objects in every DSA
  superblock, and PostgreSQL's allocator searches all of them, under one lock, for almost every allocation.
  The lists go back to the allocator when a write of another size needs the memory, and on `flush()`.
- A key's "last used" time is updated by every write to it and by the reads that return what it holds (`get`,
  `mget`, `hget`, `hgetall`, `zscore`, `zrange`, `sismember`, `smembers`, `lrange` and the like), and by
  `touch`. Asking about a key is not a use: `exists`, `type`, `ttl`, `idle_time`, `hlen`, `hexists`, `zcard`,
  `scard`, `llen`. Candidates are the oldest keys the scan saw, so unlike Valkey's random sampling the keys
  evicted really are the oldest ones; a key used since the scan is skipped.
- The other policies use the same scans with another order. `volatile-ttl` takes the keys that expire soonest,
  and skips one whose expiry has changed since the scan. The random policies order the keys by a number made
  from each key's hash and a salt that every scan draws anew, so every key is as likely to go as another and
  no key is always first. They are the ones to pick for a cache where no key matters more than the next.
- Without the worker (`memkv.worker = off`, or no free `max_worker_processes`), writes do all of the evicting
  themselves as above and expired keys wait to be read or for `sweep()`.
- A single entry (key and value) at least as large as `memkv.max_memory` is rejected without evicting
  anything. Entries that are a large fraction of the cap may still need much of the store evicted to find
  contiguous space, so keep values small relative to the cap.

## Errors

Every error carries a SQLSTATE, so clients can react without parsing messages:

| SQLSTATE | Condition | When |
|---|---|---|
| `42809` | `wrong_object_type` | the key holds another kind of value: `get` or `getdel` on a hash, `hset` on a string, `sadd` on a list or a sorted set, `sinter` with a key that isn't a set, `rate_limit` on any of them, `incr` on jsonb |
| `22004` | `null_value_not_allowed` | a NULL key or value where the function isn't strict (a strict function returns NULL), or a NULL inside any array of keys, fields, members or elements |
| `22023` | `invalid_parameter_value` | `nx` and `xx` together (or `zadd`'s `nx` with `xx`, `gt` or `lt`, or `gt` with `lt`); a NaN score; a TTL that isn't positive in `set`, `setex`, `getset`, `getex`, `mset` or `fetch` (`expire` deletes the key instead); `getex` with both a TTL and `persist`; a negative count or `lim`; `sinter`, `sunion` or `sdiff` of no sets; `scan` of a kind of value there isn't; a rate limit capacity, period or cost that isn't positive (a period of `-infinity` too), a cost over the capacity, or a capacity of more than one per microsecond |
| `22P02` | `invalid_text_representation` | `incr` or `hincr` on a value that is not an integer; `get_jsonb` on text that is not JSON |
| `22021` | `character_not_in_repertoire` | `get` on a bytea value that isn't valid in the database encoding |
| `22003` | `numeric_value_out_of_range` | `incr` or `hincr` overflow |
| `2202E` | `array_subscript_error` | an array that isn't one-dimensional, or keys and values (fields and values, members and scores) of different lengths |
| `54000` | `program_limit_exceeded` | an entry larger than `memkv.max_memory` |
| `53200` | `out_of_memory` | `memkv is full`: nothing is evictable under the policy |
| `0A000` | `feature_not_supported` | a pop (`lpop`, `rpop`, `spop`, `zpopmin`, `zpopmax`) or a trim by position (`ltrim`, `zremrange_by_rank`) with `memkv.transactional` on; `PREPARE TRANSACTION` with memkv writes waiting for the commit |
| `42501` | `insufficient_privilege` | `flush(all_databases => true)` or `flushall()` by a role that isn't a superuser |
| `XX000` | `internal_error` | `memkv key hash collision`: another live key has the same 128-bit hash |

`test/errors.sql` triggers each one and checks its SQLSTATE.

## Checking the store

`verify()` walks every entry and returns one row `(key, problem)` per inconsistency, and nothing when the store
is sound. It checks that each entry's key still matches its hash, that hashes and rate limiters have the shape
they should, that expiry times and versions make sense, and that no two entries share an allocation. It
compares entries with each other, so run it while nothing is writing, for example at the end of a test:

```sql
SELECT count(*) FROM memkv.verify();    -- 0
```

## Good to know

- **No restart needed:** since PostgreSQL 17 an extension can find shared memory by name (the DSM registry)
  instead of reserving it at server start, so you don't need `shared_preload_libraries`. The store is created
  on the first call. memkv carries its own copy of PostgreSQL 19's shared hash table, so 17 and 18 behave the
  same as 19.
- **One store, a keyspace per database:** All databases share one memory cap and one LRU, but each sees only
  its own keys. `memkv.scope = server` opts a database or role into one shared keyspace.
- **`DROP DATABASE` takes the database's keys with it:** within about ten seconds, when the background worker
  next looks, or at the next `sweep()` if the worker is off. Keys in the server scope belong to no database and
  stay. `DROP EXTENSION memkv` is different: it removes the functions, not the data. The store belongs to the
  server, so the database's keys are still there, and still count against the cap, if the extension is created
  again. Call `flush()` before dropping the extension if you want them gone.
- **Updating:** install the new files, then in each database run `ALTER EXTENSION memkv UPDATE`. The store is
  kept: 0.3.0 reads the same shared memory as 0.2.0, so sessions that still have the old library loaded and new
  ones share one store. What comes only with a new process: the background worker keeps running the old
  code until the server restarts or it is stopped (`SELECT pg_terminate_backend(worker_pid) FROM memkv.stats()`;
  the postmaster starts a new one in ten seconds), and a session that loaded the old library doesn't know the
  new eviction policies.
- **Transactional only when asked:** by default a `set` inside a transaction that rolls back still happened, as
  with Valkey; `memkv.transactional` makes writes commit with the transaction.
- **Memory:** `memkv.max_memory` caps everything memkv stores: keys, values and the index. A key costs about 90
  bytes of index plus its own bytes and its value, each rounded up to the allocator's size class. Keys can be
  any length. The allocator keeps one 64 KB block per value-size class it has used, so with many different
  sizes up to about 2.3 MB of the cap can sit reserved; that only matters for caps under about 16 MB. A full
  index is handled like full value space: expired keys go first, then eviction.
- **Lowering `memkv.max_memory`** takes effect for new writes at once: they evict until what's in use fits under
  the new cap. The shared memory already taken stays memkv's until the server restarts, and is reused.
- **Docker:** Set `--shm-size` above `max_memory`. This memory lives in `/dev/shm`, which defaults to 64MB in
  Docker.

## Tests

Run these against a scratch server. Each prints nothing and exits 0 when it passes:

```sh
for t in keys overwrite values strings hashes scope transactional tx_random fetch zset sets lists scan planner triggers rate_limit errors access verify upgrade dropdb volatile; do psql -X -v ON_ERROR_STOP=1 -f test/$t.sql; done
psql -X -v ON_ERROR_STOP=1 -f test/eviction.sql     # shrinks memkv.max_memory to 1MB while it runs
psql -X -v ON_ERROR_STOP=1 -f test/policies.sql     # the other eviction policies; run it and worker.sql last
psql -X -v ON_ERROR_STOP=1 -f test/worker.sql       # the background worker; changes its settings while it runs
test/stress/run.sh 30 32                            # 32 clients; set MEMKV_TEST_LOG=<server log> on assertion builds
```

`test/commands.sql` is a walk-through of every function with the expected results in its comments.
`test/zset.sql`, `test/sets.sql`, `test/lists.sql` and `test/hashes.sql` check random writes against a model
kept in a table; `test/scan.sql` checks key patterns against the same patterns written as regular expressions;
`test/planner.sql` checks row estimates and that a query with a memkv read in it still gets a parallel plan;
`test/upgrade.sql` installs 0.2.0 in a database of its own, updates it, and compares every function with a new
install's; `test/dropdb.sql` drops a database and waits for its keys to go; and
`test/tx_random.sql` checks `memkv.transactional` against itself: random writes and reads in transactions that
roll back nested blocks at random, replayed without it, must give the same results (`-v seed=...` repeats a
run). `test/transactional.sql` and `test/fetch.sql` use dblink for a second session, and skip themselves without
it.
`test/collision.sql`, `test/reclaim.sql`, and the damage detection in `test/verify.sql`, need a server built
with assertions and skip themselves otherwise. `test/stress/run.sh` has two kinds of leak check: on an assertion build it reads
PostgreSQL's allocator dump and requires that a flush leaves only the index's own structures allocated.

To run everything without setting anything up:

```sh
ci/run.sh                      # builds the Docker image and tests it (PG_MAJOR=17 or 18 for those)
ci/assert.sh /path/to/pg       # a PostgreSQL 17, 18 or 19 built with --enable-cassert: also the assertion-only tests
ci/standby.sh /path/to/pg      # a primary and a hot standby: memkv in recovery, and through a promotion (assert.sh runs it)
test/valkey/run.sh             # the same random commands to a Valkey in Docker and to memkv, replies compared (run.sh runs it)
test/compile-check.sh          # type-checks the C against pg_config's headers (16 too, through test/compat)
```

GitHub runs all of them, on 17, 18 and 19, on every push and pull request.

## Batching

A round trip costs far more than the operation it carries: a `get` is about a tenth of a microsecond inside the
server and twenty-odd between a client and the server. Three ways to pay for fewer, all of them plain
PostgreSQL, with no second service or protocol:

- **Don't leave the server.** A memkv call inside the query, function or trigger that was running anyway is no
  round trip at all: the counter in the trigger, the rate limit in the policy, the cached value joined to the
  rows. This is the case a separate cache can't match.
- **One statement, many keys.** `mget`, `mset`, `mget_rows`, the functions that take arrays (`del`, `hset`,
  `sadd`, ...), or any function over a set of rows: `SELECT memkv.sadd('online', array_agg(id::text)) FROM ...`.
  One parse, one snapshot, one reply. In the benchmarks below, `mget` of 100 keys does 17 million lookups a
  second at 16 clients.
- **Pipeline mode.** libpq and most drivers can send statements without waiting for each reply (libpq's
  pipeline mode, since PostgreSQL 14; `\startpipeline` in pgbench). Sixteen `get`s to a pipeline run at
  five times the rate of one at a time (2.4M a second against 467k at 16 clients), about what Valkey does with
  the same pipelines.

## Benchmarks

Medians of three interleaved rounds of `bench/rounds.sh`, which runs `bench/run.sh` and `bench/valkey.sh`:
PostgreSQL 19.0 with memkv 0.3, and Valkey 9.1.3 on default settings, in Docker on one machine (a 10-CPU Linux
VM on an Apple laptop, aarch64), each driven from inside its own container, over 100,000 keys with 100-byte
values. Operations a second, with the p99 latency in µs in brackets. The table is UNLOGGED, written with
`synchronous_commit = off`.

One request in flight per client:

| | clients | memkv | Valkey | UNLOGGED table |
|---|---|---|---|---|
| `get` | 1 | 41k (35) | 38k (39) | 37k (37) |
| | 16 | 467k (118) | 285k (95) | 621k (65) |
| | 64 | 606k (288) | 373k (255) | 431k (366) |
| `incr` | 1 | 45k (33) | 38k (39) | 31k (45) |
| | 16 | 326k (135) | 285k (87) | 338k (123) |
| | 64 | 602k (286) | 385k (255) | 279k (985) |
| `set` | 1 | 45k (34) | 38k (39) | 35k (41) |
| | 16 | 303k (138) | 272k (95) | 325k (131) |
| | 64 | 587k (293) | 363k (263) | 288k (1125) |

Batched. For the pipelines, the figure is still operations a second and the latency is a whole pipeline's
(pgbench's `\startpipeline`, `valkey-benchmark -P`); for 100 keys in one statement it is statements a second
(`memkv.mget`, `MGET`, `WHERE k = ANY (...)`), each of them 100 lookups:

| | clients | memkv | Valkey | UNLOGGED table |
|---|---|---|---|---|
| `get`, 16 in a pipeline | 1 | 291k (64) | 537k (39) | 191k (95) |
| | 16 | 2.44M (224) | 2.39M (175) | 1.21M (484) |
| | 64 | 2.11M (1156) | 2.65M (487) | 1.05M (2643) |
| `get`, 100 in a pipeline | 1 | 560k (212) | 1.87M (63) | |
| | 16 | 2.64M (1311) | 3.98M (463) | |
| | 64 | 2.30M (7029) | 3.96M (1887) | |
| `incr`, 16 in a pipeline | 1 | 306k (64) | 547k (39) | |
| | 16 | 2.27M (226) | 2.65M (135) | |
| | 64 | 2.06M (1251) | 2.99M (471) | |
| `set`, 16 in a pipeline | 1 | 292k (65) | 517k (39) | |
| | 16 | 2.23M (229) | 2.17M (167) | |
| | 64 | 1.98M (1244) | 2.17M (607) | |
| 100 keys in one statement | 1 | 17k (71) | 22k (55) | 5k (211) |
| | 16 | 171k (221) | 74k (287) | 25k (1433) |
| | 64 | 124k (1312) | 74k (1327) | 21k (9864) |

- One request at a time, memkv keeps up with Valkey at one client and passes it with more: both are held to a
  round trip per operation, and PostgreSQL has a process per client where Valkey, on its defaults, has one
  thread.
- Sixteen to a pipeline, they are close at 16 clients (`get` and `set` level at 2.2M to 2.4M operations a
  second, Valkey a sixth ahead on `incr`); Valkey is ahead by a tenth to a half at 64 clients, and by nearly two
  to one with a single client. A hundred to a pipeline, Valkey is
  ahead everywhere, by 1.5 to 3.3 times: what is left of memkv's cost per operation is PostgreSQL's cost per
  statement (about 1.8 µs here), which a pipeline doesn't remove. One statement over many keys does remove it:
  `mget` of 100 keys is 17 million lookups a second at 16 clients, against 7 million for Valkey's `MGET`.
- Against the table, memkv's writes keep scaling to 64 clients while the table's stop at about 280k with a p99
  three to four times worse, and a batch of gets in one statement is three to seven times faster. At 16 clients a table
  `get` is faster than memkv's one at a time, in every round, and not when pipelined (the table's 1.2M to
  memkv's 2.4M); that's not understood yet
  ([issue #23](https://github.com/bazylhorsey/memkv/issues/23)).
- Inside PostgreSQL, where a function or a trigger calls it (`bench/serverside.sql`, timed loops in PL/pgSQL),
  memkv's `get` takes 105 ns against 1,850 for the table, `incr` 110 ns against 5,630, and `set` 535 ns against
  5,440 (measured with 0.2; that code hasn't changed).
- These are from a laptop. Numbers from a many-core Linux server are still wanted (issue #8).

`bench/h2h/run.sh` and `bench/h2h/scenarios.sh` compare memkv with [pg_kv](https://github.com/Murat7Ay/pg_kv)
in Docker, both servers on the same CPU quota and the client in a separate container; they explain how to build
pg_kv for your machine's architecture, because its published image is amd64 only. `scenarios.sh evict` times
writes into a store that is evicting all the time: before the background worker a write could pause for about
90 ms there; now the worst is about 5 ms, or 12 to 20 ms with the containers held to 4 CPUs, where pg_kv's is 5
to 16 ms.

## License

PostgreSQL License. See [LICENSE](LICENSE).

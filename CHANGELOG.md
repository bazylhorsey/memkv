# Changelog

## 0.3.0

Two things: the commands and names people bring from Redis and Valkey, and working well as a part of
PostgreSQL. Nothing is taken away. Update with `ALTER EXTENSION memkv UPDATE` in each database; the store is
kept (see Updating, below).

**Valkey's commands**

- Read and change in one step, under the key's lock: `getdel`, `getex` (set or remove the TTL), `getset`.
- Several at once, as arrays: `del`, `exists`, `touch`, `hset`, `hdel`, `sadd`, `srem`, `zrem`, `lpush`, `rpush`;
  `zadd_many` gets `nx`, `xx`, `gt` and `lt`. `hset` and `hdel` with arrays write the hash once, however many
  fields.
- Hashes: `hexists`, `hmget`, `hkeys`, `hvals`, `hstrlen`.
- Sets: `smismember`, `srandmember`, `spop`, and sets combined as rows: `sinter`, `sunion`, `sdiff`, `sintercard`.
- Sorted sets: `zpopmin` and `zpopmax` (with `max_score` / `min_score`, to pop only what is due), `zmscore`,
  `zrandmember`, `zrevrange`, `zremrange_by_rank`.
- Lists: `lpop` and `rpop` with a count, `lindex`, `ltrim`.
- Keys: `type`, `strlen`, `idle_time`, `touch`, `expire_at`, `expire_time`.
- Listing keys: `scan(pattern, of_type, lim)` as rows of `(key, type, ttl)`, `keys(pattern)`, `dbsize()`, with
  Valkey's glob patterns.
- Valkey's names for what was there under another: `incrby`, `decr`, `decrby`, `hincrby`, `setnx`, `setex`,
  `zrangebyscore`, `zremrangebyscore`, `zremrangebyrank`, `unlink`, `flushdb`, `flushall`.
- Eviction policies `volatile-ttl`, `allkeys-random` and `volatile-random`, with Valkey's meanings.
- The README has a table of Valkey's commands, group by group: which are the same, which differ and how, which
  aren't there. "The same" is tested: `test/valkey/run.sh` sends the same random commands to a real Valkey and
  to memkv and compares every reply.

Pops (`spop`, `zpopmin`, `zpopmax`, `lpop` and `rpop` with a count) and trims by position (`ltrim`,
`zremrange_by_rank`) take effect when they run, so like `lpop` and `rpop` they are refused with
`memkv.transactional` on. Everything else works with it: reads see the transaction's writes, and writes wait
for the commit.

**As a part of PostgreSQL**

- A memkv read no longer keeps a query from running in parallel: the functions that only read are marked
  `PARALLEL RESTRICTED`. Before, one `memkv.get()` anywhere in a query meant no parallel workers for any of it.
- The set-returning functions tell the planner how many rows they return, from constant arguments
  (`zrange(key, 0, 9)` is ten rows, not the default thousand) and from the key's size when the query is planned.
- Hot standbys: memkv works on a standby as a store of that server's own, worker included, and through a
  promotion. This was already so in 0.2.0; it is now tested (`ci/standby.sh`) and documented.
- Batching, measured: the benchmarks now send the same operations in pipelines of 16 and 100 on both sides
  (pgbench's `\startpipeline`, `valkey-benchmark -P`), and the README has the numbers and a section on how to
  cut round trips. Sixteen to a pipeline, memkv and Valkey are close at 16 clients; with longer pipelines Valkey
  is ahead.
- `info()`: what `stats()` returns, without the two counts that scan the index, plus `total_keys` and the
  eviction policy. Constant time, for whatever polls it.
- The keys of a dropped database are deleted: by the background worker within about ten seconds, or by
  `sweep()`. Before, they stayed in the store, unreachable, until evicted or the server restarted; under
  `noeviction` they stayed for good.

**Changed**

- `expire(key, ttl)` with a TTL of zero or less deletes the key and returns true if it was there, as Valkey's
  EXPIRE does. It used to raise `22023`. `set` and the others that give a value a TTL still refuse one that
  isn't positive.
- `incr`, `decr` and `hincr` take for an integer what Valkey takes for one: digits, with a `-` in front for a
  negative number. A value with leading zeros (`007`) or `-0` is no longer counted on: it raises `22P02`, as
  one with a `+` or a space always did. (Found by running the same commands against Valkey.)
- `zadd_many` has four more arguments, all with defaults; calls with three keep working.
- `sweep()`'s count includes the keys of dropped databases it deleted.

**Fixed**

- `zrange` and `zrange_by_score` called with a NULL key, start, stop, min or max crashed the server: they aren't
  strict (their options default to NULL) and didn't check. They now raise `22004`. Every function that isn't
  strict is tested with NULLs in `test/errors.sql`.
- Two tests (`fetch.sql`, `reclaim.sql`) reported some failures with `\quit 3`, which psql turns into exit
  status 0. They now fail.

**Updating**

- Install the new files, then `ALTER EXTENSION memkv UPDATE` in each database that has the extension. A new
  database gets 0.3.0 from `CREATE EXTENSION` (by way of the 0.2.0 script and the update script, so both end
  up the same; `test/upgrade.sql` checks that).
- The store's layout is unchanged, so the new library and sessions that still have the old one loaded share one
  store, and nothing is lost. The background worker runs the old code until the server restarts or the worker
  is stopped (the postmaster starts another within ten seconds).
- The new library works under 0.2.0's SQL definitions, so the order doesn't matter: files first, `ALTER
  EXTENSION` whenever.

## 0.2.0

The first release. memkv keeps a key-value store in PostgreSQL's shared memory, used from SQL, and is built
around one connection, one transaction: with `memkv.transactional` on, its writes commit with the transaction
that makes them, and never happen if it rolls back.

PostgreSQL 17, 18 and 19, without `shared_preload_libraries` or a restart: the store is made on first use.

**Commit-coupled writes**

- `memkv.transactional` (any user; per session, transaction, role, database or function): `set`, `mset`, `del`,
  `incr`, `expire`, `persist`, the hash writes, the sorted-set and set writes, and list pushes take effect when
  the transaction commits, and not at all if it rolls back or a savepoint is rolled back to. Reads see the
  transaction's own writes. Writes apply to the value as it is at commit, so concurrent increments add up.
- Memory for every `set` and pushed list element is allocated before the commit: a full store fails the
  transaction instead of dropping its writes.
- A write costs the same however many came before it in the transaction, so a per-row trigger can write the
  same keys for every row of a bulk insert.
- `fetch(key, query, ttl, args)` and `fetch_jsonb`: get, or compute with a query and keep; one session computes
  a missing key at a time.
- `rate_limit_check`, for triggers and row-level security policies: raises with a chosen SQLSTATE (`PT429` makes
  PostgREST answer HTTP 429) and says how long to wait.

**Kinds of value**

- Strings: text, bytea or jsonb (kept in binary form), with `get`, `get_bytea`, `get_jsonb`, `mget`,
  `mget_rows` (rows, for joins), `mset`, `incr`, TTLs.
- Hashes: `hset`, `hget`, `hdel`, `hlen`, `hincr`, `hgetall`.
- Sorted sets: `zadd` (with `nx`, `xx`, `gt`, `lt`), `zadd_many`, `zincrby`, `zrem`, `zscore`, `zrank`,
  `zrevrank`, `zcard`, `zcount`, `zrange`, `zrange_by_score`, `zremrange_by_score`. A skiplist with spans and a
  member hash table: adds, removals and ranks are O(log n); ranges come back as rows.
- Sets: `sadd`, `srem`, `sismember`, `scard`, `smembers`.
- Lists: `lpush`, `rpush`, `lpop`, `rpop`, `llen`, `lrange`.
- Rate limiters: `rate_limit` and `rate_limit_info` (GCRA, exact under concurrency).

**Memory, eviction and expiry**

- One cap, `memkv.max_memory`, on everything memkv stores: keys, values and the index. Keys are indexed by a
  128-bit hash, so they can be any length.
- `allkeys-lru`, `volatile-lru` or `noeviction`. Eviction takes the oldest keys, not a random sample.
- A background worker, started on first use, drops expired keys and evicts ahead of writes, so writes rarely
  have to; a write that still finds the store full evicts a slice at a time and can be cancelled.

**Keyspaces and access**

- Each database has its own keys; `memkv.scope = server` (superusers) shares one keyspace.
- Everything is in the `memkv` schema; using it takes `USAGE` on it. `flush()` and `verify()` are for the
  role that installed the extension.

**Checking**

- `verify()` checks the store's invariants; `stats()` reports keys, memory, hits, misses, evictions and
  expiries.

**Not covered**: persistence and replication (the store is in shared memory: a restart empties it and replicas
never see it), streams, pub/sub, Lua, the RESP protocol, clustering, blocking or acknowledged queues.

Builds and versions before this weren't released. Installed from source, drop the extension and create it
again: `DROP EXTENSION memkv; CREATE EXTENSION memkv;` (the store starts empty either way).

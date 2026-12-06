# Changelog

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

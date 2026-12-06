# memkv

A Valkey-style key-value store inside PostgreSQL shared memory: strings, counters, hashes, sorted sets, TTLs,
LRU eviction and rate limiting. It runs on PostgreSQL 17, 18 and 19, and needs nothing else: no
`shared_preload_libraries`, no restart. The store is created on the first call.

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

A background worker, started on first use, drops expired keys and evicts ahead of writes; no pg_cron job
needed.

Everything lives in the `memkv` schema. Use it as `memkv.get(...)`, or put the schema on your `search_path`.

## Functions

| Function | Valkey | Notes |
|---|---|---|
| `set(key, value, ttl => NULL, nx => false, xx => false)` | SET [EX] [NX\|XX] | `value` is text, bytea or jsonb. Returns false when `nx`/`xx` stopped the write. Replaces any value, including a hash. |
| `get(key)` | GET | Text. NULL if missing. Errors on a hash. |
| `get_bytea(key)`, `get_jsonb(key)` | GET | The value as bytea or jsonb. See Values. |
| `mget(keys text[])` | MGET | Array of values in key order, NULL for missing keys or hashes. |
| `mget_rows(keys text[])` | MGET | The same as rows of `(key, value)`, one per key in order, for joining to tables. |
| `fetch(key, query, ttl => NULL, args => '{}')` | | Get, or run `query` and keep its result. See Get or compute. |
| `fetch_jsonb(key, query, ttl => NULL, args => '{}')` | | The same, as jsonb. |
| `mset(keys text[], values text[] / bytea[] / jsonb[], ttl => NULL)` | MSET | Writes pairs one at a time, so not atomic like Valkey's. |
| `del(key)` | DEL | |
| `exists(key)` | EXISTS | Doesn't count as a use for LRU. |
| `incr(key, amount => 1)` | INCRBY | Keeps an existing TTL. |
| `expire(key, ttl)` | EXPIRE | |
| `ttl(key)` | TTL | Interval left, `'infinity'` with no TTL, NULL if missing. |
| `persist(key)` | PERSIST | True if a TTL was removed. |
| `hset(key, field, value)` | HSET | True if the field is new. Creates the key. |
| `hget(key, field)` | HGET | |
| `hdel(key, field)` | HDEL | Deletes the key when its last field goes. |
| `hlen(key)` | HLEN | |
| `hincr(key, field, amount => 1)` | HINCRBY | |
| `hgetall(key)` | HGETALL | Rows of `(field, value)`. |
| `zadd(key, member, score, nx, xx, gt, lt)` | ZADD | True if the member is new. See Sorted sets. |
| `zadd_many(key, members text[], scores float8[])` | ZADD | Several at once; how many are new. |
| `zincrby(key, member, increment)` | ZINCRBY | The new score. |
| `zrem(key, member)` | ZREM | True if it was there. The last member takes the key with it. |
| `zscore(key, member)` | ZSCORE | NULL if not a member. |
| `zrank(key, member)`, `zrevrank(key, member)` | ZRANK, ZREVRANK | 0-based, lowest (or highest) score first. O(log n). |
| `zcard(key)`, `zcount(key, min, max)` | ZCARD, ZCOUNT | `zcount` is O(log n). |
| `zrange(key, start, stop, rev => false)` | ZRANGE | Rows of `(rank, member, score)` by rank; negative ranks count from the end. |
| `zrange_by_score(key, min, max, rev, lim, off)` | ZRANGE BYSCORE | The same by score, with LIMIT-style `lim` and `off`. |
| `zremrange_by_score(key, min, max)` | ZREMRANGEBYSCORE | How many went. |
| `rate_limit(key, capacity, period, cost => 1)` | | True when allowed. See below. |
| `rate_limit_info(key, capacity, period, cost => 1)` | | `allowed, remaining, retry_after_ms, reset_after_ms`. |
| `rate_limit_check(key, capacity, period, cost => 1, sqlstate => 'P0001')` | | Nothing, or an error when not allowed. For triggers and policies. |
| `sweep()` | | Drops expired keys now, in every database; returns how many. |
| `flush(all_databases => false)` | FLUSHDB / FLUSHALL | Deletes this database's keys (or the server scope's); every database's with `all_databases`, superusers only. Owner only, see Access control. |
| `stats()` | INFO / DBSIZE | `keys, keys_with_ttl, memory_bytes, used_bytes, max_memory_bytes, hits, misses, evicted, expired, worker_pid`. Counting keys scans the whole index. |
| `verify()` | | Checks the store's invariants. Owner only. See Checking the store. |

Using a string function on a hash (or the reverse) errors with `wrong_object_type`, like Valkey's WRONGTYPE.
Keys can be any length. Keys, hash fields and hash values are text.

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

- It covers `set`, `mset`, `del`, `incr`, `expire`, `persist`, `hset`, `hdel`, `hincr`, `zadd`, `zadd_many`,
  `zincrby`, `zrem` and `zremrange_by_score`. Set it per session,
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
  is made. Memory for every `set` is allocated before the commit, so `memkv is full` aborts the transaction and
  nothing is applied. What can still go wrong after the commit (another session made the key a hash in the
  meantime, say) can't fail a committed transaction: that write is skipped with a WARNING, and a `set` that
  can't be applied deletes its key instead, so no stale value is left.
- **Not deferred:** `rate_limit` and `rate_limit_info` always take effect at once (a limit counts attempts,
  including the ones that roll back), and so do `flush` and `sweep`. Locks taken with `set ... nx` need the
  setting off, so that others see them straight away.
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
- With `memkv.transactional`, `zadd`, `zincrby`, `zrem` and `zremrange_by_score` wait for the commit like the
  other writes. A write works out its result from the one member it touches; reading a set this transaction has
  written copies the set, so keep that to small sets.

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

## Access control

- Using memkv takes `USAGE` on the `memkv` schema. PostgreSQL gives nobody that on a new schema, so grant it:

  ```sql
  GRANT USAGE ON SCHEMA memkv TO app_role;
  ```

- `flush()` empties a whole database's keys and `verify()` scans all of the store. Both are revoked from
  `PUBLIC` and can be run only by the role that installed the extension. Grant them to others if you want:
  `GRANT EXECUTE ON FUNCTION memkv.flush(boolean) TO ...`. `flush(all_databases => true)` takes a superuser.
- Keys belong to the database that wrote them, so roles in one database can't read or write another's. A
  superuser can put a database or role in the shared server scope (`memkv.scope`); a plain role can't change it.

## Settings

| Setting | Default | Meaning |
|---|---|---|
| `memkv.max_memory` | `64MB` | Cap on the shared memory memkv uses: keys, values and the index. |
| `memkv.eviction_policy` | `allkeys-lru` | What happens when the cap is reached: `allkeys-lru`, `volatile-lru` (only keys with a TTL), or `noeviction` (error). |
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
- A key's "last used" time is updated by `get`, `set`, `incr` and `expire`. Candidates are the oldest keys the
  scan saw, so unlike Valkey's random sampling the keys evicted really are the oldest ones; a key used since the
  scan is skipped.
- Without the worker (`memkv.worker = off`, or no free `max_worker_processes`), writes do all of the evicting
  themselves as above and expired keys wait to be read or for `sweep()`.
- A single entry (key and value) at least as large as `memkv.max_memory` is rejected without evicting
  anything. Entries that are a large fraction of the cap may still need much of the store evicted to find
  contiguous space, so keep values small relative to the cap.

## Errors

Every error carries a SQLSTATE, so clients can react without parsing messages:

| SQLSTATE | Condition | When |
|---|---|---|
| `42809` | `wrong_object_type` | the key holds another kind of value: `get` on a hash, `hset` on a string, `rate_limit` on either, `incr` on jsonb |
| `22004` | `null_value_not_allowed` | a NULL key or value, or a NULL inside the arrays of `mget` and `mset` |
| `22023` | `invalid_parameter_value` | `nx` and `xx` together; a TTL that isn't positive; a rate limit capacity, period or cost that isn't positive (a period of `-infinity` too), a cost over the capacity, or a capacity of more than one per microsecond |
| `22P02` | `invalid_text_representation` | `incr` or `hincr` on a value that is not an integer; `get_jsonb` on text that is not JSON |
| `22021` | `character_not_in_repertoire` | `get` on a bytea value that isn't valid in the database encoding |
| `22003` | `numeric_value_out_of_range` | `incr` or `hincr` overflow |
| `2202E` | `array_subscript_error` | `mget` or `mset` arrays that aren't one-dimensional, or keys and values of different lengths |
| `54000` | `program_limit_exceeded` | an entry larger than `memkv.max_memory` |
| `53200` | `out_of_memory` | `memkv is full`: nothing is evictable under the policy |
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
- **Transactional only when asked:** by default a `set` inside a transaction that rolls back still happened, as
  with Valkey; `memkv.transactional` makes writes commit with the transaction.
- **Not durable:** Data is gone when Postgres restarts or crashes, and replicas never see it.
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
for t in keys overwrite values scope transactional fetch zset triggers rate_limit errors access verify volatile; do psql -X -v ON_ERROR_STOP=1 -f test/$t.sql; done
psql -X -v ON_ERROR_STOP=1 -f test/eviction.sql     # shrinks memkv.max_memory to 1MB while it runs
psql -X -v ON_ERROR_STOP=1 -f test/worker.sql       # the background worker; changes its settings while it runs
test/stress/run.sh 30 32                            # 32 clients; set MEMKV_TEST_LOG=<server log> on assertion builds
```

`test/commands.sql` is a walk-through of every function with the expected results in its comments.
`test/transactional.sql` and `test/fetch.sql` use dblink for a second session, and skip themselves without it.
`test/collision.sql`, `test/reclaim.sql`, and the damage detection in `test/verify.sql`, need a server built
with assertions and skip themselves otherwise. `test/stress/run.sh` has two kinds of leak check: on an assertion build it reads
PostgreSQL's allocator dump and requires that a flush leaves only the index's own structures allocated.

To run everything without setting anything up:

```sh
ci/run.sh                      # builds the Docker image and tests it (PG_MAJOR=17 or 18 for those)
ci/assert.sh /path/to/pg       # a PostgreSQL 17, 18 or 19 built with --enable-cassert: also the assertion-only tests
test/compile-check.sh          # type-checks the C against pg_config's headers (16 too, through test/compat)
```

GitHub runs all of them, on 17, 18 and 19, on every push and pull request.

## Benchmarks

`bench/run.sh` compares memkv with an UNLOGGED table, and `bench/valkey.sh` with Valkey. `bench/h2h/run.sh`
and `bench/h2h/scenarios.sh` compare it with [pg_kv](https://github.com/Murat7Ay/pg_kv) in Docker, both servers
on the same CPU quota and the client in a separate container; they explain how to build pg_kv for your
machine's architecture, because its published image is amd64 only.

## License

PostgreSQL License. See [LICENSE](LICENSE).

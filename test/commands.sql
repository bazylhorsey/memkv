-- Walk-through of memkv functions. Expected results are in the comments.
--   psql -X -f test/commands.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush();

-- SET NX / XX
SELECT memkv.set('lock', 'me', '30 seconds', nx => true);   -- t
SELECT memkv.set('lock', 'you', nx => true);                -- f
SELECT memkv.get('lock');                                   -- me
SELECT memkv.set('nobody', 'x', xx => true);                -- f
SELECT memkv.exists('nobody');                              -- f
SELECT memkv.set('lock', 'me2', xx => true);                -- t (and clears the TTL)

-- TTL / PERSIST / EXPIRE
SELECT memkv.ttl('lock');                                   -- infinity
SELECT memkv.expire('lock', '1 hour');                      -- t
SELECT memkv.ttl('lock') BETWEEN '59 minutes' AND '1 hour'; -- t
SELECT memkv.persist('lock');                               -- t
SELECT memkv.persist('lock');                               -- f
SELECT memkv.ttl('missing');                                -- NULL

-- MGET / MSET
SELECT memkv.mset(ARRAY['a','b','c'], ARRAY['1','2','3']);
SELECT memkv.mget(ARRAY['a','missing','c']);                -- {1,NULL,3}
SELECT memkv.mget('{}');                                    -- {}
SELECT * FROM memkv.mget_rows(ARRAY['a','missing','c']);    -- (a,1) (missing,) (c,3)

-- Get or compute
SELECT memkv.fetch('answer', 'SELECT 6 * 7', interval '1 hour');  -- 42 (computed, kept)
SELECT memkv.fetch('answer', 'SELECT 1/0');                 -- 42 (a hit: the query doesn't run)

-- Hashes
SELECT memkv.hset('user:1', 'name', 'Ada');                 -- t
SELECT memkv.hset('user:1', 'name', 'Ada L.');              -- f
SELECT memkv.hset('user:1', 'email', 'ada@example.com');    -- t
SELECT memkv.hget('user:1', 'name');                        -- Ada L.
SELECT memkv.hlen('user:1');                                -- 2
SELECT memkv.hincr('user:1', 'logins');                     -- 1
SELECT memkv.hincr('user:1', 'logins', 5);                  -- 6
SELECT * FROM memkv.hgetall('user:1') ORDER BY field;       -- email, logins, name
SELECT memkv.hdel('user:1', 'email');                       -- t
SELECT memkv.hdel('user:1', 'email');                       -- f
SELECT memkv.expire('user:1', '1 hour');                    -- t (TTLs work on hashes)
SELECT memkv.hset('user:1', 'x', 'y');                      -- t (TTL kept)
SELECT memkv.ttl('user:1') < '1 hour';                      -- t
SELECT memkv.hdel('user:1', 'name'), memkv.hdel('user:1', 'logins'), memkv.hdel('user:1', 'x');
SELECT memkv.exists('user:1');                              -- f (last field removed)

-- Wrong type
\set ON_ERROR_STOP 0
SELECT memkv.hset('h', 'f', 'v');
SELECT memkv.get('h');                                      -- ERROR: wrong kind of value
SELECT memkv.incr('h');                                     -- ERROR: wrong kind of value
SELECT memkv.hget('a', 'f');                                -- ERROR: wrong kind of value
SELECT memkv.set('a', 'x', nx => true, xx => true);         -- ERROR: nx and xx
\set ON_ERROR_STOP 1
SELECT memkv.mget(ARRAY['h','a']);                          -- {NULL,1}

-- Valkey's other names
SELECT memkv.incrby('n', 5), memkv.decr('n'), memkv.decrby('n', 2);  -- 5, 4, 2
SELECT memkv.setnx('once', 'a'), memkv.setnx('once', 'b');   -- t, f
SELECT memkv.setex('tmp', '1 minute', 'v');                 -- (set with a TTL)
SELECT memkv.hincrby('h', 'n', 2);                          -- 2
SELECT memkv.unlink('tmp');                                 -- t

-- Several at once
SELECT memkv.exists(ARRAY['n', 'once', 'nope']);            -- 2
SELECT memkv.del(ARRAY['n', 'nope']);                       -- 1
SELECT memkv.hset('user:2', ARRAY['name', 'email'], ARRAY['Bo', 'bo@example.com']);  -- 2
SELECT memkv.hmget('user:2', ARRAY['name', 'age']);         -- {Bo,NULL}
SELECT memkv.hexists('user:2', 'name'), memkv.hstrlen('user:2', 'name');  -- t, 2
SELECT * FROM memkv.hkeys('user:2') ORDER BY 1;             -- email, name
SELECT memkv.hdel('user:2', ARRAY['name', 'email', 'age']); -- 2 (and the key is gone)

-- What a key is, and when it goes
SELECT memkv.type('once'), memkv.type('h'), memkv.type('nope');  -- string, hash, NULL
SELECT memkv.strlen('once');                                -- 1
SELECT memkv.expire_at('once', now() + interval '1 hour');  -- t
SELECT memkv.expire_time('once') > now();                   -- t
SELECT memkv.touch('once'), memkv.idle_time('once') < '1 second';  -- t, t
SELECT memkv.expire('once', '0 seconds'), memkv.exists('once');   -- t, f (no time left: deleted)

-- Read and change in one step
SELECT memkv.getset('token', 'first');                      -- NULL
SELECT memkv.getset('token', 'second');                     -- first
SELECT memkv.getex('token', ttl => '1 hour');               -- second (and it now has a TTL)
SELECT memkv.getdel('token'), memkv.getdel('token');        -- second, NULL

-- Sets
SELECT memkv.sadd('s1', ARRAY['a', 'b', 'c']), memkv.sadd('s2', ARRAY['b', 'c', 'd']);  -- 3, 3
SELECT memkv.smismember('s1', ARRAY['a', 'd']);             -- {t,f}
SELECT * FROM memkv.sinter(ARRAY['s1', 's2']);              -- b, c
SELECT * FROM memkv.sunion(ARRAY['s1', 's2']);              -- a, b, c, d
SELECT * FROM memkv.sdiff(ARRAY['s1', 's2']);               -- a
SELECT memkv.sintercard(ARRAY['s1', 's2']);                 -- 2
SELECT count(*) FROM memkv.srandmember('s1', 2);            -- 2 (which two varies)
SELECT count(*) FROM memkv.spop('s1', 2);                   -- 2
SELECT memkv.scard('s1'), memkv.srem('s2', ARRAY['b', 'x']);  -- 1, 1

-- Sorted sets
SELECT memkv.zadd_many('jobs', ARRAY['a', 'b', 'c', 'd'], ARRAY[10, 20, 30, 40]);  -- 4
SELECT memkv.zmscore('jobs', ARRAY['a', 'x']);              -- {10,NULL}
SELECT * FROM memkv.zrevrange('jobs', 0, 1);                -- (0,d,40) (1,c,30)
SELECT * FROM memkv.zpopmin('jobs');                        -- (a,10)
SELECT * FROM memkv.zpopmin('jobs', 5, max_score => 25);    -- (b,20): the others aren't due
SELECT * FROM memkv.zpopmax('jobs');                        -- (d,40)
SELECT memkv.zadd_many('jobs', ARRAY['c', 'e'], ARRAY[1, 50], nx => true);  -- 1 (c keeps its 30)
SELECT memkv.zremrange_by_rank('jobs', 0, -2);              -- 1 (all but the highest)
SELECT memkv.zrem('jobs', ARRAY['e', 'x']);                 -- 1 (and the key is gone)

-- Lists
SELECT memkv.rpush('q', ARRAY['a', 'b', 'c', 'd', 'e']);    -- 5
SELECT memkv.lindex('q', 0), memkv.lindex('q', -1), memkv.lindex('q', 9);  -- a, e, NULL
SELECT * FROM memkv.lpop('q', 2);                           -- a, b
SELECT memkv.ltrim('q', 0, 1);                              -- 1 (keeps c and d)
SELECT * FROM memkv.rpop('q', 5);                           -- d, c (and the key is gone)

-- Listing keys
SELECT * FROM memkv.scan('s*') ORDER BY key;                -- (s1,set,infinity) (s2,set,infinity)
SELECT * FROM memkv.keys('[ah]') ORDER BY 1;                -- a, h
SELECT memkv.dbsize();                                      -- 8

-- Stats
SELECT * FROM memkv.stats();
SELECT * FROM memkv.info();
SELECT memkv.flush();

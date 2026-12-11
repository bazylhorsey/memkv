-- pgbench script: every memkv function, on overlapping keys.
--
-- The key space is much larger than a small max_memory, so the store stays full
-- and eviction runs constantly. Keys that start with "ts" have a 20 ms TTL, so
-- they expire before eviction reaches them; "tl" keys have a 1 s TTL and are
-- normally evicted first. Key families never share a type: k* and t* are
-- strings (v* get a new random size every time), c* are counters, h* and hc*
-- are hashes, rl* are rate limiters, z* sorted sets, s* sets and l* lists.
-- Run through test/stress/run.sh.
\set k random(1, 20000)
\set r random(1, 290)
\set sz random(1, 1000)
\if :r <= 56
  SELECT memkv.get('k' || :k::text);
\elif :r <= 80
  SELECT memkv.set('k' || :k::text, repeat('v', 100 + :k % 900));
\elif :r <= 92
  SELECT memkv.set('v' || (:k % 500)::text, repeat('r', :sz));
\elif :r <= 98
  SELECT memkv.set('k' || :k::text, repeat('n', 100 + :k % 900), nx => true);
\elif :r <= 102
  SELECT memkv.set('k' || :k::text, repeat('x', 100 + :k % 900), xx => true);
\elif :r <= 110
  SELECT memkv.set('ts' || :k::text, repeat('t', 50 + :k % 400), interval '20 milliseconds');
\elif :r <= 118
  SELECT memkv.set('tl' || :k::text, repeat('t', 50 + :k % 400), interval '1 second');
\elif :r <= 124
  SELECT memkv.exists('k' || :k::text), memkv.ttl('ts' || :k::text);
\elif :r <= 128
  SELECT memkv.expire('k' || :k::text, interval '1 second'), memkv.persist('k' || :k::text);
\elif :r <= 140
  SELECT memkv.incr('c' || (:k % 64)::text);
\elif :r <= 154
  SELECT memkv.hset('h' || (:k % 32)::text, 'f' || (:k % 16)::text, repeat('x', 1 + :k % 50));
\elif :r <= 160
  SELECT memkv.hdel('h' || (:k % 32)::text, 'f' || (:k % 16)::text), memkv.hlen('h' || (:k % 32)::text);
\elif :r <= 170
  SELECT memkv.hincr('hc' || (:k % 8)::text, 'n' || (:k % 4)::text);
\elif :r <= 176
  SELECT * FROM memkv.hgetall('h' || (:k % 32)::text);
\elif :r <= 182
  SELECT memkv.mget(ARRAY['k' || :k::text, 'k' || (:k + 1)::text, 'c' || (:k % 64)::text]);
\elif :r <= 186
  SELECT memkv.mset(ARRAY['k' || :k::text, 'k' || (:k + 1)::text], ARRAY['a', 'b'], interval '2 seconds');
\elif :r <= 192
  SELECT memkv.del('k' || :k::text);
\elif :r <= 197
  SELECT memkv.rate_limit('rl' || (:k % 100)::text, 50, interval '1 second');
\elif :r <= 199
  SELECT memkv.sweep();
\elif :r <= 200
  SELECT keys FROM memkv.stats();
\elif :r <= 206
  SELECT memkv.zadd('z' || (:k % 64)::text, 'm' || (:k % 500)::text, :k % 1000);
\elif :r <= 208
  SELECT memkv.zrem('z' || (:k % 64)::text, 'm' || (:k % 500)::text), memkv.zincrby('z' || (:k % 64)::text, 'm' || (:k % 7)::text, 1);
\elif :r <= 211
  SELECT count(*), memkv.zrank('z' || (:k % 64)::text, 'm' || (:k % 500)::text) FROM memkv.zrange('z' || (:k % 64)::text, 0, 20);
\elif :r <= 212
  SELECT memkv.zremrange_by_score('z' || (:k % 64)::text, :k % 1000, :k % 1000 + 50);
\elif :r <= 217
  SELECT memkv.sadd('s' || (:k % 64)::text, 'm' || (:k % 300)::text);
\elif :r <= 220
  SELECT memkv.srem('s' || (:k % 64)::text, 'm' || (:k % 300)::text), memkv.sismember('s' || (:k % 64)::text, 'm1');
\elif :r <= 222
  SELECT count(*), memkv.scard('s' || (:k % 64)::text) FROM memkv.smembers('s' || (:k % 64)::text);
\elif :r <= 227
  SELECT memkv.rpush('l' || (:k % 64)::text, repeat('e', 1 + :k % 100)), memkv.lpush('l' || (:k % 64)::text, 'h');
\elif :r <= 233
  SELECT memkv.lpop('l' || (:k % 64)::text), memkv.rpop('l' || (:k % 64)::text);
\elif :r <= 236
  SELECT count(*), memkv.llen('l' || (:k % 64)::text) FROM memkv.lrange('l' || (:k % 64)::text, 0, 30);
\elif :r <= 240
  SELECT memkv.del('z' || (:k % 64)::text), memkv.del('s' || (:k % 64)::text), memkv.del('l' || (:k % 64)::text);
\elif :r <= 246
  SELECT memkv.getset('k' || :k::text, repeat('g', 100 + :k % 900)), memkv.getex('k' || (:k + 1)::text, interval '1 second');
\elif :r <= 250
  SELECT memkv.getdel('k' || :k::text), memkv.type('k' || :k::text), memkv.strlen('k' || (:k + 1)::text);
\elif :r <= 254
  SELECT memkv.del(ARRAY['k' || :k::text, 'k' || (:k + 1)::text]), memkv.exists(ARRAY['k' || :k::text, 'c' || (:k % 64)::text]), memkv.touch(ARRAY['k' || (:k + 2)::text]);
\elif :r <= 257
  SELECT memkv.expire_at('k' || :k::text, now() + interval '1 second'), memkv.expire_time('k' || :k::text), memkv.idle_time('k' || :k::text), memkv.decr('c' || (:k % 64)::text);
\elif :r <= 262
  SELECT memkv.hset('h' || (:k % 32)::text, ARRAY['f' || (:k % 16)::text, 'f' || (:k % 5)::text], ARRAY['a', repeat('y', 1 + :k % 50)]), memkv.hmget('h' || (:k % 32)::text, ARRAY['f1', 'f2', 'zz']);
\elif :r <= 265
  SELECT memkv.hdel('h' || (:k % 32)::text, ARRAY['f' || (:k % 16)::text, 'f' || (:k % 3)::text]), memkv.hexists('h' || (:k % 32)::text, 'f1'), (SELECT count(*) FROM memkv.hkeys('h' || (:k % 32)::text));
\elif :r <= 269
  SELECT memkv.sadd('s' || (:k % 64)::text, ARRAY['m' || (:k % 300)::text, 'm' || (:k % 7)::text]), memkv.smismember('s' || (:k % 64)::text, ARRAY['m1', 'm2']), (SELECT count(*) FROM memkv.srandmember('s' || (:k % 64)::text, 3));
\elif :r <= 272
  SELECT (SELECT count(*) FROM memkv.spop('s' || (:k % 64)::text, 2)), (SELECT count(*) FROM memkv.sinter(ARRAY['s' || (:k % 64)::text, 's' || ((:k + 1) % 64)::text])), (SELECT count(*) FROM memkv.sunion(ARRAY['s' || (:k % 64)::text, 's' || ((:k + 1) % 64)::text])), memkv.srem('s' || (:k % 64)::text, ARRAY['m1', 'm2']);
\elif :r <= 276
  SELECT memkv.zadd_many('z' || (:k % 64)::text, ARRAY['m' || (:k % 500)::text, 'm' || (:k % 11)::text], ARRAY[:k % 1000, 5], gt => true), memkv.zmscore('z' || (:k % 64)::text, ARRAY['m1', 'm2']), (SELECT count(*) FROM memkv.zrevrange('z' || (:k % 64)::text, 0, 5));
\elif :r <= 279
  SELECT (SELECT count(*) FROM memkv.zpopmin('z' || (:k % 64)::text, 2)), (SELECT count(*) FROM memkv.zpopmax('z' || (:k % 64)::text, 1, min_score => 900)), memkv.zremrange_by_rank('z' || (:k % 64)::text, 0, -200), memkv.zrem('z' || (:k % 64)::text, ARRAY['m3', 'm4']);
\elif :r <= 283
  SELECT memkv.rpush('l' || (:k % 64)::text, ARRAY['a', repeat('e', 1 + :k % 100), 'c']), memkv.ltrim('l' || (:k % 64)::text, 0, 199), memkv.lindex('l' || (:k % 64)::text, :k % 50);
\elif :r <= 286
  SELECT (SELECT count(*) FROM memkv.lpop('l' || (:k % 64)::text, 3)), (SELECT count(*) FROM memkv.rpop('l' || (:k % 64)::text, 2)), memkv.lpush('l' || (:k % 64)::text, ARRAY['x', 'y']);
\elif :r <= 288
  SELECT (SELECT count(*) FROM memkv.scan('k1*', lim => 50)), (SELECT count(*) FROM memkv.keys('z[0-9]')), (SELECT total_keys FROM memkv.info());
\else
  SELECT memkv.dbsize();
\endif

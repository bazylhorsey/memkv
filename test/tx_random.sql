-- memkv.transactional against itself: random writes and reads of a few keys,
-- of every kind, in transactions with nested blocks that roll back at random,
-- each result logged in a table. The log rolls back with the writes, so after
-- the commit it holds what survived, in order; replayed with
-- memkv.transactional off on keys of their own, every write and read must
-- give the same result, and the keys must end the same. Every check is an
-- ASSERT:
--   psql -X -v ON_ERROR_STOP=1 -f test/tx_random.sql
CREATE EXTENSION IF NOT EXISTS memkv;
SELECT memkv.flush() \gset

CREATE TEMP TABLE log (n serial, op text, k text, a text, b text, result text);

-- One write or read; its result as text.
CREATE FUNCTION pg_temp.exec(op text, k text, a text, b text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
    CASE op
    WHEN 'set' THEN RETURN memkv.set(k, a)::text;
    WHEN 'setnx' THEN RETURN memkv.set(k, a, nx => true)::text;
    WHEN 'setxx' THEN RETURN memkv.set(k, a, xx => true)::text;
    WHEN 'del' THEN RETURN memkv.del(k)::text;
    WHEN 'incr' THEN RETURN memkv.incr(k, a::bigint)::text;
    WHEN 'expire' THEN RETURN memkv.expire(k, interval '1 hour')::text;
    WHEN 'persist' THEN RETURN memkv.persist(k)::text;
    WHEN 'hset' THEN RETURN memkv.hset(k, a, b)::text;
    WHEN 'hdel' THEN RETURN memkv.hdel(k, a)::text;
    WHEN 'hincr' THEN RETURN memkv.hincr(k, a, b::bigint)::text;
    WHEN 'zadd' THEN RETURN memkv.zadd(k, a, b::float8)::text;
    WHEN 'zaddnx' THEN RETURN memkv.zadd(k, a, b::float8, nx => true)::text;
    WHEN 'zaddxx' THEN RETURN memkv.zadd(k, a, b::float8, xx => true)::text;
    WHEN 'zaddgt' THEN RETURN memkv.zadd(k, a, b::float8, gt => true)::text;
    WHEN 'zincrby' THEN RETURN memkv.zincrby(k, a, b::float8)::text;
    WHEN 'zrem' THEN RETURN memkv.zrem(k, a)::text;
    WHEN 'zremrange' THEN RETURN memkv.zremrange_by_score(k, a::float8, b::float8)::text;
    WHEN 'sadd' THEN RETURN memkv.sadd(k, a)::text;
    WHEN 'srem' THEN RETURN memkv.srem(k, a)::text;
    WHEN 'lpush' THEN RETURN memkv.lpush(k, a)::text;
    WHEN 'rpush' THEN RETURN memkv.rpush(k, a)::text;
    WHEN 'decr' THEN RETURN memkv.decr(k, a::bigint)::text;
    WHEN 'getdel' THEN RETURN coalesce(memkv.getdel(k), '-');
    WHEN 'getset' THEN RETURN coalesce(memkv.getset(k, a), '-');
    WHEN 'getex' THEN RETURN coalesce(memkv.getex(k, interval '1 hour'), '-');
    WHEN 'getexp' THEN RETURN coalesce(memkv.getex(k, persist => true), '-');
    WHEN 'expireat' THEN RETURN memkv.expire_at(k, clock_timestamp() + interval '1 hour')::text;
    WHEN 'expire0' THEN RETURN memkv.expire(k, interval '0')::text;
    WHEN 'delmany' THEN RETURN memkv.del(ARRAY[k, left(k, 2) || 'nope', k])::text;
    WHEN 'hsetm' THEN RETURN memkv.hset(k, ARRAY[a, 'm9', a], ARRAY[b, 'z', b || b])::text;
    WHEN 'hdelm' THEN RETURN memkv.hdel(k, ARRAY[a, 'm9', a])::text;
    WHEN 'zaddm' THEN RETURN memkv.zadd_many(k, ARRAY[a, 'm9'], ARRAY[b::float8, 2], gt => true)::text;
    WHEN 'zremm' THEN RETURN memkv.zrem(k, ARRAY[a, 'm9', a])::text;
    WHEN 'saddm' THEN RETURN memkv.sadd(k, ARRAY[a, 'm9', a])::text;
    WHEN 'sremm' THEN RETURN memkv.srem(k, ARRAY[a, 'm9', a])::text;
    WHEN 'lpushm' THEN RETURN memkv.lpush(k, ARRAY[a, a || 'x'])::text;
    WHEN 'rpushm' THEN RETURN memkv.rpush(k, ARRAY[a, a || 'x'])::text;
    WHEN 'existsmany' THEN RETURN memkv.exists(ARRAY[k, left(k, 2) || 'nope', k])::text;
    WHEN 'type' THEN RETURN coalesce(memkv.type(k), '-');
    WHEN 'strlen' THEN RETURN memkv.strlen(k)::text;
    WHEN 'touch' THEN RETURN memkv.touch(k)::text;
    WHEN 'expiretime' THEN RETURN CASE WHEN memkv.expire_time(k) IS NULL THEN '-'
                                       WHEN memkv.expire_time(k) = 'infinity' THEN 'none' ELSE 'some' END;
    WHEN 'hexists' THEN RETURN memkv.hexists(k, a)::text;
    WHEN 'hstrlen' THEN RETURN memkv.hstrlen(k, a)::text;
    WHEN 'hmget' THEN RETURN memkv.hmget(k, ARRAY[a, 'm9', 'm1'])::text;
    WHEN 'hkeys' THEN RETURN coalesce((SELECT string_agg(field, ',' ORDER BY field) FROM memkv.hkeys(k)), '');
    WHEN 'hvals' THEN RETURN coalesce((SELECT string_agg(value, ',' ORDER BY value) FROM memkv.hvals(k)), '');
    WHEN 'zmscore' THEN RETURN memkv.zmscore(k, ARRAY[a, 'm9', 'm1'])::text;
    WHEN 'zrevrange' THEN RETURN coalesce((SELECT string_agg(member || '=' || score, ',' ORDER BY rank)
                                           FROM memkv.zrevrange(k, 0, 2)), '');
    WHEN 'zrandall' THEN RETURN coalesce((SELECT string_agg(member || '=' || score, ',' ORDER BY member)
                                          FROM memkv.zrandmember(k, 100)), '');
    WHEN 'smismember' THEN RETURN memkv.smismember(k, ARRAY[a, 'm9', 'm1'])::text;
    WHEN 'srandall' THEN RETURN coalesce((SELECT string_agg(member, ',' ORDER BY member)
                                          FROM memkv.srandmember(k, 100)), '');
    -- the set key (d) with the string key's name where a set might be (a), and itself
    WHEN 'sinter' THEN RETURN coalesce((SELECT string_agg(member, ',') FROM memkv.sinter(ARRAY[k, left(k, 2) || 'd'])), '');
    WHEN 'sunion' THEN RETURN coalesce((SELECT string_agg(member, ',') FROM memkv.sunion(ARRAY[left(k, 2) || 'd', k])), '');
    WHEN 'sdiff' THEN RETURN coalesce((SELECT string_agg(member, ',') FROM memkv.sdiff(ARRAY[left(k, 2) || 'd', k])), '');
    WHEN 'sintercard' THEN RETURN memkv.sintercard(ARRAY[k, left(k, 2) || 'd'], 2)::text;
    WHEN 'lindex' THEN RETURN coalesce(memkv.lindex(k, b::bigint - 3), '-');
    WHEN 'get' THEN RETURN coalesce(memkv.get(k), '-');
    WHEN 'exists' THEN RETURN memkv.exists(k)::text;
    WHEN 'ttl' THEN RETURN CASE WHEN memkv.ttl(k) IS NULL THEN '-'
                                WHEN memkv.ttl(k) = 'infinity' THEN 'none' ELSE 'some' END;
    WHEN 'hget' THEN RETURN coalesce(memkv.hget(k, a), '-');
    WHEN 'hlen' THEN RETURN memkv.hlen(k)::text;
    WHEN 'hgetall' THEN RETURN coalesce((SELECT string_agg(field || '=' || value, ',' ORDER BY field)
                                         FROM memkv.hgetall(k)), '');
    WHEN 'zscore' THEN RETURN coalesce(memkv.zscore(k, a)::text, '-');
    WHEN 'zrank' THEN RETURN coalesce(memkv.zrank(k, a)::text, '-');
    WHEN 'zcard' THEN RETURN memkv.zcard(k)::text;
    WHEN 'zcount' THEN RETURN memkv.zcount(k, 1, 3)::text;
    WHEN 'zrange' THEN RETURN coalesce((SELECT string_agg(member || '=' || score, ',' ORDER BY rank)
                                        FROM memkv.zrange(k, 0, -1)), '');
    WHEN 'sismember' THEN RETURN memkv.sismember(k, a)::text;
    WHEN 'scard' THEN RETURN memkv.scard(k)::text;
    WHEN 'smembers' THEN RETURN coalesce((SELECT string_agg(member, ',' ORDER BY o)
                                          FROM memkv.smembers(k) WITH ORDINALITY t(member, o)), '');
    WHEN 'llen' THEN RETURN memkv.llen(k)::text;
    WHEN 'lrange' THEN RETURN coalesce((SELECT string_agg(element, ',' ORDER BY pos)
                                        FROM memkv.lrange(k, 0, -1)), '');
    END CASE;
END $$;

-- The same, with an error as its SQLSTATE.
CREATE FUNCTION pg_temp.try(op text, k text, a text, b text) RETURNS text LANGUAGE plpgsql AS $$
BEGIN
    RETURN pg_temp.exec(op, k, a, b);
EXCEPTION WHEN OTHERS THEN
    RETURN 'error ' || SQLSTATE;
END $$;

-- Everything one key reads as, for comparing keys at the end.
CREATE FUNCTION pg_temp.dump(k text) RETURNS text LANGUAGE sql AS $$
    SELECT string_agg(op || ':' || pg_temp.try(op, k, 'm1', NULL), ' ' ORDER BY op)
    FROM unnest(ARRAY['get', 'exists', 'ttl', 'type', 'hgetall', 'zrange', 'smembers', 'lrange']) op
$$;

-- A random write or read of one of five keys. Each key is mostly used as one
-- kind of value (a string, a hash, a sorted set, a set, a list), sometimes as
-- any. Values are few, so that members, fields and scores repeat, sets empty,
-- and integers and non-integers mix.
CREATE FUNCTION pg_temp.random_op(OUT op text, OUT k text, OUT a text, OUT b text) LANGUAGE plpgsql AS $$
DECLARE
    families text[] := ARRAY[
        'set set setnx setxx incr incr incr decr get get exists ttl expire persist del ' ||
            'getdel getset getset getex getexp expireat expire0 delmany existsmany type strlen touch expiretime',
        'hset hset hdel hdel hincr hget hlen hgetall exists ttl expire persist del ' ||
            'hsetm hsetm hdelm hexists hstrlen hmget hkeys hvals type expireat expire0 expiretime',
        'zadd zadd zaddnx zaddxx zaddgt zincrby zrem zrem zremrange zscore zrank zcard zcount zrange exists ttl expire del ' ||
            'zaddm zaddm zremm zmscore zrevrange zrandall type touch',
        'sadd sadd srem srem srem sismember scard smembers exists ttl expire persist del get ' ||
            'saddm saddm sremm smismember srandall sinter sunion sdiff sintercard type delmany',
        'lpush rpush rpush llen lrange exists ttl expire del lpushm rpushm lindex lindex type existsmany'];
    keys text[] := ARRAY['a', 'b', 'c', 'd', 'e'];
    kk int := 1 + floor(random() * 5)::int;
    fam text[];
BEGIN
    k := keys[kk];
    IF random() < 0.15 THEN
        kk := 1 + floor(random() * 5)::int;     -- an op of another kind
    END IF;
    fam := string_to_array(families[kk], ' ');
    op := fam[1 + floor(random() * array_length(fam, 1))::int];
    a := 'm' || (1 + floor(random() * 4)::int);
    b := (1 + floor(random() * 4)::int)::text;
    IF op IN ('set', 'setnx', 'setxx', 'getset') THEN
        a := (ARRAY['1', '7', 'x', '40'])[1 + floor(random() * 4)::int];
    ELSIF op IN ('incr', 'decr') THEN
        a := (1 + floor(random() * 3)::int)::text;
    ELSIF op = 'hset' THEN
        b := (ARRAY['1', '5', 'y'])[1 + floor(random() * 3)::int];
    ELSIF op = 'zremrange' THEN
        a := floor(random() * 4)::text;
        b := (a::int + floor(random() * 3)::int)::text;
    ELSIF op IN ('lpush', 'rpush', 'lpushm', 'rpushm') THEN
        a := 'e' || floor(random() * 1000)::int;
    END IF;
END $$;

-- A run of writes and reads on keys prefixed T:, some caught (an error is a
-- result), some not (an error rolls back the block), and nested blocks, a third
-- of which roll back.
CREATE FUNCTION pg_temp.block(depth int) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    r record;
    res text;
BEGIN
    FOR i IN 1..(1 + floor(random() * 20)::int) LOOP
        IF depth < 4 AND random() < 0.15 THEN
            BEGIN
                PERFORM pg_temp.block(depth + 1);
                IF random() < 0.33 THEN
                    RAISE EXCEPTION 'roll back' USING ERRCODE = 'MK001';
                END IF;
            EXCEPTION WHEN OTHERS THEN
                NULL;
            END;
        ELSE
            SELECT * INTO r FROM pg_temp.random_op();
            IF depth = 0 OR random() < 0.5 THEN
                res := pg_temp.try(r.op, 'T:' || r.k, r.a, r.b);
            ELSE
                res := pg_temp.exec(r.op, 'T:' || r.k, r.a, r.b);
            END IF;
            INSERT INTO log (op, k, a, b, result) VALUES (r.op, r.k, r.a, r.b, res);
        END IF;
    END LOOP;
END $$;

-- What survived, replayed straight to the store on keys prefixed N:.
CREATE FUNCTION pg_temp.replay(round int) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
    r record;
    res text;
BEGIN
    SET LOCAL memkv.transactional = off;
    FOR r IN SELECT * FROM log ORDER BY n LOOP
        res := pg_temp.try(r.op, 'N:' || r.k, r.a, r.b);
        ASSERT res = r.result, format('seed %s, round %s, step %s: %s(%s, %s, %s) gave %s in the transaction, %s replayed',
                                      current_setting('memkv_t.seed'), round, r.n, r.op, r.k, r.a, r.b,
                                      r.result, res);
    END LOOP;
    FOR r IN SELECT unnest(ARRAY['a', 'b', 'c', 'd', 'e']) AS k LOOP
        ASSERT pg_temp.dump('T:' || r.k) = pg_temp.dump('N:' || r.k),
               format('seed %s, round %s, key %s: %s committed, %s replayed',
                      current_setting('memkv_t.seed'), round, r.k,
                      pg_temp.dump('T:' || r.k), pg_temp.dump('N:' || r.k));
    END LOOP;
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0, format('round %s: verify()', round);
END $$;

-- A seed can be given (psql -v seed=0.42) to repeat a run; failures name it.
\if :{?seed}
\else
SELECT round((random() * 2 - 1)::numeric, 6) AS seed \gset
\endif
\if :{?rounds}
\else
\set rounds 60
\endif
SELECT setseed(:'seed'::float8), set_config('memkv_t.seed', :'seed', false) \gset

-- (psql has no loop: each round is a transaction, then its replay)
\o /dev/null
SELECT format('BEGIN; SET LOCAL memkv.transactional = on; SELECT pg_temp.block(0); COMMIT; '
              'SELECT pg_temp.replay(%s); TRUNCATE log;', g)
FROM generate_series(1, :rounds) g \gexec
\o

SELECT memkv.flush() \gset

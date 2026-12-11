-- pgbench script: every client pops from one sorted set, one set and one
-- list, counts what it got, and notes each thing in a set. Everything must
-- come out exactly once: as many things noted as popped.
SELECT memkv.incr('zpops', count(*)), memkv.sadd('zseen', array_agg(member)) FROM memkv.zpopmin('pq', 3);
SELECT memkv.incr('spops', count(*)), memkv.sadd('sseen', array_agg(member)) FROM memkv.spop('pool', 2);
SELECT memkv.incr('lpops', count(*)), memkv.sadd('lseen', array_agg(element)) FROM memkv.lpop('queue', 2);
SELECT memkv.incr('lpops', count(*)), memkv.sadd('lseen', array_agg(element)) FROM memkv.rpop('queue', 1);

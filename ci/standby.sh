#!/bin/bash
# memkv on a hot standby: each server has a store of its own, and everything
# memkv does works on a standby, because none of it writes WAL or needs a
# transaction ID. This makes a primary and a streaming standby, runs every kind
# of function on the standby, drops a database on the primary and watches the
# standby's worker delete its keys, and promotes the standby with a session
# connected.
#
#   ci/standby.sh /path/to/the/postgres/install/prefix
#
# memkv must already be installed in that prefix (ci/assert.sh does both).
# The servers are throwaway ones on unix sockets, removed afterwards.
set -uo pipefail

PREFIX=${1:?usage: ci/standby.sh /path/to/the/postgres/install/prefix}
export PATH="$PREFIX/bin:$PATH"
DIR=$(mktemp -d /tmp/memkv-sby.XXXXXX)
PPORT=$((${PGPORT:-54324} + 7))      # (not the port of a server ci/assert.sh may have running)
SPORT=$((PPORT + 1))
stop() {
    pg_ctl -D "$DIR/standby" -m immediate stop >/dev/null 2>&1
    pg_ctl -D "$DIR/primary" -m immediate stop >/dev/null 2>&1
    rm -rf "$DIR"
}
trap stop EXIT
unset PGDATABASE PGHOST PGPORT PGUSER

on_primary() { psql -X -q -v ON_ERROR_STOP=1 -h "$DIR" -p "$PPORT" -d "${DB:-postgres}" "$@"; }
on_standby() { psql -X -q -v ON_ERROR_STOP=1 -h "$DIR" -p "$SPORT" -d "${DB:-postgres}" "$@"; }
# wait until the standby has replayed everything the primary has written
caught_up() {
    local lsn
    lsn=$(on_primary -Atc "SELECT pg_current_wal_lsn()") || return 1
    for _ in $(seq 1 100); do
        [ "$(on_standby -Atc "SELECT pg_last_wal_replay_lsn() >= '$lsn'")" = "t" ] && return 0
        sleep 0.1
    done
    echo "the standby did not catch up" >&2
    return 1
}
fail=0
check() {   # name, then a command that must succeed
    local name=$1
    shift
    if out=$("$@" 2>&1 >/dev/null); then echo "PASS  standby: $name"
    else echo "FAIL  standby: $name"; printf '%s\n' "$out" | head -12; fail=1; fi
}

common="-c unix_socket_directories=$DIR -c listen_addresses='' -c max_connections=50"
initdb -D "$DIR/primary" -U postgres -A trust -E UTF8 --no-locale >/dev/null || exit 1
pg_ctl -D "$DIR/primary" -l "$DIR/primary.log" -w \
    -o "-c port=$PPORT $common -c wal_level=replica -c max_wal_senders=4" start >/dev/null || exit 1
export PGUSER=postgres
on_primary <<'SQL' || exit 1
CREATE EXTENSION memkv;
SELECT memkv.set('where', 'primary') \gset
CREATE TABLE facts (id int PRIMARY KEY, body text);
INSERT INTO facts SELECT g, 'fact ' || g FROM generate_series(1, 100) g;
SQL
pg_basebackup -h "$DIR" -p "$PPORT" -D "$DIR/standby" -R -X stream >/dev/null || exit 1
pg_ctl -D "$DIR/standby" -l "$DIR/standby.log" -w \
    -o "-c port=$SPORT $common -c hot_standby=on" start >/dev/null || exit 1
caught_up || exit 1

run_standby() { on_standby -f - ; }

check "every kind of function works in recovery" run_standby <<'SQL'
DO $$
DECLARE
    pid int;
BEGIN
    ASSERT pg_is_in_recovery(), 'this is not a standby';
    ASSERT memkv.get('where') IS NULL, 'a key set on the primary is not on the standby';
    ASSERT memkv.set('where', 'standby', interval '1 hour') AND memkv.get('where') = 'standby';
    ASSERT memkv.incr('n') = 1 AND memkv.decr('n', 3) = -2 AND memkv.getset('g', 'a') IS NULL AND memkv.getdel('g') = 'a';
    ASSERT memkv.hset('h', ARRAY['a', 'b'], ARRAY['1', '2']) = 2 AND memkv.hincr('h', 'a') = 2 AND
           memkv.hmget('h', ARRAY['a', 'x']) = ARRAY['2', NULL];
    ASSERT memkv.zadd_many('z', ARRAY['a', 'b', 'c'], ARRAY[1, 2, 3]) = 3 AND memkv.zrank('z', 'c') = 2 AND
           (SELECT member FROM memkv.zpopmin('z')) = 'a';
    ASSERT memkv.sadd('s', ARRAY['a', 'b']) = 2 AND (SELECT count(*) FROM memkv.sinter(ARRAY['s', 's'])) = 2 AND
           (SELECT count(*) FROM memkv.spop('s')) = 1;
    ASSERT memkv.rpush('l', ARRAY['a', 'b', 'c']) = 3 AND memkv.lpop('l') = 'a' AND memkv.ltrim('l', 0, 0) = 1;
    ASSERT memkv.rate_limit('rl', 2, interval '1 hour') AND memkv.rate_limit('rl', 2, interval '1 hour') AND
           NOT memkv.rate_limit('rl', 2, interval '1 hour'), 'a limiter of two';
    ASSERT memkv.expire('l', interval '0') AND memkv.type('l') IS NULL AND memkv.dbsize() = 6 AND
           (SELECT count(*) FROM memkv.scan('?')) = 4;
    -- get or compute, from a table that was replicated
    ASSERT memkv.fetch('fact:7', 'SELECT body FROM facts WHERE id = 7', interval '1 hour') = 'fact 7' AND
           memkv.fetch('fact:7', 'SELECT 1/0') = 'fact 7', 'fetch computes once on the standby';
    -- the worker runs here too
    FOR i IN 1..100 LOOP
        SELECT worker_pid INTO pid FROM memkv.info();
        EXIT WHEN pid IS NOT NULL;
        PERFORM pg_sleep(0.1);
    END LOOP;
    ASSERT pid IS NOT NULL, 'the background worker did not start on the standby';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;
SQL

check "writes commit with the transaction, and not after a rollback" run_standby <<'SQL'
BEGIN;
SET LOCAL memkv.transactional = on;
SELECT memkv.set('tx', 'committed'), memkv.incr('n', 10), memkv.rpush('q', 'job') \gset
DO $$ BEGIN ASSERT memkv.get('tx') = 'committed' AND memkv.get('n') = '8', 'a transaction reads its own writes'; END $$;
COMMIT;
BEGIN;
SET LOCAL memkv.transactional = on;
SELECT memkv.set('tx', 'rolled back'), memkv.del('n'), memkv.rpush('q', 'never') \gset
ROLLBACK;
DO $$
BEGIN
    ASSERT memkv.get('tx') = 'committed' AND memkv.get('n') = '8' AND memkv.llen('q') = 1;
END $$;
SQL

check "the primary's store is its own" on_primary -f - <<'SQL'
DO $$
BEGIN
    ASSERT memkv.get('where') = 'primary' AND memkv.dbsize() = 1 AND memkv.get('tx') IS NULL,
           'what the standby wrote is not on the primary';
END $$;
SQL

# A database dropped on the primary: the standby's worker deletes the keys the
# standby had for it, once the drop has been replayed.
on_primary -c "CREATE DATABASE doomed" || exit 1
DB=doomed on_primary -c "CREATE EXTENSION memkv" || exit 1
caught_up || exit 1
DB=doomed on_standby -c "SELECT memkv.mset(array_agg('k' || g), array_agg('v'::text)) FROM generate_series(1, 3000) g" >/dev/null || exit 1
before=$(on_standby -Atc "SELECT total_keys FROM memkv.info()")
on_primary -c "DROP DATABASE doomed WITH (FORCE)" || exit 1
caught_up || exit 1
check "a database dropped on the primary takes its keys on the standby with it" on_standby -v before="$before" -f - <<'SQL'
SELECT set_config('memkv_t.before', :'before', false) \gset
DO $$
DECLARE
    n bigint;
BEGIN
    FOR i IN 1..300 LOOP
        SELECT total_keys INTO n FROM memkv.info();
        EXIT WHEN n = current_setting('memkv_t.before')::bigint - 3000;
        PERFORM pg_sleep(0.1);
    END LOOP;
    ASSERT n = current_setting('memkv_t.before')::bigint - 3000,
           format('30 seconds after the drop, the standby holds %s keys, of %s before it', n,
                  current_setting('memkv_t.before'));
    ASSERT memkv.get('where') = 'standby';
END $$;
SQL

# Promotion, with a session connected: the store, the worker and the session
# carry on, and now tables can be written too.
check "the store, the worker and a session carry on through a promotion" run_standby <<'SQL'
SELECT worker_pid AS worker FROM memkv.info() \gset
SELECT pg_promote(true, 60) AS promoted \gset
SELECT set_config('memkv_t.worker', :'worker', false), set_config('memkv_t.promoted', :'promoted', false) \gset
DO $$
BEGIN
    ASSERT current_setting('memkv_t.promoted')::boolean AND NOT pg_is_in_recovery(), 'the standby was not promoted';
    ASSERT memkv.get('where') = 'standby' AND memkv.get('tx') = 'committed' AND memkv.llen('q') = 1,
           'the keys it had as a standby';
    ASSERT (SELECT worker_pid FROM memkv.info()) = current_setting('memkv_t.worker')::int, 'the same worker';
    ASSERT memkv.incr('n') = 9 AND memkv.lpop('q') = 'job';
END $$;
CREATE TABLE written_after_promotion AS SELECT memkv.get('where') AS said;
BEGIN;
SET LOCAL memkv.transactional = on;
INSERT INTO written_after_promotion VALUES ('with a row');
SELECT memkv.set('row', 'and its key') \gset
COMMIT;
DO $$
BEGIN
    ASSERT (SELECT count(*) FROM written_after_promotion) = 2 AND memkv.get('row') = 'and its key';
    ASSERT (SELECT count(*) FROM memkv.verify()) = 0;
END $$;
SQL

for log in primary standby; do
    if grep -q -E 'TRAP:|PANIC|terminated by signal' "$DIR/$log.log"; then
        echo "FAIL  standby: the $log's log has a crash or an assertion failure"
        grep -E 'TRAP:|PANIC|terminated by signal' "$DIR/$log.log" | head -5
        fail=1
    fi
done
exit $fail

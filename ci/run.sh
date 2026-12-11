#!/bin/bash
# Run the test suite against the memkv Docker image, the way a user gets it.
#
#   ci/run.sh                build memkv:ci-19 from the Dockerfile, then test it
#   PG_MAJOR=17 ci/run.sh    the same on PostgreSQL 17 (or 18)
#   ci/run.sh some:image     test an image you already have
#
# On PostgreSQL 19 (the default) it also starts a Valkey and checks memkv's
# answers against it (test/valkey/run.sh; needs python3).
#
# The official PostgreSQL image is not built with assertions, so the tests that
# need them (collision.sql, the damage tests in verify.sql, the exact leak check
# in the stress test) skip themselves here. ci/assert.sh runs those.
set -uo pipefail
cd "$(dirname "$0")/.."

if [ $# -eq 0 ]; then
    PG_MAJOR=${PG_MAJOR:-19}
    IMAGE=memkv:ci-$PG_MAJOR
    docker build --build-arg PG_MAJOR="$PG_MAJOR" -t "$IMAGE" . || exit 1
else
    IMAGE=$1
fi

NAME=memkv-ci-$$
trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT
docker run -d --name "$NAME" --shm-size=512m -e POSTGRES_PASSWORD=postgres \
    -v "$PWD/test:/test:ro" "$IMAGE" >/dev/null || exit 1
for _ in $(seq 1 60); do
    docker exec "$NAME" pg_isready -U postgres -q 2>/dev/null && break
    sleep 1
done
docker exec "$NAME" pg_isready -U postgres -q || { echo "server did not start" >&2; exit 1; }

psql() { docker exec -e PGUSER=postgres "$NAME" psql -X -v ON_ERROR_STOP=1 "$@"; }
psql -q -c "CREATE EXTENSION memkv" || exit 1

fail=0
# a test that hangs (a write that can't be cancelled, say) should fail, not stall the job
if command -v timeout >/dev/null; then limit="timeout 300"; else limit=""; fi
# (policies and worker come last: they fill a 9MB store with small keys, which grows the
# index past what the tests with a 1MB cap have room for)
for t in commands keys overwrite values strings hashes scope transactional tx_random fetch zset sets lists scan planner triggers rate_limit errors access verify collision upgrade dropdb eviction volatile reclaim policies worker; do
    if out=$($limit docker exec -e PGUSER=postgres "$NAME" psql -X -v ON_ERROR_STOP=1 -f "/test/$t.sql" 2>&1 >/dev/null); then
        echo "PASS  test/$t.sql"
    else
        echo "FAIL  test/$t.sql"
        printf '%s\n' "$out" | head -12
        fail=1
    fi
done

docker exec -e PGUSER=postgres "$NAME" bash /test/stress/run.sh 10 16 || fail=1

# The same random commands to a real Valkey and to memkv, replies compared. On
# one PostgreSQL version: what is compared is memkv's answers, not the server's.
if [ "${PG_MAJOR:-19}" = "19" ] && command -v python3 >/dev/null; then
    PSQL="docker exec -i -e PGUSER=postgres $NAME psql -X" bash test/valkey/run.sh || fail=1
fi

echo
if [ "$fail" -eq 0 ]; then echo "all tests passed"; else echo "tests FAILED"; fi
exit $fail

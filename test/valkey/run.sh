#!/bin/bash
# memkv against a real Valkey: test/valkey/diff.py for several seeds, with a
# Valkey started in Docker for the purpose (no persistence, a port on
# localhost) and removed afterwards.
#
#   test/valkey/run.sh                           psql as PG* say
#   PSQL="docker exec -i c psql -U postgres" test/valkey/run.sh
#   SEEDS="1 2 3" STEPS=5000 test/valkey/run.sh
#
# It empties the database's keys: use a scratch database. Needs python3 and
# Docker; VALKEY_IMAGE picks the image (default valkey/valkey:9.1: a set version,
# so that a new Valkey can't change the result by itself).
set -u
cd "$(dirname "$0")" || exit 2

NAME=memkv-diff-valkey-$$
IMG=${VALKEY_IMAGE:-valkey/valkey:9.1}
SEEDS=${SEEDS:-"1 2 3 4 5 6 7 8"}
STEPS=${STEPS:-3000}
PSQL=${PSQL:-"psql -X"}

docker run -d --rm --name "$NAME" -p 127.0.0.1::6379 "$IMG" \
    valkey-server --save "" --appendonly no --protected-mode no >/dev/null || exit 2
trap 'docker rm -f "$NAME" >/dev/null 2>&1' EXIT
port=$(docker port "$NAME" 6379/tcp | head -1 | sed 's/.*://')
for _ in $(seq 1 50); do
    docker exec "$NAME" valkey-cli ping 2>/dev/null | grep -q PONG && break
    sleep 0.1
done
echo "# $(docker exec "$NAME" valkey-server --version)"

fail=0
for seed in $SEEDS; do
    python3 diff.py --valkey "127.0.0.1:$port" --psql "$PSQL" --seed "$seed" --steps "$STEPS" || fail=1
done
exit $fail

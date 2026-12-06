#!/bin/bash
# bench/run.sh (memkv against an UNLOGGED table) and bench/valkey.sh, in
# interleaved rounds on Linux, and the median of each cell.
#
# Both run in Docker on one host, each driven from inside its own container:
# pgbench next to PostgreSQL over the unix socket, valkey-benchmark next to
# Valkey over loopback, so neither pays for Docker's network. No CPU limits.
# Run it on a quiet machine: nothing else should be busy.
#
#   bench/rounds.sh                                  3 rounds of 15 s per cell
#   ROUNDS=5 SECS=10 CLIENTS="1 16 64" bench/rounds.sh
#
# MEMKV_IMAGE (default memkv) is the Dockerfile's image: docker build -t memkv .
# Raw TSVs go to OUT (a new directory under bench/); the medians are printed,
# then bench/serverside.sql's per-operation costs from the last round.
set -u

HERE=$(cd "$(dirname "$0")" && pwd)
MEMKV_IMAGE=${MEMKV_IMAGE:-memkv}
ROUNDS=${ROUNDS:-3}
SECS=${SECS:-15}
CLIENTS=${CLIENTS:-"1 16 64"}
OUT=${OUT:-$HERE/rounds-$(date +%Y%m%d-%H%M%S)}
PG=bench-rounds-pg
mkdir -p "$OUT"

cleanup() { docker rm -f "$PG" >/dev/null 2>&1; }
trap cleanup EXIT

start_pg() {
    cleanup
    docker run -d --name "$PG" --shm-size=2g -e POSTGRES_PASSWORD=postgres \
        -v "$HERE":/bench:ro "$MEMKV_IMAGE" postgres \
        -c shared_buffers=1GB -c max_connections=200 -c memkv.max_memory=512MB >/dev/null || exit 1
    for _ in $(seq 1 60); do
        docker exec "$PG" pg_isready -U postgres -q 2>/dev/null && return
        sleep 1
    done
    echo "PostgreSQL did not start" >&2
    exit 1
}
pg_exec() { docker exec -u postgres -e PGHOST=/var/run/postgresql -e PGDATABASE=postgres "$PG" "$@"; }

{
    echo "# $(date -u +%Y-%m-%dT%H:%MZ)  rounds=$ROUNDS secs=$SECS clients=$CLIENTS image=$MEMKV_IMAGE"
    echo "# host: $(docker info --format '{{.OperatingSystem}}, {{.KernelVersion}}, {{.Architecture}}, {{.NCPU}} CPUs, {{.MemTotal}} bytes')"
} > "$OUT/info.txt"

for r in $(seq 1 "$ROUNDS"); do
    echo "round $r of $ROUNDS: PostgreSQL" >&2
    start_pg
    [ "$r" -eq 1 ] && pg_exec psql -X -Atq -c "SELECT version()" | sed 's/^/# /' >> "$OUT/info.txt"
    pg_exec bash /bench/run.sh "$SECS" "$CLIENTS" > "$OUT/pg-$r.tsv"
    if [ "$r" -eq "$ROUNDS" ]; then
        pg_exec psql -X -f /bench/serverside.sql 2>&1 | sed -n 's/^.*NOTICE:  //p' > "$OUT/serverside.txt"
    fi
    cleanup
    echo "round $r of $ROUNDS: Valkey" >&2
    bash "$HERE/valkey.sh" "$SECS" "$CLIENTS" > "$OUT/valkey-$r.tsv" 2>> "$OUT/info.txt"
done

# the median of each cell over the rounds
printf 'workload\tsystem\tclients\ttps\tp50_us\tp99_us\trounds\n' > "$OUT/median.tsv"
cat "$OUT"/pg-*.tsv "$OUT"/valkey-*.tsv | grep -v -e '^workload' -e '^#' | awk -F'\t' '
    $4 != "FAILED" { k = $1 "\t" $2 "\t" $3; n[k]++; tps[k, n[k]] = $4; p50[k, n[k]] = $5; p99[k, n[k]] = $6;
                     if (!(k in seen)) { seen[k] = 1; order[++m] = k } }
    function med(a, k, c,   v, i, j, t) {
        for (i = 1; i <= c; i++) v[i] = a[k, i]
        for (i = 1; i <= c; i++) for (j = i + 1; j <= c; j++) if (v[j] + 0 < v[i] + 0) { t = v[i]; v[i] = v[j]; v[j] = t }
        return v[int((c + 1) / 2)]
    }
    END {
        for (i = 1; i <= m; i++) {
            k = order[i]
            t1 = med(tps, k, n[k]); t2 = med(p50, k, n[k]); t3 = med(p99, k, n[k])
            printf "%s\t%s\t%s\t%s\t%d\n", k, t1, t2, t3, n[k]
        }
    }' | sort -t$'\t' -k1,1 -k3,3n -s >> "$OUT/median.tsv"

cat "$OUT/info.txt"
column -t -s$'\t' "$OUT/median.tsv"
echo
echo "# bench/serverside.sql, last round"
cat "$OUT/serverside.txt"

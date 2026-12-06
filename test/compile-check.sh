#!/bin/sh
# Type-check memkv's C files against whatever PostgreSQL pg_config points at,
# without building or installing anything. On PostgreSQL 17 and later that is
# a real check. On 16, which memkv doesn't support, the shim in test/compat
# declares the PostgreSQL 17 APIs that are missing, so the rest of the code can
# still be checked; that is not a substitute for building against 17+.
#   test/compile-check.sh                 PG_CONFIG=/path/to/pg_config test/compile-check.sh
set -e
cd "$(dirname "$0")/.."
PG_CONFIG=${PG_CONFIG:-pg_config}
num=$($PG_CONFIG --version | sed -E 's/^PostgreSQL ([0-9]+).*/\1/')
shim=""
if [ "$num" -lt 17 ]; then
    shim="-Itest/compat -DMEMKV_COMPILE_CHECK_SHIM"
    echo "PostgreSQL $num: checking with the shim in test/compat"
fi
for f in *.c; do
    ${CC:-gcc} -std=gnu11 -fsyntax-only -Wall -Wextra -Wno-unused-parameter \
      -Wno-missing-field-initializers -Wno-sign-compare \
      -Wmissing-prototypes -Wdeclaration-after-statement \
      $shim -I. -I"$($PG_CONFIG --includedir-server)" "$f"
done
echo "compile check passed (PostgreSQL $num)"

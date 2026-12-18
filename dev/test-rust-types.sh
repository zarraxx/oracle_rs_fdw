#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
results="${RESULT_DIR:-$project_root/test-results/m3-types-$(date +%Y%m%d-%H%M%S)}"
container="${ORACLE_CONTAINER:-oracle-fdw-baseline-20261104}"
container_cli="${CONTAINER_CLI:-podman}"
: "${PGHOST:?Use the dedicated test cluster}"
: "${PGPORT:?Use the dedicated test cluster}"
mkdir -p "$results"
# A dedicated BFILE fixture. The existing baseline container runs Oracle Free.
"$container_cli" exec "$container" bash -c "mkdir -p /tmp/rs_m3_fixture; printf '\\000\\001\\200\\377oracle-rs-fdw' > /tmp/rs_m3_fixture/fixture.bin"
"$container_cli" exec -i "$container" sqlplus -s / as sysdba > "$results/bfile-setup.log" <<'SQL'
WHENEVER SQLERROR EXIT FAILURE
ALTER SESSION SET CONTAINER=FREEPDB1;
CREATE OR REPLACE DIRECTORY RS_M3_DIR AS '/tmp/rs_m3_fixture';
GRANT READ ON DIRECTORY RS_M3_DIR TO SCOTT;
SQL
TEST_SQL="$project_root/tests/rust-types-import.sql" RESULT_DIR="$results" bash "$project_root/dev/test-rust-basic.sh"
db="oracle_rs_large_${BASHPID}"
createdb "$db"
if psql -X -d "$db" -f "$results/setup-rust.sql" -f "$project_root/tests/rust-large-values.sql" > "$results/large-values.log" 2>&1; then
    dropdb "$db"
else
    printf 'FAILED: %s; database %s retained\n' "$results/large-values.log" "$db" >&2
    tail -20 "$results/large-values.log"
    exit 1
fi
${CC:-cc} -std=c11 -Wall -Wextra -Werror -I"$project_root/include" \
    "$project_root/tests/rsdk-lob.c" "$project_root/sdk/target/release/liboracle_rs_fdw_sdk.a" \
    -ldl -lpthread -lm -o "$results/rsdk-lob"
"$results/rsdk-lob" > "$results/lob-abi.log" 2>&1
printf 'PASS: non-GIS types, IMPORT, BFILE and large values: %s\n' "$results"

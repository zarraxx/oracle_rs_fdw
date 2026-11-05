#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
results="${RESULT_DIR:-$project_root/test-results/m1-20261105}"
: "${PGHOST:?Set PGHOST for the dedicated test cluster}"
: "${PGPORT:?Set PGPORT for the dedicated test cluster}"
mkdir -p "$results"
db="oracle_rs_fdw_m1_${BASHPID}"
createdb "$db"
# No preexisting database is dropped. Keep failures for diagnosis.
if psql -X -d "$db" -v rust_library="$project_root/build/rust/oracle_rs_fdw" \
    -f "$project_root/tests/rust-m1.sql" > "$results/pg-bridge.log" 2>&1; then
    dropdb "$db"
    printf 'PASS: Rust M1 PG bridge, original FDW coexistence and error recovery\n'
else
    printf 'FAILED: inspect %s/pg-bridge.log; database %s retained\n' "$results" "$db" >&2
    exit 1
fi

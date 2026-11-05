#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
results="${RESULT_DIR:-$project_root/test-results/m0-20261104}"
mkdir -p "$results"

# Run against the dedicated test cluster: source the workspace baseline env.sh
# first, or explicitly provide equivalent PGHOST/PGPORT/PGUSER values.
: "${PGHOST:?Set PGHOST for the dedicated test cluster}"
: "${PGPORT:?Set PGPORT for the dedicated test cluster}"
for order in legacy_first rs_first; do
    db="oracle_rs_fdw_coexist_$order"
    exists=$(psql -XAt -d postgres -v ON_ERROR_STOP=1 \
        -c "SELECT coalesce(shobj_description(oid, 'pg_database'), '') FROM pg_database WHERE datname = '$db'")
    if [[ "$exists" == 'oracle_rs_fdw M0 coexist test' ]]; then
        dropdb "$db"
    fi
    # Existing databases without our marker are never dropped; createdb fails.
    createdb "$db"
    psql -X -d postgres -v ON_ERROR_STOP=1 \
        -c "COMMENT ON DATABASE $db IS 'oracle_rs_fdw M0 coexist test'" >/dev/null
    if [[ "$order" == rs_first ]]; then
        first=true
        remote=RSFDW_M0_RS_FIRST
    else
        first=false
        remote=RSFDW_M0_LEGACY_FIRST
    fi
    psql -X -d "$db" -v rs_first="$first" -v remote_table="$remote" \
        -f "$project_root/tests/coexist.sql" > "$results/coexist-$order.log" 2>&1
    printf 'PASS: %s (one backend, both extensions)\n' "$order"
done

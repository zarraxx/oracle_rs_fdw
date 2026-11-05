#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
results="${RESULT_DIR:-$project_root/test-results/m2-basic-$(date +%Y%m%d-%H%M%S)}"
: "${PGHOST:?Use the dedicated test cluster}"
: "${PGPORT:?Use the dedicated test cluster}"
mkdir -p "$results"
# Sequential runs deliberately share only two explicitly named Oracle test tables.
# Databases are newly created; failures are retained for diagnosis.
for backend in oci rust; do
    db="oracle_rs_basic_${backend}_${BASHPID}"
    createdb "$db"
    python3 "$project_root/dev/test-setup.py" "$project_root" "$backend" > "$results/setup-$backend.sql"
    if psql -X -d "$db" -v ON_ERROR_STOP=1 -f "$results/setup-$backend.sql" -f "${TEST_SQL:-$project_root/tests/rust-basic.sql}" > "$results/$backend.log" 2>&1; then
        dropdb "$db"
    else
        printf 'FAILED: %s; database %s retained\n' "$results/$backend.log" "$db" >&2
        tail -20 "$results/$backend.log"
        exit 1
    fi
done
# Compare results, command tags, plans, SQLSTATEs and notices, excluding filenames
# in psql notices (which both runs share). Differences must be reviewed.
diff -u "$results/oci.log" "$results/rust.log" > "$results/oci-vs-rust.diff" || {
    cat "$results/oci-vs-rust.diff"
    exit 1
}
printf 'PASS: OCI and Rust basic-type suites have identical output: %s\n' "$results"

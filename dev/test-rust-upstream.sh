#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
results="${RESULT_DIR:-$project_root/test-results/m3-upstream-$(date +%Y%m%d-%H%M%S)}"
: "${PGHOST:?Use the dedicated test cluster}"
: "${PGPORT:?Use the dedicated test cluster}"
mkdir -p "$results"
# Upstream deliberately exercises errors. Compare SQLSTATEs and all results.
# Keep its source unchanged; remove setup already supplied by test-setup.py
# and the three GIS-only object preparation blocks from this temporary copy.
python3 - "$project_root" "$BASHPID" > "$results/upstream.sql" <<'PY'
from pathlib import Path
import re,sys
root=Path(sys.argv[1])
s=(root/'sql/oracle_rs_fdw.sql').read_text()
s=re.sub(r'CREATE EXTENSION oracle_rs_fdw;\n','',s)
s=re.sub(r'CREATE SERVER oracle .*?;\n','',s)
s=re.sub(r'CREATE USER MAPPING .*?;\n','',s)
s=re.sub(r"DO\n\$\$BEGIN\n   SELECT oracle_rs_fdw_execute\('oracle', 'DROP TABLE scott.gis PURGE'\);.*?END;\$\$;",'',s,flags=re.S)
s=re.sub(r"SELECT oracle_rs_fdw_execute\(\n          'oracle',\n          E'CREATE TABLE scott.gis .*?       \);",'',s,flags=re.S)
s=re.sub(r"SELECT oracle_rs_fdw_execute\(\n          'oracle',\n          E'BEGIN\\n'\n          '   DBMS_STATS.GATHER_TABLE_STATS \(''SCOTT'', ''GIS''.*?       \);",'',s,flags=re.S)
assert 'scott.gis' not in s and "''GIS''" not in s
s=s.replace('duff','rs_upstream_duff_'+sys.argv[2])
s=s.replace('EXPLAIN (VERBOSE on, COSTS off) SELECT * FROM shorty;', 'SELECT * FROM shorty;\nEXPLAIN (VERBOSE on, COSTS off) SELECT * FROM shorty;')
print('\\set ON_ERROR_STOP off\n\\set VERBOSITY sqlstate')
print(s)
print('\\set ON_ERROR_STOP on')
print((root/'sql/oracle_rs_import.sql').read_text())
print((root/'sql/oracle_rs_join.sql').read_text())
PY
for backend in oci rust; do
    db="oracle_rs_upstream_${backend}_${BASHPID}"
    createdb "$db"
    python3 "$project_root/dev/test-setup.py" "$project_root" "$backend" > "$results/setup-$backend.sql"
    if psql -X -d "$db" -f "$results/setup-$backend.sql" -f "$results/upstream.sql" > "$results/$backend.log" 2>&1; then
        dropdb "$db"
    else
        printf 'FAILED: %s; database %s retained\n' "$results/$backend.log" "$db" >&2
        exit 1
    fi
done
diff -u "$results/oci.log" "$results/rust.log" > "$results/oci-vs-rust.diff" || {
    cat "$results/oci-vs-rust.diff"
    exit 1
}
python3 - "$results/oci.log" <<'PY'
import re,sys
from pathlib import Path
actual=re.findall(r'ERROR:  ([A-Z0-9]{5})',Path(sys.argv[1]).read_text())
expected=['HV00L','23505','HV00L','HV00L','22021','HV004','HV004','42704']
assert actual==expected, (actual,expected)
PY
printf 'PASS: upstream non-GIS SQL, IMPORT and JOIN match OCI: %s\n' "$results"

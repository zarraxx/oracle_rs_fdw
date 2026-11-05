#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
workspace_root="$(dirname "$project_root")"
pg_config="${PG_CONFIG:-$workspace_root/postgresql18_dist-x86_64-unknown-linux-gnu/bin/pg_config}"
oracle_home="${ORACLE_HOME:-$workspace_root/test-results/oracle_fdw_baseline_20261104/runtime/vendor/instantclient_23_26}"
build_dir="${BUILD_DIR:-$project_root/build/oci}"

[[ -x "$pg_config" ]] || { printf 'Set PG_CONFIG to an executable pg_config.\n' >&2; exit 2; }
[[ -f "$oracle_home/sdk/include/oci.h" ]] || { printf 'Set ORACLE_HOME to Instant Client Basic + SDK.\n' >&2; exit 2; }
mkdir -p "$build_dir"
# The supplied distribution records a build-time /opt compiler and sysroot.
# Use the host compiler for this development build, without editing PGXS.
exec make -C "$build_dir" -f "$project_root/Makefile" \
    PG_CONFIG="$pg_config" ORACLE_HOME="$oracle_home" \
    CC="${CC:-clang}" \
    CFLAGS="${CFLAGS:--O2 -fno-strict-aliasing -fwrapv -Wall -Wmissing-prototypes -Wpointer-arith -Wdeclaration-after-statement} -I$project_root/dev/compat" \
    LDFLAGS="${LDFLAGS:--Wl,--as-needed}" "$@"

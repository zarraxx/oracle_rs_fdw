#!/usr/bin/env bash
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
workspace_root="$(dirname "$project_root")"
pg_config="${PG_CONFIG:-$workspace_root/postgresql18_dist-x86_64-unknown-linux-gnu/bin/pg_config}"
build_dir="${BUILD_DIR:-$project_root/build/rust}"
mkdir -p "$build_dir"
exec make -C "$build_dir" -f "$project_root/Makefile" BACKEND=rust \
    PG_CONFIG="$pg_config" CC="${CC:-clang}" \
    CFLAGS="${CFLAGS:--O2 -fno-strict-aliasing -fwrapv -Wall -Wmissing-prototypes -Wpointer-arith -Wdeclaration-after-statement} -I$project_root/dev/compat" \
    LDFLAGS="${LDFLAGS:--Wl,--as-needed}" "$@"

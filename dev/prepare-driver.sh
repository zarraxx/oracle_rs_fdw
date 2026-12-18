#!/usr/bin/env bash
# Apply only the reviewed FDW adapter patch to the pinned sibling driver.
set -euo pipefail
project_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
driver_root="$(dirname "$project_root")/rust-oracledb"
patch_file="$project_root/dev/patches/rust-oracledb-beta7.patch"
expected=fca611c868ecf537ea686143fcea6242179830a0
actual=$(git -C "$driver_root" rev-parse HEAD)
if [[ "$actual" != "$expected" ]]; then
    printf 'Driver revision mismatch: expected %s, found %s. Review %s before upgrading.\n' "$expected" "$actual" "$patch_file" >&2
    exit 1
fi
if git -C "$driver_root" apply --reverse --check "$patch_file" 2>/dev/null; then
    exit 0
fi
if git -C "$driver_root" apply --check "$patch_file"; then
    git -C "$driver_root" apply "$patch_file"
else
    printf 'Driver patch conflicts with local changes. Review %s; no files were changed by this script.\n' "$patch_file" >&2
    exit 1
fi

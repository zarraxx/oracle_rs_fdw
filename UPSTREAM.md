# Upstream provenance and attribution

**Most of the FDW implementation in oracle_rs_fdw is inherited from
[oracle_fdw](https://github.com/laurenz/oracle_fdw), maintained by Laurenz Albe
with its contributors.** This includes the PostgreSQL planner integration,
expression translation, SQL pushdown, transaction callbacks, type conversion,
and the original OCI backend and regression suite.

- Upstream: https://github.com/laurenz/oracle_fdw
- Development base: tag `ORACLE_FDW_2_9_0`
- Base commit: `3ea9a4522c445c15c741d4f2bc89bccde740d283`
- GitHub fork: https://github.com/zarraxx/oracle_rs_fdw
- Development branch: `rust`
- Remotes: `origin` for this fork; `upstream` for laurenz/oracle_fdw

The original README is retained unchanged as
[UPSTREAM_README.md](UPSTREAM_README.md). Upstream [LICENSE](LICENSE), copyright
notices, CHANGELOG and TODO are preserved. The fork retains the upstream Git
ancestry; the original checkout used a shallow clone of the release tag.

This fork adds an independent oracle_rs_fdw extension/FDW identity, ELF symbol
isolation for coexistence, a Rust static-library micro SDK, oracle_rust_utils.c
as a C ABI bridge, non-GIS type and IMPORT support through the Rust backend,
and active cancellation/recovery. Development tests and design records are in
[README.md](README.md) and [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md).
The original OCI implementation is retained as oracle_oci_utils.c.

The Rust backend uses [Oracle's rust-oracledb](https://github.com/oracle/rust-oracledb)
at tag `v26.0.0-beta.7` (`fca611c868ecf537ea686143fcea6242179830a0`), with the changes distributed as
[dev/patches/rust-oracledb-beta7.patch](dev/patches/rust-oracledb-beta7.patch).
The remaining patch is reviewed against beta.7; upstream fixes are not duplicated.
See [the migration record](docs/UPSTREAM_BETA7.md) for its retained scope. The driver's original
copyright and dual UPL-1.0 / Apache-2.0 license apply to driver-derived code;
copies of its [license](dev/patches/rust-oracledb-LICENSE.txt) and
[notice](dev/patches/rust-oracledb-NOTICE.txt) are included alongside the patches.
The new driver interrupt module is marked with the same SPDX license expression.

Upstream SQL/expected copies receive namespace changes and corresponding psql
header widths. Existing upstream/version differences are documented rather than
hidden by rewriting expected results. Tests and documented support limits refer
to the Rust backend where stated; Windows/macOS are outside the current scope.

# oracle_rs_fdw

基于 [laurenz/oracle_fdw](https://github.com/laurenz/oracle_fdw) 2.9.0 的开发 fork。**本项目的大部分 FDW 代码和功能来自原 oracle_fdw 及其贡献者**，包括 PG 规划、SQL 下推、表达式翻译、事务回调和类型转换。原项目版权、许可证及 Git 历史予以保留，来源见 [UPSTREAM.md](UPSTREAM.md)。

Most of this project's FDW implementation comes from **oracle_fdw** by Laurenz Albe and its contributors. This fork builds on their work, preserving the upstream license and copyright notices. Our additions are the coexisting `oracle_rs_fdw` identity, a Rust static-library micro SDK based on [Oracle's rust-oracledb](https://github.com/oracle/rust-oracledb), a C ABI bridge, cancellation/recovery, and development tests and documentation.

目标是保留 PG 侧 FDW 和内部 C ABI，以 rust-oracledb 微型 SDK 替换 OCI，不使用 pgrx。

**已实现非 GIS 类型、IMPORT FOREIGN SCHEMA 和主动取消。查询、DML/RETURNING、事务及导入通过真实 Oracle 对照测试；取消及协议恢复见 [M4 记录](docs/M4_CANCEL.md)。默认构建仍为 OCI，Rust 使用 BACKEND=rust。** 初始开发平台为 Linux x86_64 / PostgreSQL 18；Rust 首阶段不实现 GIS。上游许可证和版权保留于 [LICENSE](LICENSE)。

## 与原版共存

```sql
CREATE EXTENSION oracle_fdw;
CREATE EXTENSION oracle_rs_fdw;
SELECT oracle_diag();
SELECT oracle_rs_fdw_diag();
```

| 身份 | 原版 | 新 fork |
| --- | --- | --- |
| 扩展/FDW | oracle_fdw | oracle_rs_fdw |
| 共享库 | oracle_fdw.so | oracle_rs_fdw.so |
| handler/validator | oracle_fdw_handler / oracle_fdw_validator | oracle_rs_fdw_handler / oracle_rs_fdw_validator |
| 诊断 | oracle_diag | oracle_rs_fdw_diag |
| 执行无结果 SQL | oracle_execute | oracle_rs_fdw_execute |
| 关闭连接 | oracle_close_connections | oracle_rs_fdw_close_connections |
| 新扩展 SQL 版本 | — | 0.1.0 |

在同一 schema 中安装时函数名也不冲突。新共享库通过 ELF 导出表将 oracleXXX 内部 ABI 局部化，避免与已加载原版相互绑定。两套 FDW 的 server、mapping、外表和连接缓存分别建立；跨两个 FDW 的写入不具有分布式原子提交保证。

## 构建 Rust 分支

当前开发分支为 `rust`，仅面向 Linux x86_64/AArch64/RISC-V64/LoongArch64。运行验收目前在 Linux x86_64 / PostgreSQL 18 完成。需要 Rust 1.89+、C 编译器及目标 PostgreSQL 的开发头文件/PGXS。Rust 后端不需要 Oracle Instant Client。

两个仓库应放在同一父目录；驱动固定到指定 commit，再应用本仓库中的累计补丁：

```bash
git clone --branch rust https://github.com/zarraxx/oracle_rs_fdw.git
git clone https://github.com/oracle/rust-oracledb.git
git -C rust-oracledb checkout fca611c868ecf537ea686143fcea6242179830a0
cd oracle_rs_fdw
bash dev/prepare-driver.sh
cargo fetch --locked --manifest-path sdk/Cargo.toml
PG_CONFIG="$(command -v pg_config)" bash dev/build-rust.sh -j2
```

驱动基于官方 **26.0.0-beta.7**，仅应用 [必要补丁](dev/patches/rust-oracledb-beta7.patch)；采用的上游实现、保留原因和升级验证见 [beta.7 升级记录](docs/UPSTREAM_BETA7.md)。

开发库产物为 `build/rust/oracle_rs_fdw.so`。构建默认使用 Cargo offline/locked，因此首次构建前需要上面的 fetch。安装 Rust 后端可执行 `PG_CONFIG="$(command -v pg_config)" bash dev/build-rust.sh install`。默认直接运行 make 仍选择 OCI 后端。

## 构建 OCI 开发基线

需要 PostgreSQL 18 开发头文件、PGXS、C 编译器、Oracle Instant Client Basic + SDK。当前工作区已准备好 23.26.4 客户端。不要使用已知存在 LOB 问题的 Client 21 作为测试基线。

```bash
bash dev/build-oci.sh -j2
# 显式安装本项目新增的 .so/control/SQL，不覆盖 oracle_fdw 文件。
bash dev/build-oci.sh install
```

开发脚本默认使用旁边的 PG 发行版和测试客户端目录；可用 `PG_CONFIG`、`ORACLE_HOME`、`BUILD_DIR`、`CC`、`CFLAGS`、`LDFLAGS` 覆盖。脚本为该发行版的旧构建机路径和 xlocale 头文件提供宿主适配，不修改 PGXS。具备原构建环境的使用者也可直接 `make PG_CONFIG=... ORACLE_HOME=...`。

设计、实施阶段和验收要求见 [开发设计](docs/DEVELOPMENT.md)。上游原始说明保存在 [UPSTREAM_README.md](UPSTREAM_README.md)，其中名称和安装步骤是原版的历史说明。

静态库的 [API/ABI 草案](docs/STATICLIB_ABI.md) 与 [C 头文件](include/rsdk.h) 面向 Linux x86_64/AArch64/RISC-V64/LoongArch64，暂不考虑 Windows/macOS。新兼容层为 `oracle_rust_utils.c`，原实现保留为 `oracle_oci_utils.c`。通过 `bash dev/build-rust.sh -j2` 构建 Rust 开发库，支持范围、依赖和验证方法见 [M3 实现记录](docs/M3_TYPES_IMPORT.md)。当前 capabilities=0x7f；主动取消通过 TCP 验收，GIS 未实现，TCPS 尚未验收。构建会检查并应用固定 revision 的驱动补丁。


## 自动集成测试

GitHub Actions [Oracle integration](https://github.com/zarraxx/oracle_rs_fdw/actions/workflows/integration.yml) 在 `rust` 分支 push、PR 和手动运行时启动。它下载指定的 PG 18.6 发行包，启动独立 Oracle Docker 容器，自动授权、初始化 PG、构建 Rust 扩展并执行上游主 SQL（非 GIS）、IMPORT 和 JOIN，与发行包内原版 OCI `oracle_fdw` 的实际输出严格对照。

类型/大值、事务、共存和取消也会执行，失败时上传 SQL、日志和 diff。流程及固定依赖见 [CI 说明](docs/CI_INTEGRATION.md)。

## 测试

基础类型对比：`source ../tests/oracle_fdw_baseline/env.sh` 后执行 `bash dev/test-rust-basic.sh`。脚本顺序运行原 OCI 和 Rust 两个独立数据库，对同一份基础用例输出做严格 diff；不覆盖安装库。

非 GIS 类型、导入和大值：`bash dev/test-rust-types.sh`；上游主 SQL 与导入对照：`bash dev/test-rust-upstream.sh`。范围与测试资源见 [M3 记录](docs/M3_TYPES_IMPORT.md)。主动取消专项运行 `python3 dev/test-rust-cancel.py`，方法和边界见 [M4 记录](docs/M4_CANCEL.md)。

新 fork 的四套 SQL/expected 从上游机械重命名，分别为 oracle_rs_fdw、oracle_rs_gis、oracle_rs_import、oracle_rs_join；使用独立测试库 `oracle_rs_fdw_regression`。OCI 基线仍保留 GIS，用于确认改名没有破坏原功能；Rust 阶段另外划定非 GIS 验收范围。

在本工作区可先 `source ../tests/oracle_fdw_baseline/env.sh`，再执行 `bash dev/test-coexist.sh`；它在两个专用数据库中验证原版/新版两种加载顺序，每次都只用一个 backend，并检查独立会话、交叉读写、事务和关闭缓存的隔离。

已完成的结果见 [M0 验证记录](docs/M0_VALIDATION.md)：双顺序共存通过；四组输出经名称和表头宽度转换后，与先前原版实际输出逐字节一致。原有 5 处版本差异仍保留，原样 pg_regress 为 2 组通过、2 组不一致。

`make installcheck` 需要 PostgreSQL 服务端继承正确的 TWO_TASK 和 Oracle 客户端库路径，并按上游说明准备 Oracle 测试用户。现有 PG 18 / Oracle 26ai 组合存在上游 expected 的诊断和计划差异，应记录原始 diff，不能修改 expected 将其掩盖。

GitHub 仓库：[zarraxx/oracle_rs_fdw](https://github.com/zarraxx/oracle_rs_fdw)，开发分支 `rust`。`origin` 指向此 fork，`upstream` 指向原 [oracle_fdw](https://github.com/laurenz/oracle_fdw)。

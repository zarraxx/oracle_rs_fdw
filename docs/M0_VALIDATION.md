# M0 共存基线验证记录

日期：2026-11-04。源码基点为 upstream tag ORACLE_FDW_2_9_0，commit `3ea9a4522c445c15c741d4f2bc89bccde740d283`。建立 fork 时，已确认它与工作区下载的原版源码目录全部 27 个文件完全一致。

本阶段只完成命名隔离和可运行的 OCI 对照基线，**未实现 Rust SDK**。

## 构建与安装

- Linux x86_64，宿主 clang 19.1.7；PG 18.6 发行版头文件及 PGXS。
- Oracle Instant Client Basic + SDK 23.26.4；SDK ZIP SHA256 为 `75b7b72c378693eca8f3e0502f2d035612baec43be1e75760839cc87c437fb01`。
- `bash dev/build-oci.sh -j2` 编译通过。开发脚本覆盖原 PGXS 中失效的 /opt 编译器/sysroot 路径，并提供局部 xlocale.h 兼容头；发行版 PGXS 和头文件未修改。
- `bash dev/build-oci.sh install` 安装本项目独立文件；原版 oracle_fdw.so 的 SHA256 仍为 `3a0629eb35b926548a978e20245b620f720b1e2ac95b4eda4cd60ad68696af0a`。
- `nm -D --defined-only` 中，新模块仅公开 PG magic/init、5 个新 SQL 函数及其 5 个 pg_finfo 入口；oracleXXX 内部符号没有全局动态导出。
- `BACKEND=rust` 请求明确失败，避免误以为当前已使用 Rust。

构建/安装日志和二进制校验位于本工作区 [test-results/m0-20261104](../test-results/m0-20261104/)，该目录由 Git 忽略。

## 同 backend 共存专项

通过 [tests/coexist.sql](../tests/coexist.sql) 和 [dev/test-coexist.sh](../dev/test-coexist.sh) 在两个独立测试数据库中执行；每次整份 SQL 仅使用一个 psql 连接。

| 加载/连接顺序 | 结果 | 实测独立 Oracle SID |
| --- | --- | --- |
| 原版 → fork | **PASS** | legacy=44，fork=4，PG backend=761023 |
| fork → 原版 | **PASS** | legacy=4，fork=44，PG backend=761059 |

每次都验证：

1. 两套扩展在 public schema 同时安装，辅助函数及诊断身份互不冲突。
2. 同一 PG backend 创建两个独立 Oracle 会话，连接缓存不混用。
3. 原版写、新版读以及新版写、原版读；30 位精确 numeric、中文、二进制、9000 字节 CLOB 数据均正确。
4. fork UPDATE RETURNING 成功。
5. 同一个 PG 事务中，两套 FDW 只看到各自的未提交写入；ROLLBACK 后均恢复。该断言可发现错误共享物理会话的情况。
6. fork 子事务 SAVEPOINT 回滚正确。
7. 任一版本 close_connections 后，另一版本的 SID 不变，随后重连可用。
8. DROP EXTENSION oracle_rs_fdw CASCADE 后，原版仍可查询；测试创建的 Oracle 表在成功结束时删除。

日志：[原版先加载](../test-results/m0-20261104/coexist-legacy_first.log)、[fork 先加载](../test-results/m0-20261104/coexist-rs_first.log)。

## 四组回归对照

fork 使用独立数据库 oracle_rs_fdw_regression，执行四组命名副本。fork expected 只替换项目/函数名，并调整 15 个辅助函数结果表头的横线宽度；诊断和计划内容未修改。

| 测试 | 原样 pg_regress | 最终耗时 |
| --- | --- | --- |
| oracle_rs_fdw | 3 处既有版本差异 | 1157 ms |
| oracle_rs_gis | **完全一致** | 243 ms |
| oracle_rs_import | **完全一致** | 212 ms |
| oracle_rs_join | 2 处既有版本差异 | 134 ms |

原样 pg_regress 返回 1，不记录为全绿。差异与原版基线相同：Oracle ORA-01456 文案/Help、ORA-00001 新详情、PG InitPlan 标签、Result 的 Replaces 行、EXISTS 本地半连接计划。

另将先前原版二进制的四份实际输出仅进行同样的名称/表头宽度转换，再与本 fork 的四份实际输出比较：**四个文件均逐字节一致**。这次比较没有归一化错误诊断、数据或 EXPLAIN 内容，未发现 fork 引入新的结果差异。

证据：[回归摘要](../test-results/m0-20261104/installcheck-final.log)、[原始 diff](../test-results/m0-20261104/regression-final/regression.diffs)、[与原版实际输出的比较](../test-results/m0-20261104/baseline-comparison.log)。原版下载目录的四个 SQL 和四个 expected 校验和复核全部一致。

## 保留状态与复现

工作区专用测试集群端口为 55418，Oracle 容器端口为 21521；Oracle 是 26ai Free 23.26.3，包含 Spatial。测试集群 postgres 数据库目前已同时安装两套扩展，可直接查看诊断：

```bash
# 在项目父目录执行，使用已有的独立测试集群。
source tests/oracle_fdw_baseline/env.sh
psql -d postgres -c 'SELECT oracle_diag(), oracle_rs_fdw_diag();'

cd oracle_rs_fdw
bash dev/test-coexist.sh
# 上游预期的既有版本差异仍会使 installcheck 返回 1。
bash dev/build-oci.sh installcheck
```

共存脚本仅重建带有专用数据库注释标记的两个测试数据库；同名未标记数据库会导致 createdb 失败。Oracle 远端对象使用专用测试名，新建成功后在测试结束时删除；若中途失败，日志及对象保留供定位。

## 验证边界

本次验证普通功能、动态符号和缓存的共存，不等同于及时取消已验证。原版先前的两项取消补测仍存在等待问题；本阶段保留原 OCI/信号实现，未修复或重新声称该能力。

Rust backend、thin 协议、TCPS 取消、异常跳转边界和 Rust 资源回收属于后续里程碑，状态见 [开发设计](DEVELOPMENT.md)。

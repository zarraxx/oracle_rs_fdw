# GitHub Actions 集成测试

入口：[.github/workflows/integration.yml](../.github/workflows/integration.yml)。
在 `rust` 分支 push、目标为 `rust` 的 PR，以及 workflow_dispatch 时运行。
使用 Ubuntu 24.04 x86_64 的 GitHub hosted runner；每次独立创建 Oracle 容器和 PG 数据目录，无需配置数据库 secrets。
测试账户 SCOTT/tiger 和管理员密码仅用于任务内的临时容器。

## 环境准备

workflow 自行执行以下步骤，不依赖本地 workspace 的 baseline 目录：

1. 检出本项目和固定的 Oracle rust-oracledb beta.7，应用必要补丁。
2. 启动 `gvenzl/oracle-free:23.26.3` 的固定 amd64 manifest，并轮询 healthcheck。
3. 下载用户指定的 [PostgreSQL 18.6 发行包](https://github.com/zarraxx/develop_suit/releases/download/postgresql18_dist-18.6/postgresql18_dist-x86_64-unknown-linux-gnu.tar.xz)，校验 SHA256 `d47f092bf7aa7f708ccbad2d650a5325810506f47595ffc2d35a598fea80ad9a`。
4. 下载 Oracle 官方 Instant Client Basic 23.26.4，校验 SHA256；它只供原 OCI 基线使用。Rust 共享库的动态依赖检查禁止 OCI 库。
5. 使用发行包自带的 `oracle_fdw.so`、control 和 SQL；不重编译/替换原版库。
6. 为 SCOTT 授予上游 SQL 所需的建表、视图、物化视图、表空间配额和执行计划查询权限。
7. 用发行包的 initdb/pg_ctl 创建 UTF8、C locale、UTC 时区的 PG 18.6 实例，继承 OCI 库路径和 TWO_TASK。

镜像固定为 `gvenzl/oracle-free@sha256:fa60aac227b9e69ffdb7c95ae577f0871f226fb95651be52f8b73242df22fff9`。
该 registry manifest 固定 Oracle 23.26.3，与本地基线的数据库版本一致，但容器构建摘要不同；本地 OCI 导入后产生的 manifest 摘要不可直接用于 Docker Hub 拉取。
PG 包和 OCI ZIP 的校验值、服务版本、原始基线二进制校验值均保存为 artifact。

## SQL 与判定标准

`dev/test-rust-upstream.sh` 运行本 fork 从 oracle_fdw 2.9.0 继承的
`sql/oracle_rs_fdw.sql`、`sql/oracle_rs_import.sql`、`sql/oracle_rs_join.sql`。
主 SQL 仅在临时副本中移除已由统一 setup 建立的对象和 GIS 对象准备，保留上游源文件和 expected。
同一份 SQL 分别在原 OCI 和 Rust 的新建 PG 数据库中顺序运行，严格 diff 实际输出。
主 SQL 的八个故意触发的错误还会逐项校验 SQLSTATE；JOIN 和 IMPORT 中的意外 SQL 错误立即失败。

这避免 PG 18 / 新 Oracle 相对历史 expected 的版本差异掩盖 Rust 与 OCI 的真实差异。
`sql/oracle_rs_gis.sql` 不在 Rust 支持范围，不运行 GIS，不把此任务标为全 GIS 回归通过。

随后运行基本类型/DML/保存点、非 GIS 类型/IMPORT/BFILE/大值、SDK LOB ABI、错误恢复与原版共存、两种加载顺序的主动取消专项。
SDK 单元测试、Clippy 和四种 Linux 的 C ABI 布局也执行；数据库运行验收仅为 x86_64。
BFILE 用例通过 `CONTAINER_CLI=docker` 调用容器，原本地 Podman 默认方式仍可使用。

## 日志与手动运行

失败或成功均上传 `oracle-integration-logs`，保留 14 天，包括：

- 生成的上游测试 SQL、两套实际输出与 diff。
- 构建、单元测试、Clippy、ABI 和版本信息。
- Oracle 容器/授权日志、PG 服务端日志及取消专项结果。
- 原基线二进制校验结果；任务结束时停止 PG、移除 Oracle 容器。

在 Actions 页面选择 Oracle integration → Run workflow，或执行：

```bash
gh workflow run integration.yml --repo zarraxx/oracle_rs_fdw --ref rust
gh run list --repo zarraxx/oracle_rs_fdw --workflow integration.yml
```

每个 job 最长 45 分钟，同分支的新提交会取消旧的执行。

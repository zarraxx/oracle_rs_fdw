# M2：thin 驱动基础类型实现与验收

> 历史阶段记录：当前支持范围、驱动补丁与最新验收见 [M3 实现记录](M3_TYPES_IMPORT.md)。

日期：2026-11-05。本阶段已用本地 `rust-oracledb` 实现真实 Oracle 访问。保留 `oracle_utils` 调用方的 C ABI，不使用 pgrx。新的兼容层是 `oracle_rust_utils.c`，原实现位于 `oracle_oci_utils.c`；`BACKEND=oci|rust` 可分别构建。

## 实现范围

| 层次 | 当前实现 |
| --- | --- |
| 连接 | Rust thin TCP；C 缓存按目标、用户、密码、隔离级别、时区区分；空 dbserver 解析 TWO_TASK；读取真实服务器版本 |
| 元数据 | SELECT parse/describe；列名、Oracle 类型、精度、小数位、长度、可空标志；支持括号包围的查询作为外表 |
| 基础类型 | CHAR/VARCHAR2/NCHAR/NVARCHAR2、NUMBER、BINARY_FLOAT/BINARY_DOUBLE、RAW、DATE、TIMESTAMP、TIMESTAMP WITH TIME ZONE、TIMESTAMP WITH LOCAL TIME ZONE |
| PG 映射 | integer、boolean、numeric、float、text/char/varchar、bytea、uuid、date、timestamp、timestamptz；其他原 C 类型检查仍生效 |
| 执行 | 命名 IN/OUT 绑定、SELECT 分批游标、重复 DML、INSERT/UPDATE/DELETE RETURNING、普通 SQL/PLSQL 调用 |
| 事务 | READ COMMITTED / SERIALIZABLE / READ ONLY；root commit/rollback；按 PG 嵌套层级设置及回滚保存点；提交/回滚时清理遗留句柄树 |
| EXPLAIN | parse 查询后读取 V$SQL/V$SQL_PLAN 中的真实 Oracle 计划；需要与原版相同的查询权限 |
| 错误 | panic boundary、固定 UTF-8 错误对象、Oracle code、操作号；约束/死锁/序列化错误映射 SQLSTATE；C 在 Rust 返回后报告 PG ERROR |

NUMBER 通过 `OracleNumber` 编解码，结果以精确十进制文本返回，禁止经过 float64。日期输出包含 AD/BC，保留纳秒文本供 PG 按类型精度转换。RAW 返回原始字节，只有 UUID 映射在 C 侧转为十六进制。NULL 独立于空字节串；Oracle 的空字符串规则由服务器执行。

C 兼容层保留原批内 1 起始行号语义：execute 打开游标，FetchNext 在当前批中逐行返回下标，再向 SDK 取下一批。Rust 结果拥有自己的存储，C 复制后释放；原 oraColumn 的 uint16 长度上限进行显式检查。

驱动将 TIMESTAMP WITH TIME ZONE 归一为 UTC。原 FDW 对 LTZ 生成 `AT TIME ZONE sessiontimezone`，在 LTZ→PG timestamp/date 映射时，C 通过 PG 的时区转换恢复本地墙上时间。UTC 和 Asia/Kolkata 已做 OCI 对比；其他类型映射及 DST 边界仍应继续扩充覆盖。

## 依赖与构建

SDK 使用 `../../rust-oracledb` 的 path dependency，当前版本 26.0.0-beta.6，revision `e258557c38f52467f3f59d727c22390ed80144ec`。未修改该驱动仓库。`sdk/Cargo.lock` 固定其传递依赖。Rust 最低版本按驱动要求提高至 1.89。首次取得依赖使用 `cargo fetch --locked --manifest-path sdk/Cargo.toml`，此后构建使用 offline/locked。

```sh
bash dev/build-rust.sh -j2
cargo test --offline --locked --manifest-path sdk/Cargo.toml
cargo clippy --offline --locked --manifest-path sdk/Cargo.toml --all-targets -- -D warnings
python3 dev/check-rsdk-abi.py
```

Makefile 保证 Cargo 更新归档后重新链接 `.so`，防止 C 未变化时仍运行旧 Rust 代码。开发测试通过绝对路径加载 `build/rust/oracle_rs_fdw.so`，没有覆盖发行版中的原 oracle_fdw 或已安装的 OCI fork。

ABI version 仍为 1，布局未改变。SDK 版本为 `0.2.0-basic-types`，capabilities=`0x1f`（CONNECT/QUERY/TRANSACTION/DML/RETURNING），driver_revision 已填入。固定宽度 ABI 和跨架构布局约束继续保留。

## Oracle 回归验证

在专用 PG 18.6 集群和 Podman Oracle Free 23.26.3 上运行：

```sh
source ../tests/oracle_fdw_baseline/env.sh
bash dev/test-rust-basic.sh
bash dev/test-rust-m1.sh
```

`tests/rust-basic.sql` 从上游 `sql/oracle_fdw.sql`（fork 中名为 `sql/oracle_rs_fdw.sql`）的基础类型场景整理而来。保留原用例文件；测试只操作 `SCOTT.RS_BASIC_TYPES` / `SCOTT.RS_BASIC_TIMES` 两张专用 Oracle 表，不触碰原 TYPETEST1/TYPETEST2。先用原 OCI 执行，再用 Rust 执行，同一份 SQL 的输出、命令标签、SQLSTATE 和计划应完全一致。每次创建独立 PG 数据库；失败数据库保留，成功数据库删除。

已覆盖：

- 原基础值：CHAR/NCHAR/VARCHAR2/NVARCHAR2、中文与控制字符、RAW/UUID、boolean、正负 numeric、浮点、NULL、BC 日期、微秒时间戳。
- 精度补充：int64 最大值及完整 38 位十进制 NUMBER；检查未走 float64。
- INSERT/UPDATE/DELETE、RETURNING 全行/部分列/whole-row；短外表、缺失列、生成列、SELECT 派生外表。
- 唯一约束错误、错误后继续查询、嵌套保存点反复回滚、根回滚、提交、只读拒绝写入、SERIALIZABLE 写入回滚。
- IN/ANY、NULLIF/COALESCE、空修改、NULL 参数、预备语句转 generic plan、十个参数、数组参数、current_timestamp/current_date、排序与 FOR UPDATE。
- COPY、多行插入、外表分区、BEFORE/AFTER 触发器、ANALYZE、普通/VERBOSE EXPLAIN、strip_zeros。
- LTZ 在 UTC / Asia/Kolkata 下映射为 timestamptz/timestamp/date；同一 backend 中调用原版 FDW。

`dev/test-rust-m1.sh` 保留原桥接测试入口，当前检查真实 SQL 成功以及连续 20 次 Oracle 错误经 C 返回后的恢复；它不再检查历史 M1 的 unsupported-connect 行为。

## 当前边界

这不是上游全量 oracle_fdw.sql 的通过声明：混合 LOB/INTERVAL/GIS 的原始语句仍需后续阶段。LOB、BFILE、LONG/LONG RAW、INTERVAL、XMLTYPE、GIS、IMPORT FOREIGN SCHEMA、INOUT 绑定暂不实现；SDK/桥接层明确拒绝相关操作。未使用的复杂列可以被描述并留在远端表中。

PG 数据库编码当前要求 UTF8。NCHAR/NVARCHAR 的基础读写已通过当前 AL32UTF8 Oracle 的对比；SDK 独立 API 的显式 national IN 绑定仍拒绝，尚未验证非 UTF8 Oracle 数据库字符集及无损 national 输入适配。

`oracleCancel` 目前仅在信号上下文记标志；没有接入可中断传输、协议 break/reset 或截止期限。C 在调用前后检查 PG 中断，不能保证阻塞 I/O 期间及时取消。CANCEL/LOB/TCPS capability 均为关闭；SDK 对主动传入 wake/cancel/deadline 的请求返回 UNSUPPORTED。TCPS 依赖存在不代表本项目已验收 TCPS。

连接清理当前使用驱动对象 Drop；即使 CLOSE_ABORT 级联失效子句柄，也仍可能发生关闭 I/O，尚未实现设计中纯本地、无需 op 的 transport abort。

普通 Oracle 语句错误保留连接以便保存点恢复；传输/协议/超时或已知断连错误报告 BROKEN/UNKNOWN，C 退出缓存，不重试不确定写入。静默 abort 回调遇到失败会退役连接；Rust panic 经边界返回后，C 终止该 PG backend 以丢弃状态。

真实运行验收目前仅 Linux x86_64。8 个目标的 C 交叉布局检查不等于 Rust、加密依赖或 FDW 在 arm64/riscv64/loongarch64/macOS/Windows 上完整构建运行通过；后续需要目标机验收。

## 本次验收结果

2026-11-05，Rust 1.98.1 / Linux x86_64 / PostgreSQL 18.6 / Oracle Free 23.26.3：

| 检查 | 结果 |
| --- | --- |
| OCI 对比 Rust 基础用例 | PASS，两个日志各 492 行，严格 diff 为空 |
| 原版与 Rust 同 backend + 连续 20 次 Oracle 错误恢复 | PASS |
| Rust 单元测试 | 7 passed，覆盖错误边界、真实字节存储的 view 生命周期、陈旧句柄及参数拒绝 |
| Clippy | all-targets，-D warnings，通过 |
| 静态库 ABI | 11 个结构大小/对齐及全部字段偏移一致，原生 C→Rust 链接验证通过 |
| 交叉 C 布局 | Linux x64/arm64/riscv64/loongarch64、Windows x64/arm64、macOS x64/arm64，共 8 个 target 通过；仅编译布局 |
| 动态依赖/导出 | Rust .so 无 libclntsh/libnnz/ODPI 依赖；仅 12 个 PG/新 SQL 入口导出 |
| 原版发行库 | SHA256 仍为 `3a0629eb35b926548a978e20245b620f720b1e2ac95b4eda4cd60ad68696af0a` |

日志位于本地 [m2-basic-20261105-161833](../test-results/m2-basic-20261105-161833/oci-vs-rust.diff) 目录，包含 oci.log、rust.log、空 diff、abi.log、unit.log、build.log。失败的开发轮次日志和测试数据库也保留供排查。

扩展基础用例时观察到原 OCI 的 VERBOSE EXPLAIN 偶发 ORA-00100：原实现通过 V$SQL 查找刚解析的语句，需要库缓存中可见。当前测试在 VERBOSE EXPLAIN 前执行相同 SELECT 填充库缓存；没有改动上游实现或 expected 文件。另一个测试夹具中的 `CAST(NULL AS CLOB)` 被 Oracle 拒绝，已改为合法的 `TO_CLOB(NULL)`；该场景验证只选择基础列时，未选择的 CLOB/INTERVAL 元数据不会阻止查询。

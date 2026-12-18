# oracle_rs_fdw 开发设计

日期：2026-11-05。状态：**M0 共存基线、M1 ABI 基础、M3 非 GIS 类型、schema 导入和 M4 TCP 主动取消已实现并验证。** 驱动已迁移到官方 beta.7 并缩减补丁，见 [升级记录](UPSTREAM_BETA7.md)。当前支持范围及验证方法见 [M3 实现记录](M3_TYPES_IMPORT.md) 和 [M4 取消记录](M4_CANCEL.md)。

## 1. 已确定的方向

从 oracle_fdw 2.9.0 fork，保留 PG 规划、表达式翻译、SQL 下推、事务回调和 PG 类型转换主体。不使用 pgrx。以 rust-oracledb 实现会话、语句、绑定、结果、LOB 和事务微型 SDK，再用 C 兼容层承接原 oracle_utils 接口。微型 SDK 按功能实现，不模拟完整 OCI。

项目、扩展、FDW、安装共享库统一命名为 **oracle_rs_fdw**。原版 oracle_fdw 保持独立，可在同一个数据库和同一个 backend 中加载、查询。当前仅考虑 Linux 跨架构，暂不考虑 Windows/macOS。首个集成环境为 Linux x86_64 / PostgreSQL 18 / UTF-8，PG 18.6、Oracle 26ai Free 23.26.3。静态库 ABI 同时面向 x86_64、AArch64、RISC-V64、LoongArch64 的 64 位本机 C ABI，详见 [API/ABI 规范](STATICLIB_ABI.md)；其他架构当前仅完成交叉 C 布局验证，尚未完成真实运行验证。

Rust 首阶段排除 GIS。M0 为确认 fork 未改变行为，仍保留上游 OCI/GIS 实现；M1 切换 Rust 路径时再提供明确的不支持错误。

详细的函数契约、缓冲布局、错误和取消状态机见 [微型 SDK 设计](MICRO_SDK.md)。本文确定项目身份、源码组织、共存约束、实施次序和验收门槛。

## 2. 来源与版本

| 项目 | 版本/提交 | 管理方式 |
| --- | --- | --- |
| oracle_fdw 上游 | tag `ORACLE_FDW_2_9_0`，commit `3ea9a4522c445c15c741d4f2bc89bccde740d283` | 当前 Git 历史基点，remote `upstream` 指向 laurenz/oracle_fdw |
| 本项目 | 工作分支 `rust`；SQL extension 0.1.0，代码 0.1.0-dev | GitHub fork `zarraxx/oracle_rs_fdw`；许可证和上游版权保留 |
| rust-oracledb | `fca611c868ecf537ea686143fcea6242179830a0`，官方 tag v26.0.0-beta.7 | M1 起使用独立驱动维护副本，以固定 revision + 可审查补丁引入，不追踪浮动 main |
| Oracle OCI 基线 | Instant Client Basic + SDK 23.26.4 | 仅 M0 和后续对照构建需要；Rust 产物最终移除此依赖 |

不沿用上游 SQL extension 1.0→1.1→1.2 的升级身份。本项目首次安装为 0.1.0，只安装自己的 control、SQL、共享库文件。原 `oracle_fdw` 到 `oracle_rs_fdw` 是两套扩展的对象迁移，不设计成 `ALTER EXTENSION oracle_fdw UPDATE`。

## 3. 共存的隔离层

| 层次 | 处理 |
| --- | --- |
| 安装文件 | `oracle_rs_fdw.so`、`oracle_rs_fdw.control`、`oracle_rs_fdw--0.1.0.sql` |
| FDW catalog 对象 | `oracle_rs_fdw`，独立 handler/validator |
| SQL 辅助函数 | `oracle_rs_fdw_diag`、`oracle_rs_fdw_execute`、`oracle_rs_fdw_close_connections`，不创建原名称别名 |
| 内部 C 符号 | Linux ELF export map 只公开 PG 入口及新 SQL 入口，其余局部化 |
| 连接与状态 | 每个模块独立 env/cache/事务回调；两套 server/mapping/外表分别创建 |
| 测试 | fork 使用 `oracle_rs_fdw_regression`；共存专项使用两个带专用标记的数据库 |

**内部 ABI 兼容与动态导出分开处理。** `oracleGetSession`、`oracleExecuteQuery`、`oracleCancel`、`oracleError*` 等保留原签名、结构布局和调用语义，但只供新共享库内部链接。Rust staticlib 也链接进该共享库，`rsdk_*` 不作为全局动态符号公开。

单独重命名共享库不能阻止 ELF 符号抢占。`oracle_rs_fdw.exports` 将内部符号变成本模块局部符号，使新函数不会绑定到先加载的原版 oracleXXX。PG 的 `Pg_magic_func`、`_PG_init` 等标准入口按模块句柄解析，仍保留标准名称。

连接相同 Oracle 用户不代表共享物理连接。混合使用两套 FDW 时，会有各自的 Oracle 事务；不提供跨两个 FDW 或 PG 本地写入的分布式原子提交保证。

### 进程级信号例外

符号与缓存隔离不能隔离 POSIX 信号处理器：OCI 与原版会修改 backend 的进程级信号行为。M0 已验证普通读写、回滚和缓存在两种加载顺序下共存，**尚未验证及时取消的共存行为**。

M3 必须同时覆盖“原版先连接/新版先连接”“单用新版/同 backend 混用两版”。不能直接让新版永久覆盖 SIGTERM/SIGINT，也不能在 signal handler 中调用带锁的 Rust 或原版 OCI 回调链。

一种需要验证的适配方式是在新版阻塞操作边界保存/恢复处理器，并向 PG 标准中断状态和 backend 唤醒源转发通知；必须核对 PG 18 的标准处理器入口、SIGALRM 超时路径、信号屏蔽和恢复竞态，不能把保存到的 OCI handler 误当 PG 标准 handler。具体信号集成以 M3 实测为准，不以 M0 的查询成功推断取消成功。

## 4. 代码组织与切换边界

当前实际目录：

```text
oracle_rs_fdw.c / .h          上游 PG 主体及原数据结构，已改项目身份
oracle_oci_utils.c           OCI 对照实现，原 ABI
oracle_rust_utils.c          Rust C 兼容层；M1 已打通错误返回，尚无查询能力
oracle_gis.c                 当前 OCI GIS，仅 M0/对照构建
oracle_rs_fdw.exports        动态导出白名单
oracle_rs_fdw.control
oracle_rs_fdw--0.1.0.sql
dev/build-oci.sh              当前宿主开发构建入口
dev/test-coexist.sh           两种加载顺序的同 backend 共存测试
tests/coexist.sql
sql/ expected/               上游四组测试的命名副本
docs/                        本设计与 SDK 细化设计
```

M1 的 `include/rsdk.h`、Cargo staticlib 骨架和 C/Rust 布局检查已建立，版本协商已实现，能力位为零。以下 bridge/驱动模块仍按计划逐步增加：

```text
oracle_rust_utils.c          已建立；继续完善 PG 所有的包装、内存和异常处理
pg_interrupt_bridge.c       PG 18 中断通知与不抛异常的状态读取
oracle_gis_unsupported.c     明确报不支持的 GIS 入口
include/rsdk.h               私有、版本化 SDK C ABI
sdk/Cargo.toml + Cargo.lock
sdk/src/{lib,ffi,handle,error,session,statement,bind,result,transaction,cancel,lob}.rs
oracle_oci_utils.c          已从原 oracle_utils.c 改名的对照实现
legacy/oracle_gis_oci.c      OCI GIS 对照实现
```

已建立 `BACKEND=oci|rust` 互斥构建。默认 OCI 保留完整对照实现；Rust 路径可加载和报告错误，capabilities=0，尚未连接 Oracle。实测范围和未完成项见 [M1 实现记录](M1_IMPLEMENTATION.md)。

Rust staticlib 应以 PIC 构建，由 PGXS 链入同一个 `oracle_rs_fdw.so`。Rust 路径不编译 OCI 文件，不传 OCI include/lib 参数，不链接 libclntsh。通过 `nm`/`readelf`/`ldd` 验证导出和依赖。OCI/Rust 开发构建使用不同 build 目录；升级同名共享库后使用新 backend 验证，不能在已加载旧模块的进程中假设代码已切换。

## 5. C/Rust 调用与异常边界

```mermaid
flowchart TD
    PG[PG FDW callbacks / SQL entry] --> C[C ABI bridge]
    C --> F[Rust rsdk FFI]
    F --> SDK[Session / Statement / Bind / Result / Transaction]
    SDK --> DRV[Pinned rust-oracledb + interruptible I/O patch]
    DRV --> ORA[Oracle Net / TTC / Oracle]
    F -->|normal return: status + error + handle| C
    C -->|after cleanup| ERR[PG interrupt check / ereport]
```

Rust 业务层尽量使用安全代码。unsafe 只出现在指针校验、C 数据读写、句柄适配和必要 FFI 中，每处记录容量、对齐、借用和生命周期条件。

- 共享结构保持 `oraColumn`、`oraTable`、`paramDesc` 的大小、偏移、枚举宽度及有符号性；ABI 布局探针与原头文件对照。
- `oracleSession*` 仍不透明，内部 C 包装持有带 generation 的 Rust 句柄；连接、语句、结果、LOB 的 Rust 类型不穿过 ABI。
- Rust 不调用 palloc、PG 类型输入函数、CHECK_FOR_INTERRUPTS 或 oracleError。PG ERROR/longjmp 不能穿过 Rust 栈。
- Rust 返回自己管理的结果句柄；C 复制到 PG 缓冲，失败时先调用正常返回的 Rust 清理函数再重抛 PG 错误。
- Rust 导出函数捕获可展开 panic，返回内部错误并使受污染连接失效；不用 panic=abort 冒充可恢复的错误边界。
- 分配器不交叉：Rust 分配由 Rust 释放，PG 分配由 PG 释放。

## 6. 微型 SDK 的最小交付面

| 功能 | 第一版需要做到 |
| --- | --- |
| handle/error | ABI version/struct size、generation、操作上下文、Oracle code、健康状态、panic 边界 |
| session | 用户密码认证、Easy Connect、UTF-8、独立 backend cache、会话时区和隔离级别 |
| describe/prepare | 表或查询的元数据、列顺序和类型、原字段映射 |
| bind/execute/fetch | 具名参数、NULL、精确 NUMBER、execute/fetch 首行与批次契约、rescan |
| transaction | commit/rollback、SAVEPOINT、原 curlevel 语义、清理回调 |
| cancel | 真实 PG 原因、有界唤醒、同操作 INTERRUPT/RESET、恢复失败弃连接 |
| 扩展能力 | DML RETURNING、LOB、IMPORT、远端 EXPLAIN，逐项完成后开放 |

保留原 `prefetch`、NULL 指示器、LONG 长度前缀和 LOB 槽的调用方可见语义。NUMBER 禁止经 f64 中转；普通文本提供终止零，二进制必须使用显式长度。

未完成的类型、选项和操作返回明确的不支持错误，不能给空数据或虚假成功。选项适配表在实现时区分支持、部分支持和拒绝，尤其是 OCI NLS/Oracle Net 配置不能自动视为 thin 支持。

## 7. oracleError 交付设计

原 `oracleError*` 留在 C 中；SDK 内部返回 `RsdkError`，字段包括 ABI 版本、kind、Oracle code、操作名、消息、detail、连接健康和取消原因。禁止传递 Rust String/Vec 或需要 PG 释放的 Rust 指针。

处理顺序固定为：Rust 正常返回 → C 清理失败操作 → C 检查 PG 挂起中断 → C 映射 SQLSTATE/报告错误。取消/超时优先由 PG 报告真实原因；只有 ORA-01013 而没有 PG 原因时，按远端取消处理。

错误映射继续尊重原 `oraError` 和 oracleError 的 PG SQLSTATE 策略。silent/noerror 的事务中止清理不覆盖最初错误；连接结果不确定时标记失效，不自动重放 SQL 或 commit。

诊断明确输出项目版本、驱动 revision、`backend=rust` 和远端版本。不返回虚构的 OCI 客户端版本；`oracleClientVersion` 的内部兼容值和原 warning 分支需要一起调整，不能误触发 Client 21 相关判断。

## 8. oracleCancel 交付设计

保持 `oracleCancel(void)` 内部 C ABI。signal 路径只设 sig_atomic_t 通知并唤醒非阻塞 fd，保存 errno，不进入 Rust、不加锁、不分配、不等待网络。正常上下文按连接和 operation generation 处理当前操作。

驱动需要可中断的读写等待。thin 首选在连接所属执行上下文发送带内 TNS INTERRUPT，经 RESET 同步消费在途数据，再返回 C；TCPS marker 经过 TLS 层。不能让外部取消等待执行线程持有的同一 Mutex，不能用“每次 socket read 很短的调用超时”取代真正的取消通知。

恢复采用独立绝对截止时间，多次通知不延长期限。恢复失败或状态未知时 transport abort，所有关联句柄失效。取消当前 SQL 与回滚整个事务分别处理；commit 响应丢失属于结果不确定，禁止自动重试。

本工作区已发现的对照事实：原版 Client 23 下 `statement_timeout=1s` 调用远端 30 秒 sleep 实际约 30 秒返回；SIGTERM 也未及时结束。M0 直接保留该实现，因此不承诺修复。Rust 的取消验收必须检查远端会话和真实耗时，不能只看最终 57014。

## 9. 阶段与验收

| 阶段 | 交付 | 进入下一阶段的条件 |
| --- | --- | --- |
| **M0 已完成** | 改名、独立安装身份、内部符号隔离、OCI 编译、同 backend 双顺序共存、四组回归对照 | 不覆盖原版文件，隔离用例通过，原版基线无额外结果退化 |
| M1 | Rust staticlib、私有头、布局探针、句柄/错误/panic、C bridge、GIS 不支持入口 | Rust 产物无 OCI 依赖，错误不跨 Rust 栈跳转，关闭幂等 |
| M2 | 连接、元数据、普通类型扫描、绑定、批次/rescan | 首行/EOF/NULL/精确数值/中文/多扫描及错误清理正确 |
| M3 已完成 | 非 GIS 类型、LOB、XMLTYPE、LONG、IMPORT | 上游非 GIS SQL 与 OCI 对照、大值与导入通过 |
| M4 TCP 已完成 | 可中断 I/O、PG 中断、INTERRUPT/RESET、恢复期限 | 当前验收与未覆盖项见 [M4 记录](M4_CANCEL.md) |
| 后续 | TCPS/多架构运行、锁等待/LOB/提交故障注入、配置兼容清单 | 分别提供实测证据 |

原计划的写入、RETURNING 和子事务已随 M2/M3 落地；阶段按实际交付重新编号。

### 取消验收门槛

开发默认目标：本地可用网络下，30 秒长调用在 1 秒 PG 取消触发后，总耗时不超过 3 秒；取消恢复预算初值 2 秒，SIGTERM 清理预算初值 1 秒，均使用单调绝对时间。这里保留最初验收目标；M4 当前使用 50 ms 轮询和统一 2 秒恢复预算（含 SIGTERM），实测覆盖和剩余边界以 M4 记录为准。

至少覆盖 SIGINT/pg_cancel_backend、statement_timeout、SIGTERM/pg_terminate_backend，execute/fetch/LOB，TCP/TCPS，锁等待/长 SQL，完成竞态/重复取消、部分包和恢复失败。两种扩展加载及连接初始化顺序都要执行；恢复成功后同连接继续查询，失败连接不得再次使用。Oracle 端状态验证和事务回滚验证分别记录。

### 回归基线策略

原版下载目录和原版 expected 不修改。fork 的 SQL/expected 只作项目/函数名替换和由列名变长导致的 psql 分隔线宽度调整。PG 18 和 Oracle 26ai 的原有诊断/计划差异保持原样记录，不通过覆盖 expected 消除。

M0 实测结果见 [验证记录](M0_VALIDATION.md)。取消缺陷单独列出，不因四组 SQL 的数据结果一致而判为通过。

## 10. 当前下一步

API/ABI 规范、`include/rsdk.h`、C/Rust 布局探针和版本协商 staticlib 已建立；现在从 M1 的错误/句柄实现继续。先证明错误和资源边界，再接第一条真实 SELECT。驱动固定 revision 和补丁维护方式在接入提交中落地；未完成的 Rust 路径保持显式不可用。

后续采用小步实现：每次完成一个接口/类型组，与 OCI 基线对照，最后重复两种加载顺序的共存用例。开发改动只进入本 fork；上游更新通过 upstream tag/commit 单独比较和合入。

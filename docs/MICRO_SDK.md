# oracle_rs_fdw 微型 SDK 设计

状态：Rust SDK 详细设计，尚未实施；M0 OCI 共存基线已完成，见 [开发设计](DEVELOPMENT.md) 和 [验证记录](M0_VALIDATION.md)。

日期：2026-11-04。

2026-11-05 更新：函数原型、固定结构和所有权的详细规范以 [静态库 API/ABI](STATICLIB_ABI.md) 和 [rsdk.h](../include/rsdk.h) 为准；本文代码块是早期示意，不作为最终接口。ABI 面向 x86_64/AArch64/RISC-V64/LoongArch64，版本协商与布局骨架已实现，驱动能力尚未实现。

## 1. 目标与基线

基于 `oracle_fdw` 2.9.0，保留 PostgreSQL 侧的 FDW 规划、SQL 生成、条件下推、事务回调和类型转换代码，以 `rust-oracledb` 替换 OCI 驱动实现。不使用 pgrx。

保留的是 `oracle_utils.c` 对调用方提供的函数 ABI 和行为契约。内部增加微型 SDK，按会话、语句、绑定、结果集、事务和取消等功能封装驱动，不复刻完整 OCI SDK，也不要求实现同名 OCI 函数。

本次源码基线：

| 组件 | 本地位置 | 基线 |
| --- | --- | --- |
| oracle_fdw | `oracle_fdw-ORACLE_FDW_2_9_0/` | 源码标记 2.9.0 |
| rust-oracledb | `rust-oracledb/` | `e258557c38f52467f3f59d727c22390ed80144ec`，Cargo 版本 `26.0.0-beta.6` |

第一阶段排除 GIS/SDO_GEOMETRY。优先实现普通类型只读扫描，再增加事务和写入、LOB 等能力。未完成的接口明确返回不支持，禁止返回虚假成功。

范围不包括分布式两阶段提交、完整 OCI 网络配置兼容和跨 backend 连接共享。PG 版本支持范围在实现前选定并验证，不能因为复用原 C 文件就自动继承原项目的全部版本兼容性。

## 2. 总体结构

```text
PostgreSQL backend
  oracle_rs_fdw.c                 FDW 回调、规划、下推、PG 类型输入函数
        |
        | 原 oracleXXX 函数 ABI
        v
  oracle_rust_utils.c          原函数兼容入口、PG 内存、错误报告、回调登记
  pg_interrupt_bridge.c        信号通知、唤醒、PG 中断状态适配
        |
        | rsdk_* C ABI：状态码、句柄、描述符、显式释放
        v
  Rust 微型 SDK staticlib
    FFI 层                     校验指针、捕获 panic、转换 C 数据
    SDK 层                     会话、语句、绑定、结果、事务、生命周期
        |
        v
  rust-oracledb                SQL/PLSQL、Oracle Net/TTC、TCP/TCPS
    驱动补丁                   可中断 I/O、取消状态、受限恢复与强制断开
        |
        v
  Oracle Database
```

保留薄 C 包装是为了保持旧函数签名和 PG 异常语义；Oracle 业务逻辑由 Rust 承担。新包装文件已确定为 `oracle_rust_utils.c`；原 OCI 实现改名 `oracle_oci_utils.c`，按 BACKEND 互斥选择，避免重复符号。

Rust 编译为 `staticlib`，由 PGXS 链接进同一个扩展共享库。Rust 构建产物及其依赖应满足共享库所需的位置无关代码要求，链接参数按目标平台生成和验证。

## 3. ABI 与行为兼容边界

### 3.1 保留的外部接口

原型以 [`oracle_rs_fdw.h`](../oracle_rs_fdw.h) 为准。兼容层在新共享库内部继续提供下列函数；ELF 导出表将其局部化，不作为模块外动态 ABI。新增 `rsdk_*` 也是项目内部协议，可以独立演进。

| 原函数 | 微型 SDK 功能 | 兼容要求 |
| --- | --- | --- |
| `oracleGetSession` | 缓存连接、建立会话、进入事务层级 | 保留不透明 `oracleSession *`；配置隔离级别、时区和编码策略 |
| `oracleCloseStatement` | 释放当前语句、游标、结果和 LOB 引用 | 可重复调用，关闭后 `oracleIsStatementOpen` 为假 |
| `oracleCloseConnections` | 关闭缓存连接 | 保留原有事务限制；注销回调后才能销毁回调参数 |
| `oracleShutdown` | backend 退出清理 | 有界、幂等，失败不阻止退出 |
| `oracleCancel` | 发布取消通知 | 信号上下文只通知，不执行网络、分配或加锁 |
| `oracleEndTransaction` | commit / rollback、清理语句 | 保留 `silent/noerror` 语义，维护事务结果状态 |
| `oracleEndSubtransaction` | 子事务层级和 SAVEPOINT | 保持回滚范围，子事务提交不发送 Oracle RELEASE SAVEPOINT |
| `oracleIsStatementOpen` | 查询语句状态 | 返回 C `int` |
| `oracleDescribe` | 结果元数据及表列映射 | 保留列顺序、类型、精度、scale、`pgattnum` 等契约 |
| `oracleExplain` | Oracle 端执行计划查询 | 复用原 SQL 意图和权限要求；未实现时明确报错 |
| `oraclePrepareQuery` | 建立语句及结果布局 | SELECT 结果缓冲、DML RETURNING 输出布局；允许延迟远端 prepare |
| `oracleExecuteQuery` | 绑定、执行、建立首批结果 | 保留 SELECT/DML 返回值的各自含义；重复执行重新绑定 |
| `oracleFetchNext` | 提供下一行、必要时继续 fetch | 有效行下标从 1 开始，0 表示 EOF |
| `oracleExecuteCall` | 执行 SQL/PLSQL | 保留显式执行语义，DDL 隐式提交应在文档中说明 |
| `oracleGetLob` | 读取 LOB 内容 | 返回数据由 PG 分配，可被原调用方 `pfree` |
| `oracleClientVersion` | 兼容版本查询 | 没有 OCI 客户端版本；数值约定与诊断文案一起调整，不能冒充 OCI 版本 |
| `oracleServerVersion` | 数据库版本 | 从驱动或数据库读取，保留五段整数接口 |
| `oracleGetGeometryType` | GIS 兼容入口 | 首阶段返回明确不支持，不能让调用方继续使用空句柄 |
| `oracleGetImportColumn` | 查询数据字典、迭代列定义 | 保留过滤条件、主键、nullable 和类型映射 |

`oracleExecuteQuery` 与 `oracleFetchNext` 的衔接要以原调用序列为准：扫描侧先 prepare/execute，再 fetch，不能因 execute 已获取首批结果而使首次 fetch 跳过第一行。DML 的影响行数不与 fetch 行下标混用。

### 3.2 共享结构

`oraColumn`、`oraTable`、`paramDesc`、枚举及函数参数的布局按原头文件保持兼容。Rust 使用 `#[repr(C)]` 或从精简头文件生成绑定，并验证字段大小、偏移、对齐、枚举表示及有符号性。

`oracleSession` 对 FDW 主体是不透明的，可以定义为 C 管理的小包装，保存 Rust 句柄和必要的 C 侧状态。Rust 连接、游标和语句等类型不直接出现在共享结构中。

共享字段的兼容要求：

| 字段/数据 | 兼容约定 |
| --- | --- |
| `oraColumn.val` / `val_size` | 按固定槽宽存放当前批次各行；可供原转换函数读写 |
| `val_len[]` | 对应各行的有效字节长度，不能静默截断到 `uint16_t` |
| `val_null[]` | NULL 使用原约定 `-1`，非 NULL 使用兼容指示值 |
| 普通文本 | 提供终止零字节；长度不包括终止符；保留原 `strip_zeros` 行为 |
| RAW 等二进制 | 使用显式长度，不能按 C 字符串截断 |
| LONG/LONG RAW | 按原转换函数要求提供四字节长度前缀及可用数据空间 |
| LOB 槽 | 保存 SDK 的不透明 LOB 标识，兼容入口负责解释，绝不伪造 OCI 指针 |
| `paramDesc.bindh` | 调用方不透明的绑定状态；根据实际调用生命周期实现或保持为空 |

SDK 内部取数大小和旧 `prefetch` 参数可以解耦，但不能改变调用方可见的下标和缓冲生命周期。普通列若超出旧 ABI 可表达长度，必须报错或采用明确支持的 LONG/LOB 路径。

### 3.3 允许调整的 C 代码

“保持 ABI”不意味着所有 C 文件逐字不变。允许修改构建、GIS 分支、诊断文案、信号适配、回调生命周期和异常清理；规划和 SQL 下推主体尽量保留。

原 `oracle_gis.c` 包含 `oci.h` 并调用 OCI，首阶段从构建中移除，并为调用点增加明确的不支持处理或对应桩函数。只从 Makefile 删除对象文件不足以解决残留符号和类型分支。

## 4. 微型 SDK

### 4.1 模块划分

| 模块 | 职责 |
| --- | --- |
| `ffi` | `rsdk_*` 导出、参数校验、panic 边界、C 类型适配 |
| `session` | 连接缓存、连接配置、会话时区、连接健康状态 |
| `statement` | SQL、驱动语句、执行代次、游标与重复执行 |
| `bind` | 从参数描述构建具名绑定、NULL、数字及输出绑定 |
| `result` | 行批次、元数据、文本/二进制编码和 LOB 引用 |
| `transaction` | 事务层级、SAVEPOINT、提交结果和中止清理 |
| `cancel` | 操作标识、取消来源、驱动取消请求与恢复状态 |
| `error` | 稳定错误分类、Oracle 错误码、上下文和连接可用性 |

SDK 主体使用安全 Rust。`unsafe` 集中在读取合法 C 参数、写入调用方缓冲及句柄边界，逐处注明有效期、容量、对齐和别名要求。`unsafe` 不负责修复异常跳转、信号重入或数据竞争。

### 4.2 对象与句柄

建议模型：

```text
BackendRegistry
  ConnectionEntry（稳定身份，连接缓存，事务状态）
    SessionHandle（一次 FDW 使用上下文）
      StatementHandle（SQL、绑定布局、当前游标）
      ResultHandle（结果描述和拥有的数据）
      LobHandle（归属连接、语句和结果代次）
```

内部句柄建议使用带 generation 的整数索引，避免把失效的 Rust 指针暴露给 C。外部 `oracleSession *` 仍由 C 包装持有这些标识。句柄释放后不可再访问；重复关闭由兼容层按原语义处理。

一个 backend 内允许多个扫描上下文引用同一缓存连接，语句和 LOB 必须按各自归属管理。每条物理连接同一时刻只有一个活动网络操作，取消关联的是活动操作而非任意一个游标。

连接缓存身份包括目标、用户及有效认证/会话配置。认证配置变化需要使旧连接失效或重新认证，不能误用旧凭据；日志不得输出密码。连接在 backend 中按需创建，不在 postmaster 中预建，也不跨 fork 复用 socket。

### 4.3 内部 C ABI 示意

以下是设计示意，不是已存在的驱动 API：

```c
typedef uint64_t RsdkHandle;

typedef struct RsdkError {
    uint32_t abi_version;
    uint32_t struct_size;
    int32_t kind;
    int32_t oracle_code;       /* 无 Oracle 错误码时为 0 */
    uint32_t connection_state;
    uint32_t cancel_reason;
    char message[1024];       /* UTF-8、终止零、按字符边界截断 */
    char detail[2048];
} RsdkError;

int32_t rsdk_prepare(RsdkHandle session, const char *sql,
                     const RsdkPrepareOptions *options, RsdkError *err);
int32_t rsdk_execute(RsdkHandle session, const RsdkBind *binds,
                     uint32_t count, RsdkHandle *result, RsdkError *err);
int32_t rsdk_fetch(RsdkHandle session, RsdkHandle *result, RsdkError *err);
int32_t rsdk_release_result(RsdkHandle result, RsdkError *err);
int32_t rsdk_close_statement(RsdkHandle session, RsdkError *err);
```

所有结构使用固定宽度字段和 ABI 版本/长度协商。C 侧包含 `stdint.h`；Rust 对应 `u32/i32/u64`。长度使用双方明确约定的类型并在转换时检查溢出。禁止在 ABI 中传递 Rust `String`、`Vec`、引用、trait object 或默认布局 enum。

输入字符串在调用期间借用，SDK 留存时复制。SDK 返回的结果通过独立 `ResultHandle` 保持存活；C 读取只读描述符并复制后显式释放。错误输出不要求 C 为错误消息调用 Rust 分配器。

## 5. 类型、绑定与元数据

| Oracle 数据 | 处理策略 |
| --- | --- |
| NUMBER / FLOAT(p) | 使用 `OracleNumber` 的精确十进制表示对接 PG numeric；禁止经过 `f64` |
| BINARY_FLOAT / BINARY_DOUBLE | 保留浮点语义，显式处理 NaN 和无穷值 |
| VARCHAR2 / CHAR / NCHAR / NVARCHAR2 | 驱动 UTF-8 与 PG 数据库编码在 C 边界转换；保留字符与字节长度区别 |
| DATE / TIMESTAMP | 显式生成与原 PG 输入函数兼容的格式；DATE 包含时间 |
| TIMESTAMP WITH TIME ZONE / LOCAL TIME ZONE | 固定会话时区并测试 UTC、偏移和 DST；不依赖宿主机默认时区 |
| INTERVAL | 核对原 `convertTuple` 的负值预处理，防止重复添加符号 |
| RAW / LONG RAW | 二进制及显式长度 |
| CLOB / NCLOB / BLOB / BFILE | 后续通过 SDK LOB 句柄读取；C 侧建立 PG 所有的返回缓冲 |
| XMLTYPE / 其他特殊类型 | 单独验证；未支持时明确报错 |

入站参数同样执行 PG 编码到 UTF-8 的转换。原 `nls_lang` 参数需要解释为兼容配置和编码来源，不能假装驱动可切换 OCI 客户端字符集；首阶段可明确限制 PG 数据库为 UTF-8，之后补其他编码支持。

绑定依据 `paramDesc` 中的数据类型和输入/输出角色创建，避免把所有参数绑定为字符串。保留 NULL、精确数字、具名参数及 DML RETURNING。重复执行更新绑定值并清理上一次结果；业务 SQL 不自动重试，避免重复写入。

`oracleDescribe` 需要支持原项目允许的表/查询形式，不能无条件拼接成单一固定查询。`oracleGetImportColumn` 按原数据字典查询意图迁移。所有新生成 SQL 的标识符引用、schema、dblink 和过滤条件均需保留原语义。

## 6. 内存与资源生命周期

### 6.1 所有权规则

| 资源 | 所有者 | 释放方式 |
| --- | --- | --- |
| PG 使用的 `oraTable`、列缓冲、返回字符串和 LOB 数据 | C / PG MemoryContext | `pfree` 或上下文清理 |
| Connection / Statement / Cursor / SDK 结果 | Rust 注册表 | 显式 SDK close/release 与事务清理 |
| 回调参数 | 稳定的 C backend 级对象 | 注销回调且无引用后再释放 |
| 唤醒 fd、取消上下文 | backend 取消适配器 | 确保信号处理器不再访问后关闭 |

严禁将 `CString::into_raw`、`Vec` 数据等 Rust 分配交给 `pfree`。也不能把 `palloc` 内存交给 `Box::from_raw`。共享数据只在约定有效期内访问，C 侧转换可能修改缓冲，因此不直接提供 Rust 不可变借用作为可写 `val`。

### 6.2 PG 分配失败与转换异常

`oracleAlloc` 实际调用 `palloc`，内存不足会触发 PG ERROR。所有可能抛出 PG 异常的分配、编码转换、类型输入和回调登记均在 Rust 返回后的 C 上下文执行。

推荐模式：Rust 返回一个已登记、可释放的结果句柄；C 使用 `PG_TRY/PG_CATCH` 分配并复制到 PG 缓冲。复制失败时，C 在 catch 中调用不抛 PG 异常的 SDK 清理函数，正常返回后再 `PG_RE_THROW`。不能把整个 Rust 调用包在 C 的 `PG_TRY` 外层就认为跨 Rust 跳转安全。

新建连接或语句在 Rust 中先登记为可清理资源。C 包装对象分配或回调注册失败时必须能撤销，不能遗失唯一句柄。已有连接在 PG 类型转换报错后，由事务/子事务回调回收本次语句资源，不能只依赖 `EndForeignScan` 正常执行。

## 7. oracleError 设计

### 7.1 错误传播原则

原 `oracleError*` 实现在 `oracle_rs_fdw.c` 中执行 `ereport(ERROR)`；`oracleError_d` 还先执行 `CHECK_FOR_INTERRUPTS()`。它们均可能通过 PG 的异常跳转离开当前调用。

必须遵守以下顺序：

```text
Rust 驱动/SDK 返回 Result::Err
  -> FFI 写入 RsdkError 并正常返回
  -> C 完成必要的 SDK 资源释放
  -> C 检查 PG 中断、转换错误文本
  -> C 调用 oracleError / oracleError_d 或 ereport
```

Rust 不调用 `oracleError*`、`ereport`、`elog`、`CHECK_FOR_INTERRUPTS`，也不调用可能间接抛 PG ERROR 的函数。需要返回日志时使用数据描述，由 C 在 Rust 返回后输出。

### 7.2 包装入口示意

```c
void oraclePrepareQuery(/* 保留原型 */)
{
    RsdkError err = {0};
    int32_t status = rsdk_prepare(/* 内部参数 */, &err);

    /* 此处没有仍在执行的 Rust 调用栈。 */
    if (status != RSDK_OK) {
        bridge_release_failed_operation(/* ... */);
        CHECK_FOR_INTERRUPTS();
        bridge_raise_pg_error(&err); /* 负责映射和文本转换 */
    }
}
```

示意省略了签名和边界校验。`bridge_release_failed_operation` 内调用的 Rust 清理入口也必须正常返回且不产生 PG 异常。成功返回后如有 PG 中断，也要先保障结果和句柄可清理，再执行中断检查。

### 7.3 错误分类与映射

| SDK 情况 | C 侧处理 |
| --- | --- |
| Oracle 唯一约束、非空、外键、CHECK 错误 | 映射现有 `oraError` 对应项，保留 Oracle 错误码与详情 |
| Oracle 死锁、序列化失败 | 映射现有对应 FDW 错误类别 |
| 认证/连接建立失败 | `FDW_UNABLE_TO_ESTABLISH_CONNECTION` |
| SQL 执行或取数失败 | 对应 execution/reply 类别，附操作上下文 |
| PG 发起取消/超时/终止 | 清理后优先交给 `CHECK_FOR_INTERRUPTS` 报告正确的 PG 错误 |
| 收到 ORA-01013 但没有 PG 取消原因 | 保留远端取消错误，不能伪称 PG statement_timeout |
| 协议恢复失败或连接断开 | 标记连接失效；保留最初原因和恢复失败信息 |
| SDK 参数或句柄错误 | FDW 内部错误，诊断中标注接口名 |
| Rust 可展开 panic | 转成内部错误，使相关连接/操作不可复用 |

`silent/noerror` 的事务中止路径不覆盖最初的 PG 错误；关闭失败只记录可安全输出的诊断并使连接失效。错误文本按数据处理，使用固定格式串，避免将 Oracle 消息解释为 printf 模板；密码和敏感绑定值不写入默认日志。

### 7.4 Panic 边界

每个 Rust 导出入口都应捕获可展开 panic，保证 panic 不穿过 `extern "C"` 返回路径。构建使用允许捕获的 unwind 策略。`catch_unwind` 不能捕获 `panic=abort`、分配器直接 abort、UB，也不能捕获或修复 PG longjmp。

捕获 panic 后只做有界清理。可能被污染的驱动状态不重新用于查询；不把任意 `AssertUnwindSafe` 包装视为状态恢复证明。

## 8. oracleCancel 设计

### 8.1 原实现与协议能力

原 `oracleCancel()` 遍历服务器连接并调用 `OCIBreak()`。原 `oracleDie()` 在 SIGTERM 路径调用它；当前适配不能假设原代码已经完整处理 SIGINT 和 `statement_timeout`。

OCIBreak 的目标是中断当前远端调用并尽量保留连接。关闭 socket 是断开连接的退路，不等价于正常取消；取消当前 SQL 也不等于 rollback 整个事务。

Oracle 官方 Python thin 驱动采用两种路径：协商支持时使用 TCP OOB；否则在原连接发送 TNS INTERRUPT marker，TCPS 禁用 OOB。随后处理 RESET、在途数据和错误响应。

本地 Rust 驱动已有：

| 代码 | 已有能力 |
| --- | --- |
| `src/constants.rs` | BREAK=1、RESET=2、INTERRUPT=3 的 marker 常量 |
| `Client::send_marker` | 发送 marker 消息 |
| `Client::recover_from_error` | 发送 INTERRUPT 并调用 reset，当前用于超时恢复 |
| `Client::reset` | RESET 同步和接收后续包 |
| `Client::receive_data_packet` | 超时恢复及接收 marker 的处理 |

这些是实现基础，不等于已有可安全用于 PG 的外部取消 API。现有恢复还需验证多 marker、部分包、取消竞态及恢复期限等情况。

### 8.2 首选方案：可中断 I/O + 带内取消

第一版复用 TNS INTERRUPT/RESET，不强制加入 OOB。取消操作在拥有连接的执行上下文中发送，避免旁路代码与普通写入争用 socket 或 TLS 状态。

需要修改或扩展 `rust-oracledb` 的网络等待：

1. 使用可中断的等待，同时监听 socket 和 backend 唤醒源，例如非阻塞 I/O 配合 poll/self-pipe，或适合目标 PG 版本的等待适配。
2. 遇到取消唤醒，保留已接收的部分协议包和解析位置，进入取消流程。
3. 通过驱动自身的消息和 TLS 层发送 INTERRUPT，执行 RESET 同步并消费取消响应。
4. 恢复成功后正常退出本次 Rust 调用，由 C 报告 PG 中断。

不能从 TCPS 底层 fd 直接写入明文 TNS marker。不能只给普通 socket 配置很短的调用超时来轮询，否则会把正常长 SQL 提前取消。内部等待轮询间隔、用户调用超时和取消恢复期限必须分别计时。

同时保留已有调用超时语义，依据绝对截止时间计算剩余时间，不能每次读取都重新获得完整超时预算。

### 8.3 保留 oracleCancel(void) ABI

`oracleCancel()` 保持原签名，实现在 C 的信号通知适配层：

```text
oracleCancel()
  -> 设置 backend 级 sig_atomic_t 取消通知
  -> 对非阻塞唤醒 fd 执行有界 write
  -> 返回
```

信号路径不得进入普通 Rust SDK，不得获取 Mutex、分配、记录普通日志、发送 TLS 数据或等待网络。保存并恢复 errno；唤醒 fd 写满时忽略 EAGAIN，取消标志仍保留。初始化、发布和销毁唤醒对象时屏蔽相关信号，避免悬空 fd 或复用 fd 被误写。

原 `oracleCancel()` 没有会话参数，因此保留 backend 级通知，再由正常上下文关联当前活动连接和 operation id。无活动操作时不向空闲会话发送中断包；PG 已挂起的中断仍须在进入下一次网络调用前处理，不能清掉后当作无事发生。

### 8.4 与 PG 信号处理衔接

保留 PG 原有信号处理器的职责、标志及唤醒行为。新增适配通知应链到对应 PG 处理器，或使用经目标 PG 版本验证的等价集成方式。不能覆盖原处理器后遗失 `QueryCancelPending`、`ProcDiePending` 或超时来源。

| 触发 | 处理要求 |
| --- | --- |
| SIGINT / `pg_cancel_backend` | 唤醒驱动、取消当前远端操作，返回 C 后执行 PG 中断检查 |
| `statement_timeout` | 让 PG 原超时机制记录真实原因，唤醒驱动；不能假设只链 SIGINT 就能覆盖 SIGALRM 超时路径 |
| SIGTERM / `pg_terminate_backend` | 尝试有界取消或直接废弃连接，尽快退回 PG 终止流程 |
| SDK 用户调用超时 | 使用 SDK 自身原因及恢复流程；不能冒充 PG statement_timeout |

中断原因在正常上下文读取和归一化。Rust 可调用的通知检查函数仅读取简单状态并返回数据，不执行 PG 报错、分配或中断检查。PG 版本差异封装在 C 层。

不要从 Rust 网络等待内部直接调用 PG `CHECK_FOR_INTERRUPTS()`。即使等待机制使用 PG 的 latch，也必须保证返回 Rust 的中间层不会主动抛出 PG 异常。

### 8.5 状态机与竞态

```text
IDLE -> EXECUTING(op_id)
EXECUTING -> COMPLETED -> IDLE
EXECUTING -> CANCEL_REQUESTED -> INTERRUPT_SENT -> RESYNCING
RESYNCING -> CANCELLED -> IDLE 或事务不可继续
RESYNCING -> BROKEN
```

每次网络操作有单调递增的 `op_id`。取消原因、是否已发送 interrupt、恢复截止时间和连接健康状态独立记录。

必须处理：

- SQL 已完成时才收到取消：仍保留 PG 中断，但不能把迟到的 interrupt 发给下一条 SQL。
- 同一操作收到多次信号：取消发送幂等，不能无限追加 marker；终止原因可以提高处理优先级。
- 发送/接收部分包时收到信号：保留缓冲及写入顺序，不能交错破坏 TNS 或 TLS 记录。
- 多个扫描共享连接：按活动 `op_id` 取消，不关闭其他扫描的句柄；若连接失效，统一使关联句柄不可用。
- 中断与操作激活边界：在受控信号临界区发布活动操作并检查挂起通知，不能无条件清空标志而丢失取消。

当前驱动使用 `Arc<Mutex<Client>>`。外部取消不能等待正在执行 SQL 的同一把 Mutex。首选方案由持有连接的正常执行路径处理唤醒，取消通知本身不获取该锁。

### 8.6 恢复与失效

发送 INTERRUPT 后按照驱动协议状态完成 RESET、消费在途数据及服务端响应，验证 parser 和连接状态可复用。RESET 是协议同步，不是重连、重置整个 Oracle 会话或回滚事务。

为恢复设置独立的绝对截止时间，重复信号不得延长期限。发送/恢复失败、协议状态不确定或超过期限时，立即将连接和关联句柄标记为不可复用，并执行不依赖远端响应的 transport abort。

驱动需要提供明确的强制断开能力，避免 Drop/close 在错误路径再次进行无界网络交互。SIGTERM 的恢复等待可以更短；具体时限由实现配置和集成测试确定。

事务是否可继续由实际执行结果及 Oracle 状态判断。取消不自动承诺整事务回滚成功。尤其 DML、commit 期间的网络错误可能使远端结果不确定：不自动重连并重试，不把不确定的写入报告为成功。

## 9. 事务设计

复用原 `transactionCallback` / `subtransactionCallback` 的调用时机：

| PG 事件 | 远端动作 |
| --- | --- |
| PRE_COMMIT | 远端 commit，失败可报告错误 |
| COMMIT / PREPARE 后续清理 | 幂等清理，不重复提交已完成事务 |
| ABORT | 尽力 rollback，失败使连接失效，不覆盖原始错误 |
| PRE_PREPARE | 保留原拒绝行为，不宣称支持两阶段提交 |
| 子事务首次使用 | 根据 `curlevel` 和原 savepoint 策略建立所需 SAVEPOINT |
| 子事务 ABORT | `ROLLBACK TO SAVEPOINT`，释放归属该层级的 SDK 资源 |
| 子事务 PRE_COMMIT | 更新层级；Oracle 无 RELEASE SAVEPOINT，不发送虚构命令 |

每个缓存连接维护事务层级、隔离级别、是否发生远端写入和结果是否确定。进入新事务时明确配置 READ COMMITTED / READ ONLY / SERIALIZABLE，防止缓存连接继承错误状态。

回调参数必须在登记至注销期间保持地址稳定。清理按“停止使用 -> 注销回调 -> 释放参数和连接”的顺序执行。即使 PG 上下文自动释放包装对象，Rust 注册表中的资源也要通过显式回调清理。

不承诺本地 PG 写入与远端 Oracle 写入具有分布式原子性；远端预提交成功后本地提交失败等窗口仍然存在。

## 10. 构建与配置

M0 已建立 oracle_rs_fdw fork；Rust 阶段按以下目录增加实现，原下载目录继续作为基线参考：

```text
oracle_rs_fdw/
  Makefile
  oracle_rs_fdw.c / oracle_rs_fdw.h     基于 2.9.0 的维护副本
  oracle_rust_utils.c             已建立的 M1 C 兼容层
  oracle_oci_utils.c              OCI 对照实现
  pg_interrupt_bridge.c
  include/rsdk.h
  sdk/
    Cargo.toml
    src/{lib,ffi,session,statement,bind,result,transaction,cancel,error}.rs
  tests/
  patches/                       驱动变更记录或使用独立 fork
```

Rust 构建路径已移除 OCI 头路径、`-lclntsh` 和 GIS 对象，增加 Rust staticlib；OCI 对照构建保留原依赖，两者互斥选择。Rust M1 开发库已可加载，但驱动和查询未实现，capabilities=0。驱动接入时锁定 revision 和依赖版本，使用可审查的补丁维护取消改造，避免依赖漂移。

项目、SQL extension、FDW 和安装库统一命名 oracle_rs_fdw，必须允许与 oracle_fdw 共存。SQL 辅助函数使用 oracle_rs_fdw_*，不创建原名称别名；保留内部 ABI 不复用原扩展身份。C/Rust 内部符号均受 ELF 导出白名单约束。同 backend 两种加载顺序的普通读写已验证；进程级信号与 OCI 的共存是取消阶段的独立验收项，详见开发设计。

优先支持用户名/密码、Easy Connect/TNS descriptor 和 TCP/TCPS。原选项按“可映射、行为变化、不支持”逐项记录。NNE、外部认证、旧 Oracle 版本、特定 wallet 和 Oracle Net 配置应基于实际驱动能力验证，不能由 OCI 兼容入口推导为支持。

## 11. 实施阶段与验收

### 阶段一：ABI、错误与资源基础

- 建立 staticlib 链接、原 ABI 包装和共享结构布局检查。
- 完成句柄注册、错误转换、panic 边界及 PG 异常清理。
- 排除 GIS，验证产物无 OCI 头/动态库依赖。

### 阶段二：只读扫描

- 连接、describe、prepare、bind、execute、fetch、close。
- 常用标量类型、精确 NUMBER、NULL、中文、基本条件和列下推。
- 验证首行、EOF、多个扫描、重复执行、rescan、批次边界和类型转换失败。

### 阶段三：取消闭环

- 驱动可中断等待、backend 信号唤醒、INTERRUPT/RESET、恢复期限和强制断开。
- 完成以下取消专项验证后，才声称支持 PG 查询取消。

### 阶段四：事务、写入和补充能力

- commit/rollback、SAVEPOINT、DML RETURNING、错误码映射。
- LOB、IMPORT FOREIGN SCHEMA、EXPLAIN 和所需连接选项。
- 移植适用的原回归测试，GIS 测试单独排除并注明原因。

### 关键验收矩阵

| 场景 | 必须观察到的结果 |
| --- | --- |
| 长 SQL / 锁等待中 SIGINT | 有界结束；PG 报 query canceled；远端停止当前操作 |
| `statement_timeout` | PG 报真实 timeout 原因，覆盖 execute、fetch 和 LOB 读取 |
| SIGTERM | backend 在期限内退出，退出路径不死锁、不无限恢复 |
| TCP 与 TCPS | 取消都成立；TCPS marker 经过 TLS 层 |
| 取消后继续查询 | 恢复成功的连接能执行 `SELECT 1 FROM dual`，无残留结果串入 |
| 多次取消 / 完成瞬间取消 | 不把迟到取消发送给下一操作，无重复恢复死循环 |
| 分片包、短写、EOF、网络黑洞 | 协议缓冲不丢失；恢复超时后丢弃连接 |
| PG 类型转换 / palloc 失败 | 不发生跨 Rust 栈跳转，句柄和游标可清理 |
| Rust panic 注入 | 不跨 FFI 展开，污染连接不可复用 |
| 取消 DML、SAVEPOINT 回滚 | 回滚边界正确，取消不误报整事务已回滚 |
| commit 响应丢失 | 不自动重试，不把未知结果报告为成功 |
| 数字/编码/日期边界 | NUMBER 精度、中文、多字节、NULL、时区及负 interval 正确 |
| 并行 PG backend | 每个 backend 独立连接；一个 backend 的取消不影响另一个 |

远端取消验证需要观察 Oracle 会话/语句状态或其他可核实证据，不能只以 PG 客户端收到错误作为成功标准。资源测试检查重复取消、失败重试和多轮事务后的注册表、游标与连接数量。

## 12. 实施前需确认的项目

1. 首个目标已确定为 Linux x86_64、PG 18、UTF-8，当前 Oracle 基线为 26ai Free 23.26.3；更多版本另行验证。
2. PG 各类中断的实际通知入口，特别是 statement_timeout 的 SIGALRM 路径。
3. 驱动补丁的可中断读写设计、TLS 缓冲处理及恢复绝对截止时间。
4. `oracleClientVersion` 的内部兼容返回值及 backend=rust 诊断输出；安装命名已在 M0 固定为 oracle_rs_fdw。
5. DML RETURNING、LOB、特殊数据类型和权限需求的逐项集成结果。

这些是待验证/待定细节，不改变微型 SDK、原 ABI 兼容层、C 侧 PG 报错和 thin 协议取消的总体设计。

## 13. 依据

本地源码：

- [oracle_rs_fdw.h](../oracle_rs_fdw.h)：共享结构与原接口。
- [oracle_oci_utils.c](../oracle_oci_utils.c)：连接、取数、事务、OCIBreak 和 LOB 原语义。
- [oracle_rs_fdw.c](../oracle_rs_fdw.c)：convertTuple、事务回调、oracleDie、oracleError 和 PG 内存分配。
- [oracle_gis.c](../oracle_gis.c)、[Makefile](../Makefile)：需排除的 OCI 构建依赖。
- [Rust Client](https://github.com/oracle/rust-oracledb/blob/e258557c38f52467f3f59d727c22390ed80144ec/src/client/mod.rs)、[Transport](https://github.com/oracle/rust-oracledb/blob/e258557c38f52467f3f59d727c22390ed80144ec/src/transport.rs)、[协议常量](https://github.com/oracle/rust-oracledb/blob/e258557c38f52467f3f59d727c22390ed80144ec/src/constants.rs)：已有 marker、超时恢复及 I/O 实现。
- [Rust 事务文档](https://github.com/oracle/rust-oracledb/blob/e258557c38f52467f3f59d727c22390ed80144ec/doc/txn_management.md)、[功能矩阵](https://github.com/oracle/rust-oracledb/blob/e258557c38f52467f3f59d727c22390ed80144ec/doc/appendix_a.md)、[字符集说明](https://github.com/oracle/rust-oracledb/blob/e258557c38f52467f3f59d727c22390ed80144ec/doc/globalization.md)：驱动能力及限制。

外部参考：

- [OCI Programming Basics](https://docs.oracle.com/en/database/oracle/oracle-database/18/lnoci/oci-programming-basics.html)：OCIBreak、非阻塞调用与 OCIReset。
- [Oracle Python thin protocol](https://github.com/oracle/python-oracledb/blob/main/src/oracledb/impl/thin/protocol.pyx)：外部 break、带内 marker、TCPS 和 reset 流程。
- [Oracle Python thin transport](https://github.com/oracle/python-oracledb/blob/main/src/oracledb/impl/thin/transport.pyx)：OOB break 的发送实现。
- [Rust Reference: undefined behavior](https://doc.rust-lang.org/reference/behavior-considered-undefined.html)：跨 Rust 栈跳转和析构约束。
- [Rustonomicon: FFI and unwinding](https://doc.rust-lang.org/nomicon/ffi.html#ffi-and-unwinding)：FFI unwind 与 panic 边界。

外部 main 分支可能变化；实际实现和复核应记录所参考的提交。本文关于已存在代码的结论以本节列出的本地基线为准。

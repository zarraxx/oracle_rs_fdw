# Rust 静态库 API / ABI v1 草案

日期：2026-11-05。目标：私有微型 SDK，保留 oracle_utils 调用方 ABI；不使用 pgrx，不复刻 OCI。

**规范入口是 [include/rsdk.h](../include/rsdk.h)。** 当前范围见 [M3 实现记录](M3_TYPES_IMPORT.md)：真实 thin 连接、非 GIS 类型、LOB 流、IMPORT、DML/RETURNING、事务和保存点均已实现；主动取消见 [M4 记录](M4_CANCEL.md)，capabilities=0x7f，driver_revision 标记 beta.7 基础 revision 与必要 FDW 补丁（SDK 0.5.0-beta7）。布局仍为 ABI v1。默认构建仍为 OCI，可用 BACKEND=rust 构建并以绝对路径测试，尚未替换已安装 OCI 版本。驱动升级与补丁清单见 [beta.7 记录](UPSTREAM_BETA7.md)。历史 M1 行为仅供实现过程追溯。


## 1. Linux 跨架构策略

ABI 面向 64 位本机 C 调用约定，覆盖 x86_64、AArch64、RISC-V64、LoongArch64；不暴露 CPU 指令集、内核结构、Rust 对象布局或 Oracle 客户端类型。不要求不同架构的 .a 文件互相使用，必须针对 PG backend 的 target triple 分别编译。

| 层次 | 约定 |
| --- | --- |
| 整数/布尔/状态 | uint32_t / int32_t / uint64_t；布尔使用有定义的位标志；不使用 C enum、long、size_t、ssize_t、wchar_t |
| 句柄 | uint64_t；不是地址，不等同于 OCI handle |
| 浮点 | IEEE 754 double；只用于 Oracle BINARY_FLOAT/BINARY_DOUBLE，NUMBER 走精确文本 |
| 字符串 | UTF-8 + 显式 uint64_t 字节长度；无隐式 locale/wchar 编码 |
| 指针 | 本进程原生指针，仅借用；Rust `#[repr(C)]` 对应自然对齐 C 结构，不使用 packed |
| 调用约定 | C 普通函数和回调，对应 Rust extern "C"；不使用变参 |
| 平台模型 | Linux LP64；pointer_bits=64 为当前要求 |
| 字节序 | ABI 信息返回 LE/BE；不把这些本机结构当文件/网络格式，不以 memcpy 方式编码 TTC |
| 并发模型 | 同一 PG backend 主线程串行调用，不跨进程共享，不在 postmaster 预建连接 |

当前范围限定为上述四种架构的 **Linux little-endian**，暂不考虑 Windows/macOS。取消共用同一套 PG 标志检查、socket 超时轮询及 Oracle Net INTERRUPT/RESET 实现，不为每种 CPU 编写一套取消逻辑。Rust 驱动及 TLS/加密依赖能否在各 triple 构建、Oracle 真实连接、目标机对齐和调用约定都必须单独验证。

对 RISC-V64 采用标准 RV64G/LP64D 类 target，对 LoongArch64 采用标准 GNU target；特殊 ABI、32 位、big-endian 尚不承诺。禁止通过 -fshort-enums、非默认 pack 等方式改变共享结构布局。

静态库产物采用 PIC、panic=unwind。Linux 使用 ELF export map；rsdk_* 是链接到新 FDW 内的私有符号，不进入公共安装符号空间。运行目标 CPU 的最低指令集必须显式选择，不使用构建机 `target-cpu=native` 作为发行版默认值。

## 2. 两层 ABI 及版本规则

```text
oracle_rs_fdw.c -- 原 oracleXXX ABI --> C bridge
    -- 私有 rsdk_* C ABI --> Rust staticlib --> rust-oracledb
```

原 oraColumn/oraTable/paramDesc 不直接传给 Rust。C bridge 负责 PG OID、原枚举、列槽、LONG 前缀和行下标转换；SDK 不包含 postgres.h、oci.h。内部接口不复制原 uint16_t 长度上限，采用 uint64_t 并在 C bridge 写回旧字段时做溢出检查。

`rsdk_get_abi_info(requested_abi, sizeof(info), &info)` 是引导接口，先于一切其他调用。它不读取未初始化输出，不需要错误对象。版本/大小/空指针不匹配时返回 -1，不写输出。成功填完整结构，包括版本、大小、能力、指针宽度、字节序、SDK 版本及驱动 revision。

v1 暂采用**精确版本 + 精确大小**，不是模糊的前缀兼容：所有版本化输入的 abi_version=1、struct_size=sizeof(类型)，保留字段为零。固定元素结构 RsdkSlice/Value/Bind/Column 的布局由该 ABI 版本整体限定。改变布局、枚举意义、所有权或原型必须升级 ABI；只新增能力/函数也必须更新 SDK 版本并由能力位显式开放。草案在接入驱动前可审查修订，不宣称已冻结公共 ABI。

capability 是**经过实现和验收的语义能力**，不是“驱动有相似方法”。例如 CANCEL 只有 PG 唤醒、协议恢复、期限和远端验证闭环后才能设置。capabilities=0 时没有远端驱动能力；已实现的本地协商、时钟、结果 view/release 可以调用，connect 入口可用于验证明确的 UNSUPPORTED 返回，其余未实现原型仍不可链接使用。

## 3. API 分组与原接口映射

| 新 API | 原兼容层用途/语义 |
| --- | --- |
| get_abi_info | 初始化和诊断；不冒充 OCI ClientVersion |
| monotonic_now_ns | 返回 SDK 统一的单调时钟，C 以它构造绝对截止时间 |
| connect / connection_close | 创建/关闭一条物理连接，oracleGetSession/CloseConnections 的缓存由 C 管理 |
| server_version | 五段服务器版本，oracleServerVersion |
| prepare / statement_describe | 准备 SQL、返回元数据；oraclePrepareQuery/Describe 的底层原语 |
| execute | 具名绑定、执行 SQL/PLSQL/DML，返回执行结果句柄；对应 ExecuteQuery/ExecuteCall |
| fetch | 返回下一批行；C 兼容层维持原 FetchNext 的 1 起始批内下标 |
| result_view / result_release | 本地只读描述符与显式释放，供 C 安全复制 |
| statement_close | 关闭游标和语句，可能有网络调用 |
| transaction | 原根事务/子事务回调的远端动作 |
| lob_read | 分块获取 LOB，oracleGetLob 在 C 中分配 PG 返回值 |

IMPORT FOREIGN SCHEMA 和 Oracle EXPLAIN 先复用普通 SQL/元数据原语，由 C bridge 保留原数据字典查询意图，不新建模拟 OCI 接口。schema/table/dblink 等标识符需正确引用；不使用未转义拼接把它们变成任意 SQL。GIS 首阶段明确不支持。

## 4. 句柄、所有权和关闭

句柄 0 无效。SDK 注册表按类型、slot、generation 检查，generation 用尽时退休 slot，避免旧句柄复活。只允许回传本实例返回的句柄；随机整数、跨 backend/线程/fork 使用违反调用契约。驱动状态在子进程首次使用时还需核对进程身份，不能复用父进程 socket。

```text
connection
  statement
    metadata / execution / batch result
      LOB reference (owned by result)
        byte chunk result
```

- C cache 持有 connection；每个不透明 oracleSession 包装只借用该 connection，可各自持有 statement。SDK 不根据用户名偷偷复用连接。
- 多语句可以共享一条 connection，但同一时刻仅一个网络操作。同步调用不会创建并发执行线程；取消使用操作上下文唤醒，不借另一线程争抢连接 Mutex。
- 输入 slice、bind 数组、operation、callback context 仅在本次调用期间借用，需要长期留存时 SDK 复制。函数返回后不保留 C 指针或调用 callback。
- slice len=0 时 data 可以为 NULL；len>0 必须指向有效的连续可读内存。长度/乘法/地址范围需检查溢出；合法性检查不能证明任意非空指针有效。指针对齐、有效性、无数据竞争由 C 调用方保证。
- result 拥有不可变 columns/cells/bytes；view 只是借用，不是另一份所有权。无 NUL 保证，C 不可 strlen、不修改、不 pfree，不可使用 Rust 指针作为可写原列槽。
- **一个 statement 有活动 result 时，不得重执行、fetch 或正常关闭该 statement**，必须先 release；避免 LOB 悬空、覆盖首批数据或驱动游标生命周期冲突。其他 statement 可工作，LOB 远端有效期仍受事务边界约束。
- LOB handle 不单独 release，随 parent result 释放。读取的 chunk 是子 result，先 release chunk 再 release parent；正常释放 parent 时存在子资源则返回 HANDLE 错误，不部分释放。
- commit/rollback/层级切换前释放所属范围的结果和语句；存在依赖时正常事务 API 报错。C 的中止清理先关句柄，必要时放弃连接，不能带活动 view 提交事务。
- result_release 是纯本地操作，无网络、无 callback。可能阻塞/访问网络的驱动 Drop 必须在实现时拆分成受 op 约束的 close 或延迟清理，不能藏在 release 中。
- **关闭契约**：正常 connection_close 拒绝未关闭子资源；CLOSE_ABORT 仅本地废弃 transport，级联使子句柄/view 失效，不等待远端响应，op 可为 NULL。ABORT 后保留 tombstone 供幂等清理；已发放句柄重复 close/release 可成功，其他失效访问返回 HANDLE。不能把所有随机未知句柄都当作已关闭。

M4 的 CLOSE_ABORT 先本地断开 transport，再释放子资源，op 可为 NULL，不执行协议关闭 I/O。正常关闭仍受操作上下文约束。

Rust buffer 只由 SDK 释放，PG buffer 只由 PG 释放。C 包装在 PG_TRY 中复制，PG_CATCH 中调用正常返回的本地 SDK 清理再 PG_RE_THROW。任何 PG ERROR/longjmp 都不得跳过 Rust 栈。

## 5. 执行与取数

prepare 的 statement_kind 明确 QUERY / COMMAND / RETURNING；SDK 验证 SQL/驱动结果是否匹配，不能仅凭字符串前缀假定它的语义。

QUERY execute 返回 EXECUTION 类型 result，不消费调用方可见的任何行。允许驱动预取，但**第一轮 fetch 必须从第一行开始**。C 释放 execution result，再 fetch；每批复制到旧列槽后逐行返回，批内 1 起始，EOF 为 0。SDK 行数组本身 0 起始，不直接复用旧下标。

fetch max_rows>0，返回 OK + 非空 ROWS result；有部分末批时返回 OK，LAST 标志表示已知结束。之后 fetch 返回 EOF + 0 行的 ROWS result（需要 release，可能携带 LAST）。EOF 不是错误，error 被清空；不得返回 OK + 0 行造成死循环。

COMMAND execute 返回 EXECUTION，affected_rows 只有 AFFECTED_VALID 时可读；DDL/PLSQL 不虚构行数。RETURNING execute 返回 EXECUTION，含 row-major cells 和按绑定顺序排列的 OUT/INOUT columns；列名为绑定名。多行 RETURNING 的形状和驱动支持必须验证，未支持时拒绝，不把数组当单行。QUERY 的绑定只接受 IN；未支持的 INOUT/PLSQL 组合显式拒绝。

bind name 不带冒号，大小写敏感，禁止重复，重复 SQL 占位符按该名关联；不把所有值绑定成字符串。OUT 的 type 指明期待输出类型、bytes/f64/lob 为空，output_limit_bytes 是该值的允许字节上限，超出报错不静默截断。输入 LOB 先用 UTF-8/bytes，逐项实现流式写入；不可把任意 lob 整数作为输入值。未知标志、非法方向、类型/载荷不匹配一律拒绝。

execute 重复执行必须重新设置所有绑定并清除旧 EOF/行计数状态；业务 SQL 不自动重试。网络错误后的 DML 或 commit 结果不确定时，transaction_state=UNKNOWN、connection_state=BROKEN，禁止继续复用和自动重放。

## 6. 值、元数据与编码

RsdkValue 是带 type/flags 的固定结构，没有跨语言 union。NULL 用 NULL 位表达，其余载荷全零；空 bytes 不等于 NULL。Oracle 空字符串入库变 NULL 的语义保留。未使用字段必须零，读取前先验证 type/flags。

| 类型 | ABI 载荷 |
| --- | --- |
| TEXT / LONG | UTF-8 counted bytes；Oracle CHAR/NCHAR 的补空格语义保留，charset_form 决定输入 national 类型 |
| NUMBER | ASCII `[+-]?digits[.digits][E[+-]?digits]`，不含千分位/locale；禁止经过 f64，非数字特殊值不接受 |
| F32 / F64 | f64_value；F32 先按 IEEE binary32 取值再无损提升；NaN/Inf 单独验证 |
| BYTES / LONG_RAW | 原始字节，无字符串约定；LONG 前缀只在 C bridge 构造 |
| DATE / TIMESTAMP / LTZ | ASCII `sYYYY-MM-DDTHH:MM:SS[.fffffffff]`；year 显式正负号、至少四位，采用天文年（0000=1 BC），不含 session locale |
| TIMESTAMP_TZ | 上述格式再加数值 `+HH:MM`/`-HH:MM`；保存时间点和偏移，不承诺保留 Oracle region 名称 |
| LTZ | 在连接 options.timezone 对应的固定会话时区归一化；C bridge 将规范格式转换为原 PG 输入契约 |
| INTERVAL_YM | ASCII `signYears-MM`（例如 `-2-06`），MM=00..11，整体符号独立 |
| INTERVAL_DS | ASCII `signDays HH:MM:SS.fffffffff`，整体符号；禁止 C 旧转换再次反转符号 |
| CLOB/NCLOB/BLOB/BFILE 输出 | lob 句柄；数据按 lob_read 读取，不能把它当 OCI locator |
| 不支持的对象/GIS/XMLTYPE | 元数据保留 oracle_type_name，type=UNSUPPORTED；实际访问明确报不支持 |

RsdkColumn 的 precision/scale 仅在对应 VALID 位存在时有意义；nullable/key/字符长度语义单独用 flags。max_bytes/max_chars=0 表示未知，不意味着列只能存空值。nrows*ncols 溢出或超出宿主 usize/分配上限时在分配前报 RESOURCE/ARGUMENT 错误。

LOB offset 按 SDK 字节流，CLOB/NCLOB 是 UTF-8，BLOB/BFILE 是原始字节。不能把 UTF-8 字节偏移直接传给 Oracle 字符偏移 API。v1 对字符 LOB 只要求顺序 offset：0 或上一 chunk 结束处；非顺序请求可返回 UNSUPPORTED。chunk 为 BYTES result，nrows/ncols=0，bytes 是实际内容；max_bytes 对 UTF-8 至少为4，不能切断字符，达到终点返回 EOF，不能以空 chunk 循环。LAST 标明已知终点。LOB 写入、BFILE 权限、网络断连在后续能力验收中单独覆盖。

## 7. 事务层级

ENTER(level=1) 建立对应 isolation 的根事务；ENTER(n>=2) 按原 curlevel 创建所有需要的保存点。相同已进入 level 是幂等，不重新设置隔离级别或重建保存点。

SUBCOMMIT(n) 将逻辑层级降到 n-1，不发送不存在的 Oracle RELEASE SAVEPOINT；SUBROLLBACK(n) 回滚到 n 并抛弃更深层状态，逻辑层级降至 n-1。根 COMMIT/ROLLBACK 必须 level=1，完成后 TX_IDLE。未进入的层级、跳错层级或活动子资源必须报错。连接级事务状态与嵌套层级由注册表维护，不能每个 oracleSession 独立提交同一物理连接。

连接只读扫描也要有事务结束/中止清理。无 2PC，无跨两套 FDW 原子提交。DDL 的 Oracle 隐式提交和任意 PL/SQL 内提交需要如实保留，不承诺可由 PG ROLLBACK 撤销。

## 8. 错误契约与 oracleError

调用方先初始化 RsdkError 的 abi_version/struct_size，其余为零。无效/缺失 error 参数时返回 ERROR，不能再通过它报告错误；有效 error 在每次成功/EOF 后清零保留 header，失败时写完整诊断。不读取全局 last_error，避免后续清理覆盖原因。

错误含 kind、正 Oracle error code（没有则0）、connection_state、transaction_state、cancel_reason、operation_id、operation、message/detail。文本固定容量、UTF-8、NUL 终止，按字符边界截断并设置 TRUNCATED；不带密码和默认绑定值，消息不能作为 printf 格式串。

kind=ORACLE 后，C 按 oracle_code 保留唯一约束/非空/外键/序列化/死锁等现有 SQLSTATE 策略。SDK 不调用 PG。C 必须先保留原 error，在独立 error 对象中做清理，然后执行 CHECK_FOR_INTERRUPTS 和 oracleError/ereport。silent/noerror 是 C 清理路径的报告政策，不能让 SDK 返回虚假成功。

除 bootstrap 外的所有 Rust 导出实现需要 catch_unwind；panic 转 ERR_PANIC 并废弃相关连接。bootstrap 本身无分配/回调、固定边界复制，不依赖可抛异常路径。OOM abort、UB、SIGSEGV、PG longjmp 不由 catch_unwind 处理。

## 9. 每操作取消与 Linux 唤醒

每次可能阻塞的 API 都携带 RsdkOperation：backend 内单调不重复的 operation_id、绝对 deadline、恢复预算、轮询上限、Linux 唤醒源和轻量取消查询函数。operation_id 在 connect/prepare/fetch/commit 等调用间都不同，不能只按 SQL 编号；溢出不复用。

monotonic_now_ns 与 deadline 使用同一 SDK 时钟域，epoch 不透明：Linux 使用 Rust Instant 的单调计时，不假设不同 backend 或不同架构共享 epoch。0 表示没有用户 deadline，仍须响应取消；预算相加溢出拒绝。poll_interval_ms 范围1..100，recovery_timeout_ms 非零；SIGTERM 时 C 可传更短恢复预算。

| wake_kind | wake_handle 含义 | 平台职责 |
| --- | --- | --- |
| NONE | 必须0 | 使用有界轮询检查 callback；不能在长阻塞 recv 中等不到检查 |
| POSIX_FD | 可用 int 表示的非负 nonblocking fd | C 信号适配器发通知；SDK 只观察就绪，C callback/适配器负责排空与通知状态；不关闭或修改该 fd |
| WINDOWS_EVENT | 历史预留值 | 当前范围不实现，返回 UNSUPPORTED |

不支持的唤醒类型返回 UNSUPPORTED，不能 reinterpret 成 socket。后续若需要通知 fd，可统一采用 Linux poll/eventfd 等机制，无须按 CPU 架构分别实现；TLS 还需正确处理用户态已缓冲数据。M4 已实现 NONE 的有界轮询；其他 wake 类型明确拒绝。初次建连和 TCPS 的验证边界见 [M4 记录](M4_CANCEL.md)。

check_cancel 只在正常执行上下文调用，读取/排空通知并返回 QUERY/TIMEOUT/TERMINATE 位，不清 PG 原因，不调用 ERROR/分配/中断检查，不重入 SDK。它是唯一允许的 C callback，不是 PG 函数回调入口。context/唤醒源直到 Rust 返回始终有效。

`oracleCancel(void)` 保留在 C 信号适配器，只记录通知，由正常上下文轮询读取，不调用任何 rsdk 函数。SDK 进入阻塞等待前和唤醒后检查取消；即使 SQL 已完成也返回挂起取消，不能把迟到 marker 发给下一操作。TERMINATE 优先，其次 PG timeout，再 query；deadline 超时与 PG timeout 分开记录，不能冒充 PG statement_timeout。

正常路径在持有连接的上下文发送 in-band thin INTERRUPT，收到服务器 marker 后发送 RESET。TCP 恢复已经验收；TCPS 尚未验收。恢复预算到期标记连接 BROKEN 并强制断开。正常取消不自动等同于整事务回滚；SDK 返回后 C 检查真实 PG 中断标志再报错。

## 10. 验证与当前边界

运行：

```bash
python3 dev/rsdk-bindings.py       # 修改头文件后生成 #[repr(C)] Rust 镜像
python3 dev/check-rsdk-abi.py      # 离线构建，无 Oracle/PG 依赖
```

验证包括：11 个结构的 sizeof/alignof/每字段 offset、C 直接链接 Rust archive 并调用引导接口、错误版本/短输出/NULL 输出不写内存、成功协商和 capabilities=0x3f、C++ 头文件语法。

本次宿主实测为 Linux x86_64。当前 Clang freestanding 的交叉 C 静态断言覆盖 x86_64/aarch64/riscv64/loongarch64 Linux，结构布局均与宿主一致。**交叉检查仅证明 C 布局，不证明目标 Rust 编译、C/Rust 调用或数据库功能。** 本机只有 x86_64 Rust target，其他目标尚未执行 Rust/native 联调。

实测记录见 [ABI 验证记录](ABI_VALIDATION.md)。

生成器从头文件生成 Rust 镜像，遇到不支持的字段语法直接失败；检查脚本会拒绝过期镜像。未来引入复杂类型时改用审核过的绑定生成方案，不能静默猜测类型。

每个目标平台最终还需 target std/交叉编译器/sysroot、staticlib 链接、新 FDW 导出隔离、目标机或模拟器 C→Rust 调用、真实 PG/Oracle 测试。验证至少包含 RETURNING、LOB、取消/协议恢复、错误 longjmp 边界和原版同 backend 双加载顺序。当前能力与剩余限制以 M3 类型记录和 M4 取消记录为准。

LOB 当前采用顺序字节流，4 字节至 16 MiB 的 chunk；偏移和结果所有权约束以头文件及 [M3 记录](M3_TYPES_IMPORT.md) 为准。历史设计中的随机 LOB 定位尚未实现。

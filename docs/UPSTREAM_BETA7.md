# 官方 beta.7 升级与补丁缩减

日期：2026-12-18。驱动从 `e258557c38f52467f3f59d727c22390ed80144ec`
迁移至 Oracle 官方 tag **v26.0.0-beta.7**，固定 commit
`fca611c868ecf537ea686143fcea6242179830a0`。
SDK 版本为 `0.5.0-beta7`；C ABI 保持 v1，capabilities 保持 `0x7f`。

本次以 beta.7 源码为主体，保留官方 RowSink、借用缓冲区、包处理、超时和错误处理。
只迁移 FDW 所必需且上游尚未提供的功能。

## 已回归上游实现

| 原本地改动 | beta.7 的处理 |
| --- | --- |
| `Error` 实现标准错误接口 | 删除本地实现，使用官方 `Error::source()` 和标准错误链 |
| LOB I/O 保留原始 Oracle 错误 | 删除本地实现，使用官方 LOB 错误包装 |
| 取消恢复时保留半包 | 使用官方 `available_bytes/used_bytes` 收包逻辑，删除旧版包压缩修复 |
| 将驱动 `forbid(unsafe_code)` 放宽 | 删除；驱动保留官方 `forbid(unsafe_code)`，C 指针调用只发生在本项目 SDK 中 |
| 旧 Response 结果处理 | 使用官方 RowSink/缓冲区流程，不携带旧 Response 实现 |

官方读写超时、死连接处理、TLS provider、LTZ 时区等更新均随 beta.7 基础引入。
驱动依赖使用官方 Cargo.toml，SDK Cargo.lock 相应更新；未修改官方依赖声明。

## 当前仅保留的补丁

当前构建只使用 [rust-oracledb-beta7.patch](../dev/patches/rust-oracledb-beta7.patch)。
旧 M3/M4 补丁已从当前目录移除，在 Git 历史的 `e6fa499` 中可查。

| 功能 | 保留原因 | 涉及的驱动文件 |
| --- | --- | --- |
| LOB 定位器绑定 | 官方 Lob 尚未实现 ToDbValue/ToBuf；FDW 写入临时 LOB 需要绑定定位器 | lob.rs |
| UTF-16 分块边界 | 官方 CLOB/NCLOB Read 仍可能在高代理项后截断；4 字节及大值测试需要完整字符 | lob.rs |
| LOB RETURNING 数组 | 官方 RowSink 将需要延迟处理的数组当作标量，导致 returned data 转置 panic；需保留数组形状并递归完成定位器 | row.rs、row_sink.rs |
| 主动取消 | 官方 call timeout 尚不能替代 PG 取消回调及独立绝对恢复期限；请求完整发送后执行 INTERRUPT/RESET | interrupt.rs、client/mod.rs、transport.rs、lib.rs |
| 本地 ABORT | 失败恢复后必须直接断开，禁止 Drop/LOGOFF 再次等待网络 | connection/mod.rs、connection/conn_impl.rs、client/mod.rs、transport.rs |

网络读、写、flush 共享一个轮询函数，复用官方 I/O 错误/断线处理。
驱动回调为安全 Rust closure；SDK 在本次同步调用生命周期内包装 C callback/context。
取消模块和测试仍保留，不能为减少补丁行数删除恢复期限、半包、写阻塞与上下文验证。

旧累计补丁涉及 10 个文件、888 行、31,970 字节；新补丁涉及 9 个文件、828 行、28,939 字节。
这是包含测试和 diff 上下文的补丁文件大小，不等于生产代码行数。
新 RowSink 需要额外保留数组形状，因此此次以减少重复实现和上游侵入为主。

## 验证

宿主 Linux x86_64、PostgreSQL 18.6、Oracle Free 23.26.3。
结果位于 `test-results/beta7/`：

- 基本类型 SQL：OCI 与 Rust 输出严格一致。
- 非 GIS 类型、IMPORT、BFILE、大值 LOB/LONG/XML：对照及内容断言通过。
- 原版主 SQL 非 GIS 部分、IMPORT 和预期错误 SQLSTATE：与 OCI 输出一致。
- PG bridge、错误恢复、事务与保存点：通过。
- 原版/新版两种加载顺序：statement_timeout、pg_cancel_backend、SIGTERM、保存点取消、相同 SID 恢复、实际 FETCH 取消、黑洞恢复期限及本地 ABORT 通过。
- SDK 单元测试、驱动本地单元测试、SDK 和驱动库 Clippy、四种 Linux C ABI 布局检查：通过。
- 补丁从干净官方 tag 应用、重复调用 prepare-driver、反向校验与独立检出构建：通过。

驱动全目标 `clippy -D warnings` 仍会在上游 integration tests 的 lint 上失败；不为此扩充驱动补丁。
本项目检查 SDK 全目标与驱动库，并运行本地驱动单元测试。

取消和平台边界仍以 [M4 记录](M4_CANCEL.md) 为准：TCP 已运行验收，TCPS、其他 Linux 架构、首次 DNS/TCP 建连取消及部分故障注入尚未完成。
本次没有向 Oracle 上游提交 PR，也没有声称所保留修复已被官方接受。

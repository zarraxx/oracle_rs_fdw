# M4：主动取消与协议恢复

> 历史阶段记录。当前驱动为官方 beta.7，补丁与验证以 [升级记录](UPSTREAM_BETA7.md) 为准。

日期：2026-11-05。`BACKEND=rust` 现支持 PG `statement_timeout`、`pg_cancel_backend` / SIGINT、`pg_terminate_backend` / SIGTERM，以及私有 SDK 的取消回调和绝对 deadline。保留 `oracleCancel(void)` 内部 C ABI，不使用 pgrx。SDK ABI 仍为 v1，版本 `0.4.0-cancel`，capabilities 为 `0x7f`。

## 调用和信号边界

`oracleCancel` 只写入 `volatile sig_atomic_t` 标志。PG 自身的 SIGINT、SIGALRM、SIGTERM 处理器维护 PG 中断原因。每个 `RsdkOperation` 携带轻量 C 回调，检查 `ProcDiePending`、`QueryCancelPending` 和适用的 PG holdoff 状态；不清除 PG 中断标志，不调用 PG ERROR、分配器或 SDK。

驱动在同一 backend 线程的网络读、写及 flush 之间检查回调。没有取消线程，也不从 signal handler 锁连接、发送网络报文或进入 Rust。C bridge 使用 50 ms 的轮询间隔、2 秒独立恢复预算；SDK 接受 1–100 ms 间隔。实际等待还受操作系统调度和 socket 超时粒度影响。

SDK 用 RAII guard 在当前线程安装操作上下文，返回时移除；Rust 持有的 C callback/context 不超出调用期限。Rust 返回后，C 先清理失效连接，再执行 `CHECK_FOR_INTERRUPTS()`，保留 PG 原始的 timeout / user request / termination 信息。PG ERROR/longjmp 不跨 Rust 栈。

## Oracle Net 恢复

请求完整发送后，取消采用 **in-band Oracle Net INTERRUPT marker**，随后等待服务器 break/reset marker，再发送 RESET，排空恢复响应并解析真实 Oracle 错误。收到 `ORA-01013` 且响应处理完成，连接返回 READY；下一条 SQL 使用同一 Oracle SID。

本实现没有调用 OCI，也没有使用 TCP urgent/OOB。Oracle 官方 [Python thin 驱动的协议实现](https://github.com/oracle/python-oracledb/blob/main/src/oracledb/impl/thin/protocol.pyx) 同样提供非 OOB 的 INTERRUPT/RESET 路径，作为协议时序参考。正常取消是服务器中断当前操作；本地关闭 socket 用于无法恢复的情况。

恢复采用独立的单调绝对截止时间，不因重复取消延长。请求发送只完成一部分时，不能向半个请求追加 marker，直接断开。半个接收包会保留并继续组包；取消与正常响应竞争时，恢复流程排空先到的数据，避免残留 break 响应污染下一操作。

恢复超时、协议失败或不确定状态返回 BROKEN / TX_UNKNOWN。`RSDK_CLOSE_ABORT` 先 shutdown/drop transport，再级联释放资源；不发送 LOGOFF、TLS close_notify 或等待远端响应，`op` 可以为 NULL。C 从缓存移除坏连接，后续访问重新连接。取消 COMMIT 发生错误时按结果不确定处理，禁止自动重试提交。

## 错误和事务

| 情况 | SDK 错误与状态 |
| --- | --- |
| 操作开始前已取消 | CANCELLED / TIMEOUT，未发出远端请求，Oracle code 为 0 |
| 已发送请求，恢复成功 | CANCELLED / TIMEOUT，保留真实 Oracle code，连接 READY |
| 恢复失败或期限到达 | CANCELLED / TIMEOUT，连接 BROKEN、事务 UNKNOWN；未收到 Oracle 错误时 code 为 0 |
| COMMIT 错误 | 连接 BROKEN、事务 UNKNOWN；不把取消解释为“提交一定没有发生” |

`cancel_reason` 保留 QUERY / TIMEOUT / TERMINATE 位。SDK deadline 使用 `rsdk_monotonic_now_ns` 的时钟域；TERMINATE 优先于 SDK timeout。PG `statement_timeout` 由 PG 中断标志及 C 错误处理识别，并不冒充 SDK deadline。

取消一条语句不代表整个事务自动回滚。PG 随后执行事务/子事务回调：保存点外先前写入可保留，保存点内的写入随回滚撤销。中止清理失败时废弃连接，不在失败清理中抛出第二个错误。

## 验证

在专用 PG 18.6 / Oracle Free 23.26.3、Linux x86_64 环境运行：

```bash
source ../tests/oracle_fdw_baseline/env.sh
bash dev/build-rust.sh -j2
python3 dev/test-rust-cancel.py
# 另一种扩展加载顺序：
RUST_LOAD_FIRST=1 RESULT_DIR="$PWD/test-results/m4-reverse" python3 dev/test-rust-cancel.py
```

结果保存在 `test-results/m4-final/`。取消专项包含：

- 连续三次 `statement_timeout`，以及三次外部 `pg_cancel_backend`；均断言 SQLSTATE 57014 和相同 Oracle SID，随后查询成功。
- 在真实远端 DML 和 PG SAVEPOINT 之间取消，回滚后只保留保存点之前的行；同时访问原版 OCI 外表。
- `pg_terminate_backend` 在长 SQL 中及时结束 backend；两种扩展加载顺序分别执行。
- 原生 C→Rust 测试 SDK deadline、QUERY/TERMINATE 回调、预取消、实际 FETCH RPC 的取消。已发送请求收到真实 ORA-01013；预取消不伪造该错误。
- TCP 代理在发送 SQL 后黑洞双向流量，验证恢复预算、BROKEN/UNKNOWN，以及 NULL operation 的快速 ABORT。
- 单元测试验证分片包接收后取消并恢复组包、写阻塞可取消、超时设置恢复、上下文释放和独立恢复期限。

基本类型、非 GIS 类型/IMPORT/大值、上游非 GIS SQL 和原版共存桥接用例也重新运行。ABI 结构未变；四个 Linux 目标的 C 布局编译检查通过，它不代表这些架构的 Rust 构建或运行验收。

## 边界

- **当前取消运行验收覆盖 TCP / Linux x86_64。** TCPS 使用相同检查点，但尚未用 TLS Oracle 实例验证恢复；不声明 TCPS 已验收。取消共用同一套 Linux 实现，ARM64、RISC-V64、LoongArch64 需要的是构建和运行验证，无须各自重写取消。当前不考虑 Windows/macOS。
- `wake_kind=NONE` 的有界轮询已实现；POSIX_FD 尚未实现；WINDOWS_EVENT 仅作为历史 ABI 预留值保留，当前不开发。两者传入时均明确返回 UNSUPPORTED。
- 名称解析、初次 TCP 建连和驱动连接重试 sleep 仍使用上游阻塞实现，**不在 50 ms 取消响应保证内**。连接建立后的协议读写/认证可以检查取消；认证未完成时直接断开，不做会话 RESET。
- 当前环境的 `DBMS_SESSION.SLEEP` 不及时处理 break，官方 Python thin 驱动也复现。Rust 在约“取消触发时间 + 2 秒恢复预算”后弃连接返回；不能保证远端不可中断过程在此刻结束。普通 CPU 长 SQL 的正常取消已用真实 ORA-01013、同 SID 后续查询验证。
- 尚未逐项做真实 LOB 流中途取消、锁等待取消、TCPS 和 COMMIT 响应丢失故障注入；LOB 使用相同传输检查点，已有 LOB 大值回归通过。上述测试仍需补充，不能从共享代码推断全部场景均已验收。

驱动固定基础 revision 为 `e258557c38f52467f3f59d727c22390ed80144ec`。`dev/patches/rust-oracledb-m4.patch` 是包含 M3 类型修复的累计补丁，`dev/prepare-driver.sh` 校验 revision，并只接受干净基础代码或已经完整应用的补丁；遇到其他本地改动冲突直接报错，不覆盖。这些历史补丁保留在 Git 历史中；当前构建只使用 beta.7 必要补丁。

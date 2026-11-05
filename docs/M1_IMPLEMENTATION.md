# M1 实现进度

> 历史阶段记录：当前已进入 [M2](M2_IMPLEMENTATION.md)，connect 与基础驱动操作已实现；当前能力位、测试及边界以 M2 记录为准。

2026-11-05。本次开始落地 SDK/FFI/C 兼容层，未接入 rust-oracledb 网络驱动；尚未完成整个 M1，更未完成可查询的 Rust FDW。

## 文件和构建

原 `oracle_utils.c` 分离为两个明确的后端实现：

- `oracle_oci_utils.c`：原 OCI 实现，仅改文件名，供对照构建。
- `oracle_rust_utils.c`：新 C 兼容层，保留原 oracleXXX 原型；调用 rsdk 并在 Rust 返回后报告 PG 错误。GIS 和查询未实现时明确报 FEATURE_NOT_SUPPORTED。

`BACKEND=oci` 编译前者和原 GIS；`BACKEND=rust` 编译后者、链接 Rust staticlib，不包含 OCI 头/库，不编译原 GIS。两条路径使用独立 build 目录和相同的新扩展身份，同一个安装位置只能选其中一个。当前已安装的 fork 仍是 OCI，Rust 开发库用绝对路径在测试数据库中加载。

```bash
bash dev/build-oci.sh -j2
bash dev/build-rust.sh -j2
cargo test --offline --locked --manifest-path sdk/Cargo.toml
cargo clippy --offline --locked --manifest-path sdk/Cargo.toml --all-targets -- -D warnings
python3 dev/check-rsdk-abi.py

# 在项目父目录设置既有专用测试集群环境，再进入本项目。
source ../tests/oracle_fdw_baseline/env.sh
bash dev/test-rust-m1.sh
```

Windows 项目目前仍是 OCI 历史构建文件，已同步改名，不代表 Rust Windows 扩展构建已实现。跨架构 C ABI 布局检查继续保留四种 Linux CPU 及 Windows/macOS 检查。

## 本次已实现

| 模块/API | 行为 |
| --- | --- |
| handle.rs | 类型化 slot、generation、失效检查、旧 token 幂等关闭、子资源保护、代次耗尽退休、fork 后 PID 拒绝 |
| error.rs | 固定错误信封、UTF-8/NUL 边界截断、TRUNCATED 标志、正常返回清空错误、catch_unwind |
| rsdk_get_abi_info | 保留原协商实现，capabilities=0，driver revision 为空 |
| rsdk_monotonic_now_ns | SDK 自身单调时钟域，非零时间，检查溢出，不依赖 POSIX 专有类型 |
| rsdk_result_view/release | 本地不可变 byte-result view、句柄验证、重复释放；当前生产 API 尚不能创建结果，构造/生命周期由单元测试验证 |
| rsdk_connect | 校验选项/操作的 ABI、reserved、隔离级别、预算、UTF-8 等，然后明确返回 UNSUPPORTED，输出 handle=0；不会创建 socket |
| oracle_rust_utils.c | 原 ABI 的链接入口，connect 错误跨 Rust→C 返回、PG SQLSTATE 映射、GIS/未实现操作拒绝 |
| oracle_rs_fdw_diag | Rust 构建显示真实 SDK 名称和能力，不输出虚构 OCI 客户端版本 |

原 C/Rust 共享结构未改变。`rsdk_*` 和内部 oracleXXX 继续由新共享库的 ELF 白名单局部化。`oracleCancel` 目前只设置 C sig_atomic_t 标志，未接入等待、PG 信号或 thin INTERRUPT/RESET，**尚不支持及时取消**。

## 本次验证

- 7 项 Rust 测试通过：错误截断、panic 捕获和后续清空、无效错误信封、过期句柄不能关闭新资源、父子释放及代次退休、结果 view 生命周期、单调时钟及参数拒绝。
- 原生 C 直接链接 `.a`：时钟、错误参数、明确不支持的连接、无效句柄和错误复位均通过。
- ABI 布局、C++ 头文件、八个交叉 C target 布局检查通过；非宿主 Rust target 未运行。
- OCI 和 Rust 两条构建均成功。Rust `.so` 的 ldd 无 libclntsh，仅有宿主运行时依赖；动态导出仍为原有 12 个 PG/新 SQL 入口。
- PG 18.6 专项：同一 backend 加载原版与 Rust 开发库，连接请求收到 FEATURE_NOT_SUPPORTED；20 次子事务失败后仍可调用两套诊断，无 backend 崩溃。
- 本次未运行 Oracle 查询回归，因为 Rust 尚无查询能力。OCI 完整回归结果仍见 M0 记录，不能把本次错误路径测试当作 Oracle 功能通过。

本地日志在 `test-results/m1-20261105/`（Git 忽略）。测试脚本创建唯一临时数据库，成功后删除，失败保留；不覆盖已安装 OCI fork。

## 后续实现顺序

1. 引入固定 revision 的 rust-oracledb；实现连接所有权、缓存引用和 PG 事务/退出回调。capabilities 仅在功能实测后开放。
2. 将 registry 的 byte-result 扩展为拥有列/值/LOB 的结果对象，完成 C 复制和 PG_CATCH 资源清理。
3. 实现 prepare/describe/execute/fetch，先验证一条只读 SELECT 和常见标量类型，再逐项推进。
4. 接入会话后，panic 错误需废弃受污染连接；当前没有会话，不能据现有 panic 测试声称驱动状态已恢复。
5. 取消等待/信号、事务写入、LOB 等按既定阶段验收，保持未实现功能明确拒绝。

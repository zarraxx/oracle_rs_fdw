# API/ABI 骨架验证记录

> 历史阶段记录：当前支持范围、驱动补丁与最新验收见 [M3 实现记录](M3_TYPES_IMPORT.md) 和 [M4 取消记录](M4_CANCEL.md)。

日期：2026-11-05。状态：API v1 草案与静态库协商骨架通过检查，PG 仍使用 OCI；尚未实现连接、句柄注册表、Oracle 错误转换及取消操作。

环境为 Linux x86_64，rustc 1.98.1、Cargo 1.98.1、Clang 19.1.7。通过以下命令验证，无需 Oracle/PG 服务、无依赖下载：

```bash
python3 dev/check-rsdk-abi.py
cargo clippy --offline --locked --manifest-path sdk/Cargo.toml -- -D warnings
```

| 验证项 | 结果 |
| --- | --- |
| C / Rust 11 个结构的 sizeof、alignof 和全部字段 offset | 通过，宿主真实编译运行 |
| C 直接链接 Rust staticlib 调用 rsdk_get_abi_info | 通过；正确版本成功，capabilities=0 |
| 版本不匹配、输出大小不足、NULL 输出 | 拒绝；前两项验证未写入原输出内存 |
| C++11 头文件语法 | 通过 |
| Rust 镜像与规范头文件同步 | 通过 |
| clippy，warnings 视为错误 | 通过 |
| Linux x86_64 / AArch64 / RISC-V64 / LoongArch64 C 交叉布局 | 全部通过，freestanding 编译静态断言 |
| Windows x86_64 / AArch64 C 交叉布局 | 通过，freestanding 编译静态断言 |
| macOS x86_64 / arm64 C 交叉布局 | 通过，freestanding 编译静态断言 |

核心结构大小：Slice=16、AbiInfo=152、Error=3176、Operation=64、ConnectOptions=80、Value=40、Bind=72、Column=64、PrepareOptions=32、ResultView=72、Transaction=16 字节。除 Transaction 的自然对齐为4外，其余为8。这是本次目标集的检查结果，不是允许绕过 sizeof/offsetof 检查的理由。

完整宿主输出和逐目标结果在本工作区 `test-results/abi-v1-20261105/layout.log`（Git 忽略）。本机仅安装 x86_64 Rust target，其他架构/系统尚未编译 Rust archive、运行 C→Rust 或执行 PG/Oracle 集成；以上交叉 C 布局检查不能替代这些验收。

接口规范见 [STATICLIB_ABI.md](STATICLIB_ABI.md)，后续结构变更后重新运行检查；实现能力完成前不能设置对应 capability 位。

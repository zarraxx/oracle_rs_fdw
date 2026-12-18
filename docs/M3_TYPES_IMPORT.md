# M3：非 GIS 类型与 IMPORT FOREIGN SCHEMA

> 历史阶段记录。当前驱动为官方 beta.7，补丁与验证以 [升级记录](UPSTREAM_BETA7.md) 为准。

日期：2026-11-05。本阶段在原有标量类型、事务和 DML 基础上，补齐 **oracle_fdw 2.9 支持的非 GIS 类型**以及 `IMPORT FOREIGN SCHEMA`。保留原 `oracle_utils` 内部 C ABI，不使用 pgrx。构建产物为 `build/rust/oracle_rs_fdw.so`；默认构建仍为 OCI。

## 类型与操作

| Oracle 类型 | Rust 路径 | 当前边界 |
| --- | --- | --- |
| CHAR/VARCHAR2/NCHAR/NVARCHAR2、NUMBER/FLOAT、BINARY_FLOAT/DOUBLE、RAW、DATE、三种 TIMESTAMP | 保留 M2 读写、绑定、RETURNING 和 PG 类型映射 | PG 数据库编码为 UTF8 |
| INTERVAL YEAR TO MONTH / DAY TO SECOND | 原生驱动值读取；有符号 Oracle 文本传给 PG；写入沿用 C 的合法性检查和文本绑定 | PG interval 精度最高微秒；Oracle 纳秒交由 PG 输入函数舍入 |
| CLOB / NCLOB / BLOB | 定位器读取、分块取值；写入临时 LOB 后绑定定位器；支持 INSERT/UPDATE/DELETE RETURNING | `lob_prefetch` 尚未转成驱动优化参数 |
| BFILE | 只读定位器，读取服务器 DIRECTORY 中的真实文件 | 与原版一致，不允许 FDW INSERT/UPDATE BFILE 列 |
| LONG / LONG RAW | 保留 C 层四字节长度前缀；读取、插入、更新、大值和 NULL | 保留原版禁止 LONG 出现在 RETURNING 中的限制；超过 `max_long` 明确报 22001 |
| XMLTYPE | describe 识别 XMLTYPE；SELECT/RETURNING 沿用 `.getclobval()`，以 CLOB 流读取；输入临时 CLOB 用 XMLTYPE 构造器 | NULL 单独用 CASE 处理；XML 不经过 LONG 缓冲区，`max_long` 不限制 XML 流 |

这里的范围是原版 FDW 提供映射的类型。任意 Oracle 对象、集合、原生 JSON/VECTOR 等不在此次范围；GIS 仍未实现。

`oracle_rust_utils.c` 管理 PG 内存和错误，SDK 只返回状态和固定结构。C 在 Rust 返回后执行 PG ERROR/中断检查。LOB 流失败保留 Oracle code；普通 Oracle 错误不误标为断线，未知 I/O/协议故障则废弃连接。BFILE 文件不存在的 ORA-22288 和后续查询恢复已实测。

## 结果与 LOB 生命周期

句柄树为 `connection -> statement -> result -> lob -> chunk(result)`。一批结果拥有定位器，C 在消费这一批期间保留 result，下一次 fetch、execute 或 close 前先释放。释放结果会级联失效其 LOB 和 chunk；旧结果令牌重复释放不会关闭复用槽位的新对象。

`rsdk_lob_read` 使用 SDK 字节偏移，CLOB/NCLOB 的字节流为 UTF8。当前是**顺序读取**：offset 必须等于此前返回的字节数，chunk 大小为 4 字节至 16 MiB；先释放 chunk 再读下一块。空 chunk 携带 LAST/EOF。C 使用 64 KiB 请求并在 PG 内存中组装最终 Datum，受 PG MaxAllocSize 约束。定位器不会穿越结果/事务边界。

Oracle 字符 LOB 使用 UTF-16 单元计数。驱动补丁在读块末尾遇到高代理项时，将它留给下一块；4 字节小缓冲区也能完整返回 emoji。LONG 长度前缀用 memcpy 读取，避免在非对齐行步长上触发 ARM/RISC-V 等平台的未对齐访问。预取缓冲区按 Size 计算乘积，避免先发生 32 位整数溢出。

SDK ABI version 仍为 1，11 个结构布局未改变。新增元数据类型号 `RSDK_TYPE_XML=18`；FDW 会先将 XML 投影成 CLOB，SDK 不直接解码原始 XML 对象。SDK 版本 `0.3.0-types-import`，能力位 `0x3f`：CONNECT、QUERY、TRANSACTION、DML、RETURNING、LOB。CANCEL 与 TCPS 位仍关闭。

## IMPORT FOREIGN SCHEMA

`oracleGetImportColumn` 用原版 `ALL_TAB_COLUMNS / ALL_CONSTRAINTS / ALL_CONS_COLUMNS / ALL_OBJECTS` 查询模板，按表名、column_id 逐列返回，保留上层 C 的建表生成逻辑：

- 远端 schema 存在性检查；不存在时返回原 ABI 的 -1，由 PG 侧报告 HV00Q。
- 表、视图、物化视图过滤和主键识别；CHAR 长度、数值精度/scale、可空性。
- `LIMIT TO` / `EXCEPT`、case、collation 和外表选项仍由原版逻辑处理。
- 数据字典和 schema 检查均支持带引号的 dblink 后缀；schema 名通过绑定传入。dblink 跨库执行尚未实测。

实测覆盖 LIMIT TO、keep/lower 大小写、表/视图/物化视图过滤、全跳过时的空结果、PK、NOT NULL、类型修饰符、collation、prefetch/max_long 选项、缺失 schema 的错误恢复，以及导入后的真实读取。上游 IMPORT SQL 另外验证包含全部标量类型的表。

## 驱动补丁与构建

驱动仍基于 `rust-oracledb` 的 `e258557c38f52467f3f59d727c22390ed80144ec`，需要 [dev/patches/rust-oracledb-m3.patch](https://github.com/zarraxx/oracle_rs_fdw/blob/e6fa49938c9b2d6b3aecdc2c6abcb6665b557bee/dev/patches/rust-oracledb-m3.patch)。补丁包含：

1. LOB 的 ToDbValue/定位器绑定编码。
2. RETURNING 中延迟 LOB 值在数组内部还原，避免覆盖 OUT 数组并引发 transpose panic。
3. UTF-16 代理对分块修复及单元测试。
4. 驱动 Error 实现标准错误 trait，LOB I/O 包装保留原始错误，SDK 可取回 Oracle code。

`make BACKEND=rust` 会调用 `dev/prepare-driver.sh`：核对 sibling 驱动仓库 revision，补丁已应用时直接继续，干净可应用时应用，冲突时保留本地文件并停止。SDK 仍通过 path dependency 和 Cargo.lock 构建。

```bash
bash dev/build-rust.sh -j2
cargo test --offline --locked --manifest-path sdk/Cargo.toml
cargo clippy --offline --locked --manifest-path sdk/Cargo.toml --all-targets -- -D warnings
python3 dev/check-rsdk-abi.py
source ../tests/oracle_fdw_baseline/env.sh
bash dev/test-rust-basic.sh
bash dev/test-rust-types.sh
bash dev/test-rust-upstream.sh
bash dev/test-rust-m1.sh
```

驱动补丁单测：`cargo test --locked --manifest-path ../rust-oracledb/Cargo.toml --lib fdw_lob_tests`。首次运行驱动自身测试需要解析其可选/开发依赖，不同于 SDK 的离线构建。

`test-rust-types.sh` 在专用 Oracle 容器中创建 `/tmp/rs_m3_fixture/fixture.bin` 和 `RS_M3_DIR` DIRECTORY，授权 SCOTT 读取；这两个测试资源保留供重跑。其 SQL 仅操作 RS_M3_* 对象。`test-rust-upstream.sh` 执行原主 SQL/IMPORT SQL 的临时副本，复用上游 TYPETEST1/TYPETEST2/TTV/MATTEST2 对象，跳过 GIS 对象准备；保留源码不变，并使用独立临时测试角色。两类脚本都创建新的 PG 测试库，成功删除，失败保留。

原版 OCI 对多列大字符串绑定存在 ORA-24816 限制，超大 LONG 的对照测试也暴露异常。共同支持范围内做完整输出 diff；大值另用 Rust 的内容断言验证，不把原版异常作为正确结果。

## 验证结果

环境：Linux x86_64，PG 18.6，Podman Oracle Free 23.26.3，OCI 对照为发行版 oracle_fdw 2.9 + Instant Client 23.26。最终日志位于 `test-results/m3-final/`。

| 检查 | 结果 |
| --- | --- |
| 原有基本类型用例 | OCI/Rust 492 行输出完全一致 |
| 新类型 + IMPORT + BFILE | OCI/Rust 312 行输出完全一致；含多行、NULL、空 LOB、中文/emoji、读写/RETURNING、回滚、导入后读取 |
| Rust 大值 | 220000 字节 CLOB、198000 字节 NCLOB、160000 字节 BLOB、150016 字节 XML、220000 字节 LONG 和 160000 字节 LONG RAW；内容/摘要正确 |
| 原版主 SQL（去掉 GIS 准备）+ IMPORT SQL | OCI/Rust 587 行输出完全一致；8 个预期错误的 SQLSTATE 逐个校验 |
| 直接 C -> Rust LOB ABI | CLOB/NCLOB 的 4 字节 UTF8 分块、偏移、chunk 持有检查、结果释放后失效、重复 release 全部通过 |
| PG 桥接与共存 | 原版同 backend 加载、PL/SQL 调用、20 次错误后的恢复通过 |
| SDK 单测 / clippy | 8 项通过；warnings 为错误时通过 |
| 驱动代理对补丁单测 | 1 项通过 |
| ABI | 11 个结构及全部字段 offset，宿主 C/Rust 链接执行、C++ 头文件、8 种 target 的 C 布局检查通过 |

交叉检查仅证明 C 结构布局。其他架构的 Rust 编译、PG 加载和数据库运行尚未实测；当前完整运行验证仅在 Linux x86_64。GIS、真正可打断网络等待的 oracleCancel、TCPS 及不等待网络的 CLOSE_ABORT 仍属于后续工作。

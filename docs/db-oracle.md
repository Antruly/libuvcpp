# Oracle 后端（OCI，运行时加载）

`uvcpp_db_client` 的第六个后端 `oracle://`。它走 Oracle 的官方 C 接口 **OCI**
（`libclntsh`），行为与写法和另外五个后端一致：一个连接一个 `uvcpp_db_client`、
失败返回 `uvcpp_db_status`、SQL 由调用方写、结果按表取。

本文讲这个后端**特有的**四件事，以及一条许可红线。通用用法见
[`db-guide.md`](db-guide.md)。

## 1. 一条许可红线：本仓不带走任何 Oracle 二进制

**Oracle Instant Client 不允许再分发。** 所以：

* 本仓**不下载、不打包、不附带**任何 Oracle 文件；安装产物里也没有。
* 构建期**不依赖** Instant Client，也不依赖它的 SDK（`oci.h`）。
* 运行时只 `dlopen` **使用者自己装的**那一份 `libclntsh`，或用环境变量
  `UVCPP_DB_ORACLE_LIBRARY` 显式指的那一份。

使用者要自己装 Oracle Instant Client（**Basic** 或 **Basic Light** 即可，不需要
SDK）：

```bash
# 例：解压 Instant Client Basic 到一个前缀，让它能被找到
export LD_LIBRARY_PATH=/opt/oracle/instantclient_23_3:$LD_LIBRARY_PATH
export TNS_ADMIN=/opt/oracle/network/admin     # 可选：sqlnet.ora / tnsnames.ora
```

或者在程序里 / 命令行上显式指路：

```bash
export UVCPP_DB_ORACLE_LIBRARY=/opt/oracle/instantclient_23_3/libclntsh.so
```

发布流水线里有一条**产物门禁**盯着这条红线：`tests/tools/check_no_oracle_client.py`
把每个 zip/deb/rpm **打开看里面**，文件名命中 `libclntsh*`、`libnnz*`、
`oraociei*`、`oraons*`、`libsqora*`、`oci*.dll`、`oraocci*`、`libocijdbc*` 之一就
当场红（不认识的容器格式同样红）。六条构建腿在上传 artifact 之前各跑一次，
`publish` 在 `gh release upload` 之前对合并后的资产再跑一次。

## 2. 构建期零依赖，运行期 `NO_DRIVER`

`UVCPP_DB_ORACLE_ENABLE` **默认 ON**（`UVCPP_ENABLE_DB=ON` 时），原因是它**没有
任何发现步骤**：不 `#include <oci.h>`、不 `find_path`/`find_library`、不链
`libclntsh`。符号表和常量都在 `src/db/uvcpp_db_oracle_api.h` 里自己声明。

所以"没装 Instant Client"的机器照样 `clone && cmake && make`；真去连时
`open()` 返回 **`NO_DRIVER`**，`last_error()` 里列出试过的库名并给出两条出路：

```
加载 Oracle 客户端库（libclntsh）失败，试过这些名字都没打开：libclntsh.so（…）、
libclntsh.so.23.1（…）…… 。本仓**不打包、不附带、不下载** Oracle 任何二进制：
请自行安装 Oracle Instant Client（Basic 或 Basic Light 即可），或设置环境变量
UVCPP_DB_ORACLE_LIBRARY 指向 libclntsh 的完整路径。只用别的后端时不用管这一条。
```

同一进程里别的后端（SQLite/HTTP 服务等）照常 —— 这正是运行时加载相对直接链接
的唯一理由（`DT_NEEDED` 是加载期解析的，缺库连进程都起不来）。

候选库名（依次尝试，环境变量一旦设了就**只试它**）：

| 平台 | 候选 |
|---|---|
| Linux | `libclntsh.so`、`libclntsh.so.23.1`、`.21.1`、`.19.1`、`.18.1`、`.12.1`、`.11.1` |
| macOS | `libclntsh.dylib`、`libclntsh.dylib.23.1` … `.11.1` |
| Windows | `oci.dll`、`oraociei23.dll`、`oraociei21.dll` …（Basic Light 的合并包） |

`ldd libuvcpp.so | grep clntsh` 永远是 0 —— 这是验收判据之一。

## 3. 连接串与字符集

```text
oracle://user:password@host:1521/service_name
```

`host:port/service` 会拼成 OCI 的 easy-connect 描述符 `//host:port/service` 交给
`OCILogon2` 的 `dbname` 参数。这个形态 11g 起就认，不需要 `tnsnames.ora`，也
**不假设 PDB**（不建会话池、不碰 `ALTER SESSION SET CONTAINER`）。

字符集在 `OCIEnvNlsCreate` 里**显式钉成 AL32UTF8（873）**，客户端与服务端两侧
都是。不钉的话客户端按 `NLS_LANG` 走，非 UTF-8 的 `NLS_LANG` 下中文会静默乱码，
而本库内部一律 UTF-8。

登录之后本后端会替这条会话固定几条 NLS（**只影响本会话**）：

```sql
ALTER SESSION SET NLS_DATE_FORMAT='YYYY-MM-DD HH24:MI:SS'
ALTER SESSION SET NLS_TIMESTAMP_FORMAT='YYYY-MM-DD HH24:MI:SS'
ALTER SESSION SET NLS_NUMERIC_CHARACTERS='.,'
```

固定日期格式是因为本模块对 DATE 的契约是 `YYYY-MM-DD HH:MM:SS`；固定小数点是因为
德语等区域设置下 NUMBER 会读成 `1234,56`。这几条失败**不致命**（受限账号可能
不让 `ALTER SESSION`），那时日期按服务端默认格式返回。

## 4. 类型只走字符串通道

绑定与取值都用 `SQLT_CHR`，值统一按 UTF-8 字符串进出，NULL 用指示器 `-1` 表达。

这么做的理由是**版本无关**：`OCIDate` / `OCINumber` 是版本与平台敏感的结构体，
不碰它们就意味着不依赖任何一版 Instant Client 的内部布局。代价与处置：

| 列类型 | 读回来是什么 | 说明 |
|---|---|---|
| `NUMBER` / 整数 | `INT64` | 按文本 `strtoll`；超出 int64 的 NUMBER 当文本 |
| `NUMBER` 带小数、`BINARY_FLOAT`/`BINARY_DOUBLE` | `DOUBLE` | 精度取决于会话的 `NLS_NUMERIC_CHARACTERS`（已固定成 `.`） |
| `VARCHAR2` / `CHAR` / `CLOB`（短） | `TEXT` | 逐字节 UTF-8 |
| `DATE` | `TEXT`（`YYYY-MM-DD HH:MM:SS`） | 会话 NLS 已固定 |
| `TIMESTAMP` | `TEXT` | 同上 |
| `RAW(n)` | `BLOB` | OCI 在字符串通道上给的是 **hex 文本**，本后端解码回字节 |
| `BLOB` / `CLOB`（长） | `query()` 走字符串通道，受 1 MiB 缓冲上限；分块用 `read_blob` / `write_blob` | 字段级 LOB 走 SQL 层 `DBMS_LOB`，不碰 `OCILob*`，保持 11g 兼容 |

**字段级 LOB**（`read_blob()` / `write_blob()`）与 `query()` 分开：

* 行键是 **ROWID 字符串**（Oracle 没有整数 rowid）；行必须已经存在，LOB 列必须
  已经用 `EMPTY_BLOB()` / `EMPTY_CLOB()` 初始化成非 NULL 定位器，`write_blob()`
  不会替你建行。
* 支持 BLOB / CLOB / NCLOB。`write_blob()` 的语义是**覆盖整列**：先 `TRIM` 成
  0，再按块 `WRITEAPPEND`；失败会回滚整次写。
* 实现按服务端的 SQL 上限自动再切块：BLOB 一次 `HEXTORAW` 绑定最大 16383
  字节、CLOB 一次绑定最大 32767 字节、`DBMS_LOB.SUBSTR` 一次最多返回 4000
  字节；调用方的 `chunk_size` 只是上界，不需要手工对齐这些数字。
* 用例覆盖 8 MiB BLOB 与 1 MiB 中文 CLOB 的逐字节往返；`read_blob()` 的
  回调提前停止是成功，写入 reader 提前结束是失败，不补零。

**金额请存 `VARCHAR2` 或 `NUMBER` 然后自己当文本处理**：本模块没有定点类型，
`NUMBER(18,2)` 读回来是 `DOUBLE`，与 MySQL/PG 后端一条口径（见
[`db-guide.md`](db-guide.md) 的「类型与精度」）。

`last_insert_id()` 在 Oracle 上如实报 **`UNSUPPORTED`**：它没有 MySQL 那种自增值
（12c 的 `IDENTITY` 列在本后端的语法下限之外）。要拿新 id 就在 INSERT 里显式取序列
（`seq.NEXTVAL`）。

## 5. `?` 占位符改写成 `:1..:n`

本模块的统一约定是调用方写 `?`。OCI 的原生占位符是 `:n`，所以 `query()` /
`execute()` 在发给服务端之前做一次保守扫描：

* `?` 按出现顺序改写成 `:1`、`:2`……；
* **单引号字符串内部不动**（`'a?b'` 里的问号是数据）；`''` 是字符串里的转义
  单引号，不结束字符串；
* 双引号标识符内部的问号也不动；
* **已经是 `:n` 的保持原样**，并且参与编号（`VALUES (:1, :3, :2)` 按名字对号入座）。

参数个数对不上在**本地**就报 `BIND_FAILED`，不发给服务端。

## 6. 兼容承诺：API 下限 11.1，服务端语法下限 11.2

只用 10.2 / 11.1 就有的 OCI 调用：

```text
OCIEnvNlsCreate  OCIHandleAlloc  OCIHandleFree  OCILogon2  OCILogoff
OCIStmtPrepare   OCIStmtExecute  OCIStmtFetch2  OCIDefineByPos  OCIBindByPos
OCIParamGet      OCIAttrGet      OCIAttrSet     OCITransCommit  OCITransRollback
OCIErrorGet      OCIPing（11.1 起）
```

**不用** `OCIStmtPrepare2`/`OCIStmtRelease`（11.2 的会话池配套）、
`OCISessionGet`/`OCISessionRelease`、`OCIStmtGetNextResult`、`OCILob*`。

随库发出的 SQL **没有 12c 之后的东西**：分页用 `ROWNUM`（不是 `OFFSET/FETCH`）、
没有 `IDENTITY` 列、不碰 `CDB_*` 视图、没有 `FETCH FIRST n ROWS`、没有 `LATERAL`。
元数据查询走 `user_tables` / `all_tab_columns` / `all_constraints`，都是 11g 起
就有的数据字典视图。

> **11g 真机没有跑过。** 本机只有 19c，所以上面这份是**兼容承诺**（按 11.1 的
> API 清单与 11.2 的语法下限写成的），不是实测读数。把这套用例
> （`tests/functional/db_oracle_func.cpp`）拿到 11g 服务端上跑，是这条承诺的
> 第一份证据。

## 7. 已知限制（如实列出）

* **NUMBER 走字符串**：精度与格式化取决于会话 NLS（已固定），但没有 `SQLT_VNU`
  那种二进制精度。要精确的定点场景请把列建成文本，或在 SQL 里显式 `TO_CHAR`。
* **LOB 查询与字段级分开**：`query()` 仍走 OCI 字符串通道，单列缓冲上限
  1 MiB；大 BLOB / CLOB 用 `read_blob()` / `write_blob()`（`DBMS_LOB`，11g
  兼容）。字段级写入要求已有非 NULL 的 LOB 定位器，不替调用方建行；BLOB
  一次绑定 16383 字节、CLOB 一次 32767 字节等上限由实现内部再切块。
  `RAW(2000)` 以内的二进制列仍走 hex 通道，可以往返。
* **没有语句超时**：`set_timeout_ms()` 在 Oracle 上只记录、不下发 —— OCI 的
  `OCI_ATTR_CALL_TIMEOUT` 是 12c 才有的，服务端的 `RESOURCE_MANAGER` 不是本库
  能设的东西。
* **没有取消**：`uvcpp_db_driver` 没有 `cancel`，本后端也没有接 `OCIBreak`；
  真要接时它必须在**另一条线程**上调，而"连接同一时刻一个线程用"的锁规矩得先
  有个出口 —— 那是接口层面的决定。
* **11g 未真机验证**：见上一节。
* **NLS 设置失败不致命**：受限账号不让 `ALTER SESSION` 时日期按服务端默认格式
  返回，`ORA-01861` 一类错误要从那里找原因。

## 8. 本地怎么跑

```bash
cmake -S . -B build-oracle -DUVCPP_BUILD_TESTS=ON -DUVCPP_ENABLE_DB=ON
cmake --build build-oracle -j"$(nproc)"

export LD_LIBRARY_PATH=/opt/oracle/instantclient_23_3:$LD_LIBRARY_PATH
export TNS_ADMIN=/opt/oracle/network/admin
# 经 docker 端口映射访问 19c 时 sqlnet.ora 里要有 DISABLE_OOB=ON，
# 否则 TCP urgent 会被代理丢掉、卡在登录阶段报 ORA-12637。
export UVCPP_DB_TEST_ORACLE_URL='oracle://system:OraclePwd123@127.0.0.1:1521/ORCLPDB'
./build-oracle/tests/functional/test_db_oracle_func

# 「客户端库不在」那条：把环境变量指到一个不存在的路径
UVCPP_DB_ORACLE_LIBRARY=/nonexistent/libclntsh.so \
  ./build-oracle/tests/functional/test_db_oracle_nodrv_func
```

没给 `UVCPP_DB_TEST_ORACLE_URL`、或运行时找不到客户端库时，`test_db_oracle_func`
退 **3**（ctest 报 `***Skipped`，与 `Passed` 是两个词）；设了
`UVCPP_DB_TEST_REQUIRE=1` 时缺 URL 是**红**。

**用例会 `DROP TABLE` / `CREATE TABLE`，URL 必须指向一个一次性的库。**

`test_db_oracle_nodrv_func` 是独立目标而不是并进上一条：Oracle 的符号加载走
magic static，同一个进程里成功加载过一次之后，再设环境变量也不生效。

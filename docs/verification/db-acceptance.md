# 跨后端数据库验收矩阵（`db_acceptance`）

`tests/tools/db_acceptance.cpp` 是一个**统一入口**：给它若干连接串，它把同一套
检查项对着每个后端各跑一遍，逐项打 `PASS` / `FAIL` / `SKIP`，最后打一张
「行 = 检查项，列 = 后端」的矩阵，并用退出码收口。

它不是一个 ctest 用例 —— 要真的 MySQL / PostgreSQL 服务端，URL 由调用方给。
`-DUVCPP_BUILD_TESTS=ON` 时构建出 `build-<tree>/tests/tools/db_acceptance`，
**不**登记进 ctest：没跑就是没跑，不会在 `ctest` 里长成一条绿色。

本版覆盖 **SQLite / MySQL / PostgreSQL** 三个后端、**五个**检查项。别的后端
（ODBC / Oracle / MongoDB / Redis）留给下一单：给它们的连接串会被当成用法错误。

---

## 1. 怎么跑

```bash
LD_LIBRARY_PATH=build-full:build-full/lib:$HOME/.local/opt/pg-client/lib:$HOME/.local/opt/sqlite-client/lib \
  MARIADB_PLUGIN_DIR=$HOME/dev/uvcat/third_party/mysql-client/lib/libmariadb3/plugin \
  ./build-full/tests/tools/db_acceptance \
    --url sqlite:///tmp/accept.db \
    --url "mysql://dev:devpass@127.0.0.1:3306/uvcat_test" \
    --url "postgres://dev:jS99ax82k69OjzHK0N3xbN547GXhJYt@127.0.0.1:5432/uvcat_pg"
```

```text
== SQLite（sqlite:///tmp/accept.db）==
  connect  PASS
  crud     PASS
  tx       PASS
  batch    PASS
  stream   PASS
...
check    sqlite  mysql  postgres
----------------------------------
connect  PASS    PASS   PASS
crud     PASS    PASS   PASS
tx       PASS    PASS   PASS
batch    PASS    PASS   PASS
stream   PASS    PASS   PASS

sqlite     SQLite：5 PASS / 0 FAIL / 0 SKIP
mysql      MySQL：5 PASS / 0 FAIL / 0 SKIP
postgres   PostgreSQL：5 PASS / 0 FAIL / 0 SKIP

合计：15 PASS / 0 FAIL / 0 SKIP
```

（上面的 `LD_LIBRARY_PATH` 是**本机**的；换成你自己那几个客户端库前缀即可。
其中 `mongo-client/lib` 可省略：只有直接链接形态的 MongoDB 后端才需要它，见 §6。）

### 参数

| 参数 | 含义 |
|---|---|
| `--url <url>` | 一个连接串，可给多次。也接受 `--url=<url>`。 |
| `--json` | 机器可读输出（见 §4）；此时不打印进度与矩阵。 |
| `--only a,b,c` | 只跑这些检查项；顺序按清单走，不认识的项退 2。 |
| `--list` | 列出检查项名字后退出。 |
| `-h` / `--help` | 用法。 |

连接串也可以从 **`UVCPP_TEST_URLS`** 读（空白分隔）：

```bash
UVCPP_TEST_URLS="sqlite:///tmp/a.db mysql://dev:devpass@127.0.0.1:3306/uvcat_test" \
  ./build-full/tests/tools/db_acceptance
```

命令行给的 `--url` 优先于环境变量。

### 退出码

| 码 | 含义 |
|---|---|
| `0` | 没有 `FAIL`。**`SKIP` 不算失败。** |
| `1` | 至少一个 `FAIL`。 |
| `2` | 用法错误（缺 URL、不认识的参数 / 检查项 / scheme）。 |

`--json` 的 `"ok"` 与退出码同一条判据（`failed == 0`）。

---

## 2. 覆盖什么、怎么判

| 项 | 内容 |
|---|---|
| `connect` | `open` + `ping`，`driver_name()` 是本后端，再真跑一条 `SELECT 1`（`ping()` 在 SQLite 上只是句柄检查，不算数），最后 `close()` 之后 `is_open()` 为假。 |
| `crud` | 建表 → 参数化 INSERT（含中文 + `NULL`）→ 按 id 查回 → 再插一行**空串**证明「空串不是 NULL」→ UPDATE（值 + `affected`）→ DELETE（值 + `affected`）。中文那条判**逐字节**往返：后端字符集设置错了会变成问号。 |
| `tx` | `begin`/`rollback`（回滚后一行不留）、`begin`/`commit`（提交后那一行在）；**已开事务时再 `begin()` 必须是 `MISUSE`**，且外层事务不受影响（后续 `rollback()` 撤掉外层那一行）。 |
| `batch` | `execute_batch` 100 行、`affected == 100`、表里也是 100 行；坏行（第 50 行复用第 10 行的唯一键）→ 整批失败、`affected == 0`、表里一行不留、`last_error()` 以 `[row 50]` 起头。 |
| `stream` | `execute_batch` 灌 10 万行 → `query_stream` 从头读到尾（行数 + 求和 + 列名）→ 提前在第 10 行 `return false`（回调正好 10 次、返回 `OK`）→ 同一条连接上再 `SELECT COUNT(*)` 证明仍可用。 |

### `tx` 的嵌套判据

「已开事务时再 `begin()` 报 `MISUSE`」是**客户端门面**的保证
（`uvcpp_db_client::begin()`，用 `uvcpp_db_driver::in_transaction()` 判），不是
后端行为。交给后端判的话三家后果不同：SQLite 报错、PostgreSQL 只给一句 WARNING、
MySQL 的 `START TRANSACTION` 会**静默提交外层** —— 内层 `rollback()` 撤掉的只是
内层，调用方却以为自己还在一笔完整交易里。所以这条拦在客户端这一层，且**一条
语句都不发给服务端**。

覆盖的是**由 `begin()` 起的、还没收尾的**事务；调用方自己 `execute("BEGIN")`
起的事务不在这条判据里（驱动不知道它）。`execute_batch(atomic=true)` /
`bulk_load(atomic=true)` 也有一条同形的守卫，同样是 `MISUSE`。

---

## 3. `SKIP` 的语义

`SKIP` 的意思是**这一项在这个后端上没有可测的面，或者这个后端根本没编进这份
构建**。`detail` 里必须写原因 —— 一条不写原因的 `SKIP` 在日志里和 `PASS` 长得
一样，那是本仓库最忌讳的那种绿。

本版只有两种情形会 `SKIP`：

1. **驱动没编进来**：`open()` 回 `NO_DRIVER`，整列 5 项全 `SKIP`，`detail` 照抄
   `last_error()`（里面会列出试过哪些库名以及这份构建编进来的后端）。例如只开
   SQLite 的构建上给一个 MySQL URL：

   ```text
   connect  SKIP  这份构建没有编 MySQL 后端（open() 回 NO_DRIVER）：没有可用的 mysql 驱动（这个库编进来的后端：sqlite）
   ```

2. **后端明确报 `UNSUPPORTED`**：`execute_batch` / `query_stream` 返回
   `UNSUPPORTED` 时该项 `SKIP` 并带上后端原话。本版覆盖的三个后端都不会走到
   这里（三家都实现了），这一档是留给以后加后端时的如实出口。

**驱动在、服务端连不上是 `FAIL`，不是 `SKIP`。** 调用方给了 URL 就是要它可用：
认证失败、库不存在、端口不通都算这一列红。同理，`connect` 失败时其余项记
`FAIL`（`detail` 写「open 失败，这一项没跑」）—— 不假装跳过。

全部 `SKIP` 时退出码仍是 `0`（约定如此），但非 `--json` 输出末尾会多打一行
`注意：本次一项都没有真跑（全部 SKIP），这不等于通过。`

---

## 4. `--json`

```bash
./build-full/tests/tools/db_acceptance --url ... --json 2>/dev/null \
  | python3 -I -c 'import json,sys; d=json.load(sys.stdin); print(d["ok"], d["failed"])'
```

形状（字段顺序固定，`detail` 里的换行/引号已转义）：

```json
{
  "tool": "db_acceptance",
  "checks": ["connect", "crud", "tx", "batch", "stream"],
  "backends": [
    {
      "scheme": "mysql",
      "display": "MySQL",
      "label": "mysql",
      "url": "mysql://dev:***@127.0.0.1:3306/uvcat_test",
      "opened": true,
      "open_error": "",
      "skipped_reason": "",
      "results": [
        {"check": "connect", "verdict": "PASS", "assertions": 6,
         "elapsed_ms": 3, "detail": ""}
      ]
    }
  ],
  "passed": 15,
  "failed": 0,
  "skipped": 0,
  "ok": true
}
```

`url` 里的口令已脱敏成 `***`；非 `--json` 的逐项输出也用它。

---

## 5. 隔离与清理

* 表名是 `uvcpp_acc_<scheme>_<pid>_<kind>`：两个进程同时跑（`ctest -j`、两个
  构建树）不会落在同一张表上。
* 每项结束都 `DROP TABLE`；SQLite 的库文件由调用方给的路径决定（示例里是
  `/tmp/accept.db`，重跑前删掉即可，建表本来也会 `DROP IF EXISTS`）。
* 每个检查项自己 `open` / `close` 一条连接 —— 它们互不依赖，`--only` 挑任意
  子集都能单独跑。

---

## 6. 本机已知的一次性前提

验收命令按原样贴出来时，`LD_LIBRARY_PATH` 里**没有** `~/.local/opt/mongo-client/lib`。
本机 MongoDB 客户端库是直接链接形态（`UVCPP_DB_RUNTIME_LOAD=OFF`），
`libmongoc2.so.2` 自己还依赖 `libmongocrypt.so.0` / `libutf8proc.so.3`，两者都装在
那个目录下；现代默认的 `RUNPATH` **不参与传递依赖搜索**，于是进程会在 `main()`
之前以 `libmongocrypt.so.0: cannot open shared object file` 退出 —— 与这个工具测
什么无关。

`tests/tools/CMakeLists.txt` 因此只给这个目标换回老式 `DT_RPATH`
（`-Wl,--disable-new-dtags`）。DT_RPATH 参与传递依赖搜索，而 CMake 已经把
`UVCPP_DB_LINK_LIBS` 所在的目录写进了 RPATH，同一目录下的 mongocrypt/utf8proc
就会跟着被找到。这不是给工具开后门：任何 `UVCPP_DB_RUNTIME_LOAD=OFF` 的消费者都
会遇到同一件事。

如果你的构建是 `UVCPP_DB_RUNTIME_LOAD=ON`（MongoDB 走 `dlopen`），就没有这一层，
`LD_LIBRARY_PATH` 里什么都不用补。

---

## 7. 与其它测试层的关系

`db_acceptance` 是对着**真服务端**的一遍快速体检，回答「这条链现在通不通」。
它**不替代** `tests/functional/db_*_func`：那批用例覆盖富类型、保存点、OUT 参数、
分块 BLOB、连接池并发、异步等更细的面，且各自按 `UVCPP_DB_TEST_*_URL` 决定跑还是
判「未判定」（退出码 3 → ctest 的 `***Skipped`）。两者都跑一遍才是完整的。

覆盖面的权威清单在 [`db-guide.md`](../db-guide.md) 与
[`testing-guide.md`](../testing-guide.md)。

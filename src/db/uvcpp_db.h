/**
 * @file src/db/uvcpp_db.h
 * @brief 数据库模块的总入口：一个连接 = 一个 `uvcpp_db_client`。
 * @author zhuweiye
 * @version 1.0.0
 *
 * ```cpp
 * #include <db/uvcpp_db.h>            // 需要 -DUVCPP_ENABLE_DB=ON 的构建
 *
 * uvcpp::uvcpp_db_client db;
 * if (!uvcpp::uvcpp_db_ok(db.open("sqlite:///tmp/app.db"))) {
 *   std::fprintf(stderr, "%s\n", db.last_error().c_str());
 * }
 *
 * uvcpp::uvcpp_db_table t;
 * db.query("SELECT id, name FROM users WHERE age > ?", {18}, &t);
 * for (const uvcpp::uvcpp_db_row& row : t.rows()) {
 *   std::printf("%s\n", row["name"].to_text().c_str());
 * }
 * ```
 *
 * ## 同步，且**故意**是同步的
 *
 * 数据库客户端库（libmysqlclient / libpq / sqlite3）全是阻塞 API，没有异步
 * 版本。把它们塞进事件循环只有两条路：丢线程池（`uv_queue_work`），或者自己
 * 实现协议。这里是第一条路的**底座** —— 本类就是一层薄薄的同步访问层，
 * 异步封装建在它上面（`uvcpp_db_async` 的回调 / future，见
 * `<db/uvcpp_db_async.h>`），而不是把它包在互斥锁里再从
 * 别的线程碰事件循环。理由：库内其它模块的线程规矩是「谁创建的谁用」，
 * 而一个跨线程共享的连接对象会把这条规矩捅破。
 *
 * ## 一个 client 一个连接
 *
 * `uvcpp_db_client` 内部有一把递归锁：**同一个 client 可以被多个线程调用，
 * 但同一时刻只有一个在真的用连接**。要并发就开多个 client —— 或者直接用
 * `uvcpp_db_pool`（`<db/uvcpp_db_pool.h>`）把「开多个、复用、借还」一起管掉。
 * 不要指望这一把锁给你并行度。
 *
 * ## 不自动重连
 *
 * 旧实现（`DatabaseManager`）每次取连接前 `mysql_ping`，断了就**静默重连**。
 * 那是错的：事务进行到一半连接掉线时，静默重连会**丢掉整个事务**，而调用方
 * 看到的是「这条 UPDATE 成功了」。这里把重连显式化：`is_open()` 说的是
 * 「手上有没有连接」，连接是不是还活着用 `ping()` 问，断了用 `reconnect()`
 * 接 —— 什么时候接由调用方决定，因为它才知道自己在不在事务里。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_H
#define SRC_DB_UVCPP_DB_H

#include <uvcpp/uvcpp_config.h>
#include <uvcpp/uvcpp_export.h>

#if UVCPP_DB_ENABLE

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <db/uvcpp_db_call.h>
#include <db/uvcpp_db_params.h>
#include <db/uvcpp_db_raw.h>
#include <db/uvcpp_db_stream.h>
#include <db/uvcpp_db_status.h>
#include <db/uvcpp_db_table.h>
#include <db/uvcpp_db_value.h>

namespace uvcpp {

class uvcpp_loop;

/// `execute_batch()` 的旋钮。
///
/// C++11 没有指定初始化器，带默认成员的聚合也不能 `{}` 初始化，所以改旋钮的写法
/// 是「先声明一个对象、再逐字段赋值」（与 `uvcpp_db_tx_options` 同一条）。
struct UVCPP_API uvcpp_db_batch_options {
  /// `true`（默认）= 整批包在**一个事务**里。
  ///
  /// 中途任意一行失败 → 整批 `ROLLBACK`，表里**一行都不留**（`affected` 归零）。
  /// `false` = 不包事务，交给后端自己的自动提交：失败行**之前**已经写进去的那些
  /// 留在表里，`affected` 报的就是它们。
  ///
  /// 两种模式都**停在第一个失败行**，不跳过坏行继续（理由见 `execute_batch()`
  /// 的注释）。调用方自己已经 `begin()` 了时请传 `false`：本方法不会嵌套事务
  /// —— MySQL 的 `START TRANSACTION` 会**静默提交**外层事务，那是数据丢失级别的
  /// 歧义，所以那种情况下本方法直接报 `MISUSE`。
  bool atomic = true;
};

class UVCPP_API uvcpp_db_client {
 public:
  /// 日志回调：每次 query/execute 之后调一次，内容是 SQL、参数个数、行数/影响
  /// 行数、耗时。开着它跑基准会失真，但它比事后猜「为什么慢」便宜。
  ///
  /// **线程与锁（写这一条是因为踩过）**：它在**发起这次查询的那条线程**上被调
  /// （不是循环线程 —— 异步门面下那就是池线程），而且调用时 client 的互斥量
  /// **还在手上**：日志是 `query()` 体内记的，锁罩着整个函数体。
  ///
  /// 于是钩子里有两件事不能做：
  ///
  ///   1. **别阻塞。** 钩子在等 = 这个 client 的锁在等 —— 同一个 client 上别的
  ///      线程的查询会**全部**跟着停住。异步门面下这足以凑出死锁（本仓
  ///      `db_sqlite_async_func.cpp` 第 3 条用例上一版就是这么挂死的）。
  ///   2. **别在钩子里改用别的线程再用这个 client 并等它回来** —— 同上，锁在
  ///      你手上。同一条线程上递归再用是允许的（那是递归锁）。
  using log_callback = std::function<void(const std::string&)>;

  uvcpp_db_client();
  ~uvcpp_db_client();

  uvcpp_db_client(const uvcpp_db_client&) = delete;
  uvcpp_db_client& operator=(const uvcpp_db_client&) = delete;

  // ---- 连接 ----

  /// 打开连接。连接串形状见 `docs/db-guide.md`：
  /// `sqlite:///path.db`、`mysql://user:pass@host:3306/db`、
  /// `postgres://user:pass@host:5432/db`。
  /// 已经打开时先关掉旧的再开新的（失败时**不会**退回旧连接）。
  uvcpp_db_status open(const std::string& url);
  void close();
  /// 手上有没有连接（**不代表**它还能用，那个要 `ping()`）。
  bool is_open() const;
  /// 用最后一次 `open()` 的连接串重连。事务里调它 = 放弃那个事务。
  uvcpp_db_status reconnect();
  /// 连接是否还活着（一次极轻的服务端往返；SQLite 是文件句柄检查）。
  uvcpp_db_status ping();

  const std::string& url() const;
  /// "sqlite" / "mysql" / "postgres"；没打开时是空串。
  const char* driver_name() const;
  /// 最近一次失败的人读原因。成功不清理它 —— 失败现场比成功更值得留着。
  const std::string& last_error() const;

  // ---- 读写 ----

  /// 查询。`out` 不能为空。
  uvcpp_db_status query(const std::string& sql, uvcpp_db_table* out);
  uvcpp_db_status query(const std::string& sql, const uvcpp_db_params& params,
                        uvcpp_db_table* out);

  /// 逐行流式查询（`<db/uvcpp_db_stream.h>`）。结果集不整份进内存，回调每行
  /// 调一次；`columns` 在整次调用期间固定，`row` 只在下一次回调前有效。
  ///
  /// 回调返回 `false` 立即停止，剩余行不再读取；这时返回 `OK`，连接仍然
  /// 可用。空 SQL / 空回调是 `MISUSE`，连接没开是 `NOT_CONNECTED`。
  ///
  /// SQLite / MySQL / PostgreSQL / ODBC 都实现了；单行里的大字段仍是完整值
  /// —— 按块读 LOB 是另一条 API。
  uvcpp_db_status query_stream(const std::string& sql,
                               const uvcpp_db_params& params,
                               const uvcpp_db_row_stream_callback& on_row);

  /// 读一个已存在的 BLOB，按块交给 `on_chunk`（`<db/uvcpp_db_stream.h>`）。
  /// `rowid` 是 SQLite 的 rowid（不是业务主键，除非它是 INTEGER PRIMARY KEY
  /// 的别名）。回调返回 false 立即停止，返回 OK；连接仍可用。
  ///
  /// 行键还有一套**字符串**重载（下面那两条）：Oracle 的行键是 ROWID
  /// 字符串（`AAATAPAABAAAIy5AAA`），没有整数 rowid。字符串键在 SQLite 上按
  /// 十进制解析后走同一条路 —— 两套重载不是两套语义，是这个 API 在后端之间
  /// 的唯一差别（行键长什么样）。
  uvcpp_db_status read_blob(const std::string& table,
                            const std::string& column, int64_t rowid,
                            const uvcpp_db_blob_chunk_writer& on_chunk,
                            const uvcpp_db_blob_options& options =
                                uvcpp_db_blob_options());
  uvcpp_db_status read_blob(const std::string& schema,
                            const std::string& table,
                            const std::string& column, int64_t rowid,
                            const uvcpp_db_blob_chunk_writer& on_chunk,
                            const uvcpp_db_blob_options& options =
                                uvcpp_db_blob_options());

  /// 字符串行键的读。Oracle 用 **ROWID 字符串**；SQLite 仍按十进制整数解析。
  /// 空串 / 非十进制（在只认整数 rowid 的后端上）是 `BAD_ARG`。
  uvcpp_db_status read_blob(const std::string& table,
                            const std::string& column,
                            const std::string& row_key,
                            const uvcpp_db_blob_chunk_writer& on_chunk,
                            const uvcpp_db_blob_options& options =
                                uvcpp_db_blob_options());
  uvcpp_db_status read_blob(const std::string& schema,
                            const std::string& table,
                            const std::string& column,
                            const std::string& row_key,
                            const uvcpp_db_blob_chunk_writer& on_chunk,
                            const uvcpp_db_blob_options& options =
                                uvcpp_db_blob_options());

  /// 往一个**已存在**的 LOB 里按块写 `total_bytes` 字节。SQLite 的行必须先用
  /// `zeroblob(total_bytes)` 建好；Oracle 的行必须有**非 NULL** 的 LOB 定位器
  /// （`EMPTY_BLOB()` / `EMPTY_CLOB()`），写入前整列先截成 0（覆盖写）。reader
  /// 返回 0 而还没写满时失败，不补零。
  uvcpp_db_status write_blob(const std::string& table,
                             const std::string& column, int64_t rowid,
                             uint64_t total_bytes,
                             const uvcpp_db_blob_chunk_reader& reader,
                             const uvcpp_db_blob_options& options =
                                 uvcpp_db_blob_options());
  uvcpp_db_status write_blob(const std::string& schema,
                             const std::string& table,
                             const std::string& column, int64_t rowid,
                             uint64_t total_bytes,
                             const uvcpp_db_blob_chunk_reader& reader,
                             const uvcpp_db_blob_options& options =
                                 uvcpp_db_blob_options());

  /// 字符串行键的写。语义与上一对相同，行键换成一个后端自己的字符串
  /// （Oracle：ROWID）。
  uvcpp_db_status write_blob(const std::string& table,
                             const std::string& column,
                             const std::string& row_key, uint64_t total_bytes,
                             const uvcpp_db_blob_chunk_reader& reader,
                             const uvcpp_db_blob_options& options =
                                 uvcpp_db_blob_options());
  uvcpp_db_status write_blob(const std::string& schema,
                             const std::string& table,
                             const std::string& column,
                             const std::string& row_key, uint64_t total_bytes,
                             const uvcpp_db_blob_chunk_reader& reader,
                             const uvcpp_db_blob_options& options =
                                 uvcpp_db_blob_options());

  /// 流式 INSERT：`sql` 里有一个占位符位置由 `reader` 分块供给，`params`
  /// 是其余参数（不含流式那一格）；`stream_param_index` 是流式参数在 SQL
  /// 占位符里的 0 基位置。reader 返回 0 表示结束；驱动只保留一个块。
  ///
  /// MySQL 用 `mysql_stmt_send_long_data`，ODBC（psqlODBC）用
  /// `SQLParamData` / `SQLPutData`，PostgreSQL 用 `COPY ... FROM STDIN`
  /// （只接受无参数、以 `COPY ` 开头的 SQL）；SQLite 返回 `UNSUPPORTED`，
  /// 不把 BLOB 整块攒进内存再假装流式。
  uvcpp_db_status insert_stream(
      const std::string& sql, const uvcpp_db_params& params,
      size_t stream_param_index, const uvcpp_db_blob_chunk_reader& reader,
      int64_t* affected = nullptr,
      const uvcpp_db_blob_options& options = uvcpp_db_blob_options(),
      std::string* err = nullptr);

  /// 原始结果查询：固定 schema 的高频路径用。语义与 `query` 完全一致
  /// （同样的连接、同样的参数绑定、同样的返回码），只是结果不给逐格的
  /// `uvcpp_db_value` —— 见 `<db/uvcpp_db_raw.h>`。
  ///
  /// `out` 不能为空；失败时 `out` 仍然是**有效但零行**的结果。
  /// 传空 `params` 的便捷重载与 `query(sql, out)` 同形。
  uvcpp_db_status query_raw(const std::string& sql, uvcpp_db_raw_result* out,
                            std::string* err);
  uvcpp_db_status query_raw(const std::string& sql,
                            const uvcpp_db_params& params,
                            uvcpp_db_raw_result* out, std::string* err);

  /// 增删改。`affected` 可为空。SQL 里**不要**带尾分号（各家处理不一），
  /// 本模块不替你去掉。
  uvcpp_db_status execute(const std::string& sql, int64_t* affected = nullptr);
  uvcpp_db_status execute(const std::string& sql, const uvcpp_db_params& params,
                          int64_t* affected = nullptr);

  /// `execute` + `last_insert_id`，给「插入后要新主键」这条最常见的路。
  /// `new_id` 可为空。后端报不出自增时 `new_id` 写 NULL 值，但返回码仍是 OK
  /// —— 「插进去了」和「拿不到 id」是两件事。
  uvcpp_db_status insert(const std::string& sql, const uvcpp_db_params& params,
                         uvcpp_db_value* new_id);

  /// **批量**：同一条 SQL、同一组参数形状，一次准备、逐行绑值执行。
  ///
  /// ```cpp
  /// std::vector<uvcpp::uvcpp_db_params> rows;
  /// for (int i = 0; i < 1000; ++i) rows.push_back({i, std::string("n") + ...});
  /// int64_t affected = 0;
  /// db.execute_batch("INSERT INTO t (a, b) VALUES (?, ?)", rows, &affected);
  /// ```
  ///
  /// 与 `for (row : rows) execute(sql, row)` 的差别**只在代价**：那条路每行都要
  /// 重新 prepare（服务端要重新解析），这里准备一次、后面只换绑定值。结果、返回码、
  /// 错误文案与循环那条路逐条一致 —— 它不是另一套语义，只是同一条路的快写法。
  ///
  /// ## 事务：默认一整批
  ///
  /// `options.atomic`（默认 `true`）把整批包进一个事务。任意一行失败 → 全部回滚，
  /// 表里一行都不留；`false` 时已经写进去的行留着。两种模式都**停在第一个失败行**
  /// —— 不跳过坏行继续：一条坏行通常意味着调用方的数据或 SQL 有系统性问题，跳过
  /// 它只会让"部分成功"更难发现，而且失败点之后的行序不再可预期。
  ///
  /// ## 第几行失败
  ///
  /// 失败时 `last_error()` 以 `[row N]` 起头（**N 从 0 数**，与 `rows` 的下标
  /// 一致），后面接后端自己的原话。`uvcpp_db_status` 本身不带行号 —— 它是一个
  /// 枚举，加一个字段会破坏所有已有的 `switch`；而这个模块的失败原因一向住在
  /// `last_error()` 里（见 `uvcpp_db_status.h` 文件头）。
  ///
  /// 前置校验阶段的失败（空 SQL、没连上、参数个数与占位符对不上）没有"第几行"
  /// 可言 —— 它们在第 0 行执行之前就发生了，错误串不带 `[row N]` 前缀。
  ///
  /// ## `affected`
  ///
  /// 成功时是**整批**影响行数之和（后端报不出时是 -1，见 `execute()`）。
  /// 失败时：`atomic=true` → 0（回滚了）；`atomic=false` → 失败行**之前**那些行的
  /// 总和。两种情况下 `*affected` 都不会是指向半途的"部分成功"以外的数。
  ///
  /// ## 后端
  ///
  /// MySQL / PostgreSQL / SQLite / ODBC / Oracle 都有这条快路（各自的实现说明见
  /// 驱动里的 `execute_batch()`）。没有该能力的后端返回 `UNSUPPORTED` 并写明原因
  /// —— 目前 `uvcpp_db_client` 的五种 scheme 全支持，这条留给以后的后端。
  uvcpp_db_status execute_batch(
      const std::string& sql, const std::vector<uvcpp_db_params>& rows,
      int64_t* affected = nullptr,
      const uvcpp_db_batch_options& options = uvcpp_db_batch_options());

  /// `execute_batch()` 的**异步**版：投到 `loop` 上，回调在那条循环的线程上被调
  /// 一次。投递契约与 `query_async()` 完全相同（返回 false = 没投出去、回调不来；
  /// 同一条连接上不能有两条在飞）。
  ///
  /// `affected` 与 `execute_batch()` 同一个口径，失败时照样按 `atomic` 归零或
  /// 保留；失败时 `client->last_error()` 是那一刻的快照（带 `[row N]`）。
  ///
  /// 走的是线程池（`uv_queue_work`），不是后端协议的异步：批量的意义在服务端的
  /// 一次准备，不在客户端等 I/O —— 真异步那条路（只有 PostgreSQL 有）一次只送
  /// 一条语句，拼不出来。
  bool execute_batch_async(
      uvcpp_loop* loop, const std::string& sql,
      const std::vector<uvcpp_db_params>& rows,
      std::function<void(uvcpp_db_status, int64_t)> done,
      const uvcpp_db_batch_options& options = uvcpp_db_batch_options());

  /// **批量导入**：把很多行灌进一张**已存在**的表，按「表名 + 列名 + 行值」说，
  /// 而不是像 `execute_batch()` 那样给一条 SQL。`options.atomic` 与
  /// `execute_batch()` 同一个口径（默认整批一个事务）。
  ///
  /// ```cpp
  /// std::vector<uvcpp::uvcpp_db_params> rows;
  /// for (int i = 0; i < 1000000; ++i) rows.push_back({i, std::string("n")});
  /// int64_t affected = 0;
  /// db.bulk_load("users", {"id", "name"}, rows, uvcpp_db_batch_options(),
  ///              &affected);
  /// ```
  ///
  /// ## 为什么不是 `execute_batch()`
  ///
  /// 两者的**语义**几乎一样（同一条路的两种形状），差别在**服务端收数据的方式**。
  /// PostgreSQL 的 `COPY ... FROM STDIN` 与 MySQL 的 `LOAD DATA LOCAL INFILE` 都是
  /// 服务端原生的大批量入口：走协议把一整段文本流灌进去，不逐条执行语句。同样
  /// 100 万行，这两个入口通常比批量 INSERT 快一个数量级（本机读数见
  /// `docs/db-guide.md` §3.3.2）。`execute_batch()` 保留给"必须是一条 SQL"的场合
  /// （带 `ON CONFLICT`、表达式、多表插入……）—— `bulk_load()` **只**是
  /// 「插入一批值」这一个形状的快路。
  ///
  /// ## 各后端
  ///
  /// | 后端 | 实际做法 | 失败粒度 |
  /// |---|---|---|
  /// | PostgreSQL | `COPY ... FROM STDIN`，文本格式（`\t` / `\n` / `\\` / `\N`） | 整条 COPY 原子：坏行 → 一行不落，错误串带 `COPY …, line N` |
  /// | MySQL | 本地临时 TSV + `LOAD DATA LOCAL INFILE`（字段转义按 MySQL 规则） | 服务端把坏行降级成 warning —— 本方法**把 warning 当失败**（见下） |
  /// | SQLite | 拼一条 `INSERT INTO t (...) VALUES (?, …)` 交给准备好的批量路径 | 与 `execute_batch()` 相同（停在第一个失败行） |
  /// | ODBC / Oracle / MongoDB / Redis | `UNSUPPORTED`，`last_error()` 写明原因 | —— |
  ///
  /// ## 第几行失败
  ///
  /// 失败时 `last_error()` 以 `[row N]` 起头（**N 从 0 数**，与 `rows` 的下标
  /// 一致），后面接后端自己的原话，与 `execute_batch()` 同一条规矩。
  ///
  /// ★ **MySQL 的 warning 是失败**：`LOAD DATA LOCAL` 在服务端把"列数不匹配 /
  /// 类型不对 / NOT NULL 收到 NULL"一律降级成 warning 并继续（本机 MySQL 8.4 与
  /// MariaDB 11.8 实测，`STRICT_ALL_TABLES` 也一样）。静默降级等于让调用方以为
  /// 数据完整落库了，所以本方法在 `LOAD DATA` 之后读 `mysql_warning_count()` /
  /// `mysql_info()`：有 warning 或有跳过的行就**报失败**，错误串里带服务端那句
  /// 原话（`SHOW WARNINGS` 的首行，自己就带 `at row N`）。这时表里已经落了一部分
  /// 行 —— `atomic=true` 会整批回滚，`atomic=false` 留着（与 `execute_batch()`
  /// 的 `atomic` 语义一致）。
  ///
  /// ## MySQL 的两道开关
  ///
  /// 客户端侧：连接带 `CLIENT_LOCAL_FILES` 且 `MYSQL_OPT_LOCAL_INFILE=1`（`open()`
  /// 就设好了）。服务端侧：`local_infile=ON`。服务端关着时返回 `EXEC_FAILED`，
  /// `last_error()` 里写明「服务端未开启 local_infile」并给两条出路 ——
  /// **不会**退回逐条插入。
  ///
  /// 临时文件：`<tmpdir>/uvcpp-load-<pid>-<seq>.tsv`，权限 `0600`，写完立刻
  /// `unlink`（删掉目录项，已打开的句柄继续可读）—— 盘上不会留一份数据副本。
  ///
  /// ## 不支持的后端
  ///
  /// ODBC / Oracle / MongoDB / Redis 返回 `UNSUPPORTED`，`last_error()` 写明是
  /// 哪个后端、以及为什么（`daemon` 没有批量入口 / OCI 11g 的批量绑定是另一条
  /// 路）。**不会**静默退回 `execute_batch()`：那样 `affected` 与失败行的口径
  /// 会跟着变，而调用方正是冲着"快一个数量级"来的。
  uvcpp_db_status bulk_load(
      const std::string& table, const std::vector<std::string>& columns,
      const std::vector<uvcpp_db_params>& rows,
      const uvcpp_db_batch_options& options = uvcpp_db_batch_options(),
      int64_t* affected = nullptr);

  /// **调用存储过程**：拿 OUT 参数与结果集。形状照着 JDBC 的
  /// `CallableStatement`，但**只做到下面写明的这些** —— 这不是 JDBC 的等价物，
  /// 别按 JDBC 的心智模型去用它。
  ///
  /// ```cpp
  /// uvcpp::uvcpp_db_call_result r;
  /// db.call("p_double", {21}, 1, &r);          // p_double(IN x, OUT y)
  /// r.out_values[0].to_int64();                  // 42
  /// ```
  ///
  /// ## 参数
  ///
  ///  * `proc`：过程名，**原样**拼进调用语句（它是标识符，不是值 —— 不经过参数
  ///    绑定；需要时用 `escape_identifier()`，并且名字来自外部输入时先过白名单）。
  ///  * `in`：IN/INOUT 参数的值，按位置。SQL 里不用写占位符 —— 本方法自己按
  ///    `in.size() + out_count` 拼出调用语句。
  ///  * `out_count`：**末尾**有几个 OUT 参数。IN 在前、OUT 在后，这是 OCI
  ///    `OCIBindByPos` 与 ODBC `SQLBindParameter` 的共同前提；MySQL / PG 的
  ///    形态也按"OUT 在尾部"来构造。
  ///  * `out`：不能为空。成功时 `out_values.size() == out_count`。
  ///
  /// ## 每家的形态（**这是文档里最该看的一节**）
  ///
  /// | 后端 | 实际发出的语句 | OUT 怎么取 |
  /// |---|---|---|
  /// | PostgreSQL | `CALL proc($1, …, NULL, …)` | `CALL` 的结果行就是 OUT（PG 14+ 的 `CALL` 会返回 OUT 行） |
  /// | MySQL | `CALL proc(?, …, @uvcpp_out_N, …)` | 出来的**最后一个**结果集是 OUT（MariaDB 把 OUT 作为结果集返回） |
  /// | Oracle | `BEGIN proc(:1, …, :n); END;` | `OCIBindByPos` + 输出缓冲；IN 用 `SQLT_CHR` |
  /// | ODBC | `{CALL proc (?, …)}` | `SQL_PARAM_OUTPUT` 绑定，**读完所有结果集之后**才是有效值 |
  /// | SQLite | —— | 没有存储过程，`UNSUPPORTED` |
  ///
  /// "OUT 在末尾"不是本库的发明：MySQL 的 `CALL` 允许把 OUT 放在任意位置，但
  /// **只有放在末尾**时出来的结果集列序与 `out_values` 一一对应。中间夹 OUT
  /// 会让"第几个结果集列是第几个 OUT"变得依赖服务端版本 —— 宁可要求一种写法，
  /// 也不猜。
  ///
  /// **PG 的函数不是过程**：`CALL` 只认 `CREATE PROCEDURE`，函数要用
  /// `SELECT * FROM f(...)`。本方法不替你判断 `proc` 是函数还是过程；PG 上
  /// 调函数会得到 `PREPARE_FAILED`（`42883 procedure … does not exist`）。
  ///
  /// ## 结果集
  ///
  /// 过程内部 `SELECT` 出来的东西进 `result_sets`，按产生次序：
  ///
  ///  * MySQL：**每一张**都收（`mysql_stmt_next_result` 逐条取）；
  ///  * ODBC：**每一张**都收（`SQLMoreResults` 逐条取）；
  ///  * PG：`CALL` 只有一行 OUT，过程内部的 `SELECT` 不会回到客户端（PG 的
  ///    过程模型如此），所以 `result_sets` 是空的 —— 想拿结果集就用函数 +
  ///    `SELECT * FROM f(...)` 走 `query()`；
  ///  * Oracle：`BEGIN …; END;` 只有 OUT，隐式结果集（`OPEN cursor`）**没有接**
  ///    —— 那是 `OCI_ATTR_IMPLICIT_RESULT_COUNT` 那一套，本后端没有实现它。
  ///
  /// ## 类型：只走最小公倍数
  ///
  /// OUT 值的类型由**服务端报回来的类型**决定，本模块**不做**统一的类型声明：
  ///
  ///  * 数值 → `INT64`（整数形态）/ `DOUBLE`（带小数点）；
  ///  * 文本 → `TEXT`；
  ///  * SQL NULL → `NIL`。
  ///
  /// 其余类型（日期时间、BLOB、定点、各家私有类型）一律报
  /// **`UNSUPPORTED`**，`last_error()` 里带上**实际类型名**（以 ODBC 为例：
  /// `SQL_TYPE_TIMESTAMP`；Oracle：`DATA_TYPE=NUMBER/DATE`）。之所以不做，是因为
  /// "OUT 参数能声明成什么类型"各家差得远（OCIDate、MYSQL_TIME、SQL_DATE_STRUCT
  /// 各一套），硬做一张转表只会让"看起来支持了"变成新的坑。
  ///
  /// ## 不支持的形态
  ///
  /// 没有该能力的后端返回 `UNSUPPORTED`，**不会**被静默当成普通
  /// `query`/`execute` 跑掉：SQLite 就是这一条。IN 参数的类型同样只走
  /// int/double/string/null，别的类型 `BIND_FAILED` 并说明是哪种。
  ///
  /// ## `affected`
  ///
  /// 后端报得出时是过程里最后一条 DML 的影响行数（MySQL 的
  /// `mysql_stmt_affected_rows`、ODBC 的 `SQLRowCount`、Oracle 的
  /// `OCI_ATTR_ROW_COUNT`）；报不出时是 -1。**不要**拿它判断"过程成功与否"——
  /// 返回码才是那个判据。
  uvcpp_db_status call(const std::string& proc,
                       const std::vector<uvcpp_db_value>& in, size_t out_count,
                       uvcpp_db_call_result* out);

  /// 最近一次 INSERT 的自增值；拿不到时是 NULL 值。
  uvcpp_db_value last_insert_id();
  uvcpp_db_status last_insert_id(uvcpp_db_value* out);

  // ---- 真异步查询（不占线程）----

  /// 这个连接的后端能不能**真异步**。现在只有 PostgreSQL 能 —— 它自带
  /// 异步协议（`PQsendQueryParams` + `PQsocket` + `PQgetResult`），查询的等待
  /// 由 `uv_poll` 盯连接自己的套接字，**不占线程池的一条工作线程**。
  ///
  /// 走 `<db/uvcpp_db_async.h>` / `<db/uvcpp_db_pool.h>` 那两条异步门面时，
  /// 能真异步的后端会自动走这条路（`uvcpp_db_pool::set_native_async` 可关）；
  /// 其余后端仍走线程池。
  bool supports_async_query() const;

  /// 把一条查询投到 `loop` 上。**不阻塞**，`done` 在那条循环的线程上被调一次。
  ///
  /// 返回 true = 投出去了，`done` 必然且只会被调一次；返回 false = **没投出去**
  /// （后端不支持、连接没开、这条连接上已经有一条异步查询在飞），原因在
  /// `last_error()` 里。
  ///
  /// 两条硬约束，都是因为连接只有一条：
  ///
  ///   1. **同一条连接上不能有两条在飞的异步查询**（第二条会返回 false）。
  ///      要并发就开多个 client，或者直接用 `uvcpp_db_pool`；
  ///   2. **在这条查询回来之前不要关掉/销毁这个 client，也不要销毁那条循环。**
  ///      连接是 client 的，回调也是它调的，两者都必须是活的。
  ///
  /// `done` 的第一个参数是 `NOT_CONNECTED` 时，这条连接上的会话已经不可信
  /// （超时或对端断开），**不能再用**。
  /// 表按**值**给出：结果从后端一路移进回调，少一次整表拷贝（池子那条热路上
  /// 每请求省一次行数组的分配）。
  bool query_async(
      uvcpp_loop* loop, const std::string& sql, const uvcpp_db_params& params,
      std::function<void(uvcpp_db_status, uvcpp_db_table)> done);

  /// 原始结果的**真异步**：与 `query_async` 同一套投递/线程契约（返回 true
  /// = 必定回调一次、在循环线程上；返回 false = 没投出去、回调不来），
  /// 只是产物换成 `uvcpp_db_raw_result`。目前只有 PostgreSQL 支持。
  ///
  /// 回调拿到的是**引用**，只在这次调用期间有效；要留到之后用就拷一份
  /// （拷贝只加一次引用计数，底层数据在所有副本析构前都活着）。
  bool query_raw_async(
      uvcpp_loop* loop, const std::string& sql, const uvcpp_db_params& params,
      std::function<void(uvcpp_db_status, const uvcpp_db_raw_result&)> done);

  // ---- 事务 ----

  /// 开事务。SQLite 上就是 `BEGIN`，MySQL/PG 上是 `START TRANSACTION` / `BEGIN`。
  /// 不嵌套：重复 `begin()` 由后端报错（不判红是因为 MySQL 会静默提交前一个）。
  uvcpp_db_status begin();
  uvcpp_db_status commit();
  uvcpp_db_status rollback();

  // ---- 保存点 ----
  //
  // 事务**内部**的分段回滚：`rollback_to("A")` 只撤掉 A 之后的改动，事务本身
  // 还在跑（与 `rollback()` 是两件事）。三家后端都有，语法却在细节上不一样，
  // 所以这里给的是**同一个接口名 + 各后端如实映射**，不是"同一个语义"。
  //
  // 完整对照、同名重复时的行为、以及"哪些差异统一不了"见 `docs/db-guide.md`
  // 的「保存点」一节。几条硬约束先说在这里：
  //
  //   * **名字只能是 `[A-Za-z0-9_]{1,32}`**，否则 `BAD_ARG`，且**一条语句都不
  //     发给服务端**。限制来自后端：Oracle 的标识符上限是 30 字节，而 32 是
  //     三家都能接受的一个统一上界（PostgreSQL 与 MySQL 都比它宽松）。不放开
  //     引号是因为加引号会改掉大小写折叠规则 —— 同一个名字在 Oracle 上会变成
  //     区分大小写的另一种东西。
  //   * **必须在事务里**。不在事务里时：SQLite 会**隐式开**一个事务（保存点
  //     在 SQLite 上本身就是事务边界），PostgreSQL 直接报错，MySQL 报"保存点
  //     不存在"，Oracle 接受（它的事务是隐式开始的）。这个差异写在文档里，
  //     本接口**不替调用方拦**：拦了就等于给出一种它做不到的统一保证。
  //   * `ON DELETE CASCADE` 这类外键动作**绕过**保存点回滚，这是 MySQL 原生的
  //     行为，不做包装。
  //
  // 不支持的后端返回 `UNSUPPORTED`，`last_error()` 写明是哪一层不支持。

  /// 打一个保存点。同名重复打**不报错**，但各后端行为不同：MySQL 覆盖掉旧的
  /// （旧的那个再也回不去），PostgreSQL / SQLite / Oracle 保留一个栈（`ROLLBACK
  /// TO` 撤到**最近**打的那一个，再回滚一次才到更早的那个）。这条差异见文档，
  /// 不在这里假装统一。
  uvcpp_db_status savepoint(const std::string& name);

  /// 回滚到保存点。**不结束事务**；保存点本身在大多数后端上仍然有效（可以
  /// 反复回滚到它）。SQL Server 例外：回滚之后那个保存点就没了，再回滚一次会
  /// 在上一次回滚**之前**的状态上再撤一层 —— 见文档里的方言表。
  uvcpp_db_status rollback_to(const std::string& name);

  /// 释放保存点。释放之后**不能再回滚到它**（PostgreSQL / MySQL / SQLite）。
  /// SQL Server 没有对应语法，返回 `UNSUPPORTED`；Oracle **没有**这条语句
  /// （`RELEASE SAVEPOINT` 不是 Oracle 语法），也返回 `UNSUPPORTED` —— 但 Oracle
  /// 的保存点在 `COMMIT` 时自然消失，不需要释放。
  uvcpp_db_status release_savepoint(const std::string& name);

  // ---- 元信息 ----

  uvcpp_db_status table_names(std::vector<std::string>* out);
  /// 列结构。三家的列集不同（MySQL 用 `SHOW COLUMNS` 的形状，
  /// PG/SQLite 用 information_schema / pragma 的形状），共同列是
  /// name / type / nullable / key / default。
  uvcpp_db_status table_schema(const std::string& table, uvcpp_db_table* out);

  // ---- 转义（拼 SQL 时才需要；能参数化就参数化）----

  /// 字面量内容转义，**不含**两侧引号：`escape("a'b")` → `a''b`。
  std::string escape(const std::string& text);
  /// 标识符转义，**含**两侧引号：MySQL 用反引号，PG/SQLite 用双引号。
  /// 它防的是「名字里有特殊字符」，不是「名字是恶意的」—— 表名来自外部输入时
  /// 仍然要对着白名单查一遍。
  std::string escape_identifier(const std::string& identifier);

  // ---- 配置 ----

  /// 语句/连接超时（毫秒）。必须在 `open()` **之前**设置才影响连接阶段；
  /// 打开之后设置会尽量应用到当前连接（SQLite 是 busy timeout，
  /// MySQL 是读写超时，PG 是 `statement_timeout`）。
  void set_timeout_ms(int timeout_ms);
  int timeout_ms() const;
  /// 装/卸日志回调（`nullptr` 或空 `function` 即关掉）。语义、线程与锁的约束
  /// 见上面 `log_callback` 的注释 —— 一句话：**钩子里别阻塞**。
  void set_log(log_callback callback);

 private:
  struct impl;
  std::unique_ptr<impl> impl_;
};

/// `open` + 造对象的糖。失败时返回空指针，返回码写进 `status`、人读的原因写进
/// `error`（两者都可为空）。
///
/// 为什么 `error` 是必需的一个出口：失败时这个 client 当场就被销毁了，
/// `last_error()` 跟着没 —— 只给返回码的话，"认证失败"和"库不存在"在调用方
/// 眼里都是同一个 `open_failed`。
UVCPP_API std::unique_ptr<uvcpp_db_client> uvcpp_db_open(const std::string& url,
                                                         uvcpp_db_status* status,
                                                         std::string* error = nullptr);

/// 这个库里编进来了哪些后端，逗号分隔（例："sqlite,mysql,postgres"）。
/// 预编译包缺哪个后端时，这一行是第一个该看的地方。
UVCPP_API std::string uvcpp_db_drivers();

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_H

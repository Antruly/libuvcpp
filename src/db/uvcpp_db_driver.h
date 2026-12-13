/**
 * @file src/db/uvcpp_db_driver.h
 * @brief **私有**头：连接串解析 + 各后端驱动接口 + 工厂。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 不安装（CMake 的 `install(FILES ...)` 里按文件名排除），因为里面按定义就是
 * 实现细节：使用者拿到的是 `uvcpp_db_client`，不是驱动。
 *
 * ## 分层
 *
 * ```
 *   uvcpp_db_client       ← 公开：连接管理、重连、日志、事务、SQL 文本
 *        │
 *   uvcpp_db_driver       ← 这里：一个后端一份实现（sqlite / mysql / pgsql）
 *        │
 *   各家的 C 客户端库
 * ```
 *
 * 驱动**不抛异常**：失败返回 `uvcpp_db_status`，人读的原因写进 `err`。
 * 驱动也不管线程 —— 一个连接同一时刻只能一个线程用，那是 `uvcpp_db_client`
 * 的互斥锁在管。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_DRIVER_H
#define SRC_DB_UVCPP_DB_DRIVER_H

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <db/uvcpp_db_call.h>
#include <db/uvcpp_db_params.h>
#include <db/uvcpp_db_raw.h>
#include <db/uvcpp_db_status.h>
#include <db/uvcpp_db_stream.h>
#include <db/uvcpp_db_table.h>
#include <db/uvcpp_db_value.h>
namespace uvcpp {

class uvcpp_loop;

namespace db_detail {

/// 连接串。形状：
///
///     mysql://user:password@host:3306/dbname?charset=utf8mb4
///     postgres://user:password@host:5432/dbname
///     sqlite:///绝对/路径.db          sqlite://相对/路径.db
///     sqlite::memory:                 （进程内临时库）
///
/// 解析规矩与旧版不同的一处：**userinfo 按最后一个 `@` 切**，不是第一个。
/// 密码里带 `@` 是常见的（`p@ssw0rd`），按第一个切会把密码截断、把剩下的
/// 当成主机名 —— 症状是「连接被拒」，而配置看起来完全正常。
struct uvcpp_db_url {
  std::string scheme;    // 规范化后的 "sqlite" / "mysql" / "postgres" / "odbc" / "oracle"
  std::string user;
  std::string password;
  std::string host;
  std::string database;  // mysql/pg 的库名；sqlite 里是文件路径
  unsigned int port = 0; // 0 = 用该后端默认端口
  std::string options;   // '?' 之后的原文，原样交给后端

  static uvcpp_db_status parse(const std::string& text, uvcpp_db_url* out,
                               std::string* err);
};

/// 一条**异步**查询的产物。`error` 与 `last_error()` 同一个口径（人读的一句话，
/// 成功时是空串）。
struct uvcpp_db_async_result {
  uvcpp_db_status status = uvcpp_db_status::EXEC_FAILED;
  uvcpp_db_table table;
  /// 原始模式那条路的产物。表模式这条路上保持无效（`valid() == false`）——
  /// 两条路不互相伪装成"空结果"。
  uvcpp_db_raw_result raw;
  std::string error;
};

/// 异步查询的完成回调：**在投递时那条 `uvcpp_loop` 的线程上**调一次。
using uvcpp_db_async_done = std::function<void(uvcpp_db_async_result)>;

/// 一个后端。生命周期由 `uvcpp_db_client` 独占持有。
class uvcpp_db_driver {
 public:
  virtual ~uvcpp_db_driver() = default;

  /// 驱动的稳定短名："sqlite" / "mysql" / "postgres" / "odbc" / "oracle"。
  virtual const char* name() const = 0;

  virtual uvcpp_db_status open(const uvcpp_db_url& url, std::string* err) = 0;
  virtual void close() = 0;
  virtual bool is_open() const = 0;

  /// 连接还活着吗。一次极轻的服务端往返（不是只看本地句柄非空 ——
  /// 连接被防火墙/NAT 掐掉时本地句柄照样非空）。
  virtual uvcpp_db_status ping(std::string* err) = 0;

  /// 查。`out` 不能为空（空 → MISUSE）。无参数时后端可以走各自的裸通道，
  /// 这条通道要能被 DDL 复用（MySQL 的 `mysql_stmt_prepare` 不支持 ALTER/
  /// CREATE，报 1295）。
  virtual uvcpp_db_status query(const std::string& sql,
                                const std::vector<uvcpp_db_value>& params,
                                uvcpp_db_table* out, std::string* err) = 0;

  /// 逐行流式查询。默认 `UNSUPPORTED` 并写原因 —— 新增后端不会因为漏写它
  /// 而编译失败，调用方也不会拿到“看起来成功的空结果”。
  virtual uvcpp_db_status query_stream(
      const std::string& /*sql*/,
      const std::vector<uvcpp_db_value>& /*params*/,
      const uvcpp_db_row_stream_callback& /*on_row*/, std::string* err) {
    if (err) *err = "这个后端不支持逐行流式查询";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 字段级 BLOB 读/写。默认 `UNSUPPORTED`，与 query_stream 同一条规矩。
  ///
  /// 行键有两套：
  ///
  ///   * `int64_t rowid` —— SQLite 语义（rowid 列）。其它后端默认不支持；
  ///   * `std::string row_key` —— 后端自己的行键。Oracle 用 **ROWID 字符串**
  ///     （没有整数 rowid），SQLite 仍按十进制整数解析。
  ///
  /// 字符串键的默认实现**按十进制解析并转调整数重载**：这样 SQLite 一行不改
  /// 就能同时收两种写法，而其它只认整数 rowid 的后端也不会因为多了一个重载
  /// 就得到一套新语义。非十进制字符串在这条默认路径上是 `BAD_ARG`。
  /// 支持字符串键的后端（Oracle）覆盖下面这两个重载。
  virtual uvcpp_db_status read_blob(
      const std::string& /*schema*/, const std::string& /*table*/,
      const std::string& /*column*/, int64_t /*rowid*/,
      const uvcpp_db_blob_chunk_writer& /*on_chunk*/,
      const uvcpp_db_blob_options& /*options*/, std::string* err) {
    if (err) *err = "这个后端不支持字段级 BLOB 读取";
    return uvcpp_db_status::UNSUPPORTED;
  }

  virtual uvcpp_db_status write_blob(
      const std::string& /*schema*/, const std::string& /*table*/,
      const std::string& /*column*/, int64_t /*rowid*/,
      uint64_t /*total_bytes*/, const uvcpp_db_blob_chunk_reader& /*reader*/,
      const uvcpp_db_blob_options& /*options*/, std::string* err) {
    if (err) *err = "这个后端不支持字段级 BLOB 写入";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 字符串行键重载。默认按十进制解析后转调上面的整数版本（见注释）。
  virtual uvcpp_db_status read_blob(
      const std::string& schema, const std::string& table,
      const std::string& column, const std::string& row_key,
      const uvcpp_db_blob_chunk_writer& on_chunk,
      const uvcpp_db_blob_options& options, std::string* err) {
    int64_t rowid = 0;
    const uvcpp_db_status st = parse_decimal_row_key(row_key, &rowid, err);
    if (!uvcpp_db_ok(st)) return st;
    return read_blob(schema, table, column, rowid, on_chunk, options, err);
  }

  virtual uvcpp_db_status write_blob(
      const std::string& schema, const std::string& table,
      const std::string& column, const std::string& row_key,
      uint64_t total_bytes, const uvcpp_db_blob_chunk_reader& reader,
      const uvcpp_db_blob_options& options, std::string* err) {
    int64_t rowid = 0;
    const uvcpp_db_status st = parse_decimal_row_key(row_key, &rowid, err);
    if (!uvcpp_db_ok(st)) return st;
    return write_blob(schema, table, column, rowid, total_bytes, reader,
                      options, err);
  }

  /// 流式 INSERT。默认 `UNSUPPORTED`，与 read_blob / write_blob 同一条规矩。
  virtual uvcpp_db_status insert_stream(
      const std::string& /*sql*/,
      const std::vector<uvcpp_db_value>& /*params*/,
      size_t /*stream_param_index*/,
      const uvcpp_db_blob_chunk_reader& /*reader*/, int64_t* /*affected*/,
      const uvcpp_db_blob_options& /*options*/, std::string* err) {
    if (err) *err = "这个后端不支持流式 INSERT";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 增删改。`affected` 可为空；后端报不出影响行数时写 -1。
  virtual uvcpp_db_status execute(const std::string& sql,
                                  const std::vector<uvcpp_db_value>& params,
                                  int64_t* affected, std::string* err) = 0;

  /// **批量执行**：同一条 SQL，一次准备、逐行绑值执行。
  ///
  /// 契约：
  ///  * 准备好之后逐行绑值并执行，**停在第一个失败行**；
  ///  * `affected` 写**已成功**那些行的影响行数之和（失败时也写，供调用方回报）；
  ///  * `failed_index` 写失败行的下标（**从 0 数**，与 `rows` 对齐）；没失败写 -1；
  ///  * 事务的边界**不归这里管** —— 由 `uvcpp_db_client::execute_batch()` 按
  ///    `atomic` 决定 begin/commit/rollback。
  ///
  /// 默认实现返回 `UNSUPPORTED`：新后端不会因为漏写它而编译失败，但调用方也拿不到
  /// 一个假装成功的实现。能做的后端各自说明自己的做法（是否真的只准备一次）。
  virtual uvcpp_db_status execute_batch(
      const std::string& /*sql*/,
      const std::vector<uvcpp_db_params>& /*rows*/, int64_t* /*affected*/,
      int64_t* /*failed_index*/, std::string* err) {
    if (err) *err = "这个后端没有批量执行的快路";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// **批量导入**：按「表 + 列名 + 行值」而不是一条 SQL 来灌数据。
  ///
  /// 契约与 `execute_batch()` 的驱动层同一套：
  ///
  ///  * 停在第一个失败行（后端能停的话；PostgreSQL 的 COPY 是整条语句原子，
  ///    失败时一行都不落 —— 这一点在 `uvcpp_db.h` 的 `bulk_load()` 里写明）；
  ///  * `affected` 写**已成功落库**的行数（失败时也写，供调用方回报）；
  ///  * `failed_index` 写失败行的下标（**从 0 数**，与 `rows` 对齐）；没失败写 -1；
  ///  * 事务边界**不归这里管** —— 由 `uvcpp_db_client::bulk_load()` 按 `atomic`
  ///    决定 begin/commit/rollback。
  ///
  /// `columns` 是数据表列名（标识符，各驱动自己加引号），`rows[i]` 的值按
  /// **列序**排列，个数必须与 `columns` 相等；多给/少给是这一行坏，不是 SQL 坏。
  ///
  /// 默认实现返回 `UNSUPPORTED`：新后端不会因为漏写它而编译失败，调用方也不会
  /// 拿到一个"看似成功、其实逐条插"的实现。支持的后端各自说明它到底快在哪：
  /// PostgreSQL 走 `COPY ... FROM STDIN`、MySQL 走 `LOAD DATA LOCAL INFILE`、
  /// SQLite 转成一条准备好的 INSERT 交给 `execute_batch()`。
  virtual uvcpp_db_status bulk_load(
      const std::string& /*table*/,
      const std::vector<std::string>& /*columns*/,
      const std::vector<uvcpp_db_params>& /*rows*/, int64_t* /*affected*/,
      int64_t* /*failed_index*/, std::string* err) {
    if (err) {
      *err = "这个后端没有批量导入的快路（bulk_load）；支持的是 SQLite / "
             "MySQL / PostgreSQL";
    }
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 这条连接上有没有一个**由 `begin()` 开的、还没收尾的**事务。
  ///
  /// 给 `execute_batch(atomic=true)` 用：它要自己开事务，而嵌套 `BEGIN` 在各家
  /// 的后果不一样（MySQL 会静默提交外层），所以宁可在这里拒绝。默认 false ——
  /// 只有真的跟踪了事务状态的驱动才需要覆盖。
  virtual bool in_transaction() const { return false; }

  /// **调用存储过程**（`uvcpp_db_client::call()` 的后端实现）。
  ///
  /// 契约（公开头里那张表是它的说明书，这里只列实现方必须守住的几条）：
  ///
  ///  * `in` 按位置给 IN/INOUT 参数，`out_count` 是**末尾**的 OUT 参数个数；
  ///  * 成功时 `out->out_values.size() == out_count`；
  ///  * 过程内部产生的结果集进 `out->result_sets`（做不到的后端留空并说明）；
  ///  * OUT 值的类型只允许 NIL / INT64 / DOUBLE / TEXT，其余一律
  ///    `UNSUPPORTED` 并在 `err` 里写**实际类型名**；
  ///  * IN 参数的类型同样只允许那四种（外加 UINT64→INT64、BOOL→INT64 的收窄），
  ///    别的 `BIND_FAILED`。
  ///
  /// 默认实现返回 `UNSUPPORTED`：新后端不会漏写它而编译失败，但也不会拿到一个
  /// 把过程当普通 query 跑掉的假成功。
  virtual uvcpp_db_status call(const std::string& /*proc*/,
                               const std::vector<uvcpp_db_value>& /*in*/,
                               size_t /*out_count*/,
                               uvcpp_db_call_result* /*out*/,
                               std::string* err) {
    if (err) *err = "这个后端不支持存储过程调用";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 原始结果。与 `query` 同一套连接/参数语义，只是输出去掉逐格的
  /// `uvcpp_db_value`：字节按后端原样给出，所有权归 `out`。
  ///
  /// 默认实现返回 `UNSUPPORTED` 并给结果一个有效的空壳 —— 新增后端不会
  /// 因为漏写它而编译失败，但调用方也不会拿到"看起来成功"的空结果。
  virtual uvcpp_db_status query_raw(
      const std::string& /*sql*/,
      const std::vector<uvcpp_db_value>& /*params*/,
      uvcpp_db_raw_result* /*out*/, std::string* err) {
    if (err) *err = "这个后端不支持原始结果查询";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 最近一次 INSERT 生成的自增值。后端不支持（SQLite 无表时、PG 无序列时）
  /// 返回 NULL 值 + `unsupported`。
  virtual uvcpp_db_status last_insert_id(uvcpp_db_value* out,
                                         std::string* err) = 0;

  virtual uvcpp_db_status begin(std::string* err) = 0;
  virtual uvcpp_db_status commit(std::string* err) = 0;
  virtual uvcpp_db_status rollback(std::string* err) = 0;

  // ---- 保存点 ----
  //
  // 与事务三件套一样**按后端方言发 SQL**，但这里给默认实现而不是纯虚：新增
  // 一个后端时漏写保存点不该让它编不过（"没有这个能力"是一个合法的后端），
  // 但调用方也不该拿到一个装作成功的 `OK`。默认三个都返回 `UNSUPPORTED`，
  // 原因写清楚是**哪一层**不支持 —— 调用方据此能分清"这个库不支持保存点"和
  // "保存点语法在这条连接上用不了"。
  //
  // 名字的合法性（`[A-Za-z0-9_]{1,32}`）由 `uvcpp_db_client` 统一校验，驱动
  // 这一层可以直接拿它去拼方言：三家的名字都不需要额外转义，加了引号反而会
  // 改变大小写折叠规则（Oracle 尤其如此）。

  /// 打一个保存点。`name` 已通过 `[A-Za-z0-9_]{1,32}` 校验。
  virtual uvcpp_db_status savepoint(const std::string& /*name*/,
                                    std::string* err) {
    if (err) *err = "这个后端不支持保存点（驱动层没有实现 savepoint）";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 回滚到保存点。**不结束事务**，与 `rollback()` 是两件事。
  virtual uvcpp_db_status rollback_to(const std::string& /*name*/,
                                      std::string* err) {
    if (err) *err = "这个后端不支持保存点（驱动层没有实现 rollback_to）";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 释放保存点。不支持的后端返回 `UNSUPPORTED`（SQL Server 没有对应语法）。
  virtual uvcpp_db_status release_savepoint(const std::string& /*name*/,
                                            std::string* err) {
    if (err) *err = "这个后端不支持释放保存点（驱动层没有实现 release_savepoint）";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 字面量转义（字符串内容，不含两侧引号）。
  virtual std::string escape(const std::string& text) = 0;
  /// 标识符转义（表名/列名，含两侧引号）。
  virtual std::string quote_identifier(const std::string& ident) = 0;

  /// 把字符串行键按**十进制整数**解析（`"123"` -> 123）。字符串键重载的默认
  /// 实现用它把调用转回整数版本：SQLite 的 rowid 是整数，而 Oracle 的 ROWID
  /// 是 `AAATAPAABAAAIy5AAA` 这种字符串 —— 两边共用一个入口，语义按"这个后端
  /// 的行键是什么"定，不是按参数类型定。
  ///
  /// 空串、带符号、前导零以外的任何字符都是 `BAD_ARG`（`-1` 也在这里挡下：
  /// 负 rowid 在整数版本里本来就非法）。错误串说清楚"这一家的行键不是十进制"，
  /// 调用方据此改用字符串键或换后端，而不是去查 SQL。
  static uvcpp_db_status parse_decimal_row_key(const std::string& row_key,
                                               int64_t* out, std::string* err) {
    if (out) *out = 0;
    if (row_key.empty()) {
      if (err) *err = "read_blob()/write_blob() 的行键是空串";
      return uvcpp_db_status::BAD_ARG;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < row_key.size(); ++i) {
      const char c = row_key[i];
      if (c < '0' || c > '9') {
        if (err) {
          *err = "这个后端的字段级 LOB 只认十进制整数 rowid，行键 [" + row_key +
                 "] 不是十进制；Oracle 的行键是 ROWID 字符串（覆盖字符串键"
                 "重载），其它后端没有字符串键";
        }
        return uvcpp_db_status::BAD_ARG;
      }
      value = value * 10 + static_cast<uint64_t>(c - '0');
      if (value > static_cast<uint64_t>(INT64_MAX)) {
        if (err) *err = "行键 [" + row_key + "] 超出 int64 范围";
        return uvcpp_db_status::BAD_ARG;
      }
    }
    if (out) *out = static_cast<int64_t>(value);
    return uvcpp_db_status::OK;
  }

  virtual uvcpp_db_status table_names(std::vector<std::string>* out,
                                      std::string* err) = 0;
  virtual uvcpp_db_status table_schema(const std::string& table,
                                       uvcpp_db_table* out, std::string* err) = 0;

  /// 语句/锁等待超时（毫秒）。后端有自己的下限，实现里会说明。
  virtual void set_timeout_ms(int /*ms*/) {}

  // ---- 真异步（不占线程）----
  //
  // "真"是有确切含义的：查询的**等待**发生在投递它的那条 `uvcpp_loop` 上
  // （`uv_poll` 盯后端自己的 socket），而不是 `uv_queue_work` 的一条工作线程上。
  // 两者的差别在多并发下是数量级的：走线程池时每条在途查询各占一条工作线程，
  // 线程池只能按"连接数"定大小（入口就是这么定的），而那样的线程数本身会把
  // 每请求 CPU 抬高一大截（本机实测见 `docs/benchmark.md` §4.24）。
  //
  // **连接不能并发用**：投一条之前调用方必须保证这条连接上没有别的查询在跑
  // （`uvcpp_db_client` 用一个 `async_busy` 位挡着）。

  /// 这个后端能不能真异步。默认不能 —— 只有实现了的后端才返回 true。
  virtual bool async_query_supported() const { return false; }

  /// 把一条查询投到 `loop` 上。**不阻塞**，`done` 在那条循环的线程上被调一次。
  ///
  /// 返回 false = **没有投出去**（后端不支持、连接没开、内存不够），此时 `done`
  /// 不会被调，原因写进 `err`。返回 true 之后 `done` 必然且只会被调一次 ——
  /// 连接断了也一样（那就以 `NOT_CONNECTED` 完成，调用方据此丢弃这条连接）。
  virtual bool query_async(uvcpp_loop* /*loop*/, const std::string& /*sql*/,
                           const std::vector<uvcpp_db_value>& /*params*/,
                           uvcpp_db_async_done /*done*/, std::string* err) {
    if (err) *err = "这个后端不支持异步查询";
    return false;
  }

  /// 原始模式的真异步。**默认不能** —— 能真异步的后端要单独实现。
  virtual bool raw_async_supported() const { return false; }

  virtual bool query_raw_async(uvcpp_loop* /*loop*/, const std::string& /*sql*/,
                               const std::vector<uvcpp_db_value>& /*params*/,
                               uvcpp_db_async_done /*done*/, std::string* err) {
    if (err) *err = "这个后端不支持原始模式的异步查询";
    return false;
  }
};

/// 各后端的构造函数。定义在各自的 .cpp 里，且那个文件整体被
/// `#if UVCPP_DB_<X>_ENABLE` 包着 —— 关掉的后端这里就没有定义，
/// 而下面的工厂也不会引用它（所以不会链接错）。
std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_sqlite();
std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_mysql();
std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_pgsql();
/// Oracle（OCI）。**构建期零依赖**：符号表自己声明（`uvcpp_db_oracle_api.h`），
/// 客户端库 `libclntsh` 在 `open()` 时才 `dlopen` —— 找不到就 `NO_DRIVER`，
/// 同一进程里别的后端照常。见 `uvcpp_db_oracle.cpp` 的文件头。
std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_oracle();

/// ODBC 是**通用**驱动，不是 SQL Server 专用：口径由连接串里的 `Driver=` 决定。
/// 之所以它在，是因为微软没给 SQL Server 一个可链接的 C 客户端库 —— 官方的
/// `msodbcsql18` 就是 ODBC 驱动。见 `uvcpp_db_odbc.cpp` 的文件头。
std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_odbc();

/// 按 scheme 造驱动。没编进来的后端返回 `nullptr`（**不是**抛异常、
/// 也不是造一个打不开的壳）—— 调用方据此报 `NO_DRIVER`。
std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_driver(const std::string& scheme);

/// 这个 scheme 的后端编进本库了吗。
bool uvcpp_db_driver_available(const std::string& scheme);

/// 这个 scheme 是不是**本模块支持过的**后端，不论这一份构建有没有编进来。
///
/// 与上一个函数的差别就是 `NO_DRIVER` 与 `BAD_URL` 的差别，而这个差别对调用方
/// 是要紧的：`oracle://...` 是**你写错了**（我们从来没有过这个后端），
/// `mysql://...` 打不开是**这份预编译包没带 MySQL**（换个包，或者别用这个
/// scheme）。两个都报 `BAD_URL` 的话，第二种情况会被读成"连接串写错了"，
/// 排障从这里就开始跑偏。
///
/// 传进来的必须是 `uvcpp_db_url::parse()` 规范化之后的 scheme。
bool uvcpp_db_driver_known(const std::string& scheme);

/// 编进来的后端名，逗号分隔、按 sqlite,mysql,postgres,odbc,oracle 顺序。空串表示一个都没有。
std::string uvcpp_db_available_drivers();

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_DRIVER_H

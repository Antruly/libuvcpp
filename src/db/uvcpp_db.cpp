/**
 * @file src/db/uvcpp_db.cpp
 * @brief `uvcpp_db.h` 的实现：一个连接 = 一个 `uvcpp_db_client`。
 * @author zhuweiye
 * @version 1.0.0
 */

#include "db/uvcpp_db.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <chrono>
#include <cstdio>
#include <mutex>

#include "db/uvcpp_db_driver.h"
#include "db/uvcpp_db_raw_internal.h"
#include "handle/uvcpp_loop.h"
#include "req/uvcpp_work.h"

namespace uvcpp {

namespace {

/// SQL 打进日志前压成一行、截断。日志里保留完整多行 SQL 会把一行日志撑成
/// 几十行，而排障时需要的往往是「这条语句 + 耗时」，不是它的缩进。
std::string brief_sql(const std::string& sql) {
  std::string out;
  out.reserve(sql.size());
  bool last_space = false;
  for (size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    const bool space = (c == '\n' || c == '\r' || c == '\t' || c == ' ');
    if (space) {
      if (!last_space) out.push_back(' ');
      last_space = true;
    } else {
      out.push_back(c);
      last_space = false;
    }
  }
  const size_t kMax = 200;
  if (out.size() > kMax) {
    out.resize(kMax);
    out.append("…");
  }
  return out;
}

/// 保存点名字的合法字符集与长度：`[A-Za-z0-9_]{1,32}`。
///
/// 这个限制**不是**本模块的洁癖，是后端的上界：Oracle 的标识符在 12.2 之前是
/// 30 字节，而 32 是三家都收得下的一个统一值（PG / MySQL 宽松得多）。放开头
/// 数字与下划线是有意的 —— 它们在各家加引号之后都合法，而不加引号时 PostgreSQL
/// 与 MySQL 也认（见驱动里的引号处理）。
///
/// 为什么不干脆支持任意名字并统一加引号：加引号会改掉**大小写折叠**规则。
/// Oracle 会把未加引号的 `A` 折成 `A`、`a` 折成 `A`，加了引号之后 `"a"` 与
/// `"A"` 是两个不同的东西；统一加引号等于让"同一个名字"在不同后端上指的不是
/// 同一个东西。所以名字走白名单，驱动里按各家的规矩拼。
bool valid_savepoint_name(const std::string& name) {
  if (name.empty() || name.size() > 32) return false;
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_';
    if (!ok) return false;
  }
  return true;
}

}  // namespace

struct uvcpp_db_client::impl {
  /// 递归锁：`insert()` 要调 `execute()` 再调 `last_insert_id()`，都是公开
  /// 方法，非递归锁会在这里自己把自己锁死。
  std::recursive_mutex mutex;
  std::unique_ptr<db_detail::uvcpp_db_driver> driver;
  std::string url;
  std::string last_error;
  int timeout_ms = 5000;
  log_callback log;
  /// 这条连接上正有一条**真异步**查询在飞。连接的协议状态是"一问一答"，
  /// 两条同时在飞就会把应答读串。
  bool async_busy = false;

  void log_line(const std::string& line) {
    if (log) {
      // 回调里再进库（比如把日志写进库）会撞上这把锁；那是调用方的事，
      // 这里不吞异常、也不加锁 —— 锁已经在手上（递归锁允许）。
      log(line);
    }
  }

  /// 惰性版本：**只有真的装了回调**才会去构造那一行。
  ///
  /// 造一行日志并不便宜：`brief_sql()` 要把整条 SQL 扫一遍、再 `reserve` 一次，
  /// 而那条 `operator+` 链每越过 SSO 的 15 字符就再分配一次（一行约 250 字节
  /// ⇒ 六七次分配）。**不装回调是生产路径上的常态**，那时的开销应当恰好是零
  /// —— 与 `log_level::OFF` 是阈值而不是"藏起来"是同一个道理。
  template <typename Build>
  void log_lazy(Build build) {
    if (log) log(build());
  }
};

uvcpp_db_client::uvcpp_db_client() : impl_(new impl()) {}

uvcpp_db_client::~uvcpp_db_client() {
  // `impl_` 是 unique_ptr，析构自己会删；这里只负责在删之前把连接关掉。
  close();
}

uvcpp_db_status uvcpp_db_client::open(const std::string& url) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);

  impl_->driver.reset();
  impl_->url.clear();

  db_detail::uvcpp_db_url parsed;
  std::string err;
  uvcpp_db_status st = db_detail::uvcpp_db_url::parse(url, &parsed, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line(std::string("open failed | ") +
                    uvcpp_db_status_name(st) + " | " + err);
    return st;
  }

  impl_->driver = db_detail::uvcpp_db_make_driver(parsed.scheme);
  if (!impl_->driver) {
    // 「这个后端存在、但这份包没编进来」与「这个 scheme 根本不存在」是两件事：
    // 前者换份包就好，后者是连接串写错了。判的是 driver_known 而不是
    // driver_available —— available 为假时两种情况都是假，分不开。
    st = db_detail::uvcpp_db_driver_known(parsed.scheme)
             ? uvcpp_db_status::NO_DRIVER
             : uvcpp_db_status::BAD_URL;
    impl_->last_error = "没有可用的 " + parsed.scheme +
                        " 驱动（这个库编进来的后端：" +
                        db_detail::uvcpp_db_available_drivers() + "）";
    impl_->driver.reset();
    impl_->log_line(std::string("open failed | ") +
                    uvcpp_db_status_name(st) + " | " + impl_->last_error);
    return st;
  }

  impl_->driver->set_timeout_ms(impl_->timeout_ms);
  err.clear();
  st = impl_->driver->open(parsed, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->driver.reset();
    impl_->log_line(std::string("open failed | ") +
                    uvcpp_db_status_name(st) + " | " + err);
    return st;
  }

  impl_->url = url;
  impl_->last_error.clear();
  impl_->log_line("open ok | " + brief_sql(url) + " | " +
                  std::to_string(impl_->timeout_ms) + " ms 超时");
  return uvcpp_db_status::OK;
}

void uvcpp_db_client::close() {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (impl_->driver) impl_->driver->close();
  impl_->driver.reset();
}

bool uvcpp_db_client::is_open() const {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  return impl_->driver && impl_->driver->is_open();
}

uvcpp_db_status uvcpp_db_client::reconnect() {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (impl_->url.empty()) {
    impl_->last_error = "还没 open() 过，没有可以重连的连接串";
    return uvcpp_db_status::MISUSE;
  }
  const std::string url = impl_->url;
  return open(url);
}

uvcpp_db_status uvcpp_db_client::ping() {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->ping(&err);
  if (!uvcpp_db_ok(st)) impl_->last_error = err;
  return st;
}

const std::string& uvcpp_db_client::url() const { return impl_->url; }

const char* uvcpp_db_client::driver_name() const {
  return impl_->driver ? impl_->driver->name() : "";
}

const std::string& uvcpp_db_client::last_error() const {
  return impl_->last_error;
}

uvcpp_db_status uvcpp_db_client::query(const std::string& sql,
                                       uvcpp_db_table* out) {
  return query(sql, uvcpp_db_params(), out);
}

uvcpp_db_status uvcpp_db_client::query_raw(const std::string& sql,
                                           uvcpp_db_raw_result* out,
                                           std::string* err) {
  return query_raw(sql, uvcpp_db_params(), out, err);
}

uvcpp_db_status uvcpp_db_client::query_raw(const std::string& sql,
                                           const uvcpp_db_params& params,
                                           uvcpp_db_raw_result* out,
                                           std::string* err) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (err) err->clear();
  if (!out) {
    impl_->last_error = "query_raw() 的 out 是空的";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::MISUSE;
  }
  // 先给一个有效的空结果：失败时调用方拿到的永远是可以安全调用的对象。
  *out = db_detail::raw_empty_result();
  if (sql.empty()) {
    impl_->last_error = "SQL 是空的";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::NOT_CONNECTED;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::string local_err;
  const uvcpp_db_status st =
      impl_->driver->query_raw(sql, params.values(), out, &local_err);
  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    impl_->last_error = local_err;
    if (err) *err = local_err;
    impl_->log_lazy([&] {
      return std::string("query_raw failed | ") +
             uvcpp_db_status_name(st) + " | " + std::to_string(ms) + " ms | " +
             brief_sql(sql) + " | " + local_err;
    });
    return st;
  }
  if (err) err->clear();
  impl_->log_lazy([&] {
    return "query_raw ok | " + std::to_string(out->row_count()) + " 行 | " +
           std::to_string(ms) + " ms | " + brief_sql(sql) +
           (params.empty() ? "" : " | 参数 " + std::to_string(params.size()));
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::query(const std::string& sql,
                                       const uvcpp_db_params& params,
                                       uvcpp_db_table* out) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!out) {
    impl_->last_error = "query() 的 out 是空的";
    return uvcpp_db_status::MISUSE;
  }
  out->clear();
  if (sql.empty()) {
    impl_->last_error = "SQL 是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  const uvcpp_db_status st =
      impl_->driver->query(sql, params.values(), out, &err);
  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_lazy([&] {
      return std::string("query failed | ") + uvcpp_db_status_name(st) + " | " +
             std::to_string(ms) + " ms | " + brief_sql(sql) + " | " + err;
    });
    return st;
  }
  impl_->log_lazy([&] {
    return "query ok | " + std::to_string(out->row_count()) + " 行 | " +
           std::to_string(ms) + " ms | " + brief_sql(sql) +
           (params.empty() ? "" : " | 参数 " + std::to_string(params.size()));
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::query_stream(
    const std::string& sql, const uvcpp_db_params& params,
    const uvcpp_db_row_stream_callback& on_row) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (sql.empty()) {
    impl_->last_error = "SQL 是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!on_row) {
    impl_->last_error = "query_stream() 的回调是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  const uvcpp_db_status st =
      impl_->driver->query_stream(sql, params.values(), on_row, &err);
  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_lazy([&] {
      return std::string("query_stream failed | ") +
             uvcpp_db_status_name(st) + " | " + std::to_string(ms) + " ms | " +
             brief_sql(sql) + " | " + err;
    });
    return st;
  }
  impl_->log_lazy([&] {
    return "query_stream ok | " + std::to_string(ms) + " ms | " +
           brief_sql(sql) +
           (params.empty() ? "" : " | 参数 " + std::to_string(params.size()));
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::insert_stream(
    const std::string& sql, const uvcpp_db_params& params,
    size_t stream_param_index, const uvcpp_db_blob_chunk_reader& reader,
    int64_t* affected, const uvcpp_db_blob_options& options,
    std::string* err) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (err) err->clear();
  if (affected) *affected = -1;
  if (sql.empty()) {
    impl_->last_error = "insert_stream() 的 SQL 是空的";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::MISUSE;
  }
  if (!reader) {
    impl_->last_error = "insert_stream() 的块读取器是空的";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::MISUSE;
  }
  if (stream_param_index > params.size()) {
    impl_->last_error = "insert_stream() 的 stream_param_index 越界";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    if (err) *err = impl_->last_error;
    return uvcpp_db_status::NOT_CONNECTED;
  }

  uvcpp_db_blob_options opts = options;
  if (opts.chunk_size == 0) opts.chunk_size = 64 * 1024;
  std::string driver_err;
  const uvcpp_db_status st = impl_->driver->insert_stream(
      sql, params.values(), stream_param_index, reader, affected, opts,
      &driver_err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = driver_err;
    if (err) *err = driver_err;
    impl_->log_line("insert_stream failed | " +
                    std::string(uvcpp_db_status_name(st)) + " | " +
                    brief_sql(sql) + " | " + driver_err);
    return st;
  }
  impl_->log_lazy([&] {
    return "insert_stream ok | 影响 " +
           std::to_string(affected ? *affected : -1) + " 行 | " +
           brief_sql(sql);
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::read_blob(
    const std::string& table, const std::string& column, int64_t rowid,
    const uvcpp_db_blob_chunk_writer& on_chunk,
    const uvcpp_db_blob_options& options) {
  return read_blob(std::string(), table, column, rowid, on_chunk, options);
}

uvcpp_db_status uvcpp_db_client::read_blob(
    const std::string& schema, const std::string& table,
    const std::string& column, int64_t rowid,
    const uvcpp_db_blob_chunk_writer& on_chunk,
    const uvcpp_db_blob_options& options) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (table.empty() || column.empty()) {
    impl_->last_error = "read_blob() 的表名或列名是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (rowid < 0) {
    impl_->last_error = "read_blob() 的 rowid 不能是负数";
    return uvcpp_db_status::MISUSE;
  }
  if (!on_chunk) {
    impl_->last_error = "read_blob() 的块回调是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  uvcpp_db_blob_options opts = options;
  if (opts.chunk_size == 0) opts.chunk_size = 64 * 1024;
  std::string err;
  const uvcpp_db_status st = impl_->driver->read_blob(
      schema, table, column, rowid, on_chunk, opts, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("read_blob failed | " + std::string(uvcpp_db_status_name(st)) +
                    " | " + table + "." + column + " | " + err);
    return st;
  }
  impl_->log_lazy([&] {
    return "read_blob ok | " + table + "." + column + " | rowid " +
           std::to_string(rowid);
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::read_blob(
    const std::string& table, const std::string& column,
    const std::string& row_key, const uvcpp_db_blob_chunk_writer& on_chunk,
    const uvcpp_db_blob_options& options) {
  return read_blob(std::string(), table, column, row_key, on_chunk, options);
}

uvcpp_db_status uvcpp_db_client::read_blob(
    const std::string& schema, const std::string& table,
    const std::string& column, const std::string& row_key,
    const uvcpp_db_blob_chunk_writer& on_chunk,
    const uvcpp_db_blob_options& options) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (table.empty() || column.empty()) {
    impl_->last_error = "read_blob() 的表名或列名是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (row_key.empty()) {
    impl_->last_error = "read_blob() 的行键是空串";
    return uvcpp_db_status::BAD_ARG;
  }
  if (!on_chunk) {
    impl_->last_error = "read_blob() 的块回调是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  uvcpp_db_blob_options opts = options;
  if (opts.chunk_size == 0) opts.chunk_size = 64 * 1024;
  std::string err;
  const uvcpp_db_status st = impl_->driver->read_blob(
      schema, table, column, row_key, on_chunk, opts, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("read_blob failed | " + std::string(uvcpp_db_status_name(st)) +
                    " | " + table + "." + column + " | row_key " + row_key);
    return st;
  }
  impl_->log_lazy([&] {
    return "read_blob ok | " + table + "." + column + " | row_key " + row_key;
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::write_blob(
    const std::string& table, const std::string& column, int64_t rowid,
    uint64_t total_bytes, const uvcpp_db_blob_chunk_reader& reader,
    const uvcpp_db_blob_options& options) {
  return write_blob(std::string(), table, column, rowid, total_bytes, reader,
                    options);
}

uvcpp_db_status uvcpp_db_client::write_blob(
    const std::string& schema, const std::string& table,
    const std::string& column, int64_t rowid, uint64_t total_bytes,
    const uvcpp_db_blob_chunk_reader& reader,
    const uvcpp_db_blob_options& options) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (table.empty() || column.empty()) {
    impl_->last_error = "write_blob() 的表名或列名是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (rowid < 0) {
    impl_->last_error = "write_blob() 的 rowid 不能是负数";
    return uvcpp_db_status::MISUSE;
  }
  if (!reader) {
    impl_->last_error = "write_blob() 的块读取器是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  uvcpp_db_blob_options opts = options;
  if (opts.chunk_size == 0) opts.chunk_size = 64 * 1024;
  std::string err;
  const uvcpp_db_status st = impl_->driver->write_blob(
      schema, table, column, rowid, total_bytes, reader, opts, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("write_blob failed | " +
                    std::string(uvcpp_db_status_name(st)) + " | " + table + "." +
                    column + " | " + err);
    return st;
  }
  impl_->log_lazy([&] {
    return "write_blob ok | " + table + "." + column + " | rowid " +
           std::to_string(rowid) + " | " + std::to_string(total_bytes) + " B";
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::write_blob(
    const std::string& table, const std::string& column,
    const std::string& row_key, uint64_t total_bytes,
    const uvcpp_db_blob_chunk_reader& reader,
    const uvcpp_db_blob_options& options) {
  return write_blob(std::string(), table, column, row_key, total_bytes, reader,
                    options);
}

uvcpp_db_status uvcpp_db_client::write_blob(
    const std::string& schema, const std::string& table,
    const std::string& column, const std::string& row_key, uint64_t total_bytes,
    const uvcpp_db_blob_chunk_reader& reader,
    const uvcpp_db_blob_options& options) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (table.empty() || column.empty()) {
    impl_->last_error = "write_blob() 的表名或列名是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (row_key.empty()) {
    impl_->last_error = "write_blob() 的行键是空串";
    return uvcpp_db_status::BAD_ARG;
  }
  if (!reader) {
    impl_->last_error = "write_blob() 的块读取器是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  uvcpp_db_blob_options opts = options;
  if (opts.chunk_size == 0) opts.chunk_size = 64 * 1024;
  std::string err;
  const uvcpp_db_status st = impl_->driver->write_blob(
      schema, table, column, row_key, total_bytes, reader, opts, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("write_blob failed | " +
                    std::string(uvcpp_db_status_name(st)) + " | " + table + "." +
                    column + " | row_key " + row_key);
    return st;
  }
  impl_->log_lazy([&] {
    return "write_blob ok | " + table + "." + column + " | row_key " + row_key +
           " | " + std::to_string(total_bytes) + " B";
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::execute(const std::string& sql,
                                         int64_t* affected) {
  return execute(sql, uvcpp_db_params(), affected);
}

uvcpp_db_status uvcpp_db_client::execute(const std::string& sql,
                                         const uvcpp_db_params& params,
                                         int64_t* affected) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (affected) *affected = -1;
  if (sql.empty()) {
    impl_->last_error = "SQL 是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  const uvcpp_db_status st =
      impl_->driver->execute(sql, params.values(), affected, &err);
  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_lazy([&] {
      return std::string("execute failed | ") + uvcpp_db_status_name(st) +
             " | " + std::to_string(ms) + " ms | " + brief_sql(sql) + " | " +
             err;
    });
    return st;
  }
  impl_->log_lazy([&] {
    return "execute ok | 影响 " + std::to_string(affected ? *affected : -1) +
           " 行 | " + std::to_string(ms) + " ms | " + brief_sql(sql) +
           (params.empty() ? "" : " | 参数 " + std::to_string(params.size()));
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::insert(const std::string& sql,
                                        const uvcpp_db_params& params,
                                        uvcpp_db_value* new_id) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  const uvcpp_db_status st = execute(sql, params, nullptr);
  if (!uvcpp_db_ok(st)) return st;
  uvcpp_db_value id;
  last_insert_id(&id);  // 拿不到不算失败：见头文件里那段
  if (new_id) *new_id = std::move(id);
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::execute_batch(
    const std::string& sql, const std::vector<uvcpp_db_params>& rows,
    int64_t* affected, const uvcpp_db_batch_options& options) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (affected) *affected = -1;
  if (sql.empty()) {
    impl_->last_error = "SQL 是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (rows.empty()) {
    // 空批不等于失败：调用方按数据算出来的批可能正好是 0 条，而"0 条全做完了"
    // 与"0 条出错了"是两件事。不动连接、不动 `affected` 之外的任何状态。
    if (affected) *affected = 0;
    impl_->last_error.clear();
    return uvcpp_db_status::OK;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  if (options.atomic && impl_->driver->in_transaction()) {
    // 嵌套事务在 MySQL 上是静默提交外层，在 SQLite 上是报错 —— 两种都不该由
    // 这里"挑一个"替调用方决定。要么先 commit，要么传 atomic=false。
    impl_->last_error =
        "execute_batch(atomic=true) 不能在已经开着的事务里跑（各家嵌套 BEGIN "
        "的后果不一：MySQL 会静默提交外层）；先 commit/rollback，或者传 "
        "atomic=false 自己管边界";
    return uvcpp_db_status::MISUSE;
  }

  const auto t0 = std::chrono::steady_clock::now();
  uvcpp_db_status st = uvcpp_db_status::OK;
  std::string err;
  int64_t failed_index = -1;
  int64_t done = 0;
  bool began = false;

  if (options.atomic) {
    st = impl_->driver->begin(&err);
    if (!uvcpp_db_ok(st)) {
      if (affected) *affected = 0;
      impl_->last_error = "批量执行开事务失败：" + err;
      impl_->log_lazy([&] {
        return std::string("execute_batch failed | ") +
               uvcpp_db_status_name(st) + " | begin | " + err;
      });
      return st;
    }
    began = true;
  }

  const uvcpp_db_status exec_st =
      impl_->driver->execute_batch(sql, rows, &done, &failed_index, &err);

  if (!uvcpp_db_ok(exec_st) && began) {
    // 回滚的失败**不能盖掉**原来那条失败：调用方最需要知道的是"第几行为什么坏"，
    // 回滚没成功是第二件事，拼在后面。
    std::string rb_err;
    if (!uvcpp_db_ok(impl_->driver->rollback(&rb_err))) {
      err += "（且回滚失败：" + rb_err + "）";
    }
    if (affected) *affected = 0;
    done = 0;
    st = exec_st;
  } else {
    if (began) {
      std::string commit_err;
      const uvcpp_db_status cst = impl_->driver->commit(&commit_err);
      if (!uvcpp_db_ok(cst)) {
        // 提交失败时这一批的落库状态是未知的（服务端可能提交成功了，只是应答
        // 丢了）。`affected` 不敢写成 done —— 那是撒谎。
        if (affected) *affected = -1;
        impl_->last_error = "批量执行提交失败：" + commit_err;
        impl_->log_lazy([&] {
          return std::string("execute_batch failed | ") +
                 uvcpp_db_status_name(cst) + " | commit | " + commit_err;
        });
        return cst;
      }
    }
    if (affected) *affected = done;
    st = exec_st;
  }

  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    // 失败行的下标放在错误串最前面：`uvcpp_db_status` 是一个枚举，给它加字段会
    // 破坏所有已有的 `switch`，而这个模块的失败原因一向住在 `last_error()` 里。
    if (failed_index >= 0) {
      err = "[row " + std::to_string(failed_index) + "] " +
            (err.empty() ? uvcpp_db_status_name(st) : err);
    }
    impl_->last_error = err.empty() ? uvcpp_db_status_name(st) : err;
    impl_->log_lazy([&] {
      return std::string("execute_batch failed | ") +
             uvcpp_db_status_name(st) + " | " + std::to_string(ms) + " ms | " +
             std::to_string(failed_index) + "/" +
             std::to_string(rows.size()) + " 行 | " + brief_sql(sql) + " | " +
             impl_->last_error;
    });
    return st;
  }

  impl_->log_lazy([&] {
    return "execute_batch ok | " + std::to_string(rows.size()) + " 行 | 影响 " +
           std::to_string(affected ? *affected : -1) + " 行 | " +
           std::to_string(ms) + " ms | " + brief_sql(sql);
  });
  return uvcpp_db_status::OK;
}

uvcpp_db_status uvcpp_db_client::bulk_load(
    const std::string& table, const std::vector<std::string>& columns,
    const std::vector<uvcpp_db_params>& rows,
    const uvcpp_db_batch_options& options, int64_t* affected) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (affected) *affected = -1;
  if (table.empty()) {
    impl_->last_error = "bulk_load() 的表名是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (columns.empty()) {
    impl_->last_error = "bulk_load() 的列名表是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (rows.empty()) {
    // 与 `execute_batch()` 同一条：空批不是失败。
    if (affected) *affected = 0;
    impl_->last_error.clear();
    return uvcpp_db_status::OK;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  if (options.atomic && impl_->driver->in_transaction()) {
    // 与 `execute_batch()` 同一条：不在别人的事务里再开一个。
    impl_->last_error =
        "bulk_load(atomic=true) 不能在已经开着的事务里跑（各家嵌套 BEGIN 的"
        "后果不一：MySQL 会静默提交外层）；先 commit/rollback，或者传 "
        "atomic=false 自己管边界";
    return uvcpp_db_status::MISUSE;
  }

  // 列数在这里统一校验：三个后端本地拦下时的口径必须一样（`[row N]` + 一行都
  // 不发出），而不是 SQLite 那条转成"参数个数对不上"、另两家说"字段数不对"。
  for (size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].size() == columns.size()) continue;
    impl_->last_error = "[row " + std::to_string(i) + "] 第 " + std::to_string(i) +
                        " 行的字段数是 " + std::to_string(rows[i].size()) +
                        "，表 " + table + " 要 " + std::to_string(columns.size()) +
                        " 列；这一批没有发出任何导入语句";
    if (affected) *affected = 0;
    impl_->log_line("bulk_load failed | BIND_FAILED | row " +
                    std::to_string(i) + " | " + impl_->last_error);
    return uvcpp_db_status::BIND_FAILED;
  }

  const auto t0 = std::chrono::steady_clock::now();
  uvcpp_db_status st = uvcpp_db_status::OK;
  std::string err;
  int64_t failed_index = -1;
  int64_t done = 0;
  bool began = false;

  if (options.atomic) {
    st = impl_->driver->begin(&err);
    if (!uvcpp_db_ok(st)) {
      if (affected) *affected = 0;
      impl_->last_error = "批量导入开事务失败：" + err;
      impl_->log_lazy([&] {
        return std::string("bulk_load failed | ") +
               uvcpp_db_status_name(st) + " | begin | " + err;
      });
      return st;
    }
    began = true;
  }

  const uvcpp_db_status load_st = impl_->driver->bulk_load(
      table, columns, rows, &done, &failed_index, &err);

  if (!uvcpp_db_ok(load_st) && began) {
    // 回滚的失败不能盖掉原来那条失败（与 `execute_batch()` 同一条理由）。
    std::string rb_err;
    if (!uvcpp_db_ok(impl_->driver->rollback(&rb_err))) {
      err += "（且回滚失败：" + rb_err + "）";
    }
    if (affected) *affected = 0;
    done = 0;
    st = load_st;
  } else {
    if (began) {
      std::string commit_err;
      const uvcpp_db_status cst = impl_->driver->commit(&commit_err);
      if (!uvcpp_db_ok(cst)) {
        // 提交失败时这一批的落库状态未知 —— 不写 `done`（那是撒谎）。
        if (affected) *affected = -1;
        impl_->last_error = "批量导入提交失败：" + commit_err;
        impl_->log_lazy([&] {
          return std::string("bulk_load failed | ") +
                 uvcpp_db_status_name(cst) + " | commit | " + commit_err;
        });
        return cst;
      }
    }
    if (affected) *affected = done;
    st = load_st;
  }

  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    // 行号放在最前面，与 `execute_batch()` 同一条（`[row N]`，N 从 0 数）。
    // 驱动已经写进 `err` 里的行号（MySQL/PG 的服务端原话自带 `at row N` /
    // `line N`）不再重复拼 —— 但前缀那一条统一由这里加。
    if (failed_index >= 0) {
      err = "[row " + std::to_string(failed_index) + "] " +
            (err.empty() ? uvcpp_db_status_name(st) : err);
    }
    impl_->last_error = err.empty() ? uvcpp_db_status_name(st) : err;
    impl_->log_lazy([&] {
      return std::string("bulk_load failed | ") + uvcpp_db_status_name(st) +
             " | " + std::to_string(ms) + " ms | " +
             std::to_string(failed_index) + "/" + std::to_string(rows.size()) +
             " 行 | " + table + " | " + impl_->last_error;
    });
    return st;
  }

  impl_->log_lazy([&] {
    return "bulk_load ok | " + std::to_string(rows.size()) + " 行 | 影响 " +
           std::to_string(affected ? *affected : -1) + " 行 | " +
           std::to_string(ms) + " ms | " + table;
  });
  return uvcpp_db_status::OK;
}

bool uvcpp_db_client::execute_batch_async(    uvcpp_loop* loop, const std::string& sql,
    const std::vector<uvcpp_db_params>& rows,
    std::function<void(uvcpp_db_status, int64_t)> done,
    const uvcpp_db_batch_options& options) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (loop == nullptr) {
    impl_->last_error = "execute_batch_async 的 loop 是空的";
    return false;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return false;
  }
  if (impl_->async_busy) {
    impl_->last_error = "这条连接上已经有一条异步查询在飞（不能并发用一条连接）";
    return false;
  }
  if (!done) {
    impl_->last_error = "execute_batch_async 的完成回调是空的";
    return false;
  }
  impl_->async_busy = true;

  // 投递契约与 `query_async` 同一条：返回 true = `done` 必然且只会被调一次
  // （在循环线程上）；返回 false = 没投出去、回调不来。批量的活比一条查询长，
  // 但它照样只占一条池线程 —— 服务端那边的解析只做一次，省下的正是这次批量的
  // 全部意义。
  struct batch_job {
    uvcpp_db_client* self;
    std::string sql;
    std::vector<uvcpp_db_params> rows;
    uvcpp_db_batch_options options;
    std::function<void(uvcpp_db_status, int64_t)> done;
    uvcpp_db_status status = uvcpp_db_status::MISUSE;
    int64_t affected = -1;
  };

  uvcpp_work* w = nullptr;
  try {
    w = new uvcpp_work();
  } catch (...) {
    impl_->async_busy = false;
    impl_->last_error = "分配 uvcpp_work 失败";
    return false;
  }
  w->set_self_free(true);

  batch_job* job = nullptr;
  try {
    job = new batch_job();
  } catch (...) {
    w->set_self_free(false);
    delete w;
    impl_->async_busy = false;
    impl_->last_error = "分配批量执行任务失败";
    return false;
  }
  job->self = this;
  job->sql = sql;
  job->rows = rows;
  job->options = options;
  job->done = std::move(done);

  int rc = 0;
  try {
    rc = w->queue_work(
        loop,
        [job](uvcpp_work*) {
          job->status = job->self->execute_batch(job->sql, job->rows,
                                                 &job->affected, job->options);
        },
        [this, job](uvcpp_work*, int status) {
          uvcpp_db_status st = job->status;
          int64_t affected = job->affected;
          {
            std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
            impl_->async_busy = false;
            if (status != 0) {
              // 只有 `uv_cancel` 能走到这里，本方法从不取消 —— 兜底也要说清楚。
              st = uvcpp_db_status::MISUSE;
              impl_->last_error =
                  std::string("异步批量执行被 libuv 取消（status=") +
                  std::to_string(status) + "）";
              affected = -1;
            } else if (!uvcpp_db_ok(st) && !impl_->last_error.empty()) {
              // `execute_batch()` 已经把 `[row N]` 那条写进 `last_error` 了；
              // 这里不做别的事，只是让注释说清楚为什么没再拷一份。
            }
          }
          std::function<void(uvcpp_db_status, int64_t)> cb = std::move(job->done);
          delete job;
          // 回调在锁外：里面再用这条连接是合法的（那一条活已经完了）。
          cb(st, affected);
        });
  } catch (...) {
    rc = UV_EINVAL;
  }

  if (rc != 0) {
    w->set_self_free(false);
    delete w;
    delete job;
    impl_->async_busy = false;
    impl_->last_error = std::string("投递异步批量执行失败（libuv ") +
                        std::to_string(rc) + "）";
  }
  return rc == 0;
}

uvcpp_db_value uvcpp_db_client::last_insert_id() {
  uvcpp_db_value out;
  last_insert_id(&out);
  return out;
}

uvcpp_db_status uvcpp_db_client::call(const std::string& proc,
                                      const std::vector<uvcpp_db_value>& in,
                                      size_t out_count,
                                      uvcpp_db_call_result* out) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!out) {
    impl_->last_error = "call() 的 out 是空的";
    return uvcpp_db_status::MISUSE;
  }
  // 失败时调用方拿到的永远是可以安全读的对象，与 query_raw() 同一条。
  *out = uvcpp_db_call_result();
  if (proc.empty()) {
    impl_->last_error = "过程名是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }

  const auto t0 = std::chrono::steady_clock::now();
  std::string err;
  const uvcpp_db_status st =
      impl_->driver->call(proc, in, out_count, out, &err);
  const long ms = static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());

  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err.empty() ? uvcpp_db_status_name(st) : err;
    impl_->log_lazy([&] {
      return std::string("call failed | ") + uvcpp_db_status_name(st) + " | " +
             std::to_string(ms) + " ms | " + brief_sql(proc) + " | " +
             impl_->last_error;
    });
    return st;
  }
  impl_->log_lazy([&] {
    return "call ok | OUT " + std::to_string(out->out_values.size()) +
           " 个 / 结果集 " + std::to_string(out->result_sets.size()) + " 张 | " +
           std::to_string(ms) + " ms | " + brief_sql(proc) + " | 参数 " +
           std::to_string(in.size());
  });
  return uvcpp_db_status::OK;
}

bool uvcpp_db_client::supports_async_query() const {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  return impl_->driver && impl_->driver->async_query_supported();
}

bool uvcpp_db_client::query_async(
    uvcpp_loop* loop, const std::string& sql, const uvcpp_db_params& params,
    std::function<void(uvcpp_db_status, uvcpp_db_table)> done) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return false;
  }
  if (!impl_->driver->async_query_supported()) {
    impl_->last_error = "这个后端不支持异步查询";
    return false;
  }
  if (impl_->async_busy) {
    impl_->last_error = "这条连接上已经有一条异步查询在飞（不能并发用一条连接）";
    return false;
  }
  if (!done) {
    impl_->last_error = "query_async 的完成回调是空的";
    return false;
  }
  impl_->async_busy = true;

  // 门面这一层只做三件事：把 `async_busy` 复位、把错误记进 `last_error`、
  // 把用户的回调放到**锁外**调（回调里再用这条连接是合法的 —— 那时上面那条
  // 查询已经完了）。
  std::string err;
  const bool ok = impl_->driver->query_async(
      loop, sql, params.values(),
      [this, done](db_detail::uvcpp_db_async_result r) {
        uvcpp_db_status st = r.status;
        uvcpp_db_table table = std::move(r.table);
        {
          std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
          impl_->async_busy = false;
          if (!uvcpp_db_ok(st)) {
            impl_->last_error =
                r.error.empty() ? uvcpp_db_status_name(st) : r.error;
          }
        }
        done(st, std::move(table));
      },
      &err);
  if (!ok) {
    impl_->async_busy = false;
    impl_->last_error = err;
  }
  return ok;
}

bool uvcpp_db_client::query_raw_async(
    uvcpp_loop* loop, const std::string& sql, const uvcpp_db_params& params,
    std::function<void(uvcpp_db_status, const uvcpp_db_raw_result&)> done) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return false;
  }
  if (!impl_->driver->raw_async_supported()) {
    impl_->last_error = "这个后端不支持原始模式的异步查询";
    return false;
  }
  if (impl_->async_busy) {
    impl_->last_error = "这条连接上已经有一条异步查询在飞（不能并发用一条连接）";
    return false;
  }
  if (!done) {
    impl_->last_error = "query_raw_async 的完成回调是空的";
    return false;
  }
  impl_->async_busy = true;

  std::string err;
  const bool ok = impl_->driver->query_raw_async(
      loop, sql, params.values(),
      [this, done](db_detail::uvcpp_db_async_result r) {
        const uvcpp_db_status st = r.status;
        uvcpp_db_raw_result raw = std::move(r.raw);
        if (!raw.valid()) raw = db_detail::raw_empty_result();
        {
          std::lock_guard<std::recursive_mutex> lk(impl_->mutex);
          impl_->async_busy = false;
          if (!uvcpp_db_ok(st)) {
            impl_->last_error =
                r.error.empty() ? uvcpp_db_status_name(st) : r.error;
          }
        }
        // 回调里拿到的引用只在这次调用期间有效；要留到之后用就拷一份。
        done(st, raw);
      },
      &err);
  if (!ok) {
    impl_->async_busy = false;
    impl_->last_error = err;
  }
  return ok;
}

uvcpp_db_status uvcpp_db_client::last_insert_id(uvcpp_db_value* out) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (out) out->set_null();
  if (!out) {
    impl_->last_error = "last_insert_id() 的 out 是空的";
    return uvcpp_db_status::MISUSE;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->last_insert_id(out, &err);
  if (!uvcpp_db_ok(st)) impl_->last_error = err;
  return st;
}

uvcpp_db_status uvcpp_db_client::begin() {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->begin(&err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("begin failed | " + err);
  } else {
    impl_->log_line("begin ok");
  }
  return st;
}

uvcpp_db_status uvcpp_db_client::commit() {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->commit(&err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("commit failed | " + err);
  } else {
    impl_->log_line("commit ok");
  }
  return st;
}

uvcpp_db_status uvcpp_db_client::rollback() {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->rollback(&err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("rollback failed | " + err);
  } else {
    impl_->log_line("rollback ok");
  }
  return st;
}

// ---------------------------------------------------------------------------
// 保存点
// ---------------------------------------------------------------------------
//
// 三个入口先做同一件事：校验名字。**校验在拿驱动之前**，也不碰连接 —— 名字
// 不合法时一条语句都不该发出去（否则一个拼错的名字会先在后端那里变成一个
// 语法错，错误码变成 PREPARE_FAILED，调用方据此去查 SQL 而不是查自己的参数）。
//
// 校验通过之后交给驱动；驱动各自把名字拼进方言（`SAVEPOINT x` /
// `SAVE TRANSACTION x`）。不支持的后端由驱动返回 UNSUPPORTED 并写清原因。

uvcpp_db_status uvcpp_db_client::savepoint(const std::string& name) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!valid_savepoint_name(name)) {
    impl_->last_error =
        "保存点名字不合法（只允许 [A-Za-z0-9_]{1,32}）：[" + name + "]";
    return uvcpp_db_status::BAD_ARG;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->savepoint(name, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("savepoint failed | " + name + " | " + err);
  } else {
    impl_->log_line("savepoint ok | " + name);
  }
  return st;
}

uvcpp_db_status uvcpp_db_client::rollback_to(const std::string& name) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!valid_savepoint_name(name)) {
    impl_->last_error =
        "保存点名字不合法（只允许 [A-Za-z0-9_]{1,32}）：[" + name + "]";
    return uvcpp_db_status::BAD_ARG;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->rollback_to(name, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("rollback_to failed | " + name + " | " + err);
  } else {
    impl_->log_line("rollback_to ok | " + name);
  }
  return st;
}

uvcpp_db_status uvcpp_db_client::release_savepoint(const std::string& name) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!valid_savepoint_name(name)) {
    impl_->last_error =
        "保存点名字不合法（只允许 [A-Za-z0-9_]{1,32}）：[" + name + "]";
    return uvcpp_db_status::BAD_ARG;
  }
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->release_savepoint(name, &err);
  if (!uvcpp_db_ok(st)) {
    impl_->last_error = err;
    impl_->log_line("release_savepoint failed | " + name + " | " + err);
  } else {
    impl_->log_line("release_savepoint ok | " + name);
  }
  return st;
}

uvcpp_db_status uvcpp_db_client::table_names(std::vector<std::string>* out) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!out) {
    impl_->last_error = "table_names() 的 out 是空的";
    return uvcpp_db_status::MISUSE;
  }
  out->clear();
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->table_names(out, &err);
  if (!uvcpp_db_ok(st)) impl_->last_error = err;
  return st;
}

uvcpp_db_status uvcpp_db_client::table_schema(const std::string& table,
                                              uvcpp_db_table* out) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (!out) {
    impl_->last_error = "table_schema() 的 out 是空的";
    return uvcpp_db_status::MISUSE;
  }
  out->clear();
  if (!impl_->driver || !impl_->driver->is_open()) {
    impl_->last_error = "连接没打开";
    return uvcpp_db_status::NOT_CONNECTED;
  }
  std::string err;
  const uvcpp_db_status st = impl_->driver->table_schema(table, out, &err);
  if (!uvcpp_db_ok(st)) impl_->last_error = err;
  return st;
}

std::string uvcpp_db_client::escape(const std::string& text) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (impl_->driver) return impl_->driver->escape(text);
  // 没连接时的退路：单引号翻倍（SQL 标准的写法，三家都认）。MySQL 的反斜杠
  // 规则拿不到（要连接才知道 NO_BACKSLASH_ESCAPES），所以这时**不要**用它拼 SQL。
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\'') out.push_back('\'');
    out.push_back(text[i]);
  }
  return out;
}

std::string uvcpp_db_client::escape_identifier(const std::string& identifier) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  if (impl_->driver) return impl_->driver->quote_identifier(identifier);
  std::string out = "\"";
  for (size_t i = 0; i < identifier.size(); ++i) {
    if (identifier[i] == '"') out.push_back('"');
    out.push_back(identifier[i]);
  }
  out.push_back('"');
  return out;
}

void uvcpp_db_client::set_timeout_ms(int timeout_ms) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  impl_->timeout_ms = timeout_ms > 0 ? timeout_ms : 0;
  if (impl_->driver) impl_->driver->set_timeout_ms(impl_->timeout_ms);
}

int uvcpp_db_client::timeout_ms() const { return impl_->timeout_ms; }

void uvcpp_db_client::set_log(log_callback callback) {
  std::lock_guard<std::recursive_mutex> lock(impl_->mutex);
  impl_->log = std::move(callback);
}

std::unique_ptr<uvcpp_db_client> uvcpp_db_open(const std::string& url,
                                               uvcpp_db_status* status,
                                               std::string* error) {
  std::unique_ptr<uvcpp_db_client> client(new uvcpp_db_client());
  const uvcpp_db_status st = client->open(url);
  if (status) *status = st;
  if (!uvcpp_db_ok(st)) {
    // 失败时 client 会被销毁，`last_error()` 跟着没了 —— 所以这里必须把
    // 原因**取出来再走**。不给这个出口的话，调用方只能拿到一个光秃秃的
    // 返回码（`open_failed`），而"认证失败"和"库不存在"在排障时是两件事。
    if (error) *error = client->last_error();
    return nullptr;
  }
  return client;
}

std::string uvcpp_db_drivers() { return db_detail::uvcpp_db_available_drivers(); }

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE

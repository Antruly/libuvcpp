/**
 * @file src/db/uvcpp_db_sqlite.cpp
 * @brief SQLite 后端。
 * @author zhuweiye
 * @version 1.0.0
 *
 * SQLite 的整数是**有符号 64 位**：`uvcpp_db_value` 里的 `UINT64` 超出
 * `INT64_MAX` 时这里直接返回 `BIND_FAILED`，而不是截断成负数静默存进去。
 */
#include "db/uvcpp_db_driver.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE && UVCPP_DB_SQLITE_ENABLE

#include <sqlite3.h>

#include <cctype>
#include <cstring>
#include <string>
#include <vector>

#include "db/uvcpp_db_raw_internal.h"
#include "db/uvcpp_db_rich_types.h"

#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
#else
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace uvcpp {
namespace db_detail {

namespace {

/// 逐级建目录。C++11 的树（`CMAKE_CXX_STANDARD 11`），所以没有
/// `std::filesystem::create_directories` 可用；这一段就是它的手写替身。
///
/// 为什么非要建：`sqlite3_open_v2` 在父目录不存在时只报 `SQLITE_CANTOPEN`
/// （"unable to open database file"），不说少的是哪一级 —— 而 `sqlite:///tmp/a/b/c.db`
/// 这条路上最常见的原因就是目录没建。
bool make_parent_dirs(const std::string& path, std::string* err) {
  size_t cut = path.find_last_of("/\\");
  if (cut == std::string::npos || cut == 0) return true;  // 无父目录 / 根
  const std::string parent = path.substr(0, cut);

  std::string prefix;
  size_t i = 0;
  // 保留 Windows 盘符（C:\...）与 POSIX 前导 '/'。
  if (parent.size() >= 2 && parent[1] == ':') {
    prefix = parent.substr(0, 2);
    i = 2;
  } else if (parent[0] == '/') {
    prefix = "/";
    i = 1;
  }
  while (i <= parent.size()) {
    size_t slash = parent.find_first_of("/\\", i);
    const std::string component =
        parent.substr(i, slash == std::string::npos ? std::string::npos
                                                    : slash - i);
    if (!component.empty()) {
      if (!prefix.empty() && prefix[prefix.size() - 1] != '/' &&
          prefix[prefix.size() - 1] != '\\') {
        prefix.push_back('/');
      }
      prefix.append(component);
#if defined(_WIN32)
      if (!CreateDirectoryA(prefix.c_str(), nullptr)) {
        const DWORD code = GetLastError();
        if (code != ERROR_ALREADY_EXISTS) {
          *err = "建目录失败（" + std::to_string(code) + "）：" + prefix;
          return false;
        }
      }
#else
      if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
        *err = "建目录失败（" + std::string(std::strerror(errno)) +
               "）：" + prefix;
        return false;
      }
#endif
    }
    if (slash == std::string::npos) break;
    i = slash + 1;
  }
  return true;
}

/// SQLite 的 `sqlite3_column_decltype()` → 本模块的逻辑类型。只用于
/// `uvcpp_db_raw_result::column_type()` 的「这一列大概是什么」；真正的取值
/// 类型一律看**这一格**的 `sqlite3_column_type`（SQLite 是动态类型）。
///
/// 富类型在这里是**声明名约定**：SQLite 没有 json/jsonb、没有 timestamptz、
/// 没有数组，但它允许任意类型名，且这些名字的亲和性都不会把文本转成数值
/// （`JSON` / `TIMESTAMPTZ` / `INT[]` 都不含 `CHAR`/`TEXT`/`BLOB`/`REAL`/
/// `FLOA`/`DOUB`/`INT` 这些关键字里的"文本亲和"关键词 —— `INT[]` 里虽然含
/// `INT`，但值 `{1,2,3}` 本来也不是数字）。所以按声明名如实标出来。
///
/// **`DECIMAL` / `NUMERIC` 不在此列**：SQLite 没有定点类型，而 `DECIMAL` 这个
/// 声明名拿到的是 **NUMERIC 亲和性** —— 数字形态的文本会在**写入时**就被转成
/// REAL，精度已经丢了。把读回来的 REAL 标成 DECIMAL 等于替数据库撒谎。要精确
/// 的钱请把列声明成 `TEXT`（文档里就这么写）。
uvcpp_db_type type_from_decltype(const char* decl) {
  if (decl == nullptr) return uvcpp_db_type::NIL;
  std::string t(decl);
  for (size_t i = 0; i < t.size(); ++i) {
    t[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(t[i])));
  }
  // 数组必须**先于** `int` 判：`int[]` 里也含 "int"。
  if (!t.empty() && t[t.size() - 1] == ']') return uvcpp_db_type::ARRAY;
  if (t.find("json") != std::string::npos) return uvcpp_db_type::JSON;
  if (t.find("timestamptz") != std::string::npos ||
      t.find("with time zone") != std::string::npos) {
    return uvcpp_db_type::TIMESTAMP_TZ;
  }
  if (t.find("bool") != std::string::npos) return uvcpp_db_type::BOOL;
  if (t.find("int") != std::string::npos) return uvcpp_db_type::INT64;
  if (t.find("char") != std::string::npos || t.find("clob") != std::string::npos ||
      t.find("text") != std::string::npos) {
    return uvcpp_db_type::TEXT;
  }
  if (t.find("blob") != std::string::npos) return uvcpp_db_type::BLOB;
  if (t.find("real") != std::string::npos || t.find("floa") != std::string::npos ||
      t.find("doub") != std::string::npos) {
    return uvcpp_db_type::DOUBLE;
  }
  if (t.find("datetime") != std::string::npos ||
      t.find("timestamp") != std::string::npos) {
    return uvcpp_db_type::DATETIME;
  }
  if (t.find("date") != std::string::npos) return uvcpp_db_type::DATE;
  if (t.find("time") != std::string::npos) return uvcpp_db_type::TIME;
  return uvcpp_db_type::TEXT;
}

/// `sqlite3_column_type()` → 本模块的逻辑类型。
uvcpp_db_type type_from_sqlite(int tp) {
  switch (tp) {
    case SQLITE_INTEGER:
      return uvcpp_db_type::INT64;
    case SQLITE_FLOAT:
      return uvcpp_db_type::DOUBLE;
    case SQLITE_TEXT:
      return uvcpp_db_type::TEXT;
    case SQLITE_BLOB:
      return uvcpp_db_type::BLOB;
    default:
      return uvcpp_db_type::NIL;
  }
}

/// SQLite 的标识符引号是双引号（与 SQL 标准、PG 一致；MySQL 是反引号）。
std::string double_quote(const std::string& ident) {
  std::string out = "\"";
  for (size_t i = 0; i < ident.size(); ++i) {
    if (ident[i] == '"') out.push_back('"');
    out.push_back(ident[i]);
  }
  out.push_back('"');
  return out;
}

}  // namespace

class sqlite_driver : public uvcpp_db_driver {
 public:
  sqlite_driver() {}
  ~sqlite_driver() { close(); }

  const char* name() const { return "sqlite"; }
  bool is_open() const { return db_ != nullptr; }

  uvcpp_db_status open(const uvcpp_db_url& url, std::string* err) {
    close();
    const std::string path = url.database.empty() ? ":memory:" : url.database;
    if (path != ":memory:" && path.find(':') != 0) {
      if (!make_parent_dirs(path, err)) return uvcpp_db_status::OPEN_FAILED;
    }

    // FULLMUTEX：即使 `uvcpp_db_client` 那把递归锁在，也把 sqlite 自己那把
    // 打开 —— 代价是一次用不上的互斥，换来的是"哪天有人绕开 client 直接用
    // 驱动"时不会静默踩线程问题。这条连接是本库独占的，serialized 模式下
    // 也不会有别人来抢。
    const int rc = sqlite3_open_v2(
        path.c_str(), &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);
    if (rc != SQLITE_OK) {
      *err = "打开 SQLite 失败：" +
             std::string(db_ ? sqlite3_errmsg(db_) : sqlite3_errstr(rc)) +
             "（" + path + "）";
      if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
      }
      return uvcpp_db_status::OPEN_FAILED;
    }

    sqlite3_busy_timeout(db_, timeout_ms_);
    path_ = path;

    // 外键默认是**关**的（为了兼容 3.6 之前的行为）。不打开的话
    // `REFERENCES` 只是一句注释，插一条悬空外键照样成功。
    std::string pragma_err;
    if (!uvcpp_db_ok(exec_raw("PRAGMA foreign_keys = ON", &pragma_err))) {
      *err = pragma_err;
      close();
      return uvcpp_db_status::OPEN_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  void close() {
    if (db_) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    path_.clear();
    in_transaction_ = false;
  }

  uvcpp_db_status ping(std::string* err) {
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db_, "SELECT 1", -1, &stmt, nullptr);
    if (rc != SQLITE_OK) {
      *err = std::string("SQLite ping 失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    const int step = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (step != SQLITE_ROW) {
      *err = std::string("SQLite ping 失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status query(const std::string& sql,
                        const std::vector<uvcpp_db_value>& params,
                        uvcpp_db_table* out, std::string* err) {
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      *err = "query 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }

    sqlite3_stmt* stmt = nullptr;
    // SQLite 的 prepare 本来就吃 DDL，也吃多条语句（只准备第一条），
    // 所以这里**不需要** MySQL 那边那条"裸通道"。
    const int rc = sqlite3_prepare_v2(db_, sql.c_str(),
                                      static_cast<int>(sql.size()), &stmt,
                                      nullptr);
    if (rc != SQLITE_OK) {
      *err = std::string("SQLite 准备语句失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    if (!stmt) {  // 空语句 / 纯注释
      *err = "SQLite 准备出来是空语句（只有注释或空串？）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    const uvcpp_db_status bst = bind_all(stmt, params, err);
    if (!uvcpp_db_ok(bst)) {
      sqlite3_finalize(stmt);
      return bst;
    }

    // 列名在 prepare 之后就能拿（它来自语句的结果描述，不需要先取到一行）。
    // 零行的 SELECT 照样有列名 —— 那样 `to_json()` 才能给出 `[]` 而不是
    // 一个连列都没有的空壳。这一段必须放在 finalize **之前**。
    const int column_count = sqlite3_column_count(stmt);
    std::vector<std::string> names;
    names.reserve(static_cast<size_t>(column_count));
    for (int i = 0; i < column_count; ++i) {
      const char* n = sqlite3_column_name(stmt, i);
      names.push_back(n ? n : "");
    }
    out->reset_columns(std::move(names));

    int64_t rows = 0;
    for (;;) {
      const int step = sqlite3_step(stmt);
      if (step == SQLITE_ROW) {
        uvcpp_db_row& row = out->add_row();
        row.reserve(static_cast<size_t>(column_count));
        for (int i = 0; i < column_count; ++i) {
          row.push(column_value(stmt, i));
        }
        ++rows;
      } else if (step == SQLITE_DONE) {
        break;
      } else {
        *err = std::string("SQLite 取结果失败：") + sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
    }
    sqlite3_finalize(stmt);

    out->set_affected_rows(rows);
    return uvcpp_db_status::OK;
  }

  /// 原始结果。`sqlite3_prepare_v2` + 绑定 + `sqlite3_step` 逐行取，每一格
  /// **拷一次**进结果自己的连续缓冲；语句在返回之前 `finalize`，结果不借用它。
  uvcpp_db_status query_raw(const std::string& sql,
                            const std::vector<uvcpp_db_value>& params,
                            uvcpp_db_raw_result* out, std::string* err) {
    if (!db_) {
      if (out) *out = db_detail::raw_empty_result();
      if (err) *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      if (err) *err = "query_raw 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }

    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db_, sql.c_str(),
                                      static_cast<int>(sql.size()), &stmt,
                                      nullptr);
    if (rc != SQLITE_OK) {
      *err = std::string("SQLite 准备语句失败：") + sqlite3_errmsg(db_);
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::PREPARE_FAILED;
    }
    if (!stmt) {
      *err = "SQLite 准备出来是空语句（只有注释或空串？）";
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::PREPARE_FAILED;
    }
    const uvcpp_db_status bst = bind_all(stmt, params, err);
    if (!uvcpp_db_ok(bst)) {
      sqlite3_finalize(stmt);
      *out = db_detail::raw_empty_result();
      return bst;
    }

    const int n = sqlite3_column_count(stmt);
    const size_t ns = static_cast<size_t>(n);

    // 列名与声明类型要在 `sqlite3_finalize` **之前**抄下来 —— finalize 之后
    // stmt 上的一切读取都是悬空访问。
    std::vector<std::string> names(ns);
    std::vector<uvcpp_db_type> col_types(ns, uvcpp_db_type::NIL);
    std::vector<unsigned int> col_native(ns, 0u);
    std::vector<unsigned char> col_from_decl(ns, 0);
    for (size_t i = 0; i < ns; ++i) {
      const char* name = sqlite3_column_name(stmt, static_cast<int>(i));
      names[i] = name ? name : "";
      const uvcpp_db_type t =
          type_from_decltype(sqlite3_column_decltype(stmt, static_cast<int>(i)));
      if (t != uvcpp_db_type::NIL) {
        col_types[i] = t;
        col_from_decl[i] = 1;
      }
    }

    db_detail::raw_builder b;
    b.reset(ns);
    for (size_t i = 0; i < ns; ++i) {
      b.set_column(i, names[i], col_types[i], 0u, uvcpp_db_raw_format::TEXT);
    }

    size_t row = 0;
    for (;;) {
      const int step = sqlite3_step(stmt);
      if (step == SQLITE_DONE) break;
      if (step != SQLITE_ROW) {
        *err = std::string("SQLite 取结果失败：") + sqlite3_errmsg(db_);
        sqlite3_finalize(stmt);
        *out = db_detail::raw_empty_result();
        return uvcpp_db_status::EXEC_FAILED;
      }
      b.add_row();
      for (size_t si = 0; si < ns; ++si) {
        const int i = static_cast<int>(si);
        const int tp = sqlite3_column_type(stmt, i);
        const uvcpp_db_type t = type_from_sqlite(tp);
        if (col_native[si] == 0u && tp != SQLITE_NULL) {
          // The column metadata is a schema hint; keep the first concrete
          // SQLite type as the column's native type when there is no
          // declared type to report.
          col_native[si] = static_cast<unsigned int>(tp);
        }
        if (!col_from_decl[si] && col_types[si] == uvcpp_db_type::NIL &&
            tp != SQLITE_NULL) {
          // 没有声明类型（表达式列）时，用第一行能看到的实际类型给列一个
          // 大概的说明；单元格自己的 `type` 仍然逐格按 `sqlite3_column_type`
          // 报，动态类型这件事不在这里抹平。
          col_types[si] = t;
          col_native[si] = static_cast<unsigned int>(tp);
        }
        if (tp == SQLITE_NULL) {
          b.set_owned_cell(row, si, nullptr, 0, true, uvcpp_db_type::NIL,
                           static_cast<unsigned int>(tp),
                           uvcpp_db_raw_format::TEXT);
          continue;
        }
        if (tp == SQLITE_BLOB) {
          // ★ 绝不拿 `strlen` 量 BLOB —— 二进制里必然有 0。
          const void* data = sqlite3_column_blob(stmt, i);
          const int bytes = sqlite3_column_bytes(stmt, i);
          b.set_owned_cell(row, si, static_cast<const char*>(data),
                           static_cast<size_t>(bytes), false,
                           uvcpp_db_type::BLOB, static_cast<unsigned int>(tp),
                           uvcpp_db_raw_format::BINARY);
          continue;
        }
        // INTEGER / FLOAT 先给 SQLite 自己的文本形态（第一版的口径：`type`
        // 反映这一格的真实类型，字节是文本；NUMERIC 原生编码留给将来的
        // 二进制协议）。TEXT 同理。
        const unsigned char* text = sqlite3_column_text(stmt, i);
        const int bytes = sqlite3_column_bytes(stmt, i);
        b.set_owned_cell(row, si,
                         text ? reinterpret_cast<const char*>(text) : "",
                         text ? static_cast<size_t>(bytes) : 0u, false, t,
                         static_cast<unsigned int>(tp),
                         uvcpp_db_raw_format::TEXT);
      }
      ++row;
    }
    sqlite3_finalize(stmt);

    // 列类型：零行时来自声明类型；有行且没有声明类型时来自第一行。
    // 两段都在 finalize 之后，只碰我们自己的 vector。
    for (size_t i = 0; i < ns; ++i) {
      if (col_types[i] == uvcpp_db_type::NIL) col_types[i] = uvcpp_db_type::TEXT;
      b.set_column(i, names[i], col_types[i], col_native[i],
                   col_types[i] == uvcpp_db_type::BLOB
                       ? uvcpp_db_raw_format::BINARY
                       : uvcpp_db_raw_format::TEXT);
    }

    *out = b.finish();
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status execute(const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          int64_t* affected, std::string* err) {
    if (affected) *affected = -1;
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db_, sql.c_str(),
                                      static_cast<int>(sql.size()), &stmt,
                                      nullptr);
    if (rc != SQLITE_OK) {
      *err = std::string("SQLite 准备语句失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    if (!stmt) {
      *err = "SQLite 准备出来是空语句（只有注释或空串？）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    const uvcpp_db_status bst = bind_all(stmt, params, err);
    if (!uvcpp_db_ok(bst)) {
      sqlite3_finalize(stmt);
      return bst;
    }

    const int step = sqlite3_step(stmt);
    if (step != SQLITE_DONE && step != SQLITE_ROW) {
      *err = std::string("SQLite 执行失败：") + sqlite3_errmsg(db_);
      sqlite3_finalize(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    sqlite3_finalize(stmt);
    if (affected) *affected = static_cast<int64_t>(sqlite3_changes(db_));
    return uvcpp_db_status::OK;
  }

  /// 批量：`sqlite3_prepare_v2` **一次**，然后每行 `bind_all` + `sqlite3_reset` +
  /// `sqlite3_step`。`bind_all` 对每个值都用 `SQLITE_TRANSIENT`，所以绑定缓冲不必
  /// 比这一轮更长 —— 重置之后上一轮绑的东西由 sqlite 自己管。
  ///
  /// `sqlite3_step` 失败时用 `sqlite3_reset` 把语句放回可重用的状态（错误码在
  /// reset 之前取，reset 会把 `sqlite3_errmsg` 换成"not an error"）。调用方拿到
  /// 失败之后整条语句都会 `finalize`，所以这里只负责让**同一条**语句能继续用。
  uvcpp_db_status execute_batch(const std::string& sql,
                                const std::vector<uvcpp_db_params>& rows,
                                int64_t* affected, int64_t* failed_index,
                                std::string* err) {
    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db_, sql.c_str(),
                                      static_cast<int>(sql.size()), &stmt,
                                      nullptr);
    if (rc != SQLITE_OK) {
      *err = std::string("SQLite 准备语句失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    if (!stmt) {
      *err = "SQLite 准备出来是空语句（只有注释或空串？）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    struct stmt_guard {
      sqlite3_stmt* s;
      ~stmt_guard() { sqlite3_finalize(s); }
    } guard = {stmt};

    int64_t total = 0;
    // 失败时 `affected` 报的是**已经成功**那些行的和（驱动契约，见
    // `uvcpp_db_driver.h`）；成功时是整批的和。两种都走同一个出口。
    for (size_t i = 0; i < rows.size(); ++i) {
      // 占位符个数在**第一行之前**就该对上：这是用法错误，不是"第 0 行数据坏了"，
      // 所以不写 failed_index —— 调用方拿到的是"这条 SQL 和这组参数形状不配"。
      const int want = sqlite3_bind_parameter_count(stmt);
      if (static_cast<size_t>(want) != rows[i].size()) {
        *err = "参数个数对不上：SQL 里 " + std::to_string(want) +
               " 个占位符，第 " + std::to_string(i) + " 行给了 " +
               std::to_string(rows[i].size()) + " 个";
        if (affected) *affected = total;
        return uvcpp_db_status::BIND_FAILED;
      }
      const uvcpp_db_status bst = bind_all(stmt, rows[i].values(), err);
      if (!uvcpp_db_ok(bst)) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行绑定失败：" + *err;
        if (affected) *affected = total;
        return bst;
      }
      const int step = sqlite3_step(stmt);
      if (step != SQLITE_DONE && step != SQLITE_ROW) {
        const std::string why = sqlite3_errmsg(db_);
        // 先取错误串再重置：`sqlite3_reset` 会把连接上的错误状态清成
        // "not an error"，之后 `sqlite3_errmsg` 就只剩一句没用的话。
        sqlite3_reset(stmt);
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行执行失败：" + why;
        if (affected) *affected = total;
        return uvcpp_db_status::EXEC_FAILED;
      }
      total += static_cast<int64_t>(sqlite3_changes(db_));
      sqlite3_reset(stmt);
    }
    if (affected) *affected = total;
    return uvcpp_db_status::OK;
  }

  /// **分块读**。SQLite 的这条路要用 `sqlite3_blob_open()`，因为它要的是
  /// (表, 列, rowid) 四元组，而不是"一条 SELECT 的一列"。
  ///
  /// 为什么不干脆 `step` 一条 SELECT 再 `sqlite3_blob_read`：**SQLite 在
  /// `sqlite3_step()` 那一刻就把被选中的 BLOB 整块读进结果寄存器了**（本机
  /// 实测：32 MiB 的列，step 之后 VmHWM 立刻 +32 MiB，之后 `column_blob`
  /// 只是返回一个指针）。所以那条路的内存行为与 `query()` 一模一样 ——
  /// 要平就必须绕开它。
  ///
  /// 于是约定是：SQL 只定位行（`SELECT rowid FROM t WHERE …`），表/列名从
  /// `options` 里取。SQL 只 `step` 一次、只读第一列、**不碰 blob 列**，
  /// 然后 `finalize`，再用 rowid 打开一个 blob 句柄分块读。
  uvcpp_db_status query_stream(const std::string& sql,
                               const std::vector<uvcpp_db_value>& params,
                               const uvcpp_db_stream_options& options,
                               const uvcpp_db_stream_sink& sink,
                               std::string* err) {
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!sink) {
      *err = "query_stream 的 sink 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (options.table.empty() || options.column.empty()) {
      *err = "SQLite 的流式读要 options.table / options.column（sqlite3_blob_open "
             "要的是表/列/rowid，一条 SQL 给不出 rowid 又不整块物化 BLOB）；"
             "定位行的 SQL 请写成 SELECT rowid FROM t WHERE …，且恰好一行一列";
      return uvcpp_db_status::BAD_ARG;
    }
    const std::size_t chunk = options.chunk_size ? options.chunk_size : 262144u;

    sqlite3_stmt* stmt = nullptr;
    const int prc = sqlite3_prepare_v2(db_, sql.c_str(),
                                       static_cast<int>(sql.size()), &stmt,
                                       nullptr);
    if (prc != SQLITE_OK) {
      *err = std::string("SQLite 准备定位语句失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    if (!stmt) {
      *err = "SQLite 准备出来是空语句（只有注释或空串？）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    const uvcpp_db_status bst = bind_all(stmt, params, err);
    if (!uvcpp_db_ok(bst)) {
      sqlite3_finalize(stmt);
      return bst;
    }
    if (sqlite3_column_count(stmt) != 1) {
      *err = "SQLite 的流式读要求定位 SQL **只有一列**（rowid），实得 " +
             std::to_string(sqlite3_column_count(stmt)) + " 列";
      sqlite3_finalize(stmt);
      return uvcpp_db_status::MISUSE;
    }

    const int step = sqlite3_step(stmt);
    if (step != SQLITE_ROW) {
      *err = step == SQLITE_DONE
                 ? "SQLite 的流式读要求定位 SQL 恰好返回一行，实得 0 行"
                 : std::string("SQLite 取 rowid 失败：") + sqlite3_errmsg(db_);
      sqlite3_finalize(stmt);
      return step == SQLITE_DONE ? uvcpp_db_status::MISUSE
                                 : uvcpp_db_status::EXEC_FAILED;
    }
    const sqlite3_int64 rowid = sqlite3_column_int64(stmt, 0);
    // 多行同样是用法错误：一条流只发一次。这里**不**替你取第二行的 rowid，
    // 也不截断成"第一行" —— 那会让一条写错的 JOIN 静默只流一半数据。
    const int extra = sqlite3_step(stmt);
    if (extra == SQLITE_ROW) {
      *err = "SQLite 的流式读要求定位 SQL 恰好返回一行，实得不止一行";
      sqlite3_finalize(stmt);
      return uvcpp_db_status::MISUSE;
    }
    if (extra != SQLITE_DONE) {
      *err = std::string("SQLite 取 rowid 失败：") + sqlite3_errmsg(db_);
      sqlite3_finalize(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    sqlite3_finalize(stmt);

    return read_blob_chunks("main", options.table, options.column, rowid, chunk,
                            sink, err);
  }

  /// **分块写**。SQL 里的目标列必须写成 `zeroblob(:uvcpp_lob_size)`；那个
  /// **具名**参数的实参由驱动按流的**总长度**绑上（调用方给的 `?` 按原位置）。
  /// 流源先把数据收进一块连续缓冲（长度必须提前知道），再执行 SQL 让 SQLite
  /// 分配一个 N 字节的零块，最后用 `sqlite3_blob_write` 分块填。
  ///
  /// **为什么先收完**：`zeroblob(N)` 的 N 必须在 `step` 之前定下来，而流式源
  /// 只在"读到 0"时才知道结束。写侧的峰值内存因此 = 总长度（一次
  /// `std::string` 增长）。读侧才是真正平的那一半；这个不对称写在文档里。
  uvcpp_db_status write_stream(const std::string& sql,
                               const std::vector<uvcpp_db_value>& params,
                               const uvcpp_db_stream_options& options,
                               const uvcpp_db_stream_source& source,
                               std::string* err) {
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!source) {
      *err = "write_stream 的 source 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (options.table.empty() || options.column.empty()) {
      *err = "SQLite 的流式写要 options.table / options.column（分块填用的是 "
             "sqlite3_blob_write，要 表/列/rowid）；目标列在 SQL 里写成 "
             "zeroblob(:uvcpp_lob_size)";
      return uvcpp_db_status::BAD_ARG;
    }
    const std::size_t chunk = options.chunk_size ? options.chunk_size : 262144u;

    // 1. 收完流。`source` 返回 0 = 结束；返回 > chunk 是用法错误。
    std::string data;
    for (;;) {
      const std::size_t old = data.size();
      data.resize(old + chunk);
      const std::size_t got = source(&data[0] + old, chunk);
      if (got > chunk) {
        data.resize(old);
        *err = "write_stream 的 source 返回了 " + std::to_string(got) +
               " 字节，超过块大小 " + std::to_string(chunk);
        return uvcpp_db_status::BAD_ARG;
      }
      data.resize(old + got);
      if (got == 0) break;
    }

    // 2. 执行 SQL。总长度绑到**具名**占位符 `:uvcpp_lob_size`，而不是追加到
    //    参数表末尾 —— `UPDATE … SET col = zeroblob(:uvcpp_lob_size) WHERE id = ?`
    //    里 `?` 在具名参数**之后**，按位置追加会把它顶到错误的位置上。具名
    //    参数与位置参数混用时，sqlite 按名字匹配那一个，其余按出现顺序编号，
    //    所以调用方给的 `params` 顺序不变。
    sqlite3_stmt* stmt = nullptr;
    const int prc = sqlite3_prepare_v2(db_, sql.c_str(),
                                       static_cast<int>(sql.size()), &stmt,
                                       nullptr);
    if (prc != SQLITE_OK) {
      *err = std::string("SQLite 准备写入语句失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    if (!stmt) {
      *err = "SQLite 准备出来是空语句（只有注释或空串？）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    {
      struct stmt_guard {
        sqlite3_stmt* s;
        ~stmt_guard() { sqlite3_finalize(s); }
      } guard = {stmt};
      const int size_index =
          sqlite3_bind_parameter_index(stmt, ":uvcpp_lob_size");
      if (size_index == 0) {
        *err = "SQLite 的流式写要求目标列写成 zeroblob(:uvcpp_lob_size) —— "
               "这条 SQL 里没有那个具名占位符";
        return uvcpp_db_status::BAD_ARG;
      }
      const uvcpp_db_status bst =
          bind_all_seq(stmt, params, size_index,
                       static_cast<int64_t>(data.size()), err);
      if (!uvcpp_db_ok(bst)) return bst;
      const int step = sqlite3_step(stmt);
      if (step != SQLITE_DONE && step != SQLITE_ROW) {
        *err = std::string("SQLite 执行写入语句失败：") + sqlite3_errmsg(db_);
        return uvcpp_db_status::EXEC_FAILED;
      }
    }

    // 3. 目标行的 rowid：UPDATE 这类必须调用方给；INSERT 才拿得到自增值。
    //    不给又拿不到最新自增（= 这条 SQL 不是 INSERT）时报错，**不**拿上一条
    //    语句留下的 rowid 去猜 —— 那会写错行，而且不报错。
    int64_t rowid = options.rowid;
    if (rowid < 0) {
      const sqlite3_int64 last = sqlite3_last_insert_rowid(db_);
      if (last == 0) {
        *err = "SQLite 的流式写拿不到目标行：INSERT 之后没有自增 rowid，"
               "UPDATE 这类语句请在 options.rowid 里给出目标行号";
        return uvcpp_db_status::BAD_ARG;
      }
      rowid = static_cast<int64_t>(last);
    }

    return write_blob_chunks("main", options.table, options.column, rowid,
                             data, chunk, err);
  }

  uvcpp_db_status last_insert_id(uvcpp_db_value* out, std::string* err) {    if (out) out->set_null();
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // `sqlite3_last_insert_rowid` 在这条连接上还没成功插过行时返回 0。
    // 用 0 当"报不出"的标记：显式插 rowid=0 的行虽然合法，但那是把 rowid
    // 当数据用，与"自增主键"是两件事 —— 头文件里已经写明这条。
    const sqlite3_int64 id = sqlite3_last_insert_rowid(db_);
    if (id == 0) {
      *err = "这条连接还没成功 INSERT 过，拿不到自增 id";
      return uvcpp_db_status::UNSUPPORTED;
    }
    out->set_int64(static_cast<int64_t>(id));
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status begin(std::string* err) {
    const uvcpp_db_status st = exec_raw("BEGIN", err);
    if (uvcpp_db_ok(st)) in_transaction_ = true;
    return st;
  }
  uvcpp_db_status commit(std::string* err) {
    const uvcpp_db_status st = exec_raw("COMMIT", err);
    in_transaction_ = false;
    return st;
  }
  uvcpp_db_status rollback(std::string* err) {
    const uvcpp_db_status st = exec_raw("ROLLBACK", err);
    in_transaction_ = false;
    return st;
  }
  bool in_transaction() const { return in_transaction_; }

  /// **SQLite 没有存储过程。** 它只有 `CREATE PROCEDURE` 都没有的 SQL 方言
  /// （触发器与函数是另一回事），所以这里如实报 `UNSUPPORTED` —— 而不是把
  /// `CALL proc(...)` 当普通 SQL 发过去。发过去的话，SQLite 会把 `CALL` 当成
  /// 一个不存在的函数调用，报 `no such function: CALL`，那会被读成"SQL 写错了"
  /// 而不是"这个后端没有这个能力"。
  uvcpp_db_status call(const std::string& /*proc*/,
                       const std::vector<uvcpp_db_value>& /*in*/,
                       size_t /*out_count*/, uvcpp_db_call_result* out,
                       std::string* err) {
    if (out) *out = uvcpp_db_call_result();
    *err = "sqlite 后端没有存储过程，call() 不支持；要执行带返回值的 SQL 请用 "
           "query()（例如 SELECT f(...) 调用自己注册的函数）";
    return uvcpp_db_status::UNSUPPORTED;
  }

  // ---- 保存点 ----
  //
  // SQLite 的保存点语法是标准形状，但**名字要加双引号**：不加引号时以数字
  // 开头的名字会被词法分析器当数值字面量（`SAVEPOINT 1sp` 报
  // `unrecognized token: "1sp"`）。名字的字符集已由调用方限死，这里只负责
  // 拼得更稳。
  //
  // 同名重复打是**一个栈**：`ROLLBACK TO` 撤到最近打的那一个，保存点本身
  // 不消失（可以反复回滚到它）；`RELEASE` 弹掉栈顶一层。
  uvcpp_db_status savepoint(const std::string& name, std::string* err) {
    return exec_raw(("SAVEPOINT " + double_quote(name)).c_str(), err);
  }

  uvcpp_db_status rollback_to(const std::string& name, std::string* err) {
    return exec_raw(("ROLLBACK TO SAVEPOINT " + double_quote(name)).c_str(),
                    err);
  }

  uvcpp_db_status release_savepoint(const std::string& name, std::string* err) {
    return exec_raw(("RELEASE SAVEPOINT " + double_quote(name)).c_str(), err);
  }

  /// SQLite **不**把反斜杠当转义符（那是 MySQL 的规矩），所以只翻倍单引号。
  /// 多余的 `\` 处理在这里不是"更安全"，而是**改变数据**。
  std::string escape(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\'') out.push_back('\'');
      out.push_back(text[i]);
    }
    return out;
  }

  std::string quote_identifier(const std::string& ident) {
    return double_quote(ident);
  }

  uvcpp_db_status table_names(std::vector<std::string>* out, std::string* err) {
    if (!out) {
      *err = "table_names 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    out->clear();
    // 排掉 `sqlite_%`：那些是 internal schema（sqlite_sequence 之类），
    // 列出来只会让"库里有哪些表"这个问题多出几个没人建过的名字。
    uvcpp_db_table t;
    const uvcpp_db_status st = query(
        "SELECT name FROM sqlite_master WHERE type = 'table' "
        "AND name NOT LIKE 'sqlite_%' ORDER BY name",
        std::vector<uvcpp_db_value>(), &t, err);
    if (!uvcpp_db_ok(st)) return st;
    for (size_t i = 0; i < t.row_count(); ++i) {
      out->push_back(t.at(i, static_cast<size_t>(0)).to_text());
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status table_schema(const std::string& table, uvcpp_db_table* out,
                               std::string* err) {
    if (!out) {
      *err = "table_schema 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    // PRAGMA table_info 吃不了绑定参数（它不是函数调用，是语法），所以表名
    // 只能拼进去 —— 因此这里**必须**自己转义。用双引号引起来当标识符，
    // 这是 PRAGMA 认的写法。
    uvcpp_db_table raw;
    const uvcpp_db_status st =
        query("PRAGMA table_info(" + double_quote(table) + ")",
              std::vector<uvcpp_db_value>(), &raw, err);
    if (!uvcpp_db_ok(st)) return st;

    // 归一成三家的共同形状：name / type / nullable / key / default。
    // SQLite 侧「PRI」只有单列主键能报得准（复合主键每一列的 pk 都是一个
    // 序号，>0 就说明它在这条主键里）。
    out->clear();
    out->reset_columns({"name", "type", "nullable", "key", "default"});
    out->set_table_name(table);
    out->reserve_rows(raw.row_count());
    for (size_t i = 0; i < raw.row_count(); ++i) {
      const bool not_null = raw.at(i, "notnull").to_int64() != 0;
      const bool in_pk = raw.at(i, "pk").to_int64() != 0;
      uvcpp_db_row& row = out->add_row();
      row.reserve(5);  // 下面固定 5 列
      row.push(uvcpp_db_value(raw.at(i, "name").to_text()));
      row.push(uvcpp_db_value(raw.at(i, "type").to_text()));
      row.push(uvcpp_db_value(not_null ? "NO" : "YES"));
      row.push(uvcpp_db_value(in_pk ? "PRI" : ""));
      const uvcpp_db_value& dflt = raw.at(i, "dflt_value");
      row.push(dflt.is_null() ? uvcpp_db_value() : uvcpp_db_value(dflt.to_text()));
    }
    return uvcpp_db_status::OK;
  }

  void set_timeout_ms(int ms) {
    timeout_ms_ = ms > 0 ? ms : 0;
    if (db_) sqlite3_busy_timeout(db_, timeout_ms_);
  }

 private:
  /// `sqlite3_blob_open` + `sqlite3_blob_read` 的公共一段（读侧）。
  ///
  /// 空 BLOB 与 SQL NULL 的区分：`blob_open` 对 NULL 报
  /// `cannot open value of type null`，对零长度 BLOB 成功。判据是**先去问一
  /// 次列的 `typeof()`**，不靠匹配英文错误串 —— 错误文案会随 SQLite 版本与
  /// 本地化变，拿它当判据是那种"换一版库就静默走错分支"的写法。真正要开
  /// blob 之前先 `SELECT typeof(col) … WHERE rowid = ?`：
  ///
  ///   * `'null'` → 一次 `(nullptr, 0, true)` + `OK`（流式接口没有 `is_null()`
  ///     这个出口；把 NULL 变成"空"是这一路不撒谎、能给出的唯一形态）；
  ///   * 其余 → 交给 `blob_open`；**零长度 BLOB 成功打开、`blob_bytes()==0`**，
  ///     同样一次 `(nullptr, 0, true)`。
  ///
  /// 调用方要区分"NULL 还是空"就改用 `query()` —— 这一点在公开头里写明。
  uvcpp_db_status read_blob_chunks(const char* dbname, const std::string& table,
                                   const std::string& column, int64_t rowid,
                                   std::size_t chunk,
                                   const uvcpp_db_stream_sink& sink,
                                   std::string* err) {
    bool is_null = false;
    if (!column_is_null(dbname, table, column, rowid, &is_null, err)) {
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (is_null) {
      sink(nullptr, 0, true);
      return uvcpp_db_status::OK;
    }

    sqlite3_blob* blob = nullptr;
    const int rc = sqlite3_blob_open(db_, dbname, table.c_str(), column.c_str(),
                                     static_cast<sqlite3_int64>(rowid), 0,
                                     &blob);
    if (rc != SQLITE_OK) {
      *err = "SQLite 打开 blob 失败（表 " + table + "，列 " + column + "，rowid " +
             std::to_string(rowid) + "）：" + sqlite3_errmsg(db_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    struct blob_guard {
      sqlite3_blob* b;
      ~blob_guard() { sqlite3_blob_close(b); }
    } guard = {blob};

    const int total = sqlite3_blob_bytes(blob);
    if (total <= 0) {
      sink(nullptr, 0, true);
      return uvcpp_db_status::OK;
    }
    std::vector<char> buf(chunk);
    int offset = 0;
    while (offset < total) {
      const int want = (total - offset) < static_cast<int>(chunk)
                           ? (total - offset)
                           : static_cast<int>(chunk);
      const int rrc =
          sqlite3_blob_read(blob, &buf[0], want, offset);
      if (rrc != SQLITE_OK) {
        *err = "SQLite 读 blob 失败（偏移 " + std::to_string(offset) + "）：" +
               sqlite3_errmsg(db_);
        return uvcpp_db_status::EXEC_FAILED;
      }
      offset += want;
      const bool last = (offset >= total);
      sink(&buf[0], static_cast<std::size_t>(want), last);
      if (last) break;
    }
    return uvcpp_db_status::OK;
  }

  /// 那一格是不是 SQL NULL。表/列名是标识符 —— 用 `double_quote()` 加引号，
  /// **不能**走参数绑定（标识符不是值）。名字来自 `options`，已经在
  /// `query_stream()` 里验过非空；引号让"名字里有特殊字符"成为可写的形式，
  /// 但"名字是不是恶意的"仍然由调用方对着白名单把关。
  bool column_is_null(const char* dbname, const std::string& table,
                      const std::string& column, int64_t rowid, bool* out,
                      std::string* err) {
    *out = false;
    const std::string sql = "SELECT typeof(" + double_quote(column) +
                            ") FROM " + double_quote(dbname) + "." +
                            double_quote(table) + " WHERE rowid = ?";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, sql.c_str(), static_cast<int>(sql.size()), &stmt,
                           nullptr) != SQLITE_OK) {
      *err = "SQLite 检查列类型失败：" + std::string(sqlite3_errmsg(db_));
      return false;
    }
    struct stmt_guard {
      sqlite3_stmt* s;
      ~stmt_guard() { sqlite3_finalize(s); }
    } guard = {stmt};
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(rowid));
    const int step = sqlite3_step(stmt);
    if (step != SQLITE_ROW) {
      *err = "SQLite 检查列类型失败：那一行不存在（rowid " +
             std::to_string(rowid) + "）";
      return false;
    }
    const unsigned char* text = sqlite3_column_text(stmt, 0);
    *out = text != nullptr && std::strcmp(
                                 reinterpret_cast<const char*>(text), "null") == 0;
    return true;
  }

  /// `sqlite3_blob_open(..., readwrite=1)` + `sqlite3_blob_write` 的公共一段。
  /// `data` 已经在内存里（写侧的峰值代价见 `write_stream()` 的注释）。
  uvcpp_db_status write_blob_chunks(const char* dbname,
                                    const std::string& table,
                                    const std::string& column, int64_t rowid,
                                    const std::string& data, std::size_t chunk,
                                    std::string* err) {
    sqlite3_blob* blob = nullptr;
    const int rc = sqlite3_blob_open(db_, dbname, table.c_str(), column.c_str(),
                                     static_cast<sqlite3_int64>(rowid), 1,
                                     &blob);
    if (rc != SQLITE_OK) {
      *err = "SQLite 打开 blob 失败（写）：" + std::string(sqlite3_errmsg(db_));
      return uvcpp_db_status::EXEC_FAILED;
    }
    struct blob_guard {
      sqlite3_blob* b;
      ~blob_guard() { sqlite3_blob_close(b); }
    } guard = {blob};

    const int total = sqlite3_blob_bytes(blob);
    if (static_cast<std::size_t>(total) != data.size()) {
      *err = "SQLite 目标 blob 的长度与流对不上：SQL 分配了 " +
             std::to_string(total) + " 字节，流给了 " +
             std::to_string(data.size()) +
             " 字节（目标列写成 zeroblob(:uvcpp_lob_size) 了吗？UPDATE 的 rowid 对吗？）";
      return uvcpp_db_status::EXEC_FAILED;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
      const std::size_t want = (data.size() - offset) < chunk
                                   ? (data.size() - offset)
                                   : chunk;
      const int wrc = sqlite3_blob_write(blob, data.data() + offset,
                                         static_cast<int>(want),
                                         static_cast<int>(offset));
      if (wrc != SQLITE_OK) {
        *err = "SQLite 写 blob 失败（偏移 " + std::to_string(offset) + "）：" +
               sqlite3_errmsg(db_);
        return uvcpp_db_status::EXEC_FAILED;
      }
      offset += want;
    }
    return uvcpp_db_status::OK;
  }

  /// 流式写专用的绑定：`params` 按**位置**依次绑到 `?`（跳过具名占位符
  /// `:uvcpp_lob_size` 那一个），总长度绑到那个具名参数上。
  ///
  /// 为什么不用 `bind_all` 再追加一个值：`UPDATE t SET c =
  /// zeroblob(:uvcpp_lob_size) WHERE id = ?` 里位置参数 `?` 在具名参数**之后**，
  /// 而 SQLite 给 `?` 编号时会把具名参数也数进去（它占一个 index）。追加到
  /// 末尾会撞到 `?` 上、或者留下一个未绑定的具名参数（执行时报 NULL）。
  /// `sqlite3_bind_parameter_index()` 让"谁绑在哪"不依赖 SQL 文本的顺序。
  uvcpp_db_status bind_all_seq(sqlite3_stmt* stmt,
                               const std::vector<uvcpp_db_value>& params,
                               int size_index, int64_t lob_size,
                               std::string* err) {
    const int want = sqlite3_bind_parameter_count(stmt);
    // `want` 里含那个具名参数；调用方给的位置参数要比它少正好一个。
    if (static_cast<int>(params.size()) != want - 1) {
      *err = "参数个数对不上：SQL 里除了 :uvcpp_lob_size 还有 " +
             std::to_string(want - 1) + " 个占位符，传了 " +
             std::to_string(params.size()) + " 个";
      return uvcpp_db_status::BIND_FAILED;
    }
    int next = 1;
    for (size_t i = 0; i < params.size(); ++i) {
      while (next == size_index) ++next;  // 跳过具名那一个
      const uvcpp_db_status st = bind_one(stmt, next, params[i], i, err);
      if (!uvcpp_db_ok(st)) return st;
      ++next;
    }
    const int rc = sqlite3_bind_int64(stmt, size_index,
                                      static_cast<sqlite3_int64>(lob_size));
    if (rc != SQLITE_OK) {
      *err = std::string("绑定 :uvcpp_lob_size 失败：") + sqlite3_errmsg(db_);
      return uvcpp_db_status::BIND_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  /// `bind_all()` 的单值一格，抽出来给 `bind_all_seq()` 复用（索引是 sqlite
  /// 的 1-based 编号，不是 `params` 的下标 —— 所以两个都传）。
  uvcpp_db_status bind_one(sqlite3_stmt* stmt, int index,
                           const uvcpp_db_value& v, size_t param_index,
                           std::string* err) {
    int rc = SQLITE_OK;
    if (v.is_null()) {
      rc = sqlite3_bind_null(stmt, index);
    } else {
      switch (v.type()) {
        case uvcpp_db_type::INT64:
          rc = sqlite3_bind_int64(stmt, index, v.to_int64());
          break;
        case uvcpp_db_type::UINT64:
          if (v.to_uint64() > static_cast<uint64_t>(INT64_MAX)) {
            *err = "第 " + std::to_string(param_index + 1) +
                   " 个参数是无符号 64 位且超过 INT64_MAX，SQLite 存不下";
            return uvcpp_db_status::BIND_FAILED;
          }
          rc = sqlite3_bind_int64(stmt, index,
                                  static_cast<sqlite3_int64>(v.to_uint64()));
          break;
        case uvcpp_db_type::DOUBLE:
          rc = sqlite3_bind_double(stmt, index, v.to_double());
          break;
        case uvcpp_db_type::BOOL:
          rc = sqlite3_bind_int(stmt, index, v.to_bool() ? 1 : 0);
          break;
        case uvcpp_db_type::TEXT:
        case uvcpp_db_type::DATE:
        case uvcpp_db_type::TIME:
        case uvcpp_db_type::DATETIME:
        case uvcpp_db_type::DECIMAL:
        case uvcpp_db_type::TIMESTAMP_TZ:
        case uvcpp_db_type::JSON:
        case uvcpp_db_type::ARRAY:
          rc = sqlite3_bind_text(stmt, index, v.bytes().c_str(),
                                 static_cast<int>(v.bytes().size()),
                                 SQLITE_TRANSIENT);
          break;
        case uvcpp_db_type::BLOB:
          rc = sqlite3_bind_blob(
              stmt, index, v.bytes().empty() ? nullptr : v.bytes().data(),
              static_cast<int>(v.bytes().size()), SQLITE_TRANSIENT);
          break;
        default:
          rc = sqlite3_bind_null(stmt, index);
          break;
      }
    }
    if (rc != SQLITE_OK) {
      *err = "绑定第 " + std::to_string(param_index + 1) + " 个参数失败：" +
             sqlite3_errmsg(db_);
      return uvcpp_db_status::BIND_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  /// 一条语句直接丢给 sqlite3_exec。给事务三件套和 PRAGMA 用 —— 它们都是
  /// "没有结果集、没有参数"的语句，走 prepare 只是多两行。
  uvcpp_db_status exec_raw(const char* sql, std::string* err) {
    if (!db_) {
      *err = "SQLite 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    char* message = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &message);
    if (rc != SQLITE_OK) {
      *err = std::string("SQLite 执行失败：") +
             (message ? message : sqlite3_errmsg(db_));
      if (message) sqlite3_free(message);
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status bind_all(sqlite3_stmt* stmt,
                           const std::vector<uvcpp_db_value>& params,
                           std::string* err) {
    const int want = sqlite3_bind_parameter_count(stmt);
    if (static_cast<int>(params.size()) != want) {
      *err = "参数个数对不上：SQL 里 " + std::to_string(want) + " 个占位符，传了 " +
             std::to_string(params.size()) + " 个";
      return uvcpp_db_status::BIND_FAILED;
    }
    for (size_t i = 0; i < params.size(); ++i) {
      const uvcpp_db_value& v = params[i];
      const int index = static_cast<int>(i) + 1;
      int rc = SQLITE_OK;
      if (v.is_null()) {
        rc = sqlite3_bind_null(stmt, index);
      } else {
        switch (v.type()) {
          case uvcpp_db_type::INT64:
            rc = sqlite3_bind_int64(stmt, index, v.to_int64());
            break;
          case uvcpp_db_type::UINT64:
            // SQLite 的整数是**有符号** 64 位。超过 INT64_MAX 的 uint64 只能
            // 落成 REAL，会丢精度 —— 所以不静默转，直接拒。要存这么大的值
            // 就存成文本/blob。
            if (v.to_uint64() > static_cast<uint64_t>(INT64_MAX)) {
              *err = "第 " + std::to_string(i + 1) +
                     " 个参数是无符号 64 位且超过 INT64_MAX，SQLite 存不下";
              return uvcpp_db_status::BIND_FAILED;
            }
            rc = sqlite3_bind_int64(stmt, index,
                                    static_cast<sqlite3_int64>(v.to_uint64()));
            break;
          case uvcpp_db_type::DOUBLE:
            rc = sqlite3_bind_double(stmt, index, v.to_double());
            break;
          case uvcpp_db_type::BOOL:
            rc = sqlite3_bind_int(stmt, index, v.to_bool() ? 1 : 0);
            break;
          case uvcpp_db_type::TEXT:
          case uvcpp_db_type::DATE:
          case uvcpp_db_type::TIME:
          case uvcpp_db_type::DATETIME:
          case uvcpp_db_type::DECIMAL:
          case uvcpp_db_type::TIMESTAMP_TZ:
          case uvcpp_db_type::JSON:
          case uvcpp_db_type::ARRAY:
            // SQLITE_TRANSIENT：让 sqlite 自己拷一份。绑的是 `v.bytes()` 的
            // 内部缓冲，它的生命周期只到本次调用返回为止 —— 用 SQLITE_STATIC
            // 的话 sqlite3_step 时读到的就是别人的内存。
            rc = sqlite3_bind_text(stmt, index, v.bytes().c_str(),
                                   static_cast<int>(v.bytes().size()),
                                   SQLITE_TRANSIENT);
            break;
          case uvcpp_db_type::BLOB:
            rc = sqlite3_bind_blob(
                stmt, index, v.bytes().empty() ? nullptr : v.bytes().data(),
                static_cast<int>(v.bytes().size()), SQLITE_TRANSIENT);
            break;
          default:
            rc = sqlite3_bind_null(stmt, index);
            break;
        }
      }
      if (rc != SQLITE_OK) {
        *err = "绑定第 " + std::to_string(i + 1) + " 个参数失败：" +
               sqlite3_errmsg(db_);
        return uvcpp_db_status::BIND_FAILED;
      }
    }
    return uvcpp_db_status::OK;
  }

  /// 按**声明类型**取值，不是按 `sqlite3_column_text` 一律取文本。
  /// SQLite 是动态类型的：一列里这行是整数、下行是文本是合法的。声明类型
  /// （`sqlite3_column_decltype`）只能当提示，真正可信的是**这一格**的
  /// `sqlite3_column_type` —— 所以按格判断。
  ///
  /// 富类型走的是**声明名**：`DECIMAL` / `JSON` / `TIMESTAMPTZ` / `INT[]`
  /// 在 SQLite 里都是"文本存储 + 一个约定俗成的声明名"，而 SQLite 自己不知道
  /// 那些名字的含义。声明名不认时退回按格判（旧行为不变）。
  static uvcpp_db_value column_value(sqlite3_stmt* stmt, int column) {
    const char* decl = sqlite3_column_decltype(stmt, column);
    switch (type_from_decltype(decl)) {
      case uvcpp_db_type::JSON: {
        if (sqlite3_column_type(stmt, column) == SQLITE_NULL) {
          return uvcpp_db_value();
        }
        const unsigned char* text = sqlite3_column_text(stmt, column);
        const int bytes = sqlite3_column_bytes(stmt, column);
        return uvcpp_db_value::json(std::string(
            reinterpret_cast<const char*>(text), static_cast<size_t>(bytes)));
      }
      case uvcpp_db_type::TIMESTAMP_TZ: {
        if (sqlite3_column_type(stmt, column) == SQLITE_NULL) {
          return uvcpp_db_value();
        }
        const unsigned char* text = sqlite3_column_text(stmt, column);
        const int bytes = sqlite3_column_bytes(stmt, column);
        const std::string s(reinterpret_cast<const char*>(text),
                            static_cast<size_t>(bytes));
        int64_t us = 0;
        int off = 0;
        std::string canonical;
        if (parse_timestamp_tz(s, &us, &off, &canonical)) {
          return uvcpp_db_value::timestamp_tz(us, off, canonical);
        }
        // 声明了带时区、值却没有偏移：原样留着，**不猜**时刻。
        return uvcpp_db_value(s);
      }
      case uvcpp_db_type::ARRAY: {
        if (sqlite3_column_type(stmt, column) == SQLITE_NULL) {
          return uvcpp_db_value();
        }
        const unsigned char* text = sqlite3_column_text(stmt, column);
        const int bytes = sqlite3_column_bytes(stmt, column);
        const std::string s(reinterpret_cast<const char*>(text),
                            static_cast<size_t>(bytes));
        std::vector<uvcpp_db_value> items;
        if (parse_pg_int_array(s, &items)) {
          return uvcpp_db_value::array(std::move(items));
        }
        return uvcpp_db_value(s);
      }
      default:
        break;  // 其余交给按格判（下面那一整段是原来的逻辑）
    }

    switch (sqlite3_column_type(stmt, column)) {
      case SQLITE_INTEGER:
        return uvcpp_db_value(
            static_cast<int64_t>(sqlite3_column_int64(stmt, column)));
      case SQLITE_FLOAT:
        return uvcpp_db_value(sqlite3_column_double(stmt, column));
      case SQLITE_TEXT: {
        const unsigned char* text = sqlite3_column_text(stmt, column);
        const int bytes = sqlite3_column_bytes(stmt, column);
        if (!text) return uvcpp_db_value();
        return uvcpp_db_value(std::string(reinterpret_cast<const char*>(text),
                                          static_cast<size_t>(bytes)));
      }
      case SQLITE_BLOB: {
        const void* data = sqlite3_column_blob(stmt, column);
        const int bytes = sqlite3_column_bytes(stmt, column);
        if (!data) return uvcpp_db_value();
        return uvcpp_db_value::blob(data, static_cast<size_t>(bytes));
      }
      case SQLITE_NULL:
      default:
        return uvcpp_db_value();
    }
  }

  sqlite3* db_ = nullptr;
  std::string path_;
  int timeout_ms_ = 5000;
  bool in_transaction_ = false;
};

std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_sqlite() {
  return std::unique_ptr<uvcpp_db_driver>(new sqlite_driver());
}

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE && UVCPP_DB_SQLITE_ENABLE

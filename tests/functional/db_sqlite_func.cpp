/**
 * @file tests/functional/db_sqlite_func.cpp
 * @brief 数据库模块 · SQLite 后端：跑共用套件（`db_suite.h`）+ 两条 SQLite 专属判据。
 *
 * ## 为什么这一条**不带** `mysql` / `pgsql` 前缀
 *
 * `tests/functional/CMakeLists.txt` 按文件名把用例和模块开关对齐：文件名里含
 * `db` 的用例需要 `UVCPP_ENABLE_DB`。SQLite 后端只要 `libsqlite3` —— 三个平台
 * 的 runner 上都有 —— 所以它**默认就在跑**，不需要任何环境变量、不需要服务端。
 * MySQL / PostgreSQL 那两条要一个真的服务器，见各自文件开头的说明。
 *
 * ## SQLite 专属的两条（共用套件覆盖不到的地方）
 *
 *   1. **父目录会被创建。** `sqlite3_open_v2` 在父目录不存在时只给一个笼统的
 *      `SQLITE_CANTOPEN`；驱动里的 `make_parent_dirs()` 是手写的递归 mkdir
 *      （C++11 没有 `std::filesystem`）。这一条是它的见证。
 *   2. **`UINT64` 超过 `INT64_MAX` 时拒绝绑定**，而不是截断成负数存进去 ——
 *      SQLite 的整数是有符号 64 位。
 */

#include <cstdio>
#include <cstdlib>
#include <string>

#include <db/uvcpp_db.h>

#include "db_scratch.h"
#include "db_suite.h"

namespace {

using namespace uvcpp_db_test;

class sqlite_dialect : public dialect {
 public:
  const char* name() const { return "sqlite"; }

  std::string ph(size_t) const { return "?"; }

  /// SQLite 把 `$1` 当**命名**参数收下（`?` 与 `$1` 在这儿都能跑）。这是
  /// **量出来**的，不是设计 —— 见 `test_placeholder_dialect()` 与
  /// `docs/db-guide.md` §5。后果要说清楚：**只测 SQLite 发现不了占位符写错**，
  /// 同一段写死 `?` 的 SQL 在 PostgreSQL 上是 `PREPARE_FAILED`。
  bool accepts_dollar_placeholder() const { return true; }

  std::string serial_pk_type() const { return "INTEGER PRIMARY KEY AUTOINCREMENT"; }

  std::string create_types_table(const std::string& t) const {
    // `flag_val` 是 INTEGER：SQLite 没有布尔类型，0/1 就是它的布尔 ——
    // 所以共用套件里判的是 `to_bool()` 的值，不是类型标签。
    // `e_val` 特意带 `NOT NULL DEFAULT ''`：把空串折成 NULL 的实现会在这里
    // 撞上非空约束，失败得**响亮**，而不是悄悄存了个 NULL。
    return "CREATE TABLE " + t +
           " (id INTEGER PRIMARY KEY AUTOINCREMENT,"
           " i_val INTEGER, d_val REAL, s_val TEXT, b_val BLOB,"
           " n_val TEXT, e_val TEXT NOT NULL DEFAULT '', flag_val INTEGER,"
           " dt_val TEXT, dd_val TEXT, tt_val TEXT, " + decimal_column_decl() + ")";
  }

  std::string create_serial_table(const std::string& t) const {
    return "CREATE TABLE " + t + " (id " + serial_pk_type() + ", name TEXT)";
  }

  /// SQLite 没有定点类型。所以金额列建成 TEXT —— 这不是"退而求其次"，恰好就是
  /// `docs/db-guide.md` 给三家一起开的方子：要精确的钱就用 TEXT 存字符串。
  std::string decimal_column_decl() const { return "dec_val TEXT"; }

  bool has_native_temporal() const { return false; }
  bool decimal_is_native() const { return false; }
  bool enforces_foreign_keys() const { return true; }

  /// SQLite 没有存储过程；`test_call()` 会走"必须报 UNSUPPORTED"那一条分支。
  bool supports_call() const { return false; }

  /// 行级流式：`sqlite3_step` 逐行（`src/db/uvcpp_db_sqlite.cpp` 的
  /// `query_stream()`）。
  bool supports_row_stream() const { return true; }

  /// 字段级 LOB：`sqlite3_blob_open()` 的增量 I/O（同一个文件的
  /// `read_blob()` / `write_blob()`）。行必须先 `zeroblob(total)`。
  bool supports_field_lob() const { return true; }

  bool prepare_lob_row(uvcpp_db_client& db, const std::string& t, int64_t id,
                       uint64_t total, std::string* err) const {
    if (!uvcpp_db_ok(db.execute("DROP TABLE IF EXISTS " + t))) {
      *err = db.last_error();
      return false;
    }
    if (!uvcpp_db_ok(db.execute("CREATE TABLE " + t +
                                " (id INTEGER PRIMARY KEY, data BLOB)"))) {
      *err = db.last_error();
      return false;
    }
    uvcpp_db_params p;
    p.add(id).add(static_cast<int64_t>(total));
    if (!uvcpp_db_ok(db.execute("INSERT INTO " + t +
                                    " (id, data) VALUES (?, zeroblob(?))",
                                p))) {
      *err = db.last_error();
      return false;
    }
    return true;
  }
  /// SQLite 的保存点名字**大小写不敏感**（实测：`SAVEPOINT "CaseA"` 之后
  /// `ROLLBACK TO SAVEPOINT "casea"` 成功 —— 加不加引号都一样，SQLite 的
  /// 保存点名按 `sqlite3_stricmp` 比），同名重复是一个**栈**，`ROLLBACK TO`
  /// 不会消耗保存点，有 `RELEASE`。
  bool savepoint_names_case_insensitive() const { return true; }
};

/// 临时库文件**每进程一个名字**（带 pid + 序号），由 `scratch_file` 在退出时
/// 删除。固定路径会让同一个二进制并发跑的两份进程（`ctest -j`、两个构建树同时
/// 跑）落在同一张表上，症状是 `table ... already exists` / `no such table ...`。
/// 理由与实测见 `db_scratch.h`。

int failures = 0;

void check(bool cond, const std::string& what) {
  if (!cond) {
    std::cerr << "  [FAIL] " << what << std::endl;
    ++failures;
  }
}

/// 父目录不存在时也要能开起来 —— 这是 `make_parent_dirs()` 的见证。
///
/// 判据不只是"open 成功"：还要**真的在磁盘上**看到那个文件，并且再开一次
/// （第二次父目录已经在了）也成功。只判第一次成功的话，"某个中间层替我们
/// 建了目录"也能过。
///
/// 中间那几层目录也带 pid：这一条**要证的就是"驱动会替调用方建目录"**，
/// 目录名撞车的话，另一个进程先建好了，这一条就变成在测"目录已经存在"。
int test_creates_parent_dirs() {
  const std::string base =
      uvcpp_db_test::scratch_dir() + "/uvcpp-db-parentdir-test-" +
      std::to_string(static_cast<long>(uv_os_getpid())) + "/deep/deeper";
  const std::string path = base + "/nested.db";

  std::remove(path.c_str());
  std::remove((base + "/nested.db-journal").c_str());

  uvcpp::uvcpp_db_client db;
  const std::string url = "sqlite://" + path;
  const uvcpp::uvcpp_db_status st = db.open(url);
  check(uvcpp::uvcpp_db_ok(st),
        "父目录不存在时 open 要成功（" + db.last_error() + "）");
  if (!uvcpp::uvcpp_db_ok(st)) return 1;

  std::FILE* f = std::fopen(path.c_str(), "rb");
  check(f != nullptr, "数据库文件真的落在磁盘上了：" + path);
  if (f) std::fclose(f);

  db.close();
  check(uvcpp::uvcpp_db_ok(db.open(url)), "第二次 open（父目录已存在）也要成功");

  std::remove(path.c_str());

  // 驱动替我们建的那几层目录也收拾掉（只删本次 pid 那一段），临时目录里
  // 不留空树。`uv_fs_rmdir` 三个平台都有；非空就失败返回，不用管。
  const std::string root = uvcpp_db_test::scratch_dir() +
                           "/uvcpp-db-parentdir-test-" +
                           std::to_string(static_cast<long>(uv_os_getpid()));
  uv_fs_t req;
  uv_fs_rmdir(nullptr, &req, (root + "/deep/deeper").c_str(), nullptr);
  uv_fs_rmdir(nullptr, &req, (root + "/deep").c_str(), nullptr);
  uv_fs_rmdir(nullptr, &req, root.c_str(), nullptr);
  return 0;
}

/// SQLite 的整数是**有符号 64 位**：`UINT64` 超出 `INT64_MAX` 必须拒绝绑定，
/// 不能截断成负数静默存进去。
///
/// 判据是**绑定失败**且**表里没有那一行** —— 只判返回码的话，一个"先报错、
/// 再把截断值存进去"的实现也能过。
int test_uint64_overflow_rejected() {
  uvcpp::uvcpp_db_client db;
  const uvcpp_db_test::scratch_file db_file("uint64");
  const std::string url = db_file.url();
  if (!uvcpp_db_ok(db.open(url))) {
    check(false, "open 失败：" + db.last_error());
    return 1;
  }
  db.execute("DROP TABLE IF EXISTS u");
  if (!uvcpp_db_ok(db.execute("CREATE TABLE u (v INTEGER)"))) {
    check(false, "建表失败：" + db.last_error());
    return 1;
  }

  const uint64_t too_big = 18446744073709551615ull;  // UINT64_MAX
  const uvcpp::uvcpp_db_status st =
      db.execute("INSERT INTO u (v) VALUES (?)", {too_big});
  check(st == uvcpp::uvcpp_db_status::BIND_FAILED,
        std::string("UINT64_MAX 绑定必须是 BIND_FAILED，实得 ") +
            uvcpp::uvcpp_db_status_name(st));

  uvcpp::uvcpp_db_table t;
  db.query("SELECT COUNT(*) AS c FROM u", &t);
  check(t.row_count() == 1 && t.rows()[0][0].to_int64() == 0,
        "被拒绝的那一行**没有**落库（截断实现会留下一个 -1）");

  // 边界之内要照常能存。
  if (uvcpp_db_ok(db.execute("INSERT INTO u (v) VALUES (?)",
                             {static_cast<uint64_t>(9223372036854775807ull)}))) {
    uvcpp::uvcpp_db_table t2;
    db.query("SELECT v FROM u ORDER BY v DESC LIMIT 1", &t2);
    check(t2.row_count() == 1 && t2.rows()[0][0].to_int64() == 9223372036854775807ll,
          "INT64_MAX 本身要能存能取");
  } else {
    check(false, "INT64_MAX 应该能存：" + db.last_error());
  }

  db.close();
  return 0;
}

}  // namespace

int main() {
  sqlite_dialect d;
  // 共用套件那一份库。名字带 pid + 序号，且由 RAII 在退出时删除（含边车文件）。
  const uvcpp_db_test::scratch_file suite_db("suite");
  const std::string url = suite_db.url();

  int rc = run_suite(url, d);

  std::cout << "-- SQLite 专属 --" << std::endl;
  rc |= test_creates_parent_dirs();
  rc |= test_uint64_overflow_rejected();

  std::cout << (rc == 0 && failures == 0 ? "db_sqlite_func: 全部通过"
                                         : "db_sqlite_func: 有失败")
            << std::endl;
  return (rc == 0 && failures == 0) ? 0 : 1;
}

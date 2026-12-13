/**
 * @file tests/functional/db_mysql_func.cpp
 * @brief 数据库模块 · MySQL 后端：跑共用套件（`db_suite.h`）。
 *
 * ## 这一条要一个**真的 MySQL 服务端**
 *
 * 连接串从环境变量 `UVCPP_DB_TEST_MYSQL_URL` 取，例：
 *
 *     UVCPP_DB_TEST_MYSQL_URL='mysql://root:secret@127.0.0.1:3306/uvcpp_test'
 *
 * 没给 URL 时：
 *
 *   * 没设 `UVCPP_DB_TEST_REQUIRE` → 打印一行说明、**退出码 3**。ctest 那边用
 *     `SKIP_RETURN_CODE 3` 把它报成 `***Skipped`，与 `Passed` 是两个词。
 *   * 设了 `UVCPP_DB_TEST_REQUIRE=1` → **退出码 1（红）**。CI 上库都起了还
 *     跳过，说明是配置写错了，这种时候"绿"是最坏的结果。
 *
 * 退出码 3 是照本仓 gate 脚本的规矩来的：**「未判定」不是「通过」**。
 *
 * ## 这个库会被**改写**
 *
 * 套件里有 `DROP TABLE` / `CREATE TABLE`，所以 URL 必须指向一个**一次性的**
 * 库。用例自己的表名都是 `uvcpp_db_*` 前缀，但别拿生产库试。
 *
 * ## 为什么文件名里是 `db_mysql`
 *
 * `tests/functional/CMakeLists.txt` 按文件名摘用例：含 `db` 的需要 db 模块、
 * 含 `db_mysql` 的需要 MySQL 后端。后端没编进来时这个文件**根本不会被编译**
 * —— 编了的话它会去调一个不存在的后端，而"没编进来"应该表现为"用例不存在"，
 * 不是"用例失败"。
 */

#include <cstdlib>
#include <iostream>
#include <string>

#include <db/uvcpp_db.h>

#include "db_suite.h"

namespace {

using namespace uvcpp_db_test;

class mysql_dialect : public dialect {
 public:
  const char* name() const { return "mysql"; }

  std::string ph(size_t) const { return "?"; }

  std::string serial_pk_type() const { return "BIGINT AUTO_INCREMENT PRIMARY KEY"; }

  std::string create_types_table(const std::string& t) const {
    // `flag_val TINYINT(1)`：MySQL 的 `BOOL`/`BOOLEAN` 就是它的同义词，
    // 而本库把它读成**整数**（`MYSQL_TYPE_TINY`）—— 所以共用套件判的是
    // `to_bool()` 的值，不是类型标签。三家在这一点上统一不了：SQLite 连
    // 声明的地方都没有布尔，见 `docs/db-guide.md` 里那张对照表。
    //
    // `e_val` 特意带 `NOT NULL DEFAULT ''`：把空串折成 NULL 的实现会在这里
    // 撞上非空约束，失败得**响亮**。
    return "CREATE TABLE " + t +
           " (id BIGINT AUTO_INCREMENT PRIMARY KEY,"
           " i_val INT, d_val DOUBLE, s_val TEXT, b_val BLOB,"
           " n_val TEXT, e_val VARCHAR(64) NOT NULL DEFAULT '',"
           " flag_val TINYINT(1),"
           " dt_val DATETIME, dd_val DATE, tt_val TIME, " +
           decimal_column_decl() + ")";
  }

  std::string create_serial_table(const std::string& t) const {
    return "CREATE TABLE " + t + " (id " + serial_pk_type() + ", name VARCHAR(64))";
  }

  /// 原生 `DECIMAL`。本库把它读成 **double** —— 金额在这一步会丢精度，
  /// 所以 `docs/db-guide.md` 的建议是"要精确就用 TEXT 存"。这条断言就是那句话
  /// 的见证：类型确实变成 DOUBLE 了，不是"我们以为会"。
  std::string decimal_column_decl() const { return "dec_val DECIMAL(18,2)"; }

  bool decimal_is_native() const { return true; }

  /// 行级流式：`mysql_stmt_fetch` 逐行、**不** `mysql_stmt_store_result`
  /// （`src/db/uvcpp_db_mysql.cpp` 的 `query_stream()`）。
  bool supports_row_stream() const { return true; }

  /// 字段级 LOB（`read_blob` / `write_blob`）在这个后端上**没有**实现：
  /// 多块写入走 `insert_stream()` 的 `mysql_stmt_send_long_data`，不是这组 API。
  bool supports_field_lob() const { return false; }

  /// `CREATE PROCEDURE` 的**整个 CREATE** 是一条语句（`BEGIN … END` 里的分号
  /// 属于过程体，`execute()` 的 `CLIENT_MULTI_STATEMENTS` 会把它按分号切开 ——
  /// 所以这里**不写** `BEGIN … END`，用单语句体 `SET y = x * 2`。MySQL 允许
  /// 过程体是一条语句而不用 `BEGIN/END`，而这样正好绕开"客户端把过程体拆成
  /// 多条语句"的问题（那条路要么报语法错、要么只建了半截）。
  bool create_call_proc(uvcpp_db_client& db, const std::string& n) const {
    return uvcpp::uvcpp_db_ok(db.execute("CREATE PROCEDURE " + n +
                                         "(IN x INT, OUT y INT) SET y = x * 2"));
  }

  bool create_null_call_proc(uvcpp_db_client& db, const std::string& n) const {
    return uvcpp::uvcpp_db_ok(
        db.execute("CREATE PROCEDURE " + n + "(IN x INT, OUT y INT) SET y = NULL"));
  }

  bool create_date_call_proc(uvcpp_db_client& db, const std::string& n) const {
    return uvcpp::uvcpp_db_ok(
        db.execute("CREATE PROCEDURE " + n +
                   "(IN x INT, OUT d DATE) SET d = '2026-12-12'"));
  }

  void drop_call_proc(uvcpp_db_client& db, const std::string& n) const {
    db.execute("DROP PROCEDURE IF EXISTS " + n);
  }
  /// MySQL 的保存点名字**大小写不敏感**（实测 `SAVEPOINT CaseA` 之后
  /// `ROLLBACK TO SAVEPOINT casea` 成功），同名重复是**覆盖**（实测：两次
  /// `SAVEPOINT d` 之后 `RELEASE` 一次，再 `ROLLBACK TO d` 报 1305
  /// "does not exist"）。`RELEASE` 有，`ROLLBACK TO` 不消耗保存点。
  bool duplicate_savepoint_names_overwrite() const { return true; }
  bool savepoint_names_case_insensitive() const { return true; }
};

}  // namespace

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_MYSQL_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");

  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_MYSQL_URL 是空的"
                << " —— 这是失败，不是跳过（CI 上服务端应该已经起来了）"
                << std::endl;
      return 1;
    }
    std::cout << "SKIP: 没给 UVCPP_DB_TEST_MYSQL_URL，MySQL 后端这一条未判定"
              << std::endl;
    return 3;  // ctest 的 SKIP_RETURN_CODE
  }

  mysql_dialect d;

  // 先确认这个库真的带了 MySQL 后端。CMake 那边已经把"没编进来"的用例摘掉了，
  // 所以走到这里还说没有，就是配置错了 —— 报错，不跳过。
  if (uvcpp::uvcpp_db_drivers().find("mysql") == std::string::npos) {
    std::cerr << "这份构建没有 MySQL 后端（已编入：" << uvcpp::uvcpp_db_drivers()
              << "）—— 这一条用例不该被注册" << std::endl;
    return 1;
  }

  std::cout << "-- MySQL (" << url << ") --" << std::endl;
  const int suite_rc = run_suite(url, d);
  if (suite_rc != 0) return suite_rc;

  // 回归：`sslmode=disable` 必须是真的明文连接，不能只是"不要求"TLS。
  // 这条曾经在 MariaDB 头 + 运行时 MySQL 客户端的组合下静默走 TLS。
  std::string ssl_url = url;
  ssl_url += (ssl_url.find('?') == std::string::npos ? "?" : "&");
  ssl_url += "sslmode=disable";
  uvcpp::uvcpp_db_client probe;
  if (!uvcpp::uvcpp_db_ok(probe.open(ssl_url))) {
    std::cerr << "[FAIL] sslmode=disable 连接失败：" << probe.last_error()
              << std::endl;
    return 1;
  }
  uvcpp::uvcpp_db_table cipher;
  const uvcpp::uvcpp_db_status qs =
      probe.query("SHOW STATUS LIKE 'Ssl_cipher'", &cipher);
  if (!uvcpp::uvcpp_db_ok(qs) || cipher.row_count() != 1 ||
      !cipher.at(0, 1).to_text().empty()) {
    std::cerr << "[FAIL] sslmode=disable 仍在 TLS 上："
              << (uvcpp::uvcpp_db_ok(qs) && cipher.row_count() == 1
                      ? cipher.at(0, 1).to_text()
                      : probe.last_error())
              << std::endl;
    return 1;
  }
  std::cout << "[ ok ] sslmode=disable 走明文（Ssl_cipher 为空）" << std::endl;
  return 0;
}

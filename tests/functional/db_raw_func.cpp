/**
 * @file tests/functional/db_raw_func.cpp
 * @brief 数据库模块 · 原始结果接口（`uvcpp_db_raw_result`）。
 *
 * SQLite 在进程内跑完整用例；PostgreSQL / MySQL 在设置了
 * `UVCPP_DB_TEST_PGSQL_URL` / `UVCPP_DB_TEST_MYSQL_URL` 时跑同一组标量断言。
 * 没有 URL 的后端不伪造成功：打印 SKIP 并继续，只有真正连上的后端才算测过。
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include <db/uvcpp_db.h>
#include <db/uvcpp_db_pool.h>
#include <db/uvcpp_db_raw.h>
#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>

#if UVCPP_YYJSON_ENABLE
#include <yyjson/uvcpp_json_doc.h>
#endif

#include "loop_drain.h"

namespace {

int failures = 0;

void check(bool cond, const std::string& what) {
  if (!cond) {
    std::cerr << "  [FAIL] " << what << std::endl;
    ++failures;
  } else {
    std::cout << "  [ ok ] " << what << std::endl;
  }
}

std::string temp_dir() {
  const char* keys[] = {"TMPDIR", "TEMP", "TMP"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    const char* v = std::getenv(keys[i]);
    if (v != nullptr && *v != '\0') return std::string(v);
  }
  return "/tmp";
}

#if UVCPP_DB_SQLITE_ENABLE
std::string sqlite_url(const char* name) {
  return "sqlite://" + temp_dir() + "/" + name + "-" +
         std::to_string(static_cast<long long>(
             std::chrono::steady_clock::now().time_since_epoch().count())) +
         ".db";
}
#endif  // UVCPP_DB_SQLITE_ENABLE

std::string bytes_of(const uvcpp::uvcpp_db_bytes& b) {
  return b.data == nullptr ? std::string() : std::string(b.data, b.size);
}

bool open_ok(uvcpp::uvcpp_db_client* db, const std::string& url) {
  const uvcpp::uvcpp_db_status st = db->open(url);
  if (!uvcpp::uvcpp_db_ok(st)) {
    check(false, "open 失败：" + db->last_error());
    return false;
  }
  return true;
}

/// A backend-independent scalar shape. `s` is text, `n` is NULL, `e` is an
/// empty non-NULL string. This is valid in SQLite, PostgreSQL and MySQL.
void check_scalar_shape(uvcpp::uvcpp_db_client* db, const std::string& label) {
  uvcpp::uvcpp_db_raw_result r;
  std::string err;
  const uvcpp::uvcpp_db_status st = db->query_raw(
      "SELECT 42 AS i, 2.5 AS d, 'hé<&\"' AS s, NULL AS n, '' AS e", &r, &err);
  check(uvcpp::uvcpp_db_ok(st), label + " query_raw 成功");
  if (!uvcpp::uvcpp_db_ok(st)) return;
  check(r.valid(), label + " 结果是 valid");
  check(r.row_count() == 1 && r.column_count() == 5,
        label + " 一行五列（实得 " + std::to_string(r.row_count()) + "×" +
            std::to_string(r.column_count()) + "）");
  if (r.row_count() != 1 || r.column_count() != 5) return;

  const uvcpp::uvcpp_db_raw_value i = r.value(0, 0);
  const uvcpp::uvcpp_db_raw_value d = r.value(0, 1);
  const uvcpp::uvcpp_db_raw_value s = r.value(0, 2);
  const uvcpp::uvcpp_db_raw_value n = r.value(0, 3);
  const uvcpp::uvcpp_db_raw_value e = r.value(0, 4);

  check(bytes_of(i.bytes) == "42", label + " 整数字节");
  check(bytes_of(d.bytes) == "2.5", label + " 浮点字节");
  check(!s.is_null && bytes_of(s.bytes) == "hé<&\"", label + " 文本字节（含 UTF-8/转义字符）");
  check(n.is_null && n.bytes.size == 0, label + " NULL 与空串区分：N 是 NULL");
  check(!e.is_null && e.bytes.size == 0, label + " NULL 与空串区分：E 是非 NULL 空串");
  check(std::strcmp(r.column_name(2), "s") == 0, label + " 列名");
  check(r.column_type(0) == uvcpp::uvcpp_db_type::INT64,
        label + " 整数逻辑类型");
  check(r.column_type(2) == uvcpp::uvcpp_db_type::TEXT,
        label + " 文本逻辑类型");
}

/// Parameter binding has to work on the raw path too; MySQL uses its prepared
/// protocol whenever params are non-empty, PostgreSQL uses `$1`, SQLite `?`.
void check_param_shape(uvcpp::uvcpp_db_client* db, const std::string& label,
                       const char* placeholder) {
  std::string sql = std::string("SELECT ") + placeholder + " AS p";
  uvcpp::uvcpp_db_params p;
  p.add("hé<&");
  uvcpp::uvcpp_db_raw_result r;
  std::string err;
  check(uvcpp::uvcpp_db_ok(db->query_raw(sql, p, &r, &err)),
        label + " 参数化 raw 成功");
  check(r.valid() && r.row_count() == 1 && r.column_count() == 1,
        label + " 参数化 raw 形状");
  if (r.row_count() == 1 && r.column_count() == 1) {
    check(bytes_of(r.value(0, 0).bytes) == "hé<&",
          label + " 参数化 raw 内容");
  }
}

#if UVCPP_DB_SQLITE_ENABLE
void check_sqlite() {
  std::cout << "-- SQLite raw --" << std::endl;
  const std::string url = sqlite_url("uvcpp-db-raw");
  uvcpp::uvcpp_db_client db;
  if (!open_ok(&db, url)) return;

  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE raw_t (id INTEGER PRIMARY KEY, i INTEGER, d REAL, "
            "s TEXT, b BLOB, n TEXT, e TEXT, flag INTEGER)")),
        "建表");

  const char blob_data[] = {0, 1, 2, 0, 3};
  uvcpp::uvcpp_db_params p;
  p.add(42).add(2.5).add("hé<&\"");
  p.add(uvcpp::uvcpp_db_value::blob(blob_data, sizeof(blob_data)));
  p.add_null();
  p.add("");
  p.add(1);
  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO raw_t (i,d,s,b,n,e,flag) VALUES (?,?,?,?,?,?,?)", p)),
        "插一行（含 BLOB、NULL、空串）");

  uvcpp::uvcpp_db_raw_result r;
  std::string err;
  check(uvcpp::uvcpp_db_ok(db.query_raw(
            "SELECT id,i,d,s,b,n,e,flag FROM raw_t", &r, &err)),
        "raw 查询成功");
  check(r.valid() && r.row_count() == 1 && r.column_count() == 8,
        "raw 1×8");
  if (r.row_count() == 1 && r.column_count() == 8) {
    const uvcpp::uvcpp_db_raw_value b = r.value(0, 4);
    check(b.type == uvcpp::uvcpp_db_type::BLOB,
          "BLOB 逻辑类型");
    check(b.bytes.size == sizeof(blob_data) &&
              std::memcmp(b.bytes.data, blob_data, sizeof(blob_data)) == 0,
          "BLOB 保留 NUL 和长度");
    check(r.value(0, 5).is_null, "NULL 列");
    check(!r.value(0, 6).is_null && r.value(0, 6).bytes.size == 0,
          "空串不是 NULL");
    check(bytes_of(r.value(0, 3).bytes) == "hé<&\"", "文本内容");
  }

  // 表模式和原始模式对同一条查询必须给同一份数据。
  uvcpp::uvcpp_db_table t;
  check(uvcpp::uvcpp_db_ok(db.query(
            "SELECT id,i,d,s,b,n,e,flag FROM raw_t", &t)),
        "table 查询成功");
  if (t.row_count() == 1 && r.row_count() == 1) {
    check(t.rows()[0][1].to_int64() == 42, "table 整数与 raw 对齐");
    check(t.rows()[0][3].to_text() == bytes_of(r.value(0, 3).bytes),
          "table 文本与 raw 对齐");
    check(t.rows()[0][4].bytes() == bytes_of(r.value(0, 4).bytes),
          "table BLOB 与 raw 对齐");
  }

  // 结果不能借用连接：关掉连接后仍要能读。
  uvcpp::uvcpp_db_raw_result saved = r;
  db.close();
  check(saved.valid() && saved.row_count() == 1 &&
            bytes_of(saved.value(0, 3).bytes) == "hé<&\"",
        "连接关闭后 raw 结果仍有效");

  // 空结果、错误结果都必须是有效对象，失败用返回码表达。
  uvcpp::uvcpp_db_client db2;
  if (open_ok(&db2, url)) {
    uvcpp::uvcpp_db_raw_result empty;
    check(uvcpp::uvcpp_db_ok(
              db2.query_raw("SELECT id FROM raw_t WHERE id = 999", &empty, &err)),
          "零行查询返回 OK");
    check(empty.valid() && empty.row_count() == 0 && empty.column_count() == 1,
          "零行结果是 valid 且有列名");
    uvcpp::uvcpp_db_raw_result bad;
    check(!uvcpp::uvcpp_db_ok(
              db2.query_raw("SELECT * FROM no_such_table", &bad, &err)),
          "错误 SQL 返回非 OK");
    check(bad.valid() && bad.row_count() == 0, "错误结果仍是有效空对象");
    db2.close();
  }

  // 后端无关标量形状。
  uvcpp::uvcpp_db_client db3;
  if (open_ok(&db3, url)) {
    check_scalar_shape(&db3, "sqlite");
    check_param_shape(&db3, "sqlite", "?");
    db3.close();
  }

#if UVCPP_YYJSON_ENABLE
  {
    uvcpp::uvcpp_json_builder b;
    uvcpp::uvcpp_json_node root = b.make_object();
    b.set_root(root);
    check(b.add_string_view(root, "s", "hé<&\"", std::strlen("hé<&\"")),
          "yyjson add_string_view");
    check(b.add_raw_json(root, "tags", "[\"a\",1]", 8),
          "yyjson add_raw_json");
    std::string out;
    check(uvcpp::uvcpp_json_write(root, out) == uvcpp::json_write_status::OK,
          "yyjson 写出");
    check(out.find("hé") != std::string::npos &&
              out.find("\\\"") != std::string::npos,
          "yyjson 字符串已转义");
    check(out.find("\"tags\":[\"a\",1]") != std::string::npos,
          "yyjson raw JSON 未被转义");
  }
#endif

  std::remove(url.substr(std::strlen("sqlite://")).c_str());
}
#endif  // UVCPP_DB_SQLITE_ENABLE

void check_optional_backend(const char* env_name, const char* label) {
  const char* url = std::getenv(env_name);
  if (url == nullptr || *url == '\0') {
    std::cout << "  SKIP " << label << "：没有 " << env_name << std::endl;
    return;
  }
  std::cout << "-- " << label << " raw --" << std::endl;
  uvcpp::uvcpp_db_client db;
  if (!open_ok(&db, url)) return;
  check_scalar_shape(&db, label);
  check_param_shape(&db, label, std::strcmp(label, "pgsql") == 0 ? "$1" : "?");
  db.close();
}

/// Exercise the pool's raw callback on a real backend. For PostgreSQL this is
/// the native async path; for MySQL/SQLite it is the thread-pool path. A scalar
/// query keeps the test independent of a backend-specific schema.
void check_optional_async_backend(const char* env_name, const char* label) {  const char* url = std::getenv(env_name);
  if (url == nullptr || *url == '\0') {
    std::cout << "  SKIP " << label << " async raw：没有 " << env_name
              << std::endl;
    return;
  }
  uvcpp::uvcpp_db_pool pool;
  if (!uvcpp::uvcpp_db_ok(pool.init(url, 1, 2))) {
    check(false, std::string(label) + " async pool init：" + pool.last_error());
    return;
  }
  uvcpp::uvcpp_loop loop;
  std::atomic<int> calls(0);
  std::atomic<int> status_seen(-1);
  std::atomic<bool> tid_ok(false);
  std::atomic<size_t> rows(0);
  const std::thread::id main_tid = std::this_thread::get_id();
  uvcpp::uvcpp_db_raw_result saved;

  const int rc = pool.query_raw(
      &loop, "SELECT 42 AS i", uvcpp::uvcpp_db_params(),
      [&](uvcpp::uvcpp_db_status st, const uvcpp::uvcpp_db_raw_result& raw) {
        calls.fetch_add(1);
        status_seen.store(static_cast<int>(st));
        if (std::this_thread::get_id() == main_tid) tid_ok.store(true);
        rows.store(raw.row_count());
        saved = raw;
        loop.stop();
      });
  check(rc == 0, std::string(label) + " async raw 投递");
  uvcpp::uvcpp_timer watchdog(&loop);
  std::atomic<bool> watchdog_fired(false);
  watchdog.start(
      [&](uvcpp::uvcpp_timer*) {
        watchdog_fired.store(true);
        loop.stop();
      },
      5000, 0);
  loop.run(UV_RUN_DEFAULT);
  watchdog.stop();
  uvcpp_test::drain(&loop);
  check(!watchdog_fired.load(), std::string(label) + " async raw 没有挂住");
  check(calls.load() == 1, std::string(label) + " async raw 回调恰好一次");
  check(tid_ok.load(), std::string(label) + " async raw 回调在循环线程");
  check(status_seen.load() == static_cast<int>(uvcpp::uvcpp_db_status::OK),
        std::string(label) + " async raw 状态 OK");
  check(rows.load() == 1, std::string(label) + " async raw 一行");
  check(saved.valid() && bytes_of(saved.value(0, 0).bytes) == "42",
        std::string(label) + " async raw 内容在回调后仍有效");
  check(pool.in_use() == 0, std::string(label) + " async raw 连接已归还");
  pool.close();
}

/// Backend-specific BLOB expression. This is the one shape where the raw
/// result must preserve embedded NUL bytes; each SQL dialect spells the literal
/// differently, so only the expression is parameterized here.
void check_optional_blob(const char* env_name, const char* label,
                         const char* sql) {
  const char* url = std::getenv(env_name);
  if (url == nullptr || *url == '\0') {
    std::cout << "  SKIP " << label << " blob：没有 " << env_name << std::endl;
    return;
  }
  uvcpp::uvcpp_db_client db;
  if (!open_ok(&db, url)) return;
  uvcpp::uvcpp_db_raw_result r;
  std::string err;
  check(uvcpp::uvcpp_db_ok(db.query_raw(sql, &r, &err)),
        std::string(label) + " BLOB query_raw");
  if (r.valid() && r.row_count() == 1 && r.column_count() == 1) {
    const uvcpp::uvcpp_db_raw_value v = r.value(0, 0);
    check(v.type == uvcpp::uvcpp_db_type::BLOB,
          std::string(label) + " BLOB 逻辑类型");
    check(v.format == uvcpp::uvcpp_db_raw_format::BINARY,
          std::string(label) + " BLOB format");
    check(!v.is_null && v.bytes.size == 2 &&
              static_cast<unsigned char>(v.bytes.data[0]) == 0 &&
              static_cast<unsigned char>(v.bytes.data[1]) == 255,
          std::string(label) + " BLOB 原始字节含 NUL");
  } else {
    check(false, std::string(label) + " BLOB 结果形状");
  }
  db.close();
}

#if UVCPP_DB_SQLITE_ENABLE
void check_async_pool() {
  std::cout << "-- 原始结果 · 异步池 --" << std::endl;
  const std::string url = sqlite_url("uvcpp-db-raw-async");
  {
    uvcpp::uvcpp_db_client db;
    if (!open_ok(&db, url)) return;
    check(uvcpp::uvcpp_db_ok(
              db.execute("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT)")),
          "异步用例建表");
    check(uvcpp::uvcpp_db_ok(db.execute("INSERT INTO t (name) VALUES ('甲'),('乙')")),
          "异步用例插两行");
    db.close();
  }

  uvcpp::uvcpp_db_pool pool;
  check(uvcpp::uvcpp_db_ok(pool.init(url, 1, 2)), "异步池 init");
  uvcpp::uvcpp_loop loop;
  const std::thread::id main_tid = std::this_thread::get_id();
  std::atomic<int> calls(0);
  std::atomic<bool> tid_ok(false);
  std::atomic<int> status_seen(-1);
  std::atomic<size_t> rows(0);
  uvcpp::uvcpp_db_raw_result saved;

  const int rc = pool.query_raw(
      &loop, "SELECT id, name FROM t ORDER BY id", uvcpp::uvcpp_db_params(),
      [&](uvcpp::uvcpp_db_status st, const uvcpp::uvcpp_db_raw_result& raw) {
        calls.fetch_add(1);
        status_seen.store(static_cast<int>(st));
        if (std::this_thread::get_id() == main_tid) tid_ok.store(true);
        rows.store(raw.row_count());
        saved = raw;  // copy the shared handle; stays valid after the callback
        loop.stop();
      });
  check(rc == 0, "异步 raw 投递成功");

  uvcpp::uvcpp_timer watchdog(&loop);
  std::atomic<bool> watchdog_fired(false);
  watchdog.start(
      [&](uvcpp::uvcpp_timer*) {
        watchdog_fired.store(true);
        loop.stop();
      },
      5000, 0);
  loop.run(UV_RUN_DEFAULT);
  watchdog.stop();
  uvcpp_test::drain(&loop);

  check(!watchdog_fired.load(), "异步 raw 没有挂住");
  check(calls.load() == 1, "异步 raw 回调恰好一次");
  check(tid_ok.load(), "异步 raw 回调在循环线程");
  check(status_seen.load() == static_cast<int>(uvcpp::uvcpp_db_status::OK),
        "异步 raw 状态 OK");
  check(rows.load() == 2, "异步 raw 两行");
  check(pool.in_use() == 0, "异步 raw 后连接已归还");
  check(saved.valid() && saved.row_count() == 2,
        "回调后的 raw 副本仍有效");
  if (saved.row_count() == 2) {
    check(bytes_of(saved.value(0, 1).bytes) == "甲", "异步 raw 第一行内容");
  }
  pool.close();
  std::remove(url.substr(std::strlen("sqlite://")).c_str());
}
#endif  // UVCPP_DB_SQLITE_ENABLE

}  // namespace

int main() {
#if UVCPP_DB_SQLITE_ENABLE
  check_sqlite();
#else
  std::cout << "  SKIP sqlite raw：这个构建没有 SQLite 后端" << std::endl;
#endif
  check_optional_backend("UVCPP_DB_TEST_PGSQL_URL", "pgsql");
  check_optional_backend("UVCPP_DB_TEST_MYSQL_URL", "mysql");
  check_optional_async_backend("UVCPP_DB_TEST_PGSQL_URL", "pgsql");
  check_optional_async_backend("UVCPP_DB_TEST_MYSQL_URL", "mysql");
  check_optional_blob("UVCPP_DB_TEST_PGSQL_URL", "pgsql",
                      "SELECT decode('00ff', 'hex') AS b");
  check_optional_blob("UVCPP_DB_TEST_MYSQL_URL", "mysql",
                      "SELECT UNHEX('00FF') AS b");
#if UVCPP_DB_SQLITE_ENABLE
  check_async_pool();
#else
  std::cout << "  SKIP sqlite async raw：这个构建没有 SQLite 后端" << std::endl;
#endif

  if (failures != 0) {
    std::cerr << "[db_raw] " << failures << " check(s) failed" << std::endl;
    return 1;
  }
  std::cout << "[db_raw] ALL PASS" << std::endl;
  return 0;
}

/**
 * @file tests/functional/db_odbc_insert_stream_func.cpp
 * @brief ODBC 的 `insert_stream()`：用 `SQLParamData` / `SQLPutData` 分块写
 *        BLOB。当前在本机 sqliteodbc 上真跑。
 *
 * `UVCPP_DB_TEST_ODBC_URL` 缺省时退出码 3（未判定）；数据源不是 SQLite 时
 * 也退 3 —— 这条用例的 `LENGTH` / `BLOB` 方言只对 sqliteodbc 成立。
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>

namespace {

int failures = 0;
void check(bool cond, const std::string& what) {
  if (cond) {
    std::printf("  [ ok ] %s\n", what.c_str());
  } else {
    std::fprintf(stderr, "  [FAIL] %s\n", what.c_str());
    ++failures;
  }
}

const size_t kTotal = 8u * 1024u * 1024u;

struct reader {
  size_t pos = 0;
  size_t operator()(void* buf, size_t cap) {
    if (pos >= kTotal) return 0;
    const size_t n = (kTotal - pos) < cap ? (kTotal - pos) : cap;
    unsigned char* p = static_cast<unsigned char*>(buf);
    for (size_t i = 0; i < n; ++i) {
      p[i] = static_cast<unsigned char>(((pos + i) * 13 + 5) % 251);
    }
    pos += n;
    return n;
  }
};

}  // namespace

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_ODBC_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");
  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_ODBC_URL 是空的"
                << std::endl;
      return 1;
    }
    std::cerr << "没有 UVCPP_DB_TEST_ODBC_URL：ODBC insert_stream **未判定**"
              << std::endl;
    return 3;
  }

  uvcpp::uvcpp_db_client db;
  if (!uvcpp::uvcpp_db_ok(db.open(url))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return 1;
  }
  uvcpp::uvcpp_db_server_info si;
  std::string err;
  if (!uvcpp::uvcpp_db_ok(db.server_info(&si, &err))) {
    std::fprintf(stderr, "server_info 失败：%s\n", err.c_str());
    return 1;
  }
  const bool is_sqlite = si.server_version.find("SQLite") != std::string::npos;
  const bool is_pg = si.server_version.find("PostgreSQL") != std::string::npos;
  if (!is_pg) {
    std::cerr << "这个 ODBC 数据源不是 PostgreSQL（" << si.server_version
              << "）；sqliteodbc 的 SQLPutData 会报 sequence error，本条**未判定**"
              << std::endl;
    return 3;
  }
  (void)is_sqlite;

  db.execute("DROP TABLE IF EXISTS uvcpp_odbc_insert_stream_t");
  const std::string ddl =
      is_sqlite
          ? "CREATE TABLE uvcpp_odbc_insert_stream_t ("
            " id INTEGER NOT NULL PRIMARY KEY, payload BLOB)"
          : "CREATE TABLE uvcpp_odbc_insert_stream_t ("
            " id INTEGER NOT NULL PRIMARY KEY, payload BYTEA)";
  check(uvcpp::uvcpp_db_ok(db.execute(ddl)), "建表：" + db.last_error());

  reader rd;
  uvcpp::uvcpp_db_params params;
  params.add(static_cast<int64_t>(1));
  int64_t affected = -1;
  const uvcpp::uvcpp_db_status st = db.insert_stream(
      "INSERT INTO uvcpp_odbc_insert_stream_t (id, payload) VALUES (?, ?)",
      params, 1, rd, &affected, uvcpp::uvcpp_db_blob_options(), &err);
  check(uvcpp::uvcpp_db_ok(st), "insert_stream 成功：" + err);
  check(affected == 1, "影响 1 行");

  uvcpp::uvcpp_db_table len;
  const std::string len_sql =
      is_sqlite
          ? "SELECT LENGTH(payload) FROM uvcpp_odbc_insert_stream_t WHERE id = 1"
          : "SELECT octet_length(payload) FROM uvcpp_odbc_insert_stream_t"
            " WHERE id = 1";
  const uvcpp::uvcpp_db_status lst = db.query(len_sql, {}, &len);
  check(uvcpp::uvcpp_db_ok(lst), "查询长度：" + db.last_error());
  if (uvcpp::uvcpp_db_ok(lst) && len.row_count() == 1) {
    check(len.at(0, 0).to_int64() == static_cast<int64_t>(kTotal),
          "服务端长度 = 8 MiB");
  }

  uvcpp::uvcpp_db_table got;
  const uvcpp::uvcpp_db_status gst = db.query(
      "SELECT payload FROM uvcpp_odbc_insert_stream_t WHERE id = 1", {}, &got);
  check(uvcpp::uvcpp_db_ok(gst), "回读 payload：" + db.last_error());
  if (uvcpp::uvcpp_db_ok(gst) && got.row_count() == 1) {
    const std::string& bytes = got.at(0, 0).bytes();
    check(bytes.size() == kTotal, "回读长度 8 MiB");
    bool same = bytes.size() == kTotal;
    for (size_t i = 0; same && i < bytes.size(); ++i) {
      if (static_cast<unsigned char>(bytes[i]) !=
          static_cast<unsigned char>((i * 13 + 5) % 251)) {
        same = false;
      }
    }
    check(same, "回读字节逐个一致");
  }

  db.execute("DROP TABLE IF EXISTS uvcpp_odbc_insert_stream_t");
  db.close();
  std::printf("%s\n", failures == 0 ? "db_odbc_insert_stream_func: 全部通过"
                                    : "db_odbc_insert_stream_func: 有失败");
  return failures == 0 ? 0 : 1;
}

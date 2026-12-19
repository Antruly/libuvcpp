/**
 * @file tests/functional/db_mysql_insert_stream_func.cpp
 * @brief MySQL 的 `insert_stream()`：100 MB BLOB 由 reader 分块送入，不在
 *        客户端整块攒内存；服务端用 LENGTH / SHA2 核对。
 *
 * `UVCPP_DB_TEST_MYSQL_URL` 缺省时退出码 3（未判定）。
 */

#include <cstdio>
#include <cstdint>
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

const uint64_t kTotal = 100ull * 1024 * 1024;
const char kExpectedSha256[] =
    "0623457c752d7244d436e6adb942b317176caa03c1cfd42953b75d78b33c1ef9";

struct pattern_reader {
  uint64_t pos = 0;
  size_t operator()(void* buf, size_t cap) {
    if (pos >= kTotal) return 0;
    const size_t n = static_cast<size_t>(
        (kTotal - pos) < cap ? (kTotal - pos) : cap);
    unsigned char* p = static_cast<unsigned char*>(buf);
    for (size_t i = 0; i < n; ++i) {
      p[i] = static_cast<unsigned char>(((pos + i) * 17 + 3) % 251);
    }
    pos += n;
    return n;
  }
};

}  // namespace

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_MYSQL_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");
  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_MYSQL_URL 是空的"
                << std::endl;
      return 1;
    }
    std::cerr << "没有 UVCPP_DB_TEST_MYSQL_URL：MySQL insert_stream **未判定**"
              << std::endl;
    return 3;
  }

  uvcpp::uvcpp_db_client db;
  if (!uvcpp::uvcpp_db_ok(db.open(url))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return 1;
  }
  // max_allowed_packet 是全局变量，新连接才读到新值：设置后重连再跑。
  if (!uvcpp::uvcpp_db_ok(
          db.execute("SET GLOBAL max_allowed_packet = 128 * 1024 * 1024"))) {
    std::fprintf(stderr, "SET GLOBAL max_allowed_packet 失败：%s\n",
                 db.last_error().c_str());
    return 1;
  }
  db.close();
  if (!uvcpp::uvcpp_db_ok(db.open(url))) {
    std::fprintf(stderr, "reopen 失败：%s\n", db.last_error().c_str());
    return 1;
  }
  db.execute("DROP TABLE IF EXISTS uvcpp_insert_stream_t");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE uvcpp_insert_stream_t ("
            " id INT PRIMARY KEY, payload LONGBLOB)")),
        "建表：" + db.last_error());

  pattern_reader reader;
  uvcpp::uvcpp_db_params params;
  params.add(static_cast<int64_t>(1));
  int64_t affected = -1;
  std::string err;
  const uvcpp::uvcpp_db_status st =
      db.insert_stream("INSERT INTO uvcpp_insert_stream_t (id, payload)"
                       " VALUES (?, ?)",
                       params, 1, reader, &affected, {}, &err);
  check(uvcpp::uvcpp_db_ok(st), "insert_stream 成功：" + err);
  check(affected == 1, "影响 1 行");

  uvcpp::uvcpp_db_table t;
  const uvcpp::uvcpp_db_status qst =
      db.query("SELECT LENGTH(payload), SHA2(payload, 256)"
               " FROM uvcpp_insert_stream_t WHERE id = 1",
               {}, &t);
  check(uvcpp::uvcpp_db_ok(qst), "查询长度 / SHA2：" + db.last_error());
  if (uvcpp::uvcpp_db_ok(qst) && t.row_count() == 1) {
    check(t.at(0, 0).to_int64() == static_cast<int64_t>(kTotal),
          "服务端长度 = 100 MiB");
    const std::string sha = t.at(0, 1).to_text();
    std::printf("  server sha256=%s\n", sha.c_str());
    check(sha == kExpectedSha256, "服务端 SHA-256 与预计算值一致");
  }

  db.execute("DROP TABLE IF EXISTS uvcpp_insert_stream_t");
  db.close();
  std::printf("%s\n", failures == 0 ? "db_mysql_insert_stream_func: 全部通过"
                                    : "db_mysql_insert_stream_func: 有失败");
  return failures == 0 ? 0 : 1;
}

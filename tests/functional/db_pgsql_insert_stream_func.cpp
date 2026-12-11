/**
 * @file tests/functional/db_pgsql_insert_stream_func.cpp
 * @brief PostgreSQL 原生驱动这一版没有 `insert_stream()`：必须返回
 *        `UNSUPPORTED`，且不先调用 reader。ODBC 的 PostgreSQL 走另一条路
 *        （`db_odbc_insert_stream_func`）。
 */

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include <db/uvcpp_db.h>

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_PGSQL_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");
  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_PGSQL_URL 是空的"
                << std::endl;
      return 1;
    }
    std::cerr << "没有 UVCPP_DB_TEST_PGSQL_URL：PostgreSQL insert_stream **未判定**"
              << std::endl;
    return 3;
  }

  uvcpp::uvcpp_db_client db;
  if (!uvcpp::uvcpp_db_ok(db.open(url))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return 1;
  }
  size_t calls = 0;
  std::string err;
  uvcpp::uvcpp_db_params params;
  params.add(static_cast<int64_t>(1));
  const uvcpp::uvcpp_db_status st = db.insert_stream(
      "INSERT INTO no_such_table (id, b) VALUES ($1, $2)", params, 1,
      [&](void*, size_t) -> size_t {
        ++calls;
        return 0;
      },
      nullptr, uvcpp::uvcpp_db_blob_options(), &err);
  if (st != uvcpp::uvcpp_db_status::UNSUPPORTED) {
    std::fprintf(stderr, "[FAIL] PG insert_stream 应为 UNSUPPORTED，实得 %s\n",
                 uvcpp::uvcpp_db_status_name(st));
    return 1;
  }
  if (err.empty()) {
    std::fprintf(stderr, "[FAIL] UNSUPPORTED 必须带原因\n");
    return 1;
  }
  if (calls != 0) {
    std::fprintf(stderr, "[FAIL] 不支持的后端不应调用 reader（实调 %zu 次）\n",
                 calls);
    return 1;
  }
  std::printf("db_pgsql_insert_stream_func: 全部通过（%s）\n", err.c_str());
  return 0;
}

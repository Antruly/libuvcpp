/**
 * @file tests/functional/db_pgsql_stream_func.cpp
 * @brief PostgreSQL 的逐行流式查询（`query_stream`）。
 *
 * 连接串从 `UVCPP_DB_TEST_PGSQL_URL` 取；没给时退出码 3（未判定），设了
 * `UVCPP_DB_TEST_REQUIRE` 时退出码 1。只建/删 `uvcpp_stream_pg_t`。
 *
 * 本机没有 PostgreSQL 服务端，所以这份用例只做到**编译验证**；真库行为
 * 交给 uvdbview 的宿主。
 */

#include <cstdio>
#include <cstdlib>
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

int64_t scalar_int(uvcpp::uvcpp_db_client& db, const std::string& sql) {
  uvcpp::uvcpp_db_table t;
  if (!uvcpp::uvcpp_db_ok(db.query(sql, &t)) || t.row_count() == 0) return -1;
  return t.at(0, static_cast<size_t>(0)).to_int64();
}

}  // namespace

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_PGSQL_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");
  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_PGSQL_URL 是空的"
                << std::endl;
      return 1;
    }
    std::cerr << "没有 UVCPP_DB_TEST_PGSQL_URL：PostgreSQL 流式查询**未判定**"
              << std::endl;
    return 3;
  }

  uvcpp::uvcpp_db_client db;
  if (!uvcpp::uvcpp_db_ok(db.open(url))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return 1;
  }

  const std::string table = "uvcpp_stream_pg_t";
  db.execute("DROP TABLE IF EXISTS " + table);
  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE " + table +
            " (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)")),
        "建表：" + db.last_error());
  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO " + table +
            " SELECT g, 'v' || g, g FROM generate_series(1, 1000) AS g")),
        "插入 1000 行：" + db.last_error());
  check(scalar_int(db, "SELECT COUNT(*) FROM " + table) == 1000,
        "表里 1000 行");

  int64_t rows = 0;
  int64_t sum = 0;
  bool cols_ok = false;
  const uvcpp::uvcpp_db_status st = db.query_stream(
      "SELECT id, name, n FROM " + table + " ORDER BY id",
      uvcpp::uvcpp_db_params(),
      [&](const std::vector<std::string>& columns,
          const uvcpp::uvcpp_db_row& row) {
        if (!cols_ok) {
          cols_ok = columns.size() == 3 && columns[0] == "id" &&
                    columns[1] == "name" && columns[2] == "n";
        }
        ++rows;
        sum += row[0].to_int64();
        return true;
      });
  check(uvcpp::uvcpp_db_ok(st), "query_stream 返回 OK：" + db.last_error());
  check(rows == 1000, "回调收到 1000 行，实得 " + std::to_string(rows));
  check(sum == 500500, "id 求和 500500，实得 " + std::to_string(sum));
  check(cols_ok, "列名顺序正确");

  int64_t early = 0;
  check(uvcpp::uvcpp_db_ok(db.query_stream(
            "SELECT id FROM " + table + " ORDER BY id",
            uvcpp::uvcpp_db_params(),
            [&](const std::vector<std::string>&, const uvcpp::uvcpp_db_row&) {
              ++early;
              return early < 10;
            })),
        "提前停止返回 OK：" + db.last_error());
  check(early == 10, "提前停止只回调 10 行，实得 " + std::to_string(early));

  uvcpp::uvcpp_db_table one;
  check(uvcpp::uvcpp_db_ok(db.query("SELECT 1", &one)) &&
            one.at(0, 0).to_int64() == 1,
        "提前停止后同一连接还能 SELECT 1");

  db.execute("DROP TABLE IF EXISTS " + table);
  db.close();

  std::printf("%s\n", failures == 0 ? "db_pgsql_stream_func: 全部通过"
                                    : "db_pgsql_stream_func: 有失败");
  return failures == 0 ? 0 : 1;
}

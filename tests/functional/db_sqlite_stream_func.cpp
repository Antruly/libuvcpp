/**
 * @file tests/functional/db_sqlite_stream_func.cpp
 * @brief SQLite 的逐行流式查询用例（`query_stream`）。
 *
 * 这一版只验证**行级**流式：总行数不进 `uvcpp_db_table`，回调收一行处理
 * 一行；单行里的大字段仍是完整的 `uvcpp_db_value`，按块读 LOB 是后续阶段。
 */

#include <cstdio>
#include <cstdlib>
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

std::string temp_dir() {
  const char* keys[] = {"TMPDIR", "TEMP", "TMP"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    const char* v = std::getenv(keys[i]);
    if (v != nullptr && *v != '\0') {
      std::string s(v);
      while (!s.empty() && (s[s.size() - 1] == '/' || s[s.size() - 1] == '\\')) {
        s.erase(s.size() - 1);
      }
      if (!s.empty()) return s;
    }
  }
  return "/tmp";
}

std::string db_path(const std::string& name) {
  return temp_dir() + "/uvcpp-db-stream-" + name + ".db";
}

bool open_fresh(uvcpp::uvcpp_db_client& db, const std::string& name) {
  const std::string path = db_path(name);
  std::remove(path.c_str());
  if (!uvcpp::uvcpp_db_ok(db.open("sqlite://" + path))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return false;
  }
  return true;
}

void remove_db(const std::string& name) { std::remove(db_path(name).c_str()); }

const char* k_create =
    "CREATE TABLE stream_t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)";

/// 1. 100 万行：逐行计数、求和、首尾、NULL/空串。
int test_million_rows() {
  std::printf("-- 1. 100 万行 --\n");
  uvcpp::uvcpp_db_client db;
  if (!open_fresh(db, "million")) return 1;

  check(uvcpp::uvcpp_db_ok(db.execute(k_create)), "建表");
  // 用递归 CTE 造 100 万行，不把 100 万个 uvcpp_db_value 先攒在测试进程里。
  check(uvcpp::uvcpp_db_ok(db.execute(
            "WITH RECURSIVE seq(x) AS ("
            " SELECT 1 UNION ALL SELECT x + 1 FROM seq WHERE x < 1000000"
            ") INSERT INTO stream_t (id, name, n) "
            "SELECT x, CASE WHEN x = 1 THEN '' WHEN x = 2 THEN NULL "
            "ELSE 'v' || x END, x FROM seq")),
        "递归 CTE 插入 100 万行：" + db.last_error());

  uvcpp::uvcpp_db_table cnt;
  check(uvcpp::uvcpp_db_ok(db.query("SELECT COUNT(*) FROM stream_t", &cnt)) &&
            cnt.row_count() == 1 && cnt.at(0, 0).to_int64() == 1000000,
        "表里 100 万行");

  int64_t rows = 0;
  int64_t sum = 0;
  bool first_ok = false;
  bool second_null = false;
  bool last_ok = false;
  std::vector<std::string> seen_columns;
  const uvcpp::uvcpp_db_status st = db.query_stream(
      "SELECT id, name, n FROM stream_t ORDER BY id", uvcpp::uvcpp_db_params(),
      [&](const std::vector<std::string>& columns,
          const uvcpp::uvcpp_db_row& row) {
        if (rows == 0) {
          seen_columns = columns;
          first_ok = row.size() == 3 && row[0].to_int64() == 1 &&
                     !row[1].is_null() && row[1].to_text().empty() &&
                     row[2].to_int64() == 1;
        }
        if (row[0].to_int64() == 2) {
          second_null = row[1].is_null();
        }
        if (row[0].to_int64() == 1000000) {
          last_ok = row[2].to_int64() == 1000000 &&
                    row[1].to_text() == "v1000000";
        }
        ++rows;
        sum += row[0].to_int64();
        return true;
      });

  check(uvcpp::uvcpp_db_ok(st), "query_stream 返回 OK：" + db.last_error());
  check(rows == 1000000, "回调收到 100 万行，实得 " + std::to_string(rows));
  check(sum == 500000500000LL, "id 求和正确，实得 " + std::to_string(sum));
  check(seen_columns.size() == 3 && seen_columns[0] == "id" &&
            seen_columns[1] == "name" && seen_columns[2] == "n",
        "列名按 SELECT 顺序给出");
  check(first_ok, "首行：空串不是 NULL");
  check(second_null, "第 2 行的 name 是 NULL");
  check(last_ok, "末行值正确");

  db.close();
  remove_db("million");
  return 0;
}

/// 2. 回调返回 false：提前停止，连接仍可用。
int test_early_stop() {
  std::printf("-- 2. 提前停止 --\n");
  uvcpp::uvcpp_db_client db;
  if (!open_fresh(db, "stop")) return 1;

  check(uvcpp::uvcpp_db_ok(db.execute(k_create)), "建表");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "WITH RECURSIVE seq(x) AS ("
            " SELECT 1 UNION ALL SELECT x + 1 FROM seq WHERE x < 1000"
            ") INSERT INTO stream_t (id, name, n) "
            "SELECT x, 'v' || x, x FROM seq")),
        "插入 1000 行");

  int64_t seen = 0;
  const uvcpp::uvcpp_db_status st = db.query_stream(
      "SELECT id FROM stream_t ORDER BY id", uvcpp::uvcpp_db_params(),
      [&](const std::vector<std::string>&, const uvcpp::uvcpp_db_row&) {
        ++seen;
        return seen < 10;  // 第 10 行返回 false，停止
      });
  check(uvcpp::uvcpp_db_ok(st), "提前停止也是 OK：" + db.last_error());
  check(seen == 10, "只收到 10 行，实得 " + std::to_string(seen));

  uvcpp::uvcpp_db_table one;
  check(uvcpp::uvcpp_db_ok(db.query("SELECT 1", &one)) &&
            one.row_count() == 1 && one.at(0, 0).to_int64() == 1,
        "提前停止后同一连接还能执行 SELECT 1");

  // 再流一次，确认语句没有留成半开状态。
  int64_t again = 0;
  check(uvcpp::uvcpp_db_ok(db.query_stream(
            "SELECT id FROM stream_t ORDER BY id", uvcpp::uvcpp_db_params(),
            [&](const std::vector<std::string>&,
                const uvcpp::uvcpp_db_row&) {
              ++again;
              return false;
            })),
        "再次流式查询成功");
  check(again == 1, "第二次只回调 1 行");

  db.close();
  remove_db("stop");
  return 0;
}

/// 3. 参数绑定、空结果、错误。
int test_params_empty_and_error() {
  std::printf("-- 3. 参数 / 空结果 / 错误 --\n");
  uvcpp::uvcpp_db_client db;
  if (!open_fresh(db, "misc")) return 1;
  check(uvcpp::uvcpp_db_ok(db.execute(k_create)), "建表");

  int64_t got = 0;
  uvcpp::uvcpp_db_params p;
  p.add(41);
  check(uvcpp::uvcpp_db_ok(db.query_stream(
            "SELECT ? + 1", p,
            [&](const std::vector<std::string>& columns,
                const uvcpp::uvcpp_db_row& row) {
              got = row.size() == 1 ? row[0].to_int64() : -1;
              return columns.size() == 1;
            })),
        "参数化流式查询成功：" + db.last_error());
  check(got == 42, "参数绑定结果 42，实得 " + std::to_string(got));

  int64_t none = 0;
  check(uvcpp::uvcpp_db_ok(db.query_stream(
            "SELECT id FROM stream_t WHERE id < 0", uvcpp::uvcpp_db_params(),
            [&](const std::vector<std::string>&,
                const uvcpp::uvcpp_db_row&) {
              ++none;
              return true;
            })),
        "空结果返回 OK");
  check(none == 0, "空结果不回调");

  int64_t before = 0;
  const uvcpp::uvcpp_db_status bad = db.query_stream(
      "SELECT id FROM no_such_table", uvcpp::uvcpp_db_params(),
      [&](const std::vector<std::string>&, const uvcpp::uvcpp_db_row&) {
        ++before;
        return true;
      });
  check(bad == uvcpp::uvcpp_db_status::PREPARE_FAILED,
        "不存在的表返回 PREPARE_FAILED");
  check(before == 0, "准备失败时一次回调都没有");
  check(db.last_error().find("no_such_table") != std::string::npos ||
            !db.last_error().empty(),
        "错误文本非空：" + db.last_error());

  db.close();
  remove_db("misc");
  return 0;
}

}  // namespace

int main() {
  std::printf("db_sqlite_stream_func\n");
  int rc = 0;
  rc |= test_million_rows();
  rc |= test_early_stop();
  rc |= test_params_empty_and_error();

  std::printf("%s\n", (rc == 0 && failures == 0)
                          ? "db_sqlite_stream_func: 全部通过"
                          : "db_sqlite_stream_func: 有失败");
  return (rc == 0 && failures == 0) ? 0 : 1;
}

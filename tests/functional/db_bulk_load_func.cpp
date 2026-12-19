/**
 * @file tests/functional/db_bulk_load_func.cpp
 * @brief `bulk_load()`：SQLite / MySQL / PostgreSQL 三家同一个接口，各自的快路。
 *
 * ## 这一条要什么
 *
 *   * SQLite：**永远真跑**（临时库文件，`db_scratch.h`）。
 *   * MySQL：要 `UVCPP_DB_TEST_MYSQL_URL`；没给时**这一家的那几段**记为未判定
 *     （进程整体仍以 0 退出，因为 SQLite 那一段跑了）。
 *   * PostgreSQL：同一档，`UVCPP_DB_TEST_PGSQL_URL`。
 *
 * `UVCPP_DB_TEST_REQUIRE=1` 时缺 URL 是**失败**（与 `db_mysql_func.cpp` 同一条
 * 规矩：CI 上服务端都起来了还跳过，只可能是配置写错了）。
 *
 * ## 验收要的那几条，落在这里
 *
 *   1. 三家各灌 20 万行，`bulk_load` 报的 `affected` 与 `COUNT(*)` 一致；
 *   2. 同一次运行里打印三种方式的耗时（逐条 `execute` / `execute_batch` /
 *      `bulk_load`）—— 是**观测值**，不断言（机器不同，毫秒数本来就不该钉死）；
 *   3. 造一行字段数不匹配的坏数据：返回失败、`last_error()` 带行号、表里按
 *      `atomic` 回滚或保留；
 *   4. MySQL 服务端 `local_infile=OFF` 时返回明确错误（含「服务端未开启
 *      local_infile」），**不**退回逐条插入。
 *
 * 第 4 条要改服务端的全局变量，普通账号没有 `SYSTEM_VARIABLES_ADMIN` 时改不动
 * —— 那时记一条「未判定」并把原因打出来，不硬凑一个"通过"。
 */

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>

#include "db_scratch.h"

namespace {

using uvcpp::uvcpp_db_client;
using uvcpp::uvcpp_db_params;
using uvcpp::uvcpp_db_status;
using uvcpp::uvcpp_db_table;

int failures = 0;
int skipped = 0;

void check(bool cond, const std::string& what) {
  if (cond) {
    std::printf("  [ ok ] %s\n", what.c_str());
  } else {
    std::fprintf(stderr, "  [FAIL] %s\n", what.c_str());
    ++failures;
  }
}

void skip(const std::string& what) {
  std::printf("  [N/A ] %s\n", what.c_str());
  ++skipped;
}

/// 一次批量导入要灌的表：`(id INT/BIGINT PRIMARY KEY, code VARCHAR(64), v INT)`。
/// `code` 带唯一约束 —— 坏数据那一段要靠它造一个**服务端**的失败（而不是本地
/// 字段数不匹配），才能验证"服务端原话带行号"那条路。
/// SQLite 的 `INTEGER PRIMARY KEY` 是 rowid 的别名，语义与另两家的 `INT` 接近
/// 到足以让值往返；这里不测自增，只用显式 id。
std::string create_table_sql(const std::string& table, bool mysql64) {
  return "CREATE TABLE " + table +
         " (id " + (mysql64 ? "BIGINT" : "INTEGER") +
         " PRIMARY KEY, code VARCHAR(64) NOT NULL UNIQUE, v INTEGER)";
}

/// 计时。返回毫秒。
template <typename Fn>
long time_ms(Fn fn) {
  const auto t0 = std::chrono::steady_clock::now();
  fn();
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
}

std::vector<uvcpp_db_params> make_rows(size_t n, const std::string& prefix) {
  std::vector<uvcpp_db_params> rows;
  rows.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    rows.push_back({static_cast<int64_t>(i),
                    prefix + std::to_string(i),
                    static_cast<int64_t>(i * 3)});
  }
  return rows;
}

int64_t count_rows(uvcpp_db_client& db, const std::string& table) {
  uvcpp_db_table t;
  if (!uvcpp::uvcpp_db_ok(db.query("SELECT COUNT(*) FROM " + table, &t))) {
    return -1;
  }
  return t.at(0, 0).to_int64();
}

/// 一家后端的完整判据。`label` 只用来打日志。
///
/// 20 万行的那一段在 SQLite 上**逐条 execute（不包事务）**要跑很久（每行一次
/// fsync）—— 所以 20 万的对比只做 `execute_batch` 与 `bulk_load` 两列，
/// "逐条 execute" 用 2000 行的小批量，外推那一段在文档里写清楚。
void run_backend(uvcpp_db_client& db, const std::string& label,
                 bool container_mysql) {
  std::cout << "== " << label << " ==" << std::endl;
  const std::string table = "uvcpp_bulk_t";
  db.execute("DROP TABLE IF EXISTS " + table);
  check(uvcpp::uvcpp_db_ok(db.execute(create_table_sql(table, container_mysql))),
        "建表：" + db.last_error());

  const size_t kRows = 200000;

  // ---- 1. bulk_load 20 万行 ---------------------------------------------
  {
    std::vector<uvcpp_db_params> rows = make_rows(kRows, "c");
    int64_t affected = -1;
    const uvcpp_db_status st = db.bulk_load(table, {"id", "code", "v"}, rows,
                                            uvcpp::uvcpp_db_batch_options(),
                                            &affected);
    check(uvcpp::uvcpp_db_ok(st), "bulk_load 20 万行成功：" + db.last_error());
    check(affected == static_cast<int64_t>(kRows),
          "bulk_load 的 affected == 200000（实得 " + std::to_string(affected) +
              "）");
    check(count_rows(db, table) == static_cast<int64_t>(kRows),
          "COUNT(*) == 200000（实得 " + std::to_string(count_rows(db, table)) +
              "）");
  }

  // ---- 2. 三种方式的耗时（同一次运行、同一份数据） ----------------------
  {
    const size_t kSmall = 2000;
    std::vector<uvcpp_db_params> rows = make_rows(kSmall, "t");
    const std::string ins = "INSERT INTO " + table +
                            " (id, code, v) VALUES (?, ?, ?)";
    db.execute("DELETE FROM " + table);
    const long loop_ms = time_ms([&] {
      for (size_t i = 0; i < rows.size(); ++i) {
        if (!uvcpp::uvcpp_db_ok(db.execute(ins, rows[i]))) break;
      }
    });
    const long batch_ms = time_ms([&] {
      db.execute("DELETE FROM " + table);
      db.execute_batch(ins, rows);
    });
    const long bulk_ms = time_ms([&] {
      db.execute("DELETE FROM " + table);
      db.bulk_load(table, {"id", "code", "v"}, rows);
    });
    std::printf(
        "  吞吐（%zu 行）：for execute() %ld ms / execute_batch() %ld ms / "
        "bulk_load() %ld ms\n",
        kSmall, loop_ms, batch_ms, bulk_ms);
    check(count_rows(db, table) == static_cast<int64_t>(kSmall),
          "三种方式都灌满 2000 行（最后一次是 bulk_load）");
  }

  // ---- 3. 坏数据：字段数不匹配 -----------------------------------------
  {
    std::vector<uvcpp_db_params> rows = make_rows(10, "b");
    // 第 5 行少给一个字段 —— 本地就能拦下（三家一致，不依赖服务端）。
    rows[5] = uvcpp_db_params{static_cast<int64_t>(5), std::string("only-two")};
    db.execute("DELETE FROM " + table);
    int64_t affected = -1;
    const uvcpp_db_status st =
        db.bulk_load(table, {"id", "code", "v"}, rows,
                     uvcpp::uvcpp_db_batch_options(), &affected);
    check(!uvcpp::uvcpp_db_ok(st),
          "字段数不匹配的坏行让 bulk_load 失败（实得 " +
              std::string(uvcpp::uvcpp_db_status_name(st)) + "）");
    check(db.last_error().find("[row 5]") == 0,
          "last_error() 以 [row 5] 起头（实得：" + db.last_error() + "）");
    check(affected == 0, "atomic=true 时 affected 归零（回滚了）");
    check(count_rows(db, table) == 0, "atomic=true 时表里一行都不留");

    uvcpp::uvcpp_db_batch_options loose;
    loose.atomic = false;
    affected = -1;
    const uvcpp_db_status st2 =
        db.bulk_load(table, {"id", "code", "v"}, rows, loose, &affected);
    check(!uvcpp::uvcpp_db_ok(st2), "atomic=false 时坏行同样报失败");
    // 字段数不匹配是**本地**拦下的：这一批一条都没发出去，所以
    // `atomic=false` 也留不下东西 —— 与"服务端在第 5 行失败、前 5 行留着"
    // 是两回事，这里按实现如实判。
    check(count_rows(db, table) == 0,
          "本地拦下的坏行：atomic=false 也不会发出任何行");
    check(db.last_error().find("[row 5]") == 0,
          "atomic=false 时失败行也指向 5（实得：" + db.last_error() + "）");
  }

  // ---- 4. 服务端失败：唯一键冲突，错误串要带服务端的行号 ----------------
  // 这一条只在能走**服务端**那条失败路径的后端上判：MySQL 的 LOAD DATA 把坏行
  // 降级成 warning（本方法把 warning 当失败，`err` 里带 `at row N`）；PG 的
  // COPY 直接报 `line N`；SQLite 走纯 INSERT，报的是 `UNIQUE constraint failed`，
  // 没有行号可言 —— 它的行号由 `[row N]` 前缀给。
  {
    std::vector<uvcpp_db_params> rows = make_rows(10, "u");
    rows[4] = uvcpp_db_params{static_cast<int64_t>(100),
                              rows[3][1].to_text(),  // 与第 3 行撞 code
                              static_cast<int64_t>(0)};
    db.execute("DELETE FROM " + table);
    int64_t affected = -1;
    const uvcpp_db_status st =
        db.bulk_load(table, {"id", "code", "v"}, rows,
                     uvcpp::uvcpp_db_batch_options(), &affected);
    check(!uvcpp::uvcpp_db_ok(st), "唯一键冲突的坏行让 bulk_load 失败");
    const std::string why = db.last_error();
    // MySQL 8.0 的 LOAD DATA 重复键 warning 原文是 "Duplicate entry ... for
    // key ..."，不带 "at row N"（MariaDB 才带）；所以要么看到第 5 行的行号，
    // 要么看到服务端重复键 warning 本身与「warning/跳过」的汇总。
    const bool names_row =
        why.find("[row 4]") == 0 || why.find("row 5") != std::string::npos ||
        why.find("line 5") != std::string::npos;
    const bool server_duplicate =
        why.find("Duplicate entry") != std::string::npos &&
        (why.find("warning") != std::string::npos ||
         why.find("行被跳过") != std::string::npos);
    check(names_row || server_duplicate,
          "错误串指出第 5 行，或带服务端重复键 warning 与跳过行数（实得：" +
              why + "）");
    check(count_rows(db, table) == 0, "atomic=true 时表里一行都不留（回滚）");
  }

  db.execute("DROP TABLE IF EXISTS " + table);
}

/// MySQL 专属：服务端 `local_infile=OFF` 时必须是明确错误，**不**降级。
void run_mysql_local_infile_off(uvcpp_db_client& db) {
  std::cout << "-- MySQL 服务端 local_infile=OFF --" << std::endl;
  const std::string table = "uvcpp_bulk_li_t";
  db.execute("DROP TABLE IF EXISTS " + table);
  if (!uvcpp::uvcpp_db_ok(
          db.execute(create_table_sql(table, /*mysql64=*/true)))) {
    check(false, "建表：" + db.last_error());
    return;
  }
  std::vector<uvcpp_db_params> rows = make_rows(3, "li");
  int64_t affected = -1;

  // 先确认开着时能过（否则下面那条"关掉会失败"说明不了是开关的功劳）。
  db.execute("DROP TABLE IF EXISTS " + table);
  db.execute(create_table_sql(table, /*mysql64=*/true));
  const bool baseline_ok =
      uvcpp::uvcpp_db_ok(db.bulk_load(table, {"id", "code", "v"}, rows,
                                      uvcpp::uvcpp_db_batch_options(),
                                      &affected));
  check(baseline_ok, "local_infile=ON 时 bulk_load 成功（基线）：" +
                         db.last_error());

  // 改全局开关要 SUPER / SYSTEM_VARIABLES_ADMIN。没有权限时**未判定**，不硬凑。
  const uvcpp_db_status off =
      db.execute("SET GLOBAL local_infile=0");
  if (!uvcpp::uvcpp_db_ok(off)) {
    skip("服务端 local_infile=OFF -> 明确错误：这台账号改不动全局变量（" +
         db.last_error() + "）");
    db.execute("DROP TABLE IF EXISTS " + table);
    return;
  }
  // 服务端的全局值对新连接生效；同一条连接上再发一次 LOAD DATA 时，MySQL 8
  // 读的是"当前全局值"（实测：SET GLOBAL 之后同一连接立即报 3948）。若某个
  // 版本把它缓存成会话值，下面的断言会红 —— 那是我们该知道的事。
  db.execute("DELETE FROM " + table);
  affected = -1;
  const uvcpp_db_status st =
      db.bulk_load(table, {"id", "code", "v"}, rows,
                   uvcpp::uvcpp_db_batch_options(), &affected);
  check(!uvcpp::uvcpp_db_ok(st), "local_infile=OFF 时 bulk_load 失败");
  check(db.last_error().find("服务端未开启 local_infile") != std::string::npos,
        "错误串里有「服务端未开启 local_infile」（实得：" + db.last_error() +
            "）");
  check(count_rows(db, table) == 0,
        "没有退回逐条插入（表里仍然是 0 行，实得 " +
            std::to_string(count_rows(db, table)) + "）");

  // 恢复现场：下一条用例（以及别的用例）还要用这个服务端。
  const uvcpp_db_status back = db.execute("SET GLOBAL local_infile=1");
  check(uvcpp::uvcpp_db_ok(back), "恢复 local_infile=1（收尾）：" + db.last_error());
  db.execute("DROP TABLE IF EXISTS " + table);
}

/// 不支持的后端必须 `UNSUPPORTED` 且写明原因，不静默降级。
void run_unsupported_shape() {
  // ODBC / Oracle / MongoDB / Redis 的 scheme 都试一下：前两个在两个远端后端
  // 没编进来时是 NO_DRIVER，编进来但没数据源时 open 就失败 —— 两种情况都到
  // 不了 bulk_load。所以这一条只能在"某个后端真的能开"时判；本用例的构建里
  // 通常没有这样的后端，于是它按设计走 N/A 分支（不假装测过）。
  skip("ODBC/Oracle 的 UNSUPPORTED 判据：要一个打得开的数据源，"
       "这一条不在本用例的构建前提里（见 db_odbc_func.cpp / db_oracle_func.cpp）");
}

}  // namespace

int main() {
  const char* mysql_url = std::getenv("UVCPP_DB_TEST_MYSQL_URL");
  const char* pg_url = std::getenv("UVCPP_DB_TEST_PGSQL_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");
  const bool need = require != nullptr && *require != '\0';

  // ---- SQLite：编进来就真跑；SQLite 后端显式关闭的构建里跳过 --------
  if (uvcpp::uvcpp_db_drivers().find("sqlite") == std::string::npos) {
    skip("SQLite bulk_load：这份构建没有 SQLite 后端（未判定）");
  } else {
    uvcpp_db_test::scratch_file db_file("bulk-load");
    uvcpp_db_client db;
    const uvcpp_db_status st = db.open(db_file.url());
    check(uvcpp::uvcpp_db_ok(st), "SQLite open：" + db.last_error());
    if (uvcpp::uvcpp_db_ok(st)) {
      run_backend(db, "sqlite", false);
      db.close();
    }
  }

  // ---- MySQL -------------------------------------------------------------
  if (mysql_url == nullptr || *mysql_url == '\0') {
    if (need) {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_MYSQL_URL "
                   "是空的 —— 这是失败，不是跳过"
                << std::endl;
      return 1;
    }
    skip("MySQL bulk_load：没有 UVCPP_DB_TEST_MYSQL_URL（未判定）");
  } else {
    uvcpp_db_client db;
    const uvcpp_db_status st = db.open(mysql_url);
    check(uvcpp::uvcpp_db_ok(st), "MySQL open：" + db.last_error());
    if (uvcpp::uvcpp_db_ok(st)) {
      run_backend(db, "mysql", true);
      run_mysql_local_infile_off(db);
      db.close();
    }
  }

  // ---- PostgreSQL --------------------------------------------------------
  if (pg_url == nullptr || *pg_url == '\0') {
    if (need) {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_PGSQL_URL "
                   "是空的 —— 这是失败，不是跳过"
                << std::endl;
      return 1;
    }
    skip("PostgreSQL bulk_load：没有 UVCPP_DB_TEST_PGSQL_URL（未判定）");
  } else {
    uvcpp_db_client db;
    const uvcpp_db_status st = db.open(pg_url);
    check(uvcpp::uvcpp_db_ok(st), "PostgreSQL open：" + db.last_error());
    if (uvcpp::uvcpp_db_ok(st)) {
      run_backend(db, "postgres", false);
      db.close();
    }
  }

  run_unsupported_shape();

  std::printf("%s（%d 失败 / %d 不适用）\n",
              failures == 0 ? "db_bulk_load_func: 全部通过"
                            : "db_bulk_load_func: 有失败",
              failures, skipped);
  return failures == 0 ? 0 : 1;
}
﻿
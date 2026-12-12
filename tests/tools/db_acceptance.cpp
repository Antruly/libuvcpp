/**
 * @file tests/tools/db_acceptance.cpp
 * @brief 跨后端验收矩阵：一个入口、五个检查项、一张表。
 *
 * ```bash
 * db_acceptance --url sqlite:///tmp/a.db \
 *               --url "mysql://user:pass@127.0.0.1:3306/db" \
 *               --url "postgres://user:pass@127.0.0.1:5432/db"
 * db_acceptance --url ... --json | python3 -I -m json.tool
 * db_acceptance --url ... --only tx,batch
 * UVCPP_TEST_URLS="sqlite:///tmp/a.db mysql://..." db_acceptance
 * ```
 *
 * ## 它回答的是哪一句话
 *
 * 仓库里每个后端各有一个 `test_db_<backend>_func`。要回答「libuvcpp 的数据库
 * 能力到底行不行」，得靠人记住一堆二进制名、逐个跑、逐个看日志。这个入口把
 * **同一套**检查项对着若干连接串各跑一遍，逐项打 PASS/FAIL/SKIP，最后打一张
 * 「行 = 检查项、列 = 后端」的矩阵，并用退出码收口。
 *
 * 本版只覆盖 **SQLite / MySQL / PostgreSQL** 三个后端、**五个**检查项。别的
 * 后端（ODBC / Oracle / MongoDB / Redis）**不静默跳过**：给它们的连接串是用法
 * 错误（退出码 2），因为"没测"不许长得像"测过了"。下一单再加。
 *
 * ## 三种结果
 *
 *  * `PASS` —— 这一项在这个后端上**真跑过**且断言全对；
 *  * `FAIL` —— 跑过，但有一条断言不对（细节在 `detail` 里）；
 *  * `SKIP` —— 这一项在这个后端上**没有可测的面**，或者这个后端**根本没编进
 *    这份构建**。`detail` 里必须写**原因**：一条不写原因的 SKIP 和 PASS 在
 *    日志里长得一样，那是本仓最忌讳的那种绿。
 *
 * 驱动没编进来时整列 SKIP（`open()` 回 `NO_DRIVER`）；驱动在、服务端连不上
 * （认证失败、库不存在、端口不通）是 **FAIL**，不是 SKIP —— 调用方给了 URL
 * 就是要它可用。
 *
 * 退出码：0 = 没有 FAIL（SKIP 不算失败）；1 = 至少一个 FAIL；2 = 用法错误。
 *
 * ## 方言差异是**数据**，不是分支
 *
 * 三个后端的差异都收在 `dialect` 那张表里（占位符、建的 DDL、`SELECT 1` 的
 * 形态）。检查项里不写 `if (scheme == ...)` —— 与 `db_suite.h` 同一条规矩：
 * 差异写在一个地方，才看得见它到底有几处。
 *
 * ## 为什么表格与 JSON 都手写
 *
 * 不新增第三方依赖。表格就是定宽列，JSON 就是一个带转义的字符串流。
 */

#include <uv.h>

#include <db/uvcpp_db.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

using uvcpp::uvcpp_db_batch_options;
using uvcpp::uvcpp_db_client;
using uvcpp::uvcpp_db_params;
using uvcpp::uvcpp_db_row;
using uvcpp::uvcpp_db_status;
using uvcpp::uvcpp_db_table;
using uvcpp::uvcpp_db_value;

// ---------------------------------------------------------------------------
// 结果模型
// ---------------------------------------------------------------------------

enum class verdict { PASS, FAIL, SKIP };

const char* verdict_name(verdict v) {
  switch (v) {
    case verdict::PASS: return "PASS";
    case verdict::FAIL: return "FAIL";
    case verdict::SKIP: return "SKIP";
  }
  return "?";
}

/// 文本里不可打印的字节转成 `\xNN`，让一条失败原因不会把终端搞乱
/// （服务端的错误串偶尔带换行/控制字符）。
std::string printable(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c == 0x7f) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\x%02x", c);
      out.append(buf);
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

/// 一个检查项的断言记录器：失败不中断，逐条记，最后收口成一个 verdict。
struct probe {
  uvcpp_db_client* db = nullptr;
  std::vector<std::string> failures;
  int assertions = 0;

  void check(bool cond, const std::string& what) {
    ++assertions;
    if (!cond) failures.push_back(what);
  }

  void eq_status(uvcpp_db_status got, uvcpp_db_status want,
                 const std::string& what) {
    ++assertions;
    if (got == want) return;
    failures.push_back(what + "：期望 " + uvcpp::uvcpp_db_status_name(want) +
                       " 实得 " + uvcpp::uvcpp_db_status_name(got) + "（" +
                       (db != nullptr ? db->last_error() : std::string()) + "）");
  }

  void ok(uvcpp_db_status st, const std::string& what) {
    eq_status(st, uvcpp_db_status::OK, what);
  }

  void eq_int(int64_t got, int64_t want, const std::string& what) {
    ++assertions;
    if (got == want) return;
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s：期望 %lld 实得 %lld", what.c_str(),
                  static_cast<long long>(want), static_cast<long long>(got));
    failures.push_back(buf);
  }

  void eq_text(const std::string& got, const std::string& want,
               const std::string& what) {
    ++assertions;
    if (got == want) return;
    failures.push_back(what + "：期望 [" + printable(want) + "] 实得 [" +
                       printable(got) + "]");
  }
};

/// 一项检查的结局。
struct outcome {
  verdict v = verdict::PASS;
  std::string detail;
  int assertions = 0;
  long elapsed_ms = 0;
};

outcome from_probe(const probe& p, long elapsed_ms) {
  outcome o;
  o.assertions = p.assertions;
  o.elapsed_ms = elapsed_ms;
  if (p.failures.empty()) return o;
  o.v = verdict::FAIL;
  for (size_t i = 0; i < p.failures.size(); ++i) {
    if (i != 0) o.detail += "；";
    o.detail += p.failures[i];
  }
  return o;
}

outcome skipped(const std::string& reason) {
  outcome o;
  o.v = verdict::SKIP;
  o.detail = reason;
  return o;
}

long elapsed_since(const std::chrono::steady_clock::time_point& t0) {
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0)
          .count());
}

// ---------------------------------------------------------------------------
// 方言：三个后端的**全部**差异都在这里
// ---------------------------------------------------------------------------

struct dialect {
  const char* scheme;
  const char* display;

  /// 第 n 个（从 1 数）参数的占位符。
  std::string (*placeholder)(size_t n);

  /// CRUD 表：id / name / n / note。
  const char* crud_ddl;
  /// 批量表：id / code（唯一）/ v。
  const char* batch_ddl;
  /// 流式表：id / n。
  const char* stream_ddl;
  /// `SELECT 1` 的形态（Oracle 要 `FROM dual`，本版用不上）。
  const char* select_one;
};

std::string ph_question(size_t) { return "?"; }
std::string ph_dollar(size_t n) { return "$" + std::to_string(n); }

const dialect kSqlite = {
    "sqlite",
    "SQLite",
    ph_question,
    "CREATE TABLE %s (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, note TEXT)",
    "CREATE TABLE %s (id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, "
    "v INTEGER)",
    "CREATE TABLE %s (id INTEGER, n INTEGER)",
    "SELECT 1"};

const dialect kMysql = {
    "mysql",
    "MySQL",
    ph_question,
    "CREATE TABLE %s (id INT PRIMARY KEY, name VARCHAR(128), n INT, "
    "note VARCHAR(128))",
    "CREATE TABLE %s (id INT PRIMARY KEY, code VARCHAR(64) NOT NULL UNIQUE, "
    "v INT)",
    "CREATE TABLE %s (id INT, n INT)",
    "SELECT 1"};

const dialect kPostgres = {
    "postgres",
    "PostgreSQL",
    ph_dollar,
    "CREATE TABLE %s (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, note TEXT)",
    "CREATE TABLE %s (id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, "
    "v INTEGER)",
    "CREATE TABLE %s (id INTEGER, n INTEGER)",
    "SELECT 1"};

/// 从 URL 里取 scheme（小写、去别名）。认不出返回空串。
std::string scheme_of(const std::string& url) {
  const size_t colon = url.find("://");
  std::string s = colon == std::string::npos ? url : url.substr(0, colon);
  if (s.compare(0, 2, "//") == 0) s = s.substr(2);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] >= 'A' && s[i] <= 'Z') {
      s[i] = static_cast<char>(s[i] - 'A' + 'a');
    }
  }
  if (s == "postgresql" || s == "pgsql" || s == "pg") return "postgres";
  if (s == "mariadb") return "mysql";
  return s;
}

const dialect* dialect_for(const std::string& scheme) {
  if (scheme == "sqlite") return &kSqlite;
  if (scheme == "mysql") return &kMysql;
  if (scheme == "postgres") return &kPostgres;
  return nullptr;
}

/// 连接串脱敏：`scheme://user:password@host` → `scheme://user:***@host`。
/// 验收命令里带真口令，报告会被贴进 issue/CI 日志，别把它带出去。
std::string redact_url(const std::string& url) {
  const size_t scheme_end = url.find("://");
  if (scheme_end == std::string::npos) return url;
  const size_t at = url.find('@', scheme_end + 3);
  if (at == std::string::npos) return url;
  const size_t colon = url.find(':', scheme_end + 3);
  if (colon == std::string::npos || colon > at) return url;
  return url.substr(0, colon + 1) + "***" + url.substr(at);
}

// ---------------------------------------------------------------------------
// 共用小工具
// ---------------------------------------------------------------------------

/// 把 DDL 模板里的 `%s` 换成表名。
std::string fill(const std::string& templ, const std::string& name) {
  std::string out;
  out.reserve(templ.size() + name.size());
  for (size_t i = 0; i < templ.size(); ++i) {
    if (templ[i] == '%' && i + 1 < templ.size() && templ[i + 1] == 's') {
      out += name;
      ++i;
    } else {
      out += templ[i];
    }
  }
  return out;
}

/// 建表前清场。本版三个后端都认 `DROP TABLE IF EXISTS`。
void drop_table(uvcpp_db_client& db, const std::string& table) {
  db.execute("DROP TABLE IF EXISTS " + table);
}

/// 单值查询；失败或空结果返回 -1（调用方据此判"查不到"）。
int64_t scalar(uvcpp_db_client& db, const std::string& sql) {
  uvcpp_db_table t;
  if (!uvcpp::uvcpp_db_ok(db.query(sql, &t)) || t.row_count() == 0) return -1;
  return t.at(0, 0).to_int64();
}

/// 一次运行里这个后端的一组表名。带 pid：两个进程同时跑（CI 的 `ctest -j`、
/// 两个构建树）不会落在同一张表上。
std::string table_name(const dialect& d, const std::string& kind) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "uvcpp_acc_%s_%ld_", d.scheme,
                static_cast<long>(uv_os_getpid()));
  return std::string(buf) + kind;
}

/// 每个检查开头统一的连接准备：打开、设定够用的超时。
///
/// 超时给 60 s：流式那项要读 10 万行，默认的 5 s 是**单条语句**的上限，
/// 在慢一点的机器上会把一次正常的 10 万行读断。这是工具的运行参数，不是
/// 被测行为的一部分。
uvcpp_db_status open_for_check(uvcpp_db_client& db, const std::string& url) {
  db.set_timeout_ms(60000);
  return db.open(url);
}

// ---------------------------------------------------------------------------
// 1. connect：open + ping
// ---------------------------------------------------------------------------

outcome check_connect(const dialect& d, const std::string& url) {
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  probe p;
  uvcpp_db_client db;
  p.db = &db;

  p.ok(open_for_check(db, url), "open");
  if (!db.is_open()) return from_probe(p, elapsed_since(t0));

  p.check(std::string(db.driver_name()) == d.scheme,
          std::string("driver_name() 是 ") + d.scheme + "，实得 " +
              db.driver_name());
  p.ok(db.ping(), "ping()");

  // 真跑一条查询才算连通 —— `ping()` 在 SQLite 上只是文件句柄检查。
  uvcpp_db_table t;
  p.ok(db.query(d.select_one, &t), "SELECT 1 走通");
  p.eq_int(static_cast<int64_t>(t.row_count()), 1, "SELECT 1 恰好一行");
  if (t.row_count() == 1) p.eq_int(t.at(0, 0).to_int64(), 1, "SELECT 1 的值是 1");

  db.close();
  p.check(!db.is_open(), "close 之后 is_open() 是 false");
  return from_probe(p, elapsed_since(t0));
}

// ---------------------------------------------------------------------------
// 2. crud：建表 / 插入 / 查询 / 更新 / 删除 + 中文与 NULL 往返
// ---------------------------------------------------------------------------
//
// 中文那条判的是**逐字节**往返（后端字符集设置错了会变成问号）；
// NULL 与空串必须分得开 —— 旧实现把空串折叠成 NULL，这里专门插一行空串。
outcome check_crud(const dialect& d, const std::string& url) {
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(open_for_check(db, url), "open");
  if (!db.is_open()) return from_probe(p, elapsed_since(t0));

  const std::string t = table_name(d, "crud");
  drop_table(db, t);
  p.ok(db.execute(fill(d.crud_ddl, t)), "建表");
  const std::string ph1 = d.placeholder(1);
  const std::string ph2 = d.placeholder(2);
  const std::string ph3 = d.placeholder(3);
  const std::string ph4 = d.placeholder(4);
  const std::string ins = "INSERT INTO " + t + " (id, name, n, note) VALUES (" +
                          ph1 + ", " + ph2 + ", " + ph3 + ", " + ph4 + ")";

  const std::string cn = "中文名字·测试";

  // 第一行：中文 + NULL。
  int64_t affected = -1;
  p.ok(db.execute(ins, {int64_t(1), cn, int64_t(42), uvcpp_db_value()},
                  &affected),
       "参数化 INSERT（中文 + NULL）");
  if (affected >= 0) p.eq_int(affected, 1, "INSERT 的 affected 是 1");

  // 第二行：空串（不是 NULL）+ 中文。
  p.ok(db.execute(ins, {int64_t(2), std::string(""), int64_t(0), cn}),
       "插入空串 + 中文");

  {
    uvcpp_db_table r;
    p.ok(db.query("SELECT id, name, n, note FROM " + t + " WHERE id = " + ph1,
                  {int64_t(1)}, &r),
         "按 id 查回来");
    p.eq_int(static_cast<int64_t>(r.row_count()), 1, "按 id 查回来：恰好一行");
    if (r.row_count() == 1) {
      const uvcpp_db_row& row = r.rows()[0];
      p.eq_text(row["name"].to_text(), cn, "中文逐字节往返");
      p.eq_int(row["n"].to_int64(), 42, "INT 往返");
      p.check(row["note"].is_null(), "NULL 读回来还是 NULL");
    }
  }

  {
    uvcpp_db_table r;
    p.ok(db.query("SELECT name, note FROM " + t + " WHERE id = " + ph1,
                  {int64_t(2)}, &r),
         "空串那一行查回来");
    p.eq_int(static_cast<int64_t>(r.row_count()), 1, "空串那行恰好一行");
    if (r.row_count() == 1) {
      const uvcpp_db_row& row = r.rows()[0];
      p.check(!row["name"].is_null(), "空串**不是** NULL");
      p.eq_text(row["name"].to_text(), "", "空串的文本是空串");
      p.eq_text(row["note"].to_text(), cn, "中文列往返（第二行）");
      p.check(!row["note"].is_null(), "第二行的中文列不是 NULL");
    }
  }

  // 更新：affected 报得出时必须是 1。
  affected = -1;
  p.ok(db.execute("UPDATE " + t + " SET n = " + ph1 + " WHERE id = " + ph2,
                  {int64_t(43), int64_t(1)}, &affected),
       "UPDATE");
  if (affected >= 0) p.eq_int(affected, 1, "UPDATE 的 affected 是 1");
  p.eq_int(scalar(db, "SELECT n FROM " + t + " WHERE id = 1"), 43,
           "UPDATE 之后的值是 43");

  // 删除。
  affected = -1;
  p.ok(db.execute("DELETE FROM " + t + " WHERE id = " + ph1, {int64_t(1)},
                  &affected),
       "DELETE");
  if (affected >= 0) p.eq_int(affected, 1, "DELETE 的 affected 是 1");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 1, "删完之后剩一行");

  drop_table(db, t);
  db.close();
  return from_probe(p, elapsed_since(t0));
}

// ---------------------------------------------------------------------------
// 3. tx：begin / commit / rollback；已开事务时再 begin 报 MISUSE
// ---------------------------------------------------------------------------
//
// 嵌套那一半是**客户端**保证（`uvcpp_db_client::begin()`），不是后端行为：
// 各家嵌套 `BEGIN` 的后果不一样（MySQL 静默提交外层、PG 只给 WARNING），
// 所以本模块在门面上就拒绝，且一条语句都不发。
outcome check_tx(const dialect& d, const std::string& url) {
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(open_for_check(db, url), "open");
  if (!db.is_open()) return from_probe(p, elapsed_since(t0));

  const std::string t = table_name(d, "tx");
  drop_table(db, t);
  p.ok(db.execute(fill(d.crud_ddl, t)), "建表");
  const std::string ph1 = d.placeholder(1);
  const std::string ph2 = d.placeholder(2);
  const std::string ins = "INSERT INTO " + t + " (id, name) VALUES (" + ph1 +
                          ", " + ph2 + ")";

  // ---- 回滚：事务里写的那一行一行不留 ----
  p.ok(db.begin(), "BEGIN");
  p.ok(db.execute(ins, {int64_t(1), std::string("rolled")}), "事务内 INSERT");
  p.ok(db.rollback(), "ROLLBACK");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 0,
           "ROLLBACK 之后一行不留");

  // ---- 提交：事务里写的那一行留下 ----
  p.ok(db.begin(), "BEGIN（第二次）");
  p.ok(db.execute(ins, {int64_t(2), std::string("committed")}),
       "事务内 INSERT（第二次）");
  p.ok(db.commit(), "COMMIT");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t + " WHERE id = 2"), 1,
           "COMMIT 之后那一行在");

  // ---- 嵌套：必须 MISUSE，且外层事务不受影响 ----
  p.ok(db.begin(), "BEGIN（嵌套用）");
  p.ok(db.execute(ins, {int64_t(3), std::string("outer")}),
       "外层事务 INSERT");
  p.eq_status(db.begin(), uvcpp_db_status::MISUSE, "已开事务时再 begin 是 MISUSE");
  p.check(!db.last_error().empty(), "嵌套 begin 失败要留下原因");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t + " WHERE id = 3"), 1,
           "嵌套 begin 被拒之后外层事务还开着（那一行看得见）");
  p.ok(db.rollback(), "收尾 ROLLBACK");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t + " WHERE id = 3"), 0,
           "收尾 ROLLBACK 把外层那一行撤掉");
  p.check(db.is_open(), "收尾之后连接还活着");

  drop_table(db, t);
  db.close();
  return from_probe(p, elapsed_since(t0));
}

// ---------------------------------------------------------------------------
// 4. batch：execute_batch 100 行、affected == 100；坏行报 [row N]
// ---------------------------------------------------------------------------
outcome check_batch(const dialect& d, const std::string& url) {
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(open_for_check(db, url), "open");
  if (!db.is_open()) return from_probe(p, elapsed_since(t0));

  const std::string t = table_name(d, "batch");
  drop_table(db, t);
  p.ok(db.execute(fill(d.batch_ddl, t)), "建表（code 唯一）");

  const std::string ins = "INSERT INTO " + t + " (id, code, v) VALUES (" +
                          d.placeholder(1) + ", " + d.placeholder(2) + ", " +
                          d.placeholder(3) + ")";
  const size_t kRows = 100;
  std::vector<uvcpp_db_params> rows;
  rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    rows.push_back({static_cast<int64_t>(i),
                    std::string("c") + std::to_string(i),
                    static_cast<int64_t>(i)});
  }

  int64_t affected = -1;
  const uvcpp_db_status st = db.execute_batch(ins, rows, &affected);
  if (st == uvcpp_db_status::UNSUPPORTED) {
    drop_table(db, t);
    return skipped(std::string(d.display) + " 后端不支持 execute_batch：" +
                   db.last_error());
  }
  p.ok(st, "execute_batch 100 行");
  p.eq_int(affected, static_cast<int64_t>(kRows), "affected == 100");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), static_cast<int64_t>(kRows),
           "表里也是 100 行");

  // 坏行：第 50 行复用第 10 行的 code（唯一约束）。期望整批回滚（默认
  // atomic=true）、affected 归零、错误串以 `[row 50]` 起头。
  rows[50] = uvcpp_db_params{static_cast<int64_t>(50), rows[10][1],
                             static_cast<int64_t>(50)};
  drop_table(db, t);
  p.ok(db.execute(fill(d.batch_ddl, t)), "重建表（坏行判据）");

  affected = -1;
  const uvcpp_db_status bad_st = db.execute_batch(ins, rows, &affected);
  p.check(!uvcpp::uvcpp_db_ok(bad_st), "坏行让整批失败");
  p.eq_int(affected, 0, "atomic=true 失败时 affected 归零");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 0,
           "atomic=true 时表里一行都不留");
  p.check(db.last_error().find("[row 50]") == 0,
          "last_error 以 [row 50] 起头，实得：" + printable(db.last_error()));

  drop_table(db, t);
  db.close();
  return from_probe(p, elapsed_since(t0));
}

// ---------------------------------------------------------------------------
// 5. stream：query_stream 读 10 万行，提前 return false 后连接仍可用
// ---------------------------------------------------------------------------
outcome check_stream(const dialect& d, const std::string& url) {
  const std::chrono::steady_clock::time_point t0 =
      std::chrono::steady_clock::now();
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(open_for_check(db, url), "open");
  if (!db.is_open()) return from_probe(p, elapsed_since(t0));

  const std::string t = table_name(d, "stream");
  drop_table(db, t);
  p.ok(db.execute(fill(d.stream_ddl, t)), "建表");

  const size_t kRows = 100000;
  std::vector<uvcpp_db_params> rows;
  rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    rows.push_back({static_cast<int64_t>(i), static_cast<int64_t>(i)});
  }
  const std::string ins = "INSERT INTO " + t + " (id, n) VALUES (" +
                          d.placeholder(1) + ", " + d.placeholder(2) + ")";
  const uvcpp_db_status fill_st = db.execute_batch(ins, rows);
  if (fill_st == uvcpp_db_status::UNSUPPORTED) {
    drop_table(db, t);
    return skipped(std::string(d.display) +
                   " 后端不支持 execute_batch，无法灌入流式用例的数据：" +
                   db.last_error());
  }
  p.ok(fill_st, "灌 10 万行（execute_batch）");
  if (!uvcpp::uvcpp_db_ok(fill_st)) {
    drop_table(db, t);
    db.close();
    return from_probe(p, elapsed_since(t0));
  }

  // ---- 从头读到尾 ----
  int64_t seen = 0;
  int64_t sum = 0;
  std::vector<std::string> columns;
  const uvcpp_db_status st = db.query_stream(
      "SELECT id, n FROM " + t + " ORDER BY id", uvcpp_db_params(),
      [&](const std::vector<std::string>& cols, const uvcpp_db_row& row) {
        if (seen == 0) columns = cols;
        ++seen;
        sum += row[0].to_int64();
        return true;
      });
  if (st == uvcpp_db_status::UNSUPPORTED) {
    drop_table(db, t);
    db.close();
    return skipped(std::string(d.display) + " 后端没有实现 query_stream：" +
                   db.last_error());
  }
  p.ok(st, "query_stream 返回 OK");
  p.eq_int(seen, static_cast<int64_t>(kRows), "回调收到 10 万行");
  p.eq_int(sum, 4999950000LL, "id 求和（0..99999）");
  p.eq_int(static_cast<int64_t>(columns.size()), 2, "列名按 SELECT 顺序给出");
  if (columns.size() == 2) {
    p.eq_text(columns[0], "id", "第一列是 id");
    p.eq_text(columns[1], "n", "第二列是 n");
  }

  // ---- 提前停止：第 10 行返回 false ----
  int64_t stopped = 0;
  const uvcpp_db_status est = db.query_stream(
      "SELECT id FROM " + t + " ORDER BY id", uvcpp_db_params(),
      [&](const std::vector<std::string>&, const uvcpp_db_row&) {
        ++stopped;
        return stopped < 10;
      });
  p.ok(est, "提前停止时 query_stream 返回 OK");
  p.eq_int(stopped, 10, "提前停止：正好 10 行（不是偷偷读完全部）");

  // ---- 两条流式之后同一条连接还能用 ----
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), static_cast<int64_t>(kRows),
           "流式之后连接仍可用");

  drop_table(db, t);
  db.close();
  return from_probe(p, elapsed_since(t0));
}

// ---------------------------------------------------------------------------
// 检查项清单
// ---------------------------------------------------------------------------

struct check_def {
  const char* id;
  outcome (*run)(const dialect&, const std::string& url);
};

const check_def kChecks[] = {
    {"connect", check_connect}, {"crud", check_crud}, {"tx", check_tx},
    {"batch", check_batch},     {"stream", check_stream},
};
const size_t kCheckCount = sizeof(kChecks) / sizeof(kChecks[0]);

// ---------------------------------------------------------------------------
// 输出
// ---------------------------------------------------------------------------

struct backend_result {
  std::string scheme;
  std::string display;
  std::string label;  ///< 矩阵列名；同 scheme 出现多次时带 `#N`
  std::string url;    ///< 已脱敏
  bool opened = false;
  std::string open_error;
  std::string skipped_reason;  ///< 非空 = 整列 SKIP（驱动没编进来）
  std::vector<outcome> items;  ///< 与 wanted 同序
};

std::string pad(const std::string& s, size_t width) {
  std::string out = s;
  if (out.size() < width) out.append(width - out.size(), ' ');
  return out;
}

void print_matrix(const std::vector<std::string>& checks,
                  const std::vector<backend_result>& results) {
  size_t id_width = 5;
  for (size_t i = 0; i < checks.size(); ++i) {
    id_width = std::max(id_width, checks[i].size());
  }
  std::vector<size_t> col_width(results.size());
  for (size_t b = 0; b < results.size(); ++b) {
    col_width[b] = std::max<size_t>(4, results[b].label.size());
  }

  std::printf("\n");
  std::string head = pad("check", id_width + 2);
  for (size_t b = 0; b < results.size(); ++b) {
    head += pad(results[b].label, col_width[b] + 2);
  }
  std::printf("%s\n", head.c_str());

  std::string sep(id_width + 2, '-');
  for (size_t b = 0; b < results.size(); ++b) {
    sep.append(col_width[b] + 2, '-');
  }
  std::printf("%s\n", sep.c_str());

  for (size_t i = 0; i < checks.size(); ++i) {
    std::string line = pad(checks[i], id_width + 2);
    for (size_t b = 0; b < results.size(); ++b) {
      line += pad(verdict_name(results[b].items[i].v), col_width[b] + 2);
    }
    std::printf("%s\n", line.c_str());
  }

  std::printf("\n");
  for (size_t b = 0; b < results.size(); ++b) {
    int pass = 0, fail = 0, skip = 0;
    for (size_t i = 0; i < results[b].items.size(); ++i) {
      switch (results[b].items[i].v) {
        case verdict::PASS: ++pass; break;
        case verdict::FAIL: ++fail; break;
        case verdict::SKIP: ++skip; break;
      }
    }
    std::printf("%-10s %s：%d PASS / %d FAIL / %d SKIP\n", results[b].label.c_str(),
                results[b].display.c_str(), pass, fail, skip);
  }
}

std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (size_t i = 0; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

void print_json(const std::vector<std::string>& checks,
                const std::vector<backend_result>& results, int passed,
                int failed, int skipped) {
  std::printf("{\n");
  std::printf("  \"tool\": \"db_acceptance\",\n");
  std::printf("  \"checks\": [");
  for (size_t i = 0; i < checks.size(); ++i) {
    if (i != 0) std::printf(", ");
    std::printf("\"%s\"", json_escape(checks[i]).c_str());
  }
  std::printf("],\n");

  std::printf("  \"backends\": [\n");
  for (size_t b = 0; b < results.size(); ++b) {
    const backend_result& br = results[b];
    std::printf("    {\n");
    std::printf("      \"scheme\": \"%s\",\n",
                json_escape(br.scheme).c_str());
    std::printf("      \"display\": \"%s\",\n",
                json_escape(br.display).c_str());
    std::printf("      \"label\": \"%s\",\n", json_escape(br.label).c_str());
    std::printf("      \"url\": \"%s\",\n", json_escape(br.url).c_str());
    std::printf("      \"opened\": %s,\n", br.opened ? "true" : "false");
    std::printf("      \"open_error\": \"%s\",\n",
                json_escape(br.open_error).c_str());
    std::printf("      \"skipped_reason\": \"%s\",\n",
                json_escape(br.skipped_reason).c_str());
    std::printf("      \"results\": [\n");
    for (size_t i = 0; i < br.items.size(); ++i) {
      const outcome& o = br.items[i];
      std::printf("        {\"check\": \"%s\", \"verdict\": \"%s\", "
                  "\"assertions\": %d, \"elapsed_ms\": %ld, "
                  "\"detail\": \"%s\"}%s\n",
                  json_escape(checks[i]).c_str(), verdict_name(o.v),
                  o.assertions, o.elapsed_ms,
                  json_escape(o.detail).c_str(),
                  i + 1 < br.items.size() ? "," : "");
    }
    std::printf("      ]\n");
    std::printf("    }%s\n", b + 1 < results.size() ? "," : "");
  }
  std::printf("  ],\n");
  std::printf("  \"passed\": %d,\n", passed);
  std::printf("  \"failed\": %d,\n", failed);
  std::printf("  \"skipped\": %d,\n", skipped);
  std::printf("  \"ok\": %s\n", failed == 0 ? "true" : "false");
  std::printf("}\n");
}

// ---------------------------------------------------------------------------
// 参数
// ---------------------------------------------------------------------------

void usage(const char* prog, std::FILE* out) {
  std::fprintf(
      out,
      "用法：%s --url <url> [--url <url> ...] [--json] "
      "[--only connect,crud,tx,batch,stream]\n"
      "\n"
      "  --url <url>     一个连接串（可给多次）。也可以从 UVCPP_TEST_URLS 读"
      "（空白分隔）。\n"
      "  --json          输出机器可读结果（CI 用）；此时不打印进度与矩阵。\n"
      "  --only a,b,c    只跑这些检查项（默认全部）。\n"
      "  --list          列出检查项名字后退出。\n"
      "  -h, --help      这份说明。\n"
      "\n"
      "退出码：0 = 没有 FAIL（SKIP 不算失败）/ 1 = 至少一个 FAIL / 2 = 用法错误。\n"
      "\n"
      "检查项：connect crud tx batch stream\n"
      "本版覆盖的后端：sqlite mysql postgres（其他 scheme 是用法错误）\n",
      prog);
}

std::vector<std::string> split_ws(const std::string& text) {
  std::vector<std::string> out;
  std::string cur;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (!cur.empty()) {
        out.push_back(cur);
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::vector<std::string> split_comma(const std::string& text) {
  std::vector<std::string> out;
  std::string cur;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == ',') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else if (text[i] != ' ' && text[i] != '\t') {
      cur.push_back(text[i]);
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> urls;
  bool json = false;
  bool list_only = false;
  std::string only;

  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--url") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--url 后面要跟一个连接串\n");
        return 2;
      }
      urls.push_back(argv[++i]);
    } else if (a.compare(0, 6, "--url=") == 0) {
      urls.push_back(a.substr(6));
    } else if (a == "--json") {
      json = true;
    } else if (a == "--list") {
      list_only = true;
    } else if (a == "--only") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--only 后面要跟检查项名（逗号分隔）\n");
        return 2;
      }
      only = argv[++i];
    } else if (a.compare(0, 7, "--only=") == 0) {
      only = a.substr(7);
    } else if (a == "-h" || a == "--help") {
      usage(argv[0], stdout);
      return 0;
    } else {
      std::fprintf(stderr, "不认识的参数：%s\n", a.c_str());
      usage(argv[0], stderr);
      return 2;
    }
  }

  if (list_only) {
    for (size_t i = 0; i < kCheckCount; ++i) std::printf("%s\n", kChecks[i].id);
    return 0;
  }

  if (urls.empty()) {
    const char* env = std::getenv("UVCPP_TEST_URLS");
    if (env != nullptr && *env != '\0') urls = split_ws(env);
  }
  if (urls.empty()) {
    std::fprintf(stderr,
                 "没有连接串：给 --url，或者设 UVCPP_TEST_URLS\n");
    usage(argv[0], stderr);
    return 2;
  }

  // 选定检查项（保持清单顺序）。
  std::vector<std::string> wanted;
  if (only.empty()) {
    for (size_t i = 0; i < kCheckCount; ++i) wanted.push_back(kChecks[i].id);
  } else {
    const std::vector<std::string> parts = split_comma(only);
    for (size_t k = 0; k < parts.size(); ++k) {
      bool known = false;
      for (size_t i = 0; i < kCheckCount; ++i) {
        if (parts[k] == kChecks[i].id) known = true;
      }
      if (!known) {
        std::fprintf(stderr, "不认识的检查项：%s\n", parts[k].c_str());
        usage(argv[0], stderr);
        return 2;
      }
    }
    for (size_t i = 0; i < kCheckCount; ++i) {
      for (size_t k = 0; k < parts.size(); ++k) {
        if (parts[k] == kChecks[i].id) {
          wanted.push_back(kChecks[i].id);
          break;
        }
      }
    }
  }
  if (wanted.empty()) {
    std::fprintf(stderr, "没有匹配的检查项：%s\n", only.c_str());
    usage(argv[0], stderr);
    return 2;
  }

  // 先把连接串全部解析一遍：不认识的 scheme 是**用法错误**，在跑任何东西之前
  // 就退 2。本版只覆盖三个后端，别的后端"没测"不许表现为"全绿"。
  std::vector<const dialect*> dialects;
  for (size_t u = 0; u < urls.size(); ++u) {
    const std::string scheme = scheme_of(urls[u]);
    const dialect* d = dialect_for(scheme);
    if (d == nullptr) {
      std::fprintf(stderr,
                   "本版矩阵只覆盖 sqlite / mysql / postgres，不认的连接串：%s"
                   "（scheme=%s）\n",
                   redact_url(urls[u]).c_str(),
                   scheme.empty() ? "空" : scheme.c_str());
      return 2;
    }
    dialects.push_back(d);
  }

  std::vector<backend_result> results;
  size_t scheme_seen[3] = {0, 0, 0};
  for (size_t u = 0; u < urls.size(); ++u) {
    const dialect& d = *dialects[u];
    backend_result br;
    br.scheme = d.scheme;
    br.display = d.display;
    br.url = redact_url(urls[u]);
    size_t slot = 2;
    if (d.scheme == std::string("sqlite")) {
      slot = 0;
    } else if (d.scheme == std::string("mysql")) {
      slot = 1;
    }
    const size_t dup = scheme_seen[slot]++;
    br.label = br.scheme;
    if (dup != 0) br.label += "#" + std::to_string(dup + 1);

    if (!json) {
      std::printf("\n== %s（%s）==\n", br.display.c_str(), br.url.c_str());
    }

    // 预检：先把"驱动没编进来"与"连不上"分开。
    //   驱动不在 → 整列 SKIP，原因照抄 `last_error()`（它会列出试过的库名）。
    //   连不上   → connect 自己 FAIL，其余项也 FAIL（"open 失败，这一项没跑"），
    //             因为调用方给了 URL 就是要它可用。
    {
      uvcpp_db_client pre;
      pre.set_timeout_ms(60000);
      const uvcpp_db_status st = pre.open(urls[u]);
      br.opened = uvcpp::uvcpp_db_ok(st);
      br.open_error = pre.last_error();
      if (st == uvcpp_db_status::NO_DRIVER) {
        br.skipped_reason = std::string("这份构建没有编 ") + d.display +
                            " 后端（open() 回 NO_DRIVER）：" + br.open_error;
      }
    }

    for (size_t i = 0; i < wanted.size(); ++i) {
      outcome o;
      if (!br.skipped_reason.empty()) {
        o = skipped(br.skipped_reason);
      } else if (!br.opened && wanted[i] != "connect") {
        o.v = verdict::FAIL;
        o.detail = "open 失败，这一项没跑：" + br.open_error;
      } else {
        for (size_t k = 0; k < kCheckCount; ++k) {
          if (wanted[i] == kChecks[k].id) {
            o = kChecks[k].run(d, urls[u]);
            break;
          }
        }
      }
      br.items.push_back(o);
      if (!json) {
        std::printf("  %-8s %-4s", wanted[i].c_str(), verdict_name(o.v));
        if (!o.detail.empty()) std::printf("  %s", o.detail.c_str());
        std::printf("\n");
      }
    }
    results.push_back(br);
  }

  int passed = 0, failed = 0, skipped_total = 0;
  for (size_t b = 0; b < results.size(); ++b) {
    for (size_t i = 0; i < results[b].items.size(); ++i) {
      switch (results[b].items[i].v) {
        case verdict::PASS: ++passed; break;
        case verdict::FAIL: ++failed; break;
        case verdict::SKIP: ++skipped_total; break;
      }
    }
  }

  if (json) {
    print_json(wanted, results, passed, failed, skipped_total);
  } else {
    print_matrix(wanted, results);
    std::printf("\n合计：%d PASS / %d FAIL / %d SKIP\n", passed, failed,
                skipped_total);
    if (failed == 0 && passed == 0) {
      // 全 SKIP：什么都没跑到。退出码按约定仍是 0，但这句话必须显眼 ——
      // 一条"什么都没测"的绿是全仓最忌讳的那种。
      std::printf("注意：本次一项都没有真跑（全部 SKIP），这不等于通过。\n");
    }
  }

  return failed == 0 ? 0 : 1;
}

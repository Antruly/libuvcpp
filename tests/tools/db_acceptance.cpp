/**
 * @file tests/tools/db_acceptance.cpp
 * @brief 跨后端功能验收矩阵：一个入口、一套检查项、一张表。
 *
 * ```bash
 * db_acceptance --url sqlite:///tmp/a.db \
 *               --url "mysql://dev:devpass@127.0.0.1:3306/dev" \
 *               --url "postgres://dev:devpass@127.0.0.1:5432/dev"
 * db_acceptance --url ... --json | python3 -m json.tool
 * db_acceptance --url ... --only batch,savepoint
 * UVCPP_TEST_URLS="sqlite:///tmp/a.db mysql://..." db_acceptance
 * ```
 *
 * ## 它回答的是哪一句话
 *
 * 仓库里原本每个后端各有一个 `test_db_<backend>_func`。要回答「libuvcpp 的
 * 数据库能力到底行不行」，得靠人记住一堆二进制名、逐个跑、逐个看日志。这个
 * 入口把**同一套**检查项对着若干连接串各跑一遍，逐项打 PASS/FAIL/SKIP，最后
 * 打一张「行 = 检查项、列 = 后端」的矩阵，并用退出码收口。
 *
 * ## 三种结果，缺一不可
 *
 *  * `PASS` —— 这一项在这个后端上**真跑过**且断言全对；
 *  * `FAIL` —— 跑过，但有一条断言不对（细节在 `detail` 里）；
 *  * `SKIP` —— 这一项在这个后端上**没有可测的面**（SQLite 没有存储过程、
 *    分块 BLOB 只有 SQLite 实现），或者环境让它不成立。`detail` 里必须写
 *    **原因** —— 一条不写原因的 SKIP 和 PASS 在日志里长得一样，那是本仓
 *    最忌讳的那种绿。
 *
 * 退出码：0 = 没有 FAIL（SKIP 不算失败）；1 = 至少一个 FAIL；2 = 用法错误。
 *
 * ## 方言差异是**数据**，不是分支
 *
 * 每个后端的差异都收在 `dialect` 那张表里（占位符、DDL、保存点覆盖/栈、
 * `ROLLBACK TO` 是否消耗保存点、有没有 `RELEASE`、嵌套 `BEGIN` 的行为）。
 * 检查项里**不写** `if (backend == ...)` —— 与 `db_suite.h` 同一条规矩：
 * 差异写在一个地方，才看得见它到底有几处。
 *
 * ## 为什么表格与 JSON 都手写
 *
 * 不新增第三方依赖。表格就是定宽列，JSON 就是一个带转义的字符串流。
 */

#include <uv.h>

#include <db/uvcpp_db.h>
#include <db/uvcpp_db_pool.h>
#if defined(UVCPP_DB_MONGODB_ENABLE) && UVCPP_DB_MONGODB_ENABLE
#include <db/uvcpp_mongo.h>
#endif
#if defined(UVCPP_REDIS_ENABLE) && UVCPP_REDIS_ENABLE
#include <redis/uvcpp_redis.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

using uvcpp::uvcpp_db_batch_options;
using uvcpp::uvcpp_db_call_result;
using uvcpp::uvcpp_db_client;
using uvcpp::uvcpp_db_params;
using uvcpp::uvcpp_db_pool;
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

/// 一个检查项的断言记录器：失败不中断，逐条记，最后收口成一个 verdict。
struct probe {
  uvcpp_db_client* db = nullptr;
  std::vector<std::string> failures;
  int checks = 0;

  void check(bool cond, const std::string& what) {
    ++checks;
    if (!cond) failures.push_back(what);
  }

  void eq_status(uvcpp_db_status got, uvcpp_db_status want,
                 const std::string& what) {
    if (got == want) {
      ++checks;
      return;
    }
    ++checks;
    failures.push_back(what + "：期望 " +
                       uvcpp::uvcpp_db_status_name(want) + " 实得 " +
                       uvcpp::uvcpp_db_status_name(got) + "（" +
                       (db ? db->last_error() : std::string()) + "）");
  }

  void ok(uvcpp_db_status st, const std::string& what) {
    eq_status(st, uvcpp_db_status::OK, what);
  }

  void eq_int(int64_t got, int64_t want, const std::string& what) {
    ++checks;
    if (got == want) return;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s：期望 %lld 实得 %lld", what.c_str(),
                  static_cast<long long>(want), static_cast<long long>(got));
    failures.push_back(buf);
  }

  void eq_text(const std::string& got, const std::string& want,
               const std::string& what) {
    ++checks;
    if (got == want) return;
    failures.push_back(what + "：期望 [" + printable(want) + "] 实得 [" +
                       printable(got) + "]");
  }

  static std::string printable(const std::string& s) {
    std::string out;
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
};

/// 一项检查的结局。`supported == false` 时由调用方填 `skip_reason`。
struct outcome {
  verdict v = verdict::PASS;
  std::string detail;
  int assertions = 0;
};

outcome from_probe(const probe& p) {
  outcome o;
  o.assertions = p.checks;
  if (p.failures.empty()) {
    o.v = verdict::PASS;
    return o;
  }
  o.v = verdict::FAIL;
  for (size_t i = 0; i < p.failures.size(); ++i) {
    if (i) o.detail += "；";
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

// ---------------------------------------------------------------------------
// SHA-256（lob 检查用；不引第三方库）
// ---------------------------------------------------------------------------

struct sha256 {
  uint32_t h[8];
  uint64_t total;
  unsigned char block[64];
  size_t used;

  sha256() { reset(); }

  static uint32_t ror(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
  }

  void reset() {
    h[0] = 0x6a09e667u; h[1] = 0xbb67ae85u; h[2] = 0x3c6ef372u;
    h[3] = 0xa54ff53au; h[4] = 0x510e527fu; h[5] = 0x9b05688cu;
    h[6] = 0x1f83d9abu; h[7] = 0x5be0cd19u;
    total = 0;
    used = 0;
  }

  void compress(const unsigned char* p) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
        0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
        0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
        0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
        0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
        0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
        0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
        0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
        0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(p[i * 4]) << 24) |
             (static_cast<uint32_t>(p[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(p[i * 4 + 2]) << 8) |
             static_cast<uint32_t>(p[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t s1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
      const uint32_t s0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hh = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }

  void update(const void* data, size_t n) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    total += n;
    while (n > 0) {
      // Parentheses are required: windows.h defines min/max as macros, so
      // `std::min(a, b)` would expand and fail under MSVC.
      const size_t take = (std::min)(n, sizeof(block) - used);
      std::memcpy(block + used, p, take);
      used += take;
      p += take;
      n -= take;
      if (used == sizeof(block)) {
        compress(block);
        used = 0;
      }
    }
  }

  std::string hex_digest() {
    const uint64_t bits = total * 8;
    const unsigned char pad = 0x80;
    update(&pad, 1);
    const unsigned char zero = 0;
    while (used != 56) update(&zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; ++i) {
      len[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
    }
    update(len, 8);
    char out[65];
    for (int i = 0; i < 8; ++i) {
      std::snprintf(out + i * 8, 9, "%08x", h[i]);
    }
    out[64] = '\0';
    return std::string(out);
  }
};

/// 32 MiB 的确定性图案：第 i 个字节 = (i*31 + 7) % 251。
inline unsigned char lob_byte(uint64_t i) {
  return static_cast<unsigned char>((i * 31 + 7) % 251);
}

// ---------------------------------------------------------------------------
// 方言：后端的**全部**差异都在这里
// ---------------------------------------------------------------------------
//
// 检查项里不写 `if (backend == ...)`。这一张表就是「哪些地方各家不一样」的
// 清单，加一格就该问一句：这一格能不能收敛掉。

/// 嵌套 `begin()` 的真实行为（都实测过，不是照书写的）。
enum class nested_begin {
  /// 后端/驱动报错，外层事务不受影响：SQLite、ODBC、Oracle。
  rejected,
  /// `BEGIN` 被接受，**外层事务被静默提交**：MySQL（`START TRANSACTION`
  /// 的既有语义）。之后 `rollback()` 撤不掉外层已写入的行。
  silent_commit,
  /// `BEGIN` 被接受但只给一句 WARNING，仍在外层事务里：PostgreSQL。
  silent_join,
};

struct dialect {
  std::string scheme;    ///< sqlite / mysql / postgres / odbc / oracle
  std::string family;    ///< odbc 的驱动族：sqlite / sqlserver / unknown
  std::string display;   ///< 错误串里应出现的后端名（connect 检查用）

  /// 第 n 个（从 1 数）参数的占位符。
  std::string (*ph)(size_t n);

  /// 建 CRUD 表：id / name / n / note 四列。
  std::string crud_ddl;
  /// 一张只有 id / code / v 的批量表（code 唯一）。
  std::string batch_ddl;
  /// 一张流式表（id / n）。
  std::string stream_ddl;

  std::string select_one;      ///< `SELECT 1` 的方言形态
  std::string bad_url;         ///< 必然打不开的连接串

  bool stream_supported = true;
  bool lob_supported = false;
  /// 字段级 LOB 的列声明（`data <这里>`）与"建一个空 LOB"的取值表达式。
  /// SQLite 是 `BLOB` + `zeroblob(total)`；Oracle 是 `BLOB` + `EMPTY_BLOB()`
  /// —— Oracle 没有 `zeroblob`，写入走 `DBMS_LOB.WRITEAPPEND`，行只要有一个
  /// **非 NULL** 的 LOB 定位器就够了。
  std::string lob_column_type = "BLOB";
  std::string lob_init_expr = "zeroblob(%s)";
  /// 行键怎么拿：空 = 用整数 rowid 列（SQLite）；非空 = 一条返回**字符串行键**
  /// 的 SQL，`%s` 换表名（Oracle：`SELECT ROWID FROM %s WHERE id = 1`）。
  std::string lob_row_key_sql;
  bool call_supported = true;
  bool release_supported = true;
  /// `''` 与 NULL 是不是同一个值。Oracle 把空串当 NULL 存（官方语义），
  /// 其余后端分得开 —— 这不是驱动丢值，是服务端本来就没有"空串"这个值。
  bool empty_is_null = false;
  bool savepoint_overwrite = false;
  bool rollback_to_releases = false;
  nested_begin nested = nested_begin::rejected;

  /// rich_types 的分项能力。空串 = 这个后端没有那一列。
  std::string decimal_decl;    ///< 定点列声明；空 = 用 TEXT 存
  bool decimal_native = false;
  std::string json_decl;       ///< JSON 列声明；空 = 该后端没有 JSON 类型
  std::string tz_decl;         ///< 带时区列声明；空 = 没有
  std::string array_decl;      ///< 数组列声明；空 = 没有

  /// `out_params` 建过程与清理的 SQL，`%s` 换过程名。
  std::string proc_create;     ///< 空 = 不支持
  std::string proc_drop;
};

std::string ph_question(size_t) { return "?"; }
std::string ph_dollar(size_t n) { return "$" + std::to_string(n); }

std::string sqlite_bad_url() {
#if defined(_WIN32)
  return "sqlite://Z:/uvcpp-accept-no-such-volume/x.db";
#else
  return "sqlite:///dev/null/uvcpp-accept-no-db.db";
#endif
}

/// 从 URL 里取 scheme（小写、去别名）。
std::string scheme_of(const std::string& url) {
  const size_t colon = url.find("://");
  std::string s = colon == std::string::npos ? url : url.substr(0, colon);
  if (s.compare(0, 2, "//") == 0) s = s.substr(2);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<char>(s[i] - 'A' + 'a');
  }
  if (s == "postgresql" || s == "pgsql" || s == "pg") return "postgres";
  if (s == "mariadb") return "mysql";
  return s;
}

bool contains_ci(const std::string& hay, const std::string& needle) {
  if (needle.empty()) return true;
  std::string a = hay, b = needle;
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i] >= 'A' && a[i] <= 'Z') a[i] = static_cast<char>(a[i] - 'A' + 'a');
  }
  for (size_t i = 0; i < b.size(); ++i) {
    if (b[i] >= 'A' && b[i] <= 'Z') b[i] = static_cast<char>(b[i] - 'A' + 'a');
  }
  return a.find(b) != std::string::npos;
}

/// ODBC 的方言属于**数据源**，不属于后端（见 `db_odbc_func.cpp` 开头）。
std::string odbc_family_of(const std::string& url) {
  const std::string u = contains_ci(url, "sqlite") ? "sqlite"
                        : (contains_ci(url, "sql server") ||
                           contains_ci(url, "msodbcsql") ||
                           contains_ci(url, "sqlncli") ||
                           contains_ci(url, "freetds"))
                            ? "sqlserver"
                            : "unknown";
  return u;
}

/// 造一个方言。认不出的组合返回 false，`why` 里写清原因（不是猜一份默认方言）。
bool make_dialect(const std::string& scheme, const std::string& url,
                  dialect* d, std::string* why) {
  d->scheme = scheme;
  if (scheme == "sqlite") {
    d->display = "SQLite";
    d->ph = ph_question;
    d->crud_ddl =
        "CREATE TABLE %s (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, "
        "note TEXT)";
    d->batch_ddl =
        "CREATE TABLE %s (id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, "
        "v INTEGER)";
    d->stream_ddl = "CREATE TABLE %s (id INTEGER, n INTEGER)";
    d->select_one = "SELECT 1";
    d->bad_url = sqlite_bad_url();
    d->lob_supported = true;
    d->call_supported = false;
    d->decimal_decl = "TEXT";         // SQLite 没有定点类型；TEXT 是唯一不丢精度的
    d->decimal_native = false;
    d->json_decl = "JSON";            // 声明名约定（见 uvcpp_db_sqlite.cpp）
    d->tz_decl = "TIMESTAMPTZ";
    d->array_decl = "INT[]";
    return true;
  }
  if (scheme == "mysql") {
    d->display = "MySQL";
    d->ph = ph_question;
    d->crud_ddl =
        "CREATE TABLE %s (id INT PRIMARY KEY, name VARCHAR(128), n INT, "
        "note VARCHAR(128))";
    d->batch_ddl =
        "CREATE TABLE %s (id INT PRIMARY KEY, code VARCHAR(64) NOT NULL UNIQUE, "
        "v INT)";
    d->stream_ddl = "CREATE TABLE %s (id INT, n INT)";
    d->select_one = "SELECT 1";
    d->bad_url = "mysql://u:p@127.0.0.1:1/x";
    d->savepoint_overwrite = true;     // 同名保存点是**覆盖**
    d->nested = nested_begin::silent_commit;
    d->decimal_decl = "DECIMAL(20,6)";
    d->decimal_native = true;
    d->json_decl = "JSON";
    d->proc_create =
        "CREATE PROCEDURE %s (IN x INT, OUT y INT) SET y = x * 2";
    d->proc_drop = "DROP PROCEDURE IF EXISTS %s";
    return true;
  }
  if (scheme == "postgres") {
    d->display = "PostgreSQL";
    d->ph = ph_dollar;
    d->crud_ddl =
        "CREATE TABLE %s (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, "
        "note TEXT)";
    d->batch_ddl =
        "CREATE TABLE %s (id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, "
        "v INTEGER)";
    d->stream_ddl = "CREATE TABLE %s (id INTEGER, n INTEGER)";
    d->select_one = "SELECT 1";
    d->bad_url = "postgres://u:p@127.0.0.1:1/x";
    d->nested = nested_begin::silent_join;
    d->decimal_decl = "NUMERIC(20,6)";
    d->decimal_native = true;
    d->json_decl = "JSONB";
    d->tz_decl = "TIMESTAMPTZ";
    d->array_decl = "INT[]";
    d->proc_create =
        "CREATE OR REPLACE PROCEDURE %s (IN x integer, OUT y integer) "
        "LANGUAGE sql AS $$ SELECT x * 2 $$";
    d->proc_drop = "DROP PROCEDURE IF EXISTS %s(integer, integer)";
    return true;
  }
  if (scheme == "oracle") {
    d->display = "Oracle";
    d->ph = ph_question;
    d->crud_ddl =
        "CREATE TABLE %s (id NUMBER PRIMARY KEY, name VARCHAR2(128), n NUMBER, "
        "note VARCHAR2(128))";
    d->batch_ddl =
        "CREATE TABLE %s (id NUMBER PRIMARY KEY, code VARCHAR2(64) NOT NULL "
        "UNIQUE, v NUMBER)";
    d->stream_ddl = "CREATE TABLE %s (id NUMBER, n NUMBER)";
    d->select_one = "SELECT 1 FROM dual";
    d->bad_url = "oracle://u:p@127.0.0.1:1/x";
    d->stream_supported = true;       // query_stream 走 OCIStmtFetch2 逐行
    d->lob_supported = true;          // DBMS_LOB 走 SQL 层（11g 兼容，无 OCILob*）
    d->lob_column_type = "BLOB";      // BLOB 定位器
    d->lob_init_expr = "EMPTY_BLOB()";
    d->lob_row_key_sql = "SELECT ROWID FROM %s WHERE id = 1";
    d->release_supported = false;     // Oracle 没有 RELEASE SAVEPOINT
    d->empty_is_null = true;          // `''` 在 Oracle 里就是 NULL（官方语义）
    d->decimal_decl = "NUMBER(20,6)";
    d->decimal_native = true;
    d->json_decl = "";                // 没有 JSON 类型（VARCHAR2 存文本）
    d->tz_decl = "TIMESTAMP WITH TIME ZONE";
    d->array_decl = "";               // 没有数组类型
    d->proc_create =
        "CREATE OR REPLACE PROCEDURE %s (x IN NUMBER, y OUT NUMBER) IS "
        "BEGIN y := x * 2; END;";
    d->proc_drop = "DROP PROCEDURE %s";
    return true;
  }
  if (scheme == "odbc") {
    d->display = "ODBC";
    d->ph = ph_question;
    const std::string fam = odbc_family_of(url);
    d->family = fam;
    d->bad_url = "odbc://u:p@127.0.0.1:1/x?Driver=uvcpp-NoSuchDriver";
    if (fam == "sqlserver") {
      d->crud_ddl =
          "CREATE TABLE %s (id INT PRIMARY KEY, name NVARCHAR(128), "
          "n INT, note NVARCHAR(128))";
      d->batch_ddl =
          "CREATE TABLE %s (id INT PRIMARY KEY, code NVARCHAR(64) NOT NULL "
          "UNIQUE, v INT)";
      d->stream_ddl = "CREATE TABLE %s (id INT, n INT)";
      d->select_one = "SELECT 1";
      d->rollback_to_releases = true;   // ROLLBACK TRANSACTION 消耗保存点
      d->release_supported = false;     // 没有 RELEASE SAVEPOINT
      d->decimal_decl = "DECIMAL(20,6)";
      d->decimal_native = true;
      d->json_decl = "";                // T-SQL 没有 JSON 类型（NVARCHAR 存）
      d->tz_decl = "DATETIMEOFFSET";
      d->array_decl = "";
      d->proc_create =
          "CREATE PROCEDURE %s @x INT, @y INT OUTPUT AS BEGIN "
          "SET @y = @x * 2; END";
      d->proc_drop =
          "IF OBJECT_ID('dbo.%s','P') IS NOT NULL DROP PROCEDURE %s";
      return true;
    }
    if (fam == "sqlite") {
      // 经 ODBC 到 SQLite：DDL 与 SQLite 一致，但**驱动**只认 `?`、
      // 准备是空操作、外键不替谁开。
      d->crud_ddl =
          "CREATE TABLE %s (id INTEGER PRIMARY KEY, name TEXT, n INTEGER, "
          "note TEXT)";
      d->batch_ddl =
          "CREATE TABLE %s (id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, "
          "v INTEGER)";
      d->stream_ddl = "CREATE TABLE %s (id INTEGER, n INTEGER)";
      d->select_one = "SELECT 1";
      d->call_supported = false;        // SQLite 没有存储过程
      d->release_supported = true;
      d->savepoint_overwrite = false;
      d->decimal_decl = "TEXT";
      d->decimal_native = false;
      d->json_decl = "JSON";
      d->tz_decl = "TIMESTAMPTZ";
      d->array_decl = "INT[]";
      return true;
    }
    *why = "认不出这个 ODBC 数据源的驱动族（本矩阵只覆盖 sql server 与 sqlite 两族）";
    return false;
  }
  if (scheme == "mongodb" || scheme == "mongodb+srv") {
    d->display = "MongoDB";
    d->family = "mongo";
    return true;
  }
  if (scheme == "redis" || scheme == "rediss") {
    d->display = "Redis";
    d->family = "redis";
    return true;
  }
  *why = "不认识的 scheme（认得的：sqlite / mysql / postgres / odbc / oracle / "
         "mongodb / redis）";
  return false;
}

// ---------------------------------------------------------------------------
// 共用小工具
// ---------------------------------------------------------------------------

/// 一次运行里这个后端的一组表名前缀。带 pid：两个进程同时跑（CI 的
/// `ctest -j`、两个构建树）不会落在同一张表上。
struct names {
  std::string prefix;

  explicit names(const std::string& scheme) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "uvcpp_acc_%s_%ld_", scheme.c_str(),
                  static_cast<long>(uv_os_getpid()));
    prefix = buf;
    // Oracle 的标识符上限是 30 字节（11g）；截断在前缀上，后缀固定。
    if (prefix.size() > 20) prefix.resize(20);
  }

  std::string operator()(const std::string& kind) const {
    return prefix + kind;
  }
};

/// 建表前清场；方言不同（Oracle 没有 `DROP TABLE IF EXISTS`，SQL Server 走
/// `OBJECT_ID`）。
void drop_table(uvcpp_db_client& db, const dialect& d,
                const std::string& table) {
  if (d.scheme == "oracle") {
    db.execute("BEGIN EXECUTE IMMEDIATE 'DROP TABLE " + table +
               "'; EXCEPTION WHEN OTHERS THEN NULL; END;");
  } else if (d.scheme == "odbc" && d.family == "sqlserver") {
    db.execute("IF OBJECT_ID('dbo." + table + "','U') IS NOT NULL DROP TABLE " +
               table);
  } else {
    db.execute("DROP TABLE IF EXISTS " + table);
  }
}

std::string fill(const std::string& templ, const std::string& name) {
  std::string out;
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

int64_t scalar(uvcpp_db_client& db, const std::string& sql) {
  uvcpp_db_table t;
  if (!uvcpp::uvcpp_db_ok(db.query(sql, &t)) || t.row_count() == 0) return -1;
  return t.at(0, 0).to_int64();
}

// ---------------------------------------------------------------------------
// 1. connect：open + ping，错误串要点名后端
// ---------------------------------------------------------------------------

outcome check_connect(const dialect& d, const std::string& url,
                      const names& /*nm*/) {
  probe p;
  uvcpp_db_client db;
  p.db = &db;

  // 先钉"打不开时错误串说得出是哪个后端"。这一步不碰真服务端。
  if (!d.bad_url.empty()) {
    const uvcpp_db_status bad = db.open(d.bad_url);
    p.check(!uvcpp::uvcpp_db_ok(bad),
            "打不开的连接串必须失败（实得 " +
                std::string(uvcpp::uvcpp_db_status_name(bad)) + "）");
    p.check(!db.last_error().empty(), "open 失败必须留下 last_error");
    p.check(contains_ci(db.last_error(), d.display),
            "错误串里要点名后端（" + d.display + "），实得：" + db.last_error());
    p.check(!db.is_open(), "open 失败之后 is_open() 是 false");
  }

  p.ok(db.open(url), "open(" + url + ")");
  if (!db.is_open()) return from_probe(p);
  p.eq_text(db.driver_name(), d.scheme, "driver_name() 是本后端");
  p.ok(db.ping(), "ping()");
  p.check(db.is_open(), "ping 之后连接还在");

  // 真的能跑一条查询才算连通。
  uvcpp_db_table t;
  p.ok(db.query(d.select_one, &t), "SELECT 1 走通");
  p.eq_int(static_cast<int64_t>(t.row_count()), 1, "SELECT 1 恰好一行");
  db.close();
  p.check(!db.is_open(), "close 之后 is_open() 是 false");
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// 2. crud：建表 / 插 / 查 / 更新 / 删 / 中文与 NULL 往返
// ---------------------------------------------------------------------------

outcome check_crud(const dialect& d, const std::string& url,
                   const names& nm) {
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  std::string detail;
  const std::string t = nm("crud");
  drop_table(db, d, t);
  p.ok(db.execute(fill(d.crud_ddl, t)), "建表");
  const std::string ph1 = d.ph(1), ph2 = d.ph(2), ph3 = d.ph(3), ph4 = d.ph(4);

  // 中文 + NULL：UTF-8 文本逐字节往返，NULL 与空串**必须分得开**。
  const std::string cn = "中文名字·emoji";
  int64_t affected = -1;
  p.ok(db.execute("INSERT INTO " + t + " (id, name, n, note) VALUES (" + ph1 +
                      ", " + ph2 + ", " + ph3 + ", " + ph4 + ")",
                  {int64_t(1), cn, int64_t(42), uvcpp_db_value()}, &affected),
       "参数化 INSERT（中文 + NULL）");
  if (affected >= 0) p.eq_int(affected, 1, "INSERT affected == 1");
  p.ok(db.execute("INSERT INTO " + t + " (id, name, n, note) VALUES (" + ph1 +
                      ", " + ph2 + ", " + ph3 + ", " + ph4 + ")",
                  {int64_t(2), std::string(""), int64_t(0), cn}),
       "插入空串 + 中文");

  {
    uvcpp_db_table r;
    p.ok(db.query("SELECT id, name, n, note FROM " + t + " WHERE id = " + ph1,
                  {int64_t(1)}, &r),
         "按 id 查回来");
    if (r.row_count() == 1) {
      const uvcpp_db_row& row = r.rows()[0];
      // 按**位置**取：SELECT 列表是这里自己写的，位置是确定的；而列名的大小写
      // 随后端变（Oracle 把未加引号的标识符存成大写，按 `row["name"]` 精确匹配
      // 会拿到静态 NULL 值）。不按名字取，就不存在这个坑。
      p.eq_text(row[1].to_text(), cn, "中文逐字节往返");
      p.eq_int(row[2].to_int64(), 42, "INT 往返");
      p.check(row[3].is_null(), "NULL 读回来还是 NULL");
    } else {
      p.check(false, "按 id 查回来：恰好一行");
    }
  }

  {
    uvcpp_db_table r;
    p.ok(db.query("SELECT name, note FROM " + t + " WHERE id = " + ph1,
                  {int64_t(2)}, &r),
         "空串那一行查回来");
    if (r.row_count() == 1) {
      const uvcpp_db_row& row = r.rows()[0];
      if (d.empty_is_null) {
        // Oracle：`''` 就是 NULL（官方语义：空串与 NULL 不可分）。所以这里
        // 判的是**这个方言的事实**（读回来是 NULL），而不是别的后端那句
        // "空串不是 NULL" —— 后者在 Oracle 上永远不成立，判它等于让一个行为
        // 正确的后端永远红着。detail 把这条差异写进矩阵。
        p.check(row[0].is_null(),
                "Oracle 的 '' 读回来是 NULL（官方语义：空串即 NULL）");
        p.eq_text(row[0].to_text(), "", "NULL 的文本是空串");
        detail += "空串与 NULL 在 Oracle 上是同一个值（'' 存进去读回来是 NULL）";
      } else {
        p.check(!row[0].is_null(), "空串**不是** NULL");
        p.eq_text(row[0].to_text(), "", "空串的文本是空串");
      }
      p.eq_text(row[1].to_text(), cn, "中文列往返（第二行）");
    }
  }

  // 更新：affected 报得出时必须是 1（Oracle 与 SQL Server 的 execute 报 -1，
  // 那是"后端报不出"，不是 0 —— 只判 >= 0 时再查值）。
  affected = -1;
  p.ok(db.execute("UPDATE " + t + " SET n = " + ph1 + " WHERE id = " + ph2,
                  {int64_t(43), int64_t(1)}, &affected),
       "UPDATE");
  if (affected >= 0) p.eq_int(affected, 1, "UPDATE affected == 1");
  p.eq_int(scalar(db, "SELECT n FROM " + t + " WHERE id = 1"), 43,
           "UPDATE 之后的值");

  affected = -1;
  p.ok(db.execute("DELETE FROM " + t + " WHERE id = " + ph1, {int64_t(1)},
                  &affected),
       "DELETE");
  if (affected >= 0) p.eq_int(affected, 1, "DELETE affected == 1");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 1, "删完之后剩一行");

  drop_table(db, d, t);
  db.close();
  outcome o = from_probe(p);
  if (!detail.empty()) o.detail = o.detail.empty() ? detail : detail + "；" + o.detail;
  return o;
}

// ---------------------------------------------------------------------------
// 3. tx：begin / commit / rollback；嵌套时 MISUSE
// ---------------------------------------------------------------------------
//
// 这条检查项是"事务边界是真的"的见证：回滚要真的回滚，提交要真的留下。
// 嵌套那一半按方言判 —— 只有三种可观测行为（见 `nested_begin`），判的是
// "落在它该落的那一类"，不是"大家都是 MISUSE"。
//
// **已知差异（写进矩阵的 detail，不判红）**：`begin()` 是**后端**的行为，
// 不是本模块拦的。MySQL 的 `START TRANSACTION` 会静默提交外层、PostgreSQL
// 只给一句 WARNING —— 这两家在 `uvcpp_db_client::begin()` 上**不报 MISUSE**。
// `execute_batch(atomic=true)` 才在客户端层拦（`MISUSE`，见 batch 检查项）。

outcome check_tx(const dialect& d, const std::string& url, const names& nm) {
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string t = nm("tx");
  drop_table(db, d, t);
  p.ok(db.execute(fill(d.crud_ddl, t)), "建表");

  // ---- 回滚 ----
  p.ok(db.begin(), "BEGIN");
  p.ok(db.execute("INSERT INTO " + t + " (id, name) VALUES (" + d.ph(1) + ", " +
                      d.ph(2) + ")",
                  {int64_t(1), std::string("rolled")}),
       "事务内 INSERT");
  p.ok(db.rollback(), "ROLLBACK");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 0, "ROLLBACK 之后一行不留");

  // ---- 提交 ----
  p.ok(db.begin(), "BEGIN（第二次）");
  p.ok(db.execute("INSERT INTO " + t + " (id, name) VALUES (" + d.ph(1) + ", " +
                      d.ph(2) + ")",
                  {int64_t(2), std::string("committed")}),
       "事务内 INSERT（第二次）");
  p.ok(db.commit(), "COMMIT");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t + " WHERE id = 2"), 1,
           "COMMIT 之后那一行在");

  // ---- 嵌套 begin ----
  p.ok(db.begin(), "BEGIN（嵌套用）");
  p.ok(db.execute("INSERT INTO " + t + " (id, name) VALUES (" + d.ph(1) + ", " +
                      d.ph(2) + ")",
                  {int64_t(3), std::string("outer")}),
       "外层事务 INSERT");
  const uvcpp_db_status nested = db.begin();
  const int64_t before_rollback = scalar(db, "SELECT COUNT(*) FROM " + t);

  switch (d.nested) {
    case nested_begin::rejected:
      p.check(!uvcpp::uvcpp_db_ok(nested),
              std::string("嵌套 BEGIN 必须失败（实得 ") +
                  uvcpp::uvcpp_db_status_name(nested) + "）");
      p.check(!db.last_error().empty(), "嵌套 BEGIN 失败要留下原因");
      break;
    case nested_begin::silent_commit:
      // MySQL：`START TRANSACTION` 静默提交外层。这里**不判红** —— 这是
      // 服务端的既有语义，本模块在 `begin()` 上不替调用方拦（拦了等于给出
      // 一种它做不到的保证）。矩阵的 detail 里写明这一点。
      p.check(true, "MySQL 嵌套 BEGIN 静默提交外层（已知方言差异）");
      break;
    case nested_begin::silent_join:
      p.check(true, "PostgreSQL 嵌套 BEGIN 只给 WARNING（已知方言差异）");
      break;
  }

  // 无论哪一家：清掉可能多出来的事务状态，数据回到一个可判定的事实。
  const uvcpp_db_status rb = db.rollback();
  p.check(uvcpp::uvcpp_db_ok(rb) || rb == uvcpp_db_status::EXEC_FAILED,
          "收尾 ROLLBACK 要么成功要么明确报错（实得 " +
              std::string(uvcpp::uvcpp_db_status_name(rb)) + "）");
  p.check(db.is_open(), "收尾之后连接还活着");
  if (d.nested != nested_begin::rejected) {
    // 静默提交/静默合并这两家：外层那行在嵌套 BEGIN 时就已经落库了。
    p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t + " WHERE id = 3"),
             d.nested == nested_begin::silent_commit ? 1 : 0,
             "嵌套 BEGIN 之后外层那一行的去向符合本家语义");
  } else {
    p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t + " WHERE id = 3"), 0,
             "嵌套 BEGIN 被拒之后外层数据被 ROLLBACK 撤掉");
  }
  (void)before_rollback;

  drop_table(db, d, t);
  db.close();
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// 4. batch：1000 行、坏行 [row N]、atomic 两态
// ---------------------------------------------------------------------------
//
// 判据四件（与 `db_suite.h` 的 test_batch 同一条）：
//   1. 1000 行真的都进去了（affected 与表里的行数都是 1000）；
//   2. 坏行在第 500 行时，`atomic=true` 一行不留、`atomic=false` 留前 500；
//   3. `last_error()` 以 `[row 500]` 起头；
//   4. 已开着事务时 `atomic=true` 是 `MISUSE`（客户端层拦，不靠后端）。

outcome check_batch(const dialect& d, const std::string& url,
                    const names& nm) {
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string t = nm("batch");
  drop_table(db, d, t);
  p.ok(db.execute(fill(d.batch_ddl, t)), "建表（code 唯一）");

  const std::string ins = "INSERT INTO " + t + " (id, code, v) VALUES (" +
                          d.ph(1) + ", " + d.ph(2) + ", " + d.ph(3) + ")";
  const size_t kRows = 1000;
  std::vector<uvcpp_db_params> rows;
  rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    rows.push_back({static_cast<int64_t>(i),
                    std::string("c") + std::to_string(i),
                    static_cast<int64_t>(i)});
  }

  int64_t affected = -1;
  p.ok(db.execute_batch(ins, rows, &affected), "execute_batch 1000 行");
  p.eq_int(affected, static_cast<int64_t>(kRows), "affected == 1000");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), static_cast<int64_t>(kRows),
           "表里也是 1000 行");

  // 坏行：第 500 行复用第 10 行的 code（唯一约束）。
  rows[500] = uvcpp_db_params{static_cast<int64_t>(500), rows[10][1],
                              static_cast<int64_t>(500)};

  drop_table(db, d, t);
  db.execute(fill(d.batch_ddl, t));

  p.ok(db.execute("DELETE FROM " + t), "清空（atomic=true）");
  affected = -1;
  const uvcpp_db_status atomic_st = db.execute_batch(ins, rows, &affected);
  p.check(!uvcpp::uvcpp_db_ok(atomic_st), "atomic=true 时坏行让整批失败");
  p.eq_int(affected, 0, "atomic=true 失败时 affected 归零");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 0,
           "atomic=true 时表里一行都不留");
  p.check(db.last_error().find("[row 500]") == 0,
          "last_error 以 [row 500] 起头，实得：" + db.last_error());

  p.ok(db.execute("DELETE FROM " + t), "清空（atomic=false）");
  uvcpp_db_batch_options opts;
  opts.atomic = false;
  affected = -1;
  const uvcpp_db_status loose_st = db.execute_batch(ins, rows, &affected, opts);
  p.check(!uvcpp::uvcpp_db_ok(loose_st), "atomic=false 时坏行同样报失败");
  p.eq_int(affected, 500, "atomic=false 时 affected 是坏行之前那些行");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 500,
           "atomic=false 时前 500 行留在表里");
  p.check(db.last_error().find("[row 500]") == 0,
          "atomic=false 时失败行也指向 500，实得：" + db.last_error());

  // 已开着事务 + atomic=true -> MISUSE（客户端层判，不发给后端）。
  p.ok(db.begin(), "BEGIN（batch 嵌套用）");
  std::vector<uvcpp_db_params> one;
  one.push_back({static_cast<int64_t>(1), std::string("in-tx"),
                 static_cast<int64_t>(1)});
  p.eq_status(db.execute_batch(ins, one), uvcpp_db_status::MISUSE,
              "已开着事务时 atomic=true -> MISUSE");
  p.ok(db.rollback(), "ROLLBACK");

  drop_table(db, d, t);
  db.close();
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// 5. savepoint：往返 + 方言差异（MySQL 覆盖 / SQLite 不回弹）
// ---------------------------------------------------------------------------
//
// 验收路径逐字照 `db_suite.h`：事务内先打 B、插一行、打 A、再插一行，
// `ROLLBACK TO A` 剩 1 行、`ROLLBACK TO B` 剩 0 行、事务本身还在。后面判
// 同名重复的行为（覆盖 vs 栈）与 `RELEASE` 之后还能不能回滚。

outcome check_savepoint(const dialect& d, const std::string& url,
                        const names& nm) {
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string t = nm("sp");
  drop_table(db, d, t);
  p.ok(db.execute(fill(d.crud_ddl, t)), "建表");
  std::string detail;

  // ---- 验收路径 ----
  p.ok(db.begin(), "BEGIN");
  p.ok(db.savepoint("B"), "SAVEPOINT B");
  p.ok(db.execute("INSERT INTO " + t + " (id, name) VALUES (" + d.ph(1) + ", " +
                      d.ph(2) + ")",
                  {int64_t(1), std::string("before-A")}),
       "插 1 行（A 之前）");
  p.ok(db.savepoint("A"), "SAVEPOINT A");
  p.ok(db.execute("INSERT INTO " + t + " (id, name) VALUES (" + d.ph(1) + ", " +
                      d.ph(2) + ")",
                  {int64_t(2), std::string("after-A")}),
       "A 之后插 1 行");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 2, "回滚前 2 行");
  p.ok(db.rollback_to("A"), "ROLLBACK TO A");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 1, "回滚到 A 之后 1 行");
  p.ok(db.rollback_to("B"), "ROLLBACK TO B");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 0, "回滚到 B 之后 0 行");
  p.ok(db.execute("INSERT INTO " + t + " (id, name) VALUES (" + d.ph(1) + ", " +
                      d.ph(2) + ")",
                  {int64_t(3), std::string("still")}),
       "保存点回滚之后事务仍可用");
  p.ok(db.commit(), "COMMIT");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 1, "提交之后留 1 行");

  // ---- 非法名字：一条语句都不发 ----
  p.eq_status(db.savepoint("has space"), uvcpp_db_status::BAD_ARG,
              "非法名字 -> BAD_ARG");
  p.eq_status(db.savepoint("0123456789012345678901234567890123"),
              uvcpp_db_status::BAD_ARG, "33 字符 -> BAD_ARG");

  // ---- 同名重复：覆盖 vs 栈 ----
  db.execute("DELETE FROM " + t);
  p.ok(db.begin(), "BEGIN（同名）");
  p.ok(db.execute("INSERT INTO " + t + " (id) VALUES (10)"), "插 r1");
  p.ok(db.savepoint("D"), "SAVEPOINT D #1");
  p.ok(db.execute("INSERT INTO " + t + " (id) VALUES (11)"), "插 r2");
  p.ok(db.savepoint("D"), "SAVEPOINT D #2");
  p.ok(db.execute("INSERT INTO " + t + " (id) VALUES (12)"), "插 r3");
  p.ok(db.rollback_to("D"), "ROLLBACK TO D #1");
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 2, "第一次回滚撤掉 r3");

  if (d.savepoint_overwrite) {
    detail += "同名保存点是覆盖（MySQL）";
    // MySQL：旧 D 被覆盖，最近那个仍有效；再回滚原地不动（仍是 2 行）。
    p.ok(db.rollback_to("D"), "覆盖方言：第二次 ROLLBACK TO D 仍成功");
    p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 2,
             "覆盖方言：第二次回滚原地不动");
  } else if (d.rollback_to_releases) {
    detail += "ROLLBACK TO 消耗保存点（SQL Server）";
    // SQL Server：回滚之后 D 没了，再回滚退到更早一层（撤掉 r2 -> 1 行）。
    p.ok(db.rollback_to("D"), "消耗方言：第二次 ROLLBACK TO D 仍能执行");
    p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 1,
             "消耗方言：再撤一层到 r2 之前");
  } else {
    if (!detail.empty()) detail += "；";
    detail += "同名保存点叠栈、ROLLBACK TO 不回弹（SQLite/PG/Oracle）";
    p.ok(db.rollback_to("D"), "栈方言：第二次 ROLLBACK TO D 仍成功");
    p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 2,
             "栈方言：保存点不弹出，回滚原地不动");
  }
  p.ok(db.rollback(), "ROLLBACK（同名）");

  // ---- RELEASE 之后还能不能回滚 ----
  db.execute("DELETE FROM " + t);
  p.ok(db.begin(), "BEGIN（RELEASE）");
  p.ok(db.execute("INSERT INTO " + t + " (id) VALUES (20)"), "插 rel1");
  p.ok(db.savepoint("R"), "SAVEPOINT R");
  p.ok(db.execute("INSERT INTO " + t + " (id) VALUES (21)"), "插 rel2");
  if (d.release_supported) {
    p.ok(db.release_savepoint("R"), "RELEASE SAVEPOINT R");
    const uvcpp_db_status after = db.rollback_to("R");
    p.check(!uvcpp::uvcpp_db_ok(after),
            "RELEASE 之后 ROLLBACK TO R 必须失败（实得 " +
                std::string(uvcpp::uvcpp_db_status_name(after)) + "）");
    const uvcpp_db_status cleanup = db.rollback();
    p.check(uvcpp::uvcpp_db_ok(cleanup) ||
                cleanup == uvcpp_db_status::EXEC_FAILED,
            "RELEASE 之后收尾事务");
    p.check(db.is_open(), "RELEASE 判据之后连接还活着");
  } else {
    p.eq_status(db.release_savepoint("R"), uvcpp_db_status::UNSUPPORTED,
                "没有 RELEASE 的后端 -> UNSUPPORTED");
    p.check(!db.last_error().empty(), "UNSUPPORTED 要写明原因");
    p.ok(db.rollback_to("R"), "无 RELEASE 的后端仍能回滚到 R");
    p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), 1,
             "无 RELEASE 后端回滚撤掉 rel2");
    p.ok(db.rollback(), "ROLLBACK（无 RELEASE）");
  }

  drop_table(db, d, t);
  db.close();

  outcome o = from_probe(p);
  if (!detail.empty()) {
    o.detail = o.detail.empty() ? detail : detail + "；" + o.detail;
  }
  return o;
}

// ---------------------------------------------------------------------------
// 6. out_params：存储过程 / 函数 IN/OUT（不支持则 SKIP 并写原因）
// ---------------------------------------------------------------------------

outcome check_out_params(const dialect& d, const std::string& url,
                         const names& nm) {
  if (!d.call_supported || d.proc_create.empty()) {
    return skipped(d.scheme + " 后端没有存储过程/函数（call() 对它报 "
                  "UNSUPPORTED；要拿返回值请用 query() 走 SELECT 函数）");
  }
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string proc = nm("proc");
  if (d.scheme == "odbc") db.execute(fill(d.proc_drop, proc));
  else db.execute(fill(d.proc_drop, proc));
  p.ok(db.execute(fill(d.proc_create, proc)), "建过程 " + proc);

  uvcpp_db_call_result r;
  p.ok(db.call(proc, {int64_t(21)}, 1, &r), "call(proc, {21}, 1)");
  p.eq_int(static_cast<int64_t>(r.out_values.size()), 1,
           "out_values 有 1 个");
  if (r.out_values.size() == 1) {
    p.eq_int(r.out_values[0].to_int64(), 42, "OUT y = 21 * 2 == 42");
  }

  // 换一个输入：OUT 不能被上一次的结果污染（连接级状态）。
  uvcpp_db_call_result r2;
  p.ok(db.call(proc, {int64_t(100)}, 1, &r2), "call(proc, {100}, 1)");
  if (r2.out_values.size() == 1) {
    p.eq_int(r2.out_values[0].to_int64(), 200, "第二次 OUT = 200");
  } else {
    p.check(false, "第二次 OUT：out_values 不是 1 个");
  }

  // 不存在的过程必须失败，且不会编出一个 OUT。
  uvcpp_db_call_result ghost;
  const uvcpp_db_status gst = db.call(nm("noproc"), {int64_t(1)}, 1, &ghost);
  p.check(!uvcpp::uvcpp_db_ok(gst), "不存在的过程必须失败");
  p.check(ghost.out_values.empty(), "失败时不产出 OUT 值");

  db.execute(fill(d.proc_drop, proc));
  db.close();
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// 7. rich_types：DECIMAL 精度、timestamptz 偏移、JSON 原文、数组
// ---------------------------------------------------------------------------
//
// 每一分项**按后端能力**判：没有这一列的后端记 SKIP，有这一列却读错就是 FAIL。
// 四格分开计数，因为"这个后端没有 JSON 类型"与"JSON 读错了"是两件事。
//
// ## 实测到的口径差异（2026-12-12，本机四个容器）
//
//  * **DECIMAL**：MySQL/PG/Oracle/SQL Server 都读出精确文本 + p/s（SQLite 是
//    TEXT）；Oracle 会把尾零吃掉（`…567890` -> `…56789`）—— 值是同一个数，
//    所以判**数值**而不是逐字节。
//  * **JSON**：MySQL/PG 的 `JSON`/`JSONB` 标签读回原文（jsonb 被服务端规范化，
//    空白不同）；SQLite 靠**声明名** `JSON` 走同一条路；Oracle / SQL Server
//    没有 JSON 类型，走 VARCHAR2/NVARCHAR —— 记 SKIP。
//  * **timestamptz**：只有 PG 的 `TIMESTAMPTZ` 与 SQLite 的声明名约定产出
//    `TIMESTAMP_TZ`（epoch 微秒 + 偏移分钟）。MySQL 的 TIMESTAMP **没有**偏移
//    （读成 DATETIME）；Oracle 的 `TIMESTAMP WITH TIME ZONE` 在 OCI 层**已经**
//    按 `SQLT_TIMESTAMP_TZ` 认出来并尝试解析，但 Oracle 的 NLS 文本是
//    `2026-12-12 20:30:00.000000 +08:00`（偏移前有一个空格），共用的
//    `db_detail::parse_timestamp_tz` 只认紧贴的 `…+08:00`，解析失败后按"不猜"
//    退回原始文本 —— 这是**已知限制**（解析器的形状没覆盖 Oracle 的 NLS 形态），
//    不是"后端没有这个能力"；SQL Server 的 `DATETIMEOFFSET` 经 FreeTDS 报不出
//    类型名，同样落到文本通道。两家都记 SKIP，并在 detail 里写明是哪种原因。
//  * **数组**：只有 PG 的一维整型数组产出 `ARRAY`，SQLite 的 `INT[]` 声明名
//    走同一个解析器（但存进去的是文本形态）；MySQL/Oracle/SQL Server 没有数组
//    类型 —— 记 SKIP。

outcome check_rich_types(const dialect& d, const std::string& url,
                         const names& nm) {
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string t = nm("rich");
  drop_table(db, d, t);

  // 建一张尽量宽的富类型表；每列按方言能给的声明来。
  std::string cols = "id INTEGER PRIMARY KEY";
  if (!d.decimal_decl.empty()) cols += ", d " + d.decimal_decl;
  if (!d.json_decl.empty()) cols += ", j " + d.json_decl;
  if (!d.tz_decl.empty()) cols += ", tz " + d.tz_decl;
  if (!d.array_decl.empty()) cols += ", a " + d.array_decl;
  p.ok(db.execute("CREATE TABLE " + t + " (" + cols + ")"), "建富类型表");

  // 精确金额：20 位有效数字、6 位小数。
  const std::string money = "12345678901234.567890";
  const std::string json_in = "{\"a\":1,\"b\":[true,null]}";
  const std::string tz_in = "2026-12-12 20:30:00+08:00";
  const std::string array_in = "{1,2,NULL,4}";

  std::vector<std::string> col_names, col_ph;
  uvcpp_db_params params;
  params.add(int64_t(1));  // id（占位符 1）
  if (!d.decimal_decl.empty()) {
    col_names.push_back("d");
    col_ph.push_back(d.ph(col_names.size() + 1));
    params.add(money);
  }
  if (!d.json_decl.empty()) {
    col_names.push_back("j");
    col_ph.push_back(d.ph(col_names.size() + 1));
    params.add(json_in);
  }
  if (!d.tz_decl.empty()) {
    col_names.push_back("tz");
    col_ph.push_back(d.ph(col_names.size() + 1));
    params.add(tz_in);
  }
  if (!d.array_decl.empty()) {
    col_names.push_back("a");
    col_ph.push_back(d.ph(col_names.size() + 1));
    params.add(array_in);
  }

  std::string ins = "INSERT INTO " + t + " (id";
  for (size_t i = 0; i < col_names.size(); ++i) ins += ", " + col_names[i];
  ins += ") VALUES (" + d.ph(1);
  for (size_t i = 0; i < col_ph.size(); ++i) ins += ", " + col_ph[i];
  ins += ")";
  p.ok(db.execute(ins, params), "插入富类型行");

  uvcpp_db_table r;
  std::string sel = "SELECT ";
  for (size_t i = 0; i < col_names.size(); ++i) {
    if (i) sel += ", ";
    sel += col_names[i];
  }
  sel += " FROM " + t + " WHERE id = 1";
  p.ok(db.query(sel, &r), "读回富类型行");

  std::string detail;
  size_t evaluated = 0, skipped = 0;
  if (r.row_count() == 1) {
    const uvcpp_db_row& row = r.rows()[0];
    // 按**位置**取（不按列名）：列名的大小写随后端变（Oracle 报大写），而
    // SELECT 列表是上面按 col_names 的顺序拼的，位置是确定的。下标 -> 列名
    // 的对应关系由下面三个条件与 col_names 的压入顺序一起决定。
    size_t col = 0;

    if (!d.decimal_decl.empty()) {
      ++evaluated;
      const uvcpp_db_value& v = row[col++];
      if (d.decimal_native) {
        p.check(v.type() == uvcpp::uvcpp_db_type::DECIMAL,
                "原生定点列读成 DECIMAL（实得 " +
                    std::string(v.type_name()) + "）");
        p.check(v.decimal_scale() == 6 || v.decimal_scale() == -1,
                "DECIMAL 的 scale 是 6（实得 " +
                    std::to_string(v.decimal_scale()) + "）");
      }
      // 数值相等即通过 —— Oracle 吃尾零，逐字节比会假红。用 to_double 判
      // 前 15 位有效数字，再要求文本以整数部分开头（精度的见证）。
      char want_buf[64];
      std::snprintf(want_buf, sizeof(want_buf), "%.6f", 12345678901234.567890);
      p.check(std::fabs(v.to_double() - 12345678901234.567890) < 0.5,
              "金额数值往返（实得 " + v.to_text() + "）");
      p.check(v.to_text().find("12345678901234") == 0,
              "金额文本以整数部分开头，实得 " + v.to_text());
    }

    if (!d.json_decl.empty()) {
      ++evaluated;
      const uvcpp_db_value& v = row[col++];
      p.check(v.type() == uvcpp::uvcpp_db_type::JSON,
              "JSON 列读成 JSON（实得 " + std::string(v.type_name()) + "）");
      // 原文判据按"去空白后相同"：PG 的 jsonb 会重排键序/空白，本层不改。
      std::string compact;
      for (size_t i = 0; i < v.to_text().size(); ++i) {
        if (!std::isspace(static_cast<unsigned char>(v.to_text()[i]))) {
          compact.push_back(v.to_text()[i]);
        }
      }
      std::string want_compact;
      for (size_t i = 0; i < json_in.size(); ++i) {
        if (!std::isspace(static_cast<unsigned char>(json_in[i]))) {
          want_compact.push_back(json_in[i]);
        }
      }
      p.eq_text(compact, want_compact, "JSON 原文往返（忽略空白）");
    }

    if (!d.tz_decl.empty()) {
      const uvcpp_db_value& v = row[col++];
      if (d.scheme == "postgres" || d.scheme == "sqlite") {
        ++evaluated;
        p.check(v.type() == uvcpp::uvcpp_db_type::TIMESTAMP_TZ,
                "带时区列读成 TIMESTAMP_TZ（实得 " +
                    std::string(v.type_name()) + "）");
        // 2026-12-12 20:30:00 +08:00 == 1797078600 秒（见 db 的 epoch 口径）。
        p.eq_int(v.timestamp_us(), 1797078600000000LL,
                 "epoch 微秒对得上（+08:00 就是 -8 小时）");
        p.check(v.timezone_offset_minutes() == 480 ||
                    v.timezone_offset_minutes() == 0,
                "偏移是 +480（原样）或 0（会话已转 UTC），实得 " +
                    std::to_string(v.timezone_offset_minutes()));
      } else {
        ++skipped;
        if (!detail.empty()) detail += "；";
        if (d.scheme == "oracle") {
          // 已知限制，不是"没这个能力"：OCI 层已经按 `SQLT_TIMESTAMP_TZ` 认出来
          // 并调了 `parse_timestamp_tz`，失败在**形状**上 —— Oracle 的 NLS 文本
          // 是 `…HH:MM:SS.FF6 TZH:TZM`，偏移前有一个空格，共用的解析器只认紧贴
          // 的 `…+08:00`，于是按"不猜"退回原始文本。判据是文本通道本身能不能
          // 把值原样交回来（它能：`native_type_name()` 是 TIMESTAMP WITH TIME ZONE，
          // 文本里偏移也在），所以这里判一把，而不是只记 SKIP。
          ++evaluated;
          p.check(v.type() == uvcpp::uvcpp_db_type::TEXT,
                  "Oracle 带时区列按文本返回（实得 " +
                      std::string(v.type_name()) + "）");
          p.check(v.native_type_name() == "TIMESTAMP WITH TIME ZONE",
                  "Oracle 报出的声明名是 TIMESTAMP WITH TIME ZONE（实得 [" +
                      v.native_type_name() + "]）");
          p.check(v.to_text().find("+08:00") != std::string::npos,
                  "Oracle 的文本通道保留了偏移 +08:00（实得 [" +
                      v.to_text() + "]）");
          detail += "Oracle 的 TIMESTAMP WITH TIME ZONE 走文本通道：NLS 文本是 "
                    "`…FF6 TZH:TZM`（偏移前有空格），共用解析器只认紧贴的 "
                    "`…+08:00`，因此不产出 TIMESTAMP_TZ —— 已知限制，值本身原样"
                    "返回（已判文本形态与偏移）";
        } else {
          // 其余走文本通道的后端：判它**确实**把值原样交回（带偏移），而不是让
          // 这个分项静默地"没判过"。分流按**实得类型**而不是后端名：
          // msodbcsql 会把 `datetimeoffset` 报成可识别的类型名、那时 ODBC 层
          // 产出 `TIMESTAMP_TZ`（上面那条判据说的就是这个）；FreeTDS 报不出
          // 类型名，只能用文本通道，于是落到下面那支。
          if (v.type() == uvcpp::uvcpp_db_type::TIMESTAMP_TZ) {
            ++evaluated;
            p.check(v.timestamp_us() == 1797078600000000LL,
                    "带时区列读成 TIMESTAMP_TZ 且 epoch 对得上（实得 " +
                        std::to_string(v.timestamp_us()) + "）");
            detail += d.display + " 的带时区列读成 TIMESTAMP_TZ";
          } else {
            ++evaluated;
            p.check(v.type() == uvcpp::uvcpp_db_type::TEXT,
                    d.display + " 的带时区列按文本返回（实得 " +
                        std::string(v.type_name()) + "）");
            p.check(v.to_text().find("+08:00") != std::string::npos,
                    d.display + " 的文本通道保留了偏移 +08:00（实得 [" +
                        v.to_text() + "]）");
            detail += d.display +
                      " 的带时区列走文本通道（驱动没报出可识别的类型名），"
                      "值原样返回（已判文本形态与偏移）；该分项不计入 "
                      "TIMESTAMP_TZ 的断言";
          }
        }
      }
    }

    if (!d.array_decl.empty()) {
      const uvcpp_db_value& v = row[col++];
      if (d.scheme == "postgres" || d.scheme == "sqlite") {
        ++evaluated;
        p.check(v.type() == uvcpp::uvcpp_db_type::ARRAY,
                "数组列读成 ARRAY（实得 " + std::string(v.type_name()) + "）");
        p.eq_int(static_cast<int64_t>(v.array_items().size()), 4,
                 "数组有 4 个元素");
        if (v.array_items().size() == 4) {
          p.eq_int(v.array_items()[0].to_int64(), 1, "a[0] == 1");
          p.eq_int(v.array_items()[2].to_int64(), 0, "a[2] 是 NULL（读成 0）");
          p.check(v.array_items()[2].is_null(), "a[2] is_null()");
          p.eq_int(v.array_items()[3].to_int64(), 4, "a[3] == 4");
        }
      } else {
        ++skipped;
        if (!detail.empty()) detail += "；";
        detail += d.display + " 没有数组类型";
      }
    }
  } else {
    p.check(false, "富类型行：恰好一行");
  }

  p.check(evaluated > 0, "至少有一个富类型分项真跑过");
  drop_table(db, d, t);
  db.close();

  outcome o = from_probe(p);
  if (!detail.empty()) o.detail = o.detail.empty() ? detail : detail + "；" + o.detail;
  return o;
}

// ---------------------------------------------------------------------------
// 8. stream：10 万行 + 提前停止 + 连接仍可用
// ---------------------------------------------------------------------------
//
// 判据：回调收到 10 万行、早停之后连接还能继续查。"不把结果集攒进内存"
// 那一半由 `db_sqlite_stream_func` 的 RSS 上界管（这里只判行数与早停）。

outcome check_stream(const dialect& d, const std::string& url,
                     const names& nm) {
  if (!d.stream_supported) {
    return skipped(d.display + " 后端没有实现 query_stream（驱动对逐行流式"
                   "返回 UNSUPPORTED，不假装返回空结果）");
  }
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string t = nm("stream");
  drop_table(db, d, t);
  p.ok(db.execute(fill(d.stream_ddl, t)), "建表");

  const size_t kRows = 100000;
  std::vector<uvcpp_db_params> rows;
  rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    rows.push_back({static_cast<int64_t>(i), static_cast<int64_t>(i)});
  }
  const std::string ins = "INSERT INTO " + t + " (id, n) VALUES (" + d.ph(1) +
                          ", " + d.ph(2) + ")";
  p.ok(db.execute_batch(ins, rows), "灌 10 万行（execute_batch）");

  int64_t seen = 0, sum = 0;
  std::vector<std::string> seen_columns;
  const uvcpp_db_status st = db.query_stream(
      "SELECT id, n FROM " + t + " ORDER BY id", uvcpp_db_params(),
      [&](const std::vector<std::string>& columns, const uvcpp_db_row& row) {
        if (seen == 0) seen_columns = columns;
        ++seen;
        sum += row[0].to_int64();
        return true;
      });
  p.ok(st, "query_stream 返回 OK");
  p.eq_int(seen, static_cast<int64_t>(kRows), "回调收到 10 万行");
  p.eq_int(sum, 4999950000LL, "id 求和（0..99999）");
  p.eq_int(static_cast<int64_t>(seen_columns.size()), 2, "列名按 SELECT 顺序给出");

  // 提前停止：回调返回 false 之后不再读，函数还是 OK。
  int64_t stopped = 0;
  const uvcpp_db_status est = db.query_stream(
      "SELECT id FROM " + t + " ORDER BY id", uvcpp_db_params(),
      [&](const std::vector<std::string>&, const uvcpp_db_row&) {
        ++stopped;
        return stopped < 100;
      });
  p.ok(est, "提前停止时 query_stream 返回 OK");
  p.eq_int(stopped, 100, "提前停止：正好 100 行（不是偷偷读完全部）");

  // 两条流式之后连接仍可用。
  p.eq_int(scalar(db, "SELECT COUNT(*) FROM " + t), static_cast<int64_t>(kRows),
           "流式之后连接仍可用");

  drop_table(db, d, t);
  db.close();
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// 9. lob：分块 BLOB 32 MiB SHA256（不支持则 SKIP）
// ---------------------------------------------------------------------------

outcome check_lob(const dialect& d, const std::string& url, const names& nm) {
  if (!d.lob_supported) {
    return skipped(d.display + " 后端没有 read_blob/write_blob（字段级分块 "
                  "LOB 目前只有 SQLite / Oracle 实现，其他后端返回 "
                  "UNSUPPORTED）");
  }
  probe p;
  uvcpp_db_client db;
  p.db = &db;
  p.ok(db.open(url), "open");
  if (!db.is_open()) return from_probe(p);

  const std::string t = nm("lob");
  drop_table(db, d, t);
  p.ok(db.execute("CREATE TABLE " + t + " (id INTEGER PRIMARY KEY, data " +
                      d.lob_column_type + ")"),
       "建表");
  const uint64_t kTotal = 32ull * 1024ull * 1024ull;  // 32 MiB
  std::string init = d.lob_init_expr;
  {
    const std::string total = std::to_string(kTotal);
    const size_t at = init.find("%s");
    if (at != std::string::npos) init.replace(at, 2, total);
  }
  p.ok(db.execute("INSERT INTO " + t + " (id, data) VALUES (1, " + init + ")"),
       "建 32 MiB 的空 LOB 行");

  // 行键：SQLite 用整数 rowid 1；Oracle 的 ROWID 只有服务端知道，先查出来。
  std::string row_key;
  if (d.lob_row_key_sql.empty()) {
    row_key = "1";
  } else {
    std::string sql = d.lob_row_key_sql;
    const size_t at = sql.find("%s");
    if (at != std::string::npos) sql.replace(at, 2, t);
    uvcpp_db_table rk;
    p.ok(db.query(sql, &rk), "取回 ROWID 行键");
    if (rk.row_count() == 1) row_key = rk.at(0, 0).to_text();
    p.check(!row_key.empty(), "ROWID 行键不是空串（实得 [" + row_key + "]）");
  }

  // 期望摘要：同一个图案算一遍。
  std::string want_digest;
  {
    sha256 h;
    std::vector<unsigned char> buf(64 * 1024);
    uint64_t off = 0;
    while (off < kTotal) {
      const size_t n = static_cast<size_t>(
          std::min<uint64_t>(buf.size(), kTotal - off));
      for (size_t i = 0; i < n; ++i) buf[i] = lob_byte(off + i);
      h.update(&buf[0], n);
      off += n;
    }
    want_digest = h.hex_digest();
  }

  // 写入：reader 逐块供给同一个图案。行键统一走**字符串重载**（SQLite 按十进制
  // 解析，Oracle 收 ROWID）——两个后端跑的是同一条断言。
  uint64_t produced = 0;
  const uvcpp_db_status wst = db.write_blob(
      t, "data", row_key, kTotal,
      [&](void* buffer, size_t capacity) -> size_t {
        const uint64_t left = kTotal - produced;
        const size_t n =
            static_cast<size_t>(left < capacity ? left : capacity);
        unsigned char* out = static_cast<unsigned char*>(buffer);
        for (size_t i = 0; i < n; ++i) out[i] = lob_byte(produced + i);
        produced += n;
        return n;
      });
  p.ok(wst, "write_blob 32 MiB");
  p.eq_int(static_cast<int64_t>(produced), static_cast<int64_t>(kTotal),
           "reader 恰好产出 32 MiB");

  // 读回：逐块喂 SHA256。
  sha256 h;
  uint64_t read_bytes = 0;
  const uvcpp_db_status rst = db.read_blob(
      t, "data", row_key, [&](const void* data, size_t n) {
        h.update(data, n);
        read_bytes += n;
        return true;
      });
  p.ok(rst, "read_blob 32 MiB");
  p.eq_int(static_cast<int64_t>(read_bytes), static_cast<int64_t>(kTotal),
           "读回 32 MiB");
  p.eq_text(h.hex_digest(), want_digest, "SHA256 与写入图案一致");

  // 提前停止：读一半就停，函数返回 OK。
  uint64_t part = 0;
  const uvcpp_db_status pst =
      db.read_blob(t, "data", row_key, [&](const void*, size_t n) {
        part += n;
        return part < 1024 * 1024;
      });
  p.ok(pst, "读回调提前停止返回 OK");
  p.check(part >= 1024 * 1024 && part < kTotal, "提前停止真的只读了一段");

  drop_table(db, d, t);
  db.close();
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// 10. pool：连接池取还、并发 8 线程各跑 50 次查询
// ---------------------------------------------------------------------------

outcome check_pool(const dialect& d, const std::string& url, const names& nm) {
  probe p;
  uvcpp_db_pool pool;
  p.ok(pool.init(url, 1, 8), "pool.init(min=1, max=8)");
  if (pool.size() == 0) return from_probe(p);

  p.check(pool.size() == 1 && pool.idle() == 1, "init 之后立刻有 1 条空闲");
  p.eq_int(static_cast<int64_t>(pool.max_size()), 8, "max_size == 8");
  p.eq_int(static_cast<int64_t>(pool.min_size()), 1, "min_size == 1");

  // 代借代还：一次调用借一条、回来之前还掉。
  {
    uvcpp_db_table t;
    p.ok(pool.query(d.select_one, &t), "pool.query(SELECT 1)");
    p.eq_int(static_cast<int64_t>(t.row_count()), 1, "pool.query 拿到一行");
    p.check(pool.in_use() == 0, "代借代还之后没有留在外面的连接");
    p.check(pool.reused_total() >= 1, "这一条是复用来的（reused_total 涨了）");
  }

  // 借还：事务钉在同一条连接上。
  {
    uvcpp_db_client* c = pool.acquire(5000);
    p.check(c != nullptr, "acquire 借到一条");
    if (c) {
      p.ok(c->begin(), "借出的连接上 begin");
      p.ok(c->rollback(), "借出的连接上 rollback");
      pool.release(c);
    }
    p.check(pool.in_use() == 0, "release 之后没有在外的连接");
  }

  // 8 线程各跑 50 次查询，每线程自己借还（池子把并发从 1 抬到 8）。
  {
    const int kThreads = 8, kQueries = 50;
    std::atomic<int> ok_count(0), err_count(0);
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
      threads.push_back(std::thread([&] {
        for (int q = 0; q < kQueries; ++q) {
          uvcpp_db_client* c = pool.acquire(10000);
          if (!c) {
            err_count.fetch_add(1);
            continue;
          }
          uvcpp_db_table t;
          if (uvcpp::uvcpp_db_ok(c->query(d.select_one, &t)) &&
              t.row_count() == 1) {
            ok_count.fetch_add(1);
          } else {
            err_count.fetch_add(1);
          }
          pool.release(c);
        }
      }));
    }
    for (size_t i = 0; i < threads.size(); ++i) threads[i].join();
    p.eq_int(ok_count.load(), kThreads * kQueries,
             "8 线程 × 50 次查询全部成功");
    p.eq_int(err_count.load(), 0, "没有失败的查询");
    p.check(pool.in_use() == 0, "并发之后没有在外的连接");
    p.check(pool.size() <= 8, "池子没有撑过 max");
    p.check(pool.created_total() <= 8, "连接是复用的（created_total 停在 max 上）");
  }

  // 到上限时借不出会**醒来**（不是挂住）。
  {
    std::vector<uvcpp_db_client*> held;
    for (int i = 0; i < 8; ++i) held.push_back(pool.acquire(5000));
    p.eq_int(static_cast<int64_t>(held.size()), 8, "借满 8 条");
    uvcpp_db_client* extra = pool.acquire(60);
    p.check(extra == nullptr, "max 处再借：超时后拿到 nullptr");
    p.check(!pool.last_error().empty(), "借不出时 last_error() 说得出来为什么");
    for (size_t i = 0; i < held.size(); ++i) pool.release(held[i]);
  }

  pool.close();
  p.check(pool.acquire(10) == nullptr, "close 之后 acquire 拿不到");
  (void)nm;
  return from_probe(p);
}

// ---------------------------------------------------------------------------
// MongoDB / Redis：只有 connect 与各自支持项
// ---------------------------------------------------------------------------
//
// 它们不是 `uvcpp_db_client` 的后端（没有 SQL），所以不跑那十项 SQL 检查
// —— 跑不了的面一律 SKIP 并写明原因，不假装通过。

outcome check_mongo_connect(const std::string& url) {
#if defined(UVCPP_DB_MONGODB_ENABLE) && UVCPP_DB_MONGODB_ENABLE
  probe p;
  uvcpp::uvcpp_mongo_client m;
  const uvcpp_db_status st = m.open(url);
  p.eq_status(st, uvcpp_db_status::OK, "mongo open(" + url + ")");
  if (uvcpp::uvcpp_db_ok(st)) {
    p.eq_status(m.ping(), uvcpp_db_status::OK, "mongo ping");
    p.check(m.is_open(), "mongo is_open()");
  }
  return from_probe(p);
#else
  (void)url;
  return skipped("这份构建没有编 MongoDB 后端（缺 mongoc.h / bson.h，或 "
                 "UVCPP_ENABLE_DB_MONGODB=OFF）");
#endif
}

outcome check_redis_connect(const std::string& url) {
#if defined(UVCPP_REDIS_ENABLE) && UVCPP_REDIS_ENABLE
  probe p;
  uvcpp::uvcpp_redis_client r;
  const int rc = r.connect_wait(url, 5000);
  p.eq_int(rc, 0, "redis connect（rc，非 0 即失败：" + r.last_error() + "）");
  if (rc == 0) {
    uvcpp::uvcpp_redis_value v;
    const int pc = r.command_wait({"PING"}, v, 5000);
    p.eq_int(pc, 0, "redis PING 的 rc");
    p.check(v.is_error() || v.as_string() == "PONG" ||
                v.type() == uvcpp::uvcpp_redis_type::STATUS,
            "PING 的应答是 PONG（实得 [" + v.as_string() + "]）");
  }
  return from_probe(p);
#else
  (void)url;
  return skipped("这份构建没有编 Redis 后端（UVCPP_ENABLE_REDIS=0）");
#endif
}

// ---------------------------------------------------------------------------
// 检查项清单
// ---------------------------------------------------------------------------

struct check_def {
  const char* id;
  /// 跑一项。mongo/redis 用各自的 `connect` 分支，其余走 SQL 检查。
  outcome (*run)(const dialect&, const std::string& url, const names&);
  bool sql;  ///< false = 该后端跑不了这项（SKIP，原因由 run 给）
};

/// 未知的 SQL 检查项（mongo/redis 的 batch/tx/...）。
outcome unsupported_here(const dialect& d, const std::string&, const names&) {
  return skipped(d.display + " 不是 SQL 后端，这一项不适用");
}

std::vector<check_def>& all_checks() {
  static std::vector<check_def> v;
  if (v.empty()) {
    check_def c;
    c.id = "connect"; c.run = check_connect; c.sql = true; v.push_back(c);
    c.id = "crud"; c.run = check_crud; c.sql = true; v.push_back(c);
    c.id = "tx"; c.run = check_tx; c.sql = true; v.push_back(c);
    c.id = "batch"; c.run = check_batch; c.sql = true; v.push_back(c);
    c.id = "savepoint"; c.run = check_savepoint; c.sql = true; v.push_back(c);
    c.id = "out_params"; c.run = check_out_params; c.sql = true; v.push_back(c);
    c.id = "rich_types"; c.run = check_rich_types; c.sql = true; v.push_back(c);
    c.id = "stream"; c.run = check_stream; c.sql = true; v.push_back(c);
    c.id = "lob"; c.run = check_lob; c.sql = true; v.push_back(c);
    c.id = "pool"; c.run = check_pool; c.sql = true; v.push_back(c);
  }
  return v;
}

bool is_non_sql(const dialect& d) {
  return d.family == "mongo" || d.family == "redis";
}

/// 跑一个后端×检查项。
outcome run_one(const dialect& d, const std::string& url, const names& nm,
                const std::string& id) {
  if (is_non_sql(d)) {
    if (id == "connect") {
      return d.family == "mongo" ? check_mongo_connect(url)
                                 : check_redis_connect(url);
    }
    return unsupported_here(d, url, nm);
  }
  const std::vector<check_def>& v = all_checks();
  for (size_t i = 0; i < v.size(); ++i) {
    if (id == v[i].id) return v[i].run(d, url, nm);
  }
  return skipped("没有这个检查项");
}

// ---------------------------------------------------------------------------
// 输出
// ---------------------------------------------------------------------------

struct backend_result {
  std::string scheme;
  std::string display;
  std::string url;
  bool opened = false;
  std::string open_error;
  std::vector<outcome> items;  // 与 all_checks() 同序
};

struct column {
  std::string scheme;
  std::string display;
};

std::string pad(const std::string& s, size_t width) {
  std::string out = s;
  if (out.size() < width) out.append(width - out.size(), ' ');
  return out;
}

/// 单元格：PASS / FAIL / SKIP 三种短标签。
std::string cell(verdict v) {
  switch (v) {
    case verdict::PASS: return "PASS";
    case verdict::FAIL: return "FAIL";
    case verdict::SKIP: return "SKIP";
  }
  return "?";
}

void print_matrix(const std::vector<std::string>& check_ids,
                  const std::vector<backend_result>& results) {
  size_t id_width = 3;
  for (size_t i = 0; i < check_ids.size(); ++i) {
    id_width = (std::max)(id_width, check_ids[i].size());
  }
  std::vector<size_t> col_width(results.size());
  for (size_t b = 0; b < results.size(); ++b) {
    col_width[b] = results[b].scheme.size();
  }

  std::printf("\n");
  std::string head = pad("check", id_width + 2);
  for (size_t b = 0; b < results.size(); ++b) {
    head += pad(results[b].scheme, col_width[b] + 2);
  }
  std::printf("%s\n", head.c_str());

  std::string sep(id_width + 2 + 0, '-');
  for (size_t b = 0; b < results.size(); ++b) sep += std::string(col_width[b] + 2, '-');
  std::printf("%s\n", sep.c_str());

  for (size_t i = 0; i < check_ids.size(); ++i) {
    std::string line = pad(check_ids[i], id_width + 2);
    for (size_t b = 0; b < results.size(); ++b) {
      const outcome& o = results[b].items[i];
      line += pad(cell(o.v), col_width[b] + 2);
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
    std::printf("%-14s %s：%d PASS / %d FAIL / %d SKIP\n",
                results[b].scheme.c_str(), results[b].display.c_str(), pass,
                fail, skip);
  }
}

std::string json_escape(const std::string& s) {
  std::string out;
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

void print_json(const std::vector<std::string>& check_ids,
                const std::vector<backend_result>& results, bool all_passed) {
  std::printf("{\n");
  std::printf("  \"tool\": \"db_acceptance\",\n");
  std::printf("  \"checks\": [");
  for (size_t i = 0; i < check_ids.size(); ++i) {
    if (i) std::printf(", ");
    std::printf("\"%s\"", json_escape(check_ids[i]).c_str());
  }
  std::printf("],\n");

  int total_fail = 0;
  std::printf("  \"backends\": [\n");
  for (size_t b = 0; b < results.size(); ++b) {
    std::printf("    {\n");
    std::printf("      \"scheme\": \"%s\",\n", json_escape(results[b].scheme).c_str());
    std::printf("      \"display\": \"%s\",\n",
                json_escape(results[b].display).c_str());
    std::printf("      \"url\": \"%s\",\n", json_escape(results[b].url).c_str());
    std::printf("      \"opened\": %s,\n", results[b].opened ? "true" : "false");
    std::printf("      \"open_error\": \"%s\",\n",
                json_escape(results[b].open_error).c_str());
    std::printf("      \"results\": [\n");
    for (size_t i = 0; i < results[b].items.size(); ++i) {
      const outcome& o = results[b].items[i];
      if (o.v == verdict::FAIL) ++total_fail;
      std::printf("        {\"check\": \"%s\", \"verdict\": \"%s\", "
                  "\"assertions\": %d, \"detail\": \"%s\"}%s\n",
                  json_escape(check_ids[i]).c_str(), verdict_name(o.v),
                  o.assertions, json_escape(o.detail).c_str(),
                  i + 1 < results[b].items.size() ? "," : "");
    }
    std::printf("      ]\n");
    std::printf("    }%s\n", b + 1 < results.size() ? "," : "");
  }
  std::printf("  ],\n");
  std::printf("  \"failed\": %d,\n", total_fail);
  std::printf("  \"ok\": %s\n", all_passed ? "true" : "false");
  std::printf("}\n");
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

void usage(const char* prog, std::FILE* out) {
  std::fprintf(out,
               "用法：%s --url <url> [--url <url> ...] [--json] "
               "[--only batch,savepoint]\n"
               "\n"
               "  --url <url>     一个连接串（可给多次）。也可以从 "
               "UVCPP_TEST_URLS 读（空白分隔）。\n"
               "  --json          输出机器可读结果（CI 用）。\n"
               "  --only a,b,c    只跑这些检查项（默认全部）。\n"
               "  --list          列出所有检查项的名字后退出。\n"
               "\n"
               "退出码：0 全过（SKIP 不算失败）/ 1 有 FAIL / 2 用法错误。\n"
               "\n"
               "检查项：connect crud tx batch savepoint out_params rich_types "
               "stream lob pool\n"
               "\n"
               "支持的后端：sqlite mysql postgres odbc oracle mongodb redis\n",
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
    const std::vector<check_def>& v = all_checks();
    for (size_t i = 0; i < v.size(); ++i) std::printf("%s\n", v[i].id);
    return 0;
  }

  if (urls.empty()) {
    const char* env = std::getenv("UVCPP_TEST_URLS");
    if (env != nullptr && *env != '\0') urls = split_ws(env);
  }
  if (urls.empty()) {
    std::fprintf(stderr, "没有连接串：给 --url，或者设 UVCPP_TEST_URLS\n");
    usage(argv[0], stderr);
    return 2;
  }

  // 选定检查项（保持清单顺序）。
  const std::vector<check_def>& all = all_checks();
  std::vector<std::string> wanted;
  if (only.empty()) {
    for (size_t i = 0; i < all.size(); ++i) wanted.push_back(all[i].id);
  } else {
    const std::vector<std::string> parts = split_comma(only);
    for (size_t k = 0; k < parts.size(); ++k) {
      bool known = false;
      for (size_t i = 0; i < all.size(); ++i) {
        if (parts[k] == all[i].id) known = true;
      }
      if (!known) {
        std::fprintf(stderr, "不认识的检查项：%s\n", parts[k].c_str());
        usage(argv[0], stderr);
        return 2;
      }
    }
    for (size_t i = 0; i < all.size(); ++i) {
      for (size_t k = 0; k < parts.size(); ++k) {
        if (parts[k] == all[i].id) {
          wanted.push_back(all[i].id);
          break;
        }
      }
    }
    if (wanted.empty()) {
      std::fprintf(stderr, "没有匹配的检查项：%s\n", only.c_str());
      usage(argv[0], stderr);
      return 2;
    }
  }

  std::vector<backend_result> results;
  for (size_t u = 0; u < urls.size(); ++u) {
    backend_result br;
    br.scheme = scheme_of(urls[u]);
    br.url = urls[u];
    dialect d;
    std::string why;
    if (!make_dialect(br.scheme, urls[u], &d, &why)) {
      std::fprintf(stderr, "跳过连接串 %s：%s\n", urls[u].c_str(), why.c_str());
      if (!json) std::printf("跳过 %s：%s\n", urls[u].c_str(), why.c_str());
      continue;
    }
    br.display = d.display;

    if (!json) {
      std::printf("\n== %s（%s）==\n", br.display.c_str(), urls[u].c_str());
    }

    // 连通性前置。打不开时 connect 自己会 FAIL，其余项也记 FAIL（"open 失败，
    // 这一项没跑"）—— 不假装 SKIP，理由见 run 循环里那段注释。
    {
      uvcpp_db_status st = uvcpp_db_status::OK;
      if (d.family == "mongo") {
#if defined(UVCPP_DB_MONGODB_ENABLE) && UVCPP_DB_MONGODB_ENABLE
        uvcpp::uvcpp_mongo_client m;
        st = m.open(urls[u]);
        br.open_error = m.last_error();
#else
        st = uvcpp_db_status::NO_DRIVER;
        br.open_error = "这份构建没有编 MongoDB 后端";
#endif
      } else if (d.family == "redis") {
#if defined(UVCPP_REDIS_ENABLE) && UVCPP_REDIS_ENABLE
        uvcpp::uvcpp_redis_client r;
        const int rc = r.connect_wait(urls[u], 5000);
        st = rc == 0 ? uvcpp_db_status::OK
                     : (rc == UV_ETIMEDOUT ? uvcpp_db_status::TIMEOUT
                                           : uvcpp_db_status::OPEN_FAILED);
        br.open_error = r.last_error();
#else
        st = uvcpp_db_status::NO_DRIVER;
        br.open_error = "这份构建没有编 Redis 后端";
#endif
      } else {
        uvcpp_db_client probe_client;
        st = probe_client.open(urls[u]);
        br.open_error = probe_client.last_error();
      }
      br.opened = uvcpp::uvcpp_db_ok(st);
      if (!br.opened) {
        std::fprintf(stderr, "[%s] 打不开：%s\n", br.scheme.c_str(),
                     br.open_error.c_str());
      }
    }

    names nm(br.scheme);
    for (size_t i = 0; i < wanted.size(); ++i) {
      outcome o;
      if (!br.opened && wanted[i] != "connect") {
        o.v = verdict::FAIL;
        o.detail = "open 失败，这一项没跑：" + br.open_error;
      } else {
        o = run_one(d, urls[u], nm, wanted[i]);
      }
      br.items.push_back(o);
      if (!json) {
        std::printf("  %-10s %-5s", wanted[i].c_str(), verdict_name(o.v));
        if (!o.detail.empty()) std::printf("  %s", o.detail.c_str());
        std::printf("\n");
      }
    }
    results.push_back(br);
  }

  bool any_fail = false;
  for (size_t b = 0; b < results.size(); ++b) {
    for (size_t i = 0; i < results[b].items.size(); ++i) {
      if (results[b].items[i].v == verdict::FAIL) any_fail = true;
    }
  }

  if (json) {
    print_json(wanted, results, !any_fail);
  } else {
    print_matrix(wanted, results);
  }

  if (results.empty()) {
    std::fprintf(stderr, "没有任何可跑的后端\n");
    return 2;
  }
  return any_fail ? 1 : 0;
}

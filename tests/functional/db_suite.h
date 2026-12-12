/**
 * @file tests/functional/db_suite.h
 * @brief 数据库模块的**跨后端共用**测试体：同一份断言，三个后端各跑一遍。
 *
 * ## 为什么是一份而不是三份
 *
 * `docs/db-guide.md` 里有一句承诺：**换连接串不该等于换数据库语义**。这句话
 * 只有"同一组断言在三个后端上跑"才能验证 —— 三份各写各的测试，每份都会不
 * 自觉地把自家后端的脾气写成期望值，于是三份全绿而三家行为各不相同。
 *
 * 所以这里的形状是：断言全部在 `run_suite()` 里，后端差异**只**出现在
 * `dialect` 的虚函数里（建表 DDL、占位符写法、有没有原生时间类型）。
 * 方言里出现一个 `if (backend == ...)` 就说明这个差异还没被收敛。
 *
 * ## 断言分三层，别把三层混着写
 *
 *   1. **契约层**（最强）：`uvcpp_db_status` 的具体值、`is_null()`、
 *      `to_text()` 的逐字节相等、blob 逐字节相等。这些是文档里写死的。
 *   2. **语义层**：`to_int64()` / `to_double()` / `to_bool()` 的**值**。
 *      类型标签允许后端不同（SQLite 没有布尔，`INTEGER(0/1)` 就是它的布尔），
 *      但**读出来的值必须一样**。判 `type()` 的断言在这里是错的。
 *   3. **不适用层**：SQLite 没有定点类型、没有 `lastval()`。这类**记为
 *      `not_applicable` 并打印出来**，不记成通过 —— 一条"因为不适用所以
 *      跳过"如果打印不出来，它和"测过了"在日志里长得一模一样。
 *
 * ## 谁用这个头
 *
 * `db_sqlite_func.cpp` / `db_mysql_func.cpp` / `db_pgsql_func.cpp`。本文件是
 * `.h`，所以不会被 `tests/functional/CMakeLists.txt` 的 `*.cpp` 通配捞进去当
 * 成一条用例（那会编出一个没有 `main()` 的目标）。
 */

#ifndef UVCPP_TESTS_FUNCTIONAL_DB_SUITE_H_
#define UVCPP_TESTS_FUNCTIONAL_DB_SUITE_H_

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>
#include <db/uvcpp_db_pool.h>

namespace uvcpp_db_test {

using uvcpp::uvcpp_db_client;
using uvcpp::uvcpp_db_params;
using uvcpp::uvcpp_db_row;
using uvcpp::uvcpp_db_status;
using uvcpp::uvcpp_db_table;
using uvcpp::uvcpp_db_value;

/// 后端的**全部**差异。多一个虚函数就多一处"三家不一样"，所以这里每加一条
/// 都值得先问一句：这个差异能不能收敛掉。
class dialect {
 public:
  virtual ~dialect() {}

  /// 驱动名，同时也是 `uvcpp_db_drivers()` 里必须出现的那一项。
  virtual const char* name() const = 0;

  /// 第 n 个（从 **1** 数）参数的占位符。SQLite/MySQL 恒为 `?`，
  /// PostgreSQL 是 `$n`。本模块把 SQL **原样**交给驱动，**不换算** —— 所以
  /// 这个函数是方言的一部分，不是"调用方的偏好"。
  virtual std::string ph(size_t n) const = 0;

  /// 除了 `ph()` 那种写法，这个后端还收不收 `$n`。**只有 SQLite 收**（它把
  /// `$1` 当**命名**参数，于是 `?` 写法的 SQL 在它这儿照样能跑）；MySQL 与
  /// PostgreSQL 都不收。默认 false。
  ///
  /// 它存在的理由是一条**量出来的**事实：`query("... WHERE id = ?", {1}, &t)`
  /// 在 SQLite 上跑绿，**不**代表它在 PostgreSQL 上也行 —— 那边报
  /// `PREPARE_FAILED`（`syntax error at end of input`）。所以"绿了"这件事得按
  /// 后端分开说，见证见 `test_placeholder_dialect()`。
  ///
  /// **同一个数据源走 ODBC 会变成 false**：ODBC 到 SQLite 这条路上占位符是
  /// 驱动在数，sqliteodbc 只认 `?`（实测 `$1` 报
  /// `parameter marker count incorrect`）。所以"SQLite 收 `$1`"是**那个后端**的
  /// 性质，不是 SQLite 这个数据库的性质。
  virtual bool accepts_dollar_placeholder() const { return false; }

  /// `SQLPrepare` 在这个后端/驱动上是不是**真的**准备了。默认 true。
  ///
  /// false 表示准备是空操作，SQL 要到执行那一刻才被解析 —— 于是语法错、表不存在
  /// 这类错在 `test_errors()` 里报的是 `EXEC_FAILED` 而不是 `PREPARE_FAILED`。
  /// ODBC 把"什么时候解析"交给驱动，sqliteodbc 就是这种（读数是实测的）。
  virtual bool prepares_eagerly() const { return true; }

  /// 一张"每种类型来一列"的表。`e_val` 三家的声明都必须带
  /// `NOT NULL DEFAULT ''` —— 见 `test_empty_string_is_not_null()`。
  virtual std::string create_types_table(const std::string& t) const = 0;

  /// 一张只有自增主键和文本的表，给 `last_insert_id()` 用。
  virtual std::string create_serial_table(const std::string& t) const = 0;

  /// 自增主键的**列定义**（不含列名）。放进 `CREATE TABLE x (id <这里>, ...)`
  /// 用，也是外键子表主键的定义 —— 三家的写法互不相同，而"能不能当主键"
  /// 这件事本身是共同的。
  virtual std::string serial_pk_type() const = 0;

  /// 有没有**原生**时间类型。SQLite 没有（只能存 TEXT），另外两家有。
  virtual bool has_native_temporal() const { return true; }

  /// 金额那一列的**声明**（含列名）。三家的写法不同，而这件事本身是共同的：
  /// 金额列该建成什么。
  ///
  /// SQLite 只能给 `TEXT`（它没有定点类型），于是 `to_text()` 逐字节往返；
  /// MySQL / PG 给 `DECIMAL` / `NUMERIC`，本库把它们读成 **double** —— 精度
  /// 会在这一步丢掉。这正是 `docs/db-guide.md` 里"金额请存 TEXT"那条建议的
  /// 来由，而这条建议**必须**有断言兜着，否则它就是一句没人验过的话。
  virtual std::string decimal_column_decl() const = 0;

  /// 上面那一列是不是原生定点类型。判"读成 double 会不会丢精度"要用它。
  virtual bool decimal_is_native() const { return true; }

  /// `last_insert_id()` 在这个后端上有没有意义。三家都有各自的实现，
  /// 但**语义**不同（见 `test_last_insert_id()` 里的注释）。
  virtual bool supports_last_insert_id() const { return true; }

  /// 这个后端有没有存储过程。PG / MySQL 有，SQLite 没有。
  virtual bool supports_call() const { return true; }

  // ---- 大字段流式（`query_stream` / `write_stream`）的方言 ----
  //
  // 这一组只覆盖 SQLite 与 PostgreSQL（MySQL / ODBC / Oracle 的流式路径在
  // 驱动里**显式**返回 UNSUPPORTED，不在共用套件里跑）。

  /// 有没有流式路径。默认 false。
  virtual bool supports_lob_stream() const { return false; }

  /// 建一张带 `payload BLOB` 的表。流式读写都用它。
  virtual std::string create_lob_table(const std::string& /*t*/) const {
    return std::string();
  }

  /// 写的一侧：目标列由 SQL 自己声明（SQLite 是 `zeroblob(:uvcpp_lob_size)`，
  /// 总长由驱动绑；PG 是普通 `$n` 参数，驱动补在参数表末尾）。
  virtual std::string lob_insert_sql(const std::string& /*t*/) const {
    return std::string();
  }

  /// `UPDATE` 形态的流式写。空串 = 这个后端不跑这一段。默认空。
  ///
  /// SQLite 上这段专门钉一件事：目标列名是**具名**参数（`:uvcpp_lob_size`），
  /// 而 `WHERE` 里的 `?` 在它**之后** —— 如果驱动把总长追加到参数表末尾，
  /// 就会把长度绑到 `WHERE` 的那个 `?` 上、把 name 绑到具名参数上，查询
  /// 要么匹配不到行、要么写错行。PG 没有这个顺序问题（`$n` 按编号）。
  virtual std::string lob_update_sql(const std::string& /*t*/) const {
    return std::string();
  }

  /// `UPDATE` 形态要不要 `options.rowid`。SQLite 要（`sqlite3_blob_open` 的
  /// 定位参数）；PG 不要。
  virtual bool lob_update_needs_rowid() const { return false; }

  /// 读的一侧：SQL 必须**恰好一行一列**。SQLite 选 rowid（表/列名走
  /// `uvcpp_db_stream_options`），PG 直接选 `payload`。
  virtual std::string lob_select_sql(const std::string& /*t*/) const {
    return std::string();
  }

  /// 流式选项里要不要填 table/column。只有 SQLite 要。
  virtual bool stream_needs_table_column() const { return false; }

  /// **读侧**的内存是不是真的平的（峰值与字段长度无关）。
  ///
  /// SQLite 是 true（`sqlite3_blob_read` 一块一块读，实测 32 MiB 的读只有
  /// 几百 KB 的 RSS 增量）。PostgreSQL 是 **false**：`PQexec` 在返回之前已经
  /// 把整条结果收进 `PGresult` 了，所以它"平"掉的只是再拷进
  /// `uvcpp_db_value` 那一层 —— 这一格是 false 才不撒谎。
  virtual bool stream_read_memory_flat() const { return false; }

  /// 建一个 `proc(IN x, OUT y)`，`y := x * 2`。`false` = 建失败（原因在
  /// `db.last_error()`）。
  ///
  /// 三条 SQL 各有各的方言：PG 是 `CREATE PROCEDURE … LANGUAGE sql`、MySQL 是
  /// `CREATE PROCEDURE … BEGIN SET …; END`、Oracle 是 `CREATE OR REPLACE PROCEDURE`。
  /// 写在这里而不是测试体里，理由与别的 `dialect` 函数同一条。
  virtual bool create_call_proc(uvcpp_db_client& /*db*/,
                                const std::string& /*name*/) const {
    return false;
  }
  /// `proc(IN x, OUT y)`，`y := NULL`。用来钉"NULL 不是 0"。
  virtual bool create_null_call_proc(uvcpp_db_client& /*db*/,
                                     const std::string& /*name*/) const {
    return false;
  }
  /// `proc(IN x, OUT d)`，`d` 是**日期**类型。用来钉"最小公倍数之外的类型
  /// 必须 UNSUPPORTED 并回显类型名"。
  virtual bool create_date_call_proc(uvcpp_db_client& /*db*/,
                                     const std::string& /*name*/) const {
    return false;
  }
  /// 删过程（`DROP … IF EXISTS` 的方言版本）。失败静默 —— 清理不报红。
  virtual void drop_call_proc(uvcpp_db_client& /*db*/,
                              const std::string& /*name*/) const {}

  /// `call()` 的 OUT 类型是不是**按服务端声明**判的。
  ///
  /// PG / MySQL 能拿到声明类型（OID / `MYSQL_FIELD.type`），所以 DATE 的 OUT
  /// 会报 `UNSUPPORTED`。ODBC / Oracle 只能走文本通道，日期与普通文本在文本
  /// 形态下无法区分，所以它们的 DATE OUT 会以 `TEXT` 交出去 —— 这不是"支持了
  /// 日期"，而是"按值判类型"的后果，见 `docs/db-guide.md` §3.5 那一节。
  virtual bool call_reports_declared_types() const { return true; }

  /// 这个后端的外键约束是真生效的吗。
  virtual bool enforces_foreign_keys() const { return true; }

  // ---- 保存点的方言 ----
  //
  // 这几格就是"保存点在四个后端上真的不一样"的地方。每一条都对应 `docs/db-guide.md`
  // 方言表里的一行，**没有一条靠"应该一样"** —— 每一格都按本机真服务端的读数写。

  /// 有没有 `RELEASE SAVEPOINT`。SQL Server 没有这条语法。
  virtual bool release_savepoint_supported() const { return true; }

  /// `ROLLBACK TO SAVEPOINT` 会不会**释放**那个保存点。只有 SQL Server 是
  /// `true`：回滚之后那个保存点就没了，再回滚同名保存点会退到更早的那一层
  /// （或者报"没有这个名字"）。其余几家回滚之后保存点仍然有效，可以反复回滚。
  virtual bool rollback_to_releases_savepoint() const { return false; }

  /// 同名保存点是不是**覆盖**而不是叠成一层栈。MySQL 是覆盖（`RELEASE` 一次
  /// 之后 `ROLLBACK TO` 报 1305）；PostgreSQL / SQLite 是栈（`RELEASE` 一次弹掉
  /// 栈顶，再 `ROLLBACK TO` 同名保存点会退到更早那一层）。
  virtual bool duplicate_savepoint_names_overwrite() const { return false; }

  /// 保存点名字是否大小写不敏感。MySQL、SQL Server 不敏感；PostgreSQL /
  /// SQLite / Oracle 区分（本模块统一加引号，所以名字按原样比较）。
  virtual bool savepoint_names_case_insensitive() const { return false; }
};

/// 断言与计数的收口。三种计数分开：**失败**、**通过**、**不适用** —— 只有
/// 第一种让进程非零退出，第二种保证"跑过了"，第三种保证"跳过是看得见的"。
struct harness {
  uvcpp_db_client* db;
  const dialect* d;
  int failed = 0;
  int passed = 0;
  int not_applicable = 0;

  void fail(const std::string& what, const std::string& detail) {
    ++failed;
    std::cerr << "  [FAIL] " << what;
    if (!detail.empty()) std::cerr << " —— " << detail;
    std::cerr << std::endl;
  }

  void check(bool cond, const std::string& what) {
    if (cond) {
      ++passed;
    } else {
      fail(what, std::string());
    }
  }

  void skip(const std::string& what, const std::string& why) {
    ++not_applicable;
    std::cout << "  [N/A ] " << what << " —— " << why << std::endl;
  }

  void eq_text(const std::string& got, const std::string& want,
               const std::string& what) {
    if (got == want) {
      ++passed;
      return;
    }
    // 逐字节比，并把两边都打出来：文本断言失败时最需要的就是"差在哪个字节"。
    fail(what, "期望 [" + printable(want) + "] 实得 [" + printable(got) + "]");
  }

  void eq_int(int64_t got, int64_t want, const std::string& what) {
    if (got == want) {
      ++passed;
      return;
    }
    char buf[128];
    std::snprintf(buf, sizeof(buf), "期望 %lld 实得 %lld",
                  static_cast<long long>(want), static_cast<long long>(got));
    fail(what, buf);
  }

  void eq_double(double got, double want, const std::string& what) {
    // 浮点只判相对误差：三家后端的文本格式化路径不同（MySQL 给 '3.5'、
    // PG 给 '3.5'、SQLite 走 double 列），要求 bit 级相等是在测格式化器，
    // 不是在测数据库。绝对相等留给 `to_text()` 那类断言。
    const double diff = got > want ? got - want : want - got;
    const double scale = want > 1.0 || want < -1.0 ? (want > 0 ? want : -want) : 1.0;
    if (diff / scale <= 1e-12) {
      ++passed;
      return;
    }
    char buf[160];
    std::snprintf(buf, sizeof(buf), "期望 %.17g 实得 %.17g", want, got);
    fail(what, buf);
  }

  void eq_status(uvcpp_db_status got, uvcpp_db_status want,
                 const std::string& what) {
    if (got == want) {
      ++passed;
      return;
    }
    fail(what, std::string("期望 ") +
                   uvcpp::uvcpp_db_status_name(want) + " 实得 " +
                   uvcpp::uvcpp_db_status_name(got) + "（last_error: " +
                   db->last_error() + "）");
  }

  /// 期望成功。失败时把 `last_error()` 一起打出来 —— 没有它，CI 日志里只有
  /// 一句 "open_failed"，看不出是认证、超时还是库不存在。
  void ok(uvcpp_db_status st, const std::string& what) {
    eq_status(st, uvcpp_db_status::OK, what);
  }

  static std::string printable(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      if (c == '\n') {
        out.append("\\n");
      } else if (c == '\r') {
        out.append("\\r");
      } else if (c == '\t') {
        out.append("\\t");
      } else if (c < 0x20 || c >= 0x7f) {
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

/// 造一张"每种类型一列"的表用的列名。三家共用，好让断言里能写死列序。
/// 命名空间作用域的 `const` 在 C++ 里是**内部链接**，所以这个头被几个 `.cpp`
/// 同时 include 也不会重复定义（放 `inline` 是 C++17 才有的事，本库是 C++11）。
static const char* const kTypesColumns[] = {
    "id",   "i_val", "d_val",  "s_val", "b_val",  "n_val",
    "e_val", "flag_val", "dt_val", "dd_val", "tt_val", "dec_val"};

static const size_t kTypesColumnCount =
    sizeof(kTypesColumns) / sizeof(kTypesColumns[0]);

// ---------------------------------------------------------------------------
// 各组用例
// ---------------------------------------------------------------------------

/// 1. 驱动名、连接串解析、`NO_DRIVER` 与 `BAD_URL` 的分工。
inline void test_driver_and_url(harness& h) {
  h.check(std::string(h.db->driver_name()) == h.d->name(),
          "driver_name 必须是本后端");

  const std::string drivers = uvcpp::uvcpp_db_drivers();
  h.check(drivers.find(h.d->name()) != std::string::npos,
          std::string("uvcpp_db_drivers() 里要有 ") + h.d->name() +
              "（实得：" + drivers + "）");

  // 「这份包没带这个后端」与「这个 scheme 根本不存在」必须是**两个**返回码。
  // 这条断言不能写死某个 scheme：`mysql://` 在一份带 MySQL 的构建里是能开的，
  // 写死它就会在那些树上变成一条假的失败。所以先从 `uvcpp_db_drivers()` 里
  // 反推出**这一份**构建缺哪个后端，再拿那一个当判据。
  h.db->close();
  const char* kCandidates[] = {"sqlite", "mysql", "postgres"};
  const char* missing = nullptr;
  for (size_t i = 0; i < 3; ++i) {
    if (drivers.find(kCandidates[i]) == std::string::npos) {
      missing = kCandidates[i];
      break;
    }
  }
  if (missing != nullptr) {
    // 不真的去连（它本来就没编进来），只判返回码。
    h.eq_status(h.db->open(std::string(missing) + "://u:p@127.0.0.1:1/db"),
                uvcpp_db_status::NO_DRIVER,
                std::string("没编进来的后端（") + missing + "）-> NO_DRIVER");
  } else {
    h.skip("没编进来的后端 -> NO_DRIVER", "这一份构建三个后端都在");
  }

  // 反过来：谁都没支持过的 scheme 是**调用方写错了**，报 BAD_URL。
  // 这里不能拿 oracle 当例子 —— 它已经是本仓的后端，缺客户端库时走的是
  // NO_DRIVER（"编进来了但运行时没有客户端库"），语义不同。
  h.eq_status(h.db->open("nosuchdb://u:***@127.0.0.1:9999/x"),
              uvcpp_db_status::BAD_URL, "不认识的 scheme -> BAD_URL");

  h.eq_status(h.db->open("not a url at all"),
              uvcpp_db_status::BAD_URL, "没有 scheme -> BAD_URL");
  h.eq_status(h.db->open("mysql://u@host:notaport/db"),
              uvcpp_db_status::BAD_URL, "端口不是数字 -> BAD_URL");

  h.check(!h.db->is_open(), "open 失败之后 is_open() 必须是 false");
  h.check(!h.db->last_error().empty(), "open 失败必须留下 last_error");
}

/// 2. 建表 → 参数化插入 → 查回来。这一组是整套的地基。
inline void test_ddl_insert_select(harness& h, const std::string& table) {
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP TABLE IF EXISTS");

  h.ok(h.db->execute(h.d->create_types_table(table)), "建表");

  const std::string ins = "INSERT INTO " + table +
                          " (i_val, d_val, s_val, b_val, n_val, e_val,"
                          "  flag_val, dt_val, dd_val, tt_val, dec_val)"
                          " VALUES (" +
                          h.d->ph(1) + ", " + h.d->ph(2) + ", " + h.d->ph(3) +
                          ", " + h.d->ph(4) + ", " + h.d->ph(5) + ", " +
                          h.d->ph(6) + ", " + h.d->ph(7) + ", " + h.d->ph(8) +
                          ", " + h.d->ph(9) + ", " + h.d->ph(10) + ", " +
                          h.d->ph(11) + ")";

  const std::string blob_bytes("\x00\x01\xfe\xff", 4);
  int64_t affected = -1;
  h.ok(h.db->execute(ins,
                     {int64_t(42), 3.5, std::string("hello"),
                      uvcpp_db_value::blob(blob_bytes), uvcpp_db_value(),
                      std::string(""), int64_t(1), std::string("2026-10-10 12:34:56"),
                      std::string("2026-10-10"), std::string("12:34:56"),
                      std::string("1234.56")},
                     &affected),
       "参数化 INSERT");
  h.eq_int(affected, 1, "INSERT 的 affected_rows 是 1");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT id, i_val, d_val, s_val, b_val, n_val, e_val,"
                   " flag_val, dt_val, dd_val, tt_val, dec_val FROM " +
                       table,
                   &t),
       "整表 SELECT");

  // 查询失败时**必须**在这里停住：下面全是对第 0 行的断言，空表上取
  // `rows()[0]` 是越界（这一段曾经真的段错误过，把后面十几条断言一起带走了 ——
  // 一条前置失败变成进程崩溃，日志里就看不出是哪一条断言先坏的）。
  if (t.row_count() != 1) {
    h.fail("整表 SELECT 之后必须正好一行", "没办法继续判后面那些列");
    return;
  }
  h.eq_int(static_cast<int64_t>(t.row_count()), 1, "一行");
  h.eq_int(static_cast<int64_t>(t.column_count()), 12, "十二列");

  // 列名与列序：逐字节比。列序错了 `at(row, c)` 那套就全错位了。
  for (size_t c = 0; c < kTypesColumnCount && c < t.columns().size(); ++c) {
    h.eq_text(t.columns()[c], kTypesColumns[c], "列名与列序");
  }

  const uvcpp_db_row& row = t.rows()[0];

  // 契约层：值域。
  h.eq_int(row["i_val"].to_int64(), 42, "INT 往返");
  h.eq_double(row["d_val"].to_double(), 3.5, "DOUBLE 往返");
  h.eq_text(row["s_val"].to_text(), "hello", "TEXT 往返");
  // 金额列：**值**必须一样（三家都读得出 1234.56）。**类型**允许不同 ——
  // SQLite 是 TEXT、另外两家是 double，见 `decimal_column_decl()` 的注释。
  h.eq_double(row["dec_val"].to_double(), 1234.56, "金额列读成 1234.56");
  if (!h.d->decimal_is_native()) {
    h.eq_text(row["dec_val"].to_text(), "1234.56",
              "非原生定点列（TEXT）能逐字节往返，不丢精度");
  } else {
    h.check(row["dec_val"].type() == uvcpp::uvcpp_db_type::DOUBLE,
            "原生定点列被读成 DOUBLE（有意的精度取舍，文档里写明）");
  }

  // 契约层：blob 逐字节。含 0x00 与 0xFF —— 这两枚正是"当 C 字符串处理"会
  // 炸的两个字节（前者截断、后者在有符号 char 下变负）。
  h.eq_text(row["b_val"].bytes(), blob_bytes, "BLOB 逐字节往返（含 0x00 / 0xFF）");
  h.eq_int(static_cast<int64_t>(row["b_val"].size()), 4, "BLOB 长度");

  // 语义层：类型标签允许不同（SQLite 的布尔就是 INTEGER），值必须一样。
  h.check(row["flag_val"].to_bool(), "BOOL 列读成 true");
  h.eq_int(row["flag_val"].to_int64(), 1, "BOOL 列也读得出 1");

  h.check(row["n_val"].is_null(), "真 NULL 读回来还是 NULL");
}

/// 3. **空串不是 NULL。**
///
/// 这是原库的一个真缺陷（`SqlValue` 把空串折成 NULL），也是迁移过来之后最
/// 容易悄悄复发的一处：三家的绑定路径各不相同（SQLite 的 `SQLITE_TRANSIENT`、
/// MySQL 的 `MYSQL_BIND` 空缓冲、PG 的文本参数），**任何一条**把长度 0 当成
/// "没给值"就会退化成 NULL。
///
/// 判据用**双向**：空串列必须是 `""` 且 `!is_null()`，NULL 列必须 `is_null()`。
/// 只判一边的话，"全读成 NULL"或"全读成空串"都能过一半。
inline void test_empty_string_is_not_null(harness& h, const std::string& table) {
  uvcpp_db_table t;
  h.ok(h.db->query("SELECT n_val, e_val FROM " + table, &t), "取空串 / NULL 两列");
  if (t.row_count() != 1) {
    h.fail("空串 === NULL 一测：没能拿到那一行", "row_count 不是 1");
    return;
  }
  const uvcpp_db_row& row = t.rows()[0];
  h.check(row["n_val"].is_null(), "NULL 列 is_null()");
  h.check(!row["e_val"].is_null(), "空串列 **不是** NULL");
  h.eq_text(row["e_val"].to_text(), "", "空串列的文本是空串");
  h.check(row["e_val"].type() != uvcpp::uvcpp_db_type::NIL, "空串列的类型不是 NIL");
  h.eq_int(row["e_val"].size(), 0, "空串列长度 0");

  // 反向：拿空串当**参数**发回去，也不能变成 NULL。
  uvcpp_db_table t2;
  h.ok(h.db->query("SELECT s_val FROM " + table + " WHERE e_val = " + h.d->ph(1),
                   {std::string("")}, &t2),
       "用空串作参数能查到（不是 IS NULL）");
  h.eq_int(static_cast<int64_t>(t2.row_count()), 1, "空串参数命中了那一行");
}

/// 4. 长文本与长 blob：驱动层的缓冲区截断就死在这一条上。
///
/// MySQL 的预处理协议会在缓冲不够时给 `MYSQL_DATA_TRUNCATED` 并把 `error`
/// 标志置位 —— 原库直接忽略它，于是长文本**静默截断**。这里用 3000 字节
/// （大于任何默认的 255 / 1024 缓冲）把它钉住。
inline void test_long_values(harness& h, const std::string& table) {
  std::string long_text;
  for (int i = 0; i < 300; ++i) long_text.append("0123456789");
  std::string long_blob;
  for (int i = 0; i < 300; ++i) long_blob.push_back(static_cast<char>(i % 256));

  const std::string ins = "INSERT INTO " + table + " (s_val, b_val) VALUES (" +
                          h.d->ph(1) + ", " + h.d->ph(2) + ")";
  h.ok(h.db->execute(ins, {long_text, uvcpp_db_value::blob(long_blob)}),
       "插入 3000 字节文本 / blob");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT s_val, b_val FROM " + table +
                       " WHERE s_val = " + h.d->ph(1),
                   {long_text}, &t),
       "按 3000 字节文本查回来");
  if (t.row_count() != 1) {
    h.fail("长文本往返", "没查到那一行");
    return;
  }
  h.eq_int(static_cast<int64_t>(t.rows()[0]["s_val"].size()), 3000,
           "长文本没有被截断");
  h.check(t.rows()[0]["s_val"].bytes() == long_text, "长文本逐字节相等");
  h.check(t.rows()[0]["b_val"].bytes() == long_blob, "长 blob 逐字节相等");

  h.ok(h.db->execute("DELETE FROM " + table + " WHERE s_val = " + h.d->ph(1),
                     {long_text}),
       "清掉长文本那一行");
}

/// 5. 时间三类：能存进去、能原样读回来。
///
/// 期望值一律用 `to_text()` 逐字节判 —— 本库对三类的表示统一是
/// `YYYY-MM-DD` / `HH:MM:SS` / `YYYY-MM-DD HH:MM:SS`，这是三家都能无损往返
/// 的形状（SQLite 本来就没有日期类型，PG 的文本格式恰好就是这个）。
inline void test_temporal(harness& h, const std::string& table) {
  uvcpp_db_table t;
  h.ok(h.db->query("SELECT dt_val, dd_val, tt_val FROM " + table, &t),
       "取时间三类");
  if (t.row_count() != 1) {
    h.fail("时间往返", "没拿到那一行");
    return;
  }
  const uvcpp_db_row& row = t.rows()[0];
  h.eq_text(row["dt_val"].to_text(), "2026-10-10 12:34:56", "DATETIME 往返");
  h.eq_text(row["dd_val"].to_text(), "2026-10-10", "DATE 往返");
  h.eq_text(row["tt_val"].to_text(), "12:34:56", "TIME 往返");

  if (h.d->has_native_temporal()) {
    // 有原生类型时，值本身也要带上类型标签；否则调用方无法把日期和普通
    // 字符串分开（这正是"日期列在读出来之后还能当日期用"的前提）。
    h.check(row["dd_val"].type() == uvcpp::uvcpp_db_type::DATE,
            "原生 DATE 列的类型标签是 DATE");
    h.check(row["dt_val"].type() == uvcpp::uvcpp_db_type::DATETIME,
            "原生 DATETIME 列的类型标签是 DATETIME");
  } else {
    h.skip("原生时间类型标签", "这个后端没有原生时间类型，只能按 TEXT 存");
  }

  // 时间列**当参数发回去**，走的是绑定那条路（与读结果的格式化解耦）。
  uvcpp_db_table t2;
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table + " WHERE dd_val = " +
                       h.d->ph(1),
                   {std::string("2026-10-10")}, &t2),
       "日期当参数发回去");
  if (t2.row_count() == 1) {
    h.eq_int(t2.rows()[0][0].to_int64(), 1, "按日期参数命中一行");
  } else {
    h.fail("按日期参数命中一行", "没拿到计数结果");
  }
}

/// 6. `last_insert_id()`。三家的语义**不一样**，这里要把不一样的地方说清楚，
/// 而不是假装一样：
///
///   * SQLite：`sqlite3_last_insert_rowid()`，**这条连接**上最近一次成功
///     INSERT 的 rowid。
///   * MySQL：`mysql_insert_id()`，同上，是**连接级**的。
///   * PostgreSQL：`SELECT lastval()`，是**会话级**的最近一次 `nextval()`，
///     所以它甚至能被 `SELECT nextval(...)` 单独改掉。
///
/// 共同点是这一条判据：**插一行之后，拿到的 id 能反过来查到那一行**。
/// 用"能查到"而不是"等于 1"，是因为三家的起始值不同（PG 的序列从 1 开始、
/// 但被 DROP/CREATE 过就不一定）。
inline void test_last_insert_id(harness& h, const std::string& table) {
  if (!h.d->supports_last_insert_id()) {
    h.skip("last_insert_id", "这个后端没有该语义");
    return;
  }
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP serial 表");
  h.ok(h.db->execute(h.d->create_serial_table(table)), "建自增表");

  uvcpp_db_value id;
  h.ok(h.db->insert("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                    {"first"}, &id),
       "insert() 返回自增 id");
  h.check(!id.is_null(), "insert() 拿到的 id 不是 NULL");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT name FROM " + table + " WHERE id = " + h.d->ph(1),
                   {id}, &t),
       "拿 id 反查那一行");
  if (t.row_count() == 1) {
    h.eq_text(t.rows()[0]["name"].to_text(), "first", "反查到的就是刚插的那行");
  } else {
    h.fail("反查到刚插的那行", "row_count 不是 1");
  }

  // 再插一行：id 必须变，且比上一个大（自增的**意义**就在这）。
  uvcpp_db_value id2;
  h.ok(h.db->insert("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                    {"second"}, &id2),
       "第二次 insert()");
  h.check(id2.to_int64() > id.to_int64(), "第二次的 id 更大");
}

/// 7. 事务：回滚要真的回滚，提交要真的留下来。
///
/// 原库的 `DatabaseManager` 在取连接前 `mysql_ping`、断了就静默重连 —— 那样
/// 一次"看起来成功"的 UPDATE 可能在事务被丢掉之后才返回。所以"事务边界是真
/// 的"这件事必须有一条断言，否则那条静默重连的路径回来了也没人发现。
inline void test_transaction(harness& h, const std::string& table) {
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP tx 表");
  h.ok(h.db->execute(h.d->create_serial_table(table)), "建 tx 表");

  // 回滚
  h.ok(h.db->begin(), "BEGIN");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {"rolled-back"}),
       "事务内 INSERT");
  h.ok(h.db->rollback(), "ROLLBACK");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t), "回滚后计数");
  // 用 `at()` 而不是 `rows()[0]`：查询万一失败，`rows()` 是空的，
  // `rows()[0]` 越界会把这个进程直接带走（本套件真的这么崩过一次）。
  // `at()` 越界返回静态 NULL —— 这是 `uvcpp_db_table` 写在头里的契约。
  h.eq_int(t.at(0, 0).to_int64(), 0, "ROLLBACK 之后那一行不存在");

  // 提交
  h.ok(h.db->begin(), "BEGIN（第二次）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {"committed"}),
       "事务内 INSERT（第二次）");
  h.ok(h.db->commit(), "COMMIT");

  uvcpp_db_table t2;
  h.ok(h.db->query("SELECT name FROM " + table, &t2), "提交后计数");
  h.eq_int(static_cast<int64_t>(t2.row_count()), 1, "COMMIT 之后那一行在");
  h.eq_text(t2.at(0, "name").to_text(), "committed", "提交的是那一行");

  // 提交之后再回滚：必须报错，而不是"悄悄再开一个事务"。
  // 三家对"没有活动事务时 ROLLBACK"的反应不同（有的是警告不是错误），
  // 所以这里**不**判具体状态码，只判"库没崩、连接还活着、数据还在"。
  const uvcpp_db_status st = h.db->rollback();
  h.check(uvcpp::uvcpp_db_ok(st) || st == uvcpp_db_status::EXEC_FAILED,
          "空事务上 ROLLBACK 要么成功要么明确报错");
  h.check(h.db->is_open(), "空事务上 ROLLBACK 之后连接还活着");
}

/// 把 `rows[index]` 的 code 改成与 `source` 相同 —— 造一个"第 index 行违反唯一
/// 约束"的批。单独拎出来是为了让上面那两条失败判据读起来只剩断言。
inline void story_duplicate_row(std::vector<uvcpp_db_params>& rows, size_t index,
                                size_t source) {
  if (index >= rows.size() || source >= rows.size()) return;
  const std::string duplicated = rows[source][0].to_text();
  rows[index] = uvcpp_db_params{duplicated, rows[index][1]};
}

/// 15. **批量执行**（`uvcpp_db_client::execute_batch()`）。
///
/// 这一组钉四件事，每一件都是这个 API 存在理由的一半：
///
///   1. **1000 行真的都进去了** —— `affected == 1000`，表里的行数也是 1000；
///   2. **中途坏一行时 `atomic` 的分工**：`true` → 一行不留；`false` → 坏行之前
///      那些留着，`affected` 报的就是它们，`last_error()` 以 `[row N]` 起头；
///   3. **失败行号指得准** —— 坏行是第 500 行，报的就必须是 500（从 0 数）；
///   4. **吞吐**：同样 1000 行，`for execute()` 与 `execute_batch()` 各打一行
///      毫秒读数。这是**观测值**，不是断言（机器不同、服务端版本不同，毫秒数
///      本来就不该被钉死）；但"快路真的少做了 prepare"这件事只有在同一次运行、
///      同一份数据上量才有说服力，所以它必须在这里真跑一遍，不能只写在文档里。
inline void test_batch(harness& h, const std::string& table) {
  std::cout << "-- 批量执行 --" << std::endl;

  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP batch 表");
  h.ok(h.db->execute("CREATE TABLE " + table + " (id " +
                         h.d->serial_pk_type() +
                         ", code VARCHAR(64) NOT NULL UNIQUE, v INTEGER)"),
       "建带唯一约束的 batch 表");

  const size_t kRows = 1000;
  const std::string ins = "INSERT INTO " + table + " (code, v) VALUES (" +
                          h.d->ph(1) + ", " + h.d->ph(2) + ")";

  // ---- 1. 1000 行 --------------------------------------------------------
  std::vector<uvcpp_db_params> rows;
  rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    rows.push_back({std::string("c") + std::to_string(i),
                    static_cast<int64_t>(i)});
  }
  int64_t affected = -1;
  h.ok(h.db->execute_batch(ins, rows, &affected), "execute_batch 第一次（1000 行）");
  h.eq_int(affected, static_cast<int64_t>(kRows),
           "execute_batch 的 affected == 1000");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t), "批量之后计数");
  h.eq_int(t.at(0, 0).to_int64(), static_cast<int64_t>(kRows),
           "表里的行数也是 1000");

  // ---- 2. 失败路径：坏行在第 500 行 --------------------------------------
  // code 唯一：让第 500 行重复第 10 行的 code，于是它在第 500 行失败。
  story_duplicate_row(rows, 500, 10);

  // atomic=true（默认）：整批回滚，一行不留。
  h.ok(h.db->execute("DELETE FROM " + table), "清空 batch 表（atomic=true）");
  affected = -1;
  const uvcpp_db_status st_atomic = h.db->execute_batch(ins, rows, &affected);
  h.check(!uvcpp::uvcpp_db_ok(st_atomic), "atomic=true 时坏行让整批失败");
  h.eq_int(affected, 0, "atomic=true 失败时 affected 归零（回滚了）");
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
       "atomic=true 失败后计数");
  h.eq_int(t.at(0, 0).to_int64(), 0, "atomic=true 时表里一行都不留");
  h.check(h.db->last_error().find("[row 500]") == 0,
          "last_error 以 [row 500] 起头（实得：" + h.db->last_error() + "）");

  // atomic=false：前 500 行留着，坏行之后的不再执行。
  h.ok(h.db->execute("DELETE FROM " + table), "清空 batch 表（atomic=false）");
  uvcpp::uvcpp_db_batch_options opts;
  opts.atomic = false;
  affected = -1;
  const uvcpp_db_status st_loose = h.db->execute_batch(ins, rows, &affected, opts);
  h.check(!uvcpp::uvcpp_db_ok(st_loose), "atomic=false 时坏行同样报失败");
  h.eq_int(affected, 500, "atomic=false 时 affected 是坏行之前那些行");
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
       "atomic=false 失败后计数");
  h.eq_int(t.at(0, 0).to_int64(), 500, "atomic=false 时前 500 行留在表里");
  h.check(h.db->last_error().find("[row 500]") == 0,
          "atomic=false 时失败行也指向 500");

  // ---- 3. 空批 / 参数个数 ------------------------------------------------
  affected = -1;
  h.ok(h.db->execute_batch(ins, std::vector<uvcpp_db_params>(), &affected),
       "空批是 OK，不是失败");
  h.eq_int(affected, 0, "空批的 affected 是 0");

  std::vector<uvcpp_db_params> wrong;
  wrong.push_back({std::string("only-one")});  // 语句要 2 个参数
  affected = -1;
  h.eq_status(h.db->execute_batch(ins, wrong, &affected),
              uvcpp_db_status::BIND_FAILED, "参数个数对不上 -> BIND_FAILED");
  h.eq_int(affected, 0, "参数个数对不上时一行都没执行");

  // ---- 4. 吞吐 -----------------------------------------------------------
  // 三段，因为"快"有两种来路，混在一起量会把话说错：
  //   ① 逐条 execute（**不**包事务）—— 最朴素的那条路，每条都自动提交；
  //   ② 逐条 execute 包在一个事务里 —— 与 ③ 是同一个事务边界，差别只剩
  //      "每行都重新 prepare"；
  //   ③ execute_batch —— 同一条事务边界，只 prepare 一次。
  // ① 与 ② 的差是事务边界（SQLite 上就是 fsync 次数），② 与 ③ 的差才是这个
  // API 本身省下的东西。只印 ① 与 ③ 会把"事务边界"的收益记到 prepare 头上。
  h.ok(h.db->execute("DELETE FROM " + table), "清空 batch 表（吞吐对比）");
  std::vector<uvcpp_db_params> clean_rows;
  clean_rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    clean_rows.push_back({std::string("c") + std::to_string(i),
                          static_cast<int64_t>(i)});
  }
  {
    const auto t0 = std::chrono::steady_clock::now();
    bool ok_all = true;
    for (size_t i = 0; i < kRows; ++i) {
      if (!uvcpp::uvcpp_db_ok(h.db->execute(ins, clean_rows[i]))) {
        ok_all = false;
        break;
      }
    }
    const long loop_ms = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    h.check(ok_all, "逐条 execute（不包事务）的 1000 行全部成功");

    h.ok(h.db->execute("DELETE FROM " + table), "再清空（事务内循环）");
    const auto t1 = std::chrono::steady_clock::now();
    bool tx_ok = uvcpp::uvcpp_db_ok(h.db->begin());
    for (size_t i = 0; tx_ok && i < kRows; ++i) {
      tx_ok = uvcpp::uvcpp_db_ok(h.db->execute(ins, clean_rows[i]));
    }
    h.ok(tx_ok ? h.db->commit() : h.db->rollback(), "事务内循环收尾");
    const long tx_loop_ms = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t1)
            .count());
    h.check(tx_ok, "事务内逐条 execute 的 1000 行全部成功");

    h.ok(h.db->execute("DELETE FROM " + table), "再清空（批量那一半）");
    const auto t2 = std::chrono::steady_clock::now();
    int64_t batch_affected = -1;
    h.ok(h.db->execute_batch(ins, clean_rows, &batch_affected),
         "execute_batch 1000 行");
    const long batch_ms = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t2)
            .count());
    h.eq_int(batch_affected, static_cast<int64_t>(kRows), "批量那一半也是 1000 行");

    std::cout << "  吞吐（1000 行，本机）：for execute() " << loop_ms
              << " ms / for execute() 包事务 " << tx_loop_ms
              << " ms / execute_batch() " << batch_ms << " ms" << std::endl;
  }

  // ---- 5. 嵌套事务：atomic=true 必须拒绝，而不是替调用方折成一层 ----------
  h.ok(h.db->execute("DELETE FROM " + table), "清空 batch 表（事务判据）");
  h.ok(h.db->begin(), "BEGIN");
  std::vector<uvcpp_db_params> one;
  one.push_back({std::string("in-tx"), int64_t(1)});
  affected = -1;
  h.eq_status(h.db->execute_batch(ins, one, &affected),
              uvcpp_db_status::MISUSE,
              "已开着事务时 atomic=true -> MISUSE（不嵌套）");
  h.ok(h.db->rollback(), "ROLLBACK");

  h.ok(h.db->execute("DROP TABLE " + table), "清理 batch 表");
}

/// 7.1 保存点。**验收的那条路径**逐字落在这一组的第一段：
///
///   插 1 行（在事务外，先提交）→ `SAVEPOINT A` → 插 1 行 → `ROLLBACK TO A`
///   → 表里 1 行 → 再回滚到 A **之前**（用第二个保存点 B，它打在 A 之前）
///   → 表里 0 行。
///
/// "回滚到 A 之前"不能靠"再 `ROLLBACK TO A` 一次" —— 各家对同名的处置不一样
/// （SQL Server 直接退了一层，另几家原地不动）。所以用**另一个更早的保存点**
/// 来表达，语义在各家都一样。
///
/// 后面几段把各家的**差异**逐条钉住，而不是把某一家当基准：
///
///   * 名字校验：`[A-Za-z0-9_]{1,32}` 之外的一律 `BAD_ARG`，且**不发语句**；
///   * 保存点在事务外：SQLite 隐式开事务、PG 报错，本模块**不替调用方拦**；
///   * 同名重复：MySQL 覆盖、其余叠栈（见 `duplicate_savepoint_names_overwrite()`）；
///   * `ROLLBACK TO` 之后保存点还在不在（`rollback_to_releases_savepoint()`）；
///   * `RELEASE` 之后还能不能回滚到它；
///   * 名字大小写（`savepoint_names_case_insensitive()`）；
///   * 无论哪条路，**事务本身都没被结束** —— 最后 `ROLLBACK` 掉，表回到空。
inline void test_savepoint(harness& h, const std::string& table) {
  std::cout << "-- 保存点 --" << std::endl;

  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP 保存点用例的表");
  h.ok(h.db->execute(h.d->create_serial_table(table)), "建保存点用例的表");

  // ---- 1. 验收路径 ------------------------------------------------------
  // 事务内先打一个更早的保存点 B（它代表"插入第一行之前"），然后：
  // 插 1 行 → 打 A → 再插 1 行 → 回滚到 A（剩 1 行）→ 回滚到 B（0 行）。
  //
  // 为什么"回滚到 A 之前"要用 B 而不是"再回滚到 A 一次"：各家对同名保存点
  // 被回滚之后的行为不一样（SQL Server 会再撤一层，另几家原地不动），用 B
  // 表达才是三家语义一致的那个"更早的点"。
  h.ok(h.db->begin(), "BEGIN（验收路径）");
  h.ok(h.db->savepoint("B"), "SAVEPOINT B（第一行之前）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("before-A")}),
       "插 1 行（A 之前）");
  h.ok(h.db->savepoint("A"), "SAVEPOINT A");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("after-A")}),
       "A 之后插 1 行");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t), "回滚前计数");
  h.eq_int(t.at(0, 0).to_int64(), 2, "回滚前是 2 行");

  h.ok(h.db->rollback_to("A"), "ROLLBACK TO A");
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t), "回滚到 A 之后计数");
  h.eq_int(t.at(0, 0).to_int64(), 1, "回滚到 A 之后是 1 行");
  h.ok(h.db->query("SELECT name FROM " + table, &t), "取回剩下的那一行");
  h.eq_text(t.at(0, "name").to_text(), "before-A", "剩下的是 A 之前插的那一行");

  h.ok(h.db->rollback_to("B"), "ROLLBACK TO B（A 之前）");
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
       "回滚到 B 之后计数");
  h.eq_int(t.at(0, 0).to_int64(), 0, "回滚到 A 之前是 0 行");

  // 事务本身还在：往里再插一行、再提交，那一行必须留下 —— 证明保存点回滚
  // **没有**把事务结束掉（这与 `rollback()` 是两件事）。
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("still-in-tx")}),
       "保存点回滚之后事务仍然可用");
  h.ok(h.db->commit(), "COMMIT（验收路径）");
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t), "提交之后计数");
  h.eq_int(t.at(0, 0).to_int64(), 1, "提交之后留下 1 行");

  // ---- 2. 名字校验 ------------------------------------------------------
  // 每一条都必须**不发语句**就失败：如果发了，后端会把空名字/带空格的名字
  // 报成语法错（PREPARE_FAILED / EXEC_FAILED），而那时调用方会去查 SQL。
  const char* const bad_names[] = {
      "",                       // 空
      "has space",              // 空格
      "semi;colon",             // 语句分隔符 —— 拼进 SQL 就是注入面
      "quote'name",             // 单引号
      "back`tick",              // 反引号
      "dash-name",              // 连字符
      "中文名字",               // 非 ASCII
      "0123456789012345678901234567890123",  // 33 字符，超过上限 32
  };
  for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i) {
    h.eq_status(h.db->savepoint(bad_names[i]), uvcpp_db_status::BAD_ARG,
                std::string("非法名字 -> BAD_ARG：[") + bad_names[i] + "]");
    h.eq_status(h.db->rollback_to(bad_names[i]), uvcpp_db_status::BAD_ARG,
                std::string("rollback_to 非法名字 -> BAD_ARG：[") + bad_names[i] +
                    "]");
    h.eq_status(h.db->release_savepoint(bad_names[i]),
                uvcpp_db_status::BAD_ARG,
                std::string("release_savepoint 非法名字 -> BAD_ARG：[") +
                    bad_names[i] + "]");
  }
  // 32 字符正好是上界，必须收下（这一格同时钉住了"上界是 32 而不是 31"）。
  {
    h.ok(h.db->begin(), "BEGIN（32 字符名字）");
    h.ok(h.db->savepoint("01234567890123456789012345678901"),
         "32 字符名字合法");
    h.ok(h.db->rollback_to("01234567890123456789012345678901"),
         "32 字符名字能回滚");
    h.ok(h.db->rollback(), "ROLLBACK（32 字符名字）");
  }

  // ---- 3. 同名重复 ------------------------------------------------------
  // 先清掉上一段留下的那一行，否则下面的计数会把它算进去。
  h.ok(h.db->execute("DELETE FROM " + table), "清空（同名重复）");
  // 先插 r1、打 D，再插 r2、再打同名 D，再插 r3。
  h.ok(h.db->begin(), "BEGIN（同名重复）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("r1")}),
       "同名：插 r1");
  h.ok(h.db->savepoint("D"), "同名：SAVEPOINT D（第一次）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("r2")}),
       "同名：插 r2");
  h.ok(h.db->savepoint("D"), "同名：SAVEPOINT D（第二次，不报错）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("r3")}),
       "同名：插 r3");

  h.ok(h.db->rollback_to("D"), "同名：第一次 ROLLBACK TO D");
  h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
       "同名：第一次回滚后计数");
  h.eq_int(t.at(0, 0).to_int64(), 2, "同名：撤销 r3，剩下 r1/r2");

  // 各家分歧就在这一步：MySQL 已经把第一次的 D 覆盖掉了，第二次回滚会失败（1305）；
  // SQL Server 的 `ROLLBACK TRANSACTION` 会**释放**那个保存点，于是第二次回滚退到更早
  // 那一层（撤掉 r2）；SQLite / PostgreSQL 的保存点叠着不弹，`ROLLBACK TO` 只认最近的
  // 那一个，第二次回滚原地不动（实测 SQLite：计数仍是 2）。
  if (h.d->duplicate_savepoint_names_overwrite()) {
    const uvcpp_db_status st = h.db->rollback_to("D");
    h.check(!uvcpp::uvcpp_db_ok(st),
            "MySQL 覆盖同名保存点：第二次 ROLLBACK TO D 必须失败（实得 " +
                std::string(uvcpp::uvcpp_db_status_name(st)) + "）");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "同名（覆盖）：第二次回滚失败后计数");
    h.eq_int(t.at(0, 0).to_int64(), 2, "同名（覆盖）：失败不改数据，仍是 r1/r2");
  } else if (h.d->rollback_to_releases_savepoint()) {
    h.ok(h.db->rollback_to("D"), "同名（释放）：第二次 ROLLBACK TO D 退到更早那层");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "同名（释放）：第二次回滚后计数");
    h.eq_int(t.at(0, 0).to_int64(), 1, "同名（释放）：撤销 r2，只剩 r1");
  } else {
    h.ok(h.db->rollback_to("D"), "同名（不弹）：第二次 ROLLBACK TO D 仍成功");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "同名（不弹）：第二次回滚后计数");
    h.eq_int(t.at(0, 0).to_int64(), 2,
             "同名（不弹）：保存点不弹出，回滚原地不动，仍是 r1/r2");
  }
  h.ok(h.db->rollback(), "ROLLBACK（同名重复）");

  // ---- 4. ROLLBACK TO 之后保存点还在不在 -------------------------------
  h.ok(h.db->execute("DELETE FROM " + table), "清空保存点用例的表");
  h.ok(h.db->begin(), "BEGIN（保存点存活）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("s1")}),
       "存活：插 s1");
  h.ok(h.db->savepoint("S"), "存活：SAVEPOINT S");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("s2")}),
       "存活：插 s2");
  h.ok(h.db->rollback_to("S"), "存活：第一次回滚到 S");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("s3")}),
       "存活：插 s3");

  if (h.d->rollback_to_releases_savepoint()) {
    // SQL Server：回滚之后 S 已经没了。第二次 ROLLBACK TO S 在"第一次回滚
    // 之前"的状态上再撤一层，把 s1 也撤掉；第三次就报 "没有这个名字"
    // （Msg 6401），而**事务不受影响**（实测：报完还能继续插、还能提交）。
    h.ok(h.db->rollback_to("S"), "存活：SQL Server 第二次回滚到 S 仍能执行");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "存活：SQL Server 第二次回滚后计数");
    h.eq_int(t.at(0, 0).to_int64(), 0,
             "存活：SQL Server 的 ROLLBACK TO 消耗了保存点，再撤一层到 s1 之前");
    const uvcpp_db_status third = h.db->rollback_to("S");
    h.check(!uvcpp::uvcpp_db_ok(third),
            "存活：SQL Server 保存点被消耗后第三次回滚必须失败（实得 " +
                std::string(uvcpp::uvcpp_db_status_name(third)) + "）");
    h.check(h.db->is_open(), "存活：第三次回滚失败之后连接还在");
  } else {
    h.ok(h.db->rollback_to("S"), "存活：第二次回滚到 S（回滚不动那个保存点）");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "存活：第二次回滚后计数");
    h.eq_int(t.at(0, 0).to_int64(), 1, "存活：回滚撤掉 s3，只剩 s1");
  }
  h.ok(h.db->rollback(), "ROLLBACK（保存点存活）");

  // ---- 5. RELEASE -------------------------------------------------------
  h.ok(h.db->execute("DELETE FROM " + table), "清空（RELEASE）");
  h.ok(h.db->begin(), "BEGIN（RELEASE）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("rel1")}),
       "RELEASE：插 rel1");
  h.ok(h.db->savepoint("R"), "RELEASE：SAVEPOINT R");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("rel2")}),
       "RELEASE：插 rel2");
  if (h.d->release_savepoint_supported()) {
    h.ok(h.db->release_savepoint("R"), "RELEASE SAVEPOINT R");
    // 释放之后不能再回滚到它 —— 这是 RELEASE 与"回滚"之间唯一承重的区别。
    const uvcpp_db_status st = h.db->rollback_to("R");
    h.check(!uvcpp::uvcpp_db_ok(st),
            "释放之后 ROLLBACK TO R 必须失败（实得 " +
                std::string(uvcpp::uvcpp_db_status_name(st)) + "）");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "释放之后回滚失败，计数");
    h.eq_int(t.at(0, 0).to_int64(), 2, "释放之后回滚失败不改数据（rel1/rel2 都在）");
  } else {
    h.eq_status(h.db->release_savepoint("R"), uvcpp_db_status::UNSUPPORTED,
                "没有 RELEASE 语法的后端 -> UNSUPPORTED");
    h.check(!h.db->last_error().empty(),
            "UNSUPPORTED 时必须写明是哪个后端没有这条语法");
    // 没有 RELEASE 也不该让数据错位：R 仍然在，回滚它只撤掉 rel2 —— **第一次**
    // 回滚是这样。第二次回滚就走到了 SQL Server 那条"保存点被消耗"的路上
    // （对象已经没了，报 Msg 6401），所以这一支只回滚一次。
    h.ok(h.db->rollback_to("R"), "无 RELEASE 的后端仍能回滚到 R");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "无 RELEASE 后端回滚后计数");
    h.eq_int(t.at(0, 0).to_int64(), 1, "无 RELEASE 后端回滚撤掉 rel2，只剩 rel1");
  }
  h.ok(h.db->rollback(), "ROLLBACK（RELEASE）");

  // ---- 6. 名字大小写 ----------------------------------------------------
  // 名字统一加引号之后，MySQL / SQL Server 仍然不敏感（它们的标识符规则
  // 就是这样），而 PG / SQLite / Oracle 会区分。两支都钉住 —— 不判的话，
  // "InnoDB 上写了 A 用 a 回滚也能过"会变成一个没人知道的隐性依赖。
  h.ok(h.db->execute("DELETE FROM " + table), "清空（大小写）");
  h.ok(h.db->begin(), "BEGIN（大小写）");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("case1")}),
       "大小写：插 case1");
  h.ok(h.db->savepoint("CaseA"), "大小写：SAVEPOINT CaseA");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {std::string("case2")}),
       "大小写：插 case2");
  const uvcpp_db_status case_st = h.db->rollback_to("casea");
  if (h.d->savepoint_names_case_insensitive()) {
    h.ok(case_st, "大小写不敏感的后端：用 casea 回滚 CaseA 成功");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "大小写（不敏感）：计数");
    h.eq_int(t.at(0, 0).to_int64(), 1, "大小写（不敏感）：case2 被撤掉");
  } else {
    h.check(!uvcpp::uvcpp_db_ok(case_st),
            "大小写敏感的后端：用 casea 回滚 CaseA 必须失败（实得 " +
                std::string(uvcpp::uvcpp_db_status_name(case_st)) + "）");
    h.ok(h.db->rollback_to("CaseA"), "大小写敏感的后端：用原名回滚成功");
    h.ok(h.db->query("SELECT COUNT(*) AS c FROM " + table, &t),
         "大小写（敏感）：计数");
    h.eq_int(t.at(0, 0).to_int64(), 1, "大小写（敏感）：case2 被撤掉");
  }
  h.ok(h.db->rollback(), "ROLLBACK（大小写）");

  // ---- 7. 事务外 --------------------------------------------------------
  // 这一节**不判成功/失败**，只判"行为落在它该落的那一类"：SQLite 会隐式
  // 开一个事务、PostgreSQL 报错、MySQL 报"保存点不存在"、Oracle 接受。
  // 把它们统一成一种行为等于给出一种它做不到的保证 —— 所以这里只钉两件事：
  // 不崩、连接还在。具体读数印在日志里。
  {
    const uvcpp_db_status st = h.db->savepoint("outside");
    std::cout << "  [记] 事务外 SAVEPOINT -> "
              << uvcpp::uvcpp_db_status_name(st)
              << (h.db->last_error().empty() ? "" : "（" + h.db->last_error() + "）")
              << std::endl;
    if (uvcpp::uvcpp_db_ok(st)) {
      // SQLite / Oracle 会隐式开一个事务。把那个事务收掉，免得脏状态漏到下一组。
      const uvcpp_db_status rb = h.db->rollback();
      std::cout << "  [记] 事务外 SAVEPOINT 之后 ROLLBACK -> "
                << uvcpp::uvcpp_db_status_name(rb) << std::endl;
    }
    h.check(h.db->is_open(), "事务外 SAVEPOINT 之后连接还活着");
  }

  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "清理保存点用例的表");
}

/// 8. 外键约束：真的生效吗。
///
/// SQLite 的外键默认**是关的**（所以驱动 `open()` 里那句
/// `PRAGMA foreign_keys = ON` 是承重的）。这一条就是它的见证：关着的话插一条
/// 悬空外键会成功，而"成功"是这里最不该出现的结果。
inline void test_foreign_key(harness& h) {  if (!h.d->enforces_foreign_keys()) {
    h.skip("外键约束", "这个后端不强制外键");
    return;
  }
  const std::string parent = "uvcpp_fk_parent";
  const std::string child = "uvcpp_fk_child";
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + child), "DROP 子表");
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + parent), "DROP 父表");
  h.ok(h.db->execute(h.d->create_serial_table(parent)), "建父表");
  h.ok(h.db->execute("CREATE TABLE " + child + " (id " +
                         h.d->serial_pk_type() +
                         ", parent_id BIGINT, FOREIGN KEY (parent_id)"
                         " REFERENCES " +
                         parent + "(id))"),
       "建带外键的子表");

  const uvcpp_db_status st = h.db->execute(
      "INSERT INTO " + child + " (parent_id) VALUES (999999)");
  h.check(!uvcpp::uvcpp_db_ok(st),
          "插入悬空外键必须失败（SQLite 若 PRAGMA 没打开就会成功）");

  h.ok(h.db->execute("DROP TABLE " + child), "清理子表");
  h.ok(h.db->execute("DROP TABLE " + parent), "清理父表");
}

/// 9. 模式自省：表名列表与列定义。
inline void test_schema(harness& h, const std::string& table) {
  std::vector<std::string> names;
  h.ok(h.db->table_names(&names), "table_names()");
  bool found = false;
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == table) found = true;
  }
  h.check(found, "table_names() 里有刚建的表");

  uvcpp_db_table schema;
  h.ok(h.db->table_schema(table, &schema), "table_schema()");
  h.check(schema.row_count() >= 12, "模式里至少 12 列");

  // 归一化过的四列：name / type / nullable / key。列名本身就是契约
  // （`uvcpp_db.h` 里写着），三家必须一样。
  const std::vector<std::string>& cols = schema.columns();
  h.check(!cols.empty() && cols[0] == "name", "模式第一列是 name");
  bool has_key = false, has_nullable = false;
  for (size_t i = 0; i < cols.size(); ++i) {
    if (cols[i] == "key") has_key = true;
    if (cols[i] == "nullable") has_nullable = true;
  }
  h.check(has_key, "模式里有 key 列");
  h.check(has_nullable, "模式里有 nullable 列");

  // 主键列必须被认出来（PRI_KEY_FLAG / PRIMARY KEY 约束 / PRAGMA 三条路
  // 各写各的，这里判的是三条路给出同一个答案）。
  bool pk_seen = false;
  for (size_t r = 0; r < schema.row_count(); ++r) {
    const uvcpp_db_row& row = schema.rows()[r];
    if (row["name"].to_text() == "id" && !row["key"].to_text().empty()) {
      pk_seen = true;
    }
  }
  h.check(pk_seen, "id 列被标成主键");
}

/// 10. 错误路径。**每一条都必须"不执行任何语句"地失败**，而不是执行一半。
inline void test_errors(harness& h, const std::string& table) {
  // 语法错与表不存在，在**准备期**就报出来的后端是 PREPARE_FAILED；准备是空操作
  // 的那种驱动（`prepares_eagerly() == false`，ODBC 到 sqliteodbc 就是）要到执行
  // 那一刻才知道，报的必然是 EXEC_FAILED。这不是两种"坏"，是同一个错被两条路
  // 发现 —— 所以判据按后端分开写，而不是把某个后端的读数当成通用契约。
  const uvcpp_db_status want_prepare =
      h.d->prepares_eagerly() ? uvcpp_db_status::PREPARE_FAILED
                              : uvcpp_db_status::EXEC_FAILED;

  const std::string bad_sql = "SELCT * FROM " + table;
  uvcpp_db_table t;
  h.eq_status(h.db->query(bad_sql, &t), want_prepare, "语法错的 SQL");

  uvcpp_db_table t2;
  h.eq_status(h.db->query("SELECT * FROM uvcpp_no_such_table_xyz", &t2),
              want_prepare, "不存在的表");

  // 参数个数对不上：三家必须在**本地**或**服务端**同一处拒绝，且报同一个码。
  // 不统一的话，调用方就没法写一句 `if (st == BIND_FAILED) 修参数`。
  uvcpp_db_table t3;
  h.eq_status(h.db->query("SELECT * FROM " + table + " WHERE id = " + h.d->ph(1),
                          {}, &t3),
              uvcpp_db_status::BIND_FAILED, "少给参数 -> BIND_FAILED");
  h.eq_status(h.db->query("SELECT * FROM " + table + " WHERE id = " + h.d->ph(1),
                          {int64_t(1), int64_t(2)}, &t3),
              uvcpp_db_status::BIND_FAILED, "多给参数 -> BIND_FAILED");

  // 空 SQL：属于用法错误，不该走到驱动里去。
  h.check(h.db->query("", &t3) != uvcpp_db_status::OK, "空 SQL 非法");
  h.check(h.db->execute("") != uvcpp_db_status::OK, "空 SQL（execute）非法");
  // 空的结果集指针同理。
  h.check(h.db->query("SELECT 1", static_cast<uvcpp_db_table*>(nullptr)) !=
              uvcpp_db_status::OK,
          "空结果集指针非法");

  // 关掉连接之后，需要连接的操作必须报 NOT_CONNECTED，而不是崩。
  h.db->close();
  h.check(!h.db->is_open(), "close 之后 is_open() 是 false");
  h.eq_status(h.db->query("SELECT 1", &t3), uvcpp_db_status::NOT_CONNECTED,
              "关掉之后 query -> NOT_CONNECTED");
  h.eq_status(h.db->execute("SELECT 1"), uvcpp_db_status::NOT_CONNECTED,
              "关掉之后 execute -> NOT_CONNECTED");
  h.check(h.db->last_insert_id().is_null(),
          "关掉之后 last_insert_id() 是 NULL（不是崩）");
}

/// 11. 转义：把一段**装着引号与反斜杠**的文本原样存进去、原样读回来。
///
/// 判据是"往返相等"，不是"转义后的串长什么样" —— 后者的期望值各后端不同
/// （MySQL 用反斜杠、SQLite/PG 用双写单引号），而调用方真正需要的是
/// 「我拼出来的 SQL 不会因为我这段文本而变形」。
inline void test_escaping(harness& h, const std::string& table) {
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP escape 表");
  h.ok(h.db->execute(h.d->create_serial_table(table)), "建 escape 表");

  const std::string nasty = "O'Brien \"quote\" \\back\\ ; DROP TABLE x --";
  const std::string sql = "INSERT INTO " + table + " (name) VALUES ('" +
                          h.db->escape(nasty) + "')";
  h.ok(h.db->execute(sql), "手工拼串 + escape()");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT name FROM " + table + " WHERE name = " + h.d->ph(1),
                   {nasty}, &t),
       "查回那段文本");
  if (t.row_count() == 1) {
    h.eq_text(t.rows()[0]["name"].to_text(), nasty, "转义文本逐字节往返");
  } else {
    h.fail("转义文本逐字节往返", "没查到（说明拼出来的 SQL 已经变形）");
  }

  // 标识符转义：带引号/反引号/大写的表名。
  const std::string odd = "uvcpp_odd\"name";
  const std::string quoted = h.db->escape_identifier(odd);
  h.check(!quoted.empty(), "escape_identifier() 不是空串");
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + quoted), "用转义后的怪表名 DROP");
  h.ok(h.db->execute("CREATE TABLE " + quoted + " (id " + h.d->serial_pk_type() +
                         ", v TEXT)"),
       "用转义后的怪表名建表");
  std::vector<std::string> names;
  h.ok(h.db->table_names(&names), "怪表名后 table_names()");
  bool found = false;
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == odd) found = true;
  }
  h.check(found, "怪表名原样出现在 table_names() 里");
  h.ok(h.db->execute("DROP TABLE " + quoted), "清理怪表名");

  h.ok(h.db->execute("DROP TABLE " + table), "清理 escape 表");
}

/// 12. 结果集的行/列访问器：越界与不存在的列名都得给出静态 NULL，不是崩。
inline void test_row_access(harness& h, const std::string& table) {
  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP access 表");
  h.ok(h.db->execute(h.d->create_serial_table(table)), "建 access 表");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {"a"}),
       "插 a");
  h.ok(h.db->execute("INSERT INTO " + table + " (name) VALUES (" + h.d->ph(1) + ")",
                     {"b"}),
       "插 b");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT id, name FROM " + table + " ORDER BY id", &t),
       "取两行");
  if (t.row_count() != 2) {
    h.fail("取两行", "行数不是 2，后面的访问器断言没法判");
    return;
  }

  h.eq_int(static_cast<int64_t>(t.column_index("name")), 1, "column_index(name) == 1");
  h.eq_int(static_cast<int64_t>(t.column_index("nope")), -1,
           "不存在的列名 -> column_index 返回 -1");

  h.eq_text(t.rows()[0]["name"].to_text(), "a", "第一行按列名取");
  h.eq_text(t.rows()[1]["name"].to_text(), "b", "第二行按列名取");
  h.eq_text(t.at(0, 1).to_text(), "a", "at(0,1) 与 row[0][name] 是同一个格子");
  h.eq_text(t.value("name").to_text(), "a", "value(name) 给第一行");

  h.check(t.rows()[0].has("name"), "has(name)");
  h.check(!t.rows()[0].has("nope"), "!has(nope)");

  // 越界 / 不存在：返回静态 NULL，**可以安全地绑到 const& 上**。
  const uvcpp_db_value& oob = t.at(99, 0);
  h.check(oob.is_null(), "行号越界 -> NULL 值");
  const uvcpp_db_value& oob2 = t.at(0, 99);
  h.check(oob2.is_null(), "列号越界 -> NULL 值");
  const uvcpp_db_value& oob3 = t.rows()[0]["nope"];
  h.check(oob3.is_null(), "不存在的列名 -> NULL 值");
  h.eq_int(static_cast<int64_t>(t.row_count()), 2, "越界访问之后行数没变");

  // 零行的 SELECT：列名还是要给出来（否则 `t.columns()` 为空，调用方连
  // "这条查询本来会返回哪几列"都不知道）。
  uvcpp_db_table empty;
  h.ok(h.db->query("SELECT id, name FROM " + table + " WHERE id < 0", &empty),
       "零行的 SELECT");
  h.eq_int(static_cast<int64_t>(empty.row_count()), 0, "零行");
  h.eq_int(static_cast<int64_t>(empty.column_count()), 2, "零行也有两列列名");
  h.eq_text(empty.columns()[1], "name", "零行的列名也是对的");
  h.check(empty.empty(), "empty() 为真");

  h.ok(h.db->execute("DROP TABLE " + table), "清理 access 表");
}

/// 13. JSON / CSV 导出：逐字节判，因为它们是给外部（HTTP 响应、文件）吃的，
/// 差一个空格都算改格式。
inline void test_export(harness& h, const std::string& table) {
  // 用 `types` 表里那一行（`s_val='hello'`、`n_val` 是 NULL）当素材。
  // **不**用 `SELECT ? AS a, ? AS b`：PostgreSQL 在单选列表里遇到无上下文
  // 的 `$1` 会直接报 "could not determine data type of parameter $1" —— 那是
  // PG 的规矩，不是本库的，但写进共用套件就会变成一条"PG 特有失败"。
  uvcpp_db_table t;
  h.ok(h.db->query("SELECT s_val, n_val FROM " + table, &t),
       "造一个 (hello, NULL) 的结果集");
  t.set_table_name("t");

  const std::string want_json =
      "{\n"
      "  \"table\": \"t\",\n"
      "  \"columns\": [\n"
      "    \"s_val\",\n"
      "    \"n_val\"\n"
      "  ],\n"
      "  \"rows\": [\n"
      "    {\n"
      "      \"s_val\": \"hello\",\n"
      "      \"n_val\": null\n"
      "    }\n"
      "  ]\n"
      "}";
  h.eq_text(t.to_json(), want_json, "to_json() 逐字节");
  h.eq_text(t.to_csv(), "s_val,n_val\nhello,NULL\n",
            "to_csv() 逐字节（NULL 写成 NULL）");

  // 零行也要是合法 JSON：`"rows": []` 而不是 `"rows": [`。
  uvcpp_db_table empty;
  h.ok(h.db->query("SELECT s_val FROM " + table + " WHERE 1 = 0", &empty),
       "造一个零行结果集");
  empty.set_table_name("e");
  const std::string ej = empty.to_json();
  h.check(ej.find("\"rows\": []") != std::string::npos,
          "零行 to_json 是 \"rows\": []");
  h.check(ej.size() > 3 && ej[ej.size() - 1] == '}', "零行 to_json 以 } 收尾");
}

/// 14. `uvcpp_db_open()` 工厂 + `timeout_ms` 往返 + 日志回调。
inline void test_factory_and_options(harness& h, const std::string& url) {
  std::string err;
  uvcpp_db_status st = uvcpp_db_status::OK;
  std::unique_ptr<uvcpp_db_client> c = uvcpp::uvcpp_db_open(url, &st, &err);
  h.check(c.get() != nullptr, "uvcpp_db_open 成功（err: " + err + "）");
  if (!c) return;
  h.check(c->is_open(), "工厂造出来的 client 是打开的");
  h.eq_text(c->url(), url, "url() 原样回显");
  h.ok(c->ping(), "ping() 成功");
  h.ok(c->reconnect(), "reconnect() 成功");

  c->set_timeout_ms(1234);
  h.eq_int(c->timeout_ms(), 1234, "timeout_ms 往返");
  // 时间上限要真的下发到驱动层（`SET SESSION max_execution_time` /
  // `statement_timeout` / `sqlite3_busy_timeout`），但那个效果在一条快查询上
  // 看不出来 —— 这里只判"设完之后还能正常查询"，不假装测了超时。
  uvcpp_db_table t;
  h.ok(c->query("SELECT 1 AS one", &t), "改超时之后照样能查");

  int log_lines = 0;
  c->set_log([&log_lines](const std::string&) { ++log_lines; });
  uvcpp_db_table t2;
  c->query("SELECT 1 AS one", &t2);
  h.check(log_lines > 0, "set_log 之后每次查询都留一行日志");
}

/// 连接池。**三家共用同一组断言** —— 池子是纯本库的东西（借还、复用、超时），
/// 底下是什么数据库不该改变它的行为。任何"某个后端不一样"的断言出现在这里，
/// 都说明池子漏了一层抽象。
///
/// 超时一律给小的（几十毫秒）：这一组要证的是"到点会醒"，不是"能等多久"。
inline void test_pool(harness& h, const std::string& url) {
  std::cout << "-- 连接池 --" << std::endl;

  uvcpp::uvcpp_db_pool pool;
  h.eq_status(pool.init(url, 1, 2), uvcpp_db_status::OK, "pool.init(min=1, max=2)");
  h.check(pool.size() == 1, "init 之后立刻就有 1 条（不是懒开：open 的钱摊在 init 上）");
  h.check(pool.idle() == 1 && pool.in_use() == 0, "那条在空闲表里，没有在外借");
  h.check(pool.max_size() == 2 && pool.min_size() == 1, "上下限记的是传进去的数");
  h.check(pool.created_total() == 1, "created_total == 1（只开了 min 条）");

  // ---- 代借代还：一次调用借一条、回来之前还掉 ----
  uvcpp_db_table t;
  h.eq_status(pool.query("SELECT 1 AS one", &t), uvcpp_db_status::OK, "pool.query");
  h.eq_int(static_cast<int64_t>(t.row_count()), 1, "结果集拿回来了");
  h.check(pool.in_use() == 0, "代借代还之后没有留在外面的连接");
  h.check(pool.reused_total() >= 1, "这一条是复用来的（reused_total 涨了）");
  h.check(pool.created_total() == 1, "没有为这一次查询再开连接");

  // ---- 借还：借到还之间这条连接**归调用方独占**，事务只能这么写 ----
  uvcpp_db_client* c1 = pool.acquire(2000);
  h.check(c1 != nullptr, "acquire 借到一条");
  uvcpp_db_client* c2 = pool.acquire(2000);
  h.check(c2 != nullptr && c2 != c1, "第二条 acquire 开了一条新的（不是把同一条借两次）");
  h.check(pool.size() == 2 && pool.in_use() == 2, "两条都在外借");
  h.check(pool.created_total() == 2, "created_total 涨到 2");

  // 到上限了：第三条只能等 —— 给 60 ms，必须**醒过来**并交回 nullptr。
  uvcpp_db_client* c3 = pool.acquire(60);
  h.check(c3 == nullptr, "max 处再借：超时后拿到 nullptr（不是挂住）");
  h.check(!pool.last_error().empty(), "借不出时 last_error() 说得出来为什么");
  h.check(pool.size() == 2, "借不出不会把池子撑过 max");

  // 事务钉在**同一条**借出的连接上。
  h.eq_status(c1->begin(), uvcpp_db_status::OK, "借出的连接上 begin");
  h.eq_status(c1->execute("CREATE TABLE IF NOT EXISTS uvcpp_db_pool_probe (v INTEGER)"),
              uvcpp_db_status::OK, "借出的连接上建表");
  h.eq_status(c1->rollback(), uvcpp_db_status::OK, "借出的连接上 rollback");

  pool.release(c1);
  pool.release(c2);
  h.check(pool.in_use() == 0 && pool.idle() == 2, "还回去之后两条都回到空闲表");
  h.eq_status(pool.ping(), uvcpp_db_status::OK, "还回去的连接还能用");

  // ---- 重复 / 陌生指针都是 no-op，不是崩溃 ----
  pool.release(c1);
  h.check(pool.in_use() == 0, "重复 release 是 no-op");
  pool.release(reinterpret_cast<uvcpp_db_client*>(&pool));
  h.check(pool.size() == 2, "release 一个不属于本池的指针不会动池子");

  // ---- 回收：min 是保底 ----
  h.eq_int(static_cast<int64_t>(pool.close_idle()), 1, "close_idle 把空闲的收到 min");
  h.check(pool.size() == 1 && pool.idle() == 1, "收到 min 就停手");
  h.check(pool.created_total() == 2, "回收之后再借会复用那条，不会重开");

  // ---- 关了之后借不出 ----
  pool.close();
  h.check(pool.acquire(10) == nullptr, "close 之后 acquire 拿不到");
  h.eq_status(pool.query("SELECT 1", &t), uvcpp_db_status::MISUSE,
              "close 之后再 query 报 MISUSE（是「没 init」，不是「连不上」）");

  // ---- 上限/保底的夹取 ----
  uvcpp::uvcpp_db_pool p2;
  h.eq_status(p2.init(url, 5, 2), uvcpp_db_status::OK, "min > max 时夹到 max");
  h.check(p2.size() == 2 && p2.max_size() == 2, "夹取之后确实只开了 2 条");
  h.eq_status(p2.init(url, 1, 0), uvcpp_db_status::MISUSE, "max == 0 是 MISUSE");
}

/// 占位符是**方言**的 —— 本模块把 SQL **原样**交给驱动，**不换算**。
/// （编号只到 14，连接池这一组起就不再编号了，这里跟它一致。）
///
/// 这一条是整个套件里**唯一一条反向判据**：别处都是"对的写法要能跑"，这里是
/// "**错的**写法必须失败"。为什么值得单开一条：其它组一律走 `dialect::ph()`，
/// 它**永远**写不出错的那种写法，所以"驱动会自己把 `?` 换算成 `$1..$n`"这句话
/// 可以在文档里活很久，而没有一个断言反对它 —— 代价由调用方付：一段在 SQLite
/// 上跑绿的 `?`，搬到 PostgreSQL 上是 `PREPARE_FAILED`。
///
/// 三家实测（本机，真服务端；"另一种写法"都**带够参数**，免得报错其实来自
/// "参数个数对不上"而不是"写法不对"）：
///
/// ```
/// PG     `?`  -> prepare_failed（syntax error at end of input）
/// PG     `$1` -> ok
/// MySQL  `?`  -> ok
/// MySQL  `$1` -> prepare_failed（Unknown column '$1' in 'where clause'）
/// SQLite `?`  -> ok
/// SQLite `$1` -> ok          <- 当**命名**参数收下，这就是那个坑
/// ```
inline void test_placeholder_dialect(harness& h) {
  std::cout << "-- 占位符是方言的 --" << std::endl;

  const std::string table = "uvcpp_db_ph";
  h.db->execute("DROP TABLE IF EXISTS " + table);
  h.ok(h.db->execute("CREATE TABLE " + table + " (id INTEGER, name TEXT)"),
       "建占位符用例的表");

  const std::string own = h.d->ph(1);

  // 用**方言自己的**写法插入（PG 上这一步就是 `$1` / `$2`）。两个号都用到，
  // 所以下面断言①取回了正确的行，也就同时证明了"编号按实参次序、从 1 起"。
  h.ok(h.db->execute("INSERT INTO " + table + " (id, name) VALUES (" +
                         h.d->ph(1) + ", " + h.d->ph(2) + ")",
                     {int64_t(11), std::string("ph")}),
       "用方言自己的写法（" + h.d->ph(1) + " / " + h.d->ph(2) + "）插入一行");

  // ① 方言自己的写法：不光要能跑，还要跑**对**。
  uvcpp_db_table t;
  h.eq_status(h.db->query("SELECT name FROM " + table + " WHERE id = " + own,
                          {int64_t(11)}, &t),
              uvcpp_db_status::OK, "ph() 写法的查询成功");
  h.check(t.row_count() == 1 && t.rows()[0][0].to_text() == "ph",
          "ph() 写法真的取到了那一行（也顺带钉住 $n 的编号从 1 起、按实参次序）");

  // ② 另一种写法：只能按后端的脾气来。**这一半才是这条用例的目的。**
  const std::string other = (own == "$1") ? "?" : "$1";
  const bool expect_ok = (other == "$1") && h.d->accepts_dollar_placeholder();

  uvcpp_db_table t2;
  const uvcpp_db_status st =
      h.db->query("SELECT name FROM " + table + " WHERE id = " + other,
                  {int64_t(11)}, &t2);
  if (expect_ok) {
    h.eq_status(st, uvcpp_db_status::OK,
                "SQLite 把 `$1` 当**命名**参数收下，所以它照样能跑");
    h.check(t2.row_count() == 1 && t2.rows()[0][0].to_text() == "ph",
            "SQLite 用 `$1` 取回的是同一行 —— 正因如此，"
            "**只测 SQLite 看不出写法错**");
  } else {
    h.eq_status(st, uvcpp_db_status::PREPARE_FAILED,
                "另一种写法（" + other + "）必须在**准备阶段**就失败，"
                "报 PREPARE_FAILED");
    h.check(t2.row_count() == 0, "失败时结果集是空的（不是半个结果）");
  }
}

/// 16. **存储过程与 OUT 参数**（`uvcpp_db_client::call()`）。
///
/// 这一组只钉共用套件够得着的共同形态：一个 `IN` + 一个 `OUT` 的过程、返回值
/// 对得上、`out_values` 的顺序与个数对得上、NULL 不会变成 0/空串，以及
/// "后端没有这个能力时必须是 `UNSUPPORTED` 而不是静默当 query 跑掉"。
///
/// 各家建过程与调用形态不同（PG 的 `CALL` 回一行、MySQL 的 OUT 是最后一张结果
/// 集、Oracle 走 PL/SQL 块），这些差异**只**出现在 `dialect::call_*()` 里 ——
/// 与别的组同一条规矩：断言里不写 `if (backend == ...)`。
///
/// MySQL 的 OUT 结果集是本组最容易被"看起来成功"骗过的地方：`call()` 返回 OK
/// 但 `out_values` 是空的、或者值是 0，都不会报错。所以这里逐条判**值**。
inline void test_call(harness& h) {
  std::cout << "-- 存储过程 / OUT 参数 --" << std::endl;

  if (!h.d->supports_call()) {
    // SQLite：必须**明确**报 UNSUPPORTED，而不是把 CALL 当普通 SQL 发过去。
    uvcpp::uvcpp_db_call_result r;
    const uvcpp_db_status st = h.db->call("uvcpp_no_such_proc", {}, 1, &r);
    h.eq_status(st, uvcpp_db_status::UNSUPPORTED,
                "没有存储过程的后端 -> UNSUPPORTED");
    h.check(!h.db->last_error().empty(),
            "UNSUPPORTED 必须留下原因（实得空串）");
    h.check(h.db->last_error().find(h.d->name()) != std::string::npos,
            std::string("原因里要有后端名（") + h.d->name() + "），实得：" +
                h.db->last_error());
    h.check(r.out_values.empty(), "失败时 out_values 是空的");
    return;
  }

  // ---- 建过程 ------------------------------------------------------------
  const std::string p = "uvcpp_db_call_proc";
  h.d->drop_call_proc(*h.db, p);
  h.check(h.d->create_call_proc(*h.db, p),
          "建过程 " + p + "(IN x, OUT y)：失败原因 " + h.db->last_error());

  // ---- 正常路径 ----------------------------------------------------------
  uvcpp::uvcpp_db_call_result r;
  h.ok(h.db->call(p, {int64_t(21)}, 1, &r), "call(p, {21}, 1)");
  h.eq_int(static_cast<int64_t>(r.out_values.size()), 1,
           "out_values 有 1 个（与 out_count 一致）");
  if (r.out_values.size() == 1) {
    h.eq_int(r.out_values[0].to_int64(), 42, "OUT y = 21 * 2 == 42");
  }
  h.check(r.affected >= -1, "affected 是 >= -1 的数（-1 = 报不出）");

  // 换一个输入，确认 OUT 不是被上一次的结果污染的（连接级状态）。
  uvcpp::uvcpp_db_call_result r2;
  h.ok(h.db->call(p, {int64_t(100)}, 1, &r2), "call(p, {100}, 1)");
  if (r2.out_values.size() == 1) {
    h.eq_int(r2.out_values[0].to_int64(), 200, "第二次 OUT y = 200");
  } else {
    h.fail("第二次 OUT y = 200", "out_values 不是 1 个");
  }

  // ---- OUT 是 NULL 时不能变成 0 -----------------------------------------
  // 这是"只走最小公倍数"里 NULL 那一条的见证：用 0 顶 NULL 的实现会在这里红。
  const std::string pn = "uvcpp_db_call_null";
  h.d->drop_call_proc(*h.db, pn);
  h.check(h.d->create_null_call_proc(*h.db, pn),
          "建返回 NULL 的过程 " + pn + "：失败原因 " + h.db->last_error());
  uvcpp::uvcpp_db_call_result rn;
  h.ok(h.db->call(pn, {int64_t(7)}, 1, &rn), "call(NULL 版本)");
  if (rn.out_values.size() == 1) {
    h.check(rn.out_values[0].is_null(), "OUT 是 NULL（不是 0、不是空串）");
  } else {
    h.fail("OUT 是 NULL", "out_values 不是 1 个");
  }

  // ---- 最小公倍数之外的类型：必须 UNSUPPORTED，且回显实际类型名 ---------
  // DATE 是"三家都有、但最小公倍数里没有"的代表：把它当普通文本交出去会
  // 让调用方以为类型是 TEXT，而它拿到的东西在别的后端上不是同一个意思。
  const std::string pd = "uvcpp_db_call_date";
  h.d->drop_call_proc(*h.db, pd);
  const bool made_date = h.d->create_date_call_proc(*h.db, pd);
  h.check(made_date, "建日期 OUT 的过程 " + pd + "：失败原因 " + h.db->last_error());
  if (made_date) {
    uvcpp::uvcpp_db_call_result rd;
    const uvcpp_db_status dst = h.db->call(pd, {int64_t(1)}, 1, &rd);
    if (h.d->call_reports_declared_types()) {
      h.eq_status(dst, uvcpp_db_status::UNSUPPORTED,
                  "日期 OUT -> UNSUPPORTED（不在最小公倍数里）");
      h.check(!h.db->last_error().empty(),
              "UNSUPPORTED 必须说明是哪种类型（实得空串）");
      h.check(rd.out_values.empty(), "UNSUPPORTED 时 out_values 是空的");
    } else {
      // 只会走文本通道的后端：日期与普通文本无法区分，按值判成 TEXT。
      // 这是文档 §3.5 写明的差异，不是"支持了日期类型"。
      h.ok(dst, "日期 OUT 在只走文本通道的后端上按 TEXT 交出去");
      h.check(rd.out_values.size() == 1 &&
                  rd.out_values[0].type() == uvcpp::uvcpp_db_type::TEXT,
              "日期 OUT 是 TEXT（按值判，不按声明）");
    }
    h.d->drop_call_proc(*h.db, pd);
  }

  // ---- 用法错误 ----------------------------------------------------------
  uvcpp::uvcpp_db_call_result bad;
  h.eq_status(h.db->call("", {}, 1, &bad), uvcpp_db_status::MISUSE,
              "空过程名 -> MISUSE");
  h.eq_status(h.db->call(p, {int64_t(1)}, 1, static_cast<uvcpp::uvcpp_db_call_result*>(nullptr)),
              uvcpp_db_status::MISUSE, "空结果指针 -> MISUSE");

  // **通不过的例子**：过程不存在。返回码不能是 OK —— 静默"跑了个普通查询"
  // 会让调用方拿着一个空结果当成功。
  uvcpp::uvcpp_db_call_result ghost;
  const uvcpp_db_status gst =
      h.db->call("uvcpp_db_no_such_proc_xyz", {int64_t(1)}, 1, &ghost);
  h.check(!uvcpp::uvcpp_db_ok(gst),
          std::string("不存在的过程必须失败（实得 ") +
              uvcpp::uvcpp_db_status_name(gst) + "）");
  h.check(ghost.out_values.empty(), "不存在的过程不会编出一个 OUT 值");

  h.d->drop_call_proc(*h.db, p);
  h.d->drop_call_proc(*h.db, pn);
}

// ---------------------------------------------------------------------------
// 大字段流式：SHA-256（自带实现，不依赖 OpenSSL）与 RSS 峰值
// ---------------------------------------------------------------------------
//
// 为什么不引 OpenSSL：`db_sqlite_func` 在 **OpenSSL=OFF** 的树里也要编、也要
// 跑（CI 的 db 格就是这么配的）。为一条用例的摘要把整个 SSL 模块拖进来，等于
// 让"数据库套件"多一个构建依赖 —— 而 SHA-256 只有六十行。

/// 32 位循环左移。
inline uint32_t rotl32(uint32_t x, int n) {
  return (x << n) | (x >> (32 - n));
}

/// 一个够用的 SHA-256：喂任意分块，最后 `finish()` 出 64 位十六进制串。
struct sha256 {
  uint32_t h[8];
  unsigned char buf[64];
  uint64_t total = 0;
  size_t used = 0;

  sha256() {
    static const uint32_t kInit[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u,
                                      0xa54ff53au, 0x510e527fu, 0x9b05688cu,
                                      0x1f83d9abu, 0x5be0cd19u};
    for (int i = 0; i < 8; ++i) h[i] = kInit[i];
  }

  void block(const unsigned char* p) {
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
      const uint32_t s0 = rotl32(w[i - 15], 7) ^ rotl32(w[i - 15], 18) ^
                          (w[i - 15] >> 3);
      const uint32_t s1 = rotl32(w[i - 2], 17) ^ rotl32(w[i - 2], 19) ^
                          (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t s1 = rotl32(e, 6) ^ rotl32(e, 11) ^ rotl32(e, 25);
      const uint32_t ch = (e & f) ^ ((~e) & g);
      const uint32_t t1 = hh + s1 + ch + k[i] + w[i];
      const uint32_t s0 = rotl32(a, 2) ^ rotl32(a, 13) ^ rotl32(a, 22);
      const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      const uint32_t t2 = s0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }

  void feed(const void* data, size_t len) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    total += len;
    while (len > 0) {
      const size_t take = (64 - used) < len ? (64 - used) : len;
      std::memcpy(buf + used, p, take);
      used += take;
      p += take;
      len -= take;
      if (used == 64) {
        block(buf);
        used = 0;
      }
    }
  }

  std::string finish() {
    const uint64_t bits = total * 8;
    unsigned char pad = 0x80;
    feed(&pad, 1);
    unsigned char zero = 0;
    while (used != 56) feed(&zero, 1);
    unsigned char lenbuf[8];
    for (int i = 0; i < 8; ++i) {
      lenbuf[i] = static_cast<unsigned char>(bits >> (56 - i * 8));
    }
    feed(lenbuf, 8);
    // `feed` 已经把 total 加过了；摘要只看 h，不再用它。
    char hex[65];
    for (int i = 0; i < 8; ++i) {
      std::snprintf(hex + i * 8, 9, "%08x", h[i]);
    }
    return std::string(hex, 64);
  }
};

/// 读 `/proc/self/status` 里的一个 `VmXxx:`（单位 KiB）。非 Linux 返回 -1。
inline long status_kb(const char* key) {
#if defined(__linux__)
  std::FILE* f = std::fopen("/proc/self/status", "r");
  if (!f) return -1;
  char line[256];
  long value = -1;
  while (std::fgets(line, sizeof(line), f)) {
    const size_t n = std::strlen(key);
    if (std::strncmp(line, key, n) == 0) {
      std::sscanf(line + n, " %ld", &value);
      break;
    }
  }
  std::fclose(f);
  return value;
#else
  (void)key;
  return -1;
#endif
}

/// 16. **大字段流式读写**（`query_stream()` / `write_stream()`）。
///
/// 判据是 32 MiB 的往返 SHA-256 一致 —— 不是"长度对上了"。长度对不上的实现
/// 会立刻红；长度对上而字节错（比如块边界把一个十六进制对切开、或把 bytea 的
/// `\x…` 文本当字节交付）**只有摘要抓得住**，而它是这条接口最容易错的方式。
///
/// RSS：打两行 `VmHWM` 读数（写之前/写之后、读之前/读之后）。写侧在 SQLite
/// 上会涨（总长度要先收齐才能 `zeroblob(N)`，见驱动注释）；**读侧的增量是
/// 这条接口的意义所在**，所以它有一条宽松但真实的上界断言：读 32 MiB 的增量
/// 必须远小于 32 MiB（这里取 8 MiB，给套件里别的分配留余量）。
inline void test_lob_stream(harness& h, const std::string& table) {
  std::cout << "-- 大字段流式 --" << std::endl;

  if (!h.d->supports_lob_stream()) {
    // 不只是跳过：**显式拒绝**也是这一单的验收项。默认实现返回 UNSUPPORTED
    // 也行，但错误串必须说清"是这一版没做"，而不是一句笼统的"不支持"。
    uvcpp::uvcpp_db_stream_options opt;
    const uvcpp_db_status st = h.db->query_stream(
        "SELECT 1", uvcpp::uvcpp_db_params(), opt,
        [](const char*, std::size_t, bool) {});
    h.eq_status(st, uvcpp_db_status::UNSUPPORTED,
                std::string(h.d->name()) + " 的 query_stream -> UNSUPPORTED");
    h.check(h.db->last_error().find("SQLite") != std::string::npos &&
                h.db->last_error().find("PostgreSQL") != std::string::npos,
            "拒绝文案写明只提供 SQLite / PostgreSQL（实得：" +
                h.db->last_error() + "）");
    const uvcpp_db_status wst = h.db->write_stream(
        "SELECT 1", uvcpp::uvcpp_db_params(), opt,
        [](char*, std::size_t) -> std::size_t { return 0; });
    h.eq_status(wst, uvcpp_db_status::UNSUPPORTED,
                std::string(h.d->name()) + " 的 write_stream -> UNSUPPORTED");
    return;
  }

  const std::size_t kTotal = 32u * 1024u * 1024u;
  const std::size_t kChunk = 256u * 1024u;

  // 造一份确定性的、带所有字节值的负载。用 LCG 而不是 random_device：同一次
  // 运行里两次生成必须逐字节相同（读回来的那份也要一样）。
  std::string payload;
  payload.resize(kTotal);
  uint32_t state = 0x12345678u;
  for (std::size_t i = 0; i < kTotal; ++i) {
    state = state * 1664525u + 1013904223u;
    payload[i] = static_cast<char>((state >> 24) & 0xff);
  }
  sha256 src_hasher;
  src_hasher.feed(payload.data(), payload.size());
  const std::string want = src_hasher.finish();

  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP lob 表");
  h.ok(h.db->execute(h.d->create_lob_table(table)), "建 lob 表");

  const long hwm_before_write = status_kb("VmHWM:");
  const long rss_before_write = status_kb("VmRSS:");

  // ---- 写：source 按 kChunk 切 -------------------------------------------------
  std::size_t sent = 0;
  uvcpp::uvcpp_db_stream_options opts;
  opts.chunk_size = kChunk;
  if (h.d->stream_needs_table_column()) {
    opts.table = table;
    opts.column = "payload";
  }
  const std::string ins = h.d->lob_insert_sql(table);
  const uvcpp_db_status wst = h.db->write_stream(
      ins, {std::string("lob")}, opts,
      [&](char* buf, std::size_t cap) -> std::size_t {
        const std::size_t n =
            (kTotal - sent) < cap ? (kTotal - sent) : cap;
        if (n != 0) std::memcpy(buf, payload.data() + sent, n);
        sent += n;
        return n;
      });
  h.ok(wst, "write_stream 32 MiB");
  h.eq_int(static_cast<int64_t>(sent), static_cast<int64_t>(kTotal),
           "source 被喂满了 32 MiB");

  const long hwm_after_write = status_kb("VmHWM:");
  const long rss_after_write = status_kb("VmRSS:");

  // ---- 读：sink 按块收 ---------------------------------------------------------
  const long hwm_before_read = status_kb("VmHWM:");
  const long rss_before_read = status_kb("VmRSS:");

  sha256 dst_hasher;
  std::size_t received = 0;
  std::size_t chunks = 0;
  bool saw_last = false;
  bool after_last = false;
  uvcpp::uvcpp_db_stream_options ropts;
  ropts.chunk_size = kChunk;
  if (h.d->stream_needs_table_column()) {
    ropts.table = table;
    ropts.column = "payload";
  }
  const std::string sel = h.d->lob_select_sql(table);
  const uvcpp_db_status rst = h.db->query_stream(
      sel, {std::string("lob")}, ropts,
      [&](const char* data, std::size_t len, bool last) {
        if (saw_last) after_last = true;
        if (len != 0) {
          dst_hasher.feed(data, len);
          received += len;
        }
        ++chunks;
        saw_last = saw_last || last;
      });
  h.ok(rst, "query_stream 32 MiB");
  h.check(saw_last, "最后一次回调带 last=true");
  h.check(!after_last, "last 之后没有额外回调");
  h.eq_int(static_cast<int64_t>(received), static_cast<int64_t>(kTotal),
           "收到的字节数 == 32 MiB");
  h.check(chunks >= (kTotal + kChunk - 1) / kChunk,
          "块数覆盖 32 MiB（实得 " + std::to_string(chunks) + " 块）");
  h.check(chunks == (kTotal + kChunk - 1) / kChunk,
          "块数**恰好**是 ceil(32 MiB / 256 KiB) = 128（实得 " +
              std::to_string(chunks) +
              "）—— 块被切得远比请求的小，内存承诺就不成立");
  h.eq_text(dst_hasher.finish(), want, "32 MiB 往返 SHA-256 一致");

  const long hwm_after_read = status_kb("VmHWM:");
  const long rss_after_read = status_kb("VmRSS:");

  // 读数只打印（机器不同、测试并行度不同，绝对值不该被钉死）；**读侧增量**
  // 才是这条接口的承诺，它有上界。
  std::cout << "  [INFO] RSS（KB）：写前 VmHWM=" << hwm_before_write
            << " VmRSS=" << rss_before_write << "；写后 VmHWM="
            << hwm_after_write << " VmRSS=" << rss_after_write
            << "；读前 VmHWM=" << hwm_before_read << " VmRSS="
            << rss_before_read << "；读后 VmHWM=" << hwm_after_read
            << " VmRSS=" << rss_after_read << std::endl;
  if (hwm_before_read >= 0 && hwm_after_read >= 0) {
    const long delta = hwm_after_read - hwm_before_read;
    std::cout << "  [INFO] 读 32 MiB 的 VmHWM 增量：" << delta << " KB"
              << std::endl;
    if (h.d->stream_read_memory_flat()) {
      h.check(delta < 8 * 1024,
              "读侧的峰值增量远小于 32 MiB（实得 " + std::to_string(delta) +
                  " KB）");
    } else {
      h.skip("读侧内存是平的",
             "这个后端的读侧不是平内存（PG 的 PQexec 在返回前已收完整条结果）");
    }
  } else {
    h.skip("读侧 RSS 上界", "这个平台读不到 /proc/self/status");
  }

  // 读完之后再走一次普通 query：流式写必须**只**落在它自己的目标行上。
  // 判据是"表里一行、长度 32 MiB"——若驱动的 rowid 取错（比如拿到上一条
  // 语句留下的值），要么这一行还是空的、要么写到别处去了，两种都会在这里红。
  {
    uvcpp_db_table lens;
    h.ok(h.db->query("SELECT LENGTH(payload) AS s FROM " + table, &lens),
         "流式之后查长度");
    h.eq_int(static_cast<int64_t>(lens.row_count()), 1, "表里一行");
    h.eq_int(lens.at(0, 0).to_int64(), static_cast<int64_t>(kTotal),
             "那一行的 LENGTH 就是 32 MiB（普通 query 读长度，不读内容）");
  }

  // ---- 定位不到行 ---------------------------------------------------------------
  // 两个后端在这一条上同形：SQL 必须恰好一行，0 行是**用法错误**（MISUSE），
  // 不是"空流"。一条写错的 WHERE 静默变成一次空回调，比报错难查得多。
  {
    std::size_t miss_calls = 0;
    uvcpp::uvcpp_db_stream_options nopts;
    nopts.chunk_size = kChunk;
    if (h.d->stream_needs_table_column()) {
      nopts.table = table;
      nopts.column = "payload";
    }
    const uvcpp_db_status nst = h.db->query_stream(
        h.d->lob_select_sql(table), {std::string("no-such-row")}, nopts,
        [&](const char*, std::size_t, bool) { ++miss_calls; });
    h.eq_status(nst, uvcpp_db_status::MISUSE,
                "定位 SQL 返回 0 行 -> MISUSE（空流不是成功）");
    h.eq_int(static_cast<int64_t>(miss_calls), 0, "定位不到行时一次回调都没有");
  }

  // ---- UPDATE 形态（只有 SQLite 有这一段）--------------------------------------
  // 这一段的 SQL 是 `SET payload = zeroblob(:uvcpp_lob_size) WHERE name = ?`：
  // 具名参数在位置参数**之前**被绑定，但 SQL 文本里 `?` 在它**之后**。驱动若按
  // 位置追加长度就会绑错，于是匹配不到行（0 行受影响）或把 payload 写成零块。
  // 判据用摘要，不用长度 —— 零块的长度也是对的。
  if (!h.d->lob_update_sql(table).empty()) {
    h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "DROP（UPDATE 形态）");
    h.ok(h.db->execute(h.d->create_lob_table(table)), "建表（UPDATE 形态）");
    // 用普通 execute 插一条 8 字节的占位（不经过流式写，免得受它的语义影响）。
    h.ok(h.db->execute("INSERT INTO " + table + " (name, payload) VALUES (" +
                           h.d->ph(1) + ", " + h.d->ph(2) + ")",
                       {std::string("upd"), uvcpp_db_value::blob("01234567", 8)}),
         "先插一条 8 字节的占位");

    // 找出这一行的 rowid（SQLite 的 UPDATE 要先知道它）。
    int64_t rowid = -1;
    if (h.d->lob_update_needs_rowid()) {
      uvcpp_db_table t;
      h.ok(h.db->query(h.d->lob_select_sql(table), {std::string("upd")}, &t),
           "查目标行 rowid");
      if (t.row_count() == 1) rowid = t.at(0, 0).to_int64();
      h.check(rowid > 0, "拿得到目标行的 rowid");
    }

    uvcpp::uvcpp_db_stream_options uopts;
    uopts.chunk_size = kChunk;
    if (h.d->stream_needs_table_column()) {
      uopts.table = table;
      uopts.column = "payload";
    }
    uopts.rowid = rowid;

    const std::string small_payload = payload.substr(0, 4096);
    std::size_t up_sent = 0;
    sha256 up_src;
    up_src.feed(small_payload.data(), small_payload.size());
    const std::string up_want = up_src.finish();
    h.ok(h.db->write_stream(
             h.d->lob_update_sql(table), {std::string("upd")}, uopts,
             [&](char* buf, std::size_t cap) -> std::size_t {
               const std::size_t n =
                   (small_payload.size() - up_sent) < cap
                       ? (small_payload.size() - up_sent)
                       : cap;
               if (n != 0) std::memcpy(buf, small_payload.data() + up_sent, n);
               up_sent += n;
               return n;
             }),
         "write_stream：UPDATE 形态");

    // 其它行不受影响：原先那条 32 MiB 的 COUNT 已经删了，这里只查长度。
    uvcpp_db_table lens;
    h.ok(h.db->query("SELECT LENGTH(payload) AS s FROM " + table +
                         " WHERE name = " + h.d->ph(1),
                     {std::string("upd")}, &lens),
         "UPDATE 之后查长度");
    h.eq_int(static_cast<int64_t>(lens.row_count()), 1, "UPDATE 之后只有一行");
    h.eq_int(lens.at(0, 0).to_int64(), static_cast<int64_t>(small_payload.size()),
             "UPDATE 把 payload 换成了新的长度");

    sha256 up_dst;
    std::size_t up_got = 0;
    h.ok(h.db->query_stream(h.d->lob_select_sql(table), {std::string("upd")},
                            uopts,
                            [&](const char* data, std::size_t len, bool) {
                              if (len != 0) {
                                up_dst.feed(data, len);
                                up_got += len;
                              }
                            }),
         "query_stream：UPDATE 之后读回");
    h.eq_int(static_cast<int64_t>(up_got),
             static_cast<int64_t>(small_payload.size()),
             "UPDATE 之后读回的字节数");
    h.eq_text(up_dst.finish(), up_want, "UPDATE 之后 SHA-256 一致");
  }

  // ---- 空值形态 ---------------------------------------------------------------
  // 流式接口没有 `is_null()` 这个出口，SQL NULL（以及零长度值）都按契约给一次
  // `(nullptr, 0, true)` 且返回 OK。钉的是"读侧不把它们当成打开失败"。
  {
    uvcpp::uvcpp_db_stream_options nopts;
    nopts.chunk_size = kChunk;
    if (h.d->stream_needs_table_column()) {
      nopts.table = table;
      nopts.column = "payload";
    }
    h.ok(h.db->execute("INSERT INTO " + table + " (name, payload) VALUES (" +
                           h.d->ph(1) + ", " + h.d->ph(2) + ")",
                       {std::string("nulltest"), uvcpp::uvcpp_db_value()}),
         "插入 SQL NULL 负载");

    std::size_t calls = 0;
    bool empty_last = false;
    const uvcpp_db_status st = h.db->query_stream(
        h.d->lob_select_sql(table), {std::string("nulltest")}, nopts,
        [&](const char* data, std::size_t len, bool last) {
          ++calls;
          empty_last = last && data == nullptr && len == 0;
        });
    h.eq_status(st, uvcpp_db_status::OK, "读 SQL NULL 的流 -> OK");
    h.eq_int(static_cast<int64_t>(calls), 1, "SQL NULL 恰好一次回调");
    h.check(empty_last, "SQL NULL 的回调是 (nullptr, 0, true)");
  }

  // ---- 参数错误 ---------------------------------------------------------------
  uvcpp::uvcpp_db_stream_options empty;
  if (h.d->stream_needs_table_column()) {
    empty.chunk_size = kChunk;
    h.eq_status(h.db->query_stream(sel, {std::string("lob")}, empty,
                                   [](const char*, std::size_t, bool) {}),
                uvcpp_db_status::BAD_ARG,
                "SQLite 上缺 table/column -> BAD_ARG");
  }
  h.eq_status(h.db->query_stream(sel, {std::string("lob")}, ropts,
                                 uvcpp::uvcpp_db_stream_sink()),
              uvcpp_db_status::MISUSE, "空 sink -> MISUSE");
  h.eq_status(h.db->write_stream(ins, {std::string("lob")}, opts,
                                 uvcpp::uvcpp_db_stream_source()),
              uvcpp_db_status::MISUSE, "空 source -> MISUSE");

  // 源返回超过块大小 -> BAD_ARG（契约写死的用法错误）。
  std::size_t over_calls = 0;
  const uvcpp_db_status ost = h.db->write_stream(
      ins, {std::string("over")}, opts,
      [&](char* buf, std::size_t cap) -> std::size_t {
        ++over_calls;
        std::memset(buf, 'x', cap);
        return cap + 1;
      });
  h.eq_status(ost, uvcpp_db_status::BAD_ARG, "source 超过块大小 -> BAD_ARG");
  h.eq_int(static_cast<int64_t>(over_calls), 1, "超限的那一块立刻就拒了");

  h.ok(h.db->execute("DROP TABLE IF EXISTS " + table), "清理 lob 表");
}

/// 把上面所有组跑一遍。`url` 是已经打开好的那一个。
inline int run_suite(const std::string& url, const dialect& d) {
  std::cout << "== 后端 " << d.name() << " ==" << std::endl;

  uvcpp_db_client db;
  harness h;
  h.db = &db;
  h.d = &d;

  h.ok(db.open(url), "open(" + url + ")");
  if (!db.is_open()) {
    std::cerr << "打不开，后面的组全部没法跑：" << db.last_error() << std::endl;
    std::cout << "== " << d.name() << "：0 通过 / 1 失败 ==" << std::endl;
    return 1;
  }

  const std::string types = "uvcpp_db_types";
  const std::string serial = "uvcpp_db_serial";

  test_driver_and_url(h);
  // 上面那组把连接关掉了，后面每组自己重新开。
  h.ok(db.open(url), "重新 open");

  test_ddl_insert_select(h, types);
  test_empty_string_is_not_null(h, types);
  test_long_values(h, types);
  test_temporal(h, types);
  test_last_insert_id(h, serial);
  test_transaction(h, serial);
  test_savepoint(h, "uvcpp_db_savepoint");
  test_foreign_key(h);
  test_schema(h, types);  test_errors(h, types);
  // `test_errors` 最后一步是**故意**把连接关掉，验证 NOT_CONNECTED。所以后面
  // 每一组都要先重新开一次 —— 不重开的话，剩下三组会集体报
  // `not_connected`，看着像被测代码坏了，其实是套件自己忘了插钥匙。
  h.ok(db.open(url), "test_errors 之后重新 open");
  test_escaping(h, serial);
  test_row_access(h, serial);
  test_export(h, types);
  test_placeholder_dialect(h);
  test_batch(h, "uvcpp_db_batch");
  test_call(h);
  test_lob_stream(h, "uvcpp_db_lob");

  test_factory_and_options(h, url);

  // 池子自己开自己的连接（`url` 现成的），与上面那个 client 互不干扰。
  test_pool(h, url);

  // 金额那一列在三个后端上的**同一条**判据在 `test_ddl_insert_select()` 里，
  // 这里不再重复。这一段原本是"原生定点列 -> double"的专有断言，现在归到上面
  // 那个 `decimal_is_native()` 分支里了 —— 分成两处写，就会出现"测试通过但两个
  // 后端判的不是同一件事"。

  db.close();

  std::cout << "== " << d.name() << "：" << h.passed << " 通过 / " << h.failed
            << " 失败 / " << h.not_applicable << " 不适用 ==" << std::endl;
  return h.failed == 0 ? 0 : 1;
}

}  // namespace uvcpp_db_test

#endif  // UVCPP_TESTS_FUNCTIONAL_DB_SUITE_H_

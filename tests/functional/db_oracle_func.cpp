/**
 * @file tests/functional/db_oracle_func.cpp
 * @brief 数据库模块 · Oracle（OCI）后端：真服务端上的端到端判据。
 *
 * ## 需要的东西，以及没给的时候
 *
 * 连接串从环境变量 `UVCPP_DB_TEST_ORACLE_URL` 取，例：
 *
 *     UVCPP_DB_TEST_ORACLE_URL='oracle://system:OraclePwd123@127.0.0.1:1521/ORCLPDB'
 *
 * 没给时：
 *
 *   * 没设 `UVCPP_DB_TEST_REQUIRE` → 打印一行、**退出码 3**。ctest 那边用
 *     `SKIP_RETURN_CODE 3` 把它报成 `***Skipped`，与 `Passed` 是两个词。
 *   * 设了 `UVCPP_DB_TEST_REQUIRE=1` → **退出码 1（红）**。CI 上库都起了还跳过，
 *     说明配置写错了，这种时候"绿"是最坏的结果。
 *
 * 另外一件事只有 Oracle 这条路上才有：**客户端库是运行时 `dlopen` 的**，本仓
 * 不打包、不附带 Instant Client。所以 `open()` 先撞上的可能是 `NO_DRIVER`
 * （这台机器没装、或 `UVCPP_DB_ORACLE_LIBRARY` 指错了）。那种情况下这条用例
 * 也**退 3**（未判定），并把 `last_error()` 原文打出来 —— 它不是"后端坏了"。
 *
 * ## 为什么不跑 `db_suite.h` 那一套
 *
 * 那不是偷懒：**共用套件里的 DDL 在 Oracle 上根本不成立**。它用
 * `DROP TABLE IF EXISTS`（Oracle 23c 之前没有这个语法）、自增主键（12c 起才有
 * `IDENTITY`，而本后端承诺到 11.2）、`CREATE TABLE IF NOT EXISTS`，还把 BLOB
 * 当普通字节串存。为了跑它去改「其它五个后端都在用」的那份套件，等于把别的
 * 后端的测试拖进这一单 —— 而它验的东西，下面这组判据逐条覆盖了本单要求的全部
 * 行为（连接串、`SELECT 1 FROM dual`、建表、绑定、中文/emoji 往返、DML 影响
 * 行数、事务跨连接可见性、`ping`、`ORA-` 错误文本）。
 *
 * 例外是**逐行流式**那一组（`test_stream` / `test_stream_memory`）：它的建表与
 * 灌数已经收进 `dialect` 的两格虚函数，Oracle 只需要覆写这两格，套件本体一行
 * 都不用改。所以 `test_stream_oracle()` 复用 `db_suite.h` 的那两个函数 —— 与
 * 另四个后端判的是同一组断言，不吃一份"自己写自己"的假绿。
 *
 * ## 这个库会被改写
 *
 * 用例会 `DROP TABLE` / `CREATE TABLE`，所以 URL 必须指向一个**一次性的**库。
 * 表名都是 `uvcpp_db_oracle_*` 前缀，但别拿生产库试。
 *
 * ## 兼容承诺（也写进 `docs/db-oracle.md`）
 *
 * 本后端的 **API 下限是 11.1**（只用 10.2/11.1 就有的 OCI 调用），服务端**语法
 * 下限是 11.2**（没有 `OFFSET/FETCH`、没有 `IDENTITY`、不碰 `CDB_*`）。
 * **11g 真机没跑过** —— 本机只有 19c；这套用例在 11g 上跑是兼容性的第一份证据。
 */

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>

#include "db_suite.h"

namespace {

using uvcpp::uvcpp_db_client;
using uvcpp::uvcpp_db_status;
using uvcpp::uvcpp_db_table;
using uvcpp::uvcpp_db_value;

/// 计数器。三种计数分开：**失败**、**通过**、**不适用** —— 只有第一种让进程
/// 非零退出，第二种保证"跑过了"，第三种保证"跳过是看得见的"。与
/// `db_suite.h` 的 `harness` 同一个口径（不直接用它，理由见文件头）。
struct harness {
  uvcpp_db_client* db = nullptr;
  int failed = 0;
  int passed = 0;

  void check(bool cond, const std::string& what) {
    if (cond) {
      ++passed;
      return;
    }
    ++failed;
    std::cerr << "  [FAIL] " << what;
    if (db != nullptr && !db->last_error().empty()) {
      std::cerr << " —— last_error: " << db->last_error();
    }
    std::cerr << std::endl;
  }

  void eq_status(uvcpp_db_status got, uvcpp_db_status want,
                 const std::string& what) {
    if (got == want) {
      ++passed;
      return;
    }
    ++failed;
    std::cerr << "  [FAIL] " << what << " —— 期望 "
              << uvcpp::uvcpp_db_status_name(want) << " 实得 "
              << uvcpp::uvcpp_db_status_name(got);
    if (db != nullptr && !db->last_error().empty()) {
      std::cerr << "（last_error: " << db->last_error() << "）";
    }
    std::cerr << std::endl;
  }

  void ok(uvcpp_db_status st, const std::string& what) {
    eq_status(st, uvcpp_db_status::OK, what);
  }

  void eq_text(const std::string& got, const std::string& want,
               const std::string& what) {
    if (got == want) {
      ++passed;
      return;
    }
    ++failed;
    std::cerr << "  [FAIL] " << what << " —— 期望 [" << printable(want)
              << "] 实得 [" << printable(got) << "]" << std::endl;
  }

  void eq_int(int64_t got, int64_t want, const std::string& what) {
    if (got == want) {
      ++passed;
      return;
    }
    ++failed;
    std::cerr << "  [FAIL] " << what << " —— 期望 " << want << " 实得 " << got
              << std::endl;
  }

  static std::string printable(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
      const unsigned char c = static_cast<unsigned char>(s[i]);
      if (c >= 0x20 && c < 0x7f) {
        out.push_back(static_cast<char>(c));
      } else {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\x%02x", c);
        out.append(buf);
      }
    }
    return out;
  }
};

// ---------------------------------------------------------------------------
// 判据
// ---------------------------------------------------------------------------

/// 连接串解析、`dual`、`ping`、`driver_name`。
void test_connect(harness& h, const std::string& url) {
  h.check(std::string(h.db->driver_name()) == "oracle", "driver_name 是 oracle");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT 1 AS one FROM dual", &t), "SELECT 1 FROM dual");
  h.eq_int(t.at(0, 0).to_int64(), 1, "dual 那一行是 1");

  h.ok(h.db->ping(), "ping() 成功（OCIPing，11.1 起）");
  h.eq_text(h.db->url(), url, "url() 原样回显");
}

/// 建表、参数化 INSERT、`SELECT` 往返（含中文 + emoji + NULL + 空串）。
///
/// 列类型只取本单要求的三样（`NUMBER` / `VARCHAR2` / `DATE`），外加一个
/// `NUMBER(18,2)` 说明定点列的读数 —— 它是 `DOUBLE`（字符串通道的必然结果）。
void test_ddl_dml_round_trip(harness& h) {
  const std::string table = "uvcpp_db_oracle_types";
  h.db->execute("DROP TABLE " + table);
  // `e_val` 是**可空**的，不写 `DEFAULT ''`：Oracle 把零长度的 VARCHAR2 定义成
  // NULL（`SELECT LENGTH('') FROM dual` 给 NULL），所以"空串"这个值在这台服务端
  // 上不存在 —— 绑一个空串过去，落库就是 NULL。这一条与另几个后端相反，下面
  // 用一条显式断言把它钉住，而不是假装它一样。
  h.ok(h.db->execute("CREATE TABLE " + table +
                     " (id NUMBER, i_val NUMBER, s_val VARCHAR2(200),"
                     " b_val RAW(64), n_val VARCHAR2(64),"
                     " e_val VARCHAR2(64), dt_val DATE,"
                     " dec_val NUMBER(18,2))"),
       "建表（NUMBER / VARCHAR2 / DATE）");

  const std::string blob("\x00\x01\xfe\xff", 4);
  int64_t affected = -1;
  h.ok(h.db->execute(
           "INSERT INTO " + table +
               " (id, i_val, s_val, b_val, n_val, e_val, dt_val, dec_val)"
               " VALUES (?, ?, ?, ?, ?, ?, ?, ?)",
           {int64_t(42), int64_t(7), std::string("中文 😀 emoji"),
            uvcpp_db_value::blob(blob), uvcpp_db_value(), std::string("empty"),
            std::string("2026-10-10 12:34:56"), std::string("1234.56")},
           &affected),
       "参数化 INSERT（8 个参数）");
  h.eq_int(affected, 1, "INSERT 的 affected_rows 是 1");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT id, i_val, s_val, b_val, n_val, e_val, dt_val, "
                   "dec_val FROM " +
                       table,
                   &t),
       "整表 SELECT");
  if (t.row_count() != 1) {
    h.check(false, "整表 SELECT 之后必须正好一行");
    return;
  }
  h.eq_int(static_cast<int64_t>(t.column_count()), 8, "八列");
  h.eq_text(t.at(0, 2).to_text(), "中文 😀 emoji",
            "中文 + emoji 逐字节往返（AL32UTF8）");
  h.eq_int(t.at(0, 1).to_int64(), 7, "NUMBER 走字符串通道读回 7");
  h.eq_text(t.at(0, 6).to_text(), "2026-10-10 12:34:56",
            "DATE 按会话 NLS_DATE_FORMAT 读成同形文本");
  h.check(t.at(0, 4).is_null(), "真 NULL 读回来还是 NULL（n_val）");
  h.eq_text(t.at(0, 5).to_text(), "empty", "普通文本往返");

  // Oracle 的零长度 VARCHAR2 就是 NULL：绑一个空串过去，落库是 NULL。这是
  // 服务端的语义，不是本后端的取舍 —— 钉住它，免得有人以为"别的后端能存空串，
  // 这里也该能"。
  h.ok(h.db->execute("UPDATE " + table + " SET e_val = ? WHERE id = ?",
                     {std::string(""), int64_t(42)}),
       "把 e_val 更新成空串");
  {
    uvcpp_db_table te;
    h.ok(h.db->query("SELECT e_val FROM " + table + " WHERE id = ?",
                     {int64_t(42)}, &te),
         "读回空串那一格");
    h.check(te.row_count() == 1, "读回空串那一格：拿到了一行");
    h.check(te.at(0, 0).is_null(),
            "Oracle 把空串当 NULL（零长度 VARCHAR2 等于 NULL），实得 [" +
                te.at(0, 0).to_text() + "]");
  }
  h.ok(h.db->execute("UPDATE " + table + " SET e_val = ? WHERE id = ?",
                     {std::string("empty"), int64_t(42)}),
       "把 e_val 恢复成非空（后面还有断言要用）");
  h.eq_text(t.at(0, 3).bytes(), blob, "RAW 逐字节往返（含 0x00 / 0xFF）");
  h.eq_int(static_cast<int64_t>(t.at(0, 7).to_double() * 100),
           123456, "定点列按 DOUBLE 读（1234.56）");

  // 长文本（3000 字节，跨过 4000 的初始缓冲不会，但跨过默认的短缓冲会）。
  std::string long_text;
  for (int i = 0; i < 300; ++i) long_text.append("0123456789");
  h.ok(h.db->execute("ALTER TABLE " + table + " MODIFY (s_val VARCHAR2(4000))"),
       "把 s_val 放大到 4000（Oracle 的 VARCHAR2(200) 是 200 字节上限）");
  h.ok(h.db->execute("UPDATE " + table + " SET s_val = ? WHERE id = ?",
                     {long_text, int64_t(42)}),
       "UPDATE 成 3000 字节文本");
  uvcpp_db_table t2;
  h.ok(h.db->query("SELECT s_val FROM " + table + " WHERE id = ?",
                   {int64_t(42)}, &t2),
       "按 id 参数查长文本");
  h.eq_int(static_cast<int64_t>(t2.at(0, 0).size()), 3000,
           "长文本没有被截断");
  h.check(t2.at(0, 0).bytes() == long_text, "长文本逐字节相等");

  h.db->execute("DROP TABLE " + table);
}

/// `?` -> `:1..:n`：字符串字面量里的 `?` 与参数里的 `?` 都不能被当成占位符；
/// 已经是 `:n` 的保持原样。
void test_placeholder_rewrite(harness& h) {
  const std::string table = "uvcpp_db_oracle_ph";
  h.db->execute("DROP TABLE " + table);
  h.ok(h.db->execute("CREATE TABLE " + table +
                     " (id NUMBER, v VARCHAR2(64), s VARCHAR2(64))"),
       "建 `?` 改写判据表");

  h.ok(h.db->execute(
           "INSERT INTO " + table + " (id, v, s) VALUES (?, ?, CONCAT('q?', ?))",
           {int64_t(1), std::string("a?b"), std::string("tail")}),
       "参数里的 `?` 与字符串字面量里的 `?` 都不被当成占位符");

  uvcpp_db_table t;
  h.ok(h.db->query("SELECT v, s FROM " + table + " WHERE id = ?",
                   {int64_t(1)}, &t),
       "按 `?` 查回来");
  if (t.row_count() == 1) {
    h.eq_text(t.at(0, 0).to_text(), "a?b", "参数里的问号逐字节往返");
    h.eq_text(t.at(0, 1).to_text(), "q?tail", "字面量里的问号原样保留");
  } else {
    h.check(false, "`?` 改写：没查到那一行");
  }

  // 原生 `:n`：OCI 把参数按**出现次序**绑，与编号文本无关。这里就是
  // `(:1, :3, :2)` 配 {id, v, s} 三个值 —— 第一个值绑 :1、第二个绑 :3（v）、
  // 第三个绑 :2（s）。所以 v 是 "second"、s 是 "third"。
  h.ok(h.db->execute(
           "INSERT INTO " + table + " (id, v, s) VALUES (:1, :3, :2)",
           {int64_t(2), std::string("second"), std::string("third")}),
       "原生 `:n` 占位符照原样使用（参数按出现次序给）");
  uvcpp_db_table t2;
  h.ok(h.db->query("SELECT v, s FROM " + table + " WHERE id = :1",
                   {int64_t(2)}, &t2),
       "按原生 `:1` 查回来");
  if (t2.row_count() == 1) {
    h.eq_text(t2.at(0, 0).to_text(), "second", "第 2 个值绑到了 :3（v）");
    h.eq_text(t2.at(0, 1).to_text(), "third", "第 3 个值绑到了 :2（s）");
  } else {
    h.check(false, "原生 `:n` 占位符：没查到那一行");
  }

  h.db->execute("DROP TABLE " + table);
}

/// `UPDATE`/`DELETE` 的 affected_rows 来自 `OCI_ATTR_ROW_COUNT`（执行之后才有）。
void test_affected_rows(harness& h) {
  const std::string table = "uvcpp_db_oracle_affected";
  h.db->execute("DROP TABLE " + table);
  h.ok(h.db->execute("CREATE TABLE " + table + " (id NUMBER, v NUMBER)"),
       "建 affected_rows 判据表");
  for (int i = 0; i < 5; ++i) {
    h.ok(h.db->execute("INSERT INTO " + table + " (id, v) VALUES (?, ?)",
                       {int64_t(i), int64_t(i * 10)}),
         "插第 " + std::to_string(i) + " 行");
  }

  int64_t affected = -1;
  h.ok(h.db->execute("UPDATE " + table + " SET v = v + 1 WHERE id < 3",
                     &affected),
       "UPDATE 三行");
  h.eq_int(affected, 3, "UPDATE 的 affected_rows 是 3");

  affected = -1;
  h.ok(h.db->execute("DELETE FROM " + table + " WHERE id >= 3", &affected),
       "DELETE 两行");
  h.eq_int(affected, 2, "DELETE 的 affected_rows 是 2");

  affected = -1;
  h.ok(h.db->execute("UPDATE " + table + " SET v = 9 WHERE id = 999",
                     &affected),
       "UPDATE 命中 0 行");
  h.eq_int(affected, 0, "一条什么都没改的 UPDATE 报 0");

  h.db->execute("DROP TABLE " + table);
}

/// 批量执行：`OCIStmtPrepare` 一次、逐行绑值执行。与共用套件 `test_batch()` 同
/// 一组判据，只是 Oracle 的 DDL 语法不同（没有 `IF EXISTS`、唯一约束写成
/// `CONSTRAINT ... UNIQUE`），所以这里单独写一份而不是共用。
void test_batch(harness& h) {
  const std::string table = "uvcpp_db_oracle_batch";
  h.db->execute("DROP TABLE " + table);
  h.ok(h.db->execute("CREATE TABLE " + table +
                     " (id NUMBER, code VARCHAR2(64) NOT NULL,"
                     " CONSTRAINT uvcpp_db_oracle_batch_uk UNIQUE (code),"
                     " v NUMBER)"),
       "建带唯一约束的 batch 表");

  const size_t kRows = 1000;
  const std::string ins = "INSERT INTO " + table + " (id, code, v) VALUES (?, ?, ?)";
  std::vector<uvcpp::uvcpp_db_params> rows;
  rows.reserve(kRows);
  for (size_t i = 0; i < kRows; ++i) {
    rows.push_back({static_cast<int64_t>(i),
                    std::string("c") + std::to_string(i),
                    static_cast<int64_t>(i)});
  }

  int64_t affected = -1;
  h.ok(h.db->execute_batch(ins, rows, &affected), "execute_batch 1000 行");
  h.eq_int(affected, static_cast<int64_t>(kRows), "affected == 1000");
  {
    uvcpp_db_table t;
    h.ok(h.db->query("SELECT COUNT(*) FROM " + table, &t), "批量之后计数");
    h.eq_int(t.at(0, 0).to_int64(), static_cast<int64_t>(kRows),
             "表里 1000 行");
  }

  // 坏行在第 500 行：唯一约束冲突。
  std::vector<uvcpp::uvcpp_db_params> bad = rows;
  bad[500] = uvcpp::uvcpp_db_params{bad[10][0], bad[10][1], bad[10][2]};

  h.db->execute("DELETE FROM " + table);
  affected = -1;
  h.check(!uvcpp::uvcpp_db_ok(h.db->execute_batch(ins, bad, &affected)),
          "atomic=true 时坏行让整批失败");
  h.eq_int(affected, 0, "atomic=true 时 affected 归零");
  {
    uvcpp_db_table t;
    h.ok(h.db->query("SELECT COUNT(*) FROM " + table, &t), "回滚后计数");
    h.eq_int(t.at(0, 0).to_int64(), 0, "atomic=true 时表里 0 行");
  }
  h.check(h.db->last_error().find("[row 500]") == 0,
          "last_error 以 [row 500] 起头（实得：" + h.db->last_error() + "）");

  h.db->execute("DELETE FROM " + table);
  uvcpp::uvcpp_db_batch_options opts;
  opts.atomic = false;
  affected = -1;
  h.check(!uvcpp::uvcpp_db_ok(h.db->execute_batch(ins, bad, &affected, opts)),
          "atomic=false 时坏行同样报失败");
  h.eq_int(affected, 500, "atomic=false 时 affected 是坏行之前那些行");
  {
    uvcpp_db_table t;
    h.ok(h.db->query("SELECT COUNT(*) FROM " + table, &t), "失败后计数");
    h.eq_int(t.at(0, 0).to_int64(), 500, "atomic=false 时前 500 行留着");
  }

  // 空批与参数个数。
  affected = -1;
  h.ok(h.db->execute_batch(ins, std::vector<uvcpp::uvcpp_db_params>(), &affected),
       "空批是 OK");
  h.eq_int(affected, 0, "空批 affected == 0");
  std::vector<uvcpp::uvcpp_db_params> wrong;
  wrong.push_back({int64_t(1)});
  h.eq_status(h.db->execute_batch(ins, wrong, &affected),
              uvcpp_db_status::BIND_FAILED, "参数个数对不上 -> BIND_FAILED");

  h.db->execute("DROP TABLE " + table);
}

/// 事务：`begin()` 之后不自动提交；`commit()` 后第二条连接看得见，`rollback()`
/// 之后看不见。默认（不在事务里）每一条 DML 自动提交。
void test_transaction_visibility(harness& h, const std::string& url) {
  const std::string table = "uvcpp_db_oracle_xconn";
  h.db->execute("DROP TABLE " + table);
  h.ok(h.db->execute("CREATE TABLE " + table + " (id NUMBER, v VARCHAR2(32))"),
       "建跨连接判据表");

  uvcpp_db_client other;
  h.ok(other.open(url), "开第二条连接");

  h.ok(h.db->execute("INSERT INTO " + table + " (id, v) VALUES (1, 'auto')"),
       "默认自动提交的 INSERT");
  {
    uvcpp_db_table t;
    h.ok(other.query("SELECT COUNT(*) FROM " + table + " WHERE id = 1", &t),
         "第二条连接查一次");
    h.eq_int(t.at(0, 0).to_int64(), 1, "自动提交的写入立即可见");
  }

  h.ok(h.db->begin(), "BEGIN");
  h.ok(h.db->execute("INSERT INTO " + table + " (id, v) VALUES (2, 'tx')"),
       "事务内 INSERT");
  {
    uvcpp_db_table t;
    h.ok(other.query("SELECT COUNT(*) FROM " + table + " WHERE id = 2", &t),
         "第二条连接查未提交的行");
    h.eq_int(t.at(0, 0).to_int64(), 0, "提交之前第二条连接看不见");
  }
  h.ok(h.db->commit(), "COMMIT");
  {
    uvcpp_db_table t;
    h.ok(other.query("SELECT COUNT(*) FROM " + table + " WHERE id = 2", &t),
         "第二条连接查已提交的行");
    h.eq_int(t.at(0, 0).to_int64(), 1, "提交之后第二条连接看得见");
  }

  h.ok(h.db->begin(), "BEGIN（第二次）");
  h.ok(h.db->execute("INSERT INTO " + table + " (id, v) VALUES (3, 'rb')"),
       "事务内 INSERT（第二次）");
  h.ok(h.db->rollback(), "ROLLBACK");
  {
    uvcpp_db_table t;
    h.ok(other.query("SELECT COUNT(*) FROM " + table + " WHERE id = 3", &t),
         "第二条连接查回滚的行");
    h.eq_int(t.at(0, 0).to_int64(), 0, "回滚的行不存在");
  }

  other.close();
  h.db->execute("DROP TABLE " + table);
}

/// 错误文本：语法错是 `PREPARE_FAILED` + 一行带 `ORA-` 的原文（原文里的换行
/// 已被压掉）；表不存在同样在准备/执行时被认出来。
void test_errors(harness& h) {
  uvcpp_db_table t;
  h.eq_status(h.db->query("SELCT 1 FROM dual", &t),
              uvcpp_db_status::PREPARE_FAILED, "语法错 -> PREPARE_FAILED");
  const std::string err = h.db->last_error();
  h.check(err.find("ORA-") != std::string::npos,
          "last_error 里有 ORA- 原文（实得：" + err + "）");
  h.check(err.find('\n') == std::string::npos,
          "last_error 是**一行**（原文的换行已被压掉）");

  h.eq_status(h.db->query("SELECT * FROM uvcpp_no_such_table_xyz", &t),
              uvcpp_db_status::PREPARE_FAILED,
              "不存在的表 -> PREPARE_FAILED");
  h.check(h.db->last_error().find("ORA-00942") != std::string::npos,
          "不存在的表带 ORA-00942（实得：" + h.db->last_error() + "）");

  // 参数个数对不上：本地就报，不发给服务端。
  h.eq_status(h.db->query("SELECT 1 FROM dual WHERE 1 = ?", {}, &t),
              uvcpp_db_status::BIND_FAILED, "少给参数 -> BIND_FAILED");
  h.eq_status(h.db->query("SELECT 1 FROM dual WHERE 1 = ?",
                          {int64_t(1), int64_t(2)}, &t),
              uvcpp_db_status::BIND_FAILED, "多给参数 -> BIND_FAILED");
}

/// 表名与表结构自省：`user_tables` / `all_tab_columns`，都是 11g 起就有的
/// 数据字典视图（`table_names` / `table_schema` 的约定形状见 `db_suite.h`）。
void test_schema(harness& h) {
  const std::string table = "uvcpp_db_oracle_schema";
  h.db->execute("DROP TABLE " + table);
  h.ok(h.db->execute("CREATE TABLE " + table +
                     " (id NUMBER PRIMARY KEY, v VARCHAR2(32), d DATE)"),
       "建自省判据表");

  std::vector<std::string> names;
  h.ok(h.db->table_names(&names), "table_names()");
  // Oracle 把未加引号的标识符存成**大写**，而用例里的表名是小写。比较时
  // 两边都归一成大写 —— 这正是"拿连接串里的名字去对数据字典"时唯一正确的做法。
  bool found = false;
  for (size_t i = 0; i < names.size(); ++i) {
    std::string upper = names[i];
    for (size_t k = 0; k < upper.size(); ++k) {
      if (upper[k] >= 'a' && upper[k] <= 'z')
        upper[k] = static_cast<char>(upper[k] - 'a' + 'A');
    }
    if (upper == "UVCPP_DB_ORACLE_SCHEMA") found = true;
  }
  h.check(found, "table_names() 里有刚建的表（user_tables 是大写）");

  uvcpp_db_table schema;
  h.ok(h.db->table_schema(table, &schema), "table_schema()");
  h.eq_int(static_cast<int64_t>(schema.row_count()), 3, "三列");
  h.eq_text(schema.at(0, 0).to_text(), "ID", "第一列是 ID（Oracle 大写）");
  h.eq_text(schema.at(0, 3).to_text(), "PRI", "id 被标成主键");
  h.eq_text(schema.at(1, 2).to_text(), "YES", "v 可空");

  h.db->execute("DROP TABLE " + table);
}

/// 转义：标识符与字面量都按 Oracle 的规矩（单引号翻倍、双引号包标识符）。
void test_escaping(harness& h) {
  h.eq_text(h.db->escape("O'Brien"), "O''Brien", "字符串字面量转义");
  h.eq_text(h.db->escape_identifier("odd\"name"), "\"odd\"\"name\"",
            "标识符转义");

  const std::string table = "uvcpp_db_oracle_escape";
  h.db->execute("DROP TABLE " + table);
  h.ok(h.db->execute("CREATE TABLE " + table +
                     " (id NUMBER PRIMARY KEY, v VARCHAR2(128))"),
       "建转义判据表");
  const std::string nasty = "O'Brien \"quote\" \\back\\ ; DROP TABLE x --";
  h.ok(h.db->execute("INSERT INTO " + table + " (id, v) VALUES (1, '" +
                     h.db->escape(nasty) + "')"),
       "手工拼串 + escape()");
  uvcpp_db_table t;
  h.ok(h.db->query("SELECT v FROM " + table + " WHERE id = 1", &t),
       "查回那段文本");
  h.eq_text(t.at(0, 0).to_text(), nasty, "转义文本逐字节往返");
  h.db->execute("DROP TABLE " + table);
}

// ---------------------------------------------------------------------------
// 逐行流式（`query_stream`）：复用 `db_suite.h` 的 `test_stream()` 与它的
// harness。本文件的 `harness` 是另一个类型（不跑整套套件，理由见文件头），
// 所以这里显式写 `uvcpp_db_test::harness`，两边的计数在构件结束处合流。
// ---------------------------------------------------------------------------

/// Oracle 侧只有两格方言与别家不同：
///
///   * 流式表声明成 `NUMBER` 两列（与别家的整型列同一个判据：比的是值）；
///   * 灌 10 万行不用 `execute_batch`（那是 10 万次往返，测的是批量接口不是
///     流式），用一条 `CONNECT BY` 的 INSERT。
///
/// 其余纯虚函数（建类型表 / 序列表 / 定点列）在这里用不到 —— 这组只跑
/// `test_stream` 与 `test_stream_memory`，不跑整套套件（理由见文件头）。
class oracle_stream_dialect : public uvcpp_db_test::dialect {
 public:
  const char* name() const { return "oracle"; }
  std::string ph(size_t) const { return "?"; }
  std::string create_types_table(const std::string&) const { return ""; }
  std::string create_serial_table(const std::string&) const { return ""; }
  std::string serial_pk_type() const { return ""; }
  std::string decimal_column_decl() const { return ""; }
  std::string create_stream_table(const std::string& t) const {
    return "CREATE TABLE " + t + " (id NUMBER, n NUMBER)";
  }
  /// `id` 从 `start` 数到 `start+rows-1`、`n = id`，一条 SQL 灌完。
  bool fill_stream_table(uvcpp::uvcpp_db_client& db, const std::string& t,
                         int64_t rows, std::string* err,
                         int64_t start = 0) const {
    // `CONNECT BY LEVEL <= n` 给 1..n；减 1 落成 0..n-1，再加 `start`。
    if (!uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO " + t + " (id, n) SELECT LEVEL - 1 + " +
            std::to_string(start) + ", LEVEL - 1 + " + std::to_string(start) +
            " FROM dual CONNECT BY LEVEL <= " + std::to_string(rows)))) {
      *err = db.last_error();
      return false;
    }
    return true;
  }
};

/// 跑共用的那一组流式判据（`db_suite.h` 的 `test_stream`），再补两条 Oracle
/// 特有的：
///
///   * 早停之后**紧接着**再发一条流式并让它第 1 行就停 —— 一条语句留下的
///     半开游标若在下一条查询上炸，会在这里现形；
///   * 单列值仍是完整值：3000 字节的 `VARCHAR2` 经流式取回来逐字节相等
///     （行级流式不改变"一行里的字段是整块"这条边界）。
void test_stream_oracle(harness& outer) {
  uvcpp_db_client& db = *outer.db;
  uvcpp_db_test::harness h;
  h.db = &db;

  oracle_stream_dialect d;
  h.d = &d;

  uvcpp_db_test::test_stream(h);

  const std::string table = "uvcpp_db_oracle_stream_long";
  db.execute("DROP TABLE " + table);
  h.ok(db.execute("CREATE TABLE " + table + " (id NUMBER, v VARCHAR2(4000))"),
       "建流式长文本表");

  std::string long_text;
  for (int i = 0; i < 300; ++i) long_text.append("0123456789");
  h.ok(db.execute("INSERT INTO " + table + " (id, v) VALUES (?, ?)",
                  {int64_t(1), long_text}),
       "插 3000 字节文本");

  size_t seen = 0;
  std::string got;
  const uvcpp_db_status st = db.query_stream(
      "SELECT id, v FROM " + table, {},
      [&](const std::vector<std::string>& columns, const uvcpp::uvcpp_db_row& row) {
        ++seen;
        if (columns.size() == 2 && row.size() == 2) got = row[1].to_text();
        return true;
      });
  h.ok(st, "流式取长文本返回 OK");
  h.eq_int(static_cast<int64_t>(seen), 1, "流式回调收到 1 行");
  h.eq_int(static_cast<int64_t>(got.size()), 3000,
           "流式取回的长文本没有被截断");
  h.check(got == long_text, "流式取回的长文本逐字节相等");

  // 带参数 + 早停：参数绑定与 `?` 改写要和 `query()` 同一条路，停在第 1 行
  // 也要返回 OK（不是把剩下的读完后假装停在第一行）。
  {
    size_t rows = 0;
    int64_t first = -1;
    const uvcpp_db_status pst = db.query_stream(
        "SELECT id FROM " + table + " WHERE id = ?", {int64_t(1)},
        [&](const std::vector<std::string>&, const uvcpp::uvcpp_db_row& row) {
          if (rows == 0 && row.size() == 1) first = row[0].to_int64();
          ++rows;
          return false;  // 第一行就叫停
        });
    h.ok(pst, "参数化流式 + 第 1 行返回 false 仍是 OK");
    h.eq_int(static_cast<int64_t>(rows), 1, "参数化流式只回调 1 行");
    h.eq_int(first, 1, "参数绑定正确（id = 1）");
  }

  db.execute("DROP TABLE " + table);

  // 共用套件那份 harness 是另一个类型（`uvcpp_db_test::harness`），所以构件
  // 结束处把它的计数**并进**主 harness —— 否则这 20 来条断言在最后那行总数里
  // 看不见，新增的判据就等于没算过。
  outer.passed += h.passed;
  outer.failed += h.failed;
  std::cout << "  [记] 流式（10 万行 / 早停 / 长文本）：" << h.passed
            << " 通过 / " << h.failed << " 失败" << std::endl;

  // 100 万行表 + 峰值内存不随行数增长（与 SQLite 那条同一上界）。
  // 它自带 100 万行的表，干脆放在这个构件里一起收口。
  uvcpp_db_test::harness mh;
  mh.db = &db;
  mh.d = &d;
  uvcpp_db_test::test_stream_memory(mh);
  outer.passed += mh.passed;
  outer.failed += mh.failed;
  std::cout << "  [记] 流式内存上界：" << mh.passed << " 通过 / " << mh.failed
            << " 失败" << std::endl;
}

/// **存储过程 / OUT 参数**（`call()`）。OCI 走 `BEGIN p(:1,:2); END;` +
/// `OCIBindByPos` 的输出缓冲；本机 19c 上 `indicator=0`、`alen` 就是实际字节数。
///
/// 三件事各钉一条：
///
///   1. `NUMBER` 的 OUT 读回来是 42（字符串通道 → INT64）；
///   2. OUT 是 NULL 时不能变成 0（`indicator < 0` 那条分支）；
///   3. `VARCHAR2` 的 OUT 逐字节往返 —— 中文与 emoji 都要有，AL32UTF8 下
///      一个字符是 3/4 字节，按字符数当字节数收会截断。
void test_call(harness& h) {
  const std::string p = "UVCPP_DB_ORACLE_CALL";
  h.db->execute("DROP PROCEDURE " + p);
  h.ok(h.db->execute(
           "CREATE OR REPLACE PROCEDURE " + p +
           "(x IN NUMBER, y OUT NUMBER) IS BEGIN y := x * 2; END;"),
       "建过程 " + p + "(x IN NUMBER, y OUT NUMBER)");

  uvcpp::uvcpp_db_call_result r;
  h.ok(h.db->call(p, {int64_t(21)}, 1, &r), "call(p, {21}, 1)");
  h.eq_int(static_cast<int64_t>(r.out_values.size()), 1, "out_values 有 1 个");
  if (r.out_values.size() == 1) {
    h.eq_int(r.out_values[0].to_int64(), 42, "OUT y = 42");
  }

  uvcpp::uvcpp_db_call_result r2;
  h.ok(h.db->call(p, {int64_t(100)}, 1, &r2), "call(p, {100}, 1)");
  if (r2.out_values.size() == 1) {
    h.eq_int(r2.out_values[0].to_int64(), 200, "第二次 OUT y = 200");
  } else {
    h.check(false, "第二次 OUT y = 200：out_values 不是 1 个");
  }

  // OUT 是 NULL：不能变成 0。
  const std::string pn = "UVCPP_DB_ORACLE_CALL_NULL";
  h.db->execute("DROP PROCEDURE " + pn);
  h.ok(h.db->execute("CREATE OR REPLACE PROCEDURE " + pn +
                     "(x IN NUMBER, y OUT NUMBER) IS BEGIN y := NULL; END;"),
       "建返回 NULL 的过程");
  uvcpp::uvcpp_db_call_result rn;
  h.ok(h.db->call(pn, {int64_t(7)}, 1, &rn), "call(NULL 版本)");
  if (rn.out_values.size() == 1) {
    h.check(rn.out_values[0].is_null(), "OUT 是 NULL（不是 0）");
  } else {
    h.check(false, "OUT 是 NULL：out_values 不是 1 个");
  }

  // VARCHAR2 的 OUT：中文 + emoji 逐字节往返。
  const std::string ps = "UVCPP_DB_ORACLE_CALL_STR";
  h.db->execute("DROP PROCEDURE " + ps);
  h.ok(h.db->execute(
           "CREATE OR REPLACE PROCEDURE " + ps +
           "(x IN VARCHAR2, y OUT VARCHAR2) IS BEGIN y := x || '!'; END;"),
       "建字符串过程");
  uvcpp::uvcpp_db_call_result rs;
  const std::string sample = "中文 😀";
  h.ok(h.db->call(ps, {sample}, 1, &rs), "call(字符串版本)");
  if (rs.out_values.size() == 1) {
    h.eq_text(rs.out_values[0].to_text(), sample + "!",
              "VARCHAR2 的 OUT 逐字节往返");
  } else {
    h.check(false, "VARCHAR2 的 OUT：out_values 不是 1 个");
  }

  // 过程不存在必须失败，不能报 OK。
  uvcpp::uvcpp_db_call_result ghost;
  const uvcpp_db_status gst =
      h.db->call("UVCPP_DB_NO_SUCH_PROC_XYZ", {int64_t(1)}, 1, &ghost);
  h.check(!uvcpp::uvcpp_db_ok(gst),
          std::string("不存在的过程必须失败（实得 ") +
              uvcpp::uvcpp_db_status_name(gst) + "）");

  h.db->execute("DROP PROCEDURE " + p);
  h.db->execute("DROP PROCEDURE " + pn);
  h.db->execute("DROP PROCEDURE " + ps);
}

}  // namespace

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_ORACLE_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");

  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_ORACLE_URL 是空的"
                << " —— 这是失败，不是跳过（CI 上服务端应该已经起来了）"
                << std::endl;
      return 1;
    }
    std::cout << "SKIP: 没给 UVCPP_DB_TEST_ORACLE_URL，Oracle 后端这一条未判定"
              << std::endl;
    return 3;  // ctest 的 SKIP_RETURN_CODE
  }

  // 先确认这个库真的带了 Oracle 后端。CMake 那边已经把"没编进来"的用例摘掉了，
  // 所以走到这里还说没有，就是配置错了 —— 报错，不跳过。
  if (uvcpp::uvcpp_db_drivers().find("oracle") == std::string::npos) {
    std::cerr << "这份构建没有 Oracle 后端（已编入：" << uvcpp::uvcpp_db_drivers()
              << "）—— 这一条用例不该被注册" << std::endl;
    return 1;
  }

  const std::string u(url);

  uvcpp_db_client db;
  harness h;
  h.db = &db;

  const uvcpp_db_status ost = db.open(u);
  if (ost == uvcpp_db_status::NO_DRIVER) {
    // 客户端库是运行时 dlopen 的；这台机器没装 Instant Client 是预期之内的
    // 部署形态，不是后端坏了 —— 未判定，并把加载器那句话原样打出来。
    std::cout << "SKIP: Oracle 客户端库（libclntsh）没装，这一条未判定。\n"
              << "      last_error()：" << db.last_error() << std::endl;
    return 3;
  }
  h.eq_status(ost, uvcpp_db_status::OK, "open(" + u + ")");
  if (!db.is_open()) {
    std::cout << "-- Oracle：" << h.passed << " 通过 / " << h.failed
              << " 失败 --" << std::endl;
    std::cout << "db_oracle_func: 有失败" << std::endl;
    return 1;
  }

  std::cout << "-- Oracle (" << u << ") --" << std::endl;
  test_connect(h, u);
  test_ddl_dml_round_trip(h);
  test_placeholder_rewrite(h);
  test_affected_rows(h);
  test_batch(h);
  test_call(h);
  test_transaction_visibility(h, u);
  test_errors(h);
  test_schema(h);
  test_escaping(h);
  test_stream_oracle(h);

  // `last_insert_id()` 必须如实报 `UNSUPPORTED`：编一个 0 出来会让调用方
  // 写出 `WHERE id = 0`，"刚插进去的数据不见了"。
  {
    uvcpp_db_value v;
    const uvcpp_db_status st = db.last_insert_id(&v);
    h.eq_status(st, uvcpp_db_status::UNSUPPORTED,
                "last_insert_id -> UNSUPPORTED（Oracle 没有自增值概念）");
    h.check(v.is_null(), "报 UNSUPPORTED 时值是 NULL，不是 0");
  }

  db.close();
  h.check(!db.is_open(), "close() 之后 is_open() 是 false");

  std::cout << "-- Oracle：" << h.passed << " 通过 / " << h.failed << " 失败 --"
            << std::endl;
  std::cout << (h.failed == 0 ? "db_oracle_func: 全部通过"
                              : "db_oracle_func: 有失败")
            << std::endl;
  return h.failed == 0 ? 0 : 1;
}

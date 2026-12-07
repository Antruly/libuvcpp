/**
 * @file src/db/uvcpp_db_raw.h
 * @brief 原始结果：固定 schema、读多写少的查询的少拷贝出口。
 * @author zhuweiye
 * @version 1.0.0
 *
 * ```cpp
 * #include <db/uvcpp_db.h>
 * #include <db/uvcpp_db_raw.h>
 *
 * uvcpp::uvcpp_db_raw_result r;
 * std::string err;
 * const uvcpp::uvcpp_db_status st =
 *     db.query_raw("SELECT id, payload FROM events WHERE id > ?", {100}, &r, &err);
 * if (uvcpp::uvcpp_db_ok(st))
 *   for (size_t i = 0; i < r.row_count(); ++i) {
 *     const uvcpp::uvcpp_db_raw_value v = r.value(i, 1);
 *     if (!v.is_null) consume(v.bytes.data, v.bytes.size);
 *   }
 * ```
 *
 * ## 为什么还要一套结果类型
 *
 * `uvcpp_db_table` 是**业务默认**：按列名取值、每格一个 `uvcpp_db_value`
 * （类型标签 + `std::string` + 三份数值字段）。它好读，但一次查询的每一格都
 * 至少是一次 `std::string` 构造；固定 schema 的高频查询（日志、指标、导出）
 * 用不上列名查找和逐格转换，却照样付这份钱。
 *
 * 本类型是那条路上的**原始出口**：列信息一份，行数据连续存放，`value()`
 * 只给一个指针和长度。它不替代表接口 —— `query()` / `query_async()` 的行为
 * 一个字不改；要用原始结果得显式走 `query_raw()`。
 *
 * ## 所有权与生命周期
 *
 * **结果自己拥有它指向的全部字节。** 调用方可以在查询回调返回之后继续用，
 * 也可以在连接/池子还回去、关掉之后继续用：
 *
 *   * PostgreSQL：结果持有那个 `PGresult`，析构时 `PQclear`；`value().bytes`
 *     直接指进 libpq 的缓冲（**真零拷贝**）。唯一例外是 `bytea`：libpq 以
 *     `\x...` 文本形态返回，要先解码成原始字节，那一格会落在结果自己的缓冲里。
 *   * MySQL / SQLite：驱动在取行时**一次**把全部单元格拷进一块连续缓冲。
 *     这是必须的 —— `MYSQL_ROW` 的指针在取下一行/释放结果之后就失效，
 *     `sqlite3_column_*` 的指针随下一条语句失效。
 *
 * ## 拷贝很便宜
 *
 * `uvcpp_db_raw_result` 的公开对象里只有一个 `shared_ptr`。拷贝是加一次引用
 * 计数，移动是搬指针；底层数据在所有副本都析构之后才释放。所以它可以直接按
 * 值传进异步回调、放进容器、跨函数返回。
 *
 * ## 空结果与出错
 *
 * 一个**有效的**结果可以是零行（`SELECT ... WHERE 1 = 0`、DDL 之类）。查询失败
 * 时回调/`query_raw` 也给一个**有效但零行**的结果 —— 「没有数据」和「这次失败
 * 了」由返回码 / 回调的第一个参数分开，别用 `row_count()` 猜。默认构造、以及
 * 被移走的对象，`valid()` 是 `false`。
 *
 * ## 线程
 *
 * 结果本身**只读、可跨线程拷贝**；它的内容在构造完成后不再改变。这和
 * `uvcpp_db_table` 一样，不是线程安全的**写**共享 —— 别在一个副本上读、
 * 同时让另一个线程改它（公开面本来也没有写的方法）。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_RAW_H
#define SRC_DB_UVCPP_DB_RAW_H

#include <uvcpp/uvcpp_config.h>
#include <uvcpp/uvcpp_export.h>

#if UVCPP_DB_ENABLE

#include <cstddef>
#include <memory>

#include <db/uvcpp_db_value.h>

namespace uvcpp {

namespace db_detail {
class raw_builder;
}  // namespace db_detail

/// 一段字节。`data` 不以 NUL 结尾（二进制里必然有 0），长度一律看 `size`。
struct uvcpp_db_bytes {
  const char* data;
  size_t size;
};

/// 这一格的字节是哪种表示。
enum class uvcpp_db_raw_format : int {
  /// 后端自己的文本形态（PostgreSQL 的绝大多数类型、MySQL 的文本协议、
  /// SQLite 的 TEXT）。
  TEXT = 0,
  /// 后端的二进制形态。当前只有 PostgreSQL 的 `bytea` 走这里 —— 那是本模块
  /// 解码**之后**的原始字节，不是 libpq 的 `\x...` 文本。
  BINARY,
  /// 后端提供的**原生**数值编码（定长整数、浮点等）。libpq 与 MySQL 文本
  /// 协议都不提供，SQLite 也没有；所以这一版**没有任何后端**产出它，留着是
  /// 给将来的二进制协议。看到它之前不要按 `memcpy` 成 `int64_t` 来读。
  NUMERIC,
};

/// 结果里的一格。**视图**：只指，不拥有。底层字节随 `uvcpp_db_raw_result`
/// 的最后一个副本一起失效。
///
/// `type` 是这一格的逻辑类型（`uvcpp_db_type`），`native_type` 是**后端**
/// 的类型号：PostgreSQL 是 OID（`PQftype`），MySQL 是 `MYSQL_FIELD.type`，
/// SQLite 是 `sqlite3_column_type` 的返回值。三家的数域不通用 —— 它是给
/// 「按后端做特殊处理」的调用方用的，不是跨库的类型标签。
struct uvcpp_db_raw_value {
  uvcpp_db_bytes bytes;
  bool is_null;
  uvcpp_db_type type;
  unsigned int native_type;
  uvcpp_db_raw_format format;
};

/// 一次查询的原始结果。见文件头的所有权/拷贝/生命周期说明。
class UVCPP_API uvcpp_db_raw_result {
 public:
  uvcpp_db_raw_result();
  ~uvcpp_db_raw_result();

  uvcpp_db_raw_result(const uvcpp_db_raw_result&);
  uvcpp_db_raw_result& operator=(const uvcpp_db_raw_result&);

  uvcpp_db_raw_result(uvcpp_db_raw_result&&) UVCPP_NOEXCEPT;
  uvcpp_db_raw_result& operator=(uvcpp_db_raw_result&&) UVCPP_NOEXCEPT;

  /// 这个对象是不是**某次查询的产物**。默认构造 / 被移走的是 `false`；
  /// 查询成功但零行、查询失败但已经交付空结果，都是 `true`。
  bool valid() const;

  size_t row_count() const;
  size_t column_count() const;

  /// 列名。越界 / 无效结果是 `""`（**不是** `nullptr`）。
  /// 指针随结果的最后一个副本一起失效。
  const char* column_name(size_t column) const;

  /// 这一列的**逻辑**类型。SQLite 是动态类型，一列里每行的 `value().type`
  /// 可以不同；这里给的是这一列的「声明类型」（能拿到时）或第一行的类型，
  /// 用来看 schema 就够了。要判**这一格**的类型，看 `value().type`。
  uvcpp_db_type column_type(size_t column) const;

  /// 这一列的后端类型号（OID / `MYSQL_FIELD.type` / `SQLITE_*`）。
  /// 越界返回 0。
  unsigned int column_native_type(size_t column) const;

  /// (行, 列) 那一格。越界 / 无效结果返回一个**全空**的值
  /// （`bytes = {nullptr, 0}`、`is_null = true`），不抛异常、不返回悬空指针。
  uvcpp_db_raw_value value(size_t row, size_t column) const;

  /// 这一格是不是 NULL。NULL 与空串是**两回事**：空串的 `is_null` 是
  /// `false`、`bytes.size` 是 0。越界一律返回 `true`。
  bool is_null(size_t row, size_t column) const;

 private:
  struct impl;
  std::shared_ptr<impl> impl_;
  friend class db_detail::raw_builder;
};

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_RAW_H

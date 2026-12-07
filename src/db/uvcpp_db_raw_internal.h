/**
 * @file src/db/uvcpp_db_raw_internal.h
 * @brief **私有**头：原始结果的构造器与"后端字节直通"的钩子。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 不安装（与 `uvcpp_db_driver.h` 同一条：它是实现细节）。三个 .cpp
 * （`uvcpp_db_raw.cpp`、`uvcpp_db_pgsql.cpp`、`uvcpp_db_mysql.cpp`、
 * `uvcpp_db_sqlite.cpp`）共用这一份，公开头里只有 `uvcpp_db_raw_result`。
 *
 * ## 两种存储形态
 *
 *   * **owned**：驱动把这一格拷进结果自己的连续缓冲。MySQL / SQLite 全部走
 *     这条；PostgreSQL 的 `bytea` 也走这条（要先从 `\x...` 解码）。
 *   * **backend**：这一格指进后端自己的结果对象（现在只有 PostgreSQL 的
 *     `PGresult`）。结果持有那个对象并在析构时释放，所以指针活到结果析构。
 *
 * 两种形态可以在**同一个结果**里混着出现（PG 的普通列 + bytea 列），用每格一
 * 个 `owned` 标志分开。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_RAW_INTERNAL_H
#define SRC_DB_UVCPP_DB_RAW_INTERNAL_H

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <cstddef>
#include <string>
#include <vector>

#include <db/uvcpp_db_raw.h>

namespace uvcpp {
namespace db_detail {

/// 后端结果对象的**释放/读值**三件套。函数指针是为了让公开头完全不带
/// libpq/sqlite/mysql 的类型 —— 驱动把自己那几个 `PQgetvalue` 之类的调用
/// 包成这一张表塞进来。
struct pg_raw_accessors {
  /// 后端结果对象（`PGresult*`）。为 `nullptr` 表示没有直通的格子。
  void* result = nullptr;
  /// 释放 `result`（`PQclear`）。结果析构时调用一次。
  void (*clear)(void*) = nullptr;
  /// 这一格是不是 NULL（`PQgetisnull`）。
  int (*is_null)(void*, int, int) = nullptr;
  /// 这一格的字节（`PQgetvalue`）。
  const char* (*value)(void*, int, int) = nullptr;
  /// 这一格的字节数（`PQgetlength`）。
  int (*length)(void*, int, int) = nullptr;
};

/// 构造一份原始结果。**只由驱动在取完行之后调用**。
///
/// 用法固定为：
///
///     db_detail::raw_builder b;
///     b.reset(ncols);                       // 之后 set_column 每列一次
///     b.set_column(i, name, type, native, format);
///     b.add_row();                           // 每行一次
///     b.set_owned_cell(...) / b.set_backend_cell(...);   // 每格一次
///     b.set_backend(accessors);              // PG 在 add_row 前后都行
///     out = b.finish();                      // 交出结果；builder 之后可复用
///
/// 顺序不是硬性的（`set_backend_cell` 可以在 `set_backend` 之前），但
/// `add_row()` 之前必须先 `reset()`。
class raw_builder {
 public:
  raw_builder();

  /// 丢掉上一次的结果，按 `columns` 列重新开始。调用之后 `add_row()` 才合法。
  void reset(size_t columns);

  /// 设定第 `column` 列的元信息。同一列重复设定以最后一次为准。
  void set_column(size_t column, const std::string& name, uvcpp_db_type type,
                  unsigned int native_type, uvcpp_db_raw_format format);

  /// 追加一行，返回它的下标。**之后要对这一行的每一格调一次**
  /// `set_owned_cell` 或 `set_backend_cell`。没设过的格子按 NULL 交付。
  size_t add_row();

  /// PostgreSQL 的整块 `PGresult` 形状：不再逐行/逐格登记，直接把行数交给
  /// 后端访问器。只用于没有 BYTEA（需要解码成 owned 字节）的结果；调用前
  /// 必须先 `reset(columns)`、`set_column()` 和 `set_backend()`。这条路径不
  /// 填每格元信息，`value()` / `is_null()` 会从列元信息 + 后端访问器回答。
  void set_backend_rows(size_t rows);

  /// 把 `size` 字节**拷贝**进结果自己的连续缓冲。`data` 为 `nullptr` 且
  /// `is_null` 为假时写空串（与"NULL 和空串是两回事"一致）。
  void set_owned_cell(size_t row, size_t column, const char* data, size_t size,
                      bool is_null, uvcpp_db_type type,
                      unsigned int native_type, uvcpp_db_raw_format format);

  /// 让这一格指进 `accessors.result`。`native_type` / `type` 是这一格的
  /// 逻辑/后端类型（PG 的 OID 对所有行相同，但仍然逐格记，SQLite 那种动态
  /// 类型才公平）。`accessors` 必须已经（或即将）通过 `set_backend` 挂上。
  void set_backend_cell(size_t row, size_t column, uvcpp_db_type type,
                        unsigned int native_type,
                        uvcpp_db_raw_format format);

  /// 把后端结果对象的所有权交给结果。**只能调一次**；析构时它会调
  /// `accessors.clear(accessors.result)`。
  void set_backend(const pg_raw_accessors& accessors);

  /// 交付。返回一份有效结果；本 builder 之后回到"未 reset"的状态。
  uvcpp_db_raw_result finish();

 private:
  raw_builder(const raw_builder&);
  raw_builder& operator=(const raw_builder&);

  uvcpp_db_raw_result out_;
  size_t columns_ = 0;
  size_t rows_ = 0;
  bool reset_done_ = false;
};

/// 一份**有效但零行零列**的结果。失败路径用它 —— 「这次失败了」由返回码
/// 表达，结果本身永远是一个可以安全调用的空对象。
uvcpp_db_raw_result raw_empty_result();

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_RAW_INTERNAL_H

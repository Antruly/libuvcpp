/**
 * @file src/db/uvcpp_db_stream.h
 * @brief 大字段（LOB / BLOB）的**分块**读写：旋钮、回调与错误口径。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 这是 `uvcpp_db_client::query_stream()` / `write_stream()` 的参数类型。为什么
 * 单独一个头：驱动的私有接口（`uvcpp_db_driver.h`）也要用这几个类型，而它
 * **不**该反过来 include 公开的 `uvcpp_db.h`（那会把「客户端」的定义拖进每一份
 * 驱动实现里）。
 *
 * ## 与 `query()` 的区别只有一条：内存
 *
 * `query()` 会把整个结果集**一次**装进 `uvcpp_db_table` —— 一个 32 MiB 的
 * BLOB 就是 32 MiB 的结果集，读两行就是 64 MiB。`query_stream()` 一次只处理
 * `chunk_size` 个字节，内存 ≈ 块大小，与字段长度无关。
 *
 * 这不是「另一套查询语义」：SQL、参数绑定、返回码、`last_error()` 与
 * `query()` 同一条。只是产物从一张表换成一串回调。
 *
 * ## 这一版支持谁
 *
 * 只有 **SQLite** 与 **PostgreSQL**。其余后端（MySQL / ODBC / Oracle）的
 * 流式路径**返回 `UNSUPPORTED`**，绝不静默退化成"整块读出来再切" —— 那样
 * 内存行为与 `query()` 完全一样，而调用方以为自己拿到了流式。
 * MongoDB / Redis 不是 `uvcpp_db_client` 的后端，本模块的流式接口不覆盖它们。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_STREAM_H
#define SRC_DB_UVCPP_DB_STREAM_H

#include <uvcpp/uvcpp_config.h>
#include <uvcpp/uvcpp_export.h>

#if UVCPP_DB_ENABLE

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace uvcpp {

/// `query_stream()` / `write_stream()` 的旋钮。
///
/// C++11 没有指定初始化器，所以写法是「先声明一个对象、再逐字段赋值」
/// （与 `uvcpp_db_batch_options` 同一条）。
struct UVCPP_API uvcpp_db_stream_options {
  /// 单块大小，默认 256 KiB。`0` 也按默认值处理（见客户端里的归一化）。
  ///
  /// 它同时是驱动的**读缓冲/写缓冲**大小：调大只减少回调次数，不会改变总内存
  /// 的量级；调小会让一个 32 MiB 字段多出很多次回调，但峰值内存跟着降。
  std::size_t chunk_size = 256u * 1024u;

  /// SQLite 专用：目标 LOB 所在的表 / 列（`sqlite3_blob_open()` 的前两个
  /// 定位参数）。**SQLite 上两者必填**，否则返回 `BAD_ARG` —— 这是这一版
  /// 在 SQLite 上做到"零整块物化"的代价：
  ///
  ///   * `sqlite3_blob_open()` 要的是 (database, table, column, rowid)，
  ///     而一条任意 SELECT 的**列元数据**只给得出表与列（而且要求库是带
  ///     `SQLITE_ENABLE_COLUMN_METADATA` 编的），给不出 rowid；
  ///   * 如果拿 SQL 自己取 rowid，SQLite 在 `sqlite3_step()` 那一刻就会把
  ///     **被选中的 BLOB 整块**读进结果寄存器（本机实测：32 MiB 的列，
  ///     step 之后 RSS 立刻 +32 MiB）—— 那就不是流式了。
  ///
  /// 所以 SQLite 的约定是：**SQL 只负责定位行**（`SELECT rowid FROM t WHERE …`，
  /// 恰好一行一列），表/列名从这个结构体里取。PostgreSQL 忽略这两个字段
  /// （它的 SQL 直接选出要流的那一列）。
  std::string table;

  /// SQLite 专用：目标列名。见上。
  std::string column;

  /// SQLite 专用：写的时候目标行的 rowid。`-1`（默认）= 由驱动自己取。
  ///
  /// 只有 `INSERT`（含 `INSERT OR REPLACE`）能自己取（`last_insert_rowid()`）。
  /// `UPDATE` 这类语句必须显式给 rowid —— 不给就返回 `BAD_ARG`，**不会**拿
  /// 上一条 INSERT 留下的 rowid 去猜（那会写错行，而且不报错）。
  int64_t rowid = -1;
};

/// 读到数据时调一次。`data` 只在这次回调期间有效（指向驱动的读缓冲），要留
/// 就自己拷。`last == true` 的那一次**之后**不会再有任何回调 —— 它可能和
/// 数据同一次（正常情况下），也可能单独来一次 `(nullptr, 0, true)`（空 LOB /
/// SQL NULL）。
///
/// **回调里不要再用同一个 client 发查询**：PostgreSQL 的应答还没读完，
/// 往里塞第二条语句会把协议流读串（SQLite 上未必当场出错，但也不保证）。
using uvcpp_db_stream_sink =
    std::function<void(const char* data, std::size_t len, bool last)>;

/// 写数据时调一次：往 `buf` 里填最多 `cap` 字节，**返回实际填了几字节**。
/// 返回 `0` 表示源已结束。返回 `> cap` 是用法错误（`BAD_ARG`）。
///
/// 同一个约束：回调里不要再用同一个 client 发查询。
using uvcpp_db_stream_source =
    std::function<std::size_t(char* buf, std::size_t cap)>;

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_STREAM_H

/**
 * @file src/db/uvcpp_db_stream.h
 * @brief 逐行流式查询：结果集不整份进内存，行只在回调期间有效。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 这一版包含**行级**流式查询和**字段级** BLOB 读写：
 *
 * - `query_stream`：结果集逐行交给回调，内存峰值不再随总行数增长；单行里的
 *   大字段仍是完整的 `uvcpp_db_value`。
 * - `read_blob` / `write_blob`：按 `chunk_size` 块读/写一个已经存在的 BLOB，
 *   进程里只保留一个块（SQLite 用 `sqlite3_blob_open()` 的增量 I/O）。
 *
 * 字段级目前只有 SQLite 实现；其他后端返回 `UNSUPPORTED`。
 * 行级 `query_stream` 已覆盖 SQLite / MySQL / PostgreSQL / ODBC。
 *
 * ## 用法
 *
 * ```cpp
 * db.query_stream("SELECT id, name FROM events ORDER BY id", {},
 *                 [](const std::vector<std::string>& cols,
 *                    const uvcpp_db_row& row) {
 *                   // cols 在整次查询期间不变；row 只在下一次回调前有效
 *                   return row[0].to_int64() < 1000;  // false = 提前停止
 *                 });
 * ```
 *
 * 回调返回 `false` 表示**主动停止**：剩余行不再读取，语句在返回前被
 * finalize，函数返回 `OK`，同一条连接可以继续使用。回调抛异常不是预期
 * 用法（本模块不抛异常）；如果发生，异常会穿过驱动边界 —— 调用方应保证
 * 回调不抛。
 *
 * ## 后端
 *
 * 这一阶段只有 SQLite 实现了行级流式；MySQL / PostgreSQL / ODBC 的驱动
 * 默认返回 `UNSUPPORTED`，错误文本会说明原因。没有实现的后端不会假装
 * 返回一个空结果。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_STREAM_H
#define SRC_DB_UVCPP_DB_STREAM_H

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <db/uvcpp_db_table.h>

namespace uvcpp {

/// 字段级 BLOB 读写的分块选项。`chunk_size` 是每次交给 reader / writer 的
/// 最大字节数；实现只在栈/堆上保留一个这样的块。
struct uvcpp_db_blob_options {
  size_t chunk_size = 64 * 1024;
};

/// 读 BLOB 的块回调：返回 false 立即停止（剩余字节不再读），函数返回 OK。
typedef std::function<bool(const void* data, size_t size)>
    uvcpp_db_blob_chunk_writer;

/// 写 BLOB 的块提供者：把至多 `capacity` 字节写进 `buffer`，返回实际字节数；
/// 返回 0 表示数据提前结束（写入不足 total_bytes 会失败，不会补零）。
typedef std::function<size_t(void* buffer, size_t capacity)>
    uvcpp_db_blob_chunk_reader;

/// 行级流式查询的回调。
///
/// `columns` 是整次查询固定的列名表，引用在回调期间有效；`row` 的单元格
/// 按列下标排列，引用只在下一次回调（或 `query_stream()` 返回）之前有效。
/// 回调返回 `false` 立即停止，剩余行不再读取。
typedef std::function<bool(const std::vector<std::string>& columns,
                           const uvcpp_db_row& row)>
    uvcpp_db_row_stream_callback;

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_STREAM_H

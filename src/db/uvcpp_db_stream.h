/**
 * @file src/db/uvcpp_db_stream.h
 * @brief 逐行流式查询：结果集不整份进内存，行只在回调期间有效。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 这一版是**行级**流式：`query()` 先把整个结果集收进 `uvcpp_db_table`，
 * 这里逐行交给回调，内存峰值不再随总行数增长。单行里的大字段仍是完整的
 * `uvcpp_db_value`；按块读 BLOB/TEXT 是后续的 LOB 阶段，不能把这一版
 * 当成“100 MB 单字段也只占两个块”。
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

#include <functional>
#include <string>
#include <vector>

#include <db/uvcpp_db_table.h>

namespace uvcpp {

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

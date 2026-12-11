/**
 * @file src/db/uvcpp_db_rich_types.h
 * @brief 富类型的**共用**解析：带时区的文本 → epoch 微秒，PG 数组文本 → 子值。
 * @author zhuweiye
 * @version 1.0.0
 *
 * **私有头**（与 `uvcpp_db_raw_internal.h` 同一条理由）：这些函数是驱动之间
 * 共用的实现细节，不是公开面。
 *
 * ## 为什么解析放在本层
 *
 * 四个后端拿到的都是**文本**：PG 的 `timestamptz` 文本形如
 * `2026-10-10 12:34:56.123456+08`，Oracle/ODBC 的字符串通道也是同一种形状。
 * 如果每个驱动各写一份"``±HH`` 怎么读、小数秒几位"，四处一定漂 —— 而这里的
 * 产物（epoch 微秒 + 偏移分钟）会被测试逐条钉住。所以只写一份。
 *
 * 时区换算**不查时区表**：文本里已经带着偏移，按"当地钟面时间 - 偏移"就是
 * UTC。这是一次算术，不是一次查表 —— 所以 `DECIMAL` / `timestamptz` 的精度
 * 不会因为本库没有 tzdata 而打折。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_RICH_TYPES_H
#define SRC_DB_UVCPP_DB_RICH_TYPES_H

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <cstdint>
#include <string>
#include <vector>

#include <db/uvcpp_db_value.h>

namespace uvcpp {
namespace db_detail {

/// 带时区时间文本 → (epoch 微秒, 偏移分钟, 规范文本)。
///
/// 接受的形状（前后空白丢掉）：
///
///     YYYY-MM-DD HH:MM:SS[.ffffff]±HH[:MM]
///     YYYY-MM-DD HH:MM:SS[.ffffff]±HHMM
///     YYYY-MM-DDTHH:MM:SS[.ffffff]±HH[:MM]
///
/// 也接受 `Z`（= +00）。小数秒按微秒截断/补零到 6 位；`+08` 与 `+08:00` 等价。
/// 偏移必须是**显式**的 —— 没有偏移的文本返回 false（那是 `DATETIME`，不是
/// `TIMESTAMP_TZ`；把无偏移的文本猜成 UTC 会让"本地时间"静默变 8 小时）。
///
/// 规范文本固定成 `"YYYY-MM-DD HH:MM:SS[.ffffff]+HH:MM"`：小数秒为 0 时省略，
/// 与 PG 的文本形态一致（`+08:00` 写成 `+08`，与 PG 一样）。
bool parse_timestamp_tz(const std::string& text, int64_t* epoch_us,
                        int* offset_minutes, std::string* canonical);

/// PostgreSQL **一维**整型数组文本 → 子值列表。`{1,2,NULL,4}` 这种形状。
///
/// 只认整型元素：`int2[]` / `int4[]` / `int8[]` 与 `bigint` 变体都是它。
/// 元素是 `NULL`（大小写不敏感）时给 `uvcpp_db_value()`。带引号的元素、空数组
/// `{}`、以及任何本函数认不出的形状都返回 **false** —— 调用方据此退回"原始
/// 文本"，而不是猜一个半对的结果。
bool parse_pg_int_array(const std::string& text,
                        std::vector<uvcpp_db_value>* out);

/// 解析成功时把 `epoch_us` 拆成规范文本（`parse_timestamp_tz` 的收尾步骤，
/// 单独暴露给调用方拼自己的形态时用）。
std::string format_timestamp_tz(int64_t epoch_us, int offset_minutes);

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_RICH_TYPES_H

/**
 * @file src/db/uvcpp_db_call.h
 * @brief `call()` 的产物：OUT 参数 + 结果集 + 影响行数。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 单独一份头，而不是塞进 `uvcpp_db.h`：驱动的虚接口（`uvcpp_db_driver.h`）也要
 * 认识这个类型，而 `uvcpp_db.h` 是**上层门面**、它反过来包含驱动头 —— 把结构体
 * 留在 `uvcpp_db.h` 里会让驱动那一层拿到一个未声明的名字。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_CALL_H
#define SRC_DB_UVCPP_DB_CALL_H

#include <uvcpp/uvcpp_config.h>
#include <uvcpp/uvcpp_export.h>

#if UVCPP_DB_ENABLE

#include <cstdint>
#include <vector>

#include <db/uvcpp_db_table.h>
#include <db/uvcpp_db_value.h>

namespace uvcpp {

/// `call()` 的产物：OUT 参数 + 过程自己 `SELECT` 出来的结果集 + 影响行数。
///
/// 三样东西分开装，是因为它们来自三个不同的地方，混在一起就只能靠"第几个"猜：
///
///  * `out_values`：**OUT 参数**，按过程声明里的次序，个数等于 `call()` 的
///    `out_count`；
///  * `result_sets`：过程内部 `SELECT` 出来的**结果集**，按产生次序。一个过程
///    里 `SELECT` 几次就有几张表（MySQL / ODBC 能逐条收；见 `call()` 的注释）；
///  * `affected`：影响行数，后端报不出时是 -1（与 `execute()` 同一个口径）。
///
/// 类型只走最小公倍数 —— 见 `uvcpp_db_client::call()` 的「类型」一节。
struct UVCPP_API uvcpp_db_call_result {
  std::vector<uvcpp_db_value> out_values;
  std::vector<uvcpp_db_table> result_sets;
  int64_t affected = -1;
};

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
#endif  // SRC_DB_UVCPP_DB_CALL_H

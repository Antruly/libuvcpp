/**
 * @file src/db/uvcpp_db_value.cpp
 * @brief `uvcpp_db_value` 的实现：类型转换、日期时间解析与格式化。
 * @author zhuweiye
 * @version 1.0.0
 */

#include "db/uvcpp_db_value.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace uvcpp {

namespace {

/// double → 文本，**最短且能原样读回**的那种写法。
///
/// `%.17g` 总是能读回，但 0.1 会写成 "0.10000000000000001"；`%g`（6 位有效）读
/// 不回来。做法是先按 15 位有效试，读回来 bit 级相等就收工，否则用 17 位兜底
/// —— IEEE754 双精度用 17 位十进制数一定能唯一还原。
std::string double_to_text(double v) {
  char buf[40];
  uvcpp_snprintf(buf, sizeof(buf), "%.15g", v);
  if (std::strtod(buf, nullptr) != v) {
    uvcpp_snprintf(buf, sizeof(buf), "%.17g", v);
  }
  return std::string(buf);
}

bool parse_time_text(const char* s, std::tm* out) {
  if (!s) return false;
  std::istringstream ss(s);
  ss >> std::get_time(out, "%Y-%m-%d %H:%M:%S");
  if (!ss.fail()) return true;
  ss.clear();
  ss.str(s);
  ss >> std::get_time(out, "%Y-%m-%d");
  return !ss.fail();
}

}  // namespace

uvcpp_db_value uvcpp_db_value::blob(const void* data, size_t size) {
  uvcpp_db_value v;
  if (!data || size == 0) {
    // 空 blob 是有意义的值（与 NULL 不同）：长度 0 的字节串。
    v.set_blob(std::string());
    return v;
  }
  v.set_blob(std::string(static_cast<const char*>(data), size));
  return v;
}

uvcpp_db_value uvcpp_db_value::blob(const std::string& bytes) {
  uvcpp_db_value v;
  v.set_blob(bytes);
  return v;
}

uvcpp_db_value uvcpp_db_value::date(const std::string& text) {
  uvcpp_db_value v;
  v.set_date(text);
  return v;
}

uvcpp_db_value uvcpp_db_value::time(const std::string& text) {
  uvcpp_db_value v;
  v.set_time(text);
  return v;
}

uvcpp_db_value uvcpp_db_value::datetime(const std::string& text) {
  uvcpp_db_value v;
  v.set_datetime(text);
  return v;
}

uvcpp_db_value uvcpp_db_value::decimal(const std::string& text, int precision,
                                       int scale) {
  uvcpp_db_value v;
  v.set_decimal(text, precision, scale);
  return v;
}

uvcpp_db_value uvcpp_db_value::timestamp_tz(int64_t epoch_us,
                                            int offset_minutes,
                                            const std::string& text) {
  uvcpp_db_value v;
  v.set_timestamp_tz(epoch_us, offset_minutes, text);
  return v;
}

uvcpp_db_value uvcpp_db_value::json(const std::string& text) {
  uvcpp_db_value v;
  v.set_json(text);
  return v;
}

uvcpp_db_value uvcpp_db_value::array(std::vector<uvcpp_db_value> items) {
  uvcpp_db_value v;
  v.set_array(std::move(items));
  return v;
}

const std::vector<uvcpp_db_value>& uvcpp_db_value::array_items() const {
  // 不是 ARRAY（或空数组）时给同一枚静态空列表：调用方可以安全地绑引用。
  static const std::vector<uvcpp_db_value> kEmpty;
  if (type_ != uvcpp_db_type::ARRAY || !array_) return kEmpty;
  return *array_;
}

const char* uvcpp_db_value::type_name() const {
  switch (type_) {
    case uvcpp_db_type::NIL: return "nil";
    case uvcpp_db_type::INT64: return "int64";
    case uvcpp_db_type::UINT64: return "uint64";
    case uvcpp_db_type::DOUBLE: return "double";
    case uvcpp_db_type::BOOL: return "bool";
    case uvcpp_db_type::TEXT: return "text";
    case uvcpp_db_type::BLOB: return "blob";
    case uvcpp_db_type::DATE: return "date";
    case uvcpp_db_type::TIME: return "time";
    case uvcpp_db_type::DATETIME: return "datetime";
    case uvcpp_db_type::DECIMAL: return "decimal";
    case uvcpp_db_type::TIMESTAMP_TZ: return "timestamp_tz";
    case uvcpp_db_type::JSON: return "json";
    case uvcpp_db_type::ARRAY: return "array";
  }
  return "unknown";
}

std::string uvcpp_db_value::to_text() const {
  switch (type_) {
    case uvcpp_db_type::NIL:
      return std::string();
    case uvcpp_db_type::INT64:
      return std::to_string(int_);
    case uvcpp_db_type::UINT64:
      return std::to_string(uint_);
    case uvcpp_db_type::DOUBLE:
      return double_to_text(double_);
    case uvcpp_db_type::BOOL:
      return bool_ ? "true" : "false";
    case uvcpp_db_type::TEXT:
    case uvcpp_db_type::BLOB:
    case uvcpp_db_type::DATE:
    case uvcpp_db_type::TIME:
    case uvcpp_db_type::DATETIME:
    case uvcpp_db_type::DECIMAL:
    case uvcpp_db_type::TIMESTAMP_TZ:
    case uvcpp_db_type::JSON:
      return text_;
    case uvcpp_db_type::ARRAY:
      // 数组本体的规范文本（PG 的 `{1,2,3}` 形态）在 `text_` 里；如果只由
      // 子值拼出来（没有原文），就按同一形状拼一份，免得交出一个空串。
      return text_.empty() ? array_text_() : text_;
  }
  return std::string();
}

/// 没有原始文本时，按 PostgreSQL 的数组输出形态拼一份：`{1,2,3}`、
/// 文本元素加双引号。只用于"调用方自己用 `array()` 造出来的值"。
std::string uvcpp_db_value::array_text_() const {
  std::string out = "{";
  const std::vector<uvcpp_db_value>& items = array_items();
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) out.push_back(',');
    const uvcpp_db_value& v = items[i];
    if (v.is_null()) {
      out.append("NULL");
      continue;
    }
    const bool numeric = v.type() == uvcpp_db_type::INT64 ||
                         v.type() == uvcpp_db_type::UINT64 ||
                         v.type() == uvcpp_db_type::DOUBLE ||
                         v.type() == uvcpp_db_type::DECIMAL;
    if (numeric) {
      out.append(v.to_text());
      continue;
    }
    // 文本元素要转义：双引号与反斜杠前面加反斜杠。
    out.push_back('"');
    const std::string text = v.to_text();
    for (size_t k = 0; k < text.size(); ++k) {
      if (text[k] == '"' || text[k] == '\\') out.push_back('\\');
      out.push_back(text[k]);
    }
    out.push_back('"');
  }
  out.push_back('}');
  return out;
}

int64_t uvcpp_db_value::to_int64() const {
  switch (type_) {
    case uvcpp_db_type::NIL: return 0;
    case uvcpp_db_type::INT64: return int_;
    case uvcpp_db_type::UINT64: return static_cast<int64_t>(uint_);
    case uvcpp_db_type::DOUBLE: return static_cast<int64_t>(double_);
    case uvcpp_db_type::BOOL: return bool_ ? 1 : 0;
    default:
      // 文本型：能解析就解析，不能就 0（不抛）。用 strtoll 而不是 stoll ——
      // 后者对 "12abc" 返回 12 但对 "abc" 抛异常。
      return std::strtoll(text_.c_str(), nullptr, 10);
  }
}

uint64_t uvcpp_db_value::to_uint64() const {
  switch (type_) {
    case uvcpp_db_type::NIL: return 0;
    case uvcpp_db_type::INT64:
      return int_ < 0 ? 0 : static_cast<uint64_t>(int_);
    case uvcpp_db_type::UINT64: return uint_;
    case uvcpp_db_type::DOUBLE:
      return double_ < 0 ? 0 : static_cast<uint64_t>(double_);
    case uvcpp_db_type::BOOL: return bool_ ? 1 : 0;
    default:
      return std::strtoull(text_.c_str(), nullptr, 10);
  }
}

double uvcpp_db_value::to_double() const {
  switch (type_) {
    case uvcpp_db_type::NIL: return 0.0;
    case uvcpp_db_type::INT64: return static_cast<double>(int_);
    case uvcpp_db_type::UINT64: return static_cast<double>(uint_);
    case uvcpp_db_type::DOUBLE: return double_;
    case uvcpp_db_type::BOOL: return bool_ ? 1.0 : 0.0;
    default:
      // 文本与 DECIMAL 都按文本解析：`strtod` 对长小数会丢精度，而 DECIMAL
      // 的精确值在 `bytes()` 里 —— 这里是给"只要一个数"的调用方的退路。
      return std::strtod(text_.c_str(), nullptr);
  }
}

bool uvcpp_db_value::to_bool() const {
  switch (type_) {
    case uvcpp_db_type::NIL: return false;
    case uvcpp_db_type::INT64: return int_ != 0;
    case uvcpp_db_type::UINT64: return uint_ != 0;
    case uvcpp_db_type::DOUBLE: return double_ != 0.0;
    case uvcpp_db_type::BOOL: return bool_;
    default: {
      std::string s = text_;
      std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      return s == "true" || s == "1" || s == "t" || s == "y" || s == "yes";
    }
  }
}

std::time_t uvcpp_db_value::to_time_t() const {
  if (type_ == uvcpp_db_type::NIL) return 0;
  if (type_ == uvcpp_db_type::INT64) return static_cast<std::time_t>(int_);
  if (type_ == uvcpp_db_type::TIMESTAMP_TZ) {
    // 存的就是绝对时刻（epoch µs），不经过本地时区 —— 这正是带时区的时间
    // 与 `DATETIME` 的区别。
    return static_cast<std::time_t>(timestamp_us_ / 1000000);
  }
  std::tm tm = {};
  if (!parse_time_text(text_.c_str(), &tm)) return 0;
  tm.tm_isdst = -1;  // 让 mktime 自己判断夏令时
  return std::mktime(&tm);
}

bool uvcpp_db_value::operator==(const uvcpp_db_value& other) const {
  if (type_ != other.type_) return false;
  switch (type_) {
    case uvcpp_db_type::NIL: return true;
    case uvcpp_db_type::INT64: return int_ == other.int_;
    case uvcpp_db_type::UINT64: return uint_ == other.uint_;
    case uvcpp_db_type::DOUBLE: return double_ == other.double_;
    case uvcpp_db_type::BOOL: return bool_ == other.bool_;
    case uvcpp_db_type::DECIMAL:
      // 精度是**值的一部分**：`1.50` 与 `1.5` 在定点语义下不是同一个声明。
      return text_ == other.text_ &&
             decimal_precision_ == other.decimal_precision_ &&
             decimal_scale_ == other.decimal_scale_;
    case uvcpp_db_type::TIMESTAMP_TZ:
      // 绝对时刻相同就算相同；文本形态可由后端不同（`+00` / `.000000+00`），
      // 那是格式而不是值。
      return timestamp_us_ == other.timestamp_us_ &&
             tz_offset_minutes_ == other.tz_offset_minutes_;
    case uvcpp_db_type::ARRAY: {
      const std::vector<uvcpp_db_value>& a = array_items();
      const std::vector<uvcpp_db_value>& b = other.array_items();
      return a == b;
    }
    default: return text_ == other.text_;
  }
}

void uvcpp_db_value::set_null() {
  type_ = uvcpp_db_type::NIL;
  int_ = 0;
  uint_ = 0;
  double_ = 0.0;
  bool_ = false;
  text_.clear();
  decimal_precision_ = -1;
  decimal_scale_ = -1;
  timestamp_us_ = 0;
  tz_offset_minutes_ = 0;
  array_.reset();
  native_type_name_.clear();
}

void uvcpp_db_value::set_bool(bool v) {
  set_null();
  type_ = uvcpp_db_type::BOOL;
  bool_ = v;
}

void uvcpp_db_value::set_int64(int64_t v) {
  set_null();
  type_ = uvcpp_db_type::INT64;
  int_ = v;
}

void uvcpp_db_value::set_uint64(uint64_t v) {
  set_null();
  type_ = uvcpp_db_type::UINT64;
  uint_ = v;
}

void uvcpp_db_value::set_double(double v) {
  set_null();
  type_ = uvcpp_db_type::DOUBLE;
  double_ = v;
}

void uvcpp_db_value::set_text(std::string v) {
  set_null();
  type_ = uvcpp_db_type::TEXT;
  text_ = std::move(v);
}

void uvcpp_db_value::set_blob(std::string bytes) {
  set_null();
  type_ = uvcpp_db_type::BLOB;
  text_ = std::move(bytes);
}

void uvcpp_db_value::set_date(std::string text) {
  set_null();
  type_ = uvcpp_db_type::DATE;
  text_ = std::move(text);
}

void uvcpp_db_value::set_time(std::string text) {
  set_null();
  type_ = uvcpp_db_type::TIME;
  text_ = std::move(text);
}

void uvcpp_db_value::set_datetime(std::string text) {
  set_null();
  type_ = uvcpp_db_type::DATETIME;
  text_ = std::move(text);
}

void uvcpp_db_value::set_decimal(std::string text, int precision, int scale) {
  set_null();
  type_ = uvcpp_db_type::DECIMAL;
  text_ = std::move(text);
  decimal_precision_ = precision;
  decimal_scale_ = scale;
}

void uvcpp_db_value::set_timestamp_tz(int64_t epoch_us, int offset_minutes,
                                      std::string text) {
  set_null();
  type_ = uvcpp_db_type::TIMESTAMP_TZ;
  text_ = std::move(text);
  timestamp_us_ = epoch_us;
  tz_offset_minutes_ = offset_minutes;
}

void uvcpp_db_value::set_json(std::string text) {
  set_null();
  type_ = uvcpp_db_type::JSON;
  text_ = std::move(text);
}

void uvcpp_db_value::set_array(std::vector<uvcpp_db_value> items) {
  set_null();
  type_ = uvcpp_db_type::ARRAY;
  std::shared_ptr<array_type> owned(new array_type(std::move(items)));
  array_ = owned;
}

}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE

/**
 * @file src/db/uvcpp_db_rich_types.cpp
 * @brief 富类型解析的实现。见头文件里的形状说明。
 * @author zhuweiye
 * @version 1.0.0
 */

#include "db/uvcpp_db_rich_types.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace uvcpp {
namespace db_detail {

namespace {

bool is_digit(char c) { return c >= '0' && c <= '9'; }

/// 读连续 `n` 位十进制数。位数不足 / 不是数字返回 false，**不越界读**。
bool read_digits(const std::string& s, size_t* pos, size_t n, int* out) {
  if (*pos + n > s.size()) return false;
  int v = 0;
  for (size_t i = 0; i < n; ++i) {
    const char c = s[*pos + i];
    if (!is_digit(c)) return false;
    v = v * 10 + (c - '0');
  }
  *pos += n;
  *out = v;
  return true;
}

/// 公历日期 → 1970-01-01 起的天数。Howard Hinnant 的 `days_from_civil`：
/// 不需要查表、也不受 `<chrono>` 的版本影响（C++11 的 `std::chrono` 没有日历）。
int64_t days_from_civil(int y, int m, int d) {
  y -= m <= 2 ? 1 : 0;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy =
      static_cast<unsigned>((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

/// 天偏移 → (年, 月, 日)。`civil_from_days`，与上面互逆。
void civil_from_days(int64_t z, int* y, int* m, int* d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t yr = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned dd = doy - (153 * mp + 2) / 5 + 1;
  const unsigned mm = mp + (mp < 10 ? 3 : -9);
  *y = static_cast<int>(yr + (mm <= 2 ? 1 : 0));
  *m = static_cast<int>(mm);
  *d = static_cast<int>(dd);
}

}  // namespace

std::string format_timestamp_tz(int64_t epoch_us, int offset_minutes) {
  // 先加偏移得到"当地钟面时间"，再按日/时分秒拆 —— 这样日期与时分秒与后端
  // 报的文本逐字一致（偏移跨日时也对）。
  int64_t local_us = epoch_us + static_cast<int64_t>(offset_minutes) * 60 * 1000000;
  int64_t secs = local_us / 1000000;
  int64_t micros = local_us % 1000000;
  if (micros < 0) {  // 负时刻（1970 之前）的取整方向
    micros += 1000000;
    --secs;
  }
  int64_t days = secs / 86400;
  int64_t sod = secs % 86400;
  if (sod < 0) {
    sod += 86400;
    --days;
  }
  int y = 0, mo = 0, d = 0;
  civil_from_days(days, &y, &mo, &d);
  const int hh = static_cast<int>(sod / 3600);
  const int mi = static_cast<int>((sod % 3600) / 60);
  const int ss = static_cast<int>(sod % 60);

  char buf[64];
  if (micros != 0) {
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%06d",
                  y, mo, d, hh, mi, ss, static_cast<int>(micros));
  } else {
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  y, mo, d, hh, mi, ss);
  }
  std::string out(buf);

  const int off = offset_minutes;
  const char sign = off < 0 ? '-' : '+';
  const int abs_min = off < 0 ? -off : off;
  std::snprintf(buf, sizeof(buf), "%c%02d:%02d", sign, abs_min / 60, abs_min % 60);
  out.append(buf);
  return out;
}

bool parse_timestamp_tz(const std::string& text, int64_t* epoch_us,
                        int* offset_minutes, std::string* canonical) {
  // 允许前后空白（Oracle 的 SQL*Plus 风格填充、某些驱动的定长输出）。
  size_t begin = 0, end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t')) --end;
  const std::string s = text.substr(begin, end - begin);
  if (s.size() < 20) return false;  // 最短：YYYY-MM-DD HH:MM:SS+HH

  size_t pos = 0;
  int year = 0, month = 0, day = 0;
  int hour = 0, minute = 0, second = 0;
  if (!read_digits(s, &pos, 4, &year)) return false;
  if (pos >= s.size() || s[pos] != '-') return false;
  ++pos;
  if (!read_digits(s, &pos, 2, &month)) return false;
  if (pos >= s.size() || s[pos] != '-') return false;
  ++pos;
  if (!read_digits(s, &pos, 2, &day)) return false;
  if (pos >= s.size() || (s[pos] != ' ' && s[pos] != 'T')) return false;
  ++pos;
  if (!read_digits(s, &pos, 2, &hour)) return false;
  if (pos >= s.size() || s[pos] != ':') return false;
  ++pos;
  if (!read_digits(s, &pos, 2, &minute)) return false;
  if (pos >= s.size() || s[pos] != ':') return false;
  ++pos;
  if (!read_digits(s, &pos, 2, &second)) return false;
  if (month < 1 || month > 12 || day < 1 || day > 31) return false;
  if (hour > 23 || minute > 59 || second > 59) return false;

  // 小数秒：补/截到 6 位（微秒）。
  int64_t micros = 0;
  if (pos < s.size() && s[pos] == '.') {
    ++pos;
    size_t digits = 0;
    while (pos < s.size() && is_digit(s[pos])) {
      if (digits < 6) micros = micros * 10 + (s[pos] - '0');
      ++digits;
      ++pos;
    }
    if (digits == 0) return false;
    while (digits < 6) {
      micros *= 10;
      ++digits;
    }
  }

  // 偏移：**必须有**。
  int off_min = 0;
  if (pos >= s.size()) return false;
  if (s[pos] == 'Z' || s[pos] == 'z') {
    ++pos;
    off_min = 0;
  } else if (s[pos] == '+' || s[pos] == '-') {
    const int sign = s[pos] == '-' ? -1 : 1;
    ++pos;
    int oh = 0, om = 0;
    if (!read_digits(s, &pos, 2, &oh)) return false;
    if (pos < s.size() && s[pos] == ':') ++pos;
    if (pos < s.size() && is_digit(s[pos])) {
      if (!read_digits(s, &pos, 2, &om)) return false;
    }
    off_min = sign * (oh * 60 + om);
  } else {
    return false;
  }
  if (pos != s.size()) return false;  // 尾部多出字符：不猜

  int64_t secs = days_from_civil(year, month, day) * 86400 +
                 static_cast<int64_t>(hour) * 3600 +
                 static_cast<int64_t>(minute) * 60 + second;
  // 当地钟面时间减去偏移 = UTC 绝对时刻。
  const int64_t absolute_secs = secs - static_cast<int64_t>(off_min) * 60;
  const int64_t absolute_us = absolute_secs * 1000000 + micros;

  if (epoch_us) *epoch_us = absolute_us;
  if (offset_minutes) *offset_minutes = off_min;
  if (canonical) *canonical = format_timestamp_tz(absolute_us, off_min);
  return true;
}

bool parse_pg_int_array(const std::string& text,
                        std::vector<uvcpp_db_value>* out) {
  if (out == nullptr) return false;
  out->clear();
  if (text.size() < 2 || text[0] != '{' || text[text.size() - 1] != '}') {
    return false;
  }
  // 只有一维：里面不能再出现 `{` / `}`。带引号的元素直接判否（本函数只认
  // 整型；文本数组留给原始文本）。
  const std::string body = text.substr(1, text.size() - 2);
  if (body.find_first_of("{}") != std::string::npos) return false;
  if (body.empty()) return true;  // 空数组

  size_t pos = 0;
  for (;;) {
    const size_t comma = body.find(',', pos);
    const size_t stop = comma == std::string::npos ? body.size() : comma;
    std::string item = body.substr(pos, stop - pos);
    // 去空白
    size_t b = 0, e = item.size();
    while (b < e && (item[b] == ' ' || item[b] == '\t')) ++b;
    while (e > b && (item[e - 1] == ' ' || item[e - 1] == '\t')) --e;
    item = item.substr(b, e - b);

    if (item.size() >= 2 && (item[0] == '"' || item[0] == '\'')) return false;
    if (item == "NULL" || item == "null" || item == "Null") {
      out->push_back(uvcpp_db_value());
    } else {
      if (item.empty()) return false;
      char* end = nullptr;
      errno = 0;
      const long long v = std::strtoll(item.c_str(), &end, 10);
      // 整个元素必须是数字：`1x`、`1.5` 都判否（一维**整型**数组）。
      if (errno != 0 || end == nullptr || *end != '\0') return false;
      out->push_back(uvcpp_db_value(static_cast<int64_t>(v)));
    }

    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return true;
}

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE

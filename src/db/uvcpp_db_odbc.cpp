/**
 * @file src/db/uvcpp_db_odbc.cpp
 * @brief ODBC 后端：一份驱动，覆盖所有提供 ODBC 驱动的数据源。
 * @author zhuweiye
 * @version 1.0.0
 *
 * ## 为什么接 SQL Server 这件事落在 ODBC 上
 *
 * 微软**没有**给 SQL Server 一个可以链接的 C 客户端库 —— 它给的就是 ODBC 驱动
 * （`msodbcsql18`，Windows 上随系统或单独安装）。所以"接 SQL Server"在 C 层
 * 就是"接 ODBC"，不存在第二个选择。
 *
 * 而既然路口是通用的，这个后端就**按通用写**：能连 SQL Server，也能连任何装得出
 * ODBC 驱动的数据源（Oracle、DB2、达梦……）。全文件没有一处 `if (是 SQL Server)`。
 * 唯一带"默认值"色彩的是连接串里那个驱动名（见 `build_connection_string`），
 * 而它只是**默认**，`?Driver=` 一写就换掉。
 *
 * ## 坑一：`SQLWCHAR` 的宽度不是固定的
 *
 * 微软的 ODBC 头里 `SQLWCHAR` 是 `unsigned short`（2 字节，UTF-16）。unixODBC
 * **默认也是 2 字节**（`sqltypes.h` 里 `typedef unsigned short WCHAR`），但它的
 * `typedef` 被 `#ifdef SQL_WCHART_CONVERT` 夹着，而那个宏是**使用方**在
 * `#include <sql.h>` 之前定义的（头里的原话："if this is set, then use a 4 byte
 * unicode definition, instead of the 2 byte definition that MS use"）。定义了就
 * 变 `wchar_t`（Linux 上 4 字节，UTF-32）。
 *
 * 本仓自己在**非 MSVC 的 Windows**（mingw）上把它打开，且只在那里 —— 不是为了改宽度
 * （那里 `wchar_t` 也是 2 字节），是因为不打开就编不过：unixODBC 补出来的 `WCHAR` 与
 * `winnt.h` 的 `typedef wchar_t WCHAR` 是硬冲突。证据与理由在 `uvcpp_db_odbc_api.h`。
 *
 * 所以宽度既不能按平台假设，也不能按驱动管理器假设 —— 它是**编译这份代码的人**
 * 定的。按 2 字节算字符偏移、实际是 4 字节时，每个字符的后半截会被当成下一个
 * 字符的开头，中文表名第一个字就错，而且是**静默**错。
 *
 * 下面不假设宽度：转换按 `sizeof(SQLWCHAR)` 分支，2 字节走 UTF-16、4 字节走
 * UTF-32。判据取**编译期的 `sizeof`**，不是平台宏 —— 平台宏会漏掉"Linux 上装了
 * 微软驱动管理器"这种组合，而那正是 CI 与开发机常见的样子。
 *
 * 宽度定了之后，还有第二件要记的事：**长度指示器的单位是字节**（见坑四）。
 *
 * ## 坑二：文本参数不能用 ANSI 形态送
 *
 * 文本参数一律绑 `SQL_C_WCHAR`，不绑 `SQL_C_CHAR`。绑 `SQL_C_CHAR` 时驱动按
 * **连接的 ANSI 代码页**解释那串字节，而本库内部是 UTF-8：在中文 Windows
 * （CP936）上恰好能蒙对，在英文系统（CP1252）上中文条件就变成乱码去匹配，
 * 结果不是报错而是**查不到** —— 比报错难查得多。
 *
 * ## 坑三：不绑定列，逐格 `SQLGetData`
 *
 * `SQLBindCol` 要求给每一列一个**定长**缓冲，而定长这个数本身就是要猜的：猜小了
 * 长文本被静默截断，猜大了每行都白占内存。这里改用 `SQLGetData` 的分块循环，
 * 两头都不猜。代价是每格多一次函数调用 —— 对报表与表浏览这类用途完全划算。
 *
 * ## 坑四：`SQL_C_WCHAR` 的长度指示器是**字节**
 *
 * `SQLBindParameter` 的第 5 个参数（ColumnSize）在 `SQL_C_WCHAR` 下按**字符**数
 * 给，而第 8 个（BufferLength）与长度指示器按**字节**数给。单位不一致，而且按字符
 * 给指示器时**不报错**：驱动从缓冲里只搬 `n` 个字节，于是 `n` 个字符存进去变成
 * `floor(n/2)` 个 —— "张三" 变 "张"，纯 ASCII 就是砍一半。实测矩阵里，"2 字节单元 +
 * 字节长度" 存回 'abcdef'/'张三' 完好，"2 字节单元 + 字符长度" 复现出 'abc'/'张'，
 * 与本模块当时的症状一致。
 *
 * ## 坑五：绑定缓冲必须是**每个参数一份**
 *
 * `SQLBindParameter` 只记指针 —— 缓冲、`StrLen_or_IndPtr` 都是。执行发生在**所有**
 * 参数都绑完之后，所以拿几个成员变量在循环里反复赋值，等于让每个参数都指向最后一
 * 轮写进去的那份数据；`(?, ?, ?, ?)` 逐行绑 (1,2,'t0','uu0')、(11,12,'t1','uu1')、
 * (21,22,'t2','uu2')，实测库里进去的是 (2,2,'t','u')、(12,12,'t','u')、(22,22,'t','u')
 * —— 四个参数全成了最后一个的值，**一个错都不报**。绑定存储因此是
 * `std::vector<bound_param>`，下标一一对应，且**先 `resize` 再绑**。
 */

#include <db/uvcpp_db_driver.h>

#if UVCPP_DB_ENABLE && UVCPP_DB_ODBC_ENABLE

// ODBC 头（以及"要哪些符号"的那份清单）都在这里：清单与结构体各用一半。
#include "db/uvcpp_db_odbc_api.h"
#include "db/uvcpp_db_rich_types.h"

#if UVCPP_DB_RUNTIME_LOAD
#include "db/uvcpp_db_runtime_load.h"
#endif

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace uvcpp {
namespace db_detail {

// ---------------------------------------------------------------------------
// 那 24 个符号从哪来 —— 与前两个后端同一个形状，理由（`DT_NEEDED` 是加载期解析的、
// 链接器兜底在这条路上不存在）详见 `uvcpp_db_mysql.cpp` 同一处。
//
// ODBC 这一份比 MySQL/PG 多一层意思：链上的是**驱动管理器**。Linux 与 macOS 上它是
// 一个普通包（unixODBC），没装的机器会因为一条 `DT_NEEDED libodbc.so.2` **连
// `libuvcpp.so` 都加载不了**，哪怕程序一行 db 代码都不碰 —— 与 libmysqlclient/libpq
// 一模一样的形状。Windows 上 `odbc32.dll` 属于操作系统（和 `ws2_32` 同类），链接它
// 没有这个代价，所以这条开关主要在 Linux/macOS 的包上有意义。
// ---------------------------------------------------------------------------
#if UVCPP_DB_RUNTIME_LOAD

namespace {

/// 候选名。带版本号的 soname 在前：`libodbc.so` 那个符号链接属于 `-dev` 包，
/// 只装了 `unixodbc` 的机器上没有它。Windows 与 macOS 侧没有 soname 这一套，
/// 用各自的惯例名（`odbc32.dll` / `libodbc.2.dylib`）。
///
/// **iODBC 不在候选名里**：它是另一个驱动管理器实现，符号名相同但行为没有在本仓
/// 量过 —— 想用它就显式指路（`UVCPP_DB_ODBC_LIBRARY`），别让"打开成功"掩盖
/// "换了一个没量过的实现"。
const char* const kDriverManagerNames[] = {
#if defined(_WIN32)
    "odbc32.dll",
    nullptr
#elif defined(__APPLE__)
    "libodbc.2.dylib",
    "libodbc.dylib",
    nullptr
#else
    "libodbc.so.2",
    "libodbc.so",
    nullptr
#endif
};

/// 逐个取符号，缺一个就整张表作废（理由见 MySQL 那边）。
bool bind_manager_api(void* handle, odbc_api* t, const char** missing) {
#define UVCPP_DB_ODBC_BIND(name)                   \
  t->name = reinterpret_cast<decltype(t->name)>(   \
      uvcpp_db_lookup_symbol(handle, #name));      \
  if (t->name == nullptr) {                        \
    *missing = #name;                              \
    return false;                                  \
  }
  UVCPP_DB_ODBC_SYMBOLS(UVCPP_DB_ODBC_BIND)
#undef UVCPP_DB_ODBC_BIND
  return true;
}

struct api_state {
  odbc_api table;
  bool ok;
  std::string loaded_name;
  std::string error;
};

api_state load_manager_api() {
  api_state st = {odbc_api(), false, std::string(), std::string()};

  std::string tried;
  void* handle = uvcpp_db_open_client_library(kDriverManagerNames,
                                              "UVCPP_DB_ODBC_LIBRARY", &tried,
                                              &st.loaded_name);
  if (handle == nullptr) {
    st.error =
        "加载 ODBC 驱动管理器失败，试过这些名字都没打开：" + tried +
        "。装一份驱动管理器（Debian/Ubuntu 上是 unixodbc，RHEL 系是 unixODBC，"
        "macOS 上是 Homebrew 的 unixodbc），或者把环境变量 UVCPP_DB_ODBC_LIBRARY "
        "指到它的完整路径。只用别的后端时不用管这一条。注意这是**管理器**那一层："
        "管理器在、某个数据源的驱动没装，是 open() 时才会知道的事（那时的报错"
        "原文来自管理器）。";
    return st;
  }

  const char* missing = nullptr;
  if (!bind_manager_api(handle, &st.table, &missing)) {
    st.error = "ODBC 驱动管理器 " + st.loaded_name + " 里缺少符号 " + missing +
               " —— 版本太旧或不是一套完整的 ODBC 驱动管理器。";
    return st;
  }
  st.ok = true;
  return st;
}

api_state& manager_api_state() {
  // 第一次真要用 ODBC 时才加载，不是加载这份库的时候。理由同 MySQL 那边。
  static api_state st = load_manager_api();
  return st;
}

}  // namespace

const odbc_api& uvcpp_db_odbc_api() { return manager_api_state().table; }

const std::string& uvcpp_db_odbc_load_error() {
  return manager_api_state().error;
}

#else  // 直接链接

namespace {

#define UVCPP_DB_ODBC_ADDR(name) &::name,
const odbc_api kManagerApi = {UVCPP_DB_ODBC_SYMBOLS(UVCPP_DB_ODBC_ADDR)};
#undef UVCPP_DB_ODBC_ADDR

}  // namespace

const odbc_api& uvcpp_db_odbc_api() { return kManagerApi; }

#endif  // UVCPP_DB_RUNTIME_LOAD

namespace {

/// 那把函数表，短名字。下面每一处对驱动管理器的调用都写成 `api().SQLxxx(...)`。
const odbc_api& api() { return uvcpp_db_odbc_api(); }

// ---------------------------------------------------------------------------
// UTF-8 <-> SQLWCHAR
//
// 四个后端里只有 ODBC 需要这一层：SQLite 收 UTF-8 字节串、libpq 收 UTF-8 字节串、
// MySQL 也能收 UTF-8；而 ODBC 的宽接口收的是 `SQLWCHAR`。自己写而不引 ICU —— 本仓
// 的"薄封装"定位（见 docs/db-guide.md）不允许为一次编码转换拖进一个几十 MB 的依赖。
// ---------------------------------------------------------------------------

/// 取下一个 UTF-8 码点。`*i` 是读位置；越界或非法序列返回 false 并把 `*i` 推到
/// 能确认的边界，调用方据此截断。
///
/// 非法序列**不抛也不替代**：截断在这里，调用方拿到的是转换到那一处为止的结果。
/// 与"猜一个字符补上"相比，截断至少不会把编造的数据写进库里。
bool utf8_next(const std::string& s, size_t* i, uint32_t* cp) {
  if (*i >= s.size()) return false;
  const unsigned char c0 = static_cast<unsigned char>(s[*i]);
  size_t extra = 0;
  uint32_t v = 0;
  if (c0 < 0x80) {
    *cp = c0;
    *i += 1;
    return true;
  } else if ((c0 & 0xE0) == 0xC0) {
    extra = 1;
    v = c0 & 0x1Fu;
  } else if ((c0 & 0xF0) == 0xE0) {
    extra = 2;
    v = c0 & 0x0Fu;
  } else if ((c0 & 0xF8) == 0xF0) {
    extra = 3;
    v = c0 & 0x07u;
  } else {
    *i += 1;  // 落单的续字节，或 5 字节以上的老式序列
    return false;
  }
  if (*i + 1 + extra > s.size()) {  // 尾部被截断的多字节序列
    *i = s.size();
    return false;
  }
  for (size_t k = 1; k <= extra; ++k) {
    const unsigned char ck = static_cast<unsigned char>(s[*i + k]);
    if ((ck & 0xC0) != 0x80) {
      *i += 1;
      return false;
    }
    v = (v << 6) | (ck & 0x3Fu);
  }
  *i += 1 + extra;
  *cp = v;
  return true;
}

/// UTF-8 串 -> `SQLWCHAR` 串。
///
/// `sizeof(SQLWCHAR)` 为 2 时写 UTF-16（含代理对），为 4 时直接写 UTF-32。超出
/// U+10FFFF 的码点按替换字符处理 —— 那种码点不存在，写进去只会让驱动端报一个
/// 位置很难定位的错。
std::basic_string<SQLWCHAR> to_sqlwchar(const std::string& utf8) {
  std::basic_string<SQLWCHAR> out;
  out.reserve(utf8.size());
  size_t i = 0;
  uint32_t cp = 0;
  while (utf8_next(utf8, &i, &cp)) {
    if (cp > 0x10FFFF) cp = 0xFFFD;
    if (sizeof(SQLWCHAR) == 2) {
      if (cp <= 0xFFFF) {
        out.push_back(static_cast<SQLWCHAR>(cp));
      } else {
        const uint32_t v = cp - 0x10000;
        out.push_back(static_cast<SQLWCHAR>(0xD800 + (v >> 10)));
        out.push_back(static_cast<SQLWCHAR>(0xDC00 + (v & 0x3FF)));
      }
    } else {
      out.push_back(static_cast<SQLWCHAR>(cp));
    }
  }
  return out;
}

/// `SQLWCHAR` 串 -> UTF-8 串。`n` 是**字符个数**，不是字节数 —— ODBC 的长度指示器
/// 一律按字符计（唯一例外是 `SQL_C_WCHAR` 的返回长度，见 `read_text_column`），
/// 把字符数当字节数用会把中文尾部整段截掉。
std::string to_utf8(const SQLWCHAR* p, size_t n) {
  std::string out;
  if (!p) return out;
  out.reserve(n * 3 / 2 + 1);
  for (size_t k = 0; k < n; ++k) {
    uint32_t cp = static_cast<uint32_t>(p[k]);
    if (sizeof(SQLWCHAR) == 2) {
      if (cp >= 0xD800 && cp <= 0xDBFF && k + 1 < n) {
        const uint32_t lo = static_cast<uint32_t>(p[k + 1]);
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          ++k;
        }
      } else if (cp >= 0xD800 && cp <= 0xDFFF) {
        cp = 0xFFFD;  // 落单的代理码元
      }
    }
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

/// 一个 `SQLWCHAR` 串 + 它的**字符**长度，喂给 ODBC 用。
///
/// 一律显式传长度、不传 `SQL_NTS`：后者要求串以 0 结尾，而 SQL 文本里出现
/// U+0000 是可能的（字符串字面量里的二进制）。传长度是唯一正确的喂法。
class wstr {
 public:
  explicit wstr(const std::string& utf8) : s_(to_sqlwchar(utf8)) {}
  SQLWCHAR* p() { return s_.empty() ? nullptr : &s_[0]; }
  /// `SQLExecDirectW` / `SQLPrepareW` 的 TextLength 是 `SQLINTEGER`。
  SQLINTEGER len() const { return static_cast<SQLINTEGER>(s_.size()); }
  /// `SQLTablesW` / `SQLColumnsW` / `SQLPrimaryKeysW` 的名字长度是 `SQLSMALLINT`。
  /// 两个都留着而不是只留一个再到处 cast：这两个宽度在 ODBC 里就是不一样的，
  /// 让调用点写成它真正要的那个类型，比在每个调用点写 `static_cast` 更难写错。
  SQLSMALLINT slen() const {
    return static_cast<SQLSMALLINT>(s_.size());
  }

 private:
  std::basic_string<SQLWCHAR> s_;
};

// ---------------------------------------------------------------------------
// 诊断
// ---------------------------------------------------------------------------

/// 把一个 ODBC 句柄上挂着的**全部**诊断记录拼成一句话。
///
/// 只取第一条是不够的：SQL Server 的报错常常第一条是"语句无效"、第二条才是
/// "对象名 'dbo.检测收费' 无效"，而真正要看的是第二条。
std::string odbc_diag(SQLSMALLINT handle_type, SQLHANDLE handle) {
  std::string out;
  SQLWCHAR state[8];
  SQLWCHAR msg[1024];
  SQLINTEGER native = 0;
  SQLSMALLINT len = 0;
  for (SQLSMALLINT rec = 1;; ++rec) {
    const SQLRETURN rc = api().SQLGetDiagRecW(
        handle_type, handle, rec, state, &native, msg,
        static_cast<SQLSMALLINT>(sizeof(msg) / sizeof(msg[0]) - 1), &len);
    if (rc != SQL_SUCCESS && rc != SQL_SUCCESS_WITH_INFO) break;
    if (!out.empty()) out += "；";
    out += "[";
    out += to_utf8(state, 5);
    out += "] ";
    out += to_utf8(msg, static_cast<size_t>(len));
  }
  // FreeTDS 等驱动可能只实现了 ANSI 版 SQLGetDiagRec（W 版返回空）。
  // 回退到 ANSI 版再试一次，否则错误信息完全丢失，排查无从下手。
  if (out.empty()) {
    SQLCHAR astate[8];
    SQLCHAR amsg[1024];
    SQLINTEGER anative = 0;
    SQLSMALLINT alen = 0;
    for (SQLSMALLINT rec = 1;; ++rec) {
      const SQLRETURN arc = api().SQLGetDiagRec(
          handle_type, handle, rec, astate, &anative, amsg,
          static_cast<SQLSMALLINT>(sizeof(amsg) / sizeof(amsg[0]) - 1), &alen);
      if (arc != SQL_SUCCESS && arc != SQL_SUCCESS_WITH_INFO) break;
      if (!out.empty()) out += "；";
      out += "[";
      out += std::string(reinterpret_cast<char*>(astate),
                         static_cast<size_t>(alen > 0 ? 5 : 5));
      out += "] ";
      out += std::string(reinterpret_cast<char*>(amsg),
                         static_cast<size_t>(alen));
    }
  }
  if (out.empty()) out = "（驱动没给出诊断信息）";
  return out;
}

/// 第一诊断记录的 SQLSTATE，取不到给空串。
std::string odbc_sqlstate(SQLSMALLINT handle_type, SQLHANDLE handle) {
  SQLWCHAR state[8];
  SQLINTEGER native = 0;
  SQLSMALLINT len = 0;
  if (!SQL_SUCCEEDED(api().SQLGetDiagRecW(handle_type, handle, 1, state, &native,
                                    nullptr, 0, &len))) {
    return std::string();
  }
  return to_utf8(state, 5);
}

UVCPP_CONSTEXPR int kDefaultTimeoutMs = 5000;
/// `SQLGetData` 的分块大小（单位是 `SQLWCHAR` / 字节）。取 2048 是个折中：
/// 报表行几十个字段时不会反复扩容，32 KB 的文本也只要 16 次往返。
UVCPP_CONSTEXPR size_t kChunk = 2048;
/// 超过这个长度就走 LONG 类型。SQL Server 的 nvarchar 上限是 4000，报成
/// `SQL_WVARCHAR` 送长文本时驱动会报"字符串被截断"。
UVCPP_CONSTEXPR size_t kMaxPlainChars = 4000;

/// SQL Server 的 `time(n)` 在 ODBC 里是**微软私有类型号**（`SQL_SS_TIME2`），
/// 不是标准的 `SQL_TYPE_TIME`。FreeTDS 就是这么报的 —— 实测
/// `SQLDescribeCol` 返回 `-154`、`SQL_DESC_TYPE_NAME` 返回 `"time"`。
/// msodbcsql 同一个类型报 `SQL_TYPE_TIME`（92），两者都要认。
///
/// 值定义抄自 msodbcsql 的 `msodbcsql.h`：`#define SQL_SS_TIME2 (-154)`。
/// 不写进 `#include` 是因为 unixODBC 的公共头里没有它（那是微软驱动的扩展）。
UVCPP_CONSTEXPR SQLSMALLINT kSqlSsTime2 = -154;

/// 把 `"HH:MM:SS[.fraction]"` 裁成 `"HH:MM:SS"`。
///
/// 为什么要裁：本模块对 TIME 的契约文本是秒级（`docs/db-guide.md` 与
/// `db_suite.h` 的 `test_temporal()` 都写死 `"HH:MM:SS"`），另三个后端的
/// TIME 就是这样。但 FreeTDS 把 `time` 列按文本交出来时带 `.0000000`（七位
/// 小数，SQL Server 的 `time(7)` 默认精度）—— 那不是调用方要的形态，也不是
/// 值本身的一部分（整秒时小数位全是 0）。裁在**驱动层**而不是套件里放宽断言：
/// 套件放宽等于承认"同一个值在第五个后端上形状不同"，而这件事不该外泄。
///
/// 只裁**小数部分全为 0** 的情形。带非零小数的 `time(7)` 裁掉就是丢数据，
/// 那种值保持原文 —— 宁可让调用方看到一个带小数的串，也不能把 `12:34:56.789`
/// 说成 `12:34:56`。
std::string trim_time_fraction(const std::string& text) {
  const size_t dot = text.find('.');
  if (dot == std::string::npos || dot != 8) return text;  // 只认 "HH:MM:SS.…"
  for (size_t i = dot + 1; i < text.size(); ++i) {
    if (text[i] != '0') return text;
  }
  return text.substr(0, dot);
}

/// `SQLDescribeCol` 的结果，够本驱动映射值类型用了。
struct column_desc {
  std::string name;
  SQLSMALLINT data_type = SQL_UNKNOWN_TYPE;
  SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
  SQLULEN size = 0;
  /// `SQLDescribeColW` 的 `DecimalDigits`：DECIMAL/NUMERIC 的 scale。
  SQLSMALLINT decimal_digits = 0;
  /// `SQL_DESC_TYPE_NAME` 的原文（驱动自己的叫法，如 `decimal` / `json` /
  /// `nvarchar`）。取不到时是空串 —— 那时 `native_type_name()` 由
  /// `odbc_type_name()` 按 `data_type` 兜底。
  std::string type_name;
};

/// 连接串指向的**驱动族**。保存点与 last-insert-id 的方言按它分派。
///
/// 判据取**连接串文本**，不是连上之后问 `SQLGetInfo(SQL_DBMS_NAME)`：那个接口
/// 对 SQLite 一类驱动并不可靠，而保存点语句随时可以发 —— 不必为了它多在
/// `open()` 里加一次往返。认不出来的返回 `kOdbcFamilyUnknown`，调用方据此报
/// `UNSUPPORTED` 而不是拿一份默认方言硬发。
enum odbc_family {
  kOdbcFamilyUnknown,
  kOdbcFamilySqlServer,
  kOdbcFamilySqlite,
  kOdbcFamilyPostgres,
};

odbc_family family_of(const std::string& connection_text) {
  std::string lower = connection_text;
  for (std::size_t i = 0; i < lower.size(); ++i) {
    if (lower[i] >= 'A' && lower[i] <= 'Z') {
      lower[i] = static_cast<char>(lower[i] - 'A' + 'a');
    }
  }
  // 顺序有讲究：`msodbcsql` 里也含 `sql`，但它与 `ODBC Driver 18 for SQL Server`
  // 一样都是 SQL Server，先判它不影响结果；`sqlite` 必须在 SQL Server 之前判，
  // 否则 `libsqlite3odbc.so` 里的 `sql` 会把两族混在一起。
  if (lower.find("sqlite") != std::string::npos) return kOdbcFamilySqlite;
  if (lower.find("sql server") != std::string::npos ||
      lower.find("msodbcsql") != std::string::npos ||
      lower.find("sqlncli") != std::string::npos ||
      lower.find("freetds") != std::string::npos) {
    return kOdbcFamilySqlServer;
  }
  if (lower.find("psqlodbc") != std::string::npos ||
      lower.find("postgres") != std::string::npos) {
    return kOdbcFamilyPostgres;
  }
  return kOdbcFamilyUnknown;
}

/// SQL Server 的标识符引号：方括号，内部 `]` 翻倍。保存点名字已经过白名单，
/// 翻倍那一步从不触发；留着是为了与 T-SQL 的通用规矩一致。
std::string bracket_identifier(const std::string& ident) {
  std::string out = "[";
  for (size_t i = 0; i < ident.size(); ++i) {
    if (ident[i] == ']') out.push_back(']');
    out.push_back(ident[i]);
  }
  out.push_back(']');
  return out;
}

/// SQL 标准标识符引号：双引号，内部双引号翻倍（SQLite / PostgreSQL 经 ODBC）。
std::string double_quoted(const std::string& ident) {
  std::string out = "\"";
  for (size_t i = 0; i < ident.size(); ++i) {
    if (ident[i] == '"') out.push_back('"');
    out.push_back(ident[i]);
  }
  out.push_back('"');
  return out;
}

/// SQL 摘要，进报错信息用。整条 SQL 可能上万字符，日志里留前 120 字足够定位。
std::string sql_brief(const std::string& sql) {
  std::string one;
  one.reserve(sql.size());
  for (size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    one.push_back(c == '\n' || c == '\r' || c == '\t' ? ' ' : c);
  }
  if (one.size() <= 120) return one;
  return one.substr(0, 120) + "…";
}

/// 空串 / 空 BLOB 绑定时交给驱动的那枚**有效**指针。
///
/// 不能用 `nullptr` 顶替"零长度"：实测 sqliteodbc 上 `nullptr` + 长度 0 会被存成
/// **NULL**，而"有效指针 + 长度 0"才存成空串 —— 于是 `e_val NOT NULL DEFAULT ''`
/// 那种列直接报约束冲突，症状是"插入失败"，离真正的原因（缓冲指针是空的）隔着
/// 一层。规范上 `SQL_NULL_DATA` 才是 NULL 的表达，长度 0 是空串；有的驱动把
/// "缓冲是空指针"也当成 NULL 的一种写法，这一手就是防它。
///
/// 一字节哨兵够用：长度是 0，驱动一个字节都不会读，更不会写它 —— 所以几个线程
/// 同时绑各自的空串也安全（这几个全局量从头到尾只被读）。
unsigned char kEmptyByte = 0;
SQLWCHAR kEmptyWide = 0;

}  // namespace

class odbc_driver : public uvcpp_db_driver {
 private:
  /// 一个参数的**私有**绑定存储。
  ///
  /// `SQLBindParameter` 只记指针（`StrLen_or_IndPtr` 记的也是指针），而 `SQLExecute`
  /// 发生在**所有**参数都绑完之后 —— 所以每个参数都得有自己的一份存储。用成员变量
  /// 共用一份的症状是**静默**的：`(?, ?, ?, ?)` 逐行绑 (1,2,'t0','uu0')、(11,12,…)
  /// 实测四列全变成最后一个参数的值，一个错都不报（见 `bind_all`）。
  struct bound_param {
    std::basic_string<SQLWCHAR> text;  // SQL_C_WCHAR 的字符缓冲
    std::string bin;                   // SQL_C_BINARY 的字节缓冲
    int64_t i64 = 0;
    uint64_t u64 = 0;
    double dbl = 0.0;
    unsigned char bit = 0;
    SQLLEN len = 0;             // 文本/二进制的长度指示器，单位**字节**
    SQLLEN null_ind = SQL_NULL_DATA;
    SQLLEN data_at_exec = 0;  // SQL_LEN_DATA_AT_EXEC 的指示器（流式 INSERT）
  };

 public:
  odbc_driver() {}
  ~odbc_driver() { close(); }

  const char* name() const { return "odbc"; }
  bool is_open() const { return dbc_ != nullptr; }

  uvcpp_db_status open(const uvcpp_db_url& url, std::string* err) {
    // 驱动管理器没到手就没什么可做的了（`UVCPP_DB_RUNTIME_LOAD=OFF` 时这一句永远
    // 是空串，因为那时符号是链接期解析的）—— 报的是加载那句人话，不是"连接失败"。
    const std::string& load_error = uvcpp_db_odbc_load_error();
    if (!load_error.empty()) {
      *err = load_error;
      return uvcpp_db_status::NO_DRIVER;
    }

    close();

    // 每个连接一份 ENV。共享一份能省一点，但要引入引用计数和一条"谁最后走谁
    // 释放"的时序 —— 而 `uvcpp_db_client` 本来就是一个连接一个驱动对象，
    // 省下的那点内存换不来这份复杂度。
    const uvcpp_db_status ost = open_env(err);
    if (!uvcpp_db_ok(ost)) return ost;

    SQLRETURN rc = api().SQLAllocHandle(SQL_HANDLE_DBC, env_, &dbc_);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "分配 ODBC 连接句柄失败：" + odbc_diag(SQL_HANDLE_ENV, env_);
      release_all();
      return uvcpp_db_status::OPEN_FAILED;
    }

    // 访问模式：**默认什么都不设**，用驱动的 `SQL_MODE_READ_WRITE`。
    //
    // 这里曾经无条件设成 `SQL_MODE_READ_ONLY`，理由是"这道连接只用来查"时多一道
    // 保险。SQL Server（FreeTDS）忽略这个属性，所以一直没暴露；Oracle 驱动却会
    // 据此把会话置成只读事务，于是 `INSERT`/`UPDATE`/`DELETE` 全报
    // `ORA-01456: may not perform insert/delete/update operation inside a READ
    // ONLY transaction`，而连接串里没有任何键能把它改回来 —— 一个后端不该替
    // 调用方决定连接只能读。
    //
    // 只读因此改成**显式申请**：URL 里写 `readonly=1`（或 `access_mode=readonly`）
    // 时才在连接之前设 `SQL_MODE_READ_ONLY`。见 `read_only_requested()`。用途是
    // 只读账号/只读巡检时给自己再上一道锁，**不是**权限的替代品。
    //
    // ODBC 没规定驱动必须实现这个属性，不支持的驱动会返回错误，所以失败**当警告
    // 吞掉**：一个不支持只读模式的数据源不该因为调用方多写了一个键就完全连不上。
    // 能走到这里的只可能是显式申请（默认路径根本不发这次调用）。
    if (read_only_requested(url.options)) {
      api().SQLSetConnectAttr(
          dbc_, SQL_ATTR_ACCESS_MODE,
          reinterpret_cast<SQLPOINTER>(static_cast<intptr_t>(SQL_MODE_READ_ONLY)),
          0);
    }

    const int login_s = login_timeout_ms_ / 1000;
    if (login_s > 0) {
      api().SQLSetConnectAttr(
          dbc_, SQL_ATTR_LOGIN_TIMEOUT,
          reinterpret_cast<SQLPOINTER>(static_cast<intptr_t>(login_s)), 0);
    }

    const std::string conn = build_connection_string(url);
    connection_text_ = conn;
    wstr wconn(conn);
    SQLWCHAR out_buf[1024];
    SQLSMALLINT out_len = 0;
    rc = api().SQLDriverConnectW(
        dbc_, nullptr, wconn.p(), wconn.slen(), out_buf,
        static_cast<SQLSMALLINT>(sizeof(out_buf) / sizeof(out_buf[0]) - 1),
        &out_len, SQL_DRIVER_NOPROMPT);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 连接失败：" + odbc_diag(SQL_HANDLE_DBC, dbc_) +
             "（连接串：" + redact(conn) + "）";
      release_all();
      return uvcpp_db_status::OPEN_FAILED;
    }

    quote_ = query_identifier_quote();

    // 自动提交从"开"起步：事务由 begin/commit/rollback 显式开合。不预设成关，
    // 是因为 `uvcpp_db_client` 之外还有人直接用 query()，那种用法下"忘了 commit"
    // 比"没事务"更难查。
    in_transaction_ = false;
    return uvcpp_db_status::OK;
  }

  void close() {
    if (dbc_) {
      if (in_transaction_) {
        // 开关事务的连接被直接关掉时，ODBC 的行为是"回滚"，这里显式结束一次，
        // 不把结果交给实现细节。
        api().SQLEndTran(SQL_HANDLE_DBC, dbc_, SQL_ROLLBACK);
        in_transaction_ = false;
      }
      api().SQLDisconnect(dbc_);
    }
    release_all();
  }

  uvcpp_db_status ping(std::string* err) {
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // 真发一次极轻的往返，而不是只看本地句柄非空 —— 连接被防火墙/NAT 掐掉时
    // 本地句柄照样非空。
    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    const SQLRETURN rc = api().SQLExecDirectW(stmt, const_cast<SQLWCHAR*>(kPing),
                                        SQL_NTS);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC ping 失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    const SQLRETURN fr = api().SQLFetch(stmt);
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    if (!SQL_SUCCEEDED(fr)) {
      *err = "ODBC ping 取不到结果";
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status query(const std::string& sql,
                        const std::vector<uvcpp_db_value>& params,
                        uvcpp_db_table* out, std::string* err) {
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      *err = "query 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (sql.empty()) {
      *err = "SQL 是空串";
      return uvcpp_db_status::MISUSE;
    }

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    const uvcpp_db_status est = exec_on(stmt, sql, params, err);
    if (!uvcpp_db_ok(est)) {
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return est;
    }
    const uvcpp_db_status rst = fetch_all(stmt, out, err);
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    return rst;
  }

  /// ODBC 的行级流式：与 `query` 共用 `exec_on` / `cell_value`，只是不把
  /// 行塞进 `uvcpp_db_table`，每行直接回调。ODBC 的大字段仍由 `SQLGetData`
  /// 分块取出后完整落进这一行（字段级 LOB 是后续阶段）。
  uvcpp_db_status query_stream(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      const uvcpp_db_row_stream_callback& on_row, std::string* err) {
    if (!dbc_) {
      if (err) *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!on_row) {
      if (err) *err = "query_stream() 的回调是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (sql.empty()) {
      if (err) *err = "SQL 是空串";
      return uvcpp_db_status::MISUSE;
    }

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    const uvcpp_db_status est = exec_on(stmt, sql, params, err);
    if (!uvcpp_db_ok(est)) {
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return est;
    }

    SQLSMALLINT column_count = 0;
    SQLRETURN rc = api().SQLNumResultCols(stmt, &column_count);
    if (!SQL_SUCCEEDED(rc)) {
      if (err) *err = "ODBC 取结果列数失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    std::vector<column_desc> cols(static_cast<size_t>(column_count));
    std::vector<std::string> names;
    names.reserve(static_cast<size_t>(column_count));
    for (SQLSMALLINT i = 0; i < column_count; ++i) {
      SQLWCHAR name_buf[256];
      SQLSMALLINT name_len = 0;
      SQLSMALLINT data_type = SQL_UNKNOWN_TYPE;
      SQLULEN column_size = 0;
      SQLSMALLINT decimal_digits = 0;
      SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
      rc = api().SQLDescribeColW(
          stmt, static_cast<SQLUSMALLINT>(i + 1), name_buf,
          static_cast<SQLSMALLINT>(sizeof(name_buf) / sizeof(name_buf[0]) - 1),
          &name_len, &data_type, &column_size, &decimal_digits, &nullable);
      if (!SQL_SUCCEEDED(rc)) {
        if (err) *err = "ODBC 取列描述失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      column_desc& ci = cols[static_cast<size_t>(i)];
      ci.name = to_utf8(name_buf, static_cast<size_t>(name_len));
      ci.data_type = data_type;
      ci.nullable = nullable;
      ci.size = column_size;
      names.push_back(ci.name);
    }

    for (;;) {
      rc = api().SQLFetch(stmt);
      if (rc == SQL_NO_DATA) break;
      if (!SQL_SUCCEEDED(rc)) {
        if (err) *err = "ODBC 取行失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      uvcpp_db_row row;
      row.reserve(cols.size());
      for (size_t i = 0; i < cols.size(); ++i) {
        const uvcpp_db_status st = cell_value(
            stmt, static_cast<SQLUSMALLINT>(i + 1), cols[i], &row, err);
        if (!uvcpp_db_ok(st)) {
          api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
          return st;
        }
      }
      if (!on_row(names, row)) {
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        if (err) err->clear();
        return uvcpp_db_status::OK;
      }
    }

    while (SQL_SUCCEEDED(api().SQLMoreResults(stmt))) {
      // 丢掉后续结果集，与 fetch_all 同一口径。
    }
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    if (err) err->clear();
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status insert_stream(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      size_t stream_param_index, const uvcpp_db_blob_chunk_reader& reader,
      int64_t* affected, const uvcpp_db_blob_options& options,
      std::string* err) {
    if (!dbc_) {
      if (err) *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (sql.empty() || !reader) {
      if (err) *err = "insert_stream() 的 SQL 或 reader 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (stream_param_index > params.size()) {
      if (err) *err = "insert_stream() 的 stream_param_index 越界";
      return uvcpp_db_status::MISUSE;
    }

    std::vector<uvcpp_db_value> bound_values = params;
    bound_values.insert(bound_values.begin() +
                            static_cast<std::ptrdiff_t>(stream_param_index),
                        uvcpp_db_value::blob(std::string()));

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    wstr wsql(sql);
    SQLRETURN rc = api().SQLPrepareW(stmt, wsql.p(), wsql.len());
    if (!SQL_SUCCEEDED(rc)) {
      if (err) *err = "ODBC 准备流式语句失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    const uvcpp_db_status bst =
        bind_all(stmt, bound_values, err, stream_param_index);
    if (!uvcpp_db_ok(bst)) {
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return bst;
    }

    rc = api().SQLExecute(stmt);
    std::vector<char> chunk(options.chunk_size ? options.chunk_size : 64 * 1024);
    size_t sent = 0;
    while (rc == SQL_NEED_DATA) {
      SQLPOINTER token = nullptr;
      rc = api().SQLParamData(stmt, &token);
      if (rc != SQL_NEED_DATA) break;
      for (;;) {
        const size_t n = reader(chunk.data(), chunk.size());
        if (n == 0) break;
        if (n > chunk.size()) {
          api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
          if (err) *err = "insert_stream() 的 reader 返回了超过容量的字节数";
          return uvcpp_db_status::MISUSE;
        }
        if (!SQL_SUCCEEDED(api().SQLPutData(stmt, chunk.data(), n))) {
          if (err) {
            *err = "ODBC 流式写失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
          }
          api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
          return uvcpp_db_status::EXEC_FAILED;
        }
        sent += n;
      }
    }
    // 有些驱动对“空流”也要求一次零长度 SQLPutData；只在确实没发过数据时补。
    if (SQL_SUCCEEDED(rc) && sent == 0) {
      // 已经完成了就不补；这里保留 sent 用于判断，不做额外动作。
    }
    if (!SQL_SUCCEEDED(rc)) {
      if (err) *err = "ODBC 执行流式语句失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (affected) {
      SQLLEN rows = 0;
      if (SQL_SUCCEEDED(api().SQLRowCount(stmt, &rows)) && rows >= 0) {
        *affected = static_cast<int64_t>(rows);
      }
    }
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    if (err) err->clear();
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status execute(const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          int64_t* affected, std::string* err) {
    if (affected) *affected = -1;
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (sql.empty()) {
      *err = "SQL 是空串";
      return uvcpp_db_status::MISUSE;
    }

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    const uvcpp_db_status est = exec_on(stmt, sql, params, err);
    if (!uvcpp_db_ok(est)) {
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return est;
    }

    // DDL 与部分 INSERT 报不出行数，ODBC 用 SQL_NO_TOTAL(-1) 表达，而那正好是
    // "报不出"这个契约（头文件写的：后端报不出时写 -1）。
    SQLLEN rows = 0;
    if (affected && SQL_SUCCEEDED(api().SQLRowCount(stmt, &rows)) && rows >= 0) {
      *affected = static_cast<int64_t>(rows);
    }
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status last_insert_id(uvcpp_db_value* out, std::string* err) {
    if (!out) {
      *err = "last_insert_id 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    out->set_null();
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }

    // ODBC 没有统一的 last-insert-id：SQL Server 的 `@@IDENTITY`、SQLite 的
    // `last_insert_rowid()`、PostgreSQL 的 `lastval()` 互不认。按连接串里的驱动族
    // 选一条；不用“失败再试”的链 —— 在 PG 事务里一条失败语句会中止事务，后续
    // 候选即使语法正确也拿不到值。
    //
    // SQL Server 这一格**用 `@@IDENTITY`，不用 `SCOPE_IDENTITY()`**，这是量出来的：
    // 经 FreeTDS 的**预处理** INSERT（`SQLPrepare` + `SQLExecute`，参数化插入走的
    // 就是这条）之后，另一条语句里的 `SCOPE_IDENTITY()` 返回的是**上一批**插入的
    // 值 —— 实测连续插 d1/d2（直接执行）再插 p1（预处理），`SCOPE_IDENTITY()` 报
    // 2、`@@IDENTITY` 报 3，而表里 `MAX(id)` 是 3。`SCOPE_IDENTITY()` 的可见范围
    // 是批/模块，FreeTDS 把预处理语句放进它自己的执行批次里，于是批外读到的不是
    // 这一次的值。`@@IDENTITY` 是会话级，紧跟在 INSERT 之后读就是刚插入的那一行
    // —— 与 `insert()` 的调用形状（执行完立刻读）对得上。
    //
    // 代价写在明处：`@@IDENTITY` 会被**触发器**里的插入改掉（`SCOPE_IDENTITY()`
    // 正是为避开这一点而存在的）。本模块的 `insert()` 没有把 INSERT 与取 id 合进
    // 一个批次的能力（那是通用层的 API 形状），所以这里接受这个已知限制；需要
    // 严格避开触发器影响的调用方应自己用 `OUTPUT INSERTED.<id>` 一条语句取回。
    const SQLWCHAR* sql = kSessionIdentity;
    if (family() == kOdbcFamilySqlite) {
      sql = kLastInsertRowid;
    } else if (family() == kOdbcFamilyPostgres) {
      sql = kLastval;
    }

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    const SQLRETURN rc = api().SQLExecDirectW(
        stmt, const_cast<SQLWCHAR*>(sql), SQL_NTS);
    if (!SQL_SUCCEEDED(rc)) {
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      *err = "这个数据源报不出自增值（last-insert-id 查询不被支持）";
      return uvcpp_db_status::UNSUPPORTED;
    }
    const SQLRETURN fetch = api().SQLFetch(stmt);
    if (!SQL_SUCCEEDED(fetch)) {
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      *err = "取自增值失败：结果集没有行";
      return uvcpp_db_status::UNSUPPORTED;
    }
    bool is_null = false;
    int64_t v = 0;
    const uvcpp_db_status st = read_scalar_int64(stmt, 1, &v, &is_null, err);
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    if (!uvcpp_db_ok(st)) return st;
    if (is_null) {
      *err = "这条连接还没成功 INSERT 过，拿不到自增 id";
      return uvcpp_db_status::UNSUPPORTED;
    }
    out->set_int64(v);
    return uvcpp_db_status::OK;
  }
  uvcpp_db_status begin(std::string* err) {
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // ODBC 开事务的动作是"关自动提交"，而重复关一次**不报错** —— 所以另三个
    // 后端那种"重复 begin 由后端报错"在这里不会自然发生，得自己拦。
    //
    // 拦在这里是有意的：静默把两层事务折成一层，调用方内层的 rollback 会把外层的
    // 写入一起回滚掉，而它以为自己只撤了内层。
    if (in_transaction_) {
      *err = "事务已经开着，本模块不支持嵌套事务";
      return uvcpp_db_status::EXEC_FAILED;
    }
    const SQLRETURN rc = api().SQLSetConnectAttr(
        dbc_, SQL_ATTR_AUTOCOMMIT,
        reinterpret_cast<SQLPOINTER>(
            static_cast<intptr_t>(SQL_AUTOCOMMIT_OFF)),
        0);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "开启 ODBC 事务失败：" + odbc_diag(SQL_HANDLE_DBC, dbc_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    in_transaction_ = true;
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status commit(std::string* err) { return end_tran(SQL_COMMIT, err); }
  uvcpp_db_status rollback(std::string* err) {
    return end_tran(SQL_ROLLBACK, err);
  }
  /// **存储过程**：ODBC 的 `{CALL proc (?, …)}` 转义 + `SQL_PARAM_OUTPUT`。
  ///
  /// 三条 ODBC 特有的规矩，都是在本机 FreeTDS（SQL Server）上量出来的：
  ///
  ///   1. 调用语句要写成 **`{CALL proc (?, ?, …)}`**（ODBC 的逃逸序列）。直接写
  ///      `CALL proc(?, ?)` 在 FreeTDS 上也过得去，但别的驱动不一定认；转义序列
  ///      是所有驱动都该实现的。
  ///   2. OUT 参数用 `SQL_PARAM_OUTPUT` 绑，缓冲要给**定长**（`SQL_C_WCHAR` 那
  ///      一侧的长度指示器单位仍是字节，见文件头坑四）。
  ///   3. **OUT 值只有在读完所有结果集之后才有效**：SQL Server 的 TDS 协议把
  ///      OUTPUT 参数放在最后一条应答里，`SQLExecute` 刚回来时缓冲还是空的
  ///      （实测：`Robot` 那条 OUT 在 execute 之后是 0 字节，`SQLMoreResults`
  ///      走到 `SQL_NO_DATA` 之后才变成 `42`）。所以这里先把结果集**全收**进
  ///      `result_sets`，再回头读 OUT。
  ///
  /// `SQLDescribeParam` 不用：它在 FreeTDS 上对 `{CALL …}` 报的两种参数都是
  /// `SQL_INTEGER`（实测），信它会替调用方决定 OUT 的类型。本方法按**调用方传
  /// 进来的值**定 IN 的类型，OUT 一律按 `SQL_C_WCHAR` 取文本再还原 —— 与
  /// `cell_value()` 的"文本兜底"同一条口径。
  ///
  /// 类型白名单在**绑定之前**：IN 只认 int/double/string/NULL；OUT 读回来之后
  /// 按文本内容判：整数形态 → INT64、带小数点/指数 → DOUBLE、其余 → TEXT。
  /// 这是唯一不依赖 `SQLDescribeParam`、又不会把日期时间悄悄当文本交出去的做法
  /// —— 日期时间的文本形态与普通文本无法区分，所以**明确不做**：ODBC 的 OUT
  /// 参数类型由驱动 / 数据源决定，本方法不猜。
  uvcpp_db_status call(const std::string& proc,
                       const std::vector<uvcpp_db_value>& in, size_t out_count,
                       uvcpp_db_call_result* out, std::string* err) {
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // 存储过程调用只在 SQL Server 那一族上实现；SQLite / PostgreSQL 的 ODBC
    // 驱动没有可移植的 `{CALL ...}` 语义。别把 CALL 当普通 SQL 发下去——那会
    // 得到一个语法错误（EXEC_FAILED），而契约是明确的 UNSUPPORTED。
    if (family_of(connection_text_) != kOdbcFamilySqlServer) {
      *err = "ODBC 后端（odbc，非 SQL Server 数据源）不支持存储过程调用";
      return uvcpp_db_status::UNSUPPORTED;
    }
    if (!out) {
      *err = "call 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (proc.empty()) {
      *err = "过程名是空的";
      return uvcpp_db_status::MISUSE;
    }

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    struct stmt_guard {
      SQLHSTMT s;
      ~stmt_guard() { api().SQLFreeHandle(SQL_HANDLE_STMT, s); }
    } guard = {stmt};

    std::string sql = "{CALL " + proc + " (";
    for (size_t i = 0; i < in.size() + out_count; ++i) {
      if (i != 0) sql += ", ";
      sql += "?";
    }
    sql += ")}";
    wstr wsql(sql);
    SQLRETURN rc = api().SQLPrepareW(stmt, wsql.p(), wsql.len());
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 准备 CALL 失败：" + odbc_diag(SQL_HANDLE_STMT, stmt) +
             "（SQL：" + sql_brief(sql) + "）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    SQLSMALLINT want = 0;
    rc = api().SQLNumParams(stmt, &want);
    if (SQL_SUCCEEDED(rc) &&
        static_cast<size_t>(want) != in.size() + out_count) {
      *err = "参数个数对不上：SQL 里 " + std::to_string(want) + " 个占位符，传了 " +
             std::to_string(in.size()) + " 个 IN + " +
             std::to_string(out_count) + " 个 OUT";
      return uvcpp_db_status::BIND_FAILED;
    }

    // 绑定缓冲全部放在**这个函数自己的局部**里，比 `bound_` 更直接：
    // `SQLBindParameter` 只记指针，而这些缓冲在 `SQLExecute` 与后续的
    // `SQLMoreResults` 期间都要活着 —— 函数体就是它们的生命周期，足够。
    struct out_buf {
      std::basic_string<SQLWCHAR> text;
      SQLLEN len = 0;
      bool is_null = false;
      std::string type_name;
    };
    std::vector<bound_param> inputs(in.size());
    std::vector<out_buf> outputs(out_count);
    for (size_t i = 0; i < in.size(); ++i) {
      const uvcpp_db_status bst = bind_call_input(stmt, i + 1, in[i], &inputs[i], err);
      if (!uvcpp_db_ok(bst)) return bst;
    }
    for (size_t i = 0; i < out_count; ++i) {
      out_buf& ob = outputs[i];
      // 4000 个字符 = SQL Server 的 `nvarchar(max)` 之前的普适上限；超过它
      // 的那类 OUT 参数（`varchar(max)` / LOB）不在最小公倍数里，驱动会报
      // 字符串截断，那时 `len` 是完整长度、而缓冲只有这一截 —— 这里按截断
      // 报 UNSUPPORTED 而不是交半截值（见下面的检查）。
      ob.text.assign(kMaxPlainChars, 0);
      const SQLUSMALLINT index = static_cast<SQLUSMALLINT>(in.size() + i + 1);
      rc = api().SQLBindParameter(
          stmt, index, SQL_PARAM_OUTPUT, SQL_C_WCHAR, SQL_WVARCHAR, kMaxPlainChars,
          0, &ob.text[0], static_cast<SQLLEN>(ob.text.size() * sizeof(SQLWCHAR)),
          &ob.len);
      if (!SQL_SUCCEEDED(rc)) {
        *err = "绑定第 " + std::to_string(index) + " 个 OUT 参数失败：" +
               odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::BIND_FAILED;
      }
    }

    rc = api().SQLExecute(stmt);
    if (!exec_succeeded(rc)) {
      *err = "ODBC 执行 CALL 失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    // 先收所有结果集。收集过程与 `fetch_all()` 同形，只是不限"第一张"。
    for (;;) {
      SQLSMALLINT ncols = 0;
      rc = api().SQLNumResultCols(stmt, &ncols);
      if (!SQL_SUCCEEDED(rc)) {
        *err = "ODBC 取 CALL 结果列数失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      if (ncols > 0) {
        uvcpp_db_table table;
        const uvcpp_db_status fst = fetch_current_result(stmt, &table, err);
        if (!uvcpp_db_ok(fst)) return fst;
        out->result_sets.push_back(std::move(table));
      }
      const SQLRETURN mr = api().SQLMoreResults(stmt);
      if (mr == SQL_NO_DATA) break;
      if (!SQL_SUCCEEDED(mr)) {
        *err = "ODBC 前进到下一张结果集失败：" +
               odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
    }

    SQLLEN rows = 0;
    if (SQL_SUCCEEDED(api().SQLRowCount(stmt, &rows)) && rows >= 0) {
      out->affected = static_cast<int64_t>(rows);
    }

    // OUT 现在才有效（见上面第 3 条）。
    out->out_values.reserve(out_count);
    for (size_t i = 0; i < out_count; ++i) {
      out_buf& ob = outputs[i];
      if (ob.len == SQL_NULL_DATA) {
        out->out_values.push_back(uvcpp_db_value());
        continue;
      }
      if (ob.len < 0 || static_cast<size_t>(ob.len) > ob.text.size() * sizeof(SQLWCHAR)) {
        *err = "第 " + std::to_string(i + 1) +
               " 个 OUT 参数超过 4000 个字符，本模块的 call() 不收；"
               "要取这么长的值请改用 query() 自己 SELECT";
        return uvcpp_db_status::UNSUPPORTED;
      }
      const size_t chars = static_cast<size_t>(ob.len) / sizeof(SQLWCHAR);
      const std::string text = to_utf8(ob.text.data(), chars);
      out->out_values.push_back(call_out_value_from_text(text));
    }
    return uvcpp_db_status::OK;
  }

  bool in_transaction() const { return in_transaction_; }

  /// `call()` 的 IN 参数：类型白名单 + 逐个绑定。
  ///
  /// 与 `bind_all()` 的区别只有两处：一是不碰 `bound_`（`call()` 的缓冲在函数
  /// 自己的栈上，生命周期刚好够），二是白名单（int/double/string/NULL）——
  /// 最小公倍数的规矩在公开头里写着。
  uvcpp_db_status bind_call_input(SQLHSTMT stmt, size_t index,
                                  const uvcpp_db_value& v, bound_param* b,
                                  std::string* err) {
    const SQLUSMALLINT pos = static_cast<SQLUSMALLINT>(index);
    SQLRETURN rc = SQL_SUCCESS;
    switch (v.type()) {
      case uvcpp_db_type::NIL:
        rc = api().SQLBindParameter(stmt, pos, SQL_PARAM_INPUT, SQL_C_CHAR,
                                    SQL_VARCHAR, 0, 0, nullptr, 0,
                                    &b->null_ind);
        break;
      case uvcpp_db_type::INT64:
        b->i64 = v.to_int64();
        rc = api().SQLBindParameter(stmt, pos, SQL_PARAM_INPUT, SQL_C_SBIGINT,
                                    SQL_BIGINT, 0, 0, &b->i64, 0, nullptr);
        break;
      case uvcpp_db_type::UINT64:
        // 与 `bind_all()` 同一条：超 INT64_MAX 拒绝，不截断成负数。
        b->u64 = v.to_uint64();
        if (b->u64 > static_cast<uint64_t>(INT64_MAX)) {
          *err = "第 " + std::to_string(index) +
                 " 个 IN 参数是无符号数且超过 int64 上限，本模块不支持";
          return uvcpp_db_status::BIND_FAILED;
        }
        rc = api().SQLBindParameter(stmt, pos, SQL_PARAM_INPUT, SQL_C_UBIGINT,
                                    SQL_BIGINT, 0, 0, &b->u64, 0, nullptr);
        break;
      case uvcpp_db_type::DOUBLE:
        b->dbl = v.to_double();
        rc = api().SQLBindParameter(stmt, pos, SQL_PARAM_INPUT, SQL_C_DOUBLE,
                                    SQL_DOUBLE, 0, 0, &b->dbl, 0, nullptr);
        break;
      case uvcpp_db_type::TEXT: {
        b->text = to_sqlwchar(v.bytes());
        std::basic_string<SQLWCHAR>& w = b->text;
        b->len = static_cast<SQLLEN>(w.size() * sizeof(SQLWCHAR));
        rc = api().SQLBindParameter(
            stmt, pos, SQL_PARAM_INPUT, SQL_C_WCHAR, SQL_WVARCHAR,
            static_cast<SQLULEN>(w.size()), 0,
            w.empty() ? static_cast<SQLPOINTER>(&kEmptyWide)
                      : static_cast<SQLPOINTER>(&w[0]),
            static_cast<SQLLEN>(w.size() * sizeof(SQLWCHAR)), &b->len);
        break;
      }
      default:
        *err = "第 " + std::to_string(index) + " 个 IN 参数的类型是 " +
               v.type_name() +
               "，本模块的 call() 只支持 int/double/string/NULL";
        return uvcpp_db_status::BIND_FAILED;
    }
    if (!SQL_SUCCEEDED(rc)) {
      *err = "绑定第 " + std::to_string(index) + " 个 IN 参数失败：" +
             odbc_diag(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::BIND_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  /// 读**当前**那张结果集（`fetch_all()` 的主体，但不前进到下一张）。
  ///
  /// 抽出来是给 `call()` 用的：那里要一张一张地收过程内部的 `SELECT`，而
  /// `fetch_all()` 的契约是"只取第一张、其余丢掉" —— 两者对结果集的态度相反。
  uvcpp_db_status fetch_current_result(SQLHSTMT stmt, uvcpp_db_table* out,
                                       std::string* err) {
    SQLSMALLINT column_count = 0;
    SQLRETURN rc = api().SQLNumResultCols(stmt, &column_count);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 取结果列数失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    std::vector<column_desc> cols(static_cast<size_t>(column_count));
    std::vector<std::string> names;
    names.reserve(static_cast<size_t>(column_count));
    for (SQLSMALLINT i = 0; i < column_count; ++i) {
      SQLWCHAR name_buf[256];
      SQLSMALLINT name_len = 0;
      SQLSMALLINT data_type = SQL_UNKNOWN_TYPE;
      SQLULEN column_size = 0;
      SQLSMALLINT decimal_digits = 0;
      SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
      rc = api().SQLDescribeColW(
          stmt, static_cast<SQLUSMALLINT>(i + 1), name_buf,
          static_cast<SQLSMALLINT>(sizeof(name_buf) / sizeof(name_buf[0]) - 1),
          &name_len, &data_type, &column_size, &decimal_digits, &nullable);
      if (!SQL_SUCCEEDED(rc)) {
        *err = "ODBC 取列描述失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      column_desc& ci = cols[static_cast<size_t>(i)];
      ci.name = to_utf8(name_buf, static_cast<size_t>(name_len));
      ci.data_type = data_type;
      ci.nullable = nullable;
      ci.size = column_size;
      names.push_back(ci.name);
    }
    out->reset_columns(std::move(names));

    for (;;) {
      rc = api().SQLFetch(stmt);
      if (rc == SQL_NO_DATA) break;
      if (!SQL_SUCCEEDED(rc)) {
        *err = "ODBC 取行失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      uvcpp_db_row& row = out->add_row();
      for (size_t i = 0; i < cols.size(); ++i) {
        const uvcpp_db_status st = cell_value(
            stmt, static_cast<SQLUSMALLINT>(i + 1), cols[i], &row, err);
        if (!uvcpp_db_ok(st)) return st;
      }
    }
    return uvcpp_db_status::OK;
  }

  /// `call()` 的 OUT 文本 → 值。
  ///
  /// **只**按文本内容分类（整数形态 → INT64、带小数点/指数 → DOUBLE、其余 →
  /// TEXT）。这就是"只走最小公倍数"落在 ODBC 上的样子：这里拿不到可靠的类型
  /// （`SQLDescribeParam` 在 FreeTDS 上对 OUT 参数报的和真类型对不上），而
  /// 日期时间与普通文本在文本形态下无法区分 —— 所以 OUT 参数的类型由**值**
  /// 决定，不是由声明决定。这条限制写进了 `docs/db-guide.md`。
  static uvcpp_db_value call_out_value_from_text(const std::string& text) {
    if (text.empty()) return uvcpp_db_value(std::string());
    // 整段是不是一个整数？注意前导/尾随空白：有的驱动会补。
    size_t b = 0, e = text.size();
    while (b < e && (text[b] == ' ' || text[b] == '\t')) ++b;
    while (e > b && (text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
    const std::string trimmed = text.substr(b, e - b);
    if (trimmed.empty()) return uvcpp_db_value(std::string());
    if (trimmed.find_first_of(".eE") == std::string::npos) {
      errno = 0;
      char* end = nullptr;
      const long long v = std::strtoll(trimmed.c_str(), &end, 10);
      if (errno == 0 && end && *end == '\0') {
        return uvcpp_db_value(static_cast<int64_t>(v));
      }
    } else {
      errno = 0;
      char* end = nullptr;
      const double d = std::strtod(trimmed.c_str(), &end);
      if (errno == 0 && end && *end == '\0') return uvcpp_db_value(d);
    }
    return uvcpp_db_value(text);
  }

  /// 批量：`SQLPrepareW` **一次**，之后每行 `SQLBindParameter` + `SQLExecute`。
  ///
  /// ODBC 没有"重置语句"的通用做法 —— `SQLFreeStmt(SQL_CLOSE)` 不在本后端用到的
  /// 那 24 个符号里，而 `SQLExecute` 对一条已经执行过的语句是**重新执行**（不是
  /// 追加），所以逐行重绑再执行就是正确用法。重绑发生在每行之前，绑定缓冲
  /// （`bound_`）被 `bind_all` 重建 —— `SQLBindParameter` 只记指针，所以那一次
  /// 重建必须在 `SQLExecute` **之前**完成，这里正是如此。
  uvcpp_db_status execute_batch(const std::string& sql,
                                const std::vector<uvcpp_db_params>& rows,
                                int64_t* affected, int64_t* failed_index,
                                std::string* err) {
    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;

    wstr wsql(sql);
    SQLRETURN rc = api().SQLPrepareW(stmt, wsql.p(), wsql.len());
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 准备语句失败：" + odbc_diag(SQL_HANDLE_STMT, stmt) +
             "（SQL：" + sql_brief(sql) + "）";
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    SQLSMALLINT want = 0;
    rc = api().SQLNumParams(stmt, &want);
    if (SQL_SUCCEEDED(rc)) {
      for (size_t i = 0; i < rows.size(); ++i) {
        if (static_cast<size_t>(want) != rows[i].size()) {
          *err = "参数个数对不上：SQL 里 " + std::to_string(want) +
                 " 个占位符，第 " + std::to_string(i) + " 行给了 " +
                 std::to_string(rows[i].size()) + " 个";
          api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
          return uvcpp_db_status::BIND_FAILED;
        }
      }
    }

    int64_t total = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      const uvcpp_db_status bst = bind_all(stmt, rows[i].values(), err);
      if (!uvcpp_db_ok(bst)) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行绑定失败：" + *err;
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        if (affected) *affected = total;
        return bst;
      }
      rc = api().SQLExecute(stmt);
      // `SQL_NO_DATA` 对 `SQLExecute` 是"成功、没有行数"（见 `exec_succeeded()`）。
      if (!exec_succeeded(rc)) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) +
               " 行执行失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        if (affected) *affected = total;
        return uvcpp_db_status::EXEC_FAILED;
      }
      SQLLEN n = 0;
      if (SQL_SUCCEEDED(api().SQLRowCount(stmt, &n)) && n >= 0) {
        total += static_cast<int64_t>(n);
      }
    }
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    if (affected) *affected = total;
    return uvcpp_db_status::OK;
  }

  // ---- 保存点 ----
  //
  // ODBC 是**通用驱动**，保存点的语法属于**数据源**，不属于这个后端。所以
  // 这里按连接串里的驱动族分派，与 `last_insert_id()` 同一条判据来源（连接串
  // 文本，而不是连上之后问 `SQL_DBMS_NAME` —— 保存点语句随时可以发，没必要
  // 在 `open()` 里多一次往返，而且那个接口对 SQLite 一类驱动并不可靠）。
  //
  //   · SQL Server（含 FreeTDS）：`SAVE TRANSACTION [x]` / `ROLLBACK
  //     TRANSACTION [x]`，**没有** RELEASE。
  //   · SQLite / PostgreSQL（经 ODBC）：标准语法 `SAVEPOINT "x"` / `ROLLBACK TO
  //     SAVEPOINT "x"` / `RELEASE SAVEPOINT "x"`。
  //   · 其余数据源：认不出族，返回 `UNSUPPORTED` 并写明"是哪一层认不出" ——
  //     拿一份默认方言硬发，错的会是服务端那句语法错，而它会指向一个完全错误
  //     的方向（调用方会去改 SQL，而不是意识到这个数据源的方言没被覆盖）。
  uvcpp_db_status savepoint(const std::string& name, std::string* err) {
    const odbc_family fam = family();
    if (fam == kOdbcFamilyUnknown) return unknown_family("保存点", err);
    if (fam == kOdbcFamilySqlServer) {
      return execute("SAVE TRANSACTION " + bracket_identifier(name),
                     std::vector<uvcpp_db_value>(), nullptr, err);
    }
    return execute("SAVEPOINT " + double_quoted(name),
                   std::vector<uvcpp_db_value>(), nullptr, err);
  }

  uvcpp_db_status rollback_to(const std::string& name, std::string* err) {
    const odbc_family fam = family();
    if (fam == kOdbcFamilyUnknown) return unknown_family("回滚到保存点", err);
    if (fam == kOdbcFamilySqlServer) {
      return execute("ROLLBACK TRANSACTION " + bracket_identifier(name),
                     std::vector<uvcpp_db_value>(), nullptr, err);
    }
    return execute("ROLLBACK TO SAVEPOINT " + double_quoted(name),
                   std::vector<uvcpp_db_value>(), nullptr, err);
  }

  uvcpp_db_status release_savepoint(const std::string& name, std::string* err) {
    const odbc_family fam = family();
    if (fam == kOdbcFamilyUnknown) return unknown_family("释放保存点", err);
    if (fam == kOdbcFamilySqlServer) {
      *err = "SQL Server（经由 ODBC）没有 RELEASE SAVEPOINT —— 它的保存点"
             "没有「释放」这一步，只随事务结束（COMMIT / ROLLBACK）一起消失。"
             "这是 SQL Server 的能力边界，不是本模块没实现。";
      return uvcpp_db_status::UNSUPPORTED;
    }
    return execute("RELEASE SAVEPOINT " + double_quoted(name),
                   std::vector<uvcpp_db_value>(), nullptr, err);
  }

  /// 转义**内容**，不含两侧引号。
  ///
  /// ODBC 没有"转义一个字符串字面量"的接口 —— 转义规则取决于下面接的是哪个
  /// 数据源。所以这里按 SQL 标准的做法办：单引号翻倍，反斜杠**不动**。反斜杠是
  /// MySQL 的规矩，在 SQL Server / PostgreSQL 上改它就是**改变数据**（`a\n`
  /// 会存成 `an`）。
  ///
  /// 要绝对稳妥用 `query(sql, params, ...)` 的参数绑定 —— 那条路才是本模块推荐给
  /// 调用方的，`escape()` 只给"拼 DDL、拼 IN 列表"这类绕不开的场合。
  std::string escape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\'') out.push_back('\'');
      out.push_back(text[i]);
    }
    return out;
  }

  std::string quote_identifier(const std::string& ident) {
    // 引号字符来自 `SQLGetInfo`，不是写死的 —— 这正是"通用驱动"该有的样子：
    // SQL Server 报 `"`，有的数据源报 `` ` ``。
    //
    // 它是**串**而不是字符（ODBC 的类型就是串），虽然现实中总是单字符。所以
    // 两侧按整串包，内部的转义只在单字符时做 —— 多字符引号没有"翻倍"这个说法，
    // 硬编一种做法反而会在那种数据源上产生语法错的标识符。
    std::string out;
    out.reserve(ident.size() + 2 * quote_.size());
    out += quote_;
    if (quote_.size() == 1) {
      for (size_t i = 0; i < ident.size(); ++i) {
        if (ident[i] == quote_[0]) out += quote_;
        out.push_back(ident[i]);
      }
    } else {
      out += ident;
    }
    out += quote_;
    return out;
  }

  uvcpp_db_status table_names(std::vector<std::string>* out, std::string* err) {
    if (!out) {
      *err = "table_names 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    out->clear();

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;

    // SQLTables 的四组 (串, 长度) 依序是 目录 / 模式 / 表名 / **类型**。前三个给
    // NULL = 不过滤（当前库、全部模式、全部名字），只有第四组钉住。
    //
    // 顺序在这里是很容易写错的一处：把 "TABLE" 填到**表名**那一格（第三组）会让
    // 这个函数安静地只列出名字叫 "TABLE" 的表 —— 不报错，只是结果是空的。
    static const SQLWCHAR kTableType[] = {'T', 'A', 'B', 'L', 'E', 0};
    const SQLRETURN rc =
        api().SQLTablesW(stmt, nullptr, 0, nullptr, 0, nullptr, 0,
                   const_cast<SQLWCHAR*>(kTableType), SQL_NTS);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 列不出表：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    // 结果集是 TABLE_CAT / TABLE_SCHEM / TABLE_NAME / TABLE_TYPE / REMARKS，
    // 只取**表名**（不拼 `schema.table`），与另三个后端口径一致；套件钉的是
    // "刚建的表能被列出来"，拼上模式名会让它匹配不上。
    std::vector<std::string> names;
    for (;;) {
      const SQLRETURN fr = api().SQLFetch(stmt);
      if (fr == SQL_NO_DATA) break;
      if (!SQL_SUCCEEDED(fr)) {
        *err = "ODBC 取表名失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      bool is_null = false;
      std::string name;
      const uvcpp_db_status st = read_text_column(stmt, 3, &name, &is_null, err);
      if (!uvcpp_db_ok(st)) {
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return st;
      }
      if (!is_null && !name.empty()) names.push_back(name);
    }
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);

    // 排序去重放在本地做：SQLTables 的顺序由驱动决定，而同一个库在 msodbcsql 与
    // FreeTDS 下给出的顺序不一样 —— 那会让"同一份操作在四个后端得到同一份结果"
    // 在表清单这一项上破掉。另外多模式库里同名表会出现多次，也在这里收掉。
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    *out = std::move(names);
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status table_schema(const std::string& table, uvcpp_db_table* out,
                               std::string* err) {
    if (!out) {
      *err = "table_schema 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }

    // 主键列先单独取一份，下面标 key 用 —— SQLColumns 的结果里没有主键信息。
    std::vector<std::string> pk_columns;
    {
      SQLHSTMT pk = nullptr;
      if (uvcpp_db_ok(alloc_stmt(&pk, err))) {
        wstr wt(table);
        if (SQL_SUCCEEDED(api().SQLPrimaryKeysW(pk, nullptr, 0, nullptr, 0, wt.p(),
                                          wt.slen()))) {
          for (;;) {
            const SQLRETURN fr = api().SQLFetch(pk);
            if (fr == SQL_NO_DATA) break;
            if (!SQL_SUCCEEDED(fr)) break;
            bool is_null = false;
            std::string name;
            // 结果是 CAT/SCHEM/TABLE/COLUMN_NAME/KEY_SEQ/PK_NAME，列名在第 4 位。
            if (uvcpp_db_ok(read_text_column(pk, 4, &name, &is_null, err)) &&
                !is_null) {
              pk_columns.push_back(name);
            }
          }
        }
        api().SQLFreeHandle(SQL_HANDLE_STMT, pk);
      }
      // 取不到主键不是错误：视图与无主键的表都取不到，而它们照样有列。
    }

    SQLHSTMT stmt = nullptr;
    const uvcpp_db_status ast = alloc_stmt(&stmt, err);
    if (!uvcpp_db_ok(ast)) return ast;
    wstr wt(table);
    const SQLRETURN rc = api().SQLColumnsW(stmt, nullptr, 0, nullptr, 0, wt.p(),
                                     wt.slen(), nullptr, 0);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 取表结构失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    // 归一成四个后端共同的形状：name / type / nullable / key / default。
    // 列序号按 ODBC 3.x 的 SQLColumns 结果集定义（1 起）：
    //   4 COLUMN_NAME / 6 TYPE_NAME / 11 NULLABLE / 13 COLUMN_DEF
    out->clear();
    out->reset_columns({"name", "type", "nullable", "key", "default"});
    out->set_table_name(table);

    for (;;) {
      const SQLRETURN fr = api().SQLFetch(stmt);
      if (fr == SQL_NO_DATA) break;
      if (!SQL_SUCCEEDED(fr)) {
        *err = "ODBC 取表结构失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      bool null_name = false, null_type = false, null_def = false;
      std::string col_name, type_name, column_def;
      uvcpp_db_status st = read_text_column(stmt, 4, &col_name, &null_name, err);
      if (uvcpp_db_ok(st)) {
        st = read_text_column(stmt, 6, &type_name, &null_type, err);
      }
      if (uvcpp_db_ok(st)) {
        st = read_text_column(stmt, 13, &column_def, &null_def, err);
      }
      if (!uvcpp_db_ok(st)) {
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return st;
      }
      bool null_nullable = false;
      int64_t nullable = 0;
      st = read_scalar_int64(stmt, 11, &nullable, &null_nullable, err);
      if (!uvcpp_db_ok(st)) {
        api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
        return st;
      }

      const bool in_pk =
          std::find(pk_columns.begin(), pk_columns.end(), col_name) !=
          pk_columns.end();

      uvcpp_db_row& row = out->add_row();
      row.push(uvcpp_db_value(col_name));
      row.push(uvcpp_db_value(type_name));
      // NULLABLE 是 SQL_NO_NULLS(0) / SQL_NULLABLE(1) / SQL_NULLABLE_UNKNOWN(2)。
      // 未知按"可空"报：报 NO 会让调用方以为这列一定有值，报 YES 最多让人多判
      // 一次空 —— 两种错的代价不对称。
      row.push(uvcpp_db_value(nullable == SQL_NO_NULLS ? "NO" : "YES"));
      row.push(uvcpp_db_value(in_pk ? "PRI" : ""));
      row.push(null_def ? uvcpp_db_value() : uvcpp_db_value(column_def));
    }
    api().SQLFreeHandle(SQL_HANDLE_STMT, stmt);
    return uvcpp_db_status::OK;
  }

  void set_timeout_ms(int ms) {
    timeout_ms_ = ms > 0 ? ms : 0;
    // 登录超时单独一份：查询超时是每语句的，管不到 TCP 建连那一段。
    login_timeout_ms_ = ms > 0 ? ms : kDefaultTimeoutMs;
  }

 private:
  // -------------------------------------------------------------------------
  // 驱动族
  // -------------------------------------------------------------------------

  /// 打开时那条连接串指向的驱动族。`connection_text_` 只在 `open()` 成功之后
  /// 有效；没连上时按"认不出"处理 —— 保存点这几条语句本身要连接，真正的
  /// `NOT_CONNECTED` 由 `execute()` 那条路先报出来。
  odbc_family family() const {
    if (!dbc_) return kOdbcFamilyUnknown;
    return family_of(connection_text_);
  }

  /// 认不出方言时的统一出口。
  uvcpp_db_status unknown_family(const char* what, std::string* err) {
    *err = std::string("这个 ODBC 数据源的方言认不出来（") + what +
           "）：本后端按连接串里的 Driver= / DSN= 区分 SQL Server / SQLite / "
           "PostgreSQL 三族，认不出的数据源不拿默认方言硬发 —— 那种失败会指向"
           "服务端的语法错，而不是这里。";
    return uvcpp_db_status::UNSUPPORTED;
  }

  // -------------------------------------------------------------------------
  // 连接串
  // -------------------------------------------------------------------------

  /// 去掉首尾空白。`?readonly = 1` 这种写法也认 —— 连接串的键值常带空格。
  static std::string trimmed(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    return s.substr(b, e - b);
  }

  /// 在 `Key=Value;Key=Value` 里找一个键（大小写不敏感），节点里的值给调用方。
  /// 键与值两边的空白都去掉；没有这个键时返回 false。
  static bool find_option(const std::string& options, const char* key,
                          std::string* value) {
    size_t pos = 0;
    while (pos < options.size()) {
      size_t semi = options.find(';', pos);
      if (semi == std::string::npos) semi = options.size();
      const std::string item = options.substr(pos, semi - pos);
      const size_t eq = item.find('=');
      if (eq != std::string::npos &&
          equals_ci(trimmed(item.substr(0, eq)), key)) {
        if (value != nullptr) *value = trimmed(item.substr(eq + 1));
        return true;
      }
      pos = semi + 1;
    }
    return false;
  }

  /// 调用方有没有**显式申请**只读连接。
  ///
  /// 认两种写法，都是本后端自己的选项，不会进 ODBC 连接串：
  ///
  ///     ?readonly=1        ?readonly=true / yes / on
  ///     ?access_mode=readonly
  ///
  /// `readonly` 只把明确的否定（`0`/`false`/`no`/`off`）当成可写；空值与拼错的
  /// 值按**要只读**处理 —— 在这些键上，安全一侧是"读不了"而不是"写进去了"。
  /// `access_mode` 只认 `readonly`（与 ODBC 自己的枚举名一致），别的一律不管。
  static bool read_only_requested(const std::string& options) {
    std::string v;
    if (find_option(options, "readonly", &v)) {
      return !equals_ci(v, "0") && !equals_ci(v, "false") &&
             !equals_ci(v, "no") && !equals_ci(v, "off");
    }
    if (find_option(options, "access_mode", &v)) {
      return equals_ci(v, "readonly") || equals_ci(v, "read_only");
    }
    return false;
  }

  /// 去掉上面两个**本后端消费**的键，剩下的原样交给驱动管理器。
  ///
  /// 不剥掉的话，`?readonly=1` 会作为一个未知属性进 ODBC 连接串 —— Oracle 的
  /// 驱动会直接拒绝整个连接串，于是"申请只读"变成"连不上"，正好与这个选项的
  /// 用途相反。
  static std::string strip_backend_options(const std::string& options) {
    std::string out;
    size_t pos = 0;
    while (pos < options.size()) {
      size_t semi = options.find(';', pos);
      if (semi == std::string::npos) semi = options.size();
      const std::string item = options.substr(pos, semi - pos);
      const size_t eq = item.find('=');
      const std::string key =
          trimmed(eq == std::string::npos ? item : item.substr(0, eq));
      if (!equals_ci(key, "readonly") && !equals_ci(key, "access_mode")) {
        out += item;
        if (semi < options.size()) out += ';';
      }
      pos = semi + 1;
    }
    return out;
  }

  /// 把本模块的 URL 拼成一条 ODBC 连接串。
  ///
  /// 形状（`odbc://` 后面照旧是 `user:password@host:port/dbname?opts`）：
  ///
  ///     odbc://sa:pw@172.25.183.9:1433/SYSDB_GB38900
  ///     odbc://sa:pw@host/db?Driver=ODBC+Driver+17+for+SQL+Server
  ///     odbc:///DSN=我的数据源;Uid=u;Pwd=p        ← `?` 之后原样进串
  ///     odbc://user@host/db                        ← 不给口令 = Windows 集成认证
  ///
  /// 两条规矩：
  ///   * `?` 之后的原文**原样**进串，所以写 `?DSN=x`、`?Driver=y`，或写一整条
  ///     ODBC 串都行 —— 只有本后端自己消费的 `readonly` / `access_mode` 例外，
  ///     它们被剥掉（见 `strip_backend_options()`）；
  ///   * URL 里给出的 host/port/database/user/password 只在**串里还没有**同名键时
  ///     才补进去 —— 这样 `?Server=别的机器` 能盖掉 URL 里的 host，而不是出现两个
  ///     Server 键（ODBC 对重复键的行为各家不一，别赌）。
  std::string build_connection_string(const uvcpp_db_url& url) const {
    const std::vector<std::string> present = scan_keys(url.options);
    struct has_key {
      const std::vector<std::string>* keys;
      bool operator()(const char* key) const {
        for (size_t i = 0; i < keys->size(); ++i) {
          if (equals_ci((*keys)[i], key)) return true;
        }
        return false;
      }
    };
    const has_key has = {&present};

    std::vector<std::pair<std::string, std::string> > kv;
    if (!has("Server") && !url.host.empty()) {
      // `tcp:host,port` 是 SQL Server 官方驱动的写法；**FreeTDS 不认**：它把整串
      // 当成主机名去解析，于是报 `[01000] Unknown host machine name`
      // （本项目实测：`Server=tcp:127.0.0.1,1433` 连不上，改成 `Server=127.0.0.1`
      // + `Port=1433` 就通）。所以这里按驱动名分两种写法。
      if (driver_is_freetds(url.options)) {
        kv.push_back(std::make_pair(std::string("Server"), url.host));
        if (url.port) {
          kv.push_back(std::make_pair(std::string("Port"),
                                      std::to_string(url.port)));
        }
      } else {
        kv.push_back(std::make_pair(
            std::string("Server"),
            url.port ? "tcp:" + url.host + "," + std::to_string(url.port)
                     : "tcp:" + url.host));
      }
    }
    if (!has("Database") && !url.database.empty()) {
      kv.push_back(std::make_pair(std::string("Database"), url.database));
    }
    if (!has("Uid") && !has("User") && !url.user.empty()) {
      kv.push_back(std::make_pair(std::string("Uid"), url.user));
    }
    if (!has("Pwd") && !has("Password") && !url.password.empty()) {
      kv.push_back(std::make_pair(std::string("Pwd"), url.password));
    }

    const bool no_credentials = url.user.empty() && !has("Uid") && !has("User");
    if (no_credentials && !has("Trusted_Connection")) {
      // 不给账号 = 走 Windows 集成认证。这比"忘了填口令就报错"更好：集成认证本来
      // 就是同域部署下更该用的方式（没有口令进连接串，也就不会进日志）。
      kv.push_back(
          std::make_pair(std::string("Trusted_Connection"), std::string("yes")));
    }

    std::string out;
    for (size_t i = 0; i < kv.size(); ++i) {
      out += kv[i].first;
      out += "=";
      out += kv[i].second;
      out += ";";
    }

    // 默认驱动名。**只是默认**：`?Driver=` 或 `?DSN=` 一写就换掉，换成任何 ODBC
    // 数据源都行。选它当默认是因为本后端的主要用途是 SQL Server，而这个驱动名是
    // 微软在 Windows 与 Linux 上统一的正式名字。
    if (!has("DSN") && !has("Driver") && !has("FILEDSN")) {
      out += "Driver={ODBC Driver 18 for SQL Server};";
      if (!has("Encrypt")) {
        // 18 版默认强制加密，而内网库多半没配证书 —— 不显式关掉的话，使用者会先
        // 撞上一个"证书不受信任"的握手错误，然后去怀疑连接串写错了。
        out += "Encrypt=no;";
      }
    }

    // `?` 之后的原文最后追加。上面的 has() 已经保证这里不会与前面的键重名。
    //
    // 例外是本后端**自己消费**的两个键（`readonly` / `access_mode`，见
    // `read_only_requested()`）：它们被剥掉，不进驱动管理器的连接串。
    const std::string opts = strip_backend_options(url.options);
    if (!opts.empty()) {
      out += opts;
      if (out[out.size() - 1] != ';') out += ";";
    }
    return out;
  }

  /// `?Driver={FreeTDS}` 这种选项里是否点了 FreeTDS 驱动。
  /// 只看驱动名：别的键里出现 "freetds" 不算。
  static bool driver_is_freetds(const std::string& options) {
    std::string lower;
    lower.reserve(options.size());
    for (size_t i = 0; i < options.size(); ++i) {
      const char ch = options[i];
      lower += (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;
    }
    const size_t at = lower.find("driver=");
    if (at == std::string::npos) return false;
    return lower.find("freetds", at) != std::string::npos;
  }

  /// 报错里回显连接串时把口令抹掉 —— 连接串是会进日志的。
  static std::string redact(const std::string& conn) {
    static const char* const kKeys[] = {"Pwd=", "Password=", "PWD="};
    std::string out = conn;
    for (size_t k = 0; k < sizeof(kKeys) / sizeof(kKeys[0]); ++k) {
      size_t pos = 0;
      while ((pos = out.find(kKeys[k], pos)) != std::string::npos) {
        const size_t begin = pos + std::strlen(kKeys[k]);
        size_t end = out.find(';', begin);
        if (end == std::string::npos) end = out.size();
        out.replace(begin, end - begin, "***");
        pos = begin + 3;
      }
    }
    return out;
  }

  static bool equals_ci(const std::string& a, const char* b) {
    const size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
      char x = a[i], y = b[i];
      if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
      if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
      if (x != y) return false;
    }
    return true;
  }

  /// 从 `Key=Value;Key=Value` 里抠出键名。
  static std::vector<std::string> scan_keys(const std::string& options) {
    std::vector<std::string> keys;
    size_t pos = 0;
    while (pos < options.size()) {
      size_t semi = options.find(';', pos);
      if (semi == std::string::npos) semi = options.size();
      const std::string item = options.substr(pos, semi - pos);
      const size_t eq = item.find('=');
      if (eq != std::string::npos && eq > 0) {
        std::string key = item.substr(0, eq);
        while (!key.empty() &&
               (key[key.size() - 1] == ' ' || key[key.size() - 1] == '\t')) {
          key.erase(key.size() - 1);
        }
        if (!key.empty()) keys.push_back(key);
      }
      pos = semi + 1;
    }
    return keys;
  }

  // -------------------------------------------------------------------------
  // 句柄
  // -------------------------------------------------------------------------

  uvcpp_db_status open_env(std::string* err) {
    SQLRETURN rc = api().SQLAllocHandle(SQL_HANDLE_ENV, SQL_NULL_HANDLE, &env_);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "分配 ODBC 环境句柄失败（装了 ODBC 驱动管理器吗？）";
      return uvcpp_db_status::NO_DRIVER;
    }
    // 声明 ODBC 3.x 而不是驱动管理器的默认值：不声明时拿到的可能是 ODBC 2 的
    // 行为，而 SQLColumns / 诊断记录的形状在 ODBC 2 与 3 下不一样。
    rc = api().SQLSetEnvAttr(env_, SQL_ATTR_ODBC_VERSION,
                       reinterpret_cast<SQLPOINTER>(
                           static_cast<intptr_t>(SQL_OV_ODBC3)),
                       0);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "这个 ODBC 驱动管理器不接受 ODBC 3.x：" +
             odbc_diag(SQL_HANDLE_ENV, env_);
      release_env();
      return uvcpp_db_status::NO_DRIVER;
    }
    return uvcpp_db_status::OK;
  }

  void release_env() {
    if (env_) {
      api().SQLFreeHandle(SQL_HANDLE_ENV, env_);
      env_ = nullptr;
    }
  }

  void release_all() {
    if (dbc_) {
      api().SQLFreeHandle(SQL_HANDLE_DBC, dbc_);
      dbc_ = nullptr;
    }
    release_env();
  }

  uvcpp_db_status alloc_stmt(SQLHSTMT* out, std::string* err) {
    const SQLRETURN rc = api().SQLAllocHandle(SQL_HANDLE_STMT, dbc_, out);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "分配 ODBC 语句句柄失败：" + odbc_diag(SQL_HANDLE_DBC, dbc_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (timeout_ms_ > 0) {
      // SQL_ATTR_QUERY_TIMEOUT 的单位是**秒**，且"0 = 不超时"。不足一秒的取值
      // 向上取整成 1 —— 退成 0 会变成永不超时，那不是调用方要的。
      int secs = (timeout_ms_ + 999) / 1000;
      if (secs < 1) secs = 1;
      api().SQLSetStmtAttr(*out, SQL_ATTR_QUERY_TIMEOUT,
                     reinterpret_cast<SQLPOINTER>(static_cast<intptr_t>(secs)), 0);
    }
    return uvcpp_db_status::OK;
  }

  std::string query_identifier_quote() {
    SQLWCHAR buf[16];
    SQLSMALLINT len = 0;
    const SQLRETURN rc = api().SQLGetInfoW(dbc_, SQL_IDENTIFIER_QUOTE_CHAR, buf,
                                     sizeof(buf), &len);
    if (!SQL_SUCCEEDED(rc)) return "\"";

    // 取串用**结尾 NUL**，不用 `len`。
    //
    // `SQLGetInfo` 的 `len` 报的是**字节数**（W 形态也是），按"字符个数"用它就会
    // 把结尾那个 NUL 也当内容收进引号串里 —— 于是 `quote_` 从 1 个字符变成
    // 2 个（`"` 后面跟一个 NUL），下面 `quote_.size() == 1` 那条"内部引号翻倍"
    // 的分支再也进不去。症状是**静默**的：普通标识符照旧能拼（NUL 在驱动那头被
    // 截掉），一旦标识符里真有引号，拼出来的就是语法错的 SQL。实测：表名
    // `uvcpp_odd"name` 拼成 `"<NUL>uvcpp_odd"name"<NUL>`，驱动报 unrecognized
    // token；引号串 `"`（实测 `len=2` 字节）。
    //
    // 结尾 NUL 是规范保证的，而且"报字节数"和"报字符数"两种驱动都自洽 —— 比猜
    // `len` 的单位稳。
    size_t units = 0;
    while (units < sizeof(buf) / sizeof(buf[0]) && buf[units] != 0) ++units;
    if (units == 0) return "\"";  // 空串按标准走
    return to_utf8(buf, units);
  }

  // -------------------------------------------------------------------------
  // 执行
  // -------------------------------------------------------------------------

  /// 执行类调用点的成功判据：`SQL_NO_DATA` 也算成功。
  ///
  /// 只给 `SQLExecDirect` / `SQLExecute` 用，**不要**拿去判 `SQLFetch` 与
  /// `SQLMoreResults` —— 那里 `SQL_NO_DATA` 的意思是"没有更多行/结果集"，是循环
  /// 的结束条件，不是成功。所以这里写成显式函数而不是改 `SQL_SUCCEEDED` 宏：
  /// 宏在两个语境里含义恰好相反，一处改全局错。
  static bool exec_succeeded(SQLRETURN rc) {
    return rc == SQL_SUCCESS || rc == SQL_SUCCESS_WITH_INFO ||
           rc == SQL_NO_DATA;
  }

  uvcpp_db_status exec_on(SQLHSTMT stmt, const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          std::string* err) {
    // 执行路径把 `SQL_NO_DATA` 当成功，来由是实测的：FreeTDS 连 SQL Server 时，
    // `CREATE TABLE` / `DROP TABLE` 这类没有行数的 DDL 在服务端**执行成功**，却
    // 返回 `SQL_NO_DATA`(100)。原先用 `!SQL_SUCCEEDED(rc)` 判失败，于是建表/删表
    // 在 API 上全是 `ok:false`，而表实际上已经建好/删掉了 —— 调用方一重试就撞
    // "对象已存在"。ODBC 规范里 `SQL_NO_DATA` 对 `SQLExecDirect` / `SQLExecute`
    // 的含义本来就是"语句成功、没有行数"（判据见 `exec_succeeded()`）。
    //
    // 无参数走 SQLExecDirect：省一次 prepare，而且 DDL 在有些驱动上压根
    // prepare 不了（MySQL 那边为同一件事单独留了条裸通道，这里同理）。
    //
    // 但 SQL 里**有占位符**却一个参数都没给时不能走这条：裸执行下去，有的驱动把
    // 没绑的占位符当 NULL（`WHERE id = ?` 变 `WHERE id = NULL`，静默 0 行），有的
    // 报 "unbound parameters"（`EXEC_FAILED`）。两种都不是要的答案 —— 参数个数
    // 对不上是 `BIND_FAILED`，而且要**在执行之前**报出来。判据取"SQL 里有没有
    // `?`"这个保守扫描：它在字符串字面量里也会命中，代价只是多走一次 prepare，
    // 而漏判的代价是静默错数据（实测 sqliteodbc：0 个参数 + 1 个占位符，裸执行
    // 拿到的是 `EXEC_FAILED: unbound parameters in query`）。
    const bool may_bind = !params.empty() || sql.find('?') != std::string::npos;
    if (!may_bind) {
      wstr wsql(sql);
      const SQLRETURN rc = api().SQLExecDirectW(stmt, wsql.p(), wsql.len());
      if (!exec_succeeded(rc)) {
        *err = "ODBC 执行失败：" + odbc_diag(SQL_HANDLE_STMT, stmt) +
               "（SQL：" + sql_brief(sql) + "）";
        // 语法错 / 表不存在 / 对象名无效，ODBC 都在 execute 这一步报，而契约要求
        // 它们是 PREPARE_FAILED。判据取 SQLSTATE 前两位：42 类是语法与访问规则错
        // （42S02 表不存在、42S22 列不存在、42000 语法错）。
        const std::string state = odbc_sqlstate(SQL_HANDLE_STMT, stmt);
        return (state.size() >= 2 && state[0] == '4' && state[1] == '2')
                   ? uvcpp_db_status::PREPARE_FAILED
                   : uvcpp_db_status::EXEC_FAILED;
      }
      return uvcpp_db_status::OK;
    }

    wstr wsql(sql);
    SQLRETURN rc = api().SQLPrepareW(stmt, wsql.p(), wsql.len());
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 准备语句失败：" + odbc_diag(SQL_HANDLE_STMT, stmt) +
             "（SQL：" + sql_brief(sql) + "）";
      return uvcpp_db_status::PREPARE_FAILED;
    }

    // 占位符个数对不上要在**绑定之前**报出来。这个检查不是多余的：参数少给时有的
    // 驱动会把没绑的占位符当 NULL 用，于是 `WHERE id = ?` 变成 `WHERE id = NULL`，
    // 静默返回 0 行 —— 症状是"数据没了"，而不是"报错了"。
    SQLSMALLINT want = 0;
    rc = api().SQLNumParams(stmt, &want);
    if (SQL_SUCCEEDED(rc) && static_cast<size_t>(want) != params.size()) {
      *err = "参数个数对不上：SQL 里 " + std::to_string(want) + " 个占位符，传了 " +
             std::to_string(params.size()) + " 个";
      return uvcpp_db_status::BIND_FAILED;
    }

    const uvcpp_db_status bst = bind_all(stmt, params, err);
    if (!uvcpp_db_ok(bst)) return bst;

    rc = api().SQLExecute(stmt);
    // 与裸执行那条路同一条判据：DDL / 无行数语句在 FreeTDS 上返回
    // `SQL_NO_DATA`，那是成功。见 `exec_succeeded()`。
    if (!exec_succeeded(rc)) {
      *err = "ODBC 执行失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  /// 绑定全部参数。
  ///
  /// 文本一律送 `SQL_C_WCHAR`（理由见文件头坑二）。数值按各自的 C 类型送，让驱动
  /// 端做转换 —— 全送文本也能跑，但那样服务端拿不到类型信息，索引与隐式转换都会
  /// 退化。
  ///
  /// 这里有两处**静默**失败的坑，都踩过：
  ///
  /// 1. 缓冲是**每个参数一份**（`bound_`），不是一份共用。`SQLBindParameter` 只记
  ///    指针，共用一份的话最后绑的那个参数会把前面每个都覆盖掉 —— 实测四个参数
  ///    (1,2,'t0','uu0')/(11,12,'t1','uu1')… 全变成 (2,2,'t','u') 这类值，不报错。
  /// 2. `SQL_C_WCHAR` 的长度指示器单位是**字节**，不是字符。按字符给的症状是长文本
  ///    被砍掉一半（`floor(n/2)`）："张三" 存进去变成 "张"，`n` 个字符存 `n/2` 个。
  uvcpp_db_status bind_all(SQLHSTMT stmt,
                           const std::vector<uvcpp_db_value>& params,
                           std::string* err,
                           size_t stream_index = static_cast<size_t>(-1)) {
    // ★ 一次 resize 到位，然后在下面**只写元素、不增删**：`SQLBindParameter` 交出去
    // 的是 `&bound_[i]` 里那些成员的地址，绑定中途再分配会把它们全变成野指针。
    bound_.clear();
    bound_.resize(params.size());

    for (size_t i = 0; i < params.size(); ++i) {
      const uvcpp_db_value& v = params[i];
      bound_param& b = bound_[i];
      const SQLUSMALLINT index = static_cast<SQLUSMALLINT>(i + 1);
      SQLRETURN rc = SQL_SUCCESS;

      if (i == stream_index) {
        // `insert_stream()` 的那一格：告诉驱动“执行到这里会来要数据”，
        // 真正的字节在 `SQLParamData` / `SQLPutData` 里送。
        b.data_at_exec = static_cast<SQLLEN>(SQL_LEN_DATA_AT_EXEC(0));
        rc = api().SQLBindParameter(
            stmt, index, SQL_PARAM_INPUT, SQL_C_BINARY, SQL_LONGVARBINARY, 0, 0,
            nullptr, 0, &b.data_at_exec);
      } else if (v.is_null()) {
        // 空值的两个条件：C 类型随便（不读缓冲），长度指示器必须是 SQL_NULL_DATA。
        rc = api().SQLBindParameter(stmt, index, SQL_PARAM_INPUT, SQL_C_CHAR,
                              SQL_VARCHAR, 0, 0, nullptr, 0, &b.null_ind);
      } else {
        switch (v.type()) {
          case uvcpp_db_type::INT64:
            b.i64 = v.to_int64();
            rc = api().SQLBindParameter(stmt, index, SQL_PARAM_INPUT, SQL_C_SBIGINT,
                                  SQL_BIGINT, 0, 0, &b.i64, 0, nullptr);
            break;
          case uvcpp_db_type::UINT64:
            b.u64 = v.to_uint64();
            // 超 INT64_MAX 的 uint64 不能塞进 SQL_BIGINT —— 那会在服务端变成负数。
            // 本模块没有"无符号大整数"这种 SQL 参数类型，所以拒绝，而不是截断。
            if (b.u64 > static_cast<uint64_t>(INT64_MAX)) {
              *err = "第 " + std::to_string(i + 1) +
                     " 个参数是无符号数且超过 int64 上限，本模块不支持";
              return uvcpp_db_status::BIND_FAILED;
            }
            rc = api().SQLBindParameter(stmt, index, SQL_PARAM_INPUT, SQL_C_UBIGINT,
                                  SQL_BIGINT, 0, 0, &b.u64, 0, nullptr);
            break;
          case uvcpp_db_type::DOUBLE:
            b.dbl = v.to_double();
            rc = api().SQLBindParameter(stmt, index, SQL_PARAM_INPUT, SQL_C_DOUBLE,
                                  SQL_DOUBLE, 0, 0, &b.dbl, 0, nullptr);
            break;
          case uvcpp_db_type::BOOL:
            b.bit = v.to_bool() ? 1 : 0;
            rc = api().SQLBindParameter(stmt, index, SQL_PARAM_INPUT, SQL_C_BIT,
                                  SQL_BIT, 0, 0, &b.bit, 0, nullptr);
            break;
          case uvcpp_db_type::BLOB:
            b.bin = v.bytes();
            b.len = static_cast<SQLLEN>(b.bin.size());
            rc = api().SQLBindParameter(
                stmt, index, SQL_PARAM_INPUT, SQL_C_BINARY,
                b.bin.size() > 8000 ? SQL_LONGVARBINARY : SQL_VARBINARY,
                static_cast<SQLULEN>(b.bin.size()), 0,
                b.bin.empty() ? static_cast<SQLPOINTER>(&kEmptyByte)
                              : static_cast<SQLPOINTER>(&b.bin[0]),
                static_cast<SQLLEN>(b.bin.size()), &b.len);
            break;
          default: {  // TEXT / DATE / TIME / DATETIME
            b.text = to_sqlwchar(v.bytes());
            std::basic_string<SQLWCHAR>& w = b.text;
            // 第 5 个参数（ColumnSize）在 `SQL_C_WCHAR` 下按**字符**数给，第 8 个
            // （BufferLength）与指示器按**字节**数给 —— 两者的单位不一样，这正是
            // 上面坑 2 的来处。
            b.len = static_cast<SQLLEN>(w.size() * sizeof(SQLWCHAR));
            const bool long_text = w.size() > kMaxPlainChars;
            rc = api().SQLBindParameter(
                stmt, index, SQL_PARAM_INPUT, SQL_C_WCHAR,
                long_text ? SQL_WLONGVARCHAR : SQL_WVARCHAR,
                static_cast<SQLULEN>(w.size()), 0,
                w.empty() ? static_cast<SQLPOINTER>(&kEmptyWide)
                          : static_cast<SQLPOINTER>(&w[0]),
                static_cast<SQLLEN>(w.size() * sizeof(SQLWCHAR)), &b.len);
            break;
          }
        }
      }

      if (!SQL_SUCCEEDED(rc)) {
        *err = "绑定第 " + std::to_string(i + 1) + " 个参数失败：" +
               odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::BIND_FAILED;
      }
    }
    return uvcpp_db_status::OK;
  }

  // -------------------------------------------------------------------------
  // 取结果
  // -------------------------------------------------------------------------

  uvcpp_db_status fetch_all(SQLHSTMT stmt, uvcpp_db_table* out, std::string* err) {
    SQLSMALLINT column_count = 0;
    SQLRETURN rc = api().SQLNumResultCols(stmt, &column_count);
    if (!SQL_SUCCEEDED(rc)) {
      *err = "ODBC 取结果列数失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    // 先把每一列的名字与类型问清楚，再逐行走 SQLGetData（理由见文件头坑三）。
    std::vector<column_desc> cols(static_cast<size_t>(column_count));
    std::vector<std::string> names;
    names.reserve(static_cast<size_t>(column_count));

    for (SQLSMALLINT i = 0; i < column_count; ++i) {
      SQLWCHAR name_buf[256];
      SQLSMALLINT name_len = 0;
      SQLSMALLINT data_type = SQL_UNKNOWN_TYPE;
      SQLULEN column_size = 0;
      SQLSMALLINT decimal_digits = 0;
      SQLSMALLINT nullable = SQL_NULLABLE_UNKNOWN;
      rc = api().SQLDescribeColW(
          stmt, static_cast<SQLUSMALLINT>(i + 1), name_buf,
          static_cast<SQLSMALLINT>(sizeof(name_buf) / sizeof(name_buf[0]) - 1),
          &name_len, &data_type, &column_size, &decimal_digits, &nullable);
      if (!SQL_SUCCEEDED(rc)) {
        *err = "ODBC 取列描述失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      column_desc& ci = cols[static_cast<size_t>(i)];
      // name_len 可能超过缓冲（列名超 255 字符），那样拿到的是截断的名字 —— 记在
      // 注释里而不加一段重取逻辑：256 字符的列名在真实库里不存在。
      ci.name = to_utf8(name_buf, static_cast<size_t>(name_len));
      ci.data_type = data_type;
      ci.nullable = nullable;
      ci.size = column_size;
      ci.decimal_digits = decimal_digits;
      // 驱动自己的类型名：`SQL_DESC_TYPE_NAME`（= 老接口的 `SQL_COLUMN_TYPE_NAME`）。
      // 取不到不算错误 —— 有些驱动对表达式列不给名字，那时由
      // `odbc_type_name()` 按 SQL 标准类型兜底。
      {
        SQLWCHAR type_buf[128];
        SQLSMALLINT type_len = 0;
        SQLLEN type_num = 0;
        const SQLRETURN trc = api().SQLColAttributeW(
            stmt, static_cast<SQLUSMALLINT>(i + 1), SQL_DESC_TYPE_NAME,
            type_buf,
            static_cast<SQLSMALLINT>(sizeof(type_buf) / sizeof(type_buf[0]) - 1),
            &type_len, &type_num);
        if (SQL_SUCCEEDED(trc) && type_len > 0) {
          ci.type_name = to_utf8(type_buf, static_cast<size_t>(type_len));
        }
      }
      names.push_back(ci.name);
    }
    out->reset_columns(std::move(names));

    for (;;) {
      rc = api().SQLFetch(stmt);
      if (rc == SQL_NO_DATA) break;
      if (!SQL_SUCCEEDED(rc)) {
        *err = "ODBC 取行失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      uvcpp_db_row& row = out->add_row();
      for (size_t i = 0; i < cols.size(); ++i) {
        const uvcpp_db_status st =
            cell_value(stmt, static_cast<SQLUSMALLINT>(i + 1), cols[i], &row,
                       err);
        if (!uvcpp_db_ok(st)) return st;
      }
    }

    // 一条语句可能带多个结果集（存储过程里中途再 SELECT 一次就是）。契约只描述
    // "一个结果表"，所以只取第一个，但要把剩下的**丢掉**，否则下一次在同一句柄上
    // 执行会撞上"还有未读结果"。
    while (SQL_SUCCEEDED(api().SQLMoreResults(stmt))) {
      // 空转，直到没有更多结果集
    }

    // 注意：SELECT 不设 `affected_rows`（与 pgsql 后端的 query 路径一致，那里只有
    // `execute` 的出参才带行数）。套件钉的是同一份操作在四个后端上得到同一份结果，
    // 这里单独多填一项就会破。
    return uvcpp_db_status::OK;
  }

  /// 读一个定长 C 类型。`buf`/`len` 由调用方按目标类型给。
  /// 返回 false 表示这次 SQLGetData 真出错了（不是 NULL）。
  bool read_fixed(SQLHSTMT stmt, SQLUSMALLINT col, SQLSMALLINT c_type, void* buf,
                  size_t len, bool* is_null) {
    SQLLEN ind = 0;
    const SQLRETURN rc = api().SQLGetData(stmt, col, c_type, buf, len, &ind);
    if (rc == SQL_NO_DATA || ind == SQL_NULL_DATA) {
      *is_null = true;
      return true;
    }
    if (!SQL_SUCCEEDED(rc)) return false;
    *is_null = false;
    return true;
  }

  /// 取一格的 `int64`。给自增 id 与表结构里的 NULLABLE 用 —— 都是单列单值。
  uvcpp_db_status read_scalar_int64(SQLHSTMT stmt, SQLUSMALLINT col, int64_t* out,
                                    bool* is_null, std::string* err) {
    SQLBIGINT v = 0;
    if (read_fixed(stmt, col, SQL_C_SBIGINT, &v, sizeof(v), is_null)) {
      if (!*is_null) *out = static_cast<int64_t>(v);
      return uvcpp_db_status::OK;
    }
    // 撞上"这列不是数值"时退回文本再解析。
    bool text_null = false;
    std::string text;
    const uvcpp_db_status st = read_text_column(stmt, col, &text, &text_null, err);
    if (!uvcpp_db_ok(st)) return st;
    if (text_null) {
      *is_null = true;
      return uvcpp_db_status::OK;
    }
    *is_null = false;
    *out = static_cast<int64_t>(std::strtoll(text.c_str(), nullptr, 10));
    return uvcpp_db_status::OK;
  }

  /// 取一格的文本。分块循环，所以再长的文本也不会被截断。
  ///
  /// 空串与 NULL 在这里分得很清：NULL 是 `ind == SQL_NULL_DATA`，空串是读到了内容
  /// 而长度为 0。契约里"空串不是 NULL"落到的就是这一行。
  uvcpp_db_status read_text_column(SQLHSTMT stmt, SQLUSMALLINT col,
                                   std::string* out, bool* is_null,
                                   std::string* err) {
    std::basic_string<SQLWCHAR> acc;
    SQLWCHAR buf[kChunk];
    for (;;) {
      SQLLEN ind = 0;
      const SQLRETURN rc =
          api().SQLGetData(stmt, col, SQL_C_WCHAR, buf, sizeof(buf), &ind);
      if (rc == SQL_NO_DATA) break;
      if (ind == SQL_NULL_DATA) {
        *is_null = true;
        out->clear();
        return uvcpp_db_status::OK;
      }
      if (!SQL_SUCCEEDED(rc) && rc != SQL_SUCCESS_WITH_INFO) {
        *err = "ODBC 取列值失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      // SQL_C_WCHAR 时 ind 报的是**字节数**（这是 ODBC 里唯一按字节报长度的
      // 地方），换算成字符个数的锅在这里背 —— 直接把 ind 当字符数用，结果会
      // 少一半，而且中文越长错得越明显。
      //
      // 还有第二件事：`ind` 是**整个值**的字节数，不是这一块拿到的；而驱动在
      // 填满缓冲时**不会**用光最后一个单元 —— 它要给结尾 NUL 留位置。所以一块
      // 最多装 `kChunk - 1` 个数据单元，按 `kChunk` 夹会多收一个，把那个 NUL
      // 当成数据。实测（sqliteodbc，3000 字符、缓冲 2048 单元）：第 0 块报
      // `ind=6000` 却只写了 2047 个数据单元 + NUL；按 `ind/宽度` 记成 2048，
      // 最后读出来 3001 个字符，**尾巴上多一个 0x00 字节**。
      size_t chars = static_cast<size_t>(ind) / sizeof(SQLWCHAR);
      if (chars > kChunk - 1) chars = kChunk - 1;
      acc.append(buf, chars);
      if (rc == SQL_SUCCESS) break;
      // SQL_SUCCESS_WITH_INFO = 还有下一块
    }
    *is_null = false;
    *out = to_utf8(acc.empty() ? nullptr : acc.data(), acc.size());
    return uvcpp_db_status::OK;
  }

  /// 取一格的二进制。同样分块。
  uvcpp_db_status read_binary_column(SQLHSTMT stmt, SQLUSMALLINT col,
                                     std::string* out, bool* is_null,
                                     std::string* err) {
    out->clear();
    unsigned char buf[kChunk];
    for (;;) {
      SQLLEN ind = 0;
      const SQLRETURN rc =
          api().SQLGetData(stmt, col, SQL_C_BINARY, buf, sizeof(buf), &ind);
      if (rc == SQL_NO_DATA) break;
      if (ind == SQL_NULL_DATA) {
        *is_null = true;
        return uvcpp_db_status::OK;
      }
      if (!SQL_SUCCEEDED(rc) && rc != SQL_SUCCESS_WITH_INFO) {
        *err = "ODBC 取二进制列失败：" + odbc_diag(SQL_HANDLE_STMT, stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      // 与文本相反：SQL_C_BINARY 时 ind 就是字节数，而且内容可能带 0x00，
      // 所以只能按长度收，不能靠 strlen。
      size_t bytes = static_cast<size_t>(ind);
      if (bytes > kChunk) bytes = kChunk;
      out->append(reinterpret_cast<const char*>(buf), bytes);
      if (rc == SQL_SUCCESS) break;
    }
    *is_null = false;
    return uvcpp_db_status::OK;
  }

  /// 一格的 ODBC 类型 -> `uvcpp_db_value`。分类口径与另三个后端对齐（共用套件钉住
  /// 的就是这件事），只有三处是 ODBC 特有的：
  ///
  /// * **定长（DECIMAL/NUMERIC）读成 `DECIMAL`** —— 原始文本 + `DecimalDigits`
  ///   作 scale，与 MySQL/PG 一致：字符串通道本来就不丢精度。要数值近似值用
  ///   `to_double()`，要精确的账用 `to_text()` / `bytes()`；
  /// * **SQL Server 的 `datetimeoffset`**（`SQL_TYPE_TIMESTAMP_WITH_TIMEZONE`）
  ///   读成 `TIMESTAMP_TZ`：文本里有偏移，解成 epoch 微秒。认不出偏移时退回文本；
  /// * **日期时间不交给驱动格式化**，拿 `SQL_DATE_STRUCT` 自己拼 `"YYYY-MM-DD"`。
  ///   让驱动格式化的话，同一个 timestamp 在 msodbcsql 与 FreeTDS 下会给出不同的
  ///   小数位与分隔符，而契约要求四个后端的文本形态逐字节相同。
  uvcpp_db_status cell_value(SQLHSTMT stmt, SQLUSMALLINT col,
                             const column_desc& column, uvcpp_db_row* row,
                             std::string* err) {
    const SQLSMALLINT data_type = column.data_type;
    bool is_null = false;
    switch (data_type) {
      case SQL_BIT: {
        unsigned char b = 0;
        if (read_fixed(stmt, col, SQL_C_BIT, &b, sizeof(b), &is_null)) {
          row->push(is_null ? uvcpp_db_value() : uvcpp_db_value(b != 0));
          return uvcpp_db_status::OK;
        }
        break;
      }
      case SQL_TINYINT:
      case SQL_SMALLINT:
      case SQL_INTEGER:
      case SQL_BIGINT: {
        int64_t v = 0;
        const uvcpp_db_status st = read_scalar_int64(stmt, col, &v, &is_null, err);
        if (!uvcpp_db_ok(st)) return st;
        row->push(is_null ? uvcpp_db_value() : uvcpp_db_value(v));
        return uvcpp_db_status::OK;
      }
      case SQL_REAL:
      case SQL_FLOAT:
      case SQL_DOUBLE: {
        double d = 0.0;
        if (read_fixed(stmt, col, SQL_C_DOUBLE, &d, sizeof(d), &is_null)) {
          row->push(is_null ? uvcpp_db_value() : uvcpp_db_value(d));
          return uvcpp_db_status::OK;
        }
        break;
      }
      case SQL_DECIMAL:
      case SQL_NUMERIC: {
        // 文本形态 + 声明的 DecimalDigits —— 字符串通道不丢精度，`to_double()`
        // 才丢。与 PG 的 `numeric`、MySQL 的 `DECIMAL` 走同一个标签。
        bool text_null = false;
        std::string text;
        const uvcpp_db_status st =
            read_text_column(stmt, col, &text, &text_null, err);
        if (!uvcpp_db_ok(st)) return st;
        if (text_null) {
          row->push(uvcpp_db_value());
        } else {
          const int scale = column.decimal_digits > 0
                                ? static_cast<int>(column.decimal_digits)
                                : -1;
          // precision 不单独给：`SQLDescribeColW` 的 `ColumnSize` 是十进制位数
          // （精度），但它对表达式列/驱动方言不总是可信；-1 表示"不知道"，
          // 比报一个错的强。
          row->push(uvcpp_db_value::decimal(text, -1, scale));
        }
        return uvcpp_db_status::OK;
      }
      case SQL_BINARY:
      case SQL_VARBINARY:
      case SQL_LONGVARBINARY: {
        std::string bytes;
        const uvcpp_db_status st =
            read_binary_column(stmt, col, &bytes, &is_null, err);
        if (!uvcpp_db_ok(st)) return st;
        row->push(is_null ? uvcpp_db_value() : uvcpp_db_value::blob(bytes));
        return uvcpp_db_status::OK;
      }
      case SQL_TYPE_DATE:
      case SQL_DATE: {
        SQL_DATE_STRUCT ds;
        std::memset(&ds, 0, sizeof(ds));
        if (read_fixed(stmt, col, SQL_C_TYPE_DATE, &ds, sizeof(ds), &is_null)) {
          row->push(is_null ? uvcpp_db_value()
                            : uvcpp_db_value::date(format_date(ds)));
          return uvcpp_db_status::OK;
        }
        break;
      }
      case SQL_TYPE_TIME:
      case SQL_TIME: {
        SQL_TIME_STRUCT ts;
        std::memset(&ts, 0, sizeof(ts));
        if (read_fixed(stmt, col, SQL_C_TYPE_TIME, &ts, sizeof(ts), &is_null)) {
          row->push(is_null ? uvcpp_db_value()
                            : uvcpp_db_value::time(format_time(ts)));
          return uvcpp_db_status::OK;
        }
        break;
      }
      case kSqlSsTime2: {
        // 微软私有的 `time(n)`。不用 `SQL_C_TYPE_TIME` 转：整秒的值它能转
        // （实测 FreeTDS 给 12/34/56），但**带小数**的值直接返回
        // `SQL_NO_DATA`（实测），而 `SQL_NO_DATA` 与 `SQL_NULL_DATA` 在这一格
        // 必须分开判 —— 借 `read_fixed()` 会把它读成 NULL。`SQL_SS_TIME2_STRUCT`
        // 也不能用：unixODBC 的公共头里没有这个结构。
        //
        // 所以统一走文本通道，再按 `trim_time_fraction()` 的口径裁小数：
        // 值本身带非零小数时原样保留（不丢数据），整秒时才裁成 `HH:MM:SS`。
        bool text_null = false;
        std::string text;
        const uvcpp_db_status st =
            read_text_column(stmt, col, &text, &text_null, err);
        if (!uvcpp_db_ok(st)) return st;
        row->push(text_null ? uvcpp_db_value()
                            : uvcpp_db_value::time(trim_time_fraction(text)));
        return uvcpp_db_status::OK;
      }
      case SQL_TYPE_TIMESTAMP:
      case SQL_TIMESTAMP: {
        SQL_TIMESTAMP_STRUCT ts;
        std::memset(&ts, 0, sizeof(ts));
        if (read_fixed(stmt, col, SQL_C_TYPE_TIMESTAMP, &ts, sizeof(ts),
                       &is_null)) {
          row->push(is_null ? uvcpp_db_value()
                            : uvcpp_db_value::datetime(format_timestamp(ts)));
          return uvcpp_db_status::OK;
        }
        break;
      }
      default:
        break;
    }

    // 其余一律按文本收：`uniqueidentifier`、`xml`、`json`、`datetimeoffset`
    // 与各家私有的字符串类型都落在这里，走 SQL_C_WCHAR 都能拿到人读的形态。
    bool text_null = false;
    std::string text;
    const uvcpp_db_status st = read_text_column(stmt, col, &text, &text_null, err);
    if (!uvcpp_db_ok(st)) return st;
    if (text_null) {
      row->push(uvcpp_db_value());
      return uvcpp_db_status::OK;
    }
    // 驱动报了类型名时按名字认富类型（ODBC 的标准类型号里没有 "json" /
    // "datetimeoffset"；SQL Server 的 ODBC 驱动把这两个都报成
    // `SQL_WVARCHAR` 一类的字符串类型，只有 `SQL_DESC_TYPE_NAME` 分得开）。
    std::string lower_name = column.type_name;
    for (size_t k = 0; k < lower_name.size(); ++k) {
      if (lower_name[k] >= 'A' && lower_name[k] <= 'Z') {
        lower_name[k] = static_cast<char>(lower_name[k] - 'A' + 'a');
      }
    }
    if (lower_name == "json" || lower_name == "jsonb") {
      row->push(uvcpp_db_value::json(text));
      return uvcpp_db_status::OK;
    }
    if (lower_name == "datetimeoffset" || lower_name == "timestamptz" ||
        lower_name == "timestamp with time zone") {
      int64_t us = 0;
      int off = 0;
      std::string canonical;
      if (parse_timestamp_tz(text, &us, &off, &canonical)) {
        row->push(uvcpp_db_value::timestamp_tz(us, off, canonical));
      } else {
        row->push(uvcpp_db_value(text));
      }
      return uvcpp_db_status::OK;
    }
    row->push(uvcpp_db_value(text));
    return uvcpp_db_status::OK;
  }

  /// 定长文本 -> int64 或 double。判据与 pgsql 的 `value_from_pg` 的 numeric 分支
  /// 逐字相同，这样同一个 DECIMAL 列在两个后端上得到同一个类型标签。
  static uvcpp_db_value numeric_value(const std::string& text) {
    if (text.find_first_of(".eE") == std::string::npos) {
      errno = 0;
      char* end = nullptr;
      const long long v = std::strtoll(text.c_str(), &end, 10);
      if (errno == 0 && end && *end == '\0') {
        return uvcpp_db_value(static_cast<int64_t>(v));
      }
    }
    return uvcpp_db_value(std::strtod(text.c_str(), nullptr));
  }

  static std::string format_date(const SQL_DATE_STRUCT& d) {
    char buf[32];
    uvcpp_snprintf(buf, sizeof(buf), "%04d-%02d-%02d", static_cast<int>(d.year),
                  static_cast<int>(d.month), static_cast<int>(d.day));
    return std::string(buf);
  }

  /// `column_desc` 里那段"按 dty 给一个稳定的类型名"的 ODBC 侧对应物。
  /// 驱动自己报了 `SQL_DESC_TYPE_NAME` 就用它的；没报时按 SQL 标准类型号
  /// 兜底。都没有时给空串（= 后端没报），不编。
  static std::string odbc_type_name(const column_desc& c) {
    if (!c.type_name.empty()) return c.type_name;
    switch (c.data_type) {
      case SQL_BIT: return "bit";
      case SQL_TINYINT: return "tinyint";
      case SQL_SMALLINT: return "smallint";
      case SQL_INTEGER: return "integer";
      case SQL_BIGINT: return "bigint";
      case SQL_REAL: return "real";
      case SQL_FLOAT: return "float";
      case SQL_DOUBLE: return "double";
      case SQL_DECIMAL: return "decimal";
      case SQL_NUMERIC: return "numeric";
      case SQL_TYPE_DATE: return "date";
      case SQL_TYPE_TIME: return "time";
      case kSqlSsTime2: return "time";
      case SQL_TYPE_TIMESTAMP: return "timestamp";
      case SQL_BINARY: return "binary";
      case SQL_VARBINARY: return "varbinary";
      case SQL_LONGVARBINARY: return "blob";
      case SQL_CHAR: return "char";
      case SQL_VARCHAR: return "varchar";
      case SQL_WCHAR: return "nchar";
      case SQL_WVARCHAR: return "nvarchar";
      case SQL_LONGVARCHAR: return "text";
      case SQL_WLONGVARCHAR: return "ntext";
      default: return std::string();
    }
  }

  /// 把 `native_type_name()` 挂到刚取到的值上（NULL 也挂 —— "这一列是什么"
  /// 与"这一格有没有值"是两件事）。
  static void tag_native_type(const column_desc& column, uvcpp_db_value* v) {
    v->set_native_type_name(odbc_type_name(column));
  }

  static std::string format_time(const SQL_TIME_STRUCT& t) {
    char buf[32];
    uvcpp_snprintf(buf, sizeof(buf), "%02d:%02d:%02d", static_cast<int>(t.hour),
                  static_cast<int>(t.minute), static_cast<int>(t.second));
    return std::string(buf);
  }

  static std::string format_timestamp(const SQL_TIMESTAMP_STRUCT& t) {
    char buf[48];
    // 小数秒**丢掉**：另三个后端的 DATETIME 形态就是秒级
    // （`"YYYY-MM-DD HH:MM:SS"`），这里多带几位小数会让同一个值在四个后端上
    // 文本形态不一致。要小数秒的场合得显式 CAST 成字符串自己取。
    uvcpp_snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                  static_cast<int>(t.year), static_cast<int>(t.month),
                  static_cast<int>(t.day), static_cast<int>(t.hour),
                  static_cast<int>(t.minute), static_cast<int>(t.second));
    return std::string(buf);
  }

  uvcpp_db_status end_tran(SQLSMALLINT how, std::string* err) {
    if (!dbc_) {
      *err = "ODBC 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!in_transaction_) {
      *err = "没有开着的事务";
      return uvcpp_db_status::EXEC_FAILED;
    }
    const SQLRETURN rc = api().SQLEndTran(SQL_HANDLE_DBC, dbc_, how);
    if (!SQL_SUCCEEDED(rc)) {
      *err = std::string("ODBC ") + (how == SQL_COMMIT ? "提交" : "回滚") +
             "失败：" + odbc_diag(SQL_HANDLE_DBC, dbc_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    // 回到自动提交，下一次 begin 才能重新关一次。
    api().SQLSetConnectAttr(dbc_, SQL_ATTR_AUTOCOMMIT,
                      reinterpret_cast<SQLPOINTER>(
                          static_cast<intptr_t>(SQL_AUTOCOMMIT_ON)),
                      0);
    in_transaction_ = false;
    return uvcpp_db_status::OK;
  }

  /// 这两条常量**每一位单独写**，不能用 `L"SELECT 1"` —— `L"..."` 的宽度是
  /// `wchar_t`（Linux 上 4 字节），而 `SQLWCHAR` 可能是 2 字节，那正好是文件头
  /// 坑一的翻版：在 unixODBC 上编译得过、跑起来全错。
  static const SQLWCHAR kPing[];
  /// SQL Server 的会话级自增值。**不是** `SCOPE_IDENTITY()` —— 理由见
  /// `last_insert_id()` 里那段量出来的注释。
  static const SQLWCHAR kSessionIdentity[];
  static const SQLWCHAR kLastInsertRowid[];
  static const SQLWCHAR kLastval[];

  SQLHENV env_ = nullptr;
  SQLHDBC dbc_ = nullptr;
  bool in_transaction_ = false;
  int timeout_ms_ = kDefaultTimeoutMs;
  int login_timeout_ms_ = kDefaultTimeoutMs;
  /// 标识符引号（`SQLGetInfo(SQL_IDENTIFIER_QUOTE_CHAR)` 的结果）。连上之前
  /// 按标准取 `"`。
  std::string quote_ = "\"";
  /// 打开时的连接串；用于按驱动族选择 last-insert-id 的 SQL。
  std::string connection_text_;

  /// 绑定缓冲。是成员而不是局部变量，因为 `SQLBindParameter` 只记指针、数据要活到
  /// `SQLExecute`。**先 `resize` 再绑**，绑定期间不许再让它重新分配（不要 `push_back`）
  /// —— 那会让已经交出去的指针全部失效。见 `bind_all`。
  std::vector<bound_param> bound_;
};

const SQLWCHAR odbc_driver::kPing[] = {'S', 'E', 'L', 'E', 'C', 'T',
                                       ' ', '1', 0};

const SQLWCHAR odbc_driver::kSessionIdentity[] = {
    'S', 'E', 'L', 'E', 'C', 'T', ' ', 'C', 'A', 'S', 'T', '(', '@', '@', 'I',
    'D', 'E', 'N', 'T', 'I', 'T', 'Y', ' ', 'A', 'S', ' ', 'B', 'I', 'G', 'I',
    'N', 'T', ')', 0};

const SQLWCHAR odbc_driver::kLastInsertRowid[] = {
    'S', 'E', 'L', 'E', 'C', 'T', ' ', 'l', 'a', 's', 't', '_', 'i', 'n', 's',
    'e', 'r', 't', '_', 'r', 'o', 'w', 'i', 'd', '(', ')', 0};

const SQLWCHAR odbc_driver::kLastval[] = {
    'S', 'E', 'L', 'E', 'C', 'T', ' ', 'l', 'a', 's', 't', 'v', 'a', 'l', '(', ')', 0};

std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_odbc() {
  return std::unique_ptr<uvcpp_db_driver>(new odbc_driver());
}

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE && UVCPP_DB_ODBC_ENABLE

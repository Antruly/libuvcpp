/**
 * @file src/db/uvcpp_db_pgsql.cpp
 * @brief PostgreSQL 后端。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 取值的形状由列的 **OID** 决定（`PQftype`），不看文字内容 —— 与另外两个后端
 * 保持一致：换连接串不该等于换数据库语义。参数一律以文本形式交给
 * `PQexecParams`（`paramFormats` 全 0），省掉一层二进制编码的来回。
 */
#include "db/uvcpp_db_driver.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE && UVCPP_DB_PGSQL_ENABLE

// `libpq-fe.h` 与"要哪些符号"都在这一个头里（清单与结构体各用一半）。
#include "db/uvcpp_db_pgsql_api.h"
#include "db/uvcpp_db_raw_internal.h"
#include "db/uvcpp_db_rich_types.h"

#if UVCPP_DB_RUNTIME_LOAD
#include "db/uvcpp_db_runtime_load.h"
#endif

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include <handle/uvcpp_loop.h>

namespace uvcpp {
namespace db_detail {

// ---------------------------------------------------------------------------
// 那 21 个符号从哪来 —— 与 MySQL 那边同一个形状，理由（`DT_NEEDED` 是加载期
// 解析的、链接器兜底在这条路上不存在）详见 `uvcpp_db_mysql.cpp` 同一处。
// ---------------------------------------------------------------------------
#if UVCPP_DB_RUNTIME_LOAD

namespace {

/// 候选名。带版本号的 soname 在前：`libpq.so` 那个符号链接属于 `-dev` 包，
/// 只装了 `libpq5` 的机器上没有它。Windows 与 macOS 侧没有 soname 这一套，
/// 用各自的惯例名（`libpq.dll` / `libpq.5.dylib`）。
const char* const kClientLibraryNames[] = {
#if defined(_WIN32)
    "libpq.dll",
    nullptr
#elif defined(__APPLE__)
    "libpq.5.dylib",
    "libpq.dylib",
    nullptr
#else
    "libpq.so.5",
    "libpq.so",
    nullptr
#endif
};

/// 逐个取符号，缺一个就整张表作废（理由见 MySQL 那边）。
bool bind_client_api(void* handle, pgsql_api* t, const char** missing) {
#define UVCPP_DB_PGSQL_BIND(name)                    \
  t->name = reinterpret_cast<decltype(t->name)>(     \
      uvcpp_db_lookup_symbol(handle, #name));        \
  if (t->name == nullptr) {                          \
    *missing = #name;                                \
    return false;                                    \
  }
  UVCPP_DB_PGSQL_SYMBOLS(UVCPP_DB_PGSQL_BIND)
#undef UVCPP_DB_PGSQL_BIND
  return true;
}

struct api_state {
  pgsql_api table;
  bool ok;
  std::string loaded_name;
  std::string error;
};

api_state load_client_api() {
  api_state st = {pgsql_api(), false, std::string(), std::string()};

  std::string tried;
  void* handle = uvcpp_db_open_client_library(kClientLibraryNames,
                                              "UVCPP_DB_PGSQL_LIBRARY", &tried,
                                              &st.loaded_name);
  if (handle == nullptr) {
    st.error =
        "加载 PostgreSQL 客户端库失败，试过这些名字都没打开：" + tried +
        "。装一份 libpq（Debian/Ubuntu 上是 libpq5，RHEL 系是 libpq，"
        "macOS 上 postgresql 的 libpq），或者把环境变量 UVCPP_DB_PGSQL_LIBRARY "
        "指到 libpq 的完整路径。只用 SQLite 的话不用管这一条。";
    return st;
  }

  const char* missing = nullptr;
  if (!bind_client_api(handle, &st.table, &missing)) {
    st.error = "PostgreSQL 客户端库 " + st.loaded_name + " 里缺少符号 " +
               missing + " —— 版本太旧或不是 libpq。";
    return st;
  }
  st.ok = true;
  return st;
}

api_state& client_api_state() {
  // 第一次真要用 PostgreSQL 时才加载，不是加载这份库的时候。理由同 MySQL 那边。
  static api_state st = load_client_api();
  return st;
}

}  // namespace

const pgsql_api& uvcpp_db_pgsql_api() { return client_api_state().table; }

const std::string& uvcpp_db_pgsql_load_error() {
  return client_api_state().error;
}

#else  // 直接链接

namespace {

#define UVCPP_DB_PGSQL_ADDR(name) &::name,
const pgsql_api kClientApi = {UVCPP_DB_PGSQL_SYMBOLS(UVCPP_DB_PGSQL_ADDR)};
#undef UVCPP_DB_PGSQL_ADDR

}  // namespace

const pgsql_api& uvcpp_db_pgsql_api() { return kClientApi; }

#endif  // UVCPP_DB_RUNTIME_LOAD

namespace {

/// 那把函数表，短名字。下面每一处对 libpq 的调用都写成 `api().PQxxx(...)`。
const pgsql_api& api() { return uvcpp_db_pgsql_api(); }

// PostgreSQL 的内置类型 OID。这些是**稳定值**，写死在 `pg_type.dat` 里、
// 从 PG 7 至今没变过，所以不需要带一份 `pg_type_d.h`（那是服务端头文件，
// 装 libpq 的机器上没有）。认不出来的 OID 一律当文本 —— libpq 本来就
// 以文本返回结果，所以"不认识"退化成"原样给字符串"永远是安全的。
const unsigned int kOidBool = 16;
const unsigned int kOidBytea = 17;
const unsigned int kOidInt8 = 20;
const unsigned int kOidInt2 = 21;
const unsigned int kOidInt4 = 23;
const unsigned int kOidOid = 26;
const unsigned int kOidFloat4 = 700;
const unsigned int kOidFloat8 = 701;
const unsigned int kOidNumeric = 1700;
const unsigned int kOidDate = 1082;
const unsigned int kOidTime = 1083;
const unsigned int kOidTimestamp = 1114;
const unsigned int kOidTimestamptz = 1184;
const unsigned int kOidJson = 114;        // `json`
const unsigned int kOidJsonb = 3802;      // `jsonb`
const unsigned int kOidInt2Array = 1005;  // `_int2`
const unsigned int kOidInt4Array = 1007;  // `_int4`
const unsigned int kOidInt8Array = 1016;  // `_int8`

/// `atttypmod` → (precision, scale)。PG 对 `numeric` 的存储是
/// `((precision << 16) | scale) + VARHDRSZ`（`VARHDRSZ` = 4）；**不是**
/// "`numeric` 列的 `-1` 表示没声明"。
void numeric_typmod(int typmod, int* precision, int* scale) {
  if (typmod < 0) {
    *precision = -1;
    *scale = -1;
    return;
  }
  const int v = typmod - 4;  // 扔掉 VARHDRSZ
  *precision = (v >> 16) & 0xffff;
  *scale = v & 0xffff;
}

/// OID → `pg_type.typname`，只覆盖本模块**认得出**的那些。认不出的返回
/// nullptr（调用方据此留空串 = "后端没报"）。
///
/// 内置类型的 OID 从 PG 7 至今没变（理由见上面那几个常量），所以不需要查
/// 系统表 —— 那要多一次往返，而 `native_type_name()` 只是给调用方排障用的。
const char* pg_type_name(unsigned int oid) {
  switch (oid) {
    case kOidBool: return "bool";
    case kOidBytea: return "bytea";
    case kOidInt8: return "int8";
    case kOidInt2: return "int2";
    case kOidInt4: return "int4";
    case kOidOid: return "oid";
    case kOidFloat4: return "float4";
    case kOidFloat8: return "float8";
    case kOidNumeric: return "numeric";
    case kOidDate: return "date";
    case kOidTime: return "time";
    case kOidTimestamp: return "timestamp";
    case kOidTimestamptz: return "timestamptz";
    case kOidJson: return "json";
    case kOidJsonb: return "jsonb";
    case kOidInt2Array: return "int2[]";
    case kOidInt4Array: return "int4[]";
    case kOidInt8Array: return "int8[]";
    default: return nullptr;
  }
}
int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/// 把一段字节编成 bytea 的**文本**形态，给 `PQexecParams` 当参数用。
///
/// 这一步不做的话，`uvcpp_db_value::blob("a\0b")` 会被当成裸文本发出去，
/// 服务端报 `invalid input syntax for type bytea` —— 也就是"三个后端里只有
/// PG 存不进二进制"。我们自己 `SET bytea_output = 'hex'`，所以坚持用 hex 形态
/// （十六进制是 `bytea_output` 的**输出**设置，但它同时是**输入**永远接受的一种
/// 形态，与那个设置无关）。
std::string encode_bytea(const std::string& bytes) {
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2 + 2);
  out.append("\\x");
  for (size_t i = 0; i < bytes.size(); ++i) {
    const unsigned char b = static_cast<unsigned char>(bytes[i]);
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0f]);
  }
  return out;
}

/// 反过来：把 libpq 给的 bytea 文本还原成字节。
///
/// **这一步是必须的**，而且是最容易漏的一处：驱动在 `open()` 里设了
/// `bytea_output = 'hex'`，于是文本协议下 BYTEA 读回来的是 `\x0001feff`
/// 这**十个 ASCII 字符**。把它们当字节交出去，调用方拿到的 blob 长度会是 10、
/// 内容是那串字符 —— 一条"不报错、数据全错"的路。
///
/// 两种形态都认：`\x` + 十六进制（我们自己设的），以及老式的 escape 形态
/// （`\\` 表示一个反斜杠、`\ooo` 表示八进制字节）。后者只在别人把
/// `bytea_output` 改成 `escape` 之后才会出现，但认它只要十来行，而不认它的
/// 后果是静默错数据。两样都不像时**原样返回**：宁可交出一段看得出来的 ASCII，
/// 也不在这里猜字节。
std::string decode_bytea(const std::string& text) {
  if (text.size() >= 2 && text[0] == '\\' && text[1] == 'x') {
    std::string out;
    out.reserve((text.size() - 2) / 2);
    for (size_t i = 2; i + 1 < text.size(); i += 2) {
      const int hi = hex_digit(text[i]);
      const int lo = hex_digit(text[i + 1]);
      if (hi < 0 || lo < 0) return text;  // 不是合法十六进制：原样返回
      out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
  }
  if (text.find('\\') == std::string::npos) return text;

  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\\' || i + 1 >= text.size()) {
      out.push_back(text[i]);
      continue;
    }
    if (text[i + 1] == '\\') {  // `\\` 是一个反斜杠
      out.push_back('\\');
      ++i;
      continue;
    }
    if (i + 3 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '3' &&
        text[i + 2] >= '0' && text[i + 2] <= '7' && text[i + 3] >= '0' &&
        text[i + 3] <= '7') {
      const int v = (text[i + 1] - '0') * 64 + (text[i + 2] - '0') * 8 +
                    (text[i + 3] - '0');
      out.push_back(static_cast<char>(v));
      i += 3;
      continue;
    }
    out.push_back(text[i]);  // 认不出来的转义：原样保留那个反斜杠
  }
  return out;
}

/// `strtoll`/`strtod` 要的是 NUL 结尾的 C 串，而 libpq 给的是 (指针, 长度)。
///
/// 数值列的文本很短（PG 的 `int8` 最多 20 个字符），所以短值就补在**调用方的栈
/// 缓冲**里，不碰堆；超过 64 个字符才回到 `std::string`（数值列到不了，留着是为了
/// 任何输入都正确）。
///
/// 改造前这里是无条件的 `const std::string text(data, len)`。**实测**（本仓入口的
/// async-db 形态，`limit=20` 的应答、6000 请求，判据是 `memcount` 的分配计数）：
/// 同一份入口二进制只换库，这一处连同 bool 与文本那两处一共省下 **17.0 次分配 /
/// 应答**（204.78 → 187.77，字节 130680.9 → 130161.7）。
///
/// 比"每格一次"少得多，原因值得记下来：**libstdc++ 的 SSO（15 个字符）**。短数值的
/// `std::string` 本来就不落堆，所以真正被省掉的只有超过阈值的那几格（`tags` 数组
/// 文本、较长的 `name`）—— 不是 180 次。这条改写剩下的价值在另外两处：去掉
/// "超过 15 个字符的数值列会突然落堆"这个悬崖（`numeric` 的长小数会踩到），以及
/// 每个格子少构造一次 `std::string`（180 次 SSO 构造 + 析构也不是免费的）。
class pg_num_text {
 public:
  pg_num_text(const char* data, size_t n) : p_(buf_) {
    if (n < sizeof buf_) {
      if (n != 0) std::memcpy(buf_, data, n);
      buf_[n] = '\0';
    } else {
      heap_.assign(data, n);  // 超长才走堆（数值列永不至此，留着是为了任何输入都对）
      p_ = heap_.c_str();
    }
  }
  const char* c_str() const { return p_; }

 private:
  char buf_[64];
  std::string heap_;
  const char* p_;
  pg_num_text(const pg_num_text&);
  pg_num_text& operator=(const pg_num_text&);
};

/// 按 OID 把**文本**（libpq 的返回形态）还原成合适的值。
///
/// 为什么不学旧实现"一律当 String"：本模块的后端必须是同一种手感 ——
/// 同一句 `SELECT age FROM t` 在 MySQL 上给出 int64、在 PG 上给出 text，
/// 调用方就得为每种后端写一遍分支，这正好抵消掉"换连接串就能换库"的意义。
/// 所以这里按 OID 做与 MySQL/SQLite 一致的分类。
///
/// 富类型（1.15.2 起）：
///
///   * `numeric`（DECIMAL）走 `uvcpp_db_type::DECIMAL`：**原始十进制文本**
///     原样保留、不做数值化，所以 `numeric(20,4)` 的 `12345678901234.5678`
///     一个字节都不会丢。precision/scale 来自列的 `atttypmod`（见
///     `fill_rows_into`）。`to_double()` 仍给近似值 —— 但金额不要走它。
///   * `timestamptz` 走 `TIMESTAMP_TZ`：文本里带偏移，解析成 epoch 微秒 +
///     偏移分钟。`timestamp`（无时区）仍是 `DATETIME`。
///   * `json` / `jsonb` 走 `JSON`，文本原样保留（jsonb 的键序/空白已由服务端
///     规范化，本层不再动）。
///   * 一维 `int2[]` / `int4[]` / `int8[]` 走 `ARRAY`；别的维度或元素类型退回
///     原始文本，类型名仍带在 `native_type_name()` 里。
///
/// 所有值的 `native_type_name()` 由调用方按列填（一列一次，不是一格一次）。
uvcpp_db_value value_from_pg(unsigned int oid, const char* data, int len,
                             int type_modifier = -1) {
  if (!data) return uvcpp_db_value();
  const size_t n = static_cast<size_t>(len < 0 ? 0 : len);
  switch (oid) {
    case kOidBool:
      // PG 的布尔文本是 't' / 'f'（也有 'true'/'false'/'1'/'0' 的输入形态）。
      // 逐字节比 —— 这里也曾经为了比三个字面量而先造一个 `std::string`。
      // 三个字面量里只有 "1" 短到 1 个字符，所以 `n == 1` 那一支要同时认 't'。
      return uvcpp_db_value((n == 1 && (data[0] == 't' || data[0] == '1')) ||
                            (n == 4 && std::memcmp(data, "true", 4) == 0));
    case kOidInt2:
    case kOidInt4:
    case kOidInt8:
    case kOidOid:
      return uvcpp_db_value(static_cast<int64_t>(
          std::strtoll(pg_num_text(data, n).c_str(), nullptr, 10)));
    case kOidFloat4:
    case kOidFloat8:
      return uvcpp_db_value(std::strtod(pg_num_text(data, n).c_str(), nullptr));
    case kOidNumeric: {
      // 定点列：原始文本原样保留（这是"不丢精度"的唯一做法）。precision /
      // scale 只来自服务端的 `atttypmod`；`SELECT 1.5::numeric` 这类表达式列
      // 没有 typmod，给 -1。
      int p = -1, s = -1;
      numeric_typmod(type_modifier, &p, &s);
      return uvcpp_db_value::decimal(std::string(data, n), p, s);
    }
    case kOidBytea:
      // `decode_bytea` 的注释里写了为什么不能直接把 text 当字节 ——
      // 这里拿到的就是 `\x0001feff` 这串字符。
      return uvcpp_db_value::blob(decode_bytea(std::string(data, n)));
    case kOidDate:
      return uvcpp_db_value::date(std::string(data, n));
    case kOidTime:
      return uvcpp_db_value::time(std::string(data, n));
    case kOidTimestamp:
      // 无时区的 `timestamp` 没有偏移可解析 —— 它本来就该是 DATETIME。
      return uvcpp_db_value::datetime(std::string(data, n));
    case kOidTimestamptz: {
      // `timestamptz` 的文本一定带偏移（`+00` / `+08` / `-05:30`）。
      int64_t us = 0;
      int off = 0;
      std::string canonical;
      const std::string text(data, n);
      if (parse_timestamp_tz(text, &us, &off, &canonical)) {
        return uvcpp_db_value::timestamp_tz(us, off, canonical);
      }
      // 认不出的形状（理论上不会发生）：原样保留文本，**不猜**时刻。
      return uvcpp_db_value(std::string(data, n));
    }
    case kOidJson:
    case kOidJsonb:
      return uvcpp_db_value::json(std::string(data, n));
    case kOidInt2Array:
    case kOidInt4Array:
    case kOidInt8Array: {
      std::vector<uvcpp_db_value> items;
      // 严格解析：任何不符（多维、文本元素、带引号）都退回原始文本 ——
      // "半个数组"比"一段字符串"更坏，因为前者看着像成功了。
      if (parse_pg_int_array(std::string(data, n), &items)) {
        return uvcpp_db_value::array(std::move(items));
      }
      return uvcpp_db_value(std::string(data, n));
    }
    default:
      // 文本列的值是要留下来的，所以这里建**一次**串，再**移**进值里
      // （`uvcpp_db_value(std::string&&)` 本来就存在）。改造前是先建 `text`
      // 再让 `uvcpp_db_value(const std::string&)` 拷一份 —— 第二次分配只在值
      // 超过 SSO 阈值时才真的发生，但那一次拷贝是无条件的。
      return uvcpp_db_value(std::string(data, n));
  }
}

/// `PQresult` 的 RAII。libpq 的每一个 `PGresult*` 都要 `PQclear`，而下面
/// 每一条分支（成功/失败/早退）都得清 —— 手写就会漏。
class pg_result {
 public:
  explicit pg_result(PGresult* r) : r_(r) {}
  ~pg_result() {
    if (r_) api().PQclear(r_);
  }
  PGresult* get() const { return r_; }
  bool ok() const { return r_ != nullptr; }
  ExecStatusType status() const {
    return r_ ? api().PQresultStatus(r_) : PGRES_FATAL_ERROR;
  }

 private:
  pg_result(const pg_result&);
  pg_result& operator=(const pg_result&);
  PGresult* r_;
};

/// `PGresult` 上的 SQLSTATE 翻成本模块的返回码。
///
/// 分界线是「服务端有没有接受这条语句」——返回码表里 `PREPARE_FAILED` 那一格
/// 的原文就是"SQL 语法错、表/列不存在"，而且明写了"裸通道也会把「没有这个表」
/// 报在这里"。PG 把这件事做得很干净：**42 类**（`syntax_error_or_access_rule_
/// violation`）就是这个意思，本机 16.15 上实测：
///
///     SELCT 1                        -> 42601  syntax_error
///     SELECT * FROM 不存在的表        -> 42P01  undefined_table
///     SELECT 不存在的列               -> 42703  undefined_column
///
/// 三个例外，都是"看着像 42 类、其实不是那个意思"：
///
///   * **42P02 `undefined_parameter`**：SQL 里引用了 `$1`，而调用方一个参数都
///     没给。这是**参数个数**不对，不是 SQL 写错 —— 归 `BIND_FAILED`。不摘出来
///     的话，"少给参数"会报成"SQL 有语法错"。
///   * **08P01 `protocol_violation`**：`PQexecParams` 是 Parse + Bind 两步，
///     参数个数与服务端数出来的对不上时，失败在 Bind 那一侧，报的就是它。
///     实测两种触发都是个数不对（2 个给 1 个占位、1 个给 0 个占位）。libpq
///     自己拼协议消息、不会发出格式错误的 Bind，所以这一号落到这条路上的含义
///     就是个数对不上 —— 而 PG 在这一点上**比 MySQL 强**：它是响亮地报错，
///     不是把多余的参数静默忽略。
///   * **42501 `insufficient_privilege`**：权限不足是执行时才判的（语句本身没
///     问题，是这个人不能跑它），返回码表把"权限不足"列在 `EXEC_FAILED` 那一格。
///
/// 其余的（22 类数据异常、23 类完整性约束、40 类事务回滚、55 类对象状态……）
/// 都是语句被接受了、跑起来才出事 —— 实测文本进 int 列 → 22P02、除零 → 22012。
uvcpp_db_status sqlstate_status(const char* sqlstate) {
  if (sqlstate == nullptr || std::strlen(sqlstate) < 2) {
    return uvcpp_db_status::EXEC_FAILED;
  }
  if (std::strcmp(sqlstate, "42P02") == 0 || std::strcmp(sqlstate, "08P01") == 0) {
    return uvcpp_db_status::BIND_FAILED;
  }
  if (std::strcmp(sqlstate, "42501") == 0) {
    return uvcpp_db_status::EXEC_FAILED;
  }
  // 42 类：`syntax_error_or_access_rule_violation`（SQL 标准里的类，不是
  // PG 私有的号段）。
  if (sqlstate[0] == '4' && sqlstate[1] == '2') {
    return uvcpp_db_status::PREPARE_FAILED;
  }
  return uvcpp_db_status::EXEC_FAILED;
}

/// 失败文案。`res` 为空时退到连接上的最后一条错误（同步与异步两条路共用）。
const char* pq_error_text(PGconn* conn, PGresult* res) {
  if (res != nullptr) {
    const char* m = api().PQresultErrorMessage(res);
    if (m && m[0]) return m;
  }
  return conn ? api().PQerrorMessage(conn) : "连接已关闭";
}


/// 把绑定参数编成 libpq 要的**文本**形态。
///
/// `storage` 里的每个串必须比 `values` 活得久 —— `values[i]` 是它的 `c_str()`。
/// 调用方把两个都放在自己的栈上，`PQexecParams` / `PQsendQueryParams` 都是**同步
/// 拷走**参数内容的（拼进连接自己的输出缓冲），所以函数返回之后就不需要它们了。
void encode_params(const std::vector<uvcpp_db_value>& params,
                   std::vector<std::string>* storage,
                   std::vector<const char*>* values) {
  storage->assign(params.size(), std::string());
  values->assign(params.size(), nullptr);
  for (size_t i = 0; i < params.size(); ++i) {
    if (params[i].is_null()) continue;  // nullptr = SQL NULL
    // BLOB 必须编成 bytea 的文本形态（`\x...`）再发；其余类型 `to_text()`
    // 就是服务端要的形态。
    (*storage)[i] = params[i].type() == uvcpp_db_type::BLOB
                        ? encode_bytea(params[i].bytes())
                        : params[i].to_text();
    (*values)[i] = (*storage)[i].c_str();
  }
}

/// `COPY` 文本格式（`COPY ... FROM STDIN`，**默认的 text 形态**）的字段转义。
///
/// 文本格式认的转义表（`COPY` 文档 "Text Format" 一节）：
///
///   `\t` `\n` `\r` `\\` `\b` `\f` `\v` —— 制表、换行、回车、反斜杠、退格、
///   换页、纵向制表；`\N` —— NULL；`\.` —— 数据结束（只有**行首**那两个字符
///   才算，而且我们不会往字段里塞 `.` 行首，所以不用处理）。
///
/// 不做转义的话：值里一个 `\t` 会把这一行拆成两列，一个 `\n` 会把一行拆成两行
/// —— PG 在 **CSV/text 的字段数不匹配**时报错（`missing data for column` /
/// `extra data after last expected column`），连带 `line N`，所以不转义的后果
/// 是"整批失败"而不是静默错数据；但这仍然让含制表符的正常文本根本导不进去。
///
/// BLOB（BYTEA）走 `\\x<hex>`：这是 `bytea` 的 hex 输入形态，与
/// `encode_bytea()` 同一套 —— 它在 `COPY` 的文本格式里也是对的（服务端对
/// `bytea` 列按 `\x…` 解析）。其它类型一律 `to_text()`。
void append_copy_field(std::string* out, const uvcpp_db_value& v) {
  if (v.is_null()) {
    out->append("\\N");
    return;
  }
  if (v.type() == uvcpp_db_type::BLOB) {
    const std::string hex = encode_bytea(v.bytes());
    for (size_t i = 0; i < hex.size(); ++i) {
      if (hex[i] == '\\') out->append("\\\\");
      else out->push_back(hex[i]);
    }
    return;
  }
  const std::string text = v.to_text();
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    switch (c) {
      case '\\': out->append("\\\\"); break;
      case '\t': out->append("\\t"); break;
      case '\n': out->append("\\n"); break;
      case '\r': out->append("\\r"); break;
      case '\b': out->append("\\b"); break;
      case '\f': out->append("\\f"); break;
      case '\v': out->append("\\v"); break;
      default: out->push_back(c); break;
    }
  }
}

/// 把一批行编成 `COPY ... FROM STDIN` 的文本格式。字段数与 `columns.size()`
/// 对不上时不写这一行、把下标写进 `bad_index` 并返回 false —— 与 MySQL 那条
/// 路同一个口径（这一行坏，不是 SQL 坏）。
bool encode_copy_rows(const std::vector<std::string>& columns,
                      const std::vector<uvcpp_db_params>& rows,
                      std::string* out, int64_t* bad_index) {
  out->clear();
  out->reserve(rows.size() * (columns.size() * 16 + 1));
  for (size_t r = 0; r < rows.size(); ++r) {
    if (rows[r].size() != columns.size()) {
      if (bad_index) *bad_index = static_cast<int64_t>(r);
      return false;
    }
    for (size_t c = 0; c < columns.size(); ++c) {
      if (c != 0) out->push_back('\t');
      append_copy_field(out, rows[r][c]);
    }
    out->push_back('\n');
  }
  return true;
}

/// 从 COPY 失败的 CONTEXT（`COPY uvcpp_x, line 3: "3	gamma"`）里抠出 `line N`
/// 的 N。抠不到给 -1。**N 是 1 基**，调用方负责减 1 换成 `rows` 的下标。
long parse_copy_line(const std::string& context) {
  const size_t at = context.find("line ");
  if (at == std::string::npos) return -1;
  const size_t num = at + 5;
  char* end = nullptr;
  const long v = std::strtol(context.c_str() + num, &end, 10);
  return end == context.c_str() + num ? -1 : v;
}

/// OID → 人读的类型名。只给 `call()` 的 UNSUPPORTED 文案用：OUT 参数的类型/// 不支持时，调用方需要知道**服务端实际报的是什么**，而不是只看到一句
/// "unsupported"。
std::string pg_type_name_string(unsigned int oid) {
  switch (oid) {
    case kOidBool: return "bool";
    case kOidBytea: return "bytea";
    case kOidInt8: return "int8";
    case kOidInt2: return "int2";
    case kOidInt4: return "int4";
    case kOidOid: return "oid";
    case kOidFloat4: return "float4";
    case kOidFloat8: return "float8";
    case kOidNumeric: return "numeric";
    case kOidDate: return "date";
    case kOidTime: return "time";
    case kOidTimestamp: return "timestamp";
    case kOidTimestamptz: return "timestamptz";
    default: break;
  }
    switch (oid) {
    case 25: return "text";
    case 1043: return "varchar";
    case 1042: return "bpchar";
    case 19: return "name";
    default: break;
  }
  return "oid " + std::to_string(oid);
}

/// `call()` 的 OUT 列：只认 int/double/text 三类（外加 NULL）。
///
/// **不**复用 `value_from_pg` 的"认不出来就当文本"：在网络那头被声明成 `date`
/// 的 OUT 参数当作字符串交给调用方，等于让它以为调用成功了 —— 而它拿到的是一段
/// 日期文本，类型标签却是 TEXT。这里的判据是白名单，认不出来的报 `UNSUPPORTED`
/// 并把 OID 的名字写进原因。
uvcpp_db_status pg_call_out_value(unsigned int oid, const char* data, int len,
                                  size_t index, uvcpp_db_value* out,
                                  std::string* err) {
  switch (oid) {
    case kOidInt2:
    case kOidInt4:
    case kOidInt8:
    case kOidOid:
    case kOidFloat4:
    case kOidFloat8:
    case kOidNumeric:
    case 25:    // text
    case 1042:  // bpchar
    case 1043:  // varchar
    case 19:    // name
      *out = value_from_pg(oid, data, len);
      return uvcpp_db_status::OK;
    default:
      *err = "第 " + std::to_string(index + 1) + " 个 OUT 参数的类型是 " +
             pg_type_name_string(oid) +
             "，本模块的 call() 只支持 int/double/string/NULL（其它类型请改用 "
             "query() 自己 SELECT）";
      return uvcpp_db_status::UNSUPPORTED;
  }
}

/// `call()` 的 IN 参数：只认 int/double/string/NULL。
///
/// 与 OUT 那一侧对称（见 `pg_call_out_value`）：BLOB 不在最小公倍数里。不做
/// 这个检查的话，`uvcpp_db_value::blob(...)` 会经 `to_text()` 变成一串原始字节
/// 发出去，在文本协议下**看起来像成功**，而服务端存进去的是另一回事。
inline uvcpp_db_status check_call_in_value(const uvcpp_db_value& v,
                                         size_t index, std::string* err) {
  switch (v.type()) {
    case uvcpp_db_type::NIL:
    case uvcpp_db_type::INT64:
    case uvcpp_db_type::UINT64:
    case uvcpp_db_type::DOUBLE:
    case uvcpp_db_type::TEXT:
      return uvcpp_db_status::OK;
    default:
      *err = "第 " + std::to_string(index + 1) + " 个 IN 参数的类型是 " +
             v.type_name() +
             "，本模块的 call() 只支持 int/double/string/NULL";
      return uvcpp_db_status::BIND_FAILED;
  }
}

/// `PGresult` 的行 → `uvcpp_db_table`。
void fill_rows_into(PGresult* res, uvcpp_db_table* out) {
  const pgsql_api& a = api();
  const int ncols = a.PQnfields(res);
  const int nrows = a.PQntuples(res);

  std::vector<std::string> names;
  names.reserve(static_cast<size_t>(ncols));
  // 列的 OID / typmod / 类型名**只按列变化**，所以每列取一次。改造前这一句在
  // 每格的循环里 —— 20 行 × 9 列就是 180 次 libpq 调用换 9 个只跟列有关的值。
  std::vector<unsigned int> types(static_cast<size_t>(ncols), 0u);
  std::vector<int> typmods(static_cast<size_t>(ncols), -1);
  std::vector<std::string> type_names(static_cast<size_t>(ncols));
  for (int c = 0; c < ncols; ++c) {
    const char* n = a.PQfname(res, c);
    names.push_back(n ? n : "");
    types[static_cast<size_t>(c)] = a.PQftype(res, c);
    typmods[static_cast<size_t>(c)] = a.PQfmod(res, c);
    const char* tn = pg_type_name(types[static_cast<size_t>(c)]);
    if (tn != nullptr) type_names[static_cast<size_t>(c)] = tn;
  }
  out->reset_columns(std::move(names));

  // 行数与列数都是 `PGresult` 直接报出来的，所以两个 `std::vector` 的容量都能
  // 一次到位：20 行 × 9 列的应答本来是 6 + 20×5 = 106 次「增长」分配，改完是 2 次。
  out->reserve_rows(static_cast<size_t>(nrows));
  for (int r = 0; r < nrows; ++r) {
    uvcpp_db_row& row = out->add_row();
    row.reserve(static_cast<size_t>(ncols));
    for (int c = 0; c < ncols; ++c) {
      const size_t ci = static_cast<size_t>(c);
      if (a.PQgetisnull(res, r, c)) {
        row.push(uvcpp_db_value());
        continue;
      }
      uvcpp_db_value v = value_from_pg(types[ci], a.PQgetvalue(res, r, c),
                                       a.PQgetlength(res, r, c), typmods[ci]);
      v.set_native_type_name(type_names[ci]);
      row.push(std::move(v));
    }
  }
  out->set_affected_rows(nrows);
}

/// `PGresult` → 结果集 / 影响行数 / 返回码。同步与异步两条路都走这里。
uvcpp_db_status fill_table_from(PGconn* conn, PGresult* res, uvcpp_db_table* out,
                                std::string* err, int64_t* affected = nullptr) {
  if (affected) *affected = -1;
  if (res == nullptr) {
    // 连 `PGresult` 都没有：连接断了或协议乱了，没有 SQLSTATE 可看。
    *err = std::string("PostgreSQL 执行失败：") + pq_error_text(conn, nullptr);
    return uvcpp_db_status::EXEC_FAILED;
  }
  const ExecStatusType st = api().PQresultStatus(res);
  if (st == PGRES_COMMAND_OK) {
    const char* tuples = api().PQcmdTuples(res);
    const int64_t n =
        (tuples && tuples[0]) ? std::strtoll(tuples, nullptr, 10) : 0;
    if (affected) *affected = n;
    // 异步那一侧只有一张结果表可用，影响行数就放在表上报出去。
    if (out) out->set_affected_rows(n);
    return uvcpp_db_status::OK;
  }
  if (st != PGRES_TUPLES_OK) {
    *err = std::string("PostgreSQL 执行失败：") + pq_error_text(conn, res);
    return sqlstate_status(api().PQresultErrorField(res, PG_DIAG_SQLSTATE));
  }
  if (out) fill_rows_into(res, out);
  if (affected) *affected = api().PQntuples(res);
  return uvcpp_db_status::OK;
}

/// 原始模式：OID → 本模块的逻辑类型。与 `value_from_pg` 的分派保持同一张表
/// —— 两条路对同一列必须给出同一个 `uvcpp_db_type`，否则「换 raw 只省拷贝」
/// 这句话就不成立。认不出来的 OID 一律 TEXT（libpq 的文本形态永远能交出去）。
uvcpp_db_type raw_type_from_oid(unsigned int oid) {
  switch (oid) {
    case kOidBool:
      return uvcpp_db_type::BOOL;
    case kOidInt2:
    case kOidInt4:
    case kOidInt8:
    case kOidOid:
      return uvcpp_db_type::INT64;
    case kOidFloat4:
    case kOidFloat8:
      return uvcpp_db_type::DOUBLE;
    case kOidNumeric:
      return uvcpp_db_type::DECIMAL;
    case kOidBytea:
      return uvcpp_db_type::BLOB;
    case kOidDate:
      return uvcpp_db_type::DATE;
    case kOidTime:
      return uvcpp_db_type::TIME;
    case kOidTimestamp:
      return uvcpp_db_type::DATETIME;
    case kOidTimestamptz:
      return uvcpp_db_type::TIMESTAMP_TZ;
    case kOidJson:
    case kOidJsonb:
      return uvcpp_db_type::JSON;
    case kOidInt2Array:
    case kOidInt4Array:
    case kOidInt8Array:
      return uvcpp_db_type::ARRAY;
    default:
      return uvcpp_db_type::TEXT;
  }
}

/// 原始模式：这一列字节的表示。libpq 的文本协议不提供任何原生数值编码，
/// 所以只有 `bytea`（驱动解码之后仍是二进制）是 BINARY，其余全是 TEXT。
/// **不产出 NUMERIC** —— 那是给将来的二进制协议留的格子，现在没有后端能
/// 如实填它。
uvcpp_db_raw_format raw_format_from_oid(unsigned int oid) {
  return oid == kOidBytea ? uvcpp_db_raw_format::BINARY
                          : uvcpp_db_raw_format::TEXT;
}

/// `PGresult` 的访问器。`PGresult` 的所有权跟着这张表交给结果对象：
/// `fill_raw_from()` 返回之后，调用方**不能**再 `PQclear` 它。
pg_raw_accessors raw_accessors_from(PGresult* res) {
  pg_raw_accessors a;
  a.result = res;
  a.clear = [](void* p) { api().PQclear(static_cast<PGresult*>(p)); };
  a.is_null = [](void* p, int r, int c) {
    return api().PQgetisnull(static_cast<PGresult*>(p), r, c);
  };
  a.value = [](void* p, int r, int c) -> const char* {
    return api().PQgetvalue(static_cast<PGresult*>(p), r, c);
  };
  a.length = [](void* p, int r, int c) {
    return api().PQgetlength(static_cast<PGresult*>(p), r, c);
  };
  return a;
}

/// `PGresult` → 原始结果。**接管 `res` 的所有权**（成功失败都一样）：返回的
/// 结果析构时 `PQclear`。零行/DDL/错误都给一个**有效**的结果对象，错误原因
/// 走 `err` + 返回码。
uvcpp_db_status fill_raw_from(PGconn* conn, PGresult* res,
                              uvcpp_db_raw_result* out, std::string* err) {
  if (out == nullptr) {
    if (res != nullptr) api().PQclear(res);
    if (err) *err = "原始结果的 out 是空的";
    return uvcpp_db_status::MISUSE;
  }

  db_detail::raw_builder b;
  b.reset(0);
  const pg_raw_accessors accessors = raw_accessors_from(res);
  // `reset()` 会换掉内部对象，所以访问器必须在**最后一次** reset 之后再挂。

  if (res == nullptr) {
    if (err) *err = std::string("PostgreSQL 执行失败：") +
                    pq_error_text(conn, nullptr);
    b.set_backend(accessors);
    *out = b.finish();
    return uvcpp_db_status::EXEC_FAILED;
  }

  const ExecStatusType st = api().PQresultStatus(res);
  if (st == PGRES_COMMAND_OK) {
    b.set_backend(accessors);
    *out = b.finish();
    return uvcpp_db_status::OK;
  }
  if (st != PGRES_TUPLES_OK) {
    if (err) *err = std::string("PostgreSQL 执行失败：") +
                    pq_error_text(conn, res);
    b.set_backend(accessors);
    *out = b.finish();
    return sqlstate_status(api().PQresultErrorField(res, PG_DIAG_SQLSTATE));
  }

  const pgsql_api& a = api();
  const int ncols = a.PQnfields(res);
  const int nrows = a.PQntuples(res);
  b.reset(static_cast<size_t>(ncols));
  for (int c = 0; c < ncols; ++c) {
    const char* n = a.PQfname(res, c);
    const unsigned int oid = a.PQftype(res, c);
    b.set_column(static_cast<size_t>(c), n ? n : "",
                 raw_type_from_oid(oid), oid, raw_format_from_oid(oid));
  }

  for (int r = 0; r < nrows; ++r) {
    b.add_row();
    for (int c = 0; c < ncols; ++c) {
      const unsigned int oid = a.PQftype(res, c);
      if (a.PQgetisnull(res, r, c)) {
        b.set_owned_cell(static_cast<size_t>(r), static_cast<size_t>(c),
                         nullptr, 0, true, uvcpp_db_type::NIL, oid,
                         raw_format_from_oid(oid));
        continue;
      }
      if (oid == kOidBytea) {
        // libpq 给的是 `\x...` 文本（连接上设了 bytea_output='hex'）。
        // 不解码就等于把 10 个 ASCII 字符当二进制交出去 —— 不报错、数据全错。
        const char* data = a.PQgetvalue(res, r, c);
        const int len = a.PQgetlength(res, r, c);
        const std::string bytes =
            decode_bytea(std::string(data, static_cast<size_t>(len)));
        b.set_owned_cell(static_cast<size_t>(r), static_cast<size_t>(c),
                         bytes.data(), bytes.size(), false, uvcpp_db_type::BLOB,
                         oid, uvcpp_db_raw_format::BINARY);
        continue;
      }
      b.set_backend_cell(static_cast<size_t>(r), static_cast<size_t>(c),
                         raw_type_from_oid(oid), oid, raw_format_from_oid(oid));
    }
  }

  b.set_backend(accessors);
  *out = b.finish();
  return uvcpp_db_status::OK;
}

/// 真异步查询的实现（定义在 `pgsql_driver` 之后）。
bool start_async_query(PGconn* conn, uvcpp_loop* loop, int timeout_ms,
                       const std::string& sql,
                       const std::vector<uvcpp_db_value>& params,
                       uvcpp_db_async_done done, bool raw, std::string* err);

}  // namespace

/// `COPY` 失败时错误结果的 CONTEXT（`COPY t, line 3: "..."`）。没有就返回空串。
///
/// 为什么单独取：`bulk_load()` 的验收判据是"错误串里带行号"，而 libpq 把行号
/// 放在 CONTEXT 里，`PQresultErrorMessage()` **没有**它（本机 PG 17.12 实测：
/// 前者是 `missing data for column "v"`，后者是 `COPY uvcpp_x, line 3: "…"`）。
/// `PQ_DIAG_CONTEXT` 是一个宏（`'C'`），`PQresultErrorField` 是已有的符号。
std::string pg_copy_context(PGresult* res) {
  if (res == nullptr) return std::string();
  const char* ctx = api().PQresultErrorField(res, PG_DIAG_CONTEXT);
  return ctx ? std::string(ctx) : std::string();
}

namespace {

/// 保存点名字的引号。**不走 `quote_identifier()`**：那条路要连接（`PQescapeIdentifier`
/// 需要连接上的编码信息），而保存点这几条语句本身就要发到那条连接上 —— 先在
/// 一个没连接的驱动上取一次引号串只会多一条用不上的分支。这里按 SQL 标准写：
/// 两侧双引号、内部双引号翻倍，与 `quote_identifier()` 没连接时那条退路逐字
/// 相同（名字的字符集已由 `uvcpp_db_client` 限死成 `[A-Za-z0-9_]{1,32}`，
/// 所以"翻倍"这一步在这个白名单上从不触发，留着是为了与别处一个形状）。
std::string quoted_savepoint(const std::string& name) {
  std::string out = "\"";
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '"') out.push_back('"');
    out.push_back(name[i]);
  }
  out.push_back('"');
  return out;
}

}  // namespace

class pgsql_driver : public uvcpp_db_driver {
 public:
  pgsql_driver() {}
  ~pgsql_driver() { close(); }

  const char* name() const { return "postgres"; }
  bool is_open() const { return conn_ != nullptr; }
  bool async_query_supported() const { return true; }

  bool query_async(uvcpp_loop* loop, const std::string& sql,
                   const std::vector<uvcpp_db_value>& params,
                   uvcpp_db_async_done done, std::string* err) {
    if (loop == nullptr) {
      *err = "query_async 的 loop 是空的";
      return false;
    }
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return false;
    }
    return start_async_query(conn_, loop, timeout_ms_, sql, params,
                             std::move(done), false, err);
  }

  /// 原始模式的真异步。走同一套协议，只是落地时把 `PGresult` 交给
  /// `uvcpp_db_raw_result` —— 没有表、也没有逐格转换。
  bool raw_async_supported() const { return true; }

  bool query_raw_async(uvcpp_loop* loop, const std::string& sql,
                       const std::vector<uvcpp_db_value>& params,
                       uvcpp_db_async_done done, std::string* err) {
    if (loop == nullptr) {
      *err = "query_raw_async 的 loop 是空的";
      return false;
    }
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return false;
    }
    return start_async_query(conn_, loop, timeout_ms_, sql, params,
                             std::move(done), true, err);
  }

  uvcpp_db_status open(const uvcpp_db_url& url, std::string* err) {
    close();

    // 客户端库在不在 —— 早于任何一次 `api().PQxxx`，理由与 MySQL 那边同一处。
    const std::string& load_error = uvcpp_db_pgsql_load_error();
    if (!load_error.empty()) {
      *err = load_error;
      return uvcpp_db_status::NO_DRIVER;
    }

    // ★ 用 `PQconnectdbParams`，**不**拼 `"host=... password=..."` 那种
    //   conninfo 字符串。拼字符串有两个洞，而且第二个是安全洞：
    //   1. 口令里有空格 / 单引号就散架（`p ass` 之后那截会被当成新关键字）；
    //   2. 调用方能通过连接串往 conninfo 里**注入关键字**（比如把口令写成
    //      `x host=evil`），等于绕过本模块给的参数。
    //   关键字/值数组这条路没有转义问题：值整份就是一个值，不解析。
    std::vector<const char*> keys;
    std::vector<const char*> values;
    keys.push_back("host");
    values.push_back(url.host.empty() ? "127.0.0.1" : url.host.c_str());
    keys.push_back("port");
    const std::string port = std::to_string(url.port ? url.port : 5432);
    values.push_back(port.c_str());
    keys.push_back("dbname");
    values.push_back(url.database.c_str());
    keys.push_back("user");
    values.push_back(url.user.c_str());
    keys.push_back("password");
    values.push_back(url.password.c_str());
    keys.push_back("connect_timeout");
    values.push_back("10");
    keys.push_back("client_encoding");
    values.push_back("UTF8");
    keys.push_back(nullptr);
    values.push_back(nullptr);

    conn_ = api().PQconnectdbParams(&keys[0], &values[0], 0);
    if (!conn_ || api().PQstatus(conn_) != CONNECTION_OK) {
      *err = std::string("连接 PostgreSQL 失败：") +
             (conn_ ? api().PQerrorMessage(conn_) : "PQconnectdbParams 返回空");
      close();
      return uvcpp_db_status::OPEN_FAILED;
    }

    // statement_timeout 要开连接之后才设得上（它是会话参数）。
    apply_timeout();
    // bytea 用**十六进制**文本格式返回（`\x...`）而不是老的 `escape` 格式；
    // 不开的话 `PQunescapeBytea` 才能解，而本模块按原始字节收。
    exec_simple("SET bytea_output = 'hex'", nullptr);
    return uvcpp_db_status::OK;
  }

  void close() {
    if (conn_) {
      api().PQfinish(conn_);
      conn_ = nullptr;
    }
    in_transaction_ = false;
  }

  uvcpp_db_status ping(std::string* err) {
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (api().PQstatus(conn_) != CONNECTION_OK) {
      *err = std::string("PostgreSQL 连接已失效：") + api().PQerrorMessage(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    // PQstatus 只看得到**本地**已知的状态（对端悄悄消失时它照样是 OK），
    // 所以要真发一次极轻的往返。
    pg_result res(api().PQexec(conn_, "SELECT 1"));
    if (res.status() != PGRES_TUPLES_OK) {
      *err = std::string("PostgreSQL ping 失败：") +
             pq_error_text(conn_, res.get());
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status query(const std::string& sql,
                        const std::vector<uvcpp_db_value>& params,
                        uvcpp_db_table* out, std::string* err) {
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      *err = "query 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (params.empty()) {
      pg_result res(api().PQexec(conn_, sql.c_str()));
      return fill_table_from(conn_, res.get(), out, err);
    }
    return exec_params(sql, params, out, nullptr, err);
  }

  /// PostgreSQL 的逐行流式：`PQsendQueryParams` + `PQsetSingleRowMode`。
  /// libpq 仍在内部缓冲当前行，但调用方不会拿到整份 `PGresult`；每行构造完
  /// 立刻回调，回调返回 false 后把剩余结果 drain 掉再返回 OK。
  uvcpp_db_status query_stream(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      const uvcpp_db_row_stream_callback& on_row, std::string* err) {
    if (!conn_) {
      if (err) *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!on_row) {
      if (err) *err = "query_stream() 的回调是空的";
      return uvcpp_db_status::MISUSE;
    }

    std::vector<std::string> storage;
    std::vector<const char*> values;
    encode_params(params, &storage, &values);
    if (!api().PQsendQueryParams(
            conn_, sql.c_str(), static_cast<int>(params.size()), nullptr,
            values.empty() ? nullptr : &values[0], nullptr, nullptr, 0)) {
      if (err) {
        *err = std::string("PQsendQueryParams 失败：") +
               api().PQerrorMessage(conn_);
      }
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (api().PQsetSingleRowMode(conn_) != 1) {
      while (PGresult* r = api().PQgetResult(conn_)) api().PQclear(r);
      if (err) *err = "PostgreSQL 打开单行模式失败";
      return uvcpp_db_status::EXEC_FAILED;
    }

    std::vector<std::string> names;
    std::vector<unsigned int> types;
    bool have_header = false;
    for (;;) {
      PGresult* raw = api().PQgetResult(conn_);
      if (raw == nullptr) break;
      pg_result res(raw);
      const ExecStatusType status = api().PQresultStatus(raw);
      if (status == PGRES_SINGLE_TUPLE || status == PGRES_TUPLES_OK) {
        const int ncols = api().PQnfields(raw);
        if (!have_header) {
          names.clear();
          types.clear();
          names.reserve(static_cast<size_t>(ncols));
          types.reserve(static_cast<size_t>(ncols));
          for (int c = 0; c < ncols; ++c) {
            const char* n = api().PQfname(raw, c);
            names.push_back(n ? n : "");
            types.push_back(api().PQftype(raw, c));
          }
          have_header = true;
        }
        const int nrows = api().PQntuples(raw);
        for (int r = 0; r < nrows; ++r) {
          uvcpp_db_row row;
          row.reserve(static_cast<size_t>(ncols));
          for (int c = 0; c < ncols; ++c) {
            if (api().PQgetisnull(raw, r, c)) {
              row.push(uvcpp_db_value());
            } else {
              row.push(value_from_pg(
                  types[static_cast<size_t>(c)], api().PQgetvalue(raw, r, c),
                  api().PQgetlength(raw, r, c)));
            }
          }
          if (!on_row(names, row)) {
            // 主动停止也要把连接读干净，否则下一条查询会读到这条的尾巴。
            while (PGresult* rest = api().PQgetResult(conn_)) {
              api().PQclear(rest);
            }
            if (err) err->clear();
            return uvcpp_db_status::OK;
          }
        }
        continue;
      }
      if (status == PGRES_COMMAND_OK) {
        continue;  // 无结果集的语句
      }
      if (err) {
        const char* msg = api().PQresultErrorMessage(raw);
        *err = std::string("PostgreSQL 流式查询失败：") +
               (msg ? msg : api().PQerrorMessage(conn_));
      }
      while (PGresult* rest = api().PQgetResult(conn_)) api().PQclear(rest);
      return status == PGRES_FATAL_ERROR && api().PQstatus(conn_) != CONNECTION_OK
                 ? uvcpp_db_status::NOT_CONNECTED
                 : uvcpp_db_status::EXEC_FAILED;
    }
    if (err) err->clear();
    return uvcpp_db_status::OK;
  }

  /// PostgreSQL 的流式写入走 `COPY ... FROM STDIN`：`insert_stream()` 只接受
  /// 无参数、以 `COPY ` 开头的 SQL，reader 提供的字节按原样送进 COPY 流。
  /// 参数化 INSERT 没有服务端的增量协议入口，继续返回 `UNSUPPORTED`。
  uvcpp_db_status insert_stream(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      size_t stream_param_index, const uvcpp_db_blob_chunk_reader& reader,
      int64_t* affected, const uvcpp_db_blob_options& options,
      std::string* err) {
    if (affected) *affected = -1;
    if (!conn_) {
      if (err) *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (sql.size() < 5 || sql.compare(0, 5, "COPY ") != 0 ||
        !params.empty() || stream_param_index != 0 || !reader) {
      if (err) {
        *err = "PostgreSQL 的 insert_stream 只支持无参数、以 COPY 开头的 "
               "COPY ... FROM STDIN；参数化 INSERT 没有增量协议入口";
      }
      return uvcpp_db_status::UNSUPPORTED;
    }

    PGresult* head = api().PQexec(conn_, sql.c_str());
    if (head == nullptr) {
      if (err) *err = std::string("PostgreSQL COPY 启动失败：") + api().PQerrorMessage(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (api().PQresultStatus(head) != PGRES_COPY_IN) {
      if (err) *err = std::string("PostgreSQL COPY 没有进入输入模式：") +
                     pq_error_text(conn_, head);
      api().PQclear(head);
      return uvcpp_db_status::EXEC_FAILED;
    }
    api().PQclear(head);

    const size_t chunk = options.chunk_size ? options.chunk_size : 64 * 1024;
    std::vector<char> buf(chunk > 1024 * 1024 ? 1024 * 1024 : chunk);
    bool copy_failed = false;
    for (;;) {
      const size_t n = reader(buf.data(), buf.size());
      if (n == 0) break;
      if (n > buf.size()) {
        copy_failed = true;
        if (err) *err = "insert_stream() 的 reader 返回了超过容量的字节数";
        break;
      }
      if (api().PQputCopyData(conn_, buf.data(), static_cast<int>(n)) != 1) {
        copy_failed = true;
        if (err) *err = std::string("PostgreSQL COPY 写入失败：") +
                       api().PQerrorMessage(conn_);
        break;
      }
    }
    if (api().PQputCopyEnd(conn_, copy_failed ? "insert_stream aborted" : nullptr) != 1 &&
        !copy_failed) {
      copy_failed = true;
      if (err) *err = std::string("PostgreSQL COPY 收尾失败：") +
                     api().PQerrorMessage(conn_);
    }

    int64_t rows = 0;
    uvcpp_db_status st = uvcpp_db_status::OK;
    for (;;) {
      PGresult* res = api().PQgetResult(conn_);
      if (res == nullptr) break;
      const ExecStatusType rs = api().PQresultStatus(res);
      if (rs == PGRES_COMMAND_OK && !copy_failed) {
        const char* tuples = api().PQcmdTuples(res);
        if (tuples && *tuples) rows = std::strtoll(tuples, nullptr, 10);
      } else if (rs != PGRES_COMMAND_OK && st == uvcpp_db_status::OK) {
        st = uvcpp_db_status::EXEC_FAILED;
        if (err) *err = std::string("PostgreSQL COPY 失败：") +
                       pq_error_text(conn_, res);
      }
      api().PQclear(res);
    }
    if (copy_failed) st = uvcpp_db_status::EXEC_FAILED;
    if (st == uvcpp_db_status::OK && affected) *affected = rows;
    if (st == uvcpp_db_status::OK && err) err->clear();
    return st;
  }

  /// 原始结果。走**同一条** `PQexec`/`PQexecParams` 通道，区别只在最后一步：
  /// 把 `PGresult` 整块交给结果对象（零拷贝），而不是逐格构造
  /// `uvcpp_db_value`。
  uvcpp_db_status query_raw(const std::string& sql,
                            const std::vector<uvcpp_db_value>& params,
                            uvcpp_db_raw_result* out, std::string* err) {
    if (!conn_) {
      if (out) *out = db_detail::raw_empty_result();
      if (err) *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      if (err) *err = "query_raw 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (params.empty()) {
      // 所有权直接转进结果：这里**不能**再用 `pg_result`。
      return fill_raw_from(conn_, api().PQexec(conn_, sql.c_str()), out, err);
    }
    std::vector<std::string> storage;
    std::vector<const char*> values;
    encode_params(params, &storage, &values);
    return fill_raw_from(
        conn_,
        api().PQexecParams(conn_, sql.c_str(),
                           static_cast<int>(params.size()), nullptr,
                           values.empty() ? nullptr : &values[0], nullptr,
                           nullptr, 0),
        out, err);
  }

  uvcpp_db_status execute(const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          int64_t* affected, std::string* err) {
    if (affected) *affected = -1;
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (params.empty()) {
      pg_result res(api().PQexec(conn_, sql.c_str()));
      return fill_table_from(conn_, res.get(), nullptr, err, affected);
    }
    return exec_params(sql, params, nullptr, affected, err);
  }

  /// 批量：`PQprepare` **一次**（会话级语句名），之后每行
  /// `PQexecPrepared`。参数仍以文本形态传（`paramFormats` 全 0，与
  /// `PQexecParams` 同一条口径）。
  ///
  /// 收尾 `DEALLOCATE` 用**另一次 `PQexec`**，而不是 `PQexecPrepared` ——
  /// `PQexecPrepared` 成功时返回的是 `PGRES_COMMAND_OK` 的 `PGresult`，失败时
  /// 是 `PGRES_FATAL_ERROR`；两种都会占一条结果，按 `pg_result` 的 RAII 清掉即可。
  uvcpp_db_status execute_batch(const std::string& sql,
                                const std::vector<uvcpp_db_params>& rows,
                                int64_t* affected, int64_t* failed_index,
                                std::string* err) {
    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const std::string name = next_statement_name();
    {
      pg_result prep(api().PQprepare(conn_, name.c_str(), sql.c_str(), 0,
                                     nullptr));
      if (prep.status() != PGRES_COMMAND_OK) {
        const uvcpp_db_status st = sqlstate_status(
            api().PQresultErrorField(prep.get(), PG_DIAG_SQLSTATE));
        *err = std::string("PostgreSQL 准备语句失败：") +
               pq_error_text(conn_, prep.get());
        return st;
      }
    }

    int64_t total = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      std::vector<std::string> storage;
      std::vector<const char*> values;
      encode_params(rows[i].values(), &storage, &values);
      pg_result res(api().PQexecPrepared(
          conn_, name.c_str(), static_cast<int>(rows[i].size()),
          values.empty() ? nullptr : &values[0], nullptr, nullptr, 0));
      if (res.status() != PGRES_COMMAND_OK && res.status() != PGRES_TUPLES_OK) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行执行失败：" +
               pq_error_text(conn_, res.get());
        if (affected) *affected = total;
        const uvcpp_db_status st = sqlstate_status(
            api().PQresultErrorField(res.get(), PG_DIAG_SQLSTATE));
        // 收尾照做：语句名留在会话里会撞下一批的 `42P05`。
        deallocate(name);
        return st;
      }
      if (res.status() == PGRES_COMMAND_OK) {
        const char* tuples = api().PQcmdTuples(res.get());
        if (tuples && tuples[0]) {
          total += std::strtoll(tuples, nullptr, 10);
        }
      }
    }
    deallocate(name);
    if (affected) *affected = total;
    return uvcpp_db_status::OK;
  }

  /// **批量导入**：`COPY ... FROM STDIN`（文本格式）。
  ///
  /// 快在哪：`COPY` 是 PG 专门收表数据的入口，服务端**不走执行器**，把行直接
  /// 灌进堆表（本机 100 万行实测见 `docs/db-guide.md` §3.3.2）。
  ///
  /// 与 `insert_stream()` 那条 COPY 的区别：这里**自己拼 SQL**（表名 + 列名），
  /// 调用方给的是"表 + 列 + 行值"，不是一条现成的 COPY 语句；编码也由这里按
  /// COPY 的文本格式做（`\t` / `\n` / `\\` / `\N`）。
  ///
  /// **整条 COPY 原子**：PG 在第二个值/字段数不对时报错并**丢掉整条 COPY** 的
  /// 全部行（不是停在坏行之前）。错误串里带 `COPY …, line N` —— libpq 把它放在
  /// 错误结果的 CONTEXT 字段里（不在 `PQresultErrorMessage()` 里），由
  /// `pg_copy_context()` 取出来。这里的 `failed_index` 因此给 `N - 1`：`COPY`
  /// 的行号是 **1 基**，而 `rows` 的下标是 0 基。
  ///
  /// 列数不匹配的行在**本地**就拦下（`encode_copy_rows`）：交给 PG 只会得到一句
  /// 字段数不匹配的错，而调用方要的是"第几行"。
  uvcpp_db_status bulk_load(const std::string& table,
                            const std::vector<std::string>& columns,
                            const std::vector<uvcpp_db_params>& rows,
                            int64_t* affected, int64_t* failed_index,
                            std::string* err) {
    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (table.empty() || columns.empty()) {
      *err = "bulk_load() 的表名或列名是空的";
      return uvcpp_db_status::MISUSE;
    }

    std::string payload;
    int64_t bad_row = -1;
    if (!encode_copy_rows(columns, rows, &payload, &bad_row)) {
      if (failed_index) *failed_index = bad_row;
      *err = "第 " + std::to_string(bad_row) + " 行的字段数是 " +
             std::to_string(rows[static_cast<size_t>(bad_row)].size()) + "，表 " +
             table + " 要 " + std::to_string(columns.size()) +
             " 列；这一批没有发出任何 COPY";
      return uvcpp_db_status::BIND_FAILED;
    }

    // `COPY "表" ("列", …) FROM STDIN`：表名与列名都是标识符，走
    // `quote_identifier()`（连接在，所以是 PQescapeIdentifier）。
    std::string sql = "COPY " + quote_identifier(table) + " (";
    for (size_t i = 0; i < columns.size(); ++i) {
      if (i != 0) sql += ", ";
      sql += quote_identifier(columns[i]);
    }
    sql += ") FROM STDIN";

    PGresult* head = api().PQexec(conn_, sql.c_str());
    if (head == nullptr) {
      *err = std::string("PostgreSQL COPY 启动失败：") +
             api().PQerrorMessage(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (api().PQresultStatus(head) != PGRES_COPY_IN) {
      *err = std::string("PostgreSQL COPY 没有进入输入模式：") +
             pq_error_text(conn_, head);
      api().PQclear(head);
      return uvcpp_db_status::EXEC_FAILED;
    }
    api().PQclear(head);

    // 整批一次送进去。分块只在**行数/数据量**大到需要时才有意义；这里的
    // `payload` 本来就是整批拼好的（与 MySQL 那条路同一个取舍），一次
    // `PQputCopyData` 少一次循环、也少一次协议帧。
    //
    // libpq 的 `PQputCopyData` 在输出缓冲满时会**阻塞等 socket**（同步连接）。
    // 100 万行 / 几十 MB 的批量在这个尺度上仍然能一口气发完；真遇到需要在发
    // 的中途轮询的场合，那条路是 `insert_stream()`（它按块读 reader）。
    bool put_ok = true;
    if (!payload.empty()) {
      put_ok = api().PQputCopyData(conn_, payload.data(),
                                   static_cast<int>(payload.size())) == 1;
      if (!put_ok) {
        *err = std::string("PostgreSQL COPY 写入失败：") +
               api().PQerrorMessage(conn_);
      }
    }
    if (api().PQputCopyEnd(conn_, put_ok ? nullptr : "bulk_load aborted") != 1 &&
        put_ok) {
      put_ok = false;
      *err = std::string("PostgreSQL COPY 收尾失败：") +
             api().PQerrorMessage(conn_);
    }
    if (!put_ok) {
      // 收尾之后仍要把结果读干净，否则连接停在 COPY_IN 状态，下一条语句必挂。
      while (PGresult* r = api().PQgetResult(conn_)) api().PQclear(r);
      return uvcpp_db_status::EXEC_FAILED;
    }

    int64_t landed = 0;
    uvcpp_db_status st = uvcpp_db_status::OK;
    for (;;) {
      PGresult* res = api().PQgetResult(conn_);
      if (res == nullptr) break;
      const ExecStatusType rs = api().PQresultStatus(res);
      if (rs == PGRES_COMMAND_OK) {
        const char* tuples = api().PQcmdTuples(res);
        if (tuples && *tuples) landed = std::strtoll(tuples, nullptr, 10);
      } else if (st == uvcpp_db_status::OK) {
        st = uvcpp_db_status::EXEC_FAILED;
        const std::string context = pg_copy_context(res);
        *err = "PostgreSQL COPY 失败：" + std::string(pq_error_text(conn_, res));
        if (!context.empty()) *err += "（" + context + "）";
        // 行号：CONTEXT 里的 `line N` 是 1 基，换成 `rows` 的下标。
        const long line = parse_copy_line(context);
        if (failed_index && line > 0) {
          *failed_index = static_cast<int64_t>(line - 1);
          *err = "第 " + std::to_string(line - 1) + " 行失败：" + *err;
        }
      }
      api().PQclear(res);
    }
    if (st == uvcpp_db_status::OK) {
      if (affected) *affected = landed;
      if (landed != static_cast<int64_t>(rows.size())) {
        // `PQcmdTuples` 报的是**整条 COPY 落库的行数**；对不上说明服务端
        // 少收了几行（理论上不会发生，但静默少数据比报错更坏）。
        *err = "PostgreSQL 的 COPY 只落库 " + std::to_string(landed) + " / " +
               std::to_string(rows.size()) + " 行";
        return uvcpp_db_status::EXEC_FAILED;
      }
    }
    return st;
  }

  /// **存储过程**：`CALL proc($1, …, NULL, …)`。
  ///
  /// PG 11 起 `CALL` 收 OUT 参数时**必须**给占位（写 `NULL`），而且结果的形状
  /// 是一个**结果行**（`PGRES_TUPLES_OK`），列就是 OUT 参数，按声明次序 ——
  /// 本机 17.12 实测：`CALL p(14, NULL)` 回来的是 `y=42` 一行一列。这一点比
  /// 另两家都干净，所以这里不造结果集：`CALL` 的结果行全部读成 `out_values`。
  ///
  /// 参数一律以**文本**形态走 `PQexecParams`（与 `exec_params` 同一条口径），
  /// 类型让服务端从过程的签名推断。
  ///
  /// 过程内部 `SELECT` 出来的东西**不会**回到客户端：PG 的过程模型如此
  /// （`CALL` 只有 OUT 行）。想拿结果集请用函数 + `SELECT * FROM f(...)` 走
  /// `query()` —— 那是 PG 自己的形态，本方法不去猜。
  uvcpp_db_status call(const std::string& proc,
                       const std::vector<uvcpp_db_value>& in, size_t out_count,
                       uvcpp_db_call_result* out, std::string* err) {
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      *err = "call 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (proc.empty()) {
      *err = "过程名是空的";
      return uvcpp_db_status::MISUSE;
    }

    // IN 只走最小公倍数（int/double/string/NULL）。判断放**发语句之前**：
    // 一个 BLOB 被当文本送过去，服务端要么报一个难懂的类型错，要么（更坏）
    // 当成字符串存下。
    for (size_t i = 0; i < in.size(); ++i) {
      const uvcpp_db_status vst = check_call_in_value(in[i], i, err);
      if (!uvcpp_db_ok(vst)) return vst;
    }

    // `CALL proc($1, …, $n, NULL, …)`：IN 在前、OUT 在后各占一个位置。
    // OUT 那一段写 `NULL` —— PG 的 `CALL` 要求 OUT 实参存在，但值会被忽略。
    std::string sql = "CALL " + proc + "(";
    for (size_t i = 0; i < in.size(); ++i) {
      if (i != 0) sql += ", ";
      sql += "$" + std::to_string(i + 1);
    }
    for (size_t i = 0; i < out_count; ++i) {
      if (!in.empty() || i != 0) sql += ", ";
      sql += "NULL";
    }
    sql += ")";

    std::vector<std::string> storage;
    std::vector<const char*> values;
    encode_params(in, &storage, &values);
    pg_result res(api().PQexecParams(
        conn_, sql.c_str(), static_cast<int>(in.size()), nullptr,
        values.empty() ? nullptr : &values[0], nullptr, nullptr, 0));

    if (res.status() != PGRES_TUPLES_OK && res.status() != PGRES_COMMAND_OK) {
      *err = std::string("PostgreSQL 调用存储过程失败：") +
             pq_error_text(conn_, res.get()) + "（SQL：" + sql + "）";
      return sqlstate_status(
          api().PQresultErrorField(res.get(), PG_DIAG_SQLSTATE));
    }
    if (out_count == 0) {
      // 没有 OUT 的过程只有一条 `CALL` 命令标签，没有结果行。
      if (res.status() == PGRES_COMMAND_OK) {
        const char* tuples = api().PQcmdTuples(res.get());
        if (tuples && tuples[0]) out->affected = std::strtoll(tuples, nullptr, 10);
      }
      return uvcpp_db_status::OK;
    }
    if (res.status() != PGRES_TUPLES_OK) {
      *err = "过程 " + proc + " 没有返回 OUT 参数（声明里有 " +
             std::to_string(out_count) + " 个 OUT，但 CALL 没有结果行）";
      return uvcpp_db_status::UNSUPPORTED;
    }

    const int ncols = api().PQnfields(res.get());
    if (static_cast<size_t>(ncols) != out_count) {
      *err = "过程 " + proc + " 的 OUT 参数个数对不上：声明 " +
             std::to_string(out_count) + " 个，服务端回来了 " +
             std::to_string(ncols) + " 列";
      return uvcpp_db_status::BIND_FAILED;
    }
    if (api().PQntuples(res.get()) != 1) {
      *err = "过程 " + proc + " 的 CALL 结果不是一行（实得 " +
             std::to_string(api().PQntuples(res.get())) + " 行）";
      return uvcpp_db_status::EXEC_FAILED;
    }

    out->out_values.reserve(out_count);
    for (int c = 0; c < ncols; ++c) {
      uvcpp_db_value v;
      if (api().PQgetisnull(res.get(), 0, c)) {
        v.set_null();
      } else {
        const uvcpp_db_status vst = pg_call_out_value(
            api().PQftype(res.get(), c), api().PQgetvalue(res.get(), 0, c),
            api().PQgetlength(res.get(), 0, c), static_cast<size_t>(c), &v,
            err);
        if (!uvcpp_db_ok(vst)) return vst;
      }
      out->out_values.push_back(std::move(v));
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status last_insert_id(uvcpp_db_value* out, std::string* err) {    if (out) out->set_null();
    if (!conn_) {
      *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // `lastval()` 是"本会话最近一次 nextval()"，语义上最接近 MySQL 的
    // LAST_INSERT_ID()。会话里没取过序列时它报 55000 —— 那不是错误，是
    // "这张表没有序列"，所以映射成 UNSUPPORTED 而不是 EXEC_FAILED。
    pg_result res(api().PQexec(conn_, "SELECT lastval()"));
    if (res.status() != PGRES_TUPLES_OK) {
      *err = "这个会话还没用过序列（表没有 SERIAL/IDENTITY 列？）";
      return uvcpp_db_status::UNSUPPORTED;
    }
    if (api().PQntuples(res.get()) < 1 || api().PQgetisnull(res.get(), 0, 0)) {
      *err = "lastval() 没有返回行";
      return uvcpp_db_status::UNSUPPORTED;
    }
    out->set_int64(static_cast<int64_t>(
        std::strtoll(api().PQgetvalue(res.get(), 0, 0), nullptr, 10)));
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status begin(std::string* err) {
    const uvcpp_db_status st = exec_simple("BEGIN", err);
    if (uvcpp_db_ok(st)) in_transaction_ = true;
    return st;
  }
  uvcpp_db_status commit(std::string* err) {
    const uvcpp_db_status st = exec_simple("COMMIT", err);
    // 与 MySQL 那边同一条：COMMIT 失败（连接断了）时事务已经不在，继续把它当
    // "在事务里"只会让后面的语句白等一场。
    in_transaction_ = false;
    return st;
  }
  uvcpp_db_status rollback(std::string* err) {
    const uvcpp_db_status st = exec_simple("ROLLBACK", err);
    in_transaction_ = false;
    return st;
  }
  bool in_transaction() const { return in_transaction_; }

  // ---- 保存点 ----
  //
  // 标准语法，名字加双引号（不加引号时以数字开头的名字是词法错，且未加引号
  // 的标识符会折成小写）。同名重复打是一个栈：`ROLLBACK TO` 到最近一个，
  // 保存点本身不消失；`RELEASE` 弹栈顶。
  uvcpp_db_status savepoint(const std::string& name, std::string* err) {
    return exec_simple(("SAVEPOINT " + quoted_savepoint(name)).c_str(), err);
  }

  uvcpp_db_status rollback_to(const std::string& name, std::string* err) {
    return exec_simple(("ROLLBACK TO SAVEPOINT " + quoted_savepoint(name)).c_str(),
                       err);
  }

  uvcpp_db_status release_savepoint(const std::string& name, std::string* err) {
    return exec_simple(("RELEASE SAVEPOINT " + quoted_savepoint(name)).c_str(),
                       err);
  }

  std::string escape(const std::string& text) {
    if (!conn_) {
      std::string out;
      out.reserve(text.size());
      for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\'') out.push_back('\'');
        out.push_back(text[i]);
      }
      return out;
    }
    std::vector<char> buf(text.size() * 2 + 1);
    int error = 0;
    const size_t n = api().PQescapeStringConn(conn_, buf.data(), text.c_str(),
                                        text.size(), &error);
    if (error != 0) {
      // 走到这里说明连接里存的编码信息不对（服务端字符集与 client_encoding
      // 对不上）。返回空串比返回**没转义**的原串好：后者会被当成安全的拼进
      // SQL，而它恰恰是没转义的。
      return std::string();
    }
    return std::string(buf.data(), n);
  }

  std::string quote_identifier(const std::string& ident) {
    if (!conn_) {
      // 没连接时的退路：双引号 + 内部双引号翻倍。这是 SQL 标准的写法，
      // 不需要连接里的编码信息。
      std::string out = "\"";
      for (size_t i = 0; i < ident.size(); ++i) {
        if (ident[i] == '"') out.push_back('"');
        out.push_back(ident[i]);
      }
      out.push_back('"');
      return out;
    }
    char* quoted = api().PQescapeIdentifier(conn_, ident.c_str(), ident.size());
    if (!quoted) return std::string();
    const std::string out(quoted);
    api().PQfreemem(quoted);
    return out;
  }

  uvcpp_db_status table_names(std::vector<std::string>* out, std::string* err) {
    if (!out) {
      *err = "table_names 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    out->clear();
    uvcpp_db_table t;
    const uvcpp_db_status st = query(
        "SELECT table_name FROM information_schema.tables "
        "WHERE table_schema = current_schema() AND table_type = 'BASE TABLE' "
        "ORDER BY table_name",
        std::vector<uvcpp_db_value>(), &t, err);
    if (!uvcpp_db_ok(st)) return st;
    for (size_t i = 0; i < t.row_count(); ++i) {
      out->push_back(t.at(i, static_cast<size_t>(0)).to_text());
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status table_schema(const std::string& table, uvcpp_db_table* out,
                               std::string* err) {
    if (!out) {
      *err = "table_schema 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    // 表名走参数（$1），不当标识符拼 —— information_schema 里表名就是一个
    // 普通文本列，所以这里能参数化，比 identity 转义更稳。
    //
    // `key` 那一列要 join 主键约束才拿得到：`information_schema.columns`
    // 本身不说哪一列是主键。
    uvcpp_db_table raw;
    const std::vector<uvcpp_db_value> args(1, uvcpp_db_value(table));
    const uvcpp_db_status st = query(
        "SELECT c.column_name, c.data_type, c.is_nullable, c.column_default, "
        "       CASE WHEN pk.column_name IS NULL THEN '' ELSE 'PRI' END AS key "
        "FROM information_schema.columns c "
        "LEFT JOIN ("
        "  SELECT kcu.column_name "
        "  FROM information_schema.table_constraints tc "
        "  JOIN information_schema.key_column_usage kcu "
        "    ON kcu.constraint_name = tc.constraint_name "
        "   AND kcu.table_schema = tc.table_schema "
        "  WHERE tc.constraint_type = 'PRIMARY KEY' "
        "    AND tc.table_schema = current_schema() AND tc.table_name = $1"
        ") pk ON pk.column_name = c.column_name "
        "WHERE c.table_schema = current_schema() AND c.table_name = $1 "
        "ORDER BY c.ordinal_position",
        args, &raw, err);
    if (!uvcpp_db_ok(st)) return st;

    out->clear();
    out->reset_columns({"name", "type", "nullable", "key", "default"});
    out->set_table_name(table);
    for (size_t i = 0; i < raw.row_count(); ++i) {
      uvcpp_db_row& row = out->add_row();
      row.push(uvcpp_db_value(raw.at(i, "column_name").to_text()));
      row.push(uvcpp_db_value(raw.at(i, "data_type").to_text()));
      // PG 的 `is_nullable` 直接就是 'YES'/'NO'（MySQL 的 `Null` 是同一个
      // 形状），所以三家的 nullable 列能对齐。
      row.push(uvcpp_db_value(raw.at(i, "is_nullable").to_text()));
      row.push(uvcpp_db_value(raw.at(i, "key").to_text()));
      row.push(raw.at(i, "column_default"));
    }
    return uvcpp_db_status::OK;
  }

  void set_timeout_ms(int ms) {
    timeout_ms_ = ms > 0 ? ms : 0;
    apply_timeout();
  }

 private:
  /// `PQexecParams`。`out` 与 `affected` 至少有一个非空（调用方保证）。
  ///
  /// 参数一律以**文本**形式传（`paramFormats` 传 nullptr ⇒ 全文本），类型
  /// 也让服务端从上下文推断（`paramTypes` 传 nullptr）：文本形态下
  /// `'123'` 与 `123` 在 PG 眼里是同一个值，所以 int64/double/bool 都能原样
  /// 走这条路，不需要为每种类型预备二进制编码。
  uvcpp_db_status exec_params(const std::string& sql,
                              const std::vector<uvcpp_db_value>& params,
                              uvcpp_db_table* out, int64_t* affected,
                              std::string* err) {
    std::vector<std::string> storage;
    std::vector<const char*> values;
    encode_params(params, &storage, &values);
    pg_result res(api().PQexecParams(conn_, sql.c_str(),
                               static_cast<int>(params.size()), nullptr,
                               values.empty() ? nullptr : &values[0], nullptr,
                               nullptr, 0));
    return fill_table_from(conn_, res.get(), out, err, affected);
  }

  /// `BEGIN` / `COMMIT` / `ROLLBACK` / `SET ...` 这类没有返回值也没有参数的。
  uvcpp_db_status exec_simple(const char* sql, std::string* err) {
    if (!conn_) {
      if (err) *err = "PostgreSQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    pg_result res(api().PQexec(conn_, sql));
    if (res.status() != PGRES_COMMAND_OK) {
      if (err) {
        *err = std::string("PostgreSQL 执行失败（") + sql + "）：" +
               pq_error_text(conn_, res.get());
      }
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  /// 一条语句的名字。每次批量一个新名字：`PQprepare` 在同一个会话里重名会报
  /// `42P05`（见 `execute_batch()` 的注释）。名字里带计数器，既不撞会话里已有的
  /// （调用方自己 `PREPARE` 的），也不撞同一进程里别的连接（名字是**连接级**的，
  /// 其实撞不上，但计数器的另一个用处是让日志里能对上"哪一批"）。
  std::string next_statement_name() {
    return "uvcpp_batch_" + std::to_string(++statement_seq_);
  }

  /// `DEALLOCATE` 失败**不算批量失败**：语句已经在服务端跑完了，剩一条同名语句
  /// 最多让下一批撞 `42P05`，而下一批用的是新名字。所以这里只清结果、不报错。
  void deallocate(const std::string& name) {
    pg_result r(api().PQexec(conn_, ("DEALLOCATE " + name).c_str()));
  }

  void apply_timeout() {    if (!conn_) return;
    // 0 = 不限。`statement_timeout` 是**服务端**的取消机制 —— 客户端等着，
    // 到点了服务端把语句掐掉并回一条错误，连接本身还在。
    const std::string sql =
        "SET statement_timeout = " + std::to_string(timeout_ms_);
    exec_simple(sql.c_str(), nullptr);
  }

  PGconn* conn_ = nullptr;
  int timeout_ms_ = 5000;
  /// 事务状态：`execute_batch(atomic=true)` 靠它拒绝嵌套。PG 自己在事务块里
  /// 再发 `BEGIN` 只给一句 WARNING（"there is already a transaction in progress"）
  /// —— 静默折成一层，与 MySQL 同一种歧义。
  bool in_transaction_ = false;
  /// `execute_batch()` 用的语句名序号。连接级状态：`close()` 会换一条连接，
  /// 但句柄名在服务端也跟着没了 —— 序号只增不减不会撞。
  std::uint64_t statement_seq_ = 0;
};

std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_pgsql() {
  return std::unique_ptr<uvcpp_db_driver>(new pgsql_driver());
}

// ---------------------------------------------------------------------------
// 真异步：一条查询的等待发生在调用方那条 `uvcpp_loop` 上
// ---------------------------------------------------------------------------
//
// 走的正是 libpq 自己的异步协议，不是"把阻塞调用塞进线程池"：
//
//     PQsendQueryParams  把查询拼进连接的输出缓冲（不等往返）
//     PQflush            flush 到哪了：0 全发出去了 / 1 还堵着 / -1 断了
//     uv_poll            盯 `PQsocket()` 的 fd —— 可写就继续 flush，可读就收
//     PQconsumeInput     把服务端来的字节收进连接
//     PQisBusy           收齐了没有
//     PQgetResult        取一条结果（多语句会来好几条，最后一条算数，与 PQexec 一致）
//
// 为什么值得这么写（本机实测，`/tmp/adbrig`，见 `docs/benchmark.md` §4.24）：
// 走线程池时**每条在途查询各占一条工作线程**，池子只能按连接数定大小；而 256 条
// 工作线程本身就把每请求 CPU 抬到 61.6 µs，同步下界是 31.2 µs。

namespace {

/// 一条在途的真异步查询。**自己删自己**：两个 uv 句柄的关闭回调都到了就交付
/// 用户回调、然后 `delete this`。投递失败时由 `start_async_query` 自己删。
///
/// 连接归谁：任务只借 `PGconn*`，**不拥有也不关它**。连接坏掉时以
/// `NOT_CONNECTED` 完成，关它的是调用方（连接池据此丢弃）。
class pg_async_task {
 public:
  static bool start(PGconn* conn, uvcpp_loop* loop, int timeout_ms,
                    const std::string& sql,
                    const std::vector<uvcpp_db_value>& params,
                    uvcpp_db_async_done done, bool raw, std::string* err);

 private:
  pg_async_task(PGconn* conn, uvcpp_loop* loop, int timeout_ms,
                uvcpp_db_async_done done, bool raw)
      : conn_(conn), loop_(loop), timeout_ms_(timeout_ms),
        done_(std::move(done)), raw_(raw) {}
  pg_async_task(const pg_async_task&);
  pg_async_task& operator=(const pg_async_task&);

  bool init_handles(std::string* err);
  void send(const std::string& sql,
            const std::vector<uvcpp_db_value>& params);
  void on_io(int status, int events);
  void on_timeout();
  void drain_results();
  void finish(uvcpp_db_status st, std::string error);
  void release_handles();
  void deliver();

  static void poll_cb(uv_poll_t* h, int status, int events) {
    static_cast<pg_async_task*>(h->data)->on_io(status, events);
  }
  static void timer_cb(uv_timer_t* h) {
    static_cast<pg_async_task*>(h->data)->on_timeout();
  }
  static void close_cb(uv_handle_t* h) {
    pg_async_task* self = static_cast<pg_async_task*>(h->data);
    if (--self->open_handles_ == 0) self->deliver();
  }

  PGconn* conn_ = nullptr;
  uvcpp_loop* loop_ = nullptr;
  int timeout_ms_ = 0;
  uvcpp_db_async_done done_;
  /// 交付形态：false = 普通结果表，true = 原始结果。
  bool raw_ = false;

  uv_poll_t poll_;
  uv_timer_t timer_;
  bool poll_open_ = false;
  bool timer_open_ = false;
  int open_handles_ = 0;

  bool want_write_ = false;
  bool finishing_ = false;
  uvcpp_db_status status_ = uvcpp_db_status::EXEC_FAILED;
  std::string error_;
  PGresult* result_ = nullptr;
};

bool pg_async_task::init_handles(std::string* err) {
  const int fd = api().PQsocket(conn_);
  if (fd < 0) {
    *err = "PQsocket() 拿不到连接的套接字";
    return false;
  }
  uv_loop_t* loop = reinterpret_cast<uv_loop_t*>(loop_->get_handle());
#if defined(_WIN32)
  const int rc = uv_poll_init_socket(loop, &poll_,
                                     static_cast<uv_os_sock_t>(fd));
#else
  const int rc = uv_poll_init(loop, &poll_, fd);
#endif
  if (rc != 0) {
    *err = std::string("uv_poll_init 失败（") + uv_strerror(rc) + "）";
    return false;
  }
  poll_.data = this;
  poll_open_ = true;
  ++open_handles_;
  // 计时器是**安全网**，init 不上就不设超时（查询照样跑）—— 服务端那边还有
  // `statement_timeout` 兜着，所以这不是"没有超时"，只是少一道客户端保险。
  if (uv_timer_init(loop, &timer_) == 0) {
    timer_.data = this;
    timer_open_ = true;
    ++open_handles_;
  }
  return true;
}

void pg_async_task::send(const std::string& sql,
                         const std::vector<uvcpp_db_value>& params) {
  std::vector<std::string> storage;
  std::vector<const char*> values;
  encode_params(params, &storage, &values);

  if (!api().PQsendQueryParams(conn_, sql.c_str(),
                               static_cast<int>(params.size()), nullptr,
                               values.empty() ? nullptr : &values[0], nullptr,
                               nullptr, 0)) {
    const bool bad = api().PQstatus(conn_) != CONNECTION_OK;
    finish(bad ? uvcpp_db_status::NOT_CONNECTED : uvcpp_db_status::EXEC_FAILED,
           std::string("PQsendQueryParams 失败：") +
               api().PQerrorMessage(conn_));
    return;
  }

  const int flushed = api().PQflush(conn_);
  if (flushed < 0) {
    finish(uvcpp_db_status::NOT_CONNECTED,
           std::string("把查询写给 PostgreSQL 时连接断了：") +
               api().PQerrorMessage(conn_));
    return;
  }
  want_write_ = (flushed != 0);
  const int rc = uv_poll_start(
      &poll_, want_write_ ? (UV_READABLE | UV_WRITABLE) : UV_READABLE,
      poll_cb);
  if (rc != 0) {
    finish(uvcpp_db_status::EXEC_FAILED,
           std::string("启动轮询失败（") + uv_strerror(rc) + "）");
    return;
  }
  // 客户端的保险比服务端的 `statement_timeout` **晚 1 秒**：正常情况下该由
  // 服务端那条干净地报 `57014 query_canceled`（连接还能用），只有在连接整个
  // 哑掉时才会走到这里。
  if (timer_open_ && timeout_ms_ > 0) {
    uv_timer_start(&timer_, timer_cb,
                   static_cast<uint64_t>(timeout_ms_) + 1000, 0);
  }
}

void pg_async_task::on_io(int status, int events) {
  if (finishing_) return;
  if (status != 0) {
    finish(uvcpp_db_status::NOT_CONNECTED,
           std::string("轮询 PostgreSQL 的套接字失败（") + uv_strerror(status) +
               "）");
    return;
  }
  if ((events & UV_WRITABLE) != 0) {
    const int flushed = api().PQflush(conn_);
    if (flushed < 0) {
      finish(uvcpp_db_status::NOT_CONNECTED,
             std::string("把查询写给 PostgreSQL 时连接断了：") +
                 api().PQerrorMessage(conn_));
      return;
    }
    if (flushed == 0) {
      want_write_ = false;
      uv_poll_start(&poll_, UV_READABLE, poll_cb);
    }
  }
  if ((events & UV_READABLE) != 0) drain_results();
}

void pg_async_task::drain_results() {
  if (!api().PQconsumeInput(conn_)) {
    finish(uvcpp_db_status::NOT_CONNECTED,
           std::string("读 PostgreSQL 的结果失败：") +
               api().PQerrorMessage(conn_));
    return;
  }
  // 与 `PQexec` 同一套规矩：多语句会给好几条结果，**最后一条算数**，前面那些
  // 当场清掉（不认它们就不会有人去清，每次都是几 KB 的泄漏）。
  while (!api().PQisBusy(conn_)) {
    PGresult* r = api().PQgetResult(conn_);
    if (r == nullptr) {
      finish(uvcpp_db_status::OK, std::string());
      return;
    }
    if (result_ != nullptr) api().PQclear(result_);
    result_ = r;
  }
}

void pg_async_task::on_timeout() {
  // 到点了还没有结果 ⇒ 这条连接上还压着一条查询，**不能再用**。用
  // `NOT_CONNECTED` 报告（而不是 `EXEC_FAILED`）就是为了让连接池丢掉它：
  // 交回池子的下一只手会读到上一条查询的应答。
  finish(uvcpp_db_status::NOT_CONNECTED,
         "查询超过 " + std::to_string(timeout_ms_) +
             " ms 没有结果，连接已不可复用");
}

void pg_async_task::finish(uvcpp_db_status st, std::string error) {
  if (finishing_) return;
  finishing_ = true;
  status_ = st;
  error_ = std::move(error);
  release_handles();
}

void pg_async_task::release_handles() {
  // 只关句柄，**不动连接**：fd 归 libpq，`uv_poll` 的关闭不会关它。
  if (poll_open_) {
    uv_poll_stop(&poll_);
    uv_close(reinterpret_cast<uv_handle_t*>(&poll_), close_cb);
    poll_open_ = false;
  }
  if (timer_open_) {
    uv_timer_stop(&timer_);
    uv_close(reinterpret_cast<uv_handle_t*>(&timer_), close_cb);
    timer_open_ = false;
  }
}

void pg_async_task::deliver() {
  uvcpp_db_async_result out;
  out.status = status_;
  out.error = error_;
  if (result_ != nullptr) {
    // **只有已经判定为 OK 的那条结果才拿 `result_` 去覆盖状态。**
    // 对端死掉时 libpq 会先递上来一条 `PGRES_FATAL_ERROR`（"terminating
    // connection due to administrator command"），紧接着下一次轮询才报
    // EBADF —— 如果不加这道门，`fill_table_from` 会把已经定好的
    // `NOT_CONNECTED` 改写成 `EXEC_FAILED`，池子于是把一条**死了的**连接
    // 还回空闲表（实测：`test_not_connected_on_peer_death` 就是这么红的）。
    bool result_owned = false;
    if (uvcpp_db_ok(out.status)) {
      if (raw_) {
        out.status = fill_raw_from(conn_, result_, &out.raw, &out.error);
        // `fill_raw_from` 接管 `result_` 的所有权，成功失败都一样。
        result_owned = true;
      } else {
        out.status = fill_table_from(conn_, result_, &out.table, &out.error,
                                     nullptr);
      }
    }
    // Table mode never took ownership. Raw mode takes it only when
    // `fill_raw_from` was called; a pre-existing failure status must still
    // release the libpq result here.
    if (!result_owned) {
      api().PQclear(result_);
    }
    result_ = nullptr;
  }
  if (!uvcpp_db_ok(out.status) && out.error.empty()) {
    out.error = uvcpp_db_status_name(out.status);
  }
  // 原始模式：失败也要给一个**有效**的空结果（调用方可能已经拿了它的副本），
  // 与 `query_raw` 同步那条路的契约一致。
  if (raw_ && !out.raw.valid()) out.raw = db_detail::raw_empty_result();
  auto done = std::move(done_);
  done_ = uvcpp_db_async_done();
  if (done) {
    // `done` 里可能关掉这条连接（连接池按 `NOT_CONNECTED` 丢弃它）—— 上面已经
    // 是最后一次碰 `conn_`，所以从这里往下不再解引用它。
    done(std::move(out));
  }
  delete this;
}

bool pg_async_task::start(PGconn* conn, uvcpp_loop* loop, int timeout_ms,
                          const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          uvcpp_db_async_done done, bool raw, std::string* err) {
  pg_async_task* task = new (std::nothrow)
      pg_async_task(conn, loop, timeout_ms, std::move(done), raw);
  if (task == nullptr) {
    *err = "分配异步查询任务失败";
    return false;
  }
  // 句柄先建、查询后发：反过来的话，"发出去了但建不出句柄"会留下一条**压着
  // 结果**的连接，而那时我们连一条完成回调都没法给。
  if (!task->init_handles(err)) {
    delete task;
    return false;
  }
  task->send(sql, params);
  return true;
}

bool start_async_query(PGconn* conn, uvcpp_loop* loop, int timeout_ms,
                       const std::string& sql,
                       const std::vector<uvcpp_db_value>& params,
                       uvcpp_db_async_done done, bool raw, std::string* err) {
  return pg_async_task::start(conn, loop, timeout_ms, sql, params,
                              std::move(done), raw, err);
}

}  // namespace


}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE && UVCPP_DB_PGSQL_ENABLE

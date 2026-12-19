/**
 * @file src/db/uvcpp_db_mysql.cpp
 * @brief MySQL 后端。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 两条通道，不能混：
 *
 *   * **预处理语句**（非空参数）走 `mysql_stmt_*`，参数与结果都按二进制读；
 *   * **裸通道**（空参数）走 `mysql_query`，因为服务端在预处理协议上**拒绝**
 *     `CREATE` / `ALTER` / `DROP`（报 1295），而建表恰恰是本模块要支持的。
 *
 * 时间/日期列在预处理协议里是**二进制** `MYSQL_TIME`，长度报
 * `sizeof(MYSQL_TIME)`；拿通用字符缓冲去接会写穿。所以
 * `is_binary_temporal()` 单独走一条路。
 */
#include "db/uvcpp_db_driver.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE && UVCPP_DB_MYSQL_ENABLE

// `mysql.h` 本身（含"各家发行版装在哪儿"那两级查找）与**要哪些符号**都在这个头
// 里 —— 那份 39 个符号的清单这个文件与它各用一半：这边展开成绑定/初始化，
// 那边展开成结构体成员。理由写在 `uvcpp_db_mysql_api.h` 的开头。
#include "db/uvcpp_db_mysql_api.h"
#include "db/uvcpp_db_raw_internal.h"

#if UVCPP_DB_RUNTIME_LOAD
#include "db/uvcpp_db_runtime_load.h"
#endif

#include <cctype>
#include <cerrno>
#include <chrono>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace uvcpp {
namespace db_detail {

// ---------------------------------------------------------------------------
// 那 39 个符号从哪来：两条形态，一个调用点
// ---------------------------------------------------------------------------
// 不开 `UVCPP_DB_RUNTIME_LOAD`（默认）时就是**直接链接**：表在编译期填好，每个
// 成员都是指向链接器解析过的符号的地址常量，落在 `.data.rel.ro` 里 —— 没有运行时
// 初始化，`nm -u` 里那 39 个符号照旧由链接行提供，今天的行为一个字没变。
//
// 开了之后改成**运行时加载**：先打开一份客户端库，再逐个取符号填表。收益不在库里，
// 在**用这份预编译包的人**身上：`DT_NEEDED` 是**加载期**解析的，链上
// libmysqlclient 意味着"没装 MySQL 客户端库的机器上连加载都失败"，哪怕一行 db
// 代码都不跑、只用 HTTP 也一样。改成运行时加载之后，那种机器上除了"真去连 MySQL"
// 之外一切照常，而真去连时拿到的是一句写清了试过哪些名字的话。
//
// 代价是**少了一层链接器兜底**：这条路上那 39 个符号一个都不出现在 `nm -u` 里，
// 所以"清单少写一个成员"不会有链接错误替你抓，第一次调用它就是跳到空指针。
// 这正是上面那份清单只写一遍、由 X 宏展开到三处的唯一理由。
#if UVCPP_DB_RUNTIME_LOAD

namespace {

/// 候选名。顺序是"最可能命中"的顺序，而**不是**字典序：
///
///   * 带版本号的 soname 排前面：运行时机器上装的是 `libmysqlclient21` /
///     `libmariadb3` 这种**运行时**包，不带版本号的 `libmysqlclient.so` 那个
///     符号链接属于 `-dev` 包，没装 dev 的机器上根本不存在 —— 把它排前面会让
///     "装了的机器反而找不到"。
///   * MariaDB 的 `libmariadb` 必须在列：它与 libmysqlclient **ABI 兼容**
///     （同一个 C API，MariaDB 是 MySQL 的分支），Debian/Ubuntu 上
///     `libmysqlclient21` 与 `libmariadb3` 常常只装后者。少了它，一个
///     `apt install mariadb-client` 的机器会被判成"没装客户端库"。
///   * `libmysqlclient.so.24` / `.so.21` 都列：前者是 MySQL 8.4 起换的 soname，
///     后者是 8.0/MariaDB 时代最广的那一个（"20"是 5.7 的，也能用，但它已经不
///     在任何还支持的发行版里，列它只增加噪音 —— 真遇到的话 `-dev` 的那个
///     `.so` 和 `libmariadb.so.3` 都在前面兜着）。
const char* const kClientLibraryNames[] = {
#if defined(_WIN32)
    // Windows 上没有 soname 那一套：DLL 名由构建者定，而这几个是官方与
    // vcpkg/msys2 各自给的默认名。`libmysql.dll` 是 vcpkg 的，`libmariadb.dll`
    // 是 MariaDB Connector/C 的。
    "libmysql.dll",
    "libmariadb.dll",
    "mysqlclient.dll",
    nullptr
#elif defined(__APPLE__)
    "libmysqlclient.21.dylib",
    "libmariadb.3.dylib",
    "libmysqlclient.dylib",
    nullptr
#else
    "libmysqlclient.so.21",
    "libmysqlclient.so.24",
    "libmariadb.so.3",
    "libmysqlclient.so",
    nullptr
#endif
};

/// 逐个取符号。**缺一个就整张表作废**（返回 false），不"取到几个算几个"：
/// 半张表比没有表更坏 —— 前 20 个函数能用、第 21 个跳到空指针，而这种错要到
/// 用户跑某一句特定的 SQL 时才现形。缺哪个用 `missing` 报出去（它是 **#name**，
/// 与 `nm -u` 里的拼法一致）。
bool bind_client_api(void* handle, mysql_api* t, const char** missing) {
#define UVCPP_DB_MYSQL_BIND(name)                    \
  t->name = reinterpret_cast<decltype(t->name)>(     \
      uvcpp_db_lookup_symbol(handle, #name));        \
  if (t->name == nullptr) {                          \
    *missing = #name;                                \
    return false;                                    \
  }
  UVCPP_DB_MYSQL_SYMBOLS(UVCPP_DB_MYSQL_BIND)
#undef UVCPP_DB_MYSQL_BIND
  return true;
}

/// 加载结论。`table` 只在 `ok` 为真时可信；失败时它是一张**全空**的表，这是
/// 故意的 —— 调用点本该先看 `error`，万一漏看，空指针比野指针好定位。
struct api_state {
  mysql_api table;
  bool ok;
  std::string loaded_name;
  std::string error;
};

api_state load_client_api() {
  api_state st = {mysql_api(), false, std::string(), std::string()};

  std::string tried;
  void* handle = uvcpp_db_open_client_library(kClientLibraryNames,
                                              "UVCPP_DB_MYSQL_LIBRARY", &tried,
                                              &st.loaded_name);
  if (handle == nullptr) {
    st.error =
        "加载 MySQL 客户端库失败，试过这些名字都没打开：" + tried +
        "。装一个 MySQL 或 MariaDB 的**客户端库**（Debian/Ubuntu 上是 "
        "libmysqlclient21 或 libmariadb3，RHEL 系是 mysql-libs 或 "
        "mariadb-connector-c），或者把环境变量 UVCPP_DB_MYSQL_LIBRARY 指到那份"
        "动态库的完整路径。只用 SQLite 的话不用管这一条。";
    return st;
  }

  const char* missing = nullptr;
  if (!bind_client_api(handle, &st.table, &missing)) {
    // 这条与"没装库"是**两回事**，所以措辞要分开：库在，只是版本不对（或者
    // 拿到的不是 MySQL 客户端库）。把文件名写进去，否则没法定位。
    st.error = "MySQL 客户端库 " + st.loaded_name + " 里缺少符号 " + missing +
               " —— 版本太旧或不是 MySQL/MariaDB 的客户端库。";
    return st;
  }
  st.ok = true;
  return st;
}

api_state& client_api_state() {
  // C++11 的函数内静态量：初始化**线程安全**（magic static），且不是编译期
  // 初始化 ⇒ 加载发生在**第一次真的要用 MySQL** 的时候，不是加载这份库的时候。
  // 后者很重要：把 dlopen 放进命名空间作用域的动态初始化里，任何 `import`/链上
  // 这份库的程序都会在启动时去开一次 libmysqlclient。
  static api_state st = load_client_api();
  return st;
}

}  // namespace

const mysql_api& uvcpp_db_mysql_api() { return client_api_state().table; }

const std::string& uvcpp_db_mysql_load_error() {
  return client_api_state().error;
}

#else  // 直接链接

namespace {

/// 编译期就填好的表。每一项都是地址常量 ⇒ 静态初始化，没有运行时开销，
/// 也没有"这个变量初始化了没有"的问题。
#define UVCPP_DB_MYSQL_ADDR(name) &::name,
const mysql_api kClientApi = {UVCPP_DB_MYSQL_SYMBOLS(UVCPP_DB_MYSQL_ADDR)};
#undef UVCPP_DB_MYSQL_ADDR

}  // namespace

const mysql_api& uvcpp_db_mysql_api() { return kClientApi; }

#endif  // UVCPP_DB_RUNTIME_LOAD

namespace {

/// 那把函数表，短名字。下面每一处对客户端库的调用都写成 `api().mysql_xxx(...)`。
///
/// 是一个**函数**而不是一个文件级的 `const mysql_api& api = ...`：后者是动态
/// 初始化，会让 dlopen 发生在**这份库被加载的时候**，而不是"要用 MySQL 的时候"。
/// 名字取短是因为它要出现在 82 行里，而每一行都是 `api().` 开头 —— 长的前缀
/// 会把真正的信息（调的是哪个函数）挤出视野。
const mysql_api& api() { return uvcpp_db_mysql_api(); }

/// `MYSQL_BIND::is_null` / `::error` 指向的元素类型：MySQL 8 是 `bool`，
/// MySQL 5.7 与 MariaDB 是 `my_bool`（即 `char`）。写死哪一个都会在另一半
/// 生态上编不过（`cannot convert 'unsigned char*' to 'bool*'`），所以从成员
/// 自己的类型反推一次，下面所有标志缓冲都用这个别名。
typedef typename std::remove_pointer<decltype(MYSQL_BIND::is_null)>::type
    mysql_flag_type;

/// 死锁（`ER_LOCK_DEADLOCK`）。InnoDB 报这个错时会**回滚整个事务**，
/// 所以它不是"这条语句失败了"，而是"你手上一笔交易没了"。
const unsigned int kErrLockDeadlock = 1213;

/// 锁等待超时（`ER_LOCK_WAIT_TIMEOUT`）：这条**不**回滚事务，等一等重试是对的。
const unsigned int kErrLockWaitTimeout = 1205;

/// 预处理协议不支持这条语句（`ER_UNSUPPORTED_PS`）。旧服务端（5.7 及更早）对
/// `CREATE` / `ALTER` / `DROP` 报这个，而建表恰恰是本模块要支持的，所以见到它
/// 要**退到裸通道**去跑，不能当成准备失败交给调用方。
///
/// 8.0.46 上实测：二进制协议**是**能 prepare 并 execute DDL 的（`CREATE TABLE`
/// / `DROP TABLE` 都是 `prepare OK params=0 execute=0`），所以这条回退在
/// 现代服务端上根本不触发 —— 它是给旧服务端和 MariaDB 留的路，本机没有那个
/// 版本，所以**这条路没有实测覆盖**，别把它当成"跑过"。
const unsigned int kErrUnsupportedPs = 1295;

/// `LOAD DATA LOCAL INFILE` 的两条"这个能力没开"的错误号。两个都要单独认，
/// 因为它们的**责任方不同**、给调用方的出路也不同（见 `bulk_load()` 的文案）：
///
///   * 3948 —— MySQL 8.4 起服务端 `local_infile` 默认 OFF，由 **DBA** 打开；
///   * 2000 —— 客户端库拒了这次 LOCAL 传输（`MYSQL_OPT_LOCAL_INFILE=0`，或
///     这份客户端库把 LOCAL 编译掉了），由**构建/配置**决定。
///
/// MariaDB 11.8 上是服务端关着时报 **4166**（"server or client has disabled the
/// local infile capability"），本机实测；它同样归到"服务端未开启"那一句里，
/// 因为客户端侧我们两处都设了。
const unsigned int kErrLocalInfileDisabled = 3948;
const unsigned int kErrLocalInfileForbidden = 2000;
const unsigned int kErrLocalInfileMariaDisabled = 4166;

const int kMaxRetries = 3;
const int kRetryBaseDelayMs = 50;

/// 预处理语句读结果时每列的预分配上限。`MYSQL_FIELD::length` 是列的**最大**
/// 字节数：`LONGBLOB` / `JSON`（内部即 LONGBLOB）报 `4294967295`（4 GiB），
/// 照它 `resize` 会让每列吃掉 4 GiB（`mysql_stmt_bind_result` 还会碰整块内存）。
/// 这里只预分配上限以内的缓冲，真实值超出时由 `mysql_stmt_fetch` 返回
/// `MYSQL_DATA_TRUNCATED` 置位 `error[i]`，再用 `mysql_stmt_fetch_column`
/// 按 `lengths[i]` 补取全长 —— 既不会爆内存，也绝不截断。
const size_t kMaxResultPrealloc = 64 * 1024;

/// 裸通道（`mysql_query`，文本协议）上的失败该报哪个返回码。
///
/// 文本协议是服务端**一步**做完"解析 + 执行"，两种错从同一个出口回来，只能按
/// 错误号分：下面这几号是「服务端根本没接受这条语句」——而返回码表里
/// `PREPARE_FAILED` 那一格的原文正是"SQL 语法错、表/列不存在"，它也明说了
/// "裸通道也会把「没有这个表」报在这里"。剩下的（1062 唯一键冲突、1213 死锁、
/// 1205 锁等待超时、权限不足……）都是语句**被接受了**、执行时才出事，归
/// `EXEC_FAILED`。
///
/// ★ 不这么分的话，同一句写错的 SQL 在 SQLite 上报 `PREPARE_FAILED`、在 MySQL
/// 上报 `EXEC_FAILED`，而调用方没法靠返回码决定"改 SQL 还是重试" —— 换连接串
/// 不该等于换语义。
///
/// 用数字而不是 `ER_*` 宏：`mysqld_error.h` **不在** `mysql.h` 的 include 链上
/// （链上的是 `errmsg.h`，只有客户端那批 `CR_*`），各家发行版与 MariaDB 装在
/// 哪、有没有装都不一定。编不过的宏不如一个带名字注释的数字。
uvcpp_db_status raw_channel_status(unsigned int code) {
  switch (code) {
    case 1049:  // ER_BAD_DB_ERROR —— 库不存在
    case 1051:  // ER_BAD_TABLE_ERROR —— DROP/ALTER 的表不存在
    case 1054:  // ER_BAD_FIELD_ERROR —— 列不存在
    case 1064:  // ER_PARSE_ERROR —— 语法错
    case 1109:  // ER_UNKNOWN_TABLE
    case 1146:  // ER_NO_SUCH_TABLE
      return uvcpp_db_status::PREPARE_FAILED;
    default:
      return uvcpp_db_status::EXEC_FAILED;
  }
}

/// SQL 文本里有没有占位符。**故意不看上下文**（引号、注释、转义都不管）：
/// 这个判据只用来挑通道，假的"有"代价是多走一次二进制协议（服务端数出来的
/// `param_count` 照样是 0），假的"没有"才会让 `?` 落到裸通道上被当成语法错。
/// 宁可多报，不可漏报。
bool sql_has_placeholder(const std::string& sql) {
  return sql.find('?') != std::string::npos;
}

/// 保存点名字的引号：反引号，内部反引号翻倍。与 `quote_identifier()` 同一套
/// 规则，区别只在**不需要连接** —— 保存点这几条语句本身就要发到那条连接上，
/// 先借一次连接拿引号字符只会多一条用不上的分支。名字的字符集已由
/// `uvcpp_db_client` 限死成 `[A-Za-z0-9_]{1,32}`，所以"翻倍"这一步在这个
/// 白名单上从不触发。
std::string backtick_identifier(const std::string& ident) {
  std::string out = "`";
  for (size_t i = 0; i < ident.size(); ++i) {
    if (ident[i] == '`') out.push_back('`');
    out.push_back(ident[i]);
  }
  out.push_back('`');
  return out;
}

/// `mysql_server_init` 每进程只该调一次，而且它**不是线程安全**的
/// （文档原话：调用它之前不能起别的线程）。用 `std::call_once` 收口。
///
/// ★ 这里写的是**符号名** `mysql_server_init`，不是源码里那个 `mysql_library_init`
/// —— 后者在 `mysql.h:421` 上是一条 `#define`，而 `nm -u` 里出现的是前者。
/// 表里的成员名一律照符号名（清单是从 `nm -u` 抄的），所以这一处也跟着改。
///
/// 空表也要能过：运行时加载失败时 `api()` 交出来的每个成员都是空指针，所以
/// 先判一下再调 —— 这个函数在**构造函数**里被调用，那时还没有 `err` 可以带
/// 原因出去，所以不能在这里报错（真要报错的地方是 `open()`）。
void ensure_library_initialized() {
  static std::once_flag once;
  std::call_once(once, []() {
    const mysql_api& a = api();
    if (a.mysql_server_init != nullptr) {
      a.mysql_server_init(0, nullptr, nullptr);
    }
  });
}

/// 这些类型驱动按**二进制** `MYSQL_TIME` 写、`length` 报 `sizeof(MYSQL_TIME)`。
/// 用通用字符缓冲接会写穿（DATE/TIME 与 DATETIME 一样，不是只有 DATETIME）。
bool is_binary_temporal(enum_field_types type) {
  return type == MYSQL_TYPE_TIMESTAMP || type == MYSQL_TYPE_DATETIME ||
         type == MYSQL_TYPE_DATE || type == MYSQL_TYPE_TIME;
}

std::string format_time(const MYSQL_TIME& t, enum_field_types type) {
  char buf[48];
  if (type == MYSQL_TYPE_DATE) {
    uvcpp_snprintf(buf, sizeof(buf), "%04u-%02u-%02u",
                  static_cast<unsigned>(t.year), static_cast<unsigned>(t.month),
                  static_cast<unsigned>(t.day));
  } else if (type == MYSQL_TYPE_TIME) {
    // 负的 TIME 合法（MySQL 的 TIME 是区间量，不只是"一天里的时刻"）。
    uvcpp_snprintf(buf, sizeof(buf), "%s%02u:%02u:%02u", t.neg ? "-" : "",
                  static_cast<unsigned>(t.hour),
                  static_cast<unsigned>(t.minute),
                  static_cast<unsigned>(t.second));
  } else {
    uvcpp_snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                  static_cast<unsigned>(t.year), static_cast<unsigned>(t.month),
                  static_cast<unsigned>(t.day), static_cast<unsigned>(t.hour),
                  static_cast<unsigned>(t.minute),
                  static_cast<unsigned>(t.second));
  }
  return std::string(buf);
}

/// `MYSQL_TIME` 全零 = 0000-00-00（MySQL 允许的"零日期"，除非开了
/// NO_ZERO_DATE）。它不是 NULL —— 但读出来是一片 0，直接转字符串会得到
/// "0000-00-00"，而使用方往往当成"没值"。这里按 NULL 处理，与旧实现一致。
bool is_zero_time(const MYSQL_TIME& t) {
  return t.year == 0 && t.month == 0 && t.day == 0 && t.hour == 0 &&
         t.minute == 0 && t.second == 0;
}


/// 丢弃当前语句之后剩余的**所有**结果集。
/// `CLIENT_MULTI_STATEMENTS` 打开后，一次 `mysql_query()` 里的分号后面的语句
/// 会各自产生结果集。协议要求客户端把每一个都读完（`mysql_store_result` +
/// `mysql_free_result`），再用 `mysql_next_result()` 前进；否则连接停在
/// "Commands out of sync" 状态，**下一条查询必定失败**。
///
/// 返回值：读完的额外结果集个数（含无结果集的语句，每个也算一次 next）。
static int drain_remaining_results(MYSQL* conn) {
  int extra = 0;
  while (api().mysql_more_results(conn) > 0) {
    if (api().mysql_next_result(conn) != 0) break;
    MYSQL_RES* r = api().mysql_store_result(conn);
    if (r) api().mysql_free_result(r);
    ++extra;
  }
  return extra;
}


/// 文本协议（`mysql_store_result`）回来的是**字符串**，按列的声明类型还原。
/// 这是 MySQL 文本协议与二进制协议的区别：二进制协议里 `MYSQL_TIME` 是结构体、
/// 整数是字节，文本协议里一律是十进制/日期字符串。
///
/// 富类型（1.15.2 起）：
///
///   * `DECIMAL` / `NEWDECIMAL` 走 `uvcpp_db_type::DECIMAL`：**原始十进制文本**
///     原样保留，`to_double()` 才丢精度。precision / scale 来自
///     `MYSQL_FIELD.length` / `.decimals`（见 `decimal_params`）。
///   * `JSON`（245）走 `JSON`：文本原样保留（服务端会给一个规范化过的文本，
///     本层不再格式化）。
///   * `TIMESTAMP` 仍是 `DATETIME` —— MySQL 的 TIMESTAMP 没有时区偏移可读
///     （它按会话 `time_zone` 转成字符串），所以**不**标成 `TIMESTAMP_TZ`：
///     把"会话时区"当成"值的时区"是猜，而不是报。
/// `MYSQL_FIELD` → DECIMAL 的 (precision, scale)；定义在下面（`value_from_text`
/// 要用它，而它自己要用 `UNSIGNED_FLAG` 那一批宏）。
void decimal_params(const MYSQL_FIELD* field, int* precision, int* scale);

/// 把"文本协议回来的一格"还原成合适的值。
uvcpp_db_value value_from_text(const char* data, unsigned long len,
                               enum_field_types type,
                               const MYSQL_FIELD* field = nullptr) {
  if (!data) return uvcpp_db_value();
  const std::string text(data, static_cast<size_t>(len));
  switch (type) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_YEAR:
      // YEAR 在 MySQL 里是 1901..2155 的整数，走整型。
      return uvcpp_db_value(
          static_cast<int64_t>(std::strtoll(text.c_str(), nullptr, 10)));
    case MYSQL_TYPE_DECIMAL:
    case MYSQL_TYPE_NEWDECIMAL: {
      int precision = -1, scale = -1;
      decimal_params(field, &precision, &scale);
      return uvcpp_db_value::decimal(text, precision, scale);
    }
    case MYSQL_TYPE_FLOAT:
    case MYSQL_TYPE_DOUBLE:
      return uvcpp_db_value(std::strtod(text.c_str(), nullptr));
    case MYSQL_TYPE_JSON:
      return uvcpp_db_value::json(text);
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE:
      return uvcpp_db_value::date(text);
    case MYSQL_TYPE_TIME:
      return uvcpp_db_value::time(text);
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_TIMESTAMP:
      return uvcpp_db_value::datetime(text);
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
      // ★ 这四个标签**既是 BLOB 也是 TEXT**：服务端对两者报同一个类型
      // （都是 `MYSQL_TYPE_BLOB` = 252），分它们的是**字符集**，那一步在
      // `is_byte_column()` 里做了。走到这个函数的一律是**非字节列**（字节列
      // 在调用点就被拦下走 `blob()`），所以这里只能按文本还原。
      //
      // 早先这里对 BLOB 家族一律返回 `blob(text)`，于是 `s_val TEXT` 读出来
      // 是个 blob：`to_json()` 打出 `[blob 5 bytes]` 而不是 `"hello"`，
      // 而**不报任何错**。
      return uvcpp_db_value(text);
    case MYSQL_TYPE_GEOMETRY:
    case MYSQL_TYPE_BIT:
      // 这两个没有"文本形态"，不经字符集判断，`is_byte_column()` 也一律返回真
      // —— 保留在这里只是让本函数**单独看**时不会把它们的字节当文本。
      return uvcpp_db_value::blob(text);
    default:
      // STRING / VAR_STRING / VARCHAR / ENUM / SET / 以及认不出来的：
      // 一律按文本。JSON 特意归这一类（旧实现把它塞进 Blob）—— 它是 utf8 文本，
      // 当二进制抛出去只会让调用方多做一次解码。
      return uvcpp_db_value(text);
  }
}

/// `MYSQL_FIELD` → DECIMAL 的 (precision, scale)。
///
/// `decimals` 直接就是 scale（本机 8.4 实测：`DECIMAL(30,10)` 报 10）。
/// precision 头里**没有**这个字段：`length` 是文本最大宽度（符号 + 小数点都在
/// 里面），公式是 `p + 2`（有符号）/ `p + 1`（无符号），所以 `length - 2`（再
/// 按 `UNSIGNED_FLAG` 修正）就是 p。声明了 `ZEROFILL` 时再减 1（公式里那个 `+2`
/// 的一格是零填充符号）。取不出一个正数就给 -1（"不知道"）。
void decimal_params(const MYSQL_FIELD* field, int* precision, int* scale) {
  *precision = -1;
  *scale = -1;
  if (field == nullptr) return;
  const int s = static_cast<int>(field->decimals);
  *scale = s >= 0 ? s : -1;
  const unsigned long len = field->length;
  if (len == 0) return;
  int p = static_cast<int>(len) - 2;
  if ((field->flags & UNSIGNED_FLAG) != 0) ++p;  // 无符号没有负号那一格
  if ((field->flags & ZEROFILL_FLAG) != 0) --p;  // 零填充又少一格
  if (p > 0) *precision = p;
}

/// `enum_field_types` → 稳定的类型名（`native_type_name()` 用）。只覆盖本模块
/// 认得出的那些；认不出的给空串（= 后端没报）—— 客户端库的枚举值随版本增减，
/// 编一个名字出来比留空更误导。
const char* mysql_type_name(enum_field_types type) {
  switch (type) {
    case MYSQL_TYPE_TINY: return "tinyint";
    case MYSQL_TYPE_SHORT: return "smallint";
    case MYSQL_TYPE_INT24: return "mediumint";
    case MYSQL_TYPE_LONG: return "int";
    case MYSQL_TYPE_LONGLONG: return "bigint";
    case MYSQL_TYPE_YEAR: return "year";
    case MYSQL_TYPE_FLOAT: return "float";
    case MYSQL_TYPE_DOUBLE: return "double";
    case MYSQL_TYPE_DECIMAL: return "decimal";
    case MYSQL_TYPE_NEWDECIMAL: return "decimal";
    case MYSQL_TYPE_JSON: return "json";
    case MYSQL_TYPE_DATE: return "date";
    case MYSQL_TYPE_NEWDATE: return "date";
    case MYSQL_TYPE_TIME: return "time";
    case MYSQL_TYPE_DATETIME: return "datetime";
    case MYSQL_TYPE_TIMESTAMP: return "timestamp";
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB: return "blob";
    case MYSQL_TYPE_STRING: return "char";
    case MYSQL_TYPE_VAR_STRING: return "varchar";
    case MYSQL_TYPE_VARCHAR: return "varchar";
    case MYSQL_TYPE_BIT: return "bit";
    case MYSQL_TYPE_GEOMETRY: return "geometry";
    default: return "";
  }
}

/// 这一列该不该当**字节**看。两层判据，缺一不可：
///
///  1. **先按类型收窄。** 判据不能写成"`charsetnr == 63` 就是字节"：
///     `DECIMAL` / `INT` 这些**数值**列的 `charsetnr` 同样是 63（binary
///     collation）—— 照那条一刀切的话，金额列会以 blob 的形式抛出来，而调用方
///     拿 `to_double()` 得到的是 0。
///  2. **在"文本系"这几个类型上，字符集才是那根分界线。**
///
/// ★ BLOB 家族（`TINY`/`MEDIUM`/`LONG_BLOB`）**同样要判字符集** —— 当初这里对
/// 它们一律返回 true，于是 `s_val TEXT` 读回来是个 blob、`to_json()` 打出
/// `[blob 5 bytes]`，**且不报任何错**。原因在协议里：`TEXT` 与 `BLOB` 是**同一个
/// 类型标签**，服务端两个都报 `MYSQL_TYPE_BLOB`（252），唯一的区别就是
/// `charsetnr` —— 本机 8.0.46 上实测：
///
///     s_val TEXT  -> type=252 charsetnr=255   （列自己的排序规则 utf8mb4）
///     b_val BLOB  -> type=252 charsetnr=63    （binary collation）
///     v_val VARBINARY(32) -> type=253 charsetnr=63
///
/// 三种走法（裸通道的 `query_raw`、二进制通道的 `read_prepared_result`、
/// 以及 `value_from_column`）都经过这一个函数，所以这一处修完全修好。
bool is_byte_column(const MYSQL_FIELD& field) {
  switch (field.type) {
    case MYSQL_TYPE_BLOB:
    case MYSQL_TYPE_TINY_BLOB:
    case MYSQL_TYPE_MEDIUM_BLOB:
    case MYSQL_TYPE_LONG_BLOB:
    case MYSQL_TYPE_STRING:
    case MYSQL_TYPE_VAR_STRING:
    case MYSQL_TYPE_VARCHAR:
      // 63 = binary collation。`STRING`/`VAR_STRING`/`VARCHAR` 里它是
      // `BINARY`/`VARBINARY`；BLOB 家族里它就是"这是 BLOB 不是 TEXT"。
      return field.charsetnr == 63;
    case MYSQL_TYPE_GEOMETRY:
    case MYSQL_TYPE_BIT:
      // 这两个没有"文本形态"，不经字符集判断。
      return true;
    default:
      return false;
  }
}

/// 原始模式：`MYSQL_FIELD.type` → 本模块的逻辑类型。分派与
/// `value_from_text()` 一致 —— 同一列在表接口与原始接口上必须是同一个
/// `uvcpp_db_type`。`is_byte_column()` 先判，因为 TEXT 与 BLOB 在协议里是
/// 同一个类型标签（252），只有字符集能把它们分开。
uvcpp_db_type raw_type_from_field(const MYSQL_FIELD& field) {
  if (is_byte_column(field)) return uvcpp_db_type::BLOB;
  switch (field.type) {
    case MYSQL_TYPE_TINY:
    case MYSQL_TYPE_SHORT:
    case MYSQL_TYPE_INT24:
    case MYSQL_TYPE_LONG:
    case MYSQL_TYPE_LONGLONG:
    case MYSQL_TYPE_YEAR:
      return uvcpp_db_type::INT64;
    case MYSQL_TYPE_FLOAT:
    case MYSQL_TYPE_DOUBLE:
      return uvcpp_db_type::DOUBLE;
    case MYSQL_TYPE_DECIMAL:
    case MYSQL_TYPE_NEWDECIMAL:
      return uvcpp_db_type::DECIMAL;
    case MYSQL_TYPE_JSON:
      return uvcpp_db_type::JSON;
    case MYSQL_TYPE_DATE:
    case MYSQL_TYPE_NEWDATE:
      return uvcpp_db_type::DATE;
    case MYSQL_TYPE_TIME:
      return uvcpp_db_type::TIME;
    case MYSQL_TYPE_DATETIME:
    case MYSQL_TYPE_TIMESTAMP:
      return uvcpp_db_type::DATETIME;
    default:
      return uvcpp_db_type::TEXT;
  }
}

/// 原始模式：字节表示。字节列（BLOB / BINARY / GEOMETRY / BIT）是 BINARY，
/// 其余是 TEXT —— MySQL 的文本协议与二进制协议都不给"原生数值编码"。
uvcpp_db_raw_format raw_format_from_field(const MYSQL_FIELD& field) {
  return is_byte_column(field) ? uvcpp_db_raw_format::BINARY
                               : uvcpp_db_raw_format::TEXT;
}

/// 把 `mysql_fetch_fields()` 的元信息填进 builder。
void set_raw_columns(const MYSQL_FIELD* fields, unsigned int n,
                     db_detail::raw_builder* b) {
  for (unsigned int i = 0; i < n; ++i) {
    b->set_column(static_cast<size_t>(i), fields[i].name ? fields[i].name : "",
                  raw_type_from_field(fields[i]),
                  static_cast<unsigned int>(fields[i].type),
                  raw_format_from_field(fields[i]));
  }
}

/// 文本协议的结果 → 原始结果。**每一格都拷进结果自己的连续缓冲**：
/// `MYSQL_ROW` 的指针在下一次 `mysql_fetch_row`（以及 `mysql_free_result`）
/// 之后就失效，借不得。
uvcpp_db_status fill_raw_from_text_result(MYSQL* conn, MYSQL_RES* res,
                                          uvcpp_db_raw_result* out,
                                          std::string* err) {
  const unsigned int n = api().mysql_num_fields(res);
  MYSQL_FIELD* fields = api().mysql_fetch_fields(res);

  db_detail::raw_builder b;
  b.reset(n);
  set_raw_columns(fields, n, &b);

  MYSQL_ROW row = nullptr;
  size_t r = 0;
  while ((row = api().mysql_fetch_row(res)) != nullptr) {
    unsigned long* lengths = api().mysql_fetch_lengths(res);
    b.add_row();
    for (unsigned int i = 0; i < n; ++i) {
      const MYSQL_FIELD& f = fields[i];
      const unsigned int native = static_cast<unsigned int>(f.type);
      const uvcpp_db_raw_format format = raw_format_from_field(f);
      if (row[i] == nullptr) {
        b.set_owned_cell(r, i, nullptr, 0, true, uvcpp_db_type::NIL, native,
                         format);
        continue;
      }
      b.set_owned_cell(r, i, row[i], static_cast<size_t>(lengths[i]), false,
                       raw_type_from_field(f), native, format);
    }
    ++r;
  }
  // `mysql_fetch_row` 用 nullptr 同时表示"取完了"和"中途失败"，分界线是
  // 连接上的 errno。必须在 `mysql_free_result` **之前**读。
  const unsigned int code = api().mysql_errno(conn);
  api().mysql_free_result(res);
  if (code != 0) {
    *err = std::string("MySQL 读取结果集失败：") + api().mysql_error(conn);
    *out = db_detail::raw_empty_result();
    return uvcpp_db_status::EXEC_FAILED;
  }
  *out = b.finish();
  return uvcpp_db_status::OK;
}

/// 预处理协议的结果 → 原始结果。**一律按 `MYSQL_TYPE_STRING` 收**：二进制
/// 协议里数值/时间也会被驱动转成文本，这样与文本协议那条路的字节形态一致；
/// 缓冲不够长时用 `mysql_stmt_fetch_column` 补取，绝不静默截断（这点与
/// `read_prepared_result()` 同一条，理由写在那里）。
uvcpp_db_status read_prepared_raw(MYSQL_STMT* stmt, uvcpp_db_raw_result* out,
                                  std::string* err) {
  MYSQL_RES* meta = api().mysql_stmt_result_metadata(stmt);
  if (meta == nullptr) {
    // DDL / 无返回：有效但零列的结果。
    *out = db_detail::raw_empty_result();
    return uvcpp_db_status::OK;
  }
  struct res_guard {
    MYSQL_RES* r;
    ~res_guard() { api().mysql_free_result(r); }
  } rguard = {meta};

  const unsigned int n = api().mysql_num_fields(meta);
  MYSQL_FIELD* fields = api().mysql_fetch_fields(meta);

  db_detail::raw_builder b;
  b.reset(n);
  set_raw_columns(fields, n, &b);
  if (n == 0) {
    *out = b.finish();
    return uvcpp_db_status::OK;
  }

  std::vector<std::vector<unsigned char> > buffers(n);
  std::vector<MYSQL_BIND> binds(n);
  std::vector<unsigned long> lengths(n, 0);
  std::unique_ptr<mysql_flag_type[]> is_null(new mysql_flag_type[n]());
  std::unique_ptr<mysql_flag_type[]> error(new mysql_flag_type[n]());
  std::memset(binds.data(), 0, sizeof(MYSQL_BIND) * n);

  for (unsigned int i = 0; i < n; ++i) {
    binds[i].length = &lengths[i];
    binds[i].is_null = &is_null[i];
    binds[i].error = &error[i];
    binds[i].buffer_type = MYSQL_TYPE_STRING;
    const unsigned long max_len =
        fields[i].length > 0
            ? (fields[i].length < kMaxResultPrealloc
                   ? fields[i].length
                   : static_cast<unsigned long>(kMaxResultPrealloc))
            : 1024;
    buffers[i].resize(static_cast<size_t>(max_len) + 1);
    binds[i].buffer = buffers[i].data();
    binds[i].buffer_length = static_cast<unsigned long>(buffers[i].size());
  }
  if (api().mysql_stmt_bind_result(stmt, binds.data()) != 0) {
    *err = std::string("绑定结果集失败：") + api().mysql_stmt_error(stmt);
    *out = db_detail::raw_empty_result();
    return uvcpp_db_status::EXEC_FAILED;
  }

  size_t r = 0;
  for (;;) {
    const int rc = api().mysql_stmt_fetch(stmt);
    if (rc == MYSQL_NO_DATA) break;
    if (rc != 0 && rc != MYSQL_DATA_TRUNCATED) {
      *err = std::string("MySQL 取结果失败：") + api().mysql_stmt_error(stmt);
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::EXEC_FAILED;
    }
    b.add_row();
    for (unsigned int i = 0; i < n; ++i) {
      const MYSQL_FIELD& f = fields[i];
      const unsigned int native = static_cast<unsigned int>(f.type);
      const uvcpp_db_raw_format format = raw_format_from_field(f);
      if (is_null[i]) {
        b.set_owned_cell(r, i, nullptr, 0, true, uvcpp_db_type::NIL, native,
                         format);
        continue;
      }
      if (rc == MYSQL_DATA_TRUNCATED && error[i]) {
        std::vector<unsigned char> full(lengths[i] + 1);
        MYSQL_BIND one;
        std::memset(&one, 0, sizeof(one));
        one.buffer_type = MYSQL_TYPE_STRING;
        one.buffer = full.data();
        one.buffer_length = static_cast<unsigned long>(full.size());
        if (api().mysql_stmt_fetch_column(stmt, &one, i, 0) == 0) {
          b.set_owned_cell(r, i,
                           reinterpret_cast<const char*>(full.data()),
                           static_cast<size_t>(lengths[i]), false,
                           raw_type_from_field(f), native, format);
        } else {
          // `mysql_stmt_fetch_column` 失败时，`lengths[i]` 是**完整**长度，
          // 但 `binds[i].buffer` 只有 `buffer_length` 字节；直接按完整长度
          // 拷会越过缓冲。这里只交已经落进缓冲的部分（去掉预留的 NUL 字节）。
          const size_t safe =
              buffers[i].size() > 0 ? buffers[i].size() - 1 : 0;
          b.set_owned_cell(r, i, static_cast<const char*>(binds[i].buffer),
                           safe, false, raw_type_from_field(f), native, format);
        }
        continue;
      }
      const size_t safe_len =
          static_cast<size_t>(lengths[i]) < buffers[i].size()
              ? static_cast<size_t>(lengths[i])
              : buffers[i].size();
      b.set_owned_cell(r, i, static_cast<const char*>(binds[i].buffer),
                       safe_len, false, raw_type_from_field(f), native, format);
    }
    ++r;
  }
  *out = b.finish();
  return uvcpp_db_status::OK;
}

// ---------------------------------------------------------------------------
// `bulk_load()` 的文本形态：`LOAD DATA LOCAL INFILE` 的字段转义
// ---------------------------------------------------------------------------
//
// MySQL 的 LOAD DATA 默认格式（`FIELDS TERMINATED BY '\t' ENCLOSED BY ''
// ESCAPED BY '\\' LINES TERMINATED BY '\n'`）认这几条：
//
//   `\N`             —— NULL（**只有**这两个字符、整个字段就是它时才认）
//   `\t` `\n` `\\`   —— 制表符、换行、反斜杠本身
//   `\b` `\r` `\0`   —— 退格、回车、NUL
//   `\Z`             —— Ctrl-Z（Windows 的文本 EOF）
//
// 不转义的话，值里一个 `\t` 会把这一行的列数撑坏、一个 `\n` 会把一行切成两行；
// 而这两种变形在服务端是 **warning**（本方法把 warning 当失败，见
// `bulk_load()`），所以不转义的后果不是静默错数据，而是导入整个失败 —— 仍然
// 必须转义，否则含制表符的正常文本根本导不进去。
//
// 转义顺序就是 one-pass 逐字符查表：不存在"先转 `\` 再转别的"那种二次转义问题。

/// 一格的文本形态。NULL 给 `\N`（两个字符），其余走转义表。
/// 数值/日期/定点/JSON 的 `to_text()` 不带这几个字符，所以它们走的是快路径，
/// 每格只做一次扫描。
void append_load_field(std::string* out, const uvcpp_db_value& v) {
  if (v.is_null()) {
    out->append("\\N");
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
      case '\0': out->append("\\0"); break;
      case '\x1a': out->append("\\Z"); break;  // Ctrl-Z
      default: out->push_back(c); break;
    }
  }
}

/// 把一批行按 LOAD DATA 的文本格式写进 `out`。
///
/// 一行的字段数与 `columns.size()` 对不上时**不写这一行**，把下标写进
/// `bad_index` 并返回 false —— 列数不匹配是"这一行坏"，不是"SQL 坏"，和
/// `execute_batch()` 的 `[row N]` 同一个口径。这种行交给服务端的话，MySQL 只
/// 会给一条 `1261 Row N doesn't contain data for all columns` 的 warning，而
/// 调用方要的是**哪一行、为什么**，本地就能说得更准。
bool encode_load_rows(const std::vector<std::string>& columns,
                      const std::vector<uvcpp_db_params>& rows,
                      std::string* out, int64_t* bad_index) {
  out->clear();
  // 粗估一下：每格平均 16 字节 + 每行一个分隔符。估小了只是多几次扩容。
  out->reserve(rows.size() * (columns.size() * 16 + 1));
  for (size_t r = 0; r < rows.size(); ++r) {
    if (rows[r].size() != columns.size()) {
      if (bad_index) *bad_index = static_cast<int64_t>(r);
      return false;
    }
    for (size_t c = 0; c < columns.size(); ++c) {
      if (c != 0) out->push_back('\t');
      append_load_field(out, rows[r][c]);
    }
    out->push_back('\n');
  }
  return true;
}

// ---------------------------------------------------------------------------
// `bulk_load()` 的临时文件：写在 `<tmpdir>/uvcpp-load-<pid>-<seq>.tsv`
// ---------------------------------------------------------------------------
//
// 为什么非要落盘：`LOAD DATA **LOCAL** INFILE` 的名字听起来像"服务端读文件"，
// 而 LOCAL 的意思恰恰相反 —— 客户端把文件内容按协议送给服务端，**服务端从不
// 打开这个路径**。所以拿一个"服务端看得到"的路径没有意义，要的是**客户端**能
// 读、并且**别人**读不到的一份短暂数据。
//
// 三条硬规矩，每一条都对应一个真实的失败方式：
//
//  1. **`O_CREAT|O_EXCL|O_WRONLY` + `0600`**。`O_EXCL` 挡的是"同名文件已经
//     在"（撞名时宁可换一个名字，也不覆盖别人正在读的东西）；`0600` 挡的是
//     同机上别的用户在这几毫秒里读到一份业务数据。`fopen("w")` 会把权限交给
//     umask，077 的机器上那就是 0644。
//  2. **写完立刻 `unlink`**。目录项没了之后，已经打开的句柄照样能读（POSIX 的
//     语义），所以"服务端读不到"这件事不成立 —— 它读的从来不是路径。盘上不会
//     留一份数据副本，进程中途崩掉也一样（`O_EXCL` 的文件没有"删除"这一步要
//     补，只是目录项还留着的话，下一次启动会撞名 —— 名字里带 pid 与序号，
//     撞不上）。
//  3. **拼进 SQL 之前不许有引号/反斜杠**：路径前缀来自 `TMPDIR`，那个可以由
//     用户设成任意值。`LOAD DATA ... INFILE '<path>'` 是**文本 SQL**（LOCAL
//     INFILE 的路径不能参数化），所以路径里的 `'` 必须先转义，否则一条
//     `TMPDIR=/tmp/it's` 就是语法错，而报出来的是"SQL 写错了"。
//
// 返回 false 时 `err` 里是**人读**的原因（磁盘满、目录只读、名字被占满……），
// 调用方原样往上抛。
bool write_load_temp_file(const std::string& content, std::string* path,
                          std::string* err) {
#if defined(_WIN32)
  // Windows 没有 `unlink` 一个仍打开着的文件的语义（`FILE_SHARE_DELETE` 要自己
  // 申请）。这条后端在 Windows 上照样能编译，但 `bulk_load()` 明确返回
  // `UNSUPPORTED`（见 `mysql_driver::bulk_load()`）—— 宁可不支持，也不在这里
  // 假装一套"删不掉就等下一个人清理"的语义。
  (void)content;
  (void)path;
  if (err) *err = "Windows 上没有实现 LOAD DATA LOCAL INFILE 的临时文件路径";
  return false;
#else
  const char* dirs[] = {"TMPDIR", "TEMP", "TMP"};
  std::string dir;
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
    const char* v = std::getenv(dirs[i]);
    if (v != nullptr && *v != '\0') {
      dir = v;
      break;
    }
  }
  if (dir.empty()) dir = "/tmp";
  while (dir.size() > 1 && dir[dir.size() - 1] == '/') dir.erase(dir.size() - 1);

  const long pid = static_cast<long>(::getpid());
  static unsigned long seq = 0;

  int fd = -1;
  std::string file;
  for (int attempt = 0; attempt < 64; ++attempt) {
    // `seq` 只增不减：同一个进程里两次导入不会互相踩；`pid` 隔开不同进程。
    // `attempt` 让"这个名字被占着"（上一次崩溃留下的目录项）也能绕过去，
    // 而不是让一整次导入失败。
    file = dir + "/uvcpp-load-" + std::to_string(pid) + "-" +
           std::to_string(++seq) + "-" + std::to_string(attempt) + ".tsv";
    fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) break;
    if (errno != EEXIST) {
      if (err) {
        *err = "创建 LOAD DATA 的临时文件失败（" + file + "）：" +
               std::strerror(errno);
      }
      return false;
    }
  }
  if (fd < 0) {
    if (err) {
      *err = "创建 LOAD DATA 的临时文件失败（" + dir +
             " 下试了 64 个名字都被占用）";
    }
    return false;
  }

  size_t written = 0;
  while (written < content.size()) {
    const ssize_t n = ::write(fd, content.data() + written,
                              content.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (err) {
        *err = "写 LOAD DATA 的临时文件失败（" + file + "）：" +
               std::strerror(errno);
      }
      ::close(fd);
      ::unlink(file.c_str());
      return false;
    }
    written += static_cast<size_t>(n);
  }
  if (::close(fd) != 0) {
    if (err) {
      *err = "关闭 LOAD DATA 的临时文件失败（" + file + "）：" +
             std::strerror(errno);
    }
    ::unlink(file.c_str());
    return false;
  }
  // 目录项立刻拿掉：文件句柄已经关了，服务端读的是**这份内容**（LOCAL 的语义
  // 是客户端读文件、把字节送过去），所以"删了就没得读"在这里不成立。留着目录项
  // 只会让一次崩溃之后的临时目录里多一份业务数据。
  //
  // 但 MySQL 的 LOCAL 协议**是客户端在收到请求之后才读文件的** —— 也就是说
  // `mysql_query()` 返回之前，客户端要按服务端发来的文件名去打开它。所以这里
  // **不能**先删：删了之后客户端库打不开，服务端拿到的是"文件不存在"。
  // 正确顺序在调用点：`mysql_query()` 返回后**立刻**删。这个函数只负责写到
  // 盘上，删由调用点负责（`bulk_load()` 的 `remove_temp`）。
  if (path) *path = file;
  return true;
#endif
}

/// 删掉 `write_load_temp_file()` 写下的那个文件。失败**不报** —— 它只是在
/// 清理，报出来会把一次成功的导入变成失败。
void remove_load_temp_file(const std::string& path) {
#if !defined(_WIN32)
  if (!path.empty()) ::unlink(path.c_str());
#else
  (void)path;
#endif
}

/// `LOAD DATA ... INFILE '<path>'` 里的路径：单引号与反斜杠都要转义。
///
/// MySQL 的字符串字面量里 `\` 是转义符（除非 `NO_BACKSLASH_ESCAPES` 开着，
/// 那是会话级设置），所以两样都要处理。路径本身来自 `TMPDIR` / `TEMP` / `TMP`
/// —— 调用方能把它们设成任何东西，包括带引号的。
std::string quote_load_path(const std::string& path) {
  std::string out;
  out.reserve(path.size() + 2);
  for (size_t i = 0; i < path.size(); ++i) {
    if (path[i] == '\'' || path[i] == '\\') out.push_back('\\');
    out.push_back(path[i]);
  }
  return "'" + out + "'";
}

/// 从 `mysql_info()` 的 `Records: N  Deleted: N  Skipped: N  Warnings: N` 里
/// 取出 `Skipped` 的个数（解析不了给 -1 = 不知道）。
///
/// 为什么不只看 `mysql_warning_count()`：`Skipped` 是**被跳过的行**（唯一键
/// 冲突、`IGNORE`），它不一定同时记一条 warning；而 `Warnings` 那一格是服务端
/// 自己的计数。两个都看，判据是"有一行没落库就是失败"，不管它落在哪一格里。
long parse_info_count(const char* info, const char* key) {
  if (info == nullptr) return -1;
  const std::string text(info);
  const std::string needle = std::string(key) + ":";
  const size_t at = text.find(needle);
  if (at == std::string::npos) return -1;
  const size_t num = at + needle.size();
  char* end = nullptr;
  const long v = std::strtol(text.c_str() + num, &end, 10);
  return end == text.c_str() + num ? -1 : v;
}

/// `LOAD DATA` 之后服务端说的第一句人读的 warning / error 原文（没有就给空串）。
///
/// 服务端的 `SHOW WARNINGS` 第一行就是最有信息量的那一句（`Incorrect integer
/// value: 'x' for column 'v' at row 2` / `Row 2 doesn't contain data for all
/// columns` / `Duplicate entry '1' for key 'PRIMARY'`），行号它自己会带。
/// 一次 `SHOW WARNINGS` 而已，只在**已经判定失败**的路径上调。
std::string first_load_warning(MYSQL* conn) {
  if (api().mysql_query(conn, "SHOW WARNINGS") != 0) return std::string();
  MYSQL_RES* res = api().mysql_store_result(conn);
  if (res == nullptr) return std::string();
  std::string out;
  MYSQL_ROW row = api().mysql_fetch_row(res);
  if (row != nullptr && row[2] != nullptr) out = row[2];
  api().mysql_free_result(res);
  return out;
}

}  // namespace

class mysql_driver : public uvcpp_db_driver {
 public:
  mysql_driver() { ensure_library_initialized(); }
  ~mysql_driver() { close(); }

  const char* name() const { return "mysql"; }
  bool is_open() const { return conn_ != nullptr; }

  /// 从 `?` 后的原文解析 SSL 相关键（大小写不敏感）：
  ///   sslmode=disable|prefer|require|verify-ca|verify-identity
  ///   ssl-ca=<path> / ssl-cert=<path> / ssl-key=<path>
  /// 返回键值对（值为空表示只给了键）。
  static std::map<std::string, std::string> parse_ssl_options(
      const std::string& options) {
    std::map<std::string, std::string> out;
    size_t pos = 0;
    while (pos < options.size()) {
      size_t amp = options.find_first_of("&;", pos);
      if (amp == std::string::npos) amp = options.size();
      std::string item = options.substr(pos, amp - pos);
      pos = amp + 1;
      if (item.empty()) continue;
      auto eq = item.find('=');
      std::string k = (eq == std::string::npos) ? item : item.substr(0, eq);
      std::string v = (eq == std::string::npos) ? "" : item.substr(eq + 1);
      // 去空白 + 小写化键
      std::string kl;
      for (char c : k) kl.push_back((char)std::tolower((unsigned char)c));
      while (!v.empty() && (v.front() == ' ')) v.erase(0, 1);
      while (!v.empty() && (v.back() == ' ')) v.pop_back();
      out[kl] = v;
    }
    return out;
  }

  uvcpp_db_status open(const uvcpp_db_url& url, std::string* err) {
    close();
    // 第一件事，早于任何一次 `api().xxx`：客户端库在不在。开了
    // `UVCPP_DB_RUNTIME_LOAD` 时这是**使用者最可能撞上的失败**（他没装客户端库），
    // 所以它必须是一句能照着做的话，而不是一次空指针跳转。不开那个开关时这句
    // 恒为空串，编译器会把整段优化掉。
    const std::string& load_error = uvcpp_db_mysql_load_error();
    if (!load_error.empty()) {
      *err = load_error;
      // `NO_DRIVER` 而不是 `OPEN_FAILED`：返回码表里这两格的分工正是"这个后端
      // 用不了"与"连上了但没连成"。
      return uvcpp_db_status::NO_DRIVER;
    }
    conn_ = api().mysql_init(nullptr);
    if (!conn_) {
      *err = "mysql_init 失败（内存不够）";
      return uvcpp_db_status::OUT_OF_MEMORY;
    }

    // 超时三件套：连接用固定 10 秒（连接阶段拿不到"语句超时"该有多久），
    // 读/写用调用方设的。**必须在 mysql_real_connect 之前**设 —— 之后设无效。
    unsigned int connect_timeout = 10;
    unsigned int io_timeout = static_cast<unsigned int>(
        timeout_ms_ > 0 ? (timeout_ms_ + 999) / 1000 : 5);
    api().mysql_options(conn_, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
    api().mysql_options(conn_, MYSQL_OPT_READ_TIMEOUT, &io_timeout);
    api().mysql_options(conn_, MYSQL_OPT_WRITE_TIMEOUT, &io_timeout);

    // `bulk_load()` 走 `LOAD DATA LOCAL INFILE`，它要客户端侧**两件事**同时成立：
    //   1. `MYSQL_OPT_LOCAL_INFILE` 非 0 —— 客户端库在这里统一闸门，0 就是
    //      "本地文件一律不发"（MariaDB 的默认值，MySQL 8 的默认值也随发行版）；
    //   2. 连接 flag 里带 `CLIENT_LOCAL_FILES` —— **服务端**据此才知道可以发
    //      "我要这个文件"的请求。少了它，服务端按"这条连接不支持 local infile"
    //      处理，报出来的是一句与服务端开关无关的话。
    // 两件都设，代价为零：不调 `bulk_load()` 的连接上它们什么也不做。
    {
      unsigned int local_infile = 1;
      api().mysql_options(conn_, MYSQL_OPT_LOCAL_INFILE, &local_infile);
    }

    // CLIENT_MULTI_STATEMENTS：一次 execute() 里能放多条以分号隔开的语句。
    // 开着它是**便利**也是**风险**（拼接的 SQL 能注入第二条语句），所以
    // `docs/db-guide.md` 里明写：拼接 SQL 时必须参数化。
    // CLIENT_LOCAL_FILES：`bulk_load()` 的 `LOAD DATA LOCAL INFILE` 要它（见上面
    // `MYSQL_OPT_LOCAL_INFILE` 那段）。两条都是**连接级**的能力位，不调对应 API
    // 时它们只是"允许"，不改变任何既有语句的行为。
    // ---- SSL ----
    // ?sslmode=... 控制加密；未给时保持历史行为（驱动默认，通常 prefer）。
    unsigned long client_flags = CLIENT_MULTI_STATEMENTS | CLIENT_LOCAL_FILES;
    {
      const auto opt = parse_ssl_options(url.options);
      auto get = [&](const char* k) -> std::string {
        auto it = opt.find(k);
        return it == opt.end() ? std::string() : it->second;
      };
      const std::string mode = get("sslmode");
      const std::string ca = get("ssl-ca");
      const std::string cert = get("ssl-cert");
      const std::string key = get("ssl-key");
      if (!ca.empty() || !cert.empty() || !key.empty()) {
        api().mysql_options(conn_, MYSQL_OPT_SSL_CA, ca.c_str());
        if (!cert.empty()) api().mysql_options(conn_, MYSQL_OPT_SSL_CERT, cert.c_str());
        if (!key.empty()) api().mysql_options(conn_, MYSQL_OPT_SSL_KEY, key.c_str());
      }

      // 两套头文件，两套开关：MySQL 5.7.11+/8.x/9.x 只有 `MYSQL_OPT_SSL_MODE`
      // （`unsigned int` + `SSL_MODE_*`），MariaDB Connector/C 只有
      // `MYSQL_OPT_SSL_ENFORCE` / `MYSQL_OPT_SSL_VERIFY_SERVER_CERT`
      // （`my_bool`）。**按头文件里的版本宏选**，不按发行版名字猜 ——
      // 发布腿跑 Ubuntu 22.04 的 MySQL 8 头、开发机跑 MariaDB 头，写死任一边
      // 都会在另一边编不过（1.16.0 首次出包就是这样红的）。
      // 注意这两个选项名在 mysql.h 里是 `enum mysql_option` 的成员，不是宏，
      // 所以 `defined(MYSQL_OPT_SSL_MODE)` 永远为假；能 `defined` 的只有
      // `MARIADB_BASE_VERSION` / `MYSQL_VERSION_ID`。
      const bool require_tls = mode == "require" || mode == "required";
      const bool verify_ca = mode == "verify-ca" || mode == "verify_ca";
      const bool verify_identity = mode == "verify-identity" ||
                                   mode == "verify_identity" || mode == "verify-full";
      const bool disable_tls = mode == "disable";
      if (require_tls || verify_ca || verify_identity) client_flags |= CLIENT_SSL;

      // 运行时可能是 MySQL 或 MariaDB，编译头也可能是另一家：两套头里
      // `enum mysql_option` 的编号不同（例如 MariaDB 的
      // `MYSQL_OPT_SSL_ENFORCE` 是 38，MySQL 里 35 已经叫
      // `MYSQL_OPT_SSL_MODE`）。按编译头里的枚举把值传给另一家的库，
      // 会静默落到一个不相干的选项上；`sslmode=disable` 因此仍可能走 TLS。
      // 先问运行时库是谁，再用该库的稳定 ABI 编号：
      //   MySQL:        MYSQL_OPT_SSL_MODE = 35,
      //                 DISABLED/PREFERRED/REQUIRED/VERIFY_CA/VERIFY_IDENTITY = 1..5
      //   MariaDB:      MYSQL_OPT_SSL_ENFORCE = 38 (0/1),
      //                 MYSQL_OPT_SSL_VERIFY_SERVER_CERT = 21 (0/1)
      const char* client_info =
          api().mysql_get_client_info ? api().mysql_get_client_info() : nullptr;
      const unsigned long client_version =
          api().mysql_get_client_version ? api().mysql_get_client_version() : 0;
      const bool runtime_mariadb =
          client_info != nullptr && std::strstr(client_info, "MariaDB") != nullptr;
      const bool want_tls = require_tls || verify_ca || verify_identity;
      if (runtime_mariadb) {
        // MariaDB Connector/C 的 `my_bool` 是 char，不能拿 unsigned int* 传。
        if (want_tls || disable_tls) {
          mysql_flag_type enforce = want_tls ? 1 : 0;
          api().mysql_options(conn_,
                              static_cast<enum mysql_option>(38),  // SSL_ENFORCE
                              &enforce);
          if (verify_ca || verify_identity) {
            mysql_flag_type verify = 1;
            api().mysql_options(
                conn_, static_cast<enum mysql_option>(21),  // VERIFY_SERVER_CERT
                &verify);
          }
        }
      } else if (client_version >= 50711) {
        unsigned int ssl_mode = 0;
        bool have_mode = true;
        if (require_tls) {
          ssl_mode = 3;  // SSL_MODE_REQUIRED
        } else if (verify_ca) {
          ssl_mode = 4;  // SSL_MODE_VERIFY_CA
        } else if (verify_identity) {
          ssl_mode = 5;  // SSL_MODE_VERIFY_IDENTITY
        } else if (disable_tls) {
          ssl_mode = 1;  // SSL_MODE_DISABLED
        } else {
          have_mode = false;  // 未给 sslmode：保持驱动默认（通常 prefer）
        }
        if (have_mode) {
          api().mysql_options(conn_,
                              static_cast<enum mysql_option>(35),  // SSL_MODE
                              &ssl_mode);
        }
      }
    }

    MYSQL* ok = api().mysql_real_connect(
        conn_, url.host.empty() ? nullptr : url.host.c_str(),
        url.user.empty() ? nullptr : url.user.c_str(),
        url.password.empty() ? nullptr : url.password.c_str(),
        url.database.empty() ? nullptr : url.database.c_str(),
        url.port ? url.port : 3306, nullptr, client_flags);
    if (!ok) {
      *err = std::string("连接 MySQL 失败：") + api().mysql_error(conn_);
      api().mysql_close(conn_);
      conn_ = nullptr;
      return uvcpp_db_status::OPEN_FAILED;
    }

    // utf8mb4 优先，失败退 utf8（5.5.3 之前的服务端不认 utf8mb4）。
    // 退不成=utf8 失败才算开不了 —— 用别的字符集连上去，中文会静默变问号。
    if (api().mysql_set_character_set(conn_, "utf8mb4") != 0 &&
        api().mysql_set_character_set(conn_, "utf8") != 0) {
      *err = std::string("设置字符集失败（utf8mb4 与 utf8 都不行）：") +
             api().mysql_error(conn_);
      api().mysql_close(conn_);
      conn_ = nullptr;
      return uvcpp_db_status::OPEN_FAILED;
    }

    // 锁等待超时压到 3 秒：默认的 50 秒会让一次偶发锁冲突卡住整个调用方。
    // 失败**不算开不了连接**（老服务端/没有 InnoDB 时会失败），所以只记不返回。
    if (api().mysql_query(conn_, "SET innodb_lock_wait_timeout=3") != 0) {
      last_warning_ = std::string("SET innodb_lock_wait_timeout 失败：") +
                      api().mysql_error(conn_);
    }

    in_transaction_ = false;
    return uvcpp_db_status::OK;
  }

  void close() {
    if (conn_) {
      api().mysql_close(conn_);
      conn_ = nullptr;
    }
    in_transaction_ = false;
  }

  uvcpp_db_status ping(std::string* err) {
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (api().mysql_ping(conn_) != 0) {
      *err = std::string("MySQL ping 失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status query(const std::string& sql,
                        const std::vector<uvcpp_db_value>& params,
                        uvcpp_db_table* out, std::string* err) {
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      *err = "query 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    // 空参数**不等于**没有占位符。`SELECT ... WHERE id = ?` 只给 0 个参数时走
    // 裸通道，会被服务端当**语法错**报回来（1064，`near '?'`）—— 于是"参数个数
    // 不对"表现成"SQL 写错了"，而 SQLite / PG 那两家在本地就报 `BIND_FAILED`。
    // 见到 `?` 就交给预处理通道，让 `mysql_stmt_param_count` 做权威判据。
    //
    // 字面量里的 `?`（`SELECT '?'`）也会被送过去，代价只是这一次走二进制协议：
    // 那种 SQL 服务端数出来的 `param_count` 就是 0，结果一样。
    if (params.empty() && !sql_has_placeholder(sql)) {
      return query_raw(sql, out, err);
    }
    return query_prepared(sql, params, out, err);
  }

  /// 原始结果。与 `query` 走同两条通道（无参数走文本协议、有参数走预处理
  /// 协议），只是**不**把每格还原成 `uvcpp_db_value` —— 字节原样拷进结果的
  /// 连续缓冲。参数化那条路绝不拼 SQL。
  uvcpp_db_status query_raw(const std::string& sql,
                            const std::vector<uvcpp_db_value>& params,
                            uvcpp_db_raw_result* out, std::string* err) {
    if (!conn_) {
      if (out) *out = db_detail::raw_empty_result();
      if (err) *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!out) {
      if (err) *err = "query_raw 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (params.empty() && !sql_has_placeholder(sql)) {
      return query_raw_text(sql, out, err);
    }
    return query_raw_prepared(sql, params, out, err);
  }

  uvcpp_db_status execute(const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          int64_t* affected, std::string* err) {
    if (affected) *affected = -1;
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // 与 `query` 同理（上面那段注释）：空参数 + 带 `?` 的 SQL 要走预处理通道，
    // 否则"少给参数"会被报成语法错。无 `?` 的语句（典型就是 DDL）走裸通道，
    // 那条路还顺带支持 `CLIENT_MULTI_STATEMENTS` 的多语句。
    if (params.empty() && !sql_has_placeholder(sql)) {
      return execute_raw(sql, affected, err);
    }
    return execute_prepared(sql, params, affected, err);
  }

  /// 批量：`mysql_stmt_init` + `mysql_stmt_prepare` **各一次**，之后每行
  /// `bind_params` + `mysql_stmt_execute`。绑定缓冲由 `bound_params` 持有，每次
  /// 循环重建 —— 这仍然比"每行重新 prepare"省掉服务端的解析与句柄分配。
  ///
  /// **重试不在这条路上**：`execute_prepared` 那条路的自动重试撞上死锁时会重放
  /// 同一条语句，而批量在事务里跑（`should_retry` 在事务里本来就返回 false），
  /// 重放会让"第几行失败"变得不可信。所以这里只报错，由调用方决定重投整批。
  uvcpp_db_status execute_batch(const std::string& sql,
                                const std::vector<uvcpp_db_params>& rows,
                                int64_t* affected, int64_t* failed_index,
                                std::string* err) {
    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                                 static_cast<unsigned long>(sql.size())) != 0) {
      if (api().mysql_stmt_errno(stmt) == kErrUnsupportedPs) {
        // 旧服务端/DDL：批量 DDL 没有"快路"可言，如实说不支持，而不是悄悄退到
        // 裸通道逐条跑 —— 那样 `affected` 与失败行的口径都会变。
        *err = "MySQL 不支持在预处理协议上批量执行这条语句（服务端报 1295）";
        return uvcpp_db_status::UNSUPPORTED;
      }
      *err = std::string("MySQL 准备语句失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::PREPARE_FAILED;
    }

    // 参数个数用**服务端数出来的** `param_count` 判，与单条那条路同一个理由
    // （多给会被静默忽略）。放在第一行之前：它是用法错误，不是坏行。
    const size_t want = static_cast<size_t>(api().mysql_stmt_param_count(stmt));
    int64_t total = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (want != rows[i].size()) {
        *err = "MySQL 参数个数对不上：语句要 " + std::to_string(want) +
               " 个，第 " + std::to_string(i) + " 行给了 " +
               std::to_string(rows[i].size()) + " 个";
        if (affected) *affected = total;
        return uvcpp_db_status::BIND_FAILED;
      }
      bound_params bound;
      if (!bind_params(stmt, rows[i].values(), &bound, err)) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行绑定失败：" + *err;
        if (affected) *affected = total;
        return uvcpp_db_status::BIND_FAILED;
      }
      if (api().mysql_stmt_execute(stmt) != 0) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) +
               " 行执行失败：" + api().mysql_stmt_error(stmt);
        if (affected) *affected = total;
        return uvcpp_db_status::EXEC_FAILED;
      }
      const my_ulonglong n = api().mysql_stmt_affected_rows(stmt);
      if (n != static_cast<my_ulonglong>(-1)) {
        total += static_cast<int64_t>(n);
      }
      // 语句执行完之后必须把结果集消费掉（DDL / 带 RETURNING 的语句会有一条空
      // 结果集），否则下一条 `mysql_stmt_execute` 报 "Commands out of sync"。
      // `mysql_stmt_store_result` 对无结果集的语句是 no-op。
      if (api().mysql_stmt_store_result(stmt) != 0) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) +
               " 行取结果失败：" + api().mysql_stmt_error(stmt);
        if (affected) *affected = total;
        return uvcpp_db_status::EXEC_FAILED;
      }
    }
    if (affected) *affected = total;
    return uvcpp_db_status::OK;
  }

  /// **批量导入**：本地 TSV + `LOAD DATA LOCAL INFILE`。
  ///
  /// 快在哪：`LOAD DATA` 是服务端**专门收表数据**的入口，一次解析表结构、
  /// 一整段文本流灌进去；批量 INSERT 是逐行走执行器，即便只 prepare 一次，每行
  /// 仍有一次语句执行与（在事务里）一次 undo 记录。本机 100 万行实测见
  /// `docs/db-guide.md` §3.3.2。
  ///
  /// **warning 是失败**（见 `uvcpp_db.h` 的 `bulk_load()` 注释）：`LOCAL` 的
  /// `LOAD DATA` 在服务端把坏行降级成 warning 并继续，连 `STRICT_ALL_TABLES`
  /// 也一样（MySQL 8.4 与 MariaDB 11.8 本机实测）。所以这里在 `mysql_query()`
  /// 成功之后还要看 `mysql_warning_count()` 与 `mysql_info()` 的 `Skipped`：
  /// 有任何一个非 0 就报 `EXEC_FAILED`，`err` 里带服务端 `SHOW WARNINGS` 的
  /// 首行（它自带 `at row N`）与"已落库 N 行"的事实。
  ///
  /// 列数在本行对不上时**本地就拦下**（`encode_load_rows`）：这种行为交给服务端
  /// 只会得到一条 `1261` 的 warning，而调用方要的是"第几行、为什么"。
  uvcpp_db_status bulk_load(const std::string& table,
                            const std::vector<std::string>& columns,
                            const std::vector<uvcpp_db_params>& rows,
                            int64_t* affected, int64_t* failed_index,
                            std::string* err) {
    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
#if defined(_WIN32)
    // 理由见 `write_load_temp_file()` 的那条 `#if`：Windows 上删一个仍被打开的
    // 文件要自己申请 `FILE_SHARE_DELETE`，这里没有实现。如实说不支持。
    *err = "MySQL 的 bulk_load 在 Windows 上还没有实现（LOAD DATA LOCAL INFILE "
           "的临时文件要能写完就删，那条路径没接）；用 execute_batch()";
    return uvcpp_db_status::UNSUPPORTED;
#else
    if (table.empty() || columns.empty()) {
      *err = "bulk_load() 的表名或列名是空的";
      return uvcpp_db_status::MISUSE;
    }

    // ---- 1. 编码 ---------------------------------------------------------
    // 列数不匹配的行在本地拦下，顺便记下它的下标。这是"第几行坏"，不是
    // "SQL 坏"，所以返回码用 BIND_FAILED（与 execute_batch 的同类判断一致），
    // 失败行下标交给调用方拼 `[row N]`。
    std::string payload;
    int64_t bad_row = -1;
    if (!encode_load_rows(columns, rows, &payload, &bad_row)) {
      if (failed_index) *failed_index = bad_row;
      *err = "第 " + std::to_string(bad_row) + " 行的字段数是 " +
             std::to_string(rows[static_cast<size_t>(bad_row)].size()) + "，表 " +
             table + " 要 " + std::to_string(columns.size()) +
             " 列；这一批没有发出任何 LOAD DATA";
      return uvcpp_db_status::BIND_FAILED;
    }

    // ---- 2. 落盘 ---------------------------------------------------------
    std::string path;
    if (!write_load_temp_file(payload, &path, err)) {
      return uvcpp_db_status::EXEC_FAILED;
    }
    // 从这一刻起每一条出口都要删掉它（含成功路径与异常路径）。
    struct temp_guard {
      std::string* p;
      ~temp_guard() { remove_load_temp_file(*p); }
    } guard = {&path};

    // ---- 3. 发 LOAD DATA -------------------------------------------------
    // 列名是**标识符**（反引号），路径是**字面量**（单引号 + 转义）。两者都
    // 不能参数化：`LOAD DATA` 的路径与列名都不接受 `?`。
    std::string sql = "LOAD DATA LOCAL INFILE " + quote_load_path(path) +
                      " INTO TABLE " + quote_identifier(table) + " (";
    for (size_t i = 0; i < columns.size(); ++i) {
      if (i != 0) sql += ", ";
      sql += quote_identifier(columns[i]);
    }
    sql += ")";

    if (api().mysql_query(conn_, sql.c_str()) != 0) {
      const unsigned int code = api().mysql_errno(conn_);
      if (code == kErrLocalInfileDisabled ||
          code == kErrLocalInfileMariaDisabled) {
        // 服务端关着 `local_infile`（MySQL 8.4 起这个开关默认就是 OFF）。这是
        // **DBA 的事**，库能做的是说清楚，不静默退回逐条插入。
        *err =
            "服务端未开启 local_infile（MySQL 报 " + std::to_string(code) +
            "：Loading local data is disabled）。bulk_load() 需要服务端 "
            "`local_infile=ON` —— 让 DBA 执行 `SET GLOBAL local_infile=1`（配置"
            "文件里是 `[mysqld] local-infile=1`），然后重连。本方法不会退回逐条"
            "插入";
        return uvcpp_db_status::EXEC_FAILED;
      }
      if (code == kErrLocalInfileForbidden) {
        // 客户端库拒了这次 LOCAL 传输：`MYSQL_OPT_LOCAL_INFILE` 被设成 0，或者
        // 这份构建的客户端库把 LOCAL 编译掉了。极少数情况下是"驱动/服务端的
        // 开关状态不一致"。同样不降级。
        *err =
            std::string("MySQL 客户端拒绝了 LOCAL INFILE（2000：Load data local "
                        "infile forbidden）：") +
            api().mysql_error(conn_);
        return uvcpp_db_status::EXEC_FAILED;
      }
      *err = std::string("MySQL 执行 LOAD DATA 失败：") + api().mysql_error(conn_);
      return raw_channel_status(code);
    }
    // 结果集/警告状态必须在**下一次语句之前**读（`SHOW WARNINGS` 自己也会覆盖
    // 它）。`mysql_info()` 是 LOAD DATA 的 `Records:/Skipped:/Warnings:` 汇总；
    // `mysql_affected_rows()` 是真正落库的行数。
    const my_ulonglong affected_n = api().mysql_affected_rows(conn_);
    const unsigned int warnings = api().mysql_warning_count(conn_);
    const char* info = api().mysql_info(conn_);
    const long skipped = parse_info_count(info, "Skipped");
    const long warned = parse_info_count(info, "Warnings");
    // 把结果集消费掉（LOAD DATA 没有结果集，`mysql_store_result` 返回 nullptr
    // 且 errno 为 0；多语句那一支也顺带收尾）。
    MYSQL_RES* res = api().mysql_store_result(conn_);
    if (res != nullptr) api().mysql_free_result(res);
    drain_remaining_results(conn_);

    const int64_t landed =
        affected_n == static_cast<my_ulonglong>(-1)
            ? -1
            : static_cast<int64_t>(affected_n);
    if (affected) *affected = landed;

    // 坏行在这条路上是 **warning**，不是错误（见方法头）。任何一个 warning 或
    // 被跳过的行都算失败 —— 否则调用方拿到的是一次"成功"而数据少了几行。
    if (warnings != 0 || (skipped > 0) || (warned > 0)) {
      const std::string why = first_load_warning(conn_);
      *err = "MySQL 的 LOAD DATA 有 " + std::to_string(warnings) +
             " 条 warning";
      if (skipped >= 0) *err += "、" + std::to_string(skipped) + " 行被跳过";
      if (!why.empty()) *err += "；服务端原话：" + why;
      if (landed >= 0) {
        *err += "（已落库 " + std::to_string(landed) + " 行）";
      }
      // 失败行号：服务端那句 warning 里的 `at row N` 是**1 基**（且是数据行
      // 还是文件行随版本不同），这里不猜 —— `failed_index` 留 -1，行号靠
      // `err` 里的服务端原话；`uvcpp_db_client::bulk_load()` 会在前面加上
      // `[row N]` 只要这里给了下标，而给错的下标比不给更坏。
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (landed >= 0 && landed != static_cast<int64_t>(rows.size())) {
      // 一个 warning 都没有却少落了几行：不该发生，但发生了就别装成功。
      *err = "MySQL 的 LOAD DATA 没有 warning，但只落库 " +
             std::to_string(landed) + " / " + std::to_string(rows.size()) +
             " 行（服务端 info：" + (info ? info : "") + "）";
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
#endif  // _WIN32
  }

  /// **存储过程**：`CALL proc(?, …, @uvcpp_out_N, …)`。
  ///
  /// MySQL 的预处理协议**不接受**把 OUT 参数直接绑成可写缓冲：`MYSQL_BIND` 是
  /// 输入侧的东西，`mysql_stmt_bind_param` 只管"送进去"。OUT 参数的正确形态是
  /// 在 SQL 里写成**用户变量**（`@uvcpp_out_1`），执行完再 `SELECT` 它们 ——
  /// 但更好的那条路是：MariaDB 与 MySQL 都会把 OUT 参数作为**最后一个结果集**
  /// 发回来（本机 MariaDB 11.8 与 MySQL 8.4 都是这个形状），所以可以一次
  /// `mysql_stmt_next_result` 收到尾，不用额外一趟 `SELECT`。
  ///
  /// 本文件的做法：
  ///
  ///   1. `CALL proc(?, …, @uvcpp_out_1, …)` —— IN 参数走 `?` 绑定，OUT 参数
  ///      写成用户变量（不绑定，也就不会多要一个参数位置）；
  ///   2. 逐条 `mysql_stmt_next_result`：中间那些是过程自己的 `SELECT`，
  ///      **每一张**都读成 `result_sets`；
  ///   3. **最后一张非空的结果集**就是 OUT。判据是"它的列名与过程 OUT 参数
  ///      对不上"没法可靠地拿到（`all_arguments` 那套 MySQL 也有，但查它要多
  ///      一次往返、还会被权限挡住），所以取的是**最后一张结果集** ——
  ///      与 MySQL 服务端自己的承诺一致（"OUT 参数作为最后一个结果集返回"）。
  ///      过程里**没有任何 SELECT** 时，最后一张就是 OUT 本身，这也对。
  ///
  /// 值一律按 `MYSQL_TYPE_STRING` 读回来（二进制协议下数值与时间也会被驱动
  /// 转成文本），再按结果集的列类型还原成 INT64/DOUBLE/TEXT —— 与
  /// `read_prepared_result()` 同一套 `value_from_column()`，不另写一份。
  uvcpp_db_status call(const std::string& proc,
                       const std::vector<uvcpp_db_value>& in, size_t out_count,
                       uvcpp_db_call_result* out, std::string* err) {
    if (!conn_) {
      *err = "MySQL 连接没打开";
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
    for (size_t i = 0; i < in.size(); ++i) {
      if (!call_in_supported(in[i])) {
        *err = "第 " + std::to_string(i + 1) + " 个 IN 参数的类型是 " +
               in[i].type_name() +
               "，本模块的 call() 只支持 int/double/string/NULL";
        return uvcpp_db_status::BIND_FAILED;
      }
    }

    // **所有**位置都写成 `?`（IN 与 OUT 一样）。这是 MariaDB / MySQL 把 OUT
    // 参数作为结果集返回的前提：写成用户变量 `@x` 时服务端只是把值赋给变量，
    // **不发** OUT 结果集（本机 MariaDB 11.8 实测）。写成 `?` 时最后一个结果集
    // 就是 OUT，列名与声明一致 —— 这也是 `mysql_stmt_bind_result` 官方给
    // 存储过程的用法。
    //
    // OUT 位置仍然要绑一个**占位**缓冲（服务端会往结果集写，不会写这个缓冲），
    // 所以下面用 `bind_params` 时给它补几个空串。
    std::string sql = "CALL " + proc + "(";
    for (size_t i = 0; i < in.size() + out_count; ++i) {
      if (i != 0) sql += ", ";
      sql += "?";
    }
    sql += ")";

    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                                 static_cast<unsigned long>(sql.size())) != 0) {
      *err = std::string("MySQL 准备 CALL 失败：") +
             api().mysql_stmt_error(stmt) + "（SQL：" + sql + "）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    // OUT 的位置绑空串（占位）。`bind_params` 的个数校验按 `param_count`
    // 比较，所以这里先把 OUT 那一段补进参数表。
    std::vector<uvcpp_db_value> all_params = in;
    all_params.resize(in.size() + out_count);  // 补出来的是 NULL
    bound_params bound;
    if (!bind_params(stmt, all_params, &bound, err)) {
      return uvcpp_db_status::BIND_FAILED;
    }
    if (api().mysql_stmt_execute(stmt) != 0) {
      *err = std::string("MySQL 执行 CALL 失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    // 逐条前进。**每一张带列的结果集**都先记下"它是不是最后一张"没法预知，
    // 所以先全收进 result_sets，最后再把最后一张摘出来当 OUT —— 代价是 OUT
    // 那张表多拷一次（它只有一行）。
    std::vector<uvcpp_db_table> sets;
    for (;;) {
      MYSQL_RES* meta = api().mysql_stmt_result_metadata(stmt);
      if (meta) {
        struct res_guard {
          MYSQL_RES* r;
          ~res_guard() { api().mysql_free_result(r); }
        } rguard = {meta};
        if (api().mysql_stmt_store_result(stmt) != 0) {
          *err = std::string("MySQL 取 CALL 结果失败：") +
                 api().mysql_stmt_error(stmt);
          return uvcpp_db_status::EXEC_FAILED;
        }
        uvcpp_db_table table;
        const uvcpp_db_status rst = read_prepared_result(stmt, &table, err);
        if (!uvcpp_db_ok(rst)) return rst;
        sets.push_back(std::move(table));
      } else if (api().mysql_stmt_errno(stmt) != 0) {
        *err = std::string("MySQL 取 CALL 结果失败：") +
               api().mysql_stmt_error(stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      const int next = api().mysql_stmt_next_result(stmt);
      if (next == 0) continue;
      if (next == -1) break;  // 没有更多结果集（MySQL 8 的形态）
      // 其它非 0：真错误（"Commands out of sync" 一类）。MariaDB 的
      // `mysql_stmt_more_results` 才是"还有没有"的那一问，但 MySQL 8 的客户端
      // 库不导出它（见 `uvcpp_db_mysql_api.h`），所以这里统一用 next_result 的
      // 返回值分派。
      *err = std::string("MySQL 前进到下一条结果失败：") +
             api().mysql_stmt_error(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    out->affected = static_cast<int64_t>(api().mysql_stmt_affected_rows(stmt));
    if (out_count == 0) {
      out->result_sets = std::move(sets);
      return uvcpp_db_status::OK;
    }
    if (sets.empty()) {
      *err = "过程 " + proc + " 没有返回 OUT 参数（声明里有 " +
             std::to_string(out_count) + " 个 OUT，但服务端没有结果集）";
      return uvcpp_db_status::UNSUPPORTED;
    }

    // 最后一张 = OUT。它的列数必须等于 `out_count`；否则多半是"过程里最后一条
    // SELECT 被当成了 OUT"—— 那时候报错比猜一个强。
    const uvcpp_db_table& out_set = sets.back();
    if (out_set.column_count() != out_count) {
      *err = "过程 " + proc + " 的 OUT 参数个数对不上：声明 " +
             std::to_string(out_count) + " 个，最后一张结果集有 " +
             std::to_string(out_set.column_count()) +
             " 列（过程内部的 SELECT 必须写在 OUT 之前？本方法按「最后一张结果集"
             "是 OUT」取）";
      return uvcpp_db_status::BIND_FAILED;
    }
    if (out_set.row_count() != 1) {
      *err = "过程 " + proc + " 的 OUT 结果集不是一行（实得 " +
             std::to_string(out_set.row_count()) + " 行）";
      return uvcpp_db_status::EXEC_FAILED;
    }
    const uvcpp_db_row& row = out_set.rows()[0];
    for (size_t i = 0; i < out_count; ++i) {
      // `read_prepared_result()` 已经把值还原成带类型的 uvcpp_db_value
      // （数值是 INT64/DOUBLE、文本是 TEXT、NULL 是 NIL）。这里只做一道
      // 白名单：BLOB 与日期时间不在最小公倍数里 —— MariaDB 的 `MYSQL_TYPE_BLOB`
      // 会因为字符集被读成 BLOB，那是"过程返回了一个二进制 OUT"，不该装作 TEXT。
      const uvcpp_db_value& v = row[i];
      if (v.type() != uvcpp_db_type::NIL && v.type() != uvcpp_db_type::INT64 &&
          v.type() != uvcpp_db_type::DOUBLE && v.type() != uvcpp_db_type::TEXT) {
        *err = "第 " + std::to_string(i + 1) + " 个 OUT 参数的类型是 " +
               v.type_name() +
               "，本模块的 call() 只支持 int/double/string/NULL";
        return uvcpp_db_status::UNSUPPORTED;
      }
      out->out_values.push_back(v);
    }
    // 前面那些才是过程自己的结果集（最后一张已经归 OUT 了）。
    out->result_sets.assign(sets.begin(), sets.end() - 1);
    return uvcpp_db_status::OK;
  }

  /// `call()` 的 IN 参数白名单。与 PG 那边同一条：int/double/string/NULL，
  /// 外加两个不会丢信息的收窄（UINT64 在 int64 范围内、BOOL 变 1/0）。
  static bool call_in_supported(const uvcpp_db_value& v) {
    switch (v.type()) {
      case uvcpp_db_type::NIL:
      case uvcpp_db_type::INT64:
      case uvcpp_db_type::DOUBLE:
      case uvcpp_db_type::TEXT:
        return true;
      case uvcpp_db_type::UINT64:
        return v.to_uint64() <=
               static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
      default:
        return false;
    }
  }

  bool in_transaction() const { return in_transaction_; }

  uvcpp_db_status last_insert_id(uvcpp_db_value* out, std::string* err) {    if (out) out->set_null();
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // `mysql_insert_id` 是连接级的、由上一次 INSERT 写下的，不用再发一次
    // `SELECT LAST_INSERT_ID()` —— 少一次往返，而且不会与别的语句打架。
    const my_ulonglong id = api().mysql_insert_id(conn_);
    if (id == 0) {
      *err = "上一次 INSERT 没有产生自增值（没插过 / 表没有 AUTO_INCREMENT）";
      return uvcpp_db_status::UNSUPPORTED;
    }
    out->set_uint64(static_cast<uint64_t>(id));
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status begin(std::string* err) {
    const uvcpp_db_status st = simple_statement("START TRANSACTION", err);
    if (uvcpp_db_ok(st)) in_transaction_ = true;
    return st;
  }

  uvcpp_db_status commit(std::string* err) {
    const uvcpp_db_status st = simple_statement("COMMIT", err);
    // 无论成败都认为事务结束了：COMMIT 失败（比如连接断了）时事务已经不在，
    // 继续把它当"在事务里"只会让后面的语句白等一场。
    in_transaction_ = false;
    return st;
  }

  uvcpp_db_status rollback(std::string* err) {
    const uvcpp_db_status st = simple_statement("ROLLBACK", err);
    in_transaction_ = false;
    return st;
  }

  // ---- 保存点 ----
  //
  // 语法是标准形状，名字用反引号（MySQL 的标识符引号）。反引号不是必需 ——
  // 名字的字符集已由调用方限死 —— 但加上之后以数字开头的名字也不会被词法
  // 分析器读成数值。
  //
  // **同名重复打是覆盖**：MySQL 文档的措辞是"旧的那个被删掉、换一个新的"。
  // 实测也一致 —— 两个同名保存点、`RELEASE` 一次之后第二次 `RELEASE` 报
  // `SAVEPOINT ... does not exist`，说明从来就只有一条记录。
  //
  // `ROLLBACK TO SAVEPOINT` **不会**删掉保存点本身（可以反复回滚到它）；
  // `RELEASE SAVEPOINT` 删掉它，之后 `ROLLBACK TO` 报"不存在"。
  uvcpp_db_status savepoint(const std::string& name, std::string* err) {
    return simple_statement(("SAVEPOINT " + backtick_identifier(name)).c_str(),
                            err);
  }

  uvcpp_db_status rollback_to(const std::string& name, std::string* err) {
    return simple_statement(
        ("ROLLBACK TO SAVEPOINT " + backtick_identifier(name)).c_str(), err);
  }

  uvcpp_db_status release_savepoint(const std::string& name, std::string* err) {
    return simple_statement(
        ("RELEASE SAVEPOINT " + backtick_identifier(name)).c_str(), err);
  }

  std::string escape(const std::string& text) {
    if (!conn_) {
      // 没连接时 `mysql_real_escape_string` 没有字符集信息可用。退到"只翻倍
      // 单引号"是**不安全**的（MySQL 还认反斜杠），所以这里干脆不假装能转，
      // 保持与 SQL 标准一致的行为，并在文档里写明"必须先连上"。
      std::string out;
      out.reserve(text.size());
      for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\'') out.push_back('\'');
        out.push_back(text[i]);
      }
      return out;
    }
    std::vector<char> buf(text.size() * 2 + 1);
    const unsigned long n = api().mysql_real_escape_string(
        conn_, buf.data(), text.c_str(), static_cast<unsigned long>(text.size()));
    return std::string(buf.data(), n);
  }

  std::string quote_identifier(const std::string& ident) {
    std::string out = "`";
    for (size_t i = 0; i < ident.size(); ++i) {
      if (ident[i] == '`') out.push_back('`');
      out.push_back(ident[i]);
    }
    out.push_back('`');
    return out;
  }

  uvcpp_db_status table_names(std::vector<std::string>* out, std::string* err) {
    if (!out) {
      *err = "table_names 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    out->clear();
    uvcpp_db_table t;
    const uvcpp_db_status st = query("SHOW FULL TABLES WHERE Table_type = 'BASE TABLE'",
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
    // `SHOW COLUMNS` 的表名不能参数化（它要的是标识符），所以用反引号引起来。
    uvcpp_db_table raw;
    const uvcpp_db_status st =
        query("SHOW COLUMNS FROM " + quote_identifier(table),
              std::vector<uvcpp_db_value>(), &raw, err);
    if (!uvcpp_db_ok(st)) return st;

    out->clear();
    out->reset_columns({"name", "type", "nullable", "key", "default"});
    out->set_table_name(table);
    out->reserve_rows(raw.row_count());
    for (size_t i = 0; i < raw.row_count(); ++i) {
      uvcpp_db_row& row = out->add_row();
      row.reserve(5);  // 下面固定 5 列
      row.push(uvcpp_db_value(raw.at(i, "Field").to_text()));
      row.push(uvcpp_db_value(raw.at(i, "Type").to_text()));
      row.push(uvcpp_db_value(raw.at(i, "Null").to_text()));
      row.push(uvcpp_db_value(raw.at(i, "Key").to_text()));
      row.push(raw.at(i, "Default"));
    }
    return uvcpp_db_status::OK;
  }

  void set_timeout_ms(int ms) {
    timeout_ms_ = ms > 0 ? ms : 0;
    if (!conn_) return;
    // `max_execution_time` 只对**只读** SELECT 生效（MySQL 5.7.8+），且单位是
    // 毫秒。写语句的超时只能靠读/写超时，那个在 open 时定、改不了 ——
    // 所以这里改了只影响后续的 SELECT，文档里写明。
    const std::string sql =
        "SET SESSION max_execution_time = " + std::to_string(timeout_ms_);
    api().mysql_query(conn_, sql.c_str());
  }

 private:
  // ---- 裸通道（`mysql_query`，文本协议）----
  //
  // 存在的理由有两条，都**不是**"少一次 prepare"：
  //   1. `mysql_stmt_prepare` 不支持 DDL（ALTER/CREATE/... 报 1295
  //      "This command is not supported in the prepared statement protocol yet"）。
  //   2. 无参数的查询走文本协议时，结果直接带列类型回来，不用像二进制协议
  //      那样给每列预备缓冲、再处理截断。
  // 代价是**没有参数绑定**：这条路只走"参数为空"的调用，拼 SQL 的责任在调用方。

  /// 原始模式的文本通道。结果集用 `MYSQL_RES` / `MYSQL_ROW` /
  /// `mysql_fetch_lengths` 读，拷完之后立刻释放 —— 借用它的指针会比
  /// `MYSQL_ROW` 活得久。
  uvcpp_db_status query_raw_text(const std::string& sql,
                                 uvcpp_db_raw_result* out, std::string* err) {
    if (api().mysql_query(conn_, sql.c_str()) != 0) {
      *err = std::string("MySQL 执行失败：") + api().mysql_error(conn_);
      *out = db_detail::raw_empty_result();
      return raw_channel_status(api().mysql_errno(conn_));
    }
    MYSQL_RES* res = api().mysql_store_result(conn_);
    if (!res) {
      if (api().mysql_errno(conn_) != 0) {
        *err = std::string("MySQL 取结果失败：") + api().mysql_error(conn_);
        *out = db_detail::raw_empty_result();
        return uvcpp_db_status::EXEC_FAILED;
      }
      // DDL / 无结果集：有效的空结果。
      drain_remaining_results(conn_);
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::OK;
    }
    uvcpp_db_status st = fill_raw_from_text_result(conn_, res, out, err);
    drain_remaining_results(conn_);
    return st;
  }

  /// 原始模式的预处理通道。参数绑定与表那条路共用 `bind_params()`；
  /// 结果一律按字符串读，再拷进连续缓冲。
  uvcpp_db_status query_raw_prepared(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      uvcpp_db_raw_result* out, std::string* err) {
    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                                 static_cast<unsigned long>(sql.size())) != 0) {
      if (params.empty() && api().mysql_stmt_errno(stmt) == kErrUnsupportedPs) {
        return query_raw_text(sql, out, err);
      }
      *err = std::string("MySQL 准备语句失败：") + api().mysql_stmt_error(stmt);
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::PREPARE_FAILED;
    }

    bound_params bound;
    if (!bind_params(stmt, params, &bound, err)) {
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::BIND_FAILED;
    }

    if (api().mysql_stmt_execute(stmt) != 0) {
      const bool retried = should_retry(api().mysql_stmt_errno(stmt)) &&
                           retry_prepared_execute(stmt, err);
      if (!retried) {
        if (err->empty()) {
          *err = std::string("MySQL 执行失败：") + api().mysql_stmt_error(stmt);
        }
        *out = db_detail::raw_empty_result();
        return uvcpp_db_status::EXEC_FAILED;
      }
    }
    if (api().mysql_stmt_store_result(stmt) != 0) {
      *err = std::string("MySQL 取结果失败：") + api().mysql_stmt_error(stmt);
      *out = db_detail::raw_empty_result();
      return uvcpp_db_status::EXEC_FAILED;
    }
    return read_prepared_raw(stmt, out, err);
  }

  uvcpp_db_status query_raw(const std::string& sql, uvcpp_db_table* out,
                            std::string* err) {
    if (api().mysql_query(conn_, sql.c_str()) != 0) {
      *err = std::string("MySQL 执行失败：") + api().mysql_error(conn_);
      // 语法错 / 表列不存在在这里报 `PREPARE_FAILED`（判据见
      // `raw_channel_status`），不是一律 `EXEC_FAILED`。
      return raw_channel_status(api().mysql_errno(conn_));
    }
    MYSQL_RES* res = api().mysql_store_result(conn_);
    if (!res) {
      // DDL 之类本来就没有结果集 —— 此时 mysql_errno 才是判据。
      if (api().mysql_errno(conn_) != 0) {
        *err = std::string("MySQL 取结果失败：") + api().mysql_error(conn_);
        return uvcpp_db_status::EXEC_FAILED;
      }
      return uvcpp_db_status::OK;
    }

    const unsigned int n = api().mysql_num_fields(res);
    MYSQL_FIELD* fields = api().mysql_fetch_fields(res);
    std::vector<std::string> names;
    names.reserve(n);
    for (unsigned int i = 0; i < n; ++i) {
      names.push_back(fields[i].name ? fields[i].name : "");
    }
    out->reset_columns(std::move(names));
    if (n > 0 && fields[0].table && fields[0].table[0] != '\0') {
      out->set_table_name(fields[0].table);
    }

    int64_t rows = 0;
    MYSQL_ROW row = nullptr;
    // 这里**不能**预留行容量：`mysql_num_rows` 在 MySQL 的头里是个宏（`res->row_count`），
    // 不是能进 dlopen 表里的符号，所以这份构建拿不到它。列数照样能预留。
    while ((row = api().mysql_fetch_row(res)) != nullptr) {
      unsigned long* lengths = api().mysql_fetch_lengths(res);
      uvcpp_db_row& dst = out->add_row();
      dst.reserve(n);
      for (unsigned int i = 0; i < n; ++i) {
        if (!row[i]) {
          dst.push(uvcpp_db_value());
          continue;
        }
        if (is_byte_column(fields[i])) {
          dst.push(uvcpp_db_value::blob(
              std::string(row[i], static_cast<size_t>(lengths[i]))));
          continue;
        }
        uvcpp_db_value v =
            value_from_text(row[i], lengths[i], fields[i].type, &fields[i]);
        v.set_native_type_name(mysql_type_name(fields[i].type));
        dst.push(std::move(v));
      }
      ++rows;
    }
    api().mysql_free_result(res);
    drain_remaining_results(conn_);
    out->set_affected_rows(rows);
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status execute_raw(const std::string& sql, int64_t* affected,
                              std::string* err) {
    if (api().mysql_query(conn_, sql.c_str()) != 0) {
      const unsigned int code = api().mysql_errno(conn_);
      if (!should_retry(code)) {
        *err = std::string("MySQL 执行失败：") + api().mysql_error(conn_);
        return raw_channel_status(code);
      }
      return retry_execute_raw(sql, affected, err, 1);
    }
    return finish_execute_raw(affected, err);
  }

  uvcpp_db_status retry_execute_raw(const std::string& sql, int64_t* affected,
                                    std::string* err, int attempt) {
    if (attempt >= kMaxRetries) {
      *err = "MySQL 执行失败：重试 " + std::to_string(kMaxRetries) +
             " 次仍拿不到锁：" + api().mysql_error(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kRetryBaseDelayMs *
                                                          (1 << (attempt - 1))));
    if (api().mysql_query(conn_, sql.c_str()) != 0) {
      const unsigned int code = api().mysql_errno(conn_);
      if (!should_retry(code)) {
        *err = std::string("MySQL 重试执行失败：") + api().mysql_error(conn_);
        return raw_channel_status(code);
      }
      return retry_execute_raw(sql, affected, err, attempt + 1);
    }
    return finish_execute_raw(affected, err);
  }

  uvcpp_db_status finish_execute_raw(int64_t* affected, std::string* err) {
    const my_ulonglong n = api().mysql_affected_rows(conn_);
    if (affected) {
      // `mysql_affected_rows` 是 `my_ulonglong`，(my_ulonglong)-1 表示"读不出"。
      *affected = (n == static_cast<my_ulonglong>(-1))
                      ? -1
                      : static_cast<int64_t>(n);
    }
    // ★ 结果集必须消费掉：不消费的话，同一条连接上的下一条语句会报
    //   "Commands out of sync; you can't run this command now"。
    //   DDL（ALTER TABLE 之类）同样会返回一个空结果集，不能跳过这一步。
    MYSQL_RES* res = api().mysql_store_result(conn_);
    if (res) {
      api().mysql_free_result(res);
    } else if (api().mysql_errno(conn_) != 0) {
      *err = std::string("MySQL 取结果失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    // 多语句：把剩余结果集也消费掉，否则连接进入 out-of-sync。
    drain_remaining_results(conn_);
    return uvcpp_db_status::OK;
  }

  /// 该不该重试。**在事务里一律不重试** —— 1213 报出来时 InnoDB 已经把整个
  /// 事务回滚了，重放这一条语句只会写进一个"已经不在事务里"的连接，调用方
  /// 以为还在交易中，实际每条语句都在自动提交。这时候正确的做法是把错误交回
  /// 调用方，让它自己决定要不要重做整笔交易。
  bool should_retry(unsigned int code) const {
    if (in_transaction_) return false;
    return code == kErrLockDeadlock || code == kErrLockWaitTimeout;
  }

  // ---- 预处理通道（`mysql_stmt_*`，二进制协议）----

  uvcpp_db_status query_prepared(const std::string& sql,
                                 const std::vector<uvcpp_db_value>& params,
                                 uvcpp_db_table* out, std::string* err) {
    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    // 从这里开始每一条出口都要 `mysql_stmt_close` —— 用一个小的守卫对象收口，
    // 免得某条早退路径漏掉它（旧实现是每处 `throw` 前手写一句，漏一处就漏一个
    // 服务端的 prepared handle）。
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                           static_cast<unsigned long>(sql.size())) != 0) {
      // 旧服务端在预处理协议上不支持这条语句（`ER_UNSUPPORTED_PS`）时退到裸
      // 通道。只有"本来就没参数"的调用能退 —— 有参数时裸通道没法绑定，
      // 那种情况下 1295 是真的不支持，如实报准备失败。
      if (params.empty() && api().mysql_stmt_errno(stmt) == kErrUnsupportedPs) {
        return query_raw(sql, out, err);
      }
      *err = std::string("MySQL 准备语句失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::PREPARE_FAILED;
    }

    bound_params bound;
    if (!bind_params(stmt, params, &bound, err)) {
      return uvcpp_db_status::BIND_FAILED;
    }

    if (api().mysql_stmt_execute(stmt) != 0) {
      // 在事务里 `should_retry` 已经返回 false，所以走到重试分支必然不在事务
      // 中，重放这一条语句是安全的。
      const bool retried = should_retry(api().mysql_stmt_errno(stmt)) &&
                           retry_prepared_execute(stmt, err);
      if (!retried) {
        if (err->empty()) {
          *err = std::string("MySQL 执行失败：") + api().mysql_stmt_error(stmt);
        }
        return uvcpp_db_status::EXEC_FAILED;
      }
    }

    if (api().mysql_stmt_store_result(stmt) != 0) {
      *err = std::string("MySQL 取结果失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }
    return read_prepared_result(stmt, out, err);
  }

  /// MySQL 的行级流式：与 `query_prepared` 同一条 prepare/bind/execute 路径，
  /// 但不调用 `mysql_stmt_store_result`（那会把整个结果集缓存在客户端），
  /// 而是直接 `mysql_stmt_fetch` 逐行回调。回调 false 时关闭语句并返回 OK。
  uvcpp_db_status query_stream(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      const uvcpp_db_row_stream_callback& on_row, std::string* err) {
    if (!conn_) {
      if (err) *err = "MySQL 连接没打开";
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

    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      if (err) *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                                 static_cast<unsigned long>(sql.size())) != 0) {
      if (err) {
        *err = std::string("MySQL 准备语句失败：") + api().mysql_stmt_error(stmt);
      }
      return uvcpp_db_status::PREPARE_FAILED;
    }

    bound_params bound;
    if (!bind_params(stmt, params, &bound, err)) {
      return uvcpp_db_status::BIND_FAILED;
    }
    if (api().mysql_stmt_execute(stmt) != 0) {
      const bool retried = should_retry(api().mysql_stmt_errno(stmt)) &&
                           retry_prepared_execute(stmt, err);
      if (!retried) {
        if (err->empty()) {
          *err = std::string("MySQL 执行失败：") + api().mysql_stmt_error(stmt);
        }
        return uvcpp_db_status::EXEC_FAILED;
      }
    }

    MYSQL_RES* meta = api().mysql_stmt_result_metadata(stmt);
    if (!meta) {
      if (err) err->clear();
      return uvcpp_db_status::OK;
    }
    struct res_guard {
      MYSQL_RES* r;
      ~res_guard() { api().mysql_free_result(r); }
    } rguard = {meta};

    const unsigned int n = api().mysql_num_fields(meta);
    MYSQL_FIELD* fields = api().mysql_fetch_fields(meta);
    std::vector<std::string> names;
    names.reserve(n);
    for (unsigned int i = 0; i < n; ++i) {
      names.push_back(fields[i].name ? fields[i].name : "");
    }
    if (n == 0) {
      if (err) err->clear();
      return uvcpp_db_status::OK;
    }

    std::vector<std::vector<unsigned char> > buffers(n);
    std::vector<MYSQL_TIME> times(n);
    std::vector<MYSQL_BIND> binds(n);
    std::vector<unsigned long> lengths(n, 0);
    std::unique_ptr<mysql_flag_type[]> is_null(new mysql_flag_type[n]());
    std::unique_ptr<mysql_flag_type[]> error(new mysql_flag_type[n]());
    std::memset(binds.data(), 0, sizeof(MYSQL_BIND) * n);
    for (unsigned int i = 0; i < n; ++i) {
      binds[i].length = &lengths[i];
      binds[i].is_null = &is_null[i];
      binds[i].error = &error[i];
      binds[i].buffer_type = is_binary_temporal(fields[i].type)
                                 ? fields[i].type
                                 : MYSQL_TYPE_STRING;
      if (is_binary_temporal(fields[i].type)) {
        binds[i].buffer = &times[i];
        binds[i].buffer_length = static_cast<unsigned long>(sizeof(MYSQL_TIME));
      } else {
        const unsigned long max_len =
            fields[i].length > 0
                ? (fields[i].length < kMaxResultPrealloc
                       ? fields[i].length
                       : static_cast<unsigned long>(kMaxResultPrealloc))
                : 1024;
        buffers[i].resize(static_cast<size_t>(max_len) + 1);
        binds[i].buffer = buffers[i].data();
        binds[i].buffer_length = static_cast<unsigned long>(buffers[i].size());
      }
    }
    if (api().mysql_stmt_bind_result(stmt, binds.data()) != 0) {
      if (err) *err = std::string("绑定结果集失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    for (;;) {
      const int rc = api().mysql_stmt_fetch(stmt);
      if (rc == MYSQL_NO_DATA) break;
      if (rc != 0 && rc != MYSQL_DATA_TRUNCATED) {
        if (err) *err = std::string("MySQL 取结果失败：") + api().mysql_stmt_error(stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }
      uvcpp_db_row row;
      row.reserve(n);
      for (unsigned int i = 0; i < n; ++i) {
        if (is_null[i]) {
          row.push(uvcpp_db_value());
          continue;
        }
        if (rc == MYSQL_DATA_TRUNCATED && error[i]) {
          std::vector<unsigned char> full(lengths[i] + 1);
          MYSQL_BIND one;
          std::memset(&one, 0, sizeof(one));
          one.buffer_type = binds[i].buffer_type;
          one.buffer = full.data();
          one.buffer_length = static_cast<unsigned long>(full.size());
          if (api().mysql_stmt_fetch_column(stmt, &one, i, 0) == 0) {
            row.push(value_from_column(full.data(), lengths[i], fields[i]));
          } else {
            row.push(value_from_column(
                static_cast<const unsigned char*>(binds[i].buffer),
                binds[i].buffer_length, fields[i]));
          }
          continue;
        }
        row.push(value_from_column(
            static_cast<const unsigned char*>(binds[i].buffer),
            lengths[i] < binds[i].buffer_length ? lengths[i]
                                                : binds[i].buffer_length,
            fields[i]));
      }
      if (!on_row(names, row)) {
        if (err) err->clear();
        return uvcpp_db_status::OK;
      }
    }
    if (err) err->clear();
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status insert_stream(
      const std::string& sql, const std::vector<uvcpp_db_value>& params,
      size_t stream_param_index, const uvcpp_db_blob_chunk_reader& reader,
      int64_t* affected, const uvcpp_db_blob_options& options,
      std::string* err) {
    if (!conn_) {
      if (err) *err = "MySQL 连接没打开";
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

    // 在流式槽位塞一个空 BLOB：`bind_params` 仍然负责其余参数的类型绑定，
    // 真正的数据由 `mysql_stmt_send_long_data` 追加。
    std::vector<uvcpp_db_value> bound_values = params;
    bound_values.insert(bound_values.begin() +
                            static_cast<std::ptrdiff_t>(stream_param_index),
                        uvcpp_db_value::blob(std::string()));

    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      if (err) {
        *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      }
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                                 static_cast<unsigned long>(sql.size())) != 0) {
      if (err) {
        *err = std::string("MySQL 准备语句失败：") + api().mysql_stmt_error(stmt);
      }
      return uvcpp_db_status::PREPARE_FAILED;
    }
    bound_params bound;
    if (!bind_params(stmt, bound_values, &bound, err)) {
      return uvcpp_db_status::BIND_FAILED;
    }

    std::vector<char> chunk(options.chunk_size ? options.chunk_size : 64 * 1024);
    for (;;) {
      const size_t n = reader(chunk.data(), chunk.size());
      if (n == 0) break;
      if (n > chunk.size()) {
        if (err) *err = "insert_stream() 的 reader 返回了超过容量的字节数";
        return uvcpp_db_status::MISUSE;
      }
      if (api().mysql_stmt_send_long_data(
              stmt, static_cast<unsigned int>(stream_param_index), chunk.data(),
              static_cast<unsigned long>(n)) != 0) {
        if (err) {
          *err = std::string("MySQL 流式写失败：") + api().mysql_stmt_error(stmt);
        }
        return uvcpp_db_status::EXEC_FAILED;
      }
    }

    if (api().mysql_stmt_execute(stmt) != 0) {
      if (err) {
        *err = std::string("MySQL 执行失败：") + api().mysql_stmt_error(stmt);
      }
      return uvcpp_db_status::EXEC_FAILED;
    }
    if (affected) {
      *affected = static_cast<int64_t>(api().mysql_stmt_affected_rows(stmt));
    }
    if (err) err->clear();
    return uvcpp_db_status::OK;
  }

  bool retry_prepared_execute(MYSQL_STMT* stmt, std::string* err) {
    for (int attempt = 1; attempt < kMaxRetries; ++attempt) {
      std::this_thread::sleep_for(
          std::chrono::milliseconds(kRetryBaseDelayMs * (1 << (attempt - 1))));
      if (api().mysql_stmt_execute(stmt) == 0) return true;
      if (!should_retry(api().mysql_stmt_errno(stmt))) break;
    }
    *err = std::string("MySQL 重试执行失败：") + api().mysql_stmt_error(stmt);
    return false;
  }

  uvcpp_db_status execute_prepared(const std::string& sql,
                                   const std::vector<uvcpp_db_value>& params,
                                   int64_t* affected, std::string* err) {
    MYSQL_STMT* stmt = api().mysql_stmt_init(conn_);
    if (!stmt) {
      *err = std::string("mysql_stmt_init 失败：") + api().mysql_error(conn_);
      return uvcpp_db_status::OUT_OF_MEMORY;
    }
    struct stmt_guard {
      MYSQL_STMT* s;
      ~stmt_guard() { api().mysql_stmt_close(s); }
    } guard = {stmt};

    if (api().mysql_stmt_prepare(stmt, sql.c_str(),
                           static_cast<unsigned long>(sql.size())) != 0) {
      // 与 `query_prepared` 同一处回退，理由写在那里。
      if (params.empty() && api().mysql_stmt_errno(stmt) == kErrUnsupportedPs) {
        return execute_raw(sql, affected, err);
      }
      *err = std::string("MySQL 准备语句失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::PREPARE_FAILED;
    }
    bound_params bound;
    if (!bind_params(stmt, params, &bound, err)) {
      return uvcpp_db_status::BIND_FAILED;
    }
    if (api().mysql_stmt_execute(stmt) != 0) {
      // `retry_prepared_execute` 成功时不动 `err`；失败时它自己写好了原因。
      const bool retried = should_retry(api().mysql_stmt_errno(stmt)) &&
                           retry_prepared_execute(stmt, err);
      if (!retried) {
        if (err->empty()) {
          *err = std::string("MySQL 执行失败：") + api().mysql_stmt_error(stmt);
        }
        return uvcpp_db_status::EXEC_FAILED;
      }
    }
    if (affected) {
      *affected = static_cast<int64_t>(api().mysql_stmt_affected_rows(stmt));
    }
    return uvcpp_db_status::OK;
  }

  /// 参数缓冲的持有者。**必须活到 `mysql_stmt_execute` 返回之后** ——
  /// 绑定数组里存的是裸指针，`mysql_stmt_execute` 那一刻才按它们读数据。
  /// 在绑定函数里就地释放就是 use-after-free，而且是"通常看起来没事"的那种。
  struct bound_params {
    std::vector<MYSQL_BIND> binds;
    std::vector<std::vector<unsigned char> > storage;  // 每个参数的字节缓冲
    std::vector<unsigned long> lengths;
    /// ★ 用裸数组而不是 `vector`：`mysql_flag_type` 在 MySQL 8 上就是 `bool`，
    /// 而 `std::vector<bool>` 是位压缩特化，`&v[i]` 拿到的是个代理对象的地址，
    /// 赋给 `bool*` 编不过 —— 这正是 `MYSQL_BIND` 要求裸指针时最经典的坑。
    std::unique_ptr<mysql_flag_type[]> is_null;
  };

  bool bind_params(MYSQL_STMT* stmt, const std::vector<uvcpp_db_value>& params,
                   bound_params* out, std::string* err) {
    // ★ 个数先对齐，**不能只看 `params.size()` 就往下走**：`mysql_stmt_bind_param`
    // 按服务端报的 `param_count` 读那个绑定数组，多给的元素**被静默忽略** ——
    // `WHERE id = ?` 配两个参数会照常执行、照常返回 OK，调用方以为条件里带了
    // 两个值（1.5.x 上实测到过：套件里"多给参数 -> BIND_FAILED"那条拿到的是
    // OK）。少给则是另一个症状：数组不够长，服务端读的是越界的绑定。
    const size_t want =
        static_cast<size_t>(api().mysql_stmt_param_count(stmt));
    if (want != params.size()) {
      *err = "MySQL 参数个数对不上：语句要 " + std::to_string(want) + " 个，给了 " +
             std::to_string(params.size()) + " 个";
      return false;
    }
    if (params.empty()) return true;
    const size_t n = params.size();
    out->binds.assign(n, MYSQL_BIND());
    std::memset(out->binds.data(), 0, sizeof(MYSQL_BIND) * n);
    out->lengths.assign(n, 0);
    out->is_null.reset(new mysql_flag_type[n]());
    out->storage.resize(n);

    for (size_t i = 0; i < n; ++i) {
      const uvcpp_db_value& v = params[i];
      MYSQL_BIND& b = out->binds[i];
      b.length = &out->lengths[i];
      b.is_null = &out->is_null[i];

      if (v.is_null()) {
        b.buffer_type = MYSQL_TYPE_NULL;
        continue;
      }
      switch (v.type()) {
        case uvcpp_db_type::INT64: {
          out->storage[i].resize(sizeof(long long));
          long long value = static_cast<long long>(v.to_int64());
          std::memcpy(out->storage[i].data(), &value, sizeof(value));
          b.buffer_type = MYSQL_TYPE_LONGLONG;
          b.buffer = out->storage[i].data();
          b.buffer_length = static_cast<unsigned long>(sizeof(value));
          break;
        }
        case uvcpp_db_type::UINT64: {
          // MySQL 没有无符号绑定类型，unsigned flag 得自己置 —— 不置的话
          // 大于 INT64_MAX 的值会被当负数存进去。
          out->storage[i].resize(sizeof(unsigned long long));
          unsigned long long value =
              static_cast<unsigned long long>(v.to_uint64());
          std::memcpy(out->storage[i].data(), &value, sizeof(value));
          b.buffer_type = MYSQL_TYPE_LONGLONG;
          b.buffer = out->storage[i].data();
          b.buffer_length = static_cast<unsigned long>(sizeof(value));
          b.is_unsigned = 1;
          break;
        }
        case uvcpp_db_type::DOUBLE: {
          out->storage[i].resize(sizeof(double));
          double value = v.to_double();
          std::memcpy(out->storage[i].data(), &value, sizeof(value));
          b.buffer_type = MYSQL_TYPE_DOUBLE;
          b.buffer = out->storage[i].data();
          b.buffer_length = static_cast<unsigned long>(sizeof(value));
          break;
        }
        case uvcpp_db_type::BOOL: {
          out->storage[i].resize(1);
          out->storage[i][0] = v.to_bool() ? 1 : 0;
          b.buffer_type = MYSQL_TYPE_TINY;
          b.buffer = out->storage[i].data();
          b.buffer_length = 1;
          break;
        }
        case uvcpp_db_type::BLOB: {
          // 空 blob 与 NULL 在 MySQL 里是两回事，所以绑一个**长度 0 但非空**
          // 的缓冲，不能退成 MYSQL_TYPE_NULL。缓冲不能是 nullptr —— 参数不是
          // NULL 时驱动会解引用它。
          out->storage[i].assign(v.bytes().begin(), v.bytes().end());
          out->storage[i].push_back(0);
          b.buffer_type = MYSQL_TYPE_BLOB;
          b.buffer = out->storage[i].data();
          b.buffer_length = static_cast<unsigned long>(v.bytes().size());
          break;
        }
        case uvcpp_db_type::DATE:
        case uvcpp_db_type::TIME:
        case uvcpp_db_type::DATETIME:
        case uvcpp_db_type::DECIMAL:
        case uvcpp_db_type::TIMESTAMP_TZ:
        case uvcpp_db_type::JSON:
        case uvcpp_db_type::ARRAY:
        case uvcpp_db_type::TEXT:
        default: {
          // 日期时间与文本一样按**字符串**绑：`MYSQL_TYPE_STRING` 会被服务端
          // 按目标列的声明类型转换，所以 `'2024-01-02 03:04:05'` 进 DATETIME
          // 列是准的，不需要在这边先拼一个 MYSQL_TIME。空串同理要留一个字节。
          const std::string& text = v.to_text();
          out->storage[i].assign(text.begin(), text.end());
          out->storage[i].push_back(0);
          b.buffer_type = MYSQL_TYPE_STRING;
          b.buffer = out->storage[i].data();
          b.buffer_length = static_cast<unsigned long>(text.size());
          break;
        }
      }
      out->lengths[i] = b.buffer_length;
    }

    if (api().mysql_stmt_bind_param(stmt, out->binds.data()) != 0) {
      *err = std::string("绑定参数失败：") + api().mysql_stmt_error(stmt);
      return false;
    }
    return true;
  }

  /// 读预处理语句的结果集。
  ///
  /// 三处不能省：
  ///  * **每列一个 `is_null` / `error` 标志**，不能共用一个恒假的常量。
  ///    NULL 列的 `length` 不可靠（整型列会留上一行的长度），靠 length 判
  ///    NULL 会把 NULL 读成上一行的值。
  ///  * `DATE`/`TIME`/`DATETIME`/`TIMESTAMP` 必须收进 `MYSQL_TIME` 缓冲，
  ///    驱动对这四种都按二进制结构体写。
  ///  * 缓冲不够长时 `mysql_stmt_fetch` 返回 `MYSQL_DATA_TRUNCATED` 并把该列
  ///    `error` 置位 —— 必须用 `mysql_stmt_fetch_column` 补取，否则长文本
  ///    **静默截断**（旧实现就是直接在 `while (fetch(stmt) == 0)` 里过掉了）。
  uvcpp_db_status read_prepared_result(MYSQL_STMT* stmt, uvcpp_db_table* out,
                                       std::string* err) {
    MYSQL_RES* meta = api().mysql_stmt_result_metadata(stmt);
    if (!meta) return uvcpp_db_status::OK;  // 没有结果集：DDL / 无返回
    struct res_guard {
      MYSQL_RES* r;
      ~res_guard() { api().mysql_free_result(r); }
    } rguard = {meta};

    const unsigned int n = api().mysql_num_fields(meta);
    MYSQL_FIELD* fields = api().mysql_fetch_fields(meta);

    std::vector<std::string> names;
    names.reserve(n);
    for (unsigned int i = 0; i < n; ++i) {
      names.push_back(fields[i].name ? fields[i].name : "");
    }
    out->reset_columns(std::move(names));
    if (n > 0 && fields[0].table && fields[0].table[0] != '\0') {
      out->set_table_name(fields[0].table);
    }
    if (n == 0) return uvcpp_db_status::OK;

    std::vector<std::vector<unsigned char> > buffers(n);
    std::vector<MYSQL_TIME> times(n);
    std::vector<MYSQL_BIND> binds(n);
    std::vector<unsigned long> lengths(n, 0);
    std::unique_ptr<mysql_flag_type[]> is_null(new mysql_flag_type[n]());
    std::unique_ptr<mysql_flag_type[]> error(new mysql_flag_type[n]());
    std::memset(binds.data(), 0, sizeof(MYSQL_BIND) * n);

    for (unsigned int i = 0; i < n; ++i) {
      binds[i].length = &lengths[i];
      binds[i].is_null = &is_null[i];
      binds[i].error = &error[i];
      binds[i].buffer_type = is_binary_temporal(fields[i].type)
                                 ? fields[i].type
                                 : MYSQL_TYPE_STRING;
      if (is_binary_temporal(fields[i].type)) {
        binds[i].buffer = &times[i];
        binds[i].buffer_length = static_cast<unsigned long>(sizeof(MYSQL_TIME));
      } else {
        // 一切非时间类型都按**字符串**收：二进制协议里驱动也认这个（它会在
        // 服务端把数值转成文本再发）。数值类型按本机字节收的话，得为每种宽度
        // 单独开缓冲，还得处理 DECIMAL 这种没有定宽的 —— 收益是省几百字节的
        // 一次转换，代价是每加一种类型就多一处要维护的 switch。
        const unsigned long max_len =
            fields[i].length > 0
                ? (fields[i].length < kMaxResultPrealloc
                       ? fields[i].length
                       : static_cast<unsigned long>(kMaxResultPrealloc))
                : 1024;
        buffers[i].resize(static_cast<size_t>(max_len) + 1);
        binds[i].buffer = buffers[i].data();
        binds[i].buffer_length = static_cast<unsigned long>(buffers[i].size());
      }
    }
    if (api().mysql_stmt_bind_result(stmt, binds.data()) != 0) {
      *err = std::string("绑定结果集失败：") + api().mysql_stmt_error(stmt);
      return uvcpp_db_status::EXEC_FAILED;
    }

    int64_t rows = 0;
    for (;;) {
      const int rc = api().mysql_stmt_fetch(stmt);
      if (rc == MYSQL_NO_DATA) break;
      if (rc != 0 && rc != MYSQL_DATA_TRUNCATED) {
        *err = std::string("MySQL 取结果失败：") + api().mysql_stmt_error(stmt);
        return uvcpp_db_status::EXEC_FAILED;
      }

      uvcpp_db_row& dst = out->add_row();
      dst.reserve(n);
      for (unsigned int i = 0; i < n; ++i) {
        if (is_null[i]) {
          dst.push(uvcpp_db_value());
          continue;
        }
        if (rc == MYSQL_DATA_TRUNCATED && error[i]) {
          // 补取这一列：真正长度在 lengths[i] 里（截断时它**仍然**被写成
          // 完整长度，这正是能补取回来的根据）。
          std::vector<unsigned char> full(lengths[i] + 1);
          MYSQL_BIND one;
          std::memset(&one, 0, sizeof(one));
          one.buffer_type = binds[i].buffer_type;
          one.buffer = full.data();
          one.buffer_length = static_cast<unsigned long>(full.size());
          if (api().mysql_stmt_fetch_column(stmt, &one, i, 0) == 0) {
            dst.push(value_from_column(full.data(), lengths[i], fields[i]));
          } else {
            dst.push(value_from_column(
                static_cast<const unsigned char*>(binds[i].buffer),
                binds[i].buffer_length, fields[i]));
          }
          continue;
        }
        dst.push(value_from_column(
            static_cast<const unsigned char*>(binds[i].buffer),
            lengths[i] < binds[i].buffer_length ? lengths[i]
                                                : binds[i].buffer_length,
            fields[i]));
      }
      ++rows;
    }
    out->set_affected_rows(rows);
    return uvcpp_db_status::OK;
  }

  /// 一列的值：时间型从绑定进来的 `MYSQL_TIME` 取，其余从字符串取。
  /// 注意时间型的 `data` 其实是 `&times[i]`，所以这里靠字段类型分派，
  /// 不靠指针内容。
  uvcpp_db_value value_from_column(const unsigned char* data, unsigned long len,
                                   const MYSQL_FIELD& field) {
    uvcpp_db_value v;
    if (is_binary_temporal(field.type)) {
      MYSQL_TIME t;
      std::memcpy(&t, data, sizeof(MYSQL_TIME));
      if (is_zero_time(t)) return uvcpp_db_value();
      const std::string text = format_time(t, field.type);
      if (field.type == MYSQL_TYPE_DATE) {
        v = uvcpp_db_value::date(text);
      } else if (field.type == MYSQL_TYPE_TIME) {
        v = uvcpp_db_value::time(text);
      } else {
        v = uvcpp_db_value::datetime(text);
      }
      v.set_native_type_name(mysql_type_name(field.type));
      return v;
    }
    if (is_byte_column(field)) {
      v = uvcpp_db_value::blob(std::string(
          reinterpret_cast<const char*>(data), static_cast<size_t>(len)));
      v.set_native_type_name(mysql_type_name(field.type));
      return v;
    }
    v = value_from_text(reinterpret_cast<const char*>(data), len, field.type,
                        &field);
    v.set_native_type_name(mysql_type_name(field.type));
    return v;
  }

  uvcpp_db_status simple_statement(const char* sql, std::string* err) {
    if (!conn_) {
      *err = "MySQL 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (api().mysql_query(conn_, sql) != 0) {
      *err = std::string("MySQL 执行失败（") + sql + "）：" + api().mysql_error(conn_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    MYSQL_RES* res = api().mysql_store_result(conn_);
    if (res) api().mysql_free_result(res);
    return uvcpp_db_status::OK;
  }

  MYSQL* conn_ = nullptr;
  int timeout_ms_ = 5000;
  bool in_transaction_ = false;
  std::string last_warning_;
};

std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_mysql() {
  return std::unique_ptr<uvcpp_db_driver>(new mysql_driver());
}

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE && UVCPP_DB_MYSQL_ENABLE

/**
 * @file src/db/uvcpp_db_oracle.cpp
 * @brief Oracle 后端：OCI，**运行时 `dlopen`**，不要求构建期有 Instant Client SDK。
 * @author zhuweiye
 * @version 1.0.0
 *
 * ## 这个后端为什么长这样
 *
 * Oracle 的官方 C 接口是 OCI（`libclntsh`）。它有三条与 mysql/pgsql 后端不同的
 * 硬约束，每一条都决定了下面的一处设计：
 *
 *   · **客户端库不可再分发。** Oracle Instant Client 的许可不允许随包发。所以本仓
 *     **不打包、不附带、不下载**任何 Oracle 二进制 —— 运行时只 `dlopen` 使用者自己
 *     装的那一份，或用 `UVCPP_DB_ORACLE_LIBRARY` 显式指的那一份。找不到就是
 *     `NO_DRIVER` + 一句写清了试过哪些库名的话，同一进程里别的后端照常。
 *   · **SDK 不是必需品。** Basic 包只给 `libclntsh.so`，不给 `oci.h`。所以符号表
 *     与常量都在 `uvcpp_db_oracle_api.h` 里自己声明，构建期**零依赖**：不装
 *     Instant Client 的开发机照样 `clone && cmake && make`。
 *   · **兼容到 11g 服务端。** 只用 11.1 就有的 OCI 调用，且服务端语法下限是
 *     11.2（没有 `OFFSET/FETCH`、没有 `IDENTITY`；分页用 `ROWNUM`）。见
 *     `uvcpp_db_oracle_api.h` 的清单与 `docs/db-oracle.md`。
 *
 * ## 三条实现上的取舍
 *
 * 1. **类型只走字符串通道**（`SQLT_CHR`）。`OCIDate` / `OCINumber` 是
 *    版本与平台敏感的结构体 —— 不碰它们，绑定与取值就都与客户端版本无关。代价是
 *    NUMBER 的精度取决于会话的 `NLS_NUMERIC_CHARACTERS` 与格式化，所以 `open()`
 *    里把几条 `NLS_*` 设成固定形状（见 `apply_session_settings`）。
 * 2. **`?` 占位符改写成 `:1..:n`。** 这是本模块跨后端的约定（调用方只写 `?`），
 *    OCI 的原生占位符是 `:n`。改写是保守扫描：单引号字符串内部不动，已经是
 *    `:n` 的不动。
 * 3. **降级成字符串的列不会静默截断。** 列宽先按 4000 字节定义，`fetch` 撞上
 *    `ORA-01406`（值被截断）时把缓冲放大再 `OCIStmtFetch2` 一次 —— OCI 的
 *    `OCI_ATTR_DATA_SIZE` 在真库上并没有给出长列的**真实**长度，所以这里按
 *    "撞上就重取"来兜底，而不是信一个查出来的数。
 *
 * ## 线程
 *
 * 与另几个后端同一条规矩：驱动本身不管线程，一个连接同一时刻一个线程用，那是
 * `uvcpp_db_client` 的锁在管。`OCIEnvNlsCreate` 用 `OCI_THREADED` 只是为了
 * "哪条线程创建的不重要"，不承诺并发。
 */

#include <db/uvcpp_db_driver.h>

#if UVCPP_DB_ENABLE && UVCPP_DB_ORACLE_ENABLE

#include "db/uvcpp_db_oracle_api.h"
#include "db/uvcpp_db_raw_internal.h"
#include "db/uvcpp_db_rich_types.h"
#include "db/uvcpp_db_runtime_load.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace uvcpp {
namespace db_detail {

namespace {

// ---------------------------------------------------------------------------
// 候选库名与加载
// ---------------------------------------------------------------------------

/// 候选名。带版本号的 soname 在前，无版本号的 `libclntsh.so` 在后 ——
/// 后者是 Basic 包给的软链接，只在 LD_LIBRARY_PATH 或 ld.so.conf 里指到了
/// Instant Client 目录时才找得到；前者（`.so.23.1` 那一串）是包本身带的文件。
///
/// Windows 侧 `libclntsh` 不存在：那里客户端叫 `oci.dll`，
/// `oraociei*.dll` 是 Instant Client **Basic Light** 的合并包（一个 DLL 里含全部
/// 符号），两种都要试 —— 只装 Basic Light 的机器上只有后一个。
const char* const kClientLibraryNames[] = {
#if defined(_WIN32)
    "oci.dll",
    "oraociei23.dll",
    "oraociei21.dll",
    "oraociei19.dll",
    "oraociei18.dll",
    "oraociei12.dll",
    "oraociei11.dll",
    nullptr
#elif defined(__APPLE__)
    "libclntsh.dylib",
    "libclntsh.dylib.23.1",
    "libclntsh.dylib.21.1",
    "libclntsh.dylib.19.1",
    "libclntsh.dylib.18.1",
    "libclntsh.dylib.12.1",
    "libclntsh.dylib.11.1",
    nullptr
#else
    "libclntsh.so",
    "libclntsh.so.23.1",
    "libclntsh.so.21.1",
    "libclntsh.so.19.1",
    "libclntsh.so.18.1",
    "libclntsh.so.12.1",
    "libclntsh.so.11.1",
    nullptr
#endif
};

/// 加载失败时那句话的**后半段**：两条出路。单独拎出来是因为
/// `tests/functional/db_oracle_nodrv_func.cpp` 要按原文断言它 —— 使用者排障
/// 第一步看的就是这句。
const char* const kInstallHint =
    "。本仓**不打包、不附带、不下载** Oracle 任何二进制：请自行安装 Oracle "
    "Instant Client（Basic 或 Basic Light 即可），或设置环境变量 "
    "UVCPP_DB_ORACLE_LIBRARY 指向 libclntsh 的完整路径。只用别的后端时不用管"
    "这一条。";

bool bind_api(void* handle, oracle_api* t, const char** missing) {
#define UVCPP_DB_ORACLE_BIND(name)                                        \
  t->name = reinterpret_cast<decltype(t->name)>(                          \
      uvcpp_db_lookup_symbol(handle, #name));                             \
  if (t->name == nullptr) {                                               \
    *missing = #name;                                                     \
    return false;                                                         \
  }
  UVCPP_DB_ORACLE_SYMBOLS(UVCPP_DB_ORACLE_BIND)
#undef UVCPP_DB_ORACLE_BIND
  return true;
}

struct api_state {
  oracle_api table;
  bool ok;
  std::string loaded_name;
  std::string error;
};

api_state load_client_api() {
  api_state st;
  st.ok = false;

  std::string tried;
  void* handle = uvcpp_db_open_client_library(kClientLibraryNames,
                                              "UVCPP_DB_ORACLE_LIBRARY", &tried,
                                              &st.loaded_name);
  if (handle == nullptr) {
    st.error = "加载 Oracle 客户端库（libclntsh）失败，试过这些名字都没打开：" +
               tried + kInstallHint;
    return st;
  }

  const char* missing = nullptr;
  if (!bind_api(handle, &st.table, &missing)) {
    st.error = "Oracle 客户端库 " + st.loaded_name + " 里缺少符号 " + missing +
               " —— 版本太旧或不是一套完整的 Instant Client。";
    return st;
  }
  st.ok = true;
  return st;
}

api_state& api_state_singleton() {
  // 第一次真要用 Oracle 时才加载，不是加载这份库的时候。失败只算一次：
  // 环境变量在进程内的第二次 `open()` 上不会再生效（句柄永不释放，理由见
  // `uvcpp_db_runtime_load.h`），所以"第一次失败、第二次换条路"是不会发生的。
  static api_state st = load_client_api();
  return st;
}

}  // namespace

const oracle_api& uvcpp_db_oracle_api() { return api_state_singleton().table; }

const std::string& uvcpp_db_oracle_load_error() {
  return api_state_singleton().error;
}

namespace {

const oracle_api& api() { return uvcpp_db_oracle_api(); }

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

/// SQL 摘要，进报错信息用。整条 SQL 可能上万字符，留前 120 字足够定位。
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

/// `RAW` 列走字符串通道时，OCI 给的是**十六进制文本**（`0001FEFF`），绑定时
/// 也按它解释。所以二进制列的往返要在这一层做一次 hex 编解码 —— 这是"只用
/// 字符串通道"的直接代价，写在这里而不是藏进调用方。
///
/// 数据本身没有精度损失：每个字节恰好两个 hex 字符，`RAW(n)` 的声明长度是
/// 字节数，hex 形态是 `2n` 字符，仍在本模块 4000 字节的初始列宽之内
/// （`RAW(2000)` 正好 4000）。
std::string hex_encode(const std::string& bytes) {
  static const char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (size_t i = 0; i < bytes.size(); ++i) {
    const unsigned char b = static_cast<unsigned char>(bytes[i]);
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0F]);
  }
  return out;
}

/// hex 文本 -> 字节。非法字符按"这一格不是 RAW"处理：返回 false，调用方退回
/// 原文（宁可让调用方看见 `0001FEFF` 这种文本，也不静默丢字节）。
bool hex_decode(const std::string& text, std::string* out) {
  if (text.size() % 2 != 0) return false;
  out->clear();
  out->reserve(text.size() / 2);
  for (size_t i = 0; i < text.size(); i += 2) {
    const auto nib = [](char c) -> int {
      if (c >= '0' && c <= '9') return c - '0';
      if (c >= 'a' && c <= 'f') return c - 'a' + 10;
      if (c >= 'A' && c <= 'F') return c - 'A' + 10;
      return -1;
    };
    const int hi = nib(text[i]);
    const int lo = nib(text[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out->push_back(static_cast<char>(hi * 16 + lo));
  }
  return true;
}

// ---------------------------------------------------------------------------
// 字段级 LOB 用的小工具
// ---------------------------------------------------------------------------

std::string upper_ascii(std::string text) {
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] >= 'a' && text[i] <= 'z') {
      text[i] = static_cast<char>(text[i] - 'a' + 'A');
    }
  }
  return text;
}

/// 简单的 SQL 标识符（`[A-Za-z_][A-Za-z0-9_$#]*`）**原样**发出，交给服务端按
/// Oracle 的规矩折成大写；含其它字符时才加双引号。
///
/// 为什么不一律加引号：`CREATE TABLE t (data BLOB)` 建出来的列名是 `DATA`，
/// 而 `"data"` 是另一个（不存在的）列。一律加引号会让**未加引号的**建表语句
/// 与 blob API 对不上 —— 而那是绝大多数用法。反过来的代价是：用引号建出来的
/// 小写混合名字在 blob API 里要写成大写（文档里写明）。
bool is_simple_sql_id(const std::string& name) {
  if (name.empty()) return false;
  const char first = name[0];
  const bool first_ok = (first >= 'A' && first <= 'Z') ||
                        (first >= 'a' && first <= 'z') || first == '_';
  if (!first_ok) return false;
  for (size_t i = 0; i < name.size(); ++i) {
    const char c = name[i];
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '$' || c == '#';
    if (!ok) return false;
  }
  return true;
}

std::string sql_identifier(const std::string& name) {
  if (is_simple_sql_id(name)) return name;
  std::string out;
  out.reserve(name.size() + 2);
  out.push_back('"');
  for (size_t i = 0; i < name.size(); ++i) {
    if (name[i] == '"') out.push_back('"');
    out.push_back(name[i]);
  }
  out.push_back('"');
  return out;
}

/// UTF-8 码点数（也就是"用户眼里的字符数"）。`DBMS_LOB.GETLENGTH` **不**是
/// 这个数 —— 见 `utf16_units`。
size_t utf8_length(const std::string& text) {
  size_t n = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    if ((static_cast<unsigned char>(text[i]) & 0xC0u) != 0x80u) ++n;
  }
  return n;
}

/// UTF-16 码元数。**`DBMS_LOB.SUBSTR` 的 amount/offset 与 `WRITEAPPEND` 的
/// amount，以及 `DBMS_LOB.GETLENGTH` 的 CLOB 读数，用的都是这个单位** ——
/// 本机 19c + AL32UTF8 实测：一个 4 字节 emoji 算 **2**，一个 3 字节中文算 1。
/// 把 amount 按 UTF-8 码点数给（`LENGTH(?)` 在 SQL 里给的就是码点数）会**少写
/// 一半**：1000 个 emoji 只落进去 500 个，而且**不报错**。
///
/// 实现：4 字节首字节（`11110xxx`）的码点算 2，其余每个码点算 1。
size_t utf16_units(const std::string& text) {
  size_t n = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    if ((c & 0xC0u) == 0x80u) continue;  // 续字节
    ++n;
    if ((c & 0xF8u) == 0xF0u) ++n;  // 4 字节 UTF-8 = 一个代理对 = 2 个码元
  }
  return n;
}

/// 从 `from` 开始最多取 `max_bytes` 字节，且**不切断** UTF-8 码点。返回长度；
/// 0 表示 `from >= text.size()` 或这一步连一个完整码点都放不下。
///
/// 调用方要拿它切**绑定**（一个 `WRITEAPPEND` 的文本），所以只保证"切在码点
/// 边界上"，不保证"把能取的全取完"：`from` 处若是一个 4 字节字符而只剩 3 字节
/// 的额度，返回 0（让外层再开一个绑定），而不是切一半。
size_t utf8_piece(const std::string& text, size_t from, size_t max_bytes) {
  if (from >= text.size() || max_bytes == 0) return 0;
  // 从 `from` 起按码点走，走满 `max_bytes` 为止。
  size_t pos = from;
  while (pos < text.size()) {
    const unsigned char b = static_cast<unsigned char>(text[pos]);
    size_t step = 1;
    if ((b & 0x80u) == 0) {
      step = 1;
    } else if ((b & 0xE0u) == 0xC0u) {
      step = 2;
    } else if ((b & 0xF0u) == 0xE0u) {
      step = 3;
    } else if ((b & 0xF8u) == 0xF0u) {
      step = 4;
    } else {
      step = 1;  // 非法首字节：按单字节走，交给服务端去拒
    }
    if (pos + step > from + max_bytes) break;  // 这一步放不下
    if (pos + step > text.size()) break;       // 文本尾巴不完整
    pos += step;
  }
  return pos - from;
}

/// `text` 里完整的 UTF-8 前缀长度（尾部不足一个码点的字节不算）。写入时用
/// 它把"这一轮读到的字节"与"下一轮"接起来：`chunk_size` 是字节数，一般
/// **不会**正好落在码点边界上（65536 对 3 字节字符就是半个字）。
size_t utf8_complete_prefix(const std::string& text) {
  return utf8_piece(text, 0, text.size());
}

/// 把服务端那句错误翻成人话。只认两条与 LOB API 直接相关的：
///
///   * `ORA-01403` —— `SELECT … INTO` 没找到行（ROWID 不对，或者行被删了）；
///   * `ORA-20001` —— 本后端自己 `RAISE_APPLICATION_ERROR` 的"LOB 定位器是 NULL"。
///
/// 其余原样带回去 —— 猜错误原因比不猜更糟。
std::string lob_error_text(const std::string& oracle_text,
                           const std::string& row_key) {
  if (oracle_text.find("ORA-01403") != std::string::npos) {
    return "找不到 ROWID = [" + row_key + "] 的行（行被删了，或者 ROWID 抄错了）";
  }
  if (oracle_text.find("ORA-20001") != std::string::npos) {
    return "行 [" + row_key + "] 的 LOB 定位器是 NULL；先用 EMPTY_BLOB() / "
           "EMPTY_CLOB() 把这一格初始化成空 LOB 再写（write_blob 不会替你建行）";
  }
  return oracle_text;
}

/// OCI 的返回码是"成功"吗。`OCI_SUCCESS_WITH_INFO` 也算 —— 那是警告
/// （比如列值被截断到声明长度），而 truncation 由调用点单独判。
bool oci_ok(oci_sword rc) {
  return rc == kOciSuccess || rc == kOciSuccessWithInfo;
}

/// 把错误句柄上的**第一**条记录拼成 `ORA-xxxxx: message`。
///
/// 只取第一条：OCI 的 `OCIErrorGet` 是**顺序读取**的（读一次前进到下一条），
/// 而这里每个错误路径只报一次；要位置信息就多读一次（`OCIErrorGet` 的第 6 参
/// 是 `record_no`，接近 1 的那条带 `sqlerrm`，靠后的那条常常只带位置）。
std::string oci_error_text(OCIError* err) {
  oci_text buf[1024];
  oci_sb4 code = 0;
  std::memset(buf, 0, sizeof(buf));
  const oci_sword rc =
      api().OCIErrorGet(err, 1, nullptr, &code, buf, sizeof(buf) - 1, 2);
  if (rc != 0 || code == 0) return std::string();
  // 报错文本**末尾带换行**（`ORA-00942: table or view does not exist\n`），23c
  // 起后面还跟一行 `Help: https://...`。本模块的 last_error 是一句话，取到第一
  // 个换行为止：后半截是文档链接，不是错误原因。
  //
  // 编号用 **5 位零填充**（`ORA-00900`）：Oracle 自己的文本与文档都是这个形状，
  // 而 `std::to_string(900)` 给的是 `ORA-900` —— 两者在日志里对不上，按前缀认
  // 错误码的地方（`is_prepare_class_error`）也会失效。
  char head[32];
  uvcpp_snprintf(head, sizeof(head), "ORA-%05ld: ", static_cast<long>(code));
  std::string out(head);
  for (size_t i = 0; i < sizeof(buf) && buf[i] != '\0' && buf[i] != '\n' &&
                 buf[i] != '\r';
       ++i) {
    out.push_back(buf[i]);
  }
  while (!out.empty() && out[out.size() - 1] == ' ') out.erase(out.size() - 1);
  return out;
}

/// OCI 的"对象不存在 / 无权限"一族里，哪些该报成 PREPARE_FAILED。
///
/// 契约要的是「语句准备失败」——语法错、表/列不存在。OCI 里它们统一在
/// `OCIStmtPrepare` 或第一次 `OCIStmtExecute` 时以 ORA-00900（非法语句）、
/// ORA-00942（表或视图不存在）、ORA-00904（标识符无效）、ORA-01722（无效数字）
/// 这些回来；`ORA-` 前缀天然说明"语句本身有问题"，与"执行期约束冲突"
/// （ORA-00001 唯一键冲突、ORA-02291 外键）区分开。
bool is_prepare_class_error(const std::string& text) {
  static const char* const kCodes[] = {"ORA-00900", "ORA-00904", "ORA-00942",
                                      "ORA-00933", "ORA-01722", "ORA-01747"};
  for (size_t i = 0; i < sizeof(kCodes) / sizeof(kCodes[0]); ++i) {
    if (text.compare(0, std::strlen(kCodes[i]), kCodes[i]) == 0) return true;
  }
  return false;
}

/// `?` -> `:1..:n`。
///
/// 规矩（与 `docs/db-oracle.md` 一致）：
///   · 单引号字符串内部一律不动（`'?'` 里的问号是数据，不是占位符）；
///   · `''` 是字符串里的转义单引号，不结束字符串；
///   · `::`（Oracle 的类型转换）与已经是 `:n` 的**不动** —— 后者让调用方
///     能直接写 OCI 原生占位符；
///   · 双引号标识符（`"a?b"`）里的问号也不动。
///
/// 返回改写后的 SQL 与占位符个数。扫描是保守的：**不认识就按原文走**，
/// 不改写比改错值钱（改错是静默绑错参数，不改至少是服务端报错）。
struct rewritten_sql {
  std::string text;
  size_t placeholders;
};

rewritten_sql rewrite_placeholders(const std::string& sql) {
  rewritten_sql out;
  out.text.reserve(sql.size() + 8);
  out.placeholders = 0;
  bool in_single = false;
  bool in_double = false;
  for (size_t i = 0; i < sql.size(); ++i) {
    const char c = sql[i];
    if (in_single) {
      out.text.push_back(c);
      if (c == '\'') {
        // `''` 是字符串里的一个单引号，不结束字符串。
        if (i + 1 < sql.size() && sql[i + 1] == '\'') {
          out.text.push_back(sql[i + 1]);
          ++i;
        } else {
          in_single = false;
        }
      }
      continue;
    }
    if (in_double) {
      out.text.push_back(c);
      if (c == '"') in_double = false;
      continue;
    }
    if (c == '\'') {
      in_single = true;
      out.text.push_back(c);
      continue;
    }
    if (c == '"') {
      in_double = true;
      out.text.push_back(c);
      continue;
    }
    if (c == '?' ) {
      ++out.placeholders;
      out.text.push_back(':');
      out.text.append(std::to_string(out.placeholders));
      continue;
    }
    if (c == ':') {
      // 已经是 `:n` 的保持原样，且把它也算作一个占位符，免得后面 `?` 的编号
      // 与它撞车（OCI 按**出现顺序**给绑定编位置，撞号的绑定会覆盖）。
      size_t j = i + 1;
      while (j < sql.size() && sql[j] >= '0' && sql[j] <= '9') ++j;
      if (j > i + 1) {
        const long existing = std::strtol(sql.substr(i + 1, j - i - 1).c_str(),
                                         nullptr, 10);
        if (existing > static_cast<long>(out.placeholders)) {
          out.placeholders = static_cast<size_t>(existing);
        }
        out.text.append(sql, i, j - i);
        i = j - 1;
        continue;
      }
      // `::`（类型转换）原样保留；单个冒号也原样（OCI 会自己报无效绑定）。
      out.text.push_back(c);
      continue;
    }
    out.text.push_back(c);
  }
  return out;
}

UVCPP_CONSTEXPR size_t kInitialColumnBytes = 4000;
/// 截断重取的上限。OCI 的字符串通道对 `VARCHAR2(32767)` 以上的列报
/// `ORA-01406`；再大就是 LOB 了（二期），这里不去试。
UVCPP_CONSTEXPR size_t kMaxColumnBytes = 1024 * 1024;

// ---------------------------------------------------------------------------
// 字段级 LOB 的几条服务端硬上限（本机 19c ORCLPDB 实测，2026-12-13）
// ---------------------------------------------------------------------------
//
// 本后端的 11g 兼容承诺禁 `OCILob*`，字段级 LOB 只能走 SQL 层的
// `DBMS_LOB.*` + `SUBSTR`/`HEXTORAW`。这条路被 OCI 的**字符串通道**卡住，
// 每一条上限都是量出来的，不是拍的：
//
//   * `DBMS_LOB.SUBSTR` 在 **SQL 里**的返回值最大 4000 **字节**
//     （`VARCHAR2` 的 SQL 上限）。BLOB 按字节：`SUBSTR(b, 2001, 1)` 直接
//     `ORA-06502`；CLOB 按**字符**取、按字节算容量：ASCII 4000 个字符可以，
//     中文 1333 个字符（3999 字节）可以，1340 个（4020 字节）就不行，
//     所以一个固定 amount 没法对所有字符宽度都取满 —— 按字节判、拿不到就
//     退半个 amount 重取（见 `read_blob`）。
//   * 绑进 `HEXTORAW(?)` 的文本最长 **32766** 个字符（BLOB 一次 16383 字节）。
//     32768 字符直接 `ORA-01460`；PL/SQL 里 `VARCHAR2(32767)` 的变量能拿到
//     32767 字符，但绑定的入口（OCI 的 `alen` 是 `ub2`，32767 是它的上限）
//     在 32768 上就过不去了。
//   * CLOB 的 `WRITEAPPEND` 一个绑定最多 **32767 字节**，超了**静默截到
//     65535 字节**（实测写 200000 字节进去、`GETLENGTH` 报 65535）—— 所以
//     最后一个 CLOB 块也必须 ≤ 32767 字节，不能靠"服务端会报错"兜底。
//
// 这三条决定了分块的形状：**一个 bind 最多 32767 字节**、**一次 SELECT 最多
// 拿回 4000 字节**，而 `write_blob()` 的 `chunk_size` 是调用方的（默认 64 KiB），
// 所以实现里把 `chunk_size` 再切一次（`chunk_size` 只是**上界**，两次切都
// 不改变语义，只改变读回时的往返次数）。
UVCPP_CONSTEXPR size_t kLobSqlSubstrBytes = 2000;   // BLOB：SQL 里 SUBSTR 的字节上限
UVCPP_CONSTEXPR size_t kLobBindBytes = 16383;       // 一个 HEXTORAW 绑定最多这么多字节
UVCPP_CONSTEXPR size_t kLobClobBindBytes = 32767;   // CLOB 一个绑定最多这么多字节
/// BLOB 读：一轮 `CONNECT BY` 取回多少个 `SUBSTR` 片段。SQL 的 SELECT 列表能
/// 放下的 `VARCHAR2` 总量是 4000 字节/列，返回多**行**不受这个限制；16 行
/// （32 KiB）一轮把 8 MiB 的往返压到 256 次。再大只是把 IN 表撑长，收益递减。
UVCPP_CONSTEXPR size_t kLobReadBatch = 16;
/// CLOB 读：一个 `SUBSTR` 的 **字符** 上限（按最宽 4 字节/字符算，保证
/// 4000 字节以内）。拿回来不足 `chunk` 字节时减半重取 —— 见 `read_blob`。
UVCPP_CONSTEXPR size_t kLobClobChars = 1000;

/// `call()` 的 OUT 文本 → 值。只按文本内容分：整数形态 → INT64、带小数点/指数
/// → DOUBLE、其余 → TEXT。`DATE` 的 OUT 参数会以会话 NLS 的文本形态进来
/// （`YYYY-MM-DD HH24:MI:SS`），落进 TEXT —— 这是"只用字符串通道"的直接后果，
/// 写进文档而不是假装能把它还原成 DATETIME。
uvcpp_db_value call_out_value(const std::string& text) {
  if (text.empty()) return uvcpp_db_value(std::string());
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

}  // namespace

// ---------------------------------------------------------------------------
// 驱动
// ---------------------------------------------------------------------------

class oracle_driver : public uvcpp_db_driver {
 public:
  oracle_driver() {}
  ~oracle_driver() { close(); }

  const char* name() const { return "oracle"; }
  bool is_open() const { return svc_ != nullptr; }

  uvcpp_db_status open(const uvcpp_db_url& url, std::string* err) {
    // 客户端库没到手就没什么可做的了。报的是加载那句人话，不是"连接失败"。
    const std::string& load_error = uvcpp_db_oracle_load_error();
    if (!load_error.empty()) {
      *err = load_error;
      return uvcpp_db_status::NO_DRIVER;
    }
    close();

    if (url.host.empty()) {
      *err = "Oracle 连接串缺主机名（oracle://user:pass@host:port/service）";
      return uvcpp_db_status::BAD_URL;
    }
    if (url.database.empty()) {
      *err = "Oracle 连接串缺服务名（oracle://user:pass@host:port/service）";
      return uvcpp_db_status::BAD_URL;
    }

    // ENV 与 ERROR 每个连接各一份。`OCI_THREADED` 让句柄可以被不同线程创建与
    // 使用；字符集**显式**给 AL32UTF8（873）：不给的话客户端按 `NLS_LANG` 走，
    // 中文在非 UTF-8 的 NLS_LANG 下会静默乱码，而本库内部一律 UTF-8。
    oci_sword rc = api().OCIEnvNlsCreate(
        &env_, kOciThreaded, nullptr, nullptr, nullptr, nullptr, 0, nullptr,
        kOciCharsetAl32Utf8, kOciCharsetAl32Utf8);
    if (!oci_ok(rc)) {
      *err = "分配 Oracle 环境句柄失败（OCIEnvNlsCreate）";
      release_all();
      return uvcpp_db_status::NO_DRIVER;
    }
    rc = api().OCIHandleAlloc(env_, reinterpret_cast<void**>(&err_), kOciHtypeError,
                              0, nullptr);
    if (!oci_ok(rc)) {
      *err = "分配 Oracle 错误句柄失败（OCIHandleAlloc）";
      release_all();
      return uvcpp_db_status::NO_DRIVER;
    }

    const std::string dbname = build_dbname(url);
    // `OCILogon2` 的第 1 参是 ENV，第 3 参才是 OCISvcCtx** —— 顺序与
    // `OCILogon` 不同（后者是 `OCISvcCtx**, OCIError*, OCIEnv*`）。拿反了
    // 返回 `OCI_INVALID_HANDLE`，而 `OCIErrorGet` 一条记录都没有，症状是
    // "登录失败但没有任何原因"。签名见 `uvcpp_db_oracle_api.h`。
    rc = api().OCILogon2(env_, err_, &svc_,
                         reinterpret_cast<const oci_text*>(url.user.c_str()),
                         static_cast<oci_ub4>(url.user.size()),
                         reinterpret_cast<const oci_text*>(url.password.c_str()),
                         static_cast<oci_ub4>(url.password.size()),
                         reinterpret_cast<const oci_text*>(dbname.c_str()),
                         static_cast<oci_ub4>(dbname.size()), 0);
    if (!oci_ok(rc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 登录失败" + redact_suffix(url) + "：" +
             (why.empty() ? std::string("OCI 没给出原因（检查主机/端口/服务名）")
                          : why);
      release_all();
      return uvcpp_db_status::OPEN_FAILED;
    }

    apply_session_settings();
    return uvcpp_db_status::OK;
  }

  void close() {
    if (svc_ != nullptr) {
      api().OCILogoff(svc_, err_);  // 有活动事务时服务端自己回滚，不必先 ROLLBACK
      svc_ = nullptr;
    }
    release_all();
    in_transaction_ = false;
  }

  uvcpp_db_status ping(std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // 真发一次往返（`OCIPing`，11.1 起有），不是只看本地句柄非空。
    const oci_sword rc = api().OCIPing(svc_, err_, 0);
    if (!oci_ok(rc)) {
      *err = "Oracle ping 失败：" + oci_error_text(err_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status query(const std::string& sql,
                        const std::vector<uvcpp_db_value>& params,
                        uvcpp_db_table* out, std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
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

    stmt_holder st(this);
    if (!st.valid()) {
      *err = "分配 Oracle 语句句柄失败：" + oci_error_text(err_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const rewritten_sql rewritten = rewrite_placeholders(sql);
    if (rewritten.placeholders != params.size()) {
      *err = "参数个数对不上：SQL 里 " + std::to_string(rewritten.placeholders) +
             " 个占位符，传了 " + std::to_string(params.size()) + " 个";
      return uvcpp_db_status::BIND_FAILED;
    }

    uvcpp_db_status status = prepare(st.stmt, rewritten.text, err);
    if (!uvcpp_db_ok(status)) return status;

    if (!params.empty()) {
      status = bind_all(st.stmt, params, err);
      if (!uvcpp_db_ok(status)) return status;
    }

    // **先执行（iters=0，打开游标但不取行）、再 define、再 fetch**。这是 OCI
    // 在"执行前拿不到列描述符"时的唯一正确次序：`OCIParamGet` 要在
    // `OCIStmtExecute` 之后才给列，而 define 必须在 fetch 之前完成 —— 顺序
    // 倒过来的两种写法都实测过：
    //   · iters=1 再 define：`OCIStmtExecute` 当场 `ORA-24374`（define not
    //     done before fetch or execute and fetch）；
    //   · iters=0 + define + fetch：正确，第一行由 `OCIStmtFetch2` 取。
    //
    // DML/DDL 给 0 会被服务端拒绝（`ORA-24333: zero iteration count`），所以
    // 先按 0 试，撞上 24333 再按 1 重试 —— "这是不是 SELECT"在执行前问不出来
    // （`OCI_ATTR_STMT_TYPE` 在 23c 客户端上直接段错误），只能按结果判。
    oci_sword rc = api().OCIStmtExecute(svc_, st.stmt, err_, 0, 0, nullptr,
                                        nullptr, 0);
    if (!oci_ok(rc) && oci_error_text(err_).find("ORA-24333") !=
                            std::string::npos) {
      rc = api().OCIStmtExecute(svc_, st.stmt, err_, 1, 0, nullptr, nullptr, 0);
    }
    if (!oci_ok(rc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 执行失败：" + why + "（SQL：" + sql_brief(sql) + "）";
      return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                         : uvcpp_db_status::EXEC_FAILED;
    }

    status = fetch_all(st.stmt, out, err);
    if (!uvcpp_db_ok(status)) return status;

    // 另几个后端的 query() 不带 affected_rows，这里也不带 —— 套件钉的是
    // "同一份操作在多个后端得到同一份结果"，单独多填一项就会破。
    return uvcpp_db_status::OK;
  }

  /// 逐行流式查询：不把整份结果集收进 `uvcpp_db_table`，每取到一行就交给
  /// 回调。列的 describe/define 与 `query()` 走**同一段**（`describe_and_define`），
  /// 两边的取值规则因此不会分叉。
  ///
  /// 回调返回 `false` 立刻停：剩余行不再 fetch，返回 `OK`，连接仍然可用
  /// （`stmt_holder` 在作用域结束处释放语句句柄）。
  ///
  /// 一处**有意的限制**：行缓冲按列的声明宽度（`OCI_ATTR_DATA_SIZE`）初始分配，
  /// 流式过程中撞上 `ORA-01406`（值比缓冲长）不回退重取 —— 已经交给回调的行
  /// 不可能"收回"，重来一遍会把同一批行重复投递。这种情况报 `EXEC_FAILED`
  /// 并提示改用 `query()`（它走 `refetch_after_truncation`，代价是重新拉一遍）。
  uvcpp_db_status query_stream(const std::string& sql,
                              const std::vector<uvcpp_db_value>& params,
                              const uvcpp_db_row_stream_callback& on_row,
                              std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!on_row) {
      *err = "query_stream() 的回调是空的";
      return uvcpp_db_status::MISUSE;
    }

    stmt_holder st(this);
    if (!st.valid()) {
      *err = "分配 Oracle 语句句柄失败：" + oci_error_text(err_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const rewritten_sql rewritten = rewrite_placeholders(sql);
    if (rewritten.placeholders != params.size()) {
      *err = "参数个数对不上：SQL 里 " + std::to_string(rewritten.placeholders) +
             " 个占位符，传了 " + std::to_string(params.size()) + " 个";
      return uvcpp_db_status::BIND_FAILED;
    }

    uvcpp_db_status status = prepare(st.stmt, rewritten.text, err);
    if (!uvcpp_db_ok(status)) return status;
    if (!params.empty()) {
      status = bind_all(st.stmt, params, err);
      if (!uvcpp_db_ok(status)) return status;
    }

    // 次序同 `query()`：iters=0 打开游标 → describe/define → 逐行 fetch。
    // DML 给 0 会被拒绝（`ORA-24333`），按 1 重试一次。
    oci_sword rc = api().OCIStmtExecute(svc_, st.stmt, err_, 0, 0, nullptr,
                                        nullptr, 0);
    if (!oci_ok(rc) && oci_error_text(err_).find("ORA-24333") !=
                            std::string::npos) {
      rc = api().OCIStmtExecute(svc_, st.stmt, err_, 1, 0, nullptr, nullptr, 0);
    }
    if (!oci_ok(rc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 执行失败：" + why + "（SQL：" + sql_brief(sql) + "）";
      return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                         : uvcpp_db_status::EXEC_FAILED;
    }

    std::vector<std::string> names;
    status = describe_and_define(st.stmt, &names, err);
    if (!uvcpp_db_ok(status)) return status;
    if (columns_.empty()) return uvcpp_db_status::OK;  // 零列：没有结果集

    for (;;) {
      rc = api().OCIStmtFetch2(st.stmt, err_, 1, kOciFetchNext, 0, 0);
      if (rc == kOciNoData) return uvcpp_db_status::OK;
      if (!oci_ok(rc)) {
        const std::string why = oci_error_text(err_);
        if (why.compare(0, 8, "ORA-01406") == 0) {
          *err = "Oracle 流式查询遇到超长列（ORA-01406）：行缓冲已按声明宽度"
                 "分配，仍不够。改行到 query() 整表取回（它会放大缓冲后重取）。";
          return uvcpp_db_status::EXEC_FAILED;
        }
        *err = "Oracle 取行失败：" + why;
        return uvcpp_db_status::EXEC_FAILED;
      }

      uvcpp_db_row row;
      build_columns_row(&row);
      if (!on_row(names, row)) return uvcpp_db_status::OK;  // 回调叫停
    }
  }

  // ---- 字段级 LOB（11g 兼容：不准用 OCILob*，走 DBMS_LOB）----
  //
  // 整数 rowid 在这家没有意义：Oracle 的行键是 ROWID 字符串。整数重载转成
  // **十进制字符串**后走同一条路 —— 那条路会在查行长时找不到行，**不会**
  // 把整数当 ROWID 去猜（猜出来的 ROWID 可能正好命中另一行）。
  uvcpp_db_status read_blob(
      const std::string& schema, const std::string& table,
      const std::string& column, int64_t rowid,
      const uvcpp_db_blob_chunk_writer& on_chunk,
      const uvcpp_db_blob_options& options, std::string* err) {
    return read_blob(schema, table, column, std::to_string(rowid), on_chunk,
                     options, err);
  }

  uvcpp_db_status write_blob(
      const std::string& schema, const std::string& table,
      const std::string& column, int64_t rowid, uint64_t total_bytes,
      const uvcpp_db_blob_chunk_reader& reader,
      const uvcpp_db_blob_options& options, std::string* err) {
    return write_blob(schema, table, column, std::to_string(rowid),
                      total_bytes, reader, options, err);
  }

  /// 字段级 LOB 读：SQL 层 `DBMS_LOB.GETLENGTH` + `DBMS_LOB.SUBSTR`。
  ///
  /// ## BLOB（按字节）
  ///
  /// 一条 `CONNECT BY` 取回 `kLobReadBatch` 个 2000 字节片段（一次往返
  /// 32 KiB），偏移按**拿回来的字节数**推进 —— 服务端短读只出现在尾巴上，
  /// 那时下一轮自然就是空。
  ///
  /// ## CLOB（按 UTF-8 字节切，按码点推进）
  ///
  /// 这里的单位是**量出来的**，不是照文档写的：
  ///
  ///   * `DBMS_LOB.SUBSTR(c, n, off)` 里 `n` 与 `off` 的计量单位是**字符**
  ///     （中文 3 字节算 1 个），但一个 4 字节字符（emoji）算 **2 个**——
  ///     Oracle 的 CLOB 内部按 UTF-16 单元存，`LENGTH(c)` 对 1000 个 emoji
  ///     报 2000。所以偏移**不能**用"UTF-8 码点数"推，只能用服务端回报的
  ///     `LENGTH(SUBSTR(...))` 推。
  ///   * 一条 SQL 里 `SUBSTR` 的返回值有 4000 **字节**上限（`VARCHAR2` 的
  ///     SQL 上限）。1333 个中文（3999 字节）可以，1334 个（4002）不行；
  ///     4 字节字符同理。所以做法是：先 `DBMS_LOB.SUBSTR(c, 32767, off)` 取
  ///     到上限（不依赖字符宽度），再 `SUBSTR(…, 1, chunk)` 按**字节**夹，
  ///     让 SQL 自己切在合法边界上，然后 `LENGTH` 数实际拿到的字符数。
  ///     一轮 SQL 仍然只有一条，只是每片的上限由服务端决定。
  ///   * 回调看到的块因此可能比 `chunk_size` 小（最坏是 4000 字节），但
  ///     **不会**被切成半个码点，也**不会**漏字：偏移永远按服务端报的字符数
  ///     推进，直到 `GETLENGTH` 走完。
  ///
  /// 回调返回 false 立即停、返回 OK（与别的后端同一条）。
  uvcpp_db_status read_blob(
      const std::string& schema, const std::string& table,
      const std::string& column, const std::string& row_key,
      const uvcpp_db_blob_chunk_writer& on_chunk,
      const uvcpp_db_blob_options& options, std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!on_chunk) {
      *err = "read_blob() 的块回调是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (table.empty() || column.empty()) {
      *err = "read_blob() 的表名或列名是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (row_key.empty()) {
      *err = "read_blob() 的行键是空串";
      return uvcpp_db_status::BAD_ARG;
    }

    std::string kind;
    uvcpp_db_status status = lob_column_kind(schema, table, column, &kind, err);
    if (!uvcpp_db_ok(status)) return status;
    const bool is_blob = kind == "BLOB";
    if (!is_blob && kind != "CLOB" && kind != "NCLOB") {
      *err = "列 " + table + "." + column + " 的类型是 " + kind +
             "，不是 BLOB/CLOB；字段级 LOB 只读这两种（RAW(n) 走 hex 通道）";
      return uvcpp_db_status::UNSUPPORTED;
    }

    const std::string from = lob_from(schema, table);
    const std::string col = sql_identifier(column);

    // 总长（`GETLENGTH`：BLOB 字节数 / CLOB 字符数）。这一条同时是"行存在
    // 与否"的判据：`SELECT … INTO` 找不到行就是 ORA-01403。
    int64_t total = 0;
    {
      uvcpp_db_table t;
      const uvcpp_db_status lst = query(
          "SELECT DBMS_LOB.GETLENGTH(" + col + ") FROM " + from +
              " WHERE ROWID = ?",
          {uvcpp_db_value(row_key)}, &t, err);
      if (!uvcpp_db_ok(lst)) {
        *err = "读 " + table + "." + column + " 的长度失败（ROWID [" + row_key +
               "]）：" + lob_error_text(*err, row_key);
        return lst;
      }
      if (t.row_count() == 0) {
        *err = "找不到 ROWID = [" + row_key + "] 的行（行被删了，或者 ROWID "
               "抄错了）";
        return uvcpp_db_status::EXEC_FAILED;
      }
      total = t.at(0, 0).is_null() ? 0 : t.at(0, 0).to_int64();
    }
    if (total <= 0) {
      if (err) err->clear();
      return uvcpp_db_status::OK;  // 空 LOB：一个块都不回调
    }

    const size_t chunk = options.chunk_size == 0 ? 64 * 1024 : options.chunk_size;
    uint64_t offset = 0;  // BLOB：字节；CLOB：服务端的"字符"（UTF-16 单元）

    if (is_blob) {
      const uint64_t total_u = static_cast<uint64_t>(total);
      while (offset < total_u) {
        const uint64_t left = total_u - offset;
        uint64_t rows = (left + kLobSqlSubstrBytes - 1) / kLobSqlSubstrBytes;
        if (rows > kLobReadBatch) rows = kLobReadBatch;
        const std::string sql =
            "SELECT LEVEL, DBMS_LOB.SUBSTR(" + col + ", ?, ? + (LEVEL - 1) * ?)"
            " FROM " + from + " WHERE ROWID = ? CONNECT BY LEVEL <= ?"
            " ORDER BY LEVEL";
        uvcpp_db_table t;
        status = query(sql,
                       {uvcpp_db_value(static_cast<int64_t>(kLobSqlSubstrBytes)),
                        uvcpp_db_value(static_cast<int64_t>(offset + 1)),
                        uvcpp_db_value(
                            static_cast<int64_t>(kLobSqlSubstrBytes)),
                        uvcpp_db_value(row_key),
                        uvcpp_db_value(static_cast<int64_t>(rows))},
                       &t, err);
        if (!uvcpp_db_ok(status)) {
          *err = "Oracle 读 BLOB 片段失败（" + table + "." + column +
                 "）：" + lob_error_text(*err, row_key);
          return status;
        }
        if (t.row_count() == 0) break;
        bool stopped = false;
        for (size_t r = 0; r < t.row_count(); ++r) {
          const uvcpp_db_value& v = t.at(r, 1);
          if (v.is_null() || v.bytes().empty()) {
            stopped = true;
            break;
          }
          if (!on_chunk(v.bytes().data(), v.bytes().size())) {
            if (err) err->clear();
            return uvcpp_db_status::OK;  // 回调叫停
          }
          offset += v.bytes().size();
        }
        if (stopped || offset >= total_u) break;
      }
    } else {
      // CLOB：一条 SQL 只取一个片段。`amount` 按**字符**算、返回值按**字节**
      // 限额 4000，所以先按 `chunk/4` 个字符（4 = 一个 UTF-8 码点最多几个
      // 字节）取；撞上 `ORA-06502` 说明这一片在字节上超了，减半重来。拿到的
      // 字节永远 ≤ `chunk`（`chunk` 只是上界），推进用的是服务端 `LENGTH`。
      const uint64_t total_chars = static_cast<uint64_t>(total);
      size_t chars_want = chunk / 4;
      if (chars_want == 0) chars_want = 1;
      while (offset < total_chars) {
        const std::string sql =
            "SELECT LENGTH(DBMS_LOB.SUBSTR(" + col + ", ?, ?)) AS CNT,"
            " DBMS_LOB.SUBSTR(" + col + ", ?, ?) AS PIECE"
            " FROM " + from + " WHERE ROWID = ?";
        uvcpp_db_table t;
        status = query(sql,
                       {uvcpp_db_value(static_cast<int64_t>(chars_want)),
                        uvcpp_db_value(static_cast<int64_t>(offset + 1)),
                        uvcpp_db_value(static_cast<int64_t>(chars_want)),
                        uvcpp_db_value(static_cast<int64_t>(offset + 1)),
                        uvcpp_db_value(row_key)},
                       &t, err);
        if (!uvcpp_db_ok(status) &&
            err->find("ORA-06502") != std::string::npos && chars_want > 1) {
          chars_want /= 2;
          continue;
        }
        if (!uvcpp_db_ok(status)) {
          *err = "Oracle 读 CLOB 片段失败（" + table + "." + column +
                 "）：" + lob_error_text(*err, row_key);
          return status;
        }
        if (t.row_count() == 0) break;
        const uvcpp_db_value& cnt = t.at(0, 0);
        const uvcpp_db_value& piece = t.at(0, 1);
        if (cnt.is_null() || cnt.to_int64() <= 0) break;
        if (piece.is_null() || piece.bytes().empty()) break;
        if (!on_chunk(piece.bytes().data(), piece.bytes().size())) {
          if (err) err->clear();
          return uvcpp_db_status::OK;  // 回调叫停
        }
        offset += static_cast<uint64_t>(cnt.to_int64());
      }
    }

    if (err) err->clear();
    return uvcpp_db_status::OK;
  }

  /// 字段级 LOB 写：`SELECT … FOR UPDATE` + `TRIM` + `WRITEAPPEND`，**一个
  /// reader 块一个 PL/SQL 块**；任何一句失败，块内已做的改动都不生效
  /// （PL/SQL 块是原子的，调用方拿到的列保持写之前的样子）。
  ///
  /// ## 形状是三条服务端上限逼出来的
  ///
  ///   * 每次 `write_blob()` 先把列 `TRIM` 成 0 —— 语义是**覆盖写**（与 SQLite
  ///     的"先 zeroblob(total) 再逐块覆盖"一致），不是追加；
  ///   * BLOB 一个 `HEXTORAW` 绑定最多 16383 字节（hex 32766 字符），CLOB 一个
  ///     绑定最多 32767 字节。`chunk_size`（默认 64 KiB）只是上界，实现把每块
  ///     再切成若干个 ≤ 上限的绑定，塞进**同一个** PL/SQL 块；
  ///   * CLOB 的 `WRITEAPPEND` 的 amount 按**字符**计（且 4 字节字符算 2 ——
  ///     与 `SUBSTR` 同一个单位），所以每一刀都落在 UTF-8 码点边界上之后，
  ///     amount 用 `LENGTH(<绑定>)` 现算，不在客户端猜。
  ///   * CLOB 的绑定字节数超 32767 会**静默截断到 65535**（写 200000 进去
  ///     `GETLENGTH` 报 65535），所以 32767 是硬切，不能靠服务端报错兜底。
  ///
  /// `total_bytes == 0` 也是"清空"，不是"不动"。
  uvcpp_db_status write_blob(
      const std::string& schema, const std::string& table,
      const std::string& column, const std::string& row_key,
      uint64_t total_bytes, const uvcpp_db_blob_chunk_reader& reader,
      const uvcpp_db_blob_options& options, std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!reader) {
      *err = "write_blob() 的块读取器是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (table.empty() || column.empty()) {
      *err = "write_blob() 的表名或列名是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (row_key.empty()) {
      *err = "write_blob() 的行键是空串";
      return uvcpp_db_status::BAD_ARG;
    }

    std::string kind;
    uvcpp_db_status status = lob_column_kind(schema, table, column, &kind, err);
    if (!uvcpp_db_ok(status)) return status;
    const bool is_blob = kind == "BLOB";
    if (!is_blob && kind != "CLOB" && kind != "NCLOB") {
      *err = "列 " + table + "." + column + " 的类型是 " + kind +
             "，不是 BLOB/CLOB；字段级 LOB 只写这两种（RAW(n) 走 hex 通道）";
      return uvcpp_db_status::UNSUPPORTED;
    }

    const std::string from = lob_from(schema, table);
    const std::string col = sql_identifier(column);
    const size_t chunk = options.chunk_size == 0 ? 64 * 1024 : options.chunk_size;
    const size_t bind_bytes = is_blob ? kLobBindBytes : kLobClobBindBytes;
    std::vector<char> buf(chunk);

    // 整次写入**一个事务**（调用方没开事务时；开了就跟随它的边界）。
    // 每块都自动提交的话，8 MiB 是 8.5 s，包一个事务是 4.3 s（本机实测）——
    // 差别全在提交次数上。失败时由这里回滚：一次 `write_blob` 要么整列换掉，
    // 要么一行不动，不会留下"前几块写进去了"的半成品。
    bool own_txn = false;
    if (!in_transaction_) {
      const uvcpp_db_status bst = begin(err);
      if (!uvcpp_db_ok(bst)) return bst;
      own_txn = true;
    }
    struct txn_guard {
      oracle_driver* self;
      bool* own;
      std::string* err;
      ~txn_guard() {
        if (*own) {
          std::string ignored;
          self->rollback(err != nullptr ? err : &ignored);
          *own = false;
        }
      }
    } guard = {this, &own_txn, err};

    // CLOB 的"半截字符"跨块拼接：`chunk_size` 是字节数，而 CLOB 的
    // `WRITEAPPEND` 只收完整的字符。这一轮末尾若剩下半个码点，留到下一轮
    // 开头拼上（最后一块仍不完整 = 调用方给的字节流本身不是合法 UTF-8，
    // 报失败，**不**替它补字节）。
    std::string pending;

    uint64_t done = 0;
    while (done < total_bytes || !pending.empty()) {
      const size_t want = static_cast<size_t>(
          std::min<uint64_t>(chunk, total_bytes - done));
      size_t take = 0;
      if (want > 0) {
        const size_t got = reader(buf.data(), want);
        if (got == 0) {
          *err = "LOB reader 在 " + std::to_string(done) + " / " +
                 std::to_string(total_bytes) + " 字节处提前结束";
          return uvcpp_db_status::EXEC_FAILED;
        }
        take = got < want ? got : want;
      }
      std::string piece = pending + std::string(buf.data(), take);
      const bool last = (done + take >= total_bytes);
      pending.clear();
      if (!is_blob && !last) {
        const size_t whole = utf8_complete_prefix(piece);
        pending.assign(piece, whole, std::string::npos);
        piece.resize(whole);
      } else if (!is_blob && last && !piece.empty()) {
        // 最后一块：尾部若还留着半个码点，说明调用方给的流不是合法 UTF-8。
        const size_t whole = utf8_complete_prefix(piece);
        if (whole != piece.size()) {
          *err = "LOB reader 给的字节流末尾不是一个完整 UTF-8 字符（CLOB "
                 "只收完整字符）";
          return uvcpp_db_status::BAD_ARG;
        }
      }

      std::string sql = "DECLARE l " + kind + "; BEGIN SELECT " + col +
                        " INTO l FROM " + from + " WHERE ROWID = ? FOR UPDATE;";
      if (done == 0) {
        // 顺序要紧：`TRIM` 撞上 NULL 定位器报的是 ORA-22275（"invalid LOB
        // locator"），比"先判空再动手"更难读。所以先判空、再 TRIM。
        sql += " IF l IS NULL THEN RAISE_APPLICATION_ERROR(-20001,"
               " 'uvcpp_db: LOB locator is NULL'); END IF;";
        sql += " DBMS_LOB.TRIM(l, 0);";
      }
      uvcpp_db_params params;
      params.add(uvcpp_db_value(row_key));

      if (!is_blob) {
        // CLOB：按字节切、落在码点边界上；amount 用 `utf16_units()`（与
        // `DBMS_LOB.*` 同一个单位：3 字节字符算 1、4 字节字符算 2）。
        size_t from_byte = 0;
        while (from_byte < piece.size()) {
          const size_t n = utf8_piece(piece, from_byte, bind_bytes);
          const std::string part = piece.substr(from_byte, n);
          sql += " DBMS_LOB.WRITEAPPEND(l, ?, ?);";
          params.add(uvcpp_db_value(
              static_cast<int64_t>(utf16_units(part))));
          params.add(uvcpp_db_value(part));
          from_byte += n;
        }
      } else {
        // BLOB：hex 每字节 2 字符；按 bind_bytes 切原始字节、对应切 hex。
        const std::string hex = hex_encode(piece);
        size_t from_byte = 0;
        while (from_byte < piece.size()) {
          size_t n = bind_bytes;
          if (from_byte + n > piece.size()) n = piece.size() - from_byte;
          sql += " DBMS_LOB.WRITEAPPEND(l, ?, HEXTORAW(?));";
          params.add(uvcpp_db_value(static_cast<int64_t>(n)));
          params.add(uvcpp_db_value(hex.substr(from_byte * 2, n * 2)));
          from_byte += n;
        }
      }
      sql += " END;";

      const uvcpp_db_status wst =
          execute(sql, params.values(), nullptr, err);
      if (!uvcpp_db_ok(wst)) {
        *err = "Oracle 写 LOB 失败（" + table + "." + column + "，第 " +
               std::to_string(done) + " 字节起）：" +
               lob_error_text(*err, row_key);
        return wst;
      }
      done += take;
      if (take == 0) break;  // 防御：别的分支不该走到这里
    }
    if (own_txn) {
      const uvcpp_db_status cst = commit(err);
      if (!uvcpp_db_ok(cst)) return cst;
      own_txn = false;
    }

    // total_bytes == 0：也把列清成空 LOB —— "写 0 字节"是**清空**，不是"不动"。
    if (total_bytes == 0) {
      const std::string sql = "DECLARE l " + kind + "; BEGIN SELECT " + col +
                              " INTO l FROM " + from + " WHERE ROWID = ?"
                              " FOR UPDATE; IF l IS NULL THEN "
                              "RAISE_APPLICATION_ERROR(-20001, 'uvcpp_db: LOB"
                              " locator is NULL'); END IF;"
                              " DBMS_LOB.TRIM(l, 0); END;";
      const uvcpp_db_status wst =
          execute(sql, std::vector<uvcpp_db_value>{uvcpp_db_value(row_key)},
                  nullptr, err);
      if (!uvcpp_db_ok(wst)) {
        *err = "Oracle 清空 LOB 失败（" + table + "." + column + "）：" +
               lob_error_text(*err, row_key);
        return wst;
      }
    }

    if (err) err->clear();
    return uvcpp_db_status::OK;
  }
  uvcpp_db_status execute(const std::string& sql,
                          const std::vector<uvcpp_db_value>& params,
                          int64_t* affected, std::string* err) {
    if (affected) *affected = -1;
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (sql.empty()) {
      *err = "SQL 是空串";
      return uvcpp_db_status::MISUSE;
    }

    stmt_holder st(this);
    if (!st.valid()) {
      *err = "分配 Oracle 语句句柄失败：" + oci_error_text(err_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const rewritten_sql rewritten = rewrite_placeholders(sql);
    if (rewritten.placeholders != params.size()) {
      *err = "参数个数对不上：SQL 里 " + std::to_string(rewritten.placeholders) +
             " 个占位符，传了 " + std::to_string(params.size()) + " 个";
      return uvcpp_db_status::BIND_FAILED;
    }

    const uvcpp_db_status status = prepare(st.stmt, rewritten.text, err);
    if (!uvcpp_db_ok(status)) return status;
    if (!params.empty()) {
      const uvcpp_db_status bst = bind_all(st.stmt, params, err);
      if (!uvcpp_db_ok(bst)) return bst;
    }

    // 默认 `OCI_COMMIT_ON_SUCCESS`（与另几个后端的默认自动提交一致）；
    // `begin()` 之后改发 `OCI_DEFAULT`，由显式 `commit()`/`rollback()` 收尾。
    const oci_ub4 mode = in_transaction_ ? kOciDefault : kOciCommitOnSuccess;
    const oci_sword rc = api().OCIStmtExecute(svc_, st.stmt, err_, 1, 0, nullptr,
                                              nullptr, mode);
    if (!oci_ok(rc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 执行失败：" + why + "（SQL：" + sql_brief(sql) + "）";
      return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                         : uvcpp_db_status::EXEC_FAILED;
    }

    if (affected) {
      oci_ub4 rows = 0;
      oci_ub4 size = 0;
      if (oci_ok(api().OCIAttrGet(st.stmt, kOciHtypeStmt, &rows, &size,
                                  kOciAttrRowCount, err_))) {
        *affected = static_cast<int64_t>(rows);
      }
      // DDL 上 `OCI_ATTR_ROW_COUNT` 是 0 而不是"报不出"；头里的契约是
      // "报不出时写 -1"。DDL 的影响行数没有意义，保留 0 会让"建表影响了 0 行"
      // 看起来像一条正常的读数。语句类型在 execute 之后拿不到可靠的判据，
      // 所以这里只把"取属性失败"留给 -1。
    }
    return uvcpp_db_status::OK;
  }

  /// 批量：`OCIStmtPrepare` **一次**，之后每行重绑、`OCIStmtExecute(iters=1)`。
  ///
  /// **为什么不用 `iters > 1` 的数组绑定**：那要求把整批参数按列做成一片连续
  /// 缓冲（OCI 的 `iters` 语义是"同样的绑定位置，重复 N 次"，不是"每轮一组新的
  /// 绑定"）。`uvcpp_db_params` 是**按行**的形状，拼成按列的数组要在每列上做一次
  /// `[schema.]table`（标识符按 Oracle 的规矩：简单名原样、其它加双引号）。
  /// `schema` 是可选的前缀。
  static std::string lob_from(const std::string& schema,
                              const std::string& table) {
    if (schema.empty()) return sql_identifier(table);
    return sql_identifier(schema) + "." + sql_identifier(table);
  }

  /// 列的类型名（`BLOB` / `CLOB` / `NCLOB` / `RAW` / `VARCHAR2`…），取自
  /// `ALL_TAB_COLUMNS`。表名按 Oracle 的规矩折**大写**再查（未加引号的
  /// 标识符在数据字典里就是大写）；`schema` 为空时用 `CURRENT_SCHEMA`
  /// （与 `table_schema()` 同一条口径）。
  ///
  /// 返回 `EXEC_FAILED` 表示"表/列不存在"。`ALL_TAB_COLUMNS` 是 11g 就有的，
  /// 不碰 `CDB_*`。
  uvcpp_db_status lob_column_kind(const std::string& schema,
                                  const std::string& table,
                                  const std::string& column, std::string* kind,
                                  std::string* err) {
    kind->clear();
    std::string owner_clause;
    uvcpp_db_params params;
    if (schema.empty()) {
      owner_clause = "owner = SYS_CONTEXT('USERENV', 'CURRENT_SCHEMA')";
    } else {
      owner_clause = "owner = ?";
      params.add(uvcpp_db_value(upper_ascii(schema)));
    }
    params.add(uvcpp_db_value(upper_ascii(table)));
    params.add(uvcpp_db_value(upper_ascii(column)));
    uvcpp_db_table t;
    const uvcpp_db_status st = query(
        "SELECT data_type FROM all_tab_columns WHERE " + owner_clause +
            " AND table_name = ? AND column_name = ?",
        params.values(), &t, err);
    if (!uvcpp_db_ok(st)) return st;
    if (t.row_count() == 0) {
      *err = "表或列不存在：[" + (schema.empty() ? std::string() : schema + ".") +
             table + "." + column +
             "]（数据字典里按大写查；用引号建出来的混合大小写名字要写原样）";
      return uvcpp_db_status::EXEC_FAILED;
    }
    *kind = t.at(0, 0).to_text();
    return uvcpp_db_status::OK;
  }

  /// 转置，而列类型要先知道（OCI 的执行前拿不到可靠的列描述符 —— 同一个文件里
  /// `query()` 那段注释记了这个雷）。逐行执行 prepare 次数仍然是 1，而省下的
  /// （parse）正是大头；数组绑定的那一层收益不值得在这里做转置。
  uvcpp_db_status execute_batch(const std::string& sql,
                                const std::vector<uvcpp_db_params>& rows,
                                int64_t* affected, int64_t* failed_index,
                                std::string* err) {    if (affected) *affected = -1;
    if (failed_index) *failed_index = -1;
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    stmt_holder st(this);
    if (!st.valid()) {
      *err = "分配 Oracle 语句句柄失败：" + oci_error_text(err_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const rewritten_sql rewritten = rewrite_placeholders(sql);
    for (size_t i = 0; i < rows.size(); ++i) {
      if (rewritten.placeholders != rows[i].size()) {
        *err = "参数个数对不上：SQL 里 " +
               std::to_string(rewritten.placeholders) + " 个占位符，第 " +
               std::to_string(i) + " 行给了 " + std::to_string(rows[i].size()) +
               " 个";
        return uvcpp_db_status::BIND_FAILED;
      }
    }
    const uvcpp_db_status pst = prepare(st.stmt, rewritten.text, err);
    if (!uvcpp_db_ok(pst)) return pst;

    // 与 `execute()` 同一条：事务里由调用方收尾，否则每条自己提交。批量在事务里
    // 跑时 `OCI_DEFAULT`；不在事务里时也用 `OCI_DEFAULT` 并把提交留给
    // `execute_batch(atomic=true)` 开的那层事务 —— 但它开事务走的是 `begin()`，
    // 那条路已经把 `in_transaction_` 置真了。所以这里的判据与单条完全一致。
    const oci_ub4 mode = in_transaction_ ? kOciDefault : kOciCommitOnSuccess;
    int64_t total = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      const uvcpp_db_status bst = bind_all(st.stmt, rows[i].values(), err);
      if (!uvcpp_db_ok(bst)) {
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行绑定失败：" + *err;
        if (affected) *affected = total;
        return bst;
      }
      const oci_sword rc =
          api().OCIStmtExecute(svc_, st.stmt, err_, 1, 0, nullptr, nullptr, mode);
      if (!oci_ok(rc)) {
        const std::string why = oci_error_text(err_);
        if (failed_index) *failed_index = static_cast<int64_t>(i);
        *err = "第 " + std::to_string(i) + " 行执行失败：" + why;
        if (affected) *affected = total;
        return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                           : uvcpp_db_status::EXEC_FAILED;
      }
      oci_ub4 rows_done = 0;
      oci_ub4 size = 0;
      if (oci_ok(api().OCIAttrGet(st.stmt, kOciHtypeStmt, &rows_done, &size,
                                  kOciAttrRowCount, err_))) {
        total += static_cast<int64_t>(rows_done);
      }
    }
    if (affected) *affected = total;
    return uvcpp_db_status::OK;
  }

  /// **存储过程**：`BEGIN proc(:1, …, :n); END;` + `OCIBindByPos` 的输出缓冲。
  ///
  /// Oracle 的 PL/SQL 块调用是 OCI 里最直接的一条：IN 参数照常按 `SQLT_CHR`
  /// 绑（与 `execute()` 同一条），OUT 参数按下标绑一个**可写**缓冲，`OCIStmtExecute`
  /// 返回之后就能读。本机 19c 实测：`BEGIN p(:1,:2,:3); END;` 配 `OCIBindByPos`
  /// 的 `SQLT_CHR` 输出缓冲，`indicator=0`、`alen` 就是实际字节数。
  ///
  /// ## 只走字符串通道
  ///
  /// 与文件头那条一致的取舍：**不碰** `OCIDate` / `OCINumber`，OUT 一律按
  /// `SQLT_CHR` 取文本，再按文本内容还原成 INT64 / DOUBLE / TEXT。这带来一个
  /// **真实的限制**：一个声明成 `DATE` 的 OUT 参数会以会话 NLS 的文本形态回来
  /// （`YYYY-MM-DD HH24:MI:SS`，见 `apply_session_settings`），本方法把它当
  /// **TEXT** 交给调用方 —— 这是唯一能给出的答案，而它写在文档里。
  ///
  /// 若想按声明类型拒绝（"DATE OUT 报 UNSUPPORTED"），得先查 `all_arguments`，
  /// 那会多一次往返、还会因为同名重载（`all_arguments.subprogram_id`）出歧义：
  /// 本机实测 `UVCPP_PROBE_OVER` 的两个重载在 `all_arguments` 里长得一模一样。
  /// 所以这里按**值**判定，不看声明 —— 与 ODBC 那条同一条口径。
  ///
  /// ## 隐式结果集不做
  ///
  /// `OPEN cursor FOR SELECT …` 出来的隐式结果集（`OCI_ATTR_IMPLICIT_RESULT_COUNT`
  /// 那一套）**没有接**。要用结果集请走 `query("SELECT … FROM table(...)")`
  /// 或 `execute()`；本方法只负责 OUT。这条写进 `docs/db-guide.md`。
  uvcpp_db_status call(const std::string& proc,
                       const std::vector<uvcpp_db_value>& in, size_t out_count,
                       uvcpp_db_call_result* out, std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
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
      switch (in[i].type()) {
        case uvcpp_db_type::NIL:
        case uvcpp_db_type::INT64:
        case uvcpp_db_type::UINT64:
        case uvcpp_db_type::DOUBLE:
        case uvcpp_db_type::TEXT:
          break;
        default:
          *err = "第 " + std::to_string(i + 1) + " 个 IN 参数的类型是 " +
                 in[i].type_name() +
                 "，本模块的 call() 只支持 int/double/string/NULL";
          return uvcpp_db_status::BIND_FAILED;
      }
    }

    // `BEGIN proc(:1, …, :n); END;`。过程名原样拼（同 `call()` 的公开契约）。
    // `?` 不参与改写：这里直接用 `:n`，调用方给的过程名里若带 `?` 也不会被当成
    // 占位符（那是过程名的一部分，不是本方法拼的）。
    std::string sql = "BEGIN " + proc + "(";
    for (size_t i = 0; i < in.size() + out_count; ++i) {
      if (i != 0) sql += ", ";
      sql += ":" + std::to_string(i + 1);
    }
    sql += "); END;";

    const rewritten_sql rewritten = rewrite_placeholders(sql);
    // `rewrite_placeholders` 只数 `?`；这里没有 `?`，占位符全是我们自己写的
    // `:n`（它会把已有的 `:n` 也数进去 —— 见那个函数的注释）。所以真正的参数
    // 个数是"冒号占位符"的总数，而重写函数报的正是它。
    if (rewritten.placeholders != in.size() + out_count) {
      *err = "内部占位符个数对不上（" +
             std::to_string(rewritten.placeholders) + " vs " +
             std::to_string(in.size() + out_count) + "）";
      return uvcpp_db_status::MISUSE;
    }

    stmt_holder st(this);
    if (!st.valid()) {
      *err = "分配 Oracle 语句句柄失败：" + oci_error_text(err_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const uvcpp_db_status pst = prepare(st.stmt, rewritten.text, err);
    if (!uvcpp_db_ok(pst)) return pst;

    // IN 用 `bind_all` 的存储（`bound_`），OUT 用本函数自己的缓冲 —— 两者都要
    // 活到 `OCIStmtExecute` 之后，所以 OUT 的缓冲放在本地 `std::vector` 里。
    bound_.clear();
    bound_.resize(in.size());
    handles_.clear();
    handles_.resize(in.size() + out_count, static_cast<OCIBind*>(nullptr));
    for (size_t i = 0; i < in.size(); ++i) {
      const uvcpp_db_value& v = in[i];
      bound_param& b = bound_[i];
      if (v.is_null()) {
        b.text.clear();
        b.indicator = -1;
        b.actual_len = 0;
        b.rcode = 0;
      } else {
        b.text = text_of(v);
        b.indicator = 0;
        b.actual_len = static_cast<oci_ub2>(
            std::min<size_t>(b.text.size(), 0xFFFF));
        b.rcode = 0;
      }
      OCIBind* bind = nullptr;
      const oci_sword rc = api().OCIBindByPos(
          st.stmt, &bind, err_, static_cast<oci_ub4>(i + 1),
          static_cast<void*>(&b.text[0]),
          static_cast<oci_sb4>(b.text.size()), kOciSqlTChr, &b.indicator,
          &b.actual_len, &b.rcode, 0, nullptr, kOciDefault);
      handles_[i] = bind;
      if (!oci_ok(rc)) {
        *err = "绑定第 " + std::to_string(i + 1) + " 个 IN 参数失败：" +
               oci_error_text(err_);
        return uvcpp_db_status::BIND_FAILED;
      }
    }

    // OUT：每个参数一个可写缓冲。4000 字节与 `kInitialColumnBytes` 同一条
    // （Oracle 的 `VARCHAR2` 上限，超过就是 LOB，而 LOB 不在本后端的通道里）。
    struct out_param {
      std::vector<char> buffer;
      oci_sb2 indicator = 0;
      oci_ub2 actual_len = 0;
      oci_ub2 rcode = 0;
    };
    std::vector<out_param> outs(out_count);
    for (size_t i = 0; i < out_count; ++i) {
      out_param& ob = outs[i];
      ob.buffer.assign(kInitialColumnBytes, '\0');
      OCIBind* bind = nullptr;
      const oci_sword rc = api().OCIBindByPos(
          st.stmt, &bind, err_, static_cast<oci_ub4>(in.size() + i + 1),
          static_cast<void*>(&ob.buffer[0]),
          static_cast<oci_sb4>(ob.buffer.size()), kOciSqlTChr, &ob.indicator,
          &ob.actual_len, &ob.rcode, 0, nullptr, kOciDefault);
      handles_[in.size() + i] = bind;
      if (!oci_ok(rc)) {
        *err = "绑定第 " + std::to_string(in.size() + i + 1) +
               " 个 OUT 参数失败：" + oci_error_text(err_);
        return uvcpp_db_status::BIND_FAILED;
      }
    }

    const oci_ub4 mode = in_transaction_ ? kOciDefault : kOciCommitOnSuccess;
    const oci_sword rc = api().OCIStmtExecute(svc_, st.stmt, err_, 1, 0, nullptr,
                                              nullptr, mode);
    if (!oci_ok(rc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 执行过程失败：" + why + "（过程：" + sql_brief(proc) + "）";
      return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                         : uvcpp_db_status::EXEC_FAILED;
    }

    oci_ub4 rows_done = 0;
    oci_ub4 size = 0;
    if (oci_ok(api().OCIAttrGet(st.stmt, kOciHtypeStmt, &rows_done, &size,
                                kOciAttrRowCount, err_))) {
      out->affected = static_cast<int64_t>(rows_done);
    }

    out->out_values.reserve(out_count);
    for (size_t i = 0; i < out_count; ++i) {
      const out_param& ob = outs[i];
      if (ob.indicator < 0) {
        out->out_values.push_back(uvcpp_db_value());
        continue;
      }
      size_t len = static_cast<size_t>(ob.actual_len);
      if (len > ob.buffer.size()) len = ob.buffer.size();
      out->out_values.push_back(call_out_value(std::string(&ob.buffer[0], len)));
    }
    return uvcpp_db_status::OK;
  }

  bool in_transaction() const { return in_transaction_; }

  uvcpp_db_status last_insert_id(uvcpp_db_value* out, std::string* err) {    if (!out) {
      *err = "last_insert_id 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    out->set_null();
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // Oracle 没有"自增值"这个概念：12c 之前的惯用法是序列 + 触发器，12c 的
    // `IDENTITY` 列又在本仓的服务端语法下限之外（11.2）。所以这里如实报
    // `UNSUPPORTED`，而不是猜一个 `SELECT seq.CURRVAL`（序列名不可知）。
    *err = "Oracle 没有 MySQL 那种自增值；要拿新 id 就在 INSERT 里显式取序列"
           "（`seq.NEXTVAL`）并自己记住";
    return uvcpp_db_status::UNSUPPORTED;
  }

  uvcpp_db_status begin(std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    // Oracle 没有 `BEGIN` 语句：事务在第一条 DML 时隐式开始。这里在向"已开
    // 事务"的接口契约对齐 —— 只需记下状态，并把自动提交关掉的行为换成
    // "后续语句不带 `OCI_COMMIT_ON_SUCCESS`"（见 exec_autocommit）。
    //
    // 重复 begin 由本模块挡住：静默折成一层会让内层 rollback 把外层一起回滚，
    // 与另几个后端的处置一致。
    if (in_transaction_) {
      *err = "事务已经开着，本模块不支持嵌套事务";
      return uvcpp_db_status::EXEC_FAILED;
    }
    in_transaction_ = true;
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status commit(std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const oci_sword rc = api().OCITransCommit(svc_, err_, 0);
    if (!oci_ok(rc)) {
      *err = "Oracle 提交失败：" + oci_error_text(err_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    in_transaction_ = false;
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status rollback(std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    if (!in_transaction_) {
      *err = "没有开着的事务";
      return uvcpp_db_status::EXEC_FAILED;
    }
    const oci_sword rc = api().OCITransRollback(svc_, err_, 0);
    if (!oci_ok(rc)) {
      *err = "Oracle 回滚失败：" + oci_error_text(err_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    in_transaction_ = false;
    return uvcpp_db_status::OK;
  }

  // ---- 保存点 ----
  //
  // Oracle 的 `SAVEPOINT x` / `ROLLBACK TO SAVEPOINT x` 是普通 SQL，走与
  // `execute()` 同一条"准备 + 执行"路，但**绝不能带 `OCI_COMMIT_ON_SUCCESS`**
  // —— 那是 `execute()` 在事务外时的模式，而 `SAVEPOINT` 若被隐式提交，它刚
  // 建出来的东西立刻失效（`ROLLBACK TO` 会报 ORA-01086）。`SAVEPOINT` 语句
  // 本身没有行数、也没有参数，所以这里用一个极小的 `exec_savepoint_sql()`，
  // 固定 `OCI_DEFAULT`。
  //
  // Oracle 的保存点名字**区分大小写**（和别的标识符不同：它们不加引号会折成
  // 大写，而保存点名是按原样存的）。调用方给 `A` 就得用 `A` 回滚，给 `a` 就是
  // 另一个 —— 这一条与本模块的名字白名单配合得正好（不做任何大小写归一）。
  //
  // 同名重复打是**一个栈**（实测：两个同名保存点，第二次 `ROLLBACK TO` 撤到
  // 更早那个）；`ROLLBACK TO` 不删除保存点，可以反复回滚。
  //
  // `RELEASE SAVEPOINT` **不是 Oracle 语法**（实测 `BEGIN EXECUTE IMMEDIATE
  // 'RELEASE SAVEPOINT x'; END;` 报 ORA-00900），所以那条如实报 `UNSUPPORTED`。
  uvcpp_db_status savepoint(const std::string& name, std::string* err) {
    return exec_savepoint_sql("SAVEPOINT " + quote_identifier(name), err);
  }

  uvcpp_db_status rollback_to(const std::string& name, std::string* err) {
    return exec_savepoint_sql("ROLLBACK TO SAVEPOINT " + quote_identifier(name),
                              err);
  }

  uvcpp_db_status release_savepoint(const std::string& /*name*/,
                                    std::string* err) {
    *err = "Oracle 没有 RELEASE SAVEPOINT 语句 —— 保存点在 COMMIT 时自然失效，"
           "不需要（也没法）单独释放。这是 Oracle 服务端的能力边界，不是本模块"
           "没实现。";
    return uvcpp_db_status::UNSUPPORTED;
  }

  /// 转义**内容**，不含两侧引号。SQL 标准的做法：单引号翻倍，反斜杠不动
  /// （Oracle 的字符串字面量里反斜杠没有特殊含义）。
  std::string escape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\'') out.push_back('\'');
      out.push_back(text[i]);
    }
    return out;
  }

  /// 标识符转义：两侧双引号，内部双引号翻倍。Oracle 的大小写规则是"不加引号
  /// 就转大写"，所以这里原样加引号 —— 调用方给什么就是什么。
  std::string quote_identifier(const std::string& ident) {
    std::string out;
    out.reserve(ident.size() + 2);
    out.push_back('"');
    for (size_t i = 0; i < ident.size(); ++i) {
      if (ident[i] == '"') out.push_back('"');
      out.push_back(ident[i]);
    }
    out.push_back('"');
    return out;
  }

  uvcpp_db_status table_names(std::vector<std::string>* out, std::string* err) {
    if (!out) {
      *err = "table_names 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    out->clear();

    // 只列**当前 schema** 的表，与另几个后端口径一致（`user_tables` 就是
    // "当前用户拥有的表"，11g 起都有；`ORDER BY` 放到本地做，理由同 ODBC）。
    // 服务端语法只用到 11.2 就有的 `user_tables`，不碰 `CDB_*`。
    uvcpp_db_table t;
    const uvcpp_db_status st = query(
        "SELECT table_name FROM user_tables ORDER BY table_name",
        std::vector<uvcpp_db_value>(), &t, err);
    if (!uvcpp_db_ok(st)) return st;
    for (size_t i = 0; i < t.row_count(); ++i) {
      out->push_back(t.at(i, static_cast<size_t>(0)).to_text());
    }
    std::sort(out->begin(), out->end());
    out->erase(std::unique(out->begin(), out->end()), out->end());
    return uvcpp_db_status::OK;
  }

  uvcpp_db_status table_schema(const std::string& table, uvcpp_db_table* out,
                               std::string* err) {
    if (!out) {
      *err = "table_schema 的 out 是空的";
      return uvcpp_db_status::MISUSE;
    }
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }

    // `all_tab_columns` + `all_constraints` 都是 11g 起就有的数据字典视图，
    // 表名走绑定（`:1`），不当标识符拼。`NULLABLE` 是 'Y'/'N'，转成另三个后端
    // 的 'YES'/'NO'；主键的 `key` 列标 `PRI`。
    uvcpp_db_table raw;
    // 表名归一成**大写**再查数据字典：Oracle 把未加引号的标识符存成大写，
    // 而调用方给的通常是小写。用原样大小写绑定会静默得到 0 行 —— 那会被读成
    // "这张表一列都没有"，而真相是"名字对不上"。
    std::string upper_table = table;
    for (size_t i = 0; i < upper_table.size(); ++i) {
      if (upper_table[i] >= 'a' && upper_table[i] <= 'z') {
        upper_table[i] = static_cast<char>(upper_table[i] - 'a' + 'A');
      }
    }
    const uvcpp_db_status st = query(
        "SELECT c.column_name AS column_name, "
        "       c.data_type AS data_type, "
        "       c.nullable AS nullable, "
        "       c.data_default AS column_default, "
        "       CASE WHEN pk.column_name IS NULL THEN '' ELSE 'PRI' END AS key "
        "FROM all_tab_columns c "
        "LEFT JOIN ("
        "  SELECT cc.column_name "
        "  FROM all_constraints ac "
        "  JOIN all_cons_columns cc "
        "    ON cc.owner = ac.owner AND cc.constraint_name = ac.constraint_name "
        "  WHERE ac.constraint_type = 'P' "
        "    AND ac.owner = SYS_CONTEXT('USERENV', 'CURRENT_SCHEMA') "
        "    AND ac.table_name = :1"
        ") pk ON pk.column_name = c.column_name "
        "WHERE c.owner = SYS_CONTEXT('USERENV', 'CURRENT_SCHEMA') "
        "  AND c.table_name = :2 "
        "ORDER BY c.column_id",
        std::vector<uvcpp_db_value>{uvcpp_db_value(upper_table),
                                    uvcpp_db_value(upper_table)},
        &raw, err);
    if (!uvcpp_db_ok(st)) return st;

    out->clear();
    out->reset_columns({"name", "type", "nullable", "key", "default"});
    out->set_table_name(table);
    for (size_t i = 0; i < raw.row_count(); ++i) {
      uvcpp_db_row& row = out->add_row();
      // 列名按**位置**取：Oracle 把别名与列名都存成大写（`COLUMN_NAME`），
      // 按小写别名取会拿到空值 —— 查询本身给的是 `AS column_name`，服务端
      // 仍然报 `COLUMN_NAME`。
      row.push(uvcpp_db_value(raw.at(i, 0).to_text()));
      row.push(uvcpp_db_value(raw.at(i, 1).to_text()));
      row.push(uvcpp_db_value(raw.at(i, 2).to_text() == "Y" ? "YES" : "NO"));
      // 列序沿用 SELECT 里的次序：name / type / nullable / column_default / key
      // —— `key` 是**第 5 列**（下标 4），default 是第 4 列（下标 3）。
      row.push(uvcpp_db_value(raw.at(i, 4).to_text()));
      const uvcpp_db_value& def = raw.at(i, 3);
      row.push(def.is_null() ? uvcpp_db_value() : def);
    }
    return uvcpp_db_status::OK;
  }

  void set_timeout_ms(int ms) {
    // OCI 没有"语句超时"这种通用设置；真实做法是 `OCI_ATTR_CALL_TIMEOUT`
    // （12c 起）或服务端的 `RESOURCE_MANAGER`。11g 下限下二者都不在承诺里，
    // 所以这个值只记下来、不下发 —— 如实记在这里，而不是假装设了。
    timeout_ms_ = ms > 0 ? ms : 0;
  }

  // 取消（`OCIBreak`）一期未接：`uvcpp_db_driver` 里没有 cancel，
  // 另几个后端也没有。真要接时，`OCIBreak` 必须在**另一条线程**上调
  // （它对这个连接的当前调用发 `ORA-01013`），而"连接同一时刻只一个线程用"
  // 的锁规矩得先有一个出口 —— 那是接口层面的决定，不是这里补一个函数。

 private:
  // -------------------------------------------------------------------------
  // 连接串
  // -------------------------------------------------------------------------

  /// `oracle://user:pass@host:port/service` -> `//host:port/service`。
  ///
  /// 这个形状（easy connect）是最通用的：11g 与 12c 都认，不需要
  /// `tnsnames.ora`，也不假设 PDB。`OCILogon2` 的 `dbname` 参数直接收它。
  static std::string build_dbname(const uvcpp_db_url& url) {
    std::string out = "//";
    out += url.host;
    out.push_back(':');
    out += std::to_string(url.port != 0 ? url.port : 1521);
    out.push_back('/');
    out += url.database;
    return out;
  }

  /// 报错里回显连接串时抹掉口令。只留 `user@host:port/service`。
  static std::string redact_suffix(const uvcpp_db_url& url) {
    std::string out;
    if (!url.user.empty()) {
      out += "（用户 " + url.user + "，";
    } else {
      out += "（";
    }
    out += "dbname=" + build_dbname(url) + "）";
    return out;
  }

  /// 会话级的 NLS 设置。**必须在登录之后**做，且失败**不当致命**：
  ///
  ///   · `NLS_DATE_FORMAT` / `NLS_TIMESTAMP_FORMAT`：不固定的话 DATE 列取出来是
  ///     `11-DEC-26` 这种依赖 `NLS_LANG` 的形状，而本模块的契约是
  ///     `YYYY-MM-DD HH:MM:SS`；
  ///   · `NLS_TIMESTAMP_TZ_FORMAT`：带时区那一列要能解析出偏移（`TIMESTAMP_TZ`），
  ///     所以格式里必须有 `TZH:TZM`；
  ///   · `NLS_NUMERIC_CHARACTERS='.,'`：小数点固定成 `.`，否则德语等区域设置下
  ///     NUMBER 会读成 `1234,56`。
  ///
  /// 只对**这条会话**生效，不改服务端。旧服务端或受限账号不让 ALTER SESSION 时
  /// 忽略失败 —— 那时列值会按服务端默认格式返回，是"格式不理想"，不是"连不上"。
  void apply_session_settings() {
    static const char* const kSettings[] = {
        "ALTER SESSION SET NLS_DATE_FORMAT='YYYY-MM-DD HH24:MI:SS'",
        "ALTER SESSION SET NLS_TIMESTAMP_FORMAT='YYYY-MM-DD HH24:MI:SS'",
        "ALTER SESSION SET NLS_TIMESTAMP_TZ_FORMAT='YYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM'",
        "ALTER SESSION SET NLS_NUMERIC_CHARACTERS='.,'"};
    for (size_t i = 0; i < sizeof(kSettings) / sizeof(kSettings[0]); ++i) {
      execute_autocommit(kSettings[i]);
    }
  }

  // -------------------------------------------------------------------------
  // 句柄
  // -------------------------------------------------------------------------

  void release_all() {
    if (err_ != nullptr) {
      api().OCIHandleFree(err_, kOciHtypeError);
      err_ = nullptr;
    }
    if (env_ != nullptr) {
      api().OCIHandleFree(env_, kOciHtypeEnv);
      env_ = nullptr;
    }
  }

  /// 一个语句句柄的 RAII 壳：`query()`/`execute()` 里每条路径都显式
  /// `OCIHandleFree` 太容易漏（尤其是错误分支），而漏一个的代价是**在很长一段
  /// 时间里**每个请求泄漏一份服务端游标，直到 `OPEN_CURSORS` 打满，
  /// 症状是后来所有语句都报 `ORA-01000`。
  struct stmt_holder {
    explicit stmt_holder(oracle_driver* d) : driver(d) {
      const oci_sword rc = api().OCIHandleAlloc(
          driver->env_, reinterpret_cast<void**>(&stmt), kOciHtypeStmt, 0,
          nullptr);
      if (!oci_ok(rc)) stmt = nullptr;
    }
    ~stmt_holder() {
      if (stmt != nullptr) api().OCIHandleFree(stmt, kOciHtypeStmt);
    }
    bool valid() const { return stmt != nullptr; }

    oracle_driver* driver;
    OCIStmt* stmt = nullptr;
  };

  // -------------------------------------------------------------------------
  // 执行
  // -------------------------------------------------------------------------

  uvcpp_db_status prepare(OCIStmt* stmt, const std::string& sql,
                          std::string* err) {
    const oci_sword rc = api().OCIStmtPrepare(
        stmt, err_, reinterpret_cast<const oci_text*>(sql.c_str()),
        static_cast<oci_ub4>(sql.size()), kOciNtvSyntax, 0);
    if (!oci_ok(rc)) {
      *err = "Oracle 准备语句失败：" + oci_error_text(err_) +
             "（SQL：" + sql_brief(sql) + "）";
      return uvcpp_db_status::PREPARE_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  /// 绑定全部参数，一律 `SQLT_CHR`。
  ///
  /// **每个参数一份缓冲**：`OCIBindByPos` 只记指针，所有参数绑完才执行；共用
  /// 一份会让每个参数都指向最后一轮写进去的数据，而且不报错（ODBC 那边有同一
  /// 个坑的实测记录）。`bound_` 先 `resize` 再绑，绑定期内不许再分配。
  uvcpp_db_status bind_all(OCIStmt* stmt,
                           const std::vector<uvcpp_db_value>& params,
                           std::string* err) {
    bound_.clear();
    bound_.resize(params.size());
    handles_.clear();
    handles_.resize(params.size(), static_cast<OCIBind*>(nullptr));

    for (size_t i = 0; i < params.size(); ++i) {
      const uvcpp_db_value& v = params[i];
      bound_param& b = bound_[i];
      if (v.is_null()) {
        // NULL 用指示器表达（`-1`）。缓冲照旧给一个有效指针：空指针在有的
        // 服务端版本上会被当成"参数没绑"（`ORA-01036`）。
        b.text.clear();
        b.indicator = -1;  // `sb2` 的 -1 = NULL
        b.actual_len = 0;
        b.rcode = 0;
      } else {
        // BLOB 值走 hex（`RAW` 列只认这个形态）；其余按 `to_text()`。
        b.text = v.type() == uvcpp_db_type::BLOB ? hex_encode(v.bytes())
                                                 : text_of(v);
        b.indicator = 0;
        b.actual_len = static_cast<oci_ub2>(
            std::min<size_t>(b.text.size(), 0xFFFF));
        b.rcode = 0;
      }
      // `&b.text[0]` 比 `b.text.data()` 更保险：C++11 的 `data()` 对空串**不保证
      // 可解引用**，而 `operator[]`（`[0]` = `*(begin()+0)`）保证。
      //
      // 空串在这里会变成 NULL，而且**不是本后端的 bug**：Oracle 本身把零长度的
      // `VARCHAR2` 定义成 NULL（`SELECT LENGTH('') FROM dual` 给 NULL）。绑一个
      // 长度 0 的值过去，服务端收到的就是 NULL —— 写进 `NOT NULL` 列会当场
      // `ORA-01400`，写进可空列则读回来是 NULL。实测过三种长度（0 / 1 / 缓冲
      // 大小）与两种值（空串 / 一个空格），可空列里空串一律读成 NULL。
      // 这一条与另几个后端的"空串不是 NULL"相反，写进 `docs/db-oracle.md`
      // 的「已知限制」。
      void* valuep = static_cast<void*>(&b.text[0]);
      const oci_sb4 alen = static_cast<oci_sb4>(b.text.size());
      OCIBind* bind = nullptr;
      // 按**位置**绑，位置就是参数表的下标 —— 与 `rewrite_placeholders` 把
      // `?` 依次编号成 `:1..:n` 是同一套次序。调用方自己写了 `:3`/`:2` 这种
      // 乱序编号时，OCI 会把第 i 个参数绑到它**出现次序**里的第 i 个占位符上，
      // 与编号文本无关（实测：`VALUES (:1, :3, :2)` 传 {1,'second','third'}
      // 落库是 v='second'、s='third'）。所以文档里"按位置给参数"这句话是对的，
      // 不要在这里改成按名字绑（`OCIBindByName` 在 23c 上返回
      // `OCI_INVALID_HANDLE`）。
      const oci_sword rc = api().OCIBindByPos(
          stmt, &bind, err_, static_cast<oci_ub4>(i + 1), valuep, alen,
          kOciSqlTChr, &b.indicator, &b.actual_len, &b.rcode, 0, nullptr,
          kOciDefault);
      handles_[i] = bind;
      if (!oci_ok(rc)) {
        *err = "绑定第 " + std::to_string(i + 1) + " 个参数失败：" +
               oci_error_text(err_);
        return uvcpp_db_status::BIND_FAILED;
      }
    }
    return uvcpp_db_status::OK;
  }

  /// 值 -> 送进 SQLT_CHR 的文本。日期类保留原文本（会话 NLS 已固定成同形）；
  /// 数值用 `to_text()`（最短且能读回的写法）。
  static std::string text_of(const uvcpp_db_value& v) {
    return v.to_text();
  }

  // -------------------------------------------------------------------------
  // 取结果
  // -------------------------------------------------------------------------

  /// 取列数 → describe → define。`fetch_all()` 与 `query_stream()` 共用这一段：
  /// 两边必须是同一个顺序（`OCIStmtExecute(iters=0)` 之后、第一次 fetch 之前），
  /// 否则一边能跑一边 `ORA-24424`。零列语句（DML/DDL）返回 `OK` 且 `names` 为空。
  uvcpp_db_status describe_and_define(OCIStmt* stmt,
                                      std::vector<std::string>* names,
                                      std::string* err) {
    oci_ub4 column_count = 0;
    oci_ub4 size = 0;
    if (!oci_ok(api().OCIAttrGet(stmt, kOciHtypeStmt, &column_count, &size,
                                 kOciAttrParamCount, err_))) {
      *err = "Oracle 取结果列数失败：" + oci_error_text(err_);
      return uvcpp_db_status::EXEC_FAILED;
    }

    columns_.clear();
    names->clear();
    // 零列的语句（INSERT/DDL）没有结果集，`OCIStmtFetch2` 会报
    // `ORA-24338`（statement handle not executed），所以直接收工。
    if (column_count == 0) return uvcpp_db_status::OK;

    columns_.resize(column_count);
    names->reserve(column_count);
    for (oci_ub4 i = 0; i < column_count; ++i) {
      column_desc& c = columns_[i];
      c.index = i + 1;
      c.data_size = kInitialColumnBytes;
      c.define = nullptr;
      c.indicator = 0;
      c.length = 0;
      c.rcode = 0;
      c.precision = 0;
      c.scale = 0;
      c.buffer.resize(kInitialColumnBytes);

      // `OCIParamGet` 以**位置**取参数描述符（pos = i + 1，从 1 起）。
      OCIParam* param = nullptr;
      if (!oci_ok(api().OCIParamGet(stmt, kOciHtypeStmt, err_,
                                    reinterpret_cast<void**>(&param), i + 1))) {
        *err = "Oracle 取列描述失败：" + oci_error_text(err_) + "（第 " +
               std::to_string(i + 1) + " 列）";
        return uvcpp_db_status::EXEC_FAILED;
      }
      // 列名走 `text**`：OCI 给的是**句柄内部**的指针 + 长度，不是拷进缓冲。
      // 当 `text*` 收会读到指针本身的字节（实测拿到 8 字节垃圾），这是 OCI
      // 里少数几个"文档画的是 text*、实际是 text**"的地方之一。
      oci_text* name = nullptr;
      oci_ub4 name_len = 0;
      if (oci_ok(api().OCIAttrGet(param, kOciDtypeParam, &name, &name_len,
                                  kOciAttrName, err_)) &&
          name != nullptr) {
        names->push_back(std::string(name, name_len));
      } else {
        names->push_back("col" + std::to_string(i + 1));
      }
      oci_ub4 dty = 0;
      if (oci_ok(api().OCIAttrGet(param, kOciDtypeParam, &dty, &size,
                                  kOciAttrDataType, err_))) {
        c.data_type = static_cast<oci_ub2>(dty);
      }
      // NUMBER 的 precision/scale：**本地变量一律用 4 字节**。OCI 文档写的是
      // `OCI_ATTR_PRECISION` 为 `ub1`、`OCI_ATTR_SCALE` 为 `sb1`，但实测
      // （23c 客户端 + 19c 服务端）这两个属性会按 `ub4`/`sb4` 写满 4 字节；
      // 传 1 字节的本地变量时多写的 3 个字节直接盖掉相邻栈槽 —— 这里表现为把
      // 外层的 `column_count` 写成 0，于是 describe 循环只跑第一列就"正常结束"，
      // 随后 `OCIDefineByPos(..., position=0)` 报 `ORA-24424`。
      // 症状在 define、病根在 describe 的属性读取，看代码读不出来。
      if (c.data_type == kOciSqlTNum) {
        oci_ub4 precision = 0;
        oci_sb4 scale = 0;
        if (oci_ok(api().OCIAttrGet(param, kOciDtypeParam, &precision, &size,
                                    kOciAttrPrecision, err_))) {
          c.precision = static_cast<int>(precision & 0xFFu);
        }
        if (oci_ok(api().OCIAttrGet(param, kOciDtypeParam, &scale, &size,
                                    kOciAttrScale, err_))) {
          // `sb4` 取低 8 位再按有符号解释：不带括号的 `NUMBER` 报 -127。
          c.scale = static_cast<int>(static_cast<signed char>(scale & 0xFF));
        }
      }
      oci_ub4 declared = 0;
      if (oci_ok(api().OCIAttrGet(param, kOciDtypeParam, &declared, &size,
                                  kOciAttrDataSize, err_)) &&
          declared > c.data_size && declared <= kMaxColumnBytes) {
        c.data_size = static_cast<oci_sb4>(declared);
        c.buffer.resize(c.data_size);
      }
    }
    return define_columns(stmt, err);
  }

  /// 整表取回：describe/define 之后逐行 fetch 进 `out`。
  uvcpp_db_status fetch_all(OCIStmt* stmt, uvcpp_db_table* out,
                            std::string* err) {
    std::vector<std::string> names;
    const uvcpp_db_status dst = describe_and_define(stmt, &names, err);
    if (!uvcpp_db_ok(dst)) return dst;
    out->reset_columns(std::move(names));
    if (columns_.empty()) return uvcpp_db_status::OK;  // 零列：没有结果集

    for (;;) {
      oci_sword rc = api().OCIStmtFetch2(stmt, err_, 1, kOciFetchNext, 0, 0);
      if (rc == kOciNoData) break;
      if (!oci_ok(rc)) {
        // `ORA-01406` = 某一列的值比缓冲长。把它放大后**重取这一行**：
        // `OCIStmtFetch2` 在报错之前已经把游标推到了下一行，所以重取前要先把
        // 语句重新执行一次（代价是重新拉数据，但只在真碰上长列时才发生）。
        const std::string why = oci_error_text(err_);
        if (why.compare(0, 8, "ORA-01406") == 0 && grow_columns()) {
          const uvcpp_db_status rst = refetch_after_truncation(stmt, out, err);
          return rst;
        }
        *err = "Oracle 取行失败：" + why;
        return uvcpp_db_status::EXEC_FAILED;
      }

      append_columns_row(out);
    }
    return uvcpp_db_status::OK;
  }

  /// 一格的文本 -> `uvcpp_db_value`。三处与"原样文本"不同：
  ///
  ///   * `RAW` 列（dty = `SQLT_BIN`）拿到的是 hex 文本，解回字节后报 `BLOB`；
  ///   * `SQLT_NUM` 且**声明了 scale** 的列是定点数，报 `DECIMAL`（原始文本 +
  ///     p/s）—— 字符串通道本来就不丢精度，这一步只是把"这是钱"这层信息带上；
  ///   * `SQLT_TIMESTAMP_TZ` / `SQLT_TIMESTAMP_LTZ` 报 `TIMESTAMP_TZ`（文本里
  ///     有偏移，解成 epoch 微秒）；解不出偏移时退回文本。
  ///
  /// 「按字符串返回 + 精确类型名」是 Oracle 侧的既定路线：`OCIDate` /
  /// `OCINumber` 是版本敏感的结构体，11g 兼容要求只走 `SQLT_CHR`。所以类型名
  /// （`native_type_name()`）是这里补上的那一半。
  static uvcpp_db_value cell_value(oci_ub2 data_type, int precision, int scale,
                                   const std::string& text) {
    if (data_type == kOciSqlTBin) {
      std::string bytes;
      if (hex_decode(text, &bytes)) return uvcpp_db_value::blob(bytes);
    }
    if (data_type == kOciSqlTNum && scale > 0) {
      // scale == -127 / 0 表示"未声明/整数"，那些走原样文本（旧行为）。
      const int p = precision > 0 ? precision : -1;
      return uvcpp_db_value::decimal(text, p, scale);
    }
    if (data_type == kOciSqlTTimestampTz || data_type == kOciSqlTTimestampLtz) {
      int64_t us = 0;
      int off = 0;
      std::string canonical;
      if (parse_timestamp_tz(text, &us, &off, &canonical)) {
        return uvcpp_db_value::timestamp_tz(us, off, canonical);
      }
      return uvcpp_db_value(text);
    }
    return uvcpp_db_value(text);
  }

  /// 按 dty 给一个稳定的类型名（`native_type_name()` 用）。
  static const char* oci_type_name(oci_ub2 data_type) {
    switch (data_type) {
      case kOciSqlTNum: return "NUMBER";
      case kOciSqlTDat: return "DATE";
      case kOciSqlTTimestamp: return "TIMESTAMP";
      case kOciSqlTTimestampTz: return "TIMESTAMP WITH TIME ZONE";
      case kOciSqlTTimestampLtz: return "TIMESTAMP WITH LOCAL TIME ZONE";
      case kOciSqlTChr: return "VARCHAR2";
      case kOciSqlTBin: return "RAW";
      default: return "";
    }
  }

  /// 把 `columns_` 缓冲里当前这一行的值追加到 `out`。
  ///
  /// 两个调用点（执行时已经取到的第一行、fetch 循环里的每一行）共用它：
  /// 两份逐字相同的循环散在两处，改一处忘一处就是"第一行和后面的行不一样"。
  void append_columns_row(uvcpp_db_table* out) {
    uvcpp_db_row& row = out->add_row();
    build_columns_row(&row);
  }

  /// 把当前行（`OCIStmtFetch2` 刚取到的那些缓冲）填进 `row`。
  /// 整表取回与流式取行共用 —— 两边的取值规则必须一模一样。
  void build_columns_row(uvcpp_db_row* out_row) {
    uvcpp_db_row& row = *out_row;
    for (size_t i = 0; i < columns_.size(); ++i) {
      const column_desc& c = columns_[i];
      if (c.indicator < 0) {
        row.push(uvcpp_db_value());
        continue;
      }
      // 长度取 `rlenp`（`OCIStmtFetch2` 在 `SQLT_CHR` 下写的是实际字节
      // 数）；**指示器不是长度** —— 成功取到一列时它的值是 `-65536` 一类的
      // 内部标记，只有 NULL 时才是 `-1`。
      size_t len = static_cast<size_t>(c.length);
      if (len == 0) {
        // 兜底：极少数列上 `rlenp` 会被写成 0 而缓冲里其实有值（实测
        // `SELECT COUNT(*)` 在个别 23c 客户端/19c 服务端组合上出现过一次）。
        // 字符串通道的内容不带内嵌 NUL，按 `strlen` 截到缓冲末尾即可。
        const char* p = &c.buffer[0];
        const size_t room = c.buffer.size();
        while (len < room && p[len] != '\0') ++len;
      }
      if (len > c.buffer.size()) len = c.buffer.size();
      uvcpp_db_value v =
          cell_value(c.data_type, c.precision, c.scale,
                     std::string(&c.buffer[0], len));
      v.set_native_type_name(oci_type_name(c.data_type));
      row.push(std::move(v));
    }
  }

  /// 给每一列定义输出缓冲。必须在 `OCIStmtExecute` **之后**调用（列描述符
  /// 那时才存在），且在第一次 fetch 之前。
  uvcpp_db_status define_columns(OCIStmt* stmt, std::string* err) {
    for (size_t i = 0; i < columns_.size(); ++i) {
      column_desc& c = columns_[i];
      if (c.index == 0) {
      }
      c.indicator = 0;
      c.length = 0;
      c.rcode = 0;
      const oci_sword rc = api().OCIDefineByPos(
          stmt, &c.define, err_, static_cast<oci_ub4>(c.index), &c.buffer[0],
          static_cast<oci_sb4>(c.data_size), kOciSqlTChr, &c.indicator,
          &c.length, &c.rcode, kOciDefault);
      if (!oci_ok(rc)) {
        *err = "Oracle 定义输出列失败：" + oci_error_text(err_);
        return uvcpp_db_status::EXEC_FAILED;
      }
    }
    return uvcpp_db_status::OK;
  }

  /// 把被截断的列缓冲放大一倍（不超过上限）。返回 true 表示"还有空间，值得
  /// 重取一次"；false 表示已经到上限，报错更诚实。
  bool grow_columns() {
    bool grew = false;
    for (size_t i = 0; i < columns_.size(); ++i) {
      column_desc& c = columns_[i];
      if (c.indicator >= 0) continue;  // 这一列没截断
      if (c.data_size >= kMaxColumnBytes) continue;
      const size_t doubled = static_cast<size_t>(c.data_size) * 2;
      c.data_size = static_cast<oci_sb4>(
          std::min<size_t>(doubled, kMaxColumnBytes));
      c.buffer.assign(c.data_size, '\0');
      grew = true;
    }
    return grew;
  }

  /// 截断后重取：重新执行一次语句（游标已经不在首行），再按放大后的缓冲
  /// 重新 define 一遍。
  ///
  /// 这会把结果集从头再拉一遍而不是"从断点继续" —— OCI 没有"回到上一行"的接口，
  /// 而这里唯一会给调用方看到的就是**最终结果**，所以对的。代价只在真碰上长列时
  /// 付一次。
  uvcpp_db_status refetch_after_truncation(OCIStmt* stmt, uvcpp_db_table* out,
                                            std::string* err) {
    out->clear();
    const oci_sword rc =
        api().OCIStmtExecute(svc_, stmt, err_, 0, 0, nullptr, nullptr, 0);
    if (!oci_ok(rc)) {
      *err = "Oracle 重取被截断的列失败：" + oci_error_text(err_);
      return uvcpp_db_status::EXEC_FAILED;
    }
    const uvcpp_db_status dst = define_columns(stmt, err);
    if (!uvcpp_db_ok(dst)) return dst;

    for (;;) {
      const oci_sword fr =
          api().OCIStmtFetch2(stmt, err_, 1, kOciFetchNext, 0, 0);
      if (fr == kOciNoData) break;
      if (!oci_ok(fr)) {
        const std::string why = oci_error_text(err_);
        if (why.compare(0, 8, "ORA-01406") == 0 && grow_columns()) {
          return refetch_after_truncation(stmt, out, err);
        }
        *err = "Oracle 取行失败：" + why;
        return uvcpp_db_status::EXEC_FAILED;
      }
      append_columns_row(out);
    }
    return uvcpp_db_status::OK;
  }

  /// `begin()` 之外发一条自管理的语句（会话设置、内部查询用）。带自动提交。
  void execute_autocommit(const std::string& sql) {
    if (svc_ == nullptr) return;
    OCIStmt* stmt = nullptr;
    if (!oci_ok(api().OCIHandleAlloc(env_, reinterpret_cast<void**>(&stmt),
                                     kOciHtypeStmt, 0, nullptr))) {
      return;
    }
    const oci_sword prc = api().OCIStmtPrepare(
        stmt, err_, reinterpret_cast<const oci_text*>(sql.c_str()),
        static_cast<oci_ub4>(sql.size()), kOciNtvSyntax, 0);
    if (oci_ok(prc)) {
      api().OCIStmtExecute(svc_, stmt, err_, 1, 0, nullptr, nullptr,
                           kOciCommitOnSuccess);
    }
    api().OCIHandleFree(stmt, kOciHtypeStmt);
  }

  /// 保存点语句：准备 + 执行，**固定 `OCI_DEFAULT`**（不许隐式提交）。
  ///
  /// 与 `execute()` 的差别只有模式那一位。不能复用 `execute()`，因为它在事务
  /// 外时会带 `OCI_COMMIT_ON_SUCCESS` —— 而 `begin()` 只翻一个本地布尔，Oracle
  /// 服务端并没有"显式开了个事务"这回事；`SAVEPOINT` 若被隐式提交，它当场失效，
  /// `ROLLBACK TO` 紧接着报 ORA-01086。
  ///
  /// 错误按 `execute()` 的同一口径分档：ORA-00900 一族算 `PREPARE_FAILED`，
  /// "保存点不存在"（ORA-01086）这类算 `EXEC_FAILED`。
  uvcpp_db_status exec_savepoint_sql(const std::string& sql, std::string* err) {
    if (svc_ == nullptr) {
      *err = "Oracle 连接没打开";
      return uvcpp_db_status::NOT_CONNECTED;
    }
    stmt_holder st(this);
    if (!st.valid()) {
      *err = "分配 Oracle 语句句柄失败：" + oci_error_text(err_);
      return uvcpp_db_status::NOT_CONNECTED;
    }
    const oci_sword prc = api().OCIStmtPrepare(
        st.stmt, err_, reinterpret_cast<const oci_text*>(sql.c_str()),
        static_cast<oci_ub4>(sql.size()), kOciNtvSyntax, 0);
    if (!oci_ok(prc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 保存点语句准备失败：" + why + "（SQL：" + sql_brief(sql) +
             "）";
      return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                         : uvcpp_db_status::EXEC_FAILED;
    }
    const oci_sword rc = api().OCIStmtExecute(svc_, st.stmt, err_, 1, 0,
                                              nullptr, nullptr, kOciDefault);
    if (!oci_ok(rc)) {
      const std::string why = oci_error_text(err_);
      *err = "Oracle 保存点语句执行失败：" + why + "（SQL：" + sql_brief(sql) +
             "）";
      return is_prepare_class_error(why) ? uvcpp_db_status::PREPARE_FAILED
                                         : uvcpp_db_status::EXEC_FAILED;
    }
    return uvcpp_db_status::OK;
  }

  // -------------------------------------------------------------------------
  // 状态
  // -------------------------------------------------------------------------

  /// 一列的缓冲与 define 状态。
  struct column_desc {
    oci_ub4 index = 0;         // OCIDefineByPos 的位置（1 起）
    oci_ub2 data_type = 0;     // OCI_ATTR_DATA_TYPE；RAW 列要 hex 解码
    oci_sb4 data_size = 0;    // 缓冲字节数
    std::vector<char> buffer;  // 定长输出缓冲
    OCIDefine* define = nullptr;
    /// NUMBER 的声明 precision / scale（不带括号的 NUMBER 给 0 / -127）。
    /// 只有 `data_type == SQLT_NUM` 时可信。
    int precision = 0;
    int scale = 0;
    /// **`sb2`，不是 `sb4`**：OCI 只写 2 个字节，类型写宽了 NULL 就认不出来
    /// （详见 `uvcpp_db_oracle_api.h` 里 `oci_define_by_pos_fn` 的注释）。
    oci_sb2 indicator = 0;  // -1 = NULL
    oci_ub2 length = 0;
    oci_ub2 rcode = 0;
  };

  /// 一个参数的私有绑定存储（理由见 `bind_all`）。
  struct bound_param {
    std::string text;
    oci_sb2 indicator = 0;
    oci_ub2 actual_len = 0;
    oci_ub2 rcode = 0;
  };

  OCIEnv* env_ = nullptr;
  OCIError* err_ = nullptr;
  OCISvcCtx* svc_ = nullptr;
  bool in_transaction_ = false;
  int timeout_ms_ = 0;

  std::vector<column_desc> columns_;
  std::vector<bound_param> bound_;
  std::vector<OCIBind*> handles_;
};

std::unique_ptr<uvcpp_db_driver> uvcpp_db_make_oracle() {
  return std::unique_ptr<uvcpp_db_driver>(new oracle_driver());
}

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE && UVCPP_DB_ORACLE_ENABLE

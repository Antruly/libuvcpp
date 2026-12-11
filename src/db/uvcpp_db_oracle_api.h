/**
 * @file src/db/uvcpp_db_oracle_api.h
 * @brief Oracle OCI 函数表：符号清单 + **自己声明的**函数签名。
 * @author zhuweiye
 * @version 1.0.0
 *
 * **私有头**，理由同 `uvcpp_db_runtime_load.h`。
 *
 * ## 为什么不用 `<oci.h>`
 *
 * Oracle 的 C 客户端有两种装法：Basic（只有 `libclntsh.so`）与 SDK（多一份
 * `oci.h` + 导入库）。本后端只对前者有要求 —— 使用者装没装 SDK、装的是哪一版
 * SDK，都不该影响 `clone && cmake && make`。而这份头真正的用处只有两件：
 *
 *   1. 拿到 `OCI*` 符号的**函数签名**；
 *   2. 拿到一批 `OCI_ATTR_*` / `OCI_HTYPE_*` 常量。
 *
 * 两件都能在这里自己写死。第 1 件本来也是运行时加载那种形状唯一要的东西：
 * 函数指针的签名必须与客户端库里的真函数逐字一致（调用约定对不上就是栈错位），
 * 所以下面每个签名都对照过真库的导出与反汇编（`nm -D` / `objdump -d`），
 * 而不是照着记忆抄。第 2 件取的是 OCI 从 10.2 起**没变过**的那一小批。
 *
 * 代价是这份头属于本仓库，它错了编译器不会替我们发现。所以下面只放**确实用到**
 * 的符号/常量；每多一个都多一处对不上的机会。判据在 `open()` 里：一个符号缺了
 * 就整张表作废，报的是**缺哪个符号**，不是等到第一次调用跳到空指针。
 *
 * ## API 下限：11.1
 *
 * 只用 10.2 / 11.1 就有的调用：
 *
 *   `OCIEnvNlsCreate` / `OCIHandleAlloc` / `OCIHandleFree` / `OCILogon2` /
 *   `OCILogoff` / `OCIStmtPrepare` / `OCIStmtExecute` / `OCIStmtFetch2` /
 *   `OCIDefineByPos` / `OCIBindByPos` / `OCIParamGet` / `OCIAttrGet` /
 *   `OCIAttrSet` / `OCITransCommit` / `OCITransRollback` / `OCIErrorGet` /
 *   `OCIPing`（11.1 起）。
 *
 * **不用** `OCIStmtPrepare2/OCIStmtRelease`（11.2 的会话池配套）、
 * `OCISessionGet/OCISessionRelease`、`OCIStmtGetNextResult`、`OCILob*`。
 *
 * ## 两处签名与"官方文档顺序"的说明
 *
 * `OCIDefineByPos` / `OCIBindByPos` 的第 1、2 个参数分别是 **语句句柄**与
 * **输出指针**。这不是笔误：本仓在 23c 客户端上量过（拿反了返回
 * `OCI_INVALID_HANDLE`），并与 `libclntsh` 里这两个函数的入口反汇编对过 ——
 * 它校验的第一个句柄是 statement（魔数 + 类型字节），第二个才是 error。11.1
 * 的 `oci.h` 里也是这个顺序。
 */

#pragma once
#ifndef SRC_DB_UVCPP_DB_ORACLE_API_H
#define SRC_DB_UVCPP_DB_ORACLE_API_H

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE && UVCPP_DB_ORACLE_ENABLE

#include <cstddef>
#include <cstdint>
#include <string>

namespace uvcpp {
namespace db_detail {

// OCI 的固定宽度整数与字符类型。宽度是 OCI 的 ABI 的一部分：
// `sword`/`sb4` 都是 32 位有符号、`ub4` 32 位无符号、`ub2` 16 位、`ub1` 8 位、
// `OraText` 是 `char`（字符集由 `OCIEnvNlsCreate` 定，不是由 `wchar_t` 定）。
typedef std::int32_t oci_sword;
typedef std::uint32_t oci_ub4;
typedef std::int32_t oci_sb4;
typedef std::int16_t oci_sb2;
typedef std::uint16_t oci_ub2;
typedef std::uint8_t oci_ub1;
typedef std::int8_t oci_sb1;
typedef char oci_text;

// 句柄一律是不完整类型：调用点只把它们当不透明指针转手，从不 deref，
// 所以完全不需要（也不能）知道布局 —— LOB/日期那些版本敏感的结构体正是
// 靠"只用字符串通道"绕开的。
struct OCIEnv;
struct OCIError;
struct OCISvcCtx;
struct OCIStmt;
struct OCIDefine;
struct OCIBind;
struct OCIParam;

// ---- 常量（10.2 起未变的那一批） ----

// 句柄类型（`OCIHandleAlloc` / `OCIHandleFree` / `OCIAttrGet` 的第 2 参）
constexpr oci_ub4 kOciHtypeEnv = 1;
constexpr oci_ub4 kOciHtypeError = 2;
constexpr oci_ub4 kOciHtypeSvcCtx = 3;
constexpr oci_ub4 kOciHtypeStmt = 4;
// 参数描述符（`OCIParamGet` 拿到的那个），属性读取时的句柄类型
constexpr oci_ub4 kOciDtypeParam = 53;

// 环境与执行模式
constexpr oci_ub4 kOciThreaded = 0x0001;
constexpr oci_ub4 kOciDefault = 0x0000;
// `OCI_COMMIT_ON_SUCCESS` 是 **0x20**，不是 0x02 —— 0x02 是 `OCI_EXACT_FETCH`。
// 拿错的那个值不会报错：语句照常执行、只是**不提交**，症状是"写入成功但另一个
// 连接看不见 / 表被这把未提交的锁挡住"（`DROP` 报 `ORA-00054`）。这是实测出来的。
constexpr oci_ub4 kOciCommitOnSuccess = 0x0020;
constexpr oci_ub4 kOciNtvSyntax = 0x0001;
constexpr oci_ub2 kOciFetchNext = 0x0002;

// 返回码
constexpr oci_sword kOciSuccess = 0;
constexpr oci_sword kOciSuccessWithInfo = 1;
constexpr oci_sword kOciNoData = 100;
constexpr oci_sword kOciError = -1;
constexpr oci_sword kOciInvalidHandle = -2;

// `SQLT_*`：本后端只用字符串通道，故只有 `SQLT_CHR`。
constexpr oci_ub2 kOciSqlTChr = 1;
// 读参数描述符时用来判类型的几个 dty（`OCI_ATTR_DATA_TYPE` 的取值，取自 19c
// 服务端实测；`SQLT_CHR=1`、`SQLT_NUM=2`、`SQLT_DAT=12`、`SQLT_TIMESTAMP=187`）。
constexpr oci_ub2 kOciSqlTNum = 2;
constexpr oci_ub2 kOciSqlTDat = 12;
constexpr oci_ub2 kOciSqlTTimestamp = 187;
/// `SQLT_BIN`：`RAW` 列的 dty。本后端把它按**十六进制文本**进出（见
/// `uvcpp_db_oracle.cpp` 的 `hex_decode` / `hex_encode`）—— 字符串通道对二进制
/// 列能拿到的就是这形态。
constexpr oci_ub2 kOciSqlTBin = 23;
/// `SQLT_TIMESTAMP_TZ` / `SQLT_TIMESTAMP_LTZ`：带时区的两个 TIMESTAMP 变体。
/// 字符串通道给的是带偏移的文本（会话 `NLS_TIMESTAMP_TZ_FORMAT` 决定形状），
/// `open()` 把那个格式也固定成与另外两个 NLS 同一形状。
constexpr oci_ub2 kOciSqlTTimestampTz = 188;
constexpr oci_ub2 kOciSqlTTimestampLtz = 232;

// 参数描述符上的属性号（`OCIParamGet` + `OCIAttrGet`）
constexpr oci_ub4 kOciAttrDataSize = 1;  // 列声明的最大长度（字节 / 字符，按类型）
constexpr oci_ub4 kOciAttrDataType = 2;  // OCI 的 dty（NUMBER=2、DATE=12、…）
constexpr oci_ub4 kOciAttrName = 4;      // 列名
constexpr oci_ub4 kOciAttrPrecision = 5; // NUMBER 的 p（其余类型无意义）
constexpr oci_ub4 kOciAttrScale = 6;     // NUMBER 的 s
constexpr oci_ub4 kOciAttrIsNull = 7;    // 是否可空

// 语句句柄上的属性号
constexpr oci_ub4 kOciAttrRowCount = 9;    // DML 影响行数 / 已取出行数
constexpr oci_ub4 kOciAttrParamCount = 18; // 结果集列数

// `OCIEnvNlsCreate` 的字符集 id：873 = AL32UTF8。
constexpr oci_ub2 kOciCharsetAl32Utf8 = 873;

// ---- 函数签名 ----

typedef oci_sword (*oci_env_nls_create_fn)(
    OCIEnv**, oci_ub4, void*, void* (*)(size_t),
    void* (*)(void*, size_t), void (*)(void*, void*), size_t, void**,
    oci_ub2, oci_ub2);
// 最后一个参数是 `void**`（`OCIEnvCreate` 型的第 8 参，保留位）；不是笔误。
typedef oci_sword (*oci_handle_alloc_fn)(const void*, void**, oci_ub4, size_t,
                                         void**);
typedef oci_sword (*oci_handle_free_fn)(void*, oci_ub4);
typedef oci_sword (*oci_logon2_fn)(OCIEnv*, OCIError*, OCISvcCtx**,
                                   const oci_text*, oci_ub4, const oci_text*,
                                   oci_ub4, const oci_text*, oci_ub4, oci_ub4);
typedef oci_sword (*oci_logoff_fn)(OCISvcCtx*, OCIError*);
typedef oci_sword (*oci_stmt_prepare_fn)(OCIStmt*, OCIError*, const oci_text*,
                                         oci_ub4, oci_ub4, oci_ub4);
typedef oci_sword (*oci_stmt_execute_fn)(OCISvcCtx*, OCIStmt*, OCIError*,
                                         oci_ub4, oci_ub4, const void*, void*,
                                         oci_ub4);
typedef oci_sword (*oci_stmt_fetch2_fn)(OCIStmt*, OCIError*, oci_ub4, oci_ub2,
                                        oci_sb4, oci_ub4);
// `dty` 是 `ub2`、`dsize` 是 `sb4`、`indp` 是 **`sb2*`** —— 三者的宽度各不
// 相同，写错不会报错：`indp` 写成 `sb4*` 时 OCI 只写低 2 字节，高 2 字节留着
// 调用方初始化时的值，于是"NULL 的 -1"读成 65535（正数）、"非 NULL 的 0"读成
// `-65536` —— 实测把 NULL 读成了空串。
typedef oci_sword (*oci_define_by_pos_fn)(OCIStmt*, OCIDefine**, OCIError*,
                                          oci_ub4, void*, oci_ub2, oci_sb4,
                                          oci_sb2*, oci_ub2*, oci_ub2*,
                                          oci_ub4);
typedef oci_sword (*oci_bind_by_pos_fn)(OCIStmt*, OCIBind**, OCIError*, oci_ub4,
                                        void*, oci_sb4, oci_ub2, oci_sb2*,
                                        oci_ub2*, oci_ub2*, oci_ub4, oci_ub4*,
                                        oci_ub4);
typedef oci_sword (*oci_param_get_fn)(const void*, oci_ub4, OCIError*, void**,
                                      oci_ub4);
typedef oci_sword (*oci_attr_get_fn)(const void*, oci_ub4, void*, oci_ub4*,
                                     oci_ub4, OCIError*);
typedef oci_sword (*oci_attr_set_fn)(void*, oci_ub4, const void*, oci_ub4,
                                     oci_ub4, OCIError*);
typedef oci_sword (*oci_trans_fn)(OCISvcCtx*, OCIError*, oci_ub4);
typedef oci_sword (*oci_error_get_fn)(void*, oci_ub4, oci_text*, oci_sb4*,
                                      oci_text*, oci_ub4, oci_ub4);
typedef oci_sword (*oci_ping_fn)(OCISvcCtx*, OCIError*, oci_ub4);

/// 符号清单**只写一遍**：成员声明、直接链接表（本后端没有）与 `dlsym` 绑定
/// 都由它展开。清单与 `nm -D libclntsh.so` 的导出逐条核过。
#define UVCPP_DB_ORACLE_SYMBOLS(X) \
  X(OCIEnvNlsCreate)               \
  X(OCIHandleAlloc)                \
  X(OCIHandleFree)                 \
  X(OCILogon2)                     \
  X(OCILogoff)                     \
  X(OCIStmtPrepare)                \
  X(OCIStmtExecute)                \
  X(OCIStmtFetch2)                 \
  X(OCIDefineByPos)                \
  X(OCIBindByPos)                  \
  X(OCIParamGet)                   \
  X(OCIAttrGet)                    \
  X(OCIAttrSet)                    \
  X(OCITransCommit)                \
  X(OCITransRollback)              \
  X(OCIErrorGet)                   \
  X(OCIPing)

/// 函数表。成员名 = 符号名，类型 = 上面那些手写签名。
struct oracle_api {
  // 没有 `<oci.h>` 可以 `decltype`，所以每个成员的类型写在**签名那一节**里
  // （一个一个具名的 typedef，而不是内联函数指针类型）：签名是这份头里最容易抄错
  // 的东西，给它一个名字，`grep oci_bind_by_pos_fn` 就能把"声明"和"调用点"一起找出来。
  oci_env_nls_create_fn OCIEnvNlsCreate;
  oci_handle_alloc_fn OCIHandleAlloc;
  oci_handle_free_fn OCIHandleFree;
  oci_logon2_fn OCILogon2;
  oci_logoff_fn OCILogoff;
  oci_stmt_prepare_fn OCIStmtPrepare;
  oci_stmt_execute_fn OCIStmtExecute;
  oci_stmt_fetch2_fn OCIStmtFetch2;
  oci_define_by_pos_fn OCIDefineByPos;
  oci_bind_by_pos_fn OCIBindByPos;
  oci_param_get_fn OCIParamGet;
  oci_attr_get_fn OCIAttrGet;
  oci_attr_set_fn OCIAttrSet;
  oci_trans_fn OCITransCommit;
  oci_trans_fn OCITransRollback;
  oci_error_get_fn OCIErrorGet;
  oci_ping_fn OCIPing;
};

/// 取函数表。**永不返回空**：加载失败时返回的是一张全空的表，调用点靠
/// `uvcpp_db_oracle_load_error()` 先挡一道（`open()` 里的第一件事）。
const oracle_api& uvcpp_db_oracle_api();

/// 加载失败的原因（人读的一句话）；成功是空串。**进程级、只算一次**
/// （`dlopen` 打开的那份句柄永不释放，理由见 `uvcpp_db_runtime_load.h`）。
const std::string& uvcpp_db_oracle_load_error();

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE && UVCPP_DB_ORACLE_ENABLE
#endif  // SRC_DB_UVCPP_DB_ORACLE_API_H

/**
 * @file tests/functional/db_oracle_nodrv_func.cpp
 * @brief 数据库模块 · Oracle 后端：**客户端库不在**时的行为。
 *
 * ## 这条用例在验什么
 *
 * Oracle 的客户端库（`libclntsh`）**不可再分发**，本仓不打包、不附带、不下载。
 * 缺库是预期之内的部署形态，不是错误。这条用例钉住这个形态下的三件事：
 *
 *   1. `open("oracle://…")` 回 **`NO_DRIVER`** —— 不崩、不 abort，也不是"连接
 *      失败"那种含糊的码；
 *   2. `last_error()` 是一句**人话**：说得出它试过什么（`UVCPP_DB_ORACLE_LIBRARY`
 *      那个值），并且**写明两条出路**（自己装 Instant Client，或设那个环境变量）；
 *   3. **同一进程里别的后端照常可用**（下面真跑一遍 SQLite 的建表/插入/查询/
 *      读回）—— "少一份 Oracle 动态库"不该波及整份库。
 *
 * ## 怎么把"库不在"确定性地做出来
 *
 * 不去卸载任何东西，而是把 `UVCPP_DB_ORACLE_LIBRARY` 指到一个**不存在的路径**上。
 * 这是那个旋钮写在文档里的用途（`src/db/uvcpp_db_runtime_load.h`：指到不存在的
 * 路径即可确定性地复现"这台机器没装客户端库"）；它同时还是"显式指定就该是显式
 * 的"那条约定的结果 —— 环境变量一设，候选名一个都不再试。
 *
 * **必须在自己的进程里跑**，所以这是独立目标而不是并进 `db_oracle_func.cpp`：
 * 符号加载走 magic static，进程内一旦成功加载过，之后再设环境变量也不生效
 * （那是"句柄永不释放"的直接后果）。
 *
 * ## 前提由 ctest 给（`tests/functional/CMakeLists.txt` 里那条 ENVIRONMENT）
 *
 * 没设这个变量、或它指到一个**真实存在**的文件 → **红**（退出码 1），不是跳过：
 * 前提完全在我们手里，没有"机器没配好"可以当借口（与 `db_odbc_nodrv_func` 同一条
 * 规矩）。
 *
 * 手动跑：
 *     `UVCPP_DB_ORACLE_LIBRARY=/nonexistent/libclntsh.so \
 *      ./test_db_oracle_nodrv_func`
 */

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include <db/uvcpp_db.h>

namespace {

using uvcpp::uvcpp_db_status;

bool path_exists(const std::string& p) {
  std::FILE* f = std::fopen(p.c_str(), "rb");
  if (f == nullptr) return false;
  std::fclose(f);
  return true;
}

int premise_broken(const std::string& why) {
  std::cerr << "这一条用例的前提没满足：" << why << "\n"
            << "它必须在 UVCPP_DB_ORACLE_LIBRARY 指向一个**不存在**的路径时跑"
               "（ctest 那边由 tests/functional/CMakeLists.txt 的 ENVIRONMENT "
               "属性设好）。手动跑的话：\n"
            << "  UVCPP_DB_ORACLE_LIBRARY=/nonexistent/libclntsh.so "
               "./test_db_oracle_nodrv_func\n"
            << "（Windows 上用 Z:/nonexistent/oci.dll 这种肯定不存在的路径）"
            << std::endl;
  return 1;
}

int failures = 0;

void check(bool ok, const std::string& what) {
  if (ok) {
    std::cout << "  [ok]   " << what << std::endl;
  } else {
    std::cout << "  [FAIL] " << what << std::endl;
    ++failures;
  }
}

}  // namespace

int main() {
  const char* override_path = std::getenv("UVCPP_DB_ORACLE_LIBRARY");
  if (override_path == nullptr || *override_path == '\0') {
    return premise_broken("UVCPP_DB_ORACLE_LIBRARY 没设");
  }
  if (path_exists(override_path)) {
    return premise_broken(std::string("UVCPP_DB_ORACLE_LIBRARY 指的 ") +
                          override_path +
                          " 真的存在 —— 那这一条就变成了「库在、连不上」，"
                          "测的不是同一件事");
  }

  // 先确认这份构建真的带了 Oracle 后端：CMake 那边已经把"没编进来"的用例摘掉
  // 了（`NOT UVCPP_ENABLE_DB_ORACLE` 那条 FILTER），所以走到这里还说没有就是
  // 配置错了 —— 报错，不跳过。
  if (uvcpp::uvcpp_db_drivers().find("oracle") == std::string::npos) {
    std::cerr << "这份构建没有 Oracle 后端（已编入：" << uvcpp::uvcpp_db_drivers()
              << "）—— 这一条用例不该被注册" << std::endl;
    return 1;
  }

  std::cout << "-- Oracle 后端在、客户端库不在 --" << std::endl;

  uvcpp::uvcpp_db_client oracle;
  const uvcpp_db_status st =
      oracle.open("oracle://u:p@127.0.0.1:1521/uvcpp_nodrv");
  check(st == uvcpp_db_status::NO_DRIVER,
        "open() 回 NO_DRIVER（不是 OPEN_FAILED、更不是崩）");
  check(!oracle.is_open(), "打不开之后 is_open() 必须是 false");

  const std::string err = oracle.last_error();
  check(err.find("加载 Oracle 客户端库") != std::string::npos,
        "last_error 说得清是**客户端库**没加载上（而不是「连接失败」）");
  check(err.find("UVCPP_DB_ORACLE_LIBRARY=") != std::string::npos,
        "last_error 里带上了试过的环境变量名");
  check(err.find(override_path) != std::string::npos,
        std::string("last_error 里带上了解析出的路径本身（") + override_path +
            "）");
  check(err.find("Oracle Instant Client") != std::string::npos,
        "last_error 给出了「自己装 Instant Client」这条出路");
  check(err.find("不打包") != std::string::npos,
        "last_error 写清了本仓不打包、不附带、不下载 Oracle 二进制");
  if (failures != 0) {
    // 错误信息本身不对时，别接着跑 SQLite 那一段 —— 那会把"报错写得不清楚"
    // 淹没在一串无关的通过里。
    std::cerr << "last_error 原文：" << err << std::endl;
  }

  // 同一进程里再开一次：加载失败这件事被 magic static 记着，第二次必须还是
  // NO_DRIVER —— 而不是"第一次失败、第二次换条路"。
  uvcpp::uvcpp_db_client oracle_again;
  check(oracle_again.open("oracle://u:p@127.0.0.1:1521/uvcpp_nodrv") ==
            uvcpp_db_status::NO_DRIVER,
        "同一进程里第二次 open 同样回 NO_DRIVER");
  check(!oracle_again.is_open(), "第二次也没打开");

  // 其他后端照常 —— 这才是"一份二进制带全部功能、要 Oracle 的只多装一份动态库"
  // 的后半句。用**这一份构建里编进来的**另一个后端：优先 SQLite（不落文件、
  // 不用临时目录），没有就用 MySQL / PostgreSQL 里的第一个。
  //
  // 一个别的后端都没有时（只编了 Oracle 的构建）这一段没有意义：打印一行
  // 然后跳过 —— 不记通过，也不记失败。那种构建里"别的后端照常"这句话根本
  // 表达不出来，假装它通过是假绿。
  const std::string drivers = uvcpp::uvcpp_db_drivers();
  std::string other_url;
  std::string other_label;
  if (drivers.find("sqlite") != std::string::npos) {
    other_url = "sqlite::memory:";
    other_label = "SQLite";
  } else if (drivers.find("mysql") != std::string::npos) {
    other_url = "mysql://127.0.0.1:1/uvcpp_nodrv";  // 只验"能造出来"，连不上也行
    other_label = "MySQL";
  } else if (drivers.find("postgres") != std::string::npos) {
    other_url = "postgresql://127.0.0.1:1/uvcpp_nodrv";
    other_label = "PostgreSQL";
  }

  if (other_url.empty()) {
    std::cout << "-- 这一份构建只有 Oracle 后端，没有别的可对照的后端 --"
              << std::endl;
  } else {
    std::cout << "-- 同一进程里 " << other_label << " 照常可用 --" << std::endl;
    uvcpp::uvcpp_db_client other;
    if (other_label == "SQLite") {
      check(other.open(other_url) == uvcpp_db_status::OK,
            other_label + " 后端照常打开");
    } else {
      // 非 SQLite 对照只验「驱动仍可用、没被 Oracle 的缺库拖下水」；
      // 127.0.0.1:1 本来就连不上，OPEN_FAILED 是预期，不是 NO_DRIVER。
      const uvcpp_db_status ost = other.open(other_url);
      check(ost != uvcpp_db_status::NO_DRIVER,
            other_label + " 后端驱动仍可用（连接失败属于预期，不是 NO_DRIVER）");
    }
    if (other_label == "SQLite") {
      check(other.execute("CREATE TABLE uvcpp_oracle_nodrv "
                          "(k INTEGER PRIMARY KEY, v TEXT)") ==
                uvcpp_db_status::OK,
            "建表");
      check(other.execute("INSERT INTO uvcpp_oracle_nodrv (k, v) VALUES (?, ?)",
                          {int64_t(7), std::string("仍然可用")}) ==
                uvcpp_db_status::OK,
            "插入一行（带参数）");
      uvcpp::uvcpp_db_table t;
      check(other.query("SELECT k, v FROM uvcpp_oracle_nodrv", &t) ==
                uvcpp_db_status::OK,
            "查回来");
      check(t.row_count() == 1, "一行");
      if (t.row_count() == 1) {
        check(t.at(0, 0).to_int64() == 7, "k 对得上");
        check(t.at(0, 1).to_text() == "仍然可用",
              "v 逐字节对得上（UTF-8 中文）");
      }
    }
    other.close();
    check(!other.is_open(), "close() 之后 is_open() 是 false");
  }

  std::cout << (failures == 0 ? "db_oracle_nodrv_func: 全部通过"
                              : "db_oracle_nodrv_func: 有失败")
            << std::endl;
  return failures == 0 ? 0 : 1;
}

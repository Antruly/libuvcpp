/**
 * @file tests/functional/db_scratch.h
 * @brief db 用例的临时库文件：**每进程一个名字，退出即删**。
 *
 * ## 为什么不是固定的 `/tmp/uvcpp-db-suite.db`
 *
 * 以前每个 db 用例都往临时目录里写一个**固定文件名**（`uvcpp-db-suite.db`、
 * `uvcpp-db-pool.db`、`uvcpp-db-async-cb.db` …）。单跑时看不出问题，两份进程
 * 同时跑就当场踩车：B 进程的 `DROP TABLE` / `CREATE TABLE` 落在 A 进程的行上，
 * 症状是 `table uvcpp_db_types already exists`、`no such table: uvcpp_db_savepoint`，
 * 或者卡在 `sqlite3_busy_timeout`（本机默认 5 s）里一条一条等。本机实测：
 * 同一个 `test_db_sqlite_func` 并发 6 份、跑 10 轮，**60 次里 53 次断言失败**；
 * 并发 8 份、跑 8 轮，**64 次全部以 exit 1 收场**（没有一次信号退出 —— 是断言
 * 失败，不是崩溃）。
 *
 * 「一份进程」不只来自 `ctest -j`：同一台机器上两个构建树同时跑 `ctest`、
 * 或 CI runner 上残留的上一次进程，都会落进同一个临时目录。所以文件名里
 * **必须有 pid**；序号是为了让同一个进程里的多条子用例互不相干（它们本来就
 * 各用各的表，不该共用同一个库文件）。
 *
 * ## 为什么要 RAII
 *
 * 固定文件名 + 不删 = 上一次的残留会影响下一次（`test_db_sqlite_func` 因此
 * 每次开头都要 `std::remove`）。改成每进程一个名字之后，"删除"就从"清场"
 * 变成了"别把临时目录撑爆"：100 MB 的 BLOB 导出、20 MB 的百万行库都不该留在
 * 盘上。析构删是唯一不会漏的写法 —— 用例中途 `return 1` 也照样删。
 */

#ifndef UVCPP_TESTS_FUNCTIONAL_DB_SCRATCH_H_
#define UVCPP_TESTS_FUNCTIONAL_DB_SCRATCH_H_

#include <cstdio>
#include <cstdlib>
#include <string>

#include <uv.h>

namespace uvcpp_db_test {

/// 测试用的临时目录。CI 的三个平台都有 TMPDIR/TEMP/TMP 之一，兜底给 /tmp。
inline std::string scratch_dir() {
  const char* keys[] = {"TMPDIR", "TEMP", "TMP"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
    const char* v = std::getenv(keys[i]);
    if (v != nullptr && *v != '\0') {
      std::string s(v);
      while (!s.empty() && (s[s.size() - 1] == '/' || s[s.size() - 1] == '\\')) {
        s.erase(s.size() - 1);
      }
      if (!s.empty()) return s;
    }
  }
  return "/tmp";
}

/// `<临时目录>/uvcpp-db-<tag>-<pid>-<n><ext>`：pid 隔离进程，序号隔离同进程的
/// 多条子用例。`n` 只增不减，所以即便同名 tag 被用两次也不会撞上。
inline std::string scratch_path(const std::string& tag,
                                const std::string& ext = ".db") {
  static unsigned counter = 0;
  ++counter;
  char pid[32];
  std::snprintf(pid, sizeof(pid), "%ld", static_cast<long>(uv_os_getpid()));
  return scratch_dir() + "/uvcpp-db-" + tag + "-" + pid + "-" +
         std::to_string(counter) + ext;
}

/// 一个本进程独占的临时文件，析构时删除（含 SQLite 的 `-journal` / `-wal` /
/// `-shm` 边车文件）。构造时**不**预先创建文件 —— SQLite 自己会建。
class scratch_file {
 public:
  explicit scratch_file(const std::string& tag,
                        const std::string& ext = ".db")
      : path_(scratch_path(tag, ext)) {}

  ~scratch_file() { remove(); }

  scratch_file(const scratch_file&) = delete;
  scratch_file& operator=(const scratch_file&) = delete;

  const std::string& path() const { return path_; }
  std::string url() const { return "sqlite://" + path_; }

  void remove() const {
    std::remove(path_.c_str());
    std::remove((path_ + "-journal").c_str());
    std::remove((path_ + "-wal").c_str());
    std::remove((path_ + "-shm").c_str());
  }

 private:
  std::string path_;
};

}  // namespace uvcpp_db_test

#endif  // UVCPP_TESTS_FUNCTIONAL_DB_SCRATCH_H_

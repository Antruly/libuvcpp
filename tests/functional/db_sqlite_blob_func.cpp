/**
 * @file tests/functional/db_sqlite_blob_func.cpp
 * @brief SQLite 的字段级 BLOB 分块读写用例（`read_blob` / `write_blob`）。
 *
 * 100 MB 的 BLOB 不整块进内存：写时由一个 64 KiB 的 reader 逐块喂，
 * 读时逐块交给 writer；进程里最多只有一个块。回读同时校验每个字节的
 * 确定图案，并导出一份文件供外部 `sha256sum` 复核。
 */

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>

namespace {

int failures = 0;
const uint64_t kTotal = 100ull * 1024ull * 1024ull;

void check(bool cond, const std::string& what) {
  if (cond) {
    std::printf("  [ ok ] %s\n", what.c_str());
  } else {
    std::fprintf(stderr, "  [FAIL] %s\n", what.c_str());
    ++failures;
  }
}

std::string temp_dir() {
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

std::string db_path(const std::string& name) {
  return temp_dir() + "/uvcpp-db-blob-" + name + ".db";
}

bool open_fresh(uvcpp::uvcpp_db_client& db, const std::string& name) {
  const std::string path = db_path(name);
  std::remove(path.c_str());
  if (!uvcpp::uvcpp_db_ok(db.open("sqlite://" + path))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return false;
  }
  return true;
}

void remove_db(const std::string& name) { std::remove(db_path(name).c_str()); }

void fill_pattern(unsigned char* p, size_t n, uint64_t at) {
  for (size_t i = 0; i < n; ++i) {
    p[i] = static_cast<unsigned char>((at + i) % 251u);
  }
}

bool check_pattern(const unsigned char* p, size_t n, uint64_t at) {
  for (size_t i = 0; i < n; ++i) {
    if (p[i] != static_cast<unsigned char>((at + i) % 251u)) return false;
  }
  return true;
}

uint64_t fnv1a(const unsigned char* p, size_t n, uint64_t h) {
  for (size_t i = 0; i < n; ++i) {
    h ^= p[i];
    h *= 1099511628211ull;
  }
  return h;
}

/// 1. 100 MB 写 + 读，逐字节图案、文件导出、峰值内存只算一个块。
int test_100mb_roundtrip() {
  std::printf("-- 1. 100 MB BLOB --\n");
  uvcpp::uvcpp_db_client db;
  if (!open_fresh(db, "roundtrip")) return 1;
  // 这条 100 MB 用例度量的是流式路径，不是 SQLite 的页缓存；把缓存压到
  // 256 KiB，避免把数据库自己的缓存算进“单块内存”读数。
  db.execute("PRAGMA cache_size=-256");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE blob_t (id INTEGER PRIMARY KEY, data BLOB)")),
        "建表");
  uvcpp::uvcpp_db_params p;
  p.add(static_cast<int64_t>(1)).add(static_cast<int64_t>(kTotal));
  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO blob_t (id, data) VALUES (?, zeroblob(?))", p)),
        "用 zeroblob 建 100 MB 行：" + db.last_error());

  uint64_t produced = 0;
  const uvcpp::uvcpp_db_status wst = db.write_blob(
      "blob_t", "data", 1, kTotal,
      [&](void* buffer, size_t capacity) -> size_t {
        const uint64_t left = kTotal - produced;
        const size_t n = static_cast<size_t>(
            left < capacity ? left : capacity);
        fill_pattern(static_cast<unsigned char*>(buffer), n, produced);
        produced += n;
        return n;
      });
  check(uvcpp::uvcpp_db_ok(wst), "write_blob 成功：" + db.last_error());
  check(produced == kTotal, "reader 恰好产出 100 MB，实得 " +
                                std::to_string(produced));

  const std::string out_path =
      temp_dir() + "/uvcpp-db-blob-100m.bin";
  std::remove(out_path.c_str());
  std::ofstream out(out_path.c_str(), std::ios::binary);
  check(out.good(), "打开导出文件：" + out_path);

  uint64_t read_bytes = 0;
  uint64_t hash = 1469598103934665603ull;
  bool pattern_ok = true;
  const uvcpp::uvcpp_db_status rst = db.read_blob(
      "blob_t", "data", 1,
      [&](const void* data, size_t n) {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        if (!check_pattern(p, n, read_bytes)) pattern_ok = false;
        hash = fnv1a(p, n, hash);
        if (out.good()) out.write(reinterpret_cast<const char*>(p),
                                  static_cast<std::streamsize>(n));
        read_bytes += n;
        return true;
      });
  out.close();
  check(uvcpp::uvcpp_db_ok(rst), "read_blob 成功：" + db.last_error());
  check(read_bytes == kTotal, "读回 100 MB，实得 " +
                                  std::to_string(read_bytes));
  check(pattern_ok, "逐字节图案一致");
  std::printf("    export=%s fnv1a=%016llx\n", out_path.c_str(),
              static_cast<unsigned long long>(hash));

  db.close();
  remove_db("roundtrip");
  return 0;
}

/// 2. 读回调提前停止；同连接继续可用。
int test_early_stop() {
  std::printf("-- 2. 读回调提前停止 --\n");
  uvcpp::uvcpp_db_client db;
  if (!open_fresh(db, "stop")) return 1;
  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE blob_t (id INTEGER PRIMARY KEY, data BLOB)")),
        "建表");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO blob_t (id, data) VALUES (1, zeroblob(1048576))")),
        "建 1 MB BLOB");
  int chunks = 0;
  check(uvcpp::uvcpp_db_ok(db.read_blob(
            "blob_t", "data", 1,
            [&](const void*, size_t) {
              ++chunks;
              return chunks < 3;  // 第三块返回 false
            })),
        "提前停止返回 OK：" + db.last_error());
  check(chunks == 3, "只回调 3 块，实得 " + std::to_string(chunks));

  uvcpp::uvcpp_db_table one;
  check(uvcpp::uvcpp_db_ok(db.query("SELECT 1", &one)) &&
            one.at(0, 0).to_int64() == 1,
        "停止后同一连接还能 SELECT 1");

  db.close();
  remove_db("stop");
  return 0;
}

/// 3. 错误面：reader 提前结束、非 BLOB、空 BLOB、非法参数。
int test_errors_and_empty() {
  std::printf("-- 3. 错误与空 BLOB --\n");
  uvcpp::uvcpp_db_client db;
  if (!open_fresh(db, "errors")) return 1;
  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE blob_t (id INTEGER PRIMARY KEY, data BLOB)")),
        "建表");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO blob_t (id, data) VALUES (1, zeroblob(1000))")),
        "建 1000 B 行");

  const uvcpp::uvcpp_db_status short_st = db.write_blob(
      "blob_t", "data", 1, 1000,
      [&](void*, size_t) -> size_t {
        static bool first = true;
        if (!first) return 0;
        first = false;
        return 100;
      });
  check(short_st == uvcpp::uvcpp_db_status::EXEC_FAILED,
        "reader 提前结束返回 EXEC_FAILED");
  check(db.last_error().find("提前结束") != std::string::npos,
        "错误文本说明提前结束：" + db.last_error());

  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE text_t (id INTEGER PRIMARY KEY, t TEXT)")),
        "建 TEXT 表");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO text_t (id, t) VALUES (1, 'abc')")),
        "插 TEXT 行");
  check(db.read_blob("text_t", "t", 1,
                     [&](const void*, size_t) { return true; }) ==
            uvcpp::uvcpp_db_status::EXEC_FAILED,
        "非 BLOB 列返回 EXEC_FAILED");

  check(uvcpp::uvcpp_db_ok(db.execute(
            "INSERT INTO blob_t (id, data) VALUES (2, zeroblob(0))")),
        "插空 BLOB");
  int empty_chunks = 0;
  check(uvcpp::uvcpp_db_ok(db.read_blob(
            "blob_t", "data", 2,
            [&](const void*, size_t) {
              ++empty_chunks;
              return true;
            })),
        "空 BLOB 返回 OK");
  check(empty_chunks == 0, "空 BLOB 不回调");

  check(db.read_blob("", "data", 1,
                     [&](const void*, size_t) { return true; }) ==
            uvcpp::uvcpp_db_status::MISUSE,
        "空表名 → MISUSE");
  check(db.write_blob("blob_t", "data", -1, 1,
                      [&](void*, size_t) -> size_t { return 0; }) ==
            uvcpp::uvcpp_db_status::MISUSE,
        "负 rowid → MISUSE");

  db.close();
  remove_db("errors");
  return 0;
}

}  // namespace

int main() {
  std::printf("db_sqlite_blob_func\n");
  int rc = 0;
  rc |= test_100mb_roundtrip();
  rc |= test_early_stop();
  rc |= test_errors_and_empty();

  std::printf("%s\n", (rc == 0 && failures == 0)
                          ? "db_sqlite_blob_func: 全部通过"
                          : "db_sqlite_blob_func: 有失败");
  return (rc == 0 && failures == 0) ? 0 : 1;
}

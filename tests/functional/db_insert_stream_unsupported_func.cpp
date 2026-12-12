/**
 * @file tests/functional/db_insert_stream_unsupported_func.cpp
 * @brief SQLite 没有通用流式 INSERT：`insert_stream()` 必须返回
 *        `UNSUPPORTED` + 原因，不能假装成功。不需要 URL。
 */

#include <cstdio>
#include <string>

#include <db/uvcpp_db.h>

int main() {
  uvcpp::uvcpp_db_client db;
  if (!uvcpp::uvcpp_db_ok(db.open("sqlite::memory:"))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return 1;
  }
  db.execute("CREATE TABLE t (id INT, b BLOB)");
  uvcpp::uvcpp_db_params params;
  params.add(static_cast<int64_t>(1));
  size_t calls = 0;
  std::string err;
  const uvcpp::uvcpp_db_status st = db.insert_stream(
      "INSERT INTO t (id, b) VALUES (?, ?)", params, 1,
      [&](void*, size_t) -> size_t {
        ++calls;
        return 0;
      },
      nullptr, uvcpp::uvcpp_db_blob_options(), &err);
  if (st != uvcpp::uvcpp_db_status::UNSUPPORTED) {
    std::fprintf(stderr, "[FAIL] SQLite insert_stream 应为 UNSUPPORTED，实得 %s\n",
                 uvcpp::uvcpp_db_status_name(st));
    return 1;
  }
  if (err.empty()) {
    std::fprintf(stderr, "[FAIL] UNSUPPORTED 必须带原因\n");
    return 1;
  }
  // 驱动不应该先读一遍数据再说不支持。
  if (calls != 0) {
    std::fprintf(stderr, "[FAIL] 不支持的后端不应调用 reader（实调 %zu 次）\n",
                 calls);
    return 1;
  }
  std::printf("db_insert_stream_unsupported_func: 全部通过（%s）\n",
              err.c_str());
  return 0;
}

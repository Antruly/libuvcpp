/**
 * @file tests/functional/db_pgsql_copy_func.cpp
 * @brief PostgreSQL 的 `insert_stream()`：COPY ... FROM STDIN 分块写入。
 *
 * 目标行是一张 `(id INT, payload BYTEA)`；reader 按 32 KiB 的 `bytea` 字节
 * 生成 `1\t\\x<hex>\n` 文本流，不把 8 MiB 的 payload 先在客户端拼成一整块。
 * 服务端用 `octet_length` 和 `encode(substring(...),'hex')` 核对。
 *
 * `UVCPP_DB_TEST_PGSQL_URL` 缺省时退出码 3（未判定）。
 */

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>

namespace {

int failures = 0;
void check(bool cond, const std::string& what) {
  if (cond) {
    std::printf("  [ ok ] %s\n", what.c_str());
  } else {
    std::fprintf(stderr, "  [FAIL] %s\n", what.c_str());
    ++failures;
  }
}

const uint64_t kPayload = 8ull * 1024 * 1024;

/// 输出 COPY text 格式的一行：`1\t\\x<hex>\n`。每个调用最多 cap 字节，
/// 不会把 payload 的另一份整块攒出来。
struct copy_reader {
  uint64_t pos = 0;
  bool prefix = false;
  bool suffix = false;

  size_t operator()(void* buf, size_t cap) {
    char* out = static_cast<char*>(buf);
    if (!prefix) {
      const char p[] = "1\t\\\\x";
      const size_t n = sizeof(p) - 1;
      if (cap < n) return 0;
      std::memcpy(out, p, n);
      prefix = true;
      return n;
    }
    if (pos < kPayload) {
      const size_t max_bytes = cap / 2;
      if (max_bytes == 0) return 0;
      const size_t n = static_cast<size_t>(
          (kPayload - pos) < max_bytes ? (kPayload - pos) : max_bytes);
      static const char kHex[] = "0123456789abcdef";
      for (size_t i = 0; i < n; ++i) {
        const unsigned char c =
            static_cast<unsigned char>(((pos + i) * 17 + 3) % 251);
        out[i * 2] = kHex[c >> 4];
        out[i * 2 + 1] = kHex[c & 0x0f];
      }
      pos += n;
      return n * 2;
    }
    if (!suffix) {
      if (cap < 1) return 0;
      out[0] = '\n';
      suffix = true;
      return 1;
    }
    return 0;
  }
};

}  // namespace

int main() {
  const char* url = std::getenv("UVCPP_DB_TEST_PGSQL_URL");
  const char* require = std::getenv("UVCPP_DB_TEST_REQUIRE");
  if (url == nullptr || *url == '\0') {
    if (require != nullptr && *require != '\0') {
      std::cerr << "UVCPP_DB_TEST_REQUIRE 已设，但 UVCPP_DB_TEST_PGSQL_URL 是空的"
                << std::endl;
      return 1;
    }
    std::cerr << "没有 UVCPP_DB_TEST_PGSQL_URL：PostgreSQL COPY insert_stream "
                 "**未判定**"
              << std::endl;
    return 3;
  }

  uvcpp::uvcpp_db_client db;
  if (!uvcpp::uvcpp_db_ok(db.open(url))) {
    std::fprintf(stderr, "open 失败：%s\n", db.last_error().c_str());
    return 1;
  }
  db.execute("DROP TABLE IF EXISTS uvcpp_copy_t");
  check(uvcpp::uvcpp_db_ok(db.execute(
            "CREATE TABLE uvcpp_copy_t (id INT PRIMARY KEY, payload BYTEA)")),
        "建表：" + db.last_error());

  copy_reader reader;
  int64_t affected = -1;
  std::string err;
  const uvcpp::uvcpp_db_status st = db.insert_stream(
      "COPY uvcpp_copy_t (id, payload) FROM STDIN", {}, 0, reader, &affected,
      uvcpp::uvcpp_db_blob_options(), &err);
  check(uvcpp::uvcpp_db_ok(st), "COPY insert_stream 成功：" + err);
  check(affected == 1, "影响 1 行（实得 " + std::to_string(affected) + "）");

  uvcpp::uvcpp_db_table t;
  check(uvcpp::uvcpp_db_ok(
            db.query("SELECT octet_length(payload), "
                     "encode(substring(payload from 1 for 8), 'hex') "
                     "FROM uvcpp_copy_t WHERE id = 1",
                     {}, &t)) &&
            t.row_count() == 1,
        "查询长度 / 前 8 字节：" + db.last_error());
  if (t.row_count() == 1) {
    check(t.at(0, 0).to_int64() == static_cast<int64_t>(kPayload),
          "服务端长度 = 8 MiB（实得 " +
              std::to_string(t.at(0, 0).to_int64()) + "）");
    std::string want_hex;
    static const char kHex[] = "0123456789abcdef";
    for (uint64_t i = 0; i < 8; ++i) {
      const unsigned char c =
          static_cast<unsigned char>((i * 17 + 3) % 251);
      want_hex.push_back(kHex[c >> 4]);
      want_hex.push_back(kHex[c & 0x0f]);
    }
    check(t.at(0, 1).to_text() == want_hex,
          "前 8 字节 SHA 前的文本：期望 " + want_hex + " 实得 " +
              t.at(0, 1).to_text());
  }

  // 参数化 INSERT 仍走不了 COPY，必须如实 UNSUPPORTED，且 reader 不被调用。
  {
    size_t calls = 0;
    uvcpp::uvcpp_db_params params;
    params.add(static_cast<int64_t>(2));
    const uvcpp::uvcpp_db_status ust = db.insert_stream(
        "INSERT INTO uvcpp_copy_t (id, payload) VALUES ($1, $2)", params, 1,
        [&](void*, size_t) -> size_t {
          ++calls;
          return 0;
        },
        nullptr, uvcpp::uvcpp_db_blob_options(), &err);
    check(ust == uvcpp::uvcpp_db_status::UNSUPPORTED,
          "参数化 INSERT 仍是 UNSUPPORTED（实得 " +
              std::string(uvcpp::uvcpp_db_status_name(ust)) + "）");
    check(calls == 0, "UNSUPPORTED 路径没有调用 reader");
  }

  db.execute("DROP TABLE IF EXISTS uvcpp_copy_t");
  db.close();
  std::printf("%s\n", failures == 0 ? "db_pgsql_copy_func: 全部通过"
                                    : "db_pgsql_copy_func: 有失败");
  return failures == 0 ? 0 : 1;
}

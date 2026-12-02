/**
 * @file tests/functional/db_pgsql_lockfree_func.cpp
 * @brief `uvcpp_db_pool` 的异步热路径：多生产者 + 无锁 MPSC 队列。
 *
 * `db_pgsql_async_func` 已经覆盖了单生产者、小并发、detach_loop 和 A/B；这里
 * 补的是**并发提交**这一条：多个普通线程同时把查询投到同一条循环上，所有
 * 回调必须恰好各来一次、值正确、没有任务丢失或重复。它专门压住分片的
 * Treiber 栈和 `owned_count_` 的 CAS —— 这两处坏了通常表现为丢 job、重复
 * 回调，或者在 `loop.run()` 返回之后才落地。
 *
 * 和别的 PostgreSQL 用例一样，缺 `UVCPP_DB_TEST_PGSQL_URL` 时退出 3；设了
 * `UVCPP_DB_TEST_REQUIRE` 时缺 URL 就是红。
 */

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <db/uvcpp_db.h>
#include <db/uvcpp_db_pool.h>
#include <db/uvcpp_db_table.h>
#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_timer.h>

namespace {

using uvcpp::uvcpp_db_pool;
using uvcpp::uvcpp_db_status;
using uvcpp::uvcpp_db_table;
using uvcpp::uvcpp_loop;
using uvcpp::uvcpp_timer;

int failures = 0;

void check(bool cond, const std::string& what) {
  if (!cond) {
    std::cerr << "  [FAIL] " << what << std::endl;
    ++failures;
  } else {
    std::cout << "  [ ok ] " << what << std::endl;
  }
}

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
    std::cout << "SKIP: 没给 UVCPP_DB_TEST_PGSQL_URL，多生产者异步这一条未判定"
              << std::endl;
    return 3;
  }

  std::cout << "-- PostgreSQL 异步池 · 多生产者 --" << std::endl;
  std::cout << "-- " << url << std::endl;

  uvcpp_db_pool pool;
  const uvcpp_db_status st = pool.init(url, 1, 8);
  if (!uvcpp::uvcpp_db_ok(st)) {
    std::cerr << "  [FAIL] pool.init: " << pool.last_error() << std::endl;
    return 1;
  }

  uvcpp_loop loop;
  loop.init();
  uvcpp_timer watchdog(&loop);
  const int producers = 4;
  const int per_producer = 64;
  const int total = producers * per_producer;
  std::atomic<int> calls(0);
  std::atomic<int> bad(0);
  std::atomic<bool> go(false);
  std::atomic<bool> timed_out(false);

  watchdog.start(
      [&](uvcpp_timer* self) {
        timed_out.store(true);
        self->stop();
        loop.stop();
      },
      15000, 0);

  // 查询完成时停 watchdog 并让 loop 退出。所有工作都投完之后才可能凑齐
  // total 次回调，所以这时不会再有人往队列里放新 job。
  const auto done = [&]() {
    if (calls.load() == total) {
      watchdog.stop();
      loop.stop();
    }
  };

  std::vector<std::thread> threads;
  for (int p = 0; p < producers; ++p) {
    threads.emplace_back([&, p]() {
      while (!go.load()) std::this_thread::yield();
      for (int i = 0; i < per_producer; ++i) {
        uvcpp::uvcpp_db_params params;
        const int value = p * per_producer + i;
        params.add(value);
        const int rc = pool.query(
            &loop, "SELECT $1::int AS n", params,
            [&, value](uvcpp_db_status s, const uvcpp_db_table& table) {
              if (!uvcpp::uvcpp_db_ok(s)) {
                bad.fetch_add(1);
              } else if (table.value("n").to_int64() != value) {
                bad.fetch_add(1);
              }
              calls.fetch_add(1);
              done();
            });
        if (rc < 0) {
          // 投递失败时回调不会来；仍记一次失败，让总数对不上之外还有原因。
          bad.fetch_add(1);
        }
      }
    });
  }

  go.store(true);
  loop.run();
  for (size_t i = 0; i < threads.size(); ++i) threads[i].join();

  check(!timed_out.load(), "15 s 内全部完成（没有卡住）");
  check(calls.load() == total,
        "回调次数 = " + std::to_string(total) + "，实得 " +
            std::to_string(calls.load()));
  check(bad.load() == 0, "没有状态/值错误，实得 " + std::to_string(bad.load()));
  check(pool.in_use() == 0, "池子没有借出不还的连接");
  pool.close();

  return failures == 0 ? 0 : 1;
}

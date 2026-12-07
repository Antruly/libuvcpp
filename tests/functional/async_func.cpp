#include <iostream>
#include <thread>
#include <future>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include "handle/uvcpp_loop.h"
#include "handle/uvcpp_async.h"
#include "loop_drain.h"

using namespace uvcpp;

int main() {
  std::cout << "[functional async] start\n";
  uvcpp_loop loop;

  uvcpp_test::loop_drain drain_loop(&loop);
  loop.init();

  uvcpp_async async;

  std::promise<void> done;
  auto done_future = done.get_future();

  std::mutex mu;
  std::condition_variable cv;
  int delivered = 0;  // guarded by mu
  bool sender_gave_up = false;

  async.init([&](uvcpp_async * a) {
    int c;
    {
      std::lock_guard<std::mutex> lk(mu);
      c = ++delivered;
    }
    cv.notify_all();
    std::cout << "[functional async] callback " << c << std::endl;
    if (c >= 3) {
      a->close();
      loop.stop();
      done.set_value();
    }
  }, &loop);

  // send async signals from another thread (use uvcpp_async::send)。
  // uv_async_send 会把还没被处理的通知合并成一次回调：固定 sleep 50 ms 在
  // 空闲机器上够用，在满载的 CI runner 上不构成保证（三个 send 变两次回调，
  // 循环永远等不到第三个 → 30 s ctest 超时）。这里改成「等到上一个回调再发
  // 下一个」，不依赖时序。
  std::thread t([&]() {
    for (int i = 1; i <= 3; ++i) {
      std::unique_lock<std::mutex> lk(mu);
      if (!cv.wait_for(lk, std::chrono::seconds(10),
                       [&]() { return delivered >= i - 1; })) {
        lk.unlock();
        {
          std::lock_guard<std::mutex> guard(mu);
          sender_gave_up = true;
        }
        loop.stop();
        return;
      }
      lk.unlock();
      async.send();
    }
  });
  loop.run(UV_RUN_DEFAULT);

  // wait until callback signals completion
  const bool completed = done_future.wait_for(std::chrono::seconds(5)) ==
                         std::future_status::ready;
  t.join();
  if (!completed || sender_gave_up) {
    std::cout << "[functional async] FAILED (callbacks=" << delivered << ")"
              << std::endl;
    return 1;
  }
  std::cout << "[functional async] done\n";
  return 0;
}



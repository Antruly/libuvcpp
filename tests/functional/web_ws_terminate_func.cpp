/**
 * @file tests/functional/web_ws_terminate_func.cpp
 * @brief 属主 `terminate()` 必须同时关掉底层传输，不能把读回调留在一条
 *        活着的 TCP 连接上。
 *
 * issue #138 的 Windows teardown 崩溃不是断言失败，而是进程在收尾阶段收
 * `0xC0000005`。stress 抓到的两个现场分别是 `app.join()` 和客户端析构，
 * 共同点都是会话已经被 `delete`，但 `uvcpp_ws_connection::start()` 装进
 * TCP 客户端的读回调仍捕获着会话的 `this`。
 *
 * 这里用裸 TCP 客户端走真实升级：服务端在 `on_connection` 里立刻
 * `terminate()`，然后客户端再发一帧。修复前传输层的读回调还装着，会话
 * 却被回收；修复后 `terminate()` 必须停掉读，底层句柄交给属主关闭。断言
 * 落在服务端传输对象的 `TCP_CLIENT_READABLE` 位已经清掉。
 */
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

#include <uv.h>

#include <net/uvcpp_tcp_client.h>
#include <web/uvcpp_ws_server.h>

#if UVCPP_WEB_ENABLE

using namespace uvcpp;

namespace {

int g_fail = 0;

void check(bool ok, const std::string& what) {
  if (!ok) {
    std::cerr << "  [FAIL] " << what << std::endl;
    ++g_fail;
  } else {
    std::cout << "  [ok] " << what << "\n";
  }
}

int server_port(uvcpp_ws_server& s) {
  sockaddr_in n;
  int l = sizeof(n);
  s.get_http_server()->get_tcp_server()->get_tcp()->getsockname(
      reinterpret_cast<sockaddr*>(&n), &l);
  return ntohs(n.sin_port);
}

std::string masked_text(const std::string& payload) {
  static const unsigned char kMask[4] = {0x21, 0x43, 0x65, 0x87};
  std::string out;
  out.push_back(static_cast<char>(0x81));  // FIN | TEXT
  out.push_back(static_cast<char>(0x80 | payload.size()));
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(kMask[i]));
  for (size_t i = 0; i < payload.size(); ++i) {
    out.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^
                                    kMask[i % 4]));
  }
  return out;
}

}  // namespace

int main() {
  std::cout << "[functional web_ws_terminate] start" << std::endl;

  uvcpp_ws_server srv;
  if (srv.bind("127.0.0.1", 0) != 0) {
    std::cerr << "  [FAIL] bind" << std::endl;
    return 2;
  }
  const int port = server_port(srv);

  bool terminated = false;
  uvcpp_tcp_client* server_transport = nullptr;
  srv.on_connection([&](uvcpp_ws_connection* c) {
    terminated = (c != nullptr);
    if (c != nullptr) {
      server_transport = c->get_tcp_client();
      c->terminate();
    }
  });
  srv.listen();

  uvcpp_loop* loop = new uvcpp_loop();
  uvcpp_tcp_client* cli = new uvcpp_tcp_client(loop);

  bool handshake_seen = false;
  bool frame_sent = false;
  bool client_closed = false;
  std::string received;

  cli->set_on_close([&]() { client_closed = true; });

  int conn_rc = -9999;
  cli->connect("127.0.0.1", port, [&](int st) {
    conn_rc = st;
    if (st != 0) return;

    cli->read_start_events([&](uvcpp_tcp_client& c, const net_read_result& r) {
      if (r.is_end()) {
        client_closed = true;
        return;
      }
      if (!r.is_data()) return;

      received.append(r.data, r.size);
      if (!handshake_seen && received.find("\r\n\r\n") != std::string::npos) {
        handshake_seen = true;
      }
      if (handshake_seen && !frame_sent) {
        frame_sent = true;
        const std::string frame = masked_text("after-terminate");
        c.write(frame.data(), frame.size(), nullptr);
      }
    });

    const std::string request =
        "GET /terminate HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    cli->write(request.c_str(), request.size(), nullptr);
  });

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!(terminated && frame_sent) &&
         std::chrono::steady_clock::now() < deadline) {
    srv.run(UV_RUN_NOWAIT);
    loop->run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  // 再给服务端几拍，确认那一帧没有把已回收的会话回调跑起来。
  for (int i = 0; i < 20; ++i) {
    srv.run(UV_RUN_NOWAIT);
    loop->run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const bool read_stopped =
      server_transport != nullptr &&
      (server_transport->get_status() & TCP_CLIENT_READABLE) == 0;

  check(conn_rc == 0, "客户端 connect 成功");
  check(terminated, "服务端在升级回调里执行了 terminate");
  check(handshake_seen, "客户端收到 101");
  check(frame_sent, "客户端在 terminate 之后发出帧");
  check(server_transport != nullptr, "拿到服务端传输对象");
  check(read_stopped, "terminate 后服务端传输层已停读");
  check(!client_closed, "terminate 不抢属主关闭底层连接");

  delete cli;
  for (int i = 0; i < 20; ++i) loop->run(UV_RUN_NOWAIT);
  delete loop;

  if (g_fail == 0) {
    std::cout << "[functional web_ws_terminate] ALL PASS" << std::endl;
    return 0;
  }
  std::cout << "[functional web_ws_terminate] FAIL (" << g_fail << ")"
            << std::endl;
  return 2;
}

#else
int main() {
  std::cout << "[functional web_ws_terminate] SKIP (web disabled)" << std::endl;
  return 0;
}
#endif

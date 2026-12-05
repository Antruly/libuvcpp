/**
 * @file tests/functional/web_ws_close_func.cpp
 * @brief WebSocket 关闭帧的线上行为：服务端收到非法 Close 后必须回
 *        `1002` / `1007`，空 Close 不能回 1005。
 *
 * 这些规则此前只有手工 TCP 探针，没有提交回归用例。这里用裸 TCP 客户端
 * 真正发一帧给 `uvcpp_ws_server`，再解析服务端回来的帧 —— 断言的是对端
 * 看到的 opcode / code / payload，不是内部布尔值。
 *
 * 覆盖：
 *   1. close code 999（保留/非法码） -> 1002；
 *   2. close payload 只有 1 字节      -> 1002；
 *   3. 空 close payload               -> 回空 Close（不能把 1005 发上线）；
 *   4. code 1000 + 非 UTF-8 reason    -> 1007；
 *   5. code 1000 + 合法 reason        -> 1000（正向对照）。
 *
 * 客户端帧按 RFC 6455 §5.3 加掩码；服务端帧不应掩码，解析器也接受两种。
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

#include <uv.h>

#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>
#include <web/uvcpp_ws_server.h>

#if UVCPP_WEB_ENABLE

using namespace uvcpp;

namespace {

int g_fail = 0;

void check(bool ok, const std::string& what) {
  if (!ok) {
    std::cerr << "  [FAIL] " << what << std::endl;
    ++g_fail;
  }
}

int server_port(uvcpp_ws_server& s) {
  sockaddr_in n;
  int l = sizeof(n);
  s.get_http_server()->get_tcp_server()->get_tcp()->getsockname(
      reinterpret_cast<sockaddr*>(&n), &l);
  return ntohs(n.sin_port);
}

/// 一条客户端 -> 服务端的掩码帧；payload 已经包含 Close 的 2 字节 code。
std::string masked_frame(uint8_t opcode, const std::string& payload) {
  static const unsigned char kMask[4] = {0x21, 0x43, 0x65, 0x87};
  std::string out;
  out.push_back(static_cast<char>(0x80 | (opcode & 0x0f)));
  if (payload.size() < 126) {
    out.push_back(static_cast<char>(0x80 | payload.size()));
  } else if (payload.size() <= 0xffff) {
    out.push_back(static_cast<char>(0x80 | 126));
    out.push_back(static_cast<char>((payload.size() >> 8) & 0xff));
    out.push_back(static_cast<char>(payload.size() & 0xff));
  } else {
    out.push_back(static_cast<char>(0x80 | 127));
    for (int i = 7; i >= 0; --i) {
      out.push_back(static_cast<char>((static_cast<uint64_t>(payload.size()) >>
                                       (i * 8)) &
                                      0xff));
    }
  }
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>(kMask[i]));
  for (size_t i = 0; i < payload.size(); ++i) {
    out.push_back(static_cast<char>(static_cast<unsigned char>(payload[i]) ^
                                    kMask[i % 4]));
  }
  return out;
}

std::string close_payload(uint16_t code, const std::string& reason) {
  std::string p;
  p.push_back(static_cast<char>((code >> 8) & 0xff));
  p.push_back(static_cast<char>(code & 0xff));
  p += reason;
  return p;
}

struct close_observation {
  bool handshake_ok = false;
  bool got_close    = false;
  bool has_payload  = false;
  uint16_t code     = 0;
  std::string reason;
};

/// 从服务端返回的字节里跳过 HTTP 101，再解析出第一个 Close 帧。
void parse_server_bytes(const std::string& data, close_observation* out) {
  const size_t hdr = data.find("\r\n\r\n");
  if (hdr == std::string::npos) return;
  if (data.compare(0, 12, "HTTP/1.1 101") == 0) out->handshake_ok = true;
  size_t pos = hdr + 4;
  while (pos + 2 <= data.size()) {
    const unsigned char b0 = static_cast<unsigned char>(data[pos]);
    const unsigned char b1 = static_cast<unsigned char>(data[pos + 1]);
    size_t len = b1 & 0x7f;
    size_t hlen = 2;
    if (len == 126) {
      if (pos + 4 > data.size()) return;
      len = (static_cast<size_t>(static_cast<unsigned char>(data[pos + 2]))
             << 8) |
            static_cast<unsigned char>(data[pos + 3]);
      hlen = 4;
    } else if (len == 127) {
      if (pos + 10 > data.size()) return;
      len = 0;
      for (int i = 0; i < 8; ++i) {
        len = (len << 8) |
              static_cast<unsigned char>(data[pos + 2 + i]);
      }
      hlen = 10;
    }
    if (b1 & 0x80) hlen += 4;
    if (pos + hlen + len > data.size()) return;
    if ((b0 & 0x0f) == 0x08) {
      out->got_close = true;
      if (len >= 2) {
        out->has_payload = true;
        out->code =
            static_cast<uint16_t>((static_cast<unsigned char>(data[pos + hlen])
                                   << 8) |
                                  static_cast<unsigned char>(data[pos + hlen + 1]));
        out->reason.assign(data, pos + hlen + 2, len - 2);
      }
      return;
    }
    pos += hlen + len;
  }
}

struct close_case {
  const char* name;
  std::string payload;
  bool expect_empty;
  uint16_t expect_code;
};

bool run_case(const close_case& tc) {
  uvcpp_ws_server srv;
  if (srv.bind("127.0.0.1", 0) != 0) {
    check(false, std::string(tc.name) + ": bind");
    return false;
  }
  const int port = server_port(srv);
  srv.on_connection([](uvcpp_ws_connection*) {});
  srv.listen();

  uvcpp_loop* loop = new uvcpp_loop();
  uvcpp_tcp_client* cli = new uvcpp_tcp_client(loop);
  close_observation obs;
  std::string received;
  std::atomic<bool> sent{false};
  std::atomic<bool> done{false};

  int conn_rc = -9999;
  cli->connect("127.0.0.1", port, [&](int st) {
    conn_rc = st;
    if (st != 0) return;
    cli->read_start_events([&](uvcpp_tcp_client& c, const net_read_result& r) {
      if (!r.is_data()) return;
      received.append(r.data, r.size);
      parse_server_bytes(received, &obs);
      if (!obs.handshake_ok || sent.load()) {
        if (obs.got_close) done.store(true);
        return;
      }
      const std::string frame = masked_frame(0x08, tc.payload);
      c.write(frame.data(), frame.size(), nullptr);
      sent.store(true);
    });
    const std::string handshake =
        "GET /close HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";
    cli->write(handshake.c_str(), handshake.size(), nullptr);
  });

  const auto t0 = std::chrono::steady_clock::now();
  while (!done.load() &&
         std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - t0).count() < 5000) {
    srv.run(UV_RUN_NOWAIT);
    loop->run(UV_RUN_NOWAIT);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  const bool ok = (conn_rc == 0) && obs.handshake_ok && obs.got_close &&
                  (tc.expect_empty ? !obs.has_payload
                                   : (obs.has_payload && obs.code == tc.expect_code));
  if (!ok) {
    ++g_fail;
    std::cerr << "  [FAIL] " << tc.name << ": conn=" << conn_rc
              << " handshake=" << obs.handshake_ok
              << " close=" << obs.got_close
              << " has_payload=" << obs.has_payload
              << " code=" << obs.code
              << " expect=" << (tc.expect_empty ? 0 : tc.expect_code)
              << std::endl;
  } else {
    std::cout << "  [ok] " << tc.name << " -> "
              << (obs.has_payload ? std::to_string(obs.code) : "empty") << "\n";
  }

  delete cli;
  // cli 借用了 loop，析构只把 close 排进队列；先拨干净再释放 loop。
  for (int i = 0; i < 20; ++i) loop->run(UV_RUN_NOWAIT);
  delete loop;
  return ok;
}

}  // namespace

int main() {
  std::cout << "[functional web_ws_close] start" << std::endl;

  run_case({"invalid close code 999", close_payload(999, ""), false, 1002});
  run_case({"close payload length 1", std::string(1, '\0'), false, 1002});
  run_case({"empty close payload", std::string(), true, 0});
  run_case({"invalid UTF-8 reason",
            close_payload(1000, std::string("\xc3\x28", 2)), false, 1007});
  run_case({"normal close 1000", close_payload(1000, "bye"), false, 1000});

  if (g_fail == 0) {
    std::cout << "[functional web_ws_close] ALL PASS" << std::endl;
    return 0;
  }
  std::cout << "[functional web_ws_close] FAIL (" << g_fail << ")" << std::endl;
  return 2;
}

#else
int main() {
  std::cout << "[functional web_ws_close] SKIP (web disabled)" << std::endl;
  return 0;
}
#endif

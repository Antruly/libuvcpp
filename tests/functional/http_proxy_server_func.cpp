/**
 * @file tests/functional/http_proxy_server_func.cpp
 * @brief `uvcpp_http_proxy_server`：CONNECT 隧道、absolute-URI 转发、Basic 认证。
 *
 * 目标端（echo 与最简 HTTP origin）都是本文件里的阻塞 socket；服务端与客户端
 * 各跑在自己的循环上。
 */

#include <net/uvcpp_http_proxy_server.h>
#include <net/uvcpp_tcp_client.h>
#include <handle/uvcpp_loop.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace {

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool pump_until(uvcpp::uvcpp_loop* loop, const std::function<bool()>& done,
                int timeout_ms) {
  const std::int64_t deadline = now_ms() + timeout_ms;
  while (!done()) {
    loop->run(UV_RUN_NOWAIT);
    if (now_ms() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  loop->run(UV_RUN_NOWAIT);
  return true;
}

void pump_for(uvcpp::uvcpp_loop* loop, int ms) {
  pump_until(loop, []() { return false; }, ms);
}

int listen_loopback(int* port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  socklen_t length = sizeof(address);
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length);
  *port = ntohs(address.sin_port);
  ::listen(fd, 8);
  return fd;
}

// Echo target.
struct EchoTarget {
  std::thread thread;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  int port = 0;

  void start() {
    thread = std::thread([this] {
      const int fd = listen_loopback(&port);
      ready.store(true);
      while (!stop.load()) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        timeval timeout{0, 100000};
        if (::select(fd + 1, &set, nullptr, nullptr, &timeout) <= 0) continue;
        const int conn = ::accept(fd, nullptr, nullptr);
        if (conn < 0) continue;
        char buffer[4096];
        const ssize_t n = ::recv(conn, buffer, sizeof(buffer), 0);
        if (n > 0) ::send(conn, buffer, static_cast<std::size_t>(n), 0);
        ::close(conn);
      }
      ::close(fd);
    });
    while (!ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ~EchoTarget() {
    stop.store(true);
    if (thread.joinable()) thread.join();
  }
};

// Minimal HTTP origin: records the request line, answers "hello".
struct HttpOrigin {
  std::thread thread;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  int port = 0;
  std::mutex mutex;
  std::string request_line;

  void start() {
    thread = std::thread([this] {
      const int fd = listen_loopback(&port);
      ready.store(true);
      while (!stop.load()) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        timeval timeout{0, 100000};
        if (::select(fd + 1, &set, nullptr, nullptr, &timeout) <= 0) continue;
        const int conn = ::accept(fd, nullptr, nullptr);
        if (conn < 0) continue;
        std::string head;
        char buffer[1024];
        while (head.find("\r\n\r\n") == std::string::npos) {
          const ssize_t n = ::recv(conn, buffer, sizeof(buffer), 0);
          if (n <= 0) break;
          head.append(buffer, static_cast<std::size_t>(n));
          if (head.size() > 65536) break;
        }
        {
          std::lock_guard<std::mutex> lock(mutex);
          const std::size_t end = head.find("\r\n");
          request_line = end == std::string::npos ? head : head.substr(0, end);
        }
        const char* reply =
            "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
        ::send(conn, reply, std::strlen(reply), 0);
        ::close(conn);
      }
      ::close(fd);
    });
    while (!ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ~HttpOrigin() {
    stop.store(true);
    if (thread.joinable()) thread.join();
  }
};

struct ProxyServer {
  uvcpp::uvcpp_http_proxy_server_options opts;
  std::thread thread;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::atomic<int> sessions{0};
  std::mutex mutex;
  std::string last_target;
  int last_command = -1;
  int last_status = -1;
  int port = 0;

  void start() {
    thread = std::thread([this] {
      uvcpp::uvcpp_http_proxy_server server;
      server.set_options(opts);
      server.bind("127.0.0.1", 0);
      port = server.port();
      server.listen([this](const uvcpp::uvcpp_http_proxy_session_info& info) {
        std::lock_guard<std::mutex> lock(mutex);
        last_target = info.target;
        last_command = static_cast<int>(info.command);
        last_status = info.status;
        sessions.fetch_add(1);
      });
      ready.store(true);
      while (!stop.load()) {
        server.run(UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      server.close();
      for (int i = 0; i < 50; ++i) {
        server.run(UV_RUN_NOWAIT);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
    while (!ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ~ProxyServer() {
    stop.store(true);
    if (thread.joinable()) thread.join();
  }
};

// Sends one request through the proxy and returns everything read.
std::string exchange(int proxy_port, const std::string& request,
                     const std::string& payload = std::string(),
                     int timeout_ms = 5000) {
  uvcpp::uvcpp_loop loop;
  uvcpp::uvcpp_tcp_client client(&loop);
  if (client.connect_wait("127.0.0.1", proxy_port, 3000) != 0) return "<connect>";
  std::string got;
  client.read_start([&got](uvcpp::uvcpp_buf* buffer) {
    if (buffer != nullptr && buffer->size() > 0) {
      got.append(buffer->get_const_data(), buffer->size());
    }
  });
  if (client.write_wait(request.data(), request.size(), 3000) != 0) {
    return "<write>";
  }
  pump_until(&loop, [&got]() { return got.find("\r\n\r\n") != std::string::npos; },
             timeout_ms);
  if (!payload.empty()) {
    client.write_wait(payload.data(), payload.size(), 3000);
    pump_until(&loop, [&got, &payload]() {
      return got.find(payload) != std::string::npos;
    }, timeout_ms);
  }
  client.close();
  pump_for(&loop, 20);
  return got;
}

bool test_connect_tunnel() {
  std::cout << "[http-proxy-server] connect start\n";
  EchoTarget echo;
  echo.start();
  ProxyServer proxy;
  proxy.start();

  std::string request = "CONNECT 127.0.0.1:" + std::to_string(echo.port) +
                        " HTTP/1.1\r\nHost: echo\r\n\r\n";
  const std::string reply = exchange(proxy.port, request, "ping");
  if (reply.find("200") == std::string::npos || reply.find("ping") == std::string::npos) {
    std::cout << "[http-proxy-server] connect failed: '" << reply << "'\n";
    return false;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  {
    std::lock_guard<std::mutex> lock(proxy.mutex);
    if (proxy.sessions.load() < 1 || proxy.last_status != 0 ||
        proxy.last_command != 0) {
      std::cout << "[http-proxy-server] connect session wrong: command="
                << proxy.last_command << " status=" << proxy.last_status
                << " target=" << proxy.last_target << "\n";
      return false;
    }
  }
  std::cout << "[http-proxy-server] connect ok\n";
  return true;
}

bool test_forward_request() {
  std::cout << "[http-proxy-server] forward start\n";
  HttpOrigin origin;
  origin.start();
  ProxyServer proxy;
  proxy.start();

  const std::string authority = "127.0.0.1:" + std::to_string(origin.port);
  const std::string request = "GET http://" + authority +
                              "/hello HTTP/1.1\r\nHost: " + authority +
                              "\r\nProxy-Connection: keep-alive\r\n\r\n";
  const std::string reply = exchange(proxy.port, request);
  if (reply.find("200") == std::string::npos || reply.find("hello") == std::string::npos) {
    std::cout << "[http-proxy-server] forward failed: '" << reply << "'\n";
    return false;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  {
    std::lock_guard<std::mutex> lock(origin.mutex);
    if (origin.request_line != "GET /hello HTTP/1.1") {
      std::cout << "[http-proxy-server] origin saw '" << origin.request_line
                << "'\n";
      return false;
    }
  }
  std::cout << "[http-proxy-server] forward ok\n";
  return true;
}

bool test_auth() {
  std::cout << "[http-proxy-server] auth start\n";
  EchoTarget echo;
  echo.start();
  ProxyServer proxy;
  proxy.opts.authenticator = [](const std::string& user, const std::string& pass) {
    return user == "user" && pass == "pass";
  };
  proxy.start();

  const std::string request = "CONNECT 127.0.0.1:" + std::to_string(echo.port) +
                              " HTTP/1.1\r\nHost: echo\r\n\r\n";
  const std::string denied = exchange(proxy.port, request);
  if (denied.find("407") == std::string::npos) {
    std::cout << "[http-proxy-server] missing auth not rejected: '" << denied
              << "'\n";
    return false;
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  {
    std::lock_guard<std::mutex> lock(proxy.mutex);
    if (proxy.last_status == 0) {
      std::cout << "[http-proxy-server] auth failure reported as established\n";
      return false;
    }
  }

  const std::string authed =
      "CONNECT 127.0.0.1:" + std::to_string(echo.port) +
      " HTTP/1.1\r\nHost: echo\r\nProxy-Authorization: Basic dXNlcjpwYXNz\r\n\r\n";
  const std::string reply = exchange(proxy.port, authed, "ping");
  if (reply.find("200") == std::string::npos || reply.find("ping") == std::string::npos) {
    std::cout << "[http-proxy-server] authenticated tunnel failed: '" << reply
              << "'\n";
    return false;
  }
  std::cout << "[http-proxy-server] auth ok\n";
  return true;
}

}  // namespace

int main() {
  bool ok = true;
  ok = test_connect_tunnel() && ok;
  ok = test_forward_request() && ok;
  ok = test_auth() && ok;
  if (!ok) {
    std::cout << "[http-proxy-server] FAILED\n";
    return 1;
  }
  std::cout << "[http-proxy-server] ALL PASSED\n";
  return 0;
}

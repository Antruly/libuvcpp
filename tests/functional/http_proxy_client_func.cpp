/**
 * @file tests/functional/http_proxy_client_func.cpp
 * @brief `uvcpp_tcp_client` 的 HTTP CONNECT 代理：同步/异步隧道、Basic 认证、
 *        407 与"连不上代理"的分类。
 *
 * 代理与 echo 都是本文件里的阻塞 socket，与服务端那条腿无关 —— 这一组只钉
 * 客户端。
 */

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
#include <string>
#include <thread>
#include <vector>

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

// Blocking echo target.
struct EchoServer {
  std::thread thread;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  int port = 0;

  void start() {
    thread = std::thread([this] {
      int listener = ::socket(AF_INET, SOCK_STREAM, 0);
      int one = 1;
      ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      address.sin_port = 0;
      ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
      socklen_t length = sizeof(address);
      ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
      port = ntohs(address.sin_port);
      ::listen(listener, 8);
      ready.store(true);
      while (!stop.load()) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(listener, &set);
        timeval timeout{0, 100000};
        if (::select(listener + 1, &set, nullptr, nullptr, &timeout) <= 0) {
          continue;
        }
        const int conn = ::accept(listener, nullptr, nullptr);
        if (conn < 0) continue;
        char buffer[4096];
        const ssize_t n = ::recv(conn, buffer, sizeof(buffer), 0);
        if (n > 0) ::send(conn, buffer, static_cast<std::size_t>(n), 0);
        ::close(conn);
      }
      ::close(listener);
    });
    while (!ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  ~EchoServer() {
    stop.store(true);
    if (thread.joinable()) thread.join();
  }
};

// Minimal HTTP CONNECT proxy over blocking sockets.
struct HttpProxyServer {
  std::thread thread;
  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  int port = 0;
  std::string username;
  std::string password;  // empty = no authentication expected
  std::atomic<int> requests{0};

  void start() {
    thread = std::thread([this] {
      int listener = ::socket(AF_INET, SOCK_STREAM, 0);
      int one = 1;
      ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
      socklen_t length = sizeof(address);
      ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
      port = ntohs(address.sin_port);
      ::listen(listener, 8);
      ready.store(true);
      while (!stop.load()) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(listener, &set);
        timeval timeout{0, 100000};
        if (::select(listener + 1, &set, nullptr, nullptr, &timeout) <= 0) {
          continue;
        }
        const int conn = ::accept(listener, nullptr, nullptr);
        if (conn < 0) continue;
        handle(conn);
      }
      ::close(listener);
    });
    while (!ready.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  void handle(int conn) {
    std::string head;
    char buffer[1024];
    while (head.find("\r\n\r\n") == std::string::npos) {
      const ssize_t n = ::recv(conn, buffer, sizeof(buffer), 0);
      if (n <= 0) {
        ::close(conn);
        return;
      }
      head.append(buffer, static_cast<std::size_t>(n));
      if (head.size() > 65536) {
        ::close(conn);
        return;
      }
    }
    requests.fetch_add(1);
    if (!username.empty()) {
      const std::string expected =
          "Proxy-Authorization: Basic dXNlcjpwYXNz\r\n";
      if (head.find(expected) == std::string::npos) {
        const char* reply =
            "HTTP/1.1 407 Proxy Authentication Required\r\n"
            "Proxy-Authenticate: Basic realm=\"test\"\r\n\r\n";
        ::send(conn, reply, std::strlen(reply), 0);
        ::close(conn);
        return;
      }
    }
    // "CONNECT host:port HTTP/1.1"
    const std::size_t space = head.find(' ');
    const std::size_t second = head.find(' ', space + 1);
    std::string authority;
    if (space != std::string::npos && second != std::string::npos) {
      authority = head.substr(space + 1, second - space - 1);
    }
    const std::size_t colon = authority.rfind(':');
    std::string host = colon == std::string::npos ? std::string() : authority.substr(0, colon);
    const int target_port = colon == std::string::npos ? 0 : std::atoi(authority.c_str() + colon + 1);
    if (host.empty() || target_port <= 0) {
      const char* reply = "HTTP/1.1 400 Bad Request\r\n\r\n";
      ::send(conn, reply, std::strlen(reply), 0);
      ::close(conn);
      return;
    }
    sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(static_cast<std::uint16_t>(target_port));
    ::inet_pton(AF_INET, host.c_str(), &target.sin_addr);
    const int upstream = ::socket(AF_INET, SOCK_STREAM, 0);
    if (::connect(upstream, reinterpret_cast<sockaddr*>(&target),
                  sizeof(target)) != 0) {
      const char* reply = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
      ::send(conn, reply, std::strlen(reply), 0);
      ::close(upstream);
      ::close(conn);
      return;
    }
    const char* reply = "HTTP/1.1 200 Connection Established\r\n\r\n";
    ::send(conn, reply, std::strlen(reply), 0);
    splice(conn, upstream, target_port);
    ::close(upstream);
    ::close(conn);
  }

  static void splice(int a, int b, int target_port) {
    // The echo target answers exactly one chunk; relay one packet each way.
    (void)target_port;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(a, &set);
    FD_SET(b, &set);
    timeval timeout{2, 0};
    const int maxfd = (a > b ? a : b) + 1;
    if (::select(maxfd, &set, nullptr, nullptr, &timeout) <= 0) return;
    char buffer[4096];
    if (FD_ISSET(a, &set)) {
      const ssize_t n = ::recv(a, buffer, sizeof(buffer), 0);
      if (n > 0) ::send(b, buffer, static_cast<std::size_t>(n), 0);
    }
    FD_ZERO(&set);
    FD_SET(b, &set);
    timeval timeout2{2, 0};
    if (::select(b + 1, &set, nullptr, nullptr, &timeout2) <= 0) return;
    if (FD_ISSET(b, &set)) {
      const ssize_t n = ::recv(b, buffer, sizeof(buffer), 0);
      if (n > 0) ::send(a, buffer, static_cast<std::size_t>(n), 0);
    }
  }

  ~HttpProxyServer() {
    stop.store(true);
    if (thread.joinable()) thread.join();
  }
};

int closed_port() {
  int listener = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  socklen_t length = sizeof(address);
  ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
  const int port = ntohs(address.sin_port);
  ::close(listener);
  return port;
}

bool test_sync_tunnel() {
  std::cout << "[http-proxy-client] sync tunnel start\n";
  EchoServer echo;
  echo.start();
  HttpProxyServer proxy;
  proxy.start();

  uvcpp::uvcpp_loop loop;
  uvcpp::uvcpp_tcp_client client(&loop);
  if (client.set_http_proxy("127.0.0.1", proxy.port) != 0) {
    std::cout << "[http-proxy-client] set_http_proxy failed\n";
    return false;
  }
  const int rc = client.connect_wait("127.0.0.1", echo.port, 5000);
  if (rc != 0) {
    std::cout << "[http-proxy-client] sync connect failed: " << uv_strerror(rc)
              << " (" << client.http_proxy_last_error() << ")\n";
    return false;
  }
  std::string got;
  client.read_start([&got](uvcpp::uvcpp_buf* buffer) {
    if (buffer != nullptr && buffer->size() > 0) {
      got.append(buffer->get_const_data(), buffer->size());
    }
  });
  const int wrc = client.write_wait("ping", 4, 5000);
  if (wrc != 0 || !pump_until(&loop, [&got]() { return got == "ping"; }, 5000)) {
    std::cout << "[http-proxy-client] sync echo failed, got '" << got << "'\n";
    return false;
  }
  client.close();
  pump_for(&loop, 20);
  std::cout << "[http-proxy-client] sync tunnel ok\n";
  return true;
}

bool test_async_tunnel() {
  std::cout << "[http-proxy-client] async tunnel start\n";
  EchoServer echo;
  echo.start();
  HttpProxyServer proxy;
  proxy.start();

  uvcpp::uvcpp_loop loop;
  uvcpp::uvcpp_tcp_client client(&loop);
  if (client.set_http_proxy("127.0.0.1", proxy.port) != 0) return false;

  std::atomic<int> status{-1};
  if (client.connect("127.0.0.1", echo.port, [&status](int rc) {
        status.store(rc);
      }) != 0) {
    std::cout << "[http-proxy-client] async submit failed\n";
    return false;
  }
  if (!pump_until(&loop, [&status]() { return status.load() != -1; }, 5000)) {
    std::cout << "[http-proxy-client] async connect timed out\n";
    return false;
  }
  if (status.load() != 0) {
    std::cout << "[http-proxy-client] async connect failed: "
              << uv_strerror(status.load()) << " ("
              << client.http_proxy_last_error() << ")\n";
    return false;
  }
  std::string got;
  client.read_start([&got](uvcpp::uvcpp_buf* buffer) {
    if (buffer != nullptr && buffer->size() > 0) {
      got.append(buffer->get_const_data(), buffer->size());
    }
  });
  if (client.write("ping", 4, nullptr) != 0 ||
      !pump_until(&loop, [&got]() { return got == "ping"; }, 5000)) {
    std::cout << "[http-proxy-client] async echo failed, got '" << got << "'\n";
    return false;
  }
  client.close();
  pump_for(&loop, 20);
  std::cout << "[http-proxy-client] async tunnel ok\n";
  return true;
}

bool test_auth() {
  std::cout << "[http-proxy-client] auth start\n";
  EchoServer echo;
  echo.start();
  HttpProxyServer proxy;
  proxy.username = "user";
  proxy.password = "pass";
  proxy.start();

  uvcpp::uvcpp_loop loop;

  // Without credentials: 407, classified as "proxy answered".
  {
    uvcpp::uvcpp_tcp_client client(&loop);
    client.set_http_proxy("127.0.0.1", proxy.port);
    const int rc = client.connect_wait("127.0.0.1", echo.port, 5000);
    if (rc == 0 || client.http_proxy_last_error().find("407") == std::string::npos ||
        client.http_proxy_connect_failed()) {
      std::cout << "[http-proxy-client] missing credentials not classified: "
                << uv_strerror(rc) << " (" << client.http_proxy_last_error()
                << ")\n";
      return false;
    }
    client.close();
    pump_for(&loop, 20);
  }

  // With credentials: tunnel.
  {
    uvcpp::uvcpp_tcp_client client(&loop);
    client.set_http_proxy("127.0.0.1", proxy.port, "user", "pass");
    const int rc = client.connect_wait("127.0.0.1", echo.port, 5000);
    if (rc != 0) {
      std::cout << "[http-proxy-client] authenticated connect failed: "
                << uv_strerror(rc) << " (" << client.http_proxy_last_error()
                << ")\n";
      return false;
    }
    client.close();
    pump_for(&loop, 20);
  }
  std::cout << "[http-proxy-client] auth ok\n";
  return true;
}

bool test_unreachable_proxy() {
  std::cout << "[http-proxy-client] unreachable start\n";
  uvcpp::uvcpp_loop loop;
  uvcpp::uvcpp_tcp_client client(&loop);
  client.set_http_proxy("127.0.0.1", closed_port());
  const int rc = client.connect_wait("127.0.0.1", 80, 3000);
  if (rc == 0 || !client.http_proxy_connect_failed()) {
    std::cout << "[http-proxy-client] dead proxy not classified: "
              << uv_strerror(rc) << " connect_failed="
              << client.http_proxy_connect_failed() << "\n";
    return false;
  }
  client.close();
  pump_for(&loop, 20);
  std::cout << "[http-proxy-client] unreachable ok\n";
  return true;
}

}  // namespace

int main() {
  bool ok = true;
  ok = test_sync_tunnel() && ok;
  ok = test_async_tunnel() && ok;
  ok = test_auth() && ok;
  ok = test_unreachable_proxy() && ok;
  if (!ok) {
    std::cout << "[http-proxy-client] FAILED\n";
    return 1;
  }
  std::cout << "[http-proxy-client] ALL PASSED\n";
  return 0;
}

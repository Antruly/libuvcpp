#pragma once
#ifndef SRC_NET_UVCPP_HTTP_PROXY_SERVER_H
#define SRC_NET_UVCPP_HTTP_PROXY_SERVER_H

#include <uvcpp/uvcpp_config.h>
#include <uvcpp/uvcpp_define.h>
#include <uvcpp/uvcpp_export.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include <uv.h>

namespace uvcpp {

class uvcpp_loop;
class uvcpp_tcp_server;

/** @brief 一条代理请求的种类。 */
enum class uvcpp_http_proxy_command : std::uint8_t {
  CONNECT = 0,  ///< CONNECT 隧道
  FORWARD = 1   ///< absolute-URI 的正向请求
};

/** @brief 一条会话的最终结果。 */
struct uvcpp_http_proxy_session_info {
  uvcpp_http_proxy_session_info()
      : command(uvcpp_http_proxy_command::CONNECT), status(0) {}

  uvcpp_http_proxy_command command;
  std::string target;  ///< "host:port"
  std::string peer;    ///< 客户端地址
  /** 0 = 已建立；非 0 是 libuv 错误码（`UV_EACCES` 认证失败、`UV_EPROTO`
   *  请求非法、连上游的错误等）。 */
  int status;
};

/** @brief 一条会话结束时的累计统计（只统计转发载荷）。 */
struct uvcpp_http_proxy_session_stats {
  uvcpp_http_proxy_session_stats()
      : bytes_client_to_target(0),
        bytes_target_to_client(0),
        started_ms(0),
        ended_ms(0),
        duration_ms(0),
        end_status(0) {}

  std::uint64_t bytes_client_to_target;
  std::uint64_t bytes_target_to_client;
  std::int64_t started_ms;
  std::int64_t ended_ms;
  std::int64_t duration_ms;
  int end_status;
};

/**
 * @brief 服务端策略（`listen()` 时快照）。
 *
 * **默认就是开放代理**：CONNECT 与 absolute-URI 都开着、不要求认证。绑
 * `0.0.0.0` 之前先装 `authenticator` 或绑回环。
 */
struct uvcpp_http_proxy_server_options {
  uvcpp_http_proxy_server_options()
      : allow_connect(true),
        allow_forward(true),
        handshake_timeout_ms(30000),
        upstream_connect_timeout_ms(30000),
        max_connections(0),
        max_header_bytes(65536) {}

  bool allow_connect;
  bool allow_forward;

  /** @brief 非空时要求 RFC 7617 Basic 认证；返回 true = 通过。 */
  std::function<bool(const std::string& username,
                     const std::string& password)>
      authenticator;

  int handshake_timeout_ms;         ///< 从接受到请求头读完
  int upstream_connect_timeout_ms;  ///< 连目标
  std::size_t max_connections;      ///< 0 = 不限
  std::size_t max_header_bytes;     ///< 请求头上限
};

using uvcpp_http_proxy_session_cb =
    std::function<void(const uvcpp_http_proxy_session_info&)>;
using uvcpp_http_proxy_session_end_cb =
    std::function<void(const uvcpp_http_proxy_session_info&,
                       const uvcpp_http_proxy_session_stats&)>;

/**
 * @brief HTTP/1.1 正向代理服务端（CONNECT + absolute-URI）。
 *
 * 与 `uvcpp_socks5_server` 同一套约定：对象拥有自己的循环，`bind()` /
 * `listen()` / `close()` 都在那条循环上调用；每条连接一个状态机，上游连接
 * 也建在同一条循环上，所以 `set_loops(n)` 不需要跨线程碰句柄。
 *
 * 只做明文 HTTP：HTTPS 由客户端先 `CONNECT`，代理不解析隧道里的 TLS。
 * 不做 HTTP/2、不做缓存、不改写 `Location`。
 */
class UVCPP_API uvcpp_http_proxy_server {
 public:
  uvcpp_http_proxy_server();
  ~uvcpp_http_proxy_server();

  uvcpp_http_proxy_server(const uvcpp_http_proxy_server&) = delete;
  uvcpp_http_proxy_server& operator=(const uvcpp_http_proxy_server&) = delete;

  uvcpp_loop* get_loop();
  int run(uv_run_mode md = UV_RUN_DEFAULT);

  int set_options(const uvcpp_http_proxy_server_options& opts);
  int bind(const std::string& host, int port);
  int listen(uvcpp_http_proxy_session_cb on_session = nullptr,
             int backlog = 128);
  void set_session_end_callback(uvcpp_http_proxy_session_end_cb cb);

  int port() const;
  std::size_t connection_count() const;
  void close();
  const std::string& last_error() const;

 private:
  void on_accepted(class uvcpp_tcp_client* client);

  uvcpp_loop* loop_;
  uvcpp_tcp_server* tcp_;
  uvcpp_http_proxy_server_options opts_;
  uvcpp_http_proxy_session_cb on_session_;
  uvcpp_http_proxy_session_end_cb on_session_end_;
  bool listening_;
  bool closed_;
  int bound_port_;
  std::atomic<std::size_t> conn_count_;
  std::string last_error_;
};

}  // namespace uvcpp

#endif  // SRC_NET_UVCPP_HTTP_PROXY_SERVER_H

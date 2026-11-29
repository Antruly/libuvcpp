/**
 * @file src/net/uvcpp_http_proxy_server.cpp
 * @brief HTTP/1.1 正向代理服务端（CONNECT + absolute-URI）。
 *
 * 结构与 `uvcpp_socks5_server` 相同：`uvcpp_http_proxy_server` 只负责监听与
 * 接受；每条连接一个 `http_proxy_conn`，状态机与上游连接都留在连接自己那条
 * 循环上，生命周期由框架的关闭观察者收尾。
 */

#include "net/uvcpp_http_proxy_server.h"

#include <handle/uvcpp_loop.h>
#include <handle/uvcpp_tcp.h>
#include <handle/uvcpp_timer.h>
#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>
#include <uvcpp/uvcpp_buf.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

namespace uvcpp {

namespace {

const std::size_t kHighWaterBytes = 1024u * 1024u;
const std::size_t kLowWaterBytes  = 256u * 1024u;
const std::size_t kMaxHandshakeBytes = 128u * 1024u;

typedef std::shared_ptr<char> life_token;
life_token make_life_token() { return std::make_shared<char>(0); }
bool token_alive(const life_token& t) { return t && *t == 0; }

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string lower_ascii(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return text;
}

std::string trim(const std::string& text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t')) ++begin;
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                         text[end - 1] == '\r')) {
    --end;
  }
  return text.substr(begin, end - begin);
}

bool base64_decode(const std::string& text, std::string* out) {
  static const std::string table =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string cleaned;
  for (char c : text) {
    if (c == '=' ) break;
    if (c == ' ' || c == '\t') continue;
    cleaned.push_back(c);
  }
  if (cleaned.size() % 4 == 1) return false;
  int value = 0;
  int bits = -8;
  out->clear();
  for (char c : cleaned) {
    const std::size_t index = table.find(c);
    if (index == std::string::npos) return false;
    value = (value << 6) + static_cast<int>(index);
    bits += 6;
    if (bits >= 0) {
      out->push_back(static_cast<char>((value >> bits) & 0xff));
      bits -= 8;
    }
  }
  return true;
}

// "host:port" / "[v6]:port"; `default_port` 用于没有端口的 authority。
bool parse_authority(const std::string& text, int default_port,
                     std::string* host, int* port) {
  if (text.empty()) return false;
  if (text[0] == '[') {
    const std::size_t close = text.find(']');
    if (close == std::string::npos) return false;
    *host = text.substr(1, close - 1);
    if (close + 1 < text.size()) {
      if (text[close + 1] != ':') return false;
      *port = std::atoi(text.c_str() + close + 2);
    } else {
      *port = default_port;
    }
  } else {
    const std::size_t colon = text.rfind(':');
    if (colon == std::string::npos) {
      *host = text;
      *port = default_port;
    } else {
      *host = text.substr(0, colon);
      *port = std::atoi(text.c_str() + colon + 1);
    }
  }
  return !host->empty() && *port > 0 && *port <= 65535;
}

std::string endpoint_text(const std::string& host, int port) {
  const bool v6 = host.find(':') != std::string::npos;
  return (v6 ? "[" + host + "]" : host) + ":" + std::to_string(port);
}

std::vector<std::string> split_lines(const std::string& head) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= head.size()) {
    const std::size_t end = head.find("\r\n", start);
    if (end == std::string::npos) {
      lines.push_back(head.substr(start));
      break;
    }
    lines.push_back(head.substr(start, end - start));
    start = end + 2;
  }
  return lines;
}

// Header value by lower-case name, or empty.
std::string header_value(const std::vector<std::string>& lines,
                         const std::string& name) {
  for (std::size_t i = 1; i < lines.size(); ++i) {
    const std::size_t colon = lines[i].find(':');
    if (colon == std::string::npos) continue;
    if (lower_ascii(trim(lines[i].substr(0, colon))) != name) continue;
    return trim(lines[i].substr(colon + 1));
  }
  return std::string();
}

}  // namespace

// =========================================================================
// 单条会话
// =========================================================================

struct http_proxy_conn {
  enum class stage { HEADERS, CONNECTING, RELAY, CLOSED };
  enum class timer_kind { NONE, HANDSHAKE, CONNECT };

  struct out_queue {
    out_queue() : bytes(0), in_flight(false), paused(false), dst(nullptr), src(nullptr) {}
    std::deque<std::string> q;
    std::size_t bytes;
    bool in_flight;
    bool paused;
    uvcpp_tcp_client* dst;
    uvcpp_tcp_client* src;
  };

  http_proxy_conn(std::atomic<std::size_t>* counter,
                  const uvcpp_http_proxy_server_options& opts,
                  const uvcpp_http_proxy_session_cb& on_session,
                  const uvcpp_http_proxy_session_end_cb& on_session_end,
                  uvcpp_tcp_client* ctrl);

  ~http_proxy_conn();

  void on_ctrl_read(uvcpp_buf* buf);
  void on_ctrl_closed();
  void handle_head(std::size_t head_end);
  void send_error(int status, const std::string& reason, int uv_status);
  void notify_session(int status);
  void begin_connect();
  void on_connected(int status);
  void install_upstream_read();
  void on_upstream_read(uvcpp_buf* buf);
  void shutdown();

  void enqueue(out_queue& q, const char* data, std::size_t len);
  void enqueue(out_queue& q, const std::string& data) {
    enqueue(q, data.data(), data.size());
  }
  void flush(out_queue& q);
  void maybe_finish_close();

  void arm_timer(timer_kind kind, int ms);
  void cancel_timer();
  void on_timeout();

  std::atomic<std::size_t>* counter_;
  life_token life_;
  uvcpp_http_proxy_server_options opts_;
  uvcpp_http_proxy_session_cb on_session_;
  uvcpp_http_proxy_session_end_cb on_session_end_;
  uvcpp_http_proxy_session_stats stats_;
  uvcpp_http_proxy_session_info info_;
  bool notified_;
  bool ended_;
  int end_status_;

  uvcpp_loop* loop_;
  uvcpp_tcp_client* ctrl_;
  uvcpp_tcp_client* upstream_;
  bool closing_;

  stage phase_;
  timer_kind timer_kind_;
  uvcpp_timer* timer_;

  std::string in_;
  std::string host_;
  int port_ = 0;
  std::string peer_text_;
  std::string forward_head_;
  std::string pending_body_;

  out_queue to_ctrl_;
  out_queue to_up_;
  bool close_after_flush_;
};

http_proxy_conn::http_proxy_conn(
    std::atomic<std::size_t>* counter,
    const uvcpp_http_proxy_server_options& opts,
    const uvcpp_http_proxy_session_cb& on_session,
    const uvcpp_http_proxy_session_end_cb& on_session_end,
    uvcpp_tcp_client* ctrl)
    : counter_(counter),
      life_(make_life_token()),
      opts_(opts),
      on_session_(on_session),
      on_session_end_(on_session_end),
      notified_(false),
      ended_(false),
      end_status_(0),
      loop_(ctrl != nullptr ? ctrl->get_loop() : nullptr),
      ctrl_(ctrl),
      upstream_(nullptr),
      closing_(false),
      phase_(stage::HEADERS),
      timer_kind_(timer_kind::NONE),
      timer_(nullptr),
      close_after_flush_(false) {
  stats_.started_ms = now_ms();
  info_.status = 0;
  if (ctrl_ != nullptr) {
    std::string ip;
    int port = 0;
    ctrl_->getPeerAddrs(ip, port);
    peer_text_ = endpoint_text(ip, port);
    info_.peer = peer_text_;
    to_ctrl_.dst = ctrl_;
    to_up_.src = ctrl_;

    const life_token life = life_;
    ctrl_->add_close_observer([this, life]() {
      if (!token_alive(life)) return;
      on_ctrl_closed();
      ctrl_ = nullptr;
      delete this;
    });
    ctrl_->read_start([this, life](uvcpp_buf* buf) {
      if (!token_alive(life)) return;
      on_ctrl_read(buf);
    });
    if (opts_.handshake_timeout_ms > 0) {
      arm_timer(timer_kind::HANDSHAKE, opts_.handshake_timeout_ms);
    }
  }
}

http_proxy_conn::~http_proxy_conn() {
  *life_ = 1;
  timer_kind_ = timer_kind::NONE;
  if (timer_ != nullptr) {
    timer_->stop();
    delete timer_;
    timer_ = nullptr;
  }
  if (upstream_ != nullptr) {
    delete upstream_;
    upstream_ = nullptr;
  }
  if (counter_ != nullptr) counter_->fetch_sub(1);

  if (!ended_) {
    ended_ = true;
    if (on_session_end_) {
      const std::int64_t ended = now_ms();
      stats_.ended_ms = ended;
      stats_.duration_ms = ended - stats_.started_ms;
      stats_.end_status = info_.status != 0 ? info_.status : end_status_;
      info_.status = stats_.end_status;
      try {
        on_session_end_(info_, stats_);
      } catch (...) {
      }
    }
  }
}

void http_proxy_conn::on_ctrl_read(uvcpp_buf* buf) {
  if (buf == nullptr || closing_) return;
  if (phase_ == stage::RELAY) {
    stats_.bytes_client_to_target += buf->size();
    enqueue(to_up_, buf->get_const_data(), buf->size());
    return;
  }
  if (phase_ == stage::CONNECTING) {
    // 请求头之后、上游连上之前到达的字节（请求体）：先攒着，接通后原样转发。
    pending_body_.append(buf->get_const_data(), buf->size());
    return;
  }
  if (phase_ == stage::CLOSED) return;
  in_.append(buf->get_const_data(), buf->size());
  if (in_.size() > (std::min)(opts_.max_header_bytes, kMaxHandshakeBytes)) {
    send_error(431, "Request Header Fields Too Large", UV_EPROTO);
    return;
  }
  const std::size_t head_end = in_.find("\r\n\r\n");
  if (head_end == std::string::npos) return;
  handle_head(head_end);
}

void http_proxy_conn::on_ctrl_closed() {
  closing_ = true;
  phase_ = stage::CLOSED;
}

void http_proxy_conn::handle_head(std::size_t head_end) {
  const std::string head = in_.substr(0, head_end);
  std::string body = in_.substr(head_end + 4);
  in_.clear();

  const std::vector<std::string> lines = split_lines(head);
  if (lines.empty()) {
    send_error(400, "Bad Request", UV_EPROTO);
    return;
  }
  const std::string& request_line = lines[0];
  const std::size_t sp1 = request_line.find(' ');
  const std::size_t sp2 =
      sp1 == std::string::npos ? std::string::npos
                               : request_line.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) {
    send_error(400, "Bad Request", UV_EPROTO);
    return;
  }
  const std::string method = request_line.substr(0, sp1);
  const std::string target = request_line.substr(sp1 + 1, sp2 - sp1 - 1);
  const std::string version = request_line.substr(sp2 + 1);
  if (version.rfind("HTTP/1.", 0) != 0) {
    send_error(400, "Bad Request", UV_EPROTO);
    return;
  }

  if (method == "CONNECT") {
    if (!opts_.allow_connect) {
      send_error(403, "Forbidden", UV_EACCES);
      return;
    }
    if (!parse_authority(target, 0, &host_, &port_)) {
      send_error(400, "Bad Request", UV_EPROTO);
      return;
    }
    info_.command = uvcpp_http_proxy_command::CONNECT;
  } else {
    if (!opts_.allow_forward) {
      send_error(403, "Forbidden", UV_EACCES);
      return;
    }
    const std::string prefix = "http://";
    if (lower_ascii(target.substr(0, prefix.size())) != prefix) {
      send_error(400, "Proxy requires absolute-form request targets", UV_EPROTO);
      return;
    }
    const std::string rest = target.substr(prefix.size());
    const std::size_t slash = rest.find('/');
    const std::string authority =
        slash == std::string::npos ? rest : rest.substr(0, slash);
    const std::string path =
        slash == std::string::npos ? std::string("/") : rest.substr(slash);
    if (!parse_authority(authority, 80, &host_, &port_)) {
      send_error(400, "Bad Request", UV_EPROTO);
      return;
    }
    info_.command = uvcpp_http_proxy_command::FORWARD;

    forward_head_ = method + " " + path + " " + version + "\r\n";
    for (std::size_t i = 1; i < lines.size(); ++i) {
      const std::size_t colon = lines[i].find(':');
      if (colon == std::string::npos) continue;
      const std::string name = lower_ascii(trim(lines[i].substr(0, colon)));
      if (name == "proxy-connection" || name == "proxy-authorization") {
        continue;  // 逐跳
      }
      forward_head_ += lines[i] + "\r\n";
    }
    forward_head_ += "\r\n";
  }

  info_.target = endpoint_text(host_, port_);

  if (opts_.authenticator) {
    const std::string value = header_value(lines, "proxy-authorization");
    bool ok = false;
    if (lower_ascii(value.substr(0, 6)) == "basic ") {
      std::string decoded;
      if (base64_decode(value.substr(6), &decoded)) {
        const std::size_t colon = decoded.find(':');
        if (colon != std::string::npos) {
          ok = opts_.authenticator(decoded.substr(0, colon),
                                   decoded.substr(colon + 1));
        }
      }
    }
    if (!ok) {
      send_error(407, "Proxy Authentication Required", UV_EACCES);
      return;
    }
  }

  pending_body_ = std::move(body);
  begin_connect();
}

void http_proxy_conn::send_error(int status, const std::string& reason,
                                 int uv_status) {
  notify_session(uv_status);
  std::string response = "HTTP/1.1 " + std::to_string(status) + " " + reason +
                         "\r\n";
  if (status == 407) {
    response += "Proxy-Authenticate: Basic realm=\"uvcpp\"\r\n";
  }
  response += "Content-Length: 0\r\nConnection: close\r\n\r\n";
  phase_ = stage::CLOSED;
  closing_ = true;
  const life_token life = life_;
  if (ctrl_ != nullptr) {
    ctrl_->write(response.data(), response.size(), [this, life](int) {
      if (!token_alive(life)) return;
      shutdown();
    });
  }
}

void http_proxy_conn::notify_session(int status) {
  info_.status = status;
  if (notified_ || !on_session_) return;
  notified_ = true;
  try {
    on_session_(info_);
  } catch (...) {
  }
}

void http_proxy_conn::begin_connect() {
  phase_ = stage::CONNECTING;
  upstream_ = new uvcpp_tcp_client(loop_);
  to_up_.dst = upstream_;
  to_ctrl_.src = upstream_;

  const life_token life = life_;
  const int rc = upstream_->connect(host_.c_str(), port_, [this, life](int status) {
    if (!token_alive(life)) return;
    on_connected(status);
  });
  if (rc != 0) {
    on_connected(rc);
    return;
  }
  if (opts_.upstream_connect_timeout_ms > 0) {
    arm_timer(timer_kind::CONNECT, opts_.upstream_connect_timeout_ms);
  }
}

void http_proxy_conn::on_connected(int status) {
  if (closing_) return;
  cancel_timer();
  if (status != 0) {
    if (upstream_ != nullptr) {
      delete upstream_;
      upstream_ = nullptr;
      to_up_.dst = nullptr;
      to_ctrl_.src = nullptr;
    }
    notify_session(status);
    send_error(502, "Bad Gateway", status);
    return;
  }
  install_upstream_read();
  phase_ = stage::RELAY;
  notify_session(0);

  if (info_.command == uvcpp_http_proxy_command::CONNECT) {
    enqueue(to_ctrl_, std::string("HTTP/1.1 200 Connection Established\r\n\r\n"));
    if (!pending_body_.empty()) enqueue(to_up_, pending_body_);
  } else {
    if (!pending_body_.empty()) forward_head_ += pending_body_;
    enqueue(to_up_, forward_head_);
  }
  pending_body_.clear();
  forward_head_.clear();
}

void http_proxy_conn::install_upstream_read() {
  if (upstream_ == nullptr) return;
  const life_token life = life_;
  upstream_->read_start([this, life](uvcpp_buf* buf) {
    if (!token_alive(life)) return;
    on_upstream_read(buf);
  });
}

void http_proxy_conn::on_upstream_read(uvcpp_buf* buf) {
  if (closing_ || buf == nullptr || buf->size() == 0) return;
  stats_.bytes_target_to_client += buf->size();
  enqueue(to_ctrl_, buf->get_const_data(), buf->size());
}

void http_proxy_conn::shutdown() {
  if (closing_ && phase_ == stage::CLOSED) {
    // 已经在收尾路径上：只需要把两端关掉。
  }
  closing_ = true;
  phase_ = stage::CLOSED;
  cancel_timer();
  if (ctrl_ != nullptr) ctrl_->close(nullptr);
}

void http_proxy_conn::enqueue(out_queue& q, const char* data, std::size_t len) {
  if (closing_ || len == 0) return;
  if (q.dst == nullptr) return;
  q.q.push_back(std::string(data, len));
  q.bytes += len;
  if (!q.paused && q.src != nullptr && q.bytes > kHighWaterBytes) {
    q.src->read_pause();
    q.paused = true;
  }
  flush(q);
}

void http_proxy_conn::flush(out_queue& q) {
  if (q.in_flight || q.q.empty() || q.dst == nullptr) {
    maybe_finish_close();
    return;
  }
  q.in_flight = true;
  const std::string chunk = q.q.front();
  q.q.pop_front();
  q.bytes -= chunk.size();

  const life_token life = life_;
  const int rc = q.dst->write(chunk.data(), chunk.size(), [this, life, &q](int status) {
    if (!token_alive(life)) return;
    q.in_flight = false;
    if (status != 0) {
      if (end_status_ == 0) end_status_ = status;
      shutdown();
      return;
    }
    if (q.paused && q.bytes <= kLowWaterBytes) {
      if (q.src != nullptr) q.src->read_resume();
      q.paused = false;
    }
    flush(q);
  });
  if (rc != 0) {
    q.in_flight = false;
    shutdown();
    return;
  }
  maybe_finish_close();
}

void http_proxy_conn::maybe_finish_close() {
  if (!close_after_flush_ || to_ctrl_.in_flight || !to_ctrl_.q.empty()) return;
  shutdown();
}

void http_proxy_conn::arm_timer(timer_kind kind, int ms) {
  if (ms <= 0) return;
  if (timer_ == nullptr) timer_ = new uvcpp_timer(loop_);
  timer_kind_ = kind;
  const life_token life = life_;
  timer_->start(
      [this, life](uvcpp_timer*) {
        if (!token_alive(life)) return;
        on_timeout();
      },
      static_cast<std::uint64_t>(ms), 0);
}

void http_proxy_conn::cancel_timer() {
  timer_kind_ = timer_kind::NONE;
  if (timer_ != nullptr) timer_->stop();
}

void http_proxy_conn::on_timeout() {
  const timer_kind kind = timer_kind_;
  timer_kind_ = timer_kind::NONE;
  if (closing_) return;
  if (kind == timer_kind::HANDSHAKE) {
    send_error(408, "Request Timeout", UV_ETIMEDOUT);
    return;
  }
  if (kind == timer_kind::CONNECT) {
    if (upstream_ != nullptr) {
      delete upstream_;
      upstream_ = nullptr;
      to_up_.dst = nullptr;
      to_ctrl_.src = nullptr;
    }
    notify_session(UV_ETIMEDOUT);
    send_error(504, "Gateway Timeout", UV_ETIMEDOUT);
  }
}

// =========================================================================
// 服务端
// =========================================================================

uvcpp_http_proxy_server::uvcpp_http_proxy_server()
    : loop_(nullptr),
      tcp_(nullptr),
      listening_(false),
      closed_(false),
      bound_port_(-1),
      conn_count_(0) {
  tcp_ = new uvcpp_tcp_server();
  loop_ = tcp_ != nullptr ? tcp_->get_loop() : nullptr;
}

uvcpp_http_proxy_server::~uvcpp_http_proxy_server() {
  if (tcp_ != nullptr) {
    delete tcp_;
    tcp_ = nullptr;
    loop_ = nullptr;
  }
  if (conn_count_.load() != 0) {
    last_error_ = "sessions outlived the server object";
  }
}

uvcpp_loop* uvcpp_http_proxy_server::get_loop() { return loop_; }

int uvcpp_http_proxy_server::run(uv_run_mode md) {
  if (tcp_ == nullptr) return UV_EINVAL;
  return tcp_->run(md);
}

int uvcpp_http_proxy_server::set_options(
    const uvcpp_http_proxy_server_options& opts) {
  if (listening_) {
    last_error_ = "set_options() must be called before listen()";
    return UV_EBUSY;
  }
  opts_ = opts;
  return 0;
}

int uvcpp_http_proxy_server::bind(const std::string& host, int port) {
  if (tcp_ == nullptr) {
    last_error_ = "no event loop";
    return UV_EINVAL;
  }
  if (listening_) {
    last_error_ = "bind() must be called before listen()";
    return UV_EBUSY;
  }
  const int rc = tcp_->bind(host.c_str(), port);
  if (rc != 0) {
    last_error_ = uv_strerror(rc);
    return rc;
  }
  struct sockaddr_storage ss;
  std::memset(&ss, 0, sizeof(ss));
  int namelen = static_cast<int>(sizeof(ss));
  if (tcp_->get_tcp() != nullptr &&
      tcp_->get_tcp()->getsockname(reinterpret_cast<struct sockaddr*>(&ss),
                                   &namelen) == 0) {
    if (ss.ss_family == AF_INET) {
      bound_port_ = ntohs(reinterpret_cast<const struct sockaddr_in*>(&ss)->sin_port);
    } else if (ss.ss_family == AF_INET6) {
      bound_port_ = ntohs(reinterpret_cast<const struct sockaddr_in6*>(&ss)->sin6_port);
    }
  }
  return 0;
}

int uvcpp_http_proxy_server::listen(uvcpp_http_proxy_session_cb on_session,
                                    int backlog) {
  if (tcp_ == nullptr) {
    last_error_ = "no event loop";
    return UV_EINVAL;
  }
  if (listening_) {
    last_error_ = "listen() already called";
    return UV_EBUSY;
  }
  on_session_ = std::move(on_session);
  const int rc = tcp_->listen(
      [this](uvcpp_tcp_client* client) { on_accepted(client); }, backlog);
  if (rc != 0) {
    last_error_ = uv_strerror(rc);
    return rc;
  }
  listening_ = true;
  closed_ = false;
  return 0;
}

void uvcpp_http_proxy_server::set_session_end_callback(
    uvcpp_http_proxy_session_end_cb cb) {
  on_session_end_ = std::move(cb);
}

int uvcpp_http_proxy_server::port() const { return bound_port_; }

std::size_t uvcpp_http_proxy_server::connection_count() const {
  return conn_count_.load();
}

void uvcpp_http_proxy_server::close() {
  closed_ = true;
  listening_ = false;
  if (tcp_ == nullptr) return;
  tcp_->stop();
  tcp_->close_all_clients();
}

const std::string& uvcpp_http_proxy_server::last_error() const {
  return last_error_;
}

void uvcpp_http_proxy_server::on_accepted(uvcpp_tcp_client* client) {
  if (client == nullptr) return;
  if (closed_ || !listening_) {
    client->close(nullptr);
    return;
  }
  const std::size_t now = conn_count_.fetch_add(1) + 1;
  if (opts_.max_connections != 0 && now > opts_.max_connections) {
    conn_count_.fetch_sub(1);
    client->close(nullptr);
    return;
  }
  try {
    new http_proxy_conn(&conn_count_, opts_, on_session_, on_session_end_,
                        client);
  } catch (...) {
    conn_count_.fetch_sub(1);
    client->close(nullptr);
  }
}

}  // namespace uvcpp

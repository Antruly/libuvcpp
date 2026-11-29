/**
 * @file src/web/uvcpp_http_client.cpp
 * @brief Implementation of uvcpp_http_client — HTTP/1.1 client.
 * @author zhuweiye
 * @version 1.0.0
 */

#include <web/uvcpp_http_client.h>

#if UVCPP_WEB_ENABLE

#include <web/uvcpp_http_common.h>
#include <web/uvcpp_http_parser.h>
#include <web/uvcpp_http_compress.h>
#include <handle/uvcpp_tcp.h>
#include <req/uvcpp_write.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>
#include <sstream>
#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <vector>

#ifndef _WIN32
#include <sys/time.h>  // struct timeval（SO_RCVTIMEO / SO_SNDTIMEO）
#endif

#if UVCPP_OPENSSL_ENABLE
#include <ssl/uvcpp_ssl.h>
#include <ssl/uvcpp_ssl_context.h>
// `SSL_ERROR_*`：同步路径要区分「对端干净关闭」与「读超时」，只看
// `uvcpp_ssl::read()` 的 0 分不出来（两者都返回 0）。
#include <openssl/ssl.h>
#endif

// h2 的头只在这一层出现。公开头里只有前置声明 —— 见 uvcpp_http_client.h 那段。
#if UVCPP_NGHTTP2_ENABLE
#include <http2/uvcpp_h2_connection.h>
#include <http2/uvcpp_h2_session.h>
#endif

// h3 那条腿：QUIC 端点 + h3 驱动层。同样只在这一层出现。
#if UVCPP_HTTP3_ENABLE
#include <http3/uvcpp_h3_connection.h>
#include <quic/uvcpp_quic_client.h>
#include <quic/uvcpp_quic_connection.h>
#endif

namespace uvcpp {

// =========================================================================
// Construction / Destruction
// =========================================================================

uvcpp_http_client::uvcpp_http_client() {
  loop_        = new uvcpp_loop();
  tcp_         = new uvcpp_tcp_client(loop_);
  parser_      = new uvcpp_http_parser(http_parser_mode::PARSE_RESPONSE);
  alive_token_ = std::make_shared<char>(0);
  // **对端在响应收完之前断开，只有这条路看得见。** 本层注册的是传统
  // `read_start`（`send()` 里那条），而传统式在 `nread < 0` 时**不调数据回调**，
  // 只跑 `fire_close_callbacks()`（`uvcpp_tcp_client.cpp:1280`）—— 不装观察者
  // 就是"连接没了、`send()` 的回调永远不来、调用方无限等"（异步路径没有超时）。
  // 观察者是**叠加**的，不碰数据通路；这也是 `uvcpp_ws_connection` 的做法。
  //
  // 不改成 `read_start_events`：它与传统式互斥（`UV_EALREADY`），而 h2 层在
  // 同一个 `tcp_` 上装的正是事件式 —— 换了会让 `start_h2()` 当场自毁。
  std::weak_ptr<char> tok = alive_token_;
  close_observer_id_ =
      tcp_->add_close_observer([this, tok]() {
        if (tok.expired()) return;
        on_tcp_close();
      });
}

uvcpp_http_client::~uvcpp_http_client() {
  // **第一件事就把令牌作废**，排在摘观察者之前：下面每一处都可能把用户代码
  // 叫起来（关闭观察者、h2 的 on_disconnect、关闭 dance 里泵的每一轮），而
  // 用户代码可以把本对象删掉 —— 这一句之后那些闭包一律提前返回。
  alive_token_.reset();

  // 摘掉观察者：下面关 `tcp_` 那段 dance 会 `loop_->run(UV_RUN_NOWAIT)`
  // 泵若干轮，不摘掉的话观察者有机会在**本对象析构到一半**时被叫起来。
  if (tcp_ != nullptr && close_observer_id_ != 0) {
    tcp_->remove_close_observer(close_observer_id_);
  }
  close_observer_id_ = 0;

  // **本对象是在它自己的某个回调里被析构的。**
  //
  // 那一摞栈帧各自还在用本对象的成员，而且**都不归我们收尾**：
  //
  //   `parser_->execute()`          → `parser_`（还在往里写解析状态）
  //   `uvcpp_stream::callback_read` → `tcp_`（正在执行的那个读闭包就存在它里面）
  //   `uvcpp_h2_connection::on_read`/`uvcpp_h2_session::drain` → `h2_`
  //   `uvcpp_loop::run` / `uv_run`  → `loop_`（嵌套计数要在返回之后才减）
  //
  // 所以这一路**一个都不拆**：`tcp_`、`loop_`、`parser_`、`h2_`、`ssl_` 全部留给
  // 循环 —— 这是**有意的泄漏**，换掉一个必然发生的 use-after-free。与
  // `~uvcpp_tcp_client`（`src/net/uvcpp_tcp_client.cpp:126`，同一句
  // `loop_->is_running()` 判据）和 `~uvcpp_ws_client` 是同一条策略。
  //
  // 唯一必须做的是**把读停掉**（而且只能停底层那个）：不停的话循环下一轮还会
  // 从 `uv__read` 回来，一路走到那个捕着 `this` 的闭包上。停的是裸句柄的
  // `read_stop()`，**不是** `tcp_->read_stop()` —— 后者会把 `read_fn_`/`read_arg_`
  // 清掉，而那正是**此刻压在栈上、还没返回**的那个闭包的家。与
  // `~uvcpp_tcp_client` 逐字同形。
  if (loop_ != nullptr && loop_->is_running()) {
    if (tcp_ != nullptr) {
      uvcpp_tcp* raw = tcp_->get_tcp();
      // 句柄还是要关掉，只有**包装对象**留下。上面那句 `is_closing()` 不能省：
      // 这条析构也可能是从**关闭回调里**被调到的（观察者已经摘了，但 h2 那条
      // `on_disconnect` 会 `delete` 本对象），那时句柄已经在关，再关一次是重复入队。
      // 关完之后 `get_handle()` 已经是 nullptr，所以两件事并进同一个守卫。
      if (raw != nullptr && raw->get_handle() != nullptr) {
        raw->read_stop();
        if (!raw->is_closing()) {
          raw->close([](uvcpp_handle*) {});
        }
      }
    }
    return;
  }

#if UVCPP_NGHTTP2_ENABLE
  // 次序在拆 `tcp_` **之前**：h2 层往 `tcp_` 上注册过读回调（捕的是它自己的
  // `this`），而 `tcp_` 反过来不拥有它。倒了就是"回调指向已经释放的对象"。
  delete h2_;
  h2_ = nullptr;
#endif
#if UVCPP_HTTP3_ENABLE
  // 次序在拆 `quic_` **之前**：h3 层捕着它底下那条 QUIC 连接（不拥有），而
  // `quic_` 拥有那条连接并会把它销毁。倒了就是"h3 层指向已经没了的内核"。
  //
  // `quic_` 本身**不删** —— 它是本对象的一个子对象，与 `tcp_` 同一条策略
  // （下面那段"有意的泄漏"）。`quic_->close()` 也没在这里调：析构路径上那条
  // dance 是给 TCP 的句柄写的，QUIC 的收尾是它自己那 256 轮 `UV_RUN_NOWAIT`。
  delete h3_;
  h3_ = nullptr;
#endif
  // Close TCP if still active
  if (tcp_ != nullptr && !has_status(HTTP_CLIENT_CLOSED)) {
    uvcpp_tcp* raw_tcp = tcp_->get_tcp();
    // 判据只能是 `is_closing()`，不能带上 `is_active()`：`uv_*_init` 过、还没
    // connect 的句柄两样都是"否"，带上去它就被判成"早就关完了"，于是 socket
    // 不关、句柄留在 handle_queue 上 —— 紧跟着的 `loop_close()` 返回 UV_EBUSY，
    // 循环内存被释放后 `delete tcp_` 里的 `uv_close()` 还往队列上写，
    // 那就是 use-after-free。实测 2026-09-16：43 处 `closed=0` 全走这条。
    if (raw_tcp != nullptr && !raw_tcp->is_closing()) {
      bool close_done = false;
      raw_tcp->close([&close_done](uvcpp_handle*) { close_done = true; });
      // **有界、不睡眠、不看墙钟**（与 `~uvcpp_tcp_client` 同一形状）。原先是
      // 5000 轮 + 每次 1 毫秒睡眠，后面还跟着一段固定的 20 × 1 毫秒 ——
      // 也就是说每一次"连着、没关就析构"都至少睡 20 毫秒，而且它正是第 10 条
      // 从 `~uvcpp_tcp_client` 里拿掉的那个形状（析构里的 `sleep_for` 就是
      // "在循环线程上跑耗时操作"）。
      //
      // 判据只能用 `close_done`，**不能**改用 `loop_alive()`：句柄 `uv_close`
      // 之后还在 `endgame_handles` 上，而它正是 `uv__loop_alive()` 的一项，
      // 拿它当条件等于把"关闭完成回调放了没有"和"循环还活着"混为一谈。
      for (int i = 0; i < 256 && !close_done; ++i) {
        loop_->run(UV_RUN_NOWAIT);
      }
    } else if (raw_tcp != nullptr && raw_tcp->is_closing()) {
      loop_->run(UV_RUN_NOWAIT);
    }
  }

  // 关之前再按循环自己的判据泵一遍：上面那几步只保证本客户端的 tcp 句柄收尾
  // 了，循环上可能还挂着别人（实测同类形状：一个只关了一半的 `async`）。
  // 判据是 `loop_alive()` 而不是 `loop_close()` —— 后者内部会 `stop()`，
  // 而 `uv_run` 的 `while (r != 0 && loop->stop_flag == 0)` 是**进 body 之前**
  // 判的，停标志一立那一轮就整段空转，交替调用等于原地打转。
  if (loop_ != nullptr) {
    for (int i = 0; i < 256 && loop_->loop_alive() != 0; ++i) {
      loop_->run(UV_RUN_NOWAIT);
    }
  }

  // **`tcp_` 必须趁循环还活着删掉，顺序不能倒过来。**
  //
  // `tcp_` 是本对象自己 `new uvcpp_tcp_client(loop_)` 出来的 —— 借的是本对象的
  // 循环（`owns_loop_ = false`），而 `~uvcpp_tcp_client` 的**第一件事**就是
  // `loop_->is_running()`（`src/net/uvcpp_tcp_client.cpp:126`，读的是
  // `uvcpp_loop::run_depth_`）。先 `delete loop_` 再 `delete tcp_`，那一次读
  // 就是**释放后使用**：裸跑因为那块页还在、读到个"否"而活着，完整页堆把释放过
  // 的页 unmap 掉就当场 `0xC0000005`。实测 2026-09-17（`tests/tools/run_pageheap_gate.py`）：
  // `build-webapp` 74 个用例里 **11 个 `web_*`** 全崩在这一句，cdb 的栈是
  // `~uvcpp_http_client+0x11a → ~uvcpp_tcp_client+0x35`（`cmp dword ptr [rax+0F8h],0`，
  // `rax` 是那个已经删掉的循环、`rcx` 才是 `this`）。
  //
  // 换过来之后为什么安全：删 `tcp_` 时循环**一定还分配着**（`delete loop_` 排在
  // 后面）；而这一步之后到 `loop_close()` 之间**不再泵任何一轮**，所以万一上面
  // 那次收尾没跑完、`tcp_` 的析构往循环上排了一笔 `uv_close`，那笔也只会让
  // `loop_close()` 返回 `UV_EBUSY`、由 `~uvcpp_loop` 按既有策略"泄漏而不释放"，
  // **不会**把已删对象的关闭回调跑起来。
  delete tcp_;
  tcp_ = nullptr;

#if UVCPP_HTTP3_ENABLE
  // 与 `tcp_` **同一个坑、同一条理由**（见上面那二十行）：`quic_` 也是
  // `new uvcpp_quic_client(loop_)` 出来的、借的是本对象的循环，而它的析构同样
  // 要在循环还在分配着的时候跑。所以这一句的位置不是随手放的。
  //
  // **拆之前先道别。** `~uvcpp_quic_client` 走的是 `impl_->teardown()`，那条路
  // 直接 `delete` 内核，**一个字节都不发** —— 对端于是只能等自己的 idle timeout
  // （默认 30 秒）才发现这边没了。`close()` 那一包是**同步**发出去的
  // （`do_close()` → `send_close_packet()`），所以这一句之后紧接着 `delete`
  // 不影响它上路；不发它，一次"用完就析构"就是一次让对端白等半分钟的静默断开。
  //
  // 只影响 h3 那条腿：`quic_` 是懒建的，h1/h2 的连接上它恒为 `nullptr`。
  if (quic_ != nullptr) quic_->close();

  delete quic_;
  quic_ = nullptr;
#endif

  if (loop_ != nullptr) {
    loop_->loop_close();
    delete loop_;
    loop_ = nullptr;
  }
  delete parser_;
  parser_ = nullptr;
#if UVCPP_OPENSSL_ENABLE
  delete ssl_;
  ssl_ = nullptr;
#endif
}

// =========================================================================
// Connect
// =========================================================================

int uvcpp_http_client::connect(const char* host, int port,
                                std::function<void(int)> cb) {
  host_ = host;
  port_ = port;
  last_error_code_ = 0;
#if UVCPP_NGHTTP2_ENABLE
  // 对端道别与否是**每连接**的事实，不能跨连接留着。
  peer_goaway_      = false;
  peer_goaway_code_ = 0;
  peer_goaway_last_ = 0;
#endif

#if UVCPP_HTTP3_ENABLE
  // h3 换的是**传输**（UDP），所以它在最前面判：`cb` 为空那条路（= `connect_wait`
  // 的同步写法）对 h3 不成立，理由写在 `set_http3_enabled()` 的说明里。
  if (http3_enabled_) {
    // SOCKS5 是**TCP 上**的握手，h3 走 QUIC/UDP —— 这条腿没有代理可用。
    // 退化成直连就是代理泄漏（请求从本机 IP 出去了，而调用方以为走了代理），
    // 所以宁可当场失败。
    if (tcp_ != nullptr && tcp_->socks5_enabled()) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = UV_ENOTSUP;
      if (cb) cb(UV_ENOTSUP);
      return UV_ENOTSUP;
    }
    if (!cb) {
      last_error_code_ = UV_ENOTSUP;
      return UV_ENOTSUP;
    }
    return connect_quic(host, port, std::move(cb));
  }
#endif

  if (cb) {
#if UVCPP_OPENSSL_ENABLE
    // TLS 必须**在 connect 之前**装上。
    //
    // `uvcpp_tcp_client` 的握手是 memory BIO + 读事件驱动的：装晚了没有人去
    // 推进它，而它把握手回调压住、直到会话真的建立才调 `cb` —— 于是下面那句
    // "回调到了就能直接发"在 TLS 上也照样成立。
    //
    // 以前这里是反过来的：先明文 connect，再在完成回调里**阻塞式**握手，
    // 然后 `send()` 把明文请求写进这条已经加密的 socket。对端按畸形记录丢掉，
    // 症状是"连上了、写成功了、永远等不到响应" —— 没有任何一处报错。
    if (ssl_enabled_ && ssl_ctx_ != nullptr) {
      if (tcp_->is_tls()) {
        // 同一个 client 上第二次 connect：底层还挂着上一条会话的密钥，
        // 复用它是"用旧密钥加密"这种静默错答案。宁可不做。
        set_status(HTTP_CLIENT_ERROR);
        last_error_code_ = UV_ENOTSUP;
        cb(UV_ENOTSUP);
        return UV_ENOTSUP;
      }
      const int trc = tcp_->enable_tls(ssl_ctx_);
      if (trc != 0) {
        set_status(HTTP_CLIENT_ERROR);
        last_error_code_ = trc;
        cb(trc);
        return trc;
      }
      // 说 HTTP/1.1，还是允许协商 h2，由 `set_http2_enabled()` 决定；**默认钉死
      // http/1.1**（理由与 `do_ssl_handshake` 那条相同）。靠"用户的 context 上
      // 大概没设 ALPN"是不行的：同一个 context 很可能同时给别的用途
      // （`set_ssl_context` 收的就是别人的 ctx），那时协商出 h2 而本层照发
      // HTTP/1.1 报文 —— 服务端按二进制帧解析，症状是"连上了、写成功了、
      // 永远等不到响应"，一处报错都没有。
      //
      // 开了 h2 也**仍然把 `http/1.1` 留在名单里**：这是协商不是强制，服务端不认
      // h2 就照常走 h1，那不是错误。
      std::vector<std::string> alpn;
#if UVCPP_NGHTTP2_ENABLE
      if (http2_enabled_) alpn.push_back("h2");
#endif
      alpn.push_back("http/1.1");
      if (!tcp_->set_tls_alpn_protos(alpn)) {
        set_status(HTTP_CLIENT_ERROR);
        last_error_code_ = UV_EINVAL;
        cb(UV_EINVAL);
        return UV_EINVAL;
      }
    }
#endif
    int init_rc = tcp_->connect(host, port, [this, cb](int status) {
      if (status != 0) { set_status(HTTP_CLIENT_ERROR); last_error_code_ = status; cb(status); return; }
      set_status(HTTP_CLIENT_CONNECTED);
      clear_status(HTTP_CLIENT_ERROR);
#if UVCPP_NGHTTP2_ENABLE
      // ALPN 是握手内谈完的，走到这里已是终局 —— 不需要嗅字节，也不需要等。
      negotiated_alpn_ = tcp_->tls_alpn_selected();
      if (negotiated_alpn_ == "h2") {
        // h2 层必须在**socket 可用之后**才建：它的 `start()` 会调
        // `read_start_events()`，而那个在没连上的 client 上返回 UV_ENOTCONN。
        const int hrc = start_h2();
        if (hrc != 0) {
          // **连 CONNECTED 一起摘掉。** 协商出来的就是 h2，只是我们起不来 ——
          // 留着 CONNECTED，后面的 `send()` 会走 h1 那条路，把 HTTP/1.1 明文写进
          // 一条对端按二进制帧解析的连接。那正是本文件反复交代过的"写成功了、
          // 响应等不到，一处报错都没有"。
          clear_status(HTTP_CLIENT_CONNECTED);
          set_status(HTTP_CLIENT_ERROR);
          last_error_code_ = hrc;
          cb(hrc);
          return;
        }
      }
#endif
      cb(0);
    });
    if (init_rc != 0) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = init_rc;
      cb(init_rc);
      return init_rc;
    }
    return 0;
  }
  return connect_wait(host, port);
}

// 定义在下面的"阻塞 socket 助手"一节；`connect_wait` 的 TLS 分支要用它给
// 握手装超时，所以先声明。
static void set_socket_timeout(uv_os_sock_t fd, int timeout_ms);
static long long deadline_remain_ms(
    const std::chrono::steady_clock::time_point& deadline);

int uvcpp_http_client::connect_wait(const char* host, int port,
                                     int timeout_ms) {
  host_ = host;
  port_ = port;
  last_error_code_ = 0;
#if UVCPP_NGHTTP2_ENABLE
  peer_goaway_      = false;
  peer_goaway_code_ = 0;
  peer_goaway_last_ = 0;
#endif

#if UVCPP_HTTP3_ENABLE
  // 同步那条路是对**socket fd** 做阻塞收发的（`send_wait_plain` 的说明里写了
  // 它连超时都只有 Windows 支），而 QUIC 没有"一条连接的 fd"这回事 —— 它要做
  // 的是泵它自己的循环。所以这里报错，**不是**"悄悄退化成 h1"：那样会把明文
  // HTTP/1.1 写进一条 UDP 上的 QUIC 连接，一处报错都没有。
  if (http3_enabled_) {
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif

  // The connect callback can fire *after* this function returns: on timeout
  // the caller destroys the client, whose destructor pumps the loop to close
  // the still-pending TCP handle. Capturing stack references here made that
  // late callback write into a dead frame (SIGSEGV in
  // ~uvcpp_http_client when the directory is unreachable). Keep the state on
  // the heap so a late callback is harmless.
  struct connect_state {
    bool done = false;
    int result = 0;
  };
  const auto state = std::make_shared<connect_state>();
  int init_rc = tcp_->connect(host, port, [state](int status) {
    state->result = status;
    state->done = true;
  });
  if (init_rc != 0) {
    // 连接未能发起（例如主机名解析失败）——立即返回，避免空等超时
    last_error_code_ = init_rc;
    return init_rc;
  }

  auto start = std::chrono::steady_clock::now();
  const std::chrono::steady_clock::time_point connect_deadline =
      start + std::chrono::milliseconds(timeout_ms);
  while (!state->done) {
    loop_->run(UV_RUN_NOWAIT);
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count() >= timeout_ms) {
      last_error_code_ = UV_ETIMEDOUT;
      return UV_ETIMEDOUT;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  const int result = state->result;

  if (result == 0) {
    set_status(HTTP_CLIENT_CONNECTED);
#if UVCPP_OPENSSL_ENABLE
      if (ssl_enabled_) {
        uv_os_sock_t sock;
        if (uvcpp_handle::fileno(tcp_->get_tcp(), sock) != 0) {
          set_status(HTTP_CLIENT_ERROR); last_error_code_ = -1; return -1;
        }
        // TCP 连上了但对端不发 ServerHello 时，阻塞的 SSL_connect 会一直等 ——
        // 握手同样要有墙钟上限，而且与 TCP 连接共用同一个**总** deadline。
        const long long hs_remain = deadline_remain_ms(connect_deadline);
        if (hs_remain <= 0) {
          set_status(HTTP_CLIENT_ERROR);
          last_error_code_ = UV_ETIMEDOUT;
          return UV_ETIMEDOUT;
        }
        set_socket_timeout(sock, static_cast<int>(hs_remain));
        const int hrc = do_ssl_handshake(static_cast<int>(sock),
                                         static_cast<int>(hs_remain));
        if (hrc <= 0) {
          set_status(HTTP_CLIENT_ERROR);
          last_error_code_ = hrc;
          return hrc;
        }
      }
#endif
    clear_status(HTTP_CLIENT_ERROR);
  } else {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = result;
  }
  return result;
}

// =========================================================================
// Send — async
// =========================================================================

int uvcpp_http_client::send(const uvcpp_http_request& req,
                             std::function<void(const uvcpp_http_response&, int)> cb) {
  if (!has_status(HTTP_CLIENT_CONNECTED)) {
    last_error_code_ = UV_ENOTCONN;
    return UV_ENOTCONN;
  }

#if UVCPP_OPENSSL_ENABLE
  // `send_wait` 里那个守卫的**反面**，两边都要有。
  //
  // `connect_wait()` + `set_ssl_context()` 建的是本层自己的 fd-based **阻塞**
  // 会话（`do_ssl_handshake`）：密钥在 `ssl_` 里，socket 被设成阻塞模式。而这条
  // 异步路径只调 `tcp_->write()` —— 它**不经过** `ssl_`，于是明文请求进了加密
  // socket，调用方看到的是"写成功、响应永远不来"（正是 `ff107fe` 修掉的那个
  // 缺陷，只是换了入口）。附带一层：那条 socket 是阻塞的，从这里写会在循环
  // 线程上挂住。
  //
  // 只置 `last_error_code_`、不把 status 打成 ERROR —— 与上面 `UV_ENOTCONN`
  // 那条一致：客户端没坏，只是这个入口对它不适用（`send_wait()` 照旧能用）。
  if (ssl_enabled_ && ssl_ != nullptr) {
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif

#if UVCPP_NGHTTP2_ENABLE
  // 协商成 h2 的连接走另一条路：`parser_` / `pending_resp_` / `user_cb_` 这套
  // 是 llhttp 的附属品，在 h2 上全是空的。响应按流 id 归位（`h2_streams_`），
  // 所以这里**不能**碰下面那些状态复位 —— 那些是按"一条连接一个在飞请求"写的。
  if (h2_active_) return send_h2(req, std::move(cb));
#endif
#if UVCPP_HTTP3_ENABLE
  // 一行**在 h2 那行之前**：h3 连的是 UDP，这条连接上根本不会有 h2 会话
  // （`h2_active_` 恒假），两件事互斥。放在前面是照"换的是传输"这个层级来的 ——
  // 将来谁把两个开关一起打开，走的也是这条。
  if (h3_active_) return send_h3(req, std::move(cb));
#endif

  // Reset state for new request
  last_error_code_ = 0;
  clear_status(HTTP_CLIENT_COMPLETE);
  clear_status(HTTP_CLIENT_ERROR);
  body_buf_.clear();
  stream_discard_ = false;
  response_headers_done_ = false;
  pending_resp_ = uvcpp_http_response();
  // 默认构造是 `200 OK`，而现在**一个字节的响应都还没来**。留一个编出来的
  // 200 在这儿，等到 `on_tcp_close` 那条路把它交付出去，日志里就是"请求失败
  // 了，但状态码 200" —— 而那个 200 对端从没说过（见 `HTTP_STATUS_NONE`）。
  pending_resp_.status_code    = HTTP_STATUS_NONE;
  pending_resp_.status_message = http_status_reason(HTTP_STATUS_NONE);
  user_cb_ = std::move(cb);

  // Reset parser and install callbacks
  parser_->reset();
  // HEAD 的响应有 Content-Length 却没有 body（RFC 7231 §4.3.2）—— 得让解析器
  // 知道"刚发出去的是 HEAD"，否则它会一直等那个永远不来的 body，回调永远不
  // 落地，请求只会超时。必须在 reset() **之后**：llhttp_init 会把标志清掉。
  parser_->set_request_method(req.method);
  // 下面这一组连同读、写那两个闭包都捕 `tok`：**本类最自然的用法就是在响应
  // 回调里 `delete` 客户端**，而那时这些闭包还挂在 `tcp_` / `parser_` 上，
  // 析构之后必须自己知道"别碰"。（`parser_` 由本层持有，析构那条路会把它
  // 一并交出去 —— 见 `~uvcpp_http_client`。）
  std::weak_ptr<char> tok = alive_token_;
  parser_->set_on_body([this, tok](const char* at, size_t len) {
    if (tok.expired()) return;
    if (stream_discard_) return;  // cancel_stream() 之后当前批的剩余块
    if (stream_active_) {
      // 暂停之后（或暂停指令之后、同一次 execute() 的剩余块）先攒着 ——
      // 本批最多一个读缓冲，`resume()` 时补投。
      if (stream_paused_) {
        if (len > 0) stream_pending_.append(at, len);
        return;
      }
      bool keep_going = true;
      if (stream_body_cb_ && len > 0) keep_going = stream_body_cb_(at, len);
      // 回调里可以 cancel_stream() / delete 本对象。
      if (tok.expired()) return;
      if (!keep_going) {
        stream_paused_ = true;
        // 从**当前读回调内部**停读：uv_read_stop 允许在回调里调，且不会
        // 清掉 async 读回调（`read_resume()` 接着投递）。
        if (tcp_ != nullptr) tcp_->read_pause();
      }
      return;
    }
    body_buf_.append_data(at, len);
  });
  parser_->set_on_headers_complete([this, tok]() {
    if (tok.expired()) return;
    response_headers_done_ = true;
    // 头一到就把**真的**状态行与头部记进 `pending_resp_`：对端在这条响应收完
    // 之前断开（`on_tcp_close` / 写错那两条路）时，交付给调用方的就是这些。
    // 拖到 `on_response_complete()` 才填，错误路径上交出去的会是初值 ——
    // 一个对端从没说过的 `200 OK`，即使它已经明明白白回过 404。
    // （`extract_metadata()` 排在本回调**之前**，所以这两句读到的是本块的结果。）
    pending_resp_.version        = parser_->get_uvcpp_http_version();
    pending_resp_.status_code    = parser_->get_status_code();
    pending_resp_.status_message = http_status_reason(pending_resp_.status_code);
    pending_resp_.headers        = parser_->get_headers();
    if (stream_active_ && stream_headers_cb_) {
      // 头对象借用 `pending_resp_`：只在回调期间保证有效，要留存请自己拷。
      std::function<void(const uvcpp_http_response&)> cb = stream_headers_cb_;
      cb(pending_resp_);
    }
  });
  parser_->set_on_message_complete([this, tok]() {
    if (tok.expired()) return;
    on_response_complete();
  });

  // Read handler — only set on first request; keep-alive reuses existing
  if (!has_status(HTTP_CLIENT_RECEIVING)) {
    tcp_->read_start([this, tok](uvcpp_buf* buf) {
      if (tok.expired()) return;
      if (buf && buf->size() > 0) {
        // 令牌要**传进去**：`execute()` 会同步跑用户回调，用户在那里删掉本
        // 对象之后，`on_tcp_data` 剩下的那几句还在用 `this`。它自己读不到
        // 任何成员（内存已经还了），只能读这个由闭包带来的局部副本。
        on_tcp_data(buf, tok);
      }
    });
  }

  // Serialize request and write
  set_status(HTTP_CLIENT_SENDING);

  // `set_keep_alive(false)` 要在**线上**兑现，否则这个 setter 的效果是零：报文里
  // 永远是 `uvcpp_http_request.cpp:131-132` 兜底加的那条 `connection: keep-alive`。
  // 调用方自己设过 `connection` 就不覆盖。默认 `keep_alive_` 为真，所以常规路径
  // 上一次额外拷贝都不做。
  const bool add_conn_close = !keep_alive_ && !req.has_header("connection");

#if UVCPP_ZLIB_ENABLE
  // 压缩开着就补 accept-encoding（在**可变副本**上补，调用方的请求对象不动）。
  // 这条规则与两条阻塞路径共用 `add_accept_encoding()` —— 从前是各写一份，
  // 阻塞那两份干脆漏了。
  uvcpp_http_request req_copy = req;
  add_accept_encoding(req_copy);
  if (add_conn_close) req_copy.set_header("connection", "close");
  std::string raw = req_copy.to_string();
#else
  std::string raw;
  if (add_conn_close) {
    uvcpp_http_request req_copy = req;
    req_copy.set_header("connection", "close");
    raw = req_copy.to_string();
  } else {
    raw = req.to_string();
  }
#endif

  tcp_->write(raw.c_str(), raw.size(), [this, tok](int status) {
    if (tok.expired()) return;
    if (status != 0) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = status;
      if (stream_active_) {
        finish_stream(status);
        return;
      }
      if (user_cb_) {
        // **先挪走再调**（与 `on_response_complete` 同形状）：用户回调里可以
        // 析构本对象，调完再碰 `user_cb_` 就是往已释放的内存上写。
        std::function<void(const uvcpp_http_response&, int)> cb =
            std::move(user_cb_);
        user_cb_ = nullptr;
        cb(pending_resp_, status);
      }
      return;
    }
    clear_status(HTTP_CLIENT_SENDING);
    set_status(HTTP_CLIENT_RECEIVING);
  });

  return 0;
}

// =========================================================================
// Send — streaming response (#51)
// =========================================================================

int uvcpp_http_client::send_stream(
    const uvcpp_http_request& req,
    std::function<void(const uvcpp_http_response& head)> on_headers,
    std::function<bool(const char* data, size_t len)> on_body,
    std::function<void(int status)> on_end) {
#if UVCPP_NGHTTP2_ENABLE
  if (h2_active_) return UV_ENOTSUP;
#endif
#if UVCPP_HTTP3_ENABLE
  if (h3_active_) return UV_ENOTSUP;
#endif
#if UVCPP_OPENSSL_ENABLE
  // 同步 TLS 会话是 fd-based 阻塞的，不属于这条异步读路径。
  if (ssl_enabled_ && ssl_ != nullptr) return UV_ENOTSUP;
#endif
  if (!on_body || !on_end) return UV_EINVAL;
  if (stream_active_ || user_cb_) return UV_EBUSY;
  if (!has_status(HTTP_CLIENT_CONNECTED)) {
    last_error_code_ = UV_ENOTCONN;
    return UV_ENOTCONN;
  }

  stream_headers_cb_       = std::move(on_headers);
  stream_body_cb_          = std::move(on_body);
  stream_end_cb_           = std::move(on_end);
  stream_active_           = true;
  stream_paused_           = false;
  stream_complete_pending_ = false;
  stream_discard_          = false;
  stream_pending_.clear();

  // 复用完整响应那条异步路径（写请求 + 解析器 + keep-alive 收尾），只是
  // `set_on_body` / `on_response_complete` 看到 `stream_active_` 后改走分块
  // 交付、不攒 body。`send()` 的同步错误不会回调 `on_end`（见头文件契约），
  // 这里把状态清掉即可。
  const int rc = send(req, nullptr);
  if (rc != 0) {
    stream_active_           = false;
    stream_paused_           = false;
    stream_complete_pending_ = false;
    stream_pending_.clear();
    stream_headers_cb_ = nullptr;
    stream_body_cb_    = nullptr;
    stream_end_cb_     = nullptr;
  }
  return rc;
}

int uvcpp_http_client::resume() {
  if (!stream_active_) return UV_EINVAL;
  if (!stream_paused_ && stream_pending_.empty() && !stream_complete_pending_) {
    return 0;  // 没有暂停
  }
  stream_paused_ = false;

  if (!stream_pending_.empty()) {
    std::string chunk;
    chunk.swap(stream_pending_);
    bool keep_going = true;
    if (stream_body_cb_) keep_going = stream_body_cb_(chunk.data(), chunk.size());
    if (!stream_active_) return 0;  // 回调里 cancel_stream() / 析构
    if (!keep_going) {
      stream_paused_ = true;
      if (tcp_ != nullptr) tcp_->read_pause();
      return 0;
    }
  }

  if (stream_complete_pending_) {
    finish_stream(0);
    return 0;
  }
  if (tcp_ == nullptr) return 0;
  return tcp_->read_resume();
}

void uvcpp_http_client::cancel_stream() {
  if (!stream_active_) return;
  // 回调里可以 `delete this`：令牌在析构里失效，之后的 `tcp_->close()` 就不再碰。
  std::weak_ptr<char> tok = alive_token_;
  stream_discard_ = true;
  finish_stream(UV_ECANCELED);
  if (tok.expired()) return;
  // 立刻把"连着"摘掉：`tcp_->close()` 的关闭观察者是**之后**才到的，而
  // 这期间调用方完全可能再 `send()` —— 那会往一条正在关的连接里写。
  clear_status(HTTP_CLIENT_CONNECTED);
  set_status(HTTP_CLIENT_ERROR);
  last_error_code_ = UV_ECANCELED;
  if (tcp_ != nullptr) tcp_->close();
}

bool uvcpp_http_client::is_streaming() const { return stream_active_; }

void uvcpp_http_client::finish_stream(int status) {
  if (!stream_active_) return;
  stream_active_           = false;
  stream_paused_           = false;
  stream_complete_pending_ = false;
  stream_pending_.clear();
  std::function<void(int)> end = std::move(stream_end_cb_);
  stream_end_cb_     = nullptr;
  stream_headers_cb_ = nullptr;
  stream_body_cb_    = nullptr;
  if (end) end(status);
}

// =========================================================================
// Send — sync
// =========================================================================

int uvcpp_http_client::send_wait_once(const uvcpp_http_request& req,
                                       uvcpp_http_response& resp,
                                       int timeout_ms) {
#if UVCPP_NGHTTP2_ENABLE
  // 与"异步 connect + send_wait"是**同一条纪律**：阻塞式 socket I/O 要独占
  // socket，驱动不了 h2 那条内存 BIO 会话。这里必须报错，**不能**落到
  // `send_wait_plain` —— 那会往一条正跑着二进制帧的连接里写 HTTP/1.1 明文，
  // 症状同样是"写成功了、响应等不到"，一处报错都没有。
  if (h2_active_) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif
#if UVCPP_HTTP3_ENABLE
  // 同一条纪律，换了个理由：h2 那边是"阻塞式 I/O 驱动不了内存 BIO 会话"，
  // h3 这边更彻底 —— 底下**没有 socket fd** 可阻塞，要动的是 QUIC 自己的循环。
  if (h3_active_ || http3_enabled_) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif

#if UVCPP_OPENSSL_ENABLE
  if (ssl_enabled_ && ssl_) {
    return send_wait_ssl(req, resp, timeout_ms);
  }
  if (ssl_enabled_) {
    // 连接是**异步 TLS** 建的（`connect(host, port, cb)` + `set_ssl_context`）：
    // 会话在 `uvcpp_tcp_client` 的 memory BIO 里，而阻塞式的 SSL_read/SSL_write
    // 要独占 socket，接管不了它。这里必须报错，**不能**落到 send_wait_plain ——
    // 那正是本轮在修的 #2：把明文写进一条已经加密的连接，而调用方只看到
    // "请求发出去了、响应等不到"。换了个入口，错答案一模一样。
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
  // 纯 HTTP 同步请求也走阻塞式 socket I/O，完全绕开 libuv 的异步 read/close
  // 路径，规避连接关闭时析构 close-dance 引发的内存损坏。
  return send_wait_plain(req, resp, timeout_ms);
#else
  bool done = false;
  int result_err = 0;

  int rc = send(req, [&done, &result_err, &resp](
                          const uvcpp_http_response& r, int err) {
    result_err = err;
    if (err == 0) resp = r;
    done = true;
  });

  if (rc != 0) return rc;

  auto start = std::chrono::steady_clock::now();
  while (!done) {
    loop_->run(UV_RUN_NOWAIT);
    if (std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count() >= timeout_ms) {
      last_error_code_ = UV_ETIMEDOUT;
      return UV_ETIMEDOUT;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }

  return result_err;
#endif
}

// =========================================================================
// 重定向跟随（同步 send_wait 那条路）
// =========================================================================

namespace {

std::string redirect_lower(const std::string& s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); ++i) {
    const char c = out[i];
    if (c >= 'A' && c <= 'Z') out[i] = static_cast<char>(c + ('a' - 'A'));
  }
  return out;
}

std::string redirect_trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return s.substr(b, e - b);
}

/// RFC 3986 §5.2.4 的实用版：丢掉 `.` / `..` 段，保留结尾的 `/` 与 query。
///
/// 不做百分号解码 —— 路径里的 `%2e%2e` 不是点段（RFC 3986 §6.2.2 的等价性
/// 只对未保留字符成立），在这里解码反而会把 `/a/%2e%2e/b` 变成 `/b`。
std::string redirect_normalize_path(const std::string& raw) {
  const size_t q = raw.find('?');
  std::string  p  = q == std::string::npos ? raw : raw.substr(0, q);
  const std::string query = q == std::string::npos ? std::string() : raw.substr(q);
  if (p.empty()) p = "/";
  if (p[0] != '/') p.insert(p.begin(), '/');

  std::vector<std::string> segs;
  size_t i = 0;
  while (i < p.size()) {
    size_t j = p.find('/', i + 1);
    if (j == std::string::npos) j = p.size();
    const std::string seg = p.substr(i, j - i);  // 带前导 '/'
    if (seg == "/.") {
      // 丢掉
    } else if (seg == "/..") {
      if (!segs.empty()) segs.pop_back();
    } else if (seg != "/") {
      segs.push_back(seg);
    }
    i = j;
  }
  std::string out;
  for (size_t k = 0; k < segs.size(); ++k) out += segs[k];
  if (out.empty()) out = "/";
  // 结尾的 '/' 是语义的一部分（`/a/` 与 `/a` 对服务端不是同一件事）。
  if (p.size() > 1 && p[p.size() - 1] == '/' && out[out.size() - 1] != '/') {
    out += '/';
  }
  return out + query;
}

struct redirect_target {
  bool        has_authority = false;
  std::string scheme;  ///< "http" / "https"；没有 authority 时为空
  std::string host;
  int         port = 0;
  std::string path;  ///< 归一化之后的 path+query，可直接当请求行里的 URL
};

/// 解析 `location` 并解析出**跳转目标**；@p cur_url 只用于相对路径的合并。
///
/// @return false = `location` 里有 CR/LF（注入面）或端口不合法。
bool redirect_parse_location(const std::string& raw, const std::string& cur_url,
                             bool cur_tls, redirect_target& out) {
  const std::string s0 = redirect_trim(raw);
  if (s0.find('\r') != std::string::npos ||
      s0.find('\n') != std::string::npos) {
    return false;
  }
  std::string s = s0;
  const size_t frag = s.find('#');
  if (frag != std::string::npos) s.erase(frag);

  std::string rest = s;
  const std::string low = redirect_lower(s);
  if (low.compare(0, 7, "http://") == 0) {
    out.has_authority = true;
    out.scheme        = "http";
    rest              = s.substr(7);
  } else if (low.compare(0, 8, "https://") == 0) {
    out.has_authority = true;
    out.scheme        = "https";
    rest              = s.substr(8);
  } else if (s.compare(0, 2, "//") == 0) {
    out.has_authority = true;
    out.scheme        = cur_tls ? "https" : "http";
    rest              = s.substr(2);
  }

  if (out.has_authority) {
    const size_t auth_end = rest.find_first_of("/?");
    const std::string authority =
        auth_end == std::string::npos ? rest : rest.substr(0, auth_end);
    std::string tail =
        auth_end == std::string::npos ? std::string() : rest.substr(auth_end);
    if (authority.empty()) return false;

    // IPv6 字面量：`[::1]:8080`。方括号只在这里存在，`host_` 那边没有。
    size_t host_end = authority.size();
    std::string host_port = authority;
    if (!authority.empty() && authority[0] == '[') {
      const size_t close = authority.find(']');
      if (close == std::string::npos) return false;
      out.host  = authority.substr(1, close - 1);
      host_end  = close + 1;
      host_port = authority.substr(host_end);
    } else {
      const size_t colon = authority.find(':');
      host_end = colon == std::string::npos ? authority.size() : colon;
      out.host = authority.substr(0, host_end);
      host_port = colon == std::string::npos ? std::string() : authority.substr(colon);
    }
    if (out.host.empty()) return false;

    int port = out.scheme == "https" ? 443 : 80;
    if (!host_port.empty()) {
      if (host_port[0] != ':') return false;
      const std::string digits = host_port.substr(1);
      if (digits.empty() || digits.size() > 5) return false;
      int v = 0;
      for (size_t k = 0; k < digits.size(); ++k) {
        if (digits[k] < '0' || digits[k] > '9') return false;
        v = v * 10 + (digits[k] - '0');
      }
      if (v <= 0 || v > 65535) return false;
      port = v;
    }
    out.port = port;

    if (tail.empty()) tail = "/";
    if (tail[0] == '?') tail.insert(tail.begin(), '/');
    if (tail[0] != '/') return false;
    out.path = redirect_normalize_path(tail);
    return true;
  }

  // 相对引用：与当前请求的 URL 合并（RFC 3986 §5.2.2）。
  if (!s.empty() && s[0] == '?') {
    std::string base = cur_url;
    const size_t q = base.find('?');
    if (q != std::string::npos) base.erase(q);
    if (base.empty()) base = "/";
    out.path = redirect_normalize_path(base + s);
    return true;
  }
  if (!s.empty() && s[0] == '/') {
    out.path = redirect_normalize_path(s);
    return true;
  }
  std::string base = cur_url;
  const size_t q = base.find('?');
  if (q != std::string::npos) base.erase(q);
  const size_t slash = base.rfind('/');
  if (slash == std::string::npos) {
    base = "/";
  } else {
    base.erase(slash + 1);
  }
  if (base.empty() || base[0] != '/') base.insert(base.begin(), '/');
  out.path = redirect_normalize_path(base + s);
  return true;
}

/// `location` 指向的源是否就是这条连接当前的源（scheme + host + port）。
bool redirect_same_origin(const redirect_target& t, const std::string& host,
                          int port, bool tls) {
  if (!t.has_authority) return true;
  const std::string want_scheme = tls ? "https" : "http";
  if (t.scheme != want_scheme) return false;
  if (t.port != port) return false;
  return redirect_lower(t.host) == redirect_lower(host);
}

/// 按 RFC 9110 §15.4 改写方法与 body。
void redirect_rewrite_request(uvcpp_http_request& r, int status) {
  // 307 / 308 明确要求保留方法与 body。
  if (status == 307 || status == 308) return;
  if (r.method == http_method::HTTP_HEAD) return;
  // 303 一律 GET；301/302 上 POST 按历史行为改成 GET（RFC 允许）。
  if (status != 303 && r.method != http_method::HTTP_POST) return;

  r.method = http_method::HTTP_GET;
  r.body.clear();
  // 留着这些头而 body 是空的，服务端会一直等一个永远不来的 body。
  r.remove_header("content-length");
  r.remove_header("content-type");
  r.remove_header("transfer-encoding");
  r.remove_header("content-encoding");
}

}  // namespace

void uvcpp_http_client::set_follow_redirects(bool enable, int max_hops) {
  follow_redirects_  = enable;
  max_redirect_hops_ = max_hops > 0 ? max_hops : 5;
}

int uvcpp_http_client::send_wait(const uvcpp_http_request& req,
                                  uvcpp_http_response& resp,
                                  int timeout_ms) {
  redirect_count_ = 0;
  last_redirect_location_.clear();
  if (!follow_redirects_) return send_wait_once(req, resp, timeout_ms);

  const int hops = max_redirect_hops_ > 0 ? max_redirect_hops_ : 5;
#if UVCPP_OPENSSL_ENABLE
  const bool cur_tls = is_ssl_enabled();
#else
  const bool cur_tls = false;
#endif
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0);

  uvcpp_http_request cur = req;
  for (;;) {
    int remaining = timeout_ms;
    if (timeout_ms > 0) {
      const std::chrono::milliseconds left =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              deadline - std::chrono::steady_clock::now());
      remaining = left.count() > 0 ? static_cast<int>(left.count()) : 0;
      if (remaining <= 0) {
        last_error_code_ = UV_ETIMEDOUT;
        return UV_ETIMEDOUT;
      }
    }

    const int rc = send_wait_once(cur, resp, remaining);
    if (rc != 0) return rc;

    const int sc = static_cast<int>(resp.status_code);
    if (sc != 301 && sc != 302 && sc != 303 && sc != 307 && sc != 308) {
      return 0;
    }
    const std::string loc = resp.get_header("location");
    if (loc.empty()) return 0;  // 3xx 但没有 Location：交付给调用方

    if (redirect_count_ >= hops) {
      last_error_code_ = UV_ELOOP;
      return UV_ELOOP;
    }

    redirect_target target;
    if (!redirect_parse_location(loc, cur.url, cur_tls, target)) {
      last_error_code_ = UV_EINVAL;
      return UV_EINVAL;
    }
    if (!redirect_same_origin(target, host_, port_, cur_tls)) {
      // 跨源：**停**，把这一条 3xx 原样交给调用方。见头文件里那段理由。
      return 0;
    }

    last_redirect_location_ = loc;
    ++redirect_count_;
    cur.url = target.path;
    redirect_rewrite_request(cur, sc);
  }
}

// =========================================================================
// TCP data handler
// =========================================================================

void uvcpp_http_client::on_tcp_data(uvcpp_buf* buf,
                                    const std::weak_ptr<char>& tok) {
  if (buf == nullptr || buf->size() == 0) return;

  const char* data = buf->get_const_data();
  size_t len = buf->size();
  parser_->execute(data, len);

  // **这一句之前不能碰本对象的任何成员。** `execute()` 会同步跑到用户的
  // `send()` 回调里（响应收全时走 `set_on_message_complete`），而用户完全
  // 可以在那里 `delete this` —— 那时 `this` 的内存已经还了，下面每一句
  // （包括 `parser_->has_error()` 里的 `parser_`）都是释放后使用。
  // 令牌是闭包带来的、独立于本对象的那一块，是这里唯一读得的东西。
  if (tok.expired()) return;

  if (parser_->has_error()) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_EINVAL;
    if (stream_active_) {
      finish_stream(last_error_code_);
      return;
    }
    if (user_cb_) {
      std::function<void(const uvcpp_http_response&, int)> cb =
          std::move(user_cb_);
      user_cb_ = nullptr;
      cb(pending_resp_, last_error_code_);
    }
  }
}

void uvcpp_http_client::on_tcp_close() {
  // 只会被叫一次：`fire_close_callbacks()` 是把观察者表整个 swap 出去再跑的
  // （`uvcpp_tcp_client.cpp:1735`），跑过的观察者不会再被叫第二遍。
  //
  // **不置 `HTTP_CLIENT_CLOSED`** —— 见 `on_h2_disconnect` 那段：那个标志在本类里
  // 是"`tcp_` 的句柄已经关完了"，而这条路上句柄**还开着**（`uvcpp_tcp_client.cpp`
  // 的 `nread < 0` 分支只通知、不 `uv_close`）。置上会让析构跳过关闭那一段，
  // 句柄留在 loop 上，`loop_close()` 拿到 `UV_EBUSY`、循环内存被泄漏。
  // 清 `CONNECTED` 才是这条路上该说的话：连接没了，后面的 `send()` 应当
  // 拿到 `UV_ENOTCONN`，而不是写进一条死 socket。
  clear_status(HTTP_CLIENT_CONNECTED);

  if (stream_active_) {
    // 消息已经完整、只是还有一块暂停期间攒下的 body 没交付：让 `resume()`
    // 把 pending 交完再报 0，不要在这里提前报成"连接断了"。
    if (stream_complete_pending_) return;
    finish_stream(UV_ECONNRESET);
    return;
  }

  // h2 连接上这条观察者也会响（h2 层用的是 `read_start_events`，`nread < 0`
  // 分支照样往下走 `fire_close_callbacks()`），但断开已经由 `on_h2_disconnect`
  // 结算过了，而那条路上 `user_cb_` 恒为空 —— 这里什么都不做才是对的。
  // 把错误码提到这道门外面就会把 `UV_ECANCELED` 覆盖成 h1 那套 `UV_ECONNRESET`。
  if (!user_cb_ || has_status(HTTP_CLIENT_COMPLETE)) return;

  // **以连接关闭定界的响应**（HTTP/1.0、`Connection: close` 且没有
  // `Content-Length` / `Transfer-Encoding`）只有 EOF 才能判定完整：llhttp 要
  // `finish()` 才会发 `message_complete`。此前这条路上直接交
  // `UV_ECONNRESET`，把已经收到的状态行与正文一起当失败丢掉 ——
  // `openssl s_server`、以及任何用关闭定界的老式服务端都会踩到
  // （`uvp#274` 的第二个症状）。正文已在 `set_on_body` 里攒着，这里只补
  // 那一声"报文结束"。
  //
  // 只有**已经开始解析**才轮得到 `finish()`：`llhttp_finish` 对一个还没见过
  // 任何字节的解析器返回 OK —— 不设这道判据，"对端连一个响应字节都没发就断开"
  // 会从 ECONNRESET 变成一次"成功的空响应"（`test_web_http_client_close_func`
  // 的场景 1 正是这么红的）。
  if (parser_ != nullptr &&
      parser_->get_state() != http_parser_state::IDLE &&
      parser_->finish() == 0) {
    on_response_complete();
    return;
  }

  set_status(HTTP_CLIENT_ERROR);
  last_error_code_ = UV_ECONNRESET;
  // **先挪走再调**（与 `on_response_complete` 同形状）：用户回调里可以析构本
  // 对象，调完再碰 `user_cb_` 就是往已释放的内存上写。
  std::function<void(const uvcpp_http_response&, int)> cb = std::move(user_cb_);
  user_cb_ = nullptr;
  cb(pending_resp_, UV_ECONNRESET);
}

void uvcpp_http_client::on_response_complete() {
  set_status(HTTP_CLIENT_COMPLETE);
  clear_status(HTTP_CLIENT_RECEIVING);

  if (stream_discard_) {   // 已取消：这一批的收尾不再交付任何东西
    stream_discard_ = false;
    return;
  }

  pending_resp_.version        = parser_->get_uvcpp_http_version();
  pending_resp_.status_code    = parser_->get_status_code();
  pending_resp_.status_message = http_status_reason(pending_resp_.status_code);
  pending_resp_.headers        = parser_->get_headers();
  // 流式响应**不攒 body**（常量内存），body 已经在 `set_on_body` 里按块交付。
  if (!stream_active_) pending_resp_.body.clone(body_buf_);

  // 这条连接**还能不能再用**。
  //
  // `parser_->should_keep_alive()` 是 llhttp 按 RFC 9112 §9.6 算出来的：HTTP
  // 版本默认值（1.0 默认关、1.1 默认开）与 `Connection` 的**逗号列表**都在里面。
  // 别退回成 `http_get_header(..., "connection") == "close"` 那种整串比较 ——
  // `Connection: keep-alive, close` 会漏判，而这个判断是**承重**的。
  //
  // 调用方自己 `set_keep_alive(false)` 过也走同一条路：那条偏好已经由 `send()`
  // 兑现成线上的 `connection: close`，对端回不回这个头都一样不该复用。
  if (!keep_alive_ || !parser_->should_keep_alive()) {
    // 交付完就不许再声称"连着"。
    //
    // 此前这里写的是 `keep_alive_ = false` —— 而这个字段**全仓零读取点**，
    // 于是本层继续置着 `HTTP_CLIENT_CONNECTED`：调用方按常规写法"收完响应接着
    // 发第二个请求"，那一发就写进一条对端正要关掉的连接，`write()` 报成功、
    // 响应永远不来，而**异步路径上没有任何超时**（`timeout_ms` 全在 `*_wait`
    // 系列里），只能等到对端 FIN 才拿到错误。清掉 CONNECTED 之后第二个 `send()`
    // 会拿到 `UV_ENOTCONN`，调用方当场知道要重连。
    //
    // `keep_alive_` 本身**不动**：那是调用方的偏好，不是这一次连接的结论。按对端
    // 的说法把它清掉的话，调用方下次用同一个对象 `connect()` 时会莫名其妙地不再
    // 发 `keep-alive`。
    //
    // 只清状态、**不在这里 `tcp_->close()`**：这一段跑在
    // `on_tcp_data → parser_->execute → llhttp` 的栈上，关句柄等于新开一条"从读
    // 回调里拆连接"的路径；而对端既然说了 `close` 就会 FIN，那条收尾已经由
    // `on_tcp_close` 走通（见 `tests/functional/web_http_client_close_func.cpp` 的
    // S2）。socket 由本对象析构时统一关。
    clear_status(HTTP_CLIENT_CONNECTED);
  }

  if (stream_active_) {
    // 暂停中（或本批还有没交付的 body）：`on_end` 推迟到 `resume()` 把
    // pending 交完之后 —— 先说完结再补投 body 是错的顺序。
    if (stream_paused_ || !stream_pending_.empty()) {
      stream_complete_pending_ = true;
      return;
    }
    finish_stream(0);
    return;
  }

#if UVCPP_ZLIB_ENABLE
  decompress_response_body(pending_resp_);
#endif

  if (user_cb_) {
    auto cb = std::move(user_cb_);
    user_cb_ = nullptr;
    cb(pending_resp_, 0);
  }
}

#if UVCPP_ZLIB_ENABLE
// ---------------------------------------------------------------------------
// 压缩：请求侧补 accept-encoding / 响应侧就地解压（三条交付路径共用）
// ---------------------------------------------------------------------------

void uvcpp_http_client::add_accept_encoding(uvcpp_http_request& req) const {
  // 调用方自己设过 `accept-encoding` 就不覆盖 —— 他的偏好（比如只收 deflate
  // 或干脆不收）优先于这个开关。
  if (compress_enabled_ && !req.has_header("accept-encoding")) {
    // 只有编了 brotli 的构建才宣告 `br` —— 否则会出现"协商了 br 却解不开"，
    // 调用方拿到的是一段压缩字节（#47）。
#if UVCPP_BROTLI_ENABLE
    req.set_header("accept-encoding", "gzip, deflate, br");
#else
    req.set_header("accept-encoding", "gzip, deflate");
#endif
  }
}

void uvcpp_http_client::decompress_response_body(uvcpp_http_response& resp) {
  if (!compress_enabled_) return;

  std::string ce = http_get_header(resp.headers, "content-encoding");
  if (ce.empty()) return;

  // 大小写不敏感（`Content-Encoding: GZIP` 是合法的），所以先整串折小写再比。
  http_compress_method enc = http_compress_method::NONE;
  {
    std::string cel = ce;
    for (auto& c : cel)
      c = static_cast<char>(http_lower_ascii(static_cast<unsigned char>(c)));
    if (cel == "gzip" || cel == "x-gzip")
      enc = http_compress_method::GZIP;
    else if (cel == "deflate" || cel == "x-deflate")
      enc = http_compress_method::DEFLATE;
#if UVCPP_BROTLI_ENABLE
    else if (cel == "br")
      enc = http_compress_method::BROTLI;
#endif
    // 认不出的编码（没编 brotli 时的 `br`、`zstd`…）**原样留着**：宁可把
    // 压缩字节交给调用方，也不要谎报已经解开了。
  }
  if (enc == http_compress_method::NONE) return;

  // 门槛比的是**压缩后**的正文长度（`compress_min_body_` 的文档如此），不是
  // 解开之后的。小响应压完常常更大，解它没有意义。
  if (resp.body.size() < compress_min_body_) return;

  const http_compress_result result =
      http_compress::decompress(resp.body.get_const_data(), resp.body.size());
  // 失败就**什么都不改**：调用方至少还能看到 `content-encoding` 与压缩字节，
  // 而不是一个"看起来是明文、其实是半截流"的 body。
  if (!result.success) return;

  resp.body.clear();
  resp.body.clone(result.data);
  // 两个头都必须摘：留着 `content-length` 会让下一个读它的人拿压缩长度去量
  // 明文，留着 `content-encoding` 则等于对调用方谎报正文还是压缩态。
  resp.remove_header("content-encoding");
  resp.remove_header("content-length");
}
#endif  // UVCPP_ZLIB_ENABLE

// =========================================================================
// Convenience: GET / POST
// =========================================================================

int uvcpp_http_client::get(const std::string& path,
                            std::function<void(const uvcpp_http_response&, int)> cb) {
  return send(uvcpp_http_request::make_get(path), cb);
}

int uvcpp_http_client::get_wait(const std::string& path,
                                 uvcpp_http_response& resp,
                                 int timeout_ms) {
  return send_wait(uvcpp_http_request::make_get(path), resp, timeout_ms);
}

int uvcpp_http_client::post(const std::string& path,
                             const char* body, size_t len,
                             const std::string& content_type,
                             std::function<void(const uvcpp_http_response&, int)> cb) {
  return send(uvcpp_http_request::make_post(path, body, len, content_type), cb);
}

int uvcpp_http_client::post_wait(const std::string& path,
                                  const char* body, size_t len,
                                  const std::string& content_type,
                                  uvcpp_http_response& resp,
                                  int timeout_ms) {
  return send_wait(uvcpp_http_request::make_post(path, body, len, content_type),
                   resp, timeout_ms);
}

// =========================================================================
// Loop / Status
// =========================================================================

int uvcpp_http_client::run(uv_run_mode md) { return loop_->run(md); }
void uvcpp_http_client::stop() { loop_->stop(); }
int uvcpp_http_client::get_status() const { return status_; }

bool uvcpp_http_client::has_status(int flags) const {
  return (status_ & flags) == flags;
}

int uvcpp_http_client::get_last_error() const { return last_error_code_; }
uvcpp_tcp_client* uvcpp_http_client::get_tcp_client() { return tcp_; }
void uvcpp_http_client::set_keep_alive(bool enable) { keep_alive_ = enable; }

void uvcpp_http_client::set_status(int flags) { status_ |= flags; }
void uvcpp_http_client::clear_status(int flags) { status_ &= ~flags; }

// =========================================================================
// SSL / HTTPS support
// =========================================================================

#if UVCPP_OPENSSL_ENABLE

void uvcpp_http_client::set_ssl_context(uvcpp_ssl_context* ctx) {
  ssl_ctx_ = ctx;
  ssl_enabled_ = true;
}

bool uvcpp_http_client::is_ssl_enabled() const { return ssl_enabled_; }

// 设置 socket 阻塞/非阻塞（同步 SSL 路径用）
static void set_socket_blocking(uv_os_sock_t fd, bool blocking) {
#ifdef _WIN32
  u_long mode = blocking ? 0UL : 1UL;
  ioctlsocket(fd, FIONBIO, &mode);
#else
  int flags = fcntl(fd, F_GETFL, 0);
  if (blocking) flags &= ~O_NONBLOCK; else flags |= O_NONBLOCK;
  fcntl(fd, F_SETFL, flags);
#endif
}

// 阻塞 socket 的收发超时。**两个平台都有对应选项**：Windows 是毫秒 DWORD，
// POSIX 是 `struct timeval`。从前这段整块包在 `#ifdef _WIN32` 里，于是
// `timeout_ms` 在 Linux/macOS 上被静默忽略，对端不响应就无限阻塞（uvp#39）。
// 这一项本身是**每次 I/O** 的超时；整次请求的总 deadline 由调用方在每次
// 收发之前按剩余时间收紧它（`sync_recv_until` / `sync_ssl_read_until`，见 #48）。
static void set_socket_timeout(uv_os_sock_t fd, int timeout_ms) {
  if (timeout_ms <= 0) return;
#ifdef _WIN32
  DWORD tv = static_cast<DWORD>(timeout_ms);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
             reinterpret_cast<const char*>(&tv), sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO,
             reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
  struct timeval tv;
  tv.tv_sec  = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

// 阻塞 socket 的一次 recv：> 0 字节数，0 = 对端关闭，< 0 = 负的 libuv 错误码。
// 超时（EAGAIN/EWOULDBLOCK/ETIMEDOUT）必须与 EOF 分开 —— `read_one_message`
// 靠这个区分「半条响应」和「对端走了」。
static int sync_recv(uv_os_sock_t sock, char* buf, size_t len) {
  for (;;) {
#ifdef _WIN32
    const int n = ::recv(sock, buf, static_cast<int>(len), 0);
    if (n > 0) return n;
    if (n == 0) return 0;
    const int e = WSAGetLastError();
    if (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK) return UV_ETIMEDOUT;
    return UV_EIO;
#else
    const ssize_t n = ::recv(sock, buf, len, 0);
    if (n > 0) return static_cast<int>(n);
    if (n == 0) return 0;
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT) {
      return UV_ETIMEDOUT;
    }
    return UV_EIO;
#endif
  }
}

// 同步 SSL 读：与 `sync_recv` 同一个契约。`uvcpp_ssl::read()` 对 WANT_READ 与
// ZERO_RETURN 都返回 0，只能再看 `last_ssl_error()`：阻塞 socket + SO_RCVTIMEO
// 下 WANT_READ 就是"读超时"，ZERO_RETURN 才是对端干净关闭。
#if UVCPP_OPENSSL_ENABLE
static int sync_ssl_read(uvcpp_ssl* ssl, char* buf, size_t len) {
  for (int attempt = 0; attempt < 8; ++attempt) {
    errno = 0;
    const int n = ssl->read(buf, len);
    if (n > 0) return n;
    if (n < 0) return UV_EPROTO;
    const int se = ssl->last_ssl_error();
    if (se == SSL_ERROR_ZERO_RETURN) return 0;  // 对端干净关闭
    if ((se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) &&
        errno == EINTR) {
      continue;  // 被信号打断：重试（有上界）
    }
    if (se == SSL_ERROR_WANT_READ || se == SSL_ERROR_WANT_WRITE) {
      return UV_ETIMEDOUT;  // 阻塞 socket + 读超时
    }
    return 0;  // 没有更细的信息：按 EOF 处理，与旧行为一致
  }
  return UV_ETIMEDOUT;
}
#endif

// 同步路径的**总** deadline（#48）：`SO_RCVTIMEO`/`SO_SNDTIMEO` 只约束单次
// I/O，对端每隔略小于超时的时间发一个字节就能把请求无限拖长。每次 I/O 之前
// 都把 socket 超时设成"剩余时间"，到点统一返回 `UV_ETIMEDOUT`。
static long long deadline_remain_ms(
    const std::chrono::steady_clock::time_point& deadline) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             deadline - std::chrono::steady_clock::now())
      .count();
}

static int sync_recv_until(uv_os_sock_t sock, char* buf, size_t len,
                           const std::chrono::steady_clock::time_point& deadline) {
  const long long remain = deadline_remain_ms(deadline);
  if (remain <= 0) return UV_ETIMEDOUT;
  set_socket_timeout(sock, static_cast<int>(remain));
  return sync_recv(sock, buf, len);
}

#if UVCPP_OPENSSL_ENABLE
static int sync_ssl_read_until(
    uvcpp_ssl* ssl, uv_os_sock_t sock, char* buf, size_t len,
    const std::chrono::steady_clock::time_point& deadline) {
  const long long remain = deadline_remain_ms(deadline);
  if (remain <= 0) return UV_ETIMEDOUT;
  set_socket_timeout(sock, static_cast<int>(remain));
  return sync_ssl_read(ssl, buf, len);
}
#endif

// 解析 HTTP 响应头，小写化后查找指定 header 的值（返回空串表示不存在）
static std::string get_header_value(const std::string& head,
                                    const std::string& name) {
  std::string lower;
  lower.resize(head.size());
  std::transform(head.begin(), head.end(), lower.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(http_lower_ascii(c));
                 });
  std::string needle = name + ":";
  size_t pos = lower.find(needle);
  if (pos == std::string::npos) return "";
  size_t lineEnd = lower.find("\r\n", pos);
  size_t valStart = pos + needle.size();
  size_t valEnd = (lineEnd == std::string::npos) ? lower.size() : lineEnd;
  std::string val = head.substr(valStart, valEnd - valStart);
  // 去除首尾空白
  size_t b = val.find_first_not_of(" \t");
  size_t e = val.find_last_not_of(" \t");
  if (b == std::string::npos) return "";
  return val.substr(b, e - b + 1);
}

// 把响应头块（不含空行的部分）解析进 uvcpp_http_response：
// 状态行 + 逐行 header。阻塞式收发路径（send_wait_plain / send_wait_ssl）
// 读的是裸字节，必须自己把 header 落进 resp —— 否则调用方
// `resp.get_header(...)` 永远是空串，而**异步路径**（on_response_complete）
// 用的是 `parser_->get_headers()`，两条路径的可见性天差地别。
//
// 这个差异一直存在，只是没被看见：`uvcpp_http_client::send_wait` 在
// `UVCPP_OPENSSL_ENABLE` 构建里**总是**走阻塞路径，所以凡是断言响应头的用例
// （content-encoding / allow / server / content-length / etag …）都只在
// 不开 OpenSSL 的构建里绿 —— 那正是 build-webapp 54/54 而 build-ssl 一批
// 失败的真正原因，与压缩本身无关。
static void parse_response_head(const std::string& head,
                                uvcpp_http_response& resp) {
  resp.headers.clear();

  std::istringstream iss(head);
  std::string line;
  bool first = true;
  while (std::getline(iss, line)) {
    if (!line.empty() && line[line.size() - 1] == '\r') line.erase(line.size() - 1);
    if (first) {
      first = false;
      // 状态行：HTTP/1.1 200 OK
      size_t s1 = line.find(' ');
      if (s1 != std::string::npos) {
        size_t s2 = line.find(' ', s1 + 1);
        std::string code = line.substr(
            s1 + 1, (s2 == std::string::npos) ? std::string::npos : (s2 - s1 - 1));
        int status = 0;
        try { status = std::stoi(code); } catch (...) { status = 0; }
        if (status > 0) {
          resp.status_code = static_cast<http_status>(status);
          resp.status_message = http_status_reason(resp.status_code);
        }
        if (s2 != std::string::npos) {
          std::string reason = line.substr(s2 + 1);
          if (!reason.empty()) resp.status_message = reason;
        }
      }
      continue;
    }
    size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) continue;
    std::string name = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    size_t b = value.find_first_not_of(" \t");
    size_t e = value.find_last_not_of(" \t");
    value = (b == std::string::npos) ? std::string() : value.substr(b, e - b + 1);
    http_reserve_headers(resp.headers);
    resp.headers.push_back({name, value});
  }
}

// 分块传输编码解码（RFC 7230 §4.1）
static std::string dechunk_body(const std::string& raw) {
  std::string out;
  size_t pos = 0;
  while (pos < raw.size()) {
    // 读 chunk 大小行（十六进制，可带扩展），以 CRLF 结束
    size_t crlf = raw.find("\r\n", pos);
    if (crlf == std::string::npos) break;
    std::string sizeStr = raw.substr(pos, crlf - pos);
    size_t semi = sizeStr.find(';');
    if (semi != std::string::npos) sizeStr = sizeStr.substr(0, semi);
    unsigned long chunkSize = std::strtoul(sizeStr.c_str(), nullptr, 16);
    pos = crlf + 2;
    if (chunkSize == 0) break;  // 终止 chunk
    if (pos + chunkSize > raw.size()) break;
    out.append(raw, pos, chunkSize);
    pos += chunkSize;
    // 跳过 chunk 数据后的 CRLF
    if (pos + 2 <= raw.size() && raw.compare(pos, 2, "\r\n") == 0) pos += 2;
  }
  return out;
}

// 判断从 pos 开始是不是一段**完整**的 chunked 体（走到终止块 0\r\n\r\n）。
// 用途是"够不够"，不是解码本身 —— 解码仍走 dechunk_body。
static bool chunked_complete(const std::string& s, size_t pos) {
  while (pos < s.size()) {
    size_t crlf = s.find("\r\n", pos);
    if (crlf == std::string::npos) return false;  // 大小行还没收全
    std::string sizeStr = s.substr(pos, crlf - pos);
    size_t semi = sizeStr.find(';');
    if (semi != std::string::npos) sizeStr = sizeStr.substr(0, semi);
    unsigned long chunkSize = std::strtoul(sizeStr.c_str(), nullptr, 16);
    pos = crlf + 2;
    if (chunkSize == 0) return true;                   // 终止块已到
    if (pos + chunkSize + 2 > s.size()) return false;  // 数据 + 尾部 CRLF 未收全
    pos += chunkSize + 2;
  }
  return false;
}

// 从阻塞式 reader 上读满**一条** HTTP 响应报文，切出 head / body。
//
// 为什么必须按分帧规则停下来，而不是"读至 EOF"：
// 阻塞式 `*_wait` 系列原先靠"请求里强塞 `Connection: close` + 读至 EOF"来划分
// 报文边界。这条约定让**开 OpenSSL 的构建与不开的构建行为不同** ——
// 不开时 `send_wait` 走异步路径（正常 keep-alive），开了之后无条件落到这两条
// 阻塞路径，于是"同一个连接连发两个请求"必然第二个读空。测试套件里
// `keepalive_sequential_responses` 就是这么红的，而它在 build-webapp 里一直绿。
//
// 现在改成：头读满 → 看 transfer-encoding / content-length 决定还要读多少 →
// 够了一条报文就返回，多余字节不吞、连接留给下一次请求。两者都没有时才退化
// 为读至 EOF（此时上面的循环已经把数据收完，不会再阻塞）。
static int read_one_message(const std::function<int(char*, size_t)>& rd,
                            std::string& head, std::string& body,
                            bool head_request) {
  // 返回值：0 = 拿到一条完整报文；负的 libuv 错误码 = 读失败/超时/半条报文。
  //
  // 旧实现把 `n <= 0` 一律当 EOF：对端收下请求后不响应、`SO_RCVTIMEO` 到点
  // 返回 EAGAIN 时，这里会把"什么都还没读到"当成成功，调用方拿到一个保留默认
  // `200 OK` 的空响应（uvp#39）。现在读错误与超时原样往上传，只有真正的 EOF
  // （`rd` 返回 0）才是"对端关了"。
  std::string all;
  char buf[8192];

  // 阶段 1：读到头部结束
  size_t hdrEnd = std::string::npos;
  while (true) {
    hdrEnd = all.find("\r\n\r\n");
    if (hdrEnd != std::string::npos) break;
    int n = rd(buf, sizeof(buf));
    if (n < 0) return n;  // 超时 / socket 错误
    if (n == 0) break;    // EOF
    all.append(buf, static_cast<size_t>(n));
  }

  if (hdrEnd == std::string::npos) {
    // 一个字节都没读到，或对端没给完整的头就断了：这是"没有响应"，不是成功。
    // 状态码由调用方复位成 `HTTP_STATUS_NONE`（见 send_wait_* 的入口）。
    head = all;
    body.clear();
    return UV_EOF;
  }

  head = all.substr(0, hdrEnd);

  // HEAD 的响应按 RFC 7231 §4.3.2 **没有 body** —— 不论头里写着什么
  // `Content-Length`（那描述的是对应 GET 的 body）或 `Transfer-Encoding`。
  // 少了这一句，下面 `haveLen` 那一支会一直读到超时：服务端不会发 body，
  // 我们却按头里的长度等它。异步路径的对应物是 `set_request_method()`
  // （它让 llhttp 置 F_SKIPBODY），两条路都得告诉解析器"这条不领 body"。
  if (head_request) {
    body.clear();
    return 0;
  }

  const size_t bodyStart = hdrEnd + 4;

  std::string te = get_header_value(head, "transfer-encoding");
  std::string telower;
  telower.resize(te.size());
  std::transform(te.begin(), te.end(), telower.begin(),
                 [](unsigned char c) {
                   return static_cast<char>(http_lower_ascii(c));
                 });
  const bool chunked = telower.find("chunked") != std::string::npos;

  bool haveLen = false;
  size_t wantLen = 0;
  if (!chunked) {
    std::string cl = get_header_value(head, "content-length");
    if (!cl.empty()) {
      haveLen = true;
      wantLen = static_cast<size_t>(std::strtoul(cl.c_str(), nullptr, 10));
    }
  }

  // 阶段 2：按分帧规则读够 body
  while (true) {
    if (chunked) {
      if (chunked_complete(all, bodyStart)) break;
    } else if (haveLen) {
      if (all.size() - bodyStart >= wantLen) break;
    } else {
      break;  // 无分帧信息：EOF 才是报文边界（阶段 1 已读到 EOF）
    }
    int n = rd(buf, sizeof(buf));
    if (n < 0) return n;  // 超时 / socket 错误
    if (n == 0) break;    // EOF
    all.append(buf, static_cast<size_t>(n));
  }

  // EOF 时如果分帧规则说"还没收够"，这条报文是**截断**的 —— 不能把半条正文
  // 当成功交出去（旧实现会静默截断）。关闭定界（既无长度也无 chunked）的响应
  // 例外：EOF 本来就是它的结束标志。
  if (chunked) {
    if (!chunked_complete(all, bodyStart)) return UV_EOF;
  } else if (haveLen) {
    if (all.size() - bodyStart < wantLen) return UV_EOF;
  }

  std::string raw = all.substr(bodyStart);
  if (chunked) {
    body = dechunk_body(raw);
  } else if (haveLen && wantLen < raw.size()) {
    body = raw.substr(0, wantLen);
  } else {
    body = raw;
  }
  return 0;
}

int uvcpp_http_client::do_ssl_handshake(int fd, int timeout_ms) {
  if (!ssl_ctx_) return -1;
  delete ssl_;
  ssl_ = new uvcpp_ssl(ssl_ctx_, fd);
  // 同步路径：把 socket 设为阻塞模式，简化握手与后续 SSL 读写
  set_socket_blocking(fd, true);

  // 显式钉死 http/1.1，而不是靠"从来没设过 ALPN"。这条路是**阻塞 + 真 fd**，
  // h2 的 TLS 层必须走内存 BIO（`uvcpp_tcp_client` 那条），两者不能混。
  // 写出来之后，将来往 ctx 上加了客户端 ALPN 也不会意外把这条路径带进 h2。
  ssl_->set_alpn_protos({"http/1.1"});
  // SNI 只对**域名**发：RFC 6066 §3 禁止 IP 字面量（判据与异步那条路一致）。
  {
    struct sockaddr_in _sni4;
    struct sockaddr_in6 _sni6;
    if (uv_ip4_addr(host_.c_str(), 0, &_sni4) != 0 &&
        uv_ip6_addr(host_.c_str(), 0, &_sni6) != 0) {
      ssl_->set_server_name(host_.c_str(), host_.size());
    }
  }

  // 主机名校验**必须在这里单独接一次**。这条路是 `*_wait` 系列专用的：它自己
  // `new uvcpp_ssl(ssl_ctx_, fd)`，**根本不经过 `uvcpp_tcp_client::connect()`**，
  // 所以那边钉的主机名到不了这里。漏了这一句，同步 API 上的 `PEER_STRICT` 就退回
  // 成 `PEER` —— 而且不会有任何报错，只是名字不对的对端也能连上。
  // 判据（`host_`）与异步那条路同源：都是 `connect()` / `connect_wait()` 收到的
  // 那个字符串。
  if (ssl_ctx_->verify_mode() == tls_verify_mode::PEER_STRICT) {
    ssl_->set_verify_hostname(host_.c_str(), host_.size());
  }

  // 阻塞 socket + `SO_RCVTIMEO`：`handshake()` 返回 0（WANT_READ/WANT_WRITE）
  // 只有两种来由 —— 超时，或被信号打断（`EINTR`）。后者必须重试：一次无关的
  // 信号不该让握手失败（本机的测试进程里就复现过：`SSL_connect` 13 ms 返回
  // WANT_READ 且 `errno == EINTR`）。重试**有上界**，不会把一次超时放大成多次：
  // 真正超时的那一次 `errno` 是 EAGAIN/EWOULDBLOCK，直接返回。
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (int attempt = 0; attempt < 8; ++attempt) {
    const long long remain = deadline_remain_ms(deadline);
    if (remain <= 0) return UV_ETIMEDOUT;
    set_socket_timeout(static_cast<uv_os_sock_t>(fd),
                       static_cast<int>(remain));
    errno = 0;
    const int rc = ssl_->handshake();
    if (rc == 1) return 1;
    if (rc < 0) return UV_EPROTO;
    if (errno != EINTR) return UV_ETIMEDOUT;
  }
  return UV_ETIMEDOUT;
}

// ---------------------------------------------------------------------------
// 同步 SSL 发送/接收（阻塞式，仅用于 *_wait 系列）
// ---------------------------------------------------------------------------
int uvcpp_http_client::send_wait_ssl(const uvcpp_http_request& req,
                                      uvcpp_http_response& resp,
                                      int timeout_ms) {
#if UVCPP_HTTP3_ENABLE
  // 同 `send_wait_plain`：本函数公开，守卫得自己有一道。h3 那条腿的 TLS 会话
  // 在 **QUIC 自己**的握手里（密钥由 ngtcp2 的 crypto 回调管），`ssl_` 里那份
  // 是 TCP 那条腿的 —— 拿它去阻塞读写，写进去的是它自己那条会话，与 UDP 上
  // 正在跑的 QUIC 连接**毫无关系**。
  if (h3_active_ || http3_enabled_) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif
  if (!ssl_) { set_status(HTTP_CLIENT_ERROR); last_error_code_ = -1; return -1; }

  // 失败时调用方看到的必须是一份"没收到响应"的应答，而不是构造时那个
  // `200 OK`（uvp#39：日志里出现"请求失败，但状态码 200"）。
  resp.status_code    = HTTP_STATUS_NONE;
  resp.status_message = http_status_reason(HTTP_STATUS_NONE);

  uv_os_sock_t sock;
  if (uvcpp_handle::fileno(tcp_->get_tcp(), sock) != 0) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = -1;
    return -1;
  }
  // 两个平台都装收发超时；每次 I/O 之前再按"剩余时间"收紧（总 deadline，#48）。
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  set_socket_timeout(sock, timeout_ms);

  // 构造请求：补 Host；**不再强塞 `Connection: close`** —— 报文边界由分帧规则
  // 划定（见 read_one_message），连接因此可以像异步路径一样复用。
  uvcpp_http_request r = req;
  if (!r.has_header("host")) r.set_header("host", host_);
#if UVCPP_ZLIB_ENABLE
  add_accept_encoding(r);
#endif
  std::string raw = r.to_string();

  // 阻塞式 SSL 写入。0 = WANT_WRITE（阻塞 socket + SO_SNDTIMEO 下就是超时），
  // 不能当成"写完了"静默跳出。
  size_t sent = 0;
  while (sent < raw.size()) {
    const long long remain = deadline_remain_ms(deadline);
    if (remain <= 0) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = UV_ETIMEDOUT;
      return UV_ETIMEDOUT;
    }
    set_socket_timeout(sock, static_cast<int>(remain));
    const int n = ssl_->write(raw.data() + sent, raw.size() - sent);
    if (n < 0) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = UV_EPROTO;
      return UV_EPROTO;
    }
    if (n == 0) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = UV_ETIMEDOUT;
      return UV_ETIMEDOUT;
    }
    sent += static_cast<size_t>(n);
  }

  std::string head, body;
  const int rrc = read_one_message(
      [this, sock, deadline](char* p, size_t n) {
        return sync_ssl_read_until(ssl_, sock, p, n, deadline);
      },
      head, body, req.method == http_method::HTTP_HEAD);
  if (rrc != 0) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = rrc;
    return rrc;
  }

  // 状态行 + 全部 header 落进 resp（两条阻塞路径共用，见 parse_response_head）
  parse_response_head(head, resp);
  resp.body.clear();
  resp.body.clone_data(body.data(), body.size());
#if UVCPP_ZLIB_ENABLE
  decompress_response_body(resp);
#endif
  set_status(HTTP_CLIENT_COMPLETE);
  clear_status(HTTP_CLIENT_ERROR);
  return 0;
}

// ---------------------------------------------------------------------------
// 同步纯 HTTP 发送/接收（阻塞式 socket I/O，按分帧规则划报文边界）
// ---------------------------------------------------------------------------
int uvcpp_http_client::send_wait_plain(const uvcpp_http_request& req,
                                        uvcpp_http_response& resp,
                                        int timeout_ms) {
#if UVCPP_HTTP3_ENABLE
  // 本函数是**公开的**（使用者可以直接调），所以守卫不能只靠 `send_wait()` 那
  // 一道。底下那句 `tcp_->get_tcp()` 在 h3 模式下是一条**从没连过**的 TCP 句柄
  // （句柄建出来了、没 connect），拿它的 fd 去做阻塞收发是"对着一个没人听的
  // 环回端口写"—— 同样是"写成功、响应等不到"。
  if (h3_active_ || http3_enabled_) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif
  uv_os_sock_t sock;
  if (uvcpp_handle::fileno(tcp_->get_tcp(), sock) != 0) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = -1;
    return -1;
  }

  // 阻塞模式 + 两个平台都装收发超时；每次 I/O 之前按"剩余时间"收紧（#48）。
  set_socket_blocking(sock, true);
  const std::chrono::steady_clock::time_point deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  set_socket_timeout(sock, timeout_ms);

  // 失败时交付"没收到响应"，而不是构造时那个 200 OK（同 send_wait_ssl）。
  resp.status_code    = HTTP_STATUS_NONE;
  resp.status_message = http_status_reason(HTTP_STATUS_NONE);

  // 构造请求：补 Host；**不再强塞 `Connection: close`**（理由同 send_wait_ssl）
  uvcpp_http_request r = req;
  if (!r.has_header("host")) r.set_header("host", host_);
#if UVCPP_ZLIB_ENABLE
  add_accept_encoding(r);
#endif
  std::string raw = r.to_string();

  // 阻塞式写入：超时（EAGAIN/EWOULDBLOCK/ETIMEDOUT）与真错误分开报。
  size_t sent = 0;
  while (sent < raw.size()) {
    const long long remain = deadline_remain_ms(deadline);
    if (remain <= 0) {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = UV_ETIMEDOUT;
      return UV_ETIMEDOUT;
    }
    set_socket_timeout(sock, static_cast<int>(remain));
    const int n = static_cast<int>(::send(
        sock, raw.data() + sent, static_cast<int>(raw.size() - sent), 0));
    if (n > 0) { sent += static_cast<size_t>(n); continue; }
    set_status(HTTP_CLIENT_ERROR);
#ifdef _WIN32
    const int e = WSAGetLastError();
    last_error_code_ = (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK)
                           ? UV_ETIMEDOUT
                           : UV_EIO;
#else
    last_error_code_ =
        (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT)
            ? UV_ETIMEDOUT
            : UV_EIO;
#endif
    return last_error_code_;
  }

  std::string head, body;
  const int rrc = read_one_message(
      [sock, deadline](char* p, size_t n) {
        return sync_recv_until(sock, p, n, deadline);
      },
      head, body, req.method == http_method::HTTP_HEAD);
  if (rrc != 0) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = rrc;
    return rrc;
  }

  // 状态行 + 全部 header 落进 resp（两条阻塞路径共用，见 parse_response_head）
  parse_response_head(head, resp);
  resp.body.clear();
  resp.body.clone_data(body.data(), body.size());
#if UVCPP_ZLIB_ENABLE
  decompress_response_body(resp);
#endif
  set_status(HTTP_CLIENT_COMPLETE);
  clear_status(HTTP_CLIENT_ERROR);
  return 0;
}

std::vector<std::vector<unsigned char>>
uvcpp_http_client::peer_cert_chain_der() const {
#if UVCPP_HTTP3_ENABLE
  if (h3_active_) return std::vector<std::vector<unsigned char>>();
#endif
  if (ssl_ != nullptr) return ssl_->peer_cert_chain_der();
  if (tcp_ != nullptr) return tcp_->peer_cert_chain_der();
  return std::vector<std::vector<unsigned char>>();
}

long uvcpp_http_client::peer_verify_result() const {
#if UVCPP_HTTP3_ENABLE
  if (h3_active_) return -1;
#endif
  if (ssl_ != nullptr) return ssl_->peer_verify_result();
  if (tcp_ != nullptr) return tcp_->peer_verify_result();
  return -1;
}

std::string uvcpp_http_client::peer_verify_error() const {
#if UVCPP_HTTP3_ENABLE
  if (h3_active_) return "HTTP/3 (QUIC) peer certificates are not exposed";
#endif
  if (ssl_ != nullptr) return ssl_->peer_verify_error();
  if (tcp_ != nullptr) return tcp_->peer_verify_error();
  return "no TLS session";
}

int uvcpp_http_client::ssl_read(char* buf, size_t len) {
  if (!ssl_) return -1;
  return ssl_->read(buf, len);
}

int uvcpp_http_client::ssl_write(const char* data, size_t len) {
  if (!ssl_) return -1;
  return ssl_->write(data, len);
}

#endif

// =========================================================================
// Compression support
// =========================================================================

#if UVCPP_ZLIB_ENABLE
void uvcpp_http_client::set_compression_enabled(bool enable) {
  compress_enabled_ = enable;
}
bool uvcpp_http_client::is_compression_enabled() const {
  return compress_enabled_;
}

void uvcpp_http_client::set_compression_min_body_size(size_t bytes) {
  compress_min_body_ = bytes;
}

size_t uvcpp_http_client::compression_min_body_size() const {
  return compress_min_body_;
}
#endif

// =========================================================================
// HTTP/2（低层手动那一层）
// =========================================================================

#if UVCPP_NGHTTP2_ENABLE

void uvcpp_http_client::set_http2_enabled(bool on) { http2_enabled_ = on; }

void uvcpp_http_client::set_h2_frame_callback(
    std::function<void(const uvcpp_h2_frame_event&)> cb) {
  h2_frame_cb_ = std::move(cb);
}

bool uvcpp_http_client::http2_enabled() const { return http2_enabled_; }

// `h2_` 还在时问活的那一份，拆了之后答抄下来的那一份 —— 两个时机都得对：
// 连接还开着的时候调用方要能**提前**知道对端在收摊（好把请求挪走），
// 断开之后要能**回头**分辨这次断开是告别还是断线。
bool uvcpp_http_client::peer_goaway_received() const {
  if (h2_ != nullptr) return h2_->session().peer_goaway_received();
  return peer_goaway_;
}

uint32_t uvcpp_http_client::peer_goaway_error_code() const {
  if (h2_ != nullptr) return h2_->session().peer_goaway_error_code();
  return peer_goaway_code_;
}

int32_t uvcpp_http_client::peer_goaway_last_stream_id() const {
  if (h2_ != nullptr) return h2_->session().peer_goaway_last_stream_id();
  return peer_goaway_last_;
}

int uvcpp_http_client::start_h2() {
  h2_ = new uvcpp_h2_connection(tcp_, /*server_side=*/false);

  uvcpp_h2_session::callbacks sc;
  // 与 h1 那条路同一套令牌：h2 的回调也是在 `mem_recv`/`drain` 里**同步**跑进
  // 用户回调的，用户在那里 `delete` 客户端之后，这些闭包和 `h2_` 都还挂在
  // `tcp_` 上（h2 那条析构路会把它们一并交出去）。
  std::weak_ptr<char> tok = alive_token_;
  // 只装收响应要用的三个。`on_request` / `on_request_end` 是服务端侧的槽
  // （`uvcpp_h2_session` 按 `server_side` 分流），客户端会话不会调它们。
  sc.on_body = [this, tok](uvcpp_h2_session& s, uvcpp_h2_stream& st,
                           const char* d, size_t n) {
    if (tok.expired()) return;
    on_h2_body(s, st, d, n);
  };
  // 交付用户的动作**只能**放这里。带 body 的响应里 `on_response` 的
  // `end_stream` 恒为 false，而 DATA 的 END_STREAM 不经过它 —— 装在那边就是
  // "有 body 的响应永远等不到回调"。没有 body 的响应（HEAD、204、304）里
  // HEADERS 自带 END_STREAM，会话会把两个回调背靠背地跑，走这条也一样。
  sc.on_response_end = [this, tok](uvcpp_h2_session& s, uvcpp_h2_stream& st) {
    if (tok.expired()) return;
    on_h2_response_end(s, st);
  };
  sc.on_close = [this, tok](uvcpp_h2_session& s, int32_t id, uint32_t ec) {
    if (tok.expired()) return;
    on_h2_stream_close(s, id, ec);
  };
  // 逐帧观察（#52）：没设就是空，`on_frame_recv` 里那次判断是唯一代价。
  if (h2_frame_cb_) {
    sc.on_frame = [this, tok](const uvcpp_h2_frame_event& ev) {
      if (tok.expired() || !h2_frame_cb_) return;
      h2_frame_cb_(ev);
    };
  }
  // 连接级致命错误由 `uvcpp_h2_connection::start` 包一层转成 `shutdown()`；
  // 连接真的没了会走下面的 `on_disconnect`，这里不需要另做动作。
  sc.on_fatal = [](uvcpp_h2_session&, int) {};

  uvcpp_h2_connection::callbacks cc;
  cc.on_disconnect = [this, tok](uvcpp_h2_connection& c) {
    if (tok.expired()) return;
    on_h2_disconnect(c);
  };

  const int rv = h2_->start(sc, cc);
  if (rv != 0) {
    delete h2_;
    h2_ = nullptr;
    return rv;
  }
  h2_active_ = true;
  return 0;
}

int uvcpp_http_client::send_h2(
    const uvcpp_http_request& req,
    std::function<void(const uvcpp_http_response&, int)> cb) {
  if (h2_ == nullptr) {
    last_error_code_ = UV_ENOTCONN;
    return UV_ENOTCONN;
  }

  // `:authority` 取自 `host` 头，而 h1 那条 `to_string()` 在缺 host 时会自己
  // 补一个（从 URL 里抠，抠不到就写 localhost）。h2 这条没有那层兜底，缺了
  // 就是**空** `:authority`，服务端一律判畸形。我们手上正好有权威来源 ——
  // `connect()` 的 host。
  uvcpp_http_request out = req;
  if (!out.has_header("host")) out.set_header("host", host_);

  const int32_t sid = h2_->session().submit_request(out, req.body.to_string());
  if (sid < 0) {
    last_error_code_ = sid;
    return sid;
  }

  h2_streams_[sid].cb = std::move(cb);

  const int frv = h2_->flush();
  if (frv != 0) {
    // **不在这里把这条流抹掉。** `flush()` 真出错时它内部已经 `shutdown()` 了，
    // 结算会由 `on_h2_disconnect` 带着错误码跑掉；在这里 erase 等于让发起方
    // 永远等不到回调。
    last_error_code_ = frv;
    return frv;
  }
  return 0;
}

void uvcpp_http_client::on_h2_body(uvcpp_h2_session&, uvcpp_h2_stream& st,
                                   const char* data, size_t len) {
  auto it = h2_streams_.find(st.stream_id);
  if (it == h2_streams_.end()) return;
  it->second.body.append_data(data, len);
}

void uvcpp_http_client::on_h2_response_end(uvcpp_h2_session&,
                                           uvcpp_h2_stream& st) {
  auto it = h2_streams_.find(st.stream_id);
  if (it == h2_streams_.end()) return;

  // 先把要交付的东西全部攒齐、把条目摘走，**再**碰用户代码：用户回调里完全
  // 可以把整个 client 析构掉，那之后 `h2_streams_` 与 `st` 都不该再被读到。
  uvcpp_http_response resp;
  resp.version        = uvcpp_http_version::HVER_20;
  // 一条连接上同时有好几条流在飞，回调又是**逐条**的，所以这个身份字段是
  // 调用方唯一的"这条回应的是哪次请求"的凭据（h1 那条路上它恒为 0）。
  resp.stream_id      = st.stream_id;
  resp.status_code    = st.response.status_code;
  resp.status_message = http_status_reason(resp.status_code);
  resp.headers        = st.response.headers;
  resp.body.clone(it->second.body);
  std::function<void(const uvcpp_http_response&, int)> cb =
      std::move(it->second.cb);
  h2_streams_.erase(it);

  set_status(HTTP_CLIENT_COMPLETE);
  clear_status(HTTP_CLIENT_RECEIVING);
  clear_status(HTTP_CLIENT_ERROR);

  if (cb) cb(resp, 0);
}

void uvcpp_http_client::on_h2_stream_close(uvcpp_h2_session& s,
                                           int32_t stream_id,
                                           uint32_t error_code) {
  // 正常收尾的那条流在 `on_h2_response_end` 里已经被摘走了 —— 能在这里找到
  // 条目，就说明它**没有**收尾（RST_STREAM / 协议错误 / 连接断）。
  auto it = h2_streams_.find(stream_id);
  if (it == h2_streams_.end()) return;

  uvcpp_http_response resp;
  resp.version   = uvcpp_http_version::HVER_20;
  resp.stream_id = stream_id;
  // 已经解析出来的那部分照给：对端发过头了就是真的头（状态码、头部都在），
  // 一条字节都没发就是 `HTTP_STATUS_NONE` —— **会话层不会给它一个编出来的 200**
  // （见 `uvcpp_h2_stream::response` 的初始化）。`err != 0` 仍然是主判据，
  // 这个字段只负责别在日志里把"失败了"写成"200 OK"。
  // `find_stream` 在 `on_close` 里还没被 erase。
  if (uvcpp_h2_stream* hs = s.find_stream(stream_id)) {
    resp.status_code    = hs->response.status_code;
    resp.status_message = http_status_reason(resp.status_code);
    resp.headers        = hs->response.headers;
  }

  std::function<void(const uvcpp_http_response&, int)> cb =
      std::move(it->second.cb);
  h2_streams_.erase(it);

  // 三种"不是协议失败"的关闭（RFC 9113 §8.7）：`NO_ERROR` 多半是我们自己在
  // 收摊，`REFUSED_STREAM` 是"这条请求没被处理过"，`CANCEL` 是"对端不要这条流
  // 了"。三者都报 CANCELED，其余错误码才是协议失败。
  //
  // 但三者对调用方的含义**并不一样**，所以还要单独把"能不能重发"带出去：
  // 只有 `REFUSED_STREAM` 是安全的 —— `CANCEL` 不保证对端没处理过，重发就是
  // 重复副作用；`NO_ERROR` 则什么都没说。
  const bool declined = error_code == H2_ERR_NO_ERROR ||
                        error_code == H2_ERR_REFUSED_STREAM ||
                        error_code == H2_ERR_CANCEL;
  const int err    = declined ? UV_ECANCELED : UV_EPROTO;
  resp.retryable   = (error_code == H2_ERR_REFUSED_STREAM);
  last_error_code_ = err;
  if (cb) cb(resp, err);
}

void uvcpp_http_client::on_h2_disconnect(uvcpp_h2_connection&) {
  // 连接没了，先把 h2 这一整套摘干净 —— 下面要跑用户回调，而用户完全可以在
  // 回调里把整个 client 析构掉，那之后一个成员都不能碰。
  //
  // 摘之前先把每条**还在飞**的流的真响应抄一份下来：`h2_` 下面几行就删了，
  // 之后再想问会话"这条流对端回过什么"就没地方问了。抄不到（会话里没有这条流）
  // 就保持 `h2_response_not_received()` —— 那正是"一个响应头都没收到过"。
  //
  // 抄这一份是**必须的**：兜底结算路交付的是"这条流结算时手上有什么"，之前直接
  // 交付默认构造的 `uvcpp_http_response`，就是又替对端编了一个它从没说过的
  // `200 OK`（同批 7 那个病，见 `HTTP_STATUS_NONE`）；`stream_id` 恒为 0 则让
  // 调用方**对不上是哪次请求** —— 一条连接上同时有好几条流在飞时，那是唯一的凭据。
  std::map<int32_t, uvcpp_http_response> inflight;
  for (auto& kv : h2_streams_) {
    uvcpp_http_response r = h2_response_not_received();
    r.stream_id           = kv.first;
    if (uvcpp_h2_stream* hs = h2_->session().find_stream(kv.first)) {
      r.status_code    = hs->response.status_code;
      r.status_message = http_status_reason(r.status_code);
      r.headers        = hs->response.headers;
    }
    // `retryable` 不动：连接是怎么没的、对端处理过没有，这里都不知道，只有
    // `REFUSED_STREAM` 那种对端明说了"没处理过"的才敢标可重试。
    inflight[kv.first] = r;
  }

  // 拆之前先把对端道别与否抄下来 —— 这一句正是"断开之后还查得到"的全部来源。
  peer_goaway_      = h2_->session().peer_goaway_received();
  peer_goaway_code_ = h2_->session().peer_goaway_error_code();
  peer_goaway_last_ = h2_->session().peer_goaway_last_stream_id();

  // `delete h2_` 是**被允许**的：`on_disconnect` 的契约就是"持有者在这里销毁
  // 本对象"，它返回后 `uvcpp_h2_connection` 不再碰自己任何一个成员。
  delete h2_;
  h2_ = nullptr;
  h2_active_ = false;

  // 摘掉 CONNECTED：`send()` 的头一道守卫就是它，于是断开之后的发送拿到的是
  // `UV_ENOTCONN` 而不是"往一条死连接上写明文"。**不置 `HTTP_CLIENT_CLOSED`**
  // —— 那个标志在本类里是"`tcp_` 的句柄已经关完了"，析构靠它决定要不要走关闭
  // 那一套；在这儿置上会让 socket 不关、句柄留在 loop 上，`loop_close()` 就
  // 返回 `UV_EBUSY`。
  clear_status(HTTP_CLIENT_CONNECTED);
  set_status(HTTP_CLIENT_ERROR);
  last_error_code_ = UV_ECANCELED;

  std::map<int32_t, h2_stream_state> pending;
  pending.swap(h2_streams_);

  for (auto& kv : pending) {
    if (!kv.second.cb) continue;
    std::map<int32_t, uvcpp_http_response>::iterator f = inflight.find(kv.first);
    // `inflight` 与 `pending` 是同一份键（都从 `h2_streams_` 来），找不到只可能
    // 是有人改坏了这两段的次序 —— 那就退回"没收到过"，不许退回默认构造的 200。
    const uvcpp_http_response resp =
        (f == inflight.end()) ? h2_response_not_received() : f->second;
    kv.second.cb(resp, UV_ECANCELED);
  }
}

#endif  // UVCPP_NGHTTP2_ENABLE

#if UVCPP_NGHTTP2_ENABLE || UVCPP_HTTP3_ENABLE

// 上面两条腿各自往这一个成员里写：h2 在 TCP 的成功回调里从 `tcp_` 抄，
// h3 在 QUIC 的成功回调里从 `quic_` 抄。读的时候只有这一个口子 —— 调用方
// 不需要知道这次走的是哪条传输。
const std::string& uvcpp_http_client::negotiated_alpn() const {
  return negotiated_alpn_;
}

#endif  // UVCPP_NGHTTP2_ENABLE || UVCPP_HTTP3_ENABLE

#if UVCPP_HTTP3_ENABLE

// =========================================================================
// HTTP/3
// =========================================================================
//
// 这一整段的形状是照着上面 h2 那一段抄的（**故意**）。两条腿的差别全在传输
// （TCP/memory-BIO vs QUIC/UDP），而 web 层这一侧的规矩是同一套：
//   - 回调都跑在别人的栈上，可能**同步**跑进用户的 `send()` 回调；
//   - 用户可以在那个回调里把整个 client 析构掉；
//   - 所以每个回调**先把要交付的东西攒齐、把条目从表里摘走，再碰用户代码**。
// 抄形状、不抄结论：凡是 h2 那段注释解释过"为什么"的地方，这里只写"与 h2
// 那条路同一条理由"，具体来龙去脉去那一处看。

namespace {

/// 这条流结算时**手上有什么就说什么**。
///
/// `status == 0` 就是"一个响应头都没收到过"，于是交付出去的必须是
/// `HTTP_STATUS_NONE`。理由与 `h2_response_not_received()` 逐字相同：一份默认
/// 构造的 `uvcpp_http_response` 是 `200 OK`，那是替对端说了一句它从没说过的话。
///
/// 与 h2 那份的唯一差别是版本号：h3 的响应报 `HVER_30`，不是 `HVER_20`。
/// 报错了不会当场坏掉（这个字段只出现在把消息按 h1 排版的地方），正因如此
/// 才要在这里写对。
uvcpp_http_response h3_response_not_received(int64_t stream_id) {
  uvcpp_http_response r;
  r.version        = uvcpp_http_version::HVER_30;
  r.status_code    = HTTP_STATUS_NONE;
  r.status_message = http_status_reason(HTTP_STATUS_NONE);
  // 流号必须带上：一条连接上同时有好几条流在飞时，它是调用方对号入座的唯一凭据。
  // `int32_t` 是 `uvcpp_http_response` 的既有字段宽（与 h2 共用），而 QUIC 给
  // 客户端发起的双向流号是 0、4、8…… 一条连接上走到 2^31 需要 5 亿次请求，
  // 那之前先撞上的是对端的额度。即便真撞上了，坏的也只是这个身份字段，
  // 不是 `take_completed()` 的交付次数。
  r.stream_id      = static_cast<int32_t>(stream_id);
  return r;
}

/// `h3_response` → 本层的响应对象。**只搬事实**：h3 层没给的东西一个都不编。
uvcpp_http_response h3_to_http_response(const h3_response& in) {
  uvcpp_http_response r = h3_response_not_received(in.stream_id);
  if (in.status != 0) {
    r.status_code    = static_cast<http_status>(in.status);
    r.status_message = http_status_reason(r.status_code);
  }
  r.headers.reserve(in.headers.size());
  for (size_t i = 0; i < in.headers.size(); ++i) {
    http_header h;
    h.name  = in.headers[i].name;
    h.value = in.headers[i].value;
    r.headers.push_back(h);
  }
  r.trailers.reserve(in.trailers.size());
  for (size_t i = 0; i < in.trailers.size(); ++i) {
    http_header h;
    h.name  = in.trailers[i].name;
    h.value = in.trailers[i].value;
    r.trailers.push_back(h);
  }
  if (!in.body.empty()) r.body.append_data(in.body.data(), in.body.size());
  return r;
}

}  // namespace

void uvcpp_http_client::set_http3_enabled(bool on) { http3_enabled_ = on; }

bool uvcpp_http_client::http3_enabled() const { return http3_enabled_; }

bool uvcpp_http_client::peer_h3_goaway_received() const {
  if (h3_ != nullptr) return h3_->peer_goaway_received();
  return h3_peer_goaway_;
}

int64_t uvcpp_http_client::peer_h3_goaway_last_stream_id() const {
  if (h3_ != nullptr) return h3_->peer_goaway_last_stream_id();
  return h3_peer_goaway_id_;
}

int uvcpp_http_client::connect_quic(const char* host, int port,
                                    std::function<void(int)> cb) {
  // QUIC 没有明文模式（ALPN 是 TLS 扩展），所以没设上下文连 ClientHello 都拼不
  // 出来。这里报错，**不是**"悄悄退化回 TCP"：那会把这次请求变成一次明文 h1
  // 请求，而调用方明说了要 h3。
  if (ssl_ctx_ == nullptr) {
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = UV_EINVAL;
    cb(UV_EINVAL);  // 与上面 TCP 那条路一致：早退也交付一次
    return UV_EINVAL;
  }

  if (quic_ == nullptr) quic_ = new uvcpp_quic_client(loop_);
  quic_->set_ssl_context(ssl_ctx_);
  // **不设 ALPN。** `uvcpp_quic_client` 不调 `set_alpn_protos()` 时用的就是
  // `quic_default_alpn()`（`"h3"`），而那份名单**只属于这条 UDP 腿** —— 与
  // `connect()` 里给 TCP 的那份 `{"h2","http/1.1"}` 毫无关系。往 TCP 的
  // ClientHello 里塞 `h3` 是另一个病，见 `set_http3_enabled()` 的说明。

  // 下面这三个早退里，前两个在 `quic_->connect()` **之前**，第三个在它**之后**
  // —— 那一次 QUIC 的握手回调还是会来（`connect()` 返回 0 的契约就是"cb 一定
  // 会被调一次"），而调用方在这三条路上已经拿到失败码了。这个标志就是让那一次
  // 不再重复交付。
  const std::shared_ptr<char> armed = std::make_shared<char>(0);
  const std::weak_ptr<char>   tok   = alive_token_;

  const int rc = quic_->connect(host, port, [this, tok, cb, armed](int status) {
    if (tok.expired() || *armed != 0) return;
    if (status != 0) {
      clear_status(HTTP_CLIENT_CONNECTED);
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = status;
      cb(status);
      return;
    }
    // 与 TCP 那条路同一个次序、同一条理由：ALPN 是握手内谈完的，走到这里已是
    // 终局；`CONNECTED` 置上之后 `send()` 才放行（它的头一道守卫就是这个标志）。
    set_status(HTTP_CLIENT_CONNECTED);
    clear_status(HTTP_CLIENT_ERROR);
    if (uvcpp_quic_connection* c = quic_->connection()) {
      negotiated_alpn_ = c->alpn_selected();
    }
    cb(0);
  });
  if (rc != 0) {
    *armed = 1;
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = rc;
    cb(rc);
    return rc;
  }

  // **h3 层要在这一刻建，不能等 `cb(0)`。** `uvcpp_quic_client::connect()` 的
  // `@warning` 把窗口写死了："回调要在这里装：`connect()` 返回之后、下一次循环
  // 迭代之前"。而 h3 层正是 QUIC 那条连接的回调持有者 —— 等 `cb(0)`（那是**握手
  // 完成**，循环已经转过好几轮）再装，握手期间的 `on_alpn` 早就过去了，三条关键
  // 单向流永远开不出来，表现是 `send()` 一律 `UV_EAGAIN` 而没有任何一处报错。
  const int hrc = start_h3();
  if (hrc != 0) {
    *armed = 1;
    // 这次连接已经作废，把 UDP 那头也收掉 —— 否则它会自己把握手走完，然后
    // 挂着一条谁都不认的连接等空闲超时。`close()` 之后 `on_close` 会跑，而那时
    // h3 层已经删了，两边的存活令牌都会让它静默返回。
    if (quic_ != nullptr) quic_->close();
    clear_status(HTTP_CLIENT_CONNECTED);
    set_status(HTTP_CLIENT_ERROR);
    last_error_code_ = hrc;
    cb(hrc);
    return hrc;
  }
  return 0;
}

int uvcpp_http_client::start_h3() {
  uvcpp_quic_connection* qconn =
      (quic_ != nullptr) ? quic_->connection() : nullptr;
  // 调到这里而端点名下有没连接，只可能是调用次序错了（h3 层必须在 `connect()`
  // 返回之后建）。如实报出来，别去 new 一个指向未来的对象。
  if (qconn == nullptr) return UV_ENOTCONN;

  h3_peer_goaway_    = false;
  h3_peer_goaway_id_ = 0;
  h3_ = new uvcpp_h3_connection(qconn, /*server_side=*/false);

  uvcpp_h3_connection::callbacks hc;
  const std::weak_ptr<char> tok = alive_token_;

  // 一条流收场 → 把队列里攒下的响应交付掉。**这是本层唯一的一处交付时机**
  // （另一处是连接没了时的 `on_h3_disconnect`）：h3 层把"收全了"和"没能收全"
  // 都变成队列里的一格，而两者都在这个回调之前落进去。所以这里不需要"成功
  // 一条、失败一条"分别去哪一格 —— 交给 `take_completed()` 一视同仁地吐。
  hc.on_stream_close = [this, tok](uvcpp_h3_connection&,
                                   const h3_stream_close_info&) {
    if (tok.expired()) return;
    pump_h3_completed();
  };

  // 连接级致命错误。本层收到时 h3 那边**已经在关这条连接了**（那是唯一正确的
  // 动作），所以这里不做事，只把错误码留住 —— `on_h3_disconnect` 一律报
  // `UV_ECANCELED`，而"是我们自己的 nghttp3 出错了"与"对端走了"靠这个字段才分
  // 得开。
  hc.on_error = [this, tok](uvcpp_h3_connection&, int code) {
    if (tok.expired()) return;
    last_error_code_ = code;
  };

  hc.on_goaway = [this, tok](uvcpp_h3_connection&, int64_t id) {
    if (tok.expired()) return;
    h3_peer_goaway_    = true;
    h3_peer_goaway_id_ = id;
  };

  hc.on_disconnect = [this, tok](uvcpp_h3_connection& c) {
    if (tok.expired()) return;
    on_h3_disconnect(c);
  };

  // `on_request` 留空：那是服务端侧的槽（`uvcpp_h3_connection` 按 `server_side`
  // 分流），客户端会话不会调它。

  const int rv = h3_->start(hc);
  if (rv != 0) {
    delete h3_;
    h3_ = nullptr;
    return rv;
  }
  h3_active_ = true;
  return 0;
}

int uvcpp_http_client::send_h3(
    const uvcpp_http_request& req,
    std::function<void(const uvcpp_http_response&, int)> cb) {
  if (h3_ == nullptr) {
    last_error_code_ = UV_ENOTCONN;
    return UV_ENOTCONN;
  }

  // `:authority` 的来源与 h2 那条路**逐字相同**：h1 的 `to_string()` 在缺 host
  // 时会自己补一个（从 URL 里抠，抠不到就写 localhost），h2/h3 这两条没有那层
  // 兜底，缺了就是一个空的权威来源。我们手上正好有权威来源 —— `connect()` 的 host。
  uvcpp_http_request out = req;
  if (!out.has_header("host")) out.set_header("host", host_);

  h3_request h3r;
  h3r.method    = http_method_str(out.method);
  h3r.protocol  = out.protocol;
  h3r.authority = out.get_header("host");
  h3r.path      = out.url.empty() ? std::string("/") : out.url;
  // `scheme` 留空 —— `send_request()` 会把它缺省成 `https`，而那个默认值在 h3
  // 上是**唯一可能**的取值（QUIC 没有明文那一档），不是猜的。
  h3r.headers.reserve(out.headers.size());
  for (size_t i = 0; i < out.headers.size(); ++i) {
    const http_header& h = out.headers[i];
    // `host` 已经进了 `:authority`，再发一遍就是两个权威来源。
    if (http_name_equal(h.name, "host")) continue;
    // 连接专属头（connection / keep-alive / transfer-encoding / upgrade /
    // proxy-connection）在 h3 里是**畸形头**（RFC 9114 §4.2）。它们由**会话层**
    // 剥（`h3_is_connection_specific()`），与 h2 把这一步放在 `submit_request()`
    // 里是同一条分层规矩。这里不重复判 —— 但要知道那条过滤是承重的：h1 的
    // `to_string()` 默认就会加一个 `connection: keep-alive`，而一个为 h1 拼好的
    // 请求被原样交给 h3 是常态，不是异常。
    h3_header nh;
    nh.name  = h.name;
    nh.value = h.value;
    h3r.headers.push_back(nh);
  }
  h3r.body = out.body.to_string();

  const int64_t sid = h3_->send_request(h3r);
  if (sid < 0) {
    last_error_code_ = static_cast<int>(sid);
    return static_cast<int>(sid);
  }
  h3_streams_[sid].cb = std::move(cb);

  // 响应**不可能**在这一刻就到：`send_request()` 只是把字节交给了 QUIC，回包要
  // 等循环转起来。所以这里不 pump —— 与 h2 那条路不一样的地方只有这一点。
  return 0;
}

void uvcpp_http_client::pump_h3_completed() {
  if (h3_ == nullptr) return;
  const std::weak_ptr<char> tok = alive_token_;

  for (;;) {
    // 每一轮都先看令牌：下面那次用户回调完全可能把整个 client 析构掉，那之后
    // `h3_streams_` 一个字节都不能再读。
    if (tok.expired()) return;

    h3_response r;
    if (h3_ == nullptr || !h3_->take_completed(r)) return;

    std::map<int64_t, h3_stream_state>::iterator it =
        h3_streams_.find(r.stream_id);
    // 不是本层发出去的请求（理论上到不了这儿）。**不交付** —— 没有回调可交。
    if (it == h3_streams_.end()) continue;

    // 先把要交付的东西攒齐、把条目摘走，再碰用户代码。
    uvcpp_http_response resp = h3_to_http_response(r);
    // 对端 GOAWAY 之后，`id` 及以上的流它保证不会再处理 —— 和 h2 的
    // `REFUSED_STREAM` 同一个结论：重试安全。
    if (h3_peer_goaway_ && r.stream_id > h3_peer_goaway_id_) {
      resp.retryable = true;
    }
    std::function<void(const uvcpp_http_response&, int)> cb =
        std::move(it->second.cb);
    h3_streams_.erase(it);

    set_status(HTTP_CLIENT_COMPLETE);
    clear_status(HTTP_CLIENT_RECEIVING);
    if (r.error == 0) {
      clear_status(HTTP_CLIENT_ERROR);
    } else {
      set_status(HTTP_CLIENT_ERROR);
      last_error_code_ = r.error;
    }

    if (cb) cb(resp, r.error);
  }
}

void uvcpp_http_client::on_h3_disconnect(uvcpp_h3_connection&) {
  const std::weak_ptr<char> tok = alive_token_;

  // 与 `on_h2_disconnect` 同一条纪律、同一个次序：**先把要交付的东西全部攒齐、
  // 把整个 h3 层摘走，再碰用户代码** —— 用户回调里完全可以把整个 client 析构掉。
  //
  // 攒的时候不去问"每条流对端回过什么"：h3 层在叫我们之前，已经把每一条在飞的
  // 本地请求都结算过一次了（`uvcpp_h3_connection::on_quic_close` 的次序是先
  // 逐条 `complete_response(UV_ECANCELED)`、再 `cbs_.on_disconnect`），所以下面
  // 这一轮 `take_completed()` 是**完整**的，一条都不会漏。
  struct delivery {
    std::function<void(const uvcpp_http_response&, int)> cb;
    uvcpp_http_response resp;
    int                 error = 0;
  };
  std::vector<delivery> done;

  if (h3_ != nullptr) {
    h3_response r;
    while (h3_->take_completed(r)) {
      std::map<int64_t, h3_stream_state>::iterator it =
          h3_streams_.find(r.stream_id);
      if (it == h3_streams_.end()) continue;
      delivery d;
      d.resp  = h3_to_http_response(r);
      d.error = r.error;
      d.cb    = std::move(it->second.cb);
      h3_streams_.erase(it);
      done.push_back(std::move(d));
    }
  }

  // `delete h3_` 是**被允许的**：`on_disconnect` 的契约就是"持有者在这里销毁本
  // 对象"，它返回后 `uvcpp_h3_connection` 不再碰自己任何一个成员（存活令牌已经
  // 置位，见它的析构）。
  delete h3_;
  h3_ = nullptr;
  h3_active_ = false;

  // 队列里按理已经空了（上面那段说了为什么）。真剩下谁也不能让它干等：兜一个
  // `UV_ECANCELED`，且**如实报"一个响应头都没收到过"**（`HTTP_STATUS_NONE`），
  // 绝不退回默认构造的那个 `200 OK`。
  for (std::map<int64_t, h3_stream_state>::iterator it = h3_streams_.begin();
       it != h3_streams_.end(); ++it) {
    if (!it->second.cb) continue;
    delivery d;
    d.resp  = h3_response_not_received(it->first);
    d.error = UV_ECANCELED;
    d.cb    = std::move(it->second.cb);
    done.push_back(std::move(d));
  }
  h3_streams_.clear();

  // 与 h2 那条路同一条理由：摘掉 CONNECTED，`send()` 的头一道守卫就挡住之后的
  // 发送（拿到 `UV_ENOTCONN` 而不是"往一条死连接上写"）；**不置**
  // `HTTP_CLIENT_CLOSED` —— 那个标志在本类里是"`tcp_` 的句柄已经关完了"。
  clear_status(HTTP_CLIENT_CONNECTED);
  set_status(HTTP_CLIENT_ERROR);
  last_error_code_ = UV_ECANCELED;

  for (size_t i = 0; i < done.size(); ++i) {
    if (tok.expired()) return;
    if (done[i].cb) done[i].cb(done[i].resp, done[i].error);
  }
}

#endif  // UVCPP_HTTP3_ENABLE

// =========================================================================
// SOCKS5 代理（放在 h3 那个条件编译块**之外**：h3 没编进来时这套 API 照样在）
// =========================================================================

int uvcpp_http_client::set_socks5_proxy(const std::string& host, int port,
                                         const std::string& username,
                                         const std::string& password) {
  // 校验留给底层，但 h3 这条要在**这里**挡：`set_http3_enabled()` 是 void，
  // 它挡不了；让使用者到 `connect()` 才发现也晚了半天。两个方向都挡
  // （先设代理再开 h3 ⇒ `connect()` 也返回 `UV_ENOTSUP`），**绝不静默直连**。
#if UVCPP_HTTP3_ENABLE
  if (http3_enabled_) {
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif
  if (tcp_ == nullptr) return UV_EINVAL;
  const int rc = tcp_->set_socks5_proxy(host, port, username, password);
  last_error_code_ = rc;
  return rc;
}

void uvcpp_http_client::clear_socks5_proxy() {
  if (tcp_ != nullptr) tcp_->clear_socks5_proxy();
}

bool uvcpp_http_client::socks5_enabled() const {
  return tcp_ != nullptr && tcp_->socks5_enabled();
}

namespace { const std::string kEmptySocks5Error; }

const std::string& uvcpp_http_client::socks5_last_error() const {
  if (tcp_ == nullptr) return kEmptySocks5Error;
  return tcp_->socks5_last_error();
}

bool uvcpp_http_client::socks5_proxy_connect_failed() const {
  return tcp_ != nullptr && tcp_->socks5_proxy_connect_failed();
}

int uvcpp_http_client::set_http_proxy(const std::string& host, int port,
                                      const std::string& username,
                                      const std::string& password) {
#if UVCPP_HTTP3_ENABLE
  if (http3_enabled_) {
    last_error_code_ = UV_ENOTSUP;
    return UV_ENOTSUP;
  }
#endif
  if (tcp_ == nullptr) return UV_EINVAL;
  const int rc = tcp_->set_http_proxy(host, port, username, password);
  last_error_code_ = rc;
  return rc;
}

void uvcpp_http_client::clear_http_proxy() {
  if (tcp_ != nullptr) tcp_->clear_http_proxy();
}

bool uvcpp_http_client::http_proxy_enabled() const {
  return tcp_ != nullptr && tcp_->http_proxy_enabled();
}

namespace { const std::string kEmptyHttpProxyError; }

const std::string& uvcpp_http_client::http_proxy_last_error() const {
  if (tcp_ == nullptr) return kEmptyHttpProxyError;
  return tcp_->http_proxy_last_error();
}

bool uvcpp_http_client::http_proxy_connect_failed() const {
  return tcp_ != nullptr && tcp_->http_proxy_connect_failed();
}

}  // namespace uvcpp

#endif  // UVCPP_WEB_ENABLE

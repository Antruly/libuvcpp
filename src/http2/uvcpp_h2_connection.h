/**
 * @file src/http2/uvcpp_h2_connection.h
 * @brief 把 h2 会话接到一条**已完成 TLS 握手且 ALPN 协商出 h2** 的连接上。
 * @author zhuweiye
 * @version 1.1.0
 *
 * 分工：`uvcpp_h2_session` 只管协议（收字节 / 吐字节），本类管**字节从哪来、
 * 往哪去**，以及"一次只有一个异步写在飞"这条约束的落地。
 */

#ifndef SRC_HTTP2_UVCPP_H2_CONNECTION_H
#define SRC_HTTP2_UVCPP_H2_CONNECTION_H

#include <uvcpp/uvcpp_config.h>

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <uvcpp/uvcpp_buf.h>
#include <uvcpp/uvcpp_define.h>

#include "http2/uvcpp_h2_session.h"

#if UVCPP_NGHTTP2_ENABLE

namespace uvcpp {

class uvcpp_tcp_client;
struct net_read_result;

/**
 * @brief 一条 h2 连接的驱动层。
 *
 * **不拥有** `uvcpp_tcp_client` —— 那是 `uvcpp_tcp_server` 的 close manager 的
 * 责任。本类只在它还在的时候用它；对端断开或客户端被框架释放之前，
 * 持有者必须先把本对象销毁（见 `on_disconnect`）。
 *
 * **线程**：只能在 loop 线程上用。
 */
class UVCPP_API uvcpp_h2_connection {
 public:
  struct callbacks {
    /**
     * @brief 底层连接结束了（对端关、读错、或我们关完了）。
     *
     * 回调返回后**不要**再碰本对象 —— 持有者应当在这里把它销毁。
     */
    std::function<void(uvcpp_h2_connection&)> on_disconnect;
  };

  /**
   * @param client      已经握手完并且 `tls_alpn_selected() == "h2"` 的连接。
   * @param server_side true 建服务端会话。
   */
  uvcpp_h2_connection(uvcpp_tcp_client* client, bool server_side);
  ~uvcpp_h2_connection();

  uvcpp_h2_connection(const uvcpp_h2_connection&)            = delete;
  uvcpp_h2_connection& operator=(const uvcpp_h2_connection&) = delete;

  /**
   * @brief 建会话、提交初始 SETTINGS、起读、把首轮字节发出去。
   *
   * @param h2_cbs   协议层回调（会同步跑用户代码，见 `uvcpp_h2_session` 的重入说明）。
   * @param conn_cbs 连接层回调。
   */
  int start(const uvcpp_h2_session::callbacks& h2_cbs, const callbacks& conn_cbs);

  /**
   * @brief 把一段**已经收到**的字节喂给会话，并把待发字节冲出去。
   *
   * 与"读回调收到数据"那条路（`on_read()` 的 DATA 分支）**逐句同形**，区别只在
   * 字节从哪来：那条是由本层自己装上的读回调递进来的，这一条是**调用方**递进来的。
   *
   * 为什么需要它：一条连接按 h1 登记、起了 h1 的读之后才发现对端发的是 HTTP/2
   * （明文连接的先验知识 h2c，见 `uvcpp_http_server::set_h2c_enabled`），那几段
   * "探测期"已经收下来的字节必须原样补给会话 —— 24 字节前言是 `nghttp2` 自己
   * 要认的，重新读是读不回来的（它们已经从套接字上被取走了）。
   *
   * @param data 字节，**本函数返回后即可释放**（会话在调用期间把要留的拷走）。
   * @param len  字节数。`0` 是空操作，`data` 为 `nullptr` 时**不碰它**。
   * @return 0 成功；会话已经结束（`closed()`）时 `UV_ECANCELED`；否则是
   *         `uvcpp_h2_session::recv()` 的错误码 —— 那种情况下本层已经按
   *         `on_fatal` 的约定收过尾了，调用方不必再做什么。
   *
   * @warning **必须在 `start()` 之后调**（`start()` 才建会话），并且只能在
   *          `client()` 那条循环的线程上。
   */
  int feed(const char* data, size_t len);

  /**
   * @brief 提交一个响应并立刻把待发字节冲出去。
   *
   * 是 `session().submit_response(...)` + `flush()` 的合并 —— 后者忘了调就是
   * "响应提交了但一个字节都没发"这种最难查的静默失败。
   */
  int send_response(int32_t stream_id, const uvcpp_http_response& resp,
                    bool omit_body = false);

  /// `session().submit_status(...)` + `flush()`。
  int send_status(int32_t stream_id, int status, const std::string& body);

  /**
   * @brief 提交流式响应的头部（不结束流）+ `flush()`。
   */
  int send_headers(int32_t stream_id, const uvcpp_http_response& resp);

  /**
   * @brief 提交尾随头（同一条流上的第二个头块，自带 END_STREAM）+ `flush()`。
   *
   * `session().submit_trailer(...)` 的薄包装，契约逐条相同 —— 尤其这一条：
   * **body 还有字节欠着时返 `UV_EBUSY`**，调用方应当把最后一块的 `done` 当信号，
   * 在它里面再发尾随头。这是 gRPC 那条路（`grpc-status` 走尾随头）的最后一环。
   */
  int send_trailers(int32_t stream_id, const http_headers& trailers);

  /**
   * @brief 提交一块流式 body + `flush()`。
   * @param done 这块上线后回调一次，**绝不在本次调用里同步跑**（由写完成路径执行，
   *             语义同 h1 那条路；流被 RST 或断了也一定跑，参数 `UV_ECANCELED`）。
   * @return 只表示"受没受理"（**不是 `flush()` 的 rc**）：0 = 已受理，`done` 必跑
   *         一次；非 0 = 没受理，`done` 不会被调，调用方自己收尾。
   */
  int send_data(int32_t stream_id, const char* data, size_t len,
                bool end_stream, std::function<void(int)> done);

  /**
   * @brief `session().pause_stream(...)` —— **不** `flush()`。
   *
   * 暂停不产生任何字节，冲一次只会把无关的帧顺手发出去、让判据变浑。语义边界
   * （"生效点是下一个进 `on_body` 的字节"、"只管收方向"、幂等、不存在返
   * `UV_EINVAL`）全在 `uvcpp_h2_session::pause_stream()` 的注释里。
   */
  int pause_stream(int32_t stream_id);

  /**
   * @brief `session().resume_stream(...)` + `flush()`。
   *
   * **必须用这个，不要用 `session().resume_stream()`**：后者只把 WINDOW_UPDATE
   * 排进 nghttp2 的出站队列，而应用侧最常见的调用时机（自己的定时器里、下游腾空
   * 之后）**没有任何人会替你冲一次** —— 表现是"对端永远等不到窗口、那条流挂死"，
   * 且不报任何错。两个入口并存是刻意的（会话层不该知道传输层的存在），但那是给
   * "已经在 nghttp2 回调栈里、马上会有人冲"的场景用的。
   *
   * @return 暂停期间的欠额没能还回去时非 0（见会话层同名函数）。未暂停的流返回
   *         `flush()` 的结果（通常是 0）。
   */
  int resume_stream(int32_t stream_id);

  /// 把会话里待发的字节全部写出去。可以重复调用（没东西发就是空操作）。
  ///
  /// **在会话回调里调用是安全的**，只是会被推迟到这一轮 `recv()` 返回之后
  /// （理由见 `uvcpp_h2_session::in_nghttp2()`）—— 排队的字节一个都不会丢，
  /// 不需要调用方自己再补一次。
  int flush();

  /**
   * @brief 只发 GOAWAY，**不关连接** —— 告诉对端"这个连接上不会再接新流了"，
   *        已有的流照跑完。
   *
   * 与 `shutdown()` 的分工：这个是**提前**打招呼的那一半。两者都会把
   * `last_stream_id` 填成本端已处理的最大流号 —— 对端据此能把"我还没处理的
   * 那些"和"已经处理完的那些"分开，前者可以安全重试。
   *
   * 发过一次就不再发第二次（`shutdown()` 之后也不会补发）。**关连接是调用方
   * 的事** —— 本函数只把字节冲出去。
   */
  int begin_goaway();

  /// 主动关：尽量把待发字节（含 GOAWAY）冲出去，再关底层连接。
  void shutdown();

  /// 立刻关，不发任何东西。
  void close_now();

  /**
   * @brief 把还没上线的块的 `done` 全部作废（`UV_ECANCELED`）并**取走**，不跑。
   *
   * 这是"传输层要拆了"这条收尾路的正确顺序：调用方先把 `done` 拿到手，再销毁
   * 本对象，最后在自己的上下文已经拆干净之后逐个跑。**不是**在本函数里跑 ——
   * `done` 跑的是用户代码（框架的流式响应收尾），它完全可能再补一笔写，而那时
   * 调用方的上下文正处在"连接已经没了、表还没摘"的中间态，那笔写会挂到错误的
   * 通路上去。
   *
   * `done` 一律以 `UV_ECANCELED` 为参数（连接没了，这些块这辈子发不出去）。
   * 结果**追加**到 @p out，所以传进来的既有内容会保留。
   */
  void take_cancelled_dones(std::vector<std::function<void()>>& out);

  uvcpp_h2_session& session() { return *session_; }
  uvcpp_tcp_client* client() const { return client_; }

  /**
   * @brief 存活令牌：本对象析构之后过期（`lock()` 出来是空，或指向 1）。
   *
   * 给**不拥有本对象**、却持有 `uvcpp_h2_connection*` 的外层会话用 ——
   * `uvcpp_h2_ws_connection`（RFC 8441）就是这一类：它会在析构时回头摘流上的
   * 落点，而"连接比它先没"是完全合法的时序（应用把连接销毁了，会话还没轮到）。
   * 判据只能来自连接自己，所以把内部那枚令牌摊出来：
   *
   * @code
   *   std::shared_ptr<const char> life = h2.life_token().lock();
   *   if (life && *life == 0) { 可以安全地碰 h2 }
   * @endcode
   *
   * 与 `uvcpp_h3_connection::life_token()` 同形。
   */
  std::weak_ptr<const char> life_token() {
    return std::weak_ptr<const char>(alive_token());
  }

  /// 底层连接已经结束。
  bool closed() const { return closed_; }
  /// 正在关（等最后一笔写出去）。
  bool closing() const { return closing_; }

  /// 输入字节数 / 输出字节数，供测试与诊断用。
  size_t bytes_in() const { return bytes_in_; }
  size_t bytes_out() const { return bytes_out_; }

  /**
   * @brief 某条流还没交给 nghttp2 的待发队列字节数。
   *
   * 与 `submit_data()` 判 `max_out_stream_bytes()` 上界用的是同一个数：
   * 调用方在写之前就能看到这条流的待发量，用来做背压 / 通道份额，不必等
   * `UV_ENOBUFS`。流不存在或会话不在时返回 0。
   */
  size_t stream_pending_bytes(int32_t stream_id) const;

 private:
  void on_read(uvcpp_tcp_client& c, const net_read_result& r);
  void on_write_done(int status);
  void finish_close();
  void notify_disconnect();

  /**
   * @brief 在把字节交给 nghttp2 **之前**观察帧头（最小原始层，不消费字节）。
   *
   * nghttp2 会在 `on_frame_recv` 之前丢掉已关闭流上的 DATA/HEADERS，探针只能
   * 等到超时；因此这里只做两件事：记住关闭的流号，并对这些帧补一个
   * `RST_STREAM(STREAM_CLOSED)`。原始字节仍原样交给会话。
   */
  void sniff_raw_frames(const char* data, size_t len);
  void queue_raw_rst(int32_t stream_id, uint32_t error_code);
  void queue_raw_goaway(uint32_t error_code);
  /// 对端 GOAWAY 之后 nghttp2 不再处理入站 PING，ACK 由原始层补发。
  void queue_raw_ping_ack(const unsigned char* opaque);

  /**
   * @brief 跑掉会话里已经可以结算的 `done`。
   *
   * **只在没有写在飞的时候调**：有写在飞时有另一条路径（写完成）会来跑，
   * 两边都跑就变成同一块结算两次 —— 而"第一次结算"完全可能已经把整条流式
   * 响应收尾、把上下文销毁掉。
   */
  void run_completed();

  // 与 `uvcpp_tcp_client` 同一套存活令牌纪律（理由见那里 `alive_token_` 的注释）：
  // 异步写完成回调是 libuv **稍后**送进来的，而本对象可能在那之前就没了。
  std::shared_ptr<char> alive_token();
  static bool           token_alive(const std::shared_ptr<char>& token);

  uvcpp_tcp_client*                  client_ = nullptr;
  /// 本连接是否服务端：只有服务端收到的 HEADERS 才是对端新开的流。
  bool                               server_side_ = false;
  std::shared_ptr<uvcpp_h2_session>  session_;
  callbacks                          cbs_;

  bool   closed_        = false;
  bool   closing_       = false;
  bool   notified_      = false;
  bool   writing_       = false;
  /// 写完成之后还要不要关底层连接（`shutdown()` 的最后一段）。
  bool   close_after_flush_ = false;
  /// 已经发过 GOAWAY。
  bool   goaway_sent_   = false;
  /// 正在跑 `done`。用户代码可以再回调进 `send_data`，那会绕回 `run_completed()` ——
  /// 没有这个闸就是同一批 `done` 被重入地再跑一轮。
  bool   in_dones_      = false;

  /// 已经关闭的流号（由 `on_close` 回调记录）；原始层只用它判 closed 帧。
  std::set<int32_t> closed_streams_;
  /// 已经见过的流号（HEADERS 首次出现），用于识别递减的流号。
  std::set<int32_t> seen_streams_;
  int32_t           highest_stream_id_ = 0;
  /// 已经补过 RST 的流号，避免同一关流收到多帧时刷屏。
  std::set<int32_t> raw_rst_sent_;
  /// 跨读边界的帧头/未完整帧；只在原始观察层用，最多缓存一个受限窗口。
  std::string raw_frame_buf_;
  /// 原始层看到的每流 WINDOW_UPDATE 增量和（判断 2^31-1 溢出用）。
  std::map<int32_t, uint64_t> raw_window_increase_;
  /// 原始层判定的“立即关闭”：格式非法的 PING 走这条路。
  bool raw_abort_ = false;
  /// 原始层看到过对端 GOAWAY；之后的 PING 需要由原始层补 ACK。
  bool peer_goaway_seen_ = false;

  std::string  out_;
  /// 上一批帧有多少字节 —— 只当 `out_` 的 `reserve` 提示用，不参与任何语义。
  size_t       out_hint_  = 0;
  uvcpp_buf*   write_buf_ = nullptr;
  size_t       bytes_in_  = 0;
  size_t       bytes_out_ = 0;

  std::shared_ptr<char> alive_token_;
};

}  // namespace uvcpp

#endif  // UVCPP_NGHTTP2_ENABLE

#endif  // SRC_HTTP2_UVCPP_H2_CONNECTION_H

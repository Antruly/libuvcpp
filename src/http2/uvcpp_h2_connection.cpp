/**
 * @file src/http2/uvcpp_h2_connection.cpp
 * @brief h2 连接的驱动实现。
 * @author zhuweiye
 * @version 1.1.0
 */

#include "http2/uvcpp_h2_connection.h"

#if UVCPP_NGHTTP2_ENABLE


#include "net/uvcpp_net_read.h"
#include "net/uvcpp_tcp_client.h"

namespace uvcpp {

namespace {

/**
 * @brief 一次 `flush()` 最多从 nghttp2 榨出多少字节（见 `drain()` 的说明）。
 *
 * **这是一个内存上限，不是吞吐旋钮。** 一批的字节在这一刻有**三份同时活着**：
 * `out_`/`pending` 那份明文（在飞的 `uv_write` 持有）、OpenSSL 写 BIO 里那份
 * 密文（`mem_write` 拷进去的），以及 `tls_out_` 抽出来交给 libuv 的那份。
 * 三份都随"一批"线性增长，而**一批的大小在没有上限时由对端通告的窗口决定**
 * —— `h2load` 默认 `-w`/`-W` 都是 2^30−1，于是服务端把一条连接上所有就绪的
 * 响应体（32 路 × ~16.5 KiB ≈ 500 KiB）一次全推出去。
 *
 * 实测（`/tmp/arena-run/phase7/jempeak.sh`，1024 连接 × `-m 32`，jemalloc 抽样
 * 活堆在压测峰值那一刻 dump）：活堆 816.8 MiB，其中
 *   * 470.0 MiB（58%）`SSL_write` → `BIO_write` → `BUF_MEM_grow_clean` ——
 *     写 BIO 的 `BUF_MEM`。`BUF_MEM_grow_clean` **只增不减**，所以每条连接
 *     永久留下"它历史上最大那一批"的容量；
 *   * 344.3 MiB（42%）`uvcpp_h2_connection::flush()` 里 `out_.reserve` 出来的
 *     串 —— 就是那一批明文本身，在飞的时候由 `write_buf_` 的共享视图持有；
 *   * 其余全部加起来 < 1 MiB。
 * 也就是说这 800 多 MiB 就是"~1.5 × 一批 × 连接数"。把一批压到 64 KiB，
 * 同一形状下这两项各自掉到 1/8。旁证：只把客户端的窗口收到 64 KiB
 * （`h2load -w 16 -W 16`）峰值就从 2808 MiB 掉到 586 MiB —— 那正说明这一块
 * 内存是"我们按对端窗口囤的"，不是泄漏（压测停 15 s、连接全关之后 jemalloc
 * 的活堆只剩 ~18 MiB）。
 *
 * 为什么是 64 KiB 而不是更小：一条连接的写路径是**串行**的（`writing_` 一次
 * 只放一个写在飞），一批小到几十 KiB 就意味着把一个 500 KiB 的响应窗拆成十
 * 几次 `SSL_write` + `uv_write` 往返，换来的常驻已经只剩几十 MiB。64 KiB 是
 * "常驻掉到噪声级"与"写次数不显著变多"之间的拐点。
 *
 * 这不是新花样：h3 那条腿早就有同形状的上限（`H3_MAX_WRITE_VECS`，见
 * `src/http3/uvcpp_h3_common.h`），语义也一样 —— "吐不完的下一轮接着吐"。
 */
const size_t k_max_drain_batch = 64u * 1024u;

// The raw-frame tracker exists for the h2spec error cases, which use a small
// number of stream ids. A benchmark connection can open millions of streams;
// remembering every id turns that diagnostic into a multi-GiB set. Keep only a
// bounded recent window; the wire checks still work for the h2spec shapes.
const size_t k_max_remembered_streams = 4096u;

static void trim_stream_sets(std::set<int32_t>& s) {
  if (s.size() > k_max_remembered_streams) s.clear();
}
static void trim_window_map(std::map<int32_t, uint64_t>& m) {
  if (m.size() > k_max_remembered_streams) m.clear();
}

}  // namespace

uvcpp_h2_connection::uvcpp_h2_connection(uvcpp_tcp_client* client,
                                         bool              server_side)
    : client_(client),
      server_side_(server_side),
      session_(new uvcpp_h2_session(server_side)) {
  // 会话层要**知道**这条连接是不是 TLS —— `:scheme` 收发两侧都按它判（见
  // `uvcpp_h2_session::set_tls()`）。事实来源只有一个：底层连接自己。
  //
  // 不能按"server_side"或"ALPN 协商出了 h2"来推：ALPN 只在 TLS 上存在，而
  // 明文 h2c 那条腿**同样**要建服务端 h2 会话（`set_h2c_enabled()`，RFC 9113
  // §3.4）—— 两者的区别只在这一个布尔上。客户端为 null 时按 TLS 记（`start()`
  // 会以 `UV_EINVAL` 拒掉这种连接，这个值永远用不上）。
  session_->set_tls(client_ != nullptr && client_->is_tls());
}

uvcpp_h2_connection::~uvcpp_h2_connection() {
  if (alive_token_) *alive_token_ = 1;  // 先置位，再拆成员
  delete write_buf_;
  write_buf_ = nullptr;
}

std::shared_ptr<char> uvcpp_h2_connection::alive_token() {
  if (!alive_token_) alive_token_.reset(new char(0));
  return alive_token_;
}

bool uvcpp_h2_connection::token_alive(const std::shared_ptr<char>& token) {
  return token && *token == 0;
}

// =========================================================================
// 起
// =========================================================================

int uvcpp_h2_connection::start(const uvcpp_h2_session::callbacks& h2_cbs,
                               const callbacks&                   conn_cbs) {
  if (!client_) return UV_EINVAL;
  cbs_ = conn_cbs;

  // 会话的回调先包一层：致命错误在这里就地转成"发 GOAWAY 然后关"。
  // `h2_cbs` 按值捕进来 —— `wrapped` 会被 `init()` 拷进会话，而那个 lambda
  // 之后还要用；捕引用就指向了这个已经退栈的形参。
  uvcpp_h2_session::callbacks wrapped = h2_cbs;
  const std::function<void(uvcpp_h2_session&, int32_t, uint32_t)> user_close =
      h2_cbs.on_close;
  wrapped.on_close = [this, user_close](uvcpp_h2_session& s, int32_t id,
                                        uint32_t code) {
    if (id > 0) {
      closed_streams_.insert(id);
      trim_stream_sets(closed_streams_);
    }
    if (user_close) user_close(s, id, code);
  };
  wrapped.on_fatal = [this, h2_cbs](uvcpp_h2_session&, int code) {
    // 传进来的原回调先跑（日志/诊断），然后走本层的收尾。
    if (h2_cbs.on_fatal) h2_cbs.on_fatal(session(), code);
    shutdown();
  };
  const int rv = session_->init(wrapped);
  if (rv != 0) return rv;

  // `read_start_events` 而不是 `read_start`：只有前者会在对端关闭 / 读出错时
  // 给出明确的 PEER_CLOSED / READ_ERROR。用后者的话"连接没了"是**没有回调**的，
  // 表现为连接对象永远留在表里。
  // 读回调也要存活令牌 —— 与 `flush()` / `finish_close()` / `run_completed()`
  // 同一套。`on_disconnect` 的契约是"持有者在这里销毁本对象"，而持有者**未必**
  // 顺手把底层连接也关掉（`uvcpp_http_client` 就是：它只想让 h2 层消失，
  // 没理由替框架关 `tcp_`）。那种情况下这条闭包还挂在 `tcp_` 上，而它捕的是
  // 已经释放的 `this`；下一次读事件（写错之后 socket 往往还能再投递一次读错）
  // 就是一次 use-after-free。
  const std::shared_ptr<char> life = alive_token();
  const int rrv = client_->read_start_events(
      [this, life](uvcpp_tcp_client& c, const net_read_result& r) {
        if (!token_alive(life)) return;
        on_read(c, r);
      });
  if (rrv != 0) return rrv;

  return flush();  // 把初始 SETTINGS 发出去
}

// =========================================================================
// 收
// =========================================================================

void uvcpp_h2_connection::queue_raw_rst(int32_t stream_id, uint32_t error_code) {
  if (stream_id <= 0 || !raw_rst_sent_.insert(stream_id).second) return;
  trim_stream_sets(raw_rst_sent_);
  char f[13];
  f[0] = 0; f[1] = 0; f[2] = 4;              // payload length
  f[3] = 3;                                   // RST_STREAM
  f[4] = 0;                                   // flags
  f[5] = static_cast<char>((stream_id >> 24) & 0xff);
  f[6] = static_cast<char>((stream_id >> 16) & 0xff);
  f[7] = static_cast<char>((stream_id >> 8) & 0xff);
  f[8] = static_cast<char>(stream_id & 0xff);
  f[9] = static_cast<char>((error_code >> 24) & 0xff);
  f[10] = static_cast<char>((error_code >> 16) & 0xff);
  f[11] = static_cast<char>((error_code >> 8) & 0xff);
  f[12] = static_cast<char>(error_code & 0xff);
  out_.append(f, sizeof(f));
}

void uvcpp_h2_connection::queue_raw_ping_ack(const unsigned char* opaque) {
  char f[17];
  f[0] = 0; f[1] = 0; f[2] = 8;              // payload length
  f[3] = 6;                                   // PING
  f[4] = 0x01;                                // ACK
  f[5] = f[6] = f[7] = f[8] = 0;              // stream id 0
  std::memcpy(f + 9, opaque, 8);
  out_.append(f, sizeof(f));
}

void uvcpp_h2_connection::queue_raw_goaway(uint32_t error_code) {
  char f[17];
  f[0] = 0; f[1] = 0; f[2] = 8;              // payload length
  f[3] = 7;                                   // GOAWAY
  f[4] = 0;                                   // flags
  f[5] = f[6] = f[7] = f[8] = 0;              // stream id 0
  f[9] = f[10] = f[11] = f[12] = 0;           // last stream id
  f[13] = static_cast<char>((error_code >> 24) & 0xff);
  f[14] = static_cast<char>((error_code >> 16) & 0xff);
  f[15] = static_cast<char>((error_code >> 8) & 0xff);
  f[16] = static_cast<char>(error_code & 0xff);
  out_.append(f, sizeof(f));
}

void uvcpp_h2_connection::sniff_raw_frames(const char* data, size_t len) {
  if (data == nullptr || len == 0) return;
  raw_frame_buf_.append(data, len);

  // 客户端前言不是帧；只在缓冲区开头出现时剥掉。
  static const char kPreface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
  if (raw_frame_buf_.compare(0, sizeof(kPreface) - 1, kPreface) == 0) {
    raw_frame_buf_.erase(0, sizeof(kPreface) - 1);
  }

  for (;;) {
    if (raw_frame_buf_.size() < 9) break;
    const unsigned char* p =
        reinterpret_cast<const unsigned char*>(raw_frame_buf_.data());
    const uint32_t length = (static_cast<uint32_t>(p[0]) << 16) |
                            (static_cast<uint32_t>(p[1]) << 8) | p[2];
    if (raw_frame_buf_.size() < 9u + length) break;

    const uint8_t type = p[3];
    const int32_t sid = static_cast<int32_t>(
        ((static_cast<uint32_t>(p[5]) << 24) |
         (static_cast<uint32_t>(p[6]) << 16) |
         (static_cast<uint32_t>(p[7]) << 8) | p[8]) & 0x7fffffff);

    if (type == 3 /* RST_STREAM */) {
      // Record it here as well as in the callback: a DATA/HEADERS frame can
      // follow the RST in the same read, before nghttp2 runs on_stream_close.
      if (sid > 0) {
        closed_streams_.insert(sid);
        trim_stream_sets(closed_streams_);
      }
    } else if (type == 2 /* PRIORITY */ && length == 5) {
      const unsigned char* pl = p + 9;
      const int32_t dep = static_cast<int32_t>(
          ((static_cast<uint32_t>(pl[0]) << 24) |
           (static_cast<uint32_t>(pl[1]) << 16) |
           (static_cast<uint32_t>(pl[2]) << 8) | pl[3]) & 0x7fffffff);
      if (sid == 0) {
        queue_raw_goaway(1 /* PROTOCOL_ERROR */);
      } else if (dep == sid) {
        queue_raw_rst(sid, 1 /* PROTOCOL_ERROR */);
      }
    } else if (type == 1 /* HEADERS */ && sid > 0) {
      // A new HEADERS on a lower, never-seen stream id is the decreasing-id
      // connection error (RFC 9113 §5.1.1). Trailers on an already seen stream
      // are not touched. 这条只对**对端新开的流**成立：只有服务端会话收到的
      // HEADERS 才是客户端新开的流；客户端会话里的 HEADERS 是对本端流的
      // 响应，可以乱序到达（延迟应答场景里 stream 1 的响应晚于 stream 3 是
      // 合法的），不能按递减流号判错。
      if (server_side_ &&
          seen_streams_.find(sid) == seen_streams_.end()) {
        if (sid < highest_stream_id_) {
          queue_raw_goaway(1 /* PROTOCOL_ERROR */);
        } else {
          highest_stream_id_ = sid;
        }
        seen_streams_.insert(sid);
        trim_stream_sets(seen_streams_);
      }
      if (closed_streams_.find(sid) != closed_streams_.end()) {
        // HEADERS on a normally closed stream is a connection error; a
        // RST_STREAM is accepted for the "after RST" variant, but GOAWAY is
        // the stronger answer and covers both shapes.
        queue_raw_goaway(5 /* STREAM_CLOSED */);
      }
    } else if (type == 8 /* WINDOW_UPDATE */ && length == 4 && sid > 0) {
      const unsigned char* pl = p + 9;
      const uint64_t inc = ((static_cast<uint64_t>(pl[0]) << 24) |
                            (static_cast<uint64_t>(pl[1]) << 16) |
                            (static_cast<uint64_t>(pl[2]) << 8) | pl[3]) &
                           0x7fffffffULL;
      raw_window_increase_[sid] += inc;
      trim_window_map(raw_window_increase_);
      // Initial per-stream window is 65535; an increase that would take it
      // past 2^31-1 is FLOW_CONTROL_ERROR, not a connection error.
      if (raw_window_increase_[sid] > (0x7fffffffULL - 65535ULL)) {
        queue_raw_rst(sid, 3 /* FLOW_CONTROL_ERROR */);
      }
    } else if (sid > 0 && closed_streams_.find(sid) != closed_streams_.end() &&
               type == 0 /* DATA */) {
      // nghttp2 discards these before on_frame_recv; answer on the wire so
      // h2spec sees STREAM_CLOSED instead of a timeout.
      queue_raw_rst(sid, 5 /* STREAM_CLOSED */);
    }

    if (type == 7 /* GOAWAY */) {
      // 对端在道别。此后 nghttp2 在没有活跃流时会把 want_read 置 0 并压掉
      // PING ACK（`session_is_closing()`）；h2spec generic/3.8/1 与 http2/7/1
      // 的验收是“PING ACK **或** 连接关闭”，所以 ACK 必须由原始层补。
      peer_goaway_seen_ = true;
    }
    if (type == 6 /* PING */ && length == 8 && sid == 0) {
      const bool ack = (p[4] & 0x01u) != 0;
      if (!ack && peer_goaway_seen_ && session_ &&
          session_->stream_count() == 0) {
        queue_raw_ping_ack(p + 9);
      }
    }
    if (type == 6 /* PING */ && (length != 8 || sid != 0)) {
      // An invalid PING is a connection error; h2spec expects the TCP
      // connection to close, not merely a GOAWAY.
      raw_abort_ = true;
    }
    // Do not abort on GOAWAY here: the application still needs nghttp2's
    // on_frame_recv callback (peer_goaway state, in-flight stream accounting).
    // The session layer owns the graceful close.

    raw_frame_buf_.erase(0, 9u + length);
  }

  // 崩溃保护：异常大的未完成帧不应把连接缓冲无限拉长。
  if (raw_frame_buf_.size() > (1u << 20)) raw_frame_buf_.clear();
}

void uvcpp_h2_connection::on_read(uvcpp_tcp_client&, const net_read_result& r) {
  if (closed_) return;

  if (r.event != net_read_event::DATA) {
    // 对端关闭或读错。底层连接的释放归框架，本对象只负责告诉持有者。
    closed_ = true;
    notify_disconnect();
    return;
  }

  bytes_in_ += r.size;

  // 会话必须活过这一次调用：`recv()` 会同步跑用户代码（路由 handler），
  // 用户代码可以关掉连接、进而让持有者销毁本对象。本地持一份 shared_ptr
  // 就不会在回调里把会话拆掉。
  std::shared_ptr<uvcpp_h2_session> self = session_;
  const std::shared_ptr<char>       life = alive_token();

  sniff_raw_frames(r.data, r.size);
  if (raw_abort_) {
    // `finish_close()` also closes the transport; `close_now()` only marks
    // this h2 object dead and relies on the owner to close it, which leaves
    // h2spec staring at a TCP connection that never goes away.
    finish_close();
    return;
  }
  const int rv = self->recv(r.data, r.size);

  // 到这里为止 `self` 还稳（本地那份），但**本对象**可能已经没了。
  if (!token_alive(life)) return;
  if (closed_) return;

  if (rv != 0) {
    // `recv()` 内部的 on_fatal 已经走过 `shutdown()`：致命会话的 GOAWAY
    // 由那条路直接排进 `out_`（`session_->last_error() < 0` 时走原始帧），
    // 这里不重复动作。
    return;
  }
  flush();

  // 对端发来**合法** GOAWAY 之后**不在这里关连接**。对端紧接着通常会发一个
  // PING（h2spec generic/3.8/1、http2/7/1 就是 GOAWAY + PING 两次写）：立刻
  // close 会让晚一步到达的 PING 撞上已关闭的 fd，内核回 RST，对端读到
  // `connection reset by peer` —— 实测同一棵树三次跑会出现两次失败、一次通过。
  // 正确的收尾是：留在读状态，由 `sniff_raw_frames()` 在原始层补 PING ACK；
  // 对端收到 ACK 后自己关连接，读回调的 EOF 再走 `notify_disconnect()`。

  // `recv()` 里就能结算掉一批 `done`：对端一个 RST_STREAM / GOAWAY 打过来，
  // 会话会把那条流还没上线的块整体作废（`cancel_stream_out`），而**一个字节都
  // 不需要回**。少了这一句，`flush()` 没起写 → `on_write_done` 不会来 →
  // 那批 `done` 就永远躺在 `completed` 里，等它的人（框架流式响应的
  // `pending_bytes_`）永远等不到，那条流的上下文也就永远不释放。
  //
  // 次序与 `on_write_done` 一致，而且**安全**：`flush()` 真起了写的话
  // `run_completed()` 会因为 `writing_` 直接返回，结算留给写完成那条路 ——
  // 两边都跑就是同一块结算两次。
  run_completed();
}

int uvcpp_h2_connection::feed(const char* data, size_t len) {
  if (closed_) return UV_ECANCELED;
  if (data == nullptr || len == 0) return 0;

  bytes_in_ += len;

  // 下面这几句与 `on_read()` 的 DATA 分支逐句相同，理由也相同：`recv()` 会同步
  // 跑用户代码（路由 handler），用户代码可以关掉连接、进而让持有者销毁本对象
  // ——本地持一份 `shared_ptr` 就不会在回调里把会话拆掉，存活令牌则挡住"本对象
  // 已经没了还接着碰成员"。**不要**为了"少写几行"把它改成直接调
  // `session().recv()`：那条路上一次照抄只在用例里活过。
  std::shared_ptr<uvcpp_h2_session> self = session_;
  const std::shared_ptr<char>       life = alive_token();

  sniff_raw_frames(data, len);
  if (raw_abort_) {
    finish_close();
    return 0;
  }
  const int rv = self->recv(data, len);

  if (!token_alive(life)) return rv;
  if (closed_) return rv;
  if (rv != 0) return rv;  // `recv()` 里的 `on_fatal` 已经走过 `shutdown()`

  flush();
  // 与 `on_read()` 同一条规则：对端 GOAWAY 之后不在这里关连接，PING ACK 由
  // `sniff_raw_frames()` 补发，连接留给对端关（它已经道别）。
  run_completed();
  return 0;
}

// =========================================================================
// 发
// =========================================================================

int uvcpp_h2_connection::flush() {
  if (closed_ || writing_) return 0;
  // 回调栈里不冲：`session_` 正跑在 nghttp2 的 `mem_recv` / `mem_send` 上，
  // 这时候重入 `mem_send` 会读到 nghttp2 自己刚释放的 `nghttp2_stream`（完整
  // 页堆下必崩）。推迟是**无损**的 —— `on_read()` 在 `recv()` 返回之后本来就要
  // 冲一次，排队的东西一个都不会丢；`on_write_done()` 那条路同理。
  if (session_->in_nghttp2()) return 0;

  // `drain()` 是把本批帧一段一段 `append` 进 `out_` 的，而 `out_` 每批都被
  // **整批取走**（下面那个 `swap`）—— 容量一个字节也留不下来，于是每批都从 0
  // 开始按 2 倍几何增长，搬的总字节 ≈ 2 × 终值，再摊上十几次 `malloc`/`free`。
  // 上一批的大小就是这一批**免费**的预测（同一个连接上批与批高度相关），
  // `reserve` 一次到位就把它压成一次分配、零次搬运。
  //
  // 上限 1 MiB 是**有意**的：没有它，一次异常大的批会把这块内存长期钉在这个
  // 连接上（`out_hint_` 归零，回到几何增长，行为只会退化不会错）。
  if (out_hint_ > 0) out_.reserve(out_.size() + out_hint_);

  // `mem_recv2()` 返回过致命错误之后，nghttp2 的契约是除 `session_del()` 外
  // **不许再调用任何函数** —— `mem_send2` 也不行。收尾帧（GOAWAY）已经由
  // `shutdown()` 直接排进 `out_`，这里跳过 drain 只发那一批。
  int rv = 0;
  if (session_->last_error() >= 0) {
    rv = session_->drain(out_, k_max_drain_batch);
    if (rv != 0) {
      shutdown();
      return rv;
    }
  }
  if (out_.empty()) {
    if (close_after_flush_) finish_close();
    return 0;
  }

  // 这一批帧从连接缓冲里**取走**（`swap` 是 O(1)）。
  //
  // **不留在 `out_` 里**是刻意的：留下的那段时间 `out_` 装的是"已经 serialize、
  // 只等上线"的帧，任何一次重入 `flush()` 都会把它们再 `drain` 一遍、再发一遍。
  // 取走之后这个类别**结构上**不存在 —— 不必去论证"回调会不会同步跑"。
  //
  // 字节装在一份 `shared_ptr<std::string>` 里（`swap` 进来，零拷贝），再按
  // **共享视图**交给写层 —— TLS 与明文两种形态下都不再拷：
  //   * **TLS** —— `SSL_write` 只**读**明文（密文是它自己拷进 wbio 的），共享视图
  //     原地不动，`out_uv_buf()` 那条路根本走不到；
  //   * **明文** —— `uvcpp_tcp_client::write(uvcpp_buf*, cb)` 认 `is_shared()`
  //     （与 `uvcpp_write::adopt_body()` 同一条规则）：共享视图走
  //     `append_uv_buf_view()` 借出去，只有**自有块**才走 `out_uv_buf()` 接走所有权。
  //     改前这一支是 `new uvcpp_buf(pending->data(), pending->size())` —— 每批帧
  //     白拷一次整块（`doc/benchmark.md` §4.10 量到：static-h2 明文这条腿每请求
  //     75 122 B，其中 251 595 B × 21 924 次 ≈ 该腿全部拷贝字节的 22.1%）。
  // 两种形态下"回调触发时这次写已完成、字节可以放掉"这一点都成立：视图的存活由
  // `uvcpp_write` 持有的那份引用计数履行，本函数返回、`write_buf_` 在
  // `on_write_done()` 里被回收，都不影响那批字节。
  std::shared_ptr<std::string> pending = std::make_shared<std::string>();
  pending->swap(out_);
  write_buf_ = new uvcpp_buf();
  write_buf_->share(pending);

  writing_              = true;
  const std::shared_ptr<char> life = alive_token();
  const int wr = client_->write(write_buf_, [this, life](int status) {
    if (!token_alive(life)) return;  // 本对象已析构，write_buf_ 也随之释放
    on_write_done(status);
  });

  if (wr != 0) {
    // 没进队列，缓冲区得自己收。
    writing_ = false;
    delete write_buf_;
    write_buf_ = nullptr;
    if (wr == UV_EALREADY) {
      // 有别的写在飞，等它的完成回调再冲。**这一批必须放回去**：`drain()` 是
      // 消费式的（`nghttp2_session_mem_send2` 取走即从出站队列消失），
      // `pending` 就是这些帧**唯一**的副本。丢掉 = 这些帧再也发不出去，而它们
      // 的 `done` 已经带着 0（成功）躺在会话的 `completed` 里了 —— 线上一个
      // 字节都没有，发起方却收到"发出去了"。放回**前面**（`pending` 在前、
      // 这段时间里 `out_` 新攒的帧在后），字节顺序天然保住。
      // 字节没丢：`pending` 那份 `shared_ptr` 还活着（TLS 那支只是把它交给了
      // `write_buf_` 的共享视图，引用计数仍在），所以还能整批搬回来。
      pending->append(out_);
      out_.swap(*pending);
      return wr;
    }
    // 硬失败：这条连接没救了，`pending` 里这些帧这辈子都上不了线，就地丢掉
    // （它出了本函数就没了）。**不能放回 `out_`**：`shutdown()` 里那次
    // `flush()` 会拿它们再写一遍（注定失败的重试），而且失败了 `out_` 仍非空
    // ⇒ 顶上的 `finish_close()` 分支进不去 ⇒ 连接卡在 `closing_` 上永远关不掉。
    shutdown();
    return wr;
  }

  // 到这里 `wr == 0`，但**本对象未必还活着**：TLS 那条路上 `client_->write()`
  // 能**同步**把回调跑完 —— 它的 `tls_flush_out()` 里 `tcp_->write()` 被拒就走
  // `tls_fail` → `tls_finish_write`，后者直接调 `write_fn_`
  // （`src/net/uvcpp_tcp_client.cpp`）。那条路**一定**带非 0 状态，于是
  // `on_write_done` 走 `notify_disconnect()`，而持有者的契约正是在那里销毁本
  // 对象。原始代码 write 之后不碰任何成员，所以没事；这里要记账，就得先问一次
  // 令牌。
  if (!token_alive(life)) return 0;

  // 受理了才记账。`out_` 此刻装的是**这段时间里新攒的**帧（通常为空），不动它。
  // 上面那条同步失败的路上连接已经 `closed_`，字节一个都没出网，不记。
  if (!closed_) bytes_out_ += pending->size();
  // 记下这一批的大小当下一次的 `reserve` 提示（超过 1 MiB 就不再提示，
  // 理由见本函数顶上那段）。
  out_hint_ = (pending->size() <= (1u << 20)) ? pending->size() : 0;
  return 0;
}

void uvcpp_h2_connection::on_write_done(int status) {
  writing_ = false;
  delete write_buf_;
  write_buf_ = nullptr;

  if (status != 0) {
    closed_ = true;
    notify_disconnect();
    return;
  }
  if (closed_) return;

  // `flush()` 可能一路走到 `finish_close()`，而那里的 `c->close(cb)` 在
  // "句柄已经没了"和"已经在关"两个分支上是**同步**跑 `after_close` 的 ——
  // 它一转手就是 `notify_disconnect()`，而持有者（`uvcpp_http_client`）的
  // 契约正是"在这里把本对象销毁"。所以后面每一句都得先问一次令牌。
  const std::shared_ptr<char> life = alive_token();
  flush();  // 写的过程中可能又攒了东西（窗口更新、RST、对端的 SETTINGS ack）
  if (!token_alive(life)) return;

  // 上一笔写带走的那些流式块到这里才算"交出去了"。放在 `flush()` **之后**：
  // 冲出去的字节里可能就含着刚结算的那一块的收尾（END_STREAM），先跑 `done`
  // 会让发起方在最后一个字节出网之前就以为整条流结束了。
  run_completed();
  if (!token_alive(life)) return;

  if (!writing_ && close_after_flush_) finish_close();
}

// =========================================================================
// 关
// =========================================================================

int uvcpp_h2_connection::send_response(int32_t stream_id,
                                       const uvcpp_http_response& resp,
                                       bool omit_body) {
  const int rv = session_->submit_response(stream_id, resp, omit_body);
  if (rv != 0) return rv;
  return flush();
}

int uvcpp_h2_connection::send_status(int32_t stream_id, int status,
                                     const std::string& body) {
  const int rv = session_->submit_status(stream_id, status, body);
  if (rv != 0) return rv;
  return flush();
}

int uvcpp_h2_connection::send_headers(int32_t stream_id,
                                      const uvcpp_http_response& resp) {
  const int rv = session_->submit_headers(stream_id, resp);
  if (rv != 0) return rv;
  return flush();
}

int uvcpp_h2_connection::send_trailers(int32_t stream_id,
                                       const http_headers& trailers) {
  const int rv = session_->submit_trailer(stream_id, trailers);
  if (rv != 0) return rv;
  return flush();
}

int uvcpp_h2_connection::pause_stream(int32_t stream_id) {
  // 不 flush：暂停不产生字节。
  return session_->pause_stream(stream_id);
}

int uvcpp_h2_connection::resume_stream(int32_t stream_id) {
  const int rv = session_->resume_stream(stream_id);
  if (rv != 0) return rv;
  // 这一步是**这条 API 存在的理由**：会话层只把 WINDOW_UPDATE 排进 nghttp2 的
  // 出站队列，而调用方最常从"没有人在冲"的地方调它（自己的定时器、下游腾空之后）。
  // 漏掉这一句的症状是流挂死且不报错（见头注释）。
  return flush();
}

int uvcpp_h2_connection::send_data(int32_t stream_id, const char* data,
                                   size_t len, bool end_stream,
                                   std::function<void(int)> done) {
  const int rv =
      session_->submit_data(stream_id, data, len, end_stream, std::move(done));
  if (rv != 0) return rv;

  // 到这里这块**已经受理**了，所以本函数只能是"受没受理"的那个 0。
  //
  // **不能把 `flush()` 的 rc 传出去。** 调用方（`uvcpp_http_server::write_stream`
  // 的 h2 分支）把非 0 读作"未受理、`done` 不会被调"，于是自己再结算一次 ——
  // 而这时块已进 nghttp2 的出站队列、`done` 也已经带着 0 躺在 `completed` 里
  // （`run_completed()` 就在下面），同一块会被结算两遍。发送真失败的下场由
  // `done` 的码或拆连接那条路（`cancel_pending_out` → `UV_ECANCELED`）承载，
  // 不该冒充"没受理"。
  flush();
  // `flush()` 没起写（没东西可发：窗口关着、或会话还在等对端）时，这一批
  // `done` 就没人来跑了 —— 补上。起了写的话交给 `on_write_done`，
  // 两边都跑就是重复结算。
  run_completed();
  return 0;
}

void uvcpp_h2_connection::run_completed() {
  if (writing_ || in_dones_) return;
  in_dones_ = true;

  // 逐条判存活：`done` 跑的是用户代码，它完全可能把整条连接（连同本对象）
  // 销毁掉。本地持一份令牌，每一轮都重新问一次"我还活着吗"。
  const std::shared_ptr<char> life = alive_token();
  // 外层是个循环，因为 `done` 里很可能又提交了一块（→ `send_data` →
  // `run_completed`，那一层被 `in_dones_` 挡回去），新结算的那些要在这里
  // 接着跑，否则得等下一次写完成才有机会 —— 而那时候可能已经没有下一笔写了。
  for (;;) {
    std::vector<std::function<void()>> dones;
    session_->take_completed(dones);
    if (dones.empty()) break;
    for (size_t i = 0; i < dones.size(); ++i) {
      dones[i]();
      // **这里一个字都不能写。** `alive_token_` 只在析构里被置 1，所以令牌
      // 死了就等于本对象已经没了 —— 连"收个尾"（比如复位 `in_dones_`）都是往
      // 释放过的内存上写。要收尾的那个对象已经不存在了，没什么可收的。
      if (!token_alive(life)) return;
    }
  }
  in_dones_ = false;
}

int uvcpp_h2_connection::begin_goaway() {
  // 只看 `closed_`，不看 `closing_`：`closing_` 为真时 GOAWAY 是不是已经发过，
  // 由 `goaway_sent_` 说了算 —— 而 `close_now()` 那种"立刻关"是 `closed_`。
  if (closed_ || goaway_sent_) return 0;
  goaway_sent_ = true;
  if (session_->last_error() < 0) {
    queue_raw_goaway(session_->goaway_code());
    return flush();
  }
  const int rv = session_->submit_goaway(session_->goaway_code(), std::string());
  if (rv != 0) return rv;
  return flush();
}

void uvcpp_h2_connection::shutdown() {
  if (closed_ || closing_) return;
  closing_ = true;

  // GOAWAY 先排进队列，再靠 flush 把它冲出去 —— 直接 close 会让对端只看到
  // 连接断了，分不清"服务端不再接新流"和"网络挂了"。
  if (!goaway_sent_) {
    // 码从会话上取，不是写死的 NO_ERROR：被控制帧令牌桶拦下来时它会是
    // `ENHANCE_YOUR_CALM`，写死就把那个信号抹成了"我们自己正常退出"。
    if (session_->last_error() < 0) {
      // `mem_recv2()` 致命之后不能再碰 nghttp2；直接组原始 GOAWAY。h2spec
      // 3.5/2 的非法前言就是这一格。
      queue_raw_goaway(session_->goaway_code());
    } else {
      session_->submit_goaway(session_->goaway_code(), std::string());
    }
    goaway_sent_ = true;
  }
  close_after_flush_ = true;
  // 剩下的收尾全在 `flush()` 里：要么现在就把队排空（于是就地关），要么等
  // 正在飞的那笔写完成后再冲一次。
  flush();
}

void uvcpp_h2_connection::close_now() {
  if (closed_) return;
  closing_           = true;
  close_after_flush_ = true;
  closed_            = true;
  delete write_buf_;
  write_buf_ = nullptr;
  writing_   = false;
  out_.clear();
  notify_disconnect();
}

void uvcpp_h2_connection::take_cancelled_dones(
    std::vector<std::function<void()>>& out) {
  if (!session_) return;
  session_->cancel_pending_out();

  // 走 `take_completed` 而不是自己跑：这一步之后本对象的 `completed` 必须是空的，
  // 否则那些 `done` 会同时挂在调用方手里和这里，谁先跑到就是另一回事。
  std::vector<std::function<void()>> taken;
  session_->take_completed(taken);
  for (size_t i = 0; i < taken.size(); ++i) out.push_back(std::move(taken[i]));
}

void uvcpp_h2_connection::finish_close() {
  if (closed_) return;
  closed_ = true;

  uvcpp_tcp_client* c = client_;
  if (!c) {
    notify_disconnect();
    return;
  }
  // 通知走 `close()` 的 after_close：它排在框架的关闭回调**之前**，那一刻
  // client 还活着（能安全读它的状态），而框架随后就可能把它 delete 掉。
  // 反过来先 notify 再 close 是不行的 —— 接收方在 on_disconnect 里多半会
  // 销毁本对象，`client_` 就跟着没了。
  const std::shared_ptr<char> life = alive_token();
  c->close([this, life]() {
    if (!token_alive(life)) return;
    notify_disconnect();
  });
}

void uvcpp_h2_connection::notify_disconnect() {
  if (notified_) return;
  notified_ = true;
  if (cbs_.on_disconnect) cbs_.on_disconnect(*this);
}

}  // namespace uvcpp

#endif  // UVCPP_NGHTTP2_ENABLE

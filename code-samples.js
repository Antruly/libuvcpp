/* Code samples for the landing-page 3D carousel. Keep these small and close
   to the snippets in docs/; each entry links back to its complete guide. */
window.LIBUVCPP_SAMPLES = [
  {
    id: 'loop',
    label: 'Loop',
    file: 'loop.cpp',
    guide: 'lowlevel-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/lowlevel-guide.md',
    code: String.raw`#include <uvcpp.h>
#include <handle/uvcpp_idle.h>

int main() {
  uvcpp::uvcpp_loop loop;          // init() is already done
  uvcpp::uvcpp_idle idle(&loop);

  idle.start([](uvcpp::uvcpp_idle* self) {
    // closing the last active handle lets run() return
    self->close();
  });

  return loop.run();
}`
  },
  {
    id: 'timer',
    label: 'Timer',
    file: 'timer.cpp',
    guide: 'lowlevel-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/lowlevel-guide.md',
    code: String.raw`#include <cstdio>
#include <uvcpp.h>
#include <handle/uvcpp_timer.h>

int main() {
  uvcpp::uvcpp_loop loop;
  uvcpp::uvcpp_timer timer(&loop);

  int ticks = 0;
  timer.start([&ticks](uvcpp::uvcpp_timer* t) {
    std::printf("tick %d\n", ++ticks);
    if (ticks >= 3) {
      t->stop();                  // stop the timer
      t->close();                 // release the handle
    }
  }, 200, 200);

  loop.run();
  loop.loop_close();
  return 0;
}`
  },
  {
    id: 'tcp',
    label: 'TCP',
    file: 'tcp_echo.cpp',
    guide: 'net-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/net-guide.md',
    code: String.raw`#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>

int main() {
  uvcpp::uvcpp_tcp_server server;

  server.set_read_callback(
      [](uvcpp::uvcpp_tcp_client& client,
         const uvcpp::net_read_result& r) {
        if (r.is_data()) {
          client.write(r.data, r.size, [](int) {});
        }
      });

  if (server.bind("0.0.0.0", 8080) != 0) return 1;
  if (server.listen([](uvcpp::uvcpp_tcp_client*) {}, 128) != 0)
    return 1;

  server.run();
  return 0;
}`
  },
  {
    id: 'udp',
    label: 'UDP',
    file: 'udp_recv.cpp',
    guide: 'net-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/net-guide.md#10-udp',
    code: String.raw`#include <cstdio>
#include <uv.h>
#include <net/uvcpp_udp_server.h>

int main() {
  uvcpp::uvcpp_udp_server server;

  if (server.bind("0.0.0.0", 9100) != 0) return 1;

  if (server.recv_start([](uvcpp::uvcpp_buf* buf,
                           const char* ip, int port) {
        // buf / ip / port are valid only during this callback
        if (buf != nullptr) {
          std::printf("from %s:%d, %zu bytes\n",
                      ip, port, buf->size());
        }
      }) != 0) return 1;

  server.run();
  return 0;
}`
  },
  {
    id: 'quic',
    label: 'QUIC',
    file: 'quic_server.cpp',
    guide: 'quic-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/quic-guide.md',
    code: String.raw`#include <quic/uvcpp_quic_server.h>
#include <ssl/uvcpp_ssl_context.h>

int main() {
  uvcpp::uvcpp_ssl_context tls(
      uvcpp::tls_mode::SERVER, uvcpp::tls_version::TLS_1_3);
  if (!tls.is_ready()) return 1;
  if (!tls.generate_self_signed("localhost", 2048)) return 1;

  uvcpp::uvcpp_quic_server server;
  server.set_ssl_context(&tls);
  server.set_alpn_select_protos({"h3"});

  if (server.bind("127.0.0.1", 4433) != 0) return 1;

  // The connection object exists when the first packet arrives.
  if (server.listen([](uvcpp::uvcpp_quic_connection* c) {
        uvcpp::uvcpp_quic_connection::callbacks cbs;
        cbs.on_alpn = [](uvcpp::uvcpp_quic_connection&,
                         const std::string&) {
          // ALPN selected; streams can start here.
        };
        c->set_callbacks(cbs);
      }) != 0) return 1;

  server.run();
  return 0;
}`
  },
  {
    id: 'http',
    label: 'HTTP',
    file: 'hello_server.cpp',
    guide: 'web-http-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/web-http-guide.md',
    code: String.raw`#include <web/uvcpp_http_server.h>
#include <web/uvcpp_http_response.h>
#include <web/uvcpp_http_request.h>
#include <net/uvcpp_tcp_client.h>

int main() {
  uvcpp::uvcpp_http_server server;

  server.get("/hello", [](uvcpp::uvcpp_http_request& req,
                          uvcpp::uvcpp_http_response& resp,
                          uvcpp::uvcpp_tcp_client* client) {
    (void)req;
    (void)client;
    resp = uvcpp::uvcpp_http_response::ok("Hello, C++!", 11);
  });

  server.bind("0.0.0.0", 8080);
  server.listen();
  server.run();
}`
  },
  {
    id: 'ws',
    label: 'WebSocket',
    file: 'ws_echo.cpp',
    guide: 'web-ws-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/web-ws-guide.md',
    code: String.raw`#include <string>
#include <uv.h>
#include <web/uvcpp_ws_connection.h>
#include <web/uvcpp_ws_server.h>

int main() {
  uvcpp::uvcpp_ws_server ws;
  if (ws.bind("0.0.0.0", 9000) != 0) return 1;

  ws.on_connection([](uvcpp::uvcpp_ws_connection* c) {
    c->on_text([c](const std::string& msg) {
      c->send_text(msg.data(), msg.size(), nullptr);
    });
  });

  // bind() does not listen; this second call does.
  if (ws.listen(128) != 0) return 1;
  ws.run(UV_RUN_DEFAULT);
  return 0;
}`
  },
  {
    id: 'socks5',
    label: 'SOCKS5',
    file: 'socks5_server.cpp',
    guide: 'socks5-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/socks5-guide.md',
    code: String.raw`#include <net/uvcpp_socks5_server.h>
#include <cstdio>

int main() {
  uvcpp::uvcpp_socks5_server server;

  // Bind loopback first; the default policy is an open proxy.
  if (server.bind("127.0.0.1", 1080) != 0) {
    std::fprintf(stderr, "%s\n", server.last_error().c_str());
    return 1;
  }

  server.listen([](const uvcpp::uvcpp_socks5_session_info& info) {
    if (info.status != 0) {
      std::fprintf(stderr, "session rejected: %d\n", info.status);
    }
  });

  std::printf("listening on %d\n", server.port());
  return server.run(UV_RUN_DEFAULT);
}`
  },
  {
    id: 'tls',
    label: 'TLS',
    file: 'tls_echo.cpp',
    guide: 'ssl-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/ssl-guide.md',
    code: String.raw`#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>
#include <ssl/uvcpp_ssl_context.h>

int main() {
  uvcpp::uvcpp_ssl_context tls(
      uvcpp::tls_mode::SERVER, uvcpp::tls_version::TLS_1_2);
  if (!tls.is_ready()) return 1;
  if (!tls.generate_self_signed("localhost", 2048)) return 1;

  uvcpp::uvcpp_tcp_server server;
  server.set_ssl_context(&tls);   // must outlive the server

  server.set_read_callback([](uvcpp::uvcpp_tcp_client& c,
                              const uvcpp::net_read_result& r) {
    if (r.is_data()) c.write(r.data, r.size, [](int) {});
  });

  if (server.bind("127.0.0.1", 8443) != 0) return 1;
  if (server.listen([](uvcpp::uvcpp_tcp_client*) {}, 128) != 0)
    return 1;

  server.run();
  return 0;
}`
  },
  {
    id: 'webapp',
    label: 'WebApp',
    file: 'app.cpp',
    guide: 'webapp-guide',
    source: 'https://github.com/Antruly/libuvcpp/blob/master/docs/webapp-guide.md',
    code: String.raw`#include <webapp/uvcpp_web_app.h>
using namespace uvcpp;

int main() {
  uvcpp_web_app app;

  app.set_port(8080)
     .set_max_body_size(8 * 1024 * 1024)
     .use(web_middleware_access_log());

  app.get("/hello", [](uvcpp_web_request& req,
                       uvcpp_web_response& resp,
                       uvcpp_web_next next) {
    resp.json_str("{\"hello\":\"world\"}");
    resp.end();
  });

  app.get("/user/:id", [](uvcpp_web_request& req,
                          uvcpp_web_response& resp,
                          uvcpp_web_next next) {
    const std::string* id = req.param("id");
    resp.text(id ? *id : "");
    resp.end();
  });

  app.start();   // bind + listen on a background loop
  app.join();
  return 0;
}`
  }
];

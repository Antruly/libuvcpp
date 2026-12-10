# API and type index

The guides explain **how** to use the library; this page is the quick map from a
module to its public headers and main types. The header is the source of truth
for the exact signature and default values.

## How to read this page

- **Header** is the public include path under `src/`.
- **Main types** are the types a normal application is expected to touch.
- **Threading** describes where the object must be created and used.
- **Guide** is the concept page with complete examples and ownership rules.

<div class="table-wrap" markdown>

| Module | Public header | Main types | Threading | Guide |
|---|---|---|---|---|
| Loop and handles | `uvcpp/uvcpp_loop.h`, `handle/uvcpp_handle.h` | `uvcpp_loop`, `uvcpp_handle`, `uvcpp_timer`, `uvcpp_async`, `uvcpp_idle`, `uvcpp_signal` | Creating and using a handle belongs to its loop thread. Cross-thread work goes through `uvcpp_async` / `uvcpp_loop::run_in_loop`. | [Event loop](../lowlevel-guide.md) |
| Buffers and memory | `uvcpp/uvcpp_buf.h`, `expand/uvcpp_memory_pool.h` | `uvcpp_buf`, `uvcpp_memory_pool`, `uvcpp_memory_pool_span`, `uvcpp_page_allocator` | A buffer follows the handle that owns it; a pool may be shared according to its documented thread policy. | [Memory pool](../expand-guide.md) |
| TCP / UDP | `net/uvcpp_tcp_server.h`, `net/uvcpp_tcp_client.h`, `net/uvcpp_udp_server.h`, `net/uvcpp_udp_client.h` | `uvcpp_tcp_server`, `uvcpp_tcp_client`, `uvcpp_udp_server`, `uvcpp_udp_client`, `uvcpp_socket_handoff` | Server/client callbacks run on the owning loop. A handed socket must be transferred before its original handle is used again. | [TCP / UDP](../net-guide.md) |
| HTTP | `web/uvcpp_http_server.h`, `web/uvcpp_http_client.h` | `uvcpp_http_server`, `uvcpp_http_client`, `uvcpp_http_request`, `uvcpp_http_response` | The request object is only valid during its callback; copy anything that outlives it. | [HTTP](../web-http-guide.md) |
| WebSocket | `web/uvcpp_ws_connection.h`, `web/uvcpp_ws_server.h` | `uvcpp_ws_connection`, `uvcpp_ws_server`, `uvcpp_ws_parser` | A connection is owned by its loop; close and write calls must be serialized on that loop. | [WebSocket](../web-ws-guide.md) |
| WebApp | `webapp/uvcpp_web_app.h`, `webapp/uvcpp_web_request.h`, `webapp/uvcpp_web_response.h` | `uvcpp_web_app`, `uvcpp_web_request`, `uvcpp_web_response`, `uvcpp_web_router` | Route handlers run on the app loop unless offloaded with `next()`; the request/response objects do not outlive the handler. | [WebApp](../webapp-guide.md) |
| HTTP/2 | `http2/uvcpp_h2_connection.h`, `http2/uvcpp_h2_session.h` | `uvcpp_h2_connection`, `uvcpp_h2_session`, `uvcpp_h2_ws_connection` | One connection owns its streams; stream state is confined to the connection's loop. | [HTTP/2](../http2-guide.md) |
| QUIC | `quic/uvcpp_quic_server.h`, `quic/uvcpp_quic_client.h`, `quic/uvcpp_quic_connection.h` | `uvcpp_quic_server`, `uvcpp_quic_client`, `uvcpp_quic_connection`, `uvcpp_quic_stats` | QUIC callbacks and stream operations run on the owning loop. | [QUIC](../quic-guide.md) |
| HTTP/3 | `http3/uvcpp_h3_connection.h`, `http3/uvcpp_h3_session.h` | `uvcpp_h3_connection`, `uvcpp_h3_session`, `uvcpp_h3_ws_connection` | Same loop-affinity rule as HTTP/2; HTTP/3 requires QUIC and a QUIC-capable OpenSSL. | [HTTP/3](../http3-guide.md) |
| gRPC | `grpc/uvcpp_grpc.h`, `grpc/uvcpp_grpc_server.h` | gRPC frame/status helpers (`grpc_frame_encode`, `grpc_status`, trailers); the transport is `uvcpp_h2_*` | The helpers are pure encoding/decoding; the HTTP/2 server owns the connection and loop affinity. | [gRPC](../grpc-guide.md) |
| Database | `db/uvcpp_db.h`, `db/uvcpp_db_pool.h`, `db/uvcpp_db_async.h` | `uvcpp_db_client`, `uvcpp_db_pool`, `uvcpp_db_async`, `uvcpp_db_result`, `uvcpp_db_value` | Async queries return through the loop; a pool manages connection lifetime and concurrency. | [Database](../db-guide.md) |
| ORM | `orm/uvcpp_orm_model.h`, `orm/uvcpp_orm_repository.h` | `uvcpp_orm_column`, `model_traits<T>`, `uvcpp_orm_select_builder`, `uvcpp_orm_insert_builder`, `uvcpp_orm_update_builder`, `uvcpp_orm_delete_builder` | Model metadata is immutable after registration; repository calls follow the selected sync/async API. | [ORM](../orm-guide.md) |
| MongoDB / Redis | `db/uvcpp_mongo.h`, `redis/uvcpp_redis.h` | `uvcpp_mongo_client`, `uvcpp_redis_client`, `uvcpp_redis_value` | Client operations are asynchronous and complete on the owning loop. | [MongoDB](../mongodb-guide.md) · [Redis](../redis-guide.md) |
| JSON | `json/uvcpp_json.h` (nlohmann), `yyjson/uvcpp_json_doc.h` | `nlohmann::json`, `uvcpp_json_doc`, `uvcpp_json_value`, `uvcpp_json_writer` | JSON values are ordinary values; the yyjson backend is an optional private implementation detail. | [JSON](../json-guide.md) · [Reflection](../json-reflect-guide.md) |
| C ABI | `capi/uvcpp_c.h` | `uvcpp_c_loop`, `uvcpp_c_http_server`, `uvcpp_c_ws_connection` | The C ABI keeps the same loop-thread rule; opaque handles are not safe to share without synchronization. | [C ABI](../capi-guide.md) |

</div>

## Type design rules

These rules apply across modules and are the short version of the longer notes
in each guide:

1. **Loop affinity.** An object created on a loop belongs to that loop. Do not
   call its methods from another thread unless the header explicitly says it is
   thread-safe.
2. **Callback lifetime.** Request, response and connection objects are usually
   borrowed for the duration of a callback. Copy strings or buffers before
   returning; do not retain a raw pointer.
3. **Ownership is explicit.** A server owns accepted connections, a pool owns
   its underlying connections, and a moved buffer/socket no longer belongs to
   the source object.
4. **Errors are values.** Check the result/status returned by the operation.
   A callback firing is not proof that the operation succeeded.
5. **Close is asynchronous.** Closing a handle starts a shutdown sequence; the
   close callback is the point where the object can be released safely.

## Header map

```text
src/
  handle/      loop, timer, async, stream, TCP/UDP handles, process, signal
  net/         TCP/UDP servers and clients, SOCKS5, socket handoff
  web/         HTTP/1.1, WebSocket, static files
  webapp/      application framework, router, middleware, sessions
  http2/       HTTP/2 connection, session and WebSocket bridge
  quic/        QUIC client/server and connection state
  http3/       HTTP/3 connection/session and WebTransport
  grpc/        gRPC server/client
  db/          SQL drivers, pool, async jobs, MongoDB
  orm/         model metadata, repositories, query builder
  redis/       RESP client
  capi/        C ABI headers and handles
  expand/      memory pool and page allocator
```

If a type is not listed here, search the public header first, then the matching
guide under **Documentation**. The header is authoritative for signatures; this
page exists to help you find it quickly.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/assets/logo-horizontal-color-dark.png">
    <img src="./docs/assets/logo-horizontal-color.png" alt="libuvcpp — Modern C++11 wrapper for libuv" width="760" height="292">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-linux-ubuntu.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-linux-ubuntu.yml/badge.svg" alt="CI · Linux · Ubuntu"></a>
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-windows-msvc.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-windows-msvc.yml/badge.svg" alt="CI · Windows · MSVC"></a>
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-mingw64.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-mingw64.yml/badge.svg" alt="CI · Windows · MinGW-w64"></a>
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-macos.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-macos.yml/badge.svg" alt="CI · macOS"></a>
  <a href="./RELEASE.md"><img src="https://img.shields.io/badge/version-1.16.0-blue.svg" alt="version"></a>
  <a href="./LICENSE"><img src="https://img.shields.io/badge/License-MIT-yellow.svg" alt="License: MIT"></a>
</p>

**Version**: `1.16.0` · **Author**: `zhuweiye` · **License**: MIT

<p align="center">
  <strong>English</strong> · <a href="./README.zh.md">中文</a>
</p>

**A modern C++11 wrapper for libuv.** Event-driven I/O with RAII handles, async and sync APIs, and an optional production web stack: HTTP/1.1, HTTP/2, HTTP/3, WebSocket, TLS, databases, Redis and more.

[Quick start](#quick-start) · [Install](#install) · [Features](#features) · [Documentation](#documentation) · [Build options](#cmake-options) · [Releases](https://github.com/Antruly/libuvcpp/releases)

---

## Why libuvcpp

- **libuv power, C++ ergonomics.** Keep the event loop and performance; get RAII lifetimes, `std::function` callbacks and dual async/sync APIs.
- **One stack, from socket to service.** TCP/UDP, TLS, HTTP/1.1, HTTP/2, HTTP/3, WebSocket, routing, middleware, static files and uploads.
- **Production modules when you need them.** SQLite/MySQL/PostgreSQL/ODBC, single-table ORM, Redis, JSON, gRPC, SOAP/WSDL and a C ABI for FFI.
- **Small core, opt-in surface.** Start with the event loop; turn on web, TLS, HTTP/3 or the database layer with one CMake switch.

## What's new in 1.16.0

This minor release makes browser WebTransport usable end to end and folds in the
Oracle backend line completed since 1.15.1. The 1.15 public API stays source
compatible; everything below is additive.

- **WebTransport is advertised in HTTP/3 SETTINGS.** `uvcpp_h3_connection::set_webtransport_max_sessions(n)` emits the advertisement when `n > 0` (default 0 leaves the wire shape byte-for-byte unchanged). draft-ietf-webtrans-http3 section 3.1 forbids a client from sending the extended CONNECT before it sees this setting; without it Chrome fails `new WebTransport()` on `ready` with `ERR_METHOD_NOT_SUPPORTED` (net_error -322) and the server never sees a CONNECT at all.
- **Six codepoints are advertised at once** (draft-02 through draft-17 each renamed the identifier). Unknown settings must be ignored per RFC 9114 section 7.2.4, so extra ones are harmless. The receive side parses the same codepoints into `on_remote_settings` and `peer_webtransport()`.
- **The patch lives on the build-time nghttp3 copy.** nghttp3 1.18 neither parses nor sends these settings (upstream issue #424 declined), so the copy follows upstream's own versioning mechanism (`NGHTTP3_SETTINGS_V5`, `NGHTTP3_PROTO_SETTINGS_V2`) while `NGHTTP3_VERSION` still points at the upstream tag and the public headers and ABI are untouched.
- **Database line:** Oracle OCI backend (loaded at runtime, 11g compatible), cross-backend row streaming, `COPY`/`LOAD DATA` bulk import, transaction savepoints, stored procedures with OUT parameters, rich type mapping, and MySQL `?sslmode=`.
- **Fixes:** a QUIC listener now accepts a zero-length peer SCID (#181), and ODBC connections are writable by default again — `?readonly=1` opts in to a read-only session.

## Quick start

### Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DUVCPP_BUILD_WEB=ON -DUVCPP_BUILD_WEBAPP=ON
cmake --build build --parallel
```

Core is built by default. `UVCPP_BUILD_WEB`, `UVCPP_ENABLE_OPENSSL`, `UVCPP_BUILD_WEBAPP`, HTTP/3 and the database layer are opt-in.

### A minimal HTTP service

```cpp
#include <webapp/uvcpp_web_app.h>
using namespace uvcpp;

int main() {
  uvcpp_web_app app;
  app.set_port(8080);

  app.get("/hello", [](uvcpp_web_request&, uvcpp_web_response& resp,
                       uvcpp_web_next) {
    resp.json_str("{\"hello\":\"world\"}");
    resp.end();
  });

  app.serve_static("/assets", "./public");
  app.start();
  app.join();
}
```

Build it against the installed package, or open [`examples/webapp_demo.cpp`](examples/webapp_demo.cpp) for a fuller application. More runnable programs are in [`examples/`](examples/).

## Features

| Layer | Highlights |
|---|---|
| **Core** | Event loop, handles, requests, timers, signals, processes, filesystem, thread pool and buffers. |
| **Net** | TCP/UDP clients and servers, SOCKS5, QUIC transport. |
| **Web** | HTTP/1.1, HTTP/2, HTTP/3, WebSocket, TLS, static files, gzip/brotli. |
| **Web app** | Router, middleware, request/response, uploads, streaming, logging, multi-loop scaling. |
| **Data** | SQLite, MySQL, PostgreSQL, ODBC, Oracle, **batch execution** (`execute_batch`, one prepare for many rows), **stored procedures with OUT parameters** (`call`, shape limited per backend — see §3.5 of the guide), single-table ORM, Redis, JSON and reflection. |
| **Interop** | C ABI for FFI/C#, gRPC, WSDL and SOAP. |

## Install

### Release packages

The current release is **v1.16.0**. Each zip contains the Release and Debug libraries, public headers, `uvcpp.pc` and the CMake package files.

<!-- downloads:start -->
| Platform | Package |
|---|---|
| Linux x64 | [libuvcpp-1.16.0-linux-x64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-linux-x64.zip) |
| Linux arm64 | [libuvcpp-1.16.0-linux-arm64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-linux-arm64.zip) |
| Windows x64 · MSVC | [libuvcpp-1.16.0-msvc-x64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-x64.zip) |
| Windows arm64 · MSVC | [libuvcpp-1.16.0-msvc-arm64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-arm64.zip) |
| Windows x64 · MinGW | [libuvcpp-1.16.0-mingw-x64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-mingw-x64.zip) |
| Windows arm64 · MinGW | [libuvcpp-1.16.0-mingw-arm64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-mingw-arm64.zip) |
<!-- downloads:end -->

Windows installers: [x64](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-x64-setup.exe) · [arm64](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-arm64-setup.exe). The installer is self-signed, so SmartScreen may warn on first run.

Debian/Ubuntu and Fedora packages are attached to the release as `.deb` / `.rpm`, and the signed package channels are on GitHub Pages. The zips are self-contained; distro packages link the system `libuv` and `zlib`.

<details>
<summary>Package channels</summary>

```sh
# Debian / Ubuntu
sudo install -d -m 0755 /etc/apt/keyrings
curl -fsSL https://antruly.github.io/libuvcpp/apt/key.asc |
  sudo tee /etc/apt/keyrings/libuvcpp.asc >/dev/null
echo "deb [signed-by=/etc/apt/keyrings/libuvcpp.asc] https://antruly.github.io/libuvcpp/apt stable main" |
  sudo tee /etc/apt/sources.list.d/libuvcpp.list
sudo apt update && sudo apt install libuvcpp-dev
```

```sh
# Fedora / RHEL / openSUSE
sudo curl -fsSL -o /etc/yum.repos.d/libuvcpp.repo https://antruly.github.io/libuvcpp/rpm/libuvcpp.repo
sudo dnf install libuvcpp-devel
```
</details>

Every earlier release is on the [Releases page](https://github.com/Antruly/libuvcpp/releases).

## Documentation

The project site is at **<https://antruly.github.io/libuvcpp/>**; every guide lives in [`docs/`](docs/), and the generated developer guide is at **<https://antruly.github.io/libuvcpp/guide/>**. Examples in the guides are compiled by CI.

**Get started** — [Low-level event loop](docs/lowlevel-guide.md) · [TCP/UDP](docs/net-guide.md) · [HTTP](docs/web-http-guide.md) · [WebSocket](docs/web-ws-guide.md) · [Web app](docs/webapp-guide.md) · [Web app support](docs/webapp-support-guide.md) · [TLS](docs/ssl-guide.md)

**Protocols & interop** — [HTTP/2](docs/http2-guide.md) · [HTTP/2 status](docs/http2-status.md) · [QUIC](docs/quic-guide.md) · [HTTP/3](docs/http3-guide.md) · [gRPC](docs/grpc-guide.md) · [WSDL](docs/wsdl-guide.md) · [SOAP](docs/soap-guide.md) · [SOCKS5](docs/socks5-guide.md) · [C ABI](docs/capi-guide.md)

**Data** — [Database](docs/db-guide.md) · [Driver policy](docs/db-driver-policy.md) · [ORM](docs/orm-guide.md) · [MongoDB](docs/mongodb-guide.md) · [Redis](docs/redis-guide.md) · [JSON](docs/json-guide.md) · [JSON reflection](docs/json-reflect-guide.md) · [Memory pool](docs/expand-guide.md)

Which backend streams rows and which one streams large fields — and what it returns when it doesn't — is one table: [streaming and LOB support matrix](docs/db-guide.md#332-流式与大字段的支持矩阵).

**Build & operations** — [Build](docs/build-guide.md) · [Compatibility](docs/compatibility.md) · [Testing](docs/testing-guide.md) · [CI](docs/ci-guide.md) · [Release process](docs/release-process.md) · [Benchmarks](docs/benchmark.md) · [Benchmark rig](docs/benchmark-rig.md) · [Multi-loop design](docs/multiloop-design.md) · [Worker processes](docs/worker-process-design.md)

## Requirements

- C++11 or later
- CMake 3.20+
- MSVC 2019+, GCC 7+, or Clang 5+
- Windows, Linux or macOS
- libuv is fetched automatically when not found

## Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUVCPP_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Common opt-ins:

| Goal | Flags |
|---|---|
| HTTP, WebSocket | `-DUVCPP_BUILD_WEB=ON` |
| HTTPS / WSS | `-DUVCPP_BUILD_WEB=ON -DUVCPP_ENABLE_OPENSSL=ON` |
| HTTP/2 | `-DUVCPP_BUILD_WEB=ON -DUVCPP_ENABLE_OPENSSL=ON -DUVCPP_ENABLE_NGHTTP2=ON` |
| HTTP/3 | `-DUVCPP_BUILD_WEB=ON -DUVCPP_ENABLE_OPENSSL=ON -DUVCPP_ENABLE_QUIC=ON -DUVCPP_ENABLE_HTTP3=ON` |
| Web app | `-DUVCPP_BUILD_WEB=ON -DUVCPP_BUILD_WEBAPP=ON` |
| SQL + ORM | `-DUVCPP_ENABLE_DB=ON -DUVCPP_BUILD_ORM=ON` |

The build guide has the full dependency matrix and the QUIC/OpenSSL 3.2 requirement: [`docs/build-guide.md`](docs/build-guide.md).

### CMake Options

| Option | Default | Purpose |
|---|---|---|
| `UVCPP_BUILD_TESTS` | `ON` | Build unit and functional tests |
| `UVCPP_BUILD_FUNCTIONAL` | `ON` | Build the functional suite when tests are on |
| `UVCPP_TEST_SERVICE_SCM` | `OFF` | Windows service lifecycle test (needs Administrator) |
| `BUILD_SHARED_LIBS` | `ON` | Build shared libraries |
| `UVCPP_BUILD_STATIC` | `auto` | Static library; follows libuv by default |
| `UVCPP_BUILD_SHARED` | `auto` | Shared library; follows libuv by default |
| `UVCPP_FOLLOW_LIBUV_BUILD` | `ON` | Keep the library type in sync with libuv |
| `UVCPP_SET_SOVERSION` | `OFF` | Versioned .so names for distro packages |
| `UVCPP_BUILD_EXPAND` | `OFF` | Experimental memory pool |
| `UVCPP_BUILD_NET` | `ON` | TCP/UDP clients and servers |
| `UVCPP_BUILD_WEB` | `OFF` | HTTP and WebSocket |
| `UVCPP_WEB_SERVER` | `ON` | HTTP/1.1 server half (with web) |
| `UVCPP_WEB_CLIENT` | `ON` | HTTP/1.1 client half (with web) |
| `UVCPP_WEB_WS` | `ON` | WebSocket support (with web) |
| `UVCPP_WEB_STATIC` | `ON` | Static file server (with web) |
| `UVCPP_FEATURES` | `empty` | Profile shortcut: net, net-ssl, web-lite, web, full |
| `UVCPP_REQUIRE_FEATURES` | `empty` | Fail configure unless these features are on |
| `UVCPP_WINVER` | `0x000000` | Minimum Windows target; 0x0601 for Windows 7 |
| `UVCPP_BUILD_WEBAPP` | `OFF` | Router, middleware and web app layer |
| `UVCPP_BUILD_ORM` | `OFF` | Single-table ORM; requires the DB module |
| `UVCPP_BUILD_EXAMPLES` | `OFF` | Build the runnable examples |
| `UVCPP_BUILD_BENCH` | `OFF` | Build the benchmark targets |
| `UVCPP_ENABLE_ZLIB` | `OFF` | gzip/deflate and WebSocket compression |
| `UVCPP_ENABLE_OPENSSL` | `OFF` | TLS, HTTPS and WSS |
| `UVCPP_ENABLE_NGHTTP2` | `OFF` | HTTP/2; requires OpenSSL and web |
| `UVCPP_ENABLE_QUIC` | `OFF` | QUIC transport; requires OpenSSL 3.2+ |
| `UVCPP_ENABLE_HTTP3` | `OFF` | HTTP/3 over QUIC; requires web |
| `UVCPP_ENABLE_WSDL` | `OFF` | WSDL and SOAP; requires webapp |
| `UVCPP_ENABLE_YYJSON` | `OFF` | yyjson JSON backend |
| `UVCPP_ENABLE_BROTLI` | `OFF` | Brotli response compression |
| `UVCPP_BROTLI_FROM_SOURCE` | `OFF` | Build brotli from the pinned source |
| `UVCPP_ENABLE_CAPI` | `OFF` | C ABI for FFI and C# P/Invoke |
| `UVCPP_ENABLE_DB` | `OFF` | SQL client backends |
| `UVCPP_ENABLE_DB_SQLITE` | `ON` | SQLite backend (when DB is on) |
| `UVCPP_DB_SQLITE_FROM_SOURCE` | `OFF` | Build the pinned SQLite amalgamation |
| `UVCPP_ENABLE_DB_MYSQL` | `ON` | MySQL backend (when DB is on) |
| `UVCPP_ENABLE_DB_PGSQL` | `ON` | PostgreSQL backend (when DB is on) |
| `UVCPP_ENABLE_DB_ODBC` | `ON` | ODBC backend (when DB is on) |
| `UVCPP_ENABLE_DB_MONGODB` | `ON` | MongoDB client (when DB is on) |
| `UVCPP_ENABLE_DB_ORACLE` | `ON` | Oracle (OCI) backend; no OCI headers needed (when DB is on) |
| `UVCPP_DB_RUNTIME_LOAD` | `OFF` | Load database client libraries at runtime |
| `UVCPP_ENABLE_REDIS` | `ON` | RESP2/RESP3 Redis client |
| `UVCPP_USE_SYSTEM_LIBUV` | `ON` | Prefer the system libuv |
| `UVCPP_BUILD_LIBUV_FROM_SOURCE` | `OFF` | Fetch and build libuv with CMake |
| `UVCPP_STATIC_RUNTIME` | `OFF` | Static compiler runtime; MinGW/Linux caveat |
| `UVCPP_ENABLE_TRY_WRITE` | `ON` | Try uv_try_write before buffering |
| `UVCPP_TRY_WRITE_MIN_BYTES` | `32768` | Smallest payload for uv_try_write |
| `UVCPP_ENABLE_UDP_GSO` | `ON on Windows + QUIC` | Windows UDP segmentation offload |

All options below are valid for the v1.16.0 tree. Full descriptions and interactions are in [`docs/build-guide.md`](docs/build-guide.md).

## Testing

The test tree has three layers: unit tests, functional tests and expand tests. CI runs the four platform workflows shown in the badges above.

```bash
ctest --test-dir build --output-on-failure
ctest --test-dir build -R 'web_|db_|orm' --output-on-failure
```

A skipped module is not a passed module. The exit-code convention, harness details and the optional PageHeap gate are in [`docs/testing-guide.md`](docs/testing-guide.md).

## Contributing

Contributions are welcome. Read [`CONTRIBUTING.md`](CONTRIBUTING.md) for the clone-to-green path and repository conventions. Report security issues through [`SECURITY.md`](SECURITY.md), not a public issue.

The per-release narrative is in [`RELEASE.md`](RELEASE.md); the complete change list is in [`CHANGELOG.md`](CHANGELOG.md).

## License

MIT — see [`LICENSE`](LICENSE).

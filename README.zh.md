<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="./docs/assets/logo-horizontal-color-dark.png">
    <img src="./docs/assets/logo-horizontal-color.png" alt="libuvcpp — 基于 libuv 的现代 C++11 封装库" width="760" height="292">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-linux-ubuntu.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-linux-ubuntu.yml/badge.svg" alt="CI · Linux · Ubuntu"></a>
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-windows-msvc.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-windows-msvc.yml/badge.svg" alt="CI · Windows · MSVC"></a>
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-mingw64.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-mingw64.yml/badge.svg" alt="CI · Windows · MinGW-w64"></a>
  <a href="https://github.com/Antruly/libuvcpp/actions/workflows/ci-macos.yml"><img src="https://github.com/Antruly/libuvcpp/actions/workflows/ci-macos.yml/badge.svg" alt="CI · macOS"></a>
  <a href="./RELEASE.md"><img src="https://img.shields.io/badge/version-1.16.1-blue.svg" alt="版本"></a>
  <a href="./LICENSE"><img src="https://img.shields.io/badge/License-MIT-yellow.svg" alt="许可证：MIT"></a>
</p>

**版本**：`1.16.1` · **作者**：`zhuweiye` · **许可证**：MIT

<p align="center">
  <a href="./README.md">English</a> · <strong>中文</strong>
</p>

**基于 libuv 的现代 C++11 封装库。** 保留事件循环的性能，同时提供 RAII 句柄、异步/同步双模式 API，以及可选的完整 Web 栈：HTTP/1.1、HTTP/2、HTTP/3、WebSocket、TLS、数据库、Redis 等。

[快速开始](#快速开始) · [安装](#安装) · [功能](#功能) · [文档](#文档) · [构建选项](#cmake-选项) · [发布页](https://github.com/Antruly/libuvcpp/releases)

---

## 为什么选择 libuvcpp

- **libuv 的性能，C++ 的写法。** 保留事件循环和性能，同时获得 RAII 生命周期、`std::function` 回调与异步/同步双 API。
- **从 socket 到服务的完整栈。** TCP/UDP、TLS、HTTP/1.1、HTTP/2、HTTP/3、WebSocket、路由、中间件、静态文件和上传。
- **需要时再开启生产模块。** SQLite/MySQL/PostgreSQL/ODBC、单表 ORM、Redis、JSON、gRPC、SOAP/WSDL，以及给 FFI 用的 C ABI。
- **核心小，能力按需开启。** 只跑事件循环也可以；Web、TLS、HTTP/3 或数据库层各用一个 CMake 开关打开。

## v1.16.0 新增

本版让浏览器侧的 WebTransport 真正可建，并折进 1.15.1 之后补齐的 Oracle 后端线。1.15 的公开 API 保持源码兼容，以下都是新增。

- **HTTP/3 SETTINGS 通告 WebTransport**：`uvcpp_h3_connection::set_webtransport_max_sessions(n)` 在 `n > 0` 时发出这条设置（默认 0，线上形状与改前逐字节相同）。draft-ietf-webtrans-http3 §3.1 规定客户端在看到该设置之前不得发 extended CONNECT；缺这一格时 Chrome 在 `new WebTransport()` 的 `ready` 上直接返回 `ERR_METHOD_NOT_SUPPORTED`（net_error -322），服务端连 CONNECT 都收不到。
- **一次发六个 codepoint**（draft-02 到 draft-17 各换过一次标识）。未知设置按 RFC 9114 §7.2.4 必须忽略，多报不会伤到别的实现；接收方向同样解析，归一成 `on_remote_settings` 与 `peer_webtransport()`。
- **补丁打在构建期的 nghttp3 副本上**：nghttp3 1.18 既不解析也不发送这几个标识（上游 issue #424 拒绝加），副本沿用上游自己的版本化机制（`NGHTTP3_SETTINGS_V5`、`NGHTTP3_PROTO_SETTINGS_V2`），`NGHTTP3_VERSION` 仍指向上游 tag，公开头与 ABI 不变。
- **数据库线**：Oracle OCI 后端（运行时加载，兼容 11g）、跨后端行级流式、`COPY`/`LOAD DATA` 批量导入、事务保存点、存储过程与 OUT 参数、富类型映射、MySQL `?sslmode=`。
- **修复**：QUIC 服务端接受 0 长度的对端 SCID（#181）；ODBC 连接恢复默认可写，只读改为 `?readonly=1` 显式申请。

## 快速开始

### 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DUVCPP_BUILD_WEB=ON -DUVCPP_BUILD_WEBAPP=ON
cmake --build build --parallel
```

默认只构建核心。`UVCPP_BUILD_WEB`、`UVCPP_ENABLE_OPENSSL`、`UVCPP_BUILD_WEBAPP`、HTTP/3 和数据库层都需要显式开启。

### 最小 HTTP 服务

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

把它链接到安装好的包即可；完整应用见 [`examples/webapp_demo.cpp`](examples/webapp_demo.cpp)，更多可运行程序在 [`examples/`](examples/)。

## 功能

| 层 | 主要内容 |
|---|---|
| **核心** | 事件循环、句柄、请求、定时器、信号、进程、文件系统、线程池与缓冲区。 |
| **网络** | TCP/UDP 客户端与服务端、SOCKS5、QUIC 传输。 |
| **Web** | HTTP/1.1、HTTP/2、HTTP/3、WebSocket、TLS、静态文件、gzip/brotli。 |
| **Web 应用** | 路由、中间件、请求/响应、上传、流式请求、日志、多循环扩展。 |
| **数据** | SQLite、MySQL、PostgreSQL、ODBC、Oracle、**批量执行**（`execute_batch`，一批只准备一次）、**存储过程与 OUT 参数**（`call`，形态按后端各有边界，见指南 §3.5）、单表 ORM、Redis、JSON 与反射。 |
| **互操作** | C ABI（FFI/C#）、gRPC、WSDL 与 SOAP。 |

## 安装

### 发布包

当前版本是 **v1.16.0**。每个 zip 都包含 Release 与 Debug 两档库、公开头文件、`uvcpp.pc` 与 CMake 包配置。

<!-- downloads:start -->
| 平台 | 包 |
|---|---|
| Linux x64 | [libuvcpp-1.16.0-linux-x64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-linux-x64.zip) |
| Linux arm64 | [libuvcpp-1.16.0-linux-arm64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-linux-arm64.zip) |
| Windows x64 · MSVC | [libuvcpp-1.16.0-msvc-x64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-x64.zip) |
| Windows arm64 · MSVC | [libuvcpp-1.16.0-msvc-arm64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-arm64.zip) |
| Windows x64 · MinGW | [libuvcpp-1.16.0-mingw-x64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-mingw-x64.zip) |
| Windows arm64 · MinGW | [libuvcpp-1.16.0-mingw-arm64.zip](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-mingw-arm64.zip) |
<!-- downloads:end -->

Windows 安装包：[x64](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-x64-setup.exe) · [arm64](https://github.com/Antruly/libuvcpp/releases/download/v1.16.0/libuvcpp-1.16.0-msvc-arm64-setup.exe)。安装包使用自签名证书，首次运行 SmartScreen 可能提示未知发布者。

Debian/Ubuntu 与 Fedora 的 `.deb` / `.rpm` 也附在 Release 里，GitHub Pages 上另有签名的软件源。zip 包是自包含的；发行版包链接系统的 `libuv` 与 `zlib`。

<details>
<summary>软件源</summary>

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

更早的版本都在 [Releases 页](https://github.com/Antruly/libuvcpp/releases)。

## 文档

项目官网见 **<https://antruly.github.io/libuvcpp/>**；所有指南都在 [`docs/`](docs/)，生成后的开发者文档站见 **<https://antruly.github.io/libuvcpp/guide/>**，指南里的代码示例由 CI 编译。

**入门** — [底层事件循环](docs/lowlevel-guide.md) · [TCP/UDP](docs/net-guide.md) · [HTTP](docs/web-http-guide.md) · [WebSocket](docs/web-ws-guide.md) · [Web 应用](docs/webapp-guide.md) · [Web 应用支撑类型](docs/webapp-support-guide.md) · [TLS](docs/ssl-guide.md)

**协议与互操作** — [HTTP/2](docs/http2-guide.md) · [HTTP/2 状态](docs/http2-status.md) · [QUIC](docs/quic-guide.md) · [HTTP/3](docs/http3-guide.md) · [gRPC](docs/grpc-guide.md) · [WSDL](docs/wsdl-guide.md) · [SOAP](docs/soap-guide.md) · [SOCKS5](docs/socks5-guide.md) · [C ABI](docs/capi-guide.md)

**数据** — [数据库](docs/db-guide.md) · [驱动策略](docs/db-driver-policy.md) · [ORM](docs/orm-guide.md) · [MongoDB](docs/mongodb-guide.md) · [Redis](docs/redis-guide.md) · [JSON](docs/json-guide.md) · [JSON 反射](docs/json-reflect-guide.md) · [内存池](docs/expand-guide.md)

哪家支持行级流式、哪家支持字段级大字段、不支持时返回什么，都在这张表里：[流式与大字段的支持矩阵](docs/db-guide.md#332-流式与大字段的支持矩阵)。

**构建与运维** — [构建](docs/build-guide.md) · [兼容性](docs/compatibility.md) · [测试](docs/testing-guide.md) · [CI](docs/ci-guide.md) · [发布流程](docs/release-process.md) · [基准](docs/benchmark.md) · [基准环境](docs/benchmark-rig.md) · [多循环设计](docs/multiloop-design.md) · [多进程设计](docs/worker-process-design.md)

## 环境要求

- C++11 或更高
- CMake 3.20+
- MSVC 2019+、GCC 7+ 或 Clang 5+
- Windows、Linux 或 macOS
- 找不到系统 libuv 时会自动拉取

## 构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUVCPP_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

常用组合：

| 目标 | 参数 |
|---|---|
| HTTP、WebSocket | `-DUVCPP_BUILD_WEB=ON` |
| HTTPS / WSS | `-DUVCPP_BUILD_WEB=ON -DUVCPP_ENABLE_OPENSSL=ON` |
| HTTP/2 | `-DUVCPP_BUILD_WEB=ON -DUVCPP_ENABLE_OPENSSL=ON -DUVCPP_ENABLE_NGHTTP2=ON` |
| HTTP/3 | `-DUVCPP_BUILD_WEB=ON -DUVCPP_ENABLE_OPENSSL=ON -DUVCPP_ENABLE_QUIC=ON -DUVCPP_ENABLE_HTTP3=ON` |
| Web 应用 | `-DUVCPP_BUILD_WEB=ON -DUVCPP_BUILD_WEBAPP=ON` |
| SQL + ORM | `-DUVCPP_ENABLE_DB=ON -DUVCPP_BUILD_ORM=ON` |

完整依赖矩阵与 QUIC 的 OpenSSL 3.2 要求见 [`docs/build-guide.md`](docs/build-guide.md)。

### CMake 选项

| 选项 | 默认 | 用途 |
|---|---|---|
| `UVCPP_BUILD_TESTS` | `ON` | 构建单元测试和功能测试 |
| `UVCPP_BUILD_FUNCTIONAL` | `ON` | 开启测试时构建功能测试套件 |
| `UVCPP_TEST_SERVICE_SCM` | `OFF` | Windows 服务生命周期测试（需管理员） |
| `BUILD_SHARED_LIBS` | `ON` | 构建共享库 |
| `UVCPP_BUILD_STATIC` | `auto` | 静态库，默认跟随 libuv |
| `UVCPP_BUILD_SHARED` | `auto` | 共享库，默认跟随 libuv |
| `UVCPP_FOLLOW_LIBUV_BUILD` | `ON` | 库类型与 libuv 保持一致 |
| `UVCPP_SET_SOVERSION` | `OFF` | 为发行版生成带版本的 .so |
| `UVCPP_BUILD_EXPAND` | `OFF` | 实验性内存池 |
| `UVCPP_BUILD_NET` | `ON` | TCP/UDP 客户端与服务端 |
| `UVCPP_BUILD_WEB` | `OFF` | HTTP 与 WebSocket |
| `UVCPP_WEB_SERVER` | `ON` | HTTP/1.1 服务端（需 web） |
| `UVCPP_WEB_CLIENT` | `ON` | HTTP/1.1 客户端（需 web） |
| `UVCPP_WEB_WS` | `ON` | WebSocket 支持（需 web） |
| `UVCPP_WEB_STATIC` | `ON` | 静态文件服务（需 web） |
| `UVCPP_FEATURES` | `empty` | 快捷档位：net、net-ssl、web-lite、web、full |
| `UVCPP_REQUIRE_FEATURES` | `empty` | 列出的功能未开启时让 configure 失败 |
| `UVCPP_WINVER` | `0x000000` | 最低 Windows 版本；Win7 用 0x0601 |
| `UVCPP_BUILD_WEBAPP` | `OFF` | 路由、中间件与 Web 应用层 |
| `UVCPP_BUILD_ORM` | `OFF` | 单表 ORM，需要 DB 模块 |
| `UVCPP_BUILD_EXAMPLES` | `OFF` | 构建可运行示例 |
| `UVCPP_BUILD_BENCH` | `OFF` | 构建基准测试目标 |
| `UVCPP_ENABLE_ZLIB` | `OFF` | gzip/deflate 与 WebSocket 压缩 |
| `UVCPP_ENABLE_OPENSSL` | `OFF` | TLS、HTTPS 与 WSS |
| `UVCPP_ENABLE_NGHTTP2` | `OFF` | HTTP/2，需要 OpenSSL 与 web |
| `UVCPP_ENABLE_QUIC` | `OFF` | QUIC 传输，需要 OpenSSL 3.2+ |
| `UVCPP_ENABLE_HTTP3` | `OFF` | 基于 QUIC 的 HTTP/3，需要 web |
| `UVCPP_ENABLE_WSDL` | `OFF` | WSDL 与 SOAP，需要 webapp |
| `UVCPP_ENABLE_YYJSON` | `OFF` | yyjson JSON 后端 |
| `UVCPP_ENABLE_BROTLI` | `OFF` | Brotli 响应压缩 |
| `UVCPP_BROTLI_FROM_SOURCE` | `OFF` | 从固定源码构建 Brotli |
| `UVCPP_ENABLE_CAPI` | `OFF` | 给 FFI/C# P/Invoke 用的 C ABI |
| `UVCPP_ENABLE_DB` | `OFF` | SQL 客户端后端 |
| `UVCPP_ENABLE_DB_SQLITE` | `ON` | SQLite 后端（DB 开启时） |
| `UVCPP_DB_SQLITE_FROM_SOURCE` | `OFF` | 构建固定版本的 SQLite amalgamation |
| `UVCPP_ENABLE_DB_MYSQL` | `ON` | MySQL 后端（DB 开启时） |
| `UVCPP_ENABLE_DB_PGSQL` | `ON` | PostgreSQL 后端（DB 开启时） |
| `UVCPP_ENABLE_DB_ODBC` | `ON` | ODBC 后端（DB 开启时） |
| `UVCPP_ENABLE_DB_MONGODB` | `ON` | MongoDB 客户端（DB 开启时） |
| `UVCPP_ENABLE_DB_ORACLE` | `ON` | Oracle（OCI）后端；构建期不需要 OCI 头（DB 开启时） |
| `UVCPP_DB_RUNTIME_LOAD` | `OFF` | 运行时加载数据库客户端库 |
| `UVCPP_ENABLE_REDIS` | `ON` | RESP2/RESP3 Redis 客户端 |
| `UVCPP_USE_SYSTEM_LIBUV` | `ON` | 优先使用系统 libuv |
| `UVCPP_BUILD_LIBUV_FROM_SOURCE` | `OFF` | 用 CMake 拉取并构建 libuv |
| `UVCPP_STATIC_RUNTIME` | `OFF` | 静态链接编译器运行库；MinGW/Linux 有注意事项 |
| `UVCPP_ENABLE_TRY_WRITE` | `ON` | 写入前先尝试 uv_try_write |
| `UVCPP_TRY_WRITE_MIN_BYTES` | `32768` | 尝试 uv_try_write 的最小负载 |
| `UVCPP_ENABLE_UDP_GSO` | `Windows + QUIC 时 ON` | Windows UDP 分段卸载 |

以上选项适用于 v1.16.0；完整说明与相互依赖见 [`docs/build-guide.md`](docs/build-guide.md)。

## 测试

测试分三层：单元、功能、expand。CI 会跑顶部徽章对应的四个平台工作流。

```bash
ctest --test-dir build --output-on-failure
ctest --test-dir build -R 'web_|db_|orm' --output-on-failure
```

跳过的模块不等于通过。退出码约定、测试框架细节和可选的 PageHeap 门禁见 [`docs/testing-guide.md`](docs/testing-guide.md)。

## 贡献

欢迎提交贡献。克隆到全绿的过程与仓库约定见 [`CONTRIBUTING.md`](CONTRIBUTING.md)；安全问题请通过 [`SECURITY.md`](SECURITY.md) 报告，不要开公开 issue。

逐版本发布说明在 [`RELEASE.md`](RELEASE.md)，完整变更清单在 [`CHANGELOG.md`](CHANGELOG.md)。

## 许可证

MIT — 见 [`LICENSE`](LICENSE)。

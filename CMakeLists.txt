cmake_minimum_required(VERSION 3.20)
project(uvcpp LANGUAGES C CXX)

# Force-include the compatibility shims into every C++ translation unit of
# this build. Public headers that need them include uvcpp_config.h (which
# includes uvcpp_compat.h) or uvcpp_compat.h directly; the .cpp files that
# only include a module header would otherwise need a per-file include, and
# adding one at the top of 28 files shifts source line numbers that docs
# reference. C sources are deliberately excluded: they are third-party C
# libraries and do not know these C++ macros.
if(MSVC OR CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  string(APPEND CMAKE_CXX_FLAGS
         " /FI\"${CMAKE_CURRENT_SOURCE_DIR}/src/uvcpp/uvcpp_compat.h\"")
else()
  string(APPEND CMAKE_CXX_FLAGS
         " -include \"${CMAKE_CURRENT_SOURCE_DIR}/src/uvcpp/uvcpp_compat.h\"")
endif()

option(UVCPP_BUILD_TESTS "Build tests" ON)
# Windows SCM 用例（web_app_service_scm_func）默认不编：它会在测试机器上
# 真的 install/start/stop/uninstall 一个服务，需要管理员权限。CI 只在 MSVC
# 的 `web` 那一格打开；没有管理员权限的机器上用例自己退 3（SKIP）。
option(UVCPP_TEST_SERVICE_SCM "Build the Windows SCM install/start/stop test" OFF)
option(UVCPP_USE_SYSTEM_LIBUV "Prefer system libuv if found" ON)
option(BUILD_SHARED_LIBS "Build shared libraries" ON)

# 扩展模块选项（默认关闭）
# 内存池在 MinGW-w64 下曾让 test_web_app_* 崩溃，那个根因（emutls 下 TLS 析构的
# 次序，见 RELEASE.md §「内存池在 v1.1.0 里修好了」）**已定位并修复**，两个平台
# 现在都全绿；默认仍是就地关闭，要用得显式 -DUVCPP_BUILD_EXPAND=ON。
#
# "使用者忘了定义 UVCPP_ENABLE_MEMORY_POOL ⇒ 两套分配器静默损坏"那个隐患，
# 现在由生成的 uvcpp_config.h 兜住（见下）：预编译包的使用者不传宏就拿包的值，
# 传了冲突的值直接 #error。所以默认关这件事与那个隐患不再有关系了。
option(UVCPP_BUILD_EXPAND "Build expand module (memory pool, page heap)" OFF)

# =========================================================================
# 静态运行时
# =========================================================================
# 发布产物要求动态库除了系统自带库之外**不依赖任何东西** —— 使用者不该为了跑它
# 去装 MinGW 运行时或某个 libstdc++。之前这条只靠"记得传
# -DCMAKE_SHARED_LINKER_FLAGS=-static"维持，属于口头传承：漏了就得到一个能编、
# 能在开发机上跑、但换台机器就起不来的 .dll/.so。这里把它变成显式开关。
#
# MSVC 无涉（它用 /MD，发布包里自带 vcruntime/msvcp）。
option(UVCPP_STATIC_RUNTIME
  "Statically link the compiler runtime (libgcc/libstdc++) into the library" OFF)

if(UVCPP_STATIC_RUNTIME AND MINGW)
  # -static 是主开关；-static-libgcc / -static-libstdc++ 再钉一遍，避免某条
  # 链接路径上 -static 没生效时静默退化回动态。系统库（ws2_32 等）没有静态
  # 版本，ld 会自动回落到导入库 —— 那是想要的：它们本来就是 Windows 自带的。
  foreach(_var CMAKE_SHARED_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS)
    string(APPEND ${_var} " -static -static-libgcc -static-libstdc++")
  endforeach()
  message(STATUS "MinGW static runtime: ${CMAKE_SHARED_LINKER_FLAGS}")
elseif(UVCPP_STATIC_RUNTIME AND UNIX AND NOT APPLE)
  # Linux 上 -static 对共享库不适用（会把 -lc 之类也静态化，多半直接链不过），
  # 但把 libgcc/libstdc++ 静态化正是想要的：这样 .so 只依赖 libc。
  foreach(_var CMAKE_SHARED_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS)
    string(APPEND ${_var} " -static-libgcc -static-libstdc++")
  endforeach()
  message(STATUS "Static runtime: ${CMAKE_SHARED_LINKER_FLAGS}")
endif()

# =========================================================================
# 网络模块和 Web 模块开关
# =========================================================================
option(UVCPP_BUILD_NET  "Build net module (TCP/UDP client/server)"  ON)
option(UVCPP_BUILD_WEB  "Build web module (HTTP/WebSocket)"         OFF)

# Web 模块的**子特性**。UVCPP_BUILD_WEB 是"这一层在不在"，这四个是"这一层里
# 哪几块在不在"：VS2013 的 web-lite 源码档只开 server/client，把 WS、静态文件
# 与压缩关掉；官方 Win7 二进制（VS2015/GCC 8.1）四个都开。
#
# 它们只影响**源文件是否参与编译**与公开头里的守卫；关掉时生成的
# `uvcpp_config.h` 里对应宏是 0，消费者能明确看到这个包没有这块 API。
option(UVCPP_WEB_SERVER "Build the HTTP/1.1 server part of the web module" ON)
option(UVCPP_WEB_CLIENT "Build the HTTP/1.1 client part of the web module" ON)
option(UVCPP_WEB_WS     "Build the WebSocket part of the web module"      ON)
option(UVCPP_WEB_STATIC "Build the static-file server of the web module"  ON)

# uv_try_write 快速路径：套接字一次吃得下整条待发字节时，省掉"拷进自有缓冲"
# 那一份用户态拷贝（吃不下就退回原路径，最坏等于不开）。默认开。
option(UVCPP_ENABLE_TRY_WRITE "Try uv_try_write before copying into a write buffer" ON)
# 试发的**最小长度**（字节）：小于它的写直接走原来的路径，连试都不试。
# 快路径每笔写固定多一次系统调用（整条吃下时那次 uv_write 走 0 长度，libuv
# 两个平台上都不对 0 长度短路），换来的是省掉一份 len 字节的拷贝 —— 小报文上
# 这笔是亏的。零点在 16 KiB 附近而且就在那儿来回翻，所以默认取 32 KiB 留余量。
# 详细的账见 src/net/uvcpp_tcp_client.cpp 里那段注释。
set(UVCPP_TRY_WRITE_MIN_BYTES 32768 CACHE STRING
    "Min payload size (bytes) for the try_write fast path")
# webapp 是建在 web 之上的应用框架层（路由/中间件/请求响应封装/日志）。
# 它依赖 web，所以 web 关掉时它也会被强制关掉。
option(UVCPP_BUILD_WEBAPP "Build web application framework (router/middleware/log)" OFF)

# WSDL/SOAP 模块。它建在 webapp 之上 —— 发布 WSDL 与派发 SOAP 都走 webapp 的路由，
# 所以 webapp 关掉时它会被强制关掉（与 webapp⇒web 同形，见下面那段）。
#
# 依赖：pugixml（XML 解析）。**它是私有依赖** —— `<pugixml.hpp>` 只出现在
# `src/wsdl/uvcpp_wsdl_pugixml.h` 这一个**不装出去**的头里，公开头一个 pugi 类型
# 都不出现，所以使用者既不需要它的头也不需要它的库（与 nghttp2 同一种做法，
# 见 src/http2/ 的 pimpl 说明）。
option(UVCPP_ENABLE_WSDL "Enable WSDL/SOAP module (XML via pugixml, needs UVCPP_BUILD_WEBAPP)" OFF)

# yyjson JSON 后端（`src/yyjson/`）—— 把 JSON 的**解析与写入**两个方向都摆出来。
#
# 它与 webapp 那条 nlohmann 路径**并存**，不是替换：`using uvcpp_json = nlohmann::json`
# 一个字不改，`uvcpp_json_parse` / `uvcpp_json_dump` / `uvcpp_json_get_*` 的行为一个字不改。
# 开这个模块的人得到**两组新类型**（解析侧 `uvcpp_json_doc` + `uvcpp_json_value`，构造侧
# `uvcpp_json_builder` + `uvcpp_json_node`）与**同名**的取值入口，以及 `uvcpp_json_write`
# —— 它用 **yyjson 自己的序列化器**写回（1.7.2 起属 **API 变更**：通到本库手写
# `uvcpp_json_writer` 的那道桥已删除）。三处不同见 `uvcpp_json_doc.h` 文件头。
#
# 依赖：**yyjson**（单头 + 单 .c）。它同样是**私有依赖** —— `<yyjson.h>` 只出现
# 在 `src/yyjson/uvcpp_json_doc.cpp` 里，公开头一个 yyjson 类型都不出现（迭代器
# 用一个 `alignas(std::max_align_t)` 的字节数组装着，`static_assert` 在 .cpp 里
# 盯着大小），所以使用者既不需要它的头也不需要它的库（与 pugixml 在 wsdl 里的
# 位置相同）。
#
# **它不属于 webapp，也不依赖 web/webapp** —— 这是它与 wsdl 的关键区别：wsdl 建
# 在 webapp 之上（所以 webapp 关掉时它被强制关闭），而这一层是核心模块，webapp
# 关掉的树上照样能开。默认 **OFF**（发布包是另一回事：六条发布腿都显式传
# `-DUVCPP_ENABLE_YYJSON=ON` —— 这个默认值面对的是**最小源码构建**）。
#
# 关掉时的判据是**默认配置不受影响**（三条，见 `src/yyjson/uvcpp_json_doc.h` 的
# 文件头：导出符号集与 `DT_NEEDED` 逐字相同；编译单元只多一个，即共用的深度预扫
# 描 `src/uvcpp/uvcpp_json_scan.{h,cpp}` 从 webapp 搬出来给两个后端用、逐行相同；
# `.so` 字节数会动但那**不是**判据）。两后端并存，nlohmann 那条路行为不变。
option(UVCPP_ENABLE_YYJSON
  "Enable the optional yyjson JSON backend (src/yyjson/: fast parse + compact DOM, build + yyjson's own serializer, alongside nlohmann)" OFF)

# QUIC 传输层 —— net 层的一条**链路协议**，为后面的 HTTP/3 铺路。
#
# 后端是 **ngtcp2**，位置与 nghttp2 之于 HTTP/2 完全相同：协议栈归它，本库只做
# 事件循环、缓冲与生命周期的接线。它也**只经 TLS 的 ALPN 协商使用** —— QUIC 本身
# 就建在 TLS 1.3 上，没有"明文 QUIC"这回事 —— 所以开启它必须同时开启 OpenSSL，
# 而且那份 OpenSSL 必须**带 QUIC API**（mainline ≥ 3.2）。3.0/3.1 没有
# `SSL_set_quic_tls_cbs`，libngtcp2 在它自己的 configure 期就会 FATAL_ERROR。
# 两条都由下面 QUIC 那一节在配置期检查并**强制关闭 + 出声**，不留一个"能配置、
# 链不上、跑不起来"的组合。
#
# 默认 OFF。**1.4.1 里它是一条真能通信的链路协议**：握手、开流、双向收发、连接
# 关闭与空闲超时都通了，`tests/functional/quic_*_func.cpp` 在跑真实的两端点。
# 哪几件事**没做**（0-RTT、迁移、版本协商、无状态重置……）见 docs/quic-guide.md 的
# "§4 真实现"那张表 —— 那张表是这一节唯一的权威，别的地方不要重复它。
#
# 它**不属于 web 层**，所以刻意不放在下面那组"Web 子开关"里：那组的标题写着
# "仅在 UVCPP_BUILD_WEB=ON 时有效"，而 QUIC 在 web 关闭时照样要能用（它住在
# net 层）。它读的是 `UVCPP_ENABLE_OPENSSL`，那个开关虽然在下面那组里声明，
# 但本文件里读它的守卫都在声明**之后**，顺序没问题。
option(UVCPP_ENABLE_QUIC
  "Enable QUIC transport via ngtcp2 (net layer). Needs UVCPP_ENABLE_OPENSSL=ON and an OpenSSL >= 3.2 with the QUIC API" OFF)

# HTTP/3 —— **web 层**的一条传输，架在上面的 QUIC 之上。
#
# 位置与 nghttp2 之于 HTTP/2 完全相同：协议语义归 **nghttp3**（QPACK、帧、流
# 状态机），本库只做"字节从哪来往哪去"的接线与请求/响应的翻译。所以它有两个
# **硬依赖**，下面 HTTP3 那一节会在配置期检查：
#
#   1. **QUIC** —— h3 没有别的承载。而 QUIC 自己已经强制了 OPENSSL，所以
#      HTTP3 ⇒ QUIC ⇒ OPENSSL 这一串是传递的，本文件不再重复检查 SSL。
#   2. **WEB** —— 它是 web 层的传输，接在 `uvcpp_http_client` /
#      `uvcpp_http_server` 上；没有 web 层，这一层建出来没有调用方。
#
# 两条都不满足时**强制关闭 + 出声**（照 QUIC 那一套），不留"能配置、跑不起来"
# 的组合。
#
# 默认 OFF，而且**关掉时产出的二进制与不开这一项时逐字节相同** —— `src/http3/`
# 整个不参与编译，web 层里那些 h3 块全在 `#if UVCPP_HTTP3_ENABLE` 里。h1/h2 跑
# TCP、h3 跑 UDP，两条 socket 不相交，所以"接进 web 层"不等于"往 h1 的路上加
# 东西"；那张逐函数的对照表在 docs/http3-guide.md 里。
option(UVCPP_ENABLE_HTTP3
  "Enable HTTP/3 via nghttp3 (web layer, over the QUIC transport). Needs UVCPP_ENABLE_QUIC=ON and UVCPP_BUILD_WEB=ON" OFF)

# C ABI（`src/capi/`）—— 给 C / C# P-Invoke / Rust FFI 用的一层**纯 C**门面。
#
# 与上面每一个开关的**种类都不同**：那些开关决定"编进哪一个模块"，这一个决定
# "要不要给已经编进去的模块再多一套 C 入口"。所以：
#
#   * 它不引入任何第三方依赖（这一层是薄包装，`uvcpp_c_*.cpp` 只 include 本库
#     自己的头），因此**没有** FetchContent 段，也没有 link 那一段；
#   * 它不改动任何既有的 C++ 导出：`UVCPP_API` 那一套（`uvcpp_export.h`）一个
#     字节都不动，C 面自己有一枚 `UVCPP_C_API`（见 `src/capi/uvcpp_c_common.h`）；
#   * 关掉时产出与"没有这一项"逐字节相同 —— `src/capi/` 整个不参与编译，装出去
#     的包里也不会出现 `include/capi/`。
#
# 默认 OFF。**但它是一个"要么全给"的开关**：C 面覆盖 net / web / webapp /
# http2 / http3 / quic，少一个模块就会有一批句柄类型根本不存在，所以下面那两条
# 守卫把"少模块"的组合直接强制关闭 —— 这与 nghttp2/http3 那两条是同一套做法。
#
# 发布与 `full` 那一格都会打开它（见 RELEASE / .github/workflows/）：
# "支持导出 C 类型接口"是这一版的一条发布判据，不是可选项。
option(UVCPP_ENABLE_CAPI
  "Export the C ABI surface (src/capi/, pure C headers for C#/FFI). Needs UVCPP_BUILD_NET=ON and UVCPP_BUILD_WEB=ON" OFF)

# 数据库模块（`src/db/`）—— 一个连接 = 一个 `uvcpp_db_client`，底下挂
# SQLite / MySQL / PostgreSQL 三个后端。
#
# **默认 OFF**：它是唯一一个**必需第三方客户端库**的模块（libsqlite3 /
# libmysqlclient / libpq），而这三样在 CI 与使用者机器上的位置千差万别。
# 官方发布包与 `full` 那一格会**显式打开**它 —— "预编译包带数据库模块"是
# 一条发布判据，不是默认行为（见 RELEASE / .github/workflows/）。
#
# 它不依赖 net / web 任何一层，也不进事件循环：数据库客户端库
# （libmysqlclient / libpq / sqlite3）全是**阻塞** API，本模块就是一层薄的同步
# 访问层，异步封装该建在它**上面**（`uv_queue_work`），而不是把它包进互斥锁
# 再从别的线程碰事件循环。理由写在 `src/db/uvcpp_db.h` 的类注释里。
#
# 三个后端各有一个子开关，**默认都是 ON**（在主开关打开时）—— 它们的语义是
# "找得到就编、找不到就**降级并出声**"，不是"我要不要用它"。想明确裁掉哪一个
# 就在这里写 `=OFF`，那时它连"找不到"的警告都不会有。
option(UVCPP_ENABLE_DB
  "Enable the database module (src/db/): one uvcpp_db_client per connection, over SQLite/MySQL/PostgreSQL" OFF)
option(UVCPP_ENABLE_DB_SQLITE "Build the SQLite backend of the db module (needs libsqlite3)" ON)
# 关掉 find_package，改成下载一份**钉死哈希**的 amalgamation 自己编成静态库。
# 发布腿用的就是它 —— 理由（系统那份 .so 会多一条动态依赖、系统那份 .a 不是
# PIC）写在本文件下面 SQLite 发现那一段里。
option(UVCPP_DB_SQLITE_FROM_SOURCE
  "Build the SQLite backend from a pinned source amalgamation (static) instead of the system libsqlite3" OFF)
option(UVCPP_ENABLE_DB_MYSQL  "Build the MySQL backend of the db module (needs libmysqlclient)" ON)
option(UVCPP_ENABLE_DB_PGSQL  "Build the PostgreSQL backend of the db module (needs libpq)" ON)
# ODBC 后端是**通用**的：它只要求一套 ODBC 头加一个驱动管理器，具体连什么库由
# 连接串里的 `Driver=` 决定。接 SQL Server 走的就是这条路 —— 微软没有给 SQL Server
# 一个可链接的 C 客户端库，`msodbcsql18` 本身就是 ODBC 驱动。
#
# 与另两个后端一样，它也认 `UVCPP_DB_RUNTIME_LOAD`：链上的是**驱动管理器**
# （Linux 的 libodbc、macOS 的 libodbc.dylib、Windows 的 odbc32），而 Linux/macOS
# 上它是一个普通包 —— 没装的机器会栽在那条 `DT_NEEDED libodbc.so.2` 上，与
# libmysqlclient/libpq 完全同构。Windows 上 `odbc32.dll` 属于操作系统，链接它没有
# 这个代价，所以这一档主要在 Linux/macOS 的包上说话。真正按需加载的**具体驱动**
# 是另一件事，那件事由驱动管理器自己干，不归我们管。
option(UVCPP_ENABLE_DB_ODBC
  "Build the ODBC backend of the db module (needs ODBC headers + a driver manager; the data source is chosen by the connection string)" ON)
# Oracle（OCI）后端 —— **构建期零依赖**：不要求 `<oci.h>`，不链 `libclntsh`，
# 符号表自己声明（`src/db/uvcpp_db_oracle_api.h`），客户端库由运行时 `dlopen`
# 使用者自己装的那一份。所以它是本模块里唯一一个**没有任何 `find_path` /
# `find_library` 的后端**，默认 ON 的代价为零：没装 Instant Client 的机器照样
# `clone && cmake && make`，真去连时 `open()` 回 `NO_DRIVER`。
#
# 许可红线：Instant Client 不可再分发。本仓/安装包**不打包、不附带、不下载**任何
# Oracle 二进制；`tests/tools/check_no_oracle_client.py` 在发布前扫产物，挡住它。
option(UVCPP_ENABLE_DB_ORACLE
  "Build the Oracle (OCI) backend of the db module; no OCI headers or libclntsh are needed at build time (the client library is loaded at run time and never bundled)" ON)
# MongoDB（`<db/uvcpp_mongo.h>`）—— **与上面四个后端不是同一种东西**：
#
#  * 它不在 `uvcpp_db_client` 的工厂里，是一个独立类（JSON 进、JSON 出）。
#  * 客户端库 `libmongoc-1.0` / `libbson-1.0` **不随包分发**（发布包固定走
#    `UVCPP_DB_RUNTIME_LOAD=ON`，只 `dlopen`/`LoadLibrary` 使用者自己装的那份）。
#  * 头找不到时后端不编进来，但**公开类仍然存在**：`open()` 返回
#    `uvcpp_db_status::NO_DRIVER`，`backend_available()` 是 `false`，进程与其它
#    模块一切照常。这是这个后端存在的意义 —— "这台机器没用 MongoDB" 不该表现为
#    链接错误或加载失败。
#
# 所以这个开关被降级（找不到头）时**不会**像另外四个那样把整个 db 模块拖下水；
# 只有"四个 SQL 后端全关 & MongoDB 也没成"时，模块才整体关掉（见下面那条检查）。
option(UVCPP_ENABLE_DB_MONGODB
  "Build the MongoDB backend of the db module (needs mongoc.h + bson.h; the client library is loaded at run time and never bundled)" ON)
# 可选：mongo-c-driver 的**公共头根**（例如 `/usr/include`，或者一份解包出来的
# `/tmp/mongoc-root/usr/include`）。留空就按常规路径找。
set(UVCPP_DB_MONGODB_INCLUDE_DIR "" CACHE PATH
  "Root directory that contains libmongoc-1.0/ and libbson-1.0/ (optional)")
# MySQL / PostgreSQL / ODBC 三个后端**不在链接行上出现**，改成运行时打开客户端库
# （ODBC 那一份是**驱动管理器**，具体驱动由它自己加载）。
#
# 这是给**预编译包**用的：`DT_NEEDED`（Windows 上是导入表）是**加载期**解析的，
# 链上 libmysqlclient/libpq/libodbc 就等于"没装这些客户端库的机器上连加载都失败"
# ——哪怕使用者只跑 HTTP、一行 db 代码都不碰。开了这个开关之后，那种机器上除"真去
# 连 MySQL/PG/ODBC"之外一切照常，而真去连时拿到的是 `uvcpp_db_status::NO_DRIVER`
# 加一句写清了试过哪些库名的话（`uvcpp_db_client::last_error()`）。
#
# 注意它**只管"符号从哪来"**，不改"后端在不在"：仍然要有
# `mysql.h`/`libpq-fe.h`/`sql.h` 才能把后端编进来（头是编译期的东西，运行时加载也
# 省不掉），`UVCPP_DB_*_ENABLE` 的取值照旧由头在不在决定。所以这个开关**不会**让
# 一个原本编不出某个后端的环境凭空多出这个后端。
#
# 与 `UVCPP_DB_SQLITE_FROM_SOURCE` / `UVCPP_BROTLI_FROM_SOURCE`（上面）是同一个
# 形状：名字说的是"这份依赖怎么来"。
option(UVCPP_DB_RUNTIME_LOAD
  "Load the MySQL/PostgreSQL/ODBC client libraries at run time instead of linking them (keeps the artifact free of DT_NEEDED entries for them)" OFF)

# 单表 ORM 的**模型声明与元数据**层（`src/orm/`）。它不生成 SQL、不做 CRUD，
# 也不碰任何数据库客户端库；但它的值层复用 `uvcpp_db_value`，所以依赖 DB。
#
# 默认 OFF 与 DB 同一条理由：DB 默认关，ORM 没有 DB 就编不出公开头里的类型。
# 依赖不成立时**配置期警告并强制关掉**（与 DB 后端“找不到就降级并出声”同形），
# 而不是让使用者在编译期撞一串 `uvcpp_db_value` 未声明。
option(UVCPP_BUILD_ORM
  "Enable the ORM model metadata layer (src/orm/); requires UVCPP_ENABLE_DB=ON" OFF)

# Redis 客户端（`src/redis/`）—— **默认 ON**，而且**没有任何第三方依赖**：
# RESP2/RESP3 的编解码是本仓自己实现的（`src/redis/uvcpp_redis_resp.cpp`），
# 传输复用 `uvcpp_tcp_client`，不用 hiredis、不链任何东西。
#
# 它跟的是 net 模块：`UVCPP_BUILD_NET=OFF` 时会被强制关掉（下面有那一条守卫）。
# 这也是它与 `UVCPP_ENABLE_DB` 最大的区别 —— DB 默认关是因为它**必需**第三方
# 客户端库，Redis 默认开是因为它不需要。
option(UVCPP_ENABLE_REDIS
  "Enable the Redis client (src/redis/): built-in RESP2/RESP3 over uvcpp_tcp_client, no external dependency" ON)

# 可运行示例（examples/）。默认关：它是给使用者看的，不进库本身。
option(UVCPP_BUILD_EXAMPLES "Build the examples in examples/" OFF)

# 压测靶场（bench/）。默认关，且**不进库、不进 CI**：它是量具，不是功能。
# 单开它的理由见 docs/benchmark-rig.md —— 简言之，样例里的服务每个请求都写访问日志，
# 拿它当靶场量到的是日志的价钱；这个靶场默认一个中间件都不装。
option(UVCPP_BUILD_BENCH "Build the benchmark range (bench/)" OFF)

# =========================================================================
# Web 子开关 — 仅在 UVCPP_BUILD_WEB=ON 时有效
# =========================================================================
option(UVCPP_ENABLE_ZLIB    "Enable zlib (gzip, WebSocket Per-Message Deflate)"  OFF)
option(UVCPP_ENABLE_BROTLI  "Enable brotli (br content-encoding on responses)"   OFF)
# 强制 brotli **取源码并静态链**：跳过 pkg-config 与 find_path/find_library，
# 直接走 FetchContent。发布腿传的就是它，理由两条，都会让"系统那份"成为错误选择：
#   · 链系统 `libbrotlienc.so`/`libbrotlidec.so` 会给产物添三条 DT_NEEDED
#     （enc/dec/common），与发布包的"除 libc 外无运行时依赖"直接冲突；
#   · 发现顺序是**先系统后源码**，所以"发布腿今天没事"只是因为 runner 上碰巧没装
#     libbrotli —— 哪天镜像或 msys2 装了，配置期会**静默**换成共享库。
#     zlib 那条用的 `-DCMAKE_DISABLE_FIND_PACKAGE_ZLIB=ON` 在这里不管用：它只挡
#     `find_package`，挡不住 `pkg_check_modules`。
# 与 `UVCPP_DB_SQLITE_FROM_SOURCE`（上面）是同一个形状：名字说的是"这份依赖怎么来"。
option(UVCPP_BROTLI_FROM_SOURCE
  "Fetch brotli from source and link it statically instead of using the system library" OFF)
option(UVCPP_ENABLE_OPENSSL "Enable OpenSSL (HTTPS + WSS)"                     OFF)
option(UVCPP_ENABLE_NGHTTP2 "Enable HTTP/2 via nghttp2 (needs UVCPP_ENABLE_OPENSSL; TLS+ALPN, plus opt-in cleartext h2c)" OFF)

# =========================================================================
# 特性档（profile）与兼容性判定
# =========================================================================
# UVCPP_FEATURES 是一个**便捷入口**，把下面这些零散选项按档位设好：
#
#   net       : net only
#   net-ssl   : net + OpenSSL
#   web-lite  : net + ssl + HTTP server/client（无 WS/静态/gzip/webapp）
#   web       : net + ssl + HTTP server/client + WS + 静态 + gzip
#   full      : web + webapp
#
# 留空则完全按各个 UVCPP_* 选项走（历史行为）。档位只是"一次设好几个 option"，
# 具体能不能编仍由下面 uvcpp_apply_compiler_compat()/uvcpp_apply_libuv_compat()
# 按编译器、libuv、OpenSSL、Windows 版本判定；不符合的会被关掉并打印原因。
set(UVCPP_FEATURES "" CACHE STRING
    "Feature profile: net, net-ssl, web-lite, web, full (empty = individual options)")

# 严格断言：列表里任何一项最终没开，配置期直接失败。官方二进制 CI 用它断言
# "这个包确实带了它声称的功能"，而不是静默少一个模块。
#
# 可用的名字：net, ssl, web, web-server, web-client, web-ws, web-static,
# http-compress, webapp, http2, quic, http3, yyjson, capi, db, redis。
set(UVCPP_REQUIRE_FEATURES "" CACHE STRING
    "Semicolon-separated features that must be enabled; configure fails otherwise")

# 目标 Windows 版本。官方 Win7 二进制是 0x0601；现代构建可以覆盖成 0x0A00。
if(WIN32)
  set(UVCPP_WINVER "0x000000" CACHE STRING
      "Minimum Windows version targeted (_WIN32_WINNT); 0x000000 = toolchain default, Win7 = 0x0601")
else()
  set(UVCPP_WINVER "0x000000" CACHE STRING
      "Minimum Windows version targeted (_WIN32_WINNT); unused on non-Windows")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/uvcpp_compat.cmake")
uvcpp_apply_profile()

# 编译器/OS 层面不可能的模块在这里就关掉 —— 必须在依赖 FetchContent 之前，
# 否则 VS2013 会先去 clone 一个它根本编不了的 nghttp2/nlohmann。
uvcpp_apply_compiler_compat()

# =========================================================================
# 依赖库版本覆盖
# =========================================================================
set(LLHTTP_VERSION  "release/v9.2.0" CACHE STRING "llhttp git tag to fetch")
set(ZLIB_VERSION    "v1.3.1"         CACHE STRING "zlib git tag to fetch")
set(BROTLI_VERSION  "v1.1.0"         CACHE STRING "brotli git tag to fetch")
set(OPENSSL_VERSION "openssl-3.4.0"  CACHE STRING "OpenSSL git tag to fetch")
set(NGHTTP2_VERSION "v1.70.0"        CACHE STRING "nghttp2 git tag to fetch")
set(NGTCP2_VERSION  "v1.25.0"        CACHE STRING "ngtcp2 git tag to fetch")
# 仓库在 `https://github.com/ngtcp2/nghttp3.git` —— 组织是 **ngtcp2**，不是
# nghttp2。nghttp3 与 nghttp2 同源（同一个作者、同一套代码风格），但它是为了
# QUIC 重写的另一个库：没有 TCP 那套帧层，多了 QPACK，API 完全不同。
set(NGHTTP3_VERSION "v1.18.0"        CACHE STRING "nghttp3 git tag to fetch")

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# MSVC：显式指定 /utf-8，避免按系统代码页(936/GBK)误读源码，导致中文注释末字节
# 吞掉换行符、把下一行代码并进注释（表现为“sock/all/hdrEnd 未声明”等诡异报错）。
#
# 实测（2026-09-21）src/ 下 99 个 .h 里 97 个带 BOM，另 2 个是**纯 ASCII**
# （expand/uvcpp_memory_pool_span.h、expand/uvcpp_page_allocator.h）—— 也就是说
# "含非 ASCII 又没 BOM"的头现在是 **0 个**，当年那 22 个已经全部补上了。
# 带 BOM 的那些本来就不靠这个开关。但这个开关是**目录作用域**的，
# 既不进导出集，也到不了预编译包的消费者，所以**新加的**头若含非 ASCII 又忘了
# BOM，MSVC 使用者依然会中招：那道下限只能由打包脚本兜住
# （tests/tools/package_release.py 的 copy_header）。
# `/utf-8` 是 VS2015 Update 2（cl 19.00.23918）才有的；VS2013 的 cl 会当场
# `D8021: invalid numeric argument '/utf-8'`。VS2015 RTM/Update 1 同样不认，
# 所以判的是**编译器的完整版本**，不是 MSVC_VERSION（那三个 Update 都是 1900）。
#
# VS2013 这条腿靠的是：所有含非 ASCII 的源文件带 UTF-8 BOM（见
# docs/compatibility.md）。带 BOM 的文件不需要这个开关。
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "19.0.23918")
  add_compile_options(/utf-8)
endif()

message(STATUS "UVCPP version (from header will be printed at configure)")

# try find system libuv first
find_path(LIBUV_INCLUDE_DIR uv.h)
find_library(LIBUV_LIB NAMES uv libuv)

# Windows 7 is the compatibility floor for the official legacy packages.  The
# target version is either explicit (UVCPP_WINVER) or comes from the Win7
# cross-toolchain's CMAKE_SYSTEM_VERSION=6.1.  Detect it before choosing a
# libuv tag: libuv 1.45+ uses GetSystemTimePreciseAsFileTime unconditionally,
# and a DLL that imports it cannot even be loaded on Windows 7.
set(_uvcpp_target_win7 FALSE)
if(WIN32)
  if(UVCPP_WINVER MATCHES "^0x[0-9A-Fa-f]+$" AND
     NOT UVCPP_WINVER STREQUAL "0x000000")
    math(EXPR _uvcpp_winver_num "${UVCPP_WINVER}")
    if(_uvcpp_winver_num LESS_EQUAL 1537) # 0x0601 = Windows 7
      set(_uvcpp_target_win7 TRUE)
    endif()
  elseif(UVCPP_WINVER STREQUAL "0x000000" AND
         CMAKE_TOOLCHAIN_FILE MATCHES "win7" AND
         CMAKE_SYSTEM_VERSION AND CMAKE_SYSTEM_VERSION VERSION_LESS "6.2")
    # Only the repository's Win7 cross toolchains opt in without forwarding
    # UVCPP_WINVER. Native Windows builds must pass UVCPP_WINVER themselves:
    # MSYS2/CMake can report a low CMAKE_SYSTEM_VERSION even for a modern target.
    set(_uvcpp_target_win7 TRUE)
  endif()
endif()

include(FetchContent)
# Option to build libuv from source (via FetchContent). Default OFF.
option(UVCPP_BUILD_LIBUV_FROM_SOURCE "Fetch and build libuv from source via FetchContent" OFF)

set(_uvcpp_fetch_libuv FALSE)
if(UVCPP_BUILD_LIBUV_FROM_SOURCE OR NOT LIBUV_INCLUDE_DIR OR NOT LIBUV_LIB OR NOT UVCPP_USE_SYSTEM_LIBUV)
  set(_uvcpp_fetch_libuv TRUE)
endif()

# Parse a libuv tag such as v1.40.0.  A non-version tag (a branch or a local
# FETCHCONTENT_SOURCE_DIR override) is deliberately left at -1: for Win7 we
# must not pretend that "master" is a safe version.
function(_uvcpp_libuv_version_number _version _out)
  set(${_out} -1 PARENT_SCOPE)
  if(_version MATCHES "^v?([0-9]+)[.]([0-9]+)([.]([0-9]+))?")
    set(_major ${CMAKE_MATCH_1})
    set(_minor ${CMAKE_MATCH_2})
    set(_patch 0)
    if(CMAKE_MATCH_4)
      set(_patch ${CMAKE_MATCH_4})
    endif()
    math(EXPR _num "${_major} * 10000 + ${_minor} * 100 + ${_patch}")
    set(${_out} ${_num} PARENT_SCOPE)
  endif()
endfunction()

# Default libuv git tag/branch to fetch when building from source.  Keep the
# modern default for modern targets, but make the Win7 choice automatic when
# the caller did not explicitly select a tag.  An explicit incompatible tag is
# rejected below rather than producing a DLL that fails on the target machine.
set(_uvcpp_libuv_default "v1.51.0")
if(_uvcpp_target_win7 AND NOT DEFINED LIBUV_VERSION)
  set(_uvcpp_libuv_default "v1.40.0")
endif()
set(LIBUV_VERSION "${_uvcpp_libuv_default}" CACHE STRING "libuv git tag/branch to fetch when using FetchContent")

if(_uvcpp_target_win7)
  if(_uvcpp_fetch_libuv)
    _uvcpp_libuv_version_number("${LIBUV_VERSION}" _uvcpp_libuv_num)
    if(_uvcpp_libuv_num EQUAL -1)
      message(FATAL_ERROR
        "Windows 7 target requires a numbered libuv tag. "
        "LIBUV_VERSION=${LIBUV_VERSION} cannot be checked; use -DLIBUV_VERSION=v1.40.0.")
    endif()
    if(_uvcpp_libuv_num GREATER_EQUAL 14500) # libuv 1.45.0
      message(FATAL_ERROR
        "Windows 7 target (UVCPP_WINVER=${UVCPP_WINVER}, CMAKE_SYSTEM_VERSION=${CMAKE_SYSTEM_VERSION}) "
        "cannot use LIBUV_VERSION=${LIBUV_VERSION}: libuv 1.45+ imports "
        "GetSystemTimePreciseAsFileTime, which Windows 7 does not provide. "
        "Use -DLIBUV_VERSION=v1.40.0 (the last release that supports Windows 7).")
    endif()
  endif()
endif()


# JSON 后端版本（仅 webapp 需要）。v3.11.x 是支持 C++11 的最后一条线，
# 上游从 v3.12 起要求 C++11 之外的特性。
set(NLOHMANN_JSON_VERSION "v3.11.3" CACHE STRING "nlohmann/json tag to fetch when building webapp")

# 第二个 JSON 后端的解析器版本（仅 UVCPP_ENABLE_YYJSON 需要）。0.13.0 是本仓
# 实测过的那一档（桥的输出与 nlohmann `dump()` 逐字节相同的那批语料、以及
# 状态映射那 16 条坏输入，都是在它上面量出来的）；升版本要重跑那两条判据。
set(YYJSON_VERSION "0.13.0" CACHE STRING "yyjson tag to fetch when building the yyjson backend")

# WSDL/SOAP 的 XML 后端版本（仅 UVCPP_ENABLE_WSDL 需要）。v1.14 是 C++11 兼容的
# 一档；再往上的版本对编译器/标准的要求要单独核一遍才升。
set(PUGIXML_VERSION "v1.14" CACHE STRING "pugixml tag to fetch when building the wsdl module")

# If user requests building libuv from source, or system libuv not found and user didn't opt to use system
if (_uvcpp_fetch_libuv)
  message(STATUS "Fetching libuv via FetchContent (tag=${LIBUV_VERSION})")
  FetchContent_Declare(
    libuv
    GIT_REPOSITORY https://github.com/libuv/libuv.git
    GIT_TAG ${LIBUV_VERSION}
  )
  FetchContent_MakeAvailable(libuv)
  # The tag is only a request; verify the source tree that actually arrived.
  # This catches FETCHCONTENT_SOURCE_DIR_LIBUV overrides and moving branches.
  if(_uvcpp_target_win7)
    set(_uvcpp_libuv_version_header "${libuv_SOURCE_DIR}/include/uv/version.h")
    if(EXISTS "${_uvcpp_libuv_version_header}")
      file(READ "${_uvcpp_libuv_version_header}" _uvcpp_libuv_version_text)
      set(_uvcpp_libuv_actual -1)
      set(_uvcpp_libuv_actual_major "")
      set(_uvcpp_libuv_actual_minor "")
      set(_uvcpp_libuv_actual_patch "")
      if(_uvcpp_libuv_version_text MATCHES "UV_VERSION_MAJOR[ \t]+([0-9]+)")
        set(_uvcpp_libuv_actual_major ${CMAKE_MATCH_1})
      endif()
      if(_uvcpp_libuv_version_text MATCHES "UV_VERSION_MINOR[ \t]+([0-9]+)")
        set(_uvcpp_libuv_actual_minor ${CMAKE_MATCH_1})
      endif()
      if(_uvcpp_libuv_version_text MATCHES "UV_VERSION_PATCH[ \t]+([0-9]+)")
        set(_uvcpp_libuv_actual_patch ${CMAKE_MATCH_1})
      endif()
      if(_uvcpp_libuv_actual_major MATCHES "^[0-9]+$" AND
         _uvcpp_libuv_actual_minor MATCHES "^[0-9]+$")
        if(NOT _uvcpp_libuv_actual_patch MATCHES "^[0-9]+$")
          set(_uvcpp_libuv_actual_patch 0)
        endif()
        math(EXPR _uvcpp_libuv_actual "${_uvcpp_libuv_actual_major} * 10000 + ${_uvcpp_libuv_actual_minor} * 100 + ${_uvcpp_libuv_actual_patch}")
      endif()
      if(_uvcpp_libuv_actual EQUAL -1)
        message(FATAL_ERROR "Cannot read the fetched libuv version from ${_uvcpp_libuv_version_header}.")
      elseif(_uvcpp_libuv_actual GREATER_EQUAL 14500)
        message(FATAL_ERROR
          "Fetched libuv is ${_uvcpp_libuv_actual_major}.${_uvcpp_libuv_actual_minor}.${_uvcpp_libuv_actual_patch}, "
          "but this is a Windows 7 target. Use -DLIBUV_VERSION=v1.40.0 and remove any "
          "FETCHCONTENT_SOURCE_DIR_LIBUV override pointing at a newer checkout.")
      endif()
    else()
      message(FATAL_ERROR
        "Windows 7 target has no ${_uvcpp_libuv_version_header}; cannot verify the libuv version.")
    endif()
  endif()
  # When fetched, prefer building/using the libuv target provided by libuv CMake
  set(LIBUV_INCLUDE_DIR ${libuv_SOURCE_DIR}/include)
  set(LIBUV_LIB uv)
  set(UVCPP_LIBUV_FROM_SOURCE TRUE)
  # CVE-2024-24806 (IDNA NUL termination) is fixed only in libuv 1.48; the
  # Win7 line is pinned to 1.40, so patch the fetched 1.33-1.47 source.
  uvcpp_patch_libuv()
else()
  # 这条分支的 libuv 是系统的：`uvcpp.pc` 的 `Requires: libuv` 只在它成立时才写
  # （见下面 pkg-config 那一段）。FetchContent 那条没有对应的 .pc 可依赖。
  set(UVCPP_LIBUV_FROM_SOURCE FALSE)
  if(_uvcpp_target_win7 AND LIBUV_INCLUDE_DIR)
    set(_uvcpp_system_uv_version "${LIBUV_INCLUDE_DIR}/uv/version.h")
    if(EXISTS "${_uvcpp_system_uv_version}")
      file(READ "${_uvcpp_system_uv_version}" _uvcpp_system_uv_text)
      set(_uvcpp_system_uv_major "")
      set(_uvcpp_system_uv_minor "")
      if(_uvcpp_system_uv_text MATCHES "UV_VERSION_MAJOR[ \t]+([0-9]+)")
        set(_uvcpp_system_uv_major ${CMAKE_MATCH_1})
      endif()
      if(_uvcpp_system_uv_text MATCHES "UV_VERSION_MINOR[ \t]+([0-9]+)")
        set(_uvcpp_system_uv_minor ${CMAKE_MATCH_1})
      endif()
      if(_uvcpp_system_uv_major MATCHES "^[0-9]+$" AND _uvcpp_system_uv_minor MATCHES "^[0-9]+$")
        math(EXPR _uvcpp_system_uv_num "${_uvcpp_system_uv_major} * 10000 + ${_uvcpp_system_uv_minor} * 100")
        if(_uvcpp_system_uv_num GREATER_EQUAL 14500)
          message(FATAL_ERROR
            "Windows 7 target is using system libuv ${_uvcpp_system_uv_major}.${_uvcpp_system_uv_minor}, "
            "which requires Windows 8+ for uv_clock_gettime. Use a libuv 1.40 build or "
            "-DUVCPP_BUILD_LIBUV_FROM_SOURCE=ON -DLIBUV_VERSION=v1.40.0.")
        endif()
      endif()
    else()
      message(WARNING
        "Windows 7 target: cannot read system libuv version from ${_uvcpp_system_uv_version}; "
        "the post-build import check will still reject Win8+ imports.")
    endif()
  endif()
endif()

# =========================================================================
# Web 模块依赖下载
# =========================================================================
if(UVCPP_BUILD_WEB)
  # -------------------------------------------------------------------
  # llhttp — HTTP 解析器, WEB=ON 时必须下载
  # -------------------------------------------------------------------
  # llhttp 只在 `BUILD_SHARED_LIBS` 或它自己的 `BUILD_STATIC_LIBS` 为 ON 时才建
  # `llhttp::llhttp` 这个别名（_local_deps/llhttp/CMakeLists.txt:82-100），而它的
  # BUILD_STATIC_LIBS 默认是 OFF。少了这句，`BUILD_SHARED_LIBS=OFF` 的树上配置阶段
  # 就会死在下面第 590 行附近的 `target_link_libraries(uvcpp ... llhttp::llhttp)`。
  # 必须在 FetchContent_MakeAvailable 之前：llhttp 里用的是 option()，缓存里已经
  # 有这条时 option 不会再动它。
  # 这条以前是靠手工在缓存里设 BUILD_STATIC_LIBS=ON 绕过去的 —— 于是「静态链依赖」
  # 这个配置从零复现不出来，发布产物成了不可复现的。
  if(NOT BUILD_SHARED_LIBS)
    set(BUILD_STATIC_LIBS ON CACHE BOOL "Build static libraries (.lib/.a)" FORCE)
  endif()

  message(STATUS "Fetching llhttp via FetchContent (tag=${LLHTTP_VERSION})")
  FetchContent_Declare(
    llhttp
    GIT_REPOSITORY  https://github.com/nodejs/llhttp.git
    GIT_TAG         ${LLHTTP_VERSION}
    GIT_SHALLOW     TRUE
  )
  FetchContent_MakeAvailable(llhttp)
  message(STATUS "llhttp integrated (tag=${LLHTTP_VERSION})")

  # -------------------------------------------------------------------
  # zlib
  # -------------------------------------------------------------------
  if(UVCPP_ENABLE_ZLIB)
    find_package(ZLIB QUIET)
    if(ZLIB_FOUND)
      message(STATUS "Using system zlib ${ZLIB_VERSION_STRING}")
    else()
      message(STATUS "Fetching zlib via FetchContent (tag=${ZLIB_VERSION})")
      FetchContent_Declare(
        zlib
        GIT_REPOSITORY  https://github.com/madler/zlib.git
        GIT_TAG         ${ZLIB_VERSION}
        GIT_SHALLOW     TRUE
      )
      # 这里**不能**用 FetchContent_MakeAvailable：它等价于
      # add_subdirectory(<src> <bin>)，会把 zlib 自己的 install 规则一并登记。
      # 而 zlib 的规则用的是**配置期**的绝对前缀（本机是
      # `C:/Program Files (x86)/uvcpp`，与 `cmake --install --prefix` 无关），
      # 症状有两个，都实测过：
      #   1. `cmake --install <tree> --prefix X` 除了装到 X，还会把
      #      zlib.h / zconf.h / zlib.lib / zlibstatic.lib / zlib1.dll 装进那个
      #      绝对目录 —— 安装污染到请求的前缀之外；
      #   2. 只编了 uvcpp 这一个目标（`--target uvcpp`，zlib1.dll 没被编出来）时
      #      `file INSTALL cannot find ".../Release/zlib1.dll"`，**整个安装中断**，
      #      连 uvcpp.lib 都装不上（前面 libuv/llhttp 已经装进去了，是个半截安装）。
      # EXCLUDE_FROM_ALL（CMake 3.25+）会把子目录的 install 规则一起排除；目标
      # 本身照样能被我们的链接依赖拉起来（uvcpp 显式链 zlibstatic）。3.20~3.24
      # 上这个参数不影响 install 规则，退回旧行为，不会更糟。
      # zlib 自己的 CMakeLists 把 `ZLIB_BUILD_EXAMPLES` **默认成 ON**，那一支里
      # 除了编 example/minigzip，还有一句 `add_test(example example)`
      # （v1.3.1 的 CMakeLists.txt:8 与 :200-203）。我们这条支路只在**没有系统
      # zlib** 的平台上走，而 `EXCLUDE_FROM_ALL` 让 example 这个可执行文件从来
      # 没被编出来 —— 于是 ctest 名册里多出一条永远不会 Run 的 `example`，
      # 把 windows 的 ssl/web 两个 job 判红（Ubuntu/macOS 有系统 zlib，走的是
      # 上面的 find_package 分支，不经过这里，所以只有 Windows 上看得见）。
      #
      # 必须在 `add_subdirectory` **之前**：zlib 里用的是 `option()`，缓存里
      # 已经有这个条目时 option 不会再动它。关掉的只是它的示例程序，库照编。
      set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "Enable Zlib Examples" FORCE)
      FetchContent_GetProperties(zlib)
      if(NOT zlib_POPULATED)
        FetchContent_Populate(zlib)
        # zlib's install rules assume a shared zlib and fail on a static build
        # with "file INSTALL cannot find .../zlib.dll". We install zlib.h/zconf.h
        # ourselves below; skip zlib's own install rules in this subdirectory.
        set(CMAKE_SKIP_INSTALL_RULES TRUE)
        add_subdirectory(${zlib_SOURCE_DIR} ${zlib_BINARY_DIR} EXCLUDE_FROM_ALL)
        set(CMAKE_SKIP_INSTALL_RULES FALSE)
        # CMake 4.5 的 FindOpenSSL 会给 `OpenSSL::Crypto` / `OpenSSL::SSL` 的
        # link interface 挂 `ZLIB::ZLIB`（系统 OpenSSL 本身依赖 zlib）。取源码
        # 那条支路只建了 `zlib` / `zlibstatic`，没有 `ZLIB::ZLIB` —— 于是配置期
        # 直接报 "The link interface of target OpenSSL::Crypto contains
        # ZLIB::ZLIB but the target was not found"。补一个别名，让两条支路
        # 对 OpenSSL 是同一个形状。
        if(NOT TARGET ZLIB::ZLIB)
          if(TARGET zlibstatic)
            add_library(ZLIB::ZLIB ALIAS zlibstatic)
          elseif(TARGET zlib)
            add_library(ZLIB::ZLIB ALIAS zlib)
          endif()
        endif()
      endif()
      # 给下面的 install 规则用：这条支路取过源码 ⇒ 头得由我们随包发出去。
      # **不能用 `DEFINED zlib_SOURCE_DIR` 当开关** —— 那是 FetchContent 写进
      # 缓存的 `zlib_SOURCE_DIR:STATIC`，一旦某次配置走过这里就一直在，后来翻回
      # 上面那条系统 zlib 支路也照样"defined"，会装出一份陈旧的 zlib.h（源码目录
      # 被清掉时还会让整个 install 中断）。普通变量每次配置重新算，不会残留。
      set(UVCPP_ZLIB_FROM_SOURCE TRUE)
      message(STATUS "zlib integrated (tag=${ZLIB_VERSION})")
    endif()
  endif()

  # -------------------------------------------------------------------
  # brotli
  # -------------------------------------------------------------------
  # 只用它的**编码器与解码器**（`libbrotlienc` / `libbrotlidec`，两者都依赖
  # `libbrotlicommon`），而且只从 `src/web/uvcpp_http_compress.cpp` 里用 —— 头文件
  # 是 `.cpp` 私有的，**公共头一个 brotli 类型都不出现**（与 zlib 那条完全不同：
  # `uvcpp_ws_parser.h` 是公开且会被安装的头，它在 `#if UVCPP_ZLIB_ENABLE` 里直接
  # `#include <zlib.h>`，所以才要 PUBLIC 链接 + 随包发头）。这里都不需要：
  # 共享库靠 DT_NEEDED 带走，静态库的使用者自己把 `-lbrotlienc -lbrotlidec` 接上。
  if(UVCPP_ENABLE_BROTLI)
    # 下面这一段是**系统**那条支路。`UVCPP_BROTLI_FROM_SOURCE=ON`（发布腿传的就是它）
    # 时它一步都不走 —— 不是"找到了也偏不用"，而是**连发现都不调用**。理由是
    # find_path/find_library 的结果会写进 cache：调用过一次，`UVCPP_BROTLI_INCLUDE_DIR`
    # 之类就一直留在那棵树里，同一棵树翻开关时会把上一轮的答案漏过来。所以下面每个
    # "找到系统那份"的判据都**显式**带上 `NOT UVCPP_BROTLI_FROM_SOURCE`，而不是
    # 指望"没调用=没找到"。
    if(NOT UVCPP_BROTLI_FROM_SOURCE)
      # 先 pkg-config（发行版的标准装法），再 find_path/find_library 兜底
      # （Windows 的 vcpkg / MSYS2 前缀、以及 Conan 那种只给路径的布局都落在这里：
      # 它们不一定带 .pc，但一定有 `brotli/encode.h` 与那一对库）。
      find_package(PkgConfig QUIET)
      if(PkgConfig_FOUND)
        pkg_check_modules(BROTLIENC QUIET IMPORTED_TARGET libbrotlienc)
        pkg_check_modules(BROTLIDEC QUIET IMPORTED_TARGET libbrotlidec)
      endif()
    endif()

    if(NOT UVCPP_BROTLI_FROM_SOURCE AND TARGET PkgConfig::BROTLIENC AND TARGET PkgConfig::BROTLIDEC)
      set(UVCPP_BROTLI_LIBS PkgConfig::BROTLIENC PkgConfig::BROTLIDEC)
      message(STATUS "Using system brotli via pkg-config (${BROTLIENC_VERSION})")
    else()
      if(NOT UVCPP_BROTLI_FROM_SOURCE)
        find_path(UVCPP_BROTLI_INCLUDE_DIR NAMES brotli/encode.h)
        find_library(UVCPP_BROTLIENC_LIB NAMES brotlienc libbrotlienc brotlienc-static libbrotlienc-static)
        find_library(UVCPP_BROTLIDEC_LIB NAMES brotlidec libbrotlidec brotlidec-static libbrotlidec-static)
      endif()
      # 后半个判据挡的是"同一棵树里上一轮发现过系统 brotli、cache 里还留着那几条
      # 路径"的情形：那时 `find_path/find_library` 一次都没调用，三个变量却是有值的。
      # 发布腿每次都是新树，撞不上；本机翻开关时会撞上。
      if(NOT UVCPP_BROTLI_FROM_SOURCE AND UVCPP_BROTLI_INCLUDE_DIR AND UVCPP_BROTLIENC_LIB AND UVCPP_BROTLIDEC_LIB)
        set(UVCPP_BROTLI_LIBS ${UVCPP_BROTLIENC_LIB} ${UVCPP_BROTLIDEC_LIB})
        set(UVCPP_BROTLI_INCLUDE_DIRS ${UVCPP_BROTLI_INCLUDE_DIR})
        message(STATUS "Using system brotli (${UVCPP_BROTLIENC_LIB})")
      else()
        message(STATUS "Fetching brotli via FetchContent (tag=${BROTLI_VERSION})")
        # 这里用 `FetchContent_Populate` + `add_subdirectory(... EXCLUDE_FROM_ALL)`，
        # 但**理由与 zlib 那条不一样**（别看串了）：brotli 自己有
        # `BROTLI_BUNDLED_MODE`，在"有父目录"时它默认 ON，于是它一条 install
        # 规则都不登记（v1.1.0 的 CMakeLists.txt:35-46 决定默认值、:180-201 是
        # 那个 `if(NOT BROTLI_BUNDLED_MODE)`）—— 所以"污染 --prefix"那条对它
        # 不成立。需要 `EXCLUDE_FROM_ALL` 的是另外两样：它的命令行工具
        # `add_executable(brotli ...)`（:170，默认会编）与它的测试目标。
        # 测试另外还要 `BROTLI_DISABLE_TESTS`：光靠 EXCLUDE_FROM_ALL 挡不住
        # `add_test()` 进 ctest 名册（zlib 那条踩过一模一样的坑，见上面）。
        set(BROTLI_DISABLE_TESTS ON CACHE BOOL "Disable brotli tests" FORCE)
        FetchContent_Declare(
          brotli
          GIT_REPOSITORY  https://github.com/google/brotli.git
          GIT_TAG         ${BROTLI_VERSION}
          GIT_SHALLOW     TRUE
        )
        # ⚠️ **必须把 BUILD_SHARED_LIBS 压成 OFF**（理由与 nghttp2 那条同一个，
        # 见下面 `uvcpp_nghttp2_configure` 那段）：上游是
        # `option(BUILD_SHARED_LIBS "Build shared libraries" ON)`（v1.1.0 的
        # `CMakeLists.txt:13`）—— **默认就是 ON**，而它又是全局的、随使用者的缓存变化。
        # 不压的后果只有 Windows 上现形：`brotlienc` 变成一个 **DLL**，
        # `$<TARGET_FILE:brotlienc>` 于是求值成 `brotlienc.dll`，把它写进
        # `target_link_libraries` 就是
        #   brotlienc.dll : fatal error LNK1107: invalid or corrupt file
        # （MSVC 只接受 `.lib` —— 静态库或导入库）。把 `.so` 的路径丢给链接器在 Linux 上
        # 是合法的，所以本机与 Ubuntu 腿**全绿**、只有 MSVC 红。
        # 顺带也是刻意的：链 DLL 会让用我们库的人多两个运行时依赖
        # （`brotlienc.dll` / `brotlidec.dll`），nghttp2 那条明确选过"静态是刻意的，
        # packager 的 DLL 清单一行都不用改"。
        # 上游 `cmake_minimum_required(VERSION 3.15)` ⇒ CMP0077 是 NEW ⇒ **普通变量**
        # 就压得住它的 `option()`，不用 `... CACHE ... FORCE`、也就不污染根 cache。
        # 用 function 缩作用域（照 nghttp2 那条抄），免得改掉根作用域的 BUILD_SHARED_LIBS。
        function(uvcpp_brotli_add_subdir)
          set(BUILD_SHARED_LIBS OFF)
          add_subdirectory(${brotli_SOURCE_DIR} ${brotli_BINARY_DIR} EXCLUDE_FROM_ALL)
        endfunction()
        FetchContent_GetProperties(brotli)
        if(NOT brotli_POPULATED)
          FetchContent_Populate(brotli)
          uvcpp_brotli_add_subdir()
        endif()
        # 「没压住」必须**当场**红，不能拖到链接期 —— 那时看到的是
        # `brotlienc.dll : LNK1107`、指向我们自己写的 `target_link_libraries`，
        # 看着像我们把库名写错了。与 quic/http3/capi/yyjson 那几段"开了开关但什么都
        # 没建出来"是同一条教训：**没测**必须表现为失败。
        if(NOT TARGET brotlienc OR NOT TARGET brotlidec OR NOT TARGET brotlicommon)
          message(FATAL_ERROR
            "取源码的 brotli 没有建出 brotlienc/brotlidec/brotlicommon 三个目标 —— "
            "上游改了目标名或者改了目录结构。")
        endif()
        foreach(_brotli_t brotlienc brotlidec brotlicommon)
          get_target_property(_brotli_ty ${_brotli_t} TYPE)
          if(NOT _brotli_ty STREQUAL "STATIC_LIBRARY")
            message(FATAL_ERROR
              "取源码的 brotli 建出来的 ${_brotli_t} 类型是 ${_brotli_ty}，不是 "
              "STATIC_LIBRARY —— BUILD_SHARED_LIBS 没压住（CMP0077 变成 OLD 了？），"
              "或者上游把目标改成了别的东西。链 DLL 的路径在 MSVC 上是 "
              "LNK1107（invalid or corrupt file）。")
          endif()
        endforeach()
        unset(_brotli_t)
        unset(_brotli_ty)
        # 1.1.0 起的 target 名；别名 `Brotli::brotlienc` 是它自己给的，
        # `uvcpp_http_compress.cpp` 只 `#include <brotli/encode.h>`，不关心叫法。
        # **三个都要列**：静态链法下面 `$<TARGET_FILE:brotlienc>` 只给 enc 那一份
        # 归档，`brotlicommon` 里的符号（`BrotliEnsureCapacity` 那一族）不会自己跟过来
        # —— 共享那条支路以前是"碰巧对"的（`.so` 自带 `NEEDED` 记着 brotlicommon）。
        set(UVCPP_BROTLI_LIBS brotlienc brotlidec brotlicommon)
        # 这个变量问的是「**取过源码没有**」，不是「`UVCPP_BROTLI_FROM_SOURCE` 开着没有」
        # —— 选项开着固然走到这里，选项关着而系统那份没找到时也走这里（下同）。
        # 值一样，所以这里置普通变量去压同名的 cache 条目不会打架；下面链接段按它
        # 选 `$<TARGET_FILE:...>`（路径形式，不带使用要求）。
        set(UVCPP_BROTLI_FROM_SOURCE TRUE)
        # include 目录**必须显式给**：下面链接用的是 `$<TARGET_FILE:...>`（求值成
        # 路径字符串，理由见 install(EXPORT) 那段的长注释），它**不带使用要求** ——
        # 而按目标名链接本来会把 `brotlienc` 的 `INTERFACE_INCLUDE_DIRECTORIES`
        # 一并带过来。少了这一行，取源码这条支路在**本机照样编得过**：系统的
        # `libbrotli-dev` 让 `/usr/include/brotli/encode.h` 落在**编译器的默认搜索
        # 路径**里（`-M` 一查就看见它解析去了 /usr/include，而不是 FetchContent 的
        # 那份），MSVC 上前提不成立，直接 `error C1083: Cannot open include file:
        # 'brotli/encode.h'`。⭐ 下面链接那段注释里那条"把系统 brotli 藏起来"的配方
        # （`CMAKE_IGNORE_PATH`）只骗得过 CMake 的 `find_*`、**骗不过编译器的默认
        # 搜索路径**，所以本机验证要看 `-M` 解析出的**实际路径**，不能只看"编过了"。
        set(UVCPP_BROTLI_INCLUDE_DIRS ${brotli_SOURCE_DIR}/c/include)
        message(STATUS "brotli integrated (tag=${BROTLI_VERSION})")
      endif()
    endif()
  endif()

endif()

# =========================================================================
# OpenSSL 依赖 —— **刻意不在上面那个 if(UVCPP_BUILD_WEB) 里**
# =========================================================================
# 这段原先嵌在 web 块内部，那是个 bug：`src/ssl/` 的编译只受
# `UVCPP_ENABLE_OPENSSL` 控制（见下面的排除规则），与 web 无关；net 层的
# `uvcpp_tcp_client::enable_tls()` 也直接用 OpenSSL。于是
# `-DUVCPP_ENABLE_OPENSSL=ON -DUVCPP_BUILD_WEB=OFF` 这个组合会**把 ssl 编进去、
# 却从不定义 `UVCPP_SSL_LIBS`** —— 而 `UVCPP_SSL_LIBS` 为空时，下面那句
# `target_link_libraries(<t> PRIVATE ${UVCPP_SSL_LIBS})` 展开成
# `target_link_libraries(<t> PRIVATE)`，一个**静默的空操作**：配置期一声不响，
# 报错拖到链接期。症状还分平台 —— Linux 上系统 OpenSSL 头在默认搜索路径里，
# 所以是**编译过、链接炸**；MinGW/MSVC 上没有默认路径，是**编译炸**。
#
# QUIC 要求的正是"net 层 + SSL + web 关闭"这个组合（它住在 net 层），所以这段
# 必须待在 web 块外面。
#
# **位置**：紧跟在上面 web 块的 `endif()` 之后，而不是提到文件顶层 ——
# `if(UVCPP_BUILD_WEB)` 块本身不能整个上提：llhttp 必须仍挂在 web 下，它里面那条
# `set(BUILD_STATIC_LIBS ON CACHE BOOL … FORCE)` 是 llhttp 的钉子（nghttp2 也读
# `BUILD_STATIC_LIBS`），上提会往每个非 web 树的根 cache 里写一条 ON。这一段净
# 长度不变，所以紧随其后的"SSL 模块源文件"块位置不动；但**本文件后面所有行号
# 会随 QUIC 那一大段变大**。仓库里约 39 处文档与脚本按 `CMakeLists.txt:NNN`
# 引用它，改本文件时**必须逐个按内容重校**（`check_doc_lines.py` 只锁 `src/`
# 下的引用，这一类它一条都不判；实测已烂过一轮：2026-09-29 修正 39 处，其中 34 处早于 QUIC）。
if(UVCPP_ENABLE_OPENSSL)
  # CMake 4.5 的 FindOpenSSL 会引用 `ZLIB::ZLIB`（见上面 zlib 那段）。
  # web 关掉、只开 QUIC 的树上 zlib 块根本没跑，这里补一次查找；找不到也
  # 不报 —— 下面 OpenSSL 若真引用它，CMake 自己会把错报在 find_package 上。
  if(NOT TARGET ZLIB::ZLIB)
    find_package(ZLIB QUIET)
  endif()

  # Try system OpenSSL first, then FetchContent as fallback
  find_package(OpenSSL QUIET)
  if(OPENSSL_FOUND)
    message(STATUS "Using system OpenSSL ${OPENSSL_VERSION}")
    set(UVCPP_SSL_LIBS OpenSSL::SSL OpenSSL::Crypto)
  else()
    # FetchContent for OpenSSL is complex (requires Perl for config).
    # On Windows, prefer installing via vcpkg or pre-built binaries.
    message(WARNING "System OpenSSL not found. Install OpenSSL or use vcpkg.")
    message(WARNING "  vcpkg: vcpkg install openssl:x64-windows")
    message(WARNING "  Or download from https://slproweb.com/products/Win32OpenSSL.html")
    set(UVCPP_ENABLE_OPENSSL OFF)
  endif()
endif()

# =========================================================================
# SSL 模块源文件
# =========================================================================
if(UVCPP_ENABLE_OPENSSL)
  file(GLOB SSL_SRC_FILES "${CMAKE_SOURCE_DIR}/src/ssl/*.h" "${CMAKE_SOURCE_DIR}/src/ssl/*.cpp")
  source_group("ssl" FILES ${SSL_SRC_FILES})
endif()

# =========================================================================
# HTTP/2 模块源文件
# =========================================================================
if(UVCPP_ENABLE_NGHTTP2)
  # CONFIGURE_DEPENDS：新加一个 .cpp 不重新 configure 就不会被编进去，而
  # 「编过了」和「编了这个文件」在这里长得一模一样（这个坑本批已经踩过一次）。
  file(GLOB HTTP2_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/http2/*.h" "${CMAKE_SOURCE_DIR}/src/http2/*.cpp")
  source_group("http2" FILES ${HTTP2_SRC_FILES})
endif()

# =========================================================================
# nghttp2 —— HTTP/2 后端
# =========================================================================
# 本库的 HTTP/2 有两条腿:TLS 上经 ALPN 协商,明文上经先验知识判前言(两者都见
# docs/http2-status.md)。**明文那条腿本身不需要 OpenSSL**,但整块 h2 模块与 TLS
# 那条腿是同一份代码、同一个开关,所以这里仍然按"没有 OpenSSL 就没有 h2"处理:
# 强制关掉并出声,而不是留一个链得上、跑不起来的配置。
if(UVCPP_ENABLE_NGHTTP2 AND NOT UVCPP_ENABLE_OPENSSL)
  message(WARNING
    "UVCPP_ENABLE_NGHTTP2=ON 需要 UVCPP_ENABLE_OPENSSL=ON(h2 模块与 TLS 那条腿"
    "共用一份代码;明文 h2c 虽不需要 OpenSSL,但整块仍挂在它之后)。已强制关闭 nghttp2。")
  set(UVCPP_ENABLE_NGHTTP2 OFF)
endif()

# h2 层复用的请求/响应类型(`uvcpp_http_request` / `uvcpp_http_response`)住在 web
# 模块里 —— 关掉 web 就不会有它们,于是 h2 连编都编不过。同样是强制关 + 出声。
if(UVCPP_ENABLE_NGHTTP2 AND NOT UVCPP_BUILD_WEB)
  message(WARNING
    "UVCPP_ENABLE_NGHTTP2=ON 需要 UVCPP_BUILD_WEB=ON(HTTP/2 复用 web 模块的"
    "请求/响应类型)。已强制关闭 nghttp2。")
  set(UVCPP_ENABLE_NGHTTP2 OFF)
endif()

if(UVCPP_ENABLE_NGHTTP2)
  # 必须用 function 造作用域:下面那批是**普通变量**,靠 CMP0077=NEW 压住 nghttp2
  # 自己的 option() —— 同名普通变量在场时 option() 不写 cache。**没被压住的开关
  # 仍会以默认值写进根 cache**(实测那批是 11 条),所以才要把开关名逐个点一遍;
  # 而 cmake_dependent_option 是例外,它内部那条 `set(... CACHE ... FORCE)` 无视
  # CMP0077,BUILD_TESTING 必然落进根 cache —— 只是值被我们压成了 OFF。
  # 压不到的是 find_package / check_* 的内部量(PC_* / LIBXML2_* / HAVE_* / ...),
  # 那是缓存机制本身,不是 nghttp2 的选择。本项目测试靠 enable_testing() +
  # UVCPP_BUILD_TESTS 注册,与 BUILD_TESTING 无关(实测 h2 树 684 条 vs 对照 630 条)。
  #
  # 静态是刻意的:链 nghttp2_static 之后 uvcpp.dll 不新增任何运行时依赖,
  # packager 的 DLL 清单一行都不用改。BUILD_SHARED_LIBS 是全局的、随使用者的
  # 缓存变化,所以必须显式压 OFF;而 BUILD_STATIC_LIBS 是**另一个独立开关**
  # (默认 OFF),两个都要设,否则一个库都不建 —— 这是现场核源码才发现的,
  # 它并不是从 BUILD_SHARED_LIBS 派生的。
  function(uvcpp_nghttp2_configure)
    set(ENABLE_LIB_ONLY    ON)
    set(ENABLE_APP         OFF)
    set(ENABLE_HPACK_TOOLS OFF)
    set(ENABLE_EXAMPLES    OFF)
    set(ENABLE_FAILMALLOC  OFF)
    set(ENABLE_DOC         OFF)
    set(BUILD_SHARED_LIBS  OFF)
    set(BUILD_STATIC_LIBS  ON)
    set(BUILD_TESTING      OFF)
    # 下面这批取值就是上游默认值,压它们纯粹是为了不让它们写进根 cache。
    set(ENABLE_WERROR      OFF)
    set(ENABLE_DEBUG       OFF)
    set(ENABLE_THREADS     ON)
    set(ENABLE_HTTP3       OFF)
    set(ENABLE_STATIC_CRT  OFF)
    set(WITH_LIBXML2       OFF)
    set(WITH_JEMALLOC      OFF)
    set(WITH_MRUBY         OFF)
    set(WITH_NEVERBLEED    OFF)
    set(WITH_LIBBPF        OFF)
    set(WITH_WOLFSSL       OFF)

    # PIC 必须在**建目标之前**定好 —— 属性是 add_library 那一刻初始化的。
    # 设在这里而不是根作用域:function 作用域只罩住 nghttp2 子树,
    # 我们自己的静态库不受影响。理由见下面那段。
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    FetchContent_GetProperties(nghttp2)
    if(NOT nghttp2_POPULATED)
      FetchContent_Populate(nghttp2)
      add_subdirectory(${nghttp2_SOURCE_DIR} ${nghttp2_BINARY_DIR} EXCLUDE_FROM_ALL)
    endif()
  endfunction()

  # 与 zlib 同样**不能**用 FetchContent_MakeAvailable:它等价于 add_subdirectory,
  # 会把 nghttp2 自己的 install 规则(nghttp2Config.cmake / nghttp2Targets.cmake /
  # libnghttp2.pc)一并登记,污染 `cmake --install`。EXCLUDE_FROM_ALL 一起排除,
  # 而目标照样能被下面的链接依赖拉起来。
  FetchContent_Declare(
    nghttp2
    GIT_REPOSITORY https://github.com/nghttp2/nghttp2.git
    GIT_TAG        ${NGHTTP2_VERSION}
    GIT_SHALLOW    TRUE
  )
  uvcpp_nghttp2_configure()

  # nghttp2 是本工程里**唯一被强制静态**的依赖（见上面那个 function 里的
  # `BUILD_SHARED_LIBS OFF` + `BUILD_STATIC_LIBS ON`），而 CMake 给静态库初始化
  # 的 PIC 默认值是 OFF ⇒ 在 Linux 上编出来的 libuvcpp.so 链不上它：
  #
  #   /usr/bin/ld: libnghttp2.a(nghttp2_session.c.o): relocation R_X86_64_PC32
  #   against symbol `nghttp2_enable_strict_preface' can not be used when making
  #   a shared object; recompile with -fPIC
  #
  # 另外两个依赖看不出这条：llhttp 是 **shared**（所以 CI 要拷 llhttp.dll），
  # libuv 在 CI 上走系统包。而 PE 与 Mach-O 根本没有这个约束 —— 所以它**只在
  # Linux 上红**，本机 Windows 复现不了，macOS 那条腿实测也是绿的。
  #
  # 用 `CMAKE_POSITION_INDEPENDENT_CODE` 而不是事后 `set_target_properties`:
  # 前者按名字无关的方式给子树里每个目标初始化属性,上游改库目标名也不会静默失效
  # (库目标名漂移过 —— `lib/CMakeLists.txt:128` 是 `add_library(nghttp2 ALIAS
  # ${LIB_SELECTED})`,而 `release.yml` 对整棵树用的就是这个变量)。
  #
  # 下面这条不是仪式:属性在 MSVC 上照样读得回来(只是生成器不吐 /fPIC),
  # 所以它**在本机就能验**;真失效时会在 configure 阶段响亮地停下来,
  # 而不是等 Linux 的链接器来说话。
  if(NOT TARGET nghttp2_static)
    message(FATAL_ERROR
      "nghttp2 没建出 nghttp2_static —— BUILD_SHARED_LIBS/BUILD_STATIC_LIBS 没压住,"
      "或者上游改了库目标名")
  endif()
  get_target_property(_uvcpp_nghttp2_pic nghttp2_static POSITION_INDEPENDENT_CODE)
  if(NOT _uvcpp_nghttp2_pic)
    message(FATAL_ERROR
      "nghttp2_static 的 POSITION_INDEPENDENT_CODE 没生效(=${_uvcpp_nghttp2_pic}) —— "
      "Linux 上 libuvcpp.so 会链不上它")
  endif()

  message(STATUS "nghttp2 integrated (tag=${NGHTTP2_VERSION}, static)")
endif()

# =========================================================================
# QUIC 传输层 —— ngtcp2 后端
# =========================================================================
# 三条守卫，顺序是**load-bearing** 的：先"有没有 OpenSSL"，再"有没有 net 层"，
# 最后才是"那份 OpenSSL 带不带 QUIC API"（这条要用上一条的结果去探）。
#
# 全部照仓库既有的"静默降级链"风格：`set(UVCPP_ENABLE_QUIC OFF)` 是**普通变量**，
# 不是 cache 写。于是 `CMakeCache.txt` 里仍然是 `UVCPP_ENABLE_QUIC:BOOL=ON` ——
# 这正是 h2 job 要**三道**门禁的原因（cache、configure 日志、用例是否真注册），
# 也是下面那句 `Including quic module in build` 存在的理由：CI 要 grep 它。
#
# 位置也是 load-bearing 的：这几条必须**早于** `_uvcpp_literal01` 那一批（本文件
# 后面），否则生成头里写 1 而编译定义写 0，第一个 TU 就 `#error`。
if(UVCPP_ENABLE_QUIC AND NOT UVCPP_ENABLE_OPENSSL)
  message(WARNING
    "UVCPP_ENABLE_QUIC=ON 需要 UVCPP_ENABLE_OPENSSL=ON（QUIC 建在 TLS 1.3 上，"
    "ALPN 是 TLS 扩展，没有明文 QUIC 这回事）。已强制关闭 quic。")
  set(UVCPP_ENABLE_QUIC OFF)
endif()

if(UVCPP_ENABLE_QUIC AND NOT UVCPP_BUILD_NET)
  message(WARNING
    "UVCPP_ENABLE_QUIC=ON 需要 UVCPP_BUILD_NET=ON（QUIC 是 net 层的一条链路协议，"
    "并且复用 src/net/uvcpp_net_read.h 的 net_read_result 事件契约）。已强制关闭 quic。")
  set(UVCPP_ENABLE_QUIC OFF)
endif()

# Redis 客户端建在 `uvcpp_tcp_client` 上，没有 net 就没有传输。
#
# 与上面 quic/capi 那几条同形：`set(... OFF)` 是**普通变量**、不是 cache 写，
# 所以 `CMakeCache.txt` 里仍然是 `UVCPP_ENABLE_REDIS:BOOL=ON` —— 下面排除块里
# 那句 `Excluding redis module from build` 才是可观测面（CI 与测试都 grep 它）。
#
# 位置同样必须早于 `_uvcpp_literal01` 那一批与 `REDIS_SRC_FILES` 那个 GLOB。
if(UVCPP_ENABLE_REDIS AND NOT UVCPP_BUILD_NET)
  message(WARNING
    "UVCPP_ENABLE_REDIS=ON 需要 UVCPP_BUILD_NET=ON（Redis 客户端把 RESP 跑在 "
    "uvcpp_tcp_client 上，没有 net 模块就没有传输层）。已强制关闭 redis。")
  set(UVCPP_ENABLE_REDIS OFF)
endif()

# -------------------------------------------------------------------------
# OpenSSL 有没有 QUIC API —— **判据必须和 ngtcp2 自己的一致**
# -------------------------------------------------------------------------
# 这一段的顺序是照着 ngtcp2 的 `CMakeLists.txt` 抄的，不是随手写的：它**先**查
# `SSL_provide_quic_data`，**只有它不存在时**才查 `SSL_set_quic_tls_cbs`；前者为真
# 走 quictls/LibreSSL 分支（`HAVE_QUICTLS`），后者为真才是 mainline OpenSSL ≥ 3.2
# （`HAVE_OSSL`）。这个分支决定它**建哪个 crypto 目标**：
#
#   HAVE_OSSL   ⇒ ngtcp2_crypto_ossl_static    ← 我们链的就是这个
#   HAVE_QUICTLS⇒ ngtcp2_crypto_quictls_static ← 目标名不同
#
# 所以"只查 SSL_set_quic_tls_cbs"是错的：quictls 树上它可能也为真，于是预检放行，
# 然后去链一个**从没被建出来**的目标。这里复刻它的顺序，判据才和它一致。
#
# **不要**用 `OPENSSL_VERSION` 做版本比较：本文件上面把它钉成了一个 cache STRING
# （值是 git tag，如 `openssl-3.4.0`），而 FindOpenSSL 在**同名**上设的是普通变量；
# OpenSSL 没找到时比的是 tag 解析出来的 `0.4.0`，`VERSION_LESS 3.2` 恒真。用
# `check_symbol_exists` + 自己的 `UVCPP_` 前缀缓存名，既躲开撞名，又不会把一个
# "打了 QUIC 补丁的 3.0" 误判掉（那种树 ngtcp2 是收的）。
if(UVCPP_ENABLE_QUIC)
  include(CheckSymbolExists)
  include(CMakePushCheckState)
  cmake_push_check_state()
  set(CMAKE_REQUIRED_INCLUDES  "${OPENSSL_INCLUDE_DIR}")
  set(CMAKE_REQUIRED_LIBRARIES "${OPENSSL_LIBRARIES}")
  if(WIN32)
    # 同 ngtcp2：静态 libcrypto 直接调 Cert*/BCrypt 系列，探测链接时得带上。
    list(APPEND CMAKE_REQUIRED_LIBRARIES ws2_32 bcrypt crypt32)
  endif()
  check_symbol_exists(SSL_provide_quic_data "openssl/ssl.h"
                      UVCPP_OPENSSL_HAS_QUIC_PROVIDE)
  if(NOT UVCPP_OPENSSL_HAS_QUIC_PROVIDE)
    check_symbol_exists(SSL_set_quic_tls_cbs "openssl/ssl.h"
                        UVCPP_OPENSSL_HAS_QUIC_CBS)
  endif()
  cmake_pop_check_state()

  # 要的是"mainline、且带 QUIC API"这一格：没有 provide、但有 cbs。
  # 另外两格（有 provide ⇒ quictls 分支；两个都没有 ⇒ 完全没有 QUIC API）都关掉。
  if(UVCPP_OPENSSL_HAS_QUIC_PROVIDE OR NOT UVCPP_OPENSSL_HAS_QUIC_CBS)
    message(WARNING
      "UVCPP_ENABLE_QUIC=ON 需要一份**带 QUIC API 的 mainline OpenSSL ≥ 3.2**，"
      "而找到的那份不满足（头在 ${OPENSSL_INCLUDE_DIR}）。\n"
      "  为什么非 3.2 不可：libngtcp2 在它自己的 configure 期就会因为缺 "
      "SSL_set_quic_tls_cbs 而 FATAL_ERROR，而且我们要链的 ngtcp2_crypto_ossl_static "
      "根本不会被建出来。\n"
      "  怎么修：编一份 3.2+ 到某个前缀，再把它指过来 ——\n"
      "    cmake -S . -B build-quic -DUVCPP_ENABLE_QUIC=ON -DUVCPP_ENABLE_OPENSSL=ON \\\n"
      "          -DOPENSSL_ROOT_DIR=<那份 3.2+ 的前缀>\n"
      "  （3.0/3.1 与 Ubuntu 24.04 自带的 3.0.13 都不行。）已强制关闭 quic。")
    set(UVCPP_ENABLE_QUIC OFF)
  endif()
endif()

# Windows QUIC 发送侧的 USO/GSO 批量路径。
#
# 位置**必须**在所有静默降级之后：`UVCPP_ENABLE_QUIC` 上面会被改成普通变量（缺
# OPENSSL / 缺 BUILD_NET / 没有 QUIC API），而 `CMakeCache.txt` 里它仍然是 ON
# —— 算早了就会给一条"QUIC 其实已经被降级掉"的配置打开 GSO，而那份库根本没编。
# 默认值规则（用户 2026-10-09 拍板）：Windows 且有 QUIC ⇒ ON（这是 QUIC 的
# 优化项，要让 CI 那几条 Windows+QUIC 腿默认带着）；其余 ⇒ OFF，非 Windows 上
# 连显式打开也按回 OFF（`UDP_SEND_MSG_SIZE` 是 Winsock 扩展，别处没有等价物）。
set(_default_uvcpp_udp_gso OFF)
if(WIN32 AND UVCPP_ENABLE_QUIC)
  set(_default_uvcpp_udp_gso ON)
endif()
option(UVCPP_ENABLE_UDP_GSO
  "Windows only: let the QUIC sender hand a batch of equal-sized datagrams to the stack in one WSASendTo via UDP_SEND_MSG_SIZE (USO). Compiled out on non-Windows builds."
  ${_default_uvcpp_udp_gso})
if(NOT WIN32)
  set(UVCPP_ENABLE_UDP_GSO OFF)
endif()

if(UVCPP_ENABLE_QUIC)
  # 与 nghttp2 同一个套路：用 `function` 造作用域，靠 CMP0077=NEW 让同名**普通
  # 变量**压住 ngtcp2 自己的 `option()`（它在 `CMakeOptions.txt` 里，由它本文件
  # `include()` 进来，读到的就是这里造的那些普通变量）。`cmake_dependent_option`
  # 是例外 —— 它内部那条 `set(... CACHE ... FORCE)` 无视 CMP0077，所以
  # BUILD_TESTING 照样落进根 cache，只是值被我们压成了 OFF。
  #
  # `ENABLE_LIB_ONLY=ON` 是关键的一条：它让 ngtcp2 跳过 `examples/` 与 `tests/`，
  # 而 `third-party/`（http-parser / urlparse 那些）整段挂在
  # `if(LIBEV_FOUND AND LIBNGHTTP3_FOUND)` 下面也不会建。于是 **libngtcp2 不需要
  # nghttp3、也不需要 libev** —— nghttp3 留到 HTTP/3 那一版再接。
  function(uvcpp_ngtcp2_configure)
    set(ENABLE_STATIC_LIB  ON)
    set(ENABLE_SHARED_LIB  OFF)
    set(ENABLE_LIB_ONLY    ON)
    set(ENABLE_OPENSSL     ON)
    set(ENABLE_WERROR      OFF)
    set(ENABLE_DEBUG       OFF)
    set(ENABLE_ASAN        OFF)
    set(ENABLE_JEMALLOC    OFF)
    set(ENABLE_GNUTLS      OFF)
    set(ENABLE_BORINGSSL   OFF)
    set(ENABLE_PICOTLS     OFF)
    set(ENABLE_WOLFSSL     OFF)
    set(BUILD_TESTING      OFF)

    # PIC 必须在**建目标之前**定好 —— 属性是 add_library 那一刻初始化的。
    # 这不是仪式：ngtcp2 只给**共享**那两个目标设了 POSITION_INDEPENDENT_CODE，
    # 静态的那两个没设 ⇒ Linux 上 libuvcpp.so 链不上（同 nghttp2 那段注释里的
    # R_X86_64_PC32 报错）。设在这里而不是事后改属性：前者按名字无关的方式给整个
    # 子树初始化，上游改库目标名也不会静默失效。
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    FetchContent_GetProperties(ngtcp2)
    if(NOT ngtcp2_POPULATED)
      FetchContent_Populate(ngtcp2)

      # ---------------------------------------------------------------
      # `check` 目标撞名 —— 只能改源，先看清楚为什么
      # ---------------------------------------------------------------
      # ngtcp2 与 nghttp2 **都**无条件地
      #   add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})
      # （`ngtcp2/CMakeLists.txt:160`、`nghttp2/CMakeLists.txt:174`，都不带守卫）。
      # 于是 **http2 与 quic 同时开**时，后加进来的那个直接 configure 失败：
      #   add_custom_target cannot create target "check" because another target
      #   with the same name already exists.
      # 本文件里 nghttp2 那段在前，所以撞的是 ngtcp2 —— 但成因是"两个上游都建"，
      # 不是"ngtcp2 建错了"。
      #
      # CMake 给的逃生口是 CMP0002=OLD，**在这里救不了**：策略只在没有被子目录
      # 覆盖时继承，而 ngtcp2 自己的 `cmake_minimum_required(VERSION 3.20)`
      # 会把继承下来的 OLD 重置回 NEW —— 那句在第 25 行，`add_custom_target`
      # 在第 160 行。下面三种设法都是**实测**失败的，别再试：
      #   ① 本文件顶层 `cmake_policy(SET CMP0002 OLD)`（含放进上面那个
      #      `function()` 里的变体）；② `set(CMAKE_POLICY_DEFAULT_CMP0002
      #      OLD CACHE STRING "" FORCE)`；③ 指望 `enable_testing()` 关掉就行
      #      （撞名与 testing 无关，只看逻辑目标名）。
      #
      # 于是只剩改源。**不原地改**：`FETCHCONTENT_SOURCE_DIR_NGTCP2` 通常指着
      # 使用者的一份检出（本地是 `_local_deps/ngtcp2`），原地改等于弄脏别人的
      # 工作树，而且下次 configure 会把那处改动当成上游内容。所以：把源码
      # **复制**进构建目录，只动副本，也从副本构建。
      #
      # 复制只在第一次做 —— 副本在就跳过，重复 configure 不再付这份开销。
      # 代价是**改了 `_local_deps/ngtcp2` 之后要删掉副本**（见 docs/quic-guide.md）。
      set(_uvcpp_ngtcp2_src "${CMAKE_BINARY_DIR}/_deps/uvcpp-ngtcp2-src")
      set(_uvcpp_ngtcp2_bin "${CMAKE_BINARY_DIR}/_deps/uvcpp-ngtcp2-build")
      if(NOT EXISTS "${_uvcpp_ngtcp2_src}/CMakeLists.txt")
        file(COPY "${ngtcp2_SOURCE_DIR}/" DESTINATION "${_uvcpp_ngtcp2_src}"
             PATTERN ".git" EXCLUDE)
        file(READ "${_uvcpp_ngtcp2_src}/CMakeLists.txt" _uvcpp_ngtcp2_cml)
        set(_uvcpp_ngtcp2_check_line
            [[add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})]])
        string(FIND "${_uvcpp_ngtcp2_cml}" "${_uvcpp_ngtcp2_check_line}"
               _uvcpp_ngtcp2_hit)
        if(_uvcpp_ngtcp2_hit EQUAL -1)
          message(FATAL_ERROR
            "补丁没打上：在 ${_uvcpp_ngtcp2_src}/CMakeLists.txt 里找不到 "
            "`add_custom_target(check COMMAND \${CMAKE_CTEST_COMMAND})`。\n"
            "  上游改过这一处。请对着那个文件重新确认：要么它已经不建 `check`"
            "（那这段补丁连同这条断言一起删掉），要么那一行的写法变了（这条 "
            "string(FIND) 要跟着改）。\n"
            "  **别把这条断言删掉了事**：它一失效，补丁就变成静默空转，而 "
            "http2+quic 会在 add_subdirectory 那里报一条看不出所以然的撞名错。")
        endif()
        string(REPLACE "${_uvcpp_ngtcp2_check_line}"
          "# [uvcpp] 摘掉 `check`：它与 nghttp2 的无条件同名目标冲突，见根 CMakeLists.txt 里那段注释"
          _uvcpp_ngtcp2_cml "${_uvcpp_ngtcp2_cml}")
        file(WRITE "${_uvcpp_ngtcp2_src}/CMakeLists.txt" "${_uvcpp_ngtcp2_cml}")
      endif()

      add_subdirectory("${_uvcpp_ngtcp2_src}" "${_uvcpp_ngtcp2_bin}" EXCLUDE_FROM_ALL)
    endif()
  endfunction()

  # 与 nghttp2 同样**不能**用 FetchContent_MakeAvailable：它等价于
  # add_subdirectory，会连上游的 install 规则（ngtcp2Config.cmake、
  # libngtcp2.pc）一并登记，污染 `cmake --install`。EXCLUDE_FROM_ALL 一起排除，
  # 而目标照样能被下面的链接依赖拉起来。
  FetchContent_Declare(
    ngtcp2
    GIT_REPOSITORY https://github.com/ngtcp2/ngtcp2.git
    GIT_TAG        ${NGTCP2_VERSION}
    GIT_SHALLOW    TRUE
  )
  uvcpp_ngtcp2_configure()

  # 存在性断言要**排在 PIC 断言前面**。少了它，目标不存在时
  # `get_target_property` 返回 NOTFOUND，下面那条 FATAL 会谎报"PIC 没生效"，
  # 而真因是"目标压根没建"—— 这种误导性的报错比不报还费时间。
  if(NOT TARGET ngtcp2_static)
    message(FATAL_ERROR
      "ngtcp2 没建出 ngtcp2_static —— ENABLE_STATIC_LIB/ENABLE_SHARED_LIB 没压住,"
      "或者上游改了库目标名")
  endif()
  if(NOT TARGET ngtcp2_crypto_ossl_static)
    message(FATAL_ERROR
      "ngtcp2 没建出 ngtcp2_crypto_ossl_static —— 说明那份 OpenSSL 走的不是 mainline "
      "分支(上游此时只在 quictls/LibreSSL 下建 ngtcp2_crypto_quictls_static),"
      "上面那段 QUIC API 预检和这里对不上了")
  endif()
  get_target_property(_uvcpp_ngtcp2_pic ngtcp2_static POSITION_INDEPENDENT_CODE)
  if(NOT _uvcpp_ngtcp2_pic)
    message(FATAL_ERROR
      "ngtcp2_static 的 POSITION_INDEPENDENT_CODE 没生效(=${_uvcpp_ngtcp2_pic}) —— "
      "Linux 上 libuvcpp.so 会链不上它")
  endif()
  get_target_property(_uvcpp_ngtcp2_crypto_pic ngtcp2_crypto_ossl_static POSITION_INDEPENDENT_CODE)
  if(NOT _uvcpp_ngtcp2_crypto_pic)
    message(FATAL_ERROR
      "ngtcp2_crypto_ossl_static 的 POSITION_INDEPENDENT_CODE 没生效"
      "(=${_uvcpp_ngtcp2_crypto_pic}) —— Linux 上 libuvcpp.so 会链不上它")
  endif()

  message(STATUS "ngtcp2 integrated (tag=${NGTCP2_VERSION}, static)")
endif()

# =========================================================================
# HTTP/3 —— nghttp3 后端，架在 QUIC 之上
# =========================================================================
# 两条守卫，都照 QUIC 那一套"静默降级链"写：`set(... OFF)` 是**普通变量**，
# 不是 cache 写，所以 cache 里仍然是 `UVCPP_ENABLE_HTTP3:BOOL=ON`，只 grep cache
# 会得到一个假绿 —— 这就是下面那句 `Including http3 module in build` 存在的理由。
#
# 位置：**在这两条之后、`_uvcpp_literal01` 那一批之前**。前者不只是顺序好看：
# QUIC 自己的守卫在这一段**上面**已经跑过，所以"QUIC 被强制关掉了"这件事我们
# 这里直接读结果就行，不需要把 OPENSSL / NET 那两条重写一遍（HTTP3 ⇒ QUIC ⇒
# OPENSSL 是传递的）。后者是硬约束：守卫晚于那一批，生成头里写 1、编译定义写 0，
# 第一个 TU 就 `#error`。
#
# 顺带说清这两条为什么**报错信息里要给出路**：这两个组合都不是使用者的笔误，
# 而是"开关之间的真实依赖"。一句话说清依赖，比让他去读三个 option 的注释快。
if(UVCPP_ENABLE_HTTP3 AND NOT UVCPP_ENABLE_QUIC)
  message(WARNING
    "UVCPP_ENABLE_HTTP3=ON 需要 UVCPP_ENABLE_QUIC=ON（HTTP/3 是 QUIC 之上的一条"
    "应用层协议，它没有别的承载 —— 就像 h2 不能没有 TCP）。已强制关闭 http3。")
  set(UVCPP_ENABLE_HTTP3 OFF)
endif()

if(UVCPP_ENABLE_HTTP3 AND NOT UVCPP_BUILD_WEB)
  message(WARNING
    "UVCPP_ENABLE_HTTP3=ON 需要 UVCPP_BUILD_WEB=ON（HTTP/3 是 web 层的一条传输，"
    "接在 uvcpp_http_client / uvcpp_http_server 上；没有 web 层，这一层建出来没有"
    "调用方）。已强制关闭 http3。")
  set(UVCPP_ENABLE_HTTP3 OFF)
endif()

# =========================================================================
# C ABI —— 两条守卫
# =========================================================================
# 形状与上面 QUIC / HTTP3 那两段逐条相同：`set(... OFF)` 是**普通变量**，不是
# cache 写，所以 `CMakeCache.txt` 里仍然是 `UVCPP_ENABLE_CAPI:BOOL=ON`，只 grep
# cache 会得到一个假绿 —— 这就是下面那句 `Including capi module in build` 存在
# 的理由（CI 与 test 都 grep 它）。
#
# 位置同样是 load-bearing 的：必须在 `_uvcpp_literal01` 那一批**之前**（晚了的话
# 生成头里写 1、编译定义写 0，第一个 TU 就 `#error`），也在下面 `CAPI_SRC_FILES`
# 那个 GLOB 之前（晚了的话"被强制关掉"的那次 configure 仍然会去 glob）。
#
# 为什么是**两条**而不是一条 `NOT WEB OR NOT NET`：这两种缺失是两件不同的事，
# 各自的出路也不同（一个是"上层四块没有宿主"，一个是"地基没编进来"）。分开写
# 才能把话说清楚，这也是本文件里 nghttp2 / wsdl / quic 那几处的既有风格。
if(UVCPP_ENABLE_CAPI AND NOT UVCPP_BUILD_NET)
  message(WARNING
    "UVCPP_ENABLE_CAPI=ON 需要 UVCPP_BUILD_NET=ON（C 门面的地基是 net 那一层："
    "tcp_client / tcp_server 是绝大多数上层句柄的宿主）。已强制关闭 capi。")
  set(UVCPP_ENABLE_CAPI OFF)
endif()

if(UVCPP_ENABLE_CAPI AND NOT UVCPP_BUILD_WEB)
  message(WARNING
    "UVCPP_ENABLE_CAPI=ON 需要 UVCPP_BUILD_WEB=ON（C 门面里 web / webapp / "
    "http2 / http3 四块都接在 web 层上，没有 web 层就没有这些头可导）。"
    "已强制关闭 capi。")
  set(UVCPP_ENABLE_CAPI OFF)
endif()

# =========================================================================
# 数据库模块 —— 三个后端的发现与静默降级
# =========================================================================
# 形状与上面 QUIC / HTTP3 / CAPI 那几段相同：`set(... OFF)` 是**普通变量**、
# 不是 cache 写，所以 `CMakeCache.txt` 里仍然是 `UVCPP_ENABLE_DB_MYSQL:BOOL=ON`，
# 只 grep cache 会得到一个假绿 —— 下面那句 `Including db module in build` 与
# `db: ... 后端已关闭` 那几行才是可观测面（CI 与测试都 grep 它们）。
#
# 位置同样是 load-bearing 的：必须在 `_uvcpp_literal01` 那一批**之前**（晚了
# 生成头里写 1、编译定义写 0，第一个 TU 就 `#error`），也在下面 `DB_SRC_FILES`
# 那个 GLOB 之前。
#
# 为什么是"找不到就降级"而不是"找不到就 FATAL_ERROR"：这三个客户端库在 CI 与
# 使用者机器上的有无**不可预测**（SQLite 几乎到处都有，libmysqlclient 与 libpq
# 常要单独装），而"我只想用 SQLite"是完全正当的用法。所以：
#   * 单个后端找不到 → 出声 + 关掉**那一个**，其余照编；
#   * 三个都关掉了   → 出声 + 关掉**整个模块** —— 那样的库能编出一个
#                      `uvcpp_db_client`，但它谁也打不开，属于"能配置、跑不起来"
#                      的组合，与 nghttp2 / quic / http3 那几处是同一条纪律。
#
# 依赖是怎么找的：SQLite 与 PostgreSQL 用 CMake 自带的 Find 模块
# （`FindSQLite3` / `FindPostgreSQL`，两个模块在 CMake 3.14+ 都提供带命名空间的
# 导入目标）；MySQL 没有自带模块，走 `find_path` + `find_library`。
# 所有候选都按 CMake 的常规搜索路径找，所以**指定位置不需要新开关**：
#     cmake -DCMAKE_PREFIX_PATH=/opt/mysql -DUVCPP_ENABLE_DB=ON ..
# 或者直接给 `-DUVCPP_DB_MYSQL_INCLUDE_DIR=... -DUVCPP_DB_MYSQL_LIBRARY=...`
# （`find_path` / `find_library` 会尊重预先设好的同名 cache 变量）。
set(UVCPP_DB_INCLUDE_DIRS "")
set(UVCPP_DB_LINK_LIBS "")

if(UVCPP_ENABLE_DB)
  # ---- SQLite ----
  if(UVCPP_ENABLE_DB_SQLITE)
    if(UVCPP_DB_SQLITE_FROM_SOURCE)
      # 「自己下载一份源码来编」这条路是给**发布腿**用的，理由是可实测的两条 ——
      # 系统那份 libsqlite3 两条路都走不通：
      #   * 链 `libsqlite3.so` ⇒ 产物多一条 DT_NEEDED `libsqlite3.so.0`，正是
      #     release.yml 那条 `ldd` 断言在拦的形状（"这几个在用户机器上不一定有"）；
      #   * 链 `libsqlite3.a` ⇒ Ubuntu 24.04 上那份**不是 PIC 的**，塞进 .so 当场
      #     `relocation R_X86_64_PC32 against symbol 'sqlite3CtypeMap' can not be
      #     used when making a shared object`（本机实测，见 docs/db-guide.md）。
      #
      # 与 `UVCPP_BUILD_LIBUV_FROM_SOURCE` 同一条纪律：**不猜机器上有什么**，所以
      # 这条路**不调用** find_package —— 只做"优先源码、找不到再看系统"是不够的：
      # runner 上装着 libsqlite3-dev 时，发布腿会静默链上系统那份、悄悄多一条
      # 动态依赖，而那种产物在开发机上照样跑得动（`libsqlite3.so.0` 几乎到处都有，
      # 那条断言的名单原先**也没有** sqlite3 —— 两处都已按这条理由改掉）。
      #
      # 版本 / 年份目录 / SHA3-256 是同一件事的三个写法，换一个就得三个一起换；
      # 哈希就是 sqlite.org 下载页上印在那一行旁边的那个（本机下载后逐字核对过）。
      set(_uvcpp_sqlite_ver "3540000")
      set(_uvcpp_sqlite_year "2026")
      set(_uvcpp_sqlite_sha3
          "7b670a62fdfbd672b75fef004cb703c8a3e87d3a5cc7d675b4a08337004a2d93")
      set(_uvcpp_sqlite_dir "${CMAKE_BINARY_DIR}/_deps/uvcpp-sqlite")
      set(_uvcpp_sqlite_zip
          "${_uvcpp_sqlite_dir}/sqlite-amalgamation-${_uvcpp_sqlite_ver}.zip")
      set(_uvcpp_sqlite_src
          "${_uvcpp_sqlite_dir}/sqlite-amalgamation-${_uvcpp_sqlite_ver}")

      if(EXISTS "${_uvcpp_sqlite_zip}")
        # 缓存命中**也要**重新核一遍哈希：那个 zip 就躺在构建目录里、谁都能改，
        # 只核一次等于把"上一次下载对了"当成"这一次也对"。
        file(SHA3_256 "${_uvcpp_sqlite_zip}" _uvcpp_sqlite_got)
        if(NOT _uvcpp_sqlite_got STREQUAL _uvcpp_sqlite_sha3)
          message(FATAL_ERROR
            "UVCPP_DB_SQLITE_FROM_SOURCE=ON 但缓存里的 ${_uvcpp_sqlite_zip} 哈希"
            "对不上（期望 ${_uvcpp_sqlite_sha3}，实际 ${_uvcpp_sqlite_got}）。"
            "删掉那个文件再配置一次。")
        endif()
      else()
        file(MAKE_DIRECTORY "${_uvcpp_sqlite_dir}")
        message(STATUS
          "db: 下载 SQLite amalgamation ${_uvcpp_sqlite_ver}（sqlite.org，钉死哈希）")
        file(DOWNLOAD
          "https://www.sqlite.org/${_uvcpp_sqlite_year}/sqlite-amalgamation-${_uvcpp_sqlite_ver}.zip"
          "${_uvcpp_sqlite_zip}"
          EXPECTED_HASH SHA3_256=${_uvcpp_sqlite_sha3}
          TLS_VERIFY ON
          STATUS _uvcpp_sqlite_dl)
        list(GET _uvcpp_sqlite_dl 0 _uvcpp_sqlite_rc)
        if(NOT _uvcpp_sqlite_rc EQUAL 0)
          list(GET _uvcpp_sqlite_dl 1 _uvcpp_sqlite_msg)
          # 半截的包不能留在缓存里冒充"下过了" —— 下一次配置会把它当命中，
          # 然后死在哈希那一句上，而不是死在这里。
          file(REMOVE "${_uvcpp_sqlite_zip}")
          message(FATAL_ERROR
            "UVCPP_DB_SQLITE_FROM_SOURCE=ON 但下载失败：${_uvcpp_sqlite_msg}。"
            "离线机器可以自己把 sqlite-amalgamation-${_uvcpp_sqlite_ver}.zip 放到 "
            "${_uvcpp_sqlite_dir}/（哈希要对得上），或者用 "
            "-DUVCPP_DB_SQLITE_FROM_SOURCE=OFF 回到系统那份 libsqlite3。")
        endif()
      endif()

      if(NOT EXISTS "${_uvcpp_sqlite_src}/sqlite3.c")
        file(ARCHIVE_EXTRACT INPUT "${_uvcpp_sqlite_zip}"
             DESTINATION "${_uvcpp_sqlite_dir}")
      endif()

      add_library(uvcpp_sqlite3 STATIC "${_uvcpp_sqlite_src}/sqlite3.c")
      # PIC 显式打开，**不靠**全局那个 `CMAKE_POSITION_INDEPENDENT_CODE`：这一份
      # 一定会被链进共享库（`uvcpp` / `uvcpp_s`），而使用者那棵树未必传了全局开关
      # —— 那时症状是链接期一句 "recompile with -fPIC"，离原因很远。
      set_target_properties(uvcpp_sqlite3 PROPERTIES POSITION_INDEPENDENT_CODE ON)
      # 版本从 amalgamation 自己的 sqlite3.h 里读：别在这里再抄一遍（抄的那份
      # 一定会漂，而它只出现在一行 STATUS 里，漂了也没人看得见）。
      file(STRINGS "${_uvcpp_sqlite_src}/sqlite3.h" _uvcpp_sqlite_verline
           REGEX "^#define SQLITE_VERSION +\"")
      string(REGEX REPLACE "^#define SQLITE_VERSION +\"([^\"]+)\".*" "\\1"
             _uvcpp_sqlite_verstr "${_uvcpp_sqlite_verline}")
      list(APPEND UVCPP_DB_INCLUDE_DIRS "${_uvcpp_sqlite_src}")
      list(APPEND UVCPP_DB_LINK_LIBS uvcpp_sqlite3)
      message(STATUS
        "db: SQLite 后端开（${_uvcpp_sqlite_verstr}，源码 amalgamation，静态）")
    else()
      find_package(SQLite3 QUIET)
      if(SQLite3_FOUND)
        list(APPEND UVCPP_DB_LINK_LIBS SQLite::SQLite3)
        message(STATUS "db: SQLite 后端开（${SQLite3_VERSION}）")
      else()
        message(WARNING
          "UVCPP_ENABLE_DB_SQLITE=ON 但找不到 libsqlite3（要 sqlite3.h 与 "
          "libsqlite3）。已强制关闭这个后端 —— 其余后端照编。"
          "想让它自己下载一份钉死的源码来编就加 -DUVCPP_DB_SQLITE_FROM_SOURCE=ON。")
        set(UVCPP_ENABLE_DB_SQLITE OFF)
      endif()
    endif()
  endif()

  # ---- MySQL ----
  if(UVCPP_ENABLE_DB_MYSQL)
    find_path(UVCPP_DB_MYSQL_INCLUDE_DIR
      NAMES mysql.h
      PATH_SUFFIXES mysql include/mysql)
    # `UVCPP_DB_RUNTIME_LOAD=ON` 时**不找库**：符号由 dlsym 在运行时取，链接行上
    # 多一条 libmysqlclient 正是这个开关要消掉的东西。头照找 —— 头是编译期的
    # 东西（`MYSQL_BIND`/`MYSQL_FIELD` 的布局要从真的 mysql.h 里读），运行时加载
    # 也省不掉。于是"配置期找不到库"不再等于"这个后端不存在"。
    if(NOT UVCPP_DB_RUNTIME_LOAD)
      find_library(UVCPP_DB_MYSQL_LIBRARY
        NAMES mysqlclient libmysqlclient mysqlclient_r mariadb)
    endif()
    if(UVCPP_DB_MYSQL_INCLUDE_DIR AND
       (UVCPP_DB_RUNTIME_LOAD OR UVCPP_DB_MYSQL_LIBRARY))
      list(APPEND UVCPP_DB_INCLUDE_DIRS "${UVCPP_DB_MYSQL_INCLUDE_DIR}")
      if(UVCPP_DB_RUNTIME_LOAD)
        message(STATUS
          "db: MySQL 后端开（运行时加载，不链 libmysqlclient；"
          "头来自 ${UVCPP_DB_MYSQL_INCLUDE_DIR}）")
      else()
        list(APPEND UVCPP_DB_LINK_LIBS "${UVCPP_DB_MYSQL_LIBRARY}")
        message(STATUS "db: MySQL 后端开（${UVCPP_DB_MYSQL_LIBRARY}）")
      endif()
    else()
      # 两种缺法的出路不同，所以分两句：`UVCPP_DB_RUNTIME_LOAD=ON` 时少的只可能
      # 是头（库根本不参与配置），这时候让人去装 `-dev` 包是对的；关着的时候
      # "找不到库"才是常见的那一种。
      if(UVCPP_DB_RUNTIME_LOAD)
        message(WARNING
          "UVCPP_ENABLE_DB_MYSQL=ON 但找不到 mysql.h。已强制关闭这个后端 —— "
          "其余后端照编。`UVCPP_DB_RUNTIME_LOAD=ON` 不等于不用头："
          "`MYSQL_BIND` 这些类型要从真的 mysql.h 里读，所以仍然需要一个装了"
          "头文件的客户端库（Debian/Ubuntu 上是 libmysqlclient-dev 或 "
          "libmariadb-dev）。")
      else()
        message(WARNING
          "UVCPP_ENABLE_DB_MYSQL=ON 但找不到 libmysqlclient（要 mysql.h 与 "
          "libmysqlclient）。已强制关闭这个后端 —— 其余后端照编。"
          "指定位置用 -DCMAKE_PREFIX_PATH=… 或 -DUVCPP_DB_MYSQL_INCLUDE_DIR=… "
          "-DUVCPP_DB_MYSQL_LIBRARY=…。")
      endif()
      set(UVCPP_ENABLE_DB_MYSQL OFF)
    endif()
  endif()

  # ---- PostgreSQL ----
  if(UVCPP_ENABLE_DB_PGSQL)
    if(UVCPP_DB_RUNTIME_LOAD)
      # 与 MySQL 那段同一条理由：只要头。这里**故意不用**
      # `find_package(PostgreSQL)` —— 它一个包判据同时含头与库，而
      # "库在不在"这件事在运行时加载这条路上与我们无关；更要紧的是它会去读
      # `PostgreSQL_LIBRARY` 那个 cache 变量，于是"上一次配置留下的库路径"
      # 会影响这一次的成败（发布腿上就踩过这个形状的坑，见 release.yml 里
      # `find_package(PostgreSQL QUIET)` 那句注释）。
      find_path(UVCPP_DB_PGSQL_INCLUDE_DIR
        NAMES libpq-fe.h
        PATH_SUFFIXES postgresql include/postgresql pgsql include/pgsql)
      if(UVCPP_DB_PGSQL_INCLUDE_DIR)
        list(APPEND UVCPP_DB_INCLUDE_DIRS "${UVCPP_DB_PGSQL_INCLUDE_DIR}")
        message(STATUS
          "db: PostgreSQL 后端开（运行时加载，不链 libpq；"
          "头来自 ${UVCPP_DB_PGSQL_INCLUDE_DIR}）")
      else()
        message(WARNING
          "UVCPP_ENABLE_DB_PGSQL=ON 但找不到 libpq-fe.h。已强制关闭这个后端 —— "
          "其余后端照编。`UVCPP_DB_RUNTIME_LOAD=ON` 不等于不用头（PQresult "
          "这些类型要从真的 libpq-fe.h 里读），所以仍然需要一个装着头文件的"
          "客户端库（Debian/Ubuntu 上是 libpq-dev）。")
        set(UVCPP_ENABLE_DB_PGSQL OFF)
      endif()
    else()
      find_package(PostgreSQL QUIET)
      if(PostgreSQL_FOUND)
        list(APPEND UVCPP_DB_LINK_LIBS PostgreSQL::PostgreSQL)
        message(STATUS "db: PostgreSQL 后端开（libpq ${PostgreSQL_VERSION_STRING}）")
      else()
        message(WARNING
          "UVCPP_ENABLE_DB_PGSQL=ON 但找不到 libpq（要 libpq-fe.h 与 libpq）。"
          "已强制关闭这个后端 —— 其余后端照编。指定位置用 -DCMAKE_PREFIX_PATH=… "
          "或 -DPostgreSQL_INCLUDE_DIR=… -DPostgreSQL_LIBRARY=…。")
        set(UVCPP_ENABLE_DB_PGSQL OFF)
      endif()
    endif()
  endif()

  if(UVCPP_ENABLE_DB_ODBC)
    # 只要两样：头（sql.h）与驱动管理器（Linux 的 libodbc / Windows 的 odbc32）。
    # 找的是 `sql.h` 而不是 `sqltypes.h` —— 后者在很多包的残留里都有，前者才代表
    # 一套完整的 ODBC 头。
    find_path(UVCPP_DB_ODBC_INCLUDE_DIR
      NAMES sql.h
      PATH_SUFFIXES include odbc include/odbc)
    if(NOT UVCPP_DB_ODBC_INCLUDE_DIR)
      message(WARNING
        "UVCPP_ENABLE_DB_ODBC=ON 但找不到 sql.h。已强制关闭这个后端 —— "
        "其余后端照编。Debian/Ubuntu 上装 unixodbc-dev，RHEL 系是 unixODBC-devel。")
      set(UVCPP_ENABLE_DB_ODBC OFF)
    elseif(WIN32)
      # Windows 的 ODBC 是系统组件：头在 SDK 里，库就是 odbc32.dll（一定在）。
      # `UVCPP_DB_RUNTIME_LOAD=ON` 时连这条导入库也不要（符号由 `LoadLibrary` 取），
      # 差别只是链接行上少一条 —— 这个平台上两种做法都安全。
      list(APPEND UVCPP_DB_INCLUDE_DIRS "${UVCPP_DB_ODBC_INCLUDE_DIR}")
      if(UVCPP_DB_RUNTIME_LOAD)
        message(STATUS
          "db: ODBC 后端开（运行时加载 odbc32.dll，不链导入库；"
          "头来自 ${UVCPP_DB_ODBC_INCLUDE_DIR}）")
      else()
        list(APPEND UVCPP_DB_LINK_LIBS odbc32)
        message(STATUS "db: ODBC 后端开（Windows 系统 odbc32）")
      endif()
    else()
      # 这里找的是 unixODBC 的 `libodbc`。注意 `libodbc.so` 这个**开发符号链接**
      # 是 unixodbc-dev 才给的：只装运行时的 unixodbc 时，`.so.2` 在而 `.so` 不在，
      # 于是头与库都找不到 —— 会走到上面那条"找不到 sql.h"，
      # 而不是在这里报一句让人去猜"为什么装了 unixodbc 还不行"。
      #
      # `UVCPP_DB_RUNTIME_LOAD=ON` 时**不找库**（与 MySQL 那段同一条理由：链接行上
      # 多一条 libodbc 正是这个开关要消掉的东西）—— 于是配置期只剩"有没有 sql.h"
      # 这一件事，"这台机器没装 unixODBC 运行库"不再等于"编不出这个后端"。
      if(NOT UVCPP_DB_RUNTIME_LOAD)
        find_library(UVCPP_DB_ODBC_LIBRARY NAMES odbc)
      endif()
      if(UVCPP_DB_RUNTIME_LOAD)
        list(APPEND UVCPP_DB_INCLUDE_DIRS "${UVCPP_DB_ODBC_INCLUDE_DIR}")
        message(STATUS
          "db: ODBC 后端开（运行时加载，不链 libodbc；"
          "头来自 ${UVCPP_DB_ODBC_INCLUDE_DIR}）")
      elseif(UVCPP_DB_ODBC_LIBRARY)
        list(APPEND UVCPP_DB_INCLUDE_DIRS "${UVCPP_DB_ODBC_INCLUDE_DIR}")
        list(APPEND UVCPP_DB_LINK_LIBS "${UVCPP_DB_ODBC_LIBRARY}")
        message(STATUS "db: ODBC 后端开（驱动管理器 ${UVCPP_DB_ODBC_LIBRARY}）")
      else()
        message(WARNING
          "UVCPP_ENABLE_DB_ODBC=ON 但只找到 sql.h、找不到 libodbc。已强制关闭这个"
          "后端 —— 其余后端照编。Debian/Ubuntu 上装 unixodbc-dev（只装 unixodbc "
          "运行时不带 .so 符号链接），或者用 -DUVCPP_DB_RUNTIME_LOAD=ON 只要头。")
        set(UVCPP_ENABLE_DB_ODBC OFF)
      endif()
    endif()
  endif()

  if(UVCPP_ENABLE_DB_MONGODB)
    # 头是编译期的东西，`UVCPP_DB_RUNTIME_LOAD=ON` 也省不掉（符号表要 `decltype`
    # 真的函数签名）。两份头在两个不同的目录：
    #   /usr/include/libmongoc-1.0/mongoc/mongoc.h
    #   /usr/include/libbson-1.0/bson/bson.h
    # `UVCPP_DB_MONGODB_INCLUDE_DIR` 指的是它们**共同的上一层**（/usr/include），
    # 所以先按那个 HINTS 找，再按常见的发行版后缀找。
    if(UVCPP_DB_MONGODB_INCLUDE_DIR)
      # 使用者显式指了根目录 ⇒ 只用它。混进系统路径的话，"我指的是这份头"会
      # 悄悄变成"系统那份也在候选里"，而两份版本不同时出错的是运行期。
      find_path(UVCPP_DB_MONGOC_INCLUDE_DIR
        NAMES mongoc/mongoc.h
        HINTS "${UVCPP_DB_MONGODB_INCLUDE_DIR}"
        PATH_SUFFIXES libmongoc-1.0 include/libmongoc-1.0
        NO_DEFAULT_PATH)
      find_path(UVCPP_DB_BSON_INCLUDE_DIR
        NAMES bson/bson.h
        HINTS "${UVCPP_DB_MONGODB_INCLUDE_DIR}"
        PATH_SUFFIXES libbson-1.0 include/libbson-1.0
        NO_DEFAULT_PATH)
    else()
      find_path(UVCPP_DB_MONGOC_INCLUDE_DIR
        NAMES mongoc/mongoc.h
        PATH_SUFFIXES libmongoc-1.0 include/libmongoc-1.0)
      find_path(UVCPP_DB_BSON_INCLUDE_DIR
        NAMES bson/bson.h
        PATH_SUFFIXES libbson-1.0 include/libbson-1.0)
    endif()
    if(NOT UVCPP_DB_MONGOC_INCLUDE_DIR OR NOT UVCPP_DB_BSON_INCLUDE_DIR)
      # 降级，但**不是**致命 —— 公开类会退化成桩（`open()` → `NO_DRIVER`）。
      # 这一条必须显式说出来：使用者看到的"后端不在"要有原因，而不是等到
      # 运行期才猜。
      message(WARNING
        "UVCPP_ENABLE_DB_MONGODB=ON 但找不到 mongoc/mongoc.h 或 bson/bson.h"
        "（找到的是 mongoc=${UVCPP_DB_MONGOC_INCLUDE_DIR} bson=${UVCPP_DB_BSON_INCLUDE_DIR}）。"
        "这个后端不编进来，`uvcpp_mongo_client::open()` 会返回 NO_DRIVER，"
        "其余模块照常。装上 mongo-c-driver 的开发包（Debian/Ubuntu 上是 "
        "libmongoc-dev，RHEL 系是 mongo-c-driver-devel，macOS 是 brew 的 "
        "mongo-c-driver），或者用 -DUVCPP_DB_MONGODB_INCLUDE_DIR=… 指路。")
      set(UVCPP_ENABLE_DB_MONGODB OFF)
    else()
      list(APPEND UVCPP_DB_INCLUDE_DIRS
        "${UVCPP_DB_MONGOC_INCLUDE_DIR}" "${UVCPP_DB_BSON_INCLUDE_DIR}")

      # MSYS2 的 CLANG64 / CLANGARM64（clang + libc++ + UCRT）把
      # `__USE_MINGW_ANSI_STDIO` 默认成 **0**，而 libbson 的 `bson/compat.h`
      # 见到 0 就直接 `#error`：它那套 PRI* 宏要的是 mingw 自己那份 printf，
      # 不是 UCRT 的。MINGW64 那条腿跑的是 gcc，这个宏默认就是 1，所以只有
      # clang 系会红（2026-10-19 的 v1.8.0 发布跑就是这么挂的）。
      #
      # 只加在这一个翻译单元上：`uvcpp_db_mongodb_api.h` 是仓里唯一 include
      # `<bson/bson.h>` 的地方。扩成整库的编译选项会把所有 printf 族换成
      # `__mingw_*`，与预编译的 libc++.a 混用虽然能链，但没必要为这一条红
      # 去动全库的 stdio 绑定。
      if(MINGW AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set_source_files_properties(
          "${CMAKE_SOURCE_DIR}/src/db/uvcpp_db_mongodb.cpp"
          PROPERTIES COMPILE_DEFINITIONS "__USE_MINGW_ANSI_STDIO=1")
      endif()

      if(UVCPP_DB_RUNTIME_LOAD)
        # 与 MySQL/PG/ODBC 同一条：链接行上不出现客户端库，符号由 dlsym 取。
        message(STATUS
          "db: MongoDB 后端开（运行时加载 libmongoc/libbson，不链；"
          "头来自 ${UVCPP_DB_MONGOC_INCLUDE_DIR} 与 ${UVCPP_DB_BSON_INCLUDE_DIR}）")
      else()
        # 直接链接形态：两份库都要。少一份就不是"编得过但跑不起来"，
        # 而是链接期的一条 undefined reference —— 在配置期把话说清楚更好。
        find_library(UVCPP_DB_MONGOC_LIBRARY NAMES mongoc-1.0)
        find_library(UVCPP_DB_BSON_LIBRARY NAMES bson-1.0)
        if(UVCPP_DB_MONGOC_LIBRARY AND UVCPP_DB_BSON_LIBRARY)
          list(APPEND UVCPP_DB_LINK_LIBS
            "${UVCPP_DB_MONGOC_LIBRARY}" "${UVCPP_DB_BSON_LIBRARY}")
          message(STATUS
            "db: MongoDB 后端开（直接链接 ${UVCPP_DB_MONGOC_LIBRARY} + "
            "${UVCPP_DB_BSON_LIBRARY}）")
        else()
          message(WARNING
            "UVCPP_ENABLE_DB_MONGODB=ON 找到了头，但找不到 libmongoc-1.0 / "
            "libbson-1.0 的**开发符号链接**（mongoc=${UVCPP_DB_MONGOC_LIBRARY} "
            "bson=${UVCPP_DB_BSON_LIBRARY}）。这个后端不编进来，其余模块照常。"
            "装上 -dev/-devel 包，或者用 -DUVCPP_DB_RUNTIME_LOAD=ON 只要头。")
          set(UVCPP_ENABLE_DB_MONGODB OFF)
        endif()
      endif()
    endif()
  endif()

  if(UVCPP_ENABLE_DB_ORACLE)
    # Oracle 后端**没有任何发现步骤**：端点由运行时 `dlopen` 找，符号表在
    # `uvcpp_db_oracle_api.h` 里自己声明，不建头也不链库。这里只做一件事：
    # 把"这一档在什么形态下"打出来，与其它后端的 configure 读数同形。
    #
    # 唯一需要链接的是 `dlopen`/`dlsym`（POSIX 上在 libdl 里；glibc 2.34 起它们
    # 也进了 libc，但**不能赌**：Ubuntu 20.04 一类的老发行版上少了这条就是
    # undefined reference，而且只在真正链可执行文件时才会红）。
    message(STATUS
      "db: Oracle 后端开（运行时加载 libclntsh，构建期零依赖：不用 oci.h、不链）")
    if(UNIX AND NOT APPLE)
      list(APPEND UVCPP_DB_LINK_LIBS ${CMAKE_DL_LIBS})
    endif()
  endif()

  # ---- 四个 SQL 后端都关掉、MongoDB 也没成 ⇒ 整个模块关掉 ----
  #
  # MongoDB 计数进来是因为 `uvcpp_mongo_client` 也住在 `#if UVCPP_DB_ENABLE` 里：
  # 只剩它一个能用时把模块关掉，等于把唯一可用的后端也裁掉。
  if(NOT UVCPP_ENABLE_DB_SQLITE AND NOT UVCPP_ENABLE_DB_MYSQL AND
     NOT UVCPP_ENABLE_DB_PGSQL AND NOT UVCPP_ENABLE_DB_ODBC AND
     NOT UVCPP_ENABLE_DB_MONGODB AND NOT UVCPP_ENABLE_DB_ORACLE)
    message(WARNING
      "UVCPP_ENABLE_DB=ON 但 SQLite / MySQL / PostgreSQL / ODBC / MongoDB / "
      "Oracle 六个后端一个都没成 —— 这样的库会编出一个谁也打不开的 "
      "uvcpp_db_client。已强制关闭 db 模块。")
    set(UVCPP_ENABLE_DB OFF)
  endif()
endif()

if(UVCPP_ENABLE_DB)
  list(REMOVE_DUPLICATES UVCPP_DB_INCLUDE_DIRS)
endif()

# ORM 依赖 DB（值层直接用 `uvcpp_db_value`）。位置必须在 DB 的所有降级**之后**
# —— 上面那一段可能因为“一个后端都没成”把 DB 整个关掉，那种配置下 ORM 同样
# 没有意义。这里用普通变量 `set(... OFF)`，与 DB 子后端降级同形：cache 里仍然
# 可能是 ON，判据是下面那句 `Including orm module` 有没有出现。
if(UVCPP_BUILD_ORM AND NOT UVCPP_ENABLE_DB)
  message(WARNING
    "UVCPP_BUILD_ORM=ON 需要 UVCPP_ENABLE_DB=ON（ORM 的值层复用 "
    "uvcpp_db_value）。已强制关闭 ORM 模块。")
  set(UVCPP_BUILD_ORM OFF)
endif()

if(UVCPP_ENABLE_HTTP3)
  # 这两条路径在 `function` 作用域**外面**先定一份：nghttp3_static 不给
  # build-interface 的 include 目录（见下面那段），我们的目标必须自己把它加上，
  # 而那些 `target_include_directories` 调用在 function 外面。CMake 的函数能读
  # 调用者的变量，所以 function 里面照样用得到。
  set(_uvcpp_nghttp3_src "${CMAKE_BINARY_DIR}/_deps/uvcpp-nghttp3-src")
  set(_uvcpp_nghttp3_bin "${CMAKE_BINARY_DIR}/_deps/uvcpp-nghttp3-build")

  # 与 nghttp2 / ngtcp2 同一个套路：用 `function` 造作用域，靠 CMP0077=NEW 让同名
  # **普通变量**压住 nghttp3 自己的 `option()`（它在 `CMakeOptions.txt` 里，由它
  # 本文件 `include()` 进来，读到的就是这里造的那些普通变量）。
  #
  # `ENABLE_LIB_ONLY=ON` 是关键的一条：它让 nghttp3 跳过 `examples/`（`tests/` 那
  # 边另有 BUILD_TESTING 管着）。于是 **libnghttp3 不依赖 libev、也不依赖 c-ares**。
  function(uvcpp_nghttp3_configure)
    set(ENABLE_STATIC_LIB  ON)
    set(ENABLE_SHARED_LIB  OFF)
    set(ENABLE_LIB_ONLY    ON)
    set(ENABLE_WERROR      OFF)
    set(ENABLE_DEBUG       OFF)
    set(ENABLE_ASAN        OFF)
    set(ENABLE_STATIC_CRT  OFF)
    set(BUILD_TESTING      OFF)

    # PIC 必须在**建目标之前**定好 —— 属性是 add_library 那一刻初始化的。理由与
    # ngtcp2 那段逐字相同：nghttp3 只给 `nghttp3`（共享那个）设了
    # POSITION_INDEPENDENT_CODE，`nghttp3_static` 没设 ⇒ Linux 上 libuvcpp.so
    # 链不上（R_X86_64_PC32）。
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    FetchContent_GetProperties(nghttp3)
    if(NOT nghttp3_POPULATED)
      FetchContent_Populate(nghttp3)

      # ---------------------------------------------------------------
      # `check` 目标撞名 —— **第三个**来源
      # ---------------------------------------------------------------
      # `nghttp3/CMakeLists.txt:71` 与 nghttp2:174、ngtcp2:160 是**同一行**：
      #   add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})
      # 一样不带守卫，一样在 `cmake_minimum_required(VERSION 3.20)`（:26）之后 ——
      # 所以 CMP0002=OLD 那三条设法在这里同样救不了，理由与 ngtcp2 那段逐字相同，
      # 不再重复。
      #
      # 撞名只在"两个都开"时出现，而 h3 一定要开 quic ⇒ nghttp3 与 ngtcp2 必然
      # 同框 ⇒ **http3 这一格必然撞**（ngtcp2 在前，所以撞的是 nghttp3）。这不是
      # "也许会发生"，是"确定了会发生"。
      #
      # 处理与 ngtcp2 完全一致：拷一份源码树进构建目录，只动副本。**不原地改** ——
      # `FETCHCONTENT_SOURCE_DIR_NGHTTP3` 通常指着使用者的一份检出。
      if(NOT EXISTS "${_uvcpp_nghttp3_src}/CMakeLists.txt")
        file(COPY "${nghttp3_SOURCE_DIR}/" DESTINATION "${_uvcpp_nghttp3_src}"
             PATTERN ".git" EXCLUDE)
        file(READ "${_uvcpp_nghttp3_src}/CMakeLists.txt" _uvcpp_nghttp3_cml)
        set(_uvcpp_nghttp3_check_line
            [[add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})]])
        string(FIND "${_uvcpp_nghttp3_cml}" "${_uvcpp_nghttp3_check_line}"
               _uvcpp_nghttp3_hit)
        if(_uvcpp_nghttp3_hit EQUAL -1)
          message(FATAL_ERROR
            "补丁没打上：在 ${_uvcpp_nghttp3_src}/CMakeLists.txt 里找不到 "
            "`add_custom_target(check COMMAND \${CMAKE_CTEST_COMMAND})`。\n"
            "  上游改过这一处。请对着那个文件重新确认：要么它已经不建 `check`"
            "（那这段补丁连同这条断言一起删掉），要么那一行的写法变了（这条 "
            "string(FIND) 要跟着改）。\n"
            "  **别把这条断言删掉了事**：它一失效，补丁就变成静默空转，而 "
            "quic+http3 会在 add_subdirectory 那里报一条看不出所以然的撞名错。")
        endif()
        string(REPLACE "${_uvcpp_nghttp3_check_line}"
          "# [uvcpp] 摘掉 `check`：它与 nghttp2/ngtcp2 的无条件同名目标冲突，见根 CMakeLists.txt 里那段注释"
          _uvcpp_nghttp3_cml "${_uvcpp_nghttp3_cml}")
        file(WRITE "${_uvcpp_nghttp3_src}/CMakeLists.txt" "${_uvcpp_nghttp3_cml}")
      endif()

      # ---------------------------------------------------------------
      # [uvcpp] H3 控制流校验补丁 —— h3spec 0.1.15 的五个用例
      # ---------------------------------------------------------------
      # 这五处都在 nghttp3 1.18 的 `read_control()` /
      # `nghttp3_conn_on_settings_entry_received()` 里；上游 1.19.0 和 master
      # 至今也没改（1.19.0 只补了 PRIORITY_UPDATE 的缓冲上限）。
      #
      #   1. 同一个 SETTINGS 标识出现两次：源码留着 `TODO Check for
      #      duplicates`，重复标识被静默接受。RFC 9114 7.2.4 允许按
      #      H3_SETTINGS_ERROR 处理，h3spec 要求这个错误。
      #   2. 控制流上的 CANCEL_PUSH 一律回 H3_FRAME_UNEXPECTED；服务端没发过
      #      MAX_PUSH_ID 时任何 push ID 都不允许，RFC 9114 7.2.3 要求
      #      H3_ID_ERROR。
      #   3. MAX_PUSH_ID 下降回 H3_FRAME_ERROR，RFC 9114 7.2.7 要求
      #      H3_ID_ERROR。
      #   4. MAX_PUSH_ID 的 varint 之后还有字节时被忽略，RFC 9114 7.1 要求
      #      H3_FRAME_ERROR。
      #   5. 控制流帧长没有上限：声明 1 GiB 的帧被照单全收。RFC 9114 7.1
      #      允许按 H3_EXCESSIVE_LOAD 拒绝，h3spec 的 "MUST NOT buffer an
      #      over-long frame" 要求这个错误。
      #
      # 只改构建目录里的副本（`_deps/uvcpp-nghttp3-src`），`NGHTTP3_VERSION`
      # 仍指向上游 tag；改的都是库内部实现，nghttp3 的公开头文件与 ABI 不变。
      # 每个替换都带定位断言：上游改过这些行时配置期直接报错，不会静默空转。
      set(_uvcpp_nghttp3_hdr "${_uvcpp_nghttp3_src}/lib/nghttp3_conn.h")
      set(_uvcpp_nghttp3_impl "${_uvcpp_nghttp3_src}/lib/nghttp3_conn.c")

      file(READ "${_uvcpp_nghttp3_hdr}" _uvcpp_h3h)
      string(REPLACE "\r\n" "\n" _uvcpp_h3h "${_uvcpp_h3h}")
      string(FIND "${_uvcpp_h3h}" "[uvcpp] settings_ids" _uvcpp_h3hit)
      if(_uvcpp_h3hit EQUAL -1)
        set(_uvcpp_h3_h_anchor [[    int64_t max_stream_id_bidi;]])
        string(FIND "${_uvcpp_h3h}" "${_uvcpp_h3_h_anchor}" _uvcpp_h3hit)
        if(_uvcpp_h3hit EQUAL -1)
          message(FATAL_ERROR
            "nghttp3 补丁没打上：nghttp3_conn.h 里找不到 max_stream_id_bidi 声明")
        endif()
        set(_uvcpp_h3_h_repl [[    int64_t max_stream_id_bidi;

    /* [uvcpp] settings_ids are the identifiers already seen in the peer's
       SETTINGS frame; settings_idlen is the number of used entries. */
    uint64_t settings_ids[8];
    size_t settings_idlen;]])
        string(REPLACE "${_uvcpp_h3_h_anchor}" "${_uvcpp_h3_h_repl}"
               _uvcpp_h3h "${_uvcpp_h3h}")
        file(WRITE "${_uvcpp_nghttp3_hdr}" "${_uvcpp_h3h}")
      endif()

      file(READ "${_uvcpp_nghttp3_impl}" _uvcpp_h3c)
      string(REPLACE "\r\n" "\n" _uvcpp_h3c "${_uvcpp_h3c}")
      string(FIND "${_uvcpp_h3c}" "[uvcpp] settings_ids" _uvcpp_h3hit)
      if(_uvcpp_h3hit EQUAL -1)
        set(_uvcpp_h3_a1 [[  /* TODO Check for duplicates */]])
        set(_uvcpp_h3_r1 [[  /* [uvcpp] settings_ids: RFC 9114 7.2.4 says a repeated setting
     identifier is an error.  Track the identifiers of this SETTINGS frame. */
  {
    size_t i;

    for (i = 0; i < conn->rx.settings_idlen; ++i) {
      if (conn->rx.settings_ids[i] == (uint64_t)ent->id) {
        return NGHTTP3_ERR_H3_SETTINGS_ERROR;
      }
    }

    if (conn->rx.settings_idlen <
        sizeof(conn->rx.settings_ids) / sizeof(conn->rx.settings_ids[0])) {
      conn->rx.settings_ids[conn->rx.settings_idlen++] = (uint64_t)ent->id;
    }
  }]])
        string(FIND "${_uvcpp_h3c}" "${_uvcpp_h3_a1}" _uvcpp_h3hit)
        if(_uvcpp_h3hit EQUAL -1)
          message(FATAL_ERROR
            "nghttp3 补丁没打上：nghttp3_conn.c 里找不到重复 SETTINGS 检查的锚点")
        endif()
        string(REPLACE "${_uvcpp_h3_a1}" "${_uvcpp_h3_r1}" _uvcpp_h3c "${_uvcpp_h3c}")

        set(_uvcpp_h3_a2 [[      rstate->left = rvint->acc;
      nghttp3_varint_read_state_reset(rvint);

      if (!(conn->flags & NGHTTP3_CONN_FLAG_SETTINGS_RECVED)) {]])
        set(_uvcpp_h3_r2 [[      rstate->left = rvint->acc;
      nghttp3_varint_read_state_reset(rvint);

      /* [uvcpp] Refuse an unbounded control-stream frame (RFC 9114 7.1). */
      if (rstate->left > (uint64_t)1048576) {
        return NGHTTP3_ERR_H3_EXCESSIVE_LOAD;
      }

      if (!(conn->flags & NGHTTP3_CONN_FLAG_SETTINGS_RECVED)) {]])
        string(FIND "${_uvcpp_h3c}" "${_uvcpp_h3_a2}" _uvcpp_h3hit)
        if(_uvcpp_h3hit EQUAL -1)
          message(FATAL_ERROR
            "nghttp3 补丁没打上：nghttp3_conn.c 里找不到控制帧长度的锚点")
        endif()
        string(REPLACE "${_uvcpp_h3_a2}" "${_uvcpp_h3_r2}" _uvcpp_h3c "${_uvcpp_h3c}")

        set(_uvcpp_h3_a3 [[      case NGHTTP3_FRAME_CANCEL_PUSH: /* We do not support push */]])
        set(_uvcpp_h3_r3 [[      case NGHTTP3_FRAME_CANCEL_PUSH:
        /* [uvcpp] Without MAX_PUSH_ID no push ID is allowed (RFC 9114
           7.2.3): report H3_ID_ERROR rather than H3_FRAME_UNEXPECTED. */
        return conn->local.uni.max_pushes == 0
                 ? NGHTTP3_ERR_H3_ID_ERROR
                 : NGHTTP3_ERR_H3_FRAME_UNEXPECTED;]])
        string(FIND "${_uvcpp_h3c}" "${_uvcpp_h3_a3}" _uvcpp_h3hit)
        if(_uvcpp_h3hit EQUAL -1)
          message(FATAL_ERROR
            "nghttp3 补丁没打上：nghttp3_conn.c 里找不到 CANCEL_PUSH 的锚点")
        endif()
        string(REPLACE "${_uvcpp_h3_a3}" "${_uvcpp_h3_r3}" _uvcpp_h3c "${_uvcpp_h3c}")

        set(_uvcpp_h3_a4 [[      if (conn->local.uni.max_pushes > rvint->acc + 1) {
        return NGHTTP3_ERR_H3_FRAME_ERROR;
      }]])
        set(_uvcpp_h3_r4 [[      /* [uvcpp] MAX_PUSH_ID carries exactly one varint (RFC 9114 7.1),
         and a decreasing value is H3_ID_ERROR (7.2.7). */
      if (rstate->left != 0) {
        return NGHTTP3_ERR_H3_FRAME_ERROR;
      }

      if (conn->local.uni.max_pushes > rvint->acc + 1) {
        return NGHTTP3_ERR_H3_ID_ERROR;
      }]])
        string(FIND "${_uvcpp_h3c}" "${_uvcpp_h3_a4}" _uvcpp_h3hit)
        if(_uvcpp_h3hit EQUAL -1)
          message(FATAL_ERROR
            "nghttp3 补丁没打上：nghttp3_conn.c 里找不到 MAX_PUSH_ID 的锚点")
        endif()
        string(REPLACE "${_uvcpp_h3_a4}" "${_uvcpp_h3_r4}" _uvcpp_h3c "${_uvcpp_h3c}")

        file(WRITE "${_uvcpp_nghttp3_impl}" "${_uvcpp_h3c}")
      endif()

      # ---------------------------------------------------------------
      # [uvcpp] WebTransport over HTTP/3 的 SETTINGS 通告
      # ---------------------------------------------------------------
      # 为什么非补不可：draft-ietf-webtrans-http3 §3.1 规定对端只在自己收到
      # 服务端的 SETTINGS 之后才敢发那条 `:protocol = webtransport` 的 extended
      # CONNECT。nghttp3 v1.18.0 既不解析也不发送这几个标识，上游 issue #424
      # 明确拒绝加 —— 于是浏览器的 `new WebTransport()` 在 `ready` 上只会给
      # `Opening handshake failed`（Chrome netlog 里紧跟
      # `QUIC_SESSION_WEBTRANSPORT_CLIENT_STATE_CHANGED` 的
      # `net_error = -322 ERR_METHOD_NOT_SUPPORTED`），宿主侧连
      # `on_connect_request` 都不会进。这一格不补，`uvcpp_h3_wt_session` 就只能
      # 在自家客户端之间跑通，浏览器永远进不来。
      #
      # 补的方式跟着上游自己的版本化机制走，不另创一套：`nghttp3_settings` 每加
      # 一版 +1（V1…V4 就是这么长出来的），所以这里加 `NGHTTP3_SETTINGS_V5` 并
      # 把 `NGHTTP3_SETTINGS_VERSION` 指过去；`nghttp3_settingslen_version()` 里
      # V4 与更早的各有一支，旧调用方按自己的长度拷贝，行为不变 —— 那正是版本号
      # 存在的理由。`nghttp3_proto_settings`（对端宣告值，回调里交给应用看）同样
      # 加一格，`NGHTTP3_PROTO_SETTINGS_VERSION` 抬到 V2；那个结构**只由库自己
      # 构造**，没有跨版本拷贝路径。
      #
      # 一次发六个 codepoint，因为每个 draft 换过一次标识，而浏览器只认自己那一
      # 版：`0x2b603742`（draft-02/06 的 ENABLE_WEBTRANSPORT，只收 0/1）、
      # `0x3c48d522` / `0xc671706a` / `0x14e9cd29`（draft-06/07/13 的
      # MAX_SESSIONS）、`0x2c7cf000` / `0x20b8933b`（draft-15/17 的 WT_ENABLED，
      # 同样只收 0/1）。未知标识按 RFC 9114 §7.2.4 必须被忽略，所以多报几个不会
      # 伤到别的实现 —— 这条是这套写法成立的前提。
      #
      # 开关是 `webtransport_max_sessions > 0`；默认 0，一个字节都不多发，
      # `http3` 的线上形状与补丁前逐字相同。
      #
      # 替换用的一个函数 + 一条定位断言：这一段有十处替换，逐处抄
      # `string(FIND)` / `if` / `message(FATAL_ERROR)` 只会把真正要看的东西（补
      # 的是什么）淹没掉。断言一条都不能省，省了补丁就变成静默空转。
      function(uvcpp_nghttp3_patch var anchor replacement what)
        set(_txt "${${var}}")
        string(FIND "${_txt}" "${anchor}" _hit)
        if(_hit EQUAL -1)
          message(FATAL_ERROR
            "nghttp3 补丁没打上：找不到「${what}」的锚点。\n"
            "  上游改过这一处，请对着那个文件重新确认：要么它已经不这么写了"
            "（那这条替换要跟着改），要么这段补丁该整块删掉。\n"
            "  **别把断言删掉了事**：它一失效，补丁就变成静默空转，而症状是"
            "\"浏览器永远进不来\"这种离原因很远的样子。")
        endif()
        string(REPLACE "${anchor}" "${replacement}" _txt "${_txt}")
        set(${var} "${_txt}" PARENT_SCOPE)
      endfunction()

      set(_uvcpp_wt_hdr "${_uvcpp_nghttp3_src}/lib/includes/nghttp3/nghttp3.h")
      set(_uvcpp_wt_frame "${_uvcpp_nghttp3_src}/lib/nghttp3_frame.h")
      set(_uvcpp_wt_settingsc "${_uvcpp_nghttp3_src}/lib/nghttp3_settings.c")
      set(_uvcpp_wt_streamc "${_uvcpp_nghttp3_src}/lib/nghttp3_stream.c")
      set(_uvcpp_wt_connc "${_uvcpp_nghttp3_src}/lib/nghttp3_conn.c")

      file(READ "${_uvcpp_wt_hdr}" _uvcpp_wth)
      string(REPLACE "\r\n" "\n" _uvcpp_wth "${_uvcpp_wth}")
      string(FIND "${_uvcpp_wth}" "[uvcpp] webtransport_max_sessions" _uvcpp_wthit)
      if(_uvcpp_wthit EQUAL -1)
        set(_a [[#define NGHTTP3_SETTINGS_V4 4
#define NGHTTP3_SETTINGS_VERSION NGHTTP3_SETTINGS_V4]])
        set(_r [[#define NGHTTP3_SETTINGS_V4 4
#define NGHTTP3_SETTINGS_V5 5
#define NGHTTP3_SETTINGS_VERSION NGHTTP3_SETTINGS_V5]])
        uvcpp_nghttp3_patch(_uvcpp_wth "${_a}" "${_r}"
                            "SETTINGS 版本号定义")

        set(_a [[  nghttp3_qpack_indexing_strat qpack_indexing_strat;
} nghttp3_settings;]])
        set(_r [[  nghttp3_qpack_indexing_strat qpack_indexing_strat;
  /* The following fields have been added since
     NGHTTP3_SETTINGS_V5. */
  /**
   * :member:`webtransport_max_sessions`, if set to nonzero, advertises
   * WebTransport over HTTP/3 (draft-ietf-webtrans-http3) in this
   * endpoint's SETTINGS frame, with this many concurrent sessions.
   * Only a server uses this field.  [uvcpp]
   */
  uint64_t webtransport_max_sessions;
} nghttp3_settings;]])
        uvcpp_nghttp3_patch(_uvcpp_wth "${_a}" "${_r}"
                            "nghttp3_settings 末尾")

        set(_a [[#define NGHTTP3_PROTO_SETTINGS_V1 1
#define NGHTTP3_PROTO_SETTINGS_VERSION NGHTTP3_PROTO_SETTINGS_V1]])
        set(_r [[#define NGHTTP3_PROTO_SETTINGS_V1 1
#define NGHTTP3_PROTO_SETTINGS_V2 2
#define NGHTTP3_PROTO_SETTINGS_VERSION NGHTTP3_PROTO_SETTINGS_V2]])
        uvcpp_nghttp3_patch(_uvcpp_wth "${_a}" "${_r}"
                            "PROTO SETTINGS 版本号定义")

        set(_a [[  uint8_t h3_datagram;
} nghttp3_proto_settings;]])
        set(_r [[  uint8_t h3_datagram;
  /* The following fields have been added since
     NGHTTP3_PROTO_SETTINGS_V2. */
  /**
   * :member:`webtransport_max_sessions` is the number of concurrent
   * WebTransport sessions the peer is willing to receive; 0 means the
   * peer did not advertise WebTransport support.  [uvcpp]
   */
  uint64_t webtransport_max_sessions;
} nghttp3_proto_settings;]])
        uvcpp_nghttp3_patch(_uvcpp_wth "${_a}" "${_r}"
                            "nghttp3_proto_settings 末尾")

        file(WRITE "${_uvcpp_wt_hdr}" "${_uvcpp_wth}")
      endif()

      file(READ "${_uvcpp_wt_frame}" _uvcpp_wtf)
      string(REPLACE "\r\n" "\n" _uvcpp_wtf "${_uvcpp_wtf}")
      string(FIND "${_uvcpp_wtf}" "NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS"
             _uvcpp_wtfit)
      if(_uvcpp_wtfit EQUAL -1)
        set(_a [[#define NGHTTP3_SETTINGS_ID_H3_DATAGRAM 0x33U]])
        set(_r [[#define NGHTTP3_SETTINGS_ID_H3_DATAGRAM 0x33U

/* [uvcpp] WebTransport over HTTP/3 的 SETTINGS 标识。每个 draft 换过一次，
   这里按 codepoint 各留一个名字，别把它们合并成「最新的那一个」 —— 对端只认
   自己那一版，合并等于悄悄丢掉老浏览器。 */
#define NGHTTP3_SETTINGS_ID_ENABLE_WEBTRANSPORT 0x2b603742U
#define NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS_06 0x3c48d522U
#define NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS 0xc671706aU
#define NGHTTP3_SETTINGS_ID_WT_MAX_SESSIONS 0x14e9cd29U
#define NGHTTP3_SETTINGS_ID_WT_ENABLED_15 0x2c7cf000U
#define NGHTTP3_SETTINGS_ID_WT_ENABLED 0x20b8933bU]])
        uvcpp_nghttp3_patch(_uvcpp_wtf "${_a}" "${_r}"
                            "SETTINGS 标识定义")
        file(WRITE "${_uvcpp_wt_frame}" "${_uvcpp_wtf}")
      endif()

      file(READ "${_uvcpp_wt_settingsc}" _uvcpp_wtsc)
      string(REPLACE "\r\n" "\n" _uvcpp_wtsc "${_uvcpp_wtsc}")
      string(FIND "${_uvcpp_wtsc}" "case NGHTTP3_SETTINGS_V5:" _uvcpp_wtscit)
      if(_uvcpp_wtscit EQUAL -1)
        set(_a [[  switch (settings_version) {
  case NGHTTP3_SETTINGS_VERSION:
  case NGHTTP3_SETTINGS_V3:]])
        set(_r [[  switch (settings_version) {
  case NGHTTP3_SETTINGS_V5:
  case NGHTTP3_SETTINGS_V4:
  case NGHTTP3_SETTINGS_V3:]])
        uvcpp_nghttp3_patch(_uvcpp_wtsc "${_a}" "${_r}"
                            "nghttp3_settings_default_versioned 的版本分支")

        set(_a [[  case NGHTTP3_SETTINGS_VERSION:
    return sizeof(settings);]])
        set(_r [[  case NGHTTP3_SETTINGS_VERSION:
    return sizeof(settings);
  case NGHTTP3_SETTINGS_V4:
    return offsetof(nghttp3_settings, qpack_indexing_strat) +
           sizeof(settings.qpack_indexing_strat);]])
        uvcpp_nghttp3_patch(_uvcpp_wtsc "${_a}" "${_r}"
                            "nghttp3_settingslen_version 的 V4 分支")
        file(WRITE "${_uvcpp_wt_settingsc}" "${_uvcpp_wtsc}")
      endif()

      file(READ "${_uvcpp_wt_streamc}" _uvcpp_wtst)
      string(REPLACE "\r\n" "\n" _uvcpp_wtst "${_uvcpp_wtst}")
      string(FIND "${_uvcpp_wtst}" "[uvcpp] WebTransport over HTTP/3" _uvcpp_wtstit)
      if(_uvcpp_wtstit EQUAL -1)
        set(_a [[  len = nghttp3_frame_write_settings_len(&payloadlen, &fr);]])
        set(_r [[  if (local_settings->webtransport_max_sessions != 0) {
    /* [uvcpp] WebTransport over HTTP/3: 每个 draft 一个标识，一次全发。
       enable 型只收 0/1，max-sessions 型带上限；对端不认识的标识按
       RFC 9114 7.2.4 必须忽略。 */
    ents[fr.niv++] = (nghttp3_settings_entry){
      .id = NGHTTP3_SETTINGS_ID_ENABLE_WEBTRANSPORT,
      .value = 1,
    };
    ents[fr.niv++] = (nghttp3_settings_entry){
      .id = NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS_06,
      .value = local_settings->webtransport_max_sessions,
    };
    ents[fr.niv++] = (nghttp3_settings_entry){
      .id = NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS,
      .value = local_settings->webtransport_max_sessions,
    };
    ents[fr.niv++] = (nghttp3_settings_entry){
      .id = NGHTTP3_SETTINGS_ID_WT_MAX_SESSIONS,
      .value = local_settings->webtransport_max_sessions,
    };
    ents[fr.niv++] = (nghttp3_settings_entry){
      .id = NGHTTP3_SETTINGS_ID_WT_ENABLED_15,
      .value = 1,
    };
    ents[fr.niv++] = (nghttp3_settings_entry){
      .id = NGHTTP3_SETTINGS_ID_WT_ENABLED,
      .value = 1,
    };
  }

  len = nghttp3_frame_write_settings_len(&payloadlen, &fr);]])
        uvcpp_nghttp3_patch(_uvcpp_wtst "${_a}" "${_r}"
                            "nghttp3_stream_write_settings 的 SETTINGS 组装")
        file(WRITE "${_uvcpp_wt_streamc}" "${_uvcpp_wtst}")
      endif()

      file(READ "${_uvcpp_wt_connc}" _uvcpp_wtc)
      string(REPLACE "\r\n" "\n" _uvcpp_wtc "${_uvcpp_wtc}")
      string(FIND "${_uvcpp_wtc}" "[uvcpp] WebTransport over HTTP/3" _uvcpp_wtcit)
      if(_uvcpp_wtcit EQUAL -1)
        # 收：把对端的六个标识读进 proto settings。enable 型只收 0/1（draft-02
        # §3.1 明说其它值是 H3_SETTINGS_ERROR）；max-sessions 型直接带上限。
        # 两条路径都往同一格写，所以取大值 —— 同一帧里两种标识的先后不固定。
        set(_a [[  case NGHTTP3_H2_SETTINGS_ID_ENABLE_PUSH:]])
        set(_r [[  case NGHTTP3_SETTINGS_ID_ENABLE_WEBTRANSPORT:
  case NGHTTP3_SETTINGS_ID_WT_ENABLED_15:
  case NGHTTP3_SETTINGS_ID_WT_ENABLED:
    /* [uvcpp] WebTransport over HTTP/3, enable 型：只收 0/1。 */
    switch (ent->value) {
    case 0:
      break;
    case 1:
      if (dest->webtransport_max_sessions == 0) {
        dest->webtransport_max_sessions = 1;
      }

      break;
    default:
      return NGHTTP3_ERR_H3_SETTINGS_ERROR;
    }

    break;
  case NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS_06:
  case NGHTTP3_SETTINGS_ID_WEBTRANSPORT_MAX_SESSIONS:
  case NGHTTP3_SETTINGS_ID_WT_MAX_SESSIONS:
    /* [uvcpp] WebTransport over HTTP/3, max-sessions 型。 */
    if (ent->value > dest->webtransport_max_sessions) {
      dest->webtransport_max_sessions = ent->value;
    }

    break;
  case NGHTTP3_H2_SETTINGS_ID_ENABLE_PUSH:]])
        uvcpp_nghttp3_patch(_uvcpp_wtc "${_a}" "${_r}"
                            "nghttp3_conn_on_settings_entry_received 的分支")

        # 发：客户端方向一律清零。这几个标识在 draft 里是服务端宣告的，
        # 客户端发了没有意义（draft-02 §3.1：服务端必须忽略），但把它发出去
        # 会改变线上形状，而"客户端多一条没人要的 SETTINGS"正是最难查的那种。
        set(_a [[    conn->local.settings.enable_connect_protocol = 0;
    conn->local.settings.origin_list = NULL;]])
        set(_r [[    conn->local.settings.enable_connect_protocol = 0;
    conn->local.settings.origin_list = NULL;
    conn->local.settings.webtransport_max_sessions = 0;]])
        uvcpp_nghttp3_patch(_uvcpp_wtc "${_a}" "${_r}"
                            "客户端方向的 SETTINGS 清零")
        file(WRITE "${_uvcpp_wt_connc}" "${_uvcpp_wtc}")
      endif()

      add_subdirectory("${_uvcpp_nghttp3_src}" "${_uvcpp_nghttp3_bin}" EXCLUDE_FROM_ALL)
    endif()
  endfunction()

  # 同 nghttp2 / ngtcp2：**不能**用 FetchContent_MakeAvailable —— 它等价于
  # add_subdirectory，会连上游的 install 规则（nghttp3Config.cmake、libnghttp3.pc）
  # 一并登记，污染 `cmake --install`。EXCLUDE_FROM_ALL 一起排除，目标照样能被
  # 下面的链接依赖拉起来。
  FetchContent_Declare(
    nghttp3
    GIT_REPOSITORY https://github.com/ngtcp2/nghttp3.git
    GIT_TAG        ${NGHTTP3_VERSION}
    GIT_SHALLOW    TRUE
  )
  uvcpp_nghttp3_configure()

  # 存在性断言排在 PIC 断言前面，理由与 ngtcp2 那段逐字相同：目标不存在时
  # `get_target_property` 返回 NOTFOUND，PIC 那条 FATAL 会谎报"PIC 没生效"。
  #
  # 目标名是**裸的 `nghttp3_static`，没有 ALIAS** —— 与 `ngtcp2_static` 同形，
  # 与 `nghttp2_static` 也同形。别去猜 `nghttp3::nghttp3_static` 那种带命名空间
  # 的名字：上游只在**导出**（`install(EXPORT)`）时才造 `nghttp3::` 前缀，而
  # 我们走的是 add_subdirectory，拿到的是构建树里的原始目标名。
  if(NOT TARGET nghttp3_static)
    message(FATAL_ERROR
      "nghttp3 没建出 nghttp3_static —— ENABLE_STATIC_LIB/ENABLE_SHARED_LIB 没压住,"
      "或者上游改了库目标名")
  endif()
  get_target_property(_uvcpp_nghttp3_pic nghttp3_static POSITION_INDEPENDENT_CODE)
  if(NOT _uvcpp_nghttp3_pic)
    message(FATAL_ERROR
      "nghttp3_static 的 POSITION_INDEPENDENT_CODE 没生效(=${_uvcpp_nghttp3_pic}) —— "
      "Linux 上 libuvcpp.so 会链不上它")
  endif()

  message(STATUS "nghttp3 integrated (tag=${NGHTTP3_VERSION}, static)")
endif()

# NOTE: PATH for Windows tests is set *after* add_subdirectory(tests) below
# to ensure tesets are registered before we query TESTS property.

if(WIN32 AND TARGET uvcpp)
  # Copy uvcpp DLL next to unit and functional test executables after build.
  add_custom_command(TARGET uvcpp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/tests/unit/$<CONFIG>/"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/tests/functional/$<CONFIG>/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:uvcpp> "${CMAKE_BINARY_DIR}/tests/unit/$<CONFIG>/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:uvcpp> "${CMAKE_BINARY_DIR}/tests/functional/$<CONFIG>/"
    COMMENT "Copying uvcpp DLL next to test executables")
endif()

## NOTE:
## We must not call add_custom_command(TARGET uv ...) from this directory because
## the `uv` target is created inside the libuv subproject when FetchContent
## brings it in. CMake requires add_custom_command(TARGET ...) to be invoked in
## the same directory that created the target. Instead we rely on the
## `copy_test_dlls` custom target below which adds PRE_BUILD copy steps and may
## DEPEND on the `uv` target if it exists.

if(WIN32)
  # Ensure PATH for tests includes build output dirs so DLLs are found.
  # Build a single PATH=… entry — CMake treats ';' as list separator,
  # so we escape intra-value semicolons with '\;' to keep them literal.
  get_property(_all_tests GLOBAL PROPERTY TESTS)
  if(_all_tests)
    foreach(_t ${_all_tests})
      set(_path "")
      if(TARGET uvcpp)
        set(_path "$<TARGET_FILE_DIR:uvcpp>")
      endif()
      if(TARGET uv)
        if(_path)
          set(_path "${_path}\\;$<TARGET_FILE_DIR:uv>")
        else()
          set(_path "$<TARGET_FILE_DIR:uv>")
        endif()
      endif()
      # Also include libuv build dir (statically-built libuv may not have a TARGET_FILE_DIR)
      if(TARGET uv_a)
        if(_path)
          set(_path "${_path}\\;$<TARGET_FILE_DIR:uv_a>")
        else()
          set(_path "$<TARGET_FILE_DIR:uv_a>")
        endif()
      endif()
      if(_path)
        set_tests_properties(${_t} PROPERTIES ENVIRONMENT "PATH=${_path}")
      endif()
    endforeach()
  endif()
endif()

# If libuv exported a CMake target (common when using FetchContent), prefer linking to it.
# This ensures proper linkage on Windows (uv target will provide the correct imported library).
# 发布用的动态库要把 libuv 静态链进 uvcpp.dll（最终产物只有单个 dll），所以
# BUILD_SHARED_LIBS=OFF 时选静态的 uv_a。libuv 1.36 无条件同时建 uv 与 uv_a，
# 1.51 起 uv 受 LIBUV_BUILD_SHARED 控制，因此必须判 TARGET 而不是假定名字。
if (NOT BUILD_SHARED_LIBS AND TARGET uv_a)
  message(STATUS "Using libuv CMake target 'uv_a' (static) for linking")
  set(LIBUV_LIB uv_a)
elseif (TARGET uv)
  message(STATUS "Using libuv CMake target 'uv' for linking")
  set(LIBUV_LIB uv)
elseif (TARGET uv_a)
  message(STATUS "Using libuv CMake target 'uv_a' for linking")
  set(LIBUV_LIB uv_a)
elseif(NOT LIBUV_LIB)
  message(FATAL_ERROR "libuv not found and no libuv target available. Set UVCPP_USE_SYSTEM_LIBUV=ON or enable UVCPP_BUILD_LIBUV_FROM_SOURCE.")
endif()

include_directories(${LIBUV_INCLUDE_DIR})

# libuv 的精确版本 → UVCPP_HAVE_* 能力宏。公开头里那些
# `#if UV_VERSION_MINOR >= 45` 改成读这些宏以后，消费者看到的 API 面与
# 这份 DLL 实际编进去的那一份**同源**，不会再出现"本地头新、库里没有"。
uvcpp_detect_libuv()
uvcpp_apply_libuv_compat()

# Option to follow libuv's BUILD_SHARED_LIBS to set sensible defaults for uvcpp.
# Define this option before deciding default values for UVCPP_BUILD_SHARED/STATIC.
option(UVCPP_FOLLOW_LIBUV_BUILD "If ON, set UVCPP_BUILD_SHARED/STATIC default to follow libuv's BUILD_SHARED_LIBS" ON)

# Determine default for building shared/static uvcpp based on libuv (if requested).
set(_default_uvcpp_build_shared ON)
if(UVCPP_FOLLOW_LIBUV_BUILD AND DEFINED BUILD_SHARED_LIBS)
  if(BUILD_SHARED_LIBS)
    set(_default_uvcpp_build_shared ON)
  else()
    set(_default_uvcpp_build_shared OFF)
  endif()
endif()

# Provide per-library build options for uvcpp. Defaults follow libuv if requested.
option(UVCPP_BUILD_SHARED "Build shared uvcpp library" ${_default_uvcpp_build_shared})
if(_default_uvcpp_build_shared)
  set(_default_uvcpp_build_static OFF)
else()
  set(_default_uvcpp_build_static ON)
endif()
option(UVCPP_BUILD_STATIC "Build static uvcpp library" ${_default_uvcpp_build_static})

# 给共享库设 VERSION/SOVERSION（`libuvcpp.so.1.7.3` → `libuvcpp.so.1` → `libuvcpp.so`）。
# **默认关**：发布 zip 里是单个 `libuvcpp.so`，`tests/tools/package_release.py`
# 的 `shutil.copy2` 与 `check_config_contract.py` 都按那个名字取文件。发行版包
# （.deb/.rpm）要的正是符号链接链，由包构建显式打开（见 `packaging/`）。
option(UVCPP_SET_SOVERSION "Set VERSION/SOVERSION on the shared library (distro packaging)" OFF)

# Organize sources into Visual Studio source groups for readability.
file(GLOB UVCPP_SRC_FILES "${CMAKE_SOURCE_DIR}/src/uvcpp/*.h" "${CMAKE_SOURCE_DIR}/src/uvcpp/*.cpp")
file(GLOB HANDLE_SRC_FILES "${CMAKE_SOURCE_DIR}/src/handle/*.h" "${CMAKE_SOURCE_DIR}/src/handle/*.cpp")
file(GLOB REQ_SRC_FILES "${CMAKE_SOURCE_DIR}/src/req/*.h" "${CMAKE_SOURCE_DIR}/src/req/*.cpp")
file(GLOB EXPAND_SRC_FILES "${CMAKE_SOURCE_DIR}/src/expand/*.h" "${CMAKE_SOURCE_DIR}/src/expand/*.cpp")
file(GLOB NET_SRC_FILES "${CMAKE_SOURCE_DIR}/src/net/*.h" "${CMAKE_SOURCE_DIR}/src/net/*.cpp")
source_group("uvcpp" FILES ${UVCPP_SRC_FILES})
source_group("handle" FILES ${HANDLE_SRC_FILES})
source_group("req" FILES ${REQ_SRC_FILES})
source_group("net" FILES ${NET_SRC_FILES})
if(UVCPP_BUILD_EXPAND)
  source_group("expand" FILES ${EXPAND_SRC_FILES})
endif()

# web module source_group
file(GLOB WEB_SRC_FILES "${CMAKE_SOURCE_DIR}/src/web/*.h" "${CMAKE_SOURCE_DIR}/src/web/*.cpp")
if(UVCPP_BUILD_WEB)
  source_group("web" FILES ${WEB_SRC_FILES})
endif()

# webapp module source_group
file(GLOB WEBAPP_SRC_FILES "${CMAKE_SOURCE_DIR}/src/webapp/*.h" "${CMAKE_SOURCE_DIR}/src/webapp/*.cpp")
if(UVCPP_BUILD_WEBAPP)
  source_group("webapp" FILES ${WEBAPP_SRC_FILES})
endif()

# wsdl module source_group
file(GLOB WSDL_SRC_FILES "${CMAKE_SOURCE_DIR}/src/wsdl/*.h" "${CMAKE_SOURCE_DIR}/src/wsdl/*.cpp")
if(UVCPP_ENABLE_WSDL)
  source_group("wsdl" FILES ${WSDL_SRC_FILES})
endif()

# quic module source_group
# CONFIGURE_DEPENDS：新加一个 .cpp 不重新 configure 就不会被编进去，而
# 「编过了」和「编了这个文件」在这里长得一模一样（这个坑本批已经踩过一次）。
# 同一个 QUIC_SRC_FILES 还在下面被用来做"空模块"判据 —— 见那里的注释。
if(UVCPP_ENABLE_QUIC)
  file(GLOB QUIC_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/quic/*.h" "${CMAKE_SOURCE_DIR}/src/quic/*.cpp")
  source_group("quic" FILES ${QUIC_SRC_FILES})
endif()

# http3 module source_group
# CONFIGURE_DEPENDS 的理由与 quic 那段逐字相同。同一个 HTTP3_SRC_FILES 还在下面
# 被用来做"空模块"判据。
if(UVCPP_ENABLE_HTTP3)
  file(GLOB HTTP3_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/http3/*.h" "${CMAKE_SOURCE_DIR}/src/http3/*.cpp")
  source_group("http3" FILES ${HTTP3_SRC_FILES})
endif()

# capi module source_group
# CONFIGURE_DEPENDS 的理由与 quic/http3 那两段逐字相同（新加一个 .cpp 不重新
# configure 就不会被编进去，而"编过了"与"编了这个文件"长得一模一样）。同一个
# CAPI_SRC_FILES 还在下面被用来做"空模块"判据。
#
# 这里 glob 的是**头 + 源**，而 .h 那几份**不进** UVCPP_SOURCES 的编译，只是拿
# 来做 source_group 与"目录非空"判据 —— 与 quic/http3 那两处的形状一致。
if(UVCPP_ENABLE_CAPI)
  file(GLOB CAPI_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/capi/*.h" "${CMAKE_SOURCE_DIR}/src/capi/*.cpp")
  source_group("capi" FILES ${CAPI_SRC_FILES})
endif()

# db module source_group
# CONFIGURE_DEPENDS 的理由与 capi/quic/http3 那几段逐字相同。同一个
# DB_SRC_FILES 还在下面被用来做"空模块"判据。
if(UVCPP_ENABLE_DB)
  file(GLOB DB_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/db/*.h" "${CMAKE_SOURCE_DIR}/src/db/*.cpp")
  source_group("db" FILES ${DB_SRC_FILES})
endif()

# orm module source_group
# CONFIGURE_DEPENDS 的理由与 db/capi/quic/http3 那几段逐字相同。同一个
# ORM_SRC_FILES 还在下面被用来做"空模块"判据。
if(UVCPP_BUILD_ORM)
  file(GLOB ORM_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/orm/*.h" "${CMAKE_SOURCE_DIR}/src/orm/*.cpp")
  source_group("orm" FILES ${ORM_SRC_FILES})
endif()

# redis module source_group
# CONFIGURE_DEPENDS 的理由与 db/capi/quic/http3 那几段逐字相同。同一个
# REDIS_SRC_FILES 还在下面被用来做"空模块"判据。
if(UVCPP_ENABLE_REDIS)
  file(GLOB REDIS_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/redis/*.h" "${CMAKE_SOURCE_DIR}/src/redis/*.cpp")
  source_group("redis" FILES ${REDIS_SRC_FILES})
endif()

# yyjson module source_group
# CONFIGURE_DEPENDS 的理由与 quic/http3/capi/db 那几段逐字相同（新加一个 .cpp 不
# 重新 configure 就不会被编进去，而"编过了"与"编了这个文件"长得一模一样）。同一个
# YYJSON_SRC_FILES 还在下面被用来做"空模块"判据。
#
# **glob 的是我们自己的 `src/yyjson/`，不是 FetchContent 取下来的那棵树**
# （上游那棵只有一个 yyjson.c，由上面那个 OBJECT 库单独编）。
if(UVCPP_ENABLE_YYJSON)
  file(GLOB YYJSON_SRC_FILES CONFIGURE_DEPENDS
       "${CMAKE_SOURCE_DIR}/src/yyjson/*.h" "${CMAKE_SOURCE_DIR}/src/yyjson/*.cpp")
  source_group("yyjson" FILES ${YYJSON_SRC_FILES})
endif()

# read version from header (src/uvcpp/uvcpp_version.h)
file(READ "${CMAKE_SOURCE_DIR}/src/uvcpp/uvcpp_version.h" UVCPP_VERSION_H)
string(REGEX MATCH "#define[ \t]+UVCPP_VERSION_MAJOR[ \t]+([0-9]+)" _ ${UVCPP_VERSION_H})
set(UVCPP_VERSION_MAJOR ${CMAKE_MATCH_1})
string(REGEX MATCH "#define[ \t]+UVCPP_VERSION_MINOR[ \t]+([0-9]+)" _ ${UVCPP_VERSION_H})
set(UVCPP_VERSION_MINOR ${CMAKE_MATCH_1})
string(REGEX MATCH "#define[ \t]+UVCPP_VERSION_PATCH[ \t]+([0-9]+)" _ ${UVCPP_VERSION_H})
set(UVCPP_VERSION_PATCH ${CMAKE_MATCH_1})
set(UVCPP_VERSION "${UVCPP_VERSION_MAJOR}.${UVCPP_VERSION_MINOR}.${UVCPP_VERSION_PATCH}")
message(STATUS "uvcpp version: ${UVCPP_VERSION}")

# sources
file(GLOB_RECURSE UVCPP_SOURCES CONFIGURE_DEPENDS src/*.cpp src/*/*.cpp)
file(GLOB_RECURSE UVCPP_HEADERS CONFIGURE_DEPENDS src/*.h src/*/*.h)

# 定义宏：当启用 expand 模块时启用内存池
if(UVCPP_BUILD_EXPAND)
  add_compile_definitions(UVCPP_ENABLE_MEMORY_POOL=1)
  message(STATUS "Memory pool enabled (UVCPP_ENABLE_MEMORY_POOL=1)")
else()
  add_compile_definitions(UVCPP_ENABLE_MEMORY_POOL=0)
  message(STATUS "Memory pool disabled (UVCPP_ENABLE_MEMORY_POOL=0)")
endif()

# 定义宏：net / web 模块开关
if(UVCPP_BUILD_NET)
  add_compile_definitions(UVCPP_NET_ENABLE=1)
  message(STATUS "Net module enabled (UVCPP_NET_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_NET_ENABLE=0)
  message(STATUS "Net module disabled (UVCPP_NET_ENABLE=0)")
endif()

if(UVCPP_BUILD_WEB)
  add_compile_definitions(UVCPP_WEB_ENABLE=1)
  message(STATUS "Web module enabled (UVCPP_WEB_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_WEB_ENABLE=0)
  message(STATUS "Web module disabled (UVCPP_WEB_ENABLE=0)")
endif()

# Web 子特性。值同样要与生成头、导出集逐字一致，所以三个来源存同一份 0/1。
foreach(_uvcpp_webopt
        UVCPP_WEB_SERVER:UVCPP_WEB_SERVER_ENABLE
        UVCPP_WEB_CLIENT:UVCPP_WEB_CLIENT_ENABLE
        UVCPP_WEB_WS:UVCPP_WEB_WS_ENABLE
        UVCPP_WEB_STATIC:UVCPP_WEB_STATIC_ENABLE)
  string(REPLACE ":" ";" _uvcpp_pair "${_uvcpp_webopt}")
  list(GET _uvcpp_pair 0 _uvcpp_opt)
  list(GET _uvcpp_pair 1 _uvcpp_macro)
  if(${_uvcpp_opt})
    add_compile_definitions(${_uvcpp_macro}=1)
    message(STATUS "${_uvcpp_macro}=1")
  else()
    add_compile_definitions(${_uvcpp_macro}=0)
    message(STATUS "${_uvcpp_macro}=0")
  endif()
endforeach()
unset(_uvcpp_webopt)
unset(_uvcpp_pair)
unset(_uvcpp_opt)
unset(_uvcpp_macro)

# libuv 能力宏。放在这里是因为 tests/examples/bench 里有些 TU 在 include 公开头
# 之前就用它们；生成头是给消费者与库内 TU 的第二份同源值。
foreach(_uvcpp_cap
        UVCPP_HAVE_FS_MKSTEMP
        UVCPP_HAVE_FS_LUTIME
        UVCPP_HAVE_FS_SYSTEM_ERROR
        UVCPP_HAVE_UDP_RECVMMSG
        UVCPP_HAVE_TRY_WRITE2
        UVCPP_HAVE_AVAILABLE_PARALLELISM
        UVCPP_HAVE_METRICS
        UVCPP_HAVE_OS_GROUP
        UVCPP_HAVE_PASSWD2
        UVCPP_HAVE_TCP_REUSEPORT
        UVCPP_HAVE_UDP_REUSEPORT)
  add_compile_definitions(${_uvcpp_cap}=${${_uvcpp_cap}})
endforeach()
add_compile_definitions(UVCPP_LIBUV_HEX=${UVCPP_LIBUV_HEX})
add_compile_definitions(UVCPP_TARGET_WINVER=${UVCPP_WINVER})
unset(_uvcpp_cap)

# webapp 依赖 web：web 关掉时强制关掉 webapp，而不是留一个编译不过的配置。
if(UVCPP_BUILD_WEBAPP AND NOT UVCPP_BUILD_WEB)
  message(WARNING
    "UVCPP_BUILD_WEBAPP=ON 需要 UVCPP_BUILD_WEB=ON（webapp 建在 web 层之上）。"
    "已强制关闭 webapp。")
  set(UVCPP_BUILD_WEBAPP OFF)
endif()

if(UVCPP_BUILD_WEBAPP)
  add_compile_definitions(UVCPP_WEBAPP_ENABLE=1)
  message(STATUS "Web app framework enabled (UVCPP_WEBAPP_ENABLE=1)")

  # -------------------------------------------------------------------
  # nlohmann/json —— webapp 的 JSON 后端（header-only）
  # -------------------------------------------------------------------
  # 关键：webapp 关闭时**完全不碰**它。没有这个 if 守卫，关掉 webapp 的构建
  # 也会去 clone 一个几十 MB 的仓库，而那个配置根本不需要 JSON。
  #
  # 这两个 CACHE INTERNAL 必须在 FetchContent_MakeAvailable 之前设置：
  # nlohmann/json 的 CMakeLists 会读它们，不设就会连它自己那一大堆测试
  # 一起构建（多几百个目标 + 拉 doctest）。
  set(JSON_BuildTests OFF CACHE INTERNAL "")
  # JSON_Install 我们不要 —— 它装的是 nlohmann 自己那套 config 包，
  # 而我们要的是"跟着 uvcpp 一起装"（见文件末尾的安装段）。
  set(JSON_Install OFF CACHE INTERNAL "")

  message(STATUS "Fetching nlohmann/json via FetchContent (tag=${NLOHMANN_JSON_VERSION})")
  FetchContent_Declare(
    nlohmann_json
    GIT_REPOSITORY  https://github.com/nlohmann/json.git
    GIT_TAG         ${NLOHMANN_JSON_VERSION}
    GIT_SHALLOW     TRUE
  )
  FetchContent_MakeAvailable(nlohmann_json)
  message(STATUS "nlohmann/json integrated (tag=${NLOHMANN_JSON_VERSION})")
else()
  add_compile_definitions(UVCPP_WEBAPP_ENABLE=0)
  message(STATUS "Web app framework disabled (UVCPP_WEBAPP_ENABLE=0)")
endif()

# wsdl 依赖 webapp：发布 WSDL 与派发 SOAP 都要走 webapp 的路由与请求/响应封装。
# 与 nghttp2 那两条同样处理：强制关 + 出声，而不是留一个链得上、跑不起来的配置。
if(UVCPP_ENABLE_WSDL AND NOT UVCPP_BUILD_WEBAPP)
  message(WARNING
    "UVCPP_ENABLE_WSDL=ON 需要 UVCPP_BUILD_WEBAPP=ON（wsdl 建在 webapp 之上，"
    "它复用 webapp 的路由与请求/响应类型）。已强制关闭 wsdl。")
  set(UVCPP_ENABLE_WSDL OFF)
endif()

if(UVCPP_ENABLE_WSDL)
  add_compile_definitions(UVCPP_WSDL_ENABLE=1)
  message(STATUS "WSDL/SOAP module enabled (UVCPP_WSDL_ENABLE=1)")

  # -------------------------------------------------------------------
  # pugixml —— wsdl 的 XML 后端
  # -------------------------------------------------------------------
  # 与 nghttp2 同一个形状（理由逐条相同，见上面那段长注释）：
  #   * function 造作用域，用**普通变量**压住上游的 option()；
  #   * BUILD_SHARED_LIBS 是全局的（我们默认 ON），必须显式压 OFF —— 否则
  #     pugixml 建的是 `pugixml-shared`，uvcpp.dll 就多出一条运行时依赖；
  #   * BUILD_TESTING 压 OFF：pugixml 的 CMakeLists 里有 include(CTest)，它会
  #     把测试开关带进来；
  #   * PIC 必须在建目标之前定好。
  #
  # ★ **nghttp2 能靠普通变量压住，pugixml 不能**，这是实测出来的分叉，不是风格
  #   选择：普通变量压 option() 要 CMP0077=NEW（CMake 3.13），而策略是**按各
  #   子目录自己的 cmake_minimum_required** 定的 —— 上游那句会把它重新按自己
  #   声明的版本重放一遍。nghttp2 声明 `VERSION 3.14`（≥3.13 ⇒ NEW，压得住），
  #   pugixml 声明 `VERSION 3.5`（<3.13 ⇒ CMP0077 未设 ⇒ 退回旧行为）。
  #   旧行为的动作是**把我们那个普通变量清掉**、转而用 cache 值，并在 configure
  #   期对每个这样的 option 印一条 `CMake Warning (dev)`。所以照着 nghttp2 的
  #   样子把 WCHAR_MODE/COMPACT/NO_XPATH/NO_STL/NO_EXCEPTIONS 逐个点一遍，效果
  #   是**五条警告 + 一点也没压住**（值仍是上游默认值，因为那些就是默认值）。
  #   这五条因此**故意不写**：要钉就只能用 cache+FORCE，那与"与 nghttp2 同形"
  #   相矛盾，而它们本来就是我们想要的那个值。
  #   **我们真正需要的三条都不受影响**：BUILD_SHARED_LIBS 不是 option()（上游
  #   直接读它），PIC 是普通变量且不经过 option()，PUGIXML_BUILD_TESTS 是
  #   cmake_dependent_option（条件里就有 `CMAKE_SOURCE_DIR 就是 PROJECT_SOURCE_DIR`
  #   这一条，add_subdirectory 进来必然为假）。下面那两条硬后置条件就是在证这件事。
  #
  # **异常保持开着**（上游默认）：pugixml 只在 OOM 时抛 bad_alloc，关掉它之后 OOM
  #   走的是 `assert` —— release 里 NDEBUG 一开就是空操作，接着解引用空指针。抛
  #   异常至少是定义良好的失败。这与 nlohmann 那条暴露面相同（见 uvcpp_web_json.h
  #   顶部），我们的封装只是保证**解析失败**（畸形 XML / 超限）一律走返回值。
  function(uvcpp_pugixml_configure)
    set(BUILD_SHARED_LIBS   OFF)
    set(PUGIXML_BUILD_TESTS OFF)
    set(BUILD_TESTING       OFF)

    set(CMAKE_POSITION_INDEPENDENT_CODE ON)

    FetchContent_GetProperties(pugixml)
    if(NOT pugixml_POPULATED)
      FetchContent_Populate(pugixml)
      add_subdirectory(${pugixml_SOURCE_DIR} ${pugixml_BINARY_DIR} EXCLUDE_FROM_ALL)
    endif()
  endfunction()

  FetchContent_Declare(
    pugixml
    GIT_REPOSITORY https://github.com/zeux/pugixml.git
    GIT_TAG        ${PUGIXML_VERSION}
    GIT_SHALLOW    TRUE
  )
  uvcpp_pugixml_configure()

  # 硬后置条件（与 nghttp2 那两条同形）：把"压住了没有"变成 configure 期的
  # 一句话，而不是等 Linux 的链接器或 Windows 的加载器来说话。
  if(NOT TARGET pugixml-static)
    message(FATAL_ERROR
      "pugixml 没建出 pugixml-static —— BUILD_SHARED_LIBS 没压住，或者上游改了库目标名")
  endif()
  get_target_property(_uvcpp_pugixml_pic pugixml-static POSITION_INDEPENDENT_CODE)
  if(NOT _uvcpp_pugixml_pic)
    message(FATAL_ERROR
      "pugixml-static 的 POSITION_INDEPENDENT_CODE 没生效(=${_uvcpp_pugixml_pic}) —— "
      "Linux 上 libuvcpp.so 会链不上它")
  endif()

  message(STATUS "pugixml integrated (tag=${PUGIXML_VERSION}, static)")
else()
  add_compile_definitions(UVCPP_WSDL_ENABLE=0)
  message(STATUS "WSDL/SOAP module disabled (UVCPP_WSDL_ENABLE=0)")
endif()

# =========================================================================
# yyjson —— 可选 JSON 后端的解析器（`src/yyjson/`）
# =========================================================================
# 与上面 pugixml 那一段有两处**实质不同**，两处都是刻意的：
#
#   1. **不 `add_subdirectory`**。yyjson 上游的 CMakeLists 建一个 `yyjson` 目标，
#      而且 `YYJSON_INSTALL` 默认 **ON** —— 所以这里**不能**用
#      `FetchContent_MakeAvailable`（它等价于 `add_subdirectory`）：那会把上游
#      自己那套 install 规则一并登记，把 `yyjson-config.cmake` / `yyjson.pc`
#      写进 configure 期的 `${CMAKE_INSTALL_PREFIX}`（一个绝对路径，与
#      `cmake --install --prefix` 无关）。zlib 那一段踩过同一个坑，解法也一样：
#      `FetchContent_Populate` 只把源码取下来，目标我们自己建。
#      顺带还免掉了"用普通变量压上游 option()"那一整套 —— pugixml 那里记着一大段
#      实测：普通变量压不压得住 option() 由**各子目录自己的 `cmake_minimum_required`**
#      决定（CMP0077），照抄一份是抄不来结论的。这里一个上游开关都不碰。
#
#   2. **建的是 OBJECT 库，不是静态库**。yyjson 只有一个 `.c`，做成静态库会多
#      一个产物、多一条 `install(EXPORT uvcppTargets)` 要照顾的目标（nlohmann
#      那一段的注释写了那条规矩的代价）；OBJECT 库把目标文件直接并进下面四个
#      uvcpp 目标，装出去的还是同样的四条产物、不多不少。
#      `POSITION_INDEPENDENT_CODE ON` 是**必须**的 —— 这些目标文件要进
#      `libuvcpp.so`。
#
# 一个 `YYJSON_*` 宏都不定义：上游的默认值就是我们想要的（读与写都开、UTF-8
# 校验开、`YYJSON_READER_DEPTH_LIMIT` 为 0 即不设上限）。**深度上限由我们自己的
# 预扫描管**（`src/uvcpp/uvcpp_json_scan.h`），那是运行时的、两个后端共用的一条
# 判据；把这个编译期开关也拧上会多出"两套上限谁生效"的问题，而且关不掉
# （它是编译期常量）。少一处配置就少一处漂移。
if(UVCPP_ENABLE_YYJSON)
  add_compile_definitions(UVCPP_YYJSON_ENABLE=1)
  message(STATUS "yyjson JSON backend enabled (UVCPP_YYJSON_ENABLE=1)")

  message(STATUS "Fetching yyjson via FetchContent (tag=${YYJSON_VERSION})")
  FetchContent_Declare(
    yyjson
    GIT_REPOSITORY https://github.com/ibireme/yyjson.git
    GIT_TAG        ${YYJSON_VERSION}
    GIT_SHALLOW    TRUE
  )
  FetchContent_GetProperties(yyjson)
  if(NOT yyjson_POPULATED)
    FetchContent_Populate(yyjson)
  endif()

  # 「取到的东西不是 yyjson」必须当场红。不红的话编出来的是一个留着未定义符号的
  # 库：错误落在**链接期**、指向我们自己的 `uvcpp_json_doc.cpp`，看着像我们写错了
  # 一个函数名。与 quic/http3/capi 那三段"开了开关但目录是空的"是同一条教训 ——
  # 「没测」必须表现为失败。
  if(NOT EXISTS "${yyjson_SOURCE_DIR}/src/yyjson.c")
    message(FATAL_ERROR
      "yyjson 源码树里没有 src/yyjson.c（${yyjson_SOURCE_DIR}）—— 上游改了目录"
      "结构，或者 YYJSON_VERSION=${YYJSON_VERSION} 指错了 tag。")
  endif()

  add_library(uvcpp_yyjson OBJECT "${yyjson_SOURCE_DIR}/src/yyjson.c")
  # `C_VISIBILITY_PRESET hidden` 是"别把嵌进来的依赖的符号导出"那件事的**另一种形状**
  # （那一段在文件靠后，"非 Windows：别把嵌进来的静态依赖的符号一并导出"）：
  # `uvcpp_yyjson` 是 **OBJECT** 库，目标文件经 `$<TARGET_OBJECTS:>`（下面"yyjson 后端的
  # 接线"那段）**直接进最终链接、不经归档** ⇒ `--exclude-libs,ALL` 对它无效。
  # 实测：加了那条之后 `build-yyjson/libuvcpp.so` 照旧导出 **43** 个 `yyjson_*`。
  #
  # 藏起来不会伤到任何人，因为 yyjson 在这里**没有对外声明**：`<yyjson.h>` 只出现在
  # `src/yyjson/uvcpp_json_doc.cpp` 一个文件里（全仓 grep 过，`tests/` 用的都是我们自己的
  # `uvcpp_json_doc.h`），公开头一个 yyjson 类型都不出现，库外的人本来就没有声明可调。
  # 库内部的引用在**静态链接期**就解析掉了，隐藏可见性只影响"能不能被库外看见"。
  #
  # 为什么值得改：漏出去的 `yyjson_read_opts` 之类会在**全局作用域**里和进程里另一个
  # 也用 yyjson 的 .so 撞名，谁先加载谁说话 —— 与 OpenSSL 那条同一类隐患，只是概率低。
  # MSVC 忽略这条属性（Windows 侧的导出由 `__declspec(dllexport)` 决定，本来就不会漏，
  # 也就没有这个毛病），所以它只在 ELF / Mach-O 上起作用 —— 正是需要它的地方。
  #
  # **`-Dyyjson_api=` 那一行是承重的**：光有 `C_VISIBILITY_PRESET hidden` **不够**，
  # 因为上游头给每个公开函数都**显式**贴了默认可见性（`yyjson.h`：
  # `#define yyjson_api __attribute__((visibility("default")))`），而显式的属性压倒
  # `-fvisibility=hidden`。实测就是这么回来的：只加 `C_VISIBILITY_PRESET hidden` 时
  # 仍是 43 个符号。所幸上游头把那一整块包在 `#ifndef yyjson_api` 里（那是个**有意的**
  # 覆盖点），所以命令行上先把它定义成空 ⇒ 头里那块 `#define` 整个不进编译 ⇒ 没有显式
  # 属性拦路，`-fvisibility=hidden` 才管到。空定义在 Windows 上是死代码（那边这个宏本来
  # 就是空的），只有 ELF/Mach-O 需要它。
  # 只给 `uvcpp_yyjson` 自己加：`uvcpp_json_doc.cpp` 那边看到的是"声明为默认可见、定义为
  # 隐藏"—— 引用照样在静态链接期解析到，只是这个符号不出现在 .dynsym 里，正是我们要的。
  target_compile_definitions(uvcpp_yyjson PRIVATE yyjson_api=)
  set_target_properties(uvcpp_yyjson PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_VISIBILITY_PRESET hidden)
  message(STATUS "yyjson integrated (tag=${YYJSON_VERSION}, object)")
else()
  add_compile_definitions(UVCPP_YYJSON_ENABLE=0)
  message(STATUS "yyjson JSON backend disabled (UVCPP_YYJSON_ENABLE=0)")
endif()

# 每个分支里**顺便**把同名 CMake 变量也定下来（值就是 `_uvcpp_literal01` 稍后算出的
# 那一个），因为下面那条派生宏要在**这一处**拼字符串：CMake 的 `${VAR}` 是在**读**
# 这一行时求值的，而 `_uvcpp_literal01` 那一批在文件靠后（2000 行开外）才跑 ——
# 靠后取用会拼出 `(||)` 这种空壳（配置看着成功、宏却恒为假，只有真去编才炸）。
# 后面 `_uvcpp_literal01(UVCPP_ZLIB_ENABLE ...)` 会把同一个值再算一遍覆盖掉，幂等。
if(UVCPP_ENABLE_ZLIB)
  set(UVCPP_ZLIB_ENABLE 1)
  add_compile_definitions(UVCPP_ZLIB_ENABLE=1)
  message(STATUS "zlib enabled (UVCPP_ZLIB_ENABLE=1)")
else()
  set(UVCPP_ZLIB_ENABLE 0)
  add_compile_definitions(UVCPP_ZLIB_ENABLE=0)
  message(STATUS "zlib disabled (UVCPP_ZLIB_ENABLE=0)")
endif()

if(UVCPP_ENABLE_BROTLI)
  set(UVCPP_BROTLI_ENABLE 1)
  add_compile_definitions(UVCPP_BROTLI_ENABLE=1)
  message(STATUS "brotli enabled (UVCPP_BROTLI_ENABLE=1)")
else()
  set(UVCPP_BROTLI_ENABLE 0)
  add_compile_definitions(UVCPP_BROTLI_ENABLE=0)
  message(STATUS "brotli disabled (UVCPP_BROTLI_ENABLE=0)")
endif()

# `UVCPP_HTTP_COMPRESS_ENABLE` 不是选项，是上面两个的**或**：它答的是"这份构建的
# HTTP 正文压缩器存不存在"，而这件事现在有两个来源（gzip/deflate 来自 zlib，
# br 来自 brotli）。`uvcpp_http_server` 那套（协商 → 变体缓存 → 响应头）与
# `uvcpp_web_app` 那一条转发用的都是它 —— 少这一格，`-DUVCPP_ENABLE_BROTLI=ON`
# 配 zlib 关掉会造出一个"编进来了、却一条路都到不了"的编码器。
#
# 值写成 `(0||1)` 这种**字面量表达式**而不是算好的一位：这里要与生成头、
# 目标导出集逐字一致，而三处各自算一遍迟早会漂 —— 干脆让预处理器去算，
# 三处存的是同一个字符串（`check_config_contract.py` 的判据 ③ 量的就是这条）。
add_compile_definitions("UVCPP_HTTP_COMPRESS_ENABLE=(${UVCPP_ZLIB_ENABLE}||${UVCPP_BROTLI_ENABLE})")
message(STATUS "HTTP body compressor: UVCPP_HTTP_COMPRESS_ENABLE=(${UVCPP_ZLIB_ENABLE}||${UVCPP_BROTLI_ENABLE})")

if(UVCPP_ENABLE_OPENSSL)
  add_compile_definitions(UVCPP_OPENSSL_ENABLE=1)
  message(STATUS "OpenSSL enabled (UVCPP_OPENSSL_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_OPENSSL_ENABLE=0)
  message(STATUS "OpenSSL disabled (UVCPP_OPENSSL_ENABLE=0)")
endif()

if(UVCPP_ENABLE_NGHTTP2)
  add_compile_definitions(UVCPP_NGHTTP2_ENABLE=1)
  message(STATUS "HTTP/2 enabled (UVCPP_NGHTTP2_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_NGHTTP2_ENABLE=0)
  message(STATUS "HTTP/2 disabled (UVCPP_NGHTTP2_ENABLE=0)")
endif()

# 目录作用域这一对与下面 `_uvcpp_literal01` + `target_compile_definitions` 那两处
# **不是重复**：后者管的是库本身与 find_package 的消费者，而 tests/、examples/、
# bench/ 里有些 TU 在 include 公开头**之前**就用这个宏，靠的正是目录作用域。
# 八个既有模块都有这一对，照做。
if(UVCPP_ENABLE_QUIC)
  add_compile_definitions(UVCPP_QUIC_ENABLE=1)
  message(STATUS "QUIC enabled (UVCPP_QUIC_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_QUIC_ENABLE=0)
  message(STATUS "QUIC disabled (UVCPP_QUIC_ENABLE=0)")
endif()

if(UVCPP_ENABLE_HTTP3)
  add_compile_definitions(UVCPP_HTTP3_ENABLE=1)
  message(STATUS "HTTP/3 enabled (UVCPP_HTTP3_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_HTTP3_ENABLE=0)
  message(STATUS "HTTP/3 disabled (UVCPP_HTTP3_ENABLE=0)")
endif()

if(UVCPP_ENABLE_CAPI)
  add_compile_definitions(UVCPP_CAPI_ENABLE=1)
  message(STATUS "C ABI enabled (UVCPP_CAPI_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_CAPI_ENABLE=0)
  message(STATUS "C ABI disabled (UVCPP_CAPI_ENABLE=0)")
endif()

if(UVCPP_ENABLE_REDIS)
  add_compile_definitions(UVCPP_REDIS_ENABLE=1)
  message(STATUS "Redis client enabled (UVCPP_REDIS_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_REDIS_ENABLE=0)
  message(STATUS "Redis client disabled (UVCPP_REDIS_ENABLE=0)")
endif()

if(UVCPP_ENABLE_DB)
  add_compile_definitions(UVCPP_DB_ENABLE=1)
  message(STATUS "Database module enabled (UVCPP_DB_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_DB_ENABLE=0)
  message(STATUS "Database module disabled (UVCPP_DB_ENABLE=0)")
endif()

# ORM 的编译宏**不独立于 DB**：`UVCPP_BUILD_ORM` 在 DB 关掉时已经被强制置
# OFF，所以这里只可能是 0。公开头仍然同时守 `UVCPP_ORM_ENABLE && UVCPP_DB_ENABLE`
# 两道 —— 消费方手写 `-DUVCPP_ORM_ENABLE=1` 而没有 DB 时，得到的是空声明，
# 而不是一串 `uvcpp_db_value` 未声明的级联错误。
if(UVCPP_BUILD_ORM)
  add_compile_definitions(UVCPP_ORM_ENABLE=1)
  message(STATUS "ORM module enabled (UVCPP_ORM_ENABLE=1)")
else()
  add_compile_definitions(UVCPP_ORM_ENABLE=0)
  message(STATUS "ORM module disabled (UVCPP_ORM_ENABLE=0)")
endif()
# 五个后端宏（SQL 四个 + MongoDB）**不受主开关守卫**：主开关关掉时它们照样按"这个后端编不编"取 0。
# 写成 `if(UVCPP_ENABLE_DB) ... else 三个都 0` 的话，`uvcpp_db_factory.cpp` 里
# 那句 `#if UVCPP_DB_SQLITE_ENABLE` 在模块关掉时是**未定义标识符**（求值为 0，
# 结果碰巧一样）—— 碰巧一样的东西不该靠碰巧。
foreach(_uvcpp_db_backend SQLITE MYSQL PGSQL ODBC MONGODB)
  if(UVCPP_ENABLE_DB_${_uvcpp_db_backend})
    add_compile_definitions(UVCPP_DB_${_uvcpp_db_backend}_ENABLE=1)
  else()
    add_compile_definitions(UVCPP_DB_${_uvcpp_db_backend}_ENABLE=0)
  endif()
endforeach()

if(UVCPP_ENABLE_TRY_WRITE)
  add_compile_definitions(UVCPP_TRY_WRITE_ENABLE=1
                          UVCPP_TRY_WRITE_MIN_BYTES=${UVCPP_TRY_WRITE_MIN_BYTES})
  message(STATUS "try_write fast path enabled (UVCPP_TRY_WRITE_ENABLE=1, min ${UVCPP_TRY_WRITE_MIN_BYTES} bytes)")
else()
  add_compile_definitions(UVCPP_TRY_WRITE_ENABLE=0)
  message(STATUS "try_write fast path disabled (UVCPP_TRY_WRITE_ENABLE=0)")
endif()

# 这行 STATUS 就是派生默认值的可观测面：CI 上不传这个开关，靠的就是
# WIN32 AND UVCPP_ENABLE_QUIC 推出的 ON，配置期要能从日志里看见它。
if(UVCPP_ENABLE_UDP_GSO)
  add_compile_definitions(UVCPP_UDP_GSO_ENABLE=1)
  message(STATUS "UDP GSO/USO send path enabled (UVCPP_UDP_GSO_ENABLE=1, WIN32=${WIN32}, QUIC=${UVCPP_ENABLE_QUIC})")
else()
  add_compile_definitions(UVCPP_UDP_GSO_ENABLE=0)
  message(STATUS "UDP GSO/USO send path disabled (UVCPP_UDP_GSO_ENABLE=0)")
  # 非 Windows 走不到"用户显式打开"这一档 —— 选项那一处已经把它按回 OFF 了，
  # 所以这里不用再报一次。于是这个宏在非 Windows 上**恒为 0**，`#if
  # UVCPP_UDP_GSO_ENABLE` 守的那一整段不编进去。
endif()

# 根据 UVCPP_BUILD_EXPAND 选项排除 expand 模块
if(NOT UVCPP_BUILD_EXPAND)
  message(STATUS "Excluding expand module from build")
  # 整目录排除，别再逐文件列举：uvcpp_memory_pool.cpp 就是这么漏掉的，
  # EXPAND=OFF 时它仍被编进库。下面的 net/web/webapp/ssl 都用 FILTER 整目录。
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/expand/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/expand/")
else()
  message(STATUS "Including expand module in build (TCMalloc-like allocator)")
endif()

# 根据 UVCPP_BUILD_NET 选项排除 net 模块
if(NOT UVCPP_BUILD_NET)
  message(STATUS "Excluding net module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/net/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/net/")
else()
  message(STATUS "Including net module in build")
endif()

# 根据 UVCPP_BUILD_WEB 选项排除 web 模块
if(NOT UVCPP_BUILD_WEB)
  message(STATUS "Excluding web module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/web/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/web/")
else()
  message(STATUS "Including web module in build "
                 "(server=${UVCPP_WEB_SERVER} client=${UVCPP_WEB_CLIENT} "
                 "ws=${UVCPP_WEB_WS} static=${UVCPP_WEB_STATIC})")

  # 子特性按**文件名**摘，而不是按目录：web 层里 HTTP server/client 与
  # WS/静态服务是分开的文件，公共的 parser/common/date/request/response/
  # reply/compress 始终保留。
  if(NOT UVCPP_WEB_SERVER)
    list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/web/uvcpp_http_server\\.(cpp|h)$")
    list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/web/uvcpp_http_server\\.(cpp|h)$")
  endif()
  if(NOT UVCPP_WEB_CLIENT)
    list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/web/uvcpp_http_client\\.(cpp|h)$")
    list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/web/uvcpp_http_client\\.(cpp|h)$")
  endif()
  if(NOT UVCPP_WEB_WS)
    list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/web/uvcpp_ws_")
    list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/web/uvcpp_ws_")
  endif()
  if(NOT UVCPP_WEB_STATIC)
    list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/web/uvcpp_static_server\\.(cpp|h)$")
    list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/web/uvcpp_static_server\\.(cpp|h)$")
  endif()
endif()

# gRPC 模块（`src/grpc/`）分两半，摘法**不一样**：
#
#   - `uvcpp_grpc.{h,cpp}` 是编解码（5 字节长度前缀帧 + varint），它连 web 层
#     是什么都不知道，**任何树上都在**；
#   - `uvcpp_grpc_server.{h,cpp}` 的每一个参数都是 web 层的类型
#     （`uvcpp_http_server&`、`uvcpp_http_response&`、`http_headers`），web 关掉
#     时它的头会去 include 一个不存在的模块。
#
# 所以只摘后半截，而不是整个目录 —— 判据是"不依赖 web 的东西不该跟着一起消失"，
# 与 webapp/ssl 那几条（整个模块一个开关）不同的原因也在这：这里一个目录下住着
# 两个依赖面不同的东西。
#
# 只摘 `UVCPP_SOURCES`/`UVCPP_HEADERS` 是不够的，装出去的头也要摘 ——
# 见下面 `install` 那一段里的 `GRPC_HEADER_FILES`。
if(NOT UVCPP_BUILD_WEB)
  message(STATUS "Excluding gRPC server glue from build (web module is off)")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/grpc/uvcpp_grpc_server\\.cpp")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/grpc/uvcpp_grpc_server\\.h")
endif()

# 根据 UVCPP_BUILD_WEBAPP 选项排除 webapp 模块
if(NOT UVCPP_BUILD_WEBAPP)
  message(STATUS "Excluding webapp module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/webapp/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/webapp/")
else()
  message(STATUS "Including webapp module in build")
endif()

# 根据 UVCPP_ENABLE_OPENSSL 排除 ssl 模块
if(NOT UVCPP_ENABLE_OPENSSL)
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/ssl/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/ssl/")
else()
  message(STATUS "Including ssl module in build (OpenSSL ${OPENSSL_VERSION})")
endif()

# 根据 UVCPP_ENABLE_NGHTTP2 排除 http2 模块
if(NOT UVCPP_ENABLE_NGHTTP2)
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/http2/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/http2/")
else()
  message(STATUS "Including http2 module in build (nghttp2 ${NGHTTP2_VERSION})")
endif()

# 根据 UVCPP_ENABLE_WSDL 排除 wsdl 模块
if(NOT UVCPP_ENABLE_WSDL)
  message(STATUS "Excluding wsdl module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/wsdl/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/wsdl/")
else()
  message(STATUS "Including wsdl module in build")
endif()

# 根据 UVCPP_ENABLE_QUIC 排除 quic 模块。
# 两个列表都要排：UVCPP_SOURCES 管编不编，UVCPP_HEADERS 管这些头会不会被当成
# 「本库的公开头」参与后续的安装/导出判断。
if(NOT UVCPP_ENABLE_QUIC)
  message(STATUS "Excluding quic module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/quic/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/quic/")
else()
  # CI 要 grep 这一行 —— 开关的降级是普通变量 set()，降级之后 CMakeCache.txt 里
  # 仍然是 `UVCPP_ENABLE_QUIC:BOOL=ON`，只 grep cache 会得到一个假绿。
  message(STATUS "Including quic module in build (ngtcp2 ${NGTCP2_VERSION})")

  # 「开了 QUIC 但目录是空的」必须当场红，不能绿。
  # 否则那棵树能同时骗过三道看起来很像门禁的东西：cache 里 QUIC=ON、
  # configure 日志里有 "ngtcp2 integrated"、编译也过 —— 而 src/quic/ 一个 .cpp
  # 都没有，**零行 QUIC 代码被编译过**。这与 h2 job 立三道门禁是同一个教训：
  # 「没测」必须表现为**失败**，而不是表现为**通过**。
  if(NOT QUIC_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_ENABLE_QUIC=ON 但 src/quic/ 下一个文件都没有 —— 这个配置会编出"
      "一个不含任何 QUIC 代码的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()
endif()

# 根据 UVCPP_ENABLE_HTTP3 排除 http3 模块。形状与上面 quic 那段逐字相同 ——
# 包括为什么两个列表都要排。
if(NOT UVCPP_ENABLE_HTTP3)
  message(STATUS "Excluding http3 module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/http3/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/http3/")
else()
  # CI 要 grep 这一行，理由与 quic 那句相同（降级是普通变量 set()，cache 里
  # 仍然是 ON）。
  message(STATUS "Including http3 module in build (nghttp3 ${NGHTTP3_VERSION})")

  # 「开了 HTTP3 但目录是空的」同样必须当场红。这一格比 quic 那格更值得防：
  # h3 的公开面在 web 层里是**可选接线**，一个空的 src/http3/ 不会让任何东西
  # 编译失败 —— 它会编出一个"h3 开关是 ON、但一条 h3 代码都没有"的库，
  # 而配置日志、cache、构建全绿。
  if(NOT HTTP3_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_ENABLE_HTTP3=ON 但 src/http3/ 下一个文件都没有 —— 这个配置会编出"
      "一个不含任何 HTTP/3 代码的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()
endif()

# 根据 UVCPP_ENABLE_CAPI 排除 capi 模块。形状与上面 quic/http3 那两段逐字相同
# —— 包括为什么两个列表都要排（SOURCES 管编不编，HEADERS 管会不会进安装/导出）。
if(NOT UVCPP_ENABLE_CAPI)
  message(STATUS "Excluding capi module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/capi/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/capi/")
else()
  # CI 要 grep 这一行，理由与 quic/http3 那两句相同（降级是普通变量 set()，
  # cache 里仍然是 ON）。
  message(STATUS "Including capi module in build (C ABI)")

  # 「开了 CAPI 但目录是空的」必须当场红，不能绿 —— 这一格比 quic/http3 那两格
  # 更值得防：C 面是**纯增量**的（它不接进任何既有编译路径，没有它别的模块照样
  # 编得过、跑得动），所以一个空的 src/capi/ 会编出一个"开关是 ON、一行 C 面
  # 代码都没有"的库，而 cache、configure 日志、构建、测试**全绿**。
  if(NOT CAPI_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_ENABLE_CAPI=ON 但 src/capi/ 下一个文件都没有 —— 这个配置会编出"
      "一个不含任何 C ABI 代码的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()

  # ---------------------------------------------------------------------------
  # 子模块过滤：C 面**按模块分文件**，每一份子头该不该存在，由它背后那个模块
  # 的开关说了算 —— 与上面 `src/webapp/`、`src/http2/` 那两段的纪律是同一条，
  # 只是这一层多了一级（capi 挂在 web 上，而 webapp / h2 / quic / h3 是它的
  # 可选下层）。`UVCPP_ENABLE_CAPI` 的守卫链只保证 NET + WEB 必然开着，
  # **不保证** webapp 开着（它默认 OFF），更不保证 h2 / quic / h3 开着。
  #
  # 这一段是**量出来的**，不是预防性加上去的。批 2 推上去之后，Linux 与 macOS
  # 的 `full` 格（`WEB=ON`、`WEBAPP` 取默认 OFF、`CAPI=ON`）第一次就红了，红的
  # 是 `src/webapp/uvcpp_web_json.h:39: fatal error: nlohmann/json.hpp: No such
  # file or directory`，编译的单元是 `src/capi/uvcpp_c_webapp.cpp` —— 看起来像
  # "依赖装漏了"，实际是"模块过滤漏了"：nlohmann 是 `if(UVCPP_BUILD_WEBAPP)`
  # 那段 `target_link_libraries` 挂上去的，而 cpp 那边照样把这个 TU 塞进了源列表。
  # 与 1.4.2 那次 `9ee0027` 是同一条教训的第三次：**C 面不许依赖一个它够不着的
  # 特性** —— 前两次是"代码里 include 了一个没开的模块的头"，这一次是"构建图上
  # 编了一个没开的模块的文件"。
  #
  # 为什么过滤写在 CMake 而不是文件里的 `#if UVCPP_XXX_ENABLE`：与 C++ 那边同一个
  # 理由 —— "哪些 .cpp 进了这一趟编译"在 `cmake --build` 的源列表里看得见，写在
  # `#if` 里则要编一遍才知道，而"编了一个空的 TU"是**全绿**的。
  #
  # 这张表是唯一一处写这件事的地方：源列表与安装头两处都从 `UVCPP_CAPI_DISABLED`
  # 派生（安装那处在文件末尾，见 `CAPI_HEADER_FILES`）。
  set(UVCPP_CAPI_DISABLED "")
  foreach(_uvcpp_capi_pair
      "UVCPP_BUILD_WEBAPP:uvcpp_c_webapp"     # app / 路由 / 中间件 / 静态 / ws 路由
      "UVCPP_ENABLE_NGHTTP2:uvcpp_c_http2"    # h2 session / connection
      "UVCPP_ENABLE_QUIC:uvcpp_c_quic"        # QUIC client / server / connection
      "UVCPP_ENABLE_HTTP3:uvcpp_c_http3"      # h3 connection
      "UVCPP_ENABLE_DB:uvcpp_c_db"            # 连接 / 参数 / 结果集 / 池 / 异步
    )
    string(REPLACE ":" ";" _uvcpp_capi_mv "${_uvcpp_capi_pair}")
    list(GET _uvcpp_capi_mv 0 _uvcpp_capi_opt)
    list(GET _uvcpp_capi_mv 1 _uvcpp_capi_base)
    if(NOT ${_uvcpp_capi_opt})
      list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/capi/${_uvcpp_capi_base}\\.cpp$")
      list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/capi/${_uvcpp_capi_base}\\.h$")
      list(APPEND UVCPP_CAPI_DISABLED "${_uvcpp_capi_base}")
      message(STATUS "  capi: 排除 ${_uvcpp_capi_base}（${_uvcpp_capi_opt}=OFF）")
    endif()
  endforeach()
endif()

# 根据 UVCPP_ENABLE_DB 排除 db 模块。形状与上面 capi 那段逐字相同 —— 包括
# 为什么两个列表都要排（SOURCES 管编不编，HEADERS 管会不会进安装/导出）。
if(NOT UVCPP_ENABLE_DB)
  message(STATUS "Excluding db module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/db/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/db/")
else()
  # CI 要 grep 这一行，理由与 quic/http3/capi 那几句相同（单个后端的降级是
  # 普通变量 set()，cache 里仍然是 ON）。
  message(STATUS "Including db module in build (database integration)")

  # 「开了 DB 但目录是空的」必须当场红，不能绿 —— 与 capi 那一格同一个理由：
  # 一个空的 src/db/ 会编出一个"开关是 ON、一行数据库代码都没有"的库，而
  # cache、configure 日志、构建、测试**全绿**。
  if(NOT DB_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_ENABLE_DB=ON 但 src/db/ 下一个文件都没有 —— 这个配置会编出一个"
      "不含任何数据库代码的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()
endif()

# 根据 UVCPP_BUILD_ORM 排除 orm 模块。形状与 db/capi 那两段逐字相同 ——
# 包括为什么两个列表都要排（SOURCES 管编不编，HEADERS 管会不会进安装/导出）。
# 它只影响 `src/orm/`，不改变 `src/db/` 的任何行为。
if(NOT UVCPP_BUILD_ORM)
  message(STATUS "Excluding orm module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/orm/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/orm/")
else()
  message(STATUS "Including orm module in build (model metadata)")
  if(NOT ORM_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_BUILD_ORM=ON 但 src/orm/ 下一个文件都没有 —— 这个配置会编出一个"
      "不含任何 ORM 元数据代码的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()
endif()

# 根据 UVCPP_ENABLE_REDIS 排除 redis 模块。形状与上面 capi/db 那两段逐字相同 ——
# 包括为什么两个列表都要排（SOURCES 管编不编，HEADERS 管会不会进安装/导出）。
if(NOT UVCPP_ENABLE_REDIS)
  message(STATUS "Excluding redis module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/redis/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/redis/")
else()
  message(STATUS "Including redis module in build (built-in RESP2/RESP3 client)")

  # 「开了开关但目录是空的」必须当场红，理由与 quic/http3/capi/db 那几格逐字
  # 相同：一个空的 src/redis/ 会编出一个"开关是 ON、一行 Redis 代码都没有"的库，
  # 而 cache、configure 日志、构建、测试**全绿**。
  if(NOT REDIS_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_ENABLE_REDIS=ON 但 src/redis/ 下一个文件都没有 —— 这个配置会编出一个"
      "不含任何 Redis 代码的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()
endif()

# 根据 UVCPP_ENABLE_YYJSON 排除 yyjson 模块。形状与上面 capi/db 那两段逐字相同
# —— 包括为什么两个列表都要排（SOURCES 管编不编，HEADERS 管会不会进安装/导出）。
#
# 与它们唯一的差别：这一段关掉的**只是我们自己的那一层**（`src/yyjson/`）。
# FetchContent 取下来的 yyjson 由上面那个 `if(UVCPP_ENABLE_YYJSON)` 段自己管，
# 它在这个开关为 OFF 时**根本不下载**。
if(NOT UVCPP_ENABLE_YYJSON)
  message(STATUS "Excluding yyjson module from build")
  list(FILTER UVCPP_SOURCES EXCLUDE REGEX "src/yyjson/")
  list(FILTER UVCPP_HEADERS EXCLUDE REGEX "src/yyjson/")
else()
  message(STATUS "Including yyjson module in build (yyjson ${YYJSON_VERSION})")

  # 「开了开关但目录是空的」同样必须当场红，理由与 quic/http3/capi/db 那几格
  # 逐字相同：一个空的 src/yyjson/ 会编出一个"开关是 ON、一行 yyjson 代码都没有"
  # 的库，而 cache、configure 日志、构建、测试**全绿**。
  if(NOT YYJSON_SRC_FILES)
    message(FATAL_ERROR
      "UVCPP_ENABLE_YYJSON=ON 但 src/yyjson/ 下一个文件都没有 —— 这个配置会编出"
      "一个不含任何 yyjson 后端的库，而且一路绿。要么把源文件补上，要么关掉这个开关。")
  endif()
endif()

# 所有依赖发现与自动降级都结束了：这时才做 REQUIRE 断言与汇总，避免
# "配置期说带了某一个模块、后面因为缺依赖又被悄悄关掉"。
uvcpp_check_required_features()
uvcpp_print_summary()

# Create uvcpp targets according to user selection.
# Shared target
if(UVCPP_BUILD_SHARED)
  add_library(uvcpp SHARED ${UVCPP_SOURCES} ${UVCPP_HEADERS})
  target_link_libraries(uvcpp PRIVATE ${LIBUV_LIB})
  if (WIN32)
    target_compile_definitions(uvcpp PRIVATE UVCPP_EXPORTS)
    target_link_libraries(uvcpp PRIVATE ws2_32 iphlpapi psapi userenv)
  endif()
  # 系统 libuv 那棵树（发行版包的 `.deb`/`.rpm`）**必须**把 libuv 放进导出的
  # link interface：公开头里有 `<uv.h>`，使用者也常直接调 `uv_*`，光靠 `.so` 的
  # DT_NEEDED 只能让库**加载**得起来，不能让使用者的链接行拿到 `-luv`。本机量过
  # 这个形状：`find_package(uvcpp)` 之后调 `uv_version_string()` 直接
  # `DSO missing from command line`。
  #
  # 导出用**裸名字** `uv` 是有意的：这条分支下 `uv` 不是 CMake target（`LIBUV_LIB`
  # 是 `find_library` 的绝对路径），导出后就是一个普通库名，使用者 `-luv` 由链接器
  # 在系统库目录里找 —— 发行版包的场景正是如此。FetchContent 那条分支不能这么做
  # —— 那里的 `uv` 是真 target，作为接口依赖导出后，使用者会得到
  # "link interface contains uv but the target was not found"。
  #
  # 但**树内**必须用绝对路径（`BUILD_INTERFACE`）：这台构建机上的 libuv 未必在链接器
  # 的默认搜索路径里（macOS 的 brew libuv 在 /opt/homebrew/lib），裸 `-luv` 会让
  # 每个链接 `uvcpp` 的目标直接失败 —— 2026-10-18 的 macOS CI 十一个共享库格子就
  # 是这么红的。`INSTALL_INTERFACE` 只影响导出后的使用方，所以两条各归各位。
  if (NOT UVCPP_LIBUV_FROM_SOURCE)
    target_link_libraries(uvcpp INTERFACE
      $<BUILD_INTERFACE:${LIBUV_LIB}>
      $<INSTALL_INTERFACE:uv>)
  endif()
  if (UVCPP_BUILD_LIBUV_FROM_SOURCE)
    add_library(uvcpp_s SHARED ${UVCPP_SOURCES} ${UVCPP_HEADERS})
    target_link_libraries(uvcpp_s PRIVATE ${LIBUV_LIB})
    if (WIN32)
      target_compile_definitions(uvcpp_s PRIVATE UVCPP_EXPORTS)
      target_link_libraries(uvcpp_s PRIVATE ws2_32 iphlpapi psapi userenv)
    endif()
  endif()
endif()

# Static target
if(UVCPP_BUILD_STATIC)
  add_library(uvcpp_a STATIC ${UVCPP_SOURCES} ${UVCPP_HEADERS})
  target_link_libraries(uvcpp_a PRIVATE ${LIBUV_LIB})
  if (WIN32)
    target_link_libraries(uvcpp_a PRIVATE ws2_32 iphlpapi psapi userenv)
  endif()
  if (UVCPP_BUILD_LIBUV_FROM_SOURCE)
    add_library(uvcpp_a_s STATIC ${UVCPP_SOURCES} ${UVCPP_HEADERS})
    target_link_libraries(uvcpp_a_s PRIVATE ${LIBUV_LIB})
    if (WIN32)
      target_link_libraries(uvcpp_a_s PRIVATE ws2_32 iphlpapi psapi userenv)
    endif()
  endif()
endif()

# Windows 7 build-time import check.  The configure-time version guard above
# catches the known libuv 1.45+ mistake before a long build; this catches a
# dependency that slipped in through another link path.  It is intentionally a
# post-build check: the failure is about the bytes that were actually linked.
if(WIN32 AND _uvcpp_target_win7)
  if(NOT CMAKE_OBJDUMP)
    find_program(_uvcpp_win7_objdump NAMES objdump llvm-objdump)
  else()
    set(_uvcpp_win7_objdump "${CMAKE_OBJDUMP}")
  endif()
  if(NOT _uvcpp_win7_objdump)
    message(WARNING
      "Windows 7 target: no objdump found; the Win8+ import check is skipped. "
      "The AppVeyor package job still checks the final DLL.")
  else()
    foreach(_uvcpp_win7_tgt uvcpp uvcpp_s)
      if(TARGET ${_uvcpp_win7_tgt})
        get_target_property(_uvcpp_win7_type ${_uvcpp_win7_tgt} TYPE)
        if(_uvcpp_win7_type STREQUAL "SHARED_LIBRARY")
          add_custom_command(TARGET ${_uvcpp_win7_tgt} POST_BUILD
            COMMAND "${CMAKE_COMMAND}"
              "-DOBJDUMP=${_uvcpp_win7_objdump}"
              "-DARTIFACT=$<TARGET_FILE:${_uvcpp_win7_tgt}>"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/check_win7_imports.cmake"
            COMMENT "Checking ${_uvcpp_win7_tgt} for Win8+ imports"
            VERBATIM)
        endif()
      endif()
    endforeach()
  endif()
endif()

# Use target-based include directories so exported/installable targets do not
# contain absolute source-tree paths. During build use the source include
# directory; when installed consumers should use the installed "include".
#
# `include/libuv` 只在**我们自己编了 libuv** 时才进安装接口：那种安装会执行
# 下面那条 `install(DIRECTORY .../include/ DESTINATION include/libuv)`，路径
# 一定存在。用系统 libuv 时根本不会装这个目录，把它写进
# INTERFACE_INCLUDE_DIRECTORIES 会让每个 `find_package(uvcpp)` 的使用者在
# generate 阶段直接报 "includes non-existent path"。
set(_uvcpp_libuv_install_include "")
if(UVCPP_LIBUV_FROM_SOURCE)
  set(_uvcpp_libuv_install_include "$<INSTALL_INTERFACE:include/libuv>")
endif()
if (TARGET uvcpp)
  target_include_directories(uvcpp PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
    # 公开头写的是 `#include <uv.h>`。用 FetchContent 编 libuv 时，它的头装
    # 在 include/libuv/（下面那条 install 规则），不给消费者这一条就找不到。
    ${_uvcpp_libuv_install_include}
  )
endif()
if (TARGET uvcpp_a)
  target_include_directories(uvcpp_a PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
    # 公开头写的是 `#include <uv.h>`。用 FetchContent 编 libuv 时，它的头装
    # 在 include/libuv/（下面那条 install 规则），不给消费者这一条就找不到。
    ${_uvcpp_libuv_install_include}
  )
endif()
if (TARGET uvcpp_s)
  target_include_directories(uvcpp_s PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
    # 公开头写的是 `#include <uv.h>`。用 FetchContent 编 libuv 时，它的头装
    # 在 include/libuv/（下面那条 install 规则），不给消费者这一条就找不到。
    ${_uvcpp_libuv_install_include}
  )
endif()
if (TARGET uvcpp_a_s)
  target_include_directories(uvcpp_a_s PUBLIC
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:include>
    # 公开头写的是 `#include <uv.h>`。用 FetchContent 编 libuv 时，它的头装
    # 在 include/libuv/（下面那条 install 规则），不给消费者这一条就找不到。
    ${_uvcpp_libuv_install_include}
  )
endif()

# HTTP/3：nghttp3 的 include 目录**得我们自己挂**,不能指望链接传递。
#
# 与 ngtcp2 那一处**实质不同**,别照着它以为"链上就有了":ngtcp2 的
# `lib/CMakeLists.txt:131` 给 `ngtcp2_static` 挂了 `PUBLIC ${ngtcp2_INCLUDE_DIRS}`,
# 所以 ngtcp2 的头顺着 target_link_libraries 自己流过来;nghttp3 的
# `lib/CMakeLists.txt:115` 只写了 `INTERFACE $<INSTALL_INTERFACE:include>` ——
# build 侧**一个字都没有**,它自己那些头是靠 `lib/CMakeLists.txt:27-30` 的
# **目录级** `include_directories()` 找到的,那个作用域出不了 nghttp3 自己的目录。
# 不挂这两条,`uvcpp_h3_nghttp3.h` 里那句 `#include <nghttp3/nghttp3.h>` 直接
# 找不到文件。两条都要:前者是源码树里的 `lib/includes`,后者是 configure_file
# 生成的 `nghttp3/version.h`(它落在构建树里)。
#
# PRIVATE:只有 `src/http3/*.cpp` 需要它,公开头一个字都不引用 nghttp3 —— 这正是
# `uvcpp_h3_nghttp3.h` 存在且**不装出去**的理由。这里**不套** `$<BUILD_INTERFACE:>`,
# 而上面那些链接依赖套了:PRIVATE 的 include 目录根本不会进
# `INTERFACE_INCLUDE_DIRECTORIES`,绝对路径没有机会被 `install(EXPORT)` 看见;
# 而 PRIVATE 的**链接**依赖会在静态库上以 `$<LINK_ONLY:...>` 写进
# `INTERFACE_LINK_LIBRARIES`,那才是上面必须包起来的原因。包在这里只会让人以为
# 它在防一件不存在的事。
if(UVCPP_ENABLE_HTTP3)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      # **BEFORE**：runner 镜像的 `/opt/homebrew/include` 里可能也有一份
      # nghttp3 头；让我们的源码树那一份永远排在最前。
      target_include_directories(${_tgt} BEFORE PRIVATE
        "${_uvcpp_nghttp3_src}/lib/includes"
        "${_uvcpp_nghttp3_bin}/lib/includes")
    endif()
  endforeach()
endif()

# MSVC：`/Zc:preprocessor`（符合标准的预处理器）必须**跟着导出的目标走**。
#
# 理由见 `src/uvcpp/uvcpp_json_reflect.h` 里 `UVCPP_JSON_FIELDS` 上面那段：
# 传统预处理器转发不了 `__VA_ARGS__`，那个宏在传统模式下编不过。上面 `/utf-8`
# 那处用的是 `add_compile_options`，而它是**目录作用域**的、进不了导出集
# （那段注释里已经写明这条）—— 所以这里按目标挂 INTERFACE：`find_package(uvcpp)`
# 的消费者自动继承，本仓的测试/示例/bench 也走同一条路（它们都 link 这四个
# 目标之一，INTERFACE 选项会跟着传下去）。
#
# **故意不用 `add_compile_options`**：那会顺着 `add_subdirectory` 连 zlib / libuv
# 的 **C 源**一起带上（`/utf-8` 带上无妨，替别人的构建改预处理器不是本仓的事）。
# `clang-cl` 不认这个开关，所以只给 cl —— 而且**判的是消费者的编译器**：
# 生成器表达式在拿到这个目标的工程里求值，`find_package(uvcpp)` 的人是 clang-cl
# 就一个字节都收不到。
# `/Zc:preprocessor` 是 VS2019 16.5（cl 19.25）才有的。VS2015/2017 的 cl
# 同样会 `D8021`，所以版本必须判在这里；VS2013/2015/2017 上 `UVCPP_JSON_FIELDS`
# 反射宏不可用（webapp 本身仍可编，见 docs/compatibility.md）。
if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
   CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "19.25")
  foreach(_uvcpp_tgt uvcpp uvcpp_a uvcpp_s uvcpp_a_s)
    if(TARGET ${_uvcpp_tgt})
      # 生成器表达式！`INTERFACE` 选项会被原样写进导出集、在**消费者**那边
      # 求值，写死字面量的话 clang-cl 的消费者会白挨一个它不认的开关。
      target_compile_options(${_uvcpp_tgt} INTERFACE
                             $<$<COMPILE_LANG_AND_ID:CXX,MSVC>:/Zc:preprocessor>)
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# 生成 uvcpp_config.h —— 让「宏集与 DLL 不一致」从运行时垃圾值变成编译期硬失败
# ---------------------------------------------------------------------------
# 下面那批 PUBLIC 编译定义只覆盖 `find_package(uvcpp)` 这条路径。走**预编译包 +
# pkg-config** 的消费者不经过 CMake，一个宏都拿不到：宏未定义 ⇒ 公开头里的
# `#if UVCPP_XXX_ENABLE` 求值为 0 ⇒ 被它守卫的**成员布局**与 DLL 不一致，
# 内联访问器按错误偏移读成员，**静默**返回垃圾值（无编译错误、无链接错误、
# 无运行时告警）。所以把这份宏集再落成一个头，由每个公开头在**自己的模块守卫
# 之前**包含：
#     外部已定义且与本包不同 -> #error（硬失败）
#     外部未定义             -> 取本包的构建值
# 后一半才是让"一个宏都不写"的消费者**正确**的那一半。
#
# 位置必须在**所有静默降级之后**（UVCPP_ENABLE_OPENSSL/_NGHTTP2/_BUILD_WEBAPP
# 在依赖缺失时会被改成 OFF，见上面）：放在选项区会生成一份说 1、而编译定义说 0
# 的头，默认构建的第一个 TU 就 #error。
#
# 值先落成字面量，**同时**喂给 configure_file 与 target_compile_definitions：
# 两处从结构上不可能漂移 —— 这份头存在的理由就是消掉"多份真相源"，它自己不能
# 变成新的一份。
function(_uvcpp_literal01 _out _var)
  if(${_var})
    set(${_out} 1 PARENT_SCOPE)
  else()
    set(${_out} 0 PARENT_SCOPE)
  endif()
endfunction()

# 注意：宏叫 UVCPP_ENABLE_MEMORY_POOL，但开关选项是 UVCPP_BUILD_EXPAND。
_uvcpp_literal01(UVCPP_ENABLE_MEMORY_POOL UVCPP_BUILD_EXPAND)
_uvcpp_literal01(UVCPP_NET_ENABLE       UVCPP_BUILD_NET)
_uvcpp_literal01(UVCPP_WEB_ENABLE       UVCPP_BUILD_WEB)
_uvcpp_literal01(UVCPP_WEB_SERVER_ENABLE UVCPP_WEB_SERVER)
_uvcpp_literal01(UVCPP_WEB_CLIENT_ENABLE UVCPP_WEB_CLIENT)
_uvcpp_literal01(UVCPP_WEB_WS_ENABLE     UVCPP_WEB_WS)
_uvcpp_literal01(UVCPP_WEB_STATIC_ENABLE UVCPP_WEB_STATIC)
_uvcpp_literal01(UVCPP_WEBAPP_ENABLE    UVCPP_BUILD_WEBAPP)
_uvcpp_literal01(UVCPP_WSDL_ENABLE      UVCPP_ENABLE_WSDL)
_uvcpp_literal01(UVCPP_YYJSON_ENABLE    UVCPP_ENABLE_YYJSON)
_uvcpp_literal01(UVCPP_ZLIB_ENABLE      UVCPP_ENABLE_ZLIB)
_uvcpp_literal01(UVCPP_BROTLI_ENABLE    UVCPP_ENABLE_BROTLI)
# 派生值：不是开关，是上面那两个的或。**必须在 `_uvcpp_literal01` 之后**（它要的是
# 字面量的 0/1，不是 ON/OFF），且与上面 `add_compile_definitions` 那一处同源 ——
# 两处从结构上不可能漂移，理由见那里。
set(UVCPP_HTTP_COMPRESS_ENABLE "(${UVCPP_ZLIB_ENABLE}||${UVCPP_BROTLI_ENABLE})")
_uvcpp_literal01(UVCPP_OPENSSL_ENABLE   UVCPP_ENABLE_OPENSSL)
_uvcpp_literal01(UVCPP_NGHTTP2_ENABLE   UVCPP_ENABLE_NGHTTP2)
_uvcpp_literal01(UVCPP_QUIC_ENABLE      UVCPP_ENABLE_QUIC)
_uvcpp_literal01(UVCPP_HTTP3_ENABLE     UVCPP_ENABLE_HTTP3)
_uvcpp_literal01(UVCPP_CAPI_ENABLE      UVCPP_ENABLE_CAPI)
_uvcpp_literal01(UVCPP_REDIS_ENABLE     UVCPP_ENABLE_REDIS)
_uvcpp_literal01(UVCPP_DB_ENABLE        UVCPP_ENABLE_DB)
_uvcpp_literal01(UVCPP_DB_SQLITE_ENABLE UVCPP_ENABLE_DB_SQLITE)
_uvcpp_literal01(UVCPP_DB_MYSQL_ENABLE  UVCPP_ENABLE_DB_MYSQL)
_uvcpp_literal01(UVCPP_DB_PGSQL_ENABLE  UVCPP_ENABLE_DB_PGSQL)
_uvcpp_literal01(UVCPP_DB_ODBC_ENABLE   UVCPP_ENABLE_DB_ODBC)
_uvcpp_literal01(UVCPP_DB_MONGODB_ENABLE UVCPP_ENABLE_DB_MONGODB)
_uvcpp_literal01(UVCPP_DB_ORACLE_ENABLE UVCPP_ENABLE_DB_ORACLE)
_uvcpp_literal01(UVCPP_ORM_ENABLE       UVCPP_BUILD_ORM)
# 名字两边**一样**，这是这份文件里唯一的一处（别的都是 `UVCPP_ENABLE_X` 对
# `UVCPP_X_ENABLE`）。理由：它不属于那两个族里的任何一个 —— 既不是"开关某个
# 模块"（`UVCPP_ENABLE_*`），也不只是"这份依赖怎么来"（`*_FROM_SOURCE`，那两个
# 连宏都没有）。它同时是后两者，而且使用者要从生成头里看出这份产物走的是哪条路，
# 所以两边同名最省事：`if(UVCPP_DB_RUNTIME_LOAD)` 在 CMake 里读的是那个
# `option()`（ON/OFF），在源码里读的是这个字面量（1/0），指的是同一件事。
_uvcpp_literal01(UVCPP_DB_RUNTIME_LOAD    UVCPP_DB_RUNTIME_LOAD)
_uvcpp_literal01(UVCPP_TRY_WRITE_ENABLE UVCPP_ENABLE_TRY_WRITE)
_uvcpp_literal01(UVCPP_UDP_GSO_ENABLE   UVCPP_ENABLE_UDP_GSO)

# 值宏：空字面量会让 `#if X != ` 变成语法错误，宁可在 configure 期就停下。
if("${UVCPP_TRY_WRITE_MIN_BYTES}" STREQUAL "")
  message(FATAL_ERROR "UVCPP_TRY_WRITE_MIN_BYTES 为空，生成头会产出空字面量")
endif()

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/include/uvcpp")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/uvcpp_config.h.in"
  "${CMAKE_BINARY_DIR}/include/uvcpp/uvcpp_config.h"
  @ONLY)

# nlohmann/json 必须 **PUBLIC** 链接：webapp 的公开头（uvcpp_web_json.h、
# uvcpp_web_request.h、uvcpp_web_response.h）里出现了 uvcpp_json（即
# nlohmann::json），使用者的翻译单元也要能看到它的头文件。
#
# 它是 INTERFACE 库（header-only），所以不产生 DLL，CI 的 DLL 拷贝步骤
# 不需要为它加项。
if (UVCPP_BUILD_WEBAPP)
  foreach (_uvcpp_t uvcpp uvcpp_a uvcpp_s uvcpp_a_s)
    if (TARGET ${_uvcpp_t})
      target_link_libraries(${_uvcpp_t} PUBLIC nlohmann_json::nlohmann_json)
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# 模块使能宏必须作为 **PUBLIC 编译定义**挂在库目标上
# ---------------------------------------------------------------------------
# 上面那批 `add_compile_definitions(UVCPP_XXX_ENABLE=...)` 是**目录作用域**的：
# 它们只作用于本工程内编译的单元，**不会进入导出的 uvcppTargets.cmake**。
#
# 而公开头文件里到处是这种守卫：
#     src/web/uvcpp_http_request.h:  #if UVCPP_WEB_ENABLE
#     src/uvcpp/uvcpp_alloc.h:       #if UVCPP_ENABLE_MEMORY_POOL
#     src/ssl/uvcpp_ssl.h:           #if UVCPP_OPENSSL_ENABLE
#     src/web/uvcpp_http_compress.h: #if UVCPP_ZLIB_ENABLE
#
# 外部工程 `find_package(uvcpp)` 之后这些宏都是**未定义**的，`#if` 求值为 0，
# 于是：
#   - web/ssl 的类被整段编译掉 —— 使用者拿到的是"类不存在"的级联语法错误；
#   - `UVCPP_ENABLE_MEMORY_POOL` 更要命：uvcpp_alloc.h 会走另一条分支，
#     使用者 TU 里的分配器与已编译的 uvcpp.dll **不是同一套**，是 ABI 不一致。
#
# 这一条只有真正被外部工程引用时才会暴露：本仓库自己的构建和测试都在同一个
# 目录作用域下，宏永远是有定义的，所以怎么测都是绿的。
foreach (_uvcpp_t uvcpp uvcpp_a uvcpp_s uvcpp_a_s)
  if (TARGET ${_uvcpp_t})
    # 值取自上面 `_uvcpp_literal01` 算出的那一份，与 uvcpp_config.h 同源。
    target_compile_definitions(${_uvcpp_t} PUBLIC
      UVCPP_ENABLE_MEMORY_POOL=${UVCPP_ENABLE_MEMORY_POOL}
      UVCPP_NET_ENABLE=${UVCPP_NET_ENABLE}
      UVCPP_WEB_ENABLE=${UVCPP_WEB_ENABLE}
      UVCPP_WEB_SERVER_ENABLE=${UVCPP_WEB_SERVER_ENABLE}
      UVCPP_WEB_CLIENT_ENABLE=${UVCPP_WEB_CLIENT_ENABLE}
      UVCPP_WEB_WS_ENABLE=${UVCPP_WEB_WS_ENABLE}
      UVCPP_WEB_STATIC_ENABLE=${UVCPP_WEB_STATIC_ENABLE}
      UVCPP_WEBAPP_ENABLE=${UVCPP_WEBAPP_ENABLE}
      UVCPP_WSDL_ENABLE=${UVCPP_WSDL_ENABLE}
      UVCPP_YYJSON_ENABLE=${UVCPP_YYJSON_ENABLE}
      UVCPP_ZLIB_ENABLE=${UVCPP_ZLIB_ENABLE}
      UVCPP_BROTLI_ENABLE=${UVCPP_BROTLI_ENABLE}
      "UVCPP_HTTP_COMPRESS_ENABLE=${UVCPP_HTTP_COMPRESS_ENABLE}"
      UVCPP_OPENSSL_ENABLE=${UVCPP_OPENSSL_ENABLE}
      UVCPP_NGHTTP2_ENABLE=${UVCPP_NGHTTP2_ENABLE}
      UVCPP_QUIC_ENABLE=${UVCPP_QUIC_ENABLE}
      UVCPP_HTTP3_ENABLE=${UVCPP_HTTP3_ENABLE}
      UVCPP_CAPI_ENABLE=${UVCPP_CAPI_ENABLE}
      UVCPP_REDIS_ENABLE=${UVCPP_REDIS_ENABLE}
      UVCPP_DB_ENABLE=${UVCPP_DB_ENABLE}
      UVCPP_DB_SQLITE_ENABLE=${UVCPP_DB_SQLITE_ENABLE}
      UVCPP_DB_MYSQL_ENABLE=${UVCPP_DB_MYSQL_ENABLE}
      UVCPP_DB_PGSQL_ENABLE=${UVCPP_DB_PGSQL_ENABLE}
      UVCPP_DB_ODBC_ENABLE=${UVCPP_DB_ODBC_ENABLE}
      UVCPP_DB_MONGODB_ENABLE=${UVCPP_DB_MONGODB_ENABLE}
      UVCPP_DB_ORACLE_ENABLE=${UVCPP_DB_ORACLE_ENABLE}
      UVCPP_DB_RUNTIME_LOAD=${UVCPP_DB_RUNTIME_LOAD}
      UVCPP_ORM_ENABLE=${UVCPP_ORM_ENABLE}
      UVCPP_TRY_WRITE_ENABLE=${UVCPP_TRY_WRITE_ENABLE}
      UVCPP_TRY_WRITE_MIN_BYTES=${UVCPP_TRY_WRITE_MIN_BYTES}
      UVCPP_UDP_GSO_ENABLE=${UVCPP_UDP_GSO_ENABLE}
      UVCPP_LIBUV_HEX=${UVCPP_LIBUV_HEX}
      UVCPP_TARGET_WINVER=${UVCPP_WINVER}
      UVCPP_HAVE_FS_MKSTEMP=${UVCPP_HAVE_FS_MKSTEMP}
      UVCPP_HAVE_FS_LUTIME=${UVCPP_HAVE_FS_LUTIME}
      UVCPP_HAVE_FS_SYSTEM_ERROR=${UVCPP_HAVE_FS_SYSTEM_ERROR}
      UVCPP_HAVE_UDP_RECVMMSG=${UVCPP_HAVE_UDP_RECVMMSG}
      UVCPP_HAVE_TRY_WRITE2=${UVCPP_HAVE_TRY_WRITE2}
      UVCPP_HAVE_AVAILABLE_PARALLELISM=${UVCPP_HAVE_AVAILABLE_PARALLELISM}
      UVCPP_HAVE_METRICS=${UVCPP_HAVE_METRICS}
      UVCPP_HAVE_OS_GROUP=${UVCPP_HAVE_OS_GROUP}
      UVCPP_HAVE_PASSWD2=${UVCPP_HAVE_PASSWD2}
      UVCPP_HAVE_TCP_REUSEPORT=${UVCPP_HAVE_TCP_REUSEPORT}
      UVCPP_HAVE_UDP_REUSEPORT=${UVCPP_HAVE_UDP_REUSEPORT}
    )
    if(WIN32 AND NOT UVCPP_WINVER STREQUAL "0x000000")
      target_compile_definitions(${_uvcpp_t} PUBLIC
        _WIN32_WINNT=${UVCPP_WINVER}
        WINVER=${UVCPP_WINVER}
      )
    endif()
  endif()
endforeach()

# ---------------------------------------------------------------------------
# C ABI 的导出宏：`UVCPP_C_API`（**不是** `UVCPP_API`）
# ---------------------------------------------------------------------------
# 上面那一批 `UVCPP_XXX_ENABLE` 说的是"这份库里有哪些模块"；这一条说的是"这份
# 产物是 DLL 还是静态库"，而 C 面的那枚宏需要这个信息（见
# `src/capi/uvcpp_c_common.h` 里它自己的注释）：
#
#   - `UVCPP_C_BUILD`  → **私有**定义在 SHARED 目标上：编 DLL 自己那一趟，
#                        `extern "C" __declspec(dllexport)` 出去；
#   - `UVCPP_C_SHARED` → **PUBLIC** 定义在 SHARED 目标上：消费一份 DLL 的人
#                        （`find_package(uvcpp)` 之后）一路继承到
#                        `__declspec(dllimport)`；
#   - 静态目标两个都不定义：`UVCPP_C_API` 展开成空，与今天的行为一致。
#
# 为什么**不复用** `UVCPP_EXPORTS` / `UVCPP_IMPORTS`：那一对是本工程自己的
# "编库/用库"标记（`uvcpp_export.h` 里解释过 `UVCPP_IMPORTS` 为什么从来不定义
# ——本仓自己的 TU 全在 `UVCPP_EXPORTS` 这一趟里）。C 面多要一条信息：**跨 DLL
# 边界**。混用会让"静态链接"和"用一份 DLL"这两种情况互相看不出区别，而这正是
# MSVC 上会退化成一跳间接调用、并与导入库对不上时症状极难认的那一格。
#
# 只在 WIN32 上定义：那两个宏的判据本身就是 `defined(_WIN32) && ...`，在别的
# 平台上定义它们只是往 INTERFACE 里塞噪音。
if(WIN32)
  foreach (_uvcpp_t uvcpp uvcpp_s)
    if (TARGET ${_uvcpp_t})
      target_compile_definitions(${_uvcpp_t} PRIVATE UVCPP_C_BUILD)
      target_compile_definitions(${_uvcpp_t} PUBLIC  UVCPP_C_SHARED)
    endif()
  endforeach()
endif()

# Add debug postfix 'd' for debug builds so debug artifacts are distinguishable.
if (TARGET uvcpp)
  set_target_properties(uvcpp PROPERTIES DEBUG_POSTFIX "d")
endif()
if (TARGET uvcpp_s)
  set_target_properties(uvcpp_s PROPERTIES DEBUG_POSTFIX "d")
endif()
if (TARGET uvcpp_a)
  set_target_properties(uvcpp_a PROPERTIES DEBUG_POSTFIX "d")
endif()
if (TARGET uvcpp_a_s)
  set_target_properties(uvcpp_a_s PROPERTIES DEBUG_POSTFIX "d")
endif()

# 发行版包用的 SONAME。只在 ELF 上设：Windows 没有 SONAME，macOS 会改名成
# `libuvcpp.1.dylib`（本仓没有 macOS 发布腿，不给它添没验证过的形态）。
# 默认关，理由见 `UVCPP_SET_SOVERSION` 的定义处。
if (UVCPP_SET_SOVERSION AND UNIX AND NOT APPLE)
  foreach (_uvcpp_so uvcpp uvcpp_s)
    if (TARGET ${_uvcpp_so})
      set_target_properties(${_uvcpp_so} PROPERTIES
        VERSION ${UVCPP_VERSION}
        SOVERSION ${UVCPP_VERSION_MAJOR})
    endif()
  endforeach()
endif()

# ---------------------------------------------------------------------------
# 非 Windows：别把**嵌进来的静态依赖**的符号一并导出
# ---------------------------------------------------------------------------
# 本仓在非 Windows 上 `UVCPP_API` 是**空的**（`src/uvcpp/uvcpp_export.h:17`），也没有
# `-fvisibility=hidden`、没有 version script ⇒ 今天 `libuvcpp.so` 把它**静态链进来**的
# 那些库的符号一起导出了。实测（静态 OpenSSL 那棵树，`DT_NEEDED` 里没有 libssl）：
#
#     nm -D --defined-only build-vfy-cfg/libuvcpp.so \
#       | grep -E 'SSL_new|SSL_CTX_new|EVP_EncryptInit_ex|X509_new'   → 4/4 全在
#
# 为什么这必须在"db 后端运行时加载"（`UVCPP_DB_RUNTIME_LOAD`）之前修掉，而不是洁癖：
# 那条路要 `dlopen("libpq.so.5")`，而 **libpq 自己要用 OpenSSL**。它那份按系统 OpenSSL
# 编的 `SSL_*` 在**全局作用域**里会先撞上我们导出的这一套，同时它 NEEDED 的
# `libcrypto.so.3` 也会被加载 ⇒ 同进程两份 libcrypto，`X509`/`BIGNUM` 一手建一手放
# ⇒ 堆损坏。把我们的嵌入依赖藏起来，它就会解析到**系统**那份、与它自己的 libcrypto
# 自洽。（这不是 dlopen 新造的毛病：今天任何"既链 libuvcpp.so 又链 libpq.so.5"的程序
# 已经踩它；dlopen 只是把这条路变成**每个装了 libpq 的人**的默认路径。）
#
# `--exclude-libs,ALL` 只藏**来自静态归档**的符号，而 `uvcpp`/`uvcpp_s` 是
# `add_library(uvcpp SHARED ${UVCPP_SOURCES} …)`（`:2080`）**直接拿我们自己的目标文件**
# 建的、不经归档 ⇒ 我们自己的 API（含 `uvcpp_*` 那套 C ABI）照样导出。这正是判据所在：
# `tests/tools/check_capi_symbols.py`（C ABI 锁文件一个字都不许动）与
# `check_config_contract.py` 的 `.pc` 可链接性判据必须同时保持绿 —— 它们绿了，就说明
# 藏掉的确实只有"别人的"符号。
#
# 只给**共享**目标加：静态库那边根本没有导出表，藏了不但无意义，还会让 `uvcpp_a` 的
# 消费者在最终链接时找不到本该由我们提供的符号。
#
# 只给 ELF（`UNIX AND NOT APPLE`）：Apple 的 ld 没有这个选项（那边是
# `-exported_symbols_list` / `-hidden-l`），而发布腿里本来也没有 macOS。
#
# 这一条覆盖不到的另一种形状（已经单独修掉了，见上面 `uvcpp_yyjson` 那一段）：
# `uvcpp_yyjson` 是 **OBJECT** 库，它的目标文件经 `$<TARGET_OBJECTS:>`（`:2667`）直接进
# 最终链接、同样不经归档 ⇒ `--exclude-libs` 对它无效（实测：加不加这一条，
# `nm -D --defined-only build-yyjson/libuvcpp.so | grep -cE '[TWiDBR] yyjson_'` 都是 43）。
# 那边靠的是 `C_VISIBILITY_PRESET hidden` + `-Dyyjson_api=`，不是这一条。
if(UNIX AND NOT APPLE)
  foreach (_uvcpp_t uvcpp uvcpp_s)
    if (TARGET ${_uvcpp_t})
      target_link_options(${_uvcpp_t} PRIVATE "LINKER:--exclude-libs,ALL")
    endif()
  endforeach()
endif()

# -------------------------------------------------------------------------
# `UVCPP_DB_RUNTIME_LOAD` 那一档：给共享目标加 `--no-undefined`
#
# **为什么非要这一条。** 本仓的 `UVCPP_DB_RUNTIME_LOAD` 把 MySQL/PG 的调用点全部
# 改成 `api().mysql_xxx(...)`，`api()` 背后是一张 `dlsym` 填出来的函数指针表 ——
# 漏绑一个符号**没有任何链接期兜底**（那张表是普通成员，缺失就是空指针调用）。
# 原本以为"漏改一处调用点 ⇒ 链接期 undefined reference"能当判据，**实测是错的**：
# 共享库默认**允许**未定义符号（`ld` 不报，只是把它留给加载期），
#
#     nm -D -u build-dbdlopen/libuvcpp.so | grep mysql_query
#     → U mysql_query                        （编译链接**全都过了**）
#
# 后果比"编不过"严重得多：`libuvcpp.so` 带着一个没人提供的 `mysql_query`，
# 于是**任何一个使用者**在 `dlopen`/加载这个 `.so` 时就炸 —— 正是运行时加载
# 要消灭的那个形状。只有真去链一个**可执行文件**时才会红
# （`/usr/bin/ld: ../../libuvcpp.so: undefined reference to 'mysql_query'`），
# 而 `UVCPP_BUILD_TESTS=OFF` 的树上连那一步都没有。
#
# 所以在这里把不变式交还给链接器：这一档下共享库里**不许**有未定义符号。
# 符号本来全都该由我们自己的目标文件或 NEEDED 里的库提供，所以这一条能过；
# 过不去就说明确实漏了一处（或某个绑定漏了）。
#
# 只加在 `UVCPP_DB_RUNTIME_LOAD` 这一档：不变式是它引进的、也只有它在破坏时不报错。
# 直接链那一档没有这个风险（调用点解析到链接进来的库），不该被顺手改掉链接行为。
# 与 `--exclude-libs,ALL` 一样只给 ELF，也只给**共享**目标（静态库没有"未定义符号"
# 这个概念，那要等最终链接才知道）。
if(UVCPP_DB_RUNTIME_LOAD AND UNIX AND NOT APPLE)
  foreach (_uvcpp_t uvcpp uvcpp_s)
    if (TARGET ${_uvcpp_t})
      target_link_options(${_uvcpp_t} PRIVATE "LINKER:--no-undefined")
    endif()
  endforeach()
endif()

# =========================================================================
# Web 模块依赖链接 — 为所有 uvcpp target 附加 llhttp / zlib
# =========================================================================
if(UVCPP_BUILD_WEB)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      target_link_libraries(${_tgt} PRIVATE llhttp::llhttp)
      if(UVCPP_ENABLE_ZLIB)
        # zlib 必须 PUBLIC（不能像 llhttp 那样 PRIVATE）：公开且会被安装的
        # `src/web/uvcpp_ws_parser.h` 在 `#if UVCPP_ZLIB_ENABLE` 里直接
        # `#include <zlib.h>`，而该宏是 PUBLIC 编译定义，所以每个引用 uvcpp 的
        # TU 都需要 zlib 的头与符号。PRIVATE 的后果是 Windows C1083 ×14、
        # POSIX 链接失败（测试 TU 自己直接调 zlib）。
        #
        # 包 `$<BUILD_INTERFACE:>` 是必需的：PUBLIC 会写进
        # INTERFACE_LINK_LIBRARIES，而 install(EXPORT uvcppTargets) 要求导出集里
        # 每个非 IMPORTED 目标也在导出集里，FetchContent 的 zlibstatic 不是，
        # generate 阶段会直接失败。包上之后本工程内照常传播，导出里被剥成空。
        #
        # 优先 ZLIB::ZLIB：自带 INTERFACE 包含目录，且正确处理 Debug/Release
        # （${ZLIB_LIBRARIES} 是带 optimized/debug 关键字的裸路径）。
        #
        # 导出集里没有 zlib，而安装的 uvcpp_ws_parser.h 会 `#include <zlib.h>`：
        # 那个头现在由下面的 install 规则装进 `include/`（与 libuv 那段相邻），
        # 所以**共享库**的使用者不缺东西 —— 头在我们前缀里，符号在
        # `libuvcpp.so` 里，不用额外链。**静态库**（`uvcpp_a` / `uvcpp_a_s`）的
        # 使用者仍要自己把 zlib 链上，与 DB 那处同形的取舍。
        # 仍然不加 `find_dependency(ZLIB)`：那会让没装 zlib 的使用者
        # `find_package(uvcpp)` 就失败，比缺一条 `target_link_libraries` 更难查。
        if(TARGET zlibstatic)
          target_link_libraries(${_tgt} PUBLIC $<BUILD_INTERFACE:zlibstatic>)
        elseif(TARGET ZLIB::ZLIB)
          target_link_libraries(${_tgt} PUBLIC $<BUILD_INTERFACE:ZLIB::ZLIB>)
        elseif(ZLIB_FOUND)
          target_link_libraries(${_tgt} PUBLIC $<BUILD_INTERFACE:${ZLIB_LIBRARIES}>)
          target_include_directories(${_tgt} PUBLIC $<BUILD_INTERFACE:${ZLIB_INCLUDE_DIRS}>)
        endif()
      endif()
      if(UVCPP_ENABLE_BROTLI)
        # **PRIVATE**：没有公开头会 `#include <brotli/...>`（`uvcpp_http_compress.h`
        # 一个 brotli 类型都不出现，`<brotli/encode.h>` 只在那个 .cpp 里），所以
        # bro 的头、宏、库一样都不往外传；包含目录同理。
        # 静态库的使用者仍要自己链 `-lbrotlienc -lbrotlidec`（共享库靠 DT_NEEDED
        # 带走）—— 与 zlib 在静态那侧的取舍同形。
        #
        # ------------------------------------------------------------------
        # 链接形式分两支，**只因为 `install(EXPORT uvcppTargets)` 对"目标名"和
        # "路径"两种写法的检查不一样**。实测（2026-10-14，CMake 3.28.3）：
        #
        # 取源码那条支路拿到的是本工程的**普通目标** `brotlienc`/`brotlidec`，
        # 把它们按 `$<BUILD_INTERFACE:目标名>` 写进去（逐项包也试过，不是分号
        # 展开成裸名的问题）**仍然**在 generate 阶段失败：
        #   install(EXPORT "uvcppTargets" ...) includes target "uvcpp" which
        #   requires target "brotlienc" that is not in any export set.
        #   install(EXPORT "uvcppTargets" ...) includes target "uvcpp" which
        #   requires target "brotlidec" that is not in any export set.
        # 而换成为 `$<TARGET_FILE:...>`（求值成一个**路径字符串**，不再记目标
        # 依赖）立刻就过了 —— 同一份 CMake 里两种写法的差别只有"名字 vs 路径"。
        # 至于是导出集检查的哪一层没把 `$<BUILD_INTERFACE:>` 剥干净，**没有追
        # 到底**（同一个形状在一个两目标的最小复现里是被剥成 `$<LINK_ONLY:>` 的，
        # 与这里对不上）；这里只记下可复现的那条分界，别把它当成解释。
        #
        # 由此多出来的一件事：路径形式不会替我们记构建顺序，`brotlienc`/`brotlidec`
        # 又是 `EXCLUDE_FROM_ALL` 子目录里的目标，所以必须显式 `add_dependencies`。
        #
        # 系统那条支路拿到的是 IMPORTED 目标 `PkgConfig::BROTLIENC/DEC`，导出集
        # 检查不管 IMPORTED 目标 —— 那条一直是好的（Ubuntu CI 每天在跑），所以
        # 保持原样不动，免得为一个跑得到的配置去改一个跑得好的配置。
        #
        # **这条支路在 CI 之外没人跑过**（macOS/Windows 才有 FetchContent），量它的
        # 办法是把系统 brotli 藏起来 —— `PkgConfig` 在本工程里**只**被 brotli 这
        # 一段用，关掉它不影响别的依赖；其余 FetchContent 依赖用本地克隆喂进去，
        # 免得配置期去联网：
        #   -DUVCPP_ENABLE_BROTLI=ON -DUVCPP_ENABLE_ZLIB=OFF \
        #   -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON \
        #   -DCMAKE_IGNORE_PATH='/usr/include;/usr/lib/x86_64-linux-gnu' \
        #   -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
        #   -DFETCHCONTENT_SOURCE_DIR_BROTLI=<brotli 克隆> \
        #   -DFETCHCONTENT_SOURCE_DIR_LLHTTP=<llhttp 克隆> \
        #   -DFETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON=<nlohmann 克隆>
        #
        # ⚠️ 上面那个 `CMAKE_IGNORE_PATH` 配方**骗得过 CMake 的 `find_*`，骗不过
        # **编译器自己的默认搜索路径**。它成功地让 `UVCPP_BROTLI_INCLUDE_DIR` 变成
        # `NOTFOUND`、于是走了取源码这条支路 —— 但 `#include <brotli/encode.h>` 仍然
        # 由 `/usr/include/brotli/encode.h`（`libbrotli-dev`）解析掉，**本机一路绿**，
        # 而这条支路其实一个 brotli include 目录都没往编译行上加。MSVC 上没有系统
        # brotli，前提不成立 ⇒ `error C1083: Cannot open include file:
        # 'brotli/encode.h'`，`brotli` 那一格从 1.6.48 起一直红，藏在同一格的
        # 贪婪 `\x` 报错后面没露出来。
        # 量它的正确办法是**看 `-M` 解析出的实际路径**，而不是"编过了"：
        # 取 `compile_commands.json` 里 `uvcpp_http_compress.cpp` 那条命令行加 `-M`，
        # 修复前解析到 `/usr/include/brotli/encode.h`、修复后解析到 FetchContent 的
        # `${brotli_SOURCE_DIR}/c/include/brotli/encode.h`。所以取源码那条分支**必须
        # 自己把 include 目录写出来**（上面那段 `set(UVCPP_BROTLI_INCLUDE_DIRS ...)`），
        # 不能指望目标名把使用要求带过来 —— 这里链接用的偏偏是 `$<TARGET_FILE:>`
        # （路径形式，见上）。
        # ------------------------------------------------------------------
        # `brotlicommon` **必须一起列**：路径形式不带使用要求，`brotlienc` 对
        # `brotlicommon` 的那条 PUBLIC 依赖不会跟过来。以前是"碰巧对"—— 那时取源码
        # 支路拿到的是 `.so`/`.dll`，前者的 `NEEDED` 自记着 brotlicommon、后者靠导入库
        # 连带。现在三个都是静态库（见上面 `uvcpp_brotli_add_subdir`），少一个就是
        # `undefined reference to BrotliEnsureCapacity` 那一族。
        #
        # 另：静态**是刻意的**，别改成 `$<TARGET_LINKER_FILE:>` 去链导入库 ——
        # 那会在 Windows 上给用我们库的人多三个运行时依赖（三个 DLL），
        # nghttp2 那条选过同一样东西。
        if(UVCPP_BROTLI_FROM_SOURCE)
          target_link_libraries(${_tgt} PRIVATE
            $<BUILD_INTERFACE:$<TARGET_FILE:brotlienc>>
            $<BUILD_INTERFACE:$<TARGET_FILE:brotlidec>>
            $<BUILD_INTERFACE:$<TARGET_FILE:brotlicommon>>)
          add_dependencies(${_tgt} brotlienc brotlidec brotlicommon)
        else()
          target_link_libraries(${_tgt} PRIVATE $<BUILD_INTERFACE:${UVCPP_BROTLI_LIBS}>)
        endif()
        if(UVCPP_BROTLI_INCLUDE_DIRS)
          target_include_directories(${_tgt} PRIVATE $<BUILD_INTERFACE:${UVCPP_BROTLI_INCLUDE_DIRS}>)
        endif()
      endif()
    endif()
  endforeach()
endif()

if(UVCPP_ENABLE_OPENSSL)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      target_link_libraries(${_tgt} PRIVATE ${UVCPP_SSL_LIBS})
      if(WIN32)
        # **顺序承重**：静态 libcrypto 现在引用 `BCryptGenRandom`（MSYS2 的
        # OpenSSL 3.6 起）。GNU ld 对静态归档是"从左到右、后满足前"，所以
        # `-lbcrypt` 必须排在 libcrypto **之后** —— 写在上面的 ws2_32 那一组
        # 里（那些在 SSL 之前展开）会留下未定义符号。MSVC 不敏感，同一行照挂。
        target_link_libraries(${_tgt} PRIVATE bcrypt crypt32 user32 advapi32)
      endif()
    endif()
  endforeach()
endif()

# =========================================================================
# HTTP/2 依赖链接 — nghttp2
# =========================================================================
if(UVCPP_ENABLE_NGHTTP2)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      # 用 nghttp2 自己给的那个别名,而不是 `nghttp2_static` 这个名字:
      # STATIC_LIB 是它内部的私有变量,漂过(1.60/1.61 那次同名缺陷);而
      # `add_library(nghttp2 ALIAS ${LIB_SELECTED})` 是它对外承诺的稳定名字。
      # 我们已在 function 里把 BUILD_SHARED_LIBS 压成 OFF,所以它必然指向静态那个。
      #
      # PRIVATE:nghttp2 只出现在 src/http2/ 的 .cpp 里(pimpl),公开头一个字都不
      # 引用它 —— 使用者既不需要它的 include 也不需要它的 lib。
      #
      # 包 $<BUILD_INTERFACE:> 的理由与上面 zlib 那段逐字相同:PRIVATE 在**静态**
      # 库上会以 $<LINK_ONLY:...> 写进 INTERFACE_LINK_LIBRARIES,而
      # install(EXPORT uvcppTargets) 要求导出集里每个非 IMPORTED 目标也在导出集
      # 里,nghttp2_static 不在。包上之后本工程内照常传播,导出里被剥成空。
      target_link_libraries(${_tgt} PRIVATE $<BUILD_INTERFACE:nghttp2>)
    endif()
  endforeach()
endif()

# =========================================================================
# QUIC 依赖链接 — ngtcp2
# =========================================================================
if(UVCPP_ENABLE_QUIC)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      # 两个目标,不是一个,而且**都必须写死在这里**:
      #
      # * `ngtcp2_static` —— 协议状态机本身;
      # * `ngtcp2_crypto_ossl_static` —— 把 ngtcp2 的 crypto 回调接到 OpenSSL
      #   EVP/QUIC 那套上。少了后者,`ngtcp2_crypto_*` 的符号在 `uvcpp_quic_ngtcp2.cpp`
      #   里全成未定义;只写 `ngtcp2_static` 编得过、链不过,报错还落在别人家里。
      #
      # **这里用的是 ngtcp2 的裸目标名,没有别名可用** —— 与上面 nghttp2 那段不同,
      # ngtcp2 的 `lib/CMakeLists.txt` 只 `add_library(ngtcp2_static ...)`,从头到尾
      # 没有一句 `add_library(... ALIAS ...)`。所以名字漂了的风险只能靠上面配置段
      # 那两条 `if(NOT TARGET ...)` 的 FATAL_ERROR 兜住(照 nghttp2 那处 :416/:421 的
      # 两道断言),不能靠"用别名更稳"。
      #
      # PRIVATE 与 $<BUILD_INTERFACE:> 的理由与上面 nghttp2 那段逐字相同:
      # 只出现在 `src/quic/` 的 .cpp 里(pimpl),公开头一个字都不引用 ngtcp2;
      # 而 PRIVATE 在**静态**库上会以 $<LINK_ONLY:...> 写进
      # INTERFACE_LINK_LIBRARIES,`install(EXPORT uvcppTargets)` 要求导出集里每个
      # 非 IMPORTED 目标也在导出集里 —— 这两个 ngtcp2 目标都不在。
      target_link_libraries(${_tgt} PRIVATE
        $<BUILD_INTERFACE:ngtcp2_static>
        $<BUILD_INTERFACE:ngtcp2_crypto_ossl_static>)
      # **头必须来自我们编的那份 ngtcp2。** runner 镜像（macOS 26 起）自带的
      # Homebrew 包把它自己的 `ngtcp2/ngtcp2.h` 放在 `/opt/homebrew/include`；
      # 那份头与 FetchContent 编出来的静态库版本一旦不同，`ngtcp2_settings`
      # 的布局就对不上 —— 运行期表现是每一格 QUIC 用例在
      # `ngtcp2_settingslen_version: Unreachable.` 上 abort。把源码树那份头
      # **前置**，压过镜像里的那一份。
      get_target_property(_uvcpp_ngtcp2_incs ngtcp2_static
                          INTERFACE_INCLUDE_DIRECTORIES)
      if(_uvcpp_ngtcp2_incs AND NOT _uvcpp_ngtcp2_incs STREQUAL
                                "_uvcpp_ngtcp2_incs-NOTFOUND")
        target_include_directories(${_tgt} BEFORE PRIVATE
          $<BUILD_INTERFACE:${_uvcpp_ngtcp2_incs}>)
      endif()
    endif()
  endforeach()
endif()

# =========================================================================
# HTTP/3 依赖链接 — nghttp3
# =========================================================================
if(UVCPP_ENABLE_HTTP3)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      # 一个目标,裸名,**没有 ALIAS** —— 与上面 ngtcp2 那段同形,与 nghttp2 不同
      # (nghttp2 有 `add_library(nghttp2 ALIAS ...)`)。所以名字漂了只能靠上面配置段
      # 那条 `if(NOT TARGET nghttp3_static)` 的 FATAL_ERROR 兜住。
      #
      # **include 目录不在这里,在上面那段 `target_include_directories` 里** ——
      # 这是我们与 ngtcp2 那段唯一的实质差别:ngtcp2_static 挂了 PUBLIC 的 include
      # 目录,链上就顺过来了;nghttp3_static 只给 INSTALL_INTERFACE,链**不**带
      # include。别以为"照 ngtcp2 抄一行 link 就够了"。
      #
      # PRIVATE 与 $<BUILD_INTERFACE:> 的理由与上面 nghttp3 的 include 段逐字相同:
      # nghttp3 只出现在 `src/http3/` 的 .cpp 与那个**不装出去**的
      # `uvcpp_h3_nghttp3.h` 里,公开头一个字都不引用它;而 PRIVATE 在**静态**库上
      # 会以 $<LINK_ONLY:...> 写进 INTERFACE_LINK_LIBRARIES,
      # `install(EXPORT uvcppTargets)` 要求导出集里每个非 IMPORTED 目标也在导出集
      # 里 —— nghttp3_static 不在。
      target_link_libraries(${_tgt} PRIVATE $<BUILD_INTERFACE:nghttp3_static>)
    endif()
  endforeach()
endif()

# =========================================================================
# WSDL 依赖链接 — pugixml
# =========================================================================
if(UVCPP_ENABLE_WSDL)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      # PRIVATE：pugixml 只出现在 src/wsdl/ 的 .cpp 与那个**不装出去**的
      # uvcpp_wsdl_pugixml.h 里，公开头一个字都不引用它 —— 使用者既不需要它的
      # include 也不需要它的 lib。
      #
      # 包 $<BUILD_INTERFACE:> 的理由与 zlib/nghttp2 那两段逐字相同（PRIVATE 在
      # 静态库上会以 $<LINK_ONLY:> 进 INTERFACE_LINK_LIBRARIES，而 install(EXPORT)
      # 要求导出集里每个非 IMPORTED 目标也在导出集里，pugixml-static 不在）。
      #
      # 用上游自己承诺的别名 `pugixml::pugixml`，而不是 `pugixml-static` 这个
      # 库目标名 —— 别名是它对外的稳定接口，目标名漂过（nghttp2 那次同名缺陷）。
      target_link_libraries(${_tgt} PRIVATE $<BUILD_INTERFACE:pugixml::pugixml>)
    endif()
  endforeach()
endif()

# =========================================================================
# yyjson 后端的接线 —— 目标文件 + 私有 include 目录
# =========================================================================
if(UVCPP_ENABLE_YYJSON)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      # include **PRIVATE**：`<yyjson.h>` 只出现在 `src/yyjson/uvcpp_json_doc.cpp`
      # 里，公开头一个 yyjson 类型都不出现（迭代器的状态装在一个
      # `alignas(std::max_align_t)` 的字节数组里，大小由 .cpp 的 `static_assert`
      # 顶着）—— 使用者既不需要它的 include，也不需要它的库。
      #
      # 目标文件用 `target_sources(... $<TARGET_OBJECTS:...>)` 并进去，**不是**
      # `target_link_libraries`：OBJECT 库经 `target_link_libraries` 会在**静态**
      # 目标上把 `$<LINK_ONLY:uvcpp_yyjson>` 写进 `INTERFACE_LINK_LIBRARIES`，而
      # `install(EXPORT uvcppTargets)` 要求导出集里每个非 IMPORTED 目标也在导出集
      # 里（pugixml/zlib 那两段包 `$<BUILD_INTERFACE:>` 正是为了这件事）。
      # `$<TARGET_OBJECTS:>` 是**源码级**的注入，压根不进接口，也就不需要那层包装。
      target_include_directories(${_tgt} PRIVATE "${yyjson_SOURCE_DIR}/src")
      target_sources(${_tgt} PRIVATE $<TARGET_OBJECTS:uvcpp_yyjson>)
    endif()
  endforeach()
endif()

# =========================================================================
# 数据库模块依赖链接 — libsqlite3 / libmysqlclient / libpq
# =========================================================================
# PRIVATE + `$<BUILD_INTERFACE:>`：
#
# * **include 目录 PRIVATE**（下面那条 `target_include_directories`）：公开头
#   （`db/uvcpp_db*.h`）一个字都不 include 第三方的头 —— 三个后端都是 pimpl，
#   `sqlite3.h` / `mysql.h` / `libpq-fe.h` 只出现在各自的 .cpp 里。所以使用者
#   既不需要它们的 include，也不该被动继承一份绝对路径。
#
# * **链接 PRIVATE**：`install(EXPORT uvcppTargets)` 要求导出集里每个非 IMPORTED
#   目标也在导出集里，而 `SQLite::SQLite3` / `PostgreSQL::PostgreSQL` 是
#   find_package 造出来的导入目标、`UVCPP_DB_MYSQL_LIBRARY` 是一个**绝对路径**
#   —— 两者直接写进 INTERFACE 都会让 `install(EXPORT)` 在 generate 阶段就失败
#   （绝对路径则是能装出去但搬到别的机器就断）。包上之后本工程内照常传播，
#   导出里被剥成空。
#
# * **已知缺口（与 zlib 那处同形，本次不动）**：静态库（`uvcpp_a` /
#   `uvcpp_a_s`）的使用者要自己把 libsqlite3/libmysqlclient/libpq 链上 ——
#   导出集里没有这三样。这是**故意**的取舍：把绝对路径写进导出集比缺一条
#   target_link_libraries 更难查（后者是链接期一条 undefined reference，
#   前者是搬到别的机器才断）。`docs/db-guide.md` 里写了该怎么办。
if(UVCPP_ENABLE_DB)
  foreach(_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_tgt})
      if(UVCPP_DB_INCLUDE_DIRS)
        target_include_directories(${_tgt} PRIVATE ${UVCPP_DB_INCLUDE_DIRS})
      endif()
      foreach(_db_lib ${UVCPP_DB_LINK_LIBS})
        target_link_libraries(${_tgt} PRIVATE $<BUILD_INTERFACE:${_db_lib}>)
      endforeach()
    endif()
  endforeach()
endif()

# Select the library target that tests/consumers should link to by default.
# Default to the shared non-source `uvcpp` target if present.
if (TARGET uvcpp)
  set(UVCPP_LIB_TARGET uvcpp CACHE INTERNAL "Which uvcpp target tests should link to")
elseif(TARGET uvcpp_s)
  set(UVCPP_LIB_TARGET uvcpp_s CACHE INTERNAL "Which uvcpp target tests should link to")
elseif(TARGET uvcpp_a)
  set(UVCPP_LIB_TARGET uvcpp_a CACHE INTERNAL "Which uvcpp target tests should link to")
elseif(TARGET uvcpp_a_s)
  set(UVCPP_LIB_TARGET uvcpp_a_s CACHE INTERNAL "Which uvcpp target tests should link to")
else()
  message(FATAL_ERROR "No uvcpp target was created.")
endif()

if (UVCPP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
  option(UVCPP_BUILD_FUNCTIONAL "Build functional tests" ON)
  if (UVCPP_BUILD_FUNCTIONAL)
    add_subdirectory(tests/functional)
  endif()
  if (UVCPP_BUILD_EXPAND)
    add_subdirectory(tests/expand)
  endif()
  # C ABI 的用例（tests/capi/）。只在开关打开时**存在**：关掉时它们不进 ctest，
  # 于是 `ctest -R capi` 会报"没有匹配的用例"而不是"通过" —— 那正是本仓要的形状
  # （「没测」不许长得像「测过且通过」）。守卫放在这里而不是 tests/capi/CMakeLists.txt
  # 里，是为了让那个文件只讲一件事：这些用例长什么样。
  if (UVCPP_ENABLE_CAPI)
    add_subdirectory(tests/capi)
  endif()
endif()

# Only add the legacy req tests subdirectory if it still exists (we consolidated tests into unit/)
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/req/CMakeLists.txt")
  add_subdirectory(tests/req)
endif()

# 示例。放在这里（而不是靠前）是因为上面那些 add_compile_definitions 是按目录
# 生效的，示例目标得建在它们之后才拿得到 UVCPP_WEBAPP_ENABLE。
if(UVCPP_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# 压测靶场。和示例同样放在这里（要拿上面的按目录生效的 add_compile_definitions）。
if(UVCPP_BUILD_BENCH)
  add_subdirectory(bench)
endif()

# =========================================================================
# 从源码安装：让 `cmake --install` 出来的前缀成为一份**可用**的 SDK（uvp#40）
# =========================================================================
#
# `tests/tools/package_release.py` 手工组装的 release zip 一直是可用的，但从
# 源码 `cmake --install --prefix X` 出来的前缀有三个缺口（2026-10-20 实测）：
#   1. 自编译依赖里的共享目标不一定跟着装 —— 没装时 `libuvcpp.so` 的
#      DT_NEEDED 指着一个前缀里没有的名字，消费者一启动就 `not found`
#      （MinGW 上是 `0xC0000135` 静默退出）；
#   2. 共享库没有 RPATH —— 即便依赖就在同一个 lib/ 里，动态链接器也不会找；
#   3. 自编译 libuv 的头装在 include/libuv/，而公开头写的是 `#include <uv.h>`，
#      导出的 target 没把这个目录传给消费者。
#
# 三段都**幂等**：依赖自己已经装过同名目标的，重复 install(TARGETS) 只会再写
# 一遍同样的文件。

# (1) 自编译依赖里的共享目标（llhttp/zlib 的 CMake 只在部分配置下自己装）。
foreach(_uvcpp_dep_tgt llhttp_shared llhttp)
  if(TARGET ${_uvcpp_dep_tgt})
    get_target_property(_uvcpp_dep_type ${_uvcpp_dep_tgt} TYPE)
    if(_uvcpp_dep_type STREQUAL "SHARED_LIBRARY")
      install(TARGETS ${_uvcpp_dep_tgt}
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin)
    endif()
  endif()
endforeach()

# (2) 安装后的 RPATH：$ORIGIN 让 libuvcpp.so 在自己旁边找 libllhttp.so，
#     @loader_path 是 macOS 的同一个位置。静态库不需要。
if(APPLE)
  set(_uvcpp_install_rpath "@loader_path")
elseif(UNIX)
  set(_uvcpp_install_rpath "$ORIGIN")
endif()
if(DEFINED _uvcpp_install_rpath)
  foreach(_uvcpp_tgt uvcpp uvcpp_s)
    if(TARGET ${_uvcpp_tgt})
      get_target_property(_uvcpp_tgt_type ${_uvcpp_tgt} TYPE)
      if(_uvcpp_tgt_type STREQUAL "SHARED_LIBRARY")
        set_target_properties(${_uvcpp_tgt} PROPERTIES
                              INSTALL_RPATH "${_uvcpp_install_rpath}")
      endif()
    endif()
  endforeach()
endif()

# (3) 自编译 libuv 的头目录要跟着导出目标走。**只在自编译时挂**：系统 libuv
#     不安装 include/libuv，无条件写会让 find_package 在 generate 阶段报
#     "includes non-existent path"。
if(UVCPP_BUILD_LIBUV_FROM_SOURCE AND DEFINED libuv_SOURCE_DIR)
  foreach(_uvcpp_tgt uvcpp uvcpp_s uvcpp_a uvcpp_a_s)
    if(TARGET ${_uvcpp_tgt})
      target_include_directories(${_uvcpp_tgt} PUBLIC
        "$<BUILD_INTERFACE:${libuv_SOURCE_DIR}/include>"
        "$<INSTALL_INTERFACE:include/libuv>")
    endif()
  endforeach()
endif()

# install and export
include(CMakePackageConfigHelpers)
set(CONFIG_INSTALL_DIR lib/cmake/uvcpp)

if (TARGET uvcpp)
  install(TARGETS uvcpp
    EXPORT uvcppTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin)
endif()
if (TARGET uvcpp_s)
  install(TARGETS uvcpp_s
    EXPORT uvcppTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin)
endif()
if (TARGET uvcpp_a)
  install(TARGETS uvcpp_a
    EXPORT uvcppTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin)
endif()
if (TARGET uvcpp_a_s)
  install(TARGETS uvcpp_a_s
    EXPORT uvcppTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin)
endif()

# FetchContent 依赖的**运行时**库。
#
# `cmake --install` 原先只装 uvcpp 自己：Linux 上得到一份 DT_NEEDED
# `libllhttp.so.9.2` 的 libuvcpp.so，前缀里却没有它；Windows 上是 0xC0000135
# （STATUS_DLL_NOT_FOUND）。发布 zip 由 `tests/tools/package_release.py` 手工
# 收集这些文件，所以只有 install 这条路坏了 —— 而源码安装走的正是它。
#
# 只装 SHARED_LIBRARY：静态依赖的头/库本来就不该出现在前缀里，系统依赖
# （uv/ssl/z）由发行版提供。`install(TARGETS ...)` 会一并生成 SONAME 符号
# 链接，`install(FILES $<TARGET_FILE:...>)` 不会。
foreach(_uvcpp_dep uv uv_a llhttp llhttp_shared llhttp_static zlibstatic)
  if(TARGET ${_uvcpp_dep})
    get_target_property(_uvcpp_dep_type ${_uvcpp_dep} TYPE)
    if(_uvcpp_dep_type STREQUAL "SHARED_LIBRARY")
      install(TARGETS ${_uvcpp_dep}
        ARCHIVE DESTINATION lib
        LIBRARY DESTINATION lib
        RUNTIME DESTINATION bin)
    endif()
  endif()
endforeach()

# 同目录里的依赖（上面刚装进来的 llhttp，或系统里的 zlib/openssl）要能被
# 安装后的 libuvcpp.so 找到。CMake 默认不写 RPATH，`cmake --install --prefix`
# 到任意目录之后 `ldd libuvcpp.so` 就是 `libllhttp.so.9.2 => not found`。
# 用 $ORIGIN / @loader_path 只指向库自己所在目录，不扩大搜索范围。
if(UNIX)
  if(APPLE)
    set(_uvcpp_install_rpath "@loader_path")
  else()
    set(_uvcpp_install_rpath "$ORIGIN")
  endif()
  foreach(_uvcpp_t uvcpp uvcpp_s)
    if(TARGET ${_uvcpp_t})
      set_target_properties(${_uvcpp_t} PROPERTIES
        INSTALL_RPATH "${_uvcpp_install_rpath}")
    endif()
  endforeach()
endif()

# Install header files (flat) to avoid accidental nested `include/uvcpp/uvcpp/...`
file(GLOB UVCPP_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/uvcpp/*.h")
if(UVCPP_HEADER_FILES)
  install(FILES ${UVCPP_HEADER_FILES} DESTINATION include/uvcpp)
endif()

# configure_file 生成的使能宏头（见上面那个 configure_file）。它**刻意**不落在
# src/uvcpp/ 下 —— 落那儿就会被上面这个 glob 收进去，跟手写头混作一谈，而且哪天
# 有人往源码树里放一份手写副本就会静默遮蔽生成的那份。
install(FILES "${CMAKE_BINARY_DIR}/include/uvcpp/uvcpp_config.h"
        DESTINATION include/uvcpp)

file(GLOB HANDLE_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/handle/*.h")
if(HANDLE_HEADER_FILES)
  install(FILES ${HANDLE_HEADER_FILES} DESTINATION include/handle)
endif()

file(GLOB REQ_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/req/*.h")
if(REQ_HEADER_FILES)
  install(FILES ${REQ_HEADER_FILES} DESTINATION include/req)
endif()

file(GLOB EXPAND_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/expand/*.h")
if(EXPAND_HEADER_FILES AND UVCPP_BUILD_EXPAND)
  install(FILES ${EXPAND_HEADER_FILES} DESTINATION include/expand)
endif()

file(GLOB NET_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/net/*.h")
# SOCKS5 的线格式编解码是**内部契约**，不是 API：公开面只到
# `uvcpp_socks5_types.h`（枚举与端点）为止，编解码函数没有稳定性承诺。
# 与 `tests/tools/package_release.py` 的 `PRIVATE_HEADERS` 是一对，
# **两处必须一起改**（同 db 模块 `uvcpp_db_driver.h` 那条规矩）。
list(FILTER NET_HEADER_FILES EXCLUDE REGEX "uvcpp_socks5_common\\.h$")
if(NET_HEADER_FILES)
  install(FILES ${NET_HEADER_FILES} DESTINATION include/net)
endif()

file(GLOB WEB_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/web/*.h")
if(WEB_HEADER_FILES AND UVCPP_BUILD_WEB)
  install(FILES ${WEB_HEADER_FILES} DESTINATION include/web)
endif()

# src/grpc/ 的头分两类，装法跟着依赖面走（与上面那条 `list(FILTER)` 同一个判据）：
# 编解码那一半没有依赖，任何树上都装；服务端那一半的参数全是 web 层的类型，
# web 关掉的树上它根本没编进库，装出去等于给使用者一份**链不上**的头
# （能 include、一到链接期就没有符号，比编不过更难查）。
file(GLOB GRPC_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/grpc/*.h")
if(NOT UVCPP_BUILD_WEB)
  list(FILTER GRPC_HEADER_FILES EXCLUDE REGEX "uvcpp_grpc_server\\.h$")
endif()
if(GRPC_HEADER_FILES)
  install(FILES ${GRPC_HEADER_FILES} DESTINATION include/grpc)
endif()

file(GLOB WEBAPP_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/webapp/*.h")
if(WEBAPP_HEADER_FILES AND UVCPP_BUILD_WEBAPP)
  install(FILES ${WEBAPP_HEADER_FILES} DESTINATION include/webapp)
endif()

# src/wsdl/ 的公开头不依赖 pugixml（`<pugixml.hpp>` 只出现在下面那个私有头里），
# 所以只装我们自己的头 —— 与 http2 那条同一个理由（CMakeLists.txt 里 http2 那段）。
file(GLOB WSDL_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/wsdl/*.h")
# `uvcpp_wsdl_pugixml.h` 是**私有**头（它把 <pugixml.hpp> 拉进来，正是为了让别的头
# 不拉），装出去等于把"使用者不需要 pugixml"这个结论作废。
list(FILTER WSDL_HEADER_FILES EXCLUDE REGEX "uvcpp_wsdl_pugixml\\.h$")
if(WSDL_HEADER_FILES AND UVCPP_ENABLE_WSDL)
  install(FILES ${WSDL_HEADER_FILES} DESTINATION include/wsdl)
endif()

# src/yyjson/ 的公开头不依赖 yyjson 本身（`<yyjson.h>` 只出现在 .cpp 里，公开头
# 一个 yyjson 类型都不出现），所以只装我们自己的头 —— 与 http2/wsdl 那两条同一个
# 理由。
#
# **已知的、刻意的不一致**（与 wsdl/quic 那两条同形，不是遗漏）：
# `package_release.py` 是**从 `src/` 逐目录拷头**的、与开关无关，所以发布包里
# `include/yyjson/` 在、而模块没编（`UVCPP_YYJSON_ENABLE` 在包里是 0，整段声明被
# `#if` 摘掉）。这正是 `check_doc_snippets.py` 的 `DEFAULT_OFF` 要登记它、
# `MODULE_REQ` 也要登记它的原因：**头在不在包里**这一半只是本地形状。
file(GLOB YYJSON_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/yyjson/*.h")
if(YYJSON_HEADER_FILES AND UVCPP_ENABLE_YYJSON)
  install(FILES ${YYJSON_HEADER_FILES} DESTINATION include/yyjson)
endif()

# ---------------------------------------------------------------------------
# nlohmann/json：跟着 uvcpp 一起装
# ---------------------------------------------------------------------------
# 为什么必须动它：`install(EXPORT uvcppTargets)` 要求**导出集里出现的每个
# 非 IMPORTED 目标自己也在这个导出集里**。FetchContent 拉进来的
# nlohmann_json 是真实的 INTERFACE 目标（不是 IMPORTED），而 uvcpp 的
# INTERFACE_LINK_LIBRARIES 里有它（webapp 的公开头要 include 它，所以只能
# PUBLIC）。不处理的话 CMake **generate 阶段**就报错，构建根本不开始：
#
#   install(EXPORT "uvcppTargets" ...) includes target "uvcpp" which requires
#   target "nlohmann_json" that is not in any export set.
#
# 这里的选择是「一并导出 + 一并装头文件」，而不是 `find_dependency`：
# nlohmann/json 是 header-only 的，且 `uvcpp_web_json.h` 把 `nlohmann::json`
# 直接暴露成了 `uvcpp_json` —— 两个翻译单元必须用**同一个版本、同一组配置
# 宏**编译它，否则 ODR 违规（详见 uvcpp_web_json.h 顶部的说明）。让使用者
# 自己 find_package 一个版本，等于把「版本必须一致」这件事交给运气。
# 装进我们自己的 include/ 树之后，使用者的 `#include <nlohmann/json.hpp>`
# 由 uvcpp 的 include 路径解析到，版本天然锁死。
#
# 它自带的 JSON_Install 装的是它自己那套 config 包（我们不需要，也不希望
# 它去写别的 find_package 搜索路径），所以在上面已经关掉了。
if(TARGET nlohmann_json AND UVCPP_BUILD_WEBAPP)
  install(TARGETS nlohmann_json EXPORT uvcppTargets)
  install(DIRECTORY "${nlohmann_json_SOURCE_DIR}/include/nlohmann"
          DESTINATION include)

  # MSVC 调试器的 json 可视化文件。
  #
  # nlohmann 的目标里有 `$<INSTALL_INTERFACE:nlohmann_json.natvis>` —— 这是个
  # **相对**路径，CMake 会把它解析成 `${prefix}/nlohmann_json.natvis`，于是
  # 它会出现在导出的 INTERFACE_SOURCES 里。而 nlohmann 自己那条把它装到
  # prefix 根的 install 规则被我们关掉了（JSON_Install=OFF），所以不补这一步
  # 的话，下游 `find_package(uvcpp)` 之后 **generate 阶段**会直接报
  # "Cannot find source file: .../nlohmann_json.natvis" —— 一个只有真正被
  # 别的工程引用时才会暴露的错。装到 `.` 是跟上游自己的做法一致的。
  if(MSVC AND EXISTS "${nlohmann_json_SOURCE_DIR}/nlohmann_json.natvis")
    install(FILES "${nlohmann_json_SOURCE_DIR}/nlohmann_json.natvis"
            DESTINATION .)
  endif()
endif()

file(GLOB SSL_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/ssl/*.h")
if(SSL_HEADER_FILES AND UVCPP_ENABLE_OPENSSL)
  install(FILES ${SSL_HEADER_FILES} DESTINATION include/ssl)
endif()

# src/http2/ 的公开头是 pimpl 形状的（<nghttp2/nghttp2.h> 只出现在 .cpp 里），
# 使用者拿到的头不依赖 nghttp2 本身，所以这里只装我们自己的头。
file(GLOB HTTP2_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/http2/*.h")
# `uvcpp_h2_nghttp2.h` 是**私有**头（它把 <nghttp2/nghttp2.h> 拉进来，正是为了
# 让别的头不拉），装出去等于把"使用者不需要 nghttp2"这个结论作废。
list(FILTER HTTP2_HEADER_FILES EXCLUDE REGEX "uvcpp_h2_nghttp2\\.h$")
if(HTTP2_HEADER_FILES AND UVCPP_ENABLE_NGHTTP2)
  install(FILES ${HTTP2_HEADER_FILES} DESTINATION include/http2)
endif()

# src/quic/ 同理：公开头是 pimpl 形状的（<ngtcp2/ngtcp2.h> 只出现在 .cpp 里），
# 使用者拿到的头不依赖 ngtcp2 本身。
file(GLOB QUIC_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/quic/*.h")
# `uvcpp_quic_ngtcp2.h` 与 `uvcpp_quic_session.h` 是**私有**头：
#
# - 前者把 <ngtcp2/ngtcp2.h> 拉进来（正是为了让别的头不拉）；
# - 后者是 `quic_session` 的定义，里面直接写着 `ngtcp2_conn*`、`SSL*`、
#   `ngtcp2_path_storage` 这些字段 —— 它包含前者，所以两者要么一起装要么
#   一起不装，而正确答案是**一起不装**：装出去等于把"使用者不需要 ngtcp2"
#   这个结论作废，而且会把一个根本没有稳定 ABI 的类摆进公开面。
#
# **这处排除与 `tests/tools/package_release.py` 的 `PRIVATE_HEADERS` 是一对**：
# 那个脚本自己按文件名清单摘私有头，两处必须一起改 —— 只改这里的话，
# `package_release.py` 打出来的包里照样会带上它。
list(FILTER QUIC_HEADER_FILES EXCLUDE REGEX "uvcpp_quic_(ngtcp2|session)\\.h$")
if(QUIC_HEADER_FILES AND UVCPP_ENABLE_QUIC)
  install(FILES ${QUIC_HEADER_FILES} DESTINATION include/quic)
endif()

# src/http3/ 同理：公开头是 pimpl 形状的（<nghttp3/nghttp3.h> 只出现在 .cpp 里），
# 使用者拿到的头不依赖 nghttp3 本身。
file(GLOB HTTP3_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/http3/*.h")
# `uvcpp_h3_nghttp3.h` 与 `uvcpp_h3_session.h` 是**私有**头：
#
# - 前者把 <nghttp3/nghttp3.h> 拉进来（正是为了让别的头不拉）；
# - 后者是 `h3_session` 的定义，跳板与成员里直接写着 `nghttp3_conn*`、
#   `nghttp3_rcbuf*`、`nghttp3_vec`、`nghttp3_ssize`（它包含前者，所以两者要么
#   一起装要么一起不装，而正确答案是**一起不装**：装出去等于把"使用者不需要
#   nghttp3"这个结论作废，而且会把一个根本没有稳定 ABI 的类摆进公开面）。
#
# **只装 `uvcpp_h3_common.h` 与 `uvcpp_h3_connection.h`**（后者在 P3 落地）——
# 这两个是"使用者真的要用"的那一层：常量、`h3_header`、驱动类。
#
# **这处排除与 `tests/tools/package_release.py` 的 `PRIVATE_HEADERS` 是一对**：
# 那个脚本自己按文件名清单摘私有头，两处必须一起改 —— 只改这里的话，
# `package_release.py` 打出来的包里照样会带上它。
list(FILTER HTTP3_HEADER_FILES EXCLUDE REGEX "uvcpp_h3_(nghttp3|session)\\.h$")
if(HTTP3_HEADER_FILES AND UVCPP_ENABLE_HTTP3)
  install(FILES ${HTTP3_HEADER_FILES} DESTINATION include/http3)
endif()

# src/capi/ —— C ABI 那一层。它是**纯 C** 的头，装给 C / C# P-Invoke / 别的
# 语言用，所以装到 `include/capi/` 而不是并进 `include/uvcpp/`：这一层的
# 稳定性承诺与 C++ 面是**两条线**（见 `uvcpp_c_common.h` 的“版本与兼容承诺”），
# 放在目录上也看得见这条分界。
#
# 与 quic/http3 那两处不同的是：capi 的头**不依赖任何第三方**（这一层是薄包装，
# 连 libuv 的类型都不出现在公开面上 —— 都是不透明指针 + 标量），所以没有"私有头
# 摘出去"以外的顾虑。但**私有头照样有一个**：`uvcpp_c_internal.h` 里是魔数、
# 收口宏和 `uvcpp_c_detail` 的那些件，全都**没有任何稳定性承诺**，装出去等于把
# "这一层内部长什么样"摆进公开面。
#
# **这处排除与 `tests/tools/package_release.py` 的 `PRIVATE_HEADERS` 是一对**：
# 那个脚本自己按文件名清单摘私有头，两处必须一起改 —— 只改这里的话，
# `package_release.py` 打出来的包里照样会带上它。
file(GLOB CAPI_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/capi/*.h")
list(FILTER CAPI_HEADER_FILES EXCLUDE REGEX "uvcpp_c_internal\\.h$")
# 下层模块关着的子头**不装**。这不是洁癖：装了它就等于承诺一份符号根本不存在的
# 接口（`UVCPP_WEBAPP_ENABLE=0` 的库里没有 `uvcpp_c_app_new`），而使用方要到
# **运行时**才发现（`EntryPointNotFoundException`）—— 与 `capi_symbols.lock`
# 要防的是同一件事，只是这里防在"头装不装"那一侧。伞头 `uvcpp_c.h` 自己也按
# `uvcpp_config.h` 里的宏决定拉哪几份，两边说的是同一句话。
#
# `UVCPP_CAPI_DISABLED` 由上面 capi 那一段的**同一张表**填出来（见那里的注释）。
foreach(_uvcpp_capi_base ${UVCPP_CAPI_DISABLED})
  list(FILTER CAPI_HEADER_FILES EXCLUDE REGEX "${_uvcpp_capi_base}\\.h$")
endforeach()
if(CAPI_HEADER_FILES AND UVCPP_ENABLE_CAPI)
  install(FILES ${CAPI_HEADER_FILES} DESTINATION include/capi)
endif()

# src/db/ —— 数据库模块。公开面是 `uvcpp_db_client`（一个连接一个对象）加上
# 四个值类型（status / value / row+table / params），装到 `include/db/`，
# 与别的模块同一条流水线。
#
# `uvcpp_db_driver.h` 是**私有**头：里面是连接串解析、驱动虚基类与三个工厂函数
# —— 按定义就是实现细节（使用者拿到的是 `uvcpp_db_client`，不是驱动），而且
# 它一旦装出去，"驱动接口可以随便改"这句话就不成立了。三个后端的 .cpp 与
# `uvcpp_db_factory.cpp` 都带它，所以它必须留在源树里。
#
# 另外五份也是私有的（`UVCPP_DB_RUNTIME_LOAD` 那套）：
#   * `uvcpp_db_mysql_api.h` / `uvcpp_db_pgsql_api.h` / `uvcpp_db_odbc_api.h` /
#     `uvcpp_db_mongodb_api.h`
#     —— 函数指针表，就是后端的内部 ABI；它们还各自
#     `#include <mysql/mysql.h>` / `<libpq-fe.h>` / `<sql.h>` /
#     `<mongoc/mongoc.h>` + `<bson/bson.h>`，
#     而**公开面一个客户端库的类型都不出现**（`uvcpp_db_client.h` 只带自己的
#     头），装出去等于让使用者以为那份客户端头也是我们的依赖。
#   * `uvcpp_db_runtime_load.h` —— `dlopen`/`dlsym` 的两个原语，纯内部。
#
# **这处排除与 `tests/tools/package_release.py` 的 `PRIVATE_HEADERS` 是一对**：
# 那个脚本自己按文件名清单摘私有头，两处必须一起改 —— 只改这里的话，
# `package_release.py` 打出来的包里照样会带上它。
file(GLOB DB_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/db/*.h")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_driver\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_mysql_api\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_pgsql_api\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_odbc_api\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_mongodb_api\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_oracle_api\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_runtime_load\\.h$")
list(FILTER DB_HEADER_FILES EXCLUDE REGEX "uvcpp_db_raw_internal\\.h$")
if(DB_HEADER_FILES AND UVCPP_ENABLE_DB)
  install(FILES ${DB_HEADER_FILES} DESTINATION include/db)
endif()

# src/orm/ —— 单表 ORM 的模型声明与元数据层。三份头都是公开面：
# value（nullable + 类型映射）、model（字段元数据/宏/校验）、error（返回码）。
# 没有私有头 —— 这一层还没有实现细节要藏。
file(GLOB ORM_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/orm/*.h")
if(ORM_HEADER_FILES AND UVCPP_BUILD_ORM)
  install(FILES ${ORM_HEADER_FILES} DESTINATION include/orm)
endif()

# src/redis/ 的公开头：只有 `uvcpp_redis.h` 一份进包。`uvcpp_redis_resp.h` 是
# **私有头** —— 它带出 `uvcpp_redis_value_impl` 的完整定义、解析器的状态与
# `uvcpp_redis_value_factory`，那些都是模块内部契约，不是 API。
#
# **这处排除与 `tests/tools/package_release.py` 的 `PRIVATE_HEADERS` 是一对**：
# 那个脚本按文件名清单摘私有头，两处必须一起改 —— 只改这里的话，打出来的包里
# 照样会带上它。
file(GLOB REDIS_HEADER_FILES "${CMAKE_SOURCE_DIR}/src/redis/*.h")
list(FILTER REDIS_HEADER_FILES EXCLUDE REGEX "uvcpp_redis_resp\\.h$")
if(REDIS_HEADER_FILES AND UVCPP_ENABLE_REDIS)
  install(FILES ${REDIS_HEADER_FILES} DESTINATION include/redis)
endif()

# If we built libuv from source as part of this project, install its public headers too
if(UVCPP_BUILD_LIBUV_FROM_SOURCE AND DEFINED libuv_SOURCE_DIR)
  message(STATUS "Installing libuv headers from ${libuv_SOURCE_DIR}/include into include/libuv")
  install(DIRECTORY ${libuv_SOURCE_DIR}/include/ DESTINATION include/libuv FILES_MATCHING PATTERN "*.h")
endif()

# If we built zlib from source as part of this project, install its public headers
# too —— 与上面 libuv 那段同理，而少了它这里**直接编不过**：公开且会被安装的
# `src/web/uvcpp_ws_parser.h` 在 `#if UVCPP_ZLIB_ENABLE` 里 `#include <zlib.h>`，
# 而生成的 `uvcpp_config.h` 把该宏**默认定成 1**（还带一条 `#error` 禁止你自己
# 定义成 0）—— 拿到我们安装前缀的使用者一定会去包含 `zlib.h`，可我们又是把 zlib
# **静态**链进 `libuvcpp.so` 的，系统路径上什么都没有。以前只有
# `tests/tools/package_release.py` 给**发布包**补这两个头（那脚本手工组装 stage、
# 不走 install），`cmake --install` 出来的前缀里没有 ⇒ "从源码建库"的使用者一编
# 就死在 `fatal error: zlib.h: No such file or directory`（HttpArena 入口实测）。
#
# 两个文件在两个目录，不能只取一处：`zlib.h` 在**源码**目录，`zconf.h` 由 zlib
# 自己的 CMake 在**配置期**用 `configure_file` 生成到**构建**目录（v1.3.1 里那一步
# 是无条件的，所以 install 期它一定在）。装到 `include/` 顶层而不是
# `include/zlib/`：公开头写的是 `#include <zlib.h>`，与 libuv 那些头的道理相同。
#
# 系统 zlib 的那条支路不装 —— 那种平台的使用者手里本来就有这份头。
# `UVCPP_ZLIB_FROM_SOURCE` 只在上面 FetchContent 那条支路里设（理由见那里：
# `DEFINED zlib_SOURCE_DIR` 是缓存项，翻回系统支路也不消失）。
if(UVCPP_ENABLE_ZLIB AND UVCPP_ZLIB_FROM_SOURCE)
  message(STATUS "Installing zlib headers (${zlib_SOURCE_DIR}/zlib.h, ${zlib_BINARY_DIR}/zconf.h) into include")
  install(FILES "${zlib_SOURCE_DIR}/zlib.h" "${zlib_BINARY_DIR}/zconf.h" DESTINATION include)
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/src/uvcpp.h")
  install(FILES ${CMAKE_SOURCE_DIR}/src/uvcpp.h DESTINATION include)
endif()

# pkg-config 文件。发布 zip 那份是 `tests/tools/package_release.py` 手写的
# （zip 不走 install 规则）；这里补的是 `cmake --install` 这条路 —— .deb/.rpm
# 与源码安装都从它拿。路径全部相对 `${pcfiledir}`，所以 `--prefix` 改到哪儿都成立：
#   /usr/lib/pkgconfig     -> prefix=/usr,     libdir=/usr/lib
#   /usr/lib64/pkgconfig   -> prefix=/usr,     libdir=/usr/lib64
#
# `Requires` 只列**公开头里会出现**的依赖：`<uv.h>`（src/net、src/grpc）与
# `<zlib.h>`（src/web/uvcpp_ws_parser.h）。OpenSSL/brotli 的公开头里没有，
# nlohmann 没有 .pc —— 那两样走包管理器的 Depends/Requires。
#
# 只列**系统**依赖。FetchContent 编进来的 libuv/zlib 没有可依赖的 .pc（那种安装
# 本来也发不出它们的头，不是一份能被别人消费的前缀，见上面装 zlib 头那段）；
# 写成 `Requires: libuv` 会让 pkg-config 去找一份不存在的包，直接报错。
set(UVCPP_PC_REQUIRES "")
set(UVCPP_PC_CFLAGS "")
if(NOT UVCPP_LIBUV_FROM_SOURCE)
  string(APPEND UVCPP_PC_REQUIRES "libuv")
else()
  # 公开头里的 `#include <uv.h>`：FetchContent 的头装在 include/libuv/，
  # 没有 `Requires: libuv` 可依赖，只能自己把路径加上。
  string(APPEND UVCPP_PC_CFLAGS " -I${includedir}/libuv")
endif()
if(UVCPP_ENABLE_ZLIB AND NOT UVCPP_ZLIB_FROM_SOURCE)
  if(UVCPP_PC_REQUIRES)
    string(APPEND UVCPP_PC_REQUIRES " ")
  endif()
  string(APPEND UVCPP_PC_REQUIRES "zlib")
endif()
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/uvcpp.pc.in"
  "${CMAKE_CURRENT_BINARY_DIR}/uvcpp.pc" @ONLY)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/uvcpp.pc"
        DESTINATION lib/pkgconfig)

write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/uvcppConfigVersion.cmake"
  VERSION ${UVCPP_VERSION}
  COMPATIBILITY AnyNewerVersion)

configure_package_config_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/uvcppConfig.cmake.in"
  "${CMAKE_CURRENT_BINARY_DIR}/uvcppConfig.cmake"
  INSTALL_DESTINATION ${CONFIG_INSTALL_DIR})

install(FILES "${CMAKE_CURRENT_BINARY_DIR}/uvcppConfig.cmake"
              "${CMAKE_CURRENT_BINARY_DIR}/uvcppConfigVersion.cmake"
        DESTINATION ${CONFIG_INSTALL_DIR})

install(EXPORT uvcppTargets FILE uvcppTargets.cmake NAMESPACE uvcpp:: DESTINATION ${CONFIG_INSTALL_DIR})

message(STATUS "Configured uvcpp (shared=${BUILD_SHARED_LIBS})")

# RUN_TESTS target: builds available test executables and runs CTest.
# It will only run tests that were added during configure (so it respects
# UVCPP_BUILD_TESTS / UVCPP_BUILD_FUNCTIONAL and which test targets exist).
if (UVCPP_BUILD_TESTS)
  # Collect test executables that may exist in this build.
  set(_run_tests_deps)
  if (TARGET test_handle_unit)
    list(APPEND _run_tests_deps test_handle_unit)
  endif()
  if (TARGET test_req_unit)
    list(APPEND _run_tests_deps test_req_unit)
  endif()
  if (TARGET test_uvcpp_unit)
    list(APPEND _run_tests_deps test_uvcpp_unit)
  endif()
  # Collect functional test executables created under tests/functional
  file(GLOB _func_test_sources CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/functional/*.cpp)
  set(_run_func_deps)
  foreach(_fsrc ${_func_test_sources})
    get_filename_component(_name ${_fsrc} NAME_WE)
    string(REGEX REPLACE "[^a-zA-Z0-9_]" "_" exe_name "test_${_name}")
    if(TARGET ${exe_name})
      list(APPEND _run_func_deps ${exe_name})
    endif()
  endforeach()
  # Functional tests are registered via add_test; ensure ctest is invoked.
  # Note: use generator-expression $<CONFIG> so multi-config generators (Visual Studio)
  # pass the correct configuration to ctest (-C <config>).
  add_custom_target(run_uvcpp_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure -C $<CONFIG>
    DEPENDS ${_run_tests_deps} ${_run_func_deps}
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Run all configured uvcpp tests (unit + functional)"
  )
endif()

if(WIN32)
  # 需要被拷入 DLL 的测试输出目录。**tests/expand 曾经不在这份清单里**，于是
  # `test_memory_pool` 缺少 uvcpp.dll/llhttp.dll/zlib1.dll，在打印任何东西之前就以
  # STATUS_DLL_NOT_FOUND (0xc0000135) 退出 —— 看起来像崩溃，实际是漏拷。
  #
  # 配置子目录只在多配置生成器（VS）下存在：`$<CONFIG>` 在 Ninja 单配置树上会
  # 展开成 `Release`，于是拷贝全部落进一个**没人读**的 tests/unit/Release/，
  # 表面上"拷成功了"，跑起来照样 0xc0000135。这正是本机 Ninja 树上 copy_test_dlls
  # 一直静默失效的原因（不是缺 pwsh）。
  if(CMAKE_CONFIGURATION_TYPES)
    set(_cfg_subdir "/$<CONFIG>")
  else()
    set(_cfg_subdir "")
  endif()

  set(_test_dll_dirs
    "${CMAKE_BINARY_DIR}/tests/unit${_cfg_subdir}"
    "${CMAKE_BINARY_DIR}/tests/functional${_cfg_subdir}"
  )
  if(TARGET test_memory_pool)
    list(APPEND _test_dll_dirs "${CMAKE_BINARY_DIR}/tests/expand${_cfg_subdir}")
  endif()
  # `tests/capi` 是 1.4.1 加的（`UVCPP_ENABLE_CAPI=ON` 才有目标），加的时候
  # **漏了这一行** —— 与 `tests/expand` 当初漏掉是同一件事、同一个后果：那三支
  # 用例全是**纯 C**（`.c`），链的照样是 `uvcpp.dll` / `uv.dll` / `llhttp.dll`，
  # 少一个就是在进 `main()` 之前就被加载器拦下、一个字节都不打印。
  #
  # 挂 `if(TARGET test_capi_net_func)` 而不是 `if(UVCPP_ENABLE_CAPI)`：这一排
  # 邻居全是 TARGET 判据，而"这个目录里到底有没有 .exe"由**目标存不存在**说了
  # 算 —— 模块开着但某个用例被按模块过滤掉时，前者问的还是对的那件事。
  # (`test_capi_net_func` 是那一支里**无条件**登记的一支，见 tests/capi/CMakeLists.txt。)
  if(TARGET test_capi_net_func)
    list(APPEND _test_dll_dirs "${CMAKE_BINARY_DIR}/tests/capi${_cfg_subdir}")
  endif()
  # 示例的输出目录同样需要 DLL：webapp_demo.exe 直接依赖 uvcpp.dll / uv.dll /
  # llhttp.dll，缺一个就是 0xc0000135 静默退出。
  if(TARGET webapp_demo)
    list(APPEND _test_dll_dirs "${CMAKE_BINARY_DIR}/examples${_cfg_subdir}")
  endif()
  # 压测靶场同理：uvcpp_bench_server.exe 也直接依赖 uvcpp.dll / uv.dll /
  # llhttp.dll，缺一个就是那个 0xc0000135 的静默退出 —— 而静默退出的靶场
  # 在压测脚本眼里和"服务起不来"是同一件事，会被误读成服务端的锅。
  if(TARGET uvcpp_bench_server)
    list(APPEND _test_dll_dirs "${CMAKE_BINARY_DIR}/bench${_cfg_subdir}")
  endif()

  # 收集所有要拷的 DLL 与其依赖目标
  set(_dll_files "")
  set(_dll_deps "")
  if(TARGET uvcpp)
    list(APPEND _dll_files "$<TARGET_FILE:uvcpp>")
    list(APPEND _dll_deps uvcpp)
  endif()
  if(TARGET uv)
    list(APPEND _dll_files "$<TARGET_FILE:uv>")
    list(APPEND _dll_deps uv)
  endif()
  # llhttp 与 zlib 同样是 uvcpp.dll 的运行时依赖：缺失时测试进程会以
  # STATUS_DLL_NOT_FOUND (0xc0000135) 直接退出，且不打印任何测试输出。
  if(TARGET llhttp_shared)
    list(APPEND _dll_files "$<TARGET_FILE:llhttp_shared>")
    list(APPEND _dll_deps llhttp_shared)
  endif()
  if(UVCPP_ENABLE_ZLIB)
    if(TARGET zlib AND TARGET zlib_shared)
      list(APPEND _dll_files "$<TARGET_FILE:zlib_shared>")
      list(APPEND _dll_deps zlib_shared)
    elseif(ZLIB_FOUND AND ZLIB_LIBRARY_RELEASE)
      # 系统 zlib：导入库在 lib/，运行时 DLL 在其同级的 bin/ 下
      get_filename_component(_zlib_lib_dir "${ZLIB_LIBRARY_RELEASE}" DIRECTORY)
      get_filename_component(_zlib_prefix "${_zlib_lib_dir}" DIRECTORY)
      file(GLOB _zlib_dlls "${_zlib_prefix}/bin/zlib*.dll" "${_zlib_lib_dir}/zlib*.dll")
      list(APPEND _dll_files ${_zlib_dlls})
      if(NOT _zlib_dlls)
        message(WARNING
          "UVCPP_ENABLE_ZLIB=ON with system zlib, but no zlib DLL was found near "
          "${ZLIB_LIBRARY_RELEASE}. Windows tests will fail with 0xc0000135 until "
          "zlib1.dll is on PATH or copied next to the test executables.")
      endif()
    endif()
  endif()
  # nghttp2 刻意不进这张表：它被压成静态（见上面 nghttp2_configure 的注释），
  # 链进 uvcpp.dll 后不新增任何运行时依赖，所以这里**不该**出现 nghttp2.dll。
  #
  # OpenSSL 运行时 DLL 位于 OPENSSL_ROOT_DIR/bin（导入库在 lib/），且文件名为版本化
  # （libssl-3-x64.dll / libcrypto-3-x64.dll），故用 glob 定位后复制到测试目录。
  if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    if(OPENSSL_ROOT_DIR AND IS_DIRECTORY "${OPENSSL_ROOT_DIR}/bin")
      file(GLOB _openssl_dlls "${OPENSSL_ROOT_DIR}/bin/libssl-*.dll" "${OPENSSL_ROOT_DIR}/bin/libcrypto-*.dll")
      list(APPEND _dll_files ${_openssl_dlls})
    endif()
  endif()

  # 各目录先建出来：`cmake -E copy_if_different` 不会创建目标目录，而全新工作区里
  # 这些目录尚未由任何一次构建产生，直接拷会失败。
  #
  # 用单个 add_custom_target 串起有序 COMMAND 列表，而不是 add_custom_command
  # (TARGET ... PRE_BUILD)：后者在非 VS 生成器上被当成 PRE_LINK，挂在一个没有
  # 链接步骤的自定义目标上语义不明。
  set(_copy_cmds "")
  foreach(_dir ${_test_dll_dirs})
    list(APPEND _copy_cmds COMMAND ${CMAKE_COMMAND} -E make_directory "${_dir}")
  endforeach()
  foreach(_f ${_dll_files})
    foreach(_dir ${_test_dll_dirs})
      list(APPEND _copy_cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_f}" "${_dir}/")
    endforeach()
  endforeach()

  # **必须带 ALL**：不带的话 `cmake --build .` 根本不跑这个目标（它是自定义目标，
  # 不在默认的 `all` 里），测试目录里一个 DLL 都没有，ctest 全表以
  # STATUS_DLL_NOT_FOUND (0xc0000135) 在 0.01 秒内退出 —— 看起来像全盘崩溃，
  # 实际只是没拷。本机之所以没暴露，是因为验证时敲的是
  # `cmake --build . --target copy_test_dlls`；换到 CI 上用默认目标就全军覆没。
  # 带 ALL 之后它每次构建都跑，copy_if_different 让它基本不花时间。
  add_custom_target(copy_test_dlls ALL ${_copy_cmds}
    DEPENDS ${_dll_deps}
    COMMENT "Copy uvcpp/libuv DLLs into test folders"
    VERBATIM
  )

  # run_uvcpp_tests 只在 UVCPP_BUILD_TESTS=ON 时建（见上方 if），而 copy_test_dlls
  # 在 WIN32 下恒建。少了这个守卫，`-DUVCPP_BUILD_TESTS=OFF` 在 Windows/MinGW 上
  # 会在 generate 阶段直接失败（add_dependencies 指向不存在的目标），选项等于不可用。
  if(TARGET run_uvcpp_tests)
    add_dependencies(run_uvcpp_tests copy_test_dlls)
  endif()
endif()

# Ensure test executables can find uvcpp/libuv DLLs at runtime (Windows).
# For each test that exists, add PATH entries pointing to the uvcpp and libuv target dirs.
if(WIN32)
  set(_test_list test_handle_unit test_req_unit test_uvcpp_unit)
  foreach(_t ${_test_list})
    if (EXISTS "${CMAKE_BINARY_DIR}/tests/unit/${CMAKE_CFG_INTDIR}/${_t}.exe" OR TARGET ${_t})
      # Build environment string using generator expressions if targets exist.
      set(_env "")
      if(TARGET uvcpp)
        list(APPEND _env "PATH=$<TARGET_FILE_DIR:uvcpp>")
      endif()
      if(TARGET uv)
        list(APPEND _env "PATH=$<TARGET_FILE_DIR:uv>")
      endif()
      if(_env)
        string(JOIN ";" _env_str ${_env})
        # Only set properties for tests that exist in the current CTest registry.
        get_property(_cmake_all_tests GLOBAL PROPERTY TESTS)
        list(FIND _cmake_all_tests ${_t} _test_index)
        if(NOT _test_index EQUAL -1)
          set_tests_properties(${_t} PROPERTIES ENVIRONMENT "${_env_str}")
        endif()
      endif()
    endif()
  endforeach()
endif()
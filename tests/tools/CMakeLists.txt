cmake_minimum_required(VERSION 3.20)

# 跨后端功能验收矩阵（`tests/tools/db_acceptance.cpp`）。
#
# 它**不是一个 ctest 用例**：它要一个真的服务端连接串（`--url`），没有时按
# 用法错误退 2，注册进 ctest 只会在每一格 CI 上红一次。它是一个**工具**：
# 谁要验收就把连接串给它，逐项 PASS/FAIL/SKIP 打出来。
#
# 但它必须**编得出来**。PR #170 只加了 .cpp、没加目标，于是 `cmake --build`
# 根本不碰它 —— 「构建通过」那句话对这份文件什么都不说明。这里补上目标，
# 并让它在 db 模块没编进来的树上**不存在**（与本仓「没测不许长得像测过」同形）。
if(UVCPP_ENABLE_DB)
  add_executable(db_acceptance db_acceptance.cpp)

  # `src` 是公开头的根（`<db/uvcpp_db.h>`、`<redis/uvcpp_redis.h>`），
  # `build/include` 是 configure 期生成的 `uvcpp_config.h`。前者也顺着
  # `${UVCPP_LIB_TARGET}` 的 PUBLIC include 传过来，这里显式写一份，理由与
  # tests/unit 那几条相同：目标改了也不能让工具**静默**编不过。
  target_include_directories(db_acceptance PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/include)

  target_link_libraries(db_acceptance PRIVATE
    ${UVCPP_LIB_TARGET} ${LIBUV_LIB})

  # 静态库构建下客户端库不会顺着 `uvcpp` 传过来（库上那一条是 PRIVATE +
  # `$<BUILD_INTERFACE:>`，见 tests/functional/CMakeLists.txt 里同一段理由）。
  if(UVCPP_DB_LINK_LIBS)
    target_link_libraries(db_acceptance PRIVATE ${UVCPP_DB_LINK_LIBS})
  endif()

  # MongoDB 的客户端库 `libmongoc2.so.2` 自己 NEEDED `libmongocrypt` /
  # `libutf8proc`，而它们与 mongoc 不一定在同一个搜索路径里。链一个消费者
  # 可执行文件时，GNU ld 会顺着 `libuvcpp.so` 的 DT_NEEDED 往下找，找不到
  # 就报 `undefined reference to mongocrypt_*` / `utf8proc_NFKC` —— 报错落在
  # 别人的库里，看着像本仓的链接行写错了。`-rpath-link` 把 mongoc 所在目录
  # 交给链接器，**只在链接期**用，不进产物的 RUNPATH。路径从
  # `UVCPP_DB_MONGOC_LIBRARY` 派生（运行时加载那一档它是空的，那时没有这条
  # 链接期依赖）。
  if(UNIX AND UVCPP_DB_MONGOC_LIBRARY)
    get_filename_component(_uvcpp_db_acceptance_mongo_dir
      "${UVCPP_DB_MONGOC_LIBRARY}" DIRECTORY)
    target_link_options(db_acceptance PRIVATE
      "-Wl,-rpath-link,${_uvcpp_db_acceptance_mongo_dir}")
  endif()

  if(WIN32)
    # 静态 libuv 的 util.c 要这四个（GetAdaptersAddresses / GetProcessMemoryInfo
    # / GetUserProfileDirectoryW），与 tests/functional 逐条相同。
    target_link_libraries(db_acceptance PRIVATE ws2_32 iphlpapi psapi userenv)
  endif()
endif()

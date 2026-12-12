# 跨后端验收工具（`tests/tools/db_acceptance.cpp`）。
#
# 它**不是 ctest 用例**：要真的 MySQL / PostgreSQL 服务端，URL 由调用方给，
# 机器上没有就没人知道该跳还是该红。所以这里只建可执行文件、不 add_test ——
# 「没跑」就是没跑，不会在 ctest 里长成一条绿色。
#
# 只在 `UVCPP_BUILD_TESTS=ON`（本目录的父级）且 DB 模块编进来时存在。DB 关掉时
# 目标不存在：`db/uvcpp_db.h` 整个落在 `#if UVCPP_DB_ENABLE` 外面，硬建只会
# 编译失败。与 `tests/functional/CMakeLists.txt` 摘 `db_*` 用例是同一条规矩。
if(UVCPP_ENABLE_DB)
  add_executable(db_acceptance ${CMAKE_CURRENT_SOURCE_DIR}/db_acceptance.cpp)
  target_include_directories(db_acceptance PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(db_acceptance PRIVATE ${UVCPP_LIB_TARGET} ${LIBUV_LIB})
  if(WIN32)
    target_link_libraries(db_acceptance PRIVATE ws2_32)
  endif()

  # 静态库构建下客户端库不会跟着共享库走，得自己链（与 functional 的 db 用例
  # 同一条理由，见 tests/functional/CMakeLists.txt 里那段注释）。
  if(UVCPP_DB_LINK_LIBS)
    target_link_libraries(db_acceptance PRIVATE ${UVCPP_DB_LINK_LIBS})
  endif()

  # **只给这个目标**换回老式 DT_RPATH（GNU ld 的 `--disable-new-dtags`）。
  #
  # 理由不是"偏好"，是验收命令必须原样可用：本机 MongoDB 客户端库是直接链接
  # 形态（`UVCPP_DB_RUNTIME_LOAD=OFF`），`libmongoc2.so.2` 自己还依赖
  # `libmongocrypt.so.0` / `libutf8proc.so.3`，而它们装在同一目录
  # `~/.local/opt/mongo-client/lib` 下。RUNPATH（现代默认）**不参与传递依赖的
  # 搜索**，于是 `LD_LIBRARY_PATH` 里没列出那个目录时，进程在 `main()` 之前就
  # 以 `libmongocrypt.so.0: cannot open shared object file` 退出 —— 与这个工具
  # 测什么都无关，却会让整条命令失败。DT_RPATH 参与传递依赖搜索。
  #
  # 链接行上带 `UVCPP_DB_LINK_LIBS` 之后，CMake 会把 MongoDB 库所在的目录写进
  # RPATH，于是同一目录下的 mongocrypt/utf8proc 跟着被找到。这不是给工具开后门：
  # 任何 `UVCPP_DB_RUNTIME_LOAD=OFF` 的消费者都会碰到同一件事，这里只是让**验收
  # 工具**不因为一个与数据库后端无关的加载期依赖而跑不起来。
  if(UNIX AND NOT APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(db_acceptance PRIVATE "-Wl,--disable-new-dtags")
  endif()
endif()

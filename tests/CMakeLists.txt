cmake_minimum_required(VERSION 3.20)

project(uvcpp_tests)

# Consolidated unit tests only
add_subdirectory(unit)



# 跨后端验收矩阵：`db_acceptance --url <连接串> [--url ...] [--json]`。
# 只有 db 模块编进来时才存在（否则 src/db/*.h 整段落在 #if 外，编不过）。
if (UVCPP_ENABLE_DB)
  add_executable(db_acceptance ${CMAKE_CURRENT_SOURCE_DIR}/tools/db_acceptance.cpp)
  target_include_directories(db_acceptance PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(db_acceptance PRIVATE ${UVCPP_LIB_TARGET} ${LIBUV_LIB})
endif()

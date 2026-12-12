cmake_minimum_required(VERSION 3.20)

project(uvcpp_tests)

# Consolidated unit tests only
add_subdirectory(unit)

# 验收工具（`db_acceptance`）。不是 ctest 用例：它要一个真的服务端连接串，
# 目标是 `UVCPP_ENABLE_DB=ON` 时才存在（见该目录的 CMakeLists.txt）。
add_subdirectory(tools)



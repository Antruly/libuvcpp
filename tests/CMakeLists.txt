cmake_minimum_required(VERSION 3.20)

project(uvcpp_tests)

# Consolidated unit tests.
add_subdirectory(unit)

# 跨后端验收工具（非 ctest 用例：要真服务端，见目录里的注释）。
add_subdirectory(tools)



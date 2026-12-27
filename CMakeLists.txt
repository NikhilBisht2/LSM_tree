cmake_minimum_required(VERSION 3.14)
project(lsm_tree CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(lsm_cli main.cpp)
add_executable(lsm_test test.cpp)
add_executable(lsm_bench bench.cpp)

enable_testing()
add_test(NAME lsm_test COMMAND lsm_test)

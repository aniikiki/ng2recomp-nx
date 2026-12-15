cmake_minimum_required(VERSION 3.20)
project(ng2_unit_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

enable_testing()

add_executable(ng2_unit_tests unit_tests.cpp)
target_include_directories(ng2_unit_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
if(NOT MSVC)
  target_compile_options(ng2_unit_tests PRIVATE -Wall -Wextra -Werror)
endif()

add_test(NAME ng2_unit_tests COMMAND ng2_unit_tests)

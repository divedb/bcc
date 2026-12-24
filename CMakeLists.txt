cmake_minimum_required(VERSION 3.20)

project(bcc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/BccHelpers.cmake)
add_subdirectory(third_party/CLI11)

# Drivers and tests need the source-tree location of the built-in headers.
bcc_cc_library(
  NAME builtin_headers
  DEFINES BCC_BUILTIN_HEADERS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/lib/Headers"
)

add_subdirectory(src)
add_subdirectory(tools)
add_subdirectory(examples)

option(BUILD_TESTING "Build the bcc tests" ON)
if(BUILD_TESTING)
  enable_testing()
  add_subdirectory(tests)
endif()

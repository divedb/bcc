cmake_minimum_required(VERSION 3.20)

project(bcc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_subdirectory(third_party/CLI11)
add_subdirectory(src)
add_subdirectory(tests)
add_subdirectory(tools)

# Built-in compiler headers (stddef.h, stdarg.h, ...). Drivers and tests link
# this interface target to learn the source-tree location at compile time.
add_library(bcc_builtin_headers INTERFACE)
target_compile_definitions(bcc_builtin_headers INTERFACE
  BCC_BUILTIN_HEADERS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/lib/Headers")

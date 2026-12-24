include_guard(GLOBAL)

# NAME omits the bcc_ prefix. Consumers can link either bcc_name or bcc::name.
function(bcc_cc_library)
  cmake_parse_arguments(PARSE_ARGV 0 LIB "" "NAME" "SRCS;DEPS;DEFINES")
  if(NOT LIB_NAME OR LIB_UNPARSED_ARGUMENTS OR LIB_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "Invalid bcc_cc_library arguments: ${ARGV}")
  endif()

  set(target bcc_${LIB_NAME})
  if(LIB_SRCS)
    add_library(${target} ${LIB_SRCS})
    set(scope PUBLIC)
  else()
    add_library(${target} INTERFACE)
    set(scope INTERFACE)
  endif()
  add_library(bcc::${LIB_NAME} ALIAS ${target})

  target_include_directories(${target} ${scope} "${PROJECT_SOURCE_DIR}/include")
  target_compile_features(${target} ${scope} cxx_std_20)
  target_compile_definitions(${target} ${scope} ${LIB_DEFINES})
  target_link_libraries(${target} ${scope} ${LIB_DEPS})
endfunction()

# DATA paths are relative to the suite's source directory.
function(bcc_cc_test)
  cmake_parse_arguments(PARSE_ARGV 0 TEST "" "NAME" "SRCS;DEPS;DATA")
  if(NOT TEST_NAME OR NOT TEST_SRCS OR TEST_UNPARSED_ARGUMENTS OR TEST_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "Invalid bcc_cc_test arguments: ${ARGV}")
  endif()

  set(target bcc_${TEST_NAME})
  add_executable(${target} ${TEST_SRCS})
  target_link_libraries(${target} PRIVATE ${TEST_DEPS} GTest::gtest_main)
  if(TEST_DATA)
    file(COPY ${TEST_DATA} DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(${target} PRIVATE TEST_DATA_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    # Cases in each regression runner share a temporary directory.
    gtest_discover_tests(${target} PROPERTIES RESOURCE_LOCK ${target})
  else()
    gtest_discover_tests(${target})
  endif()
endfunction()

# Tool names are used verbatim for compatibility with existing build targets.
function(bcc_cc_binary)
  cmake_parse_arguments(PARSE_ARGV 0 BIN "" "NAME;OUTPUT_NAME" "SRCS;DEPS")
  if(NOT BIN_NAME OR NOT BIN_SRCS OR BIN_UNPARSED_ARGUMENTS OR BIN_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "Invalid bcc_cc_binary arguments: ${ARGV}")
  endif()

  add_executable(${BIN_NAME} ${BIN_SRCS})
  target_link_libraries(${BIN_NAME} PRIVATE ${BIN_DEPS})
  if(BIN_OUTPUT_NAME)
    set_target_properties(${BIN_NAME} PROPERTIES OUTPUT_NAME "${BIN_OUTPUT_NAME}")
  endif()
endfunction()

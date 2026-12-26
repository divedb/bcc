include(FetchContent)

FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)

set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)
include(GoogleTest)

bcc_cc_test(
  NAME basic_test
  SRCS unittest/basic/file_manager_test.cc
  DEPS bcc::basic
)

bcc_cc_test(
  NAME lex_test
  SRCS
    unittest/lex/cursor_test.cc
    unittest/lex/identifier_util_test.cc
    unittest/lex/lexer_test.cc
    unittest/lex/numeric_literal_test.cc
  DEPS bcc::lex
)

bcc_cc_test(
  NAME pp_test
  SRCS
    unittest/pp/conditional_test.cc
    unittest/pp/directive_test.cc
    unittest/pp/function_macro_test.cc
    unittest/pp/identifier_table_test.cc
    unittest/pp/include_test.cc
    unittest/pp/macro_expansion_test.cc
    unittest/pp/macro_print_test.cc
    unittest/pp/pp_client_test.cc
    unittest/pp/pp_lexer_test.cc
    unittest/pp/predefined_macro_test.cc
    unittest/pp/preprocessor_test.cc
  DEPS bcc::pp bcc::builtin_headers
)

bcc_cc_test(
  NAME as_test
  SRCS unittest/as/assembler_test.cc
  DEPS bcc::as
)

bcc_cc_test(
  NAME ir_test
  SRCS
    unittest/ir/use_list_test.cc
    unittest/ir/cfg_test.cc
    unittest/ir/ir_mutation_test.cc
    unittest/ir/verifier_test.cc
    unittest/ir/folder_test.cc
    unittest/ir/constant_expr_test.cc
  DEPS bcc::ir
)

# ABI parameter attributes (signext/zeroext/byval/sret) interop tests:
# IR-text assertions (always run) plus differential execution of
# bcc-lowered callers linked against system-compiler callees. The
# execution half needs an LLVM clang that can assemble bcc's IR text
# (BCC_TEST_LLVM_CLANG) and a system C compiler; it skips without them,
# per the ir.md §4 note on toolchain-dependent differential testing.
bcc_cc_test(
  NAME abi_test
  SRCS unittest/ir/abi_param_attr_test.cc
  DEPS bcc::parse bcc::codegen bcc::builtin_headers
)

bcc_cc_test(
  NAME frontend_test
  SRCS
    unittest/frontend/builtin_headers_test.cc
    unittest/frontend/codegen_test.cc
    unittest/frontend/parser_test.cc
    unittest/frontend/sema_test.cc
  DEPS bcc::parse bcc::codegen bcc::builtin_headers
)

add_subdirectory(regression/preprocessor)
add_subdirectory(regression/lexer)

add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/tools" tools)

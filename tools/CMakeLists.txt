set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

bcc_cc_binary(
  NAME bcc-lex
  SRCS bcc_lex.cc
  DEPS bcc::lex
)

bcc_cc_binary(
  NAME bcc-cpp
  SRCS bcc_cpp.cc
  DEPS bcc::pp bcc::builtin_headers
)

bcc_cc_binary(
  NAME bcc-cc1
  SRCS bcc_cc1.cc
  DEPS bcc::parse bcc::codegen bcc::builtin_headers CLI11::CLI11
)

bcc_cc_binary(
  NAME bcc-diag-demo
  SRCS bcc_diag_demo.cc
  DEPS bcc::basic
)

bcc_cc_binary(
  NAME bcc-as
  SRCS bcc_as.cc
  DEPS bcc::as CLI11::CLI11
)

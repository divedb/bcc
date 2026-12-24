set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

bcc_cc_binary(
  NAME token_dump
  SRCS token_dump.cc
  DEPS bcc::lex
)

bcc_cc_binary(
  NAME pp_dump
  SRCS pp_dump.cc
  DEPS bcc::pp bcc::builtin_headers
)

bcc_cc_binary(
  NAME cc_dump
  SRCS cc_dump.cc
  DEPS bcc::parse bcc::codegen bcc::builtin_headers CLI11::CLI11
)

bcc_cc_binary(
  NAME diag_demo
  SRCS diag_demo.cc
  DEPS bcc::basic
)

bcc_cc_binary(
  NAME bcc_as_tool
  OUTPUT_NAME bcc-as
  SRCS bcc_as.cc
  DEPS bcc::as CLI11::CLI11
)

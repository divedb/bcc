set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

bcc_cc_binary(
  NAME bcc-diag-demo
  SRCS bcc_diag_demo.cc
  DEPS bcc::basic CLI11::CLI11
)

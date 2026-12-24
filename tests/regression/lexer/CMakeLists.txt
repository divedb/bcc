bcc_cc_test(
  NAME lex_regression
  SRCS runner.cc
  DEPS bcc::pp
  DATA tokens comments unicode clang_c
)

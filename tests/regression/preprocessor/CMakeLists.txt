bcc_cc_test(
  NAME pp_regression
  SRCS runner.cc
  DEPS bcc::pp
  DATA macro include conditional pragma token_paste stringify vararg spacing clang_c
)

bcc_cc_library(
  NAME codegen
  SRCS
    abi.cc
    codegen_atomic.cc
    codegen_call.cc
    codegen_decl.cc
    codegen_expr.cc
    codegen_expr_agg.cc
    codegen_expr_scalar.cc
    codegen_function.cc
    codegen_module.cc
    codegen_stmt.cc
    codegen_types.cc
    constant_emitter.cc
    module_builder.cc
    record_layout_builder.cc
    targets/x86_64.cc
  DEPS bcc::ast bcc::ir
)

target_include_directories(bcc_codegen PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Preserve the library location used before this directory had its own target.
set_target_properties(bcc_codegen PROPERTIES
  ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/src"
  LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/src"
)

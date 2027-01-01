bcc_cc_library(
  NAME support
  SRCS support/memory_buffer.cc
)

bcc_cc_library(
  NAME basic
  SRCS
    basic/diagnostic.cc
    basic/diagnostic_options.cc
    basic/file_manager.cc
    basic/gnu_attrs.cc
    basic/line_table.cc
    basic/source_manager.cc
    basic/text_diagnostic_printer.cc
  DEPS bcc::support
)

find_package(Python3 3.6 REQUIRED COMPONENTS Interpreter)
set(unicode_names "${CMAKE_CURRENT_BINARY_DIR}/unicode_names.inc")
add_custom_command(
  OUTPUT "${unicode_names}"
  COMMAND Python3::Interpreter "${PROJECT_SOURCE_DIR}/tools/generate_unicode_names.py" "${unicode_names}"
  DEPENDS "${PROJECT_SOURCE_DIR}/tools/generate_unicode_names.py"
  VERBATIM
)

bcc_cc_library(
  NAME lex
  SRCS
    "${unicode_names}"
    lex/ucn.cc
    lex/conflict_marker.cc
    lex/cursor.cc
    lex/lexer.cc
    lex/literal_support.cc
    lex/numeric_literal.cc
  DEPS bcc::basic
)
target_include_directories(bcc_lex PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

bcc_cc_library(
  NAME pp
  SRCS
    pp/header_search.cc
    pp/identifier_table.cc
    pp/macro_args.cc
    pp/macro_print.cc
    pp/pp_directives.cc
    pp/pp_expressions.cc
    pp/pp_lexer.cc
    pp/pp_macro_expansion.cc
    pp/preprocessor.cc
    pp/scratch_buffer.cc
  DEPS bcc::lex
)

bcc_cc_library(
  NAME ast
  SRCS
    ast/ast_context.cc
    ast/ast_dumper.cc
    ast/decl.cc
    ast/expr.cc
    ast/type.cc
  DEPS bcc::pp
)

bcc_cc_library(
  NAME sema
  SRCS
    sema/const_eval.cc
    sema/decl_spec.cc
    sema/sema.cc
    sema/sema_decl.cc
    sema/sema_atomic.cc
    sema/sema_expr.cc
    sema/sema_init.cc
    sema/sema_stmt.cc
    sema/sema_type.cc
  DEPS bcc::ast
)

bcc_cc_library(
  NAME parse
  SRCS
    parse/parse_decl.cc
    parse/parse_expr.cc
    parse/parse_init.cc
    parse/parse_stmt.cc
    parse/parser.cc
  DEPS bcc::sema
)

# The bcc IR: a self-contained SSA representation printed as valid LLVM IR.
# Independent of the AST libraries (mirrors the llvm/IR <-> clang/AST split).
bcc_cc_library(
  NAME ir
  SRCS
    ir/constant_expr.cc
    ir/folder.cc
    ir/instruction.cc
    ir/ir_context.cc
    ir/ir_printer.cc
    ir/verifier.cc
    ir/user.cc
    ir/value.cc
)

add_subdirectory(codegen)

# Standalone x86-64 assembler (AT&T syntax -> ELF64). Self-contained: it does
# not depend on the C front-end libraries above.
bcc_cc_library(
  NAME as
  SRCS
    as/lexer.cc
    as/register.cc
    as/mccontext.cc
    as/encoder.cc
    as/parser.cc
    as/elf_writer.cc
)

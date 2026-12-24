// bcc-cc1 — a minimal C front-end driver: preprocess, parse, and semantically
// analyze a translation unit, reporting diagnostics.
//
// The compiler's built-in headers (stddef.h, stdarg.h, ...) are always
// searched before the -I directories.

#include <iostream>

#include "bcc/ast/ast_context.hh"
#include "bcc/ast/ast_dumper.hh"
#include "bcc/codegen/codegen_module.hh"
#include "bcc/ir/ir_printer.hh"
#include "bcc/ir/module.hh"
#include "bcc/parse/parser.hh"
#include "bcc/pp/preprocessor.hh"
#include "bcc/sema/sema.hh"
#include "frontend.hh"

namespace {

struct Options : bcc::driver::FrontendOptions {
  bool ast_dump = false;
  bool emit_ir = false;

  void RegisterOptions(CLI::App& app) {
    FrontendOptions::RegisterOptions(app);
    app.add_flag("-ast-dump", ast_dump, "Print the abstract syntax tree");
    app.add_flag("-emit-ir", emit_ir, "Emit LLVM IR");
    app.add_flag("-fsyntax-only", "Check syntax and semantics (default)");
  }
};

void EmitIR(bcc::ASTContext& ctx, bcc::DiagnosticsEngine& diag) {
  bcc::ir::Module module;
  bcc::codegen::CodeGenModule codegen(ctx, diag, module);
  codegen.EmitTranslationUnit();
  if (!diag.HasErrors()) {
    bcc::ir::IRPrinter printer(std::cout);
    printer.Print(module);
  }
}

int ExecuteCompilerInvocation(const Options& opts) {
  bcc::driver::CompilerInstance compiler;
  if (!compiler.Initialize(opts)) return 1;
  auto& diag = compiler.diagnostics;
  auto& sm = compiler.sources;
  bcc::Preprocessor pp(sm, diag, compiler.headers);
  pp.EnterMainFile();

  bcc::ASTContext ctx;
  bcc::Sema sema(pp, ctx);
  bcc::Parser parser(pp, sema);
  parser.ParseTranslationUnit();

  if (opts.ast_dump) {
    bcc::ASTDumper dumper(std::cout, &sm);
    dumper.Dump(ctx.GetTranslationUnit());
  }

  if (opts.emit_ir && !diag.HasErrors()) EmitIR(ctx, diag);
  return diag.HasErrors() ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options opts;
  CLI::App app{"bcc-cc1: C compiler front end"};
  opts.RegisterOptions(app);
  CLI11_PARSE(app, argc, argv);
  return ExecuteCompilerInvocation(opts);
}

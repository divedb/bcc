// bcc-as: a standalone x86-64 AT&T-syntax assembler producing ELF64 objects.
//
//   bcc-as [-o output.o] [input.s]
//
// With no input file (or "-"), reads from stdin; with no -o, writes to
// "a.out".

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include "CLI/CLI.hpp"
#include "bcc/as/elf.hh"
#include "bcc/as/lexer.hh"
#include "bcc/as/mccontext.hh"
#include "bcc/as/parser.hh"

namespace {

struct Options {
  std::string input_path = "-";
  std::string output_path = "a.out";

  void RegisterOptions(CLI::App& app) {
    app.add_option("input", input_path, "Input assembly file (default: stdin)");
    app.add_option("-o", output_path, "Output object file")
        ->capture_default_str();
  }
};

bool ReadInput(const std::string& path, std::string& source) {
  std::ifstream file;
  if (path != "-") {
    file.open(path, std::ios::binary);
    if (!file) {
      std::cerr << "bcc-as: error: cannot open '" << path << "'\n";
      return false;
    }
  }
  std::istream& input = path == "-" ? std::cin : file;
  std::ostringstream buffer;
  buffer << input.rdbuf();
  source = buffer.str();
  return true;
}

int Assemble(const Options& opts) {
  std::string source;
  if (!ReadInput(opts.input_path, source)) return 1;
  const std::string display_name =
      opts.input_path == "-" ? "<stdin>" : opts.input_path;

  bcc::as::Lexer lexer(source);
  bcc::as::MCContext ctx;
  bcc::as::AsmDiag diag(display_name, lexer, std::cerr);
  bcc::as::Parser parser(lexer, ctx, diag);

  parser.Run();
  ctx.RelaxBranches();
  if (diag.has_error()) {
    std::cerr << "bcc-as: " << diag.num_errors()
              << " error(s); no output written\n";
    return 1;
  }

  bcc::as::ElfWriter writer(ctx.sections(), ctx.symtab());
  if (!writer.WriteFile(opts.output_path)) {
    std::cerr << "bcc-as: error: " << writer.error() << "\n";
    return 1;
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options opts;
  CLI::App app{"bcc-as: x86-64 AT&T assembler for ELF64"};
  opts.RegisterOptions(app);
  CLI11_PARSE(app, argc, argv);
  return Assemble(opts);
}

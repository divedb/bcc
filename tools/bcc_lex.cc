#include <iostream>
#include <string>
#include <string_view>

#include "CLI/CLI.hpp"
#include "bcc/basic/diagnostic.hh"
#include "bcc/basic/file_manager.hh"
#include "bcc/basic/source_manager.hh"
#include "bcc/basic/text_diagnostic_printer.hh"
#include "bcc/lex/lexer.hh"

namespace {

std::string EscapeSpelling(std::string_view s) {
  std::string out;
  out.reserve(s.size());

  for (unsigned char c : s) {
    switch (c) {
      case '\\':
        out += "\\\\";
        break;

      case '\'':
        out += "\\'";
        break;

      case '\n':
        out += "\\n";
        break;

      case '\r':
        out += "\\r";
        break;

      case '\t':
        out += "\\t";
        break;

      default:
        if (c < 0x20 || c == 0x7f) {
          // Control characters as \xHH
          const char hex[] = "0123456789abcdef";
          out += "\\x";
          out += hex[c >> 4];
          out += hex[c & 0xf];
        } else {
          out += static_cast<char>(c);
        }
    }
  }

  return out;
}

struct Options {
  std::string input_path = "-";

  void RegisterOptions(CLI::App& app) {
    app.add_option("input", input_path, "Input file (default: stdin)");
  }
};

int DumpTokens(const Options& opts) {
  bcc::FileManager fm;
  bcc::SourceManager sm(fm);

  bcc::TextDiagnosticPrinter printer(std::cerr);
  bcc::DiagnosticsEngine diag(&printer, &sm);

  const auto* entry =
      opts.input_path == "-" ? fm.GetStdin() : fm.GetFile(opts.input_path);
  if (!entry) {
    std::cerr << "bcc-lex: error: cannot open '" << opts.input_path << "'\n";
    return 1;
  }
  auto fid = sm.CreateFileID(*entry);
  bcc::BufferedLexer lexer(sm, fid, &diag);

  for (;;) {
    bcc::Token tok = lexer.NextToken();
    bcc::SourceLocation loc = tok.GetLocation();

    std::cout << bcc::TokenKindName(tok.GetKind()) << " '"
              << EscapeSpelling(tok.GetLexeme()) << '\'';

    if (tok.IsStartOfLine()) std::cout << "\t [StartOfLine]";
    if (tok.HasLeadingSpace()) std::cout << "\t [LeadingSpace]";

    auto sloc = sm.GetSpellingLoc(loc);
    std::cout << "\tLoc=<" << sm.GetFilename(fid) << ':' << sm.GetLine(sloc)
              << ':' << sm.GetColumn(sloc) << ">\n";

    if (tok.GetKind() == bcc::TokenKind::kEOF) break;
  }

  return diag.HasErrors() ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options opts;
  CLI::App app{"bcc-lex: dump C tokens and source locations"};
  opts.RegisterOptions(app);
  CLI11_PARSE(app, argc, argv);
  return DumpTokens(opts);
}

#pragma once

#include <iostream>
#include <string>
#include <vector>

#include "CLI/CLI.hpp"
#include "bcc/basic/diagnostic.hh"
#include "bcc/basic/file_manager.hh"
#include "bcc/basic/source_manager.hh"
#include "bcc/basic/text_diagnostic_printer.hh"
#include "bcc/pp/header_search.hh"

namespace bcc::driver {

struct FrontendOptions {
  std::string input_path = "-";
  std::vector<std::string> include_dirs;

  void RegisterOptions(CLI::App& app) {
    app.allow_non_standard_option_names();
    app.add_option("input", input_path, "Input file (default: stdin)");
    // Consume one directory per -I, leaving the next positional for input.
    app.add_option_function<std::string>(
           "-I",
           [this](const std::string& dir) { include_dirs.push_back(dir); },
           "Add a system include directory")
        ->trigger_on_parse();
  }
};

// Keep the source buffers and diagnostics alive for the whole translation unit.
struct CompilerInstance {
  FileManager files;
  SourceManager sources{files};
  TextDiagnosticPrinter printer{std::cerr};
  DiagnosticsEngine diagnostics{&printer, &sources};
  HeaderSearch headers{files};

  bool Initialize(const FrontendOptions& opts) {
    headers.AddBuiltinSearchPath(BCC_BUILTIN_HEADERS_DIR);
    for (const auto& dir : opts.include_dirs) headers.AddAngledSearchPath(dir);
    const auto* entry = opts.input_path == "-" ? files.GetStdin()
                                               : files.GetFile(opts.input_path);
    if (!entry) {
      diagnostics.Report(diag::err_no_input_file);
      return false;
    }
    sources.SetMainFileID(sources.CreateFileID(*entry));
    return true;
  }
};

}  // namespace bcc::driver

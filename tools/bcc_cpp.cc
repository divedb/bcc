// bcc-cpp: preprocess C source and emit text, macros or dependencies.

#include <algorithm>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bcc/basic/characteristic_kind.hh"
#include "bcc/basic/file_id.hh"
#include "bcc/basic/presumed_loc.hh"
#include "bcc/basic/source_manager.hh"
#include "bcc/lex/token.hh"
#include "bcc/lex/token_kind.hh"
#include "bcc/pp/macro_info.hh"
#include "bcc/pp/macro_print.hh"
#include "bcc/pp/pp_callbacks.hh"
#include "bcc/pp/preprocessor.hh"
#include "frontend.hh"

namespace {

struct Options : bcc::driver::FrontendOptions {
  bool no_line_markers = false;
  bool dump_macros = false;
  bool retain_defines = false;
  bool keep_comments = false;
  enum class Dependencies { None, All, User } dependencies = Dependencies::None;
  std::string dep_target;

  void RegisterOptions(CLI::App& app) {
    FrontendOptions::RegisterOptions(app);
    app.add_flag("-E", "Preprocess input (default)");
    app.add_flag("-P", no_line_markers, "Suppress line markers");
    app.add_flag("-C", keep_comments, "Preserve comments");
    app.add_flag("-dM", dump_macros, "Print all active macro definitions");
    app.add_flag("-dD", retain_defines, "Keep macro definitions in the output");
    app.add_flag_callback(
           "--dependencies", [this] { dependencies = Dependencies::All; },
           "-M: emit Makefile dependencies")
        ->trigger_on_parse();
    app.add_flag_callback(
           "-MM", [this] { dependencies = Dependencies::User; },
           "Emit dependencies excluding system headers")
        ->trigger_on_parse();
    app.add_option("-MT", dep_target, "Set the Makefile target")->take_last();
  }
};

// CLI11 disallows -M alongside -MM and -MT, and expects joined values
// of multi-character options to use '='. Preserve the compiler spellings.
std::vector<std::string> NormalizeArgs(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  for (std::size_t i = 0; i < args.size(); ++i) {
    auto& arg = args[i];
    if (arg == "--") break;
    if (arg == "-MT" || arg == "-I") {
      ++i;
    } else if (arg == "-M") {
      arg = "--dependencies";
    } else if (arg.starts_with("-MT")) {
      arg.insert(3, "=");
    }
  }
  // CLI11 consumes vector arguments from the back.
  std::reverse(args.begin(), args.end());
  return args;
}

// Removes backslash-newline line splices from a raw lexeme so the emitted text
// is the token's logical spelling.
std::string CleanLexeme(std::string_view raw) {
  if (raw.find('\\') == std::string_view::npos) return std::string(raw);
  std::string out;
  out.reserve(raw.size());
  for (std::size_t i = 0; i < raw.size();) {
    if (raw[i] == '\\' && i + 1 < raw.size()) {
      std::size_t j = i + 1;
      while (j < raw.size() && (raw[j] == ' ' || raw[j] == '\t')) ++j;
      if (j < raw.size() && (raw[j] == '\n' || raw[j] == '\r')) {
        char nl = raw[j];
        i = j + 1;
        if (nl == '\r' && i < raw.size() && raw[i] == '\n') ++i;
        continue;
      }
    }
    out += raw[i++];
  }
  return out;
}

// Builds the default dependency target for \p input: its basename with the
// extension replaced by ".o".
std::string DefaultTarget(std::string_view input) {
  std::string_view base = input;
  if (std::string_view::size_type slash = base.find_last_of('/');
      slash != std::string_view::npos) {
    base = base.substr(slash + 1);
  }
  std::string out(base);
  if (std::string_view::size_type dot = out.find_last_of('.');
      dot != std::string::npos) {
    out.resize(dot);
  }
  out += ".o";
  return out;
}

// A recorded #define for -dD, anchored at its definition's presumed location so
// it can be interleaved with the preprocessed output.
struct RecordedDefine {
  std::string text;
  std::string file;
  unsigned line;
};

// Records every #define as a formatted line. Installed as the preprocessor's
// single PPCallbacks when -dD is active; the TextPrinter drains the records.
class DefineRecorder : public bcc::PPCallbacks {
 public:
  DefineRecorder(bcc::SourceManager& sm, std::vector<RecordedDefine>& out)
      : sm_(sm), out_(out) {}

  void MacroDefined(const bcc::IdentifierInfo* name,
                    const bcc::MacroInfo* macro) override {
    bcc::PresumedLoc pl = sm_.GetPresumedLoc(macro->GetDefinitionLoc());
    out_.push_back(
        {bcc::FormatMacroDefine(*name, *macro),
         std::string(pl.IsValid() ? pl.filename : std::string_view{}),
         pl.IsValid() ? pl.line : 0u});
  }

 private:
  bcc::SourceManager& sm_;
  std::vector<RecordedDefine>& out_;
};

// Collects resolved header paths for -M / -MM dependency output.
class DepCollector : public bcc::PPCallbacks {
 public:
  explicit DepCollector(bool user_only) : user_only_(user_only) {}

  void InclusionDirective(bcc::SourceLocation, std::string_view, bool,
                          const bcc::FileEntry* file,
                          bcc::CharacteristicKind file_type) override {
    if (file == nullptr) return;
    // -MM omits system headers.
    if (user_only_ && bcc::IsSystemHeader(file_type)) return;
    std::string path = file->GetName();
    if (seen_.insert(path).second) deps_.push_back(std::move(path));
  }

  std::vector<std::string> deps_;

 private:
  bool user_only_;
  std::set<std::string> seen_;
};

// Extracts /* ... */ and // ... comment text from buf[a, b).
std::vector<std::string> ExtractComments(std::string_view buf, std::size_t a,
                                         std::size_t b) {
  std::vector<std::string> out;
  std::size_t i = a;
  while (i + 1 < b) {
    if (buf[i] != '/') {
      ++i;
      continue;
    }
    if (buf[i + 1] == '/') {
      std::size_t e = i + 2;
      while (e < b && buf[e] != '\n') ++e;
      out.emplace_back(buf.substr(i, e - i));
      i = e;
    } else if (buf[i + 1] == '*') {
      std::size_t e = i + 2;
      while (e < b && !(buf[e - 1] == '*' && buf[e] == '/')) ++e;
      if (e < b) ++e;  // include the closing '/'
      out.emplace_back(buf.substr(i, e - i));
      i = e;
    } else {
      ++i;
    }
  }
  return out;
}

/// Reconstructs -E text from the preprocessed token stream. -P suppresses line
/// markers; -C re-emits comments found in source gaps; -dD interleaves recorded
/// #define directives at their definition location.
class TextPrinter {
 public:
  TextPrinter(bcc::SourceManager& sm, std::ostream& os, bool no_markers,
              bool keep_comments, std::vector<RecordedDefine>* defines)
      : sm_(sm),
        os_(os),
        no_markers_(no_markers),
        keep_comments_(keep_comments),
        defines_(defines) {}

  void Emit(const bcc::Token& tok) {
    bcc::PresumedLoc p =
        sm_.GetPresumedLoc(sm_.GetExpansionLoc(tok.GetLocation()));
    unsigned line = p.IsValid() ? p.line : line_;
    std::string file = p.IsValid() ? std::string(p.filename) : file_;

    bool file_changed = (file != file_);

    if (keep_comments_) EmitCommentsBefore(tok);

    if (first_ || file_changed) {
      if (!first_) os_ << '\n';
      if (!no_markers_) LineMarker(line, file);
    } else if (line > line_) {
      if (no_markers_ || line - line_ <= 8) {
        for (unsigned i = line_; i < line; ++i) os_ << '\n';
      } else {
        os_ << '\n';
        LineMarker(line, file);
      }
    } else if (line < line_) {
      os_ << '\n';
      if (!no_markers_) LineMarker(line, file);
    } else if (tok.HasLeadingSpace()) {
      os_ << ' ';
    }

    if (file_changed && !first_) FlushDefinesForFile(file_);
    FlushDefinesUpTo(file, line);

    os_ << CleanLexeme(tok.GetLexeme());
    line_ = line;
    file_ = file;
    first_ = false;
  }

  void Finish() {
    if (!first_) os_ << '\n';
    FlushAllRemaining();
  }

 private:
  void LineMarker(unsigned line, std::string_view file) {
    os_ << "# " << line << " \"" << file << "\"\n";
    line_ = line;
    file_ = std::string(file);
  }

  // -C: emit any comments in the source gap preceding this token. Only genuine
  // file tokens are scanned (macro/scratch tokens have no source comments).
  void EmitCommentsBefore(const bcc::Token& tok) {
    bcc::SourceLocation loc = tok.GetLocation();
    if (sm_.GetSpellingLoc(loc) != sm_.GetExpansionLoc(loc)) return;
    auto [fid, off] = sm_.GetDecomposedSpellingLoc(loc);
    if (!fid.IsValid()) return;
    std::string_view buf = sm_.GetBufferData(fid);
    if (last_comment_fid_ == fid && off >= last_comment_end_ &&
        off <= buf.size()) {
      for (auto& c : ExtractComments(buf, last_comment_end_, off)) {
        os_ << c << '\n';
      }
    }
    last_comment_fid_ = fid;
    last_comment_end_ = off + tok.GetLexeme().size();
  }

  void EnsureEmittedSize() {
    if (defines_ && define_emitted_.size() < defines_->size()) {
      define_emitted_.resize(defines_->size(), 0);
    }
  }

  void FlushDefinesUpTo(const std::string& file, unsigned line) {
    if (!defines_) return;
    EnsureEmittedSize();
    for (std::size_t i = 0; i < defines_->size(); ++i) {
      if (!define_emitted_[i] && (*defines_)[i].file == file &&
          (*defines_)[i].line <= line) {
        os_ << (*defines_)[i].text << '\n';
        define_emitted_[i] = 1;
      }
    }
  }

  void FlushDefinesForFile(const std::string& file) {
    if (!defines_) return;
    EnsureEmittedSize();
    for (std::size_t i = 0; i < defines_->size(); ++i) {
      if (!define_emitted_[i] && (*defines_)[i].file == file) {
        os_ << (*defines_)[i].text << '\n';
        define_emitted_[i] = 1;
      }
    }
  }

  void FlushAllRemaining() {
    if (!defines_) return;
    EnsureEmittedSize();
    for (std::size_t i = 0; i < defines_->size(); ++i) {
      if (!define_emitted_[i]) {
        os_ << (*defines_)[i].text << '\n';
        define_emitted_[i] = 1;
      }
    }
  }

  bcc::SourceManager& sm_;
  std::ostream& os_;
  unsigned line_ = 0;
  std::string file_;
  bool first_ = true;
  bool no_markers_;
  bool keep_comments_;

  // -dD recorded defines and which have been emitted.
  std::vector<RecordedDefine>* defines_ = nullptr;
  std::vector<char> define_emitted_;

  // -C per-file source scan cursor.
  bcc::FileID last_comment_fid_;
  std::size_t last_comment_end_ = 0;
};

void Drain(bcc::Preprocessor& pp) {
  while (pp.Lex().GetKind() != bcc::TokenKind::kEOF) {
  }
}

void DumpMacros(bcc::Preprocessor& pp) {
  Drain(pp);
  std::vector<std::pair<std::string, std::string>> defs;
  pp.ForEachDefinedMacro(
      [&](const bcc::IdentifierInfo* name, const bcc::MacroInfo* macro) {
        defs.emplace_back(std::string(name->GetName()),
                          bcc::FormatMacroDefine(*name, *macro));
      });
  std::sort(defs.begin(), defs.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  for (const auto& [_, text] : defs) std::cout << text << '\n';
}

void PrintDependencies(bcc::Preprocessor& pp, const Options& opts) {
  auto collector = std::make_unique<DepCollector>(opts.dependencies ==
                                                  Options::Dependencies::User);
  DepCollector* deps = collector.get();
  pp.SetPPCallbacks(std::move(collector));
  Drain(pp);

  std::string target = opts.dep_target;
  if (target.empty())
    target = opts.input_path == "-" ? "a.o" : DefaultTarget(opts.input_path);
  std::cout << target << ':';
  if (opts.input_path != "-") std::cout << ' ' << opts.input_path;
  for (const auto& path : deps->deps_) std::cout << ' ' << path;
  std::cout << '\n';
}

void PrintPreprocessedInput(bcc::Preprocessor& pp, const Options& opts) {
  auto& sm = pp.GetSourceManager();
  // Default -E (with optional -P / -C / -dD). The -dD recorder is installed
  // before Lexing so #define events are captured for interleaving.
  std::vector<RecordedDefine> recorded_defines;
  if (opts.retain_defines) {
    pp.SetPPCallbacks(std::make_unique<DefineRecorder>(sm, recorded_defines));
  }

  TextPrinter out(sm, std::cout, opts.no_line_markers, opts.keep_comments,
                  opts.retain_defines ? &recorded_defines : nullptr);
  for (;;) {
    bcc::Token tok = pp.Lex();
    if (tok.GetKind() == bcc::TokenKind::kEOF) break;
    out.Emit(tok);
  }
  out.Finish();
}

int Preprocess(const Options& opts) {
  bcc::driver::CompilerInstance compiler;
  if (!compiler.Initialize(opts)) return 1;

  bcc::Preprocessor pp(compiler.sources, compiler.diagnostics,
                       compiler.headers);
  pp.EnterMainFile();
  if (opts.dump_macros) {
    DumpMacros(pp);
  } else if (opts.dependencies != Options::Dependencies::None) {
    PrintDependencies(pp, opts);
  } else {
    PrintPreprocessedInput(pp, opts);
  }
  return compiler.diagnostics.HasErrors() ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  Options opts;
  CLI::App app{"bcc-cpp: C preprocessor", argv[0]};
  opts.RegisterOptions(app);
  CLI11_PARSE(app, NormalizeArgs(argc, argv));
  return Preprocess(opts);
}

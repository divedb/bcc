#include "bcc/pp/pp_lexer.hh"

#include "bcc/common/string_util.hh"

namespace bcc {

PPLexer::PPLexer(SourceManager& sm, FileID fid, DiagnosticsEngine* diag)
    : lexer_(sm, fid, diag), fid_(fid) {}

Token PPLexer::MakeEodToken(const Token& trivia) noexcept {
  // A zero-length marker at the terminating newline (or EOF). Its flags are
  // irrelevant to end-of-directive handling, so they are left cleared.
  auto loc = trivia.GetLocation();
  auto raw = trivia.GetLexeme();
  // A newline token can start with one or more escaped newlines.
  if (trivia.NeedsCleaning()) {
    const char* end = raw.data() + raw.size();
    while (auto length = LineSpliceLength(raw.data(), end)) {
      raw.remove_prefix(length);
    }
    auto skipped = static_cast<uint32_t>(trivia.GetLexeme().size() - raw.size());
    loc = SourceLocation(loc.GetOffset() + skipped);
  }
  return Token{loc, TokenKind::kEod, raw.data(), 0u};
}

Token PPLexer::Lex() {
  for (;;) {
    Token token = lexer_.NextToken();

    switch (token.GetKind()) {
      case TokenKind::kWhitespace:
      case TokenKind::kComment:
        // Trivia: drop it. The following token already carries the resulting
        // kLeadingSpace flag from the underlying lexer.
        continue;

      case TokenKind::kNewLine:
        if (parsing_preprocessor_directive_) {
          parsing_preprocessor_directive_ = false;

          return MakeEodToken(token);
        }

        continue;  // Trivia outside a directive.

      case TokenKind::kEOF:
        if (parsing_preprocessor_directive_) {
          // A directive with no terminating newline (end of file). Synthesize
          // the end-of-directive marker; the next Lex() returns the EOF token,
          // which the underlying lexer produces idempotently.
          parsing_preprocessor_directive_ = false;

          return MakeEodToken(token);
        }

        return token;

      default:
        return token;
    }
  }
}

Token PPLexer::LexIncludeFilename() {
  for (;;) {
    Token token = lexer_.LexHeaderName();

    switch (token.GetKind()) {
      case TokenKind::kWhitespace:
      case TokenKind::kComment:
        continue;

      case TokenKind::kNewLine:
      case TokenKind::kEOF:
        if (parsing_preprocessor_directive_) {
          parsing_preprocessor_directive_ = false;
          return MakeEodToken(token);
        }
        return token;

      default:
        return token;
    }
  }
}

}  // namespace bcc

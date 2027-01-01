#include "bcc/lex/lexer.hh"

#include <array>
#include <cassert>
#include <cctype>

#include "bcc/basic/diagnostic.hh"
#include "bcc/basic/diagnostic_ids.hh"
#include "bcc/basic/source_manager.hh"
#include "bcc/common/string_util.hh"
#include "bcc/lex/identifier_util.hh"
#include "bcc/lex/ucn.hh"

namespace bcc {

namespace {

constexpr bool IsEncodingPrefix(uint32_t ch) noexcept {
  return ch == 'u' || ch == 'U' || ch == 'L';
}

constexpr bool IsLiteralDelimiter(uint32_t ch) noexcept {
  return ch == '\'' || ch == '"';
}

constexpr bool IsExponentIntroducer(uint32_t ch) noexcept {
  return ch == 'e' || ch == 'E' || ch == 'p' || ch == 'P';
}

struct TokenSpelling {
  std::string_view spelling;
  TokenKind kind;
};

// First match wins. Keep alternative spellings ahead of their prefixes.
constexpr TokenSpelling kPunctuators[] = {
    // C17 6.4.6 digraphs share token kinds but retain their source spelling.
    {"%:%:", TokenKind::kHashHash},
    {"%:", TokenKind::kHash},
    {"<:", TokenKind::kLSquare},
    {":>", TokenKind::kRSquare},
    {"<%", TokenKind::kLBrace},
    {"%>", TokenKind::kRBrace},

#define PUNCTUATOR(id, spelling, name) {spelling, TokenKind::id},
#include "bcc/lex/token_kinds.def"
};

// Group spellings by first byte, preserving maximal-munch order within
// each group. offsets[b] and offsets[b + 1] bound the group for byte b.
struct PunctuatorTable {
  std::array<size_t, 257> offsets{};
  std::array<TokenSpelling, std::size(kPunctuators)> entries{};

  constexpr PunctuatorTable() {
    for (const auto& p : kPunctuators)
      ++offsets[static_cast<unsigned char>(p.spelling.front()) + 1];
    for (size_t i = 1; i < offsets.size(); ++i) offsets[i] += offsets[i - 1];

    auto next = offsets;
    for (const auto& p : kPunctuators)
      entries[next[static_cast<unsigned char>(p.spelling.front())]++] = p;
  }
};

constexpr PunctuatorTable kPunctuatorTable;

bool TryConsume(Cursor& cursor, std::string_view spelling) noexcept {
  Cursor candidate = cursor;
  for (unsigned char expected : spelling) {
    if (candidate.Next().codepoint != expected) return false;
  }
  cursor = candidate;
  return true;
}

// Literal introducers, checked exhaustively: every character of a table entry
// must match for it to apply. u8' is deliberately absent — it is not a valid
// prefix, so u8 is lexed as an identifier.
constexpr TokenSpelling kLiteralPrefixes[] = {
    {"u8\"", TokenKind::kUtf8StringLiteral},
    {"u'", TokenKind::kUtf16CharConstant},
    {"u\"", TokenKind::kUtf16StringLiteral},
    {"U'", TokenKind::kUtf32CharConstant},
    {"U\"", TokenKind::kUtf32StringLiteral},
    {"L'", TokenKind::kWideCharConstant},
    {"L\"", TokenKind::kWideStringLiteral},
    {"'", TokenKind::kCharConstant},
    {"\"", TokenKind::kStringLiteral},
};

// Keep ASCII punctuation escapes distinct from literal GNU '$' in identifiers.
constexpr bool IsForbiddenUCNCodepoint(uint32_t cp) noexcept {
  return cp < 0xA0 || (cp >= 0xD800 && cp <= 0xDFFF);
}

bool StartsNamedEscape(Cursor scan) noexcept {
  return scan.Next().codepoint == 'N' && scan.Next().codepoint == '{';
}

}  // namespace

Lexer::Lexer(SourceManager& sm, FileID fid, DiagnosticsEngine* diag)
    : sm_(sm), fid_(fid), diag_(diag), cursor_(sm.GetBufferData(fid)) {}

Token Lexer::NextToken() { return Lex(false); }

Token Lexer::LexHeaderName() { return Lex(true); }

Token Lexer::Lex(bool recognize_header_name) {
  while (true) {
    if (!conflict_skips_.empty() && ApplyConflictSkips()) continue;
    if ((token_flags_ & TokenFlag::kStartOfLine) != TokenFlag::kNone &&
        TryConflictMarker()) {
      continue;
    }

    Cursor lookahead = cursor_;
    DecodedChar ch = lookahead.Next();
    // A NUL separates tokens even when preceded by a line splice.
    if (ch.codepoint == 0) {
      token_flags_ |= TokenFlag::kLeadingSpace;
      cursor_ = lookahead;
      continue;
    }

    Token token;
    if (ch.codepoint == '\\') {
      auto ucn = DecodeUCN(lookahead);
      if (ucn && *ucn > 0x10FFFF) {
        if (diag_) diag_->Report(CurrentTokenLoc(), diag::err_ucn_invalid);
        cursor_ = lookahead;
        continue;
      }
      token = LexBackslash(lookahead, ucn);
    } else {
      token = LexToken(lookahead, ch, recognize_header_name);
    }
    UpdateLexerState(token.GetKind());
    return token;
  }
}

void Lexer::UpdateLexerState(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::kWhitespace:
    case TokenKind::kComment:
      // Trivia passes the pending state through: start-of-line persists
      // until a real token consumes it, and an injected kLeadingEmptyMacro
      // survives the trivia to land on the following token.
      token_flags_ &= TokenFlag::kStartOfLine | TokenFlag::kLeadingEmptyMacro;
      token_flags_ |= TokenFlag::kLeadingSpace;
      break;
    case TokenKind::kNewLine:
      token_flags_ = TokenFlag::kStartOfLine |
                     (token_flags_ & TokenFlag::kLeadingEmptyMacro);
      break;
    default:
      token_flags_ = TokenFlag::kNone;
      break;
  }
}

Token Lexer::LexHeaderNameBody(Cursor after_open, char close) {
  // Scan on a copy so an unterminated name can fall back to the ordinary token
  // beginning at the opening delimiter. Cursor::Next applies translation-phase
  // line splicing and propagates kNeedsCleaning through FinalizeToken.
  Cursor scan = after_open;

  while (!scan.AtEnd()) {
    DecodedChar ch = scan.Next();

    if (ch.IsEOF() || IsNewLine(ch.codepoint)) break;

    if (ch.codepoint == static_cast<uint32_t>(close)) {
      return FinalizeToken(TokenKind::kHeaderName, scan);
    }
  }

  if (close == '>') return LexPunctuator(after_open, '<');

  return LexDelimitedLiteral(after_open, TokenKind::kStringLiteral, '"');
}

// 6.4.8 Preprocessing numbers
// Syntax
// pp-number:
//   | digit
//   | "." digit
//   | pp-number identifier-nondigit
//   | pp-number "e" sign
//   | pp-number "E" sign
//   | pp-number "p" sign
//   | pp-number "P" sign
//   | pp-number "."
//
// Precondition: The first character of the pp-number has already been consumed
//               and is either a digit or a '.' followed by a digit.
Token Lexer::LexNumericConstant(Cursor cursor) {
  while (!cursor.AtEnd()) {
    Cursor candidate = cursor;
    DecodedChar ch = candidate.Next();

    if (!ch.IsValid()) break;

    const uint32_t cp = ch.codepoint;

    if (IsExponentIntroducer(cp)) {
      Cursor sign_cursor = candidate;
      DecodedChar sign = sign_cursor.Next();

      if (sign.IsValid() && IsSign(sign.codepoint)) {
        cursor = sign_cursor;
        continue;
      }
    }

    if (cp == '\\') {
      // A UCN remains part of the pp-number even in an invalid suffix.
      if (DecodeUCN(candidate)) {
        cursor = candidate;
        continue;
      }

      break;
    }

    if (cp == '.' || IsIdentifierContinue(cp)) {
      cursor = candidate;
      continue;
    }

    break;
  }

  return FinalizeToken(TokenKind::kNumericConstant, cursor);
}

Token Lexer::LexPPNumberOrPeriod(Cursor cursor, uint32_t lead) {
  if (IsDigit(lead)) return LexNumericConstant(cursor);

  assert(lead == '.' &&
         "LexPPNumberOrPeriod should only be called for '.' or digit "
         "leads");

  Cursor candidate = cursor;
  DecodedChar ch = candidate.Next();

  if (ch.IsValid() && IsDigit(ch.codepoint)) {
    return LexNumericConstant(candidate);
  }

  return LexPunctuator(cursor, lead);
}

Token Lexer::LexPunctuator(Cursor cursor, uint32_t lead) {
  assert(lead < 256);
  const auto& offsets = kPunctuatorTable.offsets;

  for (size_t i = offsets[lead]; i < offsets[lead + 1]; ++i) {
    const auto& punc = kPunctuatorTable.entries[i];

    if (TryConsume(cursor, punc.spelling.substr(1))) {
      return FinalizeToken(punc.kind, cursor);
    }
  }

  return FinalizeToken(TokenKind::kUnknown, cursor);
}

// identifier:
//   | identifier-nondigit
//   | identifier identifier-nondigit
//   | identifier digit
//
// identifier-nondigit:
//   ｜ nondigit
//   ｜ universal-character-name
//   ｜ other implementation-defined characters
//
// Precondition: The first character of the identifier has already been
//               consumed. `has_ucn` records whether that first character
//               came from a universal character name.
Token Lexer::LexIdentifier(Cursor cursor, bool has_ucn) {
  while (true) {
    Cursor candidate = cursor;
    DecodedChar ch = candidate.Next();

    if (!ch.IsValid()) break;

    if (ch.codepoint == '\\') {
      auto ucn = DecodeUCN(candidate);

      if (!ucn || *ucn > 0x10FFFF || IsForbiddenUCNCodepoint(*ucn)) break;

      // Diagnose a disallowed non-ASCII continuation without splitting the
      // identifier. This preserves its spelling during error recovery.
      if (!IsIdentifierContinue(*ucn) && diag_) {
        auto offset = static_cast<uint32_t>(cursor.Current() - cursor.Begin());
        diag_->Report(sm_.GetLocForOffset(fid_, offset),
                      diag::err_invalid_ucn_continuation);
      }

      has_ucn = true;
    } else if (!IsIdentifierContinue(ch.codepoint)) {
      break;
    }

    cursor = candidate;
  }

  if (has_ucn) token_flags_ |= TokenFlag::kHasUCN;

  return FinalizeToken(TokenKind::kIdentifier, cursor);
}

// precondition: cursor is positioned after the opening delimiter (either ' or
//               ").
//
// Scans forward to find the matching closing delimiter, treating backslash as
// an escape that skips one character. Returns the token with `kind` on success.
// Returns kUnknown for unterminated literals (unescaped newline or EOF).
Token Lexer::LexDelimitedLiteral(Cursor cursor, TokenKind kind,
                                 char delimiter) {
  while (true) {
    Cursor candidate = cursor;
    DecodedChar ch = candidate.Next();

    if (ch.codepoint == static_cast<uint32_t>(delimiter)) {
      return FinalizeToken(kind, candidate);
    }

    // A newline ends the literal unterminated and is not committed; a
    // trailing line splice at EOF is part of its extent. Invalid UTF-8 is
    // kept as literal text.
    if (ch.IsEOF()) {
      cursor = candidate;
      break;
    }

    if (IsNewLine(ch.codepoint)) break;

    if (ch.codepoint == '\\') {
      // The escape consumes one more character; nothing follows EOF.
      (void)candidate.Next();
    }

    cursor = candidate;
  }

  // Unterminated literal, ended by a newline or EOF.
  if (diag_) {
    diag_->Report(CurrentTokenLoc(),
                  delimiter == '\'' ? diag::err_unterminated_char_constant
                                    : diag::err_unterminated_string_literal);
  }

  return FinalizeToken(TokenKind::kUnknown, cursor);
}

Token Lexer::LexDelimitedLiteralOrIdentifier(Cursor cursor, uint32_t lead) {
  for (const TokenSpelling& entry : kLiteralPrefixes) {
    if (lead != static_cast<unsigned char>(entry.spelling[0])) continue;

    if (TryConsume(cursor, entry.spelling.substr(1))) {
      return LexDelimitedLiteral(cursor, entry.kind, entry.spelling.back());
    }
  }

  return LexIdentifier(cursor);
}

Token Lexer::LexMultiLineComment(Cursor cursor) {
  bool seen_asterisk = false;

  while (!cursor.AtEnd()) {
    DecodedChar ch = cursor.Next();

    if (ch.IsEOF()) break;

    const uint32_t cp = ch.codepoint;

    if (seen_asterisk && cp == '/') {
      return FinalizeToken(TokenKind::kComment, cursor);
    }

    seen_asterisk = (cp == '*');
  }

  // Keep the unterminated text as trivia after reporting the error.
  if (diag_) {
    diag_->Report(CurrentTokenLoc(), diag::err_unterminated_block_comment);
  }

  return FinalizeToken(TokenKind::kComment, cursor);
}

Token Lexer::LexSingleLineComment(Cursor cursor) {
  while (true) {
    Cursor candidate = cursor;
    DecodedChar ch = candidate.Next();

    // The newline ends the comment but is not part of it; a trailing line
    // splice at EOF is. Invalid UTF-8 is treated as comment text.
    if (ch.IsEOF()) {
      cursor = candidate;
      break;
    }

    if (IsNewLine(ch.codepoint)) break;

    cursor = candidate;
  }

  return FinalizeToken(TokenKind::kComment, cursor);
}

// precondition: The first character of the token has already been consumed
//               and is a '/'.
Token Lexer::LexCommentOrSlash(Cursor cursor) {
  Cursor candidate = cursor;
  DecodedChar ch = candidate.Next();

  // If the next character is not '/' or '*', this is not a comment. Delegate
  // to LexPunctuator to check for multi-character punctuators such as "/=".
  if (!ch.IsValid() || (ch.codepoint != '/' && ch.codepoint != '*')) {
    return LexPunctuator(cursor, '/');
  }

  if (ch.codepoint == '/') return LexSingleLineComment(candidate);

  return LexMultiLineComment(candidate);
}

Token Lexer::LexNewLine(Cursor cursor, uint32_t lead) {
  // Handle \r\n as a single newline token. Peek on a copy so a line splice
  // between the two bytes still folds, as translation phases require.
  if (lead == '\r') {
    Cursor next = cursor;

    if (next.Next().codepoint == '\n') cursor = next;
  }

  return FinalizeToken(TokenKind::kNewLine, cursor);
}

// Precondition: The first character of the token has already been consumed
//               and is a whitespace character.
Token Lexer::LexWhiteSpace(Cursor cursor) {
  while (true) {
    Cursor candidate = cursor;
    DecodedChar ch = candidate.Next();

    if (!ch.IsValid() || !IsWhitespace(ch.codepoint)) break;

    cursor = candidate;
  }

  return FinalizeToken(TokenKind::kWhitespace, cursor);
}

SourceLocation Lexer::CurrentTokenLoc() const noexcept {
  uint32_t offset = static_cast<uint32_t>(cursor_.Current() - cursor_.Begin());

  return sm_.GetLocForOffset(fid_, offset);
}

Token Lexer::EOFToken() noexcept {
  uint32_t local_offset =
      static_cast<uint32_t>(cursor_.End() - cursor_.Begin());

  return Token{sm_.GetLocForOffset(fid_, local_offset), TokenKind::kEOF,
               cursor_.End(), 0u, token_flags_};
}

Token Lexer::FinalizeToken(TokenKind kind, Cursor cursor) noexcept {
  const char* start = cursor_.Current();
  const char* end = cursor.Current();
  uint32_t length = static_cast<uint32_t>(end - start);
  uint32_t local_offset = static_cast<uint32_t>(start - cursor_.Begin());
  SourceLocation loc = sm_.GetLocForOffset(fid_, local_offset);
  if (length > 1 && ContainsLineSplice(start, end)) [[unlikely]] {
    token_flags_ |= TokenFlag::kNeedsCleaning;
  }

  cursor_ = cursor;
  return Token{loc, kind, start, length, token_flags_};
}

Token Lexer::LexBackslash(Cursor cursor, std::optional<uint32_t> ucn) {
  if (!ucn) {
    // Keep GAS macro parameters such as \name, but never interpret a
    // malformed \u, \U or \N{...} escape as an assembly identifier.
    const bool named = StartsNamedEscape(cursor);
    if (!cursor.AtEnd() && !named) {
      unsigned char first = *cursor.Current();

      if ((std::isalpha(first) && first != 'u' && first != 'U') ||
          first == '_' || first & 0x80) {
        return LexIdentifier(cursor);
      }
    }

    // Otherwise the stray backslash is a kUnknown token on its own.
    if (diag_) {
      diag_->Report(CurrentTokenLoc(), named ? diag::err_invalid_named_ucn
                                             : diag::err_malformed_ucn);
    }

    return FinalizeToken(TokenKind::kUnknown, cursor);
  }

  if (IsForbiddenUCNCodepoint(*ucn)) {
    if (diag_) {
      diag_->Report(CurrentTokenLoc(), diag::err_forbidden_ucn_codepoint);
    }

    return FinalizeToken(TokenKind::kUnknown, cursor);
  }

  if (!IsIdentifierStart(*ucn)) {
    if (diag_) {
      diag_->Report(CurrentTokenLoc(), diag::err_invalid_ucn_in_identifier);
    }

    return FinalizeToken(TokenKind::kUnknown, cursor);
  }

  return LexIdentifier(cursor, /*has_ucn=*/true);
}

Token Lexer::LexToken(Cursor lookahead, DecodedChar ch,
                      bool recognize_header_name) {
  if (ch.IsEOF()) return EOFToken();

  // Invalid UTF-8 sequences are single-character tokens of kind kUnknown.
  // Next() has already advanced one byte past the bad lead byte.
  if (ch.IsInvalidUTF8()) {
    if (diag_) diag_->Report(CurrentTokenLoc(), diag::err_invalid_utf8);

    return FinalizeToken(TokenKind::kUnknown, lookahead);
  }

  const uint32_t cp = ch.codepoint;

  if (IsWhitespace(cp)) return LexWhiteSpace(lookahead);
  if (IsNewLine(cp)) return LexNewLine(lookahead, cp);
  if (cp == '/') return LexCommentOrSlash(lookahead);

  if (recognize_header_name) {
    if (cp == '<') return LexHeaderNameBody(lookahead, '>');
    if (cp == '"') return LexHeaderNameBody(lookahead, '"');
  }

  // Handle literals and potentially ambiguous literal-prefix characters
  // (u, U, L) that may also begin identifiers.
  if (IsLiteralDelimiter(cp) || IsEncodingPrefix(cp)) {
    return LexDelimitedLiteralOrIdentifier(lookahead, cp);
  }

  if (IsDigit(cp) || cp == '.') return LexPPNumberOrPeriod(lookahead, cp);

  if (IsIdentifierStart(cp)) return LexIdentifier(lookahead);
  if (cp < 256) return LexPunctuator(lookahead, cp);

  return FinalizeToken(TokenKind::kUnknown, lookahead);
}

}  // namespace bcc

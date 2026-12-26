#pragma once

#include <cstdint>
#include <vector>

#include "bcc/basic/file_id.hh"
#include "bcc/lex/cursor.hh"
#include "bcc/lex/token.hh"

namespace bcc {

class DiagnosticsEngine;
class SourceManager;

/// \brief Lexes raw preprocessing tokens from a single source buffer.
///
/// Lexer is the bottom layer of the token pipeline: it scans the
/// buffer owned by the SourceManager and produces every token in source
/// order, including trivia (whitespace, comments, newlines) that consumers
/// further up the stack — PPLexer, tools, tests — filter or keep as needed.
///
/// It knows nothing about the preprocessor: identifiers are produced
/// unresolved (PtrTag::kLexeme) and keyword promotion is left to
/// Preprocessor::ResolveIdentifier. This keeps the lexer reusable for
/// re-lexing pasted macro text, standalone dumping (bcc-lex), and tests.
///
/// Look-ahead follows a copy/commit discipline: every Lex* scanner works on
/// a copied Cursor and the new position is committed to cursor_ only by
/// FinalizeToken, so backtracking is just "don't call FinalizeToken".
class Lexer {
 public:
  /// \brief Constructs a Lexer for the given file.
  ///
  /// \param sm    The source manager that owns the file being lexed.
  /// \param fid   The FileID of the file to lex.
  /// \param diag  Optional diagnostics engine. When non-null, the lexer emits
  ///              structured diagnostics for malformed input instead of
  ///              silently returning kUnknown tokens.
  explicit Lexer(SourceManager& sm, FileID fid,
                         DiagnosticsEngine* diag = nullptr);

  Lexer(const Lexer&) = delete;
  Lexer& operator=(const Lexer&) = delete;
  Lexer(Lexer&&) = delete;
  Lexer& operator=(Lexer&&) = delete;

  /// \brief Returns the next preprocessing token from the input stream.
  ///
  /// Advances internal lexer state and returns tokens in source order until
  /// TokenKind::kEOF is reached. The returned token preserves its original
  /// source spelling, including any whitespace, comments, or escaped newlines
  /// that belong to that token.
  Token NextToken();

  /// \brief Sets the leading-space flag that will be applied to the next token.
  void SetHasLeadingSpace(bool v) noexcept {
    token_flags_ = v ? token_flags_ | TokenFlag::kLeadingSpace
                     : token_flags_ & ~TokenFlag::kLeadingSpace;
  }

  /// \brief Marks the next token as following a macro invocation that
  ///        expanded to nothing (Clang's TokenFlags::LeadingEmptyMacro).
  void SetLeadingEmptyMacroForNext() noexcept {
    token_flags_ |= TokenFlag::kLeadingEmptyMacro;
  }

 private:
  friend class PPLexer;

  /// \brief Returns the next token, recognizing an opening '<' or '"' as the
  ///        start of a header name. This contextual entry point is restricted
  ///        to PPLexer.
  Token LexHeaderName();

  Token Lex(bool recognize_header_name);

  /// \brief Re-seeds the spacing bits of token_flags_ for the next token
  ///        from the kind of the token just produced.
  void UpdateLexerState(TokenKind kind) noexcept;

  /// \brief Dispatches on the first character and delegates to the scanners
  ///        below. The scanners are deliberately not noexcept: they may
  ///        report diagnostics, which is not a noexcept operation.
  /// @{
  Token LexToken(bool recognize_header_name);
  Token LexHeaderNameBody(Cursor cursor, char close);
  Token LexNumericConstant(Cursor cursor);
  Token LexPPNumberOrPeriod(Cursor cursor, uint32_t lead);
  Token LexPunctuator(Cursor cursor, uint32_t lead);
  Token LexIdentifier(Cursor cursor, bool has_ucn = false);
  Token LexDelimitedLiteral(Cursor cursor, TokenKind kind, char delimiter);
  Token LexDelimitedLiteralOrIdentifier(Cursor cursor, uint32_t lead);
  Token LexMultiLineComment(Cursor cursor);
  Token LexSingleLineComment(Cursor cursor);
  Token LexCommentOrSlash(Cursor cursor);
  Token LexNewLine(Cursor cursor, uint32_t lead);
  Token LexWhiteSpace(Cursor cursor);

  /// \brief Scans a token starting with a backslash: a \uXXXX / \UXXXXXXXX
  ///        UCN that may begin an identifier, a GAS \name parameter, or a
  ///        stray backslash. An out-of-range UCN is swallowed whole and the
  ///        scan restarts at what follows it.
  Token LexBackslash(Cursor cursor, bool recognize_header_name);
  /// @}

  Token EOFToken() noexcept;

  /// \brief The single commit point for scanner look-ahead.
  ///
  /// Assigns \p cursor to cursor_, computes the token's location and length
  /// from the consumed byte range, folds kNeedsCleaning into the staged flags
  /// when the range contains line splices, and returns the finished Token.
  ///
  /// \param kind   The token kind to produce.
  /// \param cursor The scanner's look-ahead position; becomes the new cursor_.
  Token FinalizeToken(TokenKind kind, Cursor cursor) noexcept;

  //===------------------------------------------------------------------===//
  // Version-control conflict marker recovery.
  //===------------------------------------------------------------------===//

  /// \brief A byte range to skip over (the non-"ours" sections of a conflict
  ///        block).
  struct ConflictSkip {
    const char* start;
    const char* end;
  };

  /// \brief Advances the cursor past a pending conflict-skip range.
  ///
  /// \return True if the cursor sat at the start of a skip range and moved.
  bool ApplyConflictSkips() noexcept;

  /// \brief Detects a `<<<<<<<` / `>>>> ` conflict marker at the start of the
  ///        current line.
  ///
  /// Records the skip ranges for the non-"ours" sections and advances the
  /// cursor past the start marker line.
  ///
  /// \return True if a marker was handled.
  bool TryConflictMarker();

  std::vector<ConflictSkip> conflict_skips_;

  /// \brief Returns the source location of the first byte of the token
  ///        currently being lexed (i.e. cursor_'s position before any
  ///        look-ahead has been committed via FinalizeToken).
  SourceLocation CurrentTokenLoc() const noexcept;

  SourceManager& sm_;
  FileID fid_;
  DiagnosticsEngine* diag_;
  Cursor cursor_;

  /// Flags accumulated for the next token: spacing state carried forward
  /// by UpdateLexerState(), injections via the Set* entry points, and flags
  /// raised during the scan itself (kNeedsCleaning, kHasUCN). FinalizeToken()
  /// snapshots them into the produced token.
  TokenFlag token_flags_ = TokenFlag::kStartOfLine;
};

}  // namespace bcc

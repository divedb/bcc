#pragma once

#include <cstdint>
#include <string_view>

namespace bcc {

/// \brief Token kinds, generated from bcc/lex/token_kinds.def.
///
/// C keywords occupy a contiguous range at the front of the enum
/// ([kFirstKeyword, kLastKeyword]); punctuators follow in maximal-munch order
/// (see token_kinds.def); all other kinds come last.
enum class TokenKind : uint16_t {
#define KEYWORD(id, spelling) id,
#define PUNCTUATOR(id, spelling, name) id,
#define TOK(id, name) id,
#include "bcc/lex/token_kinds.def"
};

/// \brief Display names indexed by TokenKind value (Clang's
///        tok::getTokenName).
inline constexpr std::string_view kTokenKindNames[] = {
#define KEYWORD(id, spelling) spelling,
#define PUNCTUATOR(id, spelling, name) name,
#define TOK(id, name) name,
#include "bcc/lex/token_kinds.def"
};

/// \brief Source spellings indexed by TokenKind value; empty for kinds that
///        have no fixed spelling (Clang's tok::getTokenSimpleSpelling).
inline constexpr std::string_view kTokenKindSpellings[] = {
#define KEYWORD(id, spelling) spelling,
#define PUNCTUATOR(id, spelling, name) spelling,
#define TOK(id, name) "",
#include "bcc/lex/token_kinds.def"
};

static_assert(sizeof(kTokenKindNames) / sizeof(kTokenKindNames[0]) ==
              static_cast<int>(TokenKind::kEOF) + 1);
static_assert(sizeof(kTokenKindSpellings) / sizeof(kTokenKindSpellings[0]) ==
              static_cast<int>(TokenKind::kEOF) + 1);

/// \brief The display name of a token kind, e.g. "l_paren" for kLParen.
constexpr std::string_view TokenKindName(TokenKind kind) {
  auto i = static_cast<int>(kind);

  return kTokenKindNames[i];
}

/// \brief The fixed source spelling of a keyword or punctuator token kind,
///        e.g. "(" for kLParen; empty for all other kinds.
constexpr std::string_view TokenKindSpelling(TokenKind kind) {
  auto i = static_cast<int>(kind);

  return kTokenKindSpellings[i];
}

constexpr bool IsCharLiteralKind(TokenKind kind) noexcept {
  return kind == TokenKind::kCharConstant ||
         kind == TokenKind::kWideCharConstant ||
         kind == TokenKind::kUtf16CharConstant ||
         kind == TokenKind::kUtf32CharConstant;
}

constexpr bool IsStringLiteralKind(TokenKind kind) noexcept {
  return kind == TokenKind::kStringLiteral ||
         kind == TokenKind::kUtf8StringLiteral ||
         kind == TokenKind::kUtf16StringLiteral ||
         kind == TokenKind::kUtf32StringLiteral ||
         kind == TokenKind::kWideStringLiteral;
}

/// The C keyword token kinds occupy a contiguous range at the front of the
/// enum, from kAuto through kGnuAttributeAlt inclusive (including the two
/// GNU attribute spellings). Keeping this range dense
/// lets the IdentifierTable seed every keyword by iterating [kFirstKeyword,
/// kLastKeyword] and looking up its spelling via TokenKindName().
inline constexpr TokenKind kFirstKeyword = TokenKind::kAuto;
inline constexpr TokenKind kLastKeyword = TokenKind::kGnuAttributeAlt;

constexpr bool IsKeywordKind(TokenKind kind) noexcept {
  auto v = static_cast<uint16_t>(kind);

  return v >= static_cast<uint16_t>(kFirstKeyword) &&
         v <= static_cast<uint16_t>(kLastKeyword);
}

/// Both spellings of the GNU attribute keyword: `__attribute__` and
/// `__attribute`.
constexpr bool IsGnuAttributeStart(TokenKind kind) noexcept {
  return kind == TokenKind::kGnuAttribute ||
         kind == TokenKind::kGnuAttributeAlt;
}

static_assert(IsKeywordKind(TokenKind::kAuto));
static_assert(IsKeywordKind(TokenKind::kThreadLocal));
static_assert(IsKeywordKind(TokenKind::kGnuAttributeAlt));
static_assert(!IsKeywordKind(TokenKind::kIdentifier));
static_assert(!IsKeywordKind(TokenKind::kLSquare));

}  // namespace bcc

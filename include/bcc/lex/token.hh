#pragma once

#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>

#include "bcc/basic/source_location.hh"
#include "bcc/common/string_util.hh"
#include "bcc/lex/token_kind.hh"

namespace bcc {

class IdentifierInfo;

enum class TokenFlag : uint16_t {
  kNone = 0,
  kStartOfLine = 0x01,    ///< At start of line or only after whitespace.
  kLeadingSpace = 0x02,   ///< Whitespace exists before this token.
  kDisableExpand = 0x04,  ///< This identifier may never be macro expanded.
  kNeedsCleaning = 0x08   ///< Contained an escaped newline.
};

inline constexpr TokenFlag operator|(TokenFlag lhs, TokenFlag rhs) noexcept {
  return static_cast<TokenFlag>(static_cast<uint16_t>(lhs) |
                                static_cast<uint16_t>(rhs));
}

inline constexpr TokenFlag operator&(TokenFlag lhs, TokenFlag rhs) noexcept {
  return static_cast<TokenFlag>(static_cast<uint16_t>(lhs) &
                                static_cast<uint16_t>(rhs));
}

inline constexpr TokenFlag& operator|=(TokenFlag& lhs, TokenFlag rhs) noexcept {
  return lhs = lhs | rhs;
}

inline constexpr TokenFlag operator~(TokenFlag flag) noexcept {
  return static_cast<TokenFlag>(~static_cast<uint16_t>(flag));
}

inline constexpr TokenFlag& operator&=(TokenFlag& lhs, TokenFlag rhs) noexcept {
  return lhs = lhs & rhs;
}

/// A non-owning token. Copies borrow source or scratch buffers and, after
/// identifier lookup, the preprocessor's identifier table.
class Token {
 public:
  /// \brief Constructs an invalid token with no source location, no lexeme, and
  ///        kUnknown kind.
  Token() noexcept = default;

  /// \brief Constructs a token with the given properties.
  ///
  /// \param loc    The source location of the first byte of this token's raw
  ///               source text.
  /// \param kind   The token kind.
  /// \param data   Pointer into the owning SourceManager's buffer at the first
  ///               byte of this token's raw source text. Not null-terminated.
  /// \param length Number of raw source bytes, including any backslash-newline
  ///               sequences (see NeedsCleaning()).
  /// \param flag   Initial token flags.
  Token(SourceLocation loc, TokenKind kind, const char* data, uint32_t length,
        TokenFlag flag = TokenFlag::kNone) noexcept
      : data_(data), loc_(loc), length_(length), kind_(kind), flags_(flag) {}

  SourceLocation GetLocation() const noexcept { return loc_; }
  /// Raw byte count, including escaped newlines.
  uint32_t GetLength() const noexcept { return length_; }
  TokenKind GetKind() const noexcept { return kind_; }

  constexpr bool Is(TokenKind kind) const noexcept { return kind_ == kind; }
  constexpr bool IsNot(TokenKind kind) const noexcept { return !Is(kind); }

  constexpr bool IsIdentifier() const noexcept {
    return Is(TokenKind::kIdentifier);
  }
  constexpr bool IsEOF() const noexcept { return Is(TokenKind::kEOF); }
  constexpr bool IsUnknown() const noexcept { return Is(TokenKind::kUnknown); }

  template <typename... Kinds>
  constexpr bool IsOneOf(TokenKind first, Kinds... rest) const noexcept {
    return Is(first) || (Is(rest) || ...);
  }

  constexpr bool IsOneOf(std::initializer_list<TokenKind> kinds) const noexcept {
    for (TokenKind kind : kinds) {
      if (Is(kind)) return true;
    }
    return false;
  }

  /// \brief Overwrites the source location. Used by the TokenLexer to relocate
  ///        a macro's replacement tokens into their macro-expansion slots.
  ///
  /// \param loc The new source location.
  void SetLocation(SourceLocation loc) noexcept { loc_ = loc; }

  /// True when any bit in the mask is set.
  constexpr bool HasFlag(TokenFlag mask) const noexcept {
    return (flags_ & mask) != TokenFlag::kNone;
  }

  constexpr void SetFlag(TokenFlag flag) noexcept { flags_ |= flag; }
  constexpr void ClearFlag(TokenFlag flag) noexcept { flags_ &= ~flag; }

  constexpr void SetFlag(TokenFlag flag, bool enabled) noexcept {
    if (enabled)
      SetFlag(flag);
    else
      ClearFlag(flag);
  }

  /// \brief The interned identifier information for this token, or nullptr.
  ///
  /// Set by the preprocessor (see Preprocessor::ResolveIdentifier) for
  /// identifier and keyword tokens; nullptr for all other tokens and for any
  /// identifier that has not yet been looked up.
  ///
  /// \return The interned identifier information for this token, or nullptr.
  IdentifierInfo* GetIdentifierInfo() const noexcept { return ident_; }

  /// \brief Returns a view of the raw source bytes for this token. The view is
  ///        valid for the lifetime of the owning SourceManager. If
  ///        NeedsCleaning() is true, backslash-newline sequences must be
  ///        stripped before the text is used.
  ///
  /// \return A view of the raw source bytes for this token.
  std::string_view GetLexeme() const noexcept { return {data_, length_}; }

  /// Logical spelling after line splicing. The view borrows the raw source
  /// or, when cleaning is needed, storage until its next modification.
  std::string_view GetSpelling(std::string& storage) const {
    if (!NeedsCleaning()) return GetLexeme();
    storage = RemoveLineSplices(GetLexeme());
    return storage;
  }

  /// Returns an owned spelling for callers that retain the text.
  std::string GetSpelling() const {
    if (!NeedsCleaning()) return std::string(GetLexeme());
    return RemoveLineSplices(GetLexeme());
  }

  bool IsStartOfLine() const noexcept {
    return HasFlag(TokenFlag::kStartOfLine);
  }

  bool HasLeadingSpace() const noexcept {
    return HasFlag(TokenFlag::kLeadingSpace);
  }

  bool IsDisableExpand() const noexcept {
    return HasFlag(TokenFlag::kDisableExpand);
  }

  bool NeedsCleaning() const noexcept {
    return HasFlag(TokenFlag::kNeedsCleaning);
  }

 private:
  friend class Preprocessor;

  void BindIdentifier(IdentifierInfo& info, TokenKind kind) noexcept {
    assert(IsIdentifier() && !ident_);
    assert(kind == TokenKind::kIdentifier || IsKeywordKind(kind));
    ident_ = &info;
    kind_ = kind;
  }

  const char* data_ = nullptr;
  IdentifierInfo* ident_ = nullptr;
  SourceLocation loc_;
  uint32_t length_ = 0;
  TokenKind kind_ = TokenKind::kUnknown;
  TokenFlag flags_ = TokenFlag::kNone;
};

static_assert(std::is_trivially_copyable_v<Token>);
static_assert(std::is_trivially_destructible_v<Token>);

}  // namespace bcc

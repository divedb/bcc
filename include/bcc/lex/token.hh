#pragma once

#include <cassert>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "bcc/basic/source_location.hh"
#include "bcc/common/string_util.hh"
#include "bcc/lex/identifier_info.hh"
#include "bcc/lex/token_kind.hh"

namespace bcc {

/// \brief Per-token modifier bits, in the style of Clang's TokenFlags.
///
/// Flags record how a token relates to its surroundings (spacing, line
/// position) or how it was produced (macro expansion, stringize, paste).
enum class TokenFlag : uint16_t {
  kNone = 0,
  kStartOfLine = 0x01,    ///< At start of line or only after whitespace.
  kLeadingSpace = 0x02,   ///< Whitespace exists before this token.
  kDisableExpand = 0x04,  ///< This identifier may never be macro expanded.
  kNeedsCleaning = 0x08,  ///< Contained an escaped newline.
  kHasUCN = 0x10,         ///< Contained a universal character name.
  kIsReinjected = 0x20,   ///< Lexed from the text of a ## concatenation.
  kStringifiedInMacro = 0x40,  ///< Produced by the # (stringize) operator.
  kIgnoredComma = 0x80,        ///< Comma inside a macro argument's parens or
                             ///< folded into __VA_ARGS__; not an argument
                             ///< separator.
  kCommaAfterElided = 0x100,   ///< Comma before `## __VA_ARGS__` (GNU
                             ///< comma-paste elision).
  kLeadingEmptyMacro = 0x200   ///< Follows a macro that expanded to nothing.
};

/// \brief Combines two TokenFlag masks.
inline constexpr TokenFlag operator|(TokenFlag lhs, TokenFlag rhs) noexcept {
  return static_cast<TokenFlag>(static_cast<uint16_t>(lhs) |
                                static_cast<uint16_t>(rhs));
}

/// \brief Intersects two TokenFlag masks.
inline constexpr TokenFlag operator&(TokenFlag lhs, TokenFlag rhs) noexcept {
  return static_cast<TokenFlag>(static_cast<uint16_t>(lhs) &
                                static_cast<uint16_t>(rhs));
}

/// \brief Sets the bits of \p rhs in \p lhs.
inline constexpr TokenFlag& operator|=(TokenFlag& lhs, TokenFlag rhs) noexcept {
  return lhs = lhs | rhs;
}

/// \brief The complement of a TokenFlag mask.
inline constexpr TokenFlag operator~(TokenFlag flag) noexcept {
  return static_cast<TokenFlag>(~static_cast<uint16_t>(flag));
}

/// \brief Clears the bits not in \p rhs from \p lhs.
inline constexpr TokenFlag& operator&=(TokenFlag& lhs, TokenFlag rhs) noexcept {
  return lhs = lhs & rhs;
}

/// \brief A non-owning token that borrows source or scratch buffers.
///
/// Resolved tokens also borrow the preprocessor's identifier table and any
/// records of spliced spellings. Copies do not extend these lifetimes.
class Token {
 public:
  /// \brief Constructs an invalid token with no source location, no lexeme,
  ///        and kUnknown kind.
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

  /// \brief The source location of the first byte of this token.
  SourceLocation GetLocation() const noexcept { return loc_; }

  /// \brief The location one past the last raw byte of this token.
  SourceLocation GetEndLoc() const noexcept { return loc_.AdvancedBy(length_); }

  /// \brief The raw byte count, including escaped newlines.
  uint32_t GetLength() const noexcept { return length_; }

  /// \brief The token kind.
  TokenKind GetKind() const noexcept { return kind_; }

  /// \brief True if this token is of kind \p kind.
  constexpr bool Is(TokenKind kind) const noexcept { return kind_ == kind; }

  /// \brief True if this token is not of kind \p kind.
  constexpr bool IsNot(TokenKind kind) const noexcept { return !Is(kind); }

  /// \brief True for kIdentifier tokens.
  constexpr bool IsIdentifier() const noexcept {
    return Is(TokenKind::kIdentifier);
  }

  /// \brief True for kEOF tokens.
  constexpr bool IsEOF() const noexcept { return Is(TokenKind::kEOF); }

  /// \brief True for kUnknown tokens.
  constexpr bool IsUnknown() const noexcept { return Is(TokenKind::kUnknown); }

  /// \brief True for character, string, and numeric constant tokens.
  constexpr bool IsLiteral() const noexcept {
    return IsCharLiteralKind(kind_) || IsStringLiteralKind(kind_) ||
           Is(TokenKind::kNumericConstant);
  }

  /// \brief True if the token kind matches any of the specified kinds.
  ///
  /// \param first A token kind to check against.
  /// \param rest  Further token kinds to check against.
  /// \return      True if the token kind equals \p first or any of \p rest.
  template <typename... Kinds>
  constexpr bool IsOneOf(TokenKind first, Kinds... rest) const noexcept {
    return Is(first) || (Is(rest) || ...);
  }

  /// \brief Overwrites the source location. Used by the TokenLexer to relocate
  ///        a macro's replacement tokens into their macro-expansion slots.
  ///
  /// \param loc The new source location.
  void SetLocation(SourceLocation loc) noexcept { loc_ = loc; }

  /// \brief True when any bit in \p mask is set.
  ///
  /// \param mask The flag mask to test.
  constexpr bool HasFlag(TokenFlag mask) const noexcept {
    return (flags_ & mask) != TokenFlag::kNone;
  }

  /// \brief Sets \p flag.
  constexpr void SetFlag(TokenFlag flag) noexcept { flags_ |= flag; }

  /// \brief Clears \p flag.
  constexpr void ClearFlag(TokenFlag flag) noexcept { flags_ &= ~flag; }

  /// \brief Sets or clears \p flag according to \p enabled.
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
  IdentifierInfo* GetIdentifierInfo() const noexcept {
    if (ptr_tag_ == PtrTag::kUCN) return ucn_->second;
    return ptr_tag_ == PtrTag::kIdentifier ? ident_ : nullptr;
  }

  /// \brief Returns the token text without decoding escapes.
  ///
  /// For a resolved identifier this is the interned spelling; for all other
  /// payloads it is the raw buffer bytes, including escaped newlines.
  ///
  /// \return A view into the identifier table for resolved identifiers or
  ///         the original buffer otherwise.
  /// \note For file-buffered tokens the raw bytes remain reachable through
  ///       \p GetLocation() and GetLength() via the SourceManager.
  std::string_view GetLexeme() const noexcept {
    if (ptr_tag_ == PtrTag::kUCN) return ucn_->first;
    if (ptr_tag_ == PtrTag::kIdentifier) return ident_->GetName();

    return data_ != nullptr ? std::string_view{data_, length_}
                            : std::string_view{};
  }

  /// \brief Returns the logical spelling after line splicing.
  ///
  /// \param storage Receives cleaned bytes if no interned name is available.
  /// \return A view into the identifier table, source buffer or \p storage.
  ///         A view into \p storage expires on modification or destruction.
  std::string_view GetSpelling(std::string& storage) const {
    if (ptr_tag_ != PtrTag::kLexeme || !NeedsCleaning()) return GetLexeme();

    storage = RemoveLineSplices(GetLexeme());

    return storage;
  }

  /// \brief Copies the logical spelling for callers that retain the text.
  ///
  /// \return The spelling with line splices removed.
  std::string GetSpelling() const {
    if (ptr_tag_ != PtrTag::kLexeme || !NeedsCleaning())
      return std::string(GetLexeme());

    return RemoveLineSplices(GetLexeme());
  }

  /// \brief True if this token is at the start of a line or follows only
  ///        whitespace.
  bool IsStartOfLine() const noexcept {
    return HasFlag(TokenFlag::kStartOfLine);
  }

  /// \brief True if whitespace exists before this token.
  bool HasLeadingSpace() const noexcept {
    return HasFlag(TokenFlag::kLeadingSpace);
  }

  /// \brief True if this identifier may never be macro expanded.
  bool IsDisableExpand() const noexcept {
    return HasFlag(TokenFlag::kDisableExpand);
  }

  /// \brief True if the raw spelling contains escaped newlines that must be
  ///        stripped before use.
  bool NeedsCleaning() const noexcept {
    return HasFlag(TokenFlag::kNeedsCleaning);
  }

  /// \brief True if the raw spelling contains a \uXXXX or \UXXXXXXXX escape.
  bool HasUCN() const noexcept { return HasFlag(TokenFlag::kHasUCN); }

  /// \brief True if this token was produced by re-lexing a ## concatenation.
  bool IsReinjected() const noexcept {
    return HasFlag(TokenFlag::kIsReinjected);
  }

  /// \brief True if this token was produced by the # (stringize) operator.
  bool IsStringifiedInMacro() const noexcept {
    return HasFlag(TokenFlag::kStringifiedInMacro);
  }

  /// \brief True for a comma inside a macro argument's parentheses or folded
  ///        into __VA_ARGS__; it is not an argument separator.
  bool IsIgnoredComma() const noexcept {
    return HasFlag(TokenFlag::kIgnoredComma);
  }

  /// \brief True for the comma preceding `## __VA_ARGS__`, the operand of the
  ///        GNU comma-paste elision extension.
  bool IsCommaAfterElided() const noexcept {
    return HasFlag(TokenFlag::kCommaAfterElided);
  }

  /// \brief True if this token immediately follows a macro invocation that
  ///        expanded to no tokens.
  bool HasLeadingEmptyMacro() const noexcept {
    return HasFlag(TokenFlag::kLeadingEmptyMacro);
  }

 private:
  friend class Preprocessor;

  /// \brief Binds this unresolved identifier token to \p info and promotes
  ///        kind_ to the interned token kind.
  ///
  /// \param info The interned identifier information. For a spliced spelling
  ///             (NeedsCleaning()) this is the entry interned under the
  ///             cleaned name.
  void BindIdentifier(IdentifierInfo& info) noexcept {
    assert(IsIdentifier() && ptr_tag_ == PtrTag::kLexeme);
    assert(NeedsCleaning() || info.GetName() == GetLexeme());

    ident_ = &info;
    ptr_tag_ = PtrTag::kIdentifier;

    kind_ = info.GetTokenKind();
  }

  // Borrow a stable entry from the preprocessor. # and ## need the original
  // spelling while macro lookup needs the decoded identifier identity.
  using UCNBinding = std::pair<const std::string, IdentifierInfo*>;
  void BindUCN(const UCNBinding& binding) noexcept {
    assert(IsIdentifier() && HasUCN() && ptr_tag_ == PtrTag::kLexeme);
    ucn_ = &binding;
    ptr_tag_ = PtrTag::kUCN;
    kind_ = binding.second->GetTokenKind();
  }

  /// \brief Discriminates the union pointer; kept independent of mutable
  ///        flags and keyword promotion.
  enum class PtrTag : uint8_t {
    kLexeme,      ///< data_: buffer bytes (literals, punctuators,
                  ///< unresolved identifiers)
    kUCN,         ///< ucn_: escaped spelling and decoded identifier
    kIdentifier,  ///< ident_: interned name (resolved identifiers, keywords)
  };

  union {
    const char* data_ = nullptr;
    IdentifierInfo* ident_;
    const UCNBinding* ucn_;
  };

  SourceLocation loc_;
  uint32_t length_ = 0;
  TokenKind kind_ = TokenKind::kUnknown;
  TokenFlag flags_ = TokenFlag::kNone;
  PtrTag ptr_tag_ = PtrTag::kLexeme;
};

static_assert(std::is_trivially_copyable_v<Token>);
static_assert(std::is_trivially_destructible_v<Token>);
static_assert(sizeof(Token) == 24);

}  // namespace bcc

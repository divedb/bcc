#pragma once

#include <cassert>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>

#include "bcc/basic/source_location.hh"
#include "bcc/common/string_util.hh"
#include "bcc/lex/identifier_info.hh"
#include "bcc/lex/token_kind.hh"

namespace bcc {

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

/// \brief A non-owning token that borrows source or scratch buffers.
///
/// Resolved tokens also borrow the preprocessor's identifier table and any
/// records of spliced spellings. Copies do not extend these lifetimes.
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
  IdentifierInfo* GetIdentifierInfo() const noexcept {
    if (payload_ == Payload::kRaw) return nullptr;
    return payload_ == Payload::kIdentifier ? ident_ : spliced_->info;
  }

  /// \brief Returns the raw bytes, including escaped newlines.
  ///
  /// \return A view into the identifier table for resolved, unspliced names
  ///         or the original buffer otherwise.
  /// \note Use \p GetLocation() to locate the occurrence in the source.
  std::string_view GetLexeme() const noexcept {
    if (payload_ == Payload::kRaw) return {data_, length_};
    if (payload_ == Payload::kIdentifier) return ident_->GetName();
    return {spliced_->data, length_};
  }

  /// \brief Returns the logical spelling after line splicing.
  ///
  /// \param storage Receives cleaned bytes if no interned name is available.
  /// \return A view into the identifier table, source buffer or \p storage.
  ///         A view into \p storage expires on modification or destruction.
  std::string_view GetSpelling(std::string& storage) const {
    if (auto* info = GetIdentifierInfo()) return info->GetName();
    if (!NeedsCleaning()) return GetLexeme();
    storage = RemoveLineSplices(GetLexeme());
    return storage;
  }

  /// \brief Copies the logical spelling for callers that retain the text.
  ///
  /// \return The spelling with line splices removed.
  std::string GetSpelling() const {
    if (auto* info = GetIdentifierInfo()) return std::string(info->GetName());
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

  // Only spliced identifiers need both the original bytes and an interned
  // name. Their records are owned by the preprocessor and shared by copies.
  struct SplicedIdentifier {
    IdentifierInfo* info;
    const char* data;
  };

  void BindIdentifier(IdentifierInfo& info, SplicedIdentifier* record) noexcept {
    assert(IsIdentifier() && payload_ == Payload::kRaw);
    assert(NeedsCleaning() == (record != nullptr));
    if (record) {
      *record = {&info, data_};
      spliced_ = record;
      payload_ = Payload::kSplicedIdentifier;
    } else {
      assert(info.GetName() == GetLexeme());
      ident_ = &info;
      payload_ = Payload::kIdentifier;
    }
    kind_ = info.GetTokenKind();
  }

  // Keep the union tag independent of mutable flags and keyword promotion.
  enum class Payload : uint8_t { kRaw, kIdentifier, kSplicedIdentifier };
  union {
    const char* data_ = nullptr;
    IdentifierInfo* ident_;
    const SplicedIdentifier* spliced_;
  };
  SourceLocation loc_;
  uint32_t length_ = 0;
  TokenKind kind_ = TokenKind::kUnknown;
  TokenFlag flags_ = TokenFlag::kNone;
  Payload payload_ = Payload::kRaw;
};

static_assert(std::is_trivially_copyable_v<Token>);
static_assert(std::is_trivially_destructible_v<Token>);

}  // namespace bcc

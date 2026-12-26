#pragma once

#include <cstdint>
#include <string_view>

#include "bcc/lex/token_kind.hh"

namespace bcc {

enum class PPKeyword : uint8_t;

/// \brief Interned, per-spelling information about an identifier.
///
/// Exactly one IdentifierInfo exists for each distinct identifier spelling in a
/// translation unit. It is created and owned by an IdentifierTable and is
/// pointer-stable for the table's lifetime, so downstream machinery (macro
/// maps, the parser) may key off the IdentifierInfo* directly.
class IdentifierInfo {
 public:
  IdentifierInfo() = default;
  IdentifierInfo(const IdentifierInfo&) = delete;
  IdentifierInfo& operator=(const IdentifierInfo&) = delete;

  /// \brief The identifier's spelling. Valid for the owning table's lifetime.
  std::string_view GetName() const noexcept { return name_; }

  /// \brief The token kind this identifier lexes as.
  ///
  /// TokenKind::kIdentifier for an ordinary identifier, or the corresponding
  /// keyword kind (e.g. TokenKind::kInt) if the spelling is a C keyword.
  TokenKind GetTokenKind() const noexcept { return token_kind_; }

  /// \brief True if this identifier is a C keyword.
  bool IsKeyword() const noexcept { return IsKeywordKind(token_kind_); }

  /// \brief The preprocessor keyword this identifier names, or
  ///        PPKeyword::kNotKeyword if it is not a preprocessor keyword.
  PPKeyword GetPPKeyword() const noexcept { return pp_keyword_; }

  /// \brief True if a macro is currently #defined with this name.
  ///
  /// The preprocessor keeps this bit in sync with #define/#undef so the O(1)
  /// "should this identifier be expanded?" test needs only a single flag check.
  bool HasMacroDefinition() const noexcept { return has_macro_definition_; }
  void SetHasMacroDefinition(bool value) noexcept {
    has_macro_definition_ = value;
  }

  /// \brief True if this identifier was poisoned by `#pragma GCC poison`.
  ///
  /// A poisoned identifier may never be macro-expanded, used in #ifdef /
  /// #if defined, or appear as a token. Poisoning is irreversible.
  bool IsPoisoned() const noexcept { return is_poisoned_; }
  void SetPoisoned() noexcept { is_poisoned_ = true; }

 private:
  friend class IdentifierTable;

  std::string_view name_;
  TokenKind token_kind_ = TokenKind::kIdentifier;
  PPKeyword pp_keyword_{};  // PPKeyword::kNotKeyword
  bool has_macro_definition_ = false;
  bool is_poisoned_ = false;
};

}  // namespace bcc

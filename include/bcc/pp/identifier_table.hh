#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "bcc/lex/identifier_info.hh"

namespace bcc {

/// \brief Identifies preprocessor keywords.
///
/// A preprocessor keyword is an identifier with special meaning to the
/// preprocessor: a directive name (#include, #define, ...) or a #if-expression
/// operator (defined, __has_include). This is orthogonal to whether the same
/// spelling is also a C keyword; "if", for instance, is both.
enum class PPKeyword : uint8_t {
  kNotKeyword = 0,
#define PP_KEYWORD(id, spelling) id,
#include "bcc/pp/pp_keywords.def"
#undef PP_KEYWORD
};

/// \brief Owns and interns the IdentifierInfo for every identifier spelling.
///
/// All C keywords and preprocessor keywords are pre-seeded at construction, so
/// keyword classification is a single lookup with no string comparison.
class IdentifierTable {
 public:
  IdentifierTable();

  IdentifierTable(const IdentifierTable&) = delete;
  IdentifierTable& operator=(const IdentifierTable&) = delete;

  /// \brief Returns the IdentifierInfo for \p name, interning it on first use.
  ///
  /// The returned reference is stable for the lifetime of this table.
  IdentifierInfo& Get(std::string_view name);

  /// \brief The number of interned identifiers, including pre-seeded keywords.
  std::size_t Size() const noexcept { return map_.size(); }

 private:
  void AddKeywords();

  /// Transparent hash so string_view lookups don't allocate a std::string.
  struct StringHash {
    using is_transparent = void;

    std::size_t operator()(std::string_view s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
  };

  /// Node-based storage: elements are pointer-stable across rehashes, and each
  /// IdentifierInfo::name_ points at its own stable key string.
  std::unordered_map<std::string, IdentifierInfo, StringHash, std::equal_to<>>
      map_;
};

}  // namespace bcc

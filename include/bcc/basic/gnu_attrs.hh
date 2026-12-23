#pragma once

#include <cstdint>
#include <string_view>

namespace bcc {

/// \brief The GNU `__attribute__` name registry — the single table shared
///        by the preprocessor (`__has_attribute`) and the parser (attribute
///        diagnostics), mirroring clang's Attr.td in miniature.
///
/// Contract (matching clang's `clang::hasAttribute`): a name found here is
/// a spelling the compiler *recognizes* — the parser must accept its
/// syntax. Recognized-but-unimplemented attributes are parsed and dropped
/// (clang's IgnoredAttr channel); semantics arrive per the phases in
/// `docs/design/attribute.md`.
enum class GnuAttrKind : uint8_t {
  /// Not in the registry: parse-and-drop with an "unknown attribute"
  /// warning (clang's warn_unknown_attribute_ignored).
  kUnknown,
  /// Registered, and dropping it is *semantically complete* for bcc:
  /// analysis-only hints (noinline, format, …) with no consumer here, or
  /// attributes whose effect bcc deliberately does not model.
  kIgnored,
  /// Layout-affecting (record/field packing & alignment) — semantics
  /// pending phase 1; warns until then. See docs/abi/README.md §5.
  kPacked,
  kAligned,
  /// Function-affecting — semantics pending phase 2 (TODO.md §8):
  /// noreturn → IR function attribute, used → keep emission,
  /// unused → warning suppression.
  kNoReturn,
  kUsed,
  kUnused,
};

/// \brief Looks up a GNU attribute name, accepting both the canonical
///        spelling ("packed") and the __-wrapped one ("__packed__"),
///        like clang's canonicalizeAttrName.
GnuAttrKind LookupGnuAttr(std::string_view name);

/// \brief True if the spelling is registered — the `__has_attribute`
///        predicate. Its contract is "recognized ⇒ syntax parses", so this
///        must stay in sync with what the parser accepts.
inline bool IsKnownGnuAttrName(std::string_view name) {
  return LookupGnuAttr(name) != GnuAttrKind::kUnknown;
}

}  // namespace bcc

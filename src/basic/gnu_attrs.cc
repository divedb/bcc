#include "bcc/basic/gnu_attrs.hh"

namespace bcc {
namespace {

struct GnuAttrRule {
  std::string_view name;
  GnuAttrKind kind;
};

// One line per recognized GNU attribute, canonical spelling only (the
// __-wrapped form is normalized on lookup). Everything not listed here is
// kUnknown. Kind assignment follows docs/design/attribute.md §1.2:
//   - kPacked/kAligned/kNoReturn/kUsed/kUnused: real semantics bcc has not
//     implemented yet — the parser warns "'X' attribute ignored" until the
//     corresponding phase lands.
//   - kIgnored: parse-and-drop is complete for this compiler (analysis-only
//     hints with no consumer, or deliberately not modeled). fallthrough is
//     kIgnored for now: its only consumer would be -Wimplicit-fallthrough,
//     which bcc does not have.
constexpr GnuAttrRule kGnuAttrRules[] = {
    {"alias", GnuAttrKind::kIgnored},          //
    {"aligned", GnuAttrKind::kAligned},         //
    {"alloc_size", GnuAttrKind::kIgnored},      //
    {"always_inline", GnuAttrKind::kIgnored},   // no inliner in bcc
    {"artificial", GnuAttrKind::kIgnored},      //
    {"assume_aligned", GnuAttrKind::kIgnored},  //
    {"cleanup", GnuAttrKind::kIgnored},         //
    {"cold", GnuAttrKind::kIgnored},            //
    {"const", GnuAttrKind::kIgnored},           //
    {"constructor", GnuAttrKind::kIgnored},     //
    {"copy", GnuAttrKind::kIgnored},            //
    {"deprecated", GnuAttrKind::kIgnored},      //
    {"designated_init", GnuAttrKind::kIgnored}, //
    {"destructor", GnuAttrKind::kIgnored},      //
    {"error", GnuAttrKind::kIgnored},           //
    {"externally_visible", GnuAttrKind::kIgnored},
    {"fallthrough", GnuAttrKind::kIgnored},  // no -Wimplicit-fallthrough yet
    {"flatten", GnuAttrKind::kIgnored},      //
    {"force_align_arg_pointer", GnuAttrKind::kIgnored},
    {"format", GnuAttrKind::kIgnored},        //
    {"format_arg", GnuAttrKind::kIgnored},    //
    {"gnu_inline", GnuAttrKind::kIgnored},    //
    {"hot", GnuAttrKind::kIgnored},           //
    {"ifunc", GnuAttrKind::kIgnored},         //
    {"interrupt", GnuAttrKind::kIgnored},     //
    {"leaf", GnuAttrKind::kIgnored},          //
    {"malloc", GnuAttrKind::kIgnored},        //
    {"mode", GnuAttrKind::kIgnored},          //
    {"no_icf", GnuAttrKind::kIgnored},        //
    {"no_instrument_function", GnuAttrKind::kIgnored},
    {"no_profile_instrument_function", GnuAttrKind::kIgnored},
    {"no_reorder", GnuAttrKind::kIgnored},   //
    {"no_sanitize_address", GnuAttrKind::kIgnored},
    {"no_sanitize_thread", GnuAttrKind::kIgnored},
    {"no_sanitize_undefined", GnuAttrKind::kIgnored},
    {"noipa", GnuAttrKind::kIgnored},        //
    {"noinline", GnuAttrKind::kIgnored},     // no inliner in bcc
    {"noclone", GnuAttrKind::kIgnored},      //
    {"noomit_frame_pointer", GnuAttrKind::kIgnored},
    {"noplt", GnuAttrKind::kIgnored},        //
    {"noreturn", GnuAttrKind::kNoReturn},    //
    {"notail_calls", GnuAttrKind::kIgnored}, //
    {"nonnull", GnuAttrKind::kIgnored},      //
    {"optimize", GnuAttrKind::kIgnored},     //
    {"packed", GnuAttrKind::kPacked},        //
    {"patchable_function_entry", GnuAttrKind::kIgnored},
    {"pure", GnuAttrKind::kIgnored},        //
    {"remove_args", GnuAttrKind::kIgnored}, //
    {"retain", GnuAttrKind::kIgnored},      //
    {"returns_nonnull", GnuAttrKind::kIgnored},
    {"returns_twice", GnuAttrKind::kIgnored},  //
    {"section", GnuAttrKind::kIgnored},        //
    {"sentinel", GnuAttrKind::kIgnored},       //
    {"simd", GnuAttrKind::kIgnored},           //
    {"stack_protect", GnuAttrKind::kIgnored},  //
    {"symver", GnuAttrKind::kIgnored},         //
    {"target", GnuAttrKind::kIgnored},         //
    {"target_clones", GnuAttrKind::kIgnored},  //
    {"tiny", GnuAttrKind::kIgnored},           //
    {"tm_regparm", GnuAttrKind::kIgnored},     //
    {"transaction_callable", GnuAttrKind::kIgnored},
    {"transaction_cancel", GnuAttrKind::kIgnored},
    {"transaction_may_cancel", GnuAttrKind::kIgnored},
    {"unused", GnuAttrKind::kUnused},          //
    {"used", GnuAttrKind::kUsed},              //
    {"vec_type_hint", GnuAttrKind::kIgnored},  //
    {"visibility", GnuAttrKind::kIgnored},     //
    {"warning", GnuAttrKind::kIgnored},        //
    {"weak", GnuAttrKind::kIgnored},           //
    {"weakref", GnuAttrKind::kIgnored},        //
    {"warn_if_not_aligned", GnuAttrKind::kIgnored},
};

/// Strips one layer of surrounding double underscores: "__packed__" →
/// "packed" (clang's canonicalizeAttrName).
std::string_view NormalizeGnuAttrName(std::string_view name) {
  if (name.size() >= 4 && name.substr(0, 2) == "__" &&
      name.substr(name.size() - 2) == "__") {
    return name.substr(2, name.size() - 4);
  }
  return name;
}

}  // namespace

GnuAttrKind LookupGnuAttr(std::string_view name) {
  name = NormalizeGnuAttrName(name);
  for (const GnuAttrRule& rule : kGnuAttrRules) {
    if (name == rule.name) return rule.kind;
  }
  return GnuAttrKind::kUnknown;
}

}  // namespace bcc

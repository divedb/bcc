#pragma once

#include <map>

#include "bcc/ast/decl.hh"
#include "bcc/ir/type.hh"
#include "codegen_value.hh"

namespace bcc::codegen {

struct RecordInfo {
  ir::StructType* type = nullptr;
  /// IR field index of each non-bit-field FieldDecl.
  std::map<const FieldDecl*, unsigned> field_index;
  /// Storage info for each bit-field FieldDecl.
  std::map<const FieldDecl*, BitFieldInfo> bit_fields;
};

}  // namespace bcc::codegen

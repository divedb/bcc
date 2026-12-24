#include "codegen_types.hh"

#include <algorithm>
#include <cassert>

namespace bcc::codegen {

bool CodeGenTypes::IsVolatileAccess(QualType type) {
  if (type.GetCanonical().HasVolatile()) return true;
  if (type->IsArrayType()) return IsVolatileAccess(type->GetArrayElementType());
  const auto* record = type->AsCanonical<RecordType>();
  if (!record || !record->GetDecl()->IsCompleteDefinition()) return false;

  const auto* decl = record->GetDecl();
  auto [it, inserted] = volatile_fields_.try_emplace(decl, false);
  if (inserted) {
    it->second =
        std::ranges::any_of(decl->GetFields(), [this](const auto* field) {
          return IsVolatileAccess(field->GetType());
        });
  }
  return it->second;
}

const ir::StructType* CodeGenTypes::GetInitStructType(
    QualType type, const std::vector<const ir::Constant*>& elements) {
  std::vector<const ir::Type*> fields;
  fields.reserve(elements.size());
  for (const auto* element : elements) fields.push_back(element->GetType());
  auto [it, inserted] = init_types_.try_emplace(
      InitShape{type.GetCanonical().GetTypePtr(), fields});
  if (inserted) {
    auto* storage = ir_.CreateStructType("init");
    storage->SetBody(std::move(fields), ast_.GetTypeSize(type),
                     ast_.GetTypeAlign(type), /*is_packed=*/true);
    it->second = storage;
  }
  return it->second;
}

const ir::Type* CodeGenTypes::Convert(QualType t) {
  const Type* canon = t.GetCanonical().GetTypePtr();
  auto it = cache_.find(canon);
  if (it != cache_.end()) return it->second;

  const ir::Type* result = nullptr;
  switch (canon->GetTypeClass()) {
    case TypeClass::kBuiltin: {
      switch (canon->As<BuiltinType>()->GetKind()) {
        case BuiltinTypeKind::kVoid:
          result = ir_.GetVoidType();
          break;
        case BuiltinTypeKind::kBool:
          // _Bool is i8 in memory; i1 exists only transiently (§3.6).
          result = ir_.GetInt8Type();
          break;
        case BuiltinTypeKind::kFloat:
          result = ir_.GetFloatType();
          break;
        case BuiltinTypeKind::kDouble:
          result = ir_.GetDoubleType();
          break;
        case BuiltinTypeKind::kLongDouble:
          result = ir_.GetX86FP80Type();
          break;
        default:
          result = ir_.GetIntType(
              static_cast<unsigned>(ast_.GetTypeSize(QualType(canon)) * 8));
          break;
      }
      break;
    }
    case TypeClass::kPointer:
      result = ir_.GetPointerType();
      break;
    case TypeClass::kConstantArray: {
      const auto* at = canon->As<ConstantArrayType>();
      result = ir_.GetArrayType(Convert(at->GetElementType()), at->GetSize());
      break;
    }
    case TypeClass::kIncompleteArray: {
      // Only reachable for extern declarations / flexible array members.
      const auto* at = canon->As<IncompleteArrayType>();
      result = ir_.GetArrayType(Convert(at->GetElementType()), 0);
      break;
    }
    case TypeClass::kVariableArray: {
      // VLAs are diagnosed by codegen before this matters; keep a placeholder
      // so error recovery does not crash.
      const auto* at = canon->As<VariableArrayType>();
      result = ir_.GetArrayType(Convert(at->GetElementType()), 0);
      break;
    }
    case TypeClass::kFunctionProto:
    case TypeClass::kFunctionNoProto:
      // A function in a memory-type position only appears behind a pointer.
      result = ConvertFunctionType(QualType(canon));
      break;
    case TypeClass::kRecord:
      result = GetRecordInfo(canon->As<RecordType>()->GetDecl()).type;
      break;
    case TypeClass::kEnum:
      result = ir_.GetIntType(
          static_cast<unsigned>(ast_.GetTypeSize(QualType(canon)) * 8));
      break;
    case TypeClass::kTypedef:
      assert(false && "canonical type cannot be a typedef");
      break;
  }

  cache_[canon] = result;
  return result;
}

const ir::FunctionType* CodeGenTypes::ConvertFunctionType(QualType t) {
  // The ABI layer (abi.cc) decides the signature: coerced aggregate
  // parameters, byval/sret for MEMORY-class aggregates, and
  // signext/zeroext on sub-register integers.
  return ArrangeFunction(t).ir_type;
}

}  // namespace bcc::codegen

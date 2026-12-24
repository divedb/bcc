#pragma once

#include <map>
#include <vector>

#include "abi.hh"
#include "bcc/ast/ast_context.hh"
#include "bcc/ast/decl.hh"
#include "bcc/ast/type.hh"
#include "bcc/ir/ir_context.hh"
#include "bcc/ir/type.hh"
#include "record_layout.hh"

namespace bcc::codegen {

/// \brief Memoized QualType -> ir::Type conversion, plus record lowering:
///        each struct becomes an ir::StructType whose natural layout
///        reproduces the AST RecordLayout (explicit padding fields), with a
///        FieldDecl -> IR-field-index map; bit-fields get BitFieldInfo
///        instead of IR fields; unions become { [size x i8] }.
class CodeGenTypes {
 public:
  CodeGenTypes(ASTContext& ast_ctx, ir::IRContext& ir_ctx)
      : ast_(ast_ctx), ir_(ir_ctx) {}

  /// The IR type an object of type \p t occupies in memory (_Bool -> i8,
  /// arrays stay arrays, records by layout). Not for function types.
  const ir::Type* Convert(QualType t);

  /// The ABI-lowered IR function type for (sugar for) a C function type:
  /// coerced aggregate parameters, byval/sret, signext/zeroext. No-proto
  /// functions become variadic with no fixed parameters. Equivalent to
  /// ArrangeFunction(t).ir_type.
  const ir::FunctionType* ConvertFunctionType(QualType t);

  /// \brief The full ABI arrangement of a function type (classification of
  ///        every parameter and the return, plus the IR signature),
  ///        memoized per canonical type. Implementation in abi.cc.
  const AbiFunctionInfo& ArrangeFunction(QualType t);

  /// Whole-object accesses include volatile fields, even in nested records.
  bool IsVolatileAccess(QualType type);

  const RecordInfo& GetRecordInfo(const RecordDecl* record);

  /// Packed storage for a constant whose fields differ from the normal
  /// object representation. Padding is explicit, as in RecordInfo.
  const ir::StructType* GetInitStructType(
      QualType type, const std::vector<const ir::Constant*>& elements);

 private:
  /// Classifies one C parameter / return value (targets/x86_64.cc).
  AbiArgInfo ArrangeArg(QualType t, bool is_return);
  /// Synthesizes the first-class struct type for a two-piece coerced
  /// return, memoized per canonical aggregate type (targets/x86_64.cc).
  const ir::Type* GetCoerceReturnType(QualType aggregate,
                                      const std::vector<AbiPiece>& pieces);

  using InitShape = std::pair<const Type*, std::vector<const ir::Type*>>;
  std::map<InitShape, const ir::StructType*> init_types_;
  ASTContext& ast_;
  ir::IRContext& ir_;
  std::map<const Type*, const ir::Type*> cache_;  ///< canonical Type* keyed
  std::map<const RecordDecl*, RecordInfo> records_;
  std::map<const RecordDecl*, bool> volatile_fields_;
  std::map<const Type*, AbiFunctionInfo> abi_sigs_;  ///< canonical Type* keyed
  std::map<const Type*, const ir::Type*> coerce_rets_;  ///< canonical Type* keyed
};

}  // namespace bcc::codegen

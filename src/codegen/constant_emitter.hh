#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "codegen_module.hh"

namespace bcc::codegen {

class ConstantEmitter {
 public:
  explicit ConstantEmitter(CodeGenModule& cgm)
      : cgm_(cgm), ast_(cgm.GetASTContext()), ir_(cgm.GetIRContext()) {}

  const ir::Constant* Emit(const Expr* e, QualType dest_type);

 private:
  std::optional<int64_t> FoldInt(const Expr* e);
  std::optional<double> FoldFP(const Expr* e);
  const ir::Constant* FoldPointer(const Expr* e);
  const ir::Constant* FoldAddress(const Expr* e);
  const ir::Constant* EmitArray(const Expr* e, QualType type);
  const ir::Constant* EmitRecord(const InitListExpr* e, QualType type);
  const ir::Constant* EmitStringForArray(const StringLiteral* s,
                                         QualType array_type);
  const ir::Constant* NullOf(const ir::Type* t);
  /// Serializes an already-folded constant into little-endian bytes (for
  /// union initializers); false if it contains a relocation (address).
  bool SerializeToBytes(const ir::Constant* c, const ir::Type* t,
                        std::string& out, size_t offset);

  /// Normalizes a raw value to \p t's width/signedness (as sign-extended
  /// int64 storage).
  int64_t Normalize(int64_t v, QualType t) {
    uint64_t bits = ast_.GetIntWidth(t);
    if (bits >= 64) return v;
    uint64_t mask = (uint64_t{1} << bits) - 1;
    uint64_t u = static_cast<uint64_t>(v) & mask;
    if (ast_.IsSignedIntegerType(t) && (u & (uint64_t{1} << (bits - 1)))) {
      u |= ~mask;
    }
    return static_cast<int64_t>(u);
  }

  CodeGenModule& cgm_;
  ASTContext& ast_;
  ir::IRContext& ir_;
};

}  // namespace bcc::codegen

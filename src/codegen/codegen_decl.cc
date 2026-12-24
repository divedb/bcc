#include "codegen_function.hh"

#include <string>

namespace bcc::codegen {

void CodeGenFunction::EmitDecl(const Decl* d) {
  if (const auto* vd = d->As<VarDecl>()) {
    if (!vd->As<ParmVarDecl>()) EmitLocalVarDecl(vd);
  }
  // Typedefs, tags, static asserts: no code.
}

void CodeGenFunction::EmitLocalVarDecl(const VarDecl* vd) {
  if (vd->GetStorageClass() == StorageClass::kStatic) {
    cgm_.CreateStaticLocal(vd, fn_->GetName());
    return;
  }
  if (vd->GetStorageClass() == StorageClass::kExtern) {
    cgm_.GetOrCreateGlobal(vd);
    return;
  }

  QualType t = vd->GetType();
  if (t.GetCanonical().GetTypePtr()->GetTypeClass() ==
      TypeClass::kVariableArray) {
    cgm_.ErrorUnsupported(vd->GetLocation(), "variable length array");
    return;
  }

  uint64_t align = Ast().GetTypeAlign(t);
  ir::Value* slot =
      builder_.CreateAlloca(ConvertType(t), align, std::string(vd->GetName()));
  Address addr(slot, align);
  addr.is_volatile = cgm_.GetTypes().IsVolatileAccess(t);
  local_addrs_[vd] = addr;

  if (!vd->HasInit()) return;
  const Expr* init = vd->GetInit();
  if (IsAggregateEvalKind(t)) {
    EmitAggExpr(init, addr);
  } else {
    const ir::Value* v = EmitScalarExpr(init);
    if (v) builder_.CreateStore(v, addr.ptr, addr.align, addr.is_volatile);
  }
}

}  // namespace bcc::codegen

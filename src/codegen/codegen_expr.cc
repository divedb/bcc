#include "codegen_function.hh"

#include <algorithm>
#include <cassert>
#include <string>

namespace bcc::codegen {

//===----------------------------------------------------------------------===//
// LValues
//===----------------------------------------------------------------------===//

Address CodeGenFunction::GetAggregateAddress(LValue lv) {
  Address addr = lv.GetAddress();
  addr.is_volatile = cgm_.GetTypes().IsVolatileAccess(lv.GetType());
  return addr;
}

LValue CodeGenFunction::EmitLValue(const Expr* e) {
  switch (e->GetStmtClass()) {
    case StmtClass::kDeclRefExpr:
      return EmitDeclRefLValue(e->As<DeclRefExpr>());
    case StmtClass::kParenExpr:
      return EmitLValue(e->As<ParenExpr>()->GetSubExpr());
    case StmtClass::kGenericSelectionExpr:
      return EmitLValue(e->As<GenericSelectionExpr>()->GetChosenExpr());
    case StmtClass::kUnaryOperator: {
      const auto* uo = e->As<UnaryOperator>();
      if (uo->GetOpcode() == UnaryOperatorKind::kDeref) {
        const ir::Value* ptr = EmitScalarExpr(uo->GetSubExpr());
        QualType pointee = e->GetType();
        uint64_t align =
            pointee->IsCompleteType() ? Ast().GetTypeAlign(pointee) : 1;
        return LValue::MakeAddr(Address(ptr, align), pointee);
      }
      break;
    }
    case StmtClass::kArraySubscriptExpr: {
      const auto* ase = e->As<ArraySubscriptExpr>();
      const ir::Value* base = EmitScalarExpr(ase->GetBase());
      const ir::Value* idx =
          EmitIndexAsI64(EmitScalarExpr(ase->GetIdx()),
                         ase->GetIdx()->GetType());
      QualType elem = e->GetType();
      const ir::Value* addr = builder_.CreateGEP(
          ConvertType(elem), base, {idx}, "arrayidx");
      uint64_t align =
          elem->IsCompleteType() ? Ast().GetTypeAlign(elem) : 1;
      return LValue::MakeAddr(Address(addr, align), elem);
    }
    case StmtClass::kMemberExpr:
      return EmitMemberExprLValue(e->As<MemberExpr>());
    case StmtClass::kStringLiteral: {
      const auto* sl = e->As<StringLiteral>();
      ir::GlobalVariable* gv = cgm_.GetStringLiteral(sl);
      return LValue::MakeAddr(Address(gv, sl->GetCharByteWidth()),
                              e->GetType());
    }
    case StmtClass::kCompoundLiteralExpr: {
      const auto* cle = e->As<CompoundLiteralExpr>();
      QualType t = e->GetType();
      Address slot = CreateTempAlloca(t, ".compoundliteral");
      slot.is_volatile = cgm_.GetTypes().IsVolatileAccess(t);
      if (IsAggregateEvalKind(t)) {
        EmitAggExpr(cle->GetInitializer(), slot);
      } else {
        const ir::Value* v = EmitScalarExpr(cle->GetInitializer());
        if (v) builder_.CreateStore(v, slot.ptr, slot.align, slot.is_volatile);
      }
      return LValue::MakeAddr(slot, t);
    }
    default:
      break;
  }

  cgm_.ErrorUnsupported(e->GetBeginLoc(), "lvalue expression");
  Address dummy(builder_.CreateAlloca(Ir().GetInt8Type(), 1, "lvalue.err"),
                1);
  return LValue::MakeAddr(dummy, e->GetType());
}

LValue CodeGenFunction::EmitDeclRefLValue(const DeclRefExpr* e) {
  const ValueDecl* decl = e->GetDecl();

  if (const auto* fd = decl->As<FunctionDecl>()) {
    ir::Function* fn = cgm_.GetOrCreateFunction(fd);
    fn->SetUsed();
    return LValue::MakeAddr(Address(fn, 8), e->GetType());
  }

  const auto* vd = decl->As<VarDecl>();
  assert(vd && "DeclRef lvalue is neither function nor variable");

  auto it = local_addrs_.find(vd);
  if (it != local_addrs_.end()) {
    return LValue::MakeAddr(it->second, e->GetType());
  }
  if (ir::GlobalVariable* gv = cgm_.GetStaticLocal(vd)) {
    return LValue::MakeAddr(Address(gv, gv->GetAlign()), e->GetType());
  }
  if (vd->HasStaticStorage()) {
    ir::GlobalVariable* gv = cgm_.GetOrCreateGlobal(vd);
    return LValue::MakeAddr(Address(gv, gv->GetAlign()), e->GetType());
  }

  // Error recovery (e.g. a VLA local that was diagnosed and skipped).
  Address dummy(builder_.CreateAlloca(Ir().GetInt8Type(), 1, "declref.err"),
                1);
  return LValue::MakeAddr(dummy, e->GetType());
}

LValue CodeGenFunction::EmitMemberExprLValue(const MemberExpr* e) {
  Address base;
  QualType record_type;
  if (e->IsArrow()) {
    const Expr* base_e = e->GetBase();
    base.ptr = EmitScalarExpr(base_e);
    record_type = base_e->GetType()->GetPointeeType();
    base.align = record_type->IsCompleteType()
                     ? Ast().GetTypeAlign(record_type)
                     : 1;
  } else {
    LValue lv = EmitLValue(e->GetBase());
    base = lv.GetAddress();
    record_type = e->GetBase()->GetType();
  }

  const auto* rt = record_type->AsCanonical<RecordType>();
  assert(rt && "member access on non-record");
  const RecordDecl* rd = rt->GetDecl();
  const FieldDecl* field = e->GetMember();
  const RecordInfo& info = cgm_.GetTypes().GetRecordInfo(rd);

  if (field->IsBitField()) {
    auto bit = info.bit_fields.find(field);
    assert(bit != info.bit_fields.end());
    const BitFieldInfo& bf = bit->second;
    const ir::Value* storage = base.ptr;
    if (bf.storage_offset != 0) {
      storage = builder_.CreateGEP(
          Ir().GetInt8Type(), base.ptr,
          {Ir().GetInt64(bf.storage_offset)}, "bf.addr");
    }
    return LValue::MakeBitField(Address(storage, bf.storage_size / 8),
                                e->GetType(), &bit->second);
  }

  if (rd->IsUnion()) {
    // Union members all live at the base address (opaque ptr: no cast).
    return LValue::MakeAddr(base, e->GetType());
  }

  auto idx = info.field_index.find(field);
  assert(idx != info.field_index.end());
  const ir::Value* addr = builder_.CreateGEP(
      info.type, base.ptr,
      {Ir().GetInt32(0), Ir().GetInt32(idx->second)},
      std::string(field->GetName()));
  QualType ft = e->GetType();
  uint64_t align = ft->IsCompleteType() ? Ast().GetTypeAlign(ft) : 1;
  // GNU packed (phase 1): the member may sit below its type's natural
  // alignment, so the load/store alignment hint must not overclaim —
  // Clang emits align 1 for packed members. The member's own aligned
  // attribute raises it back.
  if (rd->IsPacked() || field->IsPacked()) {
    align = std::max<uint64_t>(1, field->GetAlignOverride());
  } else if (field->GetAlignOverride() > align) {
    align = field->GetAlignOverride();
  }
  return LValue::MakeAddr(Address(addr, align), ft);
}

RValue CodeGenFunction::EmitAnyExpr(const Expr* e) {
  QualType t = e->GetType();
  if (IsAggregateEvalKind(t)) {
    Address temp = CreateTempAlloca(t, "agg.tmp");
    EmitAggExpr(e, temp);
    return RValue::GetAggregate(temp);
  }
  return RValue::Get(EmitScalarExpr(e));
}

void CodeGenFunction::EmitIgnoredExpr(const Expr* e) {
  if (!e) return;
  QualType t = e->GetType();
  if (IsAggregateEvalKind(t)) {
    if (const auto* bo = e->As<BinaryOperator>()) {
      if (bo->GetOpcode() == BinaryOperatorKind::kAssign) {
        LValue lhs = EmitLValue(bo->GetLHS());
        EmitAggExpr(bo->GetRHS(), GetAggregateAddress(lhs));
        return;
      }
    }
    EmitAnyExpr(e);
    return;
  }
  EmitScalarExpr(e);
}

}  // namespace bcc::codegen

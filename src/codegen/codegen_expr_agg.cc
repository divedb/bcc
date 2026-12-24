#include "codegen_function.hh"

#include <cassert>
#include <string>

namespace bcc::codegen {

void CodeGenFunction::EmitAggregateCopy(Address dest, Address src,
                                        QualType type) {
  const ir::Value* v = builder_.CreateLoad(ConvertType(type), src.ptr,
                                           src.align, "", src.is_volatile);
  builder_.CreateStore(v, dest.ptr, dest.align, dest.is_volatile);
}

void CodeGenFunction::EmitAggExpr(const Expr* e, Address dest) {
  switch (e->GetStmtClass()) {
    case StmtClass::kParenExpr:
      EmitAggExpr(e->As<ParenExpr>()->GetSubExpr(), dest);
      return;
    case StmtClass::kGenericSelectionExpr:
      EmitAggExpr(e->As<GenericSelectionExpr>()->GetChosenExpr(), dest);
      return;
    case StmtClass::kImplicitCastExpr:
    case StmtClass::kCStyleCastExpr: {
      const auto* ce = e->As<CastExpr>();
      switch (ce->GetCastKind()) {
        case CastKind::kLValueToRValue: {
          LValue src = EmitLValue(ce->GetSubExpr());
          EmitAggregateCopy(dest, GetAggregateAddress(src), e->GetType());
          return;
        }
        case CastKind::kNoOp:
        case CastKind::kBitCast:
          EmitAggExpr(ce->GetSubExpr(), dest);
          return;
        default:
          break;
      }
      break;
    }
    case StmtClass::kInitListExpr:
      EmitAggInitList(e->As<InitListExpr>(), dest);
      return;
    case StmtClass::kStringLiteral: {
      // char s[N] = "..." — store the padded constant.
      const ir::Constant* c = cgm_.EmitConstantInit(e, e->GetType());
      if (c) builder_.CreateStore(c, dest.ptr, dest.align, dest.is_volatile);
      return;
    }
    case StmtClass::kCallExpr: {
      // The call's ABI carrier (sret slot / piece struct) is marshalled
      // into memory; copy the C object from there.
      Address src = EmitCallAggResult(e->As<CallExpr>());
      EmitAggregateCopy(dest, src, e->GetType());
      return;
    }
    case StmtClass::kConditionalOperator: {
      const auto* co = e->As<ConditionalOperator>();
      ir::BasicBlock* true_bb = CreateBlock("cond.true");
      ir::BasicBlock* false_bb = CreateBlock("cond.false");
      ir::BasicBlock* end_bb = CreateBlock("cond.end");
      EmitBranchOnBool(co->GetCond(), true_bb, false_bb);
      EmitBlock(true_bb);
      EmitAggExpr(co->GetTrueExpr(), dest);
      builder_.CreateBr(end_bb);
      EmitBlock(false_bb);
      EmitAggExpr(co->GetFalseExpr(), dest);
      EmitBlock(end_bb);
      return;
    }
    case StmtClass::kBinaryOperator: {
      const auto* bo = e->As<BinaryOperator>();
      if (bo->GetOpcode() == BinaryOperatorKind::kAssign) {
        LValue lhs = EmitLValue(bo->GetLHS());
        EmitAggExpr(bo->GetRHS(), GetAggregateAddress(lhs));
        EmitAggregateCopy(dest, GetAggregateAddress(lhs), e->GetType());
        return;
      }
      if (bo->GetOpcode() == BinaryOperatorKind::kComma) {
        EmitIgnoredExpr(bo->GetLHS());
        EmitAggExpr(bo->GetRHS(), dest);
        return;
      }
      break;
    }
    case StmtClass::kUnaryOperator:
    case StmtClass::kDeclRefExpr:
    case StmtClass::kMemberExpr:
    case StmtClass::kArraySubscriptExpr:
    case StmtClass::kCompoundLiteralExpr: {
      LValue src = EmitLValue(e);
      EmitAggregateCopy(dest, GetAggregateAddress(src), e->GetType());
      return;
    }
    default:
      break;
  }
  cgm_.ErrorUnsupported(e->GetBeginLoc(), "aggregate expression");
}

void CodeGenFunction::EmitAggInitList(const InitListExpr* e, Address dest) {
  QualType t = e->GetType();

  // Fully constant lists become a single store of the folded aggregate.
  if (const ir::Constant* c = cgm_.EmitConstantInit(e, t)) {
    builder_.CreateStore(c, dest.ptr, dest.align, dest.is_volatile);
    return;
  }

  // Build a dynamic initializer in private storage before the single
  // observable write. The preliminary zero-fill must not touch the object.
  if (dest.is_volatile) {
    Address temp = CreateTempAlloca(t, "init.tmp");
    EmitDynamicAggInitList(e, temp);
    EmitAggregateCopy(dest, temp, t);
  } else {
    EmitDynamicAggInitList(e, dest);
  }
}

void CodeGenFunction::EmitDynamicAggInitList(const InitListExpr* e,
                                             Address dest) {
  QualType t = e->GetType();
  // Zero the whole object (Sema's semantic form makes zero-fill
  // explicit; nulls in the list mean zero), then store each non-null
  // element through a GEP.
  builder_.CreateStore(cgm_.EmitNullConstant(t), dest.ptr, dest.align);

  const Type* canon = t.GetCanonical().GetTypePtr();
  const auto& inits = e->GetInits();

  if (const auto* at = canon->As<ConstantArrayType>()) {
    QualType elem = at->GetElementType();
    uint64_t align = Ast().GetTypeAlign(elem);
    for (size_t i = 0; i < inits.size(); ++i) {
      if (!inits[i]) continue;
      const ir::Value* addr = builder_.CreateGEP(
          ConvertType(elem), dest.ptr, {Ir().GetInt64(i)}, "arrayinit");
      Address elem_addr(addr, align);
      if (IsAggregateEvalKind(elem)) {
        EmitAggExpr(inits[i], elem_addr);
      } else {
        const ir::Value* v = EmitScalarExpr(inits[i]);
        if (v) builder_.CreateStore(v, elem_addr.ptr, elem_addr.align);
      }
    }
    return;
  }

  const auto* rt = canon->As<RecordType>();
  assert(rt && "init list for non-aggregate");
  const RecordDecl* rd = rt->GetDecl();
  const RecordInfo& info = cgm_.GetTypes().GetRecordInfo(rd);
  const auto& fields = rd->GetFields();

  for (size_t i = 0; i < inits.size() && i < fields.size(); ++i) {
    const Expr* init = inits[i];
    if (!init) continue;
    const FieldDecl* field = rd->IsUnion() && e->GetInitializedField()
                                 ? e->GetInitializedField()
                                 : fields[i];

    // Volatile objects are initialized through a private temporary here.
    // Its field writes must not introduce additional observable accesses.
    QualType ft = field->GetType().GetCanonical().WithoutQualifiers();
    LValue field_lv;
    if (field->IsBitField()) {
      auto bit = info.bit_fields.find(field);
      if (bit == info.bit_fields.end()) continue;  // zero-width
      const BitFieldInfo& bf = bit->second;
      const ir::Value* storage = dest.ptr;
      if (bf.storage_offset != 0) {
        storage = builder_.CreateGEP(Ir().GetInt8Type(), dest.ptr,
                                     {Ir().GetInt64(bf.storage_offset)},
                                     "bf.addr");
      }
      field_lv = LValue::MakeBitField(Address(storage, bf.storage_size / 8), ft,
                                      &bit->second);
    } else if (rd->IsUnion()) {
      field_lv = LValue::MakeAddr(dest, ft);
    } else {
      auto idx = info.field_index.find(field);
      if (idx == info.field_index.end()) continue;
      const ir::Value* addr = builder_.CreateGEP(
          info.type, dest.ptr,
          {Ir().GetInt32(0), Ir().GetInt32(idx->second)},
          std::string(field->GetName()));
      field_lv = LValue::MakeAddr(Address(addr, Ast().GetTypeAlign(ft)), ft);
    }

    if (!field->IsBitField() && IsAggregateEvalKind(ft)) {
      EmitAggExpr(init, field_lv.GetAddress());
    } else {
      const ir::Value* v = EmitScalarExpr(init);
      if (v) EmitStoreOfScalar(v, field_lv);
    }

    if (rd->IsUnion()) break;  // exactly one member initialized
  }
}

}  // namespace bcc::codegen

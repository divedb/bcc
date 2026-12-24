#include "codegen_function.hh"

#include <algorithm>
#include <utility>
#include <vector>

namespace bcc::codegen {

Address CodeGenFunction::EmitAggregateArgAddress(const Expr* e,
                                                 QualType type) {
  // A byval copy is implicit and cannot carry volatile. Materialize the
  // read before handing the private copy to either ABI path.
  if (cgm_.GetTypes().IsVolatileAccess(e->GetType())) {
    Address temp = CreateTempAlloca(type, "agg.tmp");
    EmitAggExpr(e, temp);
    return temp;
  }
  // An expression that denotes an object passes its own address: byval's
  // hidden copy keeps it safe from callee writes, and coerce piece loads
  // read it directly. Everything else is emitted into a temporary.
  const Expr* inner = e->IgnoreParens();
  switch (inner->GetStmtClass()) {
    case StmtClass::kDeclRefExpr:
    case StmtClass::kMemberExpr:
    case StmtClass::kArraySubscriptExpr:
    case StmtClass::kCompoundLiteralExpr:
      return EmitLValue(inner).GetAddress();
    case StmtClass::kUnaryOperator: {
      const auto* uo = inner->As<UnaryOperator>();
      if (uo->GetOpcode() == UnaryOperatorKind::kDeref) {
        return EmitLValue(inner).GetAddress();
      }
      break;
    }
    default:
      break;
  }
  Address temp = CreateTempAlloca(type, "agg.tmp");
  EmitAggExpr(e, temp);
  return temp;
}

const ir::Value* CodeGenFunction::EmitCallCore(const CallExpr* e,
                                               Address* sret_result) {
  const Expr* callee_e = e->GetCallee();
  const ir::Value* callee = EmitScalarExpr(callee_e);

  QualType callee_t = callee_e->GetType();
  QualType fn_t = callee_t->IsPointerType()
                      ? callee_t.GetCanonical()->GetPointeeType()
                      : callee_t;
  const AbiFunctionInfo& abi = cgm_.GetTypes().ArrangeFunction(fn_t);
  const ir::FunctionType* ir_fn_t = abi.ir_type;

  std::vector<const ir::Value*> args;
  args.reserve(e->GetNumArgs() + 1);

  Address sret_temp;
  if (abi.ret.kind == AbiKind::kSRet) {
    // The result slot is a caller-provided temporary; the callee writes
    // the return value through it.
    sret_temp = CreateTempAlloca(abi.ret.ast_type, "agg.tmp");
    if (sret_result != nullptr) *sret_result = sret_temp;
    args.push_back(sret_temp.ptr);
  }

  const auto& call_args = e->GetArgs();
  for (unsigned i = 0; i < e->GetNumArgs(); ++i) {
    const Expr* arg = call_args[i];
    QualType at = arg->GetType();

    if (i >= abi.params.size()) {
      // Variadic tail: default argument promotions make these scalars.
      // Aggregates in `...` need the same classification machinery —
      // diagnosed rather than silently mis-lowered for now.
      if (IsAggregateEvalKind(at)) {
        cgm_.ErrorUnsupported(arg->GetBeginLoc(),
                              "aggregate argument to a variadic function");
        RValue rv = EmitAnyExpr(arg);
        Address addr = rv.GetAggregateAddress();
        args.push_back(builder_.CreateLoad(ConvertType(at), addr.ptr,
                                           addr.align));
        continue;
      }
      args.push_back(EmitScalarExpr(arg));
      continue;
    }

    const AbiArgInfo& a = abi.params[i];
    switch (a.kind) {
      case AbiKind::kDirect:
      case AbiKind::kExtendSigned:
      case AbiKind::kExtendUnsigned:
        // The signature's signext/zeroext makes the backend extend.
        args.push_back(EmitScalarExpr(arg));
        break;
      case AbiKind::kCoercePieces: {
        // Load each eightbyte piece from the object, in ABI order.
        Address obj = EmitAggregateArgAddress(arg, at);
        for (const AbiPiece& piece : a.pieces) {
          const ir::Value* addr = obj.ptr;
          if (piece.offset != 0) {
            addr = builder_.CreateGEP(Ir().GetInt8Type(), obj.ptr,
                                      {Ir().GetInt64(piece.offset)}, "");
          }
          args.push_back(builder_.CreateLoad(
              piece.type, addr,
              std::min<uint64_t>(obj.align, AbiTypeByteSize(piece.type))));
        }
        break;
      }
      case AbiKind::kByVal: {
        // byval: pass the object's address; the backend makes the hidden
        // copy at the call site (LangRef: "a hidden copy of the pointee is
        // made between the caller and the callee").
        Address obj = EmitAggregateArgAddress(arg, at);
        args.push_back(obj.ptr);
        break;
      }
      case AbiKind::kUnsupported:
        cgm_.ErrorUnsupported(arg->GetBeginLoc(), "argument");
        args.push_back(Ir().GetUndef(Ir().GetInt8Type()));
        break;
      case AbiKind::kSRet:
        break;  // parameters are never sret
    }
  }

  const ir::Value* call =
      builder_.CreateCall(ir_fn_t, callee, std::move(args),
                          ir_fn_t->GetReturnType()->IsVoid() ? "" : "call");

  // A call to a noreturn function never returns normally: terminate the
  // block with `unreachable` (the builder starts a fresh, dead block for
  // any subsequent code, exactly like the return path). Indirect calls
  // through function pointers cannot be decided statically and are left
  // alone.
  if (const ir::Function* fn = callee->As<ir::Function>()) {
    if (fn->IsNoreturn()) builder_.CreateUnreachable();
  }
  return call;
}

const ir::Value* CodeGenFunction::EmitCallRaw(const CallExpr* e) {
  return EmitCallCore(e, nullptr);
}

Address CodeGenFunction::EmitCallAggResult(const CallExpr* e) {
  QualType t = e->GetType();
  QualType callee_t = e->GetCallee()->GetType();
  QualType fn_t = callee_t->IsPointerType()
                      ? callee_t.GetCanonical()->GetPointeeType()
                      : callee_t;
  const AbiFunctionInfo& abi = cgm_.GetTypes().ArrangeFunction(fn_t);

  if (abi.ret.kind == AbiKind::kSRet) {
    Address slot;
    EmitCallCore(e, &slot);
    return slot;
  }

  // Coerced return: the call yields the ABI carrier (a scalar piece or a
  // first-class piece struct). Store it into a carrier-typed temporary,
  // which the caller then reads as the C type — the reinterpretation
  // point between the ABI value and the C object.
  const ir::Value* call = EmitCallCore(e, nullptr);
  if (abi.ret.kind == AbiKind::kUnsupported) {
    return CreateTempAlloca(t, "agg.tmp");
  }
  Address temp = CreateTempAllocaIR(abi.ret.ir_type, "agg.tmp",
                                    Ast().GetTypeAlign(t));
  if (call) builder_.CreateStore(call, temp.ptr, temp.align);
  return temp;
}

}  // namespace bcc::codegen

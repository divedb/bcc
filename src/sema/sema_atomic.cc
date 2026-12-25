#include "bcc/sema/sema.hh"

namespace bcc {
namespace {

struct AtomicBuiltin {
  std::string_view name;
  AtomicOp op;
  unsigned arity;
};

constexpr AtomicBuiltin kBuiltins[] = {
    {"init", AtomicOp::kInit, 2},
    {"load", AtomicOp::kLoad, 2},
    {"store", AtomicOp::kStore, 3},
    {"exchange", AtomicOp::kExchange, 3},
    {"compare_exchange_strong", AtomicOp::kCompareStrong, 5},
    {"compare_exchange_weak", AtomicOp::kCompareWeak, 5},
    {"fetch_add", AtomicOp::kFetchAdd, 3},
    {"fetch_sub", AtomicOp::kFetchSub, 3},
    {"fetch_and", AtomicOp::kFetchAnd, 3},
    {"fetch_or", AtomicOp::kFetchOr, 3},
    {"fetch_xor", AtomicOp::kFetchXor, 3},
    {"thread_fence", AtomicOp::kThreadFence, 1},
    {"signal_fence", AtomicOp::kSignalFence, 1},
    {"is_lock_free", AtomicOp::kIsLockFree, 1},
};

bool ValidFailureOrder(MemoryOrder success, MemoryOrder failure) {
  using M = MemoryOrder;
  if (failure == M::kRelease || failure == M::kAcqRel) return false;
  if (success == M::kDynamic || failure == M::kDynamic) return true;
  if (success == M::kRelease) return failure == M::kRelaxed;
  return failure <= success;
}
}  // namespace

ExprResult Sema::ActOnAtomicExpr(std::string_view name, std::vector<Expr*> args,
                                 SourceRange range) {
  using Op = AtomicOp;
  using M = MemoryOrder;
  auto reject = [&](std::string_view reason) {
    Diag(range.begin, diag::err_atomic_operation) << reason;
    return ExprError();
  };
  const AtomicBuiltin* builtin = nullptr;
  name.remove_prefix(std::string_view("__c11_atomic_").size());
  for (const auto& entry : kBuiltins) {
    if (name == entry.name) {
      builtin = &entry;
      break;
    }
  }
  if (!builtin || args.size() != builtin->arity)
    return reject("unknown builtin or wrong number of arguments");

  const Op op = builtin->op;
  const bool fence = op == Op::kThreadFence || op == Op::kSignalFence;
  const bool cas = op == Op::kCompareStrong || op == Op::kCompareWeak;
  const bool fetch = op >= Op::kFetchAdd && op <= Op::kFetchXor;
  for (auto*& arg : args) {
    auto value = DefaultFunctionArrayLvalueConversion(arg);
    if (value.IsInvalid()) return ExprError();
    arg = value.Get();
  }

  QualType result = ctx_.VoidTy();
  if (!fence) {
    QualType ptr = args[0]->GetType();
    if (!ptr->IsPointerType())
      return reject("expected a pointer to an atomic object");
    QualType object = ptr->GetPointeeType().GetCanonical();
    if (!object.HasAtomic())
      return reject("expected a pointer to an atomic object");
    if (object.HasConst() && op != Op::kLoad && op != Op::kIsLockFree)
      return reject("cannot modify a const atomic object");
    QualType value = object.WithoutQualifiers();
    if (op == Op::kLoad || op == Op::kExchange || fetch) result = value;
    if (cas || op == Op::kIsLockFree) result = ctx_.BoolTy();
    if (cas) {
      QualType expected = args[1]->GetType();
      if (!expected->IsPointerType() ||
          expected->GetPointeeType().GetCanonical() != value)
        return reject(
            "expected a writable pointer to the corresponding non-atomic type");
    }
    QualType operand = value;
    if (fetch && value->IsPointerType()) {
      QualType elem = value->GetPointeeType();
      if ((op != Op::kFetchAdd && op != Op::kFetchSub) ||
          !elem->IsCompleteType() || elem->IsFunctionType())
        return reject("pointer arithmetic requires a complete object type");
      operand = ctx_.PtrdiffTy();
    } else if (fetch && (!value->IsIntegerType() || value->IsBoolType())) {
      return reject("fetch operation requires an integer or pointer");
    }
    if (op != Op::kLoad && op != Op::kIsLockFree) {
      Expr*& arg = args[cas ? 2 : 1];
      QualType source;
      auto conversion = CheckSingleAssignmentConstraints(operand, arg, &source);
      DiagnoseAssignmentResult(conversion, arg->GetBeginLoc(), operand, source,
                               "passing");
      if (conversion == AssignConvertType::kIncompatible) return ExprError();
    }
  }

  M order = M::kSeqCst, failure = M::kSeqCst;
  if (op != Op::kInit && op != Op::kIsLockFree) {
    auto read = [&](Expr* arg, M& out) {
      if (!arg->GetType()->IsIntegerType()) return false;
      if (auto ice = EvaluateICE(arg)) {
        if (ice->value < 0 || ice->value > 5) return false;
        out = static_cast<M>(ice->value);
      } else {
        out = M::kDynamic;
      }
      return true;
    };
    if (!read(args[cas ? 3 : args.size() - 1], order) ||
        (op == Op::kLoad && (order == M::kRelease || order == M::kAcqRel)) ||
        (op == Op::kStore && (order == M::kAcquire || order == M::kConsume ||
                              order == M::kAcqRel)) ||
        (cas &&
         (!read(args[4], failure) || !ValidFailureOrder(order, failure)))) {
      Diag(range.begin, diag::err_atomic_order);
      return ExprError();
    }
  }
  return ctx_.New<AtomicExpr>(
      op, result, range, std::vector<const Expr*>(args.begin(), args.end()),
      order, failure);
}

}  // namespace bcc

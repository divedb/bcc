#include <optional>

#include "codegen_function.hh"

namespace bcc::codegen {
namespace {
using Order = ir::AtomicOrdering;
using RMW = ir::AtomicRMWOp;
using Bin = BinaryOperatorKind;

Order LowerOrder(MemoryOrder order) {
  switch (order) {
    case MemoryOrder::kRelaxed:
      return Order::kMonotonic;
    case MemoryOrder::kConsume:
    case MemoryOrder::kAcquire:
      return Order::kAcquire;
    case MemoryOrder::kRelease:
      return Order::kRelease;
    case MemoryOrder::kAcqRel:
      return Order::kAcquireRelease;
    case MemoryOrder::kSeqCst:
    case MemoryOrder::kDynamic:
      return Order::kSequentiallyConsistent;
  }
  return Order::kSequentiallyConsistent;
}

std::optional<RMW> GetRMW(Bin op) {
  switch (op) {
    case Bin::kAdd:
      return RMW::kAdd;
    case Bin::kSub:
      return RMW::kSub;
    case Bin::kAnd:
      return RMW::kAnd;
    case Bin::kOr:
      return RMW::kOr;
    case Bin::kXor:
      return RMW::kXor;
    default:
      return std::nullopt;
  }
}

// cmpxchg compares object representations, including signed zeros and NaNs.
const ir::Value* AsBits(ir::IRBuilder& builder, const ir::Value* v) {
  if (!v->GetType()->IsFloatingPoint()) return v;
  auto* bits = builder.GetContext().GetIntType(v->GetType()->GetFPBitWidth());
  return builder.CreateCast(ir::Opcode::kBitCast, v, bits, "atomic.bits");
}

const ir::Value* FromBits(ir::IRBuilder& builder, const ir::Value* v,
                          const ir::Type* type) {
  if (type == v->GetType()) return v;
  return builder.CreateCast(ir::Opcode::kBitCast, v, type, "atomic.value");
}
}  // namespace

const ir::Value* CodeGenFunction::EmitAtomicUpdate(
    LValue lv, Bin op, const ir::Value* rhs, QualType rhs_type, QualType comp,
    bool return_old, Order order) {
  QualType type = lv.GetType().GetCanonical().WithoutQualifiers();
  const auto* ty = ConvertType(type);
  auto rmw = GetRMW(op);
  if (rmw && type->IsPointerType()) {
    // Pointer fetch operations add a count of elements, not bytes.
    auto* index = EmitIndexAsI64(rhs, rhs_type);
    auto* stride = Ir().GetInt64(Ast().GetTypeSize(type->GetPointeeType()));
    auto* bytes = builder_.CreateFoldedBinOp(ir::Opcode::kMul, index, stride);
    auto* old = builder_.CreateAtomicRMW(*rmw, lv.GetPointer(), bytes, order,
                                         lv.GetAlign(), lv.IsVolatile());
    const ir::Value* bits = old;
    if (!return_old)
      bits = builder_.CreateBinOp(
          op == Bin::kAdd ? ir::Opcode::kAdd : ir::Opcode::kSub, old, bytes);
    return builder_.CreateCast(ir::Opcode::kIntToPtr, bits, ty, "atomic.ptr");
  }
  if (rmw && ty->IsInteger() && !type->IsBoolType() &&
      rhs->GetType()->IsInteger()) {
    auto* operand = EmitScalarConversion(rhs, rhs_type, type);
    auto* old = builder_.CreateAtomicRMW(*rmw, lv.GetPointer(), operand, order,
                                         lv.GetAlign(), lv.IsVolatile());
    if (return_old) return old;
    return EmitScalarArith(op, old, operand, type, type);
  }

  // Compute the RHS once in the predecessor. On failure reuse the value
  // observed by cmpxchg, without re-evaluating either source expression.
  auto* initial =
      builder_.CreateLoad(ty, lv.GetPointer(), lv.GetAlign(), "atomic.initial",
                          lv.IsVolatile(), Order::kMonotonic);
  auto* entry = builder_.GetInsertBlock();
  auto* loop = CreateBlock("atomic.retry");
  auto* done = CreateBlock("atomic.done");
  EmitBlock(loop);
  auto* old = builder_.CreatePhi(ty, "atomic.old");
  old->AddIncoming(initial, entry);
  auto* promoted = EmitScalarConversion(old, type, comp);
  auto* computed = EmitScalarArith(op, promoted, rhs, comp, rhs_type);
  auto* desired = EmitScalarConversion(computed, comp, type);
  auto* expected_bits = AsBits(builder_, old);
  auto* desired_bits = AsBits(builder_, desired);
  auto* pair = builder_.CreateAtomicCmpXchg(
      lv.GetPointer(), expected_bits, desired_bits, order, Order::kMonotonic,
      lv.GetAlign(), false, lv.IsVolatile());
  auto* observed = FromBits(builder_, builder_.CreateExtractValue(pair, 0), ty);
  old->AddIncoming(observed, loop);
  builder_.CreateCondBr(builder_.CreateExtractValue(pair, 1), done, loop);
  EmitBlock(done);
  return return_old ? old : desired;
}

const ir::Value* CodeGenFunction::EmitAtomicExpr(const AtomicExpr* e) {
  using Op = AtomicOp;
  const auto& args = e->GetArgs();
  auto op = e->GetOperation();
  const bool cas = op == Op::kCompareWeak || op == Op::kCompareStrong;
  Order order = LowerOrder(e->GetOrder());
  Order failure = LowerOrder(e->GetFailureOrder());
  // LLVM requires immediate orderings. Preserve side effects of runtime
  // arguments and conservatively strengthen the operation.
  if (e->GetOrder() == MemoryOrder::kDynamic)
    EmitIgnoredExpr(args[cas ? 3 : args.size() - 1]);
  if (cas && e->GetFailureOrder() == MemoryOrder::kDynamic) {
    EmitIgnoredExpr(args[4]);
    order = Order::kSequentiallyConsistent;
  }
  if (op == Op::kThreadFence || op == Op::kSignalFence) {
    if (order != Order::kMonotonic)
      builder_.CreateFence(order, op == Op::kSignalFence);
    return nullptr;
  }
  auto* ptr = EmitScalarExpr(args[0]);
  if (op == Op::kIsLockFree) return Ir().GetInt8(1);
  QualType object = args[0]->GetType()->GetPointeeType().GetCanonical();
  QualType value = object.WithoutQualifiers();
  const auto* ty = ConvertType(value);
  const auto align = Ast().GetTypeAlign(object);
  const bool vol = object.HasVolatile();
  if (op == Op::kLoad) {
    return builder_.CreateLoad(ty, ptr, align, "atomic.load", vol, order);
  }
  if (cas) {
    auto* expected_ptr = EmitScalarExpr(args[1]);
    auto* expected = builder_.CreateLoad(ty, expected_ptr, align, "expected");
    auto* desired = EmitScalarExpr(args[2]);
    auto* expected_bits = AsBits(builder_, expected);
    auto* desired_bits = AsBits(builder_, desired);
    auto* pair = builder_.CreateAtomicCmpXchg(ptr, expected_bits, desired_bits,
                                              order, failure, align,
                                              op == Op::kCompareWeak, vol);
    auto* success = builder_.CreateExtractValue(pair, 1);
    auto* update = CreateBlock("cmpxchg.failure");
    auto* done = CreateBlock("cmpxchg.done");
    builder_.CreateCondBr(success, done, update);
    EmitBlock(update);
    auto* observed =
        FromBits(builder_, builder_.CreateExtractValue(pair, 0), ty);
    builder_.CreateStore(observed, expected_ptr, align);
    EmitBlock(done);
    return builder_.CreateCast(ir::Opcode::kZExt, success, Ir().GetInt8Type(),
                               "success");
  }
  auto* operand = EmitScalarExpr(args[1]);
  if (op == Op::kInit || op == Op::kStore) {
    // atomic_init initializes an unpublished object without synchronization.
    builder_.CreateStore(operand, ptr, align, vol,
                         op == Op::kStore ? order : Order::kNotAtomic);
    return nullptr;
  }
  if (op == Op::kExchange) {
    auto* old = builder_.CreateAtomicRMW(
        RMW::kExchange, ptr, AsBits(builder_, operand), order, align, vol);
    return FromBits(builder_, old, ty);
  }
  Bin bin;
  switch (op) {
    case Op::kFetchAdd:
      bin = Bin::kAdd;
      break;
    case Op::kFetchSub:
      bin = Bin::kSub;
      break;
    case Op::kFetchAnd:
      bin = Bin::kAnd;
      break;
    case Op::kFetchOr:
      bin = Bin::kOr;
      break;
    case Op::kFetchXor:
      bin = Bin::kXor;
      break;
    default:
      return nullptr;
  }
  return EmitAtomicUpdate(LValue::MakeAddr(Address(ptr, align), object), bin,
                          operand, args[1]->GetType(), value, true, order);
}
}  // namespace bcc::codegen

#include "bcc/ir/folder.hh"

#include <cmath>
#include <cstdint>

#include "bcc/ir/ir_context.hh"
#include "bcc/ir/type.hh"
#include "bcc/ir/value.hh"

namespace bcc::ir {
namespace {

uint64_t MaskOf(unsigned bits) {
  return bits >= 64 ? ~0ull : ((1ull << bits) - 1ull);
}

/// Sign-extends the low \p bits of \p v to 64 bits.
uint64_t Sext(uint64_t v, unsigned bits) {
  if (bits >= 64) return v;
  const uint64_t mask = MaskOf(bits);
  v &= mask;
  const uint64_t sign_bit = 1ull << (bits - 1);
  return (v & sign_bit) ? (v | ~mask) : v;
}

bool IsIntTy(const Type* t) { return t != nullptr && t->IsInteger(); }
bool IsFPTy(const Type* t) {
  return t != nullptr && t->IsFloatingPoint();
}

}  // namespace

const Constant* FoldBinOp(Opcode op, const Value* lhs, const Value* rhs,
                          IRContext& ctx) {
  // undef mixtures: the two LLVM-safe rules only (doc §3.2).
  if (lhs->As<ConstantUndef>() != nullptr ||
      rhs->As<ConstantUndef>() != nullptr) {
    const auto* other = lhs->As<ConstantInt>() != nullptr
                            ? lhs->As<ConstantInt>()
                            : rhs->As<ConstantInt>();
    if (other != nullptr && IsIntTy(other->GetType())) {
      const auto* it = other->GetType()->As<IntegerType>();
      if (op == Opcode::kAnd) return ctx.GetInt(it, 0);
      if (op == Opcode::kOr) return ctx.GetInt(it, MaskOf(it->GetBits()));
    }
    return nullptr;
  }

  // Integer arithmetic modulo 2^W (operands must share one type).
  const auto* ci1 = lhs->As<ConstantInt>();
  const auto* ci2 = rhs->As<ConstantInt>();
  if (ci1 != nullptr && ci2 != nullptr &&
      ci1->GetType() == ci2->GetType() && IsIntTy(ci1->GetType())) {
    const auto* it = ci1->GetType()->As<IntegerType>();
    const unsigned w = it->GetBits();
    const uint64_t mask = MaskOf(w);
    const uint64_t a = ci1->GetValue() & mask;
    const uint64_t b = ci2->GetValue() & mask;
    switch (op) {
      case Opcode::kAdd: return ctx.GetInt(it, (a + b) & mask);
      case Opcode::kSub: return ctx.GetInt(it, (a - b) & mask);
      case Opcode::kMul: return ctx.GetInt(it, (a * b) & mask);
      case Opcode::kAnd: return ctx.GetInt(it, a & b);
      case Opcode::kOr:  return ctx.GetInt(it, a | b);
      case Opcode::kXor: return ctx.GetInt(it, a ^ b);
      case Opcode::kSDiv:
        if (b == 0) return ctx.GetUndef(it);
        if (a == (1ull << (w - 1)) && b == mask) return ctx.GetUndef(it);
        return ctx.GetInt(it,
                          (uint64_t)((int64_t)Sext(a, w) /
                                     (int64_t)Sext(b, w)) & mask);
      case Opcode::kUDiv:
        if (b == 0) return ctx.GetUndef(it);
        return ctx.GetInt(it, a / b);
      case Opcode::kSRem:
        if (b == 0) return ctx.GetUndef(it);
        if (a == (1ull << (w - 1)) && b == mask) return ctx.GetUndef(it);
        return ctx.GetInt(it,
                          (uint64_t)((int64_t)Sext(a, w) %
                                     (int64_t)Sext(b, w)) & mask);
      case Opcode::kURem:
        if (b == 0) return ctx.GetUndef(it);
        return ctx.GetInt(it, a % b);
      case Opcode::kShl:
        if (b >= w) return ctx.GetUndef(it);
        return ctx.GetInt(it, (a << b) & mask);
      case Opcode::kLShr:
        if (b >= w) return ctx.GetUndef(it);
        return ctx.GetInt(it, a >> b);
      case Opcode::kAShr:
        if (b >= w) return ctx.GetUndef(it);
        return ctx.GetInt(it, (uint64_t)((int64_t)Sext(a, w) >> b) & mask);
      default:
        return nullptr;  // FP opcodes on integer operands: not foldable
    }
  }

  // FP arithmetic in the operands' precision (E2: float ops in float;
  // both operands must share one type).
  const auto* cf1 = lhs->As<ConstantFP>();
  const auto* cf2 = rhs->As<ConstantFP>();
  if (cf1 != nullptr && cf2 != nullptr && cf1->GetType() == cf2->GetType() &&
      IsFPTy(cf1->GetType())) {
    const Type* ty = cf1->GetType();
    if (ty->IsFloat()) {
      const float fa = static_cast<float>(cf1->GetValue());
      const float fb = static_cast<float>(cf2->GetValue());
      float fr = 0.0f;
      switch (op) {
        case Opcode::kFAdd: fr = fa + fb; break;
        case Opcode::kFSub: fr = fa - fb; break;
        case Opcode::kFMul: fr = fa * fb; break;
        case Opcode::kFDiv: fr = fa / fb; break;
        default: return nullptr;
      }
      if (std::isnan(fr)) return nullptr;  // R3: NaN payload not portable
      return ctx.GetFP(ty, static_cast<double>(fr));
    }
    const double da = cf1->GetValue();
    const double db = cf2->GetValue();
    double dr = 0.0;
    switch (op) {
      case Opcode::kFAdd: dr = da + db; break;
      case Opcode::kFSub: dr = da - db; break;
      case Opcode::kFMul: dr = da * db; break;
      case Opcode::kFDiv: dr = da / db; break;
      default: return nullptr;
    }
    if (std::isnan(dr)) return nullptr;
    return ctx.GetFP(ty, dr);
  }

  return nullptr;
}

const Constant* FoldICmp(CmpPredicate pred, const Value* lhs,
                         const Value* rhs, IRContext& ctx) {
  const auto* ci1 = lhs->As<ConstantInt>();
  const auto* ci2 = rhs->As<ConstantInt>();
  if (ci1 != nullptr && ci2 != nullptr && ci1->GetType() == ci2->GetType() &&
      IsIntTy(ci1->GetType())) {
    const unsigned w = ci1->GetType()->As<IntegerType>()->GetBits();
    const uint64_t mask = MaskOf(w);
    const uint64_t a = ci1->GetValue() & mask;
    const uint64_t b = ci2->GetValue() & mask;
    const int64_t sa = static_cast<int64_t>(Sext(a, w));
    const int64_t sb = static_cast<int64_t>(Sext(b, w));
    switch (pred) {
      case CmpPredicate::kEQ:  return ctx.GetInt1(a == b);
      case CmpPredicate::kNE:  return ctx.GetInt1(a != b);
      case CmpPredicate::kSLT: return ctx.GetInt1(sa < sb);
      case CmpPredicate::kSLE: return ctx.GetInt1(sa <= sb);
      case CmpPredicate::kSGT: return ctx.GetInt1(sa > sb);
      case CmpPredicate::kSGE: return ctx.GetInt1(sa >= sb);
      case CmpPredicate::kULT: return ctx.GetInt1(a < b);
      case CmpPredicate::kULE: return ctx.GetInt1(a <= b);
      case CmpPredicate::kUGT: return ctx.GetInt1(a > b);
      case CmpPredicate::kUGE: return ctx.GetInt1(a >= b);
      default: return nullptr;  // fcmp predicates: not for icmp
    }
  }

  // Pointers: null and identity of the same global decide eq/ne only.
  const auto is_null = [](const Value* v) {
    return v->As<ConstantNullPtr>() != nullptr;
  };
  const auto* g1 = lhs->As<GlobalValue>();
  const auto* g2 = rhs->As<GlobalValue>();
  if (is_null(lhs) || is_null(rhs) || (g1 != nullptr && g2 != nullptr)) {
    bool equal;
    if (is_null(lhs) && is_null(rhs)) {
      equal = true;
    } else if (is_null(lhs) != is_null(rhs)) {
      equal = false;  // a global's address is never null
    } else if (g1 == g2) {
      equal = true;
    } else {
      return nullptr;  // two distinct globals: address order unknown
    }
    switch (pred) {
      case CmpPredicate::kEQ: return ctx.GetInt1(equal);
      case CmpPredicate::kNE: return ctx.GetInt1(!equal);
      default: return nullptr;
    }
  }

  return nullptr;
}

const Constant* FoldFCmp(CmpPredicate pred, const Value* lhs,
                         const Value* rhs, IRContext& ctx) {
  const auto* cf1 = lhs->As<ConstantFP>();
  const auto* cf2 = rhs->As<ConstantFP>();
  if (cf1 == nullptr || cf2 == nullptr || cf1->GetType() != cf2->GetType() ||
      !IsFPTy(cf1->GetType())) {
    return nullptr;
  }
  // IEEE comparisons over the exact double representation (float
  // constants are held exactly): NaN makes ordered predicates false and
  // `une` true — exactly the semantics C++ doubles give.
  const double a = cf1->GetValue();
  const double b = cf2->GetValue();
  switch (pred) {
    case CmpPredicate::kOEQ: return ctx.GetInt1(a == b);
    case CmpPredicate::kUNE: return ctx.GetInt1(a != b);
    case CmpPredicate::kOLT: return ctx.GetInt1(a < b);
    case CmpPredicate::kOLE: return ctx.GetInt1(a <= b);
    case CmpPredicate::kOGT: return ctx.GetInt1(a > b);
    case CmpPredicate::kOGE: return ctx.GetInt1(a >= b);
    default: return nullptr;
  }
}

const Constant* FoldCast(Opcode op, const Value* v, const Type* dest,
                         IRContext& ctx) {
  // A cast of undef is undef.
  if (v->As<ConstantUndef>() != nullptr) return ctx.GetUndef(dest);

  const auto* ci = v->As<ConstantInt>();
  if (ci != nullptr && IsIntTy(ci->GetType())) {
    const auto* src = ci->GetType()->As<IntegerType>();
    const unsigned w = src->GetBits();
    const uint64_t a = ci->GetValue() & MaskOf(w);
    switch (op) {
      case Opcode::kTrunc:
        return ctx.GetInt(dest->As<IntegerType>(), a & MaskOf(dest->As<IntegerType>()->GetBits()));
      case Opcode::kZExt:
        return ctx.GetInt(dest->As<IntegerType>(), a);
      case Opcode::kSExt:
        return ctx.GetInt(dest->As<IntegerType>(),
                          Sext(a, w) & MaskOf(dest->As<IntegerType>()->GetBits()));
      case Opcode::kSIToFP: {
        double r = static_cast<double>(static_cast<int64_t>(Sext(a, w)));
        if (dest->IsFloat()) r = static_cast<double>(static_cast<float>(r));
        return ctx.GetFP(dest, r);
      }
      case Opcode::kUIToFP: {
        double r = static_cast<double>(a);
        if (dest->IsFloat()) r = static_cast<double>(static_cast<float>(r));
        return ctx.GetFP(dest, r);
      }
      case Opcode::kIntToPtr:
        if (a == 0) return ctx.GetNullPtr();
        return nullptr;  // no ConstantExpr form (F15)
      default:
        return nullptr;
    }
  }

  const auto* cf = v->As<ConstantFP>();
  if (cf != nullptr && IsFPTy(cf->GetType())) {
    const double d = cf->GetValue();
    switch (op) {
      case Opcode::kFPTrunc: {
        // Exact representability only: round-trip double→float→double.
        if (std::isnan(d)) return nullptr;
        const float f = static_cast<float>(d);
        if (static_cast<double>(f) != d) return nullptr;
        return ctx.GetFP(dest, static_cast<double>(f));
      }
      case Opcode::kFPExt:
        if (std::isnan(d)) return nullptr;
        return ctx.GetFP(dest, d);  // float ⊂ double: always exact
      case Opcode::kFPToSI:
      case Opcode::kFPToUI: {
        if (std::isnan(d) || std::isinf(d)) return ctx.GetUndef(dest);
        const double t = std::trunc(d);
        const unsigned bits = dest->As<IntegerType>()->GetBits();
        const double limit = std::ldexp(1.0, op == Opcode::kFPToSI
                                                ? static_cast<int>(bits - 1)
                                                : static_cast<int>(bits));
        if (op == Opcode::kFPToSI) {
          if (!(t >= -limit && t < limit)) return ctx.GetUndef(dest);
          return ctx.GetInt(dest->As<IntegerType>(),
                            static_cast<uint64_t>(static_cast<int64_t>(t)));
        }
        if (!(t >= 0 && t < limit)) return ctx.GetUndef(dest);
        return ctx.GetInt(dest->As<IntegerType>(),
                           static_cast<uint64_t>(t));
      }
      default:
        return nullptr;
    }
  }

  // ptrtoint of null folds to zero (any width).
  if (op == Opcode::kPtrToInt && v->As<ConstantNullPtr>() != nullptr) {
    return ctx.GetInt(dest->As<IntegerType>(), 0);
  }

  return nullptr;
}

}  // namespace bcc::ir

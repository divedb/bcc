#pragma once

#include "bcc/ir/instruction.hh"

namespace bcc::ir {

class IRContext;

/// \brief Constant folding core (LLVM's ConstantFold.cpp subset; design:
///        docs/llvm_comparison/opt/simplify/constant-folding.md).
///
/// Each function returns an IRContext-resident constant, or nullptr when
/// the operation must not fold. Semantics:
///  - integer arithmetic computes modulo 2^W (bcc IR has no nsw/nuw —
///    every rewrite valid under wraparound, R2);
///  - division by zero, INT_MIN / -1 and out-of-range shifts fold to
///    `undef` (the source is UB; R5);
///  - FP computes in the operand's precision (float ops in float, double
///    in double — E2); a NaN result never folds (payload is not
///    portable, R3);
///  - `and X, undef` → 0 and `or X, undef` → all-ones are the only undef
///    folds; anything else with an undef operand returns nullptr;
///  - comparisons fold on two constants (fcmp uses IEEE semantics, so a
///    NaN operand folds ordered predicates to false and `une` to true);
///    integer-pointer comparisons only fold eq/ne between null and the
///    same global;
///  - casts fold when the value is exactly representable in the
///    destination (fptrunc round-trips; fptosi/fptoui fold NaN/out-of-
///    range to `undef`).
///
/// Never folds: calls, memory operations, anything with side effects.
const Constant* FoldBinOp(Opcode op, const Value* lhs, const Value* rhs,
                          IRContext& ctx);

/// icmp on two constants (10 predicates; pointers: eq/ne only).
const Constant* FoldICmp(CmpPredicate pred, const Value* lhs,
                         const Value* rhs, IRContext& ctx);

/// fcmp on two constants (kOEQ/kUNE/kOLT/kOLE/kOGT/kOGE).
const Constant* FoldFCmp(CmpPredicate pred, const Value* lhs,
                         const Value* rhs, IRContext& ctx);

/// The 11 casts (`trunc` .. `inttoptr`); \p dest is the destination type.
const Constant* FoldCast(Opcode op, const Value* v, const Type* dest,
                         IRContext& ctx);

}  // namespace bcc::ir

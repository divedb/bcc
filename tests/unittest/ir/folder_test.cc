#include <cmath>
#include <cstdint>

#include <gtest/gtest.h>

#include "bcc/ir/folder.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/ir_builder.hh"
#include "bcc/ir/module.hh"

namespace bcc::ir {
namespace {

/// Step 0.4 (Wave 0): the constant folding core — every opcode × the
/// boundary values that matter (INT_MIN, width edges, NaN, ±0), the
/// "must not fold" rules (NaN results, undef conservatism), and the
/// IRBuilder folding variants. Semantics table:
/// docs/llvm_comparison/opt/simplify/constant-folding.md §3.3.
class FolderTest : public ::testing::Test {
 protected:
  Module module_;
  IRContext& ctx_ = module_.GetContext();

  const ConstantInt* AsInt(const Constant* c) { return c->As<ConstantInt>(); }
  const ConstantFP* AsFP(const Constant* c) { return c->As<ConstantFP>(); }
  const ConstantUndef* AsUndef(const Constant* c) {
    return c->As<ConstantUndef>();
  }
};

//===----------------------------------------------------------------------===//
// Integer binary operators (mod 2^W; UB folds to undef).
//===----------------------------------------------------------------------===//

TEST_F(FolderTest, IntArithmeticWraps) {
  const auto i8 = ctx_.GetInt8Type();
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kAdd, ctx_.GetInt8(200),
                            ctx_.GetInt8(100), ctx_))
                ->GetValue(),
            44u);  // 300 mod 256
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kSub, ctx_.GetInt8(0), ctx_.GetInt8(1),
                            ctx_))
                ->GetValue(),
            255u);  // -1 as u8
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kMul, ctx_.GetInt32(0x10000),
                            ctx_.GetInt32(0x10000), ctx_))
                ->GetValue(),
            0u);  // 2^32 mod 2^32
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kAnd, ctx_.GetInt32(0xF0),
                            ctx_.GetInt32(0x0F), ctx_))
                ->GetValue(),
            0u);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kOr, ctx_.GetInt32(0xF0),
                            ctx_.GetInt32(0x0F), ctx_))
                ->GetValue(),
            0xFFu);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kXor, ctx_.GetInt32(0xFF),
                            ctx_.GetInt32(0xFF), ctx_))
                ->GetValue(),
            0u);
}

TEST_F(FolderTest, IntDivisionAndRemainder) {
  const auto i32 = ctx_.GetInt32Type();
  // 7 / -2 = -3 (truncated), as raw i32 (-2 = 0xFFFFFFFE).
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kSDiv, ctx_.GetInt32(7),
                            ctx_.GetInt32(0xFFFFFFFEu), ctx_))
                ->GetValue(),
            0xFFFFFFFDu);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kUDiv, ctx_.GetInt32(0xFFFFFFFCu),
                            ctx_.GetInt32(4), ctx_))
                ->GetValue(),
            0x3FFFFFFFu);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kSRem, ctx_.GetInt32(7),
                            ctx_.GetInt32(3), ctx_))
                ->GetValue(),
            1u);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kURem, ctx_.GetInt32(0xFFFFFFFCu),
                            ctx_.GetInt32(4), ctx_))
                ->GetValue(),
            0u);
}

TEST_F(FolderTest, IntShifts) {
  const auto i32 = ctx_.GetInt32Type();
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kShl, ctx_.GetInt32(1),
                            ctx_.GetInt32(31), ctx_))
                ->GetValue(),
            0x80000000u);
  // Arithmetic shift of the sign bit fills ones.
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kAShr, ctx_.GetInt32(0x80000000u),
                            ctx_.GetInt32(31), ctx_))
                ->GetValue(),
            0xFFFFFFFFu);
  // Logical shift fills zeros.
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kLShr, ctx_.GetInt32(0x80000000u),
                            ctx_.GetInt32(31), ctx_))
                ->GetValue(),
            1u);
}

TEST_F(FolderTest, UndefinedOperationsFoldToUndef) {
  const auto i32 = ctx_.GetInt32Type();
  for (Opcode op :
       {Opcode::kSDiv, Opcode::kUDiv, Opcode::kSRem, Opcode::kURem}) {
    EXPECT_TRUE(AsUndef(FoldBinOp(op, ctx_.GetInt32(1), ctx_.GetInt32(0),
                                  ctx_)) != nullptr)
        << "division by zero must fold to undef";
  }
  // INT_MIN / -1 (and srem) overflow: undef (R5).
  EXPECT_TRUE(AsUndef(FoldBinOp(Opcode::kSDiv, ctx_.GetInt32(0x80000000u),
                                ctx_.GetInt32(0xFFFFFFFFu), ctx_)) != nullptr);
  EXPECT_TRUE(AsUndef(FoldBinOp(Opcode::kSRem, ctx_.GetInt32(0x80000000u),
                                ctx_.GetInt32(0xFFFFFFFFu), ctx_)) != nullptr);
  // Shift amount >= width: undef.
  EXPECT_TRUE(AsUndef(FoldBinOp(Opcode::kShl, ctx_.GetInt8(1),
                                ctx_.GetInt8(8), ctx_)) != nullptr);
}

TEST_F(FolderTest, MixedWidthsAndNonConstantsDoNotFold) {
  const Value* load = nullptr;  // any non-constant works
  const auto i32 = ctx_.GetInt32Type();
  Function* f = module_.CreateFunction(
      "f", ctx_.GetFunctionType(ctx_.GetInt32Type(), {i32}, false),
      Linkage::kExternal);
  BasicBlock* entry =
      f->AppendBlock(std::make_unique<BasicBlock>("entry"));
  IRBuilder b(ctx_);
  b.SetInsertPoint(entry);
  b.SetAllocaBlock(entry);
  load = b.CreateLoad(i32, b.CreateAlloca(i32, 4, "a"), 4);

  EXPECT_EQ(FoldBinOp(Opcode::kAdd, load, ctx_.GetInt32(1), ctx_),
            nullptr);
  // i32 + i8: not the same constant kind pair the folder matches.
  EXPECT_EQ(FoldBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt8(1), ctx_),
            nullptr);
  // FP opcode on integer constants: not foldable.
  EXPECT_EQ(FoldBinOp(Opcode::kFAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), ctx_),
            nullptr);
}

//===----------------------------------------------------------------------===//
// Undef rules (§3.2): and→0, or→all-ones, everything else conservative.
//===----------------------------------------------------------------------===//

TEST_F(FolderTest, UndefMixtures) {
  const auto i8 = ctx_.GetInt8Type();
  const Value* u = ctx_.GetUndef(i8);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kAnd, u, ctx_.GetInt8(0xF0), ctx_))
                ->GetValue(),
            0u);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kAnd, ctx_.GetInt8(0xF0), u, ctx_))
                ->GetValue(),
            0u);
  EXPECT_EQ(AsInt(FoldBinOp(Opcode::kOr, u, ctx_.GetInt8(0xF0), ctx_))
                ->GetValue(),
            0xFFu);
  EXPECT_EQ(FoldBinOp(Opcode::kAdd, u, ctx_.GetInt8(1), ctx_), nullptr);
  EXPECT_EQ(
      FoldBinOp(Opcode::kFAdd, ctx_.GetUndef(ctx_.GetFloatType()),
                ctx_.GetFP(ctx_.GetFloatType(), 1.0), ctx_),
      nullptr);
}

//===----------------------------------------------------------------------===//
// FP arithmetic (operand precision; NaN results never fold).
//===----------------------------------------------------------------------===//

TEST_F(FolderTest, X87ConstantIdentityAndFolding) {
  const auto* ty = ctx_.GetX86FP80Type();
  const auto* one = ctx_.GetFP(ty, 1.0L);
  const auto* eps = ctx_.GetFP(ty, 0x1p-63L);
  const auto* next = ctx_.GetFP(ty, 1.0L + 0x1p-63L);
  EXPECT_NE(one, next);
  EXPECT_NE(one, ctx_.GetFP(ty, 2.0L));
  EXPECT_NE(ctx_.GetFP(ty, 0.0L), ctx_.GetFP(ty, -0.0L));
  EXPECT_EQ(FoldBinOp(Opcode::kFAdd, one, eps, ctx_), next);
  EXPECT_EQ(FoldBinOp(Opcode::kFSub, next, one, ctx_), eps);
  EXPECT_EQ(FoldBinOp(Opcode::kFDiv, one, ctx_.GetFP(ty, 3), ctx_),
            ctx_.GetFP(ty, 1.0L / 3));
  EXPECT_EQ(FoldFCmp(CmpPredicate::kOGT, next, one, ctx_), ctx_.GetInt1(true));
  EXPECT_EQ(FoldCast(Opcode::kFPTrunc, next, ctx_.GetDoubleType(), ctx_),
            nullptr);
  const auto* wide = ctx_.GetFP(ty, 18446744073709551615.0L);
  const auto* bits = ctx_.GetInt64(UINT64_MAX);
  EXPECT_EQ(FoldCast(Opcode::kUIToFP, bits, ty, ctx_), wide);
  EXPECT_EQ(FoldCast(Opcode::kFPToUI, wide, ctx_.GetInt64Type(), ctx_), bits);
}

TEST_F(FolderTest, FPArithmetic) {
  const auto f64 = ctx_.GetDoubleType();
  EXPECT_DOUBLE_EQ(
      AsFP(FoldBinOp(Opcode::kFAdd, ctx_.GetFP(f64, 1.5),
                     ctx_.GetFP(f64, 2.5), ctx_))
          ->GetValue(),
      4.0);
  EXPECT_DOUBLE_EQ(
      AsFP(FoldBinOp(Opcode::kFSub, ctx_.GetFP(f64, 1.0),
                     ctx_.GetFP(f64, 2.0), ctx_))
          ->GetValue(),
      -1.0);
  EXPECT_DOUBLE_EQ(
      AsFP(FoldBinOp(Opcode::kFMul, ctx_.GetFP(f64, 2.0),
                     ctx_.GetFP(f64, 3.5), ctx_))
          ->GetValue(),
      7.0);
  EXPECT_DOUBLE_EQ(
      AsFP(FoldBinOp(Opcode::kFDiv, ctx_.GetFP(f64, 1.0),
                     ctx_.GetFP(f64, 0.0), ctx_))
          ->GetValue(),
      std::numeric_limits<double>::infinity());  // inf folds (not NaN)
}

TEST_F(FolderTest, FloatArithmeticUsesFloatPrecision) {
  const auto f32 = ctx_.GetFloatType();
  // 0.1f + 0.2f in *float* precision is not 0.1 + 0.2 in double.
  const double expected =
      static_cast<double>(0.1f + 0.2f);  // float math, then widened
  EXPECT_DOUBLE_EQ(
      AsFP(FoldBinOp(Opcode::kFAdd, ctx_.GetFP(f32, 0.1f),
                     ctx_.GetFP(f32, 0.2f), ctx_))
          ->GetValue(),
      expected);
  EXPECT_NE(expected, 0.1 + 0.2);
}

TEST_F(FolderTest, NaNResultsDoNotFold) {
  const auto f64 = ctx_.GetDoubleType();
  EXPECT_EQ(FoldBinOp(Opcode::kFDiv, ctx_.GetFP(f64, 0.0),
                      ctx_.GetFP(f64, 0.0), ctx_),
            nullptr);
  EXPECT_EQ(FoldBinOp(Opcode::kFSub, ctx_.GetFP(f64, INFINITY),
                      ctx_.GetFP(f64, INFINITY), ctx_),
            nullptr);
}

//===----------------------------------------------------------------------===//
// Comparisons.
//===----------------------------------------------------------------------===//

TEST_F(FolderTest, ICmpSignedAndUnsigned) {
  const auto i8 = ctx_.GetInt8Type();
  // 0xFF as i8: -1 signed, 255 unsigned.
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kSLT, ctx_.GetInt8(0xFF),
                             ctx_.GetInt8(0), ctx_))
                  ->GetValue() != 0);
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kULT, ctx_.GetInt8(0xFF),
                             ctx_.GetInt8(0), ctx_))
                  ->GetValue() == 0);
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kEQ, ctx_.GetInt32(7),
                             ctx_.GetInt32(7), ctx_))
                  ->GetValue() != 0);
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kSGE, ctx_.GetInt32(-5),
                             ctx_.GetInt32(-6), ctx_))
                  ->GetValue() != 0);
}

TEST_F(FolderTest, ICmpPointers) {
  Function* g = module_.CreateFunction(
      "g", ctx_.GetFunctionType(ctx_.GetInt32Type(), {}, false),
      Linkage::kExternal);
  const Value* null = ctx_.GetNullPtr();
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kEQ, null, null, ctx_))
                  ->GetValue() != 0);
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kNE, null, g, ctx_))
                  ->GetValue() != 0);
  EXPECT_TRUE(AsInt(FoldICmp(CmpPredicate::kEQ, g, g, ctx_))
                  ->GetValue() != 0);
  // Distinct globals and ordered predicates on pointers: not foldable.
  Function* h = module_.CreateFunction(
      "h", ctx_.GetFunctionType(ctx_.GetInt32Type(), {}, false),
      Linkage::kExternal);
  EXPECT_EQ(FoldICmp(CmpPredicate::kEQ, g, h, ctx_), nullptr);
  EXPECT_EQ(FoldICmp(CmpPredicate::kSLT, g, g, ctx_), nullptr);
}

TEST_F(FolderTest, FCmpIEEE) {
  const auto f64 = ctx_.GetDoubleType();
  const auto nan = ctx_.GetFP(f64, std::nan(""));
  EXPECT_TRUE(AsInt(FoldFCmp(CmpPredicate::kOEQ, ctx_.GetFP(f64, 1.0),
                             ctx_.GetFP(f64, 1.0), ctx_))
                  ->GetValue() != 0);
  // -0.0 == 0.0 under IEEE.
  EXPECT_TRUE(AsInt(FoldFCmp(CmpPredicate::kOEQ, ctx_.GetFP(f64, -0.0),
                             ctx_.GetFP(f64, 0.0), ctx_))
                  ->GetValue() != 0);
  // NaN: ordered predicates false, une true.
  EXPECT_TRUE(AsInt(FoldFCmp(CmpPredicate::kOLT, nan,
                             ctx_.GetFP(f64, 1.0), ctx_))
                  ->GetValue() == 0);
  EXPECT_TRUE(
      AsInt(FoldFCmp(CmpPredicate::kUNE, nan, nan, ctx_))->GetValue() != 0);
  EXPECT_TRUE(AsInt(FoldFCmp(CmpPredicate::kOGT, ctx_.GetFP(f64, 2.0),
                             ctx_.GetFP(f64, 1.0), ctx_))
                  ->GetValue() != 0);
}

//===----------------------------------------------------------------------===//
// Casts.
//===----------------------------------------------------------------------===//

TEST_F(FolderTest, IntCasts) {
  EXPECT_EQ(AsInt(FoldCast(Opcode::kTrunc, ctx_.GetInt32(0x1234),
                           ctx_.GetInt8Type(), ctx_))
                ->GetValue(),
            0x34u);
  EXPECT_EQ(AsInt(FoldCast(Opcode::kZExt, ctx_.GetInt8(0xFF),
                           ctx_.GetInt32Type(), ctx_))
                ->GetValue(),
            0xFFu);
  EXPECT_EQ(AsInt(FoldCast(Opcode::kSExt, ctx_.GetInt8(0xFF),
                           ctx_.GetInt32Type(), ctx_))
                ->GetValue(),
            0xFFFFFFFFu);
}

TEST_F(FolderTest, IntToFPAndBack) {
  const auto f64 = ctx_.GetDoubleType();
  EXPECT_DOUBLE_EQ(
      AsFP(FoldCast(Opcode::kSIToFP, ctx_.GetInt32(-3), f64, ctx_))
          ->GetValue(),
      -3.0);
  EXPECT_DOUBLE_EQ(
      AsFP(FoldCast(Opcode::kUIToFP, ctx_.GetInt32(0xFFFFFFFFu), f64, ctx_))
          ->GetValue(),
      4294967295.0);
  EXPECT_EQ(AsInt(FoldCast(Opcode::kFPToSI, ctx_.GetFP(f64, 2.5),
                           ctx_.GetInt32Type(), ctx_))
                ->GetValue(),
            2u);  // fptosi rounds toward zero
  EXPECT_EQ(AsInt(FoldCast(Opcode::kFPToUI, ctx_.GetFP(f64, 2.9),
                           ctx_.GetInt32Type(), ctx_))
                ->GetValue(),
            2u);
}

TEST_F(FolderTest, OutOfRangeFPToIntIsUndef) {
  const auto f64 = ctx_.GetDoubleType();
  EXPECT_TRUE(AsUndef(FoldCast(Opcode::kFPToSI,
                               ctx_.GetFP(f64, std::nan("")),
                               ctx_.GetInt32Type(), ctx_)) != nullptr);
  EXPECT_TRUE(AsUndef(FoldCast(Opcode::kFPToSI, ctx_.GetFP(f64, 1e300),
                               ctx_.GetInt32Type(), ctx_)) != nullptr);
  EXPECT_TRUE(AsUndef(FoldCast(Opcode::kFPToUI, ctx_.GetFP(f64, -1.0),
                               ctx_.GetInt32Type(), ctx_)) != nullptr);
}

TEST_F(FolderTest, FPCastExactness) {
  const auto f32 = ctx_.GetFloatType();
  const auto f64 = ctx_.GetDoubleType();
  // fptrunc: only exactly representable values fold.
  EXPECT_DOUBLE_EQ(
      AsFP(FoldCast(Opcode::kFPTrunc, ctx_.GetFP(f64, 0.5), f32, ctx_))
          ->GetValue(),
      0.5);
  EXPECT_EQ(FoldCast(Opcode::kFPTrunc, ctx_.GetFP(f64, 0.1), f32, ctx_),
            nullptr);  // 0.1 is not a float
  // NaN never folds through fptrunc/fpext (payload).
  EXPECT_EQ(FoldCast(Opcode::kFPTrunc,
                     ctx_.GetFP(f64, std::nan("")), f32, ctx_),
            nullptr);
  EXPECT_EQ(FoldCast(Opcode::kFPExt,
                     ctx_.GetFP(f32, std::nan("")), f64, ctx_),
            nullptr);
  // fpext is always exact for finite values.
  EXPECT_DOUBLE_EQ(
      AsFP(FoldCast(Opcode::kFPExt, ctx_.GetFP(f32, 0.1f), f64, ctx_))
          ->GetValue(),
      0.1f);
}

TEST_F(FolderTest, PtrAndUndefCasts) {
  EXPECT_EQ(AsInt(FoldCast(Opcode::kPtrToInt, ctx_.GetNullPtr(),
                           ctx_.GetInt64Type(), ctx_))
                ->GetValue(),
            0u);
  EXPECT_TRUE(FoldCast(Opcode::kIntToPtr, ctx_.GetInt64(0),
                       ctx_.GetPointerType(), ctx_)
                  ->As<ConstantNullPtr>() != nullptr);
  EXPECT_EQ(FoldCast(Opcode::kIntToPtr, ctx_.GetInt64(0x1000),
                     ctx_.GetPointerType(), ctx_),
            ctx_.GetIntToPtr(ctx_.GetInt64(0x1000)));
  // A cast of undef stays undef.
  EXPECT_TRUE(AsUndef(FoldCast(Opcode::kTrunc, ctx_.GetUndef(
                                                   ctx_.GetInt32Type()),
                               ctx_.GetInt8Type(), ctx_)) != nullptr);
}

//===----------------------------------------------------------------------===//
// IRBuilder folding variants.
//===----------------------------------------------------------------------===//

TEST_F(FolderTest, BuilderFoldedVariants) {
  Function* f = module_.CreateFunction(
      "f", ctx_.GetFunctionType(ctx_.GetInt32Type(), {}, false),
      Linkage::kExternal);
  BasicBlock* entry =
      f->AppendBlock(std::make_unique<BasicBlock>("entry"));
  IRBuilder b(ctx_);
  b.SetInsertPoint(entry);
  b.SetAllocaBlock(entry);

  // Constant operands fold to a constant (no instruction created).
  const Value* folded = b.CreateFoldedBinOp(Opcode::kAdd, ctx_.GetInt32(1),
                                            ctx_.GetInt32(2));
  ASSERT_TRUE(folded->As<ConstantInt>() != nullptr);
  EXPECT_EQ(folded->As<ConstantInt>()->GetValue(), 3u);
  EXPECT_EQ(entry->Size(), 0u);  // nothing appended

  // Non-constant operands create the instruction as before.
  const Value* a = b.CreateAlloca(ctx_.GetInt32Type(), 4, "a");
  const Value* one = ctx_.GetInt32(1);
  const Value* inst =
      b.CreateFoldedBinOp(Opcode::kAdd,
                           b.CreateLoad(ctx_.GetInt32Type(), a, 4), one);
  EXPECT_TRUE(inst->As<Instruction>() != nullptr);

  // Casts and comparisons fold too.
  const Value* c = b.CreateFoldedCast(Opcode::kSExt, ctx_.GetInt8(-1),
                                      ctx_.GetInt32Type());
  ASSERT_TRUE(c->As<ConstantInt>() != nullptr);
  EXPECT_EQ(c->As<ConstantInt>()->GetValue(), 0xFFFFFFFFu);
  const Value* cmp =
      b.CreateFoldedICmp(CmpPredicate::kSLT, ctx_.GetInt8(-1),
                         ctx_.GetInt8(0));
  ASSERT_TRUE(cmp->As<ConstantInt>() != nullptr);
  EXPECT_NE(cmp->As<ConstantInt>()->GetValue(), 0u);
}

}  // namespace
}  // namespace bcc::ir

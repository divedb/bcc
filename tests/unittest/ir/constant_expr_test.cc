#include <gtest/gtest.h>

#include <sstream>
#include <stdexcept>

#include "bcc/ir/folder.hh"
#include "bcc/ir/ir_printer.hh"
#include "bcc/ir/verifier.hh"

namespace bcc::ir {
namespace {

class ConstantExprTest : public ::testing::Test {
 protected:
  Module module;
  IRContext& ctx = module.GetContext();
  const IntegerType* i32 = ctx.GetInt32Type();
  const IntegerType* i64 = ctx.GetInt64Type();

  GlobalVariable* Global(const char* name, const Type* type,
                         const Constant* init = nullptr) {
    return module.CreateGlobal(name, type, init, Linkage::kExternal, false, 8);
  }
};

TEST_F(ConstantExprTest, InternsByOpcodeTypesAndOrderedOperands) {
  auto* a = Global("a", i32);
  auto* b = Global("b", i32);
  auto* one = ctx.GetInt64(1);
  auto* gep = ctx.GetGEP(i32, a, {one});
  ASSERT_NE(gep->As<ConstantExpr>(), nullptr);
  EXPECT_EQ(gep->As<ConstantExpr>()->GetOpcode(), Opcode::kGEP);
  EXPECT_EQ(gep->As<ConstantExpr>()->GetSourceType(), i32);
  EXPECT_EQ(gep, ctx.GetGEP(i32, a, {one}));
  EXPECT_TRUE(a->HasOneUse());
  EXPECT_EQ(a->UseBegin()->GetUser(), gep);
  EXPECT_NE(gep, ctx.GetGEP(i64, a, {one}));
  EXPECT_NE(gep, ctx.GetGEP(i32, b, {one}));
  EXPECT_NE(gep, ctx.GetGEP(i32, a, {ctx.GetInt32(1)}));
  auto* array = ctx.GetArrayType(i32, 4);
  auto* zero = ctx.GetInt64(0);
  EXPECT_NE(ctx.GetGEP(array, a, {zero, one}),
            ctx.GetGEP(array, a, {one, zero}));
  EXPECT_NE(ctx.GetPtrToInt(gep, i32), ctx.GetPtrToInt(gep, i64));
  EXPECT_EQ(ctx.GetPtrToInt(gep, i64),
            FoldCast(Opcode::kPtrToInt, gep, i64, ctx));
  EXPECT_EQ(FoldICmp(CmpPredicate::kEQ, gep, ctx.GetNullPtr(), ctx), nullptr);
}

TEST_F(ConstantExprTest, FoldsTrivialCasesBeforeInterning) {
  auto* a = Global("a", i32);
  EXPECT_EQ(ctx.GetGEP(i32, a, {ctx.GetInt32(0)}), a);
  EXPECT_TRUE(a->UseEmpty());
  EXPECT_EQ(ctx.GetIntToPtr(ctx.GetInt64(0)), ctx.GetNullPtr());
  EXPECT_EQ(ctx.GetPtrToInt(ctx.GetNullPtr(), i32), ctx.GetInt32(0));
  EXPECT_EQ(ctx.GetIntToPtr(ctx.GetUndef(i64)),
            ctx.GetUndef(ctx.GetPointerType()));
  EXPECT_EQ(ctx.GetIntToPtr(ctx.GetInt64(12)),
            ctx.GetIntToPtr(ctx.GetInt64(12)));
}

TEST_F(ConstantExprTest, RebuildsNestedUsersAndMergesWithExistingExpression) {
  auto* a = Global("a", i32);
  auto* b = Global("b", i32);
  const auto* index = ctx.GetInt64(2);
  const auto* first = ctx.GetGEP(i32, a, {index});
  const auto* second = ctx.GetGEP(i32, b, {index});
  auto* p = Global("p", ctx.GetPointerType(), first);
  auto* n = Global("n", i64, ctx.GetPtrToInt(first, i64));
  const auto* merged = ctx.GetPtrToInt(second, i64);
  a->ReplaceAllUsesWith(b);
  EXPECT_TRUE(a->UseEmpty());
  EXPECT_EQ(p->GetInitializer(), second);
  EXPECT_EQ(n->GetInitializer(), merged);
  EXPECT_TRUE(b->HasOneUse());
  EXPECT_EQ(index->GetNumUses(), 1u);
  EXPECT_EQ(ctx.GetGEP(i32, b, {index}), second);
  EXPECT_EQ(ctx.GetGEP(i32, a, {index})->GetOperand(0), a);
  EXPECT_TRUE(VerifyModule(module).empty());
}

TEST_F(ConstantExprTest, RebuildsRepeatedIndicesAndFoldsToBase) {
  auto* array = ctx.GetArrayType(i32, 8);
  auto* a = Global("a", array);
  auto* index = ctx.GetInt64(1);
  auto* p =
      Global("p", ctx.GetPointerType(), ctx.GetGEP(array, a, {index, index}));
  ASSERT_EQ(index->GetNumUses(), 2u);
  index->ReplaceAllUsesWith(ctx.GetInt64(0));
  EXPECT_TRUE(index->UseEmpty());
  EXPECT_EQ(p->GetInitializer(), a);
  EXPECT_TRUE(a->HasOneUse());
}

TEST_F(ConstantExprTest, RejectsInvalidOperandsAndCycles) {
  auto* a = Global("a", i32);
  const auto* one = ctx.GetInt32(1);
  const auto* addr = ctx.GetGEP(i32, a, {one});
  EXPECT_THROW(ctx.GetGEP(i32, a, {one, one}), std::invalid_argument);
  EXPECT_THROW(ctx.GetGEP(i32, a, {a}), std::invalid_argument);
  EXPECT_THROW(ctx.GetIntToPtr(a), std::invalid_argument);
  EXPECT_THROW(ctx.GetPtrToInt(one, i32), std::invalid_argument);
  EXPECT_THROW(a->UseBegin()->GetUser()->SetOperand(0, ctx.GetNullPtr()),
               std::logic_error);
  EXPECT_THROW(a->ReplaceAllUsesWith(addr), std::invalid_argument);
  EXPECT_EQ(ctx.GetGEP(i32, a, {one}), addr);
  EXPECT_EQ(addr->GetOperand(0), a);
}

TEST_F(ConstantExprTest, PrintsNestedAddressConstants) {
  auto* a = Global("a", i32);
  auto* addr = ctx.GetGEP(i32, a, {ctx.GetInt64(3)});
  Global("bits", i64, ctx.GetPtrToInt(addr, i64));
  Global("ptr", ctx.GetPointerType(), ctx.GetIntToPtr(ctx.GetInt64(123)));
  std::ostringstream os;
  IRPrinter(os).Print(module);
  EXPECT_NE(
      os.str().find("ptrtoint (ptr getelementptr (i32, ptr @a, i64 3) to i64)"),
      std::string::npos);
  EXPECT_NE(os.str().find("inttoptr (i64 123 to ptr)"), std::string::npos);
}

}  // namespace
}  // namespace bcc::ir

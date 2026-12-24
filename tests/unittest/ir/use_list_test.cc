#include <memory>

#include <gtest/gtest.h>

#include "bcc/ir/function.hh"
#include "bcc/ir/ir_builder.hh"
#include "bcc/ir/module.hh"

namespace bcc::ir {
namespace {

/// Step 0.1 fixtures: def-use edges in both directions — UseEmpty
/// transitions, use-list iteration, RAUW on instructions/constants/blocks,
/// DropAllReferences, and operand-vector growth (relinking around
/// relocation). Destruction discipline is exercised by the fixture's
/// Module teardown (debug asserts fire in Debug builds; RelWithDebInfo
/// defines NDEBUG).
class UseListTest : public ::testing::Test {
 protected:
  Module module_;
  IRContext& ctx_ = module_.GetContext();

  Function* MakeFunction(const char* name, const Type* ret) {
    return module_.CreateFunction(
        name, ctx_.GetFunctionType(ret, {}, false), Linkage::kExternal);
  }

  BasicBlock* AddEntry(Function* f) {
    return f->AppendBlock(std::make_unique<BasicBlock>("entry"));
  }

  IRBuilder MakeBuilder(Function* f, BasicBlock* entry) {
    IRBuilder b(ctx_);
    b.SetInsertPoint(entry);
    b.SetAllocaBlock(entry);
    return b;
  }

  static unsigned CountUses(const Value* v) {
    unsigned n = 0;
    for (const Use* u = v->UseBegin(); u != nullptr; u = u->GetNext()) ++n;
    return n;
  }
};

TEST_F(UseListTest, GlobalInitializerTracksReplacementAndRemoval) {
  auto* g = module_.CreateGlobal("g", ctx_.GetInt32Type(), nullptr,
                                 Linkage::kInternal, false, 4);
  User* user = g->As<User>();
  ASSERT_NE(user, nullptr);
  EXPECT_EQ(user->GetNumOperands(), 0u);
  const auto* one = ctx_.GetInt32(1);
  const auto* two = ctx_.GetInt32(2);
  g->SetInitializer(one);
  ASSERT_EQ(user->GetNumOperands(), 1u);
  ASSERT_EQ(one->UseBegin(), &user->GetOperandUse(0));
  EXPECT_EQ(one->UseBegin()->GetUser(), g);
  EXPECT_EQ(one->UseBegin()->GetUser()->As<Instruction>(), nullptr);

  one->ReplaceAllUsesWith(two);
  EXPECT_TRUE(one->UseEmpty());
  EXPECT_EQ(g->GetInitializer(), two);
  g->SetInitializer(one);
  EXPECT_TRUE(two->UseEmpty());
  g->SetInitializer(nullptr);
  EXPECT_TRUE(g->IsDeclaration());
  EXPECT_TRUE(one->UseEmpty());
  EXPECT_EQ(user->GetNumOperands(), 0u);
  g->SetInitializer(two);
  module_.EraseGlobal(g);
  EXPECT_TRUE(two->UseEmpty());
}

TEST_F(UseListTest, NestedAggregatesTrackSymbolUses) {
  auto* f = MakeFunction("f", ctx_.GetVoidType());
  auto* other = MakeFunction("other", ctx_.GetVoidType());
  auto* row = ctx_.GetArrayType(ctx_.GetPointerType(), 2);
  auto* table = ctx_.GetArrayType(row, 1);
  auto* pair = ctx_.GetAggregate(row, {f, f});
  auto* init = ctx_.GetAggregate(table, {pair});
  auto* global = module_.CreateGlobal("table", table, init, Linkage::kInternal,
                                      true, 8);
  ASSERT_EQ(f->GetNumUses(), 2u);
  EXPECT_EQ(f->UseBegin()->GetUser(), pair);
  ASSERT_TRUE(pair->HasOneUse());
  EXPECT_EQ(pair->UseBegin()->GetUser(), init);
  ASSERT_TRUE(init->HasOneUse());
  EXPECT_EQ(init->UseBegin()->GetUser(), global);

  f->ReplaceAllUsesWith(other);
  EXPECT_TRUE(f->UseEmpty());
  EXPECT_EQ(other->GetNumUses(), 2u);
  EXPECT_EQ(pair->GetElements()[0], other);
  EXPECT_EQ(pair->GetElements()[1], other);
  module_.EraseFunction(f);
}

TEST_F(UseListTest, RemovingFinalPhiPairUnlinksBothOperands) {
  auto* f = MakeFunction("f", ctx_.GetInt32Type());
  auto* block = AddEntry(f);
  EXPECT_EQ(block->As<User>(), nullptr);
  PhiNode phi(ctx_.GetInt32Type());
  User* user = phi.As<User>();
  ASSERT_NE(user, nullptr);
  const auto* v = ctx_.GetInt32(10);
  phi.AddIncoming(v, block);
  phi.AddIncoming(v, block);
  EXPECT_EQ(user->GetNumOperands(), 4u);
  phi.RemoveIncomingValue(1u);
  EXPECT_EQ(v->GetNumUses(), 1u);
  EXPECT_EQ(block->GetNumUses(), 1u);
  EXPECT_EQ(v->UseBegin(), &user->GetOperandUse(0));
  EXPECT_EQ(block->UseBegin(), &user->GetOperandUse(1));
  phi.RemoveIncomingValue(0u);
  EXPECT_TRUE(v->UseEmpty());
  EXPECT_TRUE(block->UseEmpty());
}

TEST_F(UseListTest, UseEmptyTransitionsAndIteration) {
  auto* f = MakeFunction("f", ctx_.GetVoidType());
  auto* entry = AddEntry(f);
  IRBuilder b = MakeBuilder(f, entry);
  const IntegerType* i32 = ctx_.GetInt32Type();

  auto* slot = b.CreateAlloca(i32, 4, "slot");
  EXPECT_TRUE(slot->UseEmpty());

  b.CreateStore(ctx_.GetInt32(7), slot, 4);
  auto* ld = b.CreateLoad(i32, slot, 4, "v");
  EXPECT_FALSE(slot->UseEmpty());
  EXPECT_EQ(CountUses(slot), 2u);

  // Most recently linked use is the head: the load's pointer operand.
  const Use* head = slot->UseBegin();
  ASSERT_NE(head, nullptr);
  EXPECT_EQ(head->GetUser(), ld);
  EXPECT_EQ(head->GetOperandIndex(), 0u);
  EXPECT_EQ(head->Get(), slot);

  // The store's pointer operand (index 1) is the other list entry.
  const Use* second = head->GetNext();
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(second->GetOperandIndex(), 1u);
  EXPECT_EQ(second->GetNext(), nullptr);

  b.CreateRetVoid();
}

TEST_F(UseListTest, ReplaceAllUsesWithRewritesOperands) {
  auto* f = MakeFunction("g", ctx_.GetInt32Type());
  auto* entry = AddEntry(f);
  IRBuilder b = MakeBuilder(f, entry);
  const IntegerType* i32 = ctx_.GetInt32Type();

  auto* a1 = b.CreateAlloca(i32, 4, "a1");
  auto* a2 = b.CreateAlloca(i32, 4, "a2");
  auto* st = b.CreateStore(ctx_.GetInt32(7), a1, 4);
  auto* ld = b.CreateLoad(i32, a1, 4, "v");

  a1->ReplaceAllUsesWith(a2);
  EXPECT_EQ(st->GetPointer(), a2);
  EXPECT_EQ(ld->GetPointer(), a2);
  EXPECT_TRUE(a1->UseEmpty());
  EXPECT_FALSE(a2->UseEmpty());

  // RAUW on constants (uniqued and immortal — allowed, nothing special).
  auto* one = ctx_.GetInt32(1);
  auto* two = ctx_.GetInt32(2);
  auto* inc = b.CreateBinOp(Opcode::kAdd, ld, one, "inc");
  one->ReplaceAllUsesWith(two);
  EXPECT_EQ(inc->GetRHS(), two);
  EXPECT_TRUE(one->UseEmpty());
  EXPECT_FALSE(two->UseEmpty());

  auto* ret = b.CreateRet(inc);
  EXPECT_FALSE(inc->UseEmpty());

  // RAUW with `to == this` is a no-op.
  inc->ReplaceAllUsesWith(inc);
  EXPECT_FALSE(inc->UseEmpty());
  EXPECT_EQ(ret->GetReturnValue(), inc);
}

TEST_F(UseListTest, DropAllReferencesUnlinksOperands) {
  auto* f = MakeFunction("h", ctx_.GetInt32Type());
  auto* entry = AddEntry(f);
  IRBuilder b = MakeBuilder(f, entry);

  auto* one = ctx_.GetInt32(1);
  auto* two = ctx_.GetInt32(2);
  auto* add = b.CreateBinOp(Opcode::kAdd, one, two, "c");
  EXPECT_FALSE(one->UseEmpty());
  EXPECT_FALSE(two->UseEmpty());

  add->DropAllReferences();
  EXPECT_TRUE(one->UseEmpty());
  EXPECT_TRUE(two->UseEmpty());
  // Operands stay readable (detach keeps the value pointer).
  EXPECT_EQ(add->GetLHS(), one);
  EXPECT_EQ(add->GetRHS(), two);

  // Idempotent.
  add->DropAllReferences();
  EXPECT_TRUE(one->UseEmpty());

  b.CreateRet(add);
}

TEST_F(UseListTest, RauwOnBasicBlockRetargetsBranch) {
  auto* f = MakeFunction("k", ctx_.GetVoidType());
  auto* entry = f->AppendBlock(std::make_unique<BasicBlock>("entry"));
  f->AppendBlock(std::make_unique<BasicBlock>("if.then"));
  auto* end = f->AppendBlock(std::make_unique<BasicBlock>("if.end"));
  BasicBlock* then_bb = f->GetBlocks()[1].get();

  IRBuilder b(ctx_);
  b.SetInsertPoint(entry);
  auto* br = b.CreateBr(then_bb);
  EXPECT_FALSE(then_bb->UseEmpty());

  // BasicBlock is a Value; RAUW retargets the branch.
  then_bb->ReplaceAllUsesWith(end);
  EXPECT_EQ(br->GetDest(), end);
  EXPECT_TRUE(then_bb->UseEmpty());
  EXPECT_FALSE(end->UseEmpty());
}

TEST_F(UseListTest, UnlinkAfterMovingAdjacentUsesOfSameValue) {
  auto* f = MakeFunction("relink", ctx_.GetInt32Type());
  auto* entry = AddEntry(f);
  const auto* a = ctx_.GetInt32(1);
  const auto* x = ctx_.GetInt32(2);
  PhiNode phi(ctx_.GetInt32Type());
  for (unsigned i = 0; i < 4; ++i) phi.AddIncoming(a, entry);

  // Shift two pairs, then unlink the middle, tail and head in that order.
  phi.RemoveIncomingValue(1u);
  ASSERT_EQ(a->UseBegin(), &phi.GetOperandUse(4));
  ASSERT_EQ(a->UseBegin()->GetNext(), &phi.GetOperandUse(2));
  phi.SetOperand(2, x);
  ASSERT_EQ(a->UseBegin()->GetNext(), &phi.GetOperandUse(0));
  phi.SetOperand(0, x);
  EXPECT_TRUE(a->HasOneUse());
  phi.SetOperand(4, x);
  EXPECT_TRUE(a->UseEmpty());
  EXPECT_EQ(x->GetNumUses(), 3u);
  phi.DropAllReferences();
  EXPECT_TRUE(x->UseEmpty());
  EXPECT_TRUE(entry->UseEmpty());
}

TEST_F(UseListTest, PhiOperandGrowthRelinksUses) {
  auto* f = MakeFunction("m", ctx_.GetInt32Type());
  auto* entry = AddEntry(f);
  IRBuilder b = MakeBuilder(f, entry);
  const IntegerType* i32 = ctx_.GetInt32Type();

  auto* c0 = ctx_.GetInt32(0);
  auto* c1 = ctx_.GetInt32(1);
  auto* phi = b.CreatePhi(i32, "p");
  phi->AddIncoming(c0, entry);
  phi->AddIncoming(c1, entry);  // grows the vector: nodes relocate

  EXPECT_EQ(phi->GetNumIncoming(), 2u);
  EXPECT_EQ(phi->GetIncomingValue(0), c0);
  EXPECT_EQ(phi->GetIncomingValue(1), c1);
  EXPECT_EQ(phi->GetIncomingBlock(0), entry);
  EXPECT_EQ(phi->GetIncomingBlock(1), entry);

  // The use lists survived the relocation.
  EXPECT_EQ(CountUses(c0), 1u);
  ASSERT_NE(c0->UseBegin(), nullptr);
  EXPECT_EQ(c0->UseBegin()->GetUser(), phi);
  EXPECT_EQ(c0->UseBegin()->GetOperandIndex(), 0u);

  b.CreateRet(phi);
}

TEST_F(UseListTest, SwitchSetDefaultDestRetargetsUse) {
  auto* f = MakeFunction("n", ctx_.GetVoidType());
  auto* entry = f->AppendBlock(std::make_unique<BasicBlock>("entry"));
  auto* dflt = f->AppendBlock(std::make_unique<BasicBlock>("sw.default"));
  auto* case_bb = f->AppendBlock(std::make_unique<BasicBlock>("sw.bb"));
  auto* other = f->AppendBlock(std::make_unique<BasicBlock>("sw.epilog"));

  IRBuilder b(ctx_);
  b.SetInsertPoint(entry);
  auto* sw = b.CreateSwitch(ctx_.GetInt32(3), dflt);
  sw->AddCase(ctx_.GetInt32(5), case_bb);
  EXPECT_FALSE(dflt->UseEmpty());

  sw->SetDefaultDest(other);
  EXPECT_EQ(sw->GetDefaultDest(), other);
  EXPECT_TRUE(dflt->UseEmpty());
  EXPECT_FALSE(other->UseEmpty());
  // The case entry is untouched.
  EXPECT_EQ(sw->GetCaseDest(0), case_bb);
}

TEST_F(UseListTest, ModuleTeardownWithCrossFunctionCall) {
  auto* callee = MakeFunction("callee", ctx_.GetInt32Type());
  auto* caller = MakeFunction("caller", ctx_.GetInt32Type());
  auto* entry = AddEntry(caller);

  IRBuilder b(ctx_);
  b.SetInsertPoint(entry);
  auto* call = b.CreateCall(
      ctx_.GetFunctionType(ctx_.GetInt32Type(), {}, false), callee, {});
  b.CreateRet(call);
  EXPECT_FALSE(callee->UseEmpty());

  // Fixture teardown destroys the module: callee dies before caller, so
  // the call's Use must already be unlinked by Module's destructor. The
  // debug asserts in ~Instruction/~BasicBlock verify the discipline.
}

}  // namespace
}  // namespace bcc::ir

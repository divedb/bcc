#include <gtest/gtest.h>

#include <memory>
#include <utility>
#include <vector>

#include "bcc/ir/cfg.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/ir_builder.hh"
#include "bcc/ir/module.hh"

namespace bcc::ir {
namespace {

/// Step 0.2 fixtures: container surgery — insertion at positions, phi
/// prepending, incoming/case removal, instruction erasure and replacement,
/// block/function/global removal. Negative paths (erasing a used value, a
/// terminator, a targeted block, a called function) assert and are
/// death-tested when NDEBUG is off (RelWithDebInfo defines NDEBUG).
class IrMutationTest : public ::testing::Test {
 protected:
  Module module_;
  IRContext& ctx_ = module_.GetContext();

  Function* MakeFunction(const char* name, const Type* ret) {
    return module_.CreateFunction(
        name, ctx_.GetFunctionType(ret, {}, false), Linkage::kExternal);
  }

  BasicBlock* AddBlock(Function* f, const char* name) {
    return f->AppendBlock(std::make_unique<BasicBlock>(name));
  }

  IRBuilder MakeBuilder(BasicBlock* bb) {
    IRBuilder b(ctx_);
    b.SetInsertPoint(bb);
    b.SetAllocaBlock(bb);  // CreateAlloca inserts at the alloca point
    return b;
  }
};

TEST_F(IrMutationTest, VolatileIsAnAccessProperty) {
  auto* f = MakeFunction("access", ctx_.GetInt32Type());
  IRBuilder b = MakeBuilder(AddBlock(f, "entry"));
  auto* ptr = b.CreateAlloca(ctx_.GetInt32Type(), 4, "slot");
  auto* store = b.CreateStore(ctx_.GetInt32(7), ptr, 4, true);
  auto* load = b.CreateLoad(ctx_.GetInt32Type(), ptr, 4);
  b.CreateRet(load);

  EXPECT_TRUE(store->IsVolatile());
  EXPECT_FALSE(load->IsVolatile());
  store->SetVolatile(false);
  load->SetVolatile(true);
  EXPECT_FALSE(store->IsVolatile());
  EXPECT_TRUE(load->IsVolatile());
  EXPECT_EQ(load->GetPointer(), store->GetPointer());
}

TEST_F(IrMutationTest, InsertBeforeAndAfterPositions) {
  auto* f = MakeFunction("ins", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");

  IRBuilder b = MakeBuilder(entry);
  auto* first = b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2),
                              "first");
  auto* last =
      b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(3), ctx_.GetInt32(4), "last");
  b.CreateRet(last);

  // Before `last`: lands between the two adds.
  auto before_last = std::make_unique<BinaryOperator>(
      Opcode::kSub, ctx_.GetInt32Type(), ctx_.GetInt32(10),
      ctx_.GetInt32(5));
  Instruction* sub = entry->InsertBefore(last, std::move(before_last));

  // After `first`: lands between first and sub.
  auto after_first = std::make_unique<BinaryOperator>(
      Opcode::kMul, ctx_.GetInt32Type(), ctx_.GetInt32(2),
      ctx_.GetInt32(2));
  Instruction* mul = entry->InsertAfter(first, std::move(after_first));

  // A null position appends to an unterminated block.
  {
    BasicBlock* scratch = AddBlock(f, "scratch");
    auto extra = std::make_unique<BinaryOperator>(
        Opcode::kAdd, ctx_.GetInt32Type(), ctx_.GetInt32(1),
        ctx_.GetInt32(1));
    Instruction* raw = scratch->InsertBefore(nullptr, std::move(extra));
    EXPECT_EQ(scratch->GetInstructions()[0].get(), raw);
  }

  EXPECT_EQ(entry->GetInstructions()[0].get(), first);
  EXPECT_EQ(entry->GetInstructions()[1].get(), mul);
  EXPECT_EQ(entry->GetInstructions()[2].get(), sub);
  EXPECT_EQ(entry->GetInstructions()[3].get(), last);
  EXPECT_EQ(entry->Size(), 5u);  // first, mul, sub, last, ret
}

TEST_F(IrMutationTest, PrependPhiPlacesAfterExistingPhis) {
  auto* f = MakeFunction("pphi", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* join = AddBlock(f, "join");

  IRBuilder eb = MakeBuilder(entry);
  eb.CreateBr(join);

  IRBuilder b = MakeBuilder(join);
  auto* p1 = b.CreatePhi(ctx_.GetInt32Type());
  p1->AddIncoming(ctx_.GetInt32(0), entry);
  auto* p2 = b.CreatePhi(ctx_.GetInt32Type());
  p2->AddIncoming(ctx_.GetInt32(1), entry);
  b.CreateBinOp(Opcode::kAdd, p1, p2, "sum");
  b.CreateRet(p1);

  auto extra = std::make_unique<PhiNode>(ctx_.GetInt32Type());
  PhiNode* p3 = extra.get();
  p3->AddIncoming(ctx_.GetInt32(2), entry);
  EXPECT_EQ(join->PrependPhi(std::move(extra)), p3);

  // The phi region stays a prefix; the new phi goes after the old ones.
  EXPECT_EQ(join->GetInstructions()[0].get(), p1);
  EXPECT_EQ(join->GetInstructions()[1].get(), p2);
  EXPECT_EQ(join->GetInstructions()[2].get(), p3);
  EXPECT_EQ(join->GetInstructions()[3]->GetOpcode(), Opcode::kAdd);
  EXPECT_EQ(join->GetInstructions()[2]->GetParent(), join);
}

TEST_F(IrMutationTest, PhiRemoveIncomingValueMiddle) {
  auto* f = MakeFunction("rmphi", ctx_.GetInt32Type());
  BasicBlock* b0 = AddBlock(f, "b0");
  BasicBlock* b1 = AddBlock(f, "b1");
  BasicBlock* b2 = AddBlock(f, "b2");
  BasicBlock* join = AddBlock(f, "join");

  {
    IRBuilder b = MakeBuilder(b0);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(b1);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(b2);
    b.CreateBr(join);
  }
  IRBuilder b = MakeBuilder(join);
  auto* phi = b.CreatePhi(ctx_.GetInt32Type());
  const ConstantInt* c0 = ctx_.GetInt32(0);
  const ConstantInt* c1 = ctx_.GetInt32(1);
  const ConstantInt* c2 = ctx_.GetInt32(2);
  phi->AddIncoming(c0, b0);
  phi->AddIncoming(c1, b1);
  phi->AddIncoming(c2, b2);
  b.CreateRet(phi);

  EXPECT_EQ(phi->RemoveIncomingValue(1), c1);  // returns the removed value
  EXPECT_EQ(phi->GetNumIncoming(), 2u);
  EXPECT_EQ(phi->GetIncomingValue(0), c0);
  EXPECT_EQ(phi->GetIncomingValue(1), c2);
  EXPECT_EQ(phi->GetIncomingBlock(0), b0);
  EXPECT_EQ(phi->GetIncomingBlock(1), b2);
  EXPECT_EQ(phi->GetIncomingIndexForBlock(b1), PhiNode::kNotFound);
  EXPECT_EQ(phi->GetIncomingIndexForBlock(b2), 1u);

  // The removed pair's uses are gone; the kept ones survived the
  // vector shift with correct operand indices.
  EXPECT_TRUE(c1->UseEmpty());
  EXPECT_TRUE(b1->UseEmpty());
  EXPECT_EQ(c0->GetNumUses(), 1u);
  EXPECT_EQ(c0->UseBegin()->GetOperandIndex(), 0u);
  EXPECT_EQ(c2->UseBegin()->GetOperandIndex(), 2u);
  EXPECT_EQ(b2->UseBegin()->GetOperandIndex(), 3u);
}

TEST_F(IrMutationTest, SwitchRemoveCaseShiftsCases) {
  auto* f = MakeFunction("rmsw", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* dflt = AddBlock(f, "sw.default");
  BasicBlock* c0 = AddBlock(f, "sw.bb.0");
  BasicBlock* c1 = AddBlock(f, "sw.bb.1");
  BasicBlock* c2 = AddBlock(f, "sw.bb.2");

  IRBuilder b = MakeBuilder(entry);
  auto* sw = b.CreateSwitch(ctx_.GetInt32(3), dflt);
  sw->AddCase(ctx_.GetInt32(1), c0);
  sw->AddCase(ctx_.GetInt32(2), c1);
  sw->AddCase(ctx_.GetInt32(5), c2);

  sw->RemoveCase(0);
  EXPECT_EQ(sw->GetNumCases(), 2u);
  EXPECT_EQ(sw->GetCaseValue(0), ctx_.GetInt32(2));
  EXPECT_EQ(sw->GetCaseDest(0), c1);
  EXPECT_EQ(sw->GetCaseValue(1), ctx_.GetInt32(5));
  EXPECT_EQ(sw->GetCaseDest(1), c2);
  EXPECT_EQ(sw->GetDefaultDest(), dflt);
  EXPECT_EQ(sw->FindCaseValue(ctx_.GetInt32(5)), 1u);
  EXPECT_EQ(sw->FindCaseValue(ctx_.GetInt32(1)), SwitchInst::kNotFound);
  EXPECT_TRUE(ctx_.GetInt32(1)->UseEmpty());
  EXPECT_TRUE(c0->UseEmpty());
  // Slots: [cond, dflt, v(2), c1, v(5), c2] — c2's operand index is 5.
  EXPECT_EQ(c2->UseBegin()->GetOperandIndex(), 5u);

  {
    IRBuilder b2 = MakeBuilder(dflt);
    b2.CreateRetVoid();
  }
  {
    IRBuilder b2 = MakeBuilder(c0);
    b2.CreateUnreachable();
  }
}

TEST_F(IrMutationTest, EraseInstructionRequiresNoUsers) {
  auto* f = MakeFunction("erasei", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");

  IRBuilder b = MakeBuilder(entry);
  auto* add = b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2),
                            "add");
  b.CreateRet(add);

#ifndef NDEBUG
  // The ret still uses %add: erasing must assert.
  EXPECT_DEATH(entry->EraseInstruction(add), "");
#else
  GTEST_SKIP() << "assertions disabled (NDEBUG)";
#endif
}

TEST_F(IrMutationTest, EraseInstructionPositivePath) {
  auto* f = MakeFunction("eraseok", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");

  IRBuilder b = MakeBuilder(entry);
  auto* add = b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2),
                            "add");
  auto* ret = b.CreateRet(add);

  // RAUW first, then the erase succeeds.
  add->ReplaceAllUsesWith(ctx_.GetInt32(3));
  entry->EraseInstruction(add);
  EXPECT_EQ(entry->Size(), 1u);
  EXPECT_EQ(ret->GetReturnValue(), ctx_.GetInt32(3));
}

TEST_F(IrMutationTest, EraseInstructionRejectsTerminator) {
  auto* f = MakeFunction("eraset", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  AddBlock(f, "dst");

  IRBuilder b = MakeBuilder(entry);
  b.CreateBr(f->GetBlocks()[1].get());
  Instruction* term = entry->GetTerminator();
  ASSERT_NE(term, nullptr);

#ifndef NDEBUG
  EXPECT_DEATH(entry->EraseInstruction(term), "");
#else
  GTEST_SKIP() << "assertions disabled (NDEBUG)";
#endif
}

TEST_F(IrMutationTest, EraseFromParentEquivalent) {
  auto* f = MakeFunction("erasep", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");

  IRBuilder b = MakeBuilder(entry);
  b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), "add");
  auto* ret = b.CreateRet(ctx_.GetInt32(3));
  Instruction* add = entry->GetInstructions()[0].get();

  add->EraseFromParent();
  EXPECT_EQ(entry->Size(), 1u);
  EXPECT_EQ(entry->GetInstructions()[0].get(), ret);
}

TEST_F(IrMutationTest, ReplaceInstructionRetargetsUses) {
  auto* f = MakeFunction("repl", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");

  IRBuilder b = MakeBuilder(entry);
  auto* add = b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2),
                            "add");
  b.CreateRet(add);

  // Replace the add with a sub; the ret's operand follows.
  auto sub = std::make_unique<BinaryOperator>(
      Opcode::kSub, ctx_.GetInt32Type(), ctx_.GetInt32(10),
      ctx_.GetInt32(4));
  Instruction* sub_raw = sub.get();
  entry->ReplaceInstruction(add, std::move(sub));
  EXPECT_EQ(entry->Size(), 2u);
  EXPECT_EQ(entry->GetInstructions()[0].get(), sub_raw);
  auto* ret = static_cast<RetInst*>(entry->GetTerminator());
  EXPECT_EQ(ret->GetReturnValue(), sub_raw);
  EXPECT_EQ(sub_raw->GetParent(), entry);
}

TEST_F(IrMutationTest, ReplaceInstructionOnTerminator) {
  auto* f = MakeFunction("replt", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* old_dst = AddBlock(f, "old.dst");
  BasicBlock* new_dst = AddBlock(f, "new.dst");

  IRBuilder b = MakeBuilder(entry);
  b.CreateBr(old_dst);

  // Replacing a terminator keeps the block terminated.
  auto nb = std::make_unique<BranchInst>(ctx_.GetVoidType(), new_dst);
  entry->ReplaceInstruction(entry->GetTerminator(), std::move(nb));
  auto* br = static_cast<BranchInst*>(entry->GetTerminator());
  ASSERT_NE(br, nullptr);
  EXPECT_EQ(br->GetDest(), new_dst);
  EXPECT_TRUE(old_dst->UseEmpty());
  EXPECT_EQ(entry->Size(), 1u);

  {
    IRBuilder b2 = MakeBuilder(new_dst);
    b2.CreateRetVoid();
  }
  {
    IRBuilder b2 = MakeBuilder(old_dst);
    b2.CreateRetVoid();
  }
}

TEST_F(IrMutationTest, EraseBlockUnlinksSiblingUses) {
  auto* f = MakeFunction("eraseb", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* body = AddBlock(f, "body");
  BasicBlock* exit = AddBlock(f, "exit");

  IRBuilder b = MakeBuilder(entry);
  auto* slot = b.CreateAlloca(ctx_.GetInt32Type(), 4, "slot");
  b.CreateBr(body);

  {
    IRBuilder bb = MakeBuilder(body);
    // References `entry`'s alloca and a constant: erasing the block must
    // drop exactly those uses.
    bb.CreateStore(ctx_.GetInt32(7), slot, 4);
    bb.CreateLoad(ctx_.GetInt32Type(), slot, 4, "v");
    bb.CreateBr(exit);
  }
  {
    IRBuilder xb = MakeBuilder(exit);
    xb.CreateRetVoid();
  }

  EXPECT_FALSE(slot->UseEmpty());
  EXPECT_FALSE(ctx_.GetInt32(7)->UseEmpty());

  // Redirect the only edge first (the block is entry's br target), then
  // erase: sibling uses drop, the edge moves to `exit`.
  body->ReplaceAllUsesWith(exit);
  EXPECT_TRUE(body->UseEmpty());
  f->EraseBlock(body);
  EXPECT_TRUE(slot->UseEmpty());
  EXPECT_TRUE(ctx_.GetInt32(7)->UseEmpty());
  EXPECT_EQ(f->GetBlocks().size(), 2u);
  EXPECT_EQ(Predecessors(exit), std::vector<BasicBlock*>({entry}));
}

TEST_F(IrMutationTest, RemoveBlockDetachesForReinsertion) {
  auto* f = MakeFunction("rmblk", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* mid = AddBlock(f, "mid");
  BasicBlock* exit = AddBlock(f, "exit");

  IRBuilder b = MakeBuilder(entry);
  auto* br = b.CreateBr(mid);

  {
    IRBuilder mb = MakeBuilder(mid);
    mb.CreateBr(exit);
  }
  {
    IRBuilder xb = MakeBuilder(exit);
    xb.CreateRetVoid();
  }

  // Retarget the edge, then detach and destroy the block.
  br->SetOperand(0, exit);
  mid->DropAllReferences();
  EXPECT_TRUE(mid->UseEmpty());
  EXPECT_EQ(f->GetBlocks().size(), 3u);
  EXPECT_NE(mid->GetParent(), nullptr);

  std::unique_ptr<BasicBlock> owned = f->RemoveBlock(mid);
  EXPECT_EQ(owned.get(), mid);
  EXPECT_EQ(mid->GetParent(), nullptr);
  EXPECT_EQ(f->GetBlocks().size(), 2u);
  EXPECT_EQ(Predecessors(exit), std::vector<BasicBlock*>({entry}));

  // Destroying the detached block is safe (no users, references dropped).
  owned.reset();
}

TEST_F(IrMutationTest, EraseFunctionAssertsWithCallers) {
  Function* callee = MakeFunction("victim", ctx_.GetInt32Type());
  Function* caller = MakeFunction("caller", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(caller, "entry");

  IRBuilder b = MakeBuilder(entry);
  auto* call = b.CreateCall(
      ctx_.GetFunctionType(ctx_.GetInt32Type(), {}, false), callee, {});
  b.CreateRet(call);

#ifndef NDEBUG
  EXPECT_DEATH(module_.EraseFunction(callee), "");
#else
  GTEST_SKIP() << "assertions disabled (NDEBUG)";
#endif
}

TEST_F(IrMutationTest, EraseFunctionPositivePath) {
  Function* callee = MakeFunction("victim2", ctx_.GetInt32Type());
  Function* caller = MakeFunction("caller2", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(caller, "entry");

  IRBuilder b = MakeBuilder(entry);
  auto* call = b.CreateCall(
      ctx_.GetFunctionType(ctx_.GetInt32Type(), {}, false), callee, {});
  b.CreateRet(call);

  // Remove the call (and the ret's use of it), then erasure succeeds.
  call->ReplaceAllUsesWith(ctx_.GetInt32(0));
  entry->EraseInstruction(call);
  EXPECT_EQ(static_cast<RetInst*>(entry->GetTerminator())->GetReturnValue(),
            ctx_.GetInt32(0));
  EXPECT_TRUE(callee->UseEmpty());
  module_.EraseFunction(callee);
  EXPECT_EQ(module_.GetFunction("victim2"), nullptr);
}

TEST_F(IrMutationTest, EraseGlobalAssertsWhenReferenced) {
  auto* g = module_.CreateGlobal("g", ctx_.GetInt32Type(),
                                 ctx_.GetInt32(0), Linkage::kExternal, false,
                                 4);
  Function* f = MakeFunction("user", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  auto* ld = b.CreateLoad(ctx_.GetInt32Type(), g, 4, "v");
  b.CreateRet(ld);

#ifndef NDEBUG
  EXPECT_DEATH(module_.EraseGlobal(g), "");
#else
  GTEST_SKIP() << "assertions disabled (NDEBUG)";
#endif
}

}  // namespace
}  // namespace bcc::ir
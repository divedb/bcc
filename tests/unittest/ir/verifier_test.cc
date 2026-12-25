#include <memory>

#include <gtest/gtest.h>

#include "bcc/ir/function.hh"
#include "bcc/ir/ir_builder.hh"
#include "bcc/ir/module.hh"
#include "bcc/ir/verifier.hh"

namespace bcc::ir {
namespace {

/// Step 0.3 (Wave 0): the dominance-free verifier checks. Inputs are
/// built with IRBuilder, which performs no legality checking of its own
/// — that is exactly what makes the negative cases constructible.
/// Dominance cases (T15/T16) are DISABLED_ until ir::DominatorTree lands
/// (Wave 1). Matrix: docs/llvm_comparison/opt/infra/ir-verifier.md §7.1.
class VerifierTest : public ::testing::Test {
 protected:
  Module module_;
  IRContext& ctx_ = module_.GetContext();

  Function* MakeFunction(const char* name, const Type* ret,
                         std::vector<const Type*> params = {}) {
    return module_.CreateFunction(
        name, ctx_.GetFunctionType(ret, std::move(params), false),
        Linkage::kExternal);
  }

  BasicBlock* AddBlock(Function* f, const char* name) {
    return f->AppendBlock(std::make_unique<BasicBlock>(name));
  }

  IRBuilder MakeBuilder(BasicBlock* bb) {
    IRBuilder b(ctx_);
    b.SetInsertPoint(bb);
    b.SetAllocaBlock(bb);
    return b;
  }

  static testing::AssertionResult Contains(const std::string& haystack,
                                           std::string_view needle) {
    if (haystack.find(needle) != std::string::npos) {
      return testing::AssertionSuccess();
    }
    return testing::AssertionFailure()
           << "\"" << needle << "\" not in \"" << haystack << "\"";
  }
};

TEST_F(VerifierTest, AtomicRejectsInvalidOrderingAndTypes) {
  using O = AtomicOrdering;
  auto* f = MakeFunction("atomic", ctx_.GetVoidType());
  auto b = MakeBuilder(AddBlock(f, "entry"));
  auto* p = b.CreateAlloca(ctx_.GetInt32Type(), 4, "slot");
  b.CreateLoad(ctx_.GetInt32Type(), p, 4)->SetOrdering(O::kRelease);
  b.CreateStore(ctx_.GetInt32(1), p, 4)->SetOrdering(O::kAcquire);
  b.CreateFence(O::kMonotonic);
  b.CreateAtomicCmpXchg(p, ctx_.GetInt32(1), ctx_.GetInt32(2),
                        O::kSequentiallyConsistent, O::kRelease, 4);
  b.CreateAtomicRMW(AtomicRMWOp::kAdd, p, ctx_.GetNullPtr(), O::kMonotonic, 8);
  b.CreateRetVoid();
  auto errors = VerifyModule(module_);
  ASSERT_EQ(errors.size(), 5u);
  EXPECT_TRUE(Contains(errors[0], "atomic load"));
  EXPECT_TRUE(Contains(errors[1], "atomic store"));
  EXPECT_TRUE(Contains(errors[2], "fence"));
  EXPECT_TRUE(Contains(errors[3], "cmpxchg"));
  EXPECT_TRUE(Contains(errors[4], "atomicrmw"));
}
TEST_F(VerifierTest, X87CastDirection) {
  const auto* fp80 = ctx_.GetX86FP80Type();
  auto* f = MakeFunction("casts", ctx_.GetVoidType());
  auto b = MakeBuilder(AddBlock(f, "entry"));
  b.CreateCast(Opcode::kFPExt, ctx_.GetFP(fp80, 1), ctx_.GetDoubleType(),
               "bad1");
  b.CreateCast(Opcode::kFPTrunc, ctx_.GetFP(ctx_.GetFloatType(), 1), fp80,
               "bad2");
  b.CreateRetVoid();
  const auto errors = VerifyModule(module_);
  ASSERT_EQ(errors.size(), 2u);
  EXPECT_TRUE(Contains(errors[0], "fpext"));
  EXPECT_TRUE(Contains(errors[1], "fptrunc"));
}

// T1: block without a terminator.
TEST_F(VerifierTest, BlockMissingTerminator) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), "add");

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "f: entry: block does not have a "
                                "terminator"));
}

// T2: instruction after the terminator.
TEST_F(VerifierTest, TerminatorInMiddleOfBlock) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateRet(ctx_.GetInt32(0));
  b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), "dead");

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(
      Contains(msgs[0], "f: entry: terminator in the middle of the block"));
}

// T3: binop operand type mismatch (ptr added to i32).
TEST_F(VerifierTest, BinOpTypeMismatch) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  const Value* p = b.CreateAlloca(ctx_.GetInt32Type(), 4, "x");
  b.CreateBinOp(Opcode::kAdd, p, ctx_.GetInt32(1), "bad");
  b.CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "operands and result must have the same "
                                "type"));
}

// Integer opcode on floating-point operands.
TEST_F(VerifierTest, BinOpKindMismatch) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateBinOp(Opcode::kAdd, ctx_.GetFP(ctx_.GetDoubleType(), 1.0),
                ctx_.GetFP(ctx_.GetDoubleType(), 2.0), "bad");
  b.CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "add requires integer operands"));
}

// T4: zext that does not widen.
TEST_F(VerifierTest, ZExtNotWidening) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateCast(Opcode::kZExt, ctx_.GetInt8(1), ctx_.GetInt8Type(), "z");
  b.CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "zext requires an integer source and a "
                                "wider integer destination"));
}

// T5 (adapted): store with a non-pointer pointer operand.
TEST_F(VerifierTest, StorePointerOperandNotPointer) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateStore(ctx_.GetInt32(1), ctx_.GetInt32(2), 4);
  b.CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "store pointer operand must be a pointer"));
}

// T6: gep index that is not an integer.
TEST_F(VerifierTest, GEPFloatIndex) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  const Value* p = b.CreateAlloca(ctx_.GetInt32Type(), 4, "x");
  b.CreateGEP(ctx_.GetInt32Type(), p,
              {ctx_.GetFP(ctx_.GetFloatType(), 1.0)}, "g");
  b.CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "f: entry: getelementptr index must be an "
                                "integer"));
}

// T7: call argument type does not match the callee signature.
TEST_F(VerifierTest, CallArgTypeMismatch) {
  Function* g = MakeFunction("g", ctx_.GetVoidType(), {ctx_.GetInt32Type()});
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  const Value* p = b.CreateAlloca(ctx_.GetInt32Type(), 4, "x");
  b.CreateCall(g->GetFunctionType(), g, {p});
  b.CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0],
                       "call argument type does not match callee signature"));
}

// T8: return type mismatch.
TEST_F(VerifierTest, ReturnTypeMismatch) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateRet(ctx_.GetInt8(1));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(
      Contains(msgs[0], "ret type does not match function return type"));
}

// T9: conditional branch whose condition is not i1.
TEST_F(VerifierTest, BranchConditionNotI1) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* then = AddBlock(f, "then");
  BasicBlock* els = AddBlock(f, "else");
  IRBuilder b = MakeBuilder(entry);
  b.CreateCondBr(ctx_.GetInt32(1), then, els);
  MakeBuilder(then).CreateRet(ctx_.GetInt32(1));
  MakeBuilder(els).CreateRet(ctx_.GetInt32(0));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(
      Contains(msgs[0], "conditional branch condition must have type i1"));
}

// T10: duplicate switch case value.
TEST_F(VerifierTest, SwitchDuplicateCase) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* dflt = AddBlock(f, "default");
  BasicBlock* one = AddBlock(f, "one");
  SwitchInst* sw = MakeBuilder(entry).CreateSwitch(ctx_.GetInt32(0), dflt);
  sw->AddCase(ctx_.GetInt32(1), one);
  sw->AddCase(ctx_.GetInt32(1), dflt);
  MakeBuilder(dflt).CreateRet(ctx_.GetInt32(0));
  MakeBuilder(one).CreateRet(ctx_.GetInt32(1));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "duplicate case value in switch"));
}

// T12: phi entry for a block that is not a predecessor of the phi's
// block (nothing branches from it to `join`).
TEST_F(VerifierTest, PhiEntryForNonPredecessor) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* a = AddBlock(f, "a");
  BasicBlock* b = AddBlock(f, "b");
  BasicBlock* join = AddBlock(f, "join");
  BasicBlock* other = AddBlock(f, "other");
  MakeBuilder(entry).CreateCondBr(ctx_.GetInt1(true), a, b);
  MakeBuilder(a).CreateBr(join);
  MakeBuilder(b).CreateBr(join);
  MakeBuilder(other).CreateRet(ctx_.GetInt32(0));
  IRBuilder jb = MakeBuilder(join);
  PhiNode* phi = jb.CreatePhi(ctx_.GetInt32Type());
  phi->AddIncoming(ctx_.GetInt32(1), a);
  phi->AddIncoming(ctx_.GetInt32(2), b);
  phi->AddIncoming(ctx_.GetInt32(3), other);  // never branches to join
  jb.CreateRet(phi);

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "f: join: phi node has an entry for a "
                                "block that is not a predecessor"));
}

TEST_F(VerifierTest, PhiMissingEntryForRealPredecessor) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* a = AddBlock(f, "a");
  BasicBlock* b = AddBlock(f, "b");
  BasicBlock* join = AddBlock(f, "join");
  MakeBuilder(entry).CreateCondBr(ctx_.GetInt1(true), a, b);
  MakeBuilder(a).CreateBr(join);
  MakeBuilder(b).CreateBr(join);
  IRBuilder jb = MakeBuilder(join);
  PhiNode* phi = jb.CreatePhi(ctx_.GetInt32Type());
  phi->AddIncoming(ctx_.GetInt32(1), a);  // %b missing
  jb.CreateRet(phi);

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "phi node has no incoming value for "
                                "predecessor %b"));
}

// T13: duplicate entries for one predecessor with different values.
TEST_F(VerifierTest, PhiDuplicateEntriesDifferentValues) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* join = AddBlock(f, "join");
  IRBuilder eb = MakeBuilder(entry);
  SwitchInst* sw = eb.CreateSwitch(ctx_.GetInt32(0), join);
  sw->AddCase(ctx_.GetInt32(1), join);
  sw->AddCase(ctx_.GetInt32(2), join);  // two edges entry -> join
  IRBuilder jb = MakeBuilder(join);
  PhiNode* phi = jb.CreatePhi(ctx_.GetInt32Type());
  phi->AddIncoming(ctx_.GetInt32(1), entry);
  phi->AddIncoming(ctx_.GetInt32(2), entry);  // different value: broken
  jb.CreateRet(phi);

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "phi node has multiple entries for %entry "
                                "with different values"));
}

// T14: phi not grouped at the top of the block.
TEST_F(VerifierTest, PhiNotAtTop) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* join = AddBlock(f, "join");
  MakeBuilder(entry).CreateBr(join);
  IRBuilder jb = MakeBuilder(join);
  jb.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), "add");
  PhiNode* phi = jb.CreatePhi(ctx_.GetInt32Type());
  phi->AddIncoming(ctx_.GetInt32(1), entry);
  jb.CreateRet(phi);

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(
      msgs[0], "phi node is not grouped at the top of the block"));
}

// T15/T16 (dominance) — enabled with ir::DominatorTree in Wave 1.
TEST_F(VerifierTest, DISABLED_PhiIncomingValueDoesNotDominateEdge) {}
TEST_F(VerifierTest, DISABLED_DefinitionDoesNotDominateUse) {}

// T17: an instruction using a value from another function.
TEST_F(VerifierTest, CrossFunctionUse) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* f_entry = AddBlock(f, "entry");
  IRBuilder fb = MakeBuilder(f_entry);
  BinaryOperator* val = fb.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1),
                                       ctx_.GetInt32(2), "val");
  fb.CreateRet(val);

  Function* g = MakeFunction("g", ctx_.GetInt32Type());
  BasicBlock* g_entry = AddBlock(g, "entry");
  MakeBuilder(g_entry).CreateRet(val);  // uses f's value in g

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "instruction uses a value from another "
                                "function"));
}

// T18: global initializer type mismatch.
TEST_F(VerifierTest, GlobalInitializerTypeMismatch) {
  module_.CreateGlobal("g", ctx_.GetInt32Type(), ctx_.GetInt8(0),
                       Linkage::kExternal, false, 4);

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0], "module: global 'g' initializer type does "
                                "not match its value type"));
}

// T19: function defined twice.
TEST_F(VerifierTest, FunctionDefinedTwice) {
  Function* f1 = MakeFunction("f", ctx_.GetInt32Type());
  MakeBuilder(AddBlock(f1, "entry")).CreateRet(ctx_.GetInt32(0));
  Function* f2 = MakeFunction("f", ctx_.GetInt32Type());
  MakeBuilder(AddBlock(f2, "entry")).CreateRet(ctx_.GetInt32(1));

  auto msgs = VerifyModule(module_);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_TRUE(Contains(msgs[0],
                       "module: function 'f' is defined more than once"));
}

// T21: unreachable blocks are legal (R4) — zero messages.
TEST_F(VerifierTest, UnreachableBlocksAreLegal) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* dead = AddBlock(f, "dead");
  MakeBuilder(entry).CreateRet(ctx_.GetInt32(0));
  IRBuilder db = MakeBuilder(dead);
  db.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), "add");
  db.CreateRet(ctx_.GetInt32(3));

  EXPECT_TRUE(VerifyModule(module_).empty());
}

// T22: a multi-edge predecessor (two switch cases to one block) with one
// phi entry is legal — LLVM's "one entry per predecessor" semantics.
TEST_F(VerifierTest, MultiEdgePhiSingleEntry) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* join = AddBlock(f, "join");
  IRBuilder eb = MakeBuilder(entry);
  SwitchInst* sw = eb.CreateSwitch(ctx_.GetInt32(0), join);
  sw->AddCase(ctx_.GetInt32(1), join);
  sw->AddCase(ctx_.GetInt32(2), join);
  IRBuilder jb = MakeBuilder(join);
  PhiNode* phi = jb.CreatePhi(ctx_.GetInt32Type());
  phi->AddIncoming(ctx_.GetInt32(1), entry);
  jb.CreateRet(phi);

  EXPECT_TRUE(VerifyModule(module_).empty());
}

// T23: W1 — the alloca position warning (off by default).
TEST_F(VerifierTest, AllocaPositionWarning) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  IRBuilder b = MakeBuilder(entry);
  b.CreateBinOp(Opcode::kAdd, ctx_.GetInt32(1), ctx_.GetInt32(2), "add");
  entry->Append(std::make_unique<AllocaInst>(ctx_.GetPointerType(),
                                             ctx_.GetInt32Type(), 4));
  b.CreateRet(ctx_.GetInt32(0));

  EXPECT_TRUE(VerifyModule(module_).empty());  // off by default

  VerifyOptions opts;
  opts.warn_alloca_position = true;
  auto msgs = VerifyModule(module_, opts);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_EQ(msgs[0].substr(0, 9), "warning: ");
  EXPECT_TRUE(Contains(msgs[0], "alloca is not at the top of the entry "
                                "block"));
}

// T20: a realistic codegen-shaped function verifies clean.
TEST_F(VerifierTest, ValidCodegenShapePasses) {
  Function* f = MakeFunction("f", ctx_.GetInt32Type(),
                             {ctx_.GetInt32Type(), ctx_.GetInt32Type()});
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* then = AddBlock(f, "then");
  BasicBlock* els = AddBlock(f, "else");
  BasicBlock* join = AddBlock(f, "join");

  IRBuilder b = MakeBuilder(entry);
  const Value* pa = b.CreateAlloca(ctx_.GetInt32Type(), 4, "a.addr");
  const Value* pb = b.CreateAlloca(ctx_.GetInt32Type(), 4, "b.addr");
  b.CreateStore(f->GetArg(0), pa, 4);
  b.CreateStore(f->GetArg(1), pb, 4);
  const Value* cond = b.CreateICmp(CmpPredicate::kSLT,
                                   b.CreateLoad(ctx_.GetInt32Type(), pa, 4),
                                   b.CreateLoad(ctx_.GetInt32Type(), pb, 4));
  b.CreateCondBr(cond, then, els);

  IRBuilder tb = MakeBuilder(then);
  tb.CreateStore(ctx_.GetInt32(1), pa, 4);
  tb.CreateBr(join);

  IRBuilder eb = MakeBuilder(els);
  eb.CreateBr(join);

  IRBuilder jb = MakeBuilder(join);
  PhiNode* phi = jb.CreatePhi(ctx_.GetInt32Type());
  phi->AddIncoming(ctx_.GetInt32(1), then);
  phi->AddIncoming(ctx_.GetInt32(2), els);
  jb.CreateRet(phi);

  EXPECT_TRUE(VerifyModule(module_).empty());
}

}  // namespace
}  // namespace bcc::ir

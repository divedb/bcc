#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <utility>
#include <vector>

#include "bcc/ir/cfg.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/ir_builder.hh"
#include "bcc/ir/module.hh"

namespace bcc::ir {
namespace {

/// Step 0.2 fixtures: CFG queries (successors / predecessors / reverse
/// postorder / reachability) and edge+phi redirection, over IR built with
/// the plain builder. Expected shapes are hand-computed.
class CfgTest : public ::testing::Test {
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
    return b;
  }
};

TEST_F(CfgTest, SuccessorsOfEveryTerminatorKind) {
  auto* f = MakeFunction("succ", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* dflt = AddBlock(f, "sw.default");
  BasicBlock* c0 = AddBlock(f, "sw.bb.0");
  BasicBlock* c1 = AddBlock(f, "sw.bb.1");
  BasicBlock* dst = AddBlock(f, "br.dst");
  BasicBlock* unreach = AddBlock(f, "unterminated");

  {
    IRBuilder b = MakeBuilder(entry);
    auto* sw = b.CreateSwitch(ctx_.GetInt32(3), dflt);
    sw->AddCase(ctx_.GetInt32(5), c0);
    sw->AddCase(ctx_.GetInt32(6), c1);
  }
  {
    IRBuilder b = MakeBuilder(dflt);
    b.CreateCondBr(ctx_.GetInt1(true), dst, c0);
  }
  {
    IRBuilder b = MakeBuilder(dst);
    b.CreateBr(entry);
  }
  {
    IRBuilder b = MakeBuilder(c0);
    b.CreateRetVoid();
  }
  {
    IRBuilder b = MakeBuilder(c1);
    b.CreateUnreachable();
  }

  // Operand order: default first, then cases.
  EXPECT_EQ(Successors(entry), std::vector<BasicBlock*>({dflt, c0, c1}));
  EXPECT_EQ(Successors(dflt), std::vector<BasicBlock*>({dst, c0}));
  EXPECT_EQ(Successors(dst), std::vector<BasicBlock*>({entry}));
  EXPECT_EQ(Successors(c0), std::vector<BasicBlock*>({}));
  EXPECT_EQ(Successors(c1), std::vector<BasicBlock*>({}));
  EXPECT_EQ(Successors(unreach), std::vector<BasicBlock*>({}));
}

TEST_F(CfgTest, PredecessorsOfDiamondExcludingPhis) {
  auto* f = MakeFunction("diamond", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* then_bb = AddBlock(f, "if.then");
  BasicBlock* else_bb = AddBlock(f, "if.else");
  BasicBlock* join = AddBlock(f, "if.end");
  PhiNode* phi = nullptr;

  {
    IRBuilder b = MakeBuilder(entry);
    b.CreateCondBr(ctx_.GetInt1(true), then_bb, else_bb);
  }
  {
    IRBuilder b = MakeBuilder(then_bb);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(else_bb);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(join);
    // The phi's incoming-block slots reference then/else but are not edges:
    // Predecessors must not count them.
    phi = b.CreatePhi(ctx_.GetInt32Type());
    phi->AddIncoming(ctx_.GetInt32(0), then_bb);
    phi->AddIncoming(ctx_.GetInt32(1), else_bb);
    b.CreateRet(phi);
  }

  EXPECT_EQ(Predecessors(join), std::vector<BasicBlock*>({then_bb, else_bb}));
  EXPECT_EQ(Predecessors(entry), std::vector<BasicBlock*>({}));
  EXPECT_EQ(Predecessors(then_bb), std::vector<BasicBlock*>({entry}));
  EXPECT_EQ(Predecessors(else_bb), std::vector<BasicBlock*>({entry}));
}

TEST_F(CfgTest, PredecessorsDeduplicatesMultiEdge) {
  auto* f = MakeFunction("multi", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* same = AddBlock(f, "same");

  {
    IRBuilder b = MakeBuilder(entry);
    // Both arms of the condbr target `same`: two operand uses, one edge.
    b.CreateCondBr(ctx_.GetInt1(true), same, same);
  }
  {
    IRBuilder b = MakeBuilder(same);
    b.CreateRetVoid();
  }

  EXPECT_EQ(Predecessors(same), std::vector<BasicBlock*>({entry}));
  EXPECT_EQ(Successors(entry), std::vector<BasicBlock*>({same, same}));
}

TEST_F(CfgTest, ReversePostorderOfLoopExcludesUnreachable) {
  auto* f = MakeFunction("loop", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* header = AddBlock(f, "header");
  BasicBlock* body = AddBlock(f, "body");
  BasicBlock* exit = AddBlock(f, "exit");
  BasicBlock* dead = AddBlock(f, "dead");  // no incoming edges

  {
    IRBuilder b = MakeBuilder(entry);
    b.CreateBr(header);
  }
  {
    IRBuilder b = MakeBuilder(header);
    b.CreateCondBr(ctx_.GetInt1(false), body, exit);
  }
  {
    IRBuilder b = MakeBuilder(body);
    b.CreateBr(header);  // back edge
  }
  {
    IRBuilder b = MakeBuilder(exit);
    b.CreateRetVoid();
  }
  {
    IRBuilder b = MakeBuilder(dead);
    b.CreateUnreachable();
  }

  const std::vector<BasicBlock*> rpo = ReversePostorder(*f);
  ASSERT_EQ(rpo.size(), 4u);  // `dead` is unreachable: not in the order.
  const auto pos = [&](BasicBlock* bb) {
    return std::distance(rpo.begin(), std::find(rpo.begin(), rpo.end(), bb));
  };
  EXPECT_EQ(pos(entry), 0);
  // Forward edge entry->header precedes the header.
  EXPECT_LT(pos(entry), pos(header));
  // Back edge body->header: its source comes after the loop header.
  EXPECT_LT(pos(header), pos(body));
  // Forward edge header->exit precedes the exit.
  EXPECT_LT(pos(header), pos(exit));
}

TEST_F(CfgTest, ReachableBlocksExcludesUnreachable) {
  auto* f = MakeFunction("reach", ctx_.GetVoidType());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* dead = AddBlock(f, "dead");

  {
    IRBuilder b = MakeBuilder(entry);
    b.CreateRetVoid();
  }
  {
    IRBuilder b = MakeBuilder(dead);
    b.CreateUnreachable();
  }

  const std::set<BasicBlock*> reach = ReachableBlocks(*f);
  EXPECT_EQ(reach.size(), 1u);
  EXPECT_TRUE(reach.count(entry));
  EXPECT_FALSE(reach.count(dead));
}

TEST_F(CfgTest, BuildPredecessorMap) {
  auto* f = MakeFunction("map", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* then_bb = AddBlock(f, "if.then");
  BasicBlock* else_bb = AddBlock(f, "if.else");
  BasicBlock* join = AddBlock(f, "if.end");

  {
    IRBuilder b = MakeBuilder(entry);
    b.CreateCondBr(ctx_.GetInt1(true), then_bb, else_bb);
  }
  {
    IRBuilder b = MakeBuilder(then_bb);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(else_bb);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(join);
    b.CreateRetVoid();
  }

  const std::map<BasicBlock*, std::vector<BasicBlock*>> preds =
      BuildPredecessorMap(*f);
  EXPECT_EQ(preds.size(), 4u);
  EXPECT_EQ(preds.at(join), std::vector<BasicBlock*>({then_bb, else_bb}));
  EXPECT_EQ(preds.at(entry), std::vector<BasicBlock*>({}));
}

TEST_F(CfgTest, RemovePredecessorDropsPhiIncoming) {
  auto* f = MakeFunction("rmvpred", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* then_bb = AddBlock(f, "if.then");
  BasicBlock* else_bb = AddBlock(f, "if.else");
  BasicBlock* join = AddBlock(f, "if.end");
  PhiNode* phi = nullptr;

  {
    IRBuilder b = MakeBuilder(entry);
    b.CreateCondBr(ctx_.GetInt1(true), then_bb, else_bb);
  }
  {
    IRBuilder b = MakeBuilder(then_bb);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(else_bb);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(join);
    phi = b.CreatePhi(ctx_.GetInt32Type());
    phi->AddIncoming(ctx_.GetInt32(0), then_bb);
    phi->AddIncoming(ctx_.GetInt32(1), else_bb);
    b.CreateRet(phi);
  }

  RemovePredecessor(join, then_bb);
  EXPECT_EQ(phi->GetNumIncoming(), 1u);
  EXPECT_EQ(phi->GetIncomingValue(0), ctx_.GetInt32(1));
  EXPECT_EQ(phi->GetIncomingBlock(0), else_bb);
  EXPECT_EQ(phi->GetIncomingIndexForBlock(then_bb), PhiNode::kNotFound);
  // The terminator edge is the caller's: the edge set is unchanged here.
  EXPECT_EQ(Predecessors(join), std::vector<BasicBlock*>({then_bb, else_bb}));
}

TEST_F(CfgTest, RedirectPredecessorsRewritesEdgesAndPhiBlocks) {
  auto* f = MakeFunction("redir", ctx_.GetInt32Type());
  BasicBlock* entry = AddBlock(f, "entry");
  BasicBlock* old = AddBlock(f, "old");
  BasicBlock* mid = AddBlock(f, "mid");
  BasicBlock* join = AddBlock(f, "join");
  PhiNode* phi = nullptr;
  BranchInst* entry_br = nullptr;

  {
    IRBuilder b = MakeBuilder(entry);
    entry_br = b.CreateBr(old);
  }
  {
    IRBuilder b = MakeBuilder(old);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(mid);
    b.CreateBr(join);
  }
  {
    IRBuilder b = MakeBuilder(join);
    phi = b.CreatePhi(ctx_.GetInt32Type());
    phi->AddIncoming(ctx_.GetInt32(0), old);
    b.CreateRet(phi);
  }

  EXPECT_TRUE(RedirectPredecessors(old, mid));
  EXPECT_EQ(entry_br->GetDest(), mid);
  EXPECT_EQ(phi->GetIncomingBlock(0), mid);
  EXPECT_TRUE(old->UseEmpty());
  // Nothing left to redirect.
  EXPECT_FALSE(RedirectPredecessors(old, mid));
}

}  // namespace
}  // namespace bcc::ir
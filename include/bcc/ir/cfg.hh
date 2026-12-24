#pragma once

#include <algorithm>
#include <cassert>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "bcc/ir/basic_block.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/instruction.hh"

namespace bcc::ir {

/// \brief The successors of \p bb 's terminator in operand order: br -> dest,
///        condbr -> {true, false}, switch -> {default, case dests...},
///        ret/unreachable/unterminated -> {} (llvm/IR/CFG.h succ_begin/end).
inline std::vector<BasicBlock*> Successors(const BasicBlock* bb) {
  std::vector<BasicBlock*> out;
  const Instruction* term = bb->GetTerminator();
  if (term == nullptr) return out;
  const auto push = [&](const BasicBlock* dest) {
    out.push_back(const_cast<BasicBlock*>(dest));
  };
  switch (term->GetOpcode()) {
    case Opcode::kBr:
      push(term->As<BranchInst>()->GetDest());
      break;
    case Opcode::kCondBr: {
      const auto* br = term->As<BranchInst>();
      push(br->GetTrueDest());
      push(br->GetFalseDest());
      break;
    }
    case Opcode::kSwitch: {
      const auto* sw = term->As<SwitchInst>();
      push(sw->GetDefaultDest());
      for (unsigned i = 0, n = sw->GetNumCases(); i < n; ++i)
        push(sw->GetCaseDest(i));
      break;
    }
    default:  // ret, unreachable: no successors
      break;
  }
  return out;
}

/// \brief The predecessors of \p bb : every block whose terminator branches
///        to it, in function block order, deduplicated. Computed, not
///        stored — O(uses of bb + blocks), the deliberate LLVM-shaped
///        simplification (a pass that queries repeatedly builds one table
///        with BuildPredecessorMap). Phi incoming-block slots reference bb
///        too but are not edges, so phi users are skipped
///        (llvm/IR/CFG.h pred_begin/end filters PHINodes the same way);
///        output order is the function's block order, not use-list order
///        (use lists are most-recently-linked first — unstable).
inline std::vector<BasicBlock*> Predecessors(const BasicBlock* bb) {
  std::vector<BasicBlock*> out;
  for (const Use* u = bb->UseBegin(); u != nullptr; u = u->GetNext()) {
    const auto* user = u->GetUser()->As<Instruction>();
    if (!user || !user->IsTerminator()) continue;
    BasicBlock* pred = user->GetParent();
    if (pred == nullptr) continue;  // not inserted yet (builder scratch state)
    if (std::find(out.begin(), out.end(), pred) == out.end())
      out.push_back(pred);
  }
  if (const Function* f = bb->GetParent(); f != nullptr) {
    // Stable, deterministic order: the function's block order.
    std::map<const BasicBlock*, size_t> order;
    size_t i = 0;
    for (const auto& blk : f->GetBlocks()) order[blk.get()] = i++;
    std::sort(out.begin(), out.end(),
              [&](const BasicBlock* a, const BasicBlock* b) {
                return order.at(a) < order.at(b);
              });
  }
  return out;
}

/// \brief One-shot predecessor table for the whole function (for passes
///        that query predecessors repeatedly).
inline std::map<BasicBlock*, std::vector<BasicBlock*>> BuildPredecessorMap(
    const Function& f) {
  std::map<BasicBlock*, std::vector<BasicBlock*>> out;
  for (const auto& bb : f.GetBlocks()) out[bb.get()] = Predecessors(bb.get());
  return out;
}

/// \brief Reverse postorder of the blocks reachable from the entry block
///        (successor order, first-seen wins — deterministic). Unreachable
///        blocks are not in the result. Does not modify the IR.
inline std::vector<BasicBlock*> ReversePostorder(const Function& f) {
  std::vector<BasicBlock*> post;
  BasicBlock* entry = f.GetEntryBlock();
  if (entry == nullptr) return post;
  std::set<const BasicBlock*> visited{entry};
  std::vector<std::pair<BasicBlock*, size_t>> stack{{entry, 0}};
  while (!stack.empty()) {
    const std::vector<BasicBlock*> succs = Successors(stack.back().first);
    if (stack.back().second < succs.size()) {
      BasicBlock* succ = succs[stack.back().second++];
      if (visited.insert(succ).second) stack.push_back({succ, 0});
    } else {
      post.push_back(stack.back().first);
      stack.pop_back();
    }
  }
  std::reverse(post.begin(), post.end());
  return post;
}

/// \brief The blocks reachable from the entry block; blocks of \p f not in
///        the result are unreachable (and are SimplifyCFG's deletion
///        candidates).
inline std::set<BasicBlock*> ReachableBlocks(const Function& f) {
  const std::vector<BasicBlock*> rpo = ReversePostorder(f);
  return std::set<BasicBlock*>(rpo.begin(), rpo.end());
}

/// \brief Redirects every branch target and phi incoming-block reference
///        of \p from to \p to (LLVM's redirect-predecessors idiom: a block's
///        users are the terminators branching to it, so one RAUW moves
///        every edge). Phi incoming VALUES for the redirected edges are the
///        caller's policy (see the simplify-cfg design). Returns whether
///        anything changed.
inline bool RedirectPredecessors(BasicBlock* from, BasicBlock* to) {
  assert(from != nullptr && to != nullptr);
  if (from == to || from->UseEmpty()) return false;
  from->ReplaceAllUsesWith(to);
  return true;
}

/// \brief Removes the predecessor edge semantics of \p pred from \p bb 's
///        phis: every phi in \p bb loses its incoming from \p pred. Call
///        this after (or while) redirecting/deleting \p pred 's terminator
///        edge (llvm::BasicBlock::removePredecessor); the terminator change
///        itself is the caller's.
inline void RemovePredecessor(BasicBlock* bb, BasicBlock* pred) {
  for (const auto& inst : bb->GetInstructions()) {
    if (PhiNode* phi = inst->As<PhiNode>(); phi != nullptr) {
      const unsigned idx = phi->GetIncomingIndexForBlock(pred);
      if (idx != PhiNode::kNotFound) phi->RemoveIncomingValue(idx);
    }
  }
}

}  // namespace bcc::ir
#pragma once

#include <algorithm>
#include <cassert>
#include <memory>
#include <utility>
#include <vector>

#include "bcc/ir/instruction.hh"

namespace bcc::ir {

class Function;

/// \brief An ordered list of instructions ending (in well-formed IR) with a
///        single terminator. Owns its instructions. As a Value it is a
///        branch target; blocks have no meaningful type (GetType() is null).
class BasicBlock final : public Value {
 public:
  explicit BasicBlock(std::string name_hint)
      : Value(ValueKind::kBasicBlock, nullptr) {
    SetName(std::move(name_hint));
  }

  /// Drops every instruction's operand links (so sibling values' use
  /// lists are not touched after this block's instructions die), then
  /// asserts the block is no longer anyone's branch target: callers
  /// redirect edges first (RAUW on the block).
  ~BasicBlock() {
    for (const auto& inst : insts_) inst->DropAllReferences();
    assert(UseEmpty() && "basic block destroyed while still a branch target");
  }

  Function* GetParent() const noexcept { return parent_; }
  void SetParent(Function* f) noexcept { parent_ = f; }

  Instruction* Append(std::unique_ptr<Instruction> inst) {
    Instruction* raw = inst.get();
    raw->SetParent(this);
    insts_.push_back(std::move(inst));
    return raw;
  }

  /// Inserts before position \p index (used for the entry-block alloca
  /// insertion point).
  Instruction* Insert(size_t index, std::unique_ptr<Instruction> inst) {
    Instruction* raw = inst.get();
    raw->SetParent(this);
    insts_.insert(insts_.begin() + static_cast<ptrdiff_t>(index),
                  std::move(inst));
    return raw;
  }

  const std::vector<std::unique_ptr<Instruction>>& GetInstructions()
      const noexcept {
    return insts_;
  }
  bool IsEmpty() const noexcept { return insts_.empty(); }
  size_t Size() const noexcept { return insts_.size(); }

  /// The terminator, or null if the block is not yet terminated.
  const Instruction* GetTerminator() const noexcept {
    return const_cast<BasicBlock*>(this)->GetTerminator();
  }
  Instruction* GetTerminator() noexcept {
    if (insts_.empty() || !insts_.back()->IsTerminator()) return nullptr;
    return insts_.back().get();
  }
  bool IsTerminated() const noexcept { return GetTerminator() != nullptr; }

  /// This instruction's position in the block; asserts it is here.
  ptrdiff_t GetIndex(const Instruction* inst) const {
    auto it = std::find_if(insts_.begin(), insts_.end(),
                           [&](const std::unique_ptr<Instruction>& p) {
                             return p.get() == inst;
                           });
    assert(it != insts_.end() && "instruction not in this block");
    return it - insts_.begin();
  }

  //===--------------------------------------------------------------------===//
  // Container surgery (Step 0.2): inserts, removal, replacement.
  //===--------------------------------------------------------------------===//

  /// Inserts \p inst before \p pos. A null \p pos appends to an
  /// unterminated block (the builder's flow).
  Instruction* InsertBefore(Instruction* pos,
                            std::unique_ptr<Instruction> inst) {
    assert((pos == nullptr || pos->GetParent() == this) && "bad position");
    assert((pos != nullptr || !IsTerminated()) &&
           "inserting at the end of a terminated block");
    Instruction* raw = inst.get();
    raw->SetParent(this);
    if (pos == nullptr) {
      insts_.push_back(std::move(inst));
    } else {
      insts_.insert(insts_.begin() + GetIndex(pos), std::move(inst));
    }
    return raw;
  }

  /// Inserts \p inst right after \p pos (never after the terminator).
  Instruction* InsertAfter(Instruction* pos,
                           std::unique_ptr<Instruction> inst) {
    assert(pos != nullptr && pos->GetParent() == this && "bad position");
    assert(!pos->IsTerminator() && "inserting after the terminator");
    Instruction* raw = inst.get();
    raw->SetParent(this);
    insts_.insert(insts_.begin() + GetIndex(pos) + 1, std::move(inst));
    return raw;
  }

  /// Inserts a phi at the top of the phi region (after the existing phi
  /// prefix, before the first non-phi instruction).
  PhiNode* PrependPhi(std::unique_ptr<PhiNode> phi) {
    size_t idx = 0;
    while (idx < insts_.size() &&
           insts_[idx]->GetOpcode() == Opcode::kPhi) {
      ++idx;
    }
    PhiNode* raw = phi.get();
    raw->SetParent(this);
    insts_.insert(insts_.begin() + static_cast<ptrdiff_t>(idx),
                  std::move(phi));
    return raw;
  }

  /// Removes and destroys \p inst. Asserts it has no users (RAUW or drop
  /// uses first) and that it is not the terminator — replace a terminator
  /// with ReplaceInstruction, or remove the whole block with
  /// Function::EraseBlock.
  void EraseInstruction(Instruction* inst) {
    assert(inst != nullptr && inst->GetParent() == this);
    assert(!inst->IsTerminator() && "erasing a terminator");
    // ~Instruction drops references and asserts this instruction has no
    // remaining users.
    insts_.erase(insts_.begin() + GetIndex(inst));
  }

  /// Detaches \p inst (parent cleared) without destroying it; the caller
  /// re-inserts it elsewhere (InsertBefore/PrependPhi) or destroys it
  /// (which asserts it has no users).
  std::unique_ptr<Instruction> RemoveInstruction(Instruction* inst) {
    auto it = insts_.begin() + GetIndex(inst);
    std::unique_ptr<Instruction> owned = std::move(*it);
    insts_.erase(it);
    owned->SetParent(nullptr);
    return owned;
  }

  /// Replaces \p inst with \p nu: redirects \p inst's uses to \p nu,
  /// inserts \p nu at \p inst's position, destroys \p inst. The
  /// replacement must match the replaced instruction's terminator-ness
  /// (the block keeps its terminator last).
  void ReplaceInstruction(Instruction* inst,
                          std::unique_ptr<Instruction> nu) {
    assert(inst != nullptr && inst->GetParent() == this);
    assert(nu != nullptr && "replacement must not be null");
    assert(inst->IsTerminator() == nu->IsTerminator() &&
           "terminator-ness must match");
    inst->ReplaceAllUsesWith(nu.get());
    Instruction* raw = nu.get();
    raw->SetParent(this);
    const ptrdiff_t idx = GetIndex(inst);
    insts_.insert(insts_.begin() + idx, std::move(nu));  // inst now at idx+1
    insts_.erase(insts_.begin() + idx + 1);
  }

  /// Unlinks every instruction's operand uses (LLVM
  /// BasicBlock::dropAllReferences). Idempotent.
  void DropAllReferences() {
    for (const auto& inst : insts_) inst->DropAllReferences();
  }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kBasicBlock;
  }

 private:
  Function* parent_ = nullptr;
  std::vector<std::unique_ptr<Instruction>> insts_;
};

}  // namespace bcc::ir

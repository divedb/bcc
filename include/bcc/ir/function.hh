#pragma once

#include <algorithm>
#include <cassert>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "bcc/ir/basic_block.hh"
#include "bcc/ir/value.hh"

namespace bcc::ir {

/// \brief A function declaration or definition. An empty block list means a
///        declaration (printed as `declare`). As a Value it is the function's
///        address (type `ptr`). Owns its arguments and blocks.
class Function final : public GlobalValue {
 public:
  Function(const Type* ptr_type, std::string name, const FunctionType* fn_type,
           Linkage linkage)
      : GlobalValue(ValueKind::kFunction, ptr_type, std::move(name), linkage),
        fn_type_(fn_type) {
    const auto& params = fn_type->GetParams();
    args_.reserve(params.size());
    for (unsigned i = 0; i < params.size(); ++i) {
      args_.push_back(std::make_unique<Argument>(params[i], this, i));
    }
  }

  /// Drops every instruction's operand links (LLVM
  /// Function::dropAllReferences). Idempotent.
  void DropAllReferences() {
    for (const auto& bb : blocks_) {
      for (const auto& inst : bb->GetInstructions()) {
        inst->DropAllReferences();
      }
    }
  }

  /// Runs DropAllReferences before block and argument destruction, so no
  /// use-list write ever targets a dying value (blocks are destroyed
  /// before the arguments they may reference).
  ~Function() { DropAllReferences(); }

  const FunctionType* GetFunctionType() const noexcept { return fn_type_; }
  const Type* GetReturnType() const noexcept {
    return fn_type_->GetReturnType();
  }

  unsigned GetNumArgs() const noexcept {
    return static_cast<unsigned>(args_.size());
  }
  Argument* GetArg(unsigned i) const noexcept { return args_[i].get(); }

  bool IsDeclaration() const noexcept { return blocks_.empty(); }

  BasicBlock* AppendBlock(std::unique_ptr<BasicBlock> bb) {
    BasicBlock* raw = bb.get();
    raw->SetParent(this);
    blocks_.push_back(std::move(bb));
    return raw;
  }

  /// Inserts \p bb right after \p pos (block order change; the entry block
  /// only changes if \p pos is null — use with care).
  void InsertBlockAfter(BasicBlock* pos, std::unique_ptr<BasicBlock> bb) {
    assert(pos != nullptr && pos->GetParent() == this);
    assert(bb != nullptr && bb->GetParent() == nullptr &&
           "block already owned elsewhere; RemoveBlock it first");
    BasicBlock* raw = bb.get();
    raw->SetParent(this);
    auto it = std::find_if(blocks_.begin(), blocks_.end(),
                            [&](const std::unique_ptr<BasicBlock>& p) {
                              return p.get() == pos;
                            });
    assert(it != blocks_.end() && "block not in this function");
    blocks_.insert(it + 1, std::move(bb));
  }

  /// Detaches \p bb (the caller re-inserts it elsewhere or destroys it).
  /// Asserts nothing branches to \p bb or lists it as a phi incoming
  /// block: redirect the edges (ReplaceAllUsesWith on the block /
  /// RedirectPredecessors in cfg.hh) first.
  std::unique_ptr<BasicBlock> RemoveBlock(BasicBlock* bb) {
    assert(bb != nullptr && bb->GetParent() == this);
    assert(bb->UseEmpty() &&
           "removing a block that is still a branch target");
    auto it = std::find_if(blocks_.begin(), blocks_.end(),
                            [&](const std::unique_ptr<BasicBlock>& p) {
                              return p.get() == bb;
                            });
    assert(it != blocks_.end() && "block not in this function");
    std::unique_ptr<BasicBlock> owned = std::move(*it);
    blocks_.erase(it);
    owned->SetParent(nullptr);
    return owned;
  }

  /// Unlinks every instruction in \p bb from its operands, then removes
  /// and destroys the block (LLVM's erase-from-parent for blocks).
  void EraseBlock(BasicBlock* bb) {
    bb->DropAllReferences();
    RemoveBlock(bb);
  }

  const std::vector<std::unique_ptr<BasicBlock>>& GetBlocks() const noexcept {
    return blocks_;
  }

  BasicBlock* GetEntryBlock() const noexcept {
    return blocks_.empty() ? nullptr : blocks_.front().get();
  }

  /// Whether any call/initializer references this declaration (declarations
  /// are only printed when used, like Clang's deferred decls).
  bool IsUsed() const noexcept { return is_used_; }
  void SetUsed() noexcept { is_used_ = true; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kFunction;
  }

 private:
  const FunctionType* fn_type_;
  std::vector<std::unique_ptr<Argument>> args_;
  std::vector<std::unique_ptr<BasicBlock>> blocks_;
  bool is_used_ = false;
};

}  // namespace bcc::ir

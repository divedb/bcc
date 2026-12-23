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
///        declaration (printed as `declare`); codegen appends blocks to turn
///        it into a definition. As a Value it is the function's address
///        (type `ptr`). Owns its arguments and blocks.
class Function final : public GlobalValue {
 public:
  /// \brief Builds a declaration: the Argument list is populated from
  ///        \p fn_type's parameter types and the block list starts empty.
  ///
  /// \param ptr_type The type of the function's address (always `ptr`).
  /// \param name     The symbol name, without '@' (e.g. "main", "printf").
  /// \param fn_type  The signature (return type, parameter types, variadic
  ///                 flag); owned by the module's IRContext.
  /// \param linkage  External/internal/private visibility (`static` C
  ///                 functions are internal).
  Function(const Type* ptr_type, std::string name, const FunctionType* fn_type,
           Linkage linkage)
      : GlobalValue(ValueKind::kFunction, ptr_type, std::move(name), linkage),
        fn_type_(fn_type) {
    const auto& params = fn_type->GetParamInfos();
    args_.reserve(params.size());

    for (unsigned i = 0; i < params.size(); ++i) {
      args_.push_back(std::make_unique<Argument>(params[i].type, this, i));
    }
  }

  /// \brief Drops every instruction's operand links in every block (LLVM
  ///        Function::dropAllReferences). Idempotent.
  void DropAllReferences() {
    for (const auto& bb : blocks_) {
      for (const auto& inst : bb->GetInstructions()) {
        inst->DropAllReferences();
      }
    }
  }

  /// \brief Runs DropAllReferences before block and argument destruction, so no
  ///        use-list write ever targets a dying value (blocks are destroyed
  ///        before the arguments they may reference).
  ~Function() { DropAllReferences(); }

  /// \brief The signature this function was created with (return type,
  ///        parameter types, variadic flag).
  const FunctionType* GetFunctionType() const noexcept { return fn_type_; }

  /// \brief The `noreturn` function attribute (LangRef: "this function
  ///        never returns normally"). Set from the FunctionDecl's
  ///        _Noreturn specifier or `__attribute__((noreturn))`; the
  ///        printer emits it on define/declare lines, and call sites to
  ///        noreturn functions are followed by `unreachable`.
  bool IsNoreturn() const noexcept { return noreturn_; }
  void SetNoReturn(bool n = true) noexcept { noreturn_ = n; }

  /// \brief The return type from the signature.
  const Type* GetReturnType() const noexcept {
    return fn_type_->GetReturnType();
  }

  /// \brief The number of formal arguments, from the signature.
  unsigned GetNumArgs() const noexcept {
    return static_cast<unsigned>(args_.size());
  }

  /// \brief The \p i-th formal argument, in signature order.
  ///
  /// \param i Zero-based index; must be < GetNumArgs().
  /// \return  The Argument; as a Value it is the parameter's SSA name.
  Argument* GetArg(unsigned i) const noexcept { return args_[i].get(); }

  /// \brief True while the block list is empty, i.e. only a signature exists
  ///        (prints as `declare` when used); false after the first
  ///        AppendBlock.
  bool IsDeclaration() const noexcept { return blocks_.empty(); }

  //===--------------------------------------------------------------------===//
  // Block list mutation. The block list is the function's body in layout
  // (printing) order; the first block is the entry block.
  //===--------------------------------------------------------------------===//

  /// \brief Appends \p bb at the end of the block list and returns it. The
  ///        function takes ownership and becomes the block's parent; the
  ///        returned pointer stays valid for the function's lifetime. The
  ///        first append turns a declaration into a definition.
  ///
  /// \param bb The block to append; must not already have a parent.
  /// \return   The appended BasicBlock.
  BasicBlock* AppendBlock(std::unique_ptr<BasicBlock> bb) {
    BasicBlock* raw = bb.get();
    raw->SetParent(this);
    blocks_.push_back(std::move(bb));

    return raw;
  }

  /// \brief Inserts \p bb right after \p pos (a block-order change; the
  ///        entry block is unaffected — insertion never lands at index 0).
  ///
  /// \param pos The existing block to insert after; must belong to this
  ///            function.
  /// \param bb  The block to insert; must not already have a parent —
  ///            RemoveBlock it first if it does.
  void InsertBlockAfter(BasicBlock* pos, std::unique_ptr<BasicBlock> bb) {
    assert(pos != nullptr && pos->GetParent() == this);
    assert(bb != nullptr && bb->GetParent() == nullptr &&
           "block already owned elsewhere; RemoveBlock it first");
    BasicBlock* raw = bb.get();
    raw->SetParent(this);
    auto it = std::find_if(
        blocks_.begin(), blocks_.end(),
        [&](const std::unique_ptr<BasicBlock>& p) { return p.get() == pos; });
    assert(it != blocks_.end() && "block not in this function");
    blocks_.insert(it + 1, std::move(bb));
  }

  /// \brief Detaches \p bb without destroying it (the caller re-inserts it
  ///        elsewhere or destroys it). Asserts nothing branches to \p bb or
  ///        lists it as a phi incoming block: redirect the edges
  ///        (ReplaceAllUsesWith on the block / RedirectPredecessors in
  ///        cfg.hh) first.
  ///
  /// \param bb The block to detach; must belong to this function.
  /// \return   Ownership of the detached block, with its parent cleared.
  std::unique_ptr<BasicBlock> RemoveBlock(BasicBlock* bb) {
    assert(bb != nullptr && bb->GetParent() == this);
    assert(bb->UseEmpty() && "removing a block that is still a branch target");
    auto it = std::find_if(
        blocks_.begin(), blocks_.end(),
        [&](const std::unique_ptr<BasicBlock>& p) { return p.get() == bb; });
    assert(it != blocks_.end() && "block not in this function");
    std::unique_ptr<BasicBlock> owned = std::move(*it);
    blocks_.erase(it);
    owned->SetParent(nullptr);

    return owned;
  }

  /// \brief Unlinks every instruction in \p bb from its operands, then
  ///        removes and destroys the block (LLVM's erase-from-parent for
  ///        blocks).
  ///
  /// \param bb The block to destroy; must belong to this function and no
  ///           longer be a branch target (see RemoveBlock).
  void EraseBlock(BasicBlock* bb) {
    bb->DropAllReferences();
    RemoveBlock(bb);
  }

  /// \brief All basic blocks in layout order (the printer's emission order).
  const std::vector<std::unique_ptr<BasicBlock>>& GetBlocks() const noexcept {
    return blocks_;
  }

  /// \brief The first block in layout order, or null for a declaration.
  BasicBlock* GetEntryBlock() const noexcept {
    return blocks_.empty() ? nullptr : blocks_.front().get();
  }

  /// \brief Whether any call/initializer references this declaration
  ///        (declarations are only printed when used, like Clang's deferred
  ///        decls).
  bool IsUsed() const noexcept { return is_used_; }

  /// \brief Marks the function as referenced so its declaration is printed.
  void SetUsed() noexcept { is_used_ = true; }

  /// \brief LLVM-style RTTI predicate for Value::As<Function>().
  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kFunction;
  }

 private:
  const FunctionType* fn_type_;
  std::vector<std::unique_ptr<Argument>> args_;
  std::vector<std::unique_ptr<BasicBlock>> blocks_;
  bool noreturn_ = false;
  bool is_used_ = false;
};

}  // namespace bcc::ir

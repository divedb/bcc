#pragma once

#include <algorithm>
#include <cassert>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bcc/ir/function.hh"
#include "bcc/ir/ir_context.hh"
#include "bcc/ir/value.hh"

namespace bcc::ir {

/// \brief One translation unit's worth of IR: global variables and
///        functions, plus the IRContext that owns all types and constants.
class Module {
 public:
  Module() = default;

  Module(const Module&) = delete;
  Module& operator=(const Module&) = delete;

  /// Unlinks every operand of every instruction in every function before
  /// any function dies: functions_ is destroyed element-wise, and a
  /// cross-function operand (a call) must not touch the freed memory of
  /// an already-destroyed callee during its own teardown.
  ~Module() {
    for (const auto& f : functions_) f->DropAllReferences();
  }

  /// \brief The context that owns and uniques all types and constants in
  ///        this module.
  IRContext& GetContext() noexcept { return ctx_; }
  const IRContext& GetContext() const noexcept { return ctx_; }

  /// \brief Appends a global variable to the module and returns it. The
  ///        module takes ownership; the returned pointer stays valid for the
  ///        module's lifetime. Callers are responsible for keeping names
  ///        unique — no deduplication is done here (GetOrCreateGlobal in
  ///        codegen handles that).
  ///
  /// \param name        The symbol name, without '@' (e.g. "x", ".str.0").
  /// \param value_type  The type of the stored object (prints after
  ///                    `global`/`constant`), e.g. `i32` or `[4 x i8]`.
  /// \param initializer The constant initializer, or null for a declaration
  ///                    (prints as `external global`); may be attached later
  ///                    via GlobalVariable::SetInitializer.
  /// \param linkage     External/internal/private visibility.
  /// \param is_const    True prints `constant` instead of `global` (from a
  ///                    const-qualified C object or a string literal).
  /// \param align       Byte alignment printed after the initializer; comes
  ///                    from the AST, not from the IR type.
  /// \return The new GlobalVariable; as a Value it is the object's address
  /// (type `ptr`), usable directly as an operand.
  GlobalVariable* CreateGlobal(std::string name, const Type* value_type,
                               const Constant* initializer, Linkage linkage,
                               bool is_const, uint64_t align) {
    auto gv = std::make_unique<GlobalVariable>(
        ctx_.GetPointerType(), std::move(name), value_type, initializer,
        linkage, is_const, align);
    GlobalVariable* raw = gv.get();
    globals_.push_back(std::move(gv));

    return raw;
  }

  /// \brief Appends a function to the module and returns it. The module
  ///        takes ownership; the returned pointer stays valid for the
  ///        module's lifetime. The function starts out as a declaration —
  ///        blocks are appended by codegen to turn it into a definition.
  ///        No name deduplication is done here.
  ///
  /// \param name     The symbol name, without '@' (e.g. "main", "printf").
  /// \param fn_type  The function signature (return type, parameter types,
  ///                 variadic flag); also determines the Argument list.
  /// \param linkage  External/internal/private visibility (`static` C
  ///                 functions are internal).
  /// \return The new Function; as a Value it is the function's address
  ///         (type `ptr`).
  Function* CreateFunction(std::string name, const FunctionType* fn_type,
                           Linkage linkage) {
    auto f = std::make_unique<Function>(ctx_.GetPointerType(), std::move(name),
                                        fn_type, linkage);
    Function* raw = f.get();
    functions_.push_back(std::move(f));

    return raw;
  }

  /// \brief Finds a function by symbol name.
  ///
  /// \param name The name passed to CreateFunction, without '@'.
  /// \return     The first Function with that name, or null if none exists.
  Function* GetFunction(std::string_view name) const noexcept {
    for (const auto& f : functions_) {
      if (f->GetName() == name) return f.get();
    }

    return nullptr;
  }

  /// \brief Finds a global variable by symbol name.
  ///
  /// \param name The name passed to CreateGlobal, without '@'.
  /// \return The first GlobalVariable with that name, or null if none exists.
  GlobalVariable* GetGlobal(std::string_view name) const noexcept {
    for (const auto& g : globals_) {
      if (g->GetName() == name) return g.get();
    }

    return nullptr;
  }

  /// \brief All global variables in creation order (the printer's
  ///        emission order).
  const std::vector<std::unique_ptr<GlobalVariable>>& GetGlobals()
      const noexcept {
    return globals_;
  }

  /// \brief All functions in creation order (the printer's emission order).
  const std::vector<std::unique_ptr<Function>>& GetFunctions() const noexcept {
    return functions_;
  }

  //===--------------------------------------------------------------------===//
  // Entity removal (Step 0.2). Deleting a still-referenced symbol is a
  // programming error, so these assert on the use list.
  //===--------------------------------------------------------------------===//

  /// Removes and destroys \p f. Asserts nothing references it (no calls,
  /// no initializer mentions): RAUW or erase the referencing instructions
  /// first.
  void EraseFunction(Function* f) {
    assert(f != nullptr && f->UseEmpty() &&
           "erasing a function that is still called");
    auto it = std::find_if(functions_.begin(), functions_.end(),
                           [&](const std::unique_ptr<Function>& p) {
                             return p.get() == f;
                           });
    assert(it != functions_.end() && "function not in this module");
    functions_.erase(it);
  }

  /// Removes and destroys \p g. Asserts nothing references its address.
  void EraseGlobal(GlobalVariable* g) {
    assert(g != nullptr && g->UseEmpty() &&
           "erasing a global that is still referenced");
    auto it = std::find_if(globals_.begin(), globals_.end(),
                           [&](const std::unique_ptr<GlobalVariable>& p) {
                             return p.get() == g;
                           });
    assert(it != globals_.end() && "global not in this module");
    globals_.erase(it);
  }

 private:
  IRContext ctx_;
  std::vector<std::unique_ptr<GlobalVariable>> globals_;
  std::vector<std::unique_ptr<Function>> functions_;
};

}  // namespace bcc::ir

#pragma once

#include <cstdint>

namespace bcc::ir {

class Value;
class Instruction;

/// \brief One operand slot of an Instruction and, at the same time, one
///        node of the used Value's intrusive doubly-linked use list
///        (LLVM's llvm/IR/Use.h shape, embedded in an operand vector
///        instead of a trailing object array).
///
/// A Use is the def-use edge in both directions: `Get()` reads the used
/// value, `GetUser()`/`GetOperandIndex()` locate the slot that holds it.
/// Operand mutation goes only through Use::Set (directly or via
/// Value::ReplaceAllUsesWith), which unlinks from the old value's list and
/// links into the new one — there is no path that can desynchronize the
/// two sides.
///
/// Use nodes live inside Instruction's operand std::vector, so growing it
/// may relocate them. Instruction::AddOperand detaches every use before
/// growing and re-attaches afterwards; nothing in bcc holds a Use*
/// across operand insertion.
class Use {
 public:
  Use() = default;

  Use(const Use&) = delete;
  Use& operator=(const Use&) = delete;
  Use(Use&&) = default;
  /// Takes over \p o 's position in the use list (neighbors re-point to
  /// this) after unlinking this slot's current node — the shape
  /// std::vector::erase needs to shift operand slots down (phi incoming /
  /// switch case removal). \p o is left unlinked and unreadable.
  Use& operator=(Use&&) noexcept;
  ~Use() = default;

  /// The used value.
  const Value* Get() const noexcept { return val_; }
  /// The instruction whose operand slot this is.
  Instruction* GetUser() const noexcept { return user_; }
  unsigned GetOperandIndex() const noexcept { return idx_; }
  /// Next use of the same value, or null (list order is
  /// most-recently-linked first).
  Use* GetNext() const noexcept { return next_; }

  /// THE mutation primitive: retarget this slot to \p to. Debug-asserts
  /// that the two values' types are compatible (equal, or both branch
  /// targets, whose type is null).
  void Set(const Value* to);

 private:
  friend class Value;
  friend class Instruction;

  /// Claims a default-constructed slot for \p user at \p idx holding \p v,
  /// linking into v's use list. Called by Instruction only (after
  /// emplace_back, so the allocator never needs a private ctor).
  void Init(Instruction* user, unsigned idx, const Value* v);

  /// (Re-)link into val_'s use list; no-op when already linked or val_ is
  /// null.
  void Attach();
  /// Unlink from val_'s use list; no-op when not linked. Keeps val_ so the
  /// operand stays readable (matches detaching for destruction only).
  void Detach();

  const Value* val_ = nullptr;
  Instruction* user_ = nullptr;
  unsigned idx_ = 0;
  Use* prev_ = nullptr;
  Use* next_ = nullptr;
  bool linked_ = false;
};

}  // namespace bcc::ir

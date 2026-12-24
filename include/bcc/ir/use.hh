#pragma once

#include <utility>

namespace bcc::ir {

class Value;
class User;

/// \brief One operand slot of a User and, at the same time, one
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
/// Moving a slot repairs the intrusive links. Pointers to slots are
/// invalidated by operand insertion or erasure.
class Use {
 public:
  Use() = default;

  Use(const Use&) = delete;
  Use& operator=(const Use&) = delete;
  Use(Use&& other) noexcept { *this = std::move(other); }
  /// Takes over \p o 's position in the use list (neighbors re-point to
  /// this) after unlinking this slot's current node — the shape
  /// std::vector::erase needs to shift operand slots down (phi incoming /
  /// switch case removal). \p o is left unlinked and unreadable.
  Use& operator=(Use&&) noexcept;
  ~Use() { Detach(); }

  /// The used value.
  const Value* Get() const noexcept { return val_; }
  /// The user whose operand slot this is.
  User* GetUser() const noexcept { return user_; }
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
  friend class User;

  /// Claims a default-constructed slot for \p user at \p idx holding \p v,
  /// linking into v's use list. Called by User only (after
  /// emplace_back, so the allocator never needs a private ctor).
  void Init(User* user, unsigned idx, const Value* v);

  /// (Re-)link into val_'s use list; no-op when already linked or val_ is
  /// null.
  void Attach();
  /// Unlink from val_'s use list; no-op when not linked. Keeps val_ so the
  /// operand stays readable (matches detaching for destruction only).
  void Detach();

  const Value* val_ = nullptr;
  User* user_ = nullptr;
  unsigned idx_ = 0;
  // Address of the pointer to this node: the list head or the previous
  // node's next_. Null when detached, otherwise *prev_ == this.
  Use** prev_ = nullptr;
  Use* next_ = nullptr;
};

}  // namespace bcc::ir

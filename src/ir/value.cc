#include "bcc/ir/value.hh"

#include <cassert>

namespace bcc::ir {

int64_t ConstantInt::GetSExtValue() const noexcept {
  unsigned bits = GetType()->As<IntegerType>()->GetBits();
  if (bits >= 64) return static_cast<int64_t>(value_);
  uint64_t mask = (uint64_t{1} << bits) - 1;
  uint64_t v = value_ & mask;
  if (v & (uint64_t{1} << (bits - 1))) v |= ~mask;
  return static_cast<int64_t>(v);
}

/// Types are compatible for substitution when both slots are branch
/// targets (null type) or the types are identical.
static bool TypesCompatible(const Value* from, const Value* to) noexcept {
  return (from->GetType() == nullptr && to->GetType() == nullptr) ||
         from->GetType() == to->GetType();
}

void Value::ReplaceAllUsesWith(const Value* to) const {
  if (to == this) return;
  assert(TypesCompatible(this, to) && "RAUW with incompatible type");
  // Use::Set unlinks from this list while we walk it, so repeatedly taking
  // the head drains the list.
  while (Use* u = use_list_) u->Set(to);
}

void Use::Init(Instruction* user, unsigned idx, const Value* v) {
  user_ = user;
  idx_ = idx;
  val_ = v;
  Attach();
}

void Use::Set(const Value* to) {
  if (to == val_) return;
  assert(val_ != nullptr && "setting an uninitialized use slot");
  assert(TypesCompatible(val_, to) && "operand type mismatch");
  Detach();
  val_ = to;
  Attach();
}

void Use::Attach() {
  if (linked_ || val_ == nullptr) return;
  prev_ = nullptr;
  next_ = val_->use_list_;
  if (next_) next_->prev_ = this;
  val_->use_list_ = this;
  linked_ = true;
}

void Use::Detach() {
  if (!linked_) return;
  if (prev_) {
    prev_->next_ = next_;
  } else {
    val_->use_list_ = next_;
  }
  if (next_) next_->prev_ = prev_;
  prev_ = next_ = nullptr;
  linked_ = false;
}

}  // namespace bcc::ir

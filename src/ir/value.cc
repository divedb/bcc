#include "bcc/ir/value.hh"

#include <cassert>
#include <utility>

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

void Use::Init(User* user, unsigned idx, const Value* v) {
  user_ = user;
  idx_ = idx;
  val_ = v;
  Attach();
}

void Use::Set(const Value* to) {
  if (to == val_) return;
  assert(val_ != nullptr && "setting an uninitialized use slot");
  assert((!user_->IsConstant() || to->IsConstant()) &&
         "constant operands must remain constants");
  assert(TypesCompatible(val_, to) && "operand type mismatch");
  Detach();
  val_ = to;
  Attach();
}

void Use::Attach() {
  if (prev_ || !val_) return;
  prev_ = &val_->use_list_;
  next_ = *prev_;
  *prev_ = this;
  if (next_) next_->prev_ = &next_;
}

void Use::Detach() {
  if (!prev_) return;
  assert(*prev_ == this);
  *prev_ = next_;
  if (next_) next_->prev_ = prev_;
  prev_ = nullptr;
  next_ = nullptr;
}

Use& Use::operator=(Use&& o) noexcept {
  if (this == &o) return *this;
  // Detach first: adjacent slots can be neighbors in the same use list.
  Detach();
  val_ = std::exchange(o.val_, nullptr);
  user_ = std::exchange(o.user_, nullptr);
  idx_ = o.idx_;
  prev_ = std::exchange(o.prev_, nullptr);
  next_ = std::exchange(o.next_, nullptr);
  if (prev_) *prev_ = this;
  if (next_) next_->prev_ = &next_;
  return *this;
}

}  // namespace bcc::ir

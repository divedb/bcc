#include "bcc/ir/value.hh"

#include <cassert>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "bcc/ir/ir_context.hh"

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

// Follow only expression operands. A global address is a leaf even if
// the global has an initializer referring back to the value.
static bool DependsOn(const ConstantExpr* root, const Value* value) {
  std::vector<const ConstantExpr*> worklist{root};
  std::unordered_set<const ConstantExpr*> seen;
  while (!worklist.empty()) {
    const auto* expr = worklist.back();
    worklist.pop_back();
    if (!seen.insert(expr).second) continue;
    for (unsigned i = 0; i < expr->GetNumOperands(); ++i) {
      const auto* operand = expr->GetOperand(i);
      if (operand == value) return true;
      if (const auto* child = operand->As<ConstantExpr>())
        worklist.push_back(child);
    }
  }
  return false;
}

void Value::ReplaceAllUsesWith(const Value* to) const {
  if (to == this) return;
  assert(TypesCompatible(this, to) && "RAUW with incompatible type");
  if (auto* expr = to->As<ConstantExpr>(); expr && DependsOn(expr, this))
    throw std::invalid_argument("replacement would create a constant cycle");
  // Rebuilding a constant can retire several uses. Always restart at the head.
  while (Use* u = use_list_) {
    if (auto* expr = u->GetUser()->As<ConstantExpr>()) {
      if (!to->IsConstant())
        throw std::invalid_argument("constant expression needs a constant");
      expr->ctx_.ReplaceExprUses(expr, As<Constant>(), to->As<Constant>());
    } else {
      u->Set(to);
    }
  }
}

void Use::Init(User* user, unsigned idx, const Value* v) {
  user_ = user;
  idx_ = idx;
  val_ = v;
  Attach();
}

void Use::Set(const Value* to) {
  if (to == val_) return;
  if (user_ && user_->As<ConstantExpr>())
    throw std::logic_error("cannot mutate an interned constant expression");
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

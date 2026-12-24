#include "bcc/ir/value.hh"

#include <cassert>

namespace bcc::ir {

void User::DropAllReferences() noexcept {
  for (Use& use : uses_) use.Detach();
}

void User::AddOperand(const Value* v) {
  const unsigned index = GetNumOperands();
  uses_.emplace_back();
  uses_.back().Init(this, index, v);
}

void User::EraseOperands(unsigned start, unsigned count) {
  assert(start <= uses_.size() && count <= uses_.size() - start);
  if (count == 0) return;
  // Use repairs links on move and unlinks erased tail slots on destruction.
  uses_.erase(uses_.begin() + start, uses_.begin() + start + count);
  for (unsigned i = start; i < uses_.size(); ++i) uses_[i].idx_ = i;
}

}  // namespace bcc::ir

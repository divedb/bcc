#include <algorithm>
#include <cassert>
#include <stdexcept>

#include "bcc/ir/ir_context.hh"

namespace bcc::ir {

const ConstantExpr* IRContext::InternExpr(
    Opcode op, const Type* result, const Type* source,
    std::vector<const Constant*> operands) {
  ExprKey key{op, result, source, std::move(operands)};
  if (auto it = expressions_.find(key); it != expressions_.end())
    return it->second.get();

  auto expr = std::unique_ptr<ConstantExpr>(
      new ConstantExpr(*this, op, result, source, std::get<3>(key)));
  return expressions_.emplace(std::move(key), std::move(expr))
      .first->second.get();
}

const Constant* IRContext::GetIntToPtr(const Constant* value) {
  if (!value || !value->GetType()->IsInteger())
    throw std::invalid_argument("inttoptr needs an integer");
  if (const auto* n = value->As<ConstantInt>(); n && n->IsZero())
    return GetNullPtr();
  if (value->As<ConstantUndef>()) return GetUndef(GetPointerType());
  return InternExpr(Opcode::kIntToPtr, GetPointerType(), nullptr, {value});
}

const Constant* IRContext::GetPtrToInt(const Constant* value,
                                       const IntegerType* dest) {
  if (!value || !value->GetType()->IsPointer() || !dest)
    throw std::invalid_argument("ptrtoint needs a pointer and integer type");
  if (value->As<ConstantNullPtr>()) return GetInt(dest, 0);
  if (value->As<ConstantUndef>()) return GetUndef(dest);
  return InternExpr(Opcode::kPtrToInt, dest, nullptr, {value});
}

const Constant* IRContext::GetGEP(const Type* source, const Constant* base,
                                  std::vector<const Constant*> indices) {
  if (!source || !source->IsFirstClass() || !base ||
      !base->GetType()->IsPointer() || indices.empty())
    throw std::invalid_argument("invalid constant GEP type, base or indices");
  bool all_zero = true;
  const Type* current = source;
  for (size_t i = 0; i < indices.size(); ++i) {
    const auto* index = indices[i];
    if (!index || !index->GetType()->IsInteger())
      throw std::invalid_argument("constant GEP needs integer indices");
    const auto* n = index->As<ConstantInt>();
    all_zero &= n && n->IsZero();
    // The first index steps through objects of the source type.
    if (i == 0) continue;
    if (const auto* array = current->As<ArrayType>()) {
      current = array->GetElementType();
    } else if (const auto* record = current->As<StructType>();
               record && n && n->GetType() == GetInt32Type() &&
               n->GetValue() < record->GetFields().size()) {
      current = record->GetFields()[n->GetValue()];
    } else {
      throw std::invalid_argument("invalid constant GEP index path");
    }
  }
  if (all_zero) return base;
  indices.insert(indices.begin(), base);
  return InternExpr(Opcode::kGEP, GetPointerType(), source, std::move(indices));
}

void IRContext::ReplaceExprUses(ConstantExpr* expr, const Constant* from,
                                const Constant* to) {
  // Rebuild every occurrence at once. A replacement can fold to a simpler
  // constant or merge with another node already in the table.
  std::vector<const Constant*> operands;
  for (unsigned i = 0; i < expr->GetNumOperands(); ++i)
    operands.push_back(expr->GetOperand(i));
  auto old = expressions_.find(
      {expr->GetOpcode(), expr->GetType(), expr->GetSourceType(), operands});
  assert(old != expressions_.end() && old->second.get() == expr);
  std::replace(operands.begin(), operands.end(), from, to);

  const Constant* replacement;
  switch (expr->GetOpcode()) {
    case Opcode::kIntToPtr:
      replacement = GetIntToPtr(operands[0]);
      break;
    case Opcode::kPtrToInt:
      replacement =
          GetPtrToInt(operands[0], expr->GetType()->As<IntegerType>());
      break;
    case Opcode::kGEP:
      replacement = GetGEP(expr->GetSourceType(), operands[0],
                           {operands.begin() + 1, operands.end()});
      break;
    default:
      throw std::logic_error("unsupported constant expression");
  }
  expr->ReplaceAllUsesWith(replacement);
  expressions_.erase(old);
}

}  // namespace bcc::ir

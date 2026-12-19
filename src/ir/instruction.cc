#include "bcc/ir/instruction.hh"

#include <cassert>

#include "bcc/ir/basic_block.hh"

namespace bcc::ir {

Instruction::Instruction(Opcode opcode, const Type* type,
                         std::vector<const Value*> operands)
    : Value(ValueKind::kInstruction, type), opcode_(opcode) {
  // Reserve first so the Use nodes link in at their final addresses (the
  // use lists point into this vector).
  uses_.reserve(operands.size());
  for (unsigned i = 0; i < operands.size(); ++i) {
    uses_.emplace_back();
    uses_.back().Init(this, i, operands[i]);
  }
}

Instruction::~Instruction() {
  DropAllReferences();
  assert(UseEmpty() && "instruction destroyed while still in use");
}

void Instruction::DropAllReferences() {
  for (Use& u : uses_) u.Detach();
}

void Instruction::AddOperand(const Value* v) {
  // The vector may relocate existing Use nodes (intrusive-list nodes), so
  // detach them all before growing and re-attach afterwards.
  for (Use& u : uses_) u.Detach();
  const unsigned idx = static_cast<unsigned>(uses_.size());
  uses_.emplace_back();
  uses_.back().Init(this, idx, v);
  for (Use& u : uses_) u.Attach();
}

void Instruction::EraseOperands(unsigned start, unsigned count) {
  assert(start + count <= uses_.size() && "operand range out of bounds");
  // vector::erase move-assigns the tail down; Use's move assignment unlinks
  // each overwritten slot's node before taking over the moved node's list
  // position, so no explicit detach is needed here.
  uses_.erase(uses_.begin() + static_cast<ptrdiff_t>(start),
              uses_.begin() + static_cast<ptrdiff_t>(start + count));
  // The moved-down slots copied their old operand indices.
  for (unsigned j = start; j < uses_.size(); ++j) uses_[j].idx_ = j;
}

void Instruction::EraseFromParent() {
  assert(parent_ != nullptr && "instruction not in a block");
  parent_->EraseInstruction(this);
}

std::string_view GetOpcodeName(Opcode op) noexcept {
  switch (op) {
    case Opcode::kAlloca: return "alloca";
    case Opcode::kLoad: return "load";
    case Opcode::kStore: return "store";
    case Opcode::kGEP: return "getelementptr";
    case Opcode::kAdd: return "add";
    case Opcode::kSub: return "sub";
    case Opcode::kMul: return "mul";
    case Opcode::kSDiv: return "sdiv";
    case Opcode::kUDiv: return "udiv";
    case Opcode::kSRem: return "srem";
    case Opcode::kURem: return "urem";
    case Opcode::kShl: return "shl";
    case Opcode::kLShr: return "lshr";
    case Opcode::kAShr: return "ashr";
    case Opcode::kAnd: return "and";
    case Opcode::kOr: return "or";
    case Opcode::kXor: return "xor";
    case Opcode::kFAdd: return "fadd";
    case Opcode::kFSub: return "fsub";
    case Opcode::kFMul: return "fmul";
    case Opcode::kFDiv: return "fdiv";
    case Opcode::kICmp: return "icmp";
    case Opcode::kFCmp: return "fcmp";
    case Opcode::kTrunc: return "trunc";
    case Opcode::kZExt: return "zext";
    case Opcode::kSExt: return "sext";
    case Opcode::kFPTrunc: return "fptrunc";
    case Opcode::kFPExt: return "fpext";
    case Opcode::kFPToSI: return "fptosi";
    case Opcode::kFPToUI: return "fptoui";
    case Opcode::kSIToFP: return "sitofp";
    case Opcode::kUIToFP: return "uitofp";
    case Opcode::kPtrToInt: return "ptrtoint";
    case Opcode::kIntToPtr: return "inttoptr";
    case Opcode::kBr: return "br";
    case Opcode::kCondBr: return "br";
    case Opcode::kSwitch: return "switch";
    case Opcode::kRet: return "ret";
    case Opcode::kUnreachable: return "unreachable";
    case Opcode::kPhi: return "phi";
    case Opcode::kCall: return "call";
  }
  return "";
}

std::string_view GetPredicateName(CmpPredicate pred) noexcept {
  switch (pred) {
    case CmpPredicate::kEQ: return "eq";
    case CmpPredicate::kNE: return "ne";
    case CmpPredicate::kSLT: return "slt";
    case CmpPredicate::kSLE: return "sle";
    case CmpPredicate::kSGT: return "sgt";
    case CmpPredicate::kSGE: return "sge";
    case CmpPredicate::kULT: return "ult";
    case CmpPredicate::kULE: return "ule";
    case CmpPredicate::kUGT: return "ugt";
    case CmpPredicate::kUGE: return "uge";
    case CmpPredicate::kOEQ: return "oeq";
    case CmpPredicate::kUNE: return "une";
    case CmpPredicate::kOLT: return "olt";
    case CmpPredicate::kOLE: return "ole";
    case CmpPredicate::kOGT: return "ogt";
    case CmpPredicate::kOGE: return "oge";
  }
  return "";
}

BranchInst::BranchInst(const Type* void_type, BasicBlock* dest)
    : Instruction(Opcode::kBr, void_type, {dest}) {}

BranchInst::BranchInst(const Type* void_type, const Value* cond,
                       BasicBlock* if_true, BasicBlock* if_false)
    : Instruction(Opcode::kCondBr, void_type, {cond, if_true, if_false}) {}

const BasicBlock* BranchInst::GetTrueDest() const noexcept {
  return GetOperand(1)->As<BasicBlock>();
}

const BasicBlock* BranchInst::GetFalseDest() const noexcept {
  return GetOperand(2)->As<BasicBlock>();
}

const BasicBlock* BranchInst::GetDest() const noexcept {
  return GetOperand(0)->As<BasicBlock>();
}

SwitchInst::SwitchInst(const Type* void_type, const Value* cond,
                       BasicBlock* dflt)
    : Instruction(Opcode::kSwitch, void_type, {cond, dflt}) {}

void SwitchInst::AddCase(const ConstantInt* value, BasicBlock* dest) {
  AddOperand(value);
  AddOperand(dest);
}

void SwitchInst::SetDefaultDest(BasicBlock* dest) { SetOperand(1, dest); }

const BasicBlock* SwitchInst::GetDefaultDest() const noexcept {
  return GetOperand(1)->As<BasicBlock>();
}

BasicBlock* SwitchInst::GetDefaultDest() noexcept {
  return const_cast<BasicBlock*>(
      static_cast<const SwitchInst*>(this)->GetDefaultDest());
}

const ConstantInt* SwitchInst::GetCaseValue(unsigned i) const noexcept {
  return GetOperand(2 + i * 2)->As<ConstantInt>();
}

const BasicBlock* SwitchInst::GetCaseDest(unsigned i) const noexcept {
  return GetOperand(3 + i * 2)->As<BasicBlock>();
}

BasicBlock* SwitchInst::GetCaseDest(unsigned i) noexcept {
  return const_cast<BasicBlock*>(
      static_cast<const SwitchInst*>(this)->GetCaseDest(i));
}

unsigned SwitchInst::FindCaseValue(const ConstantInt* v) const noexcept {
  const unsigned n = GetNumCases();
  // Constants are uniqued per IRContext: pointer equality decides.
  for (unsigned i = 0; i < n; ++i)
    if (GetCaseValue(i) == v) return i;
  return kNotFound;
}

void SwitchInst::RemoveCase(unsigned i) {
  assert(i < GetNumCases() && "case index out of range");
  EraseOperands(2 + i * 2, 2);
}

void PhiNode::AddIncoming(const Value* value, BasicBlock* block) {
  AddOperand(value);
  AddOperand(block);
}

const BasicBlock* PhiNode::GetIncomingBlock(unsigned i) const noexcept {
  return GetOperand(2 * i + 1)->As<BasicBlock>();
}

BasicBlock* PhiNode::GetIncomingBlock(unsigned i) noexcept {
  return const_cast<BasicBlock*>(
      static_cast<const PhiNode*>(this)->GetIncomingBlock(i));
}

unsigned PhiNode::GetIncomingIndexForBlock(const BasicBlock* bb) const noexcept {
  const unsigned n = GetNumIncoming();
  for (unsigned i = 0; i < n; ++i)
    if (GetIncomingBlock(i) == bb) return i;
  return kNotFound;
}

void PhiNode::SetIncomingValue(unsigned i, const Value* v) {
  SetOperand(2 * i, v);
}

void PhiNode::SetIncomingBlock(unsigned i, BasicBlock* bb) {
  SetOperand(2 * i + 1, bb);
}

const Value* PhiNode::RemoveIncomingValue(unsigned i) {
  assert(i < GetNumIncoming() && "incoming index out of range");
  const Value* removed = GetIncomingValue(i);
  EraseOperands(2 * i, 2);
  return removed;
}

unsigned PhiNode::RemoveIncomingValue(const BasicBlock* bb) {
  const unsigned i = GetIncomingIndexForBlock(bb);
  assert(i != kNotFound && "no incoming from this block");
  RemoveIncomingValue(i);
  return GetNumIncoming();
}

}  // namespace bcc::ir

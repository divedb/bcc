#include "bcc/ir/verifier.hh"

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "bcc/ir/cfg.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/instruction.hh"
#include "bcc/ir/module.hh"
#include "bcc/ir/type.hh"
#include "bcc/ir/value.hh"

namespace bcc::ir {
namespace {

std::string BlockLabel(const BasicBlock& bb) {
  return bb.GetName().empty() ? "<unnamed>" : bb.GetName();
}

/// One message per violated invariant; LLVM-style text (V-check ids from
/// docs/llvm_comparison/opt/infra/ir-verifier.md §3.4).
class Verifier {
 public:
  Verifier(const VerifyOptions& opts, std::vector<std::string>* msgs)
      : opts_(opts), msgs_(msgs) {}

  //===--------------------------------------------------------------------===//
  // Module level (V13).
  //===--------------------------------------------------------------------===//

  void RunModule(const Module& m) {
    // V13: function/global name uniqueness. Multiple declarations of one
    // name are fine; two definitions are not; a global colliding with a
    // function name is not.
    std::set<std::string_view> seen;      // any function name
    std::set<std::string_view> defined;   // function names with a body
    for (const auto& f : m.GetFunctions()) {
      const std::string_view name = f->GetName();
      if (f->IsDeclaration()) {
        seen.insert(name);
        continue;
      }
      if (defined.count(name) != 0) {
        ReportModule("function '" + std::string(name) +
                     "' is defined more than once");
      }
      defined.insert(name);
      seen.insert(name);
    }

    std::set<std::string_view> globals;
    for (const auto& g : m.GetGlobals()) {
      const std::string_view name = g->GetName();
      if (globals.count(name) != 0) {
        ReportModule("global '" + std::string(name) +
                     "' is defined more than once");
      }
      globals.insert(name);
      if (seen.count(name) != 0) {
        ReportModule("global '" + std::string(name) +
                     "' conflicts with a function of the same name");
      }
      // V13: the initializer's type must equal the global's value type.
      // Types are uniqued by the IRContext, so pointer equality decides.
      if (const Constant* init = g->GetInitializer()) {
        if (init->GetType() != g->GetValueType()) {
          ReportModule("global '" + std::string(name) +
                       "' initializer type does not match its value type");
        }
      }
    }

    for (const auto& f : m.GetFunctions()) RunFunction(*f);
  }

  //===--------------------------------------------------------------------===//
  // Function level.
  //===--------------------------------------------------------------------===//

  void RunFunction(const Function& f) {
    if (f.IsDeclaration()) return;

    blocks_.clear();
    for (const auto& bb : f.GetBlocks()) blocks_.insert(bb.get());

    // Per-block predecessor sets (V11's structural half).
    preds_of_.clear();
    for (const auto& bb : f.GetBlocks()) {
      for (const BasicBlock* succ : Successors(bb.get())) {
        preds_of_[succ].insert(bb.get());
      }
    }

    for (const auto& bb : f.GetBlocks()) CheckBlock(f, *bb);

    if (opts_.warn_alloca_position) CheckAllocaPositions(f);
    if (opts_.debug_check_use_lists) CheckUseLists(f);
  }

 private:
  void CheckBlock(const Function& f, const BasicBlock& bb) {
    const auto& insts = bb.GetInstructions();

    // V1: every block ends with exactly one terminator.
    if (insts.empty()) {
      Report(f, bb, "block does not have a terminator");
      return;
    }
    bool has_mid_terminator = false;
    for (size_t i = 0; i + 1 < insts.size(); ++i) {
      if (insts[i]->IsTerminator()) {
        Report(f, bb, "terminator in the middle of the block");
        has_mid_terminator = true;
        break;
      }
    }
    if (has_mid_terminator) {
      return;  // the trailing-missing-terminator report would be noise
    }
    if (!insts.back()->IsTerminator()) {
      Report(f, bb, "block does not have a terminator");
      return;
    }

    // V11 (structural half): phi nodes form a contiguous prefix.
    bool saw_non_phi = false;
    for (const auto& inst : insts) {
      if (inst->GetOpcode() == Opcode::kPhi) {
        if (saw_non_phi) {
          Report(f, bb, "phi node is not grouped at the top of the block");
          break;
        }
      } else {
        saw_non_phi = true;
      }
    }

    for (const auto& inst : insts) {
      CheckInstruction(f, bb, *inst);
    }
  }

  void CheckInstruction(const Function& f, const BasicBlock& bb,
                        const Instruction& inst) {
    switch (inst.GetOpcode()) {
      case Opcode::kAtomicRMW:
      case Opcode::kCmpXchg:
      case Opcode::kFence:
      case Opcode::kExtractValue:
        CheckAtomic(f, bb, inst);
        break;
      case Opcode::kRet:
        CheckRet(f, bb, inst);
        break;
      case Opcode::kBr:
      case Opcode::kCondBr:
        CheckBranch(f, bb, inst);
        break;
      case Opcode::kSwitch:
        CheckSwitch(f, bb, inst);
        break;
      case Opcode::kPhi:
        CheckPhi(f, bb, inst);
        break;
      default:
        break;
    }

    if (inst.IsBinaryOp()) CheckBinOp(f, bb, inst);
    if (inst.GetOpcode() == Opcode::kICmp ||
        inst.GetOpcode() == Opcode::kFCmp) {
      CheckCmp(f, bb, inst);
    }
    if (inst.IsCast()) CheckCast(f, bb, inst);
    if (inst.GetOpcode() == Opcode::kLoad ||
        inst.GetOpcode() == Opcode::kStore) {
      CheckMem(f, bb, inst);
    }
    if (inst.GetOpcode() == Opcode::kGEP) CheckGEP(f, bb, inst);
    if (inst.GetOpcode() == Opcode::kCall) CheckCall(f, bb, inst);

    // V12 (cross-function half): an instruction operand must be defined
    // in this function (constants and this module's globals are fine).
    for (unsigned i = 0; i < inst.GetNumOperands(); ++i) {
      const Value* op = inst.GetOperand(i);
      if (op == nullptr) continue;
      if (const auto* op_inst = op->As<Instruction>()) {
        if (blocks_.count(op_inst->GetParent()) == 0) {
          Report(f, bb, "instruction uses a value from another function");
          break;
        }
      }
    }
  }

  //===--------------------------------------------------------------------===//
  // Per-opcode checks.
  //===--------------------------------------------------------------------===//

  // V2.
  void CheckBinOp(const Function& f, const BasicBlock& bb,
                  const Instruction& inst) {
    const Type* ty = inst.GetType();
    const Type* lhs_ty = inst.GetOperand(0)->GetType();
    const Type* rhs_ty = inst.GetOperand(1)->GetType();
    if (lhs_ty != ty || rhs_ty != ty) {
      Report(f, bb, "binary operator operands and result must have the "
                    "same type");
      return;
    }
    const bool is_int_op = inst.GetOpcode() >= Opcode::kAdd &&
                           inst.GetOpcode() <= Opcode::kXor;
    if (is_int_op && !ty->IsInteger()) {
      Report(f, bb, std::string(GetOpcodeName(inst.GetOpcode())) +
                        " requires integer operands");
    } else if (!is_int_op && !ty->IsFloatingPoint()) {
      Report(f, bb, std::string(GetOpcodeName(inst.GetOpcode())) +
                        " requires floating-point operands");
    }
  }

  // V3.
  void CheckCmp(const Function& f, const BasicBlock& bb,
                const Instruction& inst) {
    if (!inst.GetType()->IsInteger() ||
        inst.GetType()->As<IntegerType>()->GetBits() != 1) {
      Report(f, bb, "compare result must be i1");
    }
    const Type* lhs_ty = inst.GetOperand(0)->GetType();
    const Type* rhs_ty = inst.GetOperand(1)->GetType();
    if (lhs_ty != rhs_ty) {
      Report(f, bb, "compare operands must have the same type");
      return;
    }
    if (inst.GetOpcode() == Opcode::kICmp) {
      if (!lhs_ty->IsInteger() && !lhs_ty->IsPointer()) {
        Report(f, bb, "icmp requires integer or pointer operands");
      }
    } else if (!lhs_ty->IsFloatingPoint()) {
      Report(f, bb, "fcmp requires floating-point operands");
    }
  }

  // V4.
  void CheckCast(const Function& f, const BasicBlock& bb,
                 const Instruction& inst) {
    const Type* src = inst.GetOperand(0)->GetType();
    const Type* dst = inst.GetType();
    const auto bits = [](const Type* t) {
      return t->IsInteger() ? t->As<IntegerType>()->GetBits() : 0u;
    };
    const auto name = GetOpcodeName(inst.GetOpcode());

    bool ok = true;
    switch (inst.GetOpcode()) {
      case Opcode::kTrunc:
        ok = src->IsInteger() && dst->IsInteger() &&
             bits(dst) < bits(src);
        if (!ok) Report(f, bb, "trunc requires an integer source and a narrower integer destination");
        break;
      case Opcode::kZExt:
      case Opcode::kSExt:
        ok = src->IsInteger() && dst->IsInteger() &&
             bits(dst) > bits(src);
        if (!ok) Report(f, bb, std::string(name) + " requires an integer source and a wider integer destination");
        break;
      case Opcode::kFPTrunc:
        ok = dst->IsFloatingPoint() &&
             src->GetFPBitWidth() > dst->GetFPBitWidth();
        if (!ok)
          Report(f, bb,
                 "fptrunc requires a narrower floating-point destination");
        break;
      case Opcode::kFPExt:
        ok = src->IsFloatingPoint() &&
             src->GetFPBitWidth() < dst->GetFPBitWidth();
        if (!ok)
          Report(f, bb, "fpext requires a wider floating-point destination");
        break;
      case Opcode::kFPToSI:
      case Opcode::kFPToUI:
        ok = src->IsFloatingPoint() && dst->IsInteger();
        if (!ok) Report(f, bb, std::string(name) + " requires a floating-point source and integer destination");
        break;
      case Opcode::kSIToFP:
      case Opcode::kUIToFP:
        ok = src->IsInteger() && dst->IsFloatingPoint();
        if (!ok) Report(f, bb, std::string(name) + " requires an integer source and floating-point destination");
        break;
      case Opcode::kBitCast: {
        auto width = [&](const Type* t) {
          return t->IsInteger() ? bits(t) : t->GetFPBitWidth();
        };
        if (!width(src) || width(src) != width(dst))
          Report(f, bb, "bitcast requires equal-width scalar operands");
        break;
      }
      case Opcode::kPtrToInt:
        ok = src->IsPointer() && dst->IsInteger();
        if (!ok) Report(f, bb, "ptrtoint requires a pointer source and integer destination");
        break;
      case Opcode::kIntToPtr:
        ok = src->IsInteger() && dst->IsPointer();
        if (!ok) Report(f, bb, "inttoptr requires an integer source and pointer destination");
        break;
      default:
        break;
    }
  }

  void CheckAtomic(const Function& f, const BasicBlock& bb,
                   const Instruction& inst) {
    using Order = AtomicOrdering;
    if (const auto* extract = inst.As<ExtractValueInst>()) {
      auto* agg = inst.GetOperand(0)->GetType()->As<StructType>();
      if (!agg || extract->GetIndex() >= agg->GetFields().size() ||
          agg->GetFields()[extract->GetIndex()] != inst.GetType())
        Report(f, bb, "invalid extractvalue index or result type");
      return;
    }
    if (const auto* fence = inst.As<FenceInst>()) {
      if (fence->GetOrdering() == Order::kNotAtomic ||
          fence->GetOrdering() == Order::kMonotonic)
        Report(f, bb, "fence requires acquire, release, acq_rel or seq_cst");
      return;
    }
    auto check = [&](const Type* type, uint64_t align, Order order) {
      const auto* integer = type->As<IntegerType>();
      if (!(type->IsPointer() || type->IsFloat() || type->IsDouble() ||
            (integer && integer->GetBits() >= 8)))
        Report(f, bb, "invalid atomic value type");
      if (!align || (align & (align - 1)))
        Report(f, bb, "atomic alignment must be a power of two");
      if (order == Order::kNotAtomic)
        Report(f, bb, "atomic instruction requires a memory order");
    };
    if (const auto* load = inst.As<LoadInst>()) {
      check(load->GetType(), load->GetAlign(), load->GetOrdering());
      if (load->GetOrdering() == Order::kRelease ||
          load->GetOrdering() == Order::kAcquireRelease)
        Report(f, bb, "atomic load cannot have release ordering");
      return;
    }
    if (const auto* store = inst.As<StoreInst>()) {
      check(store->GetValueOperand()->GetType(), store->GetAlign(),
            store->GetOrdering());
      if (store->GetOrdering() == Order::kAcquire ||
          store->GetOrdering() == Order::kAcquireRelease)
        Report(f, bb, "atomic store cannot have acquire ordering");
      return;
    }
    if (!inst.GetOperand(0)->GetType()->IsPointer())
      Report(f, bb, "atomic update requires a pointer");
    const auto* type = inst.GetOperand(1)->GetType();
    if (const auto* rmw = inst.As<AtomicRMWInst>()) {
      check(type, rmw->GetAlign(), rmw->GetOrdering());
      if (type != rmw->GetType() ||
          (rmw->GetOperation() != AtomicRMWOp::kExchange && !type->IsInteger()))
        Report(f, bb, "invalid atomicrmw operand type");
      return;
    }
    const auto* cas = inst.As<AtomicCmpXchgInst>();
    check(type, cas->GetAlign(), cas->GetSuccessOrdering());
    const auto* result = cas->GetType()->As<StructType>();
    if (!(type->IsInteger() || type->IsPointer()) ||
        inst.GetOperand(2)->GetType() != type || !result ||
        result->GetFields().size() != 2 || result->GetFields()[0] != type ||
        !result->GetFields()[1]->IsInteger() ||
        result->GetFields()[1]->As<IntegerType>()->GetBits() != 1)
      Report(f, bb, "invalid cmpxchg value or result type");
    auto failure = cas->GetFailureOrdering();
    if (failure == Order::kNotAtomic || failure == Order::kRelease ||
        failure == Order::kAcquireRelease)
      Report(f, bb, "invalid cmpxchg failure ordering");
  }

  // V5.
  void CheckMem(const Function& f, const BasicBlock& bb,
                const Instruction& inst) {
    if (inst.GetOpcode() == Opcode::kLoad) {
      if (inst.As<LoadInst>()->IsAtomic()) CheckAtomic(f, bb, inst);
      if (!inst.GetOperand(0)->GetType()->IsPointer()) {
        Report(f, bb, "load pointer operand must be a pointer");
      }
      if (!inst.GetType()->IsFirstClass()) {
        Report(f, bb, "load result must be a first-class type");
      }
    } else {
      if (inst.As<StoreInst>()->IsAtomic()) CheckAtomic(f, bb, inst);
      if (!inst.GetOperand(1)->GetType()->IsPointer()) {
        Report(f, bb, "store pointer operand must be a pointer");
      }
      if (!inst.GetOperand(0)->GetType()->IsFirstClass()) {
        Report(f, bb, "store value operand must be a first-class type");
      }
    }
  }

  // V6.
  void CheckGEP(const Function& f, const BasicBlock& bb,
                const Instruction& inst) {
    const auto* gep = inst.As<GEPInst>();
    if (gep == nullptr) return;
    if (!gep->GetBase()->GetType()->IsPointer()) {
      Report(f, bb, "getelementptr base must be a pointer");
    }
    if (gep->GetNumIndices() < 1) {
      Report(f, bb, "getelementptr must have at least one index");
    }
    for (unsigned i = 0; i < gep->GetNumIndices(); ++i) {
      if (!gep->GetIndex(i)->GetType()->IsInteger()) {
        Report(f, bb, "getelementptr index must be an integer");
      }
    }
  }

  // V7 — stricter than LLVM (F24: bcc has no textual parser to catch
  // mismatches, so the direct callee's signature is verified too).
  void CheckCall(const Function& f, const BasicBlock& bb,
                 const Instruction& inst) {
    const auto* call = inst.As<CallInst>();
    if (call == nullptr) return;
    const FunctionType* ft = call->GetFunctionType();

    const unsigned num_fixed = ft->GetNumParams();
    const bool arity_ok = ft->IsVariadic()
                              ? call->GetNumArgs() >= num_fixed
                              : call->GetNumArgs() == num_fixed;
    if (!arity_ok) {
      Report(f, bb, "incorrect number of arguments in call");
    }

    const unsigned checked =
        std::min(call->GetNumArgs(), num_fixed);
    for (unsigned i = 0; i < checked; ++i) {
      if (call->GetArg(i)->GetType() != ft->GetParamInfos()[i].type) {
        Report(f, bb, "call argument type does not match callee signature");
        break;
      }
    }

    if (const auto* callee = call->GetCallee()->As<Function>()) {
      if (callee->GetFunctionType() != ft) {
        Report(f, bb, "call does not match the direct callee's signature");
      }
    }
  }

  // V8.
  void CheckRet(const Function& f, const BasicBlock& bb,
                const Instruction& inst) {
    const auto* ret = inst.As<RetInst>();
    if (ret == nullptr) return;
    const Type* ret_ty = f.GetReturnType();
    const Value* value = ret->GetReturnValue();
    if (ret_ty->IsVoid()) {
      if (value != nullptr) {
        Report(f, bb, "ret in void function must not return a value");
      }
    } else {
      if (value == nullptr) {
        Report(f, bb, "ret in non-void function must return a value");
      } else if (value->GetType() != ret_ty) {
        Report(f, bb, "ret type does not match function return type");
      }
    }
  }

  // V9.
  void CheckBranch(const Function& f, const BasicBlock& bb,
                   const Instruction& inst) {
    const auto* br = inst.As<BranchInst>();
    if (br == nullptr) return;
    if (br->IsConditional()) {
      const Type* cond_ty = br->GetCondition()->GetType();
      if (cond_ty == nullptr || !cond_ty->IsInteger() ||
          cond_ty->As<IntegerType>()->GetBits() != 1) {
        Report(f, bb, "conditional branch condition must have type i1");
      }
      if (blocks_.count(br->GetTrueDest()) == 0 ||
          blocks_.count(br->GetFalseDest()) == 0) {
        Report(f, bb,
               "branch target is not a basic block of this function");
      }
    } else if (blocks_.count(br->GetDest()) == 0) {
      Report(f, bb, "branch target is not a basic block of this function");
    }
  }

  // V10.
  void CheckSwitch(const Function& f, const BasicBlock& bb,
                   const Instruction& inst) {
    const auto* sw = inst.As<SwitchInst>();
    if (sw == nullptr) return;
    const Type* cond_ty = sw->GetCondition()->GetType();
    if (cond_ty == nullptr || !cond_ty->IsInteger()) {
      Report(f, bb, "switch condition must be an integer");
    }
    std::set<uint64_t> values;
    for (unsigned i = 0; i < sw->GetNumCases(); ++i) {
      const ConstantInt* v = sw->GetCaseValue(i);
      if (v == nullptr || v->GetType() != cond_ty) {
        Report(f, bb,
               "case value must be a constant integer matching the "
               "condition type");
        continue;
      }
      if (!values.insert(v->GetValue()).second) {
        Report(f, bb, "duplicate case value in switch");
      }
    }
    if (blocks_.count(sw->GetDefaultDest()) == 0) {
      Report(f, bb,
             "switch default target is not a basic block of this function");
    }
    for (unsigned i = 0; i < sw->GetNumCases(); ++i) {
      if (blocks_.count(sw->GetCaseDest(i)) == 0) {
        Report(f, bb,
               "switch target is not a basic block of this function");
        break;
      }
    }
  }

  // V11 (structural half; the dominance half of V11/V12 needs
  // ir::DominatorTree — Wave 1). Predecessor matching follows LLVM
  // semantics: every predecessor of *this* block has at least one entry,
  // every entry's block is a predecessor of this block, and duplicate
  // entries for one block must carry the same value (a predecessor with
  // several edges — e.g. two switch cases to one block — legally has a
  // single entry). Skipped entirely for zero-predecessor blocks:
  // unreachable blocks are legal IR (R4).
  void CheckPhi(const Function& f, const BasicBlock& bb,
                const Instruction& inst) {
    const auto* phi = inst.As<PhiNode>();
    if (phi == nullptr) return;
    if (phi->GetNumIncoming() == 0) {
      Report(f, bb, "phi node must have at least one incoming value");
      return;
    }
    for (unsigned i = 0; i < phi->GetNumIncoming(); ++i) {
      if (phi->GetIncomingValue(i)->GetType() != phi->GetType()) {
        Report(f, bb,
               "phi node operands are not the same type as the result");
        return;
      }
    }
    const auto it = preds_of_.find(&bb);
    if (it == preds_of_.end() || it->second.empty()) {
      return;  // unreachable: R4
    }
    const std::set<const BasicBlock*>& preds = it->second;

    // Entry blocks must be predecessors; duplicates must agree on value.
    std::map<const BasicBlock*, const Value*> entry_values;
    for (unsigned i = 0; i < phi->GetNumIncoming(); ++i) {
      const BasicBlock* p = phi->GetIncomingBlock(i);
      if (preds.count(p) == 0) {
        Report(f, bb, "phi node has an entry for a block that is not a "
                      "predecessor");
        return;
      }
      const auto inserted = entry_values.emplace(
          p, phi->GetIncomingValue(i));
      if (!inserted.second && inserted.first->second !=
                                   phi->GetIncomingValue(i)) {
        Report(f, bb, "phi node has multiple entries for %" +
                          BlockLabel(*p) + " with different values");
        return;
      }
    }
    for (const BasicBlock* p : preds) {
      if (entry_values.count(p) == 0) {
        Report(f, bb, "phi node has no incoming value for predecessor %" +
                          BlockLabel(*p));
        return;
      }
    }
  }

  // W1 (warning level).
  void CheckAllocaPositions(const Function& f) {
    const BasicBlock* entry = f.GetEntryBlock();
    for (const auto& bb : f.GetBlocks()) {
      if (bb.get() != entry) {
        for (const auto& inst : bb->GetInstructions()) {
          if (inst->GetOpcode() == Opcode::kAlloca) {
            ReportWarning(f, *bb, *inst, "alloca is not in the entry block");
          }
        }
      } else {
        bool saw_other = false;
        for (const auto& inst : bb->GetInstructions()) {
          if (inst->GetOpcode() == Opcode::kAlloca) {
            if (saw_other) {
              ReportWarning(f, *bb, *inst,
                            "alloca is not at the top of the entry block");
            }
          } else {
            saw_other = true;
          }
        }
      }
    }
  }

  // V14 (forward half): every use-list entry must agree with its operand
  // slot, and its user must live in this function.
  void CheckUseLists(const Function& f) {
    for (const auto& bb : f.GetBlocks()) {
      for (const auto& inst : bb->GetInstructions()) {
        for (const Use* u = inst->UseBegin(); u != nullptr;
             u = u->GetNext()) {
          const auto* user = u->GetUser()->As<Instruction>();
          if (user == nullptr ||
              blocks_.count(user->GetParent()) == 0 ||
              u->GetOperandIndex() >= user->GetNumOperands() ||
              &user->GetOperandUse(u->GetOperandIndex()) != u ||
              u->Get() != inst.get()) {
            Report(f, *bb, "use list is inconsistent");
            break;
          }
        }
      }
    }
  }

  //===--------------------------------------------------------------------===//
  // Reporting.
  //===--------------------------------------------------------------------===//

  void Report(const Function& f, const BasicBlock& bb,
              std::string_view message) {
    msgs_->push_back(f.GetName() + ": " + BlockLabel(bb) + ": " +
                     std::string(message));
  }

  void ReportModule(std::string message) {
    msgs_->push_back("module: " + std::move(message));
  }

  void ReportWarning(const Function& f, const BasicBlock& bb,
                     const Instruction& inst, std::string_view message) {
    std::string name = inst.GetName().empty()
                           ? std::string("<unnamed>")
                           : inst.GetName();
    msgs_->push_back("warning: " + f.GetName() + ": " + BlockLabel(bb) +
                     ": alloca '" + name + "' " + std::string(message));
  }

  const VerifyOptions& opts_;
  std::vector<std::string>* msgs_;
  std::set<const BasicBlock*> blocks_;
  std::map<const BasicBlock*, std::set<const BasicBlock*>> preds_of_;
};

}  // namespace

std::vector<std::string> VerifyModule(const Module& m,
                                       const VerifyOptions& opts) {
  std::vector<std::string> msgs;
  Verifier v(opts, &msgs);
  v.RunModule(m);
  return msgs;
}

std::vector<std::string> VerifyFunction(const Function& f,
                                         const VerifyOptions& opts) {
  std::vector<std::string> msgs;
  Verifier v(opts, &msgs);
  v.RunFunction(f);
  return msgs;
}

}  // namespace bcc::ir

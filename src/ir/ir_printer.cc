#include "bcc/ir/ir_printer.hh"

#include <bit>
#include <cassert>
#include <cstdio>

#include "bcc/ir/basic_block.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/instruction.hh"
#include "bcc/support/x87.hh"

namespace bcc::ir {

namespace {

std::string_view LinkageKeyword(Linkage linkage) {
  switch (linkage) {
    case Linkage::kExternal: return "";
    case Linkage::kInternal: return "internal ";
    case Linkage::kPrivate: return "private ";
  }
  return "";
}

/// c"..." escaping: printable ASCII stays literal except `"` and `\`;
/// everything else becomes \XX (uppercase hex), LLVM's own scheme.
std::string EscapeStringBytes(const std::string& bytes) {
  std::string out;
  out.reserve(bytes.size());
  for (unsigned char c : bytes) {
    if (c >= 0x20 && c <= 0x7e && c != '"' && c != '\\') {
      out.push_back(static_cast<char>(c));
    } else {
      static const char kHex[] = "0123456789ABCDEF";
      out.push_back('\\');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0xf]);
    }
  }
  return out;
}

// LLVM requires UTF-8 names to be quoted, including at every use site.
std::string PrintName(const std::string& name) {
  for (unsigned char c : name) {
    if (c >= 0x80) return "\"" + EscapeStringBytes(name) + "\"";
  }
  return name;
}

std::string FormatFPBits(const ConstantFP& fp) {
  char buf[32];
  if (fp.GetType()->IsX86FP80()) {
    const auto bits = X87Bits::FromValue(fp.GetValue());
    std::snprintf(buf, sizeof(buf), "0xK%04X%016llX",
                  static_cast<unsigned>(bits.sign_exponent),
                  static_cast<unsigned long long>(bits.significand));
    return buf;
  }
  const double value = static_cast<double>(fp.GetValue());
  std::snprintf(buf, sizeof(buf), "0x%016llX",
                static_cast<unsigned long long>(std::bit_cast<uint64_t>(value)));
  return buf;
}

/// Return-attribute text (`signext` / `zeroext`), printed before the type.
std::string RetAttrStr(ParamAttr attrs) {
  if (HasAttr(attrs, ParamAttr::kSignExt)) return "signext ";
  if (HasAttr(attrs, ParamAttr::kZeroExt)) return "zeroext ";
  return "";
}

/// Function-attribute text, printed after the signature's closing ')' —
/// e.g. `declare void @f() noreturn` / `define ... noreturn {`.
std::string FnAttrStr(const Function& f) {
  return f.IsNoreturn() ? " noreturn" : "";
}

/// Parameter-attribute text, printed after the parameter type and before
/// the value/name, e.g. ` byval(%struct.S) align 8` or ` signext`.
/// \p pointee_str is the pointee type rendered by the caller (TypeStr is a
/// private member of IRPrinter).
std::string ParamAttrStr(const FunctionType::ParamInfo& p,
                         const std::string& pointee_str) {
  std::string s;
  if (HasAttr(p.attrs, ParamAttr::kSignExt)) {
    s += " signext";
  } else if (HasAttr(p.attrs, ParamAttr::kZeroExt)) {
    s += " zeroext";
  }
  if (HasAttr(p.attrs, ParamAttr::kByVal)) {
    s += " byval(" + pointee_str + ")";
  } else if (HasAttr(p.attrs, ParamAttr::kSRet)) {
    s += " sret(" + pointee_str + ")";
  }
  if ((HasAttr(p.attrs, ParamAttr::kByVal) ||
       HasAttr(p.attrs, ParamAttr::kSRet)) &&
      p.align != 0) {
    s += " align " + std::to_string(p.align);
  }
  return s;
}

}  // namespace

void IRPrinter::Print(const Module& module) {
  PrintStructTypes(module);

  bool printed_globals = false;
  for (const auto& gv : module.GetGlobals()) {
    PrintGlobal(*gv);
    printed_globals = true;
  }
  if (printed_globals) os_ << "\n";

  bool first = true;
  for (const auto& f : module.GetFunctions()) {
    if (f->IsDeclaration()) continue;
    if (!first) os_ << "\n";
    first = false;
    PrintFunctionDefinition(*f);
  }

  for (const auto& f : module.GetFunctions()) {
    if (!f->IsDeclaration() || (!f->IsUsed() && f->UseEmpty())) continue;
    if (!first) os_ << "\n";
    first = false;
    PrintFunctionDeclaration(*f);
  }
}

void IRPrinter::PrintStructTypes(const Module& module) {
  // Struct types are registered on the context in creation order, which is
  // already a valid definition order for printing (LLVM allows forward
  // references in type definitions anyway).
  bool printed = false;
  for (const auto& st : module.GetContext().GetStructTypes()) {
    os_ << "%" << PrintName(st->GetName()) << " = type ";
    if (st->IsOpaque()) {
      os_ << "opaque\n";
      printed = true;
      continue;
    }
    os_ << (st->IsPacked() ? "<{" : "{");
    bool first = true;
    for (const Type* field : st->GetFields()) {
      os_ << (first ? " " : ", ") << TypeStr(field);
      first = false;
    }
    if (first) {
      // Empty body: `<{}>` (packed) / `{}`.
      os_ << (st->IsPacked() ? "{}>" : "}") << "\n";
    } else {
      os_ << " }" << (st->IsPacked() ? ">" : "") << "\n";
    }
    printed = true;
  }
  if (printed) os_ << "\n";
}

void IRPrinter::PrintGlobal(const GlobalVariable& gv) {
  os_ << "@" << PrintName(gv.GetName()) << " = ";
  if (gv.IsDeclaration()) {
    os_ << "external ";
  } else {
    os_ << LinkageKeyword(gv.GetLinkage());
  }
  if (gv.IsUnnamedAddr()) os_ << "unnamed_addr ";
  os_ << (gv.IsConst() ? "constant " : "global ");
  os_ << TypeStr(gv.GetValueType());
  if (!gv.IsDeclaration()) {
    os_ << " " << ConstantStr(gv.GetInitializer());
  }
  os_ << ", align " << gv.GetAlign() << "\n";
}

void IRPrinter::PrintFunctionDefinition(const Function& f) {
  NumberFunction(f);

  os_ << "define " << LinkageKeyword(f.GetLinkage())
      << RetAttrStr(f.GetFunctionType()->GetReturnAttrs())
      << TypeStr(f.GetReturnType()) << " @" << PrintName(f.GetName()) << "(";
  for (unsigned i = 0; i < f.GetNumArgs(); ++i) {
    if (i) os_ << ", ";
    const Argument* arg = f.GetArg(i);
    const auto& p = f.GetFunctionType()->GetParamInfos()[i];
    os_ << TypeStr(arg->GetType())
        << ParamAttrStr(p, p.pointee ? TypeStr(p.pointee) : "")
        << " %" << names_[arg];
  }
  if (f.GetFunctionType()->IsVariadic()) {
    if (f.GetNumArgs()) os_ << ", ";
    os_ << "...";
  }
  os_ << ")" << FnAttrStr(f) << " {\n";

  bool first = true;
  for (const auto& bb : f.GetBlocks()) {
    if (!first) os_ << "\n";
    first = false;
    os_ << names_[bb.get()] << ":\n";
    PrintBlockBody(*bb);
  }
  os_ << "}\n";
}

void IRPrinter::PrintFunctionDeclaration(const Function& f) {
  const FunctionType* ft = f.GetFunctionType();
  os_ << "declare " << RetAttrStr(ft->GetReturnAttrs())
      << TypeStr(ft->GetReturnType()) << " @" << PrintName(f.GetName()) << "(";
  for (unsigned i = 0; i < ft->GetNumParams(); ++i) {
    const auto& p = ft->GetParamInfos()[i];
    if (i) os_ << ", ";
    os_ << TypeStr(p.type)
        << ParamAttrStr(p, p.pointee ? TypeStr(p.pointee) : "");
  }
  if (ft->IsVariadic()) {
    if (ft->GetNumParams()) os_ << ", ";
    os_ << "...";
  }
  os_ << ")" << FnAttrStr(f) << "\n";
}

void IRPrinter::PrintBlockBody(const BasicBlock& bb) {
  for (const auto& inst : bb.GetInstructions()) {
    os_ << "  ";
    PrintInstruction(*inst);
    os_ << "\n";
  }
}

void IRPrinter::PrintInstruction(const Instruction& inst) {
  if (!inst.GetType()->IsVoid()) {
    os_ << "%" << names_[&inst] << " = ";
  }

  switch (inst.GetOpcode()) {
    case Opcode::kAlloca: {
      const auto& a = *inst.As<AllocaInst>();
      os_ << "alloca " << TypeStr(a.GetAllocatedType()) << ", align "
          << a.GetAlign();
      return;
    }
    case Opcode::kLoad: {
      const auto& l = *inst.As<LoadInst>();
      os_ << "load " << (l.IsAtomic() ? "atomic " : "")
          << (l.IsVolatile() ? "volatile " : "") << TypeStr(l.GetType()) << ", "
          << TypedRef(l.GetPointer());
      if (l.IsAtomic()) os_ << " " << GetOrderingName(l.GetOrdering());
      os_ << ", align " << l.GetAlign();
      return;
    }
    case Opcode::kStore: {
      const auto& s = *inst.As<StoreInst>();
      os_ << "store " << (s.IsAtomic() ? "atomic " : "")
          << (s.IsVolatile() ? "volatile " : "")
          << TypedRef(s.GetValueOperand()) << ", " << TypedRef(s.GetPointer());
      if (s.IsAtomic()) os_ << " " << GetOrderingName(s.GetOrdering());
      os_ << ", align " << s.GetAlign();
      return;
    }
    case Opcode::kAtomicRMW: {
      const auto& a = *inst.As<AtomicRMWInst>();
      os_ << "atomicrmw " << (a.IsVolatile() ? "volatile " : "")
          << GetAtomicRMWName(a.GetOperation()) << " "
          << TypedRef(a.GetOperand(0)) << ", " << TypedRef(a.GetOperand(1))
          << " " << GetOrderingName(a.GetOrdering()) << ", align "
          << a.GetAlign();
      return;
    }
    case Opcode::kCmpXchg: {
      const auto& c = *inst.As<AtomicCmpXchgInst>();
      os_ << "cmpxchg " << (c.IsWeak() ? "weak " : "")
          << (c.IsVolatile() ? "volatile " : "") << TypedRef(c.GetOperand(0))
          << ", " << TypedRef(c.GetOperand(1)) << ", "
          << TypedRef(c.GetOperand(2)) << " "
          << GetOrderingName(c.GetSuccessOrdering()) << " "
          << GetOrderingName(c.GetFailureOrdering()) << ", align "
          << c.GetAlign();
      return;
    }
    case Opcode::kFence: {
      const auto& fence = *inst.As<FenceInst>();
      os_ << "fence "
          << (fence.IsSingleThread() ? "syncscope(\"singlethread\") " : "")
          << GetOrderingName(fence.GetOrdering());
      return;
    }
    case Opcode::kExtractValue: {
      os_ << "extractvalue " << TypedRef(inst.GetOperand(0)) << ", "
          << inst.As<ExtractValueInst>()->GetIndex();
      return;
    }
    case Opcode::kGEP: {
      const auto& g = *inst.As<GEPInst>();
      os_ << "getelementptr inbounds " << TypeStr(g.GetSourceType()) << ", "
          << TypedRef(g.GetBase());
      for (unsigned i = 0; i < g.GetNumIndices(); ++i) {
        os_ << ", " << TypedRef(g.GetIndex(i));
      }
      return;
    }
    case Opcode::kICmp:
    case Opcode::kFCmp: {
      const auto& c = *inst.As<CmpInst>();
      os_ << GetOpcodeName(c.GetOpcode()) << " "
          << GetPredicateName(c.GetPredicate()) << " "
          << TypedRef(c.GetLHS()) << ", " << Ref(c.GetRHS());
      return;
    }
    case Opcode::kBr: {
      const auto& b = *inst.As<BranchInst>();
      os_ << "br label %" << names_[b.GetDest()];
      return;
    }
    case Opcode::kCondBr: {
      const auto& b = *inst.As<BranchInst>();
      os_ << "br " << TypedRef(b.GetCondition()) << ", label %"
          << names_[b.GetTrueDest()] << ", label %"
          << names_[b.GetFalseDest()];
      return;
    }
    case Opcode::kSwitch: {
      const auto& s = *inst.As<SwitchInst>();
      os_ << "switch " << TypedRef(s.GetCondition()) << ", label %"
          << names_[s.GetDefaultDest()] << " [\n";
      for (unsigned i = 0; i < s.GetNumCases(); ++i) {
        os_ << "    " << TypedRef(s.GetCaseValue(i)) << ", label %"
            << names_[s.GetCaseDest(i)] << "\n";
      }
      os_ << "  ]";
      return;
    }
    case Opcode::kRet: {
      const auto& r = *inst.As<RetInst>();
      if (const Value* v = r.GetReturnValue()) {
        os_ << "ret " << TypedRef(v);
      } else {
        os_ << "ret void";
      }
      return;
    }
    case Opcode::kUnreachable:
      os_ << "unreachable";
      return;
    case Opcode::kPhi: {
      const auto& p = *inst.As<PhiNode>();
      os_ << "phi " << TypeStr(p.GetType());
      for (unsigned i = 0; i < p.GetNumIncoming(); ++i) {
        os_ << (i ? ", [ " : " [ ") << Ref(p.GetIncomingValue(i)) << ", %"
            << names_[p.GetIncomingBlock(i)] << " ]";
      }
      return;
    }
    case Opcode::kCall: {
      const auto& c = *inst.As<CallInst>();
      const FunctionType* ft = c.GetFunctionType();
      // Variadic calls must spell out the full function type.
      os_ << "call " << RetAttrStr(ft->GetReturnAttrs())
          << (ft->IsVariadic() ? TypeStr(ft) : TypeStr(ft->GetReturnType()))
          << " " << Ref(c.GetCallee()) << "(";
      for (unsigned i = 0; i < c.GetNumArgs(); ++i) {
        if (i) os_ << ", ";
        // Fixed parameters carry their signature attributes at the call
        // site too (LLVM applies byval's hidden copy from the call site):
        // `call i32 @f(i8 signext %x, ptr byval(%struct.S) %p)`.
        if (i < ft->GetNumParams()) {
          const auto& p = ft->GetParamInfos()[i];
          os_ << TypeStr(c.GetArg(i)->GetType())
              << ParamAttrStr(p, p.pointee ? TypeStr(p.pointee) : "")
              << " " << Ref(c.GetArg(i));
        } else {
          os_ << TypedRef(c.GetArg(i));
        }
      }
      os_ << ")";
      return;
    }
    default:
      break;
  }

  if (inst.IsBinaryOp()) {
    const auto& b = *inst.As<BinaryOperator>();
    os_ << GetOpcodeName(b.GetOpcode()) << " " << TypedRef(b.GetLHS()) << ", "
        << Ref(b.GetRHS());
    return;
  }
  if (inst.IsCast()) {
    const auto& c = *inst.As<CastInst>();
    os_ << GetOpcodeName(c.GetOpcode()) << " " << TypedRef(c.GetOperandValue())
        << " to " << TypeStr(c.GetType());
    return;
  }
  assert(false && "unhandled instruction in printer");
}

std::string IRPrinter::TypeStr(const Type* t) {
  switch (t->GetKind()) {
    case TypeKind::kVoid: return "void";
    case TypeKind::kInteger:
      return "i" + std::to_string(t->As<IntegerType>()->GetBits());
    case TypeKind::kFloat: return "float";
    case TypeKind::kDouble: return "double";
    case TypeKind::kX86FP80:
      return "x86_fp80";
    case TypeKind::kPointer: return "ptr";
    case TypeKind::kArray: {
      const auto* at = t->As<ArrayType>();
      return "[" + std::to_string(at->GetNumElements()) + " x " +
             TypeStr(at->GetElementType()) + "]";
    }
    case TypeKind::kStruct: {
      const auto* st = t->As<StructType>();
      if (!st->GetName().empty()) return "%" + PrintName(st->GetName());
      std::string fields = "{ ";
      for (auto* field : st->GetFields()) {
        if (fields.size() > 2) fields += ", ";
        fields += TypeStr(field);
      }
      return fields + " }";
    }
    case TypeKind::kFunction: {
      const auto* ft = t->As<FunctionType>();
      std::string s = TypeStr(ft->GetReturnType()) + " (";
      for (unsigned i = 0; i < ft->GetNumParams(); ++i) {
        if (i) s += ", ";
        s += TypeStr(ft->GetParamInfos()[i].type);
      }
      if (ft->IsVariadic()) {
        if (ft->GetNumParams()) s += ", ";
        s += "...";
      }
      return s + ")";
    }
  }
  return "";
}

std::string IRPrinter::Ref(const Value* v) {
  if (v->IsConstant()) return ConstantStr(v->As<Constant>());
  return "%" + names_[v];
}

std::string IRPrinter::TypedRef(const Value* v) {
  return TypeStr(v->GetType()) + " " + Ref(v);
}

std::string IRPrinter::ConstantStr(const Constant* c) {
  switch (c->GetValueKind()) {
    case ValueKind::kConstantInt: {
      const auto* ci = c->As<ConstantInt>();
      if (ci->GetType()->As<IntegerType>()->GetBits() == 1) {
        return ci->GetValue() & 1 ? "true" : "false";
      }
      return std::to_string(ci->GetSExtValue());
    }
    case ValueKind::kConstantFP:
      return FormatFPBits(*c->As<ConstantFP>());
    case ValueKind::kConstantNullPtr:
      return "null";
    case ValueKind::kConstantUndef:
      return "undef";
    case ValueKind::kConstantAggregateZero:
      return "zeroinitializer";
    case ValueKind::kConstantString:
      return "c\"" + EscapeStringBytes(c->As<ConstantString>()->GetBytes()) +
             "\"";
    case ValueKind::kConstantExpr: {
      const auto* expr = c->As<ConstantExpr>();
      std::string s(GetOpcodeName(expr->GetOpcode()));
      s += " (";
      if (expr->GetOpcode() == Opcode::kGEP) {
        s += TypeStr(expr->GetSourceType());
        for (unsigned i = 0; i < expr->GetNumOperands(); ++i)
          s += ", " + TypedRef(expr->GetOperand(i));
      } else {
        s += TypedRef(expr->GetOperand(0)) + " to " + TypeStr(expr->GetType());
      }
      return s + ")";
    }
    case ValueKind::kConstantAggregate: {
      const auto* agg = c->As<ConstantAggregate>();
      const bool is_struct = agg->GetType()->IsStruct();
      const bool is_packed =
          is_struct && agg->GetType()->As<StructType>()->IsPacked();
      std::string s = is_struct ? (is_packed ? "<{ " : "{ ") : "[ ";
      const auto& elems = agg->GetElements();
      for (size_t i = 0; i < elems.size(); ++i) {
        if (i) s += ", ";
        s += TypeStr(elems[i]->GetType()) + " " + ConstantStr(elems[i]);
      }
      return s + (is_struct ? (is_packed ? " }>" : " }") : " ]");
    }
    case ValueKind::kGlobalVariable:
    case ValueKind::kFunction:
      return "@" + PrintName(c->GetName());
    default:
      assert(false && "not a printable constant");
      return "";
  }
}

void IRPrinter::NumberFunction(const Function& f) {
  names_.clear();
  name_counts_.clear();
  next_slot_ = 0;

  for (unsigned i = 0; i < f.GetNumArgs(); ++i) AssignName(f.GetArg(i));
  for (const auto& bb : f.GetBlocks()) {
    AssignName(bb.get());
    for (const auto& inst : bb->GetInstructions()) {
      if (!inst->GetType()->IsVoid()) AssignName(inst.get());
    }
  }
}

std::string IRPrinter::AssignName(const Value* v) {
  std::string name;
  if (v->HasName()) {
    unsigned count = name_counts_[v->GetName()]++;
    name = count == 0 ? v->GetName()
                      : v->GetName() + std::to_string(count);
  } else {
    // Unnamed values and blocks share one numbering, like LLVM.
    name = std::to_string(next_slot_++);
  }
  name = PrintName(name);
  names_[v] = name;
  return name;
}

}  // namespace bcc::ir

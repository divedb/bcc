#include "codegen_function.hh"

#include <algorithm>
#include <cassert>
#include <utility>

namespace bcc::codegen {

void CodeGenFunction::EmitFunction(const FunctionDecl* fd, ir::Function* fn) {
  fn_ = fn;
  fn_decl_ = fd;
  const AbiFunctionInfo& abi = cgm_.GetTypes().ArrangeFunction(fd->GetType());

  ir::BasicBlock* entry = CreateBlock("entry");
  EmitBlock(entry);
  builder_.SetAllocaBlock(entry);
  return_block_ = CreateBlock("return");

  QualType ret_type = fd->GetReturnType();
  unsigned ir_arg = 0;

  if (abi.ret.kind == AbiKind::kSRet) {
    // psABI "Returning of Values": the caller passed the result slot as a
    // hidden first argument; writes through it ARE the return.
    ir::Argument* slot = fn->GetArg(ir_arg++);
    slot->SetName("agg.result");
    return_value_ = Address(slot, abi.ret.align);
  } else if (!ret_type->IsVoidType()) {
    // The return slot's carrier type: the C type for scalar returns, the
    // IR return type (piece scalar / coerce struct) for coerced aggregate
    // returns, so the epilogue's load never reads past the slot. C-side
    // stores of the aggregate type write at most the carrier's size.
    const ir::Type* carrier =
        abi.ret.kind == AbiKind::kCoercePieces ? abi.ret.ir_type
                                               : ConvertType(ret_type);
    const uint64_t align = Ast().GetTypeAlign(ret_type);
    return_value_ = Address(builder_.CreateAlloca(carrier, align, "retval"),
                            align);
  }

  // Parameters: %x.addr allocas; the body only ever sees the alloca.
  // Coerced aggregates arrive as scalar pieces that are stored back into
  // the parameter's memory; byval parameters already arrive as a pointer
  // to a private copy and bind to it directly.
  const auto& params = fd->GetParams();
  for (unsigned i = 0; i < params.size(); ++i) {
    const ParmVarDecl* parm = params[i];
    std::string name(parm->GetName());
    uint64_t align = Ast().GetTypeAlign(parm->GetType());
    const AbiArgInfo& a = abi.params[i];

    switch (a.kind) {
      case AbiKind::kByVal: {
        ir::Argument* arg = fn->GetArg(ir_arg++);
        arg->SetName(name);
        local_addrs_[parm] = Address(arg, a.align);
        break;
      }
      case AbiKind::kCoercePieces: {
        ir::Value* slot = builder_.CreateAlloca(ConvertType(parm->GetType()),
                                                align, name);
        for (unsigned k = 0; k < a.pieces.size(); ++k) {
          ir::Argument* piece = fn->GetArg(ir_arg++);
          piece->SetName(k == 0 ? name + ".coerce"
                                : name + ".coerce" + std::to_string(k));
          const ir::Value* addr = slot;
          if (a.pieces[k].offset != 0) {
            addr = builder_.CreateGEP(Ir().GetInt8Type(), slot,
                                      {Ir().GetInt64(a.pieces[k].offset)},
                                      "");
          }
          builder_.CreateStore(
              piece, addr,
              std::min<uint64_t>(align, AbiTypeByteSize(a.pieces[k].type)),
              cgm_.GetTypes().IsVolatileAccess(parm->GetType()));
        }
        local_addrs_[parm] = Address(slot, align);
        break;
      }
      case AbiKind::kUnsupported:
        // Diagnosed during arrangement; keep consuming an IR argument so
        // the body's DeclRefs land somewhere valid.
        ++ir_arg;
        local_addrs_[parm] = Address(
            builder_.CreateAlloca(Ir().GetInt8Type(), 1, name + ".err"), 1);
        break;
      default: {
        ir::Argument* arg = fn->GetArg(ir_arg++);
        arg->SetName(name);
        ir::Value* slot = builder_.CreateAlloca(ConvertType(parm->GetType()),
                                                align, name + ".addr");
        builder_.CreateStore(arg, slot, align,
                             cgm_.GetTypes().IsVolatileAccess(parm->GetType()));
        local_addrs_[parm] = Address(slot, align);
        break;
      }
    }
  }
  assert(ir_arg == fn->GetNumArgs() && "parameter/argument count mismatch");

  // C11 5.1.2.2.3: main returns 0 on falling off the end.
  if (fd->GetName() == "main" && return_value_.IsValid() &&
      abi.ret.kind != AbiKind::kSRet) {
    builder_.CreateStore(Ir().GetInt32(0), return_value_.ptr,
                         return_value_.align);
  }

  EmitStmt(fd->GetBody());

  // Fall-through (and the shared epilogue): EmitBlock branches the current
  // block into `return` if it is unterminated.
  EmitBlock(return_block_);
  if (abi.ret.kind == AbiKind::kSRet || !return_value_.IsValid()) {
    // sret: the result was already written through the hidden pointer.
    builder_.CreateRetVoid();
  } else {
    // Load the carrier (C type for scalars, ABI type for coerced
    // aggregates) and return it; the signature attributes handle any
    // required extension.
    const ir::Value* v = builder_.CreateLoad(
        fn->GetReturnType(), return_value_.ptr, return_value_.align);
    builder_.CreateRet(v);
  }
}

ir::BasicBlock* CodeGenFunction::CreateBlock(std::string name) {
  auto bb = std::make_unique<ir::BasicBlock>(std::move(name));
  ir::BasicBlock* raw = bb.get();
  pending_blocks_.emplace(raw, std::move(bb));
  return raw;
}

void CodeGenFunction::EmitBlock(ir::BasicBlock* bb) {
  auto it = pending_blocks_.find(bb);
  assert(it != pending_blocks_.end() && "block emitted twice");
  std::unique_ptr<ir::BasicBlock> owned = std::move(it->second);
  pending_blocks_.erase(it);

  if (HaveInsertPoint()) builder_.CreateBr(bb);
  fn_->AppendBlock(std::move(owned));
  builder_.SetInsertPoint(bb);
}

bool CodeGenFunction::HaveInsertPoint() const noexcept {
  ir::BasicBlock* cur = builder_.GetInsertBlock();
  return cur != nullptr && !cur->IsTerminated();
}

Address CodeGenFunction::CreateTempAlloca(QualType type, std::string name) {
  uint64_t align = Ast().GetTypeAlign(type);
  return Address(
      builder_.CreateAlloca(ConvertType(type), align, std::move(name)),
      align);
}

Address CodeGenFunction::CreateTempAllocaIR(const ir::Type* type,
                                            std::string name,
                                            uint64_t align) {
  return Address(builder_.CreateAlloca(type, align, std::move(name)), align);
}

}  // namespace bcc::codegen

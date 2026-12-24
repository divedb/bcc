#include "codegen_types.hh"

#include <cassert>
#include <utility>
#include <vector>

namespace bcc::codegen {

const AbiFunctionInfo& CodeGenTypes::ArrangeFunction(QualType fn_type) {
  const Type* canon = fn_type.GetCanonical().GetTypePtr();
  auto it = abi_sigs_.find(canon);
  if (it != abi_sigs_.end()) return it->second;

  AbiFunctionInfo info;
  const auto* ft = canon->As<FunctionType>();
  assert(ft && "not a function type");
  info.proto = canon->As<FunctionProtoType>();

  // Return value.
  const QualType ret = ft->GetReturnType();
  if (ret->IsVoidType()) {
    info.ret.kind = AbiKind::kDirect;
    info.ret.ir_type = ir_.GetVoidType();
  } else {
    info.ret = ArrangeArg(ret, /*is_return=*/true);
  }

  // Parameters.
  std::vector<ir::FunctionType::ParamInfo> ir_params;
  if (info.proto) {
    info.params.reserve(info.proto->GetNumParams());
    for (QualType p : info.proto->GetParamTypes()) {
      AbiArgInfo a = ArrangeArg(p, /*is_return=*/false);
      switch (a.kind) {
        case AbiKind::kDirect:
        case AbiKind::kExtendSigned:
        case AbiKind::kExtendUnsigned: {
          ir::FunctionType::ParamInfo ip;
          ip.type = a.ir_type;
          ip.attrs = a.attrs;
          ir_params.push_back(ip);
          break;
        }
        case AbiKind::kByVal: {
          ir::FunctionType::ParamInfo ip;
          ip.type = ir_.GetPointerType();
          ip.attrs = ir::ParamAttr::kByVal;
          ip.pointee = a.memory_type;
          ip.align = a.align;
          ir_params.push_back(ip);
          break;
        }
        case AbiKind::kCoercePieces: {
          for (const AbiPiece& piece : a.pieces) {
            ir::FunctionType::ParamInfo ip;
            ip.type = piece.type;
            ir_params.push_back(ip);
          }
          break;
        }
        case AbiKind::kUnsupported: {
          // Keep the IR arity consistent after the diagnostic.
          ir::FunctionType::ParamInfo ip;
          ip.type = ir_.GetInt8Type();
          ir_params.push_back(ip);
          break;
        }
        case AbiKind::kSRet:
          break;  // parameters are never sret
      }
      info.params.push_back(std::move(a));
    }
  }
  const bool variadic = info.proto ? info.proto->IsVariadic() : true;

  // Hidden sret result pointer becomes the first IR parameter.
  if (info.ret.kind == AbiKind::kSRet) {
    ir::FunctionType::ParamInfo sret;
    sret.type = ir_.GetPointerType();
    sret.attrs = ir::ParamAttr::kSRet;
    sret.pointee = info.ret.memory_type;
    sret.align = info.ret.align;
    ir_params.insert(ir_params.begin(), sret);
  }

  info.ir_type = ir_.GetFunctionType(info.ret.ir_type, info.ret.attrs,
                                     std::move(ir_params), variadic);

  it = abi_sigs_.emplace(canon, std::move(info)).first;
  return it->second;
}

}  // namespace bcc::codegen

#pragma once

#include <cstdint>
#include <string_view>

namespace bcc::ir {

enum class Opcode : uint8_t {
  // Memory
  kAlloca,
  kLoad,
  kStore,
  kGEP,
  // Integer arithmetic / bitwise (binary)
  kAdd,
  kSub,
  kMul,
  kSDiv,
  kUDiv,
  kSRem,
  kURem,
  kShl,
  kLShr,
  kAShr,
  kAnd,
  kOr,
  kXor,
  // FP arithmetic (binary)
  kFAdd,
  kFSub,
  kFMul,
  kFDiv,
  // Compare
  kICmp,
  kFCmp,
  // Casts (unary, with destination type)
  kTrunc,
  kZExt,
  kSExt,
  kFPTrunc,
  kFPExt,
  kFPToSI,
  kFPToUI,
  kSIToFP,
  kUIToFP,
  kPtrToInt,
  kIntToPtr,
  // Control
  kBr,
  kCondBr,
  kSwitch,
  kRet,
  kUnreachable,
  kPhi,
  // Other
  kCall,
};

/// The LLVM mnemonic for \p op ("add", "icmp", ...; kCondBr prints as "br").
std::string_view GetOpcodeName(Opcode op) noexcept;

}  // namespace bcc::ir

#pragma once

#include <cstdint>
#include <string_view>

namespace bcc::ir {

enum class AtomicOrdering : uint8_t {
  kNotAtomic,
  kMonotonic,
  kAcquire,
  kRelease,
  kAcquireRelease,
  kSequentiallyConsistent
};

enum class AtomicRMWOp : uint8_t {
  kExchange,
  kAdd,
  kSub,
  kAnd,
  kNand,
  kOr,
  kXor,
  kMax,
  kMin,
  kUMax,
  kUMin
};

std::string_view GetOrderingName(AtomicOrdering order) noexcept;
std::string_view GetAtomicRMWName(AtomicRMWOp op) noexcept;

enum class Opcode : uint8_t {
  // Memory
  kAlloca,
  kLoad,
  kStore,
  kAtomicRMW,
  kCmpXchg,
  kFence,
  kExtractValue,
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
  kBitCast,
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

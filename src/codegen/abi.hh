#pragma once

#include <vector>

#include "bcc/ast/type.hh"
#include "bcc/ir/type.hh"

namespace bcc::codegen {

/// \brief How one C parameter / return value is lowered at the x86-64 SysV
///        psABI level (§3.2.3; the exact clauses are cited in
///        docs/abi/README.md).
enum class AbiKind {
  /// Scalar (including x86_fp80): passed as its
  /// IR type, no attributes.
  kDirect,
  /// Sub-register integer (i8/i16): carries `signext` (LLVM inserts the
  /// caller-side extension; see docs/abi/README.md §1.1 for why we emit it
  /// although the psABI does not require the caller to extend).
  kExtendSigned,
  /// Unsigned sub-register integer and `_Bool`: carries `zeroext`.
  kExtendUnsigned,
  /// Aggregate of at most two eightbytes, all pieces expressible as
  /// i8/i16/i32/i64/float/double (or x86_fp80 for a pure x87 return).
  /// Rewritten ("coerced") into one scalar
  /// IR parameter per piece — e.g. `struct {int,int}` becomes `i64`,
  /// `struct {long,float}` becomes `(i64, float)`.
  kCoercePieces,
  /// Aggregate of class MEMORY (larger than two eightbytes) as a
  /// *parameter*: one `ptr byval(<ty>) align N` parameter; the hidden
  /// copy is made from the call site.
  kByVal,
  /// Aggregate of class MEMORY as a *return value*: the IR return type
  /// becomes `void` and a hidden first `ptr sret(<ty>) align N` parameter
  /// receives the caller-provided result slot (psABI §3.2.3 "Returning of
  /// Values").
  kSRet,
  /// A shape the current IR cannot express faithfully (e.g. a trailing
  /// three-byte piece). Diagnosed, never silently mis-lowered.
  kUnsupported,
};

/// \brief One eightbyte piece of a coerced aggregate (kCoercePieces).
struct AbiPiece {
  /// The piece's IR type: i8/i16/i32/i64 (INTEGER eightbyte) or
  /// float/double (SSE eightbyte; a pure-SSE eightbyte is moved
  /// bit-preservingly as `double`).
  const ir::Type* type = nullptr;
  /// Byte offset of the piece within the C object.
  uint64_t offset = 0;
};

/// \brief Size in bytes of a piece/parameter IR type.
inline uint64_t AbiTypeByteSize(const ir::Type* t) {
  if (const auto* it = t->As<ir::IntegerType>()) {
    return (it->GetBits() + 7) / 8;
  }
  if (t->IsFloat()) return 4;
  if (t->IsDouble()) return 8;
  if (t->IsX86FP80()) return 16;
  return 1;  // unreachable for pieces
}

/// \brief The ABI lowering decision for one C parameter or return value.
struct AbiArgInfo {
  AbiKind kind = AbiKind::kDirect;

  /// The C-side type (for temporary slots, copies and diagnostics).
  QualType ast_type;

  /// kDirect/kExtend*: the scalar IR type.
  /// As a *return*: also kCoercePieces (the piece type for one piece, a
  /// synthesized first-class struct for two pieces) and `void` for kSRet.
  const ir::Type* ir_type = nullptr;

  /// kCoercePieces: 1-2 pieces, in offset order.
  std::vector<AbiPiece> pieces;

  /// kByVal/kSRet: the aggregate IR type the pointer points at, and the
  /// alignment for the byval/sret copy.
  const ir::Type* memory_type = nullptr;
  uint64_t align = 0;

  /// kExtendSigned/kExtendUnsigned: the signature attribute to attach
  /// (also used for the return value).
  ir::ParamAttr attrs = ir::ParamAttr::kNone;

  /// Number of IR parameters this argument expands to on the parameter
  /// side (kCoercePieces: pieces.size(); everything else: 1).
  unsigned NumIRParams() const noexcept {
    return kind == AbiKind::kCoercePieces
               ? static_cast<unsigned>(pieces.size())
               : 1u;
  }
};

/// \brief The complete ABI arrangement of one C function type, plus the
///        assembled IR signature. Memoized per canonical type by
///        CodeGenTypes::ArrangeFunction.
struct AbiFunctionInfo {
  /// The prototype, or null for a no-proto function (lowered as variadic
  /// with no fixed parameters).
  const FunctionProtoType* proto = nullptr;

  /// One entry per fixed C parameter.
  std::vector<AbiArgInfo> params;

  /// The return arrangement. If kind is kSRet, the IR signature's first
  /// parameter is the hidden result pointer.
  AbiArgInfo ret;

  /// The ABI-lowered IR signature (= ConvertFunctionType's result).
  const ir::FunctionType* ir_type = nullptr;

  /// First IR parameter index for C parameter \p i (kSRet shifts by one).
  unsigned ParamIRIndex(unsigned i) const noexcept {
    unsigned idx = ret.kind == AbiKind::kSRet ? 1 : 0;
    for (unsigned k = 0; k < i; ++k) idx += params[k].NumIRParams();
    return idx;
  }
};

}  // namespace bcc::codegen

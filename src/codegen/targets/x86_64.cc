#include "codegen_types.hh"

#include <algorithm>
#include <cassert>
#include <string>

#include "bcc/ast/ast_context.hh"

namespace bcc::codegen {

namespace {

/// One entry per byte of the (at most two) eightbytes of a small
/// aggregate; the psABI classification algorithm (§3.2.3 "Classification")
/// reduces to this byte map for the C subset bcc supports.
enum class ChunkClass : uint8_t {
  kNone,    ///< padding / not covered by any field
  kInteger, ///< any integer/pointer/bit-field bits (INTEGER dominates)
  kSse,     ///< purely float/double
};

/// Marks the byte range of scalar/pointer type \p t at \p offset. INTEGER
/// dominates SSE when ranges overlap (union members share bytes; the
/// psABI merge rules put INTEGER above SSE).
void MarkScalar(ASTContext& ast, QualType t, uint64_t offset,
                ChunkClass* bytes) {
  const Type* canon = t.GetCanonical().GetTypePtr();
  const bool is_integer =
      canon->IsIntegerType() || canon->IsPointerType();
  const ChunkClass cls = is_integer ? ChunkClass::kInteger : ChunkClass::kSse;
  const uint64_t size = ast.GetTypeSize(t);
  for (uint64_t b = offset; b < offset + size && b < 16; ++b) {
    if (cls == ChunkClass::kInteger) {
      bytes[b] = ChunkClass::kInteger;
    } else if (bytes[b] == ChunkClass::kNone) {
      bytes[b] = ChunkClass::kSse;
    }
  }
}

/// Recursively marks every byte covered by \p t at \p offset.
void MarkType(ASTContext& ast, QualType t, uint64_t offset, ChunkClass* bytes,
              bool& has_x87) {
  const Type* canon = t.GetCanonical().GetTypePtr();

  if (const auto* rt = canon->As<RecordType>()) {
    const RecordDecl* rd = rt->GetDecl();
    if (!rd->IsCompleteDefinition()) return;
    const RecordLayout& layout = ast.GetRecordLayout(rd);
    const auto& fields = rd->GetFields();
    for (size_t i = 0; i < fields.size(); ++i) {
      const FieldDecl* fd = fields[i];
      if (fd->IsBitField()) {
        // Bit-field bits are INTEGER; the psABI classifies their storage.
        if (fd->GetBitWidth() == 0) continue;
        const uint64_t lo = offset + layout.field_offsets_bits[i] / 8;
        const uint64_t hi =
            offset + (layout.field_offsets_bits[i] + fd->GetBitWidth() + 7) / 8;
        for (uint64_t b = lo; b < hi && b < 16; ++b) {
          bytes[b] = ChunkClass::kInteger;
        }
        continue;
      }
      MarkType(ast, fd->GetType(), offset + layout.field_offsets_bits[i] / 8,
               bytes, has_x87);
    }
    return;
  }

  if (const auto* at = canon->As<ConstantArrayType>()) {
    const QualType elem = at->GetElementType();
    const uint64_t elem_size = ast.GetTypeSize(elem);
    for (uint64_t i = 0; i < at->GetSize(); ++i) {
      MarkType(ast, elem, offset + i * elem_size, bytes, has_x87);
    }
    return;
  }

  if (canon == ast.LongDoubleTy().GetTypePtr()) {
    // In a <=16-byte aggregate this occupies both eightbytes. Keep its
    // classes separate until all overlapping union members are known.
    has_x87 = true;
    return;
  }
  MarkScalar(ast, t, offset, bytes);
}

/// \brief psABI §3.2.3 "Classification": "If ... it contains unaligned
///        fields, it has class MEMORY" — the packed-record rule
///        (docs/abi/README.md §5). Recursively checks that every scalar
///        sits at a multiple of its natural type alignment.
bool HasUnalignedField(ASTContext& ast, QualType t, uint64_t offset) {
  const Type* canon = t.GetCanonical().GetTypePtr();

  if (const auto* rt = canon->As<RecordType>()) {
    const RecordDecl* rd = rt->GetDecl();
    if (!rd->IsCompleteDefinition()) return false;
    const RecordLayout& layout = ast.GetRecordLayout(rd);
    const auto& fields = rd->GetFields();
    for (size_t i = 0; i < fields.size(); ++i) {
      const FieldDecl* fd = fields[i];
      // Bit-fields classify as INTEGER bits and are rejected in packed
      // records before layout anyway (parser check).
      if (fd->IsBitField()) continue;
      if (HasUnalignedField(ast, fd->GetType(),
                            offset + layout.field_offsets_bits[i] / 8)) {
        return true;
      }
    }
    return false;
  }

  if (const auto* at = canon->As<ConstantArrayType>()) {
    const QualType elem = at->GetElementType();
    const uint64_t elem_size = ast.GetTypeSize(elem);
    for (uint64_t i = 0; i < at->GetSize(); ++i) {
      if (HasUnalignedField(ast, elem, offset + i * elem_size)) return true;
    }
    return false;
  }

  // Scalar/pointer leaf: its natural alignment must hold at this offset.
  return offset % ast.GetTypeAlign(t) != 0;
}

/// \brief Builds the eightbyte pieces of a small (<= 16 bytes) aggregate.
/// \return false if a piece is not expressible in the IR's integer/float
///         types (e.g. a 3-byte tail of a packed struct) — the caller
///         diagnoses instead of mis-lowering.
bool BuildPieces(ir::IRContext& ir, const ChunkClass* bytes, uint64_t size,
                 std::vector<AbiPiece>& pieces) {
  if (size == 0 || size > 16) return false;

  for (unsigned chunk = 0; chunk * 8 < size; ++chunk) {
    const uint64_t lo = chunk * 8;
    const uint64_t hi = std::min<uint64_t>(lo + 8, size);
    ChunkClass cls = ChunkClass::kNone;
    for (uint64_t b = lo; b < hi; ++b) {
      if (bytes[b] == ChunkClass::kInteger) {
        cls = ChunkClass::kInteger;
        break;  // INTEGER dominates
      }
      if (bytes[b] == ChunkClass::kSse) cls = ChunkClass::kSse;
    }
    if (cls == ChunkClass::kNone) continue;

    const uint64_t n = hi - lo;
    const ir::Type* piece = nullptr;
    if (cls == ChunkClass::kInteger) {
      switch (n) {
        case 8: piece = ir.GetInt64Type(); break;
        case 4: piece = ir.GetInt32Type(); break;
        case 2: piece = ir.GetInt16Type(); break;
        case 1: piece = ir.GetInt8Type(); break;
        default: return false;  // 3/5/6/7-byte tails: unsupported
      }
    } else {
      // A pure-SSE eightbyte moves bit-preservingly as `double` (the
      // psABI gives it one vector register either way); a 4-byte SSE
      // tail moves as `float`.
      if (n == 8) {
        piece = ir.GetDoubleType();
      } else if (n == 4) {
        piece = ir.GetFloatType();
      } else {
        return false;
      }
    }
    pieces.push_back({piece, lo});
  }
  return !pieces.empty();
}

const char* CoerceTypeBaseName(const Type* canon) {
  if (const auto* rt = canon->As<RecordType>()) {
    const RecordDecl* rd = rt->GetDecl();
    if (rd->GetIdentifier()) {
      return rd->IsUnion() ? "union.coerce" : "struct.coerce";
    }
  }
  return "array.coerce";
}

}  // namespace

AbiArgInfo CodeGenTypes::ArrangeArg(QualType t, bool is_return) {
  AbiArgInfo a;
  a.ast_type = t;
  const Type* canon = t.GetCanonical().GetTypePtr();

  const bool is_aggregate = canon->IsRecordType() || canon->IsArrayType();
  if (!is_aggregate) {
    a.ir_type = Convert(t);
    if (canon->IsBoolType()) {
      // _Bool is i8 in memory; the ABI passes 0/1 in the low byte.
      a.kind = AbiKind::kExtendUnsigned;
      a.attrs = ir::ParamAttr::kZeroExt;
    } else if (canon->IsIntegerType() &&
               (ast_.GetTypeSize(t) == 1 || ast_.GetTypeSize(t) == 2)) {
      // Sub-register integers: the attribute lets the backend extend
      // (char/signed char/short and their unsigned variants; enums are
      // int-sized and never reach here).
      if (ast_.IsSignedIntegerType(t)) {
        a.kind = AbiKind::kExtendSigned;
        a.attrs = ir::ParamAttr::kSignExt;
      } else {
        a.kind = AbiKind::kExtendUnsigned;
        a.attrs = ir::ParamAttr::kZeroExt;
      }
    } else {
      a.kind = AbiKind::kDirect;
    }
    return a;
  }

  // Aggregates: MEMORY class beyond two eightbytes (§3.2.3 post-merger
  // cleanup), or when the aggregate contains unaligned fields (packed
  // records — §5, docs/abi/README.md). Otherwise coerced into scalar
  // pieces.
  const uint64_t size = ast_.GetTypeSize(t);
  bool memory = size > 16 || HasUnalignedField(ast_, t, 0);
  ChunkClass bytes[16] = {};
  bool has_x87 = false;
  if (!memory) MarkType(ast_, t, 0, bytes, has_x87);
  if (has_x87) {
    // SysV §3.2.3: INTEGER wins over X87/X87UP in each eightbyte.
    // A pure pair returns in st(0) but is passed on the stack. A mixed
    // SSE class or an orphan X87UP forces the whole object to memory.
    if (is_return && std::all_of(bytes, bytes + 16, [](ChunkClass c) {
          return c == ChunkClass::kNone;
        })) {
      a.kind = AbiKind::kCoercePieces;
      a.ir_type = ir_.GetX86FP80Type();
      a.pieces.push_back({a.ir_type, 0});
      return a;
    }
    memory =
        std::find(bytes, bytes + 8, ChunkClass::kInteger) == bytes + 8 ||
        std::find(bytes + 8, bytes + 16, ChunkClass::kInteger) == bytes + 16;
  }
  if (memory) {
    a.kind = is_return ? AbiKind::kSRet : AbiKind::kByVal;
    a.memory_type = Convert(t);
    a.align = ast_.GetTypeAlign(t);
    a.ir_type = is_return ? ir_.GetVoidType() : ir_.GetPointerType();
    return a;
  }

  a.pieces.reserve(2);
  if (!BuildPieces(ir_, bytes, size, a.pieces)) {
    a.kind = AbiKind::kUnsupported;
    a.ir_type = ir_.GetVoidType();
    return a;
  }
  a.kind = AbiKind::kCoercePieces;
  if (is_return) {
    // The IR return value is a single value: one piece as-is, two pieces
    // as a first-class struct (machine code: one register per piece).
    a.ir_type = a.pieces.size() == 1 ? a.pieces[0].type
                                     : GetCoerceReturnType(t, a.pieces);
  } else {
    a.ir_type = ir_.GetPointerType();  // unused for multi-piece params
  }
  return a;
}

const ir::Type* CodeGenTypes::GetCoerceReturnType(
    QualType aggregate, const std::vector<AbiPiece>& pieces) {
  const Type* canon = aggregate.GetCanonical().GetTypePtr();
  auto it = coerce_rets_.find(canon);
  if (it != coerce_rets_.end()) return it->second;

  assert(pieces.size() == 2);
  std::vector<const ir::Type*> fields{pieces[0].type, pieces[1].type};
  // LLVM struct layout: field 1 at offset 8; size padded to the 8-byte
  // alignment the first (full-eightbyte) piece forces.
  const uint64_t size = (8 + AbiTypeByteSize(pieces[1].type) + 7) / 8 * 8;

  std::string name = CoerceTypeBaseName(canon);
  if (const auto* rt = canon->As<RecordType>()) {
    const RecordDecl* rd = rt->GetDecl();
    if (rd->GetIdentifier()) {
      name = std::string(rd->IsUnion() ? "union." : "struct.") +
             std::string(rd->GetName()) + ".coerce";
    }
  }
  ir::StructType* st = ir_.CreateStructType(std::move(name));
  st->SetBody(std::move(fields), size, 8);

  const ir::Type* result = st;
  coerce_rets_.emplace(canon, result);
  return result;
}

}  // namespace bcc::codegen

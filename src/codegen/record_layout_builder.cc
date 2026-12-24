#include "codegen_types.hh"

#include <string>
#include <utility>
#include <vector>

namespace bcc::codegen {

const RecordInfo& CodeGenTypes::GetRecordInfo(const RecordDecl* record) {
  auto it = records_.find(record);
  if (it != records_.end()) {
    // Complete the body if the record was completed after first use
    // (forward declaration referenced through a pointer).
    if (!it->second.type->IsOpaque() || !record->IsCompleteDefinition()) {
      return it->second;
    }
  } else {
    std::string prefix = record->IsUnion() ? "union." : "struct.";
    std::string tag = record->GetIdentifier()
                          ? std::string(record->GetName())
                          : std::string("anon");
    RecordInfo info;
    info.type = ir_.CreateStructType(prefix + tag);
    it = records_.emplace(record, std::move(info)).first;
    if (!record->IsCompleteDefinition()) return it->second;
  }

  RecordInfo& info = it->second;
  const RecordLayout& layout = ast_.GetRecordLayout(record);
  const auto& fields = record->GetFields();

  if (record->IsUnion()) {
    // Unions are a bag of bytes; members are accessed through the base
    // pointer (opaque pointers make this cast-free).
    info.type->SetBody({ir_.GetArrayType(ir_.GetInt8Type(), layout.size)},
                       layout.size, layout.align);
    for (size_t i = 0; i < fields.size(); ++i) {
      const FieldDecl* fd = fields[i];
      if (!fd->IsBitField() || fd->GetBitWidth() == 0) continue;
      uint64_t unit_bits = ast_.GetTypeSize(fd->GetType()) * 8;
      info.bit_fields[fd] = BitFieldInfo{
          0, static_cast<unsigned>(unit_bits), 0, fd->GetBitWidth(),
          ast_.IsSignedIntegerType(fd->GetType())};
    }
    return info;
  }

  std::vector<const ir::Type*> ir_fields;
  uint64_t offset = 0;  // bytes covered so far
  // A packed IR struct (`<{...}>`) lays fields out at consecutive byte
  // offsets, so the explicit padding arrays below reproduce the AST
  // RecordLayout byte-exactly. Needed whenever GNU packed puts a member
  // below its natural alignment (record- or field-level).
  bool ir_packed = record->IsPacked();
  for (size_t i = 0; i < fields.size(); ++i) {
    const FieldDecl* fd = fields[i];
    uint64_t bit_offset = layout.field_offsets_bits[i];
    ir_packed = ir_packed || fd->IsPacked();

    if (fd->IsBitField()) {
      if (fd->GetBitWidth() == 0) continue;  // alignment-only
      // The storage unit is the sizeof(declared type)-sized, naturally
      // aligned unit containing the bits; the bits themselves are covered
      // by padding fields, not IR fields.
      uint64_t unit_bits = ast_.GetTypeSize(fd->GetType()) * 8;
      uint64_t storage_offset = bit_offset / unit_bits * (unit_bits / 8);
      info.bit_fields[fd] = BitFieldInfo{
          storage_offset, static_cast<unsigned>(unit_bits),
          static_cast<unsigned>(bit_offset - storage_offset * 8),
          fd->GetBitWidth(), ast_.IsSignedIntegerType(fd->GetType())};
      continue;
    }

    uint64_t byte_offset = bit_offset / 8;
    if (byte_offset > offset) {
      ir_fields.push_back(
          ir_.GetArrayType(ir_.GetInt8Type(), byte_offset - offset));
    }
    ir_fields.push_back(Convert(fd->GetType()));
    info.field_index[fd] = static_cast<unsigned>(ir_fields.size() - 1);
    // A flexible array member is [0 x T] and occupies no bytes.
    uint64_t field_size =
        fd->GetType()->IsCompleteType() ? ast_.GetTypeSize(fd->GetType()) : 0;
    offset = byte_offset + field_size;
  }
  if (layout.size > offset) {
    ir_fields.push_back(
        ir_.GetArrayType(ir_.GetInt8Type(), layout.size - offset));
  }

  info.type->SetBody(std::move(ir_fields), layout.size, layout.align,
                     ir_packed);
  return info;
}

}  // namespace bcc::codegen

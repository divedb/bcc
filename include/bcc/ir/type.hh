#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace bcc::ir {

class IRContext;

enum class TypeKind : uint8_t {
  kVoid,
  kInteger,   ///< iN, N in {1, 8, 16, 32, 64}
  kFloat,     ///< IEEE binary32
  kDouble,    ///< IEEE binary64
  kX86FP80,   ///< x87 extended precision (16-byte SysV storage)
  kPointer,   ///< opaque `ptr`; pointee types live in load/store/gep operands
  kArray,     ///< [N x T]
  kStruct,    ///< named %struct.X / %union.U with explicit padding fields
  kFunction,  ///< return + params (+ variadic)
};

/// \brief Base of the IR type hierarchy. Types are uniqued by the IRContext,
///        so type equality is pointer equality.
class Type {
 public:
  virtual ~Type() = default;

  Type(const Type&) = delete;
  Type& operator=(const Type&) = delete;

  TypeKind GetKind() const noexcept { return kind_; }

  bool IsVoid() const noexcept { return kind_ == TypeKind::kVoid; }
  bool IsInteger() const noexcept { return kind_ == TypeKind::kInteger; }
  bool IsFloat() const noexcept { return kind_ == TypeKind::kFloat; }
  bool IsDouble() const noexcept { return kind_ == TypeKind::kDouble; }
  bool IsX86FP80() const noexcept { return kind_ == TypeKind::kX86FP80; }
  unsigned GetFPBitWidth() const noexcept {
    if (IsFloat()) return 32;
    if (IsDouble()) return 64;
    return IsX86FP80() ? 80 : 0;
  }
  bool IsFloatingPoint() const noexcept { return GetFPBitWidth() != 0; }
  bool IsPointer() const noexcept { return kind_ == TypeKind::kPointer; }
  bool IsArray() const noexcept { return kind_ == TypeKind::kArray; }
  bool IsStruct() const noexcept { return kind_ == TypeKind::kStruct; }
  bool IsFunction() const noexcept { return kind_ == TypeKind::kFunction; }
  bool IsAggregate() const noexcept { return IsArray() || IsStruct(); }
  /// Types a load/store/ret/phi/call value may have.
  bool IsFirstClass() const noexcept { return !IsVoid() && !IsFunction(); }

  template <typename T>
  const T* As() const noexcept {
    return T::ClassOf(this) ? static_cast<const T*>(this) : nullptr;
  }

 protected:
  explicit Type(TypeKind kind) : kind_(kind) {}

 private:
  TypeKind kind_;
};

/// \brief iN. Only widths 1, 8, 16, 32 and 64 are created by the context.
class IntegerType final : public Type {
 public:
  explicit IntegerType(unsigned bits)
      : Type(TypeKind::kInteger), bits_(bits) {}

  unsigned GetBits() const noexcept { return bits_; }

  static bool ClassOf(const Type* t) noexcept { return t->IsInteger(); }

 private:
  unsigned bits_;
};

/// \brief [N x T].
class ArrayType final : public Type {
 public:
  ArrayType(const Type* element, uint64_t num_elements)
      : Type(TypeKind::kArray), element_(element),
        num_elements_(num_elements) {}

  const Type* GetElementType() const noexcept { return element_; }
  uint64_t GetNumElements() const noexcept { return num_elements_; }

  static bool ClassOf(const Type* t) noexcept { return t->IsArray(); }

 private:
  const Type* element_;
  uint64_t num_elements_;
};

/// \brief A named struct (%struct.X, %union.U). Fields include explicit
///        padding so LLVM's natural layout reproduces the AST RecordLayout;
///        total size/alignment are copied from the AST and stored here so no
///        layout logic exists in the IR.
class StructType final : public Type {
 public:
  StructType(std::string name, std::vector<const Type*> fields, uint64_t size,
             uint64_t align)
      : Type(TypeKind::kStruct), name_(std::move(name)),
        fields_(std::move(fields)), size_(size), align_(align) {}

  /// The printed name, without the leading '%' (e.g. "struct.S").
  const std::string& GetName() const noexcept { return name_; }
  const std::vector<const Type*>& GetFields() const noexcept {
    return fields_;
  }
  uint64_t GetSize() const noexcept { return size_; }
  uint64_t GetAlign() const noexcept { return align_; }

  /// \brief A packed struct (`<{...}>`): fields sit at consecutive byte
  ///        offsets, so explicit `[N x i8]` padding fields reproduce the
  ///        AST RecordLayout byte-exactly — required for GNU packed
  ///        records, whose members can sit below their natural alignment.
  bool IsPacked() const noexcept { return is_packed_; }

  /// Fills in the body of a struct created opaque (forward-declared record).
  void SetBody(std::vector<const Type*> fields, uint64_t size,
               uint64_t align, bool is_packed = false) {
    fields_ = std::move(fields);
    size_ = size;
    align_ = align;
    is_packed_ = is_packed;
    is_opaque_ = false;
  }
  bool IsOpaque() const noexcept { return is_opaque_; }
  void SetOpaque() noexcept { is_opaque_ = true; }

  static bool ClassOf(const Type* t) noexcept { return t->IsStruct(); }

 private:
  std::string name_;
  std::vector<const Type*> fields_;
  uint64_t size_;
  uint64_t align_;
  bool is_packed_ = false;
  bool is_opaque_ = false;
};

/// \brief ABI parameter/return attributes carried on function signatures
///        (LLVM's `signext`, `zeroext`, `byval(<ty>)`, `sret(<ty>)`). They
///        are properties of the *signature* — the x86-64 SysV calling
///        convention is fixed by the C declaration — so they live on the
///        FunctionType, which CallInst already carries: definitions,
///        declarations and every call site stay consistent by construction.
enum class ParamAttr : uint16_t {
  kNone = 0,
  kSignExt = 1 << 0,  ///< `signext`: value is/should be sign-extended to 32 bits
  kZeroExt = 1 << 1,  ///< `zeroext`: value is/should be zero-extended to 32 bits
  kByVal = 1 << 2,   ///< `byval(<ty>)`: hidden memcpy of the pointee at the call
  kSRet = 1 << 3,    ///< `sret(<ty>)`: hidden first parameter, the return slot
};

constexpr ParamAttr operator|(ParamAttr a, ParamAttr b) noexcept {
  return static_cast<ParamAttr>(static_cast<uint16_t>(a) |
                                static_cast<uint16_t>(b));
}
constexpr ParamAttr operator&(ParamAttr a, ParamAttr b) noexcept {
  return static_cast<ParamAttr>(static_cast<uint16_t>(a) &
                                static_cast<uint16_t>(b));
}
constexpr bool HasAttr(ParamAttr a, ParamAttr flag) noexcept {
  return (static_cast<uint16_t>(a) & static_cast<uint16_t>(flag)) != 0;
}

/// \brief Function type: return type, parameter list (+ variadic flag).
///
/// Parameters are `ParamInfo`: the ABI-lowered type plus attributes. A C
/// aggregate parameter may be *coerced* into one or two scalar parameters
/// (e.g. `struct {int,int}` becomes `i64`), so the IR parameter count can
/// exceed the C parameter count; an aggregate returned in memory adds a
/// hidden first `ptr sret(<ty>)` parameter (the C return becomes `void`).
class FunctionType final : public Type {
 public:
  struct ParamInfo {
    /// The lowered parameter type (scalar piece, `ptr` for byval/sret).
    const Type* type = nullptr;
    ParamAttr attrs = ParamAttr::kNone;
    /// The aggregate type a byval/sret pointer points at.
    const Type* pointee = nullptr;
    /// byval/sret copy alignment (0: not specified).
    uint64_t align = 0;
  };

  FunctionType(const Type* ret, std::vector<ParamInfo> params,
               bool is_variadic, ParamAttr ret_attrs = ParamAttr::kNone)
      : Type(TypeKind::kFunction),
        ret_(ret),
        ret_attrs_(ret_attrs),
        params_(std::move(params)),
        is_variadic_(is_variadic) {}

  const Type* GetReturnType() const noexcept { return ret_; }

  /// Return attributes (`signext`/`zeroext` on small-integer returns).
  ParamAttr GetReturnAttrs() const noexcept { return ret_attrs_; }

  /// The full parameter list (types + attributes), in signature order.
  const std::vector<ParamInfo>& GetParamInfos() const noexcept {
    return params_;
  }

  /// The number of (lowered) parameters.
  unsigned GetNumParams() const noexcept {
    return static_cast<unsigned>(params_.size());
  }

  bool IsVariadic() const noexcept { return is_variadic_; }

  static bool ClassOf(const Type* t) noexcept { return t->IsFunction(); }

 private:
  const Type* ret_;
  ParamAttr ret_attrs_;
  std::vector<ParamInfo> params_;
  bool is_variadic_;
};

}  // namespace bcc::ir

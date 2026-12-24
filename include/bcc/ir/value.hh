#pragma once

#include <cstdint>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "bcc/ir/opcode.hh"
#include "bcc/ir/type.hh"
#include "bcc/ir/use.hh"

namespace bcc::ir {

enum class ValueKind : uint8_t {
  kArgument,
  kBasicBlock,
  kInstruction,
  // Constants (contiguous range, see Value::IsConstant).
  kConstantInt,
  kConstantFP,
  kConstantNullPtr,
  kConstantUndef,
  kConstantAggregateZero,
  kConstantString,
  kConstantAggregate,
  kConstantExpr,
  kGlobalVariable,
  kFunction,
};

/// \brief Base of everything an instruction can reference. Values are
///        anonymous; \c name_ is only a printing hint (the printer's slot
///        tracker assigns %0, %1, ... and de-duplicates hints).
class Value {
 public:
  virtual ~Value() = default;

  Value(const Value&) = delete;
  Value& operator=(const Value&) = delete;

  ValueKind GetValueKind() const noexcept { return value_kind_; }
  const Type* GetType() const noexcept { return type_; }

  const std::string& GetName() const noexcept { return name_; }
  void SetName(std::string name) { name_ = std::move(name); }
  bool HasName() const noexcept { return !name_.empty(); }

  bool IsConstant() const noexcept {
    return value_kind_ >= ValueKind::kConstantInt;
  }

  template <typename T>
  const T* As() const noexcept {
    return T::ClassOf(this) ? static_cast<const T*>(this) : nullptr;
  }

  template <typename T>
  T* As() noexcept {
    return T::ClassOf(this) ? static_cast<T*>(this) : nullptr;
  }

  //===--------------------------------------------------------------------===//
  // Use lists (def-use edges, both directions).
  //===--------------------------------------------------------------------===//

  /// Whether no user references this value. O(1).
  bool UseEmpty() const noexcept { return use_list_ == nullptr; }

  /// Head of the intrusive use list (most recently linked first); iterate
  /// with Use::GetNext(). Read the user via Use::GetUser().
  const Use* UseBegin() const noexcept { return use_list_; }
  Use* UseBegin() noexcept { return use_list_; }

  /// Replace every reference to this value with \p to. The primitive every
  /// IR transformation is built from. No-op when \p to is this. Debug-
  /// asserts type compatibility (equal types, or both branch targets).
  /// Const because it mutates the use graph, not the value itself — so it
  /// applies to constants as well. Dependent ConstantExpr nodes are
  /// rebuilt and retired, invalidating pointers to those nodes.
  void ReplaceAllUsesWith(const Value* to) const;

  /// Number of uses; O(n) on the use list.
  unsigned GetNumUses() const noexcept {
    unsigned n = 0;
    for (const Use* u = use_list_; u != nullptr; u = u->GetNext()) ++n;
    return n;
  }
  bool HasOneUse() const noexcept {
    return use_list_ != nullptr && use_list_->GetNext() == nullptr;
  }

 protected:
  Value(ValueKind kind, const Type* type) : value_kind_(kind), type_(type) {}

 private:
  friend class Use;

  ValueKind value_kind_;
  const Type* type_;
  std::string name_;
  /// Operands are const Value* throughout this IR, so the use list is
  /// mutated through const values too — hence mutable (as in LLVM).
  mutable Use* use_list_ = nullptr;
};

/// A value that owns operand slots. Each slot links back to this user
/// and into the referenced value's use list.
class User : public Value {
 public:
  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kInstruction || v->IsConstant();
  }

  unsigned GetNumOperands() const noexcept {
    return static_cast<unsigned>(uses_.size());
  }
  const Use& GetOperandUse(unsigned i) const noexcept { return uses_[i]; }
  const Value* GetOperand(unsigned i) const noexcept { return uses_[i].Get(); }
  void SetOperand(unsigned i, const Value* v) { uses_[i].Set(v); }

  /// Unlink operands before teardown of cyclic graphs. Idempotent.
  void DropAllReferences() noexcept;

 protected:
  User(ValueKind kind, const Type* type) : Value(kind, type) {}
  void ReserveOperands(unsigned count) { uses_.reserve(count); }
  void AddOperand(const Value* v);
  void EraseOperands(unsigned start, unsigned count);

 private:
  std::vector<Use> uses_;
};

class Function;

/// \brief A formal parameter of a function definition.
class Argument final : public Value {
 public:
  Argument(const Type* type, Function* parent, unsigned index)
      : Value(ValueKind::kArgument, type), parent_(parent), index_(index) {}

  Function* GetParent() const noexcept { return parent_; }
  unsigned GetIndex() const noexcept { return index_; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kArgument;
  }

 private:
  Function* parent_;
  unsigned index_;
};

//===----------------------------------------------------------------------===//
// Constants. All constants are created and uniqued (where meaningful) by the
// IRContext, so simple-constant equality is pointer equality.
//===----------------------------------------------------------------------===//

class Constant : public User {
 public:
  static bool ClassOf(const Value* v) noexcept { return v->IsConstant(); }

 protected:
  Constant(ValueKind kind, const Type* type) : User(kind, type) {}
};

/// \brief An integer constant. The value is stored as the sign-extended
///        two's-complement bit pattern and printed as a signed decimal
///        (i1 prints as true/false), matching LLVM's writer.
class ConstantInt final : public Constant {
 public:
  ConstantInt(const IntegerType* type, uint64_t value)
      : Constant(ValueKind::kConstantInt, type), value_(value) {}

  /// Raw 64-bit pattern (low GetBits() bits are significant).
  uint64_t GetValue() const noexcept { return value_; }
  /// The value sign-extended from the type's width.
  int64_t GetSExtValue() const noexcept;
  bool IsZero() const noexcept { return GetSExtValue() == 0; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantInt;
  }

 private:
  uint64_t value_;
};

/// \brief A float/double constant, stored as double (float-typed constants
///        hold a value exactly representable in float).
class ConstantFP final : public Constant {
 public:
  ConstantFP(const Type* type, double value)
      : Constant(ValueKind::kConstantFP, type), value_(value) {}

  double GetValue() const noexcept { return value_; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantFP;
  }

 private:
  double value_;
};

/// \brief The `null` pointer constant.
class ConstantNullPtr final : public Constant {
 public:
  explicit ConstantNullPtr(const Type* ptr_type)
      : Constant(ValueKind::kConstantNullPtr, ptr_type) {}

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantNullPtr;
  }
};

/// \brief `undef` of any first-class type.
class ConstantUndef final : public Constant {
 public:
  explicit ConstantUndef(const Type* type)
      : Constant(ValueKind::kConstantUndef, type) {}

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantUndef;
  }
};

/// \brief `zeroinitializer` for an aggregate type.
class ConstantAggregateZero final : public Constant {
 public:
  explicit ConstantAggregateZero(const Type* type)
      : Constant(ValueKind::kConstantAggregateZero, type) {}

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantAggregateZero;
  }
};

/// \brief A byte-array constant printed as c"..."; the bytes include any
///        trailing NUL. Type is [bytes.size() x i8].
class ConstantString final : public Constant {
 public:
  ConstantString(const ArrayType* type, std::string bytes)
      : Constant(ValueKind::kConstantString, type), bytes_(std::move(bytes)) {}

  const std::string& GetBytes() const noexcept { return bytes_; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantString;
  }

 private:
  std::string bytes_;
};

/// \brief A constant array or struct with explicit element list (one per IR
///        field/element, padding included for structs).
class ConstantAggregate final : public Constant {
 public:
  ConstantAggregate(const Type* type, std::vector<const Constant*> elements)
      : Constant(ValueKind::kConstantAggregate, type) {
    ReserveOperands(elements.size());
    for (const auto* element : elements) AddOperand(element);
  }

  // Explicit aggregates are not interned. Read the current operands so
  // replacements are visible without a second copy of the element list.
  auto GetElements() const noexcept {
    return std::views::iota(0u, GetNumOperands()) |
           std::views::transform([this](unsigned i) {
             return GetOperand(i)->As<Constant>();
           });
  }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantAggregate;
  }
};

/// A context-uniqued operation on constants, independent of any basic block.
/// Operand 0 is the cast input or GEP base. GEP indices follow in order.
class ConstantExpr final : public Constant {
 public:
  Opcode GetOpcode() const noexcept { return opcode_; }
  /// GEP source element type (opaque pointers do not encode it).
  const Type* GetSourceType() const noexcept { return source_type_; }
  const Constant* GetOperand(unsigned i) const noexcept {
    return static_cast<const Constant*>(User::GetOperand(i));
  }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kConstantExpr;
  }

 private:
  friend class IRContext;
  friend class Value;
  ConstantExpr(IRContext& ctx, Opcode opcode, const Type* result,
               const Type* source, const std::vector<const Constant*>& operands)
      : Constant(ValueKind::kConstantExpr, result),
        ctx_(ctx), opcode_(opcode), source_type_(source) {
    ReserveOperands(operands.size());
    for (const auto* operand : operands) AddOperand(operand);
  }

  IRContext& ctx_;
  Opcode opcode_;
  const Type* source_type_;
};

enum class Linkage : uint8_t {
  kExternal,  ///< default: visible to the linker
  kInternal,  ///< `static` at file scope, static locals
  kPrivate,   ///< string literals and other unnamed module-local data
};

/// \brief A named module-level entity; as a Value it is the entity's
///        *address*, so its type is `ptr`.
class GlobalValue : public Constant {
 public:
  Linkage GetLinkage() const noexcept { return linkage_; }
  void SetLinkage(Linkage linkage) noexcept { linkage_ = linkage; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kGlobalVariable ||
           v->GetValueKind() == ValueKind::kFunction;
  }

 protected:
  GlobalValue(ValueKind kind, const Type* ptr_type, std::string name,
              Linkage linkage)
      : Constant(kind, ptr_type), linkage_(linkage) {
    SetName(std::move(name));
  }

 private:
  Linkage linkage_;
};

/// \brief A module-level variable. A null initializer means this is only a
///        declaration (`external global`).
class GlobalVariable final : public GlobalValue {
 public:
  GlobalVariable(const Type* ptr_type, std::string name, const Type* value_type,
                 const Constant* initializer, Linkage linkage, bool is_const,
                 uint64_t align)
      : GlobalValue(ValueKind::kGlobalVariable, ptr_type, std::move(name),
                    linkage),
        value_type_(value_type),
        is_const_(is_const),
        align_(align) {
    SetInitializer(initializer);
  }

  const Type* GetValueType() const noexcept { return value_type_; }
  const Constant* GetInitializer() const noexcept {
    return IsDeclaration() ? nullptr : GetOperand(0)->As<Constant>();
  }
  /// Adopt the definition's storage type without invalidating existing
  /// references to this global (all such references have opaque ptr type).
  void ReplaceInitializer(const Constant& init) {
    value_type_ = init.GetType();
    SetInitializer(&init);
  }
  void SetInitializer(const Constant* init) {
    if (IsDeclaration()) {
      if (init) AddOperand(init);
    } else if (init) {
      SetOperand(0, init);
    } else {
      EraseOperands(0, 1);
    }
  }
  bool IsDeclaration() const noexcept { return GetNumOperands() == 0; }
  bool IsConst() const noexcept { return is_const_; }
  uint64_t GetAlign() const noexcept { return align_; }

  /// String literals print as `private unnamed_addr constant`.
  bool IsUnnamedAddr() const noexcept { return is_unnamed_addr_; }
  void SetUnnamedAddr(bool v) noexcept { is_unnamed_addr_ = v; }

  static bool ClassOf(const Value* v) noexcept {
    return v->GetValueKind() == ValueKind::kGlobalVariable;
  }

 private:
  const Type* value_type_;
  bool is_const_;
  bool is_unnamed_addr_ = false;
  uint64_t align_;
};

}  // namespace bcc::ir

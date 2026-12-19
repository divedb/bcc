# IR 变更基础（IR Mutation Foundation：Use 链表、RAUW、增删改与 CFG 工具）

> 让 bcc IR 从“只能构造”变成“可以被变换”：双向 def–use、替换全部使用（RAUW）、删除/替换/
> 前插指令、删除块、迭代前驱后继。这是**所有** pass 的第一块基石。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略），属于 `bcc_ir` 层 |
> | LLVM 参照 | `llvm/include/llvm/IR/Use.h`、`llvm/include/llvm/IR/Value.h`、`llvm/include/llvm/IR/User.h`、`llvm/include/llvm/IR/Instruction.h`、`llvm/include/llvm/IR/BasicBlock.h`、`llvm/include/llvm/IR/CFG.h`、`llvm/include/llvm/IR/SymbolTableListTraits.h`、`llvm/lib/IR/Value.cpp`、`llvm/lib/IR/User.cpp`、`llvm/lib/IR/Use.cpp`、`llvm/lib/IR/BasicBlock.cpp` |
> | 依赖 | 无 |
> | 被依赖 | `ir-verifier.md`、`pass-manager.md`、全部分析、全部 pass |
> | 优先级 | P0 |
> | 实现状态 | 未实现（仓库当前无 use 链表，见 `optimizer-architecture.md` §3.2 F1–F7） |

---

## 1. 用途与原理（Overview）

### 1.1 目标

| 能力 | 没有它会怎样 | LLVM 对应 |
|---|---|---|
| 枚举一个值的使用者 | 无法判断“结果有没有人用”、无法改写使用处 | `Value::uses()`、`users()`、`use_empty()`、`hasOneUse()`、`hasNUsesOrMore()` |
| 替换全部使用（RAUW） | 每个化简都要手写“找到使用者并改操作数” | `Value::replaceAllUsesWith`（`Value.cpp:553`，核心 `doRAUW` `:518`） |
| 解除操作数引用 | 删除指令/块时留下悬空指针 | `User::dropAllReferences()` |
| 删除/替换/前插指令 | 无法删除死指令、无法在任意位置插入 phi | `Instruction::eraseFromParent()`、`moveBefore()`、`BasicBlock::getInstList()` |
| 删除 phi 入口 / switch case | 改 CFG 后 phi 与前驱不一致 | `PHINode::removeIncomingValue()`、`SwitchInst::removeCase()` |
| 删除/重排块 | SimplifyCFG、Unswitch 无从实现 | `BasicBlock::eraseFromParent()`、`removePredecessor()`、`Function::getBasicBlockList()` |
| 前驱/后继遍历 | 所有 CFG 分析的输入 | `llvm/include/llvm/IR/CFG.h`：`succ_begin/end`、`pred_begin/end` |

### 1.2 基本原理：侵入式 use 链表

每个**操作数槽位**是一个 `Use` 节点，同时属于两条链：

1. 所在指令的操作数数组（下标 = 操作数序号）；
2. 被使用值的 use 链表（`Value::use_list_` 为头，双向）。

于是 `值 → 全部使用` 与 `使用 → 值/使用者/序号` 双向可达，且两者只能经 `Use::Set()` 这一个
入口修改——不存在让两条链失同步的旁路。LLVM 把 `Use[]` 与 `User` 分配在同一块内存
（`User::operator new`），可增长的指令（PHI、Switch）使用“hung-off uses”
（`llvm/lib/IR/User.cpp:54,71`：`allocHungoffUses`/`growHungoffUses`），扩容时逐个把旧 `Use`
搬移并重新挂链。

### 1.3 触发条件与限制

- 本层不改变任何 `-O0` 输出：纯内部数据结构变更（`IRPrinter` 只读 `GetOperand`）。
- `Value` 多出 1 个指针、每个操作数多出 3 个指针的字节开销（`prev/next/user+index`）。
  实测口径见 §7.4。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 `Use`（`llvm/include/llvm/IR/Use.h:82-83`）

```
Value *Val; PointerIntPair<Use *, 2, PrevPtrTag> Prev; Use *Next; User *U;
```

- `Prev` 低位编码链表头/尾哨兵标记；`U` 指向拥有者。
- `Use::set(Value*)`（内联）：先 `removeList()`（若旧值的链被清空且是 hung-off，则
  `Use::zap`，`llvm/lib/IR/Use.cpp:40`），再写入 `Val`，再 `add()`/`addList()` 挂到新值链上。

### 2.2 `Value`（`llvm/include/llvm/IR/Value.h:346-439`）

| API | 语义 |
|---|---|
| `use_empty()` / `materialized_use_empty()` | 后者不计算元数据使用（`UseList == nullptr`） |
| `use_begin()` / `uses()` / `users()` | 遍历 use / 遍历拥有者（`Use::getUser()`） |
| `hasOneUse()` / `hasNUsesOrMore(N)`（`Value.cpp:155`） | 常量/线性判断 |
| `replaceAllUsesWith(New)` | `doRAUW`（`Value.cpp:518`）：`while (!materialized_use_empty()) { Use &U = *UseList; …; U.set(New); }`；**若 `this` 是 `BasicBlock`，再调用 `replaceSuccessorsPhiUsesWith` 把所有后继块 phi 中作为入口块出现的 `this` 改成 `New`** |

### 2.3 `User` 与指令生命周期

- `User::dropAllReferences()`：对所有操作数 `Use::set(nullptr)` 等价效果——把本指令从各被使用值的
  use 链上摘除。
- `Instruction::eraseFromParent()`：从父块指令链表摘除并析构；断言 `use_empty()`。
- `BasicBlock::eraseFromParent()` / `deleteBody()` / `removePredecessor(BasicBlock *Pred, bool KeepOneInputPHIs)`
  （`llvm/lib/IR/BasicBlock.cpp`）：`removePredecessor` 把每个 phi 中来自 `Pred` 的入口删除，
  剩一个入口的 phi 被替换为其唯一值——这是所有 CFG 变换收尾的标准动作。
- `SymbolTableListTraits`（`llvm/include/llvm/IR/SymbolTableListTraits.h`）：指令链表增删时
  维护父指针与名字符号表；从链表删除节点时**自动** `dropAllReferences`。

### 2.4 CFG 遍历（`llvm/include/llvm/IR/CFG.h`）

- 后继：`succ_begin/succ_end` 按 terminator 类型给出 0/1/2/N 个后继。
- 前驱：`pred_begin/pred_end` 遍历块值的 use 链，过滤掉 `PHINode` 作为使用者的条目——
  因此前驱枚举是 O(该块的使用数)，不需要单独存储前驱表。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状（已核实）

| 现状 | 位置 |
|---|---|
| `Value`：`value_kind_/type_/name_`，无 use 信息 | `include/bcc/ir/value.hh:31-66` |
| `Instruction::operands_` 是 `std::vector<const Value*>`；`AddOperand`/`SetOperand` 为 protected | `include/bcc/ir/instruction.hh:108-114` |
| 操作数一律以 `const Value*` 存储；常量由 `IRContext` 返回 `const Constant*` | `instruction.hh:78-81`、`ir_context.hh:64-81` |
| `PhiNode::AddIncoming`（`instruction.cc:118-121`）与 `SwitchInst::AddCase`（`:99-102`）是仅有的两个“追加操作数”点 | 同左 |
| `BasicBlock::Append/Insert(index)`、`Function::AppendBlock`；无删除 | `basic_block.hh:25-40`、`function.hh:40-45` |
| `BasicBlock` 是 `Value`，作为 `br`/`switch`/`phi` 的操作数 | `instruction.cc:76-127` |

### 3.2 设计取舍

| 决定 | 选择 | 理由 |
|---|---|---|
| 操作数存储 | `std::vector<Use>`，`Use` 的移动构造/移动赋值**自动重挂链** | 与 LLVM “hung-off uses”同构但复用 STL 容器；定长指令在构造时 `reserve(n)` 之后永不扩容，零额外成本；只有 phi/switch 追加时触发一次 O(n) 重挂链（`Use::Set` 均摊） |
| 常量正确性 | 操作数仍存 `const Value*`；`Value::use_list_` 声明为 `mutable`，`uses()`/`UseEmpty()` 为 `const` 成员 | 常量对象是 `const`，但其 use 链必须可被增删；读路径签名全部不变，`ir_printer.cc` 与 `src/codegen/*.cc` 不需要改动 |
| RAUW 的参数 | `void ReplaceAllUsesWith(const Value* to)`（非 const 成员） | 被替换者只能是可变 IR（指令、参数、块）；替换目标可以是常量 |
| 块的 RAUW | 直接复用值 RAUW | 块是 `Value`，phi 的入口块也是操作数，无需 LLVM 的 `replaceSuccessorsPhiUsesWith` 二次遍历 |
| 前驱枚举 | 与 LLVM 相同：遍历块值的 use 链、排除 phi 使用者 | 不维护单独的前驱表 |
| 指令创建 | 保留 `IRBuilder` 作为唯一工厂；新增 `SetInsertPoint(bb, index)` | pass 可以在任意位置插入；避免到处手写 `make_unique` |
| 删除语义 | `EraseXxx` 断言无使用；`RemoveXxx` 返回 `unique_ptr` 由调用方接管 | 与 LLVM `eraseFromParent`/`removeFromParent` 一致，强制作者先 RAUW 或 `DropAllReferences` |

### 3.3 关键不变量

1. 每个操作数槽位恰好一个 `Use`；它只在 `Use::Set`、`Use` 移动、`Instruction` 析构时改变链归属。
2. `Value` 析构时 `use_list_` 必须为空（debug 断言）。
3. `Instruction` 只能属于一个 `BasicBlock`，`BasicBlock` 只能属于一个 `Function`；换父节点必须经
   `Remove…` + `Insert…`。
4. 删除块前：该块值 `UseEmpty()`（没有 terminator 指向它，没有 phi 把它作为入口块）。
5. 删除指令前：`UseEmpty()`。
6. 终结指令只能是块内最后一条；`EraseInstruction` 对终结指令断言“调用者随后会替换它或删除整块”。

### 3.4 关键伪代码

```cpp
void Use::Set(const Value* v) {
  if (val_ == v) return;
  RemoveFromList();                     // 摘除旧值链
  val_ = v;
  AddToList();                          // 挂到 v->use_list_ 头部
}

void Use::RemoveFromList() {
  if (!val_) return;
  if (prev_) prev_->next_ = next_; else val_->use_list_ = next_;
  if (next_) next_->prev_ = prev_;
  val_ = nullptr;
}

// vector 扩容时被调用：new 节点接管 old 节点在链上的位置
Use::Use(Use&& o) noexcept
    : val_(o.val_), user_(o.user_), index_(o.index_),
      prev_(o.prev_), next_(o.next_) {
  if (val_) {
    if (prev_) prev_->next_ = this; else val_->use_list_ = this;
    if (next_) next_->prev_ = this;
    o.val_ = nullptr; o.prev_ = o.next_ = nullptr;
  }
}

void Value::ReplaceAllUsesWith(const Value* to) {
  if (to == this) return;
  while (Use* u = use_list_) u->Set(to);      // Set 会把 u 从本链摘除
}
```

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/ir/use.hh`（新增）

```cpp
#pragma once
#include <cassert>

namespace bcc::ir {

class Value;
class Instruction;

/// One operand slot. Belongs to an instruction's operand array and, at the
/// same time, to the use list of the value it holds (llvm::Use).
class Use final {
 public:
  Use(Instruction* user, unsigned index) : user_(user), index_(index) {}

  const Value* Get() const noexcept { return val_; }
  /// The only way to change an operand.
  void Set(const Value* v);

  Instruction* GetUser() const noexcept { return user_; }
  unsigned GetOperandIndex() const noexcept { return index_; }
  /// Next use of the same value (for Value::uses()).
  const Use* GetNextUse() const noexcept { return next_; }

  Use(Use&&) noexcept;             // relocates the list node
  Use& operator=(Use&&) noexcept;
  Use(const Use&) = delete;
  Use& operator=(const Use&) = delete;
  ~Use();                          // unlinks

 private:
  friend class Value;
  void RemoveFromList();
  void AddToList();

  const Value* val_ = nullptr;
  Instruction* user_;
  unsigned index_;
  Use* prev_ = nullptr;            // null for the list head
  Use* next_ = nullptr;
};

/// Iterates the uses of one value.
class UseIterator {
 public:
  explicit UseIterator(const Use* u) : use_(u) {}
  const Use& operator*() const { return *use_; }
  UseIterator& operator++() { use_ = use_->GetNextUse(); return *this; }
  bool operator!=(const UseIterator& o) const { return use_ != o.use_; }
  bool operator==(const UseIterator& o) const { return use_ == o.use_; }
 private:
  const Use* use_;
};

struct UseRange {
  const Use* begin_;
  const Use* end_ = nullptr;
  UseIterator begin() const { return UseIterator(begin_); }
  UseIterator end() const { return UseIterator(end_); }
};

}  // namespace bcc::ir
```

### 4.2 `include/bcc/ir/value.hh`（修改 `Value`）

```cpp
class Value {
 public:
  // …现有成员不变…

  /// Whether anything uses this value (llvm::Value::use_empty).
  bool UseEmpty() const noexcept { return use_list_ == nullptr; }
  /// All uses, most recent first (llvm::Value::uses()).
  UseRange uses() const noexcept { return UseRange{use_list_}; }
  /// Number of uses; O(n) — prefer HasNUsesOrMore() when possible.
  unsigned GetNumUses() const;
  bool HasOneUse() const;
  bool HasNUsesOrMore(unsigned n) const;
  /// Replace every use of `this` with `to`. `this` must be non-constant IR.
  /// Works for BasicBlock values too (phi incoming blocks are operands).
  void ReplaceAllUsesWith(const Value* to);

 protected:
  void AddUse(Use* u);      // list head insertion
  void RemoveUse(Use* u);

 private:
  mutable Use* use_list_ = nullptr;   // mutable: const constants track uses
};
```

### 4.3 `include/bcc/ir/instruction.hh`（修改）

```cpp
class Instruction : public Value {
 public:
  // 读路径：签名不变。
  const Value* GetOperand(unsigned i) const noexcept { return uses_[i].Get(); }
  unsigned GetNumOperands() const noexcept { return (unsigned)uses_.size(); }
  const Use& GetUse(unsigned i) const { return uses_[i]; }

  /// 写路径：把原来 protected 的 SetOperand 公开，并新增 DropAllReferences。
  void SetOperand(unsigned i, const Value* v) { uses_[i].Set(v); }
  /// Unlink this instruction from every operand's use list
  /// (llvm::User::dropAllReferences). Call before erasing a block body.
  void DropAllReferences();
  /// Remove from the parent block and destroy. Asserts UseEmpty().
  void EraseFromParent();

 protected:
  Instruction(Opcode opcode, const Type* type, unsigned num_operands,
              const Value* const* operands);   // reserve(num_operands) + 填 Use
  void AddOperand(const Value* v);             // 仅 PhiNode/SwitchInst 使用；触发重挂链

 private:
  std::vector<Use> uses_;                      // 下标 == 操作数序号
};
```

`PhiNode`/`SwitchInst` 新增：

```cpp
class PhiNode final : public Instruction {
 public:
  // …AddIncoming / GetNumIncoming / GetIncomingValue 不变…
  BasicBlock* GetIncomingBlock(unsigned i);              // 非 const 版本
  unsigned GetIncomingIndexForBlock(const BasicBlock* bb) const;  // npos if absent
  void SetIncomingValue(unsigned i, const Value* v);
  void SetIncomingBlock(unsigned i, BasicBlock* bb);
  /// 下标 i 之后的所有入口序号减 1 (llvm::PHINode::removeIncomingValue)。
  const Value* RemoveIncomingValue(unsigned i, bool if_debug_assert_not_used = true);
  unsigned RemoveIncomingValue(const BasicBlock* bb);      // returns new count
};

class SwitchInst final : public Instruction {
 public:
  // …AddCase / GetCaseValue / GetCaseDest 不变…
  BasicBlock* GetDefaultDest();
  BasicBlock* GetCaseDest(unsigned i);
  unsigned FindCaseValue(const ConstantInt* v) const;   // npos if absent
  void RemoveCase(unsigned i);                           // llvm::SwitchInst::removeCase
  void SetOperand…(内部)
};
```

### 4.4 `include/bcc/ir/basic_block.hh`、`function.hh`、`module.hh`（修改）

```cpp
class BasicBlock final : public Value {
 public:
  // …Append / Insert(index) / GetInstructions 不变…
  Instruction* GetTerminator() noexcept { … }           // 非 const 版本
  ptrdiff_t GetIndex(const Instruction* i) const;        // std::find

  /// 在 `pos` 之前/之后插入（pos 可以是 end()，用 nullptr 表示块尾）。
  Instruction* InsertBefore(Instruction* pos, std::unique_ptr<Instruction> inst);
  Instruction* InsertAfter(Instruction* pos, std::unique_ptr<Instruction> inst);
  /// 插到第一条非 phi 指令之前。
  PhiNode* PrependPhi(std::unique_ptr<PhiNode> phi);

  void EraseInstruction(Instruction* inst);              // 断言 UseEmpty
  std::unique_ptr<Instruction> RemoveInstruction(Instruction* inst);
  /// RAUW(inst, nu) + EraseInstruction(inst)。
  void ReplaceInstruction(Instruction* inst, std::unique_ptr<Instruction> nu);
  void DropAllReferences();                              // 全部指令解引用（删块前调用）
};

class Function final : public GlobalValue {
 public:
  // …AppendBlock / GetBlocks / GetEntryBlock 不变…
  void InsertBlockAfter(BasicBlock* pos, std::unique_ptr<BasicBlock> bb);
  std::unique_ptr<BasicBlock> RemoveBlock(BasicBlock* bb);   // 断言 bb->UseEmpty()
  void EraseBlock(BasicBlock* bb);                            // DropAllReferences + RemoveBlock
};

class Module {
 public:
  // …CreateGlobal / CreateFunction / GetFunction / GetGlobal 不变…
  void EraseFunction(Function* f);        // 断言 f->UseEmpty()
  void EraseGlobal(GlobalVariable* g);    // 断言 g->UseEmpty()
};
```

### 4.5 `include/bcc/ir/cfg.hh`（新增，头文件内联）

```cpp
namespace bcc::ir {

/// Terminator 的后继，按操作数顺序（llvm/include/llvm/IR/CFG.h: succ_begin/end）。
std::vector<BasicBlock*> Successors(const BasicBlock* bb);    // 无终结指令 → {}
/// 前驱：遍历 bb 作为值的 use 链，排除 phi 使用者。
std::vector<BasicBlock*> Predecessors(const BasicBlock* bb);
/// 一次性建表，供需要反复查询的 pass 使用。
std::map<BasicBlock*, std::vector<BasicBlock*>> BuildPredecessorMap(const Function& f);
/// 从入口块 DFS 得到的逆后序（不修改 IR）。
std::vector<BasicBlock*> ReversePostorder(const Function& f);
/// 从入口可达的块集合（未出现在结果里的块是不可达块）。
std::set<BasicBlock*> ReachableBlocks(const Function& f);
/// 把 bb 的全部前驱边改指向 `to`，并修正 phi；返回是否有改动。
///   (llvm::ReplaceInstWithInst + phi 修正的常见组合，见 simplify-cfg 文档)
bool RedirectPredecessors(BasicBlock* from, BasicBlock* to);
/// 删除前驱边 pred → bb，并从 bb 的每个 phi 中删除来自 pred 的入口
/// (llvm::BasicBlock::removePredecessor)。
void RemovePredecessor(BasicBlock* bb, BasicBlock* pred);
}  // namespace bcc::ir
```

### 4.6 `include/bcc/ir/ir_builder.hh`（修改）

```cpp
class IRBuilder {
 public:
  explicit IRBuilder(IRContext& ctx, bool fold_constants = false);
  /// 在 `bb` 的第 `index` 条指令之前插入；index == bb->Size() 表示追加。
  void SetInsertPoint(BasicBlock* bb, size_t index);
  /// 新建一个未附着到块的指令，调用方负责 InsertBefore/PrependPhi。
  std::unique_ptr<PhiNode> CreateDetachedPhi(const Type* type, std::string name = "");
  // Create* 的现有返回类型与行为不变；fold_constants 为 true 时的行为
  // 见 constant-folding.md §4。
};
```

### 4.7 所有权与调用关系

```
Module ──owns──► IRContext（类型、常量：常量的 use 链随指令增删而变）
       ──owns──► Function ──owns──► BasicBlock ──owns──► Instruction ──owns──► Use[]（vector 内元素）
Instruction* / BasicBlock*：非拥有，由 unique_ptr 间接持有；删除必须经 Erase/Remove API。
const Value*：操作数的统一读类型；可能是常量（不可 RAUW）或可变 IR。
```

调用方向：`pass → BasicBlock::ReplaceInstruction → Value::ReplaceAllUsesWith → Use::Set`；
`pass → Function::EraseBlock → BasicBlock::DropAllReferences → Instruction::DropAllReferences → Use::RemoveFromList`。

### 4.8 使用示例

```cpp
// 把 %add 替换成常量 3，并删除 %add
ir::ConstantInt* three = ctx.GetInt32(3);
add->ReplaceAllUsesWith(three);
add->GetParent()->EraseInstruction(add);          // 断言通过：UseEmpty()

// 新建 phi 放到块顶
auto phi = std::make_unique<ir::PhiNode>(ctx.GetInt32Type());
phi->AddIncoming(zero, entry_bb);
loop_header->PrependPhi(std::move(phi));

// 把所有跳到 old_bb 的边改到 new_bb（phi 的入口块随之更新）
old_bb->ReplaceAllUsesWith(new_bb);               // BasicBlock 是 Value
```

```cpp
// 迭代某个值的使用者
for (const ir::Use& u : load->uses()) {
  ir::Instruction* user = u.GetUser();
  if (user->GetOpcode() == ir::Opcode::kStore &&
      user->GetOperand(1) == load) { /* store 的地址是该 load 的结果 */ }
}
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/ir/use.hh` | 新增 | `Use`、`UseIterator`、`UseRange` |
| `include/bcc/ir/value.hh` | 修改：`Value` 增加 `use_list_` 与查询/替换 API；`~Value` 断言链空 | 双向 def–use |
| `include/bcc/ir/instruction.hh` | 修改：`operands_` → `uses_`；构造函数接收操作数数组并 `reserve`；公开 `SetOperand`/`DropAllReferences`/`EraseFromParent`；`PhiNode`/`SwitchInst` 增删入口 API | 增删改原语 |
| `include/bcc/ir/basic_block.hh` | 修改：增删改 API、`DropAllReferences`、非 const `GetTerminator` | 同上 |
| `include/bcc/ir/function.hh`、`module.hh` | 修改：块/函数/全局的删除与插入 | 同上 |
| `include/bcc/ir/cfg.hh` | 新增 | 前驱/后继/RPO/可达性 |
| `include/bcc/ir/ir_builder.hh` | 修改：`SetInsertPoint(bb, index)`、`CreateDetachedPhi`、折叠开关 | pass 需要任意位置插入 |
| `src/ir/instruction.cc` | 修改：构造/析构维护 use 链；`AddIncoming`/`AddCase` 的重挂链 | 实现 |
| `src/ir/value.cc` | 修改：`ReplaceAllUsesWith`、`GetNumUses` 等 | 实现 |
| `src/ir/cfg.cc` | 新增（或全部内联在 `cfg.hh`） | 实现 |
| `src/CMakeLists.txt` | `bcc_ir` 加入 `ir/cfg.cc`（若非内联） | 构建 |
| `tests/unittest/ir/use_list_test.cc`、`cfg_test.cc`、`ir_mutation_test.cc` | 新增 | §7 |
| `tests/CMakeLists.txt` | 新增 `bcc_ir_test` target（只链接 `bcc_ir`） | 接入测试 |

**不需要改**：`src/ir/ir_printer.cc`（只读 `GetOperand`）、`src/codegen/*.cc`（只经 `IRBuilder`
构造与 `AddIncoming`/`AddCase`）。

集成方式：本层是纯 `bcc_ir` 内部变更，无 pass 注册、无 CMake 依赖变化。

---

## 6. 命令行选项（Command-Line Options）

本层没有命令行选项，也不是一个 pass。LLVM 中与之相关的可观测手段：

```sh
# 观察 use 链是否一致：LLVM 在断言构建中对 RAUW/删除做 use_empty 断言。
opt -debug-only=ir  …            # 极少量 IR 层调试输出（仅断言构建）
```

bcc 对应：Debug 构建（`CMAKE_BUILD_TYPE=Debug`，即 `assert()` 生效）下，§3.3 的不变量 2/4/5
全部以断言形式存在；`-verify-each`（`ir-verifier.md`）在每个 pass 之后检查跨函数的悬空引用。

---

## 7. 测试与验证方案（Testing & Verification）

全部为 `tests/unittest/ir/*.cc`，只依赖 `bcc_ir`，用 `IRBuilder` 现场搭 IR。

### 7.1 单元测试矩阵

| # | 场景 | 构造 | 预期 |
|---|---|---|---|
| 1 | 构造后 use 链 | `CreateLoad` 引用 `%a.addr` | `alloca->UseEmpty() == false`、`HasOneUse()` |
| 2 | `Set` 改操作数 | `store->SetOperand(0, other)` | 旧值 `UseEmpty()`，新值 `HasOneUse()`，`GetOperand(0) == other` |
| 3 | RAUW 指令→常量 | `%add` 被 `store` 和 `ret` 使用 | 两个使用者操作数变为常量；`add->UseEmpty()` |
| 4 | RAUW 块 | `br`、`switch` case、phi 入口块都指向 `old` | 三处全部变成 `new`；`old->UseEmpty()` |
| 5 | RAUW 自身 | `x->ReplaceAllUsesWith(x)` | 无变化、不死循环 |
| 6 | phi 扩容不丢链 | `AddIncoming` 超过 `reserve` 次数 | 每个入口值/块的 `GetNumUses()` 等于实际引用数 |
| 7 | `EraseInstruction` 断言 | 有使用时删除 | Debug 构建断言失败（用 `EXPECT_DEATH`） |
| 8 | `DropAllReferences` 后删除块 | 块内指令引用别处的值 | 删除后别处的值 `UseEmpty()` |
| 9 | `PrependPhi` | 块里已有 `add` 与 `phi` | 新 phi 位于所有非 phi 之前、原有 phi 之后 |
| 10 | `RemoveIncomingValue` | 3 入口 phi 删中间一个 | 剩 2 个，顺序保持，被删值/块各少一个 use |
| 11 | `SwitchInst::RemoveCase` | 3 case 删第 1 个 | case 数 2，`GetCaseValue(0)` 为原第 2 个 |
| 12 | 前驱枚举 | 菱形 CFG + phi | 每个块的前驱集合与手工计算一致，phi 使用者不计入 |
| 13 | RPO | 含回边的循环 | 回边源排在头之后；不可达块不在结果里 |
| 14 | `EraseFunction` | 模块内函数互相调用 | 删除被调用者后调用点必须先 RAUW/删除，否则断言 |

### 7.2 测试代码示例

```cpp
TEST(UseList, ReplaceAllUsesWithBlockRedirectsPhiIncoming) {
  ir::IRContext ctx;
  auto f = std::make_unique<ir::Function>(ctx.GetPointerType(), "f",
                                          ctx.GetFunctionType(ctx.GetVoidType(), {}, false),
                                          ir::Linkage::kExternal);
  // entry -> old -> join;  mid -> join;  join: phi [0, %old]
  ir::BasicBlock* entry = f->AppendBlock(std::make_unique<ir::BasicBlock>("entry"));
  ir::BasicBlock* mid   = f->AppendBlock(std::make_unique<ir::BasicBlock>("mid"));
  ir::BasicBlock* old   = f->AppendBlock(std::make_unique<ir::BasicBlock>("old"));
  ir::BasicBlock* join  = f->AppendBlock(std::make_unique<ir::BasicBlock>("join"));
  ir::IRBuilder b(ctx);
  b.SetInsertPoint(entry);  b.CreateBr(old);
  b.SetInsertPoint(mid);    b.CreateBr(join);
  b.SetInsertPoint(old);    b.CreateBr(join);
  b.SetInsertPoint(join);
  auto* phi = b.CreatePhi(ctx.GetInt32Type());
  phi->AddIncoming(ctx.GetInt32(0), old);
  b.CreateRet(phi);

  old->ReplaceAllUsesWith(mid);       // br 的目标与 phi 的入口块同时改写
  EXPECT_EQ(entry->GetTerminator()->GetOperand(0), mid);
  EXPECT_EQ(phi->GetIncomingBlock(0), mid);
  EXPECT_EQ(mid->GetNumUses(), 2u);
  EXPECT_TRUE(old->UseEmpty());
  f->EraseBlock(old);                 // 此后才能删除
}
```

### 7.3 回归与差分

- 现有 636 个单元测试必须全绿；`cc_dump -emit-ir` 在 `tests/unittest/frontend/codegen_test.cc`
  全部样例与 `input/sqlite` 可编译子集上的输出**字节级不变**（本层不改语义，也不做折叠）。
- Debug 构建下运行全部测试，保证断言路径被覆盖；CI 增加 ASan/UBSan 配置（见
  `testing-and-verification.md` §5）。

### 7.4 性能验证

| 指标 | 方法 | 目标 |
|---|---|---|
| `-O0` 编译耗时 | `time cc_dump -emit-ir input/sqlite/sqlite3.c`（待前端支持，先用现有最大单文件） | 增幅 < 3% |
| 内存 | `/usr/bin/time -v` MaxRSS | 增幅 < 25%（每操作数 +3 指针） |
| 打印输出 | 上述字节级 diff | 无差异 |

---

## 8. 可观测性设计（Observability）

- 断言消息带值的名字提示与指令 opcode（例：`"erasing %add (add) with 2 uses"`），便于定位
  是哪个 pass 违反了删除规则。
- `ir-verifier.md` 的校验项 6（“每个被使用的值定义在本模块内且所属函数一致”）是本层
  正确性的运行期观测点：`-verify-each` 把悬空引用定位到产生它的 pass。
- 统计（`bcc_opt` 层的 `STATISTIC`，本层只暴露计数）：`NumRAUW`、`NumErasedInstructions`，
  由 `-stats` 输出，用于估算各 pass 的改写强度。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| M1 `use.hh` + `Value` 改造 + `Instruction` 构造/析构挂链 | 无 | 编译通过，`bcc_ir` 独立可测 | §7.1 #1–#3 |
| M2 `SetOperand` 公开、`DropAllReferences`、`EraseFromParent`、块的增删改 | M1 | API 齐全 | #7–#9 |
| M3 `PhiNode`/`SwitchInst` 增删入口（含重挂链） | M2 | 可增删入口 | #6、#10、#11 |
| M4 `cfg.hh` + `Function/Module` 删除 API | M2 | 前驱/后继/RPO | #12–#14 |
| M5 `IRBuilder` 扩展 + 代码库全面切换 | M4 | `tests/unittest/ir/` 接入 ctest | 636 测试全绿、`-O0` 输出字节级不变 |
| M6 ASan/UBSan 运行 | M5 | CI 配置 | 无报告 |

完成定义：§7.1 的 14 个用例全部通过；`-O0` 输出与变更前逐字节一致；Debug + ASan 下全量测试通过。

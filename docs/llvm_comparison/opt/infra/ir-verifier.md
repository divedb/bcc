# IR 校验器（Verifier：合法性检查、verify pass 与 -verify-each）

> 回答一个问题："这份 IR 还是合法的 LLVM IR 吗？" Verifier 对每个函数/模块做一次纯读取的
> 结构检查（类型一致、CFG 形状、phi 与前驱一致、使用被定义支配），是所有优化 pass 的
> 第一道正确性防线：`-verify-each` 在每个 pass 之后运行它，把"产生非法 IR 的 pass"精确
> 定位到名字。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略），属于 `bcc_ir` 层 + `bcc_opt` 的 `verify` pass |
> | LLVM 参照 | `llvm/lib/IR/Verifier.cpp`、`llvm/include/llvm/IR/Verifier.h`、`llvm/lib/IR/VerifierInternal.h`、`llvm/lib/Passes/StandardInstrumentations.cpp`、`llvm/tools/opt/optdriver.cpp`、`llvm/lib/Passes/PassRegistry.def` |
> | 依赖 | `ir-mutation-foundation.md`（`Use` 链表，用于 V14）、`cfg-and-dominator-analysis.md`（`ir::DominatorTree`，用于 V11/V12） |
> | 被依赖 | `testing-and-verification.md`（`OptTest` 前后校验）、`observability.md`（`-verify-each`）、全部 pass 文档 |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿；仓库当前无任何校验能力） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题、谁消费它

Verifier 只做**读取**：输入 `ir::Module`，输出"哪里不合法"的消息列表，不改 IR、不求值、
不做数据流近似。它回答的问题与消费者：

| 问题 | 消费者 | 时机 |
|---|---|---|
| codegen 产出的 IR 合法吗？ | `bcc-cc1` 驱动、`OptTest::Lower`（`testing-and-verification.md` §4.1） | 优化前 |
| 某个 pass 是否破坏了 IR 合法性？ | `-verify-each`（`observability.md` §6.1） | 每个 pass 之后 |
| 手写 `IRBuilder` 搭的测试 IR 合法吗？ | `tests/unittest/ir/` 的正例/负例 | 测试内 |
| 我改写 IR 的代码有没有漏掉 RAUW/phi 维护？ | pass 作者本地 Debug 构建 | 开发期 |

`optimizer-architecture.md` §1.2 的正确性预言机（"优化后的 IR 仍是合法 LLVM IR，可用
clang 编译执行"）的第一道机器检查就是本层：文本 IR 可以交给 `llvm-as`/`opt` 兜底，但
bcc 自身的校验必须能在**任何**调用点独立运行（包括未来 `bcc_ir` 单独使用时）。

### 1.2 基本原理与复杂度

1. **逐条不变量检查**：每条检查是"对 IR 的一个局部形状断言"——单个块内（终结指令唯一
   且在末尾）、单条指令上（操作数类型一致）、单对块之间（phi 入口与前驱集合一致）、
   模块级（名字唯一、引用闭合）。全部检查合计对 IR 做 O(常数遍) 扫描，复杂度
   O(指令数 + 块数 + 操作数总数)。
2. **支配性检查**：V11/V12（phi 入口支配对应边、定义支配全部使用）需要支配树。
   LLVM 的 Verifier 自带一棵 `DominatorTree`（`Verifier.cpp:150` 成员，函数级校验入口
   `Verifier::verify` 在 `:225`，先查终结指令再 `DT.recalculate`（`:253`））。
   bcc 采用同一结构：`ir::DominatorTree` 放在 `bcc_ir`（分层结论见 §3.2 与
   `cfg-and-dominator-analysis.md` §3.1），`VerifyFunction` 在校验开始时对可达块构建一次。
3. **只报告，不修复**：发现问题的输出是消息字符串（含 `函数: 块:` 前缀，可定位到具体
   指令），调用方决定失败语义（`bcc-cc1` 退出非 0；测试断言消息内容）。
4. **为什么返回字符串而不是诊断**：`bcc_ir` 不依赖 `bcc_basic`（`optimizer-architecture.md`
   §4.1），`DiagnosticsEngine` 属于 `bcc_basic`（`include/bcc/basic/diagnostic.hh:198` 只接受
   `diag_kinds.def` 中登记的 ID），且 IR 没有源码位置（F18）——消息格式是
   `f: while.cond: phi node has no incoming value for predecessor %entry`，
   定位手段是函数名 + 块名 + 值名提示（F22：名字仅是打印提示，不得用于变换判断，
   但校验器是**只读**的，用它定位没有正确性风险）。

### 1.3 与 LLVM 23.x 的关键差异（先说结论）

- LLVM 的**文本解析器**承担了一部分"合法性"工作：23.1.8 实测 `ret i32 0` 后再写
  `ret i32 1` 会被解析器自动拆成新块（`0: ; No predecessors!`），而
  `call i32 @g(ptr %p)`（`g` 声明为 `(i32)`）**能通过** `opt -passes=verify`——opaque
  pointer 时代 call 指令自带语法层 FunctionType，直接调用的签名不匹配已不再是 Verifier
  的检查（只有 intrinsic 签名仍被检查，`Verifier.cpp:3838-3840`）。
  bcc 没有文本 IR 解析器（F24），畸形 IR 只能来自 codegen/IRBuilder/pass 的 bug——
  因此 bcc 的 Verifier **必须比 LLVM 更严**：V7 直接校验 call 与被调函数的类型一致。
- bcc 合法容忍**不可达块**（F11：`return`/`break`/`continue`/`goto` 之后的匿名块、`sw.body`
  是正常 codegen 输出；红线 R4），而 LLVM 文本里"无前驱块"只是打印警告。
- `alloca` 必须位于入口块顶部是 bcc 的 **codegen 契约**（`ir_builder.hh:29-46`），不是
  LLVM 的 IR 合法性——作为**警告级**检查（默认关闭）。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 源码组织

| 位置 | 内容 |
|---|---|
| `llvm/lib/IR/Verifier.cpp` | `class Verifier : public InstVisitor<Verifier>, VerifierSupport`（`:148`）；全部 `visitXxx` 检查；对外的 `llvm::verifyFunction`（`:7654`）/`llvm::verifyModule`（`:7665`）；`VerifierAnalysis` 与 `VerifierPass`（`:8080-8102`） |
| `llvm/lib/IR/VerifierInternal.h` | `VerifierSupport`（`:31`）： Verifier 与 `VerifierAMDGPU.cpp` 共享的支撑（模块/函数状态、错误缓冲），故 Verifier.cpp `:51` 以 `#include "VerifierInternal.h"` 引入 |
| `llvm/include/llvm/IR/Verifier.h` | 对外接口声明：`verifyFunction`（`:90`）、`verifyModule`（`:102`） |
| `llvm/lib/Passes/PassRegistry.def` | `MODULE_PASS("verify", VerifierPass())`（`:189`）、`FUNCTION_PASS("verify", VerifierPass())`（`:570`）——同一个 pass 在两个层级都注册 |
| `llvm/lib/Passes/StandardInstrumentations.cpp` | `VerifyInstrumentation::registerCallbacks`（`:1456`）：`-verify-each` 的实现；`StandardInstrumentations` 构造函数收 `VerifyEach`（`:2439`、`:2450`），在 `:2519-2520` 注册回调 |

### 2.2 校验入口与支配树的获取

`verifyFunction`/`verifyModule` 都构造一个 `Verifier` 并逐函数跑 `Verifier::verify(const
Function&)`（`:225`）。该函数先做"没有终结指令就没法建 CFG"的预检查（`:236-243`，
消息 `Basic Block in function '...' does not have terminator!`），然后**自己构建支配树**
（成员 `DominatorTree DT`（`:150`），`:253` 处 `recalculate`）——注释明确说明不信任
pass 管理器提供的分析，以便独立运行。之后 InstVisitor 分派到各 `visitXxx`：

| 检查组 | 入口（Verifier.cpp 行号） | 代表性消息（23.1.8 实测） |
|---|---|---|
| 块级 | `visitBasicBlock`（`:3368`） | `Basic Block does not have terminator!`（`:3371`）；`Terminator found in the middle of a basic block!`（`:3429`）；phi 组与块级约束 `:3375-3409` |
| phi | `visitPHINode`（`:3797`） | `PHI nodes not grouped at top of basic block!`（`:3800`，实测）；`PHI node operands are not the same type as the result!`（`:3808`）；块级：`PHINode should have one entry for each predecessor of its parent basic block!`（`:3381`，实测）、`PHI node has multiple entries for the same basic block with different incoming values!`（`:3402`，实测）、`PHI node entries do not match predecessors!`（`:3406`） |
| 二元运算 | `visitBinaryOperator`（`:4284`） | 操作数与结果类型一致 |
| cast | `visitTruncInst`（`:3530`）、`visitZExtInst`（`:3548`）、`visitFPTruncInst`（`:3584`）等 | 宽度关系（窄化/加宽、int↔fp） |
| GEP | `visitGetElementPtrInst`（`:4395`） | 索引必须是整数（解析期实测报 `getelementptr index must be an integer`） |
| load/store | `visitLoadInst`（`:4572`）、`visitStoreInst`（`:4601`） | 指针操作数类型 |
| switch | `visitSwitchInst`（`:3458`） | case 值是 `ConstantInt`（`:3463`）、类型与条件一致（`:3466`）、不重复（`:3469`，实测解析期报 `duplicate case value in switch`） |
| ret | `visitReturnInst`（`:3439`） | 返回类型与函数签名一致 |
| call | `visitCallBase`（`:3813`） | 参数个数（`:3819-3824`）与参数类型（`:3826-3829`）对 **call 自带的 FunctionType**；直接被调者只查 intrinsic 签名（`:3838-3840`） |
| 支配性 | `visitInstruction`（`:5663`）内 `:5211` | `Instruction does not dominate all uses!`（实测文案）；phi 的使用被定义为"发生在边上"，故 phi 不做块内 `InstsInThisBlock` 快速通过（`:5202-5205`） |
| 模块级 | `visitModule*`（`:1784-`）、`visitGlobalVariable`（`:701`）、`visitFunction`（`:3024`） | 名字唯一、初始化器类型、全局引用闭合 |

### 2.3 `verify` pass 与 `-verify-each` 的接线

```sh
# 实测（23.1.8）：损坏的 phi 在输入校验时立即报告
$ opt -passes=verify -disable-output phi_missing.ll
PHINode should have one entry for each predecessor of its parent basic block!
  %p = phi i32 [ 1, %a ]
opt: phi_missing.ll: error: input module is broken!
```

- `VerifierPass`（`Verifier.cpp:8093` 模块版、`:8101` 函数版）取 `VerifierAnalysis`
  （`:8080`，结果含"是否损坏"）→ 失败即 `report_fatal_error`。
- `-verify-each`（`llvm/tools/opt/optdriver.cpp:142`）与 `-disable-verify`（`:135`）映射为
  `VerifierKind`（`optdriver.cpp:795-798`）：**`-disable-verify` 优先于 `-verify-each`**；
  两者都没有时在管线末尾补一个最终 `verify`（`:900`）。新 PM 路径把 `VK` 传给
  `runPassPipeline`（`llvm/tools/opt/NewPMDriver.cpp:437`），末尾按需
  `MPM.addPass(VerifierPass())`（`:513-514`），`VK == VerifierKind::EachPass` 时启用
  `VerifyInstrumentation`。
- `VerifyInstrumentation::registerCallbacks`（`StandardInstrumentations.cpp:1456`）挂
  **AfterPass 回调**：跳过名为 `VerifierPass` 的 pass（`:1459-1460`），对函数（循环 pass
  回溯到所属函数，`:1462-1465`）调用 `verifyFunction`，失败即
  `report_fatal_error("Broken function found after pass ...")`（`:1470-1475`）。
- 实测：`opt -O0` 管线文本也含一次 `verify`（`/tmp/optdoc/pipelines/O0.txt`）；
  `-verify-dom-info`/`-verify-loop-info` 是 `opt` 的全局选项（`opt_help.txt:3062`、`:3065`），
  分别要求支配树/循环信息在更新后自验证（见 `cfg-and-dominator-analysis.md`、
  `loop-analysis.md`）。

### 2.4 Verifier 不检查什么（bcc 借鉴的边界）

metadata 一致性、属性合法性、调用约定、EH pad 结构（`visitCatchSwitchInst` 等）、comdat、
datalayout、float 类别约束——全部依赖 bcc 不存在的 IR 能力（F15/F17/F18），不设计。
相反，§2.2 的"call 只查自带类型"是 LLVM **文本语法**的产物，bcc 要补齐（§3.4 V7）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在校验器中的角色 |
|---|---|---|
| `Instruction::GetOpcode()/GetOperand(i)/GetNumOperands()` | `include/bcc/ir/instruction.hh:74-84` | 全部指令级检查的读取面 |
| 各指令类的强类型访问器（`LoadInst::GetPointer`、`StoreInst::GetValueOperand/GetPointer`、`GEPInst::GetSourceType/GetNumIndices`、`CmpInst::GetPredicate`、`CallInst::GetFunctionType/GetNumArgs/GetArg`） | `instruction.hh:143-163, 186-192, 237-239, 368-371` | V5–V8 的读取面 |
| `BranchInst::IsConditional/GetCondition/GetTrueDest/GetFalseDest`、`SwitchInst::GetCondition/GetDefaultDest/GetNumCases/GetCaseValue/GetCaseDest` | `instruction.hh:275-282`、`instruction.hh:301-305` | V9/V10 |
| `PhiNode::GetNumIncoming/GetIncomingValue/GetIncomingBlock` | `instruction.hh:345-349`、`src/ir/instruction.cc:118-125` | V11 |
| `Function::GetFunctionType/GetReturnType/IsDeclaration/GetBlocks/GetEntryBlock` | `include/bcc/ir/function.hh:28-52` | V8/V13 |
| `Module::GetFunctions/GetGlobals/GetFunction/GetGlobal` | `include/bcc/ir/module.hh:47-68` | V13 的名字唯一性 |
| `GlobalVariable::GetValueType/GetInitializer/IsDeclaration` | `include/bcc/ir/value.hh:252-255` | V13 初始化器类型 |
| `Type` 的类别谓词（`IsInteger/IsFloatingPoint/IsPointer/IsFirstClass`）、`IntegerType::GetBits` | `include/bcc/ir/type.hh:34-45, 65` | 类型关系断言 |
| `BasicBlock::GetTerminator`（只认最后一条） | `include/bcc/ir/basic_block.hh:50-53` | V1 的"末尾"判定（"中间"须另行扫描） |
| `BasicBlock` 是 `Value`、phi 入口块是操作数 | `basic_block.hh:15-24`、`src/ir/instruction.cc:118-125` | V11 的前驱集合可从操作数读出 |
| `IRPrinter`（名字提示去重、槽位编号） | `include/bcc/ir/ir_printer.hh:12-14`、`src/ir/ir_printer.cc:378-392` | 消息里引用值时复用同一打印口径 |

**需要新增（提案，定义见 §4）**：

| 需要 | 由谁提供 | 状态 |
|---|---|---|
| `VerifyModule/VerifyFunction` 与 `VerifyOptions` | 本文 §4.1（`bcc_ir`） | 新增 |
| `Use` 链表（V14 的数据来源） | `ir-mutation-foundation.md` §4.2 | 提案 |
| `ir::DominatorTree`（V11/V12）+ `ir::Predecessors` | `cfg-and-dominator-analysis.md` §4.1、`ir-mutation-foundation.md` §4.5 | 提案 |
| `VerifierPass` + `verify` 注册（模块/函数两级） | 本文 §4.2（`bcc_opt`） | 新增 |
| `-verify-each`/`-disable-verify` 的驱动接线 | `observability.md` §4.4（`StandardInstrumentations`）+ 本文 §4.3 | 新增 |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 层次 | `Verifier.cpp` 在 LLVM Core；支配树（`llvm/lib/IR/Dominators.cpp`）也在 Core | `VerifyModule/VerifyFunction` 与 `ir::DominatorTree` 都在 `bcc_ir`；`verify` pass 在 `bcc_opt` | 见下方的分层决定 |
| 消息通道 | `raw_ostream*` + `report_fatal_error`（`:1470-1475` 直接中止进程） | 返回 `std::vector<std::string>`；`-verify-each` 失败 → 驱动打印全部消息并**返回非 0** | `bcc_ir` 不依赖 `bcc_basic`（架构总览 §4.1）；`bcc-cc1` 是编译驱动，中止会丢掉其余诊断 |
| call 签名 | 只查 call 自带 FunctionType（opaque pointer 语法产物）+ intrinsic | **V7 直接校验** `callee->GetFunctionType() == call->GetFunctionType()`（类型在 `IRContext` 唯一化，`include/bcc/ir/ir_context.hh:46-48`，指针相等即可） | bcc 无解析器兜底（F24），签名不匹配只能由校验器抓 |
| 不可达块 | 文本打印警告；分析普遍忽略 | 明确**合法**（R4），只校验可达图上的支配关系 | F11 是 codegen 的正常输出 |
| `alloca` 位置 | 无此检查 | 警告级（`VerifyOptions::warn_alloca_position`，默认关） | bcc codegen 契约（`ir_builder.hh:29-46`），不是 IR 语义 |
| Use 链一致性 | 由 `Use` 数据结构本身 + 断言保证 | `VerifyOptions::debug_check_use_lists`（Debug 构建默认开）遍历比对 | 防御 pass 绕过 `Use::Set` 直接改操作数（`ir-mutation-foundation.md` §3.3） |
| 失败时机 | `-verify-each` 回调里 `report_fatal_error` | 回调里记录 + 打印，`RunOptimizer` 结束后统一退出非 0 | 观测输出（统计、计时表）仍要打印完整 |
| 检查范围 | 属性/元数据/EH/intrinsic/向量…… | V1–V15（§3.4） | bcc 指令集小（§3.2 F19）；不在 IR 上的能力无从检查 |

**分层决定（与 `cfg-and-dominator-analysis.md` §3.1 保持一致）**：`ir::DominatorTree`
算法本体放 `bcc_ir`（`include/bcc/ir/dominators.hh`），理由：(1) LLVM 的先例——支配树在
LLVM Core（`llvm/lib/IR/Dominators.cpp`），Verifier（`Verifier.cpp:150/:253`）直接持有
`DominatorTree`；(2) phi 入口支配性与"定义支配使用"是**结构合法性**的一部分，Verifier
属 L0，若支配树在 `bcc_opt`，`bcc_ir` 层的校验永远缺一块，且 `-verify-each` 在任何
（不含 `bcc_opt` 的）调用形态下都不可用；(3) 算法只依赖 `bcc_ir` 自身类型与
`cfg.hh` 工具，不引入新的库依赖；(4) **分析缓存与失效**（`DominatorTreeAnalysis`、
`PreservedAnalyses` 约定）仍属 L2、放 `bcc::opt`——架构总览 §8 的层标注据此细化：
算法在 L0，分析包装在 L2。

### 3.3 校验流程

```
VerifyModule(m, opts):
  msgs = []
  # V13 模块级（先于函数：名字唯一性影响跨函数引用的判定）
  建名字表：重复的函数名 / 全局名 → 报错（声明+定义同名允许：IsDeclaration 时跳过定义唯一性）
  for g in m.GetGlobals():
      初始化器非空 → 初始化器类型 == g.GetValueType()（V13）
      初始化器引用的常量/全局都在本模块（V13 悬空引用）
  for f in m.GetFunctions():
      msgs += VerifyFunction(f, opts)
  return msgs

VerifyFunction(f, opts):
  msgs = []
  if f.IsDeclaration(): return msgs        # 声明没有块体（V13：有块体的是定义）
  # V1 先于一切（支配树需要可遍历的 CFG）
  for bb in f.GetBlocks():
      扫描 bb.GetInstructions()：
        中间的终结指令 → 报错（V1）
        块尾不是终结指令 → 报错（V1）
  # 支配树只覆盖从入口可达的块（R4）；构建一次
  dt = DominatorTree::Compute(f)
  preds = BuildPredecessorMap(f)           # ir-mutation-foundation.md §4.5
  # V11 phi / V12 支配 / V2-V10 指令
  for bb in f.GetBlocks():
      for phi in bb 顶部的连续 phi 段:
          V11: 类型一致；入口集合（含重数）与 preds 一致；
               对每个入口 (v, p)：dt.Dominates(v 的定义点, 边 p→bb)
      for inst in bb 的其余指令:
          V2-V10: 按指令分派（§3.4 的表）
          V12: 对每个操作数 op：
             op 是本函数的指令 → dt.Dominates(op, inst)
             op 是本函数的 Argument / 常量 / 本模块全局 → 合法
             op 是其他函数的指令 → 报错（悬空/跨函数）
  if opts.debug_check_use_lists (Debug 默认):
      V14: for 每个值 v 的 use 链: 每个 Use 的 (user, index) 满足
           user.GetOperand(index) == v 且 user 属于本函数
  if opts.warn_alloca_position:
      W1: 每个非入口块的 alloca / 入口块中 alloca 之后的指令之前的 alloca → 警告消息
  return msgs
```

消息格式（前缀 `warning: ` 仅用于警告级）：

```
f: while.cond: phi node has no incoming value for predecessor %entry
f: if.end: instruction does not dominate all of its uses
warning: f: entry: alloca 'x' is not at the top of the entry block
```

### 3.4 检查清单（V1–V15，逐条对应 LLVM）

| # | 检查 | LLVM 对照 | bcc 特有之处 |
|---|---|---|---|
| V1 | 每个块恰好一条终结指令且在末尾；空块非法 | `:3371`、`:3429` | `GetTerminator()` 只看块尾（`basic_block.hh:50-53`），须全扫描 |
| V2 | 二元运算：两个操作数与结果同类型；整数类 opcode（`kAdd..kXor`）要求整数类型，FP 类（`kFAdd..kFDiv`）要求浮点类型 | `:4284` | opcode 判定用 `Instruction::IsBinaryOp`（`instruction.hh:91-93`） |
| V3 | `icmp`：操作数同类型、非 void；`fcmp`：操作数同为 float 或同为 double；两者结果都是 `i1` | visitCmpInst（`instruction.hh:231-249` 的 bcc 形态） | `CmpPredicate` 全部合法（`instruction.hh:220-225`） |
| V4 | cast 宽度关系：`trunc` 变窄、`zext/sext` 变宽、`fptrunc` double→float、`fpext` float→double、`fptosi/fptoui` 浮点→整数、`sitofp/uitofp` 整数→浮点、`ptrtoint` ptr→整数、`inttoptr` 整数→ptr | `:3530`、`:3548`、`:3584` | 宽度集合只有 {1,8,16,32,64}（F19） |
| V5 | `load`：指针操作数是 `ptr`，结果类型是一等类型（`type.hh:45`）非 void；`store`：指针操作数是 `ptr`，值操作数是一等类型 | `:4572`、`:4601` | opaque ptr 下无法校验点ee类型——这是 F19 的边界，文档化即可 |
| V6 | `gep`：基址是 `ptr`；索引个数 ≥ 1；每个索引是整数类型 | `:4395` | `GEPInst::GetSourceType` 携带源元素类型（`instruction.hh:186-192`），不做布局校验 |
| V7 | `call`：实参个数与类型 == `GetFunctionType()->GetParams()`；直接被调者是本模块的 `Function` 且其 `GetFunctionType()` 与 call 的类型指针相等；返回类型一致 | `:3813-3829` + `:3838-3840` | **比 LLVM 严**（§3.2）；被调者是 `ptr`（间接调用）时只查 V7 的自带类型部分 |
| V8 | `ret`：void 函数必须 `ret void`，非 void 必须带值且类型 == `GetReturnType()` | `:3439` | — |
| V9 | `br`：条件操作数是 `i1`；目标（无条件 1 个、条件 2 个）是**本函数**的块 | visitBranchInst | 块是 `Value`（F6），按 `As<BasicBlock>()` 判定（`value.hh:50-56`） |
| V10 | `switch`：条件是整数类型；每个 case 值是 `ConstantInt` 且类型与条件一致；case 值不重复；default 与各 case 目标是本函数的块 | `:3458-3472` | `GetNumCases = NumOperands/2 - 1`（`instruction.hh:303`） |
| V11 | phi：位于块顶的**连续段**（段前的指令都不是 phi，段后不得有 phi）；结果与全部入口值类型一致；入口块多重集合 == 前驱多重集合（每个前驱 ≥1 个入口、不得指向非前驱、同一前驱多条入口的值必须相同——同一前驱的多条边各占一个入口是合法语义）；入口值支配对应边（用 §3.2 的 `ir::DominatorTree`，指令级：入口值定义在 p 内须支配 p 的终结指令，定义在 bb 内须是该 phi 之前的 phi） | `:3375-3409`、`:3797-3811`、`:5211` | phi 目前只由 codegen 的 `?:`/`&&`/`||` 产生（`instruction.hh:338`），但 pass（mem2reg 等）会大量生成——本项是它们的防线 |
| V12 | 支配性与闭包：本函数指令的结果只被本函数的指令使用，且定义支配每个使用；操作数只能是：本函数指令/本函数 Argument/常量/本模块全局 | `:5211`、`visitInstruction :5663` | 常量由 `IRContext` 唯一化（`ir_context.hh:64-81`），指针判等 |
| V13 | 模块级：函数名唯一（两次定义同名报错；声明与定义同名合法，但同为一对声明时不得超过一个定义）；全局名唯一且不与函数名冲突；全局初始化器类型 == 值类型；声明没有块体；定义非空且入口块存在；全部引用闭合（V12 的模块部分） | `visitModule*`、`:701`、`:3024` | `Module::GetFunction` 是线性扫描（F23），校验器自建 `std::set` 名字表 |
| V14 | Use 链一致性（Debug）：`Value::use_list_` 中每个 `Use` 的使用者是本函数指令且 `GetOperand(index) == v`；反之每个操作数槽位都出现在被用值的链上 | —（LLVM 由 `Use` 结构内部断言保证） | 数据来自 `ir-mutation-foundation.md` §4.1–4.3 |
| W1 | （警告，默认关）`alloca` 都在入口块顶部 | —（LLVM 无） | bcc codegen 契约（`ir_builder.hh:29-46`、F9）；mem2reg/SROA 依赖 C1 |

**不做**：属性类、metadata、EH/函数栈、向量/intrinsic、`volatile`/`atomic` 标志语义
（标志落地前 IR 上无法区分，见 F16/R1）、fast-math、`nsw/nuw/exact` 标志一致性
（F13：标志尚不存在）。

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | **不可达块**（F11/R4）：零前驱块、`return` 之后的匿名块 | 合法。支配树只含可达块；不可达块内跳过 V11/V12 的支配性检查（无定义点关系可证），仍做 V1–V10/V13 的局部检查；phi 出现在不可达块中按 V11 的局部部分校验（入口块集合可为空是非法的——phi 至少要有一个入口） |
| E2 | 同一前驱的多条边（`switch` 两个 case 指向同一块） | phi 的入口按**重数**比较（V11）：两条边允许两条入口；值不同才报错（对齐 LLVM `:3402` 的实测语义） |
| E3 | 入口块作为 phi 入口（入口块有前驱环，如向后 `goto` 成环） | 合法：`ir::Predecessors` 按数据计算，不看块序 |
| E4 | V12 的支配性检查在大函数上的成本 | 每函数一次 `DominatorTree::Compute`（CHK 算法，`cfg-and-dominator-analysis.md` §3.3），之后每操作数 O(高度)；bcc 函数小，实测无虞；`-verify-each` 关闭时零成本 |
| E5 | 消息里的块名/值名是提示名（F22），重名会歧义 | 消息附 `块名:` 前缀 + 值的 opcode/操作数摘要，不做全局唯一名承诺 |
| E6 | `verify` pass 自身被 `-verify-each` 触发（递归校验） | 与 LLVM 相同：按 pass 名 `"verify"` 跳过（`StandardInstrumentations.cpp:1459-1460`） |
| E7 | `-disable-verify` 与 `-verify-each` 同给 | 按 LLVM 语义 `-disable-verify` 胜（`optdriver.cpp:795-798`）；文档明示，测试固化 |
| E8 | codegen 当前产出是否全部通过 | 这是验收标准之一：全部 636 个单元测试样例 + `input/sqlite` 子集的 IR 零消息（§7.3） |
| E9 | 警告级消息与错误混在同一个返回值里 | 前缀区分 + `VerifyOptions` 开关；驱动只在出现**非** warning 消息时退出非 0 |

**风险**：V11 的入口-前驱重数语义与 pass 作者的直觉相反（多重边）——`cfg-and-dominator-analysis.md`
的 `DomTreeUpdater` 用例与 §7 的 T11/T12 专门覆盖。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/ir/verifier.hh`（新增，`bcc_ir` 层）

```cpp
#pragma once
#include <string>
#include <vector>

namespace bcc::ir {

class Function;
class Module;

/// Knobs for the checker. Defaults check structural validity only.
struct VerifyOptions {
  /// W1: alloca's must sit at the top of the entry block (codegen contract,
  /// not IR legality). Messages are prefixed "warning: ".
  bool warn_alloca_position = false;
  /// V14: cross-check every Use against its value's use list. Ignored in
  /// release builds (NDEBUG); default true in debug builds.
  bool debug_check_use_lists = false;
};

/// Returns one message per violated invariant; empty means valid.
/// Message format: "<function>: <block>: <message>" (warnings prefixed
/// "warning: "). Pure reader: never mutates the IR.
std::vector<std::string> VerifyModule(const Module& m,
                                      const VerifyOptions& opts = {});
std::vector<std::string> VerifyFunction(const Function& f,
                                        const VerifyOptions& opts = {});

}  // namespace bcc::ir
```

实现文件 `src/ir/verifier.cc`（新增）：内部用一个 `Verifier` 类（持有消息缓冲、
`ir::DominatorTree`、前驱表）按 §3.3 的流程遍历；每个检查是一个私有方法
（`CheckBlock`、`CheckPhi`、`CheckCall`……），与 LLVM 的 `visitXxx` 一一对应但不做
visitor 分派（bcc 的 opcode switch 足够，指令类总数 17）。

### 4.2 `include/bcc/opt/verify_pass.hh`（新增，`bcc_opt` 层）

```cpp
#pragma once
#include <string_view>

#include "bcc/opt/analysis.hh"
#include "bcc/opt/pass_manager.hh"

namespace bcc::opt {

/// Aggregates verifier messages across a pipeline run. Owned by the driver
/// (RunOptimizer); the pass and the -verify-each instrumentation report into
/// it. HasErrors() decides bcc-cc1's exit code.
class VerifyReport {
 public:
  void Report(std::string message);
  const std::vector<std::string>& Messages() const;
  bool HasErrors() const;          // any non-"warning: " message
  void Reset();
};

/// Process-wide sink, set by the driver (same pattern as SetRemarkSink,
/// observability.md §4.3). nullptr = print to stderr and count as errors.
void SetVerifyReport(VerifyReport* report);
VerifyReport* GetVerifyReport();

/// Registered as both a module and a function pass under "verify"
/// (llvm/lib/Passes/PassRegistry.def:189 and :570). Prints every message;
/// never throws, never aborts.
struct VerifierPass {
  static constexpr std::string_view kName = "verify";
  static bool IsRequired() { return true; }   // not removable by -disable-verify

  PreservedAnalyses Run(ir::Module& m, ModuleAnalysisManager& mam) {
    RunImpl(ir::VerifyModule(m));
    return PreservedAnalyses::All();          // pure read
  }
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam) {
    RunImpl(ir::VerifyFunction(f));
    return PreservedAnalyses::All();
  }

 private:
  void RunImpl(const std::vector<std::string>& messages);
};

}  // namespace bcc::opt
```

`-verify-each` 的接线（`observability.md` §4.4 的 `StandardInstrumentations`，此处补
verify 部分）：

```cpp
// src/opt/instrumentation.cc（新增逻辑，挂进 AfterPassCallback）
if (options_.verify_each) {
  const ir::Function* f = FunctionOf(ir);            // Loop → GetParentFunction
  if (pass != "verify") {                            // E6：跳过自身
    auto msgs = f ? ir::VerifyFunction(*f) : ir::VerifyModule(module_of(ir));
    for (auto& msg : msgs) {
      err_ << msg << "\n";
      if (report_) report_->Report(std::move(msg));
    }
  }
}
```

### 4.3 所有权、生命周期、模块依赖与调用关系

- `VerifyModule/VerifyFunction` 是自由函数，无状态；内部 `Verifier` 是栈对象，
  `DominatorTree` 生命周期覆盖单次校验。
- `VerifyReport` 由 `bin/opt_driver.cc`（`pipeline-builder-and-cli.md` §4.3）持有；
  `SetVerifyReport` 是进程级指针，`RunOptimizer` 返回前恢复 `nullptr`（测试隔离同
  `ResetRemarkState`，`observability.md` §4.3）。
- 模块依赖：`src/ir/verifier.cc` → `bcc_ir`（含 `ir::DominatorTree`，`bcc_ir` 内部）；
  `src/opt/verify_pass.cc` → `bcc_opt` + `bcc_ir`。不依赖 `bcc_basic`/前端/AST。
- 调用关系：`OptTest::Lower/Run`（`testing-and-verification.md` §4.1）→
  `ir::VerifyModule`；`StandardInstrumentations`（`-verify-each`）→ `ir::VerifyFunction`；
  `VerifierPass::Run` → `ir::VerifyModule/VerifyFunction` → `VerifyReport`。

### 4.4 关键 API 使用示例

```cpp
// 1) 驱动：优化全程校验
bcc::opt::VerifyReport report;
bcc::opt::SetVerifyReport(&report);
// … 构建 & 运行管线（-verify-each 时每个 pass 后都会 Report） …
if (report.HasErrors()) { for (auto& m : report.Messages()) std::cerr << m << "\n"; return 1; }

// 2) 单元测试：断言具体检查项
ir::Module& m = BuildBrokenPhiModule(ctx);            // IRBuilder 手搭
auto msgs = ir::VerifyModule(m);
ASSERT_EQ(msgs.size(), 1u);
EXPECT_NE(msgs[0].find("phi node has no incoming value for predecessor"), std::string::npos);

// 3) pass 作者：本地 Debug 开发自检（不进管线）
for (const std::string& msg : ir::VerifyFunction(f)) std::cerr << msg << "\n";
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/ir/verifier.hh` | 新增 | `VerifyOptions`、`VerifyModule`、`VerifyFunction` | `bcc_ir` 层校验入口 |
| `src/ir/verifier.cc` | 新增 | `Verifier` 实现（V1–V15） | 检查逻辑 |
| `include/bcc/opt/verify_pass.hh` | 新增 | `VerifyReport`、`SetVerifyReport`、`VerifierPass` | pass 包装与失败聚合 |
| `src/opt/verify_pass.cc` | 新增 | `VerifierPass::RunImpl`、`VerifyReport`、进程级指针 | 实现 |
| `src/opt/instrumentation.cc` | 修改：`AfterPassCallback` 增加 `-verify-each` 分支（§4.2） | 每个 pass 后校验 | `observability.md` §4.4 的挂点 |
| `src/opt/pass_registry.cc` | 修改：追加 `registry.RegisterModulePass("verify", …)` 与 `registry.RegisterFunctionPass("verify", …)` 两行 | 文本管线可选中 | 对齐 `PassRegistry.def:189/:570` |
| `src/opt/pipeline.cc` | 修改：`BuildXxxDefaultPipeline` 末尾（O1/O2/O3）加 `verify`；`BuildO0DefaultPipeline` 不加 | 默认管线收尾校验 | LLVM `optdriver.cpp:900` 语义 |
| `bin/opt_driver.cc` | 修改：`-verify-each`/`-disable-verify` 解析进 `ObservabilityOptions`；结束时按 `HasErrors()` 退出非 0 | 驱动语义 | §6 |
| `src/CMakeLists.txt` | 修改：`bcc_ir` 加 `ir/verifier.cc`；`bcc_opt` 加 `opt/verify_pass.cc` | 构建 | — |
| `tests/unittest/ir/verifier_test.cc` | 新增 | §7.2 的用例 | 验证 |
| `tests/unittest/opt/verify_each_test.cc` | 新增 | 假 pass 破坏 IR 必须被报告 | 接入 |
| `tests/CMakeLists.txt` | 修改：上述测试加入 target（每个 target 一次 `gtest_discover_tests`） | 接入 | — |

**不修改**：`src/ir/ir_printer.cc`、`src/codegen/*`（校验器只读）。依赖：V11/V12 依赖
`cfg-and-dominator-analysis.md` 的 `ir::DominatorTree`，V14 依赖
`ir-mutation-foundation.md` 的 `Use`——两者落地前本文件可按"检查项子集"分阶段交付（§9 M1）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 实测：输入校验 + 管线末尾校验
opt -passes=verify -disable-output x.ll
# 实测：每个 pass 之后校验（新 PM）
opt -verify-each -passes='function(mem2reg,instcombine)' -disable-output x.ll
# 实测：-disable-verify 优先于 -verify-each（optdriver.cpp:795-798）
opt -disable-verify -verify-each -passes='default<O2>' -disable-output x.ll
# 支配树自验证（cfg-and-dominator-analysis.md 的选项，与 -verify-each 正交）
opt -verify-dom-info -O2 -disable-output x.ll
```

### 6.2 与优化级别的关系

| 级别 | LLVM | bcc |
|---|---|---|
| `-O0` | 管线含一次 `verify`（`/tmp/optdoc/pipelines/O0.txt` 实测） | 不进入优化器（架构总览 §6.1），故无 verify；codegen 侧的正确性由单元测试覆盖 |
| `-O1/-O2/-O3` | 管线末尾一次 `verify`（`optdriver.cpp:900`） | 同左（`pipeline.cc` 收尾加 `verify`） |
| `-Os/-Oz` | 同 `-O2` | 同 `-O2` |
| `-disable-verify` | 移除末尾 verify 与 `-verify-each`（优先级最高） | 同左；`verify` 是 `IsRequired() == true`，不能被 `-disable-verify` 之外的 `-disable-` 剪枝 |
| `-verify-each` | `VerifierKind::EachPass`（`NewPMDriver.cpp:437`） | `AfterPassCallback` 内逐单元校验（§4.2） |

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 全程校验（CI 默认） | `bcc-cc1 -emit-ir -O2 -verify-each t.c`（失败 → stderr 打印全部消息，退出非 0） |
| 只看最终结果 | `bcc-cc1 -emit-ir -O2 t.c`（管线末尾自动 `verify`） |
| 手动跑管线 | `bcc-cc1 -emit-ir -passes='function(mem2reg,verify)' t.c` |
| 关闭末尾校验 | `bcc-cc1 -emit-ir -O2 -disable-verify t.c`（调试用；同时抑制 `-verify-each`） |
| 输出定位 | 消息一律到 stderr，stdout 仍是 IR（`observability.md` §6.1） |

本策略属于**基础设施 + 独立 pass**：`verify` 可在文本管线的任意位置显式出现
（`-passes='function(simplifycfg,verify,sroa)'`），同时也是默认管线的固定收尾。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

输入全部用 `IRBuilder` 手搭（F24：没有文本解析器；且现有 `IRBuilder` 不做任何合法性
检查——例如 `CreateRet` 可以追加在已有终结指令之后、`PhiNode::AddIncoming` 可以填任意
块——这恰好使负例可以直接构造，`ir_builder.hh:121-132`、`src/ir/instruction.cc:118-121`）。

| # | 场景 | 类别 | 构造要点 | 预期消息（格式 `f: bb: …`） |
|---|---|---|---|---|
| T1 | 块缺终结指令 | 负例 V1 | entry 只有 `add`，无 terminator | `f: entry: block does not have a terminator` |
| T2 | 终结指令后还有指令 | 负例 V1 | `ret` 之后 `Append(add)` | `f: entry: terminator in the middle of the block` |
| T3 | binop 类型不一致 | 负例 V2 | `add i32 %p, 1`（`%p` 是 ptr） | 类型不一致消息 |
| T4 | `zext` 变窄 | 负例 V4 | `zext i8 → i8` | 宽度关系消息 |
| T5 | store 值是 void（用 `store` 自身的结果不可能是 void——改用 `fcmp` 结果存 `i32`） | 负例 V5 | — | — |
| T6 | gep 索引是 float | 负例 V6 | `CreateGEP(i8, p, {fp})` | `f: entry: getelementptr index must be an integer` |
| T7 | call 实参类型不匹配 | 负例 V7 | callee 声明 `(i32)`，传 ptr | `f: entry: call argument type does not match callee signature` |
| T8 | ret 类型不匹配 | 负例 V8 | `i32 @f` 里 `ret i8` | — |
| T9 | `br i1` 条件是 `i32` | 负例 V9 | — | — |
| T10 | switch case 值重复 | 负例 V10 | 两个 `case 1` | `f: entry: duplicate case value in switch` |
| T11 | phi 缺前驱入口 | 负例 V11 | 两前驱只给一条入口 | `f: join: phi node has no incoming value for predecessor %b` |
| T12 | phi 入口指向非前驱 | 负例 V11 | `AddIncoming(v, 无关块)` | `f: join: phi node has an entry for a block that is not a predecessor` |
| T13 | 同一前驱两条入口但值不同 | 负例 V11 | 模拟 switch 多边写错 | `f: join: phi node has multiple entries for %b with different values` |
| T14 | phi 不在块顶 | 负例 V11 | 块顶 `add` 之后 `phi` | `f: bb: phi node is not grouped at the top of the block` |
| T15 | phi 入口值不支配对应边 | 负例 V11（需 DominatorTree） | 入口值定义在另一分支 | `f: join: phi incoming value does not dominate its incoming edge` |
| T16 | 定义不支配使用 | 负例 V12 | A/B 互为兄弟分支，B 用 A 的值 | `f: if.end: instruction does not dominate all of its uses` |
| T17 | 跨函数使用 | 负例 V12 | `g` 的指令用 `f` 的结果 | 悬空引用消息 |
| T18 | 全局初始化器类型不符 | 负例 V13 | `global i32` 配 `[4 x i8]` 初始化器 | — |
| T19 | 函数重名两次定义 | 负例 V13 | 同名 `define` ×2 | `module: function 'f' is defined more than once` |
| T20 | **正例**：真实 codegen 输出全部通过 | 正例 | `OptTest::Lower` 对 §7.3 语料 | 消息数为 0 |
| T21 | 不可达块 + 零前驱块不报错 | 边界（R4/F11） | `goto` 前跳样本（`/tmp/optdoc/ir/goto_shapes.o0.ll` 的 `@fwd`） | 0 条消息 |
| T22 | 多重边的 phi 重数 | 边界 | switch 两 case 同目标 + 两入口同值 | 0 条消息 |
| T23 | 警告级 W1 | 警告 | `opts.warn_alloca_position=true`，构造入口块中部 alloca | `warning: f: entry: …`；`HasErrors()==false` |
| T24 | `-verify-each` 定位肇事 pass | 正例 | `verify_each_test.cc`：注册一个把 `add` 操作数换成悬空值的假 pass | 消息出现在该 pass 之后；`RunOptimizer` 返回非 0 |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/ir/verifier_test.cc（节选；IRBuilder 手搭，无文本解析）
#include "bcc/ir/ir_builder.hh"
#include "bcc/ir/verifier.hh"
#include "gtest/gtest.h"

namespace bcc::ir {
namespace {

TEST(Verifier, PhiMissingPredecessorEntry) {
  IRContext ctx;
  Module m;
  auto* f = m.CreateFunction("f", ctx.GetFunctionType(ctx.GetInt32Type(),
                                                      {ctx.GetInt1Type()}, false),
                             Linkage::kExternal);
  auto* entry = f->AppendBlock(std::make_unique<BasicBlock>("entry"));
  auto* a     = f->AppendBlock(std::make_unique<BasicBlock>("a"));
  auto* b     = f->AppendBlock(std::make_unique<BasicBlock>("b"));
  auto* join  = f->AppendBlock(std::make_unique<BasicBlock>("join"));
  IRBuilder build(ctx);
  build.SetInsertPoint(entry);
  build.CreateCondBr(ctx.GetInt1(true), a, b);          // 常量条件：类型仍需 i1
  build.SetInsertPoint(a); build.CreateBr(join);
  build.SetInsertPoint(b); build.CreateBr(join);
  build.SetInsertPoint(join);
  auto* phi = build.CreatePhi(ctx.GetInt32Type());
  phi->AddIncoming(ctx.GetInt32(1), a);                 // 缺 %b 的入口
  build.CreateRet(phi);

  auto msgs = VerifyModule(m);
  ASSERT_EQ(msgs.size(), 1u);
  EXPECT_NE(msgs[0].find("f: join: phi node has no incoming value for "
                         "predecessor %b"), std::string::npos);
}

TEST(Verifier, ValidCodegenShapePasses) {
  // 入口 alloca + 共享 return + goto 不可达块：全部合法（T21）
  IRContext ctx; Module m;
  auto* f = m.CreateFunction("fwd", ctx.GetFunctionType(
      ctx.GetInt32Type(), {ctx.GetInt32Type()}, false), Linkage::kExternal);
  // …按 codegen_stmt.cc 的 EmitGotoStmt 形态搭块（goto 后匿名块）…
  EXPECT_TRUE(VerifyFunction(*f).empty());
}

}  // namespace
}  // namespace bcc::ir
```

### 7.3 语义等价性验证

- **正例语料**：`tests/unittest/frontend/codegen_test.cc` 的全部样例 + 差分语料
  （`tests/differential/corpus/`，`testing-and-verification.md` §3.3）经 `OptTest::Lower`
  后 `VerifyModule` 为空——这是"codegen 与校验器一致"的回归线（T20）。
- **`-verify-each`**：`verify_each_test.cc` 里一个"故意破坏 IR"的假 pass 必须被报告
  （T24，对齐 LLVM `llvm/test/Other/` 对 verify 的用法思路）；`OptTest::Run` 在管线前后
  都跑 `ir::VerifyModule`（`testing-and-verification.md` §4.1）。
- **LLVM 交叉对照**：bcc `-O0` IR 全量交给 `llvm-as`/`opt -passes=verify`（现有预言机，
  `ir.md` §4）；两者判定应一致——**已知的分歧点**只有 §3.2 的 call 签名（bcc 严）与
  不可达块打印（LLVM 只是文本警告），测试里显式注释。
- 穷举不适用（结构检查，无可求值语义）。

### 7.4 测试文件路径与自动化集成

```
tests/unittest/ir/verifier_test.cc            # T1–T23，加入 bcc_ir_test
tests/unittest/opt/verify_each_test.cc        # T24，加入 bcc_opt_test
tests/regression/opt/verify/                  # 可选：*.c + *.check 固化常见消息
```

接入方式与既有约定一致（`testing-and-verification.md` §5：每个 target 一次
`gtest_discover_tests`；先修复根 `CMakeLists.txt` 的 `enable_testing()`）。

---

## 8. 可观测性设计（Observability）

- **统计量**（`src/opt/verify_pass.cc`）：

  | 统计量 | 含义 |
  |---|---|
  | `verify-NumFunctionsVerified` | 校验过的函数次数（含 `-verify-each` 的每 pass 重复） |
  | `verify-NumMessages` | 产出的消息总数（含警告） |
  | `verify-NumFailures` | 非警告消息的个数（决定退出码） |

- **消息即观测**：每条消息自带 `函数: 块:` 前缀与违规指令的 opcode 摘要，配合
  `-print-before=<pass>`（`observability.md` §6.1）即可定位"哪个 pass 之后出现"：

  ```sh
  $ bcc-cc1 -emit-ir -verify-each -passes='function(mem2reg,simplifycfg)' bad.c
  f: while.cond: phi node has no incoming value for predecessor %entry
  ;（-verify-each 的输出出现在肇事 pass 之后；配合 -print-after-all 得到 IR 快照）
  $ bcc-cc1 -emit-ir -O1 -stats t.c 2>&1 >/dev/null | grep verify
  verify-NumFunctionsVerified  14
  verify-NumMessages            0
  ```

- remark：校验失败不走 `RemarkSink`（它不是优化诊断，是构建失败）；`VerifyReport`
  是唯一通道，驱动负责把消息写到 stderr 并决定退出码。
- `ir-verifier` 与 `-verify-dom-info`/`-verify-loop-info` 的分工：前者校验 IR 本身，
  后两者校验分析结果与 IR 一致（分别见 `cfg-and-dominator-analysis.md` §8、
  `loop-analysis.md` §8）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| M1 校验器骨架 + V1/V2/V8/V9/V10/V13（无需 DominatorTree/Use 的检查） | 无 | `verifier.hh/.cc` | §7.1 T1–T10、T18–T21 通过；codegen 全量语料 0 消息（T20） |
| M2 V3–V7（指令类细节）+ W1 警告 | M1 | 补全 `Verifier` | T4–T7、T23 通过 |
| M3 `ir::DominatorTree` 接入（V11/V12） | `cfg-and-dominator-analysis.md` M1–M2 | `CheckPhi`/`CheckDominance` | T11–T17、T22 通过 |
| M4 V14 Use 链校验（Debug） | `ir-mutation-foundation.md` M1–M3 | `debug_check_use_lists` | 人为绕过 `Use::Set` 的假 pass 触发消息 |
| M5 `VerifierPass` + 注册 + 默认管线收尾 | M1, `pipeline-builder-and-cli.md` B3/B4 | `verify_pass.*`、`pass_registry.cc`、`pipeline.cc` | `-passes='function(simplifycfg,verify)'` 可用；`-disable-verify` 生效 |
| M6 `-verify-each` 驱动接线 | M5, `observability.md` O3 | `instrumentation.cc` 分支 | T24 通过；`bcc-cc1` 退出码非 0；E7（`-disable-verify` 优先）用例通过 |
| M7 接入 ctest + `OptTest` 前后校验 | M5, `testing-and-verification.md` V1/V2 | 测试 target | `ctest --test-dir build -R verifier` 全绿 |

**完成定义**：

1. §7.1 的 T1–T24 全部通过（M3/M4 落地前 T11–T17、T14 相关用例标记 `DISABLED_` 并在
   对应前置文档完成后启用）。
2. 全部 codegen 单元测试样例与差分语料的 `-O0` IR：`VerifyModule` 为空，且同一批 IR
   通过宿主 `llvm-as`（两预言机一致）。
3. `-verify-each` 在任意管线上：合法输入零消息；任何 pass 产生非法 IR 时，
   消息、肇事 pass 名（配合 `-print-after=<pass>`）、非 0 退出码三者齐备。
4. §8 的统计量随 `-stats` 输出且数值自洽（`NumMessages == NumFailures + 警告数`）。

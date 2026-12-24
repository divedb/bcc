# 编译器架构总览：LLVM 与 bcc（Compiler Architecture: LLVM vs bcc）

本文档对比 LLVM/Clang 与 bcc 当前设计的总体架构：主要子系统、在子系统之间承载信息的
内部数据结构、以及划分它们的接口。它是 `docs/llvm_comparison/` 全树的"地图"：
中端各策略文档（`../opt/`）与后端七个 Phase 目录
（`../machine-ir/` … `../mc-layer/`）都以本文的分层结论为公共前提。

**基线声明**：LLVM 引用自 `/home/gc/llvm-project`（24.0.0git，本地构建产物
`build/bin/clang-24`；文中所有文件/类/函数引用均在本文写作时逐条核实）。
bcc 引用自 `main` 分支（commit `5962468` 之后——IR use 链表与 RAUW 已在该提交落地）。

> | 项 | 内容 |
> |---|---|
> | 文档类型 | 总览（架构地图；非策略文档，不适用 9 节模板） |
> | LLVM 参照 | `llvm/lib/IR`、`llvm/include/llvm/IR/{Value.h,Use.h,User.h,PassManager.h,Analysis.h}`、`llvm/lib/Passes/{PassBuilder.cpp,PassBuilderPipelines.cpp}`、`llvm/lib/CodeGen/{TargetPassConfig.cpp,CodeGenTargetMachineImpl.cpp,PrologEpilogInserter.cpp}`、`clang/lib/CodeGen/{CodeGenModule.cpp,CGCall.cpp,BackendUtil.cpp}`、`llvm/lib/MC` |
> | 依赖 | 无（总览层是根） |
> | 被依赖 | `implementation-roadmap.md`、`ir-optimizer-milestones.md`、`../opt/` 全部、后端 7 个 Phase 目录全部 |
> | 优先级 | P0 |
> | 实现状态 | 部分实现（§2.3 所列 use 链表/RAUW 已落地；§3.2 其余差距均为规划项） |

---

## 1. LLVM 的架构（LLVM's architecture）

### 1.1 全景图（The big picture）

LLVM 是围绕统一中间表示组织的**库集合**，而不是一个单体编译器。规范意义上的完整编译器
Clang 只是众多前端之一；同一套后端同时服务 Swift、Rust、Julia 以及数百个更小的前端。

```
           ┌─────────────────────────────────────────────────────┐
           │ clangDriver（选项解析、工具发现、job 编排）           │
           └───────────────────────┬─────────────────────────────┘
                                   ▼ cc1
           ┌─────────────────────────────────────────────────────┐
           │ clang: Lex → Parse → Sema → AST → lib/CodeGen        │
           │       （AST → LLVM IR；只消费语义决策，从不重新推导） │
           └───────────────────────┬─────────────────────────────┘
                                   ▼  llvm::Module（内存中，SSA）
           ┌─────────────────────────────────────────────────────┐
           │ llvm/lib/Passes：PassBuilder + PassBuilderPipelines  │
           │   中端：规范化 + 标量/循环/过程间优化                 │
           └───────────────────────┬─────────────────────────────┘
                                   ▼  仍是 llvm::Module
           ┌─────────────────────────────────────────────────────┐
           │ llvm/lib/CodeGen（目标无关后端）                     │
           │  SelectionDAG 或 GlobalISel → MachineFunction（MIR） │
           │  调度器、寄存器分配、PEI、AsmPrinter                 │
           └───────────────────────┬─────────────────────────────┘
                                   ▼  MCInst 流
           ┌─────────────────────────────────────────────────────┐
           │ llvm/lib/MC：MCStreamer → MCCodeEmitter +            │
           │  MCAsmBackend（relaxation/fixup）→ MCObjectWriter    │
           │  （ELF/Mach-O/COFF/Wasm）——或文本 .s 输出            │
           └─────────────────────────────────────────────────────┘
```

关键分层规则：

- **IR 是契约（the IR is the contract）。** 前端产出 `llvm::Module`，优化器变换它，
  后端消费它。IR 之上的代码对目标一无所知；IR 之下的代码对源语言一无所知。
- **目标描述是数据（target descriptions are data）。**
  `llvm/lib/Target/X86/*.td`（TableGen）生成指令定义、编码、调度模型、调用约定与
  ISel 模式（`X86InstrInfo.td`、`X86InstrArithmetic.td`、`X86CallingConv.td`、
  `X86Schedule.td` 及各微架构的 `X86Sched*.td`，如 `X86SchedHaswell.td`）。
  `llvm/lib/CodeGen` 的通用代码经抽象接口消费这些表：`TargetMachine`、
  `TargetLowering`、`TargetRegisterInfo`、`TargetInstrInfo`、`TargetFrameLowering`、
  `TargetSubtargetInfo`。
- **MC 是独立的汇编/目标文件层。** `llvm/lib/MC` 可以在没有任何编译器的情况下解析
  `.s` 文本、编码指令、应用 fixup、写出 ELF/Mach-O/COFF。后端的 `AsmPrinter`
  （`llvm/lib/CodeGen/AsmPrinter/AsmPrinter.cpp`）只是 `MCStreamer` 的一个客户。

### 1.2 IR 对象模型（`llvm/lib/IR`、`llvm/include/llvm/IR`）

IR 的一切挂在一个类层次上，其核心不变量是**双向的 def–use 信息**：

- `Value`（`llvm/include/llvm/IR/Value.h`）——任何可作为操作数的东西。它拥有一条
  *use 链表*：侵入式 `Use` 对象（`Use.h`）链表，每个引用该值的操作数槽一个。
  `User`（任何有操作数的对象：指令、常量）持有自己的尾随 `Use[]` 数组。这使以下操作
  均为 O(1)："谁在用我"（`use_begin`/`uses()`/`materialized_use_empty`，
  `Value.h:353-370`）、"全部替换为"（`replaceAllUsesWith`，`Value.h:302`——优化器中
  使用频率最高的单一变换原语）、"我死了吗"（`use_empty`）。
- `Instruction`/`User` 把操作数存在与对象一体分配的尾随 `Use` 数组里，因此一条
  双操作数 add 就是一次堆分配加上链表节点本身。操作数只能经 `Use::set` 变更——
  这一条路径同时维护两个方向的链，列表不可能失步。
- 常量与全局唯一化（uniqued）在 `LLVMContextImpl` 拥有的池中
  （`llvm/lib/IR/Constants.cpp`），常量相等即指针相等。常量表达式尽可能急切折叠
  （`llvm/lib/IR/ConstantFold.cpp` 折叠常量表达式；
  `llvm/lib/Analysis/ConstantFolding.cpp` 在给定 `DataLayout` 时折叠指令）。
- `Function`、`BasicBlock`、`Module` 经 `SymbolTableList`（侵入式 ilist + 符号表
  挂钩，`llvm/include/llvm/IR/SymbolTableListTraits.h`）持有其内容，重排与删除廉价，
  迭代器保持有效。
- `IRBuilder`（`llvm/include/llvm/IR/IRBuilder.h`）以 `InstrFolder`（默认
  `ConstantFolder`）为模板参数：*每一个* builder 操作在创建节点前都先做常量折叠和
  显然恒等式化简。只管"照抄"的 codegen 因此天然得到 `-O0` 品质的最小 IR。
- `Verifier`（`llvm/lib/IR/Verifier.cpp`）检查 IR 的结构不变量（phi 支配、终结符
  规则、类型一致），在 `opt`/`llc` 的管线阶段之间（`-verify-each`）、assert 构建中、
  以及前端交接处运行。

bcc 视角的机制展开：use 链表/RAUW 在 bcc IR 中的落地设计见
[../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)；
常量折叠语义见
[../opt/simplify/constant-folding.md](../opt/simplify/constant-folding.md)。

### 1.3 Pass 与分析基础设施（`llvm/lib/Passes`）

New Pass Manager（文档：`llvm/docs/NewPassManager.md`；实现：
`llvm/include/llvm/IR/PassManager.h`、`llvm/include/llvm/IR/Analysis.h`（24.x 起
`PreservedAnalyses` 等定义移入此头）、`llvm/lib/IR/PassManager.cpp`）：

- IR 单元嵌套：Module → (CGSCC) → Function → Loop。每个单元有
  `PassManager<IRUnit>` 与 `AnalysisManager<IRUnit>`，按单元缓存分析结果
  （`DominatorTreeAnalysis` 定义于 `llvm/include/llvm/IR/Dominators.h:241`、
  `LoopAnalysis` 于 `llvm/include/llvm/Analysis/LoopInfo.h:598`、
  `TargetLibraryAnalysis` 于 `TargetLibraryInfo.h:616`、
  `ScalarEvolutionAnalysis` 于 `ScalarEvolution.h:2661`、
  `MemorySSAAnalysis` 于 `MemorySSA.h:930` 等）。
- Pass 是实现 `PreservedAnalyses run(IRUnit&, IRUnitAnalysisManager&, ...)`
  的 `PassInfoMixin` 类型。Pass 返回*它保留的分析集合*；管理器据此失效缓存结果。
  分析结果自身实现 `invalidate()` 以细粒度存活（例如 `DominatorTree` 经
  `DomTreeUpdater`（`llvm/include/llvm/Analysis/DomTreeUpdater.h`）被告知的删边可以
  增量存活；支配树构造器在 `llvm/include/llvm/Support/GenericDomTreeConstruction.h`）。
- **适配器**（`ModuleToFunctionPassAdaptor`，`PassManager.h:887`；
  `FunctionToLoopPassAdaptor`，`LoopPassManager.h:390`；
  `ModuleToPostOrderCGSCCPassAdaptor`，`CGSCCPassManager.h:313`）把低层单元管线嵌进
  高层单元；**代理**（`FunctionAnalysisManagerModuleProxy` 等）跨单元边界暴露分析
  管理器，并有严格规则（内层 pass 只能取已缓存的外层结果，以保证确定性并避免
  二次方重算）。
- `PassBuilder`（`llvm/lib/Passes/PassBuilder.cpp`）构造命名的默认管线；管线本体在
  `PassBuilderPipelines.cpp`（`buildO0DefaultPipeline`、
  `buildModuleSimplificationPipeline`、`buildFunctionSimplificationPipeline`、
  `buildModuleOptimizationPipeline` 等）。扩展点回调让目标与前端无需改 LLVM 即可
  注入 pass。
- `PassInstrumentation`（`llvm/lib/IR/PassInstrumentation.cpp`）+
  `StandardInstrumentations.cpp`（`llvm/lib/Passes/`）提供前后回调：计时
  （`-time-passes`）、pass 间打印（`-print-after-all`）、优化 remark（ORE）。
- **后端**仍经 `TargetPassConfig::addMachinePasses()` 跑一条机器级 pass 序列
  （声明 `llvm/include/llvm/CodeGen/TargetPassConfig.h:325`，实现
  `llvm/lib/CodeGen/TargetPassConfig.cpp:983`；逐阶段展开见
  [../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)）。
  逐目标组装正在迁移到 `CodeGenPassBuilder`（`llvm/include/llvm/Passes/CodeGenPassBuilder.h`、
  `llvm/lib/Target/X86/X86CodeGenPassBuilder.cpp`，配套 `MachinePassManager.h`），
  但机器 pass 本身仍是轻 PM 包装下的 `MachineFunctionPass`。24.x 的机器 pass 命名
  （后端各篇均适用）：PEI = `PEILegacy` + `PEIImpl`
  （`llvm/lib/CodeGen/PrologEpilogInserter.cpp:126/:79`）、寄存器合并 worker =
  `RegisterCoalescer`（`RegisterCoalescer.cpp:83`，legacy 包装
  `RegisterCoalescerLegacy`）、greedy 分配器 = `RAGreedyLegacy`
  （`RegAllocGreedy.cpp:154`）。

机制级展开见 [../opt/infra/pass-manager.md](../opt/infra/pass-manager.md)（概念表）
与 [../opt/infra/pipeline-builder-and-cli.md](../opt/infra/pipeline-builder-and-cli.md)
（文本管线与 CLI）。

### 1.4 前端（Clang）架构

与 bcc 相关，因为 bcc 前端有意克隆它：

- Driver（`clang/lib/Driver`）→ cc1 → Lex（`clang/lib/Lex`）→ Parse
  （`clang/lib/Parse`）→ Sema（`clang/lib/Sema`，类型检查并构建 AST，同时把*隐式
  转换*等决策挂在 AST 上）→ CodeGen（`clang/lib/CodeGen`，单一 AST consumer 产出
  IR：`CodeGenModule` 管整个 TU，`CodeGenFunction` 每函数一个，
  `CodeGenTypes` 记忆化 AST→IR 类型，`CGCall.cpp` 做 ABI lowering）。
- 所有语义决策都在 IR 之前完成：CodeGen 是"翻译 + 摆放"
  （`Address`/`LValue`/`RValue` 包装类在 `clang/lib/CodeGen/CGValue.h` 中携带对齐与
  值类别穿过 lowering）。
- 编译主流程的出口：`clang::emitBackendOutput`
  （`clang/lib/CodeGen/BackendUtil.cpp:1547`）→
  `CodeGenTargetMachineImpl::addPassesToEmitFile`
  （`llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp:222`；24.x 中发射入口由
  `CodeGenTargetMachineImpl`（`llvm/include/llvm/CodeGen/CodeGenTargetMachineImpl.h:24`，
  直接继承 `TargetMachine`）承担——旧资料所指的 `LLVMTargetMachine` 头在 24.x 已并入
  `llvm/include/llvm/Target/TargetMachine.h`）。

### 1.5 MC 层（`llvm/lib/MC`）

- `MCContext`（符号、节），`MCSection`/`MCFragment`（内容是 *fragment*——数据、
  指令、对齐、填充——因此后期 relaxation 只需替换 fragment；24.x 中 `MCFragment`
  类定义在 `llvm/include/llvm/MC/MCSection.h:42`，旧资料所指的 `MCFragment.h`
  已被移除），`MCStreamer`（抽象指令/节 API：对象输出走
  `MCObjectStreamer`（`MCObjectStreamer.h:38`），文本 `.s` 走
  `MCAsmStreamer`（`llvm/include/llvm/MC/MCAsmStreamer.h`；旧资料所称
  `MCTextStreamer` 在 24.x 已不存在）），`MCInst`/`MCOperand`（选择后、编码前的
  指令），`MCCodeEmitter`（TableGen 生成：x86 为
  `llvm/lib/Target/X86/MCTargetDesc/X86MCCodeEmitter.cpp`，做 ModRM/SIB/REX），
  `MCAsmBackend`（fixup 应用 + relaxation，接口见 `MCAsmBackend.h:146/162` 的
  `mayNeedRelaxation`/`relaxInstruction`）→ `MCObjectWriter`
  （`llvm/lib/MC/ELFObjectWriter.cpp`：符号、重定位、节→节索引）。
- 同一套栈支撑 `llvm-mc`、集成汇编（`clang -c foo.s`）与反汇编器。

机制级展开见 [../mc-layer/asm-printer-and-mcinst.md](../mc-layer/asm-printer-and-mcinst.md)
与 [../mc-layer/object-file-emission.md](../mc-layer/object-file-emission.md)。

---

## 2. bcc 的架构（bcc's architecture）

bcc 当前的形态是：前端 + IR 打印器 + 独立汇编器。

```
bcc-cc1 (tools/bcc_cc1.cc)
  FileManager/SourceManager → Preprocessor (lib bcc_pp)
    → Parser + Sema (lib bcc_parse/bcc_sema) → AST (lib bcc_ast)
    → CodeGenModule::EmitTranslationUnit (src/codegen/codegen_module.cc:9)
    → ir::Module (lib bcc_ir)
    → IRPrinter (src/ir/ir_printer.cc) → stdout（合法的 LLVM IR *文本*）
                       │
                       ▼  （外部进程，离线人工对照）
                     llc -filetype=asm → .s (AT&T)
                       │
                       ▼
bcc-as (src/as/, lib bcc_as): Lexer → Parser → Encoder → Sections+Fixups
                       → ElfWriter → ELF64 .o
                       │
                       ▼  （外部进程）
                     系统 cc（链接）
```

仓库内没有任何外部进程调用：`llc` 与系统链接器是*离线人工对照*链路，
`-emit-ir` 的职责到打印文本为止。已有的组件与 LLVM 对应物：

| bcc | LLVM 对应物 | 保真度 |
|---|---|---|
| `basic/`（FileManager、SourceManager、DiagnosticsEngine、行表） | `llvm/Support` + `clang/Basic` | 高——同一批概念、同一 file-ID/sloc 设计 |
| `lex/`、`pp/`（词法器、预处理器、宏展开、头文件搜索、`__has_builtin`、include-guard 优化） | `clang/Lex` | 高 |
| `parse/`、`sema/`、`ast/` | `clang/Parse`、`clang/Sema`、`clang/AST` | 高，仅 C11 |
| `codegen/`（`CodeGenModule`、`CodeGenFunction`、`CodeGenTypes`、`Address`/`LValue`/`RValue`、`ConstantEmitter`） | `clang/CodeGen` | 刻意忠实，缺：SysV 聚合 ABI 分类、varargs、volatile、原子、`long double`、内联汇编、builtins |
| `ir/`（`Module`、`Function`、`BasicBlock`、`Instruction`、`IRContext`、`IRBuilder`、`IRPrinter`；use 链表 + RAUW 见 §2.3） | `llvm/IR` | **结构性克隆，减面向优化器的部分**：仍无 builder 折叠、无 `Verifier`、无 attributes/metadata/debug info、固定 `i1/i8/i16/i32/i64` + `ptr` 类型 |
| — | `llvm/Passes`（中端） | **缺失**（规划中，见 `../opt/`） |
| — | `llvm/CodeGen`（ISel、MIR、RA、调度、PEI） | **缺失**（委托给 `llc`；规划见后端 7 个 Phase 目录） |
| `as/`（`MCContext`、`MCValue`、`Section`+`Fixup`+`AlignPoint`、`SymbolTable`、`Reg`/`RegClass`、`Encoder`、`RelType`/`RelModifier`、`ElfWriter` 写 `Elf64_Ehdr/Shdr/Sym/Rela`） | `llvm/MC` | 中：它是 MC 的*汇编输入*路径（文本 `.s` → ELF），具备 REX/ModRM/SIB 感知编码（`include/bcc/as/register.hh:12-33` 记录 REX 扩展位、legacy 高字节寄存器、spl/bpl 的 REX 前缀要求）、重定位、对齐；无 fragment 模型（relaxation 非增量）、无 COMDAT/DWARF、单一目标格式 |

### 2.1 这意味着什么（What this means concretely）

- bcc 的"后端"是一条*进程边界*：`-emit-ir` 打印文本，`llc` 承担全部
  ISel/调度/RA/PEI/codegen，bcc-as 再把结果重新解析。质量等于 LLVM 的，代价是
  codegen 依赖宿主 LLVM，以及文本往返暴露出的 C 特性缺口（IR 子集必须保持
  恰好合法的 LLVM）。
- 因为 lowering 面向 LLVM 的 IR 语义，若干 ABI 项被推给了"LLVM 会做"：
  varargs（`...` 调用 lower 成 IR varargs 调用并依赖 `llc`；bcc 自己的
  `<stdarg.h>` 无法定义 `va_start`）、聚合传参（codegen 刻意跳过分类）、
  `long double`（降级为 `double`）。代码形态上，codegen 产出 clang-`-O0` 形状：
  每个局部/参数一个入口 `alloca`，`retval` alloca + ReturnBlock 漏斗
  （`src/codegen/codegen_function.cc:21`）。

### 2.2 值得保留的强项（Strengths worth keeping）

- 形状对齐 Clang 的前端把所有语义决策留在 Sema，使任何未来后端的工作量最小——
  这正是 Clang CodeGen 无需复查的原因。
- `IRContext` 唯一化 + 指针相等即类型/常量相等（`include/bcc/ir/ir_context.hh`）
  正是 `LLVMContext` 的模型；pass 一出现立刻获益。
- 文本 LLVM IR 提供了*免费的差分预言机*：每个阶段都可以把输出喂给真 LLVM 编译执行
  来验证。这仍是原生后端各阶段出现时的骨干测试策略（比较 bcc 产出的 `.o` 与
  `llc` 产出的 `.o`）。
- `as/` 已经编码了 x86 最难啃的部分（REX/ModRM/SIB、rip 相对、重定位）——原生后端
  应该瞄准它的 `Section`/`Fixup`/`ElfWriter` 层，而不是重造。

### 2.3 现状更新：use 链表与 RAUW 已落地（commit `5962468`）

旧版本文档把"无 use 链表"列为头号差距。该差距已在 commit `5962468`
（"Add IR use lists with RAUW (optimizer Step 0.1)"）消除，全部 643 个既有测试保持绿：

| 内容 | 位置 |
|---|---|
| `Use` 节点（`GetUser`/`GetOperandIndex`/`Get`/`Set`，单一变更路径） | `include/bcc/ir/use.hh`（新文件，73 行） |
| `Value` 侧公开 API：`UseEmpty`/`UseBegin`/`ReplaceAllUsesWith`；侵入式 `use_list_`（`mutable`，与 LLVM 同理由——操作数是 `const Value*`） | `include/bcc/ir/value.hh:65-77`、`:90` |
| RAUW 实现：不断取链头排水（`Use::Set` 摘链同时换值）+ 类型兼容断言（分支目标两槽 null-type 放行） | `src/ir/value.cc:26` |
| `Instruction` 操作数改为 `std::vector<Use>`（`Use` 序 == 操作数序）；`AddOperand`/`SetOperand` 经 `Use::Set` 维护双向边 | `include/bcc/ir/instruction.hh:118-126`、`src/ir/instruction.cc` |
| `Module` 析构逐函数 `DropAllReferences()`，保证析构序安全 | `include/bcc/ir/module.hh:28` |
| 单测 7 例（RAUW 改写 load 指针、块重定向、析构摘链等），目标 `bcc_ir_test` | `tests/unittest/ir/use_list_test.cc`（220 行）、`tests/CMakeLists.txt:70` |

这一步对应 LLVM 的 `Use`/`User`/`replaceAllUsesWith` 模型（§1.2），
设计全文见 [../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)。

---

## 3. 详细对比（Detailed comparison）

### 3.1 bcc 与 LLVM 匹配之处（Where bcc matches LLVM）

1. **以 IR 为缝的分层库。** `bcc_ir` 既不依赖 AST 也不依赖目标
   （`src/CMakeLists.txt` 镜像了 `llvm/IR ↔ clang/AST` 的切分）。这是全项目最重要的
   一个架构决策，而且它已经做对了。
2. **Context 拥有的唯一化。** `IRContext`（类型、常量）≈ `LLVMContextImpl`；
   `ASTContext` ≈ Clang 的。按指针判等是所有 LLVM pass 假设的不变量。
3. **经 builder 的构建**，带插入点（`include/bcc/ir/ir_builder.hh`），
   对应 `IRBuilder` 减折叠。
4. **Value/Instruction/Constant 类切分与 opcode 枚举**——`Value::ValueTy`/
   `Instruction` 的缩减克隆（`include/bcc/ir/instruction.hh:16-64` 共约 41 个
   opcode；cast 区间 `kTrunc..kIntToPtr`，`instruction.hh:107`）。
5. **带源位置的诊断基础设施**，严重级别、选项（`basic/`），对应
   `clang/Basic/Diagnostics*`。

### 3.2 bcc 的差距（按后果排序，Where bcc diverges）

| # | 差距 | bcc 缺的 LLVM 机制 | 后果 | 状态 |
|---|-----|--------------------------|-------------|---|
| 1 | ~~`Value` 无 use 链表~~ | `Use`/`User` 侵入式链表、`replaceAllUsesWith`、`use_empty` | 无写变换 pass 的可能：每个优化都需要"找使用者"与"替换定义" | **已落地**（`5962468`，见 §2.3） |
| 2 | 无 pass/分析基础设施 | `PassManager`/`AnalysisManager`/`PreservedAnalyses`（`Analysis.h`、`PassManager.h`） | 优化无处安放：无缓存、无失效纪律 | 规划：[../opt/infra/pass-manager.md](../opt/infra/pass-manager.md) |
| 3 | 无 IR verifier | `llvm/lib/IR/Verifier.cpp` | 结构性 bug 远离成因暴露；对 clang 的差分测试只在执行期抓到 miscompile | 规划：[../opt/infra/ir-verifier.md](../opt/infra/ir-verifier.md) |
| 4 | 无中端 pass | `PassBuilderPipelines.cpp` 各管线 | `-emit-ir` 产出是 clang-`-O0` 形状：每个局部都是 `alloca`/`load`/`store`（`codegen_function.cc:21` 的 `%retval` 模式），一切冗余保留 | 规划：[ir-optimizer-milestones.md](ir-optimizer-milestones.md) |
| 5 | 无原生后端（ISel/RA/PEI/MC 发射） | `llvm/lib/CodeGen` + 各目标目录 | 硬依赖宿主 `llc`；varargs、聚合 ABI、`long double` 即使原则上也无法做对，因为决策被委托了 | 规划：`../machine-ir/` … `../frame-lowering/` 七个 Phase 目录 |
| 6 | builder 不折叠 | `IRBuilder` + `ConstantFolder` | 连 `1+2`、`x*1`、`x+0` 这类平凡常量都物化成指令 | 规划：[../opt/simplify/constant-folding.md](../opt/simplify/constant-folding.md) |
| 7 | `as/` 无 fragment/relaxation 模型 | `MCFragment`（`MCSection.h:42`）、`MCAsmBackend::relaxInstruction` | 编码在解析期定死（分支位移量选择、超出 `AlignPoint` 的对齐 nop 填充） | 规划：[../mc-layer/bcc-assembler-vs-llvm-mc.md](../mc-layer/bcc-assembler-vs-llvm-mc.md) |
| 8 | IR 无 attributes/metadata | `Attribute`、TBAA metadata、`!dbg` | 无 `nofree`/`willreturn` 类事实、无别名精度、无调试信息——今天都无关，优化器出现后都是承重墙 | 规划：[../opt/infra/ir-extensions-roadmap.md](../opt/infra/ir-extensions-roadmap.md) |
| 9 | 单目标概念硬编码（AST 布局与头文件中的 SysV x86-64） | `TargetMachine`/`Triple`/`DataLayout` | 单目标下没问题；原生后端落地时变成摩擦（建议保持"单目标"，但把决策集中到一处 `TargetInfo` 缝） | 规划：[../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md) |

### 3.3 哲学差异（Philosophical differences）

- LLVM 为*多客户*优化：每一层都是带稳定文本/二进制格式（`.ll`、`.bc`、MIR、MC）的
  库。bcc 为*可学习性与可差分测试性*优化：唯一格式是打印出的 `.ll`。这个取舍应该
  保留——即使原生后端也应当有可打印形式（MIR 式），纯粹为了测试而非工具。
- LLVM 用 TableGen 集中目标事实；bcc 把目标事实编码在 C++ 里
  （`include/bcc/as/register.hh`、AST 布局）。单目标时 C++ 表更简单；采纳
  TableGen 式的"描述与算法分离"这一*概念*，而不采纳 TableGen 本身
  （详见 [../instruction-selection/tablegen-target-description.md](../instruction-selection/tablegen-target-description.md)）。

---

## 4. 采纳顺序（What to adopt, in what order）

其余文档逐领域展开。架构上，能解锁其余一切的采纳按此序：

1. **use 链表 + RAUW + `DropAllReferences`**（`bcc::ir::Value` 上）。每个 pass 的
   前置条件。适中、自包含的变更：侵入操作数数组的 `Use` 节点。
   **状态：已完成**（commit `5962468`）；设计与实现细节见
   [../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)。
2. **一个 `Verifier`**，检查打印 IR 的不变量集，配一份非法 IR 单测语料。便宜、
   永久的保险。见 [../opt/infra/ir-verifier.md](../opt/infra/ir-verifier.md)。
3. **一个最小 pass 管理器**：函数粒度、同步失效（"pass X 除 DominatorTree 外什么都不
   保留"）——`PreservedAnalyses` 的 100 行本质。见
   [../opt/infra/pass-manager.md](../opt/infra/pass-manager.md)。
4. **后端之前的 `TargetInfo` 缝**：一个类集中 x86-64 事实（寄存器集取自
   `include/bcc/as/register.hh`、调用约定、类型尺寸），让 `MachineFunction` 层从
   一处取事实——正如 `TargetLowering`+`TargetRegisterInfo` 服务 LLVM 的通用
   CodeGen。见 [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)。
5. **统一发射**：保留 `as/` 的 `Section`/`Fixup`/`ElfWriter` 作为未来
   `MachineInstr → 编码` 路径的目标写出层；加 `MCInst` 等价的间接层（编码器消费
   指令值而非解析器操作数），使同一编码器同时服务文本 `.s` 输入与编译器内部输入。
   见 [../mc-layer/asm-printer-and-mcinst.md](../mc-layer/asm-printer-and-mcinst.md)
   与 [../mc-layer/object-file-emission.md](../mc-layer/object-file-emission.md)。

执行计划（里程碑与规模估计）见
[implementation-roadmap.md](implementation-roadmap.md)。

## 5. 风险与取舍（Risks and trade-offs）

- **范围纪律。** LLVM 的通用性（CGSCC、代理、TableGen、插件）为多客户而存在；
  bcc 应该复制*机制*而非表面积。路线图采用的经验法则：只有当第二个具体消费者出现时
  才采纳一个机制。
- **差分测试必须演进，不能中断。** clang-diff 回归 runner 与"用 clang 执行 `.ll`"
  的方法论仍是每个新 pass 的验收门；每个 pass 额外获得前后 IR 夹具（FileCheck-lite，
  见 [implementation-roadmap.md](implementation-roadmap.md) 的跨里程碑测试策略）。
- **进程边界移除**（原生后端）改变失败模式：miscompile 不再被 LLVM 吸收。路线图把
  正确性基础设施（verifier、MIR 打印、对 `llc` 的目标级 diff）排在后端接管任何构造
  *之前*。

## 6. 架构级测试与验收（Testing and success criteria）

- 每个新层获得：单测、一个打印器（IR 或 MIR）、一个差分预言机。成功 = 该层启用后
  预言机仍全绿，外加层专属指标（优化器的指令数增减、后端对 `llc` 的目标 diff 率）。
- 既有套件（gtest 643 例：basic 19 / lex 89 / pp 358 / as 17 / frontend 153 /
  ir 7；PP/词法 clang-diff 回归语料在 `tests/regression/lexer`、
  `tests/regression/preprocessor`；`as/` 金字节对 `llvm-mc`；执行 oracle 用
  clang 编译执行 emitted `.ll`）必须全程保持绿——它们是路线图赖以成立的回归骨干。

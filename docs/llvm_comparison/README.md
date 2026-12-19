# bcc LLVM 对照技术文档总索引（中端优化器 + 后端编译阶段）

> 本目录是 bcc 的 **LLVM 对照设计文档体系**：以 LLVM 为蓝本，逐个阶段/逐个策略给出
> 原理、LLVM 实现（以本地源码为依据）、基于 bcc 真实代码的落地方案、API、文件变更、
> 命令行、测试、可观测性与实施计划。目标是让开发者仅凭文档就能独立完成每一个组件的
> 实现、集成、测试与效果验证。体系分两大部分：
>
> - **中端优化器**（`opt/`）：IR 层的分析与变换 pass（20 篇已就位，索引见 §3）。
> - **后端编译阶段**（B0–B6 七个 Phase 目录）：机器 IR 层、指令选择、指令调度、
>   寄存器分配、栈帧与调用约定、机器级优化、MC 层与发射（§0 总览）。

**版本基线**（两套并存，每篇文档头部自声明）：

- `opt/` 中端体系：LLVM **23.1.x**（分支 `release/23.x`；`opt --version` 实测
  `23.1.8`）。所有 `opt/` 文档的路径、选项与管线位置以该版本为准；与其他版本的
  差异见 §6。
- 后端 B0–B6 Phase 目录：本地源码树 `/home/gc/llvm-project`（**24.0.0git**，
  构建产物 `build/bin/clang-24`）。所有路径、类名与行号按该树逐条核实——
  与常见旧资料的差异（PEI 类名、coalescer 更名、`MCFragment` 移动等）见 §6
  后端差异表。

**bcc 基线**：仓库 `main` 分支（commit `5962468`——IR use 链表/RAUW“优化器
Step 0.1”已在该提交落地，`tests/unittest/ir/use_list_test.cc` 7 例绿）。

**状态说明**：本体系为设计文档体系，除已标注者外全部组件为“未实现（设计稿）”。
当前已实现：IR use 链表/RAUW（`include/bcc/ir/use.hh`，`5962468`）与独立汇编器
`src/as/`（x86-64 AT&T→ELF64，对照分析见
[`mc-layer/bcc-assembler-vs-llvm-mc.md`](mc-layer/bcc-assembler-vs-llvm-mc.md)）。
⏳ 标记的文档已列入计划、尚在撰写中。

---

## 0. 目录结构与后端 Phase 总览（Backend Phases）

```text
docs/llvm_comparison/
├── README.md               # 本文（总索引）
├── overview/               # 总览：架构对比 / 实施路线图（M0–M7）/ 中端里程碑
├── opt/                    # 中端优化器设计文档（20 篇，索引见 §3）
├── machine-ir/             # B0 机器 IR 层与机器 Pass 管线（M3）
├── instruction-selection/  # B1 指令选择（M3）
├── instruction-scheduling/# B2 指令调度（M6 可选）
├── register-allocation/    # B3 寄存器分配（M4/M5）
├── frame-lowering/         # B4 栈帧/序言尾声与调用约定（M4）
├── machine-optimization/   # B5 机器级优化（M6）
└── mc-layer/               # B6 MC 层：发射/目标文件/汇编器对照（M3+）
```

### 0.1 后端管线全景（对应 `llvm/lib/CodeGen/TargetPassConfig.cpp`）

LLVM 后端的机器 pass 顺序（O1+ 优化路径：`addISelPasses` → `addMachinePasses`，
24.0.0git 实测行号见 [`machine-ir/machine-pass-pipeline.md`](machine-ir/machine-pass-pipeline.md)），
标注各 Phase 目录的覆盖范围：

```text
LLVM IR
  └─[addISelPasses：IR 级准备 + 指令选择]────────────── B1 instruction-selection/
       GlobalISel：IRTranslator→Legalizer→RegBankSelect→InstructionSelect
       （失败回退 SDAG；-O0 走 FastISel）
MachineFunction（MIR，数据模型由 B0 定义）
  └─[addMachineSSAOptimization] 机器 SSA 优化───────── B5 machine-optimization/
       （EarlyTailDup/OptimizePHIs/StackColoring/DeadMachineInstrElim/
        MachineLICM/MachineCSE/MachineSink/PeepholeOptimizer）
  └─[addOptimizedRegAlloc]─────────────────────────── B3 register-allocation/
       LiveIntervals → PHIElimination → TwoAddress → RegisterCoalescer
       → [pre-RA MachineScheduler] → RA（RAGreedy） → VirtRegRewriter
       → StackSlotColoring → MachineCopyPropagation → MachineLICM
  └─ ShrinkWrap → PEI（序言/尾声/帧布局/帧索引替换）──── B4 frame-lowering/
  └─[addMachineLateOptimization]────────────────────── B5
       BranchFolder（尾部合并）/ TailDuplicate / CopyPropagation
  └─ ExpandPostRAPseudos → [post-RA 调度器]──────────── B2 instruction-scheduling/
  └─ MachineBlockPlacement（布局）──────────────────── B5
  └─[addPreEmitPass/addPreEmitPass2]
  └─ AsmPrinter → MCInst → MCStreamer（文本 .s 或 ELF .o） B6 mc-layer/
```

`-O0` 走 `addFastRegAlloc`（`RegAllocFast` 块局部分配；无 LiveIntervals/合并器），
机器优化大部分缺席——LLVM 自己的 `-O0` 也是“选择后基本直发”，这是 bcc 默认
程序序发射（`llc -O0` 行为）的对照依据。

### 0.2 B0–B6 目录索引

| Phase | 目录 | 主题文档（README + 主题篇） | 优先级 | 里程碑 |
|---|---|---|---|---|
| B0 | [`machine-ir/`](machine-ir/README.md) | [`machine-ir-data-model.md`](machine-ir/machine-ir-data-model.md)（MachineFunction/MBB/MachineInstr/MachineOperand/MCInstrDesc/MachineRegisterInfo/伪指令/MIR 文本格式）；[`machine-pass-pipeline.md`](machine-ir/machine-pass-pipeline.md)（addMachinePasses 全顺序/MachineFunctionPass/注册表/驱动） | P0 | M3 |
| B1 | [`instruction-selection/`](instruction-selection/README.md) | [`selectiondag-route.md`](instruction-selection/selectiondag-route.md)；[`globalisel-and-fastisel.md`](instruction-selection/globalisel-and-fastisel.md)；[`tablegen-target-description.md`](instruction-selection/tablegen-target-description.md)；[`bcc-staged-selector.md`](instruction-selection/bcc-staged-selector.md)（分阶段选择器：GenericLower→Legalize→地址成形→Select） | P0 | M3 |
| B2 | [`instruction-scheduling/`](instruction-scheduling/README.md) | [`llvm-scheduling-framework.md`](instruction-scheduling/llvm-scheduling-framework.md)（三插入点/依赖图/策略与执行器分离/MCSchedModel）；[`bcc-post-ra-scheduler.md`](instruction-scheduling/bcc-post-ra-scheduler.md)（Sched-M，含负结果条款） | 框架 P1 / Sched-M P3 | M6 可选 |
| B3 | [`register-allocation/`](register-allocation/README.md) | [`liveness-and-coalescing.md`](register-allocation/liveness-and-coalescing.md)（SlotIndexes/LiveIntervals/LiveRegMatrix；PHI 消除/TwoAddress/Coalescer）；[`llvm-regalloc-allocators.md`](register-allocation/llvm-regalloc-allocators.md)（fast/basic/greedy + 重写 + 栈着色）；[`bcc-regalloc-design.md`](register-allocation/bcc-regalloc-design.md)（RA-1/RA-2/RA-3 三阶段） | liveness P0 / design P0 / allocators P1 | M4/M5 |
| B4 | [`frame-lowering/`](frame-lowering/README.md) | [`prologue-epilogue-and-stack-frame.md`](frame-lowering/prologue-epilogue-and-stack-frame.md)（PEI/帧布局/栈着色/清道夫/ShrinkWrap）；[`calling-conventions-sysv.md`](frame-lowering/calling-conventions-sysv.md)（SysV 分类器完整规约 + bcc 设计） | P0 | M4 |
| B5 | [`machine-optimization/`](machine-optimization/README.md) | [`post-ra-machine-passes.md`](machine-optimization/post-ra-machine-passes.md)（pre-RA SSA 段 + post-RA + 布局的逐 pass 全景）；[`bcc-machine-peephole.md`](machine-optimization/bcc-machine-peephole.md)（M6 窥孔规则集） | P2 | M6 |
| B6 | [`mc-layer/`](mc-layer/README.md) | [`asm-printer-and-mcinst.md`](mc-layer/asm-printer-and-mcinst.md)（AsmPrinter/X86MCInstLower/MCInst/文本与对象双流）；[`object-file-emission.md`](mc-layer/object-file-emission.md)（MCAssembler/layout/编码器/ELF 写出）；[`bcc-assembler-vs-llvm-mc.md`](mc-layer/bcc-assembler-vs-llvm-mc.md)（bcc `as/` vs MC 逐组件对照——**已实现-对照分析**） | P0/P1 | M3 发射 |

每个 Phase 目录的 README 给出：阶段定位与设计目标、核心算法总览（每篇主题文档
一段）、本目录文档索引、前置后继关系。主题文档统一为 9 节模板（第 1 节为
“阶段原理（Phase Overview）”，见 §1）。

### 0.3 里程碑（M0–M7）与文档映射

| 里程碑 | 内容 | 文档 |
|---|---|---|
| M0 | IR 变更基础（**use 链表/RAUW 已完成**：`5962468`；verifier/folder/CFG 工具为设计稿） | [`opt/infra/ir-mutation-foundation.md`](opt/infra/ir-mutation-foundation.md)、[`opt/infra/ir-verifier.md`](opt/infra/ir-verifier.md)、[`opt/simplify/constant-folding.md`](opt/simplify/constant-folding.md)；路线 [`overview/ir-optimizer-milestones.md`](overview/ir-optimizer-milestones.md) |
| M1 | Pass 管理器 + 首批标量管线 | [`opt/infra/pass-manager.md`](opt/infra/pass-manager.md)、[`opt/infra/cfg-and-dominator-analysis.md`](opt/infra/cfg-and-dominator-analysis.md)、[`opt/ssa/promote-memory-to-register-mem2reg.md`](opt/ssa/promote-memory-to-register-mem2reg.md) 等（⏳ 其余见 §3 各表） |
| M2 | 前端 ABI（预定义宏、varargs） | [`overview/implementation-roadmap.md`](overview/implementation-roadmap.md) M2 节 |
| M3 | 机器 IR 层 + 原生指令选择（规划 `include/bcc/mi/`） | B0 全部、B1 全部、B6 发射侧 |
| M4 | RA-1 块局部分配 + PEI-lite（首个全原生 TU） | [`register-allocation/bcc-regalloc-design.md`](register-allocation/bcc-regalloc-design.md)、B4 两篇 |
| M5 | 全局 RA（线性扫描 → greedy-lite）+ 合并 | [`register-allocation/liveness-and-coalescing.md`](register-allocation/liveness-and-coalescing.md)、[`register-allocation/bcc-regalloc-design.md`](register-allocation/bcc-regalloc-design.md) |
| M6 | 机器窥孔 + 可选 post-RA 调度（**负结果可接受**） | B5 两篇、[`instruction-scheduling/bcc-post-ra-scheduler.md`](instruction-scheduling/bcc-post-ra-scheduler.md) |
| M7 | 后端解锁的 IR 级升级（延伸） | [`overview/ir-optimizer-milestones.md`](overview/ir-optimizer-milestones.md) §5 延后清单 |

### 0.4 已实现的 bcc 组件（与后端文档的关系）

| 已实现组件 | 位置 | 在后端文档中的角色 |
|---|---|---|
| IR use 链表/RAUW（Step 0.1） | `include/bcc/ir/use.hh`、`src/ir/value.cc`（`5962468`，7 例测试绿） | 中端全部 pass 的地基（[`opt/infra/ir-mutation-foundation.md`](opt/infra/ir-mutation-foundation.md)）；[`overview/compiler-architecture.md`](overview/compiler-architecture.md) §2.3 有完成态快照 |
| 独立汇编器 `as/`（x86-64 AT&T→ELF64） | `src/as/`（`Lexer`/`Parser`/`Encoder`/`MCContext`/`ElfWriter`，~2.5k 行；`encoder.cc` ~860 行） | 发射层的直接复用对象：B0 的 `MachineInstr`→`Encoder::EncodeMI` 桥接规划于 `as/` 之上；B6 的 [`bcc-assembler-vs-llvm-mc.md`](mc-layer/bcc-assembler-vs-llvm-mc.md) 逐组件对照（`Encoder`↔`MCCodeEmitter`、`MCContext`↔`MCContext`+`MCAssembler`、`Fixup`↔`MCFixup`、`ElfWriter`↔`ELFObjectWriter`），金字节对 `llvm-mc` 验证 |

---

## 1. 怎样使用这套文档

| 你想做什么 | 从哪里开始 |
|---|---|
| 了解整体架构、目录、Pass 契约、正确性红线 | [`opt/infra/optimizer-architecture.md`](opt/infra/optimizer-architecture.md) |
| 实现某个优化 | 找到 §3 对应行 → 读该文档 §1–§3 → 读它“依赖”列指向的文档 → 按 §9 的任务表开工 |
| 知道某个优化在 `-O1/-O2/-O3` 里跑不跑 | §3 各表的“级别”列（以 LLVM 23.1.8 的 `opt -print-pipeline-passes` 实测为准） |
| 验证优化是否生效、为什么没生效 | 每篇文档 §8；通用设施见 [`opt/infra/observability.md`](opt/infra/observability.md) |
| 写测试 | 每篇文档 §7；通用夹具见 [`opt/infra/testing-and-verification.md`](opt/infra/testing-and-verification.md) |
| 确认没有遗漏某个 LLVM pass | 附录 B：`PassRegistry.def` 中全部 374 个变换类条目的归属核对表 |
| 确认 IR 缺什么能力、阻塞了哪些优化 | [`opt/infra/ir-extensions-roadmap.md`](opt/infra/ir-extensions-roadmap.md) |
| 实现或了解后端某个阶段（机器 IR 层、指令选择、调度、寄存器分配、栈帧、机器优化、MC 发射） | §0 找到对应 Phase 目录 → 读其 README → 主题文档 §1–§2 → 按 §9 任务表开工 |

每篇优化文档统一为 9 节（标题逐字一致）：

```text
1. 优化原理（Optimization Overview）            目标/原理/触发条件与限制/前后 IR/时间·性能·体积影响
2. LLVM 实现分析（LLVM Implementation）        pass 名与源码路径/算法与数据结构/执行流程/依赖/管线位置
3. 当前项目的实现方案（Implementation Design） 现状可复用与需新增/与 LLVM 的取舍/算法流程/伪代码/难点与风险
4. 数据结构与 Class API 设计                   完整 C++ 定义/所有权与生命周期/调用关系/使用示例
5. 文件变更清单（File Changes）                新增/修改/删除的完整路径与原因/集成与构建变更
6. 命令行选项（Command-Line Options）          opt 与 clang 用法/与 O0–O3·Os·Oz 的关系/bcc 的选项
7. 测试与验证方案（Testing & Verification）    测试矩阵/测试代码/语义等价性/路径与自动化
8. 可观测性设计（Observability）               统计量/remark/观测命令与预期输出
9. 实施计划与验收标准                          任务拆分/依赖/交付物/验收
```

基础设施与分析文档（A 类）使用同构的 9 节（第 1 节为“用途与原理”），因为它们同样要被实现、测试与观测。

后端 Phase 目录（B0–B6，见 §0）的主题文档同样为 9 节，第 1 节为“1. 阶段原理（Phase Overview）”；
每个 Phase 目录另有一篇 README（阶段定位/算法总览/目录索引/前置后继）。唯一例外是
[`mc-layer/bcc-assembler-vs-llvm-mc.md`](mc-layer/bcc-assembler-vs-llvm-mc.md)——它对照的是**已实现**的
`src/as/`，实现状态为“已实现-对照分析”。后端文档的 LLVM 分析一律以本地
24.0.0git 源码为依据（与旧资料的差异见 §6 后端差异表）。

### 优先级定义

| 优先级 | 含义 |
|---|---|
| P0 | 优化器可用性的最低要求：没有它们其余优化无从谈起。 |
| P1 | `-O1`/`-O2` 默认管线的核心成员，收益明确。 |
| P2 | 增强性优化：收益依赖代码形态，或需要更多分析基础设施。 |
| P3 | 低价值、不在 LLVM 默认管线、或依赖 bcc 暂缺的基础设施（剖面/guard/intrinsic/后端）。 |

## 2. 分类与适用性判定

**组织原则**：一个优化策略一个文件，而不是一个 pass 一个文件——SimplifyCFG 拆成 7 个子策略文档、
InstCombine 拆成 5 个，因为它们各自内部是十几种到数千条彼此独立的变换；反过来 `loop-unroll` 与
`loop-unroll-full`、`gvn` 与 `newgvn` 这类“同一策略的多个入口”合并在一篇。

**适用性判定**（依据 `opt/infra/optimizer-architecture.md` §3.2 的 24 条已核实事实）：

| 判定 | 条件 | 处理 |
|---|---|---|
| 适用 | 只需 bcc IR 现有的指令/类型（标量整数、FP、指针、数组/结构体、CFG）即可表达与实现 | 完整设计文档（B–I 类） |
| 适用但被 IR 缺口阻塞 | 需要 `volatile` 标志、函数属性、`nsw` 等尚不存在的信息 | 完整设计文档，并把该扩展列为**硬前置**（见 `opt/infra/ir-extensions-roadmap.md`） |
| 暂不适用 | 需要向量类型、intrinsic、metadata、剖面、guard、异常处理、GC 等基础设施 | 不写设计文档；在 §3 的 J/K/M 表中登记并写明原因与解除条件 |
| 非优化 | IR 降低、管线工具、打印/校验 | 在 L 表登记 |
| 后端 | MachineFunction 层 | 由后端 7 个 Phase 目录覆盖（§0）；N 表登记 |

## 3. 优化索引

### 3.A 类 A：基础设施与分析

优化器骨架与分析 pass：不是优化本身，但每个优化都依赖它们。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| [`CFG 遍历、DominatorTree、DomTreeUpdater、支配边界`](opt/infra/cfg-and-dominator-analysis.md) | `domtree / domfrontier / postdomtree` | — | ir-mutation-foundation | P0 | 分析 |
| [`IR 能力缺口与扩展路线`](opt/infra/ir-extensions-roadmap.md) | `—` | — | ir-mutation-foundation | P0 | 基础设施（缺口登记） |
| [`IR 变更基础（Use 链表、RAUW、增删改）`](opt/infra/ir-mutation-foundation.md) | `—（llvm::Use / Value::replaceAllUsesWith）` | — | — | P0 | 基础设施 |
| [`IR 校验器`](opt/infra/ir-verifier.md) | `verify` | — | ir-mutation-foundation | P0 | 基础设施（分析类） |
| [`可观测性（IR 打印、统计、remark、计时）`](opt/infra/observability.md) | `—（StandardInstrumentations）` | — | pass-manager | P0 | 基础设施 |
| [`优化器架构总览`](opt/infra/optimizer-architecture.md) | `—` | — | — | P0 | 基础设施（总览） |
| [`Pass 管理器与分析管理器`](opt/infra/pass-manager.md) | `—（llvm::PassManager / AnalysisManager）` | — | ir-mutation-foundation | P0 | 基础设施 |
| [`管线构建、文本管线语法与命令行`](opt/infra/pipeline-builder-and-cli.md) | `—（PassBuilder / PassRegistry.def）` | — | pass-manager | P0 | 基础设施 |
| [`测试与验证（OptTest、FileCheck-lite、差分执行）`](opt/infra/testing-and-verification.md) | `—（lit / FileCheck）` | — | pass-manager, pipeline-builder-and-cli, ir-verifier | P0 | 基础设施 |
| [`别名分析、逃逸分析与 MemorySSA`](opt/infra/alias-analysis-and-memoryssa.md) | `aa / memoryssa / memdep` | — | cfg-and-dominator-analysis, ir-extensions-roadmap §3.2 | P1 | 分析 |
| [`调用图、SCC 迭代与函数属性`](opt/infra/call-graph-and-function-attributes.md) | `callgraph / function-attrs` | — | ir-extensions-roadmap §3.3 | P1 | 分析 |
| [`LoopInfo、LoopSimplify、LCSSA`](opt/infra/loop-analysis.md) | `loops / loop-simplify / lcssa` | — | cfg-and-dominator-analysis | P1 | 分析 |
| [`值跟踪（KnownBits）与 DemandedBits`](opt/infra/value-tracking.md) | `demanded-bits（及 ValueTracking 库）` | — | instruction-simplification-instsimplify | P1 | 分析 |
| [`标量演化分析（SCEV）`](opt/infra/scalar-evolution.md) | `scalar-evolution` | — | loop-analysis, cfg-and-dominator-analysis, value-tracking | P2 | 分析 |
| [`惰性值信息（LVI）与 PredicateInfo`](opt/infra/lazy-value-info.md) | `lazy-value-info / predicate-info` | — | cfg-and-dominator-analysis, value-tracking | P3 | 分析 |

### 3.B 类 B：化简与常量传播

用代数等价规则缩短指令序列、把常量沿着控制流传播。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| [`常量折叠`](opt/simplify/constant-folding.md) ⏳ | `（无独立 pass）ConstantFold / ConstantFolding` | 所有级别（IRBuilder 折叠 + 随 instsimplify/instcombine） | ir-mutation-foundation | P0 | 共享机制（被多数 pass 使用） |
| `指令化简` ⏳ | `instsimplify` | O1+ | constant-folding, cfg-and-dominator-analysis | P0 | 独立 pass |
| `稀疏条件常量传播` ⏳ | `sccp` | O1+ | pass-manager, constant-folding, domtree, domfrontier, loop-analysis | P0 | 独立 pass |
| [`指令合并：类型转换`](opt/simplify/instruction-combining-casts.md) ⏳ | `instcombine（InstCombineCasts.cpp）` | O1+ | instruction-combining-instcombine | P1 | 宿主 instcombine 的子策略 |
| `指令合并：比较与布尔逻辑` ⏳ | `instcombine（InstCombineCompares.cpp）` | O1+ | instruction-combining-instcombine | P1 | 宿主 instcombine 的子策略 |
| `指令合并（驱动框架与整数/位运算）` ⏳ | `instcombine` | O1+ | instruction-simplification-instsimplify, value-tracking, constant-folding | P1 | 独立 pass（内含数千条子策略） |
| `指令合并：访存、alloca 与 GEP` ⏳ | `instcombine（InstCombineLoadStoreAlloca.cpp）` | O1+ | instruction-combining-instcombine, alias-analysis-and-memoryssa | P1 | 宿主 instcombine 的子策略 |
| `过程间常量传播与函数特化` ⏳ | `ipsccp` | O1+ | sparse-conditional-constant-propagation-sccp, call-graph-and-function-attributes | P1 | 独立 pass（模块级） |
| `常量合并` ⏳ | `constmerge` | O1+ | pass-manager | P2 | 独立 pass（模块级） |
| `浮点到整数转换` ⏳ | `float2int` | O1+ | constant-folding | P2 | 独立 pass |
| `指令合并：phi 节点` ⏳ | `instcombine（InstCombinePHI.cpp）` | O1+ | instruction-combining-instcombine | P2 | 宿主 instcombine 的子策略 |
| `直线强度削减` ⏳ | `slsr` | 不在默认管线（23.x 实测 O1–O3 均无；显式 -passes=slsr） | scalar-evolution, instruction-simplification-instsimplify | P2 | 独立 pass |
| `尾调用消除（尾递归转循环）` ⏳ | `tailcallelim` | O1+ | cfg-and-dominator-analysis, alias-analysis-and-memoryssa, function-attributes-inference | P2 | 独立 pass |
| `常量提升` ⏳ | `consthoist` | 不在 opt 默认管线；CodeGen IR 管线（addIRPasses），-O1+ | cfg-and-dominator-analysis | P3 | 独立 pass |
| `除法/取余配对` ⏳ | `div-rem-pairs` | O1+ | instruction-simplification-instsimplify | P3 | 独立 pass |

### 3.C 类 C：死代码与死存储消除

删除对程序结果没有贡献的指令、参数、全局与循环。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| [`死指令消除`](opt/deadcode/dead-code-elimination-dce.md) ⏳ | `dce` | 不在 opt 默认管线（死指令由 instcombine/simplifycfg/adce 清理）；显式 -passes=dce 可用 | ir-mutation-foundation | P0 | 独立 pass |
| `不可达块消除` ⏳ | `unreachableblockelim` | 不在 opt 默认管线；CodeGen IR 管线无条件运行（TargetPassConfig::addIRPasses） | ir-mutation-foundation, ir-verifier | P0 | 独立 pass |
| `激进死代码消除` ⏳ | `adce` | O1+ | dead-code-elimination-dce, cfg-and-dominator-analysis（后支配树） | P1 | 独立 pass |
| [`位级死代码消除`](opt/deadcode/bit-tracking-dead-code-elimination-bdce.md) ⏳ | `bdce` | O1+ | value-tracking（DemandedBits）, dead-code-elimination-dce | P1 | 独立 pass |
| `死参数消除` ⏳ | `deadargelim` | O1+ | call-graph-and-function-attributes, ir-extensions-roadmap §3.3 | P1 | 独立 pass（模块级） |
| `死全局消除` ⏳ | `globaldce（附 strip-dead-prototypes）` | O1+ | call-graph-and-function-attributes | P1 | 独立 pass（模块级） |
| `死存储消除` ⏳ | `dse` | O2+ | alias-analysis-and-memoryssa, ir-extensions-roadmap §3.2, cfg-and-dominator-analysis | P1 | 独立 pass |
| `死循环删除` ⏳ | `loop-deletion` | O1+ | loop-analysis, scalar-evolution | P2 | 独立 pass（循环级） |

仅登记（C 类内无独立文档）：

| LLVM Pass | 说明 |
|---|---|
| `elim-avail-extern` | bcc IR 只有 external/internal/private 链接，没有 `available_externally` |

### 3.D 类 D：内存到寄存器（SSA）

把栈上的对象提升为 SSA 值；其余优化的前提。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| [`提升内存到寄存器`](opt/ssa/promote-memory-to-register-mem2reg.md) | `mem2reg` | O1+（sroa 亦内含提升） | ir-mutation-foundation, cfg-and-dominator-analysis, ir-extensions-roadmap §3.2 | P0 | 独立 pass + SROA 的底层机制 |
| `聚合体标量替换` ⏳ | `sroa` | O1+ | promote-memory-to-register-mem2reg, cfg-and-dominator-analysis, ir-extensions-roadmap §3.2 | P1 | 独立 pass |

### 3.E 类 E：控制流图优化

化简、合并、复制基本块以缩短控制流路径。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| `基本块合并` ⏳ | `simplifycfg（MergeBlockIntoPredecessor 等）` | O1+ | simplify-cfg-pass-architecture | P0 | 宿主 simplifycfg 的子策略 |
| `常量分支折叠与死块删除` ⏳ | `simplifycfg（ConstantFoldTerminator 等）` | O1+ | simplify-cfg-pass-architecture, constant-folding | P0 | 宿主 simplifycfg 的子策略 |
| `SimplifyCFG 宿主 pass 框架` ⏳ | `simplifycfg` | O1+（含入口处的 early-simplifycfg） | pass-manager, cfg-and-dominator-analysis | P0 | 宿主 pass（子策略见下列各篇） |
| `冗余 phi 消除与两入口 phi 折叠` ⏳ | `simplifycfg（EliminateDuplicatePHINodes 等）` | O1+ | simplify-cfg-pass-architecture, ir-extensions-roadmap §3.1（select） | P0 | 宿主 simplifycfg 的子策略 |
| `相关值传播` ⏳ | `correlated-propagation` | O2+ | lazy-value-info, value-tracking | P1 | 独立 pass |
| `跳转线程化` ⏳ | `jump-threading（附 dfa-jump-threading）` | O2+（附带的 dfa-jump-threading 同为 O2+） | cfg-and-dominator-analysis, value-tracking, lazy-value-info | P1 | 独立 pass |
| `条件分支化简` ⏳ | `simplifycfg（SimplifyCondBranch 等）` | O1+ | simplify-cfg-pass-architecture, instruction-simplification-instsimplify | P1 | 宿主 simplifycfg 的子策略 |
| `循环内 CFG 化简` ⏳ | `loop-simplifycfg` | O1+ | loop-analysis, simplify-cfg-pass-architecture | P2 | 独立 pass（循环级） |
| `公共代码提升/下沉与推测执行` ⏳ | `simplifycfg（SinkCommonCodeFromPredecessors 等）` | O2+（选项控制） | simplify-cfg-pass-architecture, value-tracking | P2 | 宿主 simplifycfg 的子策略 |
| `switch 优化（死 case、范围判断、查找表）` ⏳ | `simplifycfg（switch 子策略）` | O1+（查找表等选项仅 O2+ 开启） | simplify-cfg-pass-architecture, constant-merging-constmerge | P2 | 宿主 simplifycfg 的子策略 |
| `调用点拆分` ⏳ | `callsite-splitting` | O3 | cfg-and-dominator-analysis, function-attributes-inference | P3 | 独立 pass |
| `约束消除` ⏳ | `constraint-elimination` | O2+ | lazy-value-info, cfg-and-dominator-analysis | P3 | 独立 pass |
| `控制高度削减` ⏳ | `chr` | O3（需剖面信息） | （剖面信息——bcc 暂缺） | P3 | 独立 pass |
| `CFG 扁平化` ⏳ | `flatten-cfg` | 不在默认管线 | cfg-and-dominator-analysis | P3 | 独立 pass |
| `迭代范围检查消除` ⏳ | `irce` | 不在默认管线 | scalar-evolution, lazy-value-info, loop-analysis | P3 | 独立 pass |
| `循环边界拆分` ⏳ | `loop-bound-split` | 不在默认管线（可选） | loop-analysis, scalar-evolution, loop-unrolling | P3 | 独立 pass（循环级） |
| `循环终结条件折叠` ⏳ | `loop-term-fold` | 不在 opt 默认管线；CodeGen IR 管线（addIRPasses） | loop-analysis, lazy-value-info | P3 | 独立 pass（循环级） |

仅登记（E 类内无独立文档）：

| LLVM Pass | 说明 |
|---|---|
| `extra-simple-loop-unswitch-passes` | 非平凡循环 unswitch 的容器别名；内容见 `loop/loop-unswitching.md` |

### 3.F 类 F：冗余消除与代码移动

消除重复计算、把计算移到更合适的位置。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| `早期公共子表达式消除` ⏳ | `early-cse` | O1+ | cfg-and-dominator-analysis, alias-analysis-and-memoryssa, ir-extensions-roadmap §3.2 | P0 | 独立 pass |
| `全局值编号（含部分冗余消除）` ⏳ | `gvn` | O2+ | alias-analysis-and-memoryssa, cfg-and-dominator-analysis, loop-analysis, value-tracking | P1 | 独立 pass |
| `再结合` ⏳ | `reassociate` | O1+ | instruction-simplification-instsimplify, value-tracking, ir-extensions-roadmap §3.4 | P1 | 独立 pass |
| `GVN 提升` ⏳ | `gvn-hoist` | 不在默认管线（需 -enable-gvn-hoist） | global-value-numbering-gvn, alias-analysis-and-memoryssa | P2 | 独立 pass |
| `GVN 下沉` ⏳ | `gvn-sink` | 不在默认管线（需 -enable-gvn-sink） | global-value-numbering-gvn | P2 | 独立 pass |
| `内存拷贝优化（存储转发等）` ⏳ | `memcpyopt` | O1+ | alias-analysis-and-memoryssa, ir-extensions-roadmap §3.2/§3.6 | P2 | 独立 pass |
| `合并访存移动` ⏳ | `mldst-motion` | O2+ | alias-analysis-and-memoryssa, cfg-and-dominator-analysis | P3 | 独立 pass |
| `N 元再结合` ⏳ | `nary-reassociate` | 不在默认管线 | scalar-evolution, reassociate | P3 | 独立 pass |
| `下沉` ⏳ | `sink` | 不在默认管线 | cfg-and-dominator-analysis, alias-analysis-and-memoryssa | P3 | 独立 pass |
| `推测执行` ⏳ | `speculative-execution` | O2+（仅对分歧目标，x86-64 不生效） | cfg-and-dominator-analysis, value-tracking | P3 | 独立 pass |

### 3.G 类 G：循环优化

以循环为单位的变换：外提、旋转、展开、归纳变量与地址运算。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| `归纳变量化简` ⏳ | `indvars` | O1+ | loop-analysis, scalar-evolution, loop-rotation | P1 | 独立 pass（循环级） |
| `循环不变量外提` ⏳ | `licm（附 lnicm）` | O1+ | loop-analysis, alias-analysis-and-memoryssa, cfg-and-dominator-analysis, value-tracking | P1 | 独立 pass（循环级） |
| `循环旋转` ⏳ | `loop-rotate` | O1+ | loop-analysis, cfg-and-dominator-analysis | P1 | 独立 pass（循环级） |
| `循环展开（完全/部分/运行时）` ⏳ | `loop-unroll / loop-unroll-full` | O1+（阈值随级别与 optsize 变化） | loop-analysis, scalar-evolution, loop-rotation | P1 | 独立 pass（循环级） |
| `循环惯用法识别（memset/memcpy）` ⏳ | `loop-idiom` | O1+ | loop-analysis, loop-rotation, alias-analysis-and-memoryssa, ir-extensions-roadmap §3.6 | P2 | 独立 pass（循环级） |
| `循环强度削减` ⏳ | `loop-reduce` | 不在 opt 默认管线；CodeGen IR 管线（addIRPasses），-O1+ | loop-analysis, scalar-evolution, induction-variable-simplification-indvars | P2 | 独立 pass（循环级） |
| `循环脱 switch（Unswitch）` ⏳ | `simple-loop-unswitch` | 平凡版 O1+；非平凡版 O3 | loop-analysis, loop-rotation, cfg-and-dominator-analysis | P2 | 独立 pass（循环级） |
| `循环分布` ⏳ | `loop-distribute` | O1+（主要为向量化服务） | loop-analysis,（依赖距离分析——bcc 缺） | P3 | 独立 pass（循环级） |
| `循环扁平化与交换` ⏳ | `loop-flatten / loop-interchange` | 不在默认管线（loop-interchange 可选） | loop-analysis, scalar-evolution | P3 | 独立 pass（循环嵌套级） |
| `循环融合` ⏳ | `loop-fusion` | 不在默认管线（可选） | loop-analysis,（依赖距离分析——bcc 缺） | P3 | 独立 pass（循环级） |
| `循环内指令化简` ⏳ | `loop-instsimplify` | O1+ | loop-analysis, instruction-simplification-instsimplify | P3 | 独立 pass（循环级） |
| `循环内加载消除` ⏳ | `loop-load-elim` | O1+ | loop-analysis, alias-analysis-and-memoryssa, scalar-evolution | P3 | 独立 pass（循环级） |
| `循环谓词化` ⏳ | `loop-predication` | 不在默认管线（仅 PGO） | loop-analysis,（guard/widenable 机制——bcc 缺） | P3 | 独立 pass（循环级） |
| `循环下沉` ⏳ | `loop-sink` | O1+ | loop-analysis, cfg-and-dominator-analysis, block-frequency（bcc 暂缺） | P3 | 独立 pass（循环级） |
| `展开并合并（Unroll-and-Jam）` ⏳ | `loop-unroll-and-jam` | 不在默认管线（需 -enable-unroll-and-jam） | loop-analysis, loop-unrolling, scalar-evolution | P3 | 独立 pass（循环嵌套级） |
| `循环版本化外提` ⏳ | `loop-versioning-licm` | 不在默认管线（需 -licm-versioning） | loop-analysis, alias-analysis-and-memoryssa, loop-invariant-code-motion-licm | P3 | 独立 pass（循环级） |

### 3.H 类 H：过程间与模块级优化

利用调用关系与全局信息做跨函数的变换。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| `函数属性推断` ⏳ | `inferattrs / function-attrs / rpo-function-attrs` | inferattrs 与 function-attrs：O1+ | call-graph-and-function-attributes, ir-extensions-roadmap §3.3 | P1 | 独立 pass（模块级 + 调用图 SCC 级） |
| `函数内联` ⏳ | `inline / always-inline` | always-inline：O0+；inline：O1+（O1 为保守阈值） | call-graph-and-function-attributes, pass-manager, ir-extensions-roadmap §3.3 | P1 | 独立 pass（调用图 SCC 级） |
| `全局变量优化` ⏳ | `globalopt` | O1+ | call-graph-and-function-attributes, constant-folding, function-attributes-inference, ir-extensions-roadmap §3.3 | P1 | 独立 pass（模块级，含多个子策略） |
| `参数提升` ⏳ | `argpromotion` | O3 | call-graph-and-function-attributes, alias-analysis-and-memoryssa, function-inlining | P2 | 独立 pass（调用图 SCC 级） |
| `Attributor（抽象解释式属性推断）` ⏳ | `attributor / attributor-light` | 不在默认管线（可选） | call-graph-and-function-attributes, function-attributes-inference | P2 | 独立 pass（模块级/SCC 级/函数级） |
| `函数合并` ⏳ | `mergefunc` | 不在默认管线（-fmerge-functions） | call-graph-and-function-attributes, pass-manager | P2 | 独立 pass（模块级） |
| `全局变量拆分` ⏳ | `globalsplit` | 不在默认管线 | call-graph-and-function-attributes | P3 | 独立 pass（模块级） |
| `冷热路径分离` ⏳ | `hotcoldsplit` | 不在默认管线（需显式开启且依赖剖面摘要） | call-graph-and-function-attributes,（剖面信息——bcc 暂缺） | P3 | 独立 pass（模块级） |
| `内部化` ⏳ | `internalize` | 不在默认管线（全程序模式） | call-graph-and-function-attributes | P3 | 独立 pass（模块级） |
| `IR 外联（相似代码片段提取）` ⏳ | `iroutliner` | 不在默认管线（需 -ir-outliner） | call-graph-and-function-attributes,（IR 相似性分析——bcc 缺） | P3 | 独立 pass（模块级） |
| `部分内联` ⏳ | `partial-inliner` | 不在默认管线（需 -enable-partial-inlining） | call-graph-and-function-attributes, function-attributes-inference | P3 | 独立 pass（模块级） |

### 3.I 类 I：后端准备

CodeGen 入口处的 IR 变换（LLVM 中由 TargetPassConfig 加入）。

| 优化 | LLVM Pass | 级别 | 依赖 | 优先级 | 文档类型 |
|---|---|---|---|---|---|
| `CodeGenPrepare` ⏳ | `codegenprepare` | CodeGen IR 管线（addCodeGenPrepare），-O1+；依赖后端 | 目标变换信息（TTI）——bcc 后端 M3+ 才有 | P3 | 独立 pass（依赖后端） |
| `对齐推断` ⏳ | `infer-alignment` | O1+ | value-tracking, ir-extensions-roadmap §3.3 | P3 | 独立 pass |
| `比较合并与 memcmp 展开` ⏳ | `mergeicmps / expand-memcmp` | O1+ | cfg-and-dominator-analysis, ir-extensions-roadmap §3.6 | P3 | 独立 pass |
| `GEP 常量偏移分离` ⏳ | `separate-const-offset-from-gep` | 不在默认管线（由目标选择加入） | loop-analysis, scalar-evolution | P3 | 独立 pass |

仅登记（I 类内无独立文档）：

| LLVM Pass | 说明 |
|---|---|
| `select-optimize` | select ↔ 分支转换；需要 `select` 指令与剖面信息 |
| `typepromotion` | ARM 专用（把 i8/i16 运算提升到 i32）；x86-64 无益 |

### 3.J 类 J：向量化（不适用）

需要向量类型/intrinsic/metadata——bcc IR 当前不具备，仅登记。

| LLVM Pass（注册名） | 不适用/非优化的原因 | 相关文档 |
|---|---|---|
| `complex-deinterleaving` | 复数向量（AArch64） | — |
| `expand-reductions` | 归约 intrinsic 展开 | — |
| `extra-vector-passes` | 向量化辅助 pass 的容器别名 | — |
| `interleaved-access` | 交错访存（AArch64/ARM/X86 目标加入） | — |
| `interleaved-load-combine` | 交错加载合并（AArch64） | — |
| `load-store-vectorizer` | 需要向量类型（且由目标加入 CodeGen 管线） | — |
| `loop-idiom-vectorize` | 向量惯用法识别 | — |
| `loop-vectorize` | 需要向量类型、`shufflevector`、掩码 intrinsic、依赖距离分析 | — |
| `lower-matrix-intrinsics` | 矩阵 intrinsic 降低 | — |
| `replace-with-veclib` | 用向量数学库替换 intrinsic | — |
| `sandbox-vectorizer` | 实验性向量化框架 | — |
| `scalarize-masked-mem-intrin` | 掩码访存 intrinsic 标量化 | — |
| `scalarizer` | 把向量指令拆成标量——无向量则无对象 | — |
| `slp-vectorizer` | 需要向量类型 | — |
| `vector-combine` | 向量指令化简 | — |

解除条件：IR 引入向量类型 `<N x T>` 与向量指令（`ir-extensions-roadmap.md` §3.8）。届时需要补充
`LoopAccessAnalysis`（依赖距离）与目标成本模型（TTI），bcc 目前都没有。

### 3.K 类 K：PGO 与基于剖面的优化（不适用）

需要剖面文件/instrumentation/metadata，bcc 暂无该基础设施，仅登记。

| LLVM Pass（注册名） | 不适用/非优化的原因 | 相关文档 |
|---|---|---|
| `alignment-from-assumptions` | 依赖 `llvm.assume` 与对齐元数据 | — |
| `called-value-propagation` | 为间接调用提升提供候选，纯 PGO 用途 | — |
| `cg-profile` | 调用图剖面生成 | — |
| `ctx-instr-gen` | 上下文剖面 | — |
| `ctx-instr-lower` | 上下文剖面 | — |
| `ctx-prof-flatten` | 上下文剖面 | — |
| `ctx-prof-flatten-prethinlink` | 上下文剖面 | — |
| `insert-gcov-profiling` | GCOV | — |
| `instrprof` | instrprof 数据降低 | — |
| `memprof` | 内存剖面 | — |
| `memprof-context-disambiguation` | 内存剖面上下文消歧 | — |
| `memprof-module` | 内存剖面 | — |
| `memprof-remove-attributes` | 内存剖面属性清理 | — |
| `memprof-use` | 内存剖面使用 | — |
| `pgo-force-function-attrs` | 由剖面设置 cold 属性 | — |
| `pgo-icall-prom` | 基于剖面的间接调用提升 | — |
| `pgo-instr-gen` | 需要 instrumentation 与 metadata | — |
| `pgo-instr-use` | 需要剖面文件 | — |
| `pgo-memop-opt` | 基于剖面的 memcpy 大小特化 | — |
| `prof-inject` | 剖面注入 | — |
| `prof-verify` | 剖面校验 | — |
| `pseudo-probe` | 伪探针 | — |
| `pseudo-probe-update` | 伪探针维护 | — |
| `rel-lookup-table-converter` | 相对查找表（Apple 平台 + 冷/热剖面） | — |
| `sample-profile` | 采样剖面 | — |
| `static-data-annotator` | 把剖面注解进全局数据（rel-lookup-table 配套） | — |

解除条件：instrumentation、剖面文件格式、`branch_weights` 元数据与 `BlockFrequencyInfo`。
在它们出现之前，依赖剖面的 pass（`chr`、`loop-sink`、`hotcoldsplit`、`select-optimize`）只能用静态启发式或禁用。

### 3.L 类 L：IR 降低与工具类（非优化）

为后端或管线自身服务的降低/清理/打印工具，不是优化策略，仅登记。

| LLVM Pass（注册名） | 不适用/非优化的原因 | 相关文档 |
|---|---|---|
| `aa-eval` | 别名分析求值器（AA 的测试工具，见 `infra/alias-analysis-and-memoryssa.md`） | — |
| `add-discriminators` | 调试位置判别器 | — |
| `alloc-token` | 分配令牌（编译器运行时接口） | — |
| `annotation-remarks` | 把全局注解输出为 remark | — |
| `annotation2metadata` | 全局注解转 metadata | — |
| `assume-builder` | `llvm.assume` 构造（需要 intrinsic） | — |
| `assume-simplify` | `llvm.assume` 化简（需要 intrinsic） | — |
| `break-crit-edges` | 拆分关键边（PNA/后端准备工具） | — |
| `canon-freeze` | 循环内 `freeze` 规范化（bcc 无 freeze） | — |
| `canonicalize-aliases` | 别名规范化 | — |
| `check-debugify` | debugify 校验 | — |
| `count-visits` | 统计 pass 访问次数 | — |
| `debugify` | 合成调试信息 | — |
| `declare-runtime-libcalls` | 声明运行时库函数（工具） | — |
| `declare-to-assign` | 调试赋值跟踪 | — |
| `default` | 默认管线别名 `default<O0..O3>`——见 §6 与附录 A | — |
| `drop-unnecessary-assumes` | 删除多余 `llvm.assume`（需要 intrinsic） | — |
| `embed-bitcode` | 嵌入 bitcode（LTO） | — |
| `expand-ir-insts` | IR 指令膨胀为通用指令（选择前） | — |
| `expand-variadics` | 变参函数降低（目标相关；bcc codegen 目前不支持变参函数定义） | — |
| `extract-blocks` | 把基本块提取成函数（工具） | — |
| `fatlto-pre-link` | FatLTO 管线别名 | — |
| `fix-irreducible` | 不可归约循环修复（GPU 后端用） | — |
| `forceattrs` | 按命令行强制函数属性（`-force-attribute=`） | — |
| `free-machine-function` | 释放 MachineFunction 内存 | — |
| `func-properties-stats` | 函数属性统计 | — |
| `function-simplification` | 函数化简管线别名（`buildFunctionSimplificationPipeline`） | — |
| `helloworld` | 示例 pass | — |
| `inject-tli-mappings` | VFABI 映射注入（向量化配套） | — |
| `inline-asm-prepare` | 内联汇编准备 | — |
| `inliner-wrapper` | CGSCC 内联管线容器 | — |
| `inliner-wrapper-no-mandatory-first` | 同上，不先做强制内联 | — |
| `instcount` | 指令计数（与 `-stats` 的 InstrDelta 对应） | — |
| `instnamer` | 给无名指令命名（调试工具） | — |
| `instrumentor` | 新 PM 插件式 instrumentor 框架 | — |
| `invalidate` | 使分析失效（管线工具） | — |
| `invalidate<all>` | 使分析失效（管线工具） | — |
| `jump-table-to-switch` | 类型测试跳转表转回 switch（CFI 配套；仅 LTO） | — |
| `kernel-info` | SPIR-V 内核信息打印 | — |
| `libcalls-shrinkwrap` | libcall 收缩包装 | — |
| `lint` | 静态检查 | — |
| `loop-extract` | 把循环提取成函数（工具） | — |
| `lower-atomic` | 原子操作降低为 `load`/`store` + 锁（工具类；bcc IR 无 atomic） | — |
| `lower-comment-string` | 注释字符串降低 | — |
| `lower-constant-intrinsics` | `llvm.is.constant`/`llvm.objectsize` 降低 | — |
| `lower-expect` | `llvm.expect` 降低为元数据 | — |
| `lower-global-dtors` | 全局析构降低 | — |
| `lower-guard-intrinsic` | guard intrinsic 降低 | — |
| `lower-invoke` | 异常处理降低 | — |
| `lower-switch` | switch 降低为 if 链（简单后端用；x86-64 不需要） | — |
| `lower-widenable-condition` | widenable 条件降低 | — |
| `lto` | 完整 LTO 管线别名 | — |
| `lto-pre-link` | 完整 LTO 管线别名 | — |
| `make-guards-explicit` | guard 显式化 | — |
| `metarenamer` | 元数据重命名 | — |
| `mir-check-debugify` | MIR debugify 校验 | — |
| `mir-debugify` | MIR debugify | — |
| `mir-strip-debug` | 剥离 MIR 调试信息 | — |
| `move-auto-init` | 自动初始化移动 | — |
| `name-anon-globals` | 给匿名全局命名 | — |
| `no-op-cgscc` | 空 pass | — |
| `no-op-function` | 空 pass | — |
| `no-op-loop` | 空 pass | — |
| `no-op-loopnest` | 空 pass | — |
| `no-op-module` | 空 pass | — |
| `normalize` | IR 规范化（测试/对比工具） | — |
| `pa-eval` | 指针分析求值器 | — |
| `pre-isel-intrinsic-lowering` | 选择前 intrinsic 降低（目标相关） | — |
| `print` | 打印 IR | — |
| `redundant-dbg-inst-elim` | 冗余调试指令删除 | — |
| `reg2mem` | SSA 降回栈——mem2reg 的逆操作，调试工具 | — |
| `rewrite-symbols` | 符号重写 | — |
| `scc-oz-module-inliner` | `-scc-oz` 模块内联管线别名 | — |
| `strip` | 剥离符号/调试信息 | — |
| `strip-convergence-intrinsics` | 收敛 intrinsic 剥离（GPU） | — |
| `strip-dead-cg-profile` | 删除无用 cg-profile 元数据 | — |
| `strip-dead-debug-info` | 删除无用调试信息 | — |
| `strip-debug-declare` | 删除 dbg.declare | — |
| `strip-gc-relocates` | GC relocate intrinsic 剥离 | — |
| `strip-nondebug` | 剥离非调试符号 | — |
| `strip-nonlinetable-debuginfo` | 只保留行号表 | — |
| `structurizecfg` | CFG 结构化（GPU/着色器后端用） | — |
| `thinlto` | ThinLTO 管线别名 | — |
| `thinlto-pre-link` | ThinLTO 管线别名 | — |
| `transform-warning` | `-Rpass-missed` 的警告输出 | — |
| `trigger-crash-function` | 测试用 | — |
| `trigger-crash-loop` | 测试用 | — |
| `trigger-crash-module` | 测试用 | — |
| `trigger-verifier-error` | 测试用 | — |
| `unify-loop-exits` | 统一循环出口（结构化后端用） | — |


### 3.M 类 M：平台/语言专属（不适用）

异常处理、GC、ObjC、OpenMP、协程、Sanitizer、CFI、LTO、GPU 等，bcc 无对应前端特性，仅登记。

| LLVM Pass（注册名） | 不适用/非优化的原因 | 相关文档 |
|---|---|---|
| `asan` | AddressSanitizer | — |
| `assign-guid` | 为函数分配全局 ID（ThinLTO） | — |
| `atomic-expand` | 原子操作展开（目标 CodeGen 管线；bcc IR 无 atomic） | — |
| `bounds-checking` | 边界检查（`-fsanitize=bounds`） | — |
| `cfguard` | Windows Control Flow Guard | — |
| `coro-annotation-elide` | 协程 | — |
| `coro-cleanup` | 协程 | — |
| `coro-cond` | 协程条件管线容器 | — |
| `coro-early` | 协程 | — |
| `coro-elide` | 协程 | — |
| `coro-split` | 协程 | — |
| `cross-dso-cfi` | 跨 DSO CFI | — |
| `devirt` | CFI 去虚化容器（`cgscc(devirt<4>(…))`） | — |
| `dfsan` | DataFlowSanitizer | — |
| `drop-type-tests` | 丢弃类型测试（ThinLTO） | — |
| `dwarf-eh-prepare` | Dwarf 异常处理准备 | — |
| `dxil-upgrade` | DXIL（DirectX） | — |
| `ee-instrument` | 函数入口/出口 instrumentor（Sanitizer 配套） | — |
| `fatlto-cleanup` | FatLTO 清理 | — |
| `function-import` | ThinLTO 函数导入 | — |
| `gc-lowering` | GC | — |
| `global-merge` | 全局合并（ARM/Mach-O 目标） | — |
| `global-merge-func` | 全局函数合并（目标相关） | — |
| `guard-widening` | guard 扩宽（需要 guard intrinsic 与 widenable 条件） | — |
| `hipstdpar-interpose-alloc` | HIP | — |
| `hipstdpar-math-fixup` | HIP | — |
| `hipstdpar-select-accelerator-code` | HIP | — |
| `hwasan` | HWAddressSanitizer | — |
| `indirectbr-expand` | `indirectbr` 展开 | — |
| `infer-address-spaces` | 地址空间推断（AMDGPU 等多地址空间目标） | — |
| `inliner-ml-advisor-release` | ML 内联顾问 | — |
| `jmc-instrumenter` | JMC 代码覆盖 | — |
| `kcfi` | KCFI | — |
| `lower-allow-check` | AArch64 `llvm.allow.*` 检查 | — |
| `lower-emutls` | 模拟 TLS | — |
| `lower-ifunc` | IFUNC | — |
| `lowertypetests` | `llvm.type.test` 降低（CFI） | — |
| `module-inline` | 模块级（非 CGSCC）内联器 | — |
| `msan` | MemorySanitizer | — |
| `noinline-nonprevailing` | ThinLTO：不内联非 prevailing 函数 | — |
| `norecurse-lto-inference` | LTO 期 norecurse 推断 | — |
| `nsan` | NumericalStabilitySanitizer | — |
| `objc-arc` | Objective-C ARC | — |
| `objc-arc-contract` | Objective-C ARC | — |
| `objc-arc-expand` | Objective-C ARC | — |
| `openmp-opt` | OpenMP | — |
| `openmp-opt-cgscc` | OpenMP | — |
| `openmp-opt-postlink` | OpenMP | — |
| `partially-inline-libcalls` | 需要 intrinsic 与 libcall 知识（abs/memcpy 等的部分内联） | — |
| `place-safepoints` | GC 安全点 | — |
| `rewrite-statepoints-for-gc` | GC 状态点 | — |
| `rtsan` | RealtimeSanitizer | — |
| `safe-stack` | SafeStack（目标 CodeGen 管线） | — |
| `sancov-module` | SanitizerCoverage | — |
| `sanmd-module` | Sanitizer 二进制元数据 | — |
| `shadow-stack-gc-lowering` | GC 影子栈 | — |
| `simplify-type-tests` | 类型测试化简（CFI） | — |
| `sjlj-eh-prepare` | SjLj 异常处理 | — |
| `stack-protector` | 栈保护（目标 CodeGen 管线） | — |
| `tsan` | ThreadSanitizer | — |
| `tsan-module` | ThreadSanitizer | — |
| `tysan` | TypeSanitizer | — |
| `wasm-eh-prepare` | Wasm 异常处理 | — |
| `wholeprogramdevirt` | 全程序去虚化（C++） | — |
| `win-eh-prepare` | Windows 异常处理 | — |


### 3.N 类 N：后端 MachinePass 优化

MachineFunction 层的优化；由 docs/llvm_comparison/machine_codegen.md 等后端文档覆盖，本文档体系不展开。

| 优化 | 源码路径（LLVM 23.x） | 说明 |
|---|---|---|
| TailDuplication | `llvm/lib/CodeGen/TailDuplication.cpp` | 把后继块复制到前驱以消除跳转（实现 `llvm/lib/CodeGen/TailDuplicator.cpp`） |
| MachineCSE | `llvm/lib/CodeGen/MachineCSE.cpp` | 机器级公共子表达式消除 |
| MachineLICM | `llvm/lib/CodeGen/MachineLICM.cpp` | 机器级循环不变量外提 |
| MachineSinking | `llvm/lib/CodeGen/MachineSink.cpp` | 机器级下沉 |
| MachineCopyPropagation | `llvm/lib/CodeGen/MachineCopyPropagation.cpp` | 机器级复制传播 |
| PeepholeOptimizer | `llvm/lib/CodeGen/PeepholeOptimizer.cpp` | 窥孔优化（消冗余 copy/load 等） |
| BranchFolder | `llvm/lib/CodeGen/BranchFolding.cpp` | 折叠末尾相同的基本块、消除空块 |
| BlockPlacement | `llvm/lib/CodeGen/MachineBlockPlacement.cpp` | 基本块布局（基于剖面） |
| MachineCombiner | `llvm/lib/CodeGen/MachineCombiner.cpp` | 目标驱动的机器指令合并 |
| MachineOutliner | `llvm/lib/CodeGen/MachineOutliner.cpp` | 机器级外联（代码体积） |
| MachinePipeliner | `llvm/lib/CodeGen/MachinePipeliner.cpp` | 软件流水（VLIW/ARM） |
| MachineScheduler | `llvm/lib/CodeGen/MachineScheduler.cpp` | 寄存器分配前的指令调度 |
| PostRAHazardRecognizer / PostRASchedulerList | `llvm/lib/CodeGen/PostRASchedulerList.cpp` | 寄存器分配后的列表调度 |
| PHIElimination | `llvm/lib/CodeGen/PHIElimination.cpp` | PHI 消除（并行拷贝） |
| TwoAddressInstructionPass | `llvm/lib/CodeGen/TwoAddressInstructionPass.cpp` | 两地址指令修复 |
| RegisterCoalescer | `llvm/lib/CodeGen/RegisterCoalescer.cpp` | 寄存器合并 |
| StackColoring | `llvm/lib/CodeGen/StackColoring.cpp` | 栈槽着色（合并不重叠的栈对象） |
| LocalStackSlotAllocation | `llvm/lib/CodeGen/LocalStackSlotAllocation.cpp` | 局部栈槽分配 |
| PrologEpilogInserter | `llvm/lib/CodeGen/PrologEpilogInserter.cpp` | 序言/尾声插入与 callee-saved 保存 |
| ExpandMemCmp | `llvm/lib/Transforms/Scalar/ExpandMemCmp.cpp` | memcmp 展开为加载/比较序列（目标相关；IR 级，见 `opt/pre-isel/merge-icmps.md`） |
| SelectOptimize | `llvm/lib/CodeGen/SelectOptimize.cpp` | select ↔ 分支的转换（基于剖面） |
| CodeGenPrepare | `llvm/lib/CodeGen/CodeGenPrepare.cpp` | IR 级，见 `opt/pre-isel/codegen-prepare.md` |
| LoopDataPrefetch | `llvm/lib/Transforms/Scalar/LoopDataPrefetch.cpp` | 循环数据预取（由 ARM/PowerPC 目标加入；x86 不使用） |
| HardwareLoops | `llvm/lib/CodeGen/HardwareLoops.cpp` | 把循环计数下降转为硬件循环指令（ARM 等） |
| TypePromotion | `llvm/lib/CodeGen/TypePromotion.cpp` | 窄整数运算提升（ARM 专用） |

MachinePass 由 `llvm/lib/CodeGen/TargetPassConfig.cpp` 与目标的 `*PassConfig::addIRPasses`/`addMachinePasses`
组装，MachinePass 的文本名注册在 `llvm/include/llvm/Passes/MachinePassRegistry.def`（`MACHINE_FUNCTION_PASS(...)` 宏，共 74 条条目，如 `machine-sink`、`machinelicm`、`peephole-opt`、`branch-folder`、`block-placement`），由 `llvm/lib/CodeGen/TargetPassConfig.cpp` 以字符串名字组装；它们不属于 `opt` 的 IR 管线。
bcc 的对应规划见 §0 的后端 Phase 目录：本表大多数条目的逐 pass 分析在
[`machine-optimization/post-ra-machine-passes.md`](machine-optimization/post-ra-machine-passes.md)；
活跃性/合并/分配器/重写在 [`register-allocation/`](register-allocation/README.md)；PEI 与调用约定在
[`frame-lowering/`](frame-lowering/README.md)；机器管线装配与注册表在
[`machine-ir/machine-pass-pipeline.md`](machine-ir/machine-pass-pipeline.md)。

## 4. 依赖关系

```text
IR 变更基础(Use/RAUW/增删改) ──► Verifier ──► PassManager ──► PassBuilder/文本管线/驱动 ──► 可观测性 / OptTest
        │                                        │
        │                                        ├──► DominatorTree / DomTreeUpdater / DomFrontier ──► LoopInfo ──► ScalarEvolution
        │                                        │            │                                │                      │
        │                                        │            └──► mem2reg ──► SROA            └──► LICM / LoopRotate   └──► IndVars / LSR / LoopUnroll
        │                                        │                     │                                                                     │
        │                                        │                     ▼                                                                     ▼
        │                                        │        ConstantFolding ──► InstSimplify ──► InstCombine(5 篇) ◄──────────────────────────────┘
        │                                        │                     │                 │
        │                                        │                     ▼                 ▼
        │                                        │                 SCCP ──► IPSCCP     SimplifyCFG(7 篇) ──► JumpThreading ──► CVP
        │                                        │                                      │                                        │
        │                                        │                                      ▼                                        ▼
        │    IR 扩展(volatile/属性/nsw/select) ──┼──► AliasAnalysis / MemorySSA ──► EarlyCSE ──► GVN ──► Reassociate       LazyValueInfo / PredicateInfo
        │                                        │            │                                  │
        │                                        │            └──► DSE / MemCpyOpt / LoopIdiom    └──► DCE ──► ADCE ──► BDCE
        │                                        │
        │                                        └──► CallGraph / 函数属性 ──► FunctionAttrs ──► Inline ──► ArgPromotion
        │                                                          │                                │
        │                                                          └──► GlobalOpt / GlobalDCE / DeadArgElim ──► MergeFunctions / PartialInline / HotColdSplit
```

硬前置（红线，详见 `opt/infra/optimizer-architecture.md` §5.3）：

| 前置 | 阻塞的优化 |
|---|---|
| IR 变更基础 | 全部 |
| `volatile`/`atomic` 标志（R1） | mem2reg、SROA、EarlyCSE、GVN、DSE、MemCpyOpt、LICM、LoopIdiom、LoopLoadElim、MergedLoadStoreMotion |
| 函数属性（R6） | Inline、FunctionAttrs、GlobalOpt、DeadArgElim、ArgPromotion、Attributor、`-Os`/`-Oz` |
| `nsw`/`nuw`/`exact`（R2） | Reassociate 的大部分规则、InstCombine 的若干化简、IndVars/LSR/SCEV 的无溢出证明 |
| `select` 指令 | SimplifyCFG 的 phi→select、InstCombine 的 select 规则 |

后端 Phase 依赖（B0–B6，详见 §0）：

```text
B0 machine-ir（数据模型与机器管线）
  └─► B1 instruction-selection（M3：选择出 MachineInstr）
        └─► B3 register-allocation（M4/M5：vreg→physreg+溢出；含 PHI 消除/合并等前置 pass）
              └─► B4 frame-lowering（M4：PEI 消费 RA 的溢出槽与 callee-saved 结果）
                    └─► B5 machine-optimization（M6：post-RA 窥孔）
                          └─► B6 mc-layer（发射：MachineInstr→.s/.o，经 src/as 复用）
B2 instruction-scheduling 的两个插入点分别位于 B3 内（pre-RA，bcc 不做）与
   B4 之后（post-RA，M6 可选——负结果条款见该目录 README 与主题文档）。
```

数据的中央地位：B0 的 `machine-ir-data-model.md` 定义全部机器层数据结构
（`MachineFunction`/`MachineInstr`/`MIOperand`/`MCIDesc`/`MachineRegisterInfo`），
B1–B5 的设计都在其上工作；发射（B6）经 `Encoder::EncodeMI` 桥回 `src/as/`。

## 5. 实施顺序建议

| 阶段 | 内容 | 完成标志 |
|---|---|---|
| 阶段 0 | IR 变更基础（**use 链表/RAUW 已完成**：`include/bcc/ir/use.hh`，`5962468`）、Verifier、PassManager、PassBuilder/CLI、可观测性、OptTest | `-passes=mem2reg` 端到端可跑，`ctest` 能发现测试 |
| 阶段 1 | ConstantFolding、InstSimplify、mem2reg、不可达块消除、SimplifyCFG 常量分支/块合并/phi、DCE、EarlyCSE、SCCP | `-O1` 的雏形：零可提升标量 alloca；差分执行全绿 |
| 阶段 2 | IR 扩展（volatile、函数属性）；SROA、InstCombine 5 篇、ADCE、BDCE、LoopInfo + LoopRotate + LICM | `default<O1>` 对齐架构总览 §6.2 |
| 阶段 3 | CallGraph/函数属性、Inline、FunctionAttrs、GlobalOpt、GlobalDCE、DeadArgElim、IPSCCP、GVN、Reassociate、JumpThreading、CVP、DSE、MemCpyOpt、LoopUnroll、IndVars | `default<O2>` 对齐架构总览 §6.3 |
| 阶段 4 | ScalarEvolution、LSR、LoopIdiom、LoopUnswitch、TailCallElim、ArgPromotion、MergeFunctions、Attributor 等 P2 | `default<O3>`；按度量决定取舍 |
| 阶段 5 | P3 长尾（按需）与后端准备类（后端 M3 之后） | — |
| 阶段 6（后端） | M3 机器 IR 层+指令选择 → M4 RA-1+PEI-lite → M5 全局 RA → M6 窥孔（+可选调度） | 见 [`overview/implementation-roadmap.md`](overview/implementation-roadmap.md)；各 Phase 文档 §9 任务表 |

## 6. LLVM 版本差异说明（写作时逐项实测或读源码核实）

| 主题 | LLVM ≤ 12 / 旧资料 | LLVM 23.1.x（本文基线） |
|---|---|---|---|
| `opt` 的 pass 语法 | `opt -mem2reg`（legacy PM 名） | 只接受 `opt -passes=mem2reg` / `-p=`；旧语法报错 `The 'opt -passname' syntax for the new pass manager is not supported` |
| `-Os`/`-Oz` | `opt -Os`、`opt -Oz` | **已移除**：`opt` 报 `The optimization level "Os" is no longer supported. Use O2 in conjunction with the optsize attribute instead.`；clang 的 `-Os`/`-Oz` = O2 管线 + `optsize` / `optsize minsize` 属性 |
| `PreservedAnalyses` 等的位置 | `llvm/include/llvm/IR/PassManager.h` | 移到 `llvm/include/llvm/IR/Analysis.h` |
| SimplifyCFG 源码目录 | 旧目录 `lib/Transforms/CFG/` | 目录已删除：`SimplifyCFGPass.cpp`/`StructurizeCFG.cpp`/`FlattenCFGPass.cpp` 在 `llvm/lib/Transforms/Scalar/`，实现在 `llvm/lib/Transforms/Utils/SimplifyCFG.cpp` |
| 测试目录 | 旧的 `test/Transforms/Scalar/`、`.../IPO/`、`.../CFG/` | 已按 pass 拆分：`llvm/test/Transforms/Mem2Reg/`、`.../SimplifyCFG/`、`.../SCCP/`…（完整目录清单见附录 B 说明） |
| `-stats` / `-time-passes` | — | 官方 release 预编译包是无断言构建：`-stats` 无输出，`-time-passes` 只报告 `Parse IR`；需要 `LLVM_ENABLE_STATS`/断言构建 |
| `-print-before=<x>` | 按文本名 | 匹配 pass **类名**（如 `PromotePass`） |
| LoopUnroll 入口 | `loop-unroll`、`loop-unroll-and-jam` | 23.x 另有 `loop-unroll-full`（循环级完全展开）；`loop-flatten`、`loop-interchange` 是循环嵌套级 pass（`LOOPNEST_PASS`） |
| Inliner | `always-inline` 与 `inline` 分开 | 23.x 仍有独立的 `always-inline` 模块 pass；`inline` 可带 `only-mandatory` 参数 |
| 内联器 / LVI 版 mem2reg | — | `llvm/lib/Transforms/Utils/Mem2Reg.cpp` 是 pass 包装；核心在 `PromoteMemoryToRegister.cpp`（`ForwardIDFCalculator` + `SSAUpdaterBulk`） |
| LSR / ConstHoist / UnreachableBlockElim 的归属 | 常被当作 `-O2` 管线成员 | 不在 `opt -Ox` 默认管线；由 `llvm/lib/CodeGen/TargetPassConfig.cpp` 的 `addIRPasses`/`addCodeGenPrepare` 加入 CodeGen 的 IR 管线 |
| GVNHoist / GVNSink / SLSR / NaryReassociate / Sink / IRCE / LoopBoundSplit | — | 均不在默认管线（需显式开关） |
| 文本管线参数 | `<a;b>` 或旧式 `?a&b` | 23.x 只剩 `<a;b>`（以 `;` 分隔） |

后端文档（B0–B6）以本地 24.0.0git 源码为准，与常见旧资料的主要差异（各 Phase
文档中均已按本地树逐条更正）：

| 主题 | 旧资料常见写法 | 24.0.0git 实况 |
|---|---|---|
| PEI 类名 | `PrologEpilogueInserter`/`PEI` | `PEIImpl`/`PEILegacy`/`PrologEpilogInserterPass`，pass ID `PrologEpilogCodeInserterID`（`PrologEpilogInserter.cpp:79/:126/:143`） |
| 寄存器合并 | `SimpleRegisterCoalescing` | worker `RegisterCoalescer` + 包装 `RegisterCoalescerLegacy`（`RegisterCoalescer.cpp:83`） |
| greedy 分配器 | `RAGreedy` | 包装类 `RAGreedyLegacy`（`RegAllocGreedy.cpp:154`） |
| fast 分配器 | `RAFast` | `RegAllocFast`（`RegAllocFast.cpp:443`） |
| 防逐出乒乓 | `MaxEvictionChain` | 不存在；真实机制是 cascade 号（`RegAllocEvictionAdvisor.cpp:268-272`）；`-mlregalloc-max-eviction-count` 仅 ML advisor |
| 发射入口 | `LLVMTargetMachine::addPassesToEmitFile` | `CodeGenTargetMachineImpl::addPassesToEmitFile`（`llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp:222`）；clang 侧 `BackendUtil.cpp` 在 `clang/lib/CodeGen/`，经 `llvm/lib/Passes/RunCodeGen.cpp` 分派 legacy/新 PM |
| `MCFragment` | `llvm/include/llvm/MC/MCFragment.h` 的类层级 | 类定义在 `llvm/include/llvm/MC/MCSection.h:42`（`MCFragment.h` 已删除；单类 + `FragmentType` 15 值枚举） |
| relaxation | `relaxSections` 反复至稳定 | `layout()` 内融合式 `relaxOnce`（`MCAssembler.cpp:1135`） |
| 执行域修复 | X86 pre-RA pass `X86ExecutionDomainFix.cpp` | `llvm/lib/CodeGen/ExecutionDomainFix.cpp`，x86 挂在 `addPreEmitPass`（`X86TargetMachine.cpp:548-552`） |
| X86 调用 lowering | `X86ISelLowering.cpp` 内 `LowerCall` | 独立文件 `X86ISelLoweringCall.cpp:2092`（24.x 拆分）；SysV 聚合分类器在 clang（`X86_64ABIInfo::classify`，`clang/lib/CodeGen/Targets/X86.cpp`） |
| CodeGenPrepare | `llvm/lib/Transforms/Scalar/CodeGenPrepare.cpp` | `llvm/lib/CodeGen/CodeGenPrepare.cpp` |
| x86 `-O0` 选择器 | SelectionDAG | FastISel（`TargetPassConfig.cpp:850` `setO0WantsFastIsel(true)`，x86 未覆写） |
| 机器 pass 注册表 | — | `llvm/include/llvm/Passes/MachinePassRegistry.def`（`MACHINE_FUNCTION_PASS(...)` 宏，128 条） |
| DAGCombiner 轮次 | 3 轮 | 4 轮（含 `LegalizeVectorOps` 后的第二轮类型合法化，`SelectionDAGISel.cpp:977/:1023/:1040/:1077/:1117`） |

---

## 7. 与既有文档的关系

本文档体系内部分工（后端 Phase 总览见 §0）：

| 文档 | 角色 |
|---|---|
| [`overview/compiler-architecture.md`](overview/compiler-architecture.md) | 系统级架构对比图（LLVM vs bcc 分层、差距表、采纳顺序），全树的地图 |
| [`overview/implementation-roadmap.md`](overview/implementation-roadmap.md) | 总路线图：M0–M7 里程碑、跨里程碑测试策略、可度量的终态验收指标、风险登记 |
| [`overview/ir-optimizer-milestones.md`](overview/ir-optimizer-milestones.md) | 中端 M0–M1 的分步路线（指针化收编：只保留目标/门禁/验收级摘要，细节指向 `opt/` 各篇；**与 `opt/` 冲突时以 `opt/` 为准**，与 §2 的裁决一致） |
| `opt/` 体系（§3 各表） | 中端逐策略展开：9 节模板、`bcc_ir` 层设计全文 |
| B0–B6 Phase 目录（§0） | 后端逐阶段展开：9 节模板（第 1 节=阶段原理）、`include/bcc/mi/` 层设计全文 |
| [`../ir.md`](../../ir.md) | bcc IR 与 AST→IR lowering 设计（§1.4 列出的“刻意不做”项正是 [`opt/infra/ir-extensions-roadmap.md`](opt/infra/ir-extensions-roadmap.md) 的输入） |
| [`../TODO.md`](../../TODO.md) | IR 的 C 特性覆盖缺口清单（volatile/atomic/ConstantExpr…，对本地 clang 24 逐特性实测对照） |
| `../diag/diagnostic_options.md` | 诊断系统选项设计 |

体系重组前的 7 篇英文调研文档（`compiler_architecture.md`、`implementation_roadmap.md`、
`ir_optimizer.md`、`instruction_selection.md`、`instruction_scheduler.md`、
`register_allocator.md`、`machine_codegen.md`）的内容已全部翻译吸收进
`overview/` 与 B0–B6 各 Phase 目录，并按本地 24.0.0git 源码逐条复核更正
（PEI 类名、合并器名、`eliminateFrameIndex` 归属、x86 `-O0` 选择器等）；
这些旧文件已从仓库删除（git 历史可追溯）。

---

## 附录 A：LLVM 23.1.8 默认管线文本（`opt -O<n> -print-pipeline-passes` 实测）

### `default<O0>`

```text
function(ee-instrument<>),always-inline,coro-cond(coro-early,cgscc(coro-split),coro-cleanup,globaldce),alloc-token,lower-comment-string,function(annotation-remarks),verify
```

### `default<O1>`

```text
memprof-remove-attributes,annotation2metadata,forceattrs,inferattrs,coro-early,function<eager-inv>(ee-instrument<>,lower-expect,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;no-switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,sroa<modify-cfg>,early-cse<>),openmp-opt,ipsccp,called-value-propagation,globalopt,function<eager-inv>(mem2reg,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>),always-inline,require<globals-aa>,function(invalidate<aa>),require<profile-summary>,cgscc(devirt<4>(inline,function-attrs<skip-non-recursive-function-attrs>,function<eager-inv;no-rerun>(sroa<modify-cfg>,early-cse<memssa>,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>,libcalls-shrinkwrap,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,reassociate,loop-mssa(loop-instsimplify,loop-simplifycfg,licm<no-allowspeculation>,loop-rotate<header-duplication;no-prepare-for-lto;no-check-exit-count>,licm<allowspeculation>,simple-loop-unswitch<no-nontrivial;trivial>),simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>,loop(loop-idiom,indvars,loop-deletion,loop-unroll-full),sroa<modify-cfg>,memcpyopt,sccp,bdce,instcombine<max-iterations=1;no-verify-fixpoint>,coro-elide,adce,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>),function-attrs,function(require<should-not-run-function-passes>),coro-split,coro-annotation-elide)),deadargelim,coro-cleanup,globalopt,globaldce,elim-avail-extern,rpo-function-attrs,recompute-globalsaa,function<eager-inv>(drop-unnecessary-assumes,float2int,lower-constant-intrinsics,loop(loop-rotate<header-duplication;no-prepare-for-lto;check-exit-count>,loop-deletion,loop-interchange),loop-distribute,inject-tli-mappings,loop-vectorize<no-interleave-forced-only;vectorize-forced-only;>,drop-unnecessary-assumes,infer-alignment,loop-load-elim,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<bonus-inst-threshold=1;forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;switch-to-lookup;no-keep-loops;hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,vector-combine,instcombine<max-iterations=1;no-verify-fixpoint>,loop-unroll<O1>,transform-warning,sroa<preserve-cfg;aggregate-to-vector>,infer-alignment,instcombine<max-iterations=1;no-verify-fixpoint>,loop-mssa(licm<allowspeculation>),alignment-from-assumptions,loop-sink,instsimplify,div-rem-pairs,mergeicmps,expand-memcmp,tailcallelim,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;speculate-unpredictables>),alloc-token,globaldce,constmerge,cg-profile,rel-lookup-table-converter,lower-comment-string,function(annotation-remarks),verify
```

### `default<O2>`

```text
memprof-remove-attributes,annotation2metadata,forceattrs,inferattrs,coro-early,function<eager-inv>(ee-instrument<>,lower-expect,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;no-switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,sroa<modify-cfg>,early-cse<>),openmp-opt,ipsccp,called-value-propagation,globalopt,function<eager-inv>(mem2reg,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>),always-inline,require<globals-aa>,function(invalidate<aa>),require<profile-summary>,cgscc(devirt<4>(inline,function-attrs<skip-non-recursive-function-attrs>,openmp-opt-cgscc,function<eager-inv;no-rerun>(sroa<modify-cfg>,early-cse<memssa>,speculative-execution<only-if-divergent-target>,jump-threading,correlated-propagation,jump-table-to-switch,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>,aggressive-instcombine,libcalls-shrinkwrap,tailcallelim,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,reassociate,constraint-elimination,loop-mssa(loop-instsimplify,loop-simplifycfg,licm<no-allowspeculation>,loop-rotate<header-duplication;no-prepare-for-lto;no-check-exit-count>,licm<allowspeculation>,simple-loop-unswitch<no-nontrivial;trivial>),simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>,loop(loop-idiom,indvars,extra-simple-loop-unswitch-passes,loop-deletion,loop-unroll-full),sroa<modify-cfg>,vector-combine,mldst-motion<no-split-footer-bb>,gvn<>,sccp,bdce,instcombine<max-iterations=1;no-verify-fixpoint>,dfa-jump-threading,jump-threading,correlated-propagation,adce,memcpyopt,dse,move-auto-init,loop-mssa(licm<allowspeculation>),coro-elide,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;no-switch-to-lookup;keep-loops;hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>),function-attrs,function(require<should-not-run-function-passes>),coro-split,coro-annotation-elide)),deadargelim,coro-cleanup,globalopt,globaldce,elim-avail-extern,rpo-function-attrs,recompute-globalsaa,function<eager-inv>(drop-unnecessary-assumes,float2int,lower-constant-intrinsics,loop(loop-rotate<header-duplication;no-prepare-for-lto;check-exit-count>,loop-deletion,loop-interchange),loop-distribute,inject-tli-mappings,loop-vectorize<no-interleave-forced-only;no-vectorize-forced-only;>,drop-unnecessary-assumes,infer-alignment,loop-load-elim,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<bonus-inst-threshold=1;forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;switch-to-lookup;no-keep-loops;hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,slp-vectorizer,vector-combine,instcombine<max-iterations=1;no-verify-fixpoint>,loop-unroll<O2>,transform-warning,sroa<preserve-cfg;aggregate-to-vector>,infer-alignment,instcombine<max-iterations=1;no-verify-fixpoint>,loop-mssa(licm<allowspeculation>),alignment-from-assumptions,loop-sink,instsimplify,div-rem-pairs,mergeicmps,expand-memcmp,tailcallelim,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;speculate-unpredictables>),alloc-token,globaldce,constmerge,cg-profile,rel-lookup-table-converter,lower-comment-string,function(annotation-remarks),verify
```

### `default<O3>`

```text
memprof-remove-attributes,annotation2metadata,forceattrs,inferattrs,coro-early,function<eager-inv>(ee-instrument<>,lower-expect,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;no-switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,sroa<modify-cfg>,early-cse<>,callsite-splitting),openmp-opt,ipsccp,called-value-propagation,globalopt,function<eager-inv>(mem2reg,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>),always-inline,require<globals-aa>,function(invalidate<aa>),require<profile-summary>,cgscc(devirt<4>(inline,function-attrs<skip-non-recursive-function-attrs>,argpromotion,openmp-opt-cgscc,function<eager-inv;no-rerun>(sroa<modify-cfg>,early-cse<memssa>,speculative-execution<only-if-divergent-target>,jump-threading,correlated-propagation,jump-table-to-switch,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>,aggressive-instcombine,libcalls-shrinkwrap,tailcallelim,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,reassociate,constraint-elimination,loop-mssa(loop-instsimplify,loop-simplifycfg,licm<no-allowspeculation>,loop-rotate<header-duplication;no-prepare-for-lto;no-check-exit-count>,licm<allowspeculation>,simple-loop-unswitch<nontrivial;trivial>),simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;no-switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>,loop(loop-idiom,indvars,extra-simple-loop-unswitch-passes,loop-deletion,loop-unroll-full),sroa<modify-cfg>,vector-combine,mldst-motion<no-split-footer-bb>,gvn<>,sccp,bdce,instcombine<max-iterations=1;no-verify-fixpoint>,dfa-jump-threading,jump-threading,correlated-propagation,adce,memcpyopt,dse,move-auto-init,loop-mssa(licm<allowspeculation>),coro-elide,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;no-switch-to-lookup;keep-loops;hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,instcombine<max-iterations=1;no-verify-fixpoint>),function-attrs,function(require<should-not-run-function-passes>),coro-split,coro-annotation-elide)),deadargelim,coro-cleanup,globalopt,globaldce,elim-avail-extern,rpo-function-attrs,recompute-globalsaa,function<eager-inv>(drop-unnecessary-assumes,float2int,lower-constant-intrinsics,chr,loop(loop-rotate<header-duplication;no-prepare-for-lto;check-exit-count>,loop-deletion,loop-interchange),loop-distribute,inject-tli-mappings,loop-vectorize<no-interleave-forced-only;no-vectorize-forced-only;>,drop-unnecessary-assumes,infer-alignment,loop-load-elim,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<bonus-inst-threshold=1;forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;switch-to-lookup;no-keep-loops;hoist-common-insts;no-hoist-loads-stores-with-cond-faulting;sink-common-insts;speculate-blocks;simplify-cond-branch;no-speculate-unpredictables>,slp-vectorizer,vector-combine,instcombine<max-iterations=1;no-verify-fixpoint>,loop-unroll<O3>,transform-warning,sroa<preserve-cfg;aggregate-to-vector>,infer-alignment,instcombine<max-iterations=1;no-verify-fixpoint>,loop-mssa(licm<allowspeculation>),alignment-from-assumptions,loop-sink,instsimplify,div-rem-pairs,mergeicmps,expand-memcmp,tailcallelim,simplifycfg<bonus-inst-threshold=1;no-forward-switch-cond;switch-range-to-icmp;switch-to-arithmetic;no-switch-to-lookup;keep-loops;no-hoist-common-insts;hoist-loads-stores-with-cond-faulting;no-sink-common-insts;speculate-blocks;simplify-cond-branch;speculate-unpredictables>),alloc-token,globaldce,constmerge,cg-profile,rel-lookup-table-converter,lower-comment-string,function(annotation-remarks),verify
```

`-Os`/`-Oz`：23.x 的 `opt` 已不支持（见 §6）；clang 实测为 O2 管线 + 函数属性 `optsize`（`-Os`）/
`optsize minsize`（`-Oz`）。

## 附录 B：`PassRegistry.def` 变换类条目归属核对表

从 `llvm/lib/Passes/PassRegistry.def`（release/23.x）机械提取，共 **374** 个变换类条目（`MODULE_PASS`、`MODULE_PASS_WITH_PARAMS`、`CGSCC_PASS(_WITH_PARAMS)`、`FUNCTION_PASS(_WITH_PARAMS)`、`LOOP_PASS(_WITH_PARAMS)`、`LOOPNEST_PASS`）。打印/查看/校验/空/触发崩溃类条目（`print*`、`dot-*`、`view-*`、`verify*`、`no-op-*`、`trigger-*`）未列出；其余每一条都能在 §3 的某个类别中找到归属（文档链接或不适用的原因）。

| 类别 | 注册名 |
|---|---|
| A–I | `adce` → `deadcode/aggressive-dead-code-elimination-adce.md` |
| A–I | `aggressive-instcombine` → `simplify/instruction-combining-instcombine.md` |
| A–I | `always-inline` → `ipo/function-inlining.md` |
| A–I | `argpromotion` → `ipo/argument-promotion.md` |
| A–I | `attributor-cgscc` → `ipo/attributor.md` |
| A–I | `attributor-light-cgscc` → `ipo/attributor.md` |
| A–I | `attributor-light` → `ipo/attributor.md` |
| A–I | `attributor` → `ipo/attributor.md` |
| A–I | `bdce` → [`deadcode/bit-tracking-dead-code-elimination-bdce.md`](opt/deadcode/bit-tracking-dead-code-elimination-bdce.md) |
| A–I | `callsite-splitting` → `cfg/call-site-splitting.md` |
| A–I | `chr` → `cfg/control-height-reduction-chr.md` |
| A–I | `codegenprepare` → `pre-isel/codegen-prepare.md` |
| A–I | `consthoist` → `simplify/constant-hoisting-consthoist.md` |
| A–I | `constmerge` → `simplify/constant-merging-constmerge.md` |
| A–I | `constraint-elimination` → `cfg/constraint-elimination.md` |
| A–I | `correlated-propagation` → `cfg/correlated-value-propagation-cvp.md` |
| A–I | `dce` → [`deadcode/dead-code-elimination-dce.md`](opt/deadcode/dead-code-elimination-dce.md) |
| A–I | `deadargelim` → `deadcode/dead-argument-elimination-deadargelim.md` |
| A–I | `dfa-jump-threading` → `cfg/jump-threading.md` |
| A–I | `div-rem-pairs` → `simplify/div-rem-pairs.md` |
| A–I | `dse` → `deadcode/dead-store-elimination-dse.md` |
| A–I | `early-cse` → `redundancy/early-common-subexpression-elimination-earlycse.md` |
| A–I | `expand-memcmp` → `pre-isel/merge-icmps.md` |
| A–I | `flatten-cfg` → `cfg/flatten-cfg.md` |
| A–I | `float2int` → `simplify/float-to-int-float2int.md` |
| A–I | `function-attrs` → [`infra/call-graph-and-function-attributes.md`](opt/infra/call-graph-and-function-attributes.md) |
| A–I | `globaldce` → `deadcode/dead-global-elimination-globaldce.md` |
| A–I | `globalopt` → `ipo/global-variable-optimization-globalopt.md` |
| A–I | `globalsplit` → `ipo/global-split.md` |
| A–I | `gvn-hoist` → `redundancy/gvn-hoist.md` |
| A–I | `gvn-sink` → `redundancy/gvn-sink.md` |
| A–I | `gvn` → `redundancy/global-value-numbering-gvn.md` |
| A–I | `hotcoldsplit` → `ipo/hot-cold-splitting.md` |
| A–I | `indvars` → `loop/induction-variable-simplification-indvars.md` |
| A–I | `infer-alignment` → `pre-isel/infer-alignment.md` |
| A–I | `inferattrs` → `ipo/function-attributes-inference.md` |
| A–I | `inline` → `ipo/function-inlining.md` |
| A–I | `instcombine` → `simplify/instruction-combining-instcombine.md` |
| A–I | `instsimplify` → `simplify/instruction-simplification-instsimplify.md` |
| A–I | `internalize` → `ipo/internalize.md` |
| A–I | `ipsccp` → `simplify/interprocedural-sccp-ipsccp.md` |
| A–I | `irce` → `cfg/iterative-range-check-elimination-irce.md` |
| A–I | `iroutliner` → `ipo/ir-outliner.md` |
| A–I | `jump-threading` → `cfg/jump-threading.md` |
| A–I | `lcssa` → [`infra/loop-analysis.md`](opt/infra/loop-analysis.md) |
| A–I | `licm` → `loop/loop-invariant-code-motion-licm.md` |
| A–I | `lnicm` → `loop/loop-invariant-code-motion-licm.md` |
| A–I | `loop-bound-split` → `cfg/loop-bound-split.md` |
| A–I | `loop-deletion` → `deadcode/loop-deletion.md` |
| A–I | `loop-distribute` → `loop/loop-distribution.md` |
| A–I | `loop-flatten` → `loop/loop-flatten-and-interchange.md` |
| A–I | `loop-fusion` → `loop/loop-fusion.md` |
| A–I | `loop-idiom` → `loop/loop-idiom-recognition.md` |
| A–I | `loop-instsimplify` → `loop/loop-instsimplify.md` |
| A–I | `loop-interchange` → `loop/loop-flatten-and-interchange.md` |
| A–I | `loop-load-elim` → `loop/loop-load-elimination.md` |
| A–I | `loop-predication` → `loop/loop-predication.md` |
| A–I | `loop-reduce` → `loop/loop-strength-reduction-lsr.md` |
| A–I | `loop-rotate` → `loop/loop-rotation.md` |
| A–I | `loop-simplify` → [`infra/loop-analysis.md`](opt/infra/loop-analysis.md) |
| A–I | `loop-simplifycfg` → `cfg/loop-simplify-cfg.md` |
| A–I | `loop-sink` → `loop/loop-sinking.md` |
| A–I | `loop-term-fold` → `cfg/loop-terminator-folding.md` |
| A–I | `loop-unroll-and-jam` → `loop/loop-unroll-and-jam.md` |
| A–I | `loop-unroll-full` → `loop/loop-unrolling.md` |
| A–I | `loop-unroll` → `loop/loop-unrolling.md` |
| A–I | `loop-versioning-licm` → `loop/loop-versioning-licm.md` |
| A–I | `loop-versioning` → `loop/loop-versioning-licm.md` |
| A–I | `mem2reg` → [`ssa/promote-memory-to-register-mem2reg.md`](opt/ssa/promote-memory-to-register-mem2reg.md) |
| A–I | `memcpyopt` → `redundancy/memcpy-optimization-memcpyopt.md` |
| A–I | `mergefunc` → `ipo/merge-functions.md` |
| A–I | `mergeicmps` → `pre-isel/merge-icmps.md` |
| A–I | `mldst-motion` → `redundancy/merged-load-store-motion.md` |
| A–I | `nary-reassociate` → `redundancy/nary-reassociate.md` |
| A–I | `newgvn` → `redundancy/global-value-numbering-gvn.md` |
| A–I | `partial-inliner` → `ipo/partial-inlining.md` |
| A–I | `reassociate` → `redundancy/reassociate.md` |
| A–I | `recompute-globalsaa` → [`infra/alias-analysis-and-memoryssa.md`](opt/infra/alias-analysis-and-memoryssa.md) |
| A–I | `rpo-function-attrs` → `ipo/function-attributes-inference.md` |
| A–I | `sccp` → `simplify/sparse-conditional-constant-propagation-sccp.md` |
| A–I | `separate-const-offset-from-gep` → `pre-isel/separate-const-offset-from-gep.md` |
| A–I | `separate-const-offset-from-gep` → `pre-isel/separate-const-offset-from-gep.md` |
| A–I | `simple-loop-unswitch` → `loop/loop-unswitching.md` |
| A–I | `simplifycfg` → `cfg/simplify-cfg-pass-architecture.md` |
| A–I | `sink` → `redundancy/sinking.md` |
| A–I | `slsr` → `simplify/straight-line-strength-reduce-slsr.md` |
| A–I | `speculative-execution` → `redundancy/speculative-execution.md` |
| A–I | `sroa` → `ssa/scalar-replacement-of-aggregates-sroa.md` |
| A–I | `strip-dead-prototypes` → `deadcode/dead-global-elimination-globaldce.md` |
| A–I | `tailcallelim` → `simplify/tail-call-elimination-tailcallelim.md` |
| A–I | `unreachableblockelim` → `deadcode/unreachable-block-elimination.md` |
| A | verify |
| A | verify |
| A | verify<cycles> |
| A | verify<domtree> |
| A | verify<loops> |
| A | verify<memoryssa> |
| A | verify<regions> |
| A | verify<safepoint-ir> |
| A | verify<scalar-evolution> |
| C | `elim-avail-extern` |
| E | `extra-simple-loop-unswitch-passes` |
| I | `select-optimize` |
| I | `typepromotion` |
| J | `complex-deinterleaving` |
| J | `expand-reductions` |
| J | `extra-vector-passes` |
| J | `interleaved-access` |
| J | `interleaved-load-combine` |
| J | `load-store-vectorizer` |
| J | `loop-idiom-vectorize` |
| J | `loop-vectorize` |
| J | `lower-matrix-intrinsics` |
| J | `replace-with-veclib` |
| J | `sandbox-vectorizer` |
| J | `scalarize-masked-mem-intrin` |
| J | `scalarizer` |
| J | `slp-vectorizer` |
| J | `vector-combine` |
| K | `alignment-from-assumptions` |
| K | `called-value-propagation` |
| K | `cg-profile` |
| K | `ctx-instr-gen` |
| K | `ctx-instr-lower` |
| K | `ctx-prof-flatten-prethinlink` |
| K | `ctx-prof-flatten` |
| K | `insert-gcov-profiling` |
| K | `instrprof` |
| K | `memprof-context-disambiguation` |
| K | `memprof-module` |
| K | `memprof-remove-attributes` |
| K | `memprof-use` |
| K | `memprof` |
| K | `pgo-force-function-attrs` |
| K | `pgo-icall-prom` |
| K | `pgo-instr-gen` |
| K | `pgo-instr-use` |
| K | `pgo-memop-opt` |
| K | `prof-inject` |
| K | `prof-verify` |
| K | `pseudo-probe-update` |
| K | `pseudo-probe` |
| K | `rel-lookup-table-converter` |
| K | `sample-profile` |
| K | `static-data-annotator` |
| L | `aa-eval` |
| L | `add-discriminators` |
| L | `alloc-token` |
| L | `annotation-remarks` |
| L | `annotation2metadata` |
| L | `assume-builder` |
| L | `assume-simplify` |
| L | `break-crit-edges` |
| L | `canon-freeze` |
| L | `canonicalize-aliases` |
| L | `check-debugify` |
| L | `count-visits` |
| L | `debugify` |
| L | `declare-runtime-libcalls` |
| L | `declare-to-assign` |
| L | `default` |
| L | `drop-unnecessary-assumes` |
| L | `embed-bitcode` |
| L | `expand-ir-insts` |
| L | `expand-variadics` |
| L | `extract-blocks` |
| L | `fatlto-pre-link` |
| L | `fix-irreducible` |
| L | `forceattrs` |
| L | `free-machine-function` |
| L | `func-properties-stats` |
| L | `function-simplification` |
| L | `helloworld` |
| L | `inject-tli-mappings` |
| L | `inline-asm-prepare` |
| L | `inliner-wrapper-no-mandatory-first` |
| L | `inliner-wrapper` |
| L | `instcount` |
| L | `instnamer` |
| L | `instrumentor` |
| L | `invalidate<all>` |
| L | `invalidate<all>` |
| L | `invalidate<all>` |
| L | `invalidate<all>` |
| L | `jump-table-to-switch` |
| L | `kernel-info` |
| L | `libcalls-shrinkwrap` |
| L | `lint` |
| L | `loop-extract` |
| L | `lower-atomic` |
| L | `lower-comment-string` |
| L | `lower-constant-intrinsics` |
| L | `lower-expect` |
| L | `lower-global-dtors` |
| L | `lower-guard-intrinsic` |
| L | `lower-invoke` |
| L | `lower-switch` |
| L | `lower-widenable-condition` |
| L | `lto-pre-link` |
| L | `lto` |
| L | `make-guards-explicit` |
| L | `metarenamer` |
| L | `mir-check-debugify` |
| L | `mir-debugify` |
| L | `mir-strip-debug` |
| L | `move-auto-init` |
| L | `name-anon-globals` |
| L | `no-op-cgscc` |
| L | `no-op-function` |
| L | `no-op-loop` |
| L | `no-op-loopnest` |
| L | `no-op-module` |
| L | `normalize` |
| L | `pa-eval` |
| L | `pre-isel-intrinsic-lowering` |
| L | `redundant-dbg-inst-elim` |
| L | `reg2mem` |
| L | `rewrite-symbols` |
| L | `scc-oz-module-inliner` |
| L | `strip-convergence-intrinsics` |
| L | `strip-dead-cg-profile` |
| L | `strip-dead-debug-info` |
| L | `strip-debug-declare` |
| L | `strip-gc-relocates` |
| L | `strip-nondebug` |
| L | `strip-nonlinetable-debuginfo` |
| L | `strip` |
| L | `structurizecfg` |
| L | `thinlto-pre-link` |
| L | `thinlto` |
| L | `transform-warning` |
| L | `trigger-crash-function` |
| L | `trigger-crash-module` |
| L | `trigger-verifier-error` |
| L | `trigger-verifier-error` |
| L | `unify-loop-exits` |
| M | `asan` |
| M | `assign-guid` |
| M | `atomic-expand` |
| M | `bounds-checking` |
| M | `cfguard` |
| M | `coro-annotation-elide` |
| M | `coro-cleanup` |
| M | `coro-early` |
| M | `coro-elide` |
| M | `coro-split` |
| M | `cross-dso-cfi` |
| M | `dfsan` |
| M | `drop-type-tests` |
| M | `dwarf-eh-prepare` |
| M | `dxil-upgrade` |
| M | `ee-instrument` |
| M | `fatlto-cleanup` |
| M | `function-import` |
| M | `gc-lowering` |
| M | `global-merge-func` |
| M | `global-merge` |
| M | `guard-widening` |
| M | `guard-widening` |
| M | `hipstdpar-interpose-alloc` |
| M | `hipstdpar-math-fixup` |
| M | `hipstdpar-select-accelerator-code` |
| M | `hwasan` |
| M | `indirectbr-expand` |
| M | `infer-address-spaces` |
| M | `inliner-ml-advisor-release` |
| M | `jmc-instrumenter` |
| M | `kcfi` |
| M | `lower-allow-check` |
| M | `lower-emutls` |
| M | `lower-ifunc` |
| M | `lowertypetests` |
| M | `module-inline` |
| M | `msan` |
| M | `noinline-nonprevailing` |
| M | `norecurse-lto-inference` |
| M | `nsan` |
| M | `objc-arc-contract` |
| M | `objc-arc-expand` |
| M | `objc-arc` |
| M | `openmp-opt-cgscc` |
| M | `openmp-opt-postlink` |
| M | `openmp-opt` |
| M | `partially-inline-libcalls` |
| M | `place-safepoints` |
| M | `rewrite-statepoints-for-gc` |
| M | `rtsan` |
| M | `safe-stack` |
| M | `sancov-module` |
| M | `sanmd-module` |
| M | `shadow-stack-gc-lowering` |
| M | `simplify-type-tests` |
| M | `sjlj-eh-prepare` |
| M | `stack-protector` |
| M | `tsan-module` |
| M | `tsan` |
| M | `tysan` |
| M | `wasm-eh-prepare` |
| M | `wholeprogramdevirt` |
| M | `win-eh-prepare` |
| N | `hardware-loops` |
| N | `loop-data-prefetch` |

测试目录（`llvm/test/Transforms/<PassName>/`，23.x 实测存在的与本文相关的目录）：

`ADCE`、`AggressiveInstCombine`、`ArgumentPromotion`、`Attributor`、`BDCE`、`CallSiteSplitting`、`CodeGenPrepare`、`ConstantHoisting`、`ConstantMerge`、`ConstraintElimination`、`CorrelatedValuePropagation`、`DCE`、`DFAJumpThreading`、`DeadArgElim`、`DeadStoreElimination`、`DivRemPairs`、`EarlyCSE`、`Float2Int`、`FunctionAttrs`、`FunctionSpecialization`、`GVN`、`GVNHoist`、`GVNSink`、`GlobalDCE`、`GlobalOpt`、`GlobalSplit`、`HotColdSplit`、`IRCE`、`IROutliner`、`IndVarSimplify`、`InferAlignment`、`InferFunctionAttrs`、`Inline`、`InstCombine`、`InstSimplify`、`Internalize`、`JumpThreading`、`LCSSA`、`LICM`、`LoopBoundSplit`、`LoopDeletion`、`LoopDistribute`、`LoopFlatten`、`LoopFusion`、`LoopIdiom`、`LoopInstSimplify`、`LoopInterchange`、`LoopLoadElim`、`LoopPredication`、`LoopRotate`、`LoopSimplify`、`LoopSimplifyCFG`、`LoopStrengthReduce`、`LoopUnroll`、`LoopUnrollAndJam`、`LoopVectorize`、`LoopVersioning`、`LoopVersioningLICM`、`Mem2Reg`、`MemCpyOpt`、`MergeFunc`、`MergeICmps`、`MergedLoadStoreMotion`、`NaryReassociate`、`NewGVN`、`PartialInlining`、`Reassociate`、`Reg2Mem`、`SCCP`、`SROA`、`SeparateConstOffsetFromGEP`、`SimpleLoopUnswitch`、`SimplifyCFG`、`Sink`、`SpeculativeExecution`、`StraightLineStrengthReduce`、`TailCallElim`、`TypePromotion`、`Util`。

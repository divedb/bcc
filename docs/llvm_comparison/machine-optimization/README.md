# 机器级优化（B5：Machine-Level Optimization）

> 后端 Phase B5：机器级优化（post-RA 前后）。在寄存器分配（B3）把虚拟寄存器改写成物理
> 寄存器、帧布局（B4）落下栈框架之后、进入 MC 层（B6）发射之前，LLVM 还会运行一整段
> "机器级优化"管线：pre-RA 的 SSA 形式机器优化（CSE、LICM、sinking、窥孔）、RA 后的
> copy 传播/分支折叠/伪指令展开，以及按概率做的块布局。本目录分析这段管线，并定义
> bcc 原生后端要吸收的最小子集——按路线图 M6，只做机器窥孔及其配套的 copy 消除与
> 返回块尾部合并，其余明确不做。
>
> | 项 | 内容 |
> |---|---|
> | 阶段编号 | B5 |
> | 优先级 | **P2** |
> | 实现状态 | 未实现（设计稿） |
> | 路线图映射 | M6（`../overview/implementation-roadmap.md`：机器窥孔 + 可选 post-RA 调度，可选部分负结果可接受） |
> | 基线 | LLVM = `/home/gc/llvm-project`（24.0.0git，`build/bin/clang-24`，本文 pass 名与管线行号逐条核实）；bcc = `main`（5962468 之后） |
> | 前置阶段 | B3 `../register-allocation/README.md`、B4 `../frame-lowering/README.md` |
> | 后继阶段 | B6 `../mc-layer/README.md` |
> | 本阶段文档 | `post-ra-machine-passes.md`、`bcc-machine-peephole.md` |

---

## 1. 阶段定位与设计目标

**pre-RA 段：SSA 形式上的机器优化。** 指令选择（B1）产出的 MIR 仍是 SSA 形式（虚拟寄存器
单定义、`PHI` 未消除），寄存器分配（B3）之前有一个优化窗口：`TargetPassConfig::addMachineSSAOptimization`
（`llvm/lib/CodeGen/TargetPassConfig.cpp:1182`）在这里依次放置尾部复制（`EarlyTailDuplicate`）、
PHI 化简（`OptimizePHIs`）、栈对象合并（`StackColoring`）、栈槽预分配（`LocalStackSlotAllocation`）、
死指令消除、目标 ILP 钩子、机器级 LICM（`EarlyMachineLICM`）、机器级 CSE（`MachineCSE`）、
指令下沉（`MachineSinking`）和机器级窥孔（`PeepholeOptimizer`），末尾再补一遍死指令消除。
这一段做的事情与 IR 级优化器（`../opt/` 体系）同名不同层：它处理的是 ISel 展开之后
才会暴露的模式（寻址折叠、flag 复用、subreg copy），IR 级 pass 看不见它们。bcc 的
立场（`post-ra-machine-passes.md` §3）：**这一整段不移植**——bcc 的指令选择器规模小、
展开模式少，IR 级优化（中端 M1 体系）已经在源头消灭了绝大部分冗余，机器 SSA 级的
CSE/LICM/sinking 在 bcc 的目标代码形态上没有足量收益。

**post-RA 段与布局：物理寄存器之后的清理与排布。** RA 改写完成后（加上 B4 的 PEI 落帧），
`addMachinePasses`（`TargetPassConfig.cpp:983`）继续运行：post-RA 下沉与栈帧收缩
（`PostRAMachineSinking`、`ShrinkWrap`）、PEI、然后 `addMachineLateOptimization`
（`:1397`：`MachineLateInstrsCleanup`、`BranchFolderPass`、`TailDuplicate`、
`MachineCopyPropagation`）、伪指令展开（`ExpandPostRAPseudos`）、隐式空指针检查
（`ImplicitNullChecks`，可选）、post-RA 调度、块布局（`MachineBlockPlacement`，按概率
/轮廓排链），最后是目标 `addPreEmitPass`/`addPreEmitPass2`（x86 的 `X86FixupLEAs` 等；
AArch64/RISCV 在这里做 `BranchRelaxation`，x86 交给 MC 层松弛）。这一段与 B2 的调度篇
（`../instruction-scheduling/bcc-post-ra-scheduler.md`）共享相邻 pass 的背景。bcc 的
立场：只取三件高频清理——copy 消除（CopyProp-lite）、返回块尾部合并（BranchFolder-lite）、
窥孔（Peephole，M6 的主体，见 `bcc-machine-peephole.md`）；布局、if-conversion、
隐式空检查、轮廓驱动的排链全部不做。

**在 `addMachinePasses` 中的位置**（完整逐 pass 标行号的图见 `post-ra-machine-passes.md` §2.5）：

```
addMachinePasses (TargetPassConfig.cpp:983)
├─ addMachineSSAOptimization (:1182)      ← pre-RA SSA 优化窗口（O1+）
│   EarlyTailDup → OptimizePHIs → StackColoring → LocalStackSlotAlloc
│   → DeadMIElim → addILPOpts → EarlyMachineLICM → MachineCSE
│   → MachineSinking → PeepholeOptimizer → DeadMIElim
├─ addPreRegAlloc (:1003)                  ← 目标钩子（x86: FixupSetCC/OptimizeLEAs…）
├─ addOptimizedRegAlloc (:1336)            ← RA 及其紧耦合段（B3 范围）
│   … → RegisterCoalescer → RenameIndependentSubregs → RAGreedy
│   → StackSlotColoring → MachineCopyPropagation → MachineLICM
├─ addPostRegAlloc (:1030)
├─ PostRAMachineSinking + ShrinkWrap (:1038-1039)
├─ PEI PrologEpilogCodeInserter (:1044)    ← B4 范围
├─ addMachineLateOptimization (:1397)      ← post-RA 优化窗口（B5 主场）
│   MachineLateInstrsCleanup → BranchFolder → TailDuplicate → MachineCopyPropagation
├─ ExpandPostRAPseudos (:1052)
├─ ImplicitNullChecks (:1057, 可选)
├─ post-RA scheduler (:1063-1069)          ← B2 范围
├─ addBlockPlacement → MachineBlockPlacement (:1076/:1432)
├─ addPreEmitPass (:1084)                  ← x86: ExecutionDomainFix/FixupLEAs…
└─ addPreEmitPass2 (:1176)                 ← AArch64/RISCV: BranchRelaxation；x86 无
```

**为什么是 P2**：bcc 是单目标（x86-64）小后端，P0/P1 的验收口径是"正确 + 规模可控"。
机器级优化里收益最稳定、实现面最小的是三类高频模式：copy 链（coalescer 消不掉的残余）、
重复的返回块尾部（每个分支都有 `ret` 序列）、以及 ISel/展开留下的局部冗余（`mov`、
`cmp 0`、`setcc+movzx`、`lea` 代数）。它们直接支撑 M6 的可量化验收（native 路径目标
体积 ≤ 2× `llc -O0`、coalescer 后 copy 占比 < 10%），故 P2；pre-RA 机器 SSA 段与布局段
收益依赖规模与轮廓数据，bcc 的函数与 CFG 都小，**明确降级为不做**而不是"以后再做"。

## 2. 核心算法总览

LLVM 三段机器优化 vs bcc M6 规划的总表（pass 均已逐一读源码核实，行号见
`post-ra-machine-passes.md`）：

| 分段 | LLVM pass（类，核实于 `llvm/lib/CodeGen/`） | bcc M6 规划 | 理由 |
|---|---|---|---|
| pre-RA SSA | `EarlyTailDuplicateLegacy`（`TailDuplication.cpp`） | 不做 | 无跨块复制收益场景（CFG 小，无 interpreter 式 computed goto 需要重新解因子） |
| pre-RA SSA | `OptimizePHIsLegacy`（`OptimizePHIs.cpp`） | 不做 | bcc 的 PHI 在 PHIElim-lite（B3）即消，无 DAG legalization 产生的 phi 环 |
| pre-RA SSA | `StackColoringLegacy`（`StackColoring.cpp`） | 不做（B4 交叉点） | 栈对象合并属 B4 帧布局的后续候选，见 `../frame-lowering/prologue-epilogue-and-stack-frame.md` |
| pre-RA SSA | `LocalStackSlotPass`（`LocalStackSlotAllocation.cpp`） | 不做 | bcc 帧偏移在 PEI-lite 一次定死，无寻址范围问题 |
| pre-RA SSA | `DeadMachineInstructionElim`（`DeadMachineInstructionElim.cpp`） | 并入窥孔 | 死指令判定（无 use 且无副作用）是窥孔改写后的清理步骤 |
| pre-RA SSA | `EarlyMachineLICM`/`MachineLICM`（`MachineLICM.cpp`） | 不做 | 循环体内不变量在 IR 级 LICM（若立项）处理；机器级重做无增量 |
| pre-RA SSA | `MachineCSELegacy`（`MachineCSE.cpp`） | 不做 | ISel 不产生跨块重复展开；IR 级 EarlyCSE（M1）已覆盖 |
| pre-RA SSA | `MachineSinkingLegacy`（`MachineSink.cpp`） | 不做 | 同上：下沉机会主要来自 IR 级形态，bcc 代码形状简单 |
| pre-RA SSA | `PeepholeOptimizerLegacy`（`PeepholeOptimizer.cpp`） | **做（bcc 版，RA 后）** | 位置不同：bcc 的窥孔统一放在 RA 后、发射前（M6），见 `bcc-machine-peephole.md` §3.2 |
| RA 后 | `MachineCopyPropagationLegacy`（`MachineCopyPropagation.cpp`） | **做（CopyProp-lite）** | coalescer（B3）消不掉的 copy 残余，M6 验收指标直接相关 |
| RA 后 | `MachineLateInstrsCleanupLegacy`（`MachineLateInstrsCleanup.cpp`） | 并入窥孔 | 冗余立即数/地址加载清理与窥孔规则同构，合并为一个 pass |
| RA 后 | `BranchFolderLegacy`（`BranchFolding.cpp`） | **做 lite 子集** | 只做返回块尾部合并（tail merge），不做分支转发/重排 |
| RA 后 | `TailDuplicateLegacy`（`TailDuplication.cpp`） | 不做 | 与尺寸目标冲突，且 bcc 无结构化 CFG 需求 |
| RA 后 | `ExpandPostRALegacy`（`ExpandPostRAPseudos.cpp`） | 属 B1/B6 | bcc 的伪指令在发射前展开（`../machine-ir/machine-ir-data-model.md`） |
| RA 后 | `ImplicitNullChecksLegacy`（`ImplicitNullChecks.cpp`） | 不做 | 需运行时 `.fault_maps` 支撑，超出范围 |
| RA 后 | `IfConverterLegacy`/`EarlyIfConverterLegacy`（`IfConversion.cpp`/`EarlyIfConversion.cpp`） | 不做 | 需可谓词化指令建模与预测收益模型；OoO 目标收益小 |
| RA 后 | `BranchRelaxationLegacy`（`BranchRelaxation.cpp`，AArch64/RISCV 于 `addPreEmitPass2`） | 不做（对照） | bcc 的等价物已在汇编器层实现：`MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`），见 `../mc-layer/bcc-assembler-vs-llvm-mc.md` |
| RA 后 | `MachineCombinerLegacy`（`MachineCombiner.cpp`） | 不做 | 目标驱动的等价替换需要 trace 模型；`lea` 代数化简以窥孔规则替代 |
| 布局 | `MachineBlockPlacementLegacy`（`MachineBlockPlacement.cpp`） | 不做 | 无轮廓数据；布局 = 选择序（`machine_codegen.md` 既定策略） |
| 布局 | `ExecutionDomainFixImpl`/`BreakFalseDeps`（`ExecutionDomainFix.cpp`/`BreakFalseDeps.cpp`） | 不做 | SSE/AVX 域与部分寄存器假依赖，归 B2 调度篇讨论 |

两篇主题文档：

- **`post-ra-machine-passes.md`（机器级优化 pass 全景）**——LLVM 侧逐 pass 全景：
  pre-RA SSA 段、RA 后段、布局段每个 pass 的目标/算法要点/关键类与函数/管线位置
  （含 `addMachinePasses` 精确行号总图），X86 目标实例，以及 bcc 侧的采纳顺序表
  （只取 CopyProp-lite / BranchFolder-lite / Peephole 三件，其余逐条说明不做及理由）。
  这是 B5 的"读 LLVM"文档，bcc 的实现决策以它为对照基准。
- **`bcc-machine-peephole.md`（bcc 机器窥孔设计）**——M6 主体设计：MBB 内滑动窗口的
  表驱动匹配-改写（`PeepholeRule`/`PeepholeMatcher`，规划于 `include/bcc/mi/peephole.hh`），
  逐条规则与判据（copy 消除、`setcc+movzx`、`test r,r`、`xor r,r`、push/pop、`leave`、
  fallthrough `jmp` 删除、`lea` 代数化简等），正确性红线（EFLAGS 活跃性、内存别名），
  与 LLVM `PeepholeOptimizer`/`X86` 专项 pass 的逐条对应表，以及差分门禁与验收。

可选 post-RA 调度（P3）不在本目录展开，见 `../instruction-scheduling/bcc-post-ra-scheduler.md`；
其"负结果可接受"条款（按实测数据决定是否启用）是路线图 M6 的明文约定。

## 3. 本目录文档索引

| 文档 | 类型 | 内容 |
|---|---|---|
| [post-ra-machine-passes.md](post-ra-machine-passes.md) | 主题（全景分析） | LLVM pre-RA SSA / post-RA / 布局三段 pass 逐个分析 + 管线位置总图 + bcc 采纳顺序 |
| [bcc-machine-peephole.md](bcc-machine-peephole.md) | 主题（设计稿） | bcc 机器窥孔：规则表、`PeepholeRule`/`PeepholeMatcher` API、EFLAGS 与内存红线、验收 |

## 4. 前置与后继

| 方向 | 阶段与文档 | 交接物 |
|---|---|---|
| 前置 | B3 寄存器分配：[../register-allocation/README.md](../register-allocation/README.md)（设计：[../register-allocation/bcc-regalloc-design.md](../register-allocation/bcc-regalloc-design.md)，coalescing：[../register-allocation/liveness-and-coalescing.md](../register-allocation/liveness-and-coalescing.md)） | 物理寄存器形态的 MIR；coalescer 消不掉的 copy 是 CopyProp-lite 的输入 |
| 前置 | B4 帧布局：[../frame-lowering/README.md](../frame-lowering/README.md)（[../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)） | 定稿的 prologue/epilogue（push/pop、`leave` 规则的处理对象）与最终帧偏移 |
| 后继 | B6 MC 层：[../mc-layer/README.md](../mc-layer/README.md)（[../mc-layer/asm-printer-and-mcinst.md](../mc-layer/asm-printer-and-mcinst.md)、[../mc-layer/bcc-assembler-vs-llvm-mc.md](../mc-layer/bcc-assembler-vs-llvm-mc.md)） | 优化后的最终 MIR 序列，交给发射（MI→编码字节，经 `as/` 层） |

数据模型与管线的公共背景在 B0：[../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)
（EFLAGS 隐式 def/use 的建模——窥孔正确性红线依赖它）与
[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)（bcc 机器管线总图）。

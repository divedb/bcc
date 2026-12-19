# 寄存器分配（B3：Register Allocation）

> 把指令选择输出的"无限虚拟寄存器"世界收敛到"有限物理寄存器 + 溢出槽"的世界：
> 这是机器后端中 bcc 必须从零自研的最大一块新算法。本目录先给出贯穿 B3 的公共底座——
> 活跃性分析（SlotIndexes/LiveIntervals）、PHI 消除、两地址修复与 COPY 合并——
> 再分别展开 LLVM 三大分配器（fast/basic/greedy）与 bcc 分三阶段（RA-1→RA-2→RA-3）
> 的落地设计。基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建
> `build/bin/clang-24`，路径与行号逐条核实）；bcc = `main` 分支（5962468 之后）。
>
> | 项 | 内容 |
> |---|---|
> | 目录优先级 | P0（路线图 M4/M5 的核心：M4=RA-1，M5=RA-2/RA-3） |
> | LLVM 参照 | `llvm/lib/CodeGen/TargetPassConfig.cpp`（RA 块）、`llvm/lib/CodeGen/LiveIntervals.cpp`、`llvm/lib/CodeGen/SlotIndexes.cpp`、`llvm/lib/CodeGen/PHIElimination.cpp`、`llvm/lib/CodeGen/TwoAddressInstructionPass.cpp`、`llvm/lib/CodeGen/RegisterCoalescer.cpp`、`llvm/lib/CodeGen/RegAllocFast.cpp`、`llvm/lib/CodeGen/RegAllocBasic.cpp`、`llvm/lib/CodeGen/RegAllocGreedy.cpp` |
> | 主题文档 | `liveness-and-coalescing.md`（P0）、`llvm-regalloc-allocators.md`（P1）、`bcc-regalloc-design.md`（P0） |
> | 前置 | `../machine-ir/`（B0：`MachineRegisterInfo`、`MachineInstr`、`COPY`/`PHI` 伪指令） |
> | 后继 | `../frame-lowering/`（B4：PEI 消费 RA 结果）、`../machine-optimization/`（B5） |
> | 实现状态 | 未实现（设计稿；bcc 当前把 RA 全部委托给外部 `llc`） |

---

## 1. 阶段定位与设计目标

### 1.1 RA 要解决什么

指令选择（B1）输出 SSA 形态的机器 IR：每个值都活在一个虚拟寄存器（vreg）里，
vreg 数量没有上限；而 x86-64 只有 16 个 GPR（其中 `rsp`/`rbp` 常年被帧占用、
`rax` 等 caller-saved 跨调用即逝）。寄存器分配的任务是把每个 vreg 映射到某个
物理寄存器，映射不下时把值搬进栈上的**溢出槽**（spill slot），并在正确的位置
插入 store/load。这是图着色 NP 完全问题，所有生产编译器都用启发式近似。

**贯穿示例**：一个在 3 个块都活跃的 vreg `%3`——`entry` 里定义、`loop` 里累加、
`exit` 里返回。活跃性层给 `%3` 算出横跨三块的段列表；若 `%3` 是 phi 目的地，
PHI 消除先把它变成 `COPY` 对；合并器把 `COPY` 吃掉（vreg 合并）；分配器给它挑
`rbx`（callee-saved，跨块不被调用破坏），若当时 `rbx` 被更重的区间占着则溢出到
栈槽，在每个定义后插 store、每个使用前插 load。

### 1.2 LLVM 的 RA 块全图（核实自 `TargetPassConfig.cpp`）

O1+ 的优化管线走 `TargetPassConfig::addOptimizedRegAlloc`（:1336），
完整顺序（仅列本目录关心的主体）：

```
DetectDeadLanes → InitUndef → ProcessImplicitDefs → UnreachableMachineBlockElim
  → [EnableSSAMachineScheduler 时: LiveIntervals → SSAMachineScheduler]
  → LiveIntervals → MachineLoopInfo
  → PHIElimination            # SSA 在此终结：phi → COPY 对
  → TwoAddressInstructionPass # x86 双地址约束：插 COPY 修复 tied operands
  → RegisterCoalescer         # COPY 合并：vreg 两两 join
  → RenameIndependentSubregs → [pre-RA MachineScheduler]
  → RA（RAGreedy 默认；-regalloc= 可换 basic/fast/pbqp）
  → addPreRewrite → VirtRegRewriter（vreg→physreg 改写、删死 COPY）
  → RegAllocScoring → StackSlotColoring → MachineCopyPropagation → MachineLICM
```

`-O0` 走 `addFastRegAlloc`（:1322）：`PHIElimination` → `TwoAddressInstructionPass`
（条件性；`RegAllocFast` 自己改写 tied operands 时不加）→ `RegAllocFast`——
没有 LiveIntervals、没有合并器，块局部分配 + 现场溢出。分配器选择由
`createTargetRegisterAllocator`（:1258）/`createRegAllocPass`（:1274）决定，
`-regalloc=` 永远优先于目标默认。管线时序总表见
`../machine-ir/machine-pass-pipeline.md`。

### 1.3 bcc 的映射：M4 → M5

| 路线图 | 交付 | 对标 LLVM | 优先级 |
|---|---|---|---|
| M4 | RA-1：块局部分配 + PEI-lite | `RegAllocFast` 的设计（RAFast 式 first-def-assign、边界溢出） | P0 |
| M5 | RA-2：Poletto-Sarkar 线性扫描（全局 `LiveIntervals`） | LLVM 跳过了线性扫描（`RABasic`→`RAGreedy`），但它是 bcc 尺寸的标准第二级 | P0 |
| M5 | RA-3：greedy-lite（assign/evict/spill，无分裂臂） | `RAGreedy` 的 `selectOrSplit` 去掉 split 分支 | P1 |

PHI 消除 + 两地址修复 + COPY 合并是 RA-1 之前就必须有的前置 pass
（活跃性与合并，见 `liveness-and-coalescing.md`）；bcc 的 MI 层（B0）已在
设计上对齐"ISel 只产 vreg"的纪律，使 RA 成为唯一接触物理寄存器的阶段——
这是 LLVM 十余年验证过的中央决策。

---

## 2. 核心算法总览

### 2.1 活跃性与合并（`liveness-and-coalescing.md`，P0）

LLVM 用 `SlotIndexes` 给每条指令编 4 个 slot（`Slot_Block`/`Slot_EarlyClobber`/
`Slot_Register`/`Slot_Dead`，`InstrDist = 16`），`LiveIntervals` 把每个 vreg 的
活跃域表示为 slot 空间上的有序 `Segment` 列表（每段挂 `VNInfo` 值编号），
干涉查询由逐物理寄存器单元的 `LiveIntervalUnion` 并集树（`LiveRegMatrix`）承担。
RA 前的三个变换 pass——`PHIElimination`（phi→`COPY` 对）、
`TwoAddressInstructionPass`（tied operand 插修复 `COPY` + commute 改造）、
`RegisterCoalescer`（`CoalescerPair` 逐条 COPY 尝试 join，`JoinVals` 逐值判
干涉）——决定了分配器看到的区间形状；`CalcSpillWeights` 的
`normalizeSpillWeight`（`UseDefFreq / (Size + 25*InstrDist)`）给出溢出权重。
bcc 版裁剪：无 subreg lane（不做 `DetectDeadLanes`）、单寄存器类（无 bank/类
膨胀问题）、合并走 union-find 整段 join。

### 2.2 LLVM 的三个分配器（`llvm-regalloc-allocators.md`，P1）

`RegAllocFast`（`-O0`）：块内走查、首个 def 领空闲物理寄存器、用尽即现场
spill，无区间无干涉图。`RABasic`：全局区间 + 贪心 assign-or-spill（无逐出/
分裂），如今主要是教学台阶。`RAGreedy`（生产主力）：按溢出权重降序出队，
`selectOrSplit` 里依次尝试指派（`LiveRegMatrix` 查干涉）→ 逐出（`EvictionCost`
加权比较）→ 分裂（`SplitKit` + `SpillPlacement` min-cut）→ 溢出（`InlineSpiller`
+ remat），最后 `VirtRegRewriter` 改写物理寄存器。

### 2.3 bcc 的三阶段设计（`bcc-regalloc-design.md`，P0）

RA-1 直接复刻 `RegAllocFast` 的设计骨架（~300 行，正确性闸门=全语料差分）；
RA-2 用线性扫描吃掉全局分配（`LiveIntervals`-lite 按 start 排序、active 表、
溢出取最远端点或按权重）；RA-3 升级为 greedy-lite：权重序 + 提示序指派 +
逐出（带逐出深度防乒乓）+ 常量 remat + 溢出，无分裂。三阶段共享同一套
`MachineRegisterInfo`/`LiveIntervals`/重写代码，RA-3 结构上吞并 RA-2
（如同 `RABasic`→`RAGreedy` 共用机制）。

---

## 3. 本目录文档索引

| 文档 | 优先级 | 内容 |
|---|---|---|
| [`liveness-and-coalescing.md`](./liveness-and-coalescing.md) | P0 | SlotIndexes/LiveIntervals/LiveRegMatrix 活跃性底座；PHI 消除、两地址修复、COPY 合并（`PHIElimination`/`TwoAddressInstructionPass`/`RegisterCoalescer`）；bcc 的 `MachineRegisterInfo`、合并-lite 与 PHI 消除设计 |
| [`llvm-regalloc-allocators.md`](./llvm-regalloc-allocators.md) | P1 | `RegAllocFast`/`RABasic`/`RAGreedy` 三分配器：干涉查询、逐出、分裂、溢出、remat、溢出权重 |
| [`bcc-regalloc-design.md`](./bcc-regalloc-design.md) | P0 | bcc RA-1/RA-2/RA-3 三阶段落地：数据结构、伪代码、文件变更、测试与验收 |

---

## 4. 前置与后继

- **前置**：
  - [`../machine-ir/machine-ir-data-model.md`](../machine-ir/machine-ir-data-model.md)——
    `MachineFunction`/`MachineInstr`/`MachineRegisterInfo`/`COPY`/`PHI` 伪指令，
    RA 的一切输入都由 B0 定义；
  - [`../machine-ir/machine-pass-pipeline.md`](../machine-ir/machine-pass-pipeline.md)——
    bcc 机器 pass 管线与驱动框架，RA 块作为其中一段挂接。
- **后继**：
  - [`../frame-lowering/prologue-epilogue-and-stack-frame.md`](../frame-lowering/prologue-epilogue-and-stack-frame.md)——
    PEI 消费 RA 结果：统计用到的 callee-saved 寄存器、分配溢出槽帧偏移、
    把 `FrameIndex` 换成 `[rsp±off]`、插 prologue/epilogue；
  - [`../machine-optimization/`](../machine-optimization/)——post-RA 窥孔
    （coalescer 漏下的 COPY 由 `MachineCopyPropagation` 类 pass 清理）。
- 横向：pre-RA/SSA 调度与 post-RA 调度的取舍见
  [`../instruction-scheduling/bcc-post-ra-scheduler.md`](../instruction-scheduling/bcc-post-ra-scheduler.md)。

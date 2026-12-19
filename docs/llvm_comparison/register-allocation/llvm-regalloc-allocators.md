# LLVM 寄存器分配器（LLVM Register Allocators）

> 本篇是 bcc 后端 Phase B3（寄存器分配）的 LLVM 侧机制分析：逐一剖析 LLVM 的分配器家族
> ——`RegAllocFast`（`-O0` 块局部）、`RABasic`（贪心子集基线）、`RAGreedy`（生产主力，权值
> 排序的 assign / evict / split / spill 四臂决策）、`PBQP`（可插拔求解器）——以及它们的共同
> 骨架 `RegAllocBase`、决策后的 `VirtRegRewriter` 重写、`StackSlotColoring` 溢出槽合并，和与
> PEI 的 callee-saved 衔接。所有类名、入口函数与管线顺序均在 LLVM 24.0.0git 源码中逐条核实。
> bcc 的分阶段落地设计（RA-1/RA-2/RA-3）见本目录 [bcc-regalloc-design.md](bcc-regalloc-design.md)。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | LLVM 机制分析文档（B3 主题之二） |
> | LLVM 参照 | `llvm/lib/CodeGen/RegAllocBase.h/.cpp`、`RegAllocGreedy.cpp/.h`、`RegAllocBasic.cpp/.h`、`RegAllocFast.cpp`、`RegAllocPBQP.cpp`、`RegAllocEvictionAdvisor.cpp/.h`、`RegAllocPriorityAdvisor.cpp/.h`、`CalcSpillWeights.cpp/.h`、`SplitKit.cpp/.h`、`SpillPlacement.cpp`、`InlineSpiller.cpp`、`LiveRangeEdit.cpp/.h`、`Rematerializer.cpp`、`VirtRegMap.cpp/.h`、`StackSlotColoring.cpp`、`PrologEpilogInserter.cpp`、`TargetPassConfig.cpp` |
> | 依赖 | [machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)（RA 在机器管线中的位置）、[liveness-and-coalescing.md](liveness-and-coalescing.md)（`LiveIntervals`/coalescer 前置） |
> | 被依赖 | [bcc-regalloc-design.md](bcc-regalloc-design.md)（bcc RA-1/2/3 的 LLVM 依据）、[frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)（PEI 衔接） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿；bcc 现阶段 RA 全部委托外部 `llc`） |

---

## 1. 阶段原理（Phase Overview）

寄存器分配把无限多的虚拟寄存器（vreg）映射到目标架构有限多的物理寄存器（preg）上，
放不下的活跃值写入栈槽（spill slot）。它是 LLVM 代码生成中最后一段"与目标无关、但与
目标寄存器集强相关"的核心算法，位于 MIR 管线的中后段（前置见
[liveness-and-coalescing.md](liveness-and-coalescing.md)）。

LLVM 的架构决策可以概括为三条：

1. **单一骨架，多分配器**：所有区间型分配器共享 `RegAllocBase` 驱动骨架——出队一个
   `LiveInterval`，调用 `selectOrSplit()` 决定"分配哪个物理寄存器，还是分裂/溢出"，把
   新产生的区间重新入队，直到队列为空（`llvm/lib/CodeGen/RegAllocBase.h:60-64`：
   "Register allocators must override the selectOrSplit() method … must also override
   enqueue/dequeue to provide an assignment order"）。算法差异（basic/greedy/PBQP）
   全部落在 `selectOrSplit` 的策略里，`-regalloc=` 命令行即可切换。
2. **在线干扰检查，而非构建干扰图**：`RegAllocBase.h` 文件头明示两个设计原则——
   "If virtual and physical register liveness is modeled using intervals, then
   on-the-fly interference checking is cheap" 与 "Register allocation complexity, and
   generated code performance is determined by the effectiveness of live range
   splitting rather than optimal coloring"（`RegAllocBase.h:14-20`）。干扰查询围绕
   `LiveIntervalUnion` 与 `LiveRegMatrix` 展开，惰性缓存、增量失效。
3. **决策与改写分离**：分配器只产出 vreg→preg 的映射（`VirtRegMap`）；真正的操作数
   改写、kill 标志、live-in 重建由 `VirtRegRewriter`（`VirtRegMap.cpp`）完成——
   文件注释称之为 "the last of the register allocator passes"
   （`VirtRegMap.cpp:207`）。

四个分配器的定位一览：

| 分配器 | 文件 | 算法 | 生产用途 |
|---|---|---|---|
| `RegAllocFast` | `RegAllocFast.cpp`（约 2200 行） | 块局部、向后扫块、溢出即取即用 | `-O0` 默认 |
| `RABasic` | `RegAllocBasic.cpp` | 全局区间 + 无逐出/无分裂的贪心 | 测量基线 |
| `RAGreedy` | `RegAllocGreedy.cpp`（3135 行） | 权值优先队列 + assign/evict/split/spill | `-O1` 及以上默认 |
| `PBQP` | `RegAllocPBQP.cpp` | Partitioned Boolean Quadratic Programming 求解 | 实验性、按需选用 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 文件 | 核心类/函数 | 职责 |
|---|---|---|
| `llvm/lib/CodeGen/RegAllocBase.h/.cpp` | `RegAllocBase`（抽象基类）、`allocatePhysRegs()`（.h:104 / .cpp:90）、`selectOrSplit()`（纯虚，.h:137）、`enqueue/dequeue`（.h:124-131） | 分配驱动骨架：种子物理区间 → 出队 → 决策 → 登记映射 → 新区间入队 |
| `llvm/lib/CodeGen/RegAllocGreedy.cpp/.h` | `RAGreedy : public RegAllocBase, private LiveRangeEdit::Delegate`（.h:57）；legacy 包装 `RAGreedyLegacy : public MachineFunctionPass`（.cpp:154，pass 名 `"greedy"`，:304） | 生产分配器；`ExtraRegInfo` 记录每个 vreg 的 `LiveRangeStage` 与 cascade 号（.h:65-70，注释 "Eviction loop prevention"） |
| `llvm/lib/CodeGen/RegAllocBasic.cpp/.h` | `RABasic`（.h:41） | 最小实现：按 spill weight 优先、无寄存器即溢出（.h:36-39 自述 "not practical in production but provides a useful baseline"） |
| `llvm/lib/CodeGen/RegAllocFast.cpp` | `RegAllocFast : public MachineFunctionPass`（:443），实现体 `RegAllocFastImpl`；pass 名 `"regallocfast"`（:485） | `-O0` 块局部分配器 |
| `llvm/lib/CodeGen/RegAllocPBQP.cpp` | `RegAllocPBQP`（pass 名 `"regallocpbqp"`，:535） | PBQP 求解器分配器 |
| `llvm/include/llvm/CodeGen/RegAllocEvictionAdvisor.h` + `llvm/lib/CodeGen/RegAllocEvictionAdvisor.cpp` | `RegAllocEvictionAdvisor`（策略接口）、`DefaultEvictionAdvisor`、`EvictionCost`（.h:78-96） | 逐出策略；`EvictionCost{BrokenHints, MaxWeight}` 字典序比较 |
| `llvm/lib/CodeGen/RegAllocPriorityAdvisor.cpp/.h` | `RegAllocPriorityAdvisor` 接口、`DefaultPriorityAdvisor::getPriority` | 入队优先级（区间大小，含局部区间顺序分配特例） |
| `llvm/lib/CodeGen/MLRegAllocEvictAdvisor.cpp`、`MLRegAllocPriorityAdvisor.cpp` | ML 推理版 advisor；`RegAllocScoringLegacy`（:137，pass 名 `"regalloc-scoring"`） | 学习型逐出/优先级策略（训练日志注入） |
| `llvm/lib/CodeGen/CalcSpillWeights.cpp/.h` | `VirtRegAuxInfo::calculateSpillWeightsAndHints()`（.cpp:40）、`normalizeSpillWeight`（.h:35-43） | 溢出权重：`(Σ use/def 频率) / (size + 25×InstrDist)` |
| `llvm/lib/CodeGen/SplitKit.cpp/.h` | `SplitAnalysis`、`SplitEditor`（.h:261 起；`splitSingleBlock/splitLiveThroughBlock/splitRegInBlock/splitRegOutBlock/finish`，`ComplementSpillMode` .h:281） | 活跃区间分裂工具箱 |
| `llvm/lib/CodeGen/SpillPlacement.cpp` | `SpillPlacement`（pass 名 `"spill-code-placement"`） | 按 CFG 边束建模 Hopfield 网络，求分裂/重载点的最小代价放置 |
| `llvm/lib/CodeGen/EdgeBundles.cpp` | `EdgeBundles` | CFG 边分束分析（SpillPlacement 的图结构） |
| `llvm/lib/CodeGen/InterferenceCache.cpp` | `InterferenceCache`（文件头 :9："remembers per-block interference in LiveIntervalUnions"） | 逐块干扰查询缓存，加速 greedy 的候选扫描 |
| `llvm/lib/CodeGen/InlineSpiller.cpp` | `InlineSpiller::spill`（:218，实现 `Spiller::spill` 接口，`Spiller.h:40`）、`foldMemoryOperand`（:1203） | 内联溢出器：直接改写 MIR 插入 store/load，并把溢出访问折入指令 |
| `llvm/lib/CodeGen/LiveRangeEdit.cpp/.h` | `LiveRangeEdit`（.cpp:9-10："represents changes done to a virtual register when it is spilled or split"）、`canRematerializeAt/rematerializeAt`（.h:178-189） | 溢出/分裂的"编辑单据"：新建 vreg、插 spill 代码、回调委托 |
| `llvm/lib/CodeGen/Rematerializer.cpp` | MIR 级重物化辅助（文件头 :9-11） | 重物化的目标无关支撑 |
| `llvm/lib/CodeGen/VirtRegMap.cpp/.h` | `VirtRegMap`（`Virt2PhysMap : IndexedMap<MCRegister, VirtReg2IndexFunctor>`，.h:39-44）、`VirtRegRewriter`（.cpp:214）、`VirtRegRewriter::rewrite()`（.cpp:654） | vreg→preg 映射与最终重写 |
| `llvm/lib/CodeGen/StackSlotColoring.cpp` | `StackSlotColoring`（`DEBUG_TYPE "stack-slot-coloring"`，:50） | 溢出槽图着色合并 |
| `llvm/lib/CodeGen/PrologEpilogInserter.cpp` | `PEIImpl`、`spillCalleeSavedRegs`（:663）、`assignCalleeSavedSpillSlots`（:455） | PEI：callee-saved 保存/恢复与帧布局 |

### 2.2 执行流程

**(a) 优化管线中的位置**（`TargetPassConfig.cpp::addOptimizedRegAlloc`，已逐行核实）：

```
DetectDeadLanes → InitUndef → ProcessImplicitDefs
→ UnreachableMachineBlockElim
→ LiveIntervals
→ MachineLoopInfo → PHIElimination
→ TwoAddressInstructionPass
→ RegisterCoalescer
→ RenameIndependentSubregs
→ MachineScheduler（pre-RA 调度）
→ [createRegAllocPass(true)]            ← 默认 RAGreedy
→ addPreRewrite
→ VirtRegRewriter
→ RegAllocScoring（no-op，除非在训练 ML 策略）
→ StackSlotColoring
→ addPostRewrite → MachineCopyPropagation → MachineLICM
```

`-O0` 走 `addFastRegAlloc()`：`PHIElimination → TwoAddressInstructionPass（目标启用
`enableTiedFastRegAlloc` 时由 `RegAllocFast` 自行降级 tied operands，可省略）→
RegAllocFast → VirtRegRewriter`。显式给出 `-regalloc=` 会改变该分支：只有 `fast`
使用非优化管线（`getOptimizeRegAlloc()`，`TargetPassConfig.cpp:1244-1253`）。

**(b) `RegAllocBase::allocatePhysRegs()` 主循环**（`RegAllocBase.cpp:90-150`）：

```
seedLiveRegs()                                  # 物理 regunit 区间种入矩阵
while (LI = dequeue()):
  if LI 已无 nodbg 使用者: 删除区间，跳过        # spill 器合并 snippet 后可能变死
  Matrix->invalidateVirtRegs()                  # 区间可能已变，失效干扰查询缓存
  PhysReg = selectOrSplit(LI, SplitVRegs)       # 分配器策略臂（唯一虚函数）
  if PhysReg 无效: getErrorAssignment 报错降级   # inline asm 耗尽寄存器等
  else if PhysReg 有效: Matrix->assign(LI, PhysReg)
  for R in SplitVRegs: enqueue(新的分裂子区间)
postOptimization()                              # spiller 收尾 + 删除被 remat 取代的 def
```

**(c) `RAGreedy::selectOrSplitImpl` 决策臂**（`RegAllocGreedy.cpp:2773-2830`）：

1. **tryAssign（:537）**：按 `AllocationOrder`（hint 优先，其次类内顺序）逐个查
   `LiveRegMatrix::checkInterference`，命中 hint 寄存器立即返回；错过 simple hint 时
   先尝试 `canEvictHintInterference` 轻量逐出，不行则 `trySplitAroundHintReg` 在冷块
   分裂，最后对"有使用代价的寄存器"（如首个 CSR）做 `tryEvict` 换更便宜的选择。
2. **tryEvict（:742）**：交给 `EvictionAdvisor->tryFindEvictionCandidate`，成功则
   `evictInterference`（:625）解除被逐出者的分配并重新入队。
3. **分裂**：区间第一次出队时不急着分裂（"The first time we see a live range, don't
   try to split or spill. Wait until the second time"，:2828-2830 附近），等所有更小
   区间分配完、干扰图更清晰后，按 `Stage` 进入 `tryLocalSplit`（:1777，块内
   "around use" 分裂）或 `trySplit`（:2008，全局分裂；`calcGapWeights` :1694 估算每个
   间隙需要逐出的最大权重）。
4. **溢出**：`Spiller::spill(LiveRangeEdit&)` → `InlineSpiller` 直接改写 MIR。

**(d) 逐出的护栏：cascade 号**（`RegAllocGreedy.cpp:628-631` 源码注释）：

> "Make sure that VirtReg has a cascade number, and assign that cascade number to
> every evicted register. These live ranges than then only be evicted by a newer
> cascade, preventing infinite loops."

`evictInterference` 给当前 vreg 取号（`getOrAssignNewCascade`），并把该号传递给每个被
逐出的 vreg；`DefaultEvictionAdvisor::canEvictInterferenceBasedOnCost`
（`RegAllocEvictionAdvisor.cpp:255-347`）拒绝逐出 cascade **相同或更新**的区间——只允许
向"更老的 cascade"方向传播，从机制上杜绝 A 逐出 B、B 又逐出 A 的乒乓。另有
`isUrgentEviction` 例外路径（以 10×copy cost 计入 `BrokenHints`，:308-311），以及
`-regalloc-eviction-max-interference-cutoff`（:56，超过该数量即宣布不可逐出，默认
编译成本保护）。

**(e) 重写与溢出槽合并**：

- `VirtRegRewriter::run`（`VirtRegMap.cpp:346-379`）先 `LIS->addKillFlags(VRM)`
  （趁 vreg 还在，:353），再 `addMBBLiveIns()` 重建物理寄存器的块入口活跃，然后
  `rewrite()`（:654）逐操作数 `MO.setReg(VRM->getPhys(VirtReg))`；遇到
  `RegMask` 操作数顺带 `MRI->addPhysRegsUsedFromRegMask`（:661-663）；处理子寄存器
  操作数时补 `SuperKills/SuperDeads/SuperDefs` 隐式操作数；恒等 COPY
  （`handleIdentityCopy`）当场删除；最后 `VRM->clearAllVirt()`、`MRI->clearVirtRegs()`。
- `StackSlotColoring`（`addOptimizedRegAlloc` 尾段排队，`TargetPassConfig.cpp:1376`）用
  `LiveStacks` 的槽区间做图着色：不重叠的溢出槽共用栈字节（`ColorSlots` :358），
  顺带删除被合并暴露的死访问（`RemoveDeadStores` :455），统计键 `NumEliminated`、
  `NumDead`（:52-53）。

### 2.3 算法与数据结构

**(a) 溢出权重**（`CalcSpillWeights.h:35-43`，注释原文给出公式）：

```
weight = (Σ per-instr (isDef + isUse) × blockFreq) × remat折扣 × 类缩放因子
normalizeSpillWeight(UseDefFreq, Size, NumInstr) = UseDefFreq / (Size + 25×InstrDist)
```

- 单指令权重 `LiveIntervals::getSpillWeight`（`LiveIntervals.cpp:1056-1065`）：
  `(isDef + isUse) × MBFI->getBlockFreqRelativeToEntryBlock(MBB)`，`optsize` 时退化为
  仅计数。
- 重物化区间权重打五折（`CalcSpillWeights.cpp:396-398`："If all of the definitions of
  the interval are re-materializable, it is a preferred candidate for spilling"）。
- 零长度且不跨 regmask 的区间 `markNotSpillable()`（:380-392），分配时永不溢出。
- 分母加 `25×InstrDist` 的作用（.h:37-41 注释）："small intervals have a spill weight
  that is mostly proportional to the number of uses, while large intervals get a
  spill weight that is closer to a use density"。

**(b) 入队优先级**：`PQueue = std::priority_queue<std::pair<unsigned, unsigned>>`
（`RegAllocGreedy.h:157`），键 = `PriorityAdvisor->getPriority(LI)`
（`RegAllocGreedy.cpp:442-449`）。默认实现（`DefaultPriorityAdvisor::getPriority`，
`RegAllocPriorityAdvisor.cpp:445` 起）以**区间大小**为主键；分裂产物（`RS_Split`）
推迟到队尾；超大区间强制全局顺序（防止病态溢出）；单块局部区间按线性指令序出队，
使无干扰时得到最优着色。

**(c) 干扰查询与缓存**：`LiveRegMatrix` 提供 `checkInterference / assign / unassign /
checkRegMaskInterference`（`LiveRegMatrix.h:120-178`）；矩阵按寄存器单元（regunit）
维护 `LiveIntervalUnion`，`LiveIntervalUnion::Query` 惰性求交并缓存
`interferingVRegs()`；`InterferenceCache` 进一步缓存"块 × 物理寄存器"粒度的干扰光标
（`InterferenceCache.cpp:9`）。RegMask 干扰由 `LiveIntervals` 收集调用点的
`RegMaskSlots`（`LiveIntervals.cpp:280-317`）供矩阵查询。

**(d) 逐出代价模型**：`EvictionCost { unsigned BrokenHints; float MaxWeight; }`
（`RegAllocEvictionAdvisor.h:78-96`），字典序 `<`：先比破坏 hint 数，再比最大被逐权重。
候选扫描（`canEvictInterferenceBasedOnCost`）的硬约束：只可逐 vreg 干扰
（`IK_VirtReg`，:261）；干扰数 ≥ cutoff 直接放弃（:286-288）；不逐 spill 产物
（`RS_Done`，:279）；被 last-chance recoloring 固定的区间不可逐（:275）。

**(e) 分裂与放置**：`SplitEditor`（`SplitKit.h:261` 起）按块类型切分区间
（`splitSingleBlock / splitLiveThroughBlock / splitRegInBlock / splitRegOutBlock`），
`finish()` 收尾并输出区间映射；补集区间的溢出策略由 `ComplementSpillMode`
（`SM_Partition/SM_Size/SM_Speed`，`SplitKit.h:281-287`；命令行 `-split-spill-mode`
`RegAllocGreedy.cpp:88-93`，默认 `SM_Speed`）控制。分裂点选择由 `SpillPlacement`
完成：每条 CFG 边束是一个 Hopfield 网络节点，块约束按块频率计为偏置，透明块成为
带权连接，能量函数
`E = -Σ_n V_n × (B_n + Σ_{n,m linked by b} V_m × F_b)`
即期望溢出代码执行频率，迭代保证收敛到局部极小（`SpillPlacement.cpp:11-24`）。

**(f) 溢出与重物化**：`InlineSpiller`（文件头 :9-11）"modifies the machine function
directly instead of inserting spills and restores in VirtRegMap"——def 后插 store、
use 前插 load，并尝试 `TII::foldMemoryOperand`（`InlineSpiller.cpp:1203-1293`）把访存
折进指令本身。重物化判据是 `TargetInstrInfo::isReMaterializable`
（`TargetInstrInfo.h:204-207`：`MI.getDesc().isRematerializable() &&
isReMaterializableImpl(MI)`）加 `isAsCheapAsAMove`；`RAGreedy::calcRematCost`
（`RegAllocGreedy.cpp:2398` 起）只对"单值定义、def 可重物化且与 move 一样便宜、且该
区间受 RegMask 干扰"的窄场景主动选择 remat。`LiveRangeEdit` 持有编辑事务，委托
（`Delegate`）回调如 `LRE_CanEraseVirtReg / LRE_WillShrinkVirtReg` 让分配器同步状态。

**(g) callee-saved 与 PEI 的衔接**（详见
[frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)）：

- PEI（`PrologEpilogInserter.cpp`）在 RA **之后**运行：`spillCalleeSavedRegs`（:663）
  先由目标钩子 `TFI->determineCalleeSaves(MF, SavedRegs, RS)`（:675）算出需保存位图
  （`TargetRegisterInfo::getCalleeSavedRegs()` 列表减去实际被改写使用的），再由
  `assignCalleeSavedSpillSlots`（:455）为每个 `CalleeSavedInfo` 分配帧槽并
  `MFI.setCalleeSavedInfo`（:542）。
- 分配器侧的配合有两处：其一，"首个 CSR 有额外代价"——`RegClassInfo` 把未用 CSR 的
  首次使用计成本 1，`canAllocatePhysReg` 在低代价阈值下拒绝动用 CSR
  （`RegAllocEvictionAdvisor.cpp:731-736`）；其二，`RAGreedy::tryAssignCSRFirstTime`
  （:2476）会权衡"用 CSR + prologue 多 push 一条"与"分裂/溢出冷段"的代价。
- **RegMask（调用点 clobber 掩码）**：call 指令携带 `MO_RegisterMask` 操作数
  （`MachineOperand.h:64`，掩码指针存于操作数变体 ：179），语义是"除掩码位外全部
  被调用者破坏"；掩码内容由 `TRI::getCallPreservedMask`（`TargetRegisterInfo.h:362`）
  按调用约定生成。分配器查询 `LiveRegMatrix::checkRegMaskInterference`
  （`LiveRegMatrix.cpp:163-196`）：跨 call 活跃的 vreg 不能落在 caller-saved 寄存器，
  RAGreedy 还用 `Matrix->checkRegMaskInterference(VirtReg)` 触发 remat 决策
  （`RegAllocGreedy.cpp:2432`）。

**(h) ML advisor（一段带过）**：`MLRegAllocEvictAdvisor.cpp` 用训练好的模型替代
`DefaultEvictionAdvisor` 的启发式（特征张量见 `RA_EVICT_FEATURES_LIST` 宏，:175 起），
`MLRegAllocPriorityAdvisor.cpp` 同理替代优先级策略；`RegAllocScoringLegacy`（:137，
"score injection pass"，仅在训练模式写日志，否则 no-op）在
`addRegAssignAndRewriteOptimized` 末尾无条件排队（`TargetPassConfig.cpp:1311`）。
bcc 不采纳此路线。

### 2.4 管线位置

寄存器分配在机器管线中占据"SSA-MIR 后半段到 EEOI 前的完整一节"，前后依赖关系：

| 阶段 | pass | 与 RA 的契约 |
|---|---|---|
| 前置 | `PHIElimination`、`TwoAddressInstructionPass`、`RegisterCoalescer` | PHI 变 parallel copy、tied 操作数成形、copy 合并——RA 拿到的是"无 PHI、尽量少 COPY"的 MIR（详见 [liveness-and-coalescing.md](liveness-and-coalescing.md)） |
| 分析 | `LiveIntervals`、`LiveStacks`、`EdgeBundles`、`SpillPlacement` | RA 的输入货币：vreg 区间、溢出槽区间、边束 |
| 核心 | `RAGreedy`/`RABasic`/`RegAllocFast`/`PBQP` + `VirtRegRewriter` | 产出 `VirtRegMap` 并消灭全部 vreg |
| 后置 | `StackSlotColoring`、`MachineCopyPropagation`、`MachineLICM`、PEI | 槽合并、copy 清理、hoist reload、CSR/帧指针/帧索引替换 |

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

bcc 目前**没有任何寄存器分配实现**：管线是 lex→…→AST→`src/codegen/`→`ir::Module`→
`IRPrinter`→LLVM 语法的 `.ll` 文本，寄存器分配与一切机器级决策全部委托外部 `llc`。
仓库中与寄存器结构相关的只有汇编层事实源 `include/bcc/as/register.hh`（`RegClass`
枚举 `kGpr8/kGpr8h/kGpr16/kGpr32/kGpr64/kRip`、`Reg{cls,num}` 0..15 编号、REX 规则、
`LookupRegister` 按拼写查表）——它服务于 `.s` 文本的解析与编码，不含任何分配逻辑。

因此本篇是纯 LLVM 侧分析；bcc 的完整设计（RA-1 块局部 → RA-2 线性扫描 → RA-3
greedy-lite，含伪代码、数据结构与验收门禁）集中在
[bcc-regalloc-design.md](bcc-regalloc-design.md)。

### 3.2 取舍：采纳与不采纳清单

吸收旧英文素材 `docs/llvm_comparison/register_allocator.md` §4 的结论并按 24.x 源码
修订：

| # | 采纳项 | LLVM 依据 | 在 bcc 中的落点 |
|---|---|---|---|
| A1 | **vreg-first 纪律**：ISel 只发 vreg，物理寄存器知识收敛到 RA 一处 | `MachineRegisterInfo` 全程跟踪 vreg；`VirtRegRewriter` 一次性消灭 vreg | MI 层设计（[machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)）；bcc IR 已是 SSA，纪律天然对齐 |
| A2 | **staged 路线**：`RegAllocFast` 的设计作为第一个实现，greedy 作为终态 | `-O0` 用 `RegAllocFast`，优化级用 `RAGreedy`（`createTargetRegisterAllocator`，`TargetPassConfig.cpp:1258-1264`） | RA-1（M4）块局部 → RA-3（M5）greedy-lite；RA-2 线性扫描作为过渡 |
| A3 | **`selectOrSplit` 骨架**：单一决策臂函数 + 重入队循环 | `RegAllocBase::allocatePhysRegs` 主循环（`RegAllocBase.cpp:90`） | RA-3 保留 assign/evict/spill 三臂，删除 split 臂 |
| A4 | **溢出权重排序**：use/def 频率 × 块频率，尺寸归一 | `normalizeSpillWeight = Freq / (Size + 25×InstrDist)`（`CalcSpillWeights.h:42`） | RA-2/RA-3 的优先级键；bcc 无 MBFI 时用循环深度幂近似 |
| A5 | **逐出深度护栏**：防逐出乒乓 | cascade 号机制（`RegAllocGreedy.cpp:628-631`、`RegAllocEvictionAdvisor.cpp:268-272`） | RA-3 的"逐出深度"计数器，达到 2 强制溢出（cascade 思想的简化；见 §3.3 偏差说明） |
| A6 | **callee-saved 偏好**：跨 call 活跃者优先 CSR、首个 CSR 计额外代价 | `canAllocatePhysReg`（`RegAllocEvictionAdvisor.cpp:731-736`）、`tryAssignCSRFirstTime`（`RegAllocGreedy.cpp:2476`） | RA-3 分配顺序 caller-saved 在前、callee-saved 在后 + 跨 call 权重加成 |

不采纳（含理由）：

| # | 不采纳项 | LLVM 对应 | 理由 |
|---|---|---|---|
| N1 | 活跃区间分裂（splitting） | `SplitKit`/`SplitEditor`/`SpillPlacement` Hopfield 网络 | 复杂度主力（`RegAllocBase.h:18-20` 自己也说 splitting 决定复杂度）；RA-3 明确"selectOrSplit 去掉分裂臂"，逐出 + 溢出覆盖标量代码的主要收益 |
| N2 | PBQP 求解器 | `RegAllocPBQP.cpp` | 服务不规则寄存器组（论文主题即如此，`RegAllocPBQP.cpp:25-33` 引 Hames/Scholz、Scholz/Eckstein）；x86-64 GPR 单类场景收益小 |
| N3 | ML advisor 与 scoring 基建 | `MLRegAllocEvictAdvisor.cpp`、`MLRegAllocPriorityAdvisor.cpp`、`RegAllocScoring` | 训练/推理基础设施成本远超 bcc 规模收益 |
| N4 | 子寄存器 lane 活跃 | `LiveInterval::SubRange`、`RenameIndependentSubregs`、rewriter 的 SuperKills 机器 | 8/16 位值全程驻留 32/64 位寄存器、边界截断，lane 复杂度整体消失 |
| N5 | last-chance recoloring | `-lcr-max-depth`（`RegAllocGreedy.cpp:96-98`）+ `selectOrSplit` 的 RecoloringStack | 只有深度 recoloring 失败时才需要；RA-3 的保守逐出护栏已封死乒乓 |
| N6 | 干扰矩阵/缓存的完整机器 | `LiveRegMatrix`、`InterferenceCache` | bcc 用"每物理寄存器已占用区间有序表"的段重叠扫描替代（RA-3，约 O(segments)） |

### 3.3 与旧素材的偏差更正（源码核实结果）

对照 `docs/llvm_comparison/register_allocator.md`，按 24.x 源码核实后的更正与精确化：

| 旧素材表述 | 24.x 核实结果 |
|---|---|
| "reweight" 逐出防护名为 `MaxEvictionChain`（在 `RegAllocGreedy`） | **不存在该常量**。防乒乓机制是 **cascade 号**（`evictInterference` 的源码注释 `RegAllocGreedy.cpp:628-631` + `canEvictInterferenceBasedOnCost` 的 cascade 比较）；`MaxEvictionCount`（`-mlregalloc-max-eviction-count`，初值 100）只存在于 **ML advisor**（`MLRegAllocEvictAdvisor.cpp:102-106`）。bcc 设计文档中的"深度护栏"是对 cascade 思想的简化，不是对某个 LLVM 常量的移植 |
| remat 判据为 `isTriviallyMaterializable` | 该名字属于 **Coroutines**（`llvm/include/llvm/Transforms/Coroutines/MaterializationUtils.h:18`），与 RA 无关。MIR 级判据是 `TargetInstrInfo::isReMaterializable`（+ `isAsCheapAsAMove`）；`LiveRangeEdit::canRematerializeAt`（`LiveRangeEdit.h:180`）做区间侧检查 |
| `SpillPlacement` 是 "min-cut/flow 问题" | 现实现是 **Hopfield 网络能量极小化**（`SpillPlacement.cpp:11-24`），历史上曾是 min-cut；引用时按现注释表述 |
| `VirtRegRewriter` 独立文件 `VirtRegRewriter.cpp` | 重写器在 `llvm/lib/CodeGen/VirtRegMap.cpp` 内（class 定义 ：214，`rewrite()` :654）；`RegAllocBase.cpp` 注释也直接说 "do not leave it to VirtRegRewriter as usual" |
| vreg→preg 映射为 "slot2reg" | `VirtRegMap` 的成员是 `Virt2PhysMap`（`IndexedMap<MCRegister, VirtReg2IndexFunctor>`，`VirtRegMap.h:39-44`） |
| PEI 中有 `getRegsToSaveForPEI` | 无此函数。流程是 `TFI->determineCalleeSaves(MF, SavedRegs, RS)`（`PrologEpilogInserter.cpp:675`）+ `assignCalleeSavedSpillSlots`（:455），列表来自 `MRI.getCalleeSavedRegs()`（:461） |
| "RAFast 自己算活跃性" | 文件注释自述 "There is no dataflow liveness analysis, only a bounded scan of def and use lists"（`RegAllocFast.cpp:13-14`）——是有界 def/use 扫描，不是完整活跃性分析 |
| `-spiller=` 命令行选项 | **不存在**（全树 grep 无 `cl::opt "spiller"`）；spiller 实现固定为 `InlineSpiller`，可调项是 `-split-spill-mode` 等 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

本篇为分析文档，列出 LLVM 侧的关键数据结构契约（bcc 侧的 `LiveInterval`/`Segment`/
`RA1Local`/`RA2LinearScan`/`RA3GreedyLite` 等 C++ 定义见
[bcc-regalloc-design.md](bcc-regalloc-design.md) §4）。

### 4.1 分配驱动契约（`RegAllocBase`）

```cpp
// llvm/lib/CodeGen/RegAllocBase.h（节选，省略注释与无关成员）
class RegAllocBase {
  // The top-level driver. The output is a VirtRegMap that is updated with
  // physical register assignments.
  void allocatePhysRegs();                       // .h:104（实现 .cpp:90）

  virtual void postOptimization();               // spiller 收尾 + 死 remat 清理

  virtual void enqueueImpl(const LiveInterval *LI) = 0;   // .h:125
  void enqueue(const LiveInterval *LI);          // 过滤已分配/被跳过的 vreg
  virtual const LiveInterval *dequeue() = 0;     // .h:131

  // 每次调用必须"保证前进"：返回可用 preg，或返回分裂出的新 vreg 列表
  virtual MCRegister selectOrSplit(const LiveInterval &VirtReg,
                                   SmallVectorImpl<Register> &splitLVRs) = 0;  // .h:137

  virtual Spiller &spiller() = 0;                // 溢出器句柄
  void seedLiveRegs();                           // 物理 regunit 区间种入矩阵（.h:158）
};
```

派生关系：`RAGreedy : public RegAllocBase, private LiveRangeEdit::Delegate`
（`RegAllocGreedy.h:57`）；`RABasic : public MachineFunctionPass, public RegAllocBase,
private LiveRangeEdit::Delegate`（`RegAllocBasic.h:41-43`）；`RegAllocFast` 与
`RegAllocPBQP` 不继承 `RegAllocBase`（fast 是纯块局部算法，PBQP 走求解器回路）。

### 4.2 决策辅助结构

```cpp
// llvm/include/llvm/CodeGen/RegAllocEvictionAdvisor.h:78-96（逐出代价）
struct EvictionCost {
  unsigned BrokenHints = 0;   ///< 被破坏的 copy-hint 总数
  float MaxWeight = 0;        ///< 被逐区间的最大溢出权重
  bool isMax() const { return BrokenHints == ~0u; }
  void setMax() { BrokenHints = ~0u; }
  bool operator<(const EvictionCost &O) const {
    return std::tie(BrokenHints, MaxWeight) < std::tie(O.BrokenHints, O.MaxWeight);
  }
};

// llvm/include/llvm/CodeGen/CalcSpillWeights.h:35-43（权重归一）
static inline float normalizeSpillWeight(float UseDefFreq, unsigned Size,
                                         unsigned NumInstr) {
  // +25×InstrDist：小区间权重≈使用次数，大区间权重≈使用密度
  return UseDefFreq / (Size + 25 * SlotIndex::InstrDist);
}

// llvm/lib/CodeGen/RegAllocGreedy.h:157（优先队列）
using PQueue = std::priority_queue<std::pair<unsigned, unsigned>>;
//                                             ^priority  ^~vreg.id()（vreg 号作平手打破）
```

### 4.3 分配结果与改写

```cpp
// llvm/include/llvm/CodeGen/VirtRegMap.h:39-44（映射本体）
class VirtRegMap {
  /// Virt2PhysMap - This is a virtual to physical register map
  IndexedMap<MCRegister, VirtReg2IndexFunctor> Virt2PhysMap;
public:
  bool hasPhys(Register virtReg) const { return getPhys(virtReg).isValid(); }
  MCRegister getPhys(Register virtReg) const;    // .h:89
  void assignVirt2Phys(Register virtReg, MCRegister physReg);   // .h:96
};

// llvm/include/llvm/CodeGen/Spiller.h:40（溢出器接口）
virtual void spill(LiveRangeEdit &LRE, AllocationOrder *Order = nullptr) = 0;
```

### 4.4 RegMask 操作数

```cpp
// llvm/include/llvm/CodeGen/MachineOperand.h:64-65、:179、:357-358
enum MachineOperandType : unsigned char {
  MO_RegisterMask,     ///< Mask of preserved registers.
  MO_RegisterLiveOut,  ///< Mask of live-out registers.
  ...
  const uint32_t *RegMask;   // MO_RegisterMask/LiveOut 的载荷（按物理寄存器号取位）
  bool isRegMask() const { return OpKind == MO_RegisterMask; }
};
// 掩码由 TargetRegisterInfo::getCallPreservedMask 按调用约定生成（.h:362）
```

---

## 5. 文件变更清单（File Changes）

本篇为 LLVM 分析文档，不触发 bcc 代码变更。两个用途的清单：

**LLVM 源码阅读地图**（本篇 §2 已逐条核实）：

| 主题 | 首选文件 | 次要文件 |
|---|---|---|
| 分配骨架 | `llvm/lib/CodeGen/RegAllocBase.h`（163 行，先读） | `RegAllocBase.cpp` |
| greedy 主算法 | `llvm/lib/CodeGen/RegAllocGreedy.cpp`（3135 行；`selectOrSplitImpl` :2773） | `RegAllocGreedy.h` |
| 逐出策略 | `llvm/lib/CodeGen/RegAllocEvictionAdvisor.cpp` | `llvm/include/llvm/CodeGen/RegAllocEvictionAdvisor.h` |
| 权重 | `llvm/lib/CodeGen/CalcSpillWeights.cpp` | `llvm/include/llvm/CodeGen/CalcSpillWeights.h` |
| 分裂 | `llvm/lib/CodeGen/SplitKit.cpp/.h` | `SpillPlacement.cpp`、`EdgeBundles.cpp`、`InterferenceCache.cpp` |
| 溢出/remat | `llvm/lib/CodeGen/InlineSpiller.cpp` | `LiveRangeEdit.cpp/.h`、`Rematerializer.cpp` |
| 重写 | `llvm/lib/CodeGen/VirtRegMap.cpp`（rewriter :214 起） | `llvm/include/llvm/CodeGen/VirtRegMap.h` |
| 槽合并 | `llvm/lib/CodeGen/StackSlotColoring.cpp` | （区分：`StackColoring.cpp` 是 **alloca 槽**合并，属入口栈对象优化，非溢出槽） |
| PEI 衔接 | `llvm/lib/CodeGen/PrologEpilogInserter.cpp` | `llvm/include/llvm/CodeGen/TargetRegisterInfo.h`（`getCallPreservedMask`） |
| 管线与选项 | `llvm/lib/CodeGen/TargetPassConfig.cpp`（:959-1317） | `llvm/include/llvm/CodeGen/RegAllocRegistry.h`（`RegisterRegAlloc` 注册表） |

**由本篇分析触发的 bcc 变更**（详细表在
[bcc-regalloc-design.md](bcc-regalloc-design.md) §5）：新增 `include/bcc/mi/`（规划）
下的 `ra_common.hh`、`ra_local.hh/.cc`、`ra_linear_scan.hh/.cc`、`ra_greedy_lite.hh/.cc`
与 `virt_reg_rewrite.cc`；`src/mi/`（规划）管线接入；均属 M4/M5 里程碑。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 选择分配器（-regalloc= 经 RegisterRegAlloc 注册表解析：fast/basic/greedy/pbqp/default）
llc -regalloc=fast   -o out.s in.ll     # 块局部
llc -regalloc=basic  -o out.s in.ll     # 无逐出基线
llc -regalloc=greedy -o out.s in.ll     # 生产默认
llc -regalloc=pbqp   -o out.s in.ll     # PBQP 求解器

# default（不写 -regalloc=）时：优化级走 greedy，-O0 走 fast
llc -O0 -o out.s in.ll
llc -O2 -o out.s in.ll

# greedy 内部调节（均 cl::Hidden）
llc -split-spill-mode=speed -O2 -o out.s in.ll     # SM_Partition|SM_Size|SM_Speed（默认 speed）
llc -lcr-max-depth=5 -O2 -o out.s in.ll            # last-chance recoloring 深度上限（默认 5）
llc -regalloc-eviction-max-interference-cutoff=10 -O2 -o out.s in.ll   # 逐出候选数上限

# ML advisor（需要 TFLite 支持；默认 default advisor）
llc -regalloc-enable-advisor=release -O2 -o out.s in.ll        # default|release|development
llc -regalloc-enable-priority-advisor=development -O2 -o out.s in.ll
llc -mlregalloc-max-eviction-count=100 -O2 -o out.s in.ll      # ML 逐出计数护栏（默认 100）

# 逐出启发式调节（均 Hidden）
llc -enable-local-reassign -O2 -o out.s in.ll
llc -min-weight-ratio-needed-to-evict-hint=2.0 -O2 -o out.s in.ll

# 观测
llc -O2 -stats -o out.s in.ll 2>&1 | grep -E "split|evict|spill"
llc -O2 -debug-only=regalloc -o /dev/null in.ll 2>ra.log; less ra.log
llc -O2 -pass-remarks-missed=greedy -o out.s in.ll
```

### 6.2 选项与管线的关系（`TargetPassConfig.cpp`，已核实）

| 选项/钩子 | 位置 | 行为 |
|---|---|---|
| `-regalloc=` | :959-963，`cl::opt<RegisterRegAlloc::FunctionPassCtor, RegisterPassParser<...>>`（Hidden） | 显式选择会**连带选择管线分支**：`getOptimizeRegAlloc()` :1244-1253——只有 `fast` 走 `addFastRegAlloc`，其余（含 basic/greedy/pbqp）走优化管线 |
| `createTargetRegisterAllocator(Optimized)` | :1258-1264 | 目标未覆写时：Optimized → greedy，否则 → fast |
| `createRegAllocPass(Optimized)` | :1274-1283 | `-regalloc=` 优先；否则问目标 |
| `addRegAssignAndRewriteOptimized` | :1297-1317 | RA → `addPreRewrite` → `VirtRegRewriter` → `RegAllocScoring`（:1311） |
| `StackSlotColoring` 排队点 | :1376（`addPass(&StackSlotColoringID)`） | 重写之后、`MachineCopyPropagation` 之前 |
| `-spiller=` | — | **不存在**；spiller 固定 `InlineSpiller`，行为由 `-split-spill-mode` 等间接影响 |

### 6.3 bcc 中的对应设计

bcc 的 RA 选择器规划为 `--ra={local,linear,greedy,auto}`（M5 起提供；`auto` 按优化级
映射 local/`greedy`），`-mbackend=llc` 整体回退开关保持到 RA-3 验收通过。设计细节见
[bcc-regalloc-design.md](bcc-regalloc-design.md) §6。

---

## 7. 测试与验证方案（Testing & Verification）

**LLVM 自身的回归测试形态**（供 bcc 设计测试时借鉴；文件均已在树内核实存在）：

| 形态 | 示例 | 借鉴点 |
|---|---|---|
| MIR 级单元测试 | `llvm/test/CodeGen/X86/fastregalloc-selfloop.mir`、`callbr-asm-outputs-regallocfast.mir` | 直接喂 MIR、`CHECK` 断言分配结果——bcc 的 RA-1 fixtures 对应此形态 |
| 逐出语义 | `llvm/test/CodeGen/MLRegAlloc/default-eviction-advisor.ll`、`equal-cascade-eviction.ll`、`llvm/test/CodeGen/RISCV/regalloc-greedy-urgent-evict.ll`、`llvm/test/CodeGen/AMDGPU/regalloc-illegal-eviction-assert.ll` | cascade/urgent 语义与非法逐出断言——RA-3 的护栏测试对应 |
| 历史缺陷回归 | `llvm/test/CodeGen/X86/2008-03-10-RegAllocInfLoop.ll`、`2011-02-04-FastRegallocNoFP.ll`、`llvm/test/CodeGen/ARM/2009-02-27-SpillerBug.ll` | 死循环/正确性回归各分配器都要有一组 |
| 分配器可切换 | 任意 `.ll` × `-regalloc={fast,basic,greedy}` 差分 | 同一输入跑多个分配器比对——bcc 的 RA-1/2/3 差分即此思路 |

**bcc 侧的验收**（差分执行 oracle、溢出率门禁、100+ 并发活跃压力测试等完整方案）
见 [bcc-regalloc-design.md](bcc-regalloc-design.md) §7；本篇只约束两点：

1. RA-1 实现前，先用 `llc -regalloc=fast -stats` 在语料上采数（spill 次数、copy 数），
   作为 RA-1 行为对齐的参考画像；
2. RA-3 逐出护栏测试必须覆盖"A 逐出 B、B 重入队再逐 A"的构造场景，预期深度计数
   截断（对应 LLVM `equal-cascade-eviction.ll` 验证的语义）。

---

## 8. 可观测性设计（Observability）

### 8.1 `-stats` 统计键（均已核实）

| pass | 统计键（源文件与行号） | 含义 |
|---|---|---|
| `RAGreedy`（DEBUG_TYPE `regalloc`，:82） | `NumGlobalSplits`（:84）、`NumLocalSplits`（:85）、`NumEvicted`（:86） | 全局/局部分裂次数、逐出干扰次数 |
| `RegAllocFast` | `NumStores`、`NumLoads`、`NumCoalesced`（`RegAllocFast.cpp:66-68`） | 插入的 spill store/load、合并的 copy |
| `StackSlotColoring`（DEBUG_TYPE `stack-slot-coloring`） | `NumEliminated`（:52）、`NumDead`（:53） | 着色合并消除的槽、随之删除的死访问 |
| 溢出权重（`CalcSpillWeights`） | 无独立统计；权重本身经 `-debug-only=regalloc` 打印区间时可见 | — |

典型输出格式：

```text
  regalloc            3 regalloc-NumGlobalSplits      - Number of split global live ranges
  regalloc            7 regalloc-NumLocalSplits       - Number of split local live ranges
  regalloc           21 regalloc-NumEvicted           - Number of interferences evicted
  regallocfast       46 regallocfast-NumStores        - Number of stores added
  regallocfast       52 regallocfast-NumLoads         - Number of loads added
```

### 8.2 `-debug-only=regalloc` 调试输出要点

`RAGreedy`/`RegAllocBase` 的 `LLVM_DEBUG` 打印（均已在源码核实）按决策点分层：

| 打印内容 | 位置 | 用途 |
|---|---|---|
| `selectOrSplit <类名>:<区间>` | `RegAllocBase.cpp:111` | 每次出队的决策起点（类名+区间） |
| `Enqueuing <reg>` / `Not enqueueing …` | `RegAllocBase.cpp`（`enqueue`，:258） | 入队过滤 |
| `queuing new interval: <区间>` / `Dropping unused …` | 主循环（:150、:99） | 分裂产物与死区间 |
| `evicting <preg> interference: Cascade <n>` | `RegAllocGreedy.cpp:633` | 逐出动作与 cascade 传播 |
| `missed hint <reg>` / `<reg> is available at cost <n>` | `tryAssign`（:564、:588） | hint 未命中与代价选择 |
| `<Stage> Cascade <n>` | :2804 | 区间所处 stage（RS_New/RS_Assign/RS_Split/RS_Spill/RS_Done） |

另可用 `-debug-only=spill-code-placement` 观察 SpillPlacement 收敛、
`-debug-only=stack-slot-coloring` 观察槽合并。计时经 NamedRegionTimer
（`TimerGroupName = "regalloc"`；`tryEvict` 内 `NamedRegionTimer T("evict", …)`
`RegAllocGreedy.cpp:747`），`llc -time-passes` 可见。

### 8.3 bcc 对应规划

bcc 的 RA 可观测（`--ra-stats`、逐决策 trace、溢出率门禁输出）在
[bcc-regalloc-design.md](bcc-regalloc-design.md) §8 定义，键名对齐上表以便与
`llc -stats` 直接对照。

---

## 9. 实施计划与验收标准

本篇的"实施"是把 LLVM 结论落地为 bcc RA 设计与后续编码的依据。任务拆分：

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| T1 greedy 决策流程精读确认 | 本篇 §2.2 | `bcc-regalloc-design.md` §3.5 的 RA-3 伪代码与 RAGreedy 对应表 | 每条路径（assign/evict/spill）标注对应 LLVM 函数与行号 |
| T2 权重公式裁剪 | 本篇 §2.3(a) | bcc 版 `SpillWeight` 定义（设计文档 §4） | 明确 bcc 无 MBFI 时的循环深度近似公式及与 `normalizeSpillWeight` 的偏差说明 |
| T3 逐出护栏语义对齐 | 本篇 §2.2(d)/§3.3 | RA-3 深度护栏规则（深度 ≥2 强制溢出） | 有对应 LLVM cascade 机制的对照说明，且测试覆盖乒乓场景（§7） |
| T4 RegMask/CSR 衔接确认 | 本篇 §2.3(g) | RA-3 跨 call 偏好规则 + PEI-lite 契约 | 与 `frame-lowering/prologue-epilogue-and-stack-frame.md` 的分工表一致 |
| T5 统计键对齐 | 本篇 §8 | bcc RA 统计键表（设计文档 §8） | 键名可与 `llc -stats` 输出逐项对照 |

**验收标准**：

1. 本篇引用的每个类/函数/选项/统计键均能在 LLVM 24.0.0git（`/home/gc/llvm-project`）
   中按标注行号定位；
2. §3.3 的偏差更正表覆盖旧英文素材中所有与 24.x 不一致的条目，且
   `bcc-regalloc-design.md` 不再复述已更正的旧说法；
3. `bcc-regalloc-design.md`（P0）与本篇的交叉链接路径全部存在。

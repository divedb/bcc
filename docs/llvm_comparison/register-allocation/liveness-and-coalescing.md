# 活跃性分析与合并（Liveness Analysis & Coalescing）

> 寄存器分配的"货币"是活跃区间：一个值从定义到最后一次使用之间占用的程序点集合。
> 本文档覆盖 LLVM RA 块的公共底座——`SlotIndexes` 编号、`LiveIntervals` 区间、
> `LiveRegMatrix` 干涉查询、溢出权重与寄存器压力——以及 RA 之前把 SSA"拆掉"的三个
> 变换 pass：`PHIElimination`（phi → `COPY` 对）、`TwoAddressInstructionPass`
> （x86 双地址约束修复）、`RegisterCoalescer`（COPY 合并）。它们共同决定分配器
> 看到的区间形状，是 B3 三阶段分配器（RA-1/RA-2/RA-3）的前置件。
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`，
> 全部路径与行号逐条核实）；bcc = `main` 分支（5962468 之后）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施 + 变换 pass（B3 寄存器分配的第一篇） |
> | LLVM 参照 | `llvm/lib/CodeGen/SlotIndexes.cpp` + `llvm/include/llvm/CodeGen/SlotIndexes.h`、`llvm/lib/CodeGen/LiveIntervals.cpp` + `llvm/include/llvm/CodeGen/LiveIntervals.h`、`llvm/lib/CodeGen/LiveIntervalCalc.cpp` + `llvm/include/llvm/CodeGen/LiveIntervalCalc.h`、`llvm/include/llvm/CodeGen/LiveInterval.h`、`llvm/lib/CodeGen/LiveIntervalUnion.cpp` + `llvm/include/llvm/CodeGen/LiveIntervalUnion.h`、`llvm/lib/CodeGen/LiveRegMatrix.cpp` + `llvm/include/llvm/CodeGen/LiveRegMatrix.h`、`llvm/lib/CodeGen/LiveStacks.cpp` + `llvm/include/llvm/CodeGen/LiveStacks.h`、`llvm/lib/CodeGen/RegisterPressure.cpp` + `llvm/include/llvm/CodeGen/RegisterPressure.h`、`llvm/lib/CodeGen/RegisterClassInfo.cpp` + `llvm/include/llvm/CodeGen/RegisterClassInfo.h`、`llvm/lib/CodeGen/CalcSpillWeights.cpp` + `llvm/include/llvm/CodeGen/CalcSpillWeights.h`、`llvm/lib/CodeGen/PHIElimination.cpp`、`llvm/lib/CodeGen/TwoAddressInstructionPass.cpp`、`llvm/lib/CodeGen/RegisterCoalescer.cpp` + `llvm/lib/CodeGen/RegisterCoalescer.h` |
> | 依赖 | `../machine-ir/machine-ir-data-model.md`（`MachineFunction`/`MachineInstr`/`MachineRegisterInfo`/`COPY`/`PHI`）、`../machine-ir/machine-pass-pipeline.md`（pass 驱动框架）、B2 的块序（slot 线性化） |
> | 被依赖 | `llvm-regalloc-allocators.md`、`bcc-regalloc-design.md`（消费本篇的 `LiveIntervals`）、`../frame-lowering/prologue-epilogue-and-stack-frame.md`（溢出槽的生命周期由本篇的 live-out 定义的栈区间描述） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

### 1.1 活跃性回答什么问题

| 查询 | 回答 | 典型消费者 |
|---|---|---|
| `GetInterval(vreg)` | 该 vreg 在 slot 空间上的有序 `[start,end)` 段列表 | 全部分配器、合并器 |
| `LiveAt(idx)` / `Query(idx)` | 某程序点该 vreg 是否活跃、活跃的是哪个值 | 合并器逐值判干涉 |
| `CheckInterference(vreg, physreg)` | 把 vreg 放进 physreg 是否冲突、冲突是什么类型 | `RAGreedy` 指派、逐出 |
| `GetSpillWeight(vreg)` | 溢出代价估计（使用频率 ÷ 区间长度） | 分配优先级、逐出比较 |
| 合并 `COPY dst, src` | 两个 vreg 的区间能否无缝拼成一个 | 删 phi 消除留下的 COPY |

**贯穿示例**（全篇复用）：一个跨 3 块活跃的 vreg `%3`——`entry` 定义、`loop`
累加、`exit` 返回。若 `%3` 是 join 块的 phi 目的地：`PHIElimination` 先造一个
新 vreg `%incoming`，在每个前驱末尾插 `%incoming = COPY …`，在 join 块顶部插
`%3 = COPY %incoming`；`RegisterCoalescer` 尝试把 `%3` 与 `%incoming` join 成
一个区间（成功则两条 COPY 都消失）；最后分配器看这个跨三块的长区间，倾向给它
`rbx`（callee-saved，跨调用存活）——`rbx` 被占则按溢出权重决定谁退到栈槽。

### 1.2 为什么活跃性在 RA 前而不是 RA 中

LLVM 的中央决策是**把 liveness 做成独立分析、供多个消费者共享**：
`LiveIntervals` 同时服务合并器（逐值干涉检查）、`RAGreedy`（指派/逐出/分裂）、
`InlineSpiller`（溢出时找分割点）与 `RegAllocScoring`。一次性前向数据流
（经典 bit-vector 活跃性）不够用——分配器需要"哪个值"（`VNInfo` 值编号）而不只是
"哪个寄存器"，否则 phi 消除后的多定义 vreg 无法做值敏感的合并。bcc 沿用同一
分层：区间计算一次、处处消费（RA-2/RA-3 同构复用，见 `bcc-regalloc-design.md`）。

### 1.3 SSA 在这里终结

机器层 SSA（每 vreg 单定义）在 `PHIElimination` 处被故意破坏：phi 变成多定义的
`IncomingReg` + COPY 对。此后 `TwoAddressInstructionPass`（`MRI->leaveSSA()`）
与合并继续制造非 SSA 形态。LLVM 用值编号（`VNInfo`）而非 SSA 来维持正确性——
这是"数据流正确性"从块级结构（dominance）迁移到区间结构（segment 重叠）的
转折点，也是 LLVM RA 文档里最容易被低估的一步。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 组件 | 路径 | 要点 |
|---|---|---|
| 指令编号 | `llvm/include/llvm/CodeGen/SlotIndexes.h`（`SlotIndex` :70、4 个 slot 枚举 :74-98、`InstrDist = 4 * Slot_Count` :124-127、`getBaseIndex` :234、`getRegSlot` :247、`getDeadSlot` :252、`getInstructionIndex` :403、`renumberIndexes` :361、新 PM `SlotIndexesAnalysis` :695、`SlotIndexesPrinterPass` :704）、`llvm/lib/CodeGen/SlotIndexes.cpp`（`analyze` :65、统计 :48-49） | 双字段结构：`IndexListEntry { MachineInstr*, unsigned index, bool erased }` + 2 bit slot 号 |
| 区间与值编号 | `llvm/include/llvm/CodeGen/LiveInterval.h`（`VNInfo` :53、`LiveRange` :165、`Segment` :170（`start`/`end`/`valno`，`[start,end)`）、`Segments = SmallVector<Segment,2>`、`LiveInterval` :689、`getSize` :825、`overlaps` :443-461、`SubRange` :696） | 区间 = 段列表 + 值编号列表；lane 级 `SubRange` 仅 subreg 场景 |
| 区间分析 | `llvm/include/llvm/CodeGen/LiveIntervals.h`（`LiveIntervalsAnalysis` :584、`LiveIntervalsPrinterPass` :594、静态 `getSpillWeight` :141-159）、`llvm/lib/CodeGen/LiveIntervals.cpp`（`analyze` :165、`computeVirtRegInterval` :252、`computeVirtRegs` :260、`computeRegMasks` :274、`computeLiveInRegUnits` :421、`shrinkToUses` :701、`handleMove` :1711、`addKillFlags` :860、`NumUnreferencedIntervals` :63）、`llvm/lib/CodeGen/LiveIntervalCalc.cpp`（`calculate` :41：Step 1 逐 def 建 dead def，Step 2 `extendToUses` 边建 SSA 边延伸）、`llvm/include/llvm/CodeGen/LiveIntervalCalc.h`（`LiveIntervalCalc` :29） | 每 vreg 一次 `calculate`；多组件区间由 `splitSeparateComponents` 拆分 |
| 干涉查询 | `llvm/include/llvm/CodeGen/LiveIntervalUnion.h`（`LiveIntervalUnion` :42，`IntervalMap<SlotIndex, const LiveInterval*>`；`Query` :117、`collectInterferingVRegs` :130、`checkInterference` :164）、`llvm/lib/CodeGen/LiveRegMatrix.cpp`（`NumAssigned`/`NumUnassigned` :38-39、`checkRegMaskInterference` :163/:196、`checkRegUnitInterference` :182/:210、`checkInterference` 顺序 regmask→regunit→vreg :226-237）、`llvm/include/llvm/CodeGen/LiveRegMatrix.h`（`LiveRegMatrix` :40、`InterferenceKind` 四枚举、`checkInterference` :120、`assign` :150、`unassign` :161、`query` :191、`LiveRegMatrixAnalysis` :225） | 矩阵 = **每个寄存器单元一个 union**（非位图）；`IK_Free/IK_VirtReg/IK_RegUnit/IK_RegMask` 区分冲突可解性 |
| 栈槽区间 | `llvm/include/llvm/CodeGen/LiveStacks.h`（`LiveStacks` :37、`getOrCreateInterval` :62、`getIntervalRegClass` :81、`LiveStacksAnalysis` :122）、`llvm/lib/CodeGen/LiveStacks.cpp`（`getOrCreateInterval` :75） | 溢出槽复用同一 `LiveInterval` 结构（`StackSlotColoring` 的输入） |
| 压力与分配序 | `llvm/include/llvm/CodeGen/RegisterPressure.h`（`RegisterPressure` :48、`PressureChange` :103、`RegPressureTracker` :394）、`llvm/include/llvm/CodeGen/RegisterClassInfo.h`（`RegisterClassInfo` :34、`getOrder` :129、`RCInfo` 缓存 :35-48） | 块内增量压力（调度器与分裂用）；-class 调整后的分配序（剔除保留寄存器、CSR 排序） |
| 溢出权重 | `llvm/include/llvm/CodeGen/CalcSpillWeights.h`（`normalizeSpillWeight` :35-43）、`llvm/lib/CodeGen/CalcSpillWeights.cpp`（`VirtRegAuxInfo::calculateSpillWeightsAndHints` :49、逐指令 `LiveIntervals::getSpillWeight` :335、回边更新 ×3、hint ×1.01、remat ×0.5、`getSpillWeightScaleFactor` :404） | 权重 = `UseDefFreq / (Size + 25*InstrDist)`，全部系数已核实 |
| PHI 消除 | `llvm/lib/CodeGen/PHIElimination.cpp`（`PHIEliminationImpl` :58、`run` :241、`EliminatePHINodes` :313、`LowerPHINode` :366、`analyzePHINodes` :728、`SplitPHIEdges` :744、统计 :209-211） | 目的 COPY 在块顶、源 COPY 在前驱末；`createPHIDestinationCopy`（`TargetInstrInfo.h` :2247）目标可被目标后端覆写 |
| 两地址修复 | `llvm/lib/CodeGen/TwoAddressInstructionPass.cpp`（`TwoAddressInstructionImpl` :78、`run` :1789、`processCopy` :882、`commuteInstruction` :733、`tryInstructionCommute` :1232、`convertToThreeAddress` 调用 :785、`isRegTiedToUseOperand` :289、统计 :69-74）；约束源 `llvm/include/llvm/MC/MCInstrDesc.h`（`TIED_TO` :37、`MCOI_TIED_TO` :42-43、`getOperandConstraint` :222） | `A = B op C` → `A = B; A op= C`；commute 优先于插 COPY |
| COPY 合并 | `llvm/lib/CodeGen/RegisterCoalescer.cpp`（统计 :69-77、`JoinVals` :2425、`joinCopy` :1992、`adjustCopiesBackFrom` :591、`removePartialRedundancy` :1078、`reMaterializeDef` :1261、`updateRegDefsUses` :1807、`canJoinPhys` :1909、`joinVirtRegs` :3680、`joinIntervals` :3862、`copyCoalesceWorkList` :4068、`applyTerminalRule` :4112、`copyCoalesceInMBB` :4161、`coalesceLocals` :4216、`joinAllIntervals` :4225、`run` :4288）+ 私有头 `llvm/lib/CodeGen/RegisterCoalescer.h`（`CoalescerPair` :30） | 合并 = 区间 join（逐值检查）而非简单并集；失败回退链见 §2.2 (5) |

### 2.2 执行流程调用链

**(1) 编号**：`SlotIndexes::analyze`（`SlotIndexes.cpp` :65）按布局顺序遍历 MBB，
每条可观测指令占一个 `IndexListEntry`，编号以 `index += SlotIndex::InstrDist`
（=16）递增——**每条指令逻辑上占 4 个 slot**（`Slot_Block` 块边界/phi 定义点、
`Slot_EarlyClobber` early-clobber 的 use/def 点、`Slot_Register` 常规 use/def、
`Slot_Dead`
死定义杀伤点），slot 号是 entry 内的 2 bit 偏移（`PointerIntPair`），比较时
取 `getIndex() = entry->getIndex() | slot`。块与块之间再插一个空 entry。
中途插入指令不重排全局：`insertMachineInstrInMaps` 在链表中间放新 entry、
局部调用 `renumberIndexes`（:361）只重编号尾部，`handleMove`（`LiveIntervals.cpp`
:1711）维护 MI ↔ entry 映射。删除的指令只标 `erased`，已持有的 `SlotIndex`
仍可比较但不可解引用。

**(2) 区间**：`LiveIntervals::analyze`（:165）→ `computeVirtRegs`（:260）：
对每个有非 debug 使用的 vreg 调 `computeVirtRegInterval`（:252）→
`LiveIntervalCalc::calculate`（`LiveIntervalCalc.cpp` :41）：

```
Step 1：遍历 reg_nodbg_operands，对每个 def 建 dead def（同指令多 def 去重）
        subreg 操作数则先 refineSubRanges 建 lane 级 SubRange
Step 2：extendToUses——从每个 use 反向延伸段；live-in 无唯一定义时
        在支配边界"构造 SSA"（插入边界值编号），直到所有 use 被覆盖
之后：computeDeadValues（纯定义无使用的段收缩为死定义段）
     需要时 splitSeparateComponents 拆互不相连的组件
```

函数级还做 `computeRegMasks`（:274，收集 call 的 regmask 位置）与
`computeLiveInRegUnits`（:421，入口活跃物理寄存器单元——ABI 传参寄存器）。
事后修复：`shrinkToUses`（:701）在值流变化后收缩段，`addKillFlags`（:860）
补 `<dead>` 标记。

**(3) PHI 消除**：`PHIEliminationImpl::run`（:241）：可选临界边分割
（`Opts.phi_elim_edge_splitting`，为合并器服务）→ `MRI->leaveSSA()` →
逐块 `EliminatePHINodes`（:313）→ 删无使用的 `IMPLICIT_DEF` →
`MF->getProperties().setNoPHIs()`。单个 phi 的 `LowerPHINode`（:366）：

```
从块头摘下 PHI；造新 vreg IncomingReg（同寄存器类）
目的 COPY：IncomingReg → DestReg，插在本块顶部（剩余 phi 之后）
  —— 全部来源 undef 时降级为 IMPLICIT_DEF
源 COPY：对每个不同来源块（倒序、MBBsInsertedInto 去重）在其末尾插
  SrcReg → IncomingReg（createPHISourceCopy）
LIS 增量更新：IncomingLI 加段 [块起点, 目的 COPY 的 getRegSlot]；
  DestLI 的段起点改到 COPY 的 reg slot；死 phi 的段改为 [NewStart, dead]
同步 PHISrcLaneKills/subrange 收缩；最后 deleteMachineInstr(PHI)
```

**这个方案天然无并行拷贝环**：每个 phi 各自拥有新 `IncomingReg`，所有"搬运"
发生在前驱块内（沿边语义），join 块顶部的目的 COPY 顺序执行读的都是已写好的
`IncomingReg`——经典 swap 环问题在这里根本不出现，代价是引入了待合并的 COPY
（由下一步吃掉）。统计：`NumLowered`/`NumCriticalEdgesSplit`/`NumReused`（:209-211）。

**(4) 两地址修复**：`TwoAddressInstructionImpl::run`（:1789）：`leaveSSA()` +
`setTiedOpsRewritten()`；逐块逐指令：`collectTiedOperands` 用
`MI->isRegTiedToUseOperand`（:289，底层是 `MCInstrDesc::getOperandConstraint`
返回 `TIED_TO`，`MCInstrDesc.h` :222/:37）收集 tied 对；对单 tied 对先试
`tryInstructionTransform`（commute：`tryInstructionCommute` :1232 →
`commuteInstruction` :733，仅当另一操作数是被杀伤的（killed）才划算；或
`convertToThreeAddress` :785 让目标提供三地址形式）；都不行则 `processTiedPairs`
重写：`A = B op C` → `A = B`（新 vreg + COPY）+ `A op= C`，并同步 LIS。
统计 :69-74：`NumTwoAddressInstrs`/`NumCommuted`/`NumAggrCommuted`/
`NumConvertedTo3Addr`/`NumReSchedUps`/`NumReSchedDowns`。

**(5) 合并**：`RegisterCoalescer::run`（:4288，跳过 `exposesReturnsTwice` 函数）
→ `joinAllIntervals`（:4225，按循环深度降序排 MBB）→ 逐块 `copyCoalesceInMBB`
（:4161）：把块内 `isCopyLike` 指令分入 `LocalWorkList`（块内拷贝，先做）与
`WorkList`（跨块拷贝），terminal 规则命中的（`applyTerminalRule` :4112，目的
vreg 无其他亲和性时强制优先）排在各自队尾。`copyCoalesceWorkList`（:4068）
逐条调 `joinCopy`（:1992）：

```
CoalescerPair::setRegisters 解析 COPY（dst/src/subreg idx/新寄存器类）
  → 不可合并（如物理→物理）直接 Rejected
TRI->shouldCoalesce 目标否决闸门；新类无可分配寄存器否决
死拷贝 DCE（allDefsAreDead）；IMPLICIT_DEF 拷贝单独处理
dst == src（恒等拷贝）：直接 MergeValueNumberInto 并删指令
物理目标：canJoinPhys(:1909)（不跨 vreg 干涉才许）
虚拟对：让大区间做 Dst（flip）；joinIntervals(:3862) → joinVirtRegs(:3680)
  —— JoinVals(:2425) 逐值（per-VNInfo）计算取值映射并分类冲突：
     可融合 / 值冲突（不可融合干涉）/ 需 split 的 undefined-in 路径
成功：numCrossRCs 时 setRegClass、updateRegDefsUses(:1807) 改写全部操作数、
  shrinkToUses 收缩、LIS->removeInterval(SrcReg)、TRI->updateRegAllocHint
失败回退链：reMaterializeDef(:1261，源定义便宜则 remat 换掉拷贝)
  → adjustCopiesBackFrom(:591) → removeCopyByCommutingDef（交换定义消除拷贝）
  → removePartialRedundancy(:1078，把拷贝搬到前驱)
  → Deferred（进 WorkList 待下次 join 后重试）
```

合并器与 RA 的衔接只靠一样东西：`LiveIntervals`——join 成功后区间表就是
分配器的输入；join 失败留下的 COPY 若 `VirtRegRewriter` 阶段仍是恒等拷贝会被
删除（`VirtRegRewriter`，`VirtRegMap.cpp` :214，注释"the last of the register
allocator passes" :207）。

**(6) 权重与压力**：`VirtRegAuxInfo::calculateSpillWeightsAndHints`
（`CalcSpillWeights.cpp` :49）逐 vreg 累加每条相关指令的
`LiveIntervals::getSpillWeight(Writes, Reads, &MBFI, …)`（:335，块频率加权）；
回边上的归纳变量更新 `Weight *= 3`（`Writes && IsExiting && isLiveOutOfMBB`）；
COPY 提示累计后 `MRI->setRegAllocationHint` 且总权重 ×1.01；全 remat 定义 ×0.5；
寄存器类缩放 `TRI.getSpillWeightScaleFactor(RC)`（:404）；最后
`normalizeSpillWeight = UseDefFreq / (Size + 25*InstrDist)`
（`CalcSpillWeights.h` :35-43，注释明确：常数 25 条指令让小区间近似"按使用数"、
大区间近似"使用密度"）。零长度且不跨 regmask 的区间直接
`markNotSpillable()`。压力侧 `RegPressureTracker`（`RegisterPressure.h` :394）
在块内做增量压力跟踪（`RegisterPressure`/`PressureChange` :48/:103），供调度器
与 `RAGreedy` 的分裂决策使用；`RegisterClassInfo::getOrder`（:129）给出剔除
保留寄存器、CSR 排序后的分配序（`RCInfo` 带 Tag 失效缓存）。

### 2.3 算法与数据结构

1. **slot 空间**：4 slot/指令 × `InstrDist=16` 的稀疏编号，让"定义点/使用点/
   死定义/块边界"四种语义事件有独立地址；稀疏性（16 步长）又给中途插入留白，
   避免全局重编号。`SlotIndex` 是 8 字节 `PointerIntPair`，比较 O(1)。
2. **区间**：`LiveRange`（`Segment` 有序数组 + `VNInfo` 数组）是"值在 slot
   空间的占用"；`LiveInterval = LiveRange + Register + Weight + SubRange 链表`
   是"一个 vreg 的完整档案"。段的 `<` 按 `(start,end)` 排序，`overlaps` 双指针
   扫描（:443-461）。
3. **干涉结构**：不做 N×N 矩阵。`LiveRegMatrix` 持有**每寄存器单元**一个
   `LiveIntervalUnion`（`IntervalMap<SlotIndex, const LiveInterval*>`，
   已指派区间的并集），查询 = 新区间段与并集的双指针相交枚举
   （`Query::collectInterferingVRegs` 可在收集 1 个后提前停）。三种冲突来源
   分层判定：regmask（call 跨越）→ regunit（固定段，如 ABI 参数寄存器）→
   vreg（可被逐出解决）。`LiveStacks` 把同一结构借给栈槽（`StackSlotColoring`
   的底座）。
4. **值编号**：`VNInfo { id, def, kills… }`，段的 `valno` 指回；"同一 vreg 多值"
   是 phi 消除后的常态，合并/分裂/溢出全部以值为单位推理。lane 级 `SubRange`
   让 `al`/`eax`/`rax` 部分写不互相污染——bcc 第一阶段明确不做（§3.2）。
5. **合并即区间 join**：`joinVirtRegs` 不是"并集后查重叠"，而是逐值配对：
   源区间每个值在目标区间每个值上判断重叠是否是真冲突（同一值写写相遇可融合、
   不同值相遇是冲突）。这让大量"看似重叠实则同值"的合并仍可进行——
   无值编号的简化实现只能做保守拒绝（§3.2 (4) 的 bcc 取舍）。
6. **历史注记（核实结论）**：`LiveVariables`（逐指令部分活跃信息）已从
   llvm main 移除（树中仅剩 debug 专用的 `LiveDebugVariables.cpp` 与 Hexagon
   私有的 `HexagonLiveVariables.cpp`）；`RegAllocFast` 现在只依赖
   `RegisterClassInfo`，不再消费 `LiveVariables`。旧研究文档中"RAFast 仍用
   LiveVariables"的说法按本树已不成立。

### 2.4 管线位置（`TargetPassConfig::addOptimizedRegAlloc` / `addFastRegAlloc`）

优化路径 `addOptimizedRegAlloc`（`TargetPassConfig.cpp` :1336）——本篇全部
pass 的确切位置（:1336-1385 逐行核实）：

```
addPass(&DetectDeadLanesID);                    // lane 死值传播（subreg 专用）
addPass(&InitUndefID);                          // undef 值物化
addPass(&ProcessImplicitDefsID);                // IMPLICIT_DEF 清理
addPass(&UnreachableMachineBlockElimID);        // 注：实现位于
                                                // UnreachableBlockElim.cpp:78
if (EnableSSAMachineScheduler) {                // :1349，默认关
  addPass(&LiveIntervalsID);
  addPass(&SSAMachineSchedulerID);
}
addPass(&LiveIntervalsID);                      // 本篇：编号+区间
addPass(&MachineLoopInfoID);                    // 临界边分割/权重用它
addPass(&PHIEliminationID);                     // 本篇 §2.2 (3)
addPass(&TwoAddressInstructionPassID);          // 本篇 §2.2 (4)
addPass(&RegisterCoalescerID);                  // 本篇 §2.2 (5)
addPass(&RenameIndependentSubregsID);
addPass(&MachineSchedulerID);                   // pre-RA 调度
addRegAssignAndRewriteOptimized();              // :1299：RA → addPreRewrite
                                                //   → VirtRegRewriter → Scoring
addPass(&StackSlotColoringID);                  // 消费 LiveStacks
addPass(&MachineCopyPropagationID);             // 合并漏掉的 COPY 清理
addPass(&MachineLICMID);                        // 重载/remat 外提
```

快速路径 `addFastRegAlloc`（:1322）：仅 `PHIEliminationID` → 条件性
`TwoAddressInstructionPassID`（`RegAllocFast` 自己改写 tied operands 时省略，
注释在 :1324）→ `addRegAssignAndRewriteFast`（:1290）只加 RA pass——
**没有** `LiveIntervals`/合并器/`VirtRegRewriter`（RAFast 就地改写）。
分配器选择：`createTargetRegisterAllocator`（:1258，optimized→greedy、
否则 fast）、`createRegAllocPass`（:1274，`-regalloc=` 优先）。管线全图见
`../machine-ir/machine-pass-pipeline.md`。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析

bcc 管线止于 `tools/bcc_cc1.cc` 的 `-emit-ir`：`CodeGenModule`（`src/codegen/`）
产出 `ir::Module`，`IRPrinter` 打印 LLVM 语法 `.ll` 文本（`bcc_cc1.cc` :92）；
仓库内**没有任何 `llc` 调用**——寄存器分配整体处于"委托外部 `llc` 离线对照"的
状态，bcc 自身无机器 IR、无活跃性、无合并器。现有的寄存器事实源只有汇编器侧的
`include/bcc/as/register.hh` / `src/as/register.cc`：`RegClass`（`kGpr8`/
`kGpr8h`/`kGpr16`/`kGpr32`/`kGpr64`/`kRip`）、`Reg { cls, num 0..15 }`、
`IsExtended`（num ≥ 8 需 REX 扩展位）、`NeedsRex`（spl/bpl/sil/dil）、
`SizeBytes`、`LookupRegister`——它结构性掌握 x86-64 寄存器组，但只服务汇编器
的文本解析/编码，不构成分配器。bcc 的 IR/AST 全程 SSA（值皆虚拟），与
LLVM "ISel 只产 vreg"的纪律天然一致——MI 层（B0，规划 `include/bcc/mi/`）
落地后，本篇的三个前置 pass 与区间分析即可直接挂接。

**可直接复用的 bcc 既有事实**（已核实）：

| 现有 | 位置 | 角色 |
|---|---|---|
| `RegClass`/`Reg`/编码号 0-15/REX 规则 | `include/bcc/as/register.hh` | MI 层寄存器描述的编码事实源（分配序、regmask 的底层） |
| 全 SSA 值模型 | `src/codegen/`（`codegen_expr.cc` 等） | "ISel 只产 vreg"的前提已天然成立 |
| 测试基线 gtest 643 绿（含 `as` 17） | `tests/` | 本篇新增 pass 不得破坏的底线 |
| pass 驱动框架（`-run-pass=` 式单测入口） | `../machine-ir/machine-pass-pipeline.md`（规划） | 每 pass 可独立运行的测试形态 |

### 3.2 设计取舍（与 LLVM 的差异及理由）

**(1) slot 编号减半：每条指令 2 slot，步长 4。** LLVM 的 4 slot 中，
`Slot_EarlyClobber` 服务 early-clobber 约束、`Slot_Dead` 服务死定义杀伤点。
bcc 的 MI 表（M3，~100 条 x86-64）第一阶段不建模 early-clobber（div/mul 的
特殊形态先拆成多指令或保守序列），死定义直接以"空段"表示；于是 2 slot 足够——
偶数 slot =
指令入口（use 点），奇数 slot = 指令出口（def 点），块边界复用首指令入口 slot。
步长取 4（而非 2）保留每条指令后的插入白位，`Renumber` 只需局部重编。
差异记入已知差异清单（§7.3）。

**(2) 无 subreg lane ⇒ 砍掉整个 lane 家族。** `DetectDeadLanes`、`InitUndef`、
`RenameIndependentSubregs`、`SubRange`、`refineSubRanges` 全部不做：bcc 阶段 1
让 8/16 位值整字零扩展驻留在 64 位寄存器中、在边界处截断，vreg 无 lane 掩码，
`LiveInterval` 退化为纯 `LiveRange`。风险与回报对称：损失部分写共享（`al`/`eax`
/`rax` 各占独立 vreg），换来区间/合并/干涉三层复杂度全线下降。
x86 窄指令优化（LLVM `X86FixupBWInsts` 类）在 M6 后再评估。

**(3) 单寄存器类阶段：干涉矩阵退化为逐物理寄存器的段并集。** bcc 阶段 1 只有
GPR64 一个分配类（16 个物理寄存器，剔除 `rsp`/`rbp`），不需要
`RegisterClassInfo::getOrder` 的多类缓存与"类膨胀"（`NumInflated`）逻辑；
`LiveIntervalUnion` 逐 bank 的设计保留骨架但数组长度为 1（x86-64 GPR 是一个
寄存器单元/寄存器的扁平组）。引入 `kGpr32` 子类（M6+）时才需要 LLVM 式的
per-class 分配序。

**(4) 合并-lite：union-find 整段 join，保守拒绝值冲突。** 无 `VNInfo` 时无法
区分"同值重叠可融合"与"异值重叠冲突"，bcc 采用保守策略：两区间除在 COPY 点
相接外有任何重叠即拒绝 join（sound：绝不引入错值；代价：放弃 LLVM 逐值合并的
少数额外收益）。实现为 union-find：COPY 两端类相同 + 试合并后段列表保持有序
不相交 ⇒ 合并并改写操作数；否则保留 COPY 留给 `VirtRegRewriter` 阶段的死拷贝
清理或 `MachineCopyPropagation` 类 pass。这一裁剪与 `register_allocator.md`
§5.2 的既定设计一致，且 LLVM 的 `joinCopy` 失败回退链（remat/commuting-def/
partial-redundancy）全部不进第一阶段——合并失败即放弃，无 retries。

**(5) PHI 消除照抄 LLVM 方案（无环、无 swap 临时）。** 采用 §2.2 (3) 核实的
"IncomingReg + 前驱源 COPY + 块顶目的 COPY"方案：它天然并行安全，不需要
经典并行拷贝降环的临时变量技巧（旧研究文档 §5.2 的提法按此更新）；临界边
分割（`SplitPHIEdges`）第一阶段不做（它是合并质量优化而非正确性需求，
LLVM 也用 `Opts.phi_elim_edge_splitting` 开关控制）。

**(6) 两地址：先"无脑插 COPY"，commute 后补。** `A = B op C` →
`COPY t, B; t op= C`（t 为新 vreg），tied 约束由 MI 表 `getOperandConstraint`
（bcc 版 MCOI_TIED_TO 表驱动）声明。LLVM 的 commute 改造（另一操作数恰被
杀伤则交换操作数免掉 COPY）与 `convertToThreeAddress`（`lea` 替代 `add`）在
RA-3 阶段补齐——先保证正确，再省指令。

**(7) 溢出权重简化。** 保留 `normalizeSpillWeight` 的形状
（使用频率 ÷ (长度 + 常数)），但块频率先用深度近似（内层循环 ×3^depth），
`MachineBlockFrequencyInfo` 类分析进 B5 后再换精确值；remat ×0.5 与
`markNotSpillable`（零长 + 不跨 call）两条规则保留。

### 3.3 流程与难点

bcc 阶段 1 的完整流程（挂接在 `../machine-ir/machine-pass-pipeline.md` 的
RA 块位置，对应 LLVM 顺序的裁剪版）：

```
MI（SSA，vreg 唯一定义）
  → BccPhiElimination        # §3.2 (5)：IncomingReg + COPY 对
  → BccTwoAddressRewrite     # §3.2 (6)：tied 修复 COPY
  → （BccRegisterCoalescer   # §3.2 (4)：union-find 合并-lite；可与上一步同 pass）
  → BccSlotIndexes           # 编号（2 slot/指令）
  → BccLiveIntervals         # 区间（后向单遍 + 前驱 live-out 并集）
  → 分配器（RA-1 块局部 / RA-2 线性扫描 / RA-3 greedy-lite）
```

顺序差异说明：LLVM 因 `LiveIntervals` 是 PHI 消除/两地址/合并的**增量维护**
对象（三 pass 都在边变换边改 LIS），被迫先把 LIS 建在 SSA 形态上。bcc 第一
阶段让三个变换 pass 先跑完、区间**事后一次性**计算——省掉全部增量维护代码
（`handleMove`/`insertMBBInMaps`/`shrinkToUses` 家族），代价是变换 pass 无法
做基于区间的精细决策（commute 的杀伤判断退化为"块内最后使用"扫描）。这是
显式取舍：正确性零风险，精度损失记入 §7.3 已知差异。

**难点清单**：

| # | 难点 | 处理 |
|---|---|---|
| E1 | PHI 消除后 `IncomingReg` 多定义，破坏"SSA 一遍出区间"假设 | 区间计算对每个 vreg 按 def 集合分段：块入口活跃且多前驱 live-out 时在块边界拼接段（LLVM `extendToUses` 构造 SSA 的简化版，见 §4.2 的 `BuildBlockBoundary`） |
| E2 | tied 修复 COPY 让 `A = B` 的 B 在 A 定义后死亡，块内区间易算错端点 | 修复 pass 按"先插 COPY、后重算"的两段式实现，COPY 插入用纯 MI API；区间整函数重算，不存在陈旧状态 |
| E3 | 合并 union-find 的级联（A 合 B 后 B 又出现在另一 COPY 里） | find 路径压缩 + 合并后区间挂在根 vreg；工作表循环直到无进展（`copyCoalesceWorkList` 同构） |
| E4 | 跨 call 的区间落进 caller-saved 寄存器 | regmask 事实在 MI 层由 call 指令的 `RegMask` 操作数携带（B0 定义）；区间分析收集 call 位置（`computeRegMasks` 同构），本篇只记录、消费在分配器文档 |
| E5 | 8/16 位值的截断语义与整字寄存器的冲突 | 约定：截断指令显式发出（`movsbl` 类或 `and`），vreg 全程 64 位零/符号扩展；MI 表校验器拒绝窄写后窄读的非法模式 |
| E6 | 块顺序影响 slot 语义（回边、不可达块） | 编号前跑不可达块消除（`UnreachableMachineBlockElim` 的 bcc 对应，线性扫 reachability 即可）；布局顺序 = 当前 MBB 链表序 |

---

## 4. 数据结构与 Class API 设计

以下均**规划**代码（M3/M4 落地），路径 `include/bcc/mi/`、`src/mi/` 尚不存在。

### 4.1 寄存器信息与 slot 编号

```cpp
// include/bcc/mi/machine_register_info.hh（规划）
#pragma once
#include <cstdint>
#include <vector>
#include "bcc/as/register.hh"      // bcc::as::Reg / RegClass（编码事实源）

namespace bcc::mi {

using VReg = unsigned;             // 虚拟寄存器：稠密无符号 id（0 保留）
constexpr VReg kInvalidVReg = 0;

/// 物理/虚拟寄存器统一操作数寄存器值：
/// bit 31 = 1 表示虚拟寄存器（llvm::Register 的同构设计）。
struct RegId {
  uint32_t bits = 0;
  bool IsVirtual() const { return (bits >> 31) != 0; }
  VReg GetVReg() const { return bits & 0x7FFFFFFF; }
  as::Reg GetPhys() const;         // 低 8 位：(RegClass, num)
  static RegId Virt(VReg v);
  static RegId Phys(as::Reg r);
};

/// llvm::MachineRegisterInfo 的 bcc 子集（register_allocator.md §5.1 定稿）。
class MachineRegisterInfo {
 public:
  VReg CreateVReg(as::RegClass cls);            // 稠密 id；记录类
  unsigned GetNumVRegs() const { return classes_.size(); }
  as::RegClass GetRegClass(VReg v) const { return classes_[v]; }

  // def-use 链：def_instructions(v) / use_instructions(v) 视图
  std::vector<MachineInstr*>& GetDefs(VReg v) { return defs_[v]; }
  std::vector<MachineInstr*>& GetUses(VReg v) { return uses_[v]; }
  bool HasNoUses(VReg v) const;

  // COPY 提示（合并器/分配器共用；llvm::MRI::setRegAllocationHint 同构）
  void SetCopyHint(VReg v, RegId hint);
  RegId GetCopyHint(VReg v) const;

 private:
  std::vector<as::RegClass> classes_;
  std::vector<std::vector<MachineInstr*>> defs_, uses_;
  std::vector<RegId> hints_;
};

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/slot_indexes.hh（规划）
#pragma once
#include <cstdint>
#include <vector>

namespace bcc::mi {

/// llvm::SlotIndex 的 2-slot 简化版（§3.2 (1)）。
/// 编码：entry 序号 << 2 | slot(0=入口/use, 1=出口/def)；步长 4。
class SlotIndex {
 public:
  bool IsValid() const { return entry_ != 0; }
  unsigned GetEntry() const { return entry_; }
  unsigned GetSlot() const { return slot_; }
  unsigned GetRaw() const { return (entry_ << 2) | slot_; }
  SlotIndex GetDefSlot() const { return {entry_, 1}; }
  static SlotIndex FromRaw(unsigned raw) { return {raw >> 2, raw & 3}; }
  bool operator<(const SlotIndex& o) const { return GetRaw() < o.GetRaw(); }
 private:
  SlotIndex(unsigned e, unsigned s) : entry_(e), slot_(s) {}
  unsigned entry_ = 0;   // 0 = invalid
  unsigned slot_ = 0;
};

/// llvm::SlotIndexes 的 bcc 版：MI ↔ entry 双向映射 + 局部重编号。
class SlotIndexes {
 public:
  void Analyze(MachineFunction& mf);              // 首次全量编号
  SlotIndex GetInstructionIndex(const MachineInstr& mi) const;
  SlotIndex GetBlockStartIndex(const MachineBasicBlock& mbb) const;
  SlotIndex InsertMachineInstrInMaps(MachineInstr& mi);  // 返回新 slot
  void RemoveMachineInstrFromMaps(MachineInstr& mi);     // 标记 erased
 private:
  void RenumberFrom(unsigned entry);              // 只重编尾部（llvm :361 同构）
  // entry 数组：{MachineInstr*, unsigned index, bool erased}
};

}  // namespace bcc::mi
```

### 4.2 区间分析

```cpp
// include/bcc/mi/live_intervals.hh（规划）
#pragma once
#include <vector>
#include "bcc/mi/slot_indexes.hh"

namespace bcc::mi {

/// llvm::LiveInterval::Segment 的无 VNInfo 版（§3.2 (4)：整段 join 保守策略）。
/// 区间 [start, end)，start 闭 end 开——与 LLVM 相同的半开约定。
struct Segment {
  SlotIndex start, end;
  bool operator<(const Segment& o) const {
    return start.GetRaw() < o.start.GetRaw() ||
           (start.GetRaw() == o.start.GetRaw() && end.GetRaw() < o.end.GetRaw());
  }
};

/// llvm::LiveInterval 的 bcc 版：有序、已合并（相邻不重叠）段列表。
struct LiveInterval {
  VReg reg = kInvalidVReg;
  float weight = 0.0f;                 // §3.2 (7) 简化权重；分配器消费
  std::vector<Segment> segments;       // 有序不相交
  bool Overlaps(const LiveInterval& o) const;          // 双指针（llvm :443 同构）
  bool Overlaps(SlotIndex s, SlotIndex e) const;
  bool LiveAt(SlotIndex i) const;
  unsigned GetSize() const;            // Σ段长（llvm getSize :825 同构）
};

/// 函数级分析对象（llvm::LiveIntervals + LiveIntervalsCalc 合并体）。
class LiveIntervals {
 public:
  void Analyze(MachineFunction& mf);   // computeVirtRegs 同构：一次算全部
  const LiveInterval& GetInterval(VReg v) const;
  bool HasInterval(VReg v) const;
  const SlotIndexes& GetSlotIndexes() const;

  // call regmask 位置（llvm computeRegMasks :274 同构；分配器消费 E4）
  const std::vector<SlotIndex>& GetRegMaskSlots() const { return regmask_slots_; }

  void Print(std::ostream& os) const;  // §8：INTERVALS 段格式对齐 LLVM

 private:
  // E1 的块边界拼接：多前驱 live-out 在块入口合段（extendToUses 简化版）
  void ExtendToUses(LiveInterval& li, VReg v);
  void BuildBlockBoundary(LiveInterval& li, const MachineBasicBlock& mbb);
  SlotIndexes* indexes_ = nullptr;
  std::vector<LiveInterval> intervals_;        // 按 VReg 稠密下标
  std::vector<SlotIndex> regmask_slots_;
};

}  // namespace bcc::mi
```

### 4.3 三个前置变换 pass

```cpp
// include/bcc/mi/phi_elimination.hh（规划）
namespace bcc::mi {

/// llvm::PHIEliminationImpl（PHIElimination.cpp :58）的无 LIS 增量版。
/// run：逐块 LowerPhis；leave-SSA 语义由"多定义 IncomingReg"自然体现。
class PhiElimination {
 public:
  bool Run(MachineFunction& mf);
  struct Stats { unsigned num_lowered = 0; unsigned num_reused = 0; };
  const Stats& GetStats() const { return stats_; }
 private:
  void LowerPhis(MachineBasicBlock& mbb);       // llvm LowerPHINode :366 同构
  // 全 undef 来源 → IMPLICIT_DEF（llvm allPhiOperandsUndefined 分支）
  Stats stats_;
};

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/two_address_rewrite.hh（规划）
namespace bcc::mi {

/// llvm::TwoAddressInstructionImpl（TwoAddressInstructionPass.cpp :78）裁剪版。
/// tied 约束由 MI 表声明：TiedTo(dst_operand_idx) → src_operand_idx。
/// 第一阶段恒插 COPY（§3.2 (6)）；commute 在 RA-3 阶段补。
class TwoAddressRewrite {
 public:
  bool Run(MachineFunction& mf);
  struct Stats { unsigned num_two_addr = 0; unsigned num_copies = 0;
                 unsigned num_commuted = 0; };
  const Stats& GetStats() const { return stats_; }
 private:
  int GetTiedTo(const MachineInstr& mi, unsigned def_idx) const;  // 表查询
  void RewriteTiedPair(MachineInstr& mi, unsigned def_idx, unsigned use_idx);
  Stats stats_;
};

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/register_coalescer.hh（规划）
namespace bcc::mi {

/// union-find 合并-lite（§3.2 (4)；llvm RegisterCoalescer::joinCopy :1992
/// 的整段保守版）。CoalescerPair 概念折叠进 JoinPair。
class RegisterCoalescer {
 public:
  bool Run(MachineFunction& mf, LiveIntervals& lis);
  struct Stats { unsigned num_joins = 0; unsigned num_rejected = 0;
                 unsigned num_dead_copies = 0; };
  const Stats& GetStats() const { return stats_; }
 private:
  struct JoinPair { VReg dst, src; MachineInstr* copy; };
  // 类相同 + 试合并后段列表有序不相交（COPY 点相接除外）才 union
  bool TryJoin(const JoinPair& p);
  VReg Find(VReg v) const;                       // 路径压缩
  void RewriteUses(VReg from, VReg to);          // llvm updateRegDefsUses :1807 同构
  std::vector<VReg> parent_;                     // union-find
  Stats stats_;
};

}  // namespace bcc::mi
```

### 4.4 所有权与调用关系

- `LiveInterval` 值语义、由 `LiveIntervals` 稠密表拥有；`SlotIndex` 只在
  `SlotIndexes` 存活期有效（erased entry 不可解引用——照抄 LLVM 的约定，
  用 `RemoveMachineInstrFromMaps` 后的断言抓违例）。
- 调用链：`PhiElimination/TwoAddressRewrite/RegisterCoalescer`（纯 MI 变换，
  不持有 LIS）→ `SlotIndexes::Analyze` → `LiveIntervals::Analyze` →
  分配器（`bcc-regalloc-design.md` §4）。
- 库依赖：`bcc_mi` → `bcc_as`（`register.hh`）+ `bcc_ir`（符号/名表仅打印用）。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/mi/machine_register_info.hh`、`src/mi/machine_register_info.cc` | 新增（规划） | §4.1 `MachineRegisterInfo`/`RegId` | RA 的一切输入 |
| `include/bcc/mi/slot_indexes.hh`、`src/mi/slot_indexes.cc` | 新增（规划） | §4.1 `SlotIndex`/`SlotIndexes` | 编号层 |
| `include/bcc/mi/live_intervals.hh`、`src/mi/live_intervals.cc` | 新增（规划） | §4.2 `Segment`/`LiveInterval`/`LiveIntervals` | 区间层 |
| `include/bcc/mi/phi_elimination.hh`、`src/mi/phi_elimination.cc` | 新增（规划） | §4.3 | phi → COPY |
| `include/bcc/mi/two_address_rewrite.hh`、`src/mi/two_address_rewrite.cc` | 新增（规划） | §4.3 | tied 修复 |
| `include/bcc/mi/register_coalescer.hh`、`src/mi/register_coalescer.cc` | 新增（规划） | §4.3 | 合并-lite |
| `src/CMakeLists.txt` | 修改 | `bcc_mi` 目标与依赖行（与 B0 文档合并为一次改动） | 构建 |
| `tests/unittest/mi/`、`tests/regression/mi/` | 新增 | §7 全部测试 | 验证 |

**不修改**：`src/as/*`（`register.hh` 只读消费）、`src/codegen/*`、`src/ir/*`。
B0（`machine-ir-data-model.md`）定义的 `MachineFunction`/`MachineInstr` 为
既有输入，本文档不重复其定义。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式（均已核实）

```sh
# MIR 单 pass 入口（machine_codegen.md §1.1 同款）；slot-indexes 是
# preserve-all 分析（SlotIndexes.cpp:45），观察编号需配合打印 pass
llc -run-pass=slot-indexes -o - a.mir        # legacy pass 名 = DEBUG_TYPE
# 区间打印：LiveIntervalsPrinterPass / SlotIndexesPrinterPass（新 PM，.h :594/:704）
# 逐 pass 统计（§2 各 STATISTIC 全量输出）
llc -O2 -stats -o /dev/null a.ll
llc -O2 -debug-only=phi-node-elimination …   # PHIElimination.cpp:54
llc -O2 -debug-only=two-address-instruction … # TwoAddressInstructionPass.cpp:67
llc -O2 -debug-only=calcspillweights …       # CalcSpillWeights.cpp
# 合并质量闸门：临界边分割开关是 CodeGenOptions 字段（非 llc 旗标）
#   CodeGenOptions.td:425 "phi-elim-edge-splitting"（默认 true）
#   消费点 PHIElimination.cpp:251 `Opts->phi_elim_edge_splitting && LIS`
```

### 6.2 bcc 中的命令行设计（规划，随 M3/M4 落地）

| 目的 | 命令 |
|---|---|
| 打印 PHI 消除/两地址/合并后的 MI | `bcc-cc1 -emit-mir -run-pass=phi-elimination,two-address-rewrite,coalescer x.c` |
| 打印区间（格式对齐 LLVM `INTERVALS` 段） | `bcc-cc1 -emit-mir -run-pass=liveintervals -print-intervals x.c` |
| 单 pass 统计 | `bcc-cc1 -emit-mir -run-pass=… -stats x.c`（§8 指标） |
| 关合并（差分对照用） | `bcc-cc1 -emit-mir -no-coalescer …` |

命名与 `-run-pass=` 语法对齐 LLVM（`machine-pass-pipeline.md` 的驱动框架）；
`-no-coalescer` 是差分测试的 A/B 开关，不进默认管线。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 预期 |
|---|---|---|---|
| S1 | 直线块内 vreg 定义+两处使用 | 正常 | 1 段 `[def 出口, 末 use 出口)`；`GetSize` = 段长 |
| S2 | 贯穿示例：3 块活跃 vreg | 正常 | 3 段相接（或经块边界拼接为连续段）；`LiveAt` 全点真 |
| S3 | join 块双前驱 phi（不同来源） | 正常 | phi 消除产出 2 条前驱 COPY + 1 条块顶 COPY；`IncomingReg` 2 个 def 2 个段 |
| S4 | 同块双 phi 交换形态（`phi1=[%x2,p]`、`phi2=[%x1,p]`） | 边界 | 无环：消除正确（§3.2 (5) 论证），合并后 COPY 全消 |
| S5 | phi 来源块同时是多个 phi 的来源 | 正常 | 同前驱两条 COPY 顺序无冲突（`MBBsInsertedInto` 同构去重） |
| S6 | tied `add`（`A = B + C`，B 非最后使用） | 正常 | 插 1 条 COPY；`NumCopies` = 1 |
| S7 | tied `add` 且另一操作数被杀伤 | 边界 | 第一阶段仍插 COPY（commute 未实现），COPY 由后续阶段消——通过性测试 |
| S8 | 合并：COPY 两端区间仅在 COPY 点相接 | 正常 | join 成功，COPY 删除，`NumJoins` = 1 |
| S9 | 合并：COPY 两端区间真重叠 | 错误场景 | 拒绝 join（`NumRejected`），COPY 保留，函数输出不变 |
| S10 | 合并级联：A-B join 后 B 出现在第二 COPY | 边界 | find 根合并，第二 COPY 亦消（E3） |
| S11 | 不可达块含 def（R4 类输入） | 边界 | 块先被消除，区间不含其 slot；Verifier 过 |
| S12 | 跨 call 的长区间 | 边界 | `GetRegMaskSlots` 含 call 位置；区间横跨之（消费在分配器文档） |
| S13 | 8 位值往返（截断-扩展-使用） | 边界 | 全 64 位驻留约定成立；无 lane 相关逻辑触发 |
| S14 | 删除指令后查询旧 slot | 错误场景 | erased 断言触发（§4.4 约定） |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/mi/live_intervals_test.cc（节选，规划）
TEST_F(MiTest, ThreeBlockVregSpansSegments) {           // S2
  BuildMi("entry: %3 = add %1, %2; br loop\n"
          "loop: %4 = add %3, 1; br loop cond\n"
          "exit: ret %3");
  LiveIntervals lis;
  lis.Analyze(mf());
  const LiveInterval& li = lis.GetInterval(3);
  ASSERT_FALSE(li.segments.empty());
  for (const auto& seg : li.segments)
    EXPECT_LT(seg.start.GetRaw(), seg.end.GetRaw());    // 半开段有效
  EXPECT_TRUE(li.LiveAt(lis.GetSlotIndexes()
                            .GetInstructionIndex(FindMi("ret"))));
}

TEST_F(MiTest, CoalescerRejectsRealOverlap) {           // S9
  BuildMi("%1 = …; %2 = …; use %1; use %2; %2 = COPY %1  // 区间重叠");
  RegisterCoalescer rc;
  EXPECT_TRUE(rc.Run(mf(), lis()));
  EXPECT_EQ(rc.GetStats().num_rejected, 1u);            // 保守拒绝
  EXPECT_TRUE(HasInstr("COPY"));                        // COPY 保留
}
```

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| MI Verifier | 每个变换 pass 后跑 `../machine-ir/machine-ir-data-model.md` 的 Verifier（def-before-use、无 PHI 残留、tied 约束满足） |
| 区间性质测试 | 对每个 vreg 断言：每个 def 在某段内、每个 use 在某段内（`computeVirtRegs` 的性质化重述），随机构造 1000 函数扫描 |
| LLVM 交叉对照 | 同一 `.c` 走 `clang -O0 -mllvm -stop-after=phi elimination`？——不可行（工具链差异）；改用 **MIR 级对照**：构造等价 MIR 片段，`llc -run-pass=phi-node-elimination,two-address-instruction,register-coalescer`（legacy pass 名，已核实：`PHIElimination.cpp:54`、`TwoAddressInstructionPass.cpp:67`、`RegisterCoalescer.cpp:382`）与 bcc 管线逐条比 COPY 数量（允许 bcc 更保守：S7 类差异显式豁免） |
| 差分执行 | 全语料 `-no-coalescer` A/B：程序输出一致（合并是纯优化） |
| 已知差异清单 | 2-slot 编号、无 lane、保守整段合并、无 commute、无临界边分割、无 LIS 增量维护——逐条写入本文档并在对照测试中豁免 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/mi/slot_indexes_test.cc          # 编号/插入/重编号
tests/unittest/mi/live_intervals_test.cc        # S1/S2/S12/S14
tests/unittest/mi/phi_elimination_test.cc       # S3/S4/S5
tests/unittest/mi/two_address_rewrite_test.cc   # S6/S7
tests/unittest/mi/register_coalescer_test.cc    # S8/S9/S10
tests/regression/mi/ra-prepasses/*.c|.check     # 端到端 MIR 快照
```

经 `gtest_discover_tests` 进 ctest；基线 gtest 643 绿（含 `as` 17）不得回退。

---

## 8. 可观测性设计（Observability）

**统计量**（bcc 侧新增，命名对齐 LLVM 的 STATISTIC；LLVM 侧已核实的对应物在
括号内）：

| bcc 统计量 | 含义 | LLVM 对照 |
|---|---|---|
| `slot-indexes-NumRenumbers` | 局部重编号次数（插入代价诊断） | `NumLocalRenum`（`SlotIndexes.cpp` :48） |
| `phi-elim-NumLowered` / `NumReused` | phi 消除量/复用量 | `NumLowered`/`NumReused`（`PHIElimination.cpp` :209/:211） |
| `two-address-NumTwoAddr` / `NumCopies` / `NumCommuted` | tied 指令数/插入 COPY 数/交换改造数 | `NumTwoAddressInstrs`/`NumCommuted`/`NumAggrCommuted`（`TwoAddressInstructionPass.cpp` :69-71） |
| `coalescer-NumJoins` / `NumRejected` / `NumDeadCopies` | 合并成功/保守拒绝/死拷贝删除 | `numJoins`（`RegisterCoalescer.cpp` :69）；bcc 无 `numCrossRCs`/`NumLaneConflicts`（:70/:75）对应物 |
| `liveintervals-NumIntervals` / `NumRegMaskSlots` | 区间数/call 掩码点数 | `LiveIntervals.cpp` 的 intervals 表与 `computeRegMasks` |
| `spillweight-NumNotSpillable` | 零长不可溢区间 | `markNotSpillable` 分支（`CalcSpillWeights.cpp`） |

**结果打印**：`Print(std::ostream&)` 输出 LLVM `LiveIntervals::print`
（`LiveIntervals.cpp` :202）的 `********** INTERVALS **********` 两段式格式
（段列表 + RegMasks 行），保证与 `llc` 输出肉眼可比：

```sh
$ bcc-cc1 -emit-mir -run-pass=liveintervals -print-intervals samples/loop_sum.c
********** INTERVALS **********
%3 = [16r,64r)  # 贯穿示例：entry 定义 → exit 返回，横跨 3 块
```

`-print-changed` 类逐 pass 差异（`opt/infra/observability.md` §6 的机制延伸到
MI 层）标注每个 pass 增删的指令；`-stats` 汇总上表。观测入口全部是可选 pass，
默认管线零开销。

---

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| L-A1 `MachineRegisterInfo` + slot 编号 | B0（`machine-ir-data-model.md`）落地 | `machine_register_info.*`、`slot_indexes.*` | S1；插入/删除后的重编号正确（S14 断言） |
| L-A2 `PhiElimination` | L-A1 | `phi_elimination.*` | S3/S4/S5；Verifier 过（无 PHI 残留）；统计可观测 |
| L-A3 `TwoAddressRewrite` | L-A2（MI 表 tied 声明随 B0 表定稿） | `two_address_rewrite.*` | S6/S7；所有 tied 指令经重写后约束满足（Verifier 检查） |
| L-A4 `RegisterCoalescer`（union-find） | L-A2, L-A3 | `register_coalescer.*` | S8/S9/S10；`-no-coalescer` 差分一致 |
| L-A5 `LiveIntervals` | L-A1 | `live_intervals.*` + regmask 收集 | S1/S2/S12；区间性质测试 1000 随机函数全过 |
| L-A6 打印/统计/回归快照 | L-A5 | `Print`、`-stats`、regression 用例 | §8 输出格式锁定进 `.check` |

**完成定义**：

1. §7.1 的 S1–S14 全部通过；S7/S9 的"保守/通过"行为是验收条件而非缺陷。
2. L-A1→L-A5 构成分配器文档（`llvm-regalloc-allocators.md`、
   `bcc-regalloc-design.md`）的可用输入：`LiveIntervals` + 权重接口就绪。
3. 基线 gtest 643 绿不回退；新增测试常驻 CI。
4. 与 LLVM 的已知差异清单（§7.3 末行）在交叉对照测试中显式豁免并保持文档同步。

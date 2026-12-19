# LLVM 调度框架（LLVM Scheduling Framework）

> LLVM 在后端管线的**三个不同位置**部署指令调度器：选择期（SelectionDAG 发射排序）、
> pre-RA（寄存器分配前、SSA 形态、以寄存器压力为核心约束）、post-RA（分配后、物理寄存器
> 世界、以真实 hazard 为约束）。三处共用同一套骨架——`SUnit` 依赖图 + 列表调度引擎 +
> 策略/执行器分离（`MachineSchedStrategy`）+ 数据驱动的 `MCSchedModel` 机器模型。
> 本文逐文件拆解这套框架（所有引用均在本地 LLVM 源树核实），并给出 bcc 的采纳/不采纳清单。
> 先说结论：**这套框架对 bcc 是"要不要抄整个引擎"的答案为"不抄"，但其中三块设计
> （依赖图构建、策略模式、机器模型两列数据）值得在正确的时机按简化版落地。**

> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（LLVM 实现分析 + bcc 采纳清单） |
> | LLVM 参照 | `llvm/lib/CodeGen/TargetPassConfig.cpp`、`llvm/lib/CodeGen/MachineScheduler.cpp`、`llvm/include/llvm/CodeGen/MachineScheduler.h`、`llvm/lib/CodeGen/PostRASchedulerList.cpp`、`llvm/lib/CodeGen/ScheduleDAGInstrs.cpp`、`llvm/include/llvm/CodeGen/ScheduleDAG.h`（`SDep`/`SUnit`）、`llvm/lib/CodeGen/SelectionDAG/ScheduleDAGSDNodes.cpp`、`llvm/lib/CodeGen/SelectionDAG/ScheduleDAGRRList.cpp`、`llvm/include/llvm/MC/MCSchedule.h`、`llvm/lib/MC/MCSchedule.cpp`、`llvm/lib/CodeGen/TargetSchedule.cpp`、`llvm/lib/CodeGen/RegisterPressure.cpp`、`llvm/lib/CodeGen/ScoreboardHazardRecognizer.cpp`、`llvm/lib/CodeGen/PostRAHazardRecognizer.cpp`、`llvm/lib/CodeGen/MacroFusion.cpp`、`llvm/lib/CodeGen/ExecutionDomainFix.cpp`、`llvm/lib/CodeGen/BreakFalseDeps.cpp`、`llvm/lib/CodeGen/MachinePipeliner.cpp`、`llvm/lib/Target/X86/X86SchedSkylakeClient.td` 等 |
> | 依赖 | `../machine-ir/machine-ir-data-model.md`（`MachineInstr`/`MachineBasicBlock` 数据模型）、`../instruction-selection/selectiondag-route.md`（选择期调度的宿主）、`../register-allocation/liveness-and-coalescing.md`（pre-RA 调度的活性行为输入）、`../register-allocation/bcc-regalloc-design.md`（压力上限的物理来源） |
> | 被依赖 | `bcc-post-ra-scheduler.md`（本目录 P3 设计稿，复用本文 §3 的采纳清单）、`../machine-optimization/post-ra-machine-passes.md`（post-sched 修复类 pass 的宿主目录） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

指令调度回答一个问题：**给定一段语义等价可重排的指令，按什么顺序发射？**
x86-64 乱序核（OoO）在运行时已经做了大量重排，所以调度的静态收益天然有限——
这不是 bcc 的偏见，而是 LLVM 自己的行为：`-O0` 时三个调度器全部缺席
（`TargetPassConfig.cpp` 的插入点全部带 `getOptLevel() != CodeGenOptLevel::None`
守卫；SelectionDAG 侧 `createDefaultScheduler` 在 `OptLevel == None` 时直接退到
source 序发射，`SelectionDAGISel.cpp:312-315`）。

调度要解决的残余问题有三类，LLVM 的三个插入点各自对应其一：

| 问题 | 插入点 | 核心约束 |
|---|---|---|
| DAG→线性指令的发射顺序（选择期） | SelectionDAG 内 | 树/图形状、折叠对相邻性 |
| ILP 与寄存器压力的平衡（pre-RA） | `MachineScheduler`（phi 消除后、RA 前） | 压力上限（不增溢出）与关键路径的折中 |
| 真实延迟与 hazard（post-RA） | `PostRASchedulerList` / `PostMachineScheduler` | 物理寄存器反依赖、发射端口、硬件 stall |

框架的公共结构自 LLVM 3.5 稳定至今：**依赖图（`SUnit`/`SDep`）+ 列表调度引擎
（`ScheduleDAGMI`/`ScheduleDAGInstrs`）+ 策略对象（`MachineSchedStrategy`）+
机器模型（`MCSchedModel`）**。理解这四件套，三个插入点就只是同一引擎的不同参数化。

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 组件 | 文件 | 关键类/入口（行号已核实） |
|---|---|---|
| 管线装配 | `llvm/lib/CodeGen/TargetPassConfig.cpp` | `addMachinePasses()`（:983）、`addOptimizedRegAlloc()`（:1336） |
| pre-RA 调度主 pass | `llvm/lib/CodeGen/MachineScheduler.cpp`（5353 行） | `MachineSchedulerBase`（:235）、`MachineSchedulerImpl`（:240 起）、`PostMachineSchedulerImpl`（:297）、legacy pass（`MachineSchedulerLegacy` :331、`SSAMachineSchedulerLegacy` :343、`PostMachineSchedulerLegacy` :355） |
| 调度框架声明 | `llvm/include/llvm/CodeGen/MachineScheduler.h` | `MachineSchedStrategy`（:247）、`ScheduleDAGMI`（文档 :351）、`ScheduleDAGMILive`（文档 :482）、`GenericSchedulerBase`（:1151）、`GenericScheduler`（:1320）、`PostGenericScheduler`（:1404）、`SchedBoundary`（`ResourceSegments` :712）、`createSchedLive`（:1485）、`createSchedPostRA`（:1499） |
| 依赖图构建 | `llvm/lib/CodeGen/ScheduleDAGInstrs.cpp` | `ScheduleDAGInstrs::buildSchedGraph`（:1178）、`ScheduleDAGDependencyBuilder::buildDeps`（:940） |
| 依赖图数据结构 | `llvm/include/llvm/CodeGen/ScheduleDAG.h` | `SDep`（:55，Kind :58-63、OrderKind :74-81）、`SUnit`（:253，`Depth`/`Height` :295-296） |
| post-RA 传统调度器 | `llvm/lib/CodeGen/PostRASchedulerList.cpp` | `SchedulePostRATDList`（:86，自上而下列表调度）、`PostRASchedulerLegacy`（要求 `NoVRegs`） |
| 选择期调度器 | `llvm/lib/CodeGen/SelectionDAG/ScheduleDAGSDNodes.cpp`、`ScheduleDAGRRList.cpp`、`ScheduleDAGFast.cpp`、`ScheduleDAGVLIW.cpp` | `createDefaultScheduler`（`SelectionDAGISel.cpp:302`）、`createBURRListDAGScheduler` 等 |
| 寄存器压力 | `llvm/lib/CodeGen/RegisterPressure.cpp`、`llvm/include/llvm/CodeGen/RegisterPressure.h` | `RegisterPressure`（基类 :49）、`IntervalPressure`（:68）、`PressureChange`（:103 起）、`PressureDiffs`（:233）、`RegPressureTracker`（:394） |
| 机器模型 | `llvm/include/llvm/MC/MCSchedule.h`、`llvm/lib/MC/MCSchedule.cpp`、`llvm/lib/CodeGen/TargetSchedule.cpp` | `MCSchedModel`、`MCSchedClassDesc`（:124）、`TargetSchedModel`（TargetSchedule.h:31） |
| hazard | `llvm/lib/CodeGen/ScoreboardHazardRecognizer.cpp`、`PostRAHazardRecognizer.cpp` | 计分板式 hazard 识别 |
| 宏融合 | `llvm/lib/CodeGen/MacroFusion.cpp`、`llvm/include/llvm/CodeGen/MacroFusion.h` | `createMacroFusionDAGMutation`（:63） |

### 2.2 执行流程

以 pre-RA `MachineScheduler` 为例（其余插入点同形）：

```
runOnMachineFunction:
  遍历 MBB；每个 MBB 切成 scheduling region（以"不可分析"事件为界：
  call、volatile、inline-asm 等，见 buildDeps 的 BarrierChain）
  对每个 region:
    1. buildSchedGraph(AA, RPTracker, PDiffs, LIS, TrackLaneMasks)
       —— ScheduleDAGInstrs.cpp:1178，把 region 内每条 MI 变成一个 SUnit
    2. 若策略要压力跟踪（shouldTrackPressure，MachineScheduler.h:263）：
       initRegPressure（MachineScheduler.cpp:1674）算出 region 压力基线，
       标出超限压力集（RegionCriticalPSets）
    3. 逐个施加 ScheduleDAGMutation::apply（CopyConstrain、目标宏融合等）
    4. findRootsAndBiasEdges（MachineScheduler.cpp:1331 起）：
       无前驱 → Top 根；无后继 → Bottom 根；biasCriticalPath 选关键路径
    5. 主循环 listSchedule：反复 SchedImpl->pickNode(IsTopNode) →
       ScheduleDAGMI::scheduleNode（更新 Top/Bot 就绪周期、释放后继），
       直到 Top == Bottom（区域耗尽）
    6. postProcessDAG 后按 Sequence 重写指令序列；PdValues/debug 值归位
```

post-RA 传统路径（`PostRASchedulerList.cpp`）更简单：`SchedulePostRATDList`
只有自上而下方向（`ListScheduleTopDown`），用 `LatencyPriorityQueue` +
`PendingQueue`，配 `ScheduleHazardRecognizer`（stall 检查）和
`AntiDepBreaker`（可选，`-misched-postra-break-antideps` 家族，MachineScheduler.cpp:182
附近是 post-RA 新管线的同类开关）。

### 2.3 算法与数据结构

**（1）依赖边分类。** `SDep`（`ScheduleDAG.h:55`）只有 4 个 Kind（:58-63）：
`Data`（真依赖，默认 latency 1，:120-123）、`Anti`（WAR，寄存器）、`Output`（WAW）、
`Order`（一切其他序）。内存/链/簇边不是独立 Kind，而是 `Order` 边的 6 个 OrderKind
（:74-81）：`Barrier`（未知屏障）、`MayAliasMem`/`MustAliasMem`（内存依赖）、
`Artificial`（强人为边）、`Weak`（弱边，策略可违反但须自证正确）、`Cluster`（簇内
相邻弱边）。旧英文文档把 "chain/cluster/memory" 并列为 Kind，本树核实后应统一
表述为"Order 边的 OrderKind 细分"。

**（2）依赖图构建。** `buildSchedGraph`（`ScheduleDAGInstrs.cpp:1178`）委托给
`ScheduleDAGDependencyBuilder::buildDeps`（:940）：**自底向上**遍历 region，
每条 MI 一个 `SUnit`；def 先于 use 处理（物理寄存器走 `addPhysRegDeps`
——含寄存器掩码对 call/clobber 的处理；vreg 走 `addVRegDefDeps`/`addVRegUseDeps`）；
无 region 内使用的 vreg def 挂 `Artificial` 边到 `ExitSU` 模拟 live-out 延迟。
内存侧：`isGlobalMemoryObject`（call 等）成为 `BarrierChain`；普通 load/store 用
AA 按 underlying objects 分桶到 `AnalyzableFrontiers`，无法分析的对象进
`UnanalyzableFrontier`，桶过大（`dag_maps_huge_region`）或
`store_sequencing` 飞行 memop 超限则整体退化为屏障——**精度是按预算买的**。

**（3）`SUnit` 元数据。** `ScheduleDAG.h:253` 起：`NodeNum`、`NumPreds`/`NumSuccs`
（只数 Data 边）、`NumPredsLeft`/`NumSuccsLeft`（调度进度）、`TopReadyCycle`/
`BotReadyCycle`（双端就绪周期）、`Depth`/`Height`（:295-296，关键路径 DP 值，
由 `ScheduleDFSResult` 计算）、`isScheduled`。优先级函数的所有原料都在这里。

**（4）策略/执行器分离。** `MachineSchedStrategy`（`MachineScheduler.h:247`）
是纯策略接口：`initPolicy`（:254）、`shouldTrackPressure`（:263）、`initialize(DAG)`
（:276）、`pickNode(bool &IsTopNode)`（:291）、`schedNode(SU, IsTopNode)`（:298）。
引擎 `ScheduleDAGMI` 管 DAG 生命周期、队列更新与指令重写；策略只回答"下一个发谁"。
默认策略 `GenericScheduler`（:1320，注释："shrinks the unscheduled zone using
heuristics to balance the schedule"）维护 Top/Bot 两个 `SchedBoundary` 队列，
`pickNodeBidirectional` 在两个候选间比较：候选理由枚举 `CandReason`
（`GenericSchedulerBase`，:1155）按优先级排列——`Only1`、`PhysReg`、`RegExcess`、
`RegCritical`、`Stall`、`Cluster`、`Weak`、`RegMax`、`ResourceReduce`、
`ResourceDemand`、`BotHeightReduce`、`BotPathReduce`、`TopDepthReduce`、
`TopPathReduce`、`NodeOrder`。其中 `RegExcess`/`RegCritical`/`RegMax` 三个
是 pre-RA 调度的灵魂：`tryPressure`（:1305）把当前压力与
`RegClassInfo::getRegPressureSetLimit`（压力上限，MachineScheduler.cpp:1734）
比较，超限时优先从 **Bottom 队列**取指令（自下而上）以缩短活跃区间——
**这就是"ILP 与不增溢出"的折中机制的全部实现**。

**（5）post-RA 策略。** `PostGenericScheduler`（MachineScheduler.h:1404）
显式声明 `shouldTrackPressure() == false`（:1430，"PostRA scheduling does not
track pressure"）——物理寄存器已分配，压力失去意义，剩下的启发式是延迟/资源。
传统 `PostRASchedulerList` 则完全不用策略对象，是硬编码的自上而下列表调度。

**（6）机器模型。** `MCSchedModel`（`MCSchedule.h`，:297 的 `MicroOpBufferSize`
区分 0=待就绪队列 / 1=全考虑 / >1=乱序；:363 `isOutOfOrder()`）由每个
`SchedClass`（`MCSchedClassDesc` :124，含 `NumMicroOps`/`BeginGroup`/`EndGroup`
:131-133）到 `{latency, 资源占用}` 的映射组成：`MCProcResourceDesc`（:37）、
`MCWriteProcResEntry`（:69）、`MCWriteLatencyEntry`（:92）、`MCReadAdvanceEntry`
（:109）。默认值由 `MCSchedule.cpp` 兜底（`MCSchedModel::Default` :30、
`computeInstrLatency` :48、`getReciprocalThroughput` :103）。调度器经
`TargetSchedModel`（`TargetSchedule.h:31`）消费：`computeInstrLatency`（:47）、
`getIssueWidth`（:111）、`getWriteProcResBegin/End`（:146）、
`computeOperandLatency`（:185）。x86 家族每个微架构一个模型：
`llvm/lib/Target/X86/` 下 22 个 `X86Sched*.td`（含 `X86SchedSkylakeClient.td`、
`X86SchedAlderlakeP.td` 等，另有 `X86SchedPredicates.td`）+ 12 个
`X86Schedule*.td`（`X86ScheduleZnver1..4.td`、`X86ScheduleBtVer2.td` 等）。
代表条目：Skylake 的寄存器形式 64 位 `imul` = `[SKLPort1]`、latency 3
（`X86SchedSkylakeClient.td:137` 的 `SKLWriteResPair<WriteIMul64Reg, [SKLPort1], 3>`）。
**同一套模型表还被 `llvm-mca`（`llvm/tools/llvm-mca/`）直接消费**（llvm-mca.cpp:592
读 `STI->getSchedModel()`、:453 `isOutOfOrder()`）做静态吞吐模拟——模型是数据，
不是编译器内部件，这让"建模周期数"可以独立于代码生成验证。

### 2.4 管线位置——三个插入点在 `TargetPassConfig::addMachinePasses` 的位置

**插入点 ①：选择期（DAG 发射排序）。** 不在 `addMachinePasses` 里，而在
`SelectionDAGISel` 内部：DAG 选择完成后、MIR 发射前，调用 `-pre-RA-sched=`
注册的调度器（`SelectionDAGISel.cpp:218-222`）产出 MI 线性序。实现文件：
`ScheduleDAGSDNodes.cpp`（`ScheduleDAGSDNodes` 基类）+ 策略文件
`ScheduleDAGRRList.cpp`（`list-burr`/`source`/`list-hybrid`/`list-ilp`，
:70-88）、`ScheduleDAGFast.cpp`（`fast`/`linearize`，:34-38）、
`ScheduleDAGVLIW.cpp`（`vliw-td`，:38）。`createDefaultScheduler`
（`SelectionDAGISel.cpp:302`）的决策序：目标自定义 `ST.getDAGScheduler` →
`OptLevel == None` 或机器调度器接管时用 `source` → 否则按
`SchedulingPreference` 分派（RegPressure/Hybrid/VLIW/Fast/Linearize/ILP）。
选择期路线详见 [`../instruction-selection/selectiondag-route.md`](../instruction-selection/selectiondag-route.md)。

**插入点 ②：pre-RA（`addOptimizedRegAlloc` 内）。** `TargetPassConfig.cpp:1369`
`addPass(&MachineSchedulerID)`（注释 :1368 "PreRA instruction scheduling"），
位于 `PHIElimination → TwoAddressInstructionPass → RegisterCoalescer →
RenameIndependentSubregs` 之后、RA 之前。文件头注释（MachineScheduler.cpp:9-10）：
"MachineScheduler schedules machine instructions after phi elimination. It
preserves LiveIntervals so it can be invoked before register allocation."
可选更早的 SSA 变体：`-enable-ssa-misched`（`CodeGenOptions.td:338`）在
phi 消除**前**插入 `LiveIntervals → SSAMachineScheduler`
（TargetPassConfig.cpp:1349-1352）。x86 的默认策略经
`X86TargetMachine::createMachineScheduler`（X86TargetMachine.cpp:331）装配：
`ScheduleDAGMILive` + 宏融合 mutation，策略仍是 `GenericScheduler`
（`createSchedLive` 的模板默认参数，MachineScheduler.h:1485）。

**插入点 ③：post-RA（`addMachinePasses` 尾段）。** `TargetPassConfig.cpp:1060-1069`：
`getOptLevel() != CodeGenOptLevel::None` 且目标未声明
`targetSchedulesPostRAScheduling()`（`TargetMachine.h:497`，目标可自管从而退出）
时，`-misched-postra`（`CodeGenOptions.td:732`，默认 false）选
`PostMachineSchedulerID`（新框架，策略 `PostGenericScheduler`），否则
`PostRASchedulerID`（传统 `PostRASchedulerList.cpp` 自上而下列表调度器，
文件头 :9-15 明言 "top-down list scheduler, using standard algorithms"）。
位置在 `ExpandPostRAPseudos` 与 `addPreSched2` 之后、`addPreEmitPass`（:1084）
之前——即 x86 的 `ExecutionDomainFix`/`BreakFalseDeps` 在**它之后**（见 2.5）。

**插入点之外的相关 pass：** `MachinePipelinerID`（软件流水，跨块调度）在
RA 前、由 `enable_pipeliner`/`isMachinePipelinerEnabled()` 双重门控
（TargetPassConfig.cpp:998-1000）；当前仅 ARM 与 Hexagon 的 TargetMachine
重写 `isMachinePipelinerEnabled()` 返回 true（`ARMTargetMachine.cpp:344`、
`HexagonTargetMachine.cpp:267`）。

### 2.5 hazard 处理与相邻设施

- **`ScoreboardHazardRecognizer`**（`llvm/lib/CodeGen/ScoreboardHazardRecognizer.cpp`；
  头文件自述 "hazard-avoidance heuristics for scheduling, based on the scheduling
  itineraries"）：按 itinerary 的功能单元占用表做环形计分板（Scoreboard[0]=当前周期
  FU 掩码），对不满足的候选注入 stall。 itinerary 是老式 in-order 目标路线，
  现代资源型模型（§2.3 (6)）不依赖它。
- **`PostRAHazardRecognizer`**（`llvm/lib/CodeGen/PostRAHazardRecognizer.cpp`，
  文件头注释 :10-23）：不调度、只跑 hazard 识别并按需插 nop——给 "-O0 也要保证 hazard
  正确" 或 "region 边界 hazard 无法由调度器保证" 的目标用。
- **宏融合。** `MacroFusion.h:63` `createMacroFusionDAGMutation(Predicates,
  BranchOnly=false)`：目标谓词（`MacroFusionPredTy`）判定相邻对（如 x86
  `cmp+jcc`），`fuseInstructionPair` 加 `Cluster` 弱边强制相邻。
  x86 侧 `X86MacroFusion.cpp:73` `createX86MacroFusionDAGMutation()`，被
  `X86TargetMachine::createMachineScheduler`（:331-336）与
  `createPostMachineScheduler`（:338-342）**同时**挂到 pre-RA 与 post-RA
  两个调度器上——融合决策是"模型可见"而非"模式匹配可见"。
- **`ExecutionDomainFix.cpp` / `BreakFalseDeps.cpp`**（均在
  `llvm/lib/CodeGen/`）：前者借 `ReachingDefAnalysis` 统一 SSE↔AVX 执行域避免
  bypass 延迟；后者（文件头注释）针对"部分写寄存器隐式读其余部分"的假依赖，
  插 zero-idiom（如 `xor reg, reg`）消解。**x86 挂载点**：`X86PassConfig::
  addPreEmitPass()`（`X86TargetMachine.cpp:548-552`，`OptLevel != None` 守卫）
  ——即 post-RA 调度器**之后**的 pre-emit 修复段（旧英文文档称其为 pre-RA pass，
  本树核实为 addPreEmitPass，属更正点）。这类"调度后修复"是 x86 管线的常态：
  排序决策与域/依赖修复由不同 pass 分工。
- **反依赖破坏器**：`llvm/lib/CodeGen/CriticalAntiDepBreaker.cpp` 与
  `AggressiveAntiDepBreaker.cpp`（post-RA 传统调度器可选挂载）——通过**寄存器
  重命名**打破 WAR/WAW 假依赖；这是"调度器不做 RA"边界的唯一例外通道。
- **软件流水**：`MachinePipeliner.cpp` + `ModuloSchedule.cpp`——模调度（II 计算、
  kernel/prologue/epilogue 生成），是 LLVM 唯一的跨块调度，当前只对
  ARM/Hexagon 默认开启（§2.4）。对 x86-64 OoO 目标无意义。

### 2.6 调度器不做什么（边界的边界）

1. **不做寄存器分配决策**：pre-RA 调度器与 RA 之间只通过压力上限这一约束通道
   通信（§2.3 (4)）；唯一例外是 post-RA 反依赖破坏器的重命名（§2.5）。
2. **不做指令选择**：调度只重排既有 MI，不新增/改写指令语义（宏融合的 Cluster
   边只约束相邻性；`BreakFalseDeps` 插零化指令属于独立 pass，不属于调度器）。
3. **不保证代码生成正确性之外的东西**：调度器的正确性义务是"重排后程序语义不变"，
   性能从不承诺——`MachinePipeliner` 之外没有任何跨块重排，块内也以 region 屏障
   把不可分析对象隔离。
4. **寄存器压力只是输入**：压力跟踪（`RegPressureTracker`）是约束来源而非优化目标；
   post-RA 干脆不跟踪（`PostGenericScheduler::shouldTrackPressure() == false`）。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

bcc 没有调度器，且**短期内不打算有**。现状管线：`src/codegen/` 产出
`ir::Module`，经 `IRPrinter` 打成 LLVM 语法 `.ll` 文本，交给外部 `llc`——
调度全部由 `llc` 的选择期 + pre-RA + post-RA 调度器完成；`bcc` 自身的
`src/as/` 汇编层严格保持程序序（parser → encoder 1:1，`Section` 线性追加字节，
`src/as/encoder.cc` 860 行的 ModRM/SIB/REX 机制见 `include/bcc/as/encoder.hh:18`）。
未来原生后端（旧 `machine_codegen.md` §5，规划中的 `include/bcc/mi/`）的默认
发射序 = **程序序**，这与 LLVM `-O0` 行为同类（`createDefaultScheduler` 在
`OptLevel == None` 时选 source 序；`addMachinePasses` 的调度插入点全被
OptLevel 守卫跳过）——程序序发射不是"没做优化"，而是"与 LLVM -O0 同级的既定行为"。

### 3.2 设计取舍：采纳与不采纳

**采纳（时机一到就按此落地，全部源自旧英文文档 §4 的清单并在本树复核）：**

1. **依赖图作为可复用分析**（P1 的核心理由）。`ScheduleDAGInstrs::buildSchedGraph`
   的块级依赖图不只为调度服务：有了它，死指令删除、融合对相邻性检查、未来的
   调度器与 llvm-mca 式建模分析全部免费。bcc 版按 §2.3 (1)(2) 裁剪——
   Data/Anti/Output 三类寄存器边 + Order 边的保守内存策略即可，不需要
   `MayAliasMem`/`MustAliasMem` 的 AA 精度分层。
2. **策略/执行器分离**。`MachineSchedStrategy`（pickNode/schedNode）的形状是
   bcc 若真做调度器的唯一正确形状：一个引擎，策略是一个类。bcc-post-ra-scheduler.md
   §4 的 `SchedStrategy` 接口照此设计（简化：单队列，无双端）。
3. **数据驱动的机器模型两列**（M3 起生效）。`MCIDesc` 的 `latency`/`ports`
   两列（`machine_codegen.md` §5.1 :222 行注释 "machine-model columns
   (sched doc §5)"）从指令表第一天就带上——不为调度，而为 llvm-mca 式建模
   分析（§7 的建模周期评估器）与未来的 hazard 断言。`MCSchedule.cpp` 的
   "latency 默认 1" 兜底规则照抄。
4. **压力上限只在 pre-RA 才建**。若未来做 pre-RA 调度器，`GenericScheduler`
   的双向队列 + `tryPressure`/`getRegPressureSetLimit` 机制是抄写对象——
   但前置条件是 RA 已经存在（否则压力没有后果）。当前不做 pre-RA 调度器，
   此条只是"记住机制在哪"。

**不采纳（明确拒绝，写下来防止反复）：**

| 不采纳 | 理由 |
|---|---|
| `ScheduleDAGMutation` 体系（CopyConstrain/Load-StoreCluster/宏融合 mutation） | bcc 的 `cmp+jcc` 相邻性用窥孔 pass 的固定相邻检查处理（归 [`../machine-optimization/bcc-machine-peephole.md`](../machine-optimization/bcc-machine-peephole.md)）；单一 400 行调度器撑不起 mutation 插件体系 |
| `GenericScheduler` 全量 `CandReason`（16 项）与 `ResourceSegments` 预订引擎 | bcc 模型只有 4 个抽象端口，启发式收敛到 `(height, 端口占用, 程序序)` 三元组足够；完整候选比较器是数月级工程量，收益不可测 |
| `CriticalAntiDepBreaker`/`AggressiveAntiDepBreaker`（寄存器重命名反依赖破坏） | post-RA 无重命名的保守序是 bcc-post-ra-scheduler.md §7 的既定取舍 |
| `MachinePipeliner`/`ModuloSchedule`（软件流水） | 永久出界：OoO 目标为主，模调度的收益域（VLIW/in-order DSP）bcc 不覆盖 |
| itinerary（`InstrItineraryData`）路线 | x86-64 没有它；bcc 的两列模型是资源型语义的子集 |
| `MachineTraceMetrics` | 本树核实其消费者是 `EarlyIfConversion`/`MachineCombiner`（跨块转换），不在调度器关键路径上，bcc 无对应 pass |

### 3.3 流程与难点

若按 §3.2 采纳清单推进，落地顺序是：

1. **机器模型两列**（M3，随指令表）——无算法难度，难点在数据从哪来：
   起步照抄 `X86SchedSkylakeClient.td` 的代表值（如 `imul` latency 3 / port1、
   `div` 类 20+），标注来源与置信度；
2. **块级依赖图**（随 B5 机器窥孔一起或先行）——难点是 Order 边的保守策略
   （内存全串行 vs 最小正确性）、与 `MachineBasicBlock` 指令删除的增量一致性；
3. **调度器引擎**（M6 可选，Sched-M）——见 `bcc-post-ra-scheduler.md`；
4. **建模周期评估器**（llvm-mca 简化版，~200 行）——验收 §9 依赖它。

真正的难点只有一个：**收益证据链**。x86-64 OoO 核掩盖大部分排序损失，
建模周期收益 ≠ 实测收益；因此整个 Phase 的验收（`bcc-post-ra-scheduler.md` §7）
以"负结果可接受"为缺省出口，建模评估器必须先于调度器存在，否则"收益 ≥5%"的
判据无从计算。

## 4. 数据结构与 Class API 设计

本篇是框架分析文档，bcc 侧在此只给出**共享底座**的规划形态
（`include/bcc/mi/` 均为**规划**路径，M3/M5/M6 分期落地；调度引擎本体在
`bcc-post-ra-scheduler.md` §4，此处不重复）。

```cpp
// include/bcc/mi/sched_model.hh（规划，M3 随指令表落地）
namespace bcc::mi {

/// 机器模型列：MCSchedClassDesc 语义的最小子集（无资源表，两列打天下）。
/// 数据来源：X86SchedSkylakeClient.td 代表值；latency=1 为缺省
/// （对齐 TableGen 的 Latency 缺省值，llvm/include/llvm/Target/TargetSchedule.td:272）。
struct SchedModel {
  static constexpr unsigned kNumPorts = 4;     // ALU / AGU / MUL / DIV 抽象端口
  unsigned GetLatency(uint16_t opcode) const;  // 周期数；ALU/mov=1, imul=3, div>=20
  unsigned GetPorts(uint16_t opcode) const;    // 位掩码，bit i = 端口 i 占用
  unsigned GetIssueWidth() const { return 4; } // 对齐 MCSchedModel::IssueWidth 语义
};

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/dep_graph.hh（规划，B5/M6 落地；SDep/SUnit 的 bcc 子集）
namespace bcc::mi {

/// 边种类：SDep::Kind 的裁剪版。内存边不区分 alias 精度——一律 kOrder
/// （对齐 SDep::OrderKind::Barrier 的保守语义），见 bcc-post-ra-scheduler.md §3。
enum class SchedDepKind : uint8_t { kData, kAnti, kOutput, kOrder };

struct SchedDep {
  SchedUnit* succ;          // 被约束方（本边指向的后继）
  SchedDepKind kind;
  unsigned latency;         // kData 边默认 1（SDep 构造的同款缺省，ScheduleDAG.h:120-123）
  unsigned reg;             // kAnti/kOutput 的物理寄存器号
};

/// SUnit 裁剪版：SUnit（ScheduleDAG.h:253）去掉 Top/Bot 双端字段——
/// bcc 调度器只有自上而下单方向。
struct SchedUnit {
  MachineInstr* mi;
  unsigned node_num;        // 程序序号（同时是确定性平局键，见 bcc-post-ra-scheduler.md §3）
  unsigned depth;           // 关键路径 DP：最长前驱链延迟和（SUnit::Depth 对应）
  unsigned height;          // 最长后继链延迟和（SUnit::Height 对应）
  unsigned num_preds_left;  // 调度进度（SUnit::NumPredsLeft 对应）
  unsigned ready_cycle;
  bool is_scheduled;
  llvm::SmallVector<SchedDep, 4> preds;
};

/// 块级依赖图：可复用分析（死指令删除/融合检查/调度/建模分析共用）。
class SchedDepGraph {
 public:
  /// 对齐 ScheduleDAGInstrs::buildSchedGraph（ScheduleDAGInstrs.cpp:1178）：
  /// 自底向上单遍；内存边保守策略；call/侧效应指令作屏障。
  static std::unique_ptr<SchedDepGraph> Build(const MachineBasicBlock& mbb,
                                              const SchedModel& model);
  llvm::ArrayRef<SchedUnit*> Roots() const;   // 无前驱者（对齐 findRootsAndBiasEdges）
};

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/sched_strategy.hh（规划，M6；MachineSchedStrategy 的单队列简化版）
namespace bcc::mi {

/// 策略/执行器分离（MachineSchedStrategy，MachineScheduler.h:247 的子集）：
/// 引擎固定为自上而下列表调度，策略只回答"下一个发谁"。
class SchedStrategy {
 public:
  virtual ~SchedStrategy() = default;
  virtual void Initialize(const SchedDepGraph& dag) = 0;
  /// 返回 nullptr 表示 region 调度完成（对齐 pickNode 的 nullptr 终止语义）。
  virtual SchedUnit* PickNode() = 0;
  virtual void SchedNode(SchedUnit* su) = 0;
};

/// 缺省策略：三元组优先级 (height, 端口占用增量, 程序序)，
/// 平局键 = node_num（程序序）保证确定性。
class HeightOrderStrategy final : public SchedStrategy { /* ... */ };

}  // namespace bcc::mi
```

所有权与生命周期：`SchedDepGraph` 拥有全部 `SchedUnit`（region 生命周期，
栈式构造销毁，不进分析缓存）；`SchedModel` 是 `MCIDesc` 表的只读视图（静态
生命周期）；策略对象由调度器 pass 构造时注入。`bcc_mi` 库依赖 `bcc_ir`
与 `bcc_support`（`APInt` 不需要，此处无新库依赖）。

## 5. 文件变更清单（File Changes）

按采纳清单的分期（全部为**规划**；M3/M5 属 B0-B3 各 Phase 的变更清单，此处只登记
与调度相关的增量）：

| 路径 | 变更 | 内容 | 里程碑 |
|---|---|---|---|
| `include/bcc/mi/sched_model.hh`、`src/mi/sched_model.cc` | 新增（规划） | `SchedModel` 两列查询 | M3（随指令表） |
| `include/bcc/mi/mcidesc.hh`（规划，随 `machine_codegen.md` §5.1 落地） | 修改（规划） | `MCIDesc` 增加 `latency`/`ports` 两列 | M3 |
| `include/bcc/mi/dep_graph.hh`、`src/mi/dep_graph.cc` | 新增（规划） | `SchedDepGraph`/`SchedUnit`/`SchedDep` | B5 |
| `include/bcc/mi/sched_strategy.hh`、`src/mi/sched_strategy.cc` | 新增（规划） | `SchedStrategy` + `HeightOrderStrategy` | M6 |
| `src/mi/sched_engine.cc`（规划） | 新增（规划） | 列表调度主循环（`bcc-post-ra-scheduler.md` §4） | M6 |
| `tools/sched_model_check.cc`（规划） | 新增（规划） | 建模周期评估器（llvm-mca 简化版） | M6 前置 |

**不修改**：`src/as/*`（汇编层程序序 1:1 保持不动）、`src/codegen/*`、IR 层全部。

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式（本树核实过的选项）

```sh
# 选择期调度器注册表（llvm/lib/CodeGen/SelectionDAG/SelectionDAGISel.cpp:218-222）：
#   default | list-burr | source | list-hybrid | list-ilp | fast | linearize | vliw-td
llc -pre-RA-sched=source a.ll        # 强制 source 序（-O0 的缺省行为）

# pre-RA / post-RA 机器调度器（llvm/lib/CodeGen/CodeGenOptions.td:334/:732）：
llc -enable-misched a.ll             # 显式开启 pre-RA MachineScheduler（OptLevel 缺省已开）
llc -misched-postra a.ll             # post-RA 用 PostMachineScheduler 取代 PostRASchedulerList
llc -misched=converge a.ll           # -misched= 注册表：default|converge|ilpmax|ilpmin|shuffle
                                     # （llvm/lib/CodeGen/MachineScheduler.cpp:463-468）
llc -enable-ssa-misched a.ll         # phi 消除前跑 SSAMachineScheduler（CodeGenOptions.td:338）

# 观测（CodeGenOptions.td:384 等）：
llc -misched-print-dags a.ll         # 打印调度 DAG
llc -debug-only=machine-scheduler a.ll   # pre-RA 决策 trace（DEBUG_TYPE，MachineScheduler.cpp:78）

# 同一套模型表的独立消费者：
llvm-mca -mcpu=skylake-avx512 a.s    # 静态吞吐/延迟模拟（llvm/tools/llvm-mca/）
```

说明：`-sched-load-store-queues` 在当前源树**不存在**（全树 grep 无此选项），
旧素材中的此项不适用于本基线。`-misched-postra-direction`/
`-misched-prera-direction`（CodeGenOptions.td:375/:379）可指定调度方向。

### 6.2 与优化级别的关系

- `-O0`：三个插入点全部缺席——SelectionDAG 走 source 序
  （`createDefaultScheduler` 的 OptLevel 分支，SelectionDAGISel.cpp:312-315），
  `addOptimizedRegAlloc`/post-RA 块都被
  `getOptLevel() != CodeGenOptLevel::None` 守卫（TargetPassConfig.cpp:987/:1063）。
- `-O1`/`-O2`/`-O3`：pre-RA `MachineScheduler` 恒在；post-RA 缺省走传统
  `PostRASchedulerList`（`-misched-postra` 缺省 false，:732），二者只在
  x86 等目标有实际差异（策略均为 Generic 系）。
- bcc 对应：原生路径的缺省行为 = `-O0` 同级（程序序发射）；Sched-M 若落地，
  由驱动旗标（`bcc-post-ra-scheduler.md` §6 的 `-mbcc-sched=on|off`）显式控制，
  缺省 off。

## 7. 测试与验证方案（Testing & Verification）

本篇是分析文档，验证方案分两块：

**框架引用正确性（本文自身）**：所有行号/类名在 24.0.0git 源树逐条核实
（核实清单见文末"与旧英文文档的差异"）；后续 LLVM 升级时按 §2.1 表格逐行
重核，行号漂移不视为文档失效，类名/文件消失才视为失效。

**bcc 侧采纳物的验证**（详案在各阶段文档，此处给总纲）：

| 层 | 验证 | 防线 |
|---|---|---|
| `SchedModel` 两列 | 与 `llvm-mca -mcpu=skylake-avx512` 的每指令 latency/resources 输出对照抽样；代表指令（mov/add/imul/div/movss）逐条 | 金标准对齐（`llvm-mc` 差分框架的同族思路，见 `tests/unittest/as/diff_llvm_mc.sh` 的先例） |
| `SchedDepGraph` | 断言性质：无环（Order 边除外）、Data 边覆盖全部 def-use、屏障覆盖全部 call；`-O0` 差分执行全绿（只分析不改码） | gtest 单测 + 既有 643 用例回归 |
| 建模周期评估器 | 对手工构造的已知最优序 kernel，评估器必须给出"模型下更优"的排序 | 手工 oracle |
| 调度器（若 M6 启动） | 见 `bcc-post-ra-scheduler.md` §7（golden 确定性 + 差分门禁 + 建模收益 ≥5% 判据） | 差分执行 |

## 8. 可观测性设计（Observability）

**LLVM 侧（复现与分析手段）**：

- `llc -misched-print-dags`：每个 region 的调度 DAG 文本；
- `llc -debug-only=machine-scheduler`（断言构建）：pickNode 决策 trace（候选理由 =
  §2.3 (4) 的 `CandReason`）+ 资源预订表（`misched-dump-reserved-cycles`、
  `misched-dump-schedule-trace`，CodeGenOptions.td:352/:354）；post-RA 传统路径的
  DEBUG_TYPE 是 `post-RA-sched`（PostRASchedulerList.cpp:47）；
- `llvm-mca -mcpu=... -timeline`：与调度器无关的模型视角，验证模型数据本身；
- `llc -stats`：`NumNoops`/`NumStalls`/`NumFixedAnti` 等
  （PostRASchedulerList.cpp:49-51）。

**bcc 侧规划**（`bcc-post-ra-scheduler.md` §8 细化）：调度器若落地，
`--stats` 提供 `sched-NumRegions`/`sched-NumNodesMoved`/
`sched-ModelCyclesBefore`/`sched-ModelCyclesAfter` 四个统计量；
`SchedDepGraph` 提供 `--dump-dep-graph` 文本视图（每边一行：
`kind reg latency src -> dst`），供差分失败时的第一现场分析。

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| F1 `SchedModel` 两列进指令表 | M3 指令表（`machine_codegen.md` §5.1 落地） | `mcidesc.hh` 两列 + `sched_model.hh/.cc` | mov/add/imul/div 抽样与 `llvm-mca` 一致；缺省 latency=1 |
| F2 建模周期评估器 | F1 | `tools/sched_model_check.cc`（~200 行） | 手工 oracle kernel 上给出正确的模型周期差 |
| F3 `SchedDepGraph` 分析 | B0 数据模型 + B5 | `dep_graph.hh/.cc` | §7 性质断言全过；对 643 用例 corpus 只读运行零崩溃 |
| F4 `SchedStrategy` 接口 + `HeightOrderStrategy` | F2, F3 | `sched_strategy.hh/.cc` | 手工 kernel 上模型周期优于程序序（方向正确性） |
| F5 调度引擎主循环（Sched-M） | F4, `bcc-post-ra-scheduler.md` §4 | `sched_engine.cc` | 该文档 §7 验收全过（含负结果出口） |
| F6 观测接线 | F3–F5 | `--dump-dep-graph`、`--stats` | 差分失败可单文件复现 |

**完成定义**（本篇）：

1. §3.2 采纳清单的四项在对应里程碑落地或被 `bcc-post-ra-scheduler.md` §7
   的负结果条款正式关闭（二选一，都算完成）；
2. 框架引用行号在 LLVM 升级时重核一次（§7 第一行）；
3. "调度是最后才值得做的后端组件"这一裁决在任何后续改写中不得被弱化——
   本目录 README 与旧英文 `instruction_scheduler.md` 引言一致。

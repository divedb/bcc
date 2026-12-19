# 指令调度（B2：Instruction Scheduling）

> 决定"机器指令按什么顺序发射"的阶段。本目录的立论从旧英文
> `instruction_scheduler.md` 引言的裁决开始，并在核实 LLVM 24.0.0git 源树后维持：
> **对 bcc 的单目标 x86-64 后端，调度是最后才值得做的后端组件。** 理由有三：
> （1）收益期望最小——x86-64 乱序核在运行时自行重排，静态调度的残余收益集中在
> 少数指令边界行为上；LLVM 自己在 `-O0` 时把三个调度器全部跳过
> （插入点守卫与 `createDefaultScheduler` 的 OptLevel 分支均已核实）。
> （2）依赖最重——调度器的启发式依赖机器模型（latency/ports 表）与实测收益证据，
> 两者都排在 RA、窥孔、MC 层之后才存在。（3）机会成本——M4/M5 的 RA 与
> M3 的指令表是可测收益（差分执行、对象尺寸），调度不是。
> 因此本 Phase 定为 **P3**，Sched-M 是推迟相（M6 可选项）：
> **本文档体系不为调度赶工。** 若 M6 到来而建模收益不达标，按既定的负结果条款
> 默认禁用并记录数字收官——条款全文见 `bcc-post-ra-scheduler.md` §7。
>
> | 项 | 内容 |
> |---|---|
> | 优先级 | P3（M6 可选项；本 Phase 唯一 P1 项是框架分析文档——分析先行，工程后置） |
> | LLVM 参照 | `llvm/lib/CodeGen/TargetPassConfig.cpp`（三个插入点）、`llvm/lib/CodeGen/MachineScheduler.cpp`（pre-RA 主调度器）、`llvm/lib/CodeGen/PostRASchedulerList.cpp`（post-RA 列表调度器）、`llvm/lib/CodeGen/ScheduleDAGInstrs.cpp`（依赖图）、`llvm/include/llvm/MC/MCSchedule.h`（机器模型） |
> | 主题文档 | `llvm-scheduling-framework.md`（P1）、`bcc-post-ra-scheduler.md`（P3） |
> | 前置 | `../machine-ir/`（B0：`MachineInstr`/`MachineBasicBlock` 数据模型）、`../register-allocation/`（B3：Sched-M 的输入是已分配的 MI） |
> | 后继 | `../machine-optimization/`（B5：post-sched 修复与窥孔的相邻性职责）、`../mc-layer/`（B6：发射对输入序无假设） |
> | 实现状态 | 未实现（设计稿；bcc 当前把调度全部委托给外部 `llc`，缺省行为 = 程序序发射，等价 `llc -O0`） |

---

## 1. 阶段定位与设计目标

### 1.1 三个插入点（核实自 `TargetPassConfig.cpp`）

LLVM 在后端管线的三个位置调度，各自回答不同的问题：

| 插入点 | 位置 | 输入 → 输出 | 核心约束 | bcc 状态 |
|---|---|---|---|---|
| ① 选择期 | `SelectionDAGISel` 内（`-pre-RA-sched=` 注册表，`SelectionDAGISel.cpp:218`；实现 `SelectionDAG/ScheduleDAGSDNodes.cpp` + `ScheduleDAGRRList.cpp`） | SelectionDAG → MIR 线性序 | DAG 形状、折叠对相邻 | 不适用（bcc 走 `../instruction-selection/selectiondag-route.md` 的分级选择器；`-O0` 行为 = source 序发射，bcc 原生路径缺省即同类） |
| ② pre-RA | `addOptimizedRegAlloc` 内（`TargetPassConfig.cpp:1369`，phi 消除后、RA 前；`MachineScheduler.cpp`） | SSA MIR → 重排后 SSA MIR | ILP 与寄存器压力上限的平衡（`GenericScheduler` 双向队列 + `tryPressure`） | 不做（压力权衡要求 RA 未发生才有后果；放弃整建制压力跟踪） |
| ③ post-RA | `addMachinePasses` 尾段（`TargetPassConfig.cpp:1060-1069`；`PostRASchedulerList.cpp` 或 `-misched-postra` 的 `PostMachineScheduler`） | 已分配 MIR（`NoVRegs`）→ 重排后 MI 序列 | 真实延迟、物理寄存器 hazard | M6 可选（Sched-M，本目录 P3 设计稿） |

目标可用 `targetSchedulesPostRAScheduling()`（`TargetMachine.h:497`）把插入点③
整体接管或退出；`-O0` 时三个插入点全部缺席（守卫核实于 :987/:1063 与
`createDefaultScheduler` 的 OptLevel 分支）。

### 1.2 输入输出与 M6 可选映射

Sched-M（插入点③的 bcc 版）的输入输出契约：

- **输入**：单个 `MachineBasicBlock`，已完成寄存器分配（RA-2/RA-3 输出，
  全物理寄存器）、窥孔已跑（`cmp+jcc` 相邻性先固化）；`MCIDesc` 的
  `latency`/`ports` 两列（M3 指令表）可用。
- **输出**：同块指令序列的**置换**（call/侧效应相对序不变；语义由差分执行门禁）。
- **M6 映射**：M6 = 机器窥孔 + **可选** post-RA 调度（路线图原文
  "Machine peephole + optional scheduling"）；Sched-M 缺省 off，仅在建模周期
  收益达标（≥3 个 kernel ≥5%）时启用，否则默认禁用并记录负结果——这是路线图
  明言"负结果可接受"的唯一 Phase。

### 1.3 本 Phase 的实际目标

1. 把 LLVM 调度框架的**可复用思想**登记在案（依赖图作为分析、策略/执行器分离、
   机器模型两列数据）——这是 P1 文档的职责，即使调度永不落地也已回本：
   依赖图直接服务于 B5 的死指令删除与融合检查；
2. 给 Sched-M 留一份忠实且可执行的 400 行设计稿（P3 文档），M6 若启动不重新发明；
3. 把"不做什么"写死（pre-RA 压力整建制、反依赖重命名、软件流水、宏融合
   mutation 体系），防止后续反复。

## 2. 核心算法总览

### 2.1 LLVM 调度框架（`llvm-scheduling-framework.md`，P1）

LLVM 三插入点共用一套骨架：`SUnit`/`SDep` 依赖图（Data/Anti/Output/Order 四种
Kind，内存与簇是 Order 边的 OrderKind 细分——核实 `ScheduleDAG.h:58-81`），
由 `ScheduleDAGInstrs::buildSchedGraph`（`ScheduleDAGInstrs.cpp:1178`）自底向上
单遍构建；列表调度引擎（`ScheduleDAGMI`）与策略对象（`MachineSchedStrategy::
pickNode`/`schedNode`）分离——pre-RA 缺省策略 `GenericScheduler` 用双向队列 +
压力上限（`getRegPressureSetLimit`）折中 ILP 与溢出，post-RA 策略
`PostGenericScheduler` 显式不跟踪压力；机器模型是数据驱动的 `MCSchedModel`
（每指令 `SchedClass → {latency, 资源占用}`，x86 每微架构一份 .td，22 个
`X86Sched*.td`），同一份表被 `llvm-mca` 直接消费做独立模拟。该文档同时给出
bcc 的采纳/不采纳清单与调度器的"不做什么"边界。

### 2.2 bcc post-RA 调度器（`bcc-post-ra-scheduler.md`，P3）

Sched-M：约 400 行的自上而下块级列表调度器，形态对齐 LLVM 的
`PostRASchedulerList`（`SchedulePostRATDList`）但裁剪——无 hazard 计分板
（x86-64 OoO 核不需要）、无反依赖重命名（同寄存器对一律保守有序）、无 alias
分析（内存边一律保守串行）。优先级三元组 `(height, 端口占用, 程序序)`，
平局键 = 程序序保证确定性；机器模型用 `MCIDesc` 的 latency/port 两列做在序
等效 throughput 估算。验收以负结果条款收口：golden 确定性 + 全 corpus 差分
执行 + ≥3 个 kernel 建模周期收益 ≥5%，否则默认禁用并把数字记录在案。

## 3. 本目录文档索引

| 文档 | 类型 | 优先级 | 内容 |
|---|---|---|---|
| [`llvm-scheduling-framework.md`](llvm-scheduling-framework.md) | 主题文档（LLVM 实现分析 + 采纳清单） | P1 | 三插入点、依赖图、策略/执行器分离、`MCSchedModel` 机器模型、hazard 与相邻设施、命令行选项、bcc 采纳/不采纳清单 |
| [`bcc-post-ra-scheduler.md`](bcc-post-ra-scheduler.md) | 主题文档（bcc 设计稿） | P3 | Sched-M 完整设计：依赖图简化版、策略接口与主循环、`MCIDesc` 两列喂给调度器、验收判据与负结果条款、风险清单 |

背景素材（旧英文文档，名字仅作对照、不链）：`instruction_scheduler.md`
（本目录全部结论的源头，其开篇裁决已保留并在此强化）、`machine_codegen.md`
（§5 的 `MCIDesc` 两列即 Sched-M 的机器模型输入）。

## 4. 前置与后继

**前置**：

- [`../machine-ir/`](../machine-ir/)（B0）——`MachineInstr`/`MachineBasicBlock`/`MCIDesc`
  数据模型（[`machine-ir-data-model.md`](../machine-ir/machine-ir-data-model.md)）；
  机器模型两列（`latency`/`ports`）随 M3 指令表落地；
- [`../register-allocation/`](../register-allocation/)（B3）——Sched-M 的输入是
  已完成分配的 MI；pre-RA 调度器（LLVM 的旗舰）被放弃的核心理由就是避免与 RA
  的压力耦合。

**后继**：

- [`../machine-optimization/`](../machine-optimization/)（B5/M6）——调度器以窥孔
  输出为输入（`cmp+jcc` 相邻性先固化），post-sched 的域修复/假依赖消除类 pass
  在 LLVM 侧位于 `addPreEmitPass`（x86：`ExecutionDomainFix`/`BreakFalseDeps`），
  bcc 对应职责归该目录；
- [`../mc-layer/`](../mc-layer/)（B6）——发射与汇编对输入指令序无假设；
  Sched-M 的输出直接进入该层。

横向对照：寄存器压力与 RA 的边界见
[`../register-allocation/liveness-and-coalescing.md`](../register-allocation/liveness-and-coalescing.md)
与 [`../register-allocation/llvm-regalloc-allocators.md`](../register-allocation/llvm-regalloc-allocators.md)；
选择期调度与 DAG 发射的宿主见
[`../instruction-selection/selectiondag-route.md`](../instruction-selection/selectiondag-route.md)。

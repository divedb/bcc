# bcc post-RA 调度器（Sched-M：bcc Post-RA Scheduler）

> bcc 唯一规划过的调度器：M6 的**可选项** Sched-M——约 400 行的自上而下块级
> 列表调度器，输入是已完成寄存器分配的 `MachineFunction`（物理寄存器世界），
> 输出是重排后的 MI 序列。本文是旧英文 `instruction_scheduler.md` §5–§7 既定
> 设计的翻译与深化（不改语义），并按路线图约定加上**负结果出口**：若建模周期
> 收益无法达标，本 Phase 以"默认禁用 + 记录负结果"收官，这被视为合格交付而非失败。
> 本篇优先级 P3——依赖 [`llvm-scheduling-framework.md`](llvm-scheduling-framework.md)（P1）给出的框架分析。

> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（bcc 设计稿，M6 可选 Phase） |
> | LLVM 参照 | `llvm/lib/CodeGen/PostRASchedulerList.cpp`（自上而下列表调度器，`SchedulePostRATDList` :86）、`llvm/lib/CodeGen/ScheduleDAGInstrs.cpp`（`buildSchedGraph` :1178）、`llvm/include/llvm/CodeGen/ScheduleDAG.h`（`SDep` :55、`SUnit` :253）、`llvm/include/llvm/Target/TargetSchedule.td`（TableGen latency 缺省值 :272）、`llvm/lib/CodeGen/CriticalAntiDepBreaker.cpp`（bcc 明确不做的反依赖重命名） |
> | 依赖 | `llvm-scheduling-framework.md`（框架分析）、`../machine-ir/machine-ir-data-model.md`（`MachineInstr`/`MCIDesc`）、`../register-allocation/bcc-regalloc-design.md`（输入是 RA-2/RA-3 的输出）、`../overview/implementation-roadmap.md`（M6 可选项与负结果条款） |
> | 被依赖 | 无（叶子设计稿；`../machine-optimization/post-ra-machine-passes.md` 的窥孔在调度器之后仍须正确） |
> | 优先级 | P3 |
> | 实现状态 | 未实现（设计稿；默认禁用，仅在建模收益达标时启用） |

---

## 1. 阶段原理（Phase Overview）

**为什么是 post-RA 而不是 pre-RA。** LLVM 的旗舰调度器是 pre-RA 的
`MachineScheduler`（见 [`llvm-scheduling-framework.md`](llvm-scheduling-framework.md) §2.4 插入点②），因为它要在
寄存器压力还没固化的世界里平衡 ILP 与溢出——但前提是 RA 尚未发生、压力有后果。
bcc 的路线相反：RA（M4/M5）先行，调度器（若做）排在 RA 之后。这样选有三个理由：

1. **输入精确**。post-RA 世界里所有 def-use 都落在具体物理寄存器上，依赖图的
   Data 边没有"vreg 活跃性"这种需要 `LiveIntervals` 支撑的模糊地带
   （pre-RA 调度器要保留 LiveIntervals——MachineScheduler.cpp:9-10 的文件头注释
   明言 "preserves LiveIntervals so it can be invoked before register allocation"；
   bcc 跳过这整套机制）。
2. **与 RA 解耦**。pre-RA 调度会改变活跃区间形状，从而改变 RA 的溢出决策——
   LLVM 为此付出了整套压力跟踪（`ScheduleDAGMILive` + `RegPressureTracker`）。
   bcc 把调度放在 RA 之后，"ILP 换 RA 可预测性"（旧英文文档 §7 的原话取舍）。
3. **简化方向**。LLVM 自己的 post-RA 传统调度器
   （`PostRASchedulerList.cpp`，文件头 :9-15）就是最简单的形态：自上而下、
   优先队列、`NoVRegs` 前置条件（pass 声明的
   `MachineFunctionProperties().setNoVRegs()`）——Sched-M 与它同形，只取其骨架。

**形态定案**（吸收旧英文文档 §5）：Sched-M = 单基本块、自上而下、优先队列的
列表调度器；顶层主循环 + 依赖图构建 + 策略函数合计约 400 行；确定性平局序 =
程序序（可复现性是测试需求，不是事后补丁）。

**预期收益要诚实**（旧英文文档 §5 原文精神）：x86-64 乱序核掩盖大部分排序损失，
效果预期是小的；诚实的成功指标是**指令边界行为**——把比较+跳转分组相邻、
把长延迟操作（除法、load）尽早铺开——在微基准上度量，不做 spec 级别的宣称。

## 2. LLVM 实现分析（LLVM Implementation）

本篇聚焦 post-RA 插入点的 LLVM 实现，框架全景见
[`llvm-scheduling-framework.md`](llvm-scheduling-framework.md) §2，不重复。

### 2.1 关键文件与类

| 组件 | 文件 | 关键点（行号已核实） |
|---|---|---|
| 传统 post-RA 调度器 | `llvm/lib/CodeGen/PostRASchedulerList.cpp`（700 行） | `SchedulePostRATDList`（:86）：`LatencyPriorityQueue AvailableQueue`、`PendingQueue`、`ScheduleHazardRecognizer *HazardRec`、`AntiDepBreaker *AntiDepBreak`、`AliasAnalysis *AA`；主循环 `ListScheduleTopDown` |
| pass 与前置条件 | 同上 | `PostRASchedulerLegacy`：`getRequiredProperties().setNoVRegs()`；INITIALIZE_PASS 描述 "Post RA top-down list latency scheduler" |
| 新框架 post-RA | `llvm/lib/CodeGen/MachineScheduler.cpp`（`PostMachineSchedulerImpl` :297）、`MachineScheduler.h`（`PostGenericScheduler` :1404） | 策略 `PostGenericScheduler::shouldTrackPressure() == false`（:1430，"PostRA scheduling does not track pressure"）；`createSchedPostRA<Strategy=PostGenericScheduler>`（MachineScheduler.h:1499） |
| 插入点 | `llvm/lib/CodeGen/TargetPassConfig.cpp:1060-1069` | `-misched-postra`（`CodeGenOptions.td:732`，缺省 false）在 `PostMachineScheduler` 与 `PostRASchedulerList` 之间二选一；目标可用 `targetSchedulesPostRAScheduling()`（`TargetMachine.h:497`）整体退出 |
| 依赖图 | `ScheduleDAGInstrs.cpp:1178`（`buildSchedGraph`）+ `ScheduleDAG.h:55`（`SDep`） | post-RA 世界里 Anti/Output 边成为真实 hazard（物理寄存器），内存边走 OrderKind |
| 反依赖破坏 | `llvm/lib/CodeGen/CriticalAntiDepBreaker.cpp`、`AggressiveAntiDepBreaker.cpp` | 通过寄存器重命名打破 WAR/WAW——**bcc 明确不做**，见 §7 风险一 |

### 2.2 执行流程（`SchedulePostRATDList`，Sched-M 的直接参照）

```
runOnMachineFunction:
  遍历 MBB（bottom-up region 顺序；文件头注释指出这使 region 起点的
  hazard 无法由调度器保证——PostRAHazardRecognizer.cpp 的存在动机之一）
  对每个 scheduling region:
    1. buildSchedGraph：每 MI 一个 SUnit；post-RA 世界里
       物理寄存器 def→use 是 Data 边、use→def/def→def 是 Anti/Output 边
       （SDep::Kind，ScheduleDAG.h:58-63）；内存依赖是 Order 边
       （MayAliasMem/MustAliasMem，:76-77），call 等是 Barrier
    2. 可选 AntiDepBreaker 预处理：重命名打破假依赖（bcc 不做）
    3. ListScheduleTopDown：
       while (可用队列非空) {
         取最高优先级候选；HazardRec->CheckHazard（可选 stall）；
         emit(SU)；更新后继就绪周期（PendingQueue 接住未就绪者）
       }
    4. EmitSchedule：按 Sequence 重写 MI；需要时插 nop（emitNoop）
```

与 Sched-M 的差异一览：LLVM 有 hazard 识别与 nop 插入（bcc 不做——x86-64
OoO 核让精确 hazard 跟踪不必要，见旧英文文档 §3 对照表）；LLVM 有
AntiDepBreaker（bcc 不做，用保守序替代）；LLVM 的优先级键是 latency 驱动的
`LatencyPriorityQueue`（bcc 用 `(height, 端口, 程序序)` 三元组，见 §3.2）。

补充两个 Sched-M 借鉴但不照搬的机制：

- **region 与 `ExitSU`**：`SchedulePostRATDList` 把基本块切成 scheduling region
  （不可分析事件为界），region 尾部的虚拟 `ExitSU` 节点承接 live-out 延迟边
  （`ScheduleDAGInstrs.cpp` 的 `buildDeps` 对无 region 内使用的 def 挂
  `Artificial` 边到 `ExitSU`）。bcc 单块调度不设 ExitSU——块尾 live-out 在
  post-RA 世界就是物理寄存器的跨块活性，由 `kData` 边自然覆盖到块尾使用处；
  无块内使用者的 def 由"与屏障串行"兜底。
- **region 顺序的坑**：`PostRAHazardRecognizer.cpp` 文件头注释（:10-23）指出传统
  post-RA 调度器按 bottom-up 顺序访问同块内的多个 region，导致 region 起点的
  hazard 无法由调度器保证——这是它存在的动机之一。bcc 每块只调度一次、无
  region 切分，天然没有这个坑；代价是超长块只能整块放弃（§4.2 防御阈值）。

### 2.3 算法与数据结构要点

- **优先队列 + 待命队列双结构**：`AvailableQueue`（操作数已发出但结果未就绪的
  指令也区分处理——`PendingQueue` 存"已发射未就绪"，结果就绪后再转正）。
  bcc 版合并为单就绪队列 + 逐周期推进（§4.3），因为 bcc 没有 hazard 计分板，
  "发射"与"就绪"合一即可。
- **`SUnit` 关键字段**（ScheduleDAG.h:253-296）：`Depth`/`Height`（关键路径 DP）、
  `NumPredsLeft`/`NumSuccsLeft`（进度）、`TopReadyCycle`（就绪周期）、
  `NodeNum`（程序序号）。Sched-M 的 `SchedNode` 取其中一半：`height`、
  `num_preds_left`、`ready_cycle`、`node_num`（见
  [`llvm-scheduling-framework.md`](llvm-scheduling-framework.md) §4 的字段注释）。
- **确定性**：LLVM 要求调度器可复现（golden MIR 测试是 LLVM 自己的常规防线）；
  bcc 用程序序平局键从结构上保证——同一输入永远产出同一指令序。

### 2.4 管线位置

post-RA 调度器在 LLVM 管线中的精确位置（`addMachinePasses` 尾段，
TargetPassConfig.cpp:1060-1069）：`ExpandPostRAPseudos` → `addPreSched2`
→（x86：`X86ExpandPseudo`）→ **post-RA 调度器** → GC → 块放置 →
`addPreEmitPass`（x86 在这里跑 `ExecutionDomainFix`/`BreakFalseDeps`，
X86TargetMachine.cpp:548-552——即调度器之后的域/假依赖修复）。bcc 对应位置：
RA（含重写）之后、机器窥孔族之后、MC 层发射之前；与窥孔 pass 的先后在 §7
风险三讨论。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

bcc 无调度器。现状链路：`src/codegen/` → `IRPrinter` → `.ll` 文本 → 外部
`llc`（调度全部委托）→ 汇编文本 → `bcc` 的 `src/as/`（严格程序序，1:1 解析
编码）。原生路径（规划 `include/bcc/mi/`）缺省发射序 = 程序序，等价
`llc -O0` 的行为。Sched-M 是 M6 的可选件：路线图
（[`../overview/implementation-roadmap.md`](../overview/implementation-roadmap.md)）M6 节原文——"Optional Sched-M
(off by default; ships only on measured modeled-cycles win — the doc's
negative-result clause stands)"，且验收要求 "scheduler decision documented
with numbers either way"。

### 3.2 设计取舍

| 决策点 | 选择 | 对齐/放弃的 LLVM 机制 | 理由 |
|---|---|---|---|
| 位置 | post-RA（RA-2/RA-3 之后） | 放弃 pre-RA `MachineScheduler` 的压力跟踪整建制 | §1 三理由；依赖最小化 |
| 方向 | 自上而下单方向 | 对齐 `SchedulePostRATDList`；放弃 `GenericScheduler` 双向队列 | 单队列 400 行可控；双向队列的价值一半在压力权衡，post-RA 不存在 |
| 优先级 | `(height, 端口占用增量, node_num)` | 取 `CandReason` 的 `BotHeightReduce`/`ResourceReduce` 子集 | 模型只有 4 端口；完整候选比较器收益不可测 |
| 内存边 | 全部保守串行（无 AA） | 放弃 `MayAliasMem`/`MustAliasMem` 精度 | bcc 只有"alloca vs global vs unknown"三档对象知识；粗边价 = 错失 ILP，换正确性与规模（旧英文文档 §7 原话取舍） |
| 反依赖 | 同寄存器对一律有序（kAnti/kOutput 保留） | 放弃 `CriticalAntiDepBreaker` 重命名 | 无重命名的保守序是正确性的必要条件（§7 风险一） |
| hazard | 不跟踪 | 放弃 `ScoreboardHazardRecognizer` | x86-64 OoO 核；作为 scope 决策写死 |
| 跨块 | 永不 | 放弃 region 合并/`MachinePipeliner` | 块级是正确性最便宜的边界 |
| 确定性 | 程序序平局键 | 对齐 LLVM 的可复现义务 | golden 测试的结构性保证 |

**等效 throughput 估算**（机器模型如何喂调度器）：`MCIDesc` 的两列
`latency`（周期数）与 `ports`（4 位掩码：ALU/AGU/MUL/DIV）由 M3 指令表提供
（`machine_codegen.md` §5.1 :222 行注释即为本篇预留）。调度器不模拟乱序窗口，
只做**在序等效估算**：维持每端口的下一空闲周期数组 `port_free[4]`，发射指令时
`start = max(ready_cycle, min over set bits(port_free))`，然后把占用段写回
`port_free`。高度 `height` 用同款 latency 自底向上累加（叶子 = 0）。
`ports` 缺省全 ALU 位、`latency` 缺省 1（对齐 TableGen 的 Latency 缺省值，
`llvm/include/llvm/Target/TargetSchedule.td:272` 的 `int Latency = 1`），
指令表未标注的指令不阻塞调度决策。

**与 LLVM 逐项对照**（翻译旧英文文档 §3 的对照表并按本树核实更新）：

| 方面 | LLVM post-RA | bcc Sched-M |
|---|---|---|
| 形态 | 传统：`SchedulePostRATDList` 自上而下 + `HazardRec` + 可选 `AntiDepBreak`；新框架：`PostMachineScheduler` + `PostGenericScheduler`（不跟踪压力） | 单一自上而下引擎 + 单策略，无 hazard、无重命名 |
| 依赖模型 | `SUnit`/`SDep`：Data/Anti/Output/Order 四 Kind；内存走 `MayAliasMem`/`MustAliasMem` 分级并消耗 AA | 同四 Kind 子集；内存一律保守 `kOrder`（放弃 AA 精度） |
| 机器模型 | `MCSchedModel` 每 µarch 资源表（`MCWriteProcResEntry` 等），与 `llvm-mca` 共享 | `MCIDesc` 两列（latency/ports，4 抽象端口），自建 ~200 行评估器 |
| hazard | `ScoreboardHazardRecognizer`（itinerary 系）/ 资源预订（`ResourceSegments`） | 不跟踪——作为 scope 决策写死（x86-64 OoO 核） |
| 跨块 | `MachinePipeliner`（当前仅 ARM/Hexagon 默认开） | 永不（永久出界） |
| 确定性 | 调度器要求可复现（golden MIR 是 LLVM 常规防线） | 程序序平局键，结构性保证 |

### 3.3 流程与难点

```
对每个 MBB:
  1. BuildDepGraph（§4.2）：自底向上单遍；物理寄存器 def-use 精确连边；
     内存一律保守序；call/侧效应作屏障（Order 边到全部已见未决者）
  2. ComputeHeights：按拓扑序累加 latency 得 height；roots = 无前驱者
  3. ListSchedule（§4.3 主循环）：就绪集合按优先级三元组取一；
     更新后继 num_preds_left/ready_cycle；平局键 = node_num
  4. 重写 MBB 指令序列（稳定拼接 debug-free MI；无 phi/无 label 内移）
```

难点三条：**（a）保守序的代价可测**——内存全串行在 store 密集 kernel 上可能
零收益甚至负优化，建模评估器（§7）必须在启用前给出分 kernel 数据；
**（b）与窥孔的顺序**——`cmp+jcc` 相邻性若由窥孔负责，调度器必须保住其输出
（用 Order 边把 fuse 对钉住，或调度器之后不再改动相邻性——采用后者：
窥孔在 M6 内先跑，调度器以窥孔输出为输入，[`../machine-optimization/bcc-machine-peephole.md`](../machine-optimization/bcc-machine-peephole.md) 的相邻检查在调度后仍会复验）；
**（c）防御性退化**——任何 region 异常（无法识别的指令、超长块）直接返回原序，
调度器永不阻塞代码生成。

## 4. 数据结构与 Class API 设计

全部为**规划**代码，路径 `include/bcc/mi/`。依赖图数据结构
（`SchedDepGraph`/`SchedUnit`/`SchedDep`）的完整定义见
[`llvm-scheduling-framework.md`](llvm-scheduling-framework.md) §4，此处不重复；本篇给出调度器特有的部分。

```cpp
// include/bcc/mi/post_ra_scheduler.hh（规划，M6）
#pragma once
#include <array>
#include "bcc/mi/dep_graph.hh"
#include "bcc/mi/sched_model.hh"

namespace bcc::mi {

/// 策略接口：单方向简化版（完整版动机见 MachineSchedStrategy，
/// llvm/include/llvm/CodeGen/MachineScheduler.h:247；bcc 只需自上而下）。
class SchedStrategy {
 public:
  virtual ~SchedStrategy() = default;
  virtual void Initialize(const SchedDepGraph& dag) = 0;
  /// 返回 nullptr = 就绪集合空，调度结束。
  virtual SchedUnit* PickNode() = 0;
  virtual void SchedNode(SchedUnit* su) = 0;
};

/// 缺省策略：优先级三元组 (height 降序, 端口占用增量升序, node_num 升序)。
/// 平局键 node_num = 程序序 —— 确定性是结构性保证。
class HeightOrderStrategy final : public SchedStrategy {
 public:
  explicit HeightOrderStrategy(const SchedModel& model) : model_(model) {}
  void Initialize(const SchedDepGraph& dag) override;
  SchedUnit* PickNode() override;
  void SchedNode(SchedUnit* su) override;

 private:
  struct Key {
    unsigned height;          // 大者优先：关键路径先行（长延迟链早铺开）
    unsigned port_increment;  // 小者优先：优先不加剧端口拥塞
    unsigned node_num;        // 最终平局键：程序序，保证可复现
  };
  Key KeyOf(const SchedUnit& su) const;
  const SchedModel& model_;
  std::vector<SchedUnit*> ready_;   // 就绪集合（规模 = 块内指令数，线性扫描足够）
};

/// Sched-M 主入口：块内自上而下列表调度，返回重排后的 MI 序列。
/// 任何异常（未知指令/超长块）返回空向量 = 保持原序（防御性退化）。
/// 目标规模 ~400 行（含依赖图构建与策略）。
class PostRAScheduler {
 public:
  PostRAScheduler(const SchedModel& model,
                  std::unique_ptr<SchedStrategy> strategy);
  /// 就地重排 mbb；返回 false = 本块放弃调度（保持原序）。
  bool RunOnBlock(MachineBasicBlock& mbb);

  // -- 观测（§8）--
  unsigned num_regions = 0;
  unsigned num_nodes_moved = 0;
  uint64_t model_cycles_before = 0;
  uint64_t model_cycles_after = 0;

 private:
  bool BuildDepGraph(const MachineBasicBlock& mbb, SchedDepGraph& out);
  void ComputeHeights(SchedDepGraph& dag);
  std::vector<MachineInstr*> ListSchedule(SchedDepGraph& dag);
};

}  // namespace bcc::mi
```

### 4.1 依赖图构建规则（bcc 简化版，逐条）

对块内指令自底向上扫描，维护三张状态表（对齐 `ScheduleDAGDependencyBuilder::
buildDeps` 的自底向上骨架，ScheduleDAGInstrs.cpp:940，但只有寄存器 + 单一内存串）：

| 当前指令对象 | 连边 | SDep 对应 |
|---|---|---|
| 定义物理寄存器 R | → 上一个定义 R 的指令：`kOutput`；→ 每个"上次定义之后仍读 R"的指令：`kAnti` | `SDep::Output`/`SDep::Anti` |
| 读取物理寄存器 R | → 上一个定义 R 的指令：`kData`（边 latency = **定义方（前驱）指令**的 `SchedModel::GetLatency`，对齐 LLVM "边 latency 取前驱延迟"的语义） | `SDep::Data` |
| 写/读内存的指令 | → 上一个内存访问指令（不区分读写、不做 alias 判定）：`kOrder` | 保守化的 Order 边（放弃 `MayAliasMem`/`MustAliasMem` 分级） |
| call / 未知副效应 | 与全部已见内存访问 + 跨调用 clobber 寄存器连 `kOrder`，并成为新串起点 | `SDep::OrderKind::Barrier` 的保守语义 |

### 4.2 高度计算与主循环伪代码

```
ComputeHeights(dag):                        # 拓扑序（kOrder 除外：屏障按序即可）
  for su in dag (自后向前):                 # height = 到块尾的最长延迟链
    su.height = 0
    for dep in su.preds:
      su.height = max(su.height, dep.src.height + dep.latency)

ListSchedule(dag):                          # ~30 行主循环 + 策略 ~60 行
  ready = dag.Roots()                       # num_preds_left == 0
  port_free = [0,0,0,0]                     # 4 抽象端口的下一空闲周期
  cycle = 0; seq = []
  while seq.size() < dag.size():
    if ready.empty(): ++cycle; continue     # 空泡：等待 ready_cycle 推进
    best = argmax(ready, key = KeyOf)       # (height↓, port_incr↑, node_num↑)
                                            # 平局必落在 node_num：确定性
    start = max(cycle, best 的端口最早空闲周期)
    seq.append(best)                        # 发射：写回 port_free 占用段
    cycle = start + 1
    for e in best.succs:                    # 释放后继
        e.succ.ready_cycle = max(e.succ.ready_cycle, start + e.latency)
        if --e.succ.num_preds_left == 0: ready.push(e.succ)
  return seq                                # 长度必等于原块指令数（断言）
```

正确性不变量（§7 断言测试的对象）：重写后序列是原序列的置换；每个后继的
`ready_cycle ≥ 前驱 start + latency`；无环（屏障串除外）；call/侧效应指令
的相对顺序不变。

### 4.3 工作示例（一长一短两条链的块）

假设：单发射（每周期至多发一条）、每指令端口占用 1 周期、`kData` 边 latency =
前驱指令 latency、`kOrder` 边 latency = 1。示例块（`MCIDesc` 两列标注在右）：

```
序号  指令                latency / ports
 0    mov eax, [rdi]      5 / AGU      # load
 1    imul edx, ecx       3 / MUL
 2    add eax, edx        1 / ALU      # def eax（重定义）
 3    mov [rsi], eax      1 / AGU      # store（依赖 2 的 eax）
 4    add ebx, esi        1 / ALU      # 独立链
```

依赖边（自底向上扫描得出）：

```
 1→2  kData(edx, 3)      2→3  kData(eax, 1)
 0→2  kOutput(eax, 5)    0→3  kOrder(内存串, 1)
 3    内存串头（store）；4 无前驱（ecx/esi 块内无定义，视为已就绪）
```

高度（自底向上累加）：`4:0`、`3:1`、`2:2`、`1:5`、`0:7`（取 `0→2` 路径）。
就绪初始集 `{0, 1, 4}`。

调度 trace（键 `(height↓, 端口↑, node_num↑)`）：

```
cycle 0: pick 0 (h=7)   AGU 占用至 1
cycle 1: pick 1 (h=5)   MUL 占用至 2；2 的 ready_cycle = 1 + 3 = 4
cycle 2: pick 4 (h=0)   填洞：独立链滑入 imul 的等待窗口
cycle 3: 就绪集空（2 要到 cycle 4 才就绪）→ 空泡，cycle 推进
cycle 4: pick 2 (h=2)
cycle 5: pick 3 (h=1)   （store 同时受内存串与 AGU 约束，均已满足）
```

新序 `0, 1, 4, 2, 3`，最后一条发射于周期 5（完成于 6）。程序序对照：
`2` 须等 `0+1` 两链（最早 4）、`3@5`、`4` 被压到 `@6`（完成于 7）——
同一模型下 7 周期 vs 6 周期。该例同时演示三条机制：长链先行（`0`/`1` 靠 height
提前）、独立链填洞（`4`）、保守内存序不越界（`3` 在 `2` 之后）。
建模评估器对每个 kernel 输出同样的两个总数（§8 的 `Before/After`），
本例正是 S1 用例的期待形态。

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 里程碑 |
|---|---|---|---|
| `include/bcc/mi/post_ra_scheduler.hh`、`src/mi/post_ra_scheduler.cc` | 新增（规划） | `PostRAScheduler` + `SchedStrategy` + `HeightOrderStrategy`（合计 ~400 行） | M6 |
| `include/bcc/mi/dep_graph.hh`、`src/mi/dep_graph.cc` | 新增（规划） | 块级依赖图（共享底座，见 [`llvm-scheduling-framework.md`](llvm-scheduling-framework.md) §5） | B5/M6 |
| `src/mi/pipeline.cc`（规划） | 修改（规划） | M6 管线挂接：窥孔 → 调度器（旗标门控，缺省 off） | M6 |
| `tools/cc_native`（规划驱动） | 修改（规划） | `-mbcc-sched=on|off` 旗标（§6） | M6 |
| `tools/sched_model_check.cc` | 新增（规划） | 建模周期评估器（验收依赖，先于调度器落地） | M6 前置 |
| `tests/unittest/mi/post_ra_scheduler_test.cc`、`tests/regression/native/sched/*.s|.check` | 新增（规划） | §7 全部用例 | M6 |

**不修改**：RA 各 pass（调度器只读其输出）、`src/as/*`、MC 层
（`../mc-layer/asm-printer-and-mcinst.md` 的发射对输入序无假设）。

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
llc -misched-postra a.ll            # post-RA 用 PostMachineScheduler（缺省为传统列表调度器）
llc -misched-postra-direction=topdown a.ll   # 方向覆盖（CodeGenOptions.td:375）
llc -misched-postra-break-antideps=false a.ll # 反依赖破坏开关族（MachineScheduler.cpp:182 起）
```

### 6.2 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 启用 Sched-M（缺省 off） | `cc_native --sched=on x.c`（内部旗标 `-mbcc-sched=on|off`） |
| 对比模式 | `cc_native --sched=off x.c`（程序序基线，差分对照侧） |
| 观测 | `cc_native --sched=on --stats --dump-sched x.c` |

`--sched` 只在原生机器码路径有意义；`.ll` 委托路径的调度永远归 `llc`。
缺省 off 的状态预期维持到 §7 判据给出明确数字为止——两种结局（开/关）
都要求把数字写进路线图 M6 的验收记录。

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 预期 |
|---|---|---|---|
| S1 | 纯 ALU 块（无内存/call） | 正常 | 长延迟链（imul）先行，height 序生效 |
| S2 | `cmp+jcc` 相邻对 | 正常 | 调度器保持相邻（窥孔先跑，调度不拆对） |
| S3 | load 后紧跟依赖使用 | 正常 | load 提前铺开（ready_cycle 由 latency 推出） |
| S4 | 同寄存器 WAR 对（如 `add eax,…; mov ecx, eax; mov eax, edx`） | 正确性 | `kAnti` 边保持序——不重命名，保守正确 |
| S5 | store→load 未知地址对 | 正确性 | `kOrder` 保守串行 |
| S6 | call 前后的内存访问 | 正确性 | 屏障序；call 位置不动（`kIsCall` 屏障） |
| S7 | 单指令块 / 空块 | 边界 | 原样返回，统计量不变 |
| S8 | 超长块（>4096 条，防御阈值） | 边界 | 放弃调度，返回原序 |
| S9 | 全 corpus 差分执行 | 门禁 | `--sched=on` 与 `--sched=off` 行为逐字节一致（寄存器分配不变时） |
| S10 | golden 确定性 | 门禁 | 同输入两次编译指令序逐字节相同；平局序 = 程序序 |

### 7.2 验收判据（负结果条款，路线图既定，不得弱化）

1. **golden 确定性**：固定平局序（程序序）保证同一输入产出同一输出；
   S10 进 CI 常驻。
2. **差分门禁**：全执行差分 corpus（执行 oracle）在 `--sched=on` 下保持全绿，
   零语义失败；现有 gtest 643 用例回归不受影响。
3. **收益判据**：在标量 kernel 集（≥5 个：如 daxpy、矩阵行求和、字符串循环、
   散列混合、整数排序内循环）上用建模周期评估器
   （`tools/sched_model_check.cc`，latency/port 两列驱动）度量
   `--sched=on` vs 程序序。**成功 = ≥3 个 kernel 建模周期收益 ≥5%，且其余
   kernel 回退 ≤1%**。
4. **负结果出口**：若建模收益无法展示，本 Phase **默认禁用收官**——
   调度器代码保留、旗标缺省 off、把实测数字写入 M6 验收记录。
   **记录在案的负结果是本 Phase 的合格输出**（路线图 M6 原文："ships only on
   measured modeled-cycles win — the doc's negative-result clause stands";
   "scheduler decision documented with numbers either way"）。

### 7.3 断言与防线

- Debug 构建断言：重写序列是原序列置换（多重集相等）；call/侧效应相对序不变；
  `ready_cycle` 不等式逐边检查。
- LLVM 交叉对照：对同一 kernel，`llc -O0 -pre-RA-sched=source` 与 bcc
  程序序基线的建模周期同数量级（模型一致性 sanity，不做相等断言——
  指令集覆盖不同）。
- 确定性压力：调度器内禁用任何依赖指针值/地址的排序容器（策略容器只以
  `node_num` 为最终键），评审 checklist 项。

## 8. 可观测性设计（Observability）

| 统计量 | 含义 |
|---|---|
| `sched-NumRegions` | 尝试调度的块数 / 实际调度数（含放弃数——S8 类退化的显性化） |
| `sched-NumNodesMoved` | 位置发生变化的指令数（调度强度的直接指标） |
| `sched-ModelCyclesBefore` / `After` | 建模周期总量（评估器复算），差值即报告收益 |

文本视图 `--dump-sched`：每块输出两列对照（原序 vs 新序，MI 名 + node_num），
首行给 `model_cycles: N -> M`。差分失败时先看 S4/S5/S6 类边是否被违反
（断言构建直接 abort 在违反边）。

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| M6-0 建模周期评估器 | M3 指令表两列 | `tools/sched_model_check.cc` | 手工 oracle kernel 周期差正确；~200 行 |
| M6-1 依赖图构建 | B5（`SchedDepGraph`） | `dep_graph.cc` 调度专用入口 | §4.1 规则单测；只读运行对 643 用例 corpus 零影响 |
| M6-2 引擎主循环 + 缺省策略 | M6-0, M6-1 | `post_ra_scheduler.cc`（~400 行总量） | S1/S3/S7/S8 过；§7.3 断言全开 |
| M6-3 管线挂接 + 旗标 | M6-2, 窥孔 pass | `pipeline.cc` 挂接、`--sched=` | 缺省 off 确认；on/off 差分一致 |
| M6-4 度量与决策 | M6-3 | kernel 集建模周期报告 | §7.2 判据给出数字；开或关的决策连同数字入 M6 验收记录 |
| M6-5 观测接线 | M6-2 | `--stats`/`--dump-sched` | 差分失败可单块复现 |

**完成定义**：M6-4 的决策记录落档——无论结论是"启用"还是"负结果禁用"，
二者都是本 Phase 的合规终态；调度器代码与测试保留在树中（缺省 off），
供后续模型细化后重评。

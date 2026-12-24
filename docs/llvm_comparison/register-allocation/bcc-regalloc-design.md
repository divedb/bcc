# bcc 寄存器分配设计（bcc Register Allocation Design）

> 本篇是 bcc 后端 Phase B3 的核心设计文档（M4/M5 的主要设计依据）：定义从"MI 层全是
> 虚拟寄存器"出发的三阶段寄存器分配路线——RA-1 块局部分配（`RegAllocFast` 式，M4），
> RA-2 线性扫描（Poletto-Sarkar），RA-3 greedy-lite（`RAGreedy` 的 `selectOrSplit`
> 去掉分裂臂，终态）——以及三者共享的活跃区间层（LiveIntervals-lite）、统一的
> `RegAllocPass` 接口、分配后的重写（rewrite）与 PEI-lite 衔接、测试门禁与验收标准。
> LLVM 侧的完整机制分析（`RegAllocBase`/`RAGreedy`/逐出 cascade/`VirtRegRewriter` 等，
> 均已对 LLVM 24.0.0git 逐条核实）见本目录 [llvm-regalloc-allocators.md](llvm-regalloc-allocators.md)。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 设计稿（B3 主题之三；M4/M5 核心设计文档） |
> | LLVM 参照 | `llvm/lib/CodeGen/RegAllocBase.cpp`、`RegAllocFast.cpp`、`RegAllocGreedy.cpp`、`RegAllocEvictionAdvisor.cpp`、`CalcSpillWeights.cpp`、`VirtRegMap.cpp`、`PrologEpilogInserter.cpp`（引用均已在 `/home/gc/llvm-project` 24.0.0git 核实） |
> | 依赖 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（vreg/MI 数据模型）、[liveness-and-coalescing.md](liveness-and-coalescing.md)（区间计算与 PHI-elim/coalescing 前置）、[llvm-regalloc-allocators.md](llvm-regalloc-allocators.md)（LLVM 侧依据） |
> | 被依赖 | [../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)（PEI-lite 全文）、[../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)（RA 后清理）、[../instruction-scheduling/bcc-post-ra-scheduler.md](../instruction-scheduling/bcc-post-ra-scheduler.md)（物理寄存器形态输入） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

寄存器分配是 bcc 自研后端必须拥有的**最高价值新算法**：没有它，原生后端只能停留在
"全部走内存/两三个临时寄存器"的策略上，寄存器受限内核会有 10–50× 的运行时损失。
bcc 采取与 LLVM 相同的问题形态——**vreg-first**：指令选择只发射虚拟寄存器，任何
pass 都不提前碰物理寄存器；寄存器分配是"把 vreg 全部消灭"的单一责任方（LLVM 中
由 `VirtRegRewriter` 完成最后的消灭动作，`VirtRegMap.cpp:207`："The VirtRegRewriter
is the last of the register allocator passes"）。

**三阶段路线**（对齐总路线图 M4/M5，见
[../overview/implementation-roadmap.md](../overview/implementation-roadmap.md)）：

| 阶段 | 里程碑 | 算法 | 规模 | LLVM 对应 | 角色 |
|---|---|---|---|---|---|
| RA-1 | M4 | 块局部、自由列表、溢出即取即用 | ~300 行 | `RegAllocFast`（`-O0` 分配器） | 首个全原生 TU；正确性优先 |
| RA-2 | M5 | 线性扫描（Poletto-Sarkar） | ~300 行 | LLVM 无对应（被 `RAGreedy` 取代） | 全局分配的最小正确解 |
| RA-3 | M5 | 权值优先 + 逐出 + 常量 remat + 溢出（无分裂） | ~600 行 | `RAGreedy::selectOrSplit` 去掉分裂臂 | 终态；`auto` 模式默认 |

三阶段共享同一套基础设施（`LiveIntervals`-lite、重写器、PEI-lite），因此 RA-3 吸收
RA-2 的关系如同 `RAGreedy` 吸收 `RABasic`（二者共享 `RegAllocBase` 骨架）。

**统一不变量**（全阶段有效）：

1. 输入 MI 满足：无 PHI（已消除为 parallel copy）、tied 操作数已修复（两地址指令的
   `mov` 补丁已插入）、COPY 已做合并化简（见
   [liveness-and-coalescing.md](liveness-and-coalescing.md)）。
2. 输出 MI 满足：操作数全部是物理寄存器或帧索引（FrameIndex）；vreg 数为 0。
3. 每阶段可独立通过整语料差分执行（与 `llc -O0` 比对程序输出），这是**唯一硬门禁**；
   质量指标（溢出率、动态指令数）只对 RA-2/RA-3 生效。

---

## 2. LLVM 实现分析（LLVM Implementation）

本篇只摘录 bcc 设计直接依赖的 LLVM 事实；完整分析（含逐出代价模型、分裂、PBQP、
ML advisor、`-regalloc=` 选项等）见 [llvm-regalloc-allocators.md](llvm-regalloc-allocators.md)。

### 2.1 关键文件与类

| 参照点 | 文件与位置 | bcc 吸收的内容 |
|---|---|---|
| 块局部分配器 | `llvm/lib/CodeGen/RegAllocFast.cpp:9-18`（文件注释："A block-local register allocator. No virtual register stays in a register across a block boundary. … Each block is walked backwards: a use is the first reference reached and acquires a register, a def is the last and releases one."） | RA-1 的算法蓝本 |
| 分配驱动骨架 | `RegAllocBase.cpp:90-150`（`allocatePhysRegs`：出队 → `selectOrSplit` → `Matrix->assign` → 分裂产物入队） | RA-3 的主循环形态 |
| greedy 决策 | `RegAllocGreedy.cpp:2773`（`selectOrSplitImpl`：tryAssign → tryEvict → split/spill） | RA-3 保留 assign/evict/spill 三臂 |
| 逐出策略 | `RegAllocEvictionAdvisor.h:78-96`（`EvictionCost{BrokenHints, MaxWeight}`）、`RegAllocEvictionAdvisor.cpp:255-347`（cascade 号防乒乓） | RA-3 的权重比较与深度护栏 |
| 溢出权重 | `CalcSpillWeights.h:35-43`（`normalizeSpillWeight = Freq / (Size + 25×InstrDist)`） | RA-2/RA-3 的优先级键 |
| 重写 | `VirtRegMap.cpp:207-247`（`VirtRegRewriter`）、`:654`（`rewrite()`）、`:353`（`LIS->addKillFlags(VRM)` 趁 vreg 在时补 kill） | 共享重写器 |
| CSR/PEI 衔接 | `PrologEpilogInserter.cpp:663`（`spillCalleeSavedRegs`）、`:455`（`assignCalleeSavedSpillSlots`）、`:675`（`TFI->determineCalleeSaves`）；CSR 首用代价 `RegAllocEvictionAdvisor.cpp:731-736` | PEI-lite 分工与 callee-saved 偏好 |
| 调用点掩码 | `MachineOperand.h:64`（`MO_RegisterMask`）、`TargetRegisterInfo.h:362`（`getCallPreservedMask`） | 跨 call 活跃的 caller-saved 禁令 |

### 2.2 执行流程

优化管线中 RA 的前后文（`TargetPassConfig.cpp::addOptimizedRegAlloc`，逐行核实）：
`PHIElimination → TwoAddressInstructionPass → RegisterCoalescer → MachineScheduler →
RegAllocPass → VirtRegRewriter → StackSlotColoring → MachineCopyPropagation →
MachineLICM → PEI`。bcc 管线对位（设计）：

```
bcc 指令选择（vreg MIR）
→ [liveness-and-coalescing.md] PHI-elim → parallel copy → 两地址修复 → coalescing-lite
→ RA-1 / RA-2 / RA-3                （本篇 §3）
→ rewrite（vreg→preg、kill 位、溢出访存）  （§3.7）
→ [../machine-optimization/bcc-machine-peephole.md] 机器窥孔清理
→ PEI-lite（CSR push/pop、帧布局、FI 替换）（§3.8，全文在 frame-lowering 篇）
→ MC 层（[../mc-layer/asm-printer-and-mcinst.md](../mc-layer/asm-printer-and-mcinst.md)）→ 目标代码
```

### 2.3 算法与数据结构

- **`RegAllocFast` 的两个设计事实**（bcc RA-1 直接采用）：块边界上"没有 vreg 留在
  寄存器里"（跨块值拿栈槽：def 后 store、每块 use 前 reload）；无数据流活跃性分析，
  只对 def/use 链做有界扫描（`RegAllocFast.cpp:13-14`）。
- **greedy 的防乒乓机制是 cascade 号**（`RegAllocGreedy.cpp:628-631`）：逐出时把新
  cascade 号传给所有被逐出者，只允许向更老 cascade 方向传播。bcc RA-3 用"逐出深度
  计数器"简化同一思想（§3.6）。
- **权重归一**：`Freq / (Size + 25×InstrDist)` 使小区间权重≈使用次数、大区间≈使用
  密度（`CalcSpillWeights.h:37-41` 注释）；重物化区间权重 ×0.5
  （`CalcSpillWeights.cpp:396-398`）。

### 2.4 管线位置

RA 在 LLVM 机器管线中居于调度（pre-RA）之后、`StackSlotColoring`/PEI 之前；`-O0`
时由 `RegAllocFast` 承担、优化级由 `RAGreedy` 承担（`TargetPassConfig.cpp:1258-1264`：
`createTargetRegisterAllocator`）。bcc 的 `-ra=` 选项按同一映射设计（§6）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

- **无任何 RA 实现**：bcc 管线为 lex→parse→sema→codegen→`ir::Module`→`IRPrinter`→
  `.ll` 文本，寄存器分配全部委托外部 `llc`；bcc 自身只在上层见过寄存器**文本**——
  `include/bcc/as/register.hh` 结构化描述了 x86-64 寄存器组（`RegClass` 枚举
  `kGpr8/kGpr8h/kGpr16/kGpr32/kGpr64/kRip`、`Reg{cls, num 0..15}`、REX 扩展位与
  `NeedsRex` 判定、`SizeBytes`、`LookupRegister` 查表），它是汇编层事实源，MI 层的
  物理寄存器表示将复用其编号约定。
- **SSA 纪律已就位**：bcc IR 全程 SSA、一切皆虚拟值，与 LLVM "ISel 之前全 vreg"的
  前提天然一致；MI 层沿用该纪律（见
  [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)）。
- **前置层随 liveness 篇落地**：PHI 消除、parallel copy、两地址修复、coalescing-lite
  的设计在 [liveness-and-coalescing.md](liveness-and-coalescing.md)；区间计算
  （LiveIntervals-lite）是其直接产物，本篇只约定 RA 消费它的接口（§4.2）。
- 测试基建：gtest 643 用例全绿；执行 oracle（差分执行）已存在。

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 分配器数量 | fast/basic/greedy/pbqp + ML | RA-1/RA-2/RA-3 三级，`-ra=` 选择 | 每级都有独立验收角色；PBQP/ML 不采纳（[llvm-regalloc-allocators.md](llvm-regalloc-allocators.md) §3.2 N2/N3） |
| 活跃表示 | `SlotIndexes`+`LiveIntervals`+VNInfo+`LiveRegMatrix` | slot 编号区间（map 存储）+ 段重叠扫描；每物理寄存器"已占用区间有序表"替代矩阵 | 无子寄存器 lane、无 debug 变量后，VNInfo 的值编号只剩 remat 一个消费者，RA-3 常量 remat 用 def 指针等价判定 |
| 子寄存器 | lane 掩码 + `SubRange` | **无 lane**：8/16 位值占满 64 位寄存器，边界截断 | 复杂度主力消失；代价是零扩展浪费（§3.9 R1） |
| 干扰查询缓存 | `InterferenceCache`（块 × preg 光标） | 无缓存，按需重扫 | 函数规模小、贪心臂的候选扫描频度低 |
| 分裂 | `SplitKit`/`SplitEditor`/`SpillPlacement`（Hopfield 网络） | **不实现**（RA-3 删分裂臂） | `RegAllocBase.h:18-20` 自述分裂决定复杂度；逐出+溢出覆盖标量代码主要收益 |
| 溢出放置 | InlineSpiller + 折叠访存 + SpillPlacement 选点 | 固定形态：def 后 store、use 前 load；折叠仅限 remat | `InlineSpiller` 简单模式的固定版 |
| remat | `TargetInstrInfo::isReMaterializable` 全目标钩子 | 仅常量 def（`MOV32ri/MOV64ri` 类） | RAGreedy 的 `calcRematCost` 也只对"单值、与 move 一样便宜"的窄场景启用（`RegAllocGreedy.cpp:2398` 起） |
| CSR 策略 | PEI shrink-wrap + 首用代价 + remat 避 CSR | PEI-lite：保存函数内实际用到的 CSR，无 shrink-wrap；分配序 caller-saved 在前、跨 call 区间权重 ×4 | 两处简化都来自 LLVM 同一动机（首用 CSR 有 prologue 代价），但 bcc 不做区域收缩 |
| 槽着色 | `StackSlotColoring` | 不做（可调试性优先） | 溢出槽总量小；M6 后视指标再加 |
| 优先级键 | 区间大小（`PriorityAdvisor->getPriority`）+ stage 调整 | 溢出权重降序（RA-3）/区间起点升序（RA-2） | LLVM 大小优先本质是权重的廉价代理；bcc 函数小，直接用权重 |

### 3.3 前置层与公共流程（LiveIntervals-lite / 两地址 / RegMask）

1. **区间输入**：RA 消费 [liveness-and-coalescing.md](liveness-and-coalescing.md)
   的 `LiveInterval`（每 vreg 一份，段按 slot 序、已合并；每指令 2 个 slot 位）。RA-1
   不消费区间（同 `RegAllocFast` 跳过 `LiveIntervals` 的取舍）；RA-2/RA-3 消费。
2. **两地址（tied operands）**：x86 `add r1, r2` 破坏 r1。MI 表按 tied 操作数标注
   （[../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)），
   pre-RA 修复 pass 已在 tied 目标寄存器与源不一致时插入 `mov`（与 LLVM
   `TwoAddressInstructionPass` 同职）。**RA 不得再改动 tied 约束**——分配后重写时
   tied 两操作数必须落到同一物理寄存器（§3.7）；若留给编码器发现即是静默错译源头。
3. **RegMask（调用点）**：call 指令携带 callee-saved 保留掩码（LLVM
   `MO_RegisterMask` 语义）。RA 侧规则：跨 call 活跃的区间不得分配 caller-saved
   寄存器（除非随后有重载），分配序中跨 call 区间优先 callee-saved。
4. **ABI 预着色**：参数传入寄存器（`rdi/rsi/rdx/rcx/r8/r9`）与返回值 `rax` 在 RA-1
   直接作为预着色 vreg 的分配结果；这一契约由调用约定层（M2/M3）定义、RA 遵守。

### 3.4 RA-1：块局部分配（M4，~300 行）

采纳 `RegAllocFast` 的设计（蓝本注释见 §2.1），核心规则：

- **每块独立**：活跃集按块重置；"没有 vreg 跨块留在寄存器里"。块入口的重放由
  块内 use 触发。
- **自由列表**：每类（初期只有 GPR64）一张可分配寄存器表，顺序为
  `rax, rcx, rdx, rsi, rdi, r8..r11`（caller-saved 全集）在前，callee-saved
  （`rbx, r12..r15`）在后；`rbp` 保留给帧指针（§3.8）、`rsp` 保留。
- **分配动作**：vreg 在块内首次 def 时从自由列表取尾（最近使用者）寄存器并登记
  vreg→preg；use 命中已登记映射则直接复用。
- **耗尽即溢出**：自由列表空时，把当前占用者中**最久未使用**（LRU）的 vreg 赶到其
  帧槽——def 后插 store、本块后续 use 前插 load；该 vreg 的映射撤销，寄存器让给
  新 vreg。
- **块尾清场**：块结束时，把仍在寄存器中的活出值 store 到帧槽（消亡值跳过）；
  后继块按需 reload。
- **ABI 预着色**：参数寄存器作为预着色 vreg 直接占位，不进自由列表。
- **不做**：全局区间、干扰图、逐出、分裂（全部 RA-2/RA-3 的事）。

正确性优先于质量；验收门禁见 §7（整语料差分 + 目标代码 ≤3× `llc -O0`）。规模
~300 行（对齐路线图 M4），是 bcc 第一个不依赖 `llc` 就能编译执行完整 TU 的里程碑。

### 3.5 RA-2：线性扫描（M5 前半，~300 行）

Poletto & Sarkar 经典算法（*Live Range Coloring for Linear Scan*，TOPLAS 1999），
对全局区间做单遍扫描：

```
所有区间按起点升序排序
active = []                      # 已分配且未过期的区间（按终点有序维护）
free  = 全类可分配寄存器集
for I in 区间（起点序）:
    # 过期回收：active 中终点已越过 I.start 的，释放其寄存器并移出
    for J in active（终点升序）: if J.end < I.start: free.push(J.reg); active.remove(J)
    if free 非空: I.reg = free.pop(); active.push(I)
    else:                        # 耗尽：牺牲"活得最久"者
        if last(active).end > I.end:
            I.reg = last(active).reg; active.remove(last(active)); active.push(I); 溢出(I)
        else: 溢出(I)            # I 自己比 active 中所有都短命，直接溢出
```

- **权重化增强**（超出 1999 论文、与 LLVM 对齐）：溢出牺牲者改按
  `min 权重（active 末段 ∪ I 自己）` 选择——权重来自 §3.6 的 `SpillWeight`，RA-2
  与 RA-3 共享同一计算。
- **单类简化**：初期只有 GPR64 一类，无需按类分桶；引入 XMM 后按类各跑一遍扫描
  （算法与类无关）。
- **与 LLVM 的关系**：LLVM 没有线性扫描分配器（`RAGreedy` 取代了它），但该算法是
  众多 JIT 的生产选择；对 bcc 它是"全局分配的最小正确解"，为 RA-3 提供对照基线
  （§7 门禁 RA-3 ≤ RA-2 需要它存在）。
- **不做**：逐出、分裂、remat；区间第一次冲突即溢出（或牺牲他人）。

### 3.6 RA-3：greedy-lite（M5 后半，~600 行，终态）

**结构性定义**：`RAGreedy::selectOrSplitImpl`（`RegAllocGreedy.cpp:2773`）去掉分裂臂
之后的剩余部分。主循环沿用 `RegAllocBase::allocatePhysRegs` 形态（§2.1），决策臂
完整伪代码（吸收旧素材 §5.6，语义不变）：

```
# 预处理
for vreg in 函数: 计算溢出权重 weight(vreg)            # §4.7
order = vregs 按 weight 降序入优先队列                  # 平手：vreg 编号小者先

# 主循环（RegAllocBase::allocatePhysRegs 形态）
while I = dequeue():
    if I 已无使用者: 删除区间; continue
    evictable = {}                                     # preg → 阻挡它的已分配区间集
    for r in 分配序(I)：                                # hint 寄存器 → caller-saved → callee-saved
        if r 保留(rsp/rbp) 或 被 call 掩码禁止且 I 跨 call: continue
        S(r) = 与 I 重叠、已分配到 r 的区间集
        if S(r) 为空: assign(I, r); goto enqueued
        evictable[r] = S(r)
    # 逐出臂：找 weight(S(r)) 总和 < weight(I) 的候选 r（取总和最小者）
    if ∃r: weight(evictable[r]) < weight(I):
        for J in evictable[r]: unassign(J); J.depth += 1
            if J.depth >= 2: 强制 J 进溢出臂（不再入队重试）
            else: requeue(J)
        assign(I, r)
    # remat 臂：I 的唯一 def 是可重物化常量（MOV32ri/MOV64ri 类）
    else if I.def 是常量装载: 在每个 use 前重发常量装载指令; I 退场
    # 溢出臂
    else: spill(I)：def 后插 store、use 前插 load; I 退场
enqueued: continue
```

与 `RAGreedy` 的路径对应表（本设计的语义契约；行号见
[llvm-regalloc-allocators.md](llvm-regalloc-allocators.md) §2）：

| 路径 | `RAGreedy` | RA-3 | 说明 |
|---|---|---|---|
| 主循环 | `RegAllocBase::allocatePhysRegs`（`RegAllocBase.cpp:90`） | 保留（同构） | 出队→决策→入队 |
| 直接分配 | `tryAssign`（`RegAllocGreedy.cpp:537`，hint 优先 + 类序） | 保留（hint→caller-saved→callee-saved 序） | hint 来自 coalescing-lite 的 copy 关系 |
| 逐出 | `tryEvict` → `DefaultEvictionAdvisor::tryFindEvictionCandidate`（`EvictionCost{BrokenHints, MaxWeight}` 字典序） | 简化为单键 `Σweight(S) < weight(I)`；`BrokenHints` 维度暂缺（copy 数少，hint 未命中直接走重写期清理） | 保留权重主导 |
| 防乒乓 | **cascade 号**：被逐出者获得新 cascade，只能被更新 cascade 逐出（`RegAllocGreedy.cpp:628-631`） | **逐出深度计数器**：每区间 `depth` 单调递增，≥2 强制溢出 | 旧素材称对齐 LLVM `MaxEvictionChain`，经核实 LLVM 无此常量——cascade 号才是真实机制，ML advisor 另有 `MaxEvictionCount`（`MLRegAllocEvictAdvisor.cpp:102`）；深度计数器是 cascade 思想的实现简化，语义目标一致（单调性禁止乒乓） |
| 分裂 | `tryLocalSplit`（:1777）/`trySplit`（:2008）+ `SplitEditor` + `SpillPlacement` | **删除**（伪代码无此臂） | 代价：高压力函数溢出率劣化，由 §7 门禁观测 |
| remat | `calcRematCost`（:2398，单值 def + `isAsCheapAsAMove` + RegMask 干扰触发） | 简化为"def 是常量装载即 remat" | 覆盖 bcc 自身代码的绝大多数 remat 机会 |
| 溢出 | `InlineSpiller`（fold 折叠、subrange 修复） | 固定 store-after-def / load-before-use，无折叠 | |
| CSR 偏好 | 首用 CSR 计成本、`tryAssignCSRFirstTime`（:2476）权衡分裂 | 分配序 callee-saved 靠后 + 跨 call 区间权重 ×4 | 同一动机的两个简化实现 |
| 优先级 | 区间大小优先 + stage 推迟（`DefaultPriorityAdvisor::getPriority`） | 溢出权重降序单键 | §3.2 已述 |

### 3.7 重写（rewrite，vreg → 物理寄存器）

分配决策完成后，与 `VirtRegRewriter`（`VirtRegMap.cpp:654` `rewrite()`）同职的重写
pass 消灭全部 vreg：

1. **物理替换**：遍历每条 MI 的每个操作数，`vreg → assigned preg`（含 tied 对：两
   操作数同一 preg，违例即分配器 bug，断言捕获）。映射存于 bcc 版 `VirtRegMap`
   （§4.6）。
2. **kill/dead 位维护**：仿 LLVM `LIS->addKillFlags(VRM)`（`VirtRegMap.cpp:353`，
   "Add kill flags while we still have virtual registers"）——趁 vreg 信息还在，为
   "最后一次使用"打 kill 位、为"定义即死"打 dead 位；重写后再按物理寄存器别名修
   （同寄存器 32/64 位视图的隐式 kill，bcc 无 lane 故只处理整寄存器情形）。
3. **溢出访存生成**：溢出区间的 def 后插 `mov [rbp-off], preg`、use 前插
   `mov preg, [rbp-off]`；同一指令多处 use 只插一次 load（首 use 前提）。
4. **死 COPY 删除**：`mov r1, r1`（源/目的分到同一 preg）当场删除——对应
   `handleIdentityCopy`（`VirtRegMap.cpp:773`）。
5. **块入口活跃重建**：为每块计算物理寄存器 live-in（RA-3 分配结果 + CSR 存活），
   供 PEI-lite 与 MC 层使用（对应 `addMBBLiveIns`，`VirtRegMap.cpp:357`）。

### 3.8 PEI-lite 衔接

- **帧指针策略**：`rbp` 恒为帧指针（不省略），所有溢出槽与 spill 槽用 `[rbp−off]`
  寻址；`-fomit-frame-pointer` 等价开关留待后续（M6+）。
- **callee-saved 保存**：重写后统计函数实际用到的 CSR（分配器登记的 preg 位图），
  PEI-lite 在入口 `push`、出口按块出口配对 `pop`，帧大小 `sub rsp, N` 与偏移计算
  全部归 PEI-lite——**RA 只决定"用了谁"，不生成任何保存代码**。分工细节、
  shrink-wrap 的不做理由与对齐要求见
  [../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)。
- **FrameIndex 替换**：PEI-lite 把 `FI` 操作数替换为 `[rbp−off]`（LLVM
  `replaceFrameIndices` 对位）；RA 保证溢出槽与 CSR 槽都通过 `FI` 表达、不提前
  绑定偏移。

### 3.9 风险与对策（吸收旧素材 §7）

| # | 风险 | 现象/根源 | 对策 | 验证 |
|---|---|---|---|---|
| R1 | **无 subreg lane** | 8/16/32 位值占满 64 位寄存器（零扩展），寄存器压力与代码尺寸略劣 | 接受；仅在实测劣化显著时引入窄化窥孔（`X86FixupBWInsts` 对位思路）归入 [../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md) | 目标代码尺寸差分；`llc -O0` 对照 |
| R2 | **逐出乒乓** | A 逐出 B，B 重入队又逐出 A，死循环 | 深度计数器单调递增，≥2 强制溢出（§3.6；LLVM cascade 号同一语义目标） | §7 T-EVICT 场景（构造互逐对）+ 全语料编译时间不回归 |
| R3 | **tied operands（两地址）** | `add` 类指令 dest=src 约束被分配器破坏，或重写遗漏 → 静默错译 | pre-RA 修复 pass 成形 + RA 分配时把 tied 视为单 vreg 约束 + 重写断言 + Verifier 检查 | MI 级单元用例（§7 T2 系列）；执行差分兜底 |
| R4 | **调用点 RegMask 与 callee-saved 偏好** | 跨 call 区间错放 caller-saved → 值被被调方破坏；反之过度使用 CSR → prologue 膨胀 | call 掩码禁令（§3.3-3）+ 跨 call 权重 ×4 + CSR 分配序靠后；PEI-lite 只保存实际使用者 | §7 T-CALL 系列（跨 call 活跃/从不跨 call 两类）；ABI 套件链接 gcc 产物 |
| R5 | 无 MBFI 的权重失真 | 权重靠循环深度近似，热点块判断粗糙 | 深度取支配树循环深度，指数缩放（每层 ×2）；门禁以溢出率而非绝对质量约束 | §7 指标采集；RA-2/RA-3 对照 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

以下均为**规划代码**（尚未落盘），头文件路径按 `include/bcc/mi/` 规划；寄存器编号
复用 `include/bcc/as/register.hh` 的 0..15 约定。

### 4.1 `MachineRegisterInfo`（bcc 版）

```cpp
// include/bcc/mi/machine_register_info.hh（规划）
#pragma once
#include <cstdint>
#include <vector>

#include "bcc/as/register.hh"      // Reg/RegClass：物理寄存器编号与拼写的事实源
#include "bcc/mi/machine_instr.hh" // 规划：MI 数据模型（machine-ir-data-model.md）

namespace bcc::mi {

/// A vreg is a dense unsigned id starting at 0. Physical registers reuse
/// the as::Reg 0..15 numbering; kInvalidReg marks "no register".
constexpr unsigned kInvalidReg = 0xFFFF;

/// Per-function vreg bookkeeping. All fields are dense arrays indexed by
/// vreg id — allocation decisions only read/write this plus intervals.
struct MachineRegisterInfo {
  std::vector<as::RegClass> class_of;       ///< 每一 vreg 的寄存器类（kGpr64 起步）
  std::vector<std::vector<MachineInstr*>> defs;  ///< 定义指令列表
  std::vector<std::vector<MachineInstr*>> uses;  ///< 使用指令列表
  std::vector<unsigned> hint;               ///< copy 相关 vreg 的偏好 preg（kInvalidReg 无）
  std::vector<bool> is_precolored;          ///< ABI 预着色（参数/返回值）
  std::vector<bool> crosses_call;           ///< 区间跨 call（用于权重 ×4 与掩码禁令）

  unsigned NewVReg(as::RegClass rc);        // 追加 vreg 并返回 id
  void ReplaceReg(unsigned from, unsigned to);  // 重写期的批量替换辅助
};

}  // namespace bcc::mi
```

### 4.2 `Segment` / `LiveInterval`（RA 消费形态）

```cpp
// include/bcc/mi/live_intervals.hh（规划；区间计算本体见 liveness-and-coalescing.md）
namespace bcc::mi {

/// One live span in slot space. Slots are numbered 2 per instruction so
/// edits can insert between (LLVM SlotIndexes' invariant, simplified).
struct Segment {
  unsigned start;  ///< 半开区间 [start, end)
  unsigned end;
  bool Overlaps(const Segment& o) const { return start < o.end && o.start < end; }
};

/// All live spans of one vreg, sorted and coalesced. RA-2/RA-3 currency;
/// RA-1 deliberately skips intervals (RegAllocFast's design).
struct LiveInterval {
  unsigned vreg = 0;
  std::vector<Segment> segs;                 ///< 按 start 升序、互不重叠
  MachineInstr* def_instr = nullptr;         ///< 单一定义（SSA 保证），remat 判定用
  unsigned Weight() const;                   // §4.7
  bool Overlaps(unsigned start, unsigned end) const;
  bool InOneBlock() const;                   // 单块区间（RA-3 权重微调用）
};

/// Per-physical-register occupied list — a simplified LiveRegMatrix:
/// interference = segment overlap against these lists.
class PhysRegOccupancy {
 public:
  bool Interferes(unsigned preg, const LiveInterval& li) const;
  void Assign(const LiveInterval& li, unsigned preg);
  void Unassign(const LiveInterval& li, unsigned preg);
  const std::vector<LiveInterval*>& Assigned(unsigned preg) const;
 private:
  std::vector<std::vector<LiveInterval*>> by_preg_;  // 16 ×有序表
};

}  // namespace bcc::mi
```

### 4.3 统一 `RegAllocPass` 接口

```cpp
// include/bcc/mi/reg_alloc_pass.hh（规划）
namespace bcc::mi {

enum class RaStage : uint8_t { kLocal, kLinearScan, kGreedyLite };

/// 统一入口：三个阶段实现同一接口，管线与测试驱动只面向它。
class RegAllocPass {
 public:
  virtual ~RegAllocPass() = default;
  virtual const char* GetName() const = 0;

  /// 分配主入口：输入 MRI + 区间（RA-1 忽略区间参数），输出填好 map 的
  /// VirtRegMap 与溢出槽位图；不改 MI（改写由 RewriteVRegs 统一执行）。
  virtual bool Allocate(MachineFunction& mf, MachineRegisterInfo& mri,
                        const std::vector<LiveInterval>& intervals,
                        VirtRegMap& vrm) = 0;

  /// 分配器自述统计（§8）。
  virtual RaStats TakeStats() = 0;
};

/// 依据 -ra= 构造；kAuto 时 RA-1 用 kLocal，优化级用 kGreedyLite。
std::unique_ptr<RegAllocPass> CreateRegAllocPass(RaStage stage);

}  // namespace bcc::mi
```

### 4.4 RA-1 类定义

```cpp
// include/bcc/mi/ra_local.hh（规划）
namespace bcc::mi {

/// 块局部分配器（RA-1，M4）。规则：见本文 §3.4。
class RA1Local final : public RegAllocPass {
 public:
  const char* GetName() const override { return "ra-local"; }
  bool Allocate(MachineFunction& mf, MachineRegisterInfo& mri,
                const std::vector<LiveInterval>& intervals,
                VirtRegMap& vrm) override;
  RaStats TakeStats() override { return stats_; }

 private:
  void AllocBlock(MachineBasicBlock& mbb);
  unsigned AcquireReg();                    // 自由列表取尾；空则触发 SpillOne
  unsigned SpillOne(MachineBasicBlock& mbb, MachineInstr& at);  // LRU 挑选并插 store
  void SpillLiveOuts(MachineBasicBlock& mbb);                   // 块尾清场

  std::vector<unsigned> free_gpr_;          // caller-saved 在前
  // 块内状态：vreg → preg 与最后使用位置（LRU 依据）
  // RA-1 不建区间：活跃性来自逐 use/def 的有界扫描（RegAllocFast 同款）
  RaStats stats_;
};

}  // namespace bcc::mi
```

### 4.5 RA-2 类定义

```cpp
// include/bcc/mi/ra_linear_scan.hh（规划）
namespace bcc::mi {

/// 线性扫描（RA-2，Poletto-Sarkar）+ 权重化牺牲选择；见本文 §3.5。
class RA2LinearScan final : public RegAllocPass {
 public:
  const char* GetName() const override { return "ra-linear"; }
  bool Allocate(MachineFunction& mf, MachineRegisterInfo& mri,
                const std::vector<LiveInterval>& intervals,
                VirtRegMap& vrm) override;
  RaStats TakeStats() override { return stats_; }

 private:
  struct ActiveEntry {
    const LiveInterval* li;
    unsigned preg;
  };
  void ExpireAt(unsigned start);                        // 过期回收
  bool SpillAtIntervalAlloc(const LiveInterval& incoming, unsigned preg_free_count);

  std::vector<ActiveEntry> active_;   // 按 li->Weight() 或 end 序维护（小函数线性扫即可）
  std::vector<unsigned> free_gpr_;
  std::vector<LiveInterval> spill_slots_;  // 简化：每溢出区间独立槽（不槽合并）
  RaStats stats_;
};

}  // namespace bcc::mi
```

### 4.6 RA-3 类定义与 `VirtRegMap`

```cpp
// include/bcc/mi/ra_greedy_lite.hh（规划）
namespace bcc::mi {

/// greedy-lite（RA-3，M5 终态）：RAGreedy::selectOrSplitImpl 去掉分裂臂。
/// 见本文 §3.6 伪代码与路径对应表。
class RA3GreedyLite final : public RegAllocPass {
 public:
  const char* GetName() const override { return "ra-greedy-lite"; }
  bool Allocate(MachineFunction& mf, MachineRegisterInfo& mri,
                const std::vector<LiveInterval>& intervals,
                VirtRegMap& vrm) override;
  RaStats TakeStats() override { return stats_; }

 private:
  /// 决策臂（无分裂）：返回 preg 或 kInvalidReg（= 已溢出/remat）。
  /// 对应 RAGreedy::selectOrSplit 的 assign/evict/spill 三臂。
  unsigned SelectOrSpill(LiveInterval& li);

  unsigned TryAssign(const LiveInterval& li);                  // hint→caller→callee 序
  bool TryEvict(const LiveInterval& li);                       // 权重比较 + 深度护栏
  bool TryRematerialize(const LiveInterval& li);               // 常量 def 判定
  void Spill(const LiveInterval& li);                          // 标记溢出，重写期生成代码

  PhysRegOccupancy occupancy_;
  std::vector<unsigned> depth_;          // 每区间逐出深度（防乒乓，§3.9 R2）
  std::vector<unsigned> queue_;          // 权重降序（含被逐出重入队者）
  RaStats stats_;
};

/// vreg→preg 映射 + 溢出槽（bcc 版 VirtRegMap；LLVM 为
/// IndexedMap<MCRegister, VirtReg2IndexFunctor>，VirtRegMap.h:39-44）。
class VirtRegMap {
 public:
  bool HasPhys(unsigned vreg) const;
  unsigned GetPhys(unsigned vreg) const;
  void Assign(unsigned vreg, unsigned preg);
  void AssignSpillSlot(unsigned vreg, int frame_index);
  int GetSpillSlot(unsigned vreg) const;
  void ClearAllVirt();                       // 重写完成后清空（对应 clearAllVirt）
 private:
  std::vector<unsigned> v2p_;                // kInvalidReg = 未分配
  std::vector<int> v2s_;                     // 溢出槽 frame index
};

}  // namespace bcc::mi
```

### 4.7 `SpillWeight` 计算

```cpp
// include/bcc/mi/spill_weight.hh（规划）
namespace bcc::mi {

/// 权重（定点数 24.8）：Σ (reads+writes) × block_freq，再归一。
/// LLVM 原式 Freq/(Size+25×InstrDist)（CalcSpillWeights.h:42）；bcc 无 MBFI，
/// block_freq 以支配树循环深度近似：freq(block) = 2^loopDepth(block)。
/// 附加规则：跨 call 区间 ×4（CSR 偏好，§3.9 R4）；常量 def ×0.5
/// （remat 偏好，LLVM CalcSpillWeights.cpp:396-398 同式）。
using SpillWeight = uint32_t;               // 8 位小数部

SpillWeight ComputeWeight(const LiveInterval& li, const MachineRegisterInfo& mri,
                          const LoopDepthInfo& depth);

/// RA-3 逐出判定：weight(sum of evictees) < weight(incoming)。
inline bool ShouldEvict(SpillWeight evictees_sum, SpillWeight incoming) {
  return evictees_sum < incoming;
}

}  // namespace bcc::mi
```

### 4.8 重写器与 PEI-lite 接口

```cpp
// src/mi/virt_reg_rewrite.cc（规划；声明在 include/bcc/mi/virt_reg_rewrite.hh）
namespace bcc::mi {

/// §3.7 的五步：物理替换、kill/dead 位、溢出访存、死 COPY 删除、块 live-in。
/// 对应 LLVM VirtRegRewriter::rewrite（VirtRegMap.cpp:654）。
bool RewriteVRegs(MachineFunction& mf, MachineRegisterInfo& mri,
                  const VirtRegMap& vrm);

}  // namespace bcc::mi

// PEI-lite 接口（实现在 frame-lowering 篇约定，此处仅契约）
namespace bcc::mi {

/// 输入：重写后的物理寄存器位图；输出：入口 push/出口 pop、sub rsp、FI 替换。
bool EmitPrologueEpilogue(MachineFunction& mf);

}  // namespace bcc::mi
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 里程碑 |
|---|---|---|---|
| `include/bcc/mi/machine_register_info.hh` | 新增（规划） | §4.1 `MachineRegisterInfo` | 前置（随 machine-ir 数据模型） |
| `include/bcc/mi/live_intervals.hh` + `src/mi/live_intervals.cc` | 新增（规划） | §4.2 `Segment/LiveInterval/PhysRegOccupancy`（计算本体与 [liveness-and-coalescing.md](liveness-and-coalescing.md) 共用） | M5 前置 |
| `include/bcc/mi/reg_alloc_pass.hh` | 新增（规划） | §4.3 接口 + `CreateRegAllocPass` | M4 |
| `include/bcc/mi/ra_local.hh` + `src/mi/ra_local.cc` | 新增（规划） | RA-1（~300 行） | M4 |
| `src/mi/virt_reg_rewrite.cc` | 新增（规划） | §3.7 重写器（RA-1 起共享） | M4 |
| `include/bcc/mi/spill_weight.hh/.cc` | 新增（规划） | §4.7 权重 | M5 |
| `include/bcc/mi/ra_linear_scan.hh` + `src/mi/ra_linear_scan.cc` | 新增（规划） | RA-2（~300 行） | M5 |
| `include/bcc/mi/ra_greedy_lite.hh` + `src/mi/ra_greedy_lite.cc` | 新增（规划） | RA-3（~600 行） | M5 |
| `src/mi/pipeline.cc`（或 M3 建立的管线装配点） | 修改 | `EmitPrologueEpilogue`（PEI-lite）之前插入 RA + rewrite；`-ra=` 装配 | M4 接入、M5 扩展 |
| `src/cc.cc`（驱动）/ 选项表 | 修改 | §6 的 `-ra`、`--ra-stats`、`-mbackend` 既有开关联动 | M4 |
| `tests/unittest/mi/ra_local_test.cc`、`ra_linear_scan_test.cc`、`ra_greedy_lite_test.cc` | 新增 | §7.2 用例 | 随各级 |
| `tests/differential/` 语料与脚本 | 修改 | `llc` 路径 vs 原生路径执行差分、指标 CSV | M4 |

**不修改**：`include/bcc/as/register.hh`（复用其编号与拼写，不扩接口）、
`src/codegen/*`（IR 层不变）、[liveness-and-coalescing.md](liveness-and-coalescing.md)
所辖的区间计算文件（RA 只消费）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的用法（对照）

```sh
llc -regalloc=fast|basic|greedy|pbqp in.ll     # 分配器选择（Hidden 选项，TargetPassConfig.cpp:959）
llc -O0 in.ll                                   # default → fast；-O1+ → greedy
llc -split-spill-mode=speed -lcr-max-depth=5 in.ll   # greedy 内部调节
llc -O2 -stats in.ll                            # NumGlobalSplits/NumLocalSplits/NumEvicted 等
```

### 6.2 bcc 命令行设计

| 目的 | 命令 | 阶段 |
|---|---|---|
| 选择分配器 | `cc -mbackend=native -ra=local t.c` | M4 起 |
| 全局分配 | `cc -mbackend=native -ra=linear t.c` / `-ra=greedy-lite t.c` | M5 起 |
| 自动（默认） | `cc -mbackend=native t.c`（等价 `-ra=auto`：M4 阶段=local；M5 起 `auto`=`greedy-lite`） | M4+ |
| 回退开关 | `cc -mbackend=llc t.c`（现行为，逐步降级为诊断用途；RA-3 验收通过前它是每条差分命令的对照臂） | 全程 |
| 指标输出 | `cc -mbackend=native -ra=greedy-lite --ra-stats t.c` | M4 起 |
| 决策 trace | `cc -mbackend=native -ra=greedy-lite --ra-trace t.c`（§8） | M5 |

设计约定：`-ra=` 的取值集合在 M4 冻结为 `local|auto`，M5 追加 `linear|greedy-lite`，
之后不再改名（差分脚本按名锁定）。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵（吸收旧素材 §6）

| # | 场景 | 级别 | 输入要点 | 预期 |
|---|---|---|---|---|
| T1 | 直线代码 | RA-1 | 单块、≤15 个同时活跃标量 | 每值常驻寄存器，无 spill；`--ra-stats` spills=0 |
| T2 | 两地址修复后分配 | RA-1/2/3 | `x += y` 链（tied 链） | tied 对同寄存器；Verifier 断言通过；执行正确 |
| T3 | 块内压力溢出 | RA-1 | 单块 >15 个同时活跃值 | LRU 溢出形态：def 后 store、use 前 load；结果正确 |
| T4 | 跨块值 | RA-1 | 循环累加器 | 每块边界 store/reload；差分一致 |
| T5 | 区间过期回收 | RA-2 | 先后互不重叠的两组值（>15 个） | 前组寄存器被回收复用；spills=0 |
| T6 | 线性扫描溢出选择 | RA-2 | 长寿命 + 短寿命区间混合竞争 | 牺牲者按权重/终点选择；`--ra-stats` 记录牺牲者 |
| T7 | 逐出生效 | RA-3 | 低权值先占、高权值后到 | 后者逐出前者（evicted>0），结果正确 |
| T8 | 逐出乒乓护栏（T-EVICT） | RA-3 | 构造 A/B 权重交替领先 | depth≥2 强制溢出，编译终止，无死循环 |
| T9 | 常量 remat | RA-3 | 大跨度使用的常量 | use 点重发 `mov imm`；无栈槽 |
| T10 | 跨 call 偏好（T-CALL） | RA-3 | 跨 call 活跃 + call 前后均用 | 跨 call 值落 callee-saved；`--ra-stats` 跨 call 计数 |
| T11 | 100+ 并发活跃（压力） | RA-2/3 | 组合生成 100+ 活跃标量变量（固定种子） | 正确 + 可复现（同输入两次输出逐字节一致） |
| T12 | 全语料差分（门禁） | 全部 | 语料全集 × {bcc 各级, `llc -O0`} | 程序输出 100% 一致 |

### 7.2 单元 fixtures（构造 MI 场景）

单元测试直接以 MI 序列构造函数（绕过指令选择），断言分配/溢出代码形态：

```cpp
// tests/unittest/mi/ra_greedy_lite_test.cc（规划骨架）
namespace bcc {
namespace {
using namespace bcc::mi;

MI 场景构造辅助：BuildFn({ "v0 = MOV64ri 1", "call @clobber", "v1 = ADD64rr v0, v0",
                           "RET64 v1" })，MRI 由构造器填充。

TEST(Ra3, EvictsLowerWeight) {                    // 对应 T7
  auto fn = BuildFn(/*低权直译值占 rax…*/);
  auto intervals = ComputeLiveIntervals(*fn);     // liveness 篇算法对象
  RA3GreedyLite ra;
  VirtRegMap vrm;
  ASSERT_TRUE(ra.Allocate(*fn, fn.MRI(), intervals, vrm));
  EXPECT_GT(ra.TakeStats().evicted, 0u);
  EXPECT_EQ(vrm.GetPhys(/*高权 vreg*/), /*期望 preg*/);
}

TEST(Ra3, DepthGuardForcesSpill) {                // T8：互逐对
  auto fn = BuildPongPair();                       // 两个等权互斥区间
  RA3GreedyLite ra; VirtRegMap vrm;
  ASSERT_TRUE(ra.Allocate(*fn, fn.MRI(), ComputeLiveIntervals(*fn), vrm));
  EXPECT_GT(ra.TakeStats().forced_spills, 0u);     // depth>=2 强制溢出发生
}
}  // namespace
}  // namespace bcc
```

区间层属性测试（与 [liveness-and-coalescing.md](liveness-and-coalescing.md) §7 共用
生成器）：每个 def 都落在某段内、每个 use 都在某段内（旧素材 §6 的性质测试）。

### 7.3 差分与门禁

| 防线 | 做法 | 门禁 |
|---|---|---|
| 差分执行（硬门禁） | 每条语料 × {RA-1, RA-2, RA-3, `llc -O0`} 四臂执行比对（execution oracle） | 100% 一致，任一失配即合入阻断 |
| 目标代码尺寸 | `.text` 字节数对 `llc -O0` | M4：≤3×；M6 收敛目标 ≤2× |
| 溢出率 | `--ra-stats`：spilled_vregs / total_vregs | RA-2 < 5%（标量语料）；RA-3 ≤ RA-2（严格不劣化） |
| 动态指令数 | 内核样例执行计数 | RA-3 ≤ 1.5× `llc -O0` |
| 确定性 | 同输入重复编译 | 输出逐字节一致（固定种子语料必需） |
| ABI 互操作 | bcc `.o` 链接 gcc/glibc 产物执行 | M4 起 ABI 套件全绿 |

### 7.4 自动化集成

- 单元：`tests/unittest/mi/ra_*_test.cc` 进 `bcc_mi_test`（gtest_discover_tests →
  ctest），沿用现有 643 绿基线的接入方式。
- 差分：`tests/differential/` 脚本四臂并行；`--ra-stats` 结果写入指标 CSV（路线图
  M5 的 metrics harness 输出），里程碑验收报告直接引用。

---

## 8. 可观测性设计（Observability）

### 8.1 统计键（`--ra-stats` 输出；命名与 LLVM `-stats` 可对照）

| 键 | RA-1/2/3 | 含义 | LLVM 对照 |
|---|---|---|---|
| `vregs_total` / `vregs_assigned` / `vregs_spilled` | 全部 | 区间总数/分到寄存器/溢出 | RAFast 无、greedy 无同名键，由差值口径对齐 |
| `spill_stores` / `spill_loads` | 全部 | 插入的溢出 store/load | `regallocfast-NumStores/NumLoads`（`RegAllocFast.cpp:66-67`） |
| `evicted` | RA-3 | 逐出次数 | `regalloc-NumEvicted`（`RegAllocGreedy.cpp:86`） |
| `forced_spills` | RA-3 | depth≥2 强制溢出次数 | bcc 特有（LLVM cascade 强制溢出无独立计数） |
| `remats` | RA-3 | 重物化次数 | LLVM 无独立 STATISTIC（`-debug-only=regalloc` 观测） |
| `cross_call_csr` | RA-3 | 跨 call 区间落 CSR 的次数 | bcc 特有（R4 观测） |
| `copies_deleted` | 重写器 | 恒等 COPY 删除数 | `regallocfast-NumCoalesced` 对位 |

输出格式对齐现有 `bcc-cc1 -stats` 风格：`键名  数值  (说明)`。

### 8.2 决策 trace（`--ra-trace`）

RA-3 逐区间一行，字段与 LLVM `-debug-only=regalloc` 的打印点对应（出队、hint、
evicting+depth、remat、spill）：

```text
ra-greedy-lite: v7 w=312 hint=rax -> assigned rax
ra-greedy-lite: v9 w=896 evicted [v3@rcx w=110] depth[v3]=1
ra-greedy-lite: v3 w=110 depth=2 -> forced spill (slot 4)
ra-greedy-lite: v12 w=64 remat const -> no reg consumed
```

### 8.3 验收用途

- 差分脚本把 `--ra-stats` 数值并入指标 CSV（§7.4），溢出率与逐出/强制溢出计数是
  M5 验收的直接证据；
- T8/T11 用例必须附 trace 片段，证明护栏与压力路径真正被执行过。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 里程碑 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|---|
| K1 `MachineRegisterInfo` + `VirtRegMap` + 接口骨架 | M4 | machine-ir 数据模型 | §4.1/§4.3/§4.6 | 单元覆盖 dense id、预着色标志、tied 查询 |
| K2 RA-1 块局部分配 | M4 | K1 | `ra_local.cc`（~300 行） | T1/T3/T4 通过；RA-1 单元全绿 |
| K3 重写器（含 kill/dead、溢出访存） | M4 | K2 | `virt_reg_rewrite.cc` | T2 通过；恒等 COPY 删除有专测 |
| K4 PEI-lite 最小集（rbp 帧、CSR push/pop、FI 替换） | M4 | K3 | frame-lowering 篇对应实现 | 全语料 `-mbackend=native` 零行为差异 vs `llc` 路径；目标代码 ≤3× `llc -O0`；输出确定 |
| K5 区间消费接口 + `SpillWeight` | M5 | liveness 篇区间计算 | `live_intervals.hh`、`spill_weight.hh` | 性质测试（def/use 覆盖）全绿 |
| K6 RA-2 线性扫描 | M5 | K5 | `ra_linear_scan.cc`（~300 行） | T5/T6/T11 通过；溢出率 <5%（标量语料） |
| K7 RA-3 greedy-lite | M5 | K6 | `ra_greedy_lite.cc`（~600 行） | T7–T11 通过；RA-3 ≤ RA-2 溢出率；内核动态指令数 ≤1.5× `llc -O0` |
| K8 `-ra=`/`--ra-stats`/`--ra-trace` CLI | M4（local）/M5（全量） | K2/K7 | 选项接入 + 指标 CSV | §6 命令全部可用；`-mbackend=llc` 回退保持 |
| K9 差分脚本四臂化 + 压力语料 | M5 | K8 | `tests/differential/` 扩展 | 四臂 100% 一致；T11 固定种子可复现 |

**完成定义（逐级）**：

1. **M4（RA-1）**：K1–K4、K8(local) 完成；整语料（含 hosted tests）`-mbackend=native`
   端到端执行与 `llc` 路径零行为差异；目标代码 ≤3×；首个"无 `llc` 全原生 TU"达成。
2. **M5（RA-2→RA-3）**：K5–K9 完成；RA-2 溢出率 <5%、RA-3 ≤ RA-2、内核动态指令数
   ≤1.5× `llc -O0`；`auto` 档默认切到 `greedy-lite`；T8/T11 的 trace 与统计作为验收
   附件；此后 `-mbackend=llc` 转为诊断对照开关。
3. **全程**：每任务合入时 gtest 全绿（现有 643 用例 + 新增 RA 用例）；确定性要求
   （同输入逐字节同输出）在任何阶段不被放宽。

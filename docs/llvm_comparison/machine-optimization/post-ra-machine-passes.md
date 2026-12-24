# LLVM 机器级优化 pass 全景（Machine Optimization Passes）

> LLVM 在指令选择之后、MC 发射之前运行的机器级优化管线全景：pre-RA 的 SSA 形式机器优化
> （`addMachineSSAOptimization`）、RA 之后的清理与改写（`addMachineLateOptimization` 等）、
> 以及按概率的块布局（`MachineBlockPlacement`）。本文档逐 pass 给出目标、算法要点、关键
> 类与函数和管线位置（全部逐个打开 `llvm/lib/CodeGen/` 源文件核实，行号对准 LLVM
> `/home/gc/llvm-project`，24.0.0git，本地构建 `build/bin/clang-24`），X86 目标作为实例，
> 末尾给出 bcc 的取舍：M6 只取 CopyProp-lite、BranchFolder-lite、窥孔三件，其余逐条说明
> 不做的理由。bcc 基线：`main` 分支（5962468 之后），窥孔的主体设计见
> [bcc-machine-peephole.md](bcc-machine-peephole.md)。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（LLVM 全景分析 + bcc 设计稿） |
> | LLVM 参照 | `llvm/lib/CodeGen/TargetPassConfig.cpp`；`llvm/lib/CodeGen/{TailDuplication,TailDuplicator,OptimizePHIs,StackColoring,LocalStackSlotAllocation,DeadMachineInstructionElim,MachineLICM,MachineCSE,MachineSink,PeepholeOptimizer}.cpp`；`llvm/lib/CodeGen/{MachineCopyPropagation,MachineLateInstrsCleanup,RenameIndependentSubregs,ExpandPostRAPseudos,BranchRelaxation,ImplicitNullChecks,IfConversion,EarlyIfConversion,BranchFolding,MachineCombiner,MachineBlockPlacement,ExecutionDomainFix,BreakFalseDeps}.cpp`；`llvm/lib/Target/X86/{X86ExpandPseudo,X86FixupSetCC,X86OptimizeLEAs}.cpp`；`llvm/include/llvm/CodeGen/TargetInstrInfo.h` |
> | 依赖 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（MIR 数据模型）、[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)（bcc 管线总图）、[../register-allocation/liveness-and-coalescing.md](../register-allocation/liveness-and-coalescing.md)（copy 的来源）、[../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)（PEI 上下文） |
> | 被依赖 | [bcc-machine-peephole.md](bcc-machine-peephole.md)（窥孔的 LLVM 对照基准）、[../instruction-scheduling/bcc-post-ra-scheduler.md](../instruction-scheduling/bcc-post-ra-scheduler.md)（相邻 pass 背景） |
> | 优先级 | P2 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

机器级优化是"指令已经成形、寄存器尚虚拟或刚落实"这个窗口里的清理与改写层。LLVM 把它
组织成三段，按 `MachineFunction` 的属性（SSA/无虚拟寄存器）而不是按抽象层划分：

1. **pre-RA SSA 段**（`TargetPassConfig::addMachineSSAOptimization`，
   `TargetPassConfig.cpp:1182`）：MIR 仍是 SSA 形式（vreg 单定义、`PHI` 未消除），
   可以安全地做跨块 CSE/LICM/sinking——这些变换需要"值等价"与"支配"这两个 SSA 才有的
   判据。pass 顺序固定为：`EarlyTailDuplicate → OptimizePHIs → StackColoring →
   LocalStackSlotAllocation → DeadMachineInstructionElim → addILPOpts（目标钩子）→
   EarlyMachineLICM → MachineCSE → MachineSinking → PeepholeOptimizer →
   DeadMachineInstructionElim`（`:1184-1217`）。仅 `getOptLevel() != None` 时运行
   （`:987-988`）。
2. **RA 及其紧耦合段**（`addOptimizedRegAlloc`，`:1336`）：属 B3 范围，但其尾部两步
   ——`StackSlotColoring`（`:1376`，spill 槽合并）与 `MachineCopyPropagation`（`:1384`）、
   `MachineLICM`（`:1389`，post-RA 变体，提升 reload/remat）——是机器优化的延续。
3. **post-RA 与布局段**（`addMachinePasses` 的后半，`:1029-1076`）：物理寄存器定型、
   PEI 落帧（B4）之后，`addMachineLateOptimization`（`:1397`）做最后的指令清理
   （`MachineLateInstrsCleanup → BranchFolderPass → TailDuplicate → MachineCopyPropagation`），
   然后 `ExpandPostRAPseudos`（`:1052`）展开剩余伪指令、可选 `ImplicitNullChecks`
   （`:1057-1058`）、post-RA 调度（`:1063-1069`，B2 范围）、`MachineBlockPlacement`
   （`:1076`），最后是目标 `addPreEmitPass`/`addPreEmitPass2` 钩子（`:1084`/`:1176`）。

对 bcc 的意义：这三段里**只有 post-RA 段的三个子集进入 M6**（copy 传播、返回块尾部合并、
窥孔）。pre-RA SSA 段解决的冗余在 bcc 的形态下主要来自 IR 级（中端 M1 已覆盖）与 ISel
展开（bcc 选择器模式少）；布局段需要轮廓数据，bcc 无轮廓。判据不是"LLVM 有没有"，而是
"bcc 的目标代码形态上有没有可测收益"——这正是 P2 的排序逻辑（README §1）。

## 2. LLVM 实现分析（LLVM Implementation）

以下每个 pass 的类名、主方法名与行号均逐一打开源文件核实；"管线位置"给出
`TargetPassConfig.cpp` 的精确调用行。

### 2.1 pre-RA SSA 段（`addMachineSSAOptimization`，`TargetPassConfig.cpp:1182`）

#### EarlyTailDuplicate（`TailDuplication.cpp` + `TailDuplicator.cpp`）

- **目标**：把"以无条件分支结尾的小块"复制进其前驱的尾部，消掉动态执行的分支；
  pre-RA 变体（`EarlyTailDuplicateLegacy`，`TailDuplication.cpp:61`）在 SSA 期做，
  为后续优化（如调度/布局）提前解分支因子。
- **算法要点**：判据在 `TailDuplicator::shouldTailDuplicate`（`TailDuplicator.cpp:532`）——
  非 LayoutMode 下可直落的块不复制；自环（单块循环）不复制；复制条数上限取
  `-tail-dup-size`（默认 2，`CodeGenOptions.td:613`），尺寸优化下强制 1；块尾是
  indirect branch 且 pre-RA 时上限放宽到 `-tail-dup-indirect-size`（默认 20）；
  post-RA 遇 computed goto 时上限至少 10（把早期解因子过的解释器跳转表还原，
  `TailDuplicator.cpp:587-588`）。复制后用 `MachineSSAUpdater` 重写跨块使用，
  并顺手消掉复制引入的单使用 copy（`TailDuplicator.cpp` 尾部 `replaceRegWith` 清理）。
- **关键类与函数**：`TailDuplicateBaseLegacy`（`:36`）/`TailDuplicateLegacy`（`:55`）/
  `EarlyTailDuplicateLegacy`（`:61`），入口 `runOnMachineFunction`（`:84`）；
  引擎在 `TailDuplicator`（`TailDuplicator.cpp`：`tailDuplicateBlocks :244`）。
- **管线位置**：`addMachineSSAOptimization` 第一步（`TargetPassConfig.cpp:1184`）；
  post-RA 变体在 `addMachineLateOptimization`（`:1409`，受 `!requiresStructuredCFG()` 门控）。

#### OptimizePHIs（`OptimizePHIs.cpp`）

- **目标**：利用 DAG legalization 产生的特殊 phi 形态（文件头注释 `:9-10`）：识别
  "phi 环中所有 phi 都引用同一个值"的循环，把整个环替换为普通 copy；删除死的 phi 环。
- **算法要点**：`IsSingleValuePHICycle`（`:108`）从单个 phi 出发沿操作数追踪，若环内
  phi 的非自身入边都指向同一个寄存器，则该环可替换——PHI 变 `COPY`，为 coalescer
  （B3）创造合并机会；`IsDeadPHICycle` 处理无使用环（先删死环可能让更多指令死亡，
  故排在 DCE 之前，见 `TargetPassConfig.cpp:1186-1188` 注释）。
- **关键类与函数**：`OptimizePHIs`（`run :89`）、`OptimizePHIsLegacy`（`:51`）；
  统计 `NumPHICycles`/`NumDeadPHICycles`。
- **管线位置**：`:1188`。

#### StackColoring（`StackColoring.cpp`）

- **目标**：依据 `LIFETIME_START`/`LIFETIME_END` 生存期标记合并不相交的栈对象，缩小
  栈帧（文件头注释 `:9-13`）。注意它合并的是 alloca 类栈对象，与合并 spill 槽的
  `StackSlotColoring`（B3 段，`:1376`）是两个 pass。
- **算法要点**：从生存期标记构造每个栈对象的活跃区间（位向量），做图着色式合并；
  合并后删除标记本身。与 B4 的交叉：bcc 的 PEI-lite 固定帧布局下，栈对象合并是
  `../frame-lowering/prologue-epilogue-and-stack-frame.md` 的后续候选，不在 B5。
- **关键类与函数**：`StackColoringLegacy`（`:482`，`runOnMachineFunction :1160`）、
  `StackColoring::run`（`:1180`）。
- **管线位置**：`:1192`。

#### LocalStackSlotAllocation（`LocalStackSlotAllocation.cpp`）

- **目标**：把局部 frame index 相互相对地分配到栈槽，并在目标估计帧基址寻址可能越界
  时分配额外基址寄存器（文件头注释 `:9-12`）——让 x86 的 `[rbp±disp8]` 短编码尽可能可用。
- **算法要点**：收集同一块内对 frame index 的引用（`FrameRef`，含局部偏移），按相对
  距离打包成分配块；统计量 `NumAllocations`/`NumBaseRegisters`/`NumReplacements`
  （`:46-48`）。`-O0` 也运行（`TargetPassConfig.cpp:992`），是唯一两处出现的段。
- **关键类与函数**：`LocalStackSlotPass`（`:100`，`runOnMachineFunction :106`）。
- **管线位置**：`:1196`（O1+）与 `:992`（O0 替代整个 SSA 优化段）。

#### DeadMachineInstructionElim（`DeadMachineInstructionElim.cpp`）

- **目标**：删除"定义无使用且无副作用"的机器指令；机器级的 trivial-DCE。管线里出现
  两次：SSA 段开头（清掉 ISel 残留，注释指出唯一已知例外是尾调用参数形态，
  `TargetPassConfig.cpp:1198-1201`）与窥孔之后（清理改写产生的死代码，`:1215-1217`）。
- **算法要点**：`DeadMachineInstructionElimImpl::runImpl`（`:85`）迭代到不动点
  （`NeedAnotherIteration`）；判定靠 `MachineInstr` 的 use 链与 `hasUnmodeledSideEffects`
  类谓词（物理寄存器活跃性经 `LivePhysRegs` 处理）；要求 SSA 属性。
- **关键类与函数**：`DeadMachineInstructionElim`（`:44`）。
- **管线位置**：`:1202` 与 `:1217`。

#### addILPOpts 钩子与 EarlyMachineLICM（`MachineLICM.cpp`）

- **目标**：`addILPOpts()`（`:1207`）是目标插入 ILP 类 pass（如 if-conversion）的钩子；
  `EarlyMachineLICM` 是 `MachineLICM` 的 SSA 期变体（`MachineLICM.cpp:293`），把循环
  不变量提升出循环体（文件头注释 `:9-15`：只处理 ISel 前不可见的简单形态，不是
  IR 级 LICM 的替代）。
- **算法要点**：不变性判定 `IsLoopInvariantInst`（`:1105`，委托 `MachineLoop::isLoopInvariant`），
  收益判定 `IsProfitableToHoist`（`:1251`，寄存器压力与重物化：`isTriviallyReMaterializable`
  `:1283`）；load 只有 `isDereferenceableInvariantLoad` 才可提升（`:1514`/`:1570`）。
  post-RA 变体 `MachineLICM`（`:287`）在 RA 段末尾运行（`TargetPassConfig.cpp:1389`），
  提升的是 reload/remat。
- **关键类与函数**：`MachineLICMBase`（`:265`）、`MachineLICM`（`:287`）、
  `EarlyMachineLICM`（`:293`）、入口 `runOnMachineFunction`（`:325`）。
- **管线位置**：`:1209`（Early 变体）、`:1389`（post-RA 变体）。

#### MachineCSE（`MachineCSE.cpp`）

- **目标**：机器级公共子表达式消除，基于作用域哈希表（值编号），必须在 SSA 形式运行
  （文件头注释 `:9-11`；`getRequiredProperties` 要求 `IsSSA`，`:145-146`）。
- **算法要点**：
  - **等价判据**：`ScopedHashTable<MachineInstr*, unsigned, MachineInstrExpressionTrait>`
    （`:86-95`）——`MachineInstrExpressionTrait` 用 `MachineInstr::isIdenticalTo`
    （`MachineInstr.h:1318`，`IgnoreVRegDefs` 语义见 `MachineInstr.h:2183`）对操作数做
    逐位相等比较：操作码相同、操作数（寄存器/立即数）相同、目标描述属性相同；vreg
    定义号不参与比较。
  - **候选判据 `isCSECandidate`**（`:392`）：排除位置类/PHI/implicit-def/kill/inline-asm/
    debug/fakeUse 与一切 copy 类；排除 `mayStore || isCall || isTerminator ||
    mayRaiseFPException || hasUnmodeledSideEffects`（`:403-405`）；load 仅当
    `isDereferenceableInvariantLoad`（`:411`，这是内存依赖的核心判据：非常量加载
    不可 CSE）；`LOAD_STACK_GUARD` 排除（`:420`）。
  - **收益判据 `isProfitableToCSE`**（`:429`）：`machine-cse-aggressive` 直通；否则三
    启发式——①`isAsCheapAsAMove` 的廉价指令若公共子不在本块或直接前驱则放弃（防
    压力上升）；②结果只被 copy 使用的无 vreg 输入指令不 CSE；③公共子被 PHI 使用时
    仅在同块复用。
  - **附加机制**：CSE 前先做平凡 copy 传播（`PerformTrivialCopyPropagation :165`）扩大
    命中；不可交换的指令尝试 `TII->commuteInstruction` 再查一次表；物理寄存器 def/use
    经 `PhysRegDefsReach` 验证不被中间指令破坏；部分冗余走 PRE（`ProcessBlockPRE :828`）。
- **关键类与函数**：`MachineCSELegacy`（`:130`）、`run`（`:944`）、`ProcessBlockCSE`
  （`:520`）。
- **管线位置**：`:1210`。

#### MachineSinking（`MachineSink.cpp`）

- **目标**：把指令移动到其后继块，使其不在不需要结果的路径上执行（文件头注释 `:9-10`）。
- **算法要点**：下沉判据两条——合法性：`AllUsesDominatedByBlock`（`:589`）要求寄存器的
  全部使用都在目标块（或其支配块）内，本块内即用即死的不动；收益：
  `isProfitableToSinkTo`（`:1199`）结合块频率与临界边拆分（含 `hasStoreBetween :186`
  防止跨 store 下沉 load）。post-RA 变体 `PostRAMachineSinkingLegacy`（`:2016`，
  要求 `NoVRegs` 属性 `:2029-2030`）在 PEI 前运行（`:1038`），其实现只下沉
  "本块内已无使用、后继块紧邻使用"的 copy（`PostRAMachineSinkingImpl::tryToSinkCopy`
  的文件内注释，`MachineSink.cpp:2008-2009`）。
- **关键类与函数**：`MachineSinking`（`:87`）、`MachineSinkingLegacy`（`:250`）、
  `PostRAMachineSinkingLegacy`（`:2016`）。
- **管线位置**：`:1212`（SSA 版）、`:1038`（post-RA 版）。

#### PeepholeOptimizer（`PeepholeOptimizer.cpp`）

- **目标**：机器级窥孔，文件头注释（`:9-66`）列出四个族：①扩展优化（sign/zero-extend
  改写为结果子寄存器引用）；②比较优化（`sub`+`cmp` 复用同一 flag，消掉 `cmp`）；
  ③load 折叠（把可折叠的 load 并入后续指令的寻址）；④copy/bitcast 改写（消除跨
  寄存器库 copy 链）。
- **算法要点**：③的判据 `isLoadFoldable`（`:471`）：load 到 vreg 且该 vreg 单使用——
  用 `TII->optimizeLoadInstr`（调用点 `:1433`，`foldLoadInto :1427`）让目标尝试把 load
  并入使用者的寻址操作数；②委托 `TII->optimizeCompareInstr`（`:943`，接口声明
  `TargetInstrInfo.h:1899`；X86 实现做比较删除与 SUB→CMP 形态改写，
  `X86InstrInfo.cpp:5435`，机制对照见 `bcc-machine-peephole.md` §2.2 R3 行）；
  ④用一组 `Rewriter`（`CopyRewriter :168`、`UncoalescableRewriter :199`、
  `InsertSubregRewriter :238`、`ExtractSubregRewriter :288`、`RegSequenceRewriter :350`）
  重写 copy 链的源。要求 SSA 属性（`:558-559`）。
- **关键类与函数**：`PeepholeOptimizerLegacy`（`:541`）、`run`（`:1742`）、
  `optimizeExtInstr`（`:763`）、`optimizeCmpInstr`（`:930`）。
- **管线位置**：`:1214`（pre-RA SSA；bcc 的对应物放在 RA 后，见 §3.2）。

**SSA 段的顺序不变式**（`addMachineSSAOptimization` 的注释即设计说明，均已核实）：
`OptimizePHIs` 排在 DCE 之前——"删掉死 phi 环可能让更多指令死亡"
（`TargetPassConfig.cpp:1186-1187`）；`addILPOpts` 放在 DCE 之后、LICM/CSE 之前——
目标插入的 if-conversion 类 pass 需要支配树与循环信息，与 LICM/CSE 同级
（`:1204-1206`）；`PeepholeOptimizer` 之后立刻补一遍 `DeadMachineInstructionElim`——
"清理窥孔改写产生的死代码"（`:1215-1216`）。这三条顺序不变式是 bcc 单点窥孔
（`bcc-machine-peephole.md` §3.3 的"改写后死清理"步骤）的直接蓝本。

### 2.2 RA 后段（`addMachineLateOptimization` 及相邻）

#### MachineCopyPropagation（`MachineCopyPropagation.cpp`）

- **目标**：copy 转发与冗余 copy 删除——coalescer 消不掉的 `COPY` 残余：向前传播
  （用 copy 源替换后续使用）、向后传播、删除成为无用的 copy；顺带删除 spill 引入的
  冗余 reload 型 copy（`eliminateSpillageCopies`）。
- **算法要点**：`CopyTracker` 按物理寄存器追踪当前可见的 copy；`forwardUses`（`:824`）
  对每条指令的寄存器操作数查追踪表改写源；`eraseIfRedundant` 删除与既有 copy 完全
  相同的重复 copy；`isNopCopy`（`:615`）处理子寄存器恒等；安全红线
  `isNeverRedundant`——保留寄存器（如 sparc g0）与 `FrameSetup/FrameDestroy` 标记的
  帧指令不删。要求 `NoVRegs` 属性（`:559-560`），故只在 RA 后有意义。管线中运行两次
  （`:1384`、`:1412`）。
- **关键类与函数**：`MachineCopyPropagationLegacy`（`:543`）、`run`（`:1617`）、
  `forwardUses`（`:824`）；后向传播入口 `backwardCopyPropagateBlock`（copy 定义侧
  下移，用使用者的源重写 copy 定义），spill 链清理 `eliminateSpillageCopies`
  （统计 `SpillageChainsLength`/`NumSpillageChains`，`:87-88`）。
- **管线位置**：`addOptimizedRegAlloc` 末段 `:1384` 与 `addMachineLateOptimization`
  末段 `:1412`——前者与 RA 期折叠决策交互（`addPostRewrite` 钩子 `:1380` 之后再跑），
  后者是 PEI 之后"最后一遍"的兜底（PEI 引入的帧 copy 也在其视野内，但
  `FrameSetup/FrameDestroy` 标记的保护仍生效）。bcc 的 CopyProp-lite 只取前向传播
  与重复删除两个子集（§3.2 A2）。

#### MachineLateInstrsCleanup（`MachineLateInstrsCleanup.cpp`）

- **目标**：删除同寄存器上重复的立即数/地址加载（文件头注释 `:9-16`）——重物化
  （remat）与 frame index 消除产生的寻址锚点常常重复；spill 槽 reload（不与 IR 值
  别名）也可提前复用。
- **算法要点**：按块序维护 `Reg2MIMap`（`:53`）：寄存器 → 其最近的一次等价定义；
  中间出现该寄存器的任何改写即失效。统计 `NumRemoved`/`NumSpillSlotReloadsRemoved`。
- **关键类与函数**：`MachineLateInstrsCleanup`（`run :120`）、
  `MachineLateInstrsCleanupLegacy`（`:75`）。
- **管线位置**：`addMachineLateOptimization` 第一步（`:1399`）。

#### BranchFolder（`BranchFolding.cpp`）——分支转发 + 尾部合并

- **目标**：文件头注释（`:9-14`）：把"分支到无条件分支"转发为直接分支（branch
  forwarding），删除因此死亡的 MBB；同一过程做公共尾部的合并（tail merging）。
- **算法要点**：
  - 尾部合并判据 `ProfitableToMerge`（`:622`）：两块从末尾向前逐条 `isIdenticalTo`
    比较（`ComputeCommonTailLength :393`）；公共尾长 `EffectiveTailLen >= 
    MinCommonTailLength` 才合并（`:719`）；不同 EH scope 的块永不合并；前驱数超过
    `-tail-merge-threshold`（默认 150）不再合并。合并后公共尾只剩一份，各前驱改为
    分支过去。
  - 分支转发在 `OptimizeBlock`（`:1414`）：`analyzeBranch`（`TargetInstrInfo.h:753`）
    解析块尾条件；无条件链、反向条件（`jcc L; jmp M` 且 L 直落 M）等形态被改写。
  - 公共代码提升（hoisting）：多个前驱共有的同款指令序列提升到公共前驱，
    统计 `NumHoist`（`:72`），开关 `-branch-folder-hoist-common-code`
    （`CodeGenOptions.td:41-42`）。
  - 迭代到不动点：`OptimizeBranches`（`:1295`）循环调用（`:243`）。
  - 要求 RA 之后运行（文件头注释 `:13-14`：不能处理 SSA）。
- **关键类与函数**：`BranchFolderLegacy`（`:81`）；统计
  `NumDeadBlocks`/`NumBranchOpts`/`NumTailMerge`/`NumHoist`（`:69-72`）。
- **管线位置**：`:1402`；bcc 只取"返回块尾部合并"子集（§3.2）。

#### TailDuplicate（post-RA 变体，`TailDuplication.cpp`）

- 见 §2.1；post-RA 版在 `:1409`（`!requiresStructuredCFG()` 门控，注释 `:1405-1407`
  指出对结构化 CFG 目标会增大体积且可能使 CFG 不可归约）。computed-goto 块的
  上限放宽到 10（`TailDuplicator.cpp:578-588`，注释与判断）是它 post-RA 的主要收益场景
  （把 tail-merge 解过的解释器跳转重新展开）。

#### RenameIndependentSubregs（`RenameIndependentSubregs.cpp`）

- **目标**：一个 vreg 的不同 subreg 从不同时活跃时，拆成独立 vreg（文件头注释示例
  `:9-30`），提高 RA 质量、避免调度错误拆分连通分量（`TargetPassConfig.cpp:1363-1365`
  注释）。bcc 无 subreg 建模，不适用。
- **关键类与函数**：`RenameIndependentSubregs`（`run :433`）、
  `RenameIndependentSubregsLegacy`（`:96`）。**管线位置**：RA 序列中 coalescer 之后
  （`:1366`）。

#### ExpandPostRAPseudos（`ExpandPostRAPseudos.cpp`）

- **目标**：文件头注释（`:9-11`）：RA 后展开 `COPY` 与 `SUBREG_TO_REG` 伪指令。
  目标专属伪指令（x86：`RET` 展开在 `X86ExpandPseudo.cpp:427`，尾调用
  `TCRETURN*` 形态在 `:277-286` 等）由目标在 `addPreSched2` 钩子展开
  （`X86TargetMachine.cpp:544`）。与 `../machine-ir/machine-ir-data-model.md`
  的伪指令生命周期直接对应。
- **关键类与函数**：`ExpandPostRA`（`run :122`）、`ExpandPostRALegacy`（`:41`）。
- **管线位置**：`:1052`（通用）；x86 专属展开在 `addPreSched2`（`X86TargetMachine.cpp:544`，
  钩子调用点 `TargetPassConfig.cpp:1055`）。

#### BranchRelaxation（`BranchRelaxation.cpp`）

- **目标**：长分支松弛：计算每块的字节偏移/大小（`BasicBlockInfo`），超出短分支
  disp8 范围的分支改写为长形式，必要时拆块插入跳板（统计 `NumSplit`/
  `NumConditionalRelaxed`/`NumUnconditionalRelaxed`）。
- **关键类与函数**：`BranchRelaxation`（`run :781`）、`BranchRelaxationLegacy`（`:127`）。
- **管线位置**：**不在通用管线**——由目标在 `addPreEmitPass2` 钩子添加
  （AArch64：`AArch64TargetMachine.cpp:805`；RISCV：`RISCVTargetMachine.cpp:523`；
  通用钩子调用点 `TargetPassConfig.cpp:1176`）。**x86 不使用它**：x86 的 jmp/jcc
  rel32→rel8 收缩交给 MC 层松弛（`machine_codegen.md` §1.2 的既述），bcc 的等价物
  已在汇编器层实现：`MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`，
  逐段扫描 `0xE9`/`0x0F 8x` 形式的 rel32 分支并收缩，跨对齐点保守保持 rel32，
  `RelaxSection` `src/as/mccontext.cc:54`）——这是 bcc 现有的唯一"机器级优化"，
  位于汇编器层而非编译器层（详见 `../mc-layer/bcc-assembler-vs-llvm-mc.md`）。

#### ImplicitNullChecks（`ImplicitNullChecks.cpp`，一段带过）

- **目标**：文件头注释（`:9-26`）：把显式空指针检查（`test %r10,%r10; je throw;
  movl (%r10),%esi`）折叠成 `faulting_load_op`——用页故障信号页机制替代分支，
  依赖运行时理解 `.fault_maps` 节；load/store/loadstore 三种形态。
- **关键类与函数**：`ImplicitNullChecksImpl::run`（`:306`）、
  `ImplicitNullChecksLegacy`（`:216`）。**管线位置**：`:1057-1058`（
  `Opts.enable_implicit_null_checks` 门控，默认关）。bcc 不做：需要运行时组件支撑。

#### IfConversion / EarlyIfConversion（`IfConversion.cpp` + `EarlyIfConversion.cpp`）

- **目标**：if 转化——用谓词化（条件执行）指令替代分支，消除块复制与分支预测失败。
  `EarlyIfConversion` 面向"谓词化指令不多、乱序执行"的目标（文件头注释 `:9-13`）：
  分支两侧指令投机执行，用 cmov 选择结果；`IfConversion` 是 post-RA 的传统变体。
- **算法要点**：`SSAIfConv::canConvertIf`（`EarlyIfConversion.cpp:441`）识别可转化的
  子 CFG 形状——triangle（单侧）与 diamond（双侧汇合）；`EarlyIfConverter::shouldConvertIf`
  （`:1127`）用关键路径预算与预测偏向决定收益（统计 `NumDataDependant`/
  `NumStronglyBiased`）；post-RA 版形状分类在 `IfConverterImpl::IfcvtKind`
  （`IfConversion.cpp:78-89`：`ICSimple`/`ICTriangle` 及变体/`ICDiamond`/
  `ICForkedDiamond`），收益委托目标钩子 `TII->isProfitableToIfCvt`
  （`IfConversion.cpp:244`/`:344`）。
- **关键类与函数**：`IfConverterLegacy`（`IfConversion.cpp:407`）、
  `EarlyIfConverterLegacy`（`EarlyIfConversion.cpp:800`）、`EarlyIfPredicator`
  （`:1459`，无 subreg 目标的谓词化变体）。
- **管线位置**：post-RA 版（`IfConverterLegacy`）由目标在 `addPreSched2` 类钩子插入
  （x86 未用）；Early 版由 `addILPOpts` 目标钩子插入——x86 在此加
  `EarlyIfConverterLegacyID`（`X86TargetMachine.cpp:487`；钩子调用点
  `TargetPassConfig.cpp:1207`）。
  bcc 不做：需要谓词化指令建模与预测收益模型（§3.2）。

#### MachineCombiner（`MachineCombiner.cpp`）

- **目标**：目标驱动的指令等价替换（机器级 InstCombine）：文件头注释（`:9-11`）——
  用机器 trace 度量保证替换不拉长关键路径或资源深度。
- **算法要点**：对候选根指令调 `TII->getMachineCombinerPatterns`
  （`MachineCombiner.cpp:605`；接口 `TargetInstrInfo.h:1330`；X86 实现
  `X86InstrInfo.cpp:10951`，浮点重结合等），对每个模式生成候选序列，用 trace
  关键路径/资源深度比较选优后替换。x86 上典型收益是 FMA 重结合与乘加变换。
- **关键类与函数**：`MachineCombinerImpl::combineInstructions`（`:539`）、
  `MachineCombinerLegacy`（`:104`）。**管线位置**：目标经 `addILPOpts` 钩子插入
  （x86：`X86TargetMachine.cpp:487-488`，受 `machine_combiner` 选项门控；
  AArch64：`AArch64TargetMachine.cpp:692`，`enable_mcr` 门控；钩子调用点
  `TargetPassConfig.cpp:1207`）；bcc 不做（`lea` 代数化简以窥孔规则替代，
  见 `bcc-machine-peephole.md` §2）。

### 2.3 布局段

#### MachineBlockPlacement（`MachineBlockPlacement.cpp`）

- **目标**：基本块布局——把更可能顺序执行的块序列相邻放置（文件头注释 `:9-23`）。
- **算法要点**：
  - **链式布局**：从最内层循环向外（`:20` 注释），把 CFG 允许（或高概率要求）的块
    合并成顺序 `BlockChain`；最后按拓扑序第一次遇到某链时整链输出。
  - **循环旋转**：`rotateLoop`（`:2439`，无轮廓时的启发式）/`rotateLoopWithProfile`
    （`:2527`，有轮廓时按概率旋转循环出口）。
  - **链构造入口** `buildCFGChains`（`:2815`）；入口 `run`（`:3450`）。
  - 概率来自 `MachineBranchProbabilityInfo`/`MachineBlockFrequencyInfo`（静态启发或
    PGO/FDO 轮廓；`addBlockPlacement` 里还可能先加载 FSDiscriminator 剖面，
    `TargetPassConfig.cpp:1423-1431`）。
- **关键类与函数**：`MachineBlockPlacementLegacy`（`:628`）；配套统计 pass
  `MachineBlockPlacementStatsLegacy`（`:3744`，`Opts.enable_block_placement_stats`）。
- **管线位置**：`:1076`（`addBlockPlacement` 定义 `:1422`，pass 添加 `:1432`）。
  bcc 不做：无轮廓数据，布局 = 选择序（既定策略，`machine_codegen.md` §3）。

### 2.4 X86 目标实例

- **`X86ExpandPseudo`（`X86ExpandPseudo.cpp`）**：目标伪指令展开——`RET`（`:427`）、
  尾调用 `TCRETURN*`（`:277-286`）等目标 pseudo 在此替换为真实指令序列。
  `X86ExpandPseudoImpl`（`:37`）、`expandMI`（`:268`）、`X86ExpandPseudoLegacy`（`:69`）。
  **管线位置**：`X86PassConfig::addPreSched2()`（`X86TargetMachine.cpp:542-545`，
  展开在 `:544`）——即通用 `ExpandPostRAPseudos`（`:1052`）之后、post-RA 调度之前。
  与 `../machine-ir/machine-ir-data-model.md` 的伪指令约定对照：bcc 的伪指令同样
  在发射前一处展开。
- **内存操作数折叠接口**：`TargetInstrInfo::foldMemoryOperand`
  （`TargetInstrInfo.h:1307`/`:1314`，"把栈槽 load/store 折叠进指定指令的操作数"），
  目标实现 `X86InstrInfo::foldMemoryOperandImpl`（`X86InstrInfo.cpp:7742`）与
  自定义路径 `foldMemoryOperandCustom`（`:7615`）。调用方主要是 RA 期 spill 折叠与
  `PeepholeOptimizer` 的 load 折叠（§2.1）。bcc 的等价物是窥孔/选择期的寻址折叠规则
  （`bcc-machine-peephole.md` R8 的另一面：折叠是"合"，本 phase 的规则是"拆与简"）。
- **`X86FixupSetCC`（`X86FixupSetCC.cpp`）**：文件头注释（`:9-24`）：ISel 对
  `(zext (setcc))` 只能选 `seta %al; movzbl %al,%eax`；本 pass 改写为
  `xor %eax,%eax; seta %al`（避免部分寄存器写停顿且编码更短），有 `setzua`（UINTR
  zero-upper）时更优。`X86FixupSetCCLegacy`（`:53`）。**管线位置**：
  `X86PassConfig::addPreRegAlloc()`（`X86TargetMachine.cpp:501-508`，本 pass 在 `:504`）。
  bcc 窥孔 R2（`setcc+movzx → setcc r32`）是同一优化位置的 RA 后简化版。
- **`X86OptimizeLEAs`（`X86OptimizeLEAs.cpp`）**：文件头注释（`:9-14`）：①同一块内
  仅位移不同的两条 LEA 删一条；②load/store 的地址计算替换为已有 LEA 的结果寄存器。
  `X86OptimizeLEAsImpl`（`:210`）、`X86OptimizeLEAsLegacy`（`:266`）。**管线位置**：
  同在 `addPreRegAlloc`（`X86TargetMachine.cpp:505`）。bcc 的 R8（`lea` 代数化简）
  是它的窄子集。
- **`ExecutionDomainFix` / `BreakFalseDeps` 一句带过**：SSE/AVX 执行域统一
  （`ExecutionDomainFixImpl`，`llvm/lib/CodeGen/ExecutionDomainFix.cpp`；注意该文件
  已从 x86 目标目录移入通用 CodeGen 目录）与部分寄存器假依赖断开（`BreakFalseDeps`，
  `llvm/lib/CodeGen/BreakFalseDeps.cpp:38`），二者挂在 `X86PassConfig::addPreEmitPass()`
  （`X86TargetMachine.cpp:550-551`）——归 B2 调度篇讨论
  （`../instruction-scheduling/llvm-scheduling-framework.md`），本文不展开。
- **`X86FixupLEAs`（`X86FixupLEAs.cpp`）一句带过**：慢 LEA→`add` 改写
  （`createX86FixupLEAsLegacyPass :250`），改写时以
  `registerDefIsDead(X86::EFLAGS, TRI)`（`:477`）检查 flag 死活——这一 EFLAGS 查询
  形态是 bcc 窥孔 R4/R8 判据（`bcc-machine-peephole.md` §4）的直接范例。

### 2.5 管线位置总图（`addMachinePasses` 精确调用点）

```text
TargetPassConfig::addMachinePasses()            # TargetPassConfig.cpp:983
│（O0 时仅 LocalStackSlotAllocation :992，跳过下面整个优化段）
├─ addMachineSSAOptimization()                  # :1182（仅 OptLevel != None :987）
│   ├─ EarlyTailDuplicateLegacyID               # :1184
│   ├─ OptimizePHIsLegacyID                     # :1188
│   ├─ StackColoringLegacyID                    # :1192
│   ├─ LocalStackSlotAllocationID               # :1196
│   ├─ DeadMachineInstructionElimID             # :1202
│   ├─ addILPOpts()（目标钩子：EarlyIfConversion 等）# :1207
│   ├─ EarlyMachineLICMID                       # :1209
│   ├─ MachineCSELegacyID                       # :1210
│   ├─ MachineSinkingLegacyID                   # :1212
│   ├─ PeepholeOptimizerLegacyID                # :1214
│   └─ DeadMachineInstructionElimID（again）    # :1217
├─ IPRA（createRegUsageInfoPropPass，可选）      # :995-996
├─ MachinePipeliner（可选）                      # :998-1000
├─ addPreRegAlloc()【x86: LiveRangeShrink :503 / X86FixupSetCC :504 /
│                X86OptimizeLEAs :505 …】        # :1003
├─ addOptimizedRegAlloc()                       # :1336（B3 主体）
│   ├─ DetectDeadLanes :1337 / InitUndef :1339 / ProcessImplicitDefs :1341
│   ├─ UnreachableMachineBlockElim :1346 / LiveIntervals :1354 / MachineLoopInfo :1357
│   ├─ PHIElimination :1358 / TwoAddressInstructionPass :1360 / RegisterCoalescer :1361
│   ├─ RenameIndependentSubregs :1366 / MachineScheduler（pre-RA）:1369
│   ├─ RAGreedy（createRegAllocPass）/ VirtRegRewriter :1307
│   ├─ StackSlotColoring :1376
│   ├─ addPostRewrite() :1380
│   ├─ MachineCopyPropagation :1384
│   └─ MachineLICM（post-RA）:1389
├─ addPostRegAlloc()                            # :1030
├─ PostRAMachineSinking :1038 / ShrinkWrap :1039
├─ PEI（createPrologEpilogInserterPass）         # :1044-1045（B4）
├─ addMachineLateOptimization()                 # :1397（B5 主场）
│   ├─ MachineLateInstrsCleanup                 # :1399
│   ├─ BranchFolderPass                         # :1402
│   ├─ TailDuplicateLegacy（!requiresStructuredCFG）# :1409
│   └─ MachineCopyPropagation（again）          # :1412
├─ ExpandPostRAPseudosID                        # :1052
├─ addPreSched2()【x86: X86ExpandPseudo :544（X86TargetMachine.cpp）】 # :1055
├─ ImplicitNullChecks（可选）                    # :1057-1058
├─ post-RA scheduler（PostMachineScheduler/PostRAScheduler） # :1063-1069（B2）
├─ addGCPasses()                                # :1072
├─ addBlockPlacement() → MachineBlockPlacement  # :1076（定义 :1422，pass :1432）
├─ addPreEmitPass()【x86: ExecutionDomainFix :550 / BreakFalseDeps :551 /
│              FixupBWInsts/FixupLEAs/FixupInstTuning…（X86TargetMachine.cpp:548-）】# :1084
├─ …（instrumentation/CFI/BB sections 等，:1093-1168）
└─ addPreEmitPass2()【AArch64/RISCV: BranchRelaxation（AArch64TargetMachine.cpp:805 /
    RISCVTargetMachine.cpp:523）；x86 无（交 MC 层松弛）】        # :1176
```

两点补充：其一，`-O0`（`CodeGenOptLevel::None`）时 §2.1/§2.2 的优化段整体跳过，只保留
`LocalStackSlotAllocation`（`:992`）与 PEI 等"形态必需"的 pass——这与 bcc 的立场一致
（优化是 `-O1` 的属性，不是管线的属性）。其二，pass 之间的衔接以 `MachineFunctionProperties`
为契约：SSA 段的 pass 要求/维护 `IsSSA`（如 `MachineCSE` `:145-146`），RA 后的 pass
要求 `NoVRegs`（如 `MachineCopyPropagation` `:559-560`、`PostRAMachineSinking` `:2029-2030`）
——属性在 pass 间显式交接，这是 bcc 机器管线（`../machine-ir/machine-pass-pipeline.md`）
同样要表达的约束。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析

bcc（`main`，5962468 之后）**没有任何机器级优化**，也没有机器层：

- 编译管线到 `ir::Module` 为止：`tools/bcc_cc1.cc` 的 `-emit-ir` 路径（`tools/bcc_cc1.cc:87-95`）
  走 `codegen::CodeGenModule` → `ir::Module` → `IRPrinter` 打印 LLVM 语法文本；
  机器级一切（ISel、RA、调度、机器优化、发射）全部委托外部 `llc`——bcc 不生成 `.s`
  也不调用任何外部进程。
- `include/bcc/mi/` 不存在（B0 未落地），机器级优化无从谈起。
- 唯一的"机器级优化"在汇编器层：`src/as/`（已实现、未接入编译管线）的
  `MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`）做 jmp/jcc rel32→rel8 收缩
  （`RelaxSection`，`:54`，跨对齐点保守保持 rel32）。它与 LLVM 的 MC 层松弛对应
  （x86 无 `BranchRelaxation` pass），**不是**编译器层的 pass——这是 B5 与 MC 层的
  重要对照点，详见 `../mc-layer/bcc-assembler-vs-llvm-mc.md`。
- 测试基线：gtest 643 项全绿（`tests/unittest/` 实测计数），执行 oracle（`.ll` 经
  clang 执行差分）与 `as/` 金字节对 `llvm-mc` 的门禁已在位。

### 3.2 设计取舍：采纳顺序表

M6 只取三件（roadmap 明文），全部在 RA 后、发射前运行；其余逐条不做及理由：

| # | 采纳项 | LLVM 原型 | bcc 形态 | 采纳理由 | 落点 |
|---|---|---|---|---|---|
| A1 | 窥孔（主体） | `PeepholeOptimizer` + x86 专项（`X86FixupSetCC`/`X86OptimizeLEAs` 的窄子集） | MBB 内滑动窗口的表驱动匹配-改写，规则集见 `bcc-machine-peephole.md` §2 | 高频模式收益稳定、实现面小；M6 验收（体积 ≤2×、copy 占比 <10%）的直接支撑 | `bcc-machine-peephole.md` |
| A2 | CopyProp-lite | `MachineCopyPropagation`（`forwardUses`/`eraseIfRedundant` 的物理寄存器子集） | 块内 copy 链传播 + 完全重复 copy 删除 | coalescer（B3）消不掉的残余；roadmap M6 第一项"machine copy-prop" | 并入窥孔 pass 作为 R1（`bcc-machine-peephole.md` §2） |
| A3 | BranchFolder-lite（返回块尾部合并） | `BranchFolding.cpp` 的 tail merging 子集 | 多前驱返回块共享同一 `ret` 序列时合并（判据：尾指令逐条相同 + 长度阈值 1） | 每个分支一个返回块是 PEI-lite 的必然形态，合并收益直接（roadmap M6 "return-block tail-merge"）；不做分支转发与重排（无轮廓） | `bcc-machine-peephole.md` §2 的跨块规则 R11 |

| # | 不采纳项 | LLVM 原型 | 不做的理由 |
|---|---|---|---|
| N1 | pre-RA SSA 全段（`EarlyTailDuplicate`/`OptimizePHIs`/`StackColoring`/`LocalStackSlotAllocation`/`DeadMachineInstructionElim`/`EarlyMachineLICM`/`MachineCSE`/`MachineSinking`） | `TargetPassConfig.cpp:1184-1217` | bcc 的 ISel 模式少、IR 级 M1 管线已在源头消灭同名冗余；机器 SSA 级重做无增量收益；且这些 pass 依赖 LiveIntervals/MachineLoopInfo 等分析（B3 只保留最小集合） |
| N2 | post-RA LICM / StackSlotColoring | `MachineLICM`、`StackSlotColoring` | RA-1/2/3 的 spill 策略保守但正确；提升 reload 需要重物化表与压力模型，收益不如把 spill 决策做对（B3） |
| N3 | `RenameIndependentSubregs` | 同名 | bcc MIR 无 subregister 建模（`../machine-ir/machine-ir-data-model.md` 的既定取舍） |
| N4 | `ImplicitNullChecks` | 同名 | 需要运行时 `.fault_maps` 信号处理协作，超出编译器范围 |
| N5 | `IfConversion`/`EarlyIfConversion` | 同名 | 需要谓词化（cmov）指令建模与分支预测收益模型；x86-64 OoO 目标上收益小；roadmap 未列 |
| N6 | `MachineCombiner` | 同名 | 目标模式表 + trace 度量的工程量大；`lea` 代数化简以窥孔 R8 覆盖最常见形态 |
| N7 | `MachineBlockPlacement` | 同名 | 无轮廓数据；布局 = 选择序是 `machine_codegen.md` §3 的既定策略；若日后接 FDO 再立项 |
| N8 | `BranchRelaxation` | 同名（AArch64/RISCV 用） | bcc 的对应机制已在 `as/` 层实现（`RelaxBranches`）；编译器层与汇编器层不重复 |
| N9 | `ExecutionDomainFix`/`BreakFalseDeps` | 同名 | SSE/AVX 域选择与假依赖断开属调度质量项，归 B2（`../instruction-scheduling/bcc-post-ra-scheduler.md`）评估 |
| N10 | 可选 post-RA 调度（Sched-M） | `PostRASchedulerList` | P3、默认关、负结果可接受——见 `../instruction-scheduling/bcc-post-ra-scheduler.md` 与 roadmap M6 原文 |

### 3.3 流程与难点

bcc 的 B5 管线（承接 `../machine-ir/machine-pass-pipeline.md` 的总图与
`machine_codegen.md` §5.2 的序列）：

```
… → RA-1/2/3 → VirtRegRewrite → StackSlotColoring-lite?
  → PEI-lite（B4）→ ExpandPseudos（B1/B6 边界）
  → MachineOptimization（B5，本文档）：
      ① CopyProp-lite（块内 copy 传播/删除）        # A2/R1
      ② Peephole（窗口规则表，逐条 §2.2 的规则）     # A1
      ③ DeadCleanup（改写后的死指令/死 copy 清理）   # DeadMachineInstructionElim 的窄子集
      ④ TailMerge-lite（返回块尾部合并，跨块）       # A3
  → EmitObject（as/ 层，B6）
```

难点与红线：

1. **EFLAGS 活跃性**：x86 比较类指令隐式 def EFLAGS、jcc/setcc/cmov 隐式 use
   （`../machine-ir/machine-ir-data-model.md` 的建模）。窥孔的 `test r,r` 替换、
   `setcc+movzx` 合并都必须回答"本条与下一条 flag 消费者之间有没有其他 flag 定义"。
   LLVM 用 `MachineInstr` 的隐式 def/use + `LivePhysRegs`/`registerDefIsDead`
   （例：`X86FixupLEAs.cpp:477` 的 `CurInst.registerDefIsDead(X86::EFLAGS, TRI)`）回答；
   bcc 在 MIR 里显式建模 EFLAGS 为普通隐式寄存器后用局部活跃性回答。
2. **内存别名保守性**：涉及删除/合并访存的规则（死 store、reload 复用）只允许在
   "对象是本函数栈帧内的 alloca 且窗口内无 call/未知地址访问"时启用——`MachineLateInstrsCleanup`
   对 spill 槽的处理（文件头注释 `:14-16`：spill 槽不与 IR 值别名）是同一逻辑的
   LLVM 版。bcc 保守判据：只认 frame index 直接寻址的 store。
3. **不动点与顺序**：copy 传播与窥孔相互喂养（LLVM 的 `MachineCSE::PerformTrivialCopyPropagation`
   `:165` 与窥孔后的第二遍 `DeadMachineInstructionElim` 都体现这一点）；bcc 用
   "单遍规则表 + 局部重扫"的固定策略（规则改写成功只影响窗口邻域），避免全局迭代
   的收敛论证（`bcc-machine-peephole.md` §4 的主循环）。
4. **验证面**：每条规则都要过行为等价差分（执行 oracle）与金 `.s` 对比；
   EFLAGS 相关规则另需压力用例（`bcc-machine-peephole.md` §7）。

## 4. 数据结构与 Class API 设计

B5 的三件采纳项（A1/A2/A3）合并为**一个**机器函数 pass `MachineOptimizationPass`，
规则表数据结构在 `bcc-machine-peephole.md` §4 给出完整 C++（规划路径
`include/bcc/mi/peephole.hh`，标注"规划"）。此处只定义 pass 层骨架与它依赖的最小
查询接口（全部规划代码）：

```cpp
// include/bcc/mi/machine_optimization.hh（规划）
#pragma once

#include "bcc/mi/machine_function.hh"   // B0：MachineFunction/MBB/MachineInstr（规划）
#include "bcc/mi/peephole.hh"           // PeepholeRule/PeepholeMatcher（本文档 §4 于窥孔篇）

namespace bcc::mi {

/// B5 的唯一机器级优化 pass：三段合一（A1 窥孔 + A2 CopyProp-lite +
/// A3 TailMerge-lite + 死代码清理）。
/// LLVM 对照：PeepholeOptimizer（Pre-peephole 的 SSA 期位置换成 RA 后）+
/// MachineCopyPropagation（块内子集）+ BranchFolding（tail merge 子集）。
class MachineOptimizationPass {
 public:
  struct Options {
    bool run_peephole = true;       // -mopt-machine-peephole
    bool run_copy_prop = true;      // -mopt-machine-copyprop
    bool run_tail_merge = true;     // -mopt-machine-tailmerge
    /// 返回块尾部合并的最小公共尾长（LLVM -tail-merge-size 的 bcc 对应；
    /// LLVM 默认值由 CodeGenOptions.td:47-48 提供，bcc 取 1：两条相同的
    /// ret 序列即值得合并）
    unsigned tail_merge_min = 1;
    /// 单块窥孔重扫上限（防规则间振荡；见 §3.3 难点 3）
    unsigned max_rescan = 4;
  };

  /// 返回是否有改动（供 PassManager 统计与调试重跑）
  bool Run(MachineFunction& mf, const Options& options);

 private:
  bool RunBlockPeephole(class MachineBasicBlock& mbb);   // ①②③：块内
  bool RunTailMerge(class MachineFunction& mf);          // ④：跨块（仅返回块）
};

/// 块内"寄存器 X 当前值 = copy 源"追踪（MachineCopyPropagation::CopyTracker
/// 的窄子集）：只跟踪 kPReg↔kPReg 的 mov，遇任何写该寄存器或 EFLAGS 定义失效。
/// 规划接口，实现在 src/mi/machine_optimization.cc。
class CopyTracker {
 public:
  void Observe(const MachineInstr& mi);                  // 更新/失效追踪
  const MachineInstr* FindSrc(unsigned preg) const;      // 查 copy 源
  void Kill(unsigned preg);                              // 显式失效
};

/// EFLAGS 局部活跃性查询（§3.3 难点 1 的最小实现）：
/// 返回 mi 之后、本块内下一次 EFLAGS 隐式 use 之前是否还有 EFLAGS 隐式 def。
/// 规划接口；依赖 machine-ir-data-model.md 的 EFLAGS 隐式 def/use 建模。
bool NextFlagDefBeforeUse(const MachineBasicBlock& mbb,
                          MachineBasicBlock::const_iterator mi);

}  // namespace bcc::mi
```

LLVM 侧被对照的方法（均已核实，供实现时查对）：
`MachineCopyPropagation::forwardUses`（`MachineCopyPropagation.cpp:824`）、
`eraseIfRedundant`、`isNeverRedundant`（保留寄存器与 `FrameSetup/FrameDestroy` 不删——
bcc 对应：PEI 产生的 prologue/epilogue 指令打标记后同样免改写）；
`BranchFolding.cpp` 的 `ProfitableToMerge`（`:622`）与 `ComputeCommonTailLength`
（`:393`）；`DeadMachineInstructionElimImpl::runImpl`（`:85`）的不动点结构。

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/mi/peephole.hh` | 新增（规划） | `PeepholeRule`/`PeepholeMatcher`/规则表 | 窥孔篇 §4 定义，B5 全局共享 |
| `include/bcc/mi/machine_optimization.hh` | 新增（规划） | `MachineOptimizationPass`/`CopyTracker`/`NextFlagDefBeforeUse` | 本文 §4 |
| `src/mi/machine_optimization.cc` | 新增（规划） | pass 实现：块内窗口循环 + tail merge | 实现 |
| `src/mi/CMakeLists.txt` | 修改（规划） | 加入上述 `.cc` | 构建 |
| `tools/bcc_cc1.cc` | 修改（规划） | `-mopt-machine-*` 选项接线（§6） | 驱动 |
| `tests/unittest/mi/machine_optimization_test.cc` | 新增（规划） | MIR 级规则单测 | 验证 |
| `tests/regression/mi/peephole/*.mir|.check` | 新增（规划） | 每规则一个金 MIR | 回归 |
| `tests/differential/corpus/` | 扩充（规划） | EFLAGS 压力用例 | §7 |

**不修改**：`src/as/`（汇编器层松弛与编译器层窥孔正交）、`src/codegen/`、`src/ir/`。
依赖：`bcc_mi` → `bcc_as`（编码线索：指令字节长度用于对齐语义判断，只读）。

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的选项（只列核实存在的）

| 选项 | 声明处 | 默认 | 语义 |
|---|---|---|---|
| `-tail-merge-size=N` | `CodeGenOptions.td:47-48` | （target 提供） | 尾部合并的最小公共尾指令数；AArch64 测试用法 `llc … -tail-merge-size=1`（`test/CodeGen/AArch64/win-shrink-wrap-tail-merge-frames.mir:2`），clang 侧 `-mllvm -tail-merge-size=1`（`test/CodeGen/X86/cfi-inserter-noreturnblock.mir:23`） |
| `-tail-merge-threshold=N` | `CodeGenOptions.td:50-51` | 150 | 前驱数上限（编译时间护栏） |
| `-tail-dup-size=N` | `CodeGenOptions.td:613-614` | 2 | 尾部复制的最大指令数 |
| `-tail-dup-indirect-size=N` | `CodeGenOptions.td:607-608` | 20 | indirect-br 尾块的复制上限（pre-RA） |
| `-tail-dup-verify` | `CodeGenOptions.td:617-618` | false | taildup 期间 PHI 完整性校验（调试） |
| `-machine-cse-aggressive` | `CodeGenOptions.td:213-214` | false | 跳过压力启发式 |
| `-machine-cse-csuses-threshold=N` | `CodeGenOptions.td:216-217` | 1024 | 压力估算的使用数上限 |
| `-early-ifcvt-limit=N` | `CodeGenOptions.td:127-128` | 30 | 每投机块最大指令数 |
| `-stress-early-ifcvt` | `CodeGenOptions.td:137-138` | false | 关闭启发式的压测模式 |
| `-ifcvt-diamond` / `-ifcvt-branch-fold` 等 | `CodeGenOptions.td:173-176` | true | post-RA if-conversion 各形状开关 |
| `-disable-machine-cse` | `CodeGenOptions.td:658` | false | 关闭 MachineCSE |
| `-stop-before=<pass>` / `-stop-after=<pass>` | `TargetPassConfig.cpp:1343-1346` 注释所列机制 | — | 在任意机器 pass 前后截停（`.mir` 差分测试的基础） |

### 6.2 bcc 的选项设计（全部规划名）

| 目的 | 命令（规划） |
|---|---|
| 总开关（默认：native 路径 + 非恒 -O0 时开） | `-mopt-machine-peephole` / `-mno-opt-machine-peephole` |
| 只关 copy 传播段 | `-mopt-machine-copyprop=false` |
| 只关返回块尾部合并段 | `-mopt-machine-tailmerge=false` |
| 调 tail merge 阈值 | `-mopt-tailmerge-min=N`（默认 1） |
| 观察前后 MIR | `-mopt-print-before=machine-optimization -mopt-print-after=machine-optimization` |
| 统计 | `-mopt-stats`（§8） |

命名对齐 LLVM 的语义分档：`-tail-merge-size`（阈值类）、`-disable-…`（开关类）→
bcc 用 `-mopt-…` 前缀集中于驱动层（bcc 无独立 llc 阶段，机器管线在 `bcc-cc1` 内）。

## 7. 测试与验证方案（Testing & Verification）

| # | 层级 | 做法 | 预期 |
|---|---|---|---|
| T1 | MIR 单元（每规则） | `tests/unittest/mi/`：构造 MIR 片段，驱动 `MachineOptimizationPass::Run`，断言改写 | 命中规则的用例改写正确；判据不满足的用例零改动（false-positive 防线） |
| T2 | MIR 金文件回归 | `tests/regression/mi/peephole/*.mir` + `.check`，逐规则一个目录 | 输出稳定、可 diff |
| T3 | 行为差分（门禁） | 全语料：native 路径 -O0（B5 关）vs B5 开，执行比对 | 100% 行为一致（红灯即回退开关） |
| T4 | 金 `.s` 对比 | B5 前后 `.s` 差异只允许来自规则改写；与 `llc` 的 `.s` 指令类 diff 作质量信号 | 指令数不增（除 tail merge 的分支新增） |
| T5 | EFLAGS 压力 | 相邻 jcc/setcc/改写窗口内穿插 flag 定义者的用例集（§3.3 难点 1） | 无错位 flag 消费；专测 `test r,r` 替换与 `xor r,r` 独立 def 判据 |
| T6 | 对齐语义 | `jmp` 删除 + 对齐点组合（`RelaxSection` 的保守跨对齐点策略作对照） | 删除的 jmp 不跨越任何对齐语义边界 |
| T7 | 单遍模式复测 | `-run-pass=machine-optimization` 风格的单独运行（B0 的单 pass 驱动） | 与全管线内行为一致 |
| T8 | LLVM 交叉抽查 | 同源 C 程序 `llc -O1 -filetype=asm`（bcc `.ll` 文本可直接喂 `llc`），统计对应形态的出现/消失（如 `setcc`+`movzbl` 序列） | bcc 命中的规则形态与 `llc` 的同族 pass 行为方向一致；分歧逐条归因并文档化 |
| T9 | 量化验收 | `-mopt-stats`：copy 计数、指令数、`.text` 字节 | roadmap M6 口径：对象体积 ≤2× `llc -O0`；coalescer 后 copy 占比 <10% |

负结果条款（roadmap M6 的原话精神："negative results are acceptable output"）：
A3（tail merge）若在语料上无可测体积收益（<0.5% `.text`），允许以默认关 + 数据文档化
收尾；A1/A2 是正确性中性的清理，不适用负结果退出，但每条规则独立开关便于二分。

## 8. 可观测性设计（Observability）

统计量（`-mopt-stats`，命名对齐 LLVM 同类 STATISTIC）：

| 统计量 | LLVM 同名/对应 | 含义 |
|---|---|---|
| `mopt-CopyEliminated` | `NumDeletes`（`MachineCopyPropagation.cpp:84`）口径 | 删除的冗余 copy 数 |
| `mopt-RuleApplied[kRuleName]` | `PeepholeOptimizer` 的分族口径（`NumCmps`/`NumLoadFold`/`NumReuse` 等，`PeepholeOptimizer.cpp:111-115`） | 每条窥孔规则的命中数 |
| `mopt-DeadEliminated` | `NumDeletes`（`DeadMachineInstructionElim.cpp:30`）口径 | 死指令清理数 |
| `mopt-TailsMerged` | `BranchFolding.cpp:71` 的 `NumTailMerge` | 返回块尾部合并次数 |
| `mopt-InstrDelta` | 通用 | pass 前后指令总数变化 |

观察改写内容：`-mopt-print-before/-after=machine-optimization`（B0 的 MIR printer
输出），对照 LLVM 的 `-print-before=peephole-opt -print-after=peephole-opt`；
`.mir` 级最小复现以 T7 的单 pass 驱动导出。

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| B5-T1 CopyTracker + EFLAGS 查询 | B0（MIR 数据模型 + EFLAGS 隐式 def/use） | `machine_optimization.hh/.cc` 的基础设施 | 单测：copy 链追踪与 `NextFlagDefBeforeUse` 在全部穿插用例上正确 |
| B5-T2 R1 copy 消除（A2） | T1 | 规则 R1 + `mopt-CopyEliminated` | 命中用例正确；PEI 帧指令（FrameSetup 标记）不被触碰 |
| B5-T3 窗口规则表 R2–R8 | T1；`bcc-machine-peephole.md` §4 | 规则表 + 金 MIR 回归 | 每规则 ≥1 命中用例 + ≥1 不命中用例；T2 全绿 |
| B5-T4 死清理段 | B5-T3 | 规则改写后的死指令删除 | 改写产生的死链 100% 清理；无 use 的指令不复活 |
| B5-T5 TailMerge-lite（A3） | B4（epilogue 形态稳定） | `RunTailMerge` | 返回块合并正确；T6 对齐语义用例全绿 |
| B5-T6 驱动接线 + 统计 | T2–T5 | `bcc-cc1` 选项、`-mopt-stats` | §6 选项全部生效；§8 统计自洽（InstrDelta = 各规则代数和） |
| B5-T7 全语料差分 + 量化验收 | T6 | 报告 | T3–T4 100% 一致；T9 达 roadmap M6 指标（体积 ≤2×、copy <10%）；643 gtest 保持全绿 |
| B5-T8 LLVM 交叉抽查 | T7 | 归因文档（T8 分歧记录） | 同源程序上 bcc 规则形态与 `llc` 同族 pass 方向一致；分歧逐条归因并给出采纳/拒绝结论 |

**完成定义**：

1. §7 T1–T9 全部通过；任何红灯可由 §6 的分段开关二分到具体规则。
2. §3.2 的采纳表三件全部落地且各自有量化数据；
   不采纳项 N1–N10 的理由在该表固化，作为范围红线。
3. 与 `as/` 层（`RelaxBranches`）无行为耦合：B5 开关翻转不改变汇编器层输出字节
   （除了通过指令序列变化间接导致的变化）。
4. 后续 B6（MC 层）可以直接消费 B5 输出的 MIR 序列，无需回读本文档之外的决策。
5. 本文 §2 的每个 pass 在 bcc 管线中有明确的"采纳/不采纳/并入"归宿（§3.2 表），
   后续里程碑（M7+）重新评估任何一项时以该表为起点，不重新论证。

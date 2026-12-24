# bcc 机器窥孔（bcc Machine Peephole）

> bcc 原生后端 B5 阶段的主体设计：寄存器分配之后、发射之前，在一个基本块内以滑动窗口
> 运行的表驱动匹配-改写引擎（`PeepholeRule`/`PeepholeMatcher`），配上一组逐条给出判据的
> 规则（copy 消除、`setcc`+`movzx` 合并、`test r,r` 替换、`xor r,r` 清零、push/pop 序列、
> 冗余 `leave`、直落 `jmp` 删除、`lea` 代数化简、死 store 等），以及两条正确性红线
> （EFLAGS 活跃性、内存别名）。LLVM 对照面是 `PeepholeOptimizer` 的四族机器窥孔与
> X86 专项改写 pass（`X86FixupSetCC`/`X86OptimizeLEAs`/`X86InstrInfo::optimizeCompareInstr`）；
> 逐条对应关系见 §2。路线图映射 M6（`../overview/implementation-roadmap.md`），优先级 P2。
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；
> 文件路径与行号逐条核实）；bcc = `main` 分支（5962468 之后），文中涉及的实现面
> （`tools/bcc_cc1.cc`、`src/as/mccontext.cc`）均已对照当前仓库。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（bcc 设计稿） |
> | LLVM 参照 | `llvm/lib/CodeGen/PeepholeOptimizer.cpp`；`llvm/lib/CodeGen/MachineCopyPropagation.cpp`；`llvm/lib/CodeGen/MachineLateInstrsCleanup.cpp`；`llvm/lib/CodeGen/BranchFolding.cpp`；`llvm/lib/CodeGen/DeadMachineInstructionElim.cpp`；`llvm/lib/CodeGen/MacroFusion.cpp`；`llvm/lib/Target/X86/{X86FixupSetCC,X86OptimizeLEAs,X86FixupLEAs}.cpp`；`llvm/include/llvm/CodeGen/TargetInstrInfo.h` |
> | 依赖 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（MIR/EFLAGS 建模）、[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)（管线位置）、[../register-allocation/bcc-regalloc-design.md](../register-allocation/bcc-regalloc-design.md)（copy 的来源）、[post-ra-machine-passes.md](post-ra-machine-passes.md)（采纳决策） |
> | 被依赖 | [../mc-layer/asm-printer-and-mcinst.md](../mc-layer/asm-printer-and-mcinst.md)（消费优化后的 MIR）、[../mc-layer/bcc-assembler-vs-llvm-mc.md](../mc-layer/bcc-assembler-vs-llvm-mc.md)（对齐语义对照） |
> | 优先级 | P2 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

窥孔（peephole）是在**已选型、已分配寄存器**的指令序列上做局部等价改写：窗口在基本块内
滑动，每一步用一张规则表尝试匹配（模式），命中且判据（guard）全部满足时改写为替换
（rewrite）。它做的事特征是：**一次只看一两条指令的邻域、不需要跨块分析、改写保持
语义等价但改进某个可测指标**（指令数、编码长度、微架构质量）。

在 LLVM 里这个位置被拆成多个 pass（pre-RA SSA 期的 `PeepholeOptimizer`、RA 后的
`MachineCopyPropagation`、`addPreEmitPass` 的 X86 专项改写）；bcc 的 M6 把它们压缩为
**一个**块内规则引擎 + 一个跨块的返回块尾部合并（[post-ra-machine-passes.md](post-ra-machine-passes.md)
§3.2 的 A1–A3），理由是该阶段 bcc 的指令形态封闭：指令表约 100 条（`machine_codegen.md`
§5.1）、RA 与 PEI-lite 的输出形态固定，规则可枚举、可金文件化。

**bcc 管线位置**（承接 `../machine-ir/machine-pass-pipeline.md` 的总图，细化
`machine_codegen.md` §5.2 的序列）：

```
… → Select（B1）→ PHIElim/TwoAddr/Coalesce（B3）→ RA-1/2/3（B3）→ VirtRegRewrite
  → PEI-lite（B4，prologue/epilogue 定形）
  → ExpandPseudos（伪指令 → 真指令；LLVM 的 ExpandPostRAPseudos/X86ExpandPseudo 对应物）
  → 【B5：机器窥孔（本文档）】 ← RA 后、发射前
  → EmitObject（as/ 层编码，B6）
```

放在 PEI-lite 与 ExpandPseudos **之后**是刻意的：规则 R5（push/pop）与 R6（`leave`）
处理的正是 PEI 的输出形态；放在 EmitObject **之前**则保证汇编器层（`src/as/`）看到的
是最终序列——汇编器层的 `MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`）
继续做它自己的分支收缩，两层正交（[../mc-layer/bcc-assembler-vs-llvm-mc.md](../mc-layer/bcc-assembler-vs-llvm-mc.md)）。

**与中端优化的分工**：IR 级死代码/copy 传播（`../opt/deadcode/dead-code-elimination-dce.md`
等）在源头上消灭了大部分冗余；机器窥孔处理的是**下移到机器层才出现**的模式——两地址
指令修复留下的 `mov`、ISel 对 8 位 `setcc` 的零扩展序列、`cmp $0` 形态、PEI 的帧调整
序。这决定了规则集规模（M6 首批 11 条）与验收口径（行为等价 + 量化收益）。

它也解释了为什么这批模式**不能**在 IR 级用 InstCombine 类 pass 提前消掉：`cmp $0`、
`movzx` 零扩展、push/pop 序列都是目标指令选择与 ABI/帧约定的产物，IR 上没有对应
节点；反过来，IR 级能消的冗余（代数恒等、死计算）在机器层重现时已经不是同一棵树。
分工线是"模式来自哪一层"——来自 IR 语义的归中端（M1 体系），来自目标 lowering/帧
约定的归本 phase。LLVM 用三段 pass 覆盖同样的事（§2.1），分层依据是 SSA/物理寄存器
窗口而不是模式来源；bcc 单点合并后靠 §3.2 的保守判据补足原来由 SSA 窗口保证的安全性。

## 2. LLVM 实现分析（LLVM Implementation）

LLVM 没有"单一窥孔 pass"，而是一组以判据复杂度分层的改写机制。本节先概括它们，
再给出与 bcc 规则的逐条对应表。全部条目均在 `post-ra-machine-passes.md` §2 读源码核实，
此处只列窥孔相关的最小事实。

### 2.1 LLVM 的机器级改写机制

1. **`PeepholeOptimizer`（`llvm/lib/CodeGen/PeepholeOptimizer.cpp`）**——pre-RA SSA 期
   （`TargetPassConfig.cpp:1214`）的四族改写（文件头注释 `:9-66`）：扩展优化（`optimizeExtInstr`
   `:763`）、比较优化（`optimizeCmpInstr` `:930`，委托 `TII->optimizeCompareInstr`，
   接口 `TargetInstrInfo.h:1899`）、load 折叠（`isLoadFoldable` `:471`，用
   `TII->optimizeLoadInstr` 于 `:1433`）、copy/bitcast 改写（`Rewriter` 族 `:126-350`）。
2. **`MachineCopyPropagation`（`MachineCopyPropagation.cpp`）**——RA 后的 copy 转发与
   删除（`forwardUses` `:824`、`eraseIfRedundant`；保留寄存器与 `FrameSetup/FrameDestroy`
   指令免改写的 `isNeverRedundant`）。管线两次运行（`TargetPassConfig.cpp:1384`/`:1412`）。
3. **X86 专项**（目标钩子内，`X86TargetMachine.cpp`）：
   `X86FixupSetCC`（`addPreRegAlloc` `:504`；`seta %al; movzbl %al,%eax` →
   `xor %eax,%eax; seta %al`，文件头 `:9-24`）、`X86OptimizeLEAs`（同处 `:505`；重复
   LEA 删除与地址复用，文件头 `:9-14`）、`X86FixupLEAs`（`addPreEmitPass`；慢 LEA
   换 `add`，`createX86FixupLEAsLegacyPass` `X86FixupLEAs.cpp:250`）、
   `X86InstrInfo::optimizeCompareInstr`（`X86InstrInfo.cpp:5435`，消冗余比较与
   SUB→CMP 形态改写）与 `foldMemoryOperandImpl`（`:7742`，接口 `TargetInstrInfo.h:1307`）。
4. **`MachineLateInstrsCleanup`（`MachineLateInstrsCleanup.cpp`）**——RA 后删除同寄存器
   重复的立即数/地址加载与可复用的 spill 槽 reload（文件头 `:9-16`，spill 槽不与 IR 值
   别名是判据核心）。
5. **`BranchFolding`（`BranchFolding.cpp`）**——尾部合并判据 `ProfitableToMerge`
   （`:622`，逐条 `isIdenticalTo` 反向比较，`ComputeCommonTailLength :393`）；直落分支
   删除在 `OptimizeBlock`（`:1414`，仅含无条件分支的块处理于 `:1693-1694`）。
6. **`MachineCombiner`（`MachineCombiner.cpp`）**——目标模式表驱动的等价替换
   （`TII->getMachineCombinerPatterns`，`TargetInstrInfo.h:1330`），用 trace 度量选优。
7. **`MacroFusion`（`llvm/lib/CodeGen/MacroFusion.cpp`）**——调度期的"配对相邻"变异
   （文件头注释 `:9-10`："DAG scheduling mutation to pair instructions back to back"）；
   x86 的 `cmp+jcc` 融合靠它在调度时保持相邻。

### 2.2 bcc 规则 ↔ LLVM 逐条对应表

| 规则 | 改写 | LLVM 有对应？ | 在哪实现 |
|---|---|---|---|
| R1 冗余 `mov` copy 消除 | def-use 1:1 时删 `mov`、用源替换使用 | 有 | `MachineCopyPropagation`（`forwardUses`/`eraseIfRedundant`）；pre-RA 对应 `PeepholeOptimizer` 的 `CopyRewriter`（跨库 copy 链改写） |
| R2 `setcc`+`movzx` 合并 | `setcc r8; movzx r32,r8` → `xor r32,r32; setcc r8`（以清零前置实现"32 位定义"，§3.3 示例） | 有（方向不同） | `X86FixupSetCC`（`addPreRegAlloc`）：LLVM 从同一对形态反向改写为 `xor+setcc r8` 以避免部分寄存器停顿；bcc 在窗口内直接达成同一产出，清零由 R4 判据把关 |
| R3 `test r,r` 替代 `cmp r,0` | 比较零改用 AND 形式，重编码更短且不占 imm；flag 可观察结果一致（§3.3 红线一） | 有（更进一步） | `X86InstrInfo::optimizeCompareInstr`（`X86InstrInfo.cpp:5435`，由 `PeepholeOptimizer::optimizeCmpInstr` `:930-943` 调用）：除比较形态替换外还做 SUB→CMP（目的无使用时）与整条 `test`/`cmp` 删除——回溯复用定义指令的 EFLAGS（`isDefConvertible`/`isUseDefConvertible`，含 `NoSignFlag`/`ClearsOverflowFlag` 记账） |
| R4 `xor r,r` 清零 | `mov $0,r` → `xor r,r`（独立 def 判据：旧值必须死、EFLAGS 窗口内不被消费） | 部分 | LLVM 无同名规则；零惯用法来自 ISel 直接选型与 `X86FixupSetCC` 的 `xor` 前置形态；机器级无通用改写 pass |
| R5 push/pop 序列消除 | `push X; …; pop X` 且窗口内无栈指针敏感点 → 删对（`sub/add rsp,N` 同理） | 相邻 | 无通用对应；相邻机制 `X86CallFrameOptimization`（`addPreRegAlloc`，`X86TargetMachine.cpp:506`）做调用帧调整合并 |
| R6 冗余 `leave` 删除 | `mov rsp,rbp; pop rbp` 已被显式展开时删 `leave` | 无 | bcc 特有（PEI-lite 的 epilogue 形态清理；LLVM 的 PEI 直接生成正确形态，无此冗余源） |
| R7 直落 `jmp` 删除 | 布局后继即跳转目标的无条件 `jmp` 删除 | 有 | `BranchFolding::OptimizeBlock`（`BranchFolding.cpp:1414`，`:1693-1694` 的仅分支块处理）；MC 层松弛阶段也有等价收紧 |
| R8 `lea` 代数化简 | `lea disp(rbx),rcx; add rcx,rdx` 类位移+加法折叠；仅位移不同的重复 `lea` 删除 | 有（子集） | `X86OptimizeLEAs`（重复 LEA 删除 + 地址复用）；`X86FixupLEAs`（慢 LEA→add）；`MachineCombiner` 做重结合类替换 |
| R9 死 store-to-alloca | 窗口内被覆盖且无重读的帧槽 store 删除 | 部分 | LLVM 的死存储在 IR 级 DSE 处理；机器级仅 `MachineLateInstrsCleanup` 处理 spill 槽 reload 复用（不删 store） |
| R10 `cmp`+`jcc` 相邻保持 | 相邻独立指令重排使融合对相邻 | 有（机制不同） | `MacroFusion`（`lib/CodeGen/MacroFusion.cpp`）在调度期配对；bcc 无调度器，用窥孔位置交换近似 |
| R11 返回块尾部合并（跨块） | 多前驱返回块共享同一 `ret` 序列时合并为一份 | 有 | `BranchFolding` 的 tail merging（`ProfitableToMerge :622`；阈值 `-tail-merge-size`，`CodeGenOptions.td:47-48`） |

> 注：R1–R4 的 LLVM 对应（除 R4）都要求 SSA 或 NoVRegs 属性/目标钩子位置；bcc 的统一
> RA 后位置是简化，判据相应换成物理寄存器活跃性（§3.3）。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析

- bcc 无机器层（`include/bcc/mi/` 不存在，B5/B0 均未实现），机器级一切委托外部 `llc`；
  `-emit-ir` 的终点是 LLVM 语法文本（`tools/bcc_cc1.cc:87-95`）。
- `src/as/`（已实现、未接入）是 x86-64 AT&T → ELF64 汇编器：`Encoder`/`MCContext`
  /`ElfWriter`。其中 `MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`，逐段
  `RelaxSection` `:54`：识别 `0xE9` jmp 与 `0x0F 8x` jcc 的 rel32 形式并收缩 rel8，
  跨对齐点保守保持 rel32）是 **bcc 已有的唯一"机器级优化"**——但它位于汇编器层
  （MC 层松弛的对应物），不在编译器管线内，与本文档的窥孔正交且互不替代。
- 测试基线：gtest 643 项全绿；执行 oracle；`as/` 金字节对 `llvm-mc`。窥孔的一切
  新测试叠加在这三层 oracle 之上，不替换。

### 3.2 设计取舍

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 位置 | pre-RA SSA（`PeepholeOptimizer`）+ RA 后（`MachineCopyPropagation` 等）+ `addPreEmitPass`（x86 专项）三处 | 单点：RA 后、发射前（§1 位置图） | bcc 无 pre-RA 优化段的其余配套 pass；单点可金文件化、可单 pass 驱动复测 |
| 驱动方式 | 各 pass 自带遍历与启发式 | 表驱动：规则 = {模式, 改写, 判据} 数据 + 一个引擎 | 规则增删是数据改动；每规则独立开关/统计天然成立 |
| 匹配目标 | `MachineInstr` 操作数逐位相等（`isIdenticalTo`）等通用判据 | x86-64 指令表（~100 条）上的具体模式 | 形态封闭，无需通用匹配框架 |
| copy 传播 | 全函数 `CopyTracker` + 前向/后向传播（`MachineCopyPropagation`） | 块内单遍 `CopyTracker`（R1） | bcc 的 copy 主要来自 PHIElim/two-address 修复，跨块残余由 R11 与 coalescer 处理 |
| EFLAGS | `MachineInstr` 隐式 def/use + `LivePhysRegs`/`registerDefIsDead`（如 `X86FixupLEAs.cpp:477`） | MIR 显式建模 EFLAGS 隐式寄存器（`../machine-ir/machine-ir-data-model.md`）+ 块内局部活跃性查询 | 判据同构，实现规模缩小到单块 |
| 内存安全 | `MachineLateInstrsCleanup`：spill 槽"不与 IR 值别名"论证；`MachineCSE`：`isDereferenceableInvariantLoad` | 只允许 frame-index 直接寻址的帧槽参与删 store/复用规则 | bcc 无别名分析；保守判据换取零误判 |
| 尺寸 vs 速度 | 尺寸优化下启发式翻转（如 `shouldTailDuplicate` 的 size 模式） | 单一模式（M6 验收以体积为主口径） | 目标码指标以对象体积 ≤2× `llc -O0` 为主 |

**明确不做**（承接 [post-ra-machine-passes.md](post-ra-machine-passes.md) §3.2）：跨块
CSE/LICM/sinking（无增量收益）、if-conversion（无谓词化建模）、`MachineCombiner`
（R8 覆盖最常见 `lea` 形态）、块布局（无轮廓）。`MachineBlockPlacement`/轮廓类一律
不做是范围红线，不是"以后再做"。

### 3.3 流程与难点

引擎主流程（规则表见 §2.2，数据结构见 §4）：

```
Run(mf):
  changed = false
  for mbb in mf.blocks:                       # 块内段：窗口滑动
    restart:
      for window in mbb.sliding(1..2 条):      # R 多数单条命中，R2/R5/R6 需两条
        for rule in rules (按声明序):
          if match(rule.pattern, window) and guard(rule, window):
            rewrite(rule, window)              # 就地改写 + 局部 CopyTracker 失效
            changed = true
            if rescan_count(mbb) < max_rescan: goto restart   # 局部重扫（§3.2）
  changed |= RunDeadCleanup(mf)               # 改写产生的死指令删除
  changed |= RunTailMerge(mf)                 # R11：跨块，仅返回块
  return changed
```

难点与正确性红线（违反任何一条即 miscompile，测试矩阵据此设计）：

1. **不能破坏 EFLAGS 活跃性**（红线一）：`cmp r,0 → test r,r` 的安全性来自"减 0"
   与"自与"的可观察 flag 一致——两者都给出 CF=0、OF=0，SF/ZF/PF 同源于 `%r`；唯一
   差异是 AF（`sub` 定义、`and` 不定义），判据要求窗口到下一次 flag 消费者之间无
   AF 消费者（DAA/DAS 类；bcc 指令表无此形态时恒真）。`xor r,r` 则**定义** EFLAGS
   （清 CF/OF、按结果置 SF/ZF/PF），故 R4 必须证明"从本条到下一次 flag 消费之间
   不存在任何 flag 消费"（独立 def 判据的另一半）；R2 的清零前置同受此判据约束。
   EFLAGS 的隐式 def/use 建模是前置（`../machine-ir/machine-ir-data-model.md`）；
   查询接口 `NextFlagDefBeforeUse`（[post-ra-machine-passes.md](post-ra-machine-passes.md) §4）。
2. **不能跨可能别名内存**（红线二）：R9 只对"操作数为 frame index、槽内对象不逃逸、
   窗口（含跨块尾巴）内无 call/未知寻址访存"的 store 启用；R5 的 push/pop 消除必须
   确认窗口内没有用 `rsp` 相对寻址的访存与 call（push/pop 改变 `rsp`）。LLVM 的
   对应保守判据：spill 槽不与 IR 值别名（`MachineLateInstrsCleanup` 文件头 `:14-16`）。
3. **对齐语义**（R7 专属）：删除直落 `jmp` 会移动后续所有布局偏移；若源序列中存在
   显式对齐点（MBB 对齐或 `as/` 的 `AlignPoint`，`src/as/mccontext.cc:54` 的
   `crosses_align` 所消费的对象），删除可能改变对齐填充量——保守策略：**删除范围
   跨任何对齐点时不删**（与 `RelaxSection` 的跨对齐点保守策略同构，两层行为可叠加
   推理）。
4. **规则间振荡**：R1 删 copy 可能暴露 R3 的匹配面，反之 R4 可能制造新 copy；单遍
   规则表 + 有界局部重扫（`max_rescan`）收敛性由"每次改写严格减少指令数或缩短链长"
   保证，重扫上限兜底（[post-ra-machine-passes.md](post-ra-machine-passes.md) §3.3）。
5. **FrameSetup/FrameDestroy 免改写**：PEI-lite 产出的 prologue/epilogue 指令打帧
   标记；除 R5/R6（其目标就是清理帧序）外一切规则跳过带标记指令——对应 LLVM
   `isNeverRedundant`（`MachineCopyPropagation.cpp`）对 `FrameSetup/FrameDestroy` 的
   保护。

**改写示例**（规则 R2+R4 与 R3 的拒绝路径；MIR 为规划形态的示意打印，操作数按
`../machine-ir/machine-ir-data-model.md` 的约定）：

```text
改写前（B3/B4/展开之后的某块中部）：        改写后（两次窗口命中）：
  setb   %dl        # setcc r8（CF 消费）     xorl   %edx, %edx   # R2 改写：32 位清零前置
  movzbl %dl, %edx  # 零扩展（R2 候选）        setb   %dl          # （即 LLVM X86FixupSetCC 形态）
  cmpl   $0, %eax   # R3 候选                 cmpl   $0, %eax     # R3 命中：→ testl %eax, %eax
  jne    .Lx        # ZF 消费                 jne    .Lx
```

三个要点。其一，R2 的产出是 `xor+setcc r8` 对而非字面上的 `setcc r32`——x86 硬件的
`setcc` 只写低 8 位，"合并为 32 位定义"必须用清零前置达成（与 `X86FixupSetCC` 的
文件头注释 `:9-24` 同一结论）。注意示例里 `setb` 消费的是**窗口之前**某条比较留下的
CF，而改写把 `xorl`（定义 EFLAGS）插到了 `setb` 之前——所以 R2 的 guard 是三条：
①`%edx` 旧值死（xor 独立 def）；②从喂 CF 的那条比较到 `setb` 之间没有其他 flag
定义/消费；③`setb` 之后旧 flag 已死（本例中后续 `cmpl` 立即重定义 flag，`jne` 用的是
新 ZF），xor 清掉残余 CF/OF 无观察者。其二，改写前后
指令数相同（2→2、1→1）：R2 的收益是消除部分寄存器写停顿与 `movzbl` 的 REX 前缀
编码，R3 的收益是省掉立即数——这类"不改计数改质量"的规则正是金 `.s` 对比（T4）
要按编码字节统计的原因；R3 本身安全性的完整论证见 §3.3 红线一（`cmpl $0` 与
`testl` 的可观察 flag 一致）。其三，若 `%edx` 的全部使用只读低 8 位，则 `movzbl` 属于
R1 家族的"冗余扩展删除"，guard 走 def-use 1:1 判据——**规则正确性来自 guard，
而不是模式**；这是 §7 T5 语料的设计原则。

## 4. 数据结构与 Class API 设计

```cpp
// include/bcc/mi/peephole.hh（规划——B0 数据模型落地后随 B5 实现）
#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

#include "bcc/mi/machine_function.hh"  // MachineFunction/MBB/MachineInstr/MIOperand（规划，B0）

namespace bcc::mi {

/// 一条窥孔规则：模式 → 判据 → 改写。全表见本文档 §2.2。
/// LLVM 对照：PeepholeOptimizer.cpp 的 optimizeCmpInstr/optimizeLoadInstr 族 +
/// X86FixupSetCC 等，被压平成数据。
struct PeepholeRule {
  std::string_view name;              // "R2-setcc-movzx" 等；-mopt-stats 按名出数
  unsigned cost = 1;                  // 匹配窗口长度（1 或 2 条指令）
  /// 模式匹配：window 为 cost 条连续 MachineInstr；命中返回 true。
  bool (*match)(const MachineBasicBlock& mbb,
                MachineBasicBlock::const_iterator window);
  /// 判据（红线一/二/三在此实现）；match 通过后才调用。
  bool (*guard)(const MachineBasicBlock& mbb,
                MachineBasicBlock::const_iterator window,
                const CopyTracker& tracker);
  /// 改写：返回新写入的指令区间起点（可能改变指令数）；调用方负责失效 CopyTracker。
  MachineBasicBlock::iterator (*rewrite)(MachineBasicBlock& mbb,
                                         MachineBasicBlock::iterator window);
  bool enabled_by_default = true;     // 负结果条款下允许默认关（R10/R11 类）
};

/// 规则引擎：单遍滑动窗口 + 有界局部重扫（§3.3 流程）。
class PeepholeMatcher {
 public:
  struct Options {
    unsigned max_rescan = 4;          // 振荡兜底
    bool skip_frame_marked = true;    // FrameSetup/FrameDestroy 免改写（R5/R6 除外）
  };

  explicit PeepholeMatcher(std::vector<PeepholeRule> rules, Options options);

  /// 对单个块运行；返回每规则命中计数（-mopt-stats 数据源）。
  bool RunOnBlock(MachineBasicBlock& mbb, unsigned* hits /*按规则下标*/);

 private:
  std::vector<PeepholeRule> rules_;
  Options options_;
  unsigned rescan_count_ = 0;
};

/// 规则表（首批 M6 十一条，§2.2 顺序）：
/// R1 mov-copy、R2 setcc+movzx、R3 cmp0→test、R4 mov0→xor、R5 push/pop、
/// R6 leave、R7 fallthrough-jmp、R8 lea 代数、R9 dead-store-to-alloca、
/// R10 cmp+jcc 相邻（默认关）、R11 return-tail-merge（跨块，单独入口）。
std::vector<PeepholeRule> DefaultPeepholeRules();

/// 跨块段（R11）：多前驱返回块尾部合并。
/// 判据：各块尾部 k 条逐条 isIdenticalTo（k >= tail_merge_min）且都无 FrameSetup
/// 标记；LLVM 对照 BranchFolding.cpp:622 ProfitableToMerge（那里还比 EH scope 与
/// 前驱数阈值，bcc 无 EH 直接省去）。
bool RunTailMerge(MachineFunction& mf, unsigned tail_merge_min);

}  // namespace bcc::mi
```

规则示例的判据展开（表驱动如何落地红线）：

```cpp
// R3：cmp r,0 → test r,r 的 guard（红线一）。
bool GuardCmpZeroToTest(const MachineBasicBlock& mbb,
                        MachineBasicBlock::const_iterator it,
                        const CopyTracker&) {
  const MachineInstr& cmp = *it;
  if (!IsCmpRegImm0(cmp)) return false;               // cmp <r32>, $0 形态
  // cmp $0 与 test 的 CF/OF/SF/ZF/PF 一致（见 §3.3 红线一），唯 AF 定义性不同：
  // 到下一次 EFLAGS 消费之间不得有 AF 消费者（bcc 指令表无 DAA/DAS 时恒真），
  // 也不得有其他 EFLAGS 定义者夹在中间（改写必须作用于本条的消费者窗口）。
  return !NextFlagConsumerWithinBlock(mbb, std::next(it)).consumes_af;
}

// R4：mov $0,r → xor r,r 的 guard（独立 def 判据 + 红线一）。
bool GuardMovZeroToXor(const MachineBasicBlock& mbb,
                       MachineBasicBlock::const_iterator it,
                       const CopyTracker&) {
  const MachineInstr& mov = *it;
  if (!IsMovImm0(mov)) return false;
  if (!IsRegDeadAfter(mbb, it, mov.DestReg())) return false; // 旧值必须死：独立 def
  return !NextFlagDefBeforeUse(mbb, it);   // xor 定义 EFLAGS：窗口内不得有待消费 flag
}
```

主循环与判据只依赖 B0 的数据模型（`MIOperand`/`MCIDesc` 的隐式 def/use 位、
`MAY_LOAD/MAY_STORE` flags——`machine_codegen.md` §5.1 的表结构），不新增全局分析；
`IsRegDeadAfter`/`NextFlagDefBeforeUse`/`NextFlagConsumerWithinBlock`（R3 用的
"下一 flag 消费者及其消费集合"查询）都是块内线性扫描，成本 O(块长)。

**死清理段（`RunDeadCleanup`）**：规则改写后（尤其 R1 删 copy、R2 删 `movzbl`）会
产生无使用的指令；本段做机器级 trivial-DCE——"定义无使用且无副作用即删，级联到
不动点"，LLVM 对照 `DeadMachineInstructionElimImpl::runImpl`（`DeadMachineInstructionElim.cpp:85`
的迭代结构）。安全条件与 IR 级死代码不同：机器层只需检查 def-use 与
`hasSideEffects` 类描述位（call/写内存不删），volatile 语义由指令本身承载、无
R1 红线问题；PEI 帧标记指令照例免删（红线五，§3.3）。

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/mi/peephole.hh` | 新增（规划） | `PeepholeRule`/`PeepholeMatcher`/`DefaultPeepholeRules`/`RunTailMerge` | 本文 §4 |
| `src/mi/peephole.cc` | 新增（规划） | 引擎实现 + 规则表 + 两个跨块/清理入口 | 实现 |
| `src/mi/machine_optimization.cc` | 新增（规划） | `MachineOptimizationPass`（[post-ra-machine-passes.md](post-ra-machine-passes.md) §4）把窥孔/copy/合并三段串联 | 管线 |
| `src/mi/CMakeLists.txt` | 修改（规划） | 新增源文件 | 构建 |
| `tools/bcc_cc1.cc` | 修改（规划） | §6 选项接线 | 驱动 |
| `tests/unittest/mi/peephole_test.cc` | 新增（规划） | 每规则 match/guard/rewrite 单测 | 验证 |
| `tests/unittest/mi/peephole_rules_test.cc` | 新增（规划） | 红线负用例（§7 T5/T6） | 验证 |
| `tests/regression/mi/peephole/<rule>/*.mir|.check` | 新增（规划） | 每规则目录：命中 + 不命中金文件 | 回归 |
| `tests/differential/corpus/eflags_*.c` | 新增（规划） | EFLAGS 压力语料 | §7 |

**不修改**：`src/as/`（两层正交，红线三以保守判据保证叠加可推理）、`src/codegen/`、
`src/ir/`。

## 6. 命令行选项（Command-Line Options）

bcc 侧均为**规划名**（驱动为 `bcc-cc1`，机器管线随 native 后端启用）：

| 目的 | 命令（规划） |
|---|---|
| 总开关（默认随 `-O1`/native 路径开启） | `-mopt-machine-peephole` / `-mno-opt-machine-peephole` |
| 逐规则开关（二分用） | `-mopt-peephole-rule=<name>=false`（如 `R2-setcc-movzx`） |
| R10/R11（负结果条款对象）默认关，显式开 | `-mopt-peephole-rule=<name>=true` |
| 重扫上限 | `-mopt-peephole-max-rescan=N`（默认 4） |
| R11 阈值（LLVM `-tail-merge-size` 对应） | `-mopt-tailmerge-min=N`（默认 1） |
| 观察改写 | `-mopt-print-before=machine-optimization -mopt-print-after=machine-optimization` |
| 统计 | `-mopt-stats`（§8） |
| 单 pass 驱动（B0 能力） | `-mbackend=native -mrun-pass=machine-optimization` |

LLVM 侧对照命令（用于交叉验证与回归基线生成，选项均已核实存在）：
`llc -O1 -print-before=peephole-opt -print-after=peephole-opt x.ll`；
`llc -tail-merge-size=1`（`llvm/test/CodeGen/AArch64/win-shrink-wrap-tail-merge-frames.mir:2`）；
clang 侧 `-mllvm -tail-merge-size=1`（`llvm/test/CodeGen/X86/cfi-inserter-noreturnblock.mir:23`）。

选项分层原则与中端一致（`../opt/infra/pipeline-builder-and-cli.md` 的 `-Xopt` 思路）：
总开关管档位、`-mopt-peephole-rule=` 管单规则（调试/二分）、`-mopt-print-*` 与
`-mopt-stats` 管观测。全部为规划名；在 native 后端（B1–B4）落地之前不进 `bcc-cc1`。

## 7. 测试与验证方案（Testing & Verification）

| # | 类别 | 做法 | 预期 |
|---|---|---|---|
| T1 | 规则单测 | 构造 MIR 片段驱动 `PeepholeMatcher`：每规则 ≥1 命中、≥1 判据拒绝用例（§4 示例的 guard 分支全覆盖） | 改写结果与金 MIR 逐指令一致 |
| T2 | 金文件回归 | `tests/regression/mi/peephole/`：MIR 输入 + `.check` | run-to-run 确定性（roadmap 测试策略 3） |
| T3 | **差分门禁（行为等价）** | 全语料：B5 关 vs 开，native 路径编译执行比对（执行 oracle） | 100% 行为一致；任何红灯以逐规则开关二分 |
| T4 | 金 `.s` 对比 | B5 前后 `.s` 差异逐条归因到规则；`.text` 字节数统计 | 指令数不增（R11 的分支新增除外）；体积向 M6 口径收敛 |
| T5 | **EFLAGS 压力测试** | 语料 `eflags_*.c`：jcc/setcc/cmov 紧邻、窗口内穿插 flag 定义（`sub`/`inc`）、CF/OF 消费者（`jc`/`jo`/`adc`）紧跟 `cmp $0` | R3/R4/R2 全部正确拒绝或改写；对应 LLVM 行为抽查（`llc -O1` 同源程序）一致性 |
| T6 | 对齐语义 | 显式对齐点夹在删除范围中的 R7 用例；对照 `as/` 层 `crosses_align` 行为 | 跨对齐点时 R7 拒绝删除；不跨时正常删除 |
| T7 | 别名安全 | R9 用例：call 夹在两次帧槽写之间、指针写与帧槽别名 | 一律拒绝删除（红线二） |
| T8 | 单 pass 复测 | `-mrun-pass=machine-optimization` 单独运行 vs 全管线内运行 | 结果一致（问题最小化路径） |
| T9 | 量化验收 | `-mopt-stats` + `.text` 字节 | M6 口径：native 体积 ≤2× `llc -O0`（M4 为 3×）；coalescer 后 copy 占比 <10% |
| T10 | 既有基线回归 | 643 项 gtest 全量 + 执行 oracle + `as/` 金字节门禁照常运行 | B5 落地不破坏任何既有 oracle（roadmap 测试策略 1：never lose an oracle） |

**负结果可接受条款**（roadmap M6 的原话精神——"ships only on measured … win; the
negative-result clause stands"，且"scheduler decision documented with numbers either
way"）：R10（相邻保持）与 R11（尾部合并）属可选收益项，若语料实测无可测收益
（R11：<0.5% `.text`；R10：融合对相邻率无提升），允许以**默认关 + 数据文档化**收尾，
不算失败；R1–R9 为正确性中性清理，不适用负结果退出，但每条独立开关保证可二分。

## 8. 可观测性设计（Observability）

统计量（`-mopt-stats`，命名与 LLVM 同类 STATISTIC 对齐）：

```text
$ bcc-cc1 -mbackend=native -O1 -mopt-stats samples/x.c 2>&1 >/dev/null | grep mopt
mopt-RuleApplied[R1-mov-copy]        17    per-rule peephole hits
mopt-RuleApplied[R3-cmp0-test]        6    per-rule peephole hits
mopt-CopyEliminated                   17   redundant copies removed
mopt-DeadEliminated                    9   dead instructions removed by cleanup
mopt-TailsMerged                       3   return-block tails merged
mopt-InstrDelta                      -26   (before 412, after 386)
```

| 统计量 | LLVM 对照口径 | 含义 |
|---|---|---|
| `mopt-RuleApplied[<rule>]` | `PeepholeOptimizer` 各 `Num*` 分族统计 | 每规则命中数 |
| `mopt-CopyEliminated` | `MachineCopyPropagation` 的 copy 删除计数口径 | R1 删除数 |
| `mopt-TailsMerged` | `NumTailMerge`（`BranchFolding.cpp:71`） | R11 合并次数 |
| `mopt-InstrDelta` | 通用 | 前后指令总数差 |

观察改写内容：`-mopt-print-before/-after=machine-optimization`（B0 MIR printer）；
问题最小化走 T8 的单 pass 驱动；LLVM 侧同位对照 `-print-before/-after=peephole-opt`。

两条输出纪律（对齐 roadmap 测试策略 4 的 metrics harness）：其一，统计随规则集走——
新增/删除规则时 `mopt-RuleApplied[...]` 的键集合随之变化，T9 的体积报告按规则名归档，
使"哪条规则贡献了多少体积收益"在任何里程碑都可回溯；其二，`mopt-InstrDelta` 必须
等于各计数代数和（R2 这类"计数不变改质量"的规则在 InstrDelta 记 0，其收益只体现在
T4 的字节统计里），自洽性作为单测断言，防止统计口径漂移。

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| M6-P1 引擎骨架 | B0（MIR 数据模型、MIR printer、单 pass 驱动） | `PeepholeMatcher` + 空规则表 | 空表运行零改动；重扫计数正确；T8 单 pass 复测可用 |
| M6-P2 基础判据 | P1 | `CopyTracker`/`NextFlagDefBeforeUse`/`IsRegDeadAfter` | 红线一/二的判定单测全绿（含负用例） |
| M6-P3 R1（copy） | P2 | 规则 R1 + 统计 | T1/T3 绿；FrameSetup 标记指令不被触碰 |
| M6-P4 R2–R4（flag 族） | P2 | 三条规则 + EFLAGS 压力语料 | T5 全绿；与 `llc -O1` 同源抽查一致 |
| M6-P5 R5–R7（帧/控制流族） | B4（PEI-lite 定形） | 三条规则 + 对齐用例 | T6/T7 绿；`leave`/push-pop 清理只在帧标记窗口内生效 |
| M6-P6 R8–R9（地址/存储族） | P2 | 两条规则 | T1 绿；R9 全部保守拒绝路径有测试 |
| M6-P7 R10/R11（可选） | P5 | 默认关的相邻保持 + 尾部合并 | 打开后 T3 绿；§7 负结果条款下允许文档化关闭 |
| M6-P8 驱动接线 + 差分 | P3–P6 | §6 选项、差分门禁接入 | T3/T4 全语料 100% 一致；643 gtest 基线保持全绿 |
| M6-P9 量化验收报告 | P8 | `-mopt-stats` 数据 + `.text` 体积报告 | T9 达标（≤2×、copy <10%）；规则级数据归档 |

**完成定义**：

1. §7 T1–T8 全绿；T9 达 M6 口径；差分门禁成为常驻 CI 门槛（B5 关/开双跑）。
2. 每条规则有金 MIR 命中/不命中两个方向；红线一/二/三各有专属负用例。
3. R10/R11 的取舍有数据结论（开启或默认关 + 文档化），符合负结果条款。
4. 与 `as/` 层行为解耦：窥孔开关翻转不产生汇编器层的语义差异（仅字节布局随指令
   序列合法变化）。
5. 每条规则的 LLVM 对照（§2.2 表）与不镜像机制（§3.2 表）随实现保持同步：新增规则
   先补对照行与判据负用例，再进 `DefaultPeepholeRules()`；删除规则保留其金文件目录
   并标记 disabled，防止回归语料静默缩水。

### 3.4 与 `as/` 汇编器层的边界

bcc 的"机器级"工作分两层，本 pass 只在编译器层，边界必须显式：

| 事项 | 编译器层（本 pass，B5） | 汇编器层（`src/as/`，B6/已有） |
|---|---|---|
| 分支收缩 | 无（R7 只删多余的直落 `jmp`，不改编码尺寸） | `MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`）做 rel32→rel8 收缩 |
| 对齐 | R7 的 guard：删除范围跨对齐点即拒绝 | `AlignPoint` 填充计算；`crosses_align`（`src/as/mccontext.cc:54` 附近）保守保持 rel32 |
| 指令编码 | 只推理字节长度语义（如 R2 的 REX 前缀收益），不产出字节 | `Encoder` 的 REX/ModRM/SIB 唯一编码真源 |
| 测试 | MIR 金文件 + 行为差分 | 金字节对 `llvm-mc`（既有门禁） |

正交性保证：B5 开关翻转只改变进入 `as/` 的指令序列，不改变任何一条指令的编码规则；
两层各自的测试互不依赖。这也意味着 R7 的"删除范围跨对齐点不删"在汇编器层仍有
第二次保守防线（`crosses_align`），双保险而非单一依赖。

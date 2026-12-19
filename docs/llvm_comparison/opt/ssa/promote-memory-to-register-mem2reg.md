# 提升内存到寄存器（mem2reg：Promote Memory To Register）

> 把只被直接 `load`/`store` 访问的标量 `alloca` 提升为 SSA 寄存器：`load` 替换为最近一次
> `store` 的值，汇合点插入 `phi`，最后删除 `alloca`/`load`/`store`。这是 bcc 优化器收益最大的
> 单个变换——`-O0` 形态下每个局部变量和参数都是 alloca（`optimizer-architecture.md` §3.2 F10）。
>
> | 项 | 内容 |
> |---|---|
> | 优化名称 | 提升内存到寄存器（SSA 构建） |
> | 类别 | SSA/内存到寄存器（`docs/llvm_comparison/README.md` 分类 D） |
> | LLVM Pass | `mem2reg`（`PromotePass`）；核心函数 `llvm::PromoteMemToReg`，被 `SROA` 复用 |
> | 命令行 | `opt -passes=mem2reg`；clang 无独立开关（随 `-O1` 及以上） |
> | 文档类型 | 独立 pass（同时是 SROA 的底层机制） |
> | 依赖 | `ir-mutation-foundation.md`、`cfg-and-dominator-analysis.md`（DominatorTree、DominanceFrontier）、`ir-extensions-roadmap.md` §3.2（volatile 标志，硬前置） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 优化原理（Optimization Overview）

### 1.1 名称、目标与基本原理

**名称**：Promote Memory To Register（SSA construction / variable promotion）。

**目标**：消除“变量在内存里”带来的三类开销——每次读写一条访存指令、阻碍后续值流优化
（InstCombine/SCCP/GVN 只看 SSA 值，不看内存）、寄存器分配压力（地址本身要占寄存器）。

**基本原理**（Cytron 等，*Efficiently Computing Static Single Assignment Form and the Control
Dependence Graph*，TOPLAS 1991）：

1. **可提升性**：一个 `alloca` 可以提升，当且仅当它的地址从不逃逸——所有使用都是把它当作
   *指针操作数*的直接 `load`/`store`，且访问类型与分配类型一致。这样 alloca 相当于一个
   “只有 `load`/`store` 两个操作的方法”的对象，可以整体换成 SSA 值。
2. **放置 phi**：对每个 `alloca`，定义块 = 含有 `store` 的块。在定义块的迭代支配边界
   （iterated dominance frontier, IDF）上放 `phi`；一个块上的 `phi` 本身也是定义，所以要迭代
   到不动点。*修剪*（pruned）变体只在“值活着进入该块”（存在从该块可达、不被别的定义杀死的
   `load`）的 IDF 块上放 phi。
3. **重命名**：从入口沿 CFG 做 DFS，为每个 alloca 维护“当前到达的值”（栈顶）：遇到 `load`
   替换为当前值；遇到 `store` 把当前值更新为存储值并删除 `store`；进入某块时先用前驱边上的
   当前值填充该块 phi 的对应入口。没有到达定义的 `load` 得到 `undef`（C 语言读取未初始化值）。

**适用场景**：几乎全部标量局部变量、参数 spill 槽（`%x.addr` 模式）、临时聚合体中的标量
（由 SROA 切分后调用本算法）。

### 1.2 触发条件、前置条件与限制

**可提升条件**（全部满足）：

| # | 条件 | 不满足时的后果 |
|---|---|---|
| C1 | `alloca` 位于入口块 | 其使用者可能不被 alloca 支配（使用在 alloca 之前执行） |
| C2 | 分配类型是一等标量：整数 `i1/i8/i16/i32/i64`、`float`/`double`、`ptr` | 聚合类型（数组/结构体）不能作为 SSA 值整体提升——交给 SROA 切分 |
| C3 | 所有使用都是 `load`/`store`，且 alloca 是其**指针操作数**（`load` 的操作数 0，`store` 的操作数 1） | 出现任一其他使用（传地址、`gep`、`icmp`、作为 `call` 实参）即地址逃逸 |
| C4 | `load` 的结果类型与 `store` 的值类型都等于分配类型 | 部分或类型双关访问（如经 `i8` 逐字节读写）破坏“一个对象一个值”的假设 |
| C5 | 访问不是 `volatile`/`atomic` | 这些访问的次数与顺序是可观察行为（红线 R1） |

**前置基础设施**：

- IR 变更基础（`ir-mutation-foundation.md`）：`Use` 链表、`PrependPhi`、`EraseInstruction`、
  `PhiNode` 入口增删。
- DominatorTree 与 DominanceFrontier（`cfg-and-dominator-analysis.md`）。
- **volatile/atomic 标志**（`ir-extensions-roadmap.md` §3.2）：bcc 当前把 `volatile` 访问降级为
  普通 `load`/`store`（`optimizer-architecture.md` §3.2 F16），IR 无法表达 C5。在该标志落地并把
  mem2reg 接入检查之前，不得在默认管线中启用本 pass。

**限制**：

- 不处理数组/结构体（SROA 负责），不处理动态大小的 `alloca`（bcc 的 `alloca` 无数组长度操作数，
  天然不存在）。
- 不改变 CFG，不改变函数签名或调用约定。
- 输入含不可达块时（F11），不可达块里的使用不会被重命名访问到（见 §3.5）。

### 1.3 优化前后 IR 对比

**(a) 优化前：真实 bcc `-O0` 输出**（`cc_dump -emit-ir /tmp/optdoc/samples/loop_sum.c`）：

```llvm
define i32 @sum(i32 %n) {
entry:
  %retval = alloca i32, align 4
  %n.addr = alloca i32, align 4
  %s = alloca i32, align 4
  %i = alloca i32, align 4
  store i32 %n, ptr %n.addr, align 4
  store i32 0, ptr %s, align 4
  store i32 0, ptr %i, align 4
  br label %while.cond

while.cond:
  %0 = load i32, ptr %i, align 4
  %1 = load i32, ptr %n.addr, align 4
  %cmp = icmp slt i32 %0, %1
  br i1 %cmp, label %while.body, label %while.end

while.body:
  %2 = load i32, ptr %s, align 4
  %3 = load i32, ptr %i, align 4
  %add = add i32 %2, %3
  store i32 %add, ptr %s, align 4
  %4 = load i32, ptr %i, align 4
  %inc = add i32 %4, 1
  store i32 %inc, ptr %i, align 4
  br label %while.cond

while.end:
  %5 = load i32, ptr %s, align 4
  store i32 %5, ptr %retval, align 4
  br label %return

6:
  br label %return

return:
  %7 = load i32, ptr %retval, align 4
  ret i32 %7
}
```

**(b) LLVM 23.1.8 实测**（`opt -S -passes=mem2reg`）：

```llvm
define i32 @sum(i32 %n) {
entry:
  br label %while.cond

while.cond:                                       ; preds = %while.body, %entry
  %s.0 = phi i32 [ 0, %entry ], [ %add, %while.body ]
  %i.0 = phi i32 [ 0, %entry ], [ %inc, %while.body ]
  %cmp = icmp slt i32 %i.0, %n
  br i1 %cmp, label %while.body, label %while.end

while.body:                                       ; preds = %while.cond
  %add = add i32 %s.0, %i.0
  %inc = add i32 %i.0, 1
  br label %while.cond

while.end:                                        ; preds = %while.cond
  br label %return

0:                                                ; No predecessors!
  br label %return

return:                                           ; preds = %0, %while.end
  ret i32 %s.0
}
```

4 个 `alloca`、9 条 `load`/`store` 全部消失；`%s`、`%i` 在循环头变成 `phi`；`%n` 直接使用参数值；
`%retval` 的 `load`/`store` 对消失，`return` 块直接返回 `%s.0`。注意**不可达块 `0:` 没有被删除**
——mem2reg 不改 CFG，这是 SimplifyCFG 的工作。

**(c) bcc 目标 IR**：与 (b) 相同，仅有两处命名差异——bcc 打印器把 phi 命名为 `%s`、`%i`
（提示名去重规则，`src/ir/ir_printer.cc:378-390`，LLVM 用 `%s.0`），不可达块沿用 bcc 的编号（`6:`）。

**(d) 不满足条件的例子**（`int x = 1; use(&x); return x;`，实测）：

```llvm
define i32 @escape() {
entry:
  %x = alloca i32, align 4
  store i32 1, ptr %x, align 4
  call void @use(ptr %x)
  %0 = load i32, ptr %x, align 4
  br label %return
  …
  ret i32 %0
}
```

`%x` 被用作 `call` 的实参（违反 C3），保持原样；`%retval` 等其余 alloca 照常提升。

### 1.4 对编译时间、运行性能与代码体积的影响

| 维度 | 方向 | 量级与依据 |
|---|---|---|
| 编译时间 | 略增 | 算法对“指令数 + 边数”近似线性（phi 放置用 IDF；重命名访问每条指令一次）。LLVM 统计口径见 §8 |
| IR 规模 | 显著减少 | 上例 4 个 alloca + 9 条访存 → 2 条 phi；bcc 的 `-O0` 形态下每个局部变量至少一写一读 |
| 运行性能 | 显著提升（通过后端） | 消除访存与地址计算，并让后续的 InstCombine/SCCP/GVN/LICM 有值可追——没有 mem2reg，这些 pass 在 bcc 的 `-O0` 形态上几乎无事可做（实测：`opt -passes=sccp` 单独跑在 bcc `-O0` IR 上零改动；先跑 mem2reg 后才能常量传播） |
| 代码体积 | 减小 | 少了 `alloca`（栈调整）与访存指令；新增的 `phi` 在寄存器分配后通常只是寄存器合并 |
| 寄存器压力 | 略增 | 变量的生命周期从“整个函数”缩短为“首次使用到末次使用”，通常反而降低压力 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 Pass 名称与源码路径

| 项 | 内容 |
|---|---|
| 注册名 | `FUNCTION_PASS("mem2reg", PromotePass())`（`llvm/lib/Passes/PassRegistry.def:497`） |
| pass 包装 | `llvm/lib/Transforms/Utils/Mem2Reg.cpp`：`PromotePass::run`（:61）——收集可提升 alloca 后调用 `PromoteMemToReg` |
| 核心实现 | `llvm/lib/Transforms/Utils/PromoteMemoryToRegister.cpp`（1237 行）：`isAllocaPromotable`（:66）、`AllocaInfo`/`AnalyzeAlloca`（:203/235）、`promoteSingleBlockAlloca`（:677）、`PromoteMem2Reg::run`（:771）、`ComputeLiveInBlocks`（:1010）、`QueuePhiNode`（:1079）、`RenamePass` |
| 对外接口 | `llvm/include/llvm/Transforms/Utils/PromoteMemToReg.h:32,41`：`isAllocaPromotable`、`llvm::PromoteMemToReg(ArrayRef<AllocaInst*>, DominatorTree&, AssumptionCache*)` |
| 依赖的 IDF | `llvm/include/llvm/Analysis/IteratedDominanceFrontier.h`（`ForwardIDFCalculator`） |
| 逆向工具 | `llvm/lib/Transforms/Scalar/Reg2Mem.cpp`（`reg2mem`，把所有 SSA 值降回栈，用于测试/调试） |
| 使用者 | `SROA`（`llvm/lib/Transforms/Scalar/SROA.cpp`，切分后调用提升）、`GlobalOpt` 清理段（`function(mem2reg,instcombine,simplifycfg)`） |

**命令行语法的历史差异**：LLVM ≤ 12 支持 `opt -mem2reg`（legacy PM 语法）；23.x 实测报错
`The 'opt -passname' syntax for the new pass manager is not supported, please use 'opt -passes=<pipeline>'`。

### 2.2 核心算法与关键数据结构

```cpp
struct AllocaInfo {                       // PromoteMemoryToRegister.cpp:203
  AllocaInst *AI;
  Type *Ty;
  SmallVector<BasicBlock*, 32> DefiningBlocks;   // 含 store 的块
  SmallVector<Use*, 32> Uses;
  bool OnlyUsedInOneBlock;
  void AnalyzeAlloca(AllocaInst *AI);            // :235
};
```

`PromoteMem2Reg` 的成员（按用途分组）：

| 成员 | 用途 |
|---|---|
| `Allocas`、`AllocaNum`、`AllocaLookup` | 待提升 alloca 及其编号 |
| `IncomingVals`（`VectorSplittingInfo`→ 实际是每个 alloca 一个 `Value*` 槽） | 重命名时“当前到达的值”，初值 `UndefValue` |
| `NewPhiNodes`（`DenseMap<BasicBlock*, PHINode*>` 的链表变体）、`PhiToAllocaMap` | 已放置的 phi 及其所属 alloca |
| `Visited`（`BitVector`，按块编号）、`Worklist`（`RenamePassData{BB, Pred}`） | 重命名的 DFS 工作表（显式栈，避免递归） |
| `LargeBlockInfo`（:330） | 超大块的“使用所在块”缓存，避免反复扫描 |
| `ForwardIDFCalculator IDF`（`run()` 内，:780） | phi 放置 |

**`isAllocaPromotable`**（:66）：`ArrayType` → `false`（数组不可整体提升）；其他类型要求
`isInteger(8)` 或 `isFloatingPoint` 或 `isPointerTy` **或**向量类型 → 允许；其余（如结构体、
`[N x T]`、`x86_mmx`、标量但位宽不是 8 的倍数的 `addrspace`…）→ `false`。本质是“类型能放进
寄存器”。

### 2.3 执行流程

`PromotePass::run`（`Mem2Reg.cpp:61`）→ 收集入口块中可提升的 `alloca` → `PromoteMemToReg(Allocas, DT, AC)`
→ `PromoteMem2Reg(Allocas, DT, AC).run()`：

```
run():
  for AI in Allocas:                              # 第一遍：逐个分析 + 快路径
    removeIntrinsicUsers(AI)                      # llvm.lifetime/start/end 等
    if AI.use_empty(): erase; NumDeadAlloca++; remove from list; continue
    Info.AnalyzeAlloca(AI)
    if 只有一个定义块 (一次 store):
        promoteSingleStoreAlloca (SSAUpdater); NumSingleStore++; continue
    if Info.OnlyUsedInOneBlock:
        promoteSingleBlockAlloca(...); NumLocalPromoted++; continue
    DefBlocks  = Info.DefiningBlocks
    LiveInBlocks = ComputeLiveInBlocks(AI, Info, DefBlocks)   # 修剪：值活着进入的块
    IDF.setDefiningBlocks(DefBlocks); IDF.setLiveInBlocks(LiveInBlocks)
    PHIBlocks = IDF.calculate()                   # 逆序支配边界，迭代到不动点（剪枝）
    for BB in sort(PHIBlocks): QueuePhiNode(BB, AllocaNo)     # phi 先于任何重命名创建
  if Allocas empty: return                        # 全部走了快路径
  IncomingVals[i] = UndefValue                    # 每个 alloca 的当前值
  pushToWorklist(entry, nullptr)
  while Worklist: RenamePass(BB, Pred)            # 第二遍：重命名
  for A in Allocas: RAUW(剩余使用 → poison); erase
  反复 simplifyInstruction(新 phi) 直到不动点      # 例：[1, %then], [undef, %else] → 1
  为 phi 补齐缺失前驱的 poison 入口（不可达前驱）
```

`RenamePass(BB, Pred)`：

```
  if BB 的第一条指令是属于某 alloca 的 phi:
      NumEdges = count(successors(Pred), BB)      # 多条边 Pred→BB 各占一个入口
      for 每条这样的 phi (连续位于块顶):
          for i in 0..NumEdges: phi.addIncoming(IncomingVals[alloca], Pred)
          IncomingVals[alloca] = phi              # phi 是本块内的新定义
  if Visited[BB]: return
  for I in BB 的非终结指令:
      if I 是 load 且指针操作数 ∈ Allocas:  I.RAUW(IncomingVals[a]); erase
      if I 是 store 且指针操作数 ∈ Allocas: IncomingVals[a] = 存储值; erase
  for S in reverse(successors(BB)): pushToWorklist(S, BB)
```

### 2.4 依赖的 Analysis Pass 与 Transformation Pass

| 依赖 | 类型 | 用途 |
|---|---|---|
| `DominatorTreeAnalysis`（`domtree`） | 分析（必需） | IDF 的输入 |
| `AssumptionCacheAnalysis`（`assumptions`） | 分析（可选） | `convertMetadataToAssumes`：把 load 上的 `!nonnull` 元数据转成 `assume`（bcc 无 metadata，不需要） |
| `ForwardIDFCalculator` | 工具 | phi 放置 |
| `SSAUpdater`（`llvm/lib/Transforms/Utils/SSAUpdater.cpp`） | 工具 | 单次存储快路径 |
| `simplifyInstruction`（`llvm/lib/Analysis/InstructionSimplify.cpp`） | 工具 | 清理平凡 phi |
| `PreservedAnalyses` | — | pass 不改 CFG，返回 `all()`，只失效 `AA`（内存状态变了） |

被依赖：`SROA`、`GlobalOpt`（清理段）、`LoopRotate`/`LICM` 等（它们要求循环头是 phi 形态的归纳变量）。

### 2.5 在 Pass Pipeline 中的位置

LLVM 23.1.8 默认管线（`opt -O<n> -print-pipeline-passes` 实测，完整文本见 `docs/llvm_comparison/README.md` 附录 A）：

| 级别 | 出现位置 |
|---|---|
| `-O0` | 不出现 |
| `-O1`/`-O2`/`-O3` | 仅一次：模块化简阶段 `… ipsccp called-value-propagation globalopt function(mem2reg,instcombine,simplifycfg) …`（`globalopt` 之后的清理段） |
| `-Os`/`-Oz` | 同 `-O2`（属性驱动） |

**为什么只出现一次**：`sroa<modify-cfg>` 在管线更早的位置（入口处的 `function(… sroa early-cse …)`
以及内联后的函数化简管线）已经完成了绝大部分提升——SROA 切分聚合体之后调用同一套提升代码
（实测 `opt -passes=sroa` 单独跑在 bcc `-O0` IR 上，结果中 `alloca` 数量为 0）。

对 bcc 的含义：**mem2reg 是 SROA 的底层机制**。bcc 的管线在 `sroa` 的位置调用 SROA（切分 +
mem2reg），独立的 `mem2reg` 保留给 `-passes=mem2reg`、`globalopt` 之后的清理段，以及 SROA 落地
之前的过渡期（`optimizer-architecture.md` §6.2）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本 pass 中的角色 |
|---|---|---|
| `AllocaInst::GetAllocatedType()`、`GetAlign()` | `include/bcc/ir/instruction.hh:118-135` | C2/C4 的类型检查 |
| `LoadInst::GetPointer()`、`StoreInst::GetValueOperand()/GetPointer()` | `instruction.hh:138-173` | C3/C4：识别使用形态 |
| `PhiNode::AddIncoming`、`GetIncomingValue/Block` | `instruction.hh:339-355`、`src/ir/instruction.cc:118-125` | 创建 phi、填入口 |
| `IRContext::GetUndef(type)` | `include/bcc/ir/ir_context.hh:72` | 未初始化读的到达值 |
| 所有 alloca 都在入口块顶部 | `include/bcc/ir/ir_builder.hh:29-46`（`alloca_block_`） | C1 对 codegen 输出天然成立（pass 仍要检查） |
| `IRPrinter` 对 phi 的打印 | `src/ir/ir_printer.cc:242-250` | 测试断言的依据 |

**需要新增（提案 API，定义见 §4）**：

| 需要 | 由谁提供 | 状态 |
|---|---|---|
| 枚举一个 alloca 的全部使用（`Value::uses()`、`UseEmpty()`） | `ir-mutation-foundation.md` §4.2 | 提案 |
| 在块顶插入 phi（`BasicBlock::PrependPhi`） | `ir-mutation-foundation.md` §4.4 | 提案 |
| `load`/`store` 的 RAUW + 删除（`ReplaceAllUsesWith`、`EraseInstruction`） | 同上 §4.2–4.4 | 提案 |
| 支配树与支配边界 | `cfg-and-dominator-analysis.md` | 提案 |
| `volatile`/`atomic` 标志（C5） | `ir-extensions-roadmap.md` §3.2 | 提案（硬前置） |
| pass 骨架、统计、remark | `pass-manager.md`、`observability.md` | 提案 |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 可提升类型 | 向量、任意 8 的倍数宽度的整数、`addrspace` 指针等 | 仅 `i1/i8/i16/i32/i64`、`float/double`、`ptr` | bcc 类型系统只有这些（F19） |
| phi 放置 | `ForwardIDFCalculator`（带剪枝、按块编号排序） | 同一算法：`ComputeLiveInBlocks` + 迭代支配边界，用 `DominanceFrontier` 分析提供的 `Frontiers(bb)` | 算法相同；bcc 的支配边界按 CHK 论文一次性计算 |
| 快路径 | 单次存储（SSAUpdater）、单块内使用 | **只实现单块内使用**；单次存储走通用路径 | bcc 函数很小，SSAUpdater 是另一套需要维护的机制；通用路径对单次存储同样正确 |
| `removeIntrinsicUsers` | 删除 `llvm.lifetime.*` 等 | 不需要 | bcc 无 intrinsic（F15） |
| DebugLoc/`!nonnull`/AA 元数据维护 | 大量代码 | 不需要 | bcc 无 metadata（F15）、无 DebugLoc（F18） |
| 剩余使用的替换 | `poison` | `undef` | bcc 只有 `undef` |
| 不可达前驱的 phi 入口 | 补 `poison` | 补 `undef` | 同上 |
| 统计量 | 4 个 | 4 个同名 + `NumLoadRemoved`/`NumStoreRemoved` | 观测“改了哪些指令” |
| 未提升原因 | 无 | `NotPromotable` 分析 remark + 原因枚举 | `observability.md` §4.5 的义务 |

### 3.3 算法流程

```
PromotePass::Run(f, fam):
  1. dt = fam.GetResult<DominatorTreeAnalysis>(f)
  2. entry = f.GetEntryBlock()
  3. candidates = []
     for inst in entry 的指令序列，直到第一条非 alloca:
         if IsAllocaPromotable(alloca): candidates.push(alloca)
         else: EmitNotPromotableRemark(alloca, reason)
  4. changed = PromoteMemToReg(candidates, dt).Run()
  5. return changed ? None().Preserve<DominatorTreeAnalysis>() : All()
```

`PromoteMemToReg::Run()`：

```
阶段一（分析 + 快路径），对每个 alloca:
   uses = alloca.uses()
   若 uses 为空             → 删除 alloca；NumDeadAlloca++；continue
   若全部使用位于同一个块 B  → 单块提升：
        cur = undef；按顺序扫描 B 的指令：
          load  → load.RAUW(cur)；删除；NumLoadRemoved++
          store → cur = 存储值；删除；NumStoreRemoved++
        删除 alloca；NumLocalPromoted++；continue
   defining_blocks = { 使用所在块 | 使用是 store }
   对其余 alloca 记录到 alloca_info

阶段二（phi 放置），对每个存活的 alloca_info：
   live_in = ComputeLiveInBlocks(alloca, defining_blocks)
   phi_blocks = IteratedFrontier(defining_blocks, live_in)     # 剪枝 IDF
   for bb in phi_blocks（按逆后序）:
       phi = PhiNode(allocated_type, name=alloca 的名字提示)
       bb.PrependPhi(phi)；NumPHIInsert++
       phi_of[{bb, alloca}] = phi

阶段三（重命名）:
   incoming[alloca] = undef
   worklist = [(entry, nullptr)]; visited = {}
   while (bb, pred) = worklist.pop_back():
       if pred != nullptr:
           k = 从 pred 到 bb 的边数             # switch 的多个 case 指向同一块时 > 1
           for phi in bb 顶部连续的、属于本批 alloca 的 phi:
               for j in 0..k: phi.AddIncoming(incoming[alloca_of(phi]], pred)
       if bb in visited: continue
       visited += bb
       for inst in bb（跳过 phi）:
           if inst 是 load 且指针是本批 alloca: inst.RAUW(incoming[a]); 删除
           if inst 是 store 且指针是本批 alloca: incoming[a] = 存储值; 删除
       for s in successors(bb) 的逆序: worklist.push((s, bb))

阶段四（收尾）:
   for a in 存活 alloca: a.RAUW(undef); 删除 a         # 只剩不可达块中的使用
   for phi in 新 phi: 若 simplify 后平凡（全部入口相同/含单个 undef）→ RAUW + 删除
   for phi in 新 phi: 为没有入口的前驱补 undef 入口
```

### 3.4 关键伪代码

```cpp
// C3/C4/C5：alloca 的一个使用是否是“把它当指针操作数、访问类型一致、非 volatile”的
// load/store。任何其他使用形态都是地址逃逸。
bool CheckUse(const ir::AllocaInst* alloca, const ir::Use& u,
              NotPromotableReason* reason) {
  ir::Instruction* user = u.GetUser();
  const ir::Type* ty = alloca->GetAllocatedType();
  switch (user->GetOpcode()) {
    case ir::Opcode::kLoad: {
      const auto* load = static_cast<const ir::LoadInst*>(user);
      if (u.GetOperandIndex() != 0 || load->GetPointer() != alloca) break;
      if (load->GetType() != ty) { *reason = NotPromotableReason::kAccessTypeMismatch; return false; }
      if (load->IsVolatile()) {                    // ir-extensions-roadmap.md §3.2
        *reason = NotPromotableReason::kVolatileAccess;
        return false;
      }
      return true;
    }
    case ir::Opcode::kStore: {
      const auto* store = static_cast<const ir::StoreInst*>(user);
      if (u.GetOperandIndex() != 1 || store->GetPointer() != alloca) break;
      if (store->GetValueOperand()->GetType() != ty) {
        *reason = NotPromotableReason::kAccessTypeMismatch;
        return false;
      }
      if (store->IsVolatile()) {                   // ir-extensions-roadmap.md §3.2
        *reason = NotPromotableReason::kVolatileAccess;
        return false;
      }
      return true;
    }
    default:
      break;
  }
  *reason = NotPromotableReason::kEscapedAddress;
  return false;
}
```

```cpp
// 阶段三的核心：进入一个块时填 phi，再扫描指令。
void PromoteMemToReg::RenameBlock(ir::BasicBlock* bb, ir::BasicBlock* pred) {
  if (pred) {
    unsigned edges = CountEdges(pred, bb);              // switch 多 case 指向同一块
    for (ir::PhiNode* phi = FirstPhi(bb); phi; phi = NextPhi(phi)) {
      auto it = phi_alloca_.find(phi);
      if (it == phi_alloca_.end()) break;               // 非本批 phi
      for (unsigned e = 0; e < edges; ++e)
        phi->AddIncoming(incoming_[it->second], pred);
      incoming_[it->second] = phi;
    }
  }
  if (!visited_.insert(bb).second) return;
  for (ir::Instruction* inst = FirstNonPhi(bb); inst; /* 在循环内推进 */) {
    ir::Instruction* next = NextInBlock(inst);
    if (auto* load = inst->As<ir::LoadInst>()) {
      if (unsigned a = IndexOfAlloca(load->GetPointer()); a != kNoAlloca) {
        load->ReplaceAllUsesWith(incoming_[a]);
        bb->EraseInstruction(load);
        ++NumLoadRemoved;
      }
    } else if (auto* store = inst->As<ir::StoreInst>()) {
      if (unsigned a = IndexOfAlloca(store->GetPointer()); a != kNoAlloca) {
        incoming_[a] = store->GetValueOperand();
        bb->EraseInstruction(store);
        ++NumStoreRemoved;
      }
    }
    inst = next;
  }
  for (ir::BasicBlock* s : ReverseSuccessors(bb)) worklist_.emplace_back(s, bb);
}
```

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | **不可达块**（F11：`return` 之后的匿名块、`sw.body`）中的 `load`/`store` | 重命名从入口出发永远不访问它们。收尾阶段把这些残余使用 RAUW 为 `undef` 指针并删除 alloca；残余的 `load`/`store` 留给 SimplifyCFG 删除不可达块。**分析阶段不把不可达块的 `store` 计入 `defining_blocks`**（否则会在可达区域放置多余 phi） |
| E2 | 同一前驱的多条边（`switch` 的两个 case 指向同一块） | 每条边一个入口（LLVM 语义）；`GetIncomingIndexForBlock` 只返回第一个 |
| E3 | 读取前无定义（`int x; return x;` 或某条路径上未初始化） | 到达值为 `undef`；`(a)` 中 LLVM 实测 `int x; if (c) x = 1; return x;` 的 phi `[1, %then], [undef, %else]` 被化简为 `1`——合法，因为 `undef` 可取任意值 |
| E4 | `alloca` 不在入口块 | 由 pass 创建的指令可能如此；判为不可提升（原因 `kNotInEntryBlock`） |
| E5 | 位域访问 | codegen 对位域的访问是“`load` 整个存储单元 + `shl/ashr/and`”，存储单元是 `p->f`（指针来自参数），不是 alloca；局部位域结构体是聚合 alloca，不提升（交给 SROA） |
| E6 | `volatile` 局部变量 | **硬前置**：IR 标志落地前不得启用（§1.2 C5） |
| E7 | `_Bool` 局部 | 类型是 `i8`（`codegen_types.cc`），正常提升 |
| E8 | 大函数栈深 | 显式工作表而非递归 DFS（与 LLVM 相同） |
| E9 | phi 的入口块不是前驱（多边/不可达前驱） | 收尾补 `undef`；Verifier 检查“每个前驱至少一个入口” |
| E10 | 与后续 pass 的顺序 | 必须**先于**依赖 SSA 值的 pass（InstCombine、SCCP、GVN、LICM）；在默认管线中紧跟 SROA |

**风险**：phi 放置与重命名不一致会产生“phi 入口值在其入口块末尾不支配该边”的 IR——
Verifier 的 phi 支配性检查 + `-verify-each` 是第一道防线；差分执行是第二道。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

```cpp
// include/bcc/opt/utils/mem2reg.hh
#pragma once
#include <map>
#include <set>
#include <vector>

#include "bcc/opt/analysis/dominators.hh"
#include "bcc/ir/instruction.hh"

namespace bcc::opt {

/// Why an alloca was left alone (used for remarks and tests).
enum class NotPromotableReason : uint8_t {
  kNone,             ///< promotable
  kNotInEntryBlock,  ///< C1
  kAggregateType,    ///< C2
  kEscapedAddress,   ///< C3
  kAccessTypeMismatch,  ///< C4
  kVolatileAccess,   ///< C5 (after ir-extensions §3.2)
};

/// C1–C5, computed by walking the alloca's use list.
NotPromotableReason CheckPromotable(const ir::AllocaInst* alloca);
bool IsAllocaPromotable(const ir::AllocaInst* alloca) {
  return CheckPromotable(alloca) == NotPromotableReason::kNone;
}

struct AllocaInfo {
  ir::AllocaInst* alloca = nullptr;
  const ir::Type* value_type = nullptr;
  std::vector<ir::BasicBlock*> defining_blocks;   ///< blocks containing a reachable store
  std::vector<ir::BasicBlock*> using_blocks;      ///< blocks containing any use
  bool only_used_in_one_block = false;
};

}  // namespace bcc::opt
```

### 4.2 Pass 与内部类定义

```cpp
namespace bcc::opt {

/// The algorithm object (llvm::PromoteMem2Reg). Allocas must satisfy
/// IsAllocaPromotable and belong to the function that `dt` describes.
class PromoteMemToReg {
 public:
  PromoteMemToReg(std::vector<ir::AllocaInst*> allocas, const DominatorTree& dt);

  /// Runs all four phases. Returns true if anything changed.
  bool Run();

  // --- 统计（供 pass 汇总） ---
  struct Counts {
    unsigned dead_allocas = 0, local_promoted = 0, phi_inserted = 0;
    unsigned loads_removed = 0, stores_removed = 0;
  };
  const Counts& GetCounts() const { return counts_; }

 private:
  bool AnalyzeAlloca(AllocaInfo& info);
  bool PromoteSingleBlockAlloca(const AllocaInfo& info);
  std::set<ir::BasicBlock*> ComputeLiveInBlocks(const AllocaInfo& info);
  void PlacePhis(const AllocaInfo& info, unsigned alloca_index);
  void RenameBlock(ir::BasicBlock* bb, ir::BasicBlock* pred);
  void Finish();

  std::vector<ir::AllocaInst*> allocas_;
  const DominatorTree& dt_;
  std::map<ir::BasicBlock*, std::vector<ir::PhiNode*>> phis_;   // block → phis (top of block)
  std::map<const ir::PhiNode*, unsigned> phi_alloca_;
  std::vector<const ir::Value*> incoming_;
  std::set<ir::BasicBlock*> visited_;
  std::vector<std::pair<ir::BasicBlock*, ir::BasicBlock*>> worklist_;
  Counts counts_;
};

/// The pass registered as "mem2reg".
struct PromotePass {
  static constexpr std::string_view kName = "mem2reg";
  static bool IsRequired() { return false; }

  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam) {
    const DominatorTree& dt = fam.GetResult<DominatorTreeAnalysis>(f);
    std::vector<ir::AllocaInst*> promotable;
    for (ir::Instruction* i : AllocasAtTopOfEntry(f)) {
      auto reason = CheckPromotable(i->As<ir::AllocaInst>());
      if (reason == NotPromotableReason::kNone) {
        promotable.push_back(i->As<ir::AllocaInst>());
      } else {
        EmitNotPromotableRemark(f, i, reason);
      }
    }
    if (promotable.empty()) return PreservedAnalyses::All();
    PromoteMemToReg promoter(std::move(promotable), dt);
    if (!promoter.Run()) return PreservedAnalyses::All();
    BumpStatistics(promoter.GetCounts());
    // CFG untouched: the dominator tree is still valid. Memory state changed.
    return PreservedAnalyses::None().Preserve<DominatorTreeAnalysis>();
  }
};

/// Entry-point for other passes (SROA), mirrors llvm::PromoteMemToReg.
bool PromoteMemoryToRegister(const std::vector<ir::AllocaInst*>& allocas,
                             const DominatorTree& dt);
}  // namespace bcc::opt
```

### 4.3 所有权、生命周期、模块依赖与调用关系

- `PromoteMemToReg` 是栈对象：持有 alloca 指针的副本、phi 表、工作表；`Run()` 结束即失效。
- 新建的 `phi` 通过 `BasicBlock::PrependPhi(std::unique_ptr<PhiNode>)` 立即转移给所在块
  （`ir-mutation-foundation.md` §4.4）；pass 内只保存裸指针。
- 被删除的 `load`/`store`/`alloca` 经 `EraseInstruction` 由块析构；删除前必须 `UseEmpty()`。
- 模块依赖：`bcc_opt/utils/mem2reg.cc` → `bcc_opt/analysis/dominators`、`bcc_ir`。
  不依赖前端，不依赖 AST。
- 调用关系：`PromotePass::Run` → `PromoteMemToReg::Run` → `BasicBlock::PrependPhi` /
  `Value::ReplaceAllUsesWith` / `BasicBlock::EraseInstruction`；`SROA` →
  `PromoteMemoryToRegister`（库入口）。

### 4.4 关键 API 使用示例

```cpp
// 单元测试中单独使用算法对象（绕过 pass 管理器）
ir::Function* f = module.GetFunction("sum");
DominatorTree dt = DominatorTree::Compute(*f);
std::vector<ir::AllocaInst*> allocas = CollectPromotableEntryAllocas(*f);
bool changed = opt::PromoteMemoryToRegister(allocas, dt);
EXPECT_TRUE(changed);
EXPECT_EQ(opt::CollectIRStats(*f).allocas, 0u);
```

```cpp
// SROA 切分之后的调用
for (ir::AllocaInst* split : new_scalar_allocas)
  if (opt::IsAllocaPromotable(split)) promotable.push_back(split);
opt::PromoteMemoryToRegister(promotable, dt);
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/utils/mem2reg.hh` | 新增 | `CheckPromotable`、`AllocaInfo`、`PromoteMemToReg`、`PromoteMemoryToRegister`、`NotPromotableReason` | 算法对 SROA 可复用 |
| `src/opt/utils/mem2reg.cc` | 新增 | 四个阶段的实现 + `STATISTIC` | 实现 |
| `include/bcc/opt/ssa/promote_pass.hh` | 新增 | `PromotePass` | pass 包装 |
| `src/opt/ssa/mem2reg_pass.cc` | 新增 | `PromotePass::Run` | 注册入口 |
| `src/opt/pass_registry.cc` | 修改：追加 `registry.RegisterFunctionPass("mem2reg", …)` | 文本管线可选中 | 注册 |
| `src/opt/pipeline.cc` | 修改：`BuildModuleSimplificationPipeline` 的 `globalopt` 之后加 `function(mem2reg,instcombine,simplifycfg)`；过渡期（SROA 未落地）在 O1/O2/O3 的入口段以 `mem2reg` 代替 `sroa` | 默认管线 | 级别归属 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入两个 `.cc` | 构建 | — |
| `tests/unittest/opt/mem2reg_test.cc` | 新增 | §7.2 的用例 | 验证 |
| `tests/regression/opt/mem2reg/*.c` + `*.check` | 新增 | §7.4 | 回归 |
| `tests/CMakeLists.txt` | 修改：把测试文件加入 `bcc_opt_test`、`add_subdirectory(regression/opt)` | 接入 | — |

**不修改** `src/codegen/*`（本 pass 不要求 codegen 变化）与 `src/ir/*`（所需 API 由
`ir-mutation-foundation.md` 一次性提供）。集成方式：仅通过 `RegisterAllPasses` 与 `pipeline.cc`。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 单独运行（新 PM 语法；LLVM 13+）
opt -S -passes=mem2reg -o after.ll before.ll
opt -p=mem2reg -S before.ll | less

# 观察效果：打印前后 IR（注意 -print-before=<x> 要用类名 PromotePass）
opt -passes=mem2reg -print-before=PromotePass -print-after=PromotePass -disable-output before.ll

# 在默认管线中的位置
opt -O2 -print-pipeline-passes -disable-output before.ll | tr ',' '\n' | grep -n mem2reg

# LLVM ≤ 12 的旧语法（23.x 已报错，仅作历史参考）
opt -mem2reg -S before.ll
```

clang 没有单独控制 mem2reg 的选项；`-O1` 及以上生效。`-O0` 不运行。

### 6.2 与优化级别的关系

| 级别 | 是否运行 | 说明 |
|---|---|---|
| `-O0` | 否 | 只做强制内联 |
| `-O1`/`-O2`/`-O3` | 是 | 独立的 `mem2reg` 在 `globalopt` 之后出现一次；其余提升由 `sroa` 完成 |
| `-Os`/`-Oz` | 是 | 同 `-O2`（23.x：`opt -Os/-Oz` 已移除，clang 以 `optsize`/`minsize` 属性驱动 O2 管线） |

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 单独运行 | `cc_dump -emit-ir -passes=mem2reg t.c` |
| 与化简联动 | `cc_dump -emit-ir -passes='function(simplifycfg,mem2reg,instsimplify)' t.c` |
| 默认管线 | `cc_dump -emit-ir -O1 t.c`（`default<O1>` 含 `sroa`；SROA 落地前为 `mem2reg`） |
| 禁用 | `cc_dump -emit-ir -O1 -disable-mem2reg t.c` |
| 查看统计 | `cc_dump -emit-ir -O1 -stats t.c 2>&1 >/dev/null \| grep mem2reg` |
| 未提升原因 | `cc_dump -emit-ir -passes=mem2reg -pass-remarks-analysis=mem2reg t.c` |

调节选项：本 pass 没有阈值类参数（算法是精确的）。唯一开关是 `-disable-mem2reg`。
在 bcc 的管线中它属于**独立 pass**，同时是 `sroa` 的组成部分。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 输入要点 | 预期 |
|---|---|---|---|---|
| T1 | 直线代码单块使用 | 正常 | `int f(int a,int b){int x=a+1;int y=x*2;x=y-b;return x;}` | 无 `alloca`/`load`/`store`（单块快路径） |
| T2 | 循环变量 | 正常 | `while` 累加（§1.3 的 `sum`） | 循环头两个 `phi`；无 `alloca` |
| T3 | 分支汇合 | 正常 | `int x=1; if(c) x=2; return x;` | `if.end` 一个 `phi i32 [ 1, %entry ], [ 2, %if.then ]` |
| T4 | 未初始化读 | 边界 | `int x; if(c) x=1; return x;` | `ret i32 1`（phi 含 `undef` 入口后被化简）；`int x; return x;` → `ret i32 undef` |
| T5 | 地址逃逸 | 不触发 | `int x=1; use(&x); return x;` | `%x` 的 alloca 与访存保留；其余 alloca 仍提升 |
| T6 | 聚合类型 | 不触发 | `int a[4]; a[1]=5; return a[1];` | `alloca [4 x i32]` 保留（原因 `kAggregateType` remark） |
| T7 | `switch` 多 case 同目标 | 边界 | 两个 `case` 落到同一块且块内有读 | 对应 phi 对该前驱有**两个**入口 |
| T8 | 不可达块中的访问 | 边界 | `int x; return 0; x = 1;` | 不可达块保留（由 SimplifyCFG 删除）；可达区域无多余 phi |
| T9 | 嵌套循环 | 边界 | 两层 `for` | 内外层头各有自己的 phi；内层头的 phi 入口含外层值 |
| T10 | 参数 spill 槽 | 正常 | 任意带参函数 | `%a.addr` alloca 消失，直接用 `%a` |
| T11 | volatile | 错误场景（红线 R1） | `volatile int x = 1; x = 2; return x;` | **标志落地后**：不提升，原因 `kVolatileAccess`；标志落地前：本用例标记为禁用并在测试名中带 `DISABLED_` |
| T12 | `break`/`continue`/`goto` 产生的复杂 CFG | 正常 | 含 `goto` 的前向跳转 | Verifier 通过；差分执行一致 |
| T13 | IR 无变化时的返回值 | 不触发 | 函数没有任何标量 alloca（`int f(int a){return a;}` 只有 `%a.addr`、`%retval`…）→ 用 `void f(void){}` | `Run` 返回 `false`；保留集 `All()` |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/mem2reg_test.cc
#include "bcc/ir/verifier.hh"
#include "bcc/opt/ir_stats.hh"
#include "opt_test.hh"
#include "gtest/gtest.h"

namespace bcc {

TEST_F(OptTest, Mem2Reg LoopVariableBecomesPhi) {
  Lower("int sum(int n) { int s = 0; int i = 0;"
        "  while (i < n) { s += i; i++; } return s; }");
  EXPECT_TRUE(Run("mem2reg"));
  std::string ir = IR("sum");
  EXPECT_EQ(opt::CollectIRStats(module().GetFunction("sum")).allocas, 0u);
  EXPECT_TRUE(Contains(ir, "phi i32 [ 0, %entry ]"));
  EXPECT_TRUE(Contains(ir, "%cmp = icmp slt i32 %i, %n"));
  EXPECT_FALSE(Contains(ir, "load i32"));
  EXPECT_FALSE(Contains(ir, "store i32"));
  // 不可达块仍在（mem2reg 不改 CFG）。
  EXPECT_TRUE(Contains(ir, "br label %return"));
}

TEST_F(OptTest, Mem2Reg BranchJoinInsertsPhi) {
  Lower("int f(int c) { int x = 1; if (c) x = 2; return x; }");
  EXPECT_TRUE(Run("mem2reg"));
  std::string ir = IR("f");
  EXPECT_EQ(Count(ir, "phi i32"), 1u);            // 汇合点恰好一个 phi
  EXPECT_TRUE(Contains(ir, "[ 1, %") && Contains(ir, "[ 2, %"));   // 两个到达值
  EXPECT_EQ(Count(ir, "alloca"), 0u);
}

TEST_F(OptTest, Mem2Reg EscapedAddressBlocksPromotion) {
  Lower("void use(int *p); int escape(void) { int x = 1; use(&x); return x; }");
  EXPECT_TRUE(Run("mem2reg"));
  std::string ir = IR("escape");
  EXPECT_TRUE(Contains(ir, "%x = alloca i32"));
  EXPECT_TRUE(Contains(ir, "call void @use(ptr %x)"));
  EXPECT_FALSE(Contains(ir, "%retval"));          // 其余 alloca 照常提升
  bool has_reason = false;
  for (const auto& r : Remarks())
    if (r.remark_name == "NotPromotable" && r.message.find("escape") != std::string::npos)
      has_reason = true;
  EXPECT_TRUE(has_reason);
}

TEST_F(OptTest, Mem2Reg UninitializedReadYieldsUndef) {
  Lower("int f(int c) { int x; if (c) x = 1; return x; }");
  EXPECT_TRUE(Run("mem2reg"));
  EXPECT_TRUE(Contains(IR("f"), "ret i32 undef") ||
              Contains(IR("f"), "ret i32 1"));
}

TEST_F(OptTest, Mem2Reg AggregateStays) {
  Lower("int f(void) { int a[4]; a[1] = 5; return a[1]; }");
  EXPECT_TRUE(Run("mem2reg"));
  EXPECT_TRUE(Contains(IR("f"), "alloca [4 x i32]"));
}

TEST_F(OptTest, Mem2Reg NoChangeReturnsAllPreserved) {
  Lower("void f(void) { }");
  EXPECT_FALSE(Run("mem2reg"));
}
}  // namespace bcc
```

预期 IR 事实以 §1.3 的实测结果为准；断言只检查结构，不比较全文。

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier | `OptTest::Run` 在管线前后都跑 `ir::VerifyModule`（`testing-and-verification.md` §4.1）；`-verify-each` 覆盖 phi 支配性与“入口块是否为前驱” |
| 结构不变量（测试专用检查器） | 提升后：① 入口块无标量 alloca（除不可提升者）；② 每个新 phi 的入口集合 == 前驱集合（多边计重数）；③ 没有 `load`/`store` 以被提升 alloca 为指针 |
| 差分执行 | `tests/differential/opt_diff_test.sh`：`-O0` vs `-O1`，语料须含循环、`switch`、`goto`、位域、结构体（§7.4） |
| LLVM 交叉对照 | 把 bcc `-O0` IR 交给 `opt -passes=mem2reg`，比较提升后的 **alloca 集合与 phi 所在块**是否一致（调试辅助） |
| 穷举 | 不适用（非纯函数规则）；以差分执行替代 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/mem2reg_test.cc               # §7.2，加入 bcc_opt_test
tests/regression/opt/mem2reg/loop-phi.c|.check   # RUN: -passes=mem2reg
tests/regression/opt/mem2reg/branch-join.c|.check
tests/regression/opt/mem2reg/escape.c|.check     # CHECK: alloca 保留
tests/regression/opt/mem2reg/switch-multiedge.c|.check
tests/regression/opt/mem2reg/uninit.c|.check
tests/differential/corpus/mem2reg_*.c            # 5 个可执行小程序
```

`loop-phi.check` 示例：

```
CHECK-LABEL: define i32 @sum(
CHECK: phi i32 [ 0, %entry ]
CHECK-NOT: alloca
CHECK-NOT: load i32
CHECK-NOT: store i32
```

全部经 `gtest_discover_tests` 进入 `ctest`（需先完成 `testing-and-verification.md` V0）。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/utils/mem2reg.cc`，前四个与 LLVM 同名）：

| 统计量 | 含义 |
|---|---|
| `mem2reg-NumLocalPromoted` | 单块快路径提升的 alloca 数 |
| `mem2reg-NumSingleStore` | 恰有一次存储、经通用路径提升的 alloca 数（bcc 不单独实现 SSAUpdater 快路径） |
| `mem2reg-NumDeadAlloca` | 无使用而直接删除的 alloca 数 |
| `mem2reg-NumPHIInsert` | 插入的 phi 数 |
| `mem2reg-NumLoadRemoved`（bcc 新增） | 删除的 `load` 数 |
| `mem2reg-NumStoreRemoved`（bcc 新增） | 删除的 `store` 数 |

**Remark**：LLVM 的 mem2reg 没有 remark；bcc 为每个未提升的 alloca 发一条分析 remark
（`NotPromotable`），消息含名字提示与原因，例如：

```
remark-analysis: mem2reg: function 'escape': alloca 'x' not promoted: address escapes (used by call)
```

**命令与预期输出**：

```sh
$ cc_dump -emit-ir -passes=mem2reg -stats samples/loop_sum.c 2>&1 >/dev/null | grep -E 'mem2reg|InstrDelta'
mem2reg-NumLocalPromoted      0
mem2reg-NumSingleStore        2     (retval, n.addr)
mem2reg-NumDeadAlloca         0
mem2reg-NumPHIInsert          2     (s, i)
mem2reg-NumLoadRemoved        7
mem2reg-NumStoreRemoved       6
mem2reg   InstrDelta  -15   (before 26, after 11)

$ cc_dump -emit-ir -passes=mem2reg -pass-remarks-analysis=mem2reg samples/mem2reg_escape.c 2>&1 >/dev/null
remark-analysis: mem2reg: function 'escape': alloca 'x' not promoted: address escapes (used by call)

$ cc_dump -emit-ir -passes=mem2reg -pass-remarks=mem2reg samples/mem2reg_escape.c 2>&1 >/dev/null
remark: mem2reg: function 'escape': alloca 'retval' promoted (1 store)
remark: mem2reg: function 'uninit': alloca 'x' promoted (1 store)
```

**查看改了哪些指令**：

```sh
cc_dump -emit-ir -passes=mem2reg -print-before=mem2reg -print-after=mem2reg samples/loop_sum.c 2>dump.txt >/dev/null
cc_dump -emit-ir -O1 -print-changed=diff samples/loop_sum.c 2>&1 >/dev/null | less   # 逐指令 diff
```

编译耗时：`-time-passes` 中 `mem2reg` 一行；运行性能：`testing-and-verification.md` §6 的
“固定后端比较 IR”方法。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| M0 `volatile`/`atomic` 标志（`ir-extensions-roadmap.md` §3.2） | IR 变更基础 | `LoadInst`/`StoreInst` 标志 + printer + codegen 置位 | IR 层能区分 `volatile` 访问；codegen 测试覆盖 |
| M1 `CheckPromotable` + `AllocaInfo` | IR 变更基础 | `mem2reg.hh/.cc` 的分析部分 | T5/T6 的原因枚举正确；`NotPromotable` remark 发出 |
| M2 单块快路径 | M1 | `PromoteSingleBlockAlloca` | T1、T10 通过 |
| M3 phi 放置（`ComputeLiveInBlocks` + 迭代支配边界） | M1, `cfg-and-dominator-analysis.md` | `PlacePhis` | T2、T3、T9 的 phi 位置与实测一致 |
| M4 重命名 + 收尾 | M3 | `RenameBlock`、`Finish` | T2–T4、T7、T8、T12 通过；Verifier 全绿 |
| M5 pass 包装、注册、管线接入 | M4, `pipeline-builder-and-cli.md` | `PromotePass`、注册行、`pipeline.cc` | `-passes=mem2reg` 与 `default<O1>` 可用；管线快照更新 |
| M6 统计与 remark | M5, `observability.md` | `STATISTIC`、remark | §8 的输出格式吻合 |
| M7 回归与差分 | M5, `testing-and-verification.md` V3/V4 | `tests/regression/opt/mem2reg/`、差分语料 | 回归 100% 通过；`-O0` vs `-O1` 差分 100% 一致 |
| M8 SROA 接入本算法 | M4, `scalar-replacement-of-aggregates-sroa.md` | `PromoteMemoryToRegister` 被 SROA 调用 | `opt -passes=sroa` 等价结果 |

**完成定义**：

1. §7.1 的 T1–T13 全部通过（T11 在 M0 完成前为 `DISABLED_`，完成后必须启用并通过）。
2. 在全部 codegen 单元测试样例与差分语料上：`-passes=mem2reg` 之后入口块不再有可提升标量
   alloca（`-stats` 中 `NumLocalPromoted + NumPHIInsert` 之外的残余皆有 `NotPromotable` remark）。
3. 每个用例的 Verifier 与 `-verify-each` 全绿；差分执行 100% 一致。
4. §8 的统计与 remark 输出可用且数值自洽（`NumLoadRemoved + NumStoreRemoved` = 被删除的访存数）。

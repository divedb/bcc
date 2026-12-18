# CFG 遍历与支配关系分析（CFG Traversal & Dominance：DominatorTree、DomTreeUpdater、DominanceFrontier、PostDominatorTree）

> 回答 CFG 上的四个问题："谁支配谁"（DominatorTree）、"改了 CFG 之后支配树怎么维护"
> （DomTreeUpdater）、"一个块控制哪些汇合点"（DominanceFrontier / IteratedDominanceFrontier）、
> "谁的执行以本块为前提"（PostDominatorTree，控制依赖的基础）。Verifier 的 phi 支配性检查、
> mem2reg 的 phi 放置、LICM/ADCE/DSE/循环识别全部建立在这层之上。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略）；算法本体属 `bcc_ir`，分析包装属 `bcc_opt` |
> | LLVM 参照 | `llvm/lib/IR/Dominators.cpp`、`llvm/include/llvm/IR/Dominators.h`、`llvm/include/llvm/Support/GenericDomTree.h`、`llvm/include/llvm/Support/GenericDomTreeConstruction.h`、`llvm/include/llvm/Support/CFGDiff.h`、`llvm/include/llvm/Analysis/GenericDomTreeUpdater.h`、`llvm/include/llvm/Analysis/DomTreeUpdater.h`、`llvm/lib/Analysis/DomTreeUpdater.cpp`、`llvm/include/llvm/Analysis/DominanceFrontier.h`、`llvm/include/llvm/Analysis/DominanceFrontierImpl.h`、`llvm/lib/Analysis/DominanceFrontier.cpp`、`llvm/include/llvm/Analysis/IteratedDominanceFrontier.h`、`llvm/include/llvm/Support/GenericIteratedDominanceFrontier.h`、`llvm/include/llvm/Analysis/PostDominators.h`、`llvm/lib/Analysis/PostDominators.cpp`、`llvm/include/llvm/IR/CFG.h`、`llvm/include/llvm/Analysis/CFGPrinter.h`、`llvm/lib/Analysis/CFGPrinter.cpp`、`llvm/lib/IR/BasicBlock.cpp` |
> | 依赖 | `ir-mutation-foundation.md`（`Use`/RAUW/`cfg.hh` 的前驱后继/RPO/可达性）、`pass-manager.md`（`PreservedAnalyses`、`AnalysisManager`、`CFGAnalyses`） |
> | 被依赖 | `ir-verifier.md`（V11/V12）、`promote-memory-to-register-mem2reg.md`（IDF）、`loop-analysis.md`、全部 CFG 变换 pass |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿；仓库当前没有任何 CFG 分析） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题

设入口块为 `entry`。块 `a` **支配**块 `b`（记 `a dom b`）：从入口出发的每一条可达路径都
经过 `a`。**严格支配**去掉 `a = b`；**直接支配者** `idom(b)` 是离 `b` 最近的严格支配者。
四个分析给出的答案：

| 分析 | 问题 | 消费者（bcc 目标） |
|---|---|---|
| `DominatorTree` | 谁支配谁（块级/指令级/边）；`idom` 与支配树 | Verifier V11/V12（`ir-verifier.md`）、mem2reg（IDF 输入）、循环识别（回边 = 头支配尾）、`loop-simplify`、LICM |
| `DominanceFrontier` | `DF(b)`：b 支配的块中，"支配在此终止"的汇合点集合 | mem2reg 的 phi 放置（迭代支配边界） |
| `PostDominatorTree` | `a pdom b`：从 b 到出口的每条路径都经过 a | ADCE/DSE 的控制依赖（执行是否有条件） |
| `DomTreeUpdater` | CFG 改动后增量维护以上树 | SimplifyCFG、loop-simplify、LoopRotate、Unswitch 等一切改 CFG 的 pass |

### 1.2 基本原理与复杂度

- **支配是可达性的对偶**：`a dom b` ⟺ 删去 `a` 后 `b` 从入口不可达。这个定义给了
  校验器一个与实现完全独立的 oracle（§7.3 的自验证）。
- **树性质**：支配关系是偏序且构成一棵以入口为根的树（每个非入口块恰有一个 `idom`）。
  支配树可在逆后序（RPO）上用 Cooper–Harvey–Kennedy（CHK）的*A Simple, Fast Dominance
  Algorithm*（2001）两遍迭代求出：先取新前驱候选，再沿 `idom` 链"互交"（intersect）到
  一致；最坏 O(n²)，实际近线性（算法细节见 §3.3）。
- **支配边界与 IDF**：`DF(b) = DF_local(b) ∪ ⋃ DF_up`——b 支配树子树内各块的**不被
  b 支配**的后继进入 DF（Cytron 递推，`DominanceFrontierImpl.h:77` 同构）。迭代支配边界
  （IDF）= phi 放置点：定义块作初始集迭代到不动点；**剪枝**变体只在"值活跃"的块上放置
  （`GenericIteratedDominanceFrontier.h:85` 的 `setLiveInBlocks`）。
- **后支配**：在"反转 CFG + 虚拟出口"上重复同一支配算法；虚拟出口处理无限循环
  （到不了出口的块在后支配图中不可达，同 R4 的处理，§3.5 E4）。
- **增量更新**：插入/删除一条边只影响局部子树；bcc 以"小批量 + 超阈值整树重建"
  提供与 LLVM 增量（§2.2）相同的接口（§3.2）。

### 1.3 bcc 的规模假设

bcc 编译 C11 单文件，函数块数通常 < 50（`input/sqlite` 的函数也在百块以内）。这允许两个
简化：(1) 用 CHK 而非 LLVM 的 semi-NCA + snaking（近线性但实现复杂度高一个量级）；
(2) `DomTreeUpdater` 批更新超阈值时整树重建（O(n+m)），省去增量算法的全部边界情况。
两者接口与语义与 LLVM 相同，将来换 semi-NCA 不动调用方。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 分层与源码路径

| 层 | 文件 | 内容 |
|---|---|---|
| LLVM **Core** | `llvm/lib/IR/Dominators.cpp`、`llvm/include/llvm/IR/Dominators.h` | `DomTreeNode` 别名（`Dominators.h:94`）、`class DominatorTree`（`:151`）、`DominatorTreeAnalysis`（`:270`）、printer（`:283`）、`DominatorTreeVerifierPass`（`:294`）；`Dominators.cpp:71-112` 显式实例化 builder 的 `Calculate/InsertEdge/DeleteEdge/ApplyUpdates/Verify` |
| LLVM Core（模板/算法） | `llvm/include/llvm/Support/GenericDomTree.h`、`llvm/include/llvm/Support/GenericDomTreeConstruction.h` | `DomTreeNodeBase`（`GenericDomTree.h:57`，DFS 序号 `:176-177`）、`VerificationLevel`（`:291`）、`verify()`（`:934`）；`SemiNCAInfo`（`GenericDomTreeConstruction.h:54`）、`runSemiNCA`（`:298`）、后支配 `addVirtualRoot`（`:349`）、`CalculateFromScratch`（`:585`）、增量 `InsertEdge`（`:673`）、`DeleteEdge`（`:943`）、`ApplyUpdates`（`:1171`） |
| LLVM **Analysis** | `llvm/include/llvm/Analysis/GenericDomTreeUpdater.h`、`DomTreeUpdater.h`、`llvm/lib/Analysis/DomTreeUpdater.cpp` | `UpdateStrategy { Eager = 0, Lazy = 1 }`（`:31`）、`applyUpdates`（`:150`）、`getDomTree`（`:192`）、`flush`（`:202`）；`class DomTreeUpdater`（`DomTreeUpdater.h:32`）：薄子类 + `deleteBB`（`:73`） |
| LLVM Analysis | `llvm/include/llvm/Analysis/DominanceFrontier.h` + `DominanceFrontierImpl.h`、`llvm/lib/Analysis/DominanceFrontier.cpp` | `DominanceFrontierBase`（`:43`）、`analyze` 声明（`:91`）、`DominanceFrontierAnalysis`（`:134`）；`analyze` 的树遍历实现（`DominanceFrontierImpl.h:77`）；`.cpp:80` 从 `DominatorTreeAnalysis` 取输入 |
| LLVM Analysis | `llvm/include/llvm/Analysis/IteratedDominanceFrontier.h`、`llvm/include/llvm/Support/GenericIteratedDominanceFrontier.h` | `ForwardIDFCalculator`（`IteratedDominanceFrontier.h:55`）；基类 `IDFCalculatorBase`（`GenericIteratedDominanceFrontier.h:58`）带 `setDefiningBlocks`（`:76`）、`setLiveInBlocks`（`:85`）、`calculate`（`:103`，实现 `:131`） |
| LLVM Analysis | `llvm/include/llvm/Analysis/PostDominators.h`、`llvm/lib/Analysis/PostDominators.cpp` | `class PostDominatorTree`（`:29`）、`PostDominatorTreeAnalysis`（`:48`）；`invalidate`（`PostDominators.cpp:43`）、`PostDominatorTreeAnalysis::run`（`:96`） |
| CFG 原语/打印 | `llvm/include/llvm/IR/CFG.h`、`llvm/lib/IR/BasicBlock.cpp`、`llvm/include/llvm/Analysis/CFGPrinter.h` + `.cpp` | `PredIterator`（`CFG.h:42`）、`predecessors`（`:115`）、`successors(BasicBlock*)`（`:170`）；`getSinglePredecessor`（`BasicBlock.cpp:401`）、`removePredecessor`（`:458`，phi 入口清理的标准动作）；`CFGPrinterPass`/`CFGViewerPass`（`-dot-cfg`/`-view-cfg`，`PassRegistry.def:443/:578`） |

注册名（`llvm/lib/Passes/PassRegistry.def`）：`FUNCTION_ANALYSIS("domtree", …)`（`:374`）、
`FUNCTION_ANALYSIS("postdomtree", …)`（`:388`）、`FUNCTION_ANALYSIS("domfrontier", …)`（`:373`）、
`FUNCTION_PASS("dot-dom", DomPrinter())`（`:445`）；`print<domtree>` / `verify<domtree>` 由
`print`/`verify` 保留元素 + 分析名组合（§6.1 实测）。

### 2.2 DominatorTree 的数据结构与算法

`DominatorTree`（`Dominators.h:151`）持有支配树节点与 RPO 顶点表；常用查询：
`dominates(BB, Use)`（`:169`）、`dominates(Value, Use)`（`:180`）、
`dominates(Instruction, BB)`（`:194`）、`isReachableFromEntry`（`:208`）。算法
（`GenericDomTreeConstruction.h`）：`CalculateFromScratch`（`:585`）= `runDFS`（`:202`，
RPO 编号）+ `runSemiNCA`（`:298`，semi-dominator + 互交求 idom，Lengauer–Tarjan 的 NCA
变体）；增量 `InsertEdge`（`:673`）/`DeleteEdge`（`:943`）只重算受影响子树（用 DFS 区间
判定），`ApplyUpdates`（`:1171`）在批量视图 `GraphDiff`（`llvm/include/llvm/Support/
CFGDiff.h`）上对"更新前/后"各跑一次受限 DFS，再决定增量或整树重建。

`-verify-dom-info`（`Dominators.cpp:41-43`）触发 `DT.verify(VerificationLevel::Full)`
（`GenericDomTree.h:934`；`:421` 是 printer/verifier pass 的接线）；
`DominatorTreeAnalysis::run` 在 `Dominators.cpp:372`。`print<domtree>` 的实测形态见 §2.6。

### 2.3 增量更新与 DomTreeUpdater

- `GenericDomTreeUpdater`（`GenericDomTreeUpdater.h`）是共享骨架：`UpdateStrategy` 为
  **Eager**（提交即生效）或 **Lazy**（攒批到 `flush()`），`applyUpdates`（`:150`）对
  支配树/后支配树各跑一遍，批大时增量器**自行选择整树重算**（类注释 `:124-126`）；
  `getDomTree()`（`:192`）隐含 flush。`DomTreeUpdater`（`DomTreeUpdater.h:32`）加删除块
  管理的 `deleteBB`（`:73`，先 `DropAllReferences`、块挂载到 flush，防悬空）。
- LLVM 新 PM 的 CFG pass 全部走这个接口；树与 `PreservedAnalyses` 的联动由每个分析的
  `invalidate` 完成——`DominatorTree::invalidate`（`Dominators.cpp:114`）与
  `PostDominatorTree::invalidate`（`PostDominators.cpp:43-51`）规则相同：未保留本分析、
  未保留 `AllAnalysesOn<Function>`、也未保留 `CFGAnalyses` 时删除缓存。

### 2.4 DominanceFrontier 与 IDF

- `DominanceFrontierBase::analyze(const DomTreeT &DT)`（`DominanceFrontierImpl.h:77`）：
  按支配树 DFS，Cytron 的 `DF_local/DF_up` 递推（§3.3）；结果是 `map<块, 块集合>`。
- `IDFCalculatorBase`（`GenericIteratedDominanceFrontier.h:58`）：`setDefiningBlocks`
  （`:76`）+ 可选 `setLiveInBlocks`（`:85`，剪枝）→ `calculate`（`:103`）输出 phi 放置
  块集合；mem2reg 用 `ForwardIDFCalculator`（`IteratedDominanceFrontier.h:55`）。

### 2.5 PostDominatorTree

- 在 `GraphDiff` 反转视图上重用同一 SemiNCA（`GenericDomTreeConstruction.h:349` 的
  `addVirtualRoot`：虚拟出口是所有**出口块**（`ret`/`unreachable` 结尾）的直接后支配者）；
  无限循环中的块反向不可达，同正向不可达块一样留在树外（§3.5 E4）；打印以
  `<<exit node>>` 为根、`Roots:` 列出口块（§2.6 实测）。

### 2.6 真实输出（LLVM 23.1.8，输入为 bcc `-O0` IR）

`/tmp/optdoc/ir/loop_sum.o0.ll`（`while` 循环 + 一个不可达块）：

```sh
$ opt -S -passes='function(mem2reg,print<domtree>)' -disable-output /tmp/optdoc/ir/loop_sum.o0.ll
DominatorTree for function: sum
=============================--------------------------------
Inorder Dominator Tree: 
  [1] %entry {0,5} [0]
    [2] %while.cond {1,5} [1]
      [3] %while.body {2,3} [2]
      [3] %while.end {3,5} [2]
        [4] %return {4,5} [3]
Roots: %entry 
```

要点：不可达块（原 `6:`）**不在树里**；`{x,y}` 是 DFS 区间（先跑 `mem2reg` 触发了
`updateDFSNumbers`；直接打印 `-O0` IR 时显示 `DFSNumbers invalid: 0 slow queries`、区间
为占位值，实测如此）；`[k]` 是深度、末列是 DFS 序。

`print<domfrontier>` 实测（同输入）：DF(%while.cond) = {%while.cond}、
DF(%while.body) = {%while.cond}，%entry/%while.end/%return 的 DF 为空——循环头自己进
自己的 DF（回边汇合点），这正是循环头会成为 phi 放置点的原因。

```sh
$ opt -S -passes='function(mem2reg,print<postdomtree>)' -disable-output /tmp/optdoc/ir/loop_sum.o0.ll
PostDominatorTree for function: sum
  [1]  <<exit node>> … [0]
    [2] %return … [1]
      [3] %while.end … / %0 … [2]          # %0：不可达块（br label %return）
      [4] %while.cond … [3]                # 其下依次 %entry / %while.body
Roots: %return
```

注意 `%0`：**后支配不看"从入口可达"**，反向可达即可——它在后支配树里、却不在
（正向）支配树里。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本层中的角色 |
|---|---|---|
| `BasicBlock` 是 `Value`，`br/switch/phi` 以块为操作数 | `include/bcc/ir/basic_block.hh:15-24` | RAUW 块值即可重定向全部边；前驱枚举只需 use 链 |
| `BranchInst::GetTrueDest/GetFalseDest/GetDest`、`SwitchInst::GetDefaultDest/GetCaseDest` | `include/bcc/ir/instruction.hh:279-282, 302-305`、`src/ir/instruction.cc:76-116` | 后继枚举的来源 |
| `PhiNode::GetIncomingBlock`、`BasicBlock::GetTerminator`、`Function::GetBlocks/GetEntryBlock` | `instruction.hh:349`、`basic_block.hh:50-53`、`function.hh:47-52` | 前驱枚举排除 phi 使用者（`ir-mutation-foundation.md` §3.2）；出口块判定；遍历根 |

**需要新增（提案）**：

| 需要 | 由谁提供 | 状态 |
|---|---|---|
| `Predecessors/Successors/ReversePostorder/ReachableBlocks/BuildPredecessorMap/RemovePredecessor/RedirectPredecessors` | `ir-mutation-foundation.md` §4.5（`cfg.hh`） | 提案（直接引用，不重复定义） |
| `ir::DominatorTree/DomTreeNode/PostDominatorTree`、`ir::DomTreeUpdater/DomTreeUpdate` | 本文 §4.1–4.2（`bcc_ir`） | 新增 |
| `DominatorTreeAnalysis/PostDominatorTreeAnalysis/DominanceFrontierAnalysis/ForwardIDFCalculator`、print/verify pass | 本文 §4.3–4.4（`bcc_opt`） | 新增 |

**分层决定（与 `ir-verifier.md` §3.2 为同一结论）**：`ir::DominatorTree`（连同
`ir::PostDominatorTree`、`ir::DomTreeUpdater`）的**算法本体放 `bcc_ir`**，理由有四：
(1) LLVM 先例——支配树在 LLVM Core（`llvm/lib/IR/Dominators.cpp`），Verifier（同为
Core）直接使用（`Verifier.cpp:150/:253`）；后支配树的算法与正向完全共享
（同一 `GenericDomTreeConstruction`），拆开没有收益。(2) `ir-verifier.md` 的 V11/V12
是 IR 结构合法性的一部分，必须能在只有 `bcc_ir` 的场合运行。(3) 无新依赖：只用
`bcc_ir` 自身类型 + `cfg.hh` 工具。(4) **分析缓存、失效与 pass 集成**（`DominatorTreeAnalysis`
等、`CFGAnalyses` 保留集）仍按架构总览 §8 留在 `bcc_opt`（L2）——总览把本文标注在
L2 指的正是这部分；细化后算法本体归 L0、分析包装归 L2。

由此产生两个衔接问题（§4.1/§4.3 详述）：

1. **分析结果类型**（跨文档名录，BRIEF §8）：`DominatorTreeAnalysis { using Result =
   ir::DominatorTree; kName = "domtree" }`——结果就是分析对象本身，`fam.GetResult<
   DominatorTreeAnalysis>(f)` 直接给出 `const ir::DominatorTree&`（与 `pass-manager.md`
   §4.5、mem2reg 范例文档的用法一致）。
2. **失效成员的落点**：LLVM 的 `DominatorTree::invalidate`（`llvm/lib/IR/Dominators.cpp:114`）
   能放在 Core，是因为 LLVM 23 的 `PreservedAnalyses` 同在 Core（`llvm/include/llvm/IR/
   Analysis.h`）；bcc 的 `PreservedAnalyses` 属 `bcc::opt`（`pass-manager.md` §4.1），
   `bcc_ir` 不能反向依赖。处理：`ir::DominatorTree::Invalidate` 在 `include/bcc/ir/
   dominators.hh` 以**前向声明的** `const bcc::opt::PreservedAnalyses&` 参数声明，
   实现放在 `src/opt/analysis/dominators.cc`（`bcc_opt`）——C++ 允许类成员在类型完整的
   翻译单元定义，`bcc_opt` 链接 `bcc_ir`，无循环依赖。签名与 `pass-manager.md` §4.3 的
   `AnalysisResultModel` 调用（`r.Invalidate(unit, pa)`）一致。

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 构建算法 | semi-NCA + snaking（`GenericDomTreeConstruction.h`，近线性，1600+ 行模板） | **CHK 两遍迭代**（论文 2001，约 120 行） | bcc 函数小（§1.3），常数差距无意义；CHK 正确处理含不可达块/不可归约图（实测见 §7.1 S6/S7）；实现与自验证都简单得多 |
| 增量更新 | `InsertEdge/DeleteEdge` 子树重算 + 批视图 GraphDiff | 接口相同；实现为"逐边应用 + 批量超阈值整树重建"（阈值：`updates > max(8, blocks/4)`） | 增量算法的边界情况（删边使子树变不可达、插入使子树合并）是主要 bug 源；重建 O(n+m)，批量越大越划算；调用方无感 |
| 更新策略 | `Eager`/`Lazy`（`GenericDomTreeUpdater.h:31`） | 只实现 **Eager**（`Strategy()` 恒为 eager；接口保留策略字段） | Lazy 的价值是大批量期间的查询回避；bcc pass 按 `pass-manager.md` §5.2 第 4 条"最后一次性 ApplyUpdates"，Eager + 批重建已覆盖 |
| 删除块管理 | `deleteBB` 把块留在函数里直到 flush（`DomTreeUpdater.h:73`） | `MarkBlockForDeletion` 同语义（块先 `DropAllReferences`、保挂载，`Flush` 时统一 `Function::EraseBlock`） | 复用 `ir-mutation-foundation.md` §4.4 的删除 API；避免迭代中的悬空 |
| 树自验证 | `VerificationLevel::Fast/Basic/Full`（`GenericDomTree.h:291`），基于 DFS 区间性质 | **定义级校验**：对每块用"删去候选支配者后可达性"的图搜索核对 idom 集合（§7.3），O(V·(V+E)) | 校验器与算法独立（同 `testing-and-verification.md` §3.4 的参考求值器原则）；只在 `-verify-dom-info` 与测试中运行 |
| DFS 序号 | `updateDFSNumbers()` 惰性 | `GetDFSNumbers()` 惰性；`Compare(a, b)` 用区间先序（`DomTreeNode::Compare` 同构） | `-O0` 形态打印时无序号（§2.6 实测现象），bcc 行为一致 |
| 后支配的根 | 虚拟出口 `<<exit node>>` | 同一设计：`GetRoot()` 返回虚拟根（块指针为 null），出口块 = 终结指令是 `ret`/`unreachable` 的可达块 | 处理无限循环（§3.5 E4） |
| 支配边界 | `DominanceFrontier`（map 结果）+ `IDFCalculator` | 同名两个组件；mem2reg 用 `ForwardIDFCalculator`，与范例文档 `promote-memory-to-register-mem2reg.md` §2.3 的 `ComputeLiveInBlocks` + IDF 对齐 | — |
| 不可达块 | 不在树里；查询返回 false | 相同（R4）：`Dominates(a, b)` 对任一不可达块返回 false；`GetParent` 返回 nullptr；`GetNode(bb)` 返回 nullptr | F11 是 bcc codegen 的正常输出 |

### 3.3 算法流程

```
DominatorTree::Compute(f):
  1. reachable = ir::ReachableBlocks(f)；rpo = ir::ReversePostorder(f)；preds = BuildPredecessorMap(f)
  2. idom[entry] = entry；对 rpo 中每个 b（跳过 entry）:
       new_idom = 第一个 idom 已定的可达前驱 p
       for 其余已处理前驱 p: new_idom = Intersect(p, new_idom)   # 沿 idom 链上移编号大者（finger）
       idom[b] = new_idom
  3. 第二遍（RPO 序）确认无变化（CHK 的迭代条件）；构建 DomTreeNode 树
  4. parent/children 落位；DFS 区间与 RPO 序号惰性
DominanceFrontier::Analyze(dt):                                  # Cytron 递推，DominanceFrontierImpl.h:77 同构
  DF_local: 对每个 b 的每个可达后继 s: 若 dt.GetParent(s) != b: DF(b) += s
  DF_up:    对子节点 c 的 DF(c) 中每个 s: 沿 idom 链上提并入路径上各节点的 DF
ForwardIDFCalculator::Calculate(out):        # 迭代到不动点（phi 亦是定义）
  worklist = defining_blocks（按 RPO 降序）; visited = {}; out = {}
  while worklist:
    b = pop
    for s in DF(b) 且 s ∉ visited:
      visited += s; worklist += s          # s 本身也是定义：继续迭代
      if live_in_blocks 为空（不剪枝）或 s ∈ live_in_blocks: out += s
PostDominatorTree::Compute(f):
  exits = { bb 可达且终结指令是 ret/unreachable }
  反转视图（前驱↔后继）+ 虚拟出口 → 虚拟出口为根跑同一 CHK
DomTreeUpdater（Eager）:
  ApplyUpdates(updates): pending_ += updates
    超过阈值（max(8, blocks/4)）→ 对 DT/PDT 各跑 Compute 重建并清 pending_
    否则逐条 Insert/Delete 局部重算受影响子树
  GetDomTree(flush=false) / Flush(): 应用 pending_；Flush 再对已标记删除的块
    调用 Function::EraseBlock（ir-mutation-foundation.md §4.4）
```

### 3.4 关键伪代码

```cpp
// CHK 的互交（finger 交错），编号用 RPO 序号（入口最小）。
const ir::BasicBlock* DominatorTree::Intersect(const ir::BasicBlock* f1,
                                               const ir::BasicBlock* f2) const {
  while (f1 != f2) {
    while (rpo_number_[f1] > rpo_number_[f2]) f1 = idom_[f1];
    while (rpo_number_[f2] > rpo_number_[f1]) f2 = idom_[f2];
  }
  return f1;
}

bool DominatorTree::Dominates(const ir::BasicBlock* a, const ir::BasicBlock* b) const {
  if (a == b) return GetNode(a);            // 块在树里（可达）才谈支配
  for (const DomTreeNode* n = GetNode(b); n; n = n->GetIDom())
    if (n->GetBlock() == a) return true;
  return false;
}
// Dominates(Instruction*, Instruction*)：同块按 "phi < 普通 < terminator" 的块内序，
// 异块归结为块级（llvm::dominates(Instruction*, BB)，Dominators.cpp:194 的语义）。

// 批更新的用法（§3.3 的 Eager 流程；updates 描述"已经应用到 IR"的新 CFG）。
// GetResult 返回 const&（pass-manager.md §4.3），而 updater 要就地改树——契约 §4.4 的
// "DominatorTree& dt // mutable" 同样面对此问题：可变访问统一收口在 DomTreeUpdater
// （构造处一次显式 const_cast；LLVM 的 getResult 本身返回 Result&）。
void Pass::Run(ir::Function& f, FunctionAnalysisManager& fam) {
  auto& dt = const_cast<ir::DominatorTree&>(fam.GetResult<DominatorTreeAnalysis>(f));
  ir::DomTreeUpdater dtu(f, &dt, /*pdt=*/nullptr);
  // … 收集变换 …
  dtu.ApplyUpdates({{ir::DomTreeUpdate::kDelete, pred_bb, dead_bb},
                    {ir::DomTreeUpdate::kInsert, pred_bb, new_bb}});
  const ir::DominatorTree& tree = dtu.GetDomTree(); // 此后树与 IR 一致（契约 §5.2 第 4 条）
  // pass 末尾：Preserve<DominatorTreeAnalysis>()（树已由 dtu 更新；见 §4.3）
}
```

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | 不可达块（F11：`return` 后匿名块、`sw.body`、break/continue/goto 后的块） | 不进树（`ReachableBlocks` 过滤）；全部查询按"无节点"处理；实测见 §2.6 与 §7.1 S8 |
| E2 | 同一前驱的多条边（`switch` 两 case 同目标，`/tmp/optdoc/ir/switch_continue.o0.ll` 的 `while.cond` 有两个 latch：`sw.bb1` 与 `sw.epilog`） | 前驱表按**边**记录（重数保留）；支配树不受重数影响（支配是块级属性） |
| E3 | 不可归约图（`goto` 可造双入口环；`/tmp/optdoc/ir/cfg_edge_shapes.o0.ll` 的 `@irr` 实测：`a`、`x` 互不支配，`idom` 均为 `entry`，且 LoopInfo 找不到自然循环） | CHK 的迭代收敛性对不可归约图成立；文档与测试显式覆盖（S7） |
| E4 | 无限循环（自环/无出口） | 支配树照常（入口可达）；**后支配**：反向不可达的块不进树，虚拟出口仍是根（§2.5 的 `<<exit node>>`） |
| E5 | 单块函数 / 只有一个块可达 | 树只有根；`GetParent(entry)` 为 nullptr；`DominanceFrontier` 为空 |
| E6 | 删边使整棵子树不可达（SimplifyCFG 删死块链） | `Delete` 路径先标记不可达集合再摘子树；`MarkBlockForDeletion` 的块在 `Flush` 时才物理删除，防迭代中悬空 |
| E7 | pass 忘记通知更新（改了边没 ApplyUpdates） | 两道防线：`-verify-dom-info`（§7.3 定义级校验）+ `-verify-each`（V11/V12 会因陈旧树误报/漏报——契约 §5.2 第 2 条要求按改动如实构造保留集） |
| E8 | `GetResult` 的 `const&` 与 pass 需要的可变树 | 可变访问统一收口在 `DomTreeUpdater`（构造时一次显式 `const_cast`，见 §3.4）；updater 之外不得改树，`-verify-dom-info` 可查 |
| E9 | 阈值重建导致 O(n²) 病态（高频小批更新） | 阈值取 `max(8, blocks/4)`：批小重建次数多时很快超过阈值转为一次重建；`-stats` 观测重建次数（§8） |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/ir/dominators.hh`（新增，`bcc_ir` 层）

```cpp
#pragma once
#include <map>
#include <vector>
#include "bcc/ir/function.hh"

// PreservedAnalyses 属 bcc_opt（pass-manager.md §4.1），这里只前向声明；
// Invalidate 的实现在 src/opt/analysis/dominators.cc（bcc_opt），避免 bcc_ir
// 反向依赖（llvm 把 invalidate 放 Core 是因为其 PreservedAnalyses 同在 Core，§3.1）。
namespace bcc::opt { class PreservedAnalyses; }

namespace bcc::ir {
class DominatorTree;
class PostDominatorTree;

/// One node of the (post-)dominator tree (llvm::DomTreeNodeBase, GenericDomTree.h:57)；
/// DFS 序号（llvm::getDFSNumIn/Out, :176-177）由 DominatorTree::GetDFSNumbers() 填充。
class DomTreeNode {
 public:
  ir::BasicBlock* GetBlock() const noexcept { return block_; }
  DomTreeNode* GetIDom() const noexcept { return idom_; }
  const std::vector<DomTreeNode*>& GetChildren() const noexcept { return children_; }
  unsigned GetDepth() const noexcept { return depth_; }   // == DominatorTree::GetLevel
 private:
  friend class DominatorTree;
  friend class PostDominatorTree;
  ir::BasicBlock* block_ = nullptr;   ///< null for the virtual post-dom root
  DomTreeNode* idom_ = nullptr;
  std::vector<DomTreeNode*> children_;
  unsigned depth_ = 0;
  unsigned dfs_in_ = ~0u, dfs_out_ = ~0u;
};

/// Forward dominator tree over reachable blocks (llvm::DominatorTree).
class DominatorTree {
 public:
  /// Full recomputation in place (llvm::DominatorTree::recalculate).
  void Recalculate(const ir::Function& f);
  /// 便捷构造（mem2reg 范例文档 §4.4 的用法）。
  static DominatorTree Compute(const ir::Function& f) { DominatorTree dt; dt.Recalculate(f); return dt; }
  // --- 查询（不可达块：GetNode 为 null、Dominates 为 false，R4/E1） ---
  bool Dominates(const ir::BasicBlock* a, const ir::BasicBlock* b) const;  // a 支配 b
  bool Dominates(const ir::Instruction* def, const ir::Instruction* use) const;
  /// Entry value v dominates the edge pred -> bb（Verifier V11；
  /// llvm::dominates(BasicBlockEdge, Use)）。
  bool DominatesEdge(const ir::Value* v, const ir::BasicBlock* pred,
                     const ir::BasicBlock* bb) const;
  DomTreeNode* GetNode(const ir::BasicBlock* bb) const noexcept;
  const ir::BasicBlock* GetParent(const ir::BasicBlock* bb) const;  // idom（名录签名）；entry/不可达 → null
  unsigned GetLevel(const ir::BasicBlock* bb) const;      // 根 = 0；不可达 → ~0u
  const ir::BasicBlock* GetRoot() const noexcept { return root_->GetBlock(); }
  bool IsReachableFromEntry(const ir::BasicBlock* bb) const { return GetNode(bb); }
  bool Compare(const DomTreeNode* a, const DomTreeNode* b) const;  // DFS 先序比较；惰性编号
  const std::vector<ir::BasicBlock*>& GetReversePostorder() const noexcept { return rpo_; }
  void GetDFSNumbers();                                   // 填 DFS in/out
  /// llvm::DominatorTree::invalidate（Dominators.cpp:114）的 bcc 版；实现放
  /// bcc_opt（见本文件头的说明），签名同 pass-manager.md §4.3 的调用形态。
  bool Invalidate(ir::Function& f, const bcc::opt::PreservedAnalyses& pa);
 private:
  std::map<const ir::BasicBlock*, DomTreeNode> nodes_;
  std::vector<ir::BasicBlock*> rpo_;
  DomTreeNode* root_ = nullptr;
};

/// Post-dominator tree over the reversed CFG with a virtual exit
/// (llvm::PostDominatorTree; GetRoot() returns nullptr = virtual exit).
class PostDominatorTree {
 public:
  static PostDominatorTree Compute(const ir::Function& f);
  void Recalculate(const ir::Function& f);
  bool Dominates(const ir::BasicBlock* a, const ir::BasicBlock* b) const;
  DomTreeNode* GetNode(const ir::BasicBlock* bb) const noexcept;
  const ir::BasicBlock* GetParent(const ir::BasicBlock* bb) const;  // 直接后支配者
  /// 虚拟 <<exit node>>（nullptr）；不可达块 → nullptr。
  const ir::BasicBlock* GetRoot() const noexcept;
  DomTreeNode* GetNodeOfRoot() const noexcept;                // 虚拟根的树节点
  bool Invalidate(ir::Function& f, const bcc::opt::PreservedAnalyses& pa);
};
}  // namespace bcc::ir
```

实现文件 `src/ir/dominators.cc`（新增）：CHK 构建（§3.3）、DFS 区间、构建/查询分离。
不引用 `bcc::opt` 的任何名字。

### 4.2 `include/bcc/ir/dom_tree_updater.hh`（新增，`bcc_ir` 层）

```cpp
#pragma once
#include <vector>
#include "bcc/ir/dominators.hh"

namespace bcc::ir {

/// One CFG edge change (llvm::DomTreeUpdater::Update { Insert, Delete }).
struct DomTreeUpdate {
  enum class Kind : uint8_t { kDelete, kInsert };
  Kind kind;
  ir::BasicBlock* from;
  ir::BasicBlock* to;
};

/// Batches CFG updates and keeps the (post-)dominator trees consistent
/// (llvm::DomTreeUpdater / GenericDomTreeUpdater, Eager strategy).
class DomTreeUpdater {
 public:
  /// Null trees are not maintained.
  explicit DomTreeUpdater(ir::Function& f, DominatorTree* dt,
                          PostDominatorTree* pdt = nullptr);
  /// Apply a batch of edge updates describing the *new* CFG (llvm contract).
  void ApplyUpdates(const std::vector<DomTreeUpdate>& updates);
  void ApplyUpdates(std::vector<DomTreeUpdate>&& updates);
  /// Schedule a block for deletion: DropAllReferences now, unlink at Flush
  /// (llvm::deleteBB, DomTreeUpdater.h:73)；要求 bb->UseEmpty()（前驱边已先移除）。
  void MarkBlockForDeletion(ir::BasicBlock* bb);
  /// 之后树与 IR 一致（pass-manager.md §5.2 第 4 条）。
  const DominatorTree& GetDomTree(bool flush = false);
  const PostDominatorTree* GetPostDomTree(bool flush = false);
  void Flush();   ///< apply pending updates, erase marked blocks
 private:
  void RebuildIfPending();
  ir::Function& f_;
  DominatorTree* dt_;
  PostDominatorTree* pdt_;
  std::vector<DomTreeUpdate> pending_;
  std::vector<ir::BasicBlock*> pending_delete_;
};
}  // namespace bcc::ir
```

### 4.3 `include/bcc/opt/analysis/dominators.hh`（新增，`bcc_opt` 层）

```cpp
#pragma once
#include <string_view>
#include "bcc/ir/dominators.hh"
#include "bcc/opt/analysis.hh"
#include "bcc/opt/pass_manager.hh"

namespace bcc::opt {

/// 分析本体（BRIEF §8 名录：using Result = 分析对象本身；kName = LLVM 注册名）。
struct DominatorTreeAnalysis {
  using Result = ir::DominatorTree;                 // fam.GetResult<> 给 const Result&
  static constexpr std::string_view kName = "domtree";   // PassRegistry.def:374
  Result Run(ir::Function& f, FunctionAnalysisManager&) {
    return ir::DominatorTree::Compute(f);
  }
  // 失效由 ir::DominatorTree::Invalidate 承担（声明在 bcc_ir、实现在本库，§3.1），
  // 语义 = llvm::DominatorTree::invalidate（Dominators.cpp:114）：保留 ⇔
  //   IsPreserved<DominatorTreeAnalysis>() || IsSetPreserved<AllAnalysesOn<Function>>()
  //   || IsSetPreserved<CFGAnalyses>()。PostDominators.cpp:43 是后支配树的同型实现。
};

struct PostDominatorTreeAnalysis {
  using Result = ir::PostDominatorTree;
  static constexpr std::string_view kName = "postdomtree";  // PassRegistry.def:388
  Result Run(ir::Function& f, FunctionAnalysisManager&) { return ir::PostDominatorTree::Compute(f); }
};
// CFG 改动且已用 DomTreeUpdater 更新树的 pass 返回
// `PreservedAnalyses::None().Preserve<DominatorTreeAnalysis>()`（pass-manager.md
// §3.2/§5.2 第 2 条）：Invalidate 保留缓存，updater 已使其与 IR 一致。
}  // namespace bcc::opt
```

### 4.4 `include/bcc/opt/analysis/dominance_frontier.hh`（新增，`bcc_opt` 层）

```cpp
#pragma once
#include <map>
#include <set>
#include <vector>
#include "bcc/opt/analysis/dominators.hh"

namespace bcc::opt {

/// Dominance frontier map (llvm::DominanceFrontier).
class DominanceFrontier {
 public:
  using BlockSet = std::set<ir::BasicBlock*>;
  void Analyze(const ir::DominatorTree& dt);
  /// mem2reg 范例文档 §3.2 引用的访问器。
  const BlockSet& Frontiers(ir::BasicBlock* bb) const;
  const std::map<ir::BasicBlock*, BlockSet>& GetAll() const noexcept { return frontiers_; }
  /// 规则同 ir::DominatorTree::Invalidate（§4.3；两参签名同 pass-manager.md §4.3）。
  bool Invalidate(ir::Function&, const PreservedAnalyses& pa) {
    return !pa.IsPreserved<DominanceFrontierAnalysis>() &&
           !pa.IsSetPreserved<AllAnalysesOn<ir::Function>>() &&
           !pa.IsSetPreserved<CFGAnalyses>();
  }
 private:
  std::map<ir::BasicBlock*, BlockSet> frontiers_;
};

struct DominanceFrontierAnalysis {
  using Result = DominanceFrontier;
  static constexpr std::string_view kName = "domfrontier";   // PassRegistry.def:373
  Result Run(ir::Function& f, FunctionAnalysisManager& fam) {
    Result df;
    df.Analyze(fam.GetResult<DominatorTreeAnalysis>(f));   // Result 即 ir::DominatorTree
    return df;
  }
};

/// Pruned iterated dominance frontier (llvm::ForwardIDFCalculator,
/// llvm/include/llvm/Analysis/IteratedDominanceFrontier.h:55).
class ForwardIDFCalculator {
 public:
  explicit ForwardIDFCalculator(const ir::DominatorTree& dt) : dt_(dt) {}
  void SetDefiningBlocks(const std::set<ir::BasicBlock*>& blocks) { defining_ = blocks; }
  void SetLiveInBlocks(const std::set<ir::BasicBlock*>& blocks) { live_in_ = blocks; }  // 剪枝
  void ClearLiveInBlocks() { live_in_.clear(); }
  void Calculate(std::vector<ir::BasicBlock*>& out) const;   // §3.3 的不动点
 private:
  const ir::DominatorTree& dt_;
  std::set<ir::BasicBlock*> defining_, live_in_;
};

/// print/verify pass（保留元素 `print`/`verify` + 分析名，pipeline-builder-and-cli.md §3.3）：
///   print<domtree> / print<postdomtree> / print<domfrontier>：打印 §2.6 格式
///   verify<domtree> / verify<postdomtree>：§7.3 的定义级校验，失败输出消息
/// 实现于 src/opt/analysis/dom_print.cc（新增）。
}  // namespace bcc::opt
```

### 4.5 所有权、生命周期、模块依赖与调用关系

- `ir::DominatorTree/PostDominatorTree`：值语义，`Compute/Recalculate` 后自含；作为
  `DominatorTreeAnalysis::Result` 由 `AnalysisManager` 持有（`pass-manager.md` §4.6）。
- pass 经 `GetResult` 拿到 `const DominatorTree&`；可变访问统一收口在 `DomTreeUpdater`
  （§3.4）；updater 不拥有树，只在 `Flush` 时使其与 IR 一致。
- 依赖方向：`src/ir/dominators.cc` → `bcc_ir`（`cfg.hh`）；`src/opt/analysis/dominators.cc`
  → `bcc_opt` + `bcc_ir`（含 `ir::*::Invalidate` 的实现体，§3.1）。调用关系：
  `Verifier → ir::DominatorTree`；`mem2reg → DominatorTreeAnalysis + ForwardIDFCalculator`；
  `CFG pass → DomTreeUpdater → Function::EraseBlock`。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/ir/dominators.hh`、`src/ir/dominators.cc` | 新增 | `DomTreeNode`、`DominatorTree`、`PostDominatorTree`；CHK 构建、查询、DFS 区间 | 算法本体（L0，§3.1 分层决定） |
| `include/bcc/ir/dom_tree_updater.hh`、`src/ir/dom_tree_updater.cc` | 新增 | `DomTreeUpdate`、`DomTreeUpdater` | CFG 改动的批量维护 |
| `include/bcc/opt/analysis/dominators.hh`、`src/opt/analysis/dominators.cc` | 新增 | `DominatorTreeAnalysis`、`PostDominatorTreeAnalysis`、print/verify pass、`ir::*::Invalidate` 的实现体 | 分析缓存与失效（L2） |
| `include/bcc/opt/analysis/dominance_frontier.hh`、`src/opt/analysis/dominance_frontier.cc` | 新增 | `DominanceFrontier(Analysis)`、`ForwardIDFCalculator` | mem2reg 的 phi 放置 |
| `src/opt/pass_registry.cc` | 修改：注册 `print<domtree>`、`print<postdomtree>`、`print<domfrontier>`、`verify<domtree>`、`verify<postdomtree>`、`dot-cfg` | 文本管线可选中 | 对齐 `PassRegistry.def:373/:374/:388/:443` |
| `src/opt/pipeline.cc` | 无新增（分析按需 `GetResult`，不进默认管线文本） | — | LLVM 同构：默认管线文本不含 `domtree` |
| `src/CMakeLists.txt` | 修改：`bcc_ir` 加 `ir/dominators.cc`、`ir/dom_tree_updater.cc`；`bcc_opt` 加 `opt/analysis/*.cc` | 构建 | — |
| `tests/unittest/opt/cfg_shapes_test.cc` | 新增 | §7.1 形状真值表 | 验证 |
| `tests/unittest/opt/dom_tree_updater_test.cc` | 新增 | §7.2 增量 == 重建性质 | 验证 |
| `tests/regression/opt/domtree/*.c|.check` | 新增 | `print<domtree>` 回归 | 回归 |
| `tests/CMakeLists.txt` | 修改：加入上述 target | 接入 | — |

前置：`ir-mutation-foundation.md` 的 `cfg.hh`（`Predecessors` 等 6 个函数）必须先落地；
本文件不重复定义它们。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式（全部实测）

```sh
export PATH=/tmp/llvm-23.1.8/LLVM-23.1.8-Linux-X64/bin:$PATH
opt -S -passes='function(print<domtree>)' -disable-output x.ll      # 支配树文本
opt -S -passes='function(print<postdomtree>)' -disable-output x.ll  # 后支配树（<<exit node>>）
opt -S -passes='function(print<domfrontier>)' -disable-output x.ll  # 支配边界
opt -S -passes='function(verify<domtree>)' -disable-output x.ll     # 树自验证（实测 exit=0）
opt -verify-dom-info -O2 -disable-output x.ll                       # 全程自验证（opt_help.txt:3062）
opt -passes='function(dot-cfg)' -disable-output x.ll                # 写 .sum.dot；dot-dom = 支配树 .dot（:445）
opt -passes='function(view-cfg)' -disable-output x.ll               # 外部查看器（bcc 不做）
```

### 6.2 与优化级别的关系

分析不进默认管线的**文本**：LLVM 的 `-print-pipeline-passes` 在 O0–O3 中都不出现
`domtree`（分析按需计算）；`-verify-dom-info` 与级别正交。bcc 同构：`domtree`/
`postdomtree`/`domfrontier` 是按需分析，只经 `print`/`verify` 元素或 `-verify-dom-info`
显式出现在命令行。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印支配树 | `cc_dump -emit-ir -passes='function(mem2reg,print<domtree>)' t.c` |
| 打印后支配/边界 | `-passes='function(print<postdomtree>)'` / `-passes='function(print<domfrontier>)'` |
| 树自验证 | `cc_dump -emit-ir -O2 -verify-dom-info t.c`；细粒度 `-passes='function(verify<domtree>)'` |
| CFG 图 | `cc_dump -emit-ir -passes='function(dot-cfg)' t.c`（写 `<func>.dot`；无 view） |
| 与 `-verify-each` 组合 | `cc_dump -emit-ir -O2 -verify-each -verify-dom-info t.c` |

`print`/`verify` 是保留元素（`pipeline-builder-and-cli.md` §3.3），分析名必须在注册表中
（`domtree`/`postdomtree`/`domfrontier`），未知名字报 `unknown analysis`。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 CFG 形状矩阵（手算真值表 + LLVM 对照）

| # | 形状 | 构造（C 或 IRBuilder） | 手算 idom / DF | LLVM 实测对照 |
|---|---|---|---|---|
| S1 | 直线 | `entry→a→ret` | idom(a)=entry；DF 全空 | — |
| S2 | 菱形 | `entry→{a,b}→join` | idom(join)=entry；DF(a)=DF(b)={join}，其余空 | — |
| S3 | while（`loop_sum`） | `/tmp/optdoc/ir/loop_sum.o0.ll` | idom：cond←entry、body/end←cond、return←end；DF(cond)={cond}、DF(body)={cond} | §2.6 的 `print<domtree>`/`print<domfrontier>` 逐块一致 |
| S4 | 嵌套 for+do-while（`loop_shapes.c`） | 外层 for.cond 头、内层 do.body 头 | 外层 DF(for.cond)={for.cond, for.body}；内层 DF(do.cond)={do.body}… | `print<domfrontier>` 一致 |
| S5 | 向后 goto 成环（`goto_shapes.c` `@bwd`） | top←entry，top→{if.then,if.end}，if.then→top | 同 S3 拓扑 | `print<domtree>`：树 `entry→top→{if.then,if.end→return}`（实测一致） |
| S6 | 自环（`top: goto top` 类；`cfg_edge_shapes.c` `@selfloop`） | top→top | idom(top)=entry；DF(top)={top} | 实测一致（loop: `top<header><exiting>`） |
| S7 | 不可归约（`cfg_edge_shapes.c` `@irr`） | entry→x、entry→a、x↔a | idom(a)=idom(x)=entry（互不支配）；DF(a)={x}、DF(x)={a} | 实测：树为 `entry` 的 4 个平级子节点；`print<loops>` 无循环 |
| S8 | 不可达块（`goto_shapes.c` `@fwd`） | goto 前跳 + 匿名块 | 不可达块不在树；可达部分 DF 全空 | §2.6：树无 `0:` 块（实测一致） |
| S9 | 单块函数 | `void f(void){}` | 树={entry}；DF 空 | — |
| S10 | 双出口循环（`while.cond→{while.end, exit2}` 类） | break + return 混合 | 两个出口块的 idom 均 = cond | — |

每个形状断言 `GetParent` 链、`DF` 集合、`PostDominatorTree`（含虚拟出口子节点）与
`GetReversePostorder` 一致。

### 7.2 DomTreeUpdater：增量 == 重建 的性质测试

```cpp
// tests/unittest/opt/dom_tree_updater_test.cc（节选）
TEST(DomTreeUpdater, IncrementalMatchesRebuild) {
  auto* f = BuildRandomFunction(ctx, /*seed=*/1234);   // LCG 生成随机可达 CFG
  auto updates = MakeRandomUpdates(*f, /*seed=*/7);    // 只描述真实应用到 IR 的边
  ir::DomTreeUpdater dtu(*f, &working_);
  dtu.ApplyUpdates(updates);
  const ir::DominatorTree& incremental = dtu.GetDomTree(/*flush=*/true);
  ir::DominatorTree rebuilt = ir::DominatorTree::Compute(*f);
  for (auto* bb : f->GetBlocks())
    for (auto* other : f->GetBlocks())
      EXPECT_EQ(incremental.Dominates(bb, other), rebuilt.Dominates(bb, other));
}
```

随机 CFG 生成器（LCG 固定种子）：生成 DAG + 随机回边，保证入口可达。性质断言：
① 任何更新序列后 `GetDomTree()` 与 `Compute` 的支配关系全等；② 混合
`MarkBlockForDeletion`，Flush 后无悬空边、`-verify-each` 全绿；③ 批大小 1 →
> `blocks/4` 的阈值路径都覆盖（§3.5 E9）。

### 7.3 语义等价性验证（自验证设计）

`verify<domtree>` 与 `-verify-dom-info` 用**定义级**校验器（与构建算法独立）：

```
CheckDomTree(f, dt):
  reachable = ReachableBlocks(f)
  for b in reachable 且 b != entry:
    idoms = { a ∈ reachable | 删除 a 后 b 不可达 }        # BFS 图搜索，O(V·(V+E))
    断言 dt.GetParent(b) 是 idoms 中深度最大者，且 idoms == { a | dt.Dominates(a, b) }
  for b ∉ reachable: 断言 dt.GetNode(b) == nullptr
  断言树的节点数 == |reachable| 且父子指针一致
```

复杂度 O(V·(V+E))，只在测试与 `-verify-dom-info` 下运行（§3.2 的取舍）。后支配树同构
（反转图）。它对应 LLVM `verify()` 的 `VerificationLevel::Full`（`GenericDomTree.h:920`
注释"3 levels of verification"），但按定义而非区间性质，校验器与实现无共享代码。

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/cfg_shapes_test.cc            # S1–S10 + DF/PDT 真值表
tests/unittest/opt/dom_tree_updater_test.cc      # 增量==重建、删除块、阈值
tests/regression/opt/domtree/loop_sum.c|.check   # print<domtree> 输出快照（S3）
tests/differential/opt_diff_test.sh              # CFG 变换类 pass 的差分执行
```

经 gtest_discover_tests 进 ctest；随机测试用固定种子表（非 `std::random_device`），
保证 CI 可复现。

---

## 8. 可观测性设计（Observability）

- **打印 pass**：`print<domtree>` / `print<postdomtree>` / `print<domfrontier>`，输出
  与 §2.6 的 LLVM 实测逐字一致（`[k]` 缩进、DFS 区间占位、`Roots:` 行）——可与 `opt`
  输出直接 diff。`dot-cfg` 写 `<func>.dot`；bcc 不做 `-view-cfg` 的查看器集成。
- **统计量**（`src/opt/analysis/dominators.cc`）：

  | 统计量 | 含义 |
  |---|---|
  | `domtree-NumComputed` | `DominatorTree::Compute` 次数 |
  | `domtree-NumRebuilt` | `DomTreeUpdater` 内整树重建次数（观测 E9） |
  | `domtree-NumIncrementalUpdates` | 逐边增量应用的次数 |
  | `domtree-NumVerifyFailures` | `verify<domtree>` 失败次数 |

  预期输出（目标形态示例）：`cc_dump -emit-ir -O2 -stats t.c 2>&1 >/dev/null | grep domtree`。
- **查看改了什么**：CFG 变换类 pass 配合 `-print-changed=diff`（`observability.md` §6.1）
  与 `-passes='function(simplifycfg,print<domtree>)'` 的前后树对比。
- `-verify-dom-info` 与 `-verify-each` 的分工：前者校验分析结果与 IR 一致（陈旧树），
  后者校验 IR 本身（`ir-verifier.md` §8）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| T1 `ir::DominatorTree`（CHK）+ `ReachableBlocks/RPO` 接入 | `ir-mutation-foundation.md` M4（`cfg.hh`） | `dominators.hh/.cc` | §7.1 S1–S10 的 idom/RPO 真值表全过 |
| T2 指令级/边级 `Dominates` + DFS 区间 | T1 | 补全 API | `ir-verifier.md` V11/V12 的 T11–T17 通过 |
| T3 `PostDominatorTree`（虚拟出口） | T1 | 同文件 | S3/S4/S6 的后支配真值表；无限循环用例（E4） |
| T4 `DomTreeUpdater`（Eager + 阈值重建 + 删除块管理） | T1, `ir-mutation-foundation.md` M2 | `dom_tree_updater.*` | §7.2 性质 1–3；`pass-manager.md` §7 的循环保留集用例可运行 |
| T5 `DominanceFrontier` + `ForwardIDFCalculator` | T1 | `dominance_frontier.*` | S2/S3/S4/S7 的 DF 真值表；mem2reg 文档 §7 T2/T3 的 phi 位置一致 |
| T6 分析注册 + `Result::Invalidate` | T1–T5, `pass-manager.md` T3 | `opt/analysis/dominators.*` | 缓存命中/失效用例（`pass-manager.md` §7 前 8 项对 domtree 复跑） |
| T7 print/verify/dot-cfg pass、注册与 `-verify-dom-info` 接线 | T6, `pipeline-builder-and-cli.md` B3 | `dom_print.cc`、`pass_registry.cc`、`opt_driver.cc` | §6.3 全部命令可跑；S3 快照一致；陈旧树假 pass 被报告 |
| T9 回归 + 差分接入 | T7, `testing-and-verification.md` V3/V4 | `tests/regression/opt/domtree/` | 回归全绿；差分语料上 `-O2`（含 CFG 变换）100% 一致 |

**完成定义**：

1. §7.1 的 S1–S10 全部通过，且 S3/S5/S7/S8 与 LLVM 23.1.8 的 `print<domtree>`/
   `print<domfrontier>`/`print<loops>` 输出在块集合与 idom/DF 集合上逐块一致。
2. §7.2 的性质 1（增量 == 重建）在 ≥ 200 个随机 CFG/更新序列组合上成立；
   `-verify-dom-info` 开启时差分语料全绿，`verify<domtree>` 在全部 codegen 语料上零消息。
3. `ir-verifier.md` 的 V11/V12、`promote-memory-to-register-mem2reg.md` 的 phi 放置、
   `loop-analysis.md` 的循环识别都能只用本文 API 表达（无临时绕路）。

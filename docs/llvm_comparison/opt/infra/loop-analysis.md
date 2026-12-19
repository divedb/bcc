# 循环识别与规范形态（Loop Analysis：LoopInfo、LoopSimplify、LCSSA）

> 回答三个问题："函数里有哪些循环、怎么嵌套"（LoopInfo）、"循环是否处于后续 pass 需要
> 的规范形态"（LoopSimplify：preheader、单一 latch、专用出口）、"循环内定义的值怎么被
> 循环外使用"（LCSSA + SSAUpdater）。LICM、LoopRotate、Unswitch、IndVars、LoopUnroll
> 等一切循环 pass 的共同地基。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略）；`LoopInfo` 属分析（`bcc_opt`），`loop-simplify` 是独立 pass |
> | LLVM 参照 | `llvm/include/llvm/Support/GenericLoopInfo.h`、`llvm/include/llvm/Analysis/LoopInfo.h`、`llvm/lib/Analysis/LoopInfo.cpp`、`llvm/include/llvm/Analysis/LoopIterator.h`、`llvm/include/llvm/Analysis/LoopNestAnalysis.h`、`llvm/lib/Transforms/Utils/LoopSimplify.cpp`、`llvm/include/llvm/Transforms/Utils/LoopSimplify.h`、`llvm/lib/Transforms/Utils/LCSSA.cpp`、`llvm/include/llvm/Transforms/Utils/SSAUpdater.h`、`llvm/include/llvm/Transforms/Utils/LoopUtils.h`、`llvm/include/llvm/Transforms/Scalar/LoopPassManager.h`、`llvm/lib/Transforms/Scalar/LoopPassManager.cpp`、`llvm/lib/Passes/PassRegistry.def` |
> | 依赖 | `cfg-and-dominator-analysis.md`（回边 = 头支配尾）、`ir-mutation-foundation.md`（RAUW、phi 增删、`RedirectPredecessors`）、`pass-manager.md` §4.4（`LoopStandardAnalysisResults`、`LPMUpdater`） |
> | 被依赖 | LICM/LoopRotate/Unswitch/IndVars/LoopUnroll/LoopDeletion 等全部循环 pass 文档 |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题、谁消费它

| 问题 | 组件 | 消费者 |
|---|---|---|
| 哪些块构成循环？头/latch/出口/preheader 是谁？怎么嵌套？ | `LoopInfo`（分析结果） | 全部循环 pass、`print<loops>`、SCEV |
| 循环是否是"规范化"的（可安全做 preheader 上的代码移动）？ | `LoopSimplify`（pass） | LICM（代码移到 preheader）、LoopRotate、Unswitch、IndVars、LoopDeletion |
| 循环内定义、循环外使用的值是否都经出口 phi？ | `LCSSA`（性质 + 工具） | LICM（外提后 RAUW 即可）、Unswitch、IndVars、LoopUnroll（出口值修正） |
| 改写循环后值如何重连？ | `SSAUpdater` | LoopSimplify（拆 latch）、LCSSA、LICM |

### 1.2 基本原理

1. **自然循环**：回边是边 `u→v` 且 `v dom u`（头支配尾，`cfg-and-dominator-analysis.md`）；
   头 `v` 的自然循环 = `{v}` ∪ "沿前驱从 `u` 出发不经过 `v` 可达的块"。同一头的多个回边
   合并成一个循环（多 latch）；循环按头的 RPO 序发现、按包含关系组织成**循环森林**
   （子循环的块也属于父循环）。
2. **规范形态**（LLVM `llvm::simplifyLoop` 的三条不变量）：每个循环有**唯一 preheader**
   （头部的唯一非回边前驱）；**唯一 latch**（多条回边拆分后从单一块进入）；**专用出口**
   （exit 块只有唯一前驱且只属于该循环）。三者使"把指令移到循环前/后"有明确落点、
   "出口值重连"只需处理一个块。
3. **LCSSA**：循环内定义的 SSA 值若在循环外被使用，使用点必须是**出口块**中的 phi——
   于是"值在循环外只出现于出口"，外提/复制/删除循环时只需在出口 phi 上 RAUW。
4. **SSAUpdater**：改 CFG/移动定义后，在需要的块重建 SSA：调用方提供可用值
   （`AddAvailableValue`），查询某块内/块尾的到达值（自动插入 phi 并迭代）。

### 1.3 bcc 的现状对识别算法的意义

bcc codegen 的循环形态高度规则（F9/F10/F11）：`while.cond` 同时是 header 与 exiting、
`for.inc` 是 latch、`sw.epilog` 因 `continue` 直通外层条件可成为**第二个 latch**（实测
`/tmp/optdoc/ir/switch_continue.o0.ll` 的 `while.cond` 有 `sw.bb1` 与 `sw.epilog` 两个
latch）；不可达块（`sw.body`、`goto` 后匿名块）必须被识别算法忽略（R4）。
识别算法必须只用结构事实（支配关系 + 边），不得依赖块名（F22）。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 源码组织

| 位置 | 内容 |
|---|---|
| `llvm/include/llvm/Support/GenericLoopInfo.h` | `LoopBase`（`:59`）：`getHeader`（`:90`）、`getParentLoop`（`:99`）、`getSubLoops`（`:145`）、`getBlocks`（`:173`）、`getNumBackEdges`（`:248`）、`getExitingBlocks`（`:265`）、`getExitBlocks`（`:273`）、`getExitBlock`（`:277`）、`getUniqueExitBlocks`（`:285`）、`getUniqueExitBlock`（`:295`）、`getLoopPreheader`（`:316`）、`getLoopLatch`（`:326`）、`getLoopLatches`（`:330`）、`verifyLoop`（`:466`）、`verifyLoopNest`（`:469`）；`LoopInfoBase`：`getLoopFor`（`:631`）、`getTopLevelLoops`（`:665`）、`verify`（`:743`） |
| `llvm/include/llvm/Analysis/LoopInfo.h` | `class Loop`：`isRotatedForm`（`:303`）、`isLCSSAForm`（`:315`）、`isLoopSimplifyForm`（`:325`）；`class LoopInfo`（`:426`）；`LoopAnalysis`（新 PM 分析，`:587`）、printer（`:597`）、`LoopVerifierPass`（`:607`）、`printLoop` 声明（`:636`） |
| `llvm/lib/Analysis/LoopInfo.cpp` | `Loop::isLCSSAForm` 实现（`:484`）、`Loop::isLoopSimplifyForm` 实现（`:501`）、`LoopInfo` 从支配树构建（`:903`）、`LoopInfo::erase`（`:914`）、`LoopAnalysis::run`（`:996`）、`printLoop`（`:1016`）、`verifyAnalysis`（`:1255`） |
| `llvm/include/llvm/Analysis/LoopIterator.h` | `LoopBlocksDFS`（`:97`，循环内块的 DFS 序）、`LoopBlocksTraversal`（`:190`） |
| `llvm/include/llvm/Analysis/LoopNestAnalysis.h` | `class LoopNest`（`:29`）、`LoopNestAnalysis`（`:203`）、printer（`:214`）——循环嵌套的扁平视图（bcc 本期不做，见 §3.2） |
| `llvm/lib/Transforms/Utils/LoopSimplify.cpp` | `simplifyOneLoop`（`:475`）、`simplifyLoop`（`:695`）、`LoopSimplifyPass::run`（`:820`） |
| `llvm/include/llvm/Transforms/Utils/LoopSimplify.h` | `class LoopSimplifyPass`（`:54`） |
| `llvm/lib/Transforms/Utils/LCSSA.cpp` | `LCSSAPass::run`（`:538`） |
| `llvm/include/llvm/Transforms/Utils/SSAUpdater.h` | `class SSAUpdater`（`:39`）、`AddAvailableValue`（`:74`）、`HasValueForBlock`（`:78`）、`GetValueAtEndOfBlock`（`:86`）、`GetValueInMiddleOfBlock`（`:108`） |
| `llvm/include/llvm/Transforms/Utils/LoopUtils.h` | `appendLoopsToWorklist`（`:623` 范围版、`:648` LoopInfo 版）：LPM 工作表的填充顺序 |
| `llvm/include/llvm/Transforms/Scalar/LoopPassManager.h` | `LPMUpdater`（`:224`）、`FunctionToLoopPassAdaptor`（`:396`）：构造时把 `LoopSimplifyPass()` + `LCSSAPass()` 放进 `LoopCanonicalizationFPM`（`:408-409`） |
| `llvm/lib/Transforms/Scalar/LoopPassManager.cpp` | `FunctionToLoopPassAdaptor::run`（`:193`）：先跑规范化 FPM，再取 `LoopAnalysis`/`LoopStandardAnalysisResults`，`appendLoopsToWorklist(LI, Worklist)`（`:245-248`）填充后序工作表 |
| `llvm/lib/Passes/PassRegistry.def` | `FUNCTION_ANALYSIS("loops", LoopAnalysis())`（`:381`）、`FUNCTION_PASS("lcssa", LCSSAPass())`（`:479`）、`FUNCTION_PASS("loop-simplify", LoopSimplifyPass())`（`:486`） |

### 2.2 LoopInfo 的构建算法（`LoopInfo.cpp:903` 起）

```
analyze(DomTree):
  1. 对每个块 b：收集回边 u→b（b dom u）→ b 是候选头
  2. 按头的 RPO 序处理：从 u 沿前驱做"不经过 b"的 DFS 收集自然循环块
  3. DiscoverAndMapSubloop：收集到的块里若已有兄弟循环的成员 → 当前循环成为其父循环
  4. Loop::getBlocksVector() 按 DFS 从头出发的顺序保存（头在最前）
```

`-verify-loop-info`（`opt_help.txt:3065`）触发 `LoopInfoBase::verify`（`GenericLoopInfo.h:743`）
→ `verifyLoop`/`verifyLoopNest`（`:466/:469`）：块的 loop 归属映射一致、回边指向头、
子循环不相交、头部的 `idom` 在循环外。

### 2.3 `loop(...)` 适配器与遍历顺序（`LoopPassManager.cpp:193`）

1. 先跑**规范化 FPM**（`LoopCanonicalizationFPM` = `loop-simplify` + `lcssa`，
   `LoopPassManager.h:408-409`）——因此 LLVM 23 的 `-O2` 管线文本里**看不到**
   `loop-simplify`/`lcssa`（实测 `/tmp/optdoc/pipelines/O2.txt` 只有 `loop-simplifycfg`
   这个不同名字的 pass），它们是适配器内部加的。
2. 取 `LoopStandardAnalysisResults`（AA/AssumptionCache/DT/LI/SE/TLI/TRI/MSSA，
   `pass-manager.md` §4.4 是 bcc 的子集：`{f, dt, li, se}`）。
3. `appendLoopsToWorklist(LI, Worklist)`（`LoopPassManager.cpp:245-248`；声明
   `LoopUtils.h:623/:648`）：**后序**填充（内层先于外层、同层逆序）——循环 pass 默认
   先见最内层；`LPMUpdater`（`LoopPassManager.h:224`）让 pass 把新循环加回工作表
   （`AddLoop`）、把当前循环标记删除（`MarkLoopAsDeleted`，配合 `LoopInfo::erase`
   `LoopInfo.cpp:914`）。
4. 适配器结束后按合并的 `PreservedAnalyses` 失效函数级缓存。

### 2.4 LoopSimplify 与 LCSSA 的机制

- `simplifyLoop`（`LoopSimplify.cpp:695`）逐循环执行：插入 preheader（把非 latch 前驱
  重定向到新块、修复头 phi）、拆多 latch（各 latch 先跳到一个新 latch，跨 latch 的值经
  SSAUpdater 重连）、把非专用出口复制为专用出口块（出口 phi 与循环内定义值的改写都走
  SSAUpdater）。
- `LCSSAPass::run`（`LCSSA.cpp:538`）：对每个循环，把"循环内定义 → 循环外使用"的使用点
  改为出口块的 phi（phi 的入口按到达定义经 SSAUpdater 填充）。
- 实测 `print<loops>` 输出形态（LLVM 23.1.8，输入 bcc `-O0` IR）：

```sh
$ opt -S -passes='function(print<loops>)' -disable-output /tmp/optdoc/ir/loop_sum.o0.ll
Loop info for function 'sum':
Loop at depth 1 containing: %while.cond<header><exiting>,%while.body<latch>

$ opt -S -passes='function(mem2reg,print<loops>)' -disable-output /tmp/optdoc/ir/loop_shapes.o0.ll
Loop info for function 'nested':
Loop at depth 1 containing: %for.cond<header><exiting>,%for.body,%do.body,%do.cond,%do.end,%for.inc<latch>
    Loop at depth 2 containing: %do.body<header>,%do.cond<latch><exiting>
```

（`print<loops>` 不需要先 mem2reg——循环识别只依赖 CFG；上面第二个命令保留与
`cfg-and-dominator-analysis.md` §2.6 相同的口径。）

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本层中的角色 |
|---|---|---|
| `ir::DominatorTree`（回边判定） | `cfg-and-dominator-analysis.md` §4.1 | 识别算法的输入 |
| `ir::ReversePostorder/ReachableBlocks/Predecessors/Successors` | `ir-mutation-foundation.md` §4.5 | 遍历与回边收集 |
| `BasicBlock::PrependPhi`、`PhiNode::AddIncoming` | `ir-mutation-foundation.md` §4.4、`src/ir/instruction.cc:118-121` | preheader/出口 phi 的插入与填充 |
| `RedirectPredecessors/RemovePredecessor` | `ir-mutation-foundation.md` §4.5 | 重定向边并同步修 phi |
| `Value::ReplaceAllUsesWith`、`Instruction::EraseFromParent` | `ir-mutation-foundation.md` §4.2–4.3 | LCSSA 改写、死块清理 |
| `DomTreeUpdater` | `cfg-and-dominator-analysis.md` §4.2 | LoopSimplify 改 CFG 后保持支配树一致 |
| codegen 的块命名（`while.cond/for.inc/sw.epilog`…） | `src/codegen/codegen_stmt.cc:71-127, 153` | 仅用于**测试语料**的可读性；识别算法不依赖（F22） |

**需要新增（提案，定义见 §4）**：

| 需要 | 由谁提供 | 状态 |
|---|---|---|
| `opt::Loop`、`opt::LoopInfo`、`LoopAnalysis` | 本文 §4.1–4.2 | 新增 |
| `LoopSimplifyPass`（注册名 `loop-simplify`） | 本文 §4.3 | 新增 |
| LCSSA 工具 + `opt::SSAUpdater` | 本文 §4.4 | 新增 |
| `loop(...)` 适配器的规范化步骤 | 本文 §4.5（对齐 `pass-manager.md` §4.4） | 新增 |
| `print<loop-info>` / `verify<loop-info>` / `-verify-loop-info`（LLVM 文本名 `print<loops>`/`verify<loops>`） | 本文 §4.5 | 新增 |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 识别算法 | `LoopInfo::Analyze`（RPO + 回边 + DFS 合并） | 同一算法（§3.3）；不可达块在 `ReachableBlocks` 阶段剔除 | 算法本身就是结构性的；bcc 无 legacy PM 包装 |
| 规范化时机 | `FunctionToLoopPassAdaptor` 内的 `LoopCanonicalizationFPM`（`loop-simplify`+`lcssa`，`LoopPassManager.h:408-409`） | **`loop(...)` 适配器只跑 `loop-simplify`**（必做）；LCSSA 不进适配器 | bcc 目标管线中需要 LCSSA 的 pass（licm、unswitch、indvars、unroll）在**进入前**各自调用 LCSSA 工具做局部维护（§3.4）；全量 lcssa 对不需要的 pass 是纯开销 |
| LoopSimplify 后 LoopInfo 的维护 | 增量更新并保留 `LoopAnalysis` | 放弃保留（`PreservedAnalyses` 不含 `LoopAnalysis`），适配器在规范化后**重建** `LoopInfo` | `Analyze` 是 O(块+边)；重建简单、无增量 bug 面；LLVM 的增量是为了巨型函数的编译时间 |
| `LoopNest`（扁平嵌套视图） | `LoopNestAnalysis`（`LoopNestAnalysis.h:29`） | 不做（标注：`llvm/include/llvm/Analysis/LoopNestAnalysis.h` 存在，bcc 本期无消费者） | bcc 循环 pass 没有需要 LoopNest 的接口 |
| 遍历顺序 | 后序工作表（内层先、同层逆序，`LoopUtils.h:623`） | 相同后序；`LPMUpdater::AddLoop/MarkLoopAsDeleted` 同名同义 | 内层先适合 LICM/unroll（先在小循环完成代码移动）；Unswitch 类外层变换用 `AddLoop` 把新外层循环插回 |
| LCSSA 范围 | 全函数性质，管线级要求 | **局部性质**：`FormLCSSAForLoops(loops, dt, li)` 按需形成 + `IsLCSSAForm` 断言（`-verify-loop-info` 时检查） | 见 §3.4；与协调一致的"最小必要"原则 |
| `getLoopLatch` 多 latch 语义 | 返回 null（多于一个 latch，`GenericLoopInfo.h:240` 注释） | 相同；`GetLatches` 给全集 | `switch_continue` 实测正是双 latch 案例（§1.3） |
| 不可达循环 | 分析忽略不可达块 | 相同（R4/F11）：从入口不可达的块不参与识别；`goto` 造出的不可达自环不产生 `Loop` | §7.1 L8 用例固化 |

### 3.3 识别算法流程

```
LoopInfo::Analyze(f, dt):
  reachable = ir::ReachableBlocks(f)           # R4：不可达块不参与
  rpo = ir::ReversePostorder(f)                # 只含可达块
  headers = {}                                 # 头 → 回边源集合
  for bb in rpo:
    for p in ir::Predecessors(bb):
      if p ∈ reachable and dt.Dominates(bb, p): headers[bb] += p
  loops = {}; block_to_loop = {}               # 最内层归属
  for h in headers 按 rpo 序:                  # 头序 = 外层先于内层
    blocks = {h} ∪ NaturalLoopBlocks(latch, h)  # 从 latch 沿前驱 DFS、以 h 为界
    l = new Loop(h)
    for b in blocks:
      if block_to_loop[b] 是与 l 同头的兄弟循环 → 合并（多 latch 一头）
      elif block_to_loop[b] 存在且其头 ≠ h → b 属于子循环；把子循环挂为 l 的 subloop
      else: block_to_loop[b] = l; l.GetBlocksVector() 按 h 出发的 DFS 序追加
    子循环的父指针回填（一个子循环块集可能横跨……以"头"归属判定，LLVM 同法）
  顶层循环 = 头的 idom 不在任何循环内的那些（按 rpo 序）
  重建 GetLoopFor 表（最内层优先覆盖）

NaturalLoopBlocks(latch, header): 反向 DFS，遇 header 停。
```

`Loop::GetBlocks()` 的顺序 = 从 header 出发的 DFS 序（对齐 LLVM `getBlocks` 的"头在最前"，
`GenericLoopInfo.h:173`；§2.4 实测输出 `for.cond,for.body,do.body,do.cond,do.end,for.inc`
即此顺序）。

### 3.4 LoopSimplify 与 LCSSA 的 bcc 流程

**LoopSimplifyPass::Run（必做，`loop(...)` 适配器自动前置）**：

```
for loop in li.GetTopLevelLoops()（含子循环，rpo 序）:
  1. EnsurePreheader: 头的非 latch 前驱若多于一个或不是单一专用块:
       pre = 新块（插在头之前）；对每个非 latch 前驱 p：
         p 的终结指令目标改 pre（块 RAUW 不能用——只改边，用 phi 同步：
         头 phi 中来自 p 的入口块改 pre，值不变）；pre 建分支到头
  2. EnsureLatch（bcc 实测有双 latch 的循环，如 switch_continue）:
       若 GetLatches().size() > 1: 新 latch 块；
       各 latch 原回边改指 latch；头 phi 的对应入口改从 latch 到达（值经 SSAUpdater 重连，
       因为 latch 块内的定义可能与头 phi 的值相关）；latch 分支到头
  3. EnsureDedicatedExits: 对每个 exit 块 e：
       若 e 有多个前驱或前驱不全是本循环 → 复制专用出口 e'（只收本循环的边），
       原 e 保持外部；循环内定义值在 e 的使用改经 e' 中的 phi（SSAUpdater）
  全程: ir::DomTreeUpdater 批量 ApplyUpdates；结束时 dtu.GetDomTree() 一致
返回: None().Preserve<DominatorTreeAnalysis>()
     （LoopAnalysis 不保留——适配器随后重建，见 §3.2）
```

**LCSSA 工具（按需）**：

```
FormLCSSAForLoops(loops, dt, li):
  for loop in loops:
    for v in 循环内定义的指令结果（含 phi）:
      out_uses = 使用者不在本循环内的 uses（子循环定义的值按"最内层包含定义的循环"处理）
      if out_uses 为空: continue
      按 exit 块分组；对每个 exit e：
        phi = e.PrependPhi(v 类型)；phi.AddIncoming(<e 的各前驱处的到达值>, pred)
        到达值由 SSAUpdater 计算（AddAvailableValue(定义块, v) → GetValueAtEndOfBlock(pred)）
        out_uses 中属于 e 的全部 RAUW 到 phi
需要的 pass：licm（外提/下沉后外部的值引用）、simple-loop-unswitch（分支外移）、
indvars（归纳变量替换）、loop-unroll（出口 phi 修正）；loop-deletion 用 IsLCSSAForm 做
"无外部使用"的佐证。以上 pass 的文档 §4 均显式依赖本工具。
```

**SSAUpdater（bcc 版，§4.4）**：与 LLVM 同 API 面（`AddAvailableValue`/
`GetValueAtEndOfBlock`/`GetValueInMiddleOfBlock`）；实现是"从查询块沿前驱反推、按支配
关系决定是否需要 phi、phi 放在迭代的支配边界上"——正是
`cfg-and-dominator-analysis.md` §4.4 的 `ForwardIDFCalculator` 的反向用法，不重复造算法。

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | 双 latch 循环（`switch_continue` 实测：`sw.bb1` 与 `sw.epilog` 都回到 `while.cond`） | EnsureLatch 拆分；拆分前后 `-verify-loop-info` 全绿是验收线 |
| E2 | `continue` 穿过 switch 直达外层（`break_continue_stack_`，`src/codegen/codegen_stmt.cc:159-215`） | 识别算法只看边；preheader/exit 判定对"跨层边"天然正确 |
| E3 | 不可归约图（`cfg_edge_shapes.c` `@irr` 实测**无**循环） | 回边定义自动排除：`a↔x` 两方向都不是回边（头不支配尾）；`GetLoopFor` 返回 null |
| E4 | 不可达块/不可达自环（`goto_shapes.c` `@fwd`；`goto` 后向成环 `@bwd` 有真循环） | `ReachableBlocks` 过滤（R4）；`@bwd` 实测 `top<header><exiting>,if.then<latch>` |
| E5 | 单块循环（`top: goto top`） | 头=latch 同块：`GetNumBackEdges()==1`、`GetBlocks()=={top}`；preheader = entry（已是单一非回边前驱） |
| E6 | 循环体只有出口（`while (c) { }` 的 body 为空块） | 照常识别；LoopRotate 类 pass 才关心 body 形态 |
| E7 | 拆 latch 时头 phi 的入口值跨 latch 相关（循环变量自引用） | 值重连必须走 SSAUpdater 而不是朴素 RAUW（§3.4 第 2 步）；测试 L9 专查 |
| E8 | `MarkLoopAsDeleted` 后继续使用 Loop 指针 | `pass-manager.md` §4.4 契约：删除的循环对象在遍历末尾统一清理；`LoopInfo::erase`（LLVM `LoopInfo.cpp:914` 的对应物）负责父链与 `GetLoopFor` 表更新 |
| E9 | LoopSimplify 放弃保留 LoopAnalysis 导致适配器重建 | 重建发生在 `loop(...)` 适配器内、任何循环 pass 之前；观测上 `print<loops>` 的结果不变 |
| E10 | do-while 的"自然旋转形态" | bcc codegen 的 do-while（`do.body→do.cond`，`codegen_stmt.cc:106-108`）已是旋转形态：`IsRotatedForm`（单 latch 且 latch 在尾部、头不重复计算条件）实测为真（§7.1 L5）；while/for 形态为假，rotate pass（后续文档）负责转换 |

**风险**：LCSSA 的"局部维护"若被后续 pass 忘记调用，出口值仍指向循环内定义——用
`-verify-loop-info` 下的 `IsLCSSAForm` 断言与各消费 pass 文档的显式依赖（§3.4 列表）双保险。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/opt/analysis/loop_info.hh`（新增）

> **权威声明**：`Loop`/`LoopInfo` 以本节为权威定义。`scalar-evolution.md` §4 中出现的
> 最小 `Loop`/`LoopInfo` 片段（`GetHeader/GetLatches/GetExitingBlocks/GetExitBlocks/
> GetBlocks/GetParentLoop/GetSubLoops/IsSimplifyForm`、`LoopInfo::GetLoopFor`）与本文
> 同名方法语义一致；本文额外提供 `Contains/IsLoopInvariant/GetLoopLatch/
> GetLoopPreheader/GetExitingBlock/GetNumBackEdges/IsRotatedForm/IsLCSSAForm` 与
> `LoopInfo::GetTopLevelLoops/IsLoopHeader/ChangedBy/EraseLoop`。

```cpp
#pragma once
#include <map>
#include <string_view>
#include <vector>

#include "bcc/opt/analysis/dominators.hh"

namespace bcc::opt {

/// One natural loop in the loop forest (llvm::LoopBase,
/// llvm/include/llvm/Support/GenericLoopInfo.h:59).
class Loop {
 public:
  ir::BasicBlock* GetHeader() const noexcept { return blocks_.front(); }  // :90
  Loop* GetParentLoop() const noexcept { return parent_; }                // :99
  const std::vector<Loop*>& GetSubLoops() const noexcept { return subloops_; }  // :145
  /// Header-first DFS order (llvm::getBlocks, :173).
  const std::vector<ir::BasicBlock*>& GetBlocks() const noexcept { return blocks_; }
  bool Contains(const ir::BasicBlock* bb) const;
  bool Contains(const Loop& sub) const;
  unsigned GetNumBackEdges() const noexcept { return latches_.size(); }   // :248
  const std::vector<ir::BasicBlock*>& GetLatches() const noexcept { return latches_; }  // :330
  /// Null when != 1 latch (llvm::getLoopLatch, :326; 见 §3.5 E1).
  ir::BasicBlock* GetLoopLatch() const;
  /// Blocks inside the loop whose terminator leaves the loop; the targets are
  /// the exit blocks (llvm::getExitingBlocks/getExitBlocks, :265/:273).
  void GetExitingBlocks(std::vector<ir::BasicBlock*>& out) const;
  /// The unique exiting block, or null when there are 0 or >= 2
  /// (llvm::getExitingBlock, GenericLoopInfo.h:267 注释处).
  ir::BasicBlock* GetExitingBlock() const;
  void GetExitBlocks(std::vector<ir::BasicBlock*>& out) const;
  /// Unique preheader: the single non-latch predecessor of the header, when it
  /// has no other successors and is outside the loop (llvm::getLoopPreheader,
  /// :316). Null unless IsSimplifyForm().
  ir::BasicBlock* GetLoopPreheader() const;

  /// 是否处于 loop-simplify 的规范形态（llvm::Loop::isLoopSimplifyForm，
  /// LoopInfo.cpp:501；BRIEF §8 名录用 IsSimplifyForm 这个名字）。
  bool IsSimplifyForm() const;
  bool IsRotatedForm() const;        // 单 latch、条件在尾部（llvm::isRotatedForm，:303）
  bool IsLCSSAForm(const ir::DominatorTree& dt) const;
  /// 循环不变量判定（BRIEF §8 名录的最小成员）：v 是常量/参数/全局，或其定义块
  /// 不在本循环（含子循环）内。SCEV 之前的最粗粒度判定，供 licm/unswitch 预筛。
  bool IsLoopInvariant(const ir::Value* v) const;

 private:
  friend class LoopInfo;
  Loop* parent_ = nullptr;
  std::vector<Loop*> subloops_;
  std::vector<ir::BasicBlock*> blocks_;
  std::vector<ir::BasicBlock*> latches_;
};

/// Analysis result: the loop forest (llvm::LoopInfoBase/LoopInfo).
class LoopInfo {
 public:
  /// Full identification pass (llvm::LoopInfo::analyze, LoopInfo.cpp:903).
  static LoopInfo Analyze(const ir::Function& f, const ir::DominatorTree& dt);
  /// Innermost loop containing bb, or null (llvm::getLoopFor, :631).
  Loop* GetLoopFor(const ir::BasicBlock* bb) const;
  const std::vector<Loop*>& GetTopLevelLoops() const noexcept;  // :665
  /// bb 是否是某个循环的头（BRIEF §8 名录补充成员）。
  bool IsLoopHeader(const ir::BasicBlock* bb) const;
  /// 供适配器删除已消失的循环（llvm::LoopInfo::erase，LoopInfo.cpp:914）。
  void EraseLoop(Loop* l);
  /// pass 在不增删循环、只就地改了 loop 的块集/latch 时调用：重建该循环的
  /// 出口/preheader 缓存并保持 GetLoopFor 表一致（BRIEF §8 名录补充成员）。
  void ChangedBy(Loop* l);
  bool Invalidate(ir::Function&, const PreservedAnalyses& pa) {
    // 与 ir::DominatorTree::Invalidate 同一规则（cfg-and-dominator-analysis.md §4.3，
    // 两参签名同 pass-manager.md §4.3 的调用形态）；CFG 改动必然失效。
    return !pa.IsPreserved<LoopAnalysis>() &&
           !pa.IsSetPreserved<AllAnalysesOn<ir::Function>>() &&
           !pa.IsSetPreserved<CFGAnalyses>();
  }
 private:
  std::vector<Loop*> top_level_;
  std::map<const ir::BasicBlock*, Loop*> loop_for_;
};

/// New-PM style analysis (llvm::LoopAnalysis, llvm/include/llvm/Analysis/LoopInfo.h:587)。
/// BRIEF §8 名录：kName = "loop-info"（LLVM 的注册名是 "loops"，PassRegistry.def:381；
/// bcc 的文本名按名录取 loop-info，`print<loops>` 的 bcc 对应项见 §4.2）。
struct LoopAnalysis {
  using Result = LoopInfo;
  static constexpr std::string_view kName = "loop-info";
  Result Run(ir::Function& f, FunctionAnalysisManager& fam) {
    const ir::DominatorTree& dt = fam.GetResult<DominatorTreeAnalysis>(f);
    return LoopInfo::Analyze(f, dt);
  }
};

}  // namespace bcc::opt
```

### 4.2 `include/bcc/opt/analysis/loop_info.hh` 的打印与校验 pass（同文件声明）

```cpp
/// print<loop-info>：逐层缩进输出 §2.4 实测格式
///   Loop at depth 1 containing: %for.cond<header><exiting>,…,%for.inc<latch>
/// （LLVM 的等价文本是 print<loops>——分析注册名不同，格式一致。）
struct LoopPrinterPass {
  static constexpr std::string_view kName = "print";   // 保留元素，参数 "loop-info"
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam);
};
/// verify<loop-info> / -verify-loop-info：§3.2 E 列表的六项断言
/// （llvm::LoopVerifierPass，LoopInfo.h:607；LoopInfoBase::verify，GenericLoopInfo.h:743）。
struct LoopVerifierPass {
  static constexpr std::string_view kName = "verify";  // 保留元素，参数 "loops"
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam);
};
```

`-verify-loop-info` 的检查清单（实现于 `src/opt/analysis/loop_info.cc`）：

1. `GetLoopFor(bb)` == 最内层 `Contains(bb)` 的循环（遍历一致性）；
2. 每个头的 `idom` 在循环外；
3. `GetLatches()` 的每个成员终结指令目标是头；`GetNumBackEdges` 与回边集合一致；
4. 子循环块集互不相交且都包含于父循环；
5. `GetExitBlocks` 的块都在循环外；
6. `IsSimplifyForm()` 为真时：preheader 存在、唯一 latch、出口专用（逐一复核）。

### 4.3 `include/bcc/opt/scalar/loop_simplify.hh`（新增）

```cpp
#pragma once
#include "bcc/opt/analysis/loop_info.hh"
#include "bcc/opt/pass_manager.hh"

namespace bcc::opt {

/// Puts loops into canonical form: preheader, single latch, dedicated exits
/// (llvm::LoopSimplifyPass, llvm/include/llvm/Transforms/Utils/LoopSimplify.h:54;
/// algorithm llvm::simplifyLoop, LoopSimplify.cpp:695).
struct LoopSimplifyPass {
  static constexpr std::string_view kName = "loop-simplify";  // PassRegistry.def:486
  static bool IsRequired() { return false; }

  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam) {
    auto& li = fam.GetResult<LoopAnalysis>(f);
    // GetResult 返回 const&；可变访问桥接见 cfg-and-dominator-analysis.md §3.4
    auto& dt = const_cast<ir::DominatorTree&>(fam.GetResult<DominatorTreeAnalysis>(f));
    ir::DomTreeUpdater dtu(f, &dt);
    // 全部循环（含子循环，按头的 rpo 序）；SimplifyLoop 见下方的库入口
    bool changed = false;
    for (Loop* l : AllLoopsInRpo(li)) changed |= SimplifyLoop(*l, dt, li, dtu);
    if (!changed) return PreservedAnalyses::All();
    // DT 已经 dtu 更新；LoopInfo 交给调用方（loop(...) 适配器重建）。
    return PreservedAnalyses::None().Preserve<DominatorTreeAnalysis>();
  }
};

/// Library entry for other passes (llvm::simplifyLoop).
bool SimplifyLoop(Loop& loop, const ir::DominatorTree& dt, LoopInfo& li,
                  ir::DomTreeUpdater& dtu);

/// 全部循环（外层先于内层，按头的 RPO 序；llvm::simplifyLoop 的遍历序）。
std::vector<Loop*> AllLoopsInRpo(const LoopInfo& li);
}  // namespace bcc::opt
```

### 4.4 `include/bcc/opt/utils/lcssa.hh`、`ssa_updater.hh`（新增）

```cpp
// lcssa.hh
namespace bcc::opt {
/// Force LCSSA on the given loops (llvm::computeLCSSA; LCSSAPass::run,
/// LCSSA.cpp:538 uses this per-function). Returns true if phis were added.
bool FormLCSSAForLoops(const std::vector<Loop*>& loops,
                       const ir::DominatorTree& dt, LoopInfo& li);
}  // namespace bcc::opt

// ssa_updater.hh（llvm::SSAUpdater，llvm/include/llvm/Transforms/Utils/SSAUpdater.h:39）
namespace bcc::opt {
class SSAUpdater {
 public:
  explicit SSAUpdater(const ir::DominatorTree& dt) : dt_(dt) {}
  void Initialize(const ir::Type* type);
  void AddAvailableValue(ir::BasicBlock* bb, const ir::Value* v);        // :74
  bool HasValueForBlock(ir::BasicBlock* bb) const;                       // :78
  /// 到达 bb 末尾的值；需要时在 bb 的迭代支配边界插 phi（phi 落点由
  /// cfg-and-dominator-analysis.md §4.4 的 ForwardIDFCalculator 计算）。
  const ir::Value* GetValueAtEndOfBlock(ir::BasicBlock* bb);             // :86
  /// 到达 bb 内"第一条非 phi 之后"的值（:108）。
  const ir::Value* GetValueInMiddleOfBlock(ir::BasicBlock* bb);
 private:
  const ir::DominatorTree& dt_;
  const ir::Type* type_ = nullptr;
  std::map<ir::BasicBlock*, const ir::Value*> available_;
  std::map<ir::BasicBlock*, ir::PhiNode*> created_phis_;
};
}  // namespace bcc::opt
```

### 4.5 与 `pass-manager.md` §4.4 的对齐（`loop(...)` 适配器）

```cpp
// PassManager<Loop, LoopAnalysisManager&, LoopStandardAnalysisResults&, LPMUpdater&>
// 的执行骨架（pipeline-builder-and-cli.md 的 loop(...) 容器；对齐 LLVM
// FunctionToLoopPassAdaptor::run，LoopPassManager.cpp:193）：
PreservedAnalyses RunLoopPipeline(ir::Function& f, FunctionAnalysisManager& fam) {
  // 1. 规范化（必做；LLVM 还含 LCSSAPass——bcc 不含，见 §3.2）
  RunLoopSimplify(f, fam);
  // 2. 规范化可能改 CFG → 显式失效后按需重算 LoopInfo（§3.2 的取舍；
  //    AnalysisManager 的两步 API 均为 pass-manager.md §4.3 的契约成员）
  fam.Invalidate<LoopAnalysis>(f);
  LoopInfo& li = const_cast<LoopInfo&>(fam.GetResult<LoopAnalysis>(f));
  // 3. 树与循环聚合（GetResult 返回 const&；可变访问的桥接说明见
  //    cfg-and-dominator-analysis.md §3.4）
  auto& dt = const_cast<ir::DominatorTree&>(fam.GetResult<DominatorTreeAnalysis>(f));
  LoopStandardAnalysisResults lar{f, dt, li, /*se=*/nullptr};
  // 4. 后序工作表（内层先、同层逆序；llvm::appendLoopsToWorklist，LoopUtils.h:648）
  std::vector<Loop*> worklist;
  AppendLoopsToWorklist(li, worklist);
  LPMUpdater updater(worklist);
  LoopAnalysisManager lam;
  PreservedAnalyses combined = PreservedAnalyses::All();
  while (Loop* l = worklist.Pop()) {
    if (updater.IsLoopDeleted(*l)) continue;
    combined.Intersect(lpm_.Run(*l, lam, lar, updater));
  }
  return combined;   // 循环 pass 的保留集约定见 pass-manager.md §3.2
}
```

`LoopStandardAnalysisResults`/`LPMUpdater` 的完整定义在 `pass-manager.md` §4.4
（`{f, dt, li, se}`；`AddLoop`/`MarkLoopAsDeleted`/`IsLoopDeleted`），本文不重复定义；
`AppendLoopsToWorklist` 是其配套工具（声明于 `loop_info.hh`）。

### 4.6 所有权、生命周期、模块依赖与调用关系

- `Loop` 对象由 `LoopInfo` 拥有（`unique_ptr`）；循环 pass 只持引用；删除走
  `LPMUpdater::MarkLoopAsDeleted` + `LoopInfo::EraseLoop`。
- `LoopInfo` 是 `LoopAnalysis::Result`，由 `FunctionAnalysisManager` 缓存；失效规则见
  §4.1（`CFGAnalyses` 必失效）。
- 模块依赖：`src/opt/analysis/loop_info.cc` → `bcc_opt` + `bcc_ir`（支配树）；
  `src/opt/scalar/loop_simplify.cc`、`src/opt/utils/{lcssa,ssa_updater}.cc` 同层。
  不依赖前端/AST。
- 调用关系：`loop(...)` 适配器 → `LoopSimplifyPass` → `DomTreeUpdater`；适配器 →
  `LoopAnalysis` → `ir::DominatorTree`；各循环 pass → `LoopStandardAnalysisResults` +
  `SSAUpdater`/`FormLCSSAForLoops`。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/analysis/loop_info.hh`、`src/opt/analysis/loop_info.cc` | 新增 | `Loop`、`LoopInfo`、`LoopAnalysis`、printer/verifier pass | 识别与查询 |
| `include/bcc/opt/scalar/loop_simplify.hh`、`src/opt/scalar/loop_simplify.cc` | 新增 | `LoopSimplifyPass`、`SimplifyLoop` | 规范形态 |
| `include/bcc/opt/utils/lcssa.hh`、`src/opt/utils/lcssa.cc` | 新增 | `FormLCSSAForLoops` | 局部 LCSSA |
| `include/bcc/opt/utils/ssa_updater.hh`、`src/opt/utils/ssa_updater.cc` | 新增 | `SSAUpdater` | 值重连（LoopSimplify/LCSSA/licm 共用） |
| `src/opt/pipeline.cc` | 修改：`loop(...)` 适配器执行骨架（§4.5）加入规范化与重建 | 容器语义 | LLVM 同构 |
| `src/opt/pass_registry.cc` | 修改：注册 `loop-simplify`（函数 pass）与 `print`/`verify` 的 `loops` 参数 | 文本管线可选中 | 对齐 `PassRegistry.def:486/:381` |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入上述 `.cc` | 构建 | — |
| `tests/unittest/opt/loop_info_test.cc` | 新增 | §7.1 的 L1–L10 | 验证 |
| `tests/unittest/opt/loop_simplify_test.cc`、`ssa_updater_test.cc` | 新增 | §7.2 | 验证 |
| `tests/regression/opt/loop-info/*.c|.check` | 新增 | `print<loop-info>` 快照 | 回归 |
| `tests/CMakeLists.txt` | 修改：加入上述 target | 接入 | — |

前置：`cfg-and-dominator-analysis.md` 的 `ir::DominatorTree` 与 `DomTreeUpdater`；
`ir-mutation-foundation.md` 的 phi/块编辑 API。`lcssa` 独立函数 pass 本期不注册
（消费 pass 走 `FormLCSSAForLoops`；若后续需要再对齐 `PassRegistry.def:479`）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式（实测）

```sh
export PATH=/tmp/llvm-23.1.8/LLVM-23.1.8-Linux-X64/bin:$PATH
opt -S -passes='function(print<loops>)' -disable-output x.ll         # 循环森林（§2.4 格式）
opt -S -passes='function(loop-simplify)' -disable-output x.ll        # 单独跑规范化
opt -S -passes='function(lcssa)' -disable-output x.ll                # 单独跑 LCSSA
opt -verify-loop-info -O2 -disable-output x.ll                       # 循环信息自验证（opt_help.txt:3065）
opt -O2 -print-pipeline-passes -disable-output x.ll | tr ',' '\n' | grep -n 'loop('
  # 实测：loop-simplify/lcssa 不出现在文本里（FunctionToLoopPassAdaptor 内部加，
  # LoopPassManager.h:408-409）；看到的 loop(...) 就是适配器
```

### 6.2 与优化级别的关系

LLVM 的 O1/O2/O3 都在循环段前有规范化（适配器内置），O0 无循环 pass；`loop-simplify`
与 `lcssa` 可以像任何函数 pass 一样在 `-passes=` 中显式出现，但默认管线的文本**不含**它们。
bcc 目标管线（架构总览 §6.2–6.4）同构：`loop(...)` 出现处即有规范化。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印循环 | `cc_dump -emit-ir -passes='function(print<loop-info>)' t.c` |
| 单独规范化 | `cc_dump -emit-ir -passes='function(loop-simplify)' t.c` |
| 循环 pass 容器 | `cc_dump -emit-ir -passes='function(loop(licm))' t.c`（适配器自动先规范化） |
| 自验证 | `cc_dump -emit-ir -O2 -verify-loop-info t.c`；细粒度 `-passes='function(loop-simplify,verify<loop-info>)'` |
| 与 `-verify-each` 组合 | `cc_dump -emit-ir -O2 -verify-each -verify-loop-info t.c` |

`print`/`verify` 保留元素的参数 `loops`（`pipeline-builder-and-cli.md` §3.3）。
**策略归属**：`loop-simplify` 是独立 pass + `loop(...)` 容器的内置前置；LCSSA 是工具
（非 pass）；LoopInfo 是分析（按需计算，不出现在管线文本）。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 循环形状矩阵（断言 header/latch/exit/preheader）

| # | 形状 | 输入 | 预期（手算 == LLVM 实测） |
|---|---|---|---|
| L1 | 无循环（直线/菱形） | `if_join` 类样本 | `GetTopLevelLoops()` 空；`GetLoopFor` 恒 null |
| L2 | while（`loop_sum.c`） | 实测 | header=while.cond、latch=while.body、exiting=while.cond、exit={while.end}；SimplifyForm 前 preheader=null（头有 1 个非 latch 前驱 entry，但 entry 有 2 个后继→非专用） |
| L3 | for（`indvars.c` 形态） | header=for.cond（同时 exiting）、latch=for.inc | 与 §2.4 嵌套输出的 depth 1 行一致 |
| L4 | 嵌套 for+do（`loop_shapes.c`） | 实测 | 外层含 6 块、内层 do.body/do.cond；`GetSubLoops().size()==1`；内层 `Contains(do.cond)`；`do.end ∉ 内层 ∉ …` |
| L5 | do-while（旋转形态） | `do.body→do.cond→{do.body,do.end}` | `IsRotatedForm()==true`（单 latch、条件在尾）；L2/L3 为 false |
| L6 | 双 latch（`switch_continue.c`） | 实测 | latches={sw.bb1, sw.epilog}；`GetLoopLatch()==null`；LoopSimplify 后 latch 唯一且 `-verify-loop-info` 通过 |
| L7 | 向后 goto（`goto_shapes.c` `@bwd`） | 实测 | header=top、latch=if.then；退出 if.end |
| L8 | 前向 goto / 不可达自环（`@fwd`；不可达 `goto top` 块） | 无循环 / 循环不含不可达块 | `ReachableBlocks` 过滤生效（R4） |
| L9 | 自环（`cfg_edge_shapes.c` `@selfloop`） | 实测 | header=latch=top；`GetNumBackEdges()==1`；preheader=entry |
| L10 | 不可归约（`cfg_edge_shapes.c` `@irr`） | 实测无循环 | 回边集合空；`GetLoopFor` 恒 null |
| L11 | 双出口循环（break + 条件退出） | 手搭 | `GetExitBlocks().size()==2`；各 exit 前驱只来自循环内（否则 E3 专用化） |
| L12 | 多头合并（switch 两 latch 同头，同 L6 但值流交叉） | L6 的 SSA 变体 | 合并后单 Loop 对象；块集 = 两自然循环并集 |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/loop_info_test.cc（节选）
TEST_F(OptTest, LoopInfo WhileShape) {
  Lower("int sum(int n) { int s = 0; int i = 0;"
        "  while (i < n) { s += i; i++; } return s; }");
  opt::LoopInfo li = GetLoopInfo();                     // 夹具：fam.GetResult<LoopAnalysis>
  ASSERT_EQ(li.GetTopLevelLoops().size(), 1u);
  opt::Loop* l = li.GetTopLevelLoops()[0];
  EXPECT_STREQ(NameOf(l->GetHeader()).c_str(), "while.cond");
  EXPECT_EQ(l->GetNumBackEdges(), 1u);
  std::vector<ir::BasicBlock*> exits;
  l->GetExitBlocks(exits);
  ASSERT_EQ(exits.size(), 1u);
  EXPECT_STREQ(NameOf(exits[0]).c_str(), "while.end");
  EXPECT_FALSE(l->IsSimplifyForm());                // entry 有 2 个后继（L2）
}

TEST_F(OptTest, LoopSimplifyCreatesPreheaderAndSingleLatch) {
  Lower(SwitchContinueSource());                        // §7.1 L6 的源码
  EXPECT_TRUE(Run("function(loop-simplify)"));
  opt::LoopInfo li = GetLoopInfo();
  opt::Loop* l = li.GetTopLevelLoops()[0];
  EXPECT_TRUE(l->IsSimplifyForm());
  EXPECT_NE(l->GetLoopPreheader(), nullptr);
  EXPECT_EQ(l->GetNumBackEdges(), 1u);
  EXPECT_TRUE(VerifyLoops(f, li).empty());              // -verify-loop-info 语义（§4.2）
}
```

SSAUpdater 用例（`ssa_updater_test.cc`）：两 latch 各定义 `%i` 的更新 →
`GetValueAtEndOfBlock(preheader)` 抽出单一值并在头放 phi（L7/L12 的值流交叉）。

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier | `OptTest::Run` 管线前后 `ir::VerifyModule`；LoopSimplify 的块/phi 改写最易产生 V11 类违规 |
| `-verify-loop-info` | 规范化前后各跑一次 `verify<loops>`（§4.2 六项）；LLVM 对照 `LoopInfoBase::verify`（`GenericLoopInfo.h:743`） |
| LLVM 交叉对照 | 同一 `.ll` 上 `opt -passes='function(print<loops>)'` 与 bcc `print<loop-info>` 的循环森林逐块一致（§2.4 快照）；调试辅助，非预言机 |
| 差分执行 | `tests/differential/opt_diff_test.sh`：`loop-simplify` 单独与 `loop(licm)` 组合在差分语料上行为一致 |
| 结构不变量 | LoopSimplify 后：每循环恰一 latch、头恰一非 latch 前驱且该前驱只此一个后继、出口专用 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/loop_info_test.cc              # L1–L10 + Verify 六项
tests/unittest/opt/loop_simplify_test.cc          # L2/L6/L11 的规范化前后对比
tests/unittest/opt/ssa_updater_test.cc            # 值流交叉重连
tests/regression/opt/loop-info/loop_sum.c|.check  # print<loop-info> 快照（§2.4 格式）
tests/regression/opt/loop-info/nested.c|.check
tests/regression/opt/loop-info/switch-continue.c|.check
tests/differential/corpus/loop_*.c                # 差分语料补充
```

经 `gtest_discover_tests` 进 ctest（`testing-and-verification.md` §5）。

---

## 8. 可观测性设计（Observability）

- **打印**：`print<loop-info>` 输出与 LLVM 的 `print<loops>` 逐字同格式（§2.4 实测样例），便于与 `opt` diff。
- **统计量**（`src/opt/analysis/loop_info.cc`、`loop_simplify.cc`）：

  | 统计量 | 含义 |
  |---|---|
  | `loop-simplify-NumLoopsSimplified` | 达到规范形态的循环数 |
  | `loop-simplify-NumPreheadersCreated` | 新建 preheader 数 |
  | `loop-simplify-NumLatchSplit` | 拆分的 latch 边数（switch_continue 上应为 2） |
  | `lcssa-NumExitPhisCreated` | 出口 phi 数（`FormLCSSAForLoops`） |
  | `loops-NumAnalyzed` | `LoopInfo::Analyze` 执行次数（观测适配器重建，§3.5 E9） |

- **未触发原因 remark**：`loop-simplify` 对已规范形态的循环发
  `Analysis("AlreadySimplified", "loop '<header>' already in simplify form")`；
  `verify<loop-info>` 的失败消息形如
  `f: while.cond: loop header's idom is inside the loop`（`-verify-loop-info` 语义）。
- 查看循环 pass 改了什么：`-passes='function(loop(licm))' -print-changed=diff`
  （`observability.md` §6.1）；循环粒度的 IR 打印由 `IRPrinter::PrintLoop`
  （`observability.md` §5）支持。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| T1 `Loop`/`LoopInfo::Analyze` | `cfg-and-dominator-analysis.md` T1 | `loop_info.*` | §7.1 L1–L10 的识别结果与手算/LLVM 实测一致 |
| T2 `print<loop-info>` + `verify<loop-info>`（六项校验） | T1 | printer/verifier | 快照回归；人为构造的坏循环信息被报告 |
| T3 `SSAUpdater` | T1, `cfg-and-dominator-analysis.md` T5 | `ssa_updater.*` | L7/L12 值流交叉用例；与 `ForwardIDFCalculator` 的 phi 落点一致 |
| T4 `LoopSimplifyPass`（preheader/latch/出口三步） | T3, `ir-mutation-foundation.md` M2–M4 | `loop_simplify.*` | L2/L6/L11 规范化后 `IsSimplifyForm`；`-verify-each` 全绿 |
| T5 `FormLCSSAForLoops` | T3 | `lcssa.*` | 出口 phi 与 `IsLCSSAForm` 断言；licm 文档的接入示例可编译 |
| T6 `loop(...)` 适配器（规范化 + 后序工作表 + `LPMUpdater`） | T4, `pass-manager.md` T5 | `pipeline.cc` 扩展 | `loop(licm)` 端到端；`LPMUpdater::AddLoop` 用例（新循环入表） |
| T7 注册 + 驱动选项 | T6, `pipeline-builder-and-cli.md` B3 | `pass_registry.cc`、`opt_driver.cc` | §6.3 全部命令可跑 |
| T8 回归 + 差分 | T7, `testing-and-verification.md` V3/V4 | 回归用例、差分语料 | 回归全绿；`loop-simplify` 与 `loop(licm)` 差分 100% 一致 |

**完成定义**：

1. §7.1 的 L1–L12 全部通过；L2/L3/L4/L6/L7/L9/L10 与 LLVM 23.1.8 的 `print<loops>`
   实测输出逐块一致。
2. 全部 codegen 语料上：`function(loop-simplify)` 后 `-verify-loop-info` 零消息，
   且每个可达循环满足三条规范不变量。
3. `-verify-each -verify-loop-info -O1` 在差分语料上 100% 行为一致。
4. LICM/LoopRotate/Unswitch 文档所需的查询（preheader/latch/exit/Contains）都能只用
   §4 的 API 表达。

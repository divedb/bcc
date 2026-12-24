# 标量演化（Scalar Evolution / SCEV）

> 把"变量在循环里怎么变"变成代数表达式：`{start,+,step}<loop>` 及其闭式运算。
> 它是 IndVarSimplify、LoopStrengthReduce、LoopUnroll（trip count）、LoopIdiom、
> IRCE 等循环优化的**唯一**行程数来源——没有 SCEV，这些 pass 在 bcc 里无从谈起。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（分析），属于 `bcc_opt` 层 |
> | LLVM 参照 | `llvm/include/llvm/Analysis/ScalarEvolution.h`、`llvm/lib/Analysis/ScalarEvolution.cpp`、`llvm/include/llvm/Analysis/ScalarEvolutionExpressions.h`、`llvm/include/llvm/Analysis/ScalarEvolutionDivision.h`、`llvm/lib/Analysis/ScalarEvolutionDivision.cpp`、`llvm/include/llvm/Analysis/ScalarEvolutionNormalization.h`、`llvm/include/llvm/Analysis/ScalarEvolutionPatternMatch.h`、`llvm/include/llvm/Analysis/IVUsers.h`、`llvm/lib/Analysis/IVUsers.cpp`、`llvm/include/llvm/Transforms/Utils/ScalarEvolutionExpander.h`、`llvm/lib/Transforms/Utils/ScalarEvolutionExpander.cpp` |
> | 依赖 | `ir-mutation-foundation.md`、`cfg-and-dominator-analysis.md`（`DominatorTreeAnalysis`）、`loop-analysis.md`（`Loop`/`LoopInfo`/`LoopAnalysis`，由另一文档同时定义；本文 §4 列出所假设的 API 名） |
> | 被依赖 | IndVarSimplify、LoopStrengthReduce（`loop-reduce`）、LoopUnroll、LoopIdiom、IRCE、LoopBoundSplit、SCEVAA（远期） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题

| 查询 | 回答 | 典型消费者 |
|---|---|---|
| `GetSCEV(value)` | 这个值在循环维度上的表达式 `{0,+,1}`、`{@a,+,4}`、`zext {…}`… | 全部消费者 |
| `GetBackedgeTakenCount(loop)` | 循环**回边被执行多少次**（trip count − 1） | LoopUnroll、IRCE、LoopDeletion |
| `GetExitCount(loop, exiting_bb)` | **这条出口**执行时的行程数 | IndVars、IRCE（多出口区分） |
| `IsLoopInvariant(scev, loop)` / `GetLoopDisposition` | 循环不变 / 可计算 / 随循环变化 | LICM 提升、LoopIdiom 识别 |
| `SCEVExpander::ExpandCodeFor(scev, ip)` | 把表达式**物化回 IR 指令** | IndVars、LSR |

**谁消费它**（LLVM 注册名，`llvm/lib/Passes/PassRegistry.def`）：`indvars`（:790）、
`loop-reduce`/LSR（:798）、`loop-unroll`（:640）、`loop-idiom`、`irce`（:474）、
`loop-bound-split`（:792）、`loop-predication`、`loop-versioning-licm`（:802）；分析注册
`FUNCTION_ANALYSIS("scalar-evolution", ScalarEvolutionAnalysis())`（:390）、循环级
`LOOP_ANALYSIS("iv-users", IVUsersAnalysis())`（:774）。循环 pass 管理器把
`ScalarEvolution&` 放进 `LoopStandardAnalysisResults`（`pass-manager.md` §4.4）共享。

### 1.2 核心原理与复杂度

SCEV 把值归类为**闭式多项式**：`SCEVAddRecExpr {start,+,step}<loop>` 表示第 k 次迭代
时值为 `start + k*step`（模 2^W 语义）。表达式按结构 hash-consing 唯一化（LLVM 用
`FoldingSet`，`ScalarEvolution.h:249` 的 `class SCEV : public FoldingSetNode` +
`FoldingSetNodeIDRef FastID` :252-254），因此表达式相等 = 指针相等——比较、代数化简、
缓存查询都是 O(1)。

**行程数求解**：对每个出口的条件分支 `icmp pred i, n`，把 `i` 换成其 `AddRec` 闭式、
解不等式得出口计数（`ScalarEvolution.cpp` 的 `computeBackedgeTakenCount` :9135、
`howFarToZero` :8938 附近、`howManyLessThans` :9637）；解不出返回
`SCEVCouldNotCompute`（`ScalarEvolution.h:365`）。复杂度：`GetSCEV` 每值一次递归
（带 memo）；失效最坏 O(该循环内表达式数)。

### 1.3 与 bcc 其他文档的边界

- 循环本身的识别、规范化（LoopSimplify/LCSSA）由 `loop-analysis.md` 负责——SCEV
  假定输入是 `LoopInfo` 给出的自然循环集合，**阶段 1 要求** `IsSimplifyForm()`
  （单回边、专设前驱/后继块）才计算行程数；
- IndVars/LSR 等"改 IR"的 pass 各自成文档；本文交付表达式层、行程数与 Expander；
- `nsw/nuw` 标志本身由 `ir-extensions-roadmap.md` 立项——本文 §3.2 给出无标志下
  的保守规则与显式证明义务（R2）。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 源码路径

| 组件 | 路径 | 要点 |
|---|---|---|
| `ScalarEvolution` 主类 | `llvm/include/llvm/Analysis/ScalarEvolution.h`（`getSCEV` :728、`getAddRecExpr` :790-797、`getBackedgeTakenCount` :1085、`getSCEVAtScope` :959-962、`forgetLoop` :1144、`forgetValue` :1155、`getCouldNotCompute` :835） | 唯一化表、缓存（`BackedgeTakenInfo`）、失效 |
| 表达式层次 | `llvm/include/llvm/Analysis/ScalarEvolutionExpressions.h`（`SCEVConstant` :62、`SCEVCastExpr` :105、`SCEVTruncateExpr` :172、`SCEVZeroExtendExpr` :184、`SCEVSignExtendExpr` :198、`SCEVAddExpr` :283、`SCEVMulExpr` :307、`SCEVUDivExpr` :322、`SCEVAddRecExpr` :365、`SCEVSMaxExpr`/`SCEVUMaxExpr` :483-495；`scAddRecExpr` 等 `SCEVTypes` 枚举见 `ScalarEvolution.h:49` 处声明） | `isa<SCEVAddRecExpr>` 等 classof |
| NoWrapFlags | `llvm/include/llvm/Analysis/ScalarEvolution.h:71-97`（`NUW/NSW/NW` 位域注释与作用域规则） | bcc 阶段 1 无标志（§3.2） |
| 除法/归一化/模式匹配/IVUsers | `llvm/include/llvm/Analysis/ScalarEvolutionDivision.h` + `llvm/lib/Analysis/ScalarEvolutionDivision.cpp`（`SCEVDivision`，LSR 的精确除法）、`llvm/include/llvm/Analysis/ScalarEvolutionNormalization.h`（`NormalizeSCEV/DenormalizeSCEV`；**无对应 .cpp**——release/23.x 实测 404，实现内联于 LSR）、`llvm/include/llvm/Analysis/ScalarEvolutionPatternMatch.h`、`llvm/include/llvm/Analysis/IVUsers.h` + `llvm/lib/Analysis/IVUsers.cpp`（`IVUsersAnalysis`，LSR 输入） | 本文阶段 2/3 |
| Expander | `llvm/include/llvm/Transforms/Utils/ScalarEvolutionExpander.h`（`class SCEVExpander` :64、`expandCodeFor` :321-330、`isSafeToExpand` :306）、`llvm/lib/Transforms/Utils/ScalarEvolutionExpander.cpp` | 表达式 → 指令 |
| 求解器 | `llvm/lib/Analysis/ScalarEvolution.cpp`：`computeBackedgeTakenCount` :9135、`howFarToZero`（:8938 注释起）、`howManyLessThans` :9637、`getExitCount` :8625、`ExitLimit` 结构 | 行程数 |
| 打印/校验 | `print<scalar-evolution>`（PassRegistry.def:538）、`verify<scalar-evolution>`（:577） | §6/§8 |

### 2.2 核心数据结构

**表达式层次**（`ScalarEvolutionExpressions.h`，构造自轻到重）：

```
SCEVConstant(C)                    常量
SCEVUnknown(V)                     无法归类的值（参数、load 结果、alloca 地址…）
SCEVTruncateExpr / ZeroExtend / SignExtend(X, T)   整型转换
SCEVAddExpr({a, b, c, …})          求和（操作数已排序）
SCEVMulExpr({a, b, …})             求积
SCEVUDivExpr(a, b)                 无符号除
SCEVAddRecExpr({start,+,step}<L>)  递归：第 k 次 ≙ start + k·step（模 2^W）
SCEVSMaxExpr / SCEVUMaxExpr({…})   最大值（bcc 阶段 2 再做）
SCEVCouldNotCompute                行程数不可计算的哨兵单例（ScalarEvolution.h:365）
```

**NoWrapFlags**（`ScalarEvolution.h:71-97`）：`AddRec` 可携带 `<nuw>`/`<nsw>`/`<nw>`；
注释明确标志**作用域**（定义点支配的使用点）与"NUW/NSW 蕴含 NW"。重要事实：标志
**不是**只能来自 IR 的 `nsw`——SCEV 会自己证明（§2.3 实测）。

**缓存与唯一化**（`ScalarEvolution.h:249-254`）：`FoldingSet`（结构 hash 的 intern 表）
保证同构表达式唯一（表达式相等 = 指针相等）；`ValueExprMap` 记录 `Value → SCEV`；
`BackedgeTakenInfo` 按循环缓存 `{Exact, Max, ExitNotTaken}`。**失效**：`forgetLoop(L)`
（:1144）清 L 及子循环的行程数与表达式缓存；`forgetValue(V)`（:1155）重算以 V 为
`SCEVUnknown` 的表达式；`forgetLoopDispositions()`（:1166）。IR 变换后由 pass 显式调用
——SCEV 不监听 IR 变化。

### 2.3 执行流程

**`GetSCEV(v)` 的递归归类**（`ScalarEvolution.cpp` 的 `createSCEV`）：

```
ConstantInt → SCEVConstant；Argument/load/其他 → SCEVUnknown
add(i, j)   → getAddExpr(getSCEV(i), getSCEV(j))     # 排序 + 展开嵌套 AddRec
mul         → getMulExpr（结合律展开、吸收 0/1）
sext/zext/trunc → 对应 SCEVCastExpr（AddRec 可整体换型）
gep         → getAddRecExpr 串联：首项基址、步长 = elem_size * getSCEV(idx)
phi（单回边）→ {start,+,step}<L>：start = 前驱入口值，step = backedge 值 − phi
```

**行程数**（`computeBackedgeTakenCount`，:9135）：

```
for 每个 exiting block：
    ExitLimit EL = computeExitLimit(L, exiting_bb)      # 按 icmp 谓词求解
       howFarToZero(sub(lhs, rhs))：i == C 型；步长 ±1 时解 (n−start) mod 2^W
       howManyLessThans(lhs, rhs, IsSigned)：i < n 型；乘法逆元解出回边数
    记录 EL（可含 ExitNotTaken/SymbolicMax）
backedge = 所有出口 EL 的最小值；全部 CouldNotCompute → CouldNotCompute
```

**LLVM 23.1.8 实测**（`opt -S -passes='function(mem2reg,print<scalar-evolution>)'
-o /dev/null /tmp/optdoc/ir/loop_sum.o0.ll`；bcc `-O0` 输入无任何 nsw/nuw，F13）：

```
Printing analysis 'Scalar Evolution Analysis' for function 'sum':
Classifying expressions for: @sum
  %i.0 = phi i32 [ 0, %entry ], [ %inc, %while.body ]
  -->  {0,+,1}<nuw><nsw><%while.cond> U: [0,-2147483648) S: [0,-2147483648)		Exits: (0 smax %n)
Determining loop execution counts for: @sum
Loop %while.cond: backedge-taken count is (0 smax %n)
Loop %while.cond: constant max backedge-taken count is i32 2147483647
Loop %while.cond: symbolic max backedge-taken count is (0 smax %n)
Loop %while.cond: Trip multiple is 1
```

**标志自证**（对本文至关重要）：LLVM 对**没有 IR nsw** 的 phi 也给出 `<nuw><nsw>`
AddRec——证明来自循环结构本身（守卫 + 单调归纳），非 IR 标志；上例即为例证（SCEV 的
flag inference 一族完成该证明）。bcc 阶段 1 只复刻其中**一个可显式陈述的证明**（§3.2 (3)）。

**`LoopExitCount` vs backedge taken count**：`getExitCount(L, ExitingBlock)`（:8625）
是"**这条出口**被走到时已经历的回边数"；`getBackedgeTakenCount` = min(所有出口的
ExitCount)。到达出口时的值 = `start + step * ExitCount`（Expander 据此物化"循环后值"，
即 LLVM 的 `getExitValue`）。IndVars 用 ExitCount 改写出口使用；LoopUnroll 用
backedge count 判完全展开。

### 2.4 依赖的分析与被谁消费

- 依赖：`LoopInfo`/`LoopAnalysis`、`DominatorTreeAnalysis`、`AssumptionCache`、
  `TargetLibraryInfo`（LLVM 侧；bcc 用 `LoopAnalysis` + `DominatorTreeAnalysis`）；
  `LoopStandardAnalysisResults`（`pass-manager.md` §4.4）携带 `ScalarEvolution* se`——
  循环 pass 直接失效 `se` 的缓存（`ForgetLoop`）。
- 消费者：`indvars`、`loop-reduce`、`loop-unroll`、`loop-idiom`、`irce`、
  `loop-bound-split`、`loop-predication`、`loop-versioning-licm`；
  `iv-users` 循环分析（LSR 专用）；远期 `scev-aa`。

### 2.5 在 Pass Pipeline 中的位置

`scalar-evolution` 是分析，不出现在管线文本；消费者全部位于循环 pass 容器
`loop(...)` 内（O2 实测文本：`loop(loop-idiom,indvars,extra-simple-loop-unswitch-passes,
loop-deletion,loop-unroll-full)` 与模块优化段的 `loop(loop-rotate,…,loop-deletion,
loop-interchange)`、`loop-unroll<O2>`）。O1 与 O2 都有这段；O3 额外有
`loop-unroll<O3>`。SCEV 的构建时机 = 第一个循环 pass 取分析时（惰性）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 角色 |
|---|---|---|
| `PhiNode`（`GetNumIncoming/GetIncomingValue/GetIncomingBlock`） | `include/bcc/ir/instruction.hh:339-355` | AddRec 识别（回边值 − phi） |
| `GEPInst::GetSourceType()/GetBase()/GetIndex(i)` | `instruction.hh:177-201` | `{@a,+,4}` 类指针 AddRec（§3.2 (1) 的形态表） |
| `CmpInst::GetPredicate()/GetLHS()/GetRHS()` | `instruction.hh:231-249` | 出口条件求解输入 |
| `BranchInst::GetCondition()/GetTrueDest()/GetFalseDest()` | `instruction.hh:267-289` | 找 exiting block 的谓词 |
| `BinaryOperator::GetOpcode()`、`CastInst`（`kTrunc/kZExt/kSExt`） | `instruction.hh:203-218, 253-264` | 表达式重载与 SCEVCastExpr |
| `ConstantInt::GetValue()/GetSExtValue()` | `include/bcc/ir/value.hh:104-121` | `SCEVConstant` |
| `bcc::APInt`（`SDiv/UDiv/Shl/LShr/AShr/GetSignedMinValue` 等） | `include/bcc/support/apint.hh:26` | 求解器的模 2^W 算术（`bcc_opt → bcc_support` 新依赖，同 value-tracking.md §5） |
| `mem2reg` 后的循环形态保证（phi/add/icmp） | 范例文档 §1.3 | SCEV 的输入前提 |
| `Loop`/`LoopInfo`/`LoopAnalysis` | `loop-analysis.md`（同期撰写，本文 §4.2 列假设 API） | 循环枚举与 latch/exit 查询 |
| `PreservedAnalyses`/`FunctionAnalysisManager::GetResult<T>` | `pass-manager.md` §4.1/4.3 | 分析接入 |

**需要新增（提案，定义见 §4）**：`SCEV` 表达式族与 hash-consing 表、
`ScalarEvolution`（分析）、`SCEVNoWrapFlags`（位域，先恒 None）、`SCEVExpander`、
`print<scalar-evolution>`/`verify<scalar-evolution>`、`iv-users`（阶段 2，随 LSR）。

### 3.2 设计取舍（与 LLVM 的差异及理由）

**(1) 表达式层次按 bcc 指令集裁剪（F1–F24 的映射）：**

| LLVM SCEV | bcc 阶段 1 | 理由 |
|---|---|---|
| `SCEVConstant/Unknown` | 做 | 基础 |
| `SCEVAddExpr/MulExpr` | 做（加/乘交换排序、0/1 吸收） | `add/mul` 指令直接映射 |
| `SCEVAddRecExpr` | 做（整型 + 指针 GEP 形态） | 核心目标 |
| `SCEVTruncate/ZeroExtend/SignExtend` | 做（AddRec 整体换型） | 11 种 cast 中的 3 种整数 cast（F19：仅 `i1/i8/i16/i32/i64`） |
| `SCEVUDivExpr` | 不做 | LSR 的精确除法才需要；`sdiv/udiv` 出现在 AddRec 步长里的场景 bcc 暂无消费者 |
| `SCEVSMaxExpr/UMaxExpr` | 不做（阶段 2 随 `smax` 型出口计数补） | bcc 先支持 `ult/slt` + 常量步长的直接求解，不需要 max 归一化 |
| 指针 SCEV | 做指针 AddRec：`{@a,+,4}<L>`，仅限 **GEP 单下标 i64、基址是 SCEVUnknown/常量全局**的 bcc 形态（`codegen_expr.cc`、`codegen_expr_scalar.cc` 的 `arrayidx`/`add.ptr`） | 字段形态（`i32 0, i32 k` 常量）无循环维度，折叠进基址偏移；`i8` 字节偏移形态同数组形态处理 |

**(2) 唯一化用 `std::unordered_map`（结构键 → SCEV*）而不是 FoldingSet。**
键 = `(kind, type, operands...)` 的规范化 tuple（操作数指针已排序）；`ScalarEvolution`
对象持有表与表达式 arena（`std::deque<SCEV>` 或逐节点 unique_ptr）。语义与 LLVM
等价（表达式唯一、指针可比），实现简单。

**(3) 无 `nsw` 的规则边界与显式证明（R2/F13 的 SCEV 特化）——本文最重要的一节。**

LLVM 的很多结论挂在 AddRec 的 `NoWrapFlags` 上。bcc IR 无 `nsw/nuw`（F13），因此：

**无标志下依然成立（模 2^W 语义）的结论：**

| 结论 | 证明要点 |
|---|---|
| `GetSCEV` 的往返/等价改写（`{s,+,st}` ↔ `s + st·k` 的展开类改写） | AddRec 定义本身在模 2^W 环上成立，与溢出无关 |
| `icmp ult i, n`、步长为常数 st 的**无符号**出口计数 = `(n − s) · st⁻¹ mod 2^W`（st 奇数时可逆；st = ±1 时平凡） | 不等式在模环上的解：`ult` 直接比较位型，环绕次数可由差值的模逆元算出——LLVM `howManyLessThans` 的无符号分支不做任何 nowrap 假设 |
| `AddRec` 之间同循环相加/乘常数 | 线性性 |
| `zext/sext/trunc` 对 `{s,+,st}` 的整体换型（结果仍是"第 k 次 = op(s + k·st)"的事实陈述） | 不加标志即可构造表达式；**但**只有带标志（或证明）后才能断言其范围性质（如 `<nuw>`） |

**无标志下不成立的结论（阶段 1 禁止）**：有符号 `slt` 出口的闭式计数（`i` 溢出绕回会
**永远循环**，"出口计数 = smax 类闭式"不 sound）；由 `<nsw>` 推出的单调性/范围
（IndVars 删出口比较、IRCE 的 guard 变换依赖它）；`udiv/sdiv` 的精确 SCEV 除法；
"行程数已知 ⇒ 展开安全"之外的 LoopUnroll 阈值推理（Runtime 展开需要精确计数）。

**可自证的唯一一条（阶段 1 实现它，显式陈述）：守卫有界归纳证明
`ProveStepBoundedByGuard`。** 前提（全部可从 CFG 结构与常量检查）：

1. 循环 `L` 是 simplify form（单回边，`loop-analysis.md` 保证）；
2. `L` 的 header 条件是 `icmp slt i, n`（或 `sgt` 对称），`i` 是 header phi；
3. `i` 的初始值 `s` 是**常量 0**（推广到"已知 0 ≤ s ≤ INT_MAX − total_steps"阶段 2），
   回边值恰为 `add i, 1`（步长 +1；`-1` 对称），且该 `add` 是回边上 `i` 的唯一更新；
4. header 支配整个循环体（自然循环保证），故每次回边执行时 `i < n` 已被检验。

**证明**：归纳。设第 k 次到达 header 时 `i = s + k`（模 2^W）。回边被执行要求
`s + k < n`（有符号）。若 `n ≤ INT_MAX`，则任何执行回边的迭代满足
`i ≤ n − 1 ≤ INT_MAX − 1`，故 `i + 1 ≤ INT_MAX`：`add i, 1` 不环绕，第 k+1 次
`i = s + k + 1` 成立；若 `n > INT_MAX` 不可能有符号比较成立（`slt` 下 `n` 超过
`INT_MAX` 即为负），循环不执行回边。故整个执行中 `add` 从不环绕，退出时
`i = n` 的闭式（`s=0` 时）`ExitCount = n`、`BackedgeTakenCount = n − 1`（`n ≤ 0`
时为 0，即 `max(n−1, 0)`——见下）成立。∎

这条证明**不依赖**"C 有符号溢出是 UB"的假设——第 3/4 步已把"add 只在 `i<n` 检验之后
执行"编码进结构条件，是 IR 层的构造性论证；这正是 LLVM 无标志也能打出 `<nsw>` 的原理
（§2.3 实测印证）。`n ≤ 0`（零次循环）需要 `smax(n−1, 0)` 类归一化而阶段 1 无 `smax`：
简化为只对 `n` 已知 ≥ 1（或出口被守卫块隔离）的循环给闭式，其余 `CouldNotCompute`
（bcc 无 `select`，F14，无法物化条件闭式）。此限制记入 §3.5 E2。

**分阶段方案：**

| 阶段 | 能力 | 依赖 |
|---|---|---|
| 阶段 1（本文范围） | 表达式层次（§3.2 (1)）、`ult` 无符号计数、`slt/sgt` 经 `ProveStepBoundedByGuard` 的计数、`ForgetLoop/ForgetValue`、Expander、`print`/`verify` | `Loop`（simplify form）、`DominatorTree` |
| 阶段 2 | `smax/umax`、非常量步长、`sle/sge`、范围证明（`ScalarEvolution.h:71-97` 作用域规则下的标志推断族）、`iv-users` | 阶段 1 + 消费者需求 |
| 阶段 3 | `SCEVUDivExpr`、`ScalarEvolutionDivision`、`ScalarEvolutionPatternMatch`、`ScalarEvolutionNormalization`（LSR 落地时） | LSR 文档 |

**(4) 失效策略：保守整段失效为主，`ForgetLoop/ForgetValue` 为辅。** LLVM 的 SCEV 失效
是 pass 作者的显式义务。bcc 阶段 1 采取**双层**：函数级——任何改 IR 的 pass 只要不把
`ScalarEvolutionAnalysis` 放进保留集，缓存整体作废（`pass-manager.md` §4.3 的
`Invalidate`；代价是重算，正确性零风险）；循环级——循环 pass（LPM 内）调用
`se.ForgetLoop(L)` 精确失效并保留该分析（配合 `LoopStandardAnalysisResults::se`，
IndVars/LSR 每改一个循环调用一次）。`ForgetValue(v)`：`SCEVUnknown(v)` 被 RAUW 时由
调用方先调用；bcc 的 `Value::ReplaceAllUsesWith`（`ir-mutation-foundation.md` §4.2）
**不**回调 SCEV（保持 IR 层纯净），靠约定 + `verify<scalar-evolution>` 抓漏网。

**(5) `SCEVExpander` 的最小集。**
`ExpandCodeFor(scev, insert_point)`：`SCEVConstant` → `IRContext::GetInt`；
`AddExpr/MulExpr` → `IRBuilder::CreateBinOp`（`ir_builder.hh:73-78`，折叠开关
`fold_constants` 开启时直接得常量）；`AddRec` 在 `L` 外展开为
`base + step * trip`（乘法 + GEP 或加法）；`Unknown` → 原值。`IsSafeToExpand(scev)`：
`SCEVUnknown` 是 alloca 地址且未逃逸（复用别名分析文档的
`PointerMayBeCaptured`）时不可展开到循环外。LLVM 的指令复用（`insertHashTable`/
`reuse` 机制）、`SCEVExpanderCleaner`（回滚）不做——bcc 函数小，先求正确。

**(6) 不做的 LLVM 功能清单**：`SCEVUDivExpr` + `ScalarEvolutionDivision` 全套（无消费者，
(1)）；`SCEVSMaxExpr/UMaxExpr` 初版（阶段 2）；`ScalarEvolutionNormalization`
（`NormalizeSCEV/DenormalizeSCEV`，LSR 专用，随 LSR 文档）；`ScalarEvolutionPatternMatch`
（LSR/IndVars 模式改写时再引，纯头文件）；`LoopGuards`/`SCEVUnionPredicate` 谓词假设
系统（阶段 2+，IRCE 需要）；`IVUsers` 阶段 1 不做（LSR 专用，注册名 `iv-users` 保留，
PassRegistry.def:774）；`getSCEVAtScope` 完整版（先只支持本循环或父循环两种 scope）；
`verify<scalar-evolution>` 只做"表达式引用的 SCEVUnknown 都活着 + AddRec 的 loop 非
null 且 simplify form"，不做 LLVM 全套自检。

### 3.3 算法流程

```
ScalarEvolution::GetSCEV(v):                       # memo 于 value_exprs_
  if cached: return cached
  常量 → SCEVConstant；Argument/参数类 load → SCEVUnknown（带"不可展开"标记）
  phi（位于某 L 的 header，且唯一回边值 b，唯一前驱值 s）:
      step = GetAddExpr(GetSCEV(b) − GetSCEV(phi))
      若 step 是常量：return getAddRecExpr(GetSCEV(s), step, L)；否则 SCEVUnknown
  add/sub/mul → getAddExpr/getMulExpr（排序、吸收、展开子 AddRec）
  zext/sext/trunc → cast 表达式（AddRec 换型：{op(s),+,op(st)}<L>）
  gep T, base, idx（单下标）: step = 常量 elem_size × idx_s
      （SizeOf(T)，别名分析文档 §3.2 (3) 的打表）；非常量下标 → 整体 Unknown
  其余 → SCEVUnknown
```

```
GetBackedgeTakenCount(L):
  best = ∞
  for e in { b | b ∈ L, 有出边离开 L }:              # loop-analysis API
      ec = GetExitCount(L, e)
      if ec is CouldNotCompute: continue（记录 "some exits unknown"）
      best = min(best, ec)
  return best == ∞ ? CouldNotCompute : best

GetExitCount(L, e):
  term = e.GetTerminator()；icmp = term.GetCondition()；pred = icmp.GetPredicate()
  lhs = GetSCEV(icmp.lhs) AsAddRec(L)；rhs = GetSCEV(icmp.rhs) AsAddRec(L)
  if pred ∈ {ult, ule} 且 rhs 是 AddRec/常量、lhs 步长是奇常量 st:
      return SolveUnsigned(pred, lhs, rhs)            # (rhs0 − lhs0) · st⁻¹ mod 2^W
  if pred ∈ {slt, sgt} 且 ProveStepBoundedByGuard(L, lhs, st):
      return SolveSignedGuard(...)                    # §3.2 (3) 的闭式
  return CouldNotCompute
```

**Expander**：

```
ExpandCodeFor(scev, builder, guard_loop):
  SCEVConstant → ctx.GetInt(type, value)
  SCEVUnknown → 原 Value（alloca 逃逸时先断言 IsSafeToExpand）
  AddExpr → 逐项 CreateBinOp(kAdd)（IRBuilder 折叠开关开 → 常量对直接折叠）
  AddRec<L>（在 L 外）→ base + step × GetExitCount(L)（trip = BECount + 1）
  AddRec<L>（在 L 内）→ 物化 start 到 preheader，step 加到 latch
```

### 3.4 关键伪代码

```cpp
// include/bcc/opt/analysis/scalar_evolution.hh（新增）
#pragma once
#include "bcc/opt/analysis/loop_info.h"     // loop-analysis.md（API 名见 §4.2 注）
#include "bcc/support/apint.hh"

namespace bcc::opt {

enum class SCEVKind : uint8_t {
  kConstant, kUnknown, kTrunc, kZExt, kSExt,
  kAdd, kMul, kAddRec, kCouldNotCompute,
};

/// 表达式节点：不可变、被 hash-consing 唯一化（llvm::SCEV,
/// llvm/include/llvm/Analysis/ScalarEvolution.h:249 的等价物）。
class SCEV {
 public:
  SCEVKind GetKind() const { return kind_; }
  const ir::Type* GetType() const { return type_; }
  bool IsCouldNotCompute() const { return kind_ == SCEVKind::kCouldNotCompute; }
 protected:
  SCEV(SCEVKind k, const ir::Type* t) : kind_(k), type_(t) {}
  SCEVKind kind_;
  const ir::Type* type_;
};

class SCEVConstant final : public SCEV { /* const bcc::APInt& GetAPInt() */ };
class SCEVUnknown final : public SCEV { /* const ir::Value* GetValue() */ };
class SCEVCastExpr /* trunc/zext/sext */ { /* SCEV& GetOperand() */ };
class SCEVAddExpr final : public SCEV { /* 操作数数组（已排序） */ };
class SCEVMulExpr final : public SCEV { /* 同上 */ };
class SCEVAddRecExpr final : public SCEV {
 public:
  const SCEV& GetStart() const;
  const SCEV& GetStepRecurrence() const;
  const Loop* GetLoop() const;
  bool IsAffine() const;                      // step 是常量
  /// 阶段 1 恒返回 0（llvm::NoWrapFlags；nsw 落地后接入，见 ir-extensions-roadmap.md）。
  unsigned GetNoWrapFlags() const { return 0; }
};

/// 分析对象（llvm::ScalarEvolution 的 bcc 子集）。
class ScalarEvolution {
 public:
  const SCEV& GetSCEV(const ir::Value* v);
  const SCEV& GetBackedgeTakenCount(const Loop& l);      // 可能是 kCouldNotCompute
  const SCEV& GetExitCount(const Loop& l, const ir::BasicBlock* exiting_bb);
  enum class LoopDisposition { kLoopInvariant, kComputable, kLoopVariant };
  LoopDisposition GetLoopDisposition(const SCEV& s, const Loop& l);
  bool IsLoopInvariant(const SCEV& s, const Loop& l);
  const SCEV& GetAddExpr(std::vector<const SCEV*> ops);  // 排序 + 唯一化
  const SCEV& GetMulExpr(std::vector<const SCEV*> ops);
  const SCEV& GetAddRecExpr(const SCEV& start, const SCEV& step, const Loop* l);
  void ForgetLoop(const Loop* l);          // llvm::ScalarEvolution::forgetLoop
  void ForgetValue(const ir::Value* v);    // llvm::ScalarEvolution::forgetValue
  void Print(std::ostream& os, const ir::Function& f) const;   // §8
  bool Verify() const;
 private:
  bool ProveStepBoundedByGuard(const Loop& l, const SCEVAddRecExpr& iv, int64_t step);
  const SCEV& SolveUnsigned(ir::CmpPredicate pred, const SCEV& lhs,
                            const SCEV& rhs, unsigned bits);
  // 唯一化表（键 = (kind, type, 已排序操作数/loop)；表达式 arena）：
  std::unordered_map<SCEVKey, std::unique_ptr<SCEV>> unique_scevs_;
  std::unordered_map<const ir::Value*, const SCEV*> value_exprs_;
  std::unordered_map<const Loop*, BackedgeTakenInfo> be_counts_;
};

/// 表达式物化（llvm::SCEVExpander，llvm/include/llvm/Transforms/Utils/
/// ScalarEvolutionExpander.h:64,321 的子集）。
class SCEVExpander {
 public:
  SCEVExpander(ScalarEvolution& se, ir::IRContext& ctx);
  void SetInsertPoint(ir::BasicBlock* bb, size_t index);   // ir-mutation §4.6
  const ir::Value* ExpandCodeFor(const SCEV& s, const ir::Type* dst_ty);
  bool IsSafeToExpand(const SCEV& s) const;                // 逃逸 alloca 拒绝
};
// struct ScalarEvolutionAnalysis { using Result = ScalarEvolution;
//   static constexpr std::string_view kName = "scalar-evolution";
//   Result Run(ir::Function&, FunctionAnalysisManager&); }  // 文本名 "scalar-evolution"
}  // namespace bcc::opt
```

```cpp
// 消费示例：LoopUnroll 的行程数闸门
PreservedAnalyses LoopUnrollPass::Run(Loop& l, LoopAnalysisManager& lam,
                                      LoopStandardAnalysisResults& lar,
                                      LPMUpdater& updater) {
  const SCEV& be = lar.se->GetBackedgeTakenCount(l);
  if (be.IsCouldNotCompute()) {                  // §8 的 Analysis remark
    EmitRemark(*lar.f, RemarkKind::kAnalysis, "loop-unroll", "CouldNotComputeTrip",
               "trip count not computable");
    return PreservedAnalyses::All();
  }
  …                                              // 展开决策（该 pass 文档）
}
```

### 3.5 技术难点、边界条件与潜在风险

| # | 难点/边界 | 处理 |
|---|---|---|
| E1 | **R2（无 nsw）**：LLVM 的标志推断族只能复刻一条（§3.2 (3)）；其余有符号结论必须 `CouldNotCompute` | 前提逐条断言；`GetNoWrapFlags()` 恒 0 有测试锁定；穷举/差分（§7） |
| E2 | `slt` + `n ≤ 0`（零次循环）需要 `smax` 归一化而阶段 1 无 `smax`：守卫证明只覆盖"`s=0 且 n ≥ 1` 可静态判定"或循环被守卫块隔离的情形，否则 `CouldNotCompute` | 精度损失可接受（LLVM 输出 `(0 smax %n)` 正是 smax 场景）；§3.2 (3) 已注明 |
| E3 | 多出口循环（`break`）：backedge count = min(出口计数)；任一出口不可算且其余兜底不足 → `CouldNotCompute`（§2.3 的 `scev_nocompute.c` 实测 `<multiple exits>`） | `GetExitCount` 按出口独立缓存，IRCE 类消费者可用单出口计数 |
| E4 | 不可达块（R4，F11）：`sw.body`/匿名块不在任何 `Loop` 里，SCEV 不访问 | 与 loop-analysis 约定 |
| E5 | 失效遗漏（pass 改 IR 后用旧表达式）：双层失效（§3.2 (4)）+ `verify<scalar-evolution>`（引用死 Value ⇒ fail）+ 消费者测试开 `-verify-each` | 流程约束 |
| E6 | 指针 AddRec 的对齐/范围（LLVM `{@a,+,4}<nuw>` 的 nuw 供 LSR 分层）：阶段 1 无标志 ⇒ 推迟；GEP `inbounds` 打印（`src/ir/ir_printer.cc:192`）**不**构成 nuw 证据（bcc 下标可来自任意整数运算） | 保守 |
| E7 | `sext i32 %i to i64`（§2.3 实测 `{0,+,1}<nuw><nsw>`）依赖标志推理；阶段 1 换型返回"无标志版本"，`arr_sum` 的出口计数取自 **i32 层**的 `slt`（`%i.03 < %n`），先在原宽度求解再换型 | 设计内 |
| E8 | volatile（R1）：SCEV 不涉内存，无直接影响；LICM 提升 store 的闸门由 LICM 文档负责 | 分界 |
| E9 | FP（R3）：`fadd` 归纳变量不做 AddRec | 不做 |
| E10 | 编译时间：`ForgetLoop` 全量清缓存导致重复构建——`be_counts_`/`value_exprs_` 按 loop/value 细粒度删除（LLVM 同构） | 实现 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

见 §3.4 头文件骨架：`include/bcc/opt/analysis/scalar_evolution.hh`
（`SCEVKind`、`SCEV` 及子类、`ScalarEvolution`、`SCEVExpander`、
`ScalarEvolutionAnalysis`）。实现文件 `src/opt/analysis/scalar_evolution.cc`。
依赖 `bcc_opt → bcc_support`（`APInt`，与 value-tracking.md 相同的新增 CMake 行，
两文档合并为一次改动）。

### 4.2 假定的 `loop-analysis.md` API（供主代理对齐）

本文假设 `loop-analysis.md` 定义以下名字（若其最终定名不同，以它为准并同步改
`scalar_evolution.hh` 的 include 与调用点）：

```cpp
namespace bcc::opt {
class Loop {                       // 一个自然循环
  ir::BasicBlock* GetHeader() const;
  std::vector<ir::BasicBlock*> GetLatches() const;        // 回边源
  std::vector<ir::BasicBlock*> GetExitingBlocks() const;  // 有出边的块
  std::vector<ir::BasicBlock*> GetExitBlocks() const;     // 循环外的目标块
  const std::vector<ir::BasicBlock*>& GetBlocks() const;
  Loop* GetParentLoop() const;
  const std::vector<Loop*>& GetSubLoops() const;
  bool IsSimplifyForm() const;                              // 预闭环 + 单回边
};
class LoopInfo { Loop* GetLoopFor(const ir::BasicBlock* bb) const; /* begin/end 循环树 */ };
struct LoopAnalysis { /* 函数分析，文本名 "loop-info"；Result = LoopInfo */ };
}  // namespace bcc::opt
```

（`LoopStandardAnalysisResults { f, dt, li, se }` 采用 `pass-manager.md` §4.4 的既有
定义；`se` 字段为 `ScalarEvolution*`。）

### 4.3 分析与观测 pass 定义

```cpp
// 打印 pass（文本名 "print<scalar-evolution>"；输出格式见 §8）
struct ScalarEvolutionPrinterPass {
  static constexpr std::string_view kName = "print<scalar-evolution>";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam) {
    fam.GetResult<ScalarEvolutionAnalysis>(f).Print(std::cerr, f);
    return PreservedAnalyses::All();            // 纯观测
  }
};
// verify pass（"verify<scalar-evolution>"）：IsRequired() == true（校验不可禁用）
```

`ScalarEvolutionAnalysis::Result` 是有状态分析：`Invalidate` 未保留自身且未保留
`CFGAnalyses` ⇒ 清空全部缓存（§3.2 (4) 双层失效的函数级兜底）；循环级细粒度失效经
`LoopStandardAnalysisResults::se` 直接调 `ForgetLoop`。注册（`src/opt/pass_registry.cc`）：

```cpp
registry.RegisterFunctionAnalysis("scalar-evolution", MakeAnalysis<ScalarEvolutionAnalysis>());
registry.RegisterFunctionPass("print<scalar-evolution>", MakePrintPass<ScalarEvolutionPrinterPass>());
registry.RegisterFunctionPass("verify<scalar-evolution>", MakePrintPass<ScalarEvolutionVerifierPass>());
```

### 4.4 所有权、生命周期、模块依赖与调用关系

- `SCEV` 节点由 `ScalarEvolution` 的唯一化表拥有（析构即全部释放）；`SCEVUnknown`
  只持 `const ir::Value*` 裸指针——`ForgetValue`/`Invalidate` 必须先于 IR 删除
  （SCEV 引用不是 use，`ir-mutation-foundation.md` 的删除断言抓不到，靠 `verify` 兜底）。
- `SCEVExpander` 是栈对象，产出指令所有权立即移交 `BasicBlock`。
- 库依赖：`bcc_opt` → `bcc_ir` + `bcc_support`；编译期依赖 `loop_info.hh`（`bcc_opt` 内部）。
- 调用关系：`循环 pass → LoopStandardAnalysisResults::se → GetSCEV/GetBackedgeTakenCount`
  →（SolveUnsigned/ProveStepBoundedByGuard）→ `SCEVExpander` → `IRBuilder`。

### 4.5 关键 API 使用示例

```cpp
// IndVarSimplify 类：把 icmp 的 RHS 换成 trip 展开值（BE + 1），为删除出口比较做准备
if (const auto* c = se.GetBackedgeTakenCount(l).As<SCEVConstant>()) {
  SCEVExpander exp(se, ctx);
  exp.SetInsertPoint(preheader, preheader->Size());
  const ir::Value* trip = exp.ExpandCodeFor(
      se.GetAddExpr({&se.GetConstant(c->GetAPInt() + 1)}), ctx.GetInt32Type());
  icmp->SetOperand(1, trip);   // ir-mutation §4.2（SetOperand 经 Use 链）
  se.ForgetLoop(&l);           // §3.2 (4)：改 IR 后立即失效
}
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/analysis/scalar_evolution.hh`、`src/opt/analysis/scalar_evolution.cc` | 新增 | §4.1 全部类；唯一化表、`GetSCEV`、行程数求解、守卫证明、失效、`STATISTIC` | API + 实现 |
| `include/bcc/opt/utils/scalar_evolution_expander.hh`、`src/opt/utils/scalar_evolution_expander.cc` | 新增 | `SCEVExpander`（放 utils，与 LLVM 目录同义） | 物化 |
| `src/opt/pass_registry.cc` | 修改：`scalar-evolution` 分析 + `print<scalar-evolution>` + `verify<scalar-evolution>` 三行 | 注册 | 管线可选 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入 `.cc`（`bcc_support` 依赖行与 value-tracking.md 合并一次） | 构建 | — |
| `tests/unittest/opt/scalar_evolution_test.cc`、`scalar_evolution_exhaustive_test.cc`；`tests/regression/opt/scalar-evolution/*.c|.check` | 新增 | §7 | 验证/回归 |

**不修改**：`src/ir/*`、`src/codegen/*`、`loop-analysis.md` 的文件（只消费其 API）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 表达式归类 + 行程数（本层实测输出见 §2.3/§8）
opt -S -passes='function(mem2reg,loop(loop-rotate),print<scalar-evolution>)' -disable-output a.ll
# 旧语法（legacy PM，历史对照）：opt -analyze -scalar-evolution a.ll
# 校验：opt -passes='function(verify<scalar-evolution>)' -disable-output a.ll
# 行程数单独观察（Delinearization 之外的常用入口是 print 输出的两段）
```

### 6.2 与优化级别的关系

分析不属级别。消费者分布在 O1/O2 的 `loop(loop-idiom,indvars,loop-deletion,
loop-unroll<…>)` 段与 O3 的 `loop-unroll<O3>`（实测管线文本）；bcc 的 SCEV 在
`default<O1>` 即被 `indvars`/`loop-unroll` 触发。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印表达式与行程数 | `bcc-cc1 -emit-ir -passes='function(mem2reg,loop(loop-rotate),print<scalar-evolution>)' x.c` |
| 校验一致性 | `bcc-cc1 -emit-ir -passes='function(mem2reg,verify<scalar-evolution>)' x.c` |
| 观察消费者命中 | `bcc-cc1 -emit-ir -O2 -pass-remarks-analysis='loop-unroll' x.c`（`CouldNotComputeTrip` 原因） |
| 统计 | `bcc-cc1 -emit-ir -O2 -stats x.c` 中 `scalar-evolution-Num…` |

无 `-Xopt` 调节项；`print<scalar-evolution>` 是观测 pass，不进默认管线；分析仅随
循环 pass 级别生效。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 预期（对照 §2.3 实测） |
|---|---|---|---|
| S1 | `while (i<n) { s+=i; i++; }`（`loop_sum` 形态） | 正常 | `%i.0 → {0,+,1}<%while.cond>`；BE = 守卫闭式；`%s.0 → {0,+,0,+,1}`（二阶）或保守 Unknown——阶段 1 允许二阶不建（差分时排除该项） |
| S2 | `for (i=0;i<n;i++) a[i]`（`arr_sum` 形态） | 正常 | `%i → {0,+,1}`；`%arrayidx → {@a,+,4}`；BE = `n−1` 类闭式 |
| S3/S4 | 无符号 `while (i ult n)` / 起点 `i=5 > n=3` | 正常/边界 | BE = `(n−start) mod 2^W`（环绕计数），与直译解释器一致 |
| S5 | `while (i<n) { if (a[i]==x) break; i++; }` | 不触发 | 双出口：条件出口 `CouldNotCompute`，`i<n` 出口有计数；整体 BE 按可算出口取 min（§2.3 `***COULDNOTCOMPUTE***` 实测） |
| S6/S7 | 非常量步长（`i+=c`）/ 体内二次更新 `i` | 边界/不触发 | AddRec `{0,+,c}` 可建但计数 CouldNotCompute / phi 不成 AddRec → Unknown |
| S8/S9 | FP 归纳（R3）/ 不可达块内循环样指令（R4） | 不触发/边界 | Unknown / 不影响结果，Verifier 过 |
| S10/S11 | 改 IR 后 `ForgetLoop` / 不调用 Forget（错误场景） | 正常/错误 | 缓存重建、verify 过 / `verify<scalar-evolution>` 检出（引用死 Value） |
| S12 | volatile store 在循环内（R1） | 错误场景 | SCEV 结果与无 volatile 时相同（不涉内存）；LICM 闸门由其文档测 |
| S13 | `sext i32 %i to i64` 后做 `arr_sum` 类访问 | 边界 | E7 策略：出口计数取自 i32 层；`print` 显示换型表达式 |
| S14 | 溢出敏感：`i=2^63−2; i+=1; i<n`（i64 无符号） | 边界 | 无符号计数按模 2^W，与解释器一致 |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/scalar_evolution_test.cc（节选）
TEST_F(OptTest, SCEVAffineIVAndBackedgeCount) {
  Lower("int sum(int n) { int s = 0; int i = 0;"
        "  while (i < n) { s += i; i++; } return s; }");
  Run("function(mem2reg)");
  const auto& se = RunAnalysis<ScalarEvolutionAnalysis>(*module().GetFunction("sum"));
  const Loop* l = FindLoopByHeader(module(), "while.cond");
  const auto* rec = se.GetSCEV(FindInstByName(module(), "i")).As<SCEVAddRecExpr>();
  ASSERT_NE(rec, nullptr);
  EXPECT_TRUE(rec->IsAffine());                                 // {0,+,1}
  EXPECT_EQ(rec->GetLoop(), l);
  const SCEV& be = se.GetBackedgeTakenCount(*l);                // §2.3：guard 闭式
  EXPECT_FALSE(be.IsCouldNotCompute());
}
```

```cpp
// tests/unittest/opt/scalar_evolution_exhaustive_test.cc
// “直接解释执行计数”对照：对 i8 循环穷举 start/n ∈ [0,256)，比较解析计数与模拟执行。
TEST(SCEVExhaustive, UnsignedExitCountMatchesExecution) {
  for (unsigned start = 0; start < 256; ++start)
    for (unsigned n = 0; n < 256; ++n) {
      unsigned parsed = SolveUnsignedTest(kULT, start, 1, n);      // 被测求解器
      unsigned run = 0;
      for (unsigned i = start; i != n; i = (i + 1) & 0xFF) ++run;  // 模拟（有界）
      EXPECT_EQ(parsed, run);      // soundness：解析 = 直接解释执行计数
    }
}
```

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier + `-verify-each` | SCEV 不改 IR；Expander 由消费者管线测试覆盖；`verify<scalar-evolution>` 检查表达式引用活性 |
| 穷举对照（`testing-and-verification.md` §3.4 防线 3 变体） | i8/i16 小空间：对每个循环形状，**直接解释执行**数出回边次数，与 `GetBackedgeTakenCount` 的常量结果比对（S14 的溢出矩阵全枚举；非常量 n 用参数扫描） |
| LLVM 交叉对照 | §7.1 的 S1/S2/S5 输入跑真实 `opt -passes='print<scalar-evolution>'`，比较：AddRec 是否识别、行程数段是否 `CouldNotCompute`（bcc 阶段 1 允许更保守；差异逐条列入已知差异清单） |
| 差分执行 | 消费者 pass 文档负责（IndVars/Unroll 落地后跑 `tests/differential`） |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/scalar_evolution_test.cc             # S1–S10
tests/unittest/opt/scalar_evolution_exhaustive_test.cc  # 无符号计数穷举（§7.2）
tests/regression/opt/scalar-evolution/affine-iv.c|.check      # print 输出断言
tests/regression/opt/scalar-evolution/nocompute.c|.check      # CouldNotCompute 段
tests/regression/opt/scalar-evolution/gep-addrec.c|.check     # {@a,+,4}
```

经 `gtest_discover_tests` 进 ctest；穷举空间 65536 × 少量步长 < 1s，常驻 CI。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/analysis/scalar_evolution.cc`）：

| 统计量 | 含义 |
|---|---|
| `scalar-evolution-NumExpressions` / `NumAddRec` / `NumUnknown` | 表达式分布 |
| `scalar-evolution-NumBackedgeComputed` / `NumCouldNotCompute` | 行程数命中/失败 |
| `scalar-evolution-NumForgetLoop` / `NumForgetValue` | 失效次数（过度失效诊断） |
| `scalar-evolution-NumGuardProofs` | `ProveStepBoundedByGuard` 命中数（阶段 1 核心指标） |

**分析结果打印**（`print<scalar-evolution>`，格式对齐 LLVM 两段式；LLVM 23.1.8 实测
`loop_sum` 全文见 §2.3，bcc 目标形态允许的差异：无 `<nuw><nsw>` 标记、无 `smax` 闭式时
给守卫形式或 `CouldNotCompute`，`U:/S:` 范围段阶段 1 不输出）：

```sh
$ bcc-cc1 -emit-ir -passes='function(mem2reg,print<scalar-evolution>)' samples/loop_sum.c 2>&1 >/dev/null
Classifying expressions for: @sum
  %i = phi i32 [ 0, %entry ], [ %inc, %while.body ]
  -->  {0,+,1}<%while.cond>		Exits: n
Determining loop execution counts for: @sum
Loop %while.cond: backedge-taken count is (n + -1)
Loop %while.cond: constant max backedge-taken count is unknown
```

`arr_sum` 类 GEP AddRec 的目标输出 `{@a,+,4}<%for.body>`；双出口样例
（`scev_nocompute.c`，LLVM 实测）输出 `Loop %while.body: <multiple exits> Unpredictable
backedge-taken count. exit count for while.body: ***COULDNOTCOMPUTE***` 段。
`verify<scalar-evolution>` 失败输出首个违规（"SCEV for %add references dead value %t"）。
消费者为什么没优化：`-pass-remarks-analysis=loop-unroll` 等（§6.3）；看哪个 pass 改了
循环：`-print-changed=diff`（`observability.md` §6）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| S-A1 表达式层 + 唯一化表 | `loop-analysis.md`（`Loop`/`LoopInfo`） | `scalar_evolution.hh/.cc` 的 `GetSCEV`/`GetAddExpr/Mul/AddRec` | S1/S2 的 AddRec 识别；`print<scalar-evolution>` 两段式可用 |
| S-A2 无符号出口求解 + 守卫证明 | S-A1, `bcc_support::APInt` | `SolveUnsigned`、`ProveStepBoundedByGuard` | S3/S4/S14；穷举与解释执行 100% 一致；S1/S2 的 BE 闭式 |
| S-A3 `GetExitCount`/多出口/失效 | S-A2 | `GetExitCount`、`ForgetLoop/ForgetValue`、双层 `Invalidate` | S5/S10/S11 |
| S-A4 `SCEVExpander` | S-A1, `ir-mutation-foundation.md`、逃逸判定（别名分析文档 §3.3） | `scalar_evolution_expander.*` | 常量/AddRec 物化往返；`IsSafeToExpand` 拒逃逸 alloca |
| S-A5 verify pass + 注册 + CMake | S-A3 | `verify<scalar-evolution>`、注册行、CMake（含 `bcc_support` 依赖） | S11 检出；端到端命令可用 |
| S-A6 消费者接入（IndVars/Unroll/…） | S-A4, 各消费者文档 | — | 消费者验收（各文档） |

**完成定义**：

1. §7.1 的 S1–S14 全部通过（S5/S6 的 `CouldNotCompute` 是通过条件而非失败）；
   穷举对照 100% 一致。
2. `print<scalar-evolution>`、`verify<scalar-evolution>` 输出格式与 §8 固定并被
   回归测试锁定。
3. 无标志约束可审计：代码中不存在依赖 `nsw` 的推理分支；`GetNoWrapFlags()` 恒 0
   有测试锁定（`ir-extensions-roadmap.md` 落地后按 §3.2 (3) 阶段 2 解锁）。
4. 与 LLVM 的已知差异清单（无标志、无 smax、无二阶/非常量步长闭式）写入本文档
   并在 LLVM 交叉对照测试中显式豁免。

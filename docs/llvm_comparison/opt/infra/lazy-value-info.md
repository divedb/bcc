# 惰性值信息与谓词信息（LazyValueInfo & PredicateInfo）

> 在一个程序点上回答"这个值是否恒为某常量 / 是否落在某个区间内 / 与某常量的比较结果是否已知"，
> 并把 `icmp` 分支条件蕴含的信息沿 CFG 边组织成可查询的谓词表。它是 JumpThreading 与
> CorrelatedValuePropagation 的共同底座（LLVM 中 IRCE、ConstraintElimination 也消费它）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施与分析（非优化策略），类别 A（`docs/llvm_comparison/README.md` 分类 A，`docs/llvm_comparison/opt/infra/`） |
> | LLVM 参照 | `llvm/include/llvm/Analysis/LazyValueInfo.h`、`llvm/lib/Analysis/LazyValueInfo.cpp`、`llvm/include/llvm/Transforms/Utils/PredicateInfo.h`、`llvm/lib/Transforms/Utils/PredicateInfo.cpp`、`llvm/include/llvm/Analysis/ValueLattice.h`、`llvm/include/llvm/Analysis/ConstraintSystem.h`、`llvm/lib/Analysis/ConstraintSystem.cpp` |
> | 依赖 | `ir-mutation-foundation.md`、`cfg-and-dominator-analysis.md`（DominatorTree）、`pass-manager.md`（AnalysisManager） |
> | 被依赖 | `docs/llvm_comparison/opt/cfg/jump-threading.md`、`docs/llvm_comparison/opt/cfg/correlated-value-propagation-cvp.md`、`docs/llvm_comparison/opt/simplify/instruction-combining-instcombine.md`（部分化简）、`docs/llvm_comparison/opt/loop/induction-variable-simplification-indvars.md`（值域断言，远期） |
> | 优先级 | P3 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题

给定整数型 SSA 值 `V` 与程序点 `P`（一条指令或一条 CFG 边 `(FromBB, ToBB)`），LVI 回答三类查询：

| 查询 | LLVM API | 结果 |
|---|---|---|
| `V` 在 `P` 是否恒为常量 | `getConstant`（`LazyValueInfo.h:89`）、`getConstantOnEdge`（:104） | `Constant*` 或 null |
| `V` 在 `P` 的值域 | `getConstantRange`（:94）、`getConstantRangeOnEdge`（:111） | `ConstantRange`（环上区间） |
| `V ∘ C`（比较）在 `P` 是否已知真假 | `getPredicateAt`（:74）、`getPredicateOnEdge`（:65） | true/false 或未知 |

信息来源是**控制流本身**：若到达 `P` 的所有路径上都经过 `x > 5` 为真的分支，那么在 `P`
处 `x ∈ [6, +∞)`。这一事实不需要别名分析、不需要访存信息，只需要支配关系——对 bcc 尤其
合适：bcc `-O0` 形态下变量都在 alloca 里，任何基于 SSA 值的分析（SCCP、InstCombine 的
条件化简）都必须先经过 mem2reg 才有值可追，而"沿支配链收集分支条件"不依赖 SSA 形态。

### 1.2 谁消费它

| 消费者 | 用途 | 对应文档 |
|---|---|---|
| CorrelatedValuePropagation（`cvp`） | 把分支条件传播到分支内部的 `icmp`/`br`/除法/移位，消掉恒真恒假比较 | `docs/llvm_comparison/opt/cfg/correlated-value-propagation-cvp.md` |
| JumpThreading | 沿"贯通边"复制线程块：`if (x > 5) { if (x > 2) … }` 中第二个比较恒真 → 直接跳到 then | `docs/llvm_comparison/opt/cfg/jump-threading.md` |
| InstCombine / InstSimplify | `getConstantRange` 驱动的部分化简（已知非负 → 无符号比较化简） | `docs/llvm_comparison/opt/simplify/instruction-combining-instcombine.md` |
| IRCE / ConstraintElimination（LLVM 有、bcc 远期） | 区间检查消除、线性约束求解 | 不在本期范围 |

### 1.3 核心原理与复杂度

- **值格（lattice）**：每个 `(值, 块入口)` 对的状态是五层格 `undefined ⊑ constant ⊑
  constant-range ⊑ notconstant ⊑ overdefined`（`llvm/include/llvm/Analysis/ValueLattice.h`）。
- **求解**：LLVM 的 `LazyValueInfoImpl` 用工作表对"块边界值"做不动点迭代
  （`LazyValueInfo.cpp:527` 的 `solve()`）；查询时若缓存未命中则沿前驱回溯求解。
- **谓词信息（PredicateInfo）**：把"分支上值为真的比较"显式登记为 `(值, 谓词, 边)` 三元组；
  LLVM 通过给使用点改名（no-op bitcast，即 `ssa.copy`）让每个使用点都能查到"它看到的值处于
  哪条边"（`PredicateInfo.cpp:538`）。bcc 不改名，用"支配性"判定谓词是否可用（§3.2）。
- 复杂度：不动点求解为 `O(迭代次数 × 指令数)`；bcc 的最小版本只做支配链收集，一次
  DominatorTree 查询为 `O(支配链长度)`，无需全局不动点（§3.3 的取舍）。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 接口与注册（`llvm/include/llvm/Analysis/LazyValueInfo.h`）

- `LazyValueInfo` 是 `LazyValueAnalysis`（`FUNCTION_ANALYSIS("lazy-value-info", …)`，
  `llvm/lib/Passes/PassRegistry.def:380`）的结果；打印 pass
  `FUNCTION_PASS("print<lazy-value-info>", LazyValueInfoPrinterPass(errs()))`（:531）。
- 查询接口一览（行号为 23.x 头文件实测）：`getConstant`(:89)、`getConstantRange`(:94)、
  `getConstantRangeAtUse`(:99)、`getConstantOnEdge`(:104)、`getConstantRangeOnEdge`(:111)、
  `getPredicateOnEdge`(:65)、`getPredicateAt`(:74)。
- **增量更新接口**：JumpThreading 改了 CFG 之后调用 `threadEdge`(:117) 通知缓存
  "从 PredBB 到 OldSucc 的边改成了 PredBB → NewSucc"；`forgetValue`(:121)、
  `eraseBlock`(:124)、`clear`(:127) 处理其余失效。新 PM 下由
  `LazyValueInfo::invalidate`(:138) 按 `PreservedAnalyses` 失效。

### 2.2 求解器（`llvm/lib/Analysis/LazyValueInfo.cpp`，2320 行）

- 缓存粒度是**块边界**：`(Value, BasicBlock)` → `ValueLatticeElement`（块入口处的值格）。
- 求解状态机 `ValueCacheEntry`/`VisitStack`（:381 起）：`pushBlockValue`(:391) 把
  `(Val, BB)` 压入工作表；`solveBlockValue`(:417) 按操作码分派
  （`solveBlockValuePHINode`、`solveBlockValueSelect`、`solveBlockValueBinaryOp`、
  `solveBlockValueCast`、`solveBlockValueIntrinsic`…，:422-443）。
- 整数算术用 **`ConstantRange` 的区间运算**（`llvm/include/llvm/IR/ConstantRange.h`）求解：
  `add/sub/mul/udiv/sdiv/shl` 等在环上区间上传播。`PerPredRanges` 选项（:63）控制是否按
  谓词细分区间。
- **谓词交集**：`intersectAssumeOrGuardBlockValueConstantRange`(:445) 把 `llvm.assume`
  与 `llvm.experimental.guard` 携带的事实并入查询结果（依赖 `AssumptionCache`，
  `llvm/include/llvm/Analysis/AssumptionCache.h`，以及
  `llvm/include/llvm/Analysis/AssumeBundleQueries.h`）。
- `solve()`（:527）迭代到不动点。入口值默认 `overdefined`，只有能被证明的才收窄——
  **惰性**体现在：查询驱动的按需求解 + 失败即记 `overdefined` 不再重试。

### 2.3 PredicateInfo（`llvm/include/llvm/Transforms/Utils/PredicateInfo.h`、`llvm/lib/Transforms/Utils/PredicateInfo.cpp`）

注意路径：23.x 中 PredicateInfo 位于 `llvm/lib/Transforms/Utils/` 与
`llvm/include/llvm/Transforms/Utils/`（不在 `Analysis/` 下），注册为
`FUNCTION_PASS("print<predicate-info>", PredicateInfoPrinterPass(errs()))`
（`PassRegistry.def:517`）。

- **三元组**：`PredicateBase { Type, OriginalOp, RenamedOp, Condition }`（`PredicateInfo.h:87`），
  三个子类：`PredicateAssume`(:120)（`llvm.assume`）、`PredicateBranch`(:177)
  （`From`/`To` 两块 + `TrueEdge` + 比较谓词）、`PredicateSwitch`(:191)（case 值等式约束）。
- **构建**：`PredicateInfoBuilder::buildPredicateInfo()`（`PredicateInfo.cpp:485`）遍历全部
  条件 `br` 与 `switch`，为"条件中出现的操作数"在每条被采纳的边上都建一条
  `PredicateBranch`(:452) / `PredicateSwitch`(:477)。
- **重命名（ssa.copy）**：为了让"使用点"知道自己在哪条边上，LLVM 给被改名的操作数在使用处
  插入**no-op bitcast**（:538，注释原文 "Use a no-op bitcast to represent ssa copy"），
  `PredicateMap`（`PredicateInfo.h` 中 `PredicateInfo::getPredicateInfoFor`）从 copy 结果
  查回谓词。23.x 的比较结构是 `PredicateConstraint { Predicate, OtherOp }`
  （`PredicateInfo.h:96`）。
- 实测 `opt -passes='function(print<predicate-info>)'` 对 `if (x > 5)` 的输出片段
  （`/tmp/optdoc/ir/lvi.o0.ll`，23.1.8）：

```
PredicateInfo for function: f
  %cmp = icmp sgt i32 %x, 5
; branch predicate info { TrueEdge: 1 Comparison:  %cmp = icmp sgt i32 %x, 5 Edge: [label %entry,label %if.then], RenamedOp: %x }
  %x.0 = bitcast i32 %x to i32
```

### 2.4 ConstraintSystem（`llvm/include/llvm/Analysis/ConstraintSystem.h`、`llvm/lib/Analysis/ConstraintSystem.cpp`）

线性约束系统（`x - y ≥ C` 一类的整系数线性不等式），接口 `mayHaveSolution()`、
`isConditionImplied`（`ConstraintSystem.cpp:224`）、`eliminateUsingFM`(:22)。它服务于
`constraint-elimination` pass（`PassRegistry.def:435`），是 LVI 之外的另一套"分支条件蕴含"
实现（把支配链上的比较编码成线性系统后用 Fourier–Motzkin/单纯形式消元）。**bcc 本期不实现**：
实现成本高、消费 pass（`docs/llvm_comparison/opt/cfg/…`）未落地；该路径留给
`docs/llvm_comparison/opt/simplify/…` 与未来的 constraint-elimination 文档（P3 之后）。

### 2.5 在 Pass Pipeline 中的位置

`lazy-value-info` 是函数分析，本身不出现在默认管线文本里；它的消费者出现在
`buildFunctionSimplificationPipeline`（O2/O3）：`… jump-threading correlated-propagation …`
（`PassRegistry.def:475`/`:437`；管线实测见 `docs/llvm_comparison/README.md` 附录 A）。O1 的函数化简管线
不含这两个 pass，O0 全无。`print<lazy-value-info>` 与 `print<predicate-info>` 只用于调试。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已核实）：

| 现有 | 位置 | 角色 |
|---|---|---|
| `CmpInst`（`icmp` 10 谓词 + `fcmp` 6 谓词） | `include/bcc/ir/instruction.hh:231-249` | 谓词事实的载体 |
| `BranchInst::GetCondition/GetTrueDest/GetFalseDest` | `instruction.hh:275-282` | 边条件的来源 |
| `SwitchInst::GetCaseValue/GetCaseDest/GetNumCases` | `instruction.hh:301-305` | case 等式约束 |
| `ConstantInt::GetValue/GetSExtValue`、`IRContext::GetInt*` | `include/bcc/ir/value.hh:104-121`、`ir_context.hh:64-68` | 区间端点与常量 |
| `IntegerType::GetBits` | `include/bcc/ir/type.hh:65` | 环宽 `2^n` |
| `IRPrinter` 输出为合法 LLVM IR | `include/bcc/ir/ir_printer.hh:11-14` | 观测与差分 |

**需新增（全部为提案）**：

| 需要 | 由谁提供 |
|---|---|
| `DominatorTree`（支配链查询 `Dominates(a, b)`） | `cfg-and-dominator-analysis.md`（提案） |
| `AnalysisManager` 缓存与 `Invalidate` 语义 | `pass-manager.md`（提案） |
| 前驱/后继枚举（`cfg.hh`） | `ir-mutation-foundation.md` §4.5（提案） |
| `LazyValueInfo`/`PredicateInfo`/`ConstantRange` | 本文档 §4（新增） |

bcc IR 没有 `select`（F14）与 `llvm.assume`（F15），所以 LLVM 求解器中的
`solveBlockValueSelect` 与 assume 交集两条路径**天然不存在**——这是 bcc 版本更小的主要原因。

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| `llvm.assume` 事实 | `intersectAssumeOrGuardBlockValueConstantRange` 并入 assume/guard 事实 | **没有**：bcc 无 intrinsic 机制（`ir-extensions-roadmap.md` §3.6）；LowerExpectIntrinsic 不适用 | 没有 `llvm.expect`/`__builtin_expect` 下落点 |
| `ssa.copy` 重命名 | 在使用点插 no-op bitcast，`getPredicateInfoFor(copy)` 查回谓词 | **不改名**：`PredicateAt(point)` 直接在原 IR 上回答"该点的支配链上有哪组合取的分支条件"；不引入 `ssa.copy` | 改名会制造新指令、要求 use 链与 RAUW 配合、还要有"清除 PredicateInfo"的回收 pass；bcc 的查询方只关心事实本身，不关心"这个使用看到的是哪次拷贝" |
| 求解算法 | 全局块边界不动点 + 工作表 + 区间运算 | **两层**：第 1 层"支配链条件合取"（无不动点，一次收集）；第 2 层"块边界区间解"（沿前驱回溯，`getConstantOnEdge` 驱动） | bcc 函数小，第 1 层已覆盖 JumpThreading/CVP 的主场景；第 2 层按需再加 |
| 谓词承载结构 | `PredicateBase` 三元组 + copy 指令 | `PredicateFact { lhs, pred, rhs, from, to, taken }`，按"块 → 事实列表"索引 | 查询结构（`value ∷ predicate`）用支配性规则实现，见 §3.4 |
| `ConstraintSystem` | 线性不等式系统 | **不实现**（留给 constraint-elimination 文档） | §2.4 |
| `fcmp` | 参与求解（`FCmpInst` 也产生谓词） | **只处理 `icmp`** | 红线 R3：无 fast-math，FP 值域信息几乎不可证明 |
| `ConstantRange` | 独立 ADT（含 xor/precise 运算） | 最小版：`[lo, hi)` 环区间 + `contains/intersect/union` | 只服务本文档的查询 |

### 3.3 算法流程

**第 1 层：支配链条件合取（"每个块入口处的条件约束集合 = 支配链上全部分支条件的合取"）**

```
CollectDominatingFacts(bb):
  facts = []                                # 顺序：从根到 bb，保证 meet 次序
  cur = dt.GetNode(bb)                      # 支配树节点
  for anc in dt.PathToRoot(cur):            # 依次访问 bb 的支配链
      t = anc.GetTerminator()
      if t 是 condbr 且条件是 icmp(或条件本身是 i1 SSA 值追溯到 icmp):
          for succ in {true 目标, false 目标}:
              if succ 支配 bb (即 bb 只能经该 succ 到达):
                  facts.push(Fact{icmp 谓词取该边方向})
      if t 是 switch:
          for case i: if case 目标支配 bb: facts.push(等式 Fact{v == case_i})
  # && / || 链不需要特殊处理：codegen 把它们拆成了串行的 condbr
  #   （src/codegen/codegen_expr.cc:857-871 的 EmitBranchOnBool），
  #   每一段比较在它自己的块里有自己的边事实。
  return facts
```

**第 2 层：边值求解（`getConstantOnEdge` 的 bcc 版，沿前驱回溯）**

```
GetValueOnEdge(v, from, to):               # v 是 to 入口处的"到达值"
  if v 是 ConstantInt: return v
  facts = CollectDominatingFacts(to) ∪ EdgeFacts(from, to)
  if v 是 load/store 之外的纯指令（icmp/binop/cast/phi）:
      递归求各操作数在 from 出口的值 → 按操作码折叠；有 volatile（落地后）/非纯操作 → overdefined
  if v 是 phi: return meet(GetValueOnEdge(v_i, pred_i, to) for each 入口 i)
  if v 是参数/来自 load: 
      用 facts 里的区间交集表达（不回溯访存）→ 得不到常量就给区间/overdefined
```

**查询包装**

```
GetPredicateAt(pred, v, c, at):
  r = GetValueAt(v, at)                     # = GetValueOnEdge(v, 唯一前驱, at) 或块入口值
  if r 是常量: 常量比较 → true/false
  elif r 是区间 [lo,hi]: 与 [c,c] 求交 → 空则 false；全含则 true；否则未知
GetConstantRangeAt(v, at):
  range = FullSet
  for fact in CollectDominatingFacts(at.GetParent()) where fact.lhs == v:
      range ∩= RangeOfFact(fact)            # icmp → 环区间；switch → [c, c]
  return range
```

### 3.4 关键伪代码

```cpp
// "值 ∷ 谓词"的支配性规则：谓词 Fact{lhs=v, pred, rhs, from, to, taken}
// 在程序点 X 可用，当且仅当 X 所在块被 to 支配（X 一定经过这条被采纳的边）。
// 例：if (x > 5) 块内的每个点都支配于 if.then，故 x > 5 为真；else 块支配于 if.end
// （由 false 边进入），故 x <= 5 为真。
bool LazyValueInfo::FactHoldsAt(const Fact& f, const ir::BasicBlock* at) const {
  return dt_.Dominates(f.to, at);
}

// JumpThreading 的最小消费方式：threading 条件已知时跳过中间块。
std::optional<bool> LazyValueInfo::GetPredicateAt(
    ir::CmpPredicate pred, const ir::Value* v, const ir::ConstantInt* c,
    const ir::Instruction* at) {
  ir::ConstantRange r = GetConstantRangeAt(v, at);   // §3.3 第 1 层
  if (r.IsEmpty()) return false;
  if (r.ContainsSingleElement(c->GetValue())) {
    // 区间退化为单点 → 直接比较
    bool known = CompareRangeWithPredicate(r, pred, c->GetValue(), width);
    return known;
  }
  // 比较结果只取决于区间端点时（如 ult 与上界），也可判定——按谓词逐类实现
  return std::nullopt;
}
```

```cpp
// PredicateInfo 查询层（不改名）：把全部边事实一次性建成按块索引的表。
class PredicateInfo {
 public:
  /// 支配 `at` 的全部被采纳边事实（合取语义），按"从根到 at"的支配链顺序。
  llvm_small_vector_view<const Fact> GetFactsAt(const ir::Instruction* at) const;
  /// getPredicateInfoFor 的对应物：值 v 在 at 处的事实子集（fact.lhs == v）。
  std::vector<const Fact> GetFactsFor(const ir::Value* v,
                                      const ir::Instruction* at) const;
 private:
  std::map<const ir::BasicBlock*, std::vector<Fact>> facts_by_block_;
};
```

### 3.5 技术难点、边界条件与潜在风险

| # | 难点/边界 | 处理 |
|---|---|---|
| E1 | 条件值不是 `icmp`（如 `br i1 %b` 且 `%b` 来自 `phi`/`and`） | 只登记能追到 `icmp`/`switch` 的事实；`and/or/xor` 组合条件按 De Morgan 生成两条事实（`x != 0` ↔ `x == 0` 取反），追不到则放弃 |
| E2 | `if (x > 5)` 的 then 内嵌套 `if (x > 2)`：`%x` 是 alloca load | 第 1 层事实在 mem2reg 之前同样成立（`load i32, ptr %x.addr` 是同一个 `ptr` 操作数）；`Fact.lhs` 允许是 load 指令本身，键值为 `(指针值, 比较常数)`。mem2reg 之后自然退化为 SSA 值 |
| E3 | 不可达块（F11：`return` 后匿名块、`sw.body`） | DominatorTree 只覆盖可达块；不可达块上查询返回 `overdefined`（红线 R4） |
| E4 | 循环回边：`while (i < n) … i++` 内部问 `i < n` | 第 1 层的支配链不含回边来源（回边目标支配链上没有该分支），自然得 `overdefined`；块边界区间解（第 2 层）沿前驱 meet 时同样保守 |
| E5 | 有符号/无符号混用 | `icmp` 谓词自带符号性（`slt` vs `ult`），区间用 `IntegerType::GetBits` 的环宽表达；`slt x, 0` 与 `ult x, 0` 产生不同区间（前者 `[-2^(n-1), -1]`，后者空集） |
| E6 | 溢出边界（`x > 5` 对 `INT_MAX`） | 环区间天然涵盖：`[6, 2^32-1]` 有符号即 `[6, INT_MAX]`，无上溢假设（红线 R2 与此无关——LVI 不发明 `nsw`） |
| E7 | `undef` 操作数（红线 R5） | 含 `undef` 的比较返回 `overdefined`（不利用 undef 的自由性做折叠，避免与 R5 的"不得传播成可观察行为"纠缠） |
| E8 | `volatile`/`atomic`（红线 R1，标志落地前） | LVI 不读内存，不受影响；但消费者（CVP 若删除比较指令）不得删除**访存指令**——消费者文档各自约束 |
| E9 | JumpThreading 改 CFG 后事实过期 | `LazyValueInfoResult::Invalidate` 在返回的 `PreservedAnalyses` 未保留 `DominatorTreeAnalysis` 或 CFG 伪分析未保留时返回 `true`（缓存整体作废，bcc 函数小，重建代价可接受；`threadEdge` 的增量接口留待需要时再加） |
| E10 | `%x` 同名 alloca 在不同函数 | 分析按函数缓存（`FunctionAnalysisManager`），无跨函数状态 |

**为什么可以延后（P3）**：它的两个直接消费者 JumpThreading 与 CVP 都排在 L 级/L6 级之后
（`optimizer-architecture.md` §7），且都能先用**更弱的替代**工作——"分支条件常量折叠"
最小版本（第 1 层 + `GetPredicateAt` 的常量/区间判定）已足够支撑：
- JumpThreading：`if (x > 5) { if (x > 2) … }` 的第二分支恒真 → 贯通；
- CVP：把恒真/恒假的 `icmp`+`br` 折叠为无条件 `br`（LLVM 23.1.8 实测对
  `/tmp/optdoc/ir/lvi.o0.ll` 的 `@f`：`%cmp1` 在 `if.then` 内被替换为 `br i1 true`，
  `%retval.0` 的 `[ %x, %if.then ]` 变 `[ 7, … ]`）。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/opt/analysis/lazy_value_info.hh`（新增）

```cpp
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "bcc/ir/function.hh"
#include "bcc/ir/instruction.hh"
#include "bcc/opt/analysis/dominators.hh"

namespace bcc::opt {

/// 环上的半开区间 [lo, hi)（llvm::ConstantRange 的最小子集）。宽度由
/// IntegerType::GetBits 决定；FullSet 表示无信息。
class ConstantRange {
 public:
  static ConstantRange Full(unsigned bits);
  static ConstantRange Empty(unsigned bits);
  static ConstantRange Single(uint64_t value, unsigned bits);
  static ConstantRange FromICmp(ir::CmpPredicate pred, uint64_t bound, unsigned bits);

  bool IsFullSet() const noexcept { return is_full_; }
  bool IsEmptySet() const noexcept { return !is_full_ && is_empty_; }
  bool Contains(uint64_t v) const noexcept;
  bool ContainsSingleElement() const noexcept;   // 退化为单点 → GetSingleElement
  std::optional<uint64_t> GetSingleElement() const noexcept;
  ConstantRange Intersect(const ConstantRange& o) const noexcept;
  ConstantRange Union(const ConstantRange& o) const noexcept;

 private:
  unsigned bits_;
  bool is_full_ = false;
  bool is_empty_ = false;   // 环区间 [lo, hi) 无法表达空集，单独标记
  uint64_t lo_ = 0, hi_ = 0;
};

/// 一条被采纳的边谓词（llvm::PredicateBranch/PredicateSwitch 的合并体，
/// 不引入 ssa.copy）。
struct PredicateFact {
  const ir::Value* lhs;        // 比较左操作数（可为 load / SSA 值 / 参数）
  ir::CmpPredicate pred;       // kEQ/…/kUGE；switch 等式恒为 kEQ
  const ir::Value* rhs;        // 右操作数，本层只支持 ConstantInt（switch case）
  const ir::BasicBlock* from;  // 分支所在块
  const ir::BasicBlock* to;    // 被采纳的后继（支配使用点 ⇔ 事实可用）
  bool taken;                  // true: 条件为真进入 to；false: 条件为假进入 to
};

/// 分析结果：块入口的支配链事实表 + 按需区间缓存。
/// 提供 Invalidate(unit, pa)（pass-manager.md §2.2 的有状态失效路径）。
class LazyValueInfoResult {
 public:
  /// 以下查询的 `at` 可为 nullptr，表示"块入口"。
  std::optional<bool> GetPredicateAt(ir::CmpPredicate pred, const ir::Value* v,
                                     const ir::ConstantInt* c,
                                     const ir::Instruction* at) const;
  const ir::ConstantInt* GetConstant(const ir::Value* v,
                                     const ir::Instruction* at) const;
  const ir::ConstantInt* GetConstantOnEdge(const ir::Value* v,
                                           const ir::BasicBlock* from,
                                           const ir::BasicBlock* to) const;
  ConstantRange GetConstantRangeAt(const ir::Value* v,
                                   const ir::Instruction* at) const;
  const std::vector<PredicateFact>& GetFactsAt(const ir::BasicBlock* bb) const;

  bool Invalidate(ir::Function& f, const PreservedAnalyses& pa);

 private:
  const DominatorTree* dt_ = nullptr;
  std::map<const ir::BasicBlock*, std::vector<PredicateFact>> facts_;
  mutable std::map<std::pair<const ir::Value*, const ir::BasicBlock*>,
                   ConstantRange>
      range_cache_;
};

/// 分析本体（pass-manager.md §4.3 的 AnalysisT 形态；分析对象无状态，
/// 经 RegisterAnalyses 后按需构造）。
struct LazyValueAnalysis {
  using Result = LazyValueInfoResult;
  Result Run(ir::Function& f, FunctionAnalysisManager& fam);
};

}  // namespace bcc::opt
```

### 4.2 `include/bcc/opt/analysis/predicate_info.hh`（新增）

```cpp
#pragma once
#include "bcc/opt/analysis/lazy_value_info.hh"

namespace bcc::opt {

/// PredicateInfo 查询层：独立于区间求解，只维护"边事实"，供
/// JumpThreading / CVP 用"值 ∷ 谓词"的方式提问。
class PredicateInfoResult {
 public:
  /// 支配 at 所在块的全部事实（合取）。顺序为支配链自根而下。
  std::vector<const PredicateFact> FactsFor(
      const ir::Value* v, const ir::Instruction* at) const;
  bool Invalidate(ir::Function& f, const PreservedAnalyses& pa);
};

struct PredicateInfoAnalysis {
  using Result = PredicateInfoResult;
  Result Run(ir::Function& f, FunctionAnalysisManager& fam);
};

/// 打印 pass（对应 llvm::PredicateInfoPrinterPass）。
struct PredicateInfoPrinterPass {
  static constexpr std::string_view kName = "print<predicate-info>";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam);
};

/// 打印 pass（对应 llvm::LazyValueInfoPrinterPass）。
struct LazyValueInfoPrinterPass {
  static constexpr std::string_view kName = "print<lazy-value-info>";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam);
};

}  // namespace bcc::opt
```

### 4.3 所有权、生命周期、模块依赖与调用关系

- 两个 `Result` 都是 `AnalysisManager<ir::Function>` 的缓存对象；内部持有
  `DominatorTree` 的**借用**指针（取自同一个 `FunctionAnalysisManager`）——
  `DominatorTreeAnalysis` 被失效时本分析必须一并失效（`Invalidate` 中检查
  `pa.IsPreserved<DominatorTreeAnalysis>()` 与 `CFGAnalyses`）。
- `PredicateFact` 存 `const ir::Value*`/`const ir::BasicBlock*`，不拥有 IR；函数被修改后
  由失效规则保证不悬空（与 `pass-manager.md` §4.6 的约定一致）。
- 库依赖：`bcc_opt`（`src/opt/analysis/lazy_value_info.cc`、`predicate_info.cc`）→
  `bcc_ir`；`ConstantRange` 只用 `uint64_t`，不引入 `bcc_support`（`APInt` 不必要：
  bcc 宽度 ≤ 64，F19）。
- 调用关系：`JumpThreadingPass::Run` / `CorrelatedValuePropagationPass::Run` →
  `fam.GetResult<LazyValueAnalysis>(f)` → `LazyValueInfoResult::GetPredicateAt` →
  `CollectDominatingFacts` → `DominatorTree`。

### 4.4 关键 API 使用示例

```cpp
// CVP 式消费：if.then 内的比较恒真 → 替换为常量并删死分支
const auto& lvi = fam.GetResult<LazyValueAnalysis>(f);
for (ir::Instruction* inst : block) {
  if (auto* cmp = inst->As<ir::CmpInst>(); cmp && cmp->GetOpcode() == ir::Opcode::kICmp) {
    auto known = lvi.GetPredicateAt(cmp->GetPredicate(), cmp->GetLHS(),
                                    ToConstantInt(cmp->GetRHS()), cmp);
    if (known && *known) cmp->ReplaceAllUsesWith(ctx.GetInt1(true));
  }
}
```

```cpp
// 打印事实（print<predicate-info> 的 bcc 输出目标格式）
// ; branch predicate info { TrueEdge: 1 Comparison: icmp sgt i32 %0, 5
//                          Edge: [label %entry,label %if.then], RenamedOp: %0 }
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/analysis/lazy_value_info.hh` | 新增 | `ConstantRange`、`PredicateFact`、`LazyValueInfoResult`、`LazyValueAnalysis` | §4.1 |
| `src/opt/analysis/lazy_value_info.cc` | 新增 | 区间运算、支配链收集、边值回溯、`STATISTIC` | 实现 |
| `include/bcc/opt/analysis/predicate_info.hh`、`src/opt/analysis/predicate_info.cc` | 新增 | `PredicateInfoResult`、两个 print pass | §4.2 |
| `src/opt/pass_registry.cc` | 修改：`RegisterFunctionPass("print<lazy-value-info>", …)`、`RegisterFunctionPass("print<predicate-info>", …)` | 文本管线可选中 | 观测 |
| `src/opt/pipeline.cc` | 不修改 | 分析不进默认管线；消费者落地时由各 pass 文档决定 | — |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入两个 `.cc` | 构建 | — |
| `tests/unittest/opt/lazy_value_info_test.cc` | 新增 | §7 | 验证 |
| `tests/regression/opt/lvi/*.c` + `*.check` | 新增 | CVP/JumpThreading 端到端 | 回归 |
| `tests/CMakeLists.txt` | 修改：加入上述测试 target | 接入 | — |

前置依赖实现顺序见 §9；本分析不修改 `src/ir/*`、`src/codegen/*`。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 打印值信息（需要 DominatorTree；无事实时只打函数头）
opt -passes='function(print<lazy-value-info>)' -disable-output lvi.m2r.ll
# 实测输出：LVI for function 'f': / LVI for function 'g':

# 打印谓词信息（会显示 ssa.copy 重命名）
opt -passes='function(print<predicate-info>)' -disable-output lvi.m2r.ll
# 实测输出：PredicateInfo for function: f
#   ; branch predicate info { TrueEdge: 1 Comparison: %cmp = icmp sgt i32 %x, 5 ... }

# 消费者（O2/O3 管线成员）
opt -S -passes='function(mem2reg,jump-threading)' lvi.o0.ll
opt -S -passes='function(mem2reg,correlated-propagation)' lvi.o0.ll
```

### 6.2 与优化级别的关系

分析本身与级别无关（按需计算）。消费者 `jump-threading`/`correlated-propagation` 出现在
LLVM O2/O3（O1 无）；bcc 目标一致（`optimizer-architecture.md` §6.3）。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印值信息 | `cc_dump -emit-ir -passes='function(print<lazy-value-info>)' x.c`（输出到 stderr） |
| 打印谓词事实 | `cc_dump -emit-ir -passes='function(print<predicate-info>)' x.c` |
| 消费者 | `cc_dump -emit-ir -O2 -disable-jump-threading x.c` 等由消费者文档定义 |

本层属于"独立分析 + 两个独立 print pass"；没有 `-Xopt` 调节项（`PerPredRanges` 类开关
不迁移——bcc 没有按谓词细分的区间求解）。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 输入（C） | 预期 |
|---|---|---|---|
| 1 | then 内区间收窄 | `if (x > 5) { if (x > 2) … }` | `GetPredicateAt(sgt, x, 2, cmp2)` 为 true |
| 2 | else 内取反 | 同上 | else 块内 `(x > 5)` 为 false（即 `x <= 5`） |
| 3 | switch 等式 | `switch (x) case 7: …` | case 块内 `(x == 7)` 为 true；default 块内为 false |
| 4 | `&&` 链 | `if (a && b)` 第二比较块 | 前一比较（`a != 0`）事实成立 |
| 5 | 循环内不收集 | `while (i < n) { if (i < 0) … }` | `i < 0` 未知（E4） |
| 6 | 无符号区间 | `if ((unsigned)x > 10)` | `[11, 2^32-1]`，`ult x, 11` 为 true |
| 7 | 溢出边界 | `if (x + 1 == INT_MIN)` | 不推断 `nsw`（红线 R2），按模环处理 |
| 8 | 条件不可追溯 | `br i1 %phi_cond` | 无事实，`overdefined` |
| 9 | 不可达块 | F11 形态 | 查询返回未知（R4） |
| 10 | 失效 | 假 pass 改 CFG 后返回不保留 CFGAnalyses | `Invalidate` 返回 true，缓存清空 |

### 7.2 单元测试代码与预期结果

`tests/unittest/opt/lazy_value_info_test.cc`（`OptTest` 夹具，`testing-and-verification.md` §3.1）：

```cpp
TEST_F(LazyValueInfoTest, ThenBranchImpliesPredicate) {
  Lower("int f(int x) { if (x > 5) { if (x > 2) return 1; } return 0; }");
  // 跑 mem2reg 得到 SSA 形态后构造分析
  ASSERT_TRUE(Run("function(mem2reg)"));
  auto& lvi = FAM().GetResult<opt::LazyValueAnalysis>(Function("f"));
  const ir::Instruction* inner = FindICmpSgt2(Function("f"));
  auto known = lvi.GetPredicateAt(ir::CmpPredicate::kSGT,
                                  inner->GetOperand(0), Ctx().GetInt32(2), inner);
  EXPECT_TRUE(known && *known);
}
```

### 7.3 语义等价性验证

- 分析本身不改 IR，风险在消费者：`-verify-each`（`ir-verifier.md`）+ 差分执行
  （`tests/differential/opt_diff_test.sh`）覆盖 CVP/JumpThreading 的端到端。
- 对照法：同一 `.c` 先用 LLVM `opt -passes='function(mem2reg,correlated-propagation)'`
  跑出真实结果（本文档 §1 的样例 `/tmp/optdoc/ir/lvi.cvp.ll` 已实测），bcc 的最小版本
  应产生**等价或更保守**的化简（LLVM 交叉对照，`testing-and-verification.md` §3.4 第 5 道）。

### 7.4 测试文件路径与自动化集成

`tests/unittest/opt/lazy_value_info_test.cc`、`predicate_info_test.cc` 进 `bcc_opt_test`；
`tests/regression/opt/lvi/*.c` 进 `bcc_opt_regression`（ctest 标签默认）。

---

## 8. 可观测性设计（Observability）

- **打印分析结果**：`print<lazy-value-info>` 按函数输出 `LVI for function '<name>':`，
  其后每行 `<value> at <block-entry>: <constant|range|overdefined>`（LLVM 同名 printer 的
  简化，LLVM 需要 DomTree 判定可解块——`LazyValueInfo.h:129-132` 的 `printLVI` 注释）；
  `print<predicate-info>` 输出 `PredicateInfo for function: <name>` + 每条事实一行
  `; branch predicate info { TrueEdge: … Comparison: … Edge: [label %a,label %b] }`
  （无 `RenamedOp` 字段——bcc 不改名）。
- 统计：`STATISTIC(NumPredicatesBuilt, "Number of branch/switch predicate facts")`、
  `STATISTIC(NumRangeQueries, "Number of constant-range queries")`、
  `STATISTIC(NumConstantHits, "Number of queries resolved to a constant")`。
- 消费者的 remark（如 CVP 的 "Folded constant comparison"）归消费者文档；
  本分析的"没算出"不做 remark（查询太频繁）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| M1 `ConstantRange`（环区间代数） | 无 | `lazy_value_info.hh/cc` 中的区间部分 | 穷举测试：i8 上 `Intersect/Union/Contains` 与参考实现一致（`testing-and-verification.md` §3.4 第 3 道防线） |
| M2 支配链事实收集（第 1 层） | `cfg-and-dominator-analysis.md` 的 DominatorTree | `CollectDominatingFacts` | §7.1 #1–#5 |
| M3 查询接口 + 缓存/失效 | M2、`pass-manager.md` | `LazyValueInfoResult` | §7.1 #6–#10 |
| M4 `print<lazy-value-info>`、`print<predicate-info>` | M3 | 两个 print pass + 注册 | 输出格式与 §6.1/§8 一致 |
| M5 消费者接入（JumpThreading 最小版、CVP） | M3 + 各消费者文档落地 | 各消费者文档验收 | 差分执行通过 |

完成定义：§7.1 十个用例全过；`print<*>` 两个 pass 的输出能被文本比对测试固定；
CVP 最小版在 `tests/regression/opt/lvi/` 语料上与 LLVM 23.1.8 实测结果等价或更保守。

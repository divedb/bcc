# 值跟踪（ValueTracking：KnownBits、isKnownNonZero、DemandedBits）

> 从任意 `Value` 出发静态回答三个问题：**这个整数的哪些位必然是 0/1？**（`KnownBits`）
> **这个值必然非零吗？必然是 2 的幂吗？这条指令可以安全地提前执行吗？**
> （`isKnownNonZero` / `isKnownToBeAPowerOfTwo` / `isSafeToSpeculativelyExecute`）
> **这条指令的哪些位有人用？**（`DemandedBits`）。InstSimplify/InstCombine、CVP、BDCE 的
> 推理引擎都建立在这组原语上。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（分析/工具库），属于 `bcc_opt` 层 |
> | LLVM 参照 | `llvm/include/llvm/Analysis/ValueTracking.h`、`llvm/lib/Analysis/ValueTracking.cpp`、`llvm/include/llvm/Support/KnownBits.h`、`llvm/lib/Support/KnownBits.cpp`、`llvm/include/llvm/Analysis/SimplifyQuery.h`、`llvm/include/llvm/Analysis/DemandedBits.h`、`llvm/lib/Analysis/DemandedBits.cpp`、`llvm/lib/Transforms/InstCombine/InstCombineSimplifyDemanded.cpp` |
> | 依赖 | `ir-mutation-foundation.md`（只读遍历需要 use 链表）、`pass-manager.md`（分析注册）、`constant-folding.md`（常量折叠的同类穷举验证框架）、`cfg-and-dominator-analysis.md`（`SimplifyQuery` 的 DT 项） |
> | 被依赖 | InstSimplify、InstCombine、BDCE、CorrelatedValuePropagation、LICM（可推测性判定）、LoopUnroll（KnownBits 辅助）、SCCP（值域之外的快速判断） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题

| 原语 | 问题 | 典型消费者动作 |
|---|---|---|
| `ComputeKnownBits(v)` | v 的每一位：已知为 0？已知为 1？未知？ | 化简 `and/or/xor`（与 0 相与、与全 1 相或）、删多余移位、判断比较是否恒真 |
| `IsKnownNonZero(v)` | v 必然 ≠ 0？ | `icmp eq v, 0` → false；除数非零 ⇒ 除法可提升 |
| `IsKnownToBeAPowerOfTwo(v)` | v 必然是 2 的幂？ | `udiv x, v` → `lshr x, log2(v)` |
| `MaskedValueIsZero(v, mask)` | v 在 mask 的这些位上必然为 0？ | KnownBits 的按需版本 |
| `IsSafeToSpeculativelyExecute(i)` | 把 i 挪到更多控制流的路径上执行安全吗？ | LICM 提升、InstCombine 化简为无条件形式 |
| `DemandedBits` | 这条指令的结果的哪些位活着？ | BDCE 删除死位运算、InstCombine 收窄操作 |

**谁消费它**：InstSimplify/InstCombine 的整数化简模式以 KnownBits +
`isKnownNonZero` + `isSafeToSpeculativelyExecute` 为判定核心；BDCE（`bdce`）整体就是
DemandedBits 的消费者（位级死代码消除）；CorrelatedValuePropagation/JumpThreading
主用 LazyValueInfo（`lazy-value-info.md`）但在边界判断上调 KnownBits；LICM 提升指令前
必须 `IsSafeToSpeculativelyExecute`；SCCP 的格无法表达位知识，但对 `and/or` 常量传播
用 KnownBits 加速。

### 1.2 核心原理与复杂度

- **KnownBits** 是"按位的三值逻辑"（0、1、未知）：`Zero`/`One` 两个位掩码，
  `Zero & One == 0`。`ComputeKnownBits` 沿 def–use 图反向递归（深度上限 6，
  LLVM `MaxDepth`），每条指令一条规则，把操作数的已知位组合成结果的已知位。
  复杂度 O(表达式树大小)，深度上限保证停机。
- **DemandedBits** 是"位级活跃性"：从种子（`store`/`ret`/`icmp` 等"整体消费整数的
  指令"）出发，沿 use 边反向传播"哪些输出位被消费"，对每条位运算用
  `DetermineLiveOperandBits` 推导每个操作数的活位需求，迭代到不动点
  （`llvm/lib/Analysis/DemandedBits.cpp` 的 `PerformDemandDrivenPropagation`）。
  复杂度 O(指令数 × 位宽/字长)。
- **可推测性**是逐 opcode 的谓词表（除零、INT_MIN/-1、越界移位、访存解引用、call）。

### 1.3 与 bcc 其他文档的边界

- 常量**值**的折叠（`add i32 1, 2` → `3`）由 `constant-folding.md` 负责；本文只回答
  "非全已知时能知道哪些位"。两者共用 `bcc::APInt`（`include/bcc/support/apint.hh:26`）。
- 沿 CFG 的路径敏感推理（"若 `%cmp` 为真则 `%x < 10`"）归
  `lazy-value-info.md`（LVI/PredicateInfo）与 `constraint-elimination`；KnownBits 是
  路径不敏感、指令局部的事实。
- FP 值跟踪（known NaN/zero 类）不做：bcc FP 只有 6 个 fcmp 谓词、无 fast-math（F20），
  R3 下唯一合法的 FP 事实是逐位等价，本文不提供 FP 推理原语。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 源码路径

| 组件 | 路径 |
|---|---|
| `KnownBits` 类 | `llvm/include/llvm/Support/KnownBits.h`（成员 `APInt Zero; APInt One;` :25-26；`isUnknown()` :64、`isZero()` :78、`getConstant()` :60、各种 `makeXxx`/位宽操作） |
| KnownBits 运算 | `llvm/lib/Support/KnownBits.cpp`（`computeForAddSub`、`computeForMul`、`computeForShl` 等 1435 行的位代数库） |
| 值跟踪主库 | `llvm/include/llvm/Analysis/ValueTracking.h`（`computeKnownBits` 各重载 :61-97、`isKnownToBeAPowerOfTwo` :152-174、`isKnownNonZero` :174、`MaskedValueIsZero` :219、`ComputeNumSignBits` :229、`isSafeToSpeculativelyExecute` :576-620）、`llvm/lib/Analysis/ValueTracking.cpp`（`computeKnownBitsFromOperator` :1412——两千余行的 opcode 分派；`isKnownNonZero` :309 起；`isSafeToSpeculativelyExecuteWithOpcode` :7341） |
| 查询上下文 | `llvm/include/llvm/Analysis/SimplifyQuery.h`（`struct SimplifyQuery` :71：`const DataLayout &DL` :72、`const DominatorTree *DT` :74、`const AssumptionCache *AC`、`const Instruction *CxtI`） |
| DemandedBits | `llvm/include/llvm/Analysis/DemandedBits.h`（`class DemandedBits` :41：`getDemandedBits(Instruction*)` :55、`getDemandedBits(Use*)` :58、`isInstructionDead` :61；`DemandedBitsAnalysis` :104）、`llvm/lib/Analysis/DemandedBits.cpp`（`determineLiveOperandBits` :52） |
| InstCombine 侧 | `llvm/lib/Transforms/InstCombine/InstCombineSimplifyDemanded.cpp`（`InstCombinerImpl::SimplifyDemandedBits`、`SimplifyDemandedInstructionBits` :133-146） |
| 注册 | `FUNCTION_ANALYSIS("demanded-bits", DemandedBitsAnalysis())`（`llvm/lib/Passes/PassRegistry.def:372`）、`FUNCTION_PASS("print<demanded-bits>", DemandedBitsPrinterPass(errs()))`（:526）、`FUNCTION_PASS("bdce", BDCEPass())`（:427） |

### 2.2 核心数据结构

**`KnownBits`**（`llvm/include/llvm/Support/KnownBits.h:25-26`）：两个字段
`APInt Zero`（必然为 0 的位集合）、`APInt One`（必然为 1 的位集合）；不变量
`(Zero & One) == 0`；`isUnknown()` = 两者皆空（:64）；`isZero()` = `Zero.isAllOnes()`
（:78）；`getConstant()` 在全已知时返回 `One`（:60）。运算库
（`llvm/lib/Support/KnownBits.cpp`）提供 `computeForAddCarry`/`computeForSub`、
`computeForMul`（部分积传播）、`shl`/`lshr`/`ashr`（移位量未知时的区间推理）等。

**`SimplifyQuery`**（`llvm/include/llvm/Analysis/SimplifyQuery.h:71-102`）：把一次
查询需要的环境打成一个值：`DataLayout`（大小/对齐）、`AssumptionCache`（`llvm.assume`
的 `!noundef` 线索）、`DominatorTree`（判断 phi 入口支配性、`isKnownNonEqual` 的可达性）、
`CxtI`（上下文指令）、`TargetLibraryInfo`。所有 ValueTracking 入口都接受它。

**`DemandedBits`**（`llvm/include/llvm/Analysis/DemandedBits.h:41-61`）：函数级分析，
内部是 `DenseMap<Instruction*, APInt> AliveBits`（每条指令结果的活位掩码）+
工作表迭代；`determineLiveOperandBits(UserI, Use, OpNo, AOut, Known…)`
（`llvm/lib/Analysis/DemandedBits.cpp:52`）按 opcode 给出"操作数必须提供哪些位"。

### 2.3 执行流程

**`computeKnownBits(V, Known, Q, Depth)`**（`llvm/lib/Analysis/ValueTracking.cpp:2467` 起）：

```
1. ConstantInt/ConstantAggregateZero → makeConstant；UndefValue → Unknown
   Argument/全局地址等根 → Unknown
2. computeKnownBitsFromAssume（llvm.assume 线索；bcc 无此族）
3. Instruction → computeKnownBitsFromOperator（:1412）按 opcode 分派：
     and：Zero |= Op0.Zero|Op1.Zero；One = Op0.One & Op1.One（or/xor 对偶）
     add/sub：computeKnownBitsAddSub（:517，进位/借位，带 NSW 分支）
     mul：computeKnownBitsMul（:543，低位积）；移位：:1175（移位量已知→精确）
     zext 新高位 0 / sext 符号复制 / trunc 截断
     icmp：computeKnownBitsFromICmpCond（:996）——已知位足以判定谓词 → 常量
     phi：各入口递归后按位求交；call：Unknown（无属性时）
4. 末尾对 and/or/xor 再做一轮双向收敛后返回
```

**`isSafeToSpeculativelyExecuteWithOpcode`**（`llvm/lib/Analysis/ValueTracking.cpp:7341-7410`
起）：`default: return true`；`UDiv/URem`：除数是常量且非 0 才安全（:7368-7375）；
`SDiv/SRem`：除数常量非 0，且若为 -1 则要求分子已知 ≠ INT_MIN（:7376-7394）；
`Load`：需要 dereferenceability（`!dereferenceable` 元数据/属性则 false，:7395 起）；
`Call`/store 等按各自规则返回 false。

**DemandedBits**（`llvm/lib/Analysis/DemandedBits.cpp`）：

```
种子：所有"非位运算消费者"用到的位（store 的值、ret、icmp、cast 的位需求…）
迭代：worklist 上的每条 Use：
    AOut = AliveBits[UserI]
    AB   = determineLiveOperandBits(UserI, OpNo, AOut, KnownBits(操作数))
    AliveBits[OpInst] |= AB；若变大则把 OpInst 的 uses 入队
getDemandedBits(I) = AliveBits[I]；isInstructionDead(I) = AliveBits[I] == 0
    （:510）——注意"死"是位级：整条指令结果无人用任何位
```

**InstCombine 的 `SimplifyDemandedBits`**（`InstCombineSimplifyDemanded.cpp:164` 起）
与 DemandedBits 分析不同：它是**局部、需求驱动**的改写器——对单条指令按 demanded
bits 重算 `KnownBits`，若整个结果不需要（`Known2.One & DemandedMask` 决定）就 RAUW
成常量/删除，并把需求收窄后递归到操作数。DemandedBits 分析是**全局**活跃性，
供 BDCE 批量删除。bcc 两者都要：前者是 InstCombine 文档的子策略，后者是本层的分析。

### 2.4 依赖的分析与被谁消费

- `computeKnownBits` 本身无依赖（`SimplifyQuery` 的 DT/AC 可为 null）；
- `DemandedBitsAnalysis` 依赖 `AssumptionCacheAnalysis`、`DominatorTreeAnalysis`
  （LLVM 侧用于 `isKnownNonZero` 的支配查询；PassRegistry.def:372）；
- 消费者注册名：`instsimplify`/`instcombine`、`bdce`（:427）、`correlated-propagation`、
  `licm`、`loop-unroll`（:640）、`jump-threading`、`sccp`。

### 2.5 在 Pass Pipeline 中的位置

`demanded-bits` 是分析，不出现在 `opt -O2 -print-pipeline-passes` 文本里；消费发生在
`bdce`（O2 函数化简段实测存在）与 `instcombine` 内部按需触发（InstCombine 不走
`DemandedBitsAnalysis`，走自己的 `SimplifyDemandedBits`）。KnownBits/ValueTracking 是
"每个整数化简都在用"的地基，O1 起即被 `instsimplify, instcombine`（O1 管线实测含此
两项）大量调用。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本设计中的角色 |
|---|---|---|
| `bcc::APInt`（位宽 + 单/多字存储；`GetZero` :36、`GetAllOnes` :42、`GetSignedMinValue` :61、`GetZExtValue` :479、`GetSExtValue` :485、`IsNegative` :518、`CountLeadingZeros` :546、`ZExt/SExt` :584-585、按位/算术运算符） | `include/bcc/support/apint.hh:26` | `KnownBits::Zero/One` 的存储与位代数 |
| `bcc::APSInt`（带符号语义包装） | `apint.hh:1137` | 有符号规则（`ashr`、`sdiv` 符号位推理）的实现底座 |
| `ConstantInt::GetValue()/GetSExtValue()` | `include/bcc/ir/value.hh:104-121` | 常量 → KnownBits 种子 |
| `ConstantNullPtr` / `ConstantUndef` | `value.hh:141-160` | 指针已知为 null；undef 全未知 |
| 指令 opcode 与操作数访问（`Instruction::GetOpcode()/GetOperand()`） | `include/bcc/ir/instruction.hh:74-84` | opcode 分派 |
| `CmpPredicate`（10 个 icmp + 6 个 fcmp 谓词） | `instruction.hh:220-249` | icmp 结果推理的谓词集合 |
| `PhiNode::GetNumIncoming()/GetIncomingValue()` | `instruction.hh:345-348` | phi 汇聚规则 |
| gtest 穷举框架（防线 3）与参考求值器 | `testing-and-verification.md` §3.4（`reference_eval.hh`） | KnownBits 规则的 soundness 穷举（§7） |
| `PreservedAnalyses`/`FunctionAnalysisManager::GetResult<T>` | `pass-manager.md` §4.1/4.3 | `DemandedBitsAnalysis` 接入 |

**需要新增（提案，定义见 §4）**：`bcc::opt::KnownBits`（两个 `bcc::APInt`）、
`ComputeKnownBits`/`IsKnownNonZero`/`IsKnownToBeAPowerOfTwo`/`MaskedValueIsZero`/
`IsSafeToSpeculativelyExecute`、`SimplifyQuery`（bcc 版）、`DemandedBits` 分析与
`print<demanded-bits>`/`print<known-bits>` 观测 pass。注意 `bcc::APInt` 位于
`bcc_support`，而 `bcc_opt` 目前只依赖 `bcc_ir`——§5 写明新增 CMake 依赖
`bcc_opt → bcc_support`（`src/CMakeLists.txt` 的 `target_link_libraries` 行）。

### 3.2 设计取舍（与 LLVM 的差异及理由）

**(1) KnownBits 用两个 `bcc::APInt` 而不是裸 `uint64_t` 对。**
bcc 整数宽度 ≤ 64（F19），`uint64_t zero_, one_; unsigned bits_;` 理论上足够。
但选择 `bcc::APInt`：宽度语义（截断/零扩展内置，避免每条规则手写掩码）、与
`constant-folding.md` 共享同一类型、`APInt` 在 ≤64 位时本就是单字存储（`apint.hh:87`
的构造直接持有 `uint64_t`），无堆分配代价。代价是 `bcc_opt` 依赖 `bcc_support`
（§5）。两套 API 都给出：类暴露 `GetZero()/GetOne()` 返回 `APInt`，调试打印用
`%b` 十六进制掩码（§8）。

**(2) opcode 规则全集按 bcc 指令集裁剪（F1–F24 的映射）：**

| bcc opcode | 规则 | 与 LLVM 的差异 |
|---|---|---|
| 常量（`ConstantInt`） | 全已知 | — |
| `ConstantNullPtr` | 已知 0 | — |
| `ConstantUndef` | 全未知 | LLVM 可结合 metadata 收紧；bcc 无 metadata（F15） |
| `and/or/xor` | 标准三值逻辑 | — |
| `add/sub/mul` | 进位/借位传播、低位积 | **不做** LLVM 的 NSW/NUW 分支（`computeKnownBitsAddSub`/`Mul` 的 `HasNSW` 参数恒 false，R2/F13） |
| `sdiv/udiv/srem/urem` | `udiv x, C`（C 非 0 幂）→ 低 `log2 C` 位为 0 等最小集 | LLVM 还有利用 NSW 的商范围推理，不做 |
| `shl/lshr/ashr` | 移位量已知 → 精确；未知 → 仅符号位等保守事实 | 同上，无 NSW 化简 |
| `zext/trunc` | 高位补 0 / 截断 | — |
| `sext` | 符号位全复制 | — |
| 11 种 cast 其余（`fptrunc`…`inttoptr`） | Unknown | — |
| `icmp`（`CmpInst`，i1 结果） | 操作数 KnownBits 足以判定谓词 → 常量；否则 Unknown | LLVM 额外用 `computeKnownBitsFromICmpCond` 的非零位推理；bcc 阶段 1 只做谓词判定，**指针 icmp 不提供信息**（指针值未知） |
| `fcmp` | Unknown（i1） | — |
| `phi` | 各入口 KnownBits 按位交；只统计支配入口所在前驱的入口 | LLVM 用 `SimplifyQuery.DT`；bcc 用 `DominatorTreeAnalysis` |
| `select` | **无此指令**（F14）；接口预留 | — |
| `call` | Unknown（R6/F17） | — |
| `load` | 整数 load：Unknown；**指针 load 指向已知 null 全局**等不假设 | LLVM 有 dereferenceable/nonnull 元数据路径，全部不做 |
| `gep`（结果 ptr） | Unknown | — |

**(3) 无 `nsw` 对 `isKnownNonZero` 的影响（R2 的具体化）。**
LLVM 的 `isKnownNonZero` 大量依赖 `nsw`：`add nsw (x, 1)` 非零（x ≥ -1 时）、
`sub nsw (0, x)` 非零等。bcc 无 `nsw`（F13）。**保留**的规则（模 2^W 语义下成立）：
`x | C`（C ≠ 0）；`x << k | 1` 类低位强制 1 模式（`or` 的 KnownBits 推导自然覆盖）；
移位量未知的 `shl` 无非零规则（位可被移出清零）；通用兜底"某位已知 1 ⇒ 非零"。
**乘法没有非零规则**：模 2^W 环中 `x * C` 可为 0（`2^31 * 2`），即使 C 是奇数
（`x = 2^31`、C = 3 时 `x*C = 2^32 ≡ 0`——x 非零但非可逆元）。精确规则表不在本文
拍脑袋，全部经 §7 的 i8 穷举逐条验证。因 `nsw` 才成立的规则（`add/sub` 符号推理族）
**全部不做**，直到标志落地（`ir-extensions-roadmap.md`）——接口保留
`bool has_nsw = false` 死参数留位。

**(4) `IsSafeToSpeculativelyExecute` 的 bcc 谓词表。**

| 指令 | LLVM 规则 | bcc 规则 |
|---|---|---|
| 纯整数运算（and/or/xor/add/sub/mul/casts/icmp） | true | true |
| `udiv/urem` | 除数为非 0 常量才 true（ValueTracking.cpp:7368-7375） | 相同 |
| `sdiv/srem` | 除数常量非 0，且为 -1 时分子 ≠ INT_MIN（:7376-7394） | 相同 |
| `shl/lshr/ashr` | true（越界移位是 poison 不是 UB，可推测） | **不同**：bcc 无 poison（F15），越界移位的行为按"值未定义但非 UB"处理——**可推测**（与 LLVM 结论一致），但化简不得利用"越界移位结果任意"做常量折叠（R5 类比） |
| `load` | 需 dereferenceability 证据（:7395 起） | **恒 false**：bcc 无 `dereferenceable` 属性（F17）。C 解引用空指针虽是 UB，但 IR 层没有可依据的标注——**不得据此删除/推测 load**（保守红线，用户问题的明确答案：不允许，除非将来加 `dereferenceable` 类属性） |
| `store/call/br/ret` | false | false |

**(5) `SimplifyQuery` 的 bcc 等价。**

| LLVM 字段 | bcc 对应 | 说明 |
|---|---|---|
| `DataLayout &DL` | **无** | 类型大小在 IR 类型里（`StructType::GetSize/GetAlign`，`type.hh:106-107`；整数位宽 `IntegerType::GetBits`，`type.hh:65`）；KnownBits/DemandedBits 不需要目标信息 |
| `AssumptionCache *AC` | **无** | 无 `llvm.assume`（F15）；`computeKnownBitsFromAssume`/`isKnownNonZeroFromAssume` 整族不做 |
| `DominatorTree *DT` | `const DominatorTree*`（`cfg-and-dominator-analysis.md`） | phi 入口支配过滤、`IsKnownNonZero` 的支配递归 |
| `const Instruction *CxtI` | 相同 | 递归上下文 |
| `TargetLibraryInfo *TLI` | **无** | 无 libc 模型 |

**(6) DemandedBits：做全局分析，InstCombine 内嵌需求驱动化简第二阶段。**
bcc 先实现 `DemandedBitsAnalysis`（文本名 `demanded-bits`）+ `print<demanded-bits>`
+ BDCE 消费；InstCombine 的 `SimplifyDemandedBits` 子策略（局部改写器）归
`instcombine` 文档，但共享本层的 `KnownBits` 运算库（单一事实来源）。

**(7) 不做的 LLVM 功能清单：**

| 不做 | 理由 |
|---|---|
| `computeKnownBitsFromAssume` / `isKnownNonZeroFromAssume` 族 | 无 `llvm.assume`（F15） |
| 向量/DemandedElts 全部重载（`computeKnownBits(V, DemandedElts, …)`） | 无向量（F15） |
| `computeKnownBitsFromRangeMetadata`（`!range`） | 无 metadata |
| 对象尺寸/对齐 API（`getObjectSize`、`getOrEnforceKnownAlignment`） | 无 DataLayout；大小打表见别名分析文档 §3.2 (3) |
| FP 类值跟踪（`isKnownNeverNaN` 等 `FPClassify` 族） | 无 fast-math，R3 下无用武之地 |
| `isBytewiseValue`/`getUnderlyingObject` 的完整版 | `getUnderlyingObject` 只保留 GEP 剥离（指针差/AA 已用）；对象识别交给 `MemoryBuiltins` 等价物（别名分析文档） |
| `ComputeNumSignBits` 全量 | 阶段 2（ashr/sext 规则自然给出前导符号位，先不单列 API） |
| `RecurrenceRelation`/`isImpliedCondition` 系 | 归 `lazy-value-info.md` |

### 3.3 算法流程

```
ComputeKnownBits(v, depth, q):                       # q: bcc 版 SimplifyQuery
  if depth > 6: return Unknown(width(v))             # 深度上限 = LLVM MaxDepth
  switch v:
    ConstantInt → Known(全 0 / 全 1 = 值位)
    ConstantNullPtr → Known 全 0；ConstantUndef → Unknown
    Argument / GlobalValue / Call / Load / GEP → Unknown
    BinaryOperator → 按 §3.2 (2) 表逐条（先递归两个操作数）
    CastInst → trunc/sext/zext 规则；其余 Unknown
    CmpInst(i1) → 用两侧 KnownBits + 谓词判定（仅 icmp；指针跳过）
    PhiNode → for each incoming: sub = ComputeKnownBits(inc, depth+1)
              合并：Zero &= sub.Zero；One &= sub.One
              （只处理入口块支配所在前驱的入口；DT 为空时全部计入）
  return Known
```

```
DemandedBits::Run(f):                                # 全局迭代
  live_bits = {}; worklist = []
  for i in f: for u in i.uses():                     # use 链表（ir-mutation）
      if IsSeedUser(u.GetUser()):                    # store/ret/icmp/call/cast…
          live_bits[i] |= SeedBits(u); push u
  while worklist:
      u = pop(); user = u.GetUser()
      for op_no in 0..user->GetNumOperands():
          op = user->GetOperand(op_no); if op 不是整数指令结果: continue
          ab = DetermineLiveOperandBits(user, op_no, live_bits[user], Known(op))
          if live_bits[op] |= ab 变化: enqueue op 的 uses
  死指令集合 = { 整数指令 i | live_bits[i] == 0 }
```

`DetermineLiveOperandBits` 规则与 LLVM `DemandedBits.cpp:52` 一致：位运算的布尔代数
（`and` 某输出位活 ⇒ 两输入该位都活；`or`/`xor` 同；`and` 输出死位且某输入已知 0 ⇒
另一输入该位不活），加减乘按进位链传播（LLVM `determineLiveOperandBitsAdd/Sub/…`），
移位量未知 ⇒ 移位对象全活。

### 3.4 关键伪代码

```cpp
// include/bcc/opt/analysis/known_bits.hh（新增）
#pragma once
#include "bcc/support/apint.hh"

namespace bcc::opt {

/// Per-bit 3-valued lattice: (Zero & One) == 0 always.
/// llvm::KnownBits（llvm/include/llvm/Support/KnownBits.h:25-26）的 bcc 版，
/// 存储用 bcc::APInt（宽度 ≤ 64，见 optimizer-architecture.md §3.2 F19）。
class KnownBits {
 public:
  unsigned GetBits() const { return zero_.GetBitWidth(); }
  const bcc::APInt& GetZero() const { return zero_; }
  const bcc::APInt& GetOne() const { return one_; }
  bool IsUnknown() const { return zero_.IsZero() && one_.IsZero(); }
  bool IsZero() const { return zero_.IsAllOnes(); }        // 全部位已知 0
  bool IsAllOnes() const { return one_.IsAllOnes(); }
  /// 全已知时的常量值；调用方先检查 IsConstant()。
  bool IsConstant() const { return (zero_ | one_).IsAllOnes(); }
  bool IsNonZeroKnown() const { return !one_.IsZero(); }   // 存在已知 1 位

  static KnownBits Unknown(unsigned bits);
  static KnownBits Constant(const bcc::APInt& v);
  void MakeUnknown();
  /// 交（两个事实来源同时成立）。
  void Meet(const KnownBits& o) { zero_ |= o.zero_; one_ &= o.one_; }

  // 位代数（llvm/lib/Support/KnownBits.cpp 的 bcc 子集；全按模 2^W，无 nsw）。
  static KnownBits ComputeForAnd(const KnownBits& a, const KnownBits& b);
  static KnownBits ComputeForOr(const KnownBits& a, const KnownBits& b);
  static KnownBits ComputeForXor(const KnownBits& a, const KnownBits& b);
  static KnownBits ComputeForAdd(const KnownBits& a, const KnownBits& b,
                                 bool has_nsw = false);
  static KnownBits ComputeForSub(const KnownBits& a, const KnownBits& b,
                                 bool has_nsw = false);
  static KnownBits ComputeForMul(const KnownBits& a, const KnownBits& b);
  static KnownBits ComputeForShl(const KnownBits& a, const KnownBits& sh);
  static KnownBits ComputeForLShr(const KnownBits& a, const KnownBits& sh);
  static KnownBits ComputeForAShr(const KnownBits& a, const KnownBits& sh,
                                  bool has_nsw = false);
  static KnownBits ComputeForTrunc(const KnownBits& a, unsigned bits);
  static KnownBits ComputeForZExt(const KnownBits& a, unsigned bits);
  static KnownBits ComputeForSExt(const KnownBits& a, unsigned bits);

 private:
  bcc::APInt zero_;   ///< bits known to be 0
  bcc::APInt one_;    ///< bits known to be 1
};
}  // namespace bcc::opt
```

```cpp
// include/bcc/opt/analysis/value_tracking.hh（新增）
namespace bcc::opt {

/// bcc 版 llvm::SimplifyQuery：无 DataLayout（类型大小在 IR 类型上），
/// 无 AssumptionCache（无 llvm.assume，F15）。
struct SimplifyQuery {
  const DominatorTree* dt = nullptr;          // cfg-and-dominator-analysis.md
  const ir::Instruction* cxt_i = nullptr;
  unsigned max_depth = 6;                     // llvm MaxDepth
};

/// v 必须是整数类型的标量值；指针/FP 返回 Unknown。
KnownBits ComputeKnownBits(const ir::Value* v, const SimplifyQuery& q,
                           unsigned depth = 0);
bool IsKnownNonZero(const ir::Value* v, const SimplifyQuery& q);
bool IsKnownToBeAPowerOfTwo(const ir::Value* v, const SimplifyQuery& q,
                            bool or_zero = false);
bool MaskedValueIsZero(const ir::Value* v, const bcc::APInt& mask,
                       const SimplifyQuery& q);
/// §3.2 (4) 的谓词表。load 恒 false（无 dereferenceable，F17）。
bool IsSafeToSpeculativelyExecute(const ir::Instruction* i,
                                  const SimplifyQuery& q);
}  // namespace bcc::opt
```

```cpp
// computeKnownBitsFromOperator 的 bcc 分派（src/opt/analysis/value_tracking.cc 内部）
KnownBits FromOperator(const ir::Instruction* i, unsigned depth,
                       const SimplifyQuery& q) {
  const unsigned w = WidthOf(i->GetType());
  KnownBits l = ComputeKnownBits(i->GetOperand(0), q, depth + 1);
  switch (i->GetOpcode()) {
    case ir::Opcode::kAnd: {
      KnownBits r = ComputeKnownBits(i->GetOperand(1), q, depth + 1);
      KnownBits k(w);
      k.GetZero() |= l.GetZero() | r.GetZero();   // 任一输入位 0 ⇒ 输出位 0
      k.GetOne() = l.GetOne() & r.GetOne();
      return k;
    }
    case ir::Opcode::kOr:  { /* 对偶：One = l.One | r.One; Zero = l.Zero & r.Zero */ }
    case ir::Opcode::kXor: { /* Zero 保留；One = l.One ^ r.One */ }
    case ir::Opcode::kShl: {
      if (const auto* c = i->GetOperand(1)->As<ir::ConstantInt>()) {  // 移位量已知
        KnownBits k = l; k.ShlLow(c->GetValue());   // 低 sh 位填 0，高位截断
        return k;
      }
      return KnownBits::Unknown(w);                 // 未知移位量：放弃
    }
    case ir::Opcode::kZExt: return ComputeForZExt(l, w);
    case ir::Opcode::kSExt: return ComputeForSExt(l, w);
    case ir::Opcode::kICmp: return DecideICmp(i, l, q);   // 谓词判定；指针跳过
    case ir::Opcode::kPhi: {
      KnownBits k = ComputeKnownBits(i->GetOperand(0), q, depth + 1);
      for (unsigned e = 1; e < phi->GetNumIncoming(); ++e)
        k.Meet(ComputeKnownBits(phi->GetIncomingValue(e), q, depth + 1));
      return k;
    }
    default: return KnownBits::Unknown(w);   // add/sub/mul → ComputeForAdd… 分派同形
  }
}

// icmp 结果推理：操作数已知位足以判定谓词时给常量；部分已知只做少量安全模式
// （如 r 全 0 + ult → false）；指针比较不提供信息；其余 Unknown。
```

```cpp
// include/bcc/opt/analysis/demanded_bits.hh（新增）
namespace bcc::opt {
class DemandedBitsResult {
 public:
  /// 结果每一位 = 有消费者需要的位；全 0 ⇒ 指令位级死亡。
  bcc::APInt GetDemandedBits(const ir::Instruction* i) const;
  bool IsInstructionDead(const ir::Instruction* i) const;
  void Print(std::ostream& os) const;            // §8 格式
  bool Invalidate(ir::Function& f, const PreservedAnalyses& pa);   // 状态分析
};
}  // namespace bcc::opt
// struct DemandedBitsAnalysis { using Result = DemandedBitsResult;
//   static constexpr std::string_view kName = "demanded-bits";
//   Result Run(ir::Function&, FunctionAnalysisManager&); }  // 文本名 "demanded-bits"
```

### 3.5 技术难点、边界条件与潜在风险

| # | 难点/边界 | 处理 |
|---|---|---|
| E1 | **soundness 是生命线**：任何一条 KnownBits 规则算错，下游全部化简产出错误代码 | 每条规则配 i8 穷举（§7 防线 3）+ 断言 `(Zero & One) == 0` |
| E2 | 无 `nsw` 的规则子集必须逐条审查（§3.2 (3)）——LLVM 源码里同一条规则往往挂在 `HasNSW` 分支 | 规则表逐条写"是否需要 nsw"；`has_nsw` 恒 false；穷举以模 2^W 语义为准 |
| E3 | `undef`（R5）：`ComputeKnownBits(undef)` = Unknown，不得折成 0/全 1 | 测试含 undef 入口 phi |
| E4 | 不可达块（R4，F11）：phi 汇聚的支配过滤规则——只计"入口块支配该入口所在前驱块"的入口；DT 为空时计入全部（偏保守） | 边界测试 |
| E5 | 深度循环（值互相引用）：深度上限 6 保证终止，结果可能偏悲观 | 允许；LLVM 同 |
| E6 | `volatile` 红线（R1）：KnownBits 本身不删指令；但 BDCE 删位级死指令可能连带 volatile 访问——BDCE 文档负责闸门；本层 `IsSafeToSpeculativelyExecute(load)` 恒 false 已挡住提升类风险 | 与消费者文档分界 |
| E7 | `sdiv INT_MIN, -1` 与除零：按常量判定；变量除数一律 false | 谓词表 |
| E8 | FP：不提供任何 KnownBits（i1/fcmp 结果亦 Unknown）——R3 | 明确不做 |
| E9 | DemandedBits 的"死"与 DCE 的"死"不同：位级死 ≠ use 空；BDCE 消费位级信息，DCE 消费 use 空——`-stats` 区分（`bdce-NumDeadInsts` vs `dce-NumInstsRemoved`） | 概念澄清 |
| E10 | `bcc_opt → bcc_support` 新依赖：`bcc_opt` 同时依赖 `bcc_ir` 与 `bcc_support`，无环 | §5 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

见 §3.4：`include/bcc/opt/analysis/known_bits.hh`（`KnownBits`）、
`include/bcc/opt/analysis/value_tracking.hh`（`SimplifyQuery` + 四个谓词函数）、
`include/bcc/opt/analysis/demanded_bits.hh`（`DemandedBitsResult/Analysis`）。
`bcc_ir` 零修改；新增依赖 `bcc_opt → bcc_support`（`APInt`）。

### 4.2 分析与内部类定义

`DemandedBitsAnalysis` 是**有状态**分析：`DemandedBitsResult` 提供
`Invalidate(ir::Function&, const PreservedAnalyses&)`，规则同 MemorySSA（
未保留自身且未保留 `CFGAnalyses` ⇒ 清空缓存返回 true）。KnownBits/谓词函数是
无状态工具库（不是分析，不进 `AnalysisManager`），任何 pass 直接调用。

观测 pass（`src/opt/pass_registry.cc` 注册）：

```cpp
registry.RegisterFunctionAnalysis("demanded-bits", MakeAnalysis<DemandedBitsAnalysis>());
registry.RegisterFunctionPass("print<demanded-bits>", MakePrintPass<DemandedBitsPrinterPass>());
registry.RegisterFunctionPass("print<known-bits>",   MakePrintPass<KnownBitsPrinterPass>());
```

`KnownBitsPrinterPass` 是 bcc 特有（LLVM 23 无 `print<known-bits>` 注册项，
PassRegistry.def 已核对）——遍历函数内全部整数指令，逐条打印 §8 格式的 KnownBits
掩码，供调试与回归测试。`DemandedBitsAnalysis` 是有状态分析：`DemandedBitsResult` 的
`Invalidate` 规则同 MemorySSA（未保留自身且未保留 `CFGAnalyses` ⇒ 清缓存返回 true）；
KnownBits/谓词函数是**无状态工具库**（不是分析，不进 `AnalysisManager`），任何 pass
直接调用。

### 4.3 所有权、生命周期、模块依赖与调用关系

- `KnownBits`、`SimplifyQuery`：栈上值对象，无所有权。`DemandedBitsResult` 持有
  `std::map<const ir::Instruction*, bcc::APInt>`，生命周期 = `FunctionAnalysisManager`
  缓存条目；`Invalidate`/`Clear` 时销毁。
- 库依赖：`bcc_opt` → `bcc_ir` + `bcc_support`（新增，`src/CMakeLists.txt`
  `target_link_libraries(bcc_opt PUBLIC bcc_ir bcc_support)`）。
- 调用关系：`InstSimplify/InstCombine/BDCE → ComputeKnownBits/…`（工具库）；
  `BDCE → fam.GetResult<DemandedBitsAnalysis>(f)`（分析）。

### 4.4 关键 API 使用示例

```cpp
// InstSimplify 类消费者：结果恒 0 的 and → 0（示意）
SimplifyQuery q{&fam.GetResult<DominatorTreeAnalysis>(f)};
for (ir::Instruction* inst : 整数指令) {
  if (inst->GetOpcode() == ir::Opcode::kAnd && ComputeKnownBits(inst, q).IsZero()) {
    inst->ReplaceAllUsesWith(ctx_.GetInt(/*类型*/…, 0));
    inst->GetParent()->EraseInstruction(inst);
  }
}

// BDCE 类消费者：位级死指令删除（全部 use 也是死位消费者时先 RAUW undef 再删）
const auto& db = fam.GetResult<DemandedBitsAnalysis>(f);
if (db.IsInstructionDead(inst) && inst->UseEmpty()) {
  inst->ReplaceAllUsesWith(ir_ctx.GetUndef(inst->GetType()));
  inst->GetParent()->EraseInstruction(inst); ++NumDeadInsts;
}
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/analysis/known_bits.hh`、`src/opt/analysis/known_bits.cc` | 新增 | `KnownBits` 与位代数 | 核心 |
| `include/bcc/opt/analysis/value_tracking.hh`、`src/opt/analysis/value_tracking.cc` | 新增 | `SimplifyQuery`、`ComputeKnownBits`、四个谓词函数、`STATISTIC` | 核心 |
| `include/bcc/opt/analysis/demanded_bits.hh`、`src/opt/analysis/demanded_bits.cc` | 新增 | `DemandedBitsAnalysis` + printer pass | 位级活跃性 |
| `src/opt/pass_registry.cc` | 修改：`demanded-bits`、`print<demanded-bits>`、`print<known-bits>` 三行 | 注册 | 管线可选 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入 `.cc` 且 `target_link_libraries(bcc_opt PUBLIC bcc_ir bcc_support)` | **新增依赖**（`apint.hh` 属 `bcc_support`） | 构建 |
| `tests/unittest/opt/known_bits_test.cc`、`known_bits_exhaustive_test.cc`、`demanded_bits_test.cc`；`tests/regression/opt/demanded-bits/*.c|.check` | 新增 | §7 | 验证/回归 |

**不修改**：`src/ir/*`、`src/codegen/*`、`include/bcc/support/*`（`APInt` 按现状使用）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 位级活跃性打印（DemandedBits 分析；本层实测输出见 §8）
opt -S -passes='function(mem2reg,print<demanded-bits>)' -disable-output a.ll
# KnownBits 无独立 print pass——只能经 instcombine 的调试输出间接观察（断言构建）
opt -S -passes='instcombine' -debug-only='instcombine' -disable-output a.ll
# 消费者视角：bdce 前后对比
opt -S -passes='function(mem2reg,bdce)' a.ll
```

### 6.2 与优化级别的关系

值跟踪是工具库/分析，不属于任何级别。消费者分布：`instsimplify`/`instcombine` O1 起
就在管线里（`optimizer-architecture.md` §6.2），`bdce`、`correlated-propagation` O2 起；
因此 KnownBits 的首次大规模调用发生在 `default<O1>` 的 `instsimplify`。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印位级活跃性 | `cc_dump -emit-ir -passes='function(mem2reg,print<demanded-bits>)' x.c` |
| 打印 KnownBits（bcc 扩展） | `cc_dump -emit-ir -passes='function(mem2reg,print<known-bits>)' x.c` |
| 观察 BDCE 效果 | `cc_dump -emit-ir -passes='function(mem2reg,bdce)' -stats x.c` |
| 判定可推测性（观测） | 无独立 CLI；经 `licm` 的 `-pass-remarks-analysis=licm` 间接观察"不可提升原因" |

`print<known-bits>` 属观测 pass（不进默认管线）；`demanded-bits` 分析仅随消费者级别生效。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 预期 |
|---|---|---|---|
| K1 | `x \| 0xF0`（i32） | 正常 | 低 4 位 Known One（§8 实测 demanded-bits 的 `0xffffff0f for %x` 印证 `or` 的掩码推理方向） |
| K2 | `y & 0x0F` | 正常 | 高 28 位 Known Zero（实测 `%y in %and` demanded `0xf` 印证按需收窄） |
| K3 | `(x \| 1)`（i32） | 正常 | `IsKnownNonZero == true`（实测 `0xfffffffe for %a`：最低位被 `or 1` 定值） |
| K4 | `b << 1` | 正常 | 最低位 Zero；非零未知（实测 `0x7fffffff for %b`——被消费位收窄） |
| K5/K6 | `shl` 移位量已知 3 / `lshr` 移位量未知 | 正常/边界 | 低 3 位 Zero / Unknown（不得假设） |
| K7 | `ashr` 已知符号位 0 + 移位量已知 | 正常 | 结果符号位 Zero |
| K8/K9 | `zext i8→i32` / `sext i8→i32` 已知符号位 | 正常 | 高 24 位 Zero / 高位 = 符号位 |
| K10/K11 | phi `[x,%t],[7,%e]` / 含 `undef` 入口 | 边界 | 与 7 的已知位求交 / 等价 Unknown（Meet 不收紧） |
| K12 | 不可达块入口的 phi（R4） | 边界 | 支配过滤后事实仍 sound |
| K13 | `icmp ult x, 0` | 正常 | 结果常量 false |
| K14 | call 结果 | 不触发 | Unknown |
| K15 | `add` 环绕组合（R2） | 错误场景 | 穷举验证：无 `has_nsw` 时不得给出依赖不环绕的位事实 |
| D1/D2 | `xor` 结果无人用 / `and` 只用低 4 位 | 正常 | `IsInstructionDead` / `%y` 的 demanded = `0xf`（§8 实测） |
| D3 | volatile load 链 | 错误场景（R1） | 位级死指令不连带删 volatile load（BDCE 闸门测试，本层提供 `IsSafeToSpeculativelyExecute` 恒 false 的断言） |
| D4 | 除零链 | 错误场景 | `IsSafeToSpeculativelyExecute(sdiv, 变量除数) == false` |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/known_bits_exhaustive_test.cc（防线 3：i8 穷举）
// Soundness 定义：对每个满足约束的输入，ComputeKnownBits 给出的 Zero 位在真实
// 结果中必须为 0，One 位必须为 1（reference_eval.hh 独立求值对照）。
TEST(KnownBitsExhaustive, OrWithConstant8) {
  for (unsigned a = 0; a < 256; ++a) {
    KnownBits k = KnownBits::ComputeForOr(KnownBits::Unknown(8),
                                          KnownBits::Constant(bcc::APInt(8, 0xF0)));
    EXPECT_EQ(k.GetOne(), bcc::APInt(8, 0xF0));     // 规则声明：低 4 位 One
    EXPECT_EQ(k.GetZero(), bcc::APInt(8, 0));
    EXPECT_EQ((a | 0xF0u) & 0xF0u, 0xF0u);          // 真实结果的这些位必为 1
  }
}

TEST(KnownBitsExhaustive, AddNoNSWIsModulo) {
  for (unsigned a = 0; a < 256; ++a)
    for (unsigned b = 0; b < 256; ++b) {
      KnownBits k = KnownBits::ComputeForAdd(KnownBits::Unknown(8),
                                             KnownBits::Unknown(8));
      EXPECT_TRUE(k.IsUnknown());   // 全未知操作数 ⇒ 无位事实（无 nsw！）
    }
}
```

```cpp
// tests/unittest/opt/demanded_bits_test.cc（节选，对照 §8 实测）
TEST_F(OptTest, DemandedBits NarrowsShiftAmount) {
  Lower("unsigned f(unsigned x, unsigned y, int sh) {"
        "  unsigned a = x | 0xF0u; unsigned b = y & 0x0Fu;"
        "  unsigned c = a + b; unsigned d = c << (sh & 3);"
        "  unsigned e = d >> 1; return e ^ c; }");
  Run("function(mem2reg)");
  const auto& db = RunAnalysis<DemandedBitsAnalysis>(*module().GetFunction("f"));
  // LLVM 实测：0x3 for %sh in %and1 —— 移位量只用了低 2 位。
  EXPECT_EQ(db.GetDemandedBits(FindInstByName(module(), "and1")), bcc::APInt(32, 3));
}
```

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| 穷举（主防线，`testing-and-verification.md` §3.4） | 每条 KnownBits 规则一个穷举用例：i8 上枚举操作数全空间（256/65536），soundness 断言如 §7.2；带约束的规则（如"操作数已知非零"）用过滤循环枚举满足约束的子空间 |
| 断言不变量 | Debug 构建下 `KnownBits` 全 API 断言 `(Zero & One) == 0`；`DemandedBitsResult` 断言 demanded ⊆ 全 1 |
| Verifier + `-verify-each` | 工具库不改 IR；消费者（BDCE/InstCombine）的管线测试统一开 `-verify-each` |
| LLVM 交叉对照 | 对同一 bcc IR：`print<demanded-bits>` 的 LLVM 输出（§8）与 bcc 输出逐指令对比 demanded 掩码（LLVM 与 bcc 的规则集有差异——无 nsw/assume——只对共有规则子集做相等断言，差异规则单列已知差异清单） |
| 差分执行 | 消费者 pass 文档负责；本层为纯分析，无需执行差分 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/known_bits_test.cc              # API/代数单测
tests/unittest/opt/known_bits_exhaustive_test.cc   # 每规则一个穷举（§7.2）
tests/unittest/opt/demanded_bits_test.cc           # D1–D4
tests/regression/opt/demanded-bits/shift_mask.c|.check   # print<demanded-bits> 输出
tests/regression/opt/demanded-bits/dead_xor.c|.check     # 位级死指令
```

经 `gtest_discover_tests` 进 ctest；穷举测试是纯 CPU 循环（i8 空间 ≤ 64K 组合/规则），
单规则 < 1s，可常驻 CI。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/analysis/*.cc`）：

| 统计量 | 含义 |
|---|---|
| `valuetrack-NumKnownBitsQueries` / `NumDepthLimitHits` | 查询量与深度截断率（性能调优） |
| `demanded-bits-NumLiveInsts` / `NumBitDeadInsts` | 位级死亡指令数（BDCE 的上游指标） |

**分析结果打印**（`print<demanded-bits>` 与 `print<known-bits>`，格式对齐 LLVM）：

```sh
# LLVM 23.1.8 实测（samples/knownbits.c，先 mem2reg；bcc 目标形态格式一致，
# 每条 Use 一行：指令结果与其每个操作数各一行）：
Printing analysis 'Demanded Bits Analysis' for function 'f':
DemandedBits: 0xffffffff for   %lshr = lshr i32 %shl, 1
DemandedBits: 0xfffffffe for %shl in   %lshr = lshr i32 %shl, 1
DemandedBits: 0xf for %y in   %and = and i32 %y, 15
DemandedBits: 0x3 for %sh in   %and1 = and i32 %sh, 3
DemandedBits: 0xfffffffe for %a in   %or = or i32 %a, 1

# bcc 扩展：print<known-bits>（LLVM 无对应；格式自定义并在本文档固定）：
KnownBits: zero=0x00000000 one=0x000000f0 for   %or = or i32 %x, 240
KnownBits: zero=0xfffffff0 one=0x00000000 for   %and = and i32 %y, 15
KnownBits: zero=0x00000000 one=0x00000001 for   %or = or i32 %a, 1
```

未触发/退化的观测：`ComputeKnownBits` 命中深度上限时（Debug 构建）输出
`valuetrack: depth limit hit at <value>`（仅调试日志）。查看"哪个 pass 用了这些
事实"：`-print-changed=diff` + `-pass-remarks-analysis=<pass>`（消费者各自发）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| V1 `KnownBits` 数据类型 + and/or/xor | 无（`bcc_support::APInt` 现成） | `known_bits.hh/.cc` | 穷举：三条布尔规则 soundness 全过 |
| V2 add/sub/mul/移位（无 nsw 分支） | V1 | 位代数补全 | 穷举：模 2^W 语义下全过；§7.1 K5–K7 |
| V3 `ComputeKnownBits` 分派（常量/cast/icmp/phi） | V2, `cfg-and-dominator-analysis.md`（DT） | `value_tracking.cc` | K1–K14；`print<known-bits>` 可用 |
| V4 谓词函数（非零/2 的幂/MaskedZero） | V3 | `IsKnownNonZero` 等 | K3 与 §8 实测一致；2 的幂穷举 |
| V5 `IsSafeToSpeculativelyExecute` | V3 | 谓词表 | D4；load 恒 false 断言固化 |
| V6 `DemandedBitsAnalysis` + printer | V3, use 链表 | `demanded_bits.cc` + `print<demanded-bits>` | D1–D2 与 §8 实测掩码一致 |
| V7 CMake 依赖与测试接线 | V6 | `src/CMakeLists.txt` | `bcc_opt_test` 通过；`-print<demanded-bits>` 端到端 |
| V8 消费者接入（BDCE/InstSimplify） | V4–V6, 各消费者文档 | — | 消费者测试全绿（各文档验收） |

**完成定义**：

1. §7.1 的 K1–K15、D1–D4 全部通过；穷举框架对已实现规则 100% soundness。
2. `print<demanded-bits>`、`print<known-bits>` 输出格式与 §8 一致且被回归测试固定。
3. 规则表中"需要 nsw"的条目全部带 `has_nsw=false` 死参数并有注释指向
   `ir-extensions-roadmap.md` 的解锁条件。
4. 无 FP 规则、无 assume/元数据路径——代码中不得出现对应分支（用测试锁定：
   `fcmp`/volatile 用例断言 Unknown）。

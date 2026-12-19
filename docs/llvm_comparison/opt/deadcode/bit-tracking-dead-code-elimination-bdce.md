# 位级死代码消除（bdce：Bit-Tracking Dead Code Elimination）

> 按位级活跃性（DemandedBits）删除"只计算了没人要的位"的指令：整条结果位级死亡 → 删除；
> `or`/`and`/`xor` 的常量掩码与被需求的位不相交 → 用操作数替换；`sext` 的扩展位没人要 → 降为 `zext`。
> 它是 SCCP/GVN 之后清理位级死代码的收尾工序，也是 bcc 优化器里 DemandedBits 分析的第一个消费者。
>
> | 项 | 内容 |
> |---|---|
> | 优化名称 | 位级死代码消除（Bit-Tracking DCE） |
> | 类别 | 死代码与死存储消除（`docs/llvm_comparison/README.md` 分类 C） |
> | LLVM Pass | `bdce`（`BDCEPass`） |
> | 命令行 | `opt -passes=bdce`；clang 无独立开关（随 `-O1` 及以上默认管线） |
> | 文档类型 | 独立 pass |
> | 依赖 | `value-tracking.md`（`DemandedBitsAnalysis`/`KnownBits`）、`dead-code-elimination-dce.md`（`IsInstructionTriviallyDead`）、`ir-mutation-foundation.md`（use 链表、RAUW、删除 API）、`cfg-and-dominator-analysis.md`（DemandedBits 的 DT 依赖） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 优化原理（Optimization Overview）

### 1.1 名称、目标与基本原理

**名称**：Bit-Tracking Dead Code Elimination（位跟踪死代码消除）。

**目标**：一些指令会"杀死"输入的某些位（移位把高位/低位移出、`and` 把掩码外的位清零、
窄化 cast 丢弃高位）。如果一条指令计算的所有位都没人消费，它就是**位级死**的——
即使它的结果被别的指令使用。bdce 把这类指令、以及它们后续只被死位传染的使用一并清除，
并把仍部分存活但形态多余的指令化简（`sext`→`zext`、掩码不相交的 `or`/`and`/`xor`→操作数本身）。

**基本原理**（DemandedBits，LLVM `llvm/lib/Analysis/DemandedBits.cpp`）：

1. **种子**：每条"总是活"的指令（terminator、有副作用的 store/call/volatile load）把其整数
   操作数的全部位标为活；`ret`/`icmp` 等整体消费操作数的指令同理。
2. **反向传播**：工作表迭代。对每条整数指令，用 `DetermineLiveOperandBits` 从"结果的活位"
   推出"每个操作数必须提供哪些位"（`and` 的输出位活 ⇒ 两输入该位都活；已知某输入该位为 0 ⇒
   另一输入该位不活；移位量已知 ⇒ 活位按移位方向平移……）。迭代到不动点。
3. **消费**：`IsInstructionDead(i)` = 不在任何活集合、也不在访问集合、且本身非总是活
   （`DemandedBits.cpp:510`）。bdce 删除这类指令；对"部分活"的指令做 §1.1 开头列的三类化简。

**与普通 DCE 的区别**：DCE 删"结果没人用"的指令（use 链为空）；bdce 删"结果有人用、
但用的那些位恒等于某个平凡值"的指令。两者在 LLVM 里用不同统计量区分（`bdce-NumRemoved`
vs `dce-NumInstsRemoved`，`value-tracking.md` §3.5 E9）。

**适用场景**：位操作密集的代码（掩码提取、位域读写、哈希混合、符号扩展链）。bcc 的
codegen 对位域的访问就是"`load` 整个存储单元 + `shl`/`ashr` + `and`"
（`src/codegen/codegen_expr.cc:146-149` 的字节偏移 GEP 形态），bdce 对这类形态是直接消费者。

### 1.2 触发条件、前置条件与限制

**前置条件**：

| # | 条件 | 说明 |
|---|---|---|
| C1 | 函数已完成 SSA 提升（mem2reg/SROA 先行） | 在 alloca 形态上，值的消费者是 `store`——store 种子把全部位标活，bdce 无事可做（§1.3 (b2) 实测） |
| C2 | use 链表可用（`ir-mutation-foundation.md`） | DemandedBits 的种子收集与传播遍历 `uses()`；位级死改写需要 `SetOperand`/RAUW |
| C3 | `DemandedBitsAnalysis` 可用（`value-tracking.md` §4） | 文本名 `demanded-bits`；其 `Result` 为 `DemandedBitsResult` |
| C4 | DominatorTree 可用 | DemandedBits 的 phi 入口支配过滤（`value-tracking.md` §3.2） |

**触发条件**（对每条指令，全部来自 `bitTrackingDCE`，`llvm/lib/Transforms/Scalar/BDCE.cpp:96`）：

| # | 触发 | 动作 |
|---|---|---|
| T1 | 指令位级死（`IsInstructionDead`），或（整数类型且活位为 0 且 `IsInstructionTriviallyDead`） | 删除（后者是"有使用但全部使用本身也是位级死"的链式情形） |
| T2 | `sext` 且扩展位（源位宽之上）无一位被需求 | `sext` → `zext`（`BDCE.cpp:117-131`） |
| T3 | `or`/`xor`：操作数 1 是常量掩码且掩码 ∩ 活位 = ∅；`and`：活位 ⊆ 掩码 | 结果 RAUW 为操作数 0，删除（`BDCE.cpp:133-158`） |
| T4 | 某个整数操作数槽位的活位为 0（`IsUseDead`） | 该槽位改写为常量 0（`BDCE.cpp:172-180`） |

**限制**：

- 只处理**整数**类型的值与操作数（LLVM `isIntOrIntVectorTy`；bcc 即 `i1/i8/i16/i32/i64`，
  F19 无向量）。FP 值不参与（R3：无 fast-math，不做任何 FP 位假设）。
- 不删除 store/call/terminator——它们是种子（`isAlwaysLive`，`DemandedBits.cpp:33`）。
- **volatile 红线（R1）**：bcc IR 在 `ir-extensions-roadmap.md` §3.2 落地前无法区分 volatile
  load。bcc 的 DemandedBits 把**所有** `load` 视为 always-live 种子（见 §3.2 取舍 (4)），
  bdce 因此永不触碰 load；本 pass 自身只删纯整数运算与 cast，即使将来出现
  "volatile load 的值只喂了死位运算"的链，也是先 RAUW 成 0/操作数、由 DCE 判定删除，
  volatile load 本身始终保留。
- **溢出红线（R2）**：LLVM 在删除指令前调用 `dropPoisonGeneratingAnnotations()` 清除
  使用者的 `nsw/nuw/exact`（`BDCE.cpp:44-88` 的 `clearAssumptionsOfUsers`）——bcc 无标志
  （F13），该步骤无对象，但**不得**借机启用任何依赖 `nsw` 的位级事实（`value-tracking.md`
  §3.2 (3)）；标志落地后需补回等价的标志清除步骤。
- **R5（undef）**：`ComputeKnownBits(undef)` = 全未知；`undef` 操作数槽位被判死时改写为 0
  合法（undef 可取任意值）。

### 1.3 优化前后 IR 对比

**(a) 优化前：真实 bcc `-O0` 输出**（`cc_dump -emit-ir /tmp/optdoc/samples/mask.c`，
源码 `int f(int a, signed char c) { int t = a | 16; int m = t & 1; int w = c; int q = w & 255; return m + q; }`）：

```llvm
define i32 @f(i32 %a, i8 %c) {
entry:
  %retval = alloca i32, align 4
  %a.addr = alloca i32, align 4
  %c.addr = alloca i8, align 1
  %t = alloca i32, align 4
  %m = alloca i32, align 4
  %w = alloca i32, align 4
  %q = alloca i32, align 4
  store i32 %a, ptr %a.addr, align 4
  store i8 %c, ptr %c.addr, align 1
  %0 = load i32, ptr %a.addr, align 4
  %or = or i32 %0, 16
  store i32 %or, ptr %t, align 4
  %1 = load i32, ptr %t, align 4
  %and = and i32 %1, 1
  store i32 %and, ptr %m, align 4
  %2 = load i8, ptr %c.addr, align 1
  %conv = sext i8 %2 to i32
  store i32 %conv, ptr %w, align 4
  %3 = load i32, ptr %w, align 4
  %and1 = and i32 %3, 255
  store i32 %and1, ptr %q, align 4
  %4 = load i32, ptr %m, align 4
  %5 = load i32, ptr %q, align 4
  %add = add i32 %4, %5
  store i32 %add, ptr %retval, align 4
  br label %return

6:
  br label %return

return:
  %7 = load i32, ptr %retval, align 4
  ret i32 %7
}
```

**(b1) LLVM 23.1.8 实测：DemandedBits 分析结果**（`opt -S -passes='function(mem2reg,print<demanded-bits>)' -disable-output /tmp/optdoc/ir/mask.o0.ll`，节选）：

```
Printing analysis 'Demanded Bits Analysis' for function 'f':
DemandedBits: 0x1 for   %or = or i32 %a, 16
DemandedBits: 0x1 for %a in   %or = or i32 %a, 16
DemandedBits: 0x1 for 16 in   %or = or i32 %a, 16
DemandedBits: 0xff for   %conv = sext i8 %c to i32
DemandedBits: 0xff for %c in   %conv = sext i8 %c to i32
```

`%or` 只被需要 1 位（`and ..., 1` 的掩码）；`%conv`（sext）只被需要低 8 位——
扩展位（bit 8–31）全部死。

**(b2) LLVM 23.1.8 实测：先 mem2reg 再 bdce**（`opt -S -passes='function(mem2reg,bdce)'`）：

```llvm
define i32 @f(i32 %a, i8 %c) {
entry:
  %and = and i32 %a, 1
  %conv1 = zext i8 %c to i32
  %and1 = and i32 %conv1, 255
  %add = add i32 %and, %and1
  br label %return

0:                                                ; No predecessors!
  br label %return

return:                                           ; preds = %0, %entry
  ret i32 %add
}
```

三处改动对应 §1.2 的 T2/T3：`%or`（掩码 16 与活位 1 不相交）被替换为 `%a` 后删除；
`%conv` 的扩展位死 → 降为 `zext`。`%and1 = and i32 %conv1, 255` 保留——它的活位是全体
（喂给 `add`），掩码 255 不包含全部活位，T3 不适用（这是"不满足条件"的负例形态）。

**(b3) LLVM 23.1.8 实测：跳过 mem2reg 直接 bdce**（`opt -S -passes='function(bdce)'`）：
指令内容与 (a) 完全相同（仅打印器补了前驱注释）——alloca 形态下每个值的消费者是
`store`，种子把全部位标活，bdce 零改动。**bdce 必须在 mem2reg/SROA 之后**。

**(c) bcc 目标 IR**：与 (b2) 相同（标注：设计目标）。命名差异——bcc 打印器把匿名块编号为
`6:`/`return:` 形态（`src/ir/ir_printer.cc:364-390` 的槽位规则），LLVM 对不可达块打印
`0: ; No predecessors!`；指令序列与类型完全一致，可通过 `llvm-as`。

### 1.4 对编译时间、运行性能与代码体积的影响

| 维度 | 方向 | 量级与依据 |
|---|---|---|
| 编译时间 | 略增 | DemandedBits 一次全局迭代 O(指令数 × 位宽/字长)（`value-tracking.md` §1.2）+ bdce 单遍扫描；LLVM 把它放在 O1/O2/O3 的函数化简段，`-time-passes` 口径下属低成本 pass（实测环境无断言构建，`-time-passes` 不报各 pass 时间，见 `observability.md` §1.3） |
| IR 规模 | 小幅减少 | 只删"位级死"指令：多数函数 0–2 条（本样例 1 条删除 + 1 条降级）；统计口径 `bdce-NumRemoved`/`NumSimplified`/`NumSExt2ZExt` |
| 运行性能 | 小幅提升（经后端） | 删除多余位运算；sext→zext 让后端免掉符号扩展的寄存器驻留；更重要的是防 InstCombine/SCCP 之后留下的死位链进入后端 |
| 代码体积 | 持平略减 | 删除的指令数通常小于 DCE/ADCE；`zext` 与 `sext` 在 x86-64 上代码量相同 |
| 与后续 pass 的关系 | 正向 | 在默认管线中位于 `sccp` 之后、`instcombine<max-iterations=1>` 之前（§2.5）——sccp 用常量替换值后留下的"只有死位被计算"的指令由 bdce 收走，随后的 InstCombine 不再为死位做功 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 Pass 名称与源码路径

| 项 | 内容 |
|---|---|
| 注册名 | `FUNCTION_PASS("bdce", BDCEPass())`（`llvm/lib/Passes/PassRegistry.def:427`） |
| pass 头文件 | `llvm/include/llvm/Transforms/Scalar/BDCE.h`（`struct BDCEPass : OptionalPassInfoMixin<BDCEPass>`，唯一成员 `run`） |
| pass 实现 | `llvm/lib/Transforms/Scalar/BDCE.cpp`（213 行）：`clearAssumptionsOfUsers`（:44）、`bitTrackingDCE`（:96）、`BDCEPass::run`（:205） |
| 分析实现 | `llvm/lib/Analysis/DemandedBits.cpp`（657 行）：`determineLiveOperandBits`（:52）、`performAnalysis`（:359）、`getDemandedBits(Instruction*)`（:472）、`isInstructionDead`（:510）、`isUseDead`（:516）、`print`（:541）、`DemandedBitsAnalysis::run`（:646） |
| 分析头文件 | `llvm/include/llvm/Analysis/DemandedBits.h`（`class DemandedBits` :41、`getDemandedBits` :55/:58、`isInstructionDead` :61、`isUseDead` :64、`DemandedBitsAnalysis` :104、`DemandedBitsPrinterPass` :119） |
| 位代数库 | `llvm/include/llvm/Support/KnownBits.h`（`APInt Zero; APInt One;` :25-26、`isUnknown()` :64）、`llvm/lib/Support/KnownBits.cpp` |
| 打印 pass | `FUNCTION_PASS("print<demanded-bits>", DemandedBitsPrinterPass(...))`（`llvm/lib/Passes/PassRegistry.def`，见 `value-tracking.md` §2.1） |
| 回归测试 | `llvm/test/Transforms/BDCE/`（如 `basic.ll`，已核实存在于 release/23.x） |

### 2.2 核心算法与关键数据结构

**`DemandedBits`**（`llvm/include/llvm/Analysis/DemandedBits.h:41`）成员：

| 成员 | 用途 |
|---|---|
| `DenseMap<Instruction*, APInt> AliveBits` | 每条整数指令结果的活位掩码 |
| `SmallSetVector<Instruction*, 16> Worklist` | 反向传播工作表（`performAnalysis`，`DemandedBits.cpp:359`） |
| `SmallPtrSet<Instruction*, 16> Visited` | 已访问（非整数或全 1 槽位）集合；`isInstructionDead` 依赖它 |
| `DenseMap<Use*, bool> DeadUses` | 活位为 0 的槽位缓存（`isUseDead`，:516） |
| `AssumptionCache &AC`、`DominatorTree &DT` | KnownBits 与支配过滤（`DemandedBitsAnalysis::run`，:646） |

**`determineLiveOperandBits`**（`DemandedBits.cpp:52`）按 opcode 的规则集（bcc 相关子集）：

| opcode | 规则 | 源码 |
|---|---|---|
| `add`/`sub` | 活位是掩码时操作数活位 = 同掩码；否则按进位链传播（`determineLiveOperandBitsAdd` :625 / `...Sub` :633） | :175/:183 |
| `mul` | 操作数只需供给结果的最高活位以下（低位积） | :191 |
| `shl`/`lshr`/`ashr` | 移位量常量 → 活位平移；`nsw/nuw/exact` 标志恢复被移出位的活跃性 | :197/:225/:257 |
| `and` | 活位 ⊕ 用另一操作数的 Known Zero 削减（已知 0 的位不传递） | :297 |
| `or` | 对偶：用 Known One 削减 | :310 |
| `xor`/`phi` | 活位原样传递 | :323-324 |
| `trunc`/`zext`/`sext` | 活位按宽度重映射；sext 高位活 ⇒ 保留符号位 | :327-333 |
| `call` 及其余 | 操作数全活（默认） | :52 switch default |

**`clearAssumptionsOfUsers`**（`BDCE.cpp:44`）：位级化简后，下游使用者不再能依赖的
`nsw/nuw/exact` 标志（及元数据）被主动清除，防止死位传播破坏 flag 承诺。bcc 无标志，无需
此函数（§3.2 取舍 (3)）。改写指令在扫描中入删除表，最后**逆向** `dropAllReferences`
（:196-198）再正向 `eraseFromParent`（:200-203）——链式死指令的删除顺序安全。

### 2.3 执行流程

```
BDCEPass::run(F, AM)                                   # BDCE.cpp:205
  DB = AM.getResult<DemandedBitsAnalysis>(F)           # 唯一分析请求（惰性触发迭代）
  if (!bitTrackingDCE(F, DB)) return all()
  PA.preserveSet<CFGAnalyses>()                        # CFG 没动；其余分析失效

performAnalysis()                                      # DemandedBits.cpp:359（首次查询时执行）
  种子 = { isAlwaysLive(I) }（terminator | EHPad | mayHaveSideEffects，:33）
  整数种子 → AliveBits[I] = 0 入工作表；非整数种子的整数操作数 → AliveBits = 全 1，入队
  while 工作表: 每个操作数槽位 determineLiveOperandBits → 并入 AliveBits[操作数指令]，变大则再入队

bitTrackingDCE(F, DB)                                  # BDCE.cpp:96，单遍
  for I in instructions(F):
    if I.mayHaveSideEffects() && I.use_empty(): continue   # DCE 的对象，跳过
    T1: DB.isInstructionDead(I) ||
        (I 整数 && getDemandedBits(I).isZero() && wouldInstructionBeTriviallyDead(I))
        → Worklist.push(I)
    T2: sext 且 Demanded.countl_zero() >= (dst_bits - src_bits)
        → clearAssumptionsOfUsers; RAUW(zext); NumSExt2ZExt++
    T3: BO 且操作数 1 是常量掩码且 !Demanded.isAllOnes()
        → Or/Xor: !intersects；And: isSubsetOf；命中则 RAUW(操作数 0); NumSimplified++
    T4: 整数槽位 DB.isUseDead(U) → clearAssumptions; U.set(0); NumSimplified++
  逆向 dropAllReferences → 正向 eraseFromParent
```

### 2.4 依赖的 Analysis Pass 与 Transformation Pass

| 依赖 | 注册名（`llvm/lib/Passes/PassRegistry.def`） | 用途 |
|---|---|---|
| `DemandedBitsAnalysis` | `FUNCTION_ANALYSIS("demanded-bits", DemandedBitsAnalysis())` | 唯一分析请求（`BDCE.cpp:206`） |
| `AssumptionCacheAnalysis`（经由 demanded-bits） | `assumptions` | KnownBits 的 assume 线索（bcc 无，`value-tracking.md` §3.2 (5)） |
| `DominatorTreeAnalysis`（经由 demanded-bits） | `domtree` | phi 入口支配过滤 |
| `wouldInstructionBeTriviallyDead` | `llvm/include/llvm/Transforms/Utils/Local.h` | T1 的"可平凡删除"判定（bcc：`dead-code-elimination-dce.md` 的 `IsInstructionTriviallyDead`） |

消费 bdce 的：无（bdce 是叶子消费者）；它的输出（位级干净的 IR）服务于随后的
`instcombine` 与后端。

### 2.5 在 Pass Pipeline 中的位置

`opt -O<n> -print-pipeline-passes` 实测（`/tmp/optdoc/pipelines/{O1,O2,O3}.txt`）：

| 级别 | 是否运行 | 位置（管线文本片段） |
|---|---|---|
| `-O0` | 否 | 管线中无 `bdce` |
| `-O1` | 是，1 次 | `function(… sroa<modify-cfg>, memcpyopt, sccp, bdce, instcombine<max-iterations=1;no-verify-fixpoint> …)`（O1.txt 第 46 个元素） |
| `-O2` | 是，1 次 | `function(… mldst-motion<no-split-footer-bb>, gvn<>, sccp, bdce, instcombine<…> …)`（O2.txt 第 57 个元素） |
| `-O3` | 同 O2 | O3.txt 第 59 个元素 |
| `-Os`/`-Oz` | 同 `-O2` | LLVM 23 的 `opt` 已移除 `-Os/-Oz`；clang 用 `optsize`/`minsize` 属性驱动 O2 管线（`optimizer-architecture.md` §2.3） |

**为什么在 sccp 之后**：sccp 把值替换为常量后，原先为"计算活位"存在的位运算可能只剩死位；
bdce 在此收尾，`instcombine<max-iterations=1>` 再做最后一轮基于值的化简。bcc 的目标管线
（`optimizer-architecture.md` §6.2/§6.3）保持同样的相对顺序。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本 pass 中的角色 |
|---|---|---|
| `Opcode` 枚举（`kAnd/kOr/kXor/kShl/kSExt/kZExt/…`）与 `Instruction::GetOpcode()` | `include/bcc/ir/instruction.hh:15-64, 74` | T1–T3 的 opcode 分派 |
| `BinaryOperator::GetLHS()/GetRHS()` | `instruction.hh:205-218` | T3 的操作数访问 |
| `CastInst::GetOperandValue()` | `instruction.hh:253-264` | T2 的 `sext` 源操作数 |
| `ConstantInt::GetValue()` | `include/bcc/ir/value.hh:104-121` | T3 的掩码常量 |
| `IRContext::GetInt(type, value)` 常量唯一化 | `include/bcc/ir/ir_context.hh:64-68` | T4 改写为 0 时取常量（指针相等即值相等） |
| `PhiNode::GetNumIncoming()/GetIncomingValue()` | `include/bcc/ir/instruction.hh:339-355` | `phi` 规则（活位原样传递） |
| gtest 穷举框架与参考求值器 | `testing-and-verification.md` §3.4 | `DetermineLiveOperandBits` 规则的 i8 穷举（§7.3） |

**需要新增（提案；接口以引用文档为准，均为并行撰写中的契约）**：

| 需要 | 由谁提供 | 状态 |
|---|---|---|
| use 链表、`Value::uses()`/`UseEmpty()`、`Use::GetOperandIndex()` | `ir-mutation-foundation.md` §4.1–4.2 | 提案（本 pass 的种子收集/传播/槽位改写全部依赖） |
| `ReplaceAllUsesWith`、`SetOperand`、`DropAllReferences`、`EraseInstruction` | `ir-mutation-foundation.md` §4.2–4.4 | 提案 |
| `DemandedBitsAnalysis`（`kName = "demanded-bits"`）→ `DemandedBitsResult`（`GetDemandedBits`/`IsInstructionDead`/`IsUseDead`） | `value-tracking.md` §4 | 提案——**接口以 `infra/value-tracking.md` §4 为准** |
| `KnownBits` 位代数（`ComputeForAnd` 等，无 nsw 分支） | `value-tracking.md` §4.1 | 提案 |
| `IsInstructionTriviallyDead` / 死指令判定原语 | `dead-code-elimination-dce.md` §4 | 提案——**接口以该文档 §4 为准**（另一代理并行撰写） |
| `DominatorTree`（DemandedBits 的 phi 过滤） | `cfg-and-dominator-analysis.md` | 提案 |
| pass 骨架、`STATISTIC`、remark | `pass-manager.md`、`observability.md` | 提案 |
| `bcc_opt → bcc_support` 链接依赖（`APInt`） | `value-tracking.md` §5 已列 | 提案（`src/CMakeLists.txt` 的 `target_link_libraries` 行） |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 向量/DemandedElts | `isIntOrIntVectorTy`、`getScalarSizeInBits` | 只支持 `i1/i8/i16/i32/i64`（F19），接口按标量设计 | 无向量（F15） |
| `clearAssumptionsOfUsers` | 位级化简后清除下游 `nsw/nuw/exact` 与元数据 | **不做**（无标志/无元数据，F13/F15）；预留 `DropWrapFlags` 调用点注释，`ir-extensions-roadmap.md` §3.4 落地时补 | R2：当前不可能有"死位传播破坏标志承诺"的实例 |
| T1 的第二分支 | `DB.getDemandedBits(I).isZero() && wouldInstructionBeTriviallyDead(I)` | 同构，`IsInstructionTriviallyDead` 引 `dead-code-elimination-dce.md` | 判定原语单一事实来源（BRIEF §8 分工） |
| T4 的改写值 | `U.set(ConstantInt::get(..., 0))`（注释：理论上可用 `freeze poison`） | `use.Set(ctx.GetInt(type, 0))` | bcc 无 poison（F15）；用 0 与 LLVM 的实际选择一致，且 0 ∈ undef 的值域（R5） |
| 种子集合 | `mayHaveSideEffects()` 判 store/call；volatile load 因 `mayWriteToMemory` 为真而是种子 | **所有 `load` 一律按种子处理**（在 `ir-extensions-roadmap.md` §3.2 落地前，`LoadInst` 无 `IsVolatile()`，保守等价于"都可能是 volatile"）；store/call/terminator 同 LLVM | R1：宁可漏删不可误删；代价是整数 load 不被 bdce 删除（本属 DCE 职责） |
| `phi` 规则 | 与 `xor` 同（`DemandedBits.cpp:323-324`），操作数全活 | 相同；`PhiNode` 是 bcc 唯一的值汇合指令（F14 无 select） | — |
| select 规则 | `OperandNo != 0 → AB = AOut`（`DemandedBits.cpp:343`） | 无此指令；接口预留注释 | F14 |
| 不可达块 | `instructions(F)` 遍历含不可达块；`ret` 是种子，死块链照常被位级分析覆盖 | 相同：遍历 `f.GetBlocks()` 全部块（R4，F11 的匿名块/`sw.body`） | 与 LLVM 行为一致，测试覆盖（§7.1 T9） |
| 统计量 | `NumRemoved`/`NumSimplified`/`NumSExt2ZExt`（`BDCE.cpp:36-41`） | 同名三个 + `NumUseDead`（T4 单列，LLVM 并入 NumSimplified） | 观测粒度（`observability.md` §4.5 义务） |
| remark | LLVM bdce 无 remark | `TrivializedOrMask`（T3 命中）与 `NotRun`（mem2reg 未先行时全函数零改动）各一条 | `observability.md` §1.1 的"没触发为什么" |

### 3.3 算法流程

```
BDCEPass::Run(f, fam):
  1. db = fam.GetResult<DemandedBitsAnalysis>(f)        # value-tracking.md §4
  2. changed = BitTrackingDCE(f, db, ctx)
  3. return changed ? None().PreserveSet<CFGAnalyses>() : All()
     # CFG 未动：domtree/loopinfo 仍有效；但 IR 变了 → demanded-bits/AA/MemorySSA 失效
     #（与 LLVM BDCEPass::run 的保留集一致，BDCE.cpp:209-212）

BitTrackingDCE(f, db, ctx):
  worklist = []
  for inst in f 的全部块的全部指令（含不可达块）:
      if IsAlwaysLive(inst): continue                   # terminator/load/store/call → 种子，永不删
      if inst.UseEmpty() && IsInstructionTriviallyDead(inst):
          worklist.push(inst); ++NumRemoved; changed = true; continue       # T1（use 空快路径）
      if inst 是整数指令 && db.IsInstructionDead(inst):
          worklist.push(inst); ++NumRemoved; changed = true; continue       # T1（位级死）
      if inst 是 kSExt:
          demanded = db.GetDemandedBits(inst)
          src_bits = inst->GetOperandValue()->GetType() 宽度
          if demanded 的前导 0 个数 >= (结果宽度 - src_bits):
              MarkUsersAssumptionsDropped(inst)            # bcc: no-op，占位注释指向 ir-extensions §3.4
              inst->ReplaceAllUsesWith(CreateZExt(inst->GetOperandValue(), inst->GetType()))
              删除 inst；++NumSExt2ZExt; changed = true; continue              # T2
      if inst 是 BinaryOperator && GetRHS() 是 ConstantInt:
          demanded = db.GetDemandedBits(inst)
          if !demanded.IsAllOnes():
              mask = GetRHS() 的值
              can = (opcode ∈ {kOr,kXor}) ? !demanded 与 mask 相交
                                          : (opcode == kAnd && demanded ⊆ mask)
              if can && GetLHS() != inst:
                  inst->ReplaceAllUsesWith(GetLHS()); 删除 inst
                  ++NumSimplified; changed = true; continue                    # T3
      for (i, u) in inst 的操作数槽位:                     # use 链表给出槽位序号
          if 操作数是整数 && db.IsUseDead(inst, i):
              inst->SetOperand(i, ctx.GetInt(op_type, 0))
              ++NumSimplified; changed = true                                  # T4
  for inst in reverse(worklist): inst->DropAllReferences()
  for inst in worklist: inst->GetParent()->EraseInstruction(inst)
  return changed
```

与 LLVM 的次序差异：LLVM 在遍历中即时 RAUW/入删除表、统一在最后删除；bcc 相同
（`EraseInstruction` 断言 `UseEmpty()`，`ir-mutation-foundation.md` §3.3 不变量 5）。

### 3.4 关键伪代码

```cpp
// include/bcc/opt/scalar/bdce.hh（新增）
#pragma once
#include "bcc/opt/analysis/demanded_bits.h"   // value-tracking.md §4（接口以该文档为准）
#include "bcc/opt/analysis.hh"

namespace bcc::opt {

/// The pass registered as "bdce" (llvm::BDCEPass).
struct BDCEPass {
  static constexpr std::string_view kName = "bdce";
  static bool IsRequired() { return false; }

  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam);
};

/// Free-function form for tests and for other passes (LLVM: bitTrackingDCE).
/// `ctx` supplies the constant 0 for dead operand slots (T4).
bool BitTrackingDCE(ir::Function& f, const DemandedBitsResult& db,
                    ir::IRContext& ctx);

}  // namespace bcc::opt
```

```cpp
// src/opt/scalar/bdce.cc（核心骨架；统计与 remark 见 §8）
#define DEBUG_TYPE "bdce"
STATISTIC(NumRemoved, "Number of instructions removed (bit-dead)");
STATISTIC(NumSimplified, "Number of instructions trivialized (dead bits)");
STATISTIC(NumSExt2ZExt, "Number of sign extensions converted to zero extension");
STATISTIC(NumUseDead, "Number of operand uses rewritten to zero");

static bool IsAlwaysLive(const ir::Instruction* inst) {
  // terminator 与 store/call：LLVM isAlwaysLive（DemandedBits.cpp:33）。
  // load 一律按 always-live 处理：volatile 标志落地前无法排除 volatile（红线 R1）。
  return inst->IsTerminator() || inst->GetOpcode() == ir::Opcode::kStore ||
         inst->GetOpcode() == ir::Opcode::kCall ||
         inst->GetOpcode() == ir::Opcode::kLoad;
}

static bool IsIntegerScalar(const ir::Type* t) {
  const auto* it = t->As<ir::IntegerType>();
  return it && it->GetBits() <= 64;              // F19：i1/i8/i16/i32/i64
}

bool opt::BitTrackingDCE(ir::Function& f, const DemandedBitsResult& db,
                         ir::IRContext& ctx) {
  bool changed = false;
  std::vector<ir::Instruction*> dead;
  for (ir::BasicBlock* bb : f.GetBlocks()) {
    for (ir::Instruction* inst : bb->GetInstructions()) {   // 改为可变遍历（ir-mutation §4.4）
      if (IsAlwaysLive(inst)) continue;
      // T1：位级死（use 空的情形交给 dce；这里仍按 LLVM 双条件处理）
      if (db.IsInstructionDead(inst) ||
          (IsIntegerScalar(inst->GetType()) && db.GetDemandedBits(inst).IsZero() &&
           IsInstructionTriviallyDead(inst))) {          // dead-code-elimination-dce.md §4
        dead.push_back(inst); ++NumRemoved; changed = true;
        continue;
      }
      // T2：sext 扩展位全死 → zext
      if (auto* sext = inst->As<ir::CastInst>();
          sext && inst->GetOpcode() == ir::Opcode::kSExt) {
        const APInt demanded = db.GetDemandedBits(inst);
        const unsigned src_bits = WidthOf(sext->GetOperandValue()->GetType());
        if (demanded.CountLeadingZeros() >= inst->GetType() 宽度 - src_bits) {
          ir::Value* zext = /* IRBuilder 在 inst 位置创建 kZExt（同一 dest type）*/;
          inst->ReplaceAllUsesWith(zext);
          dead.push_back(inst); ++NumSExt2ZExt; changed = true;
          continue;
        }
      }
      // T3：掩码与活位不相交的 or/xor、活位 ⊆ 掩码的 and → 操作数 0
      if (auto* bo = inst->As<ir::BinaryOperator>()) {
        const auto* mask = bo->GetRHS()->As<ir::ConstantInt>();
        if (mask && !db.GetDemandedBits(inst).IsAllOnes()) {
          const APInt demanded = db.GetDemandedBits(inst);
          const APInt m(/*宽度*/, mask->GetValue());
          bool can = false;
          switch (bo->GetOpcode()) {
            case ir::Opcode::kOr: case ir::Opcode::kXor:
              can = !demanded.Intersects(m); break;
            case ir::Opcode::kAnd:
              can = demanded.IsSubsetOf(m); break;
            default: break;
          }
          if (can && bo->GetLHS() != bo) {           // 自引用保护（BDCE.cpp:156）
            bo->ReplaceAllUsesWith(bo->GetLHS());
            dead.push_back(bo); ++NumSimplified; changed = true;
            continue;
          }
        }
      }
      // T4：死槽位 → 0
      for (unsigned i = 0; i < inst->GetNumOperands(); ++i) {
        const ir::Value* op = inst->GetOperand(i);
        if (IsIntegerScalar(op->GetType()) && db.IsUseDead(inst, i)) {
          inst->SetOperand(i, ctx.GetInt(ir 整数类型, 0));
          ++NumUseDead; ++NumSimplified; changed = true;
        }
      }
    }
  }
  for (auto it = dead.rbegin(); it != dead.rend(); ++it) (*it)->DropAllReferences();
  for (ir::Instruction* inst : dead) inst->GetParent()->EraseInstruction(inst);
  return changed;
}
```

（`As<ir::CastInst>()`/`As<ir::BinaryOperator>()`、`IntegerType::GetBits()` 为
`include/bcc/ir/value.hh:49-56` 与 `include/bcc/ir/type.hh:65` 的现有形态；
`APInt` 的 `CountLeadingZeros/Intersects/IsSubsetOf` 语义见
`include/bcc/support/apint.hh:26` 与 `value-tracking.md` §3.1 的用法。）

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | **位级 soundness**（`DetermineLiveOperandBits` 规则算错 → 活位被高估 → 误删） | 规则不在本文重新发明：全部引 `value-tracking.md`，其 §7 用 i8 穷举做主防线；bdce 的单元测试只验证"调用接口 + 四类触发"，不重复验证规则 |
| E2 | **R1 volatile**：死位链上的 volatile load | 种子规则把所有 `load` 视为 always-live（§3.2 (4)）；`ir-extensions-roadmap.md` §3.2 落地后改为 `IsVolatile()` 判定 + 测试 T12 启用 |
| E3 | **R2 无 nsw**：LLVM 的 shl 活位规则有 `hasNoSignedWrap/hasNoUnsignedWrap` 分支（`DemandedBits.cpp:202-208`） | `value-tracking.md` 已规定 `has_nsw = false` 死参数；bdce 不做任何依赖标志的改写；`clearAssumptionsOfUsers` 的等价物留注释占位 |
| E4 | **R5 undef**：`undef` 操作数被改写为 0 | 合法（0 是 undef 的合法取值）；ComputeKnownBits 对 undef 返回 Unknown，不会放大化简 |
| E5 | **R4 不可达块**（F11 的 `6:`/`sw.body`）：其中指令参与位级分析，`ret` 种子照常传播 | 与 LLVM 一致地遍历全部块；不可达块中的死位指令同样被删——删除后块内只剩 terminator，块本身留给 SimplifyCFG |
| E6 | **T3 的自引用**（`%a = or i32 %a, 16` 不可能出现，但 `phi` 环可构造间接环） | 保留 LLVM 的 `BO != BO->getOperand(0)` 检查；RAUW 之前先判 |
| E7 | **删除顺序**：链式死指令（A→B→C 都位级死） | 逆向 `DropAllReferences` + 正向 `EraseInstruction`（LLVM 同构，`BDCE.cpp:196-203`）；`-verify-each` 兜底 |
| E8 | **i1 的特殊语义**：`icmp` 结果参与位级跟踪（`and i1`、`xor i1 b, true`——bcc `!` 的形态） | 合法：i1 是 1 位整数；`xor i1 b, true` 的活位为 1 时操作数全活，不会被改写（`true` 掩码与活位相交） |
| E9 | **FP（R3）**：`fadd/fsub/fmul/fdiv` 与 6 个 `fcmp` 谓词的值一律不参与 | `IsIntegerScalar` 挡住；FP 指令的槽位不满足 `IsUseDead`（LLVM：非整数 use 恒活） |
| E10 | **调用（R6）**：call 结果的活位按全活处理 | `DemandedBits` 对 call 的 default 分支（`DemandedBits.cpp:52` default）；将来 `call-graph-and-function-attributes.md` 的属性落地后可对 `readnone` 返回值放宽——不在本期 |

**风险**：最大风险是 T3/T4 对"部分活"指令的改写在 phi 汇合处与循环归纳变量上的交互
（活位是全函数不动点，循环内的死位可能经由 phi 汇出循环）。对策：DemandedBits 的不动点
性质保证正确性；差分执行（§7.3）与 `-verify-each` 兜底。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

无新增 IR 数据结构；全部复用：

- `DemandedBitsResult`（`value-tracking.md` §4：`GetDemandedBits(inst)` 返回 `bcc::APInt`、
  `IsInstructionDead(inst)`、`IsUseDead(user, operand_index)`）；
- `KnownBits`（`value-tracking.md` §4.1）——bdce 只经 `DemandedBitsResult` 间接使用；
- `bcc::APInt`（`include/bcc/support/apint.hh:26`）的位谓词
  （`IsZero`/`IsAllOnes`/`CountLeadingZeros` 及位集运算）。

### 4.2 Pass 与内部类定义

见 §3.4：`BDCEPass`（`kName = "bdce"`）与自由函数 `BitTrackingDCE`。
内部辅助（文件局部，`src/opt/scalar/bdce.cc`）：

```cpp
namespace {
/// LLVM DemandedBits.cpp:33 的 isAlwaysLive 的 bcc 版（R1 保守条款：load 全算种子）。
bool IsAlwaysLive(const ir::Instruction* inst);
/// 整数标量判定（F19）；i1 也是整数。
bool IsIntegerScalar(const ir::Type* t);
/// T2 用：在 inst 的位置创建 zext（ir-mutation-foundation.md §4.6 的 SetInsertPoint）。
ir::CastInst* BuildZExtAt(ir::BasicBlock* bb, size_t index, ir::IRBuilder& b,
                          ir::CastInst* sext);
}  // namespace
```

不需要 `BDCEState` 类：算法是一次遍历 + 一个删除表，状态量低于 mem2reg/SROA。

### 4.3 所有权、生命周期、模块依赖与调用关系

- `BDCEPass` 无状态（跨单元只带 `kName`）；`BitTrackingDCE` 是栈对象。
- 新建的 `zext` 指令所有权立即转移给所在块（`ir-mutation-foundation.md` §4.4 的
  `InsertBefore`）；被删指令经 `EraseInstruction` 由块析构，删除前保证 `UseEmpty()`
  （RAUW/DropAllReferences 先行）。
- 库依赖：`bcc_opt` → `bcc_ir` + `bcc_support`（`APInt`；`value-tracking.md` §5 的
  `target_link_libraries(bcc_opt PUBLIC bcc_ir bcc_support)` 行已涵盖，本 pass 不新增依赖行）。
- 调用关系：`PassManager` → `BDCEPass::Run` → `fam.GetResult<DemandedBitsAnalysis>(f)`
  → `BitTrackingDCE` → `Value::ReplaceAllUsesWith` / `Instruction::SetOperand` /
  `BasicBlock::EraseInstruction`；`BitTrackingDCE` 亦被 `dce` 文档定义的
  `EraseInstruction` 原语的宿主（ADCE/DCE）在管线中作为**前序**调用，无反向依赖。

### 4.4 关键 API 使用示例

```cpp
// 单元测试：绕过管线直接调用算法对象
TEST_F(OptTest, BdceFreeFunction) {
  Lower("int f(int a) { int t = a | 16; return t & 1; }");
  Run("function(mem2reg)");
  ir::Function& f = *module().GetFunction("f");
  const auto& db = RunAnalysis<DemandedBitsAnalysis>(f);   // 夹具辅助（testing §4.1）
  bool changed = opt::BitTrackingDCE(f, db, module().GetContext());
  EXPECT_TRUE(changed);
  EXPECT_TRUE(Contains(IR("f"), "and i32 %a, 1"));          // %or 已被 %a 替换
  EXPECT_EQ(Count(IR("f"), "or i32"), 0u);
}
```

```cpp
// 管线内（pass_registry.cc 的注册行，配合 -passes='function(mem2reg,bdce)'）
registry.RegisterFunctionPass("bdce", MakeFunctionPass<BDCEPass>());
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/scalar/bdce.hh` | 新增 | `BDCEPass`、`BitTrackingDCE` 声明 | pass 头文件 |
| `src/opt/scalar/bdce.cc` | 新增 | 四类改写 + `STATISTIC` + remark | 实现 |
| `src/opt/pass_registry.cc` | 修改：追加 `registry.RegisterFunctionPass("bdce", MakeFunctionPass<BDCEPass>());` | 注册 | 文本管线可选中 |
| `src/opt/pipeline.cc` | 修改：O1/O2/O3 的函数化简段在 `sccp` 之后插入 `bdce`（与 §2.5 顺序一致） | 默认管线 | 级别归属 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入 `opt/scalar/bdce.cc` | 构建 | — |
| `tests/unittest/opt/bdce_test.cc` | 新增 | §7.2 用例 | 验证 |
| `tests/regression/opt/bdce/or-mask.c` + `or-mask.check` 等 | 新增 | §7.4 | 回归 |
| `tests/CMakeLists.txt` | 修改：`bdce_test` 加入 `bcc_opt_test`；`add_subdirectory` 已含 opt 回归目录 | 接入 | — |

**不修改**：`src/ir/*`、`src/codegen/*`（所需 API 由 `ir-mutation-foundation.md` 与
`value-tracking.md` 提供）；`include/bcc/opt/analysis/demanded_bits.h` 归
`value-tracking.md` 的文件清单，本文不重复列出（避免两文档同改一文件）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 单独运行（新 PM 语法；bdce 是函数 pass，自动包裹为 function(bdce)）
opt -S -passes='function(mem2reg,bdce)' -o after.ll before.ll

# 看分析结果（本文 §1.3(b1) 的实测输出）
opt -S -passes='function(mem2reg,print<demanded-bits>)' -disable-output before.ll

# 观察 bdce 前后 IR（-print-before/-after 用类名 BDCEPass，见 observability.md §1.3）
opt -passes='function(mem2reg,bdce)' -print-before=BDCEPass -print-after=BDCEPass \
    -disable-output before.ll

# 在默认管线中的位置（复现命令）
opt -O2 -print-pipeline-passes -disable-output before.ll | tr ',' '\n' | grep -n bdce
```

clang 没有单独控制 bdce 的选项；`-O1` 及以上生效。

### 6.2 与优化级别的关系

| 级别 | 是否运行 | 复现 |
|---|---|---|
| `-O0` | 否 | `tr ',' '\n' < /tmp/optdoc/pipelines/O0.txt \| grep -c bdce` → `0` |
| `-O1` | 是 | `tr ',' '\n' < /tmp/optdoc/pipelines/O1.txt \| grep -n bdce` → `46:bdce` |
| `-O2` | 是 | `tr ',' '\n' < /tmp/optdoc/pipelines/O2.txt \| grep -n bdce` → `57:bdce` |
| `-O3` | 是 | `tr ',' '\n' < /tmp/optdoc/pipelines/O3.txt \| grep -n bdce` → `59:bdce` |
| `-Os`/`-Oz` | 同 `-O2`（clang 属性驱动） | — |

**bcc 结论：级别 O1+**（`optimizer-architecture.md` §6.2 的 `default<O1>` 已含
`function(instsimplify, sccp, bdce, dce, …)`；O2/O3 保持 sccp→bdce→instcombine 顺序）。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 单独运行 | `cc_dump -emit-ir -passes='function(mem2reg,bdce)' t.c` |
| 与位级分析联动 | `cc_dump -emit-ir -passes='function(mem2reg,print<demanded-bits>,bdce)' t.c` |
| 默认管线 | `cc_dump -emit-ir -O1 t.c`（O1+ 自动包含） |
| 禁用 | `cc_dump -emit-ir -O1 -disable-bdce t.c` |
| 查看统计 | `cc_dump -emit-ir -O1 -stats t.c 2>&1 >/dev/null \| grep bdce` |
| 未触发原因 | `cc_dump -emit-ir -passes='function(mem2reg,bdce)' -pass-remarks-analysis=bdce t.c` |

调节选项：无阈值类参数（判定是精确的）；唯一开关 `-disable-bdce`。
归属：**独立 pass**（可单独 `-passes=bdce` 运行；对 alloca 形态是安全 no-op）。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 输入要点 | 预期 |
|---|---|---|---|---|
| T1 | 掩码不相交的 `or` | 正常 | `int f(int a){int t=a\|16; return t&1;}` | `%or` 被替换删除；`and i32 %a, 1` 保留（§1.3 实测） |
| T2 | `sext` 扩展位死 | 正常 | `int f(signed char c){int w=c; return w&255;}` | `sext` → `zext`；`NumSExt2ZExt == 1` |
| T3 | 掩码 ⊇ 活位的 `and` | 正常 | `unsigned f(unsigned a){unsigned t=a&15; return t;}`（经参数直传） | `and` 被替换为 `%a`（活位 ⊆ 15） |
| T4 | 死槽位 → 0 | 正常 | `and` 一侧已知 0 的构造（`(a&0xF0) & 0x0F`） | 死槽位改写为 `0`；`NumUseDead` 计数 |
| T5 | 位级整链死 | 正常 | `(x*4)&3` | `mul` 活位 0 → 删除链 |
| T6 | 不满足：掩码 ⊉ 活位 | 不触发 | `int f(int a){int t=a\|16; return t;}` | `%or` 保留（活位全体，掩码 16 只盖 1 位） |
| T7 | 不满足：store/call/load 种子 | 不触发 | 任何 alloca 形态函数 / `g()` 调用链 | bdce 零改动（§1.3(b3) 实测） |
| T8 | FP 不参与（R3） | 边界 | `double f(double a){return a*2.0;}` | 零改动；`NumRemoved == 0` |
| T9 | 不可达块（R4） | 边界 | `int f(int a){return a; a=a\|16; return a&1;}`（bcc 发射匿名死块） | 死块内位级死指令同样被删；Verifier 过 |
| T10 | phi 汇合（R4） | 边界 | `int f(int c,int a){int t=c?a:a\|16; return t&1;}` | 汇合 phi 的活位为 1；`or` 仍被替换（活位经 phi 传播到 or） |
| T11 | undef 操作数（R5） | 边界 | 手搭 IR：`and i32 undef, 15` 只用低位 | 死槽位 → 0；Verifier 过 |
| T12 | volatile 链（R1，错误场景） | 错误场景 | `volatile int x; int f(){int t=x\|16; return t&1;}` | **标志落地前**：`x` 的 load 是种子，整链保留（用例断言 IR 不变）；落地后：仍不删 load，仅删除/替换死位运算——用例两种形态都断言"无 `load volatile` 被删除" |
| T13 | 除法/移位边界（R2） | 边界 | `int f(int a){return (a>>30)&3;}`（bcc `g` 的形态） | `ashr` 活位 = 0x3<<30；无标志依赖的改写；与 LLVM 实测一致 |
| T14 | IR 无变化返回值 | 不触发 | `void f(void){}` | `Run` 返回 `false`；保留集 `All()` |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/bdce_test.cc
#include "bcc/opt/scalar/bdce.hh"
#include "opt_test.hh"
#include "gtest/gtest.h"

namespace bcc {

TEST_F(OptTest, Bdce RemovesMaskDisjointOr) {
  Lower("int f(int a) { int t = a | 16; return t & 1; }");
  EXPECT_TRUE(Run("function(mem2reg,bdce)"));
  std::string ir = IR("f");
  EXPECT_EQ(Count(ir, "or i32"), 0u);
  EXPECT_TRUE(Contains(ir, "and i32 %a, 1"));       // §1.3(b2) 实测事实
  EXPECT_TRUE(Contains(Remarks(), [](const opt::Remark& r) {
    return r.pass_name == "bdce" && r.remark_name == "OrMaskTrivialized";
  }));
}

TEST_F(OptTest, Bdce DowngradesSextToZext) {
  Lower("int f(signed char c) { int w = c; return w & 255; }");
  EXPECT_TRUE(Run("function(mem2reg,bdce)"));
  std::string ir = IR("f");
  EXPECT_TRUE(Contains(ir, "zext i8 %c to i32"));
  EXPECT_FALSE(Contains(ir, "sext i8"));
}

TEST_F(OptTest, Bdce NoopOnAllocaForm) {
  Lower("int f(int a) { int t = a | 16; return t & 1; }");
  std::string before = IR();
  EXPECT_FALSE(Run("bdce"));                        // 无 mem2reg → 种子把位标活
  EXPECT_EQ(IR(), before);
}

TEST_F(OptTest, Bdce KeepsInsufficientMask) {
  Lower("int f(int a) { int t = a | 16; return t; }");
  EXPECT_FALSE(Run("function(mem2reg,bdce)"));      // T6 负例
  EXPECT_TRUE(Contains(IR("f"), "or i32 %a, 16"));
}

TEST_F(OptTest, Bdce NoChangeReturnsAllPreserved) {
  Lower("void f(void) { }");
  EXPECT_FALSE(Run("function(mem2reg,bdce)"));
}
}  // namespace bcc
```

（`Contains/Count` 与 remark 捕获由 `OptTest` 夹具提供，`testing-and-verification.md` §4.1；
上面第三个断言的谓词写法在实现时展开为 `Remarks()` 线性扫描，与范例文档 §7.2 同构。）

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier + `-verify-each` | `OptTest::Run` 在管线前后跑 `ir::VerifyModule`（`testing-and-verification.md` §4.1）；T4 的槽位改写由"操作数类型一致"校验兜底 |
| 穷举（主防线之一） | T3/T4 的 and/or/xor 掩码规则：i8 全空间 256×256 穷举——对每个 (a, mask) 断言 `demanded ⊆ mask ⇒ (a OP mask) & demanded == a & demanded`（`testing-and-verification.md` §3.4 第 3 道防线）；规则本体已由 `value-tracking.md` 穷举，这里穷举的是 **bdce 的改写等价性** |
| LLVM 交叉对照 | 同一 bcc `-O0` IR 喂 `opt -passes='function(mem2reg,bdce)'`，比较删除集合与改写类别（§1.3(b2) 为基准；调试辅助） |
| 差分执行 | `tests/differential/opt_diff_test.sh`：`-O0` vs `-O1`，语料含位操作/位域/符号扩展用例 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/bdce_test.cc                          # §7.2，加入 bcc_opt_test
tests/regression/opt/bdce/or-mask.c|.check               # RUN: -passes=function(mem2reg,bdce)
tests/regression/opt/bdce/sext-zext.c|.check
tests/regression/opt/bdce/insufficient-mask.c|.check     # 负例：IR 不变
tests/regression/opt/bdce/dead-chain.c|.check            # RUN 断言 NumRemoved（stats.check 形态）
tests/differential/corpus/bdce_*.c                       # 3 个可执行小程序（位掩码/位域）
```

`or-mask.check` 示例：

```
CHECK-LABEL: define i32 @f(
CHECK-NOT: or i32
CHECK: and i32 %a, 1
```

全部经 `gtest_discover_tests` 进 ctest（前置：`testing-and-verification.md` V0/V2）。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/scalar/bdce.cc`；前三个与 LLVM 同名，`BDCE.cpp:36-41`）：

| 统计量 | 含义 |
|---|---|
| `bdce-NumRemoved` | 位级死而删除的指令数 |
| `bdce-NumSimplified` | 掩码化简（T3）与死槽位改写（T4）次数 |
| `bdce-NumSExt2ZExt` | `sext` → `zext` 数 |
| `bdce-NumUseDead`（bcc 新增） | T4 改写为 0 的槽位数（LLVM 并入 NumSimplified） |

**Remark**：

| 名 | 类别 | 触发 |
|---|---|---|
| `OrMaskTrivialized` | Passed | T3 命中（含 opcode 与掩码值） |
| `SextDowngraded` | Passed | T2 命中 |
| `NotApplicable` | Analysis | 全函数零改动时的原因："all demanded bits live（先跑 mem2reg）" |

**命令与预期输出**（目标形态，格式即验收标准）：

```sh
$ cc_dump -emit-ir -passes='function(mem2reg,bdce)' -stats /tmp/optdoc/samples/mask.c 2>&1 >/dev/null | grep -E 'bdce|InstrDelta'
bdce-NumRemoved       1   Number of instructions removed (bit-dead)
bdce-NumSimplified    1   Number of instructions trivialized (dead bits)
bdce-NumSExt2ZExt     1   Number of sign extensions converted to zero extension
bdce-NumUseDead       0   Number of operand uses rewritten to zero
bdce      InstrDelta   -1   (before 12, after 11)

$ cc_dump -emit-ir -passes='function(mem2reg,bdce)' -pass-remarks=bdce /tmp/optdoc/samples/mask.c 2>&1 >/dev/null
remark: bdce: function 'f': or with mask 16 trivialized (only bit 0 demanded)
remark: bdce: function 'f': sext i8→i32 downgraded to zext (bits 8-31 dead)
```

**查看改了哪些指令**：

```sh
cc_dump -emit-ir -passes='function(mem2reg,bdce)' -print-before=bdce -print-after=bdce /tmp/optdoc/samples/mask.c 2>dump.txt >/dev/null
cc_dump -emit-ir -O1 -print-changed=diff /tmp/optdoc/samples/mask.c 2>&1 >/dev/null | less
```

对照物：LLVM 侧 `opt -passes='function(mem2reg,bdce)' -print-changed -disable-output`。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| B1 `DemandedBitsAnalysis` 可用 | `value-tracking.md` V1–V6、`ir-mutation-foundation.md` | （复用，无新交付） | `print<demanded-bits>` 对 §1.3(b1) 样例输出与 LLVM 一致 |
| B2 `BitTrackingDCE` 的 T1（位级死删除） | B1、`dead-code-elimination-dce.md` §4、use 链表 | `bdce.cc` 删除路径 | §7.1 T5、T7；`NumRemoved` 计数正确 |
| B3 T3（掩码化简）+ 穷举等价测试 | B2 | `or/xor/and` 三分支 | §7.1 T1、T3、T6；256×256 穷举 soundness 全过 |
| B4 T2（sext→zext）与 T4（死槽位→0） | B2 | 两处改写 | §7.1 T2、T4、T11 |
| B5 pass 包装 + 注册 + 管线接入 | B4、`pipeline-builder-and-cli.md` | `BDCEPass`、注册行、`pipeline.cc` 三处插入 | `-passes='function(mem2reg,bdce)'` 与 `default<O1..O3>` 可用；管线快照更新 |
| B6 统计与 remark | B5、`observability.md` | `STATISTIC`×4、remark×3 | §8 输出格式吻合；`NumUseDead + (NumSimplified 中 T3 次数)` 自洽 |
| B7 回归与差分 | B5、`testing-and-verification.md` V3/V4 | `tests/regression/opt/bdce/`、差分语料 | 回归 100% 通过；`-O0` vs `-O1` 差分一致 |
| B8 volatile 闸门复核 | `ir-extensions-roadmap.md` §3.2 落地后 | T12 用例启用 | 死位链上 volatile load 从未被删除 |

**完成定义**：

1. §7.1 的 T1–T14 全部通过（T12 在 volatile 标志落地前以"IR 不变"形态运行）。
2. 与 LLVM 23.1.8 在 §1.3 样例上的删除集合与改写类别逐条一致（id/编号差异允许）。
3. 每个用例的 Verifier 与 `-verify-each` 全绿；差分执行 100% 一致。
4. §8 的统计与 remark 输出可用且自洽（`InstrDelta` 与 `NumRemoved` 对应）。
5. 默认管线快照：`bdce` 在 O1/O2/O3 出现且位于 `sccp` 之后、`instcombine` 之前
   （`tests/unittest/opt/pipeline_test.cc` 快照断言）。

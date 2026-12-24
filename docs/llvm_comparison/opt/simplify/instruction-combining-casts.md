# 指令合并：类型转换（instcombine：InstCombineCasts 子策略）

> 消除、合并与改写 `trunc/zext/sext/fptrunc/fpext/fptosi/…/ptrtoint/inttoptr` 指令：
> 抵消成对的 cast、把窄类型运算抬进表达式树从而删掉 `trunc`、把 `zext(trunc x)` 改写成一条
> `and`。本文件是宿主 pass `instcombine` 主篇（⏳ `instruction-combining-instcombine.md`，规划未撰写，见总索引 §3） 的 cast 子策略，
> 对应 LLVM `llvm/lib/Transforms/InstCombine/InstCombineCasts.cpp`。
>
> | 项 | 内容 |
> |---|---|
> | 优化名称 | 指令合并：类型转换 |
> | 类别 | B 化简与常量传播（`docs/llvm_comparison/README.md` 分类 B） |
> | LLVM Pass | `instcombine`（`InstCombineCasts.cpp`） |
> | 命令行 | `opt -passes='function(mem2reg,instcombine)'`；clang 无独立开关（随 `-O1` 及以上） |
> | 文档类型 | 宿主 pass 的子策略（只能随宿主 `instcombine` 运行） |
> | 依赖 | `instruction-combining-instcombine`（宿主框架）、`ir-mutation-foundation`（Use/RAUW/替换）、`value-tracking`（KnownBits/SimplifyQuery）、`instruction-simplification-instsimplify`（InstructionSimplify）、`constant-folding`（常量 cast 折叠） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 优化原理（Optimization Overview）

### 1.1 名称、目标与基本原理

**名称**：指令合并——类型转换子策略（cast combining），LLVM 实现
`InstCombinerImpl::visitTrunc/visitZExt/visitSExt/visitFPTrunc/…`（`llvm/lib/Transforms/InstCombine/InstCombineCasts.cpp`）。

**目标**：把 cast 指令消灭或降级为更廉价的指令。三个层级：

1. **抵消**：两个相邻 cast 的复合恰为恒等或一个更简单的 cast 时删掉一个（
   `inttoptr(ptrtoint p) → p`，实测见 §1.3）。
2. **合并进表达式树**：`trunc(x + 1)` 与 `sext(trunc(x + 1))` 中，`+ 1` 可以在窄类型里算
   ——模 2^n 环上加法与截断可交换——于是整棵子树换到窄类型计算，`trunc` 消失（LLVM 的
   `canEvaluateTruncated`）。
3. **改写为位运算**：`zext(trunc x)` 等于 `and x, mask`（一条 `and` 换两条 cast，实测见
   §1.3）。

**适用场景**：bcc `-O0` IR 里 cast 无处不在——C 的隐式整型提升/收窄、`!b` 的 `zext i1`、
指针差值的 `ptrtoint`×2（`src/codegen/codegen_expr_scalar.cc`）。只要代码里有 `char`/
`short`/`_Bool`/显式转换，本子策略就有输入。

### 1.2 触发条件、前置条件与限制

**触发**：宿主 `InstCombiner` 的访问器扫描到 `IsCast()` 指令（`include/bcc/ir/instruction.hh:94-96`）。

**bcc IR 的限制**（逐条对照 LLVM）：

| # | 限制 | 依据 | 对应被放弃的 LLVM 规则 |
|---|---|---|---|
| L1 | cast 只有 11 种：`trunc zext sext fptrunc fpext fptosi fptoui sitofp uitofp ptrtoint inttoptr`；**无 `bitcast`/`addrspacecast`** | `include/bcc/ir/instruction.hh:44-54` | `visitBitCast`（:3379）、`visitAddrSpaceCast`（:3523）整体不适用 |
| L2 | 整数宽度只有 i1/i8/i16/i32/i64，全部是目标合法宽度 | `include/bcc/ir/type.hh:12-21`；架构总览 F19 | `shouldChangeType`（`llvm/lib/Transforms/InstCombine/InstCombineInternal.h:226`）的“非法宽度”动机不存在 |
| L3 | 整数运算无 `nsw/nuw/exact` 标志（红线 R2） | 架构总览 §3.2 F13、§5.3 R2 | 一切依赖溢出标志的推理禁用；§3.2 论证哪些折叠**不需要**标志 |
| L4 | FP 只有 `float/double`，无 fast-math（红线 R3） | 架构总览 F20、R3 | 只允许逐位等价的 FP 折叠（`fpext(fptrunc)` 不折叠，`fptrunc(fpext)` 折叠） |
| L5 | 无 `select`、无向量、无 intrinsic | 架构总览 F14/F15 | `FoldOpIntoSelect`（:245）、向量规则（:697 起）不适用 |
| L6 | 指针为 opaque `ptr`，`intptr` 固定 i64 | `include/bcc/ir/type.hh`；指针差用 i64（`codegen_expr_scalar.cc`） | `visitIntToPtr`/`visitPtrToInt` 开头的“归一到 intptr 宽度”分支恒为无操作 |

**前置**：宿主框架（工作列表、`ReplaceInstUsesWith`、`Builder`）；`Use`/RAUW/替换指令原语
（`ir-mutation-foundation.md` §4.2–4.4）；`InstructionSimplify` 的 `SimplifyCastInst` 入口
（`instruction-simplification-instsimplify.md` §4）；常量 cast 折叠（`constant-folding.md` §4）。
这些 API 若在动笔时尚未落地，接口以各自文档 §4 为准。

### 1.3 优化前后 IR 对比

样例 `/tmp/optdoc/samples/cast_rtrip.c`：`zext(trunc)` 链、窄类型运算、`ptrtoint`/`inttoptr`
往返。

**(a) 优化前：真实 bcc `-O0` 输出**（`/tmp/bcc-build/bin/bcc-cc1 -emit-ir`，`zext_trunc` 与
`roundtrip` 完整；`trunc_sext` 为节选，指令未改写）：

```llvm
define i32 @zext_trunc(i32 %x) {
entry:
  %retval = alloca i32, align 4
  %x.addr = alloca i32, align 4
  store i32 %x, ptr %x.addr, align 4
  %0 = load i32, ptr %x.addr, align 4
  %conv = trunc i32 %0 to i8
  %conv1 = zext i8 %conv to i32
  store i32 %conv1, ptr %retval, align 4
  br label %return

1:
  br label %return

return:
  %2 = load i32, ptr %retval, align 4
  ret i32 %2
}

define i32 @trunc_sext(i32 %x) {
entry:
  …
  %add = add i32 %0, 3
  %conv = trunc i32 %add to i8
  %conv1 = sext i8 %conv to i32
  store i32 %conv1, ptr %retval, align 4
  …
}

define ptr @roundtrip(ptr %p) {
entry:
  %retval = alloca ptr, align 8
  %p.addr = alloca ptr, align 8
  store ptr %p, ptr %p.addr, align 8
  %0 = load ptr, ptr %p.addr, align 8
  %conv = ptrtoint ptr %0 to i64
  %conv1 = inttoptr i64 %conv to ptr
  store ptr %conv1, ptr %retval, align 8
  br label %return

1:
  br label %return

return:
  %2 = load ptr, ptr %retval, align 8
  ret ptr %2
}
```

**(b) LLVM 23.1.8 实测**（`opt -S -passes='function(mem2reg,instcombine)'`；mem2reg 先消除
alloca 形态，instcombine 的实际改写如下；不可达块 `0:` 未被本 pass 删除）：

```llvm
define i32 @zext_trunc(i32 %x) {
entry:
  br label %return

0:                                                ; No predecessors!
  br label %return

return:                                           ; preds = %0, %entry
  %conv1 = and i32 %x, 255
  ret i32 %conv1
}

define i32 @trunc_sext(i32 %x) {
entry:
  …
  %1 = trunc i32 %x to i8
  %conv = add i8 %1, 3
  %conv1 = sext i8 %conv to i32
  …
}

define ptr @roundtrip(ptr %p) {
entry:
  br label %return

0:                                                ; No predecessors!
  br label %return

return:                                           ; preds = %0, %entry
  ret ptr %p
}
```

实测对应关系：`zext(trunc %x) → and i32 %x, 255`（visitZExt 的 trunc+zext 规则）；加法被抬进
i8——`add i32 %0, 3` 变成 `add i8 %1, 3`，`trunc` 只剩参数侧一条（`canEvaluateTruncated`）；
`inttoptr(ptrtoint %p) → %p`（cast 对抵消）。

**(c) bcc 目标 IR**（设计目标，与 (b) 逐指令一致；命名差异：bcc 打印器把值名去重、不可达块
沿用 bcc 编号；bcc 无 `nsw` 等标志，目标 IR 一律不带标志）：

```llvm
define i32 @zext_trunc(i32 %x) {
entry:
  br label %return
return:
  %conv1 = and i32 %x, 255
  ret i32 %conv1
}
define i32 @trunc_sext(i32 %x) {
entry:
  br label %return
return:
  %1 = trunc i32 %x to i8
  %conv = add i8 %1, 3
  %conv1 = sext i8 %conv to i32
  ret i32 %conv1
}
define ptr @roundtrip(ptr %p) {
entry:
  br label %return
return:
  ret ptr %p
}
```

**不触发的边界**（实测 `/tmp/optdoc/samples/fp_casts.c`）：`fptosi/sitofp/fptrunc/fpext` 单独
出现时保持原样；`(long)(double)(long)x` 因 double 不能精确表示全部 i64 而不折叠（§3.5 E4）。

### 1.4 对编译时间、运行性能与代码体积的影响

| 维度 | 方向 | 量级与依据 |
|---|---|---|
| 编译时间 | 略增 | 每个 cast 多一次 visitor + 常量/已知位查询；LLVM 无独立计时口径，宿主统计量 `instcombine-NumWorklistIterations`（`llvm/lib/Transforms/InstCombine/InstructionCombining.cpp:110`）不变即说明收敛 |
| IR 规模 | 减少 | §1.3 样例：6 条 cast → 2 条（外加 1 条 `and`）；LLVM 统计口径 `instcombine-NumCombined`（:125）每条 cast 合并计 1 次 |
| 运行性能 | 提升 | `trunc/sext` 在 x86-64 上是 `movsbl`/`movzx`（额外依赖链），`ptrtoint/inttoptr` 往返是纯冗余；窄类型计算还可能让后端用窄寄存器 |
| 代码体积 | 减小 | 两指令换一指令（`zext(trunc)→and`）或两换零（往返抵消） |
| 对后续 pass | 正反馈 | 消掉 cast 后 icmp/算术暴露出可折叠形态（如 icmp 子策略的 `foldICmpTruncConstant`），是宿主迭代收敛的主要来源之一 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 Pass 名称与源码路径

注册名仍是宿主的 `instcombine`：`FUNCTION_PASS_WITH_PARAMS("instcombine", "InstCombinePass", …,
"no-verify-fixpoint;verify-fixpoint;max-iterations=N")`（`llvm/lib/Passes/PassRegistry.def:627-630`）。

| 文件 | 内容 |
|---|---|
| `llvm/lib/Transforms/InstCombine/InstCombineCasts.cpp`（3525 行） | `EvaluateInDifferentTypeImpl`（:39）、`TypeEvaluationHelper`（:299）、`isEliminableCastPair`（:198）、`commonCastTransforms`（:224）、`narrowFunnelShift`（:810）、`narrowBinOp`（:914）、`visitTrunc`（:1045）、`transformZExtICmp`（:1348）、`visitZExt`（:1580）、`transformSExtICmp`（:1751）、`visitSExt`（:1892）、`visitFPTrunc`（:2233）、`visitFPExt`（:2427）、`foldItoFPtoI`（:2446）、`visitFPToUI`（:2583）、`visitFPToSI`（:2593）、`visitUIToFP`（:2603）、`visitSIToFP`（:2613）、`visitIntToPtr`（:2625）、`visitPtrToInt`（:2701）、`visitBitCast`（:3379）、`visitAddrSpaceCast`（:3523） |
| `llvm/lib/Transforms/InstCombine/InstCombineInternal.h`（941 行） | `InstCombinerImpl`（:70）；`visitTrunc/visitZExt/visitSExt` 声明（:146-148）；`shouldChangeType`（:226-227）；`foldOpIntoPhi`（:647） |
| `llvm/include/llvm/Transforms/InstCombine/InstCombiner.h` | 基类 `InstCombiner`（:49）；操作数复杂度 `getComplexity`（:166） |
| `llvm/include/llvm/Transforms/Utils/InstructionWorklist.h` | 工作列表（24.x 由旧名 `llvm/include/llvm/Transforms/InstCombine/InstCombineWorklist.h` 改名至此） |
| `llvm/lib/Transforms/InstCombine/InstructionCombining.cpp` | 宿主循环与统计：`STATISTIC(NumWorklistIterations)`（:110）… `STATISTIC(NumCombined)`（:125） |

测试：`llvm/test/Transforms/InstCombine/cast.ll`、`zext.ll`、`sext.ll`（23.x 按 pass 分目录，
已用 raw GET 核实为 200）。

### 2.2 核心算法与关键数据结构

**cast 对消除表**：`CastInst::isEliminableCastPair(firstOp, secondOp, SrcTy, MidTy, DstTy, DL)`
给出“两个 cast 复合后是什么”（无操作/某个 cast/新 cast）。包装函数
`InstCombinerImpl::isEliminableCastPair`（:198-221）额外拒绝产生宽度 ≠ 指针宽度的
`inttoptr`/`ptrtoint`：

```cpp
if ((Res == Instruction::IntToPtr && SrcTy != DstIntPtrTy) ||
    (Res == Instruction::PtrToInt && DstTy != SrcIntPtrTy))
  Res = 0;
```

**公共入口** `commonCastTransforms`（:224-297）按序做：① `simplifyCastInst`
（InstructionSimplify，含常量折叠）命中则直接替换；② 源是 cast → `isEliminableCastPair`
尝试消除；③ 源是 select → `FoldOpIntoSelect`（bcc 无 select，不实现）；④ 源是 phi →
`foldOpIntoPhi` 把 cast 折进 phi 的每个入口（`InstCombineInternal.h:647`）。

**表达式树换型**：`TypeEvaluationHelper`（:299 起）提供 `canEvaluateTruncated`/`canEvaluateZExtd`：
自 cast 操作数向上递归判定 add/sub/mul/and/or/xor/shift/cast 是否能在目标宽度内按模 2^n 等价地
求值；`EvaluateInDifferentType`（:39 起）按同样次序重建窄类型表达式。`shouldChangeType` 只在
“目标宽度不是合法宽度”时否决（bcc 全部合法，L2）。

**有针对性的一条**：`visitZExt` 对 `zext(trunc x)` 不走通用评估，而是直接 `and`（:1641-1665）——
`SrcSize < DstSize` 时发 `zext(and x, mask)`，`==` 时发 `and x, mask`，`>` 时发
`trunc(a) & mask`。

### 2.3 执行流程

宿主把每条 cast 派发到对应 `visitXxx`（`InstVisitor` 静态分派）：

```
visitTrunc (:1045)
  1. commonCastTransforms → 命中即返回替换值
  2. canEvaluateTruncated(Src, DestTy) → EvaluateInDifferentType，trunc 消失 (:1058-1070)
  3. DestWidth*2 < SrcWidth 时先试 DestWidth*2（缩小中间宽度）(:1076-1090)
  4. SimplifyDemandedInstructionBits（高位无人就不要）(:1094)
  5. DestWidth == 1：trunc (ashr X, W-1) → icmp slt X, 0 等 i1 特例 (:1097-1152)
visitZExt: commonCastTransforms → canEvaluateZExtd（补 and 清高位）→
           zext(trunc)→and 特例 (:1641) → transformZExtICmp (:1348)
visitSExt: commonCastTransforms → canEvaluateTruncated(Signed) →
           transformSExtICmp (:1751：sext(x <s 0) → ashr x, W-1)
visitFPTrunc/visitFPExt: fp 对抵消（fptrunc(fpext x) → x）→ foldItoFPtoI (:2446)
visitIntToPtr (:2625): 宽度归一（bcc 恒已归一）→ inttoptr(add(ptrtoint b, off)) → gep i8
           (:2650-2657，bcc 的 GEPInst 可承接) → commonCastTransforms
visitPtrToInt (:2701): 宽度归一 → ptrtoint(inttoptr x) → x 经公共路径 → commonCastTransforms
```

### 2.4 依赖的 Analysis Pass 与 Transformation Pass

| 依赖 | 类型 | 注册名（`PassRegistry.def`） | 用途 |
|---|---|---|---|
| `AssumptionCacheAnalysis` | 分析 | `assumptions` | KnownBits 辅助（bcc 无 metadata/assume，不实现） |
| `DominatorTreeAnalysis` | 分析 | `domtree` | 宿主持有，`foldOpIntoPhi` 的支配性检查 |
| `TargetLibraryInfo`/`TargetTransformInfo` | 分析 | `targetlibinfo`/`targettransforminfo` | 代价查询（bcc 无 TTI，按宽度过表） |
| InstructionSimplify（`simplifyCastInst`） | 库函数 | — | 公共入口第①步 |
| ValueTracking（`computeKnownBits`） | 库函数 | — | `transformSExtICmp` 的单一位判定 |
| ConstantFolding（`ConstantFoldIntegerCast`） | 库函数 | — | 常量操作数的 cast 折叠 |

被依赖：InstCombine 其他子策略（icmp 规则消费 `and` 化的 `zext(trunc)`）、SimplifyCFG、后端
legalization。

### 2.5 在 Pass Pipeline 中的位置

`instcombine` 在 LLVM 23.1.8 默认管线中的位置（`/tmp/optdoc/pipelines/*.txt`，实测）：

| 级别 | 出现次数 | 复现命令 |
|---|---|---|
| `-O0` | 0 | `grep -c instcombine /tmp/optdoc/pipelines/O0.txt` → `0` |
| `-O1` | 8 | `grep -o 'instcombine<' /tmp/optdoc/pipelines/O1.txt \| wc -l` → `8`；首次在 `function<eager-inv>(mem2reg,instcombine<max-iterations=1;no-verify-fixpoint>,simplifycfg<…>)` |
| `-O2`/`-O3` | 8 | 同上（O2/O3 额外在 `aggressive-instcombine` 之后多一次早段调用） |
| `-Os`/`-Oz` | 同 `-O2` | 23.x 的 `opt` 已移除 `-Os/-Oz`；clang 加 `optsize`/`minsize` 属性跑 O2 管线（架构总览 §2.3） |

`aggressive-instcombine`（仅 O2+）只做表达式树深度合并，与 cast 规则无重叠；本子策略的触发
都来自 `instcombine` 的 8 个位置。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（均已在源码核实；bcc 优化器本体不存在——不存在 `bcc_opt`、
`include/bcc/opt/`，架构总览 §3.1）：

| 现有 | 位置 | 在本子策略中的角色 |
|---|---|---|
| `Instruction::IsCast()` 覆盖全部 11 种 cast | `include/bcc/ir/instruction.hh:94-96` | 访问器判别 |
| `CastInst` 单一类，目的类型即指令类型；`GetOperandValue()` | `instruction.hh:253-264` | LLVM 细分的 `TruncInst/ZExtInst/…` 在 bcc 合一，按 `GetOpcode()` 分派 |
| `IRBuilder::CreateCast`/`CreateBinOp` | `include/bcc/ir/ir_builder.hh:96-100`、`:73-78` | 重建表达式树 |
| `IRContext::GetInt/GetFP/GetNullPtr/GetUndef`，常量唯一化 | `include/bcc/ir/ir_context.hh:64-72` | `and` 掩码常量、常量折叠判定 |
| `ConstantInt::GetValue/GetSExtValue/IsZero` | `include/bcc/ir/value.hh:104-121` | 掩码计算、模运算求值 |
| `Type::As<IntegerType>()->GetBits()` | `include/bcc/ir/type.hh:65` | 宽度判断 |
| codegen 的 cast 产生形态 | `src/codegen/codegen_expr_scalar.cc` 中的 `EmitScalarConversion`、`EmitCastExpr` 和 `EmitBinaryOperator`（指针差） | 测试样例设计依据（§7） |
| `IRPrinter` 的 cast/算术打印 | `src/ir/ir_printer.cc:271-280` | 测试断言文本 |

**需要新增（全部为提案）**：

| 需要 | 由谁提供 | 状态 |
|---|---|---|
| 宿主框架：`InstCombiner`、工作列表、`ReplaceInstUsesWith`、迭代收敛 | `instruction-combining-instcombine.md` §4 | 提案（接口以该文档 §4 为准） |
| `Use` 链表、`HasOneUse()`、`ReplaceAllUsesWith`、`EraseInstruction`/`ReplaceInstruction` | `ir-mutation-foundation.md` §4.2/4.4 | 提案 |
| `SimplifyQuery`、`InstructionSimplify`（`SimplifyCastInst`） | `instruction-simplification-instsimplify.md` §4、`value-tracking.md` §4 | 提案（接口以各自文档 §4 为准） |
| `KnownBits`/`ComputeKnownBits` | `value-tracking.md` §4 | 提案 |
| 常量 cast 折叠（`ConstantFoldInstruction` 风格） | `constant-folding.md` §4 | 提案 |
| 本子策略的 Visit 方法与辅助函数 | 本文档 §4 | 新增 |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| cast 对消除 | `isEliminableCastPair` 全矩阵 | 同一算法的手写表（`EliminateCastPair`，§4），只含 bcc 的 11 种 cast | 去掉 `bitcast/addrspacecast` 行列（L1）；指针宽度恒 i64（L6） |
| `shouldChangeType` | 非法宽度否决 + 代价启发 | **不实现**：宽度全部合法（L2） | bcc 类型系统小，启发无对象 |
| 表达式树换型 | `TypeEvaluationHelper` 覆盖含 select/extract 的全树 | 只覆盖 `add/sub/mul/and/or/xor/shl/lshr/ashr` 与嵌套 cast；**不含 shift 的带标志恢复分支** | shift 恢复需要 `nuw/nsw`（R2）；bcc 指令集恰为模运算封闭子集，每步可证等价 |
| `zext(trunc)→and` | 同一规则 | 同一规则 | 无标志需求，逐位等价（实测 §1.3） |
| `sext(trunc)` | 受 `nsw` 限制的部分折叠 | **不做** | LLVM 的对应折叠读 `nsw`（R2 红线） |
| `transformZExtICmp` | `zext(x <s 0) → lshr x, W-1`（:1348） | **实现**（无标志依赖），与 icmp 子策略（`instruction-combining-comparisons.md`）共享入口 | `lshr i32 %x, 31` 逐位等价于 `zext(icmp slt %x, 0)`，R2 允许 |
| FP 规则 | `visitFPTrunc/visitFPExt/foldItoFPtoI` + fast-math | 仅保留逐位等价三个：`fptrunc(fpext x) → x`、`(int)(double)(int)x → x`（宽度 ≤32）、`(unsigned)(double)(unsigned)x → x` | R3 无 fast-math；float 仅 24 位有效数字；i64 与 double 不精确互转 |
| `visitIntToPtr` 的 gep 化简 | `inttoptr(add(ptrtoint b, off)) → gep i8, b, off`（:2650-2657） | **第二期**（归 `instruction-combining-loads-stores-geps.md` 的 gep 规则） | 依赖“所有使用者都把指针当整数”的扫描，收益低 |
| select/向量/metadata/Debug 维护 | 大量代码 | 全部不实现（L1/L5） | bcc 无对应 IR 概念 |
| 溢出标志补种 | 折叠时补 `nsw/nuw`（实测 §1.3(b) 的 `add nsw`） | **从不补标志** | IR 无标志（F13）；将来 `ir-extensions-roadmap.md` 落地后作为增强 |

### 3.3 算法流程

宿主把每条 `IsCast()` 指令派发给 `VisitCastInst`（按 `GetOpcode()` 分派）：

```
CommonCastTransforms(c):
  1. SimplifyCastInst(op, src, dest_ty, query) 命中 → ReplaceInstUsesWith(c, v); true
     （含常量源 ConstantFoldCast；含 src 类型 == dest 的无操作 cast——codegen 对相同类型
      不发 cast（codegen_expr_scalar.cc），但 pass 创建的指令可能）
  2. src 是 CastInst: r = EliminateCastPair(src, c)
       kNone  → 继续；kErase → 用 src 的源替换 c 的全部使用并删 c（first 随后死亡）
       其余   → 用新 op + src 的源重建 c
  3. src 是 PhiNode → 转发 FoldOpIntoPhi（phi 子策略文档）

VisitTrunc(c):
  1. CommonCastTransforms 命中 → true
  2. CanEvaluateTruncated(src, dest) → 整树换型重建；NumCastExprNarrowed++
  3. dest 是 i1：src == ashr/lshr x, W-1 → icmp slt x, 0（逐位等价，无标志需求）
  4. 其余 → false

VisitZExt(c):
  1. CommonCastTransforms → true?
  2. src 是 kTrunc：按 §2.2 三档改写 and/trunc-and/zext-and
  3. src 是 kICmp 且谓词 kSLT 且 RHS == 0：lshr x, W-1（再按需 trunc 到目的宽度）
  4. CanEvaluateZExtd(src, dest, bits_to_clear) → 重建 + 必要时补 and
VisitFPToI/VisitIToFP:
  foldItoFPtoI：fptosi(sitofp x) → x 仅当目的整数宽度 ≤ 源 FP 精确表示宽度
  （double=53 位：i1/i8/i16/i32 可、i64 不可；float=24 位：i8/i16 可）
VisitPtrToInt/VisitIntToPtr: CommonCastTransforms（往返在消除表里是 kErase）
```

### 3.4 关键伪代码

```cpp
namespace bcc::opt {

/// 结果类别（llvm::CastInst::isEliminableCastPair 的 bcc 子集）。
enum class CastPairResult : uint8_t {
  kNone,        ///< 不能消除
  kErase,       ///< 复合是恒等：删掉第二个 cast，直接用第一 cast 的源
  kFoldToTrunc, ///< 复合等于 trunc
  kFoldToZExt,  ///< 复合等于 zext
  kFoldToSExt,  ///< 复合等于 sext
};

/// first 后紧跟 second（second 的源是 first）。宽度组：i1/i8/i16/i32/i64、
/// float/double、ptr。纯函数，可独立穷举测试。
CastPairResult EliminateCastPair(const ir::CastInst* first,
                                 const ir::CastInst* second);

/// §3.3（llvm::TypeEvaluationHelper::canEvaluateTruncated 的子集）。
bool CanEvaluateTruncated(const ir::Value* v, const ir::IntegerType* dest);
bool CanEvaluateZExtd(const ir::Value* v, const ir::IntegerType* dest,
                      unsigned& bits_to_clear);
/// FP 往返的精确整数宽度上限（§3.5 E4）。
unsigned FpPrecisionBits(bool is_double);
}  // namespace bcc::opt
```

```cpp
// zext(trunc x) → and（visitZExt :1641-1665 的 bcc 版）
bool InstCombiner::VisitZExt(ir::CastInst& zext) {
  if (CommonCastTransforms(zext)) return true;
  ir::CastInst* src = zext.GetOperandValue()->As<ir::CastInst>();
  if (src != nullptr && src->GetOpcode() == ir::Opcode::kTrunc &&
      zext.HasOneUse()) {
    const auto* wide = src->GetOperandValue()->GetType()->As<ir::IntegerType>();
    const unsigned m = src->GetType()->As<ir::IntegerType>()->GetBits();
    const unsigned d = zext.GetType()->As<ir::IntegerType>()->GetBits();
    const unsigned w = wide->GetBits();
    // 模 2^n 论证：zext(trunc_m(x)) == x & ((1<<m)-1)，逐位成立，无标志需求。
    if (w == d) {   // and x, mask；zext 被替换，src 随后死亡
      const ir::ConstantInt* mask = Ctx().GetInt(wide, (uint64_t{1} << m) - 1);
      return ReplaceInstWithBinOp(zext, ir::Opcode::kAnd,
                                  src->GetOperandValue(), mask);
    }
    if (w < d) return RewriteZExtThroughMask(zext, *src);   // zext(and x, mask)
  }
  // zext(icmp slt x, 0) → lshr x, W-1（transformZExtICmp :1348 的无标志情形）
  if (const ir::CmpInst* cmp = zext.GetOperandValue()->As<ir::CmpInst>()) {
    if (cmp->GetOpcode() == ir::Opcode::kICmp &&
        cmp->GetPredicate() == ir::CmpPredicate::kSLT &&
        cmp->GetRHS()->As<ir::ConstantInt>() != nullptr &&
        cmp->GetRHS()->As<ir::ConstantInt>()->IsZero()) {
      return RewriteZExtSignBit(zext, *cmp);   // lshr（宽源）+ 按需 trunc
    }
  }
  return false;
}
```

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | **i1 源/目的**：`zext i1 → i32`、`trunc i32 → i1` | `trunc x → i1` 只做移位等价式（逐位成立）；`zext i1` 无 trunc 源时不折叠 |
| E2 | **红线 R2（无 nsw）**：`trunc(x+1)` 抬进窄类型是模运算恒等的，**允许**；`sext(add nsw …)`、`(x<<2)>>2 → x` 一律**禁止** | §3.2；穷举测试兜底（§7.3） |
| E3 | **多使用者**：`src` 有第二个使用者时，改写只作用于第二个 cast（LLVM 的 `hasOneUse` 只用于调试信息维护，:239） | 与 LLVM 语义一致：从不改写别人的使用者 |
| E4 | **FP 往返的精确域**：`(int)(double)(int)x → x` 仅 i1/i8/i16/i32（double 尾数 53 位）；float 只到 i16；**i64 与一切 FP 往返都不折叠**；`(float)(double)(float)f → f` 折叠、反向不折叠（R3） | 表驱动 `FpPrecisionBits` |
| E5 | **不可达块**（架构总览 F11：`return/break/continue/goto` 后的匿名块、`sw.body`） | cast 折叠是纯局部的，不可达块内照常做（无害）；不据此判定全局性质 |
| E6 | **`undef` 操作数**（R5）：`trunc undef → undef` 等 | 交给 `SimplifyCastInst`/`constant-folding.md` 的 undef 规则，本层不特判 |
| E7 | **`ptrtoint` 宽度**：bcc 恒到 i64；非 i64 的 `ptrtoint`（pass 产物）往返消除仍合法（按各自宽度模截断可交换） | `EliminateCastPair` 只查算术类别；合法性由 Verifier 把关 |
| E8 | **迭代收敛**：`trunc_sext` 实测（§1.3(b)）需要两轮（换型 → sext/trunc 复查） | 依赖宿主工作列表重压机制；本层所有改写必须保证再入队 |
| E9 | **与 phi 的协作**：`foldOpIntoPhi` 把 cast 折进 phi 每个入口（LLVM :269-276） | 归 `instruction-combining-phi.md`（`FoldPHIArgCastIntoPHI`），本层只识别并转发 |

**风险**：`and` 掩码写错宽度是最高频错误；§7.3 的 i8 全域穷举可直接覆盖。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

> **宿主接口以 `instruction-combining-instcombine.md` §4 为准**：`InstCombiner`
> （新增，含工作列表、`Builder`、`ReplaceInstUsesWith`、`ReplaceInstWithBinOp`、
> `Ctx()`、`Query()`）。本子策略只追加下列成员声明（写入宿主头
> `include/bcc/opt/simplify/instcombine.hh`）与实现文件，不定义新框架。

```cpp
// 追加到 include/bcc/opt/simplify/instcombine.hh（宿主文档定义的类）内：
class InstCombiner {
  // ……宿主文档定义的成员……

  // ---- cast 子策略（实现 src/opt/simplify/instcombine_casts.cc）----
  bool VisitCastInst(ir::CastInst& cast);      ///< 按 opcode 分派
  bool VisitTrunc(ir::CastInst& c);
  bool VisitZExt(ir::CastInst& c);
  bool VisitSExt(ir::CastInst& c);
  bool VisitFPTrunc(ir::CastInst& c);
  bool VisitFPExt(ir::CastInst& c);
  bool VisitFPToI(ir::CastInst& c);            ///< fptosi/fptoui
  bool VisitIToFP(ir::CastInst& c);            ///< sitofp/uitofp
  bool VisitPtrToInt(ir::CastInst& c);
  bool VisitIntToPtr(ir::CastInst& c);
  bool CommonCastTransforms(ir::CastInst& c);
  /// 把 `old`（cast）改写为 `opcode v to dest` 的新 cast（同位置替换）。
  bool RewriteCast(ir::CastInst& old, ir::Opcode op, const ir::Value* v,
                   const ir::Type* dest);
  /// 窄类型重建整棵表达式树（CanEvaluateTruncated 为 true 时调用）。
  const ir::Value* EvaluateInDifferentType(const ir::Value* v,
                                           const ir::Type* dest, bool is_signed);
};
// §3.4 的自由函数（EliminateCastPair/CanEvaluateTruncated/CanEvaluateZExtd/
// FpPrecisionBits）与本枚举定义在本文件，供其他子策略与测试复用。
```

### 4.2 Pass 与内部类定义

本子策略**没有自己的 pass 类**：`InstCombinePass`（`kName = "instcombine"`、
`IsRequired() == false`、`Run(f, fam)` 返回保留集）由宿主文档定义。与 LLVM 的对应：

| LLVM | bcc | 所在子策略文档 |
|---|---|---|
| `InstCombinerImpl::visitTrunc`（:1045）、`visitZExt`（:1580）、`visitSExt`（:1892） | `InstCombiner::VisitTrunc/VisitZExt/VisitSExt` | 本文档 |
| `InstCombinerImpl::commonCastTransforms`（:224） | `InstCombiner::CommonCastTransforms` | 本文档 |
| `InstCombinerImpl::isEliminableCastPair`（:198） | `bcc::opt::EliminateCastPair` | 本文档 |
| `TypeEvaluationHelper`（:299） | `CanEvaluateTruncated`/`CanEvaluateZExtd` | 本文档 |
| `InstCombinerImpl::visitICmpInst`（InstCombineCompares.cpp:7781） | `InstCombiner::VisitICmpInst` | `instruction-combining-comparisons.md` |
| `InstCombinerImpl::visitPHINode`（InstCombinePHI.cpp:1404） | `InstCombiner::VisitPHINode` | `instruction-combining-phi.md` |

### 4.3 所有权、生命周期、模块依赖与调用关系

- 所有 Visit 方法都是宿主 `InstCombiner` 的成员：新指令经 `Builder`（`ir::IRBuilder` +
  `SetInsertPoint(bb, index)`，`ir-mutation-foundation.md` §4.6）插入后所有权立即归所在
  `BasicBlock`；pass 内只存裸指针。
- 改写一律“先 `ReplaceInstUsesWith`（或重建返回值）再 `EraseInstruction`”，删除前
  `UseEmpty()` 断言（`ir-mutation-foundation.md` §3.3 不变量 5）。
- 模块依赖：`src/opt/simplify/instcombine_casts.cc` → `bcc_ir`（`CastInst`/`IRContext`）、
  `bcc_opt` 内部单元（`instruction_simplify`、`value_tracking`、`constant_folding`）。不依赖
  前端与 AST；bcc 整数宽度 ≤64，掩码计算用 `uint64_t` 即可，**不新增** `bcc_ir` 对
  `bcc_support` 的依赖。
- 调用关系：`InstCombinePass::Run` →（宿主循环）→ `VisitCastInst` → `VisitXxx` →
  `CommonCastTransforms` → `SimplifyCastInst`（instsimplify 文档）/ `EliminateCastPair`
  （本文件）/ `FoldOpIntoPhi`（phi 子策略）。

### 4.4 关键 API 使用示例

```cpp
// 单元测试：不经过管线，直接调用子策略（宿主框架的最小构造见宿主文档 §4）。
InstCombiner ic(/*worklist=*/wl, /*ctx=*/ctx, /*builder=*/builder);
ir::Function& f = *module.GetFunction("zext_trunc");
EXPECT_TRUE(ic.VisitCastInst(zext_cast_inst));
EXPECT_EQ(opt::CollectIRStats(f).casts, 0u);          // 两条 cast 都没了
EXPECT_TRUE(Contains(ir::IRPrinterToString(f), "and i32 %x, 255"));

// 纯函数表测试：EliminateCastPair 不需要 IR 上下文以外的状态
EXPECT_EQ(opt::EliminateCastPair(inttoptr_, ptrtoint_),
          opt::CastPairResult::kErase);               // ptr → i64 → ptr
EXPECT_EQ(opt::EliminateCastPair(trunc_, zext_),
          opt::CastPairResult::kNone);                // 不是消除，是 VisitZExt 的 and 规则
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 新增/修改 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/simplify/instcombine.hh` | 修改 | 追加 `VisitCastInst/VisitXxx/CommonCastTransforms/RewriteCast/EvaluateInDifferentType` 声明（§4.1；文件本体由宿主文档新增） | 方法归属宿主类 |
| `src/opt/simplify/instcombine_casts.cc` | 新增 | §4 全部实现 + `STATISTIC`（§8）+ `#define DEBUG_TYPE "instcombine-casts"` | 本子策略实现 |
| `src/opt/pass_registry.cc` | 修改（追加宿主注册行，行内容由宿主文档交付） | `registry.RegisterFunctionPass("instcombine", [](FunctionPassManager& fpm, …) { fpm.AddPass(InstCombinePass()); });` | 本子策略**没有独立注册行**：它是宿主 pass 的子策略，文本名只有 `instcombine` 一个（`pipeline-builder-and-cli.md` §3.3 的注册粒度） |
| `src/CMakeLists.txt` | 修改 | `bcc_opt` 源列表加入 `opt/simplify/instcombine_casts.cc` | 构建 |
| `tests/unittest/opt/instcombine_casts_test.cc` | 新增 | §7.2 用例 | 验证 |
| `tests/regression/opt/instcombine/casts-*.c` + 同名 `.check` | 新增 | §7.4 列表 | 回归 |
| `tests/CMakeLists.txt` | 修改 | 上述单测加入 `bcc_opt_test` | 接入 ctest |

**不修改** `src/ir/*`、`src/codegen/*`（所需原语全部由 `ir-mutation-foundation.md` 提供）。
若 `InstCombiner` 依赖的 `SimplifyQuery`/`InstructionSimplify`/`KnownBits` 头尚未就位，本文件
的 `.cc` 以各自文档 §4 的接口为准（§3.1）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# instcombine 无法脱离宿主单独跑 cast 规则；观察整体效果：
opt -S -passes='function(mem2reg,instcombine)' -o after.ll before.ll
# 观察宿主前后 IR（-print-before 匹配类名）：
opt -passes='function(mem2reg,instcombine)' -print-before=InstCombinePass \
    -print-after=InstCombinePass -disable-output before.ll
# 管线中的位置：
opt -O1 -print-pipeline-passes -disable-output before.ll | tr ',' '\n' | grep -n instcombine
```

clang 没有单独控制 cast 合并的选项；随 `-O1` 及以上生效。

### 6.2 与优化级别的关系

| 级别 | 是否生效 | 说明 |
|---|---|---|
| `-O0` | 否 | `grep -c instcombine /tmp/optdoc/pipelines/O0.txt` → `0` |
| `-O1`/`-O2`/`-O3` | 是 | `grep -o 'instcombine<' /tmp/optdoc/pipelines/O{1,2,3}.txt \| wc -l` → 各 8 处；本子策略随每一处生效 |
| `-Os`/`-Oz` | 是 | clang：O2 管线 + `optsize`/`minsize` 属性；`opt` 23 已移除这两个级别 |

结论与登记信息一致：**级别 O1+**。

### 6.3 bcc 中的命令行设计

本子策略属于**“宿主 pass 的子策略（只能随宿主运行）”**——`-passes=` 里没有
`instcombine-casts` 这个名字。

| 目的 | 命令 |
|---|---|
| 随宿主运行 | `bcc-cc1 -emit-ir -passes='function(mem2reg,instcombine)' t.c` |
| 默认管线 | `bcc-cc1 -emit-ir -O1 t.c`（`default<O1>` 含 8 个 `instcombine` 槽位，目标形态见架构总览 §6.2） |
| 整体禁用 | `bcc-cc1 -emit-ir -O1 -disable-instcombine t.c` |
| 只关 cast 子策略 | `bcc-cc1 -emit-ir -O1 -Xopt -instcombine-casts=false t.c`（新增调节项，默认 true） |
| 查看统计 | `bcc-cc1 -emit-ir -O1 -stats t.c 2>&1 >/dev/null \| grep instcombine-casts` |

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 输入要点 | 预期 |
|---|---|---|---|---|
| T1 | `zext(trunc x)` → `and` | 正常 | `(unsigned)(unsigned char)x` | `and i32 %x, 255`；无 cast |
| T2 | `trunc(加法)` 抬进窄类型 | 正常 | `(int)(signed char)(x + 3)` | `trunc` 移到参数侧，`add i8` |
| T3 | `inttoptr(ptrtoint p)` | 正常 | `(int *)(long)p` | 直接 `ret ptr %p` |
| T4 | `zext(icmp slt x, 0)` | 正常 | `int r = x < 0;`（结果再扩展） | `lshr i32 %x, 31` |
| T5 | FP 往返（合法域） | 正常 | `(long)(double)(int)x` 拆两层 | `(int)` 层被消（double 覆盖 i32） |
| T6 | FP 往返（非法域） | 不触发 | `(long)(double)(long)x` | 两条 cast 保留（E4） |
| T7 | `sext(trunc)` 不折叠 | 不触发 | 无加法参与的 `sext(trunc x)` 链 | 只做换型，不消 `sext`（R2） |
| T8 | 多使用者 | 边界 | `int a = (unsigned char)x; use(a); int b = a * 2;` | `and` 重写不影响第二使用者 |
| T9 | i1 目的 trunc | 边界 | `(x >> 31) & 1` 参与 `if` | 化为 icmp/保留（以 LLVM 实测为准） |
| T10 | 不可达块内的 cast | 边界 | `return 0; (unsigned char)x;` | 照常合并或保留，Verifier 通过 |
| T11 | `undef` 操作数 | 边界（R5） | IRBuilder 构造 `trunc undef` | 折成 `undef`，不崩溃 |
| T12 | 溢出/FP 红线 | 错误场景（R2/R3） | i64↔double 往返、`(x<<2)>>2` | 恒不触发；穷举（§7.3）零失败 |
| T13 | 无 cast 的函数 | 不触发 | `int add(int a, int b) { return a + b; }` | 访问器零改动；宿主返回 `All()` |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/instcombine_casts_test.cc
#include "opt_test.hh"
#include "gtest/gtest.h"

namespace bcc {

TEST_F(OptTest, InstCombineCasts ZextTruncBecomesAnd) {
  Lower("unsigned f(unsigned x) { return (unsigned)(unsigned char)x; }");
  EXPECT_TRUE(Run("function(mem2reg,instcombine)"));
  std::string ir = IR("f");
  EXPECT_TRUE(Contains(ir, "and i32 %x, 255"));
  EXPECT_EQ(Count(ir, " trunc "), 0u);
  EXPECT_EQ(Count(ir, " zext "), 0u);
}

TEST_F(OptTest, InstCombineCasts NarrowAddFoldsIntoI8) {
  Lower("int f(int x) { return (int)(signed char)(x + 3); }");
  EXPECT_TRUE(Run("function(mem2reg,instcombine)"));
  std::string ir = IR("f");
  EXPECT_TRUE(Contains(ir, "add i8"));
  EXPECT_EQ(Count(ir, "sext i8"), 1u);              // 保留：sext(trunc) 不折叠（R2）
  EXPECT_EQ(Count(ir, "add i32"), 0u);
}

TEST_F(OptTest, InstCombineCasts PointerRoundTripVanishes) {
  Lower("typedef long intptr_t;"
        "int *f(int *p) { return (int *)(intptr_t)p; }");
  EXPECT_TRUE(Run("function(mem2reg,instcombine)"));
  std::string ir = IR("f");
  EXPECT_EQ(Count(ir, "ptrtoint"), 0u);
  EXPECT_EQ(Count(ir, "inttoptr"), 0u);
  EXPECT_TRUE(Contains(ir, "ret ptr %p"));
}

TEST_F(OptTest, InstCombineCasts I64ThroughDoubleStays) {
  Lower("typedef long intptr_t;"
        "intptr_t f(intptr_t v) { return (intptr_t)(double)v; }");
  EXPECT_TRUE(Run("function(mem2reg,instcombine)"));
  EXPECT_EQ(Count(IR("f"), "sitofp"), 1u);          // 不折叠（§3.5 E4）
  EXPECT_EQ(Count(IR("f"), "fptosi"), 1u);
}
}  // namespace bcc
```

（T13 的“零改动”用例：`Lower("int add(int a,int b){return a+b;}")` 后 `Run(...)` 返回
`false`。）

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier + `-verify-each` | `OptTest::Run` 前后都跑 `ir::VerifyModule`（`testing-and-verification.md` §4.1）；重建表达式树的类型由 Verifier 把关 |
| 小位宽穷举 | `EliminateCastPair`、`CanEvaluateTruncated`、`zext(trunc)→and`、FP 精度表全是纯函数：i8 源穷举 256 输入 × 全部（源,中间,目的）宽度三元组，与 `tests/unittest/opt/reference_eval.hh` 的直译求值器比对（`testing-and-verification.md` §3.4 防线 3） |
| 差分执行 | `tests/differential/opt_diff_test.sh`：`-O0` vs `-O1`，语料含 `char/short/_Bool` 收窄、显式转换、指针往返（§7.4） |
| LLVM 交叉对照 | 同一 bcc `-O0` IR 喂 `opt -passes='function(mem2reg,instcombine)'`，比较规则命中是否一致（形态允许不同：LLVM 会补 `nsw`） |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/instcombine_casts_test.cc                    # §7.2
tests/regression/opt/instcombine/casts-zext-trunc.c|.check      # RUN: -passes=function(mem2reg,instcombine)
tests/regression/opt/instcombine/casts-narrow-add.c|.check
tests/regression/opt/instcombine/casts-ptr-roundtrip.c|.check
tests/regression/opt/instcombine/casts-fp-precision.c|.check    # T5/T6
tests/differential/corpus/casts_*.c                             # 3 个可执行小程序
```

`.check` 示例（FileCheck-lite，`testing-and-verification.md` §3.2）：

```
CHECK-LABEL: define i32 @zext_trunc(
CHECK: and i32 %x, 255
CHECK-NOT: trunc
CHECK-NOT: zext
```

参照的 LLVM 测试（人工对照，不进 bcc 测试体系）：`llvm/test/Transforms/InstCombine/cast.ll`、
`zext.ll`、`sext.ll`。集成：`gtest_discover_tests` 进入 `bcc_opt_test`（前置：
`testing-and-verification.md` V0/V2）。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/simplify/instcombine_casts.cc`，`DEBUG_TYPE "instcombine-casts"`；
LLVM 没有按子文件分列的统计量——`NumCombined` 是全 pass 计数（`InstructionCombining.cpp:125`）
——bcc 增设子策略计数以便 `-stats` 定位热点；与 LLVM 对齐的宿主计数在宿主文档）：

| 统计量 | 含义 |
|---|---|
| `instcombine-casts-NumCastPairsEliminated` | `kErase`（往返/恒等）次数 |
| `instcombine-casts-NumCastExprNarrowed` | 表达式树换型次数（T2 类） |
| `instcombine-casts-NumCastsReplacedByAnd` | `zext(trunc)→and` 次数 |
| `instcombine-casts-NumICmpSignBitRewrites` | `zext(icmp slt)→lshr` 次数 |
| `instcombine-casts-NumFPRoundTripsFolded` | FP 往返消除次数 |

**Remark**：bcc 补充“未触发原因”的分析 remark（LLVM 对 instcombine 无 remark）——每个被
访问但未改写的 cast 发一条（按函数聚合，避免刷屏）：

```
remark-analysis: instcombine: function 'f': cast 'conv1' kept: i64↔double round trip is not value-preserving (fptosi→sitofp)
```

**命令与预期输出**：

```sh
$ bcc-cc1 -emit-ir -O1 -stats samples/cast_rtrip.c 2>&1 >/dev/null | grep instcombine
instcombine-casts-NumCastPairsEliminated   1   (roundtrip)
instcombine-casts-NumCastsReplacedByAnd    1   (zext_trunc)
instcombine-casts-NumCastExprNarrowed      1   (trunc_sext)

$ bcc-cc1 -emit-ir -O1 -print-changed=diff samples/cast_rtrip.c 2>&1 >/dev/null | less
$ bcc-cc1 -emit-ir -passes='function(mem2reg,instcombine)' \
    -print-after=instcombine samples/cast_rtrip.c 2>dump.txt >/dev/null
```

LLVM 侧对照：`opt -O1 -print-changed=diff -disable-output x.ll`（23.1.8 无断言构建 `-stats`
无输出，见 `observability.md` §1.3——bcc 统计始终编译在内，不受此限）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| C1 `EliminateCastPair` 表 + 纯函数单测 | 宿主 `InstCombiner` 可编译 | 表实现 + 单测 | 穷举（宽度三元组 × 11 种 cast）零失败 |
| C2 `CommonCastTransforms`（Simplify + 折进 phi 转发） | C1、`instruction-simplification-instsimplify.md` §4 | 公共入口 | T11、T13；phi 转发被 phi 子策略测试覆盖 |
| C3 `zext(trunc)→and` + lshr 符号位规则 | C2 | `VisitZExt` | T1、T4；穷举 |
| C4 表达式树换型 | C2 | `CanEvaluateTruncated` + `EvaluateInDifferentType`、`VisitTrunc` | T2；i8 穷举；`trunc_sext` 与 LLVM 实测形态一致 |
| C5 FP 规则与精度表 | C2、`constant-folding.md` §4 | `VisitFPToI/VisitIToFP/VisitFPTrunc/VisitFPExt` | T5、T6 |
| C6 ptr↔int 往返 | C1 | `VisitPtrToInt/VisitIntToPtr` | T3 |
| C7 统计 + remark | C3–C6、`observability.md` O1/O4 | `STATISTIC`、`kept` 分析 remark | §8 输出格式与数值自洽（各计数之和 = 宿主 cast 类增量） |
| C8 回归 + 差分 | C3–C6、`testing-and-verification.md` V3/V4 | `tests/regression/opt/instcombine/`、差分语料 | 回归 100%；`-O0` vs `-O1` 差分 100% 一致 |

**完成定义**：§7.1 的 T1–T13 全部通过（T12 在穷举与差分下零失败）；全部 codegen 单测样例与
差分语料上 `-verify-each` 全绿；`-stats` 子策略计数之和与宿主 `NumCombined` 的 cast 类计数
一致；§1.3 的目标形态在对应样例上与实测逐指令一致（命名与块编号差异除外）。

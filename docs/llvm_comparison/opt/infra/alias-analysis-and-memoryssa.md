# 别名分析、MemorySSA 与逃逸分析（Alias Analysis / MemorySSA / CaptureTracking）

> 回答三个关于内存的问题：**两个指针访问会不会指向同一字节**（别名分析）、
> **一条访存指令读到的是哪次写入**（MemorySSA / MemoryDependenceAnalysis）、
> **一个地址有没有流出当前函数**（逃逸/捕获分析）。这是 EarlyCSE、GVN、DSE、MemCpyOpt、
> LICM 等全部内存优化的公共底座。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（分析），属于 `bcc_opt` 层 |
> | LLVM 参照 | `llvm/include/llvm/Analysis/AliasAnalysis.h`、`llvm/lib/Analysis/AliasAnalysis.cpp`、`llvm/include/llvm/Analysis/BasicAliasAnalysis.h`、`llvm/lib/Analysis/BasicAliasAnalysis.cpp`、`llvm/include/llvm/Analysis/MemoryLocation.h`、`llvm/include/llvm/Analysis/MemorySSA.h`、`llvm/lib/Analysis/MemorySSA.cpp`、`llvm/include/llvm/Analysis/MemorySSAUpdater.h`、`llvm/lib/Analysis/MemorySSAUpdater.cpp`、`llvm/include/llvm/Analysis/MemoryDependenceAnalysis.h`、`llvm/lib/Analysis/MemoryDependenceAnalysis.cpp`、`llvm/include/llvm/Analysis/CaptureTracking.h`、`llvm/lib/Analysis/CaptureTracking.cpp`、`llvm/include/llvm/Support/ModRef.h` |
> | 依赖 | `ir-mutation-foundation.md`（use 链表、删除 API）、`pass-manager.md`（分析注册与失效）、`cfg-and-dominator-analysis.md`（MemorySSA 的 phi 放置需要支配树与支配边界） |
> | 被依赖 | EarlyCSE、GVN、DSE、MemCpyOpt、LICM（loop-mssa）、GVNHoist/GVNSink、LoopVersioningLICM、SROA/mem2reg（逃逸判定） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题

| 分析 | 问题 | 输出 |
|---|---|---|
| 别名分析（AA） | `load/store/call` A 与 B 访问的内存是否重叠？ | `AliasResult`：`kNoAlias`/`kMayAlias`/`kPartialAlias`/`kMustAlias` |
| ModRef | 一个 `call` 会读/写某个内存位置吗？ | `ModRefInfo`：`kNoModRef`/`kRef`/`kMod`/`kModRef` |
| MemorySSA | 程序点上每个内存位置的到达定义是什么？ | 覆盖在指令之上的 `MemoryUse/MemoryDef/MemoryPhi` SSA 图 |
| MemoryDependenceAnalysis | 这条 `load` 依赖（被谁杀死）哪条指令？ | `MemDepResult`：`Def`/`Clobber`/`NonFuncLocal` |
| 捕获分析 | 指针 P 在某点之前有没有逃出函数？ | 布尔（`PointerMayBeCaptured`） |

**谁消费它**：EarlyCSE（`early-cse<memssa>`）做 load 转发与冗余 store 消除；GVN 用 AA
合并等价 load；DSE 用 AA/MemorySSA 找被杀死的 store；MemCpyOpt 处理聚合拷贝（F21 的
非 memcpy 形态）；LICM 跑在 `loop-mssa` 容器里（LLVM O2 管线实测写法）；mem2reg/SROA
的"地址逃逸判定"是捕获分析的特例（范例文档 §1.2 C3）。

### 1.2 核心原理与复杂度

- **别名分析**基于"指针表达式 = 基址 + 偏移区间"的代数：两个对象不同 ⇒ 不重叠；
  常量偏移区间不相交 ⇒ 不重叠；否则保守回答 `MayAlias`。单次查询复杂度
  O(表达式深度)（`BasicAAResult::aliasCheckRecursive`，`llvm/lib/Analysis/BasicAliasAnalysis.cpp:1857`）。
- **MemorySSA** 把每个可能写内存的指令变成一个"定义"、每个可能读内存的指令变成一个"使用"，
  在汇合点放 `MemoryPhi`（放置算法与 mem2reg 的 IDF 同构）——之后"读到了哪次写"变成图上
  一次向上遍历（clobber walker），AA 决定遍历能否跳过某个定义。构建 O(指令数 × 深度)；
  walker 单次查询最坏 O(可达定义数)。
- **捕获分析**是从指针出发沿 use 链的有限步遍历（`llvm/lib/Analysis/CaptureTracking.cpp:397`
  的 `PointerMayBeCaptured`），用"最多探索 N 个使用"的预算截断。

### 1.3 与 bcc 其他文档的边界

- IR 能力缺口（volatile 标志、函数属性）不在这里解决——见红线（§3.5）与
  `ir-extensions-roadmap.md`。
- 调用图与函数属性（readnone 等 ModRef 的真正来源）由
  `call-graph-and-function-attributes.md` 覆盖；本文只定义 call 的**保守默认**（§3.2 (4)）。

### 1.4 实测输出（本文引用的全部真实数据）

**(a) 真实 bcc `-O0` IR**（`bcc-cc1 -emit-ir /tmp/optdoc/samples/alias_analysis.c` →
`/tmp/optdoc/ir/alias_analysis.o0.ll` 节选，未改写）：

```llvm
%union.U = type { [4 x i8] }
@g_cnt = global i32 0, align 4

define i32 @pun() {
entry:
  %u = alloca %union.U, align 4
  %conv = trunc i32 1 to i8
  %arrayidx = getelementptr inbounds i8, ptr %u, i64 0
  store i8 %conv, ptr %arrayidx, align 1
  %conv1 = trunc i32 2 to i8
  %arrayidx1 = getelementptr inbounds i8, ptr %u, i64 1
  store i8 %conv1, ptr %arrayidx1, align 1
  %0 = load i32, ptr %u, align 4
  ret i32 %0
}
```

`field` 的字段 GEP 形态同文件：`%a = getelementptr inbounds %struct.S, ptr %1,
i32 0, i32 0`（来自 `codegen_expr.cc:146-152`）。

**(b) LLVM 23.1.8 实测**（`opt -S -passes='function(mem2reg,print<memoryssa>)'
-o /dev/null /tmp/optdoc/ir/mssa_loop.o0.ll`；样例 `int g; for(…){ g=i; acc+=g; }`）：

```llvm
@g = global i32 0, align 4

define i32 @f(i32 %n) {
entry:
  br label %for.cond

for.cond:                                         ; preds = %for.inc, %entry
; 2 = MemoryPhi({entry,liveOnEntry},{for.inc,1})
  %acc.0 = phi i32 [ 0, %entry ], [ %add, %for.inc ]
  %i.0 = phi i32 [ 0, %entry ], [ %inc, %for.inc ]
  %cmp = icmp slt i32 %i.0, %n
  br i1 %cmp, label %for.body, label %for.end

for.body:                                         ; preds = %for.cond
; 1 = MemoryDef(2)
  store i32 %i.0, ptr @g, align 4
; MemoryUse(1)
  %0 = load i32, ptr @g, align 4
  %add = add i32 %acc.0, %0
  br label %for.inc

for.inc:                                          ; preds = %for.body
  %inc = add i32 %i.0, 1
  br label %for.cond

for.end:                                          ; preds = %for.cond
  br label %return

1:                                                ; No predecessors!
  br label %return

return:                                           ; preds = %1, %for.end
  ret i32 %acc.0
}
```

**(c) 同一样例族上的其他实测**（全文见 §8）：`field` 中 `s->a` 的 load 是
`MemoryUse(1)`——越过了不重叠的 `s->b` store（GEP 消歧）；`pun` 中整体
`load i32, ptr %u` 是 `MemoryUse(2)`——两条 i8 store 与它重叠（类型双关不提供
NoAlias）；`aa-eval` 输出 `9 Total Alias Queries / 3 no / 3 may / 1 partial /
2 must`；`print<alias-sets>` 把 `%a`/`%a1` 归入一个 must-alias 集合。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 组件与源码路径

| 组件 | 路径 | 注册名（`llvm/lib/Passes/PassRegistry.def`） |
|---|---|---|
| `AliasResult`/`ModRefInfo`/`MemoryEffects` | `llvm/include/llvm/Analysis/AliasAnalysis.h`、`llvm/include/llvm/Support/ModRef.h` | —（数据类型） |
| AA 聚合门面 `AAResults` | `llvm/include/llvm/Analysis/AliasAnalysis.h`（`class AAResults`，:315 起） | `FUNCTION_ANALYSIS("aa", AAManager())`（:362） |
| 具体提供者 BasicAA | `llvm/include/llvm/Analysis/BasicAliasAnalysis.h`、`llvm/lib/Analysis/BasicAliasAnalysis.cpp` | `FUNCTION_ALIAS_ANALYSIS("basic-aa", BasicAA())`（:407） |
| 其他提供者 | `globals-aa`、`scev-aa`、`scoped-noalias-aa`、`tbaa`、`objc-arc-aa`（:50, 408-411） | 本文**不做**（§3.2 (1)） |
| 查询对象 `MemoryLocation` | `llvm/include/llvm/Analysis/MemoryLocation.h`（`class MemoryLocation`，:217 起：`Ptr`、`Size`、`AATags`） | — |
| MemorySSA | `llvm/include/llvm/Analysis/MemorySSA.h`、`llvm/lib/Analysis/MemorySSA.cpp` | `FUNCTION_ANALYSIS("memoryssa", MemorySSAAnalysis())`（:383） |
| MemorySSAUpdater | `llvm/include/llvm/Analysis/MemorySSAUpdater.h`（`insertDef` :86、`insertUse` :87、`moveToPlace` :133、`removeMemoryAccess` :218）、`llvm/lib/Analysis/MemorySSAUpdater.cpp` | — |
| clobber walker | `llvm/include/llvm/Analysis/MemorySSA.h`（`class MemorySSAWalker`，:1006 起；`getClobberingMemoryAccess` :1035/1062） | `print<memoryssa-walker>`（:534） |
| MemoryDependenceAnalysis | `llvm/include/llvm/Analysis/MemoryDependenceAnalysis.h`（`class MemDepResult`，:37 起；`Invalid/Clobber/Def/NonLocal` :49-102）、`llvm/lib/Analysis/MemoryDependenceAnalysis.cpp` | `FUNCTION_ANALYSIS("memdep", MemoryDependenceAnalysis())`（:382） |
| CaptureTracking | `llvm/include/llvm/Analysis/CaptureTracking.h`、`llvm/lib/Analysis/CaptureTracking.cpp`（`PointerMayBeCaptured` :214、`PointerMayBeCapturedBefore` :243） | — |
| 评估/打印/校验 | `llvm/lib/Analysis/AliasAnalysisEvaluator.cpp`（`aa-eval` :418）；`print<alias-sets>`（:513）、`print<memoryssa>`（:689）、`verify<memoryssa>`（:574） | — |

### 2.2 核心数据结构

**`AliasResult`**（`llvm/include/llvm/Analysis/AliasAnalysis.h:98-111`）：枚举
`NoAlias = 0, MayAlias, PartialAlias, MustAlias` 的值类。文档注释（:28-33）指出：
`NoAlias` **不**意味着地址不等；`NoAlias` 与 `MustAlias` 可以同时为真——API 只返回一个。

**`ModRefInfo`/`MemoryEffects`**（`llvm/include/llvm/Support/ModRef.h:28-36,78`）：
`NoModRef = 0, Ref, Mod, ModRef`；`MemoryEffectsBase` 按（其他、参数、不可访问）三类
内存给出 ModRef 位集。`AAResults::getModRefInfo`（`AliasAnalysis.cpp:198` 起）是 call
与访存间 ModRef 的统一入口。**`MemoryLocation`**（`MemoryLocation.h:217-238`）：`Ptr`、
`Size`（`LocationSize`：精确值或 unknown）、`AATags`（TBAA 等标签）。

**`MemorySSA`**（`llvm/include/llvm/Analysis/MemorySSA.h:17-70` 的文件头注释给出完整模型）：
`MemoryUse`（只读）、`MemoryDef`（可能写，如 store/call）、`MemoryPhi`（块汇合处的内存
到达定义选择），都是 `MemoryAccess`（`Value` 子类，:159 的 `MemoryUseVal` 等）。每个
`MemoryUseOrDef` 有 `getDefiningAccess()`（向上最近的 clobber）；`MemoryDef` 另有
"优化后定义"缓存（:270-273）——walker 查询结果。特殊值 `liveOnEntry`：函数入口的虚拟
定义（调用者的内存状态）。**`MemorySSAUpdater`**（`MemorySSAUpdater.h:55-248`）：
`insertDef`/`insertUse`/`moveToPlace`/`removeMemoryAccess`——变换 pass 改 IR 后增量维护
MemorySSA（loop-mssa 容器内的 LICM 即如此）。

**`MemDepResult`**（`llvm/include/llvm/Analysis/MemoryDependenceAnalysis.h:37-140`）：
`getDef`（唯一可能的定义）、`getClobber`（可能重叠）、`getNonLocal`（依赖不在本块）、
`getNonFuncLocal`、`getInvalid`；MDA 按块缓存本地依赖（`LocalDeps`/`NonLocalDeps`）。

### 2.3 执行流程

**BasicAA 查询链**（`llvm/lib/Analysis/BasicAliasAnalysis.cpp`）：

```
alias(LocA, LocB)
  └─ aliasCheck(V1, Size1, V2, Size2, AAQI, CtxI)      # :1631
       ├─ 常量基址不同（不同 alloca/global）→ NoAlias
       ├─ 剥 GEP（aliasGEP，:1114）：对齐后偏移区间不相交 → NoAlias
       ├─ aliasCheckRecursive（:1857）：递归剥 phi/select/GEP
       └─ 其余 → MayAlias
```

**MemorySSA 构建**（`llvm/lib/Analysis/MemorySSA.cpp`，`buildMemorySSA`）：
(1) 前向遍历把每个可能读写内存的指令包成 `MemoryUse/MemoryDef`；(2) 对"有多个前驱且
内存状态可能不同"的块按 IDF 放 `MemoryPhi`（与 mem2reg 的 phi 放置同一算法族）；
(3) 从入口 DFS 重命名，为每个访问指到当前到达定义。

**Walker 查询**（`CachingWalker::getClobberingMemoryAccess`）：

```
当前 = MA.getDefiningAccess()
while 当前 不是 liveOnEntry / MemoryPhi:
    上一个 = 当前.getDefiningAccess()
    if AA(本查询位置, 上一个的指令) 是 NoAlias/NoModRef: 当前 = 上一个; continue
    else break
遇 MemoryPhi：按入口沿前驱继续（利用 DominatorTree 与 phi 的优化入边缓存）
结果写回 MemoryDef 的 optimized use
```

**捕获分析**（`CaptureTracking.cpp:397`）：从 use 链出发遍历，透传形态（GEPOperator、
phi、select、no-op cast）继续，捕获形态（store 的值操作数、call 实参、ret、`ptrtoint`）
即报告；`CaptureTracker::tooManyUses` 在预算内截断。

### 2.4 依赖的分析与被谁消费

- AA 依赖 `DominatorTreeAnalysis`、`TargetLibraryInfo`（libc 模型；bcc 无）；MemorySSA
  依赖 `DominatorTreeAnalysis`（IDF）+ `AAManager`；MDA 依赖 AA 与 `AssumptionCache`。
- 消费者（注册名）：`early-cse<memssa>`（:591）、`gvn`（:615）、`dse`（:449）、
  `memcpyopt`（:498）、`licm`（:815，位于 `loop-mssa` 容器）、`loop-versioning-licm`
  （:802）、`gvn-hoist`（:461）、`gvn-sink`（:462）、`memdep` 分析（:382）。

### 2.5 在 Pass Pipeline 中的位置

`opt -O2 -print-pipeline-passes` 实测（`/tmp/optdoc/pipelines/O2.txt`）：`early-cse<memssa>`
在内联后的函数化简管线；`licm` 全部以 `loop-mssa(licm<allowspeculation>)` 形式出现
（容器 = "进入前构建 MemorySSA、结束更新并保留"）；`dse`/`memcpyopt`/`gvn` 紧随其后。
AA 按需构建，管线里显式出现的只有生命周期控制元素（`require<globals-aa>`、
`function(invalidate<aa>)`、`recompute-globalsaa`，O2 文本实测含此三项）。O1 无
`early-cse<memssa>` 形态、无 `dse`/`memcpyopt`——最大消费者集中在 O2+。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 角色 |
|---|---|---|
| `GEPInst`（`GetSourceType/GetBase/GetIndex`） | `include/bcc/ir/instruction.hh:177-201` | GEP 消歧输入（§3.2 (2) 三形态） |
| `LoadInst::GetPointer()` / `StoreInst::GetPointer(), GetValueOperand()` | `instruction.hh:143,162-163` | `MemoryLocation` 来源 |
| `AllocaInst::GetAllocatedType()` | `instruction.hh:124` | 对象大小计算 |
| `CallInst::GetNumArgs()/GetArg(i)` | `instruction.hh:370-371` | call 实参捕获判定 |
| `StructType::GetSize()/GetAlign()` | `include/bcc/ir/type.hh:106-107` | 访问大小（无 DataLayout，§3.2 (3)） |
| `IntegerType::GetBits()` / `ArrayType::GetNumElements/GetElementType` | `type.hh:65,80-81` | 同上 |
| `IRContext` 常量/类型唯一化 | `include/bcc/ir/ir_context.hh:64-81` | 常量偏移比较 = 指针比较 |
| `Value` use 链、`ReplaceAllUsesWith` | `ir-mutation-foundation.md` §4.2（提案） | 捕获分析、Updater 基础 |
| 支配树与支配边界 | `cfg-and-dominator-analysis.md`（提案） | MemorySSA phi 放置 |
| `PreservedAnalyses` / `FunctionAnalysisManager::GetResult<T>` | `pass-manager.md` §4.1/4.3（提案） | 分析接入 |

**需要新增（提案，定义见 §4）**：`MemoryLocation`、`AliasResult`、`ModRefInfo`、
`AAResults`（含唯一提供者 `BasicAA`）、捕获分析、`MemoryAccess` 族与 `MemorySSA`、
`MemorySSAUpdater`、`MemorySSAWalker`、`MemoryDependenceAnalysis`、`aa-eval` 与
`print<...>`/`verify<memoryssa>` 观测 pass、`TypeByteSize` 辅助。

### 3.2 设计取舍（与 LLVM 的差异及理由）

**(1) 只有一个 AA 提供者，但保留 `AAResults` 门面。** LLVM 聚合多个提供者
（PassRegistry.def:50,407-411）。bcc 不做管线化多提供者：**不做 `tbaa`/`scoped-noalias`**——
输入是 `!tbaa` metadata，bcc 无 metadata（F15）；更重要的是语义原因：C 的 effective
type / strict aliasing 规则在 bcc IR 中**没有任何信息**——union 被降为 `[N x i8]` 字节袋
（`src/codegen/record_layout_builder.cc`：`info.type->SetBody({ir_.GetArrayType(ir_.GetInt8Type(), layout.size)}, …)`），
同一地址被 `i8` store 与 `i32` load 访问（§1.4 样例 `pun`）。基于"访问类型不同 ⇒
NoAlias"的 TBAA 结论在这里是**错误**的；类型双关必须判 MayAlias。除非将来落地 TBAA
元数据并在 codegen 从 AST 类型安全生成，否则禁止任何基于类型的别名假设。**不做
`scev-aa`/`objc-arc-aa`/`globals-aa`**（依赖缺失；globals-aa 归属性推断文档）。门面
保留：消费者只问 `AAResults`，内部当前只有一个 `BasicAA`；将来加提供者只改聚合循环。

**(2) GEP 消歧基于 bcc 的真实三种 GEP 形态**（全部已核实）：

| 形态 | 来源 | 样例（§1.4 实测 IR） |
|---|---|---|
| 数组下标：`gep T, ptr, i64 idx`（单下标 i64） | `codegen_expr.cc:33-44`（`EmitIndexAsI64` 保证 i64，见 `codegen_expr_scalar.cc`） | `%arrayidx = getelementptr inbounds i8, ptr %u, i64 0` |
| 结构体字段：`gep %struct.S, ptr, i32 0, i32 k` | `codegen_expr.cc:146-152` | `%a = getelementptr inbounds %struct.S, ptr %1, i32 0, i32 0` |
| 字节偏移（位域单元/指针加减）：`gep i8, ptr, i64 off` | `codegen_expr.cc:132-135`、`codegen_expr_agg.cc` 和 `codegen_expr_scalar.cc` 中的 `add.ptr` | `%bf.addr = getelementptr inbounds i8, ptr %u, i64 off` |

消歧四步（对应 LLVM `aliasGEP`，`llvm/lib/Analysis/BasicAliasAnalysis.cpp:1114` 的
常量偏移子集）：① 基址相同（`IRContext` 唯一化使常量比较为指针比较）→ 计算两条 GEP
的偏移区间 `[off_min, off_max + size)`：不相交 ⇒ `kNoAlias`，完全重合 ⇒ `kMustAlias`
（条件：同基址、全常量下标、区间与访问大小都相同），部分重叠 ⇒ `kPartialAlias`；
② 基址不同且有一方是**未逃逸 alloca**（捕获分析）而另一方是 global/参数 ⇒ `kNoAlias`
（LLVM `isIdentifiedObject` 规则的最小子集）；③ 指针 `icmp` 不提供信息——LLVM 的
`isKnownNonEqual` 类推理不做（bcc 指针差是 `ptrtoint`×2 + `sub` + `sdiv`，超出 AA
阶段 1 范围）；④ 其余 ⇒ `kMayAlias`（R1/R6 兜底）。

**(3) 无 DataLayout 的大小计算。** LLVM 的 `LocationSize` 来自 DataLayout；bcc 没有
DataLayout 但信息够用：整数 `GetBits()/8`、float=4、double=8、ptr=8（codegen 实测
`alloca ptr, align 8`，x86-64 LP64）、`StructType::GetSize()`（显式存储，`type.hh:106`）、
数组 = 元素大小 × 元素数。新增 `TypeByteSize(const ir::Type*)`（§4）统一打表，只被
`MemoryLocation` 与 GEP 偏移使用，不改 `bcc_ir`。

**(4) ModRef：所有 call 都是 `kModRef`。** R6（F17：IR Function 无属性）——属性推断
落地前 `GetModRefInfo(call, loc)` 恒 `kModRef`；MemorySSA 把每个 call 一律建为
`MemoryDef`，walker 在 call 处停止。属性落地后 `readnone/readonly/argmemonly` 让 call
退化为 `kNoModRef`/`MemoryUse`——接口已预留，消费者不改。

**(5) MemorySSA 与 LLVM 的同与不同**：建模对象 load/store/call（无 intrinsic 可跳，F15）；
phi 放置同一 IDF 算法；walker 同一流程但无 `llvm.assume`/`guard` 特判；Updater 为
`insertDef/insertUse/moveToPlace/removeMemoryAccess` 同名子集；提供 `verify<memoryssa>`
（LLVM :574 有同名项）；不做 LLVM 的 `ensureOptimizedUses` 自检。
**(6) MemoryDependenceAnalysis 做成"本块内"依赖**：LLVM 的非本地依赖列表
（`NonLocalDeps`）庞大且 LLVM 自身在向 MemorySSA 迁移。bcc 只实现块内 `GetDependency`：
向前扫到块首，用 AA 找最近 Def/Clobber，到块首未命中 ⇒ `kNonFuncLocal`。GVN 阶段 1 用
块内依赖，跨块依赖走 MemorySSA。
**(7) 捕获分析（CaptureTracking-lite）**：bcc 指针值可达形态有限：`alloca`、参数、
`load` 结果、global、`call` 结果、GEP、`ptrtoint/inttoptr`。透传集合 = GEP（、将来
select/phi）；捕获集合 = store 的值操作数、call 实参、ret 返回值、`ptrtoint` 操作数
（指针差模式）。预算 100 个使用（LLVM `DefaultMaxUsesToExplore` 同量级），超限保守报
"可能捕获"。两个入口：`PointerMayBeCaptured(v)` 与 `PointerMayBeCapturedBefore(v, before, dt)`。

**(8) 明确不做的 LLVM 功能**：`tbaa`/`scoped-noalias-aa`（理由见 (1)）；
`scev-aa`/`objc-arc-aa`/`globals-aa`；`AATags` 位标签（无 metadata）；walker 的
assume/guard 特判（无这些指令，F15）；MDA 非本地依赖列表（见 (6)）；`BatchAA` 与
walker 的 phi 一致性快速路径全集（函数小，先做基础流程，`-time-passes` 观测后按需加）。

### 3.3 算法流程

```
AAResults::Alias(a, b):
  1. a.ptr == b.ptr 且大小已知 → 区间判断 → Must / Partial / No
  2. 沿 GEP 链上溯得根 r1, r2 与偏移区间（常量下标精确；非常量数组下标 → 区间未知）
  3. r1 == r2 → 同根区间判断；r1/r2 之一是未逃逸 alloca 且另一方是 global/参数 → No
  4. return May

MemorySSA::Build(f, dt, aa):
  D = { 含 MemoryDef 的块 } ∪ { entry }
  phi_blocks = 剪枝 IDF(D, live_in = 含 MemoryUse 的块)
  为每个 phi_block 建 MemoryPhi（入口先空）
  前向重命名：store/call → MemoryDef(defining=当前)；load → MemoryUse；
  块末把 当前 写入每个后继 phi 的对应入口（多条边各一份）
  Walker/Updater 见 §2.3；bcc 特化——call 恒 clobber（§3.2 (4)）；phi 穿透
  阶段 1 只支持"所有入口停在同一 Def"，否则返回 phi 本身。

PointerMayBeCaptured(v)：遍历 v 的 uses()（ir-mutation §4.2），透传（GEP、phi）
继续，捕获形态（store 值操作数 / call 实参 / ret / ptrtoint）返回 true；
预算超限返回 true。mem2reg 的 CheckPromotable（范例文档 §4.1）是其特例。
```

### 3.4 关键伪代码

```cpp
// include/bcc/opt/analysis/alias_analysis.hh（新增）
namespace bcc::opt {

enum class AliasResultKind : uint8_t { kNoAlias, kMayAlias, kPartialAlias, kMustAlias };
struct AliasResult { AliasResultKind kind; };
enum class ModRefInfo : uint8_t { kNoModRef, kRef, kMod, kModRef };

/// (pointer, byte size) — llvm::MemoryLocation without AATags.
struct MemoryLocation {
  const ir::Value* ptr = nullptr;
  uint64_t size = 0;
  static constexpr uint64_t kUnknownSize = ~uint64_t{0};
  /// Get(load/store) = (ptr, SizeOf(access type))；GetBeforeOrAfter(v) 同理。
  static MemoryLocation Get(const ir::LoadInst& load);
  /// 大小打表：i1/i8→1 … i64→8, float→4, double→8, ptr→8,
  /// struct→GetSize(), array→elem×N（type.hh:65,80-81,106）。
  static uint64_t SizeOf(const ir::Type* t);
};

/// The only provider in v1 (llvm::BasicAAResult). Consumed via AAResults.
class BasicAA {
 public:
  AliasResult Alias(const MemoryLocation& a, const MemoryLocation& b,
                    const AAResultsContext& ctx) const;
};

/// Facade kept for future providers (llvm::AAResults).
class AAResults {
 public:
  AliasResult Alias(const MemoryLocation& a, const MemoryLocation& b) const;
  ModRefInfo GetModRefInfo(const ir::CallInst& call,
                           const MemoryLocation& loc) const;   // R6: 恒 kModRef
  bool IsNoAlias(const MemoryLocation& a, const MemoryLocation& b) const;
 private:
  BasicAA basic_;                    // v1: 唯一提供者
};

struct AliasAnalysis {               // 函数分析，文本名 "basic-aa"
  using Result = AAResults;
  static constexpr std::string_view kName = "basic-aa";
  Result Run(ir::Function& f, FunctionAnalysisManager& fam);
};
}  // namespace bcc::opt
```

```cpp
// GEP 区间判断（src/opt/analysis/basic_aa.cc 内部）
// gep %struct.S, ptr %base, i32 0, i32 k → [FieldOffset(k), FieldOffset(k)+SizeOf(field))
// gep i8, ptr %base, i64 off → [off, off+1)；gep T, ptr %base, i64 idx →
//   常量 idx: [idx*esz, (idx+1)*esz)；非常量 idx: unknown
bool Disjoint(Interval a, Interval b) {
  if (a.unknown || b.unknown) return false;
  return a.end <= b.begin || b.end <= a.begin;
}
```

```cpp
// include/bcc/opt/analysis/memory_ssa.hh（新增，骨架）
namespace bcc::opt {

enum class MemoryAccessKind : uint8_t { kUse, kDef, kPhi };
class MemoryAccess { /* Value 子类：GetKind()/GetBlock() */ };
class MemoryUse final : public MemoryAccess { /* GetMemoryInst() */ };
class MemoryDef final : public MemoryAccess { /* GetMemoryInst(), GetOptimized() */ };
class MemoryPhi final : public MemoryAccess { /* AddIncoming/GetIncoming{Value,Block} */ };

class MemorySSA {
 public:
  MemoryAccess* GetLiveOnEntry() const;
  MemoryAccess* FindBackingAccess(const ir::Instruction& i) const;  // 指令→访问
  void Print(std::ostream& os, const ir::Function& f) const;        // §8 格式
  bool Verify() const;                                              // verify<memoryssa>
};

class MemorySSAWalker {
 public:
  MemorySSAWalker(MemorySSA& mssa, const AAResults& aa);
  MemoryAccess* GetClobberingMemoryAccess(MemoryAccess* ma);       // 结果写回缓存
  MemoryAccess* GetClobberingMemoryAccess(const ir::Instruction* i);
};

/// MemorySSAUpdater（memory_ssa_updater.hh）：InsertDef(MemoryDef*, bool)/
/// InsertUse(MemoryUse*, bool)/MoveToPlace(MemoryUseOrDef*, BasicBlock*)/
/// RemoveMemoryAccess(MemoryAccess*, bool optimize_phis)。

struct MemorySSAAnalysis {           // 文本名 "memoryssa"
  using Result = MemorySSAResult;    // { MemorySSA&, Walker& }，带 Invalidate()
  static constexpr std::string_view kName = "memoryssa";
  Result Run(ir::Function& f, FunctionAnalysisManager& fam);
};
}  // namespace bcc::opt

// capture_tracking.hh（新增）：PointerMayBeCaptured(const ir::Value*)；
// PointerMayBeCapturedBefore(const ir::Value*, const ir::Instruction*, const DominatorTree*)。
```

### 3.5 技术难点、边界条件与潜在风险

| # | 难点/边界 | 处理 |
|---|---|---|
| E1 | **volatile 红线（R1，F16）**：IR 无法区分 volatile 访问。分析只读不写永远安全；**危险在消费者**。volatile/atomic 标志落地（`ir-extensions-roadmap.md` §3.2）前，EarlyCSE/GVN/DSE/MemCpyOpt 等"删访存"pass 不得进默认管线（各文档已把本层列为硬前置）；本层提供 `IsMemorySafeToOptimize(f)`（当前恒 false）作闸门查询 | 硬性约束 |
| E2 | **call 红线（R6）**：所有 call `kModRef`（§3.2 (4)）。含 call 的函数 walker 处处停在 call——图照常构建，只是精度低；不影响正确性 | 设计内 |
| E3 | union/类型双关（F21）：`pun` 实测显示 `store i8` 与 `load i32` 同址。规则：**不**按访问类型判 NoAlias，只用大小与偏移区间——`store i8 [0,1)` 与 `load i32 [0,4)` 重叠 → 非 NoAlias，load 不能被单个 i8 store 完全定义（LLVM 实测 `MemoryUse(2)`，§1.4） | 已实测确认 |
| E4/E5 | 不可达块（R4，F11）与 `undef`（R5）：访存照常标注、phi 放置只考虑可达块；不可达块发起的查询返回块内最近定义；undef 作为 store 值时 store 仍是 MemoryDef | 设计内 |
| E6 | MemorySSA 与 IR 漂移：pass 改 IR 后忘记更新是最大正确性风险。约束：消费方必须经 `MemorySSAUpdater` 改 IR 并保留 `MemorySSAAnalysis`；`-verify-each` + `-verify<memoryssa>` 测试常开 | 流程约束 |
| E7/E8 | 捕获预算截断可能低估逃逸（超限一律返回 true；alloca 路径不受预算影响）；字段偏移区间在深结构体上退化（`BasicAA` 缓存 `(StructType*, field) → offset`） | 设计内 |
| E9 | 将来多提供者加入时 `AAResults` 的失效组合：由 `call-graph-and-function-attributes.md` 处理，门面已预留聚合点 | 备注 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

- `include/bcc/opt/analysis/alias_analysis.hh`：`AliasResultKind/AliasResult/ModRefInfo/
  MemoryLocation/BasicAA/AAResults`、`AAResultsContext`（`{ const ir::Function* f;
  字段偏移缓存; const DominatorTree* dt; }`）、`AliasAnalysis`。
- `include/bcc/opt/analysis/capture_tracking.hh`：`PointerMayBeCaptured{,Before}`。
- `include/bcc/opt/analysis/memory_ssa.hh`（+ `memory_ssa_updater.hh`）：§3.4 骨架。
- `include/bcc/opt/analysis/memory_dep.hh`：`MemDepResultKind`
  （`kInvalid/kClobber/kDef/kNonFuncLocal`）、`MemDepResult`、`MemoryDependenceAnalysis`
  （文本名 `memdep`）。
- `bcc_ir` 层：**零修改**（use 链表等来自 `ir-mutation-foundation.md`，视为"将存在"）。

### 4.2 分析与内部类定义

分析接入遵循 `pass-manager.md` §4.3 的 `AnalysisManager`（结果可带
`Invalidate(unit, pa)` 实现级联失效）：

```cpp
// include/bcc/opt/analysis/memory_dep.hh（新增）
namespace bcc::opt {
class MemDepResult {
 public:
  MemDepResultKind GetKind() const { return kind_; }
  const ir::Instruction* GetInst() const { return inst_; }   // kDef/kClobber
  static MemDepResult GetDef(const ir::Instruction* i);
  static MemDepResult GetClobber(const ir::Instruction* i);
  static MemDepResult GetNonFuncLocal();
 private:
  MemDepResultKind kind_ = MemDepResultKind::kInvalid;
  const ir::Instruction* inst_ = nullptr;
};
/// 块内依赖查询（§3.2 (6)）。Invalidate：!pa.IsPreserved<MemorySSAAnalysis>()
/// 且 !pa.IsPreserved<CFGAnalyses>() 时清缓存返回 true。
class MemoryDependenceResult {
 public:
  MemDepResult GetDependency(const ir::Instruction& inst);
  void Invalidate(ir::Function& f, const PreservedAnalyses& pa);
};
}  // namespace bcc::opt
// struct MemoryDependenceAnalysis { using Result = MemoryDependenceResult;
//   static constexpr std::string_view kName = "memdep";
//   Result Run(ir::Function&, FunctionAnalysisManager&); }   // 文本名 "memdep"
```

`MemorySSAAnalysis::Result` 的失效规则与 LLVM 一致：`pa` 未保留 `MemorySSAAnalysis`
且未保留 `CFGAnalyses` ⇒ 删缓存。`AAResults` 是无状态 Result（按 `pass-manager.md`
§4.3 的无状态规则失效）。注册（`src/opt/pass_registry.cc`，形式同
`pipeline-builder-and-cli.md` §5）：

```cpp
registry.RegisterFunctionAnalysis("basic-aa",  MakeAnalysis<AliasAnalysis>());
registry.RegisterFunctionAnalysis("memoryssa", MakeAnalysis<MemorySSAAnalysis>());
registry.RegisterFunctionAnalysis("memdep",    MakeAnalysis<MemoryDependenceAnalysis>());
registry.RegisterFunctionPass("aa-eval",            MakePrintPass<AAEvaluator>());
registry.RegisterFunctionPass("print<memoryssa>",   MakePrintPass<MemorySSAPrinterPass>());
registry.RegisterFunctionPass("verify<memoryssa>",  MakePrintPass<MemorySSAVerifierPass>());
```

### 4.3 所有权、生命周期、模块依赖与调用关系

- `AAResults` 无状态；`MemorySSA` 由 `MemorySSAAnalysis` 的 Result 拥有，存活于
  `FunctionAnalysisManager` 缓存；`MemoryPhi/Use/Def` 由 `MemorySSA` 拥有。
- `MemorySSAUpdater` 是栈对象，借用 `MemorySSA&`；不跨 pass 存活。
- 库依赖：`bcc_opt` → `bcc_ir`（无需 `bcc_support`，大小打表不用 APInt）。
- 调用关系：消费者 → `GetResult<MemorySSAAnalysis>(f)` → `MemorySSAWalker`（内部用
  `AAResults`）；`mem2reg/SROA → PointerMayBeCaptured`；`LICM → Updater`。

### 4.4 关键 API 使用示例

```cpp
// DSE：判断 store B 是否完全杀死前一条 store A（同块、大小一致、中间无 may-clobber）
const auto& aa = fam.GetResult<AliasAnalysis>(f);
if (aa.Alias(MemoryLocation::Get(*store_a), MemoryLocation::Get(*store_b)).IsMust())
  EraseDeadStore(*store_a);                       // 消费者文档展开

// LICM：提升 store 到循环外，用 Updater 维护 MemorySSA
MemorySSAUpdater up(mssa);
up.MoveToPlace(def_access, preheader);
// 返回 PreservedAnalyses::None().Preserve<DominatorTreeAnalysis>()
//                    .Preserve<LoopAnalysis>().Preserve<MemorySSAAnalysis>();
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/analysis/alias_analysis.hh`、`src/opt/analysis/alias_analysis.cc` | 新增 | §4.1 AA 全部 + `TypeByteSize` + `STATISTIC` | 核心 |
| `include/bcc/opt/analysis/capture_tracking.hh`、`src/opt/analysis/capture_tracking.cc` | 新增 | 捕获分析 | 逃逸判定 |
| `include/bcc/opt/analysis/memory_ssa.hh`、`src/opt/analysis/memory_ssa.cc`（含 updater） | 新增 | 构建/打印/校验 + Walker + `MemorySSAUpdater` + `STATISTIC` | 核心 |
| `include/bcc/opt/analysis/memory_dep.hh`、`src/opt/analysis/memory_dep.cc` | 新增 | `memdep` | 依赖查询 |
| `include/bcc/opt/analysis/aa_evaluator.hh`、`src/opt/analysis/aa_evaluator.cc` | 新增 | `aa-eval`、`print<alias-sets>`（AliasSetTracker 简化版） | 观测 |
| `src/opt/pass_registry.cc` | 修改：追加 §4.2 注册行 | 注册 | 管线可选 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入上述 `.cc` | 构建 | — |
| `tests/unittest/opt/alias_analysis_test.cc`、`memory_ssa_test.cc`；`tests/regression/opt/{alias,memoryssa}/*.c|.check` | 新增 | §7 | 验证/回归 |

**不修改**：`src/ir/*`、`src/codegen/*`、`include/bcc/ir/*`。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
opt -S -passes='function(mem2reg,print<memoryssa>)' -disable-output a.ll      # §1.4(b)
opt -S -passes='function(mem2reg,print<memoryssa-walker>)' -disable-output a.ll
opt -S -passes='function(mem2reg,verify<memoryssa>)' -disable-output a.ll
opt -S -passes='function(mem2reg,aa-eval)' -disable-output a.ll               # §1.4(c)
opt -S -passes='function(mem2reg,print<alias-sets>)' -disable-output a.ll
# 旧 legacy PM 语法（23.x 不可用，仅历史对照）：opt -basicaa -aa-eval -adce a.ll
```

`aa-eval` 是观测工具（PassRegistry.def:418），不进任何默认管线。

### 6.2 与优化级别的关系

AA/MemorySSA 是**分析**，不属于任何级别；级别只决定消费者：O1 无
`early-cse<memssa>`/`dse`/`memcpyopt`（实测 O2 文本），因此 bcc 的 MemorySSA 只被
O2+ 管线需要（bcc `default<O1>` 的 LICM 以普通 `loop(licm)` 出现，
`optimizer-architecture.md` §6.2）。`-Os`/`-Oz` 跑 O2 管线（架构总览 §6.5）。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印/校验 MemorySSA | `bcc-cc1 -emit-ir -passes='function(mem2reg,print<memoryssa>)' x.c`（`print<memoryssa>` 换 `verify<memoryssa>` 即校验） |
| AA 统计 / 别名集合 | `bcc-cc1 -emit-ir -passes='function(mem2reg,aa-eval)' x.c`（换 `print<alias-sets>`） |
| 依赖查询 | `bcc-cc1 -emit-ir -passes='function(mem2reg,print<memdep>)' x.c`（新增 print pass） |
| 逃逸统计 | `bcc-cc1 -emit-ir -O2 -stats x.c` 中的 `capture-NumCaptured/NumNonCapturing` |

无 `-Xopt` 调节项（首版不暴露预算参数）；`print<...>` 属**观测 pass** 不进默认管线；
分析**仅随消费者级别生效**。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

**AA 真值表**（断言 `Alias()` 结果）：

| # | 指针对 | 预期 | 样例 |
|---|---|---|---|
| A1 | alloca × alloca | `kNoAlias` | `pair` 中 `%local` vs `%local2` |
| A2/A3 | 同一 alloca 的不同/相同字段 GEP | `kNoAlias` / `kMustAlias` | `field`：`s->a` vs `s->b` / 两处 `s->a` |
| A4/A5 | union `bytes[0]`(i8) vs 整体 i32 读 / vs `bytes[1]` | `kPartialAlias` / `kNoAlias` | `pun` |
| A6 | 参数 × global | `kMayAlias` | `pair`：`%p` vs `@g_cnt` |
| A7/A8 | 未逃逸 / 已逃逸 alloca × global 或参数 | `kNoAlias` / `kMayAlias` | 地址未传出的局部 / `mem2reg_escape.c` 的 `%x` |
| A9 | GEP 非常量下标 × 基址 | `kMayAlias`（保守） | `a[i]` vs `@a` |
| A10 | 指针 icmp 存在不改变结果 | 同 A6/A9 | 手搭 IR |
| A11 | 数组相邻常量下标 | `kNoAlias` | `a[0]` vs `a[1]` |

**MemorySSA 标注**（对照 §1.4 实测）：

| # | 场景 | 预期 |
|---|---|---|
| M1/M2 | store 后同址 load / 不同字段 store→load | load 指向该 store / 越过不重叠 store（`field` 实测 `MemoryUse(1)` 而非 2） |
| M3/M4 | 循环内 store→load / 只读全局 | 循环头 `MemoryPhi`（§1.4(b)） / load 优化到 `liveOnEntry`（`arr_sum.c`） |
| M5/M6 | call 后 load / 不可达块中的 store | defining = call 的 def / 标注存在但不进可达区 phi 放置 |
| M7/M8 | Updater 删 store / 跨块移动 | load 指向上游、`verify<memoryssa>` 过 / `MoveToPlace` 后 phi/def 链一致 |

**捕获分析**：call 实参（逃逸）、store 到全局（逃逸）、仅 GEP+load/store（未逃逸）、
ptrtoint（逃逸）、预算超限（逃逸）。

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/alias_analysis_test.cc（节选）
TEST_F(OptTest, AAFieldGEPsOfSameStructAreNoAlias) {
  Lower("struct S { int a; int b; };"
        "int field(struct S *s, int v) { s->a = v; s->b = v + 1; return s->a; }");
  const auto& aa = RunAnalysis<AliasAnalysis>(*module().GetFunction("field"));
  auto a = MemoryLocation::GetBeforeOrAfter(FindGEPByField(module(), "field", 0));
  auto b = MemoryLocation::GetBeforeOrAfter(FindGEPByField(module(), "field", 1));
  EXPECT_EQ(aa.Alias(a, b).kind, AliasResultKind::kNoAlias);           // A2
}

// tests/unittest/opt/memory_ssa_test.cc（节选，对照 §1.4(b)）
TEST_F(OptTest, MemSSALoopStoreLoadHasPhi) {
  Lower("int g; int f(int n) { int acc = 0;"
        "  for (int i = 0; i < n; i++) { g = i; acc += g; } return acc; }");
  Run("function(mem2reg)");
  const auto& r = RunAnalysis<MemorySSAAnalysis>(*module().GetFunction("f"));
  std::string text = PrintMemorySSA(r);
  EXPECT_TRUE(Contains(text, "MemoryPhi"));                            // M3
  EXPECT_TRUE(Contains(text, "store i32 %i.0, ptr @g"));
}
```

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier | 本层不改 IR；消费者由其自身文档的 §7 覆盖。`verify<memoryssa>`：每个 Use/Def 的 definingAccess 支配该访问点；每个 MemoryPhi 入口数 == 前驱边数（多边计重数） |
| AA soundness | `aa-eval` 全指针对计数 + §7.1 真值表逐条断言；后期随机程序 + "MustAlias ⇒ 运行时地址相等"断言（差分执行） |
| LLVM 交叉对照 | 同一 bcc IR 下比较 `print<memoryssa>` 的 def-use 结构（§1.4 为实测基准）；AA 只比较 `aa-eval` 的占比（LLVM 提供者更多，占比是弱断言） |
| 差分执行 | 消费者 pass 文档负责；本层不改 IR，无需执行差分 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/alias_analysis_test.cc     # A1–A11 + 捕获分析
tests/unittest/opt/memory_ssa_test.cc         # M1–M8 + Updater
tests/regression/opt/alias/pair.c|.check      # aa-eval 计数行断言
tests/regression/opt/alias/field.c|.check     # print<alias-sets> 集合断言
tests/regression/opt/memoryssa/loop.c|.check  # print<memoryssa> 输出断言
tests/regression/opt/memoryssa/pun.c|.check   # union 部分/完全重叠
```

经 `gtest_discover_tests` 进 ctest（前置：`testing-and-verification.md` V0/V2）；`.check`
用 FileCheck-lite 断言 `MemoryUse(`/`MemoryDef(`/`MemoryPhi(` 的存在与顺序。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/analysis/*.cc`，`observability.md` §4.1 的 `STATISTIC`）：

| 统计量 | 含义 |
|---|---|
| `basic-aa-NumQueries` / `Num{No,May,Partial,Must}Alias` | 查询与结果分布 |
| `capture-NumCaptured` / `NumNonCapturing` | 捕获结论分布 |
| `memoryssa-Num{Accesses,Defs,Uses,Phis}` / `memoryssa-walker-Num{SkippedByAA,PhiTraversals}` | 图规模与 walker 工作量（调优用） |

**分析结果打印**（`print<memoryssa>` 格式与 LLVM 相同，§1.4(b) 为实测基准）。
以下为 LLVM 23.1.8 对样例族的真实输出（`aa-eval`；`print<alias-sets>` 输出
`AliasSet[…] must alias, Mod/Ref  Memory locations: (ptr %a, precise(4)), (ptr %a1,
precise(4))` 一类的集合行，节选见 §1.4(c)）：

```sh
===== Alias Analysis Evaluator Report =====
  9 Total Alias Queries Performed
  3 no alias responses (33.3%)
  3 may alias responses (33.3%)
  1 partial alias responses (11.1%)
  2 must alias responses (22.2%)
```

`verify<memoryssa>` 失败时输出首个不一致（"MemoryUse(3) at %bb4 is not dominated by
its defining access"）。分析本身无 remark（消费者各自发）。查看"谁消费了分析"：
`-print-after=<消费者>`、`-print-changed=diff`（`observability.md` §6）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| A1 `MemoryLocation` + `TypeByteSize` + `AliasResult` | `ir-mutation-foundation.md` | `alias_analysis.hh/.cc` 数据类型 | 大小打表 10 类类型全对 |
| A2 `BasicAA`（同基址区间 + 对象级）+ 捕获分析 | A1, `cfg-and-dominator-analysis.md` | `Disjoint`、`capture_tracking.*` | A1–A11；mem2reg 的 `kEscapedAddress` 判定复用一致 |
| A3 `AAResults` 门面 + `basic-aa` 注册 | A2 | 注册行 | `aa-eval` 四行汇总可用 |
| A4 MemorySSA 构建 | A3, 支配边界 | `memory_ssa.cc` | M1–M6；输出与 §1.4 结构一致 |
| A5 Walker | A4 | `GetClobberingMemoryAccess` | `mssa_loop.c`/`arr_sum.c` 同 LLVM；统计就位 |
| A6 Updater + `verify<memoryssa>` | A5 | `memory_ssa_updater.cc` | M7、M8 |
| A7 `memdep`（块内） | A3 | `memory_dep.cc` | 块内依赖与手算一致 |
| A8 消费者集成 | 各消费者文档 | — | 各文档验收 |

**完成定义**：

1. §7.1 真值表 A1–A11 与 M1–M8 全部通过；`print<memoryssa>` 对 §1.4 的样例输出与
   LLVM 23.1.8 的 def/phi 结构逐条一致（允许 id 编号不同）。
2. `aa-eval`、`print<alias-sets>`、`print<memoryssa>`、`verify<memoryssa>` 四个观测
   入口可用，格式与 §8 示例一致。
3. R1 闸门：`IsMemorySafeToOptimize` 存在且恒 false 有测试固化（防消费者误启用）。
4. 回归：`tests/regression/opt/{alias,memoryssa}/` 全绿并进 ctest。

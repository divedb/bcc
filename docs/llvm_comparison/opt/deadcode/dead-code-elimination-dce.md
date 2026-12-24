# 死指令消除（dce：Dead Code Elimination）

> 删除"结果无人使用、且没有可观察副作用"的指令，并沿操作数级联删除因此新死亡的指令。
> 它定义了 bcc 优化器全套死代码类 pass（ADCE/BDCE/DSE/GVN 的死值清理）共用的判定原语
> `IsInstructionTriviallyDead` / `SideEffects`，是 C 类（死代码与死存储消除）的地基。
>
> | 项 | 内容 |
> |---|---|
> | 优化名称 | 死指令消除 |
> | 类别 | 死代码与死存储消除（`docs/llvm_comparison/README.md` 分类 C） |
> | LLVM Pass | `dce`（`DCEPass`） |
> | 命令行 | `opt -passes=dce`；clang 无独立开关（死指令由管线内 instcombine/simplifycfg/adce 清理） |
> | 文档类型 | 独立 pass |
> | 依赖 | `ir-mutation-foundation.md`（`Use` 链表、`EraseInstruction`）；被 `aggressive-dead-code-elimination-adce.md`、`bit-tracking-dead-code-elimination-bdce.md` 引用其原语 |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 优化原理（Optimization Overview）

### 1.1 名称、目标与基本原理

**名称**：Dead Code Elimination（死指令消除；LLVM 文件头注释区分了两个概念——
"Dead Inst Elimination"（单遍扫描删除显然死亡的指令）与 "Dead Code Elimination"
（对被删指令的使用者做复查，直到不动点，`llvm/lib/Transforms/Scalar/DCE.cpp:9-14`）。
23.x 的 `dce` pass 是后者）。

**目标**：删除满足两个条件的指令：

1. **结果无人使用**：`use_empty()`（操作数槽位 use 链表为空，`ir-mutation-foundation.md` §4.2）；
2. **无可观察副作用**：不写内存、不调用可能产生副作用的函数、不是终结指令（终结指令控制
   程序是否继续执行，删除即改变行为）。

**基本原理**（传递闭包）：删除一条指令后，它的操作数可能因此变成"无使用"——
对每个操作数复查条件 1/2，把新死亡的加入工作表，直到工作表为空。LLVM 的实现还有一个
关键细节：删除指令前**先把它的操作数槽位逐个置空**（`DCE.cpp:67-70`），每置空一个就检查
该操作数是否恰好因此变成无使用——因为一条指令可能多次使用同一个操作数（如 `sub i32 %x, %x`），
只有当"本次置空是最后一次使用"时操作数才真正死亡（`DCE.cpp:71` 的 `I == OpV` 自用判断）。

**适用场景**：语句位置的纯计算（C 的"被丢弃值的表达式语句"，如 `a + 1;`）、变量写入后
从未读取的计算链、被上游 pass（mem2reg/SCCP/InstCombine）删掉唯一使用者后遗留的计算、
无使用的 alloca。

### 1.2 触发条件、前置条件与限制

**前置基础设施**：

| # | 条件 | 状态 |
|---|---|---|
| C1 | `Value::UseEmpty()` / `uses()` 可枚举使用者 | `ir-mutation-foundation.md` §4.2（提案） |
| C2 | 指令可从所属块删除（`BasicBlock::EraseInstruction`，断言无使用） | `ir-mutation-foundation.md` §4.4（提案） |
| C3 | 每条指令有"副作用分类"谓词 | 本文档 §4.1 定义（bcc 现无任何等价接口，`include/bcc/ir/instruction.hh` 全文无 `mayHaveSideEffects`/`mayReadOrWriteMemory`/`isSafeToRemove`） |

**bcc IR 下的限制（如实列出，全部实测核实）**：

| # | 限制 | 原因 |
|---|---|---|
| L1 | **`store` 恒不可删**（即使存储值从未被读取） | 删除对内存的写入是 DSE 的领域；且 bcc 无 volatile 标志（F16，红线 R1），无法证明某 store 可安全消除 |
| L2 | **`call` 恒不可删** | 无函数属性（F17，红线 R6）：任何 call 都可能读写内存、可能不返回 |
| L3 | **`load` 默认不可删**（结果无人使用也不删） | 同 R1：bcc 无法区分 volatile 读；`volatile int x; (void)x;` 在 IR 上与非 volatile 完全同形 |
| L4 | 纯 dce 在 `-O0` alloca 形态上能删的东西有限 | codegen 形态（F10）下几乎每条计算都流入某个 `store`（副作用根），级联在 store 处终止——LLVM 实测相同（§1.3 (b1)） |
| L5 | 不改 CFG：不删除不可达块、不重写死分支 | 那是 `unreachableblockelim`（本目录姊妹文档）与 `adce` 的工作 |
| L6 | 不删除"死存储"（`x = 5; x = u;` 中前者） | 判定需要内存依赖分析（memdep/DSE），本 pass 只有 use 链 |

**边界与红线**：volatile（R1）——L3 是它的直接体现，解除条件是
`ir-extensions-roadmap.md` §3.2 的 volatile/atomic 标志落地；溢出语义（R2）与本 pass 无关
（删除整条指令不改变保留指令的模 2^n 语义）；浮点（R3）同理。

### 1.3 优化前后 IR 对比

**(a) 优化前：真实 bcc `-O0` 输出**（`bcc-cc1 -emit-ir /tmp/optdoc/samples/dce_local.c`，
源码：`int f(int a){ int t=a*3; int u=t+7; a+1; a*2; int x=5; x=u; return a; }`）：

```llvm
define i32 @f(i32 %a) {
entry:
  %retval = alloca i32, align 4
  %a.addr = alloca i32, align 4
  %t = alloca i32, align 4
  %u = alloca i32, align 4
  %x = alloca i32, align 4
  store i32 %a, ptr %a.addr, align 4
  %0 = load i32, ptr %a.addr, align 4
  %mul = mul i32 %0, 3
  store i32 %mul, ptr %t, align 4
  %1 = load i32, ptr %t, align 4
  %add = add i32 %1, 7
  store i32 %add, ptr %u, align 4
  %2 = load i32, ptr %a.addr, align 4
  %add1 = add i32 %2, 1
  %3 = load i32, ptr %a.addr, align 4
  %mul1 = mul i32 %3, 2
  store i32 5, ptr %x, align 4
  %4 = load i32, ptr %u, align 4
  store i32 %4, ptr %x, align 4
  %5 = load i32, ptr %a.addr, align 4
  store i32 %5, ptr %retval, align 4
  br label %return

6:
  br label %return

return:
  %7 = load i32, ptr %retval, align 4
  ret i32 %7
}
```

要点：`a+1;` 与 `a*2;` 是表达式语句（`EmitIgnoredExpr` 只发射计算、丢弃结果，
`src/codegen/codegen_expr.cc:1121-1135`），所以 `%add1`/`%mul1` 在 `-O0` 就是死的；
`%x` 被写两次、从未读（`store i32 5` 是死存储）；块 `6:` 是 `return` 后的匿名不可达块
（F11，`src/codegen/codegen_stmt.cc:214-217`）。

**(b) LLVM 23.1.8 实测**（`opt -S -passes='function(dce)'`，官方 23.1.8 release 构建）：

```llvm
define i32 @f(i32 %a) {
entry:
  %retval = alloca i32, align 4
  %a.addr = alloca i32, align 4
  %t = alloca i32, align 4
  %u = alloca i32, align 4
  %x = alloca i32, align 4
  store i32 %a, ptr %a.addr, align 4
  %0 = load i32, ptr %a.addr, align 4
  %mul = mul i32 %0, 3
  store i32 %mul, ptr %t, align 4
  %1 = load i32, ptr %t, align 4
  %add = add i32 %1, 7
  store i32 %add, ptr %u, align 4
  store i32 5, ptr %x, align 4
  %2 = load i32, ptr %u, align 4
  store i32 %2, ptr %x, align 4
  %3 = load i32, ptr %a.addr, align 4
  store i32 %3, ptr %retval, align 4
  br label %return

4:                                                ; No predecessors!
  br label %return

return:                                           ; preds = %4, %entry
  %5 = load i32, ptr %retval, align 4
  ret i32 %5
}
```

dce 删除了 4 条指令：`%add1`、`%mul1` 以及**级联死亡的两条喂它们的 load**（LLVM 允许删
非 volatile load）。保留的正好是边界：两条死存储（`store i32 5, ptr %x` 及其覆盖者）、
不可达块 `4:`、全部 alloca。

**(b2) 先 mem2reg 再 dce 的级联**（`opt -S -passes='function(mem2reg,dce)'`；输入为
`/tmp/optdoc/samples/dce_memload.c`：`int f(int a, int *p){ int t = *p + 1; return a; }`）。
mem2reg 提升 `%t` 时删除了 `store i32 %add, ptr %t`，于是 `%add = add i32 %0, 1` 与
喂它的 `%0 = load i32, ptr %p` 变成无使用——dce 随即删除它们。mem2reg 单独运行时函数仍含
这 2 条死指令，加 dce 后 entry 只剩 `br label %return`（两条指令全消失）。

**(c) bcc 目标 IR**（**目标，非实测**；管线 `function(dce)`，R1 解除前的保守判定）：

```llvm
define i32 @f(i32 %a) {
entry:
  %retval = alloca i32, align 4
  %a.addr = alloca i32, align 4
  %t = alloca i32, align 4
  %u = alloca i32, align 4
  %x = alloca i32, align 4
  store i32 %a, ptr %a.addr, align 4
  %0 = load i32, ptr %a.addr, align 4
  %mul = mul i32 %0, 3
  store i32 %mul, ptr %t, align 4
  %1 = load i32, ptr %t, align 4
  %add = add i32 %1, 7
  store i32 %add, ptr %u, align 4
  %2 = load i32, ptr %a.addr, align 4
  %3 = load i32, ptr %a.addr, align 4
  store i32 5, ptr %x, align 4
  %4 = load i32, ptr %u, align 4
  store i32 %4, ptr %x, align 4
  %5 = load i32, ptr %a.addr, align 4
  store i32 %5, ptr %retval, align 4
  br label %return

6:
  br label %return

return:
  %7 = load i32, ptr %retval, align 4
  ret i32 %7
}
```

与 (b) 的唯一差异：bcc 的保守判定**保留两条无使用的 load**（限制 L3，红线 R1），
只删除 `%add1`/`%mul1` 两条纯计算。`ir-extensions-roadmap.md` §3.2 的 volatile 标志落地
并把 `DceOptions::allow_load_removal` 打开后，bcc 目标与 (b) 逐指令一致（仅槽位编号与
不可达块编号 `6:`/`4:` 的打印差异——槽位编号随删除重排，属 IRPrinter 行为，非语义差异）。

### 1.4 对编译时间、运行性能与代码体积的影响

| 维度 | 方向 | 量级与依据 |
|---|---|---|
| 编译时间 | 略增 | 一遍指令扫描 + 工作表级联，O(指令数 + 被删指令的操作数数)。LLVM 统计口径：`STATISTIC(DCEEliminated, "Number of insts removed")`（`DCE.cpp:35`） |
| IR 规模 | 减小（本例 -4 条指令） | 实测：`(a)` 中 16 条产出值的指令 → 12 条；`mem2reg` 后的死指令是 dce 的主要输入（§1.3 (b2)） |
| 运行性能 | 正向（很小） | 在 bcc `-O0` 形态上多数计算经 `store` 存活（L4），纯 dce 消除的是不被 store 支撑的孤儿计算与被上游 pass 遗留的死链；真正的大头是 mem2reg/SCCP 之后清理它们的残渣 |
| 代码体积 | 减小 | 每条被删指令少一条后端指令；无展开类增长，方向恒为负 |
| 分析失效 | 小 | 不改 CFG（返回保留 `CFGAnalyses`，`DCE.cpp:113-115`），支配树/循环信息无需重算 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 Pass 名称与源码路径

| 项 | 内容 |
|---|---|
| 注册名 | `FUNCTION_PASS("dce", DCEPass())`（`llvm/lib/Passes/PassRegistry.def:439`） |
| pass 头文件 | `llvm/include/llvm/Transforms/Scalar/DCE.h:23`（`class DCEPass`）；同文件 `:28` 的 `RedundantDbgInstEliminationPass` 只清理重复 debug 指令（bcc 无 DebugLoc，F18，不需要） |
| pass 实现 | `llvm/lib/Transforms/Scalar/DCE.cpp`（147 行）：`DCEInstruction`（`:55`）、`eliminateDeadCode`（`:89`）、`DCEPass::run`（`:109-116`）、legacy 包装（`:119-143`） |
| 判定原语 | `llvm/include/llvm/Transforms/Utils/Local.h:77`（`isInstructionTriviallyDead`）、`:84`（`wouldInstructionBeTriviallyDead`）、`:92`（`wouldInstructionBeTriviallyDeadOnUnusedPaths`，供 sink 类 pass 使用） |
| 原语实现 | `llvm/lib/Transforms/Utils/Local.cpp:403`（`isInstructionTriviallyDead`）、`:422`（`wouldInstructionBeTriviallyDead`：非终结 → 非 EH pad → 非"必然不返回"→ `!mayHaveSideEffects()`，外加若干特例：可删除的 alloc（`:436` 的 `isRemovableAlloc`）、可删的 intrinsic（`:470-517`）、从常量全局的非 volatile load（`:521-530`）） |
| 递归删除工具 | `llvm/include/llvm/Transforms/Utils/Local.h:98,112`；实现 `Local.cpp:535`（单值入口）与 `:569`（`SmallVectorImpl<WeakTrackingVH>&` 工作表版本） |
| 统计 | `STATISTIC(DCEEliminated, "Number of insts removed")`（`DCE.cpp:35`）；调试用 `DEBUG_COUNTER(DCECounter, "dce-transform", …)`（`:36`） |
| 测试目录 | `llvm/test/Transforms/DCE/`（23.x 按 pass 分目录） |

### 2.2 核心算法与关键数据结构

**判定**（`Local.cpp:403-407`）：`use_empty() && wouldInstructionBeTriviallyDead(I, TLI)`。
`wouldInstructionBeTriviallyDead`（`:422`）的判定链，按 bcc 指令集投影：

| LLVM 条件 | bcc 对应 |
|---|---|
| `!I->isTerminator()` | `!inst.IsTerminator()`（`include/bcc/ir/instruction.hh:86-90`） |
| `!I->isEHPad()` | 恒真（bcc 无异常处理，F15） |
| `CallBase` 特例（`isRemovableAlloc`、`isMathLibCallNoop`、free(null)） | 全部不适用（无 intrinsic/内存管理 libcall 识别；R6 下 call 恒有副作用） |
| `!I->willReturn()` 的 intrinsic 特例 | 不适用（同上） |
| `!I->mayHaveSideEffects()` | 本文档 §4.1 的 `ClassifySideEffects`（新增）：bcc 无此接口 |
| 非 volatile load 且指针 stripPointerCasts 后是常量全局（`:521-530`） | 暂不移植：`GlobalVariable::IsConst()` 存在（`include/bcc/ir/value.hh:256`）但 IR 无 volatile 标志（F16），`const volatile` 全局无法排除——随 R1 解除一并考虑 |

**工作表**：`SmallSetVector<Instruction*, 16>`（去重，`DCE.cpp:56,91`）；首次遍历用
`make_early_inc_range`（边遍历边删除安全，`:95`）。**操作数置空**技巧见 §1.1
（`DCE.cpp:67-80`：`setOperand(i, nullptr)` 后，仅当 `OpV->use_empty() && I != OpV` 时把
操作数加入工作表）。

### 2.3 执行流程

```
DCEPass::run(F, AM):                                   # DCE.cpp:109
  TLI = AM.getResult<TargetLibraryAnalysis>(F)
  eliminateDeadCode(F, TLI):                           # DCE.cpp:89
    WorkList = {}
    for I in instructions(F)（early-inc，边走边删）:     # :95
      if I ∉ WorkList: MadeChange |= DCEInstruction(I)  # :98-99
    while WorkList 非空:
      DCEInstruction(WorkList.pop_back())               # :102-105

DCEInstruction(I, WorkList, TLI):                      # :55
  if not isInstructionTriviallyDead(I, TLI): return false
  salvageDebugInfo/salvageKnowledge（bcc 无 debug/metadata，跳过）   # :62-63
  for i in 0..I->getNumOperands():
    OpV = I->getOperand(i); I->setOperand(i, nullptr)   # 置空：本槽位不再是 OpV 的使用
    if !OpV->use_empty() || I == OpV: continue          # 还有别的使用 / 自用
    if OpV 是指令且 trivially dead: WorkList.insert(OpV) # :77-79
  I->eraseFromParent(); ++DCEEliminated                 # :82-83
  return true

返回值：无改动 → PreservedAnalyses::all()；
       有改动 → preserveSet<CFGAnalyses>()              # :109-116
```

### 2.4 依赖的 Analysis Pass 与 Transformation Pass

| 依赖 | 类型 | 用途 |
|---|---|---|
| `TargetLibraryAnalysis`（`targetlibinfo`） | 分析（必需） | `isMathLibCallNoop`/`isRemovableAlloc` 等库函数语义查询；bcc 无 libcall 概念（F15），不需要对应分析 |
| `AssumptionCache` / `AssumeBundleBuilder` | 工具 | `salvageKnowledge`（`DCE.cpp:28,63`）：删除指令时把可用事实转成 `assume`；bcc 无 metadata/assume，跳过 |
| 被引用原语的消费方 | — | `RecursivelyDeleteTriviallyDeadInstructions` 被 InstCombine、SCCP、GVN、LICM 等大量复用；`wouldInstructionBeTriviallyDeadOnUnusedPaths` 被 sink/跳转线程类 pass 使用 |

### 2.5 在 Pass Pipeline 中的位置

`opt -O0/-O1/-O2/-O3 -print-pipeline-passes` 实测：`dce` 出现次数为 **0**（对
`/tmp/optdoc/pipelines/{O0,O1,O2,O3}.txt` 逐个 `grep -o '\bdce\b' | wc -l` 全为 0）。
`-Os`/`-Oz` 走 O2 管线（属性驱动），同样不含。LLVM 默认管线里死指令由
`instcombine`/`simplifycfg`/`bdce`/`adce` 顺带清理，独立的 `dce` 主要用于
`opt -passes=dce` 显式调用与调试。这也解释了 `DCE.h` 把它归为 "Basic Dead Code
Elimination pass"（`DCE.h:22`）。

bcc 的目标管线（`optimizer-architecture.md` §6.2）与之不同：`default<O1>` 的
`function(instsimplify, sccp, bdce, dce, …)` 保留了一个显式的 `dce`——因为 bcc 的
`-O0` 形态有大量孤儿计算（§1.3 (a)），且 bcc 目标 O1 管线比 LLVM 少了 instcombine 的
两轮机会；`default<O2>/<O3>` 不含 `dce`（`adce` 接管）。落地时由 `src/opt/pipeline.cc`
决定（§9 M4）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本 pass 中的角色 |
|---|---|---|
| `Instruction::IsTerminator()`（kBr/kCondBr/kSwitch/kRet/kUnreachable） | `include/bcc/ir/instruction.hh:86-90` | 判定链第一步（LLVM `isTerminator` 的对应物） |
| `Opcode` 全集（无 intrinsic/向量/fneg/frem） | `instruction.hh:15-64` | 副作用分类只需覆盖 17 种指令类 |
| `StoreInst`（操作数 0=值、1=指针）、`LoadInst`、`CallInst`、`AllocaInst` 类 | `instruction.hh:117-173, 359-380` | 副作用分类的依据 |
| `Value::IsConstant()`（kConstantInt..kFunction 连续区间） | `include/bcc/ir/value.hh:45-47` | 操作数若为常量则不可能"新死亡" |
| `BasicBlock::GetInstructions()`（`const unique_ptr<Instruction>&` → 非常裸指针） | `include/bcc/ir/basic_block.hh:42-47` | 遍历并删除指令 |
| `Function::GetBlocks()` / `GetEntryBlock()` / `IsDeclaration()` | `include/bcc/ir/function.hh:38-52` | 函数遍历 |
| `IRContext::GetUndef(type)` | `include/bcc/ir/ir_context.hh:72` | （未来放宽 load 删除时）供 `RecursivelyDelete…` 对残余使用 RAUW；本 pass 本身不需要 |
| `IRPrinter` | `include/bcc/ir/ir_printer.hh:11-14` | 测试断言的打印口径 |

**必须依赖的提案 API（视为"将存在"，均由 `ir-mutation-foundation.md` 提供）**：

| 需要 | 来源 |
|---|---|
| `Value::UseEmpty()/uses()/HasOneUse()`、use 链表 | `ir-mutation-foundation.md` §4.2 |
| `Value::ReplaceAllUsesWith` | 同上 §4.2 |
| `BasicBlock::EraseInstruction`（断言 `UseEmpty()`）、`Instruction::DropAllReferences` | 同上 §4.4 |
| pass 骨架（`PreservedAnalyses`、`FunctionAnalysisManager::GetResult`）、`STATISTIC`、remark | `pass-manager.md` §4、`observability.md` §4 |

**需新增（本文档定义，其他 C/F/G 类文档引用）**：

| 需要 | 状态 |
|---|---|
| `SideEffects` 枚举与 `ClassifySideEffects`（副作用分类谓词；bcc 无 `mayReadOrWriteMemory()`/`mayHaveSideEffects()`/`isSafeToRemove()` 等价物） | 新增（§4.1） |
| `IsInstructionTriviallyDead` / `WouldInstructionBeTriviallyDead` / `DceOptions` | 新增（§4.1） |
| `RecursivelyDeleteTriviallyDeadInstructions` / `EraseInstruction` | 新增（§4.1） |
| `DcePass` + `"dce"` 注册 | 新增（§4.2、§5） |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 副作用判定 | `Instruction::mayHaveSideEffects()` + `TargetLibraryInfo` 的几十条特例 | 一个枚举 `SideEffects` + 一个 switch：`store`→写、`call`→读写、`load`→读（R1 解除前按"读写"处理）、其余纯计算/alloca→纯 | bcc 指令集 17 类（F19）、无 intrinsic/属性（F15/F17/R6）；特例判定没有任何对象 |
| load 删除 | 非 volatile load 无使用即删（`Local.cpp:521-530` 只对常量全局有特判；普通 load 走 `!mayHaveSideEffects`） | **默认不删 load**；`DceOptions::allow_load_removal` 置位后放开 | F16：IR 无法区分 volatile 读，删错即改变可观察行为（R1）；与 mem2reg 文档"volatile 标志为硬前置"同一立场，此处取更保守的默认值 |
| 常量全局 load 删除 | 支持（`:521-530`） | 不移植 | `const volatile` 全局存在且 IR 无法排除；待 R1 解除 |
| 指令删除时的信息挽救 | `salvageDebugInfo`/`salvageKnowledge`（`DCE.cpp:62-63`） | 无 | bcc 无 DebugLoc（F18）、无 metadata/assume（F15） |
| `DebugCounter`（`dce-transform`） | 支持按计数器抽样删除 | 不做 | 调试设施，P3 之后有需要再加 `-Xopt` 开关 |
| 工作表 | `SmallSetVector` + 边遍历边删 | `std::vector` + 先收集后处理（去重交给"再次判定"） | bcc 函数小（百指令级）；两段式避免迭代器失效的细节 |
| 统计量 | `DCEEliminated` | 同名 + 复用 `-stats` 的 `InstrDelta`（`observability.md` §4.2） | 命名约定 §5.1：与 LLVM 对照 |
| 保留集 | `preserveSet<CFGAnalyses>()` | 相同：`None().PreserveSet<CFGAnalyses>()` | 不改 CFG，支配树/循环信息仍有效；AA/MemorySSA 失效（内存内容可能变？不——只删无使用指令，无内存写入；但 LLVM 未保留 AA，bcc 跟随） |

### 3.3 算法流程

```
DcePass::Run(f, fam):
  1. options = 全局 DceOptions（cl 选项，§6.3）
  2. changed = RunImpl(f, options)
  3. 无改动 → All()；有改动 → None().PreserveSet<CFGAnalyses>()

RunImpl(f, options):
  1. worklist = []
     for bb in f.GetBlocks():
       for inst in bb.GetInstructions():          # 先收集，不在遍历中删除
         if IsInstructionTriviallyDead(*inst, options): worklist.push_back(inst)
  2. while worklist 非空:
       inst = worklist.pop_back()
       if !IsInstructionTriviallyDead(*inst, options): continue   # 保险（理论不复活）
       operands = inst.GetOperands() 的副本        # 删除前捕获
       inst.GetParent().EraseInstruction(inst)     # 断言 UseEmpty()；内部 DropAllReferences
       ++DCEEliminated; changed = true
       for op in operands:
         if op 是本函数指令 且 op.UseEmpty()
            且 IsInstructionTriviallyDead(*op, options):
              worklist.push_back(op)
  3. return changed
```

### 3.4 关键伪代码

```cpp
// 判定原语（llvm::isInstructionTriviallyDead，Local.h:77 的 bcc 版）。
// 注意：入口不检查 UseEmpty 的是 Would… 变体；本函数先查使用再查副作用。
bool IsInstructionTriviallyDead(const ir::Instruction& inst,
                                const DceOptions& options) {
  if (!inst.UseEmpty()) return false;
  return WouldInstructionBeTriviallyDead(inst, options);
}

bool WouldInstructionBeTriviallyDead(const ir::Instruction& inst,
                                     const DceOptions& options) {
  if (inst.IsTerminator()) return false;          // instruction.hh:86-90
  switch (ClassifySideEffects(inst)) {
    case SideEffects::kPure:
      return true;                                // 算术/cast/cmp/gep/phi/静态 alloca
    case SideEffects::kMayReadMemory:             // load
      // R1：volatile 标志落地前不删 load。
      return options.allow_load_removal;
    case SideEffects::kMayWriteMemory:            // store：死存储交给 DSE
    case SideEffects::kMayReadWriteMemory:        // call：R6 属性推断落地前恒活
    case SideEffects::kTerminator:
      return false;
  }
  return false;
}

// 级联删除（llvm::RecursivelyDeleteTriviallyDeadInstructions，Local.h:98 的 bcc 版）。
unsigned RecursivelyDeleteTriviallyDeadInstructions(ir::Instruction* inst,
                                                    const DceOptions& options) {
  unsigned removed = 0;
  std::vector<ir::Instruction*> worklist;
  if (inst && IsInstructionTriviallyDead(*inst, options)) worklist.push_back(inst);
  while (!worklist.empty()) {
    ir::Instruction* dead = worklist.back();
    worklist.pop_back();
    const std::vector<const ir::Value*> operands = dead->GetOperands();
    dead->GetParent()->EraseInstruction(dead);    // ir-mutation-foundation.md §4.4
    ++removed;
    for (const ir::Value* op : operands) {
      if (op->IsConstant()) continue;             // 常量/全局不会新死亡
      auto* op_inst = const_cast<ir::Value*>(op)->As<ir::Instruction>();
      if (op_inst && op_inst->UseEmpty() &&
          IsInstructionTriviallyDead(*op_inst, options))
        worklist.push_back(op_inst);
    }
  }
  return removed;
}
```

### 3.5 技术难点、边界条件与潜在风险

| # | 边界/风险 | 处理 |
|---|---|---|
| E1 | **不可达块**（F11：`return`/`break`/`continue`/`goto` 后的匿名块、`sw.body`，几乎每个函数都有） | 不做任何特殊处理：不可达块内的死指令与其他指令一视同仁地删除，但**块本身保留**（§1.3 (b) 实测）；块删除是 `unreachableblockelim` 的工作（R4） |
| E2 | `phi` 结果无人使用 | `phi` 属 `kPure`，可删；删除后入值/入块的使用计数减一，可能级联。phi 前驱块不会因此被删（不涉 CFG） |
| E3 | 自引用指令（`%x = sub i32 %x, %x` 不可能——bcc 不允许操作数未定义；但 phi 可自引用） | LLVM 的 `I == OpV` 判断（`DCE.cpp:71`）：操作数是自己时不进工作表。bcc 对应：`op == inst` 跳过（`EraseInstruction` 后指针比较仍安全） |
| E4 | 同一操作数被使用两次 | `EraseInstruction` 一次性解链全部槽位，操作数的 `UseEmpty()` 判定天然正确；无需 LLVM 的逐槽位置空技巧（那是为了边删边查，bcc 两段式不需要） |
| E5 | volatile（R1） | L3：`load` 默认不可删；`allow_load_removal` 只能在 `ir-extensions-roadmap.md` §3.2 落地后由管线开启 |
| E6 | call（R6） | 恒 `kMayReadWriteMemory`；`function-attributes-inference.md` 落地后可对 `readnone/nounwind` 等函数放宽（本期不做） |
| E7 | 溢出（R2）/浮点（R3） | 不适用：删除整条无使用指令不改变保留指令的语义；不重排、不求值 |
| E8 | 名字依赖（F22） | 禁止：判定只用 opcode 与 use 链结构，不看名字提示 |
| E9 | 遍历中删除指令 | 两段式（先收集快照再处理）；工作表中的指令可能已被级联先行删除——`EraseInstruction` 前以 `GetParent() != nullptr && UseEmpty()` 复查（同一条指令最多入表一次的断言交给 Debug 构建） |
| E10 | 漏报保留集 | 未改动必须返回 `All()`，改动必须 `PreserveSet<CFGAnalyses>()`；`-verify-each` 抓 IR 合法性，保留集错误靠 `pass-manager.md` §5.2 的 code review 清单与差分测试 |

**与 LLVM 的边界差异要在测试中固化**：同一输入上 `opt -passes=dce` 删 load 而 bcc 不删
（§1.3 (b) vs (c)）；交叉对照只比较"纯计算删除集合"，load 的差异是预期行为。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

```cpp
// include/bcc/opt/utils/dead_code.hh（新增）
#pragma once
#include <cstdint>
#include <string_view>
#include <vector>

#include "bcc/ir/instruction.hh"

namespace bcc::opt {

/// Observable effects of one instruction (the bcc counterpart of
/// llvm::Instruction::mayHaveSideEffects/mayReadFromMemory/mayWriteToMemory,
/// llvm/include/llvm/IR/Instruction.h:848-914, restricted to bcc's 17 opcodes).
enum class SideEffects : uint8_t {
  kPure,                 ///< removable when unused: arith/cast/cmp/gep/phi/static alloca
  kMayReadMemory,        ///< load (treated as kMayReadWriteMemory until R1 is lifted)
  kMayWriteMemory,       ///< store
  kMayReadWriteMemory,   ///< call (R6: no function attributes yet)
  kTerminator,           ///< br/switch/ret/unreachable
};

/// The one place that maps opcode → observable effect. bdce/adce/dse/
/// instcombine 文档引用本函数而不是各自 switch。
SideEffects ClassifySideEffects(const ir::Instruction& inst);

/// Knobs shared by the trivially-dead primitives (llvm passes these as the
/// TargetLibraryInfo argument; bcc has no library-info equivalent yet).
struct DceOptions {
  /// R1 前置：只有 ir-extensions-roadmap.md §3.2 的 volatile/atomic 标志落地、
  /// 且本开关由管线显式置位时，才允许删除无使用的 load。默认 false。
  bool allow_load_removal = false;
};

/// llvm::isInstructionTriviallyDead (llvm/include/llvm/Transforms/Utils/Local.h:77):
/// result unused AND no observable side effects.
bool IsInstructionTriviallyDead(const ir::Instruction& inst,
                                const DceOptions& options = {});
/// Same decision assuming the use count were 0 (Local.h:84).
bool WouldInstructionBeTriviallyDead(const ir::Instruction& inst,
                                     const DceOptions& options = {});

/// llvm::RecursivelyDeleteTriviallyDeadInstructions (Local.h:98/112). `inst`
/// must satisfy IsInstructionTriviallyDead. Deletes `inst` and every operand
/// that becomes trivially dead in turn. Returns the number of erased
/// instructions.
unsigned RecursivelyDeleteTriviallyDeadInstructions(
    ir::Instruction* inst, const DceOptions& options = {});
/// Vector entry point for callers that collected several dead instructions
/// (Local.h:112). Every element must be trivially dead on entry.
unsigned RecursivelyDeleteTriviallyDeadInstructions(
    std::vector<ir::Instruction*> dead, const DceOptions& options = {});

/// Erase one provably-unused instruction: asserts UseEmpty(), unlinks it from
/// its parent block (ir-mutation-foundation.md §4.4). The opt-layer wrapper of
/// llvm::Instruction::eraseFromParent as used at DCE.cpp:82 — other dead-code
/// passes call this instead of touching the block API directly.
void EraseInstruction(ir::Instruction* inst);

}  // namespace bcc::opt
```

### 4.2 Pass 与内部类定义

```cpp
// include/bcc/opt/scalar/dce_pass.hh（新增）
#pragma once
#include <string_view>

#include "bcc/opt/analysis.hh"
#include "bcc/opt/pass_manager.hh"
#include "bcc/opt/utils/dead_code.hh"

namespace bcc::opt {

/// llvm::DCEPass (llvm/include/llvm/Transforms/Scalar/DCE.h:23),
/// registered as "dce" (llvm/lib/Passes/PassRegistry.def:439).
struct DcePass {
  static constexpr std::string_view kName = "dce";
  static bool IsRequired() { return false; }

  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam) {
    (void)fam;                                    // 无分析依赖（LLVM 取 TLI；bcc 无）
    bool changed = RunImpl(f, DceOptions());
    if (!changed) return PreservedAnalyses::All();
    // CFG untouched: dominator tree / loop info stay valid (DCE.cpp:113-115).
    return PreservedAnalyses::None().PreserveSet<CFGAnalyses>();
  }

 private:
  bool RunImpl(ir::Function& f, const DceOptions& options);
};

}  // namespace bcc::opt
```

实现文件 `src/opt/utils/dead_code.cc`、`src/opt/scalar/dce_pass.cc`：`#define DEBUG_TYPE "dce"`
后 `STATISTIC(DCEEliminated, "Number of insts removed")`（与 `DCE.cpp:35` 同名同义）。

### 4.3 所有权、生命周期、模块依赖与调用关系

- 全部原语与 pass 是无状态自由函数/结构体；没有需要管理生命周期的对象。
- 被删指令由其所属 `BasicBlock` 的 `unique_ptr` 析构（`basic_block.hh:62` 的 `insts_`）；
  删除前 `UseEmpty()` 断言（`ir-mutation-foundation.md` §3.3 不变量 5）。
- 模块依赖：`bcc_opt` → `bcc_ir`（现状不变，无新增 CMake 依赖——不需要 `bcc_support` 的
  `APInt/APFloat`，本 pass 不求值）。
- 调用关系：`DcePass::Run → RunImpl → IsInstructionTriviallyDead → ClassifySideEffects`；
  删除经 `BasicBlock::EraseInstruction → Instruction::DropAllReferences → Use::RemoveFromList`
  （`ir-mutation-foundation.md` §4.7）。`adce`/`bdce`/`dse`/`instcombine` 等后续 pass 复用
  `ClassifySideEffects`/`RecursivelyDeleteTriviallyDeadInstructions`。

### 4.4 关键 API 使用示例

```cpp
// 1) 单元测试：直接驱动 pass 管线（testing-and-verification.md §3.1 的 OptTest）
Lower("int f(int a) { a + 1; a * 2; return a; }");
EXPECT_TRUE(Run("function(dce)"));
EXPECT_EQ(Count(IR("f"), "add i32"), 0u);
EXPECT_EQ(Count(IR("f"), "mul i32"), 0u);

// 2) 其他 pass 内复用原语：把一条已知死亡的指令及其依赖链删干净
if (opt::IsInstructionTriviallyDead(*dead_gep, opt::DceOptions{}))
  opt::RecursivelyDeleteTriviallyDeadInstructions(dead_gep);

// 3) adce 的删除阶段复用（见 aggressive-dead-code-elimination-adce.md §4）：
//    活跃性算完后，对每个非活指令调 opt::EraseInstruction（一次性批量删，
//    LLVM 用 dropAllReferences + eraseFromParent 两步，ADCE.cpp:487-493）。
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/opt/utils/dead_code.hh` | 新增 | `SideEffects`、`ClassifySideEffects`、`DceOptions`、`IsInstructionTriviallyDead`、`WouldInstructionBeTriviallyDead`、`RecursivelyDeleteTriviallyDeadInstructions`、`EraseInstruction` | 死代码判定原语（C/F/G 类共用，本文档定义） |
| `src/opt/utils/dead_code.cc` | 新增 | 原语实现 + `STATISTIC(DCEEliminated, …)` | 实现 |
| `include/bcc/opt/scalar/dce_pass.hh` | 新增 | `DcePass` | pass 包装 |
| `src/opt/scalar/dce_pass.cc` | 新增 | `DcePass::Run/RunImpl` | 注册入口 |
| `src/opt/pass_registry.cc` | 修改：追加 `registry.RegisterFunctionPass("dce", [](FunctionPassManager& fpm, PassRegistry::Params, const PipelineOptions&) { fpm.AddPass(DcePass()); });` | 文本管线可选中（`opt -passes=dce` 对应） | 注册 |
| `src/opt/pipeline.cc` | 修改：`BuildFunctionSimplificationPipeline` 的 O1 变体在 `bdce` 之后插入 `dce`（`optimizer-architecture.md` §6.2 的 `function(instsimplify, sccp, bdce, dce, …)`）；O2/O3 不加 | 级别归属 | bcc 目标管线 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入上述两个 `.cc` | 构建 | — |
| `tests/unittest/opt/dce_test.cc` | 新增 | §7.2 的用例 | 验证 |
| `tests/regression/opt/dce/ignored-expr.c|.check` 等 | 新增 | §7.4 的回归用例 | 回归 |
| `tests/CMakeLists.txt` | 修改：测试文件加入 `bcc_opt_test`、`add_subdirectory(regression/opt)` | 接入 | — |

**不修改**：`src/ir/*`、`src/codegen/*`（所需 API 由 `ir-mutation-foundation.md` 一次性提供）。
依赖关系：`bcc_opt` → `bcc_ir`（不变）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 单独运行（新 PM 语法；实测 -passes=dce 自动包裹为 function(dce)）
opt -S -passes=dce -o after.ll before.ll

# 观察前后 IR（-print-after-all 实测可用；过滤式 -print-after=<类名> 在 23.1.8
# 官方构建上实测无输出，因此用 -print-after-all）
opt -S -passes=dce -print-before-all -print-after-all -disable-output before.ll

# 在默认管线中出现与否（实测：所有级别计数为 0）
opt -O2 -print-pipeline-passes -disable-output before.ll | tr ',' '\n' | grep -c '\bdce\b'

# 与本目录姊妹 pass 组合（实测可用）
opt -S -passes='function(dce,unreachableblockelim)' -o out.ll before.ll

# 与 LLVM ≤ 12 的旧语法对比（23.x 已报错：-passname 语法移除）
opt -dce -S before.ll   # error: The 'opt -passname' syntax ... is not supported
```

clang 没有控制 dce 的独立开关；死指令在 `-O1+` 管线里由 instcombine/simplifycfg/adce
顺带清理，`-O0` 不做任何死指令清理。

### 6.2 与优化级别的关系

| 级别 | LLVM | bcc 目标 |
|---|---|---|
| `-O0` | 不运行 | 不进入优化器（架构总览 §6.1） |
| `-O1/-O2/-O3` | 不在管线（实测 0 次） | O1：含一个显式 `dce`（架构总览 §6.2，`pipeline.cc` 落地）；O2/O3：不含（`adce` 接管） |
| `-Os`/`-Oz` | 同 O2（属性驱动） | 同 O2 |
| 复现命令 | `for f in O0 O1 O2 O3; do grep -o '\bdce\b' /tmp/optdoc/pipelines/$f.txt \| wc -l; done` → 全 0 | `bcc-cc1 -emit-ir -O1 -print-pipeline-passes x.c` → 文本含 `dce`（M4 落地后） |

归属类型：**独立 pass**（可 `-passes=dce` 单独运行）；在 bcc 目标管线中"仅随级别生效"
（O1），可被 `-disable-dce` 剔除。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 单独运行 | `bcc-cc1 -emit-ir -passes=dce t.c` |
| 先提升再清死链（推荐路径） | `bcc-cc1 -emit-ir -passes='function(mem2reg,dce)' t.c` |
| 默认管线 | `bcc-cc1 -emit-ir -O1 t.c`（O1 函数化简管线含 `dce`） |
| 禁用 | `bcc-cc1 -emit-ir -O1 -disable-dce t.c` |
| R1 解除后放开 load 删除 | `bcc-cc1 -emit-ir -O1 -Xopt -dce-allow-load-removal=true t.c`（选项默认 false，见下） |
| 查看统计 | `bcc-cc1 -emit-ir -passes=dce -stats t.c 2>&1 >/dev/null \| grep dce` |
| 看删了什么 | `bcc-cc1 -emit-ir -passes=dce -print-before=dce -print-after=dce t.c` |

调节选项（`-Xopt` 注册表，`pipeline-builder-and-cli.md` §4.2 的 `cl::BoolOpt`）：

| 选项 | 默认 | 说明 |
|---|---|---|
| `dce-allow-load-removal` | `false` | R1（volatile 标志）落地前置 true；对应 `DceOptions::allow_load_removal` |

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 输入要点 | 预期 |
|---|---|---|---|---|
| T1 | 表达式语句的死计算 | 正常 | `int f(int a){ a+1; a*2; return a; }` | `add i32`/`mul i32` 均为 0 条；两条 `load i32, ptr %a.addr` **保留**（L3） |
| T2 | 级联死亡 | 正常 | §1.3 (b2) 的 `int t = *p + 1;`（mem2reg 之后） | 管线 `function(mem2reg,dce)` 后 entry 无 `add`/无 `load i32, ptr %p`；仅 `function(mem2reg)` 时二者仍在 |
| T3 | 变量链死亡、被 store 支撑 | 边界（L4） | §1.3 (a) 的 `t`/`u` 链 | `mul`/`add` **保留**（store 是副作用根） |
| T4 | 死存储 | 不触发（L1/L6） | `int x=5; x=u;` | 两条 `store` 都在；`-pass-remarks-analysis=dce` 说明 store 由 DSE 负责 |
| T5 | call | 不触发（L2/R6） | `int f(void){ g(); return 0; }`（`g` 有定义） | `call` 保留 |
| T6 | 无使用的 alloca | 正常 | `int f(void){ int x; return 0; }`（`x` 从未读写） | `%x = alloca` 被删（alloca 属 `kPure`；静态大小，F19） |
| T7 | 无使用的 phi | 正常 | `int f(int c){ int r = c ? 1 : 2; return 0; }` | 汇合块 phi 被删；`br` 保留（不改 CFG） |
| T8 | 不可达块内的死指令 | 边界（E1/R4） | §1.3 (a) 的块 `6:` | 块保留（`br label %return` 仍在）；`unreachableblockelim` 负责删块 |
| T9 | 自引用 phi | 边界（E3） | IRBuilder 手搭 `phi` 自 feeding（不可达环） | 不死循环、不误删有使用者 |
| T10 | R1：volatile 局部 | 错误场景 | `volatile int x = 1; (void)x; return 0;` | 标志落地前：测试标记 `DISABLED_`（IR 同形无法断言）；落地后：load 不删且可被 `allow_load_removal=false` 覆盖 |
| T11 | 无变化 | 不触发 | `void f(void){}` / 只有 `ret void` | `Run` 返回 false；保留集 `All()`；`-print-changed` 显示 `ignored` |
| T12 | 保留集正确性 | 正确性 | `function(dce,verify)` 显式串接 + `-verify-each` | Verifier 全绿；domtree 若已缓存则仍一致（CFGAnalyses 保留） |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/dce_test.cc（节选）
#include "bcc/opt/ir_stats.hh"
#include "opt_test.hh"
#include "gtest/gtest.h"

namespace bcc {

TEST_F(OptTest, Dce RemovesIgnoredExprComputationsButKeepsLoads) {
  Lower("int f(int a) { a + 1; a * 2; return a; }");
  EXPECT_TRUE(Run("function(dce)"));                 // T1
  std::string ir = IR("f");
  EXPECT_EQ(Count(ir, "add i32"), 0u);
  EXPECT_EQ(Count(ir, "mul i32"), 0u);
  EXPECT_EQ(Count(ir, "load i32"), 2u);              // L3：R1 解除前不删 load
}

TEST_F(OptTest, Dce CascadesAfterMem2Reg) {
  Lower("int f(int a, int *p) { int t = *p + 1; return a; }");
  EXPECT_TRUE(Run("function(mem2reg,dce)"));         // T2
  std::string ir = IR("f");
  EXPECT_EQ(Count(ir, "load i32, ptr %p"), 0u);
  EXPECT_EQ(Count(ir, "add i32"), 0u);
  // 反向对照：不加 dce 时两条指令仍在（先跑 mem2reg 单独管线）
}

TEST_F(OptTest, Dce KeepsStoreSupportedChains) {
  Lower("int f(int a) { int t = a * 3; int u = t + 7; return a; }");
  EXPECT_FALSE(Run("function(dce)"));                // T3：store 支撑，无改动
  EXPECT_EQ(opt::CollectIRStats(*module().GetFunction("f")).stores, 3u);
}

TEST_F(OptTest, Dce RemovesDeadAllocaAndPhi) {
  Lower("int f(int c) { int x; int r = c ? 1 : 2; return 0; }");
  EXPECT_TRUE(Run("function(dce)"));                 // T6/T7
  std::string ir = IR("f");
  EXPECT_EQ(Count(ir, "alloca"), 0u);                // %x 无使用
  EXPECT_EQ(Count(ir, "phi i32"), 0u);
  EXPECT_EQ(Count(ir, "br i1"), 1u);                 // CFG 未被改
}

TEST_F(OptTest, Dce NoChangeOnEmptyFunction) {
  Lower("void f(void) { }");
  EXPECT_FALSE(Run("function(dce)"));                // T11
  EXPECT_TRUE(Remarks().empty());
}
}  // namespace bcc
```

预期 IR 事实以 §1.3 的实测为准；断言只查结构（`testing-and-verification.md` §3.1 约定）。

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier + `-verify-each` | `OptTest::Run` 前后跑 `ir::VerifyModule`（`ir-verifier.md` §4.1）；删除类 pass 的风险（悬空操作数、漏 RAUW）由 use 链断言 + V12 覆盖 |
| 差分执行 | `tests/differential/opt_diff_test.sh`：`-O0` vs `-passes='function(mem2reg,dce)'`，语料含表达式语句、死存储、循环（T1–T4 场景的可执行版本） |
| LLVM 交叉对照 | 同一 `.ll` 喂 `opt -passes=dce`：**纯计算删除集合必须一致**；load 的差异是文档化的预期分歧（§3.5），对照脚本跳过 load 计数 |
| 穷举 | 不适用（删除类变换无数值语义）；以差分执行替代 |
| 统计自洽 | `DCEEliminated == InstrDelta（before-after）`（删除不新增指令） |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/dce_test.cc                    # §7.2，加入 bcc_opt_test
tests/regression/opt/dce/ignored-expr.c|.check    # RUN: -passes=dce
tests/regression/opt/dce/cascade-mem2reg.c|.check # RUN: -passes=function(mem2reg,dce)
tests/regression/opt/dce/keep-store-chain.c|.check
tests/regression/opt/dce/dead-alloca.c|.check
tests/regression/opt/dce/stats.check              # 固化 DCEEliminated 数值（observability.md §7）
tests/differential/corpus/dce_*.c                 # 3 个可执行小程序（表达式语句/死链/循环）
```

`ignored-expr.check` 示例：

```
CHECK-LABEL: define i32 @f(i32 %a) {
CHECK-NOT: add i32
CHECK-NOT: mul i32
CHECK: load i32, ptr %a.addr
CHECK: ret i32 %a
}
```

全部经 `gtest_discover_tests` 进 `ctest`（前置：`testing-and-verification.md` V0–V3）。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/utils/dead_code.cc`，与 LLVM 同名）：

| 统计量 | 含义 |
|---|---|
| `dce-DCEEliminated` | 删除的指令数（LLVM `DCE.cpp:35` 同名） |

配合 `-stats` 的通用 `InstrDelta` 行（`observability.md` §4.2）：删除类 pass 的
`InstrDelta` 应恒等于 `-DCEEliminated`，数值自洽性作为测试断言（§7.4 `stats.check`）。

**Remark**：LLVM 的 dce 无 remark。bcc 按可观测性义务（`observability.md` §4.5：至少一条
"为什么没动"）提供分析 remark：函数内存在**有使用**指令为 0 的候选时（即零删除）不发声；
存在因 L1/L2/L3 而保留的"看似死亡"指令时，仅在过滤器开启时汇总一条：

```
remark-analysis: dce: function 'f': 2 stores and 2 loads kept (memory effects are
                 not removable by dce; see dse for dead stores)
```

**命令与预期输出**（数值为目标形态示例，格式即验收标准）：

```sh
$ bcc-cc1 -emit-ir -passes=dce -stats samples/dce_local.c 2>&1 >/dev/null | grep -E 'dce|InstrDelta'
dce-DCEEliminated   2     Number of insts removed
dce      InstrDelta  -2   (before 27, after 25)

$ bcc-cc1 -emit-ir -passes=dce -pass-remarks-analysis=dce samples/dce_local.c 2>&1 >/dev/null
remark-analysis: dce: function 'f': 2 stores and 2 loads kept (memory effects are
                 not removable by dce; see dse for dead stores)

$ bcc-cc1 -emit-ir -passes=dce -print-before=dce -print-after=dce samples/dce_local.c 2>dump.txt >/dev/null
$ head -1 dump.txt
; *** IR Dump Before dce on f ***
```

**查看改了哪些指令**：`-print-before/-after=dce`（bcc 用注册文本名过滤，
`observability.md` §3.2）或 `-print-changed=diff`。LLVM 侧对照命令见 §6.1。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| M1 `ClassifySideEffects` + 判定原语 | `ir-mutation-foundation.md` M1–M2（use 链、`EraseInstruction`） | `dead_code.hh/.cc` | §7.1 T1/T5/T6 的单元判定正确；Debug 断言（删除有使用指令）触发 |
| M2 级联删除 | M1 | `RecursivelyDeleteTriviallyDeadInstructions` | T2 的级联场景：删除数 = 2；不重删、不漏删 |
| M3 `DcePass` + 注册 | M1, `pass-manager.md` T3, `pipeline-builder-and-cli.md` B3 | `dce_pass.*`、`pass_registry.cc` 注册行 | `-passes=dce` 可用；`-disable-dce` 生效；T11 保留集 `All()` |
| M4 管线接入 | M3, `pipeline-builder-and-cli.md` B4 | `pipeline.cc` O1 插入 `dce` | `-O1 -print-pipeline-passes` 快照含 `dce`（位置：`bdce` 之后）；O2/O3 快照不含 |
| M5 统计与 remark | M3, `observability.md` O1/O4 | `STATISTIC`、分析 remark | §8 输出格式吻合；`DCEEliminated == -InstrDelta` |
| M6 回归 + 差分 + 交叉对照 | M3, `testing-and-verification.md` V3/V4 | `tests/regression/opt/dce/`、差分语料 | 回归 100% 通过；差分 100% 一致；与 `opt -passes=dce` 的纯计算删除集合一致 |

**完成定义**：

1. §7.1 T1–T12 全部通过（T10 在 R1 解除前为 `DISABLED_`，解除后启用并断言两种开关取值）。
2. 全部 codegen 单元测试样例上 `-passes=dce` 后：`DCEEliminated` 与 `InstrDelta` 数值一致；
   每个被删指令均满足 `IsInstructionTriviallyDead`（Debug 断言）。
3. `-verify-each` 全绿；差分执行（`-O0` vs `function(mem2reg,dce)`）100% 一致。
4. `aggressive-dead-code-elimination-adce.md`、`bit-tracking-dead-code-elimination-bdce.md`
   能只用本文档 §4.1 的原语表达其删除阶段（无临时绕路）。

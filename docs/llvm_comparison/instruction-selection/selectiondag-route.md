# SelectionDAG 路线（The SelectionDAG Route）

> SelectionDAG 是 LLVM 的主力指令选择器：每基本块把 IR lower 成一棵数据依赖 DAG，经过
> 类型合法化、操作合法化与多轮 DAG 合并的规范化后，用 TableGen 生成的匹配表完成模式选择，
> 最后把 DAG 发射为 `MachineInstr`。x86-64 在 `-O1` 及以上默认走这条路线（`-O0` 默认
> FastISel，SDAG 兜底，见 §2.2 的管线位置一节）；bcc 不采用它，
> 但本文是理解"指令选择到底要解决哪些子问题"的最完整教材——类型合法化策略矩阵、
> DAG 合并的规范化轮次、`TargetLowering` 的 hook 分类，都是 bcc 分阶段选择器
> （见 `bcc-staged-selector.md`）要逐一回答的同一组问题。
>
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；路径与行号写作时逐条核实）；
> bcc = `main` 分支（commit 5962468 之后）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | LLVM 对照分析（路线**不采纳**，结论用于 bcc 设计取舍与测试基准） |
> | LLVM 参照 | `llvm/lib/CodeGen/SelectionDAG/SelectionDAGISel.cpp`、`SelectionDAGBuilder.cpp`、`SelectionDAG.cpp`、`DAGCombiner.cpp`、`LegalizeTypes.cpp`（+`LegalizeIntegerTypes/FloatTypes/VectorTypes/VectorOps/Generic.cpp`）、`LegalizeDAG.cpp`、`InstrEmitter.cpp`、`FunctionLoweringInfo.cpp`、`ScheduleDAGSDNodes.cpp`、`ScheduleDAGRRList.cpp`、`llvm/lib/CodeGen/TargetLoweringBase.cpp`、`llvm/include/llvm/CodeGen/SelectionDAGISel.h`、`llvm/include/llvm/CodeGen/SelectionDAGNodes.h`、`llvm/include/llvm/CodeGen/TargetLowering.h`、`llvm/lib/Target/X86/X86ISelDAGToDAG.cpp`、`llvm/lib/Target/X86/X86ISelLowering.cpp` |
> | 依赖 | `../machine-ir/machine-ir-data-model.md`（`MachineFunction` 输出载体）、`tablegen-target-description.md`（匹配表来源）、`../opt/infra/optimizer-architecture.md`（输入 IR 契约） |
> | 被依赖 | `bcc-staged-selector.md`（吸收其模式清单与 hook 分类）、`../instruction-scheduling/llvm-scheduling-framework.md`（选期调度细节归 B2） |
> | 优先级 | P1（阅读级对照；其测试基准部分为 P0 前置） |
> | 实现状态 | 未实现（设计稿）。bcc 不实现 SDAG；本篇交付对照结论 + `llc` 参照基准 |

---

## 1. 阶段原理（Phase Overview）

SelectionDAG 的核心思想：**先放弃指令顺序，把每基本块压缩成一张"值依赖图"，在图上做完所有
规范化决策（类型、操作、模式），再重新线性化**。四个子问题与四个对应阶段：

| 子问题 | 阶段 | LLVM 实现 | bcc 对应（见 §3） |
|---|---|---|---|
| 这台机器原生支持哪些类型上的运算？ | 类型合法化（LegalizeTypes） | `DAGTypeLegalizer`：promote/expand/widen/split | bcc：~10 条固定规则（i8/i16 提升 i32 等） |
| 这个 opcode 有没有对应指令？ | 操作合法化（LegalizeDAG） | `Legalize`：Expand/LibCall/Custom | bcc：并入 Legalize/Select 两阶段 |
| 哪条指令序列最短？ | 模式选择（Select） | `SelectCodeCommon` 解释 TableGen 匹配表 | bcc：C++ 模式表（`Pat` 数组） |
| 内存操作数怎么编码？ | 地址成形 | `ComplexPattern`（x86: `matchAddress`）+ `CodeGenPrepare` 预处理 | bcc：独立 AddressForming 阶段 |

与按序直译（FastISel）相比，DAG 形态的收益是**跨指令重结合（reassociation）**（`(a<<2)+b` 与地址加法
合并成 `lea`、相邻 load 合并成宽 load 等）；代价是表示层复杂（chain/glue 边、`EVT` 类型系统、
`TokenFactor` 串行化）与调试困难（一个函数内部嵌四轮变换，没有阶段边界可言）——这正是 bcc
放弃它而取 GlobalISel 分阶段形态的根本原因（§3.2）。

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 文件（`llvm/` 前缀可省） | 行数（本地实测） | 内容 |
|---|---|---|
| `lib/CodeGen/TargetPassConfig.cpp` | — | 宿主管线：`addISelPasses`(:935)、`addCoreISelPasses`(:848) |
| `lib/CodeGen/CodeGenTargetMachineImpl.cpp` | — | `addPassesToEmitFile`(:222)、`addAsmPrinter`(:135) |
| `lib/CodeGen/SelectionDAG/SelectionDAGISel.cpp` | — | 选择器 pass 本体；`DEBUG_TYPE "isel"`(:118) |
| `lib/CodeGen/SelectionDAG/SelectionDAGBuilder.cpp` | 13,402 | IR→DAG：`SelectionDAGBuilder` 的 `visit*` 家族 |
| `lib/CodeGen/SelectionDAG/SelectionDAG.cpp` | — | DAG 容器与工厂（`getNode`、`getCopyToReg`…），`SelectionDAG.h:1226` 起 `getNode` 重载 |
| `lib/CodeGen/SelectionDAG/LegalizeTypes.cpp`（+ Integer/Float/VectorTypes/VectorOps/Generic） | 1,048（主文件） | 类型合法化：`SelectionDAG::LegalizeTypes()`(:1046)；向量 op 合法化 `LegalizeVectors()` 在 `LegalizeVectorOps.cpp:2505` |
| `lib/CodeGen/SelectionDAG/LegalizeDAG.cpp` | 6,443 | 操作合法化：`SelectionDAG::Legalize()`(:6383)、`SelectionDAGLegalize` 类、`ExpandLibCall` |
| `lib/CodeGen/SelectionDAG/DAGCombiner.cpp` | 33,329 | DAG 合并：`DAGCombiner` 类(:117)、入口 `SelectionDAG::Combine`(:33325) |
| `lib/CodeGen/SelectionDAG/InstrEmitter.cpp` / `.h` | — | DAG→`MachineInstr`：`EmitMachineNode`(:953)、`EmitNode`（`InstrEmitter.h:139` 内联分派） |
| `lib/CodeGen/SelectionDAG/FunctionLoweringInfo.cpp` | — | IR↔vreg 映射：`set`(:89)、`CreateRegs`(:375/:392) |
| `lib/CodeGen/SelectionDAG/ScheduleDAGSDNodes.cpp` / `ScheduleDAGRRList.cpp` | — | 选期调度（细节归 `../instruction-scheduling/llvm-scheduling-framework.md`） |
| `lib/CodeGen/TargetLoweringBase.cpp` | — | `TargetLoweringBase` 实现（类在 `include/llvm/CodeGen/TargetLowering.h:223`）；`getSetCCResultType`(:1679)、`initActions`(:776) |
| `include/llvm/CodeGen/SelectionDAGISel.h` | — | 匹配表操作码枚举 `OPC_*`(:146-355)、`SelectCodeCommon` 声明 |
| `include/llvm/CodeGen/SelectionDAGNodes.h` | — | `SDValue`(:147)、`SDNode`(:516)、`MachineSDNode`(:3317) |
| `include/llvm/CodeGen/ValueTypes.h` | — | `struct EVT`(:32)；`MVT` 在 `include/llvm/CodeGenTypes/MachineValueType.h:36` |
| `lib/Target/X86/X86ISelDAGToDAG.cpp` | 7,261 | x86 选择器：`X86DAGToDAGISel`(:157)、地址匹配、除法选择 |
| `lib/Target/X86/X86ISelLowering.cpp` | 66,734 | x86 lowering hook 实现（+`X86ISelLoweringCall.cpp` 3,211 行） |

### 2.2 执行流程调用链（含管线位置）

**管线位置**：`addPassesToEmitFile`（`CodeGenTargetMachineImpl.cpp:222`）→
`TargetPassConfig::addISelPasses`（`TargetPassConfig.cpp:935`）→
`addIRPasses`(:690)/`addCodeGenPrepare`(:817)/`addISelPrepare`(:824) →
`addCoreISelPasses`(:848)。`addCoreISelPasses` 内部用 `enum class SelectorType { SelectionDAG, FastISel, GlobalISel }`(:853)
选路线：`-fast-isel` 显式指定、`-global-isel` 或 `TM->Options.EnableGlobalISel` 指定 GISel、
`-O0` 且目标声明 `O0WantsFastISel` 时走 FastISel，否则 **SelectionDAG**；即使选了 GISel,
未开 abort 时 SDAG 仍是 fallback（`addInstSelector()`，:922）。SDAG pass 之后紧跟
`FinalizeISel`(:927) 与 "After Instruction Selection" 打印(:930)。
**一个与旧英文素材相反的事实**：`addCoreISelPasses` 开头无条件
`TM->setO0WantsFastISel(valueOr(Opts.fast_isel, true))`（:850），而 x86 目标没有覆写它——
因此 24.x 本地树中 x86 在 `-O0` **默认先走 FastISel**（实测：`-mllvm -fast-isel=0` 会把
`add i32` 的 `-O0` 输出从 `addl -8(%rbp), %eax` 改成 SDAG 的 `addl %ecx, %eax`）；
"x86 全级别默认 SDAG"的说法只在 `-O1` 及以上成立。

**一次 `runOnMachineFunction`（`SelectionDAGISel.cpp:600`）的完整流程**：

| 步 | 动作 | 位置 |
|---|---|---|
| 1 | `FuncInfo->set(fn, mf, CurDAG)` 建立 IR 值↔vreg 映射、`CanLowerReturn` 判定 | :606；`FunctionLoweringInfo.cpp:89/:105` |
| 2 | `SelectAllBasicBlocks(Fn)` | :641 → :1642 |
| 2a | 入口块前：`LowerArguments(Fn)`（实现在 `SelectionDAGBuilder.cpp:12316`，内部调 `TLI->LowerFormalArguments`(:12487)，结果经 `CopyValueToVirtualRegister`(:12100) 拷入 vreg） | :1666 |
| 2b | 按 RPO 逆后序遍历基本块（`ReversePostOrderTraversal`，:1652；块循环 :1713）；`-O0` 时先尝试 FastISel 逐条选择，失败的指令回退 SDAG（`FastISelFailed`，:1797/:1825） | :1771 起 |
| 3 | 每块 `SelectBasicBlock`（:873）：`SDB->visit(*I)` 逐条 lower（:884），结束 `CurDAG->setRoot(SDB->getControlRoot())`（:890，把 pending 的 BR 链收进根） | — |
| 4 | `CodeGenAndEmitDAG`（:936）对这棵块级 DAG 依次跑：**combine1** `Combine(BeforeLegalizeTypes)`(:977) → **类型合法化** `LegalizeTypes()`(:999) → **combine-lt** `Combine(AfterLegalizeTypes)`(:1023，仅当类型合法化有改动) → **向量合法化** `LegalizeVectors()`(:1040) → 第二轮 `LegalizeTypes()`(:1057) → **combine-lv** `Combine(AfterLegalizeVectorOps)`(:1077) → **操作合法化** `Legalize()`(:1097) → **combine2** `Combine(AfterLegalizeDAG)`(:1117) | — |
| 5 | `DoInstructionSelection`（:1270）：`AssignTopologicalOrder()`(:1280) 后从根向叶**逆拓扑序**逐节点调 `SelectCodeCommon` | :1141 |
| 6 | 选期调度：`Scheduler->Run(CurDAG, MBB)`(:1158) → `Scheduler->EmitSchedule(InsertPt)`(:1173)（调度器由 `createDefaultScheduler`(:302) 按 `getSchedulingPreference` 与 `-pre-RA-sched`(:220) 选择，默认 list-scheduler 即 `ScheduleDAGRRList`） | — |
| 7 | `CurDAG->clear()` 释放 DAG；块间值以 vreg `COPY` 承接（跨块不共享 DAG 节点） | :1182 |

### 2.3 DAG 构建（`SelectionDAGBuilder`）

- 分派器 `visit(const Instruction &I)`（`SelectionDAGBuilder.cpp:1406`）按 opcode 查表调用
  `visit*` 家族。已核实的关键 visit：`visitBinary`(:3851，add/sub/mul 等二元运算的公共路径)、
  `visitSDiv`(:3910)、`visitICmp`(:3921)、`visitFCmp`(:3948)、`visitSelect`(:3976)、
  `visitAlloca`(:4887)、`visitLoad`(:4958)、`visitStore`(:5140)、`visitRet`(:2301)、
  `visitSwitch`(:13160)/`visitSwitchCase`(:3016，lower 成 `ISD::BR`/`ISD::BRCOND`，:2919/:3097)、
  `visitCall`(:9950)。`memcpy` 类 intrinsic：`cast<MemCpyInst>`(:7022) → `DAG.getMemcpy(...)`(:7033)。
- `getValue(const Value*)`（:1882，内部 `getValueImpl` :1938）维护 `Value`→`SDValue` 缓存，
  DAG 复用是天然的（SSA 值只 lower 一次）；`getControlRoot`（:1256）收集控制依赖链。
- **副作用串行化**：有 chain 的节点（load/store/call）通过 `Pending` 集合在块尾收成
  `TokenFactor`（`SelectionDAGBuilder.cpp:1192` `DAG.getTokenFactor`），链边保证内存操作
  之间的 IR 语义顺序；无副作用的纯运算节点没有 chain，可自由重排。
- 函数实参/返回值：`CopyToReg`/`CopyFromReg` 节点是 IR 值与物理 ABI 寄存器之间的桥
  （入口块实参拷入 vreg 见 2.2 步 2a；`ret` 经 `visitRet` 把 vreg 拷到返回寄存器）。
- 类型表示：`SDValue = (SDNode*, result#)`（`SelectionDAGNodes.h:147`），节点类型是
  `EVT`（`ValueTypes.h:32`，可表达任意宽度如 `i129`）其简单形态 `MVT`
  （`CodeGenTypes/MachineValueType.h:36`）。**注意：旧素材把 `MVT` 写在 `llvm/CodeGen/` 下，
  现已迁至 `llvm/CodeGenTypes/`。**

### 2.4 类型合法化（`DAGTypeLegalizer`）

- 类定义 `LegalizeTypes.h:30`；入口 `SelectionDAG::LegalizeTypes()`（`LegalizeTypes.cpp:1046`）。
  类型是否合法由 `TargetLoweringBase::getTypeAction` 判定，动作枚举
  `enum LegalizeAction { Legal, Promote, Expand, LibCall, Custom }`（`TargetLowering.h:227`，
  **`Legal == 0`**，且 `initActions` 用 `memset(OpActions, 0, …)` 把所有 (op, VT) 初始化为
  `Legal`——`TargetLoweringBase.cpp:776-781`；目标只覆写例外项）。
- 四种策略（文件分工）：**Promote**（如 x86 把 `i8` 运算提升到 `i32`，结果再截断；
  `PromoteIntOp_*` 家族，`LegalizeTypes.h:369-388`，内部经 `GetPromotedInteger`(:241)）、
  **Expand**（如 32 位目标 `i64` → 2×i32；`GetExpandedInteger`(:442)）、
  **Split**（向量一分为二，`GetSplitVector`(:914)）、**Widen**（向量加宽，`GetWidenedVector`(:1034)）；
  标量实现分布在 `LegalizeIntegerTypes.cpp`/`LegalizeFloatTypes.cpp`，向量类型在
  `LegalizeVectorTypes.cpp`，向量化不了的运算兜底标量化在 `LegalizeVectorOps.cpp`
  （入口 `SelectionDAG::LegalizeVectors()`，:2505），通用实现在 `LegalizeTypesGeneric.cpp`。
- 与操作合法化的区别：类型合法化保证**每个节点的操作数/结果类型**是目标合法类型；
  操作合法化（下一节）保证**opcode 本身**有对应实现。两者交错执行（见 2.2 步 4 的两轮）。

### 2.5 操作合法化（`LegalizeDAG.cpp`）

- 入口 `SelectionDAG::Legalize()`（:6383），核心类 `SelectionDAGLegalize`：
  `LegalizeOp(SDNode*)`（:1028）按 `getOperationAction` 分派到 `Legal`/`Custom`（调
  `TargetLowering::LowerOperation`，x86 实现在 `X86ISelLowering.cpp:35276`）/`Promote`/`Expand`
  （`ExpandNode`，:208 声明；`PromoteNode`，:210）。
- **ExpandNode 的两个已核实样例**：
  - `case ISD::SDIV`（:4157-4168）：若目标支持 `SDIVREM/UDIVREM`（`isOperationLegalOrCustom`）则
    生成双结果节点 `getNode(SDIVREM)`（商/余数一次算出——x86 的 `div` 指令天然双结果），
    否则落入通用展开/libcall。
  - `ExpandLibCall(RTLIB::Libcall, …)`（:2203/:2261）：把节点替换成对 runtime 函数
    （如 `__divti3`）的 call，链边重新接线——这是"目标缺指令时退到运行时库"的统一机制。
- x86 的 action 标定实例（`X86ISelLowering.cpp`）：`i8/i16/i32/i64` 的
  `ISD::SDIV/UDIV/SREM/UREM` 全部标 **Expand**（:291-296 循环）；向量类型的这些操作在
  :927 起的 `fixedlen_vector_valuetypes()` 循环里标 Expand（:929-932），`SDIVREM/UDIVREM`
  向量 Expand（:948-949）。`ISD::SDIV` 对 `i128` 标 Custom（:2783，Win64 处理在
  `ReplaceNodeResults` :36084-36092）。**标量 `SDIVREM` 未被覆写 → 默认 Legal**（见 2.4 的
  `Legal==0` 事实），这正是 `ExpandNode` 里 `isOperationLegalOrCustom(SDIVREM)` 通过、
  进入 2.10 除法选择路径的前提。

### 2.6 DAG 合并（`DAGCombiner`）

- 类 `DAGCombiner`（`DAGCombiner.cpp:117`，33,329 行）；对外的入口是
  `SelectionDAG::Combine(CombineLevel Level, …)`（:33325），轮次由 `CombineLevel` 区分，
  调用点见 2.2 步 4——**共 4 轮**：`BeforeLegalizeTypes`、`AfterLegalizeTypes`、
  `AfterLegalizeVectorOps`、`AfterLegalizeDAG`（后两轮有条件执行）。旧素材称
  "三轮"且未提向量化后的第二轮类型合法化，与本地树不符，已更正。
- 规则按 opcode 组织成 `visitOP` 家族，每轮从叶向根跑 worklist。已核实的代表性规则：

| 规则 | 位置 | 说明 |
|---|---|---|
| `(a + b) → (a \| b)`，当 `a`、`b` 无公共位 | `visitADD` :3306-3309 | 调 `haveNoCommonBitsSet`；前置 `visitADDLike`（:2926）做更强的折叠 |
| `trunc(trunc x) → trunc x` | `visitTRUNCATE` :18141-18143 | 嵌套截断合并；:18154 还有 `trunc(ext x)` 的三选一折叠 |
| 相邻窄 load 合并成宽 load | `MatchLoadCombine` :10455 | 仅 `i16/i32/i64`，按字节偏移拼装（端序感知） |
| x86 目标侧 combine | `X86ISelLowering.cpp` `PerformDAGCombine` 大 switch（如 `case ISD::SDIV… → combineIntDivRem` :65108-65113；向量除法转浮点除法 `combineIntDivRem` 定义 :52101） | 目标 hook：`TargetLowering::PerformDAGCombine` |

- 合并轮次与合法化的关系是 SDAG 设计的精髓：**合法化前后各合并一次**——前的合并做
  目标无关规范化（此时类型还"宽"），后的合并清理合法化产生的中间产物（如提升出来的
  截断/扩展对）。

### 2.7 模式选择（匹配表执行器）

- `DoInstructionSelection` 逆拓扑序逐节点调用 `SelectCodeCommon(NodeToMatch, MatcherTable,
  TableSize, OperandLists)`（`SelectionDAGISel.cpp:3327`）。`MatcherTable` 就是 TableGen
  生成的字节码（x86 的 `X86GenDAGISel.inc`，构建产物，本地 329,248 行；来源见
  `tablegen-target-description.md`）。
- 操作码枚举 `OPC_*` 在 `SelectionDAGISel.h:146-355`（已核实）：`OPC_Scope`(:146)、
  `OPC_RecordNode/RecordChild0…`(:147-155)、`OPC_RecordMemRef`(:156)、`OPC_MoveChild*`(:159-167)、
  `OPC_CheckComplexPat*`(:273-281)、`OPC_EmitInteger*`(:289-296)、`OPC_MorphNodeTo*`(:339-348)、
  `OPC_CompleteMatch`(:355)。执行器是一个 `switch` 解释循环；命中目标指令时
  `case OPC_MorphNodeTo*`（:4261-4264）调 `CurDAG->MorphNodeTo`（:2914）**把 SDNode 原地变形**
  为 `MachineSDNode`（`SelectionDAGNodes.h:3317`），保留原有的操作数引用。
- 生成表样例（本地 `build/lib/Target/X86/X86GenDAGISel.inc` 实测摘录）：
  `:1737` 与 `:8466` 有 `OPC_SwitchOpcode … TARGET_VAL(ISD::ADD)` 分支（`(add x, 1) → INC` 类
  模式，先 `OPC_MoveChild0`+`OPC_CheckOpcode ISD::LOAD` 尝试折叠，再 `OPC_MorphNodeTo1,
  TARGET_VAL(X86::INC8m)`）；`:54894` 有 `TARGET_VAL(X86ISD::ADD)` 分支，先尝试内存
  折叠（`OPC_MorphNodeTo2, TARGET_VAL(X86::ADD32rm)`），无 LOAD 孩子时落到寄存器形态
  （`ADD32rr`）。实测：`-mllvm -fast-isel=0` 强制 SDAG 的 `-O0` 输出为
  `addl %ecx, %eax`（寄存器形态命中；默认 `-O0` 的 `addl -8(%rbp), %eax` 是 FastISel 的
  产物，见 §2.2 管线位置）。
- 目标可覆写的预/后处理 hook：`X86DAGToDAGISel::PreprocessISelDAG`（`X86ISelDAGToDAG.cpp:1001`：
  把 flags 未用的 `X86ISD::AND` 退化为 `ISD::AND` 以便 `test` 匹配、CET 拆 `ENDBR` 幻数常量）
  与 `PostprocessISelDAG`（:1713）。

### 2.8 目标 hook（`TargetLowering` / `TargetLoweringBase`）

| hook | 位置 | 作用 |
|---|---|---|
| `getSetCCResultType` | 基类默认 `TargetLoweringBase.cpp:1679`；x86 覆写声明 `X86ISelLowering.h:329` | 比较结果的类型（x86 标量是 `i8`，供 `setcc` 落 `GR8`） |
| `isOperationLegal` | `TargetLowering.h:1570`（内联，查 `OpActions`） | (opcode, VT) 是否 Legal/Custom |
| `LowerOperation` | 基类 `llvm_unreachable`；x86 `X86ISelLowering.cpp:35276` | Custom lowering 分派 switch（`ATOMIC_FENCE`、`VECTOR_SHUFFLE`、`FSETCC` 等） |
| `ReplaceNodeResults` | x86 :35461 | 类型合法化的 Custom 逃生口（改结果类型，如 i128） |
| `PerformDAGCombine` | 经 `initActions` 里 `TargetDAGCombineArray` 注册，x86 实现见 :65108 起 | 目标侧合并规则 |
| `LowerFormalArguments` / `LowerCall` / `LowerReturn` | 参数 lowering 调用点 `SelectionDAGBuilder.cpp:12487` | SysV ABI lowering，对照详见 `../frame-lowering/calling-conventions-sysv.md` |
| `CallLoweringInfo` | `TargetLowering.h:5078` | call lowering 的参数包（链、ByVal 标志、返回值链） |
| 浮点比较 | `X86TargetLowering::LowerSETCC`（:25564：标量断言为 `i8`、向量走 `LowerVSETCC`；`LowerSETCCCARRY` :25664） | `fcmp` → `ucomiss` 系 flag 生成，再由 `setcc` 模式消费 |

### 2.9 发射（`InstrEmitter` / `FunctionLoweringInfo`）

- `FunctionLoweringInfo::set`（`FunctionLoweringInfo.cpp:89`）：为每个 IR 值分配 vreg
  （`CreateRegs`，:375/:392），并按 `TargetLowering::CanLowerReturn`（:105）判定返回值是否可
  寄存器传递（否则提前引入 sret）。这个映射是 DAG 值与 MIR vreg 对齐的关键。
- `ScheduleDAGSDNodes::EmitSchedule`（`ScheduleDAGSDNodes.cpp:900-903`）构造 `InstrEmitter`，
  按调度序遍历 SUnit，调 `Emitter.EmitNode`（`InstrEmitter.h:139` 内联：机器节点走
  `EmitMachineNode`（`InstrEmitter.cpp:953`，处理 `EXTRACT/INSERT_SUBREG`、物理寄存器
  `CopyTo/FromReg`），特殊节点（`CopyToReg`、`EH_LABEL` 等）走 `EmitSpecialNode`）；
  vreg 首次物理由 `getVR`（:267）分配。发射可能分裂基本块（调用点处理见
  `SelectionDAGISel.cpp:1173-1179`）。

### 2.10 X86 实例（已核实的三条代表性 lowering）

1. **地址匹配（ComplexPattern）**：x86 的所有内存操作数匹配走 C++。声明侧
   `lea64addr : ComplexPattern<i64, 5, "selectLEAAddr", [add, sub, mul, X86mul_imm, shl, or, xor, frameindex, X86WrapperRIP], []>`
   （`X86InstrFragments.td:529-531`）；实现侧 `X86DAGToDAGISel`：`selectAddr`（:225 声明）、
   `matchAddress`（:2123）→ `matchAddressRecursively`（:220）逐操作数往
   `X86ISelAddressMode{Base, Index, Scale, Disp, Segment, ...}` 里吸收。旧素材写的
   `selectCompactAddr` 在本地树中**不存在**（已更正）；匹配表里的调用点是
   `OPC_CheckComplexPat*`（见 2.7）。
2. **除法**：`sdiv i64` → 类型/操作合法化标 Expand（`X86ISelLowering.cpp:292`）→
   `LegalizeDAG.cpp:4157` 生成 `ISD::SDIVREM`（默认 Legal，见 2.5）→
   `X86DAGToDAGISel::Select` 的 `case ISD::SDIVREM/UDIVREM`（:6356-6389）**手写选择**：
   `i64` 时 `SExtOpcode = X86::CQO`（:6386）、`ROpc/MOpc = X86::IDIV64r/IDIV64m`（:6380），
   `CopyToReg` 把被除数放进 `RAX/RDX`，结果从 `RAX`（商）`RDX`（余数）`CopyFromReg`。
   `IDIV64r` 指令本体定义在 `X86InstrArithmetic.td` 的 `defm IDIV : Div<0xF7, "idiv", MRM7r, MRM7m>`（:207），
   `Defs/Uses=[RAX,RDX,EFLAGS]`、`hasSideEffects=1`——**没有模式，纯 C++ 选择**，
   是"TableGen 不是唯一选择途径"的直接证据。
3. **比较**：标量 `icmp` 在 DAG 合并期常被 `x86` combine 转成 `test`（`PreprocessISelDAG`
   把 flags 未用的 `X86ISD::AND` 退化回 `ISD::AND` 以命中 `test` 模式，:1051-1060）；
   浮点 `fcmp` 走 `LowerSETCC`（:25564）生成 `ucomiss`+flag，`setcc` 系指令
   （`SETCCr`，`X86InstrCMovSetCC.td:145`，操作数 `ccode:$cond`）消费。

### 2.11 选期调度（一节带过）

`ScheduleDAGSDNodes::Run`（`ScheduleDAGSDNodes.cpp:47`，声明 `ScheduleDAGSDNodes.h:60`）构造
SUnit 依赖图后，具体策略由子类实现：默认 `ScheduleDAGRRList`（list-scheduling，
`ScheduleDAGRRList.cpp:400` 起 `Schedule`/`ReleasePred`/`pickNode` 系），`-O0` 或源序偏好时
`createSourceListDAGScheduler`（`SelectionDAGISel.cpp:302-330`）。这部分调度与 post-RA 调度
统一归 B2 文档（`../instruction-scheduling/llvm-scheduling-framework.md`），此处只需知道：
**SDAG 的调度发生在选择之后、发射之前，是选择器的组成部分**——bcc 没有 DAG，因此没有选期
调度这一层，顺序保持源序，后果与对策见 §3.3。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状（已核实）

| 现状 | 位置 |
|---|---|
| bcc 无指令选择：`src/codegen/` 输出 `ir::Module` 后直接打印 `.ll` 文本，后端全部委托外部 `llc` | `src/codegen/codegen_module.cc`（入口 `CodeGenModule::EmitTranslationUnit`，声明 `include/bcc/codegen/codegen_module.hh:28`） |
| 仓库内无外部进程调用，`llc` 由驱动脚本/开发者手工调用 | `docs/llvm_comparison/machine_codegen.md` §2 |
| bcc IR 已是"generic-MIR 形态"：单寄存器类、显式 `load/store`、显式 cast、无目标特性 | 同上 §4 |
| `src/as/` 已有 x86-64 编码器：`bool Encode(std::string_view mnem, std::span<const Operand> ops)`（:99，全部 ModRM/SIB/REX 在此单入口） | `src/as/encoder.cc` |
| 选择质量/能力现状：质量是 LLVM 的（lea/test/setcc/magic division 经 `llc` 全部存在）；能力受限于 `.ll` 文本往返（varargs intrinsics、聚合传参 ABI、`long double` 偏差等正是原生选择器要接管的） | `instruction_selection.md` §2（旧英文素材） |

### 3.2 与 LLVM 的取舍：为什么不选 SDAG 路线

| 决定点 | SDAG 的做法 | bcc 的选择 | 理由（bcc 视角） |
|---|---|---|---|
| 选择单元 | 每基本块 DAG，跨块值 re-materialize 成 `COPY` | 全函数线性 `MachineFunction`，顺序选择 | 单目标教学后端：DAG 带来的重排收益主要被调度器与 `lea` 吃掉；`lea` 由独立的地址成形阶段专责解决（`bcc-staged-selector.md` §地址成形），无需 DAG |
| 副作用序 | chain/glue 边 + `TokenFactor` | 保持 IR 顺序，选择阶段不重排 | 顺序自由度是调度器（B2）的职责；在选择期引入它会把两件事耦合进一个 pass，无法分阶段断言 |
| 类型系统 | `EVT`/`MVT` 双层 + `DAGTypeLegalizer` 四策略 | 复用 `bcc::ir::Type`；legalize 规则 ~10 条 | x86-64 对 bcc 的类型集（`i8..i64/f32/f64/ptr`）只有"promote 小整数"一类动作；四策略矩阵 + `EVT` 抽象是多目标遗产 |
| 模式来源 | TableGen → 32 万行字节码匹配表 | C++ `Pat` 有序表（first-match-wins） | 见 `tablegen-target-description.md` §3.2 |
| hook 分类 | `TargetLoweringBase` 十余个虚 hook，x86 实现 6.7 万行 | 一个 `Selector` 类内的少量 switch | hook 分类作为**代码组织**借鉴（§3.2 末），不作为运行期接口 |
| 可测试性 | 单 pass 内四轮变换，只能靠 `-debug-only=isel` 与视图 | 每阶段间 MIR 文本可 golden | GlobalISel 的阶段纪律是 LLVM 自己给出的解药，bcc 直接采用 |

**值得从 SDAG 借走的思想**（已列入 `bcc-staged-selector.md` 的设计依据）：

1. **规范化轮次的分离**：SDAG 在合法化前后各做一轮合并（§2.6），即"目标无关规范化"与
   "清理合法化中间产物"分开。bcc 把前者放在中端（IR 层 instcombine 等），后者并入
   地址成形/选择后的 machine peephole（B5，`../machine-optimization/bcc-machine-peephole.md`），
   边界一致。
2. **`TargetLowering` 的 hook 分类学**：类型 action（Legal/Promote/Expand/LibCall/Custom，
   `TargetLowering.h:227`）与 opcode action 的二维表、`getSetCCResultType` 这类"询问式"
   hook 的粒度，是 bcc legalize 规则表设计的直接模板。
3. **SDAG 的 x86 模式语料作为参照答案**：`X86InstrArithmetic.td`/`X86InstrCompiler.td` 的
   种子模式（lea 形加乘、`(shl 1) → ADD64rr`（`X86InstrCompiler.td:2004`）、除法 C++ 选择
   （§2.10-2）、`setcc`+`movzx`）与 `llc -O0/-O1` 的实测输出一起构成 bcc 模式表的验收对照
   （§7）。
4. **libcall 逃生口**：目标缺指令时退 runtime 库的机制（`ExpandLibCall`，§2.5）在 bcc 对应
   "尚未实现的操作数/类型 → 显式 `unimplemented` 诊断 + 库调用桩"，保留同一逃逸通道。

### 3.3 难点与风险

| 难点 | 说明 | 对策 |
|---|---|---|
| 顺序选择失去重结合 | `(x << 2) + y` 若 IR 已折叠成单一表达式则无损失；否则 bcc 选不出 `lea` 而是三条指令 | 中端 instcombine/CGP 形态的 IR 规范化（`pre-isel` 体系，见 `../opt/infra/optimizer-architecture.md`，只提名字不加链接）+ 地址成形阶段专责匹配 |
| flags 复用 | SDAG 用 chain/glue 隐式管理 `EFLAGS` 生存期；bcc 顺序选择需要显式记录"本条指令的 flag 结果被下一条条件指令消费" | 模式表条目带 flags 产出/消费标注；初版允许放弃 flag 复用（多一条 `cmp`），不构成正确性风险 |
| 双结果指令 | `div`/`mulhi` 一次产出两个值，线性 IR 的 SSA 值模型要表达 | `include/bcc/mi/` 的 `MachineInstr` 支持多 def（归 B0 数据模型），模式表条目声明 def 对 |
| `llc` 基线漂移 | 差分基准随 LLVM 版本变化 | 基线生成固定用本地 `build/bin/clang-24`/`llc`，基线文件入库（§7） |
| 范围蔓延 | SDAG 的 6.7 万行 x86 lowering 诱惑"照抄模式" | 明确种子集 ~11 条模式 + SysV call（`bcc-staged-selector.md`），其余进 backlog |

## 4. 数据结构与 Class API 设计

### 4.1 LLVM 侧核心类型速览（阅读源码的钥匙，均已核实）

```cpp
// llvm/include/llvm/CodeGen/SelectionDAGNodes.h
class SDValue {                 // :147 — DAG 值句柄
  SDNode *Node;                 // 节点指针
  unsigned ResNo;               // 第几个结果（div 的商=0、余数=1）
};
class SDNode : public FoldingSetNode, public ilist_node<SDNode> {  // :516 — DAG 节点
  // 唯一化存储于 SelectionDAG 的 AllNodes 链表；machine opcode 节点是
  class MachineSDNode : public SDNode { ... };                      // :3317
};

// llvm/include/llvm/CodeGen/ValueTypes.h
struct EVT { /* :32 — 任意宽度扩展类型（i129 亦可），简单值退化为 MVT */ };
// llvm/include/llvm/CodeGenTypes/MachineValueType.h
class MVT { enum SimpleValueType : uint16_t { i1, i8, i16, i32, i64, f32, f64, ... }; };  // :36

// llvm/include/llvm/CodeGen/TargetLowering.h
enum LegalizeAction : uint8_t { Legal, Promote, Expand, LibCall, Custom };  // :227（Legal==0）
```

### 4.2 bcc 侧：本路线不引入的类型（规划——显式弃用记录）

若 bcc 采用 SDAG，最小需要以下四件套；**决定不引入**，此定义仅作为设计记录与教学对照，
`include/bcc/mi/` 中不得出现同名类型：

```cpp
// 规划（弃用）：include/bcc/mi/sdag_types.hh —— 不落地，仅存档于本文档
namespace bcc::mi {

/// EVT 的最小等价物：bcc 的类型集有限，直接复用 ir::Type 的位宽即可，
/// 不需要"任意宽度"抽象。弃用理由：见 §3.2 类型系统行。
enum class MVTy : uint8_t { kI1, kI8, kI16, kI32, kI64, kF32, kF64, kPtr };

/// SDNode 的最小等价物。弃用理由：DAG 表示引入 chain/glue 与去重指针图，
/// 打印/断言成本高；bcc 用顺序 MachineInstr 列表（见下）。
struct SDagNode final {
  unsigned opcode;                       // ISD:: 等价 opcode
  MVTy vt;                               // 结果类型
  std::vector<SDagNode*> ops;            // 数据依赖
  std::vector<SDagNode*> chains;         // 副作用链（TokenFactor 折叠后）
};

/// 类型/操作 action 表的等价物——bcc 采纳的是"表"而非"DAG"：
/// 该二维表落位于 bcc-staged-selector.md 的 Legalize 阶段规则表，
/// 其条目类型定义见 §4.3。
}  // namespace bcc::mi
```

### 4.3 bcc 侧：实际依赖的规划类型（签名级，展开归各专属文档）

```cpp
// 规划：include/bcc/mi/mi_function.hh —— MachineFunction/MachineInstr 数据模型
//       （字段级定义归 ../machine-ir/machine-ir-data-model.md，此处仅列本篇引用的接口）
namespace bcc::mi {
class MachineFunction {
 public:
  // 选择器工作在虚拟寄存器上（llvm::FunctionLoweringInfo::CreateRegs 的对应物）
  unsigned NewVReg(MVTy ty);
  // 每阶段后的打印，供 §7/§8 的 golden 断言（llvm::MachineFunction::print 的对应物）
  void Print(std::string* out) const;
};
}  // namespace bcc::mi

// 规划：include/bcc/mi/x86_patterns.hh —— 模式表条目（bcc-staged-selector.md §Pat 的完整定义）
namespace bcc::mi {
struct MemOperand {                    // x86 内存操作数（lea64addr ComplexPattern 的 C++ 表达）
  unsigned base;                       // vreg 或 kNoReg
  unsigned index;                      // vreg 或 kNoReg
  unsigned scale;                      // 1/2/4/8
  int64_t disp;
  bool is_rip;                         // RIP 相对（全局访问）
};
enum class MatchResult { kNoMatch, kMatched };
}  // namespace bcc::mi
```

调用方向：`Selector::SelectBlock` → 模式表 `Pat::Match/Build` → `MachineFunction` 追加
`MachineInstr`；`MemOperand` 由地址成形阶段产出、`Encode`（`src/as/encoder.cc:99`）在 B6 消费。

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| 生产代码 | **无**（本路线不实现 SDAG） | §3.2 决定 |
| `tests/regression/isel/baseline/` | 新增：从本地 `llc -O0/-O1` 生成的汇编金样例（每个种子模式一条 C 源 → 一份 `.s`） | §7 的差分基准；固定 clang-24 生成 |
| `tests/regression/isel/cases/*.c` | 新增：种子模式的最小 C 用例（lea 形、除法、setcc、内存操作数折叠） | 与 `bcc-staged-selector.md` 的模式表一一对应 |
| `tests/unittest/mi/`（规划） | 预留：将来 MIR 层单测挂载点 | B0/B1 共用 |
| `docs/llvm_comparison/instruction-selection/*` | 本目录四篇互链 | 文档组 |

**不需要改**：`src/codegen/`（输入契约不变）、`src/as/`（编码器已就绪）。

## 6. 命令行选项（Command-Line Options）

LLVM 侧与 SDAG 相关的可观测选项（均已核实存在）：

```sh
# 调试输出与视图（仅断言构建；DEBUG_TYPE "isel"，SelectionDAGISel.cpp:118）
llc -debug-only=isel a.ll                     # 逐块打印 DAG 各阶段
llc -view-isel-dags a.ll                      # 选择前 DAG 视图（SelectionDAGISel.cpp:177）
llc -filter-view-dags=bb_name a.ll            # 仅看指定块（FilterDAGBasicBlockName，定义 SelectionDAGISel.cpp:154-157）
llc -pre-RA-sched=list-ilp a.ll               # 选期调度策略（:220，ISHeuristic）
llc -time-passes a.ll                         # 分段计时：combine1/legalize_types/…（NamedRegionTimer 组名 "sdag"，:937-938）

# DAG combiner 行为开关：SelectionDAGOptions.td 经 -gen-opt-parser-defs 生成
# （llvm/lib/CodeGen/SelectionDAG/CMakeLists.txt:2-4），如 combiner-global-alias-analysis、
# combiner-use-tbaa、combiner-aa-only-func（仅断言构建）
```

bcc 对应：B1 阶段不新增选项；阶段间 dump 复用 B0 的 `--emit-mir` 系选项
（`../machine-ir/machine-pass-pipeline.md`），差分基准用独立测试入口而非编译器选项（§7）。

## 7. 测试与验证方案（Testing & Verification）

本篇的交付物是**基准与清单**，不是选择器代码；验收对象因此是基准的质量：

| # | 项目 | 方法 | 通过标准 |
|---|---|---|---|
| 1 | 基准语料可复现 | 固定 `build/bin/clang-24` + `llc -O0/-O1` 生成 `tests/regression/isel/baseline/` | 同命令重跑字节级一致 |
| 2 | 执行 oracle | 每个 `.c` 用例：bcc 现管线（经 `llc`）与基准 `.s` 组装的二进制行为一致 | 现有执行 oracle（`tests/` 基线，gtest 643 绿之外的新增用例）全部通过 |
| 3 | 模式覆盖矩阵 | 种子模式（`bcc-staged-selector.md` §模式表）每条至少 1 个用例，且基准 `.s` 中可见目标指令形态 | 矩阵无空格（lea/test/setcc/`cdq`+`idiv`/movsbl 等） |
| 4 | 指令数指标 | bcc 原生路径（M3 后）输出与基准 `-O0` 的 `as/` 符号/段大小对比 | ≤ 2×，作为跟踪指标非门槛 |
| 5 | 反例守护 | 记录"SDAG 能而 bcc 计划不做"的案例（重结合、flags 复用）各 ≥2 条 | 存档于用例注释，防止误当 bug |

回归护栏：全部改动不触碰生产代码，现有 643 个 gtest 必须保持全绿。

## 8. 可观测性设计（Observability）

- **LLVM 侧观测点**（读源码/调 `llc` 时使用）：`-debug-only=isel` 的分阶段 dump
  （`ISEL_DUMP` 宏族，`CodeGenAndEmitDAG` 内每个阶段后有 "Optimized … selection DAG" 输出，
  `SelectionDAGISel.cpp:960-1123`）；`NamedRegionTimer` 计时段 `combine1/legalize_types/
  legalize_vec/legalize/combine2/sched/emit`（:975-1170）；统计计数 `NumFastIselSuccess` 等（:1799）。
- **bcc 侧对应（规划）**：每阶段后 `MachineFunction::Print`（§4.3）落 `--emit-mir` 管道，
  golden 断言代替 DAG 视图；`STATISTIC` 风格计数 `NumPatternsMatched`/`NumLegalizeRewrites`
  归 `bcc-staged-selector.md`；本篇额外提供"对照 CLI 用例清单"作为观测操作手册（§6）。

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| T1 基准生成脚本 + 语料（§7 #1-#2） | 无 | `tests/regression/isel/baseline/` 生成脚本与首版语料 | 复跑一致；执行 oracle 全过 |
| T2 种子模式覆盖矩阵（§7 #3） | T1 | 模式×用例矩阵表（文档） | 无空格；每条含 `llc` 输出摘录与 `.td`/C++ 出处 |
| T3 反例存档（§7 #5） | T1 | 重结合/flags 复用反例各 ≥2 | 评审通过 |
| T4 本文引用核对 | 无 | 本篇所有 LLVM 路径/行号复核 | 与 `/home/gc/llvm-project` 现树一致 |
| T5 与 `bcc-staged-selector.md` 的互链校对 | 全目录成文 | 互链与模板自检 | §1-§9 标题齐全、链接仅用全树清单路径 |

完成定义：T1-T3 交付并通过评审；M3 落地时（`bcc-staged-selector.md`）以本基准为准跑 §7 #4 的
指标；生产代码 diff 为零。

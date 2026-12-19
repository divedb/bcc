# 机器 Pass 管线（Machine Pass Pipeline）

> 本篇是后端体系的**骨架文档**：把 LLVM 从"拿着 LLVM IR"到"可以交给 AsmPrinter"的
> 全部 pass 按装配顺序逐条核对并列表（`TargetPassConfig::addISelPasses` 与
> `TargetPassConfig::addMachinePasses`），再给出 bcc 的机器 pass 基类、按名组装机制与
> M3/M4 各阶段管线表。其余各 Phase 文档引用"本 pass 在管线的哪个位置"时，一律指向
> 本篇 §2 的表格行。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（pass 基类 + 管线装配） |
> | LLVM 参照 | `llvm/lib/CodeGen/TargetPassConfig.cpp`、`llvm/include/llvm/CodeGen/TargetPassConfig.h`、`llvm/include/llvm/CodeGen/MachineFunctionPass.h`、`llvm/lib/CodeGen/MachineFunctionPass.cpp`、`llvm/include/llvm/CodeGen/MachineFunctionAnalysis.h`、`llvm/lib/CodeGen/MachineFunctionAnalysis.cpp`、`llvm/include/llvm/Passes/MachinePassRegistry.def`、`llvm/lib/Passes/CodeGenPassBuilder.cpp`、`llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp`、`llvm/include/llvm/Passes/RunCodeGen.h`、`llvm/lib/Passes/RunCodeGen.cpp`、`llvm/tools/llc/llc.cpp`、`clang/lib/CodeGen/BackendUtil.cpp`、`llvm/lib/CodeGen/CodeGenOptions.td`、`llvm/lib/IR/PrintPasses.cpp`、`llvm/lib/CodeGen/MachineVerifier.cpp`、`llvm/lib/CodeGen/PrologEpilogInserter.cpp`、`llvm/lib/CodeGen/RegAllocFast.cpp`、`llvm/include/llvm/CodeGen/RegAllocRegistry.h` |
> | 依赖 | `machine-ir-data-model.md`（`MachineFunction` 等类型）；中端 pass 管理器概念 `../opt/infra/pass-manager.md` |
> | 被依赖 | B1–B6 全部 Phase 文档（管线位置引用本篇 §2 表格）；`../opt/infra/pipeline-builder-and-cli.md`（文本管线上层语法） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

> **基线声明**：LLVM 引用以 `/home/gc/llvm-project` 为根（24.0.0git，commit
> `a77ed27f054e`，本地构建 `build/bin/clang-24`）；所有 `TargetPassConfig.cpp:行号`
> 与 pass 名均在写作时逐行核实。bcc 引用以仓库 `main` 分支（commit `5962468` 之后）为根；
> 已存在代码用 `file:line`，规划代码标"规划"。

---

## 1. 阶段原理（Phase Overview）

### 1.1 两套装配体系，一条顺序

LLVM 后端管线在 24.x 同时存在两套装配代码：

| 体系 | 装配代码 | 状态 |
|---|---|---|
| legacy PM | `TargetPassConfig::addISelPasses` / `addMachinePasses`（`TargetPassConfig.cpp:935,983`），由 `CodeGenTargetMachineImpl::addPassesToGenerateCode` 驱动（`CodeGenTargetMachineImpl.cpp:109-134`） | 仍是多数目标实际执行的路径；本篇 §2 按它逐行核对 |
| 新 PM | `CodeGenPassBuilder`（`llvm/lib/Passes/CodeGenPassBuilder.cpp`，目标侧如 `X86CodeGenPassBuilder.cpp`），由 `runCodeGenPipeline` 新 PM 分支的 `TM.buildCodeGenPipeline` 驱动（`RunCodeGen.cpp:59-103`） | 装配同序 pass，经 `MachinePassRegistry.def` 的文本名注册 |

**两者装配的 pass 顺序一致**；差异只在载体（legacy `FunctionPass` vs 新 PM 结构体）、
分析获取方式（`getAnalysis<>` vs `MachineFunctionAnalysisManager`）与注册机制。
bcc 只需要复刻"顺序"与"文本名"两个属性，载体选择见 §3.2。

### 1.2 bcc 视角下的四个要点

1. **顺序即接口**。RA 要求 SSA 化的 MIR、PEI 要求 RA 完成、后 RA 伪指令展开要求帧索引
   已消失——这些约束不写在类型系统里，而写在顺序里。
2. **每个 pass 是一个 `MachineFunctionPass`**：输入输出都是同一个 `MachineFunction&`，
   返回 bool（是否修改），返回值驱动"修改了才重跑"类的调用方循环。
3. **管线可截取**：`-start-before/-stop-after` 系列让任意两点之间的序列可单独运行，
   这是 LLVM 后端可测试性的根基（配合 `.mir` 文本）。
4. **O0 与 O1+ 在三个位置分叉**：`addMachineSSAOptimization`（`:987-988`）、
   `addOptimizedRegAlloc` vs `addFastRegAlloc`（`:1024-1027`）、`addBlockPlacement`
   （`:1075-1076`）。bcc M4 只需要 O0 形态，M5/M6 逐步补 O1 形态。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 类/机制 | 文件 | 职责 |
|---|---|---|
| `TargetPassConfig` | `llvm/include/llvm/CodeGen/TargetPassConfig.h:90-325`、`llvm/lib/CodeGen/TargetPassConfig.cpp` | 管线装配器 + start/stop 状态机 + 目标覆写钩子（`virtual addIRPasses/addCodeGenPrepare/addISelPrepare/addMachinePasses/...`） |
| `MachineFunctionPass` | `MachineFunctionPass.h:31-79`、`MachineFunctionPass.cpp:52-126` | legacy 机器 pass 基类（`FunctionPass` 子类），子类实现 `runOnMachineFunction(MF)` |
| `MachineFunctionAnalysis` | `MachineFunctionAnalysis.h:26-53`、`MachineFunctionAnalysis.cpp:28-52` | 新 PM：按 `Function` 创建/缓存 `MachineFunction` |
| `MachineModuleInfoWrapperPass` | `MachineModuleInfo.h:193-198` | legacy：`ImmutablePass` 持有 MMI（`MCContext` + MF 表） |
| `MachinePassRegistry.def` | `llvm/include/llvm/Passes/MachinePassRegistry.def` | 新 PM 机器 pass/分析的**文本名**注册表（宏表，无 include guard） |
| `CodeGenPassBuilder` | `llvm/lib/Passes/CodeGenPassBuilder.cpp`、`llvm/include/llvm/Passes/CodeGenPassBuilder.h` | 新 PM 装配器；`CodeGenTargetMachineImpl::createPassConfig` 的对位物 |
| `runCodeGenPipeline` | `llvm/include/llvm/Passes/RunCodeGen.h:31-36`、`llvm/lib/Passes/RunCodeGen.cpp:105-119` | clang/LTO 侧统一入口，按 `force_new_pm_codegen` 分派 legacy/新 PM |
| `addPassesToEmitFile` | `CodeGenTargetMachineImpl.cpp:222-247` | 装配 → AsmPrinter → FreeMachineFunction 的总装 |
| `llc` main | `llvm/tools/llc/llc.cpp` | 工具侧：建 TargetMachine、`-run-pass`/MIR 解析/截取选项 |

### 2.2 `TargetPassConfig`：装配与截取机制

- **构造即冻结**：`TargetPassConfig(TargetMachine&, PassManagerBase&)`（`TargetPassConfig.h:161`）
  把 `Opts`（`-stop-before` 等，来自 `CodeGenOptions.td` 生成的 `codegen::` 选项）、
  verify 模式解析进成员；`addPass` 在 `Initialized` 后断言失败（`TargetPassConfig.cpp:577`）。
- **start/stop 状态机**：成员 `StartAfter/StartBefore/StopAfter/StopBefore` + 计数器
  （`TargetPassConfig.h:90-107`）。`addPass(Pass*)`（`TargetPassConfig.cpp:576-616`）每加一个
  pass 就对照这四个 ID 计数：`Started=true` 之后才开始真正 `PM->add`，`Stopped=true` 之后
  再有 pass 即报错（`:614-615`）。这实现了"从第 N 个 pass 开始跑 / 跑到第 M 个 pass 为止"。
- **pass 替换/禁用**：`substitutePass(StandardID, TargetID)`、`insertPass(TargetID, InsertedID)`、
  `disablePass(ID)`（`TargetPassConfig.h:236-247`；实现 `TargetPassConfig.cpp:482-490,551-569`）；
  `addPass(AnalysisID)`（`:623-641`）在加入前先查替换表与命令行覆盖（`overridePass`）。
  目标用它换掉默认 RA 等；命令行 `-enable-pass`/`-disable-pass` 亦走此表。
- **verify/print 挂点**：`printAndVerify(Banner)`（`:643-646`）= `addPrintPass`
  （受 `-print-after-isel` 控制，`:648-651`）+ `addVerifyPass`（`VerifyMode == Each` 时加
  `createMachineVerifierPass`，`:653-656`）。`MachineVerifierMode { None, End, Each }`
  （`llvm/include/llvm/Support/CodeGen.h:316-323`）由 `-verify-machineinstrs` 与
  `EXPENSIVE_CHECKS` 构建决定（`TargetPassConfig.cpp:449-454`）。
- **目标钩子**：`addISelPasses`（`:269` 声明）与 `addMachinePasses`（`:325` 声明）是虚函数；
  更细粒度的 `addIRPasses/addPassesToHandleExceptions/addCodeGenPrepare/addISelPrepare/`
  `addInstSelector/addPreRegAlloc/addPostRegAlloc/addPreSched2/addPreEmitPass/addPreEmitPass2`
  等（`TargetPassConfig.h:273-321` 及声明区）允许目标注入。

### 2.3 装配入口调用链

```
clang -O2 foo.c
  EmitAssemblyHelper::emitAssembly                     (BackendUtil.cpp:1297-1315)
    CreateTargetMachine                                (BackendUtil.cpp:1303; :555)
    RunOptimizationPipeline（中端，另篇）
    RunCodegenPipeline                                 (BackendUtil.cpp:1246-1281)
      llvm::runCodeGenPipeline                         (RunCodeGen.cpp:105-119)
        ├─ legacy: legacy::PassManager + TM.addPassesToEmitFile   (RunCodeGen.cpp:31-57)
        │    CodeGenTargetMachineImpl::addPassesToEmitFile        (CodeGenTargetMachineImpl.cpp:222-247)
        │      addPassesToGenerateCode                            (:109-134)
        │        TM.createPassConfig(PM)                          (:114; 默认实现在 :496-499)
        │        PM.add(PassConfig); PM.add(&MMIWP)                (:117-118)
        │        PassConfig->addISelPasses()                      (:128)
        │        PassConfig->addMachinePasses()                   (:132)
        │        PassConfig->setInitialized()                     (:133)
        │      addAsmPrinter(...)  （willCompleteCodeGenPipeline 时）(:234-235)
        │      否则：MachineVerifier + PrintMIR                    (:237-243)
        │      PM.add(createFreeMachineFunctionPass())             (:245)
        └─ 新 PM: buildCodeGenPipeline(MPM, MAM, …)               (RunCodeGen.cpp:96-101)
llc foo.ll
  llc.cpp main → compileModule → Target->createTargetMachine → addPassesToEmitFile（同上）
```

### 2.4 `addISelPasses`（IR 侧，`TargetPassConfig.cpp:935-956`）完整顺序

| 序 | 调用（行号） | 内容 | 条件 |
|---|---|---|---|
| 1 | `createLowerEmuTLSPass`（`:936-937`） | 模拟 TLS 降低 | `TM->useEmulatedTLS()` |
| 2 | `createTargetTransformInfoWrapperPass`（`:939`） | TTI 包装 | 总是 |
| 3 | `createObjCARCContractPass`（`:942-943`） | ObjC 契约 | 非 `-O0` |
| 4 | `createPreISelIntrinsicLoweringPass`（`:944`） | 内建内联函数预降低 | 总是 |
| 5 | `createExpandIRInstsPass`（`:945`） | 展开仍为 IR 的复杂指令 | 总是 |
| 6 | `addIRPasses()`（`:946`；实现 `:690-762`） | `Verifier`（`:693-694`）→ `TypeBasedAA/ScopedNoAliasAA/BasicAA`（`:701-703`）→ `LoopStrengthReduce`（`:707-710`，非 O0）→ `GCLowering/ShadowStackGCLowering`（`:716-717`）→ MachO `LowerGlobalDtors`（`:721-723`）→ `UnreachableBlockElimination`（`:726`）→ `ConstantHoisting`（`:729-730`）→ `ReplaceWithVeclib`（`:732-734`）→ `PartiallyInlineLibCalls`（`:736-738`）→ `PostInlineEntryExitInstrumenter`（`:741`）→ `ScalarizeMaskedMemIntrin`（`:746`）→ `ExpandReductions`（`:750-751`）→ `SelectOptimize`（`:754-755`） | 多数非 O0 |
| 7 | `addCodeGenPrepare()`（`:951`；实现 `:817-820`） | `CodeGenPrepareLegacyPass`（寻址模式成形、alloca 拆分…） | 非 O0 且未禁用 |
| 8 | `addPassesToHandleExceptions()`（`:952`；实现 `:766-813`） | SjLj/WinEH/Wasm/DwarfEH prepare，无 EH 模型时 `LowerInvoke` + `UnreachableBlockElimination`（`:807-812`） | 按目标 EH 模型 |
| 9 | `addISelPrepare()`（`:953`；实现 `:824-846`） | `addPreISel` 目标钩子（`:825`）→ SCC 顺序 DummyCGSCC（`:828-829`，IPRA 时）→ `InlineAsmPrepare`（`:831`）→ `SafeStack`（`:835`）→ `StackProtector`（`:836`）→ `print_isel_input`（`:838-840`）→ `Verifier`（`:844-845`） | 总是 |
| 10 | `addCoreISelPasses()`（`:955`；实现 `:848-933`） | 选指令选择器（`:853-865`：FastISel / GlobalISel / SelectionDAG）；GlobalISel：`addIRTranslator` → `addPreLegalizeMachineIR` → `addLegalizeMachineIR` → `addPreRegBankSelect` → `addRegBankSelect` → `addPreGlobalInstructionSelect` → `addGlobalInstructionSelect`（`:890-911`），失败回退 `createResetMachineFunctionLegacyPass`（`:915-917`）；DAG：`addInstSelector()`（`:921-923`）；`FinalizeISelID`（`:927`）；`printAndVerify("After Instruction Selection")`（`:930`） | 总是 |

> x86-64 默认（`clang -O2`）：`Selector = SelectionDAG`（`EnableGlobalISel` 未开，`:864-865`）；
> `-O0` 且目标支持时走 FastISel（`:861-863`）。

### 2.5 `addMachinePasses`（`TargetPassConfig.cpp:983-1179`）完整顺序

这是全体系的"骨架表"。`优化` 列指 `getOptLevel() != CodeGenOptLevel::None`（即非 `-O0`）。

| 序 | pass / 调用（行号） | 说明 | 条件 |
|---|---|---|---|
| 1 | `addMachineSSAOptimization()`（`:987-988`；实现 `:1182-1218`）：`EarlyTailDuplicateLegacy`（`:1184`）→ `OptimizePHIsLegacy`（`:1188`）→ `StackColoringLegacy`（`:1192`）→ `LocalStackSlotAllocation`（`:1196`）→ `DeadMachineInstructionElim`（`:1202`）→ `addILPOpts` 目标钩子（`:1207`）→ `EarlyMachineLICM`（`:1209`）→ `MachineCSELegacy`（`:1210`）→ `MachineSinkingLegacy`（`:1212`）→ `PeepholeOptimizerLegacy`（`:1214`）→ `DeadMachineInstructionElim`（`:1217`） | SSA 形机器优化块 | 优化 |
| 1' | 仅 `LocalStackSlotAllocation`（`:989-993`） | O0 替代路径 | 非 O0 为假 |
| 2 | `createRegUsageInfoPropPass`（`:995-996`） | IPRA 寄存器使用传播 | `EnableIPRA` |
| 3 | `MachinePipelinerID`（`:998-1000`） | 软件流水 | 优化且启用 |
| 4 | `addPreRegAlloc()` 目标钩子（`:1003`） | x86：… | 总是 |
| 5 | FSDiscriminator/profile（`:1012-1020`） | SampleFDO | 启用时 |
| 6 | **RA 块**：`getOptimizeRegAlloc()`（`:1238-1248`，`-regalloc` 显式选择也参与）为真走 `addOptimizedRegAlloc()`，否则 `addFastRegAlloc()`（`:1024-1027`） | 见 §2.6 | 总是（二选一） |
| 7 | `addPostRegAlloc()` 目标钩子（`:1030`） | | 总是 |
| 8 | `RemoveRedundantDebugValues`（`:1032`）、`FixupStatepointCallerSaved`（`:1034`） | | 总是 |
| 9 | `PostRAMachineSinking`（`:1038`）、`ShrinkWrap`（`:1039`） | shrink-wrap 在 PEI 前定保存区 | 优化 |
| 10 | `createPrologEpilogInserterPass()`（`:1044-1045`） | **PEI**；`PrologEpilogCodeInserterID` 未被替换时（`:1044`） | 总是 |
| 11 | `addMachineLateOptimization()`（`:1048-1049`；实现 `:1397-1413`）：`MachineLateInstrsCleanup`（`:1399`）→ `BranchFolderPass`（`:1402`）→ `TailDuplicateLegacy`（`:1405-1409`，需非结构化 CFG）→ `MachineCopyPropagation`（`:1412`） | 后 RA 优化块 | 优化 |
| 12 | `ExpandPostRAPseudosID`（`:1052`） | 展开 `COPY`/`SUBREG_TO_REG` 等标准伪（`ExpandPostRAPseudos.cpp:122-160`）与目标伪（x86 `X86ExpandPseudo.cpp`） | 总是 |
| 13 | `addPreSched2()` 目标钩子（`:1055`） | | 总是 |
| 14 | `ImplicitNullChecksID`（`:1057-1058`） | | 启用时 |
| 15 | 后 RA 调度：`PostMachineSchedulerID`（`-misched-postra`）或 `PostRASchedulerID`（`:1063-1069`） | **post-RA scheduler** | 优化且目标未自调度 |
| 16 | `addGCPasses()`（`:1072`；`GCMachineCodeAnalysisID`，`:1416-1419`） | | 总是 |
| 17 | `addBlockPlacement()`（`:1075-1076`；实现 `:1422-1437`，`MachineBlockPlacementID`） | **块布局** | 优化 |
| 18 | `FEntryInserter` / `XRayInstrumentation` / `PatchableFunction`（`:1079-1082`） | 插桩 | 总是（多为空转） |
| 19 | `addPreEmitPass()` 目标钩子（`:1084`） | x86：`X86FixupBWInsts`、`X86FixupLEAs`、`X86ExpandPseudo` 等 | 总是 |
| 20 | `createRegUsageInfoCollector`（`:1086-1089`） | IPRA 收集 | `EnableIPRA` |
| 21 | `FuncletLayout`（`:1093`）、`RemoveLoadsIntoFakeUses`（`:1095`）、`StackMapLiveness`（`:1096`）、`LiveDebugValues`（`:1097`）、`MachineSanitizerBinaryMetadata`（`:1098`） | 尾段杂项 | 总是 |
| 22 | `createMachineOutlinerPass`（`:1100-1106`） | 机器外提 | 优化且启用 |
| 23 | BB sections / function splitting / static data（`:1108-1166`） | 基本块分段 | 启用时 |
| 24 | `addPostBBSections()`（`:1168`）、`CFIFixup`（`:1170-1171`） | | 启用时 |
| 25 | `createStackFrameLayoutAnalysisPass`（`:1173`） | 布局分析输出 | 总是 |
| 26 | `addPreEmitPass2()` 目标钩子（`:1176`） | branch relaxation 类（x86 无：依赖 MC 层 relaxation） | 总是 |

### 2.6 RA 块的两条路径

**`addOptimizedRegAlloc`（`TargetPassConfig.cpp:1336-1390`，O1+ 默认）**：

| 序 | pass（行号） | 角色 |
|---|---|---|
| 1 | `DetectDeadLanesID`（`:1337`） | subreg 死道检测 |
| 2 | `InitUndefID`（`:1339`） | 补 `INIT_UNDEF` |
| 3 | `ProcessImplicitDefsID`（`:1341`） | 消化隐式 def |
| 4 | `UnreachableMachineBlockElimID`（`:1346`） | 不可达块删除（供 `-stop-before/after` 截取） |
| 5 | `LiveIntervalsID` + `SSAMachineSchedulerID`（`:1349-1352`） | SSA 调度（仅 `EnableSSAMachineScheduler`） |
| 6 | `LiveIntervalsID`（`:1354`） | 活跃区间（分析） |
| 7 | `MachineLoopInfoID`（`:1357`） | 循环信息（边分裂用） |
| 8 | `PHIEliminationID`（`:1358`） | **PHI 删除**（离 SSA） |
| 9 | `TwoAddressInstructionPassID`（`:1360`） | **二地址改写**（tie 破坏 SSA） |
| 10 | `RegisterCoalescerID`（`:1361`） | **copy 合并** |
| 11 | `RenameIndependentSubregsID`（`:1366`） | 独立 subreg 拆 vreg |
| 12 | `MachineSchedulerID`（`:1369`） | **pre-RA 调度** |
| 13 | `addRegAssignAndRewriteOptimized()`（`:1373`；实现 `:1299-1312`）：`createRegAllocPass(true)`（默认 `createGreedyRegisterAllocator` → `RAGreedy`，`:1258-1263`）→ `addPreRewrite()` → `VirtRegRewriterID`（`:1307`）→ `createRegAllocScoringLegacyPass`（`:1311`） | **RA + vreg 重写** |
| 14 | `StackSlotColoringID`（`:1376`） | 溢出槽合并 |
| 15 | `addPostRewrite()` 目标钩子（`:1380`） | |
| 16 | `MachineCopyPropagationID`（`:1384`） | copy 传播 |
| 17 | `MachineLICMID`（`:1389`） | post-RA LICM（提 reload/remat） |

**`addFastRegAlloc`（`TargetPassConfig.cpp:1322-1331`，`-O0`）**：
`PHIEliminationID`（`:1323`）→ （视目标）`TwoAddressInstructionPassID`（`:1326-1327`）→
`addRegAssignAndRewriteFast()`（`:1330`；实现 `:1290-1297`：`createRegAllocPass(false)`，
默认 `createFastRegisterAllocator` → `RegAllocFast`，`llvm/lib/CodeGen/RegAllocFast.cpp:2193`）。
**没有** LiveIntervals、coalescer、调度——vreg 直接在 `RegAllocFast` 里就近分配。

`-regalloc=<name>` 命令行（`TargetPassConfig.cpp:958-963`，`RegisterPassParser<RegisterRegAlloc>`
经 `RegisterRegAllocBase` 注册表，`llvm/include/llvm/CodeGen/RegAllocRegistry.h:33-57`）
优先于目标默认；显式选择 fast 即强制 O0 形态管线（`:1238-1248`）。

### 2.7 机器 pass 基类与属性驱动

**legacy**（`MachineFunctionPass.h:31-79`）：继承 `FunctionPass`，实现 `runOnMachineFunction`
（纯虚，`:47`）；`doInitialization` 缓存三个属性集（`:33-40`）：`getRequiredProperties` /
`getSetProperties` / `getClearedProperties`（`:57-65`）。执行（`MachineFunctionPass.cpp:52-126`）：

1. `getAnalysis<MachineModuleInfoWrapperPass>().getMMI()` 取 MMI，
   `MMI.getOrCreateMachineFunction(F)` 取/建 MF（`:56-57`）。
2. `#ifndef NDEBUG` 下 `verifyRequiredProperties(RequiredProperties)` 失败即
   `reportFatalUsageError`（`:61-73`）——这是"RA 后必须无 vreg"一类约束的执行点。
3. 运行前 `MFProps.reset(ClearedProperties)`（`:84`），然后 `runOnMachineFunction(MF)`。

`getAnalysisUsage` 默认把 LLVM IR 侧全部标记为保留（机器 pass 不得改 IR，
`MachineFunctionPass.h:10-14,49-55` 注释）。

**新 PM**：`MachineFunctionAnalysis`（`MachineFunctionAnalysis.h:26-47`）的
`Result::invalidate` 只在显式失效时删除（`MachineFunctionAnalysis.cpp:28-34`，
`preservedWhenStateless`）；`FreeMachineFunctionPass`（`:49-53`）负责释放。
新 PM pass 是普通结构体 `run(MachineFunction&, MachineFunctionAnalysisManager&)`，
属性约束由 `RequireAllMachineFunctionPropertiesPass` 与 pass 间插入的检查承担（注册表
`MachinePassRegistry.def:154-155`）。

**属性如何驱动跳过**：`NoVRegs` 置位后，`MachineCopyPropagation`、`PostRAScheduler` 等
在其 `run` 开头检查 `MF.getProperties().hasNoVRegs()` 提前返回；对保留 vreg 的目标
（`!TM.usesPhysRegsForValues()`），`TargetPassConfig.cpp:461-472` 直接 `disablePass(...)`
十个后 RA pass。bcc 采用同一模式（§4.2）。

### 2.8 pass 注册与命令行

**新 PM 文本名**：`llvm/include/llvm/Passes/MachinePassRegistry.def`（无 include guard 的
宏表，`llvm/lib/Passes/CodeGenPassBuilder.cpp:139` include 进来）。三类宏：
`MACHINE_MODULE_PASS`、`MACHINE_FUNCTION_ANALYSIS`（如 `"live-intervals"` `:28`、
`"machine-dom-tree"` `:60`、`"slot-indexes"` `:78`）、`MACHINE_FUNCTION_PASS`
（如 `"phi-node-elimination"` `:108`、`"two-address-instruction"` `:166`、
`"register-coalescer"` `:149`、`"machine-scheduler"` `:100`、`"prolog-epilog"` `:143`、
`"verify"` `:170`、`"dead-mi-elimination"` `:68`、`"unreachable-mbb-elimination"` `:168`）
与带参数的 `MACHINE_FUNCTION_PASS_WITH_PARAMS`（`"block-placement"` `:183-189`、
`"branch-folder"` `:191-198`、`"machine-sink"` `:200-205`、`"regallocfast"` `:207-211`、
`"greedy"` `:213-219`、`"virt-reg-rewriter"` `:221-224`）。`-passes=` 文本管线即用这些名字。

**legacy 文本名**：每个 pass 的 `INITIALIZE_PASS(NAME, DEBUG_TYPE, "Long Name", …)`
注册进 `PassRegistry`（例：`PrologEpilogInserter.cpp:145-150` 的 `PEILegacy`、
`ExpandPostRAPseudos.cpp:41,67-68` 的 `ExpandPostRALegacy`、
`MachineFunctionPrinterPass.cpp:83-84` 的 `machine-instr-printer`）。

**`llc` 工具选项**（核实）：

| 选项 | 位置 | 语义 |
|---|---|---|
| `-run-pass=a,b` | `llc.cpp:255-258` | 仅对 `.mir` 输入有效（`:808-810`）；`addPass`（`:475-500`）按名查 legacy `PassRegistry`，包 `TPC.addMachinePrePasses()`/`addMachinePostPasses(Banner)`（`:670-686`）后加入；`none` 跳过全部 |
| `-passes=<pipeline>` | `llc.cpp:420-423` | 新 PM 语法（与 `-run-pass` 互斥） |
| `-stop-before/-stop-after/-start-before/-start-after=<pass>` | 24.x 由 `llvm/lib/CodeGen/CodeGenOptions.td:747-757` 生成 `codegen::` 选项；legacy 语义在 `TargetPassConfig.cpp:84-87,289-290,576-616` | 截取管线；`setStartStopPasses`（`TargetPassConfig.h:121`）在构造时解析 |
| `-print-after=<pass>` / `-print-after-all` | `llvm/lib/IR/PrintPasses.cpp:35-46` | pass 后打印（机器 pass 打印经 `createPrinterPass` → `MachineFunctionPrinterPass`） |
| `-verify-machineinstrs` | `TargetPassConfig.cpp:449-454` | `MachineVerifierMode::Each`（`Support/CodeGen.h:316-323`）；`createMachineVerifierPass` 在 `MachineVerifier.cpp:418` |
| `-filetype=asm/obj/null` | `llc.cpp:331-350` | 决定 AsmPrinter 的 streamer 形态 |
| `-regalloc=<name>` | `TargetPassConfig.cpp:958-963` | RA 选择器（见 §2.6） |

**`llc` 的 MIR 输入路径**（`llc.cpp`）：`createMIRParserFromFile` →
`MIR->parseIRModule(SetDataLayout)`（`:667-670`）→ 建 TargetMachine/MMIWP →
`MIR->parseMachineFunctions(*M, MMIWP->getMMI())`（`:869-871`）→ 按 `-run-pass` 走
`addPass`（单 pass 路径）或完整 `addPassesToEmitFile`。

### 2.9 管线位置总述

- `MachineFunction` 的创建/释放夹在整条管线两端：
  legacy 由 `MMI.getOrCreateMachineFunction`（首见）与
  `createFreeMachineFunctionPass`（`CodeGenTargetMachineImpl.cpp:245`）负责；
  新 PM 由 `MachineFunctionAnalysis` + `FreeMachineFunctionPass` 负责。
- `MachineVerifier` 在 `MachineVerifierMode::Each` 时夹在每个机器 pass 之间
  （经 `addMachinePostPasses`，`TargetPassConfig.cpp:677-686`）；
  截取管线时在末端补一次（`CodeGenTargetMachineImpl.cpp:237-239`）。
- pass 名 → 本体系其他文档的定位引用约定："位于 `addMachinePasses` 第 N 步"
  （即 §2.5 表的"序"列）或"位于 `addOptimizedRegAlloc` 第 M 步"（§2.6）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

| 事实 | 位置 |
|---|---|
| bcc 编译管线止于 `ir::Module` → `IRPrinter` → `.ll` 文本；无任何机器 pass 概念 | `src/codegen/codegen_module.cc:9-27` |
| 后端全量委托外部 `llc`（离线人工对照），仓库内无进程调用 | 全树检索无 `llc` 引用 |
| 中端侧已有 New PM 风格的 pass/分析管理器设计（`PassManager`/`AnalysisManager`/`PreservedAnalyses`），尚未落地；机器层无对应物 | `../opt/infra/pass-manager.md`（设计稿） |
| 无 `.mir`/MIR 打印、无 `-run-pass` 等价物、无机器 verifier | 全树 |

### 3.2 与 LLVM 的取舍

| 决定 | 选择 | 理由 |
|---|---|---|
| 载体 | 只做一套：`MachineFunctionPass` 基类 + 顺序 `Run(MachineFunction&)`，**不做**双 PM | bcc 只有一个编译器入口；复刻两套装配是纯成本。新 PM 的结构体式 pass 概念借给中端（`../opt/infra/pass-manager.md`），机器层保持虚函数简单形态 |
| 装配器 | `MachinePipelineBuilder`（自由函数 + 显式 `AddPass`），不引入 `TargetPassConfig` 的替换/插入/禁用三件套 | bcc 目标只有一个（x86-64），目标钩子先做成两个固定扩展点（§4.4）；替换机制等出现第二个目标再补 |
| 截取 | 实现 `-emit-mir=<stage>`/`-run-machine-pass=<name>`，语义对齐 `-stop-after`/`-run-pass` | golden 测试与单 pass 调试是刚需；start/stop 的"实例计数"复杂度不复制 |
| 属性护栏 | 复刻 required/set/cleared 三元组 + `NoVRegs` 驱动跳过 | `MachineFunctionPass.cpp:63-73` 的 required 断言以极低成本挡住一大类 pass 误用 |
| verifier | `VerifyLite`（`machine-ir-data-model.md` §7.1）默认逐 pass（Debug），发布构建末端一次 | 对齐 `MachineVerifierMode::Each/End` |
| pass 名 | `static constexpr std::string_view kName`，注册表一张 `std::map<std::string_view, Factory>` | 与中端 `kName` 约定一致（`../opt/infra/pass-manager.md` §1.2）；`-run-machine-pass=` 按名构造 |
| `-mbackend` | `-mbackend=llc`（默认）/`-mbackend=native` | native 管线不成熟前保持 llc 默认；TU 级开关即 LLVM "整管线替换"的最简对应（见 §5.2） |
| 函数遍历顺序 | 直接按 `ir::Module` 的函数序 | 不复制 IPRA 的 SCC 顺序（`requiresCodeGenSCCOrder`，`TargetPassConfig.h:146-148`）；bcc 无过程间寄存器复用 |

### 3.3 算法流程与难点

**执行算法**（与中端 `PassManager::Run` 同型，`../opt/infra/pass-manager.md` §3.3）：

```
RunMachineFunction(mf, builder):
  pa_required = 头 pass 的 required 汇总
  for p in builder.passes_:
      if p.Required not subset of mf.properties: report_fatal("property check failed")
      mf.properties.reset(p.Cleared)
      changed = p.Run(mf)                       # 返回是否修改
      if debug_verify_each: mf.VerifyLite()     # MachineVerifierMode::Each 等价
      if trace: EmitTrace(p.kName, mf, changed) # -print-after 等价
```

**难点清单**：

| 难点 | 说明 | 化解 |
|---|---|---|
| 阶段间隐式契约多 | 如"PEI 后帧索引必须绝迹"、"RA 后必须 NoVRegs" | 每条契约 = `MFProperties` 一位 + `VerifyLite` 检查项（`machine-ir-data-model.md` §7.1 #5/#6） |
| golden 编号稳定性 | MBB/MI 编号随实现漂移会弄脏 diff | 块号沿用 IR 块序 + 新块递增；golden 测试禁止重排块号的无意义 churn（pass 实现规约） |
| 单 pass 运行需要"合法输入" | `-run-machine-pass=ra` 吃到的 `.mir` 必须处于 RA 前状态 | `.mir` 文件头记录 `properties` 快照，读取时恢复（对齐 LLVM `.mir` 头部的 `properties:` 字段做法） |
| O0/O1 双路径维护 | 两条 RA 路径共享后半段 | M4 只实现 fast 形态；`-O` 值映射为固定 flags（§5.2），optimized 形态 M5 引入时按 §2.6 表逐项补 |

---

## 4. 数据结构与 Class API 设计

### 4.1 `include/bcc/mi/machine_pass.hh`（规划：机器 pass 基类）

```cpp
#pragma once
#include <string_view>
#include "bcc/mi/machine_function.hh"

namespace bcc::mi {

/// 机器 pass 基类（llvm::MachineFunctionPass, MachineFunctionPass.h:31 的
/// 直接对应；"返回是否修改"的约定同 legacy FunctionPass）。
class MachineFunctionPass {
 public:
  virtual ~MachineFunctionPass() = default;

  /// pass 注册名（= 文本管线名 = 观测输出名），如 "phi-elimination"。
  virtual std::string_view Name() const = 0;
  /// 主入口；返回是否有修改。
  virtual bool Run(MachineFunction& mf) = 0;

  /// 属性三元组（MachineFunctionPass.h:57-65；MachineFunctionPass.cpp:33-40,63-87）。
  virtual MFProperties Required() const { return {}; }   // 默认无要求
  virtual MFProperties Cleared() const { return {}; }    // 运行前清位
  virtual MFProperties Set() const { return {}; }        // 成功后置位

 protected:
  /// 声明"不改 CFG"（对齐 AU.setPreservesCFG；供调度器/验证器复用判断）。
  bool preserves_cfg_ = false;
};

/// pass 注册表：名字 → 工厂（新 PM MachinePassRegistry.def 的最小等价物）。
class MachinePassRegistry {
 public:
  using Factory = std::unique_ptr<MachineFunctionPass> (*)();
  static MachinePassRegistry& Instance();
  void Register(std::string_view name, Factory f);
  std::unique_ptr<MachineFunctionPass> Create(std::string_view name) const;  // 未知名报错
  std::vector<std::string_view> Names() const;    // 供 -help / 管线打印
};

}  // namespace bcc::mi

// 每个 pass .cc 尾部的注册样板：
//   namespace { struct P final : mi::MachineFunctionPass { … } ; }
//   REGISTER_MACHINE_PASS("phi-elimination", P)
```

### 4.2 属性使用规约（对齐 §2.7）

| pass（bcc 名） | Required | Set | Cleared |
|---|---|---|---|
| `phi-elimination` | `is_ssa` | `no_phis` | — |
| `two-address` | — | — | `is_ssa`（离 SSA，对齐 `MachineRegisterInfo::leaveSSA`，`MachineRegisterInfo.h:224-225`） |
| `coalesce-lite` | `no_phis` | — | — |
| `ra-fast` / `ra-greedy` | `no_phis` | `no_vregs`, `tracks_liveness=false` | `is_ssa` |
| `pei-lite` | `no_vregs` | `frame_finalized` | — |
| `expand-pseudos` | `no_vregs` | — | — |
| `peephole` 等 | `frame_finalized` 或 `no_vregs`（按需） | — | — |

`no_vregs` 置位后，B5 的每个 pass 开头 `if (mf.properties.no_vregs) return false;`
为跳过模式（对齐 `TargetPassConfig.cpp:461-472` 的 disablePass 效果）。

### 4.3 `include/bcc/mi/pipeline_builder.hh`（规划：装配器）

```cpp
#pragma once
#include <memory>
#include <vector>
#include "bcc/mi/machine_pass.hh"

namespace bcc::mi {

class MachinePipelineBuilder {
 public:
  explicit MachinePipelineBuilder(MachinePassRegistry& reg);

  /// 按注册名追加（-passes= 文本管线的等价物；未知名报错）。
  MachinePipelineBuilder& AddPass(std::string_view name);
  MachinePipelineBuilder& AddPass(std::unique_ptr<MachineFunctionPass> p);

  /// 截取：遇到 first 前的 pass 全部丢弃；遇到 last 后不再接收
  /// （对齐 TargetPassConfig 的 start/stop 语义，TargetPassConfig.cpp:576-616）。
  MachinePipelineBuilder& StopAfter(std::string_view first);   // 跑到 first 为止
  MachinePipelineBuilder& StartBefore(std::string_view first); // 从 first 开始

  /// 执行；Debug 构建逐 pass VerifyLite（-verify-machine-func）。
  void Run(MachineFunction& mf) const;

  /// 打印装配序列（-print-pipeline 观测用）。
  void Print(std::ostream& os) const;

 private:
  struct Entry {
    std::unique_ptr<MachineFunctionPass> pass;
  };
  std::vector<Entry> passes_;
  bool stopped_ = false;
};

/// 阶段序列装配（§5.2 的 M3/M4 表即此函数的实现）。
/// hook_before_ra / hook_after_pei 是仅有的两个目标扩展点
/// （对齐 addPreRegAlloc/addPostRegAlloc 的最小子集）。
void BuildNativePipeline(MachinePipelineBuilder& b,
                         int opt_level,                     // 0/1/2
                         bool enable_scheduler /* M6 */);

}  // namespace bcc::mi
```

### 4.4 装配入口与 driver 集成

```cpp
// driver 侧（规划，src/driver/…）：
//   -mbackend=llc（默认）：现状路径 —— IRPrinter 产出 .ll，外部 llc 消费
//   -mbackend=native：
//     for (auto* fn : ir_module.functions()) {
//       mi::MachineFunction mf(fn);
//       SelectAndLegalize(mf);            // B1（M3）：IR → 目标 MIR
//       mi::MachinePipelineBuilder b(reg);
//       mi::BuildNativePipeline(b, opt_level, enable_sched);
//       b.Run(mf);
//       EmitObject(mf, mc_ctx);           // B6/M3 直通：EncodeMI + ElfWriter
//     }
```

### 4.5 使用示例

```cpp
// 单 pass 驱动（对齐 llc -run-pass=two-address-instruction foo.mir）：
mi::MachineFunction mf = mi::ParseMirFile("foo.mir");     // 恢复 properties 快照
mi::MachinePipelineBuilder b(reg);
b.AddPass("two-address");
b.Run(mf);
mf.Print(std::cout);                                      // 走 golden 对比
```

```cpp
// 观测：每个 pass 前后 dump（对齐 -print-after-all）：
b.SetTraceCallback([](std::string_view name, const mi::MachineFunction& mf, bool changed) {
  std::cerr << "# After " << name << (changed ? " (changed)" : "") << ":\n";
  mf.Print(std::cerr);
});
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/mi/machine_pass.hh` | 新增（规划） | `MachineFunctionPass`、`MachinePassRegistry` |
| `include/bcc/mi/pipeline_builder.hh` | 新增（规划） | `MachinePipelineBuilder`、`BuildNativePipeline` |
| `src/mi/machine_pass.cc` | 新增（规划） | 注册表、REGISTER 宏展开 |
| `src/mi/pipeline_builder.cc` | 新增（规划） | Run/截取/trace |
| `src/driver/*.cc` | 修改（规划） | `-mbackend`、`-emit-mir`、`-run-machine-pass`、`-print-mir` 选项接 driver（现 driver 无后端选项，见 `../opt/infra/pipeline-builder-and-cli.md` 的 CLI 分区约定） |
| `tests/unittest/mi/pipeline_test.cc` | 新增（规划） | §7 |
| `tests/golden/mi/**/*.mir` | 新增（规划） | golden 管线截取 |

**不需要改**：`include/bcc/ir/`、`src/codegen/`（-mbackend=llc 路径原样保留）、`src/as/`。

---

## 6. 命令行选项（Command-Line Options）

| bcc 规划 | LLVM 对应（核实位置） | 语义 |
|---|---|---|
| `-mbackend=llc\|native` | （无对应；LLVM 目标即后端） | 后端选择；llc 保持默认直至语料全绿 |
| `-emit-mir=<pass-name>` | `llc -stop-after=<pass>`（`CodeGenOptions.td:753-756`；语义 `TargetPassConfig.cpp:84-87,576-616`） | 跑到 `<pass>` 后写 `.mir` 退出 |
| `-run-machine-pass=<name>` | `llc -run-pass=<name>`（`llc.cpp:255-258,475-500`） | 输入 `.mir`，仅跑指定 pass（可逗号分隔） |
| `-print-mir[=<pass-name>]` | `-print-after`/`-print-after-all`（`llvm/lib/IR/PrintPasses.cpp:35-46`） | pass 后打印 |
| `-verify-machine-func[=each\|end]` | `-verify-machineinstrs`（`TargetPassConfig.cpp:449-454`；`Support/CodeGen.h:316-323`） | Debug 默认 each |
| `-time-passes` | `-time-passes`（StandardInstrumentations 接入，见 `../opt/infra/observability.md`） | 分 pass 计时 |
| `-regalloc=fast\|greedy`（M5 起） | `-regalloc=`（`TargetPassConfig.cpp:958-963`，`RegAllocRegistry.h`） | 显式 RA 选择（同时决定 O0/O1 RA 形态，对齐 `getOptimizeRegAlloc` `:1238-1248`） |

注：bcc 的 `-O` 只影响 `BuildNativePipeline(opt_level, …)` 的分支（O0 走 fast 形态），
不引入 LLVM 的逐 pass 阈值体系。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 单元测试矩阵

| # | 场景 | 预期 |
|---|---|---|
| 1 | 注册表按名构造全部 pass | 每个 `kName` 可 `Create`；重复注册报错 |
| 2 | Required 属性不满足 | `Run` 前 report_fatal，消息含 pass 名与缺失位（对齐 `MachineFunctionPass.cpp:63-73`） |
| 3 | Cleared 生效：`two-address` 运行后 `is_ssa == false` | 属性位正确 |
| 4 | `StopAfter("pei-lite")` 截取 | 后续 pass 未执行；`-emit-mir` 产物与完整管线中途 dump 一致 |
| 5 | `-run-machine-pass` round-trip：完整管线在 pass X 前后的 MIR，喂给单 pass 运行 | 输出逐字节一致 |
| 6 | trace 回调逐 pass 触发 | 次序与 `Print` 的装配序列一致 |
| 7 | O0 管线不含 `coalesce-lite`/调度 | 装配序列断言 |
| 8 | no_vregs 后 B5 pass 跳过 | `Run` 返回 false 且 MIR 无变化 |
| 9 | 未知名 `AddPass`/`-run-machine-pass=typo` | 报错并列出近邻名字 |
| 10 | 管线重复执行同一 MF（幂等性冒烟） | 第二次运行 `changed == false` 的 pass 占比符合设计（各 pass 文档单列） |

### 7.2 Golden 与差分

- **管线截取 golden**：M4 语料每例在 `phi-elimination`/`two-address`/`ra-fast`/`pei-lite`/
  `expand-pseudos` 五个截点各存一份 `.mir`；任何 pass 改动必须解释 diff。
- **LLVM 对照**：同一 `.ll` 输入，`llc -mtriple=x86_64 -O0 -stop-after=<对应阶段>` 与 bcc
  截取产物做结构 diff（指令序列、tie/implicit 位），登记偏差清单；行为正确性仍由
  执行 oracle（emitted 代码经clang/原生路径执行）与 `tests/regression` 差分兜底。
- **全链验收（M4）**：`-mbackend=native` 全语料可执行、与 `-mbackend=llc` 行为零差异、
  对象大小 ≤ 2.5×（同 `machine_codegen.md` §6 的既定判据）。

---

## 8. 可观测性设计（Observability）

- **管线打印**：`MachinePipelineBuilder::Print` 输出装配序列（pass 名逐行），driver 加
  `-print-pipeline` 暴露；LLVM 对应物是 `-print-pipeline-passes` / 新 PM 管线文本。
- **逐 pass 前后 MIR**：`-print-mir` 的 trace 回调（§4.5）；输出带 banner
  `# After <pass>:`（对齐 `MachineFunctionPrinterPass.cpp:46`）。
- **计时**：每 pass 计时器接入 `../opt/infra/observability.md` 的 `-time-passes` 机制，
  分组名 `mi::<pass>`。
- **统计**：`NumMachinePassesRun`、`NumPropertySkips`（no_vregs 跳过次数）、
  `NumVerifyLiteFailures`；`-stats` 汇总。
- **属性违约即 fatal**：消息格式 `"properties required by <pass> are not met: <bits>"`
  （对齐 `MachineFunctionPass.cpp:64-71` 的输出形态），保证 CI 一眼定位违约 pass。

---

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| T1 `MachineFunctionPass` 基类 + 属性三元组 | 数据模型 T2（`machine-ir-data-model.md` §9） | `machine_pass.hh/.cc` | §7.1 #2、#3 |
| T2 注册表 + `REGISTER_MACHINE_PASS` 样板 | T1 | 按名构造 | §7.1 #1 |
| T3 `MachinePipelineBuilder`（Run/截取/trace） | T1 | builder | §7.1 #4–#6、#9 |
| T4 driver 选项接入（`-mbackend/-emit-mir/-run-machine-pass/-print-mir`） | T3 | CLI | §7.1 #5；与既有选项无冲突 |
| T5 M4 管线装配（fast 形态） | T3 + B3 各 pass | `BuildNativePipeline` O0 分支 | §7.1 #7；golden 五截点 |
| T6 VerifyLite 逐 pass 接入 | 数据模型 T6 | debug 默认开启 | §7.1 #2/#8 |
| T7 O1+ 管线（coalesce-lite/pre-RA 调度/块布局占位） | M5/M6 | O1 分支 | §7.2 结构 diff 收敛 |

**完成定义**：§7.1 十项全绿；M4 语料 golden 五截点稳定；`-mbackend=native` 与
`-mbackend=llc` 行为零差异；`-print-pipeline` 输出与本篇 §5.2 表逐行一致。本篇随后降级为
"参考骨架"：B1–B6 各篇引用 §2.5/§2.6 的行号表格定位自己的 pass。

# 全局指令选择与快速指令选择（GlobalISel and FastISel）

> LLVM 有三条把 LLVM IR 变成目标指令的路线：SelectionDAG（每基本块 SSA DAG + TableGen 匹配表，
> 细节见 [selectiondag-route.md](selectiondag-route.md)）、GlobalISel（整函数 generic MIR 上的
> 四段流水线）与 FastISel（逐指令的快速直选，失败则移交 SDAG）。**GlobalISel 是 bcc M3 指令选择
> 的形态模板**：bcc 的 IR 天然接近 generic MIR（无向量、无 intrinsic、显式 `load`/`store`、
> 单一通用寄存器类），"机械翻译 → 合法化 → 地址成形 → 模式选择"的分段纪律可以几乎原样搬用；
> FastISel 则是被评估后**不采纳**的路线（bcc 的分段选择器在 -O0 同样够用）。本文先逐一核实
> LLVM 侧实现，再给出 bcc 的采纳结论；bcc 自己的选择器核心设计在
> [bcc-staged-selector.md](bcc-staged-selector.md)。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（LLVM 实现分析 + bcc 形态论证） |
> | LLVM 参照 | `llvm/lib/CodeGen/GlobalISel/`（`IRTranslator.cpp`、`Legalizer.cpp`、`LegalizerHelper.cpp`、`RegBankSelect.cpp`、`InstructionSelect.cpp`、`GIMatchTableExecutor.cpp`、`Combiner.cpp`、`Localizer.cpp`、`LoadStoreOpt.cpp`、`GISelValueTracking.cpp`、`MachineIRBuilder.cpp`、`CallLowering.cpp`）；`llvm/lib/CodeGen/{TargetPassConfig,ResetMachineFunctionPass,FinalizeISel}.cpp`；`llvm/lib/CodeGen/SelectionDAG/FastISel.cpp`；`llvm/lib/Target/X86/GISel/`（`X86InstructionSelector.cpp`、`X86CallLowering.cpp`、`X86LegalizerInfo.cpp`、`X86RegisterBankInfo.cpp`、`X86PreLegalizerCombiner.cpp`、`X86PostLegalizerCombiner.cpp`）；`llvm/include/llvm/Target/GenericOpcodes.td` |
> | 依赖 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（bcc 的 `MachineFunction` 数据模型）、[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)（管线装配）、[selectiondag-route.md](selectiondag-route.md)、[tablegen-target-description.md](tablegen-target-description.md) |
> | 被依赖 | [bcc-staged-selector.md](bcc-staged-selector.md)（bcc 分段选择器核心设计，本文档为其形态论证与 LLVM 对照） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

### 1.1 三条路线的分工

| 路线 | 表示 | 入口 | 使用方（24.0.0git 实况） |
|---|---|---|---|
| SelectionDAG | 每基本块的 SSA DAG（`SDNode`/`SDValue`） | `SelectionDAGISel`（`llvm/lib/CodeGen/SelectionDAG/SelectionDAGISel.cpp`） | x86 `-O1` 及以上默认；绝大多数目标的默认 |
| GlobalISel | 整函数 generic MIR（`G_*` opcode + 无限 vreg + `LLT`） | `llvm/lib/CodeGen/GlobalISel/` 四段：`IRTranslator` → `Legalizer` → `RegBankSelect` → `InstructionSelect` | AArch64 `-O0` 默认（`AArch64TargetMachine.cpp:120-128` 的 `isGlobalISelOptNone`）；AMDGPU 全级别；其余目标用 `-global-isel` 显式开启 |
| FastISel | 直接在 IR 上逐指令直选，产出 `MachineInstr` | `llvm/lib/CodeGen/SelectionDAG/FastISel.cpp` + 目标 `X86FastISel.cpp` | x86 `-O0` 默认（`TargetPassConfig.cpp:861-863`），失败时逐构造回退 SDAG |

三条路线的选择逻辑收敛在一个函数里：`TargetPassConfig::addCoreISelPasses`
（`llvm/lib/CodeGen/TargetPassConfig.cpp:848-865`）——`-fast-isel` 显式开启时选 FastISel；
`-global-isel`（或 `TargetMachine::Options.EnableGlobalISel`）开启时选 GlobalISel；
否则 `-O0` 且目标声明 `O0WantsFastISel` 时选 FastISel（`TargetPassConfig.cpp:850` 默认置真）；
其余一律 SelectionDAG。对 x86-64 的 clang `-O0` 编译，默认走的是 **FastISel + SDAG 兜底**，
不是任何一条"现代"路线——这正是 LLVM 自己也承认 FastISel 正被 GlobalISel 逐步替代的证据。

### 1.2 GlobalISel 的分段设计

GlobalISel 把"指令选择"拆成四个可独立打印、独立测试、独立验证的阶段，全部工作在同一张
`MachineFunction`（generic MIR）上：

1. **IRTranslator**：机械的 1:1 翻译。每条 LLVM IR 指令映射到一条 generic opcode
   （`G_ADD`、`G_LOAD`、`G_ICMP`、`G_ZEXT`、`G_BR`……），无物理寄存器、无合法性假设；
   调用经由目标 `CallLowering` hook 降低。
2. **Legalizer**：迭代重写非法的 (opcode, type) 组合，动作有
   `WidenScalar`/`NarrowScalar`/`Lower`/`Libcall`/`Custom` 等；合法化产生的"残迹"
   （artifact，如窄化后的 `G_ZEXT`）由 `LegalizationArtifactCombiner` 合并消除，直到不动点。
3. **RegBankSelect**：给每个 vreg 指派**寄存器银行**（x86 上 GPR vs FPR），插入跨 bank 的
   `COPY`，模式有 `Fast`/`Greedy` 两种。
4. **InstructionSelect**：把 generic 指令改写为真正的目标指令。匹配表由 TableGen 从
   `.td` pattern 生成，由统一的 `GIMatchTableExecutor` 表解释器执行；表未覆盖的留给目标
   手写 C++（x86 即如此）。

每个阶段之间可以插入目标自己的 combiner（x86：pre-legalizer 与 post-legalizer 各一个），
AArch64 还会插入 `Localizer`（把常量/拷贝挪近使用点）与 `LoadStoreOpt`。

### 1.3 FastISel 的契约

`FastISel.cpp` 文件头注释给出了它的完整设计定位（`llvm/lib/CodeGen/SelectionDAG/FastISel.cpp:17-21`）：

> "Fast" instruction selection is designed to emit very poor code quickly. …
> "Fast" instruction selection is able to fail gracefully and transfer control
> to the SelectionDAG selector for operations that it doesn't support.

即：目标是**编译速度**而非代码质量；不做复杂 lowering（非法类型/多数操作直接不支持）；
只做少数降低编译时间反而更快的"优化"（如常量折叠进立即数）；**核心契约是"优雅失败"**——
任何不支持的构造都可以把该函数交回 SDAG 选择器，从而不必复制 SDAG 的复杂 lowering 逻辑。
x86 侧入口是 `X86FastISel::fastSelectInstruction` 的 switch（`X86FastISel.cpp:3817-3860`）：
`Load`/`Store`/`Ret`/`ICmp`/`CondBr`/`Shl`/`Mul`/`SDiv`/`Select`/`Trunc` 等各有一个
`X86Select*` 处理器，覆盖不了的返回 false 回退 SDAG。

### 1.4 路线对比

| 维度 | SelectionDAG | GlobalISel | FastISel |
|---|---|---|---|
| 选择单位 | 每基本块 DAG，跨块值在块边界重物化（`COPY`） | 整函数 MIR，值就是 vreg | 逐指令，跨块值靠 `FunctionLoweringInfo` |
| 正则性 | DAG 形状自由度大，需 token factor 保序 | 固定四段，每段输入输出形态确定 | 无中间形态，直接发指令 |
| 编译速度 | 慢（建 DAG + 多轮 combine + 匹配） | 中（多段线性扫描；比 SDAG 快、比 FastISel 慢） | 最快（设计目标即"快速地生成很差的代码"） |
| 代码质量 | 目标上限最高（x86 的 lea/test/setcc 形状都在 SDAG 管线里养出来的） | AArch64 已达可用水平，x86 未默认 | 显著最差（文件头自述 "very poor code"） |
| 可测试性 | `-debug-only=isel`、DAG 可视化，单点难测 | 每段 `-stop-after=<pass>` 出 MIR 文本，单元测试可断言（`llvm/test/CodeGen/AArch64/GlobalISel/` 840 个文件） | 几乎只有端到端测试 |
| 表来源 | TableGen → `X86GenDAGISel.inc` 决策树 | TableGen → `X86GenGlobalISel.inc` 匹配表（`GIM_*`/`GIR_*` 编码），另有大量目标 C++ 兜底 | 手写 C++（读同一份 `InstrDesc` 选简单操作） |
| 失败语义 | 全函数必须成功 | 失败可置 `FailedISel` 属性 → `ResetMachineFunction` 重置 → SDAG 全函数重跑 | 逐构造失败 → SDAG 重跑该函数 |
| 对 bcc 的意义 | 不采纳（DAG/token factor 的自由度由调度器重derive，规模不匹配） | **采纳形态**（分段纪律 + 通用 opcode + C++ 表） | 不采纳（分段选择器在 bcc 的 -O0 形态同样够用，且无需双选择器） |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

**通用基础设施**（`llvm/lib/CodeGen/GlobalISel/`，行数为 24.0.0git 实测）：

| 文件 | 行数 | 核心内容 |
|---|---|---|
| `IRTranslator.cpp` | 5555 | `IRTranslatorImpl::runOnMachineFunction`（:854）驱动；`translate(const Instruction&)`（:4864）经 `HANDLE_INST` 宏分发到 `translateAdd`/`translateLoad`/…；`translateBinaryOp`（:1086）；`translateAlloca`（:4069）；调用降低走 `CLI->lowerCall`（:3632）；翻译失败置 `MF.getProperties().setFailedISel()`（:887） |
| `MachineIRBuilder.cpp` | 1617 | 构建 API：`buildConstant`（`MachineIRBuilder.h:952`）、`buildLoad`（:1040）、`buildStore`（:1082）、`buildBrCond`（:916）、`buildFrameIndex`（:486） |
| `Legalizer.cpp` | 435 | `legalizeMachineFunction`（:183）：双工作表（`InstList` + `ArtifactList`）迭代到不动点 |
| `LegalizerHelper.cpp` | 11678 | 各动作的实现：`widenScalar`（`LegalizerHelper.h:117`）、`narrowScalar`（:111）、`lower`（:125）、`fewerElementsVector`（:129）、`moreElementsVector`（:134） |
| `LegalizerInfo.h` | — | `LegalizeAction` 枚举（`llvm/include/llvm/CodeGen/GlobalISel/LegalizerInfo.h:44-90`）：`Legal`/`NarrowScalar`（:52）/`WidenScalar`（:57）/`FewerElements`（:62）/`MoreElements`（:67）/`Bitcast`（:72）/`Lower`（:78）/`Libcall`（:83）/`Custom`（:87）/`Unsupported`（:90） |
| `LegalizationArtifactCombiner.h` | — | artifact 合并器（class :35；`isArtifactCast` :41 判定 `G_TRUNC`/`G_ZEXT`/`G_SEXT`/`G_ANYEXT` 一类） |
| `Combiner.cpp` | 352 | 通用 combiner 框架（"common code to combine machine functions at generic level"）；规则实现分散在 `CombinerHelper.cpp`、`CombinerHelperCasts.cpp`、`CombinerHelperCompares.cpp`、`CombinerHelperVectorOps.cpp` |
| `RegBankSelect.cpp` | 1795 | bank 指派 + 跨 bank 拷贝插入；`RegBankSelectMode::{Fast,Greedy}`（`RegBankSelect.h:79,:83`，默认 `Fast`） |
| `InstructionSelect.cpp` | 441 | `InstructionSelectImpl::runOnMachineFunction`（:151）——逐 MBB（逆后序）调用目标 selector 的 `select(MI)` |
| `GIMatchTableExecutor.cpp` | 96 | 匹配表执行器的公共部分；表解释模板 `executeMatchTable`（`GIMatchTableExecutor.h:733`） |
| `Localizer.cpp` | 317 | 把全局化的常量/拷贝就近重物化到使用块 |
| `LoadStoreOpt.cpp` | 1109 | 相邻 `G_LOAD`/`G_STORE` 的合并优化（可选 pass） |
| `GISelValueTracking.cpp` | 3329 | MIR 上的 KnownBits 计算：`getKnownBits`（`GISelValueTracking.h:99`），供选择期判定用 |
| `CallLowering.cpp` | 1488 | 调用约定公共机制：`ValueAssigner`（`CallLowering.h:177`）、`IncomingValueAssigner`（:232）、`OutgoingValueAssigner`（:238）、`IncomingValueHandler`（:334） |

**generic opcode 的定义位置**：全部在 `llvm/include/llvm/Target/GenericOpcodes.td`
（285 个 `def G_`），由 `Target.td:1718` include，经 TableGen 生成 `TargetOpcodes.inc`。
代表项：`G_ADD`（:308）、`G_LOAD`（:1383）、`G_STORE`（:1444）、`G_ICMP`（:499）、
`G_SELECT`（:527）、`G_PTR_ADD`（:534）、`G_FRAME_INDEX`（:125）、`G_BRCOND`（:1681）、
`G_ZEXT`（:74）、`G_TRUNC`（:83）、`G_IMPLICIT_DEF`（:111）、`G_PHI`（:118）、
`G_VAARG`（:191）。目标可再定义自己的 generic opcode：x86 在
`llvm/lib/Target/X86/X86InstrGISel.td` 加了 `G_FILD`/`G_FIST`/`G_WRAPPER_RIP` 等，
并用 `GINodeEquiv` 与 SDAG 节点挂钩。

**X86 GISel 实例**（`llvm/lib/Target/X86/GISel/`，目录实测 9 个文件）：

| 文件 | 核心内容 |
|---|---|
| `X86CallLowering.cpp` | `lowerReturn`（:147）、`lowerFormalArguments`（:264）、`lowerCall`（:322）。`lowerCall` 只接受 Linux C / `X86_64_SysV`；直接构建目标指令 `CALL64r`/`CALL64pcrel32`（无 generic call opcode），参数编组用 `X86OutgoingValueAssigner(CC_X86)` + `determineAndHandleAssignments`；varargs 场景按 AMD64 ABI 把 SSE 寄存器数装入 `%al`（`MOV8ri` + 隐式 use，:437-450） |
| `X86InstructionSelector.cpp` | class :62；`select(MI)` 先跑 `selectImpl`（TableGen 匹配表，:407），表未命中再走手写 C++ switch（:418-460）：`G_LOAD/G_STORE`→`selectLoadStoreOp`、`G_ICMP`→`selectCmp`、`G_ZEXT`→`selectZext`、`G_BRCOND`→`selectCondBranch`、`G_UADDE` 族→`selectUAddSub`（宽度 switch 选 `ADD8rr`…`ADD64rr`，:1225-1245）、`G_PHI`→`selectImplicitDefOrPHI`；地址匹配器 `selectAddr`（:126，返回 `ComplexRendererFns`） |
| `X86LegalizerInfo.cpp` | 合法性规则表：`{G_ADD, G_SUB}`（:207）`legalFor s8/s16/s32` + 64 位 `s64`，向量分支用 `clampMinNumElements`/`widenScalarToNextPow2`/`scalarize` 收尾；`{G_SDIV,G_SREM,G_UDIV,G_UREM}`（:267）对 64 位目标 `s64` legal（32 位目标则 `libcallFor s64`）；`G_ICMP`（:299）、`G_BSWAP`（:306）、`G_CTPOP`（:319） |
| `X86RegisterBankInfo.cpp/.h` | class :44（`X86RegisterBankInfo : X86GenRegisterBankInfo`）；bank 由 `GPRRegBankID` 等取（.cpp:35,:90） |
| `X86PreLegalizerCombiner.cpp` / `X86PostLegalizerCombiner.cpp` | 规则在 `X86Combine.td` 声明、TableGen 生成：pre = `identity_combines,reassocs,const_combines,undef_combines,trivial_combines,simplify_add_to_sub`；post = `redundant_or,constant_fold_fp_ops,identity_combines,copy_prop`（`X86Combine.td:14-23`） |

### 2.2 执行流程调用链

**翻译段**（以 `add` 为例）：`IRTranslatorLegacy::runOnMachineFunction` →
`IRTranslatorImpl::runOnMachineFunction`（:854）→ `finalizeFunction`（:5209）此前：
`CLI->lowerFormalArguments`（:5384）把形式参数按调用约定放进 vreg → 逐基本块逐指令
`translate(Inst)`（:4864）→ `case Instruction::Add: return translateBinaryOp(G_ADD, …)`（:513）
→ `MachineIRBuilder::buildInstr(G_ADD)` 产出 `G_ADD %dst, %src1, %src2`。
每条 IR 指令的 vreg 由 `ValueToVRegInfo` 表统一登记（常量在入口块统一物化为 `G_CONSTANT`，
:4882 的 `translate(const Constant&, Register)`）。任何一条指令翻译失败（含
`TLI->fallBackToDAGISel(Inst)` 判定，:4875）→ `setFailedISel()` → 整函数级回退。

**合法化段**：`legalizeMachineFunction`（`Legalizer.cpp:183`）——逆后序遍历 MBB，按
`isArtifact` 把指令分入两个延迟工作表；主循环弹 `InstList` 尾部（自底向上，顺带 DCE），
`Helper.legalizeInstrStep` 按目标规则表选动作；查不到动作或 `UnableToLegalize` 时返回
`FailedOn`（触发回退）；artifact 列表由 `LegalizationArtifactCombiner::tryCombineInstruction`
合并消除（`G_ZEXT(G_TRUNC x)` 类残迹直接删），合并不掉的退回 `InstList` 再合法化，
循环到两个工作表同时清空。

**bank 指派**：`RegBankSelect` 按块序扫描，用目标 `RegisterBankInfo` 找每个 vreg 应在的
bank，`Fast` 模式只看定义处，`Greedy` 模式带修复代价模型（必要时插 `COPY`）。

**选择段**：`InstructionSelectImpl::runOnMachineFunction`（:151）→ 目标 selector：
x86 的 `select(MI)`（`X86InstructionSelector.cpp:407`）先 `selectImpl(I, *CoverageInfo)`
执行生成匹配表（`GIM_CheckOpcode` → `GIM_CheckType` → `GIM_CheckRegBankForClass` →
`GIR_MutateOpcode`/`GIR_BuildMI` → `GIR_ConstrainSelectedInstOperands`），未命中再走
手写 switch 兜底（:418）。选择期约束寄存器类、立即数形态，产出真正指令。

**一个真实匹配表项**（构建产物 `build/lib/Target/X86/X86GenGlobalISel.inc`，
Rule ID 23656，:2586-2614）——`(add i32 GR32:$src1, GR32:$src2) → ADD32rr`：

```text
/*  2586 */ GIM_Try, /*On fail goto*/ Label 149,
/*  2591 */   GIM_RootCheckRegBankForClass, /*Op*/2, /*RC*/X86::GR32RegClassID,
/*  2602 */   // (add:{ *:[i32] } GR32:$src1, GR32:$src2)  =>  (ADD32rr GR32:$src1, GR32:$src2)
/*  2602 */   GIR_MutateOpcode, /*InsnID*/0, /*RecycleInsnID*/0, /*Opcode*/X86::ADD32rr,
/*  2607 */   GIR_AddImplicitDef, /*InsnID*/0, X86::EFLAGS, RegState::Dead,
/*  2613 */   GIR_RootConstrainSelectedInstOperands,
/*  2614 */   GIR_Done,
```

入口处 `GIM_SwitchOpcode` 按 root MI 的 opcode 跳到对应 label（`G_ADD` 的分支在 :1270）。
这张表整表 84173 行，从 SDAG `.td` pattern 经 `llvm/utils/TableGen/GlobalISelEmitter.cpp`
导入生成——GlobalISel 的选择器规则与 SDAG 的共享同一份 pattern 语料。

**失败安全与兜底**：翻译/合法化/选择任一环节失败 → `setFailedISel()`；若
`-global-isel-abort=0/2`（非 abort 模式），`ResetMachineFunctionPass`（`ResetMachineFunctionPass.cpp`）
检测到 `FailedISel` 属性就把整张 `MachineFunction` 重置为刚创建的状态，
`addCoreISelPasses` 再调 `addInstSelector()` 用 SDAG 从头选择该函数
（`TargetPassConfig.cpp:915-923`）；最后 `FinalizeISel`（`FinalizeISel.cpp`）展开 ISel 产物
中的伪指令（cmov 的分支化实现、原子循环等）、修寄存器预留与帧信息。

### 2.3 算法与数据结构

| 数据结构 | 定义 | 在流程中的角色 |
|---|---|---|
| `LLT`（low-level type） | `llvm/CodeGenTypes/LowLevelType.h` | generic 指令的类型：标量位数或 `vector<N x bits>`；与 IR 类型一多一对应 |
| 虚拟寄存器 + bank | `MachineRegisterInfo`；`RegisterBank`/`RegisterBankInfo` | 翻译期无限 vreg；`RegBankSelect` 后每个 vreg 挂 bank；`InstructionSelect` 再挂寄存器类 |
| generic opcode 集 | `GenericOpcodes.td`（285 个） | 目标无关的中间指令层，配合 `MachineIRBuilder` 构造 |
| `CallLowering` + `ValueAssigner` + `ValueHandler` | `CallLowering.h:177/:334` | 调用约定三件套：Assigner 按 `CC` 表算寄存器/栈槽位置，Handler 生成 `COPY`/隐式 use |
| 合法性规则表 | `LegalizerInfo::getActionDefinitionsBuilder(...)`（链式声明） | 每个 (opcode, typeIdx) 一条规则链；运行时查表得 `LegalizeAction` |
| artifact 工作表 | `Legalizer.cpp:189-190` 的 `InstListTy`/`ArtifactListTy` | 把合法化残迹与普通指令分开处理，避免无限循环 |
| 匹配表 | `GIMatchTableExecutor.h:638` 的执行器 + 生成 `.inc` | `GIM_*` 检查码 / `GIR_*` 变换码的线性表，try-chain 结构（`GIM_Try` 失败跳下一链） |
| `KnownBits` | `GISelValueTracking.h:99` | 选择期判断（如"高位已知为零"决定用 32 位还是 64 位形式） |

### 2.4 管线位置

`addCoreISelPasses`（`llvm/lib/CodeGen/TargetPassConfig.cpp:848-933`）是全部路线的装配点，
GlobalISel 分支的段序（与 target hook 一一对应）：

```text
addIRTranslator                      # IRTranslatorLegacy
addPreLegalizeMachineIR              # x86: PreLegalizerCombiner（非 -O0）；AArch64: O0PreLegalizerCombiner 或 PreLegalizerCombiner+Localizer
addLegalizeMachineIR                 # LegalizerLegacy
addPreRegBankSelect                  # x86: PostLegalizerCombiner（非 -O0）；AArch64: PostLegalizerCombiner(+LoadStoreOpt)+PostLegalizerLowering
addRegBankSelect                     # RegBankSelectLegacy
addPreGlobalInstructionSelect
addGlobalInstructionSelect           # InstructionSelectLegacy（x86 之后在 abort 模式补 X86GlobalBaseReg）
ResetMachineFunction                 # FailedISel 时重置（仅 GISel 分支）
addInstSelector                      # SDAG（仅当 !GISel 或 abort 关闭时作为兜底）
FinalizeISel                         # 展开伪指令
```

目标侧只重写 hook：`X86PassConfig` 的五个 override 在 `X86TargetMachine.cpp:450-494`；
`AArch64PassConfig` 在 `AArch64TargetMachine.cpp:617-650`（含 `Localizer`、`LoadStoreOpt` 的
条件插入与 `isGlobalISelOptNone` 判定）。整个 ISel 前后由
[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md) 描述的
代码生成管线包裹（`addISelPasses` → ISel → 调度/RA/PEI/MC）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

bcc 目前**没有任何树内指令选择**：`src/codegen/` 把 AST 降低为 `ir::Module`，
`IRPrinter` 打成 LLVM 语法的 `.ll` 文本，指令选择全部委托外部 `llc`（默认 SDAG 路线；
测试里可显式 `llc -O0`）。这意味着：

- 选择的**质量**是 LLVM 的（`lea` 形状、`test` vs `cmp`、`setcc`+`movzx`、魔数除法全部现成）；
  选择的**能力**被文本往返限制在 bcc IR 能表达的构造内。
- `src/as/` 已经有 `Encoder::Encode(mnemonic, ops, loc)`（`include/bcc/as/encoder.hh:28`）
  单入口编码器（覆盖 ALU/shift/lea/movabs/push/pop/call/jcc/setcc/ret 等），但它吃的是
  解析出的文本操作数，与编译器内部无共享表示。
- bcc IR（`include/bcc/ir/instruction.hh:16-65`，39 个 opcode：访存 4、整型二元 10、
  浮点二元 4、比较 2、cast 11、控制 7、call 1）没有向量、没有 intrinsic、显式
  `load`/`store`、SSA 临时无限——**形态上就是一份"手写的 generic MIR"**。
  补上 `G_*` 式的命名与 `load`/`store` 的目标友好形态后，与 GlobalISel 翻译段的差距
  只剩机械劳动。

### 3.2 取舍：采纳 GlobalISel 的形态，不走它的实现

| 决策 | 内容 | 依据 |
|---|---|---|
| **采纳：分段纪律** | 翻译（generic opcode）→ 合法化 → 地址成形 → 选择，每段一个 pass、输入输出都是可打印的 `MachineFunction`（`include/bcc/mi/`，规划） | LLVM 在此的第一课：把"一个大函数"拆成可单测、可 golden 的段；FastISel 的一体式直选做不到 |
| **采纳：通用 opcode 层** | bcc IR opcode → `GOp` 枚举的 1:1 映射（§4.1），显式 `G_CONSTANT`/`G_IMPLICIT_DEF` 物化 | `IRTranslator` 的 `HANDLE_INST` 分发同样机械（~300 行）；通用层让后三段目标无关 |
| **采纳：TableGen 的概念而非实现** | 指令定义（`MCIDesc`）与选择 pattern 引用同一张 C++ 表；**不引入 DSL** | 一个目标、~100 条指令、~50 个 pattern 的规模；TableGen + `GlobalISelEmitter` 是 ~10 万行生成器基础设施（见 [tablegen-target-description.md](tablegen-target-description.md)） |
| **采纳：C++ 兜底 switch 的先例** | x86 selector 在生成表之外保留手写 switch（`:418-460`）——bcc 直接把这个先例推广成"全部规则手写 C++ 表" | 证明生成表不是选择器成立的必要条件，匹配表只是规则的紧凑编码 |
| **采纳：失败安全的思想（弱化版）** | 每段结束跑 MachineVerifier-lite；段内查不到规则的构造直接报错而非回退 | bcc 没有 SDAG 兜底路线；宁可编译失败也不静默劣化 |
| **不采纳：DAG 匹配** | 无 DAG、无 token factor，按顺序线性选择 | 块内排序自由度会被调度器重新derive；顺序化选择器的损失由 IR 优化器前置 canonicalize 补偿（见 [bcc-staged-selector.md](bcc-staged-selector.md) §3.3） |
| **不采纳：RegBankSelect 段** | x86-64 只有 GPR/SSE 两类，由选择期的寄存器类约束（`ConstrainOperandRC`）直接决定 | LLVM 需要 bank 段是因为目标×bank×类型矩阵大；bcc 单目标可把决策并入 Select |
| **不采纳：Combiner 体系** | pre/post-legalizer combiner、`Localizer`、`LoadStoreOpt` 不进第一版；合法化残迹（窄化重展宽）在 Legalize 段内即时消除 | bcc 的 IR 已被前端规整（无重关联形状泛滥）；窥孔类清理归 M6 机器 pass（见 [../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)） |
| **不采纳：FastISel** | 不做第二条快速路径 | FastISel 的存在意义是"SDAG 太慢"；bcc 的分段选择器本身就是线性扫描量级，且维护两套选择器违背分段的初衷 |
| **不采纳：`Libcall` 动作** | 除法/取余不做运行库回退（x86-64 原生有 `idiv`） | LLVM 的 `Libcall` 服务于软浮点/无除法目标；bcc 标量 C 不需要 |

一句话：**bcc 采纳的是 GlobalISel 的"形状"——通用层 + 显式合法化 + 分段可测；填进去的是
C++ 表而非 TableGen，是单目标的具体规则而非可移植框架。**

### 3.3 流程与难点

bcc 侧映射（详细设计在 [bcc-staged-selector.md](bcc-staged-selector.md)）：

```text
bcc::ir::Function ──GenericLower──► MachineFunction（GOp + vreg + 类型）
                       │
                       ├─Legalize────► i1/i8/i16 算术提升到 i32 + 显式 zext/trunc 残迹即时消除
                       ├─AddressForm──► gep/load/store 消解为 MemOperand{base,index,scale,disp,is_rip}
                       └─Select──────► 模式表逐条匹配 → x86-64 MachineInstr（MCIDesc + MIOperand）
```

难点（对 GlobalISel 经验的针对性回答）：

| # | 难点 | 应对 |
|---|---|---|
| D1 | 顺序化选择器失去块内重排自由（SDAG 的核心收益） | IR 优化器在前端已 canonicalize；地址成形段吃掉最大单项收益（`lea`）；质量差距始终用 `llc -O0` 差分量化（见 §7） |
| D2 | 无 TableGen 时 pattern 与指令定义可能漂移 | `Pat` 只引用 `MCIDesc` 的名字与操作数索引（编译期校验），指令表与 pattern 同头文件放（`include/bcc/mi/`）；维护成本讨论见 [tablegen-target-description.md](tablegen-target-description.md) |
| D3 | 聚合 ABI/varargs 一旦原生就是"全有全无" | 调用约定独立成分类器模块，SysV 规约见 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)；按"标量 → 聚合 → varargs"顺序逐构造切换 |
| D4 | 合法化残迹的自我组合爆炸（LLVM 里 artifact 合并器是防无限循环的精密机制） | bcc 的规则集只有 ~10 条（提升到 32 + 固定截断），残迹在规则内即时配对消除，不需要通用 artifact 工作表 |
| D5 | 常量在入口块集中物化会拉长活期（LLVM 靠 `Localizer` 补救） | bcc 的 `GenericLower` 直接在使用点物化常量（不做全局化），从根上省掉 `Localizer` 的职能 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

> 本节给出 GlobalISel 形态在 bcc 侧的**骨架**：通用 opcode 枚举与构建器接口。
> 逐阶段的完整实现（Legalize 规则结构、`MemOperand`、`Pat` 匹配/构建、选择器主循环）
> 是 [bcc-staged-selector.md](bcc-staged-selector.md) §4 的主题，此处不重复。
> 所有类型均为**规划**，目标路径 `include/bcc/mi/`，尚未创建。

### 4.1 通用 opcode 集（规划）

```cpp
// include/bcc/mi/generic_opcodes.hh（规划）
#pragma once
#include <cstdint>

namespace bcc::mi {

/// Generic (target-independent) MIR opcodes, one per bcc IR opcode plus
/// materialization helpers. Mirrors llvm::TargetOpcode's generic section
/// (llvm/include/llvm/Target/GenericOpcodes.td) but restricted to what
/// bcc::ir::Opcode can produce (include/bcc/ir/instruction.hh:16-65).
enum class GOp : uint8_t {
  // ---- memory -------------------------------------------------------
  G_ALLOCA,       // < bcc kAlloca   → frame slot, becomes G_FRAME_INDEX-like
  G_LOAD,         // < bcc kLoad     (value, addr; carries size/align)
  G_STORE,        // < bcc kStore    (value, addr)
  G_GEP,          // < bcc kGEP      (base, byte offset) — generic ptr arithmetic
  // ---- integer / bitwise binary --------------------------------------
  G_ADD, G_SUB, G_MUL,                    // < kAdd kSub kMul      (LLVM G_ADD :308)
  G_SDIV, G_UDIV, G_SREM, G_UREM,         // < kSDiv..kURem        (LLVM G_SDIV…)
  G_SHL, G_LSHR, G_ASHR,                  // < kShl kLShr kAShr    (LLVM G_SHL…)
  G_AND, G_OR, G_XOR,                     // < kAnd kOr kXor
  // ---- floating-point binary ------------------------------------------
  G_FADD, G_FSUB, G_FMUL, G_FDIV,         // < kFAdd..kFDiv        (LLVM G_FADD…)
  // ---- compare ---------------------------------------------------------
  G_ICMP,         // < kICmp   (pred, a, b) → i1
  G_FCMP,         // < kFCmp   (pred, a, b) → i1
  // ---- casts (dst type differs from src type) --------------------------
  G_TRUNC, G_ZEXT, G_SEXT,                // < kTrunc kZExt kSExt  (LLVM G_TRUNC :83…)
  G_FPTRUNC, G_FPEXT,                     // < kFPTrunc kFPExt
  G_FPTOSI, G_FPTOUI, G_SITOFP, G_UITOFP, // < kFPToSI..kUIToFP
  G_PTRTOINT, G_INTTOPTR,                 // < kPtrToInt kIntToPtr
  // ---- control ----------------------------------------------------------
  G_BR,           // < kBr       unconditional
  G_BRCOND,       // < kCondBr   (i1 cond, target)   (LLVM G_BRCOND :1681)
  G_SWITCH,       // < kSwitch   lowered to chain of G_BRCOND in this pass
  G_RET,          // < kRet
  G_UNREACHABLE,  // < kUnreachable
  G_PHI,          // < kPhi                          (LLVM G_PHI :118)
  // ---- call -------------------------------------------------------------
  G_CALL,         // < kCall; arguments are lowered to G_COPY chains by the
                  //   SysV classifier (see calling-conventions-sysv.md) —
                  //   LLVM instead builds the *target* CALL during IR
                  //   translation (X86CallLowering.cpp:322); bcc defers the
                  //   target-shape decision to Select.
  // ---- materialization helpers (no IR counterpart) ---------------------
  G_CONSTANT,     // integer/pointer constant        (LLVM G_CONSTANT)
  G_FCONSTANT,    // FP constant                     (LLVM G_FCONSTANT)
  G_IMPLICIT_DEF, // undefined value                 (LLVM G_IMPLICIT_DEF :111)
};

/// The MIR-level predicate for integer compares (same encoding as
/// bcc::ir's icmp predicates).
enum class IPred : uint8_t { kEq, kNe, kSlt, kSle, kSgt, kSge, kUlt, kUle, kUgt, kUge };

}  // namespace bcc::mi
```

与 LLVM 的三个刻意差异：`G_GEP` 直接以字节偏移为操作数（LLVM 的 `G_PTR_ADD` 同义，
`GenericOpcodes.td:534`）；`G_CALL` 保留为 generic 形态进 Select（LLVM 的 x86 在翻译段
就构建 `CALL64r`，因为它的调用 lowering 与翻译器耦合；bcc 把调用形状留给模式表）；
不引入 `G_MERGE_VALUES`/`G_UNMERGE_VALUES`（bcc 无向量，聚合体走 `G_LOAD`/`G_STORE` 组合）。

### 4.2 构建器与阶段 pass 骨架（规划）

```cpp
// include/bcc/mi/mir_builder.hh（规划）
namespace bcc::mi {
class MachineFunction;
class MIBuilder {
 public:
  explicit MIBuilder(MachineFunction& mf) : mf_(mf) {}
  // 每个构建器返回新 MI 的句柄；插入点由 SetInsertPoint 显式管理
  // ——这是 MachineIRBuilder（MachineIRBuilder.h:916/:952/:1040/:1082）的极简版。
  class InsertionGuard;           // RAII：进入新块时保存/恢复插入点
  void SetInsertPoint(class MachineBasicBlock& mbb);
  GOp Emit(GOp op, std::initializer_list<class MIOperand> ops,
           const class LLT& ty);  // 通用出口
  class MachineInstr* LastInstr();
 private:
  MachineFunction& mf_;
};
}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/isel_passes.hh（规划）——四个阶段各自是一个 pass，
// 与 LLVM "一段一个 pass" 的装配一一对应（TargetPassConfig.cpp:890-911）。
namespace bcc::mi {
class GenericLowerPass  { public: bool Run(class MachineFunction& mf); };  // IR→generic MIR
class LegalizePass      { public: bool Run(class MachineFunction& mf); };  // 类型规则
class AddressFormPass   { public: bool Run(class MachineFunction& mf); };  // MemOperand 成形
class SelectPass        { public: bool Run(class MachineFunction& mf); };  // 模式表
// bcc 没有 RegBankSelect 对应段：bank 决策并入 SelectPass 的寄存器类约束
// （LLVM 中由 GIR_ConstrainSelectedInstOperands 承担）。
}  // namespace bcc::mi
```

### 4.3 与 LLVM 类的对应表

| LLVM | bcc 规划 | 关系 |
|---|---|---|
| `IRTranslatorImpl::translate`（`IRTranslator.cpp:4864`，`HANDLE_INST` 分发） | `GenericLowerPass::Run` 的 opcode switch | 同构：1 IR opcode → 1 `GOp`，机械 |
| `MachineIRBuilder`（`MachineIRBuilder.h`） | `MIBuilder` | 极简版：无 CSE、无 observer、无 debugloc |
| `LegalizerHelper` + `LegalizerInfo` 规则链 | `LegalizePass` 内的规则数组（结构见 bcc-staged-selector.md §4.2） | LLVM 规则链表达力强（向量/clamp），bcc 只需 widen+固定截断 |
| `LegalizationArtifactCombiner` | Legalize 规则内即时配对消除 | 无独立工作表（§3.3 D4） |
| `RegBankSelect` | 无（并入 `SelectPass`） | 单目标不需要 bank 矩阵（§3.2） |
| `InstructionSelect` + `GIMatchTableExecutor` | `SelectPass` + 手写 `Pat` 表 | 表解释器→直接 C++ 循环（bcc-staged-selector.md §4.4） |
| `X86CallLowering`（`lowerCall` :322，assigner/handler 分离） | SysV 分类器 + call 模式行 | 三件套结构保留：分类（Assigner）/发射（Handler）分离，细节见 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md) |
| `ResetMachineFunction` + SDAG 兜底 | 无兜底：报错 | 失败安全思想弱化（§3.2） |

---

## 5. 文件变更清单（File Changes）

本篇是形态论证与 LLVM 对照；实现文件按阶段归属：

| 路径 | 变更 | 内容 | 归属 |
|---|---|---|---|
| `include/bcc/mi/machine_function.hh`、`machine_instr.hh`、`operand.hh`、`mci_desc.hh` | 新增 | `MachineFunction`/`MBB`/`MI`/`MIOperand`/`MCIDesc` | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md) |
| `include/bcc/mi/generic_opcodes.hh` | 新增 | §4.1 的 `GOp` 枚举 | 本篇（形态），实现随 [bcc-staged-selector.md](bcc-staged-selector.md) |
| `include/bcc/mi/mir_builder.hh`、`src/mi/mir_builder.cc` | 新增 | §4.2 的 `MIBuilder` | 同上 |
| `include/bcc/mi/isel_passes.hh`、`src/mi/generic_lower.cc`、`src/mi/legalize.cc`、`src/mi/address_form.cc`、`src/mi/select.cc` | 新增 | 四阶段 pass | [bcc-staged-selector.md](bcc-staged-selector.md) §5 |
| `include/bcc/mi/x86_patterns.hh`、`src/mi/x86_patterns.cc` | 新增 | 种子 pattern 表 | [bcc-staged-selector.md](bcc-staged-selector.md) §4/§5 |
| `src/mi/x86_call_lower.cc` | 新增 | SysV 分类器 + call lowering | [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md) |
| `src/CMakeLists.txt` | 修改 | `bcc_mi` 目标 | 随首个实现里程碑 |

**不修改**：`src/codegen/*`（AST→IR 降低不变）、`src/ir/*`、`src/as/*`（`Encoder` 原样复用，
经 `Encoder::EncodeMI` 桥接，见 [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的选项

| 选项 | 定义 | 语义 |
|---|---|---|
| `-global-isel[=0/1]` | `llvm/lib/CodeGen/CodeGenOptions.td`（`OptionalBoolField<"global-isel">`） | 强制开启/关闭 GlobalISel；关闭时 `-O0` 回到 FastISel、`-O1+` 回到 SDAG |
| `-global-isel-abort=0/1/2` | 同文件（`EnumField<"global-isel-abort">`） | 0=失败重置后走 SDAG（`GlobalISelAbortMode::Disable`）；1=失败即 fatal（默认，`TargetOptions.h:149`）；2=不回退但报诊断（`DisableWithDiag`） |
| `-fast-isel[=0]` | 同文件（`OptionalBoolField<"fast-isel">`） | 任意级别强制 FastISel；`=0` 在 `-O0` 关闭（注释原文："used unless GlobalISel is enabled"，`CodeGenOptions.td:711-712`） |
| `-stop-after=<pass>` | `CodeGenOptions.td:753` | 段间 MIR 观察的主力；GISel 测试惯用名：`ir-translator`、`legalizer`、`instruction-select`、`localizer`（`llvm/test/CodeGen/{X86,AArch64}/GlobalISel/*.ll` 的 RUN 行实测） |
| `-verify-machineinstrs` | `CodeGenOptions.td:762` | 全程 MI 验证 |

```sh
# 观察 x86 GISel 的各段输出（x86 默认不走 GISel，需显式开启）
llc -mtriple=x86_64-linux-gnu -global-isel -global-isel-abort=0 \
    -stop-after=ir-translator   -o - t.ll   # generic MIR
llc … -stop-after=legalizer    -o - t.ll   # 合法化后
llc … -stop-after=instruction-select -o - t.ll   # x86 指令

# 对照组：x86 默认形态（-O0 = FastISel + SDAG 兜底；-O2 = SDAG）
llc -O0 -o - t.ll
clang -O0 -S t.c   # 同上；FastISel 由 addCoreISelPasses 自动选中
```

### 6.2 bcc 中的选项设计（规划）

bcc 不需要"路线选择"开关（只有一条原生路线），需要的只是**段观察与降级**：

| 目的 | 命令（规划） | LLVM 对照 |
|---|---|---|
| 走原生选择 | `bcc-cc1 -emit-obj -mbackend=native t.c` | `-global-isel` |
| 段间观察 | `bcc-cc1 -emit-obj -mbackend=native -mir-stage=generic-lower\|legalize\|address-form\|select t.c` | `-stop-after=ir-translator` 等 |
| 回退旧路径 | `bcc-cc1 -emit-obj -mbackend=llc t.c`（默认，直至 M3 验收翻转） | `-global-isel-abort=0` 的"失败回退"思想，但由人显式控制 |
| MI 验证 | `-verify-mir`（调试构建默认开） | `-verify-machineinstrs` |

`-mbackend` 的切换语义在 [../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md) §6 统一约定。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 LLVM 的做法（作为基准）

| 手段 | 位置 | 形态 |
|---|---|---|
| 每段 MIR golden 测试 | `llvm/test/CodeGen/AArch64/GlobalISel/`（840 个文件）、`llvm/test/CodeGen/X86/GlobalISel/`（225 个） | `RUN: llc -global-isel -stop-after=<pass>` + `FileCheck` 断言 generic MIR 文本 |
| 逐构造单测 | 同目录（如 `arm64-irtranslator-gep.ll`、`x86_64-irtranslator-struct-return.ll`） | 一条 IR 构造 → 一份 MIR 期望 |
| 目标级失败回退 | `-global-isel-abort=0` + SDAG 对照 | abort 模式下任何 unsupported 直接 fatal，便于发现缺口 |
| MI 验证 | `MachineVerifier`（每段可开） | 结构不变量（寄存器类、bank、类型） |

### 7.2 bcc 的对应方案（规划，详细用例在 [bcc-staged-selector.md](bcc-staged-selector.md) §7）

1. **MIR 文本化**：`MachineFunction` 打印器是第一交付物——没有稳定文本就没有 golden 测试。
   LLVM 每段 `-stop-after` 能工作完全依赖 MIR 可打印。
2. **每阶段 golden fixtures**：`GenericLower`/`Legalize`/`AddressForm`/`Select` 各自的
   精确匹配 fixture，输入取自 bcc `-emit-ir` 的真实形态（`alloca`/`load`/`store`/`icmp`+`br`）。
3. **`llc -O0` 差分执行**：同一语料，bcc 原生 `.o` 与 `llc -O0` 产物分别链接运行，行为必须
   一致；指令条数差 2× 门禁（经 `as/` 的 section 尺寸度量）。不比字节——选择差异是合法的，
   与 LLVM 对两条路线的处理一致。
4. **每 pattern 一个 C 用例**：模式表每一行至少一条 C 源码触达（继承既有回归语料风格）。
5. **失败即失败**：bcc 无 SDAG 兜底，规则缺口在单元测试中显式暴露（对齐 LLVM 的 abort 模式语义）。

---

## 8. 可观测性设计（Observability）

**LLVM 侧事实**：

| 机制 | 内容 |
|---|---|
| `-debug-only=irtranslator/legalizer/regbankselect/x86-instruction-selector`（各文件 `DEBUG_TYPE`） | 逐指令 dump 处理过程（如 `Legalizer.cpp` 每轮迭代打印 "=== New Iteration ==="） |
| `FailedISel` 函数属性 | `MF.getProperties().setFailedISel()`（`IRTranslator.cpp:887`）——回退决策的可查询状态 |
| remark | 翻译失败的 `OptimizationRemarkMissed`（如 `gisel-ir-translator-memsize`）经 `ORE.emit` 输出（`IRTranslator.cpp:889-894`） |
| 统计量 | 各 pass `STATISTIC`（如 `ResetMachineFunctionPass` 的重置计数） |
| 段间打印 | `-print-before/-print-after` + `-stop-after`（MIR 文本） |

**bcc 规划**（与 [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)
的观测约定一致）：

| 机制 | 内容 |
|---|---|
| `-mir-stage=<name>` | 任一阶段后的 `MachineFunction` 文本（对应 `-stop-after`） |
| 统计量 | `generic-lower-NumInstrs`、`legalize-NumPromoted`（i1/i8/i16→i32 次数）、`legalize-NumArtifactsEliminated`、`address-form-NumMemOperands`、`select-NumPatternHits`（按 pattern id 分桶） |
| 失败报告 | 查不到规则/匹配失败时：函数名 + IR 位置 + 未覆盖的 `GOp` + 类型——等价于 `FailedISel` 信息的显式化（bcc 无回退，必须直接报） |
| MIR verifier-lite | 每段后校验操作数类型/寄存器类一致性（对齐 `MachineVerifier`） |

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

本篇的"实施"指**形态冻结与前置研究**；四阶段实现的任务拆分表在
[bcc-staged-selector.md](bcc-staged-selector.md) §9，此处只列本文档自己的交付：

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| T1 通用 opcode 集冻结 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md) 定稿 | `generic_opcodes.hh`（§4.1）评审稿 | 枚举与 `include/bcc/ir/instruction.hh:16-65` 的 39 个 opcode 一一覆盖；无向量/intrinsic 残留 |
| T2 LLVM 对照表维护 | 本文 §2 | 本文 §4.3 对应表随实现更新 | 每个阶段 pass 都有 LLVM 对应物与差异注记 |
| T3 X86 GISel 语料调研 | 本文 §2.2 | 从 `llvm/test/CodeGen/X86/GlobalISel/` 抽取 int 标量用例转为 bcc 差分语料候选 | ≥30 条可复用 |
| T4 FastISel 结论落档 | 本文 §1.3 | "不采纳"决定记录于本文 §3.2 | 后续里程碑不再重开该议题（除非引入 -O0 专用快速路径的需求实证） |
| T5 段间文本格式冻结 | T1 | MIR 打印格式样例（随 [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)） | 打印输出可被 golden 测试精确匹配且 diff 友好 |

**验收标准**：

1. 本文引用的全部 LLVM 文件/行号经 `llvm-project`（24.0.0git）逐条核实（核实清单见本篇写作记录）。
2. T1 的 `GOp` 枚举在 `bcc-staged-selector.md` §4 的实现稿中被原样引用，无漂移。
3. §3.2 的每条"采纳/不采纳"在后续评审中要么维持要么有书面推翻理由。

---

## 附：核实过的关键引用索引

| 引用 | 位置 |
|---|---|
| `addCoreISelPasses` 全函数 | `llvm/lib/CodeGen/TargetPassConfig.cpp:848-933` |
| `GlobalISelAbortMode` 枚举与默认 | `llvm/include/llvm/Target/TargetOptions.h:68-72`，默认 `Enable`（:149） |
| `-global-isel`/`-global-isel-abort`/`-fast-isel` 选项 | `llvm/lib/CodeGen/CodeGenOptions.td`（:711-729 区域） |
| `-stop-after`/`-verify-machineinstrs` | `CodeGenOptions.td:747-762` |
| generic opcode 定义 | `llvm/include/llvm/Target/GenericOpcodes.td`（`Target.td:1718` include；`G_ADD` :308 等） |
| `LegalizeAction` 枚举 | `llvm/include/llvm/CodeGen/GlobalISel/LegalizerInfo.h:44-90` |
| artifact 合并器 | `llvm/include/llvm/CodeGen/GlobalISel/LegalizationArtifactCombiner.h:35` |
| `RegBankSelectMode` | `llvm/include/llvm/CodeGen/GlobalISel/RegBankSelect.h:79/:83` |
| `GIMatchTableExecutor` | `llvm/include/llvm/CodeGen/GlobalISel/GIMatchTableExecutor.h:638/:733` |
| `CallLowering` 三件套 | `llvm/include/llvm/CodeGen/GlobalISel/CallLowering.h:177/:232/:238/:334` |
| `X86PassConfig` GISel 接线 | `llvm/lib/Target/X86/X86TargetMachine.cpp:450-494` |
| `AArch64PassConfig` GISel 接线 + `isGlobalISelOptNone` | `llvm/lib/Target/AArch64/AArch64TargetMachine.cpp:120-128`、`:617-650` |
| X86 selector 的 C++ 兜底 switch | `llvm/lib/Target/X86/GISel/X86InstructionSelector.cpp:407-460` |
| `ADD32rr` 匹配表项（Rule 23656） | 构建产物 `X86GenGlobalISel.inc:2586-2614` |
| X86 call lowering（含 varargs `AL`） | `llvm/lib/Target/X86/GISel/X86CallLowering.cpp:322-470` |
| X86 合法性规则（`G_ADD/G_SUB` :207、`G_SDIV` 族 :267） | `llvm/lib/Target/X86/GISel/X86LegalizerInfo.cpp` |
| X86 combiner 规则集 | `llvm/lib/Target/X86/X86Combine.td:14-23` |
| FastISel 设计契约（文件头注释） | `llvm/lib/CodeGen/SelectionDAG/FastISel.cpp:17-21` |
| `X86FastISel::fastSelectInstruction` | `llvm/lib/Target/X86/X86FastISel.cpp:3817-3860` |
| GISel 测试规模 | `llvm/test/CodeGen/AArch64/GlobalISel/` 840 文件、`llvm/test/CodeGen/X86/GlobalISel/` 225 文件 |

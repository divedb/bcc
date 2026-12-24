# 栈帧布局与序言/尾声（Prologue, Epilogue and Stack Frame）

> 本文档是后端 Phase **B4（栈帧、序言/尾声与调用约定）** 的第一篇主题文档：寄存器分配
> 结束之后，MachineFunction 里所有内存引用仍然挂着抽象的 frame index（`MO_FrameIndex`），
> 栈帧还不存在——谁被保存、每个栈对象在哪个偏移、`rsp` 在函数入口处怎么移动，都由
> **序言/尾声插入器（PEI）** 与目标的 **frame lowering** 钩子共同决定。本文分析 LLVM 的
> PEI 管线与 X86 实例，然后给出 bcc 的 **PEI-lite** 设计（恒定 `rbp` 帧指针、16 字节
> 全帧对齐、无动态栈对象），并落到完整的数据结构、文件变更、测试与验收标准。贯穿示例：
> `caller(s)` 中一次调用的栈帧如何从抽象 frame index 变成 `[rbp - 24]` 式的最终形态。
>
> **基线声明**：LLVM 结论基于 `/home/gc/llvm-project`（24.0.0git，本地构建
> `build/bin/clang-24`），所有路径与行号均已逐条打开核实；bcc 结论基于 `main` 分支
> （`5962468` 之后）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（Phase B4 之一，共 2 篇） |
> | LLVM 参照 | `llvm/lib/CodeGen/PrologEpilogInserter.cpp`、`llvm/include/llvm/CodeGen/PEI.h`、`llvm/include/llvm/CodeGen/MachineFrameInfo.h`、`llvm/include/llvm/CodeGen/TargetFrameLowering.h`、`llvm/lib/CodeGen/TargetFrameLoweringImpl.cpp`、`llvm/lib/Target/X86/X86FrameLowering.cpp`、`llvm/lib/Target/X86/X86RegisterInfo.cpp`（`eliminateFrameIndex`）、`llvm/lib/CodeGen/RegisterScavenging.cpp`、`llvm/lib/CodeGen/ShrinkWrap.cpp`、`llvm/lib/CodeGen/StackProtector.cpp`、`llvm/lib/CodeGen/StackColoring.cpp`、`llvm/lib/CodeGen/StackSlotColoring.cpp`、`llvm/lib/CodeGen/TargetPassConfig.cpp` |
> | 依赖 | `../machine-ir/machine-ir-data-model.md`（`MachineFunction`/`MachineFrameInfo` 数据模型）、`../register-allocation/bcc-regalloc-design.md`（溢出槽与 used-CSR 集合来自 RA） |
> | 被依赖 | `calling-conventions-sysv.md`（出栈参数区由帧布局预留）、`../mc-layer/asm-printer-and-mcinst.md`（消费最终偏移的 MI）、B5（`FrameDestroy` 标志是 machine peephole 的输入） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

寄存器分配器把每个 vreg 落到物理寄存器或溢出槽上，但它留下三件"栈上的事"没有做：

1. **栈对象还没有地址**。RA 为溢出槽创建的栈对象、ISel 为 IR `alloca` 创建的栈对象、
   传参时留在调用者帧上的入参对象，此刻都只是一个整数编号（frame index）。指令里的
   `MO_FrameIndex` 操作数是**抽象的**——它只说"第 3 号栈对象"，不说它在 `[rbp - 24]`
   还是 `[rsp + 8]`。
2. **callee-saved 寄存器还没有保存**。RA 只保证"用到的 CSR 会被标注"，真正在函数
   入口 `push rbx`、在出口 `pop rbx` 的代码还不存在——因为只有 RA 结束后才知道本函数
   到底改写了哪些 CSR。
3. **prologue/epilogue 还没有发射**。`push rbp; mov rbp, rsp; sub rsp, N` 这段代码
   依赖 1 和 2 的结果（帧大小 N、保存序列长度），只能在最后生成。

LLVM 把这三件事全部收进一个 pass：**Prologue/Epilogue Insertion（PEI）**。它必须
在 RA 之后运行——旧英文文档 `machine_codegen.md` §1.3 与
`register_allocator.md` §1.5 中的类名 `PrologEpilogueInserter`/`PEI` 已经过时，24.x
中该 pass 的实现在 `llvm/lib/CodeGen/PrologEpilogInserter.cpp`，legacy 类叫
`PEILegacy`，新 PM 类叫 `PrologEpilogInserterPass`/`PEIImpl`，pass ID 是
`PrologEpilogCodeInserterID`。文件头注释（本文件第 11–17 行，已核实原文）：

```text
// This pass is responsible for finalizing the functions frame layout, saving
// callee saved registers, and for emitting prolog & epilog code for the
// function.
//
// This pass must be run after register allocation.  After this pass is
// executed, it is illegal to construct MO_FrameIndex operands.
```

"run after register allocation" 与 "illegal to construct MO_FrameIndex operands"
两句话就是 B4 的存在理由：**PEI 是抽象栈对象世界与真实栈地址世界的唯一边界**，
边界之后帧索引不再合法。bcc 的 PEI-lite 采用同一条边界纪律（§3.2）。

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 文件 | 内容（行号已核实） |
|---|---|
| `llvm/lib/CodeGen/PrologEpilogInserter.cpp` | PEI 主体：`PEIImpl`（:79）、legacy pass `PEILegacy`（:126，`INITIALIZE_PASS(PEILegacy, "prolog-epilog", "Prologue/Epilogue Insertion", …)` 在 :145）、`char &llvm::PrologEpilogCodeInserterID = PEILegacy::ID`（:143） |
| `llvm/include/llvm/CodeGen/PEI.h` | 新 PM 入口：`class PrologEpilogInserterPass : public RequiredPassInfoMixin<PrologEpilogInserterPass>`（:17–24），`run(MachineFunction&, MachineFunctionAnalysisManager&)` |
| `llvm/include/llvm/CodeGen/MachineFrameInfo.h` | `class MachineFrameInfo`（:112）：抽象栈帧的对象表 |
| `llvm/include/llvm/CodeGen/TargetFrameLowering.h` | 目标帧钩子接口：`emitPrologue`（:219）、`emitEpilogue`（:221）、`hasReservedCallFrame`（:323）、`hasFPImpl`（:528，纯虚）等 |
| `llvm/lib/CodeGen/TargetFrameLoweringImpl.cpp` | 目标无关实现：文件头 "Implements the layout of a stack frame on the target machine."；`getCalleeSaves`（:81）、`determineCalleeSaves`（:146）、`spillCalleeSavedRegister`/`restoreCalleeSavedRegister`（:209/:227） |
| `llvm/lib/Target/X86/X86FrameLowering.cpp` | X86 实例：文件头 "This file contains the X86 implementation of TargetFrameLowering class."；`emitPrologue`（:1722）、`emitEpilogue`（:2630）、`getFrameIndexReference`（:2955）、`emitStackProbe`（:727）、`hasFPImpl`（:124）、`hasReservedCallFrame`（构造函数之后紧邻） |
| `llvm/lib/Target/X86/X86RegisterInfo.cpp` | **`eliminateFrameIndex` 的 X86 实现在这里**（:878 与 :918 两个重载），不在 `X86FrameLowering.cpp` |
| `llvm/lib/CodeGen/RegisterScavenging.cpp` | `RegScavenger`：帧索引消除时的备用寄存器寻找 |
| `llvm/lib/CodeGen/ShrinkWrap.cpp` | `ShrinkWrapImpl`（:108）/`ShrinkWrapLegacy`（:253）：把保存/恢复点移进支配/后支配的安全位置 |
| `llvm/lib/CodeGen/StackProtector.cpp` | IR 层 stack protector 分析，产出 `SSPLayoutInfo` 流入 ISel/MFI |
| `llvm/lib/CodeGen/StackColoring.cpp` / `StackSlotColoring.cpp` | 两个不同的"栈着色"：前者合并 alloca/局部栈对象，后者合并 RA 溢出槽 |

### 2.2 执行流程调用链

`PEIImpl::run`（`PrologEpilogInserter.cpp:211`）的完整顺序（行号为该方法体内的调用点，
均已核实）：

```text
PEIImpl::run (PrologEpilogInserter.cpp:211)
 ├─ RS = TRI->requiresRegisterScavenging(MF) ? new RegScavenger : nullptr   (:217)
 ├─ TFI->spillFPBP(MF)                     帧指针/基址寄存器被改写时先溢出  (:223)
 ├─ calculateCallFrameInfo(MF)             计算 MaxCallFrameSize，消除
 │                                         ADJCALLSTACKDOWN/UP 伪指令        (:227)
 ├─ calculateSaveRestoreBlocks(MF)         保存块=入口块，恢复块=返回块
 │                                         （EH funclet 时更多）             (:231)
 ├─ spillCalleeSavedRegs(MF)               见下；内部再调 determineCalleeSaves
 ├─ TFI->processFunctionBeforeFrameFinalized(MF, RS)
 ├─ calculateFrameObjectOffsets(MF)        帧布局定案                        (:247)
 ├─ insertPrologEpilogCode(MF)             （naked 函数跳过）                (:255)
 │    └─ 对每个 SaveBlock 调 TFI->emitPrologue，对每个 RestoreBlock 调
 │       TFI->emitEpilogue，再 TFI->inlineStackProbe                       (:1175–1194)
 ├─ TFI->processFunctionBeforeFrameIndicesReplaced(MF, RS)
 ├─ if (TFI->needsFrameIndexResolution(MF))
 │    ├─ TRI->eliminateFrameIndicesBackwards() ? replaceFrameIndicesBackward(MF)
 │    │                                        : replaceFrameIndices(MF)   (:274–276)
 │    └─ scavengeFrameVirtualRegs(MF, *RS)  消除 FI 期间引入的 vreg
 ├─ insertZeroCallUsedRegs(MF)             `-fzero-call-used-regs`
 └─ 栈大小超过 `-stack-size-section`/警告阈值时发诊断（读 MFI.getStackSize()）
```

四个关键子过程的实现位置：

- **`calculateFrameObjectOffsets`**：声明在 :103，定义在 :864。从
  `TFI.getOffsetOfLocalArea()`（x86-64 为 `-8`，即返回地址）起步，先给
  CSR 槽分配偏移（按 `isCalleeSavedObjectIndex` 过滤、按栈生长方向
  `reverse_conditionally` 遍历，配合 `AdjustStackOffset` 处理对齐），再分配固定对象
  （负编号，入参等），最后分配普通局部对象，全程维护 `MaxAlign`。
- **CSR 选择**：`spillCalleeSavedRegs`（PEI 内）先调
  `TFI->determineCalleeSaves(MF, SavedRegs, RS)`——其通用实现在
  `TargetFrameLoweringImpl.cpp:146`：取 `getMustPreserveRegisters(MF)`（目标 CSR 列表，
  `TargetFrameLowering.h:385`）逐一检查 `MRI.isPhysRegModified(Reg)`，**只有 RA 之后
  真被改写的 CSR 才进入 `PrologCSRs` 位向量**。随后 `assignCalleeSavedSpillSlots`、
  `MFI.setCalleeSavedInfoValid(true)`、`insertCSRSaves(*SaveBlock, CSI)`、
  `updateLiveness(MF)`、`insertCSRRestores(*RestoreBlock, CSI)`；每个保存项是一条
  `CalleeSavedInfo`（`MachineFrameInfo.h:52–76`：`Reg`/`FrameIdx`/`DstReg`，
  `SpilledToReg` 支持被重分配到别的寄存器）。
- **`insertPrologEpilogCode`**：定义在 :1175（注释 "Scan the function for modified
  callee saved registers, insert spill code for these callee saved registers, then
  add prolog and epilog code to the function."，:1172–1174）。它只是循环：
  对每个 `SaveBlock` 调 `TFI.emitPrologue(MF, *SaveBlock)`，对每个 `RestoreBlock`
  调 `TFI.emitEpilogue(MF, *RestoreBlock)`（:1180–1189），随后
  `TFI.inlineStackProbe`、分段栈与 HiPE 的目标钩子。
- **`replaceFrameIndices` / `replaceFrameIndicesBackward`**：定义分别在 :1384 与
  :1356（MBB 级重载 :1537 与 :1492）。逆序变体的类内注释（:112–113，已核实原文）：
  *"Does same as replaceFrameIndices but using the backward MIR walk and backward
  register scavenger walk."* 消除循环内最终调用 `TRI.eliminateFrameIndex(MI, SPAdj,
  Idx, LocalRS)`（:1527/:1578）——**目标是 `TargetRegisterInfo` 的虚函数**
  （`TargetRegisterInfo.h:1040`），PEI 只是驱动者。

### 2.3 算法与数据结构

#### MachineFrameInfo：抽象栈帧

`MachineFrameInfo.h:112` 起的类注释（已核实原文要点）：*"The MachineFrameInfo class
represents an abstract stack frame until prolog/epilog code is inserted … To support
this, the class assigns unique integer identifiers to stack objects requested clients.
These identifiers are negative integers for fixed stack objects (such as arguments
passed on the stack) or nonnegative for objects that may be reordered."* 关键 API：

| API（行号） | 作用 |
|---|---|
| `CreateStackObject(Size, Alignment, IsSP, …)`（:838） | 创建可重排栈对象（ISel 的 `alloca` lowering、RA 溢出槽） |
| `CreateFixedObject(Size, SPOffset, …)`（:730） | 创建固定对象（入参、返回地址附近），`isFixedObjectIndex`（:739） |
| `CreateSpillStackObject`（:846） / `CreateVariableSizedObject`（:858） | RA 溢出槽 / 动态大小对象（后者直接禁止帧指针消除） |
| `StackSize`（:257）与 `getStackSize()`（:619）、`estimateStackSize`（:625） | 最终帧大小：PEI 布局完成后写定；`estimateStackSize` 供 IR 级提前估算 |
| `MaxCallFrameSize`（:301）、`AdjustsStack`（:282）、`HasCalls`（:285） | 由 PEI 的 `calculateCallFrameInfo` 维护：所有 call 的出栈参数区最大值 |
| `MaxAlignment`（:277）、`LocalFrameMaxAlign`（:325） | 全帧/局部区的对齐约束 |
| `SSPLayoutKind`（:117–121 附近枚举：`SSPLK_None/SSPLK_LargeArray/…`） | stack protector 把易受攻击对象排在 canary 附近的排序信息 |
| `CalleeSavedInfo`（:52–76）与 `SaveRestorePoints`（:78） | CSR 保存表与 ShrinkWrap 的保存/恢复点表 |

对象创建后即返回编号（frame index）；所有指令以 `MO_FrameIndex` 引用它，直到 PEI
替换为最终偏移。**帧布局 = 把这些编号映射为"从函数入口 `rsp` 起算的带符号偏移"**
（`getObjectOffset`），方向由 `TargetFrameLowering::StackDirection` 决定（x86 向下
生长，偏移为负）。

#### TargetFrameLowering：目标钩子

`TargetFrameLowering.h` 的构造函数签名是目标能力的自描述：
`TargetFrameLowering(StackDirection D, Align StackAl, int LAO, …)`（:87）。X86 的构造
（`X86FrameLowering.cpp`，构造函数首行）：

```cpp
X86FrameLowering::X86FrameLowering(const X86Subtarget &STI,
                                   MaybeAlign StackAlignOverride)
    : TargetFrameLowering(StackGrowsDown, StackAlignOverride.valueOrOne(),
                          STI.is64Bit() ? -8 : -4),
```

即：栈向下生长、默认对齐 1（实际调用点约束 16）、`LocalAreaOffset = -8`——返回地址
占据入口 `rsp` 下 8 字节，这就是入参区从 `+16` 开始的原因（`+8` 是 saved rbp）。
`hasFPImpl`（:528 纯虚；X86 实现 `X86FrameLowering.cpp:124`）决定本函数是否用帧指针；
`hasReservedCallFrame`（:323；X86 实现：`!hasVarSizedObjects() && !getHasPushSequences()
&& !hasPreallocatedCall()`）决定出栈参数区是一次 `sub rsp` 预留还是每 call 用
`ADJCALLSTACK` 伪指令动态调整。`processFunctionBeforeFrameFinalized`（:417）与
`processFunctionBeforeFrameIndicesReplaced`（:425）是目标在"布局定案前 / FI 替换前"
插入自定义代码的两个钩子。

#### X86 emitPrologue / emitEpilogue / FI 替换

`X86FrameLowering::emitPrologue`（:1722）在 `HasFP` 时（`FrameSetup` 标志已核实）按
如下顺序发射（Win64/EH funclet 分支之外的主干）：

1. `push rbp`（`getPUSHOpcode(...)` + `addReg(MachineFramePtr, RegState::Kill)`，
   `setMIFlag(MachineInstr::FrameSetup)`，:1967–1971 附近）；Dwarf CFI 用
   `BuildCFI(MBB, MBBI, DL, MCCFIInstruction::cfiDefCfaOffset(...), FrameSetup)` 标注。
2. `mov rbp, rsp`（`X86::MOV64rr`，FrameSetup，:2055–2060 附近）；随后
   `MCCFIInstruction::createDefCfaRegister` 使 CFA 规则切换到 rbp。
3. CSR 的 push 由 PEI 在 `emitPrologue` **之前**已经插好（`insertCSRSaves`），
   所以这里只补 CFI frame moves；没有 `hasVarSizedObjects()`/realignment 时
   `sub rsp, N` 由 PEI 预先算好、emitPrologue 内按 `NumBytes` 发射（可拆成
   `sub` + `push` 混合，路径很多，本文只核实主干）。

`emitEpilogue`（:2630）对称：`add rsp, N`（或 `lea rsp, [rbp - CSSize]` 类变体）+
`pop rbp` + `ret`，操作数带 `FrameDestroy` 标志。大帧在 Windows/部分配置触发
`emitStackProbe`（:727，内部分 `emitStackProbeInline*`/`emitStackProbeCall`；Linux
`-fstack-clash-protection` 走同一家族）——bcc 首期不实现探针，§3.2 说明理由。

FI 替换的 X86 真正实现是 `X86RegisterInfo::eliminateFrameIndex`
（`X86RegisterInfo.cpp:878` 四参重载与 :918 带 scavenger 的重载）：先由
`TFI->getFrameIndexReference(MF, FI, BasePtr)`（`X86FrameLowering.cpp:2955`，返回
`StackOffset`——该类型定义在 `llvm/include/llvm/Support/TypeSize.h:31`）拿到
"基址寄存器 + 字节偏移"，然后

```cpp
MI.getOperand(FIOperandNum).ChangeToRegister(MachineBasePtr, false);   // FI → rbp/rsp
...
int64_t Offset = FIOffset + Imm;
MI.getOperand(FIOperandNum + 3).ChangeToImmediate(Offset);             // disp 合成
```

`getFrameIndexReference` 的 rbp 分支（已核实）：

```cpp
if (FrameReg == TRI->getFramePtr()) {
  Offset += SlotSize;                       // 越过 saved rbp
  ...
  return StackOffset::getFixed(Offset);     // [rbp - disp] 形态
}
// 否则折算 SP 相对：Offset + StackSize
```

即 **帧对象 → `[rbp - disp]` 的全部知识都在 `getFrameIndexReference` 一处**；
偏移超 int32 时在 :918 重载里用 `RS->scavengeRegisterBackwards(...)` 借一个 scratch
寄存器装载大偏移（:986 附近，已核实该分支）。

### 2.4 寄存器清道夫（RegScavenger）

`RegisterScavenging.cpp` 文件头注释（:7–13，已核实原文）：

```text
/// This file implements the machine register scavenger. It can provide
/// information, such as unused registers, at any point in a machine basic
/// block. It also provides a mechanism to make registers available by evicting
/// them to spill slots.
```

PEI 用它做两件事：消除 FI 时如果目标需要 scratch 寄存器而所有寄存器都被占
（`scavengeFrameVirtualRegs`），以及大偏移装载（上节）。x86 有恒定帧指针时通常
不需要 scratch——`[rbp - disp32]` 一条指令即可编址；这与 bcc 的策略一致（§3.3）。

### 2.5 ShrinkWrap：把保存点移进控制流深处

`ShrinkWrap.cpp` 文件头注释（:7–13，已核实原文要点）：*"This pass looks for safe
point where the prologue and epilogue can be inserted. The safe point for the
prologue (resp. epilogue) is called Save (resp. Restore). A point is safe for
prologue (resp. epilogue) if and only if it 1) dominates (resp. post-dominates) all
the frame related operations and between 2) two executions of the Save (resp.
Restore) point there is an execution of the Restore (resp. Save) point."* 实现：
`ShrinkWrapImpl`（:108）/`ShrinkWrapLegacy`（:253），用 `MachineDominatorTree` +
`MachinePostDominatorTree` + 块频率找最小代价的安全放置，把结果写进
`MFI.setSavePoints/setRestorePoints`（`ShrinkWrap.cpp:987–988`），PEI 随后按这些点（而非固定入口/返回块）插保存
代码（`calculateSaveRestoreBlocks` 读取）。管线位置在
`TargetPassConfig.cpp:1038–1039`（已核实，位于 `PostRAMachineSinking` 之后、PEI 之前，
且只在 `getOptLevel() != None` 下运行）。

### 2.6 StackProtector（IR 侧，一段带过）

`StackProtector.cpp` 文件头注释（:7–12，已核实原文）：*"This pass inserts stack
protectors into functions which need them. A variable with a random value in it is
stored onto the stack before the local variables are allocated. Upon exiting the
block, the stored value is checked. If it's changed, then there was some sort of
violation and the program aborts."* 它是 **IR pass**，挂在 ISel 准备阶段：
`TargetPassConfig::addISelPrepare`（`TargetPassConfig.cpp:824`）内
`addPass(createSafeStackPass()); addPass(createStackProtectorPass());`
（:835–836）。其分析结果 `SSPLayoutInfo` 经 `copyToMachineFrameInfo`
（`StackProtector.cpp:81`，调 `MFI.setObjectSSPLayout`）流入 MachineFrameInfo，
PEI 布局时把 `SSPLK_LargeArray` 类对象排在 canary 旁。`-fstack-protector` 系
flag 由 clang 落到函数属性/`TargetOptions`，bcc 首期只规划诊断级支持（§6）。

### 2.7 两个"栈着色"的区分

- `StackColoring.cpp`（文件头已核实）：*"This pass implements the stack-coloring
  optimization that looks for lifetime markers machine instructions
  (LIFETIME_START and LIFETIME_END) … It attempts to merge disjoint stack slots and
  reduce the used stack space. **NOTE: This pass is not StackSlotColoring, which
  optimizes spill slots.**"* 管线位置：`TargetPassConfig::addMachineSSAOptimization`
  （:1182）内 `addPass(&StackColoringLegacyID)`（:1192），注释原文：
  *"This pass merges large allocas. StackSlotColoring is a different pass which
  merges spill slots."*——按 `LIFETIME_START/END` 区间做不相交合并，减少 alloca 占地。
- `StackSlotColoring.cpp`（文件头已核实：*"This file implements the stack slot
  coloring pass."*）：RA 之后（`TargetPassConfig.cpp:1376`，位于
  `addOptimizedRegAlloc` 内 `VirtRegRewriter` 之后）基于 `LiveStacks` 的溢出槽活区间
  做图着色合并。

bcc 的取舍见 §3.2：`StackSlotColoring` 首期不做（`register_allocator.md` 已定为
"debuggable trade"）；`StackColoring` 的行为对 bcc 的 IR `alloca`-entry-块形态有
价值，列为 B5 的可选 pass。

### 2.8 管线位置

`TargetPassConfig::addMachinePasses`（`TargetPassConfig.cpp:983`）中 B4 相关的精确
顺序（行号已核实）：

```text
… addPostRegAlloc() 钩子
  RemoveRedundantDebugValues                     (:1032)
  FixupStatepointCallerSaved                     (:1034)
  [opt] PostRAMachineSinking → ShrinkWrap        (:1038–1039)
  ┌────────────────────────────────────────────┐
  │ PrologEpilogCodeInserter (PEI)             │ (:1044–1045：
  │   布局定案 → CSR 保存 → prologue/epilogue   │  !isPassSubstitutedOrOverridden(
  │   → 帧索引全部消除                          │   &PrologEpilogCodeInserterID) 才加)
  └────────────────────────────────────────────┘
  addMachineLateOptimization (BranchFolder…)     (:1047–1049)
  ExpandPostRAPseudos → addPreSched2 → post-RA scheduler
  … MachineBlockPlacement → addPreEmitPass(es) → addPreEmitPass2
```

以及相邻阶段：RA 内部的 `StackSlotColoring` 在 `addOptimizedRegAlloc`（:1025 调用）
里 `addPass(&StackSlotColoringID)`（:1376）；ISel 准备阶段的 `StackProtector` 在
`addISelPrepare`（:824）里 ：836。完整机器管线图见
`../machine-ir/machine-pass-pipeline.md`。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

- **bcc 没有帧建立**。`src/codegen/` 只把 AST 降到 `bcc::ir::Module`，
  `tools/bcc_cc1.cc -emit-ir`（`tools/bcc_cc1.cc:42–43, :87`）打印 LLVM 语法 `.ll`；
  序言/尾声、帧布局、调用约定全部由外部 `llc` 完成（`machine_codegen.md` §2）。
  入口形态是 clang 式的：`src/codegen/codegen_function.cc:25–35` 为每个参数创建
  `%x.addr` alloca 并 `store`，返回值走 `retval` alloca + 共享 `return` 块——IR 里
  已经是"一切都经内存"的形态，PEI-lite 要服务的就是这批 alloca。
- **`src/as/` 没有 .cfi 支持**（已核实）：`src/as/parser.cc:680–686` 把
  `.cfi_startproc`/`.cfi_endproc`/任意 `.cfi_` 前缀指令（连同 `.file`/`.loc` 等）
  归入 "Accepted and ignored: debugging/unwind/metadata directives."，直接
  `SkipToEndOfStatement()`。也就是说即使 bcc 发射带 `.cfi_*` 的文本，自己的汇编器
  也不会生成 unwind 信息——PEI-lite 首期直接不发射 CFI（§3.2）。
- **编码层已就绪**：`Encoder`（`include/bcc/as/encoder.hh`，单 `Encode` 入口）已实现
  `push`/`pop`（`src/as/encoder.cc:843–844`）、`ret`（:738）、`leave`（:746）、
  `call`（:769）的编码；寄存器模型 `Reg{RegClass, num}`（`include/bcc/as/register.hh`）
  覆盖 rax..r15 全宽度。`RelType`（`include/bcc/as/reloc.hh:11`）已备好 ELF 重定位。
- **VLA 不存在**（已核实）：`src/sema/sema_expr.cc:1348` 对变长数组直接报
  `err_vla_unsupported`——bcc 的 IR 世界里没有动态栈对象，
  `CreateVariableSizedObject` 的全部复杂度（基址寄存器、禁止帧指针消除）不需要。

### 3.2 取舍

| 决策 | 选择 | 理由（LLVM 对照） |
|---|---|---|
| 帧指针 | **恒定 rbp**（每函数都有，无 `hasFP` 判定） | LLVM 的 frame-pointer elimination 收益要靠 ShrinkWrap+CFI 配合才安全；bcc 首期既不做 ShrinkWrap 也不做 CFI，固定 rbp 让 FI 替换永远是 `[rbp - disp32]` 一条指令、栈回溯可用，代价是每函数 2 条指令 + 8 字节。与 `machine_codegen.md` §3 "PEI-lite: fixed rbp frame" 一致 |
| CSR 保存 | 全量保存 `used` 集合（RA 的 `isPhysRegModified` 等价物），入口统一 push、返回点统一 pop | `determineCalleeSaves` 的简化版；不做 ShrinkWrap（支配树分析的收益在标量代码上小，复杂度大；`machine_codegen.md` §4 "Not adopted: shrink wrapping"） |
| 帧方向/基址 | 向下生长、所有对象 rbp 相对固定偏移 | x86-64 唯一方向；固定偏移消除 `SPAdj` 概念（LLVM `eliminateFrameIndex` 的 `SPAdj` 参数在 bcc 恒为 0） |
| 对齐 | **全帧 16 字节**：帧大小向上取整到 16，`sub rsp` 一次到位 | 入口处 `rsp % 16 == 8`（返回地址），`push rbp` 后 `% 16 == 0`；call-site 16 字节对齐由此免费获得，无需 LLVM 的 `AlignStack`/realignment 机制 |
| 动态栈 | 不支持（VLA 在 sema 已拒绝，`err_vla_unsupported`） | 无 `CreateVariableSizedObject` 对应物；`hasReservedCallFrame` 恒真——出栈参数区由 prologue 一次预留 |
| Red zone | 不用（调用约定篇 §5.6 详述） | 128 字节 red zone 只对叶函数安全；bcc 采用帧指针纪律 + 信号处理兼容性优先 |
| CFI/unwind | 首期不发射（`.cfi_*` 在 `as/` 中被忽略） | `.cfi_def_cfa` 系列需要 assembler 支持；列 mc-layer 阶段工作 |
| Stack protector | 首期不做 | IR 层分析与 canary 排序均为独立工作项；`SSPLayout` 机制在 `MachineFrameInfo` 设计时预留枚举位 |
| `StackSlotColoring` | 不做 | RA 溢出槽共享：`register_allocator.md` §3 已定为 "out of scope (debuggable trade)" |
| `StackColoring` | 不做（B5 可选） | bcc IR 的 alloca 都在入口块且无 `LIFETIME_*` 标记，等价合并收益≈0；若引入 lifetime 标记再评估 |

### 3.3 流程与难点

PEI-lite 的流程（对应 LLVM `PEIImpl::run` 的剪裁版）：

```text
PEILite::Run(MachineFunction& MF)
 1. CollectUsedCSRs    —— 扫描全函数 physreg 使用（RA 重写后的真实寄存器），
                          交集 { rbx, r12, r13, r14, r15 }（rbp 由策略保留）
                          ≙ LLVM determineCalleeSaves 的 isPhysRegModified
 2. AssignFrameOffsets —— 遍历 MFI 栈对象表：CSR 槽（若用 push 存 CSR 则为隐式对象，
                          记 CalleeSavedInfo）、固定对象（入参，正偏移区）、
                          局部/溢出对象（负偏移区）；每对象向上取整对齐；
                          帧大小 StackSize += maxCallFrameSize(出栈参数区)，
                          最后 alignTo(StackSize, 16)
                          ≙ calculateFrameObjectOffsets
 3. EmitPrologue       —— 入口块头部插：push rbp; mov rbp, rsp;
                          push CSR…（按编号降序，便于 pop 对称）;
                          sub rsp, StackSize
                          ≙ insertPrologEpilogCode + X86FrameLowering::emitPrologue
 4. EmitEpilogue       —— 每个返回点（bcc 首期布局即 ISel 顺序，通常一个 return 块）：
                          leave（= mov rsp, rbp; pop rbp）或显式 add rsp + pops;
                          ret
 5. ReplaceFrameIndices—— 每个 MBB 线性遍历：`FI(n)` → `Base(rbp), disp=Offset(n)`
                          （固定对象为正 disp，其余负 disp）；无 SPAdj、无 scratch
                          ≙ replaceFrameIndices（正向遍历即可，无需 backward 变体）
```

难点与对策：

1. **大偏移溢出 disp32**：帧 >2 GiB 时 `[rbp - disp32]` 编不下。LLVM 用
   `scavengeRegisterBackwards` 借寄存器；bcc 直接报 `err_frame_too_large` 诊断
   （2 GiB 栈帧在无探针策略下本就不可用——Windows 才需要 `emitStackProbe` 家族）。
2. **入参偏移的符号约定**：固定对象相对 rbp 的偏移为正（`+16` 起），局部为负。
   `MIOperand` 的 FI 语义必须一次性写死"FI → signed disp"，打印器与编码器共用，
   避免 golden 测试里正负漂移。
3. **出栈参数区与 16 字节调用对齐**：`maxCallFrameSize` 并入帧大小后再统一取整，
   保证 call 点 `rsp % 16 == 0`（见 calling-conventions-sysv.md §3.3）。
4. **多返回点**：bcc 现有 IR 已把返回收敛到共享 `return` 块
   （`codegen_function.cc` 的 `return_block_`），机器层天然单恢复点；
   若 B5 引入 return 块 tail-merge 之外的分叉，epilogue 发射须按
   `calculateSaveRestoreBlocks` 的语义枚举所有含 `RET` 的块。
5. **`leave` 与显式镜像的选择**：CSR 有保存时用显式 `add rsp, N; pop …; pop rbp`
   （`leave` 要求 rsp 恰在 CSR 保存区之下），无 CSR 且 N=0 时 `pop rbp` 即可。
   LLVM 走镜像发射；bcc 用同一判定函数保证 prologue/epilogue 配对。

## 4. 数据结构与 Class API 设计

以下头文件均为**规划**（路径 `include/bcc/mi/` 尚不存在，数据模型基线见
`../machine-ir/machine-ir-data-model.md`）。

```cpp
// include/bcc/mi/frame_info.hh   （规划）
#pragma once
#include <cstdint>
#include <vector>

namespace bcc::mi {

/// 栈对象类别 ≙ MachineFrameInfo 的 fixed / callee-saved / 普通对象三分法。
enum class StackObjectKind : uint8_t { kLocal, kSpill, kFixed, kCalleeSaved };

struct StackObject {
  StackObjectKind kind;
  uint32_t size;         // 字节；对齐后尺寸由 AssignFrameOffsets 写回
  uint8_t  align;        // 2^align，与 IR TypeAlign 一致
  int32_t  offset;       // 最终偏移（相对 rbp；入参为正，局部为负）。
                         // 布局前为 INT32_MIN，PEI-lite 之后恒有值。
  const char* comment;   // 调试打印用（如 "%x.addr"、"spill vreg 42"）
};

/// ≙ LLVM CalleeSavedInfo（MachineFrameInfo.h:52）的极简版。
struct CalleeSavedInfo {
  uint8_t  preg;         // as::Reg 编码号（rbx=3, r12..r15=12..15）
  int      frame_idx;    // 保存槽；kNoSlot 表示由 push 隐式保存
  static constexpr int kNoSlot = -1;
};

/// ≙ MachineFrameInfo 的 bcc 子集：对象表 + 最终帧大小。
class FrameInfo {
 public:
  int CreateStackObject(uint32_t size, uint8_t align, StackObjectKind kind,
                        const char* comment = nullptr);
  int CreateFixedObject(uint32_t size, int32_t rbp_offset);  // 入参/返回地址

  std::vector<StackObject>& objects() { return objects_; }
  const StackObject& object(int fi) const { return objects_[fi]; }

  // —— 布局结果（PEI-lite 写定，EmitObject 只读）——
  uint32_t stack_size() const { return stack_size_; }        // ≙ getStackSize
  uint32_t max_call_frame_size() const { return max_call_frame_size_; }
  const std::vector<CalleeSavedInfo>& callee_saved() const { return csr_; }
  std::vector<CalleeSavedInfo>& callee_saved() { return csr_; }

  void Finalize(uint32_t total, uint32_t max_call);          // 布局定案
  bool Finalized() const { return finalized_; }

 private:
  std::vector<StackObject> objects_;
  std::vector<CalleeSavedInfo> csr_;
  uint32_t stack_size_ = 0;
  uint32_t max_call_frame_size_ = 0;
  bool finalized_ = false;
};

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/frame_lowering.hh   （规划）
#pragma once
#include "bcc/mi/frame_info.hh"
#include "bcc/mi/machine_function.hh"

namespace bcc::mi {

/// 目标帧钩子 ≙ TargetFrameLowering（emitPrologue/emitEpilogue/hasFP）。
/// bcc 只有一个实现：X86FrameLowering（恒定 rbp）。
class FrameLowering {
 public:
  virtual ~FrameLowering() = default;
  /// 布局：写回每个 StackObject 的 offset、callee_saved、Finalize。
  /// 返回本函数使用的 CSR 位图（as::Reg 编号索引）。
  virtual uint32_t AssignFrameOffsets(MachineFunction& mf) const = 0;
  /// 在入口块头部插入 prologue（含 CSR push 与 sub rsp）。
  virtual void EmitPrologue(MachineFunction& mf) const = 0;
  /// 在每个含 RET 的块内插入 epilogue（FrameDestroy 标志）。
  virtual void EmitEpilogue(MachineFunction& mf) const = 0;
  /// FI → (base_reg, disp)。恒定 rbp 下 base 恒为 rbp，SPAdj 无。
  struct Ref { uint8_t base_preg; int32_t disp; };
  virtual Ref FrameIndexRef(const MachineFunction& mf, int fi) const = 0;
};

FrameLowering* MakeX86FrameLowering();   // 单例工厂

}  // namespace bcc::mi
```

```cpp
// include/bcc/mi/pei.hh   （规划）
#pragma once
#include "bcc/mi/machine_function_pass.hh"

namespace bcc::mi {

/// ≙ PEI 的 bcc-lite：Run 之后 MI 中不存在 FI 操作数（管线硬不变量，
/// MachineVerifier-lite 强制）。顺序见 §3.3。
class PEILite : public MachineFunctionPass {
 public:
  bool Run(MachineFunction& mf) override;
  const char* name() const override { return "PEI-lite"; }

 private:
  uint32_t CollectUsedCSRs(const MachineFunction& mf);   // 步骤 1
  void ReplaceFrameIndices(MachineFunction& mf);         // 步骤 5
};

}  // namespace bcc::mi
```

```cpp
// src/mi/pei.cc   （规划）—— 主干骨架
bool PEILite::Run(MachineFunction& mf) {
  uint32_t used_csr = CollectUsedCSRs(mf);            // 1. used ∩ {rbx,r12-r15}
  FrameLowering* fl = MakeX86FrameLowering();
  uint32_t assigned = fl->AssignFrameOffsets(mf);     // 2. 布局定案（含 16B 取整）
  (void)assigned;
  fl->EmitPrologue(mf);                               // 3. push rbp; mov rbp,rsp; …
  fl->EmitEpilogue(mf);                               // 4. leave / 镜像 + ret
  ReplaceFrameIndices(mf);                            // 5. FI → [rbp ± disp]
  mf.frame_info().Finalize(/*total=*/mf.frame_info().stack_size(),
                           /*max_call=*/mf.frame_info().max_call_frame_size());
  return true;   // 恒 true：本 pass 必然修改函数
}
```

`MIOperand` 的 `kFI` 分支（`machine_codegen.md` §5.1 的数据模型）在 PEI 之后由
`FrameLowering::FrameIndexRef` 改写为 `kPReg(base) + kImm(disp)` 内存操作数——与
LLVM `X86RegisterInfo::eliminateFrameIndex` 的 `ChangeToRegister` +
`ChangeToImmediate` 两步一一对应。

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 |
|---|---|---|
| `include/bcc/mi/frame_info.hh` | 新增（规划） | `FrameInfo`/`StackObject`/`CalleeSavedInfo`（§4） |
| `include/bcc/mi/frame_lowering.hh` | 新增（规划） | `FrameLowering` 钩子接口与工厂 |
| `include/bcc/mi/pei.hh` | 新增（规划） | `PEILite` pass |
| `src/mi/frame_info.cc` | 新增（规划） | 对象创建/对齐/布局实现 |
| `src/mi/frame_lowering_x86.cc` | 新增（规划） | X86 恒定 rbp 实现：寄存器序、prologue/epilogue 发射、`FrameIndexRef` |
| `src/mi/pei.cc` | 新增（规划） | 五步流程与 CSR 收集 |
| `src/mi/`（管线驱动，随 B0 落地） | 修改 | 在 `VirtRegRewrite` 之后、`ExpandPseudos` 之前插入 `PEILite` |
| `src/mi/verifier_lite.cc` | 修改（规划） | 新增不变量：PEI 后无 `kFI` 操作数；prologue 首条带 `FrameSetup` 标志 |
| `src/mi/printer.cc` | 修改（规划） | MIR 打印器支持 FI 操作数（PEI 前）与最终 `[rbp - d]` 内存操作数（PEI 后） |
| `tests/unittest/mi/pei_test.cc` | 新增（规划） | 见 §7 |

## 6. 命令行选项（Command-Line Options）

| 选项 | 状态 | 作用 |
|---|---|---|
| `-mbackend=native` | 规划（`implementation_roadmap.md` M3+） | 启用本篇所在的 native 管线；缺省仍走 `.ll` → `llc` 文本路径 |
| `-mdebug=pei` | 规划 | 在 PEI-lite 前后各 dump 一次 MIR（等价 `llc -debug-only=prologepilog` 的观察面，但作为静态 dump 而非编译器内部日志） |
| `-mframe-pointer=reserved\|omit` | 规划（首期只实现 `reserved`，`omit` 报 `err_omitted_fp_unsupported`） | 保留 LLVM `-fomit-frame-pointer` 的语义占位；frame-pointer elimination 需要 ShrinkWrap 式分析，列为 M6+ 评估项 |
| `-fstack-protector[-all]` | 规划（P2，只做诊断或告警） | 对应 LLVM `StackProtector`（IR 层）+ `SSPLayout` 排序；首期明确不支持并在文档声明 |
| `-fstack-clash-protection` | 不实现 | 对应 `emitStackProbe` 家族；bcc 无动态栈、帧上限受 disp32 约束，无探针需求 |
| `-stack-size-section` | 规划（mc-layer 阶段） | `.stack_sizes` 节；LLVM 侧 PEI 末尾会读 `MFI.getStackSize()` 做阈值检查，bcc 复用同一数值 |

对照参考：`llc -run-pass=prologepilog -o - x.mir` 可单跑 LLVM 的 PEI（MIR 输入），
是 golden 对比的 oracle（§7）。

## 7. 测试与验证方案（Testing & Verification）

1. **单元测试（gtest，`tests/unittest/mi/pei_test.cc`，规划）**：
   - 布局算术：给定 3 个对象（size 8/align 8、size 17/align 16、size 4/align 4）+
     出栈参数区 16，断言偏移与 `stack_size % 16 == 0`；
   - CSR 收集：函数改写 rbx/r12 → 断言保存序 = `[r12, rbx]` 降序 push、升序 pop；
   - FI 替换：固定对象 `+16`、局部对象 `-24` 的两条用例，断言替换后操作数
     `kPReg(rbp) + kImm`；替换后全函数无 `kFI`（verifier-lite 断言）；
   - prologue/epilogue 配对：`leave` vs 显式镜像的判定分支各一条。
2. **MIR golden 文件**：每 pattern（叶函数、含 call、CSR 重、大帧）PEI 前后各一份，
   exact-match（`machine_codegen.md` §6 的 MIR golden 纪律）。
3. **可执行 oracle**：corpus 函数走 native 路径执行，与 `llc` 文本路径行为差分为零；
   递归/深调用链用例专测 CSR 保存恢复正确性（rbx 被调用者破坏 → 调用者值不变）。
4. **规模差分**：native `.o` 与 `llc -O0` `.o` 反汇编比较指令类别；M4 验收标准为
   object size ≤ 3× `llc -O0`（`implementation_roadmap.md` M4 原文 "object size
   ≤ 3× `llc -O0`"）。
5. **ABI 互操作**：与 gcc/glibc 混链（调用约定篇 §7 承担主套件；本篇保证帧指针
   纪律下的栈回溯可用——用 `backtrace()` 抽样验证 rbp 链完整）。
6. **Prologue 形态抽检**：对典型函数 `objdump -d` 断言前四条为
   `push rbp; mov rbp,rsp; push CSR…; sub rsp,N`，防 golden 测试过拟合文本形态。

## 8. 可观测性设计（Observability）

- **阶段 dump**：`-mdebug=pei` 输出 `*** MIR before PEI ***` / `*** MIR after PEI ***`
  两段文本（打印器复用 `src/mi/printer.cc`），帧布局另印一张对象表：
  `FI 2: local, size 8, align 8, offset -24 (%x.addr)`——对标
  `llc -debug-only=prologepilog` 与 MFI dump 的信息面。
- **统计计数器**：`NumFunctionsSeen`、`NumCSRsSaved`、`FrameSize` 直方图、
  `NumFrameIndicesReplaced`；随 `-mstats` 输出（与 B0 的统计框架共用）。
  LLVM 对应物：`STATISTIC(NumFuncSeen, …)`/`NumLeafFuncWithSpills`
  （`PrologEpilogInserter.cpp:72–73`，已核实）。
- **栈用量报告**：`-mstack-usage` 输出每函数 `name\tbytes\talign` 表
  （clang `-fstack-usage` 的 `.su` 格式子集），数据源即 `stack_size()`。
- **失败可诊断**：帧超 disp32 时报错并打印 `stack_size` 与最大对象编号，
  指向 `-mdebug=pei` 的对象表。

## 9. 实施计划与验收标准

| 任务 | 内容 | 依赖 | 预估规模 | 验收 |
|---|---|---|---|---|
| T4.1 | `FrameInfo`/`StackObject`/`CalleeSavedInfo` 数据结构 + 单测 | B0 MI 数据模型 | ~200 行 | 布局算术单测绿；MIR 打印含 FI |
| T4.2 | CSR 收集 + `AssignFrameOffsets`（16B 取整、入参/局部分区） | T4.1、B3 RA 重写 | ~300 行 | CSR 集合与 RA 使用集一致（随机函数性质测试） |
| T4.3 | `EmitPrologue`/`EmitEpilogue`（push 序列 + `leave`/镜像判定） | T4.2、`as/` Encoder | ~250 行 | prologue 形态抽检；递归用例执行正确 |
| T4.4 | `ReplaceFrameIndices`（正向遍历 `[rbp ± disp]`） | T4.2 | ~150 行 | 替换后无 FI（verifier-lite）；golden 稳定 |
| T4.5 | 管线接入 + verifier 不变量 + `-mdebug=pei` | T4.4 | ~100 行 | 全 stage golden 套件绿 |
| T4.6 | 可执行 oracle + 规模差分 + 栈用量报告 | T4.5 | ~200 行（测试为主） | corpus 零行为差分；object ≤ 3× `llc -O0` |

**验收标准（合入 M4）**：corpus 全量函数经 `-mbackend=native` 端到端可执行且与
`llc` 路径零行为差分（`implementation_roadmap.md` M4 原文标准）；任一函数的
`.text` 反汇编入口形态符合 §7.6；`PEILite::Run` 后 verifier-lite 断言
"无 `MO_FrameIndex`" 恒真；现有 gtest 套件（643 个用例）保持全绿。

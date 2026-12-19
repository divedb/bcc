# 机器 IR 数据模型（Machine IR Data Model）

> MIR（Machine IR）是 LLVM 后端所有算法共同操作的表示层：指令选择把 LLVM IR 变成它，
> 寄存器分配、PEI、调度、块布局都在它之上变换，AsmPrinter 把它变成 MCInst。本篇定义
> bcc 原生后端的对等数据模型——`MachineFunction`/`MachineBasicBlock`/`MachineInstr`/
> `MIOperand`/`MCIDesc`/`MachineRegisterInfo`——并逐类与 LLVM 对应物对照。它是 B0 的
> 地基：后续 B1–B6 的每一篇文档都假设本篇的类型已经存在。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（数据表示，非 pass） |
> | LLVM 参照 | `llvm/include/llvm/CodeGen/MachineFunction.h`、`MachineFunction.cpp`、`MachineBasicBlock.h/.cpp`、`MachineInstr.h/.cpp`、`MachineOperand.h/.cpp`、`MachineRegisterInfo.h/.cpp`、`MachineFrameInfo.h`、`MachineMemOperand.h`、`MachineFunctionProperties.h`、`MachineModuleInfo.h/.cpp`、`llvm/include/llvm/MC/MCInstrDesc.h`、`llvm/include/llvm/Support/TargetOpcodes.def`、`llvm/lib/CodeGen/ExpandPostRAPseudos.cpp`、`llvm/lib/Target/X86/X86MachineFunctionInfo.h`、`llvm/lib/Target/X86/X86ExpandPseudo.cpp`、`llvm/lib/CodeGen/MIRPrinter.cpp`、`llvm/lib/CodeGen/MIRParser/{MIRParser,MIParser,MILexer}.cpp`、`llvm/lib/CodeGen/MachineFunctionPrinterPass.cpp` |
> | 依赖 | `bcc_ir`（`include/bcc/ir/`，MIR 持有 `ir::Function*` 反向指针）；`as/` 编码层（`include/bcc/as/register.hh` 的 `Reg`/`RegClass` 作为物理寄存器编码来源） |
> | 被依赖 | `../instruction-selection/`（指令选择产出 MIR）、`../register-allocation/`、`../frame-lowering/`、`../instruction-scheduling/`、`../machine-optimization/`、`../mc-layer/`、`machine-pass-pipeline.md`（机器 pass 以 `MachineFunction&` 为唯一工作单元） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿；规划代码路径 `include/bcc/mi/`） |

> **基线声明**：LLVM 引用以 `/home/gc/llvm-project` 为根（24.0.0git，commit
> `a77ed27f054e`，本地构建 `build/bin/clang-24`）；文中 `文件:行号` 均在写作时逐条打开核实。
> bcc 引用以仓库 `main` 分支（commit `5962468` 之后）为根；已存在代码用 `file:line`，
> 规划代码用 `include/bcc/mi/` 路径并标注“规划”。

---

## 1. 阶段原理（Phase Overview）

### 1.1 MIR 在表示层谱系中的位置

```
bcc:  ir::Module  ──指令选择──►  mi::MachineFunction  ──发射──►  as::Section + Fixup
LLVM: llvm::Module ──ISel─────►  llvm::MachineFunction  ──AsmPrinter──►  MCInst/MCStreamer
```

| 表示 | 关键特征 | LLVM | bcc |
|---|---|---|---|
| 源 IR | SSA、类型化、常量唯一化、use 链 | `llvm::Function` | `bcc::ir::Function` |
| 机器 IR | 指令级别、寄存器级别；**SSA 但仅到 vreg 单 def**；CFG 显式存储；带物理寄存器/flags/帧索引 | `MachineFunction` | `mi::MachineFunction` |
| MC 层 | 编码字节、重定位、符号、段 | `MCInst` + `MCContext` | `as/`（`Operand`、`MCValue`、`Section`、`Fixup`） |

MIR 必须是独立类型体系而非 IR 薄包装的三点理由：**(1) 指令带描述符**——IR 的语义由 opcode
枚举决定，MI 每条指令指向目标表一行（`MCInstrDesc`），操作数形状、隐式读写、约束、调度
类别都由该行给出（同一"加法"在 x86 有 `ADD64rr`/`ADD64rm`/`ADD64ri32` 等数十变体）；
**(2) 寄存器是一等公民**——区分 vreg/physreg、def/use 方向、subreg、隐式操作数、寄存器
掩码（call 的 clobber 集）；**(3) CFG 双轨制**——块间关系既在 terminator 操作数里
（`MachineOperand` 引用 MBB），又显式冗余存储在 `Predecessors`/`Successors` 向量
（`MachineBasicBlock.h:153-155`），由 `addSuccessor`/`removeSuccessor`/`updateTerminator`
保证同步。

### 1.2 贯穿示例：一条 `add` 的一生

以 `int add(int a, int b) { return a + b; }` 的 `a + b` 为例（该函数的 LLVM 侧 MIR 实样见
`llvm/test/CodeGen/MIR/X86/basic-block-liveins.mir` 中 `@test` 的 `$eax = LEA64_32r …`）：

```text
IR:        %c = add nsw i32 %a, %b                 (bcc: ir::Instruction, Opcode::kAdd)
   │ 指令选择（B1）
MIR SSA:   %0:gr32 = COPY $edi                     (参数进入 vreg)
           %1:gr32 = COPY $esi
           %2:gr32 = ADD32rr %0:gr32, %1:gr32, implicit-def dead $eflags
   │ PHIElim / TwoAddress（B3；x86 二地址语义把 %2 改写为破坏性写）
MIR:       %0:gr32 = ADD32rr %0:gr32(tied-def 0), killed %1:gr32, implicit-def dead $eflags
   │ RA（B3；vreg→physreg，修 kill 标志）
MIR:       $eax = ADD32rr killed $eax(tied-def 0), killed $ebx, implicit-def dead $eflags
   │ AsmPrinter/MC（B6）
MC/bytes:  01 d8  (add %ebx,%eax  → AT&T: add %ebx, %eax)
```

本篇负责上图第二、三、四行右侧的数据结构：`ADD32rr` 这一行如何被表示、它的操作数如何在
`MachineRegisterInfo` 的 def–use 链上挂链、`tied-def` 与 `implicit-def dead` 如何编码。

### 1.3 设计目标

| 目标 | 说明 | 对应 LLVM 属性 |
|---|---|---|
| 指令级别保真 | 表达 x86 隐式 EFLAGS、寄存器掩码、subreg、tied-def | `MCInstrDesc` + `MachineOperand` 位域 |
| 可序列化 | 每个 pass 前后可 dump 成文本、再读回（golden file 测试） | `.mir`（yaml）+ `llc -run-pass=` |
| 单 pass 可运行 | 指定一个 pass 名，从文本 MIR 驱动到输出 | `-run-pass=none` 等 |
| 所有权清晰 | MI/MBB 全部由 `MachineFunction` 池化分配，pass 无需管理生命周期 | `BumpPtrAllocator` + `Recycler` |
| 与 `as/` 单一编码事实 | `MCIDesc` 只带编码提示，实际字节由 `as::Encoder` 产生 | LLVM 的 `MCCodeEmitter` 分工 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 类 | 文件 | 一句话职责 |
|---|---|---|
| `MachineFunction` | `llvm/include/llvm/CodeGen/MachineFunction.h:146`、`llvm/lib/CodeGen/MachineFunction.cpp` | 一个 IR 函数的全部机器码 + 每函数子对象（RegInfo/FrameInfo/ConstantPool…）+ 内存池 |
| `MachineFunctionProperties` | `llvm/include/llvm/CodeGen/MachineFunctionProperties.h:22` | 函数当前状态位集（IsSSA/NoPHIs/NoVRegs/…），pass 用它声明要求与效果 |
| `MachineBasicBlock` | `MachineBasicBlock.h:115`、`MachineBasicBlock.cpp` | 指令链表 + 前驱/后继 + livein/liveout |
| `MachineInstr` | `MachineInstr.h`（约 2200 行）、`MachineInstr.cpp` | 单条机器指令：descriptor + 操作数数组 + flags |
| `MachineOperand` | `MachineOperand.h:51`、`MachineOperand.cpp` | 操作数联合体，21 种类型，寄存器操作数同时是 MRI def–use 链的节点 |
| `MCInstrDesc` | `llvm/include/llvm/MC/MCInstrDesc.h:201` | 目标指令表中一行：操作数形状、标志、隐式表、约束、调度类别 |
| `MachineRegisterInfo` | `MachineRegisterInfo.h`、`MachineRegisterInfo.cpp` | vreg 表 + 每个 vreg/physreg 一条侵入式 def–use 链 |
| `MachineFrameInfo` | `MachineFrameInfo.h:112` | 栈对象表（固定对象/普通对象/变长），偏移由 PEI 填写 |
| `MachineMemOperand` | `MachineMemOperand.h:141`（`MachinePointerInfo` :42） | load/store 的内存别名信息（指针来源、大小、对齐、原子序） |
| `MachineModuleInfo` | `MachineModuleInfo.h:85`、`MachineModuleInfo.cpp` | 模块级 MCContext + `Function → MachineFunction` 表 |
| `MachineFunctionInfo` | `MachineFunction.h:100-132` | 目标派生的每函数信息的基类（x86: `X86MachineFunctionInfo`） |
| `MachineFunctionAnalysis` | `MachineFunctionAnalysis.h:26`、`MachineFunctionAnalysis.cpp` | 新 PM：按 `Function` 创建/缓存 `MachineFunction` 的分析 |
| `MachineModuleInfoWrapperPass` | `MachineModuleInfo.h:193-198` | legacy PM：以 `ImmutablePass` 携带 MMI |

### 2.2 `MachineFunction`：持有物与指令分配器

`MachineFunction` 的数据成员（`MachineFunction.h:147-299`）：

| 成员 | 类型 | 说明 |
|---|---|---|
| `F` / `Target` / `STI` / `Ctx` | 引用 | 对应 IR 函数、目标机器、子目标、共享 `MCContext`（MMI 拥有） |
| `RegInfo` | `MachineRegisterInfo*` | `init()` 时于池上构造（`MachineFunction.cpp:196`） |
| `MFInfo` | `MachineFunctionInfo*` | 目标派生信息，`initTargetMachineFunctionInfo`（`MachineFunction.cpp:249-253`）经 `Target.createMachineFunctionInfo` 工厂创建 |
| `FrameInfo` | `MachineFrameInfo*` | 栈对象表（`MachineFunction.cpp:206-208`，含栈对齐策略） |
| `ConstantPool` / `JumpTableInfo` | `MachineConstantPool*` / `MachineJumpTableInfo*` | 常量池、跳转表 |
| `Section` | `MCSection*` | 函数落入的代码段 |
| `MBBNumbering` | `std::vector<MachineBasicBlock*>` | 块号 0..n-1 的登记表；`addToMBBNumbering`（`:930`）在块入链时自动编号 |
| `Allocator` | `BumpPtrAllocator` | 所有 MI/MBB/操作数数组的唯一内存来源 |
| `InstructionRecycler` / `OperandRecycler` / `BasicBlockRecycler` | `Recycler`/`ArrayRecycler` | 复用已释放的 MI、操作数数组、MBB（`:191-197`） |
| `BasicBlocks` | `ilist<MachineBasicBlock>` | 块的双向侵入式链表（`:200-201`），`ilist_callback_traits` 断言"MBB 永不跨函数搬移"（`:81-89`） |
| `Properties` | `MachineFunctionProperties` | 状态位集（`:226`） |
| `PSVManager` | `PseudoSourceValueManager` | `MachineMemOperand` 用的伪源值（栈/常量池/GOT…） |

**指令分配器语义**（核实过实现）：

- `CreateMachineInstr(MCID, DL, NoImplicit=false)`（`MachineFunction.h:945`；
  实现 `MachineFunction.cpp:464-469`）：placement-new 到 `InstructionRecycler` 上，
  构造时按 `NoImplicit` 决定是否补 MCID 的隐式 def/use 操作数。
- `CloneMachineInstr(Orig)`（`:955`；实现 `:474-477`）：逐字段复制，不复制 parent/prev/next，
  不做目标特化调整（那样要用 `TargetInstrInfo::duplicate`）。
- `deleteMachineInstr(MI)`（`:968`；实现 `:509-529`）：**析构函数被禁用**——
  `MachineInstr.h:384` 写着 `~MachineInstr() = delete`，注释明确"Use
  MachineFunction::DeleteMachineInstr() instead"。释放分两步回收：先 `deallocateOperandArray`
  归还操作数数组，再 `InstructionRecycler.Deallocate` 归还 MI 本体；`~MachineFunction`
  批量清池时不调用任何 MI 析构（`MachineFunction.cpp:286-291`）。
- `CreateMachineBasicBlock`/`deleteMachineBasicBlock`（`:973-978`；实现 `:533-555`）：
  删除前若函数有 `JumpTableInfo` 先 `RemoveMBBFromJumpTables` 清引用。
- `MachineFunction::reset() = clear() + init()`（`:559-562`）：`MachineFunctionAnalysis`
  失效后可整体重建而不重开对象。

**Delegate 与一致性**：`MachineFunction::Delegate`（`:348-361`）定义
`MF_HandleInsertion`/`MF_HandleRemoval`/`MF_HandleChangeDesc` 回调；MI 的链表 traits 在
指令插入/移出块时通知它（`MachineFunction.cpp:175-190`），`MachineRegisterInfo` 由此自动
挂/摘寄存器操作数的 use 链——pass 层不需要手动"挂链"。

### 2.3 `MachineFunctionProperties`

属性枚举（`MachineFunctionProperties.h:72-86`）：`IsSSA`、`NoPHIs`、`TracksLiveness`、
`NoVRegs`、`FailedISel`、`Legalized`、`RegBankSelected`、`Selected`、`TiedOpsRewritten`、
`FailsVerification`、`FailedRegAlloc`、`TracksDebugUserValues`。

| API | 语义 | 行号 |
|---|---|---|
| `set/reset/has(P)` / `PPACCESSORS` 宏生成的 `setIsSSA()` 等 | 位操作 | `:88-119` |
| `resetToInitial()` | 清全部后恢复基线：`setIsSSA()` + `setTracksLiveness()` | `:127-133` |
| `verifyRequiredProperties(V)` | `(P \| ~V).all()`：V 中要求的每一位本集都须有 | `:147-149` |

属性在三个层面生效：

1. **初始**：`MachineFunction::init()` 置 `IsSSA` + `TracksLiveness`（`MachineFunction.cpp:194-195`）。
2. **pass 声明**：`MachineFunctionPass` 派生类覆写 `getRequiredProperties()` /
  `getSetProperties()` / `getClearedProperties()`（`MachineFunctionPass.h:57-65`）；
  legacy 执行路径在 `MachineFunctionPass.cpp:63-73` 里断言 required 满足、
  运行前先 `reset(ClearedProperties)`（`:87`）。
3. **pass 间跳过**：典型例子是 RA 之后 `NoVRegs` 为真，多个后端 pass（`FuncletLayout`、
  `PostRAScheduler` 等）检查 `hasNoVRegs()` 提前返回；`TargetPassConfig.cpp:461-472` 对
  保留 vreg 的目标直接 `disablePass(...)` 这些 pass。

### 2.4 `MachineBasicBlock`

**存储布局**（`MachineBasicBlock.h:136-169`）：

```
const BasicBlock *BB;        // 对应 IR 块，可为 null（纯机器块）
int Number;                  // 函数内编号，MIR 打印为 bb.<N>
MachineFunction *xParent;    // 反向指针
Instructions Insts;          // ilist<MachineInstr, ilist_sentinel_tracking<true>>
SmallVector<MBB*, 4> Predecessors;   // CFG 显式侧
SmallVector<MBB*, 2> Successors;
std::vector<BranchProbability> Probs; // 与 Successors 平行；可整体不用（-O0）
LiveInVector LiveIns;        // std::vector<RegisterMaskPair>：物理寄存器+lane mask
```

- `RegisterMaskPair{ MCRegister PhysReg; LaneBitmask LaneMask; }`（`:121-134`）。
- **迭代器两套**：`instr_iterator` 是普通 ilist 迭代器，逐条走指令（包括 bundle 内成员）；
  `iterator = MachineInstrBundleIterator<MachineInstr>`（`:340`）按"完整指令/bundle"步进。
  指令级插入要用 `getFirstInstrTerminator()`（`:932`），操作级用 `getFirstTerminator()`
  （`:925`）。
- **liveout 不存储**：`liveout_iterator`（`:546-629`）现场扫描后继块的 `liveins()`
  计算得出；`livein_begin()` 前会断言 liveness 已被追踪。
- `sortUniqueLiveIns()`（`:488`）：批量 `addLiveIn` 后去重排序，这是很多 pass 写 livein 的
  标准收尾。

**CFG 操作族**（`:771-864`，全部核实）：`addSuccessor(Succ, Prob)`（对侧 `Predecessors`
自动同步）、`addSuccessorWithoutProb`、`removeSuccessor`、`replaceSuccessor(Old, New)`、
`splitSuccessor`、`copySuccessor`、`transferSuccessors(+AndUpdatePHIs)`（用于块拼接时把
后继连同 phi 入口一起搬走）、`isLayoutSuccessor`、`updateTerminator(PreviousLayoutSuccessor)`
（布局改变后重算 terminator 是否需要显式跳转）。

**指令操作族**（`:1057-1180`）：`insert(iterator, MI*)`、`erase(iterator)`、
`erase(MachineInstr*)`；`remove(I)`/`remove_instr(I)` 把指令**摘下不删**（返回 `MachineInstr*`
由调用方决定去留，对齐 LLVM IR 的 remove/erase 二分）；`splice(Where, Other, From[, To])`
跨块搬移指令段（`:1165-1180`）；块级 `moveBefore/moveAfter`（`:755-756`）只搬块、不动 CFG；
`ReplaceUsesOfBlockWith`（`:1191`）与 `replacePhiUsesWith`（`:1196`）是改 CFG 边时修正
terminator 与 phi 的成对工具。

### 2.5 `MachineInstr`

**字段**（`MachineInstr.h:140-176`，全部核实）：

| 字段 | 类型/位宽 | 说明 |
|---|---|---|
| `MCID` | `const MCInstrDesc*` | 指向目标指令表行；不拥有 |
| `Parent` | `MachineBasicBlock*` | 反向指针 |
| `Operands` | `MachineOperand*` | 由 `MF` 的 `ArrayRecycler` 分配的连续数组 |
| `NumOperands` | 24 bit | 与 `CapOperands`（容量，`uint8_t`）位域共享打包 |
| `Flags` | 32 bit | `MIFlag` 位集 |
| `AsmPrinterFlags` | 8 bit | 仅给 AsmPrinter 的注释提示，非语义（`:162-165`） |
| `Opcode` | `uint32_t` | 从 MCID 缓存 |
| `DebugInstrNum` / `SlotIndexHandle` | `unsigned` | 调试引用与 SlotIndexes 的编号 |

`MIFlag`（`:88-133`）最重要的成员：`FrameSetup`/`FrameDestroy`（PEI 标记 prologue/epilogue
指令，`MachineBasicBlock` 的 `CallFrameSize` 注释也说明 call frame 伪指令由 PEI 统一处理）、
`BundledPred`/`BundledSucc`（bundle 的前后邻接标志）、fast-math 系列转发自 IR、
`Unpredictable`（不可预测条件转移）。

**操作数增删改**（实现核实于 `MachineInstr.cpp`）：

- `addOperand(MF, Op)`（`MachineInstr.cpp:202-290`）：非隐式操作数插到**第一个隐式寄存器
  之前**（`:224-230`）；容量不够时经 `MF.allocateOperandArray` 重分配并搬移旧数组（寄存器
  操作数经 `MRI->moveOperands` 保持链一致，`:189-196`）；寄存器操作数落位后
  `MRI->addRegOperandToUseList`（`:264-271`），再按 MCID 自动 tie（`getOperandConstraint(OpNo,
  MCOI::TIED_TO)`，`:276-281`）和标 early-clobber（`:282-284`）——**tied/early-clobber 不是
  手抄的，是描述符驱动的**。`setDesc` 会经 `MF->handleChangeDesc` 通知 delegate（`:141-146`）；
  `removeOperand`（`:292+`）先解 tie 再收缩。
- `moveBefore(MovePos)`（`MachineInstr.cpp:148-150`）：一行实现——
  `MovePos->getParent()->splice(MovePos, getParent(), getIterator())`，同时经
  `removeRegOperandsFromUseLists`/`addRegOperandsToUseLists`（`:167-177`）在链上搬节点
  （splice traits 回调完成）。
- 删除三兄弟（`MachineInstr.h:1332-1350`）：`eraseFromParent()`（删并返回下一迭代器）、
  `removeFromParent()`（摘下返回）、`removeFromBundle()`（仅从 bundle 摘除）。
- `isIdenticalTo(Other, Check=CheckDefs)`（`:1318`；`MachineOperand.cpp:340`）：
  逐操作数用 `MachineOperand::isIdenticalTo` 比较；**liveness 修饰位（dead/undef/kill）
  不参与同一性**（`:1315-1317` 注释），故 MachineCSE 等可直接用它判等价。

**memoperands**：`memoperands()`（`:807`）返回 `ArrayRef<MachineMemOperand*>`，本体存于
`ExtraInfo`（`:184-194`，`TrailingObjects`：MMOs、pre/post 指令符号、HeapAllocMarker、
CFIType 等）。空数组表示"无内存信息"而非"确定不访问内存"（`:822-824` 注释）。

**dump/print**：`print(OS, IsStandalone, …)`（`:1906-1917`）、`dump()`。打印形态即 MIR 语法：
`%0:gr32 = ADD32rr %1:gr32(tied-def 0), $eax, implicit-def dead $eflags`。

### 2.6 `MachineOperand`

**21 种类型**（`MachineOperandType` 枚举，`MachineOperand.h:51-75`，以本地树为准逐项列出）：

| 类型 | 有效负载 | bcc 对应 |
|---|---|---|
| `MO_Register` | `SmallContents.RegNo`（vreg id 或 physreg 编号）+ subreg + 修饰位 | `MIOperandKind::kVReg/kPReg` |
| `MO_Immediate` | `int64_t ImmVal` | `kImm` |
| `MO_MachineBasicBlock` | `MachineBasicBlock* MBB` | `kBlock` |
| `MO_FrameIndex` | 帧索引 int | `kFI` |
| `MO_ConstantPoolIndex` / `MO_ExternalSymbol` / `MO_GlobalAddress` | 常量池索引 / `const char*` 符号名 / `const GlobalValue*` + offset + target flags | `kGlobal`（bcc 无常量池段概念，全局符号与外部符号统一承载） |
| `MO_BlockAddress` | `const BlockAddress*` | `kBlock` |
| `MO_RegisterMask` | `const uint32_t* RegMask` | `kRegMask`（call 的保留集） |
| `MO_MCSymbol` | `MCSymbol*` | `as::Symbol*` |
| `MO_CImmediate` / `MO_FPImmediate` | >64 位整数 `ConstantInt*` / 浮点 `ConstantFP*` | 不引入（x86-64 浮点立即数走内存加载） |
| `MO_TargetIndex` / `MO_JumpTableIndex` / `MO_RegisterLiveOut` | 目标索引+offset / 跳转表索引 / 块出口活值掩码 | 不引入（switch 用比较链降低；liveout 由后继 liveins 推导） |
| `MO_Metadata` / `MO_MCSymbol` 之外的调试/泛型类 | `MO_CFIIndex`、`MO_IntrinsicID`、`MO_Predicate`、`MO_ShuffleMask`、`MO_DbgInstrRef`、`MO_LaneMask` | 不引入（无 CFI/内联函数/GlobalISel/调试信息范围） |

**位域修饰位**（`MachineOperand.h:80-157`）：`OpKind:8`、`SubReg_TargetFlags:12`（寄存器
操作数里是 subreg 序号，其余类型承载 target flags）、`TiedTo:4`、`IsDef:1`、`IsImp:1`、
`IsDeadOrKill:1`（use 侧 = kill"最后一个使用"；def 侧 = dead"def 后无人使用"）、
`IsRenamable:1`、`IsUndef:1`、`IsInternalRead:1`、`IsEarlyClobber:1`、`IsDebug:1`。

**def–use 链是操作数本体**：`Contents` 联合体（`:172-197`）里 `MO_Register` 分支是
`struct { MachineOperand *Prev; MachineOperand *Next; } Reg;`——寄存器操作数同时是
`MachineRegisterInfo` 双向链表上的节点，链头存于 MRI（vreg 在 `VRegInfo[].second`，
physreg 在 `PhysRegUseDefLists[]`，`MachineRegisterInfo.h:130-146`）。这就是 MIR 与
bcc IR `Use`（`include/bcc/ir/use.hh`）的同构点：**操作数槽位即链节点**。

谓词（均核实）：`isReg/isImm/isFI/isCPI/isGlobal/isBlockAddress/isRegMask`、
`isDef/isUse/isImplicit/isKill/isDead/isUndef/isEarlyClobber/isRenamable`
（`MachineOperand.h:374-478`）、`readsReg()`（`:476-478`：use 或带 subreg 且非 undef/internal-read
才算真读）、静态 `clobbersPhysReg(RegMask, PhysReg)`（`:657-661`）、`isIdenticalTo`
（`:774`）。

### 2.7 `MCInstrDesc`：目标指令表的一行

`MCInstrDesc.h:201-218` 的字段：`Opcode`、`NumOperands`、`NumDefs`、`Size`（编码字节数，
未知为 0）、`SchedClass`、`NumImplicitUses`、`NumImplicitDefs`、`OpInfoOffset`、
`ImplicitOffset`、`Flags`（`uint64_t`）、`TSFlags`（目标私有）。

- **MCID 标志位**（`MCID::Flag`，`:151-193`，本地树实值）：`PreISelOpcode`、`Variadic`、
  `HasOptionalDef`、`Pseudo`、`Meta`、`Return`、`EHScopeReturn`、`Call`、`Barrier`、
  `Terminator`、`Branch`、`IndirectBranch`、`Compare`、`MoveImm`、`MoveReg`、`Bitcast`、
  `Select`、`DelaySlot`、`FoldableAsLoad`、`MayLoad`、`MayStore`、`MayRaiseFPException`、
  `Predicable`、`NotDuplicable`、`UnmodeledSideEffects`、`Commutable`、`ConvertibleTo3Addr`、
  `UsesCustomInserter`、`HasPostISelHook`、`Rematerializable`、`CheapAsAMove`、
  `ExtraSrcRegAllocReq`、`ExtraDefRegAllocReq`、`RegSequence`、`ExtractSubreg`、
  `InsertSubreg`、`Convergent`、`Add`、`Trap`、`VariadicOpsAreDefs`、`Authenticated`。
  常用谓词是这些位的包装：`isCall/isReturn/isTerminator/isBranch/isBarrier/mayLoad/mayStore/`
  `isVariadic/isPseudo/isCommutable` 等（`:264-448`）。注意"不可预测控制流"在 LLVM 里不是
  MCID 谓词而是 `MachineInstr::MIFlag::Unpredictable`（`MachineInstr.h:121`）。
- **操作数描述** `MCOperandInfo`（`:88-140`）：`RegClass`（寄存器类枚举）、`Flags`
  （`LookupRegClassByHwMode/Predicate/OptionalDef/BranchTarget`）、`OperandType`
  （IMMEDIATE/REGISTER/MEMORY/PCREL/generic…）、`Constraints`（16 位：低 3 位标记约束存在，
  高位编码值）。
- **约束**：`getOperandConstraint(OpNum, Constraint)`（`:222-230`）返回约束值或 -1；
  约束枚举 `MCOI::OperandConstraint` 只有 `TIED_TO` 与 `EARLY_CLOBBER`（`:36-39`），
  `MCOI_TIED_TO(op)` 宏（`:42-43`）把"绑定到第 op 个操作数"编进一个 16 位字。
- **隐式表**：`implicit_uses()`/`implicit_defs()`（`:569-587`）从 `this + Opcode + 1`
  这个**自引用表布局**切出 `NumImplicitUses/NumImplicitDefs` 个 `MCPhysReg`——描述符、
  操作数信息、隐式寄存器表同属一张大表，靠指针算术互查（`operands()` 同理，`:242-245`）。
  注释给出经典例子：x86 `adc` 隐式读 EFLAGS，div 隐式写 EAX/EDX/EFLAGS。

### 2.8 `MachineRegisterInfo`

| 组成 | 位置 | 说明 |
|---|---|---|
| `VRegInfo` | `MachineRegisterInfo.h:85-91` | `IndexedMap<pair<RegClassOrRegBank, MachineOperand*>, VirtReg2IndexFunctor>`：每个 vreg 的寄存器类 + def–use 链头 |
| `PhysRegUseDefLists` | `:132` | 物理寄存器的链头数组 |
| `LiveIns` | `:172` | 函数级 livein（参数寄存器 → vreg 配对） |
| `RegAllocHints` / `AntiHintRegs` | `:124-128,116-120` | RA 提示 |
| `UsedPhysRegMask` / `ReservedRegs` | `:156-162` | call clobber 汇总 / 保留寄存器 |
| `VRegToType` | `:164-166` | generic vreg 的 LLT（GlobalISel） |

- **vreg 编号空间**：vreg 与 physreg 同一 `Register` 值域，`isVirtual()` 用符号位区分；
  `createVirtualRegister(RC)`（`:800`）追加，`getNumVirtRegs()`（`:853`）= `VRegInfo.size()`。
- **def–use 遍历**：迭代器模板 `defusechain_iterator<ReturnUses, ReturnDefs, SkipDebug,
  ByOperand, ByInstr>`（`:1151+`；具体化名单见 `:326-620`）——`reg_operands(Reg)`
  （全部 def+use）、`def_operands(Reg)`、`use_operands(Reg)`、`use_nodbg_operands(Reg)`、
  以及指令级 `def_instructions`/`use_instructions`。查询：`reg_empty`/`def_empty`/
  `use_empty`（`:369-550`）。
- **SSA 查询**：`getVRegDef(Reg)`（`MachineRegisterInfo.cpp:442-452`）取链上第一个 def 并
  断言唯一；`getUniqueVRegDef`（`:455+`）不假设 SSA，找到唯一 def 才返回。
- **与 Properties 联动**：`isSSA()`/`leaveSSA()`/`tracksLiveness()` 直通
  `MF->getProperties()`（`:215-234`）——MRI 不保存自己的状态位。

### 2.9 `MachineFrameInfo` / `MachineMemOperand` / `MachineModuleInfo`

| 类 | 关键接口（核实） | 要点 |
|---|---|---|
| `MachineFrameInfo` | `CreateStackObject(Size, Align, IsSpill, …)`（`MachineFrameInfo.h:838`）、`CreateFixedObject`（`:730`）、`getObjectOffset/setObjectOffset`（`:560,594`）、`getObjectIndexBegin()`（`:430`，= `-NumFixedObjects`，固定对象用负索引）、`estimateStackSize`（`:625`）、`MaxCallFrameSize`（`:301,705`）、`getCalleeSavedInfo`（`:862`）、`hasVarSizedObjects`（`:378`） | 对象创建即得索引；**偏移不在此定**——PEI 才填；分配顺序决定栈布局 |
| `MachineMemOperand` | 构造 `(MachinePointerInfo, Flags, Size, Align, …)`（`MachineMemOperand.h:207-213`）；`Flags`：`MOLoad/MOStore`（`:148-150`）；工厂是 `MF.getMachineMemOperand(...)`（`MachineFunction.h:983-1058`，池上分配） | 别名信息随指令走：pass 副本合并时用 `cloneMemRefs`/`cloneMergedMemRefs`（`MachineInstr.cpp:420,456`） |
| `MachineModuleInfo` | 拥有全局 `MCContext`；`DenseMap<const Function*, unique_ptr<MachineFunction>> MachineFunctions`（`MachineModuleInfo.h:106`）；`getOrCreateMachineFunction(F)`（`:148`；实现 `MachineModuleInfo.cpp:77`）、`deleteMachineFunctionFor`（`:106`） | legacy 包一层 `MachineModuleInfoWrapperPass : ImmutablePass`（`:193-198`）；新 PM 用 `MachineModuleAnalysis` + `MachineFunctionAnalysis`（`MachineFunctionAnalysis.cpp:36-52`：`make_unique<MachineFunction>(F, *TM, STI, MMI.getContext(), …)`） |

### 2.10 伪指令与目标扩展点

**目标无关伪指令**（`llvm/include/llvm/Support/TargetOpcodes.def`，`HANDLE_TARGET_OPCODE`
条目核实：`PHI`:29、`INLINEASM`:30、`CFI_INSTRUCTION`:32、`EH_LABEL`:33、`KILL`:40、
`EXTRACT_SUBREG`:46、`INSERT_SUBREG`:54、`IMPLICIT_DEF`:59、`INIT_UNDEF`:64、`FREEZE`:68、
`SUBREG_TO_REG`:78、`COPY_TO_REGCLASS`:86、`REG_SEQUENCE`:117、`COPY`:121、`BUNDLE`:132、
`LIFETIME_START/END`:135-136；generic `G_*` 从 `G_ADD`:271 起为 GlobalISel 专用）。
`TargetOpcodes.h` 用 def 文件生成 `TargetOpcode` 枚举并给出 `isPreISelGenericOpcode`
判别（`TargetOpcodes.h:30-33`）。

B0–B3 阶段 bcc 真正需要的子集：

| 伪指令 | 语义 | 何时被消费 |
|---|---|---|
| `PHI` | 块入口的值合并 | `PHIElimination`（B3）删除 |
| `COPY` | 寄存器复制；参数进入、tie 改写、RA 结果都以它表示 | RA 后经 `ExpandPostRAPseudos` → `TargetInstrInfo::lowerCopy`（x86 无操作，`COPY` 直通 AsmPrinter） |
| `IMPLICIT_DEF` | 无定义的值（未初始化） | `ProcessImplicitDefs`/`InitUndef`（B3）消化 |
| `REG_SEQUENCE` | 多 subreg 拼装一个寄存器 | RA 阶段展开 |
| `SUBREG_TO_REG` / `EXTRACT_SUBREG` / `INSERT_SUBREG` | subreg 拼装/抽取 | `ExpandPostRAPseudos.cpp:122-160`：`SUBREG_TO_REG` → `LowerSubregToReg`（转 `KILL` 或 `copyPhysReg`），`FREEZE`/`COPY` → `TII->lowerCopy` |

**后 RA 扩展链**：`ExpandPostRAPseudos`（`llvm/lib/CodeGen/ExpandPostRAPseudos.cpp`）先给目标
机会 `TII->expandPostRAPseudo(MI)`（`:134-140`），再展开标准伪指令；x86 目标伪指令
（`RET`、`TCRETURN*`、`EH_RETURN*` 等）由 `X86ExpandPseudo.cpp` 处理——
`X86ExpandPseudoImpl::expandMI`（`X86ExpandPseudo.cpp:268` 起）把 `X86::RET`
（`:427-452`）按 `StackAdj` 展开成 `RET64`/`RETI64 imm`，把 `TCRETURN*`（`:277-288`）
改写成 `JMP` + 栈调整。**该 pass 位于 `addMachinePasses` 的 `ExpandPostRAPseudosID` 处
（`TargetPassConfig.cpp:1052`），早于 AsmPrinter**；另一批伪指令（`FRAME_SETUP` 标记的
prologue 等）则在 MC 层下沉（见 `../mc-layer/`）。

**目标每函数信息**：`X86MachineFunctionInfo : MachineFunctionInfo`
（`X86MachineFunctionInfo.h:71`）持有 `ForceFramePointer`、`CalleeSavedFrameSize`、
`ReturnAddrIndex`、`SRetReturnReg`、`GlobalBaseReg`、`VarArgsFrameIndex`/`RegSaveFrameIndex`
（varargs 寄存器保存区）、`ArgumentStackSize` 等（`:73-147`）；yaml 侧另有
`yaml::X86MachineFunctionInfo`（`:48-66`）供 `.mir` 序列化。bcc 对应物是
`mi::X86FunctionInfo`（§4.4），M4 只需要其中三个字段级的子集。

### 2.11 MIR 文本格式与单 pass 可运行

- **打印**：`MachineFunction::print`（`MachineFunction.h:816`）→ `MIRPrinter.cpp`
  把 `MF` 转 `yaml::MachineFunction`（`MIRPrinter.cpp:184-192`）再由 yaml::Output 写出。
  `MachineFunctionPrinterPass`（legacy `MachineFunctionPrinterPass.cpp:53-93`，注册名
  `machine-instr-printer`）在 `TargetPassConfig::addPrintPass`（`TargetPassConfig.cpp:648-651`，
  受 `-print-after-isel` 控制）与 `MachineFunctionPass::createPrinterPass`
  （`MachineFunctionPass.cpp:47-50`）接入。
- **读取**：`MIRParser.cpp:51` 的 `MIRParserImpl` 分两步——`parseIRModule`（`:96,256`）解析
  文件头部的嵌入 LLVM IR 段，`parseMachineFunctions(M, MMI)`（`:295,1376`）逐函数调用
  `MIParser`（`MIParser.cpp:400`，词法层 `MILexer.cpp`）重建 MBB/MI/操作数，vreg 名与
  块号经 slot 表回填。
- **形态**（真实测试文件 `llvm/test/CodeGen/MIR/X86/basic-block-liveins.mir`）：

```yaml
---
name: test
body: |
  bb.0.body:
    liveins: $edi, $esi

    $eax = LEA64_32r killed $rdi, 1, killed $rsi, 0, _
    RET64 $eax
...
```

  第一段 `--- |` 是嵌入 IR（供 `parseIRModule`），第二段起每函数一个 yaml 文档；
  vreg 打成 `%0:gr32`，physreg 打成 `$eax`，修饰位后缀 `<undef>/<kill>/<dead>/tied-def 0/
  implicit-def` 与 `MachineOperand` 位域一一对应。

- **单 pass 驱动**：`llc -run-pass=<name>`（`llc.cpp:255-258` 定义，仅 `.mir` 输入可用，
  `llc.cpp:808-810` 检查）在 `addPass`（`llc.cpp:475-500`）里按名字从 legacy
  `PassRegistry` 取 ctor、包裹 `TPC.addMachinePrePasses()` / `addMachinePostPasses(Banner)`
  （后者挂 verifier）后 `PM.add(P)`；`-run-pass=none` 则不跑任何 pass（典型 golden 测试
  开头，如上例第 1 行 `# RUN: llc -mtriple=x86_64 -run-pass none`）。配合
  `-stop-before=<pass>` / `-start-after=<pass>`（24.x 中这组选项由
  `llvm/lib/CodeGen/CodeGenOptions.td:747-757` 生成，语义在
  `TargetPassConfig.cpp:84-87` 命名常量与 `addPass` 的 start/stop 计数 `:576-616` 实现）可
  截取真实管线任意两点之间的 MIR。

### 2.12 管线位置

数据模型不执行任何变换，但它的生命周期边界由管线决定（详见
`machine-pass-pipeline.md` §2）：`MachineFunctionAnalysis::run` 创建
（`MachineFunctionAnalysis.cpp:36-52`），`MachineModuleInfoWrapperPass` 持有缓存（legacy），
`CodeGenTargetMachineImpl::addPassesToEmitFile` 末尾的
`createFreeMachineFunctionPass()` 释放（`CodeGenTargetMachineImpl.cpp:245`）。
`MachineFunctionAnalysis::Result::invalidate`（`MachineFunctionAnalysis.cpp:28-34`）几乎从不
失效——显式 `FreeMachineFunctionPass`（`MachineFunctionAnalysis.h:49-53`）才是释放点。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

| 事实 | 位置 |
|---|---|
| 仓库内无任何机器 IR、机器 pass、寄存器分配、帧处理实现 | 全树（`src/` 仅 `as/ codegen/ ir/ lex/ pp/`） |
| 后端全部委托外部 `llc`：`ir::Module` 经 `IRPrinter` 打成 `.ll` 文本，人工喂给 `llc` 离线对照；无进程内/进程外自动调用 | `src/codegen/codegen_module.cc:9-27`（`EmitTranslationUnit` 止于 `ir::Module`） |
| 已有 MC 级编码/目标层：`Lexer`/`Parser`/`Encoder::Encode(mnemonic, ops, loc)` 单入口（ModRM/SIB/REX/立即数，记录 `Fixup`）、`MCContext`（section 池 + `SymbolTable` + `RelaxBranches()`）、`Section`/`Fixup`/`Symbol`/`RelType`/`ElfWriter` | `src/as/encoder.cc`（~860 行）、`include/bcc/as/encoder.hh:19-28`、`include/bcc/as/mccontext.hh:20-47`、`include/bcc/as/section.hh:23-124`、`src/as/elf_writer.cc` |
| 物理寄存器模型已有：`RegClass`（kGpr8/8h/16/32/64/kRip）+ `Reg{cls, num}`（0..15，REX 扩展位） | `include/bcc/as/register.hh:10-46` |
| IR 层 use 链 + RAUW 已落地（操作数槽位即链节点） | `include/bcc/ir/use.hh:21-45`、`src/ir/value.cc:23-61`、commit `5962468` |
| `Encoder` 从解析后的文本操作数直接编码；没有共享的内存指令表示 | `include/bcc/as/encoder.hh:13-28`（`Encode` 吃 `std::span<const Operand>`） |
| 无 .mir 序列化、无 golden MIR 测试；`tests/unittest/as/` 以 llvm-mc 金字节对照 | `tests/unittest/as/assembler_test.cc` |

结论：**M3 里程碑（机器 IR 层 + 原生指令选择）缺的正是本篇的 `include/bcc/mi/` 一层**；
`as/` 证明了编码端就绪，IR 层证明了 def–use 基建就绪，中间的表示层是空白。

### 3.2 与 LLVM 的取舍

| 决定 | 选择 | 理由 |
|---|---|---|
| 内存策略 | `std::unique_ptr` 归属链（MF 拥有 MBB，MBB 拥有 MI，MI 拥有操作数 vector），**不做** BumpPtrAllocator/Recycler | bcc 编译器一次性进程、函数数量小；所有权显式比池化快省心。保留 `MachineFunction::CreateMachineInstr` 形式的工厂入口，将来换池化不动调用方 |
| MI 析构 | 允许析构（不像 LLVM 禁掉 `~MachineInstr`） | 依赖 `unique_ptr` 管理后析构必须存在；"删除只走 `erase()`"由约定保证 |
| 操作数存储 | `std::vector<MIOperand>`，定长指令构造即 `reserve(desc->num_operands)` | LLVM 用 ArrayRecycler 是为配合分配器；vector 对定长指令零 realloc。变长指令（call 带寄存器掩码、`VASTART_SAVE_XMM_REGS` 类）允许 `AddOperand` |
| def–use 链 | 保留 LLVM 形态：寄存器操作数内嵌 `prev/next`，链头在 `MachineRegisterInfo`；`MachineInstr` 增删/移动时由 `MachineFunction` 的回调自动摘挂 | RA（B3）要 O(1) 遍历 vreg 的全部 def/use；与 `ir::Use`（`include/bcc/ir/use.hh`）同构，团队已有心智模型 |
| 描述符 | `MCIDesc` 静态表（`src/mi/instr_info.cc` 生成数组），含 `latency/ports` 列 | LLVM 由 TableGen 生成；bcc 用手写表 + 后续脚本从 `X86InstrInfo.td` 抽取校验（见 `../instruction-selection/tablegen-target-description.md`）。`latency/ports` 供 M6 调度用（B2） |
| 操作数种类 | 21 → 9 种（kVReg/kPReg/kImm/kFI/kGlobal/kBlock/kRegMask/kSymbol/kNone） | C 子集编译器用不到 CImmediate/FPImmediate/CFI/Metadata/IntrinsicID/Predicate/ShuffleMask/TargetIndex/JumpTableIndex |
| subreg | 保留位域与 `kVReg.subreg`，但 B0–B3 只用 32↔64 两个 subreg 序号（`sub_e`/`sub_r`） | x86-64 上 `movslq`/8 位部分写才需要；完整 subreg 图留给 B3+ |
| CFG 冗余 | 与 LLVM 相同：terminator 操作数 + 显式 pred/succ 双轨 | 块布局、PEI、RA 都依赖显式侧；同步由 API 集中保证 |
| liveout | 不存储，与 LLVM 相同按需从后继 liveins 推 | 一致性成本高、使用者少 |
| MMO | `MIOperand` 不携带，改为可选的 `MachineInstr::memops()` 小 vector | 供 B5 窥孔判"该 store 是死 store"（指向帧对象才可删） |
| 属性位集 | 复刻 `MachineFunctionProperties` 的 6 个子集：`IsSSA/NoPHIs/TracksLiveness/NoVRegs/FrameFinalized/Emitted` | `required` 断言 + `cleared` 重置是防 pass 误用的护栏，价值高；GlobalISel 专属位不引入 |
| MIR 文本 | 自有语法（对齐 MI 打印），yaml 不引入 | 语法模仿 LLVM（便于 diff 阅读），但去掉 yaml 依赖；解析器只服务测试 |
| 调试信息 | 完全不建模（无 `DebugLoc`） | bcc 无 -g 范围；字段预留 `unsigned line` 即可 |

### 3.3 算法流程与难点

**流程（M3 落地顺序）**：

1. `MCIDesc` 静态表：从 ~100 条 x86-64 指令开始（名称沿用 LLVM 的 `ADD64rr` 风格以便对照
   `X86InstrInfo.td`），每行含操作数形状、tie 约束、隐式 EFLAGS 读写、编码提示。
2. `MIOperand` + `MachineInstr` + `MachineBasicBlock` + `MachineFunction` + `MachineRegisterInfo`
   五个核心类型落地，`MachineFunction::CreateMachineInstr`/`CreateMachineBasicBlock` 工厂
   + 删除回调（挂链/摘链）。
3. 打印器（`MIRPrinter` lite）与验证器 lite（见 §7），输出形态对齐 LLVM 的 `.mir`。
4. `Encoder::EncodeMI(MachineInstr&, as::Section&)` 桥接（规划：`src/as/encoder.cc` 新增重载），
   M3 只服务"选完即编码"的直通路径，不进管线。
5. M4 起接入 `machine-pass-pipeline.md` 定义的 pass 管线。

**难点清单**：

| 难点 | 说明 | 化解 |
|---|---|---|
| EFLAGS 建模 | 比较指令隐式 def `$eflags`，条件指令隐式 use；写错即静默错码 | MCID 隐式表 + MRI physreg 链让 RA 看到 flags 生命周期；B5 窥孔在 flags 间改写需 `FlagsMayBeDead` 检查 |
| tied-def | x86 二地址：`%0 = ADD32rr %0(tied-def 0), %1`；PHIElim/TwoAddress 之前是纯 SSA | MCID `tied_mask` 驱动 `AddOperand` 自动 tie（对齐 `MachineInstr.cpp:276-284`） |
| 寄存器掩码 | `call` 需要声明"除 caller-saved 外全保留" | `kRegMask` 指向 `as::` CSR 表派生的 `uint32_t[N]` 掩码，`clobbersPhysReg` 原样移植 |
| 链与删除的一致性 | MI 被删/移动时操作数若不从 MRI 摘链即悬空 | 删除回调（`MachineFunction` 的 `handleRemoval` 等价物）集中处理；debug 断言全链一致 |
| 编码双入口漂移 | `Encode(mnemonic,…)` 与 `EncodeMI(MI,…)` 可能走出不同字节 | MI 层编码复用同一 ModRM/SIB/REX 内部函数；金字节测试共享（§7.4） |

---

## 4. 数据结构与 Class API 设计

### 4.1 `include/bcc/mi/instr_desc.hh`（规划：指令描述符）

```cpp
#pragma once
#include <cstdint>
namespace bcc::mi {

enum MIFlag : uint32_t {
  kFrameSetup   = 1u << 0,   // PEI prologue 标记
  kFrameDestroy = 1u << 1,   // PEI epilogue 标记
  kNoMerge      = 1u << 15,  // branch folding 不得合并
};

enum MCIDFlag : uint64_t {
  kPseudo = 1ull << 0, kReturn = 1ull << 1, kCall = 1ull << 2,
  kBarrier = 1ull << 3, kTerminator = 1ull << 4, kBranch = 1ull << 5,
  kIndirectBranch = 1ull << 6, kCompare = 1ull << 7, kMoveReg = 1ull << 8,
  kMayLoad = 1ull << 9, kMayStore = 1ull << 10, kUnmodeledSideEffects = 1ull << 11,
  kCommutable = 1ull << 12, kRematerializable = 1ull << 13, kCheapAsAMove = 1ull << 14,
  kIsCopy = 1ull << 15,      // TargetOpcode::COPY 的等位
};

/// 操作数约束（llvm::MCOI::OperandConstraint 的子集）。
enum MIOperandConstraint : uint8_t { kNotTied = 0xff, kTiedTo0 = 0, kTiedTo1 = 1, /*…*/
                                      kEarlyClobber = 0x80 };

/// 目标指令表中一行（llvm::MCInstrDesc, MCInstrDesc.h:201 的压缩版）。
struct MCIDesc {
  const char* name;          // "ADD64rr" — 与 LLVM 同名便于对照 X86InstrInfo.td
  uint16_t opcode;           // 表内行号即 opcode
  uint8_t  num_operands;     // 显式操作数（变长指令为基线数）
  uint8_t  num_defs;         // 前 num_defs 个是 def
  uint16_t tied_mask;        // bit i 置位 → 操作数 i 与某 def tied（值为约束序号）
  uint32_t mcid_flags;       // MCIDFlag 位集
  uint8_t  num_implicit_uses;
  uint8_t  num_implicit_defs;
  const uint16_t* implicit_regs;   // as::Reg 编号表（如 $eflags = 16）
  uint8_t  latency;          // 机器模型列：吞吐延迟（B2 调度用）
  uint8_t  ports;            // 机器模型列：端口位图（B2 调度用）
  uint8_t  enc_class;        // 编码提示 → Encoder::EncodeMI 分派（M3）

  bool IsPseudo() const noexcept { return mcid_flags & kPseudo; }
  bool IsCall() const noexcept { return mcid_flags & kCall; }
  bool MayLoad() const noexcept { return mcid_flags & kMayLoad; }
  bool MayStore() const noexcept { return mcid_flags & kMayStore; }
  bool IsTerminator() const noexcept { return mcid_flags & kTerminator; }
  /// 第 i 个显式操作数的 tie 约束（-1 表示无）；对齐
  /// MCInstrDesc::getOperandConstraint（MCInstrDesc.h:222-230）。
  int GetOperandConstraint(unsigned i) const;
  bool HasImplicitUse(uint16_t reg) const noexcept;
  bool HasImplicitDef(uint16_t reg) const noexcept;
};

/// 唯一查询入口：opcode → 描述符（数组下标 O(1)）。
const MCIDesc& GetMCIDesc(uint16_t opcode);
}  // namespace bcc::mi
```

### 4.2 `include/bcc/mi/mi_operand.hh`（规划：操作数）

```cpp
#pragma once
#include <cstdint>
namespace bcc::mi {

class MachineInstr;

enum class MIOperandKind : uint8_t {
  kNone, kVReg, kPReg, kImm, kFI, kGlobal, kBlock, kRegMask, kSymbol,
};

/// 操作数修饰位（对齐 MachineOperand.h:80-157 的位域子集）。
enum MOFlag : uint32_t {
  kIsDef = 1u << 0, kIsImplicit = 1u << 1, kIsKill = 1u << 2,
  kIsDead = 1u << 3,          // def 侧：def 后无使用
  kIsUndef = 1u << 4,         // 读 dont-care
  kIsEarlyClobber = 1u << 5,  // def 在读之前写
  kIsRenamable = 1u << 6,
  kIsTied = 1u << 7,          // tied_to 给出被绑定的操作数序号
};

/// One operand slot（llvm::MachineOperand 的 flat 化）。寄存器操作数同时是
/// MachineRegisterInfo 侵入式 def–use 链的节点：prev/next 由 MRI 维护，
/// MachineInstr 增删操作数时只能经 MachineFunction 的回调触碰。
struct MIOperand {
  MIOperandKind kind = MIOperandKind::kNone;
  union {
    uint32_t reg;        // kVReg: vreg id (bit31=0)；kPReg: as::Reg 编号 (bit31=1)
    int64_t  imm;        // kImm / kFI（FI 为非负帧索引）
    uint32_t idx;        // kGlobal/kBlock/kRegMask：模块符号表/MBB/掩码表的索引
  } u = {0};
  int64_t offset = 0;    // kGlobal/kSymbol：符号偏移
  uint8_t subreg = 0;    // kVReg/kPReg：0=完整寄存器
  uint8_t tied_to = 0xff;
  uint32_t flags = 0;

  // 修饰位谓词（语义对齐 MachineOperand.h:385-478）。
  bool IsDef() const noexcept { return flags & kIsDef; }
  bool IsUse() const noexcept { return !IsDef(); }
  bool IsKill() const noexcept { return flags & kIsKill; }
  bool IsDead() const noexcept { return flags & kIsDead; }
  bool IsUndef() const noexcept { return flags & kIsUndef; }
  bool IsEarlyClobber() const noexcept { return flags & kIsEarlyClobber; }
  bool IsImplicit() const noexcept { return flags & kIsImplicit; }
  bool IsRenamable() const noexcept { return flags & kIsRenamable; }
  bool IsTied() const noexcept { return tied_to != 0xff; }
  /// 是否真实读取了前值（对齐 MachineOperand::readsReg, MachineOperand.h:476-478）。
  bool ReadsReg() const noexcept;
  /// kRegMask 专用（对齐 MachineOperand::clobbersPhysReg, MachineOperand.h:657-661）。
  static bool ClobbersPhysReg(const uint32_t* mask, uint32_t preg);
  /// 逐字段同一性；kill/dead/undef 不参与（对齐 MachineOperand::isIdenticalTo,
  /// MachineOperand.cpp:340）。
  bool IsIdenticalTo(const MIOperand& o) const;
};

}  // namespace bcc::mi
```

### 4.3 `include/bcc/mi/machine_instr.hh`（规划：指令与块）

```cpp
#pragma once
#include <list>
#include <memory>
#include <vector>
#include "bcc/mi/instr_desc.hh"
#include "bcc/mi/mi_operand.hh"

namespace bcc::mi {

class MachineBasicBlock;
class MachineFunction;
struct MemRef {                // MachineMemOperand 的极简版（MachineMemOperand.h:141）
  enum { kLoad = 1, kStore = 2 } dir;
  uint32_t fi_or_global;       // 帧索引或全局索引
  int64_t  offset;
  uint64_t size;
  uint8_t  align_log2;
};

class MachineInstr {
 public:
  const MCIDesc* desc;
  std::vector<MIOperand> operands;   // 构造时 reserve(desc->num_operands)
  uint32_t miflags = 0;              // MIFlag 位集
  unsigned line = 0;                 // 源行号（替代 DebugLoc）
  std::vector<MemRef> memops;        // 仅 load/store 指令

  uint16_t GetOpcode() const noexcept { return desc->opcode; }
  const MCIDesc& GetDesc() const noexcept { return *desc; }
  unsigned GetNumOperands() const noexcept { return operands.size(); }
  MIOperand& GetOperand(unsigned i) noexcept { return operands[i]; }
  const MIOperand& GetOperand(unsigned i) const noexcept { return operands[i]; }
  bool GetFlag(uint32_t f) const noexcept { return miflags & f; }
  void SetFlag(uint32_t f) noexcept { miflags |= f; }
  void ClearFlag(uint32_t f) noexcept { miflags &= ~f; }

  bool IsCopy() const noexcept { return GetOpcode() == kOpcodeCopy; }
  bool IsPseudo() const noexcept { return desc->IsPseudo(); }
  bool IsBundled() const noexcept;          // B0 不生成 bundle，接口预留

  /// 附加寄存器操作数（变长指令用）。经 MachineFunction 的回调挂 MRI 链、
  /// 按 desc 自动 tie/early-clobber（对齐 MachineInstr.cpp:202-290 的职责切分）。
  void AddOperand(MachineFunction& mf, MIOperand op);
  void RemoveOperand(unsigned i);
  void SetOperand(unsigned i, MIOperand op);      // 保持链一致
  void MoveBefore(MachineInstr* pos);              // = pos->parent->Splice(...)

  /// 与 LLVM isIdenticalTo(MachineInstr.h:1318) 相同语义：逐操作数
  /// MIOperand::IsIdenticalTo + opcode 相等，kill/dead/undef 不参与。
  bool IsIdenticalTo(const MachineInstr& other) const;

  // 删除三兄弟（对齐 MachineInstr.h:1332-1350）。
  void EraseFromParent();                // 从块中删除并释放
  MachineInstr* RemoveFromParent();      // 摘下，所有权移交调用方
  void SetDesc(const MCIDesc& d);        // 通知 MF 回调（对齐 MachineInstr.cpp:141-146）

 private:
  friend class MachineBasicBlock;
  friend class MachineFunction;
  MachineBasicBlock* parent_ = nullptr;
  // MRI def–use 链节点指针在 MIOperand 内（寄存器操作数），不在此处。
};

/// 目标无关伪指令 opcode（TargetOpcodes.def 子集）。
enum GenericOpcode : uint16_t {
  kOpcodePhi = 0, kOpcodeCopy, kOpcodeImplicitDef, kOpcodeRegSequence,
  kOpcodeSubregToReg, kOpcodeKill, kOpcodeExtractSubreg, kOpcodeInsertSubreg,
};

class MachineBasicBlock {
 public:
  unsigned number = 0;                              // 打印为 bb.<number>
  bcc::ir::BasicBlock* ir_bb = nullptr;             // 可空（纯机器块）
  std::list<MachineInstr> insts;                    // 指令链表；迭代即 instr_iterator
  std::vector<MachineBasicBlock*> preds;
  std::vector<MachineBasicBlock*> succs;
  struct LiveIn { uint32_t preg; uint32_t lane_mask; };   // RegisterMaskPair 等价
  std::vector<LiveIn> liveins;                      // liveout 不存储（按需推导）

  MachineFunction* GetParent() noexcept { return parent_; }
  const bcc::ir::BasicBlock* GetIrBlock() const noexcept { return ir_bb; }

  /// 指令工厂/接入点（全部经 MachineFunction 分配并挂链）。
  MachineInstr* AppendNewInstr(const MCIDesc& d);
  void InsertBefore(MachineInstr* pos, MachineInstr* mi);
  void Erase(MachineInstr* mi);                     // 删除（断言已从 MRI 摘链）
  MachineInstr* Remove(MachineInstr* mi);           // 摘下不删

  void Splice(iterator where, MachineBasicBlock* other, iterator from, iterator to);
  void MoveBefore(MachineBasicBlock* after);        // 只搬块不动 CFG

  // CFG 变换族（语义对齐 MachineBasicBlock.h:781-864）。
  void AddSuccessor(MachineBasicBlock* s);          // 双向同步
  void RemoveSuccessor(MachineBasicBlock* s);
  void ReplaceSuccessor(MachineBasicBlock* o, MachineBasicBlock* n);
  void TransferSuccessors(MachineBasicBlock* from); // 含 phi 入口修正
  void ReplaceUsesOfBlockWith(MachineBasicBlock* old, MachineBasicBlock* nu);
  void ReplacePhiUsesWith(MachineBasicBlock* old, MachineBasicBlock* nu);
  void UpdateTerminator(MachineBasicBlock* prev_layout_succ);

  void AddLiveIn(uint32_t preg, uint32_t lane_mask = ~0u);
  void SortUniqueLiveIns();
  bool IsLiveIn(uint32_t preg) const noexcept;
  bool IsLayoutSuccessor(const MachineBasicBlock* mb) const noexcept;

 private:
  friend class MachineFunction;
  MachineFunction* parent_ = nullptr;
};

}  // namespace bcc::mi
```

### 4.4 `include/bcc/mi/machine_function.hh`（规划：函数与 MRI）

```cpp
#pragma once
#include <memory>
#include <vector>
#include "bcc/mi/machine_instr.hh"

namespace bcc::mi {

class MachineFunction;

/// 目标每函数信息（X86MachineFunctionInfo, X86MachineFunctionInfo.h:71 的 M4 子集）。
struct X86FunctionInfo {
  bool force_frame_pointer = false;
  uint32_t callee_saved_frame_size = 0;
  int return_addr_index = 0;        // PEI 填（返回地址相对 rsp/rbp）
  // M5+ 预留：sret_return_reg、global_base_reg、varargs 保存区等。
};

/// 状态位集（MachineFunctionProperties.h:72-86 的子集）。
struct MFProperties {
  bool is_ssa = true;               // resetToInitial: is_ssa + tracks_liveness
  bool no_phis = false;
  bool tracks_liveness = true;
  bool no_vregs = false;            // RA 后置位；多个 pass 用它跳过
  bool frame_finalized = false;     // PEI 后置位：帧索引应绝迹
  bool VerifyRequired(const MFProperties& req) const;
};

class MachineRegisterInfo {
 public:
  struct VRegInfo {
    uint32_t reg_class = 0;         // 寄存器类 id（GR64/GR32/…）
    MIOperand* head = nullptr;      // 该 vreg 的 def–use 链头（链序：def 先于 use）
  };
  /// physreg 链头数组（长度 = as::Reg 总数 + 1 个 $eflags）。
  std::vector<MIOperand*> phys_heads;

  uint32_t CreateVReg(uint32_t reg_class);        // 返回 vreg id（递增）
  unsigned GetNumVirtRegs() const noexcept { return vregs_.size(); }
  const VRegInfo& GetVRegInfo(uint32_t v) const noexcept { return vregs_[v]; }

  // def–use 遍历（对齐 defusechain_iterator 家族，MachineRegisterInfo.h:312-620）。
  // UseIter 走 MIOperand::u.reg 内嵌的 prev/next。
  class UseIter { /* MIOperand* p_; ++p_ = p_->next_; 按 def/use 过滤 */ };
  class DefIter { /* 同上，仅 def */ };
  UseIter use_begin(uint32_t reg);   UseIter use_end();
  DefIter def_begin(uint32_t reg);   DefIter def_end();
  bool UseEmpty(uint32_t reg) const noexcept;
  bool DefEmpty(uint32_t reg) const noexcept;
  bool RegEmpty(uint32_t reg) const noexcept { return UseEmpty(reg) && DefEmpty(reg); }

  /// SSA 查询（对齐 getVRegDef, MachineRegisterInfo.cpp:442-452）：
  /// 取链头第一个 def，断言唯一。
  MachineInstr* GetVRegDef(uint32_t vreg);

  // 链维护（仅 MachineFunction 的回调可调）。
  void AddRegOperandToUseList(MIOperand* mo);
  void RemoveRegOperandFromUseList(MIOperand* mo);
  void MoveOperands(MIOperand* dst, MIOperand* src, unsigned n);  // 数组搬家时保持链

  // 函数级状态（对齐 MachineRegisterInfo.h:156-172）。
  std::vector<std::pair<uint32_t, uint32_t>> liveins;   // (physreg, vreg) 参数进入
  std::vector<uint32_t> reserved_regs;
  bool IsSSA() const noexcept;
  void LeaveSSA() noexcept;                             // 置 MFProperties::no_phis 前后配合

 private:
  friend class MachineFunction;
  std::vector<VRegInfo> vregs_;
  MachineFunction* mf_ = nullptr;
};

class MachineFunction {
 public:
  // 工厂与生命周期（对齐 MachineFunction.h:943-978；实现为 unique_ptr 归属链）。
  MachineInstr* CreateMachineInstr(const MCIDesc& d);
  MachineInstr* CloneMachineInstr(const MachineInstr* orig);
  MachineBasicBlock* CreateMachineBasicBlock(bcc::ir::BasicBlock* ir_bb = nullptr);
  void DeleteMachineInstr(MachineInstr* mi);          // 先摘链后释放
  void DeleteMachineBasicBlock(MachineBasicBlock* mb);

  bcc::ir::Function* ir_function;                     // 反向指针（只读使用）
  std::vector<std::unique_ptr<MachineBasicBlock>> blocks;  // 顺序即布局初值
  MachineRegisterInfo mri;
  MachineFrameInfoLike frame;     // 见 frame-lowering 文档；此处只保证存在
  X86FunctionInfo x86_info;
  MFProperties properties;
  unsigned function_number = 0;

  // 块编号（对齐 addToMBBNumbering, MachineFunction.h:930-941）。
  unsigned AddToMBBNumbering(MachineBasicBlock* mb);
  void RemoveFromMBBNumbering(unsigned n);

  // 链表 traits 等价物：指令进出块/移动时回调 MRI。
  void HandleInsertion(MachineInstr& mi);
  void HandleRemoval(MachineInstr& mi);

  unsigned GetInstructionCount() const noexcept;
  void Print(std::ostream& os) const;                 // MIR 文本（§6/§8）
  bool VerifyLite() const;                            // §7 的验证器

 private:
  unsigned next_mbb_number_ = 0;
  std::vector<MachineBasicBlock*> mbb_numbering_;
};

}  // namespace bcc::mi
```

### 4.5 所有权与生命周期

```
mi::MachineModule（规划，M3）
  └─(unique_ptr)──► MachineFunction ──(vector<unique_ptr>)──► MachineBasicBlock
                        │                                          └─(std::list)──► MachineInstr
                        ├─ MachineRegisterInfo（值成员）                └─(vector)──► MIOperand
                        ├─ MachineFrameInfoLike（值成员）
                        └─ X86FunctionInfo / MFProperties（值成员）
MIOperand（寄存器类）同时在 MachineRegisterInfo 的链上（非拥有边，指针由 MRI 维护）；
MCIDesc 与寄存器掩码表是进程级静态数据，任何对象都不拥有。
```

| 生命周期事件 | 动作 |
|---|---|
| 函数进入 codegen（M3：`EmitTranslationUnit` 后逐 `ir::Function`） | 构造 `MachineFunction`，`properties.resetToInitial()` 等价（is_ssa/tracks_liveness 置位） |
| 指令创建 | 只经 `MachineFunction::CreateMachineInstr`；`MachineFunction::HandleInsertion` 把寄存器操作数挂 MRI 链 |
| 指令删除/移动 | `EraseFromParent`/`MoveBefore` 内部触发 `HandleRemoval`→`AddRegOperandToUseList`；禁止裸 `list::erase` |
| 函数完成发射（B6） | `FreeMachineFunction` 等价：整体析构；debug 下先跑 `VerifyLite` |
| MMI 角色 | bcc 无模块级 MMI：`MCContext`（`as/`）在发射阶段按需构造，MachineFunction 不反向引用它（LLVM 的 `Ctx` 成员此处不需要） |

### 4.6 调用关系

```
指令选择（B1）  → MachineFunction::CreateMachineInstr / MBB::AddSuccessor / AddLiveIn
机器 pass（B2–B5）→ MI::AddOperand/SetOperand/MoveBefore/EraseFromParent
                  → MBB::Splice/ReplaceSuccessor/UpdateTerminator
                  → MRI::GetVRegDef/use_begin/def_begin/use_empty
PEI（B4）       → frame.CreateStackObject / setObjectOffset；MI::SetFlag(kFrameSetup)
发射（B6）      → Encoder::EncodeMI(mi, section)：读 desc->enc_class + operands
验证/打印      → MF::Print / MF::VerifyLite（-print-mir / -verify-machine-func）
```

### 4.7 与 LLVM 对应类逐项对照

| bcc（规划） | LLVM | 收窄/变化 |
|---|---|---|
| `MCIDesc` | `MCInstrDesc`（`MCInstrDesc.h:201`） | 自引用大表 → 平铺数组；新增 `latency/ports/enc_class`；`TSFlags` 合并为 `enc_class` |
| `MIOperand` | `MachineOperand`（`MachineOperand.h`） | 21 种 → 9 种；位域 → 显式字段；union 压平 |
| `MachineInstr` | `MachineInstr` | `ExtraInfo` 并入 `memops`/符号成员；允许析构；bundle 概念暂不落地 |
| `MachineBasicBlock` | `MachineBasicBlock`（`MachineBasicBlock.h:115`） | ilist → `std::list`；无 Probs（M6 前无概率分支）；`AnalysisNumber` 不需要 |
| `MachineFunction` | `MachineFunction`（`MachineFunction.h:146`） | 池分配 → unique_ptr；EH/CFI/调试字段全部裁掉；`Delegate` → 直接方法 |
| `MachineRegisterInfo` | `MachineRegisterInfo` | 保留 vreg 表 + 双链；hints/lane mask/generic 类型不引入 |
| `MFProperties` | `MachineFunctionProperties` | 12 → 6 位 |
| `MachineFrameInfoLike` | `MachineFrameInfo`（`MachineFrameInfo.h:112`） | 详见 `../frame-lowering/prologue-epilogue-and-stack-frame.md` |
| `MemRef` | `MachineMemOperand`（`MachineMemOperand.h:141`） | 无原子序/同步域/伪源值枚举 |
| `X86FunctionInfo` | `X86MachineFunctionInfo`（`X86MachineFunctionInfo.h:71`） | M4 只需 3 字段，随里程碑扩 |
| `mi::Print` | `MIRPrinter.cpp` + `MachineFunctionPrinterPass.cpp` | 单文件打印器，无 yaml |
| `Encoder::EncodeMI` | `MCCodeEmitter`（B6 再细化） | M3 直接复用 `as/` 编码内核 |

### 4.8 使用示例

```cpp
// 指令选择侧（B1）：把 ir::Opcode::kAdd 降为 x86 ADD32rr
mi::MachineFunction mf(ir_fn);
auto& bb = *mf.CreateMachineBasicBlock(ir_entry);

mi::MIOperand dst, a, b;
dst = mi::MIOperand::VReg(mf.mri.CreateVReg(/*GR32=*/kClassGpr32), /*subreg=*/0, kIsDef);
a   = mi::MIOperand::VReg(vreg_a, 0, 0);
b   = mi::MIOperand::VReg(vreg_b, 0, kIsKill);

mi::MachineInstr* add = mf.CreateMachineInstr(mi::GetMCIDesc(kAdd32rr));
add->operands = {dst, a, b};                       // 构造期定长填充
mf.HandleInsertion(*add);                          // 挂 MRI 链 + desc 自动 tie
bb.InsertBefore(bb.end(), add);                    // 打印：
//   %2:gr32 = ADD32rr %0:gr32, killed %1:gr32, implicit-def dead $eflags
//   （implicit-def dead $eflags 由 MCIDesc::implicit_regs 自动补，无需手写）
```

```cpp
// 机器 pass 侧（B3 的 TwoAddress 等价）：把非破坏性加法改写成 tied-def 形式
auto& mo = add->GetOperand(0);
mo.flags |= mi::kIsTied; mo.tied_to = 0;           // desc->GetOperandConstraint(0) 已给 0
add->GetOperand(1).SetReg(add->GetOperand(0).GetReg());
mf.mri.RemoveRegOperandFromUseList(&add->GetOperand(2));
mf.mri.AddRegOperandToUseList(&add->GetOperand(2));
mf.properties.is_ssa = false;                      // leaveSSA
```

```cpp
// RA 后（B3 收尾）：vreg 全部替换为 physreg，再置 no_vregs 让后 RA pass 跳过
for (auto& mb : mf.blocks)
  for (auto& mi : mb.insts)
    for (auto& mo : mi.operands)
      if (mo.kind == mi::MIOperandKind::kVReg)
        mo.kind = mi::MIOperandKind::kPReg, mo.u.reg = assignment[mo.u.reg];
mf.properties.no_vregs = true;
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/mi/instr_desc.hh` | 新增（规划） | `MCIDesc`、标志、约束 |
| `include/bcc/mi/mi_operand.hh` | 新增（规划） | `MIOperand`、修饰位 |
| `include/bcc/mi/machine_instr.hh` | 新增（规划） | `MachineInstr`、`MachineBasicBlock`、伪指令 opcode |
| `include/bcc/mi/machine_function.hh` | 新增（规划） | `MachineFunction`、`MachineRegisterInfo`、`MFProperties`、`X86FunctionInfo` |
| `include/bcc/mi/mir_printer.hh` | 新增（规划） | `Print(MF)`、`ParseMir()`（测试专用） |
| `include/bcc/mi/machine_verifier.hh` | 新增（规划） | `VerifyLite()` |
| `src/mi/instr_info.cc` | 新增（规划） | ~100 条 x86-64 `MCIDesc` 静态表（附生成/校验脚本说明） |
| `src/mi/machine_function.cc` | 新增（规划） | 工厂、回调挂链、块编号 |
| `src/mi/machine_register_info.cc` | 新增（规划） | vreg 表、链维护、遍历器 |
| `src/mi/mir_printer.cc` | 新增（规划） | MI 打印（对齐 LLVM 语法）+ 最小解析器 |
| `src/mi/machine_verifier.cc` | 新增（规划） | §7 不变量检查 |
| `src/as/encoder.cc` | 修改（规划） | 新增 `EncodeMI(const mi::MachineInstr&, as::Section&)`，内部复用现有 ModRM/SIB/REX 路径（`Encode` 保持不动） |
| `include/bcc/as/encoder.hh`、`src/as/encoder.cc` | 修改（规划） | 声明 `EncodeMI` |
| `src/CMakeLists.txt` | 修改（规划） | 新 `bcc_mi` 目标（只依赖 `bcc_ir` + `bcc_as` 头） |
| `tests/unittest/mi/{machine_ir_test.cc,mir_print_test.cc,mri_use_list_test.cc}` | 新增（规划） | §7.1 |
| `tests/CMakeLists.txt` | 修改（规划） | `bcc_mi_test` target |

**不需要改**：`include/bcc/ir/`（MIR 只以 `ir::Function*` 只读引用）、`src/codegen/`（M3 阶段
MIR 由新 driver 构造，不动现有 `.ll` 文本路径）、`src/as/` 现有编码函数。

---

## 6. 命令行选项（Command-Line Options）

本层不是 pass，自身不设开关；相关的观测入口（对齐 LLVM 方案，详见
`machine-pass-pipeline.md` §6）：

| bcc 规划 | LLVM 对应 | 说明 |
|---|---|---|
| `-print-mir`（driver） | `llc -print-after-isel` 等（`TargetPassConfig.cpp:648-651`） | 每个阶段后打印 `MF::Print` |
| `-emit-mir=<stage>` | `llc -stop-after=<pass>`（`CodeGenOptions.td:753`；语义 `TargetPassConfig.cpp:576-616`） | 指定 pass 后把 MIR 写文件并退出 |
| `-run-machine-pass=<name>` | `llc -run-pass=<name>`（`llc.cpp:255-258`） | 从文本 MIR 单独驱动一个 pass |
| `-verify-machine-func` | `llc -verify-machineinstrs`（`TargetPassConfig.cpp:449`；`MachineVerifierMode`，`llvm/include/llvm/Support/CodeGen.h:316-323`） | Debug 构建默认逐 pass 开启 |

LLVM 的 `-print-after`/`-print-before`/`-print-after-all`（`llvm/lib/IR/PrintPasses.cpp:35-46`）
由 bcc 的观测层统一承接（`../opt/infra/observability.md` 的同名机制扩展到机器 pass）。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 不变量（`VerifyLite`，Debug 构建每个机器 pass 后运行）

| # | 不变量 | 对齐 LLVM |
|---|---|---|
| 1 | 每块恰一组连续 terminator，且 `succs` 与 terminator 目标集一致 | `MachineVerifier` CFG 检查 |
| 2 | vreg 每处使用的操作数 def 在支配位置（M4 前用 SSA 单 def + 线性扫描近似） | SSA def-use 域 |
| 3 | 寄存器操作数都在 MRI 链上且链长与 `reg` 引用计数一致 | `isOnRegUseList` 类断言 |
| 4 | `properties.is_ssa` 时每 vreg 恰一个 def | `MachineFunctionProperties::IsSSA` |
| 5 | `properties.no_vregs` 时无 vreg 操作数 | `NoVRegs` |
| 6 | `properties.frame_finalized` 时无 `kFI` 操作数 | PEI 后无 FRAME_INDEX |
| 7 | tied 操作数成对、方向正确 | `TiedTo` 双向 |
| 8 | call 指令带 `kRegMask` 且掩码覆盖全部 caller-saved | `MO_RegisterMask` 语义 |
| 9 | `liveins` 覆盖所有跨块进入的 physreg（kill 标志下界检查） | PEI/RA 前置 |

### 7.2 单元测试矩阵

| # | 场景 | 预期 |
|---|---|---|
| 1 | `CreateMachineInstr(ADD32rr)` 后打印 | 输出含 `implicit-def dead $eflags`（desc 驱动） |
| 2 | `EraseFromParent` 一条使用 vreg 的指令 | 该 vreg `UseEmpty()`；链长一致 |
| 3 | `MoveBefore` 跨块移动带 def 的指令 | MRI 链完整；`VerifyLite` 通过 |
| 4 | `AddOperand` 插入非隐式操作数 | 落在第一个隐式操作数之前（对齐 `MachineInstr.cpp:224-230`） |
| 5 | tie 自动化：构造 `ADD32rr` 后第 0/1 操作数 tied | `desc->GetOperandConstraint(0) == 0` 且 operand0 `IsTied()` |
| 6 | `ReplaceSuccessor` 后 terminator 与 phi 均改写 | `ReplaceUsesOfBlockWith` 语义 |
| 7 | `Splice` 搬一段指令到新块 | 源/目的块迭代器有效，链不重复 |
| 8 | 打印 → 解析 → 打印（round-trip） | 逐字节相同（golden 基线） |
| 9 | `CloneMachineInstr` 后修改克隆 | 原指令不受影响；两者 `IsIdenticalTo` |
| 10 | `kRegMask` 的 `ClobbersPhysReg` | 对 caller-saved 为真、对 CSR 为假 |

### 7.3 Golden MIR 对照

- 每个机器 pass 的输入/输出 `.mir` 固化为 `tests/golden/mi/<pass>/<case>.mir`，编号稳定
  （对齐 LLVM `-run-pass=none` 测试做法，样例
  `llvm/test/CodeGen/MIR/X86/basic-block-liveins.mir`）。
- 跨编译器对照：`llc -mtriple=x86_64 -O0 -stop-after=isel`（或 `-run-pass` 组合）产出
  LLVM 侧 MIR，与 bcc 侧对应阶段做**结构 diff**（忽略寄存器编号差异，比较指令序列与
  tie/implicit 位），作为 B1/B3 的质量信号（执行 oracle 仍以行为一致为准）。

### 7.4 编码一致性

- 对 §4.8 构造的每条 MI，`EncodeMI` 产生的字节与手写 `as::Encoder::Encode(mnemonic, ops)`
  产物逐字节相同；复用 `tests/unittest/as/assembler_test.cc` 的 llvm-mc 金字节向量。
- 回归基线：现有 gtest 全绿（643 项）；MIR 打印器 golden 加入 ctest。

---

## 8. 可观测性设计（Observability）

- **打印即接口**：`MF::Print` 是唯一事实出口，pass 间 diff 与 golden 全部走它；
  Debug 构建在 `MachineFunction` 析构前自动 `VerifyLite`（失败即中断并 dump）。
- **统计**（接 `../opt/infra/observability.md` 的 `STATISTIC` 机制）：
  `NumMIsCreated`、`NumVRegsCreated`、`NumUseListSplices`、`NumVerifyLiteFailures`。
- **pass 级日志**：`machine-pass-pipeline.md` §8 的 `-print-after=<pass>` /
  `-time-passes` 同样作用于本层；本层额外提供 `mi_dump()` 断言辅助宏，崩溃现场输出
  当前函数全部 MBB。
- **链一致性自检**：debug-only 慢路径在 `HandleRemoval`/`MoveBefore` 后重算"链节点数 ==
  各寄存器引用数"，失配立即报告首个失配寄存器（对应 LLVM 断言构建的
  `MachineOperand::isOnRegUseList` 类检查）。

---

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| T1 `MCIDesc` 表 v0（~40 条整数指令） | 无 | `instr_desc.hh` + `src/mi/instr_info.cc` | §7.2 #1、#5 |
| T2 `MIOperand`/`MachineInstr`/`MBB` 三类型 | T1 | 头文件 + 构造/打印 | §7.2 #2、#4、#9 |
| T3 `MachineFunction` 工厂 + 回调挂链 | T2 | `machine_function.cc` | §7.2 #3；§7.1 #3 |
| T4 `MachineRegisterInfo` 链与遍历 | T3 | def/use 迭代器 + `GetVRegDef` | §7.2 #2、#10 |
| T5 `MIRPrinter` round-trip | T2 | 打印 + 最小解析器 | §7.2 #8；首批 golden |
| T6 `VerifyLite` | T3 | §7.1 全部 9 项 | 每项各一个负例测试 |
| T7 `Encoder::EncodeMI` 桥接 | T1 | `as/` 新入口 | §7.4 金字节 |
| T8 接入 driver（`-emit-mir=isel`） | T4–T6 | 命令行入口 | M3 验收：选完即 dump 的 `.mir` 与 `llc -stop-after=isel` 结构对照 |

**完成定义**：§7.1 九项不变量全部有测试且 Debug 构建默认开启；MIR round-trip 逐字节稳定；
`bcc_mi`（新）在 643 项既有测试全绿的前提下新增 ≥40 个用例全绿；`EncodeMI` 与
`Encode` 对同一指令集产出一致字节。此后 B1–B6 各篇文档的"前置条件：本篇类型已落地"即告满足。

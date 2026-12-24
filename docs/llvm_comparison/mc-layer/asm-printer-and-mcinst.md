# AsmPrinter 与 MCInst（AsmPrinter & MCInst）

> 本篇是 MC 层的第一篇：分析 LLVM 如何用 `AsmPrinter` 这个 `MachineFunctionPass` 把
> B5 之后的 `MachineInstr` 流桥接成 MC 层的 `MCInst`，再经 `MCStreamer` 的两个实现
> （文本流 `MCAsmStreamer` / 对象流 `MCObjectStreamer`）分别变成 `.s` 文本或编码字节，
> 以及 bcc 的 MI→汇编/目标码发射层（复用已实现 `as/` 编码层）应如何设计这一桥。
> 目标文件一侧（fragment/relaxation/ELF 写出）归 [./object-file-emission.md](./object-file-emission.md)，
> bcc 汇编器的逐组件对照归 [./bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md)。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（B6 / MC 层） |
> | LLVM 参照 | `llvm/include/llvm/CodeGen/AsmPrinter.h`、`llvm/lib/CodeGen/AsmPrinter/AsmPrinter.cpp`、`llvm/lib/Target/X86/X86AsmPrinter.h`、`llvm/lib/Target/X86/X86MCInstLower.cpp`、`llvm/include/llvm/MC/MCInst.h`、`llvm/lib/MC/MCAsmStreamer.cpp`、`llvm/lib/MC/MCObjectStreamer.cpp`、`llvm/lib/Target/X86/MCTargetDesc/X86ATTInstPrinter.cpp`、`llvm/include/llvm/MC/MCAsmInfo.h`、`llvm/lib/Target/X86/MCTargetDesc/X86MCAsmInfo.cpp`、`llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp` |
> | 依赖 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（`MachineInstr`/`MIOperand` 输入模型）、[../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)（发射前的最后一遍清理）、[../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)（序言/尾声伪指令的形态） |
> | 被依赖 | [./object-file-emission.md](./object-file-emission.md)（对象流细节）、[./bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md)（汇编器对照） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿）；bcc 已有 `as/` 对照（`Encoder`/`Section` 即本篇"对象流"侧的既有实现，见 §3.4） |
>
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；下文
> 所有路径与行号均在本地树逐条核实）；bcc = `main` 分支（5962468 之后）。

---

## 1. 阶段原理（Phase Overview）

### 1.1 为什么要一座桥

B5 之后，函数的形态是"`MachineFunction`：一串物理寄存器级的 `MachineInstr`"。这条流
的消费者却有两类，且诉求相反：

- **人**（调试、golden diff）要看 AT&T 文本 `addl %ebx, %eax`；
- **链接器**要的是 `01 d8` 这样的字节流，加上对未定符号引用的重定位。

LLVM 的做法是**先统一、后分叉**：`AsmPrinter`（一个 `MachineFunctionPass`）把每条
`MachineInstr` 降为 MC 层中立的 `MCInst`（`llvm/include/llvm/MC/MCInst.h:207`），随后
把 `MCInst` 交给一个抽象的 `MCStreamer`。`MCStreamer` 有两个与本文相关的实现：

- `MCAsmStreamer`（`-filetype=asm`）：把 `MCInst` 打印成汇编文本；
- `MCObjectStreamer`（`-filetype=obj`）：把 `MCInst` 编码成字节并登记 fixup。

两个流都出自 `CodeGenTargetMachineImpl::createMCStreamer`
（`llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp:158`）的同一个 `CodeGenFileType`
分支（枚举见 `llvm/include/llvm/Support/CodeGen.h:309`：`AssemblyFile`/`ObjectFile`/
`Null`）。"桥一次、出口两个"是本篇要复制给 bcc 的核心结构。

### 1.2 bcc 的原理层对应物

bcc 不引入 MC 全量语义，只复制这个形状：

- `MIAsmPrinter`（规划，`include/bcc/mi/`）：遍历 `MachineBasicBlock`，伪指令就地展开，
  每条 MI 翻译成 `as::Operand` 三元组（寄存器/立即数/内存，`include/bcc/as/operand.hh:22`）；
- 出口 A（文本）：`MIAsmPrinter` 直接产出 AT&T 文本行（调试模式）；
- 出口 B（对象）：MI 直接喂给 `Encoder::EncodeMI`（规划桥接；编码机理由
  `src/as/encoder.cc` 提供），字节进 `as::Section`、符号引用登记 `as::Fixup`。

bcc 没有 `MCInst` 这个中间表示——MI 操作数与 `as::Operand` 形状足够接近，多一层
`MCInst` 只会多一次拷贝。这是与 LLVM 的第一个刻意差异（§3.2 论证）。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 文件 | 关键类/方法（行号已核实） | 角色 |
|---|---|---|
| `llvm/include/llvm/CodeGen/AsmPrinter.h` | `class AsmPrinter : public MachineFunctionPass`（:93）；`virtual void emitInstruction(const MachineInstr *)`（:673，基类 `llvm_unreachable`，目标必须覆写）；`emitBasicBlockStart`（:667）；`getSymbolPreferLocal`（:399） | AsmPrinter pass 的接口面 |
| `llvm/lib/CodeGen/AsmPrinter/AsmPrinter.cpp` | `getSymbol(const GlobalValue *)`（:768）、`getSymbolPreferLocal`（:772）、`emitFunctionHeader()`（:1032）、`emitFunctionEntryLabel`（:1174）、`emitFunctionBody()`（:2108）、默认 MI 分发的调用点（:2309）、`emitNops(unsigned N)`（:4777）、`emitBasicBlockStart`（:4926） | 模块级与函数级发射的通用骨架 |
| `llvm/lib/Target/X86/X86AsmPrinter.h` | `class X86AsmPrinter : public AsmPrinter`（:29） | x86 目标 AsmPrinter |
| `llvm/lib/Target/X86/X86MCInstLower.cpp` | `class X86MCInstLower`（:65，匿名命名空间内）；`GetSymbolFromOperand`（:151）；`LowerSymbolOperand`（:228）；`LowerMachineOperand`（:334）；`Lower(const MachineInstr*, MCInst&)`（:401）；`X86AsmPrinter::emitInstruction`（:2288） | MI→`MCInst` 的目标降级 |
| `llvm/include/llvm/MC/MCInst.h` | `class MCOperand`（:39，判别联合，形态枚举 ：42-48：`kInvalid`/`kRegister`/`kImmediate`/`kHFPImmediate`/`kSFPImmediate`/`kDFPImmediate`/`kExpr`/`kInst`）；`class MCInst`（:207：`Opcode` + `Flags` + `SMLoc` + `SmallVector<MCOperand, 6>`） | MC 层中立指令 |
| `llvm/lib/MC/MCAsmStreamer.cpp` | `emitInstruction`（:2643：`InstPrinter->printInst(...)`；有 emitter 时先 `addEncodingComment`）；`switchSection`（:683）；`emitLabel`（:718） | 文本流实现 |
| `llvm/lib/MC/MCObjectStreamer.cpp` | `emitInstruction`（:402）、`emitInstToData`（:451）、`emitInstToFragment`（:489） | 对象流实现（细节归 object-file-emission.md） |
| `llvm/lib/Target/X86/MCTargetDesc/X86ATTInstPrinter.cpp` | `X86ATTInstPrinter::printInst`（:58）+ `printOperand`/`printMemOperand` 系列 | AT&T 语法打印；Intel 变体在同目录 `X86IntelInstPrinter.cpp` |
| `llvm/include/llvm/MC/MCAsmInfo.h` | `SeparatorString`（:140）、`CommentString`（:144，默认 `#`）、`LabelSuffix`（:155）、`getAssemblerDialect()`（:608） | 汇编方言/标点配置 |
| `llvm/lib/Target/X86/MCTargetDesc/X86MCAsmInfo.cpp` | `X86ELFMCAsmInfo` 构造（:100）：`AssemblerDialect` 来自 `asm_syntax` 选项（`-masm=`），ELF 分支 `CommentString = ";"`（:147） | x86 方言配置 |
| `llvm/include/llvm/IR/Mangler.h` | `class Mangler`（:40）与静态 `getNameWithPrefix`（:57） | 全局名加前缀（ELF 无前缀、Darwin `_`、MSVC 等） |

注意两点与本篇行文直接相关：其一，24.x 里 `X86MCInstLower.cpp` 位于
`llvm/lib/Target/X86/`（不在 `llvm/lib/CodeGen/AsmPrinter/`），函数名是
`LowerMachineOperand`/`Lower`（不是旧文档写的 `LowerOperand`）；其二，`MCAsmInfo`
没有 `hasMnemonicFirst` 字段（已在本地头文件确认不存在），方言相关的可配置项就是
`AssemblerDialect`（0=AT&T、1=Intel）加注释/标点字符串。

### 2.2 执行流程调用链

从"驱动器要求产出一个文件"到"一行汇编落盘"：

```
llc / clang -S -emit-llvm -mbackend 侧：
Target::addPassesToEmitFile(PM, Out, DwoOut, CodeGenFileType, ...)   [llc.cpp:850 调用]
  └─ CodeGenTargetMachineImpl::addPassesToEmitFile                   [CodeGenTargetMachineImpl.cpp:222]
       ├─ addPassesToGenerateCode(...)                               [:230 → :109 定义]
       │    └─ addISelPasses + addMachinePasses（B0–B5 的全部机器 pass）
       └─ addAsmPrinter(PM, Out, DwoOut, FileType, MCContext&)       [:235 → :135 定义]
            ├─ createMCStreamer(Out, DwoOut, FileType, Context)      [:141 → :158 定义]
            │    ├─ AssemblyFile：createMCInstPrinter（方言=MAI.getOutputAssemblerDialect()）
            │    │   + 可选 MCCodeEmitter（ShowMCEncoding 时只为注释编码）
            │    │   + MCAsmBackend + Target::createAsmStreamer      [:166-190]
            │    └─ ObjectFile：createMCCodeEmitter + createMCAsmBackend
            │        + Target::createMCObjectStreamer(...)          [:192-211]
            └─ getTarget().createAsmPrinter(TM, MCStreamer) → PM.add [AsmPrinter 进管线]
```

运行期，每个函数一次：

```
AsmPrinter::runOnMachineFunction
  └─ SetupMachineFunction / emitFunctionBody()                       [AsmPrinter.cpp:2108]
       ├─ emitFunctionHeader()                                       [:2109 → :1032]
       │    ├─ emitConstantPool()（常量池 → .rodata/.lcpi 符号）
       │    ├─ switchSection(MF->getSection())                       [函数节选择]
       │    ├─ emitLinkage/emitVisibility/.type function/.globl
       │    └─ emitAlignment(PrefAlign) + emitFunctionEntryLabel     [:1174，打 fn 标签]
       ├─ for each MBB: emitBasicBlockStart(MBB)                     [:2162 → :4926]
       │    ├─ MBB.getAlignment() != 1 时发对齐
       │    ├─ 地址被取的 MBB 发其 MCSymbol 标签（MachineBasicBlock::getSymbol，
       │    │   声明于 MachineBasicBlock.h:1289）
       │    └─ 块注释（verbose 模式）
       ├─ for each MI in MBB:                                        [:2178 起]
       │    ├─ CFI_INSTRUCTION/KILL/IMPLICIT_DEF 等特殊 opcode 分流
       │    ├─ default: emitInstruction(&MI)                         [:2309，虚调用]
       │    │    └─ X86AsmPrinter::emitInstruction                   [X86MCInstLower.cpp:2288]
       │    │         └─ X86MCInstLower::Lower(MI, MCInst)           [:401]
       │    │              ├─ 遍历 MachineOperand → LowerMachineOperand [:334]
       │    │              └─ MC 层微优化（optimizeMOV/optimizeINCDEC 等，:409-416）
       │    └─ OutStreamer->emitInstruction(MCInst, STI)
       │         ├─ 文本：MCAsmStreamer::emitInstruction             [MCAsmStreamer.cpp:2643]
       │         │    └─ X86ATTInstPrinter::printInst                [X86ATTInstPrinter.cpp:58]
       │         └─ 对象：MCObjectStreamer::emitInstruction          [MCObjectStreamer.cpp:402]
       └─ emitFunctionBodyEnd / .size 符号
```

`LowerMachineOperand`（:334-365）是桥的核心映射，逐形态读一遍：

- `MO_Register`：隐式寄存器直接返回空 `MCOperand`（丢弃）；显式寄存器 →
  `MCOperand::createReg`；
- `MO_Immediate` → `createImm`；
- `MO_MachineBasicBlock` / `MO_GlobalAddress` / `MO_ExternalSymbol` →
  `LowerSymbolOperand(MO, GetSymbolFromOperand(MO))`——即符号化；
- `MO_JumpTableIndex`/`MO_ConstantPoolIndex`/`MO_BlockAddress` → 各自的
  `AsmPrinter::GetXxxSymbol`；
- `MO_RegisterMask`（call 的 clobber 集合）→ 丢弃。

符号从哪来：`GetSymbolFromOperand`（:151）对 ELF 上的全局量直接用
`AsmPrinter.getSymbolPreferLocal(*MO.getGlobal())`（:154-155）——非可拦截且
有精确定义的量改用 `.Lfoo$local` 私有别名（`AsmPrinter.cpp:772-783`），让汇编器
不必保守假设全局符号可被拦截；其余经 `Mangler::getNameWithPrefix` 加目标前缀后
`Ctx.getOrCreateSymbol(Name)`（:184-195，`MCContext::getOrCreateSymbol` 声明于
`llvm/include/llvm/MC/MCContext.h:484`）。

### 2.3 算法与数据结构

**`MCInst`/`MCOperand`**：`MCInst` 是 `Opcode + SmallVector<MCOperand, 6>` 的轻量
值对象（`MCInst.h:207`），无 use-list、无 debugloc（只有 `SMLoc`）；`MCOperand` 是
8 形态判别联合（:42-48），本篇用到其中四种：寄存器（物理寄存器编号）、立即数、
表达式（`MCExpr*`，符号引用）、子指令（`;` 分隔的多指令编码）。与
`MachineOperand` 的差异就是"桥"的全部工作：vreg/physreg 之分消失（此时已全是
physreg）、frame index 已消失（PEI 之后）、`GlobalAddress` 变成 `MCSymbol` 表达式。

**文本打印的方言机制**：`MCAsmStreamer::emitInstruction`（:2643-2671）按
`MCAsmInfo` 的配置工作——注释先经 `AddComment` 缓冲到 `CommentToEmit`，随后
`InstPrinter->printInst(&Inst, 0, "", STI, OS)` 打印本体；若构造时给了
`MCCodeEmitter`（`createMCStreamer` 的 `ShowMCEncoding` 分支，
`CodeGenTargetMachineImpl.cpp:179-181`），还会以 `encoding: [0x01,0xd8]` 注释形式
附上编码——`llvm-mc --show-encoding` 用的正是这条既有路径。

AT&T 打印本身是查表式分发：`X86ATTInstPrinter::printInst`（:58）按 opcode 形状把
操作数序"翻转"成 AT&T 的 src-first 顺序，`printOperand`/`printMemOperand` 分别处理
寄存器（`%ebx`）与 `disp(%base,%index,%scale)` 内存操作数；方言选择在工厂
`createX86MCInstPrinter`（`X86MCTargetDesc.cpp:570-579`）按 `SyntaxVariant`
（0=AT&T、1=Intel）二选一。

**DWARF/CodeView/EH**：`AsmPrinter` 同时挂着 `AsmPrinterHandler` 家族（EH 帧、
DWARF、CodeView 等监听器）在函数/指令边界插帧信息；bcc 无调试信息，这些一律
不在范围内——只需保证 `.cfi_*` 类指令**不存在**于发射输出即可（bcc 汇编器当前
对这些伪指令是"接受并忽略"，见 `src/as/parser.cc:679-684`，方向上自洽）。

### 2.4 管线位置

`AsmPrinter` 在 `addPassesToEmitFile`（`CodeGenTargetMachineImpl.cpp:222`）里加入，
是机器 pass 管线之后唯一的"发射 pass"：`addPassesToGenerateCode`（:109）铺完
ISel 与 `addMachinePasses`（B0–B5 对应的全部阶段）后，`addAsmPrinter`（:135）先
`createMCStreamer`（:158）按 `CodeGenFileType` 造好流，再
`getTarget().createAsmPrinter(*this, std::move(*MCStreamerOrErr))`（:150-151）把
流的所有权交给 AsmPrinter。此后没有别的机器 pass——AsmPrinter 的输出就是
`MCStreamer` 的输入，`MCStreamer` 的下游（对象流的 `MCAssembler`/writer）是
object-file-emission.md 的主题。

工具侧的对应：`llc -filetype=asm|obj|null`（cl 选项经 `codegen::getFileType` 读入，
`llc.cpp:727`；传给 `addPassesToEmitFile`，`llc.cpp:850`）与 clang 的 `-S`/`-c`
——两者最终都落到 `CodeGenFileType` 的三个值（`llvm/include/llvm/Support/CodeGen.h:309`）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

bcc 今天的"机器码生成"是一条进程边界（`machine_codegen.md` §2）：

- `bcc-cc1 -emit-ir` 产出 LLVM IR 文本，**外部 `llc`** 负责 ISel 到 MC 发射的全部工作，
  产出的 AT&T `.s` 再交给 `bcc-as`（`src/as/`）汇编成 `.o`；
- `as/` 已经是一个 MC 形态的编码/对象层：`Encoder::Encode(mnemonic, ops, loc)`
  （`include/bcc/as/encoder.hh:28`）从解析后的 AT&T 操作数直接编码；
  `Section`（`include/bcc/as/section.hh:44`）持有字节缓冲、`Fixup` 与 `AlignPoint`；
  `MCContext`（`src/as/mccontext.cc:204`）持有节池与符号表；
  `ElfWriter`（`src/as/elf_writer.cc:92`）写出 ELF64。
- 不存在的东西：`MachineFunction`/`MachineInstr`（B0 规划）、把 MI 喂进 `as/` 的
  发射 pass（本篇的设计对象）。

### 3.2 取舍

| # | 决策 | LLVM 对照 | 理由 |
|---|---|---|---|
| 1 | **不引入 `MCInst`**，MI 操作数直接翻译成 `as::Operand` | `MachineInstr → MCInst → encode/print` | bcc 的 `MIOperand`（`machine_codegen.md` §5.1）与 `as::Operand` 形状同构（reg/imm/mem），中间层只增加拷贝与两套操作数枚举；代价是文本与对象两条出口共享同一次操作数翻译（LLVM 里 `MCInst` 本来就承担这个角色，bcc 由 `MI→Operand` 承担） |
| 2 | **发射 pass 是遍历器不是 pass 基类**：`EmitObject(MachineFunction&, Section&)` 一个函数 | `AsmPrinter : MachineFunctionPass` | 发射之后没有别的 pass，不需要管线的调度/保留分析语义；`machine_codegen.md` §5.2 的管线表把 `EmitObject` 列为终点 |
| 3 | **文本出口是调试模式，对象出口是主路径** | 两个 `MCStreamer` 同级 | M3 验收以可执行 `.o` 为准；`.s` 用于 golden diff 与人工检查 |
| 4 | **符号统一走 `as::SymbolTable`**，无 mangling | `Mangler` 前缀 + `.L$local` 别名 | bcc 的 C 前端不经过 LLVM IR 文本回环时不需要 ELF mangling（C 名字即符号名）；MBB 标签用 `.L` 前缀（`ElfWriter` 已经按 gas/LLVM 约定不把 `.L` 局部标号写进符号表，`src/as/elf_writer.cc:119-126`） |
| 5 | **伪指令在发射时展开**：`RET`/`CALL`/栈调整伪指令翻译成真实助记符 | `ExpandPostRAPseudos` + `X86ExpandPseudo` 在 AsmPrinter 之前 | bcc 的伪指令集小（B0 定义），展开逻辑就地写在发射遍历里，不值得单独 pass |
| 6 | **不做 `.cfi_*` 发射** | AsmPrinter 经 `CFI_INSTRUCTION` opcode + `MCDwarf.cpp` 生成 | bcc 无 unwind 需求；汇编器侧已"接受并忽略"（`src/as/parser.cc:679-684`），若未来帧指针省略需要 unwind，补 `.cfi_def_cfa` 两三条即可 |
| 7 | **操作数翻译与编码合一的入口**：`Encoder::EncodeMI(const MachineInstr&, Section&)`（规划） | `X86MCInstLower` + `MCCodeEmitter` 两跳 | 与 `machine_codegen.md` §5.1 的桥接设计一致；`EncodeMI` 在 `Encoder` 内部把 MI 操作数转成与文本路径相同的 `Operand` 数组再走既有 `Encode` 分发，文本打印器也消费同一翻译结果 |

### 3.3 流程与难点

**流程**（规划，M3）：

```
EmitObject(MachineFunction& mf, as::MCContext& ctx):
  1. 为每个 MBB 建 `.LBB_N` 局部符号（as::SymbolTable::GetOrCreate）
  2. for MBB in mf.blocks（布局 = 选择顺序）:
       for MI in MBB:
         a. 展开伪指令：RET → push %rbp? + ret（与 frame-lowering 商定形态）；
            CALL global → call name（登记 Fixup{is_branch=true}）
         b. MIOperand → as::Operand:
              kPReg → Reg{cls 按 size, num}          [as/register.hh:21]
              kImm  → MCValue::Const(i)              [as/mcvalue.hh:30]
              kGlobal → MCValue{sym=GetOrCreateSymbol(name), mod=按 needs-plt/GOT}
              kBlock → MCValue{sym=.LBB_N}
              kFI    → 此时必须已消失（PEI 之后断言）
         c. EncodeMI(mnemonic(mi), ops, section) —— 内部转手给既有
            EmitEngine::Encode 分发 [src/as/encoder.cc:732]
         d. 内存操作数的 disp 若是 kGlobal → EmitDisp32 自动登记 pcrel Fixup
            [src/as/encoder.cc:122]
  3. 函数头/尾：.p2align（经 as::AlignPoint）、`.globl`/`.type function`、
     `.size name, .Lend - name`（符号差 → 折叠常量，parser.cc:621-634 同款语义）
  4. 常量池： CPI 槽 → .rodata 节内 `.LCPI_N` 符号 + `.quad` 数据
  5. ctx.RelaxBranches() → ElfWriter::WriteFile
```

文本出口（调试模式）共用步骤 1–2 的翻译结果，但把每条指令的 `{mnemonic, ops}`
打印成 AT&T 行（寄存器名反查表在 `src/as/register.cc:17-59` 的 `kRegs`）。

**难点**：

1. **`implicit-def $eflags` 等隐式操作数的丢弃语义**——LLVM 在
   `LowerMachineOperand`（:338-341）里丢隐式寄存器与 `RegisterMask`；bcc 的
   `EncodeMI` 直接不翻译 `flags` 位为隐式的操作数即可，但要保证 ALU 指令的
   EFLAGS 语义由助记符本身携带（x86 如此，无额外工作）。
2. **2 地址指令的 tie**：x86 的 `ADD32rr %ebx, %eax`（dest=tied）在 AT&T 里打印为
   `addl %ebx, %eax`、编码时两个寄存器域重复使用；bcc `Encoder` 的
   `EncodeAlu`（`src/as/encoder.cc:339`）已经按"src 在前、dst 在后"的 AT&T 顺序
   编码，`EncodeMI` 只需按顺序映射，无 tie 处理——但要在 B0 的 `MCIDesc` 里
   保住 `tied_mask` 供 RA 用（B3 主题）。
3. **内存操作数五元组**：`MIOperand` 的 kGlobal disp、base、index、scale 要合成
   `as::Operand::kMem`（`include/bcc/as/operand.hh:29-33`）；`%rip` 相对时置
   `rip=true`。`Encoder::EmitModRM`（`src/as/encoder.cc:184`）已实现全部 mod=00/01/02
   与 SIB 规则（含 `%rsp` 强制 SIB、`%rbp/%r13` 强制 disp8，:211-263），这里只是
   复用。
4. **函数级 `.size`/标签布局**：`emitFunctionHeader` 的对齐+`.type`+入口标签在
   bcc 侧是三次 `Section` 写入；`.size` 需要函数结束符号，bcc 用
   `Parser::MakeDotSymbol` 同款的匿名符号思路（`src/as/parser.cc:72-81`）在发射时
   生成。
5. **文本与对象出口的语义一致性**：两条出口必须由同一翻译产生（取舍 #1/#7），
   否则 golden diff 会漏掉对象路径的 bug——这一点写进 §7 的测试纪律。

### 3.4 bcc 已有 `as/` 对照

本篇"对象流"侧的每一个 LLVM 组件在 bcc 里已有真实实现（详细行为归
[./bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md)）：

| 本篇 LLVM 组件 | bcc 既有实现 | 差距 |
|---|---|---|
| `MCInst`/`MCOperand`（操作数四形态） | `as::Operand` 三形态 + `MCValue`（`include/bcc/as/operand.hh:22`） | 无表达式 DAG（取舍 #1） |
| `X86MCInstLower::Lower`（MI→MC 桥） | —（本篇设计的 `EncodeMI`/打印翻译） | 待实现 |
| `MCAsmStreamer`（文本流） | 发射遍历内的 AT&T 打印器（规划）；现成的 AT&T 文本→编码对照在 `tests/unittest/as/assembler_test.cc:142-185` | 打印器待实现 |
| `MCObjectStreamer`（编码入节） | `Encoder::Encode` → `Section::AppendByte/AddFixup`（`src/as/encoder.cc:112-137`、`include/bcc/as/section.hh:71-108`） | 已实现，MI 入口待接 |
| `MCAsmInfo` 方言/标点 | 无配置类：AT&T 语法、`;` 分语句、`#` 注释硬编码在 lexer（`src/as/lexer.cc:106`） | 单一目标，无需配置 |
| `AsmPrinter::emitNops`（:4777） | `EmitNops` 多字节 NOP 序列表（`src/as/mccontext.cc:31-49`，供 `.p2align` 用） | 已实现（在 relaxation 侧） |

---

## 4. 数据结构与 Class API 设计

`include/bcc/mi/` 下的类型（**规划**；`MachineInstr`/`MIOperand`/`MCIDesc` 的权威
定义归 [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)，
此处只引用不重复定义）。

### 4.1 `include/bcc/mi/mi_asm_printer.hh`（规划）

```cpp
#pragma once
#include <string_view>
#include "bcc/as/mccontext.hh"     // as::MCContext（已实现，include/bcc/as/mccontext.hh:20）
#include "bcc/mi/machine_function.hh"  // 规划：B0 数据模型

namespace bcc::mi {

/// 发射出口选择：对应 LLVM CodeGenFileType 的 bcc 子集。
enum class EmitFileType : uint8_t { kObjectFile, kAssemblyFile };

/// MI → 汇编文本 / ELF 对象的最后一程。
/// 文本路径 = LLVM 的 MCAsmStreamer；对象路径 = MCObjectStreamer + ElfWriter。
class MIAsmPrinter {
 public:
  MIAsmPrinter(as::MCContext& ctx, EmitFileType ft);

  /// 整个函数：函数头（.globl/.type/.p2align/入口标签）、MBB 标签、逐 MI、
  /// 函数尾（.size）。kObjectFile 时把编码字节写入 ctx 当前节并登记 Fixup；
  /// kAssemblyFile 时产出 AT&T 文本行（附 `# encoding:` 注释可选）。
  /// \return false（并已报错）当出现无法编码的指令。
  bool EmitFunction(const MachineFunction& mf, std::string* text_out);

 private:
  /// 伪指令展开 + MIOperand → as::Operand（§3.3 流程 2b/2a）。
  /// 展开可能产出多条指令，故返回数组。
  void LowerInstruction(const MachineInstr& mi,
                        std::vector<std::string>* mnemonics,
                        std::vector<std::vector<as::Operand>>* operands);

  as::MCContext& ctx_;
  EmitFileType ft_;
  as::Encoder enc_;            // 规划包装：内部走 src/as/encoder.cc 的 EmitEngine
};

/// 顶层入口（machine_codegen.md §5.5 的 EmitObject）：
/// 走完所有函数后调用 ctx.RelaxBranches() 与 ElfWriter。
bool EmitObject(const std::vector<MachineFunction>& funcs, as::MCContext& ctx,
                const std::string& out_path);

}  // namespace bcc::mi
```

### 4.2 `Encoder::EncodeMI` 桥接（规划，落在 `src/as/encoder.cc` 同文件）

```cpp
// 规划：与既有 Encoder::Encode(mnemonic, ops, loc)（encoder.hh:28）并列的 MI 入口。
// 内部把 MI 操作数压平成与文本路径相同的 Operand 数组后复用 EmitEngine::Encode
// 的全部分发逻辑（encoder.cc:732），保证两条出口单一编码事实源。
bool Encoder::EncodeMI(const mi::MachineInstr& mi, uint32_t pseudo_loc);
```

### 4.3 MI 助记符映射表（抽样；权威表随 B0 指令表维护）

| `MachineInstr`（B0 命名沿用 LLVM X86 风格） | AT&T 助记符 | bcc `Encoder` 分发（`encoder.cc` 行号） |
|---|---|---|
| `%eax = ADD32rr %ebx, %eax` | `addl %ebx, %eax` → `01 d8` | `EncodeAlu` :339（alu 表 :825-828） |
| `%rax = MOV64ri 42` | `movabsq $42, %rax` | `EncodeMov(movabs)` :451（:473-477） |
| `%eax = MOV32ri 7` | `movl $7, %eax` | `EncodeMov` :468-470 |
| `%eax = MOV32rm [rbp-8]` | `movl -8(%rbp), %eax` | `EncodeMov` :501-506（mod=01 路径 :213-231） |
| `MOV64mr [rbx+16], %rax` | `movq %rax, 16(%rbx)` | `EncodeMov` :495-500 |
| `%rax = LEA64r [rip+x]` | `leaq x(%rip), %rax` | `EncodeLea` :510（rip → ModRM mod=00 rm=101，:189-193） |
| `CMP32ri8 %eax, 0` | `cmpl $0, %eax`（imm8 短形式 0x83 /7） | `EncodeAlu`（:368-371；对照金用例 `cmpq $0, %rdi`，`assembler_test.cc:152`） |
| `%eax = MOVZX32rm8 [mem]` | `movzbl (%rax), %eax` | `EncodeMovExtend` :633 |
| `%rax = MOVSX64rr32 %eax` | `movslq %eax, %rax` | `EncodeMovExtend` :641-644 |
| `JCC_4 <MBB#3>` | `jne .LBB_3`（rel32，可被 `RelaxBranches` 收缩） | `EncodeJcc` :693 |
| `JMP <MBB#1>` | `jmp .LBB_1` | `EncodeCallJmp(false)` :663 |
| `CALL64pcrel @foo` | `call foo`（`R_X86_64_PLT32` fixup） | `EncodeCallJmp(true)` :663（EmitRel32 :132） |
| `RET`（展开后） | `ret` | 顶层分发 :738-745 |
| `PUSH64r %rbp` | `push %rbp` | `EncodePush` :541 |
| `TEST8ri %al, 1` | `testb $1, %al` | `EncodeTest` :402 |

### 4.4 已实现侧的 API 备忘（引用面）

- `as::Encoder::Encode`（`include/bcc/as/encoder.hh:28`）：mnemonic+operands+loc 单入口；
- `as::Section`：`AppendByte/AppendLE/Fill/PatchLE/AddFixup/AddAlignment`
  （`include/bcc/as/section.hh:71-108`）；
- `as::Fixup`（`include/bcc/as/section.hh:23-31`）与 `as::AlignPoint`（:35-40）；
- `as::MCContext`：`GetOrCreateSection/DefineLabel/RelaxBranches`
  （`include/bcc/as/mccontext.hh:28-47`）；
- `as::SymbolTable::GetOrCreate`（`include/bcc/as/symbol.hh:53`）。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/mi/mi_asm_printer.hh` | 新增 | §4.1 发射器接口（规划目录） |
| `src/mi/mi_asm_printer.cc` | 新增 | 遍历/伪指令展开/操作数翻译/文本打印 |
| `src/as/encoder.cc` | 修改：新增 `Encoder::EncodeMI` | §4.2 桥接（复用 `EmitEngine`） |
| `src/as/encoder.cc` | 修改：`EmitDisp32` 对符号化 disp 的 pcrel 语义复核 | rip-相对时 `trailing` 计算已正确（`encoder.cc:122-130`），补 MI 侧用例即可 |
| `src/mi/mi_asm_printer_text.cc`（或并入上一文件） | 新增 | AT&T 文本打印器（寄存器名反查 `src/as/register.cc:17-59`） |
| `tests/unittest/mi/mi_asm_printer_test.cc` | 新增 | §7 的 golden 文本/金字节用例 |
| `tests/unittest/mi/CMakeLists.txt` | 新增 | 接入 ctest |
| `tools/bcc_cc1.cc` | 修改（M3 时）：`-mbackend=native --emit-obj/--emit-asm` | 驱动器接入（§6） |

不修改：`src/as/` 的其余文件（`Parser`/`Lexer`/`ElfWriter` 不感知 MI）、前端与 IR。

---

## 6. 命令行选项（Command-Line Options）

bcc 侧（规划，随 M3 落地）：

```sh
# 对象出口（M3 主路径）
bcc-cc1 -mbackend=native -o out.o t.c        # 内部：B0–B5 → EmitObject → bcc-as 的 ctx/ElfWriter
# 文本出口（调试）
bcc-cc1 -mbackend=native --emit-asm -o out.s t.c
bcc-cc1 -mbackend=native --show-encoding ... # 文本行附 `# encoding: [..]` 注释（对照 LLVM ShowMCEncoding）
# 现有独立汇编器（已实现，bin/bcc_as.cc:3）
bcc-as [-o out.o] [in.s]
```

LLVM 对照：

```sh
llc -filetype=asm t.ll      # AssemblyFile → MCAsmStreamer（llc.cpp:727,850；CodeGenTargetMachineImpl.cpp:166-190）
llc -filetype=obj t.ll      # ObjectFile   → MCObjectStreamer（:192-211）
clang -S / clang -c         # 同一 CodeGenFileType 枚举的前端形态
llvm-mc --show-encoding     # 文本流 + 编码注释（llvm/tools/llvm-mc/llvm-mc.cpp:71、:660-692）
```

---

## 7. 测试与验证方案（Testing & Verification）

四层，继承 [`../opt/infra/testing-and-verification.md`](../opt/infra/testing-and-verification.md) 的分层风格
（该篇针对中端，这里按发射层适配）：

1. **金字节/金文本单元测试**（gtest，无外部依赖）：
   - 手工 MI 序列 → `EmitObject(kAssemblyFile)` → 精确文本比对（`addl %ebx, %eax`）；
   - 同序列 → `EmitObject(kObjectFile)` → `.text` 字节与 `assembler_test.cc` 的
     `EXPECT_ENCODES` 宏同风格断言（`tests/unittest/as/assembler_test.cc:107-108`）；
   - 两条出口对同一 MI 序列做交叉断言：文本行解析回 `Operand` 后再编码，字节必须
     与对象出口一致（守住 §3.3 难点 5）。
2. **伪指令与函数骨架**：`RET`/`CALL`/栈调整展开、`.size`、`.p2align`、MBB 标签
   命名与 `RelaxBranches` 的交互（跳转收缩后标签仍对齐——回归样式同
   `tests/unittest/as/assembler_test.cc:233-251` 的 `AlignmentStaysCorrectAfterShrink`）。
3. **差分**：对语料函数，bcc `.o` vs `llc` `.o` 做反汇编**指令类**差分（不求编码
   一致，只求指令序列同形），行为差分走链接执行（`machine_codegen.md` §6 策略）。
4. **LLVM 交叉对照（调试辅助）**：把 bcc 的文本出口喂 `llvm-mc -triple=x86_64-linux-gnu
   --show-encoding`，与 bcc 对象出口的字节比对——这正是 `assembler_test.cc:3-5`
   注释所述金字节的来源流程的自动化形态。

验收红线：两条出口语义不一致 = 阻断缺陷；`.o` 无法被系统 `cc` 链接 = 阻断缺陷。

---

## 8. 可观测性设计（Observability）

- `--emit-asm` 本身就是一级观测出口；文本行带 MI 编号注释（`# MI#12: %eax =
  ADD32rr %ebx, %eax`），与 IR 侧 `-print-ir` 的定位注释同构。
- `--show-encoding`：文本流附编码注释——LLVM 同名能力在
  `CodeGenTargetMachineImpl.cpp:179-181`（`ShowMCEncoding`）与
  `MCAsmStreamer::emitInstruction` 的 `addEncodingComment` 调用（`MCAsmStreamer.cpp:2659`）。
- 发射统计（stderr 或 `-stats` 风格）：指令数、`.text` 字节数、fixup 数、
  relaxation 收缩字节数（后两者分别对照 LLVM `stats::Fixups`
  （`MCAssembler.cpp:149`）与 `stats::RelaxationSteps`（:1175）的意图）。
- 观测输出的结构化规范沿用优化器侧约定（[`../opt/infra/observability.md`](../opt/infra/observability.md)），
  不引入第二套格式。

---

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| A1 `MIAsmPrinter` 骨架 + 文本出口（3 条指令：mov/add/jmp） | B0 `MachineFunction`/`MachineInstr` 落地 | `include/bcc/mi/mi_asm_printer.hh`、`src/mi/mi_asm_printer.cc` | §7-1 文本 golden 全绿 |
| A2 `Encoder::EncodeMI` 桥 + 对象出口 | A1、`as/`（已有） | `encoder.cc` 新入口 | 同一 MI 序列两出口交叉断言通过；`01 d8` 类金字节全绿 |
| A3 伪指令展开 + 函数头尾（`.globl/.type/.size/.p2align`） | A2、frame-lowering 定形的伪指令集 | LowerInstruction 的展开分支 | §7-2 全绿；`.o` 可被 `cc` 链接成可执行并运行 |
| A4 常量池/CPI 符号 + kGlobal→符号/RelType 映射 | A3 | EmitObject 步骤 4 | `.rodata` 引用差分与 `llvm-mc` 对照一致 |
| A5 全覆盖助记符表（对照 B0 指令表逐条） | A2 | 映射表完备 | 表中每条 MI 有 金字节 用例 |
| A6 差分与统计 | A4 | 差分脚本 + 发射统计 | 语料上指令类差分无"语义级"差异；统计可稳定输出 |
| A7 驱动器接入 `-mbackend=native`（M3 收口） | A6 | `bcc_cc1.cc` 变更 | 语料可执行走原生路径，行为与 `llc` 路径零差异（`machine_codegen.md` §6 成功标准） |

完成定义：A1–A5 全绿且 643+ 既有 gtest 不回归；`.s`/`.o` 双出口对全部语料可用。

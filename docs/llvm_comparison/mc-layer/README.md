# MC 层与发射（B6：MC Layer & Emission）

> MC 层是机器级后端的最后一程：把 B0–B5 各阶段产出的、寄存器已分配完毕的 `MachineInstr`
> 流，逐条变成人类可读的汇编文本（`.s`）或可直接交给链接器的 ELF 目标文件（`.o`）。
> LLVM 把这一程拆成五段：`AsmPrinter`（`MachineInstr` → `MCInst` 的桥）、`MCStreamer`
> （文本流/对象流双出口）、`MCAssembler` + `MCAsmBackend`（relaxation 与 fixup 求值）、
> `MCCodeEmitter`（指令编码）、`ELFObjectWriter`（符号表/重定位/节写出）；同一条 MC 栈
> 还支撑着独立汇编器 `llvm-mc`。bcc 的对应物分两半：**已实现**的独立汇编器
> `src/as/`（`bcc-as`：`Lexer → Parser → Encoder → Section+Fixup → ElfWriter`，尚未接入
> 编译管线），与**规划中**的 MI→MC 发射层（`EmitObject`/`MIAsmPrinter`，复用 `as/` 编码层）。
>
> | 项 | 内容 |
> |---|---|
> | 阶段编号 | B6（后端 7 阶段中的最后一程） |
> | 优先级 | P0：`asm-printer-and-mcinst.md`；P1：`object-file-emission.md`、`bcc-assembler-vs-llvm-mc.md` |
> | 实现状态 | **部分已实现（`src/as/`）**：文本→ELF 的汇编器与目标文件写出已实现并有 gtest 覆盖（`tests/unittest/as/assembler_test.cc`），但未接入编译管线；`MachineInstr`→汇编/目标码的发射层未实现（设计稿） |
> | LLVM 参照 | `llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp`（装配点）、`llvm/include/llvm/CodeGen/AsmPrinter.h` + `llvm/lib/CodeGen/AsmPrinter/AsmPrinter.cpp`（AsmPrinter）、`llvm/lib/Target/X86/X86MCInstLower.cpp`（MI→`MCInst`）、`llvm/lib/MC/MCAsmStreamer.cpp` / `llvm/lib/MC/MCObjectStreamer.cpp`（双流）、`llvm/lib/MC/MCAssembler.cpp`（布局/relaxation）、`llvm/lib/Target/X86/MCTargetDesc/X86MCCodeEmitter.cpp`（编码）、`llvm/lib/Target/X86/MCTargetDesc/X86AsmBackend.cpp`（relax/fixup）、`llvm/lib/MC/ELFObjectWriter.cpp`（ELF 写出）、`llvm/lib/MC/MCParser/AsmParser.cpp` + `llvm/lib/Target/X86/AsmParser/X86AsmParser.cpp`（汇编器）、`llvm/tools/llvm-mc/llvm-mc.cpp`（工具） |
> | 路线图映射 | M3 发射：复用 `as/` 层（`Encoder::EncodeMI` 桥接），机器发射直接产 `.o`（或产 `.s` 走 `bcc-as`）；M6 完善：fixup 边界、`.cfi` 标注、诊断对齐 |
> | 依赖 | 前置阶段：B0 machine-ir（`MachineInstr` 数据模型）、B5 machine-optimization（发射前的最后一遍清理）；同层素材：`machine_codegen.md` §1.2/§5.5（旧英文素材，只读） |
> | 被依赖 | 驱动器（`cc_dump -mbackend=native`，规划）；链接器（外部 `cc`）；全部 B0–B5 文档的"发射"出口 |
> | 基线 | LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；下文引用的路径与行号均逐条在本地树核实）；bcc = `main` 分支（5962468 之后） |
> | 测试基线 | gtest 643 用例全绿（其中 `tests/unittest/as/assembler_test.cc` 的金字节对 `llvm-mc -triple=x86_64-linux-gnu` 校验） |

---

## 1. 阶段定位与设计目标

### 1.1 贯穿示例：一条 `ADD32rr` 的最后一程

以一条寄存器分配后的机器指令为样本，看它在两条路径上各自的"最后一程"：

```
MachineInstr（B5 之后，寄存器均为物理寄存器）
  %eax = ADD32rr %ebx, %eax, implicit-def $eflags
```

LLVM 路径（五段接力）：

1. `AsmPrinter`（`llvm/lib/CodeGen/AsmPrinter/AsmPrinter.cpp`）在
   `emitFunctionBody()`（:2108）里逐条遍历 `MachineBasicBlock`，默认分支把 MI 交给
   目标 `emitInstruction`（虚函数，`llvm/include/llvm/CodeGen/AsmPrinter.h:673`）。
2. x86 的实现 `X86AsmPrinter::emitInstruction`（`llvm/lib/Target/X86/X86MCInstLower.cpp:2288`）
   调 `X86MCInstLower::Lower`（:401），把 `MachineInstr` 逐操作数转成
   `MCInst`/`MCOperand`（`llvm/include/llvm/MC/MCInst.h:207` / :39）：寄存器→寄存器编号，
   立即数→立即数，`GlobalAddress` 等→`MCSymbol` 表达式；隐式操作数与 `RegisterMask`
   在这里被丢弃（`LowerMachineOperand`，:334）。
3. 文本路径：`MCAsmStreamer::emitInstruction`（`llvm/lib/MC/MCAsmStreamer.cpp:2643`）
   调 `X86ATTInstPrinter::printInst`（`llvm/lib/Target/X86/MCTargetDesc/X86ATTInstPrinter.cpp:58`）
   打出一行 `addl %ebx, %eax`。
4. 对象路径：`MCObjectStreamer::emitInstruction`（`llvm/lib/MC/MCObjectStreamer.cpp:402`）
   把指令交给 `X86MCCodeEmitter::encodeInstruction`（`X86MCCodeEmitter.cpp:1525`）
   编成字节 `01 d8`（opcode `0x01` = `ADD r/m32, r32`，ModRM `0xd8` = mod `11`、reg
   `%ebx`、r/m `%eax`），记入 `MCFragment`，有符号引用时登记 `MCFixup`。
5. 收尾：`MCAssembler::layout()`（`llvm/lib/MC/MCAssembler.cpp:669`）做 relaxation
   迭代并对齐，`ELFObjectWriter`（`llvm/lib/MC/ELFObjectWriter.cpp`）写出符号表与
   重定位，得到 `.o`。

bcc 规划路径（三段，复用已实现的 `as/`）：

1. `EmitObject` 按选择顺序遍历 `MachineBasicBlock`，就地展开伪指令（`RET`/`CALL`
   等），把 `MIOperand` 翻译成 `as::Operand`；
2. 每条指令走 `Encoder::EncodeMI`（规划桥接；编码机理由 `src/as/encoder.cc` 提供：
   REX/ModRM/SIB 与立即数选择）——同一条 `ADD32rr` 同样落到 `01 d8`，写入
   `as::Section`；全局引用登记 `as::Fixup`（`include/bcc/as/section.hh:23`）；
3. `MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`）收缩段内近分支并重排
   偏移，最后 `ElfWriter::WriteFile`（`src/as/elf_writer.cc:403`）产出 ELF64 `.o`。
   `.s` 文本路径用同一 MI 遍历改走 AT&T 打印器，作为调试模式保留——这正是 LLVM
   "AsmPrinter → 文本流 / AsmPrinter → 对象流"双出口的 bcc 形态。

### 1.2 设计目标

1. **单一编码事实源**：指令编码只存在于 `as/` 的 Encoder（文本汇编器与机器发射共用），
   对应 LLVM"`MCCodeEmitter` 对 `llvm-mc`、`clang -c foo.s` 与 `llc -c` 是同一个"的性质。
2. **双出口**：同一 MI 遍历既能产 `.s`（人读、diff 友好）也能产 `.o`（真发射），
   M3 的默认出口是 `.o`，`.s` 是调试模式。
3. **不做 MC 全量**：不做 fragment 通用模型、不做 COMDAT/DWARF/CodeView、不做
   通用 relocation 表达式 DAG——bcc 的 fixup 形态（`as::Fixup`）够用即停。
4. **可测**：发射层延续 `as/` 的金字节测试法（对 `llvm-mc` 校验过的编码向量），
   加上 `.o` 层与 `llc` 产物的反汇编指令类差分（`machine_codegen.md` §6 的策略）。

---

## 2. 核心算法总览

| 文档 | 核心算法/机制 | 一句话 |
|---|---|---|
| [asm-printer-and-mcinst.md](./asm-printer-and-mcinst.md)（P0） | `AsmPrinter` pass 与 `MCInst` 桥 | MI→`MCInst`→文本流/对象流；符号 mangling、MBB 标签、函数头/对齐的落点 |
| [object-file-emission.md](./object-file-emission.md)（P1） | 布局、relaxation、fixup、ELF 写出 | `MCAssembler` 两轮布局与 relax 收敛、`MCFixup`→重定位、`ELFObjectWriter` 符号表排序；bcc 侧 `RelaxBranches()`/`ElfWriter` 的同构与差异 |
| [bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md)（P1，已实现-对照分析） | 汇编器逐组件对照 | `bcc-as` 的 Lexer/Parser/Encoder/MCContext/Fixup/ElfWriter 对 LLVM `AsmParser`/`X86MCCodeEmitter`/`MCAssembler`/`ELFObjectWriter` 的能力矩阵 |

三者共用同一张"编码真相"底座：x86-64 ModRM/SIB/REX 编码规则（`src/as/encoder.cc`）
与 ELF64 重定位类型集（`include/bcc/as/reloc.hh:11`）。

---

## 3. 本目录文档索引

| 文件 | 文档类型 | 优先级 | 实现状态 |
|---|---|---|---|
| [asm-printer-and-mcinst.md](./asm-printer-and-mcinst.md) | 主题文档 | P0 | 未实现（设计稿）+ bcc 已有 `as/` 对照 |
| [object-file-emission.md](./object-file-emission.md) | 主题文档 | P1 | 未实现（设计稿）+ bcc 已有 `as/` 对照 |
| [bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md) | 对照分析 | P1 | **已实现-对照分析**（`src/as/` 真实代码） |

---

## 4. 前置与后继

**前置**（按阅读顺序）：

- [../machine-ir/README.md](../machine-ir/README.md) 与
  [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)——
  发射的输入是 B0 定义的 `MachineFunction`/`MachineInstr` 数据模型；
  `MIOperand::kGlobal`/`kBlock` 到符号与 fixup 的映射发生在本阶段。
- [../machine-optimization/README.md](../machine-optimization/README.md) 与
  [../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)——
  发射前最后一遍机器级清理；发射不再改变语义，只做编码。
- [../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)——
  序言/尾声伪指令由发射层就地展开成真实指令。
- [../instruction-selection/bcc-staged-selector.md](../instruction-selection/bcc-staged-selector.md)——
  "分支不收缩"的编码策略在选指令时就已定形（`jcc rel32` 一律长跳），本阶段的
  relaxation 只做"能短则短"的补足（对照 `machine_codegen.md` §3 的取舍表）。

**后继**：

- 驱动器接入：`cc_dump -mbackend=native`（M3，见 [../overview/implementation-roadmap.md](../overview/implementation-roadmap.md)）把
  IR 优化器出口接上 B0–B5 管线与本阶段的发射层。
- 链接：产出的 `.o` 交给外部 `cc` 链接，ABI 互操作是 M4 的验收项
  （`machine_codegen.md` §6 的差分与 ABI 测试策略）。

**同目录旧英文素材**（只读，不链接）：`machine_codegen.md`（§1.2 管线与发射、§2 `as/`
组件映射、§5.5 发射设计、§6 测试、§7 风险）、`compiler_architecture.md` §1.5（MC 层总览）。

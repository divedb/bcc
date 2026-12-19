# TableGen 目标描述（TableGen Target Description）

> TableGen 是 LLVM 的目标描述 DSL 与代码生成器：指令、寄存器、模式、调用约定、调度模型等
> 全部"机器知识"写在 `*.td` 里，由 `llvm-tblgen` 的几十个后端在**构建期**生成为 C++
> `.inc` 表——选择器的匹配表（`X86GenDAGISel.inc`）、编码位、汇编打印表、别名匹配器、
> 调用约定表都出自同一份描述。这是 LLVM"单一事实源"的核心工程，也是 bcc 明确**不引入**
> 的部分：概念保留（指令表 + 模式表 + 描述文件分层），实现改为 C++ 常量表
> （见 `bcc-staged-selector.md`）。本文给出 TableGen 体系的全景对照与 bcc 的代价/对策。
>
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；路径与行号写作时逐条核实）；
> bcc = `main` 分支（commit 5962468 之后）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | LLVM 对照分析（**不引入 TableGen**；概念映射到 bcc 的 C++ 目标描述层） |
> | LLVM 参照 | `llvm/lib/TableGen/`（`Record.cpp`、`Parser.cpp`、`TGParser.cpp`、`TGLexer.cpp`、`Main.cpp` 等）、`llvm/utils/TableGen/`（`DAGISelEmitter.cpp`、`DAGISelMatcherGen.cpp`、`DAGISelMatcherEmitter.cpp`、`InstrInfoEmitter.cpp`、`RegisterInfoEmitter.cpp`、`SubtargetEmitter.cpp`、`CallingConvEmitter.cpp` 等）、`llvm/include/llvm/Target/Target.td`、`llvm/include/llvm/Target/TargetSelectionDAG.td`、`llvm/lib/Target/X86/*.td`、生成产物 `/home/gc/llvm-project/build/lib/Target/X86/*.inc` |
> | 依赖 | `selectiondag-route.md`（匹配表的运行期消费者 `SelectCodeCommon`）、`../machine-ir/machine-ir-data-model.md`（bcc 指令表落点） |
> | 被依赖 | `bcc-staged-selector.md`（C++ 指令表/模式表的完整设计）、`../mc-layer/asm-printer-and-mcinst.md`（asm 打印表与别名的消费者）、`../frame-lowering/calling-conventions-sysv.md`（`X86CallingConv.td` 对照） |
> | 优先级 | P1（概念层）；其"指令描述表"落点在 M3 与选择器同批实现 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

TableGen 解决的问题：一台机器有几千条指令（x86 的 `*.td` 合计约 1.6 万个 `def` 声明，
含 SSE/AVX/APX 变体与 `_REV` 反编码形态，本地实测），
每条指令的**助记符、操作数形态、编码位、flags 读写、调度模型、与 IR 的模式映射、汇编别名**
是七份高度重叠的知识。TableGen 的方案：

1. **声明层**：`*.td` 文件用 record 语言描述 `class`/`def`/`multiclass`/`let`/`foreach`/`dag`，
   领域概念（`Instruction`、`RegisterClass`、`Pat`、`ComplexPattern`…）本身也是 `class`。
2. **解析层**：`llvm/lib/TableGen/` 把 `*.td` 解析成 `RecordKeeper`（record 的内存模型）。
3. **生成层**：`llvm/utils/TableGen/` 的约 40 个后端（合计约 7.7 万行 .cpp/.h，本地实测）按
   `-gen-xxx` 开关从 `RecordKeeper`
   抽取领域子集，生成 `.inc`（字节码匹配表、opcode 枚举、编码位表、打印函数……）。
4. **消费层**：编译器构建时把 `.inc` `#include` 进来；运行期由
   `SelectCodeCommon`（SDAG）等解释/查表。

价值与代价都极明显：改一行 `.td`，选择器、编码、反汇编、asm 打印、调度模型同时更新
（单一事实源）；代价是一门完整 DSL（record 语言 + `dag` 类型）加约 7.7 万行生成器代码，
以及生成物黑盒化（32 万行匹配表不可读）。bcc 的取舍见 §3。

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 TableGen 核心（`llvm/lib/TableGen/`）

| 文件 | 角色（已核实存在） |
|---|---|
| `Record.cpp` | record 内存模型：`Record`、`RecordKeeper`、`Init` 值体系（int/string/dag/list） |
| `TGParser.cpp` / `TGParser.h` | 传统解析器：`class`/`def`/`multiclass`/`let`/`foreach`/`dag` 语法 |
| `TGLexer.cpp` / `TGLexer.h` | 词法 |
| `Parser.cpp` | 新的编程入口 `llvm::TableGenParseFile(SourceMgr&, RecordKeeper&, …)`（供宿主程序内嵌解析） |
| `Main.cpp` | `llvm-tblgen` 驱动：`-o` 输出、`-d` 依赖文件、`-I` 包含路径等 cl 选项 |
| `TableGenBackend.cpp` / `TableGenBackendSkeleton.cpp` | 后端公共骨架（计时、头部注释） |
| `JSONBackend.cpp` / `DetailedRecordsBackend.cpp` / `SetTheory.cpp` | `-dump-json`、`-dump-records` 调试后端、`set` 运算支持 |
| `Error.cpp` / `TGTimer.cpp` / `StringMatcher.cpp` / `StringToOffsetTable.cpp` | 诊断/计时/字符串匹配与表压缩的公共件 |

入口分派：`utils/TableGen/llvm-tblgen.cpp`（仅 18 行，`main` → `tblgen_main`，:17-18）→
`utils/TableGen/Basic/TableGen.cpp` 的 `tblgen_main` 收集各后端注册的 `-gen-xxx` 选项。
每个后端**自注册**选项，例如 `-gen-dag-isel` 的注册点就是
`DAGISelEmitter.cpp:215`：`X("gen-dag-isel", "Generate a DAG instruction selector")`。

### 2.2 生成器后端集合（`llvm/utils/TableGen/`）

与指令选择直接或间接相关的后端（全部已核实存在；生成产物名以 x86 为例）：

| 后端 | 选项 | 生成物（build/lib/Target/X86/） | 内容 |
|---|---|---|---|
| `DAGISelEmitter.cpp` | `-gen-dag-isel` | `X86GenDAGISel.inc` | SDAG 匹配表（本篇主角，§2.5-§2.7） |
| `DAGISelMatcherGen.cpp` | （被上者调用） | — | 模式→matcher 树（`CheckOpcodeMatcher`/`EmitIntegerMatcher`…，`AddMatcher(new …)` 家族；ComplexPattern 按 `RootNodes` 生成多个尝试变体，:554-560） |
| `DAGISelMatcherOpt.cpp` | （被上者调用） | — | matcher 树优化（`OPC_SwitchOpcode` 压缩、scope 合并） |
| `DAGISelMatcherEmitter.cpp` | （被上者调用） | — | matcher 树→字节码；`OPC_EmitNode`/`OPC_MorphNodeTo` 输出点（:1204）；`OPC_*` 枚举的另一半在 `llvm/include/llvm/CodeGen/SelectionDAGISel.h:146-355` |
| `InstrInfoEmitter.cpp` | `-gen-instr-info` | `X86GenInstrInfo.inc` | opcode 枚举、`MCInstrDesc`（flags/操作数个数/隐式 def-use） |
| `RegisterInfoEmitter.cpp` | `-gen-register-info` | `X86GenRegisterInfo.inc` | 寄存器枚举、子父关系、`GR32`/`GR64` 类成员表 |
| `RegisterBankEmitter.cpp` | `-gen-register-bank` | `X86GenRegisterBank.inc` | GISel 寄存器 bank（GPR/FPR/VR） |
| `SubtargetEmitter.cpp` | `-gen-subtarget` | `X86GenSubtargetInfo.inc` | feature bits、调度模型消费表 |
| `SDNodeInfoEmitter.cpp` | `-gen-sd-node-info` | `X86GenSDNodeInfo.inc` | `SDNode` 属性（chain/glue/load-store 等位） |
| `CallingConvEmitter.cpp` | `-gen-callingconv` | `X86GenCallingConv.inc` | `CC_X86_64_C` 等序列 → `CCAssignFn` 函数 |
| `CodeEmitterGen.cpp` | `-gen-emitter` | （x86 **未用**：`lib/Target/X86/CMakeLists.txt` 无 `-gen-emitter`，编码器是手写的 `MCTargetDesc/X86MCCodeEmitter.cpp`；ARM/AArch64/RISC-V 等目标使用） | 编码位：从 `Encoding` 字段生成 opcode 字节与字段位置 |
| `AsmWriterEmitter.cpp` | `-gen-asm-writer` | `X86GenAsmWriter.inc`、`X86GenAsmWriter1.inc`（`-asmwriternum=1`） | ATT/Intel 两套打印函数（`X86.td:2354` `ATTAsmWriter`、:2358 `IntelAsmWriter`） |
| `AsmMatcherEmitter.cpp` | `-gen-asm-matcher` | `X86GenAsmMatcher.inc` | 汇编文本→`MCInst` 的匹配器（`InstAlias` 在此消费） |
| `FastISelEmitter.cpp` | `-gen-fast-isel` | `X86GenFastISel.inc` | FastISel call 参数模式 |
| `GlobalISelEmitter.cpp` | `-gen-global-isel` | `X86GenGlobalISel.inc` | GISel 的 `GIM_*` 匹配表 |
| `GlobalISelCombinerEmitter.cpp` | `-gen-global-isel-combiner` | `X86GenPre/PostLegalizeGICombiner.inc` | GICombiner 规则表 |
| `DecoderEmitter.cpp` / `DisassemblerEmitter.cpp` | `-gen-disassembler` | `X86GenDisassemblerTables.inc` | 反汇编决策表 |
| `X86FoldTablesEmitter.cpp` | `-gen-x86-fold-tables` | `X86GenFoldTables.inc` | 可内存折叠指令表 |
| `X86InstrMappingEmitter.cpp` | `-gen-x86-instr-mapping` | `X86GenInstrMapping.inc` | `InstrMapping`（含折叠表手工部分） |
| `PseudoLoweringEmitter.cpp` | `-gen-pseudo-lowering` | （x86 未用，其他目标用） | `COPY_TO_REGCLASS` 类伪指令展开 |
| `CompressInstEmitter.cpp` | `-gen-compress-inst` | （RISC-V 用） | 压缩指令映射 |
| `SearchableTableEmitter.cpp` | `-gen-searchable-tables` | （部分目标的声明式可查表；x86 构建目录无对应 `.inc`） | 声明式可查表 |
| `DFAPacketizerEmitter.cpp` / `ExegesisEmitter.cpp` / `InstrDocsEmitter.cpp` / `MacroFusionPredicatorEmitter.cpp` | 其余 `-gen-*` | — | VLIW 打包 / llvm-exegesis / 文档 / 宏融合 |

上述 `.inc` 文件在本地构建目录全部实测存在（见 §2.7 清单）。

### 2.3 目标描述体系：核心 class（`llvm/include/llvm/Target/`）

**注意一个与旧素材不同的事实**：`llvm/include/llvm/Target/` 下**没有 `TargetInstrInfo.td`**——
`class Instruction` 直接定义在 `Target.td` 里（:613）。目录内已核实的 `.td`：

| 文件 | 关键 class（行号为本地树实测） |
|---|---|
| `Target.td` | `class Register<string n, list<string> altNames = []>`(:173)、`RegisterWithSubRegs`(:250)、`class RegisterClass<string namespace, list<ValueType> regTypes, int alignment, …>`(:297)、`class Instruction : InstructionEncoding`(:613，含 `Outs/Ins/Pattern/Constraints/Defs/Uses/isPseudo/hasSideEffects/isCommutable/isReMaterializable…` 字段)、`RegisterOperand`(:1061)、`class InstAlias<string Asm, dag Result, int Emit = 1, string VariantName = "">`(:1898)、`class InstrMapping`(:2001) |
| `TargetSelectionDAG.td` | `SDTypeConstraint`(:21)、`class SDNode<string opcode, SDTypeProfile typeprof, …>`(:378)、`SDNodeXForm`(:1030)、`PatFrags`(:1092)、`PatFrag`(:1245)、`class Pat<dag pattern, dag result> : Pattern<pattern, [result]>`(:2533)、`class ComplexPattern<ValueType ty, int numops, string fn, …>`(:2541，`SelectFunc`(:2565) + `list<SDNode> RootNodes`(:2568) + `Complexity`(:2576) + `WantsRoot/WantsParent`(:2580/:2584)) |
| `TargetCallingConv.td` | `CallingConv`、`CCAction` 序列（assign to reg / promote / pass in stack…） |
| `TargetSchedule.td` | `Processor`/`SchedMachineModel`/`WriteRes` 系（B2 消费） |
| `TargetSubtarget.td` | `SubtargetFeature` |
| `TargetInstrPredicate.td` / `TargetMacroFusion.td` / `TargetItinerary.td` / `TargetPfmCounters.td` | 谓词/宏融合/行程/PMC（B2 与 MCA 消费） |

### 2.4 X86 家族 `.td` 全表（本地 `llvm/lib/Target/X86/` 实测，行数为该文件行数）

| 分组 | 文件（行数） | 内容 |
|---|---|---|
| 顶层 | `X86.td`(2,380) | Target 定义（`def X86 : Target` :2363）、SubtargetFeature（`Is64Bit` 等）、CPU 模型、`ATTAsmWriter`(:2354)/`IntelAsmWriter`(:2358) |
| 指令主入口 | `X86InstrInfo.td`(105) | **纯 include 枢纽，0 个 def**：依次 include Fragments/Predicates/Operands/Formats/Utils/GISel 与全部子系统 `.td`（:17-105） |
| 格式 | `X86InstrFormats.td`(314) | `class Format<bits<7>>`(:16)、`Pseudo/RawFrm/MRMSrcReg/MRMSrcMem…`(:20 起)、`class X86Inst`(:206)、`ITy`/`I`/`FPi` 等构造器 |
| 算术 | `X86InstrArithmetic.td`(1,526) | `LEA16r/LEA32r/LEA64_32r`(:26-45)、`BinOpRR_RF` 系 `defm ADD/SUB/CMP`(:1100 起)、`defm DIV/IDIV : Div<0xF7,…>`(:206-207) |
| 编译器专用与 Pat | `X86InstrCompiler.td`(2,402) | 伪指令（`ADJCALLSTACK*`、tls）+ `def : Pat` 集中地：如 `(shl 1) → ADD64rr`(:2004)、TLS 地址(:1374) |
| 条件 | `X86InstrCMovSetCC.td`(182) | `multiclass Cmov`(:16)、`SETCCr/SETCCm`(:145/:150，操作数 `ccode:$cond`)、APX `_EVEX` 变体 |
| 片段 | `X86InstrFragments.td`(1,084) | `SDNode`/`PatFrag`/`ComplexPattern` 定义：`X86add_flag : SDNode<"X86ISD::ADD", SDTBinaryArithWithFlags>`(:391)、`X86add_flag_nocf : PatFrag`(:820，内嵌 `hasNoCarryFlagUses` C++ 谓词)、`lea64addr : ComplexPattern<i64,5,"selectLEAAddr",…>`(:529)、`relocImm`(:544) |
| 工具 | `X86InstrUtils.td`(1,405) | 指令构造 class 库：`BinOpRR_RF`(:998，模式 `[(set RC:$dst, EFLAGS, (node RC:$src1, RC:$src2))]`)、`BinOpRM…`(:1022 起) |
| 操作数 | `X86InstrOperands.td`(561) | `class X86MemOperand`(:58)、`anymem`(:75)、`i64mem`(:86)、`lea64_32mem`(:522)；**旧素材提到的 `X86InstrMemory.td` 不存在**（更正）——内存操作数形态集中在本文件 |
| 别名 | `X86InstrAsmAlias.td`(942) | `def : InstAlias<"idiv{q}\t{$src, %rax|rax, $src}", (IDIV64r GR64:$src)>`(:544) 等汇编别名 |
| 寄存器 | `X86RegisterInfo.td`(866) | `def GR32 : RegisterClass<"X86", [i32], 32, …>`(:571)、`def GR64 : RegisterClass<"X86", [i64], 64, …>`(:582)、`X86RegisterBanks.td`(19) |
| 调用约定 | `X86CallingConv.td`(1,283) | `RetCC_X86_64_C`(:366)、`CC_X86_64_C`(:523)（对照 `../frame-lowering/calling-conventions-sysv.md`） |
| 调度 | `X86Schedule.td`(804) + `X86Sched*.td`/`X86Schedule*.td`（如 `X86SchedSkylakeClient.td` 1,743、`X86ScheduleZnver4.td` 2,021）+ `X86SchedPredicates.td` | 每微架构一个模型文件；**细节归 B2**（`../instruction-scheduling/README.md`），此处只确认存在与归属 |
| 谓词/GISel | `X86InstrPredicates.td`(278)、`X86InstrGISel.td` | `In64BitMode/HasNDD/NoNDD` 等谓词；GISel 等价模式 |

其余为子系统指令文件（`X86InstrSSE.td`、`X86InstrAVX512.td`、`X86InstrSystem.td`…共 40+ 个），
均在 `X86InstrInfo.td` 的 include 列表里，随 LLVM 版本增删。

### 2.5 一条真实 `Pat` 的完整旅程：`(add i32, i32)` → `ADD32rr`

x86 的 `add` 有一个容易误解的事实：**`ADD32rr` 没有显式 `def : Pat`**——模式长在指令
定义的 multiclass 链条里。逐步追踪（全部本地核实）：

```tablegen
// ① 指令定义：X86InstrArithmetic.td:1100-1101
defm ADD : ArithBinOp_RF<0x01, 0x03, 0x05, "add", MRM0r, MRM0m,
                         X86add_flag, add, 1, 1, 1>;
//       编码 0x01/0x03/0x05,  助记符,     带flags节点,  纯IR节点,  可交换/可三地址转换…

// ② 构造 class：X86InstrUtils.td:998-1003
class BinOpRR_RF<bits<8> o, string m, X86TypeInfo t, SDPatternOperator node, bit ndd = 0>
  : BinOpRR<o, m, …, (outs t.RegClass:$dst),
            [(set t.RegClass:$dst, EFLAGS,
             (node t.RegClass:$src1, t.RegClass:$src2))]>, DefEFLAGS, NDD<ndd>;
//  生成 def 32rr : BinOpRR_RF<0x01, "add", Xi32, X86add_flag>，名字拼接成 ADD32rr

// ③ 带 flags 的节点：X86InstrFragments.td:391-392
def X86add_flag : SDNode<"X86ISD::ADD", SDTBinaryArithWithFlags, …>;
```

旅程继续（构建期 → 运行期）：

| 步 | 发生什么 | 证据位置 |
|---|---|---|
| 1 解析 | `llvm-tblgen` 把 `X86.td`（include 链见 `X86InstrInfo.td`）解析成 `RecordKeeper`；`defm ADD` 展开（8/16/32/64 位 × rr/rm/ri × `_ND/_NF/_EVEX` 变体 × `_REV` 反编码形态） | `lib/TableGen/TGParser.cpp` |
| 2 类型推断 | `CodeGenDAGPatterns` 对 `[(set RC:$dst, EFLAGS, (X86add_flag …))]` 做 type inference | `utils/TableGen/Common/CodeGenDAGPatterns.cpp` |
| 3 matcher 生成 | `DAGISelEmitter::run`（`DAGISelEmitter.cpp`，类定义 :26-38）驱动 `DAGISelMatcherGen` 把模式编译成 matcher 树；`MorphNodeToMatcher : public EmitNodeMatcherCommon`（`DAGISelMatcher.h:1347`）是"命中即原地变形"节点 | `utils/TableGen/DAGISelMatcherGen.cpp` |
| 4 字节化 | `DAGISelMatcherEmitter` 把树写成 `OPC_*` 字节流（:1204 输出 `OPC_EmitNode`/`OPC_MorphNodeTo`），连同 `static const uint8_t MatcherTable[]` 写入 `X86GenDAGISel.inc`（本地 329,248 行，`OPC_MorphNodeTo` 出现 28,346 次） | 生成物 `build/lib/Target/X86/X86GenDAGISel.inc` |
| 5 运行期分派 | `SelectCodeCommon`（`SelectionDAGISel.cpp:3327`）解释字节流。生成表里 `TARGET_VAL(X86ISD::ADD)` 的分支（:54894 起）先 `OPC_RecordChild0`、`OPC_MoveChild1`+`OPC_CheckOpcode ISD::LOAD` 尝试**内存操作数折叠**，`OPC_CheckComplexPat0` 调 `selectLEAAddr` 系 C++ 匹配地址，最后 `OPC_MorphNodeTo2, TARGET_VAL(X86::ADD32rm)`；无 LOAD 孩子时落到寄存器形态分支（`ADD32rr`）。普通 `(add x, 1)` 走 `TARGET_VAL(ISD::ADD)` 分支（:1737/:8466）命中 `INC*` 系 | 同上生成物 + `selectiondag-route.md` §2.7 |
| 6 变形与发射 | `MorphNodeTo` 把 `ISD::add` 的 SDNode 原地变形成 `MachineSDNode`（`SelectionDAGISel.cpp:2914`），`InstrEmitter::EmitMachineNode` 落成 `MachineInstr` | `selectiondag-route.md` §2.9 |
| 7 打印 | `ADD32rr` 的 asm 字符串由 `ITy` class 拼接：`!strconcat(m, "{", t.InstrSuffix, "}\t", args)`（`X86InstrUtils.td:969`）——`m="add"`、`Xi32` 的后缀 `"l"`（:203）、参数模板 `defvar binop_args = "{$src2, $src1\|$src1, $src2}"`（:101，`{ATT\|Intel}` 双语法）；该字符串经 `-gen-asm-writer` 生成进 `X86GenAsmWriter.inc`，ATT 分支输出 `addl %esi, %edi` 形态 | `../mc-layer/asm-printer-and-mcinst.md` |

实测对照（本地 `build/bin/clang-24`，同一份 `add i32` 三种结果）：默认 `-O0` 下 x86 走
FastISel（24.x 的 `TargetPassConfig::addCoreISelPasses` 默认置 `O0WantsFastISel`，
`TargetPassConfig.cpp:850`，x86 未覆写），输出 `addl -8(%rbp), %eax`——这一条**不是**
匹配表选的；`-mllvm -fast-isel=0` 强制 SDAG 后输出 `addl %ecx, %eax`（寄存器形态
`ADD32rr` 分支命中，`ADD32rm` 折叠分支未命中）；`-O1`（SDAG + combine）为避免二地址
拷贝选 `LEA64_32r` 形态 → `leal (%rdi,%rsi), %eax`——后两者都出自这张表的不同模式分支。

### 2.6 `ComplexPattern` 与内存操作数（bcc 最该学的一段）

- `ComplexPattern`（`TargetSelectionDAG.td:2541`）= "这一撮操作数不按固定语法匹配，改调目标
  C++ 函数"。x86 用它承接全部地址匹配：`lea64addr`（5 元组 Base/Index/Scale/Disp/Segment，
  `X86InstrFragments.td:529`）、`relocImm`(:544)、`vectoraddr`（`WantsParent`，:539）。
  matcher 侧按 `RootNodes` 列表（`add, sub, mul, X86mul_imm, shl, or, xor, frameindex,
  X86WrapperRIP`）生成多个尝试变体（`DAGISelMatcherGen.cpp:554-560`）。
- 实现在 `X86ISelDAGToDAG.cpp`：`selectAddr`（:225 声明）→ `matchAddress`（:2123）→
  `matchAddressRecursively`（:220）把 DAG 子树逐步吸收进 `X86ISelAddressMode`。
  这是 x86 代码质量最重要的单点（地址成形），bcc 以独立的 AddressForming 阶段复刻其
  核心子集（`bcc-staged-selector.md`）。
- 内存操作数的**声明**侧是 `X86MemOperand` class（`X86InstrOperands.td:58`）+
  `anymem`/`i64mem` 实例，指令定义里写 `t.MemOperand:$src2`；打印由 `printMemReference`
  等函数名约定生成。

### 2.7 生成产物与构建接线（本地构建实测）

- 构建接线：`llvm/lib/Target/X86/CMakeLists.txt:5-26` 的 `llvm_tablegen(… -gen-xxx)` 逐条
  声明（`X86GenDAGISel.inc -gen-dag-isel` 在 :9；`X86GenAsmWriter1.inc -gen-asm-writer
  -asmwriternum=1` 在 :7；GICombiner 用 `-combiners="X86PreLegalizerCombiner"` 参数化）。
  例外：`llvm/lib/CodeGen/SelectionDAG/CMakeLists.txt:2-4` 用 `-gen-opt-parser-defs` 把
  `SelectionDAGOptions.td` 生成为 combiner 开关的 cl 解析代码。
- 本地构建目录 `/home/gc/llvm-project/build/lib/Target/X86/` 实测存在的生成物：
  `X86GenDAGISel.inc`(329,248 行)、`X86GenInstrInfo.inc`、`X86GenRegisterInfo.inc`、
  `X86GenSubtargetInfo.inc`、`X86GenSDNodeInfo.inc`、`X86GenCallingConv.inc`、
  `X86GenAsmWriter.inc`/`X86GenAsmWriter1.inc`、`X86GenAsmMatcher.inc`、
  `X86GenDisassemblerTables.inc`、`X86GenFastISel.inc`、`X86GenGlobalISel.inc`、
  `X86GenPre/PostLegalizeGICombiner.inc`、`X86GenRegisterBank.inc`、`X86GenFoldTables.inc`、
  `X86GenInstrMapping.inc`、`X86GenMnemonicTables.inc`、`X86GenExegesis.inc`。
- 生成物形态：`X86GenDAGISel.inc` 以 `GET_DAGISEL_DECL/BODY` 宏方式把 `SelectCode(SDNode*)`
  与 `MatcherTable[]` 一并给出（:5-50 的宏骨架），消费点是目标侧
  `X86ISelDAGToDAG.cpp:205` 的 `#include "X86GenDAGISel.inc"`。

### 2.8 调度与 ABI（一句带过）

`X86CallingConv.td` 的 `CC_X86_64_C`（:523）/`RetCC_X86_64_C`（:366）序列经
`CallingConvEmitter.cpp`（`-gen-callingconv`）生成 `X86GenCallingConv.inc` 的 `CCAssignFn`——
SysV 分类细节对照见 `../frame-lowering/calling-conventions-sysv.md`。调度模型
（`X86Schedule.td` + 每微架构一个 `X86Sched*/X86Schedule*.td`）经 `SubtargetEmitter.cpp`
（`-gen-subtarget`）生成 `X86GenSubtargetInfo.inc`，细节归 B2
（`../instruction-scheduling/README.md`）。

### 2.9 管线位置（构建期 vs 运行期）

TableGen **不在编译器运行管线里**：它跑在构建期（`llvm-tblgen -gen-dag-isel … -o
X86GenDAGISel.inc`），产物以 `static const uint8_t[]` 形态被编译器只读消费。运行期管线位置
仍是 `TargetPassConfig::addCoreISelPasses → addInstSelector → SelectionDAGISel →
SelectCodeCommon`（对照 `selectiondag-route.md` §2.2）——即 **`tablegen-target-description.md`
描述的是"表怎么来"，`selectiondag-route.md` 描述的是"表怎么跑"**，两篇共用同一个
`addISelPasses` 宿主入口。

### 2.10 record 语言速览（bcc 读 `.td` 语料所需的最小集）

bcc 没有自己的 `.td`，但 X86 `.td` 是种子模式的参照语料，读它只需六个构件（例子全部
本地核实）：

| 构件 | 语法 | 实测例子 |
|---|---|---|
| `class` | 参数化模板，`def` 时实例化 | `class BinOpRR_RF<bits<8> o, string m, X86TypeInfo t, SDPatternOperator node, bit ndd = 0>`（`X86InstrUtils.td:998`） |
| `def` | 一个具体 record，名字经 multiclass 前缀拼接成 `ADD32rr` | `defm ADD : ArithBinOp_RF<…>` 内的 `def 32rr`（`X86InstrArithmetic.td:648`） |
| `multiclass`/`defm` | 一次声明一族（x86 的 8/16/32/64 × rr/rm/ri × `_ND/_NF/_EVEX/_REV` 全靠它） | `multiclass Div`（`X86InstrArithmetic.td` `defm DIV: Div<0xF7,…>` :206-207） |
| `let` | 覆写字段 | `let Defs = [RAX, RDX, EFLAGS], Uses = [RAX, RDX]`（Div 展开体，:163-177）、`let hasSideEffects = 1`(:205) |
| `foreach` | 循环生成 | `foreach i = {8-15} in def FeatureReserveR#i : SubtargetFeature<…>`（`X86.td:35-40`） |
| `dag` | 模式树 `（操作符 操作数:$绑定, …)` | `[(set t.RegClass:$dst, EFLAGS, (node t.RegClass:$src1, t.RegClass:$src2))]`（`X86InstrUtils.td:1002-1003`） |

绑定语法 `$name` 把 dag 节点记录进"记录表"，供 result 端引用（`OPC_RecordChild*`/
`OPC_CheckSame` 字节码的来源，见 §2.5 步 3）；`{ATT|Intel}` 花括号是 asm 字符串的双语法
分支（`defvar binop_args = "{$src2, $src1|$src1, $src2}"`，`X86InstrUtils.td:101`）。

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状（已核实）

| 现状 | 位置 |
|---|---|
| bcc 无 TableGen、无 `*.td`、无任何生成器 | 仓库树（`include/bcc/` 仅 `as/ast/basic/codegen/common/ir/lex/parse/pp/sema/support`，无 `mi/`） |
| 指令"知识"目前只存在于汇编器一侧：助记符→操作数文本解析，再按指令族编码 | `src/as/parser.cc`（AT&T 文本→`Operand`）、`src/as/encoder.cc`（`bool Encode(std::string_view mnem, std::span<const Operand> ops)`，:99，内部按指令族分派 `EncodeAlu`(:157)/`EncodeTest`(:158) 等） |
| 寄存器名→编码的映射 | `src/as/register.cc` |
| 编译器侧没有指令描述：后端输出 `llc` 产生的 AT&T 文本，`as/` 只消费文本 | `docs/llvm_comparison/machine_codegen.md` |

### 3.2 与 LLVM 的取舍：概念保留，实现为 C++ 表（不引入 TableGen）

bcc 的决定（吸收 `instruction_selection.md` §4 的结论，按 bcc 视角重新论证）：

**保留的三个概念**：

1. **指令表是单一事实源**：每条 bcc 目标指令一条描述（名字、操作数形态、隐式 flags 读写、
   编码指引），选择模式引用表项名字而非内联描述——`MCIDesc` 数组（§4）。
2. **模式与指令定义分离**：`Pat` 有序表，先具体后一般（更受限的模式在前），对齐 TableGen
   匹配表的 specificity 排序语义（模式默认 `Complexity = NumOperands * 3`，
   `utils/TableGen/Common/CodeGenTarget.cpp:419-424`）。
3. **描述文件分层**：x86 的 `X86InstrInfo.td`（枢纽）→ 格式/片段/操作数/子系统的文件划分，
   在 bcc 对应"一个枢纽头 + 若干分类头"（§4.3）。

**不引入的与理由**：

| 不引入 | 理由（单目标、教学型、~100 条指令规模） |
|---|---|
| record DSL 与解析器（`lib/TableGen/` 级别的能力） | bcc 的表用 C++ 结构体数组/`constexpr` 表达即可，IDE 可跳转、断点可查，不需要先学一门语言 |
| matcher 编译器（模式→字节码） | 模式即 C++ 函数，顺序尝试；32 万行生成物换不来单目标模式表（~11 条种子）的任何收益 |
| `-gen-asm-writer/-gen-asm-matcher` 的打印/别名生成 | bcc 的 asm 文本只在差分测试中出现；打印器手写（B6），别名集极小（`int3`/`nop` 级别） |
| HwMode/predicate 体系 | 只有 x86-64 一个目标、无 feature 开关（SSE2 起步即有），谓词恒真 |

**"没有 TableGen"的代价与对策**（本篇的核心结论表）：

| 代价 | 后果 | 对策 |
|---|---|---|
| 无别名/打印表自动生成 | asm 语法与指令表可能失配 | 每条 `MCIDesc` 带规范助记符与操作数模板字段，打印器从表驱动生成文本；`as/` 金字节对照（llvm-mc 基线已有）锁住语法 |
| 模式表手工维护 | 漏模式 = 选择失败而不是编译错误 | 每条 `Pat` 带 `// X86: <.td 出处>` 注释 + §7 的模式覆盖矩阵（有 `llc` 参照答案兜底）；选择失败走显式 `unimplemented` 诊断，绝不静默 |
| 无编码位生成 | 编码知识在 `src/as/encoder.cc` 手写 | 保持现状：`Encode(mnem, ops)` 单入口已承担；指令表只存"编码族"标签，编码器按族分派（现有 `EncodeAlu`/`EncodeTest` 分派模式即是雏形） |
| 三方一致性（表/编码/打印）靠人 | 表改了忘改打印 | §7 的一致性测试：对表中每条指令，从描述自动打印文本 → `as/` 编码 → `llvm-mc` 反汇编 → 与描述回读比对 |

**与旧英文素材（`docs/llvm_comparison/instruction_selection.md`）不符、已按本地树更正的点**
（本文写作时逐条重新核实）：

| 旧素材说法 | 本地树（24.0.0git）事实 | 出处 |
|---|---|---|
| "x86 仍全级别默认 SDAG" | `-O0` 默认 FastISel（`setO0WantsFastISel(true)`），x86 未覆写 | `TargetPassConfig.cpp:850` + `-mllvm -fast-isel=0` 输出差异实测 |
| "`TargetInstrInfo.td` 存在（隐含）" | 不存在；`class Instruction` 定义在 `Target.td:613` | `llvm/include/llvm/Target/` 目录列表 |
| "模式源自 `DAGISelEmitter.cpp`（历史名），现已并入后端集合" | `DAGISelEmitter.cpp` 仍存在且是 `-gen-dag-isel` 顶层编排器，配 `DAGISelMatcherGen/Opt/Emitter` 三件套 | `DAGISelEmitter.cpp:26-38`（类定义）、:215（选项注册） |
| "x86 地址匹配走 `SelectAddr`" | 现为 `selectAddr` 声明（`X86ISelDAGToDAG.cpp:225`）+ `matchAddress`/`matchAddressRecursively`（:2123/:220）；`selectCompactAddr` 不存在 | 同左 |
| "内存操作数形态在 `X86InstrMemory.td`" | 该文件不存在；`X86MemOperand`/`anymem`/`i64mem` 在 `X86InstrOperands.td:58/:75/:86` | 同左 |
| "MVT 在 `llvm/CodeGen/`" | 已迁至 `llvm/include/llvm/CodeGenTypes/MachineValueType.h:36` | 同左 |

### 3.3 难点与风险

| 难点 | 说明 | 对策 |
|---|---|---|
| 模式优先级语义 | TableGen 的 specificity 排序是隐式契约，C++ 顺序表靠人排 | 表保持"具体→一般"评审纪律；每条模式必须先匹配失败才有资格轮到下一条（§7 断言） |
| 描述漂移 | LLVM `.td` 是活的语料，bcc 表与 24.x 的对应关系会过时 | 注释只记"出处文件+模式名"，不逐行抄；基线随 `clang-24` 固定（`selectiondag-route.md` §7） |
| 诱惑重建 DSL | 模式多了以后会想加宏/模板元编程 | 约定上限：模式表达力止步于"谓词 + 立即数检查 + 地址成形"，更复杂的走显式 C++ 分支（对齐 SDAG 中除法的 C++ 选择先例，`selectiondag-route.md` §2.10） |
| APX/NDD 变体污染 | x86 上游正在加 `_ND/_NF/_EVEX` 变体（`X86InstrUtils.td:998` 的 `ndd` 参数），照抄会翻倍表规模 | bcc 只定义 legacy 编码形态，其余显式不进表 |

## 4. 数据结构与 Class API 设计

### 4.1 LLVM 侧对照（已核实行号，供查阅）

```tablegen
// llvm/include/llvm/Target/TargetSelectionDAG.td
class Pat<dag pattern, dag result> : Pattern<pattern, [result]>;   // :2533
class ComplexPattern<ValueType ty, int numops, string fn,          // :2541
                     list<SDNode> roots = [], list<SDNodeProperty> props = [],
                     int complexity = -1> {
  string SelectFunc = fn;                                           // :2565
  list<SDNode> RootNodes = roots;                                   // :2568
  int Complexity = complexity;                                      // :2576
  bit WantsRoot = false;  bit WantsParent = false;                  // :2580 / :2584
}
// llvm/include/llvm/Target/Target.td
class Instruction : InstructionEncoding { /* Outs/Ins/Pattern/Defs/Uses/… */ }  // :613
class InstAlias<string Asm, dag Result, int Emit = 1, string VariantName = ""> { } // :1898
class InstrMapping { /* FilterClass/MapName/… */ }                 // :2001
class RegisterClass<string namespace, list<ValueType> regTypes, int alignment, …> { } // :297
```

### 4.2 bcc 侧规划：目标描述层（`include/bcc/mi/`，全部为规划）

```cpp
// 规划：include/bcc/mi/x86_instr_desc.hh —— 指令描述表（LLVM MCInstrDesc 的最小子集）
namespace bcc::mi {

/// 一条目标机器指令的静态描述。对齐 LLVM 的 MCInstrDesc（由 InstrInfoEmitter 从
/// Target.td 的 Instruction class 生成），bcc 改为手写 C++ 表。
struct MCIDesc {
  const char* mnemonic;          // 规范助记符（打印用，如 "add"；后缀 l/q 由打印器按宽度加）
  unsigned num_defs;             // 显式 def 数（div 双结果 = 2）
  unsigned num_operands;         // 显式操作数数
  bool writes_eflags;            // X86InstrUtils.td 的 DefEFLAGS
  bool reads_eflags;             // UseEFLAGS
  bool may_load;                 // 内存读（BinOpRM 类）
  bool may_store;
  bool is_commutable;            // X86InstrArithmetic.td:1100 传入的 CommutableRR
  enum class EncFamily : uint8_t { kAlu, kTest, kImul, kDiv, kMov, kLea, kJcc,
                                   kSetcc, kCmov, kPushPop, kCallRet } enc;
  // enc 交由 src/as/encoder.cc 的 Encode 族分派——bcc 不生成编码位。
};

/// 表本身：数组 + 下标枚举，保持 constexpr 可查（无运行期构建）。
extern const MCIDesc kX86InstrTable[];      // 条目顺序 = x86 opcode 枚举顺序
enum class X86Op : unsigned;                // ADD32rr, ADD32rm, LEA64_32r, IDIV64r, …
}  // namespace bcc::mi
```

```cpp
// 规划：include/bcc/mi/x86_patterns.hh —— 模式表（完整 match/build 定义归 bcc-staged-selector.md）
namespace bcc::mi {

/// Pat 的前向声明：每条模式 = 1 个 match 谓词 + 1 个 build 动作，有序数组
/// first-match-wins。具体签名、~11 条种子模式与 MemOperand 定义见
/// bcc-staged-selector.md §"模式表"；本文件只承载"目标描述角度"的分层：
/// x86_patterns.hh（模式）引用 x86_instr_desc.hh（指令表）的 X86Op 枚举，
/// 不允许反向依赖。
struct Pat;                                 // 定义见 bcc-staged-selector.md
extern const Pat kX86SeedPatterns[];        // 有序；条目注释必须带 .td 出处

/// 描述层入口（LLVM TargetLoweringBase 查询式 hook 的 C++ 表等价物）：
const MCIDesc& GetDesc(X86Op op);
bool IsLegalType(MVTy ty);                  // x86-64 对 bcc 类型集的合法性（i8 运算需提升等）
}  // namespace bcc::mi
```

### 4.3 描述文件的划分（对齐 `X86InstrInfo.td` 枢纽模式）

| bcc 规划文件 | 对应 LLVM `.td` | 内容 |
|---|---|---|
| `include/bcc/mi/x86_instr_desc.hh` | `Target.td`(`Instruction`) + `X86InstrInfo.td`（枢纽角色） | `MCIDesc` 表 + `X86Op` 枚举（§4.2） |
| `include/bcc/mi/x86_patterns.hh` | `X86InstrCompiler.td`/`X86InstrArithmetic.td` 的 `Pat` 部分 | 种子模式表（细节归 `bcc-staged-selector.md`） |
| `include/bcc/mi/x86_fragments.hh`（规划） | `X86InstrFragments.td` | 复用谓词：`HasNoCarryFlagUses`（对齐 :820 的 PatFrag 谓词）、`IsShiftedByConst` |
| `include/bcc/mi/x86_operands.hh`（规划） | `X86InstrOperands.td` | `MemOperand`（`MemOperand{base,index,scale,disp,is_rip}`，定义归 `bcc-staged-selector.md`）、寄存器类枚举 |
| `include/bcc/mi/x86_calling_conv.hh`（规划） | `X86CallingConv.td` | SysV 分类表（展开归 `../frame-lowering/calling-conventions-sysv.md`） |
| `src/as/encoder.cc`（现有，不动） | `CodeEmitterGen` 的对应物 | `Encode(mnem, ops)` 单入口编码 |

调用方向约束：`x86_patterns.hh → x86_instr_desc.hh`；`encoder.cc ← 打印/选择两侧`；
禁止 patterns 直接持有编码知识。

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/mi/x86_instr_desc.hh` | 新增（规划） | `MCIDesc`/`X86Op`（§4.2） |
| `include/bcc/mi/x86_patterns.hh` | 新增（规划） | `Pat` 表（定义归 `bcc-staged-selector.md`） |
| `include/bcc/mi/x86_fragments.hh`、`x86_operands.hh`、`x86_calling_conv.hh` | 新增（规划） | §4.3 分层 |
| `src/mi/x86_instr_table.cc`（规划） | 新增 | `kX86InstrTable` 数据定义 |
| `src/as/` | **不改** | 编码知识保持在 `Encode` 族 |
| `tests/unittest/mi/instr_table_test.cc`、`pattern_matrix_test.cc`（规划） | 新增 | §7 |
| `tools/`（如需一致性脚本） | 新增 `check_instr_consistency.py`（规划） | §7 #4 |

**不需要改**：`src/codegen/`、`src/ir/`、`src/as/`。

## 6. 命令行选项（Command-Line Options）

LLVM 侧（均为构建期/调试用，已核实）：

```sh
# 后端选择：llvm-tblgen -gen-dag-isel（注册于 utils/TableGen/DAGISelEmitter.cpp:215）
llvm-tblgen -gen-dag-isel -I llvm/include llvm/lib/Target/X86/X86.td -o /tmp/X86GenDAGISel.inc
# 其他常用：-gen-instr-info / -gen-register-info / -gen-subtarget / -gen-callingconv /
# -gen-asm-writer [-asmwriternum=1] / -gen-asm-matcher / -gen-disassembler / -dump-json
# 构建开关：LLVM_ENABLE_DAGISEL_COV（匹配覆盖率插桩）、LLVM_OMIT_DAGISEL_COMMENTS
#（cmake/modules/TableGen.cmake:157/:164）
# combiner 开关由 SelectionDAGOptions.td 经 -gen-opt-parser-defs 生成
#（llvm/lib/CodeGen/SelectionDAG/CMakeLists.txt:2-4）
```

bcc 对应：**无 TableGen、无生成期选项**；运行期可观测归 B1 的 MIR dump 与统计
（`bcc-staged-selector.md` §可观测性），本层不新增 CLI。

## 7. 测试与验证方案（Testing & Verification）

| # | 项目 | 方法 | 通过标准 |
|---|---|---|---|
| 1 | 指令表完备性 | `X86Op` 枚举 ↔ `kX86InstrTable` 长度/条目逐一断言 | 静态断言（表长度 = 枚举数） |
| 2 | 表→编码一致性 | 对表内每条指令：按 `mnemonic`+操作数模板拼 AT&T 文本 → `src/as/` 编码 → `llvm-mc --disassemble` 反汇编 → 回读比对 mnemonic/操作数 | 全表通过；`as/` 既有 llvm-mc 金字节基线保持全绿 |
| 3 | flags/内存属性抽查 | `writes_eflags` 等位与 `llvm-mc --show-encoding`/SDAG 行为对照抽测（ADD 写 flags、LEA 不写等） | 抽样无矛盾 |
| 4 | 模式覆盖矩阵 | 每条 `kX86SeedPatterns` 至少 1 个 C 用例，基准输出（`selectiondag-route.md` §7 T1/T2）中可见目标指令 | 矩阵无空格 |
| 5 | 模式优先级回归 | 对"具体→一般"相邻模式对，构造只有前一条能匹配的用例 | 前条命中、后条不误匹配 |
| 6 | 既有基线 | gtest 643 绿 + `as/` 金字节对照 + 执行 oracle | 不回归 |

## 8. 可观测性设计（Observability）

- LLVM 侧：TableGen 后端自带计时（`TableGenBackend.cpp` 公共骨架）；`-dump-json` /
  `-dump-records`（`lib/TableGen/JSONBackend.cpp` / `DetailedRecordsBackend.cpp`）可导出
  record 数据库检查模式展开结果；`LLVM_ENABLE_DAGISEL_COV` 生成的覆盖率计数可定位
  匹配表里"从未命中"的模式（`cmake/modules/TableGen.cmake:157`）。
- bcc 侧（规划）：`kX86InstrTable`/`kX86SeedPatterns` 提供 dump 接口（文本打印表内容与
  顺序），挂 B0 的 `--emit-mir` 系诊断旗标（不新增 CLI）；统计计数（命中模式名直方图）
  归 `bcc-staged-selector.md`；本层保证**每条命中可在日志里指回表条目下标**——这是
  生成物字节码做不到、手写表的天然优势。

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| T1 `x86_instr_desc.hh` + `kX86InstrTable` 首批条目（ADD/SUB/MOV/LEA/IDIV/SETcc/Jcc 系） | B0 的 `MachineInstr` 落地 | 头文件 + 数据定义 | §7 #1-#2 |
| T2 `x86_fragments.hh`/`x86_operands.hh`/`x86_calling_conv.hh` 分层 | T1 | 三头文件（含出处注释规范） | 评审：无编码知识进表 |
| T3 模式表骨架挂接（`kX86SeedPatterns` 前向 + 命中日志） | T1 + `bcc-staged-selector.md` T 系 | 骨架 + dump | §7 #4-#5 |
| T4 一致性脚本 `check_instr_consistency.py` | T1 | 脚本 + CI 接入 | 全表通过 llvm-mc 回读 |
| T5 引用与互链自检 | 全目录成文 | 本文 §1-§9 标题、链接核对 | 链接仅用全树清单路径；行号与 `/home/gc/llvm-project` 现树一致 |

完成定义：T1-T4 通过；`MCIDesc` 覆盖种子模式涉及的指令集；模式表每条带 `.td`/源码出处注释；
后续任何 x86 扩展（AVX 等）按 §4.3 分层加文件，不改动枢纽。

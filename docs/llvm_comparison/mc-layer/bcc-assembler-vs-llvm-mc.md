# bcc 汇编器与 llvm-mc 对照（bcc Assembler vs LLVM MC）

> 本篇是 MC 层唯一一篇**已实现-对照分析**：把 bcc 独立汇编器 `bcc-as`（`src/as/`，
> 已实现、gtest 覆盖，尚未接入编译管线）与 LLVM MC 的汇编器栈（`AsmParser`/
> `ELFAsmParser`/`X86AsmParser` → `MCStreamer` → `MCCodeEmitter`/`MCAsmBackend`/
> `ELFObjectWriter`，即 `llvm-mc` 工具的同一条路径）逐组件对照——解析、表达式求值、
> 编码、relaxation、fixup、ELF 写出、测试方法与诊断，全部落到真实代码的
> `file:line`。与设计稿不同，本篇 bcc 侧没有"方案"，只有"现状评估 + 可选补强方向"。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 对照分析（B6 / MC 层） |
> | LLVM 参照 | `llvm/lib/MC/MCParser/AsmParser.cpp`、`llvm/lib/MC/MCParser/MCAsmParser.cpp`、`llvm/lib/MC/MCParser/AsmLexer.cpp`、`llvm/include/llvm/MC/MCParser/MCAsmParser.h`、`llvm/include/llvm/MC/MCParser/AsmLexer.h`、`llvm/include/llvm/MC/MCAsmMacro.h`（`AsmToken`）、`llvm/lib/MC/MCParser/ELFAsmParser.cpp`、`llvm/lib/Target/X86/AsmParser/X86AsmParser.cpp`、`llvm/lib/Target/X86/MCTargetDesc/X86MCCodeEmitter.cpp`、`llvm/lib/MC/ELFObjectWriter.cpp`、`llvm/tools/llvm-mc/llvm-mc.cpp`、`llvm/test/MC/X86/` |
> | 依赖 | [./asm-printer-and-mcinst.md](./asm-printer-and-mcinst.md)（编码层对照）、[./object-file-emission.md](./object-file-emission.md)（fixup/ELF 写出对照） |
> | 被依赖 | M3 发射接入时的"能力补强清单"（§3.3）；`docs/llvm_comparison/mc-layer/README.md` 的组件索引 |
> | 优先级 | P1 |
> | 实现状态 | **已实现-对照分析**（bcc 侧对照对象：`src/as/lexer.cc`、`src/as/parser.cc`、`src/as/encoder.cc`、`src/as/mccontext.cc`、`src/as/elf_writer.cc`、`include/bcc/as/*.hh`、`bin/bcc_as.cc`、`tests/unittest/as/assembler_test.cc`） |
>
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；下文
> 所有路径与行号均在本地树逐条核实）；bcc = `main` 分支（5962468 之后）。

---

## 1. 阶段原理（Phase Overview）

### 1.1 两个"独立汇编器"的镜像关系

`llvm-mc -triple=x86_64-linux-gnu -filetype=obj a.s -o a.o` 与 `bcc-as -o a.o a.s`
解决同一个问题：把 AT&T x86-64 汇编文本变成 ELF64 `ET_REL` 目标文件。二者由相同
的功能层组成，只是分层哲学相反：

- **LLVM 把层次按"可替换性"切**：通用伪指令解析（`AsmParser`）、ELF 语义指令
  （`ELFAsmParser`，`MCAsmParserExtension`）、目标语法（`X86AsmParser`，
  `MCTargetAsmParser`）、目标编码（`X86MCCodeEmitter`）、目标放宽（`X86AsmBackend`）、
  对象格式（`ELFObjectWriter`）——每层都能为别的目标/格式复用；`llvm-mc`
  （`llvm/tools/llvm-mc/llvm-mc.cpp`）只是把这些工厂按 `-triple`/`-filetype` 拼装。
- **bcc 把层次按"最短路径"切**：`Lexer → Parser（语法+伪指令+操作数一体）→
  Encoder（助记符分发即编码）→ MCContext（节池/符号表/收缩）→ ElfWriter`，五件套
  一个 `main` 串完（`bin/bcc_as.cc:66-82`）。代价是换目标要动四层；收益是
  约 2500 行实现就能对 `llvm-mc` 做金字节级对齐（`tests/unittest/as/assembler_test.cc:3-5`）。

### 1.2 bcc 汇编器在编译器中的位置

```
bcc-cc1 -emit-ir → .ll → llc -filetype=asm → .s ──┐
                                                  ├→ bcc-as → .o → cc 链接
（未来 M3：bcc-cc1 -mbackend=native → .s 或直接 .o）┘
```

`as/` 目前只服务文本→ELF 这一段；M3 之后 `Encoder` 的编码机理被机器发射复用
（`Encoder::EncodeMI` 桥接，见 [./asm-printer-and-mcinst.md](./asm-printer-and-mcinst.md) §4.2）。
因此本篇的对照结论直接决定 M3 需要"补什么"（§3.3）。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 MCAsmParser 体系（关键文件与类）

| 文件 | 关键类/方法（行号已核实） | 职责 |
|---|---|---|
| `llvm/include/llvm/MC/MCParser/AsmLexer.h` | `class AsmLexer`（:43：token 缓冲、`LexToken()` :77、`Lex()` :93、Masm/HLASM 等方言开关） | 独立词法器（通用，非 x86 专属） |
| `llvm/include/llvm/MC/MCAsmMacro.h` | `class AsmToken`（:22）；`enum TokenKind`（:24-53：`Identifier`/`Integer`/`BigNum`/`String`/`EndOfStatement`/`Colon`/`Dollar`/`Percent`/`At`…） | 词法 token 模型 |
| `llvm/include/llvm/MC/MCParser/MCAsmParser.h` | `virtual bool Run(...)`（:187）；`parseIdentifier`（:284）；`parseExpression`（:310-311） | 解析器基类接口 |
| `llvm/lib/MC/MCParser/MCAsmParser.cpp` | `parseExpression` 默认实现（:135）及 `parseToken`/`parseEOL` 等 helper（:40-121） | 基类通用解析助手 |
| `llvm/lib/MC/MCParser/AsmParser.cpp` | `class AsmParser : public MCAsmParser`（:117）；`Run`（:955：prime lexer → 循环 `parseStatement`）；`parseStatement`（:1729）；`.byte/.word/.long/.quad` → `parseDirectiveValue`（:1978-2000 的 dispatch，声明 :566）；`DirectiveKindMap[".byte"]/.long/.quad`（:5663/:5668/:5671） | 通用解析器主循环与数据指令 |
| `llvm/lib/MC/MCParser/ELFAsmParser.cpp` | `class ELFAsmParser : public MCAsmParserExtension`（:33）；`Initialize` 里的 handler 注册（:52-78：`.text/.data/.bss/.rodata/.section/.size/.type/.weak/.local/.comm`…） | ELF 语义指令 |
| `llvm/lib/MC/MCParser/`（同目录） | `COFFAsmParser.cpp`/`DarwinAsmParser.cpp`/`MasmParser.cpp`/`WasmAsmParser.cpp`/`XCOFFAsmParser.cpp`/`GOFFAsmParser.cpp` | 其他对象格式/方言的扩展解析器（一句带过：同一 extension 机制的其余实例） |
| `llvm/lib/Target/X86/AsmParser/X86AsmParser.cpp` | `class X86AsmParser : public MCTargetAsmParser`（:91）；`MatchInstruction`（:141，内部 `MatchInstructionImpl` 为 TableGen 生成）；`parseInstruction`（声明 :1439，实现 :3462）；寄存器名匹配 `MatchRegisterName`（:1545）；AT&T/Intel 方言切换（:4992-4995） | x86 指令语法：操作数解析 + 助记符匹配 |
| `llvm/lib/Target/X86/MCTargetDesc/X86MCCodeEmitter.cpp` | `encodeInstruction`（:1525）等 | 编码（详见 object-file-emission.md §2.3） |
| `llvm/lib/MC/ELFObjectWriter.cpp` | `ELFWriter::writeObject`（:1010）、`recordRelocation`（:1331） | ELF 写出（详见 object-file-emission.md §2.2） |
| `llvm/tools/llvm-mc/llvm-mc.cpp` | `OutputFileType` 与 `-filetype`（:123-136）；`main`（:390）；`AssembleInput`（:361）内 `createMCAsmParser`（:366）+ 目标 `createMCAsmParser`（:368）→ `Parser->Run`（:385）；AssemblyFile 路径（:651-692）；ObjectFile 路径（:701-713）；`-show-encoding`（:71）；`--disassemble` 等 Action（:236-250） | llvm-mc 工具装配 |

### 2.2 执行流程调用链

llvm-mc `main`（:390）的一遍装配（省略 --disassemble 分支）：

```
createMCAsmInfo/MCRegisterInfo/MCSubtargetInfo/MCInstrInfo   [main 内，:490 起的工厂序列]
  └─（-filetype=asm：createMCInstPrinter + createAsmStreamer，:651-692）
     （-filetype=obj：createMCCodeEmitter + createMCAsmBackend
       + createMCObjectStreamer，:701-713）
AssembleInput                                                 [:361-385]
  ├─ createMCAsmParser(SrcMgr, Ctx, Str, MAI)                 [:366]
  ├─ TheTarget->createMCAsmParser(STI, *Parser, MCII)         [:368，x86 → X86AsmParser]
  ├─ Parser->setTargetParser(*TAP)                            [:380]
  └─ Parser->Run(NoInitialTextSection)                        [:381]
       └─ AsmParser::Run                                      [AsmParser.cpp:955]
            ├─ Out.initSections（初始 .text）                  [:959]
            ├─ Lex() 预取                                      [:962]
            └─ while (!Lexer.isNot(AsmToken::Eof))             [:989]
                 parseStatement(Info, nullptr)                 [:990 → :1729]
                   ├─ 标签：Identifier+Colon → emitLabel
                   ├─ . 开头 → DirectiveKindMap 查表 → parseDirectiveXxx
                   │    （.quad → parseDirectiveValue(8)，:1985-1987；
                   │     .section/.size/.type → ELFAsmParser handler）
                   └─ 助记符 → getTargetParser().parseInstruction [:3462]
                        └─ MatchInstruction(Operands, Inst, …)  [:141]
                             └─ 成功 → Out.emitInstruction(MCInst, STI)
                                  （对象流 → encodeInstruction；文本流 → printInst）
```

### 2.3 算法与数据结构

**词法**：`AsmLexer` 是一个通用 token 化器——`AsmToken::TokenKind`（`MCAsmMacro.h:24-53`）
比 bcc 的 `TokKind`（`include/bcc/as/token.hh:10-37`）宽得多：`BigNum`（>64 位）、
`Real`、`HashDirective`、方括号/花括号（Intel/AVX 伪前缀用）等；方言行为（Masm
整数、Motorola 整数、`@` 是否允许进标识符）是 lexer 的配置位
（`AsmLexer.h:60-73`）。token 携带 `APInt IntVal`，即任意精度整数在词法期就求值。

**表达式**：LLVM 的表达式是**完整 DAG**：`MCExpr` 的六个 kind
（`llvm/include/llvm/MC/MCExpr.h:37-44`：`Binary`/`Constant`/`SymbolRef`/`Unary`/
`Specifier`/`Target`），`parseExpression` 生成树，求值分三档——完全常量折叠
（`evaluateAsAbsolute`）、可重定位折叠（`evaluateAsRelocatable` 得 `MCValue`）、
布局期残余（`MCAssembler::evaluateFixup`）。bcc 的 `MCValue`
（`include/bcc/as/mcvalue.hh:21-31`）只保留 `addend + sym + sym2 + mod` 一种
"可重定位"形态：`sym - sym2` 只允许同节差（`parser.cc:184-195`），二元运算树
在 `ParseBinary`（:160-224）里边解析边折叠。

**助记符匹配**：`X86AsmParser::parseInstruction`（:3462）把源操作数逐个变成
`X86Operand`（含伪前缀 `{z}`、AT&T 尺寸后缀、`disp(base,index,scale)`），随后
`MatchInstruction`（:141）走 TableGen 生成的 `MatchInstructionImpl` 按
`availableFeatures` 与操作数形态查规则表——错误的"距离最近解释"重试逻辑
（:4541 起的多候选循环）是它解析质量高的关键。寄存器名解析
`MatchRegisterName`（:1545）查 TableGen 生成的全量寄存器名表。

**relaxation 与 ELF 写出**：见 [./object-file-emission.md](./object-file-emission.md)
§2.3（本文不重复，只引用结论：融合式前向 relax 循环 `MCAssembler.cpp:1135`；
`recordRelocation` 的 STT_SECTION 改写 `ELFObjectWriter.cpp:1394-1396`）。

### 2.4 管线位置

汇编器不在编译管线里：LLVM 中它有三种触发方式——独立 `llvm-mc`、集成汇编
（`clang -c foo.s`：前端把 `.s` 当输入直接进 MC 栈）、以及历史上"内联汇编最终也
汇入同一条流"。bcc 的 `bcc-as` 目前只有独立工具形态（`bin/bcc_as.cc:28`），编译
管线接入点是 M3 的 `.s` 调试路径或直接 `.o` 路径。

### 2.5 同一输入的编码对照实例

取四条"编码陷阱"指令（全部来自 bcc 金用例，`tests/unittest/as/assembler_test.cc:162-185`，
向量原始出处是 `llvm-mc`），看两侧如何得到同一字节：

| 输入（AT&T） | 字节 | 陷阱 | bcc 路径（file:line） | LLVM 路径（file:line） |
|---|---|---|---|---|
| `mov (%rsp), %rax` | `48 8b 04 24` | `%rsp` 基址必须走 SIB（base=100 特殊） | `EmitModRM` 的 `need_sib` 判定 + SIB 编码（`encoder.cc:211`、:233-263；SIB=`04 24`：scale=0,index=100,base=100）；金用例 ：165-166 | `emitMemModRMByte` 的 base==4/SIB 分支（`X86MCCodeEmitter.cpp:596` 起） |
| `mov (%r13), %rax` | `49 8b 45 00` | r13 既是 REX.B 扩展又强制 disp8=0（mod=01） | mod 选择：`base_is_bp`（`encoder.cc:215-223`）+ REX.B（:274-275）；金用例 ：167-168 | 同规则在 `emitMemModRMByte` 的 disp 选择与 REX 组装 |
| `movb %sil, %dil` | `40 88 f7` | spl/bpl/sil/dil **必须**有 REX；8 位操作不需 REX.W | `Reg::NeedsRex()`（`register.hh:34-36`）→ `need_byte_rex`（`encoder.cc:279-287`）；金用例 :181-183 | 寄存器表内建 REX 语义，`emitPrefix` 的 REX 决策 |
| `movb %ah, %al` | `88 e0` | 高字节寄存器**禁止** REX（与 REX.B 语义冲突） | `Reg::IsHigh8()`（`register.hh:37`）→ `forbid_rex`（`encoder.cc:282-289`）；金用例 :183-184 | 同规则（编码期寄存器类检查） |

四个用例两侧逐字节一致——这不是巧合：bcc 的金向量就是拿 `llvm-mc
-triple=x86_64-linux-gnu` 生成的（`assembler_test.cc:3-5`）。差异只发生在
"LLVM 还能编码而 bcc 报错"的方向（如 AVX/EVEX、`{z}` 伪前缀——`X86AsmParser.cpp:3468`
起解析的 `{}` 形态），bcc 的错误出口是 `Encode` 尾部的
"unknown or unsupported instruction"（`encoder.cc:851`）。

---

## 3. 当前项目的实现方案（Implementation Design）

> bcc 侧已实现，本节按约定改为：3.1 已实现现状评估；3.2 与 LLVM 的结构差异；
> 3.3 可选补强方向（M3 接入管线前需要的能力）。

### 3.1 已实现现状评估

`bcc-as` 主流程（`bin/bcc_as.cc:66-82`）：

```cpp
bcc::as::Lexer lexer(source);              // :66
bcc::as::MCContext ctx;                    // :67（初始节 = .text，mccontext.cc:204）
bcc::as::AsmDiag diag(display_name, lexer, std::cerr);   // :68
bcc::as::Parser parser(lexer, ctx, diag);  // :69
parser.Run();                              // :71（解析+编码，语句级错误恢复）
ctx.RelaxBranches();                       // :72（段内分支收缩 + 全量重排）
// :73-76 有错误则不写文件，exit 1
bcc::as::ElfWriter writer(ctx.sections(), ctx.symtab());  // :78
writer.WriteFile(output_path);             // :79
```

能力盘点（与 LLVM 层对应物的详细对照见 §3.2 表）：

- **词法**：`Lexer`（`include/bcc/as/lexer.hh:15`）行导向扫描，1 个 lookahead
  （`lexer.hh:22-23`）；数字进制在词法期求值（0x/0b/0o/十进制，
  `src/as/lexer.cc:168-192`）；`%reg` 单独成 token（:158-166）；`#` 注释到行尾
  （:77-79）；字符串/字符转义（:18-50）。
- **语句层**：`Parser::Run`（`src/as/parser.cc:309-325`）→ `ParseStatement`
  （:327-364）：前导标签（`name:`，:329-337）、赋值 `name = expr`（:342-348）、
  `.directive`（:351-353）、助记符（:354-358），错误恢复到行尾。
- **操作数**：`ParseOperand`（:277-303）识别 `$imm`/`%reg`/`disp(base,index,scale)`
  /`rip`/`*` 间接（`indirect` 位，`include/bcc/as/operand.hh:24`）。
- **表达式**：`ParseBinary` 优先级爬山（`parser.cc:13-27` 的 `PrecOf`），符号运算
  限制为 `sym+const`、`sym-const`、`sym-sym`（同节差在求值期或写出期折叠，
  :184-195 与 :43-55）。
- **指令**：`ParseInstruction`（:366-379）收集操作数后单点交给
  `Encoder::Encode`（`include/bcc/as/encoder.hh:28`）。`EmitEngine`（
  `src/as/encoder.cc:94`）覆盖：ALU 组（:339，含 0x83 imm8 短形式与累加器短形式
  :360-382）、mov 全形态（:451，含 `movabs` :473-477 与 `movq $imm32,%r64` 的
  C7 形式 :478-481）、mov-extend 族（:633）、shift 组（:575）、imul 三形态（:604）、
  push/pop（:541/:564）、call/jmp/jcc/setcc/cmovcc（:663-726）、ret/leave/nop/
  syscall/endbr64/cdqe 等 0 操作数指令（:738-758）。
- **ModRM/SIB/REX**：`EmitModRM`（:184-264）与 `EmitOp`（:266-303）实现完整
  x86-64 规则：mod=00/01/02 选择、`%rsp` 基址强制 SIB（:211）、纯 disp32 的
  SIB base=101（:204-209）、`%rbp/%r13` 强制 disp8=0（:215-223/:247）、`%rsp` 不得
  作 index（:200-201）、REX.W/R/X/B 组装（:287-296）、高字节寄存器禁 REX
  （:278-289）、spl/bpl/sil/dil 需 REX（`include/bcc/as/register.hh:34-36`）。
- **节与符号**：`MCContext`（`include/bcc/as/mccontext.hh:20`）节池按创建序保持
  （`mccontext.cc:206-216`）；`.section` 支持 name+flags+`@nobits`（`parser.cc:553-596`）；
  `.text/.data/.bss/.rodata` 快捷（:545-552）；`SymbolTable`（
  `include/bcc/as/symbol.hh:50`）创建序稳定；`.comm/.lcomm`（`parser.cc:485-525`）。
- **收缩**：`RelaxSection`（`mccontext.cc:54-200`）——发现（:74-105）、定点内循环
  （:122-139）、字节流重建+`old→new` 映射（:141-184）、符号/fixup 重排（:186-197）。
- **写出**：`ElfWriter::Build`（`elf_writer.cc:92-400`）——节符号（:95-107）、
  未定义 local 提升为 global（:109-113）、local/global 分组排序（:115-140）、
  fixup 判定与 `.rela` 生成（:142-213）、`.symtab/.strtab/.shstrtab`（:229-278）、
  文件布局与 header 回填（:292-397）。
- **测试**：`tests/unittest/as/assembler_test.cc`（338 行）——金字节（`EXPECT_ENCODES`
  宏 :107-108，向量对 `llvm-mc` 校验，文件头注释 :3-5）、relaxation 四例
  （:191-251）、外部引用重定位类型（:253-277，`RelocTypes` 读取器 :89-101）、
  ELF 头结构（:311-330）、诊断（:332-335）。

伪指令清单（bcc `ParseDirective`，`parser.cc:527-690`，与 LLVM 处理层的对应）：

| bcc 分支（行号） | 语义 | LLVM 处理层（file:line） |
|---|---|---|
| `.text/.data/.bss/.rodata`（:545-552） | 节切换（固定四节） | `ELFAsmParser` 专用 handler（`ELFAsmParser.cpp:52-55`） |
| `.section name,"flags",@type`（:553-596） | 通用建节（flags 字符 `awsxMS`；`@nobits`） | `parseDirectiveSection`（:389） |
| `.globl/.global/.weak/.local`（:597-602） | 绑定 | `parseDirectiveSymbolAttribute`（:69-70 注册） |
| `.type sym,@function/@object`（:603-620） | 符号类型 | `parseDirectiveType`（:64） |
| `.size sym,expr`（:621-634） | 符号大小（同节符号差折叠） | `parseDirectiveSize`（:62） |
| `.set/.equ/.equiv`（:635-644） | 符号赋值（绝对/同节） | `AsmParser` 内建（`DK_SET` dispatch） |
| `.byte/.value/.short/.word/.long/.int/.quad`（:645-652） | 定宽数据（`EmitData` :404） | `parseDirectiveValue(1/2/4/8)`（`AsmParser.cpp:1978-1988`） |
| `.ascii/.asciz/.string`（:653-656） | 字符串（`DoAscii` :432） | `parseDirectiveAscii`（:1974-1976） |
| `.zero/.skip/.space`（:657-670） | 填零/填值 | `parseDirectiveValue` 族 + fill |
| `.align/.balign/.p2align`（:671-674 → `DoAlign` :445） | 字节对齐/2^n 对齐（x 节自动 NOP） | `emitValueToAlignment`/`emitCodeAlignment`（`MCStreamer.h:851`） |
| `.comm/.lcomm`（:675-678 → `DoComm` :485） | 公共符号（`SHN_COMMON`）/局部 bss 放置 | `parseDirectiveComm`（ELF 分支） |
| `.file/.ident/.loc/.cfi_*/.addrsig/.weakref/.version`（:679-684） | **接受并忽略** | DWARF/CFI/元数据全量生成（`MCDwarf.cpp`、`MCELFStreamer` CFI 通道） |
| 其余未知指令（:686-689） | warning + 跳过 | 报 error（未知 directive） |

行为差异要点：bcc 对"未知指令"降级为 warning（利于吞掉 `llc` 产出的少量不认识
的伪指令），LLVM 严格报错——两种策略各有代价，接入管线时保持现状即可（`llc`
输出的伪指令集是有限且已知的）。

### 3.2 逐组件对照表

| 组件 | bcc（file:line） | LLVM（file:line） | 结构关系 |
|---|---|---|---|
| 词法 | `Lexer`（`include/bcc/as/lexer.hh:15`；`Lex` `lexer.cc:99`；进制 `:168-192`；寄存器 `:158-166`） | `AsmLexer`（`AsmLexer.h:43`；`LexToken` :77）+ `AsmToken::TokenKind`（`MCAsmMacro.h:24-53`） | **双方都有独立 lexer 类**；LLVM token 更宽（BigNum/Real/花括号），方言是配置位；bcc 把 `;` 当语句分隔（`token.hh:11`），LLVM 由 `MAI->getSeparatorString()`（`MCAsmInfo.h:140`）驱动 |
| 通用解析器 | `Parser`（`include/bcc/as/parser.hh:22`；`Run` `parser.cc:309`）与伪指令分派（:527-690）合一 | `AsmParser`（`AsmParser.cpp:117`；`Run` :955；`parseStatement` :1729；`.quad` dispatch :1985-1987、表 ：5663-5671） | bcc 一层；LLVM 两层——通用循环 + `MCAsmParserExtension` 机制 |
| ELF 语义指令 | 同上 `ParseDirective` 的 `.text/.section/.globl/.type/.size/.set/.byte…`（`parser.cc:545-690`） | `ELFAsmParser : MCAsmParserExtension`（`ELFAsmParser.cpp:33`；handler 注册 ：52-78，`.section` :58、`.size` :62、`.type` :64） | LLVM 用扩展类挂 handler（可换 COFF/Darwin/Masm——`llvm/lib/MC/MCParser/` 下同构文件）；bcc 硬编码 if-else 链 |
| 目标语法/助记符匹配 | `Encoder::Encode` 助记符分发（`encoder.hh:28`；`EmitEngine::Encode` `encoder.cc:732-852`：前缀/后缀剥离 ：806-820、cc 后缀表 ：64-74、alu 表 ：825-828） | `X86AsmParser : MCTargetAsmParser`（`X86AsmParser.cpp:91`）；`parseInstruction`（:3462）；`MatchInstruction`（:141，TableGen 规则）；寄存器 `MatchRegisterName`（:1545）；方言切换（:4992-4995） | bcc "解析即匹配即编码"（字符串 switch）；LLVM "解析→操作数对象→规则匹配→MCInst"。后果：bcc 无法表达无法从文本唯一确定的编码（如全部 AVX），也不产中间 `MCInst` |
| 编码器 | `EmitEngine`（`encoder.cc:94`）：`EmitModRM` :184、`EmitOp`/REX :266、`EmitOpcodeReg` :305、`EmitImm/EmitDisp32/EmitRel32` :112/:122/:132 | `X86MCCodeEmitter`（`X86MCCodeEmitter.cpp:340`）：`encodeInstruction` :1525、`emitMemModRMByte` :596（rip 偏置 ：663-679） | 同一编码规则的两种驱动方式：助记符+AT&T 操作数 vs `MCInst`+`TSFlags`；ModRM/SIB/REX 规则逐条等价（金用例见 §7） |
| 节/符号上下文 | `MCContext`（`mccontext.hh:20`）：`GetOrCreateSection` :28、`DefineLabel` :41、`RelaxBranches` :47；`SymbolTable`（`symbol.hh:50`） | `MCContext`（`MCContext.h`）：`getOrCreateSymbol` :484、`getELFSection` :557 + `MCAssembler`（relaxation 所有权在 `MCObjectStreamer.cpp:33-36`） | bcc 一个类管三件事（节池/符号/收缩）；LLVM 拆成 `MCContext`（命名/所有权）+ `MCAssembler`（布局/relax/求值） |
| fixup | `as::Fixup`（`section.hh:23-31`：`size/pcrel/sign_extend/trailing/is_branch`）；登记点 `EmitImm/EmitDisp32/EmitRel32`（`encoder.cc:112-137`）；`.quad sym - .` 的 pcrel 特判（`parser.cc:419-428`） | `MCFixup`（`MCFixup.h:65`：`Value` 表达式+`Offset`+`Kind`+`PCRel`）；登记点 `emitImmediate`/`emitMemModRMByte`（`X86MCCodeEmitter.cpp`） | bcc 用 4 个布尔/尺寸字段替代 LLVM 的 `Kind` 枚举；`trailing` ≈ rip 偏置；表达式→`MCValue` 已在解析期完成 |
| relocation 类型 | `RelType` 13 项（`reloc.hh:11-25`）+ `SelectReloc`（`elf_writer.cc:63-88`：分支缺省 PLT32，:74） | `X86ELFObjectWriter::getRelocType(64/32)`（`X86ELFObjectWriter.cpp:335/:107/:244`，`S_PLT`→PLT32 :213-215） | 子集关系；`GOTPCRELX/REX_GOTPCRELX` 等变体与 TLS 全族 bcc 缺位 |
| relaxation | `RelaxSection`（`mccontext.cc:54`：过滤 :74-98、定点 ：122-139、重建 ：141-184、重排 ：186-197） | `MCAssembler::relaxOnce`（`MCAssembler.cpp:1135`）+ `X86AsmBackend::relaxInstruction`（`X86AsmBackend.cpp:771`） | bcc 整节一次性、范围限段内 local 分支、跨对齐点不收缩（:65-70）；LLVM 融合式逐 fragment、含长立即数形式（`mayNeedRelaxation` `X86AsmBackend.cpp:732-737`） |
| ELF 写出 | `ElfWriter::Build`（`elf_writer.cc:92`）七步 | `ELFWriter::writeObject`（`ELFObjectWriter.cpp:1010`）+ `recordRelocation`（:1331） | bcc 同样做 STT_SECTION 改写（:189-200 ≈ `useSectionSymbol` :1265+）、local/global 分组；缺 COMDAT/group、`.symtab_shndx`、动态节、GNU 属性 |
| 寄存器表 | `kRegs` 70 项静态表（`src/as/register.cc:17-59`：GP 全宽窄变体 64 + rip 等）+ `LookupRegister`（:72）；REX 语义在 `Reg`（`register.hh:21-50`） | `MatchRegisterName`（`X86AsmParser.cpp:1545`）查 TableGen 全量表（含 FPU/向量/掩码寄存器） | bcc 只含 GP+rip（C 语料够用）；REX 规则的**知识**在 bcc 是类型系统的一部分（`RegClass`），LLVM 在编码期查表 |

### 3.3 能力差异结论与可选补强方向

**能力差异结论**：

| 能力 | bcc 现状 | LLVM | 结论 |
|---|---|---|---|
| 目标/格式 | AT&T x86-64 + ELF64 单一目标（`bin/bcc_as.cc:1-5` 注释即定位） | 全目标全格式（同一 MC 栈按 `-triple` 拼装） | bcc 定位即单目标，无需通用化 |
| 表达式 | `MCValue` = `sym ± sym + addend + @mod`（`mcvalue.hh:21-31`），二元式边解析边折叠（`parser.cc:160-224`） | `MCExpr` 六类 DAG（`MCExpr.h:37-44`），解析/求值/布局三段 | bcc 的深度对 C 编译器输出（`lea`、`.quad x`、`.size f, end-f`、`jmp .L`）足够；`x@GOT+4` 类组合 addend 已支持（`mcvalue.addend`） |
| `.cfi_*` / 调试伪指令 | 接受并忽略（`parser.cc:679-684`：`.cfi_startproc/.cfi_endproc/.cfi_*/.file/.loc/.addrsig/.weakref`） | `CFI_INSTRUCTION`/`MCDwarf.cpp` 全量生成 | 方向自洽；接入管线后若省略帧指针则需补（见下） |
| 对齐 | `.align/.balign/.p2align`（字节/2^n，含 fill 与 max-skip；`parser.cc:445-483`），x 节用多字节 NOP（`mccontext.cc:31-49`） | `emitValueToAlignment`（`MCStreamer.h:851`）+ `FT_Align`/`FT_PrefAlign` fragment | 语义等价；bcc 的 `AlignPoint` 让收缩后填充可重算（`assembler_test.cc:233-251`） |
| 指令覆盖 | ALU/mov/movx/shift/imul/push/pop/call/jmp/jcc/setcc/cmovcc/lea/test/ret 等（§3.1 清单） | 全 x86（含 AVX-512/APX） | bcc 覆盖 = C 语料所需集；未知助记符报错（`encoder.cc:851`） |
| 测试方法 | 金字节断言，向量由 `llvm-mc -triple=x86_64-linux-gnu` 一次性校验（`assembler_test.cc:3-5`），运行期 hermetic | `llvm/test/MC/X86/`（475 个文件）FileCheck 式：`RUN: llvm-mc -show-encoding` + `// CHECK: encoding: [..]`（如 `llvm/test/MC/X86/x86-64.s:1-5`） | 方法同源（都锚定 `llvm-mc`）；bcc 把参照"烘焙"进 gtest，换取无 LLVM 依赖的 CI |

**可选补强方向**（M3 接入编译管线时评估；每项独立、按需取用）：

1. **最低限度 unwind 或显式声明**：`-fno-omit-frame-pointer`（bcc 现行纪律）下
   不需要 `.cfi`；若未来允许省略帧指针，需至少发射 `.cfi_def_cfa_offset/.cfi_offset`
   三四条，或改用 `.note.GNU-stack` 级的显式"no unwind"声明——当前 `llc` 产出的
   `.s` 中的 `.cfi_*` 被 bcc 忽略（`parser.cc:679-684`），链出的 `.o` 无 eh_frame，
   抛异常穿越 bcc 编译的帧是**未定义行为**，这一点必须写进文档与 M3 决策。
2. **`.reloc` 直通与 relocation 边界收紧**：`RelModifier::kGOT/kGOTOFF`
   已能解析进 `MCValue`（`parser.cc:29-39`）但 `SelectReloc` 无对应分支
   （`elf_writer.cc:63-88`）——要么补 lowering，要么解析期报错，二选一；
   另可加 `.reloc` 指令直通（对应 LLVM `FirstLiteralRelocationKind` 通道，
   `MCFixup.h:25`）供测试注入任意重定位。
3. **诊断升级**：`AsmDiag`（`include/bcc/as/diagnostic.hh:17-45`）只有
   `file:line:col: error: msg` + 计数；补"note: 扩展候选"风格（LLVM 的
   `MatchInstruction` 多候选诊断，`X86AsmParser.cpp:4541` 起）与
   `-W` 级别（如"分支可收缩"提示），接入编译管线后与前端诊断共用退出码约定。
4. **集成汇编入口**：若 M3 选择"`.s` 调试路径"，给 `bcc-as` 加 `--filetype=asm`
   回显（语义 = 解析+打印），即可用 bcc 自己的文本出口做差分闭环；
   LLVM 里对应 `llvm-mc` 默认路径（`llvm-mc.cpp:651-692`）。
5. **`addend 语义回归用例`**：`trailing` 与 `pcrel` 组合（分支 + rip-相对带尾随
   立即数）是 addend 计算最容易错的地方（`section.hh:19-22` 的注释与
   `elf_writer.cc:178-187`、:202 的两处 `f.size + f.trailing`），建议像 LLVM 的
   `Relocations/x86-64.s` 一样固化一组金用例。

---

## 4. 数据结构与 Class API 设计

本篇无新设计（已实现）；此节给出两侧核心结构的**对照定义**，供读代码时定位。

### 4.1 bcc 已实现（引用面）

```cpp
// include/bcc/as/token.hh:10-37 —— 词法类别（:11 `;` 即语句分隔；:35 lone '.'）
enum class TokKind : uint8_t { kEof, kNewline, kIdentifier, kRegister,
                               kNumber, kString, kDollar, kLParen, /* … */ };
// include/bcc/as/lexer.hh:15 —— Next/Peek/GetLineCol（诊断行号）
class Lexer { /* src/as/lexer.cc:54-248 */ };
// include/bcc/as/operand.hh:11/22 —— kReg/kImm/kMem + indirect/rip
enum class OperandKind : uint8_t { kNone, kReg, kImm, kMem };
// include/bcc/as/mcvalue.hh:21 —— 符号表达式求值终点
struct MCValue { int64_t addend; Symbol* sym; Symbol* sym2; RelModifier mod; };
// include/bcc/as/register.hh:10-50 —— REX 语义内建的类型
enum class RegClass : uint8_t { kNone, kGpr8, kGpr8h, kGpr16, kGpr32, kGpr64, kRip };
// include/bcc/as/encoder.hh:19 —— 编码单入口（AT&T 助记符+操作数→节字节+fixup）
class Encoder { bool Encode(std::string_view mnemonic, std::span<const Operand>, uint32_t loc); };
// include/bcc/as/mccontext.hh:20 —— 节池/符号表/当前节/收缩
class MCContext { /* GetOrCreateSection/DefineLabel/RelaxBranches */ };
// include/bcc/as/section.hh:23/35/44 —— fixup、对齐点、节体
struct Fixup { uint64_t offset; MCValue value; uint8_t size; bool pcrel;
               bool sign_extend; uint8_t trailing; bool is_branch; };
// include/bcc/as/elf.hh:113 —— 写出（Build 七步，src/as/elf_writer.cc:92）
class ElfWriter { bool Build(std::vector<uint8_t>& out); bool WriteFile(const std::string&); };
```

### 4.2 LLVM 对照（引用面）

```cpp
// llvm/include/llvm/MC/MCAsmMacro.h:22 —— token（kind 枚举 :24-53）
class AsmToken { /* StringRef Str; APInt IntVal; */ };
// llvm/include/llvm/MC/MCParser/MCAsmParser.h:187/:284/:310 —— 解析器接口
class MCAsmParser { virtual bool Run(...); virtual bool parseIdentifier(StringRef&);
                    virtual bool parseExpression(const MCExpr *&Res, SMLoc&); };
// llvm/include/llvm/MC/MCExpr.h:37 —— 表达式 DAG 的六类节点
enum ExprKind : uint8_t { Binary, Constant, SymbolRef, Unary, Specifier, Target };
// llvm/include/llvm/MC/MCFixup.h:65 —— fixup（Kind 承载尺寸/pcrel/目标 kind）
class MCFixup { const MCExpr *Value; uint32_t Offset; MCFixupKind Kind; bool PCRel; };
// llvm/lib/Target/X86/AsmParser/X86AsmParser.cpp:91 —— 目标语法层
class X86AsmParser : public MCTargetAsmParser { /* parseInstruction :3462 / MatchInstruction :141 */ };
```

结构对应关系（bcc ↔ LLVM）：`TokKind`↔`AsmToken::TokenKind`；`MCValue`↔`MCValue`
（LLVM 同名类，是 `MCExpr` 求值产物；bcc 直接用它当"表达式"）；`as::Fixup`↔
`MCFixup`（`Kind`↔四字段）；`as::Symbol`↔`MCSymbolELF`；`as::Section`↔
`MCSectionELF`（+fragment 列表）；`ElfWriter`↔`ELFObjectWriter`+`ELFWriter`。

---

## 5. 文件变更清单（File Changes）

本篇为对照分析，不直接产生实现变更；若采纳 §3.3 的补强方向，涉及的文件：

| 路径 | 变更 | 对应方向 |
|---|---|---|
| `src/as/parser.cc` | `.reloc` 直通分支；未知 `@modifier` 改为报错（`parser.cc:29-39` 现返回 `kNone` 后仅告警 ：120-122） | §3.3-2 |
| `src/as/elf_writer.cc` | `SelectReloc` 覆盖 `kGOT/kGOTOFF` 或解析期拒绝（`elf_writer.cc:63-88`） | §3.3-2 |
| `include/bcc/as/diagnostic.hh`、`src/as/*.cc` | 诊断分级/扩展候选 note | §3.3-3 |
| `bin/bcc_as.cc` | `--filetype=asm` 回显模式 | §3.3-4 |
| `tests/unittest/as/assembler_test.cc` | trailing×pcrel 金用例组；`.cfi` 忽略行为的显式断言 | §3.3-5、§3.3-1 |
| `docs/`（设计文档） | "异常穿越 bcc 帧 = 未定义"的决策记录 | §3.3-1 |

不改：`src/as/encoder.cc` 的既有编码路径、`src/as/lexer.cc`。

---

## 6. 命令行选项（Command-Line Options）

```sh
# bcc（已实现）：bin/bcc_as.cc:28-49
bcc-as [-o output.o] [input.s]        # 无输入读 stdin（:53-55），默认输出 a.out（:30）
                                      # 未知选项/缺参报错退出（:34-48）

# LLVM 对照
llvm-mc -triple=x86_64-linux-gnu a.s                 # -filetype 缺省 asm（llvm-mc.cpp:129-136）
llvm-mc -filetype=obj a.s -o a.o                     # 对象流（:701-713）
llvm-mc --show-encoding a.s                          # 编码注释（:71；文本流注释路径 MCAsmStreamer.cpp:2659）
llvm-mc --disassemble                                # 反汇编 Action（:236-250）
llvm-mc -masm=intel                                  # Intel 方言（X86AsmParser.cpp:4992-4995 的 dialect 切换）

# 测试入口
./build/tests/bcc_as_test            # gtest（金字节，hermetic）
llvm-lit -sv llvm/test/MC/X86/       # FileCheck 式（475 文件）
```

bcc 无 `-triple`（单目标）、无 `--show-encoding`（文本回显模式是 §3.3-4 的补强项）。

---

## 7. 测试与验证方案（Testing & Verification）

| 维度 | bcc `assembler_test.cc` | LLVM `llvm/test/MC/X86/` |
|---|---|---|
| 形态 | gtest + C++ 内嵌汇编写入（`Assemble()` helper，:43-70） | lit + `RUN:` 行 + FileCheck（`x86-64.s:1-5`：`RUN: llvm-mc -triple x86_64-unknown-unknown -show-encoding %s`） |
| 参照物 | 字节向量**一次性**对 `llvm-mc` 校验后固化（文件头注释 :3-5），CI hermetic | 每次运行都调 `llvm-mc` 自身（自洽性 + `--show-encoding` 注释） |
| 编码断言 | `EXPECT_ENCODES("movq %rax, %rbx", 0x48, 0x89, 0xc3)`（宏 ：107-108；用例 ：142-185） | `// CHECK: encoding: [0x48,0x89,0xc3]` |
| relax/对齐 | 专项 4 例：前向 local 收缩（:191-203）、后向 jcc（:205-215）、远跳保持 rel32（:217-231）、收缩后对齐重算（:233-251）、外部分支不收缩（:253-261） | 分散于 `X86/` 与 `X86/Relocations/`（`x86-64.s:1` 注释指向重定位测试）的语义覆盖 |
| 对象结构 | 自写 ELF 读取器（`RdU16/U32/U64` :73-85、`RelocTypes` :89-101）断言 `e_type/e_machine`（:311-330）与重定位类型（:259-260/:275-276） | `llvm/test/MC/X86/Relocations/` + `llvm-readelf`/`llvm-objdump`（RUN 行内调用） |
| 错误路径 | 未知指令报错计数（:332-335） | `CHECK-STDERR` 前缀类断言（`x86-64.s:5`） |
| 覆盖规模 | 338 行 / 约 20 用例（GP 子集） | 475 文件（全指令集） |

差异结论：方法同源（都锚定 `llvm-mc` 的编码输出），bcc 用"固化参照"换 CI 无依赖；
代价是参照不随 LLVM 演化自动更新——这对 bcc 反而是特性（编码语义以校验时刻为准）。
未来若加 §3.3-5 的 addend 金用例，可直接从 `llvm/test/MC/X86/Relocations/x86-64.s`
抄输入。

具体到代码，bcc 侧的金用例骨架（`tests/unittest/as/assembler_test.cc`）：

```cpp
// 金字节（对 llvm-mc 校验过的向量，:107-108 的宏 + :142-148 的用例）
EXPECT_ENCODES("movq %rax, %rbx", 0x48, 0x89, 0xc3);
EXPECT_ENCODES("movzbl %al, %eax", 0x0f, 0xb6, 0xc0);
EXPECT_ENCODES("imulq $3, %rcx, %rdx", 0x48, 0x6b, 0xd1, 0x03);

// relaxation + 对齐（:233-251）：分支收缩后 .p2align 4 的标签仍须落在 16 边界
EXPECT_EQ(a.text_syms["aligned"], 16u);
EXPECT_EQ(a.text[0], 0xeb);            // jmp 已从 e9 收缩为 eb

// 重定位类型（:263-277）：外部分支 = R_X86_64_PLT32(4)
EXPECT_EQ(RelocTypes(a.object), (std::vector<uint32_t>{4}));
```

对应的 LLVM FileCheck 形态（`llvm/test/MC/X86/x86-64.s:1-11`）：

```
// RUN: llvm-mc -triple x86_64-unknown-unknown -show-encoding %s > %t 2> %t.err
// RUN: FileCheck < %t %s
	monitor
// CHECK: monitor
// CHECK: encoding: [0x0f,0x01,0xc8]
```

两段骨架表达同一件事：**输入文本 → 断言编码/重定位输出**。差别在于断言执行者
（gtest 进程内 vs lit 子进程）与参照新鲜度（固化 vs 每次现算）。

---

## 8. 可观测性设计（Observability）

| 项 | bcc | LLVM |
|---|---|---|
| 诊断结构 | `AsmDiag`（`include/bcc/as/diagnostic.hh:17-45`）：`Error`/`Warning`，格式 `file:line:col: level: msg`（:34-39），错误计数供驱动器退出码（`bin/bcc_as.cc:73-76`） | `SourceMgr::PrintMessage` 体系（`SrcMgr::DK_Error/Warning/Remark`），经 `AsmParser` 的 `printError` 输出；行号由 `SMLoc`→`SourceMgr` 反查 |
| 行列映射 | `Lexer::GetLineCol` 线性回扫（`lexer.cc:235-246`） | `SMLoc` + buffer 的缓存式反查 |
| 错误恢复 | 语句级：`SkipToEndOfStatement`（`parser.hh:43`；用例 `parser.cc:319-321`），一次跑出多个错误 | 语句级：`parseStatement` 返回错误后继续 `Run` 循环（`AsmParser.cpp:990-1010`） |
| 匹配失败质量 | 单条 "unknown or unsupported instruction"（`encoder.cc:851`） | 多候选重试 + 距离最近操作数报告（`X86AsmParser.cpp:4541` 起的候选循环） |
| 统计 | 无（计数只有 `num_errors`） | `stats::Fixups`/`stats::RelaxationSteps`（`MCAssembler.cpp:149`/:1175）等 `-stats` 系列 |

补强方向见 §3.3-3：接入编译管线后，`bcc-as` 的诊断出口要与 `bcc-cc1` 的
`DiagnosticsEngine` 风格统一（同样的 `file:line:col` 格式已在
`diagnostic.hh:37-38`，缺的是严重级别与退出码的统一约定）。

---

## 9. 实施计划与验收标准

本篇的实现主体已完成（643 个 gtest 全绿中的汇编器子集）；剩余工作都是 M3 前的
收口项：

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| C1 修饰符边界收紧（§3.3-2） | — | `parser.cc`/`elf_writer.cc` 报错或 lowering | `.long x@GOT` 要么产出 `R_X86_64_GOT32` 要么解析报错；`@TPOFF` 明确报"reserved, unsupported" |
| C2 addend 金用例组（§3.3-5） | — | `assembler_test.cc` 新增 10 例（trailing×pcrel×符号组合） | 与 `llvm-mc -filetype=obj` + `llvm-readelf -r` 逐字段一致 |
| C3 `.cfi` 忽略行为显式化（§3.3-1） | — | 忽略列表断言用例 + 决策记录进 M3 文档 | 含 `.cfi_startproc/.cfi_endproc/.cfi_def_cfa` 的输入汇编通过且无 eh_frame；异常语义决策记录在案 |
| C4 `--filetype=asm` 回显（§3.3-4，可选） | — | `bin/bcc_as.cc` 选项 | `bcc-as --filetype=asm a.s` 输出经 `llvm-mc` 再汇编字节不变 |
| C5 诊断分级统一（§3.3-3，可选） | C1 | `AsmDiag` 严重级别 + note | 与 `bcc-cc1` 退出码约定一致；多错误一次报全 |

完成定义：C1–C3 完成即满足 M3"复用 `as/` 发射"的前置条件（`encoder.cc` 编码层、
`mccontext.cc` 收缩层、`elf_writer.cc` 写出层三件套不再有已知语义空洞）；C4/C5
随发射接入按需排期。

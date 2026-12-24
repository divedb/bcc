# 目标文件发射（Object File Emission）

> 本篇是 MC 层的第二篇：分析 LLVM 在 `-filetype=obj` 路径上如何把 `MCInst` 流变成
> 可链接的 ELF 目标文件——`MCAssembler` 的布局与 relaxation 收敛、`MCCodeEmitter`
> 的 x86 编码（ModRM/SIB/REX）、`MCAsmBackend` 的 fixup 求值与指令放宽、
> `ELFObjectWriter` 的符号表/重定位/节头写出——并给出 bcc 侧的对应设计：已实现的
> `Encoder`→`Section`+`Fixup`→`RelaxBranches()`→`ElfWriter` 链路与规划中"机器发射
> 直接产 `.o`"的双路径。文本打印侧归 [./asm-printer-and-mcinst.md](./asm-printer-and-mcinst.md)，
> 汇编器解析侧对照归 [./bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md)。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（B6 / MC 层） |
> | LLVM 参照 | `llvm/lib/MC/MCAssembler.cpp`、`llvm/include/llvm/MC/MCSection.h`（`MCFragment`）、`llvm/lib/MC/MCObjectStreamer.cpp`、`llvm/include/llvm/MC/MCCodeEmitter.h`、`llvm/lib/Target/X86/MCTargetDesc/X86MCCodeEmitter.cpp`、`llvm/include/llvm/MC/MCAsmBackend.h`、`llvm/lib/MC/MCAsmBackend.cpp`、`llvm/lib/Target/X86/MCTargetDesc/X86AsmBackend.cpp`、`llvm/lib/MC/ELFObjectWriter.cpp`、`llvm/lib/Target/X86/MCTargetDesc/X86ELFObjectWriter.cpp`、`llvm/include/llvm/MC/MCFixup.h`、`llvm/include/llvm/MC/MCExpr.h` |
> | 依赖 | [./asm-printer-and-mcinst.md](./asm-printer-and-mcinst.md)（对象流的入口：`MCObjectStreamer` 由 `createMCStreamer` 构造）、[../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（`MIOperand::kGlobal`→符号/重定位的来源） |
> | 被依赖 | [./bcc-assembler-vs-llvm-mc.md](./bcc-assembler-vs-llvm-mc.md)（`Fixup`/`RelType`/`ElfWriter` 的逐组件对照引用本篇结论） |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿）；bcc 已有 `as/` 对照（`Encoder` 的 fixup 登记、`MCContext::RelaxBranches`、`ElfWriter` 均已实现，见 §3.4） |
>
> 基线：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；下文
> 所有路径与行号均在本地树逐条核实）；bcc = `main` 分支（5962468 之后）。

---

## 1. 阶段原理（Phase Overview）

### 1.1 编码为什么不能"一遍完成"

`.s` 文本看似已经确定，但 `.o` 里的字节有**大小可变的量**：一条 `jmp` 到底用 `eb`
（rel8）还是 `e9`（rel32）取决于"向前跳多远"，而"多远"又取决于**后面**每条指令
的最终尺寸；`.p2align` 的填充量取决于前面所有指令收缩后的总长。所以对象发射必然
是一个**定点迭代**：先按当前假设编码/布局，发现位移放不下就放宽（relaxation），
再重新布局，直到不再变化。LLVM 把这个过程放在 `MCAssembler::layout()`
（`llvm/lib/MC/MCAssembler.cpp:669`），文件顶部注释自称
"Assembler Backend Implementation"（`MCAssembler.cpp:1`）。

bcc 的取舍是把问题**切小**：解析时就用固定的"分支一律 rel32"策略编码（
`EncodeJcc`/`EncodeCallJmp`，`src/as/encoder.cc:693` / :663），随后由一个独立的
整节收缩 pass `MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`）做"能短则短"
的单向收敛。两者的收敛语义不同（§2.3 vs §3.2 对照），但都遵守同一条不变式：
**任何尺寸变化之后，所有符号偏移、fixup 偏移与填充量必须一致地重算**。

### 1.2 从字节到文件

尺寸稳定之后还有"文件形态"层：符号按 local→global 分组写入 `.symtab`，未解析的
fixup 降级为 ELF 重定位（ELF x86-64 用 RELA，addend 显式），节体按对齐落位，
最后拼出节头表与 ELF header。LLVM 里这是 `ELFWriter::writeObject`
（`ELFObjectWriter.cpp:1010`）+ `ELFObjectWriter::recordRelocation`（:1331）；
bcc 里是 `ElfWriter::Build`（`src/as/elf_writer.cc:92`）一个函数按 (a)–(g) 七步做完。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 关键文件与类

| 文件 | 关键类/方法（行号已核实） | 角色 |
|---|---|---|
| `llvm/lib/MC/MCAssembler.cpp` | `layout()`（:669）、`layoutSection()`（:1122）、`relaxOnce()`（:1135，融合式前向布局）、`relaxFragment()`（:1079）、`evaluateFixup()`（:145）、`writeSectionData()`（:604）；文件头注释 ：1 | 布局/relaxation/求值/写出总控 |
| `llvm/include/llvm/MC/MCSection.h` | `class MCFragment`（:42）；`enum FragmentType`（:50-64）；`MCFillFragment`（:385）、`MCNopsFragment`（:412）、`MCOrgFragment`（:439）；`MCSectionELF` 在 `MCSectionELF.h:27` | fragment 模型（**24.x 已并入 MCSection.h**） |
| `llvm/lib/MC/MCObjectStreamer.cpp` | 构造函数持有 `MCAssembler`（:28-42；成员声明 `MCObjectStreamer.h:39`）；`emitInstruction`（:402）；`emitInstToData`（:451）；`emitInstToFragment`（:489）；`emitLabel`（:255） | 对象流：编码结果进节 |
| `llvm/include/llvm/MC/MCCodeEmitter.h` | `encodeInstruction(Inst, CB, Fixups, STI)` 纯虚（:35） | 编码接口 |
| `llvm/lib/Target/X86/MCTargetDesc/X86MCCodeEmitter.cpp` | `class X86MCCodeEmitter`（:340）；`encodeInstruction`（:1525）；`emitRegModRMByte`（:584）；`emitSIBByte`（:590）；`emitMemModRMByte`（:596） | x86 编码 |
| `llvm/include/llvm/MC/MCAsmBackend.h` | `getFixupKindInfo`（:118）；`applyFixup`（:135）；`mayNeedRelaxation`（:146）；`fixupNeedsRelaxationAdvanced`（:156）；`relaxInstruction(MCInst&)`（:162）；`evaluateFixup` 钩子（:125） | 汇编后端接口 |
| `llvm/lib/Target/X86/MCTargetDesc/X86AsmBackend.cpp` | `getFixupKindInfo`（:599）；`applyFixup`（:693）；`mayNeedRelaxation`（:732）；`fixupNeedsRelaxationAdvanced`（:741）；`relaxInstruction`（:771）；工厂 `createX86_32AsmBackend`（:1623）/`createX86_64AsmBackend`（:1643，注册于 `X86MCTargetDesc.cpp:854-857`） | x86 汇编后端 |
| `llvm/lib/MC/ELFObjectWriter.cpp` | `ELFWriter::writeObject`（:1010）；`ELFObjectWriter::executePostLayoutBinding`（:1190）；`useSectionSymbol`（:1265）；`recordRelocation`（:1331）；`usesRela`（:1407）；`ELFObjectWriter::writeObject`（:1426） | ELF 写出 |
| `llvm/lib/Target/X86/MCTargetDesc/X86ELFObjectWriter.cpp` | `getRelocType64`（:107）、`getRelocType32`（:244）、`getRelocType`（:335） | x86 fixup→`R_X86_64_*` 映射 |
| `llvm/include/llvm/MC/MCFixup.h` | `FirstLiteralRelocationKind = 2000`（:25）；`FK_NONE`/`FK_Data_*`/`FK_SecRel_*`（:37-46）；`class MCFixup`（:65：`Value` 表达式 + `Offset` + `Kind` + `PCRel`） | fixup 数据模型 |
| `llvm/include/llvm/MC/MCExpr.h` | `enum ExprKind`（:37-44：`Binary`/`Constant`/`SymbolRef`/`Unary`/`Specifier`/`Target`） | 符号表达式 DAG |

### 2.2 执行流程调用链

对象路径的运行期链条（文本/对象分叉点见 asm-printer-and-mcinst.md §2.2）：

```
MCObjectStreamer::emitInstruction(Inst, STI)                    [MCObjectStreamer.cpp:402]
  ├─ Backend.mayNeedRelaxation(Opcode, Operands, STI) 判定       [:436-441]
  │    不需要 → emitInstToData：encodeInstruction 编码后字节直接并入当前
  │              FT_Data fragment 的内容，fixup 挂到 fragment      [:451-470]
  │    需要   → emitInstToFragment：单指令一个 FT_Relaxable
  │              fragment（可变尺寸，等 relaxation）               [:489-513]
  │    -mc-relax-all 时强制放宽到定长再入 data（:443-445）
  └─（全部输入结束后，finalize 阶段）
MCAssembler::layout()                                           [MCAssembler.cpp:669]
  ├─ 节序号/子节链归并                                           [:675-694]
  ├─ layoutSection：逐 fragment 定 Offset（FT_Align 就地 relaxAlign）[:702-703 → :1122]
  ├─ while (relaxOnce(FirstStable) > 0)                          [:705-708 → :1135]
  │    融合式前向遍历：更新 F.Offset → relaxFragment(F)（非 FT_Data）
  │    → computeFragmentSize；尺寸变化则整节重来                  [:1140-1165]
  ├─ finishLayout（目标钩子，可能再 layoutSection 一轮）          [:710-716]
  ├─ Writer.executePostLayoutBinding()                           [:719 → ELFObjectWriter.cpp:1190]
  ├─ .reloc 指令的 fixup 登记                                     [:739 起]
  └─ 写文件：ELFWriter::writeObject                              [ELFObjectWriter.cpp:1010]
       ├─ writeHeader（ELF header）                              [:1020]
       ├─ 逐节 writeSectionData → MCAssembler::writeSectionData  [MCAssembler.cpp:604]
       │    └─ writeFragment（逐 fragment 把内容+已应用的 fixup 值写出，
       │        writeFragment 定义于 MCAssembler.cpp:423）
       ├─ createRelocationSection（.rela.* 生成；调用 :1046，
       │    实现 ELFWriter::createRelocationSection :675）
       ├─ 符号表/字符串表序列化（StrTabBuilder，:226/610/1091/1124）
       └─ writeSectionHeaders + 节头表                            [:939/876]
```

fixup 的两次处理时机（这是理解 MC 的关键）：

1. **relaxation 循环内**：`relaxFragment` 对每个候选 fragment 调
   `MCAssembler::evaluateFixup`（:145）——`Fixup.getValue()` 表达式经
   `evaluateAsRelocatable` 得到 `MCValue`，同节可解析（local、无 sub 符号）时算出
   绝对位移（`Value -= getFragmentOffset(F) + Fixup.getOffset()`，:179-181）并交给
   `fixupNeedsRelaxationAdvanced` 判断 rel8 放不放得下（`X86AsmBackend.cpp:741-760`）；
   放不下则 `relaxInstruction` 把 opcode 换成宽形式（x86 只有 rel8→rel32 一档，
   :771-779）。
2. **写出时**：仍解析不了的 fixup 由 `ELFObjectWriter::recordRelocation`（:1331）
   降级为重定位——`Type = TargetObjectWriter->getRelocType(Fixup, Target, IsPCRel)`
   （:1376-1378），local 定义符号按 `useSectionSymbol`（:1265）规则改经 STT_SECTION
   符号、把偏移折进 addend（:1394-1396），RELA 的 `FixedValue = 0`（:1403）。

### 2.3 算法与数据结构

**Fragment 模型（24.x 形态）**：`MCFragment` 是单一类 + `FragmentType` 判别枚举
（`MCSection.h:50-64`），15 个值逐项如下（以本地枚举为准，不取旧文档的说法）：

| `FragmentType` | 含义 | bcc 对应物 |
|---|---|---|
| `FT_Data` | 普通数据字节（`.byte/.quad`、不可放宽指令） | `Section::data_` 的字节（`include/bcc/as/section.hh:122`） |
| `FT_Relaxable` | 单条可放宽指令（x86 分支），内容在可变尾 | `Fixup{is_branch=true}` 所在的指令区段 |
| `FT_Align` | `.align` 填充 | `AlignPoint`（`include/bcc/as/section.hh:35`） |
| `FT_PrefAlign` | `.p2align` 的"预对齐"区域（函数级） | 无（bcc 只有一次落定的填充） |
| `FT_Fill` | `.fill/.space` 区域 | `Section::Fill`（`include/bcc/as/section.hh:91`） |
| `FT_LEB` | `.uleb128/.sleb128`（尺寸随值变化） | 无 |
| `FT_Nops` | `.nops` 指令 | `EmitNops`（`src/as/mccontext.cc:31-49`，供 `.p2align` 用） |
| `FT_Org` | `.org` 强制定位 | 无 |
| `FT_Dwarf`/`FT_DwarfFrame`/`FT_SFrame` | 调试/EH/栈帧节 | 无（bcc 无调试信息） |
| `FT_BoundaryAlign` | `-align-boundary` 的边界对齐垫片 | 无 |
| `FT_SymbolId` | `.symver`/符号 ID | 无 |
| `FT_CVInlineLines`/`FT_CVDefRange` | CodeView | 无 |

`MCFillFragment`/`MCNopsFragment`/`MCOrgFragment` 三个有专门子类
（`MCSection.h:385/:412/:439`），其余是同一基类按 Kind 解读。fragment 让"尺寸可变"
成为一等公民：relaxation 只是改写某个 fragment 的大小，位移重算交给布局循环。
bcc 用"整节字节缓冲 + 显式 `Fixup`/`AlignPoint` 偏移列表"表达同一信息——两者
可互相推导，代价是 bcc 的重建是 `O(节)` 而 LLVM 是 `O(fragment)`。

**入节路径的对照**：`MCObjectStreamer::emitInstToData`（:451）把
`encodeInstruction` 的字节 `appendContents` 进当前 fragment、fixup 挂 fragment；
bcc 的对应路径是 `EmitEngine::Emit8/EmitN`（`src/as/encoder.cc:103-104`）直接
`Section::AppendByte/AppendLE`（`include/bcc/as/section.hh:71-88`）、fixup 由
`EmitImm/EmitDisp32/EmitRel32`（:112-137）按 `MCValue::IsRelocatable()` 分支登记。
位置计数一侧是 `MCFragment::Offset`（布局期赋值），一侧是 `Section::Offset()`
（追加即增长，bss 节只计长度，:67-69）。

**融合式 relaxation**：`relaxOnce`（:1135）不是"全局反复重排"，而是一次前向遍历里
"更新偏移→放宽→量尺寸"，并用 `Stretch`（赋值 ：1148，`evaluateFixup` 里 ：184-189 使用）
补偿"前向引用的目标偏移还是旧值"的问题，直到一整节无变化。每节最多
`LayoutOrder` 轮（:1160-1164 的收敛护栏）。

**x86 编码**：`encodeInstruction`（`X86MCCodeEmitter.cpp:1525`）按 `TSFlags` 取
opcode/操作数偏差（`getOperandBias`，:1535），`emitPrefixImpl` 摆前缀，随后按
操作数形态走 `emitRegModRMByte`（:584）/`emitMemModRMByte`（:596）。后者就是
bcc `EmitModRM` 的 LLVM 版：`%rip` 基址 → ModRM mod=00 rm=101 + 符号化 disp32
（:613-623），并按"rip 相对的是下一条指令"给位移加 `-ImmSize` 偏置（:663-679）——
bcc `Fixup::trailing` 字段（`include/bcc/as/section.hh:29`）正是同一偏置的
bcc 形态。SIB/REX 规则与 bcc Encoder 逐条对应（§3.4 表）。

**fixup kind 与重定位映射**：`MCFixup` 的 Kind 有三段区间（`MCFixup.h:25-49`）：
`[0, FK_NONE)` 的目标私有 kind（x86 的 `reloc_riprel_4byte` 等，
`X86FixupKinds.h:17`起）、`FK_Data_*`/`FK_SecRel_*`、以及 `[2000, 4000)` 的
"字面重定位"（`.reloc` 指令直接写 `R_*` 值）。写出时 `getRelocType`
（`X86ELFObjectWriter.cpp:335`）按 `Specifier`（`@PLT`/`@GOTPCREL` 等后缀）+ 尺寸 +
pcrel 三元组查表：`S_None` + word64 → `R_X86_64_64` 或 pcrel 时 `PC64`（:118-121），
word32 → `32`/`32S`/`PC32`（:123-125），`S_PLT` → `R_X86_64_PLT32`（:213-215），
`S_GOTPCREL` → `GOTPCREL`/`GOTPCRELX` 族（:219-237）。

**符号表写出**：`ELFWriter::writeObject` 用 `StringTableBuilder` 收名（:226），
节体写完后统一 `finalize`（:1091）；`.symtab` 的 `sh_link` 指向 `.strtab`、
`sh_info` = 第一个 global 符号索引；COMDAT group、`.rela.*` 的 `sh_link`/`sh_info`
分别指 `.symtab` 与被重定位节。RELA vs REL 由 `usesRela`（:1407）按 ABI/选项决定
（x86-64 恒 RELA）。

### 2.4 管线位置

对象流的装配点与文本流同在 `CodeGenTargetMachineImpl::createMCStreamer`
（`CodeGenTargetMachineImpl.cpp:158`）的 `ObjectFile` 分支（:192-211）：
`createMCCodeEmitter` + `createMCAsmBackend` + `MAB->createObjectWriter(Out)`（内含
`ELFObjectWriter`，`MCAsmBackend::createObjectWriter` 按格式分派，
`llvm/lib/MC/MCAsmBackend.cpp:32-44`）→
`Target::createMCObjectStreamer(...)`。`MCObjectStreamer` 构造时即创建
`MCAssembler`（`MCObjectStreamer.cpp:33-36`）——所以"流"与"装配器"一一对应，
`llc -filetype=obj` 与 `llvm-mc -filetype=obj`（`llvm/tools/llvm-mc/llvm-mc.cpp:701-713`）
走完全相同的下游。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

bcc 侧的对象发射**已经实现**（独立汇编器形态，未接 MI）：

- 编码+fixup 登记：`Encoder::Encode`（`include/bcc/as/encoder.hh:28`）→
  `EmitEngine`（`src/as/encoder.cc:94`）；`EmitImm`（:112）、`EmitDisp32`（:122）、
  `EmitRel32`（:132）三个助手在遇到 `MCValue::IsRelocatable()` 时往
  `Section::AddFixup` 塞 `as::Fixup` 并落零字节；
- 收缩：`MCContext::RelaxBranches()`（`src/as/mccontext.cc:234`）对每节跑
  `RelaxSection`（:54）；
- 写出：`ElfWriter::Build`（`src/as/elf_writer.cc:92`）七步（:92-400）产出 ELF64
  `ET_REL`。
- 缺的：MI 入口（`Encoder::EncodeMI` 桥接，asm-printer-and-mcinst.md §4.2）与
  "直接从机器发射"的驱动路径。

### 3.2 取舍：bcc 的 relaxation 模型

| 维度 | LLVM `MCAssembler` | bcc `RelaxBranches` | 取舍理由 |
|---|---|---|---|
| 触发时机 | 布局期，逐 fragment 融合迭代（:1135） | 解析完成后一次性整节扫描（`bin/bcc_as.cc:72` 在 `parser.Run()` 之后调用） | bcc 的可变尺寸量只有"段内 jmp/jcc"一种，不需要通用逐 fragment 模型；一次扫描+定点内循环（`mccontext.cc:122-139`）已收敛 |
| 可放宽对象 | `FT_Relaxable` fragment（含长立即数形式：`mayNeedRelaxation` 还检查 expr 立即数，`X86AsmBackend.cpp:732-737`） | 仅"目标为同节已定义 local 符号、无修饰、不跨对齐点"的 jmp/jcc（`mccontext.cc:74-98` 的过滤） | bcc 立即数编码在解析时已按 `FitsInt8/FitsInt32` 选短形式（`encoder.cc:12-15`、:368），无需二次放宽；跨对齐点分支保持 rel32 是明确的安全简化（:65-70 注释） |
| 偏移重算 | 前向遍历 + `Stretch` 补偿旧前向引用（`if (Stretch)`，`MCAssembler.cpp:181-189`） | 显式 `old→new` 逐字节映射表 `new_of_old`，重建字节流后统一 remap 符号与非分支 fixup（`mccontext.cc:141-197`） | bcc 一次整节重建，无"半旧半新"状态，不需要 Stretch；代价是整节拷贝（语料级大小可忽略） |
| 对齐参与 | `FT_Align` 在布局循环内与 relaxation 相互影响（`relaxAlign`，:1126） | `AlignPoint` 先记 `offset`，收缩后重建时按新位置重算填充（`mccontext.cc:149-162`；回归 `assembler_test.cc:233-251`） | 同一语义，数据结构不同 |
| 放宽方向 | 只 rel8→rel32 单向（"distances only shrink"同样成立，:771 注释） | 只 rel32→rel8（收缩） | x86 位移单调性保证两者都不会震荡 |

**与 LLVM relax 循环的顺序差异要点**：LLVM 是"边布局边放宽"，bcc 是"先整体布局
（解析期完成），后整体收缩+重排"。语义差异只有一处需要记档：LLVM 允许一个对齐点
**之后**的分支因前面收缩而改变 rel8 可行性并继续迭代，bcc 直接把"跨对齐点的分支"
排除出可收缩集合（`mccontext.cc:65-70`），因此极端情况下 bcc 会保留一个 LLVM 会
收缩的 rel32——多 3 字节，不影响正确性。

### 3.3 `RelaxBranches()` 算法走读（已实现）

`RelaxSection`（`src/as/mccontext.cc:54-200`）四步，伪代码化：

```
RelaxSection(sec):
  if sec.is_bss(): return                              # :55-56
  align_offs = sec.aligns() 的偏移集                   # :59-60
  crosses_align(lo, hi) = [lo,hi) 内存在 AlignPoint    # :65-70（保守守卫）

  # (1) 发现可收缩分支                                   :74-105
  for f in sec.fixups():
      跳过 非 is_branch / 非 pcrel / size != 4         # :77
      跳过 带 @mod 或 sym2 的                            # :78
      目标须是 本节已定义 local 符号                      # :79-82
      由位移字段前面的字节识别形状：                      # :85-97
        data[off-1] == 0xE9          → jmp rel32（1 字节 opcode）
        data[off-2..-1] == 0F 8x     → jcc rel32（2 字节 opcode，cc=x&0x0F）
        其余（如 call 0xE8）不可收缩
      跨对齐点的分支不入集合                              # :98

  # (2) 定点内循环（只会收缩，故单调收敛）                 :122-139
  repeat until 无变化:
      new_start = old_start - savings_before(old_start)   # 之前所有已收缩分支省的字节
      label_new  = target_off - savings_before(target_off) - (前向时再减本分支将省的2字节)
      disp = label_new + addend - (new_start + 2)         # rel8 场：P = 新起点+2
      if -128 <= disp <= 127: 标记 is_short

  # (3) 重建字节流                                          :141-184
  old→new 逐字节映射 new_of_old[]；对齐点按新位置重算填充（NOP 或 fill），
  已收缩分支改写 opcode（EB / 0F+80|cc → EB / 70|cc）并按新尺寸落占位字节

  # (4) 重排                                                 :186-197
  非分支 fixup.offset 与已定义符号 offset 经 new_of_old 平移；
  分支 fixup 已在 (3) 中就位（:173-176）
```

与 LLVM `relaxOnce`（`MCAssembler.cpp:1135`）的对照读法：LLVM 的 (2) 与 (3) 是
融合在一次前向遍历里的（更新偏移→放宽→量尺寸），靠 `Stretch` 处理"前向引用的
目标偏移还是旧值"；bcc 把收缩判定与重建拆成两个整节 pass，用显式映射表替代
`Stretch`——正确性等价（回归 `tests/unittest/as/assembler_test.cc:191-251`），
语义边界是 §3.2 表中"跨对齐点不收缩"的保守化。

### 3.4 流程与难点

**机器发射直接产 `.o` 的设计**（吸收 `machine_codegen.md` §5.5，M3）：

```
双路径：
  MI 流 ──MIAsmPrinter──┬─(文本)─ AT&T .s ──bcc-as──> .o   （调试/对照路径）
                        └─(对象)─ Encoder::EncodeMI → Section+Fixup
                                   → MCContext.RelaxBranches() → ElfWriter::WriteFile
                                   → .o                          （主路径）
```

要点与难点：

1. **kGlobal → RelType 决策表**：发射时按调用/取址/rip-相对三类选初值——
   call/jmp 直接目标 → `Fixup{is_branch=true}`（写出时外部目标 → `PLT32`，
   `elf_writer.cc:74`）；rip-相对数据引用 → pcrel + `PC32`；`movabs` 立即数 →
   word64 `k64`（`encoder.cc:473-477`）。这与 `X86ELFObjectWriter::getRelocType64`
   的 `S_None`/`S_PLT` 分支一一对应（:118-121、:213-215），bcc 子集见 §4.2 表。
2. **符号差折叠**：`.size f, .Lend_f - f` 这类同节符号差在写出时折叠为常量
   （`elf_writer.cc:150-160`），跨节符号差直接报错——与 LLVM
   `recordRelocation` 的"Cannot represent a difference across sections"
   （`ELFObjectWriter.cpp:1361`）同一规则。
3. **局部符号经节符号引用**：bcc 把"已定义 local 符号"的重定位改经
   `STT_SECTION` 符号、偏移折进 addend（`elf_writer.cc:189-200`）——LLVM 同款
   逻辑在 `useSectionSymbol` + `Addend += getSymbolOffset(*SymA)`
   （`ELFObjectWriter.cpp:1394-1396`）。差异：LLVM 有 `RelocSectionSym` 选项
   控制范围（:1381-1386），bcc 无条件启用（链接器语义等价）。
4. **`.bss`/NOBITS**：bcc `Section::is_bss` 让 `AppendByte` 只计长度不存字节
   （`include/bcc/as/section.hh:67-83`）；写出时 NOBITS 不占文件空间
   （`elf_writer.cc:301-311`）。LLVM 在 `writeSectionData` 里对 BSS 节做
   "非零/带 fixup 即 fatal"检查（`MCAssembler.cpp:608-652`）——bcc 侧同类约束
   在 `Parser::EmitData` 里（nobits 节禁止初始化数据，`parser.cc:404-410`）。
5. **shstrtab/symtab 排序**：bcc 简化为"null → 节符号 → local 用户符号 →
   global/weak"（`elf_writer.cc:115-137`），`.L` 前缀局部标号不落表（:119-126）；
   LLVM 还处理 COMDAT group、`.symtab_shndx`、GNU 属性节等——bcc 单目标无需。

### 3.5 bcc 已有 `as/` 对照（简版；详解归 bcc-assembler-vs-llvm-mc.md）

| LLVM 组件 | bcc 实现 | 同构点 | 差异点 |
|---|---|---|---|
| `MCAssembler::layout`/`relaxOnce` | `MCContext::RelaxBranches` + `RelaxSection`（`src/as/mccontext.cc:54`） | 定点收敛、位移单调、对齐重算 | 一次整节重建 vs 融合前向迭代；范围限于段内分支 |
| `MCAssembler::evaluateFixup` | `ElfWriter::Build` 的 resolvable 分支（`src/as/elf_writer.cc:178-187`：`S->offset + addend - (offset + size + trailing)`） | `S+A-P` 同式，`P` 均指字段起点 | 时机不同：LLVM 在 relax 循环内反复求值，bcc 在写出时一次判定 |
| `MCCodeEmitter`（ModRM/SIB/REX） | `EmitEngine::EmitModRM/EmitOp/EmitOpcodeReg`（`src/as/encoder.cc:184/266/305`） | mod=0/1/2、SIB 强制条件、REX 位组装、高字节寄存器禁 REX | LLVM 查 `TSFlags` 表驱动，bcc 助记符分发驱动 |
| `MCFixup` | `as::Fixup`（`include/bcc/as/section.hh:23-31`） | offset/size/pcrel + 符号值 | `value` 是 `MCValue`（符号+addend）非表达式 DAG；`trailing` ≈ LLVM 的 `-ImmSize` 偏置 |
| `X86ELFObjectWriter::getRelocType` | `SelectReloc`（`src/as/elf_writer.cc:63-88`） | 尺寸/pcrel/修饰符 → `R_X86_64_*` | bcc 子集 13 种（`reloc.hh:11-25`）；无 TLSGD/DESC 等 |
| `ELFObjectWriter`/`ELFWriter` | `ElfWriter::Build`（`src/as/elf_writer.cc:92`） | 节符号、local→global 分组、RELA addend | 无 COMDAT/group/`.symtab_shndx`/动态节 |

---

## 4. 数据结构与 Class API 设计

### 4.1 fixup 结构对照（bcc 已实现侧为权威）

```cpp
// bcc（已实现）：include/bcc/as/section.hh:23-31
struct Fixup {
  uint64_t offset = 0;      // 字段起点在节内的偏移（= LLVM MCFixup::Offset）
  MCValue value;            // sym + sym2 + addend + mod（= MCFixup::Value 的 bcc 子集）
  uint8_t size = 4;         // 字段宽（= FK_Data_1..8 / PC8..PC64 的尺寸维度）
  bool pcrel = false;       // （= MCFixup::PCRel，MCFixup.h:107）
  bool sign_extend = false; // R_X86_64_32S 偏好（= X86ELFObjectWriter 的 RT64_32S）
  uint8_t trailing = 0;     // 字段之后的指令尾长；P = offset + size + trailing
  bool is_branch = false;   // 未解析分支 → R_X86_64_PLT32（elf_writer.cc:74）
};
```

对照 `llvm/include/llvm/MC/MCFixup.h:65` 的 `MCFixup`：`Value`（`MCExpr*`）、
`Offset`、`Kind`、`PCRel`。语义映射：bcc 的 `(size, pcrel, sign_extend, mod)`
四元组承担 LLVM `Kind` 的全部信息量；`trailing` 对应 `X86MCCodeEmitter.cpp:663-679`
rip-相对的 `-ImmSize` 偏置。

### 4.2 重定位类型映射表（bcc `SelectReloc` vs `X86ELFObjectWriter`）

| 场景 | bcc `RelType`（`reloc.hh:11-25`） | LLVM（`X86ELFObjectWriter.cpp` 行号） |
|---|---|---|
| `.quad sym`（word64 绝对） | `k64`=1 | `R_X86_64_64`（:121） |
| `.long sym`（word32 绝对） | `k32`=10 / `k32S`=11（`sign_extend`） | `R_X86_64_32`/`32S`（:123-125） |
| `.word/.byte sym` | `k16`=12 / `k8`=14 | `R_X86_64_16`/`8`（:127-129） |
| word64 pcrel | `kPC64`=24 | `R_X86_64_PC64`（:121） |
| word32 pcrel（数据） | `kPC32`=2 | `R_X86_64_PC32`（:123） |
| word32 pcrel（分支/`@PLT`） | `kPLT32`=4 | `R_X86_64_PLT32`（`S_PLT`，:213-215） |
| `@GOTPCREL` | `kGOTPCREL`=9 | `R_X86_64_GOTPCREL`/`GOTPCRELX` 族（:219-237） |
| `.long sym@GOT`/`@GOTOFF`/`@TPOFF` | 仅记录修饰符（`reloc.hh:29-36`），写出路径未全部 lowering | `GOT32`/`GOTOFF64`/`TPOFF32`（:137/:149/:156） |
| —（bcc 无） | — | TLSGD/TLSLD/TLSDESC/PLTOFF/SIZE 系列（:200-240） |

### 4.3 `ElfWriter` 输出结构（已实现，引用面）

- ELF header 回填：`src/as/elf_writer.cc:373-397`（`ET_REL`/`EM_X86_64`，常量
  `include/bcc/as/elf.hh:19-28`）；
- 节序：内容节 `[1..N]` → `.rela.*`（仅有 reloc 的节，:215-222）→ `.symtab` →
  `.strtab` → `.shstrtab`（:224-227）；
- `.symtab`：`sh_link=`strtab 索引、`sh_info=`第一个 global（:364-365）；
- `.rela.*`：`sh_link=`symtab、`sh_info=`被重定位节、entsize 24（:360-363）；
- 结构体布局：`Elf64Ehdr/Shdr/Sym/Rela`（`include/bcc/as/elf.hh:63-106`）。

### 4.4 机器发射侧新增接口（规划）

```cpp
// 规划：include/bcc/mi/ 下（asm-printer-and-mcinst.md §4 已给发射器骨架）。
// 对象出口的顶层；本篇只补充与 as/ 对象层交界的三条 API 约定：
namespace bcc::mi {
/// kGlobal 操作数 → 符号 + Fixup 形态（§3.3 决策表）。
as::MCValue LowerGlobalToMCValue(const MIOperand& op, as::MCContext& ctx);
/// 常量池槽 → .rodata 内 `.LCPI_N` 符号 + `.quad` 数据；返回符号值供 rip-相对引用。
as::MCValue GetCPISymbolValue(unsigned cpi, as::MCContext& ctx);
/// 发射收尾（幂等）：RelaxBranches + ElfWriter::WriteFile。
bool FinishObject(as::MCContext& ctx, const std::string& path);
}
```

---

### 4.5 字节级走读实例（已实现侧）

输入（走 `bcc-as` 全流程，`bin/bcc_as.cc:66-82`）：

```asm
    .text
    .globl f
f:
    call foo            # 外部目标：E8 + rel32，fixup{is_branch, pcrel}
    jmp done            # 同节前向 local：E9 + rel32，可收缩
    nop
done:
    ret
    .data
x:
    .quad f             # 同节符号绝对引用：word64 fixup
```

逐层产物：

1. **解析/编码后**（`parser.Run()` 完成，`RelaxBranches()` 之前）：
   `.text` = `E8 00000000` + `E9 00000000` + `90` + `C3`，两个分支 fixup
   （`is_branch=true, pcrel=true, size=4, trailing=0`，`encoder.cc:132-137`）、
   一个绝对 fixup 在 `.data`（`EmitData`，`parser.cc:404-430`）；符号 `f/done/x`
   已定（`DefineLabel`，`mccontext.cc:224-232`），`foo` 未定义（引用即建表，
   `symbol.hh:53-63`）。
2. **收缩后**（`RelaxSection`，`mccontext.cc:54`）：`jmp done` 距离 4 字节，
   rel8 放得下 → `E9` 缩成 `EB`，后续偏移全体前移 3；`done` 的符号偏移经
   `new_of_old` 平移（:186-197）。
3. **写出判定**（`ElfWriter::Build`，:92）：
   - `call foo`：`foo` 未定义 → 不可原地解析（:178-187 的 `resolvable` 条件含
     `S->defined`）→ `SelectReloc(4, pcrel, kNone, …, is_branch=true)` →
     `RelType::kPLT32`（:74）→ `.rela.text` 条目
     `{r_offset=1, r_info=(sym(foo)<<32)|4, r_addend=-4}`（addend = `-（size+trailing）`，
     :202；`P` 指向 rel32 字段起点）。
   - `jmp done`：同节 local 已定义 → 原地 patch：`disp = done - (字段起点+4+0)`
     （:178-187），本例收缩后为 `eb 01`。
   - `.quad f`：`f` 是已定义 local → 经 `.data` 的 `STT_SECTION` 节符号引用、
     偏移折进 addend（:189-200）→ `.rela.data` 条目
     `{r_offset=0, r_info=(sec_sym(.data)<<32)|1, r_addend=off(f)}`，类型 `k64`。
4. **文件形态**：节序 `.text/.data/.rela.text/.rela.data/.symtab/.strtab/.shstrtab`
   （:215-227）；`.symtab` = null、节符号×2、local `f/done/x`、global `foo`，
   `sh_info`=第一个 global 的索引（:133、:364-365）。

同一输入交给 LLVM：`llvm-mc -filetype=obj` 产生同样的 `.rela.text` 条目形态
（PLT32 + addend=-4；对照 `X86ELFObjectWriter.cpp:213-215` 与
`ELFObjectWriter.cpp:1403` 的 RELA addend=0 约定——LLVM 把位移补正放在
linker 侧的 `A - P` 公式里，bcc 把 `-（size+trailing）` 折进 addend，两者对
`S + A - P` 的分配方式一致）。这一实例就是 §7-5 金参照的具体化。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/mi/object_emission.hh` | 新增 | §4.4 三条 API（规划） |
| `src/mi/object_emission.cc` | 新增 | kGlobal→`MCValue` 决策表、常量池、收尾 |
| `src/as/elf_writer.cc` | 修改（可选）：`SelectReloc` 对 `RelModifier::kGOT/kGOTOFF` 的 lowering 或显式报错 | 当前这两个修饰符解析进 `MCValue` 但写出分支未覆盖（`elf_writer.cc:63-88` 只处理 kPLT/kGOTPCREL），M3 前必须收紧为报错 |
| `src/as/elf_writer.cc` | 修改（可选）：`.symtab_shndx` 处理 | 节数 > 0xff00 时才需要；语料级不会触发，先留 TODO |
| `tests/unittest/as/object_layout_test.cc` | 新增 | §7 的 `.o` 结构断言（表头/符号序/RELA 字段） |
| `tests/unittest/mi/object_emission_test.cc` | 新增 | MI→`.o` 端到端 |
| `tests/CMakeLists.txt` | 修改 | 接入两个新 target |

不修改：`src/as/encoder.cc` 的编码逻辑（只加 MI 入口，见 asm-printer-and-mcinst.md §5）、
`src/as/mccontext.cc` 的收缩逻辑。

---

## 6. 命令行选项（Command-Line Options）

```sh
# bcc（规划）
bcc-cc1 -mbackend=native -o out.o t.c       # 主路径：机器发射直接产 .o
bcc-cc1 -mbackend=native --emit-asm ...     # 调试路径：产 .s 后经 bcc-as
bcc-as -o out.o in.s                        # 已实现（bin/bcc_as.cc:3-5）

# LLVM 对照
llc -filetype=obj t.ll                      # ObjectFile 分支（CodeGenTargetMachineImpl.cpp:192-211）
llvm-mc -filetype=obj -triple=x86_64-linux-gnu a.s -o a.o   # 同一下游（llvm-mc.cpp:701-713）
llvm-readelf -S -r -s a.o                   # 两侧产物同检
# LLVM 内部相关开关（bcc 均无对应物）：-mc-relax-all（入节前放宽到定长，
# MCObjectStreamer.cpp:429-445）、-MC-relax-relocations（GOTPCRELX 选择，
# X86ELFObjectWriter.cpp:227-237）
```

---

## 7. 测试与验证方案（Testing & Verification）

1. **fixup 单元矩阵**（gtest）：对 `Fixup{size∈{1,2,4,8}, pcrel, sign_extend,
   trailing}` × `{常量、同节 local、外部、@PLT、@GOTPCREL、同节符号差、跨节符号差}`
   网格，断言"原地 patch 或 `.rela` 条目"的正确类型与 addend。现有回归基线：
   `tests/unittest/as/assembler_test.cc:253-277`（外部分支 → `PLT32`）、
   :191-203（local 前向分支原地解析且收缩）。
2. **relaxation 回归**：前向/后向 jcc、>127 字节远跳保持 rel32（:217-231）、
   收缩后 `.p2align` 重算（:233-251）、跨对齐点分支不收缩（新增用例）。
3. **`.o` 结构快照**：对固定输入断言节序、`sh_info`/`sh_link`、符号分组次序、
   RELA 的 `r_offset/r_info/r_addend` 具体值（`RelocTypes` 读取器可复用，
   `assembler_test.cc:89-101`）。
4. **链接级差分**：bcc `.o` 与 `llc -filetype=obj` `.o` 分别链接同一 harness，
   行为零差异；`llvm-readelf -r` 的重定位类型集相等（编码差异允许）。
5. **LLVM 金参照**：关键编码/重定位组合用 `llvm-mc -filetype=obj` 产出参照 `.o`，
   `llvm-readelf` 双向 diff 类型与 addend（延续 `assembler_test.cc:3-5` 的金字节
   方法论到对象层）。
6. **负例**：跨节符号差、nobits 节写初始化数据、未知重定位修饰符——必须报错退出
   （对照 LLVM `recordRelocation` 的报错路径，`ELFObjectWriter.cpp:1352-1373`）。

---

## 8. 可观测性设计（Observability）

- `--stats` 风格发射统计：fixup 总数、原地解析数、降级为 `.rela` 数、relaxation
  收缩字节数、节体字节数。LLVM 对应统计锚点：`stats::Fixups`（`MCAssembler.cpp:149`）、
  `stats::RelaxationSteps`（:1175）、`DEBUG_WITH_TYPE("mc-dump-pre"/"mc-dump")`
  的布局前后转储（:670-673/:722-725，调试构建专用）。
- `--emit-asm` 与对象路径共享翻译，文本行的 `# encoding:` 注释即是对象路径字节
  的人类视图（asm-printer-and-mcinst.md §8）。
- 诊断：写出期错误（跨节符号差、不可解析表达式）沿用 `as::ElfWriter::Fail` 通道
  （`include/bcc/as/elf.hh:132`），经 `bcc-as` 的错误出口打印
  （`bin/bcc_as.cc:79-81`）；风格规范归 §9/汇编器篇的 `AsmDiag` 体系。

---

## 9. 实施计划与验收标准

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| O1 fixup 矩阵测试补全（§7-1 全网格） | —（`as/` 已实现） | `object_layout_test.cc` 前半 | 全网格绿；暴露 `kGOT/kGOTOFF` 未覆盖路径 |
| O2 `SelectReloc` 未覆盖修饰符收紧 | O1 | `elf_writer.cc` 报错分支 | 负例用例绿（§7-6） |
| O3 `.o` 结构快照测试 | O1 | `object_layout_test.cc` 后半 | 节序/符号序/RELA 字段逐字节断言绿 |
| O4 `LowerGlobalToMCValue` 决策表 | asm-printer 篇 A2 | `object_emission.cc` | call/jmp→PLT32、rip→PC32、movabs→k64 三分支单测绿 |
| O5 常量池 → `.LCPI_N` + rip-相对引用 | O4 | `GetCPISymbolValue` | `.rodata` 引用与 `llvm-mc` 参照类型/addend 一致 |
| O6 `FinishObject` 收尾 + 驱动接线 | O5 | `-mbackend=native -o out.o` | 语料 `.o` 链接运行零差异；重定位类型集与 `llc` 相等（§7-4） |
| O7 发射统计输出 | O6 | stats 通道 | 数值与手动 readelf 统计吻合 |

完成定义：O1–O7 全绿；既有 643 gtest 不回归；`.o` 产物可稳定链接 glibc 并通过
ABI 差分（`machine_codegen.md` §6 的 M4 成功标准）。

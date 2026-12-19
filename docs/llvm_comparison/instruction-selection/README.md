# 指令选择（B1：Instruction Selection）

> 本目录是 bcc 后端路线图 **Phase B1：指令选择** 的设计文档组。指令选择回答的问题是：
> 目标无关 IR（`add i32`、`load`、`call`）里的每一条运算，应当变成哪一条 x86-64 机器指令
> （`addl`、`mov`、`call`），操作数放在寄存器还是内存，标志位（`EFLAGS`）由谁产生、被谁消费。
> LLVM 有三条实现路线（SelectionDAG / GlobalISel / FastISel）和一套 TableGen 驱动的模式表；
> bcc 的既定方案是"分阶段 GlobalISel 形态的 C++ 选择器"，本组文档给出三条路线的源码级对照
> 与 bcc 的取舍论证。
>
> | 项 | 内容 |
> |---|---|
> | 实现状态 | 未实现（设计稿）。bcc 当前后端完全委托外部 `llc`（见 `../overview/implementation-roadmap.md`） |
> | 优先级 | P0（M3 里程碑：机器 IR 层 + 原生指令选择） |
> | 输入 | 已合法化的 `bcc::ir::Function`（中端输出，另见 `../machine-ir/README.md`） |
> | 输出 | 已选择（target-specific opcode）的 `MachineFunction`（规划 `include/bcc/mi/`） |
> | 文档数 | 4 篇主题文档 + 本 README |
> | 基线 | LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建 `build/bin/clang-24`；路径与行号写作时逐条核实）；bcc = `main` 分支（commit 5962468 之后） |

---

## 1. 阶段定位与设计目标

### 1.1 管线位置

LLVM 侧，指令选择位于**目标无关 IR 优化结束之后、寄存器分配之前**的 CodeGen 管线头部：
宿主入口 `llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp` 的 `addPassesToEmitFile`（`CodeGenTargetMachineImpl.cpp:222`）
调用 `TargetPassConfig::addISelPasses`（`llvm/lib/CodeGen/TargetPassConfig.cpp:935`）——先跑 IR 层的
`addIRPasses`/`addCodeGenPrepare`/`addISelPrepare`，再进入 `TargetPassConfig::addCoreISelPasses`
（`TargetPassConfig.cpp:848`），由它决定用哪条选择路线（`SelectorType::{SelectionDAG, FastISel, GlobalISel}`，
`TargetPassConfig.cpp:853`）并把选择产生的 `MachineFunction` 交给后续调度、RA、Prologue/Epilogue 与 MC 层。

bcc 侧对应关系（路线图见 `../overview/implementation-roadmap.md`，机器 IR 数据模型见
`../machine-ir/machine-ir-data-model.md`）：

| 阶段 | 输入 | 输出 | 状态 |
|---|---|---|---|
| 中端优化（opt 体系） | AST | 合法化后的 `ir::Module` | 已实现 |
| **B1 指令选择（本目录）** | `ir::Function` | `MachineFunction`（规划 `include/bcc/mi/`，通用 opcode → x86 opcode） | 未实现 |
| B2 调度 / B3 RA / B4 帧 lowering | `MachineFunction` | 顺序化、物理寄存器化的 `MachineFunction` | 未实现 |
| B6 MC 层 | `MachineFunction` | ELF `.o`（复用已实现的 `src/as/`） | `as/` 已实现、未接入 |

### 1.2 贯穿示例：一条 `add i32` 如何被选成 `addl`

```llvm
define i32 @f(i32 %a, i32 %b) {
entry:
  %s = add i32 %a, %b
  ret i32 %s
}
```

用本地 `build/bin/clang-24` 编译（已验证），同一 IR 有三种结果——这正好展示指令选择
"同一 IR、按配置与上下文选不同指令"的本质。注意 24.x 的一个与旧素材相反的事实：
**x86 在 `-O0` 默认走 FastISel**（`TargetPassConfig::addCoreISelPasses` 里
`setO0WantsFastISel(valueOr(Opts.fast_isel, true))`，`llvm/lib/CodeGen/TargetPassConfig.cpp:850`，
x86 未覆写），SDAG 是 `-O1` 及以上的默认与所有级别上的 fallback：

| 步骤 | `-O0` 默认（FastISel 直译） | `-mllvm -fast-isel=0`（强制 SDAG，`-O0`） | `-O1`（SDAG + combine） |
|---|---|---|---|
| 1. 入口 | `FastISel::selectInstruction`（`llvm/lib/CodeGen/SelectionDAG/FastISel.cpp:1563`）逐条直译；`add` 不经 DAG | `SelectAllBasicBlocks`（`SelectionDAGISel.cpp:1642`）→ `SelectionDAGBuilder::visitBinary`（`SelectionDAGBuilder.cpp:3851`）把 `add` 变成 `ISD::add i32` 的 `SDNode` | 同左 |
| 2. 合法化/合并 | 无 | `i32` 是 x86 合法类型，无事发生；`DAGCombiner` 常规折叠（无果） | x86 combine 决定用三地址形态规避拷贝 |
| 3. 选择 | 直接发 `mov`（溢出 `%a`/`%b` 到栈槽）+ `add`（内存操作数） | `SelectCodeCommon`（`SelectionDAGISel.cpp:3327`）解释 `X86GenDAGISel.inc`（TableGen 生成，本地 329,248 行），命中 `X86::ADD32rr` 寄存器形态分支 | 命中 `LEA64_32r` 系模式：x86 `add` 是二地址指令，直接 `addl %esi, %edi` 需要额外拷贝，改选三地址 `lea` |
| 4. asm 文本 | `movl %edi, -4(%rbp)` / `movl %esi, -8(%rbp)` / `addl -8(%rbp), %eax` | `movl %edi, %eax` / `movl %esi, %ecx` / `addl %ecx, %eax` | `leal (%rdi,%rsi), %eax` |

三条路线读的是同一张 `X86GenAsmWriter.inc` 打印表（`addl` 的 `l` 后缀、ATT 语法都在表里），
这正是 TableGen"单一事实源"的意义（`tablegen-target-description.md`）。

bcc 侧同一条 IR 的目标形态（见 `bcc-staged-selector.md`）：`ir::Add` → 通用 `G_ADD i32` →
select 阶段查 C++ 模式表 → `X86::ADD32rm/ADD32rr`（或 `LEA`，以模式表中的优先级为准）。

### 1.3 设计目标

1. **可分阶段观测**：每个选择阶段（lower→legalize→地址成形→select）之间都是可打印、可断言的
   MIR 文本——这是 LLVM GlobalISel 最重要的工程学经验，bcc 全盘采纳。
2. **单一目标**：bcc 只有 x86-64 SysV 一个目标，不需要 LLVM 为多目标付出的抽象
   （`TargetLowering` 的完全多态、TableGen DSL、HwMode）。
3. **正确性优先**：选择质量可以低于 `llc`（差分测试按"可执行行为一致 + 指令数不劣化 2 倍"验收，
   不做字节级对齐）。

---

## 2. 核心算法总览

LLVM 三条选择路线 + 模式表的来源，一张表看清（均为本地树逐条核实过的入口）：

| 路线 | 表示 | 宿主入口 | 适用目标（24.x 现状） | bcc 是否采用 |
|---|---|---|---|---|
| SelectionDAG | 每基本块 SSA DAG（`SDNode`/`SDValue`/`EVT`） | `SelectionDAGISel::runOnMachineFunction`（`llvm/lib/CodeGen/SelectionDAG/SelectionDAGISel.cpp:600`），经 `TargetPassConfig::addInstSelector` 注入 | x86-64 `-O1`+ 默认、全级别 fallback（24.x 的 `-O0` 默认先走 FastISel，`TargetPassConfig.cpp:850`）；多数目标默认 | 不采用（理由见 `selectiondag-route.md` §3.2），但吸收其"规范化轮次"与 hook 分类 |
| GlobalISel | 全函数通用 MIR（`G_*` opcode + `LLT`） | `IRTranslator` → `Legalizer` → `RegBankSelect` → `InstructionSelect`（`llvm/lib/CodeGen/GlobalISel/`） | AArch64 按级别默认（`-O0` 起，`AArch64TargetMachine.cpp:236-243` 的 `enable_global_isel_at_O` 机制）；AMDGPU 默认启用（旧素材核实结论）；其余 opt-in（`-global-isel`，`TargetPassConfig.cpp:858-860`） | **采用其分阶段形态**（不引入 `G_*` 命名与 RegBankSelect，见 `bcc-staged-selector.md`） |
| FastISel | IR 逐条直译 | `SelectionDAG/FastISel.cpp`（`FastISel::selectInstruction`，`FastISel.cpp:1563`）+ `X86FastISel.cpp` | `-O0` 默认首选（24.x），SDAG fallback 兜住失败指令 | 不采用（分阶段 GISel 形态本身已是"快速路线"） |
| 模式表来源 | — | TableGen：`llvm/utils/TableGen/DAGISelEmitter.cpp` 生成 `X86GenDAGISel.inc`（构建产物在 `/home/gc/llvm-project/build/lib/Target/X86/`，本地实测 329,248 行） | 全目标 | 不引入 TableGen；概念保留、C++ 表实现（`tablegen-target-description.md`） |

四篇主题文档：

- **SDAG 路线**（`selectiondag-route.md`）：LLVM 的主力选择器。每基本块构建 DAG，先做类型合法化
  （`DAGTypeLegalizer`：promote/expand/widen/split）与操作合法化（`LegalizeDAG.cpp`，libcall 展开），
  中间穿插多轮 `DAGCombiner` 规范化，最后由 `SelectCodeCommon` 解释 TableGen 匹配表完成"原地变形"
  （`OPC_MorphNodeTo`），`InstrEmitter` 落成 `MachineInstr`。bcc 不采用 DAG 匹配，但本文整理了
  值得借走的思想与可作为参照语料的模式清单。
- **GlobalISel 与 FastISel 路线**（`globalisel-and-fastisel.md`）：全函数 MIR 上的四阶段流水线
  （translate/legalize/regbank/select），每阶段可 MIR 单测；FastISel 是逐条 IR 直译的快速兜底。
  bcc 的选择器在**形态上**是 GISel 的（分阶段、通用 opcode、 legalize 独立成阶段），在**实现上**
  大幅简化。
- **TableGen 目标描述**（`tablegen-target-description.md`）：指令知识的单一事实源——`*.td` 里的
  `Instruction`/`Pat`/`PatFrag`/`ComplexPattern` 如何经 `llvm-tblgen -gen-dag-isel` 变成 32 万行
  匹配表；以及 bcc 不引入 TableGen 的代价与对策（模式表手工维护、别名/打印表手写）。
- **bcc 分阶段选择器**（`bcc-staged-selector.md`）：bcc 自己的四阶段设计——GenericLower →
  Legalize → 地址成形 → Select，`Pat` C++ 结构、~10 条 legalize 规则、`MemOperand{base,index,scale,disp,is_rip}`、
  ~11 条种子模式表、SysV call lowering。本目录其余三篇引用它，不重复其细节。

---

## 3. 本目录文档索引

| 文档 | 类型 | 一句话定位 |
|---|---|---|
| `selectiondag-route.md` | LLVM 对照（不采纳） | SelectionDAG：构建→合法化→合并→匹配→发射的完整调用链，bcc 不选它的理由与可借鉴清单 |
| `globalisel-and-fastisel.md` | LLVM 对照（形态采纳） | GlobalISel 四阶段与 FastISel 兜底，bcc 分阶段形态的来源 |
| `tablegen-target-description.md` | LLVM 对照（概念采纳） | `.td` 目标描述体系与匹配表生成；bcc 的 C++ 指令表/模式表规划 |
| `bcc-staged-selector.md` | bcc 设计 | bcc 自己的四阶段选择器：类型、接口、模式表与测试 |

## 4. 前置与后继

| 方向 | 文档 | 关系 |
|---|---|---|
| 前置 | `../machine-ir/README.md`、`../machine-ir/machine-ir-data-model.md` | 选择器的输出载体 `MachineFunction`/`MachineInstr` 数据模型（M3 的 B0 阶段） |
| 前置 | `../opt/infra/optimizer-architecture.md` | 中端输出（已合法化 IR）是选择器的输入契约 |
| 后继 | `../instruction-scheduling/README.md` | SDAG 内建选期调度（`ScheduleDAGSDNodes`）与 bcc 的 post-RA 调度衔接（B2） |
| 后继 | `../frame-lowering/calling-conventions-sysv.md` | call lowering 的 ABI 细节（`X86CallingConv.td` 对照）归 B4 文档展开 |
| 后继 | `../register-allocation/README.md` | 选择器只产生虚拟寄存器，物理分配归 B3 |
| 后继 | `../mc-layer/asm-printer-and-mcinst.md` | `MachineInstr` → MCInst → 文本/字节的打印与编码归 B6 |

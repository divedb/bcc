# bcc 分段指令选择器（bcc Staged Instruction Selector）

> 本文档是 bcc 原生指令选择的**核心设计**：在 `include/bcc/mi/`（规划，尚未创建）的
> `MachineFunction` 上跑一条四段流水线——`GenericLower`（bcc IR → generic MIR）→
> `Legalize`（i1/i8/i16 提升到 i32 等固定规则）→ `AddressForm`（`gep`/`load`/`store`
> 消解为 `MemOperand`）→ `Select`（C++ 种子模式表 → x86-64 指令）。形态上是 GlobalISel
> 的分段纪律在单目标、无 TableGen 前提下的最小实例（LLVM 对照见
> [globalisel-and-fastisel.md](globalisel-and-fastisel.md)；SDAG 路线为何不采纳见
> [selectiondag-route.md](selectiondag-route.md)；指令表与 `.td` 语料的承载方式见
> [tablegen-target-description.md](tablegen-target-description.md)）。设计吸收自项目
> 既定的指令选择结论，语义与既定设计一致。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 主题文档（bcc 侧核心设计稿） |
> | LLVM 参照 | `llvm/lib/CodeGen/GlobalISel/IRTranslator.cpp`、`Legalizer.cpp`、`LegalizerHelper.cpp`、`InstructionSelect.cpp`；`llvm/lib/CodeGen/TargetPassConfig.cpp`（`addCoreISelPasses` :848-933）；`llvm/lib/CodeGen/SelectionDAG/LegalizeIntegerTypes.cpp`；`llvm/lib/Target/X86/GISel/X86InstructionSelector.cpp`、`X86CallLowering.cpp`、`X86LegalizerInfo.cpp`；`llvm/lib/Target/X86/X86ISelDAGToDAG.cpp`、`X86InstrArithmetic.td`、`X86InstrExtension.td`、`X86InstrCMovSetCC.td`、`X86InstrControl.td`、`X86InstrMisc.td`、`X86InstrSSE.td`、`X86InstrSystem.td`、`X86InstrOperands.td`、`X86CallingConv.td`；`llvm/lib/CodeGen/CodeGenPrepare.cpp`（文字提及） |
> | 依赖 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)（`MachineFunction`/`MBB`/`MI`/`MIOperand`/`MCIDesc` 数据模型）、[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)（pass 序列与 `-mbackend` 装配）、[globalisel-and-fastisel.md](globalisel-and-fastisel.md)（形态论证） |
> | 被依赖 | [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)（call 行的规约）、[../register-allocation/bcc-regalloc-design.md](../register-allocation/bcc-regalloc-design.md)（下游消费者）、[../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)（选择后清理） |
> | 优先级 | P0（路线图 M3 主体，约 5k 行的构成主体） |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 阶段原理（Phase Overview）

### 1.1 四段管线

```text
bcc::ir::Function
   │  (1) GenericLower：IR → MachineFunction，机械 1:1（generic opcode + vreg + 类型）
   ▼
MachineFunction { G_ADD, G_LOAD, G_ICMP, G_BRCOND, G_ZEXT, G_PHI, … }
   │  (2) Legalize：i1/i8/i16 整型算术/比较提升到 i32 + 显式 zext/trunc 残迹即时消除
   │      （x86-64 的固定规则集，约 10 条）
   │  (3) AddressForm：G_GEP/访存链 → MemOperand{base, index, scale, disp, is_rip}
   ▼
   │  (4) Select：C++ 种子模式表逐条匹配 → x86-64 MachineInstr（MCIDesc + MIOperand）
   ▼
选完的 MachineFunction → [MachineVerifier-lite] → PHIElim → … → EmitObject（复用 src/as/）
```

下游序列取自既定的机器管线设计
（[../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)）：
选择器只负责"每条 generic 指令变成哪条 x86-64 指令"；寄存器、栈帧、编码字节都不归它管
（编码由 `src/as/` 的 `Encoder` 承担，经 `Encoder::EncodeMI` 桥接，见
[../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)）。

### 1.2 为什么是这四段

与 LLVM GlobalISel 四段的同构关系（逐段论证见
[globalisel-and-fastisel.md](globalisel-and-fastisel.md) §3.2）：

| bcc 段 | LLVM 对应 | 关系 |
|---|---|---|
| `GenericLower` | `IRTranslator`（`IRTranslator.cpp:4864` 的 `HANDLE_INST` 分发） | 同为机械 1:1；bcc 无 debugloc/CSE/observer，体量 ~300 行 |
| `Legalize` | `Legalizer` + `LegalizerHelper` 的 `WidenScalar` 等 | bcc 只保留 widen-to-i32 与固定截断，不需要规则链 DSL；残迹不用独立 artifact 工作表 |
| `AddressForm` | SelectionDAG 侧 `X86DAGToDAGISel::selectAddr`（`X86ISelDAGToDAG.cpp:3275`）+ IR 侧 CodeGenPrepare 的地址整形（文字提及；规划文档 `opt/pre-isel/codegen-prepare.md`） | 把"搜索地址模式"提前为"显式成一段"，Select 时查表即得 |
| `Select` | `InstructionSelect` + 生成匹配表（`GIM_*`/`GIR_*`）+ 目标 C++ 兜底 switch（`X86InstructionSelector.cpp:407-460`） | bcc 直接把"兜底 C++"推广为唯一载体：手写 `Pat` 表，无 TableGen |

被裁掉的 GlobalISel 段：`RegBankSelect`（单目标两类寄存器，bank 决策并入 `Select` 的寄存器类
约束）、pre/post-legalizer combiner（窥孔归 M6，见
[../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)）、
`Localizer`（bcc 在使用点物化常量，不存在全局化问题）。

### 1.3 输入输出契约

每段都是 `bool Run(MachineFunction&)`，输入输出同构，段间可独立打印：

| 段 | 输入不变量 | 输出不变量 | 失败语义 |
|---|---|---|---|
| `GenericLower` | 有效 `ir::Function`（Verifier 已过） | 全部指令为 `GOp` + vreg；`G_CALL` 保留 generic 形态；`G_PHI` 保留（选择器跳过） | 未知 IR opcode → 编译期 switch default 报错 |
| `Legalize` | 全 generic | 无 i1/i8/i16 算术/比较残留（除访存宽度）；残迹配对消除 | 查不到规则 → 报错（不静默） |
| `AddressForm` | 访存指令的地址操作数是 generic 值流 | 可成形的地址都折成 `MemOperand`；折不动的保持原状并留给 `Select` 的 reg+reg 形式 | 不失败（成形是尽力而为的折叠） |
| `Select` | 全 generic（`GOp`） | 全 x86-64 `MCIDesc` 指令 | 模式表未命中 → 报"函数名+位置+未覆盖构造" |

bcc **没有** LLVM 的 `ResetMachineFunction` + SDAG 兜底
（`TargetPassConfig.cpp:915-923`）：一条路线，缺口在测试中显式暴露。

---

## 2. LLVM 实现分析（LLVM Implementation）

> LLVM 侧的整体分析（文件清单、调用链、匹配表示例、管线装配）由
> [globalisel-and-fastisel.md](globalisel-and-fastisel.md) §2 承担。本节只提炼**可搬走的
> 纪律**，并补齐 bcc 设计直接引用的两处细节。

### 2.1 可搬走的纪律

| # | LLVM 事实 | bcc 的吸收方式 |
|---|---|---|
| S1 | 翻译是机械 switch（`IRTranslator.cpp:4864`，`HANDLE_INST` 宏 → `translate<Opcode>`），每条 IR 指令恰一条 generic 指令，常量在 `translate(const Constant&, Register)`（:4882）集中物化 | `GenericLower` 同构 switch；差异：常量在使用点物化（省掉 `Localizer`，§4.2 注 5） |
| S2 | 合法化动作是显式枚举 `Legal{,ize}`（`LegalizerInfo.h:44-90`：`NarrowScalar`/`WidenScalar`/`Lower`/`Libcall`/`Custom`…），实现集中在 `LegalizerHelper.h:111-134` | bcc 用同名的动作枚举（§4.3），但每个动作的触发条件写成表行而非规则链 |
| S3 | 选择器是"生成表先行、C++ 兜底"的双层（`X86InstructionSelector.cpp:407` `selectImpl` → :418 switch） | 证明生成表非必需；bcc 只有第二层（`Pat` 表） |
| S4 | 调用降低是 Assigner/Handler 分离（`CallLowering.h:177` `ValueAssigner`、:238 `OutgoingValueAssigner`、:334 `IncomingValueHandler`；x86 落地 `X86CallLowering.cpp:322-470`） | bcc 的 SysV 分类器/发射器分离沿用同一形状（§4.6） |
| S5 | 每段一个 pass、段间可打印（`addCoreISelPasses`，`TargetPassConfig.cpp:890-911`；`llc -stop-after=<pass>` 的 pass 名 `ir-translator`/`legalizer`/`instruction-select` 为测试惯用） | 四段 pass + `-mir-stage=<name>`（§6） |
| S6 | 选出的指令立即约束寄存器类（`GIR_ConstrainSelectedInstOperands`，匹配表实例见 `X86GenGlobalISel.inc:2586-2614` 的 `ADD32rr` 项） | `Pat::Build` 内同时写寄存器类约束——这是没有 `RegBankSelect` 段的前提 |

### 2.2 调用约定的 assigner/handler 结构

`X86CallLowering::lowerCall`（`X86CallLowering.cpp:322`）的关键序列：构建
`CALL64r`/`CALL64pcrel32`（含 `RegMask`）→ 参数经 `splitToValueTypes` +
`X86OutgoingValueAssigner(CC_X86)` + `determineAndHandleAssignments` 编组 → varargs 场景按
AMD64 ABI 把 SSE 寄存器数装入 `%al`（`MOV8ri` 写 `AL` + 隐式 use，:437-450，注释原文引用
psABI："must be an ubound on the number of SSE registers used and is in the range 0 - 8
inclusive"）→ 返回值用 `RetCC_X86` 对称处理 → `CallSeqStart/End` 记录栈用量。
它显式只接受 Linux C / `X86_64_SysV`。寄存器/栈槽分配规则本体在
`X86CallingConv.td`：`CC_X86_64_C`（:523）、`CC_X86`（:1131）、`RetCC_X86_64_C`（:366）、
`RetCC_X86`（:510）。bcc 的完整 SysV 规约（六寄存器、聚合分类、MEMORY、sret、`al`、
16 字节对齐、无 red zone）在 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)。

### 2.3 bcc 种子 pattern 的 x86 出处（逐条核实）

选择器的每条种子 pattern 都有一个可核实的 LLVM 出处；除法一行的出处常被误记为 `.td`
pattern——实际是手写 C++ 选择（`X86ISelDAGToDAG.cpp:6356-6402` 的 `ISD::SDIVREM/UDIVREM`
分支按宽度选 `IDIV8r…IDIV64m` 并显式发射 `CDQ`/`CQO`）。全表见 §4.5。

### 2.4 LLVM 里"地址成形"的位置

x86 地址（base+index*scale+disp，scale ∈ {1,2,4,8}）在 LLVM 中有两个形成点：

1. **IR 级**：CodeGenPrepare（`llvm/lib/CodeGen/CodeGenPrepare.cpp`）把
   `gep` 链 + 访存 canonicalize 成易匹配形状（`optimizeMemoryInst`）；规划文档
   `opt/pre-isel/codegen-prepare.md` 将综述之（未撰写）。
2. **选择级**：SDAG 经 `ComplexPattern` 调 `X86DAGToDAGISel::selectAddr`
   （`X86ISelDAGToDAG.cpp:3275`，声明 :225）现场匹配；GISel 侧同型
   （`X86InstructionSelector::selectAddr`，:1962）。匹配结果装进
   `X86AddressMode{BaseType(RegBase/FrameIndexBase), Base, Scale, IndexReg, Disp, GV}`
   （`llvm/lib/Target/X86/X86InstrBuilder.h:42`）。

bcc 把这两个点合并成一个显式 pass（§4.4）：`AddressForm` 在 generic MIR 上做 CGP 的
形状 canonicalize，并把结果直接物化为 `MemOperand` 操作数——Select 时地址不再是搜索，
而是查表。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

| 事实 | 内容 |
|---|---|
| 无树内选择 | `src/codegen/` 产出 `ir::Module` → `IRPrinter` 打 `.ll` → 外部 `llc` 全权选择；`tools/bcc_cc1.cc` 现有 `-ast-dump`/`-emit-ir`/`-fsyntax-only`/`-I`，无后端选项 |
| IR 形态即 generic MIR 的近亲 | `include/bcc/ir/instruction.hh:16-65`：39 个 opcode（访存 4、整型二元 10、浮点二元 4、比较 2、cast 11、控制 7、call 1）；无向量、无 intrinsic、显式 `load`/`store`、显式 cast |
| 编码层已就绪 | `src/as/`（已实现、未接入）：`Encoder::Encode(mnemonic, ops, loc)` 单入口（`include/bcc/as/encoder.hh:28`），覆盖 ALU/shift/lea/movext/movabs/push/pop/call/jmp/jcc/setcc/ret；金字节对 `llvm-mc`（`tests/unittest/as/assembler_test.cc`） |
| 测试基线 | gtest 643 绿；执行 oracle（emitted `.ll` 由 clang 编译执行） |
| 既定规约 | SysV 调用约定见 `machine_codegen.md` §5.3（integer/SSE 六寄存器、聚合 ≤16B 分类、MEMORY、sret、varargs `al`、16 字节对齐、无 red zone），本文档不重复、以链接为准 |

差距盘点：把 `ir::Opcode` 换名成 `GOp`、给 `load`/`store` 补机器语义的对齐/宽度操作数、
决定聚合体的 MIR 形态（§4.2 注 6）——之后 `GenericLower` 就是纯机械劳动。

### 3.2 取舍

| 方面 | 决策 | 理由（LLVM 对照） |
|---|---|---|
| 选择单位 | 每基本块指令列表的**顺序**线性选择，无 DAG | SDAG 的块内排序自由度由调度器重derive；顺序化损失见 §3.3 D1 |
| 合法化范围 | 只做"类型"维度：i1/i8/i16 → i32 提升、固定截断；i64/f32/f64 legal | x86-64 缺的只是窄整型的"麻烦"而非"能力"；规则集 ~10 条可全表枚举 |
| **窄整型提升是 bcc 自己的决定** | LLVM 的 promote 机制在 `LegalizeIntegerTypes.cpp`（`PromoteIntOp_*`，:2034 起）供目标选用，但 **x86 目标并不窄化提升**：`X86LegalizerInfo.cpp:207` 对 `G_ADD/G_SUB` `legalFor s8/s16/s32`（8/16 位原生算术） | bcc 提升到 i32 是为了：① 避免部分寄存器写（低 8/16 位）在 RA/合并段的合并逻辑（LLVM 需要专门的 `X86FixupBWInsts.cpp` 事后修）；② 选择器只维护一种整数宽度习惯。代价是窄类型运算前后的 zext/trunc 指令——由 `Legalize` 残迹消除与后续窥孔消化 |
| 浮点不提升 | `float` 保持 f32（选 `addss`），不 widen 到 `double` | x86-64 两类都原生；LLVM 同样保留 f32 legal（`X86LegalizerInfo.cpp:484-485`：`{G_FADD,G_FSUB,G_FMUL,G_FDIV} .legalFor({s32, s64})`） |
| pattern 载体 | 手写 C++ `Pat` 表，无 TableGen | 一目标 ~100 条指令 ~50 pattern 的规模；TableGen 的单源价值（编码/反汇编/调度同源）在 bcc 由"指令表 + `Encoder` 桥"近似达成（[tablegen-target-description.md](tablegen-target-description.md)） |
| 除法策略 | M3 直接选 `div/idiv`；魔数除法**不做**（优化 concern，非 legalize concern） | LLVM 同样把 `expandDIVREMByConstant`（`TargetLowering.cpp:8996`）作为 expand 级变换；bcc 归入 IR/机器级优化的后续里程碑 |
| 聚合体 | MIR 层不再作为寄存器值：聚合 `load`/`store` 保留，新增 `G_MEMCPY` 形态 op；ABI 分类独立 | 对齐 LLVM"聚合不进寄存器"的立场（`G_MERGE/G_UNMERGE` 只服务向量）；规约交
[../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md) |
| 失败语义 | 无兜底，规则缺口即编译错误 | 对齐 GISel abort 模式（`-global-isel-abort=1`，默认）而非回退模式；两条选择器路线的维护成本正是 FastISel/SDAG 双轨的教训 |

### 3.3 流程与难点

整体流程即 §1.1 的四段；难点与对策：

| # | 难点 | 对策 |
|---|---|---|
| D1 | **顺序化选择器的局部性**：无 DAG 就不能跨指令重关联/重结合，`(a<<2)+b` 这类形状依赖上游已经长成那样 | IR 优化器在前端 canonicalize（`Reassociate` 等属后续里程碑；当前形态下前端 codegen 的表达式直译已产出规整形状）；`AddressForm` 吃掉最大单项收益（`lea`）；质量差距用 §7 的 2× 指令数门禁持续量化，不猜测 |
| D2 | **无 TableGen 的维护成本**：pattern 与指令定义可能漂移；新增一条 x86 指令要同时改指令表、pattern、（未来）编码 | `Pat` 只引用 `MCIDesc` 的名字与操作数索引（编译期校验，§4.5）；指令表与 pattern 同在 `include/bcc/mi/`；规模临界点（第二目标）出现前不造 DSL——权衡细节见 [tablegen-target-description.md](tablegen-target-description.md) |
| D3 | **聚合 ABI/varargs 风险**：脱离 `llc` 意味着 SysV 分类由 bcc 自负全责，错一处即 ABI 不兼容 | 分类器先行、psABI 向量测试先行（§7.4），按"标量 → 聚合 → varargs"顺序逐构造启用；规约与测试向量在
[../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)；与 gcc 编译代码互操作是真正的契约（如 `printf` varargs） |
| D4 | **EFLAGS 生命周期**：`cmp/test` 隐式定义、`jcc/setcc/cmov` 隐式使用；选择器产出的 flag 区间若被 RA 拉长会碎裂 | 指令表把 `EFLAGS` 建为隐式 def/use（与 LLVM 匹配表的 `GIR_AddImplicitDef … EFLAGS Dead` 同型，`X86GenGlobalISel.inc:2607`）；flag 区间不存活时初版策略是重物化比较（不跨块保留 flag，`cmov` 行在 -O0 形态降级为分支对——见 §4.5 P6 的 O0 形态注记） |
| D5 | **`G_PHI` 的归属**：phi 不是选择对象 | `GenericLower` 保留 `G_PHI`（对齐 LLVM `G_PHI`，`GenericOpcodes.td:118`），`Select` 跳过之；PHIElim（M4）把它重写为寄存器拷贝——phi 的"拷贝所有权在 RA 侧"与 LLVM 相同 |
| D6 | **全局地址的寻址形态**：`is_rip` 与 PIC | 初版（Linux 非 PIC）全局地址直接 `movabsq $sym, %reg` 或 rip 相对；`G_GLOBAL_VALUE` 类 pattern 行在 M3 标量验收后才细化 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

> 本节类型均为**规划**，头文件路径 `include/bcc/mi/`（尚未创建）。`MachineFunction`/
> `MachineBasicBlock`/`MachineInstr`/`MIOperand`/`MCIDesc` 的完整定义在
> [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)；
> 此处只声明选择器对其的依赖面。

### 4.1 选择器视角的最小依赖声明

```cpp
// 依赖面（由 ../machine-ir/machine-ir-data-model.md 提供，规划）：
//  - class MachineFunction { MBBS, VRegInfo, FrameObjects, PrintTo(raw_ostream&) }
//  - class MachineBasicBlock { Instrs, Preds, Succs }
//  - class MachineInstr { Opcode(GOp|MCIDesc*), Operands, ImplicitDefs/Uses, MemRef? }
//  - class MIOperand   { Reg(vreg|phys)|Imm|FI|Mem(MemOperand)|Sym }
//  - struct MCIDesc    { Name, OutOps, InOps, RegClassConstraints, Flags,
//                        ImplicitDefs(含 EFLAGS), Latency, Ports }  // ~100 条 x86-64 表
//  - class MIBuilder   { SetInsertPt, Emit(desc, ops), Erase }    // §4.2 的 globalisel 对应
```

### 4.2 GenericLower：IR opcode → generic opcode 映射表

翻译是 1:1 的机械 switch（对齐 `IRTranslator.cpp:4864` 的 `HANDLE_INST` 分发），
预计 ~300 行：

| bcc IR opcode（`instruction.hh:16-65`） | `GOp` | LLVM generic 对应（`GenericOpcodes.td`） | 备注 |
|---|---|---|---|
| `kAlloca` | `G_ALLOCA` | `G_FRAME_INDEX`（:125）经帧分配落位 | 静态槽；M3 无动态 alloca |
| `kLoad`/`kStore` | `G_LOAD`/`G_STORE` | `G_LOAD`（:1383）/`G_STORE`（:1444） | 附宽度/对齐（来自 `ir::Type`） |
| `kGEP` | `G_GEP` | `G_PTR_ADD`（:534） | 字节偏移语义 |
| `kAdd`…`kXor`（10） | `G_ADD`…`G_XOR` | 同名（`G_ADD` :308 起） | 操作数类型 = bcc 类型 |
| `kFAdd`…`kFDiv`（4） | `G_FADD`…`G_FDIV` | 同名 | — |
| `kICmp`/`kFCmp` | `G_ICMP`/`G_FCMP` | :499 / `G_FCMP` | 谓词枚举随操作数 |
| `kTrunc`/`kZExt`/`kSExt` | `G_TRUNC`/`G_ZEXT`/`G_SEXT` | :83 / :74 / :52 | Legalize 残迹源 |
| `kFPTrunc`…`kUIToFP`（6） | `G_FPTRUNC`…`G_UITOFP` | 同名族 | SSE 转换指令的输入 |
| `kPtrToInt`/`kIntToPtr` | `G_PTRTOINT`/`G_INTTOPTR` | 同名 | x86 上恒 no-op 选择（`COPY`） |
| `kBr`/`kCondBr` | `G_BR`/`G_BRCOND` | `G_BR`/`G_BRCOND`（:1681） | 条件操作数为 i1 vreg |
| `kSwitch` | `G_SWITCH` | `G_SWITCH` | 本 pass 内即降为 `G_BRCOND` 链（初版线性；跳表归后续） |
| `kRet` | `G_RET` | `G_RET` | 返回值寄存器由 call 行规约 |
| `kUnreachable` | `G_UNREACHABLE` | 同名 | 选 `ud2` |
| `kPhi` | `G_PHI` | `G_PHI`（:118） | 保留，`Select` 跳过（D5） |
| `kCall` | `G_CALL` | LLVM 无 generic call（x86 在翻译段直接建 `CALL64r`，`X86CallLowering.cpp:350-356`） | bcc 保留 generic 形态进 Select（§4.6） |
| （无常量指令） | `G_CONSTANT`/`G_FCONSTANT`/`G_IMPLICIT_DEF` | 同名（`G_IMPLICIT_DEF` :111） | 操作数为常量/undef 时在使用点物化 |
| （无 IR 源） | `G_MEMCPY`（形态占位） | LLVM 无此 generic 名 | 聚合体不再作为寄存器值；成块拷贝行见 §3.2 |

**注记**：① 不引入 `G_MERGE_VALUES`/`G_UNMERGE_VALUES`（bcc 无向量）；② `undef` 参数 →
`G_IMPLICIT_DEF`；③ 常量操作数**在使用点**物化（LLVM 集中在入口块、事后由 `Localizer`
就近重物化——bcc 一步到位，§3.2）；④ 整型常量按使用类型决定 32/64 位形式；⑤
翻译失败（opcode 不在表内）为编译期 default 报错。

### 4.3 Legalize：规则结构与完整规则表

```cpp
// include/bcc/mi/legalize_rule.hh（规划）
#pragma once
#include "bcc/mi/generic_opcodes.hh"

namespace bcc::mi {

/// 同构于 llvm::LegalizeActions::LegalizeAction（LegalizerInfo.h:44-90）中
/// bcc 用得到的子集。
enum class LegalAction : uint8_t {
  kLegal,        ///< (op, type) 原样合法
  kWidenToI32,   ///< 整型算术/比较：操作数展宽到 i32（8/16 → 32；i1 按 0/1 展宽）
  kTruncArt,     ///< 结果按 C 语义截断：登记 G_TRUNC 残迹（与 kNewResType 配对即时消除）
  kShiftClamp,   ///< 移位量按操作数宽度截断（硬件语义，选择 imm 形式时再校验）
  kMemWidth,     ///< 访存：i1 视作 i8 内存访问，宽度决定指令形式
  kNoOpCast,     ///< ptr<->int 类 cast：选择时即 COPY
};

/// 规则表：每个 (opcode, src-type) 一行；匹配即原位重写。
struct LegalizeRule {
  GOp op;
  unsigned type_bits;    ///< 触发宽度（1/8/16；0 = 通配）
  LegalAction action;
  /// 原位重写：改写 mi 的操作数类型，并按需在旁登记展宽/截断残迹
  /// （残迹只允许成对出现：Widen 前置、Trunc 后置，二者在规则内即时配对消除）。
  void (*Rewrite)(class MachineInstr& mi, class MIBuilder& b);
};

}  // namespace bcc::mi
```

完整规则表（x86-64，约 10 行——这就是 bcc 全部的"类型合法化"）：

| R# | (opcode 族， 宽度) | 动作 | 说明 | x86/LLVM 依据 |
|---|---|---|---|---|
| R1 | `{G_ADD,G_SUB,G_MUL,G_AND,G_OR,G_XOR}`， 1/8/16 | `kWidenToI32` | 操作数展宽到 i32；**bcc 决定**（非 LLVM-x86 行为，见 §3.2） | promote 机制：`LegalizeIntegerTypes.cpp` `PromoteIntOp_*`（:2034 起）；x86 实际保留 s8/s16 legal（`X86LegalizerInfo.cpp:207`） |
| R2 | `{G_ICMP,G_FCMP}` 的整型操作数， 1/8/16 | `kWidenToI32` | 比较数展宽；结果恒 i1 | 同 R1 |
| R3 | `{G_SDIV,G_UDIV,G_SREM,G_UREM}`， 1/8/16 | `kWidenToI32` | 同 R1；除法本体 M3 直接选 `div/idiv`（R5 注） | `X86ISelDAGToDAG.cpp:6356-6402` |
| R4 | `{G_SHL,G_LSHR,G_ASHR}` 被移值， 1/8/16 | `kWidenToI32` | 被移值展宽到 i32 | 同 R1 |
| R5 | 除法/取余， 全宽度 | `kLegal` | 不做魔数除法（优化 concern）；i64 直接 `cqo+idivq`（§4.5 P7） | 魔数基础设施 `TargetLowering.cpp:7192`（`SignedDivisionByConstantInfo`）、`expandDIVREMByConstant` :8996——后续优化里程碑引用 |
| R6 | `{G_SHL,G_LSHR,G_ASHR}` 移位量 | `kShiftClamp` | 硬件按操作数宽度对移位量取模（64 位取低 6 位）；imm 立即形式只允许 ≤ 宽度 | x86 硬件语义；GISel 侧移位量类型约束 `clampScalar(1, s8, s8)`（`X86LegalizerInfo.cpp:274-280`） |
| R7 | `G_LOAD/G_STORE`， 1 位 | `kMemWidth` | i1 访存视作 i8（C 的 `_Bool` 内存形态）；其余宽度原样 | `movsbl/movzbl` 折叠依据 `MOVSX32rm8`/`MOVZX32rm8`（`X86InstrExtension.td:51/:77`） |
| R8 | `{G_TRUNC,G_ZEXT,G_SEXT}` 对 | `kTruncArt` | 相邻展宽+截断抵消（`zext(trunc x)` 回原宽度 → 删对）；不成对的残迹留给 Select 的扩展指令行 | artifact 合并思想（`LegalizationArtifactCombiner.h:35`）的配对特例 |
| R9 | `{G_PTRTOINT,G_INTTOPTR}` | `kNoOpCast` | 指针/整数同宽，选择时 `COPY` | — |
| R10 | `G_LOAD/G_STORE` 的 i64/f64 | `kLegal` | x86-64 原生宽度 | — |

显式**不在**规则表内：CTPOP/BSWAP 类（bcc IR 无对应 opcode、无 intrinsic；将来若加
`__builtin_popcount` 再议，届时对照 `X86LegalizerInfo.cpp:306/:319` 的 `G_BSWAP`/`G_CTPOP`
规则）；向量（不存在）；`Libcall` 动作（x86-64 标量 C 用不到软运行库）。

### 4.4 AddressForm：`MemOperand` 与成形器接口

```cpp
// include/bcc/mi/address_form.hh（规划）
#pragma once
#include "bcc/mi/generic_opcodes.hh"

namespace bcc::mi {

/// x86-64 完整内存操作数（LLVM 对应物：X86AddressMode，
/// llvm/lib/Target/X86/X86InstrBuilder.h:42 —— {BaseType, Base, Scale,
/// IndexReg, Disp, GV}；bcc 以 is_rip 覆盖 GV 场景）。
struct MemOperand {
  class MIOperand* base;     ///< 寄存器或帧索引（FI 由 PEI 期替换为 rbp/rsp+disp）
  class MIOperand* index;    ///< 可空
  unsigned scale = 1;        ///< ∈ {1, 2, 4, 8}
  int64_t disp = 0;
  bool is_rip = false;       ///< 全局地址的 RIP 相对形态（M3 后期）
};

/// 把访存/lea 目标地址的操作数树折叠成 MemOperand。CGP 的 optimizeMemoryInst
/// 的 generic-MIR 版（见 §2.4 的两个 LLVM 形成点）。
class AddressFormer {
 public:
  explicit AddressFormer(class MachineFunction& mf);
  /// 尝试折叠 `use` 的第 addr_opnum 个操作数的提供者树。
  /// 成功：物化 MemOperand、删除被消费的地址算术指令，返回 true。
  /// 失败：保持原状（Select 以 reg+reg 兜底形式处理），返回 false——不报错。
  bool Fold(class MachineInstr& use, unsigned addr_opnum);

  // 统计（§8）
  unsigned NumFolded = 0, NumUnfolded = 0;

 private:
  bool MatchBaseReg(class MIOperand& v, MemOperand& out);      // vreg 定义为地址基
  bool MatchAdd(class MachineInstr& add, MemOperand& out);     // base + idx*scale | base + disp
  bool MatchMulConst(class MachineInstr& mul, MemOperand& out);// idx * 2^n → scale
  bool MatchShiftConst(class MachineInstr& shl, MemOperand& out);// idx << n → scale
  bool MatchGepByteOffset(class MachineInstr& gep, MemOperand& out); // G_GEP(base, imm)
  bool MatchScaledTypeGep(class MachineInstr& gep, MemOperand& out); // 按元素宽度乘 scale
  bool MatchExtIndex(class MachineInstr& ext, MemOperand& out);// sext/zext 索引：ModRM/SIB 免费扩展
  class MachineFunction& mf_;
};

}  // namespace bcc::mi
```

识别并**消费**的形状（与既定设计一致）：

| 形状 | 折叠结果 |
|---|---|
| `G_GEP(base, idx_vreg)` × 元素宽度 2^n | `scale = 宽度` |
| `G_GEP(base, const)` | `disp += const` |
| `G_ADD(base, (G_MUL idx, 2^n))` / `(G_SHL idx, n)` | `index + scale` |
| 索引上的 `G_SEXT`/`G_ZEXT` | 直接消费（x86 的 SIB 索引寄存器对 32 位扩展免费——编码期选择） |
| 链式 `G_GEP(G_GEP(...))` | 递归合并 disp/scale |
| `G_ALLOCA` 槽 | `base = FI`（位移在 PEI 期落位） |
| 全局地址 | `is_rip = true`（非 PIC 初版） |

折不动的树（如运行时乘法索引 `idx * k`，k ∉ 2^n）原样留给 `Select` 的兜底
`mov`/`imul`/`add` 序列行。

### 4.5 Select：`Pat` 结构、种子表与主循环

```cpp
// include/bcc/mi/pattern.hh（规划）
#pragma once
#include "bcc/mi/address_form.hh"
#include "bcc/mi/generic_opcodes.hh"

namespace bcc::mi {

/// 无匹配哨兵（TableGen 的匹配表以 try-chain 表达同一概念）。
constexpr unsigned kNoMatch = 0;

/// 一次匹配的暂存区：Match 捕获的操作数供 Build 使用（避免二次匹配）。
struct MatchState {
  class MIBuilder* builder;                 ///< 插入点 = 根指令位置
  const class MemOperand* mem = nullptr;    ///< 捕获的地址（AddressForm 产出）
  const class MachineInstr* captured[4];    ///< 操作数提供者（imm/G_CONSTANT 树等）
  unsigned num_captured = 0;
};

/// 一条选择 pattern：谓词 + 构建器。TableGen 会把同形的东西编译成
/// GIM_*/GIR_* 编码（实例见 X86GenGlobalISel.inc:2586-2614 的 ADD32rr 项）；
/// bcc 直接保留 C++ 形态。TableGen 式的"特异性排序"由表内顺序人工维护：
/// 更受限的 pattern 排前，首个命中者胜（first-match-wins）。
struct Pat {
  const char* name;                          ///< 统计与差分报告用
  std::initializer_list<GOp> roots;          ///< 一级分发：可能命中的根 opcode
  unsigned (*Match)(const class MachineInstr& mi,
                    const class MachineFunction& mf, MatchState& st);  ///< 返回特异性分或 kNoMatch
  void (*Build)(class MachineInstr& mi, MatchState& st);
  ///< Build 义务：① Emit 目标 MCIDesc 指令（含寄存器类约束，S6——
  /// 等价于 GIR_ConstrainSelectedInstOperands）；② 标记 mi 待删；
  /// ③ EFLAGS 隐式 def/use 按指令表填写。
};

}  // namespace bcc::mi
```

种子 pattern 表（优先级从高到低；每行出处为 24.0.0git 逐条核实）：

| P# | generic 形状 | x86-64 选择 | LLVM 出处 |
|---|---|---|---|
| P1 | `G_GEP`/地址算术供给访存或 `lea` 形 | `lea`（`AddressForm` 已成形时近乎直选） | `LEA64_32r`（`X86InstrArithmetic.td:36`），寻址操作数 `lea64_32mem` 为 ComplexPattern 类 operand（`X86InstrOperands.td:522`），匹配函数 `selectAddr`（`X86ISelDAGToDAG.cpp:3275`） |
| P2 | `(shl x, k) + y` / `(mul x, 2^k) + y`（AddressForm 未消费时的显式行） | `leaq (y, x, k)` | 同 P1；LLVM 中该形状由 lea 的寻址 operand 匹配而非显式 `Pat` |
| P3 | `G_ADD/G_SUB i32/i64`（reg, reg） | `add/sub r/m, r` | 指令定义在 `X86InstrArithmetic.td`；GISel 匹配表实例 Rule 23656（`X86GenGlobalISel.inc:2586-2614`） |
| P4 | `G_ADD/G_SUB`（imm） | imm8/imm32 编码形式 | 同 P3 |
| P5 | `G_ICMP` 供给 `G_BRCOND` | `cmp` + `jcc`（i64/i32）；与 0 比较时 `test` 化简（`G_AND x, x` 或直接比较自身） | `JCC_1`/`JCC_4`（`X86InstrControl.td:75/:84`）；`TEST32rr`/`TEST64rr`（`X86InstrArithmetic.td:1321-1322`） |
| P6 | `G_ICMP` 作为值使用 | `setcc r8` + `movzx` 展宽到使用宽度（-O0 形态恒如此；`cmov` 形态待 select 引入后再议） | `SETCCr`（`X86InstrCMovSetCC.td:145`）；`MOVZX32rm8`/`MOVZX32rr8`（`X86InstrExtension.td:77` 区域）；对照 cmov pattern（`X86InstrCMovSetCC.td:93-114`，bcc IR 暂无 select opcode，本行为未来预留） |
| P7 | `G_SDIV/G_SREM i32` / `i64`（对偶出现时） | `cdq`/`cqo` + `idiv`；共享同一次符号扩展 | 手写 C++ 选择：`X86ISelDAGToDAG.cpp:6356-6402`（`ISD::SDIVREM/UDIVREM` 按宽度选 `IDIV8r…IDIV64m` 并发 `CDQ`/`CQO`，`CQO` 定义 `X86InstrExtension.td:33`）；指令本体 `defm IDIV: Div<0xF7,…>`（`X86InstrArithmetic.td:207`）。无对应 `.td` Pat——出处常被误记为 `X86InstrCompiler.td` |
| P8 | `G_MUL`（imm ∈ [-2^7, 2^7) / [-2^31, 2^31)） | `imul r, r, imm8/32` | `IMUL32rri8`/`IMUL64rri8`/`IMUL32rri`/`IMUL64rri32`（`X86InstrArithmetic.td:311-315`） |
| P9 | `G_ZEXT/G_SEXT` 展宽一个**刚加载**的值 | 折叠为 `movzbl/movsbl/...` 带符号/零扩展加载 | `MOVSX32rm8`（`X86InstrExtension.td:51`）、`MOVZX32rm8`（:77） |
| P10 | `G_LOAD/G_STORE`（带 `MemOperand`） | `mov` 按宽度 | `MOV32mr`/`MOV64mr`（`X86InstrMisc.td:571/:574`） |
| P11 | `G_FADD/G_FSUB/G_FMUL/G_FDIV` | SSE `addss/addsd/...` | `defm ADD : basic_sse12_fp_binop_p<0x58, "add", any_fadd, …>`（`X86InstrSSE.td:2769`，生成 ADDSS/ADDSD 等形式）；标量形态 `scalar_math_patterns<any_fadd, "ADDSS", …>`（:2875，ADDSD :2880） |
| P12 | SSE 转换 cast（`G_FPTOSI` 等） | `cvttss2si` 等 | `X86InstrSSE.td` |
| P13 | `G_CALL` | SysV：`rdi,rsi,rdx,rcx,r8,r9` / `xmm0-7`、栈实参、varargs `AL`、`call` 伪序列 | GISel：`X86CallLowering.cpp:322-470`（含 `AL` 装载 :437-450）；`CC_X86`（`X86CallingConv.td:1131`）、`CC_X86_64_C`（:523）、`RetCC_X86`（:510）；SDAG 侧 `X86ISelLoweringCall.cpp`。**规约本体见 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)**——这是表中最大单项 |
| P14 | `G_RET` | 返回值入 `rax`（聚合对 `rax:rdx`/`xmm0:1` 归 §4.6） | 同 P13 的 RetCC |
| P15 | `G_UNREACHABLE` | `ud2` | `def TRAP : I<0x0B, RawFrm, (outs), (ins), "ud2", [(trap)]>`（`X86InstrSystem.td:25`） |

选择器主循环（对齐 `InstructionSelectImpl::runOnMachineFunction`，
`InstructionSelect.cpp:151` 的"逆后序 × 逐指令"，无生成表环节）：

```text
SelectPass::Run(mf):
  for mbb in mf 的逆后序:
    for mi in mbb（自顶向下）:
      if mi.opcode ∉ GOp（已是目标指令 / COPY / G_PHI）: continue   # G_PHI 归 PHIElim（D5）
      best = null; best_score = 0
      for pat in patterns:
        if mi.opcode ∈ pat.roots:
          score = pat.Match(mi, mf, scratch)
          if score > best_score: best, best_score = pat, score     # 特异性序
      if best == null:
          Fail(mi)          # 报：函数名、IR 位置、未覆盖的 GOp 与操作数类型——无兜底（§3.2）
      else:
          best.Build(mi, mf, scratch)
          erase(mi); NumPatternHits[best.name]++
```

### 4.6 call lowering 的分类器/发射器分离

对齐 LLVM 的 Assigner/Handler 三件套（§2.2/S4），bcc 侧拆为两个纯函数族
（实现细节与 psABI 向量在
[../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)）：

```cpp
// include/bcc/mi/sysv_abi.hh（规划）
namespace bcc::mi {
/// 值分类：SysV 八字类（INTEGER/SSE）+ 聚合 ≤16B 的 per-8B 分类 + MEMORY。
struct SysVClass { enum Kind { kInteger, kSse, kMemory } kind; unsigned eightbytes; };
SysVClass Classify(const bcc::ir::Type& ty);

/// 位置分配：按六整数寄存器（rdi,rsi,rdx,rcx,r8,r9）/ xmm0-7 / 栈槽顺序，
/// 输出每个被拆分值的落点；varargs 场景额外产出 AL = 已用 SSE 寄存器数。
struct ArgLoc { bool in_reg; unsigned reg /*或栈偏移*/; };
std::vector<ArgLoc> AssignArgs(const std::vector<const bcc::ir::Type*>& args, bool is_vararg);
std::vector<ArgLoc> AssignRet(const bcc::ir::Type& ret);   // rax（+rdx/xmm1 对；>16B → sret）

/// 发射：P13 行的 Build 调用——为每个实参 Emit G_COPY（寄存器）或
/// store（栈槽），拼 call 伪指令与寄存器掩码，对称处理返回值。
}  // namespace bcc::mi
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 依赖 |
|---|---|---|---|
| `include/bcc/mi/machine_function.hh`、`machine_instr.hh`、`operand.hh`、`mci_desc.hh` | 新增 | MI 数据模型 + MIR 打印器 + MachineVerifier-lite | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md) |
| `include/bcc/mi/generic_opcodes.hh` | 新增 | §4.2 的 `GOp` 枚举（39 IR opcode + 物化族） | — |
| `include/bcc/mi/mir_builder.hh`、`src/mi/mir_builder.cc` | 新增 | `MIBuilder` | 数据模型 |
| `src/mi/generic_lower.cc` | 新增 | `GenericLowerPass::Run`：§4.2 映射 switch + 常量/undef 使用点物化 + `kSwitch` 降 `G_BRCOND` 链 | `generic_opcodes.hh` |
| `include/bcc/mi/legalize_rule.hh`、`src/mi/legalize.cc` | 新增 | §4.3 的 `LegalAction`/`LegalizeRule`/规则表 + 残迹配对消除 | `generic_lower.cc` |
| `include/bcc/mi/address_form.hh`、`src/mi/address_form.cc` | 新增 | §4.4 的 `MemOperand`/`AddressFormer` | `legalize.cc` |
| `include/bcc/mi/pattern.hh`、`include/bcc/mi/x86_patterns.hh`、`src/mi/select.cc`、`src/mi/x86_patterns.cc` | 新增 | §4.5 的 `Pat`/种子表/主循环 | `address_form.cc`、指令表 |
| `include/bcc/mi/sysv_abi.hh`、`src/mi/sysv_abi.cc`、`src/mi/x86_call_lower.cc` | 新增 | §4.6 分类器/分配器/发射器 | 规约见 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md) |
| `include/bcc/mi/isel_passes.hh` | 新增 | 四个 pass 的声明 + `-mbackend=native` 装配序 | [../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md) |
| `src/CMakeLists.txt` | 修改 | 新增 `bcc_mi` 库 | — |
| `tests/unittest/mi/*`、`tests/regression/isel/*` | 新增 | §7 的用例 | — |
| `tools/bcc_cc1.cc` | 修改 | `-emit-obj`/`-mbackend`/`-mir-stage`/`-verify-mir`（§6） | — |

**不修改**：`src/codegen/*`、`src/ir/*`、`src/as/*`（`Encoder` 原样，经
`Encoder::EncodeMI` 桥接，桥本身归 [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)
与 [../mc-layer/object-file-emission.md](../mc-layer/object-file-emission.md) 的发射侧）。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 对照

| LLVM 选项 | 语义 | bcc 规划对应 |
|---|---|---|
| `-global-isel[=0/1]`（`llvm/lib/CodeGen/CodeGenOptions.td`） | 路线开关 | 不需要：bcc 只有原生路线 |
| `-global-isel-abort=0/1/2` | 失败回退/abort/仅诊断 | 不需要：恒为 abort 语义（无第二条路线可回退） |
| `-stop-after=<pass>`（`CodeGenOptions.td:753`；GISel 惯用名 `ir-translator`/`legalizer`/`instruction-select`） | 段间 MIR | `-mir-stage=<generic-lower\|legalize\|address-form\|select>` |
| `-verify-machineinstrs`（`CodeGenOptions.td:762`） | MI 验证 | `-verify-mir`（debug 构建默认开） |
| `-O0` → FastISel、`-O1+` → SDAG（`TargetPassConfig.cpp:853-865`） | 级别选路线 | 不需要：bcc 单路线，无 FastISel 对应物 |

### 6.2 bcc 选项设计（规划）

```sh
# 原生选择（M3 验收前默认仍为 llc 路线）
bcc-cc1 -emit-obj -mbackend=native t.c

# 段间观察（每段后打印 MachineFunction）
bcc-cc1 -emit-obj -mbackend=native -mir-stage=generic-lower t.c
bcc-cc1 -emit-obj -mbackend=native -mir-stage=legalize      t.c
bcc-cc1 -emit-obj -mbackend=native -mir-stage=address-form  t.c
bcc-cc1 -emit-obj -mbackend=native -mir-stage=select        t.c

# 调试构建：每段后跑 MachineVerifier-lite
bcc-cc1 -emit-obj -mbackend=native -verify-mir t.c

# 回退旧路径（对照/逃生舱，永不自动触发）
bcc-cc1 -emit-obj -mbackend=llc t.c
```

**没有阈值参数**：四段的规则都是精确枚举（提升、折叠、匹配），LLVM 里那些
启发式开关（combiner 规则开关、bank 模式选择）在 bcc 没有对应物；唯一行为开关是
`-mbackend` 与 `-mir-stage`。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 分层

| 层 | 手段 | 对标 LLVM |
|---|---|---|
| L1 单元 | 每条 `LegalizeRule`/每个 `Pat`/每个 `AddressFormer::Match*` 的 gtest：构造 minimal MIR，断言输出指令序列精确匹配 | GISel 每构造一个 `.ll`（`llvm/test/CodeGen/{X86,AArch64}/GlobalISel/`，225/840 个文件） |
| L2 阶段 golden | 四段各自的 MIR 文本 fixture（exact-match、稳定编号、确定性输出） | `llc -stop-after=<pass>` + FileCheck |
| L3 语料差分执行 | 同一语料，bcc 原生 `.o` 与 `llc -O0` 产物分别链接执行，行为零差异（沿用既有"emitted `.ll` 由 clang 编译执行"的 oracle 风格） | LLVM 的 abort 对照法 |
| L4 指令数门禁 | 原生路径指令条数（经 `as/` 的 symbol/section 尺寸度量）≤ 2× `llc -O0`；字节级 diff 是跟踪指标而非门禁（指令选择差异是合法的） | LLVM 对 GISel vs SDAG 同样只比质量指标不比字节 |
| L5 ABI 契约 | P13 行专用：结构体按值/`sret`/varargs/混合签名调用 gcc 编译的函数（`printf` 是酸测）——测试向量在 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md) | psABI 本身 |
| L6 验证器 | 每段后 MachineVerifier-lite（操作数类型/寄存器类/`MemOperand` 合法性） | `MachineVerifier` |

### 7.2 每阶段代表性用例

| 阶段 | 用例（C 源 → 断言） |
|---|---|
| `GenericLower` | `int f(int a,int b){return a+b;}` → 恰 1 条 `G_ADD`；常量 `a+1` → 使用点 1 条 `G_CONSTANT` + `G_ADD`；`?:` 的分支形态 → `G_ICMP`+`G_BRCOND`+`G_PHI` |
| `Legalize` | `char`/`short` 算术（`char c=a+b`）→ i32 域运算 + 截断；`zext(trunc x)` 对 → 抵消；`i8` 内存读写 → i8 宽度保留 |
| `AddressForm` | `a[i]`（`int*`，i 为 vreg）→ `scale=4`；`s.f`（常量偏移）→ `disp`；`p->tab[x]` 双重 `G_GEP` → base+index+scale+disp 单块；`a[i]*3` 的索引（非 2^n）→ 折叠失败走兜底行 |
| `Select` | P2：`(x<<2)+y` → 单条 `leaq (y,x,4)`；P5：`x==0` 分支 → `test` 而非 `cmp $0`；P6：`x<y` 作返回值 → `setcc`+`movzx`；P7：`(a/b)+(a%b)` → 一次 `cqo`+`idivq` 共享；P8：`a*7` → `imul` imm 形式；P13：六参函数调用 → rdi…r9 落位 |

### 7.3 覆盖义务

1. **每 pattern 一条 C 用例**：§4.5 表的 P1–P15 每行至少一条可执行 C 源进入差分语料。
2. **每 legalize 规则一条**：R1–R10 同上。
3. 缺口即失败：`Select` 未命中 → 测试红（无兜底可掩盖）。

### 7.4 验收标准（M3 / "ISel-0"，与路线图一致）

1. 标量 int/FP 语料全量经 `-mbackend=native` 编到 `.o`（`as/` 层不变）并**正确执行**，
   零 `llc` 依赖（被选择的构造不再走文本路径）。
2. 指令条数 ≤ 2× `llc -O0`（L4 门禁）；首版寄存器策略刻意平凡（除 scratch 外全走栈槽），
   使验收是**孤立的选择正确性**——RA 质量另计（见
   [../register-allocation/bcc-regalloc-design.md](../register-allocation/bcc-regalloc-design.md)）。
3. 四段 MIR 打印器 golden 稳定（L2 全绿，编号无关化后可精确匹配）。
4. P13/P14 的 ABI 契约在标量范围内与 gcc 编译代码互操作通过（L5）；聚合 ≤16B 与 varargs
   行随 M3.7/M5 启用前必须先有 L5 向量（§3.3 D3）。

---

## 8. 可观测性设计（Observability）

**统计量**（对齐 LLVM 的 per-pass `STATISTIC` 风格）：

| 统计量 | 含义 |
|---|---|
| `generic-lower-NumInstrs` | 翻译产出的 generic 指令数（含常量物化） |
| `legalize-NumWidened` | R1–R4 触发的展宽次数 |
| `legalize-NumArtifactsEliminated` | R8 抵消的展宽/截断对 |
| `address-form-NumFolded` / `NumUnfolded` | 成功/放弃折叠的地址操作数 |
| `select-NumPatternHits{<pat-name>}` | 按 pattern 分桶的命中数（P1–P15） |
| `select-NumFails` | 未命中次数（非零即红，正常构建应恒 0） |

**段间观察与失败报告**：

```sh
# 任一阶段后的 MIR（等价 llc -stop-after）
bcc-cc1 -emit-obj -mbackend=native -mir-stage=select t.c 2>mir.txt >/dev/null

# 未覆盖构造的失败报告（无 ResetMachineFunction 兜底，必须直接可诊断）：
error: instruction selection failed: function 'f': G_ICMP s16 has no matching
pattern (root = G_ICMP, width = 16, defined at t.c:3)
```

- 失败信息三要素：函数名、IR 位置（bcc 的 codegen 保留源偏移）、未覆盖的
  `GOp` + 类型——对应 LLVM `FailedISel` 属性 + `reportTranslationError`
  （`IRTranslator.cpp:887-894`）给出的信息，但 bcc 一次性给全。
- `-print-before/-print-after=<pass>` 风格的逐 pass dump 与
  [../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)
  的观测约定一致。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

路线图 M3 内的任务拆分（**先算术、后内存、再调用**；每个任务以前一任务的 golden 全绿为闸）：

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| M3.0 MI 数据模型落地 | [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md) 评审通过 | `MachineFunction`/`MBB`/`MI`/`MIOperand`/`MCIDesc` + MIR 打印器 + verifier-lite | 打印输出确定性；golden 可精确匹配 |
| M3.1 `GenericLower`（算术/比较/控制子集） | M3.0 | §4.2 映射 switch（`kCall`/聚合暂缺） | 标量算术函数的 generic MIR golden 全绿 |
| M3.2 `Legalize` | M3.1 | R1–R10 + 残迹配对消除 | i8/i16 用例提升正确；`-stats` 中 `NumArtifactsEliminated` 与用例吻合 |
| M3.3 `Select` 算术/比较/控制行 | M3.2 | P3–P8、P15 + 主循环 + 失败报告 | 算术/分支语料差分执行一致；P2 的 lea 行与 P5 的 test 化简正确 |
| M3.4 `AddressForm` + 访存行 | M3.3 | `MemOperand`/`AddressFormer` + P1/P9/P10 | 数组/指针/结构体字段语料一致；`NumUnfolded` 只出现在非 2^n 索引用例 |
| M3.5 FP 行 | M3.4 | P11/P12 | FP 语料差分一致（`addss/addsd`、`cvttss2si`） |
| M3.6 call lowering（SysV 标量） | M3.5 + 分类器（[../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md) 的向量先行） | §4.6 + P13/P14 | 与 gcc 编译代码互操作（含 glibc 调用、`printf` varargs 只读侧）通过 |
| M3.7 聚合 MIR 形态 + `G_MEMCPY` 形态行 + `is_rip`/全局地址 | M3.6 | 聚合 load/store/MEMCPY 行、P1 的 rip 分支、D6 | 聚合 ≤16B 按值传参 + `sret` 经 L5 向量后启用 |
| M3.8 指令数门禁与差分语料收口 | M3.3–M3.7 | L4 度量脚本 + 语料清单 | ≤ 2× `llc -O0`；行为零差异；`select-NumFails == 0` |

**完成定义**（M3 退出条件）：

1. §7.4 的四条验收全部满足；gtest 全量保持绿（现基线 643）且新增 L1/L2 用例计入。
2. 四段中任何一段都可以用 `-mir-stage=<name>` 独立复现并 golden 检验——分段纪律的
   最终检验标准。
3. §4.5/§4.3 每一行都有对应的 L1 用例与 LLVM 出处注记（出处漂移时更新本文档，不改动既定语义）。
4. `-mbackend=llc` 仍为默认；翻转默认值是独立决策（依据 M3.8 的门禁数据），不属于本设计稿。

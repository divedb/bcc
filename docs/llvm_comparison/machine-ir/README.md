# 机器 IR 层与机器 Pass 管线（B0：Machine IR & Pass Pipeline）

> B0 是 bcc 原生后端的地基：定义所有机器 pass 共同操作的表示层（`MachineFunction`/
> `MachineBasicBlock`/`MachineInstr`/`MIOperand`/`MCIDesc`）与驱动这些 pass 的管线
> 基础设施（`MachineFunctionPass` 基类、按名注册与装配、截取与观测）。对应 LLVM
> `llvm/lib/CodeGen` 里的 Machine IR 类族与 `TargetPassConfig` 装配机制；自本 Phase 起，
> 后端不再委托外部 `llc`，而由 bcc 进程内的机器 pass 管线接管。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | Phase 总览（B0） |
> | LLVM 参照 | `llvm/include/llvm/CodeGen/MachineFunction.h`、`MachineBasicBlock.h`、`MachineInstr.h`、`MachineOperand.h`、`MachineRegisterInfo.h`、`MachineFunctionProperties.h`、`llvm/include/llvm/MC/MCInstrDesc.h`、`llvm/lib/CodeGen/TargetPassConfig.cpp`、`llvm/include/llvm/CodeGen/MachineFunctionPass.h`、`llvm/include/llvm/Passes/MachinePassRegistry.def`、`llvm/lib/CodeGen/MIRPrinter.cpp`、`llvm/lib/CodeGen/MIRParser/` |
> | 依赖 | `bcc_ir` 数据模型（`include/bcc/ir/`，use 链 + RAUW 已落地，commit `5962468`）；`as/` 编码与目标层（`src/as/`，已实现、未接入管线） |
> | 被依赖 | B1–B6 全部 Phase（指令选择、调度、寄存器分配、帧 lowering、机器窥孔、MC 层） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

> **基线声明**：LLVM = `/home/gc/llvm-project`（24.0.0git，commit `a77ed27f054e`，本地构建
> `build/bin/clang-24`；文中路径与行号在写作时逐条核实）。bcc = `main` 分支（commit
> `5962468` 之后）。路线图里程碑映射：M3 = 本 Phase 的数据模型 + 指令选择（B1）+ 直通发射；
> M4 = RA-1 + PEI-lite（B3/B4 的简化形态）；M5 = 全局 RA；M6 = 窥孔 + 可选调度。

---

## 1. 阶段定位与设计目标

### 1.1 在 LLVM 后端管线中的位置

LLVM 的后端管线由 `CodeGenTargetMachineImpl::addPassesToGenerateCode`
（`llvm/lib/CodeGen/CodeGenTargetMachineImpl.cpp:109-134`）装配：`createPassConfig` →
`PassConfig->addISelPasses()`（IR 侧准备 + 指令选择，`TargetPassConfig.cpp:935-956`）→
`PassConfig->addMachinePasses()`（机器侧全部 pass，`TargetPassConfig.cpp:983-1179`）→
AsmPrinter。B0 覆盖其中**与目标无关的机器层地基**：

| LLVM 构件 | bcc 规划物（本 Phase） |
|---|---|
| `MachineFunction`/`MBB`/`MI`/`MachineOperand`/`MCInstrDesc`/`MachineRegisterInfo` | `include/bcc/mi/` 五件套（`machine-ir-data-model.md`） |
| `MachineFunctionPass` + `MachineFunctionProperties` | `mi::MachineFunctionPass` + `MFProperties`（`machine-pass-pipeline.md`） |
| `TargetPassConfig::addMachinePasses` 装配顺序 | `BuildNativePipeline`（`machine-pass-pipeline.md` §5.2 表） |
| `MachinePassRegistry.def` 文本名 + `llc -run-pass=` / `-stop-after=` | `MachinePassRegistry` + `-run-machine-pass=` / `-emit-mir=` |
| `.mir` 打印/解析（`MIRPrinter.cpp`、`MIRParser/`） | `mir_printer.hh` round-trip |
| `MachineVerifier` | `VerifyLite`（Debug 逐 pass） |

输入输出：**输入**是 `ir::Module`（现有前端/中端产物，`src/codegen/codegen_module.cc:9`
的 `EmitTranslationUnit` 止于此）；**输出**是逐函数的 `mi::MachineFunction`，交给 B1
（指令选择）填充目标指令，最终经 B6 走 `as/` 层（`Encoder`、`Section`/`Fixup`、
`ElfWriter`）产出 `.o`/`.s`。

### 1.2 贯穿示例：一条 `add i32` 怎么变成 MachineInstr

各层职责用同一例子串起来（详细逐行见 `machine-ir-data-model.md` §1.2）：

```text
IR:        %c = add nsw i32 %a, %b            ← 现状：IRPrinter 打成 .ll，喂 llc（终态将被替换）
                                              B0 之后：bcc 进程内持有 ir::Instruction
   │ B1 指令选择（不在本 Phase，但输入/输出类型是本 Phase 定义的）
MIR:       %0:gr32 = ADD32rr %1:gr32, %2:gr32, implicit-def dead $eflags
            ↑ 三个责任方各管一段：
            · MCIDesc（指令表行）告诉"有几个显式操作数、谁是 def、tie 到谁、隐式读写 $eflags"
              —— implicit-def dead $eflags 是 MachineFunction::CreateMachineInstr 按
              desc 自动补的，不是选择器手写（对齐 MachineFunction.cpp:464-469 +
              MachineInstr.cpp:90 附近的 addImplicitDefUseOperands）。
            · MachineOperand（位域 + 联合体）承载 %1:gr32 的 reg/subreg/kill 位，寄存器
              操作数同时挂在 MachineRegisterInfo 的 def–use 双链上（LLVM 用
              Contents.Reg.Prev/Next，bcc 同构，machine-ir-data-model.md §2.6）。
            · MachineBasicBlock/MachineFunction 提供块序、编号、CFG 双轨（terminator
              操作数 + 显式 pred/succ）与池化所有权。
   │ B3 RA（M4）
MIR:       $eax = ADD32rr killed $eax(tied-def 0), killed $ebx, implicit-def dead $eflags
            ← MFProperties::NoVRegs 置位；后 RA pass 据此跳过
   │ B6 MC 层（M3 直通路径）
bytes:     01 d8                               ← Encoder::EncodeMI 复用 src/as/ 的 ModRM/SIB/REX 路径
```

B0 的验收即：**上图第二行右侧的所有结构存在、可打印（round-trip）、可被 pass 增删改而
def–use 链保持一致、且单 pass 可从文本驱动**。指令选择只管"把第一行变成第二行"。

### 1.3 里程碑映射

| 里程碑 | 内容 | 依赖本 Phase 的交付 |
|---|---|---|
| M3 | 机器 IR 层 + 原生指令选择 + 直通发射 | 数据模型 T1–T7、管线 T1–T4（见两篇主题文档 §9） |
| M4 | RA-1 + PEI-lite | 管线 T5（fast 形态装配）、`MFProperties::NoVRegs` |
| M5 | 全局 RA（greedy 形态） | `LiveIntervals` 等机器分析在管线中的挂点 |
| M6 | 窥孔 + 可选调度 | `MCIDesc.latency/ports` 列、post-RA pass 位点 |

---

## 2. 核心算法总览

本 Phase 的两篇主题文档分工如下。

### 2.1 数据模型

详见 [machine-ir-data-model.md](machine-ir-data-model.md)。

- **LLVM 侧**：`MachineFunction` 的持有物与指令分配器（`CreateMachineInstr`/`deleteMachineInstr`
  的池化语义，析构被禁用）；`MachineBasicBlock` 的 CFG 双轨与 splice/split 族；
  `MachineOperand` 的 21 种类型与修饰位（寄存器操作数即 MRI 链节点）；
  `MCInstrDesc` 的标志位/约束/隐式表；`MachineRegisterInfo` 的 def–use 遍历器；
  `MachineFrameInfo`/`MachineMemOperand`/`MachineModuleInfo`；伪指令
  （`PHI`/`COPY`/`IMPLICIT_DEF`/`REG_SEQUENCE`/`SUBREG_TO_REG`，`TargetOpcodes.def`）与
  `X86ExpandPseudo.cpp` 的后 RA 展开；`.mir` 文本格式与单 pass 驱动。
- **bcc 侧**：`include/bcc/mi/` 的完整 C++ 设计稿（`MCIDesc` 含 `latency/ports` 列、
  `MIOperand` 9 种类型、所有权与生命周期、与 LLVM 逐类对照表）。

### 2.2 机器 Pass 管线

详见 [machine-pass-pipeline.md](machine-pass-pipeline.md)。

- **LLVM 侧（骨架表）**：`addISelPasses`（IR 侧准备：`addIRPasses`/`addCodeGenPrepare`/
  `addISelPrepare`/`addCoreISelPasses`）与 `addMachinePasses` 的完整顺序逐行核对表；
  RA 块两条路径（`addOptimizedRegAlloc` 的 17 步 vs `addFastRegAlloc` 的 3 步）；
  机器 pass 基类与 `MachineFunctionProperties` required/set/cleared 机制；
  pass 注册（`MachinePassRegistry.def`）与 `llc` 的截取选项。
- **bcc 侧**：`MachineFunctionPass` 基类 + 注册表 + `MachinePipelineBuilder`；
  M3/M4 各阶段管线顺序表；`-mbackend=llc|native` 回退开关。

---

## 3. 本目录文档索引

| 文档 | LLVM 参照 | 依赖 | 优先级 | 实现状态 |
|---|---|---|---|---|
| [machine-ir-data-model.md](machine-ir-data-model.md) | `MachineFunction/MBB/MI/Operand/MCInstrDesc/MRI` 类族、`TargetOpcodes.def`、`MIRPrinter/MIRParser`、`X86ExpandPseudo.cpp` | `bcc_ir`（use 链）、`as/`（`Reg` 编码） | P0 | 未实现（设计稿） |
| [machine-pass-pipeline.md](machine-pass-pipeline.md) | `TargetPassConfig.cpp`、`MachineFunctionPass.h`、`MachinePassRegistry.def`、`CodeGenTargetMachineImpl.cpp`、`llc.cpp`、`BackendUtil.cpp` | `machine-ir-data-model.md`、`../opt/infra/pass-manager.md` 概念 | P0 | 未实现（设计稿） |

规划中（见 [implementation-roadmap.md](../overview/implementation-roadmap.md)）：
B1 [instruction-selection/](../instruction-selection/README.md)（SelectionDAG 路线、bcc 分阶段选择器）、
B2 [instruction-scheduling/](../instruction-scheduling/README.md)、
B3 [register-allocation/](../register-allocation/README.md)、
B4 [frame-lowering/](../frame-lowering/README.md)、
B5 [machine-optimization/](../machine-optimization/README.md)、
B6 [mc-layer/](../mc-layer/README.md)。

---

## 4. 前置与后继

**前置**：

- `../opt/` 体系的 pass 管理器概念——中端定义了 `PassManager`/`AnalysisManager`/
  `PreservedAnalyses` 的执行模型与 `kName` 注册约定（[pass-manager.md](../opt/infra/pass-manager.md)），
  机器层的 `MachinePipelineBuilder::Run` 与 `MachinePassRegistry` 是同型机制的窄化
  （单一 IR 单元 `MachineFunction`，无分析缓存树，保留属性护栏）；
  [optimizer-architecture.md](../opt/infra/optimizer-architecture.md) 给出的 IR 单元层级对照里，
  MachineFunction 是 LLVM 有而 bcc 新增的第四种单元。
- `bcc_ir` 的 use 链 + RAUW（`include/bcc/ir/use.hh`、`src/ir/value.cc`，commit `5962468`）：
  MIR 的寄存器操作数内嵌 def–use 链与之同构（操作数槽位即链节点）。
- `as/` 目标层（`src/as/`，已实现未接线）：`Encoder::EncodeMI`（规划）复用其
  ModRM/SIB/REX 路径与 `Section`/`Fixup`/`ElfWriter`；`Reg`/`RegClass`
  （`include/bcc/as/register.hh`）是物理寄存器编码的唯一事实来源。

**后继**（均依赖本 Phase 类型与管线存在）：

- B1 [instruction-selection/README.md](../instruction-selection/README.md)：把 `ir::Instruction` 变成
  `mi::MachineInstr`，其输出即 [machine-ir-data-model.md](machine-ir-data-model.md) §4.8 的构造调用。
- B2 [instruction-scheduling/README.md](../instruction-scheduling/README.md)：消费 `MCIDesc.latency/ports`，
  输出重排后的 MBB 指令序。
- B3 [register-allocation/README.md](../register-allocation/README.md)：消费 `MachineRegisterInfo` 链，产出
  `NoVRegs` 的 MIR。
- B4 [frame-lowering/README.md](../frame-lowering/README.md)：PEI，填充 `MachineFrameInfoLike`、消除 `kFI` 操作数。
- B5 [machine-optimization/README.md](../machine-optimization/README.md)：post-RA 窥孔/清理，以 `no_vregs` 跳过模式工作。
- B6 [mc-layer/README.md](../mc-layer/README.md)：`Encoder::EncodeMI` + `as::Section`/`ElfWriter` 的装配与
  AsmPrinter 对位。

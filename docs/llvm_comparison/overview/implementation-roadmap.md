# bcc 演进路线图：向 LLVM 学习（bcc Improvement Roadmap: Learning from LLVM）

这是 bcc 的执行计划，综合全树各文档的结论：
架构地图见 [compiler-architecture.md](compiler-architecture.md)，中端里程碑的逐步
展开见 [ir-optimizer-milestones.md](ir-optimizer-milestones.md)，逐策略细节见
`../opt/` 体系，后端各阶段细节见 `../machine-ir/` … `../mc-layer/` 七个 Phase 目录。
每个里程碑列出：范围、前置、具体工作项、被采纳的 LLVM 机制（`Adopting:`）、
验收标准与规模估计。估计假定既有代码库标准（风格、每组件单测、clang-diff 回归
语料每步保持绿）。

优先级排序依据：(1) 先解锁其余一切（use 链表、verifier），(2) 每工程小时的用户可见
质量（mem2reg——`-O0` 形状的修复），(3) 正确性攸关的所有权（ABI/RA）先于质量攸关的
（调度），(4) 永不破坏让本项目可验证的差分测试预言机。

**基线声明**：LLVM = `/home/gc/llvm-project`（24.0.0git，本地构建
`build/bin/clang-24`；引用逐条核实）。bcc = `main` 分支（commit `5962468` 之后——
M0 的 Step 0.1 use 链表/RAUW 已在该提交完成）。测试基线：gtest 643 例全绿。

> | 项 | 内容 |
> |---|---|
> | 文档类型 | 总览（执行计划/路线图；非策略文档，不适用 9 节模板） |
> | LLVM 参照 | `llvm/lib/IR/Verifier.cpp`、`llvm/include/llvm/IR/{PassManager.h,Analysis.h}`、`llvm/lib/Passes/PassBuilderPipelines.cpp`、`llvm/lib/Transforms/Utils/{PromoteMemoryToRegister.cpp,Local.cpp,BasicBlockUtils.cpp}`、`llvm/lib/Transforms/Scalar/{DCE.cpp,SimplifyCFGPass.cpp,EarlyCSE.cpp,SCCP.cpp}`、`llvm/lib/CodeGen/{RegAllocFast.cpp,RegAllocGreedy.cpp,RegisterCoalescer.cpp,PrologEpilogInserter.cpp,PeepholeOptimizer.cpp,BranchFolding.cpp,MachineScheduler.cpp}` |
> | 依赖 | [compiler-architecture.md](compiler-architecture.md)（架构前提）；各里程碑的细粒度依赖在正文标注 |
> | 被依赖 | [ir-optimizer-milestones.md](ir-optimizer-milestones.md)（M0–M1 = 本文前两个里程碑）、后端 7 个 Phase 目录（M3+） |
> | 优先级 | P0（排序即优先级：M0 → M1 → M3 → M4 → …） |
> | 实现状态 | M0/Step 0.1 已完成（commit `5962468`）；其余全部未实现（设计稿） |

---

## 里程碑总览（Milestone overview）

| 里程碑 | 主题 | 规模估计 | 硬依赖 | 对应体系文档 |
|---|---|---|---|---|
| M0 | IR 变更基础（use 链表/verifier/folder） | ~1.5k 行（0.1 已完成） | 无 | `../opt/infra/ir-mutation-foundation.md` 等 |
| M1 | Pass 管理器 + 首批标量管线 | ~3.5k 行 | M0 | `../opt/infra/pass-manager.md` 等 |
| M2 | 前端 ABI 补全（预定义宏、varargs） | 小（宏表 + 4 个 intrinsic） | 无（可与 M0/M1 并行） | 总索引前端行 |
| M3 | 机器 IR 层 + 原生指令选择 | ~5k 行 | M0（软边） | `../machine-ir/`、`../instruction-selection/` |
| M4 | RA-1（局部）+ PEI-lite | ~2.5k 行 | M3 | `../register-allocation/`、`../frame-lowering/` |
| M5 | 全局 RA + 合并 | ~3k 行 | M4 | `../register-allocation/` |
| M6 | 机器窥孔 + 可选调度 | ~1.5k 行 | M5 | `../machine-optimization/`、`../instruction-scheduling/` |
| M7 | 后端解锁的 IR 级升级（延伸） | 按项另计 | M6 | `../opt/` 延后清单各项 |

---

## 里程碑 M0 — IR 变更基础（IR manipulation foundations）

**Adopting**: LLVM 的 `Use`/`User` 双向 def–use 模型 + `Verifier`
（`llvm/lib/IR/Verifier.cpp`）+ `IRBuilder` 的折叠行为（`ConstantFolder`）。

- `Use` 节点侵入 `Value`；`Instruction` 操作数改为 `Use[]`；
  `ReplaceAllUsesWith`、`UseEmpty`、`DropAllReferences`。
  **已完成**：commit `5962468`（"Add IR use lists with RAUW, optimizer Step 0.1"），
  落地内容与完成态描述见
  [compiler-architecture.md](compiler-architecture.md) §2.3 与
  [../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)
  （测试 `tests/unittest/ir/use_list_test.cc` 7 例全绿，目标 `bcc_ir_test`）。
- `IRVerifier`，检查不变量清单（见
  [../opt/infra/ir-verifier.md](../opt/infra/ir-verifier.md)）；接入 `cc_dump`
  （codegen 之后）与未来每个 pass 的测试（`-verify-each`）。
- 常量折叠核心（共享 folder）：整数恒等式 + cast 折叠，供 `IRBuilder` 使用
  （在 `-O0` 也折叠，同 LLVM 的 `ConstantFolder`），随后供各 pass 使用。语义与
  边界（移位/除零不折叠等）见
  [../opt/simplify/constant-folding.md](../opt/simplify/constant-folding.md)。
- 附加的容器手术（Step 0.2，与 verifier 同批落地）：`BasicBlock` 的
  `EraseInstruction`/`ReplaceInstruction`/`PrependPhi`、`Function::EraseBlock`、
  `PhiNode::RemoveIncoming`、header-only 的 `include/bcc/ir/cfg.hh`
  （Successors/Predecessors/RPO/可达性）——清单见
  [../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)。

工作项与位置：

| 路径 | 变更 |
|---|---|
| `include/bcc/ir/use.hh` | ~~新~~ **已落地**（`Use` 节点，73 行） |
| `include/bcc/ir/value.hh` | ~~use 链表成员 + 公开 API~~ **已落地**（`value.hh:64-90`） |
| `include/bcc/ir/instruction.hh` | ~~操作数改 `std::vector<Use>`~~ **已落地**（`:118-126`）；其余不动 |
| `include/bcc/ir/verifier.hh` + `src/ir/verifier.cc` | 新——结构检查器 |
| `include/bcc/ir/folder.hh` + `src/ir/folder.cc` | 新——纯函数折叠 API |
| `include/bcc/ir/ir_builder.hh` | 各 `Create*` 接入折叠 |
| `include/bcc/ir/cfg.hh` | 新——CFG 只读工具 |
| `tests/unittest/ir/` | 增 verifier/cfg/folder 套件（并入既有 `bcc_ir_test` 目标） |
- **单测**：use-list 变更不变量（已有）；约 20 个 verifier 负例；打印器不变
  （`-O0` 除合法折叠常量外无输出差异）。
- **规模**：约 1.5k 行（其中 use 链表部分约 0.5k 含测试，已完成）。
  **标准**：全部既有测试绿（现基线 643 例）；`-O0` 输出除合法折叠常量外字节一致。

逐步展开（Step 0.1–0.4 与 Phase 0 出口门禁）见
[ir-optimizer-milestones.md](ir-optimizer-milestones.md) §1。

## 里程碑 M1 — Pass 管理器 + 首批标量管线（Pass manager + first scalar pipeline）

**Adopting**: New PM 的*形状*（函数粒度的 `PassManager`/`AnalysisManager`/显式失效——
`llvm/include/llvm/IR/PassManager.h`、`Analysis.h`）+ LLVM 的"轮次式"规范化管线形状
（`PassBuilderPipelines.cpp`）。

- `FunctionPassManager` + `FunctionAnalysisManager` + pass 注册，接进
  `cc_dump -O1`。机制设计见
  [../opt/infra/pass-manager.md](../opt/infra/pass-manager.md)。
- `DominatorTreeAnalysis`（Cooper-Harvey-Kennedy 两循环迭代；失效时全量重算）。
  见 [../opt/infra/cfg-and-dominator-analysis.md](../opt/infra/cfg-and-dominator-analysis.md)。
- Pass，按落地顺序：**mem2reg**（Cytron promote；单 pass 价值最高——删除 bcc 的
  alloca/load/store 海；对应文档
  [../opt/ssa/promote-memory-to-register-mem2reg.md](../opt/ssa/promote-memory-to-register-mem2reg.md)）、
  **DCE**（对应文档
  [../opt/deadcode/dead-code-elimination-dce.md](../opt/deadcode/dead-code-elimination-dce.md)）、
  **SimplifyCFG-lite**（规划文档：`opt/cfg/simplify-cfg-pass-architecture.md`，未撰写）、
  **InstCombine-lite**（casts 子篇已写：
  [../opt/simplify/instruction-combining-casts.md](../opt/simplify/instruction-combining-casts.md)；
  主篇规划中）、**EarlyCSE**（+同 alloca store→load 转发；规划文档：
  `opt/redundancy/early-common-subexpression-elimination-earlycse.md`，未撰写）、
  **SCCP-lite**（规划文档：`opt/simplify/sparse-conditional-constant-propagation-sccp.md`，
  未撰写）。
- 轮次式管线 `×3`，以变更驱动的迭代上限封顶。

工作项与位置：

| 路径 | 变更 |
|---|---|
| `include/bcc/opt/opt_pass.hh` | 新——`Analysis`、`FunctionPass`、`FunctionAnalysisManager`、`FunctionPassManager` |
| `src/opt/pass_manager.cc` | 新——管理器运行循环 + 计时钩子 |
| `src/CMakeLists.txt` | 新库 `bcc_opt` → `target_link_libraries(bcc_opt PUBLIC bcc_ir)` |
| `tests/CMakeLists.txt` | 新 `bcc_opt_test` 目标（Phase 2/3 持续增长） |
| `include/bcc/opt/dominators.hh` + `src/opt/dominators.cc` | 新——CHK 支配树 + 支配边界 |
| `include/bcc/opt/{mem2reg,dce,simplify_cfg,inst_combine,early_cse,sccp}.hh` | 新——六个 pass（一 pass 一对文件） |
| `tests/unittest/opt/` | 新——`opt_test.hh` 夹具 + 每 pass 测试 |

- **测试**：每 pass IR 夹具（精确匹配）；语料上 `-O0` vs `-O1` 差分执行；
  `-stats`-lite 度量（见 [../opt/infra/observability.md](../opt/infra/observability.md)）。
- **规模**：约 3.5k 行。**标准**：语料上 `-O1` 后零非聚合入口块 alloca；标量内核
  指令数较 `-O0` 降 ≥60%；差分执行 100% 绿；每个 pass 之间 verifier 绿。

Phase 级逐步展开与出口门禁见
[ir-optimizer-milestones.md](ir-optimizer-milestones.md) §2–§3。

## 里程碑 M2 — 前端 ABI 补全（后端的前置使能，Frontend ABI completion）

不是 LLVM 机制里程碑，但 glibc 头文件不能解析、varargs 不存在时原生后端无法落地：

- 预定义目标宏（`__x86_64__`、`__linux__`、`__LP64__`、`__STDC_VERSION__` 等）
  在 `Preprocessor` 中实现（Clang 的对应物是 `InitializePredefinedMacros`，
  `clang/lib/Frontend/InitPreprocessor.cpp:855`）——这是 `#include <stdio.h>`
  的已知阻塞项（内置头落地时已记录）。
- `va_start`/`va_arg`/`va_end`/`va_copy` 作为 IR intrinsic（`llvm.va_start` 形状），
  由 bcc codegen 发射，初期*由 `llc` 降低*（合法 LLVM 文本路径），M4/M5 原生化。

工作项与位置：

| 路径 | 变更 |
|---|---|
| `include/bcc/pp/preprocessor.hh` + `src/pp/` | 预处理开始时注入预定义宏集（对标 `InitializePredefinedMacros`） |
| `include/bcc/ir/instruction.hh` | 增 `va_*` intrinsic 表示（opcode 或 call 形态，二选一在设计期定死） |
| `src/codegen/` | `<stdarg.h>` 内置头的 `__builtin_va_*` 降为 IR intrinsic |

- **标准**：hosted hello-world（`#include <stdio.h>`、`printf` varargs）经文本路径
  端到端跑通；语料增加 hosted-C 子集。

## 里程碑 M3 — 机器 IR 层 + 原生指令选择（Machine IR layer + native instruction selection）

**Adopting**: GlobalISel 的分段纪律（机械的通用 lowering → 合法化 → 地址形态 →
选择，每段可打印/可测试，见
[../instruction-selection/globalisel-and-fastisel.md](../instruction-selection/globalisel-and-fastisel.md)
与 [../instruction-selection/bcc-staged-selector.md](../instruction-selection/bcc-staged-selector.md)）
+ LLVM 的 `MachineFunction` 数据模型（见
[../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)）；
CGP 的地址整形（规划文档：`opt/pre-isel/codegen-prepare.md`，未撰写）；x86 `.td`
模式清单以 C++ 表承载（见
[../instruction-selection/tablegen-target-description.md](../instruction-selection/tablegen-target-description.md)；
SelectionDAG 路线的结论见
[../instruction-selection/selectiondag-route.md](../instruction-selection/selectiondag-route.md)）。

- `bcc/mi/` 类型（MachineFunction/MBB/MI/MIOperand/MCIDesc；**规划路径**
  `include/bcc/mi/`，尚未创建）、MIR 打印器、MachineVerifier-lite、指令表
  （约 100 个 x86-64 操作，带 latency/port 列）、`Encoder::EncodeMI` 桥接到
  `as/`。数据模型与 pass 序列分别见
  [../machine-ir/machine-ir-data-model.md](../machine-ir/machine-ir-data-model.md)
  与 [../machine-ir/machine-pass-pipeline.md](../machine-ir/machine-pass-pipeline.md)。
- SysV 调用约定分类器 + call 伪指令 lowering（含 varargs 寄存器保存区序言）——
  约定细节见 [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)。
- 分段：GenericLower → Legalize（i1/i8/i16 提升规则）→ AddressForm（MemOperand
  形态）→ Select（模式表）。
- 首个寄存器策略刻意平凡（除少数 scratch 寄存器外全部走栈槽），使 M3 的验收是
  *孤立的选择正确性*。

工作项与位置（全部为规划路径，目录尚未创建）：

| 路径 | 变更 |
|---|---|
| `include/bcc/mi/machine_function.hh` 等 | 新——`MachineFunction`/`MBB`/`MachineInstr`/`MIOperand`/`MCIDesc` 类型 |
| `include/bcc/mi/mir_printer.hh` + `src/mi/mir_printer.cc` | 新——MIR 文本形式（纯测试用途） |
| `include/bcc/mi/machine_verifier.hh` | 新——MachineVerifier-lite |
| `include/bcc/mi/instr_table.*` | 新——约 100 个 x86-64 操作（含 latency/port 列） |
| `src/as/encoder.cc` | 增 `EncodeMI`——消费 `MachineInstr` 而非解析器操作数 |
| `src/mi/isel/*.cc` | 新——GenericLower/Legalize/AddressForm/Select 四段 |
- **规模**：约 5k 行。**标准**：标量 int/FP 语料函数经 `-mbackend=native` 编到
  `.o`（`as/` 不变）并正确执行；每段 MIR golden 测试；每模式 C 覆盖测试；任何被
  选择的构造不再依赖 `llc`。发射侧复用 `as/` 的对象写出层（见
  [../mc-layer/object-file-emission.md](../mc-layer/object-file-emission.md)）。

## 里程碑 M4 — 原生 RA-1（局部）+ PEI-lite：首批全原生的 TU（first fully-native TUs）

**Adopting**: `RAFast` 的设计（块局部、边界 spill/reload；24.x 中该类名为
`RegAllocFast`，`llvm/lib/CodeGen/RegAllocFast.cpp:443`）+ PEI 的帧所有权分离
（24.x 中 PEI = `PEILegacy` + `PEIImpl`，
`llvm/lib/CodeGen/PrologEpilogInserter.cpp:126/:79`）。设计映射见
[../register-allocation/bcc-regalloc-design.md](../register-allocation/bcc-regalloc-design.md)
与 [../frame-lowering/prologue-epilogue-and-stack-frame.md](../frame-lowering/prologue-epilogue-and-stack-frame.md)。

- PHI 消除 + parallel-copy 降低 + TwoAddress 修复（绑定操作数）。liveness/合并的
  基础概念见
  [../register-allocation/liveness-and-coalescing.md](../register-allocation/liveness-and-coalescing.md)。
- RA-1 局部分配器（caller-saved 空闲表、块内 LRU spill、ABI 预着色参数）。
- PEI-lite（`rbp` 帧、used-CSR push/pop、FI 替换）、伪指令展开、经 `as/` 的
  `EmitObject`。
- 验收语料消费 M2 的成果：hosted 测试（`#include <stdio.h>`、printf varargs）在
  原生路径与 `llc` 路径行为逐字节一致，varargs 寄存器保存区序言是第一批被原生
  处理的 ABI 构造（分类规则见
  [../frame-lowering/calling-conventions-sysv.md](../frame-lowering/calling-conventions-sysv.md)）。
- **规模**：约 2.5k 行。**标准**：整个语料（含 M2 的 hosted 测试）经
  `-mbackend=native` 端到端运行，与 `llc` 路径零行为差异；目标文件 ≤3× `llc -O0`；
  输出确定。

## 里程碑 M5 — 全局 RA（线性扫描 → greedy-lite）+ 合并（Global RA + coalescing）

**Adopting**: `LiveIntervals` 作为 liveness 货币；`RAGreedy` 的
assign/evict/spill 循环减 splitting（24.x 中机器 pass 包装为 `RAGreedyLegacy`，
`llvm/lib/CodeGen/RegAllocGreedy.cpp:154`）；`CalcSpillWeights` 优先级。各分配器
的 LLVM 侧综述见
[../register-allocation/llvm-regalloc-allocators.md](../register-allocation/llvm-regalloc-allocators.md)。

- SlotIndexes-lite、LiveIntervals、union-find coalescing-lite（合并的正确性边界见
  [../register-allocation/liveness-and-coalescing.md](../register-allocation/liveness-and-coalescing.md)；
  LLVM worker 为 `RegisterCoalescer`，`llvm/lib/CodeGen/RegisterCoalescer.cpp:83`）。
- RA-2 线性扫描；然后 RA-3 greedy-lite（带深度护栏的逐出、常量重物化、跨 call 的
  callee-saved 偏好）——分配/逐出/spill 循环对 `RAGreedy` 的取舍逐条对照见
  [../register-allocation/llvm-regalloc-allocators.md](../register-allocation/llvm-regalloc-allocators.md)
  与 [../register-allocation/bcc-regalloc-design.md](../register-allocation/bcc-regalloc-design.md)。
- spill 权重优先级对齐 `CalcSpillWeights`（`llvm/lib/CodeGen/CalcSpillWeights.cpp`）
  的启发式形态（密度 = use 深度归一），减去 split 体系。
- **标准**：标量语料上 spill < 5% vregs；内核动态指令数在 `llc -O0` 的 1.5× 内；
  RA-3 的 spill ≤ RA-2；压力函数（100+ 活跃值）正确且可复现。

## 里程碑 M6 — 机器窥孔 + 可选调度；质量 pass（Machine peephole + optional scheduling）

**Adopting**: `PeepholeOptimizer`/`BranchFolding` 形状的清理（24.x 文件名：
`llvm/lib/CodeGen/PeepholeOptimizer.cpp`、`llvm/lib/CodeGen/BranchFolding.cpp`）；
仅当度量证得收益时才做 post-RA 列表调度器（框架综述见
[../instruction-scheduling/llvm-scheduling-framework.md](../instruction-scheduling/llvm-scheduling-framework.md)，
bcc 侧设计见
[../instruction-scheduling/bcc-post-ra-scheduler.md](../instruction-scheduling/bcc-post-ra-scheduler.md)）。
post-RA pass 全景见
[../machine-optimization/post-ra-machine-passes.md](../machine-optimization/post-ra-machine-passes.md)。

- 机器 copy-prop、向 alloca 的死 store 消除、`cmp+jcc` 相邻窥孔、返回块尾合并。
  逐模式清单见
  [../machine-optimization/bcc-machine-peephole.md](../machine-optimization/bcc-machine-peephole.md)。
- 调度决策的度量方法：编译 10 个内核，比较开启/关闭 Sched-M 的 modeled cycles
  （调度模型列已在 M3 的指令表中落地）与实测动态指令数——两条证据都入文档，任一
  项为负即维持默认关闭。LLVM 的启发式对照物是 `MachineScheduler` 的
  `MachineTraceMetrics` 驱动（`llvm/lib/CodeGen/MachineScheduler.cpp`、
  `llvm/lib/CodeGen/MachineTraceMetrics.cpp`）。
- 可选 Sched-M（默认关闭；仅在实测 modeled-cycles 有收益时随船——**负结果条款**：
  该阶段的结论无论正负都以数据文档化，见
  [../instruction-scheduling/bcc-post-ra-scheduler.md](../instruction-scheduling/bcc-post-ra-scheduler.md)；
  LLVM 侧参考 `llvm/lib/CodeGen/MachineScheduler.cpp` 与 `PostRAScheduler`）。
- **标准**：原生路径目标文件 ≤2× `llc -O0`（M4 时为 3×）；合并后 copy 数 < 指令数的
  10%；调度器决策无论正负都以数字文档化。

## 里程碑 M7（延伸，stretch）— 后端解锁的 IR 级升级（IR-level upgrades）

- 聚合 ABI 正确性贯穿原生路径（SysV struct 分类已在 M3；此处：在两条路径上退役
  聚合传参的偏差）。
- `long double` 诚实化：要么在两条路径上继续文档化 double 偏差，要么采纳 x87——
  这是拥有两个后端后被迫做出的项目决策（现状：文档化）。
- MemorySSA-lite → GVN-lite 升级；Reassociate；若届时已有 `LoopInfo` 则加循环
  pass（LICM）。LLVM 指针与触发条件见
  [ir-optimizer-milestones.md](ir-optimizer-milestones.md) §5 延后清单。
- `input/sqlite/sqlite3.c` 作为编译+运行目标（在 M2 的 varargs + 预定义宏完全落地
  之前被阻塞）。

---

## 依赖图（Dependency graph）

```
M0 ──► M1 ──────────────┐
 │                       ▼
 └──► M3 ──► M4 ──► M5 ──► M6 ──► M7
M2（前端 ABI）─── 供 M3/M4 的验收语料；与 M0/M1 相互独立
```

- M0 → M3 是软边（MI 层受益于 use 链表/verifier 的习惯，但不硬性要求）。
- M2 可与 M0/M1 并行——是好的第二工作流。
- 各里程碑对应的体系文档：M0/M1 = `../opt/infra/`；
  M2 = 前端（`lex/`、`pp/`，见总索引）；M3 = `../machine-ir/` +
  `../instruction-selection/`；M4/M5 = `../register-allocation/` +
  `../frame-lowering/`；M6 = `../machine-optimization/` +
  `../instruction-scheduling/`；发射全程复用 `../mc-layer/`。

---

## 跨里程碑测试策略（Testing strategy, cross-cutting）

1. **永不失去预言机。** 既有预言机栈保持：gtest 单测、clang-diff PP/词法回归
   （`tests/regression/`）、"用 clang 执行 emitted `.ll`" 差分。每个里程碑在改变
   行为*之前*先加上自己的预言机：

   | 里程碑 | 新增预言机 |
   |---|---|
   | M0/M1 | IR 夹具 + `-O0` vs `-O1` 执行差分（harness 设计见 [../opt/infra/testing-and-verification.md](../opt/infra/testing-and-verification.md)） |
   | M3+ | MIR golden 文件；逐段 `-run-pass` 式单段模式；对 `llc` 的目标 diff（行为为门、字节 diff 为度量） |
   | M4+ | ABI 互操作套件（bcc 的 `.o` 链接 gcc/glibc 代码） |
2. **FileCheck-lite**：小型夹具匹配助手（子串 + `{{regex}}` 行，针对打印的
   IR/MIR），让测试像 `llvm/test/*` 一样声明式而不引入 LLVM 工具链。
3. **确定性策略**：每个新打印器与 pass 必须逐次运行输出一致（有序容器、稳定编号）。
   Golden 文件免费强制这一点。
4. **度量 harness**（`-stats`-lite）：每语料文件的指令/alloca/spill/copy 计数 +
   目标文件大小，以 CSV 输出供里程碑验收报告（设计见
   [../opt/infra/observability.md](../opt/infra/observability.md)）。

## 可度量的验收标准（终态，M6 后；Measurable success criteria）

| 度量 | 目标（对 `llc -O0`） | 度量方式 |
|---|---|---|
| 语料正确性 | 100% 相同的程序行为 | 差分 harness |
| 标量内核动态指令数 | ≤ 1.5× | 执行计数 |
| 目标文件大小 | ≤ 2× | `.text` 字节 |
| Spill（RA-3） | < 5% vregs | `-stats` |
| `-O1` IR 指令数对 `-O0` | ≥ 60% 缩减 | `-stats` |
| 宿主工具链依赖 | 编译+汇编+链接 bcc 代码为零（仅链接用宿主 `cc`） | 管线审计 |

## 风险登记（Risk register）

| 风险 | 可能性 | 缓解 |
|---|---|---|
| Use-list 重构破坏 codegen 输出 | 中 | M0 的 `-O0` 字节一致门禁（只允许合法折叠常量变化）；**该风险已部分验证消除**——0.1 落地（`5962468`）时 `-O0` 输出字节不变 |
| mem2reg phi bug（微妙 miscompile 的经典来源） | 中 | Verifier phi 检查 + 支配性夹具 + 每个语料函数的执行差分 |
| 原生路径的 ABI 错误（varargs/struct 规则） | 影响：高，可能性：中 | M2 先让 varargs 文本路径经 `llc` 落地；M3/M4 的 ABI 套件链接 gcc 编译的 harness |
| 向 LLVM 规模的通用性蔓延 | 高（项目级） | 规则：在*第二个*具体消费者出现时才采纳机制；各领域文档的"不采纳"清单是规范性的 |
| 调度阶段无可度量收益 | 中 | 显式负结果条款：带数据随船（默认关闭） |
| sqlite 语料解锁过晚 | 中 | 仅 M7 延伸；标量语料设计为可独立成立 |
| 重构中途回归套件损坏 | 低 | 每个里程碑落地时语料全绿；不留长寿命的红色分支 |

## 每个里程碑内的落地顺序（Suggested landing order）

每个里程碑 = 自己的 PR 系列，以仓库既有形状的提交收尾（小、自包含、可行处测试先行）：
(1) 类型/打印器 + 单测，(2) 变换挂在默认关闭的驱动旗标之后，(3) 旗标翻转 + 语料
全绿——与预处理器和 codegen 阶段的历史落地方式一致。

现成的范本就是 M0/Step 0.1（commit `5962468`）：单提交内完成类型（`use.hh`）、
接线（`value/instruction/module`）、测试（`use_list_test.cc` 7 例）与新测试目标
（`bcc_ir_test`），落地时全套件 643 例绿、`-O0` 输出字节不变——后续里程碑按同一
形状提交。

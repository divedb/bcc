# 中端优化器里程碑路线图（IR Optimizer Milestones）

本文档是 bcc **中端优化器的里程碑路线图**：Phase 0（IR 变更基础）→ Phase 1（pass
基础设施与分析）→ Phase 2（首批 pass）→ Phase 3（管线/驱动/度量），对应总路线图的
里程碑 M0–M1（见 [implementation-roadmap.md](implementation-roadmap.md)），并附
后续优化器的延后清单与风险表。

**分工与裁决**：本文只保留"目标 / 涉及文件 / 验收"级别的摘要；逐策略的算法、数据
结构、伪代码、LLVM 机制细节与测试清单以 `../opt/` 体系为准
（[../opt/infra/optimizer-architecture.md](../opt/infra/optimizer-architecture.md)
是那套文档的前置阅读）。**两处冲突时以 `opt/` 为准**（与总索引
[../README.md](../README.md) §7 的裁决一致）。

**基线声明**：LLVM 引用自 `/home/gc/llvm-project`（24.0.0git，本地构建
`build/bin/clang-24`；引用逐条核实）。bcc 引用自 `main` 分支——
**Phase 0 / Step 0.1 use 链表 + RAUW 已完成（`5962468`，7 例测试全绿）；
Step 0.2 容器手术 + CFG 工具已完成（`97b8e60`，19 例测试：cfg_test +
ir_mutation_test）**。
旧素材中的测试计数 636 已更新为当前基线 643。

> | 项 | 内容 |
> |---|---|
> | 文档类型 | 总览（里程碑路线图；非策略文档，不适用 9 节模板） |
> | LLVM 参照 | `llvm/include/llvm/IR/{Use.h,Value.h,User.h,PassManager.h,Analysis.h}`、`llvm/lib/IR/Verifier.cpp`、`llvm/lib/Analysis/ConstantFolding.cpp`、`llvm/lib/Transforms/Utils/{PromoteMemoryToRegister.cpp,Local.cpp,BasicBlockUtils.cpp}`、`llvm/lib/Transforms/Scalar/{DCE.cpp,SimplifyCFGPass.cpp,EarlyCSE.cpp,SCCP.cpp}`、`llvm/lib/Passes/{PassBuilder.cpp,StandardInstrumentations.cpp}` |
> | 依赖 | [compiler-architecture.md](compiler-architecture.md)（分层前提）；`../opt/infra/ir-mutation-foundation.md`（Phase 0 细则） |
> | 被依赖 | [implementation-roadmap.md](implementation-roadmap.md)（本文 = 其 M0–M1 的逐步展开）；`../opt/` 全部策略文档（本文只指路） |
> | 优先级 | P0（Phase 0 已部分完成：Step 0.1 落地于 `5962468`、Step 0.2 落地于 `97b8e60`） |
> | 实现状态 | Step 0.1 / 0.2 **已完成**；其余（0.3–0.4、Phase 1–3）未实现（设计稿） |

---

## 0. 每一步共用的约定（Conventions used by every step）

### 0.1 构建、运行、检查（仓库现状已核实）

当前可直接使用的命令（旗标以 `tools/bcc_cc1.cc:34-48` 的解析为准——现状只支持
`-ast-dump`、`-emit-ir`、`-fsyntax-only`、`-I<dir>`）：

```sh
# 配置 + 构建本路线图涉及的组件
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j "$(nproc)" --target bcc-cc1 bcc_ir_test

# 运行 IR 层测试目标（use 链表已接入；verifier/cfg/folder 落地后该目标增长）
./build/tests/bcc_ir_test

# 全部既有套件（回归骨干，任何改动后必须保持绿；gtest 643 例）
ctest --test-dir build --output-on-failure

# 检查一个程序当前的编译输出
./build/bin/bcc-cc1 -emit-ir /tmp/t.c
```

规划中的命令与旗标（Phase 1 创建 `bcc_opt_test`，Phase 3 落地 `-O0/-O1`、
`-verify-each`、`-stats` 后有效；文本管线与旗标设计见
[../opt/infra/pipeline-builder-and-cli.md](../opt/infra/pipeline-builder-and-cli.md)）：

```sh
./build/bin/bcc-cc1 -emit-ir -O0 /tmp/t.c
./build/bin/bcc-cc1 -emit-ir -O1 /tmp/t.c
./build/bin/bcc-cc1 -emit-ir -O1 -verify-each -stats /tmp/t.c

# 差分执行（预言机；方法论见 ../opt/infra/testing-and-verification.md）
./build/bin/bcc-cc1 -emit-ir -O0 t.c > /tmp/o0.ll && clang /tmp/o0.ll -o /tmp/o0
./build/bin/bcc-cc1 -emit-ir -O1 t.c > /tmp/o1.ll && clang /tmp/o1.ll -o /tmp/o1
/tmp/o0 > /tmp/o0.out; echo "exit=$?" >> /tmp/o0.out
/tmp/o1 > /tmp/o1.out; echo "exit=$?" >> /tmp/o1.out
diff /tmp/o0.out /tmp/o1.out && echo PASS
```

`clang` 能编译 emitted `.ll`，是因为 bcc 的 IR 打印为合法 LLVM
（`src/ir/ir_printer.cc`）——这是常设正确性预言机，以下每个阶段都保持它绿。

### 0.2 开发者必须知道的 IR 事实（全部在树内核实）

| 事实 | 位置 | 对本计划的影响 |
|---|---|---|
| **use 链表已实现**：`UseEmpty`/`UseBegin`/`ReplaceAllUsesWith` 公开 API，侵入式 `use_list_`（`mutable`），`Use` 节点单一变更路径 `Set` | `include/bcc/ir/value.hh:64-90`、`include/bcc/ir/use.hh`（`5962468` 新增；实现 `src/ir/value.cc:26`） | 一切 pass 的地基已就位；RAUW 是所有变换的原语 |
| `Instruction` 操作数是 `std::vector<Use>`（`Use` 序 == 操作数序）；`AddOperand`/`SetOperand` 经 `Use::Set` 维护双向边 | `include/bcc/ir/instruction.hh:118-126`、`src/ir/instruction.cc` | phi 保持交织布局；RAUW 后旧值自动变为 `UseEmpty` |
| `BasicBlock` 经 `std::vector<std::unique_ptr<Instruction>>` 持有指令；只有 `Append` / `Insert(index)`——**无 erase、无 replace、无 phi 顶部插入助手** | `include/bcc/ir/basic_block.hh:35-47` | Step 0.2 补容器手术 |
| `Function` 经 `std::vector<std::unique_ptr<BasicBlock>>` 持有块；只有 `AppendBlock` | `include/bcc/ir/function.hh:40-60`（`AppendBlock` :55） | Step 0.2 补块删除/重排 |
| `BasicBlock` 本身是 `Value`（分支目标）；phi 操作数交织 `[value, block, value, block, ...]` | `include/bcc/ir/instruction.hh:351-361`（`PhiNode::AddIncoming` :355） | RAUW 对值与分支目标一视同仁（RAUW 一个块即改 CFG 边）；phi 手术需成对感知 API |
| `IRContext` 唯一化类型与简单常量；相等即指针相等 | `include/bcc/ir/ir_context.hh:19-82`（`GetInt32` :67、`GetFP` :70、`GetNullPtr` :71） | 分析/pass 以指针为键（无深比较）；这三个就是折叠构造器 |
| `IRBuilder` header-only，`make_unique` + `block_->Append(...)`；alloca 插在入口块 `Insert(num_allocas_++)`；`CreatePhi` 追加在*当前*插入点 | `include/bcc/ir/ir_builder.hh:20-153`（alloca 插入 :44、`CreatePhi` :130、`num_allocas_` :152） | Step 0.4 的折叠钩子进各 `Create*`；向已有块插 phi 需要顶部插入助手（Step 0.2） |
| codegen 产出 clang-`-O0` 形状：每个局部/参数一个入口 alloca，`retval` alloca + ReturnBlock 漏斗 | `src/codegen/codegen_function.cc`（`retval` :21）、`codegen_stmt.cc` | mem2reg（Step 2.1）是杠杆最高的 pass |
| 固定 opcode 集约 41 个：mem（`alloca/load/store/gep`）、int/FP 算术、`icmp/fcmp`、11 个 cast（`kTrunc..kIntToPtr`）、`br/condbr/switch/ret/unreachable/phi`、`call` | `include/bcc/ir/instruction.hh:16-64`（cast 区间 :107） | folder/verifier/pass 精确枚举全集——无需未知 opcode 分支 |
| 整数宽度仅 i1/i8/i16/i32/i64；FP 仅 float/double；不透明 `ptr` | `include/bcc/ir/type.hh` | 折叠算术须按宽度掩码；无 i128 分支 |
| `CmpPredicate` 把 icmp（`kEQ..kUGE`）与 fcmp（`kOEQ..kOGE`）合在一个枚举 | `include/bcc/ir/instruction.hh:232-236` | folder 先按 opcode 分派，再按谓词 |
| `kCondBr` 操作数 `[cond, true_bb, false_bb]`；switch `[cond, default, (case value, case block)*]` | `include/bcc/ir/instruction.hh:279-315`（`BranchInst` :279、`SwitchInst` :304） | CFG 后继遍历（Step 0.2）是 3 分支 switch |
| `Module` 持有 `IRContext` + globals + functions（析构逐函数 `DropAllReferences()`）；声明无块 | `include/bcc/ir/module.hh:15-34`、`include/bcc/ir/function.hh:53` | pass 管线只遍历 `GetBlocks()` 非空的函数 |
| 可仿照的测试模式：`CodeGenTest::EmitIR(code)` → 打印 IR 字符串 + `Contains()` 匹配器 | `tests/unittest/frontend/codegen_test.cc:14-35` | 新 `OptTest` 夹具（Phase 2）以 `EmitIR` + pass 管线组合 |

---

## 1. Phase 0 — IR 变更基础（IR mutation foundations）

**目标**：让 IR *可变换*而不只是可构造：双向 def–use 边、容器手术、verifier、
折叠核心。**前置**：无（本阶段只动 `bcc_ir`）。**交付**：`Use`/RAUW、CFG 工具、
verifier、folder、builder 折叠。全程 643 个既有测试保持绿，`-O0` 输出除合法折叠
常量外字节一致。

### 1.1 Step 0.1 — use 链表：`Use`、RAUW、`DropAllReferences` 【已完成】

**优化目标**：给每个 `Value` 一条其使用者的双向链表，使 pass 能
(a) 找到一个值的全部使用者；(b) 处处原子替换定义（`replaceAllUsesWith`——每个变换
都由它构造）；(c) O(1) 判死（`use_empty`）；(d) 析构前摘除操作数
（`DropAllReferences`）。预期效果：解锁全部 pass；对代码质量无直接影响。

**LLVM 实现**：`llvm/include/llvm/IR/Use.h`（侵入 `User` 尾随操作数数组的链表
节点）、`Value.h` 的 `use_begin`/`uses()`/`materialized_use_empty`（`Value.h:353-370`）、
`Value::replaceAllUsesWith`（`Value.h:302`，实现于 `llvm/lib/IR/Value.cpp`）、
`User::dropAllReferences`（`User.h:324`）。操作数只能经 `Use::set` 变更——
单一维护路径使两个方向的链不可能失步。

**完成态（commit `5962468`，已验收）**：

- `include/bcc/ir/use.hh`（新，73 行）：`Use` 节点，公开
  `GetUser`/`GetOperandIndex`/`Get`/`Set`；`Set` 是唯一变更原语。
- `include/bcc/ir/value.hh:64-90`：`UseEmpty`/`UseBegin`/`ReplaceAllUsesWith`
  公开；`use_list_` 为 `mutable Use*`（操作数全为 `const Value*`，与 LLVM 同理由经
  const 值改链）。
- `src/ir/value.cc:26`：RAUW 以"不断取链头排水"实现（`Use::Set` 摘链同时换值），
  带类型兼容断言（两槽均为分支目标即 null-type 时放行）。
- `include/bcc/ir/instruction.hh:118-126`：`operands_` 换为 `std::vector<Use> uses_`；
  `src/ir/instruction.cc` 在 ctor/dtor 挂链/摘链。
- `include/bcc/ir/module.hh:28`：`Module` 析构逐函数 `DropAllReferences()`。
- 测试：`tests/unittest/ir/use_list_test.cc`（220 行，7 例）——RAUW 改写 load 的
  指针操作数、RAUW 一个 `BasicBlock` 重定向 `br`（CFG 重写的工作方式）、析构摘链
  等；目标 `bcc_ir_test`（`tests/CMakeLists.txt:70`），全套件 643 例绿，`-O0`
  输出字节不变。

**对应文档**：[../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)
（设计、不变量清单与边界情形全文）；
[compiler-architecture.md](compiler-architecture.md) §2.3（完成态快照）。

### 1.2 Step 0.2 — 容器手术 + CFG 工具（Container surgery + CFG utilities）【已完成】

**完成态（commit `97b8e60`，已验收）**：`basic_block.hh` 增
`EraseInstruction`/`ReplaceInstruction`/`InsertBefore`/`PrependPhi` 等
（+109 行）；`instruction.hh` 增 `PhiNode::RemoveIncoming`/
`GetIncomingIndexForBlock` 等（+47 行）；`function.hh` 增
`EraseBlock`/`InsertBlockAfter`（+45 行）；`module.hh` 名字表
（+34 行）；`cfg.hh`（新，148 行）：Successors/Predecessors/
ReversePostorder/IsReachable。测试 `cfg_test.cc`（304 行）+
`ir_mutation_test.cc`（438 行）= 19 例，`bcc_ir_test` 26 例全绿。

**优化目标**：pass 需要的变更 API：擦除/替换指令、块顶插 phi、擦除/重排块、重定向
边、查询 CFG（后继/前驱）。LLVM 对应物：`BasicBlock` 的 `getInstList()` 变更、
`BasicBlock::removePredecessor`（同时剪 phi 条目，`llvm/lib/IR/BasicBlock.cpp:457`）、
`llvm/IR/CFG.h`（`succ_begin/succ_end`、`pred_begin/pred_end`）。

**现状**：只有增长 API（`BasicBlock::Append`/`Insert`，`basic_block.hh:35-47`；
`Function::AppendBlock`）。前驱只能靠扫全部终结符计算；phi 可加（`AddIncoming`）
不可删；`IRBuilder::CreatePhi` 追加在当前插入点，向已有块插 phi 需顶部插入助手。

**涉及文件（规划）**：`basic_block.hh` 增 `EraseInstruction`/`ReplaceInstruction`/
`InsertBefore`/`PrependPhi`；`instruction.hh` 增 `PhiNode::RemoveIncoming`/
`GetIncomingIndexForBlock`；`function.hh` 增 `EraseBlock`/`InsertBlockAfter`；
新 `include/bcc/ir/cfg.hh`（Successors/Predecessors/ReversePostorder/IsReachable，
header-only）。前驱*计算*而非存储（LLVM 存表换 O(1)；bcc 的 pass 容忍 O(F) 查询
或一次性建表——记录为刻意简化，以及将来侵入式链表要接的钩子）。

**验收**：`tests/unittest/ir/`（并入既有 `bcc_ir_test` 目标）五种终结符的后继、
菱形前驱、循环 RPO、不可达块可达性；擦除终结符被拒绝（断言）；擦除块要求其
分支目标用途已清空。

**对应文档**：[../opt/infra/ir-mutation-foundation.md](../opt/infra/ir-mutation-foundation.md)
（API 清单与不变量全文）。

### 1.3 Step 0.3 — IR Verifier（IR Verifier）【已完成】

**完成态（Wave 0，2026-12-23）**：`include/bcc/ir/verifier.hh` +
`src/ir/verifier.cc`——V1–V10、V13、V11 的结构半（phi 分组/类型/
前驱匹配，LLVM 语义：每前驱 ≥1 入口、入口必须是前驱、同前驱重复
入口同值）、V12 的跨函数半、W1 警告（`warn_alloca_position`）、
V14 正向 use 链审计（`debug_check_use_lists`）全部落地；V11/V12 的
支配子检查随 Wave 1 的 `ir::DominatorTree` 接入（T15/T16 以
`DISABLED_` 占位）。消息为字符串（bcc_ir 不依赖 bcc_basic 的分层
决定）。测试 `verifier_test.cc` 22 例（20 负例 + 2 正例，含
codegen 语料集成——`codegen_test.cc` 的
`VerifierAcceptsCodegenOutput`）。

**优化目标**：结构检查器，运行于 (a) `bcc-cc1` 的 codegen 之后、(b) pass 之间的
`-verify-each`、(c) 每个优化器单测——让畸形 IR 在*产生地*暴露，而不是成为下游
神秘的 miscompile。LLVM：`llvm/lib/IR/Verifier.cpp`（phi 支配、终结符形态、类型
一致的直接模型）；LLVM 在 `opt`/`llc` 的断言构建中于每个管线阶段之间运行它——
本步安装的就是这个习惯。

**现状**：无。bug 只会以"`clang` 拒绝的非法文本"或"差分测试中的错误运行结果"
出现，远离成因。

**涉及文件（规划）**：新 `include/bcc/ir/verifier.hh`（`VerifyModule` 返回
`std::vector<std::string>`）+ `src/ir/verifier.cc`，接入 `bcc_ir`。设计决策
（对 LLVM 的刻意偏离）：verifier 返回字符串而非用 `DiagnosticsEngine`，
`bcc_ir` 不新增对 `bcc_basic` 的依赖（CMake 图当前保证的无依赖分层）。

**检查清单摘要**：终结符规则；操作数类型（binop/cmp/cast/load/gep/store/call）；
phi 规则（块顶连续前缀、每前驱一条入边、入值支配其入边块末端——支配检查在
Phase 1 拿到 DT 后升级）；switch case 常量唯一；模块级（全局名唯一、初始化器
常量、无重定义）；跨函数操作数泄漏；入口块存在 + 入口 alloca 约定（警告级）。

**验收**：约 20 个负例夹具逐条触发预期消息；整个 codegen 语料的 IR 全部通过
verifier（作为集成测试）；验证耗时对最大语料文件增量 <10%。

**对应文档**：[../opt/infra/ir-verifier.md](../opt/infra/ir-verifier.md)
（检查清单与 LLVM 对应关系全文）。

### 1.4 Step 0.4 — 常量折叠核心 + builder 折叠（Constant folder + builder folding）【已完成】

**完成态（Wave 0，2026-12-23）**：`include/bcc/ir/folder.hh` +
`src/ir/folder.cc`——`FoldBinOp/FoldICmp/FoldFCmp/FoldCast`；
IRBuilder 增加 `CreateFolded{BinOp,ICmp,FCmp,Cast}` 变体（返回
`const Value*`，常量操作数直接折叠、否则照常建指令；codegen 的
51 处调用点已全部切换；直接 IR 构造路径保持 `Create*` 不折叠——
测试/未来 pass 需要真指令）。语义按 constant-folding.md §3.3：
模 2^W 算术、UB（除零/INT_MIN÷-1/移位越界）→ undef、float 运算
按 float 精度、NaN 结果/载荷不折、and/or 的 undef 规则、指针仅
eq/ne。测试 `folder_test.cc` 18 例（穷举边界 + builder 变体）+
codegen 集成 3 例（`1+2` 无 add 指令等）；**全部既有断言零改动**
（结构性断言不含被折叠的指令文本）。

**优化目标**：一个共享例程：对常量计算纯运算的值——int/FP 算术、icmp/fcmp、cast。
两个消费者：`IRBuilder` 在构造时折叠（LLVM 的 `IRBuilder<ConstantFolder>` 行为，
`llvm/include/llvm/IR/IRBuilder.h`；折叠逻辑对应
`llvm/lib/Analysis/ConstantFolding.cpp` + `llvm/lib/IR/ConstantFold.cpp`），后续
pass 再破坏性折叠。预期效果：`-O0` 输出不再含 `%x = add i32 1, 2` 指令节点；
IR 代码尺寸略降；后续 pass 免费拿到常量。无语义变化——折叠是精确的。

**现状**：无任何折叠。`src/codegen/constant_emitter.cc` 在 AST 层折叠*静态初始化
器*——无关机制，不动。

**涉及文件（规划）**：新 `include/bcc/ir/folder.hh`（`FoldBinOp`/`FoldICmp`/
`FoldFCmp`/`FoldCast`，不可折叠返回 null）+ `src/ir/folder.cc`；`ir_builder.hh`
各 `Create*` 接入折叠。语义钉死：整数按宽度掩码运算；移位/除零**不折叠**
（行为对齐 `-O0`，bcc 无 poison）；FP 按 double 运算、float 结果经精确可表示性
不变量往返；`fdiv` 除 0 不折叠；永不折叠 `call`、内存操作与一切有副作用的运算。

**验收**：`folder_test.cc` 穷举单测（每 opcode × 边界：INT_MIN、宽度边缘、移位
宽度、NaN、±0.0）；codegen 套件期望在同一提交内机械更新（合法差异）；折叠后的
`-O0` 差分执行语料 100% 绿（本步真正的门禁）；指令数在常量密集程序上 −2..8%。

**对应文档**：[../opt/simplify/constant-folding.md](../opt/simplify/constant-folding.md)
（折叠语义表与边界情形全文）。

### 1.5 Phase 0 出口门禁（Exit gate）——**已全部达成（2026-12-23，Wave 0）**

- [x] use 链表：`bcc_ir_test` 7 例绿；全部既有套件绿（现基线 643）；
      `-O0` 输出字节不变——**已随 commit `5962468` 验收**。
- [x] 容器手术 + CFG 工具：`bcc_ir_test` 26 例绿（use 7 + cfg/mutation 19）；
      既有套件绿——**已随 commit `97b8e60` 验收**。
- [x] `-O0` IR 除常量折叠外一致；每个 diff 都有解释——**全部既有断言零改动**
      （既有测试断言均为结构事实，不含被折叠的常量指令文本）；折叠差异由
      3 个新 codegen 测试正向钉死（`1+2` 无 add、`-x` 常量无 sub、负号常量直达）。
- [x] Verifier：22 例（20 负例逐条命中预期消息 + 2 正例）；整个 codegen 语料
      通过 verifier（`VerifierAcceptsCodegenOutput`：?:/for/switch/goto 组合零消息）。
- [x] Folder：18 例穷举单测（每个 opcode × INT_MIN/宽度边缘/NaN/±0/undef）；
      语义预言机绿（ABI 差分 12/12——含折叠路径的执行验证；正式差分语料
      harness 属 Wave 3，当前以 740 例全量 + clang 可汇编为等效门禁）。

Wave 0 后基线：单测 740 全绿（19+89+358+17+66+191）；pp/lexer 回归与
sqlite（411）与 Wave 0 前完全一致。

测试目标接线：新文件并入既有 `bcc_ir_test` 目标（`tests/CMakeLists.txt:70`，
`5962468` 已创建；verifier 的语料集成测试放前端夹具可用的优化器目标里）。

---

## 2. Phase 1 — Pass 基础设施与分析（Pass infrastructure and analyses）

**目标**：LLVM New PM 的 100 行本质（函数粒度）+ 一切都需要的那一个分析
（支配树）。**前置**：Phase 0。**交付**：`bcc_opt` 库、`FunctionPassManager`、
`FunctionAnalysisManager`、`DominatorTreeAnalysis`（+支配边界）、免 MIR 的
`OptTest` 夹具。

### 2.1 Step 1.1 — `FunctionPass` / `FunctionPassManager` / 分析

**优化目标**：变换的统一之家：pass 实现 `Run(Function&, FunctionAnalysisManager&)
-> bool`（是否变更）；管理器跑序列、缓存分析、变更时显式保留地失效。LLVM：
`llvm/include/llvm/IR/PassManager.h`（`PassManager::run`、`AnalysisManager` 缓存 +
`invalidate(IRUnit, PreservedAnalyses)`）、`Analysis.h`（24.x 起
`PreservedAnalyses` 定义于此）、`PassInstrumentation`（`llvm/lib/IR/PassInstrumentation.cpp`）
做计时/打印。bcc 采纳形状而非模板元编程：仅函数粒度、`bool changed` 代替
`PreservedAnalyses` 集合、显式 `Invalidate<T>()`——同一纪律的诚实的 20 行版本，
日后可升级。

**涉及文件（规划）**：新 `include/bcc/opt/opt_pass.hh`、`src/opt/pass_manager.cc`、
新库 `bcc_opt`（`target_link_libraries(bcc_opt PUBLIC bcc_ir)`）、新测试目标
`bcc_opt_test`、夹具 `tests/unittest/opt/opt_test.hh`。管理器语义：pass 返回
true（变更）→ 未声明保留即失效 `DominatorTreeAnalysis`；返回 false → 什么都不
失效；整序列以 fixpoint 轮次迭代（上限 3，同 LLVM 的
InstCombine/SimplifyCFG 迭代组形状）。观察者钩子（`BeforePass/AfterPass`）支撑
Step 3.1 的 `-print-after-all` 等价物。

**验收**：假分析（数计算次数）+ 假 pass 验证缓存、变更即失效、保留、fixpoint
停止迭代。

**对应文档**：[../opt/infra/pass-manager.md](../opt/infra/pass-manager.md)
（LLVM 概念表、缓存/失效规则、bcc 最小设计全文）。

### 2.2 Step 1.2 — DominatorTree 分析（+ 支配边界）

**优化目标**：`DominatorTreeAnalysis` 提供：直接支配者、`Dominates(A, B)`、
支配树子节点、支配边界（`DF(B)`）——两个消费者：mem2reg（phi 放置）与 verifier
升级（phi 操作数支配）。LLVM：`llvm/lib/IR/Dominators.cpp` +
`llvm/include/llvm/Support/GenericDomTreeConstruction.h`（semi-NCA）；经典
`DominanceFrontier`（Cytron et al.）结构。bcc 实现 Cooper-Harvey-Kennedy
"A Simple, Fast Dominance Algorithm"（2001）两循环迭代 idom（RPO 上）——约 150
行，对任意图（含 `goto` 产生的不可归约 CFG）正确——加上同一论文的支配边界构造。

**涉及文件（规划）**：新 `include/bcc/opt/dominators.hh`（`DominatorTree` 分析
结果 + `DominatorTreeAnalysis` 工厂）、`src/opt/dominators.cc`、
`tests/unittest/opt/dominators_test.cc`。依赖 Step 0.2 的 RPO 与后继。

**验收**：直线/菱形/while 循环/嵌套循环/`goto` 不可归归边各形的 `Dominates`
真值表与 DF 集合对手算值；性质测试（入口支配一切、idom 唯一）；合成 10k 块链/环
构建 <50 ms；不可达块指派入口为 idom、空 DF（记录；更好：`SimplifyCFG` 在 DT
之前删掉它们——pass 序注记）。

**对应文档**：[../opt/infra/cfg-and-dominator-analysis.md](../opt/infra/cfg-and-dominator-analysis.md)
（算法与 LLVM 侧对照全文）。

### 2.3 Phase 1 出口门禁（Exit gate）

- [ ] `bcc_opt` 库构建；`bcc_opt_test` 运行（管理器 + 支配树套件）。
- [ ] Verifier 的 phi 检查升级为完全支配（可用时用 DT；否则字符串标注降级检查）。

---

## 3. Phase 2 — 各 pass（The passes）

全部 pass 落在 `bcc_opt`，一 pass 一文件的约定，经共享夹具测试。顺序按依赖与杠杆：
mem2reg 先行（变换 `-O0` 形状，其余 pass 以此为食），然后清理（DCE、SimplifyCFG），
然后代数（InstCombine、EarlyCSE），然后流（SCCP）。

**共享夹具（摘要）**：`OptTest : FrontendTest`——流程为 `Parse → EmitTranslationUnit →
逐函数跑管线 → 断言 VerifyModule 为空 → 打印 IR 返回`；`Contains`/`Count`
断言结构事实而非全文相等（slot 编号确定性之外留余地；打印器稳定性见
`src/ir/ir_printer.cc`）。

### 3.1 Step 2.1 — mem2reg（promote memory to register）

**目标**：删除一切*可提升*的 alloca（入口块、标量、只被直接 load/store 使用），
用存入的 SSA 值替换 load、在汇合点插 phi——一举删除 bcc 的整个 `%x.addr` codegen
模式（clang `-O0` vs `-O1` 的 IR 差距正是由这一个 pass 主导）。
**LLVM**：`llvm/lib/Transforms/Utils/PromoteMemoryToRegister.cpp`
（`isAllocaPromotable` :67：仅 load/store 使用者；phi 放置经典做法是迭代支配边界
——Cytron et al.——现代实现走增量 `SSAUpdater`；bcc 实现经典 DF 算法）；拆分的那
一半（聚合拆字段）是 `Scalar/SROA.cpp`，bcc 刻意延后（聚合保持驻留内存）。
**bcc 现状**：每个局部与参数都是入口 alloca + `store %arg`（`codegen_function.cc`
序言）、`retval` alloca、逐次访问 load/store（`codegen_expr.cc`）；除聚合类型与
VLA 路径外全部按构造可提升。
**涉及文件（规划）**：`include/bcc/opt/mem2reg.hh` + `src/opt/mem2reg.cc` +
`tests/unittest/opt/mem2reg_test.cc`。
**验收**：参数读穿（无 alloca/store/load，`add i32 %a, %b` 直达）；循环累加的
header phi 形态；分支汇合单 phi 双入边；未初始化读为 `undef` 入边；地址逃逸与
聚合的 alloca 保留；死 store alloca 清空；全语料 verifier 干净 + 差分执行绿；
度量目标：语料零非聚合入口 alloca、load 数 −60..80%、标量密集函数指令数
−35..50%。

**对应文档**：[../opt/ssa/promote-memory-to-register-mem2reg.md](../opt/ssa/promote-memory-to-register-mem2reg.md)
（重命名 DFS、phi 放置、全部测试夹具全文）。

### 3.2 Step 2.2 — 死指令消除（DCE）

**目标**：删除无副作用且不喂养任何东西的指令——清理 mem2reg（孤儿 cast）、SCCP、
InstCombine 的残余。**LLVM**：`llvm/lib/Transforms/Scalar/DCE.cpp`——从副作用根
反向 mark-and-sweep；控制依赖敏感变体 ADCE（`Scalar/ADCE.cpp`）延后。
**涉及文件（规划）**：`include/bcc/opt/dce.hh` + `src/opt/dce.cc` +
`dce_test.cc`。算法形态：根 = `store`/`call`/终结符；沿操作数标记活集；单趟清扫
（store 是根，非内存 DCE 一趟即 fixpoint）；`PreservesDominators() = true`。
**验收**：死算术链删除；mem2reg 后的死 cast；call 即便未用也保留。

**对应文档**：[../opt/deadcode/dead-code-elimination-dce.md](../opt/deadcode/dead-code-elimination-dce.md)
（活集判定与 LLVM 对照全文）；ADCE 的后续见
[../opt/deadcode/bit-tracking-dead-code-elimination-bdce.md](../opt/deadcode/bit-tracking-dead-code-elimination-bdce.md)。

### 3.3 Step 2.3 — SimplifyCFG（lite）

**目标**：CFG 规范化：折叠常量条件、合并可平凡合并的块、删除不可达块、重定向
冗余边——直接塌缩 `if(0)`/`if(1)`、mem2reg 后的单块 ReturnBlock 漏斗、宏展开的
死分支。**LLVM**：`llvm/lib/Transforms/Scalar/SimplifyCFGPass.cpp` 驱动
`llvm/lib/Transforms/Utils/Local.cpp` 的工具——`ConstantFoldTerminator`
（`Local.cpp:135`）、`MergeBlockIntoPredecessor`（24.x 位于
`llvm/lib/Transforms/Utils/BasicBlockUtils.cpp:255`）、`EliminateDuplicatePHINodes`
（`Local.cpp:1541`）、不可达块删除。
**变换清单（各为独立提交）**：折叠常量终结符（phi 入边经 `RemoveIncoming` 修剪）；
删除不可达块（phi/前驱一致性在此兑现）；单前驱并入单后继（先 RAUW 平凡 phi，再
RAUW 块——`BasicBlock` 是 `Value`）；平凡 phi 消除；ret 不强行合并（codegen 的
ReturnBlock 漏斗在 mem2reg 后经块合并自然塌缩）。CFG 变更 ⇒ 失效支配树。
**验收**：`if(0)` 体删除；`while(1)` 保留（无限循环不得被删！）；`return` 后不可达
块消失；同值菱形合并 phi；`goto` 死边修剪。
**规划文档（⏳ 未写，仅记名不加链接）**：`opt/cfg/simplify-cfg-pass-architecture.md`。

### 3.4 Step 2.4 — InstCombine（lite）

**目标**：规范化代数重写，破坏性应用（折叠 → RAUW → 擦除），共享 Step 0.4
folder。**LLVM**：`llvm/lib/Transforms/InstCombine/`（`InstCombine.cpp` 驱动 +
按 opcode 分文件）、模式 DSL `llvm/include/llvm/IR/PatternMatch.h`、单使用护栏
`m_OneUse`（避免复制共享子表达式）、共享化简核心
`llvm/lib/Analysis/InstructionSimplify.cpp`。bcc 实现*永不复制操作数*的恒等式
子集（因此暂不需要单使用跟踪——记录为升级钩子）。
**重写类别（细节以规划文档为准）**：双常量 → folder；恒等式（`x+0`、`x*1`、
`x/1`、`x&-1`、`x^0`、移位 0）；吸收（`x*0`→0 仅整数、`x&0`→0、`x|-1`→-1）；自反
（`x^x`→0、`x&x`/`x|x`→x）；cast 幂等（宽度匹配的 `zext(trunc(x))` 等）；icmp
常量换边 + 镜像谓词；`icmp X, X` 常量化；fcmp 仅恒真声音子集（`une x,x`→true；
`oeq x,x` 因 NaN 不可折叠）。bcc IR 无 `nsw/nuw`，全部重写对回绕语义可靠。
**验收**：逐表行夹具；fcmp 声音性行配 NaN 注释测试；语料差分行为不变。
**对应文档（已写部分）**：cast 类重写见
[../opt/simplify/instruction-combining-casts.md](../opt/simplify/instruction-combining-casts.md)。
**InstCombine 主篇（⏳ 未写，仅记名）**：见总索引 `opt/simplify/` 规划行。

### 3.5 Step 2.5 — EarlyCSE（+ 同 alloca store→load 转发）

**目标**：支配树游走下的简单值公共子表达式消除，外加把 store 转发进同一 alloca
的后续 load——抓住宏展开 C 的重复子表达式与 mem2reg 留下的（不可提升、如逃逸
alloca 的）store 后重载。**LLVM**：`llvm/lib/Transforms/Scalar/EarlyCSE.cpp`——
作用域哈希表（键 = `(opcode, operands..., type)`），按支配树层压栈/弹栈；默认配置
内存侧走 MemorySSA，bcc 对应 `EarlyCSEMemSSA=false` 的保守末次 store 跟踪模式。
**算法形态**：支配树前序 DFS；纯运算按全键 CSE；同 alloca 载入当前代已知值；
`store` 更新条目；对*非 alloca* 指针的任何 `store` 或任何 `call` 颠簸全局代数
（杀死全部转发——比 LLVM 的别名分析保守，可靠且简单；升级钩子是正经 AA，见
[../opt/infra/alias-analysis-and-memoryssa.md](../opt/infra/alias-analysis-and-memoryssa.md)）；
`PreservesDominators() = true`。
**验收**：重复子表达式合一；跨分支的支配 store 转发；同 alloca 干预 store 使
转发失效；任何 call 使转发失效；逃逸 alloca 的 store 后转发仍生效；`&a[i]` 两次
合一 gep。
**规划文档（⏳ 未写，仅记名不加链接）**：
`opt/redundancy/early-common-subexpression-elimination-earlycse.md`。

### 3.6 Step 2.6 — SCCP（lite）

**目标**：稀疏条件常量传播（LLVM 中跨过程，此处函数内）：算出哪些块可执行、哪些
值在该控制流下是常量，然后替换并砍死分支——杀伤预处理*之后*仍存活的
`if(__STDC_VERSION__ >= 199901L)` 与计算常量条件（预处理器并不总能删掉它们）。
**LLVM**：`llvm/lib/Transforms/Scalar/SCCP.cpp`（24.x 中跨函数形态亦并入此文件）
+ 求解器 `llvm/lib/Transforms/Utils/SCCPSolver.cpp`（头
`llvm/include/llvm/Transforms/Utils/SCCPSolver.h`；旧资料所称 `SCCPHelper.h` 在
24.x 不存在）：值格（unknown/constant/overdefined）、块可执行格、worklist 传播、
关键的 phi 单值规则（可执行入边全同常量 ⇒ 该常量）、死块改写为 `unreachable`。
**算法形态**：全部常量输入经 folder 求值；常量条件的 `condbr`/`switch` 只激活
被取后继；phi 只在*可执行*入边上合并；收尾 RAUW 常量、死块终结符 → `unreachable`、
常量条件分支 → 无条件 `br`（phi 修剪同 SimplifyCFG——其后立即跑 SimplifyCFG；
`PreservesDominators() = false`）。
**验收**：计算常量条件的 `if` 归约成单 `ret`；常量经 phi 传播；死分支移除后 phi
verifier 干净；循环 phi 保持变量；自引用 phi → overdefined；`undef` 操作数按
overdefined（保守）。
**规划文档（⏳ 未写，仅记名不加链接）**：
`opt/simplify/sparse-conditional-constant-propagation-sccp.md`。

### 3.7 Phase 2 出口门禁（Exit gate）

- [ ] 六个 pass 全部落地并有逐 pass 夹具；`bcc_opt_test` 绿。
- [ ] 管线 `[mem2reg, instcombine, simplifycfg, earlycse] ×2 → sccp →
      [instcombine, simplifycfg, earlycse] → dce`（Phase 3 组装）在语料上达到：
      零非聚合入口 alloca；标量内核集指令数较 `-O0` 降 ≥60%；回归语料中位数
      降 ≥30%。
- [ ] 差分执行（§0.1）在 `-O1` 下语料 100% 绿；每 pass 之间 verifier 干净
      （CI 模式跑 `-verify-each`）。

---

## 4. Phase 3 — 管线、驱动与度量（Pipeline, driver, and measurement）

### 4.1 Step 3.1 — 驱动集成：`-O0/-O1`、`-verify-each`、`-print-after`

**目标**：把 pass 亮出来：`bcc-cc1` 旗标解析沿用现有风格（`tools/bcc_cc1.cc:34-48`
的循环上扩展）——`-O0`（默认，现状行为）、`-O1`（上述管线）、调试旗标
`-verify-each`、`-print-after-all`（经管理器观察器）、`-stats`。在
`parser.ParseTranslationUnit()` 之后、`-emit-ir` 打印之前：若 `-O1` 则
`opt::RunDefaultPipeline(*module)`。LLVM 对应物：`opt` 经 `PassBuilder` 构造管线
（`llvm/lib/Passes/PassBuilderPipelines.cpp`；O1 形状：规范化 → 迭代 → 清理）与
`StandardInstrumentations.cpp`（`-print-after-all`、`-time-passes`）。
**涉及文件（规划）**：`tools/bcc_cc1.cc`、新 `include/bcc/opt/pipeline.hh` +
`src/opt/pipeline.cc`、`bcc-cc1` 链接 `bcc_opt`。
**验收**：端到端源码 → `Optimize(code, default pipeline)` 断言；`-O1` 对 5 个
语料文件与 `-O0` 的 diff 符合预期（人工检查清单入库）。

**对应文档**：[../opt/infra/pipeline-builder-and-cli.md](../opt/infra/pipeline-builder-and-cli.md)
（文本管线语法、旗标集与 `opt` 对照全文）。

### 4.2 Step 3.2 — `-stats` 度量

**目标**：度量 harness：`-stats` 打印逐函数计数器（LLVM 的 `-stats` 经
`llvm/include/llvm/ADT/Statistic.h`，由 `opt`/`llc` 展示）。
**涉及文件（规划）**：新 `include/bcc/opt/stats.hh` + `src/opt/stats.cc`：
`IRStats{functions, blocks, instructions, allocas, loads, stores, phis, calls}`、
`Collect(const ir::Module&)`、`EmitStatsTable(...)`；接进 `bcc-cc1 -stats`（管线
前后各采一次）并在 `pipeline_test.cc` 断言。定义的度量（每语料文件）：总指令、
load/store/alloca/phi 计数、派生 `instr_delta%`——§3.7 门禁与路线图 M1 标准都用
这些数字量测。

**对应文档**：[../opt/infra/observability.md](../opt/infra/observability.md)
（统计/计时/打印的观测面全文）。

### 4.3 Step 3.3 — 差分执行 harness

**目标**：把 §0.1 预言机变成一条命令、语料规模的回归工具。（LLVM 对应物：
`llvm-lit` + `test/Transforms` 执行测试 + clang-tests-clang-output 方法论；bcc 保持
shell 脚本 + 语料，因为这与仓库既有回归 runner 风格一致，如 `as/` 的
`llvm-mc` 金字节对拍。）
**涉及文件（规划）**：`tests/differential/opt_diff_test.sh`（逐 `corpus/*.c` 发射
`-O0`/`-O1` `.ll`、`clang` 双建、双跑、比对 stdout+exit、汇总报告、
`--update-expected` 模式）+ 种子语料 20 个程序（标量内核：循环、switch、函数指针、
`goto`、位域、union、浮点；输出确定性）。
**验收**：harness 对全部语料文件绿；作为文档化命令接线（不被 ctest 自动跑——
与仓库"依赖宿主工具链的测试保持手动"的立场一致）。

**对应文档**：[../opt/infra/testing-and-verification.md](../opt/infra/testing-and-verification.md)
（夹具、差分与执行 oracle 全文）。

### 4.4 Phase 3 出口门禁（= M1 完成，Exit gate）

- [ ] `-O1` 端到端；`-stats`、`-verify-each`、`-print-after-all` 可用。
- [ ] §3.7 度量目标达成并记录（一次运行入库为基线表）。
- [ ] `opt_diff_test.sh` 100% 绿；全部既有套件绿。

**程序级性能评估**（在 IR 计数之外回答"优化是否有益"）：每个语料 `.c` 在
`-O0`/`-O1` 编到 `.ll`、用 `clang -O0` 构建（固定后端），量测 (a) 生成 `.text`
字节与动态指令数（`objdump -d | wc -l`）、(b) 二进制墙钟运行时（5 次中位数；
语料确定性故可重复）。编译时间回归护栏：语料上 `bcc-cc1 -O1` 中位时间 ≤ 2×
`-O0`（pass 近线性；轮次上限 3）。内存：最大语料文件 `/usr/bin/time -v` max RSS
< 2×（use 链表是主要新分配）。

---

## 5. 刻意延后清单（附 LLVM 指针，Deliberate deferrals）

| 延后项 | LLVM 指针 | 重访触发条件 |
|---|---|---|
| SROA（alloca 拆分以支持 struct 字段访问） | `llvm/lib/Transforms/Scalar/SROA.cpp` | 聚合密集的语料代码 |
| GVN / NewGVN（全值编号 + MemorySSA） | `llvm/lib/Transforms/Scalar/GVN.cpp`、`Scalar/NewGVN.cpp` | EarlyCSE 命中率进入平台期 |
| Reassociate、LICM、循环 pass 整体 | `llvm/lib/Transforms/Scalar/Reassociate.cpp`、`Scalar/LICM.cpp`（需 `LoopInfo`） | 循环内核基准（`LoopInfo`/`ScalarEvolution` 展开见 `../opt/infra/loop-analysis.md`、`../opt/infra/scalar-evolution.md`） |
| ADCE（控制依赖 DCE）/ BDCE | `llvm/lib/Transforms/Scalar/ADCE.cpp` | SCCP 杀不掉的死分支模式（位跟踪变体见 `../opt/deadcode/bit-tracking-dead-code-elimination-bdce.md`） |
| Jump threading / 块布局 | `llvm/lib/Transforms/Scalar/JumpThreading.cpp`、`llvm/lib/CodeGen/MachineBlockPlacement.cpp`（24.x 原名 `BlockPlacement.cpp`） | 后端块布局（路线图 M6） |
| 单使用护栏 & 结合律 InstCombine | `llvm/lib/Transforms/InstCombine/`、`llvm/include/llvm/IR/PatternMatch.h` | 第一条需要复制操作数的 InstCombine 重写 |
| 过程间（IPSCCP、内联、DAE） | `llvm/lib/Transforms/Scalar/SCCP.cpp`（24.x 跨函数形态并入）、`llvm/lib/Transforms/IPO/Inliner.cpp`、`IPO/DeadArgumentElimination.cpp` | 多 TU 或 LTO 式目标（调用图/函数属性展开见 `../opt/infra/call-graph-and-function-attributes.md`） |

以上各项在新体系中的规划状态见总索引 [../README.md](../README.md) §3 各类表中的
⏳ 规划行。

## 6. 风险登记（优化器专属，Risk register）

| 风险 | 防护 |
|---|---|
| Use-list 失步破坏 | 单一变更路径（`Use::Set`，已落地）；debug 断言（`~Value` 空链）；CI 模式全 suite ASAN |
| mem2reg phi bug | Verifier phi 检查 + 支配性夹具 + 每个语料函数的差分 |
| FP 折叠与 clang 分歧（舍入） | Folder 经精确可表示性检查往返 float 常量；NaN/±0 情形单测钉死；差分含 FP 打印程序 |
| 不定点振荡（InstCombine ↔ SimplifyCFG） | 轮次上限 3；各 pass 单独单调（只删除/规范化） |
| `-O0` 漂移破坏 codegen 测试 | Phase 0 门禁：字节 diff 评审，期望在同一提交内机械更新 |
| 名字提示导致测试脆弱 | 打印器的 slot tracker 是确定性的（`src/ir/ir_printer.cc`）；夹具断言结构事实（`Contains`/`Count`），稳定性未证明处不用全文相等 |

---

## 7. 与新体系的关系（Relation to the new documentation tree）

| 文档 | 角色 |
|---|---|
| 本文 | 中端优化器的**里程碑路线图**（Phase 门禁与验收判据；逐步工程计划） |
| `../opt/` 体系 | 逐策略展开（算法/数据结构/LLVM 机制/测试清单）；**冲突时以 `opt/` 为准**（总索引 §7） |
| `../machine-ir/` 等 7 个 Phase 目录 | 后端消费方（路线图 M3+），消费本文交付的 use 链表/verifier/pass 基础设施 |

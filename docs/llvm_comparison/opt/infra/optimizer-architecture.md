# 优化器架构总览（Optimizer Architecture）

> 本文档是 `docs/llvm_comparison/opt/` 下所有优化设计文档的**前置阅读**：说明 bcc 优化器在编译器中的位置、
> 对标 LLVM 的哪些设施、当前仓库已具备/缺失的能力，以及所有优化文档共用的全局约定
> （Pass 契约、命名、命令行、测试、可观测性、正确性红线）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略） |
> | LLVM 参照 | `llvm/include/llvm/IR/PassManager.h`、`llvm/include/llvm/IR/Analysis.h`、`llvm/include/llvm/IR/PassInstrumentation.h`、`llvm/lib/IR/Pass.cpp`、`llvm/lib/Passes/PassBuilder.cpp`、`llvm/lib/Passes/PassBuilderPipelines.cpp` |
> | 依赖 | 无（本层是根） |
> | 被依赖 | `docs/llvm_comparison/opt/` 下其余全部文档 |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 定位与目标

### 1.1 现状

bcc 目前的编译流程（`tools/bcc_cc1.cc:72-97`）是：

```
Preprocessor → Parser → Sema → CodeGenModule::EmitTranslationUnit() → IRPrinter::Print()
```

`bcc-cc1 -emit-ir` 打印出的文本是**合法的 LLVM IR**（`include/bcc/ir/ir_printer.hh:11-14`），
但 IR 只是“写出来”的，没有任何变换能力：`ir.md` §1.4 明确记录了“IR 没有优化器，
值不跟踪使用者”。优化器就是插在 `EmitTranslationUnit()` 与 `IRPrinter::Print()` 之间的
一层：输入 `ir::Module`，输出语义等价、更高效的 `ir::Module`。

### 1.2 目标

1. 为 bcc IR 建立一套 **LLVM New Pass Manager 形态**的优化基础设施（Pass 管线、分析缓存
   与失效、文本管线、可观测性、测试夹具）。
2. 以该基础设施为底座，逐个落地 `docs/llvm_comparison/README.md` 索引中的每一种适用优化。
3. 保持现有的正确性“预言机”：优化后的 IR 仍是合法 LLVM IR，可用 `clang` 编译执行，
   与 `-O0` 结果做差分（`ir.md` §4）。

### 1.3 非目标（本期不做）

- 向量类型与向量化、PGO、Sanitizer、异常处理/GC/OpenMP/协程相关变换（见 `docs/llvm_comparison/README.md`
  “不适用”分类及其原因）。
- 后端（MachineFunction 层）优化，由 `docs/llvm_comparison/machine-ir/`、`docs/llvm_comparison/instruction-selection/` 等后端 Phase 目录覆盖。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 分层

| LLVM 库 | 内容 | bcc 对应（目标） |
|---|---|---|
| `LLVMCore`（`llvm/lib/IR/`）| IR 数据结构、`Use`/`Value`（`Use.h`、`Value.cpp`、`User.cpp`）、`Verifier`（`Verifier.cpp`）、`DominatorTree`（`Dominators.cpp`）、New PM 核心（`Pass.cpp`）、`SimplifyCFG`/`Local` 不在此 | `bcc_ir`（已存在）+ IR 变更基础（新增，见 `ir-mutation-foundation.md`、`ir-verifier.md`） |
| `LLVMAnalysis`（`llvm/lib/Analysis/`）| `DominatorTree` 以外的分析：`LoopInfo`、`ScalarEvolution`、`AliasAnalysis`、`MemorySSA`、`ValueTracking`、`LazyValueInfo`、`InstructionSimplify`、`ConstantFolding` | `bcc_opt` 的 `analysis/` 子目录 |
| `LLVMTransform*`（`llvm/lib/Transforms/` 下的 `Scalar`、`IPO`、`Utils`、`InstCombine`）| 各变换 pass 与共享工具（`Local.cpp`、`BasicBlockUtils.cpp`、`InlineFunction.cpp`…） | `bcc_opt` 的 `scalar/`、`ipo/`、`cfg/`、`loop/`、`utils/` |
| `LLVMPasses`（`llvm/lib/Passes/`）| `PassBuilder`、默认管线（`PassBuilderPipelines.cpp`）、`PassRegistry.def`、`StandardInstrumentations.cpp` | `bcc_opt` 顶层：`pass_builder.hh`、`pipeline.cc`、`instrumentation.cc` |

### 2.2 New Pass Manager 的核心概念

全部来自 `llvm/include/llvm/IR/PassManager.h`（23.x 起 `PreservedAnalyses`、
`AnalysisInfoMixin`、`AllAnalysesOn`、`CFGAnalyses` 定义在 `llvm/include/llvm/IR/Analysis.h`；
LLVM ≤ 21 时它们位于 `PassManager.h`——引用旧资料时注意）。

| 概念 | LLVM 类 | 职责 |
|---|---|---|
| IR 单元 | `Module`、`LazyCallGraph::SCC`、`Function`、`Loop` | pass 作用的对象层级 |
| Pass | 任意结构体：`static bool isRequired()` + `PreservedAnalyses run(IRUnit&, AnalysisManager&, ExtraArgs...)` | 无继承；CRTP `PassInfoMixin` 提供 `name<PassT>()` |
| 分析 | 任意结构体：`static AnalysisKey Key;` + `using Result = …;` + `Result run(IRUnit&, …)` | 经 `AnalysisInfoMixin<DerivedT>::ID()` 以 `AnalysisKey*` 作身份 |
| 分析缓存 | `AnalysisManager<IRUnit>`：`getResult<T>(IR)`、`invalidate(IR, PA)`、`getCachedResult<T>(IR)` | 按 `(AnalysisKey*, IRUnit*)` 缓存；失效规则见 `pass-manager.md` §2.2 |
| 保留集 | `PreservedAnalyses`：`all()`/`none()`/`preserve<T>()`/`abandon<T>()`/`preserved<T>()`/`intersect()` | pass 返回值，声明哪些分析仍然有效 |
| 层间适配 | `ModuleToFunctionPassAdaptor`、`FunctionToLoopPassAdaptor`、`InnerAnalysisManagerProxy` | 文本管线里的 `function(…)`、`loop(…)`；以及在函数 pass 中取模块分析 |
| 插桩 | `PassInstrumentationCallbacks`、`PassInstrumentation`、`PassInstrumentationAnalysis`（`llvm/include/llvm/IR/PassInstrumentation.h`） | pass/分析前后的回调：打印 IR、计时、统计 |
| 构建与注册 | `PassBuilder`（`llvm/lib/Passes/PassBuilder.cpp`）、`PassRegistry.def` | 文本管线 → pass 管线；`default<O2>` 等别名 |

### 2.3 默认管线的真实形态（LLVM 23.1.8 实测）

`opt -O2 -print-pipeline-passes` 输出的管线结构（已按层级折叠，省略参数；完整文本见
`docs/llvm_comparison/README.md` 附录 A）：

```
default<O0>: function(ee-instrument), always-inline, coro-cond(…), alloc-token, …, verify
default<O2>:
  [模块化简]  annotation2metadata forceattrs inferattrs
              function(lower-expect simplifycfg<早期选项> sroa<modify-cfg> early-cse<>)
              ipsccp called-value-propagation globalopt
              function(mem2reg instcombine simplifycfg) always-inline
              cgscc(devirt inline function-attrs function<函数化简管线>)
              deadargelim globalopt globaldce elim-avail-extern rpo-function-attrs
  [函数化简]  sroa early-cse<memssa> speculative-execution jump-threading correlated-propagation
              jump-table-to-switch simplifycfg instcombine tailcallelim simplifycfg reassociate
              constraint-elimination
              loop-mssa(loop-instsimplify loop-simplifycfg licm loop-rotate licm
                        simple-loop-unswitch<trivial> simplifycfg instcombine
                        loop(loop-idiom indvars loop-deletion loop-unroll-full))
              sroa mldst-motion gvn sccp bdce instcombine dfa-jump-threading jump-threading
              correlated-propagation adce memcpyopt dse loop-mssa(licm)
              simplifycfg<hoist/sink-common-insts> instcombine
  [模块优化]  float2int loop(loop-rotate loop-deletion loop-interchange) loop-distribute
              loop(loop-vectorize) infer-alignment loop-load-elim instcombine
              simplifycfg<switch 全选项> slp-vectorizer vector-combine instcombine loop-unroll<O2>
              sroa<preserve-cfg> infer-alignment instcombine loop-mssa(licm) loop-sink instsimplify
              div-rem-pairs mergeicmps expand-memcmp tailcallelim simplifycfg
              hotcoldsplit iroutliner globaldce constmerge mergefunc cg-profile
```

级别差异（实测，见 `docs/llvm_comparison/README.md` 附录 A）：

- **O1 与 O2 的区别**（按 pass 名精确比对）：O2 管线比 O1 多出且仅多出这 14 个 pass：
  `gvn`、`jump-threading`、`dfa-jump-threading`、`correlated-propagation`、
  `constraint-elimination`、`speculative-execution`、`jump-table-to-switch`、
  `aggressive-instcombine`、`dse`、`mldst-motion`、`move-auto-init`、`slp-vectorizer`、
  非平凡循环 unswitch（`extra-simple-loop-unswitch-passes`）、`openmp-opt-cgscc`。
  反过来 O1 有而 O2 没有的 pass：无。**O1 同样运行** `inline`、`function-attrs`、`reassociate`、
  `tailcallelim`、`memcpyopt`、`adce`、`sccp`——差别只在阈值（如内联代价）。
  另有两处参数差异：`loop-unroll<O1|O2|O3>`（阈值递增）；`simple-loop-unswitch` 在 O2 只做
  平凡情形（`no-nontrivial`），O3 做非平凡情形。
- **O3 比 O2 多**：仅 `argpromotion`、`callsite-splitting`、`chr` 三个 pass（外加
  `loop-unroll<O3>`、`simple-loop-unswitch<nontrivial>` 的参数差异）。
- **不在任何 `opt -Ox` 默认管线里的相关 pass**（实测计数为 0，属于 CodeGen 的 IR 管线
  `llvm/lib/CodeGen/TargetPassConfig.cpp` 的 `addIRPasses`/`addCodeGenPrepare`/`addISelPrepare`，
  或需显式开启）：`dce`、`unreachableblockelim`、`loop-reduce`（LSR）、`consthoist`、
  `loop-term-fold`、`codegenprepare`、`partially-inline-libcalls`、`slsr`、`nary-reassociate`、
  `sink`、`gvn-hoist`、`gvn-sink`、`flatten-cfg`、`irce`、`loop-bound-split`、
  `loop-unroll-and-jam`、`loop-versioning-licm`、`loop-predication`、`partial-inliner`、
  `internalize`、`mergefunc`、`hotcoldsplit`、`iroutliner`、`attributor`、`loop-flatten`。
- **`-Os`/`-Oz`**：LLVM 23 的 `opt` 已**移除** `-Os`/`-Oz` 选项（实测报错
  `The optimization level "Os" is no longer supported. Use O2 in conjunction with the optsize
  attribute instead.`）。clang 的 `-Os` 给函数加 `optsize` 属性、`-Oz` 加 `optsize minsize`，
  二者都跑 **O2 管线**，由各 pass 读取属性自行调整（实测 `optsize` 下 `loop-unroll` 不展开）。

---

## 3. 当前项目现状（已逐项核实）

### 3.1 模块与依赖（`src/CMakeLists.txt`、根 `CMakeLists.txt`）

```
bcc_support → bcc_basic → bcc_lex → bcc_pp → bcc_ast → bcc_sema → bcc_parse
bcc_ir（无依赖）→ bcc_codegen（bcc_ast + bcc_ir）
bcc-cc1 = bcc_parse + bcc_codegen + bcc_builtin_headers      (CMakeLists.txt:27-29)
```

- 不存在 `bcc_opt` 库、`include/bcc/opt/`、`src/opt/`、`tests/unittest/opt/`。
- `bcc-cc1` 的参数解析是 `tools/bcc_cc1.cc:38-51` 的字符串比较循环，没有选项注册表。

### 3.2 IR 层能力现状（设计前必须知道的全部事实）

| # | 事实 | 位置 | 对优化的影响 |
|---|---|---|---|
| F1 | `Value` 只有 kind、type、名字提示，**没有 use 链表** | `include/bcc/ir/value.hh:31-66` | 无法枚举使用者、无法 RAUW、无法 O(1) 判死——必须先补 |
| F2 | `Instruction::operands_` 是 `std::vector<const Value*>`，单向；`SetOperand` 为 protected 且不维护任何信息 | `include/bcc/ir/instruction.hh:109-114` | 所有改写操作的原语缺失 |
| F3 | `BasicBlock` 只有 `Append`/`Insert(index)`；没有删除、替换、前插 phi | `include/bcc/ir/basic_block.hh:25-40` | 无法删除指令 |
| F4 | `Function` 只有 `AppendBlock`；块列表是 `std::vector<std::unique_ptr<BasicBlock>>` | `include/bcc/ir/function.hh:40-49` | 无法删除/重排块 |
| F5 | `PhiNode` 只有 `AddIncoming`，不能删除入口 | `include/bcc/ir/instruction.hh:339-355` | 改 CFG 时无法维护 phi |
| F6 | `BasicBlock` 本身是 `Value`（type 为 null），作为 `br`/`switch`/`phi` 的操作数 | `include/bcc/ir/basic_block.hh:15-24` | RAUW 块地址即可重定向所有后继边 |
| F7 | `SwitchInst` 无 `RemoveCase`；`GetNumCases = NumOperands/2 - 1` | `include/bcc/ir/instruction.hh:292-306` | switch 化简需要新增删除 case 的 API |
| F8 | `IRBuilder::CreateBinOp` 等不做任何常量折叠；一元负号发 `sub i32 0, v` | `include/bcc/ir/ir_builder.hh:73-78`、`src/codegen/codegen_expr_scalar.cc` | `-O0` IR 含 `sub i32 0, 1`；折叠是第一个优化 |
| F9 | 所有 alloca 位于入口块顶部（`alloca_block_` + `num_allocas_++`） | `include/bcc/ir/ir_builder.hh:29-46` | mem2reg/SROA 的“入口块 alloca”前提天然成立 |
| F10 | codegen 为每个局部变量/参数生成 `%x`/`%x.addr` alloca，函数级共享 `%retval` + `return` 块 | `src/codegen/codegen_function.cc:17-37, 49-56` | mem2reg 是收益最大的单 pass |
| F11 | `return`/`break`/`continue`/`goto` 之后会新建一个匿名块继续发射死代码；`sw.body` 块永不可达 | `src/codegen/codegen_stmt.cc:165-167, 216, 222, 236, 241` | 优化器必须能处理不可达块（DomTree、Verifier、SimplifyCFG） |
| F12 | `EmitBranchOnBool` 对常量条件**没有**特例，`if (1)` 发出 `%tobool = icmp ne i32 1, 0` + `br i1` | `src/codegen/codegen_expr_scalar.cc` | 单跑 SimplifyCFG 折不掉 `if(1)`（LLVM 实测亦然），需先有 InstSimplify/InstCombine |
| F13 | 整数 `add/sub/mul/shift` 没有 `nsw/nuw/exact` 标志；GEP 恒打印 `inbounds` | `include/bcc/ir/instruction.hh:15-64`、`src/ir/ir_printer.cc:192` | 再结合、`(x+1)>x` 类化简在 IR 层不可证明，除非先加标志（见 `ir-extensions-roadmap.md`） |
| F14 | 没有 `select` 指令；`?:` 发射为 CFG + `phi` | `src/codegen/codegen_expr_scalar.cc` | SimplifyCFG 无法形成 select；InstCombine 的 select 规则无对象 |
| F15 | 没有 `freeze`/`poison`，只有 `undef`；没有向量类型、intrinsic、metadata | `include/bcc/ir/value.hh:152-160`、`type.hh` | 向量化、libcall 系列优化整体不适用 |
| F16 | `load`/`store` 没有 `volatile`/`atomic` 标志；AST 的 `HasVolatile()`/`HasAtomic()` codegen 从不读取 | `include/bcc/ast/type.hh:32,34,80`；`src/codegen/` 无引用 | **正确性风险**：在 IR 标记补齐前，任何访存消除/转发/CSE 对 `volatile` 都是错误优化 |
| F17 | IR `Function` 没有属性（`readnone`/`nounwind`/`optsize`/`minsize`/`alwaysinline`…）；AST 的 `IsInline()`/`IsNoreturn()` 未传入 IR | `include/bcc/ir/function.hh:15-68`、`include/bcc/ast/decl.hh:208-209` | IPO、GlobalOpt、DSE 精度、`-Os`/`-Oz` 均需先补属性 |
| F18 | 指令没有源码位置（无 DebugLoc） | `include/bcc/ir/instruction.hh:72-115` | remark 只能定位到函数名 + IR 值名 |
| F19 | 类型集合：`i1/i8/i16/i32/i64`、`float/double`、opaque `ptr`、数组、带填充字段的结构体、函数类型 | `include/bcc/ir/type.hh:12-21`、`ir_context.hh:32-40` | 无 i128、无向量；折叠按这些宽度打表即可 |
| F20 | `fcmp` 谓词只有 6 个有序谓词 + `une`；没有 `fneg`、`frem`，负号用 `fsub -0.0, v` | `include/bcc/ir/instruction.hh:57-62, 220-225`、`codegen_expr_scalar.cc` | FP 化简范围有限；无 fast-math，禁止 FP 再结合 |
| F21 | 结构体带显式填充字段；union 是 `[N x i8]`；允许整体聚合类型的 `load`/`store` | `src/codegen/record_layout_builder.cc`、`codegen_expr_agg.cc:8-13` | SROA 切分要处理填充字段；聚合拷贝不是 `memcpy` intrinsic |
| F22 | 名字只是打印提示（`%retval`、`%x.addr`），不是语义 | `include/bcc/ir/value.hh:28-30`、`ir_printer.hh:12-14` | **禁止**基于名字做变换判断，只能用结构匹配 |
| F23 | `Module::GetFunction(name)` 是线性扫描；声明只在被引用时打印（`IsUsed()`） | `include/bcc/ir/module.hh:47-52`、`function.hh:57-58` | 模块级 pass 自建名字表；`IsUsed` 只由 codegen 维护 |
| F24 | 没有文本 IR 解析器：IR 只能由 codegen 或 `IRBuilder` 产生 | 全仓库无 `ir_parser` | 测试输入以 C 源码为主（见 `testing-and-verification.md`） |

### 3.3 构建与测试现状

- 单元测试：gtest（`tests/CMakeLists.txt:4-10` FetchContent v1.14.0）；现有 5 个 gtest 可执行
  文件共 **636** 个单元测试（实测：basic 19 + lex 89 + pp 358 + as 17 + frontend 153，全部通过）。
- 回归测试：`tests/regression/{preprocessor,lexer}/runner.cc` 以 gtest 参数化方式把 bcc 输出与
  **宿主机 clang** 对比（依赖宿主工具链）。
- **已确认的缺陷**：`enable_testing()` 只出现在 `tests/CMakeLists.txt:12`，根目录没有
  `CTestTestfile.cmake`，因此 CI 执行的 `ctest --test-dir build`（`.github/workflows/ci.yml:19-20`）
  实测结果是 **0 个测试、退出码 0**；`ctest --test-dir build/tests` 才能看到 986 个测试。
  新增优化器测试要进入 CI，必须先把 `enable_testing()` 提升到根 `CMakeLists.txt`。

---

## 4. 目标架构（Implementation Design）

### 4.1 目录与库

```
include/bcc/ir/                       # bcc_ir（已存在）：新增 use.hh、verifier.hh、cfg.hh、
                                      #   ir_builder 常量折叠、指令/块的增删 API
include/bcc/opt/                      # bcc_opt（新增，仅依赖 bcc_ir）
  analysis.hh                         #   PreservedAnalyses、AnalysisID
  pass_manager.hh                     #   PassManager / AnalysisManager / 适配器
  instrumentation.hh                  #   PassInstrumentation、回调
  statistic.hh  remark.hh             #   统计与 remark
  pass_builder.hh  pipeline_text.hh   #   文本管线解析与 default<Ox> 构建
  opt_options.hh                      #   -Xopt 选项注册表
  analysis/                           #   dominators、loop_info、scalar_evolution、
                                      #   alias_analysis、memory_ssa、value_tracking、
                                      #   lazy_value_info、call_graph …
  utils/                              #   local（删指令/化简）、basic_block_utils、ssa_updater、
                                      #   loop_utils、inline_function、evaluator …
  scalar/ cfg/ loop/ ipo/             #   各 pass 头文件（与 LLVM 目录同义）
src/opt/                              # 与 include/bcc/opt/ 同构
tests/unittest/opt/                   # 单元测试 + OptTest 夹具
tests/regression/opt/                 # FileCheck-lite 风格的 IR 回归测试
```

分层约束：

- `bcc_ir` 不依赖任何其他 bcc 库（保持现状）。Verifier 返回字符串列表而非走
  `DiagnosticsEngine`，以免 `bcc_ir` 依赖 `bcc_basic`。
- `bcc_opt` 只依赖 `bcc_ir`。remark 通过 `RemarkSink` 接口外抛，由 `bcc-cc1` 适配为文本/YAML。
- 优化器**不读取 AST**：所有需要 C 语义的决定（有无符号、类型宽度、volatile）必须在
  codegen 阶段落到 IR 上（见 `ir-extensions-roadmap.md`）。

### 4.2 驱动流程

```
bcc-cc1 -emit-ir [-O<lvl>] [-passes=<text>] [观测选项] [优化选项] file.c
  │
  ├─ Parse → Sema → CodeGenModule::EmitTranslationUnit()      （现有，不变）
  ├─ [若 -O≠O0 或给出 -passes] 优化器驱动（新增 bin/opt_driver.hh）：
  │     1. ParseOptimizerOptions(argv)             → opt::PipelineOptions
  │     2. 注册回调：IR 打印 / 计时 / 统计 / remark  → opt::PassInstrumentationCallbacks
  │     3. opt::PassBuilder builder(options); builder.BuildPipeline(text) → ModulePassManager
  │     4. 注册分析：DominatorTreeAnalysis、LoopAnalysis、…   → ModuleAnalysisManager
  │     5. [-verify-each] 在回调里跑 ir::VerifyFunction
  │     6. mpm.Run(module, mam)
  │     7. 统计/计时/remark 输出
  └─ IRPrinter::Print(module)                            （现有，不变）
```

`-O0` 且未给 `-passes` 时完全不进入优化器：`-O0` 输出保持现状（除 IRBuilder 常量折叠
带来的确定性化简，见 `constant-folding.md`）。

---

## 5. 全局约定（所有优化文档共用）

### 5.1 命名

| 对象 | 约定 | 示例 |
|---|---|---|
| 命名空间 | `bcc::opt`；IR 层扩展留在 `bcc::ir` | `bcc::opt::PromoteMemoryToRegister` |
| 文件 | `include/bcc/opt/<area>/<pass>.hh`、`src/opt/<area>/<pass>.cc`，snake_case | `src/opt/utils/mem2reg.cc` |
| pass 类型 | `PascalCase`，沿用 LLVM 类名或其含义 | `SimplifyCFGPass`、`EarlyCSEPass` |
| pass 文本名 | **与 LLVM 23 的注册名一致**（`PassRegistry.def`） | `mem2reg`、`simplifycfg`、`loop-reduce` |
| 方法 | `PascalCase`；枚举值 `k` 前缀（仓库现有风格） | `Run`、`GetResult`、`kPhi` |
| 统计量 | `STATISTIC` 名用 LLVM 的 `Num…`/`Comp…` 名，便于对照 | `NumPromoted` |
| 诊断 ID | 不占用 `diag_kinds.def`；优化器 remark 走 `RemarkSink` | — |

### 5.2 Pass 契约（完整定义见 `pass-manager.md`）

1. pass 是一个结构体：`static constexpr std::string_view kName`、`static bool IsRequired()`、
   `PreservedAnalyses Run(IRUnit&, AnalysisManager&, ExtraArgs...)`。
2. **返回值即保留集**：改了 CFG 就不能返回 `All()`，也不能保留 `DominatorTreeAnalysis`、
   `LoopAnalysis`、`DominanceFrontierAnalysis`、`MemorySSAAnalysis`。没有改动的路径必须返回
   `PreservedAnalyses::All()`（未改不返回 `All()` 是“过度失效”，只损失性能；改了却返回 `All()`
   是**正确性 bug**，Verifier 与 `-verify-each` 抓不到，靠 code review 与差分测试）。
3. 取分析只通过 `AM.GetResult<T>(unit)`；不得在 pass 之间私下传递可变的分析指针。
4. 改 CFG 的 pass 使用 `DomTreeUpdater` 批量声明删除/插入的边，并在结束时
   `dtu.GetDomTree()` 是一致的（详见 `cfg-and-dominator-analysis.md`）。
5. 删除指令前必须 `UseEmpty()`（断言）；删除块前必须先重定向/删除全部前驱边并清理各
   后继块 phi 中来自该块的入口。
6. pass 不得依赖值名字做判断；测试断言用结构事实（`Contains(ir, "phi i32")`）而非全文比对。

### 5.3 正确性红线

| 红线 | 说明 | 解除条件 |
|---|---|---|
| R1 volatile | F16：IR 无法区分 volatile 访问。在 IR 增加 `volatile`/`atomic` 标志并由 codegen 置位之前，**DSE、MemCpyOpt、EarlyCSE/GVN 的访存冗余消除、mem2reg/SROA** 默认只能对“由入口块 alloca 证明非逃逸且来源不是 volatile 局部变量”的访问生效；更稳妥的做法是先把该基础设施列为这些 pass 的**硬前置**。 | `ir-extensions-roadmap.md` §3.2 完成 |
| R2 溢出语义 | F13：IR 没有 `nsw`。整数变换必须在模 2^n 环上保持等价（`x+0`、`x*1`、`(a+b)+c→(c+a)+b` 可以；`x+1-1→x` 对无符号也成立；但 `(x << 2) >> 2 → x`、`abs`、`x*(C*2)→(x*C)*2` 之类需按位证明或加标志）。 | `nsw/nuw/exact` 标志落地 |
| R3 浮点 | F20：无 fast-math。禁止任何不逐位等价的 FP 变换（再结合、`x*1.0→x`、`x+0.0→x`、`x/x→1`、`fsub -0.0, -0.0` 之外的符号化简均不合法，除非操作数已知非 NaN/非 -0.0）。 | 增加 fast-math 标志（本期不做） |
| R4 不可达块 | F11：输入可能含不可达块。所有遍历必须容忍零前驱块；DomTree 只覆盖可达块。 | —（永久） |
| R5 undef | 读未初始化值得到 `undef`。把 `undef` 当任意值折叠成常量是合法的，但**不能**把 `undef` 传播成“必然崩溃”以外的可观察行为变化。 | —（永久） |
| R6 函数属性 | F17：在属性推断落地前，任何 call 都是“可能读写任意内存、可能不返回”。 | `function-attributes-inference.md` |

### 5.4 命令行总表（摘要；细节见 `pipeline-builder-and-cli.md`、`observability.md`）

| 选项 | 含义 | LLVM 对应 |
|---|---|---|
| `-O0` `-O1` `-O2` `-O3` `-Os` `-Oz` | 选择默认管线；默认 `-O0` | `opt -O1`…；clang `-Os/-Oz` |
| `-passes=<text>` / `-p=<text>` | 显式文本管线，覆盖 `-O` | `opt -passes=` / `-p=` |
| `-print-pipeline-passes` | 打印实际管线文本后退出 | `opt -print-pipeline-passes` |
| `-print-before-all` / `-print-after-all` / `-print-before=<pass>` / `-print-after=<pass>` | 打印 pass 前后的 IR | 同名 |
| `-print-changed[=quiet|diff]` | 只打印被改变的函数 | 同名 |
| `-time-passes` | 每 pass 计时表 | 同名 |
| `-stats` | 统计表 | 同名 |
| `-pass-remarks=<pass,…>` / `-pass-remarks-missed=…` / `-pass-remarks-analysis=…` / `-pass-remarks-output=<file>` / `-pass-remarks-filter=<remark>` | remark 输出 | 同名 |
| `-verify-each` / `-verify-dom-info` / `-verify-loop-info` | 每个 pass 之后跑校验 | `-verify-each` |
| `-disable-<pass>` | 从管线中剔除某个 pass | `-mllvm -disable-…`（逐 pass） |
| `-Xopt <name>=<value>` | 传给某个 pass 的调节选项 | `clang -mllvm <name>=<value>` |
| `-S`（隐含）| `-emit-ir` 已是文本输出 | `opt -S` |

约定：`-Xopt` 之后必须跟 `注册过的选项名=值`；未知选项名是驱动错误，而不是静默忽略。

### 5.5 测试约定（摘要；细节见 `testing-and-verification.md`）

| 层次 | 位置 | 作用 |
|---|---|---|
| 单元测试 | `tests/unittest/opt/<pass>_test.cc`，夹具 `tests/unittest/opt/opt_test.hh` | 以 C 源码为输入，跑指定管线，断言打印 IR 的结构事实 |
| IR 回归测试 | `tests/regression/opt/<pass>/*.c` + `*.check` | FileCheck-lite：`CHECK:`/`CHECK-NOT:`/`CHECK-COUNT:`/`{{regex}}` |
| 差分执行 | `tests/differential/opt_diff.sh`（可选，依赖宿主 clang） | `-O0` 与 `-O1/-O2` 各生成 `.ll` → `clang` 编译 → 比较输出与退出码 |
| 语义等价 | 每个 pass 的测试矩阵必须含“不满足条件”“边界”“负例”三类 | 见各文档 §7 |

ctest 接入：先修复 §3.3 的 `enable_testing()` 位置，再对新 target 调用 `gtest_discover_tests`
（**每个 target 只调用一次**，避免重复发现）。

### 5.6 可观测性约定（摘要；细节见 `observability.md`）

- 每个 pass：`STATISTIC(NumXxx, "…")` 计数 + `ORE`/`Remark` 解释“为何没优化”。
- 每个 pass 在 `Run` 开头 `Changed = false`，任何改写置 `Changed = true`，结尾按 §5.2 构造
  保留集；`-print-changed`、`-stats`、计时都依赖这个返回值，**不得谎报**。
- 统一 IR dump 头格式（与 LLVM 相同）：
  `; *** IR Dump Before X ***` / `; *** IR Dump After X ***`，`-print-changed` 用
  `; *** IR Dump Before (pass added by option) ***`…（见 `observability.md` §4）。

### 5.7 成本模型（`TargetCostModel`，新增；全系列唯一的定义处）

bcc 没有 `TargetTransformInfo`、`TargetLowering`，也没有后端。凡是 LLVM 用 `TTI` 回答“值不值得”的地方
（展开阈值、除法代价、能否推测执行、内联上限），bcc 一律通过下面这个最小接口提问；**任何优化文档都不得另起一套成本模型**，
只能引用它，或把本 pass 专用的阈值定义成 pass 参数（`PipelineOptions` / `-Xopt` 选项，见 `pipeline-builder-and-cli.md`）。

```cpp
// include/bcc/opt/target/cost_model.hh（新增）
namespace bcc::opt {

/// 粗粒度代价：以“一条 add/mov = 1”为单位的相对倍数，只用于比较与阈值判断。
enum class CostKind : uint8_t { kCheap = 1, kMul = 3, kDiv = 20, kMemory = 2, kCall = 10 };

/// bcc 版 TargetTransformInfo 的最小子集。v1 只有一个实现（x86-64 通用模型），
/// 等后端（M3+）就位后由目标提供替换实现；调用方通过 `Get()` 取得，不自己 new。
class TargetCostModel {
 public:
  static const TargetCostModel& Get();
  virtual ~TargetCostModel() = default;

  /// 指令的相对代价（按 Opcode 查表；call 恒 kCall，因为无属性、无库函数识别 R6）。
  virtual unsigned GetInstructionCost(const ir::Instruction& i) const;
  /// 把一条指令从受保护的位置搬到总是执行的位置是否可接受（speculative execution /
  /// hoist 用）。load 恒 false（无可推测性信息，F17）；store/call 恒 false。
  virtual bool IsProfitableToSpeculate(const ir::Instruction& i) const;
  /// 把一条指令搬出/搬入循环是否有收益（乘法与“乘加合并成 lea”类判断）。
  virtual bool IsProfitableToHoist(const ir::Instruction& i) const;
  /// 用 N 条指令替换 1 条指令的变换是否可接受（强度削减、除法替换）。
  virtual bool IsProfitableToReplace(unsigned old_cost, unsigned new_cost) const {
    return new_cost < old_cost;
  }
};
}  // namespace bcc::opt
```

约定：代价只做**相对比较**，不承诺与任何真实机器周期一致；阈值是 pass 参数而不是模型的一部分
（例：循环展开的 `Threshold`/`CountThreshold`/`PartialThreshold` 定义在 `loop/loop-unrolling.md` §4，
内联的 `InlineThreshold` 定义在 `ipo/function-inlining.md` §4）。

---

## 6. bcc 默认管线（目标形态）

> 文本语法与 LLVM 相同的子集（`pipeline-builder-and-cli.md` §3）。下表是**目标**：PassBuilder
> 只能引用已注册的 pass；每个优化文档 §9 规定该 pass 落地后加入哪些级别，
> `docs/llvm_comparison/README.md` 索引的“级别”列记录目标级别。

### 6.1 `default<O0>`

无优化 pass（保持现状）。

### 6.2 `default<O1>` —— “便宜且几乎总是有益”的化简

```
function(simplifycfg, sroa, early-cse, instsimplify, instcombine, simplifycfg)
ipsccp, globalopt
function(instsimplify, simplifycfg)
deadargelim, globalopt, globaldce
function(instsimplify, sccp, bdce, dce,
         loop(loop-instsimplify, loop-simplifycfg, licm, loop-rotate, licm,
              loop-idiom, indvars, loop-deletion, loop-unroll<O1>),
         sroa, adce, instsimplify, simplifycfg)
```

### 6.3 `default<O2>` —— 加入冗余消除、过程间与循环变换

```
function(simplifycfg, sroa, early-cse, instsimplify, instcombine, simplifycfg)
ipsccp, globalopt
function(instsimplify, simplifycfg)
always-inline, inline, function-attrs                    # bcc: 模块级 pass，内部按调用图 SCC 逆后序迭代
deadargelim, globalopt, globaldce
function(instsimplify, sroa, early-cse, jump-threading, correlated-propagation,
         simplifycfg, instcombine, tailcallelim, simplifycfg, reassociate,
         loop(loop-instsimplify, loop-simplifycfg, licm, loop-rotate, licm,
              simple-loop-unswitch<trivial>, simplifycfg, instcombine,
              loop-idiom, indvars, loop-deletion, loop-unroll<O2>),
         sroa, gvn, sccp, bdce, instcombine, jump-threading, correlated-propagation,
         adce, memcpyopt, dse, loop(licm), simplifycfg, instcombine)
function(loop(loop-rotate, loop-deletion), loop-unroll<O2>, instsimplify, div-rem-pairs, simplifycfg)
globaldce, constmerge
```

### 6.4 `default<O3>` —— 更激进的变换

在 O2 基础上增加：`argpromotion`（`inline` 之前）、`gvn-hoist`、`gvn-sink`、`slsr`、
`constraint-elimination`、`simple-loop-unswitch<nontrivial>`、`loop-unroll<O3>`、
`mergeicmps`、`callsite-splitting`，并放宽 `inline` 的代价阈值。

### 6.5 `-Os` / `-Oz`

与 LLVM 23 一致：跑 **O2 管线**，区别只在函数属性。

| 级别 | 函数属性 | 对 pass 的影响（举例） |
|---|---|---|
| `-Os` | `optsize` | 不展开循环（除非完全展开后更小）、`inline` 阈值提高、SimplifyCFG 更积极地合并块、不做 `slsr`/`consthoist` |
| `-Oz` | `optsize minsize` | 在 `-Os` 基础上：只做强制内联（`alwaysinline`/极小函数）、关闭再结合类会增加指令数的化简 |

属性落地（`ir-extensions-roadmap.md` §3.3）之前的过渡方案：`-Os`/`-Oz` 映射到
`default<O2>`，并在 `PipelineOptions::size_level`（0/1/2）中记录，pass 通过
`opt::SizeLevel(fam)` 读取。

---

## 7. 实施分层与依赖

| 层 | 内容 | 前置 |
|---|---|---|
| L0 IR 变更基础 | `Use`/RAUW、增删改 API、CFG 工具、Verifier、常量折叠 | 无 |
| L1 Pass 基础设施 | PassManager、AnalysisManager、PassBuilder、文本管线、仪表、统计、remark、驱动集成、OptTest | L0 |
| L2 基础分析 | DominatorTree/DomFrontier、LoopInfo、ValueTracking、AliasAnalysis/MemorySSA、CallGraph、函数属性 | L1 |
| L3 高级分析 | ScalarEvolution、LazyValueInfo/PredicateInfo、DemandedBits、BlockFrequency | L2 |
| L4 核心优化 | mem2reg、SROA、InstSimplify/InstCombine、EarlyCSE、SCCP、DCE/ADCE、SimplifyCFG | L2 |
| L5 循环与冗余优化 | GVN、Reassociate、LICM、LoopRotate、LoopUnroll、IndVars、LSR、LoopIdiom | L3 + L4 |
| L6 过程间与精细化 | Inline、FunctionAttrs、GlobalOpt、GlobalDCE、DeadArgElim、IPSCCP、DSE、MemCpyOpt、JumpThreading、CVP | L4 + L2 |
| L7 长尾与后端准备 | 其余 P3 文档 | 按各文档 |

---

## 8. 文档地图

| 文档 | 内容 | 层 |
|---|---|---|
| `ir-mutation-foundation.md` | Use 链表、RAUW、增删改、CFG 工具、常量折叠挂接点 | L0 |
| `ir-verifier.md` | IR 校验器 | L0 |
| `pass-manager.md` | PassManager/AnalysisManager/PreservedAnalyses/适配器/插桩 | L1 |
| `pipeline-builder-and-cli.md` | PassBuilder、文本管线语法、默认管线、选项注册表、驱动集成 | L1 |
| `observability.md` | IR 打印、计时、统计、remark、changed-dump | L1 |
| `testing-and-verification.md` | OptTest、FileCheck-lite、差分执行、ctest 接入 | L1 |
| `ir-extensions-roadmap.md` | IR 能力缺口（select、nsw、volatile、属性、DebugLoc、intrinsic）与建设方案 | L0–L2 |
| `cfg-and-dominator-analysis.md` | CFG 遍历、DominatorTree、DomTreeUpdater、DominanceFrontier、PostDominatorTree | L2 |
| `loop-analysis.md` | LoopInfo、LoopSimplify、LCSSA | L2 |
| `value-tracking.md` | KnownBits、`isKnownNonZero` 等 | L2 |
| `alias-analysis-and-memoryssa.md` | AA、MemorySSA、CaptureTracking | L2 |
| `call-graph-and-function-attributes.md` | 调用图、SCC、函数属性、内存效果 | L2 |
| `scalar-evolution.md` | SCEV | L3 |
| `lazy-value-info.md` | LVI、PredicateInfo | L3 |

各优化策略文档的分类、优先级与状态见 `docs/llvm_comparison/README.md`。

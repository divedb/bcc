# bcc IR 优化器实现计划(目录落位与实施波次)

> **状态**:计划稿(基线:Phase 0 的 Step 0.1/0.2 已完成,见下)
> **角色**:本文是 `docs/llvm_comparison/opt/` 19 篇设计文档的**工程排期与目录落位**——
> 只保留"波次/文件/验收"级别的摘要,逐策略的算法、数据结构、LLVM 机制细节与测试
> 清单一律以 `opt/` 体系为准(**冲突时以 `opt/` 为准**,与总索引 §7 裁决一致)。
> 里程碑级验收判据以
> [`overview/ir-optimizer-milestones.md`](../llvm_comparison/overview/ir-optimizer-milestones.md)
> 为准,本文与其同步并细化到文件粒度。
>
> **基线**:Step 0.1 use 链表 + RAUW(`5962468`)、Step 0.2 容器手术 + CFG 工具
> (`97b8e60`)已落地,`bcc_ir_test` 26 例绿;全部既有套件绿(709 例);
> `clang` 可汇编 bcc 的 IR 文本(常设正确性预言机)。

---

## 0. 定位与总览

优化器插在 `CodeGenModule::EmitTranslationUnit()` 与 `IRPrinter::Print()` 之间:
输入 `ir::Module`,输出语义等价、指令更少的 `ir::Module`。

分层(引自架构总览 §7,排期按此展开):

```text
L0 IR 变更基础     Use/RAUW ✅ · 容器手术/CFG ✅ · Verifier · 常量折叠
L1 Pass 基础设施   PassManager/AnalysisManager · 插桩/统计/remark · PassBuilder/文本管线 · OptTest
L2 基础分析        DominatorTree/DomFrontier · LoopInfo · ValueTracking · AA/MemorySSA · CallGraph
L3 高级分析        ScalarEvolution · LazyValueInfo/PredicateInfo · DemandedBits
L4 核心变换        mem2reg · SROA · InstSimplify/InstCombine · EarlyCSE · SCCP · DCE/ADCE · SimplifyCFG
L5 循环与冗余      GVN · Reassociate · LICM · LoopRotate/Unroll · IndVars · LSR
L6 过程间与精细化  Inline · FunctionAttrs · GlobalOpt/DCE · IPSCCP · DSE · JumpThreading
L7 长尾/后端准备   其余 P3 项(按 README §3 索引逐个立项)
```

正确性红线(R1–R6:volatile、溢出语义、FP、不可达块、undef、函数属性)与
Pass 契约引用架构总览 §5,**不在此重复**;每个波次的验收都含"差分执行绿 +
`-verify-each` 干净"两条公共门禁。

---

## 1. 目录结构(镜像 LLVM)

### 1.1 LLVM → bcc 映射

| LLVM 库/目录 | 内容 | bcc 对应 | 说明 |
|---|---|---|---|
| `llvm/lib/IR`(Core) | `Use`/`Value`、`Verifier`、`DominatorTree` 算法、`ConstantFold` | `include/bcc/ir/` + `src/ir/`(**已存在**,扩充) | 已有 use/cfg/手术 API;新增 verifier、folder、dominators(算法本体) |
| `llvm/lib/Analysis` | LoopInfo、SCEV、AA、MemorySSA、ValueTracking、LVI、InstructionSimplify | `include/bcc/opt/analysis/` + `src/opt/analysis/` | 分析的**结果类型与算法**;分析**注册/缓存/失效**在 PM |
| `llvm/lib/Transforms/Utils` | `PromoteMemoryToRegister.cpp`(mem2reg)、`Local.cpp`、`BasicBlockUtils.cpp`、`SSAUpdater` | `include/bcc/opt/transforms/utils/` | mem2reg 在 LLVM 属 Utils 而非 Scalar——bcc 同位 |
| `llvm/lib/Transforms/Scalar` | DCE、SCCP、EarlyCSE、SimplifyCFG、ADCE、尾调用消除… | `include/bcc/opt/transforms/scalar/` | 逐 pass 一文件 |
| `llvm/lib/Transforms/InstCombine` | InstCombine 驱动 + 按类分文件(Casts/Compares/…) | `include/bcc/opt/transforms/instcombine/` | LLVM 单独成目录(策略量大);bcc 同位 |
| `llvm/lib/Transforms/IPO` | Inline、FunctionAttrs、GlobalOpt… | `include/bcc/opt/transforms/ipo/` | 模块/SCC 级 |
| `llvm/lib/Transforms/Vectorize` | 向量化 | `include/bcc/opt/transforms/vectorize/` | **占位**:解除条件 = IR 向量类型(`ir-extensions-roadmap.md` §3.8) |
| `llvm/lib/Passes` | PassBuilder、PassRegistry.def、StandardInstrumentations | `include/bcc/opt/` 顶层 | bcc 无 .def 表生成,注册即代码 |
| `llvm/include/llvm/IR/PassManager.h` | New PM 核心 | `include/bcc/opt/pass_manager.hh` | 采纳形状(PreservedAnalyses 全集),不做模板元编程的极致 |

### 1.2 目标目录树

```text
include/bcc/ir/                    # bcc_ir(≈ llvm/lib/IR)——已存在,扩充:
  use.hh cfg.hh …                  #   ✅ Step 0.1/0.2 已交付
  verifier.hh                      #   ⏳ Wave 0:VerifyModule/VerifyFunction(V1–V15)
  folder.hh                        #   ⏳ Wave 0:FoldBinOp/FoldICmp/FoldFCmp/FoldCast
  dominators.hh                    #   ⏳ Wave 1:CHK 算法本体(算法在 L0,包装在 L2)
src/ir/                            #   与 include 同构(verifier.cc folder.cc dominators.cc)

include/bcc/opt/                   # bcc_opt(新库,仅依赖 bcc_ir)
  analysis.hh                      #   PreservedAnalyses、AnalysisID/AnalysisInfoMixin
  pass_manager.hh                  #   PassManager/AnalysisManager + Module↔Function 适配器
  instrumentation.hh               #   Before/AfterPass/Analysis 回调(-print-*/-verify-each)
  statistic.hh  remark.hh          #   -stats 与 remark 输出
  verify_pass.hh                   #   verify pass(双级注册)+ VerifyReport
  pass_builder.hh                  #   文本管线解析 + default<Ox> 构建 + 注册表
  opt_options.hh                   #   -Xopt 选项注册表
  target/cost_model.hh             #   TargetCostModel(全系列唯一定义处,架构总览 §5.7)
  analysis/                        #   ≈ llvm/lib/Analysis:
    dominators.hh                  #     DominatorTreeAnalysis(包装 bcc_ir 的算法)
    loop_info.hh                   #     LoopInfo、LoopSimplify、LCSSA
    value_tracking.hh              #     KnownBits、isKnownNonZero…
    alias_analysis.hh  memory_ssa.hh
    call_graph.hh                  #     调用图 + SCC
    lazy_value_info.hh  scalar_evolution.hh
  transforms/
    utils/                         #   ≈ llvm/lib/Transforms/Utils:
      mem2reg.hh  local.hh  basic_block_utils.hh  ssa_updater.hh
    scalar/                        #   ≈ llvm/lib/Transforms/Scalar:
      dce.hh  sccp.hh  early_cse.hh  instsimplify.hh
      simplify_cfg.hh  adce.hh  bdce.hh  tail_call_elim.hh …
    instcombine/                   #   ≈ llvm/lib/Transforms/InstCombine:
      instcombine.hh  combine_casts.hh …
    cfg/                           #   LLVM Scalar 中 CFG 类变换的集中地(刻意分组):
      jump_threading.hh  loop_instsimplify.hh(占位)…
    loop/                          #   LLVM Scalar 中循环类变换的集中地(刻意分组):
      licm.hh  loop_rotate.hh  loop_unroll.hh  indvars.hh  loop_deletion.hh …
    ipo/                           #   ≈ llvm/lib/Transforms/IPO:
      inline.hh  function_attrs.hh  global_opt.hh  global_dce.hh
      dead_arg_elim.hh  ip_sccp.hh …
    vectorize/                     #   占位(向量类型落地前为空目录 + README)
src/opt/                           #   与 include/bcc/opt/ 同构
tests/unittest/opt/                #   OptTest 夹具 + 逐 pass 测试
tests/regression/opt/              #   FileCheck-lite 风格 IR 回归(*.c + *.check)
tests/differential/                #   差分执行 harness(依赖宿主 clang,手动/CI 可选)
```

### 1.3 与 LLVM 的刻意偏离(登记,避免日后误"修正")

| 偏离 | LLVM 现状 | bcc 决定 | 理由 |
|---|---|---|---|
| `cfg/`、`loop/` 独立目录 | 全在 `Transforms/Scalar`(扁平) | 按变换类别分组 | bcc pass 集合小,分组提升可读性;架构总览 §4.1 既定 |
| `instcombine/` 独立 | 独立(`Transforms/InstCombine`) | 同 LLVM | 策略量最大、按 opcode 分文件的宿主 |
| `vectorize/` 占位 | 实际目录 | 空目录 + 解除条件 README | 用户可一眼看到"向量化在哪天解锁" |
| DominatorTree 算法在 `bcc_ir` | `llvm/lib/IR/Dominators.cpp`(Core) | 同 LLVM(算法 L0/包装 L2) | Verifier 属 bcc_ir,支配性是其检查项;见 ir-verifier.md §3.2 |
| 常量折叠在 `bcc_ir` | `ConstantFold.cpp` 在 Core,`ConstantFolding.cpp` 在 Analysis | 同 LLVM(Core 侧) | IRBuilder 构造期折叠的消费者在 bcc_ir |
| 注册表 | `PassRegistry.def`(TableGen 风格) | `pass_builder.cc` 中的代码表 | bcc 无 TableGen,~40 行 switch |
| 层间适配器命名 | `ModuleToFunctionPassAdaptor` | 同名 | 文本管线 `function(…)`/`loop(…)` 语义一致 |

### 1.4 命名与文件约定(引用架构总览 §5.1,摘要)

命名空间 `bcc::opt`(IR 层扩展留在 `bcc::ir`);文件 snake_case
(`src/opt/transforms/scalar/dce.cc`);pass 类型 PascalCase 沿用 LLVM 类名
(`SimplifyCFGPass`);**pass 文本名与 LLVM 23 注册名一致**(`mem2reg`、
`simplifycfg`);统计量名沿用 LLVM 的 `Num…` 系列;诊断不占 `diag_kinds.def`,
remark 走 `RemarkSink`。

---

## 2. 库与构建(CMake)

| 目标 | 内容 | 时机 |
|---|---|---|
| `bcc_opt` | `src/opt/**` 全部;`target_link_libraries(bcc_opt PUBLIC bcc_ir)` | Wave 1 |
| `bcc_opt_test` | `tests/unittest/opt/**`,`gtest_discover_tests` **一次** | Wave 1 |
| `bcc-cc1` | 追加链接 `bcc_opt` | Wave 3(`-O` 旗标生效时) |
| **前置修复** | `enable_testing()` 提升到根 `CMakeLists.txt`(架构总览 §3.3:现状根目录无 CTestTestfile,CI 的 `ctest --test-dir build` 实测 0 测试) | Wave 1 第一项 |

---

## 3. 实施波次(Waves)

每波公共门禁:全部既有套件绿;`-O0` 输出除声明的合法差异外字节一致
(Phase 0 后含常量折叠差异);差分执行语料绿;每 pass 间 verifier 干净。

### Wave 0 — Phase 0 收尾(L0 完成,只动 `bcc_ir`)

| 步骤 | 文件 | 内容与验收(细则见各文档) |
|---|---|---|
| **0.3 IR Verifier** | `include/bcc/ir/verifier.hh`、`src/ir/verifier.cc` | 切片交付(设计文档 §9):M1 骨架 + V1/V2/V8/V9/V10/V13(无需支配树)→ M2 V3–V7 + W1 警告 → M3 支配性 V11/V12(依赖 Wave 1 的 dominators)→ M4 V14 use 链校验。验收:20+ 负例夹具逐条触发预期消息;codegen 全语料零消息;返回字符串不依赖 bcc_basic |
| **0.4 常量折叠** | `include/bcc/ir/folder.hh`、`src/ir/folder.cc`、`ir_builder.hh` 接线 | `FoldBinOp/FoldICmp/FoldFCmp/FoldCast`(不可折叠返回 null);整数按宽度掩码;移位/除零不折叠;FP 按 double 精确往返;builder 构造期消费。验收:穷举单测(opcode × INT_MIN/宽度边缘/NaN/±0);`-O0` 差分执行 100% 绿;codegen 期望同提交机械更新 |

**Wave 0 出口**:`-O0` IR 除常量折叠外一致且每个 diff 有解释;verifier 20+ 负例 +
语料零消息;folder 差分绿(= 里程碑 §1.5 全勾)。

### Wave 1 — Phase 1:L1 pass 基础设施 + L2 第一分析

| 步骤 | 文件 | 内容与验收 |
|---|---|---|
| `enable_testing` 修复 | 根 `CMakeLists.txt` | `ctest --test-dir build` 能看到全部测试(CI 生效) |
| PM/AM | `include/bcc/opt/{analysis,pass_manager}.hh`、`src/opt/pass_manager.cc` | PreservedAnalyses 全集、三 IR 单元/三管理器、适配器、缓存失效(pass-manager.md §3.2/§4);fixpoint 轮次上限 3;观察者钩子 |
| 插桩/统计 | `instrumentation.hh/.cc`、`statistic.hh`、`remark.hh` | Before/After 回调;-print-*/-stats/-time-passes 的挂点 |
| **DominatorTree** | `include/bcc/ir/dominators.hh`、`src/ir/dominators.cc`(算法)+ `include/bcc/opt/analysis/dominators.hh`(包装) | CHK 两循环算法(~150 行,任意 CFG 含 goto 不可归约)+ 支配边界;验收:直线/菱形/while/嵌套/goto 真值表、10k 块 <50ms、不可达块入门口为 idom |
| Verifier M3 | `src/ir/verifier.cc` 扩展 | V11/V12 支配性检查接入(phi 入口支配、定义支配使用) |
| OptTest 夹具 | `tests/unittest/opt/opt_test.hh` | Parse → Emit → 逐函数管线 → VerifyModule 空 → 打印;`Contains/Count` 断言 |

**Wave 1 出口**:`bcc_opt`/`bcc_opt_test` 构建运行;假分析 + 假 pass 验证缓存/失效/
fixpoint;支配树套件绿;verifier 的 phi 检查升级为完全支配。

### Wave 2 — Phase 2:首批六个变换(L4)

顺序按依赖与杠杆(里程碑 §3 的既定顺序):

| 序 | pass(文本名) | 文件 | 关键依赖 | 一句话验收 |
|---|---|---|---|---|
| 1 | `mem2reg` | `transforms/utils/mem2reg.{hh,cc}` | DT + DF | 参数读穿(`add i32 %a, %b` 直达);循环 header phi;分支汇合 phi;逃逸/聚合保留;语料零非聚合入口 alloca,load −60..80% |
| 2 | `dce` | `transforms/scalar/dce.{hh,cc}` | — | 死算术链删除;call 保留;单趟 mark-and-sweep |
| 3 | `simplifycfg` | `transforms/scalar/simplify_cfg.{hh,cc}` | folder | `if(0)` 折叠、块合并、不可达块删除、平凡 phi 消除;`while(1)` 保留 |
| 4 | `instcombine`(lite) | `transforms/instcombine/instcombine.{hh,cc}` | folder | 恒等式/吸收/自反/cast 幂等/icmp 镜像;永不复制操作数 |
| 5 | `early-cse` | `transforms/scalar/early_cse.{hh,cc}` | DT | 支配域纯运算 CSE + 同 alloca store→load 转发;call 杀转发 |
| 6 | `sccp` | `transforms/scalar/sccp.{hh,cc}` | folder + DT | 值格/可执行块格传播;死块 → unreachable;常量条件 → br |

**Wave 2 出口**:六 pass 逐个夹具绿;`[mem2reg, instcombine, simplifycfg,
early-cse] ×2 → sccp → […] → dce` 管线在语料上:零非聚合入口 alloca、标量内核
指令数 −60%、回归语料中位数 −30%(里程碑 §3.7)。

### Wave 3 — Phase 3:驱动、管线与度量

| 步骤 | 文件 | 内容 |
|---|---|---|
| `-O0/-O1` + 文本管线 | `tools/bcc_cc1.cc`、`include/bcc/opt/pass_builder.hh`、`src/opt/pipeline.cc` | `-passes='function(mem2reg,verify)'` 语法;O1 形状(架构总览 §6.2);`-verify-each`/`-disable-verify`/`-print-*` |
| `-stats` | `include/bcc/opt/statistic.hh` + 接线 | 管线前后各采一次;IRStats 计数器 |
| 差分 harness | `tests/differential/opt_diff_test.sh` + 20 个语料 | -O0/-O1 双跑比对(§0.1 预言机制度化);手动命令,不进 ctest |

**Wave 3 出口**:= M1 完成:端到端 `-O1`;`-stats`/`-verify-each`/
`-print-after-all` 可用;差分 100% 绿;编译时间护栏 ≤2×、内存 <2×。

### Wave 4+ — L5/L6/L7(后续,按 README §3 索引优先级)

| 波次 | 类别 | 候选(均为 ⏳ 待写设计文档) |
|---|---|---|
| Wave 4 | L5 循环与冗余 | `early-cse` 之后:`reassociate`、`gvn`、循环系(`licm/loop-rotate/indvars/loop-deletion`,依赖 LoopInfo/SCEV 落地) |
| Wave 5 | L6 过程间 | `inline`、`function-attrs`、`globalopt/globaldce`(依赖 call-graph + IR 属性扩展 §3.3) |
| Wave 6 | L7 长尾 | `adce/bdce`、`tailcallelim`、`dse`(依赖 AA/MemorySSA)、`jump-threading`… |

每一项立项时先按 `opt/` 体系补设计文档(索引中 ⏳ 行),再进对应波次——
**设计先行**是本仓库的硬约定。

---

## 4. 组件清单速查(逐目录,含优先级)

### 4.1 `bcc_ir`(≈ LLVMCore)

| 文件 | LLVM 对应 | 优先级 | 状态 |
|---|---|---|---|
| `verifier.hh/.cc` | `Verifier.cpp` | P0 | ⏳ Wave 0 |
| `folder.hh/.cc` | `ConstantFold.cpp` | P0 | ⏳ Wave 0 |
| `dominators.hh/.cc`(算法) | `Dominators.cpp` | P0 | ⏳ Wave 1 |
| use/cfg/手术 API | `Use.h`/`CFG.h`/BasicBlock 变更 | P0 | ✅ |

### 4.2 `bcc_opt` 顶层(≈ llvm/lib/Passes + PM 核心)

| 文件 | LLVM 对应 | 优先级 |
|---|---|---|
| `analysis.hh`、`pass_manager.hh/.cc` | `PassManager.h`/`Analysis.h` | P0 |
| `instrumentation.hh/.cc` | `PassInstrumentation.h`/`StandardInstrumentations.cpp` | P0 |
| `statistic.hh`、`remark.hh` | `Statistic.h`/Remarks | P0 |
| `verify_pass.hh/.cc` | `VerifierPass` | P0 |
| `pass_builder.hh/.cc`、`opt_options.hh` | `PassBuilder.cpp`/`PassRegistry.def` | P0 |
| `target/cost_model.hh` | `TargetTransformInfo`(最小子集) | P1 |

### 4.3 `bcc_opt/analysis/`(≈ llvm/lib/Analysis)

| 文件 | LLVM 对应 | 优先级 | 备注 |
|---|---|---|---|
| `dominators.hh` | `Dominators.cpp` + PM 包装 | P0 | 算法在 bcc_ir |
| `loop_info.hh` | `LoopInfo`/`LoopInfoBase` | P1 | LoopSimplify/LCSSA 同文件族 |
| `value_tracking.hh` | `ValueTracking`(KnownBits) | P1 | InstCombine/BDCE 的底座 |
| `alias_analysis.hh`、`memory_ssa.hh` | `BasicAA`/`MemorySSA` | P1 | DSE/GVN/O2 的前置 |
| `call_graph.hh` | `CallGraph`/LazyCallGraph | P1 | IPO 系前置 |
| `lazy_value_info.hh` | `LVI`/PredicateInfo | P3 | |
| `scalar_evolution.hh` | `SCEV` | P2 | 循环系前置 |

### 4.4 `bcc_opt/transforms/`(≈ llvm/lib/Transforms/*)

| 目录 | 首批文件(Wave 2) | 后续(按优先级) |
|---|---|---|
| `utils/` | `mem2reg` | `local`(共享化简工具)、`basic_block_utils`、`ssa_updater`、`sroa`(P1) |
| `scalar/` | `dce`、`simplify_cfg`、`early_cse`、`sccp` | `instsimplify`、`adce`(P1)、`bdce`(P1)、`tailcallelim`(P2)、`constmerge`(P2) |
| `instcombine/` | `instcombine`(驱动 + 整数/位) | `combine_casts`(文档已写,P1)、compares/loadstore/phi(P1/P2) |
| `cfg/` | —(simplifycfg 先含其子策略) | `jump-threading`(P1)、`correlated-propagation`(P1) |
| `loop/` | — | `licm/loop-rotate/indvars/loop-deletion`(P1,随 LoopInfo)、`loop-unroll`(P1)、LSR(P2) |
| `ipo/` | — | `inline`(P1)、`function-attrs`(P1)、`globalopt/globaldce/deadargelim`(P1)、`ipsccp`(P1) |
| `vectorize/` | 空目录 + README(解除条件) | — |

---

## 5. 默认管线目标形态(O1,首个交付)

```
default<O1>(bcc 首版,里程碑 §3.7 收敛管线):
  function(mem2reg, instcombine, simplifycfg, early-cse) ×2
  → sccp → [instcombine, simplifycfg, early-cse] → dce → verify
```

对比 LLVM O1(架构总览 §6.2):bcc 首版刻意省去 sroa(聚合驻留内存)、
ipsccp/globalopt(无调用图与属性)、循环系(无 LoopInfo)——每项的解锁条件
都是 Wave 4+ 对应分析落地。`default<O2>` 及以上在 Wave 4 之后按架构总览 §6.3
补齐。

---

## 6. 正确性策略(摘要)

| 层 | 手段 | 覆盖 |
|---|---|---|
| 结构 | `ir::VerifyModule`(V1–V15)+ `-verify-each` | pass 产生的非法 IR 在产地暴露 |
| 语义 | 差分执行(-O0 vs -O1,clang 双建双跑,比对 stdout+exit) | 每波门禁;语料 20 个程序起步 |
| 预言机 | bcc IR 恒为合法 LLVM 文本,clang 可汇编 | 常设;ir.md §4 |
| 纪律 | Pass 契约(返回值即保留集;未改必须 All())+ R1–R6 红线 | code review + 差分 |
| 已知坑 | codegen 产不可达块(R4 永久合法)、`if(1)` 需 InstSimplify 先行(F12)、volatile 未上 IR(R1 硬前置) | 见架构总览 §3.2/§5.3 |

---

## 7. 风险登记(计划级)

| 风险 | 缓解 |
|---|---|
| Verifier/folder 的 `-O0` 输出漂移破坏既有 codegen 测试 | Wave 0 门禁:字节 diff 逐条评审,期望同提交机械更新 |
| mem2reg phi 支配 bug | Verifier V11 + 支配夹具 + 每函数差分(里程碑风险表) |
| PreservedAnalyses 漏失效(正确性 bug,verifier 抓不到) | `-verify-dom-info`(DT 自验证)+ code review 清单(§5.2) |
| 波次间分析依赖漂移(先写 pass 后补分析) | 设计先行约定:Wave 4+ 每项先补 `opt/` 设计文档 |
| 本地(远端)构建链 | 沿用既有工作流:本地编辑 → rsync → 远端构建跑测试;709 例为回归线 |

---

## 8. 与文档体系的关系

| 文档 | 角色 |
|---|---|
| 本文 | **排期与目录落位**(波次/文件/验收摘要) |
| `overview/ir-optimizer-milestones.md` | 里程碑路线图(Phase 门禁;与本文同步维护) |
| `opt/` 体系(19 篇) | 逐策略权威(冲突以此为准) |
| `llvm_comparison/README.md` §3 | 全 LLVM pass 分类索引(A–N 类,⏳ = 待写设计) |

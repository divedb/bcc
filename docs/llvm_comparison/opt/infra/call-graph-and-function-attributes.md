# 调用图与函数属性（CallGraph、SCC 迭代顺序、Function/Param Attributes、MemoryEffects）

> 回答 IPO 的两个基础问题：**谁调用谁**（调用图与 SCC 迭代顺序——所有过程间 pass 的遍历骨架）
> 与 **函数/调用的行为契约**（`noreturn`、`readnone`/`readonly`、`optsize`、参数 `nonnull`/
> `noalias`、调用的内存效果 `MemoryEffects`、libc 函数知识）。没有它们，内联、GlobalOpt、
> DSE 精度、`-Os/-Oz` 全部无从谈起（`optimizer-architecture.md` §5.3 红线 R6）。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施与分析（非优化策略），类别 A（`docs/llvm_comparison/README.md` 分类 A，`docs/llvm_comparison/opt/infra/`） |
> | LLVM 参照 | `llvm/include/llvm/Analysis/CallGraph.h`、`llvm/lib/Analysis/CallGraph.cpp`、`llvm/include/llvm/Analysis/CallGraphSCCPass.h`、`llvm/lib/Analysis/CallGraphSCCPass.cpp`、`llvm/include/llvm/Analysis/LazyCallGraph.h`、`llvm/lib/Analysis/LazyCallGraph.cpp`、`llvm/include/llvm/Transforms/Utils/CallGraphUpdater.h`、`llvm/lib/Transforms/Utils/CallGraphUpdater.cpp`、`llvm/include/llvm/IR/Attributes.h`、`llvm/lib/IR/Attributes.cpp`、`llvm/include/llvm/IR/Function.h`、`llvm/lib/IR/Function.cpp`、`llvm/include/llvm/Support/ModRef.h`、`llvm/include/llvm/Analysis/TargetLibraryInfo.h`、`llvm/lib/Analysis/TargetLibraryInfo.cpp`、`llvm/lib/Transforms/IPO/FunctionAttrs.cpp`（消费者参照） |
> | 依赖 | `ir-mutation-foundation.md`（use 链：枚举 call 的边）、`pass-manager.md`、`optimizer-architecture.md` §6.2（IPO pass 作为模块 pass 的决定）、`ir-extensions-roadmap.md` §3.3（IR 层属性存储，本设计与之一体） |
> | 被依赖 | `docs/llvm_comparison/opt/ipo/function-inlining.md`、`docs/llvm_comparison/opt/ipo/function-attributes-inference.md`、`docs/llvm_comparison/opt/ipo/global-variable-optimization-globalopt.md`、`docs/llvm_comparison/opt/deadcode/dead-store-elimination-dse.md`、`docs/llvm_comparison/opt/loop/loop-idiom-recognition.md`、`docs/llvm_comparison/opt/redundancy/memcpy-optimization-memcpyopt.md` |
> | 优先级 | P1 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 它回答什么问题

| 问题 | 设施 | 消费者 |
|---|---|---|
| 模块里谁调用了谁？递归圈在哪？ | `CallGraph`（模块分析）+ `SCCIterator`（Tarjan，逆后序） | 内联（自底向上：叶 SCC 先做）、function-attrs（自底向上传播内存效果）、GlobalOpt、DeadArgElim、ArgPromotion |
| 这个函数会返回吗？只读内存吗？ | `FunctionAttr`（`kNoReturn`、`kReadNone`、`kReadOnly`…） | 内联后的死代码删除（`noreturn` 调用之后的块不可达）、DSE 精度（`readonly` 的 call 不是障碍）、LICM 提升判定 |
| 这个 `call` 读写哪些内存？ | 函数级 `MemoryEffects` 三档 + `ArgMemOnly`，call 指令层的 ModRef 查询 | DSE、MemCpyOpt、EarlyCSE/GVN 的跨 call 冗余消除、LICM |
| `memset(p, 0, n)` 是什么？ | `TargetLibraryInfo` 等价物：名字 → `LibFunc` 行为表 | LoopIdiom（循环 → `memset/memcpy` 调用）、MemCpyOpt、DSE（`memset` 杀死前面的 store）、InstSimplify（`strlen` 常量折叠，远期） |
| `-Os`/`-Oz` 传给 pass | 函数属性 `optsize`/`minsize`（级别即属性） | 全部尺寸敏感 pass（`optimizer-architecture.md` §6.5） |

### 1.2 核心原理与复杂度

- 调用图是 `Function*` 上的有向多重图：边 = 直接 `call` 指令（被调方是 `@f` 形式的
  函数引用）；间接调用（函数指针）汇入**虚拟的外部节点**（保守：可能指向任意函数）。
- SCC 用 Tarjan 算法一次 DFS 求出，输出**逆拓扑序**（被调用者先于调用者）——这正是
  "自底向上 IPO"需要的顺序；LLVM 的 `scc_iterator`（`llvm/include/llvm/ADT/SCCIterator.h`）
  同一算法。
- 属性是 `uint32_t` 位掩码 + 少数带参属性（`kDereferenceable(n)`、`kAlign(n)`），
  打印为 LLVM 文本属性组，供 `opt`/`clang` 差分与 Verifier 使用。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 CallGraph（`llvm/include/llvm/Analysis/CallGraph.h`、`llvm/lib/Analysis/CallGraph.cpp`）

- 模块级数据结构：`CallGraph { FunctionMap, CallsExternalNode }`（:87）；节点
  `CallGraphNode`（:162），边表 `CallRecord = std::pair<std::optional<WeakTrackingVH>,
  CallGraphNode*>`（:174，`optional` 的值是 call 指令，null 表示"地址被取"型边）。
- **两个虚拟节点**：`getCallsExternalNode()`(:129)——所有"调用外部（无函数体的）函数 /
  无法解析的间接调用"汇入它；地址被取的函数也由地址边进入图（:82 注释：图对
  "any function without internal linkage or that has its address taken" 一律保守）。
- `getOrInsertFunction`(:148)、`print`(:94)。旧 PM 的遍历器是
  `CallGraphSCCPass`（`CallGraphSCCPass.h`，`llvm/lib/Analysis/CallGraphSCCPass.cpp:649`
  的 `getAnalysisUsage` 声明依赖 CallGraph），23.x 仍存在（头文件 raw GET 200 核实），
  但新 PM 一律走 LazyCallGraph。

### 2.2 LazyCallGraph 与 CallGraphUpdater（`llvm/include/llvm/Analysis/LazyCallGraph.h`、`llvm/lib/Analysis/LazyCallGraph.cpp`、`llvm/include/llvm/Transforms/Utils/CallGraphUpdater.h`）

- `LazyCallGraph`(:109) 区分 **call 边**（直接调用，可内联）与 **ref 边**（仅引用地址，
  如存进函数指针表）；SCC（`class SCC`）与 `RefSCC` 分层；增量更新 API
  （`insertEdge`/`removeEdge`…）保证内联等 pass 改图时**不重算全图**（:98 注释明确
  "still requires updates to remain valid after optimizations"）。这是新 PM CGSCC 层
  （`cgscc(inline, function-attrs …)`）的地基。
- `CallGraphUpdater`（`CallGraphUpdater.cpp:10` 注释："interfaces used to manipulate a call
  graph, regardless if it is a 'old style' CallGraph or a 'new style' LazyCallGraph"）：
  pass 增删 call/函数时的统一更新入口，屏蔽两代调用图差异。

### 2.3 属性（`llvm/include/llvm/IR/Attributes.h`、`llvm/lib/IR/Attributes.cpp`、`llvm/include/llvm/IR/Function.h`）

- `Attribute::AttrKind` 枚举（数十个），`AttributeList` 挂在函数上（`Function.h:328`
  `getAttributes`，:331 `setAttributes`），按"返回值/参数 0..n/函数"三段索引。
- 便捷判定：`hasFnAttribute(Kind)`(:400)、`doesNotAccessMemory()`(:538)、
  `onlyReadsMemory()`(:542)、`doesNotThrow()`(:576，即 `nounwind`)。
- 23.x 文本格式（实测，`/tmp/optdoc/ir/ternary.scfg.ll`）：

```llvm
declare i32 @llvm.smin.i32(i32, i32) #0

attributes #0 = { nocallback nocreateundeforpoison nofree nosync nounwind speculatable willreturn memory(none) }
```

### 2.4 内存效果（`llvm/include/llvm/Support/ModRef.h`）

- `ModRefInfo { NoModRef, Ref, Mod, ModRef }`（:28）；
  `IRMemLocation { ArgMem, InaccessibleMem, ErrnoMem, Other, TargetMem0.. }`（:60）；
  `MemoryEffectsBase<LocationEnum>`(:78) 按位置存 ModRef，工厂 `readOnly()`(:133)、
  `writeOnly()`(:138)；判定 `doesNotAccessMemory()`(:246)、`onlyReadsMemory()`(:249)。
- 函数属性 `memory(none)` / `memory(read)` / `memory(argmem: read)` 是这套结构的文本形式
  （23.x 起取代旧的 `readnone`/`readonly`/`argmemonly` 单独属性，同时保留旧拼写为别名）。
- `TargetLibraryInfo`（`llvm/include/llvm/Analysis/TargetLibraryInfo.h`）：`LibFunc` 枚举 +
  `getLibFunc(StringRef, LibFunc&)`(:132)；`-fno-builtin` 落在函数属性 `no-builtins`
  （`TargetLibraryInfo.h:285` 的 `hasFnAttribute("no-builtins")` 读取）。

### 2.5 FunctionAttrs（`llvm/lib/Transforms/IPO/FunctionAttrs.cpp`，消费者参照）

- 在 CGSCC 的 SCC 上推断内存属性：`addMemoryAttrs`(:274)、SCC 集合类型 `SCCNodeSet`(:125)；
  递归函数的 call 先假定访问自身 SCC（:212-219）再迭代收敛。
- 注册名：`function-attrs`（CGSCC pass，`PassRegistry.def:348`）、
  `rpo-function-attrs`（模块 pass，:167）、`inferattrs`（`InferFunctionAttrsPass`，
  从 TLI 表直接置属性）。观测 pass：`print-callgraph`(:144)、`dot-callgraph`(:81)、
  `print-callgraph-sccs`(:145)、`view-callgraph`(:190)。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已核实）：

| 现有 | 位置 | 角色 |
|---|---|---|
| `Function`（linkage、`IsUsed`、参数、块） | `include/bcc/ir/function.hh:15-68`（linkage 继承自 `GlobalValue`，`value.hh:211-238`；`is_used_` :67） | 调用图节点 |
| `CallInst::GetCallee/GetNumArgs/GetFunctionType` | `include/bcc/ir/instruction.hh:359-380` | 边的来源；间接调用可由 `GetCallee()` 是否为 `Function` 判定 |
| 函数指针调用的真实形态（`call i32 %0(i32 %1, i32 %2)`） | 实测 `/tmp/optdoc/ir/fptr.o0.ll`（`bcc-cc1 -emit-ir fptr.c`） | 间接边测试样例 |
| linkage：`static` → `internal` | `src/codegen/codegen_module.cc:37-39` | interposition 取舍的依据（§3.5） |
| `Module::GetFunction(name)`（线性扫描）、`GetFunctions()` | `include/bcc/ir/module.hh:47-52,66-69` | 构建调用图时的名字表（自建哈希避免 O(n²)） |
| AST：`FunctionDecl::IsInline()`/`IsNoreturn()` | `include/bcc/ast/decl.hh:208-209` | `noreturn` 属性的前端来源 |
| `_Noreturn` 解析（`TokenKind::kNoreturn` → `DeclSpec::SetNoreturn` → Sema 传入 FunctionDecl） | `src/parse/parse_decl.cc:66,153-154`、`include/bcc/sema/decl_spec.hh:63,80,116`、`src/sema/sema_decl.cc:114` | 同上 |
| `noreturn` 宏（`stdnoreturn.h`） | `lib/Headers/stdnoreturn.h`（`#define noreturn _Noreturn`） | 同上 |

**现状缺口（这些事实驱动本设计）**：

| 缺口 | 证据 |
|---|---|
| IR `Function` 无任何属性 | `function.hh:15-68` 只有 linkage 与 `is_used_`；`optimizer-architecture.md` §3.2 F17 |
| codegen 从不读 `IsNoreturn()`/`IsInline()` | `src/codegen/codegen_module.cc:31-43` 只设置 linkage；`src/codegen/` 全目录 grep 无 `IsNoreturn` |
| 实测：`_Noreturn` 函数的调用点与普通 call 无异 | `/tmp/optdoc/ir/noret.o0.ll`：`call void @die()` 后照常 `br label %if.end`，无 `unreachable` |
| AST `restrict`/`volatile`/`atomic` 限定符保留但 codegen 零消费 | `include/bcc/ast/type.hh:24`（`kRestrict = 0x4`）、:33（`HasRestrict()`）、:32/:34（`HasVolatile`/`HasAtomic`）；`src/codegen/`、`include/bcc/codegen/`、`src/ir/`、`include/bcc/ir/` grep 无任何引用 |
| IRPrinter 不打印属性 | `src/ir/ir_printer.cc:117-141`（define 头只有 linkage+签名）、:143-156（declare 同） |

### 3.2 调用图设计（`bcc::opt::CallGraph`）

| 方面 | LLVM（CallGraph / LazyCallGraph） | bcc | 理由 |
|---|---|---|---|
| 图形态 | `CallGraph`（全量）或 `LazyCallGraph`（惰性 + call/ref 边区分 + 增量更新） | **全量 `CallGraph`，不实现惰性版本** | bcc 单模块、函数数少（差分语料与 sqlite 级文件在百函数量级），全图构建一次 < 1ms；增量更新 API（LazyCallGraph 的 `insertEdge` 系列 + `RefSCC`）是整个新 PM CGSCC 层中最复杂的部件，没有对应收益 |
| call/ref 边 | 两类边分开，ref 边不参与内联决策 | 只有一类边；**间接调用一律汇入外部虚拟节点**（保守：可能调用任意同类型函数或全部函数） | bcc 无 devirt pass；`CallGraphNode::CallRecord` 的 `optional` 区分用不上。将来做 devirtualization 时再引入 ref 边 |
| 边的存储 | `CallRecord{WeakTrackingVH call 指令, node}` | `std::vector<CallEdge{const ir::CallInst* site, ir::Function* callee}>`（callee 为 null 表示外部/间接） | bcc 无 WeakVH 机制，用 `CallGraphUpdater` 等价物维护（§3.6） |
| SCC | `scc_iterator`（Tarjan）+ LazyCallGraph::SCC | 同一 Tarjan，输出逆后序 SCC 列表 | 算法成熟，实现约 60 行 |
| 失效 | 新 PM：pass 返回的 `PreservedAnalyses` + 显式 update | 模块分析：`Invalidate` 在**任何** call 增删、函数增删、函数名变化后整体作废（`optimizer-architecture.md` §5.2 的保留集约定；IPO pass 改完调用图返回不保留 `CallGraphAnalysis`） | 全量重建便宜，不做增量 |

**统一的 IPO 迭代骨架**（落实 `optimizer-architecture.md` §6.2 "bcc: 模块级 pass，
内部按调用图 SCC 逆后序迭代"的决定）：

```cpp
// 对模块内每个定义函数所属的 SCC，按"被调用者先于调用者"的逆拓扑序执行 callback。
// 返回“是否发生了任何改变”——由 callback 聚合。
template <typename Cb>
bool ForEachSCCInPostOrder(ir::Module& m, const CallGraph& cg, Cb&& callback) {
  bool changed = false;
  for (const CallGraph::Scc& scc : cg.SccsInPostOrder())   // 逆后序（叶在前）
    changed |= callback(scc);                               // scc: span<ir::Function*>
  return changed;
}
```

递归 SCC（含 `f` 调 `g`、`g` 调 `f` 或自递归 `@factorial`）作为**一个**单元交给
callback——与 LLVM 的 CGSCC 语义一致；function-attrs 类的属性推断在 SCC 内迭代到
不动点（§2.5 的 `addMemoryAttrs` 做法）。

### 3.3 函数与参数属性（与 `ir-extensions-roadmap.md` §3.3 一体）

属性存储属 `bcc_ir`（`include/bcc/ir/attributes.hh`，新增）；本节定义**语义与填充规则**，
数据结构见 §4。

**函数属性**（`FunctionAttr` 位掩码，§4.1）：

| 属性 | 来源 | 说明 |
|---|---|---|
| `kNoReturn` | codegen：`FunctionDecl::IsNoreturn()`（`decl.hh:209`） | C11 `_Noreturn`；同时驱动调用点后插入 `unreachable`（可选，随 `docs/llvm_comparison/opt/ipo/function-attributes-inference.md`） |
| `kReadNone` / `kReadOnly` | 推断（`function-attributes-inference.md`）：无 store/无全局 load 的函数 | 打印为 `memory(none)` / `memory(read)`（§3.4） |
| `kNoUnwind` | **天然成立**：C 无异常，bcc 的每条 `call` 都不可能"抛出" | codegen 对所有定义与声明统一置位；打印为 `nounwind`（与 LLVM 对 C 函数的处理一致） |
| `kNoInline` / `kAlwaysInline` | `kAlwaysInline` **不由 C `inline` 触发**——C 的 `inline` 只是链接性提示（C11 6.7.4），Clang 也只在 `__attribute__((always_inline))` 时置位；bcc 前端无 attribute 语法（实测 `__attribute__((noreturn))` 报语法错误），所以本期两者都只能来自 `-Xopt` 开关或推断 pass | `docs/llvm_comparison/opt/ipo/function-inlining.md` 的阈值输入 |
| `kOptSize` / `kMinSize` | 驱动：`-Os` → `optsize`、`-Oz` → `optsize minsize`，置在每个函数上（`optimizer-architecture.md` §6.5：属性落地前的过渡用 `PipelineOptions::size_level`） | 级别即属性 |
| `kCold` | 远期（调用点分析） | — |
| `kNoBuiltins` | `-fno-builtin` → 模块内所有函数置位 | 关闭 §3.5 的 LibFunc 表 |

**参数属性**（`ParamAttr` 位掩码 + 两个带值项）：

| 属性 | 来源 | 说明 |
|---|---|---|
| `kNonNull` | 推断（比较过非 null / dereferenceable） | 前端无 `__attribute__((nonnull))` 语法 |
| `kNoAlias` | C 的 `restrict`：AST 已保留限定符（`ast/type.hh:24,33`）但 codegen 不读。**设计**：codegen 在 `EmitFunction` 时读 `ParmVarDecl` 的限定符，对 `T * restrict p` 参数置 `noalias`。**注意**：restrict 是对"基于该指针的访问"的承诺，语义比 noalias 弱化版更复杂（C11 6.7.3.1），首期只对"参数经 deref 后编译器改写访问次序"的消费者（LICM/LoadsOpt）开放，DSE 使用前需专项差分（红线 R6 的解除以差分语料为准） |
| `kDereferenceable(n)` | 推断（参数在某条路径上必然被解引用且大小 ≥ n） | 远期 |
| `kAlign(n)` | codegen 已知对齐（`Ast().GetTypeAlign`） | 与 alloca 的 align 一致 |
| `kNoCapture` | 推断（参数地址从未逃逸出函数） | ArgPromotion、`nocapture` |

**打印格式**（LLVM 文本兼容，扩展 `ir_printer.cc:117-141`）：定义带属性组
`#0`，声明内联属性（`nounwind`/`memory(read)` 这类可内联的也放进组，与 LLVM 的
`declare … #0` 一致）：

```llvm
define i32 @f(i32 noundef %x) #0 {
…
}

; Function Attrs: noreturn nounwind
declare void @die() #1

attributes #0 = { nounwind memory(read) }
attributes #1 = { noreturn nounwind }
```

目标标注：以上是**目标格式**；bcc 当前打印 `define i32 @f(i32 %x) {`（无属性、参数无
`noundef`，实测见 `/tmp/optdoc/samples/attr2.c` 的输出）。

### 3.4 内存效果模型（`MemoryEffects` 简化）

LLVM 的 `IRMemLocation` 四位置 + `ModRefInfo` 位（§2.4）在 bcc 简化为先两维：

```text
函数级三档（全覆盖 2×2 的 Mod/Ref 组合）：
  ReadNone   = memory(none)        —— 既不读也不写
  ReadOnly   = memory(read)        —— 只读（任意内存）
  ReadWrite  = （无属性）           —— 默认
再加一维：
  ArgMemOnly = memory(argmem: read/write) 的近似 —— 只经参数指针访问
```

选择"先做粗三档"的理由：LLVM 23 的 `memory(...)` 文本可以精确到 `argmem: read`，
但 bcc 的首批消费者（DSE 的 call 障碍判定、LICM 的提升判定、内联死代码）只需要
"这个 call 会不会动我看的那块内存"的三级答案；`ArgMemOnly` 单独一维已能支撑
MemCpyOpt 对 `memcpy` 的特殊处理。精确到 4×4 矩阵留给 `function-attributes-inference.md`
的后续迭代。call 指令层的查询接口见 §4.3 `ModRefBetween`（两个 call 之间是否存在
内存依赖的保守判定，供 DSE/MemCpyOpt 使用）。

### 3.5 库函数知识与 interposition 取舍

**`LibFunc` 最小表**（`bcc::opt::TargetLibraryInfo`，`-fno-builtin` 或属性 `nobuiltin`
时全部关闭）：

| LibFunc | 属性 | 消费者 |
|---|---|---|
| `memset(ptr, i32, size_t)` | `nounwind memory(argmem: write)`；返回第一个参数 | LoopIdiom（生成调用）、DSE（杀死被覆盖 store） |
| `memcpy(ptr, ptr, size_t)` | `nounwind memory(argmem: readwrite)`；`arg1`↔`arg0` `noalias` 视情况（`restrict` 版本为真，C 标准语义） | LoopIdiom、MemCpyOpt、DSE |
| `memmove(ptr, ptr, size_t)` | `nounwind memory(argmem: readwrite)` | MemCpyOpt（`load+store` 对合并） |
| `memcmp(ptr, ptr, size_t)` | `nounwind memory(argmem: read)`；`range(0, 2)`（返回值域，远期） | ExpandMemCmp（不做，仅记录） |
| `strlen(ptr)` | `nounwind memory(argmem: read)`；`nofree` | InstSimplify 常量折叠（远期） |

说明：bcc 的聚合拷贝是整体 `load/store`（F21），不是 `memcpy` intrinsic——所以
LoopIdiom 需要把"大块整体 load/store 循环"改写成 **直接 `call @memcpy`**（模块内按需
`declare`，见 `ir-extensions-roadmap.md` §3.6 的取舍 (b)）；表内条目只在 call 的被调名
与 C 库签名匹配且**链接性为外部**时生效。

**interposition 取舍**：bcc 非 LTO、单模块。对 **internal linkage**（`static` 函数与
static local，`codegen_module.cc:37-39`）函数，属性可以任意加、调用点可以任意改写——
链接器不可能插入替代实现。对**外部可见**的定义与声明，保守规则：
1. `noreturn`（来自源码 `_Noreturn`）可信——语义由源程序承诺，与 interposition 无关；
2. `nounwind` 对 C 全体成立（无异常机制）；
3. `readnone`/`readonly`/`nocapture` 等只由 `function-attributes-inference.md` 对
   internal 函数推断，或对**名字精确匹配 LibFunc 表**的外部声明设置（表是 ABI 承诺，
   用户用 `-fno-builtin` 或 `nobuiltin` 属性关闭）；
4. 对外部可见的非 libcall 函数不推断内存属性（链接器可替换为读写全局的实现）。

### 3.6 CallGraphUpdater 等价物

pass 增删 call/函数后同步调用图的最小接口（全量重建策略下的责任只是"让缓存失效"）：

```cpp
class CallGraphUpdater {          // 对应 llvm::CallGraphUpdater 的最小子集
 public:
  CallGraphUpdater(ModuleAnalysisManager& mam, ir::Module& m);
  /// 删除一个 call（必须已 UseEmpty）；内部置 dirty_。
  void RemoveCall(ir::CallInst* call);
  /// 记录新 call（已插入块）；内部置 dirty_。
  void RegisterNewCall(const ir::CallInst* call);
  /// 删除函数（调用点已清空）；从图中摘除节点并置 dirty_。
  void RemoveFunction(ir::Function* f);
  /// pass 结束时调用：dirty_ 则让 MAM 失效 CallGraphAnalysis。
  void Finalize();
};
```

与 LLVM 的差异：LLVM 版本要同时维护 CallGraph 与 LazyCallGraph 并做增量边更新；
bcc 版只做"标脏 + 失效"，重建交给下次 `GetResult<CallGraphAnalysis>`。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/ir/attributes.hh`（新增；属 `bcc_ir`，无新依赖）

```cpp
#pragma once
#include <cstdint>
#include <optional>
#include <string>

namespace bcc::ir {

/// Function-level attributes (llvm Attribute::AttrKind 的 bcc 子集)。
enum class FunctionAttr : uint32_t {
  kNone          = 0,
  kNoReturn      = 1u << 0,   ///< noreturn
  kReadNone      = 1u << 1,   ///< memory(none)
  kReadOnly      = 1u << 2,   ///< memory(read)
  kNoUnwind      = 1u << 3,   ///< nounwind（C 无异常：codegen 对所有函数置位）
  kNoInline      = 1u << 4,   ///< noinline
  kAlwaysInline  = 1u << 5,   ///< alwaysinline（C inline 不触发它）
  kOptSize       = 1u << 6,   ///< optsize（-Os）
  kMinSize       = 1u << 7,   ///< minsize（-Oz）
  kCold          = 1u << 8,   ///< cold
  kNoBuiltins    = 1u << 9,   ///< nobuiltin（-fno-builtin）
  kNoRecurse     = 1u << 10,  ///< norecurse（SCC 分析结果）
};

/// Parameter attributes（llvm ArgAttributes 的 bcc 子集）。
struct ParamAttr {
  enum Bits : uint32_t {
    kNone            = 0,
    kNonNull         = 1u << 0,   ///< nonnull
    kNoAlias         = 1u << 1,   ///< noalias（C restrict 的落点）
    kNoCapture       = 1u << 2,   ///< nocapture
    kNoundef         = 1u << 3,   ///< noundef（首期只由推断置位）
  };
  uint32_t bits = kNone;
  std::optional<uint64_t> dereferenceable;   ///< dereferenceable(n)
  std::optional<uint64_t> align;             ///< align n

  bool Has(uint32_t b) const noexcept { return bits & b; }
  void Add(uint32_t b) noexcept { bits |= b; }
};

/// 保存于 ir::Function（§4.2）。可打印为 LLVM 属性组（ir_printer.cc 扩展）。
class FunctionAttributes {
 public:
  uint32_t fn_bits = 0;                       // FunctionAttr 组合
  std::vector<ParamAttr> params;              // 按参数序号；声明可少于参数数

  bool Has(FunctionAttr a) const noexcept { return fn_bits & uint32_t(a); }
  void Add(FunctionAttr a) noexcept { fn_bits |= uint32_t(a); }
  void Remove(FunctionAttr a) noexcept { fn_bits &= ~uint32_t(a); }
  ParamAttr& GetOrAddParam(unsigned i);

  /// 与 LLVM MemoryEffects 简化三档对应的查询。
  bool DoesNotAccessMemory() const noexcept { return Has(FunctionAttr::kReadNone); }
  bool OnlyReadsMemory() const noexcept {
    return Has(FunctionAttr::kReadNone) || Has(FunctionAttr::kReadOnly);
  }
  bool MayReturn() const noexcept { return !Has(FunctionAttr::kNoReturn); }
};

}  // namespace bcc::ir
```

### 4.2 `include/bcc/ir/function.hh`（修改）

```cpp
#include "bcc/ir/attributes.hh"

class Function final : public GlobalValue {
 public:
  // …现有成员不变（function.hh:17-57）…

  /// 属性（F17 的解除）。codegen 填 noreturn/nounwind；驱动填 optsize/minsize；
  /// 推断 pass 填其余。
  const FunctionAttributes& GetAttributes() const noexcept { return attrs_; }
  FunctionAttributes& GetAttributes() noexcept { return attrs_; }

 private:
  FunctionAttributes attrs_;     // 新增成员
};
```

### 4.3 `include/bcc/opt/analysis/call_graph.hh`（新增）

```cpp
#pragma once
#include <map>
#include <string>
#include <vector>

#include "bcc/ir/module.hh"

namespace bcc::opt {

/// One strongly-connected component (a single recursive function is an SCC
/// of size 1).
using Scc = std::vector<ir::Function*>;

class CallGraphResult {
 public:
  /// 逆拓扑序（叶 SCC 在前）的全部 SCC。外部/间接调用不构成节点。
  const std::vector<Scc>& SccsInPostOrder() const noexcept { return sccs_; }
  /// f 直接调用的函数（不含间接）；顺迭代序。
  const std::vector<ir::Function*>& CallersOf(ir::Function* f) const;   // 调用 f 的
  const std::vector<ir::Function*>& CalleesOf(ir::Function* f) const;
  /// f 的所有 call 点（pass 遍历用，免重扫 IR）。
  const std::vector<const ir::CallInst*>& CallSitesOf(ir::Function* f) const;
  /// 间接调用/外部调用的保守目标集合：全部取址函数 + 外部声明。
  std::vector<ir::Function*> IndirectCalleeCandidates() const;

  /// 名称 → 函数（Module::GetFunction 是线性扫描，module.hh:47-52，这里自建表）。
  ir::Function* FindFunction(std::string_view name) const;

  bool Invalidate(ir::Module& m, const PreservedAnalyses& pa);

 private:
  friend class CallGraphAnalysis;
  std::vector<Scc> sccs_;
  std::map<ir::Function*, std::vector<ir::Function*>> callers_, callees_;
  std::map<ir::Function*, std::vector<const ir::CallInst*>> sites_;
  std::map<std::string_view, ir::Function*> by_name_;
  bool has_indirect_calls_ = false;   // 有取址/间接调用时 IndirectCalleeCandidates 有效
};

struct CallGraphAnalysis {
  using Result = CallGraphResult;
  Result Run(ir::Module& m, ModuleAnalysisManager& mam);
};

/// 打印调用图 / SCC（LLVM：print-callgraph、print-callgraph-sccs、dot-callgraph）。
struct CallGraphPrinterPass {
  static constexpr std::string_view kName = "print-callgraph";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(ir::Module& m, ModuleAnalysisManager& mam);
};
struct CallGraphSCCsPrinterPass {
  static constexpr std::string_view kName = "print-callgraph-sccs";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(ir::Module& m, ModuleAnalysisManager& mam);
};

/// §3.6：pass 增删 call/函数后的同步接口。
class CallGraphUpdater { … };   // 见 §3.6 定义

}  // namespace bcc::opt
```

调用点 ModRef 查询（供 DSE/MemCpyOpt，配合 §3.4 的三档模型）：

```cpp
// 两个 call 之间是否存在必须保持顺序的内存依赖（保守：unknown callee → ModRef all）。
enum class CallModRef { kNoModRef, kReadOnly, kWriteOnly, kReadWrite };
CallModRef GetCallModRef(const ir::CallInst* c, const TargetLibraryInfo& tli);
bool MayReadWriteOverlapping(const ir::CallInst* a, const ir::CallInst* b,
                             const CallGraphResult& cg,
                             const TargetLibraryInfo& tli);
```

### 4.4 `include/bcc/opt/analysis/target_library_info.hh`（新增）

```cpp
#pragma once
namespace bcc::opt {

enum class LibFunc : uint8_t {
  kUnknown, kMemset, kMemcpy, kMemmove, kMemcmp, kStrlen,
};

struct TargetLibraryInfoResult {
  /// 名字精确匹配且非 kNoBuiltins 时返回对应条目。
  LibFunc GetLibFunc(const ir::Function& f) const;
  LibFunc GetLibFunc(std::string_view name) const;
  /// 该 LibFunc 的内存效果（§3.5 表）与已知返回值属性。
  CallModRef GetModRef(LibFunc lf) const;
  bool Invalidate(ir::Module&, const PreservedAnalyses&) { return false; }  // 无状态
};

struct TargetLibraryInfo {    // 分析本体；-fno-builtin 从 PipelineOptions 读取
  using Result = TargetLibraryInfoResult;
  Result Run(ir::Module& m, ModuleAnalysisManager& mam);
};

}  // namespace bcc::opt
```

### 4.5 所有权、生命周期、模块依赖与调用关系

- `CallGraphResult`/`TargetLibraryInfoResult` 由 `ModuleAnalysisManager` 持有；
  内部全是 IR 指针，函数删除必须经 `CallGraphUpdater::RemoveFunction`（先失效再重建）。
- `FunctionAttributes` 值成员随 `ir::Function` 存活，无所有权问题。
- 库依赖：`bcc_ir` 新增 `attributes.cc`（仅打印辅助，可头文件内联）；
  `bcc_opt` 新增 `analysis/call_graph.cc`、`analysis/target_library_info.cc`。
- 调用关系：IPO pass（inline/function-attrs/globalopt…）→
  `mam.GetResult<CallGraphAnalysis>(m)` → `ForEachSCCInPostOrder`；
  DSE/LICM/MemCpyOpt → `fam`/`mam` 的 `TargetLibraryInfo` + `GetCallModRef`。

### 4.6 关键 API 使用示例

```cpp
// function-attrs 式的自底向上内存属性推断（docs/llvm_comparison/opt/ipo/function-attributes-inference.md）
PreservedAnalyses FunctionAttrsPass::Run(ir::Module& m, ModuleAnalysisManager& mam) {
  const auto& cg = mam.GetResult<CallGraphAnalysis>(m);
  bool changed = ForEachSCCInPostOrder(m, cg, [&](const Scc& scc) {
    return InferMemoryAttrsForScc(scc, cg);   // SCC 内迭代到不动点（§2.5 做法）
  });
  return changed ? PreservedAnalyses::None() : PreservedAnalyses::All();
}
```

```cpp
// 内联：叶 SCC 中的小函数先内联（docs/llvm_comparison/opt/ipo/function-inlining.md）
ForEachSCCInPostOrder(m, cg, [&](const Scc& scc) {
  if (scc.size() == 1 && !cg.CallersOf(scc[0]).empty()) InlineIntoAllCallers(scc[0]);
  return true;
});
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/ir/attributes.hh` | 新增 | `FunctionAttr`、`ParamAttr`、`FunctionAttributes` | F17/R6 的 IR 层落点（与 `ir-extensions-roadmap.md` §3.3/§4 共用） |
| `include/bcc/ir/function.hh` | 修改 | `Function` 增加 `attrs_` 与访问器 | §4.2 |
| `src/ir/ir_printer.cc` | 修改 | `PrintFunctionDefinition`/`PrintFunctionDeclaration` 打印属性组与参数属性；新增 `#0 = { … }` 组收集 | §3.3 打印格式 |
| `src/codegen/codegen_module.cc` | 修改 | `GetOrCreateFunction` 从 `fd->IsNoreturn()` 置 `kNoReturn`；统一置 `kNoUnwind` | §3.3 |
| `src/codegen/codegen_function.cc` | 修改 | 参数限定符读取：`T * restrict` → `kNoAlias`（读 `ParmVarDecl` 类型的 `HasRestrict()`，`ast/type.hh:33`） | §3.3 |
| `tools/bcc_cc1.cc` / `bin/opt_driver.*` | 修改 | `-Os/-Oz` → 全函数 `optsize`/`minsize`；`-fno-builtin` → `kNoBuiltins` | §6 |
| `include/bcc/opt/analysis/call_graph.hh`、`src/opt/analysis/call_graph.cc` | 新增 | `CallGraphAnalysis`、`SCCIterator`、`ForEachSCCInPostOrder`、两个 print pass、`CallGraphUpdater` | §3.2/§4.3 |
| `include/bcc/opt/analysis/target_library_info.hh`、`src/opt/analysis/target_library_info.cc` | 新增 | `LibFunc` 表 | §3.5/§4.4 |
| `src/opt/pass_registry.cc` | 修改 | 注册 `print-callgraph`、`print-callgraph-sccs`、`dot-callgraph`（模块 pass） | §6 |
| `src/CMakeLists.txt` | 修改 | `bcc_ir` 加入 attributes（若拆 `.cc`）；`bcc_opt` 加入上述两个 `.cc` | 构建 |
| `tests/unittest/opt/call_graph_test.cc`、`function_attributes_test.cc`、`target_library_info_test.cc` | 新增 | §7 | 验证 |
| `tests/regression/opt/callgraph/*.c` + `*.check`、`tests/regression/opt/attrs/*.c` + `*.check` | 新增 | 回归 | §7 |
| `tests/CMakeLists.txt` | 修改 | 接入上述 target | — |

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

```sh
# 打印调用图与 SCC（PassRegistry.def:144/:145/:81）
opt -passes='print-callgraph' -disable-output x.ll
opt -passes='print-callgraph-sccs' -disable-output x.ll
opt -passes='dot-callgraph' -disable-output x.ll     # 生成 callgraph.dot

# 属性推断 pass（function-attrs 在 cgscc 容器内；rpo-function-attrs 是模块 pass）
opt -passes='cgscc(function-attrs)' -S x.ll
opt -passes='rpo-function-attrs' -S x.ll

# 关闭 libfunc 知识
clang -fno-builtin -O2 -c x.c       # 等价于给函数置 no-builtins 属性
```

### 6.2 与优化级别的关系

- `function-attrs`（推断）出现在 LLVM O2/O3 的 `cgscc(…)` 段；`inferattrs`（TLI 表
  置属性）在 O1 起的模块化简段就有。bcc：`kNoReturn`/`kNoUnwind` 由 codegen 恒置；
  推断随 `function-attributes-inference.md` 进 O2；`optsize`/`minsize` 见
  `optimizer-architecture.md` §6.5（`-Os`/`-Oz` = O2 管线 + 属性）。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 打印调用图 | `bcc-cc1 -emit-ir -passes='print-callgraph' x.c`（stderr） |
| 打印 SCC | `bcc-cc1 -emit-ir -passes='print-callgraph-sccs' x.c` |
| 图形输出 | `bcc-cc1 -emit-ir -passes='dot-callgraph' x.c`（写 callgraph.dot） |
| 关闭 libfunc 知识 | `bcc-cc1 -emit-ir -fno-builtin -O2 x.c` |
| 尺寸属性 | `bcc-cc1 -emit-ir -Os x.c`（全函数 `optsize`） |

本层属于"独立分析 + 独立 print pass"；`-fno-builtin` 是驱动选项（进
`DriverOptions`，映射为函数属性）。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 输入 | 预期 |
|---|---|---|---|
| 1 | 菱形调用 `main→a,b→c` | 4 函数 | SCC 均为单元素且逆后序为 `c, b, a, main` 型（叶在前） |
| 2 | 相互递归 `f↔g` | 2 函数 | 一个双元素 SCC；`norecurse` 不置位 |
| 3 | 自递归 `@fact` | 1 函数 | 单元素 SCC 含自身边；打印 SCC 大小 1 但标记 recursive |
| 4 | 函数指针调用 | `/tmp/optdoc/samples/fptr.c`（`call i32 %0(...)`） | `apply` 的边汇入外部集合；`IndirectCalleeCandidates` 含 `add`（取址经 typedef） |
| 5 | 调用外部声明 | `die()` 无体 | 边指向外部节点；不影响 SCC 计算 |
| 6 | 失效 | 假 pass 删一个 call、返回 `None()` | `CallGraphResult::Invalidate` 返回 true；重取重建 |
| 7 | `_Noreturn` 传递 | `/tmp/optdoc/samples/noret.c` | `@die` 定义带 `noreturn`；声明打印 `attributes #1 = { noreturn nounwind }` |
| 8 | `-Os` | `bcc-cc1 -Os` | 每个定义带 `optsize`；`-O0` 不带 |
| 9 | `restrict` 参数 | `void f(int * restrict a, int * restrict b)` | 两参数 `noalias`（codegen 改动后）；无 restrict 时不带 |
| 10 | `-fno-builtin` | 调 `memset` 的样例 | `GetLibFunc` 返回 `kUnknown`（函数属性 `nobuiltin`） |
| 11 | libcall 匹配 | 名为 `memcpy` 的用户函数（internal） | 不匹配表（internal 用户函数优先）——`GetLibFunc` 对定义内链函数返回 kUnknown |
| 12 | 负例：属性改变语义 | 假 pass 给外部函数加 `readonly` | Verifier/差分捕获——测试断言推断 pass 拒绝外部可见函数（§3.5 规则 4） |

### 7.2 单元测试代码与预期结果

```cpp
TEST_F(CallGraphTest, MutualRecursionIsOneScc) {
  Lower("int g(int); int f(int x) { return x ? g(x - 1) : 0; } "
        "int g(int x) { return x ? f(x - 1) : 1; } int main() { return f(3); }");
  auto& cg = MAM().GetResult<opt::CallGraphAnalysis>(module());
  const auto& sccs = cg.SccsInPostOrder();
  ASSERT_EQ(sccs.size(), 2u);                    // {f,g} 与 {main}
  EXPECT_EQ(sccs[0].size(), 2u);                 // 叶 SCC 是递归对
  opt::ForEachSCCInPostOrder(module(), cg, [&](const opt::Scc& s) {
    if (s.size() == 2u) seen_pair_ = true;
    return true;
  });
  EXPECT_TRUE(seen_pair_);
}
```

### 7.3 语义等价性验证

- 属性是**承诺**，写错即误优化：`-verify-each` 检查不了语义，靠 (a) 差分执行
  （`tests/differential/opt_diff_test.sh`，语料必含 restrict/递归/函数指针用例）、
  (b) §7.1 #12 的负例、(c) `function-attributes-inference.md` 的穷举（推断规则对小
  IR 形态枚举）。
- 打印格式用 LLVM 交叉验证：bcc 打印的带属性 IR 必须被 `llvm-as` 接受（回归 runner
  中对每个 `.check` 先 `llvm-as` 冒烟）。

### 7.4 测试文件路径与自动化集成

`tests/unittest/opt/{call_graph,function_attributes,target_library_info}_test.cc` 进
`bcc_opt_test`；`tests/regression/opt/{callgraph,attrs}/` 进 `bcc_opt_regression`。

---

## 8. 可观测性设计（Observability）

- **打印分析结果**：
  - `print-callgraph` 目标格式（LLVM `CallGraph::print` 的近似）：
    `CallGraph node for function: @main` + 缩进的 `-> calls function '@f'`，
    外部调用记 `-> calls external node`；
  - `print-callgraph-sccs`：`SCC #0 : @c, @b` 一行一个 SCC（逆后序编号）；
  - `dot-callgraph`：Graphviz digraph（节点 = 函数，外部节点标 `external`）。
- 统计：`STATISTIC(NumFunctions, "Number of call-graph nodes")`、
  `STATISTIC(NumSCCs, "Number of SCCs")`、`STATISTIC(NumRecursiveFunctions, …)`、
  `STATISTIC(NumIndirectCalls, "Number of indirect/external call edges")`、
  `STATISTIC(NumAttrsSet, "Number of attributes set by inference")`。
- 属性变化的观测随各消费者 pass（`-print-after=function-attrs` 可见属性组出现）；
  `-print-pipeline-passes` 不受影响（print-callgraph 是观测 pass，不进默认管线）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| T1 `attributes.hh` + `Function` 挂载 + printer 打印 | `ir-mutation-foundation.md`（不必：属性只增不改 use） | IR 层属性存储与打印 | §7.1 #7/#8；bcc 输出通过 `llvm-as` |
| T2 codegen 填 `noreturn`/`nounwind`、`restrict`→`noalias` | T1 | codegen 改动 | #7/#9；现有 codegen 单测（33 个 TEST_F，`tests/unittest/frontend/codegen_test.cc`）全绿 |
| T3 `CallGraphAnalysis`（建图 + Tarjan + 名字表） | `ir-mutation-foundation.md`（use 链枚举 call 点） | `call_graph.cc` | #1–#6 |
| T4 `ForEachSCCInPostOrder` + print passes | T3 | 骨架 + `print-callgraph(-sccs)`/`dot-callgraph` | 输出格式快照测试 |
| T5 `TargetLibraryInfo` 表 + `-fno-builtin` | T1 | `target_library_info.cc` | #10/#11 |
| T6 `CallGraphUpdater` + 驱动接线（`-Os/-Oz` 属性） | T3、`pipeline-builder-and-cli.md` | updater + `-Os` 端到端 | #6/#8 |
| T7 内存效果三档 + `GetCallModRef` | T5 | ModRef 查询 | 消费者（DSE/MemCpyOpt）文档验收 |

完成定义：§7.1 十二个用例全过；33 个现有 codegen 测试无回归；IPO 骨架能被
`docs/llvm_comparison/opt/ipo/*` 三份文档直接复用（它们各自的 §5 不再重复建图代码）。

# 管线构建与命令行（PassBuilder、文本管线语法、默认管线、选项注册与驱动集成）

> 定义“用户怎样描述要跑哪些优化、按什么顺序、用什么参数”，以及 `bcc-cc1` 如何接入优化器。
> 每个优化文档 §6 的 bcc 命令行都以本文档为准。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略） |
> | LLVM 参照 | `llvm/lib/Passes/PassBuilder.cpp`（`parsePipelineText` :2008、`parsePassPipeline` :2707、各 `parseXxxPass`）、`llvm/lib/Passes/PassBuilderPipelines.cpp`（`buildPerModuleDefaultPipeline` :1767、`buildModuleSimplificationPipeline` :1120、`buildInlinerPipeline` :970、`buildFunctionSimplificationPipeline` :627、`buildO1FunctionSimplificationPipeline` :492、`buildModuleOptimizationPipeline` :1515、`buildO0DefaultPipeline` :2410）、`llvm/lib/Passes/PassRegistry.def`、`llvm/include/llvm/Passes/PassBuilder.h`、`llvm/include/llvm/Support/CommandLine.h` |
> | 依赖 | `pass-manager.md`、全部具体 pass 的注册 |
> | 被依赖 | `observability.md`、驱动、全部优化文档的 §6 |
> | 优先级 | P0 |
> | 实现状态 | 未实现 |

---

## 1. 用途与原理（Overview）

### 1.1 三个入口

| 入口 | LLVM | bcc |
|---|---|---|
| 优化级别 | `opt -O2`、`clang -O2`（`-O<0..3>`；`-Os/-Oz` 在驱动层转为属性，见 `optimizer-architecture.md` §2.3） | `bcc-cc1 -emit-ir -O2`（另有 `-Os`/`-Oz`） |
| 文本管线 | `opt -passes='function(mem2reg,simplifycfg)'`、`-p=` 别名 | `bcc-cc1 -emit-ir -passes='function(mem2reg,simplifycfg)'`、`-p=` 别名 |
| 单项调节 | `opt -inline-threshold=1000`、`clang -mllvm -inline-threshold=1000` | `bcc-cc1 -emit-ir -O2 -Xopt -inline-threshold=1000` |

规则：给出 `-passes`/`-p` 时它**覆盖** `-O` 级别；两者都没有时等价于 `-O0`（不进入优化器）。

### 1.2 PassBuilder 的职责

1. 维护“文本名 → pass 工厂”的注册表（LLVM：`PassRegistry.def` + `PassBuilder::PassBuilder()` 里
   的注册 lambda）。
2. 把文本解析成嵌套的 `PipelineElement`，按名字构造各层的 `PassManager`。
3. 提供默认管线的**命名组成部分**（`buildModuleSimplificationPipeline` 等），使
   `default<O2>` 与自定义管线能复用同一段构建代码。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 文本管线语法（`PassBuilder.cpp:2008-2050`）

```
pipeline := element (',' element)*
element  := NAME [ '(' pipeline ')' ]          // 带 '(' 的是容器：function / loop / cgscc
NAME     := 注册名 [ '<' param (';' param)* '>' ]
```

- 分隔符只有 `,`、`(`、`)`；括号不平衡直接报错。
- **自动包裹**（`parsePassPipeline(ModulePassManager&, StringRef)`，:2707-2749）：若首元素不是
  模块 pass，则按其层级自动外包：函数 pass → `function(…)`，循环 pass → `function(loop(…))`，
  CGSCC pass → `cgscc(…)`。因此 `-passes=mem2reg,instcombine` 合法。
- 参数语法在 23.x 只有 `<a;b=c>`（以 `;` 分隔，见各 `parseXxxPass`，例如 :813、:1164）；
  老文档中的 `?a&b` 写法在 23.x 源码中已不存在。
- 容器自身的参数：`function<eager-inv;no-rerun>`（:779-795：`eager-inv` 积极失效分析、
  `no-rerun` 不重跑函数管线）；`loop-mssa` 容器要求并更新 MemorySSA。

### 2.2 注册表（`llvm/lib/Passes/PassRegistry.def`）

宏族：`MODULE_PASS`、`MODULE_PASS_WITH_PARAMS`、`MODULE_ANALYSIS`、`CGSCC_PASS(_WITH_PARAMS)`、
`FUNCTION_PASS(_WITH_PARAMS)`、`FUNCTION_ANALYSIS`、`FUNCTION_ALIAS_ANALYSIS`、
`LOOP_PASS(_WITH_PARAMS)`、`LOOP_ANALYSIS`、`LOOPNEST_PASS`、`MODULE_ALIAS_ANALYSIS`。
带参数的项给出“选项文本 → 构造函数”的 lambda 与一个 `parseXxxOptions` 函数。

### 2.3 默认管线的组成

`buildPerModuleDefaultPipeline(Level)`（:1767）= `buildModuleSimplificationPipeline` +
`buildModuleOptimizationPipeline`；函数化简管线 `buildFunctionSimplificationPipeline`（:627）
在 O1 时直接返回 `buildO1FunctionSimplificationPipeline`（:492）；内联管线
`buildInlinerPipeline`（:970）只存在于 O2/O3 的模块化简阶段。级别差异的实测结论见
`optimizer-architecture.md` §2.3 与 `docs/llvm_comparison/README.md` 附录 A。

### 2.4 选项（`llvm/include/llvm/Support/CommandLine.h`）

每个 pass 用 `cl::opt<T>` 定义自己的调节项（如 `InlineParameter` 的 `-inline-threshold`、
`LoopUnrollPass` 的 `-unroll-threshold`）；`opt` 直接解析它们；`clang -mllvm <x>` 把 `x`
原样转发给 LLVM 的命令行解析。没有“某优化属于哪个级别”的独立开关——**级别就是管线**，
单项调节只能改阈值或关掉某个 pass（`-disable-<pass>`、`-enable-xxx` 或 `opt -passes=` 重写）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

- `tools/bcc_cc1.cc:38-51`：`-ast-dump`、`-emit-ir`、`-fsyntax-only`、`-I<dir>` 的字符串比较；
  其余参数当输入文件。
- 没有选项解析库，没有 pass 注册表。

### 3.2 设计

```
bcc-cc1 参数
   ├─ 驱动选项（-O、-passes、-print-*、-time-passes、-stats、-pass-remarks*、-verify-each、-disable-<pass>）
   │     → opt::DriverOptions（bin/opt_driver.hh）
   └─ -Xopt <name>=<value>
         → opt::cl::Parse（include/bcc/opt/cl.hh：全局选项注册表）

opt::PassBuilder builder(pipeline_options);
builder.RegisterAnalyses(mam);                          // 代理分析 + PassInstrumentationAnalysis
ModulePassManager mpm = builder.BuildPipeline(text);    // text = -passes 或 "default<O2>"
mpm.Run(module, mam);
```

**与 LLVM 的差异**

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 注册表 | `.def` 宏由 `PassBuilder.cpp` 包含 | `src/opt/pass_registry.cc` 中手写的 `RegisterAllPasses(PassRegistry&)` | 不引入 `.def` 宏机制；一个文件即“已实现优化清单” |
| 容器层级 | function/cgscc/loop/loop-mssa/machine-function | `function(…)`、`loop(…)` | 无 CGSCC/MachineFunction 层 |
| 管线别名 | `default<O0..O3>`、`thinlto-pre-link`、`lto…` 等 | `default<O0|O1|O2|O3>` | 无 LTO |
| `-Os`/`-Oz` | 驱动转属性 | 同样转属性；属性落地前用 `size_level` 过渡（`optimizer-architecture.md` §6.5） | 见 `ir-extensions-roadmap.md` |
| 选项存储 | pass 内的 `cl::opt` 全局变量 | `opt::cl::BoolOpt/UnsignedOpt/IntOpt/StringOpt` 全局变量 | 同构，最小实现 |
| 未实现 pass | — | 注册表里没有 → 报错 `unknown pass 'xxx'`，不静默跳过 | 防止“以为优化跑了” |

### 3.3 文本管线语法（bcc 子集）

```
pipeline  := element (',' element)*
element   := NAME | container
container := ('function' | 'loop') [ '(' pipeline ')' ] | 'default' '<' ('O0'|'O1'|'O2'|'O3') '>'
NAME      := 注册名 [ '<' param (';' param)* '>' ]
保留名     : function, loop, default, verify, print, invalidate<all>
```

规则与示例：

| 输入 | 解析结果 |
|---|---|
| `mem2reg` | `function(mem2reg)`（自动包裹） |
| `mem2reg,simplifycfg,instcombine` | `function(mem2reg,simplifycfg,instcombine)` |
| `loop(licm)` | `function(loop(licm))` |
| `function(mem2reg,loop(licm,loop-rotate))` | 原样 |
| `function(mem2reg,globaldce)` | **错误**：`globaldce` 不是函数 pass |
| `default<O2>` | 默认 O2 管线 |
| `function(simplifycfg,no-such-pass)` | **错误**：`unknown pass 'no-such-pass'` |
| `function(mem2reg` | **错误**：括号不平衡 |
| `loop-unroll<O2>`、`simplifycfg<no-switch-to-lookup>` | 参数传给 pass 工厂；未知参数报错 |

### 3.4 关键伪代码

```cpp
// PassBuilder::BuildPipeline
bool PassBuilder::BuildPipeline(std::string_view text, ModulePassManager& mpm,
                                std::string& error) {
  std::string full = text;                                   // 自动包裹
  if (!IsModuleLevel(text)) full = WrapToModuleLevel(text);  // mem2reg → function(mem2reg)
  auto elems = ParsePipelineText(full);                      // §2.1 语法
  if (!elems) { error = "unbalanced parentheses"; return false; }
  // -disable-<pass>：在解析结果上剪枝
  PruneDisabled(elems);
  return ParseModulePassPipeline(mpm, *elems, error);        // 递归
}

// 默认级别：别名 → 构建函数
bool PassBuilder::ParseModulePass(ModulePassManager& mpm, const PipelineElement& e,
                                  std::string& error) {
  if (e.name == "default") {
    OptimizationLevel lvl = ParseLevel(e.params, error);     // "O2"
    mpm.AddPass(std::move(BuildPerModuleDefaultPipeline(lvl)));   // 需“拼接”支持
    return true;
  }
  if (e.name == "function") { … mpm.AddPass(MakeFunctionAdaptor(inner)); return true; }
  if (auto* factory = registry_.FindModulePass(e.name)) { mpm.AddPass(factory(e.params, opts_)); return true; }
  error = "unknown pass '" + e.name + "'";
  return false;
}
```

> 说明：`ModulePassManager` 需要 `AppendFrom(ModulePassManager&&)`，以便把一个构建好的子管线
> 拼进当前管线（对应于 LLVM 中 `MPM.addPass(buildXxxPipeline(...))` 把整个管线当作一个 pass）。

### 3.5 技术难点与风险

| 难点 | 说明 | 对策 |
|---|---|---|
| 层级校验 | 函数管线里写模块 pass | 解析期报错，而不是运行期 |
| 别名拼接 | `default<O2>` 之后还想追加 pass | `AppendFrom`；`-print-pipeline-passes` 输出展开后的完整文本 |
| 选项生命周期 | `cl::opt` 全局变量在静态初始化期注册 | 注册表用函数内静态 `std::map`（Meyers 单例），避免静态初始化顺序问题 |
| 测试隔离 | 全局选项在 gtest 间串扰 | 测试夹具在 `SetUp` 调 `opt::cl::ResetAll()` |
| `-disable-<pass>` 与必需 pass | `IsRequired() == true` 的 pass（`verify`）不可禁用 | 剪枝时跳过必需 pass |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/opt/pass_builder.hh`

```cpp
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "bcc/opt/pass_manager.hh"

namespace bcc::opt {

enum class OptimizationLevel : uint8_t { kO0, kO1, kO2, kO3 };

/// What the pipeline is tuned for (subset of llvm::PipelineTuningOptions).
struct PipelineOptions {
  OptimizationLevel level = OptimizationLevel::kO0;
  unsigned size_level = 0;            ///< 0 none, 1 = -Os, 2 = -Oz（过渡，见架构总览 §6.5）
  bool loop_unrolling = true;         ///< -Xopt -loop-unroll-enable=false
  bool merge_functions = false;       ///< -Xopt -merge-functions
  bool call_graph_profile = false;    ///< 预留
  bool hot_cold_split = true;         ///< -Xopt -hot-cold-split
  int inline_threshold = 225;         ///< LLVM -inline-threshold 默认 225
  bool jump_threading = true;
  bool gvn = true;
};

struct PipelineElement {
  std::string name;                                ///< 不含参数的注册名
  std::vector<std::string> params;                 ///< `<a;b=c>` 拆开后
  std::vector<PipelineElement> inner;              ///< `(...)` 的内容
};

/// 名字 → 工厂。参数数组来自 `<…>`。
class PassRegistry {
 public:
  using Params = const std::vector<std::string>&;
  using ModulePassFactory =
      std::function<void(ModulePassManager&, Params, const PipelineOptions&)>;
  using FunctionPassFactory =
      std::function<void(FunctionPassManager&, Params, const PipelineOptions&)>;
  using LoopPassFactory =
      std::function<void(LoopPassManager&, Params, const PipelineOptions&)>;

  void RegisterModulePass(std::string_view name, ModulePassFactory f);
  void RegisterFunctionPass(std::string_view name, FunctionPassFactory f);
  void RegisterLoopPass(std::string_view name, LoopPassFactory f);
  const ModulePassFactory* FindModulePass(std::string_view name) const;
  const FunctionPassFactory* FindFunctionPass(std::string_view name) const;
  const LoopPassFactory* FindLoopPass(std::string_view name) const;
  std::vector<std::string> AllPassNames() const;    ///< `-print-pipeline-passes`/帮助用

 private:
  std::map<std::string, ModulePassFactory, std::less<>> module_;
  std::map<std::string, FunctionPassFactory, std::less<>> function_;
  std::map<std::string, LoopPassFactory, std::less<>> loop_;
};

/// 由 src/opt/pass_registry.cc 实现：把每个已实现 pass 注册进来。
void RegisterAllPasses(PassRegistry& registry);

class PassBuilder {
 public:
  explicit PassBuilder(PipelineOptions options = {});

  /// 把文本解析并构造成模块管线。失败时 `error` 给出可读原因。
  bool BuildPipeline(std::string_view text, ModulePassManager& mpm,
                     std::string& error);
  /// 展开后的管线文本（-print-pipeline-passes）。
  std::string GetPipelineText() const;

  /// 注册分析（代理 + 插桩 + 模块级分析）。
  void RegisterAnalyses(ModuleAnalysisManager& mam) const;

  // 默认管线的组成部分（名字对应 LLVM PassBuilderPipelines.cpp 的同名函数）。
  ModulePassManager BuildPerModuleDefaultPipeline(OptimizationLevel level);
  ModulePassManager BuildModuleSimplificationPipeline(OptimizationLevel level);
  ModulePassManager BuildModuleOptimizationPipeline(OptimizationLevel level);
  ModulePassManager BuildInlinerPipeline(OptimizationLevel level);
  FunctionPassManager BuildFunctionSimplificationPipeline(OptimizationLevel level,
                                                          bool is_o1);
  ModulePassManager BuildO0DefaultPipeline(OptimizationLevel level);

  static std::optional<PipelineElement> ParsePipelineText(std::string_view text);
  /// 把 `default<O2>` / 别名 / 容器参数规范化。
  static bool ParseLevel(const std::vector<std::string>& params,
                         OptimizationLevel& level, std::string& error);

 private:
  PassRegistry registry_;
  PipelineOptions options_;
  std::string pipeline_text_;
  std::vector<std::string> disabled_;             ///< -disable-<pass>
};

}  // namespace bcc::opt
```

### 4.2 `include/bcc/opt/cl.hh`（选项注册表，对应 `llvm/Support/CommandLine.h` 的最小子集）

```cpp
namespace bcc::opt::cl {

class OptionBase {
 public:
  OptionBase(std::string name, std::string desc);
  virtual ~OptionBase() = default;
  const std::string& GetName() const { return name_; }
  const std::string& GetDescription() const { return desc_; }
  virtual bool ParseValue(std::string_view text) = 0;
  virtual std::string GetValueText() const = 0;
 private:
  std::string name_, desc_;
};

template <typename T>
class Opt final : public OptionBase {              // T ∈ {bool, unsigned, int, std::string}
 public:
  Opt(std::string name, std::string desc, T default_value);
  const T& operator*() const { return value_; }
  bool ParseValue(std::string_view text) override;
  std::string GetValueText() const override;
 private:
  T default_, value_;
};
using BoolOpt     = Opt<bool>;
using UnsignedOpt = Opt<unsigned>;
using IntOpt      = Opt<int>;
using StringOpt   = Opt<std::string>;

/// 解析 `-Xopt` 收集到的 `name=value`（`name` 可带前导 '-'）。
/// 未知名字返回 false 并写入 `error`。
bool Parse(const std::vector<std::string>& tokens, std::string& error);
void ResetAll();                                   ///< 测试隔离
void PrintHelp(std::ostream& os);                 ///< `-Xopt -help`
std::vector<OptionBase*> AllOptions();            ///< 统计/转储用

}  // namespace bcc::opt::cl
```

pass 中的用法（与 LLVM 的 `cl::opt` 位置一致——定义在 pass 的 `.cc` 文件里）：

```cpp
// src/opt/loop/loop_unroll.cc
static opt::cl::BoolOpt LoopUnrollEnable(
    "loop-unroll-enable", "Enable loop unrolling", true);
static opt::cl::UnsignedOpt UnrollThreshold(
    "unroll-threshold", "Cutoff threshold for loop unrolling", 150);
```

### 4.3 驱动侧：`bin/opt_driver.hh`（新增）

```cpp
namespace bcc::opt {

/// bcc-cc1 命令行中与优化器相关的部分（观测类选项见 observability.md）。
struct DriverOptions {
  OptimizationLevel level = OptimizationLevel::kO0;
  std::string passes;                 ///< -passes/-p；非空则覆盖 level
  bool print_pipeline_passes = false; ///< -print-pipeline-passes
  std::vector<std::string> disabled;  ///< -disable-<pass>
  std::vector<std::string> xopt;      ///< -Xopt 之后的 token
  ObservabilityOptions observability; ///< -print-*、-time-passes、-stats、-pass-remarks*
};

/// 从 argv 中取走优化器相关参数（其余留给前端）。返回 false 并写 `error` 表示参数错误。
bool ParseDriverOptions(const std::vector<std::string_view>& args,
                        DriverOptions& out, std::vector<std::string_view>& rest,
                        std::string& error);

/// 在 codegen 之后、打印之前运行优化器。`module` 已通过 Verifier（见 §7）。
/// 返回 0 成功；非 0 时已向 `err` 写出原因。
int RunOptimizer(ir::Module& module, const DriverOptions& opts, std::ostream& err);

}  // namespace bcc::opt
```

### 4.4 所有权与调用关系

- `PassRegistry` 由 `PassBuilder` 持有（每个 builder 一份，测试中可注册假的 pass）。
- `cl::` 选项是进程级单例表；`ResetAll()` 仅测试使用。
- `DriverOptions` 由 `bcc-cc1` 的 `main` 持有；`RunOptimizer` 内部构造 `ModuleAnalysisManager`、
  `PassBuilder`、`ModulePassManager`，全部为栈对象，函数返回即释放。

### 4.5 使用示例

```cpp
bcc::opt::DriverOptions opts;
std::string err;
if (!bcc::opt::ParseDriverOptions(args, opts, rest, err)) { std::cerr << err; return 1; }
…
if (opts.level != bcc::opt::OptimizationLevel::kO0 || !opts.passes.empty()) {
  if (bcc::opt::RunOptimizer(module, opts, std::cerr) != 0) return 1;
}
bcc::ir::IRPrinter printer(std::cout);
printer.Print(module);
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/opt/pass_builder.hh` | 新增 | `PassBuilder`、`PassRegistry`、`PipelineOptions`、`PipelineElement` |
| `include/bcc/opt/cl.hh` | 新增 | 选项注册表 |
| `bin/opt_driver.hh`、`bin/opt_driver.cc` | 新增 | 驱动选项解析与 `RunOptimizer` |
| `src/opt/pass_builder.cc` | 新增 | 文本解析、层级校验、自动包裹 |
| `src/opt/pipeline.cc` | 新增 | `BuildXxxPipeline` 系列默认管线 |
| `src/opt/pass_registry.cc` | 新增 | `RegisterAllPasses`：每个已实现 pass 一行；**每个优化文档的 §5 都要在此追加一行** |
| `src/opt/cl.cc` | 新增 | 选项表与解析 |
| `tools/bcc_cc1.cc` | 修改：调用 `ParseDriverOptions`、在 `-emit-ir` 打印前调用 `RunOptimizer`（`tools/bcc_cc1.cc:87-95`） | 驱动集成 |
| `CMakeLists.txt` | 修改：`bcc-cc1` 链接 `bcc_opt`（:27-29）并加入 `opt_driver.cc` | 构建 |
| `src/CMakeLists.txt` | 修改：`bcc_opt` 加入上述 `.cc` | 构建 |
| `tests/unittest/opt/pass_builder_test.cc`、`cl_test.cc`、`pipeline_test.cc` | 新增 | §7 |

集成方式：pass 的注册入口只有 `RegisterAllPasses`（pass 作者）与 `BuildXxxPipeline`（决定
它属于哪个级别的人——通常是优化文档 §9 指定的任务）。新增 pass 不需要改 CMake 以外的任何
配置；默认管线是否包含它由 `pipeline.cc` 决定。

---

## 6. 命令行选项（Command-Line Options）

### 6.1 bcc 全部选项

| 选项 | 取值 | 默认 | 说明 |
|---|---|---|---|
| `-O0`/`-O1`/`-O2`/`-O3` | — | `-O0` | 默认管线；`-O0` 不运行优化器 |
| `-Os` / `-Oz` | — | — | O2 管线 + 尺寸优先（§6.5 of 架构总览） |
| `-passes=<text>`、`-p=<text>` | 管线文本 | 空 | 显式管线 |
| `-print-pipeline-passes` | — | 关 | 打印展开后的管线文本到 stderr，不输出 IR |
| `-disable-<pass>` | 可多次 | — | 从管线剔除指定 pass（必需 pass 除外） |
| `-Xopt <name>=<value>` | 可多次 | — | 传给选项注册表；`-Xopt -help` 列出全部；等价于 `clang -mllvm` |
| `-emit-ir` | — | — | 既有选项；优化器只在 `-emit-ir` 路径运行 |

### 6.2 与 LLVM 的对照

| 目的 | LLVM 23.1.8 | bcc |
|---|---|---|
| 看管线 | `opt -O2 -print-pipeline-passes -disable-output x.ll` | `bcc-cc1 -emit-ir -O2 -print-pipeline-passes x.c` |
| 自定义管线 | `opt -passes='function(mem2reg,simplifycfg)' -S x.ll` | `bcc-cc1 -emit-ir -passes='function(mem2reg,simplifycfg)' x.c` |
| 调阈值 | `opt -inline-threshold=1000 -O2 -S x.ll`；`clang -O2 -mllvm -inline-threshold=1000` | `bcc-cc1 -emit-ir -O2 -Xopt -inline-threshold=1000 x.c` |
| 关某个 pass | `opt -passes='default<O2>' -mllvm?`（LLVM 无通用开关；用 `opt -passes=` 重写或 pass 自己的 `-enable-xxx`） | `bcc-cc1 -emit-ir -O2 -disable-jump-threading x.c` |
| 关循环展开 | `clang -fno-unroll-loops` | `bcc-cc1 -emit-ir -O2 -Xopt -loop-unroll-enable=false`（或 `-disable-loop-unroll`） |
| 关内联 | `clang -fno-inline-functions` | `bcc-cc1 -emit-ir -O2 -disable-inline` |

### 6.3 与优化级别的关系（通用规则）

- **级别即管线**：一个优化“属于某级别”意味着它出现在 `default<Ox>` 的管线里。索引表
  （`docs/llvm_comparison/README.md`）的“级别”列给出每个优化的目标级别。
- **独立 pass 与组合优化**：LLVM 中能以 `opt -passes=<name>` 单独运行的就是“独立 pass”；
  无法单独运行的优化是 (a) 其他 pass 的内嵌子策略（如 SimplifyCFG 的十余种变换、
  InstCombine 的数千条模式）——只能随宿主 pass 运行，由 `<参数>` 或 `-mllvm` 开关控制；
  (b) 管线别名（`default<O2>`）。本文档体系按**策略**拆分宿主 pass 的子策略，每个子策略文档
  §6 会说明它是“独立 pass”“宿主 pass + 参数”还是“仅随级别生效”。

---

## 7. 测试与验证方案（Testing & Verification）

`tests/unittest/opt/pass_builder_test.cc`：

| 场景 | 输入 | 预期 |
|---|---|---|
| 自动包裹 | `mem2reg` | 管线文本 `function(mem2reg)` |
| 嵌套 | `function(mem2reg,loop(licm))` | 管线文本原样 |
| 层级错误 | `function(globaldce)` | `error` 含 `not a function pass` |
| 未知 pass | `no-such-pass` | `error` 含 `unknown pass` |
| 括号 | `function(mem2reg` | `error` 含 `unbalanced` |
| 参数 | `simplifycfg<no-switch-to-lookup>` | 工厂收到 `{"no-switch-to-lookup"}` |
| 未知参数 | `simplifycfg<bogus>` | `error` |
| 别名 | `default<O2>` | 管线文本等于 `BuildPerModuleDefaultPipeline(kO2)` 的输出 |
| 剔除 | `-disable-instcombine` + `default<O1>` | 文本中无 `instcombine` |
| 必需 pass | `-disable-verify` | 不剔除 |
| 选项解析 | `-Xopt -inline-threshold=1000`、`-Xopt -nope=1` | 前者生效；后者报错 |
| 选项隔离 | 两个用例分别设置同一选项 | 互不影响（`ResetAll`） |

`tests/unittest/opt/pipeline_test.cc`：每个级别的管线文本做**快照断言**（`EXPECT_EQ`），
改动默认管线必须同步更新快照——把“这个优化在哪个级别”变成受版本控制的测试。

差分执行（`testing-and-verification.md`）：`default<O1>`/`<O2>` 在差分语料上 100% 通过。

---

## 8. 可观测性设计（Observability）

- `-print-pipeline-passes`：唯一的“到底跑了哪些 pass”权威来源；输出到 stderr，
  `RunOptimizer` 随即返回，不打印 IR。
- `-Xopt -help`：列出全部已注册调节项、默认值与当前值。
- `-Xopt -print-options`（预留）：以 `name=value` 形式打印全部非默认值，便于复现一次编译。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| B1 `cl.hh/cl.cc` 选项表 | 无 | 头文件 + 实现 | `cl_test` 通过 |
| B2 文本解析（`ParsePipelineText`、自动包裹、层级校验） | `pass-manager.md` T3 | `pass_builder.cc` | §7 前 7 个用例 |
| B3 注册表与 `RegisterAllPasses`（先注册 `verify`、`print` 两个保留 pass） | B2 | `pass_registry.cc` | 别名/剔除用例 |
| B4 `BuildXxxPipeline` 默认管线（只含已实现 pass） | B3 | `pipeline.cc` | 快照测试存在并稳定 |
| B5 `bin/opt_driver` + `bcc-cc1` 集成 | B4, `observability.md` | 驱动 | `bcc-cc1 -emit-ir -O1 x.c` 端到端可运行 |
| B6 修复 `enable_testing()` 位置并接入 `bcc_opt_test` | — | 根 `CMakeLists.txt` | `ctest --test-dir build` 发现新测试 |

完成定义：§7 用例通过；`-print-pipeline-passes` 的输出能被 `BuildPipeline` 原样读回并得到
相同的 `PassManager`；默认管线快照与 `docs/llvm_comparison/README.md` 级别列一致。

# 可观测性设计（Observability：IR 打印、Pass 日志、统计、Remark、计时）

> 回答四个问题：**优化跑了吗？成功了吗？改了哪些指令？没触发是为什么？** 再加上两类度量：
> 编译耗时与指令数量变化。本文档定义所有 pass 共用的观测设施；每个优化文档 §8 在此之上列出
> 该 pass 特有的统计量与 remark。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略） |
> | LLVM 参照 | `llvm/lib/Passes/StandardInstrumentations.cpp`、`llvm/include/llvm/IR/PrintPasses.h` + `llvm/lib/IR/PrintPasses.cpp`、`llvm/include/llvm/ADT/Statistic.h`、`llvm/include/llvm/ADT/PassTimingInfo.h`、`llvm/lib/IR/DiagnosticHandler.cpp`（`-pass-remarks*`）、`llvm/include/llvm/Analysis/OptimizationRemarkEmitter.h`、`llvm/lib/IR/BasicBlock.cpp` |
> | 依赖 | `pass-manager.md`（插桩回调） |
> | 被依赖 | 全部优化文档的 §8 |
> | 优先级 | P0 |
> | 实现状态 | 未实现 |

---

## 1. 用途与原理（Overview）

### 1.1 五个观测面

| 观测面 | 用户问题 | 设施 |
|---|---|---|
| IR 变化 | 优化前后的 IR 长什么样？ | `-print-before/after-all`、`-print-before/after=<pass>`、`-print-changed[=quiet|diff]` |
| Pass 日志 | 每个 pass 在哪个函数/循环上跑了？改没改？ | 插桩回调：`; *** IR Dump Before <pass> on <unit> ***`、`*** IR Pass <pass> on <unit> ignored ***` |
| 统计 | 每种变换发生了多少次？指令数变化多少？ | `STATISTIC` + `-stats`；每 pass 前后的 `IRStats` |
| 诊断（remark） | 为什么没优化？优化了哪个位置？ | `OptimizationRemarkEmitter` + `-pass-remarks*` |
| 耗时 | 编译时间花在哪？ | `-time-passes` |

运行性能变化无法在编译器内部观测：方法在 `testing-and-verification.md` §6（用宿主 `clang`/
`llc` 编译优化前后的 IR 并测量）。

### 1.2 原理

所有观测都挂在 `PassInstrumentationCallbacks` 上（`pass-manager.md` §4.2）：pass 管理器在
每个 pass 前后调用回调，回调读取 IR、取时间、算统计并输出。pass 自身只需要 (a) 递增
`STATISTIC`，(b) 发出 remark，(c) **如实返回保留集**。

### 1.3 LLVM 的限制（23.1.8 实测，写进文档避免踩坑）

- **`-stats` 在无断言的 release 构建里完全不输出**（官方预编译包 `LLVM version 23.1.8
  Optimized build` 实测无任何统计行）；需要 `LLVM_ENABLE_STATS=ON` 或断言构建。
- `-time-passes` 在同一构建里只报告 `Parse IR`，不报告各 pass 的时间。
- `-print-before=<x>`/`-print-after=<x>` 匹配的是 **pass 类名**（`PromotePass`），不是文本名
  `mem2reg`；实测 `-print-before=mem2reg` 没有任何输出。
- bcc 的实现不受这些限制：统计与计时始终编译在内，pass 标识统一用注册文本名。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 IR 打印（`llvm/lib/Passes/StandardInstrumentations.cpp`、`llvm/lib/IR/PrintPasses.cpp`）

| 选项（`PrintPasses.cpp`） | 作用 |
|---|---|
| `-print-before=<列表>`（:25） | 只在指定 pass 之前打印 |
| `-print-after=<列表>`（:30） | 只在指定 pass 之后打印 |
| `-print-before-all` / `-print-after-all`（:34-39，Hidden） | 每个 pass 前后都打印 |
| `-print-changed[=<模式>]`（:65） | 只打印被改变的单元；模式 `quiet`、`diff`、`cdiff`、`diff-fast` 等 |
| `-print-changed-diff-path`（:87） | `diff` 模式使用的外部 diff 程序 |
| `-print-module-scope` | 打印函数 pass 的 IR 时带模块上下文 |

输出格式（23.x 实测）：

```
; *** IR Dump Before PromotePass on f ***
; *** IR Dump After InstCombinePass on f ***
*** IR Dump At Start ***                          ← -print-changed
*** IR Dump After PromotePass on f ***            ← 仅当函数被该 pass 改变
*** IR Pass PassManager<Function> on f ignored ***
```

源码中对应的头部拼接在 `StandardInstrumentations.cpp:877`（Before）、`:912`（After）、
`:951`（ invalidated 单元）、`:486`（无变化时省略）、`:1528`。

### 2.2 统计（`llvm/include/llvm/ADT/Statistic.h`）

- `STATISTIC(VARNAME, DESC)`（:168/171）定义一个 `llvm::Statistic{DEBUG_TYPE, #VARNAME, DESC}`，
  输出名是 `<DEBUG_TYPE>-<VARNAME>`（如 `mem2reg-NumPromoted`）。
- `EnableStatistics(bool DoPrintOnExit = true)`（:181）、`ShouldPrintStatistics()`、
  `PrintStatistics()`（:190-193）、`PrintStatisticsJSON()`（:199）、`VerifyStatistics()`。
- 选项 `-stats`、`-stats-json`（输出 JSON，便于脚本处理）。

### 2.3 Remark（`llvm/include/llvm/Analysis/OptimizationRemarkEmitter.h`、`llvm/lib/IR/DiagnosticHandler.cpp`）

- `OptimizationRemarkEmitter::emit(T RemarkBuilder, …)`（:80）：**先判断 `enabled()` 再构造消息**，
  避免无过滤器时白白格式化字符串。
- 三种 remark：`OptimizationRemark`（做了什么）、`OptimizationRemarkMissed`（没做成及原因）、
  `OptimizationRemarkAnalysis`（分析结论）。
- `opt` 的过滤器在 `llvm/lib/IR/DiagnosticHandler.cpp:48-66`：`-pass-remarks=<pattern>`、
  `-pass-remarks-missed=<pattern>`、`-pass-remarks-analysis=<pattern>`，pattern 是匹配 **pass 名**
  的正则；另有 `-pass-remarks-output=<file>`（YAML）、`-pass-remarks-filter=<remark 名>`、
  `-pass-remarks-with-hotness`。
- clang 驱动层：`-Rpass=`、`-Rpass-missed=`、`-Rpass-analysis=`、`-fsave-optimization-record[=<format>]`。

### 2.4 计时（`llvm/include/llvm/ADT/PassTimingInfo.h`）

`-time-passes` 在每个 pass 前后取时间，退出时输出表格：

```
   ---User Time---   --User+System--   ---Wall Time---  --- Name ---
   0.0001 (100.0%)   0.0001 (100.0%)   0.0001 (100.0%)  Parse IR
```

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

没有任何观测设施；`IRPrinter` 只能打印整个模块（`include/bcc/ir/ir_printer.hh:19`）；
`DiagnosticsEngine` 只接受 `diag_kinds.def` 中登记的诊断 ID（`include/bcc/basic/diagnostic.hh:198`），
且 IR 没有源码位置——remark 无法给出“文件：行：列”。

### 3.2 设计

| 设施 | bcc 设计 | 与 LLVM 的差异 |
|---|---|---|
| IR 打印 | `IRPrinter` 增加 `Print(const ir::Function&)`、`Print(const Loop&)`（循环：所在函数 + 头块名 + 循环内各块）；回调按 `IRUnitRef` 分派 | 支持只打印一个循环（LLVM 的循环打印要靠 `-print-module-scope` 等变通） |
| pass 标识 | 注册文本名（`kName`） | LLVM 用类名；bcc 的 `-print-after=mem2reg` 即可命中 |
| 统计 | `STATISTIC` 宏 + 计数表，始终编译在内 | 不依赖断言构建 |
| 每 pass 指令数变化 | 插桩在 `AfterPassCallback` 里比较前后 `IRStats`，`-stats` 时输出 `delta` 行 | LLVM 没有（靠 `-instcount` pass 手动对比） |
| remark | `bcc::opt::RemarkSink` 接口；驱动提供文本与 YAML 两种 sink | 不经过 `DiagnosticsEngine`；无 `DebugLoc` 字段 |
| 计时 | `std::chrono::steady_clock` | 始终可用 |
| changed 判定 | pass 返回的保留集是否为 `All()`；`diff` 模式另调用外部 `diff -u`（`-print-changed-diff-path`） | 与 LLVM 相同的语义 |

### 3.3 关键伪代码

```cpp
// 注册到 PassInstrumentationCallbacks 的标准仪表（llvm::StandardInstrumentations）
void StandardInstrumentations::RegisterCallbacks(PassInstrumentationCallbacks& cb) {
  cb.BeforePassCallback = [&](std::string_view pass, IRUnitRef ir) {
    TimerStart(pass);
    if (opt.print_before_all || Matches(opt.print_before, pass)) {
      out << "; *** IR Dump Before " << pass << " on " << NameOf(ir) << " ***\n";
      PrintUnit(out, ir);
    }
    last_before_[ir] = opt.print_changed ? PrintToString(ir) : std::string();
    last_stats_[ir] = CollectIRStats(ir);
    return true;   // -disable-<pass> 的否决在驱动层已完成
  };
  cb.AfterPassCallback = [&](std::string_view pass, IRUnitRef ir, const PreservedAnalyses& pa) {
    TimerStop(pass);
    bool changed = !pa.AllPreserved();
    if (opt.print_after_all || Matches(opt.print_after, pass)) {
      out << "; *** IR Dump After " << pass << " on " << NameOf(ir) << " ***\n";
      PrintUnit(out, ir);
    }
    if (opt.print_changed != ChangePrinter::kNone) PrintChanged(pass, ir, changed);
    if (opt.stats) RecordInstrDelta(pass, last_stats_[ir], CollectIRStats(ir));
    if (opt.verify_each) VerifyUnit(pass, ir);      // ir-verifier.md
  };
}
```

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/opt/statistic.hh`

```cpp
#pragma once
#include <atomic>
#include <iosfwd>
#include <string_view>
#include <vector>

namespace bcc::opt {

class Statistic {
 public:
  Statistic(const char* debug_type, const char* name, const char* description);
  Statistic& operator++() { ++value_; return *this; }
  Statistic& operator+=(unsigned n) { value_ += n; return *this; }
  operator unsigned() const { return value_.load(); }
  const char* GetDebugType() const;
  std::string GetFullName() const;        // "<DEBUG_TYPE>-<name>"
  const char* GetDescription() const;

 private:
  std::atomic<unsigned> value_{0};
  const char *debug_type_, *name_, *description_;
};

/// 与 LLVM 同名同形：文件顶部先 `#define DEBUG_TYPE "mem2reg"`。
#define STATISTIC(VARNAME, DESC) \
  static ::bcc::opt::Statistic VARNAME(DEBUG_TYPE, #VARNAME, DESC)

void EnableStatistics(bool print_on_exit = true);
bool ShouldPrintStatistics();
void PrintStatistics(std::ostream& os);        // 文本表格
void PrintStatisticsJSON(std::ostream& os);    // -stats-json
void ResetStatistics();                        // 测试隔离
/// 校验“每个统计量都被某处初始化过”——LLVM 有同名函数，bcc 用于发现拼写错误。
void VerifyStatistics();
}  // namespace bcc::opt
```

### 4.2 `include/bcc/opt/ir_stats.hh`（指令数量统计）

```cpp
namespace bcc::opt {

struct IRStats {
  unsigned functions = 0, blocks = 0, instructions = 0;
  unsigned allocas = 0, loads = 0, stores = 0, phis = 0, calls = 0;
  unsigned branches = 0;          // 条件分支 + switch
  IRStats& operator+=(const IRStats&);
  IRStats operator-(const IRStats&) const;    // 无符号差值按“后 - 前”
};

IRStats CollectIRStats(const ir::Module&);
IRStats CollectIRStats(const ir::Function&);
/// 输出一行 `instr-delta`：`<pass>   InstrDelta   12   (before 40, after 28)`
void PrintIRStatsDelta(std::ostream& os, std::string_view pass,
                       const IRStats& before, const IRStats& after);
}  // namespace bcc::opt
```

### 4.3 `include/bcc/opt/remark.hh`

```cpp
#pragma once
#include <functional>
#include <ostream>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#include "bcc/ir/function.hh"
#include "bcc/ir/instruction.hh"

namespace bcc::opt {

class Loop;

enum class RemarkKind : uint8_t { kPassed, kMissed, kAnalysis };

struct Remark {
  RemarkKind kind;
  std::string_view pass_name;      // "loop-unroll"
  std::string_view remark_name;    // "NotUnrolled"
  const ir::Function* function = nullptr;
  const ir::Instruction* instruction = nullptr;   // 可选：涉及的指令
  const Loop* loop = nullptr;                     // 可选：循环 pass
  std::string message;             // 已格式化的人读消息
};

/// remark 的出口。由驱动提供实现；bcc_opt 不依赖 bcc_basic。
class RemarkSink {
 public:
  virtual ~RemarkSink() = default;
  virtual void HandleRemark(const Remark& r) = 0;
};

/// 文本 sink：`remark[-missed|-analysis]: <pass>: function '<f>': <message>  [-Rpass...]`
class TextRemarkSink final : public RemarkSink { … };

/// YAML sink（-pass-remarks-output=<file>），字段与 LLVM 的 !Passed/!Missed/!Analysis 对齐。
class YamlRemarkSink final : public RemarkSink { … };

/// 全局过滤器与 sink（进程级；测试用 ResetRemarkState() 清理）。
struct RemarkOptions {
  std::optional<std::regex> pass;          // -pass-remarks=<regex>
  std::optional<std::regex> missed;        // -pass-remarks-missed
  std::optional<std::regex> analysis;      // -pass-remarks-analysis
  std::optional<std::regex> name;          // -pass-remarks-filter=<remark 名>
};
void SetRemarkOptions(RemarkOptions opts);
void SetRemarkSink(RemarkSink* sink);          // nullptr = 丢弃
void ResetRemarkState();

/// llvm::OptimizationRemarkEmitter 的等价物：按函数构造，惰性格式化。
class OptimizationRemarkEmitter {
 public:
  explicit OptimizationRemarkEmitter(const ir::Function& f) : fn_(f) {}
  /// 是否有任何过滤器可能接收本 pass 的 remark——为 false 时不要构造消息。
  bool Enabled(std::string_view pass_name, RemarkKind kind) const;
  void Emit(RemarkKind kind, std::string_view pass_name, std::string_view remark_name,
            std::string message, const ir::Instruction* at = nullptr,
            const Loop* loop = nullptr) const;
  void Passed(std::string_view pass, std::string_view name, std::string msg,
              const ir::Instruction* at = nullptr) const;
  void Missed(std::string_view pass, std::string_view name, std::string msg,
              const ir::Instruction* at = nullptr) const;
  void Analysis(std::string_view pass, std::string_view name, std::string msg) const;
 private:
  const ir::Function& fn_;
};

/// 线程无关的便捷函数：构造 ORE 并发出。循环 pass 用得上 `loop` 参数。
void EmitRemark(const ir::Function& f, RemarkKind kind, std::string_view pass,
                std::string_view name, std::string message,
                const ir::Instruction* at = nullptr, const Loop* loop = nullptr);
}  // namespace bcc::opt
```

### 4.4 `include/bcc/opt/instrumentation.hh`（新增部分）

```cpp
enum class ChangePrinter : uint8_t { kNone, kQuiet, kDiff, kCDiff };

struct ObservabilityOptions {
  bool print_before_all = false, print_after_all = false;
  std::vector<std::string> print_before, print_after;
  ChangePrinter print_changed = ChangePrinter::kNone;
  std::string diff_path = "diff";
  bool time_passes = false;
  bool stats = false, stats_json = false;
  bool verify_each = false, verify_dom_info = false, verify_loop_info = false;
  std::string pass_remarks, pass_remarks_missed, pass_remarks_analysis,
              pass_remarks_output, pass_remarks_filter;
  std::ostream* out = &std::cerr;        // 所有观测输出默认到 stderr
};

/// 把标准仪表挂到回调上（llvm::StandardInstrumentations::registerCallbacks）。
class StandardInstrumentations {
 public:
  StandardInstrumentations(PassInstrumentationCallbacks& cb, ObservabilityOptions options);
  void RegisterCallbacks();
  /// 退出前的汇总：计时表、统计表。
  void PrintFinalReport(std::ostream& os);
 private:
  …
};
}  // namespace bcc::opt
```

### 4.5 每 pass 的义务（写进每个优化文档 §8 的固定结构）

```cpp
#define DEBUG_TYPE "mem2reg"
STATISTIC(NumPromoted, "Number of alloca's promoted");
STATISTIC(NumPhiInserted, "Number of phi nodes inserted");
STATISTIC(NumLoadRemoved, "Number of loads removed");
STATISTIC(NumStoreRemoved, "Number of stores removed");

// 未触发优化的原因：Analysis remark（LLVM 对 mem2reg 没有 remark，这是 bcc 的补充）
if (ORE.Enabled(DEBUG_TYPE, RemarkKind::kAnalysis))
  ORE.Analysis(DEBUG_TYPE, "NotPromotable",
               "alloca '" + NameOf(ai.alloca) + "' has " +
               std::to_string(ai.num_escaped_uses) + " non-load/store uses");
```

每个 pass 必须提供：① 变换次数统计（按变换种类分列）；② 至少一条解释“为什么没动”的
`Missed`/`Analysis` remark；③ 如实返回的保留集。

### 4.6 所有权与调用关系

- `ObservabilityOptions` 由 `bin/opt_driver` 解析并持有到 `RunOptimizer` 返回。
- `StandardInstrumentations` 持有计时器表、统计表和“上一轮 IR 文本”缓存；生命周期覆盖管线。
- `RemarkSink` 由驱动栈上创建，`SetRemarkSink(&sink)` 注册，`RunOptimizer` 结束时注销。
- 调用关系：`PassManager::Run` → `PassInstrumentation` → 回调 → `IRPrinter`（打印）/
  `CollectIRStats`（统计）/ `RemarkSink`（诊断）。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/opt/statistic.hh`、`src/opt/statistic.cc` | 新增 | 统计 |
| `include/bcc/opt/ir_stats.hh`、`src/opt/ir_stats.cc` | 新增 | 指令数量变化 |
| `include/bcc/opt/remark.hh`、`src/opt/remark.cc` | 新增 | remark 与两种 sink |
| `include/bcc/opt/instrumentation.hh`、`src/opt/instrumentation.cc` | 新增（回调部分已在 `pass-manager.md` 定义，此处补 `ObservabilityOptions`、`StandardInstrumentations`） | 标准仪表 |
| `include/bcc/ir/ir_printer.hh`、`src/ir/ir_printer.cc` | 修改：新增 `Print(const ir::Function&)`、`PrintLoop(const ir::Function&, const Loop&`)（后者在 `bcc_opt`，避免 `bcc_ir` 依赖 `Loop`）；`NumberFunction` 改为可复用 | 单函数/循环打印 |
| `bin/opt_driver.cc` | 修改：把观测选项映射到 `ObservabilityOptions`；创建 `TextRemarkSink`/`YamlRemarkSink`；结束时 `PrintFinalReport` | 驱动集成 |
| `tests/unittest/opt/observability_test.cc` | 新增 | §7 |

---

## 6. 命令行选项（Command-Line Options）

### 6.1 bcc 选项总表（`-emit-ir` 路径下有效）

| 选项 | 默认 | 输出 |
|---|---|---|
| `-print-before-all` | 关 | 每个 pass 前：`; *** IR Dump Before <pass> on <unit> ***` + IR |
| `-print-after-all` | 关 | 每个 pass 后：`; *** IR Dump After <pass> on <unit> ***` + IR |
| `-print-before=<pass[,pass]>` | 空 | 只在指定 pass 之前打印；名字是注册文本名 |
| `-print-after=<pass[,pass]>` | 空 | 只在指定 pass 之后打印 |
| `-print-changed[=quiet|diff|cdiff]` | 关 | 只打印被改变的单元；`diff`/`cdiff` 另输出与上一版本的统一差异（调用外部 `diff`，彩色/非彩色） |
| `-time-passes` | 关 | 退出时按 pass 输出用户态/墙钟时间表 |
| `-stats` | 关 | 统计表 + 每 pass 的 `InstrDelta` 行 |
| `-stats-json` | 关 | JSON 形式 |
| `-pass-remarks=<regex>` | 空 | 输出匹配 pass 的“已做”remark |
| `-pass-remarks-missed=<regex>` | 空 | 输出“未做成及原因” |
| `-pass-remarks-analysis=<regex>` | 空 | 输出分析类 remark |
| `-pass-remarks-filter=<name>` | 空 | 只输出指定名字的 remark |
| `-pass-remarks-output=<file>` | 空 | 写 YAML remark 文件 |
| `-verify-each` | 关 | 每个 pass 后运行 Verifier（`ir-verifier.md`） |

观测输出一律到 **stderr**，stdout 仍是 IR（可重定向成文件做差分）。

### 6.2 命令示例与预期输出

```sh
# 1) 单个 pass 前后的 IR
$ cc_dump -emit-ir -passes=mem2reg -print-before=mem2reg -print-after=mem2reg sum.c 2>dump.txt >/dev/null
$ head -3 dump.txt
; *** IR Dump Before mem2reg on sum ***
define i32 @sum(i32 %n) {
entry:
; …
; *** IR Dump After mem2reg on sum ***

# 2) 只看被改变的函数
$ cc_dump -emit-ir -O1 -print-changed cse.c 2>&1 >/dev/null | grep '^\*\*\*'
*** IR Dump At Start: module ***
*** IR Dump After mem2reg on f ***
*** IR Dump After instcombine on f ***
*** IR Pass simplifycfg on f ignored ***
*** IR Pass early-cse on f ignored ***

# 3) 统计（含每 pass 指令数变化）
$ cc_dump -emit-ir -O1 -stats cse.c 2>&1 >/dev/null | grep -E 'mem2reg|early-cse|InstrDelta'
mem2reg-NumPromoted      6   Number of alloca's promoted
mem2reg-NumLoadRemoved   8   Number of loads removed
early-cse-NumCSE         2   Number of instructions CSE'd
mem2reg   InstrDelta   -16   (before 36, after 20)
early-cse InstrDelta    -2   (before 20, after 18)

# 4) 未触发原因
$ cc_dump -emit-ir -O2 -pass-remarks-analysis='loop-unroll' sum.c 2>&1 >/dev/null | grep remark
remark-analysis: loop-unroll: function 'sum': loop not unrolled: trip count not computable at compile time and runtime unrolling disabled by -Xopt -loop-unroll-runtime=false

# 5) 计时
$ cc_dump -emit-ir -O2 -time-passes sqlite3.c 2>&1 >/dev/null | tail -6
   ---User Time---   --Wall Time---  --- Name ---
   0.0121 ( 21.3%)    0.0122   mem2reg
   0.0104 ( 18.3%)    0.0106   instcombine
   ...
```

> 上面第 3–5 例的数值是**目标形态的示例**（bcc 优化器尚未实现）；输出格式即验收标准。

### 6.3 LLVM 等价命令

```sh
opt -passes=mem2reg -print-before-all -print-after-all -disable-output x.ll
opt -passes='default<O2>' -print-changed=diff -disable-output x.ll        # 需系统有 diff
opt -passes='default<O2>' -stats -disable-output x.ll                     # 需统计构建
opt -passes='default<O2>' -time-passes -disable-output x.ll
opt -passes='default<O2>' -pass-remarks='loop-unroll' -pass-remarks-missed='.*' \
    -pass-remarks-output=remarks.yaml -disable-output x.ll
clang -O2 -Rpass=loop-unroll -Rpass-missed=loop-unroll -fsave-optimization-record -c x.c
```

---

## 7. 测试与验证方案（Testing & Verification）

`tests/unittest/opt/observability_test.cc`（用假的 pass 与 `std::ostringstream` 捕获输出）：

| 场景 | 做法 | 预期 |
|---|---|---|
| Before/After 头格式 | `-print-before-all -print-after-all` 跑一个空 pass | 两行头部与 §6.2 完全一致 |
| 名字过滤 | `-print-after=nope` | 无输出 |
| changed 判定 | pass 返回 `All()` / `None()` | 前者打印 `ignored`，后者打印 IR |
| `IRStats` | 手搭 1 函数 2 块 5 指令 | 各字段正确 |
| `InstrDelta` 行 | 删除 2 条指令的 pass | `InstrDelta -2 (before N, after N-2)` |
| 统计隔离 | 两个用例都 `++Num` | `ResetStatistics()` 后各自独立 |
| remark 过滤 | `-pass-remarks-missed=loop.*`，发 `instcombine` 与 `loop-unroll` 的 missed | 只输出后者 |
| remark 惰性 | 无过滤器时 `Enabled()` 为 false，消息 lambda 不被调用 | 构造计数为 0 |
| YAML | `YamlRemarkSink` 写入 `std::ostringstream` | 文本快照断言：含 `--- !Missed`、`Pass:`、`Name:`、`Function:` 四个字段 |
| 计时 | `-time-passes` | 表格包含该 pass 名，时间 ≥ 0 |

回归层面：`tests/regression/opt/` 的每个 `.check` 用例都可以附带 `stats.check`（断言某统计量
的数值），把“这个优化在这个输入上应该触发 N 次”固化为测试。

---

## 8. 可观测性设计（Observability）

本层自身的可观测性：`-time-passes`/`-stats` 的输出格式用快照测试固定；`StandardInstrumentations`
暴露 `STATISTIC(NumInstrumentationCallbacks, …)` 用于确认回调被调用。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| O1 `STATISTIC` 与统计表 | 无 | `statistic.hh/.cc` | 计数/隔离/JSON 用例 |
| O2 `IRStats` + `IRPrinter::Print(Function)` | O1 | 指令统计 | 字段与 delta 行 |
| O3 标准仪表（打印、changed、计时）挂到回调 | O2, `pass-manager.md` T2 | `StandardInstrumentations` | 头格式、过滤、changed 用例 |
| O4 remark（sink、过滤、惰性） | O3 | `remark.hh/.cc` | 过滤/惰性/YAML 用例 |
| O5 驱动接线 | O4, `pipeline-builder-and-cli.md` B5 | `-print-*`、`-time-passes`、`-stats`、`-pass-remarks*` 可用 | §6.2 第 1–3 例的格式吻合 |
| O6 `-verify-each` | `ir-verifier.md` | 每 pass 后校验 | 人为破坏 IR 的假 pass 触发报告 |

完成定义：§7 用例通过；§6.2 五个命令的输出格式（数值除外）与文档一致。

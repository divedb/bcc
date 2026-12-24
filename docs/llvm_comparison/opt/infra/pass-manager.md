# Pass 管理器与分析管理器（Pass Manager & Analysis Manager）

> New Pass Manager 在 bcc 中的落地：`PassManager`、`AnalysisManager`、`PreservedAnalyses`、
> 层间适配器、插桩接口，以及“怎样写一个 pass”的契约。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略） |
> | LLVM 参照 | `llvm/include/llvm/IR/PassManager.h`、`llvm/include/llvm/IR/PassManagerInternal.h`、`llvm/include/llvm/IR/Analysis.h`、`llvm/include/llvm/IR/PassInstrumentation.h`、`llvm/lib/IR/Pass.cpp` |
> | 依赖 | `ir-mutation-foundation.md`（`Use`/RAUW/增删改 API） |
> | 被依赖 | 全部 pass 与分析 |
> | 优先级 | P0 |
> | 实现状态 | 未实现 |

---

## 1. 用途与原理（Overview）

### 1.1 目标

给所有变换（pass）与分析一个统一的运行框架：

1. **类型擦除的 pass 序列**：pass 是普通结构体，不需要继承；管理器以概念/模型模式
   （`PassConcept` / `PassModel`）擦除类型后顺序执行。
2. **分析缓存与失效**：分析结果按 IR 单元缓存；pass 通过返回值 `PreservedAnalyses`
   声明哪些分析仍然有效，管理器据此删除过期缓存。
3. **层间组合**：模块管线里嵌套函数管线、函数管线里嵌套循环管线，对应文本管线
   `function(…)`、`loop(…)`。
4. **统一插桩**：pass/分析执行前后触发回调，实现 IR 打印、计时、统计、校验。

### 1.2 与 LLVM 的差异（有意为之）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| IR 单元层级 | Module / CGSCC / Function / Loop / MachineFunction | Module / Function / Loop | CGSCC 层的更新回调（`CGSCCUpdateResult`）复杂度高；bcc 的 IPO pass 作为模块 pass，内部按调用图 SCC 逆后序迭代（见 `call-graph-and-function-attributes.md`） |
| 分析身份 | `static AnalysisKey Key` + `AnalysisInfoMixin<DerivedT>::ID()` | `std::type_index`（`AnalysisIdOf<T>()`） | 去掉每个分析的样板代码；bcc 未关闭 RTTI |
| 分析注册 | 必须 `AM.registerPass(...)` | 不需要：分析是无状态结构体，管理器按需默认构造 | 减少注册表维护 |
| 分析失效规则 | 完全相同（见 §2.2） | 完全相同 | 这是正确性的核心，不简化 |
| pass 名称 | `PassInfoMixin::name<PassT>()`（类型名反修饰） | `static constexpr std::string_view kName`（= 注册名，如 `"mem2reg"`） | 文本管线与观测输出用同一名字 |
| 文本管线 | 完整语法 | 相同语法的子集（`pipeline-builder-and-cli.md` §3） | 够用即可 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 核心类（`llvm/include/llvm/IR/PassManager.h`）

| 类 | 关键成员 | 职责 |
|---|---|---|
| `PassInfoMixin<DerivedT>` | `name<PassT>()`、`printPipeline()`、`isRequired()` | pass 的 CRTP 样板 |
| `PassManager<IRUnitT, AnalysisManagerT, ExtraArgTs...>` | `addPass()`、`run(IR, AM, ExtraArgs...)` | `run` 对每个 pass：`runBeforePass` → `Pass->run` → `runAfterPass` → `AM.invalidate(IR, PassPA)` → `PA.intersect(PassPA)` |
| `detail::PassConcept` / `PassModel` | `run()`、`printPipeline()`、`name()` | 类型擦除 |
| `AnalysisManager<IRUnitT, ExtraArgTs...>` | `getResult<T>(IR)`、`getCachedResult<T>(IR)`、`invalidate(IR, PA)`、`clearAnalysis<T>(IR)` | 缓存表 `AnalysisResultLists[&IR]` + `AnalysisResults[{Key, &IR}]` |
| `detail::AnalysisResultConcept` / `AnalysisResultModel` | `invalidate(IR, PA, Inv)` | 失效规则的分派点 |
| `Invalidator` | `invalidate<PassT>(IR, PA)` | 让分析结果在自身失效时级联失效其依赖 |
| `ModuleToFunctionPassAdaptor<FunctionPassT>` 等 | `run(M, MAM)` | 适配器本身是外层单元的一个 pass |
| `InnerAnalysisManagerProxy` / `OuterAnalysisManagerProxy` | — | 在外层 AM 中缓存内层 AM；在内层取外层 AM |

### 2.2 失效规则（`PassManagerInternal.h:205-241`、`Analysis.h:236-260`，23.x 原文语义）

对缓存中的每个分析结果，`AnalysisManager::invalidate(IR, PA)` 这样决定去留：

1. 结果类型**有** `bool invalidate(IRUnit&, const PreservedAnalyses&, Invalidator&)` 成员
   → 直接调用它，返回 `true` 表示删除。
2. 结果类型**没有**该成员 → 删除当且仅当
   `!PAC.preserved() && !PAC.preservedSet<AllAnalysesOn<IRUnitT>>()`，其中
   `PAC.preserved() = !abandoned && (AllAnalysesKey ∈ PA ‖ ID ∈ PA)`。

要点：

- `PA = all()` 时什么都不删；`PA = none()` 时（未显式保留的）全部删除。
- 带状态的树/图分析（DominatorTree、LoopInfo、MemorySSA…）都提供 `invalidate()`，
  在其中检查 `PA.preserved<AnalysisT>()` 以及是否保留了 `CFGAnalyses` 集合。
- `AllAnalysesOn<Loop>` 与 `CFGAnalyses` 是**伪分析**（`llvm/include/llvm/IR/Analysis.h:50,73`），
  只用作集合标记：`PA.preserveSet<AllAnalysesOn<Loop>>()` 表示“其他循环上的分析都还有效”。

### 2.3 插桩（`llvm/include/llvm/IR/PassInstrumentation.h`）

- `PassInstrumentationCallbacks`（:74）：`BeforePassCallback`、`AfterPassCallback`、
  `AfterPassInvalidatedCallback`、`BeforeAnalysisCallback`、`AfterAnalysisCallback`、
  `RunPassesCallback`。
- `PassInstrumentation`（:206）：`runBeforePass(Pass, IR)`（回调返回 `false` 可**跳过** pass）、
  `runAfterPass(Pass, IR, PA)`、`runAfterPassInvalidated`、`runBeforeAnalysis`、`runAfterAnalysis`、
  `runRunPasses`。
- `PassInstrumentationAnalysis`（:346）：一个特殊分析，管理器通过 `getResult` 取得插桩句柄，
  因而插桩也走统一的缓存路径。
- `llvm/lib/Passes/StandardInstrumentations.cpp`：把 `PrintIR`、`TimePassing`、`OptNoneInstrumentation`
  等注册进回调，由 `opt` 的 `-print-after-all`、`-time-passes` 等选项开关。

### 2.4 Loop pass 的额外参数

`LoopPassManager::run(Loop&, LoopAnalysisManager&, LoopStandardAnalysisResults&, LPMUpdater&)`：
`LoopStandardAnalysisResults` 聚合 `DominatorTree&`、`LoopInfo&`、`ScalarEvolution&`、
`AAResults&` 等（都是可变引用，循环 pass 可以就地更新它们）；
`LPMUpdater` 允许循环 pass 把新产生的循环加回工作表并标记当前循环被改变。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状

没有任何 pass 概念；`bcc-cc1` 直接调用 codegen。可复用的只有 `bcc_ir` 的数据结构。

### 3.2 设计

三个 IR 单元、三个管理器类型：

```cpp
using ModulePassManager    = PassManager<ir::Module>;
using FunctionPassManager  = PassManager<ir::Function>;
using LoopPassManager      = PassManager<Loop, LoopAnalysisManager&,
                                         LoopStandardAnalysisResults&>;
using ModuleAnalysisManager   = AnalysisManager<ir::Module>;
using FunctionAnalysisManager = AnalysisManager<ir::Function>;
using LoopAnalysisManager     = AnalysisManager<Loop>;
```

执行算法（每个管理器相同）：

```
Run(unit, am, extras...):
  pa = PreservedAnalyses::All()
  pi = am.GetResult<PassInstrumentationAnalysis>(unit)
  for p in passes_:
      if not pi.RunBeforePass(p.Name(), unit): continue      # 回调可否决
      pass_pa = p.Run(unit, am, extras...)
      pi.RunAfterPass(p.Name(), unit, pass_pa)
      am.Invalidate(unit, pass_pa)
      pa.Intersect(pass_pa)
  return pa
```

**循环 pass 的保留集约定**（简化自 LLVM）：循环 pass 返回的 `PreservedAnalyses` 作用于
“本函数上的全部循环”。因此：

- 没有改动 → `PreservedAnalyses::All()`。
- 只改了指令、没动 CFG → 保留 `DominatorTreeAnalysis`、`LoopAnalysis`、`CFGAnalyses`；
  `LoopPassManager` 据此删除**本循环**在 `LoopAnalysisManager` 中的缓存（其他循环不受影响）。
- 改了 CFG → 通过 `DomTreeUpdater` 提交变更并保留 `DominatorTreeAnalysis`（它已被更新）；
  `LoopAnalysis`、`DominanceFrontierAnalysis`、`MemorySSAAnalysis` 等不保留。
- 新增的循环用 `LoopPassManager::AddLoop(Loop&)`（`LPMUpdater` 的等价物）加入工作表。

### 3.3 关键伪代码

```cpp
template <typename IRUnit, typename AnalysisManagerT, typename... ExtraArgTs>
PreservedAnalyses PassManager<IRUnit, AnalysisManagerT, ExtraArgTs...>::Run(
    IRUnit& unit, AnalysisManagerT& am, ExtraArgTs... extras) {
  PreservedAnalyses pa = PreservedAnalyses::All();
  PassInstrumentation pi =
      am.template GetResult<PassInstrumentationAnalysis>(unit);
  for (auto& p : passes_) {
    if (!pi.RunBeforePass(p->GetName(), unit)) continue;
    PreservedAnalyses pass_pa = p->Run(unit, am, extras...);
    pi.RunAfterPass(p->GetName(), unit, pass_pa);
    am.Invalidate(unit, pass_pa);
    pa.Intersect(pass_pa);
  }
  return pa;
}
```

适配器（嵌套管线）：

```cpp
// function(...) 在模块管线中的样子
template <typename FunctionPassT>
struct ModuleToFunctionPassAdaptor {
  static constexpr std::string_view kName = "function";
  PreservedAnalyses Run(ir::Module& m, ModuleAnalysisManager& mam) {
    auto& fam_proxy = mam.GetResult<FunctionAnalysisManagerModuleProxy>(m);
    FunctionAnalysisManager& fam = fam_proxy.GetManager();
    PreservedAnalyses combined = PreservedAnalyses::All();
    for (auto& f : m.GetFunctions())
      if (!f->IsDeclaration())
        combined.Intersect(inner_.Run(*f, fam));
    fam_proxy.Invalidate(m, combined);       // 模块级信息变了 → 清空函数级缓存
    return combined;
  }
  FunctionPassManager inner_;
};
```

### 3.4 技术难点与风险

| 难点 | 说明 | 对策 |
|---|---|---|
| 过度失效 vs 漏失效 | 前者只损失编译时间，后者是错误优化 | 每个分析都实现 `Invalidate()`；pass 作者按 §5.2 的清单逐项决定；`-verify-each -verify-dom-info -verify-loop-info` 在测试中常开 |
| 适配器与管理器生命周期 | 内层管理器由代理分析持有，其生命周期与外层缓存绑定 | 代理对象只在 `Run` 期间借出引用，pass 不得保存 |
| 循环 pass 删除循环 | 正在迭代的 `Loop` 对象被删除 | pass 只能通过 `LPMUpdater::MarkLoopAsDeleted` 标记，管理器在迭代末尾统一清理 |
| 类型擦除开销 | 每个 pass 一次虚调用，可忽略 | — |
| `type_index` 作 ID | 要求 RTTI | 仓库未使用 `-fno-rtti`；在 `pass_manager.hh` 加 `static_assert` 防止将来关闭 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `include/bcc/opt/analysis.hh`

```cpp
#pragma once
#include <set>
#include <typeindex>
#include <utility>

namespace bcc::opt {

/// Identity of an analysis or of a pseudo-analysis set tag.
using AnalysisID = std::type_index;

template <typename T>
inline AnalysisID AnalysisIdOf() {
  return AnalysisID(typeid(T));
}

/// Which analyses a pass promises are still valid after it ran
/// (llvm::PreservedAnalyses, llvm/include/llvm/IR/Analysis.h).
class PreservedAnalyses {
 public:
  static PreservedAnalyses All() { PreservedAnalyses pa; pa.all_ = true; return pa; }
  static PreservedAnalyses None() { return PreservedAnalyses(); }

  template <typename AnalysisT>
  PreservedAnalyses& Preserve() & {
    if (!all_) preserved_.insert(AnalysisIdOf<AnalysisT>());
    return *this;
  }
  template <typename AnalysisT>
  PreservedAnalyses&& Preserve() && { return std::move(Preserve<AnalysisT>()); }
  /// Like Preserve(), but for pseudo-analysis sets such as CFGAnalyses.
  template <typename SetTagT>
  PreservedAnalyses& PreserveSet() & { return Preserve<SetTagT>(); }

  /// Never preserve this analysis, even with All().
  template <typename AnalysisT>
  PreservedAnalyses& Abandon() & {
    all_ = false;
    preserved_.erase(AnalysisIdOf<AnalysisT>());
    abandoned_.insert(AnalysisIdOf<AnalysisT>());
    return *this;
  }
  template <typename AnalysisT>
  PreservedAnalyses&& Abandon() && { return std::move(Abandon<AnalysisT>()); }

  template <typename AnalysisT>
  bool IsPreserved() const {
    return !abandoned_.count(AnalysisIdOf<AnalysisT>()) &&
           (all_ || preserved_.count(AnalysisIdOf<AnalysisT>()) != 0);
  }
  template <typename SetTagT>
  bool IsSetPreserved() const { return IsPreserved<SetTagT>(); }

  bool AllPreserved() const { return all_; }
  void Intersect(const PreservedAnalyses& other);
  PreservedAnalyses& operator&=(const PreservedAnalyses& other) {
    Intersect(other);
    return *this;
  }

 private:
  bool all_ = false;
  std::set<AnalysisID> preserved_;
  std::set<AnalysisID> abandoned_;
};

/// Pseudo-analysis: every analysis over the given IR unit.
template <typename IRUnit>
struct AllAnalysesOn { using Result = AllAnalysesOn; };

/// Pseudo-analysis set: analyses invalidated by any CFG change.
struct CFGAnalyses { using Result = CFGAnalyses; };

}  // namespace bcc::opt
```

### 4.2 `include/bcc/opt/instrumentation.hh`

```cpp
#pragma once
#include <functional>
#include <string_view>
#include <variant>

#include "bcc/opt/analysis.hh"
#include "bcc/ir/function.hh"
#include "bcc/ir/module.hh"

namespace bcc::opt {

class Loop;

/// Type-erased handle to the IR unit a callback is invoked for.
using IRUnitRef =
    std::variant<std::monostate, const ir::Module*, const ir::Function*, const Loop*>;

struct PassInstrumentationCallbacks {
  /// Return false to skip the pass. Arguments: pass name, IR unit.
  std::function<bool(std::string_view, IRUnitRef)> BeforePassCallback;
  std::function<void(std::string_view, IRUnitRef, const PreservedAnalyses&)>
      AfterPassCallback;
  /// The pass invalidated the IR unit (e.g. deleted it) and no IR can be shown.
  std::function<void(std::string_view, IRUnitRef)> AfterPassInvalidatedCallback;
  std::function<bool(std::string_view, IRUnitRef)> BeforeAnalysisCallback;
  std::function<void(std::string_view, IRUnitRef)> AfterAnalysisCallback;
  /// Re-run `pipeline` on `ir` to compute what "unchanged" looks like
  /// (used by -print-changed). Return false if unsupported.
  std::function<bool(std::string_view, IRUnitRef)> RunPassesCallback;
};

/// The handle pass managers and analysis managers use to fire callbacks
/// (llvm::PassInstrumentation). Cheap to copy.
class PassInstrumentation {
 public:
  PassInstrumentation() = default;
  explicit PassInstrumentation(const PassInstrumentationCallbacks* cb) : cb_(cb) {}

  template <typename IRUnit>
  bool RunBeforePass(std::string_view pass, const IRUnit& ir) const;
  template <typename IRUnit>
  void RunAfterPass(std::string_view pass, const IRUnit& ir,
                    const PreservedAnalyses& pa) const;
  template <typename IRUnit>
  void RunAfterPassInvalidated(std::string_view pass, const IRUnit& ir) const;
  template <typename IRUnit>
  bool RunBeforeAnalysis(std::string_view analysis, const IRUnit& ir) const;
  template <typename IRUnit>
  void RunAfterAnalysis(std::string_view analysis, const IRUnit& ir) const;
  template <typename IRUnit>
  bool RunRunPasses(std::string_view pipeline, const IRUnit& ir) const;

 private:
  const PassInstrumentationCallbacks* cb_ = nullptr;
};

}  // namespace bcc::opt
```

（`PassInstrumentationAnalysis` 依赖 `AnalysisManager`，定义在 `pass_manager.hh`，见 §4.3 末尾。）

### 4.3 `include/bcc/opt/pass_manager.hh`

```cpp
#pragma once
#include <map>
#include <memory>
#include <ostream>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "bcc/opt/analysis.hh"
#include "bcc/opt/instrumentation.hh"

namespace bcc::opt {

template <typename IRUnit, typename... ExtraArgTs>
class AnalysisManager;

namespace detail {

template <typename IRUnit>
struct AnalysisResultConcept {
  virtual ~AnalysisResultConcept() = default;
  /// Return true to drop the cached result.
  virtual bool Invalidate(IRUnit& unit, const PreservedAnalyses& pa) = 0;
};

template <typename IRUnit, typename ResultT>
struct AnalysisResultModel final : AnalysisResultConcept<IRUnit> {
  explicit AnalysisResultModel(ResultT&& r) : result_(std::move(r)) {}
  ResultT& GetResult() const { return result_; }
  bool Invalidate(IRUnit& unit, const PreservedAnalyses& pa) override {
    if constexpr (requires(ResultT& r) { r.Invalidate(unit, pa); }) {
      return result_.Invalidate(unit, pa);            // stateful: delegate
    } else {
      // Stateless results are only dropped when nothing was preserved
      // (LLVM: !PAC.preserved() && !PAC.preservedSet<AllAnalysesOn<IRUnit>>).
      return !pa.AllPreserved() && !pa.template IsPreserved<AllAnalysesOn<IRUnit>>();
    }
  }
};

template <typename IRUnit, typename AnalysisManagerT, typename... ExtraArgTs>
struct PassConcept {
  virtual ~PassConcept() = default;
  virtual PreservedAnalyses Run(IRUnit& unit, AnalysisManagerT& am,
                                ExtraArgTs... extras) = 0;
  virtual std::string_view GetName() const = 0;
  virtual bool IsRequired() const = 0;
  virtual void PrintPipeline(std::ostream& os) const = 0;
};

template <typename IRUnit, typename AnalysisManagerT, typename PassT,
          typename... ExtraArgTs>
struct PassModel final : PassConcept<IRUnit, AnalysisManagerT, ExtraArgTs...> {
  explicit PassModel(PassT pass) : pass_(std::move(pass)) {}
  PreservedAnalyses Run(IRUnit& unit, AnalysisManagerT& am,
                        ExtraArgTs... extras) override {
    return pass_.Run(unit, am, std::forward<ExtraArgTs>(extras)...);
  }
  std::string_view GetName() const override { return PassT::kName; }
  bool IsRequired() const override { return PassT::IsRequired(); }
  void PrintPipeline(std::ostream& os) const override { pass_.PrintPipeline(os); }
  PassT pass_;
};

}  // namespace detail

/// Result cache for one IR unit kind (llvm::AnalysisManager).
template <typename IRUnit, typename... ExtraArgTs>
class AnalysisManager {
 public:
  template <typename AnalysisT>
  const typename AnalysisT::Result& GetResult(IRUnit& unit, ExtraArgTs... extras) {
    using ModelT = detail::AnalysisResultModel<IRUnit, typename AnalysisT::Result>;
    if (auto* cached = GetCachedResult<AnalysisT>(unit)) return *cached;
    AnalysisT analysis;
    auto model = std::make_unique<ModelT>(
        analysis.Run(unit, *this, std::forward<ExtraArgTs>(extras)...));
    ModelT* raw = model.get();
    cached_[&unit].push_back({AnalysisIdOf<AnalysisT>(), std::move(model)});
    return raw->GetResult();
  }

  template <typename AnalysisT>
  const typename AnalysisT::Result* GetCachedResult(IRUnit& unit) const {
    using ModelT = detail::AnalysisResultModel<IRUnit, typename AnalysisT::Result>;
    auto it = cached_.find(&unit);
    if (it == cached_.end()) return nullptr;
    for (const auto& entry : it->second) {
      if (entry.id != AnalysisIdOf<AnalysisT>()) continue;
      return &static_cast<const ModelT*>(entry.result.get())->GetResult();
    }
    return nullptr;
  }

  /// Drop one cached result unconditionally (LLVM: clearAnalysis).
  template <typename AnalysisT>
  void Invalidate(IRUnit& unit) {
    auto it = cached_.find(&unit);
    if (it == cached_.end()) return;
    auto& list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(),
                              [](const auto& e) { return e.id == AnalysisIdOf<AnalysisT>(); }),
               list.end());
  }

  /// Apply a pass's preserved set (LLVM: invalidate). §2.2 rules.
  void Invalidate(IRUnit& unit, const PreservedAnalyses& pa);

  /// Forget everything cached for `unit` (e.g. the unit is about to be deleted).
  void Clear(IRUnit& unit) { cached_.erase(&unit); }
  void Clear() { cached_.clear(); }

 private:
  struct Entry {
    AnalysisID id;
    std::unique_ptr<detail::AnalysisResultConcept<IRUnit>> result;
  };
  std::map<IRUnit*, std::vector<Entry>> cached_;
};
```

> 注：`GetResult` 内部对 `cached_[&unit]` 的插入会使同一单元上先前返回的
> `std::vector<Entry>` **引用失效之外的东西不受影响**——返回的是 `Entry` 内 `unique_ptr`
> 所指对象，`vector` 扩容只搬动 `Entry`，所以 `Result&` 保持有效；`Invalidate`/`Clear`
> 才会使引用失效。pass 不得在调用可能触发失效的 API 之后继续持有 `Result&`。

```cpp
/// Ordered sequence of passes over one IR unit kind (llvm::PassManager).
template <typename IRUnit, typename AnalysisManagerT = AnalysisManager<IRUnit>,
          typename... ExtraArgTs>
class PassManager {
 public:
  template <typename PassT>
  void AddPass(PassT pass) {
    passes_.push_back(std::make_unique<detail::PassModel<
        IRUnit, AnalysisManagerT, PassT, ExtraArgTs...>>(std::move(pass)));
  }

  PreservedAnalyses Run(IRUnit& unit, AnalysisManagerT& am, ExtraArgTs... extras) {
    PreservedAnalyses pa = PreservedAnalyses::All();
    PassInstrumentation pi = am.template GetResult<PassInstrumentationAnalysis>(unit);
    for (auto& p : passes_) {
      if (!pi.RunBeforePass(p->GetName(), unit)) continue;
      PreservedAnalyses pass_pa = p->Run(unit, am, std::forward<ExtraArgTs>(extras)...);
      pi.RunAfterPass(p->GetName(), unit, pass_pa);
      am.Invalidate(unit, pass_pa);
      pa.Intersect(pass_pa);
    }
    return pa;
  }

  bool IsEmpty() const { return passes_.empty(); }
  void PrintPipeline(std::ostream& os) const;

 private:
  std::vector<std::unique_ptr<detail::PassConcept<IRUnit, AnalysisManagerT, ExtraArgTs...>>>
      passes_;
};

using ModulePassManager   = PassManager<ir::Module>;
using FunctionPassManager = PassManager<ir::Function>;

/// Analysis that hands out the PassInstrumentation handle
/// (llvm::PassInstrumentationAnalysis). Its result has no Invalidate() member
/// and is never abandoned, so it survives every invalidation.
struct PassInstrumentationAnalysis {
  using Result = PassInstrumentation;
  template <typename IRUnit, typename AM>
  Result Run(IRUnit&, AM&) { return Result(GetCallbacks()); }
  /// Set by the driver before running any pipeline (defined in pass_manager.cc).
  static void SetCallbacks(const PassInstrumentationCallbacks* cb);
  static const PassInstrumentationCallbacks* GetCallbacks();
};
}  // namespace bcc::opt
```

### 4.4 Loop 层（`include/bcc/opt/analysis/loop_info.hh` 旁）

```cpp
namespace bcc::opt {

struct LoopStandardAnalysisResults {
  ir::Function& f;
  DominatorTree& dt;             // mutable: updated through DomTreeUpdater
  LoopInfo& li;                  // mutable
  ScalarEvolution* se = nullptr; // may be absent (not computed / invalidated)
};

/// Lets a loop pass add newly created loops / mark loops as deleted
/// (llvm::LPMUpdater, reduced to what bcc needs).
class LoopPassManager;

class LPMUpdater {
 public:
  void AddLoop(Loop& l);                 // push onto the worklist
  void MarkLoopAsDeleted(Loop& l);       // the object dies after this pass returns
  bool IsLoopDeleted(const Loop& l) const;
 private:
  friend class LoopPassManager;
  LoopPassManager* lpm_ = nullptr;
};

struct LoopPassManagerConcept;   // same concept/model pattern as above

class LoopPassManager {
 public:
  template <typename PassT> void AddPass(PassT pass);
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam);
  // Internally: LoopInfo& li = fam.GetResult<LoopAnalysis>(f);
  //             worklist = loops in reverse post-order of the loop tree;
  //             for each loop: pass.Run(loop, lam, lar, updater).
};
}  // namespace bcc::opt
```

### 4.5 怎样写三类 pass

```cpp
// 函数 pass
struct EarlyCSEPass {
  static constexpr std::string_view kName = "early-cse";
  static bool IsRequired() { return false; }       // false: 可被 optnone/-disable- 跳过
  PreservedAnalyses Run(ir::Function& f, FunctionAnalysisManager& fam) {
    const DominatorTree& dt = fam.GetResult<DominatorTreeAnalysis>(f);
    bool changed = RunImpl(f, dt);
    if (!changed) return PreservedAnalyses::All();
    return PreservedAnalyses::None().Preserve<DominatorTreeAnalysis>();
  }
};

// 模块 pass（含过程间优化）
struct GlobalDCEPass {
  static constexpr std::string_view kName = "globaldce";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(ir::Module& m, ModuleAnalysisManager& mam) {
    const CallGraph& cg = mam.GetResult<CallGraphAnalysis>(m);
    bool changed = RunImpl(m, cg);
    if (!changed) return PreservedAnalyses::All();
    // 函数体没变：函数级分析都还有效；调用图变了。
    PreservedAnalyses pa = PreservedAnalyses::None();
    pa.PreserveSet<AllAnalysesOn<ir::Function>>();
    return pa;                                     // 调用图、GlobalsAA 失效
  }
};

// 循环 pass
struct LICMPass {
  static constexpr std::string_view kName = "licm";
  static bool IsRequired() { return false; }
  PreservedAnalyses Run(Loop& loop, LoopAnalysisManager& lam,
                        LoopStandardAnalysisResults& lar, LPMUpdater& updater);
};
```

### 4.6 所有权、生命周期与调用关系

- `PassManager` 拥有 pass 对象（`unique_ptr<PassConcept>`）；pass 对象**无状态**跨单元保留
  （可带配置字段，但不得在 `Run` 之间保存 IR 指针）。
- `AnalysisManager` 拥有分析结果（`unique_ptr<AnalysisResultConcept>`）；结果内部持有指向 IR
  的裸指针，IR 单元被删除前必须 `Clear(unit)`（`Function` 被删除、`Loop` 被删除时由相应
  适配器/`LoopPassManager` 负责）。
- `PassInstrumentationCallbacks` 由驱动拥有，生命周期覆盖整个管线运行。
- 调用关系：`PassBuilder::BuildPipeline` → `ModulePassManager` →（适配器）→
  `FunctionPassManager` →（适配器）→ `LoopPassManager`。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `include/bcc/opt/analysis.hh` | 新增 | `PreservedAnalyses`、`AnalysisID`、伪分析标签 |
| `include/bcc/opt/instrumentation.hh` | 新增 | 回调与插桩句柄 |
| `include/bcc/opt/pass_manager.hh` | 新增 | 管理器、分析缓存、类型擦除 |
| `include/bcc/opt/pass_manager_impl.hh` | 新增（私有头，被 `pass_manager.hh` 包含） | 模板实现，避免主头文件过长 |
| `src/opt/pass_manager.cc` | 新增 | `PreservedAnalyses::Intersect`、非模板部分、回调全局指针 |
| `src/CMakeLists.txt` | 新增库 `bcc_opt`（`target_link_libraries(bcc_opt PUBLIC bcc_ir)`），列入上述 `.cc` | 库边界 |
| `tests/unittest/opt/pass_manager_test.cc` | 新增 | §7 |
| `tests/CMakeLists.txt` | 新增 `bcc_opt_test` target | 接入测试 |

构建依赖：`bcc_opt` → `bcc_ir`；`bcc-cc1` 链接 `bcc_opt`（`pipeline-builder-and-cli.md`）。

---

## 6. 命令行选项（Command-Line Options）

本层自身不引入选项；它为下列选项提供挂点（定义见 `observability.md`）：

| 选项 | 挂点 |
|---|---|
| `-print-before-all` / `-print-after-all` / `-print-before=<p>` / `-print-after=<p>` / `-print-changed[=…]` | `BeforePassCallback` / `AfterPassCallback` / `RunPassesCallback` |
| `-time-passes` | `BeforePassCallback` / `AfterPassCallback` |
| `-verify-each` | `AfterPassCallback` |
| `-disable-<pass>` | `BeforePassCallback` 返回 `false` |

LLVM 对应物：`opt -print-after-all -disable-output x.ll`、`opt -time-passes -passes=instcombine x.ll`、
`opt -print-changed -passes=…`（均为 `llvm/tools/opt/opt.cpp` 的选项）。

---

## 7. 测试与验证方案（Testing & Verification）

`tests/unittest/opt/pass_manager_test.cc`（纯 `bcc_ir` + `bcc_opt`，不需要前端）：

| 场景 | 做法 | 预期 |
|---|---|---|
| 缓存命中 | 计数分析（`CountingAnalysis`，`Run` 时 `++calls`）；两个空 pass 先后 `GetResult` | `calls == 1` |
| `All()` 不失效 | pass 返回 `PreservedAnalyses::All()` | 第二个 pass 仍命中缓存 |
| `None()` 全失效 | pass 返回 `PreservedAnalyses::None()` | 缓存被清，`calls == 2` |
| 显式保留 | `None().Preserve<CountingAnalysis>()` | 仅该分析保留 |
| 有状态分析的 `Invalidate` | 结果的 `Invalidate` 在 `!pa.IsPreserved<…>()` 时返回 `true` | 与无状态分析的规则不同 |
| `Abandon` | `All().Abandon<CountingAnalysis>()` | 该分析仍被删除 |
| 否决 | `BeforePassCallback` 对 `"nope"` 返回 `false` | 该 pass 未执行（标记未置位） |
| 适配器嵌套 | 模块含 2 个定义，`function(marker)` | 两个函数都被访问；模块 pass 改动后函数级缓存被清 |
| 循环 pass 保留集 | 循环 pass 返回保留 `LoopAnalysis` | `LoopAnalysisManager` 中该循环的缓存被清、其他循环不清 |
| `PrintPipeline` | 两个 pass 的 `FunctionPassManager` | 输出 `a,b` |

差分/回归层面由 `testing-and-verification.md` 统一规定。

---

## 8. 可观测性设计（Observability）

- 每个 pass 的开始/结束都有回调（§4.2），因此 `-time-passes`、`-print-after-all`、
  `-print-changed`、`-stats` 的粒度都是“单个 pass 在单个 IR 单元上”。
- `-print-pipeline-passes` 输出由 `PassManager::PrintPipeline` 递归生成，格式与文本管线一致
  （`function(a,b)`、`loop(x)`、参数 `<…>`）。
- 管理器自身的统计：`STATISTIC(NumPassRuns, "Number of pass invocations")`、
  `STATISTIC(NumAnalysisCachedHits, …)`，用于诊断过度失效。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| T1 `analysis.hh`：`PreservedAnalyses` | 无 | 头文件 + 单元测试 | §7 的保留/放弃/求交用例全过 |
| T2 `instrumentation.hh` + 回调全局 | T1 | 头文件 | 否决用例通过 |
| T3 `AnalysisManager`、`PassManager`（Module/Function） | T1, T2, IR 变更基础 | `pass_manager.hh(_impl)` | §7 前 8 个用例全过 |
| T4 适配器与代理（`function(...)`） | T3 | `ModuleToFunctionPassAdaptor`、`FunctionAnalysisManagerModuleProxy` | 嵌套用例通过 |
| T5 Loop 层（`LoopPassManager`、`LPMUpdater`） | T4, `loop-analysis.md` | 头文件 + 实现 | 循环保留集用例通过 |
| T6 `bcc_opt` 库、测试 target、ctest 接入 | T3 | CMake 变更 | `ctest --test-dir build` 能发现 `bcc_opt_test`（需先修 `enable_testing()` 位置） |

完成定义：§7 全部用例通过；`-print-pipeline-passes` 的输出能被文本解析器原样读回。

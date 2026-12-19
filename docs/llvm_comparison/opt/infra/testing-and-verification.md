# 测试与验证（Testing & Verification：OptTest 夹具、IR 回归测试、差分执行、CI 接入）

> 定义优化器的四层测试（单元 / IR 回归 / 差分执行 / 性能）、测试文件布局、语义等价性的验证
> 方法与自动化集成。每个优化文档 §7 在此之上给出该 pass 的测试矩阵。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（非优化策略） |
> | LLVM 参照 | `llvm/utils/lit/lit/`（lit）、`llvm/utils/FileCheck/`、`llvm/test/Transforms/<area>/*.ll`（RUN/CHECK 约定）、`llvm/lib/IR/Verifier.cpp`、`llvm/test/Other/`（`opt` 的 `--check-prefix`、`--pass-remarks` 用法）、`llvm/unittests/IR/`（gtest 风格 IR 单元测试） |
> | 依赖 | `pass-manager.md`、`pipeline-builder-and-cli.md`、`ir-verifier.md` |
> | 被依赖 | 全部优化文档的 §7 |
> | 优先级 | P0 |
> | 实现状态 | 未实现 |

---

## 1. 用途与原理（Overview）

### 1.1 四层测试

| 层 | 回答的问题 | 形式 | 是否需要宿主工具链 |
|---|---|---|---|
| 单元测试 | 这个 pass 在这个构造上做了/没做预期的变换吗？ | gtest：C 源码 → `-O0` IR → 指定管线 → 断言 IR 结构 | 否 |
| IR 回归测试 | 一批真实构造的优化结果是否稳定？ | `*.c` + `*.check`（FileCheck-lite），CTest 自动发现 | 否 |
| 差分执行 | 优化后的程序行为与 `-O0` 一致吗？ | 两种 IR 各自用 `clang` 编译运行，比对 stdout 与退出码 | **是**（clang） |
| 性能测试 | 编译时间/指令数/运行时间的变化是否可接受？ | 脚本 + `-stats`/`-time-passes`/`hyperfine` | 部分 |

### 1.2 为什么 IR 测试以 C 源码为输入

bcc 没有文本 IR 解析器（`optimizer-architecture.md` §3.2 F24），而 codegen 是 IR 的唯一生产者。
因此单元测试的输入是 C 源码经**真实的** `Parser → Sema → CodeGen` 得到的 IR——这同时保证了
测试覆盖的是“真实 `-O0` 形态”，而不是手写理想 IR。需要畸形 IR 的负例（Verifier、边界条件）
用 `IRBuilder` 现场构造。

### 1.3 现有设施（已核实）

- `FrontendTest`（`tests/unittest/frontend/frontend_fixture.hh:40-106`）：`Parse(code)`、
  `NumErrors()`、`HasDiag()`；`CodeGenTest::EmitIR(code)`（`codegen_test.cc:15-34`）。
- 回归测试运行器模式：`tests/regression/preprocessor/runner.cc`，gtest 参数化 + `TEST_DATA_DIR`
  宏，`file(COPY …)` 把用例拷到构建目录（`tests/regression/preprocessor/CMakeLists.txt`）。
- ctest：见 §3.3 的缺陷。

---

## 2. LLVM 实现分析（LLVM Implementation）

| 设施 | 位置 | 要点 |
|---|---|---|
| lit | `llvm/utils/lit/lit/` | 发现并运行 `llvm/test/**` 下的测试，按 `RUN:` 行并行执行，支持 `--filter`、`--per-test-timeout` |
| FileCheck | `llvm/utils/FileCheck/` | 固定字符串 + `{{regex}}` + `[[capture:regex]]` 捕获；`CHECK`、`CHECK-NEXT`、`CHECK-NOT`、`CHECK-COUNT-N`、`CHECK-LABEL`、`--check-prefix` |
| Transform 测试 | `llvm/test/Transforms/<PassName>/*.ll`（23.x 按 pass 分目录：`llvm/test/Transforms/Mem2Reg/`、`llvm/test/Transforms/SimplifyCFG/`、`llvm/test/Transforms/SCCP/`、`llvm/test/Transforms/InstCombine/`…；旧的 `Transforms/Scalar/` 测试目录在 23.x 已拆分移除） | 每条规则一个 RUN 行（常按 `--check-prefixes=ALL,Func`,按 O 级别分前缀）；负例用 `; FIXME` 或 `CHECK-NOT` |
| Verifier | `llvm/lib/IR/Verifier.cpp`，`opt -verify-each` | 每个 pass 之后自动跑，是语义类 bug 的第一道防线 |
| 单元测试 | `llvm/unittests/IR/`、`llvm/unittests/Analysis/`、`llvm/unittests/Transforms/Utils/` | gtest；IR 多由 `llvm::parseIRString`（声明于 `llvm/include/llvm/AsmParser/Parser.h`）从内嵌文本解析得到，或用 `IRBuilder` 手工构造 |
| 统计断言 | `opt -stats`（`llvm/test/Other/` 等处少量用例） | 统计数字断言很少使用（`-stats` 需统计构建，见 `observability.md` §1.3）；bcc 用 `stats.check` 把它正式化 |

bcc 采用同样的分层，但用仓库现有的 gtest + CMake 复刻 lit/FileCheck 的最小子集，不引入 Python
运行时依赖。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 `OptTest` 夹具（`tests/unittest/opt/opt_test.hh`）

```cpp
/// 源码 → IR → 管线 → 断言。扩展 FrontendTest（与 CodeGenTest 同构）。
class OptTest : public FrontendTest {
 protected:
  /// 解析并降低 `code`；断言无前端错误。之后 module_ 存活到用例结束。
  void Lower(std::string_view code);
  /// 运行文本管线（`"default<O2>"` 或显式文本）；返回“是否有 pass 改变了 IR”。
  bool Run(std::string_view pipeline_text);
  /// 设置 -Xopt 选项（每个用例结束后自动 ResetAll）。
  void SetOpt(std::string_view name, std::string_view value);
  /// 优化后的完整 IR 文本（stdout 形式，不含观测输出）。
  std::string IR() const;
  std::string IR(std::string_view function_name) const;       // 只打印一个函数
  /// 捕获到的 remark（需 SetRemarkSink）。
  std::vector<Remark> Remarks() const;
  /// 结构断言辅助。
  static bool Contains(std::string_view ir, std::string_view needle);
  static bool NotContains(std::string_view ir, std::string_view needle);
  static size_t Count(std::string_view ir, std::string_view needle);
  /// 取 IRStats。
  IRStats Stats() const;
  ir::Module& module();
 private:
  std::unique_ptr<ir::Module> module_;
  std::unique_ptr<RemarkSink> remark_sink_;   // CollectingRemarkSink
};
```

约定：

- 断言写**结构事实**（`Contains(ir, "phi i32 [ 0, %entry ]")`、`Count(ir, "load i32") == 0`），
  不做整函数文本比对——名字提示与槽位编号随实现变化（`ir_printer.hh:12-14`）。
- 每个用例至少包含：① 触发优化的正例；② **不**触发（条件不满足）的负例并断言 IR 不变；
  ③ 边界；④ 若适用，一个语义敏感场景（别名、溢出、NaN、volatile）。

### 3.2 IR 回归测试（`tests/regression/opt/`）

```
tests/regression/opt/
├── CMakeLists.txt            # file(COPY …) + add_executable(bcc_opt_regression runner.cc) + TEST_DATA_DIR
├── runner.cc                 # TEST_P：每个 *.c 是一个用例；同名 .check 必须存在
├── check_file.hh             # FileCheck-lite 实现
├── mem2reg/…                 # 按宿主 pass 分目录
│   ├── loop-phi.c
│   ├── loop-phi.check
│   └── …
└── corpus/                   # 跨 pass 的整程序用例（也供差分执行使用）
```

`.c` 文件第一行的注释声明要跑的管线（默认 `-O1`）：

```c
// RUN: -passes=mem2reg
int sum(int n) { … }
```

`.check` 文件（FileCheck-lite）：

```
CHECK-LABEL: define i32 @sum(
CHECK: phi i32 [ 0, %entry ]
CHECK-NOT: alloca i32
CHECK-COUNT-2: load i32
```

FileCheck-lite 支持的指令：`CHECK`（按顺序向后找）、`CHECK-NEXT`（紧接上一匹配行的下一行）、
`CHECK-NOT`（两段之间不得出现）、`CHECK-COUNT-N`（恰好 N 次）、`CHECK-LABEL`（重置匹配位置）；
行内 `{{regex}}` 为正则；比较前做空白归一化。不支持捕获变量（v1）。

### 3.3 差分执行（`tests/differential/opt_diff_test.sh`，依赖宿主 clang）

对 `tests/differential/corpus/*.c` 的每个程序：`cc_dump -emit-ir -O0` 与 `-O1/-O2` 各生成 `.ll`，
`clang` 编译成可执行文件，运行并比较 stdout+退出码。可选 `--update-expected` 写 `*.expected`。
不在默认 ctest 中运行（与现有 PP/Lexer 回归“依赖宿主工具链”的约定一致），通过 CTest 标签
`host-clang` 单独启用：

```sh
ctest --test-dir build -L host-clang
```

### 3.4 语义等价性的五道防线

| # | 手段 | 捕获什么 |
|---|---|---|
| 1 | Verifier + `-verify-each`（`ir-verifier.md`） | 破坏 IR 合法性的 pass（phi 与前驱不一致、类型不符、悬空引用） |
| 2 | 单元测试负例 | 条件判断写错（本不该变换的变了） |
| 3 | **小位宽穷举**：对纯函数类规则（常量折叠、InstSimplify、InstCombine 的整数规则、KnownBits）用 i8 穷举全部 256×256 操作数组合，与独立参考求值器比较 | 单条规则的语义错误（溢出、符号、移位越界） |
| 4 | 差分执行 | 端到端行为差异 |
| 5 | LLVM 交叉对照：把 bcc 的 `-O0` IR 喂给真实 `opt -passes=<同一 pass>`，比较“变换是否发生、结果是否一致”作为**调试辅助**（不是预言机：LLVM 实现更激进） | 实现偏离预期 |

小位宽穷举的参考求值器：`tests/unittest/opt/reference_eval.hh`——一个与优化器实现**完全独立**
的直译式求值器（按 C 语义写 `switch`），不复用被测代码。

### 3.5 CI 接入

必须先修复 `enable_testing()` 位置（`optimizer-architecture.md` §3.3）：把 `enable_testing()`
移到根 `CMakeLists.txt`，`tests/CMakeLists.txt:12` 的那行删掉。否则 `ctest --test-dir build`
仍然发现 0 个测试。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 `tests/unittest/opt/opt_test.hh`（核心片段）

```cpp
#pragma once
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "bcc/codegen/codegen_module.hh"
#include "bcc/ir/ir_printer.hh"
#include "bcc/ir/module.hh"
#include "bcc/ir/verifier.hh"
#include "bcc/opt/cl.hh"
#include "bcc/opt/ir_stats.hh"
#include "bcc/opt/pass_builder.hh"
#include "bcc/opt/remark.hh"
#include "frontend/frontend_fixture.hh"
#include "gtest/gtest.h"

namespace bcc {

class CollectingRemarkSink final : public opt::RemarkSink {
 public:
  void HandleRemark(const opt::Remark& r) override { remarks.push_back(r); }
  std::vector<opt::Remark> remarks;
};

class OptTest : public FrontendTest {
 protected:
  void SetUp() override {
    FrontendTest::SetUp();
    opt::cl::ResetAll();
    opt::ResetStatistics();
    sink_ = std::make_unique<CollectingRemarkSink>();
    opt::SetRemarkSink(sink_.get());
    opt::SetRemarkOptions({.pass = std::regex(".*"), .missed = std::regex(".*"),
                           .analysis = std::regex(".*")});   // 单元测试里全部开启
  }
  void TearDown() override {
    opt::SetRemarkSink(nullptr);
    opt::ResetRemarkState();
    FrontendTest::TearDown();
  }

  void Lower(std::string_view code) {
    Parse(code);
    ASSERT_EQ(NumErrors(), 0u) << "input does not sema-check";
    module_ = std::make_unique<ir::Module>();
    codegen::CodeGenModule cgm(*ctx_, *diags_, *module_);
    cgm.EmitTranslationUnit();
    ASSERT_TRUE(ir::VerifyModule(*module_).empty()) << "codegen produced invalid IR";
  }

  bool Run(std::string_view pipeline_text) {
    opt::PassBuilder builder;
    opt::ModuleAnalysisManager mam;
    builder.RegisterAnalyses(mam);
    opt::ModulePassManager mpm;
    std::string error;
    EXPECT_TRUE(builder.BuildPipeline(pipeline_text, mpm, error)) << error;
    opt::PreservedAnalyses pa = mpm.Run(*module_, mam);
    EXPECT_TRUE(ir::VerifyModule(*module_).empty()) << "IR invalid after pipeline";
    return !pa.AllPreserved();
  }   // 之后再跑一个管线时：重建 builder/管理器（分析缓存随 IR 变化失效）

  std::string IR() const {
    std::ostringstream os;
    ir::IRPrinter(os).Print(*module_);
    return os.str();
  }
  /// 只打印一个函数（依赖 IRPrinter::Print(const ir::Function&)，见 observability.md §5）。
  std::string IR(std::string_view function_name) const {
    std::ostringstream os;
    ir::IRPrinter(os).Print(*module_->GetFunction(function_name));
    return os.str();
  }
  ir::Module& module() { return *module_; }
  std::vector<opt::Remark> Remarks() const { return sink_->remarks; }

  static bool Contains(std::string_view ir, std::string_view needle) {
    return ir.find(needle) != std::string_view::npos;
  }
  static size_t Count(std::string_view ir, std::string_view needle) {
    size_t n = 0;
    for (size_t p = ir.find(needle); p != std::string_view::npos; p = ir.find(needle, p + 1)) ++n;
    return n;
  }

  std::unique_ptr<ir::Module> module_;
  std::unique_ptr<CollectingRemarkSink>  sink_;
};
}  // namespace bcc
```

### 4.2 `tests/regression/opt/check_file.hh`

```cpp
namespace bcc::opt_test {

/// FileCheck-lite 的结果。
struct CheckResult {
  bool ok = false;
  std::string failure;      // 首个失败处的上下文
};

/// 用 `check` 文本检查 `actual`（已做空白归一化）。
CheckResult CheckFile(std::string_view actual, std::string_view check);

/// 解析 `// RUN:` 行得到优化器参数；默认 {"-O1"}。
std::vector<std::string> ParseRunLine(std::string_view source);

}  // namespace bcc::opt_test
```

### 4.3 `tests/regression/opt/runner.cc`（骨架）

```cpp
class OptRegressionTest : public ::testing::TestWithParam<std::string> {};
TEST_P(OptRegressionTest, OutputMatchesCheckFile) {
  std::string c_file = GetParam();                   // <TEST_DATA_DIR>/<pass>/<case>.c
  std::string check_file = ReplaceExt(c_file, ".check");
  ASSERT_TRUE(fs::exists(check_file)) << "missing " << check_file;
  auto opts = opt_test::ParseRunLine(ReadFile(c_file));
  std::string ir = RunCompilerOnFile(c_file, opts);  // 同 cc_dump 的前端 + RunOptimizer
  auto result = opt_test::CheckFile(ir, ReadFile(check_file));
  EXPECT_TRUE(result.ok) << c_file << "\n" << result.failure << "\nIR:\n" << ir;
}
INSTANTIATE_TEST_SUITE_P(OptRegression, OptRegressionTest,
                         ::testing::ValuesIn(ListFiles(TEST_DATA_DIR, "*.c")),
                         [](const auto& info) { return TestNameFromFile(info.param); });
```

### 4.4 所有权与调用关系

- `OptTest` 拥有 `module_` 与 remark sink；`Run` 内部的管理器是栈对象。
- `bcc_opt_regression` 可执行文件链接 `bcc_parse + bcc_codegen + bcc_opt`（需要前端）。
- `bcc_opt_test` 链接 `bcc_ir + bcc_opt`（纯 IR 单元测试）以及前端库（需要 `OptTest` 的用例）。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 原因 |
|---|---|---|
| `tests/unittest/opt/opt_test.hh` | 新增 | 夹具 |
| `tests/unittest/opt/reference_eval.hh` | 新增 | 小位宽穷举的参考求值器 |
| `tests/unittest/opt/<pass>_test.cc` | 每个优化文档 §7 新增 | 单元测试 |
| `tests/regression/opt/CMakeLists.txt`、`runner.cc`、`check_file.hh` | 新增 | IR 回归测试 |
| `tests/regression/opt/<pass>/*.c` + `*.check` | 每个优化文档 §7 新增 | 回归用例 |
| `tests/differential/opt_diff_test.sh`、`tests/differential/corpus/` | 新增 | 差分执行 |
| `tests/unittest/opt/verify_each_test.cc` | 新增 | 人为破坏 IR 的假 pass 必须被 `-verify-each` 报告 |
| `tests/CMakeLists.txt` | 修改：`bcc_ir_test`、`bcc_opt_test`、`add_subdirectory(regression/opt)`；每个 target 只调用一次 `gtest_discover_tests` | 接入 |
| `CMakeLists.txt`（根） | 修改：加入 `enable_testing()`；删除 `tests/CMakeLists.txt:12` 的那一行 | **修复 ctest 空跑** |
| `.github/workflows/ci.yml` | 修改：增加 ASan/UBSan 作业；`ctest -L host-clang` 需要宿主 clang（ubuntu-latest 自带） | 自动化 |

`ci.yml` 新增作业的目标形态：

```yaml
  test-sanitizers:
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - run: cmake -S . -B build -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" -DCMAKE_BUILD_TYPE=Debug
      - run: cmake --build build
      - run: ctest --test-dir build --output-on-failure -E host-clang
```

---

## 6. 命令行选项（Command-Line Options）

本层不引入 `cc_dump` 的新选项；它的“命令行”是测试与 CTest 的调用方式。

```sh
# 全部单元测试 + IR 回归测试（不依赖宿主工具链）
ctest --test-dir build --output-on-failure -E host-clang

# 只跑优化器测试
ctest --test-dir build -R 'bcc_opt_test|bcc_opt_regression' --output-on-failure
./build/tests/bcc_opt_test --gtest_filter='Mem2Reg*'

# 差分执行（依赖宿主 clang；标签 host-clang）
ctest --test-dir build -L host-clang --output-on-failure
./tests/differential/opt_diff_test.sh --levels O1,O2 --corpus tests/differential/corpus
./tests/differential/opt_diff_test.sh --update-expected      # 首次生成 *.expected

# LLVM 等价物
llvm-lit -sv llvm/test/Transforms/Mem2Reg/               # 运行该 pass 的全部测试（23.x：按 pass 分目录）
llvm-lit -sv --filter=UninitializedVal llvm/test/Transforms/Mem2Reg/   # 按文件名过滤
```

LLVM 的默认管线本身也有回归测试：`llvm/test/Other/new-pm-defaults.ll`
（断言 `-print-pipeline-passes` 的输出；bcc 对应 `pipeline_test.cc` 的快照断言）。

### 7.5 性能测试与度量方法

| 度量 | 方法 | 工具 |
|---|---|---|
| 编译时间 | `cc_dump -emit-ir -O2 t.c` 的墙钟时间；对比 `-O0` | `hyperfine`（或 `time`），5 次取中位数；预算：`-O2` ≤ 2× `-O0`（前端本身很小时该比例会被放大，同时记录绝对值） |
| 每 pass 耗时 | `-time-passes` | `observability.md` §6 |
| IR 规模变化 | `-stats` 的 `InstrDelta` 行 + 模块级 before/after | `IRStats` |
| 生成代码规模 | `opt -O0/-O2` 输出经 `llc -O0` 汇编后的 `.text` 字节数 | `llvm-readelf -S`、`size` |
| 运行时间 | 用宿主 `clang` 以相同后端选项编译 `-O0` 与优化后的 IR，运行基准程序 | `hyperfine`；语料见差分执行 |
| 语义正确性 | §3.4 的五道防线 | — |

> bcc 尚无原生后端（`overview/implementation-roadmap.md` M3+），所以运行性能只能“固定后端、比较 IR”:
> 两组 IR 都交给同一个 `clang`/`llc`，差异只来自 IR。

---

## 7. 测试与验证方案（Testing & Verification）——本层自身

| 对象 | 用例 | 预期 |
|---|---|---|
| `OptTest::Lower` | 空函数 | 无错误；IR 含 `define` |
| `OptTest::Run` | 管线 `function(noop)`（测试用空 pass，注册名 `noop`） | 返回 `false`；IR 不变 |
| `Count` | `"load i32 load i32"` | 2 |
| `CheckFile` | 各指令 + 正则 + 失败路径 | 与 FileCheck 语义一致 |
| `ParseRunLine` | 有/无 `RUN:` | 默认 `-O1` |
| runner | 一个故意写错的 `.check` | 报告失败位置并附 IR |
| 差分脚本 | 语料中的一个程序 | PASS；`--update-expected` 生成文件 |

---

## 8. 可观测性设计（Observability）

- 回归测试失败时输出：失败的 `CHECK` 行、IR 中最接近的候选行、完整 IR。
- 差分脚本输出表：程序、级别、状态、指令数 before/after、`.text` 字节数 before/after、运行时间比。
- `-stats` 与 `.check` 结合：`stats.check` 断言统计量（`observability.md` §7）。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收 |
|---|---|---|---|
| V0 修复 ctest：`enable_testing()` 上移 | — | 根 CMake 变更 | `ctest --test-dir build` 发现既有 986 个测试 |
| V1 `OptTest` + 空管线路径 | `pass-manager.md`、`pipeline-builder-and-cli.md` | `opt_test.hh` | §7 前两例 |
| V2 `bcc_opt_test` target + ctest 接入 | V1 | CMake | CI 运行 |
| V3 FileCheck-lite + runner + 首批用例（noop） | V2 | `tests/regression/opt/` | §7 第 3–5 例 |
| V4 差分脚本 + 20 个语料程序 | V3 | `tests/differential/` | 语料 100% PASS |
| V5 参考求值器 + 穷举框架 | V1 | `reference_eval.hh` | 能对一条化简规则做 256×256 穷举 |
| V6 ASan/UBSan CI 作业 | V2 | `ci.yml` | 作业通过 |

完成定义：上述用例通过；每个后续优化文档的 §7 都能直接落到 V1/V3/V4 提供的接口上。

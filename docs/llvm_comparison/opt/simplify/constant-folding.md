# 常量折叠（ConstantFolding）

> 在编译期对"操作数全部是常量"的指令求值并替换为常量：整数按模 2^W 环运算，浮点只在
> IEEE 逐位精确时折叠。它不是一个 pass，而是一个**共享机制**：挂在 `IRBuilder` 上（codegen
> 期、所有级别生效，LLVM 的 clang `-O0` 同样如此），并作为自由函数被 InstSimplify、
> InstCombine、SCCP 等后续 pass 复用。
>
> | 项 | 内容 |
> |---|---|
> | 优化名称 | 常量折叠 |
> | 类别 | 化简与常量传播（`docs/llvm_comparison/README.md` 分类 B） |
> | LLVM Pass | 无独立 pass（机制：`llvm::ConstantFolder` / `llvm::ConstantFoldInstruction`；索引登记名 `ConstantFold` / `ConstantFolding`） |
> | 命令行 | `opt` 无独立管线名；效果经 `opt -passes='function(instsimplify,instcombine)'` 观察；clang `-O0` 即生效（IRBuilder 折叠） |
> | 文档类型 | 共享机制（被多数 pass 使用；宿主为 `IRBuilder` 与化简类 pass） |
> | 依赖 | `ir-mutation-foundation.md`（`IRBuilder` 折叠钩子约定、`SetInsertPoint`） |
> | 优先级 | P0 |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 优化原理（Optimization Overview）

### 1.1 名称、目标与基本原理

**名称**：Constant Folding（常量折叠 / 常量求值）。

**目标**：把"编译期就能算出结果"的运算从运行时挪到编译期：(1) 直接减少指令
（`mul i32 2, 3` + `add i32 1, %mul` → `i32 7`）；(2) 为下游优化提供最强事实——`if (1)`
能被化简为无条件跳转，前提是 `icmp ne i32 1, 0` 先被折成 `true`（F12）；(3) 让 `-O0`
也不携带"可算而未算"的垃圾——clang 23.1.8 `-O0` 对 §1.3 的样例输出 `store i32 7`。

**基本原理**：对一条指令，若其全部操作数都是常量（bcc 中即 `Value::IsConstant()` 为真的
`ir::Constant` 子类），按类型的语义直接求值：

- **整数**（`i1/i8/i16/i32/i64`）：按模 2^W 环运算（两个补码位型相加/乘后截断到 W 位），
  与运行期硬件语义逐位一致——即使 C 源程序里是有符号溢出，IR 层折叠仍合法（红线 R2：
  `nsw` 不存在与否不影响"模环等价"）。除法/取余/移位三个例外见 §1.2。
- **浮点**（`float/double`）：两个 FP 常量的 IEEE 运算结果是唯一确定的（同一舍入模式、
  无 fast-math），逐位可预测，因此可折叠；结果为 NaN 时不折叠（载荷不可移植，见 §3.5）。
- **比较**：两个整数常量的 `icmp`（10 谓词）、两个 FP 常量的 `fcmp`（6 谓词）直接按谓词
  求值；指针常量只有 `null`（`ConstantNullPtr`），只折叠 `eq/ne`（指针同一性）。
- **cast**：`trunc/zext/sext/fptrunc/fpext/fptosi/fptoui/sitofp/uitofp/ptrtoint/inttoptr`
  在源值为常量时逐位转换（`float↔int` 走 `APFloat::ConvertToInteger` / `ConvertFromAPInt`）。

**适用场景**：codegen 发射期的每一条 `CreateBinOp`/`CreateICmp`/`CreateCast`（`-O0` 也生效）；
以及优化 pass 对既有指令的折叠查询（`ConstantFoldInstruction`）。

### 1.2 触发条件、前置条件与限制

**触发条件**（全部满足）：

| # | 条件 | 说明 |
|---|---|---|
| C1 | 指令是纯值运算：整数二元、FP 二元、`icmp`/`fcmp`、cast | `load/store/call/br` 等不折叠；bcc 无 `select`/向量/intrinsic（F15），对应规则整体不存在 |
| C2 | 全部操作数 `IsConstant()` | 常量由 `IRContext` 驻留（`include/bcc/ir/ir_context.hh:105-114`），同一常量指针唯一，相等性即指针相等 |
| C3 | 求值结果可表示为 bcc 的常量类 | 见限制 L2（GEP 不可折叠） |

**整数例外（与 LLVM 一致，改写为 bcc 的 `undef`）**：

| 运算 | 操作数 | LLVM 23 结果 | bcc 结果（无 poison） |
|---|---|---|---|
| `sdiv/udiv` | 除数为 0 | poison（`llvm/lib/IR/ConstantFold.cpp:766-769`） | `undef`（红线 R5） |
| `srem/urem` | 除数为 0 | poison（`:770-774`） | `undef` |
| `sdiv` | `INT_MIN / -1` | poison（`:847-849` 一带：`C1V.isMinSignedValue() && C2V.isAllOnes()`） | `undef` |
| `shl/lshr/ashr` | 移位量 ≥ 位宽 | poison（`:868-876`） | `undef` |

**限制**：

- **L1 无 fast-math（红线 R3）**：只折叠 IEEE 精确的 FP 运算；`x * 1.0`、`x + 0.0`、
  再结合、`x/x → 1` 一律不做（这些属于 InstSimplify/InstCombine 的"非 FP 常量"化简，
  其中多数在 R3 下对 FP 也非法，见 `instruction-simplification-instsimplify.md` §3.2）。
- **L2 不折叠 GEP**：LLVM 把常量 GEP 折成 `ConstantExpr`（`llvm/include/llvm/IR/ConstantFolder.h:107-118`），
  bcc 没有常量表达式（F15），常量 GEP 无法落成任何现有 `Value`；GEP 的化简（如
  `gep p, 0 → p`、GEP-of-GEP 合并）归 InstSimplify/InstCombine（以指令换指令，不需要常量表达式）。
  见 `ir-extensions-roadmap.md`（若将来引入常量表达式，再启用 LLVM 的
  `ConstantFoldGetElementPtr` 等价物，`llvm/lib/IR/ConstantFold.cpp:1349`）。
- **L3 `fcmp` 仅 6 谓词**（`oeq une olt ole ogt oge`，`include/bcc/ir/instruction.hh:220-225`），
  无 `ueq/uno` 等；NaN 语义仍按 IEEE：ordered 谓词遇 NaN 为 false，`une` 遇 NaN 为 true。
- **L4 无 `nsw/nuw/exact`**（F13）：折叠结果与带标志时相同（常量折叠本来就不依赖标志），
  但"常量折叠 + 标志推导"的联动（如 LLVM `getFoldedAdd` 的 NSW 传播）不存在。
- **L5 类型宽度打表**：仅 `i1/i8/i16/i32/i64`、`float/double`（F19）；`APInt` 位宽由
  `IntegerType::GetBits()`（`include/bcc/ir/type.hh:65`）给出，不设任意位宽缓存。

### 1.3 优化前后 IR 对比

**(a) 优化前：真实 bcc `-O0` 输出**（`bcc-cc1 -emit-ir /tmp/optdoc/wave1_a1/constant_folding.c`，
样例源码与全文 IR 见 `/tmp/optdoc/wave1_a1/`；这里截取 `fold_arith` 与 `fold_fp` 的入口块，
未改写任何指令）：

```llvm
define i32 @fold_arith() {
entry:
  %retval = alloca i32, align 4
  %a = alloca i32, align 4
  %b = alloca i32, align 4
  %c = alloca i32, align 4
  %mul = mul i32 2, 3
  %add = add i32 1, %mul
  store i32 %add, ptr %a, align 4
  %neg = sub i32 0, 7
  store i32 %neg, ptr %b, align 4
  %sdiv = sdiv i32 12, 4
  store i32 %sdiv, ptr %c, align 4
  %0 = load i32, ptr %a, align 4
  %1 = load i32, ptr %b, align 4
  %add1 = add i32 %0, %1
  %2 = load i32, ptr %c, align 4
  %add2 = add i32 %add1, %2
  store i32 %add2, ptr %retval, align 4
  br label %return
  ...
```

注意 `%neg = sub i32 0, 7`：一元负号由 codegen 发射为 `sub`（`src/codegen/codegen_expr_scalar.cc`），
builder 不折叠（F8）。

**(b) LLVM 23.1.8 实测**（`opt -S -passes='function(mem2reg,instsimplify,instcombine,simplifycfg)'
constant_folding.o0.ll`；常量折叠由 instsimplify/instcombine 内部的 `ConstantFold*` 调用完成，
mem2reg/simplifycfg 只负责消除 alloca 与死块，使结果直观）：

```llvm
define i32 @fold_arith() {
entry:
  ret i32 3
}

define i32 @fold_u() {
entry:
  ret i32 5
}

define float @fold_fp() {
entry:
  ret float 3.500000e+00
}
```

三个函数整体折叠成常量返回（1+2·3-7+12/4 = 3；10%3<<2|1 = 5；1.5·2+0.5 = 3.5）。

**旁证（clang `-O0` 即折叠）**：`clang-23 -O0 -S -emit-llvm` 对同一源文件输出
`store i32 7`、`store i32 -7`、`store i32 3`、`store float 3.000000e+00`——因为 clang 的
codegen 用 `ConstantFolder` 挂在 `IRBuilder` 上（`llvm/include/llvm/IR/IRBuilder.h:2891`
的默认模板参数），常量运算在发射期就折掉了。这正是 bcc 的目标形态。

**(c) bcc 目标 IR**（设计目标，非现状：`IRBuilder` 折叠开启后的 `-O0` 输出；`%mul/%add/%neg/%sdiv`
不再出现；对 `%a/%b/%c` 的 `load` 仍在——变量提升是 mem2reg 的事）：

```llvm
define i32 @fold_arith() {
entry:
  %retval = alloca i32, align 4
  %a = alloca i32, align 4
  %b = alloca i32, align 4
  %c = alloca i32, align 4
  store i32 7, ptr %a, align 4
  store i32 -7, ptr %b, align 4
  store i32 3, ptr %c, align 4
  %0 = load i32, ptr %a, align 4
  %1 = load i32, ptr %b, align 4
  %add1 = add i32 %0, %1
  %2 = load i32, ptr %c, align 4
  %add2 = add i32 %add1, %2
  store i32 %add2, ptr %retval, align 4
  br label %return

3:
  br label %return

return:
  %4 = load i32, ptr %retval, align 4
  ret i32 %4
}
```

### 1.4 对编译时间、运行性能与代码体积的影响

| 维度 | 方向 | 量级与依据 |
|---|---|---|
| 编译时间 | 略增（codegen 期） | 折叠只发生在"操作数全为常量"的指令上，一次 `APInt`/`APFloat` 运算 + 一次 `IRContext` 查表；总量与源程序中常量表达式数量成正比。作为交换，下游每条被折掉的指令都不再进入 pass 工作表（LLVM 实测口径：instcombine 的 `NumConstProp` 统计量，`llvm/lib/Transforms/InstCombine/InstructionCombining.cpp:126`） |
| IR 规模 | 减少 | §1.3 样例：`fold_arith` 少 4 条、`fold_u` 少 3 条、`fold_fp` 少 2 条；规模化依据是 LLVM 的 `instcombine-NumConstProp`（每条常量折叠计 1） |
| 运行性能 | 提升（通过后端） | 被折掉的指令不再执行；更重要的是常量为下游化简提供输入（F12 的 `if(1)` 链条） |
| 代码体积 | 减小 | 指令数直接下降；`-O0` 常量表达式（如数组维度计算经 `sdiv` 等）在 IR 层消失 |

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 Pass 名称与源码路径

不是 pass，而是三层结构（路径相对 `llvm-project` 根，全部在 release/23.x 核实）：

| 层 | 路径 | 内容 |
|---|---|---|
| IRBuilder 钩子接口 | `llvm/include/llvm/IR/IRBuilderFolder.h` | `IRBuilderFolder` 抽象类：`FoldBinOp`/`FoldCmp`/`FoldCast`…，`IRBuilderBase` 持有它（`llvm/include/llvm/IR/IRBuilder.h:123`） |
| 最小折叠实现 | `llvm/include/llvm/IR/ConstantFolder.h` | `class ConstantFolder final : public IRBuilderFolder`（:31）；`FoldBinOp` :44、`FoldNoWrapBinOp` :69、`FoldCmp` :99、`FoldGEP` :107、`FoldSelect` :122。常量二元走 `ConstantExpr::get`（:50）或 `ConstantFoldBinaryInstruction`（:51）；文件头注释明确"对一般折叠请用 `llvm/Analysis/ConstantFolding.h`"（:10-13） |
| IR 层求值引擎 | `llvm/include/llvm/IR/ConstantFold.h`、`llvm/lib/IR/ConstantFold.cpp`（1380 行） | 与 DataLayout 无关的求值：`ConstantFoldCastInstruction` :163、`ConstantFoldSelectInstruction` :295、`ConstantFoldBinaryInstruction` :637、`ConstantFoldCompareInstruction` :1135、`ConstantFoldGetElementPtr` :1349、`FoldBitCast` :63 |
| Analysis 层折叠入口 | `llvm/include/llvm/Analysis/ConstantFolding.h`、`llvm/lib/Analysis/ConstantFolding.cpp`（4979 行） | 带类型大小信息的入口：`ConstantFoldInstruction` :1267（声明 `llvm/include/llvm/Analysis/ConstantFolding.h:59`）、`ConstantFoldConstant` :1316（:65）、`ConstantFoldCompareInstOperands` :1331（:88）、`ConstantFoldBinaryOpOperands` :1452（:99）、`ConstantFoldCastOperand` :1616（:124） |

注册表：无（`PassRegistry.def` 中不存在 `constantfolding` 之类的 pass；与本机制相关的
pass 是 `FUNCTION_PASS("instsimplify", InstSimplifyPass())`（`llvm/lib/Passes/PassRegistry.def:470`）
和 `"instcombine", "InstCombinePass"`（:627））。

### 2.2 核心算法与关键数据结构

- **两份引擎、一个分发**：`lib/IR/ConstantFold.cpp` 只依赖 `APInt`/`APFloat` 做逐位精确的
  标量求值；`lib/Analysis/ConstantFolding.cpp` 在其上加类型大小（GEP 偏移、位宽截断、
  `DataLayout`）与 undef/poison 策略。入口 `ConstantFoldInstruction`（`ConstantFolding.cpp:1267`）
  按 opcode 分发到 `ConstantFoldBinaryOpOperands`（:1452）、`ConstantFoldCompareInstOperands`
  （:1331）、`ConstantFoldCastOperand`（:1616）、GEP、`select` 等。
- **undef 传播**（`llvm/lib/IR/ConstantFold.cpp:659-693`）：`ConstantFoldBinaryInstruction`
  入口统一处理 `X op undef`——按运算折叠为常量/undef/不折叠（`and X, undef → 0`、
  `or X, undef → -1` :709）。bcc 策略见 §3.2。
- **整数求值**：`ConstantInt` 对经 `APInt`（`:852-877` 的 And/Or/Xor/移位与除法分支）；
  移位量 `C2V.ult(C1V.getBitWidth())` 不满足即 poison（:868-876）。**浮点求值**（`:883-901`）：
  `APFloat` 的 add/subtract/multiply/divide（`rmNearestTiesToEven`）。
- **bcc 侧对照**：`bcc::APInt`（`include/bcc/support/apint.hh:26`；`Shl/LShr/AShr` :444-446、
  `UDiv/URem/SDiv/SRem` :470-473、`GetSignedMinValue` :61）；`bcc::APFloat`
  （`include/bcc/support/apfloat.hh:160`；`Add/Sub/Mul/Div` :267-277、`Compare` :301、
  `IsNaN` :261、`FloatFormat kFloat/kDouble` :144-148）。

### 2.3 执行流程

以 `IRBuilder::Create<Op>` 为例（clang codegen 的路径，也是 bcc 的目标路径）：

```
IRBuilderBase::CreateBinOp(op, LHS, RHS)
  → Folder.FoldBinOp(op, LHS, RHS)                    # ConstantFolder.h:44
      → 两个操作数都是 Constant?
          → ConstantExpr::get(op, LC, RC)             # 常量表达式（bcc 无此物）
            或 ConstantFoldBinaryInstruction(op, LC, RC)   # ConstantFold.cpp:637
      → 否则返回 nullptr → IRBuilder 落一条真实指令
```

以优化 pass 为例（InstSimplify 查询路径）：

```
simplifyICmpInst(Pred, LHS, RHS, Q)                   # InstructionSimplify.cpp:3863
  → LHS/RHS 都是 Constant → ConstantFoldCompareInstOperands(...)   # :3869 → ConstantFolding.cpp:1331
      → ConstantFoldCompareInstruction(...)           # IR/ConstantFold.cpp:1135
```

### 2.4 依赖的 Analysis Pass 与 Transformation Pass

| 依赖 | 类型 | 说明 |
|---|---|---|
| 无分析依赖 | — | `lib/IR/ConstantFold.cpp` 只需 APInt/APFloat；Analysis 层额外需要 `DataLayout` 与 `TargetLibraryInfo`（libcall 折叠，bcc 无对应物） |
| 被谁使用 | 变换/查询 | `InstSimplify`（`InstructionSimplify.cpp:582`：`simplifyBinOp` 内 `ConstantFoldBinaryOpOperands`；`:3869`：icmp）、`InstCombine`（经 `InstSimplifyFolder`，`llvm/include/llvm/Analysis/InstSimplifyFolder.h`）、SCCP、GlobalOpt、`Interpreter` 等 |

### 2.5 在 Pass Pipeline 中的位置

机制本身不是管线成员，"级别"体现为调用它的 pass 的级别（`/tmp/optdoc/pipelines/` 实测：

- `-O0`：无化简 pass，但 clang codegen 的 IRBuilder 折叠照常发生（§1.3 (b) 旁证）。
- `-O1`/`-O2`/`-O3`：`instsimplify` 出现 2 次、`instcombine` 出现 8 次（O1）/9 次（O2/O3），
  复现命令：

  ```sh
  grep -o 'instsimplify' /tmp/optdoc/pipelines/O1.txt | wc -l     # 2（含 loop-instsimplify）
  grep -o 'instcombine' /tmp/optdoc/pipelines/O1.txt | wc -l      # 8；O2/O3 为 9
  ```

bcc 的归属（与 LLVM 同构）：IRBuilder 折叠 = **所有级别**（含 `-O0`，`optimizer-architecture.md`
§4.2 明确"-O0 输出除 IRBuilder 常量折叠外保持现状"）；`ConstantFoldInstruction` 查询 =
随 `instsimplify`/`instcombine` 运行（O1+）。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 现状分析：可复用部分与需新增能力

**现有、可直接复用**（已逐项核实）：

| 现有 | 位置 | 在本机制中的角色 |
|---|---|---|
| 常量类与位型存储：`ConstantInt`（raw 位型 `GetValue`/`GetSExtValue`）、`ConstantFP`（double 存储，float 型常量值精确可表） | `include/bcc/ir/value.hh:104-121`、`:125-138` | 求值的输入与输出 |
| 常量驻留：`GetInt/GetFP/GetNullPtr/GetUndef` 及 intern 表 | `include/bcc/ir/ir_context.hh:64-72`、`:105-114` | 折叠结果复用已有常量对象；相等性即指针相等 |
| `i1` 常量打印 `true/false`、FP 打印十六进制位型 | `src/ir/ir_printer.cc:324-334` | 测试断言依据 |
| `IntegerType::GetBits`、`ArrayType::GetNumElements`、`StructType::GetSize/GetAlign/GetFields` | `include/bcc/ir/type.hh:65`、`:81`、`:106-107` | 位宽与类型大小来源（替代 LLVM `DataLayout`） |
| `APInt`/`APFloat` 全套算术 | `include/bcc/support/apint.hh:26`、`include/bcc/support/apfloat.hh:160` | 唯一合法算术后端（BRIEF §8） |
| `Opcode`、`CmpPredicate` 与 `IsBinaryOp/IsCast` 判定 | `include/bcc/ir/instruction.hh:15-64`、`:220-225`、`:86-96` | 分发依据 |
| `IRBuilder` 不折叠的现状与插入点 | `include/bcc/ir/ir_builder.hh:73-78`、`:26` | 折叠钩子的挂接点 |
| `-O0` 形态证据：负号/取反/逻辑非发射 | `src/codegen/codegen_expr_scalar.cc` 中的 `EmitUnaryOperator` 和 `EmitScalarToBool` | 折叠的第一批受益者 |

**需要新增（全部为提案；定义见 §4）**：

| 需要 | 层 | 状态 |
|---|---|---|
| `include/bcc/ir/constant_fold.hh` + `src/ir/constant_fold.cc`：标量求值引擎（`bcc::ir`） | `bcc_ir` | 新增 |
| `include/bcc/ir/ir_builder_folder.hh`：`IRBuilderFolder` 抽象 + `ConstantFolder` 默认实现 | `bcc_ir` | 新增（接口约定来自 `ir-mutation-foundation.md` §4.6 的 `IRBuilder(ctx, fold_constants)`） |
| `bcc::opt::ConstantFoldInstruction` 系列自由函数（包一层 `IRContext` intern 与 opcode 分发） | `bcc_opt` | 新增 |
| `bcc_ir` 链接 `bcc_support`（目前不依赖，`src/CMakeLists.txt:142-148` 的 `bcc_ir` 无 `target_link_libraries`） | CMake | 新增依赖 |
| 折叠统计与 `-stats` 接入 | `bcc_opt` | 新增（`observability.md` §4.1） |

### 3.2 设计取舍（与 LLVM 的差异）

| 方面 | LLVM | bcc | 理由 |
|---|---|---|---|
| 引擎份数 | 两份（IR 层无 DL + Analysis 层带 DL） | **一份**（`bcc::ir` 引擎），类型大小直接来自 `IntegerType::GetBits` / `StructType::GetSize` | bcc 类型自带 size/align（`include/bcc/ir/type.hh:94-128`），不存在独立 DataLayout |
| 常量 GEP | 折成 `ConstantExpr`（`ConstantFolder.h:107-118`） | **不折叠**（无 ConstantExpr，F15） | 无法落成常量对象；GEP 化简移交 InstSimplify（指令换指令） |
| 除 0 / 移位越界 / INT_MIN÷(-1) | poison | `undef` | bcc 无 poison（F15）；红线 R5 允许把这类 UB 结果定为 `undef` |
| `X op undef` | 按运算折叠成常量/undef/poison（`ConstantFold.cpp:659-693`） | 保守规则：仅 `and X, undef → 0`、`or X, undef → -1`（同 LLVM）；其余二元一律返回 nullptr（不折叠） | LLVM 的其余规则以 poison 为返回值；bcc 返回值类型受限，先做最稳子集，其余交给 InstSimplify 的 undef 规则 |
| FP 折叠范围 | 两个 FP 常量直接 APFloat 运算（`:883-901`），含 NaN 结果 | 相同，但**结果为 NaN 时不折叠**（返回 nullptr） | NaN 载荷不可移植（APFloat 的 NaN 载荷规则与硬件可能不同）；R3 要求逐位等价 |
| libcall 折叠（`sin(2.0)` 等） | `ConstantFoldCall` + TLI | 无 | bcc 无 intrinsic/libcall（F15） |
| 向量/`ConstantExpr`/fast-math 分支 | 大量 | 不存在 | F15 / R3 |
| 钩子粒度 | `IRBuilderFolder` 虚接口，可换 `TargetFolder`/`InstSimplifyFolder` | 同名虚接口，但默认只提供 `ConstantFolder`（全折叠）与 `NoFoldFolder`（现状） | 一期不需要 target 信息；保留接口以便将来挂 InstSimplifyFolder 等价物 |

### 3.3 算法流程

```
FoldScalarBinOp(op, lhs, rhs) → const Constant* | nullptr:
  1. lhs/rhs 均为 Constant? 否 → nullptr
  2. 均为 ConstantInt（同宽 W = GetBits()）:
       a = APInt(W, lhs.GetValue()); b = APInt(W, rhs.GetValue())
       add/sub/mul/and/or/xor → r = a±b 等（APInt 已按 W 截断）
       sdiv/udiv/srem/urem:
           b == 0 → 返回 GetUndef(type)
           sdiv 且 a == GetSignedMinValue(W) 且 b == all-ones → GetUndef(type)
           否则 SDiv/UDiv/SRem/URem
       shl/lshr/ashr: b.uge(W) → GetUndef(type)；否则 Shl/LShr/AShr(b)
  3. 均为 ConstantFP（同类型）:
       fa = APFloat(fmt, lhs.GetValue()); fb = APFloat(fmt, rhs.GetValue())
       r = fa.Add/Sub/Mul/Div(fb, nullptr, kNearestEven)
       r.IsNaN() → nullptr（不折叠）
       否则 GetFP(type, r 转 double 的精确值)      # kFloat 时结果须先按 float 舍入
  4. 混有 ConstantUndef:
       and → lhs 侧常量 & undef → GetInt(type, 0)
       or  → GetInt(type, ~0)
       其余 → nullptr
  5. 其余类型组合 → nullptr

FoldScalarCmp(op ∈ {icmp, fcmp}, pred, lhs, rhs) → ConstantInt(i1) | nullptr:
  icmp:
    两 ConstantInt: 按 pred 比较有符号/无符号值 → GetInt1(result)
    两指针: 仅 kEQ/kNE 可折叠（null 对 null / 同一 GlobalValue 对象 → 相等）；
            其余谓词 → nullptr
    混有 undef: kEQ/kNE → GetInt1(false)? —— 不可判定 → nullptr（保守）
  fcmp: 两 ConstantFP: APFloat::Compare →
    oeq: kEqual；une: !(kEqual)；olt/ole/ogt/oge 按 CmpResult；kUnordered 时
    ordered 谓词全 false、une true → GetInt1(result)

FoldScalarCast(op, v, dest) → Constant | nullptr:
  v 为 ConstantInt:
    trunc/zext/sext: APInt Trunc/ZExt/SExt 到 dest.GetBits() → GetInt(dest, r)
    sitofp/uitofp: APFloat(kFloat/kDouble, ...) 经 ConvertFromAPInt → GetFP
    fptrunc/fpext/fptosi/fptoui: 源必须是 FP（见下）
  v 为 ConstantFP:
    fptrunc/fpext: 换 FloatFormat 精确转换；结果 NaN → nullptr
    fptosi/fptoui: ConvertToInteger(dest.GetBits(), signed, kTowardZero) → GetInt
    int 型目标外的组合 → nullptr
  v 为 ConstantNullPtr: ptrtoint → GetInt(dest, 0)
  v 为 ConstantUndef: → GetUndef(dest)      # undef 的 cast 仍是 undef
```

### 3.4 关键伪代码

```cpp
// include/bcc/ir/constant_fold.hh —— bcc_ir 层引擎（新增）
namespace bcc::ir {

/// 两个标量常量的二元运算；返回驻留常量或 nullptr（不折叠）。
/// 整数模 2^W；除 0 / INT_MIN÷(-1) / 移位越界 → undef；FP 仅 IEEE 精确且非 NaN。
const Constant* FoldScalarBinOp(Opcode op, const Value* lhs, const Value* rhs);

/// icmp/fcmp（10 整数谓词 + 6 FP 谓词；指针仅 eq/ne）。
const Constant* FoldScalarCmp(Opcode op, CmpPredicate pred,
                              const Value* lhs, const Value* rhs);

/// 11 种 cast（trunc..inttoptr）。
const Constant* FoldScalarCast(Opcode op, const Value* v, const Type* dest);

}  // namespace bcc::ir
```

```cpp
// src/ir/constant_fold.cc —— 整数分支（示意；FP/Cast 同理）
const Constant* FoldScalarBinOp(Opcode op, const Value* lhs, const Value* rhs) {
  const auto* ci1 = lhs->As<ConstantInt>();
  const auto* ci2 = rhs->As<ConstantInt>();
  if (ci1 && ci2) {
    const auto* ty = ci1->GetType()->As<IntegerType>();
    const unsigned w = ty->GetBits();
    APInt a(w, ci1->GetValue()), b(w, ci2->GetValue());
    switch (op) {
      case Opcode::kAdd: return Intern(ty, a + b);
      case Opcode::kSub: return Intern(ty, a - b);
      case Opcode::kMul: return Intern(ty, a * b);
      case Opcode::kSDiv:
        if (b.isZero()) return UndefOf(ty);                    // R5
        if (a == APInt::GetSignedMinValue(w) && b.isAllOnes())
          return UndefOf(ty);                                  // R5（LLVM 此处为 poison）
        return Intern(ty, a.SDiv(b));
      case Opcode::kShl:
      case Opcode::kLShr:
      case Opcode::kAShr:
        if (b.uge(w)) return UndefOf(ty);                      // R5
        return op == Opcode::kShl ? Intern(ty, a.Shl(b.getZExtValue()))
             : op == Opcode::kLShr ? Intern(ty, a.LShr(b.getZExtValue()))
                                   : Intern(ty, a.AShr(b.getZExtValue()));
      default: break;   // kAnd/kOr/kXor/udiv/urem 同型
    }
    return nullptr;
  }
  // ConstantFP 分支：APFloat::Add/Sub/Mul/Div + IsNaN 拒折 …
  // undef 混合分支：and→0、or→全 1，其余不折 …
  return nullptr;
}
```

```cpp
// include/bcc/opt/simplify/constant_fold.hh —— bcc_opt 层入口（新增）
namespace bcc::opt {

/// llvm::ConstantFoldInstruction 的等价物：对一条已有指令尝试常量折叠，
/// 返回 IRContext 驻留的常量（可能就是折叠前的值本身？否——仅当整体可折）或 nullptr。
/// inst 可以是任意 opcode；只有纯值运算且操作数全常量时才可能折叠。
const ir::Value* ConstantFoldInstruction(const ir::Instruction& inst,
                                         ir::IRContext& ctx);

/// 单项入口（供 InstSimplify 的化简函数复用，llvm::ConstantFoldBinaryOpOperands 风格）。
const ir::Value* ConstantFoldBinOp(ir::Opcode op, const ir::Value* lhs,
                                   const ir::Value* rhs, ir::IRContext& ctx);
const ir::Value* ConstantFoldCmp(ir::Opcode op, ir::CmpPredicate pred,
                                 const ir::Value* lhs, const ir::Value* rhs,
                                 ir::IRContext& ctx);
const ir::Value* ConstantFoldCast(ir::Opcode op, const ir::Value* v,
                                  const ir::Type* dest, ir::IRContext& ctx);
}  // namespace bcc::opt
```

```cpp
// IRBuilder 挂接（ir-mutation-foundation.md §4.6 的 fold_constants 落地）
IRBuilder::IRBuilder(IRContext& ctx, bool fold_constants)
    : ctx_(ctx), folder_(fold_constants ? &kConstantFolder : &kNoFoldFolder) {}

// CreateBinOp 等在 fold_constants=true 时先问 folder_；命中即返回常量——
// 返回类型需调整为 const Value*（E1，见 §3.5），实现走 Create*Folded 变体。
```

### 3.5 技术难点、边界条件与潜在风险

| # | 难点/边界 | 处理 |
|---|---|---|
| E1 | **codegen 期望指令返回值**：`CreateBinOp` 等现返回 `BinaryOperator*`，折叠结果是 `const Constant*` | 三个方案：(a) codegen 端改用 `const Value*` 接收（涉及 `codegen_expr.cc` 多处局部变量类型，不动 IR 类）；(b) 新增 `IRBuilder::CreateBinOpFolded` 系列，默认 `Create*` 保持不折、由开关代码路径调用；(c) 让 IRBuilder 在折叠成功时仍创建指令并立即 RAUW+删除（依赖 `ir-mutation-foundation.md`）。**选择 (a)+(b)**：`Create*Folded` 变体返回 `const Value*`，codegen 逐步切换；避免"先建后删"的抖动 |
| E2 | **float 精度**：`ConstantFP` 以 double 存储 float 常量（`include/bcc/ir/value.hh:123-124` 注释） | float 运算必须以 `FloatFormat kFloat`（`apfloat.hh:145`）求值后再转回 double 存储；直接用 double 算会产生双精度舍入差异（例如 `1.0f/3.0f*3.0f` 类） |
| E3 | **NaN 拒折**的代价 | 少数源程序（`0.0f/0.0f`）在 `-O0` 保留 NaN 除法指令；后续 instsimplify 同样拒折，行为与硬件一致（硬件 NaN 载荷也不可移植），合法 |
| E4 | **`undef` 传播过强**（R5） | 把 `X / 0` 折成 `undef` 是合法的（原表达式本身 UB）；但"把 undef 当任意值继续折叠成具体常量"只在 LLVM 证明过 poison 语义，bcc 保守不折（§3.2） |
| E5 | **不可达块**（R4） | 折叠是纯局部的、与 CFG 无关；不可达块中的常量指令同样折叠，无误 |
| E6 | **volatile**（R1） | 纯值运算不涉及内存；不适用 |
| E7 | **驻留表并发/生命周期** | `IRContext` 常量表在单线程 codegen/pass 中使用，与现状一致；折叠结果与输入常量同生命周期（由 `Module` 的 `IRContext` 持有） |
| E8 | **`-O0` 输出变化** | IRBuilder 折叠改变 `-O0` 文本输出——这是设计目标（`optimizer-architecture.md` §4.2 已注明），但 `ir-mutation-foundation.md` §7.3 "字节级不变"的验收**不适用于本机制之后**的 codegen；顺序上以 mutation foundation 先落地为前提 |

**风险**：最大的实现风险是 E1（返回类型调整波及 codegen）。缓解：`Create*Folded` 变体
先行，`fold_constants` 默认关闭，等 codegen 切换完成后再默认开启（§9 分两个里程碑）。

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

### 4.1 新增或修改的数据结构

无新的 IR 数据结构——折叠的输入输出都是现有 `ir::Constant` 子类（`include/bcc/ir/value.hh:93-209`）。
新增的是三个**机制类**：

```cpp
// include/bcc/ir/ir_builder_folder.hh（新增，bcc_ir）
#pragma once
#include "bcc/ir/instruction.hh"

namespace bcc::ir {

/// llvm::IRBuilderFolder 的等价物：IRBuilder 创建指令前先询问是否折叠。
/// 默认全部返回 nullptr（= 现状不折叠）。
class IRBuilderFolder {
 public:
  virtual ~IRBuilderFolder() = default;
  virtual const Value* FoldBinOp(Opcode op, const Value* lhs,
                                 const Value* rhs) const { return nullptr; }
  virtual const Value* FoldCmp(Opcode op, CmpPredicate pred, const Value* lhs,
                               const Value* rhs) const { return nullptr; }
  virtual const Value* FoldCast(Opcode op, const Value* v,
                                const Type* dest) const { return nullptr; }
};

/// 全折叠实现（llvm::ConstantFolder 的等价物）：三个 Fold* 直通
/// bcc::ir::FoldScalar* 引擎。无状态，可全局共享一份。
class ConstantFolder final : public IRBuilderFolder {
 public:
  const Value* FoldBinOp(Opcode op, const Value* lhs, const Value* rhs) const override;
  const Value* FoldCmp(Opcode op, CmpPredicate pred, const Value* lhs,
                       const Value* rhs) const override;
  const Value* FoldCast(Opcode op, const Value* v, const Type* dest) const override;
};

/// 现状等价物（显式命名，供 IRBuilder(ctx, /*fold=*/false) 使用）。
using NoFoldFolder = IRBuilderFolder;

/// 引擎直接入口（§3.4 的声明所在头文件：bcc/ir/constant_fold.hh）。
const Constant* FoldScalarBinOp(Opcode op, const Value* lhs, const Value* rhs);
const Constant* FoldScalarCmp(Opcode op, CmpPredicate pred,
                              const Value* lhs, const Value* rhs);
const Constant* FoldScalarCast(Opcode op, const Value* v, const Type* dest);

}  // namespace bcc::ir
```

`IRBuilder`（`include/bcc/ir/ir_builder.hh:22`）的修改（签名与
`ir-mutation-foundation.md` §4.6 的契约一致）：

```cpp
class IRBuilder {
 public:
  /// fold_constants=true 时创建路径全部走 ir::ConstantFolder（-O0 也生效）。
  explicit IRBuilder(IRContext& ctx, bool fold_constants = false);
  …
 private:
  bool fold_constants_ = false;
};
```

### 4.2 Pass 与内部类定义

机制不是 pass：不定义 `Run`/`kName`，不进 `PassManager`。唯一需要新增的"类"是
`bcc::opt` 层的自由函数组（§3.4 第三块）与统计：

```cpp
// src/opt/simplify/constant_fold.cc（新增，bcc_opt）
#define DEBUG_TYPE "constant-fold"
STATISTIC(NumFolded, "Number of instructions constant-folded");
STATISTIC(NumFoldedInt, "Number of integer folds");
STATISTIC(NumFoldedFP, "Number of exact IEEE FP folds");
STATISTIC(NumFoldedToUndef, "Number of folds to undef (div0, bad shift, ...)");
STATISTIC(NumFPRejected, "Number of FP folds rejected (NaN result)");
```

### 4.3 所有权、生命周期、模块依赖与调用关系

- `IRBuilderFolder` / `ConstantFolder` 无状态、无所有权；`IRBuilder` 持有指针，指向
  静态单例。
- 引擎函数是纯函数：输入 `const Value*`，输出 `const Constant*`（由 `IRContext` intern
  持有，生命周期同 `Module`，`include/bcc/ir/module.hh:72`）。
- 模块依赖（新增）：`bcc_ir → bcc_support`（APInt/APFloat）；`bcc_opt → bcc_ir`（既有
  约束，`optimizer-architecture.md` §4.1）。
- 调用关系：
  `IRBuilder::CreateBinOp → IRBuilderFolder::FoldBinOp → ir::FoldScalarBinOp → APInt/APFloat`；
  `InstSimplify/InstCombine → bcc::opt::ConstantFoldInstruction → ir::FoldScalar*`；
  `codegen（fold_constants=true）→ ConstantFolder → 引擎`。

### 4.4 关键 API 使用示例

```cpp
// 1) codegen 期：IRBuilder 折叠（目标：-O0 输出即含 store i32 7）
ir::IRBuilder b(ctx, /*fold_constants=*/true);
const ir::Value* seven = b.CreateBinOp(ir::Opcode::kAdd, ctx.GetInt32(1),
                                       ctx.GetInt32(2 * 3), "add");
// seven == ctx.GetInt32(7)（指针相等：驻留保证）
```

```cpp
// 2) pass 期：对既有指令折叠并替换
if (const ir::Value* c = bcc::opt::ConstantFoldInstruction(*inst, ctx)) {
  inst->ReplaceAllUsesWith(c);                 // ir-mutation-foundation.md §4.2
  inst->GetParent()->EraseInstruction(inst);
  ++opt::NumFolded;
}
```

```cpp
// 3) InstSimplify 内部：化简 add 前，先问常量折叠（LLVM InstructionSimplify.cpp:582 同构）
const ir::Value* c = bcc::opt::ConstantFoldBinOp(ir::Opcode::kAdd, lhs, rhs, ctx);
if (!c) c = SimplifyAdd(lhs, rhs, query);      // 本文档之后的 instsimplify 文档定义
```

---

## 5. 文件变更清单（File Changes）

| 路径 | 新增/修改 | 内容 | 原因 |
|---|---|---|---|
| `include/bcc/ir/constant_fold.hh` | 新增 | `FoldScalarBinOp/FoldScalarCmp/FoldScalarCast` 声明 | 引擎接口 |
| `src/ir/constant_fold.cc` | 新增 | 引擎实现（APInt/APFloat） | 求值 |
| `include/bcc/ir/ir_builder_folder.hh` | 新增 | `IRBuilderFolder`、`ConstantFolder` | IRBuilder 钩子 |
| `include/bcc/ir/ir_builder.hh` | 修改：构造函数加 `fold_constants`，`Create*` 经 folder | 折叠挂接（契约：`ir-mutation-foundation.md` §4.6） | codegen 期折叠 |
| `src/ir/ir_builder.cc`（若拆分实现） | 新增 | folder 选择与 `Create*Folded` 变体 | E1 方案 |
| `src/CMakeLists.txt` | 修改：`bcc_ir` 加入 `ir/constant_fold.cc`；新增 `target_link_libraries(bcc_ir PUBLIC bcc_support)` | `bcc_ir` 目前不依赖 `bcc_support`（`src/CMakeLists.txt:142-148` 无链接行；`bcc_support` 定义于 `:1-5`） | APInt/APFloat 依赖 |
| `include/bcc/opt/simplify/constant_fold.hh` | 新增 | `bcc::opt::ConstantFoldInstruction` 系列 | pass 期入口 |
| `src/opt/simplify/constant_fold.cc` | 新增 | 入口实现 + `STATISTIC` | 观测 |
| `src/opt/pass_registry.cc` | 无变更 | 本机制不是 pass，无注册行；由 `instsimplify`/`instcombine` 文档的注册行间接提供调用者 | 注册 |
| `src/CMakeLists.txt`（`bcc_opt` 段） | 修改：加入 `opt/simplify/constant_fold.cc` | 构建 | — |
| `tests/unittest/opt/constant_fold_test.cc` | 新增 | §7.2 | 验证 |
| `tests/unittest/opt/constant_fold_exhaustive_test.cc` | 新增 | i8 全操作数穷举（对照 `reference_eval.hh`） | 语义等价 |
| `tests/regression/opt/constant-fold/*.c` + `*.check` | 新增 | §7.4 | 回归 |
| `tests/CMakeLists.txt` | 修改：测试文件加入 target | 接入 | — |

---

## 6. 命令行选项（Command-Line Options）

### 6.1 LLVM 中的使用方式

机制无独立管线名。观察它的真实命令：

```sh
# 通过 instsimplify/instcombine 观察折叠效果（真实可跑）
opt -S -passes='function(mem2reg,instsimplify,instcombine)' x.ll -o y.ll

# 看默认管线里"谁在调用折叠"
opt -O2 -print-pipeline-passes -disable-output x.ll | tr ',' '\n' | grep -n 'instcombine'
# O1: 8 次；O2/O3: 9 次（另有 aggressive-instcombine 1 次，仅 O2/O3）

# clang -O0 即折叠（IRBuilder ConstantFolder）
clang -O0 -S -emit-llvm x.c | grep 'store i32'
```

LLVM 没有关闭常量折叠的选项（`-disable-` 系列只针对 pass；能间接关闭的是
`-passes=` 重写）。

### 6.2 与优化级别的关系

| 级别 | LLVM | bcc |
|---|---|---|
| `-O0` | codegen 期折叠（clang 实测 `store i32 7`）；opt 管线无化简 pass | **IRBuilder 折叠开启（新增能力）**；opt 驱动不进入优化器 |
| `-O1`/`-O2`/`-O3` | instsimplify×2 + instcombine×8/9 持续调用折叠 | 同 LLVM 目标管线（`optimizer-architecture.md` §6.2-6.4） |
| `-Os`/`-Oz` | 同 `-O2`（opt 已移除 `-Os/-Oz`；clang 以 `optsize/minsize` 属性驱动） | 同 `-O2` |

**归属**：共享机制（"仅随级别/宿主生效"类——codegen 期对所有级别生效；
`ConstantFoldInstruction` 查询只能随宿主 pass（instsimplify/instcombine/…）运行）。

### 6.3 bcc 中的命令行设计

| 目的 | 命令 |
|---|---|
| 默认（全级别折叠开启） | `bcc-cc1 -emit-ir x.c`（-O0 输出即含折叠结果） |
| 关闭 codegen 期折叠（对照实验/调试） | `bcc-cc1 -emit-ir -Xopt -irbuilder-fold=false x.c` |
| 观察 pass 期折叠 | `bcc-cc1 -emit-ir -passes='function(mem2reg,instsimplify,instcombine)' x.c` |
| 统计 | `bcc-cc1 -emit-ir -O1 -stats x.c 2>&1 >/dev/null \| grep constant-fold` |

`-Xopt` 调节项（`pipeline-builder-and-cli.md` §4.2 的 `opt::cl::BoolOpt`）：

```cpp
// src/opt/simplify/constant_fold.cc
static opt::cl::BoolOpt IRBuilderFold(
    "irbuilder-fold", "Fold constants in IRBuilder at codegen time", true);
```

无 `-disable-` 项（不是 pass）。若必须整体停用折叠，用 `-passes=` 绕开宿主 pass。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 测试矩阵

| # | 场景 | 类别 | 输入要点 | 预期 |
|---|---|---|---|---|
| T1 | 整数四则/位运算 | 正常 | `1+2*3`、`12/4`、`10%3`、`1<<2\|1`、`~5`、`-7` | 全部折成常量（§1.3 (c)） |
| T2 | 模 2^W 环绕 | 边界 | `INT32_MAX + 1`、`0u - 1u`（经 `unsigned` 变量则不折；直接常量表达式在 Sema 已折，用 `INT_MAX+1` 触发 UB 之外的环绕如 `(-1) * INT_MIN` 类） | 折叠结果 == 硬件位型；与 `reference_eval` 穷举一致 |
| T3 | 除 0 / INT_MIN÷(-1) / 移位越界 | 边界（R5） | 以 `IRBuilder` 手工构造（C 源码写不出无 UB 的除 0）：`FoldScalarBinOp(kSDiv, 5, 0)` | 返回 `GetUndef`；统计 `NumFoldedToUndef` |
| T4 | FP 精确折叠 | 正常 | `1.5*2.0`、`3.0/4.0`、`fsub -0.0, -0.0 → 0.0` | 折叠；float 运算按 kFloat 舍入（E2） |
| T5 | FP NaN 拒折 | 边界（R3） | `FoldScalarBinOp(kFDiv, 0.0, 0.0)` | 返回 nullptr；`NumFPRejected` 计数 |
| T6 | fcmp 六谓词 + NaN | 正常+边界 | `fcmp olt NaN, 1.0` → false；`fcmp une NaN, 1.0` → true；`oeq 1.0,1.0` → true | 与 IEEE 一致 |
| T7 | icmp 十谓词 | 正常 | 有符号/无符号各谓词的常量对 | 正确；`i1` 打印 `true/false` |
| T8 | 指针 icmp | 边界 | `icmp eq null, null` → true；`icmp ult null, null` → nullptr（不折叠） | 仅 eq/ne |
| T9 | cast 全套 | 正常 | `trunc/zext/sext/sitofp/fptosi/ptrtoint null→0` 等 11 种 | 类型/位型正确；fptrunc 结果非 NaN 才折叠 |
| T10 | `X op undef` | 边界 | `add X, undef`、`and X, undef`、`or X, undef` | add 不折；and→0；or→-1（-1 即全 1 位型） |
| T11 | 操作数含非常量 | 不触发 | `add i32 %x, 1` | nullptr；指令保留 |
| T12 | GEP | 不触发 | 常量索引 GEP | 不折叠（L2）；留待 InstSimplify |
| T13 | 不可达块中的常量指令 | 边界（R4） | `6:` 匿名块 | 照常折叠（无 CFG 依赖） |
| T14 | 折叠结果驻留 | 正常 | 两次折出 `7` | 指针相等（intern 表） |

### 7.2 单元测试代码与预期结果

```cpp
// tests/unittest/opt/constant_fold_test.cc（引擎部分只依赖 bcc_ir + bcc_support）
#include "bcc/ir/constant_fold.hh"
#include "bcc/ir/ir_context.hh"
#include "gtest/gtest.h"

namespace {
using namespace bcc::ir;

TEST(ConstantFold, SDivByZeroYieldsUndef) {
  IRContext ctx;
  const Constant* r = FoldScalarBinOp(Opcode::kSDiv, ctx.GetInt32(5),
                                      ctx.GetInt32(0));
  ASSERT_NE(r, nullptr);
  EXPECT_TRUE(r->As<ConstantUndef>() != nullptr);      // R5；LLVM 为 poison
}

TEST(ConstantFold, ShiftOutOfRangeYieldsUndef) {
  IRContext ctx;
  const Constant* r = FoldScalarBinOp(Opcode::kShl, ctx.GetInt32(1),
                                      ctx.GetInt32(32));
  EXPECT_TRUE(r && r->As<ConstantUndef>());
}

TEST(ConstantFold, FDivZeroByZeroIsNotFolded) {
  IRContext ctx;
  const Constant* r = FoldScalarBinOp(Opcode::kFDiv, ctx.GetFP(ctx.GetFloatType(), 0.0),
                                      ctx.GetFP(ctx.GetFloatType(), 0.0));
  EXPECT_EQ(r, nullptr);                                // NaN 拒折
}

TEST(ConstantFold, FcmpPredicateMatrix) {
  IRContext ctx;   // NaN 无法落成 IR 常量（拒折），NaN 谓词行为由穷举层覆盖
  EXPECT_EQ(FoldScalarCmp(Opcode::kFCmp, CmpPredicate::kOEQ,
                          ctx.GetFP(ctx.GetDoubleType(), 1.0),
                          ctx.GetFP(ctx.GetDoubleType(), 1.0)),
            ctx.GetInt1(true));
  EXPECT_EQ(FoldScalarCmp(Opcode::kFCmp, CmpPredicate::kOLT,
                          ctx.GetFP(ctx.GetDoubleType(), 2.0),
                          ctx.GetFP(ctx.GetDoubleType(), 1.0)),
            ctx.GetInt1(false));
}

TEST(ConstantFold, ResultIsInterned) {
  IRContext ctx;
  const Constant* a = FoldScalarBinOp(Opcode::kAdd, ctx.GetInt32(1), ctx.GetInt32(2));
  const Constant* b = FoldScalarBinOp(Opcode::kMul, ctx.GetInt32(3), ctx.GetInt32(1));
  EXPECT_EQ(a, ctx.GetInt32(3));
  EXPECT_EQ(a, b);                                      // 驻留 ⇒ 指针相等
}
}  // namespace
```

端到端（OptTest 夹具，`testing-and-verification.md` §4.1）：

```cpp
TEST_F(OptTest, CodegenFoldsConstantArithAtO0) {
  Lower("int f(void) { int a = 1 + 2 * 3; return a; }");
  std::string ir = IR("f");
  EXPECT_TRUE(Contains(ir, "store i32 7, ptr %a"));     // 目标形态（§1.3 (c)）
  EXPECT_FALSE(Contains(ir, "mul i32 2, 3"));
}
```

### 7.3 语义等价性验证

| 防线 | 做法 |
|---|---|
| Verifier | 折叠只替换值、不产生新指令形态；`-verify-each` 常规覆盖（`ir-verifier.md`） |
| 穷举（主防线） | `tests/unittest/opt/constant_fold_exhaustive_test.cc`：对 i8 全部 11 种整数二元与 10 种 icmp 谓词做 256×256 全操作数穷举（含除 0、INT_MIN÷(-1)、移位 ≥ 8 的 128 个量），对照 `tests/unittest/opt/reference_eval.hh`（`testing-and-verification.md` §3.4） |
| 差分执行 | `tests/differential/opt_diff_test.sh` 语料中含常量算术的程序：`-O0`（折叠开启）与宿主 clang 编译结果一致 |
| LLVM 交叉对照 | 把同源程序分别交给 `bcc-cc1 -emit-ir` 与 `clang -O0 -S -emit-llvm`，比较常量折叠事实（`store i32 7` 类），调试辅助 |
| FP 抽查 | float 用例（1.5·2.0、0.1f+0.2f 类）与硬件/`clang -O0` 的位型逐位对照 |

### 7.4 测试文件路径与自动化集成

```
tests/unittest/opt/constant_fold_test.cc               # 引擎 + 钩子
tests/unittest/opt/constant_fold_exhaustive_test.cc    # i8 穷举
tests/regression/opt/constant-fold/arith.c|.check      # RUN: -O0（默认，断言 store i32 7）
tests/regression/opt/constant-fold/fp.c|.check         # RUN: -O0（float 折叠）
tests/regression/opt/constant-fold/nofold.c|.check     # RUN: -passes='function(mem2reg,instsimplify,instcombine)'
tests/differential/corpus/constant_fold_*.c            # 2 个可执行小程序
```

`.check` 示例（`arith.check`，FileCheck-lite，`testing-and-verification.md` §3.2）：

```
CHECK-LABEL: define i32 @fold_arith(
CHECK: store i32 7, ptr %a
CHECK: store i32 -7, ptr %b
CHECK: store i32 3, ptr %c
CHECK-NOT: mul i32 2, 3
CHECK-NOT: sub i32 0, 7
CHECK-NOT: sdiv i32
```

接入方式与现有回归测试一致（`gtest_discover_tests`；需先完成
`testing-and-verification.md` V0 的 `enable_testing()` 修复）。

---

## 8. 可观测性设计（Observability）

**统计量**（`src/opt/simplify/constant_fold.cc`；codegen 期与查询期共用）：

| 统计量 | 含义 |
|---|---|
| `constant-fold-NumFolded` | 折叠总数（含 IRBuilder 期与查询期） |
| `constant-fold-NumFoldedInt` | 整数折叠数（LLVM 对照：`instcombine-NumConstProp`） |
| `constant-fold-NumFoldedFP` | IEEE 精确 FP 折叠数 |
| `constant-fold-NumFoldedToUndef` | 折成 `undef` 的次数（除 0、坏移位等） |
| `constant-fold-NumFPRejected` | 因 NaN 结果拒折的次数 |

**Remark**：机制不发自带 remark（它在 codegen 期也在跑，逐条 remark 会刷屏）；
"哪些指令被折掉"用 IR dump 观察：

```sh
# bcc（目标形态示例；数值以实际运行为准）
$ bcc-cc1 -emit-ir -O1 -stats constant_folding.c 2>&1 >/dev/null | grep -E 'constant-fold|InstrDelta'
constant-fold-NumFoldedInt      12
constant-fold-NumFoldedFP        2
constant-fold-NumFPRejected      0
instsimplify InstrDelta  -6   (before 26, after 20)

# 看被改的指令：宿主 pass 前后对比
$ bcc-cc1 -emit-ir -passes='function(mem2reg,instsimplify)' -print-before=instsimplify \
    -print-after=instsimplify constant_folding.c 2>dump.txt >/dev/null
$ grep -c 'IR Dump' dump.txt
2
```

LLVM 侧对应命令（官方 23.1.8 为无断言构建，`-stats` 无输出，见 `observability.md` §1.3）：

```sh
opt -passes='function(mem2reg,instsimplify,instcombine)' -print-after=InstCombinePass \
    -disable-output constant_folding.o0.ll
```

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| T1 `bcc_ir` 引擎（整数+icmp） | 无 | `constant_fold.hh/.cc`（整数与 icmp 分支） | §7.1 T1/T2/T3/T7/T8/T10/T11/T14 单测全绿 |
| T2 引擎（FP + fcmp + cast） | T1, CMake 依赖 `bcc_ir→bcc_support` | FP/cast 分支 | T4/T5/T6/T9 全绿；float 精度用例逐位一致 |
| T3 `IRBuilderFolder`/`ConstantFolder` + `IRBuilder` 挂接 | T1, `ir-mutation-foundation.md` M5 | `ir_builder_folder.hh`、`ir_builder.hh` 修改 | T1 的 `Create*Folded` 用例；`fold_constants=false` 时输出与现状一致 |
| T4 codegen 切换（E1） | T3, `codegen_expr.cc` 调整为 `Create*Folded` | codegen 修改（本机制唯一允许触碰的 `src/` 之外文件是经由既有 codegen 路径的调用点变更，仍属新增代码路径） | §7.4 `arith.check` 全过；全量 codegen 测试对比无回归 |
| T5 `bcc::opt::ConstantFoldInstruction` + 统计 | T1, `bcc_opt` 库就绪 | `opt/simplify/constant_fold.hh/.cc` | §8 统计输出格式；宿主 pass 可调用 |
| T6 穷举 + 差分接入 | T2, `testing-and-verification.md` V5/V4 | 穷举测试 + 语料 | i8 穷举 0 失败；差分 100% 一致 |

**完成定义**：

1. §7.1 的 T1–T14 全部通过（穷举覆盖整数全谓词）。
2. `-O0` 输出与 clang `-O0` 的常量折叠事实一致（抽查 20 个常量表达式程序）。
3. `fold_constants=false` 时 `-O0` 输出与本机制合入前逐字节一致（对照基线保留在测试里）。
4. `instsimplify`/`instcombine` 落地后：其化简路径对本机制入口（`ConstantFold*`）的调用
   有统计可见（`NumFoldedInt` > 0 于化简语料）。

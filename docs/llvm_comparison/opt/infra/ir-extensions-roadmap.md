# IR 能力缺口与建设方案（IR Extensions Roadmap）

> 这是 `optimizer-architecture.md` §3.2 的 **F13–F18、F20、F24** 事实与 §5.3 红线
> **R1/R2/R6** 所指的"缺口登记簿"：每一条 IR 能力缺口 → 它阻塞哪些优化 → LLVM 如何表达 →
> bcc 的最小可行扩展（数据结构、codegen 改动点、printer、verifier、测试）→ 优先级与依赖。
> 建设顺序与"解锁矩阵"见 §9。
>
> | 项 | 内容 |
> |---|---|
> | 文档类型 | 基础设施（`bcc_ir` 层扩展 + codegen 改动），类别 A（`docs/llvm_comparison/README.md` 分类 A，`docs/llvm_comparison/opt/infra/`） |
> | LLVM 参照 | `llvm/docs/LangRef.md`（语言参考）、`llvm/docs/Atomics.md`（volatile/atomic 语义）、`llvm/include/llvm/IR/Instructions.h`（`SelectInst` 等）、`llvm/include/llvm/IR/Operator.h`（`OverflowingBinaryOperator`/`PossiblyExactOperator`/`GEPOperator`）、`llvm/include/llvm/IR/DebugLoc.h`、`llvm/include/llvm/IR/DebugInfoMetadata.h`、`llvm/include/llvm/IR/Intrinsics.td`、`llvm/include/llvm/AsmParser/Parser.h`、`llvm/lib/AsmParser/LLParser.cpp`、`llvm/tools/opt/opt.cpp`、`clang/lib/CodeGen/CGExpr.cpp`（select 发射规则参照） |
> | 依赖 | `ir-mutation-foundation.md`（改写 API）、`ir-verifier.md`（新指令的校验项） |
> | 被依赖 | `docs/llvm_comparison/opt/` 下几乎全部优化文档（解锁矩阵见 §9.2）；`lazy-value-info.md`、`call-graph-and-function-attributes.md` 各自引用本文 §3.2/§3.3 |
> | 优先级 | P0（§3.2/§3.4）、P1（§3.1/§3.3/§3.5）、P2（§3.6/§3.7）、远景（§3.8） |
> | 实现状态 | 未实现（设计稿） |

---

## 1. 用途与原理（Overview）

### 1.1 为什么需要这份登记簿

bcc 优化器的正确性红线与优化上限，有一半不由 pass 决定，而由 **IR 能否表达 C 语义事实**
决定：

- IR 里看不出 `volatile` → 任何访存消除都可能改可观察行为（**R1**，来自 F16）；
- IR 里没有 `nsw` → `x + 1 > x` 在模 2^n 环上不成立，Reassociate/InstCombine 的整数规则
  大部分无法证明（**R2**，来自 F13）；
- IR 里没有函数属性 → 每个 call 都是"可能读写一切、可能不返回"（**R6**，来自 F17）。

这些缺口的共同特征：**codegen 知道答案，但没把它写到 IR 上**。优化器原则上不读 AST
（`optimizer-architecture.md` §4.1 分层约束），所以答案是"codegen 阶段落到 IR"。

### 1.2 登记簿条目总览

| 编号 | 缺口 | 事实/红线 | 优先级 |
|---|---|---|---|
| §3.1 | 没有 `select` 指令，`?:` 一律 CFG+phi | F14 | P1 |
| §3.2 | `load`/`store` 无 `volatile`/`atomic` 标志 | F16、R1 | **P0** |
| §3.3 | 无函数/参数属性 | F17、R6 | P1 |
| §3.4 | 整数算术无 `nsw`/`nuw`/`exact`；GEP 的 `inbounds` 只在打印器里 | F13、R2 | **P0** |
| §3.5 | 指令无源码位置（DebugLoc） | F18 | P1 |
| §3.6 | 无 intrinsic 机制与库函数调用生成 | F15、F21 | P2 |
| §3.7 | 无文本 IR 解析器，无独立 `bcc_opt` 工具 | F24 | P2 |
| §3.8 | `fneg`/`frem`/完整 `fcmp` 谓词（F20）、`freeze`、向量、FMF、EH | F20/F15 | 远景/不做 |

每条按统一结构展开：**现状（带 `路径:行号`）→ LLVM 的表达 → 阻塞的优化 → 设计 →
对 `-O0` 输出的影响 → 工作量与优先级**。

---

## 2. LLVM 实现分析（LLVM Implementation）

### 2.1 语义表达集中在四个机制上

| 机制 | LLVM 载体 | bcc 缺什么 |
|---|---|---|
| 指令级标志位 | `Instruction::SubclassOptionalData`（`Operator.h:90-96` 的 `setHasNoUnsignedWrap/setHasNoSignedWrap`、:166 的 `setIsExact`；`GEPOperator` 的 `inbounds`）；`LoadInst::isVolatile()`、`StoreInst::isAtomic()`（`llvm/docs/LangRef.md` 的 load/store 章） | `Instruction` 没有任何标志位存储（F13/F16） |
| 指令种类 | `SelectInst`（`llvm/include/llvm/IR/Instructions.h:1750`）、`freeze`、`fneg`/`frem` | `Opcode` 枚举里没有对应项（`include/bcc/ir/instruction.hh:15-64`） |
| 元数据与位置 | `DebugLoc`（`llvm/include/llvm/IR/DebugLoc.h`）+ `DILocation`（`llvm/include/llvm/IR/DebugInfoMetadata.h`），打印为 `!dbg !12` | 无 metadata 机制（F15/F18） |
| 函数级契约 | `AttributeList`（`llvm/include/llvm/IR/Attributes.h`）、`MemoryEffects`（`llvm/include/llvm/Support/ModRef.h`）、intrinsic（`llvm/include/llvm/IR/Intrinsics.td`） | 无属性、无 intrinsic（F17/F15） |

### 2.2 volatile 与 atomic 的语义规则（`llvm/docs/LangRef.md`、`llvm/docs/Atomics.md`）

- `volatile`：**次数、条数与顺序**都是可观察行为——C11 6.7.3p6 的 LLVM 投影。优化规则
  简明：volatile 访存不可删除（除非整条路径不可达）、不可合并（两个 volatile load 不得
  折成重复读同一值的一次）、不可重排（相对其他 volatile/不可消除的副作用）。C 的
  volatile 不是同步原语 → 不引入内存序，atomic 才需要（`llvm/docs/Atomics.md` 的
  "volatile" 与 memory ordering 章节）。
- `atomic`：带内存序（`unordered/monotonic/acquire/release/acq_rel/seq_cst`）。
  bcc 的 C11 `_Atomic` 支持尚无并发语义的消费者，首期只把"是 atomic"记到 IR
  （默认 `seq_cst`），把序优化留给后端文档。

### 2.3 nsw/nuw/exact 与 inbounds（`llvm/include/llvm/IR/Operator.h`）

- `OverflowingBinaryOperator`（:78）挂在 `add/sub/mul/shl` 上：`nuw`（无符号不回绕，违反
  → poison）与 `nsw`（有符号不回绕）；`PossiblyExactOperator`（:156）挂在
  `sdiv/udiv/lshr/ashr` 上：`exact`（余数非零 → poison）。
- `GEPOperator`（:379）的 `inbounds`：base + offset 越出分配对象 → poison。它同时是
  "地址不回绕 + 在对象内"的承诺，是 SCEV/IndVars 证明循环归纳量关系的前提。
- 毒性（poison）与 `freeze`：LLVM 23 用 poison + `freeze` 表达"违反标志的未定义值"。
  bcc 只有 `undef`（F15）；§3.4 的设计在"标志违反 → `undef`"的近似下运行（差异与风险
  见 §3.4 E5）。

### 2.4 select 的发射规则（`clang/lib/CodeGen/CGExpr.cpp`）

Clang 对 `?:` 的默认策略（`CGExpr.cpp` 的 `VisitConditionalOperator`；路径已用 raw GET
核实存在于 release/23.x）是：**先按常规发射 CFG+phi，若条件与两臂满足"可推测
（speculative）且廉价"再由 SimplifyCFG 合并为 select**；codegen 侧真正的判定在
`CodegenFunction::EmitScalarExpr` 走到 `AbstractConditionalOperator` 时是否走快速路径
（两臂都是简单标量、无副作用时 Clang 用 `select` 直接发射）。LLVM 的化简端
（SimplifyCFG 的 `SpeculativelyExecuteBB`/`FoldTwoEntryPHINode`）把"单块汇入 phi"的
形态折成 select——本文 §3.1 取两条规则中可静态判定的子集放进 codegen。

### 2.5 文本 IR 与工具（`llvm/include/llvm/AsmParser/Parser.h`、`llvm/lib/AsmParser/LLParser.cpp`、`llvm/tools/opt/opt.cpp`）

- 解析入口：`parseAssemblyFile`（`Parser.h:50`）、`parseAssemblyString`（:65），
  核心是递归下降的 `LLParser`（`llvm/lib/AsmParser/LLParser.cpp`，~8000 行，含类型
  checker 与 up-reference 处理）。
- 工具端 `opt`（`llvm/tools/opt/opt.cpp`）：读 `.ll` → PassBuilder → 输出/差分。
  bcc 的对应最小方案见 §3.7。

---

## 3. 当前项目的实现方案（Implementation Design）

### 3.1 select 指令

**现状**：没有 select（F14）。`EmitScalarConditional`（`src/codegen/codegen_expr.cc:820-843`）
无条件发射 CFG+phi；实测 `int clamp(int x, int lo, int hi) { return x < lo ? lo : (x > hi ? hi : x); }`
产生 5 个块与两层 phi（`/tmp/optdoc/ir/ternary.o0.ll`）。`Opcode`（`instruction.hh:15-64`）
无 `kSelect`；IRPrinter/Verifier 无对应分支。

**LLVM 的表达**：`SelectInst`（`Instructions.h:1750`）——
`%a.b = select i1 %cmp, i32 %a, i32 %b`（真实 opt 输出：`/tmp/optdoc/ir/sel1.o0.ll` 经
`function(mem2reg,simplifycfg)` 后，SimplifyCFG 把 CFG+phi 折叠为 select）。

**阻塞的优化**（类别字母见 `docs/llvm_comparison/README.md`）：
- SimplifyCFG 的 phi→select 折叠与 select→CFG 逆变换（E，将位于
  `docs/llvm_comparison/opt/cfg/simplify-cfg-phi-elimination.md`）：没有 select 指令，"折叠"无对象；
- InstCombine 的 select 规则（B，将位于 `docs/llvm_comparison/opt/simplify/instruction-combining-instcombine.md`）：
  `select c, a, a → a`、`select !c, x, y → select c, y, x`、min/max 识别（实测 LLVM 把
  clamp 折成 `llvm.smin.i32`，需要 select 先存在）；
- GVN/SCCP/JumpThreading 的 select 传播（F/B/E，将位于
  `docs/llvm_comparison/opt/redundancy/global-value-numbering-gvn.md`、
  `docs/llvm_comparison/opt/simplify/sparse-conditional-constant-propagation-sccp.md`、
  `docs/llvm_comparison/opt/cfg/jump-threading.md`）。

**设计**（新增）：
1. `Opcode::kSelect` + `SelectInst : Instruction`（3 操作数：`cond, true_value, false_value`，
   类型 = 值类型）；`IRBuilder::CreateSelect`（§4）。
2. **codegen 发射策略**（本文件承载，Clang 规则的静态子集）：`EmitScalarConditional`
   在满足以下全部条件时直接发射 select，否则维持现有 CFG+phi：
   - 条件两臂都是标量表达式且**无副作用**（不是 `volatile` 读写（§3.2 落地后）、不是
     函数调用——bcc 无 volatile 读写以外的可观察副作用表达式）；
   - 两臂"廉价且可推测"：常量、参数 load、单条算术/比较/cast；数组/聚合取值、含除法
     （可能除零）的臂不可推测；
   - `?:` 处于值上下文（`EmitScalarExpr`）；语句上下文（`EmitIgnoredExpr`）维持 CFG。
   `&&`/`||` **不改**：它们的短路语义靠 CFG，`phi i1` 形态保留（现有测试
   `codegen_test.cc:134` 依赖）。
3. Printer：`select i1 %c, i32 %a, i32 %b`；Verifier：两臂类型一致且为一等类型（F19 子集）、
   条件为 `i1`。

**对 `-O0` 输出的影响**：简单三元（如 `a > b ? a : b`）从 5 块+phi 变为 1 条 select；
`tests/unittest/frontend/codegen_test.cc` 中断言 `cond.true:`/`cond.false:`/`phi i32 [ 1,`
的三行（:140-142，常量臂三元用例）需改为断言 `select i1`。其余 30 个用例不受影响
（33 个 TEST_F 已核实：无一使用 select 相关断言；`&&` 用例不受影响）。

**工作量与优先级**：IR 层 + builder + printer + verifier 约 200 行；codegen 分支约 80 行；
1 个测试用例更新。**P1**（可与 `docs/llvm_comparison/opt/cfg/simplify-cfg-phi-elimination.md` 同批落地）。

### 3.2 volatile 与 atomic 访存标志

**现状**：`LoadInst`/`StoreInst` 只有类型、指针、align（`include/bcc/ir/instruction.hh:138-173`），
没有任何标志。AST 完整保留了限定符：`Qualifiers::kVolatile = 0x2`、`kAtomic = 0x8`
（`include/bcc/ast/type.hh:22-25`），查询 `HasVolatile()`/`HasAtomic()`
（`type.hh:32,34`；`QualType::HasVolatile` :80）——但 `src/codegen/`、`src/ir/` 对这些
查询**零引用**（已 grep 核实）。实测 `volatile int x = 1; x = 2; return x;` 的
bcc `-O0` IR 与普通变量完全一致（真实输出）：

```llvm
define i32 @f() {
entry:
  %retval = alloca i32, align 4
  %x = alloca i32, align 4
  store i32 1, ptr %x, align 4
  store i32 2, ptr %x, align 4
  %0 = load i32, ptr %x, align 4
  store i32 %0, ptr %retval, align 4
  br label %return

1:
  br label %return

return:
  %2 = load i32, ptr %retval, align 4
  ret i32 %2
}
```

IR 完全看不出 `x` 是 volatile——两条 `store` 与那条 `load` 在优化器眼里可以自由合并/删除，
而按 C11 这是错误优化。这就是 **F16 与红线 R1**。

**LLVM 的表达**：`load volatile i32, ptr %x`、`store atomic i32 %v, ptr %x seq_cst`
（`llvm/docs/LangRef.md` 的 load/store 章）；语义规则见 §2.2 与 `llvm/docs/Atomics.md`。

**阻塞的优化**（R1 的完整清单）：mem2reg（D，已有文档
`docs/llvm_comparison/opt/ssa/promote-memory-to-register-mem2reg.md`——其 §1.2 C5/§3.5 E6 已把本节列为
硬前置）、SROA（D，将位于 `docs/llvm_comparison/opt/ssa/scalar-replacement-of-aggregates-sroa.md`）、
EarlyCSE（F，将位于 `docs/llvm_comparison/opt/redundancy/early-common-subexpression-elimination-earlycse.md`）、
GVN（F，`docs/llvm_comparison/opt/redundancy/global-value-numbering-gvn.md`）、DSE（C，
`docs/llvm_comparison/opt/deadcode/dead-store-elimination-dse.md`）、MemCpyOpt（F，
`docs/llvm_comparison/opt/redundancy/memcpy-optimization-memcpyopt.md`）、LICM/LoopIdiom（G，
`docs/llvm_comparison/opt/loop/loop-invariant-code-motion-licm.md`、`docs/llvm_comparison/opt/loop/loop-idiom-recognition.md`）、
BDCE（C，`docs/llvm_comparison/opt/deadcode/bit-tracking-dead-code-elimination-bdce.md`）。

**设计**（新增）：
1. `LoadInst`/`StoreInst` 增加标志（§4.2）：`bool volatile_flag_`、`bool atomic_flag_`
   （atomic 首期不存内存序，统一 `seq_cst`——bcc 的 `_Atomic` 消费者尚未存在）。
2. **codegen 填充**：LValue 需要携带限定符。现有 `Address{ptr, align}` 不带限定符
   （`include/bcc/codegen/codegen_value.hh`）；在 `EmitLValue`/`EmitLoadOfLValue` 处从
   `QualType::GetQualifiers()` 读 `HasVolatile()`/`HasAtomic()`，经 builder 的
   `CreateLoad(..., bool is_volatile, bool is_atomic)` 写入指令。局部变量 `volatile int x`
   的 alloca 本身不需要标志（地址语义不变，标志跟访问走——与 LLVM 一致）。
3. Printer：`load volatile i32, ptr %x, align 4`、`store volatile i32 %v, ptr %x, align 4`；
   atomic 时 `store atomic i32 %v, ptr %x seq_cst, align 4`。
4. Verifier（`ir-verifier.md` 的检查项新增）：volatile/atomic 访问的指针不得是入口块
   **可提升** alloca（防止 pass 先标提升再忽略标志的顺序错误——mem2reg 的 C5 检查与
   Verifier 双保险）。
5. 消费者接入规则（写进 R1 的解除条件）：§3.2 落地后，上述 pass 逐个把
   `IsVolatile()/IsAtomic()` 检查加入各自的触发条件；在此之前 R1 的保守条款继续有效。

**对 `-O0` 输出的影响**：仅 volatile/atomic 限定的访问多出 `volatile`/`atomic` 关键字；
现有 33 个 codegen 测试**无一**涉及 volatile（已核实 `codegen_test.cc` 全文无该词），
零改动；`ir.md` 与既有文档中的样例不含 volatile，无需刷新。

**工作量与优先级**：IR+builder+printer+verifier 约 150 行；codegen 的 LValue 限定符贯穿
约 120 行（局部/全局/成员/指针解引用四条路径）。**P0**——它是 R1 的解除条件，
排在全部访存类 pass 之前。

### 3.3 函数与参数属性

**现状**：IR `Function` 只有 linkage 与 `is_used_`（`include/bcc/ir/function.hh:15-68`）；
AST 已有 `IsInline()`/`IsNoreturn()`（`include/bcc/ast/decl.hh:208-209`），`_Noreturn`
解析链路完整（`src/parse/parse_decl.cc:66,153-154` → `src/sema/sema_decl.cc:114`），
但 `GetOrCreateFunction`（`src/codegen/codegen_module.cc:31-43`）只设置 linkage。
实测 `_Noreturn void die(void)` 的调用点与普通 call 无异（`/tmp/optdoc/ir/noret.o0.ll`：
`call void @die()` 之后照常 `br`，`@die` 定义头无任何标记）。IRPrinter 不打印属性
（`src/ir/ir_printer.cc:117-141`）。这是 **F17 与红线 R6**。

**LLVM 的表达**：`define i32 @f(i32 noundef %x) #0 { … } attributes #0 = { nounwind
memory(read) }`（属性章见 `llvm/docs/LangRef.md`；数据结构 `llvm/include/llvm/IR/Attributes.h`、
`llvm/lib/IR/Attributes.cpp`；便捷判定 `llvm/include/llvm/IR/Function.h:400,538,542,576`）。

**阻塞的优化**（R6）：全部 IPO（H）——内联阈值与合法性（
`docs/llvm_comparison/opt/ipo/function-inlining.md`）、属性推断（
`docs/llvm_comparison/opt/ipo/function-attributes-inference.md`）、GlobalOpt（
`docs/llvm_comparison/opt/ipo/global-variable-optimization-globalopt.md`）；DSE 精度（C，
`docs/llvm_comparison/opt/deadcode/dead-store-elimination-dse.md`：`readonly` call 不是 store 障碍）；
`-Os`/`-Oz` 的驱动实现（`optimizer-architecture.md` §6.5）；LICM 提升判定（G）。
**详细设计见 `call-graph-and-function-attributes.md` §3.3–§3.5、§4.1–§4.2**——属性
枚举（`FunctionAttr`）、内存效果三档、interposition 取舍、codegen 填充规则全部在那里，
本文不重复；两份文档共用同一 `include/bcc/ir/attributes.hh` 与同一 printer 扩展。

**对 `-O0` 输出的影响**：定义头追加属性组（`define i32 @main() #0 {`）并新增
`attributes #0 = { nounwind }` 组；现有测试的断言全部是**子串**断言（如
`codegen_test.cc:38` 的 `"define i32 @main()"`），`#0` 出现在其后不破坏匹配——
已逐条核对 33 个用例的全部 81 处 `Contains` 断言，唯一需要留意的是将来若给参数加 `noundef`
（推断期行为，非 codegen 默认）会破坏 :45 的 `define i32 @add(i32 %a, i32 %b)`，
故设计规定 `noundef` 不由 codegen 填充（与 LLVM：Clang 仅对 `nonnull`/已知非毒参数填
`noundef` 的规则一致地保守）。

**工作量与优先级**：见 `call-graph-and-function-attributes.md` §9 T1–T2（IR 层 + codegen
约 300 行）。**P1**（R6 解除条件；IPO 三文档的前置）。

### 3.4 溢出标志 nsw/nuw/exact 与 GEP inbounds

**现状**：`BinaryOperator`（`include/bcc/ir/instruction.hh:205-218`）与 `GEPInst`
（:177-201）没有任何标志位；`Opcode` 枚举（:15-64）也不携带。GEP **恒打印** `inbounds`
（`src/ir/ir_printer.cc:190-193`），但指令类里没有这个标志——打印的是常量字符串，
优化器无从查询。codegen 端掌握全部语义事实：`IsSigned()` 助手判断操作数符号
（`codegen_expr.cc:300-321` 一带），有符号溢出是 UB（C11 6.5p5）正是 `nsw` 的前提。
这是 **F13 与红线 R2**。

**LLVM 的表达**：`add nsw i32 %x, 1`、`mul nuw i64 …`、`sdiv exact i32 …`、
`getelementptr inbounds i32, ptr %p, i64 %i`——`OverflowingBinaryOperator`/`PossiblyExactOperator`/
`GEPOperator`（`llvm/include/llvm/IR/Operator.h:78,156,379`）。

**阻塞的优化**（R2 的解除条件）：
- Reassociate 的大部分（F，将位于 `docs/llvm_comparison/opt/redundancy/reassociate.md`）：结合律改写
  `(a+b)+c → a+(b+c)` 在模环上合法，但强度削减类（`(x*C1)+C2` 重排）需要 `nsw`；
- InstCombine 的若干规则（B，`docs/llvm_comparison/opt/simplify/instruction-combining-instcombine.md`）：
  `(x+1) > x → true`（需 `nsw`）、`x*C != 0 → x != 0`（奇数 C，需 `nuw/nsw` 双标）；
- IndVars/LSR 的无溢出证明（G，`docs/llvm_comparison/opt/loop/induction-variable-simplification-indvars.md`、
  `docs/llvm_comparison/opt/loop/loop-strength-reduction-lsr.md`）：归纳变量的 `nsw` 让 SCEV 把
  `s001` 看作不回绕的序列（`scalar-evolution.md` 的节序模型以 `nsw` 为前提）；
- `(x << 2) >> 2 → x` 类化简（需 `nsw`，红线 R2 现行条款显式点名）；
- GVN/EarlyCSE 的"无 UB 前提"值流合并（F）与 ConstraintElimination（远期）。

**设计**（新增）：
1. `BinaryOperator` 增加 `uint8_t flags_`（`kNuw = 1, kNsw = 2, kExact = 4`，语义互斥组：
   `kExact` 只对 `sdiv/udiv/lshr/ashr` 合法，`kNuw/kNsw` 只对 `add/sub/mul/shl` 合法——
   Verifier 检查）。查询 `HasNoSignedWrap()/SetNoSignedWrap(bool)` 等（§4.3）。
2. `GEPInst` 增加 `bool inbounds_`；**codegen 恒置 true**（C 的指针算术本身越出对象即 UB，
   C11 6.5.6p8，与 Clang 的做法一致）；printer 从"恒打印"改为"按标志打印"——输出不变。
3. **codegen 置位规则**（`EmitScalarArith`，`src/codegen/codegen_expr.cc:572`；`EmitIncDec`
   :500-518；一元负号 :471-480）：
   - 操作数类型**有符号**（`IsSigned`）：`add/sub/mul/shl` 置 `nsw`；无符号：不置任何
     标志（无符号回绕是**定义行为**，置 `nuw` 是错误——这是与 LLVM C 前端完全一致的
     规则，Clang 只对有符号运算发 `nsw`、对无符号不发标志）；
   - `sdiv`：C 的除零/INT_MIN/-1 是 UB 但与 `exact` 无关（`exact` 表示"余数必须为零"），
     首期不置；`shl` 对有符号左操作数置 `nsw`（移出位 = UB，C11 6.5.7p4）；
   - 一元负号 `-x` → `sub nsw i32 0, %x`（`INT_MIN` 取负是 UB）；
   - `++`/`--` → `add nsw`/`sub nsw`（有符号时）。
4. Verifier：标志与 opcode 的合法性；`inbounds` GEP 的操作数结构不变。
5. **不做 poison/freeze 联动**（§3.8）：标志违反的值按 `undef` 近似处理（红线 R5 的
   现行条款），消费者文档按"含标志的化简必须穷举验证"自我约束。

**对 `-O0` 输出的影响**：有符号整数算术的每条 `add/sub/mul/shl` 多出 `nsw`。已核实的
影响面：`tests/unittest/frontend/codegen_test.cc` 中 2 处断言需更新——:48 `"add i32"`
（`a + b`，有符号）与 :185 `"shl i32"`（测试源码用有符号 `int`；`and/or/ashr/udiv/urem`
断言 :182/:183/:186/:77/:78 不受影响——位运算无标志、无符号除法不置标志）；:314 的
`sdiv i64 %sub.ptr.sub, 4`（指针差）不置标志，不受影响。此外既有文档中的 `-O0` 样例
（如 `docs/llvm_comparison/opt/ssa/promote-memory-to-register-mem2reg.md` §1.3(a) 的 `add i32 %2, %3`）
在此落地后需刷新为新输出。**这是登记簿中唯一改变 `-O0` 主流的条目**。

**工作量与优先级**：IR+builder+printer+verifier 约 200 行；codegen 置位约 100 行；
测试更新 2 处 + 回归样例刷新。**P0**（R2 解除条件；Reassociate/InstCombine/IndVars/LSR
的硬前置）。

### 3.5 指令的源码位置（DebugLoc）

**现状**：`Instruction` 的全部成员是 `opcode_/parent_/operands_`
（`include/bcc/ir/instruction.hh:111-114`），没有位置信息（F18）。codegen 有完整的
SourceLocation（每个 AST 节点都带），但只用于诊断。后果：优化 remark 只能给
函数名 + IR 值名（`observability.md` §1.1 的 remark 字段 `instruction` 无位置可填），
差分/回归失败时无法对回源码行。

**LLVM 的表达**：`Instruction::getDebugLoc()`（`llvm/include/llvm/IR/DebugLoc.h`）→
`DILocation`（`llvm/include/llvm/IR/DebugInfoMetadata.h`：文件/行/列/作用域，打印为
`!dbg !12` + 元数据节点）。完整方案需要 metadata 机制（F15 明确不做）。Clang 侧
`IRBuilder` 的 `SetCurrentDebugLocation` 在每条指令创建时自动附加。

**阻塞的优化**：严格说没有"被阻塞的优化"，但被阻塞的是**可观测性与测试基础设施**：
remark 定位（`observability.md` §4.3 的 `Remark.instruction` 无从落地到 `file:line:col`）、
`-print-changed=diff` 输出的人工审阅、内联 remark（H，
`docs/llvm_comparison/opt/ipo/function-inlining.md` 的 "inlined at call site" 定位）。

**设计**（最小方案，新增）：
1. `Instruction` 增加可选位置：`uint32_t line_`（1-based，0 = 无）、`uint16_t col_`、
   `uint16_t file_id_`（`ir::Module` 级的 `std::vector<std::string> file_names_` 表，
   IRContext 拥有；+8 字节/指令，实测 2320 行的 LLVM 实现用完整 metadata，bcc 用
   8 字节扁平结构足够）。查询/写入：`GetLine()/GetColumn()/GetFileId()/SetDebugLoc(...)`。
2. **codegen 自动填充**：`IRBuilder::Append`（`include/bcc/ir/ir_builder.hh:143-147`，
   所有指令的唯一出口）把"当前 AST 节点的 SourceLocation"写入新指令；codegen 在
   `EmitStmt`/表达式发射处用 `SetCurrentDebugLocation(expr->GetLocation())` 更新
   （与 Clang 的 `CGBuilderTy` 同机制）。`Append` 恰好是唯一的工厂入口（F9 的 alloca
   插入也走 `Insert`——`alloca` 不带位置或带声明位置均可，取声明位置）。
3. **打印**：默认**不打印**（IR 输出与今日逐字节一致）；`-print-loc` 开启后每条指令行
   尾附加注释 `; loc: x.c:12:9`——注释不破坏 IR 合法性（`llvm-as` 可过）。
4. remark 前缀：`observability.md` 的 `Remark` 增加 `file:line:col` 字段，文本 sink
   输出 `x.c:12:9: remark: …`（与 clang 的 `-Rpass` 输出同形）。

**对 `-O0` 输出的影响**：默认输出不变（33 个 codegen 测试零影响）；`-print-loc` 是
纯观测开关。

**工作量与优先级**：约 150 行（builder 贯穿 + Module 文件表 + printer 注释）。
**P1**——不阻塞任何 pass 的正确性，但应在第一个带 remark 的 pass（InstCombine/内联）
落地前完成，否则 remark 的验收标准无法达成。

### 3.6 intrinsic 与库函数调用

**现状**：无 intrinsic 机制（F15：`ValueKind`/`Opcode` 均无 intrinsic 分支）；聚合拷贝
是整体 `load/store`（`EmitAggregateCopy`，`src/codegen/codegen_expr.cc:933-938`，F21）；
**变参函数**：类型层完全支持——parser 接受 `...`（`src/parse/parse_decl.cc:672-709`）、
`FunctionProtoType::IsVariadic()`（`include/bcc/ast/type.hh:369`）、IR `FunctionType`
带 variadic 标志（`include/bcc/ir/type.hh:142`）、调用点正确打印全函数类型
（`src/ir/ir_printer.cc:251-264`）；但**定义**变参函数所需的 `va_start`/`va_arg`/
`va_end`/`va_copy` **没有被 lowering**：`lib/Headers/stdarg.h` 头注释明确
"bcc does not yet lower the va_start / va_arg / va_end / va_copy builtins, so they are
deliberately NOT defined here"（`__builtin_va_list` 类型已定义，为 x86-64 SysV ABI 的
单元素数组结构）。`src/codegen/` 无任何 `va_*`/`__builtin_va` 处理（已 grep 核实）。

**LLVM 的表达**：`llvm.memset/memcpy/memmove`（`Intrinsics.td:1175` 起 `int_memset`）、
`llvm.va_start/va_arg/va_end/va_copy`（:865 起 `int_vastart`）、`llvm.expect`、
`llvm.assume`（:1059 起）、`llvm.abs/smax/umin/ctlz/ctpop/bswap` 等——集中定义于
`llvm/include/llvm/IR/Intrinsics.td`，由 `llvm/include/llvm/IR/IntrinsicInst.h` 提供类型化
访问器；chapter 见 `llvm/docs/LangRef.md` 的 intrinsic 章。

**阻塞的优化**：LoopIdiom（G，`docs/llvm_comparison/opt/loop/loop-idiom-recognition.md`：识别"清零循环
→ memset 调用"，没有 `memset` 调用可生成就无法闭环）；MemCpyOpt 的大部分（F，
`docs/llvm_comparison/opt/redundancy/memcpy-optimization-memcpyopt.md`：`load+store` 聚合对 → `memcpy`；
聚合拷贝本身仍可用整体 load/store 优化，见下）；SimplifyLibCalls/InstCombine 的
libcall 规则（B）；PartiallyInlineLibCalls、ExpandMemCmp、LowerExpectIntrinsic
（**不规划**，无对应场景）；变参依赖的优化（无）。

**设计**（新增；明确**不引入通用 intrinsic 机制**）：
1. **聚合拷贝**：继续用整体 `load/store`（bcc 结构体带显式填充字段，F21，整体搬运是
   忠实语义）；MemCpyOpt 的 bcc 版目标是"标量槽切分后消除冗余搬运"，不需要 memcpy
   intrinsic 也能工作；仅当跨函数/不可测大小时才生成 `memcpy` call（规则 2）。
2. **LoopIdiom 生成 libc 调用**：识别"逐字节清零/拷贝循环"后直接生成
   `call void @memset(ptr %p, i32 0, i64 %n)`；目标函数不存在时经
   `Module::GetOrInsertDeclaration(name, fn_type)`（新增，§4.6）按需 `declare`。
   签名匹配 C 库原型（`size_t` 在目标 ABI 上的 IR 类型为 `i64`）。`-fno-builtin`
   时该改写被禁用（`call-graph-and-function-attributes.md` §3.5）。
3. **变参支持**：留给前端里程碑（`overview/implementation-roadmap.md` M2）：`va_start` 在
   x86-64 SysV 上需要寄存器保存区（`reg_save_area`）的栈帧布置，属于 codegen 而非
   优化器的工作；在此之前变参**定义**与 stdarg 一样给出明确诊断（现状：`va_start`
   未定义即编译失败，不产生静默坏代码）。变参**调用**（`printf`）现状已可用——
   调用点只是把实参按原型传下去。
4. **`llvm.expect`/`llvm.assume`**：不引入（`lazy-value-info.md` §3.2 的取舍——
   分支事实经 PredicateInfo 查询层提供，不需要 intrinsic 载体）。

**对 `-O0` 输出的影响**：无（规则 1 保持现状；规则 2 只发生在 LoopIdiom 运行后，
即 `-O1+`）；33 个 codegen 测试零影响。

**工作量与优先级**：`GetOrInsertDeclaration` 约 40 行；LoopIdiom 侧成本记在该文档。
**P2**（LoopIdiom/MemCpyOpt 的软前置：它们的文档先写，落地时再要）。

### 3.7 文本 IR 解析器与 bcc-opt 工具

**现状**：全仓库无 `ir_parser`（已 grep 核实，F24）。IR 只能由 codegen 或 `IRBuilder`
产生：测试输入以 C 源码为主（`testing-and-verification.md` §1.2 的明确决定），
`-O0` 输出无法读回。

**LLVM 的表达**：`parseAssemblyFile/parseAssemblyString`（`llvm/include/llvm/AsmParser/Parser.h:50,65`）
+ `LLParser`（`llvm/lib/AsmParser/LLParser.cpp`）+ `opt` 工具（`llvm/tools/opt/opt.cpp`，
读 `.ll` → 新 PM 管线 → 输出）。

**阻塞的优化/能力**：lit 风格 `.ll` 测试（`testing-and-verification.md` 目前以 C 源码 +
`.check` 代替）；独立运行 opt-like 工具（`docs/llvm_comparison/overview/ir-optimizer-milestones.md` 的
里程碑形态）；把 `-O0` 输出重新读入做二段编译；LLVM 交叉对照的自动化
（把 bcc 的 `.ll` 直接喂给 `opt` 已可行，反向不可）。

**设计**（新增，最小方案）：只解析 **bcc printer 能打印的子集**的递归下降解析器
`include/bcc/ir/ir_parser.hh`：
- 语法 = `src/ir/ir_printer.cc` 输出语法的逆：type 定义/全局/define/declare/块/指令；
  值名槽位编号规则沿用 `NumberFunction`（`ir_printer.cc:364-390`）；
- 不解析：metadata、attribute 组以外的属性拼写（属性组按 §3.3 的输出解析）、
  fast-math、`poison`、向量、`addrspace`、聚合常量的全部嵌套形式（聚合初始化仍由
  codegen 产生）；
- 错误报告：`{line, col, message}`（不接 DiagnosticsEngine，`bcc_ir` 无依赖）；
- 入口：`bool ParseModule(std::string_view text, ir::Module& out, ParseError& err)`；
  解析产物必须通过 `ir::VerifyModule`（`ir-verifier.md`）——**解析器不重复做校验**。
- 工具 `bcc_opt`：`bcc_opt -passes=… [-print-*] [-S] file.ll`——复用 `RunOptimizer`
  （`pipeline-builder-and-cli.md` §4.3），只是输入来自解析器而非 codegen；
  `bcc-cc1` 主体不变。

**对 `-O0` 输出的影响**：无。

**工作量与优先级**：解析器约 600–800 行 + 工具接线约 100 行。**P2**（测试可用 C 源码
输入替代；优先级低于其余各项——把它排在 LoopIdiom/MemCpyOpt 之后、任何"手工写 IR
的测试"需求出现之前即可）。

### 3.8 其他扩展

| 项 | 现状 | LLVM 表达 | bcc 决定 |
|---|---|---|---|
| `fneg`/`frem` | 负号 = `fsub -0.0, %v`（`src/codegen/codegen_expr.cc:471-476`）；`frem` 无（C 的 `%` 对 FP 需 `fmod` 库调用） | `fneg %v`、`frem float %a, %b`（`llvm/docs/LangRef.md`） | **远景**（F20 的一部分）：`fneg` 会让 `-O0` 输出变化但无测试断言 `fsub`（已核实），收益是 InstCombine 的 FP 规则对齐；完整 `fcmp` 谓词集合（`ueq/une/ult…` 无序谓词与 `ord/uno`）同样远景——现状 6+1 谓词（`instruction.hh:220-225`）够 C 语义，扩展由 FP 化简文档拉动 |
| `freeze` | 无（只有 `undef`，`include/bcc/ir/value.hh:152-160`） | `freeze %v`（poison → 任意定值） | **远景**：§3.4 的标志落地后，"标志违反 → poison + freeze"是精确语义；bcc 以 `undef` 近似（§3.4 E5），当且仅当出现"undef 近似导致化简不可证明"的实例再引入 |
| 向量类型 | 无（F15/F19） | `<4 x i32>` | **远景**（`docs/llvm_comparison/README.md` 分类 J 全部不适用项的前提；bcc 目标平台无 SIMD 需求时永不启动） |
| `FastMathFlags` | 无 | `fast` 标志（`llvm/docs/LangRef.md`） | **明确不做**：红线 R3 禁止非逐位等价的 FP 变换，FMF 是 R3 的解除条件，但 bcc 无数值计算目标场景（`optimizer-architecture.md` §1.3 非目标） |
| EH / `personality` / `landingpad` | 无 | `personality`、`invoke`、`landingpad` | **不做**：C 无异常（`optimizer-architecture.md` §1.3）；`nounwind` 属性（§3.3）已覆盖其优化侧收益 |

---

## 4. 数据结构与 Class API 设计（Data Structures & API Design）

以下为**修改后的定义**（差异部分带注释；全部为提案）。标志位的公共存储放在
`Instruction`（`SubclassOptionalData` 的对应物），私有指令类经 protected 访问器使用。

### 4.1 `include/bcc/ir/instruction.hh`（修改）

```cpp
class Instruction : public Value {
 public:
  // …现有成员不变（GetOpcode/GetParent/GetOperand…，instruction.hh:74-100）…

  ///--- 源码位置（§3.5）---
  bool HasDebugLoc() const noexcept { return line_ != 0; }
  uint32_t GetLine() const noexcept { return line_; }
  uint16_t GetColumn() const noexcept { return col_; }
  uint16_t GetFileId() const noexcept { return file_id_; }
  void SetDebugLoc(uint16_t file_id, uint32_t line, uint16_t col) {
    file_id_ = file_id; line_ = line; col_ = col;
  }

 protected:
  Instruction(Opcode opcode, const Type* type, std::vector<const Value*> operands)
      : Value(ValueKind::kInstruction, type), opcode_(opcode),
        operands_(std::move(operands)) {}

 private:
  Opcode opcode_;
  BasicBlock* parent_ = nullptr;
  std::vector<const Value*> operands_;
  uint16_t file_id_ = 0;   // Module 级文件名表的下标（§4.6）
  uint32_t line_ = 0;      // 0 = 无位置
  uint16_t col_ = 0;
};

/// select 指令（§3.1，新增类）。
class SelectInst final : public Instruction {
 public:
  SelectInst(const Type* type, const Value* cond, const Value* true_value,
             const Value* false_value)
      : Instruction(Opcode::kSelect, type, {cond, true_value, false_value}) {}
  const Value* GetCondition() const noexcept { return GetOperand(0); }
  const Value* GetTrueValue() const noexcept { return GetOperand(1); }
  const Value* GetFalseValue() const noexcept { return GetOperand(2); }
  static bool ClassOf(const Value* v) noexcept {
    const auto* i = v->As<Instruction>();
    return i && i->GetOpcode() == Opcode::kSelect;
  }
};
```

`Opcode` 枚举（`instruction.hh:15-64`）追加：`kSelect`（§3.1）；远景项 `kFneg`/`kFRem`/
`kFreeze` 不在本期（§3.8）。

### 4.2 `LoadInst` / `StoreInst`（修改，§3.2）

```cpp
class LoadInst final : public Instruction {
 public:
  /// is_volatile/is_atomic 由 codegen 从 Qualifiers 填入（§3.2）；atomic 首期恒
  /// seq_cst，不另存内存序。
  LoadInst(const Type* loaded_type, const Value* ptr, uint64_t align,
           bool is_volatile = false, bool is_atomic = false)
      : Instruction(Opcode::kLoad, loaded_type, {ptr}), align_(align),
        volatile_(is_volatile), atomic_(is_atomic) {}

  const Value* GetPointer() const noexcept { return GetOperand(0); }
  uint64_t GetAlign() const noexcept { return align_; }
  bool IsVolatile() const noexcept { return volatile_; }
  bool IsAtomic() const noexcept { return atomic_; }
  // ClassOf 不变。

 private:
  uint64_t align_;
  bool volatile_ = false;
  bool atomic_ = false;
};

class StoreInst final : public Instruction {
 public:
  StoreInst(const Type* void_type, const Value* value, const Value* ptr,
            uint64_t align, bool is_volatile = false, bool is_atomic = false);
  const Value* GetValueOperand() const noexcept;   // 不变
  const Value* GetPointer() const noexcept;        // 不变
  uint64_t GetAlign() const noexcept;
  bool IsVolatile() const noexcept { return volatile_; }
  bool IsAtomic() const noexcept { return atomic_; }

 private:
  uint64_t align_;
  bool volatile_ = false;
  bool atomic_ = false;
};
```

### 4.3 `BinaryOperator` / `GEPInst`（修改，§3.4）

```cpp
class BinaryOperator final : public Instruction {
 public:
  enum Flag : uint8_t {
    kNone  = 0,
    kNuw   = 1 << 0,   ///< add/sub/mul/shl：无符号不回绕
    kNsw   = 1 << 1,   ///< add/sub/mul/shl：有符号不回绕
    kExact = 1 << 2,   ///< sdiv/udiv/lshr/ashr：余数为零（远景使用）
  };

  BinaryOperator(Opcode opcode, const Type* type, const Value* lhs,
                 const Value* rhs, uint8_t flags = kNone)
      : Instruction(opcode, type, {lhs, rhs}), flags_(flags) {}

  const Value* GetLHS() const noexcept { return GetOperand(0); }
  const Value* GetRHS() const noexcept { return GetOperand(1); }
  uint8_t GetFlags() const noexcept { return flags_; }
  bool HasNoSignedWrap() const noexcept { return flags_ & kNsw; }
  bool HasNoUnsignedWrap() const noexcept { return flags_ & kNuw; }
  bool IsExact() const noexcept { return flags_ & kExact; }
  void SetFlag(Flag f) noexcept { flags_ |= f; }
  void DropWrapFlags() noexcept { flags_ &= ~(kNuw | kNsw); }   // 改写运算时必须调用
  // ClassOf 不变。

 private:
  uint8_t flags_ = kNone;
};

class GEPInst final : public Instruction {
 public:
  /// inbounds 现在是可查询的标志（§3.4）；codegen 恒置 true。
  GEPInst(const Type* ptr_type, const Type* source_type, const Value* base,
          std::vector<const Value*> indices, bool inbounds = true);
  bool IsInBounds() const noexcept { return inbounds_; }
  void SetInBounds(bool b) noexcept { inbounds_ = b; }
  // GetSourceType/GetBase/GetIndex… 不变（instruction.hh:186-192）。

 private:
  const Type* source_type_;
  bool inbounds_ = true;
};
```

### 4.4 `Function`（修改，§3.3）

```cpp
#include "bcc/ir/attributes.hh"   // FunctionAttributes：定义见
                                  // call-graph-and-function-attributes.md §4.1

class Function final : public GlobalValue {
 public:
  // …现有成员不变（function.hh:17-57）…
  const FunctionAttributes& GetAttributes() const noexcept { return attrs_; }
  FunctionAttributes& GetAttributes() noexcept { return attrs_; }

 private:
  const FunctionType* fn_type_;
  std::vector<std::unique_ptr<Argument>> args_;
  std::vector<std::unique_ptr<BasicBlock>> blocks_;
  FunctionAttributes attrs_;     // 新增
  bool is_used_ = false;
};
```

参数属性（`nonnull/noalias/…`）存于 `FunctionAttributes::params`；call 侧参数属性由
Verifier 保证"call 处与被调方声明一致或更弱"。

### 4.5 `CallInst`（修改，§3.6 的远景联动）

```cpp
class CallInst final : public Instruction {
 public:
  enum class TailKind : uint8_t { kNone, kTail, kMustTail };

  CallInst(const FunctionType* fn_type, const Value* callee,
           std::vector<const Value*> args, TailKind tail = TailKind::kNone);
  TailKind GetTailKind() const noexcept { return tail_; }
  void SetTailKind(TailKind t) noexcept { tail_ = t; }   // tailcallelim 落地时使用
  // GetFunctionType/GetCallee/GetArg… 不变（instruction.hh:368-371）。

 private:
  const FunctionType* fn_type_;
  TailKind tail_ = TailKind::kNone;
};
```

说明：`tail` 标志不是本期必需——`docs/llvm_comparison/opt/…` 的 `tailcallelim`（O2 管线成员）落地时
才有生产者；列出以保证 §4 的定义集完整。Printer 打印 `tail call …`。

### 4.6 `Module` / `IRBuilder`（修改，§3.5/§3.6）

```cpp
class Module {
 public:
  // …现有成员不变（module.hh:23-69）…

  /// 按需取/建一个声明（LoopIdiom 生成 memset/memcpy 调用用，§3.6）。
  /// 已存在同名且同签名的函数时返回它；否则创建 declare。
  ir::Function* GetOrInsertDeclaration(std::string_view name,
                                       const FunctionType* fn_type);

  /// 文件名表（DebugLoc 的 file_id → 路径，§3.5）。
  uint16_t RegisterFile(std::string path);
  std::string_view GetFile(uint16_t id) const;

 private:
  std::vector<std::string> file_names_;
};

class IRBuilder {
 public:
  // …现有 Create* 不变（ir_builder.hh:38-140）…

  SelectInst* CreateSelect(const Value* cond, const Value* tv, const Value* fv,
                           std::string name = "");                   // §3.1
  LoadInst* CreateLoad(const Type* type, const Value* ptr, uint64_t align,
                       bool is_volatile, bool is_atomic,
                       std::string name = "");                       // §3.2 新重载
  StoreInst* CreateStore(const Value* value, const Value* ptr,
                         uint64_t align, bool is_volatile, bool is_atomic);
  BinaryOperator* CreateBinOp(Opcode opcode, const Value* lhs,
                              const Value* rhs, uint8_t flags = 0,
                              std::string name = "");                // §3.4 新重载

  /// 当前源码位置（codegen 在 EmitStmt/表达式入口更新，§3.5）；
  /// Append（ir_builder.hh:143-147）对每条新建指令调用 SetDebugLoc。
  void SetCurrentDebugLocation(uint16_t file_id, uint32_t line, uint16_t col);
  void ClearCurrentDebugLocation();
};
```

### 4.7 `IRPrinter`（修改）

```cpp
class IRPrinter {
 public:
  // …现有 Print 系列不变（ir_printer.hh）…
  /// -print-loc 开启时为 true：每条带位置的指令行尾输出 "; loc: <file>:<l>:<c>"。
  void SetPrintLocations(bool v) noexcept { print_loc_ = v; }

 private:
  void PrintAttributesGroup(const Function& f);   // §3.3：收集/编号 #N 并打印组定义
  bool print_loc_ = false;
};
```

打印顺序对齐 LLVM：`define <linkage> <ret> @f(<params>) #0 { … }` + 尾部
`; Function Attrs:` 注释与 `attributes #N = { … }` 组（格式样例见
`call-graph-and-function-attributes.md` §3.3）；`load/store` 的 `volatile`/`atomic` 在
类型关键字之后；算术标志紧跟 mnemonic（`add nsw i32`）；`select` 无类型后缀（值类型
即结果类型）。

### 4.8 所有权、生命周期与模块依赖

- 全部新增成员都是值成员：指令的标志/位置随指令存活；`FunctionAttributes` 随函数；
  文件名表随 `Module`。不引入新的堆分配与跨对象指针。
- 解析器（§3.7）产出的 `Module` 与 codegen 产物同构，同一 Verifier/PassManager 路径。
- 依赖方向不变：`bcc_ir` 不引入新依赖；codegen 侧读 AST 的限定符（`ast/type.hh`）是
  既有方向（`bcc_codegen → bcc_ast`，`src/CMakeLists.txt:1-10`）。

---

## 5. 文件变更清单（File Changes）

| 路径 | 变更 | 内容 | 对应小节 |
|---|---|---|---|
| `include/bcc/ir/attributes.hh` | 新增 | `FunctionAttr`/`ParamAttr`/`FunctionAttributes`（与 `call-graph-and-function-attributes.md` 共用） | §3.3 |
| `include/bcc/ir/instruction.hh` | 修改 | `Opcode::kSelect`、`SelectInst`、`Instruction` 位置字段、load/store 标志、BinOp 标志、GEP `inbounds_`、Call `TailKind` | §3.1/§3.2/§3.4/§3.5 |
| `include/bcc/ir/function.hh` | 修改 | `attrs_` 成员与访问器 | §3.3 |
| `include/bcc/ir/module.hh` | 修改 | `GetOrInsertDeclaration`、文件名表 | §3.5/§3.6 |
| `include/bcc/ir/ir_builder.hh` | 修改 | `CreateSelect`、带标志/带 volatile 的重载、`SetCurrentDebugLocation`、`Append` 填位置 | §3.1/§3.2/§3.4/§3.5 |
| `include/bcc/ir/ir_parser.hh`、`src/ir/ir_parser.cc` | 新增 | 递归下降解析器（bcc 输出子集） | §3.7 |
| `src/ir/instruction.cc` | 修改 | 新指令类构造、`GetOpcodeName("select")`、`GetPredicateName` 不变 | §3.1 |
| `src/ir/ir_printer.cc` | 修改 | select/volatile/atomic/标志/属性组/`; loc:` 注释；GEP 按标志打印 inbounds | §3.1–§3.5 |
| `src/ir/ir_context.cc` | 修改 | 文件名表辅助（若放 Module 则本行无） | §3.5 |
| `src/codegen/codegen_expr.cc` | 修改 | 三元 select 快路径（:820-843 改造）、`EmitScalarArith`(:572)/`EmitIncDec`(:500)/一元负号(:471-480) 置 `nsw`、`EmitLValue`/`EmitLoadOfLValue` 传限定符、`SetCurrentDebugLocation` 调用 | §3.1/§3.2/§3.4/§3.5 |
| `src/codegen/codegen_function.cc` | 修改 | 参数限定符（restrict → `noalias`）、`_Noreturn` 传递、`noreturn` 函数调用点后补 `unreachable`（可选） | §3.2/§3.3 |
| `src/codegen/codegen_module.cc` | 修改 | `GetOrCreateFunction` 置 `kNoReturn`/`kNoUnwind`；`RegisterFile`；`-Os/-Oz` 属性（驱动侧） | §3.3/§3.5 |
| `src/codegen/codegen_stmt.cc` | 修改 | 语句级 `SetCurrentDebugLocation` | §3.5 |
| `include/bcc/codegen/codegen_value.hh` | 修改 | `Address`/`LValue` 携带限定符位 | §3.2 |
| `src/CMakeLists.txt` | 修改 | `bcc_ir` 加入 `ir/ir_parser.cc`；无新库 | §3.7 |
| `bin/`（`bcc_opt` 新工具） | 新增 | `bin/bcc_opt.cc`：解析 `.ll` → `RunOptimizer` → 打印 | §3.7 |
| `tests/unittest/frontend/codegen_test.cc` | 修改 | :140-142 三元断言改 `select`；:48/:185 改 `add nsw i32`/`shl nsw i32`；新增 volatile/atomic/noreturn/select/位置各一组用例 | §3.1–§3.5 |
| `tests/unittest/ir/ir_parser_test.cc`、`ir_flags_test.cc` | 新增 | 解析往返（print → parse → print 逐字节一致）、标志合法性 | §3.7 |
| `tests/regression/opt/ir_extensions/*.c` + `*.check` | 新增 | §7 的正负例 | 全部 |
| `tests/CMakeLists.txt` | 修改 | 接入上述 target；`bcc_opt` 工具进入 `bin/` 构建 | 全部 |

不变项：`src/ir/value.cc`（无新字段）、`src/ir/ir_context.cc` 常量表、
`src/codegen/codegen_types.cc`（类型转换不受影响）。

---

## 6. 命令行选项（Command-Line Options）

| 选项 | LLVM 对应 | bcc 设计 | 小节 |
|---|---|---|---|
| `clang -O0` 下 IR 含 select/`nsw`/volatile | 同左（Clang 任何级别都发标志） | codegen 恒发（§3.1–§3.4），无开关 | — |
| `opt -disable-output`+`-print-after-all` | 观测 | `bcc-cc1 -print-after-all`（既有观测约定） | — |
| `opt -view-delinearization` 等 pass 特有项 | — | 不适用 | — |
| `-print-loc` | `opt -print-module-scope` 之外的调试选项族（LLVM 无同名项；`DebugLoc` 由 metadata 打印） | `bcc-cc1 -emit-ir -print-loc x.c`：指令行尾 `; loc:` | §3.5 |
| `-fno-builtin` | clang：关 libcall 知识 | `bcc-cc1 -emit-ir -fno-builtin` | §3.6 |
| `-Os`/`-Oz` | clang → `optsize`/`minsize` 属性 | 同（`call-graph-and-function-attributes.md` §6.3） | §3.3 |
| `bcc_opt -passes=… file.ll` | `opt -passes=… file.ll`（`llvm/tools/opt/opt.cpp`） | 新工具（§3.7） | §3.7 |
| `-Xopt -emit-nsw=false`（过渡开关） | 无 | 提案：§3.4 落地的第一个版本提供，用于现有差分语料的二分定位；稳定后移除 | §3.4 |

### 6.1 与优化级别的关系

所有扩展都是**codegen 语义事实**，与优化级别无关（`-O0` 也带标志/属性——与 Clang
一致）；`-O0` 管线不运行优化器，因此"`-O0` 输出变化"只影响 golden 文件，不影响行为。

---

## 7. 测试与验证方案（Testing & Verification）

### 7.1 每个扩展的正负例

| 扩展 | 正例（应触发/应表达） | 负例（不得触发/不得改变） |
|---|---|---|
| select（§3.1） | `a > b ? a : b` → `select i1`；臂为常量/load | 臂含函数调用或除法 → 保持 CFG+phi；语句上下文 `x ? f() : g();` → CFG；`&&`/`||` 值 → `phi i1` 不变 |
| volatile/atomic（§3.2） | `volatile int x;` 的每次读写带 `volatile`；`volatile` 局部不被 mem2reg 提升 | 普通 `int x` 的 IR **逐字节不变**；`atomic` 默认 `seq_cst` 打印 |
| 属性（§3.3） | `_Noreturn` 函数带 `noreturn`；全部函数带 `nounwind`；`-Os` 带 `optsize` | 非 noreturn 函数不得出现 `noreturn`；`-O0` 不得出现 `optsize`；`noundef` 不由 codegen 填 |
| nsw/inbounds（§3.4） | 有符号 `a+b`/`i++`/`-x`/`i<<1` 带 `nsw`；无符号 `a+b` 无标志；GEP 带可查询 `inbounds` | `unsigned` 加法不得置 `nuw`；`sdiv`/`and`/`or`/`ashr` 不带 wrap 标志 |
| DebugLoc（§3.5） | `-print-loc` 下每条指令带 `; loc:`；remark 前缀 `file:line:col` | 默认输出逐字节不变；pass 新建的指令位置为空（不得继承插入点的旧位置——防止误导） |
| intrinsic/libcall（§3.6） | LoopIdiom 后出现 `declare void @memset(...)` 与 `call void @memset(...)`（设计目标） | `-fno-builtin` 不生成；codegen 阶段不生成任何 intrinsic；变参定义仍报明确错误 |
| 解析器（§3.7） | print → parse → print 逐字节往返一致；畸形输入（缺括号/坏类型）报 `{line,col,message}` | 不接受 metadata/poison/向量；解析产物必须过 `VerifyModule` |
| §3.8 | —（远景） | FMF/EH 明确不出现 |

### 7.2 单元测试代码与预期结果

```cpp
TEST_F(CodeGenTest, VolatileAccessesAreMarked) {
  std::string ir = EmitIR("int f(void) { volatile int x = 1; x = 2; return x; }");
  EXPECT_TRUE(Contains(ir, "store volatile i32 1, ptr %x"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 2, ptr %x"));
  EXPECT_TRUE(Contains(ir, "load volatile i32, ptr %x"));
  EXPECT_FALSE(Contains(ir, "store volatile i32 1, ptr %retval"));  // retval 非 volatile
}

TEST_F(CodeGenTest, SignedArithCarriesNswUnsignedDoesNot) {
  std::string ir = EmitIR(
      "int s(int a, int b) { return a + b; } "
      "unsigned u(unsigned a, unsigned b) { return a + b; }");
  EXPECT_TRUE(Contains(ir, "add nsw i32"));
  EXPECT_FALSE(Contains(ir, "add nuw i32"));
  EXPECT_TRUE(Contains(ir, "add i32 %u, %u"));     // 无标志（无符号）
}
```

### 7.3 语义等价性验证

- 每个标志位都是**承诺**：负例测试（§7.1）+ 差分执行（`tests/differential/opt_diff_test.sh`
  语料加入 volatile/restrict/有符号溢出边界用例——溢出边界用例必须避免触发 UB 本身）。
- `nsw` 类化简（Reassociate/InstCombine 落地时）用 i8 穷举验证"带标志规则只在无溢出
  域成立"（`testing-and-verification.md` §3.4 第 3 道防线）。
- 解析器：往返一致性 + `llvm-as` 交叉验证（bcc 打印的 IR 必须被 `llvm-as` 接受，
  在回归 runner 中对每个用例冒烟）。

### 7.4 测试文件路径与自动化集成

`tests/unittest/frontend/codegen_test.cc`（扩展）、`tests/unittest/ir/{ir_flags,ir_parser}_test.cc`、
`tests/regression/opt/ir_extensions/`；全部经 `tests/CMakeLists.txt` 进 ctest
（先修 `optimizer-architecture.md` §3.3 的 `enable_testing()` 位置）。

---

## 8. 可观测性设计（Observability）

- **标志/属性可见性**：`-print-after-all` 的 IR dump 自带新语法（`add nsw`、
  `load volatile`、属性组）；`-print-loc` 提供位置注释（§3.5）。
- **统计**（`observability.md` 的 `STATISTIC` 约定，按扩展记）：
  `STATISTIC(NumSelectEmitted, "Number of select instructions emitted by codegen")`、
  `STATISTIC(NumVolatileAccesses, "Number of volatile load/store in module")`、
  `STATISTIC(NumNswFlags, "Number of nsw flags emitted")`、
  `STATISTIC(NumParseErrors, "Number of IR parse errors")`。
- **remark 定位**：DebugLoc 落地后，`observability.md` §4.3 的 `Remark` 补
  `file:line:col` 字段，文本 sink 输出形如
  `x.c:12:9: remark: loop-unroll: function 'sum': loop unrolled by 4`（目标格式）。
- **Verifier 反馈**：非法标志组合（如 `or exact`）由 `ir-verifier.md` 的检查项报告，
  `-verify-each` 把违例定位到产生它的 pass。

---

## 9. 实施计划与验收标准（Implementation Plan & Acceptance Criteria）

### 9.1 推荐落地顺序

| # | 扩展 | 优先级 | 前置 | 理由 |
|---|---|---|---|---|
| 1 | §3.2 volatile/atomic | **P0** | 无（IR/builder/printer 可独立做；codegen 的 LValue 改造在 `ir-mutation-foundation.md` 之后更顺） | R1 是 mem2reg/SROA/EarlyCSE/GVN/DSE 的**正确性**硬前置，越晚风险越大 |
| 2 | §3.4 nsw/nuw/exact + inbounds | **P0** | 无 | R2；Reassociate/InstCombine/IndVars/LSR 的前提；差分语料刷新宜早（一次刷新覆盖后续所有 pass 文档的样例） |
| 3 | §3.3 属性 | P1 | 无 IR 层依赖；推断部分等 `call-graph-and-function-attributes.md` | R6；IPO 三文档的前置 |
| 4 | §3.5 DebugLoc | P1 | `Module` 文件表（很小） | 第一个带 remark 的 pass 之前 |
| 5 | §3.1 select | P1 | 无 | SimplifyCFG/InstCombine/JumpThreading/GVN/SCCP 文档落地时需要 |
| 6 | §3.6 libc 调用生成 | P2 | `Module::GetOrInsertDeclaration` | LoopIdiom/MemCpyOpt 落地时 |
| 7 | §3.7 解析器 + `bcc_opt` | P2 | §3.1–§3.5 的打印语法定型（解析器跟着 printer 走） | 测试目前可用 C 源码输入 |
| 8 | §3.8 | 远景 | 按需 | 见 §3.8 表 |

### 9.2 解锁矩阵（扩展 × 被解锁/被加固的优化）

| 扩展 \ 优化文档 | mem2reg/SROA (D) | EarlyCSE/GVN (F) | DSE/BDCE (C) | MemCpyOpt (F) | LICM/LoopIdiom/IndVars/LSR (G) | Reassociate (F) | InstCombine/SCCP (B) | SimplifyCFG/JumpThreading/CVP (E) | Inline/FunctionAttrs/GlobalOpt (H) | 观测/remark |
|---|---|---|---|---|---|---|---|---|---|---|
| §3.1 select | — | ● | ○ | ○ | ○ | ●（min/max 识别） | ● | ● | ○ | — |
| §3.2 volatile/atomic | **◉ 正确性** | **◉** | **◉** | **◉** | ◉ | — | ○（不变式断言） | — | — | — |
| §3.3 属性 | ○（可提升性判定的辅助） | ○ | ●（readonly call 非障碍） | ● | ●（readnone 提升自由度） | — | ○ | ○（noreturn 简化 CFG） | **◉** | ○ |
| §3.4 nsw/inbounds | — | ●（无 UB 前提的合并） | ○ | — | **◉**（SCEV 前提） | **◉** | ●（`(x+1)>x` 族） | ○ | — | — |
| §3.5 DebugLoc | — | — | — | — | — | — | — | — | — | **◉** |
| §3.6 libc 调用 | — | ○ | ●（memset 杀 store） | **◉** | ●（LoopIdiom 闭环） | — | ○（libcall 化简） | — | — | — |
| §3.7 解析器 | ○（.ll 测试） | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ | ○ |

◉ = 硬前置或正确性前提；● = 显著增强；○ = 间接受益；— = 无关。

### 9.3 任务表与完成定义

| 任务 | 前置 | 交付物 | 验收标准 |
|---|---|---|---|
| R1 §3.2 volatile/atomic | 无 | IR 字段 + codegen + printer + Verifier 项 + §7 用例 | volatile 用例正确标注；33 个 codegen 测试零回归；mem2reg 文档的 C5 检查接入并全绿 |
| R2 §3.4 标志 | 无 | BinOp/GEP 标志 + codegen 置位 + printer + `-Xopt -emit-nsw=false` 过渡开关 | §7.2 第二例；2 处断言更新；差分语料全绿后移除过渡开关 |
| R3 §3.3 属性（IR 部分） | 无 | `attributes.hh` + `Function` + printer 属性组 | bcc 带属性 IR 通过 `llvm-as`；`_Noreturn` 端到端 |
| R4 §3.5 DebugLoc | R3 的 `Module` 改动（同文件） | 位置字段 + builder 填充 + `-print-loc` + remark 字段 | 默认输出逐字节不变；remark 前缀格式快照 |
| R5 §3.1 select | 无 | `SelectInst` + codegen 快路径 + printer + Verifier | §7.1 正负例；`cond.*` 断言更新 |
| R6 §3.6 libc 调用 | R3（`-fno-builtin` 属性） | `GetOrInsertDeclaration` + LoopIdiom 接线（随该文档） | LoopIdiom 文档验收 |
| R7 §3.7 解析器 + `bcc_opt` | R1–R5 打印语法定型 | `ir_parser.hh/cc` + `bin/bcc_opt.cc` | 往返一致 + `VerifyModule` 全绿 |
| R8 §3.8 评估 | 各自触发条件 | 评估记录（不实现） | — |

完成定义：解锁矩阵中所有 ◉ 项的依赖方（对应优化文档）在其 §1.2/§3.1 引用的前置已
落地并通过各自的验收；33 个 codegen 测试（更新后）与 986 个既有测试全绿；
`bcc-cc1 -emit-ir -O0` 的输出与设计规则逐条一致（volatile 标注、有符号 `nsw`、属性组、
select 快路径）。

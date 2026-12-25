# IR 设计 C 特性覆盖评估

> 评估对象:`ir.md` + `include/bcc/ir/`(type/value/instruction/module/function/ir_context)+ `src/codegen/` 实现。
> 结论:对当前 AST/Sema 支持的 C 子集够用;以下是补齐完整 C 覆盖所需的缺口清单,按优先级排列。
>
> **2026-12-19 clang 24 实测对照更新**:全部条目已用本地构建的 clang
> (`/home/gc/llvm-project/build/bin/clang`,24.0.0git,`-std=c11 -O0 -S -emit-llvm`)
> 逐特性对照验证,clang 的 IR 形态已标注在各条目内(标记 **clang:** 的行)。
> 对照脚本(特性测试组)在 `~/c11gap/*.c`。文档基线原为 23.1.8,token dump
> 级可能有少量版本偏差,IR 构造层面无影响。
> 相关文档:`docs/llvm_comparison/opt/infra/ir-extensions-roadmap.md`(优化器视角的 volatile/
> atomic/属性设计,§3.2/§3.3)与本清单相互印证。

## 已支持的主要功能

- 全部整数类型、enum、`_Bool`(`iN` {1,8,16,32,64};内存 i8 / 控制流 i1)
- float/double;不透明 `ptr`(函数指针 cast 天然免费)
- 数组、decay、多维 `[N x T]`;incomplete → `[0 x T]`
- struct/union/位域(显式 padding;位域走字节偏移 GEP + shift/mask)
- 全部语句:if/loop/switch(真 `switch` 指令)/goto/label/return
- 全部标量表达式:arith/bit/shift/cmp/短路 CFG + phi/赋值/逗号/`?:`/call
- 聚合赋值/初始化(聚合 load/store + `ConstantAggregate` 骨架)
- 全局符号:3 种 linkage、tentative → zeroinitializer、const→`constant`、
  静态局部 `f.x`、字符串池 unnamed_addr、两遍 emit 解决前向引用
- `_Generic`/`_Static_assert`/`sizeof`/`_Alignof`(Sema 期消化)
- `_Alignas`(alloca/global/load/store 均带 align)
- `const`/`restrict`/`register`(Sema 消化 / hint)
- **实测对照组(2026-12-19)**:`_Alignas`/`_Generic`/`_Static_assert`/`?:`
  对照 clang 输出无缺口 ✓

### `volatile` 访存（已实现）

`LoadInst` 和 `StoreInst` 分别记录 `IsVolatile()`。IRBuilder 默认创建普通
访存，IRPrinter 按标志输出 `load volatile` 或 `store volatile`。
CodeGen 从左值类型取得限定符，区分指针本身和指针指向的对象。
数组退化保留元素限定符，位域读改写保留存储单元的访问标志。
聚合复制分别判断源和目的对象，按值传参前显式读取 volatile 对象。

回归测试见 `IrMutationTest.VolatileIsAnAccessProperty` 和
`CodeGenTest.Volatile*`。后续实现 DCE、CSE 和 mem2reg 时，应保留
volatile 访存的次数和相对顺序。

---

## 崩溃 — 预处理器段错误(2026-12-23 远端基线发现,阻塞回归套件)

> **复现环境**:阿里云 ECS `ecs-user@47.114.108.14`(Ubuntu 26.04 x86-64,
> gcc 15.2,`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release &&
> cmake --build build -j2`,clang 21.1.8)。三例均在 bcc 进程内 SIGSEGV
> (退出码 139),与差分对照的 clang 无关——`bcc-cpp` 单独跑同一输入即可
> 复现,不经过 runner、不调用 clang。
> **如何测出**:跑 pp/lexer 回归套件时进程中途段错误且无 gtest 最终摘要;
> 用 `--gtest_filter` 单跑定位到具体用例号;再用 `bcc-cpp` 直接跑该输入
> 确认崩溃在 bcc 自身;最后对两套件目录全部 `.c` 逐个 `bcc-cpp` 普查,
> 退出码 ≥130 的输入全量只有下列三例(普查即下文 C1–C3,无其他)。
> 注:2026-12-19 备忘(本地 32 核/clang-24 机器)回归 993 项能跑完,
> 未记录崩溃——三例可能是 UB 在不同工具链/优化级别下的显性化,
> 建议先用 `-fsanitize=address` 或 `-O0 -g` 构建确认根因,再修。

### C1. `#pragma GCC poison` → 段错误

- **输入**:`tests/regression/preprocessor/clang_c/pragma_poison.c`
- **套件现象**:`./build/tests/regression/preprocessor/bcc_pp_regression`
  跑到第 184 号用例(`GetParam() = clang_c/pragma_poison.c`)段错误,
  输出止于 `[ RUN ] .../184`,无摘要;`--gtest_filter="*OutputMatchesClang/184"`
  单跑同样 139。
- **最小复现**:
  ```sh
  ./build/bin/bcc-cpp -P -I tests/regression/preprocessor/clang_c \
    tests/regression/preprocessor/clang_c/pragma_poison.c   # exit 139
  ```
- **输入特征**:直接 `#pragma GCC poison rindex` 与经 `_Pragma`
  间接 poison(`#define BAR _Pragma("GCC poison XYZW")`)混用。

### C2. `#pragma mark`(带撇号)→ 段错误

- **输入**:`tests/regression/lexer/clang_c/pragma-mark.c`
- **套件现象**:`./build/tests/regression/lexer/bcc_lex_regression` 在第
  55 号用例段错误(`GetParam()` 推定为 `clang_c/pragma-mark.c`:54 号
  `pedantic-macro-interplay.c` 有显式 FAILED 行,枚举按 `.c` 字母序),
  套件中止,无摘要。
- **最小复现**:
  ```sh
  ./build/bin/bcc-cpp -P tests/regression/lexer/clang_c/pragma-mark.c  # exit 139
  ```
- **输入特征**:`#pragma mark Mike's world` 与 `_Pragma("mark foo ' bar")`
  ——pragma 文本含未配对的单引号。

### C3. `#pragma message` → 段错误

- **输入**:`tests/regression/lexer/clang_c/pragma-message.c`
- **套件现象**:排除 55 号后 lexer 套件改在 56 号(本例)段错误;
  `pragma-message2.c` 不崩(普查已覆盖)。
- **最小复现**:
  ```sh
  ./build/bin/bcc-cpp -P tests/regression/lexer/clang_c/pragma-message.c  # exit 139
  ```

---

### 1. `long double` 与 x86-64 SysV ABI（已实现）

IR 使用 `x86_fp80`，对象大小和自然对齐均为 16 字节。字面量、静态初始化、
常量折叠和类型转换保留 x87 精度。常量唯一化和 `0xK` 输出只使用 80 位编码，
忽略对象末尾的填充。内建 `<float.h>` 同步提供 x87 的 `LDBL_*` 常量。

用 Clang 18 编译 bcc 输出的 IR 后，通过 `nm -S` 确认
`long double a[2]` 占 32 字节，含 `long double` 和 `int` 的 union
以浮点成员初始化时占 16 字节。跨编译单元的传参、返回及变参调用见
`AbiParamAttrTest.LongDoubleLayoutAndCallsMatchSystemCompiler`。

**宿主限制** 当前编译器使用小端原生 x87 `long double` 解析和计算常量。
若要在其他浮点格式的宿主上交叉编译，需补齐与宿主无关的扩展精度运算。

### 2. `_Atomic` 与 `<stdatomic.h>`（已支持无锁标量）

支持 `_Atomic int`、`_Atomic(T)` 和 `int * _Atomic`。当前 x86-64 SysV
目标支持自然对齐的 1、2、4、8 字节整数、指针、`float` 和 `double`。

- 普通原子读写默认使用 `seq_cst`，保留独立的 `volatile` 标志。
  初始化未发布的对象时，`atomic_init` 直接写入初值。
- 整数与指针加减等操作使用 `atomicrmw`，指针步长按元素大小缩放。
  乘除、移位和浮点复合更新使用 `cmpxchg` 重试，右侧表达式只求值一次。
- 内建头支持显式内存序、强弱比较交换、`atomic_flag`、线程栅栏和信号栅栏。
  `consume` 按 `acquire` 实现。运行时内存序表达式保留求值，按
  `seq_cst` 保守实现。常量内存序不合法时由 Sema 报错。
- 测试见 `CodeGenTest.Atomic*`、`SemaTest.Atomic*`、
  `VerifierTest.AtomicRejectsInvalidOrderingAndTypes` 和
  `AbiParamAttrTest.AtomicOperationsMatchSystemCompiler`。

**待补齐** 聚合原子对象、`long double` 和 packed 原子成员目前会报错。
后续需要为非无锁对象确定布局、对齐及运行库调用方式，并据此扩展
`atomic_is_lock_free`。原子位域也会报错。

---

## P1 — 表达力硬缺口(能 parse / 该支持但直接报错)

### 3. 静态初始化器中的非零位域

`struct S { unsigned b : 3; } s = { 5 };` 仍然报错。需要按位域布局将
常量合并到对应存储单元，覆盖相邻位域、截断、符号和 union 成员。

#### 已支持的常量表达式与地址重定位

已支持常量 GEP、`inttoptr` 和 `ptrtoint`，由 `IRContext` 统一管理。
静态初始化器可引用 `&arr[3]`、`&s.f`、`a + 3` 和 `(int*)0x1000`。
参见 [ConstantExpr 的唯一化与替换](ir/design/value-user-use.md) 和
`CodeGenTest.StaticAddressExpressions`。

- 已支持 `offsetof` 的整数常量求值，包含嵌套成员和常量数组下标。
  参见 `SemaTest.OffsetofIsAnIntegerConstantExpression` 和
  [布局断言](docs/design/attribute.md)。
- 已支持 union 常量初始化器中的地址重定位。按活动成员生成带显式填充的
  存储类型，保留符号引用和常量 GEP。参见
  `CodeGenTest.UnionInitializersPreserveAddressConstants` 和
  `AbiParamAttrTest.UnionRelocationsMatchSystemCompiler`。

### 4. 变参函数定义(va_arg)

已支持标量变参调用。聚合类型传入 `...` 仍会报错，需要补齐 ABI 分类。
目前无法定义读取变参的函数。`lib/Headers/stdarg.h` 是存根
(第 7 行注释明确 va_start/va_arg/va_end/va_copy 未降级)。

- **clang**:`call void @llvm.va_start.p0(ptr %6)` / `llvm.va_end` intrinsics
  (+ `va_arg` 指令,现代 clang 亦走 intrinsic 展开)
- **bcc 实测**:`va_start` 报"call to undeclared function"
- 方案 A(推荐,同 LLVM):intrinsics 机制 + `llvm.va_start/va_end` +
  `kVAArg` 指令(对应 LLVM `va_arg`)
- 方案 B:codegen 手动展开 SysV `va_list` 结构(gp_offset/fp_offset/
  reg_save_area/overflow_arg_area)—— 把 ABI 细节塞进 codegen,不推荐

### 5. VLA

`AllocaInst` 没有元素个数操作数;`VariableArrayType` 降级为 `[0 x T]`
占位(`codegen_types.cc:52-57`),`codegen_decl.cc` 直接报
`err_codegen_cannot_compile`。

- **clang**:`%a = alloca i32, i64 %n` + `llvm.stacksave` / `llvm.stackrestore`
  (作用域退出恢复栈指针)
- 需要:`alloca T, i64 %n` 动态操作数 + stacksave/stackrestore(依赖
  intrinsics 机制,见 §8.1)
- 合规捷径:声明 `__STDC_NO_VLA__=1`(C11 允许)

### 6. `_Thread_local`

两端都缺:lexer 有 `kThreadLocal` token 但 parser 没接进 `StorageClass`
(`src/parse/` 无任何 ThreadLocal 处理);`GlobalVariable` 没有 TLS 标志。

- **clang**:`@counter = thread_local global i32 0` /
  `thread_local localdynamic` 等 TLS model
- **bcc 实测**:`_Thread_local int counter;` 报 "expected declaration"
- 需要:parser 认 storage-class specifier → `GlobalVariable` 加
  thread-local 属性,printer 输出 `thread_local`(TLS model 后续按需)

### 7. `_Complex`

IR 侧 `{T,T}` 聚合已够用,缺的是前端与运算展开。

- **clang**:实数×复数 → 两个 `fmul`(组件运算);复数×复数 →
  `__muldc3`/`__mulsc3` 等 complex 库调用;类型打印 `double, double}` 结构
- **bcc 实测**:lexer 有 `_Complex` token(`token_kind.hh:50`),
  `parse_decl.cc:86` 仅作 lookahead 起点识别,无 AST 类型 →
  `double _Complex` 报 "expected ';' at end of declaration"
- 需要:AST ComplexType + Sema + codegen 组件运算展开与 libcalls;
  合规捷径:`__STDC_NO_COMPLEX__=1`

---

## P2 — ABI / 精度 / 语义偏差(能编译,但与标准或外部产物有偏差)

### 8. 函数与参数属性框架(原"codegen 小问题",实测后升级)

bcc 的 IR 属性系统**已落地第一层**(2026-12):`FunctionType` 携带
`ParamAttr`(`signext/zeroext/byval/sret`),定义/声明/调用点三处一致
(`include/bcc/ir/type.hh`;codegen 分类器 `src/codegen/targets/x86_64.cc`;互操作
测试 `tests/unittest/ir/abi_param_attr_test.cc`,规范出处
`docs/abi/README.md`)。仍缺:

- ~~`_Noreturn void die(void);` → `declare void @die() noreturn`~~
  **已完成(2026-12-23,属性阶段 2)**:`ir::Function` 携带 noreturn 标志
  (`GetOrCreateFunction` 从 `FunctionDecl::IsNoreturn()` 读取——
  C11 `_Noreturn` 与 `__attribute__((noreturn))` 同一来源,sema_decl.cc
  原本就有连线、codegen 此前丢弃),printer 在 define/declare 输出
  ` noreturn`;直接调用点后补 `unreachable`(builder 终结符后自动切块,
  死代码入新块);间接调用不判定。测试:
  `codegen_test.cc` NoReturn* 5 例。GNU 属性侧的
  used/unused 也已登记(`FunctionDecl`/`VarDecl` 标志位,无消费方时
  不再误告警)——见 `docs/design/attribute.md` 阶段 2
- C11 `inline`:bcc 对 inline 函数照常 emit 外部定义(语义违规:
  仅 `inline` 不带 `extern/` static 的定义不应 emit;clang 实测:
  `twice` 只出 `declare`,无定义)
- 装饰/优化类属性:`nounwind、noalias/restrict、align、
  noundef`(clang 发 `i8 noundef signext`;bcc 目前只发 `i8 signext`,
  不影响正确性)——需要函数级/调用级属性槽位(noreturn 已按单标志
  落地 `ir::Function`,其余扩展同位),设计见
  `docs/llvm_comparison/opt/infra/ir-extensions-roadmap.md` §3.3/§4.4

### 9. struct 按值传参/返回(SysV ABI 分类)——已完成

按 x86-64 psABI §3.2.3 实现(分类器 `src/codegen/targets/x86_64.cc`,字节级
INTEGER/SSE eightbyte 分类):

- ≤2 个 eightbyte 的聚合 → **coercion** 为标量片段
  (`struct{int,int}` → `i64`;`{long,float}` → `i64, float`;
  12 字节 → `i64, i32`)
- >16 字节(MEMORY 类)→ 参数 `ptr byval(%S) align N`、返回
  `ptr sret(%S) align N` 隐藏首参
- 小整型 → `signext`/`zeroext`(含返回值)
- 两片段聚合返回 → first-class coerce struct(`%struct.X.coerce`)
- 已知限制:3/5/6/7 字节尾块(packed 结构)与变参 `...` 里的聚合
  实参 → `err_codegen_cannot_compile` 诊断(不静默错降)
- 互操作验证:与 gcc/clang-18/clang-24 编译的 callee 链接执行,
  见 `tests/unittest/ir/abi_param_attr_test.cc`

---

## P3 — C23 前瞻(超出当前 C17/GNU17 方言)

### 10. 整数宽度放开

`__int128` 需 i128;C23 `_BitInt(N)` 需任意位宽。现锁死
{1,8,16,32,64}(`type.hh:14`、`ir_context.hh:32-40`)。
LLVM:`i128`、`i33` 等原生支持。AST 层同样没有。

### 11. `_Float16` / `__bf16` / `_Float32/64/128`(TS 18661-3,入 C23)

LLVM:`half`/`bfloat`/`ppc_fp128` 等 FP 类型 + 相应算术。依赖 §1 的
FP TypeKind 扩展框架。

---

## 其他 IR 机制缺口(支撑上面多项的公共设施)

### 8.1 intrinsics 机制

尚无统一的 `llvm.*` 内建函数声明机制。变参可复用 `llvm.va_start`、
`llvm.va_end` 和 `llvm.va_copy`（§4），动态栈分配可复用
`llvm.stacksave` 和 `llvm.stackrestore`（§5）。Clang 还使用
`llvm.memcpy/memmove/memset`(大聚合拷贝;bcc 目前用聚合 load/store 顶替,
IR 合法但与 clang 输出形态不同)、`llvm.lifetime.*`(仅为优化器提示)。
设计见 `docs/llvm_comparison/opt/infra/ir-extensions-roadmap.md` §3.6。

### 8.2 linkage 扩展(可选)

现 3 种(external/internal/private,`value.hh:235-239`)。缺 `weak`/
`extern_weak`/`common`/visibility。C17 本身不要求 weak;tentative
definition 已由两遍 emit 解决,`common` 非必需 → 低优先级。

### 8.3 fcmp 谓词集合(低优先级,优化器拉动)

现 6+1 谓词(`instruction.hh` kOEQ/kUNE/kOLT/kOLE/kOGT/kOGE)覆盖 C 源码
全部比较;LLVM 的 16 谓词全集(ueq/ord/uno/…)只在 FP 化简时需要,
见 roadmap §3.8。

---

## 建议实施顺序

1. **崩溃 C1–C3** 排查预处理器的 pragma 崩溃。
2. **P1** 建立 intrinsic 声明机制，供变参和动态栈分配复用。
3. **P1** 补齐 `_Thread_local` 和 TLS 全局变量属性。
4. **P1** 实现动态 alloca、作用域栈恢复和 VLA。
5. **P1** 实现变参内建和聚合变参 ABI。
6. **P1** 支持非零位域静态初始化和 `_Complex`。
7. **P1** 为非无锁原子对象补齐运行库支持。
8. **P2** 修正 C inline 链接语义，补齐其余函数和参数属性。

## 条件特性声明

VLA 和复数支持尚未完成，可通过 `__STDC_NO_VLA__` 和
`__STDC_NO_COMPLEX__` 声明限制。内建头已包含 `<stdatomic.h>`，支持范围见 §2。

## 测试环境备忘(2026-12-19)

- clang 24 本地构建:`/home/gc/llvm-project/build/bin/clang`
  (源码 `/home/gc/llvm-project`,llvmorg-24-init;构建用独立 CMake 3.31
  `~/opt/cmake-3.31.6-linux-x86_64/`;32 核机器 `-j16` 防 OOM)
- 重跑 clang 对照回归测试:
  `cd build/tests && PATH=/home/gc/llvm-project/build/bin:$PATH ctest`
  (跑前先 `cmake --build build`)。lexer 差异可加 `BCC_LEX_DIFF=1` 看详情
- 现状:993 项中 25 失败(97% pass);失败全部在 lexer/pp 层
  (digraph、raw-string、utf-16 等),**与 IR 无关**,多为 bcc 前端真实
  差异或 23.1.8→24 版本偏差,另行跟踪
- 单测基线:bcc_basic 19 + lex 89 + pp 358 + as 17 + frontend 153 +
  ir 7(use-list,Step 0.1 新增)= 643 全绿

## 测试环境备忘(2026-12-23 远端基线)

- **环境**:阿里云 ECS `ecs-user@47.114.108.14`(Ubuntu 26.04,2 核 1GB,
  gcc 15.2,cmake 4.2.3/clang 21.1.8 均 apt 安装)。源码由本地 macOS 以
  `rsync -az --exclude=.git --exclude=build` 推送至 `~/bcc`,构建产物
  `~/bcc/build`;本地是唯一编辑源(双向校验无差异)。
- **两个缺失 include 修复**(gcc 15 收紧传递包含后裸露,老工具链被
  `<memory>` 等间接包含掩盖):`include/bcc/support/apvalue.hh` 补
  `<cstdint>/<string>/<variant>/<vector>`;`tests/unittest/pp/
  preprocessor_test.cc` 补 `<algorithm>`。
- **本地 macOS(13.1 SDK/clang 14)仍无法构建**(未修,三处环境级):
  `file_manager.hh` 的 `ino_t` 缺 `<sys/types.h>`;`std::bit_cast`
  (ir_context.cc/ir_printer.cc);`fs_util.hh` 的 `constexpr std::string`。
- **ctest 须从 `build/tests` 跑**(`ctest --test-dir build/tests`):
  `enable_testing()` 位于 `tests/` 子目录,`build/` 根下无
  CTestTestfile,从根跑会报 "No tests were found"。
- **ABI 差分测试的工具必须传绝对路径**
  (`BCC_TEST_LLVM_CLANG=/usr/bin/clang BCC_TEST_C_COMPILER=/usr/bin/gcc`):
  `FindTool` 对 env 值按相对路径 `access()` 判定,裸名 `clang` 会静默
  判为不可用、7 个差分用例全 SKIPPED。
- **远端基线结果**:单测 662 全绿(basic 19/lex 89/pp 358/as 17/
  ir 26/frontend 153)+ ABI 差分 9/9;pp 回归 268 跑(除 C1)253 过
  15 败(macro_paste_*/macro_rescan/ucn-*/stdint 等,待区分 clang 21
  与作者 clang 24 的版本偏差);lexer 回归被 C2/C3 阻断;`bcc-cc1
  -emit-ir` 正常(ABI §1 布局 `{i8, [7 x i8], i64}` 实证)。
- **sqlite3.c 基线**(需 `-I/usr/include -I/usr/include/x86_64-linux-gnu`):
  推进至 23099 行;错误普查:地址常量折叠(`&arr[常量]`/`&成员`)102、
  `va_*` 未声明 125、表达式解析 76、`__atomic_*`/`__ATOMIC_*` 68;
  另 `__WORDSIZE` 判成 32 导致 glibc 找 `gnu/stubs-32.h`(预定义宏缺口)。

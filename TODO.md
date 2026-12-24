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

## 已 cover 的部分(无需动作)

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

---

## 崩溃 — 预处理器段错误(2026-12-23 远端基线发现,阻塞回归套件)

> **复现环境**:阿里云 ECS `ecs-user@47.114.108.14`(Ubuntu 26.04 x86-64,
> gcc 15.2,`cmake -S . -B build -DCMAKE_BUILD_TYPE=Release &&
> cmake --build build -j2`,clang 21.1.8)。三例均在 bcc 进程内 SIGSEGV
> (退出码 139),与差分对照的 clang 无关——`pp_dump` 单独跑同一输入即可
> 复现,不经过 runner、不调用 clang。
> **如何测出**:跑 pp/lexer 回归套件时进程中途段错误且无 gtest 最终摘要;
> 用 `--gtest_filter` 单跑定位到具体用例号;再用 `pp_dump` 直接跑该输入
> 确认崩溃在 bcc 自身;最后对两套件目录全部 `.c` 逐个 `pp_dump` 普查,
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
  ./build/bin/pp_dump -P -I tests/regression/preprocessor/clang_c \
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
  ./build/bin/pp_dump -P tests/regression/lexer/clang_c/pragma-mark.c  # exit 139
  ```
- **输入特征**:`#pragma mark Mike's world` 与 `_Pragma("mark foo ' bar")`
  ——pragma 文本含未配对的单引号。

### C3. `#pragma message` → 段错误

- **输入**:`tests/regression/lexer/clang_c/pragma-message.c`
- **套件现象**:排除 55 号后 lexer 套件改在 56 号(本例)段错误;
  `pragma-message2.c` 不崩(普查已覆盖)。
- **最小复现**:
  ```sh
  ./build/bin/pp_dump -P tests/regression/lexer/clang_c/pragma-message.c  # exit 139
  ```

---

## P0 — 静默语义错误(最优先:比硬错误危险,产出错误代码而不报错)

### 1. volatile(load/store 无 volatile 标志)

`volatile int` 读写按普通访存降级(`ir.md` §1.4 已标 future work)。
MMIO / sig_atomic_t 场景语义错误。

- **clang**:`load volatile i32, ptr @hw_reg` / `store volatile`
- **bcc 实测**:普通 `load`/`store`,无任何标志
- 改动小:`LoadInst`/`StoreInst` 各加一个 bool,printer 输出 `volatile` 关键字
- codegen:Sema 的 `Qualifiers::kVolatile` 透传到 CreateLoad/CreateStore

### 2. `_Atomic`(无 atomic 指令族)

`Qualifiers::kAtomic` 位已存在,IR 无对应物;多线程语义静默降错。
`stdatomic.h` 也不在内建头列表(`lib/Headers/` 只有 9 个 freestanding 头)。

- **clang**:`load atomic i32, ..., align 4, seq_cst` / `store atomic` /
  `atomicrmw add ptr, seq_cst` / `fence seq_cst`;CAS 走 `cmpxchg`
- **bcc 实测**:`_Atomic int` 按普通 `load`/`store` 降级(头文件缺失,
  手写 `_Atomic int *p` 参数形式可 parse、静默降级)
- 需要:load/store 的 atomic + memory-order 标志;`atomicrmw`(11 种 op)、
  `cmpxchg`、`fence` 三条指令;内建 `stdatomic.h`
- 合规捷径:预定义 `__STDC_NO_ATOMICS__=1` 把它变诚实拒绝

---

## P1 — 表达力硬缺口(能 parse / 该支持但直接报错)

### 3. ConstantExpr(最实际的硬伤)

带偏移/强转的静态初始化器目前 Sema 先挡
("initializer element is not a compile-time constant"),
codegen 层同样降不下来(`src/codegen/constant_emitter.cc:338`):

- `int *p = &arr[3];`、`int *p = &s.f;` —— `constant_emitter.cc` 地址 relocation
- `int *p = (int*)0x1000;` —— `constant_emitter.cc:338`("no inttoptr constant exprs")

- **clang**:`@p = global ptr getelementptr (i8, ptr @arr, i64 12)`、
  `@r = global ptr getelementptr (i8, ptr @s, i64 8)`、
  `@v = global ptr inttoptr (i64 4096 to ptr)`
- 需要:constant GEP / inttoptr / ptrtoint(可顺带 bitcast)常量节点;
  Sema 常量求值(`sema_init.cc` 已识别"地址±整数常量"形态)与 codegen 两层打通
- **2026-12-23 实测补充(属性阶段 1 布局测试触发)**:Sema 侧缺口比
  codegen 层更靠前也更宽——常量求值器只折叠**直接对象地址**
  (`&x`、数组退化 `a`),一切带成员访问或元素下标的 LValue 路径
  全部判非常量:
  - `&(((T*)0)->m)` —— offsetof 定义式;`_Static_assert(offsetof(...))`
    报 `err_static_assert_expression_is_not_constant`(**ICE 维度**,
    不止初始化器)。sqlite3.c 远端基线普查中 102 个
    "initializer element is not a compile-time constant" 的最大来源
    (`&sqlite3UpperToLower[256-OP_Ne]` 同族)
  - `&g.m`(具名对象的成员路径)、`&arr[2]`(常量下标)——同样
    `err_init_element_not_constant`
  - **特征测试已钉死**:`tests/unittest/frontend/sema_test.cc` 的
    `OffsetofStyleAddressConstantsNotYetFoldable`(含可折叠对照例;
    断言即当前失败诊断,LValue 路径落地后翻转断言即为验收)
  - 需要:APValue LValue(base 符号 + 字节偏移)求值路径——
    `&(((T*)0)->m)` 即"LValue(空基址, 偏移=成员 offset)转整数"的
    特例,与 `&arr[3]`/`&s.f` 同一机制;`docs/design/attribute.md`
    §4.5 的布局断言测试当前被迫用 sizeof 推断绕开此缺口
- 连带问题:union 固定降成 `{[size x i8]}`,含指针成员的常量初始化
  (`union u = { .p = &x };`)序列化不了 relocation(`constant_emitter.cc`
  头部注释已列)。修法:union 存储类型按初始化器选成员类型(参考 Clang
  `CGRecordLayoutBuilder`),或靠 ConstantExpr

### 4. 变参函数定义(va_arg)

类型系统能表达 `(...)`,可以*调用* variadic 函数,但没有 `va_arg`
指令/内建 → 无法*定义*读 `...` 的函数。`lib/Headers/stdarg.h` 是存根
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
占位(`codegen_types.cc:52-57`),`codegen_function.cc:101` 直接报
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
(`include/bcc/ir/type.hh`;codegen 分类器 `src/codegen/abi.cc`;互操作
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

按 x86-64 psABI §3.2.3 实现(分类器 `src/codegen/abi.cc`,字节级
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
  `tests/unittest/ir/abi_param_attr_test.cc` 9 个测试

### 10. `long double` → `double`

丢 x87 80-bit;IR 只有 float/double 两种 FP(`type.hh` TypeKind)。

- **clang**:`x86_fp80`(align 16)
- **bcc 实测**:`@pi = internal global double 0x400921FB54442D18, align 16`
  (align 保留了 16 的痕迹,类型已是 double;`printf("%Lf")` 互操作错位)
- 完整支持需扩展 FP TypeKind(x86_fp80;如需 fp128 同理)

---

## P3 — C23 前瞻(超出当前 C17/GNU17 方言)

### 11. 整数宽度放开

`__int128` 需 i128;C23 `_BitInt(N)` 需任意位宽。现锁死
{1,8,16,32,64}(`type.hh:14`、`ir_context.hh:32-40`)。
LLVM:`i128`、`i33` 等原生支持。AST 层同样没有。

### 12. `_Float16` / `__bf16` / `_Float32/64/128`(TS 18661-3,入 C23)

LLVM:`half`/`bfloat`/`ppc_fp128` 等 FP 类型 + 相应算术。依赖 §10 的
FP TypeKind 扩展框架。

---

## 其他 IR 机制缺口(支撑上面多项的公共设施)

### 8.1 intrinsics 机制

无 `llvm.*` 内建函数声明体系。C11 合规直接需要:`llvm.va_start/va_arg/
va_end`(§4)、`llvm.stacksave/stackrestore`(§5)。clang 还用
`llvm.memcpy/memmove/memset`(大聚合拷贝;bcc 目前用聚合 load/store 顶替,
IR 合法但与 clang 输出形态不同)、`llvm.lifetime.*(仅为优化器提示)。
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

1. **P0**:`volatile` 标志(改动最小、消除静默错误)
2. **P0**:atomic(load/store 标志 + atomicrmw/cmpxchg/fence + stdatomic.h)
3. **崩溃 C1–C3**:三处 pragma 段错误(先 ASan 定根因;阻塞 lexer 回归
   套件与 pp 回归第 184 号起的用例)
4. **P1**:`ConstantExpr`(修掉唯一"能 parse 但降不下来"的初始化器硬报错)
4. **P1**:`va_arg`(intrinsics 机制 + kVAArg 指令,变参函数定义)
5. **P1**:`_Thread_local`(parser + IR 两头补)
6. **P1**:VLA(动态 alloca + stacksave/restore;或先声明 `__STDC_NO_VLA__`)
7. **P2**:函数/参数属性框架(noreturn/noundef/zeroext;顺带修 C11 inline
   语义),然后 sret/byval 聚合 ABI
8. **P2**:x86_fp80(同框架下顺带 _FloatN 为 C23 做准备)
9. **P1**:`_Complex`(前端工作量大,可最后;或先 `__STDC_NO_COMPLEX__`)

## 标准合规捷径(C11 允许的"诚实拒绝")

在修完前可预定义:`__STDC_NO_ATOMICS__=1`、`__STDC_NO_VLA__=1`、
`__STDC_NO_COMPLEX__=1`(以及 C23 的 `__STDC_NO_VLA__` 语义同)。
当前内置头(`lib/Headers/`)已覆盖全部 9 个 C11 freestanding 头,
缺 hosted 的 `stdatomic.h`。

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
  与作者 clang 24 的版本偏差);lexer 回归被 C2/C3 阻断;`cc_dump
  -emit-ir` 正常(ABI §1 布局 `{i8, [7 x i8], i64}` 实证)。
- **sqlite3.c 基线**(需 `-I/usr/include -I/usr/include/x86_64-linux-gnu`):
  推进至 23099 行;错误普查:地址常量折叠(`&arr[常量]`/`&成员`)102、
  `va_*` 未声明 125、表达式解析 76、`__atomic_*`/`__ATOMIC_*` 68;
  另 `__WORDSIZE` 判成 32 导致 glibc 找 `gnu/stubs-32.h`(预定义宏缺口)。

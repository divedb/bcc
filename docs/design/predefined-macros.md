# C17 §6.10.8 预定义宏：标准要求、bcc 实现与测试覆盖

本文整理 ISO/IEC 9899 §6.10.8（Predefined macro names）的要求，原文取自
N2347（C17..C2x 工作草案，2019-03-13）。草案含 `__STDC_IEC_60559_BFP__`
等 C2x 新名，纯 C17 对应位置只有 `__STDC_IEC_559__` 系列，本文一并列出。
bcc 的方言为 C17/GNU17、宿主实现。以下逐条整理标准文本，映射到 bcc 的
实现位置与测试，并给出覆盖审计。

## 1. §6.10.8 通用约束（p1–p3）

### p1：值的恒定性

> 除 `__FILE__` 和 `__LINE__` 外，以下各子条款列出的预定义宏的值在整个
> 翻译单元内保持不变。

bcc 中 `__STDC*` 常量宏在
[ExpandBuiltinMacro](../../src/pp/pp_macro_expansion.cc) 返回固定拼写；
`__DATE__`/`__TIME__` 由 `EnsureDateTimeTokens` 在首次展开时生成并缓存到
`date_loc_`/`time_loc_`，后续展开复用同一拼写位置。`__FILE__`/`__LINE__`
按“假定”文件名与行号取值（脚注 183：可被 `#line` 修改）。

### p2：`#define`/`#undef` 禁令与命名空间

> 这些宏名以及标识符 `defined` 都不得成为 `#define` 或 `#undef` 的对象；
> 实现定义的其它预定义宏名必须以下划线开头，后跟大写字母或另一个下划线。

语义解读：这是对程序的要求，不是约束条款，违反即未定义行为；实现可以
诊断，也可以像 gcc/clang 一样静默接受。bcc 与参考编译器行为一致：

| 程序写法 | gcc/clang | bcc | 备注 |
| --- | --- | --- | --- |
| `#undef __STDC__` | 接受，此后不再展开 | 相同 | UB；行为固化在 `UndefOfPredefinedMacroMatchesHostCompilers` |
| `#define __LINE__ 42` | 接受，按新定义展开 | 相同 | UB；行为固化在 `RedefineOfPredefinedMacroMatchesHostCompilers` |
| `#define defined 1` | `#if` 中 `defined` 仍是运算符 | 相同 | 固化在 `DefinedStaysOperatorAfterDefine` |

命名空间审计：bcc 额外定义的预定义宏（`__COUNTER__`、`__TIMESTAMP__`、
`__BASE_FILE__`、`__FILE_NAME__`、`__INCLUDE_LEVEL__`、
`__FLT_EVAL_METHOD__`、`__BITINT_MAXWIDTH__`、`__CHAR16_TYPE__`、
`__CHAR32_TYPE__`、`__WCHAR_MAX__`）均以双下划线开头，满足命名规则。
`_Pragma` 是 §6.10.4 的运算符，不是宏。

### p3：`__cplusplus` 禁令

> 实现不得预定义 `__cplusplus`，也不得在任何标准头中定义它。

bcc 是 C 编译器，未定义（`CplusplusIsNotPredefined`）。

## 2. §6.10.8.1 强制宏

| 宏 | 标准要求 | bcc 值 | 测试 |
| --- | --- | --- | --- |
| `__DATE__` | 翻译日期，`"Mmm dd yyyy"`；日小于 10 时首字符为空格；不可用时为实现定义的有效日期 | 翻译时本地日期 | `DateAndTimeAreWellFormedStringLiterals`、`DateBuiltinIsStableAcrossTranslationUnit` |
| `__FILE__` | 当前源文件的假定名（字符串字面量），可被 `#line` 改变 | 主文件名或 `#line` 替换名 | `FileBuiltinIsCurrentFilename`、`LineDirectiveOverridesFilename` |
| `__LINE__` | 当前的假定行号（整数常量），可被 `#line` 改变 | 物理行号或 `#line` 替换行号；宏体内报告调用点 | `LineBuiltinReportsPhysicalLine`、`LineDirectiveOverridesLineNumber`、`LineBuiltinUsesInvocationSiteInsideMacro` |
| `__STDC__` | 整数常量 1 | `1` | `StdcBuiltinIsOne` |
| `__STDC_HOSTED__` | 宿主实现为 1，独立实现为 0 | `1`（bcc 为宿主实现） | `StdcHostedBuiltinIsOne` |
| `__STDC_VERSION__` | `yyyymmL` 形式整数常量；`long int` 类型（脚注 184），随标准修订递增 | `201710L` | `StdcVersionIsC17` |
| `__TIME__` | 翻译时刻，`"hh:mm:ss"`（asctime 形式） | 翻译时刻 | `DateAndTimeAreWellFormedStringLiterals` |

## 3. §6.10.8.2 环境宏（条件定义）

| 宏 | 标准要求 | bcc 决策 | 测试 |
| --- | --- | --- | --- |
| `__STDC_ISO_10646__` | 定义则 `wchar_t` 中 Unicode 必需集每个字符的值等于其短标识符；值为 ISO/IEC 10646 修正案的 `yyyymmL`；其它编码时不得定义 | `201706L`，与宿主 glibc 声明的 `wchar_t` 一致性日期一致 | `StdcIso10646BuiltinMatchesHostLibc` |
| `__STDC_MB_MIGHT_NEQ_WC__` | 值为 1 表示 `wchar_t` 编码中基本字符集成员的码值可能不等于其作为单字符整型字符常量的值 | 不定义：目标上 `wchar_t` 为 `int`、基本字符集按 ASCII 取值，两者相等 | `StdcMbMightNeqWcIsNotDefined` |
| `__STDC_UTF_16__` | 值为 1 表示 `char16_t` 为 UTF-16 编码；其它编码时不得定义 | `1` | `StdcUtfMacrosAreOne` |
| `__STDC_UTF_32__` | 值为 1 表示 `char32_t` 为 UTF-32 编码；其它编码时不得定义 | `1` | `StdcUtfMacrosAreOne` |

## 4. §6.10.8.3 条件特性宏

特性宏的语义方向与直觉相反：`__STDC_NO_X__` 只在实现**不支持** X 时
定义。写反（“支持才定义”）是该条款最易犯的错误。

| 宏 | 语义 | bcc 决策 | 测试 |
| --- | --- | --- | --- |
| `__STDC_ANALYZABLE__` | Annex L（可分析性）一致性 | 不定义 | `AnnexConformanceMacrosAreNotDefined` |
| `__STDC_IEC_559__` | Annex F（IEC 60559 浮点）一致性；C2x 草案标记为过时特性 | 不定义 | 同上 |
| `__STDC_IEC_559_COMPLEX__` | Annex G（兼容复数）一致性 | 不定义 | 同上 |
| `__STDC_IEC_60559_BFP__` | Annex F 一致性（C2x 新名） | 不定义 | 同上 |
| `__STDC_IEC_60559_COMPLEX__` | Annex G 一致性（C2x 新名） | 不定义 | 同上 |
| `__STDC_LIB_EXT1__` | Annex K（边界检查接口）支持 | 不定义 | 同上 |
| `__STDC_NO_ATOMICS__` | 不支持原子类型（含 `_Atomic` 限定符）与 `<stdatomic.h>` 时定义 | 不定义：`_Atomic` 与内建 [stdatomic.h](../../lib/Headers/stdatomic.h) 已支持 | `AtomicsSupportedSoNoAtomicsStaysUndefined` |
| `__STDC_NO_COMPLEX__` | 不支持复数类型或 `<complex.h>` 时定义 | `1` | `UnsupportedFeaturesDefineNoMacros` |
| `__STDC_NO_THREADS__` | 不支持 `<threads.h>` 时定义 | `1` | `UnsupportedFeaturesDefineNoMacros` |
| `__STDC_NO_VLA__` | 不支持变长数组或可变修改类型时定义 | `1`（sema 以 `err_vla_unsupported` 拒绝） | `UnsupportedFeaturesDefineNoMacros`、`NoVlaMacroSteersConditionalCompilation` |

**6.10.8.3p2 互斥约束**：定义了 `__STDC_NO_COMPLEX__` 的实现不得定义
`__STDC_IEC_60559_COMPLEX__` 或 `__STDC_IEC_559_COMPLEX__`。bcc 两者均
未定义，满足约束（由 `AnnexConformanceMacrosAreNotDefined` 固化）。

## 5. 实现机制速览

常量宏与动态宏走两条不同路径
（[pp_macro_expansion.cc](../../src/pp/pp_macro_expansion.cc)）：

- **动态宏**（`__LINE__`、`__FILE__`、`__DATE__`、`__TIME__`、
  `__COUNTER__`、`__TIMESTAMP__`、`__BASE_FILE__`、`__FILE_NAME__`、
  `__INCLUDE_LEVEL__`）由 `RegisterBuiltin` 注册为程序化内建宏，展开时经
  `ExpandBuiltinMacro` 按标识符指针 O(1) 分派、现场计算拼写；`-dM` 中
  只打印宏名。
- **常量宏**（`__STDC*` 家族与 `__FLT_EVAL_METHOD__` 等目标常量）由
  `PredefineObjectMacro` 在构造时把宏体经真实 Lexer 词法进合成文件
  `<predefined>`，形成带替换列表的普通宏——展开、`defined()`、`-dM`
  打印值、`#undef`/重定义全部走普通宏机制，不进入 ExpandBuiltinMacro。
- 决策依据集中在三处：版本号（C17 = `201710L`）、环境宏取值（对齐宿主
  glibc）、特性宏反向语义（不支持才定义）。

## 6. 验收

- `ctest --test-dir build/tests -R PredefinedMacroTest`：§6.10.8 一致性
  套件（tests/unittest/pp/predefined_macro_test.cc）全部通过；
  `__DATE__`/`__FILE__`/`__LINE__` 等动态宏的格式与 `#line` 行为由
  `DirectiveTest` 覆盖。
- [examples/c17_features.c](../../examples/c17_features.c) 的 §6.10.8 守卫
  （版本关卡、`__STDC_NO_*` 条件包含）在 `bcc-cpp`/`bcc-cc1` 下通过；
  宿主 `cc -std=c17` 下编译并运行通过，作为语义基准。

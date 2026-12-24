# `__attribute__` 支持设计

> **状态**：阶段 0 已实施(2026-12-23)——词法关键字、`ParseGNUAttributes`
> 六类语法位置挂点、共享注册表(`basic/gnu_attrs.hh`)与两个 warning
> 诊断全部落地;验收:前端单测 166/166(含 13 个属性用例)、全部单测
> 套件绿、pp/lexer 回归与基线一致、sqlite3.c 属性相关错误清零
> (`__has_attribute(fallthrough)` 守卫的 43 处使用全部通过解析,
> 仅剩 2 个与属性无关的整型字面量 warning)。
> **阶段 1 已实施(2026-12-23)**——packed/aligned 布局语义:tag 前后/
> 尾随大括号三种位置与字段位置的属性消费、`GetRecordLayout` 的
> FieldPacked/align_override 分支、IR packed 结构体(`<{}>`,字节精确)、
> ABI 分类器"未对齐字段 → MEMORY"(`docs/abi/README.md` §5)、成员
> 访问 align 诚实化、packed×位域拒绝;验收:12 个布局单测(sizeof
> 推断)+ 3 个 ABI 用例(含与 gcc 互操作的 packed 5 字节结构差分
> ——栈传参/sret 返回均正确)、全部套件 699 绿、sqlite 411 错误与
> 基线一致(无回退)。
> **阶段 2 已实施(2026-12-23)**——noreturn/used/unused 声明语义:
> 声明位置(前缀/中置/后置/逗号列表/函数定义)消费 `GnuDeclAttrs`
> 并挂到 `FunctionDecl`/`VarDecl`;`noreturn` 与 C11 `_Noreturn`
> 同源(sema 原有连线,codegen 补齐)→ `ir::Function` 标志 →
> printer ` noreturn`(define/declare)+ 直接调用点后 `unreachable`
> (builder 终结符后自动切块);`used`/`unused` 登记于声明标志位
> (bcc 无裁剪/无 -Wunused 消费方,登记即完备,且不再误告警);
> 验收:codegen_test 5 个 NoReturn* IR 用例 + parser 5 个语义用例,
> 全部套件 709 绿,pp/lexer 回归与 sqlite(411)均无回退。
> **依据**：clang 机制调研见
> [`docs/frontend/clang-attribute-pipeline.md`](../frontend/clang-attribute-pipeline.md)
> （本文所有"clang 如何做"的结论均有该文源码出处）；ABI 侧约束见
> [`docs/abi/README.md`](../abi/README.md) §5；属性槽位缺口见 `TODO.md` §8。
> **前置依赖**：`TODO.md` 崩溃 C1–C3（pragma 家族段错误）应先行修复——
> 本设计的语句位置挂点与 pragma 处理相邻，回归套件需要全量护栏。
>
> **一句话方案**：完全照搬 clang 的分层——词法加关键字、语法层无条件
> 配平解析、语义层查手写属性表、未知/未实现属性一律 warn+丢弃
> （parse-and-ignore）。先解锁 sqlite，语义化按属性的风险等级分阶段。

---

## 1. 需求：我们要支持哪些 attribute

### 1.1 实测：sqlite 消费的属性（`input/sqlite/` 全量普查）

`__attribute__` 共 8 处、5 种属性，守卫条件决定了 bcc 今天真正会遇到什么：

| 属性 | 出现 | 守卫（展开条件） | bcc 是否实际遇到 | 语义等级 |
|---|---|---|---|---|
| `fallthrough` | sqlite3.c:264 / shell.c:188,5183 | `defined(__has_attribute)` && `__has_attribute(fallthrough)` | **是**（bcc 的 pp 两层都为真）→ `case ...: __attribute__((fallthrough));` | 纯分析，**parse-only 即够** |
| `noinline` | 14345（`SQLITE_NOINLINE`） | `defined(__GNUC__)` | 否（bcc 未定义 `__GNUC__`） | bcc 无内联器，忽略无害 |
| `always_inline` | 14346（`SQLITE_INLINE`） | `defined(__GNUC__)` | 否 | 同上 |
| `no_sanitize_thread` | 66058（`SQLITE_NO_TSAN`） | `defined(__clang__)` | 否 | bcc 无 sanitizer，忽略 |
| `aligned(8)` | 91938 | `SQLITE_DEBUG && __GNUC__` | 否 | **若出现则影响布局/ABI**（唯一有正确性风险的属性） |

结论：**当前唯一必经路径是语句位置的 `fallthrough`**。glibc 头文件里的
属性也全部被 `sys/cdefs.h` 的 `__GNUC__` 守卫挡住（实测带
`-I/usr/include` 的 sqlite 基线没有属性语法错误）。
但这不等于只需支持一个名字——守卫外的用户代码（含 `docs/abi/README.md`
§5 的 packed 示例）与将来定义 `__GNUC__` 的决策都会打开闸门。

### 1.2 属性清单（按风险分级，即语义化优先级）

| 级别 | 属性 | 忽略的后果 | 语义化阶段 |
|---|---|---|---|
| **P0（必须能解析）** | 全部名字（parse-and-ignore） | sqlite 编译不过 | 阶段 0 |
| **P1（忽略=静默错编）** | `packed` | 与 gcc 编译的 TU 布局不一致（`docs/abi` §5） | 阶段 1 |
| **P1（忽略=静默错编）** | `aligned(N)` | 对齐不足，互操作/原子访问风险 | 阶段 1 |
| **P2（忽略=丢优化/丢诊断）** | `noreturn` | 丢 `unreachable` 与分析精度（`TODO.md` §8） | 阶段 2 |
| **P2** | `used` / `unused` | `used` 影响 emit（符号保留）；`unused` 无 -Wunused 消费方 | 阶段 2 |
| **P3（纯分析型，可长期忽略）** | `noinline`、`always_inline`、`format`、`nonnull`、`malloc`、`deprecated`、`no_sanitize_*`、`visibility`、`constructor`/`destructor` | 无正确性影响 | 不排期（表内登记为 kIgnored） |

登记表即 bcc 版 mini-`Attr.td`（语义层 §4.3）：每个已知名字一条
`{kind, phase}` 记录；未登记名字走 unknown 分支（同样 warn+丢弃）。

## 2. 需求：支持哪些写法（语法形态）

### 2.1 拼写（Spellings）

| 写法 | 支持 | 说明 |
|---|---|---|
| `__attribute__((...))` | ✅ 阶段 0 | 双下划线规范形 |
| `__attribute((...))` | ✅ 阶段 0 | 单尾巴短拼（GCC 亦注册） |
| `__name__` 属性名双下划线 | ✅ 阶段 0 | `__packed__` ≡ `packed`（名字归一化，两处：parse 查表前、pp `__has_attribute`） |
| `[[name]]` / `[[gnu::name]]` / `[[clang::name]]`（C23/C++） | ❌ 后续 | C17 方言外；语法层预留同一 `ParsedGnuAttr` 容器，阶段 3 再接 |
| `__declspec(...)` | ❌ 不支持 | MS 扩展，报语法错误（与 clang 非 MS 模式一致） |
| `#pragma pack` | ❌ 独立特性 | 不属于属性体系；将来单独立项（clang 里它走 `MaxFieldAlignment`，见调研 §4） |

### 2.2 属性列表形态

全部按 clang 语法层行为（调研 §2、§7）：

- 零参：`__attribute__((packed))`
- 带参：`__attribute__((aligned(8)))`——**阶段 0 参数区只配平不解释**
  （标识符/表达式/字符串/类型四种参数形态统一跳过）；阶段 1 仅为
  `aligned` 加常量表达式解析
- 空列表：`__attribute__(())` 合法，无操作
- 多属性逗号分隔：`__attribute__((a, b(1), c))`
- **前导/连续逗号**：`__attribute__((,,,a))` 合法（clang 同款容错）
- 连写：`__attribute__((a)) __attribute__((b))` 合法（`while` 循环）

### 2.3 语法位置（阶段 0 挂点即此四处，后续扩展）

| 位置 | 例子 | 挂点（`include/bcc/parse/parser.hh`） | 阶段 |
|---|---|---|---|
| 语句前导（空语句属性） | `case 1: __attribute__((fallthrough));` | `ParseStatement()`（parser.hh:192） | 0 |
| 声明说明符后、declarator 前 | `int __attribute__((unused)) f(void);` | `ParseDeclarationSpecifiers` 后（:125） | 0 |
| declarator 后（函数最常见位） | `int f(void) __attribute__((noreturn));` | `ParseDeclGroup` 内 declarator 与初始化器之间（:130） | 0 |
| 记录定义处（tag 后 `{` 前） | `struct S __attribute__((packed)) { ... };` | `ParseStructUnionSpecifier`（:148） | 0（解析）/1（语义） |
| 字段 declarator 后 | `int x __attribute__((aligned(8)));` | `ParseStructDeclarationList`（:150） | 0/1 |
| 标签后 | `err: __attribute__((unused));` | `ParseStatement` 的标签分支复用 | 1 |
| 参数、枚举项、抽象声明符 | `void f(int __attribute__((unused)))` | — | 2+（按需） |

**错误恢复**（照抄 clang）：任一括号不匹配 → `SkipUntil` 到匹配 `)` 或
`;`（StopAtSemi），不拖垮整条声明；解析成功的属性即使全部被忽略，
声明本身照常构建。

## 3. 总体架构

```text
Lexer(kGnuAttribute 关键字) ──▶ Parser::ParseGNUAttributes
                                   │ 配平收集 → std::vector<ParsedGnuAttr>
                                   │（语法层不查任何属性表——clang 同款）
                                   ▼
                          Sema::ProcessAttributes
                                   │ 查 GnuAttrRegistry（mini-Attr.td）
                                   │ unknown/未实现 → warn + 丢弃
                                   ▼
                    Decl/Stmt 上的标志位（阶段 1+）
                                   │ packed/aligned → GetRecordLayout
                                   │               → abi.cc 分类（§5 MEMORY）
                                   │ noreturn → IR 函数属性（TODO §8）
                                   ▼
                    pp: __has_attribute 名单（保持现状，契约见 §4.6）
```

## 4. 组件设计

### 4.1 词法层

- `token_kind.hh` 关键字密集区末尾加两种：
  `kGnuAttribute`（拼写 `__attribute__`）与 `kGnuAttributeAlt`
  （拼写 `__attribute`，`__attribute__` 的 GCC 短形）。`kLastKeyword`
  随之推进；`IdentifierTable` 的密集区播种自动覆盖，`TokenKindName`
  表补两条。
- 关键字不吃宏展开（与 clang 一致），`#define` 里携带 `__attribute__`
  的宏（sqlite `deliberate_fall_through` 正是此形态）展开后仍是关键字
  token。
- 判定辅助：`IsGnuAttributeStart(kind)` 同时接受两种。

### 4.2 语法层：`ParsedGnuAttr` 与 `ParseGNUAttributes`

```cpp
/// src/parse 或 include/bcc/parse —— clang ParsedAttr 的最小子集
struct ParsedGnuAttr {
  const IdentifierInfo* name;   ///< 原样保留；查表前归一化 __x__ → x
  SourceLocation loc;
  SourceRange range;            ///< 含参数区（供诊断定位）
  // 阶段 0 不表达参数；阶段 1 为 aligned 增加
  // std::optional<Expr*> align_arg;
};

/// 解析 0 个或多个 __attribute__((...))；返回收集到的属性
///（语法错误时尽力恢复并返回已收集部分——声明继续构建）
std::vector<ParsedGnuAttr> ParseGNUAttributes();

/// 挂点统一形态：看到关键字就吃，否则空手返回
void MaybeParseGNUAttributes(std::vector<ParsedGnuAttr>& out);
```

实现要点（逐条对应 clang `ParseGNUAttributes`，调研 §2）：

1. `while (IsGnuAttributeStart(tok))` 外层循环（连写合法）；
2. 两个 `(` 逐个 `ExpectAndConsume`，失败即 `SkipUntil(r_paren, StopAtSemi)`
   返回；
3. 内层 `do { while (TryConsume(comma)); ParseSingleGnuAttribute(); }
   while (tok == comma)`；
4. `ParseSingleGnuAttribute`：名字 token（标识符或 `const` 这类关键字拼写）
   → 无 `(` 记零参；有 `(` 则**平衡配平跳过**参数区（嵌套括号/字符串内
   括号由 lexer 的 token 流天然保证），阶段 1 在此为 `aligned` 插入
   常量表达式解析分支；
5. 两个 `)` 收口；`Attrs.Range` 记整体区间。

**语句位置**：`ParseStatement()` 开头 `MaybeParseGNUAttributes`；收集到
属性后继续解析语句。`__attribute__((fallthrough));` 即"带属性的空语句"
——阶段 0 属性被丢弃后空语句照常返回，`case` 直落语义不变。

### 4.3 语义层：`GnuAttrRegistry`（bcc 版 mini-Attr.td）

```cpp
/// src/sema/sema_attr.cc —— clang Attr.td + AttrParsedAttrKinds.inc 的手写对应物
enum class GnuAttrKind {
  kUnknown,      ///< 未登记：warn_unknown_attribute_ignored
  kIgnored,      ///< 已登记、明确"解析即忽略"（clang IgnoredAttr 通道）
  kFallthrough,  ///< 已登记；bcc 暂无 -Wimplicit-fallthrough → 行为同 kIgnored
  kPacked,       ///< 阶段 1：RecordDecl/FieldDecl 置位
  kAligned,      ///< 阶段 1：对齐覆盖
  kNoReturn,     ///< 阶段 2：IR 函数属性
  kUsed, kUnused,///< 阶段 2
};

struct GnuAttrRule {
  std::string_view name;   ///< 已归一化（无 __ 前后缀）
  GnuAttrKind kind;
  Phase phase;             ///< 语义化里程碑；当前阶段之前 → warn_attribute_ignored
};
```

登记名单以 §1.2 的 P3 行为基础（约 25 个名字：`noinline`、
`always_inline`、`format`、`nonnull`、`malloc`、`deprecated`、
`visibility`、`constructor`、`destructor`、`no_sanitize_*`、`mode`…），
加 P1/P2 的 `packed`/`aligned`/`noreturn`/`used`/`unused`/`fallthrough`。
新名字的增量成本 = 表里加一行。

### 4.4 诊断

| 诊断 | 触发 | 级别 | 对应 clang |
|---|---|---|---|
| `warn_unknown_attribute_ignored` | 未登记名字 | warning（默认开） | `SemaDeclAttr.cpp:8697` |
| `warn_attribute_ignored` | 已登记但当前阶段未语义化（如阶段 0 的 `packed`） | warning（**默认开**，比 clang 更诚实——clang 对已实现属性才静默） | `warn_attribute_ignored` |
| 语法错误 | 括号失配等 | error + 恢复 | `err_expected_lparen_after` 等 |

均为非致命：**任何属性都不阻断编译**（这是 parse-and-ignore 的契约，
也是 sqlite 能过的原因）。阶段 1 落地后 `packed`/`aligned` 从
warn 清单摘除。

### 4.5 AST 携带与布局（阶段 1）

- `RecordDecl`/`FieldDecl`（`include/bcc/ast/decl.hh`）加
  `bool packed_`、`uint64_t align_override_`（`aligned` 参数，0 = 无）。
- `ASTContext::GetRecordLayout`（`ast_context.cc:449`）：

```cpp
bool field_packed = record->packed() || field->packed();
uint64_t field_align_bits = field_packed ? 8  // 1 字节
    : std::max(field->align_override() * 8, GetTypeAlign(ft) * 8);
// 记录级：layout.align = max(各字段 field_align, record->align_override)
```

  ——与 clang `LayoutField` 的三力合流等价（bcc 无基类、无 `#pragma pack`，
  只剩 packed 与 aligned 两股；`aligned` 取 max"救回"、packed 压到 1，
  见调研 §4）。位域 × packed 的 GCC 分配单元规则**阶段 1 不做**：packed
  记录含位域 → `err_codegen_cannot_compile` 拒绝（不静默错编）。
- `abi.cc` 分类器（`:49-64`）：遍历字段时新增判定
  `offset % natural_align(type) != 0 → 整体 MEMORY`（psABI
  "contains unaligned fields → MEMORY"，`docs/abi/README.md` §5）；
  byval/sret `align` 沿用 `layout.align`（packed 后自动正确）。
- **IR packed 结构体**（实施时补充的必要环节）:`StructType` 增加
  `IsPacked()`(printer 输出 `<{...}>`)——LLVM 自然布局无法表达低于
  类型自然对齐的字段偏移,packed IR 结构体 + 既有的显式 `[N x i8]`
  填充字段使字节偏移精确复现;成员访问的 load/store `align` 降为
  1(字段自身 `aligned` 可救回),不再超claim。
- **布局断言**使用 `_Static_assert(offsetof(struct P, x) == 1, "packed")`
  直接检查字段偏移。`<stddef.h>` 将 `offsetof` 展开为 `__builtin_offsetof`。
  Sema 沿成员路径读取 `RecordLayout::field_offsets_bits` 并换算为字节，
  对数组下标累加下标值与元素大小的乘积。匿名成员、union、`packed`
  和 `aligned` 共用同一份布局结果。位域无法取地址，按错误处理。
- `OffsetOfExpr` 保存固定字节偏移和需要在运行时计算的下标。
  全部下标为常量时，可用于静态断言、枚举、数组长度和静态初始化器。
  动态下标只在运行时求值一次。旧式 `((size_t)&(((T*)0)->member))`
  也使用这条路径，具名对象地址仍保留符号引用。
  动态下标的表示和后续改造方案见 [offsetof 的 AST 表示与求值](offsetof.md)。
  测试见 `ParserTest.GnuPackedLayout` 和 `SemaTest.OffsetofNestedDesignators`。

### 4.6 `__has_attribute` 契约

`src/pp/pp_expressions.cc` 的 `IsKnownAttribute` 名单**保持不动**。
契约改为与 clang 一致（调研 §6）：**"名单命中 = 语法可解析"**——阶段 0
落地即自洽（今天 sqlite 被骗进分支后撞死的问题正是违反此契约）。
名单与 `GnuAttrRegistry` 的名字集合对齐（`kIgnored` 也算"识别"，
与 clang 对 IgnoredAttr 返回真一致）；两边共用一份名字表
（挪到 `include/bcc/basic/` 下的公共头，消除双表漂移风险）。

### 4.7 IR 降级（阶段 2）

`noreturn`：`FunctionDecl` 置位 → `FunctionType`/函数级属性槽位
（设计沿用 `TODO.md` §8 与 `ir-extensions-roadmap.md` §3.3 的
函数属性框架，与 `ParamAttr` 并列的 `FnAttr`）；call 点后补
`unreachable`。`used`：emit 时不因无引用而裁剪（bcc 当前无裁剪，
实际只需登记）。`unused`/`fallthrough`：无消费方，登记即可。

## 5. 分阶段实施计划

| 阶段 | 内容 | 验收 | 规模 |
|---|---|---|---|
| **0：parse-and-ignore** | 词法关键字、`ParseGNUAttributes` + 四挂点、registry + 诊断、pp 契约对齐 | ① sqlite3.c `-fsyntax-only` 越过 24696 行的 fallthrough（错误普查里不再有属性语法错误）② 未知名只告警 ③ 全部写法表（§2.2）单测过 ④ 单测/回归基线不回退 | ~6 文件，≤400 行 |
| **1：packed/aligned 语义** | Decl 标志位、布局分支、ABI 未对齐→MEMORY、`aligned` 常量参数 | ① `docs/abi` §5 的 5 字节 Packet 与 gcc callee 差分（`abi_param_attr_test.cc` 加用例）② `_Static_assert(sizeof/offsetof)` 布局单测 ③ packed×位域被拒绝 | ~5 文件 |
| **2：noreturn/used 语义** | FnAttr 槽位 + `unreachable` | IR 文本断言 + 差分 | 随 TODO §8 框架 |
| 3（不排期） | C23 `[[]]` 拼写、参数/枚举项位置、`#pragma pack` | — | — |

## 6. 测试计划

- **单测**（`tests/unittest/frontend/`）：
  - lexer：双拼写产生关键字 token；
  - parser：§2.2 写法表逐条（零参/带参/空/多属性/前导逗号/连写/`__x__`/
    位置×4）+ 括号失配恢复；
  - sema：unknown→warn、known-unimplemented→warn、属性不改变声明语义；
  - 阶段 1：`sizeof/offsetof` 断言 + `abi_param_attr_test` 差分用例。
- **集成**：sqlite3.c 错误普查对比（基线 76 处 "expected expression" 中
  属性来源清零）。
- **护栏**：全量单测 + pp/lexer 回归（前提：C1–C3 已修）。

## 7. 文件改动清单（阶段 0）

| 文件 | 改动 |
|---|---|
| `include/bcc/lex/token_kind.hh` | `kGnuAttribute`/`kGnuAttributeAlt`、`kLastKeyword` 推进 |
| `src/lex/`（TokenKindName 表） | 两条拼写登记 |
| `include/bcc/parse/parser.hh`、`src/parse/parser.cc` | `ParsedGnuAttr`、`ParseGNUAttributes`/`MaybeParseGNUAttributes`、参数配平 |
| `src/parse/parse_decl.cc` | 三处声明挂点（§2.3） |
| `src/parse/parse_stmt.cc` | 语句挂点 |
| `src/sema/sema_attr.cc`（新） | `GnuAttrRegistry` + 分派 + 诊断 |
| `include/bcc/basic/`（诊断 ID） | 两个 warning ID |
| 公共名字表头 | registry 与 pp `IsKnownAttribute` 共源 |

## 8. 开放问题

1. **是否预定义 `__GNUC__`**：定义后 sqlite 的 `noinline`/`always_inline`/
   `aligned` 路径与 glibc 全套 GNU 宏打开，属性与更多 GNU 扩展暴露面
   骤增。建议独立决策；本设计的阶段 0 完成后，属性一侧已就绪。
2. **`packed` × 位域**：GCC 的分配单元规则复杂，阶段 1 拒绝并诊断，
   单独排期。
3. **`aligned` 非法参数**（非 2 幂、0）：报错（clang
   `err_alignment_not_power_of_two` 同款）。
4. **C23 `[[]]`**：预留容器结构，接不接、何时接随 C23 方言整体决策
   （`TODO.md` P3）。

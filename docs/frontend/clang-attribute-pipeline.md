# clang 的 `__attribute__` 机制全链路调研（词法 → 语法 → 语义 → 布局）

> **目的**：为 bcc 实现 `__attribute__` 支持提供设计输入。结论先行：
> clang 的核心设计是"**语法层无条件解析、语义层查表分派、未知属性降级为
> 告警并丢弃**"——这正是 bcc 走 parse-and-ignore 路线的合法性依据。
> sqlite 等真实代码所需的 `fallthrough`/`packed`/`aligned`/`noreturn`
> 在这条管线上分别落在不同层，后文逐层给出源码证据。
>
> **版本基线**：LLVM `release/23.x` 分支源码（与 `llvm_comparison/opt/`
> 体系的 23.1.x 基线一致）。本文引用的文件、函数与行号均取自该分支
> 原文核对；bcc 侧现状按本仓库 `main` 工作树核对（2026-12-23）。
>
> 相关文档：`docs/abi/README.md` §5（packed 结构 → MEMORY 类）、
> `TODO.md` §8（函数属性缺口）与"崩溃 C1–C3"（pragma 家族段错误，
> 与属性同属 pragma/语法扩展域，先行修复）。

## 0. 一条属性的旅程（总览）

```text
__attribute__((packed))
  │ 词法   TokenKinds.def: KEYWORD(__attribute__)        → tok::kw___attribute
  │ 语法   Parser::ParseGNUAttributes                    → ParsedAttr（名字+参数+位置）
  │        （语法层不查属性表——合法性一律交给 Sema）
  │ 语义   Sema::ProcessDeclAttributeList                → switch(Kind) → handlePackedAttr
  │        未知/Ignored → warn + 丢弃（不是 error）
  │ AST    Decl::addAttr(PackedAttr)                     → 属性挂在声明/语句节点上
  │ 消费   RecordLayoutBuilder::LayoutField              → FieldPacked → FieldAlign = 1
  └─CodeGen（noreturn 等）→ IR 函数属性
```

关键分工：

| 层 | 职责 | 对未知属性的行为 |
|---|---|---|
| 词法 | 只认 `__attribute__` 这个**关键字**（双下划线拼写均可） | —（名字本身是普通标识符） |
| 语法 | 括号配平、参数收集、位置记录；**不判断属性是否存在** | 照样解析成 ParsedAttr |
| 语义 | 查 TableGen 生成的名字表 → 分派 handler | `warn_unknown_attribute_ignored` 后丢弃 |
| 布局/CG | 按 AST 上的 `Attr` 节点改布局/IR | 无节点 = 无影响 |

## 1. 词法层：`__attribute__` 是关键字，不是标识符

`clang/include/clang/Basic/TokenKinds.def` 将 `__attribute` / `__attribute__`
注册为关键字（`KEYWORD(__attribute__ ...)` / `KEYWORD(__attribute ...)`），
词法输出 `tok::kw___attribute`。证据：`ParseDecl.cpp` 的
`ParseGNUAttributes` 开头即断言 `assert(Tok.is(tok::kw___attribute) &&
"Not a GNU attribute list!")`。

**要点**：关键字不参与宏展开与标识符解析，所以
`#define ATTR __attribute__((noreturn))` 里的 `__attribute__` 在展开后
仍以关键字 token 形态进入 parser——属性语法跨宏边界稳定。

**bcc 对照**：`include/bcc/lex/token_kind.hh` 的关键字枚举区（kTypedef…
kThreadLocal，注释明确"contiguous range…由 IdentifierTable 播种"）没有
`__attribute__`，它目前被当作普通标识符，`((` 直接触发语法错误
（`call-graph-and-function-attributes.md` 实测记录）。挂点即在
token_kind.hh 增加关键字种类 + 词法关键字表登记双拼写。

## 2. 语法层：`Parser::ParseGNUAttributes`（ParseDecl.cpp）

GNU 属性的完整文法与容错策略（以下按源码顺序，`release/23.x` 行号）：

```cpp
// ParseDecl.cpp
void Parser::ParseGNUAttributes(ParsedAttributes &Attrs, ...) {
  assert(Tok.is(tok::kw___attribute) && ...);
  while (Tok.is(tok::kw___attribute)) {          // 多个 __attribute__ 可连写
    ConsumeToken();                              // __attribute__
    ExpectAndConsume(tok::l_paren, ...);         // 第一层 (
    ExpectAndConsume(tok::l_paren, ...);         // 第二层 (
    do {
      while (TryConsumeToken(tok::comma));       // 允许 ((,,,foo)) 前导逗号
      if (Tok.isAnnotation()) break;
      if (ParseSingleGNUAttribute(Attrs, ...)) break;
    } while (Tok.is(tok::comma));                // attr 之间逗号分隔
    ExpectAndConsume(tok::r_paren);              // 两层 ) 收口
    ExpectAndConsume(tok::r_paren);
  }
}
```

- **两处括号失败的恢复**都是 `SkipUntil(tok::r_paren, StopAtSemi)`——属性
  语法坏了不拖垮整条声明，跳到 `)` 或 `;` 继续。
- `ParseSingleGNUAttribute`：属性名取 `Tok.getIdentifierInfo()`（标识符
  **或** `const` 这类关键字拼写皆可）；后面没有 `(` 就记零参属性，有
  `(` 则进入参数解析。
- 参数解析 `ParseAttributeArgsCommon` 分三种形态：**标识符参数**
  （`alias("f")` 之外如 `packed` 零参、`mode(SI)` 标识符）、**表达式参数**
  （`aligned(8)`、`alloc_size(1,2)`）、**类型参数**（`AllocAlignment` 类）。
  对未知属性有一条专门容错：**"如果这是参数区里唯一的 token，就按标识符
  收"**（`AttrKind == UnknownAttribute && Next is r_paren/comma`）——保证
  未知属性的参数也不会把 parser 带进表达式兔子洞。
- 名字规范化 `normalizeAttrName`：`__packed__` 与 `packed` 同名处理
  （去首尾双下划线；GNU 与 `[[]]` 语法均如此）。
- C++ 模板的 late-parse（`LateParsedAttrList`）bcc 无需关注。

**语法位置**（属性可以出现在哪些语法点）由各 parse 入口显式挂接
`MaybeParseGNUAttributes` / `ParseAttributes`：声明说明符后、declarator
前后、函数参数、enum 枚举项、label、以及**语句位置**
（`ParseStmt.cpp` 的语句解析先把属性收进 `ParsedAttributes`，再作用于
紧随的语句）。`__attribute__((fallthrough));` 因此被解析为"作用于空语句
（NullStmt）的语句属性"，而不是语法错误。

**bcc 对照**：`src/parse/`（parse_decl.cc / parse_stmt.cc / parser.cc）
零属性处理。阶段 0 需要的最小集是：声明位置 + 语句位置两个挂点，
括号配平消费即可。

## 3. 语义层：查表分派，未知 = 告警 + 丢弃

### 3.1 声明侧（SemaDeclAttr.cpp）

```cpp
// SemaDeclAttr.cpp:8549
void Sema::ProcessDeclAttributeList(...) {
  // 每条 ParsedAttr 按 Kind switch 到 handleXXXAttr
  // （AT_NoReturn → handleSimpleAttr<NoReturnAttr> 等）
}
```

未注册名字的处理（`SemaDeclAttr.cpp:8690-8760`）：

```cpp
if (AL.getKind() == ParsedAttr::UnknownAttribute) {
  S.DiagnoseUnknownAttribute(AL);              // → warn_unknown_attribute_ignored
} else {
  S.Diag(AL.getLoc(), diag::warn_attribute_not_on_decl) << AL;
}
```

即：**未知属性是 warning（`-Wignored-attributes`），编译继续；属性本身
被丢弃**。位置写错（如把 `packed` 写在函数上）同样是 warn 优先——
`Attr.td` 的 `SubjectList` 可选 `WarnDiag`（默认）或 `ErrorDiag`。

`handlePackedAttr`（SemaDeclAttr.cpp）就是分派终点之一：
`TagDecl` / `FieldDecl` 挂 `PackedAttr`，其余位置
`warn_attribute_ignored`。

### 3.2 语句侧（SemaStmtAttr.cpp）

`ProcessStmtAttribute` 对未知属性同样 `DiagnoseUnknownAttribute` 后返回
nullptr（丢弃）。已知的 `handleFallThroughAttr` 全部是**分析性检查**：
不允许贴在 `case` 标签上（给 fix-it 建议补 `;`）、必须在 switch 内
（`FnScope->SwitchStack` 非空）、然后 `FnScope->setHasFallthroughStmt()`。
**fallthrough 对代码生成零影响**——它只是 `-Wimplicit-fallthrough`
分析器的输入。clang 对它"什么都不实现"也仍然完全合法。

### 3.3 官方的"解析即忽略"通道：`IgnoredAttr`

`Attr.td` 里有专门基类：

```cpp
/// An ignored attribute, which we parse but discard with no checking.
class IgnoredAttr : Attr {
  let Ignored = 1;
  let ASTNode = 0;      // 不生成 AST 节点
  let SemaHandler = 0;  // 无语义 handler
}
```

连 `aligned` 在 32 位 PowerPC 等目标上的部分拼写也走这条路。
**parse-and-ignore 不是权宜之计，是 clang 的正式机制。**

## 4. 布局层：packed / aligned / `#pragma pack`（RecordLayoutBuilder.cpp）

`ItaniumRecordLayoutBuilder`（x86-64 走 Itanium）里三股对齐力量的合流：

```cpp
// InitializeLayout
Packed = D->hasAttr<PackedAttr>();                 // 记录级 packed
// #pragma pack(n) → MaxFieldAlignment；aligned → D->getMaxAlignment()

// LayoutField（:1963）
bool FieldPacked =
    (Packed && (!FieldClass || FieldClass->isPOD() || ...))  // 记录级传染
    || D->hasAttr<PackedAttr>();                     // 字段级 packed

// :2021-2046
CharUnits PackedFieldAlign = CharUnits::One();      // packed 默认按 1 对齐
PackedFieldAlign = max(PackedFieldAlign, 字段自身 aligned);  // aligned 可救回
// #pragma pack 是上界：min() 钳制一切
if (FieldPacked) FieldAlign = PackedFieldAlign;
FieldOffset = FieldOffset.alignTo(FieldAlign);      // :2051 放置
```

- 记录级 `packed` 传染到 POD 字段；字段自己带 `packed` 则无条件生效。
- **`aligned` 可以在 packed 内"救回"对齐**（取 max）；**`#pragma pack`
  压一切**（取 min）——优先级：字段 aligned > packed > pragma pack 上界。
- 结构体整体 align = 各字段（打包后）对齐的最大值；packed 记录若无
  aligned 字段，整体 align 即 1。
- 基类/成员对齐处同样有 `Packed ? 1 : UnpackedBaseAlign`（:1002）。

**bcc 对照**：`ASTContext::GetRecordLayout`（`src/ast/ast_context.cc:449`）
的 `RoundUp(bits, field_align_bits)` 加一个 `FieldPacked → field_align_bits=1`
分支即等价（bcc 无基类、无 pragma pack，只剩两股力量）。**下游联动**：
字段实际未对齐后，psABI 分类必须把该聚合归为 MEMORY
（`docs/abi/README.md` §5）——`src/codegen/targets/x86_64.cc:49-64` 的分类遍历目前
隐含"字段总是自然对齐"的假设，加 packed 时要补"偏移不满足类型对齐 →
MEMORY"的判定；byval/sret 的 `align` 用 packed 后的记录 align。

## 5. 单一事实源：`Attr.td`（TableGen）

clang 全部 ~500 个属性在 `clang/include/clang/Basic/Attr.td`（5505 行）
里声明，每个属性一个 `def`：

```cpp
def Packed : InheritableAttr {          // :3068，仅 GCC 拼写
  let Spellings = [GCC<"packed">];
}
def FallThrough : StmtAttr {            // :1929
  let Spellings = [CXX11<"", "fallthrough", 201603>,   // [[fallthrough]]
                   C23<"", "fallthrough", 201910>,
                   CXX11<"clang", "fallthrough">,
                   GCC<"fallthrough">];  // __attribute__((fallthrough))
  let Subjects = SubjectList<[NullStmt, SwitchCase], ErrorDiag, ...>;
}
def NoReturn : InheritableAttr { ... }  // :2765
```

`Attr` 基类的关键字段：`Spellings`（多语法多拼写）、`Subjects`（appertain
规则）、`Args`（参数形态表）、`ASTNode`/`SemaHandler`（是否生成节点与
handler）、`Ignored`（解析即忽略）、`HasCustomParsing`（自带参数解析）。

TableGen 由此生成 bcc 视角最有用的三件东西：
`AttrParsedAttrKinds.inc`（名字→Kind 的 StringSwitch——语义分派表）、
`AttrHasAttributeImpl.inc`（`__has_attribute` 的实现体）、
`AttrSpellingListIndex.inc`（拼写归一化）。**bcc 没有 TableGen**，
对应物是一张手写表：`{名字, 拼写, 语法位置, 忽略/实现标志}`——
量级在 bcc 场景下是十几行静态数据。

## 6. `__has_attribute`：与 parse-and-ignore 的自洽

`clang/lib/Basic/Attributes.cpp`：

```cpp
int clang::hasAttribute(Syntax, ScopeName, Name, Target, LangOpts, ...) {
  ScopeName = canonicalizeScopeName(ScopeName);   // __gnu__ → gnu
  Name = canonicalizeAttrName(Name);              // __foo__ → foo
  int res = hasAttributeImpl(...);  // #include AttrHasAttributeImpl.inc（表生成）
  ...
}
```

预处理器对 `#if __has_attribute(x)` 的求值最终落到这张表。语义是
**"该拼写是否会被识别"**——包括被 `IgnoredAttr` 忽略的属性也算"识别"，
而**不是**"是否有语义效果"。因此与第 3 节的"未知才告警丢弃"天然自洽：
`__has_attribute` 说有的，parser 一定能吃下去。

**bcc 现状**（自洽性缺口）：`src/pp/pp_expressions.cc:448` 的
`IsKnownAttribute` 静态名单约百项（`noreturn`/`packed`/`fallthrough`/
`aligned` 全在），返回 1；但 parser 无法消化对应语法。sqlite3.c:262-264
正是被这个缺口骗进分支后撞死在 `__attribute__((fallthrough));` 上。
**阶段 0 落地后该名单语义即与 clang 对齐**（名字被识别 = 语法可解析）。

## 7. clang 行为要点速查（bcc 设计直接引用）

| # | clang 行为 | 出处 |
|---|---|---|
| 1 | `__attribute__` 是关键字，不吃宏展开 | TokenKinds.def / ParseDecl.cpp 断言 |
| 2 | 属性语法层不查表，合法性全交 Sema | ParseGNUAttributes 全函数 |
| 3 | 未知属性 = warn(`-Wignored-attributes`) + 丢弃，**不是 error** | SemaDeclAttr.cpp:8697 |
| 4 | 有官方 `IgnoredAttr`："parse 但不检查不建节点" | Attr.td 基类 |
| 5 | 位置不匹配默认 warn | Attr.td SubjectList 默认 WarnDiag |
| 6 | `__foo__` ≡ `foo`；`__attribute__((,,,x))` 合法 | normalizeAttrName / 前导逗号循环 |
| 7 | 未知属性的单 token 参数按标识符收 | ParseAttributeArgsCommon |
| 8 | fallthrough 纯分析用途，零 codegen；贴 case 标签给 fix-it | SemaStmtAttr.cpp handleFallThroughAttr |
| 9 | packed：字段对齐→1；字段 `aligned` 取 max 救回；`#pragma pack` 取 min 钳制 | RecordLayoutBuilder.cpp:1963-2051 |
| 10 | `__has_attribute` 查"拼写被识别"，忽略型属性也算有 | Attributes.cpp |

## 8. bcc 分阶段实施建议

### 阶段 0 —— parse-and-ignore（目标：sqlite 编译推进，改动最小）

1. **词法**：`token_kind.hh` 关键字区加 `kGnuAttribute`（登记
   `__attribute__` 与 `__attribute` 双拼写）。
2. **语法**：`parse_decl.cc` / `parse_stmt.cc` 各加
   `MaybeParseGnuAttributes()`：识别 `__attribute (( ... ))`，
   **平衡括号配平消费**（参数区只跳过不解析），按 clang 的恢复策略
   失败时 SkipUntil `)`/`;`。声明位置、语句位置两个挂点先行
   （覆盖 sqlite 全部用法）。
3. **诊断**：识别到属性名时对"已知但未实现"（`packed`/`aligned`/
   `noreturn`…）发可关闭的 warning；未知名发
   `warn_unknown_attribute_ignored` 等价物。全部不阻断编译。
4. **pp 名单不动**：`IsKnownAttribute` 名单保持，落地后即与 parser 自洽。
5. **测试**：sqlite3.c 过 `deliberate_fall_through` 宏；未知名
   `__attribute__((zzz))` 仅告警；`((,,,foo))`/`__foo__` 拼写容错；
   崩溃 C1–C3 修复后回归套件全量跑。

### 阶段 1 —— packed 语义（联动 `docs/abi/README.md` §5）

`FieldDecl`/`RecordDecl` 记 packed 标志 → `GetRecordLayout` 的
`FieldPacked → field_align = 1` 分支 → `abi.cc` 分类器补
"字段偏移不满足自然对齐 → 整体 MEMORY"→ byval/sret align 用记录实际
align。验收直接用 `docs/abi/README.md` §5 的 5 字节 Packet 差分示例
（与 gcc 编译的 callee 互操作）。

### 阶段 2 —— aligned / noreturn / fallthrough 语义

`aligned(8)` → 布局对齐提升（max，含 packed 交互）；`noreturn` →
IR 函数属性（联动 `TODO.md` §8 的属性槽位设计，
`ir-extensions-roadmap.md` §3.3）；`fallthrough` 保持纯解析即可
（bcc 尚无 `-Wimplicit-fallthrough`，无消费方）。

### 依赖与顺序

崩溃 C1–C3（`TODO.md`）同属 pragma/语法扩展域，建议先行修复——
属性阶段 0 的语句位置挂点会触碰 `parse_stmt.cc` 与 pragma 处理相邻
区域，崩着的回归套件无法为属性改动提供全量护栏。

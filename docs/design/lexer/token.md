# Token

`bcc::Token`（`include/bcc/lex/token.hh`）是词法层到语法层之间传递的基本单元。它参考Clang `clang::Token`：

- 非拥有
- 可平凡拷贝
- 24 字节
- 字面量与标识符共用
- 一个指针负载，拼写信息要么指向源码缓冲区，要么指向由预处理器拥有的驻留名字。

#### 1. Layout（内存布局）

```cpp
class Token {
  union {
    const char* data_;       // kLexeme: 缓冲区中的原始字节
    IdentifierInfo* ident_;  // kIdentifier: 已驻留的名字
  };
  SourceLocation loc_;        // 4B  首字节的位置（含宏展开标志位）
  uint32_t length_ = 0;       // 4B  原始字节数，含续行
  TokenKind kind_;            // 2B
  TokenFlag flags_;           // 2B
  PtrTag ptr_tag_;            // 1B  union 指针判别标签
};
static_assert(sizeof(Token) == 24);
```

声明顺序按对齐要求从大到小排列，避免填充浪费；成员初始化顺序与声明顺序一致。
`PtrTag` 标签独立于 `kind_`：关键字提升（`kIdentifier` → `kInt`）不会改变指针的
指向形态。

`Token` 可平凡拷贝（有 `static_assert` 保证），宏替换列表、实参集合、token 流都
以 `std::vector<Token>` 承载。

## 2. PtrTag（指针形态）

| `ptr_tag_` | union 成员 | 含义 |
| --- | --- | --- |
| `kLexeme` | `data_` | 未解析的 token：字面量、标点、未查表的标识符 |
| `kIdentifier` | `ident_` | 已驻留的标识符/关键字，拼写等于 `ident_->GetName()` |

含续行的标识符（如 `in\<newline>t`）按清洗后的拼写驻留（`int`），指针照常
换为 `ident_`；原始字节不再随 token 携带，文件内 token 可经
`GetLocation()` + `GetLength()` 由 SourceManager 取回。

负载转换只有一个入口——`Preprocessor::ResolveIdentifier` 调用的私有
`BindIdentifier`：

```cpp
void BindIdentifier(IdentifierInfo& info);
```

- 要求 `IsIdentifier() && ptr_tag_ == kLexeme`；非续行拼写还要求
  `info.GetName()` 与原始字节一致。
- 把指针换成 `info`、标签置为 `kIdentifier`，并把 `kind_` 设为
  `info.GetTokenKind()`——这一步即关键字提升。

## 3. TokenFlag（标志位）

`TokenFlag` 是 `uint16_t` 位掩码，通过 `SetFlag`/`ClearFlag`/`HasFlag`（及
`SetFlag(flag, bool)`）操作。

| 标志 | 置位者 | 语义（对应 Clang `TokenFlags`） |
| --- | --- | --- |
| `kStartOfLine` | `BufferedLexer` | 行首或仅前导空白（`StartOfLine`） |
| `kLeadingSpace` | `BufferedLexer`/展开器 | 之前存在空白（`LeadingSpace`） |
| `kDisableExpand` | `Preprocessor` | 该标识符不再参与宏展开（`DisableExpand`） |
| `kNeedsCleaning` | `BufferedLexer` | 拼写含续行 `\\\n`（`NeedsCleaning`） |
| `kHasUCN` | `BufferedLexer` | 拼写含 `\uXXXX`/`\UXXXXXXXX`（`HasUCN`） |
| `kIsReinjected` | `TokenLexer::PasteTokens` | `##` 拼接后重新词法分析的产物（`IsReinjected`） |
| `kStringifiedInMacro` | `TokenLexer::StringifyArgument` | `#` 字符串化产物（`StringifiedInMacro`） |
| `kIgnoredComma` | `ReadFunctionLikeMacroArgs` | 实参括号内/并入 `__VA_ARGS__` 的逗号，非实参分隔符（`IgnoredComma`） |
| `kCommaAfterElided` | `TokenLexer::BuildExpansion` | `## __VA_ARGS__` 之前的逗号，GNU 逗号消除的操作数（`CommaAfterElided`） |
| `kLeadingEmptyMacro` | `RemoveTopOfLexerStack` | 紧跟在展开为空的宏调用之后（`LeadingEmptyMacro`） |

`kLeadingSpace`/`kStartOfLine` 在宏展开中会被继承改写：空实参的空格经
`pending_leading_space_` 传递，空宏展开的空格与行首经
`InheritLeadingSpaceForNext`/`InheritStartOfLineForNext`/`SetHasLeadingSpace` 流向
后续 token；`kLeadingEmptyMacro` 沿同一条 `inherit_*` 链传播。

### 3.1 各标志的触发示例

`kStartOfLine`:`x` 前面只有空白（或什么也没有）。

```c
int
  x;
```

`kLeadingSpace`:`b` 前存在空白字符。

```c
a b;
```

`kDisableExpand`：自引用宏展开出的 `f` 被打上"不可再展开"，防止无限递归。

```c
#define f f
f   // 展开结果中的 f 置位
```

`kNeedsCleaning`：标识符 `int` 的拼写含有续行 `\<newline>`。

```c
in\
t x = 0;
```

`kHasUCN`：标识符含 `\uXXXX` 转义。

```c
int caf\u00e9;
```

`kIsReinjected`:`foobar` 由 `foo` 与 `bar` 的拼写拼接后重新词法分析得到。

```c
#define CAT(a, b) a##b
int CAT(foo, bar);
```

`kStringifiedInMacro`:`"v"` 是 `#` 字符串化的产物。

```c
#define STR(x) #x
const char* s = STR(v);
```

`kIgnoredComma`：实参 `(1, 2)` 内部的逗号、以及并入 `__VA_ARGS__` 的逗号（下例
中 `2`、`3` 前的两个）都不是实参分隔符。

```c
#define F(x) x
F((1, 2));

#define G(first, ...) first __VA_ARGS__
G(1, 2, 3);
```

`kCommaAfterElided`:`printf` 前的逗号先被标记为 `## __VA_ARGS__` 的左操作数；
`__VA_ARGS__` 为空时该逗号被删除（GNU 扩展）。

```c
#define P(fmt, ...) printf(fmt, ##__VA_ARGS__)
P("x");
```

`kLeadingEmptyMacro`:`int` 紧跟在展开为空的 `EMPTY` 之后。

```c
#define EMPTY
EMPTY int x;
```

## 4. Spelling vs Lexeme（拼写与原文）

| 接口 | 语义 |
| --- | --- |
| `GetLexeme()` | 未解码的文本：标识符为驻留拼写，其余为缓冲区原始字节（含续行） |
| `GetSpelling(storage)` | 逻辑拼写：标识符取驻留名字，否则必要时经 `RemoveLineSplices` 去续行；视图可能指向 `storage` |
| `GetSpelling()` | 同上但返回拥有的 `std::string` |

`HasUCN()` 的标识符在 `-E` 输出侧用 `DecodeIdentifierUCNs` 解码为 UTF-8
（`tools/bcc_cpp.cc`，与 Clang -E 一致）；驻留查找仍按原始拼写进行。

## 5. Location（位置）

`loc_` 是 `SourceLocation`：bit 31 为宏展开标志，低 31 位为全局偏移。
`GetEndLoc() = loc_.AdvancedBy(length_)` 返回末字节之后的位置（对应 Clang
`getEndLoc()`），供诊断的插入/范围定位使用。

## 6. TokenKind（记号种类）

`TokenKind`（`include/bcc/lex/token_kind.hh`）由 `include/bcc/lex/token_kinds.def`
以 X-macro 单点生成，与 Clang `TokenKinds.def` 同构：

- `KEYWORD(id, spelling)` — C 关键字，连续置于枚举最前（`kFirstKeyword`..
  `kLastKeyword`，驱动 `IsKeywordKind` 与 `IdentifierTable` 关键字播种）。
- `PUNCTUATOR(id, spelling, name)` — 标点，按最长匹配序排列（任一拼写排在
  其所有真前缀拼写之前），同一份表生成 `BufferedLexer` 的匹配表。
- `TOK(id, name)` — 其余种类（标识符、字面量、空白注释、pp 专用）。

生成物：`enum class TokenKind`、`kTokenKindNames`（`TokenKindName`，显示名如
`"l_paren"`)、`kTokenKindSpellings`（`TokenKindSpelling`，源拼写如 `"("`，其余
种类为空——对应 Clang `getTokenSimpleSpelling`，供诊断输出）。

## 7. Invariants（不变式）

- `GetIdentifierInfo()` 仅在 `ptr_tag_ == kIdentifier` 下非空。
- 解析后的标识符 `GetLexeme()`/`GetSpelling()` 都返回驻留名字；含续行的
  标识符也不例外（驻留的是清洗后的拼写）。
- `kLexeme` 且 `data_ == nullptr`（如 EOF）时 `GetLexeme()` 返回空视图。
- `flags_` 只通过 `TokenFlag` 位操作修改；`BindIdentifier` 是唯一改变
  `ptr_tag_`/`kind_` 关联的入口（`friend class Preprocessor`)。

# IR 设计 C 特性覆盖评估

> 评估对象:`ir.md` + `include/bcc/ir/`(type/value/instruction/module/function/ir_context)+ `src/codegen/` 实现。
> 结论：对当前 AST/Sema 支持的 C 子集够用;以下是补齐完整 C 覆盖所需的缺口清单,按优先级排列。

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

## 表达力缺口(IR 需要加东西)

### 1. ConstantExpr(最实际的硬伤)

Value 体系里没有 `ConstantExpr`,带偏移/强转的静态初始化器目前报
`err_codegen_cannot_compile`:

- `int *p = &arr[3];`、`int *p = &s.f;` —— `src/codegen/constant_emitter.cc:358`
- `int *p = (int*)0x1000;` —— `constant_emitter.cc:338`("no inttoptr constant exprs")

需要加 constant GEP / inttoptr / ptrtoint(可顺带 bitcast)常量节点。

连带问题:union 固定降成 `{[size x i8]}`,含指针成员的常量初始化
(`union u = { .p = &x };`)序列化不了 relocation
(`constant_emitter.cc` 头部注释已列此限制)。修法:union 存储类型按初始化器
选成员类型(参考 Clang `CGRecordLayoutBuilder`),或靠 ConstantExpr。

### 2. 变参函数定义(va_arg)

类型系统能表达 `(...)`,可以*调用* variadic 函数,但没有 `va_arg`
指令/内建 → 无法*定义*读 `...` 的函数。

方案 A(推荐):加 `kVAArg` 指令(对应 LLVM `va_arg`)。
方案 B:codegen 里手动展开 SysV `va_list` 结构(gp_offset/fp_offset/
reg_save_area/overflow_arg_area),可行但把 ABI 细节塞进 codegen。

### 3. VLA

`AllocaInst` 没有元素个数操作数;`VariableArrayType` 目前降级为 `[0 x T]`
占位(`codegen_types.cc:52-57`),`codegen_function.cc:101` 直接报
`err_codegen_cannot_compile`。

要 cover 需:`alloca T, i64 %n` 动态数组操作数 + 作用域退出的 stack
管理(stacksave/stackrestore 或等价物)。

合规捷径:C11 允许 `__STDC_NO_VLA__=1` 声明不支持,维持现状也合法。

### 4. volatile

load/store 无 volatile 标志,目前按普通访问降级(`ir.md` §1.4 已标
future work)。无优化器时基本等价,但位域 RMW 合并等场景语义上不严格。

改动小:`LoadInst`/`StoreInst` 各加一个 bool,printer 输出 `volatile` 关键字。

### 5. `_Atomic`

`Qualifiers::kAtomic` 位已存在,IR 无对应物;目前按普通访问降级,多线程
语义会被悄悄降错。

需要:atomic load/store 标志 + `atomicrmw`/`cmpxchg`/`fence` 指令族。
合规捷径:`__STDC_NO_ATOMICS__=1`。

### 6. `_Thread_local`

两端都缺:lexer 有 `kThreadLocal` token 但 parser 没接进 `StorageClass`;
IR 的 `GlobalVariable` 没有 TLS 标志。需要:parser 认 storage-class
specifier → `GlobalVariable` 加 thread-local 属性,printer 输出
`thread_local` / TLS model。

## 精度 / ABI 偏差(文档已声明,暂不动)

- `long double` → `double`:丢 x87 80-bit;IR 只有 float/double 两种 FP。
  完整支持需扩展 FP TypeKind(如 x86_fp80)。
- struct 按值传参/返回直接传聚合值:自洽,但不能和外部按值聚合 ABI
  (sret/byval/SysV 分类)互调。
- `_Complex`/`__int128`/`_BitInt`:AST 层也没有。`_Complex` 可降为
  `{real, imag}` 聚合,IR 表达力够;i128/`_BitInt` 需放开 `iN` 位宽限制。

## Codegen 层的小问题(不算 IR 缺口)

- C99 `inline` 语义:`inline`(不带 extern)的函数不该 emit 外部定义,
  目前 `codegen_module.cc` 对所有 IsDefined 函数照常发 external body。
- `_Noreturn`:FunctionDecl 已记录标志,codegen 忽略;可在 call 后补
  `unreachable` / 打 `noreturn` 属性,语义中性。

## 建议实施顺序

1. `ConstantExpr`(修掉唯一能 parse 但降不下来的硬报错)
2. `va_arg`(变参函数定义)
3. `volatile` 标志
4. `_Thread_local`(parser + IR 两头补)
5. atomic 指令族,或声明 `__STDC_NO_ATOMICS__`
6. VLA,或声明 `__STDC_NO_VLA__`

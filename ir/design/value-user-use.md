# Value、User 与 Use

在 `%c = add i32 %a, %b` 中，`%c` 对应的指令既是一个 `User`，也是一个 `Value`。作为 `User`，它读取两个操作数。作为 `Value`，它的计算结果可以被后续指令引用。每个操作数位置上的一次引用由一个 `Use` 表示。

**`Use::prev_` 和 `Use::next_` 串联所有引用同一个 `Value` 的操作数槽位。** 同一条指令的操作数顺序由 `User::uses_` 的下标决定。

## 从指令查操作数

以下三条指令按书写顺序创建。假设 `%a` 和 `%b` 是函数参数，且示例之外没有其他引用。

```llvm
%c = add i32 %a, %b
%d = sub i32 %a, %c
%e = mul i32 %a, %b
```

用 `c[0]` 简记 `c->GetOperandUse(0)`。它表示槽位本身，`c->GetOperand(0)` 则返回该槽位引用的值。

| 槽位 | `user_` 所属指令 | `idx_` 操作数下标 | `val_` 引用的值 |
|---|---|---|---|
| `c[0]` | `%c` | 0 | `%a` |
| `c[1]` | `%c` | 1 | `%b` |
| `d[0]` | `%d` | 0 | `%a` |
| `d[1]` | `%d` | 1 | `%c` |
| `e[0]` | `%e` | 0 | `%a` |
| `e[1]` | `%e` | 1 | `%b` |

`User` 用 `std::vector<Use> uses_` 按操作数顺序存储这些槽位。每个槽位都能定位到所属的 `User` 和自己的下标。

## 从值查引用位置

`Value::use_list_` 指向引用这个值的第一个 `Use`。链表节点就是上表中的槽位，两个方向共用同一份存储。当前实现采用头插法，图中从链头开始沿 `next_` 向右遍历。

```text
%a.use_list_ ──► e[0] ───► d[0] ───► c[0]
%b.use_list_ ──► e[1] ───► c[1]
%c.use_list_ ──► d[1]
```

### 为什么 `prev_` 是 `Use**`

`next_` 保存下一个节点的地址。`prev_` 保存**指向当前节点的那个指针的地址**。以 `%a` 的链表为例，下表用 `&` 表示取字段的地址。

| 节点 | `prev_` 持有的地址 | `next_` 指向的节点 |
|---|---|---|
| `e[0]` | `&a.use_list_` | `d[0]` |
| `d[0]` | `&e[0].next_` | `c[0]` |
| `c[0]` | `&d[0].next_` | `nullptr` |

对链上任意节点都有 `*prev_ == this`，包括链头。即使链表只有一个节点，它的 `prev_` 仍指向 `Value::use_list_`。只有脱离链表的节点才有 `prev_ == nullptr`。

摘除 `d[0]` 时，第一行把 `e[0].next_` 改为指向 `c[0]`，第二行把 `c[0].prev_` 改为 `&e[0].next_`。摘除链头时，同样的代码直接更新 `a.use_list_`。

```cpp
*prev_ = next_;
if (next_) next_->prev_ = prev_;
```

优化过程不能依赖链表顺序推断指令顺序。

要找出所有引用 `a` 的位置，可以沿链表遍历并核对槽位身份。

```cpp
for (const Use* u = a->UseBegin(); u; u = u->GetNext()) {
  const User* user = u->GetUser();
  unsigned i = u->GetOperandIndex();
  assert(&user->GetOperandUse(i) == u);
  assert(user->GetOperand(i) == a);
}
```

`Instruction` 和 `Constant` 都继承自 `User`。例如，全局变量的初始化器占用第 0 个槽位，只有声明时没有槽位。显式聚合常量的每个元素也各占一个槽位。需要访问指令的操作码或父基本块时，应先检查 `user->As<Instruction>()` 的结果。

### 为什么要区分引用次数和使用者数量

单独考虑一条指令，假设它是唯一使用 `%a` 的指令。

```llvm
%c = add i32 %a, %a
```

```text
%a.use_list_ ──► c[1] ───► c[0]
```

两个槽位的 `user_` 和 `val_` 都相同，只有操作数下标不同。此时 `a->GetNumUses()` 为 2，`a->HasOneUse()` 为假。若只想替换右操作数，就必须能定位到 `c[1]`。

## 修改引用

### 替换一个操作数

回到最初的三条指令。假设 `%x` 是另一个尚未被引用的 `i32` 参数。执行 `d->SetOperand(0, x)` 后，第二条指令变为 `%d = sub i32 %x, %c`。

```text
修改前
%a.use_list_ ──► e[0] ───► d[0] ───► c[0]
%x.use_list_ ──► null

修改后
%a.use_list_ ──► e[0] ───► c[0]
%x.use_list_ ──► d[0]
```

`Use::Set` 先通过 `Detach()` 把 `d[0]` 从原链表摘下，连接它的前后节点，再更新 `val_`，最后通过 `Attach()` 把它插到新链表头部。整个过程中 `user_` 和 `idx_` 保持不变。双向链接让摘除任意已知节点都只需 O(1) 时间。

### 替换一个值的全部引用

`a->ReplaceAllUsesWith(x)` 通常缩写为 RAUW。每次替换都会改变当前节点的 `next_`，因此实现反复取旧链表的头节点，直到链表为空。

```cpp
if (to == this) return;
while (Use* u = use_list_) u->Set(to);
```

假设旧值有 k 次引用，RAUW 和 `GetNumUses()` 都需要 O(k) 时间。`UseEmpty()` 和 `HasOneUse()` 只检查链头或其后继，耗时 O(1)。

替换前后必须类型兼容。基本块的类型指针均为空，可以互相替换。常量使用者的操作数必须保持为常量。当前实现通过调试断言检查这些约束。

## 存储与生命周期

- **扩容**时，`Use` 的移动操作会执行 `*prev_ = this`，让原来指向旧节点的指针指向新节点。若存在后继，还要把后继的 `prev_` 更新为新节点中 `next_` 的地址。调用方应避免跨操作数插入或删除保存 `Use*` 或引用。
- **删除槽位**时，析构函数会摘除仍在链上的节点。向前移动的槽位由 `User::EraseOperands` 更新 `idx_`，保证下标始终对应当前位置。
- **销毁模块**时，聚合常量、全局初始化器和指令可能跨对象引用。模块先调用 `DropAllReferences()` 解除这些链接，再销毁对象。`Detach()` 清空 `prev_` 和 `next_`，再次解绑时检查 `prev_` 即可直接返回。解绑保留 `val_`，不会延长被引用对象的生命周期。

## 实现与测试

- [Value 与 User 的声明](../../include/bcc/ir/value.hh) 和 [Use 的字段与接口](../../include/bcc/ir/use.hh)
- [操作数增删与解绑](../../src/ir/user.cc) 和 [链表维护与 RAUW](../../src/ir/value.cc)
- [模块析构顺序](../../include/bcc/ir/module.hh) 和 [IR 一致性检查](../../src/ir/verifier.cc)
- [引用链测试](../../tests/unittest/ir/use_list_test.cc) 和 [操作数变更测试](../../tests/unittest/ir/ir_mutation_test.cc)

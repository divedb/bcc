## x86-64 Linux 的 System V ABI 注意事项（LP64）

第 1–11 节的对象布局和跨编译单元调用约定按 [System V Application Binary Interface, AMD64 Architecture Processor Supplement（第 3 章）](https://gitlab.com/x86-psABIs/x86-64-ABI/-/raw/e1ce0983/x86-64-ABI/low-level-sys-info.tex) 核对。各节引文仅摘录对应条款的关键短语，省略处用 `…` 标记。

单文件示例保存为 `demo.c`，用 `gcc -std=gnu11 demo.c -o demo && ./demo` 验证。双文件示例附有各自的命令。所有正确示例均应返回 0。GNU 汇编语法、测试方法和具体指令序列均为示例选择。

#### 1. 按自然对齐确定结构体成员偏移

**Requirement**

普通结构体的每个成员必须放在满足该成员对齐要求的最小可用偏移处。生成字段访问指令时，必须使用布局计算出的偏移。

**Example**

```c
#include <stddef.h>

struct Record {
    char tag;
    long value;
};

_Static_assert(offsetof(struct Record, value) == 8, "wrong field offset");

int main(void) {
    return 0;
}
```

在 LP64 下，`tag` 占 1 字节，`long` 要求 8 字节对齐。偏移 1 到 7 是填充。若手写汇编从偏移 1 读取 8 字节，就会把 7 字节填充当作数据，只读到 `value` 的第一个字节。`_Static_assert` 只是检查布局的一种方法。

**Reference**

[System V AMD64 ABI，§3.1.2 Data Representation，Aggregates and Unions](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L296-301) · [同节的 LP64 类型表](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L138-157)

> “… lowest available offset … appropriate alignment.”

## 2. 接收窄整数时只依赖有效位

**Requirement**

传递或返回 INTEGER 类值时，超出该类型内存表示的高位没有指定值。接收方若需要更宽的值，必须按源类型的符号性解释有效位，不能假定发送方已经扩展。

**Example**

```c
extern int widen(signed char x);

__asm__(".text\n"
        ".globl widen\n"
        "widen:\n"
        "  movsbl %dil, %eax\n"
        "  ret\n");

int main(void) {
    return widen(-1) != -1;
}
```

`widen` 把低 8 位 `0xff` 符号扩展成 32 位的 `-1`。若改用 `movl %edi, %eax`，当调用者传入的 `%edi` 为 `0x000000ff` 时，函数会错误地返回 255。某个调用者恰好写入了 `0xffffffff`，只能让错误暂时不显现。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Passing 中的 INTEGER 有效位规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L666-672)

> “… excess bits … are unspecified.”

## 3. 返回 `_Bool` 时让整个低字节等于 0 或 1

**Requirement**

传递或返回 `_Bool` 时，最低 8 位作为一个整体必须表示 0 或 1。仅保证最低一位正确还不够。

**Example**

```c
extern _Bool nonzero(long x);

__asm__(".text\n"
        ".globl nonzero\n"
        "nonzero:\n"
        "  testq %rdi, %rdi\n"
        "  setne %al\n"
        "  ret\n");

int main(void) {
    return nonzero(0) || !nonzero(2);
}
```

`setne` 会写满 `%al`。若只用 `movb %dil, %al` 返回输入的低字节，输入 2 时就会返回 `0x02`。这违反了布尔值表示要求，按位测试真假的接收方还可能把它读成假。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Passing 的 `_Bool` 脚注](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L669-672)

> “… 0 or 1.”

## 4. 合并同一 8 字节块内的整数和浮点字段

**Requirement**

对普通 C 结构体按值传参时，同一个 8 字节块内的 INTEGER 和 SSE 类字段必须合并为 INTEGER。该块只占一个通用参数寄存器，不能按字段分别分配寄存器。

**Example**

```c
struct Item {
    float weight;
    unsigned id;
};

extern unsigned get_id(struct Item item);

__asm__(".text\n"
        ".globl get_id\n"
        "get_id:\n"
        "  movq %rdi, %rax\n"
        "  shrq $32, %rax\n"
        "  ret\n");

int main(void) {
    return get_id((struct Item){1.5f, 42}) != 42;
}
```

两个字段各占 4 字节。小端布局下，`weight` 的位模式在 `%rdi` 低 32 位，`id` 在高 32 位。若调用者把 `weight` 放入 `%xmm0`、把 `id` 放入 `%edi`，被调函数右移后会得到 0。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Classification 的合并规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L613-627) · [Passing 的 INTEGER 寄存器顺序](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L648-650) · [同文见 AMD64 ABI Draft 0.90，Classification](https://www.ucw.cz/~hubicka/papers/abi/node10.html)

> “… is INTEGER, the result is the INTEGER.”

## 5. 含未对齐字段的小结构体也要走内存

**Requirement**

按值传递的结构体只要包含未对齐字段，就必须归为 MEMORY。即使整个对象小于 8 字节，调用者也要把对象放在栈参数区。

**Example**

```c
struct __attribute__((packed)) Packet {
    unsigned char tag;
    unsigned value;
};

extern unsigned read_value(struct Packet p);

__asm__(".text\n"
        ".globl read_value\n"
        "read_value:\n"
        "  movl 9(%rsp), %eax\n"
        "  ret\n");

int main(void) {
    return read_value((struct Packet){1, 42}) != 42;
}
```

这里用 GNU 的 `packed` 扩展构造 5 字节布局。触发内存传递的是字段实际未对齐。`value` 在偏移 1，未满足 4 字节自然对齐。函数入口处返回地址占 8 字节，唯一的栈参数从 `8(%rsp)` 开始，因此字段位于 `9(%rsp)`。若仅按对象大小把它塞入 `%rdi`，函数会从栈上读到无关数据。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Classification 的未对齐字段规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L587-589) · [Passing 的 MEMORY 规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L644-647) · [同文见 AMD64 ABI Draft 0.90，Classification](https://www.ucw.cz/~hubicka/papers/abi/node10.html)

> “… unaligned fields, it has class MEMORY”

## 6. 寄存器不足时将整个聚合实参放到栈上

**Requirement**

若一个实参所需的任一块分不到寄存器，整个实参必须改走栈。为它预先分配的寄存器必须退回，后续实参仍然可以使用。

**Example**

```c
struct Pair { long x, y; };

extern long last(long, long, long, long, long, struct Pair, long);

__asm__(".text\n"
        ".globl last\n"
        "last:\n"
        "  movq %r9, %rax\n"
        "  ret\n");

int main(void) {
    struct Pair p = {11, 22};
    return last(1, 2, 3, 4, 5, p, 33) != 33;
}
```

前五个 `long` 用掉 `%rdi`、`%rsi`、`%rdx`、`%rcx`、`%r8`。只剩 `%r9`，放不下需要两个通用寄存器的 `p`，因此 `p` 整体走栈，33 使用 `%r9`。若把 `p.x` 放入 `%r9`，`last` 就会返回 11。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Passing 的寄存器回退规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L726-729)

> “… assignments get reverted.”

## 7. 用隐藏首参返回 MEMORY 类对象

**Requirement**

返回类型为 MEMORY 时，调用者必须提供结果区，并通过 `%rdi` 传入地址。被调函数将结果写入该区域，返回时还必须让 `%rax` 持有同一个地址。

**Example**

```c
struct Triple { long x, y, z; };

extern struct Triple repeat(long n);

__asm__(".text\n"
        ".globl repeat\n"
        "repeat:\n"
        "  movq %rsi, 0(%rdi)\n"
        "  movq %rsi, 8(%rdi)\n"
        "  movq %rsi, 16(%rdi)\n"
        "  movq %rdi, %rax\n"
        "  ret\n");

int main(void) {
    struct Triple t = repeat(7);
    return t.x != 7 || t.y != 7 || t.z != 7;
}
```

三个 `long` 占三个 INTEGER 块，清理分类后归为 MEMORY。隐藏地址占用第一个通用参数寄存器，显式参数 `n` 因此在 `%rsi`。如果调用方仍把 7 放入 `%rdi`，被调函数会向地址 7 写入，可能触发段错误。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Returning of Values 第 2 条](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L753-762) · [Classification 的合并后清理规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L634-637) · [同文见 AMD64 ABI Draft 0.90，Returning of Values](https://www.ucw.cz/~hubicka/papers/abi/node10.html)

> “On return %rax will contain the address …”

## 8. 在执行 `call` 前对齐栈

**Requirement**

普通调用在执行 `call` 前必须使 `%rsp` 按 16 字节对齐。返回地址入栈后，被调函数入口处按 16 字节对齐的是 `%rsp + 8`。栈参数有更高对齐要求时还要满足相应边界。

**Example**

```c
extern int check_stack(void);

__asm__(".text\n"
        ".globl check_stack\n"
        "check_stack:\n"
        "  subq $8, %rsp\n"
        "  call .Lprobe\n"
        "  addq $8, %rsp\n"
        "  ret\n"
        ".Lprobe:\n"
        "  leaq 8(%rsp), %rax\n"
        "  andl $15, %eax\n"
        "  ret\n");

int main(void) {
    return check_stack();
}
```

`.Lprobe` 返回调用前栈指针除以 16 的余数。若同时删掉 `subq` 和 `addq`，余数会变成 8。依赖入口对齐的函数可能在访问栈上的向量数据时触发异常。这里减 8 是因为函数尚未压栈或分配局部对象，其他栈帧需要另算调整量。

**Reference**

[System V AMD64 ABI，§3.2.2 The Stack Frame，调用前和入口处的对齐](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L481-491)

> “… 16 … byte aligned …”

## 9. 恢复被调函数改写的 `%rbx`

**Requirement**

被调函数返回时必须保持 `%rbx`、`%rbp`、`%r12` 至 `%r15` 的原值。未改写的寄存器无需额外保存。

**Example**

```c
extern int check_saved(void);

__asm__(".text\n"
        ".globl check_saved\n"
        "check_saved:\n"
        "  pushq %rbx\n"
        "  movl $7, %ebx\n"
        "  call .Lwork\n"
        "  movl %ebx, %eax\n"
        "  subl $7, %eax\n"
        "  popq %rbx\n"
        "  ret\n"
        ".Lwork:\n"
        "  pushq %rbx\n"
        "  movl $42, %ebx\n"
        "  popq %rbx\n"
        "  ret\n");

int main(void) {
    return check_saved();
}
```

`check_saved` 把跨调用仍需使用的值 7 放在 `%rbx` 中。这里用 `.Lwork` 模拟遵循相同调用约定的被调函数。若只删掉 `.Lwork` 中的保存和恢复，调用者会读到 42，程序退出码变为 35。示例选择 `pushq` 和 `popq`，编译器也可以使用栈帧中的固定槽位。

**Reference**

[System V AMD64 ABI，§3.2.1 Registers](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L425-429) · [§3.2.3 Register Usage 表，`%rbx` 行](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L688-695)

> “callee-saved register”

## 10. 不依赖红区保存跨调用数据

**Requirement**

当前 `%rsp` 下方的 128 字节红区可以存放临时数据。ABI 对信号和中断处理程序的限制不保证普通函数调用保留这片内存。跨调用仍要使用的值必须放在有保存保证的位置。

**Example**

```c
extern long keep(long x);

__asm__(".text\n"
        ".globl keep\n"
        "keep:\n"
        "  subq $8, %rsp\n"
        "  movq %rdi, (%rsp)\n"
        "  call .Lempty\n"
        "  movq (%rsp), %rax\n"
        "  addq $8, %rsp\n"
        "  ret\n"
        ".Lempty:\n"
        "  ret\n");

int main(void) {
    return keep(42) != 42;
}
```

示例把 42 写入已经分配的栈槽。若保留栈调整，只把两次访存都改为 `-8(%rsp)`，`call` 压入的返回地址就会覆盖 42。即使被调函数只有一条 `ret`，数据也已经丢失。

**Reference**

[System V AMD64 ABI，§3.2.2 The Stack Frame，red zone](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L497-504) · [同文见 AMD64 ABI Draft 0.90，The Stack Frame](https://www.ucw.cz/~hubicka/papers/abi/node10.html)

> “… not needed across function calls.”

## 11. 调用变参函数时设置 `%al`

**Requirement**

调用具有 `...` 的函数时，`%al` 必须给出本次调用使用的向量参数寄存器数的上界，取值为 0 到 8。固定参数占用的向量寄存器也要计入。

**Example**

```c
#include <stdarg.h>

int matches(int tag, ...) {
    va_list ap;
    va_start(ap, tag);
    double x = va_arg(ap, double);
    va_end(ap);
    return x == 1.5;
}

extern int send_value(void);

__asm__(".text\n"
        ".globl send_value\n"
        "send_value:\n"
        "  subq $8, %rsp\n"
        "  movl $7, %edi\n"
        "  movsd .Lvalue(%rip), %xmm0\n"
        "  movl $1, %eax\n"
        "  call matches\n"
        "  addq $8, %rsp\n"
        "  ret\n"
        ".Lvalue: .double 1.5\n");

int main(void) {
    return !send_value();
}
```

这次调用等价于 `matches(7, 1.5)`，使用了一个向量寄存器 `%xmm0`。例中写入 1，写入 2 也满足上界要求。若写入 0，被调函数可能跳过向量寄存器保存，导致 `va_arg` 读不到 1.5。写整个 `%eax` 是示例的指令选择，约束只涉及 `%al`。

**Reference**

[System V AMD64 ABI，§3.2.3 Parameter Passing，Passing 的变参规则](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L737-745) · [§3.5.7 Variable Argument Lists，The Register Save Area](https://gitlab.com/x86-psABIs/x86-64-ABI/-/blob/master/x86-64-ABI/low-level-sys-info.tex#L2150-2167)

> “… an upper bound … 0–8 inclusive.”

## 12. 局部符号不能满足其他目标文件的引用

**Requirement**

ELF 中绑定为 `STB_LOCAL` 的符号只能在定义它的目标文件内可见。若要由一个目标文件中的函数定义满足另一个目标文件的外部引用，生成的定义必须允许跨文件解析。

**Example**

将两段代码分别保存为 `answer.c` 和 `main.c`，用 `gcc answer.c main.c -o demo && ./demo` 验证。

```c
/* answer.c */
int answer(void) {
    return 42;
}
```

```c
/* main.c */
extern int answer(void);

int main(void) {
    return answer() != 42;
}
```

若将 `answer.c` 中的定义改成 `static int answer(void)`，它就具有 C 内部链接。在普通 ELF 编译中，即使保留了这个函数的本地符号，链接器也不能用它满足 `main.c` 的外部引用，最终会报告 `answer` 未定义。

**Reference**

[System V gABI，ELF Object File Format，§5.2 Symbol Binding，STB_LOCAL](https://gabi.xinuos.com/elf/05-symtab.html#symbol-binding)

> “Local symbols are not visible outside the object file containing their definition.”

## 13. 线程局部对象必须使用匹配的重定位

**Requirement**

ELF 的 `STT_TLS` 符号只能由线程局部存储专用的重定位引用。跨文件声明必须保留对象的线程局部属性，生成普通全局变量访问会破坏这一约束。

**Example**

将两段代码分别保存为 `state.c` 和 `main.c`，用 `gcc -std=c11 state.c main.c -o demo && ./demo` 验证。

```c
/* state.c */
_Thread_local int counter = 41;
```

```c
/* main.c */
extern _Thread_local int counter;

int main(void) {
    return ++counter != 42;
}
```

若只把 `main.c` 的声明改为 `extern int counter;`，编译器会按普通全局对象生成引用。该引用与 `state.c` 中的 TLS 定义不匹配，链接器可能报告 TLS 与非 TLS 引用冲突。

**Reference**

[System V gABI，ELF Object File Format，§5.3 Symbol Type，STT_TLS](https://gabi.xinuos.com/elf/05-symtab.html#symbol-type)

> “Symbols of type STT_TLS can be referenced by only special thread-local storage relocations …”

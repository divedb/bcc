/*
 * ISO/IEC 9899:2018 (C17) 语言示例。条款号均指该版本。
 * 从仓库根目录编译并运行（宿主环境）：
 * cc -std=c17 -pedantic-errors -Wall -Wextra -Werror examples/c17_features.c -o c17
 * ./c17
 *
 * 重点是第 6 章的语言构造。只使用演示所需的标准库接口。
 * 每个示例检查可移植的结果，不假定位宽、字节序或结构体布局。
 */

// 一、翻译与预处理（§6.4.9 行注释和块注释在翻译时被空格替代）

/* §6.10.1、§6.10.8.1、§6.10.5 依据预定义版本宏选择分支，#error 要求诊断。 */
#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 201710L
#error "This example requires C17 or later"
#endif

/* §6.10.2、§6.4.7 尖括号指定从实现提供的位置查找标准头。 */
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uchar.h>

/* §6.10.8.3 条件特性宏指示实现不支持的可选功能。 */
#ifndef __STDC_NO_ATOMICS__
#include <stdatomic.h>
#endif
#ifndef __STDC_NO_COMPLEX__
#include <complex.h>
#endif

/* §6.10.3 对象式宏替换记号，函数式宏在调用时替换实参。 */
#define SAMPLE_COUNT 4
#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* §6.10.3.3、§6.10.3.4 外层先展开实参，内层用 ## 拼成一个记号。 */
#define JOIN_RAW(a, b) a##b
#define JOIN(a, b) JOIN_RAW(a, b)

/* §6.7.4 _Noreturn 声明函数不会返回调用者。§7.22.4.4 exit 正常终止程序。 */
static _Noreturn void fail(const char *file, int line, const char *fn,
                           const char *expr) {
    fprintf(stderr, "%s:%d (%s): %s failed\n", file, line, fn, expr);
    exit(EXIT_FAILURE);
}

/* §5.1.1.2 反斜杠续行。§6.10.3.2 # 将未展开的实参转为字符串。
 * §6.10.8.1、§6.4.2.2 记录调用处文件、行号和所在函数名。
 * §6.8.5.2 单次 do 循环让宏可作为一条语句使用，条件只求值一次。 */
#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr))                                                        \
            fail(__FILE__, __LINE__, __func__, #expr);                      \
    } while (0)

/* §6.10.3、§6.10.3.1 可变参数宏用 __VA_ARGS__ 转发剩余实参。 */
#define REPORT(label, ...) printf(label ": " __VA_ARGS__)

/* §6.10.7 只有 # 的空指令不执行任何操作。 */
#

/* 二、类型、声明与存储 */

/* §6.7.10、§6.6 静态断言要求整数常量表达式非零。§5.2.4.2.1 每字节至少 8 位。 */
_Static_assert(CHAR_BIT >= 8, "C bytes contain at least eight bits");
_Static_assert(SAMPLE_COUNT >= 4, "need at least four samples");

/* §6.7.2.2 枚举常量具有 int 类型，省略值时从前一项递增。 */
enum kind { INTEGER = 1, REAL };

/* §6.7.2.3、§6.7.8 先声明不完整类型并取别名，指针可在类型完成前使用。 */
typedef struct sample Sample;

/* §6.7.2.1 结构体按声明顺序存放非位域成员，允许填充。 */
struct sample {
    enum kind kind;
    /* §6.7.2.1 匿名联合的成员共享存储，由 kind 标记最近写入的成员。 */
    union {
        int integer;
        double real;
    };
    /* §6.7.2.1 无符号位域限制值宽，不依赖实现选择的位排列。 */
    unsigned int valid : 1;
    unsigned int group : 3;
    /* §6.7.6.1、§6.7.3 自引用指针允许链接节点，通过它只读访问目标。 */
    const Sample *next;
};

/* §6.7.2.1 柔性数组只能作为有其他具名成员的结构体的末成员。 */
struct buffer {
    size_t length;
    int data[];
};

/* §6.2.1–§6.2.4、§6.9.2 文件作用域的 static 暂定定义具有内部链接，
 * 若翻译单元内没有其他定义，对象按静态存储期规则零初始化。 */
static unsigned visits;

/* §6.7.1、§6.2.2 extern 沿用可见的先前声明的链接属性。 */
extern unsigned visits;

/* §6.7.1、§6.2.4 _Thread_local 令每个线程拥有独立实例。 */
#ifndef __STDC_NO_THREADS__
static _Thread_local unsigned local_visits;
#endif

/* §6.7.5、§6.2.8 指定对齐要求。§6.5.3.4 _Alignof 得到类型的对齐值。 */
_Alignas(max_align_t) static unsigned char storage[sizeof(double)];
_Static_assert(_Alignof(max_align_t) >= _Alignof(double), "alignment");

/* §6.5.1.1 泛型选择按控制表达式的类型匹配，控制表达式本身不求值。 */
#define TYPE_NAME(x) _Generic((x), int: "int", double: "double", default: "other")

/* §6.2.7、§6.7.6.2 两个兼容声明形成复合类型，后一个声明补全数组长度。 */
extern const int c17_digits[];
const int c17_digits[] = {1, 7};

/* 三、词法、标量和转换 */
static void scalars(void) {
    /* §6.4.4.1、§6.7.2 进制和后缀参与决定整数常量类型。 */
    const unsigned long long total = 010ULL + 0x10UL + 10U;
    CHECK(total == 34);

    /* §6.4.4.2 十六进制浮点常量的 p 指数以 2 为底，后缀指定精度。 */
    float unit = 0x1p+0f;
    double scale = 2.0e0;
    long double wide = 3.0L;
    /* §6.3.1.8 通常算术转换使运算数具有公共实类型。 */
    CHECK(unit * scale + wide == 5.0L);

    /* §6.3.1.1、§6.3.1.2 小整数提升后相加，非零值转成 _Bool 为 1。 */
    signed char left = -2;
    short right = 3;
    _Bool present = left;
    CHECK(left + right == present);

    /* §6.3.1.3、§6.2.5 转无符号类型及无符号运算按最大值加一取模。 */
    unsigned wrap = (unsigned)-1;
    CHECK(wrap == UINT_MAX && wrap + 1U == 0U);

    /* §6.5.4、§6.3.1.4、§6.7.7 用类型名显式转换，范围内浮点转整数向零截断。 */
    CHECK((int)-3.75 == -3);

    /* §6.4.3、§6.4.4.4、§6.4.5 通用字符名、转义序列和相邻字符串拼接。 */
    const char text[] = "C" "17\n";
    const char utf8[] = u8"\u03B1";
    const char16_t utf16[] = u"C";
    const char32_t utf32[] = U"C";
    const wchar_t wide_text[] = L"C";
    CHECK(text[3] == '\n' && text[4] == '\0' && sizeof utf8 == 3);
    CHECK(utf16[0] == u'C' && utf32[0] == U'C' && wide_text[0] == L'C');

    /* §6.5.3.4 sizeof 不求值非变长类型的操作数。泛型选择同样保留计数器。 */
    int i = 0;
    CHECK(sizeof(i++) == sizeof(int));
    CHECK(strcmp(TYPE_NAME(i++), "int") == 0 && i == 0);
    CHECK(strcmp(TYPE_NAME(scale), "double") == 0);

#ifndef __STDC_NO_COMPLEX__
    /* §6.2.5、§6.3.1.7、§7.3 复数包含实部和虚部，实数参与复数运算。 */
    double _Complex z = 2.0 + 3.0 * I;
    CHECK(creal(z) == 2.0 && cimag(z) == 3.0);
#endif
}

/* 四、运算符和求值顺序 */
static void expressions(void) {
    /* §6.8.3 空语句用作循环体，所有工作都在条件和迭代表达式中完成。 */
    size_t i = 0;
    for (; i < ARRAY_COUNT(c17_digits) && c17_digits[i] != 7; ++i)
        ;
    CHECK(i == 1);

    /* §6.5.5、§6.5.6 整数除法向零截断，余数满足商余恒等式。 */
    int n = -17;
    CHECK((n / 5) * 5 + n % 5 == n && n % 5 == -2);

    /* §6.5.7、§6.5.10–§6.5.12、§6.5.16.2 用无符号移位和按位运算设置、
     * 翻转与清除标志。复合赋值只求值一次左操作数。 */
    unsigned flags = 1U << 3;
    flags |= 3U;
    flags ^= 1U;
    flags &= ~2U;
    CHECK((flags >> 3) == 1U && (flags & 7U) == 0U);

    /* §6.5.2.4、§6.5.3.1、§6.5.3.3 后缀取旧值，前缀取新值，! 做逻辑非。 */
    int k = 1;
    int old = k++;
    CHECK(old == 1 && --k == 1 && !(-k + 1));

    /* §6.5.8、§6.5.9、§6.5.13–§6.5.15 关系和相等运算产生 0 或 1。
     * && 和 || 短路，条件运算符只求值两个候选表达式中的一个。 */
    int divisor = 0;
    CHECK(divisor == 0 || n / divisor > 0);
    int quotient = divisor != 0 && n < 0 ? n / divisor : 0;
    CHECK(quotient == 0);

    /* §6.8.4.1 if 与 else 只执行一个分支。 */
    int magnitude;
    if (n < 0)
        magnitude = -n;
    else
        magnitude = n;
    CHECK(magnitude == 17);

    /* §6.5.16.1、§6.5.17 逗号左侧赋值完成后求值右侧，并取右侧结果。 */
    int result = (k = 3, k * k);
    CHECK(result == 9);
}

/* 五、函数、数组和指针 */

/* §6.7.6.3、§6.7.8 函数原型规定参数类型，函数指针可作为回调传递。 */
typedef int (*Transform)(int);
static inline int square(int value);

/* §6.7.4、§6.9.1 inline 建议内联，是否展开由实现决定。 */
static inline int square(int value) {
    /* §6.8.6.4 return 将结果转换为函数的返回类型并结束本次调用。 */
    return value * value;
}

/* §6.7.6.3 数组形参调整为指针，static 指定调用者至少提供的元素数。
 * §6.7.3.1 restrict 约束对被修改对象的访问，此处输入和输出使用独立数组。 */
static void transform(int out[restrict static SAMPLE_COUNT],
                      const int in[restrict static SAMPLE_COUNT], Transform fn) {
    /* §6.8.5.3、§6.5.2.1、§6.5.2.2 for 逐项下标访问并间接调用函数。 */
    for (size_t i = 0; i < SAMPLE_COUNT; ++i)
        out[i] = fn(in[i]);
}

/* §6.5.2.2 函数可递归调用。每次调用都拥有自己的自动对象。 */
static int sum(const int *p, size_t count) {
    /* §6.5.3.2、§6.5.6 解引用读取当前元素，指针加一移至下一个元素。 */
    return count == 0 ? 0 : *p + sum(p + 1, count - 1);
}

/* §6.7.6.3、§6.5.2.2、§7.16 省略号接收经默认实参提升的值，
 * va_arg 必须按提升后的类型读取，每次初始化都要匹配 va_end。 */
static double add_values(int count, ...) {
    va_list args;
    va_start(args, count);
    double value = 0;
    /* §6.8.5.1 while 在每次进入循环体前检查条件。 */
    while (count-- > 0)
        value += va_arg(args, double);
    va_end(args);
    return value;
}

static void arrays(void) {
    /* §6.7.9 数组指示符指定元素位置，其余元素隐式初始化为零。 */
    int values[SAMPLE_COUNT] = {[0] = 1, [2] = 3, [3] = 4};
    int squares[SAMPLE_COUNT];
    /* §6.3.2.1 数组和函数指示符在这里分别转换成首元素指针和函数指针。 */
    transform(squares, values, square);
    CHECK(sum(squares, ARRAY_COUNT(squares)) == 26);
    CHECK(add_values(2, 1.0f, 2.0) == 3.0);

    /* §6.5.6 可构造尾后指针，同一数组内的指针相减得到元素距离。 */
    const int *end = values + ARRAY_COUNT(values);
    ptrdiff_t distance = end - values;
    CHECK(distance == SAMPLE_COUNT);

    /* §6.7.6.2、§6.5.2.1 多维数组是数组的数组，行指针每次跨过一整行。 */
    int matrix[][2] = {{1, 2}, {3, 4}};
    /* §6.4.6 双字符记号 <: 和 :> 分别等价于左右方括号。 */
    CHECK(matrix<:0:><:1:> == 2);
    int (*row)[2] = matrix;
    CHECK((row + 1)[0][1] == 4);

    /* §6.3.2.3、§6.5.3.2 取对象地址后可经 void 指针往返转换。 */
    void *address = &values[2];
    int *element = address;
    CHECK(element == values + 2 && *element == 3);

    /* §6.2.6.1、§7.24.2.1 用字符数组复制对象表示，再恢复到同类型对象。 */
    double original = 7.0, restored;
    memcpy(storage, &original, sizeof original);
    memcpy(&restored, storage, sizeof restored);
    CHECK(restored == original);
}

#ifndef __STDC_NO_VLA__
/* §6.7.6.2、§6.5.3.4 变长数组的正长度在执行声明时确定，
 * sizeof 使用该次确定的长度。调用者只传入较小的正数。 */
static void variable_array(size_t count) {
    int scratch[count];
    for (size_t i = 0; i < count; ++i)
        scratch[i] = 1;
    CHECK(sizeof scratch == count * sizeof(int));
    CHECK(sum(scratch, count) == (int)count);
}
#endif

/* 六、聚合对象、控制流与资源管理 */
static void records(void) {
    /* §6.7.9、§6.5.2.5 指定成员初始化。块内复合字面量的对象具有
     * 与外围块关联的自动存储期，取址后在该块内仍可使用。 */
    Sample first = {.kind = INTEGER, .integer = 4, .valid = 1, .group = 2};
    first.next = &(Sample){.kind = REAL, .real = 1.5, .valid = 1};

    /* §6.5.16.1、§6.5.2.3 结构体赋值复制成员值，包括指针值。 */
    Sample copy = first;
    CHECK(copy.group == 2 && copy.next == first.next);

    /* §6.7.1 auto 表示自动存储期，register 提示频繁访问且禁止取址。 */
    auto double total = 0;
    register unsigned seen = 0;
    /* §6.8.5.3、§6.8.6.2 continue 跳到 for 的迭代表达式。 */
    for (const Sample *p = &copy; p != NULL; p = p->next) {
        /* §6.8.4.1、§6.5.2.3 if 依据标量真假选择语句，-> 经指针访问成员。 */
        if (!p->valid)
            continue;
        ++seen;
        /* §6.8.1、§6.8.4.2、§6.8.6.3 按整数值选择标签，break 退出 switch。 */
        switch (p->kind) {
        case INTEGER:
            total += p->integer;
            break;
        case REAL:
            total += p->real;
            break;
        default:
            CHECK(0);
        }
    }
    CHECK(seen == 2 && total == 5.5);
}

/* §6.2.4、§7.22.3.4 分配的对象从分配成功存活到释放。 */
static _Bool buffer_example(size_t count) {
    struct buffer *buf;
    /* §6.5.3.4 sizeof 不含柔性数组的额外元素。先排除分配大小溢出。 */
    if (count == 0 || count > ((size_t)-1 - sizeof *buf) / sizeof buf->data[0])
        return 0;
    buf = malloc(sizeof *buf + count * sizeof buf->data[0]);
    if (buf == NULL)
        return 0;

    /* §6.5 第 6 段 通过非字符类型左值写入无声明类型的分配存储。 */
    buf->length = count;
    for (size_t i = 0; i < buf->length; ++i)
        buf->data[i] = 1;

    /* §6.8.6.1、§6.8.1 goto 跳到同一函数的标签，共用释放路径。 */
    _Bool ok = 0;
    for (size_t i = 0; i < buf->length; ++i) {
        if (buf->data[i] != 1)
            goto cleanup;
    }
    ok = 1;
cleanup:
    /* §7.22.3.3 free 结束分配对象的生存期。 */
    free(buf);
    return ok;
}

/* 七、作用域与并发相关语义 */
static void counters(void) {
    /* §6.2.1、§6.2.4 块作用域的静态对象在多次调用间保留值。 */
    static unsigned calls;
    ++calls;
    ++visits;
    CHECK(calls == visits);

    /* §6.2.1、§6.2.3 标签、标记、成员和普通标识符属于不同名字空间。
     * 此块内的普通标识符 sample 可以与结构体标记同名。 */
    {
        struct sample sample = {.kind = INTEGER, .integer = 1};
        CHECK(sample.integer == 1);
    }

    /* §6.7.3 volatile 访问属于可观察行为，本身不提供线程同步。 */
    volatile unsigned observed = visits;
    CHECK(observed == calls);

#ifndef __STDC_NO_THREADS__
    CHECK(++local_visits == calls);
#endif
#ifndef __STDC_NO_ATOMICS__
    /* §6.7.2.4、§6.7.3 _Atomic 可作类型说明符或限定符。
     * §7.17.3、§7.17.7 原子读改写返回旧值，relaxed 仅要求原子性。 */
    static _Atomic(unsigned) count;
    _Atomic unsigned snapshot;
    /* §7.17.2.2 atomic_init 在共享之前初始化原子对象。 */
    atomic_init(&snapshot, 0U);
    unsigned before = atomic_fetch_add_explicit(&count, 1U, memory_order_relaxed);
    atomic_store(&snapshot, before + 1U);
    CHECK(atomic_load(&snapshot) == calls);
#endif
}

/* §5.1.2.2.1、§5.1.2.2.3 宿主环境从 main 开始，返回值传给终止环境。 */
int main(void) {
    /* §6.8.2、§6.8.3 复合语句可交错声明和语句。 */
    scalars();
    expressions();
    /* §6.10.3.4 宏实参先展开为 count，再拼接成 sample_count。 */
#define SUFFIX count
    const size_t JOIN(sample_, SUFFIX) = SAMPLE_COUNT;
#undef SUFFIX
    arrays();
#ifndef __STDC_NO_VLA__
    variable_array(sample_count);
#endif
    records();
    CHECK(buffer_example(sample_count));
    counters();
    counters();
    CHECK(visits == 2U);

    /* §7.21.6.3 %zu 对应 size_t，%u 对应 unsigned int。 */
    /* §6.3.2.2 显式转为 void，舍弃输出函数的返回值。 */
    (void)REPORT("C17 checks passed", "%zu samples, %u visits\n", sample_count, visits);
    return EXIT_SUCCESS;
}

/* §6.10.3.5 #undef 结束宏定义的有效范围。 */
#undef REPORT
#undef CHECK

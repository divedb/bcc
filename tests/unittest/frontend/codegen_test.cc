#include <sstream>
#include <string>

#include "bcc/codegen/module_builder.hh"
#include "bcc/ir/ir_printer.hh"
#include "bcc/ir/module.hh"
#include "bcc/ir/verifier.hh"
#include "frontend_fixture.hh"
#include "gtest/gtest.h"

namespace bcc {
namespace {

/// Lowers a source string through PP -> Parser -> Sema -> CodeGen and
/// returns the printed IR.
class CodeGenTest : public FrontendTest {
 protected:
  std::string EmitIR(std::string_view code) {
    Parse(code);
    EXPECT_EQ(NumErrors(), 0u) << "input does not sema-check";
    module_ = std::make_unique<ir::Module>();
    EXPECT_TRUE(codegen::EmitModule(*ctx_, *diags_, *module_));
    std::ostringstream os;
    ir::IRPrinter printer(os);
    printer.Print(*module_);
    return os.str();
  }

  static bool Contains(const std::string& ir, std::string_view needle) {
    return ir.find(needle) != std::string::npos;
  }

  std::unique_ptr<ir::Module> module_;
};

TEST_F(CodeGenTest, AtomicOperatorsUseSequentialConsistency) {
  const auto ir = EmitIR(R"(
    volatile _Atomic int counter;
    _Atomic(int) x;
    int f(int *p) {
      counter = *p;
      int a = ++counter;
      x ^= a;
      x *= 3;
      return counter + x;
    }
  )");
  EXPECT_TRUE(Contains(ir, "store atomic volatile i32"));
  EXPECT_TRUE(Contains(ir, "load atomic volatile i32, ptr @counter seq_cst"));
  EXPECT_TRUE(
      Contains(ir, "atomicrmw volatile add ptr @counter, i32 1 seq_cst"));
  EXPECT_TRUE(Contains(ir, "atomicrmw xor ptr @x"));
  EXPECT_TRUE(Contains(ir, "cmpxchg ptr @x"));
  EXPECT_TRUE(Contains(ir, "extractvalue { i32, i1 }"));
  EXPECT_FALSE(Contains(ir, "load i32, ptr @counter"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, AtomicExplicitOrdersAndFences) {
  const auto ir = EmitIR(R"(
    #include <stdatomic.h>
    atomic_int x;
    int f(int *expected, memory_order order) {
      atomic_store_explicit(&x, 7, memory_order_release);
      atomic_fetch_or_explicit(&x, 2, memory_order_relaxed);
      atomic_thread_fence(memory_order_acq_rel);
      atomic_signal_fence(memory_order_acquire);
      atomic_thread_fence(memory_order_relaxed);
      atomic_compare_exchange_weak_explicit(&x, expected, 9,
          memory_order_acq_rel, memory_order_acquire);
      return atomic_load_explicit(&x, memory_order_consume) +
             atomic_load_explicit(&x, order);
    }
  )");
  EXPECT_TRUE(Contains(ir, "store atomic i32 7, ptr @x release"));
  EXPECT_TRUE(Contains(ir, "atomicrmw or ptr @x, i32 2 monotonic"));
  EXPECT_TRUE(Contains(ir, "load atomic i32, ptr @x acquire"));
  EXPECT_TRUE(Contains(ir, "load atomic i32, ptr @x seq_cst"));
  EXPECT_TRUE(Contains(ir, "fence acq_rel"));
  EXPECT_TRUE(Contains(ir, R"(fence syncscope("singlethread") acquire)"));
  EXPECT_FALSE(Contains(ir, "fence monotonic"));
  EXPECT_TRUE(Contains(ir, "cmpxchg weak ptr @x"));
  EXPECT_TRUE(Contains(ir, "i32 9 acq_rel acquire"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}
TEST_F(CodeGenTest, LongDoubleConstantsAndCasts) {
  const auto ir = EmitIR(R"(
    #include <float.h>
    _Static_assert(LDBL_MANT_DIG == 64 && LDBL_DECIMAL_DIG == 21, "x87");
    _Static_assert(sizeof(long double) == 16, "storage");
    _Static_assert((unsigned long)18446744073709551615.L == ~0UL, "u64");
    long double next = 1.L + LDBL_EPSILON;
    long double largest = LDBL_MAX;
    long double smallest = LDBL_TRUE_MIN;
    long double neg = -0.0L;
    long double rounded = (double)(1.L + LDBL_EPSILON);
    int greater = 1.0000000000000000001L > 1.L;
    long double extend(float x, double y) { return x + (long double)y; }
    double narrow(long double x) { return x; }
    float narrowf(long double x) { return x; }
    int cmp(long double x) { return x > 1.0L; }
  )");
  EXPECT_TRUE(Contains(ir, "@next = global x86_fp80 0xK3FFF8000000000000001"));
  EXPECT_TRUE(
      Contains(ir, "@largest = global x86_fp80 0xK7FFEFFFFFFFFFFFFFFFF"));
  EXPECT_TRUE(
      Contains(ir, "@smallest = global x86_fp80 0xK00000000000000000001"));
  EXPECT_TRUE(Contains(ir, "@neg = global x86_fp80 0xK80000000000000000000"));
  EXPECT_TRUE(
      Contains(ir, "@rounded = global x86_fp80 0xK3FFF8000000000000000"));
  EXPECT_TRUE(Contains(ir, "@greater = global i32 1"));
  EXPECT_TRUE(Contains(ir, "fpext float"));
  EXPECT_TRUE(Contains(ir, "fpext double"));
  EXPECT_TRUE(Contains(ir, "fptrunc x86_fp80"));
  EXPECT_TRUE(Contains(ir, "fcmp ogt x86_fp80"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, VolatilePointerAndPointeeAreIndependent) {
  const auto ir = EmitIR(R"(
    volatile int *p;
    int *volatile q;
    void f(void) { *p = 11; *q = 22; }
  )");
  EXPECT_TRUE(Contains(ir, "load ptr, ptr @p"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 11, ptr"));
  EXPECT_TRUE(Contains(ir, "load volatile ptr, ptr @q"));
  EXPECT_TRUE(Contains(ir, "store i32 22, ptr"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, VolatileScalarReadsAndWrites) {
  const auto ir = EmitIR(R"(
    typedef volatile int Reg;
    Reg reg;
    void f(volatile int arg) {
      Reg local = 3;
      (void)reg;
      reg;
      reg += arg;
      ++local;
      (void)&reg;
      (void)sizeof(reg);
    }
  )");
  EXPECT_TRUE(Contains(ir, "store volatile i32 %arg, ptr %arg.addr"));
  EXPECT_TRUE(Contains(ir, "load volatile i32, ptr %arg.addr"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 3, ptr %local"));
  EXPECT_TRUE(Contains(ir, "load volatile i32, ptr %local"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 %inc, ptr %local"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 %add, ptr @reg"));
  size_t reads = 0;
  std::istringstream lines(ir);
  for (std::string line; std::getline(lines, line);) {
    if (Contains(line, "load volatile i32, ptr @reg")) ++reads;
  }
  EXPECT_EQ(reads, 3u);
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, VolatileMembersAndArrayDecay) {
  const auto ir = EmitIR(R"(
    struct S { int a[2]; unsigned bits : 3; };
    typedef int Pair[2];
    volatile Pair pair;
    void f(volatile struct S *p) {
      p->a[0]++;
      p->bits = 3;
      pair[1] = 17;
    }
  )");
  EXPECT_TRUE(Contains(ir, "load volatile i32, ptr %arrayidx"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 %inc, ptr %arrayidx"));
  EXPECT_TRUE(Contains(ir, "%bf.load = load volatile i32"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 %bf.set"));
  EXPECT_TRUE(Contains(ir, "store volatile i32 17"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, VolatileSubobjectDoesNotQualifySiblingOrTemporary) {
  const auto ir = EmitIR(R"(
    typedef volatile int Reg;
    struct Inner { Reg value; int other; };
    struct Outer { struct Inner inner; };
    int f(int x) {
      struct Outer obj = { { x, 1 } };
      obj.inner.other = 2;
      return obj.inner.value;
    }
  )");
  EXPECT_TRUE(Contains(ir, "store volatile %struct.Outer"));
  EXPECT_FALSE(Contains(ir, "store volatile i32"));
  EXPECT_TRUE(Contains(ir, "store i32 2, ptr"));
  EXPECT_TRUE(Contains(ir, "load volatile i32"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, VolatileAggregateAccesses) {
  const auto ir = EmitIR(R"(
    struct S { long a, b, c; };
    struct S plain;
    volatile struct S device;
    void take(struct S);
    void f(int x) {
      volatile struct S local = { x, 2, 3 };
      plain = device;
      device = plain;
      take(device);
    }
  )");
  EXPECT_TRUE(Contains(ir, "load %struct.S, ptr @plain"));
  EXPECT_FALSE(Contains(ir, "load volatile %struct.S, ptr @plain"));
  EXPECT_TRUE(Contains(ir, "store volatile %struct.S"));
  EXPECT_FALSE(Contains(ir, "store volatile %struct.S zeroinitializer"));
  EXPECT_TRUE(Contains(ir, "ptr %local, align 8"));
  const auto first = ir.find("load volatile %struct.S, ptr @device");
  ASSERT_NE(first, std::string::npos);
  EXPECT_NE(ir.find("load volatile %struct.S, ptr @device", first + 1),
            std::string::npos);
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, OffsetofFoldsStaticOffsetsAndScalesRuntimeIndices) {
  std::string ir = EmitIR(R"(
    #include <stddef.h>
    struct Item { char c; int x; };
    struct A { char tag; struct Item s[4]; };
    size_t n = offsetof(struct A, s[1].x) + 2;
    size_t offset(int i) { return offsetof(struct A, s[i].x); }
  )");
  EXPECT_TRUE(Contains(ir, "@n = global i64 18"));
  EXPECT_TRUE(Contains(ir, "mul i64 %idxprom, 8"));
  EXPECT_TRUE(Contains(ir, "add i64 8, %offset.index"));
  EXPECT_FALSE(Contains(ir, "ptrtoint"));
  EXPECT_FALSE(Contains(ir, "getelementptr"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, StaticAddressExpressions) {
  std::string ir = EmitIR(R"(
    int a[8];
    int *p = &a[3];
    int *q = a + 3;
    int *r = 3 + a;
    int *raw = (int *)123;
    unsigned long bits = (unsigned long)&a[1];
    struct S { char a; int b; } s;
    int *fields[] = { &s.b, &a[0] };
    int matrix[3][4];
    int *m = &matrix[1][2];
  )");
  ASSERT_EQ(NumErrors(), 0u);
  const auto* p = module_->GetGlobal("p")->GetInitializer();
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(p, module_->GetGlobal("q")->GetInitializer());
  EXPECT_EQ(p, module_->GetGlobal("r")->GetInitializer());
  EXPECT_TRUE(Contains(ir, "getelementptr (i32, ptr @a, i64 3)"));
  EXPECT_TRUE(Contains(ir, "inttoptr (i64 123 to ptr)"));
  EXPECT_TRUE(Contains(ir, "ptrtoint (ptr getelementptr (i32, ptr @a, i64 1) to i64)"));
  EXPECT_TRUE(Contains(ir, "getelementptr (%struct.S, ptr @s, i32 0, i32 2)"));
  EXPECT_TRUE(Contains(ir, "getelementptr ([4 x i32], ptr @matrix, i64 1)"));
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, ReturnConstant) {
  std::string ir = EmitIR("int main(void) { return 42; }");
  EXPECT_TRUE(Contains(ir, "define i32 @main()"));
  EXPECT_TRUE(Contains(ir, "store i32 42, ptr %retval"));
  EXPECT_TRUE(Contains(ir, "ret i32"));
}

TEST_F(CodeGenTest, ParamsBecomeAllocas) {
  std::string ir = EmitIR("int add(int a, int b) { return a + b; }");
  EXPECT_TRUE(Contains(ir, "define i32 @add(i32 %a, i32 %b)"));
  EXPECT_TRUE(Contains(ir, "%a.addr = alloca i32, align 4"));
  EXPECT_TRUE(Contains(ir, "store i32 %a, ptr %a.addr"));
  EXPECT_TRUE(Contains(ir, "add i32"));
}

TEST_F(CodeGenTest, LocalVarInit) {
  std::string ir = EmitIR("int f(void) { int x = 3; return x; }");
  EXPECT_TRUE(Contains(ir, "%x = alloca i32, align 4"));
  EXPECT_TRUE(Contains(ir, "store i32 3, ptr %x"));
  EXPECT_TRUE(Contains(ir, "load i32, ptr %x"));
}

TEST_F(CodeGenTest, IntegralCasts) {
  std::string ir = EmitIR(
      "long f(short s, unsigned char c) { return s + c; }");
  EXPECT_TRUE(Contains(ir, "sext i16"));   // short -> int
  EXPECT_TRUE(Contains(ir, "zext i8"));    // unsigned char -> int
  EXPECT_TRUE(Contains(ir, "sext i32"));   // int result -> long
}

TEST_F(CodeGenTest, FloatConversions) {
  std::string ir = EmitIR(
      "double f(int i, float g) { return i + (double)g; }");
  EXPECT_TRUE(Contains(ir, "sitofp i32"));
  EXPECT_TRUE(Contains(ir, "fpext float"));
  EXPECT_TRUE(Contains(ir, "fadd double"));
}

TEST_F(CodeGenTest, UnsignedDivision) {
  std::string ir = EmitIR(
      "unsigned f(unsigned a, unsigned b) { return a / b % 3u; }");
  EXPECT_TRUE(Contains(ir, "udiv i32"));
  EXPECT_TRUE(Contains(ir, "urem i32"));
}

TEST_F(CodeGenTest, IfElseCFG) {
  std::string ir = EmitIR(
      "int f(int x) { if (x > 0) return 1; else return 2; }");
  EXPECT_TRUE(Contains(ir, "icmp sgt i32"));
  EXPECT_TRUE(Contains(ir, "if.then:"));
  EXPECT_TRUE(Contains(ir, "if.else:"));
  EXPECT_TRUE(Contains(ir, "br i1 %cmp, label %if.then, label %if.else"));
}

TEST_F(CodeGenTest, WhileLoopCFG) {
  std::string ir = EmitIR(
      "int f(int n) { int s = 0; while (n) { s += n; n--; } return s; }");
  EXPECT_TRUE(Contains(ir, "while.cond:"));
  EXPECT_TRUE(Contains(ir, "while.body:"));
  EXPECT_TRUE(Contains(ir, "while.end:"));
}

TEST_F(CodeGenTest, ForLoopBreakContinue) {
  std::string ir = EmitIR(
      "int f(void) {"
      "  int s = 0;"
      "  for (int i = 0; i < 10; i++) {"
      "    if (i == 3) continue;"
      "    if (i == 7) break;"
      "    s += i;"
      "  }"
      "  return s;"
      "}");
  EXPECT_TRUE(Contains(ir, "for.cond:"));
  EXPECT_TRUE(Contains(ir, "for.inc:"));
  EXPECT_TRUE(Contains(ir, "for.end:"));
  EXPECT_TRUE(Contains(ir, "br label %for.inc"));  // continue
  EXPECT_TRUE(Contains(ir, "br label %for.end"));  // break
}

TEST_F(CodeGenTest, SwitchLowering) {
  std::string ir = EmitIR(
      "int f(int x) {"
      "  switch (x) {"
      "  case 1: return 10;"
      "  case 2: return 20;"
      "  default: return -1;"
      "  }"
      "}");
  EXPECT_TRUE(Contains(ir, "switch i32"));
  EXPECT_TRUE(Contains(ir, "i32 1, label %sw.bb"));
  EXPECT_TRUE(Contains(ir, "i32 2, label %sw.bb1"));
  EXPECT_TRUE(Contains(ir, "label %sw.default"));
}

TEST_F(CodeGenTest, LogicalAndProducesPhi) {
  std::string ir = EmitIR("int f(int a, int b) { return a && b; }");
  EXPECT_TRUE(Contains(ir, "land.rhs:"));
  EXPECT_TRUE(Contains(ir, "phi i1"));
  EXPECT_TRUE(Contains(ir, "[ false,"));
}

TEST_F(CodeGenTest, ConditionalProducesPhi) {
  std::string ir = EmitIR("int f(int c) { return c ? 1 : 2; }");
  EXPECT_TRUE(Contains(ir, "cond.true:"));
  EXPECT_TRUE(Contains(ir, "cond.false:"));
  EXPECT_TRUE(Contains(ir, "phi i32 [ 1,"));
}

TEST_F(CodeGenTest, PointerArithmeticIsGEP) {
  std::string ir = EmitIR(
      "int f(int *p, long n) { return *(p + n) + p[2]; }");
  EXPECT_TRUE(Contains(ir, "getelementptr inbounds i32, ptr"));
  EXPECT_TRUE(Contains(ir, "arrayidx"));
}

TEST_F(CodeGenTest, ArrayDecayAndSubscript) {
  std::string ir = EmitIR(
      "int f(void) { int a[4]; a[1] = 5; return a[1]; }");
  EXPECT_TRUE(Contains(ir, "alloca [4 x i32]"));
  EXPECT_TRUE(Contains(ir, "getelementptr inbounds i32, ptr %a, i64 1"));
}

TEST_F(CodeGenTest, StructFieldAccess) {
  std::string ir = EmitIR(
      "struct P { char c; int x; };"
      "int f(struct P *p) { p->x = 3; return p->x; }");
  EXPECT_TRUE(Contains(ir, "%struct.P = type { i8, [3 x i8], i32 }"));
  EXPECT_TRUE(
      Contains(ir, "getelementptr inbounds %struct.P, ptr %0, i32 0, i32 2"));
}

TEST_F(CodeGenTest, UnionInitializersPreserveAddressConstants) {
  const auto ir = EmitIR(R"(
    int a[4];
    int f(void);
    union U { int *p; int (*fn)(void); char *s; char bytes[16]; };
    extern union U u;
    union U *alias = &u;
    union U u = { .p = &a[2] };
    union U table[] = { { .fn = f }, { .s = "hi" } };
    union U zero = { .p = 0 };
    int read(void) {
      static int x = 7;
      static union U local = { .p = &x };
      return *local.p;
    }
  )");
  ASSERT_EQ(NumErrors(), 0u);
  EXPECT_TRUE(Contains(ir, "ptr getelementptr (i32, ptr @a, i64 2)"));
  EXPECT_TRUE(Contains(ir, "[8 x i8] zeroinitializer"));
  EXPECT_TRUE(Contains(ir, "ptr @f"));
  EXPECT_TRUE(Contains(ir, "ptr @.str"));
  EXPECT_TRUE(Contains(ir, "ptr @read.x"));
  EXPECT_TRUE(Contains(ir, "@zero = global %union.U zeroinitializer"));
  const auto* u = module_->GetGlobal("u");
  ASSERT_NE(u, nullptr);
  EXPECT_EQ(module_->GetGlobal("alias")->GetInitializer(), u);
  EXPECT_EQ(u->GetValueType()->As<ir::StructType>()->GetSize(), 16u);
  EXPECT_EQ(u->GetAlign(), 8u);
  EXPECT_TRUE(module_->GetGlobal("table")->GetValueType()->IsArray());
  EXPECT_TRUE(ir::VerifyModule(*module_).empty());
}

TEST_F(CodeGenTest, UnionIsByteBag) {
  std::string ir = EmitIR(
      "union U { int i; float f; };"
      "float f(union U *u) { u->i = 1; return u->f; }");
  EXPECT_TRUE(Contains(ir, "%union.U = type { [4 x i8] }"));
  EXPECT_TRUE(Contains(ir, "store i32 1, ptr"));
  EXPECT_TRUE(Contains(ir, "load float, ptr"));
}

TEST_F(CodeGenTest, BitFieldLoadStore) {
  std::string ir = EmitIR(
      "struct B { unsigned a : 3; int b : 5; };"
      "int f(struct B *p) { p->a = 6; return p->b; }");
  // Store: mask to 3 bits, merge into the unit.
  EXPECT_TRUE(Contains(ir, "and i32"));
  EXPECT_TRUE(Contains(ir, "or i32"));
  // Signed read: shl + ashr.
  EXPECT_TRUE(Contains(ir, "shl i32"));
  EXPECT_TRUE(Contains(ir, "ashr i32"));
}

TEST_F(CodeGenTest, StructAssignmentIsAggregateCopy) {
  std::string ir = EmitIR(
      "struct S { int a, b; };"
      "void f(struct S *d, struct S *s) { *d = *s; }");
  EXPECT_TRUE(Contains(ir, "load %struct.S, ptr"));
  EXPECT_TRUE(Contains(ir, "store %struct.S"));
}

TEST_F(CodeGenTest, GlobalsAndLinkage) {
  std::string ir = EmitIR(
      "int g = 5;"
      "static int s = 7;"
      "int t;"
      "extern int e;"
      "int use(void) { return g + s + t + e; }");
  EXPECT_TRUE(Contains(ir, "@g = global i32 5, align 4"));
  EXPECT_TRUE(Contains(ir, "@s = internal global i32 7, align 4"));
  EXPECT_TRUE(Contains(ir, "@t = global i32 0, align 4"));
  EXPECT_TRUE(Contains(ir, "@e = external global i32, align 4"));
}

TEST_F(CodeGenTest, GlobalForwardReference) {
  std::string ir = EmitIR("int x; int *p = &x; int x;");
  EXPECT_TRUE(Contains(ir, "@p = global ptr @x"));
}

TEST_F(CodeGenTest, StaticLocalNamedAfterFunction) {
  std::string ir = EmitIR(
      "int counter(void) { static int n = 3; return n++; }");
  EXPECT_TRUE(Contains(ir, "@counter.n = internal global i32 3"));
}

TEST_F(CodeGenTest, StringLiteralUniqued) {
  std::string ir = EmitIR(
      "char *f(void) { return \"hi\"; }"
      "char *g(void) { return \"hi\"; }");
  EXPECT_TRUE(Contains(
      ir, "@.str = private unnamed_addr constant [3 x i8] c\"hi\\00\""));
  // Same literal, one global.
  EXPECT_FALSE(Contains(ir, "@.str.1"));
}

TEST_F(CodeGenTest, CallsAndDeclare) {
  std::string ir = EmitIR(
      "int ext(int, double);"
      "int f(void) { return ext(1, 2.5); }");
  EXPECT_TRUE(Contains(ir, "call i32 @ext(i32 1, double"));
  EXPECT_TRUE(Contains(ir, "declare i32 @ext(i32, double)"));
}

TEST_F(CodeGenTest, VariadicCall) {
  std::string ir = EmitIR(
      "int printf(const char *, ...);"
      "int f(int x) { return printf(\"%d\", x); }");
  EXPECT_TRUE(Contains(ir, "call i32 (ptr, ...) @printf(ptr @.str"));
  EXPECT_TRUE(Contains(ir, "declare i32 @printf(ptr, ...)"));
}

TEST_F(CodeGenTest, UnusedDeclarationNotPrinted) {
  std::string ir = EmitIR(
      "int unused_fn(void);"
      "int f(void) { return 1; }");
  EXPECT_FALSE(Contains(ir, "unused_fn"));
}

TEST_F(CodeGenTest, BoolIsI8InMemory) {
  std::string ir = EmitIR(
      "_Bool f(int x) { _Bool b = x; return !b; }");
  EXPECT_TRUE(Contains(ir, "alloca i8, align 1"));
  EXPECT_TRUE(Contains(ir, "icmp ne i32"));
  EXPECT_TRUE(Contains(ir, "zext i1"));
  EXPECT_TRUE(Contains(ir, "store i8"));
}

TEST_F(CodeGenTest, AggregateInitList) {
  std::string ir = EmitIR(
      "struct S { int a, b; };"
      "int f(int x) { struct S s = {x, 2}; int a[3] = {1}; "
      "  return s.a + a[0]; }");
  // Non-constant element: zero skeleton + element store.
  EXPECT_TRUE(Contains(ir, "store %struct.S zeroinitializer"));
  // Fully constant array list: single constant store.
  EXPECT_TRUE(Contains(ir, "[ i32 1, i32 0, i32 0 ]"));
}

TEST_F(CodeGenTest, GlobalAggregateInit) {
  std::string ir = EmitIR(
      "struct S { char c; int i; };"
      "struct S gs = { 'a', 400 };"
      "int ga[4] = {1, 2};"
      "char msg[8] = \"hi\";");
  EXPECT_TRUE(Contains(
      ir, "@gs = global %struct.S { i8 97, [3 x i8] zeroinitializer, "
          "i32 400 }"));
  EXPECT_TRUE(
      Contains(ir, "@ga = global [4 x i32] [ i32 1, i32 2, i32 0, i32 0 ]"));
  EXPECT_TRUE(Contains(ir, "c\"hi\\00\\00\\00\\00\\00\\00\""));
}

TEST_F(CodeGenTest, ReturnBlockShared) {
  std::string ir = EmitIR(
      "int f(int x) { if (x) return 1; return 0; }");
  EXPECT_TRUE(Contains(ir, "return:"));
  // Both returns branch to the shared epilogue.
  size_t first = ir.find("br label %return");
  size_t last = ir.rfind("br label %return");
  EXPECT_NE(first, std::string::npos);
  EXPECT_NE(first, last);
}

TEST_F(CodeGenTest, GotoAndLabels) {
  std::string ir = EmitIR(
      "int f(int x) { if (x) goto out; x = 1; out: return x; }");
  EXPECT_TRUE(Contains(ir, "br label %out"));
  EXPECT_TRUE(Contains(ir, "out:"));
}

TEST_F(CodeGenTest, CompoundAssignPointer) {
  std::string ir = EmitIR("int *f(int *p, int n) { p += n; return p; }");
  EXPECT_TRUE(Contains(ir, "getelementptr inbounds i32, ptr"));
}

TEST_F(CodeGenTest, PointerDifference) {
  std::string ir = EmitIR("long f(int *a, int *b) { return a - b; }");
  EXPECT_TRUE(Contains(ir, "ptrtoint ptr"));
  EXPECT_TRUE(Contains(ir, "sdiv i64 %sub.ptr.sub, 4"));
}

TEST_F(CodeGenTest, VLADiagnosed) {
  Parse("void f(int n) { int a[n]; a[0] = 1; }");
  ASSERT_EQ(NumErrors(), 0u);
  ir::Module module;
  EXPECT_FALSE(codegen::EmitModule(*ctx_, *diags_, module));
  EXPECT_TRUE(HasDiag(diag::err_codegen_cannot_compile));
}

//===----------------------------------------------------------------------===//
// GNU __attribute__ phase 2: noreturn in the IR
// (TODO.md §8 first bullet: _Noreturn / __attribute__((noreturn)) →
// `noreturn` function attribute + unreachable after calls).
//===----------------------------------------------------------------------===//

TEST_F(CodeGenTest, NoReturnAttributeOnDeclaration) {
  std::string ir = EmitIR(
      "__attribute__((noreturn)) void die(void);\n"
      "int main(void) { die(); }\n");
  EXPECT_NE(ir.find("declare void @die() noreturn"), std::string::npos)
      << ir;
}

TEST_F(CodeGenTest, C11NoreturnSpecifierSamePath) {
  // The C11 _Noreturn specifier joins the GNU attribute on the same
  // FunctionDecl flag — previously dropped before codegen (TODO.md §8).
  std::string ir = EmitIR(
      "_Noreturn void die(void);\n"
      "int main(void) { die(); }\n");
  EXPECT_NE(ir.find("declare void @die() noreturn"), std::string::npos)
      << ir;
}

TEST_F(CodeGenTest, NoReturnAttributeOnDefinition) {
  std::string ir = EmitIR(
      "__attribute__((noreturn)) void die(void) { for (;;) {} }\n");
  EXPECT_NE(ir.find("define void @die() noreturn {"), std::string::npos)
      << ir;
}

TEST_F(CodeGenTest, CallToNoReturnFunctionEndsWithUnreachable) {
  std::string ir = EmitIR(
      "__attribute__((noreturn)) void die(void);\n"
      "int main(void) { die(); return 0; }\n");
  EXPECT_NE(ir.find("call void @die()\n"
                    "  unreachable"),
            std::string::npos)
      << ir;
  // The code after the noreturn call flows into a fresh dead block (the
  // builder splits blocks after terminators, same as the return path).
  EXPECT_EQ(ir.find("unreachable\n  unreachable"), std::string::npos)
      << ir;
}

TEST_F(CodeGenTest, IndirectCallUnaffectedByNoReturn) {
  // Calls through function pointers cannot be decided statically.
  std::string ir = EmitIR(
      "void die(void);\n"
      "int main(void) { void (*p)(void) = die; p(); return 0; }\n");
  EXPECT_EQ(ir.find("unreachable"), std::string::npos) << ir;
}

TEST_F(CodeGenTest, ConstantFoldingAtBuild) {
  // Step 0.4: IRBuilder folding variants — `1 + 2` never becomes an
  // `add` instruction in -O0 output (docs/llvm_comparison/opt/simplify/
  // constant-folding.md).
  std::string ir = EmitIR("int main(void) { return 1 + 2; }");
  EXPECT_EQ(ir.find("add i32"), std::string::npos) << ir;
  EXPECT_TRUE(Contains(ir, "store i32 3")) << ir;
}

TEST_F(CodeGenTest, ConstantFoldingNegation) {
  // The unary-minus codegen shape `sub 0, x` folds for constants.
  std::string ir = EmitIR("int main(void) { int x = -5; return x; }");
  EXPECT_EQ(ir.find("sub i32"), std::string::npos) << ir;
  EXPECT_TRUE(Contains(ir, "store i32 -5")) << ir;
}

TEST_F(CodeGenTest, VerifierAcceptsCodegenOutput) {
  // Step 0.3 T20: the verifier is clean on real codegen output — this is
  // the standing integration invariant for every future pass.
  std::string ir = EmitIR(
      "int abs(int x) { return x < 0 ? -x : x; }\n"
      "int sum(int n) { int s = 0; for (int i = 0; i < n; i++) s += i;"
      " return s; }\n"
      "int pick(int x) { switch (x) { case 1: return 10; case 2:"
      " return 20; default: return 0; } }\n"
      "int main(void) { int r = sum(3) + abs(-2); goto done; r = 9;"
      " done: return pick(r) + r; }\n");
  EXPECT_EQ(NumErrors(), 0u) << ir;
  auto msgs = ir::VerifyModule(*module_);
  ASSERT_TRUE(msgs.empty()) << msgs[0];
}

}  // namespace
}  // namespace bcc

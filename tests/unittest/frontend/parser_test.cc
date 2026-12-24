#include "frontend_fixture.hh"

namespace bcc {
namespace {

using ParserTest = FrontendTest;

//===----------------------------------------------------------------------===//
// Declarations and declarators.
//===----------------------------------------------------------------------===//

TEST_F(ParserTest, SimpleVariableDeclarations) {
  Parse("int x; unsigned long y; const char c; double d;");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("x"), "int");
  EXPECT_EQ(TypeOf("y"), "unsigned long");
  EXPECT_EQ(TypeOf("c"), "const char");
  EXPECT_EQ(TypeOf("d"), "double");
}

TEST_F(ParserTest, PointerDeclarators) {
  Parse("int *p; const char *s; int **pp; int *const cp;");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("p"), "int *");
  EXPECT_EQ(TypeOf("s"), "const char *");
  EXPECT_EQ(TypeOf("pp"), "int **");
  EXPECT_EQ(TypeOf("cp"), "int *const");
}

TEST_F(ParserTest, ArrayDeclarators) {
  Parse("int a[10]; char m[3][4]; int *ap[5]; int (*pa)[5];");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("a"), "int [10]");
  EXPECT_EQ(TypeOf("m"), "char [3][4]");
  EXPECT_EQ(TypeOf("ap"), "int *[5]");
  EXPECT_EQ(TypeOf("pa"), "int (*)[5]");
}

TEST_F(ParserTest, FunctionDeclarators) {
  Parse("int f(void); int g(int, char *); int (*fp)(int); "
        "int (*fpa[4])(void); long h();");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("f"), "int (void)");
  EXPECT_EQ(TypeOf("g"), "int (int, char *)");
  EXPECT_EQ(TypeOf("fp"), "int (*)(int)");
  EXPECT_EQ(TypeOf("fpa"), "int (*[4])(void)");
  EXPECT_EQ(TypeOf("h"), "long ()");
}

TEST_F(ParserTest, VariadicFunction) {
  Parse("int printf(const char *fmt, ...);");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("printf"), "int (const char *, ...)");
}

TEST_F(ParserTest, TypedefDisambiguation) {
  Parse("typedef int T; T x; int T2; T *ptr;");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("x"), "T");
  // T * y parses as a declaration (pointer declarator), not multiplication.
  EXPECT_EQ(TypeOf("ptr"), "T *");
}

TEST_F(ParserTest, TypedefNameShadowedByDeclarator) {
  // The second T is a declarator-id, not a type specifier.
  Parse("typedef int T; void f(void) { int T; T = 3; }");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, StructDefinitionAndFields) {
  Parse("struct point { int x, y; unsigned flags : 3; };");
  EXPECT_EQ(NumErrors(), 0u);
  const auto* record = FindDecl("point")->As<RecordDecl>();
  ASSERT_NE(record, nullptr);
  EXPECT_TRUE(record->IsCompleteDefinition());
  ASSERT_EQ(record->GetFields().size(), 3u);
  EXPECT_TRUE(record->GetFields()[2]->IsBitField());
  EXPECT_EQ(record->GetFields()[2]->GetBitWidth(), 3u);
}

TEST_F(ParserTest, AnonymousStructMember) {
  Parse("struct outer { struct { int inner; }; int tail; } o;"
        "int use(void) { extern struct outer o; return o.inner; }");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, EnumDefinition) {
  Parse("enum color { RED, GREEN = 5, BLUE };");
  EXPECT_EQ(NumErrors(), 0u);
  const auto* ed = FindDecl("color")->As<EnumDecl>();
  ASSERT_NE(ed, nullptr);
  ASSERT_EQ(ed->GetEnumerators().size(), 3u);
  EXPECT_EQ(ed->GetEnumerators()[0]->GetValue(), 0);
  EXPECT_EQ(ed->GetEnumerators()[1]->GetValue(), 5);
  EXPECT_EQ(ed->GetEnumerators()[2]->GetValue(), 6);
}

TEST_F(ParserTest, FunctionDefinitionWithBody) {
  Parse("int add(int a, int b) { return a + b; }");
  EXPECT_EQ(NumErrors(), 0u);
  const auto* fd = FindDecl("add")->As<FunctionDecl>();
  ASSERT_NE(fd, nullptr);
  EXPECT_TRUE(fd->IsDefined());
  ASSERT_EQ(fd->GetParams().size(), 2u);
  EXPECT_EQ(fd->GetParams()[0]->GetName(), "a");
}

TEST_F(ParserTest, StaticAssertDeclaration) {
  Parse("_Static_assert(1 + 1 == 2, \"math works\");");
  EXPECT_EQ(NumErrors(), 0u);
  Parse("_Static_assert(0, \"nope\");");
  EXPECT_TRUE(HasDiag(diag::err_static_assert_failed));
}

//===----------------------------------------------------------------------===//
// Expressions.
//===----------------------------------------------------------------------===//

TEST_F(ParserTest, PrecedenceAndAssociativity) {
  Parse("int x = 2 + 3 * 4;");
  EXPECT_EQ(NumErrors(), 0u);
  // 2 + (3 * 4): the '+' is the root.
  std::string dump = DumpAST();
  std::size_t plus = dump.find("'+'");
  std::size_t star = dump.find("'*'");
  ASSERT_NE(plus, std::string::npos);
  ASSERT_NE(star, std::string::npos);
  EXPECT_LT(plus, star);
}

TEST_F(ParserTest, AssignmentIsRightAssociative) {
  Parse("void f(void) { int a, b, c; a = b = c = 1; }");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, ConditionalOperator) {
  Parse("int x = 1 ? 2 : 3;");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, CastVsParenExpr) {
  Parse("typedef int T; int a = (T)1.5; int f(int c) { return (c) + 1; }");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_NE(DumpAST().find("CStyleCastExpr"), std::string::npos);
}

TEST_F(ParserTest, CompoundLiteral) {
  Parse("struct p { int x, y; }; struct p q = (struct p){1, 2};");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_NE(DumpAST().find("CompoundLiteralExpr"), std::string::npos);
}

TEST_F(ParserTest, SizeofForms) {
  Parse("unsigned long a = sizeof(int); unsigned long b = sizeof a;"
        "unsigned long c = sizeof(int[4]); unsigned long d = _Alignof(double);");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GenericSelection) {
  Parse("int i; int x = _Generic(i, int: 1, double: 2, default: 3);");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, StringConcatenation) {
  Parse("const char *s = \"foo\" \"bar\";");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_NE(DumpAST().find("\"foobar\""), std::string::npos);
}

TEST_F(ParserTest, ExpectedExpressionError) {
  Parse("int x = +;");
  EXPECT_TRUE(HasDiag(diag::err_expected_expression));
}

TEST_F(ParserTest, UnbalancedParenNote) {
  Parse("int x = (1 + 2;");
  EXPECT_TRUE(HasDiag(diag::err_expected_rparen));
  EXPECT_TRUE(HasDiag(diag::note_to_match_this_lparen));
}

//===----------------------------------------------------------------------===//
// Statements.
//===----------------------------------------------------------------------===//

TEST_F(ParserTest, AllStatementKinds) {
  Parse(R"(
    int f(int n) {
      int total = 0;
      if (n > 0) total++; else total--;
      while (n > 0) n--;
      do { n++; } while (n < 3);
      for (int i = 0; i < 10; i++) { if (i == 5) continue; total += i; }
      switch (n) {
        case 0: total = 1; break;
        case 1: case 2: total = 2; break;
        default: total = 3;
      }
      goto done;
    done:
      return total;
    }
  )");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, ForScopeIsolation) {
  // The loop variable of one for statement is not visible after it.
  Parse("void f(void) { for (int i = 0; i < 3; i++) {} i = 1; }");
  EXPECT_TRUE(HasDiag(diag::err_undeclared_var_use));
}

TEST_F(ParserTest, LabelAndGoto) {
  Parse("void f(void) { goto out; out: ; }");
  EXPECT_EQ(NumErrors(), 0u);
  Parse("void f(void) { goto nowhere; }");
  EXPECT_TRUE(HasDiag(diag::err_undeclared_label_use));
}

TEST_F(ParserTest, DanglingElseBindsToInnermostIf) {
  Parse("void f(int a, int b) { if (a) if (b) a = 1; else a = 2; }");
  EXPECT_EQ(NumErrors(), 0u);
  // The else belongs to the inner if: the outer IfStmt has no else.
  std::string dump = DumpAST();
  std::size_t first_if = dump.find("IfStmt");
  ASSERT_NE(first_if, std::string::npos);
  EXPECT_EQ(dump.find("IfStmt has_else", first_if), dump.find("IfStmt", first_if + 1));
}

//===----------------------------------------------------------------------===//
// Initializers.
//===----------------------------------------------------------------------===//

TEST_F(ParserTest, ArraySizeDeductionFromInitList) {
  Parse("int a[] = {1, 2, 3};");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("a"), "int [3]");
}

TEST_F(ParserTest, DesignatedArrayInit) {
  Parse("int a[] = {1, [4] = 9};");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("a"), "int [5]");
}

TEST_F(ParserTest, DesignatedFieldInit) {
  Parse("struct p { int x, y; }; struct p q = {.y = 2, .x = 1};");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, StringArrayInit) {
  Parse("char s[] = \"hi\"; char t[2] = \"hi\"; char u[10] = \"hi\";");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(TypeOf("s"), "char [3]");
}

TEST_F(ParserTest, NestedBracedInit) {
  Parse("int m[2][2] = {{1, 2}, {3, 4}}; int f[2][2] = {1, 2, 3, 4};");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, ExcessInitializerWarning) {
  Parse("int a[2] = {1, 2, 3};");
  EXPECT_TRUE(HasDiag(diag::err_excess_initializers));
}

//===----------------------------------------------------------------------===//
// GNU __attribute__ (phase 0: parse-and-ignore; docs/design/attribute.md)
//===----------------------------------------------------------------------===//
TEST_F(ParserTest, GnuAttributePostfixOnFunctionDecl) {
  // Phase 2: noreturn is consumed at declaration positions — attached to
  // the FunctionDecl (flows into the IR function attribute).
  Parse("int f(void) __attribute__((noreturn));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);
  EXPECT_EQ(TypeOf("f"), "int (void)");
}

TEST_F(ParserTest, GnuAttributeDunderSpelling) {
  Parse("int f(void) __attribute__((__noreturn__));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);  // consumed (phase 2)
}

TEST_F(ParserTest, GnuAttributeShortKeywordSpelling) {
  Parse("__attribute((packed)) struct S { char c; int i; };");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_TRUE(HasDiag(diag::warn_attribute_ignored));
}

TEST_F(ParserTest, GnuAttributeWithArguments) {
  Parse("int a __attribute__((aligned(8)));"
        "int f(const char *fmt, ...) __attribute__((format(printf, 1, 2)));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 1u);  // aligned; format is ignored silently
  EXPECT_EQ(TypeOf("a"), "int");
}

TEST_F(ParserTest, GnuAttributeEmptyListAndLeadingCommas) {
  Parse("int f(void) __attribute(());"
        "int g(void) __attribute((,,,unused));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);  // unused: consumed (phase 2)
}

TEST_F(ParserTest, GnuAttributeMultipleAndChained) {
  // Phase 2: used/unused are consumed on the declared variable.
  Parse("__attribute__((unused)) __attribute__((used)) int x;");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);
  EXPECT_EQ(TypeOf("x"), "int");
}

TEST_F(ParserTest, GnuAttributeAllGrammarPositions) {
  Parse("__attribute__((deprecated)) int g;"           // prefix, file scope
        "int __attribute__((unused)) h(int x);"         // mid: after specifiers
        "int k(int) __attribute__((pure));"             // postfix, declarator
        "struct S __attribute__((deprecated)) {"        // tag definition
        "  int x __attribute__((unused));"              // field postfix
        "};"
        "void f(void) { __attribute__((fallthrough)); }"  // statement
        );
  EXPECT_EQ(NumErrors(), 0u);
  // Only the field-position `unused` warns (not a declaration position);
  // the mid-position one is consumed by phase 2.
  EXPECT_EQ(NumWarnings(), 1u);
  EXPECT_EQ(TypeOf("g"), "int");
  EXPECT_EQ(TypeOf("k"), "int (int)");
}

TEST_F(ParserTest, GnuAttributeBlockScopePrefix) {
  Parse("void f(void) { __attribute__((unused)) int x; x = 1; }");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 1u);
}

TEST_F(ParserTest, GnuAttributeCaseFallthroughSqliteForm) {
  // The exact shape sqlite3.c feeds us: macro-carried keyword, expanded
  // after a case label onto a null statement.
  Parse("#define FALL __attribute__((fallthrough))\n"
        "void f(int x) { switch (x) { case 1: FALL; case 2: break; "
        "default: break; } }");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);  // fallthrough: ignored, analysis-only
}

TEST_F(ParserTest, GnuAttributeKeywordAsName) {
  Parse("int f(void) __attribute__((const));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);
}

TEST_F(ParserTest, GnuAttributeUnknownWarns) {
  Parse("int f(void) __attribute__((zzz));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 1u);
  EXPECT_TRUE(HasDiag(diag::warn_unknown_attribute_ignored));
}

TEST_F(ParserTest, GnuAttributeOnlyDeclaration) {
  Parse("__attribute__((zzz));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_TRUE(HasDiag(diag::warn_unknown_attribute_ignored));
}

TEST_F(ParserTest, GnuAttributeMalformedRecovers) {
  // Missing closers: diagnose, recover to ';', keep parsing the TU.
  Parse("int f(void) __attribute__((noreturn; int g;");
  EXPECT_GE(NumErrors(), 1u);
  EXPECT_EQ(TypeOf("g"), "int");
}

//===----------------------------------------------------------------------===//
// GNU __attribute__ phase 1: packed/aligned layout semantics.
// Layout assertions via _Static_assert(sizeof/offsetof) — these only pass
// when GetRecordLayout honors the attributes (docs/design/attribute.md §5).
//===----------------------------------------------------------------------===//

TEST_F(ParserTest, GnuPackedLayout) {
  Parse(R"(
    #include <stddef.h>
    struct __attribute__((packed)) P { char c; int x; };
    struct A { char c; int x __attribute__((aligned(16))); };
    _Static_assert(sizeof(struct P) == 5, "packed size");
    _Static_assert(offsetof(struct P, x) == 1, "packed offset");
    _Static_assert(offsetof(struct A, x) == 16, "aligned offset");
  )");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);
}

TEST_F(ParserTest, GnuPackedTagPositions) {
  // Both spellings and both tag positions: between keyword and tag;
  // trailing the closing brace as a specifier-only declaration.
  Parse("struct __attribute__((__packed__)) A { char c; int x; };"
        "struct B { char c; int x; } __attribute__((packed));"
        "_Static_assert(sizeof(struct A) == 5, \"A\");"
        "_Static_assert(sizeof(struct B) == 5, \"B\");");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);
}

TEST_F(ParserTest, GnuPackedTailAndUnion) {
  Parse("struct __attribute__((packed)) S { char c; int x; char t; };"
        "_Static_assert(sizeof(struct S) == 6, \"no tail padding\");"
        "union __attribute__((packed)) U { int i; char c; };"
        "_Static_assert(sizeof(union U) == 4, \"union\");");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GnuPackedNestedRecordMisaligns) {
  // A packed inner record has alignment 1, so `in` sits at offset 1 and
  // Out stays 5 bytes (with In's natural 4-align it would be 8).
  Parse("struct __attribute__((packed)) In { int x; };"
        "struct Out { char c; struct In in; };"
        "_Static_assert(sizeof(struct Out) == 5, \"nested\");");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GnuAlignedFieldLayout) {
  // x aligned(8) → x at 8, size 12 rounds to 16 (natural would be 8).
  Parse("struct S { char c; int x __attribute__((aligned(8))); };"
        "_Static_assert(sizeof(struct S) == 16, \"size rounds to align\");");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GnuAlignedRecordLayout) {
  Parse("struct __attribute__((aligned(16))) S { char c; };"
        "_Static_assert(sizeof(struct S) == 16, \"record aligned\");");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GnuPackedAlignedInteraction) {
  // aligned raises inside packed (Clang: PackedFieldAlign = max(1, N)):
  // x at 4 → 8 bytes (x at 1 would give 5).
  Parse("struct __attribute__((packed)) S {"
        "  char c; int x __attribute__((aligned(4)));"
        "};"
        "_Static_assert(sizeof(struct S) == 8, \"size\");");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GnuAlignedWithoutArgument) {
  // `__attribute__((aligned))` = __BIGGEST_ALIGNMENT__ = 16 on x86-64:
  // x at 16 → 20 rounds to 32.
  Parse("struct S { char c; int x __attribute__((aligned)); };"
        "_Static_assert(sizeof(struct S) == 32, \"default 16\");");
  EXPECT_EQ(NumErrors(), 0u);
}

TEST_F(ParserTest, GnuAlignedNonPowerOfTwoRejected) {
  Parse("struct S { char c; int x __attribute__((aligned(3))); };");
  EXPECT_TRUE(HasDiag(diag::err_alignment_not_power_of_two));
  EXPECT_GE(NumErrors(), 1u);
}

TEST_F(ParserTest, GnuPackedBitFieldRejected) {
  Parse("struct __attribute__((packed)) S { int x : 3; };");
  EXPECT_TRUE(HasDiag(diag::err_codegen_cannot_compile));
  EXPECT_GE(NumErrors(), 1u);
}

TEST_F(ParserTest, GnuPackedBitFieldTrailingPositionRejected) {
  Parse("struct S { int x : 3; } __attribute__((packed));");
  EXPECT_TRUE(HasDiag(diag::err_codegen_cannot_compile));
}

TEST_F(ParserTest, GnuPackedOnVariablesStillWarns) {
  // Not a layout position: packed on a declaration is not implemented.
  Parse("__attribute__((packed)) int x;");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_TRUE(HasDiag(diag::warn_attribute_ignored));
}

//===----------------------------------------------------------------------===//
// GNU __attribute__ phase 2: noreturn / used / unused declaration
// semantics (docs/design/attribute.md).
//===----------------------------------------------------------------------===//

TEST_F(ParserTest, GnuNoReturnOnVariableWarns) {
  // noreturn does not apply to variables (clang warns too).
  Parse("int x __attribute__((noreturn));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 1u);
  EXPECT_TRUE(HasDiag(diag::warn_attribute_ignored));
}

TEST_F(ParserTest, GnuUsedUnusedOnVariablesConsumed) {
  Parse("int a __attribute__((used));"
        "int b __attribute__((unused));"
        "__attribute__((used)) int c;");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_EQ(NumWarnings(), 0u);
}

TEST_F(ParserTest, GnuDeclAttrsOnAttributeOnlyDeclarationWarn) {
  Parse("__attribute__((noreturn));");
  EXPECT_EQ(NumErrors(), 0u);
  EXPECT_TRUE(HasDiag(diag::warn_attribute_ignored));
}

TEST_F(ParserTest, GnuNoReturnInStatementPositionStillWarns) {
  // Statement position is not a declaration position: noreturn there has
  // no declared entity to attach to.
  Parse("void f(void) { __attribute__((noreturn)); }");
  EXPECT_TRUE(HasDiag(diag::warn_attribute_ignored));
}

}  // namespace
}  // namespace bcc

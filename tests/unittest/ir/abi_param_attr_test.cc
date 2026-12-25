// Proof-of-bug tests: the bcc IR has no ABI parameter attributes.
//
// The x86-64 SysV psABI is a contract between independently compiled
// functions: the *caller* must extend small integer arguments to 32 bits,
// and aggregates are passed/returned in packed eightbyte registers (or
// through memory, via byval/sret, once they no longer fit). LLVM models
// this with parameter/return attributes and frontend-side coercion.
//
// Which of those shows up where (x86-64, verified against clang-18 and
// clang-24 on this host — note that plain `int`/`long`/pointer/float
// parameters NEVER carry an attribute, which is why a quick
// `clang -S -emit-llvm` of an int-taking function shows none):
//
//   * `signext`/`zeroext` attach only to sub-register-width integers
//     (i8/i16/i1). clang-18: `define i32 @negate(i8 noundef signext %0)`.
//     LLVM 24 STOPPED emitting them on x86 and its callees self-extend
//     (`movsbl %dil,%eax`), while LLVM <= 18 callees RELY on the caller
//     extending (`movl %edi,%eax; negl %eax` — no movsbl).
//   * Aggregates <= 16 bytes never appear as parameters at all: clang
//     COERCES `{int,int}` to a bare `i64` (and `{i64,i64}` to two
//     scalars) — a frontend type rewrite, not an attribute.
//   * `byval`/`sret` appear only for MEMORY-class aggregates (> 16 bytes
//     on x86-64): `@sum(ptr byval(%struct.Big) align 8 %0)` and
//     `@mk(ptr noalias sret(%struct.Big) %agg.result, ...)`.
//
// bcc's IR carries bare types only: `FunctionType`
// (include/bcc/ir/type.hh) and `CallInst` (include/bcc/ir/instruction.hh)
// have no attribute slots, and `CodeGenFunction::EmitCallRaw`
// (src/codegen/codegen_expr.cc) passes aggregates as first-class struct
// values. The tests below prove the consequences on two levels:
//
//  * IR-text tests (toolchain-free): `i8`/`i16` parameters must be printed
//    with `signext`/`zeroext`. They fail today — emitted signatures are
//    `define i32 @negate(i8 %c)` and `define i32 @half(i16 %u)`.
//
//  * Interop tests: a callee compiled with an external compiler at -O2
//    (code that has every right to rely on the psABI) is linked against
//    a caller lowered by bcc itself, then run. The mismatches observed
//    today, all deterministic on x86-64:
//
//      {int,int} by value    caller: rdi=x, rsi=y      callee: `shr $0x20,%rdi`
//                          (LLVM splits the first-class {i32,i32} into two
//                          scalar registers; the psABI packs it into ONE
//                          INTEGER eightbyte, rdi)
//      {int,int,int} by val  caller: rdi=x, rsi=y, rdx=z  callee reads z from
//                          rsi (its second eightbyte) — gets y
//      {int,int} return      caller: x from eax, y from edx  callee: packs
//                          both into rax only (`shl/or`) — edx is garbage
//      signed char arg       bcc's caller zero-extends (`movzbl (%rax),%edi`)
//                          where an LLVM <= 18 callee (compiled with
//                          `signext`) expects sign-extension — visible only
//                          against legacy-LLVM objects, so that test probes
//                          the available clang and skips on >= 24
//      {long,long} by value  matches — by accident, kept as a control that
//                          must stay green once real ABI lowering lands
//
// Toolchain-dependent execution tests follow the ir.md §4 methodology
// (differential testing against the host compiler). The LLVM side needs a
// clang recent enough to assemble bcc's opaque-pointer IR text: plain
// `clang` on PATH plus any `clang-15`...`clang-25` are auto-discovered, and
// BCC_TEST_LLVM_CLANG overrides (e.g. pointing at a locally built LLVM).
// BCC_TEST_C_COMPILER overrides the system compiler for the callee and
// the link step. Without usable tools the execution tests skip.

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "../frontend/frontend_fixture.hh"

#include "bcc/codegen/module_builder.hh"
#include "bcc/ir/ir_printer.hh"
#include "bcc/ir/module.hh"
#include "gtest/gtest.h"

namespace bcc {
namespace {

/// Searches PATH for the first executable among `names`, honoring an
/// absolute-path override from `env_var`. An explicitly configured but
/// unusable path is an error, not a silent fallback: "" is returned.
std::string FindTool(const char* env_var,
                     const std::vector<std::string>& names) {
  if (const char* from_env = std::getenv(env_var)) {
    if (from_env[0] != '\0') {
      return access(from_env, X_OK) == 0 ? std::string(from_env)
                                         : std::string();
    }
    return std::string();
  }
  const char* path_list = std::getenv("PATH");
  const std::string path = path_list ? path_list : "";
  for (const std::string& name : names) {
    size_t start = 0;
    while (start <= path.size()) {
      size_t end = path.find(':', start);
      if (end == std::string::npos) end = path.size();
      const std::string dir = path.substr(start, end - start);
      if (!dir.empty()) {
        const std::string candidate = dir + "/" + name;
        if (access(candidate.c_str(), X_OK) == 0) return candidate;
      }
      start = end + 1;
    }
  }
  return std::string();
}

/// `clang`, then `clang-25` down to `clang-15` (bcc's IR text needs an
/// LLVM with opaque pointers).
std::vector<std::string> ClangCandidates() {
  std::vector<std::string> names{"clang"};
  for (int v = 25; v >= 15; --v) {
    names.push_back("clang-" + std::to_string(v));
  }
  return names;
}

class AbiParamAttrTest : public FrontendTest {
 protected:
  void SetUp() override {
    llvm_clang_ = FindTool("BCC_TEST_LLVM_CLANG", ClangCandidates());
    system_cc_ = FindTool("BCC_TEST_C_COMPILER", {"cc", "gcc", "clang"});
    tmp_dir_ = MakeTempDir();
  }

  void TearDown() override {
    if (!tmp_dir_.empty()) {
      if (HasFailure()) {
        std::cout << "[abi test] artifacts kept for inspection: "
                  << tmp_dir_.string() << "\n";
      } else {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir_, ec);
      }
    }
  }

  /// Lowers `code` through PP -> Parser -> Sema -> CodeGen and returns the
  /// printed IR (kept in last_ir_ for failure messages).
  std::string EmitIRText(std::string_view code) {
    Parse(code);
    EXPECT_EQ(NumErrors(), 0u) << "test input does not sema-check";
    ir::Module module;
    EXPECT_TRUE(codegen::EmitModule(*ctx_, *diags_, module));
    std::ostringstream os;
    ir::IRPrinter printer(os);
    printer.Print(module);
    last_ir_ = os.str();
    return last_ir_;
  }

  /// Compiles callee_src with `callee_cc` (the system C compiler by
  /// default) at -O2, lowers caller_src with bcc, links both, runs the
  /// program, and returns its exit code (0 iff the interop observed the
  /// psABI). -1/-2 mean the infrastructure failed / the program crashed
  /// (already reported).
  int RunInterop(std::string_view caller_src, std::string_view callee_src,
                 const std::string& callee_cc = std::string()) {
    const std::string cc = callee_cc.empty() ? system_cc_ : callee_cc;
    const std::string ir = EmitIRText(caller_src);
    if (diags_->NumErrors() != 0) return -1;

    WriteFile("callee.c", callee_src);
    WriteFile("caller.ll", ir);

    auto step = [&](const char* what, const std::string& cmd) {
      std::string err;
      const int rc = Run(cmd, &err);
      if (rc != 0) {
        ADD_FAILURE() << what << " (rc=" << rc << "):\n$ " << cmd << "\n"
                      << err;
      }
      return rc == 0;
    };
    if (!step("callee compiler failed",  //
              cc + " -O2 -c " + Path("callee.c") + " -o " +
                  Path("callee.o"))) {
      return -1;
    }
    if (!step("LLVM clang rejected bcc's IR",  //
              llvm_clang_ + " -w -c " + Path("caller.ll") + " -o " +
                  Path("caller.o"))) {
      return -1;
    }
    if (!step("link failed",  //
              system_cc_ + " " + Path("callee.o") + " " + Path("caller.o") +
                  " -o " + Path("prog"))) {
      return -1;
    }
    return Run(Path("prog"));
  }

  std::string llvm_clang_;
  std::string system_cc_;
  std::filesystem::path tmp_dir_;
  std::string last_ir_;

 protected:
  /// True if the available LLVM clang still lowers small-int parameters
  /// via the `signext` attribute (LLVM <= 18 on x86). Callees it compiles
  /// then RELY on the caller extending the argument (`movl %edi,%eax`,
  /// no movsbl), which is the situation bcc's extension-less calls get
  /// wrong. LLVM >= 24 dropped the attribute; its callees self-extend
  /// (`movsbl %dil,%eax`), hiding the gap.
  bool ClangReliesOnSignext() {
    if (llvm_clang_.empty()) return false;
    WriteFile("probe.c", "int probe(signed char c) { return c; }\n");
    if (Run(llvm_clang_ + " -S -emit-llvm -O1 -o " + Path("probe.ll") + " " +
            Path("probe.c")) != 0) {
      return false;
    }
    return ReadFile(Path("probe.ll")).find("signext") != std::string::npos;
  }

 private:
  static std::filesystem::path MakeTempDir() {
    const char* base_env = std::getenv("BCC_TEST_TMPDIR");
    const std::string base =
        (base_env && base_env[0] != '\0') ? base_env : "/tmp";
    std::string tmpl = base + "/bcc_abi_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const char* dir = mkdtemp(buf.data());
    return dir != nullptr ? std::filesystem::path(dir)
                          : std::filesystem::path();
  }

  std::string Path(const char* name) const {
    return (tmp_dir_ / name).string();
  }

  void WriteFile(const char* name, std::string_view contents) const {
    std::ofstream out(tmp_dir_ / name, std::ios::binary);
    out.write(contents.data(),
              static_cast<std::streamsize>(contents.size()));
  }

  static std::string ReadFile(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
  }

  /// Runs `cmd` with stderr captured; returns WEXITSTATUS, -1 if the shell
  /// failed, -2 if the command died from a signal.
  int Run(const std::string& cmd, std::string* stderr_out = nullptr) {
    const std::string err_file = Path("stderr.txt");
    const int raw = std::system((cmd + " 2>" + err_file).c_str());
    if (stderr_out != nullptr) *stderr_out = ReadFile(err_file);
    if (raw == -1) return -1;
    if (!WIFEXITED(raw)) return -2;
    return WEXITSTATUS(raw);
  }
};

/// Toolchain gate for the interop tests below. Must be invoked from the
/// TEST body itself: without exceptions, GTEST_SKIP() is a `return`, which
/// then needs to exit the test, not a helper function.
#define BCC_REQUIRE_INTEROP_TOOLS()                                      \
  do {                                                                   \
    if (llvm_clang_.empty()) {                                           \
      GTEST_SKIP() << "no LLVM clang able to assemble bcc IR found; "    \
                      "set BCC_TEST_LLVM_CLANG (e.g. "                   \
                      "/home/gc/llvm-project/build/bin/clang)";          \
    }                                                                    \
    if (system_cc_.empty()) {                                            \
      GTEST_SKIP() << "no system C compiler found; set "                 \
                      "BCC_TEST_C_COMPILER";                             \
    }                                                                    \
  } while (0)

//===----------------------------------------------------------------------===//
// IR-text level: parameters carry no extension attributes
//===----------------------------------------------------------------------===//

TEST_F(AbiParamAttrTest, SignedSmallIntParamCarriesSignext) {
  // clang <= 18 emits `define i32 @negate(i8 noundef signext %0)` and its
  // callees then rely on the caller having extended the argument
  // (`movl %edi,%eax; negl` — no movsbl). LLVM 24 dropped signext/zeroext
  // on x86 and self-extends instead, so gcc and modern-clang callees
  // tolerate a raw i8 — but objects compiled by older LLVM still require
  // it, and the *callee cannot know* which kind of caller will link
  // against it. Emitting `signext` is the LLVM-native way to make
  // whatever assembles bcc's IR insert the extension. bcc prints the
  // bare type today: FunctionType/CallInst have no attribute slots.
  const std::string ir = EmitIRText(
      "int negate(signed char c) { return -(int)c; }\n"
      "int main(void) { return negate(-56); }\n");
  EXPECT_NE(std::string::npos, ir.find("define i32 @negate(i8 signext %c)"))
      << "parameter emitted without `signext`:\n" << ir;
}

TEST_F(AbiParamAttrTest, UnsignedSmallIntParamCarriesZeroext) {
  // Same contract for unsigned: LLVM's attribute-free default happens to
  // zero-extend (`movzwl`/`movzbl`), so the runtime effect matches by
  // accident — the explicit `zeroext` is the documented contract, and
  // clang <= 18 still emits `define i32 @half(i16 noundef zeroext %0)`.
  const std::string ir = EmitIRText(
      "int half(unsigned short u) { return u; }\n"
      "int main(void) { return half(1); }\n");
  EXPECT_NE(std::string::npos, ir.find("define i32 @half(i16 zeroext %u)"))
      << "parameter emitted without `zeroext`:\n" << ir;
}

//===----------------------------------------------------------------------===//
// Interop level: bcc-lowered caller vs. system-compiler callee
//===----------------------------------------------------------------------===//

TEST_F(AbiParamAttrTest, AtomicOperationsMatchSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();
  const auto caller = R"(
    #include <stdatomic.h>
    atomic_int x = ATOMIC_VAR_INIT(2);
    atomic_flag flag = ATOMIC_FLAG_INIT;
    int a[5];
    _Atomic(int *) p = a;
    _Atomic double d = 1.5;
    int check(void);
    int calls;
    int rhs(void) { ++calls; return 3; }
    int main(void) {
      atomic_uint local;
      atomic_init(&local, 1);
      if (!atomic_is_lock_free(&local) || atomic_fetch_sub(&local, 1) != 1) return 1;
      if (x++ != 2 || (x += 2) != 5 || (x *= rhs()) != 15 || calls != 1) return 2;
      int expected = 13;
      if (atomic_compare_exchange_strong(&x, &expected, 77) || expected != 15) return 3;
      if (!atomic_compare_exchange_strong(&x, &expected, 77) || expected != 15) return 4;
      if (atomic_exchange(&x, 12) != 77 || atomic_fetch_add(&x, 1) != 12) return 5;
      if (atomic_flag_test_and_set(&flag) || !atomic_flag_test_and_set(&flag)) return 6;
      atomic_flag_clear_explicit(&flag, memory_order_release);
      if (atomic_fetch_add(&p, 2) != a || ++p != a + 3) return 7;
      d *= 2;
      if (atomic_exchange(&d, 4.5) != 3.0) return 8;
      return check();
    }
  )";
  const auto callee = R"(
    #include <stdatomic.h>
    extern atomic_int x;
    extern atomic_flag flag;
    extern int a[5];
    extern _Atomic(int *) p;
    extern _Atomic double d;
    int check(void) {
      return x != 13 || atomic_flag_test_and_set(&flag) || p != a + 3 || d != 4.5;
    }
  )";
  EXPECT_EQ(RunInterop(caller, callee), 0) << last_ir_;
}
TEST_F(AbiParamAttrTest, LongDoubleLayoutAndCallsMatchSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();
  const std::string types = R"(
    struct Box { long double value; };
    struct Row { char tag; long double value; int end; };
    union U { long double x; int i; };
  )";
  const auto caller = types + R"(
    long double values[2] = { 1.0000000000000000001L, 0x1p4000L };
    struct Row row = { 3, 0x1p-4000L, 5 };
    union U u = { .x = 1.5L };
    long double bump(long double x) { return x + 0x1p-63L; }
    struct Box relay(struct Box b) { return b; }
    union U echo(union U v) { return v; }
    struct Box get(struct Box b);
    int check(int n, ...);
    int main(void) {
      struct Box b = { values[0] };
      struct Box result = get(b);
      return result.value != 0x1.0000000000000002p0L || check(1, values[1]);
    }
  )";
  const auto callee = types + R"(
    #include <stdarg.h>
    extern long double values[2];
    extern struct Row row;
    extern union U u;
    long double bump(long double x);
    struct Box relay(struct Box b);
    union U echo(union U v);
    struct Box get(struct Box b) { return relay(b); }
    int check(int n, ...) {
      va_list ap;
      va_start(ap, n);
      long double z = va_arg(ap, long double);
      va_end(ap);
      return values[0] != 1.L + 0x1p-63L || values[1] != 0x1p4000L ||
             z != values[1] || row.tag != 3 || row.value != 0x1p-4000L ||
             row.end != 5 || u.x != 1.5L || echo(u).x != 1.5L ||
             bump(1.L) != values[0];
    }
  )";
  EXPECT_EQ(RunInterop(caller, callee), 0) << last_ir_;
}

TEST_F(AbiParamAttrTest, UnionRelocationsMatchSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();
  const std::string types = R"(
    union U { int *p; int i; char bytes[16]; };
    struct S { char tag; union U items[3]; int end; };
  )";
  const auto caller = types + R"(
    extern int data[4];
    struct S s = { 1, { { .p = &data[2] }, { .i = 42 }, { .p = 0 } }, 7 };
    int check(void);
    int main(void) {
      static int x = 19;
      static union U local = { .p = &x };
      return *local.p != 19 || *s.items[0].p != 33 || check();
    }
  )";
  const auto callee = types + R"(
    int data[4] = { 11, 22, 33, 44 };
    extern struct S s;
    int check(void) {
      return s.tag != 1 || s.items[0].p != &data[2] ||
             s.items[1].i != 42 || s.items[2].p != 0 || s.end != 7;
    }
  )";
  EXPECT_EQ(RunInterop(caller, callee), 0) << last_ir_;
}

TEST_F(AbiParamAttrTest, EightByteStructArgMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // gcc -O2 lowers `take_y` to `shr $0x20,%rdi`: the psABI gives an 8-byte
  // {int,int} ONE INTEGER register with y in its high half. bcc emits
  //   %1 = load %struct.P, ptr %agg.tmp
  //   %call = call i32 @take_y(%struct.P %1)
  // and LLVM, seeing a first-class {i32,i32} with no byval/coercion,
  // splits it into TWO arguments: rdi=x, rsi=y. The callee reads the high
  // half of rdi (zero, the caller 32-bit-moved only x into it) and
  // returns 0 instead of 2.
  const char* callee = R"SRC(
struct P { int x, y; };
int take_y(struct P p) { return p.y; }
)SRC";
  const char* caller = R"SRC(
struct P { int x, y; };
int take_y(struct P);
int main(void) {
  struct P p;
  p.x = 1;
  p.y = 2;
  return take_y(p) == 2 ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "8-byte {int,int} was passed in two registers instead of one "
         "packed INTEGER register; take_y returned 0 instead of 2.\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, TwelveByteStructArgMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // {int,int,int} spans two INTEGER eightbytes: rdi={x,y}, rsi={z,pad}.
  // bcc's element-wise split uses THREE registers (rdi=x, rsi=y, rdx=z),
  // so the callee's z (low half of its rsi) picks up the caller's y.
  // take_z({1,2,3}) returns 2 instead of 3.
  const char* callee = R"SRC(
struct R { int x, y, z; };
int take_z(struct R r) { return r.z; }
)SRC";
  const char* caller = R"SRC(
struct R { int x, y, z; };
int take_z(struct R);
int main(void) {
  struct R r;
  r.x = 1;
  r.y = 2;
  r.z = 3;
  return take_z(r) == 3 ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "12-byte {int,int,int} was passed in three registers instead of "
         "two packed eightbytes; take_z returned 2 instead of 3.\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, EightByteStructReturnMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // gcc -O2 returns {int,int} packed in rax alone (`shl $0x20,%rsi;
  // or %rsi,%rax`). bcc emits `call %struct.P @make(...)` and LLVM
  // assigns the first-class {i32,i32} result to TWO registers — the
  // caller reads y from edx, which the callee never wrote.
  const char* callee = R"SRC(
struct P { int x, y; };
struct P make(int x, int y) {
  struct P p;
  p.x = x;
  p.y = y;
  return p;
}
)SRC";
  const char* caller = R"SRC(
struct P { int x, y; };
struct P make(int, int);
int main(void) {
  struct P p = make(1, 2);
  return p.y == 2 ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "8-byte {int,int} was returned across two registers instead of "
         "one packed rax; make(1,2).y was read from a register the callee "
         "never wrote.\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, SignedCharArgMatchesLegacyLlvmCallee) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // Only meaningful against a clang whose callees still rely on
  // caller-side extension (LLVM <= 18 on x86); auto-skipped on newer
  // clangs, whose callees self-extend and thus tolerate bcc's raw i8.
  // clang-18 -O2 compiles this callee to `movl %edi,%eax; negl %eax`
  // (no movsbl — it trusts `signext`), while bcc's caller zero-extends
  // its i8 argument: `movzbl (%rax),%edi`. negate(-56) is then computed
  // as -200 instead of 56, deterministically.
  if (!ClangReliesOnSignext()) {
    GTEST_SKIP() << "available LLVM clang is >= 24-style (no signext; "
                    "callees self-extend); no legacy callee to test";
  }

  const char* callee = R"SRC(
int negate(signed char c) { return -(int)c; }
)SRC";
  const char* caller = R"SRC(
int negate(signed char);
signed char g = -56;
int main(void) { return negate(g) == 56 ? 0 : 1; }
)SRC";

  EXPECT_EQ(RunInterop(caller, callee, /*callee_cc=*/llvm_clang_), 0)
      << "bcc's caller zero-extended the i8 argument (movzbl) where the "
         "clang-18 callee, trusting `signext`, used the full 32-bit "
         "register: negate(g) computed -200 instead of 56.\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, SixteenByteStructArgMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // Control (green today — by accident): {i64,i64} is two INTEGER
  // eightbytes in the psABI, and LLVM's element-wise split of the
  // first-class {i64,i64} produces exactly the same two registers.
  // When byval/coercion-style ABI lowering is added, this must STILL
  // pass; it is the guard against over-correcting the 8/12-byte cases.
  const char* callee = R"SRC(
struct Q { long a, b; };
long take_b(struct Q q) { return q.b; }
)SRC";
  const char* caller = R"SRC(
struct Q { long a, b; };
long take_b(struct Q);
int main(void) {
  struct Q q;
  q.a = 10;
  q.b = 20;
  return take_b(q) == 20 ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0) << last_ir_;
}

TEST_F(AbiParamAttrTest, LargeStructByValAndSRetMatchSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // 24 bytes = three eightbytes = MEMORY class (psABI §3.2.3 post-merger
  // cleanup): the parameter must be `ptr byval(%struct.Big) align 8` (the
  // hidden copy is made from the call site) and the return must go
  // through the hidden first `ptr sret(%struct.Big)` parameter (psABI
  // "Returning of Values"). gcc/clang callees read the argument from the
  // stack and write the result through RDI — both now match.
  const char* callee = R"SRC(
struct Big { long a, b, c; };
long big_sum(struct Big b) { return b.a + b.b + b.c; }
struct Big big_scale(struct Big b, long k) {
  b.a *= k;
  b.b *= k;
  b.c *= k;
  return b;
}
)SRC";
  const char* caller = R"SRC(
struct Big { long a, b, c; };
long big_sum(struct Big);
struct Big big_scale(struct Big, long);
int main(void) {
  struct Big b;
  b.a = 1;
  b.b = 2;
  b.c = 3;
  if (big_sum(b) != 6) return 1;
  struct Big s = big_scale(b, 10);
  return (s.a == 10 && s.b == 20 && s.c == 30) ? 0 : 2;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "24-byte struct must be passed byval and returned sret.\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, MixedIntegerSseStructArgMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // {long, float} spans an INTEGER and an SSE eightbyte: the psABI puts
  // the first in rdi and the second in xmm0. The coercion is
  // (i64, float) — INTEGER dominates within an eightbyte, but distinct
  // eightbytes keep their own classes.
  const char* callee = R"SRC(
struct LF { long a; float b; };
float take_lf(struct LF s) { return s.b - 1.0f; }
)SRC";
  const char* caller = R"SRC(
struct LF { long a; float b; };
float take_lf(struct LF);
int main(void) {
  struct LF s;
  s.a = 7;
  s.b = 3.5f;
  return take_lf(s) == 2.5f ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "mixed INTEGER/SSE eightbytes must coerce to (i64, float).\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, PackedStructLayoutInIR) {
  // Byte-exact IR evidence (always runs, no interop tools needed): the
  // packed record prints as <{ i8, i32 }> — consecutive field offsets, so
  // GEP index 1 addresses byte offset 1 — and the argument is byval
  // (MEMORY class per docs/abi/README.md §5).
  std::string ir = EmitIRText(R"SRC(
struct __attribute__((packed)) Packet { unsigned char tag; unsigned value; };
unsigned read_value(struct Packet p) { return p.value; }
)SRC");
  EXPECT_NE(ir.find("%struct.Packet = type <{ i8, i32 }>"), std::string::npos)
      << last_ir_;
  EXPECT_NE(ir.find("byval"), std::string::npos) << last_ir_;
  // The unaligned int member is loaded with an honest align 1 (packed:
  // its offset does not guarantee natural alignment).
  EXPECT_NE(ir.find("load i32, ptr %value, align 1"), std::string::npos)
      << last_ir_;
}

TEST_F(AbiParamAttrTest, PackedStructArgMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // docs/abi/README.md §5: a packed 5-byte aggregate puts the int at
  // offset 1 — an unaligned field — so the psABI gives the whole object
  // class MEMORY and it travels on the stack. The bcc-lowered caller must
  // place the copy exactly where a gcc-compiled callee reads it (before
  // phase 1 the classifier coerced it into a register piece and the
  // callee read garbage).
  const char* callee = R"SRC(
struct __attribute__((packed)) Packet { unsigned char tag; unsigned value; };
unsigned read_value(struct Packet p) { return p.value; }
)SRC";
  const char* caller = R"SRC(
struct __attribute__((packed)) Packet { unsigned char tag; unsigned value; };
unsigned read_value(struct Packet);
int main(void) {
  struct Packet p;
  p.tag = 1;
  p.value = 42;
  return read_value(p) == 42 ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "packed 5-byte struct must be passed as a MEMORY (stack) argument.\n"
      << last_ir_;
}

TEST_F(AbiParamAttrTest, PackedStructReturnMatchesSystemCompiler) {
  BCC_REQUIRE_INTEROP_TOOLS();

  // Same rule on the return side: MEMORY class → hidden sret pointer,
  // not a register piece.
  const char* callee = R"SRC(
struct __attribute__((packed)) Packet { unsigned char tag; unsigned value; };
struct Packet make_packet(unsigned char tag, unsigned value) {
  struct Packet p;
  p.tag = tag;
  p.value = value;
  return p;
}
)SRC";
  const char* caller = R"SRC(
struct __attribute__((packed)) Packet { unsigned char tag; unsigned value; };
struct Packet make_packet(unsigned char, unsigned);
int main(void) {
  struct Packet p = make_packet(1, 42);
  return (p.tag == 1 && p.value == 42) ? 0 : 1;
}
)SRC";

  EXPECT_EQ(RunInterop(caller, callee), 0)
      << "packed 5-byte struct return must go through sret.\n"
      << last_ir_;
}

}  // namespace
}  // namespace bcc

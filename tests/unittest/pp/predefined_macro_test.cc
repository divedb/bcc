#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "bcc/basic/diagnostic.hh"
#include "bcc/basic/file_manager.hh"
#include "bcc/basic/source_manager.hh"
#include "bcc/lex/token_kind.hh"
#include "bcc/pp/header_search.hh"
#include "bcc/pp/macro_info.hh"
#include "bcc/pp/preprocessor.hh"
#include "gtest/gtest.h"

namespace bcc {
namespace {

// Tests for the C17 (ISO/IEC 9899:2018) 6.10.8 predefined macros: the
// mandatory __STDC family, the environment macros, the conditional feature
// macros and the general p1-p3 constraints. The requirements and the bcc
// decision behind each value are documented in
// docs/design/predefined-macros.md.
class PredefinedMacroTest : public ::testing::Test {
 protected:
  FileManager fm_;
  SourceManager sm_{fm_};
  HeaderSearch hs_{fm_};
  DiagnosticsEngine diags_{nullptr, &sm_};

  std::vector<Token> LexTokens(std::string_view content,
                               std::string_view name = "main.c") {
    sm_.SetMainFileID(
        sm_.CreateFileID(std::string(name), std::string(content)));
    pp_ = std::make_unique<Preprocessor>(sm_, diags_, hs_);
    pp_->EnterMainFile();

    std::vector<Token> out;
    for (;;) {
      Token t = pp_->Lex();
      if (t.GetKind() == TokenKind::kEOF) break;
      out.push_back(t);
    }
    return out;
  }

  std::vector<std::string> Spellings(std::string_view content,
                                      std::string_view name = "main.c") {
    std::vector<std::string> out;
    for (const Token& t : LexTokens(content, name)) {
      out.emplace_back(t.GetLexeme());
    }
    return out;
  }

  std::unique_ptr<Preprocessor> pp_;
};

using V = std::vector<std::string>;

//===----------------------------------------------------------------------===//
// C17 6.10.8 predefined macro conformance
//===----------------------------------------------------------------------===//

TEST_F(PredefinedMacroTest, StdcBuiltinIsOne) {
  EXPECT_EQ(Spellings("__STDC__\n"), (V{"1"}));
}

TEST_F(PredefinedMacroTest, StdcHostedBuiltinIsOne) {
  EXPECT_EQ(Spellings("__STDC_HOSTED__\n"), (V{"1"}));
}

TEST_F(PredefinedMacroTest, StdcVersionIsC17) {
  EXPECT_EQ(Spellings("__STDC_VERSION__\n"), (V{"201710L"}));
}

TEST_F(PredefinedMacroTest, StdcIso10646BuiltinMatchesHostLibc) {
  EXPECT_EQ(Spellings("__STDC_ISO_10646__\n"), (V{"201706L"}));
}

TEST_F(PredefinedMacroTest, StdcUtfMacrosAreOne) {
  EXPECT_EQ(Spellings("__STDC_UTF_16__\n"), (V{"1"}));
  EXPECT_EQ(Spellings("__STDC_UTF_32__\n"), (V{"1"}));
}

TEST_F(PredefinedMacroTest, UnsupportedFeaturesDefineNoMacros) {
  // C17 6.10.8.3: implementations without an optional feature define the
  // matching __STDC_NO_* macro.
  EXPECT_EQ(Spellings("__STDC_NO_VLA__\n"), (V{"1"}));
  EXPECT_EQ(Spellings("__STDC_NO_COMPLEX__\n"), (V{"1"}));
  EXPECT_EQ(Spellings("__STDC_NO_THREADS__\n"), (V{"1"}));
}

TEST_F(PredefinedMacroTest, NoVlaMacroSteersConditionalCompilation) {
  EXPECT_EQ(Spellings("#ifdef __STDC_NO_VLA__\nno_vla\n#endif\n"),
            (V{"no_vla"}));
}

TEST_F(PredefinedMacroTest, AtomicsSupportedSoNoAtomicsStaysUndefined) {
  Spellings("__STDC__\n");
  const IdentifierInfo& ii =
      pp_->GetIdentifierTable().Get("__STDC_NO_ATOMICS__");
  EXPECT_FALSE(pp_->IsMacroDefined(&ii));
}

TEST_F(PredefinedMacroTest, CplusplusIsNotPredefined) {
  // C17 6.10.8p3: the implementation shall not predefine __cplusplus.
  EXPECT_EQ(Spellings("#ifdef __cplusplus\ncpp\n#else\nno_cpp\n#endif\n"),
            (V{"no_cpp"}));
}

TEST_F(PredefinedMacroTest, DateBuiltinIsStableAcrossTranslationUnit) {
  // C17 6.10.8p1: predefined macro values (except __FILE__/__LINE__) stay
  // constant throughout the translation unit.
  std::vector<Token> toks = LexTokens("__DATE__ __TIME__\n__DATE__ __TIME__\n");
  ASSERT_EQ(toks.size(), 4u);
  EXPECT_EQ(toks[0].GetLexeme(), toks[2].GetLexeme());
  EXPECT_EQ(toks[1].GetLexeme(), toks[3].GetLexeme());
}

TEST_F(PredefinedMacroTest, UndefOfPredefinedMacroMatchesHostCompilers) {
  // C17 6.10.8p2 forbids programs from #undef'ing predefined macro names
  // (undefined behavior). Like gcc and clang, bcc accepts the directive;
  // the name no longer expands.
  EXPECT_EQ(Spellings("#undef __STDC__\n__STDC__\n"), (V{"__STDC__"}));
}

TEST_F(PredefinedMacroTest, RedefineOfPredefinedMacroMatchesHostCompilers) {
  // C17 6.10.8p2 forbids programs from #define'ing predefined macro names
  // (undefined behavior). Like gcc and clang, bcc honors the replacement.
  EXPECT_EQ(Spellings("#define __LINE__ 42\n__LINE__\n"), (V{"42"}));
}

TEST_F(PredefinedMacroTest, DefinedStaysOperatorAfterDefine) {
  // C17 6.10.8p2 also covers `defined`; even after a non-conforming
  // #define, `defined` remains an operator inside #if.
  EXPECT_EQ(
      Spellings("#define defined 1\n#if defined(__STDC__)\nok\n#endif\n"),
      (V{"ok"}));
}

TEST_F(PredefinedMacroTest, StdcMbMightNeqWcIsNotDefined) {
  // C17 6.10.8.2: bcc's wchar_t gives basic characters the same code value
  // as their integer character constants, so the macro stays undefined.
  Spellings("__STDC__\n");
  const IdentifierInfo& ii =
      pp_->GetIdentifierTable().Get("__STDC_MB_MIGHT_NEQ_WC__");
  EXPECT_FALSE(pp_->IsMacroDefined(&ii));
}

TEST_F(PredefinedMacroTest, AnnexConformanceMacrosAreNotDefined) {
  // C17 6.10.8.3: bcc claims no Annex F/G/K/L conformance. The IEC complex
  // names must also stay undefined while __STDC_NO_COMPLEX__ is defined
  // (6.10.8.3p2).
  Spellings("__STDC__\n");
  for (const char* name :
       {"__STDC_ANALYZABLE__", "__STDC_IEC_559__", "__STDC_IEC_559_COMPLEX__",
        "__STDC_IEC_60559_BFP__", "__STDC_IEC_60559_COMPLEX__",
        "__STDC_LIB_EXT1__"}) {
    const IdentifierInfo& ii = pp_->GetIdentifierTable().Get(name);
    EXPECT_FALSE(pp_->IsMacroDefined(&ii)) << name;
  }
}

TEST_F(PredefinedMacroTest, ConstantMacrosHaveRealBodies) {
  // Constant predefined macros are real #defines, not programmatic
  // builtins: they carry replacement tokens, so -dM prints their values,
  // and they never enter the dynamic ExpandBuiltinMacro path.
  Spellings("__STDC__\n");
  const IdentifierInfo& ii =
      pp_->GetIdentifierTable().Get("__STDC_VERSION__");
  const MacroInfo* macro = pp_->GetMacroInfo(&ii);
  ASSERT_NE(macro, nullptr);
  EXPECT_FALSE(macro->IsBuiltinMacro());
  ASSERT_EQ(macro->GetNumTokens(), 1u);
  EXPECT_EQ(macro->GetReplacementTokens()[0].GetLexeme(), "201710L");
}

}  // namespace
}  // namespace bcc

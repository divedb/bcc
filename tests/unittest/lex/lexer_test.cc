#include "bcc/lex/lexer.hh"

#include <string_view>

#include "bcc/basic/file_manager.hh"
#include "bcc/basic/source_manager.hh"
#include "gtest/gtest.h"

namespace bcc {
namespace {

static_assert(sizeof(void*) != 8 || sizeof(Token) <= 24);

TEST(TokenTest, KindPredicatesAndFlags) {
  Token token;
  EXPECT_TRUE(token.IsUnknown());
  EXPECT_FALSE(token.IsEOF());
  EXPECT_TRUE(token.IsNot(TokenKind::kIdentifier));
  EXPECT_TRUE(token.IsOneOf(TokenKind::kEOF, TokenKind::kUnknown));
  EXPECT_FALSE(token.IsOneOf(TokenKind::kEOF, TokenKind::kIdentifier));

  token.SetFlag(TokenFlag::kStartOfLine | TokenFlag::kLeadingSpace);
  token.SetFlag(TokenFlag::kLeadingSpace, false);
  token.SetFlag(TokenFlag::kDisableExpand, true);
  EXPECT_TRUE(token.IsStartOfLine());
  EXPECT_FALSE(token.HasLeadingSpace());
  EXPECT_TRUE(token.IsDisableExpand());
}

struct ExpectedToken {
  TokenKind kind;
  std::string_view lexeme;
  uint32_t offset;
  bool start_of_line;
  bool leading_space;
  bool needs_cleaning;
};

std::string MakeBytes(std::initializer_list<char> bytes) {
  return {bytes.begin(), bytes.end()};
}

class LexerTest : public ::testing::Test {
 protected:
  FileManager fm_;
  SourceManager sm_{fm_};
  uint32_t base_ = 0;

  Lexer Lex(std::string_view input) {
    FileID fid = sm_.CreateFileID("", std::string(input));
    base_ = sm_.GetLocForStartOfFile(fid).GetOffset();
    return Lexer(sm_, fid);
  }

  void ExpectToken(const Token& token, const ExpectedToken& expected) {
    EXPECT_EQ(token.GetKind(), expected.kind);
    EXPECT_EQ(token.GetIdentifierInfo(), nullptr);
    EXPECT_EQ(token.GetLexeme(), expected.lexeme);
    EXPECT_EQ(token.GetLength(), expected.lexeme.size());
    EXPECT_EQ(token.GetLocation().GetOffset() - base_, expected.offset);
    EXPECT_EQ(token.IsStartOfLine(), expected.start_of_line);
    EXPECT_EQ(token.HasLeadingSpace(), expected.leading_space);
    EXPECT_EQ(token.NeedsCleaning(), expected.needs_cleaning);
  }
};

//=== Line splice tests ===//

TEST_F(LexerTest, SpellingSkipsConsecutiveSplicesAndPreservesRawBytes) {
  constexpr std::string_view input = "f\\ \t\r\n\\\ro\\\no";
  auto lexer = Lex(input);
  Token tok = lexer.NextToken();
  std::string storage;
  EXPECT_EQ(tok.GetSpelling(storage), "foo");
  EXPECT_EQ(tok.GetSpelling(), "foo");
  EXPECT_EQ(tok.GetLexeme(), input);
}

TEST_F(LexerTest, UnsplicedSpellingBorrowsSource) {
  auto lexer = Lex("\"a\\nb\"");
  Token tok = lexer.NextToken();
  std::string storage;
  EXPECT_EQ(tok.GetSpelling(storage).data(), tok.GetLexeme().data());
  EXPECT_EQ(tok.GetSpelling(), "\"a\\nb\"");
}

TEST_F(LexerTest, BackslashNewlineAtEndOfInput) {
  auto lexer = Lex("\\\n");
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 2, true, false, false});
}

TEST_F(LexerTest, BackslashAtEndOfInput) {
  auto lexer = Lex("\\");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 1, false, false, false});
}

TEST_F(LexerTest, LineSpliceBeforeFirstToken) {
  const std::string input = MakeBytes({'\\', '\n', 'i', 'n', 't'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "\\\nint", 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, ConsecutiveLineSplicesBeforeToken) {
  const std::string input = MakeBytes({'\\', '\n', '\\', '\n', 'i', 'n', 't'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "\\\n\\\nint", 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 7, false, false, false});
}

TEST_F(LexerTest, LineSpliceBetweenPunctuatorChars) {
  const std::string input = MakeBytes({'+', '\\', '\n', '='});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kPlusEqual, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 4, false, false, false});
}

TEST_F(LexerTest, LineSpliceInsidePunctuatorUsesLongestMatch) {
  const std::string input = MakeBytes({'<', '\\', '\n', '<', '='});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kLessLessEqual, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, LineSpliceBetweenCommentSlashes) {
  const std::string input = MakeBytes({'/', '\\', '\n', '/', 'x'});
  const std::string comment = MakeBytes({'/', '\\', '\n', '/', 'x'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kComment, comment, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, true, true, false});
}

TEST_F(LexerTest, LineSpliceBetweenSlashAndStarStartsBlockComment) {
  const std::string input = MakeBytes({'/', '\\', '\n', '*', 'x', '*', '/'});
  const std::string comment = input;
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kComment, comment, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 7, true, true, false});
}

TEST_F(LexerTest, SingleBackslashBetweenTokens) {
  auto lexer = Lex("\\\\");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\", 1, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 2, false, false, false});
}

TEST_F(LexerTest, BackslashVariantsAtEndOfInput) {
  // Line comment ending with backslash-newline at EOF.
  {
    const std::string input =
        MakeBytes({' ', ' ', '/', '/', ' ', ' ', '\\', '\n'});
    const std::string comment = MakeBytes({'/', '/', ' ', ' ', '\\', '\n'});
    auto lexer = Lex(input);
    ExpectToken(lexer.NextToken(),
                {TokenKind::kWhitespace, "  ", 0, true, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kComment, comment, 2, true, true, true});
    ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 8, true, true, false});
  }

  // Double-backslash at end of input.
  {
    auto lexer = Lex("#include <\\\\");
    ExpectToken(lexer.NextToken(),
                {TokenKind::kHash, "#", 0, true, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "include", 1, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kWhitespace, " ", 8, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kLess, "<", 9, false, true, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kUnknown, "\\", 10, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kUnknown, "\\", 11, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kEOF, "", 12, false, false, false});
  }

  // Double-backslash followed by newline at end of input.
  {
    const std::string input = MakeBytes(
        {'#', 'i', 'n', 'c', 'l', 'u', 'd', 'e', ' ', '<', '\\', '\\', '\n'});
    auto lexer = Lex(input);
    ExpectToken(lexer.NextToken(),
                {TokenKind::kHash, "#", 0, true, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "include", 1, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kWhitespace, " ", 8, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kLess, "<", 9, false, true, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kUnknown, "\\", 10, false, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kEOF, "", 13, false, false, false});
  }
}

TEST_F(LexerTest, CharLiteralBackslashAtEndOfInput) {
  auto lexer = Lex("'a\\");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "'a\\", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, CharLiteralEscapeThenLineSplice) {
  // Input bytes:  '  \  \  \n  '
  //
  // After C phase 2 the \<newline> at bytes 2-3 is deleted, leaving '\''.
  // This is a valid char constant per the standard, but Clang and GCC both
  // treat \\ at bytes 1-2 as an escape (consuming both backslashes), then
  // hit the raw newline at byte 3 and produce TokenKind::kUnknown.  We
  // match Clang's behaviour here, which is the de facto reference.
  const std::string input = MakeBytes({'\'', '\\', '\\', '\n', '\''});
  auto lexer = Lex(input);

  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

//=== PP-number tests ===//

TEST_F(LexerTest, PpNumberHexFloat) {
  auto lexer = Lex("0x1.2p3");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "0x1.2p3", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 7, false, false, false});
}

TEST_F(LexerTest, PpNumberMultipleDots) {
  auto lexer = Lex("1.2.3");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1.2.3", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, PpNumberEndingWithExponentSign) {
  auto lexer = Lex("1e+");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1e+", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentWithoutSign) {
  auto lexer = Lex("1e5 1E5");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1e5", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 3, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1E5", 4, false, true, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 7, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentContinueWithDot) {
  auto lexer = Lex("1e0.5");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1e0.5", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentWithLetterSuffix) {
  auto lexer = Lex("1e5x");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1e5x", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 4, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentSignWithUnderscore) {
  auto lexer = Lex("1e+_5");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1e+_5", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, PpNumberUnderscore) {
  auto lexer = Lex("1_2");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1_2", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentWithHexDigits) {
  auto lexer = Lex("1e-0x");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1e-0x", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, PpNumberWithIdentifierSuffix) {
  auto lexer = Lex("42foo");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "42foo", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, PpNumbersWithExponentSigns) {
  auto lexer = Lex("0x1.fp+2 1.0e-3 .5e+1");

  constexpr ExpectedToken kExpected[] = {
      {TokenKind::kNumericConstant, "0x1.fp+2", 0, true, false, false},
      {TokenKind::kWhitespace, " ", 8, false, false, false},
      {TokenKind::kNumericConstant, "1.0e-3", 9, false, true, false},
      {TokenKind::kWhitespace, " ", 15, false, false, false},
      {TokenKind::kNumericConstant, ".5e+1", 16, false, true, false},
      {TokenKind::kEOF, "", 21, false, false, false},
  };

  for (const auto& expected : kExpected) {
    ExpectToken(lexer.NextToken(), expected);
  }
}

TEST_F(LexerTest, PpNumberDotLineSpliceDigit) {
  const std::string input = MakeBytes({'.', '\\', '\n', '5'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 4, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentLineSpliceSign) {
  const std::string input = MakeBytes({'1', 'e', '\\', '\n', '+', '5'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

TEST_F(LexerTest, PpNumberExponentLineSpliceMinusSign) {
  const std::string input = MakeBytes({'1', 'e', '\\', '\n', '-', '5'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

TEST_F(LexerTest, PpNumberLineSpliceBetweenEachChar) {
  const std::string input =
      MakeBytes({'4', '\\', '\n', '2', '\\', '\n', '.', '0'});
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, input, 0, true, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 8, false, false, false});
}

//=== Identifier tests ===//

TEST_F(LexerTest, Utf8IdentifierAsSingleToken) {
  auto lexer = Lex("变量 = 0");

  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "变量", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 6, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kEqual, "=", 7, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 8, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "0", 9, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kEOF, "", 10, false, false, false});
}

TEST_F(LexerTest, UcnIdentifierDeclaration) {
  auto lexer = Lex("int \\u53d8\\u91cf = 0;");

  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "int", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 3, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kIdentifier, "\\u53d8\\u91cf", 4,
                                  false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 16, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kEqual, "=", 17, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 18, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "0", 19, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kSemi, ";", 20, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kEOF, "", 21, false, false, false});
}

TEST_F(LexerTest, OutOfRangeUcnDoesNotAliasCursorSentinels) {
  auto lexer = Lex("\\UFFFFFFFE\\UFFFFFFFFz");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "z", 20, true, false, false});
  EXPECT_TRUE(lexer.NextToken().IsEOF());
}

TEST_F(LexerTest, RejectedUcnDoesNotMarkPreviousIdentifier) {
  auto lexer = Lex("x\\u0040a\\u00E9");
  Token first = lexer.NextToken();
  EXPECT_EQ(first.GetLexeme(), "x");
  EXPECT_FALSE(first.HasUCN());
  EXPECT_TRUE(lexer.NextToken().IsUnknown());
  EXPECT_TRUE(lexer.NextToken().HasUCN());
}

TEST_F(LexerTest, RepeatedInvalidUcnRecovery) {
  std::string input;
  for (int i = 0; i < 50000; ++i) input += "\\U00110000";
  input += 'z';
  auto lexer = Lex(input);
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "z", 500000, true, false, false});
}

TEST_F(LexerTest, NullAfterSpliceSeparatesIdentifiers) {
  auto lexer = Lex(MakeBytes({'x', '\\', '\n', '\0', 'y'}));
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "x", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "y", 4, false, true, false});
}

TEST_F(LexerTest, ConsecutiveConflictBlocksKeepFirstBranches) {
  auto lexer =
      Lex("<<<<<<< ours\na\n=======\nb\n>>>>>>> theirs\n"
          ">>>> ours\nc\n==== theirs\nd\n<<<<\ne");
  for (auto name : {"a", "c", "e"}) {
    Token token = lexer.NextToken();
    EXPECT_EQ(token.GetLexeme(), name);
    EXPECT_TRUE(token.IsStartOfLine());
    if (token.GetLexeme() != "e")
      EXPECT_TRUE(lexer.NextToken().Is(TokenKind::kNewLine));
  }
  EXPECT_TRUE(lexer.NextToken().IsEOF());
}

TEST_F(LexerTest, DelimitedAndNamedUcns) {
  auto lexer =
      Lex("\\u{0000000000FD}a\\N{GREEK CAPITAL LETTER ALPHA} "
          "\\N{LATIN CAPITAL LETTER A WITH GRAVE}");
  Token first = lexer.NextToken();
  EXPECT_TRUE(first.IsIdentifier());
  EXPECT_TRUE(first.HasUCN());
  EXPECT_EQ(first.GetSpelling(),
            "\\u{0000000000FD}a\\N{GREEK CAPITAL LETTER ALPHA}");
  EXPECT_TRUE(lexer.NextToken().Is(TokenKind::kWhitespace));
  EXPECT_TRUE(lexer.NextToken().HasUCN());
  EXPECT_TRUE(lexer.NextToken().IsEOF());
}

TEST_F(LexerTest, MalformedUcnsDoNotBecomeAssemblyParameters) {
  for (auto input :
       {"\\N{BAD NAME}", "\\N{}", "\\N{UNFINISHED", "\\u{}", "\\u{1xz}"}) {
    auto lexer = Lex(input);
    EXPECT_TRUE(lexer.NextToken().IsUnknown()) << input;
  }
  auto lexer = Lex("\\Name");
  EXPECT_EQ(lexer.NextToken().GetLexeme(), "\\Name");
}

TEST_F(LexerTest, DelimitedUcnOverflowDoesNotWrap) {
  auto lexer = Lex("\\u{1000000FD}z");
  EXPECT_EQ(lexer.NextToken().GetLexeme(), "z");
  EXPECT_TRUE(lexer.NextToken().IsEOF());
}

TEST_F(LexerTest, PartialUcnAtTokenStart) {
  auto lexer = Lex("\\uQQQQ");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "uQQQQ", 1, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

TEST_F(LexerTest, UcnIdentifierStart) {
  auto lexer = Lex("\\u00e9");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "\\u00e9", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

TEST_F(LexerTest, IdentifierContinueWithUcn) {
  auto lexer = Lex("a\\u0030b");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "a", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\u0030", 1, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "b", 7, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 8, false, false, false});
}

TEST_F(LexerTest, UcnForBasicCharRejected) {
  // U+0041 is 'A', a character in the basic source character set.
  auto lexer = Lex("\\u0041");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\u0041", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

//=== Comment tests ===//

TEST_F(LexerTest, LineCommentBackslashAtEndOfInput) {
  auto lexer = Lex("// \\");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kComment, "// \\", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 4, true, true, false});
}

TEST_F(LexerTest, UnterminatedBlockComment) {
  auto lexer = Lex("/* unterminated");

  constexpr ExpectedToken kExpected[] = {
      {TokenKind::kComment, "/* unterminated", 0, true, false, false},
      {TokenKind::kEOF, "", 15, true, true, false},
  };

  for (const auto& expected : kExpected) {
    ExpectToken(lexer.NextToken(), expected);
  }
}

TEST_F(LexerTest, NestedBlockComment) {
  auto lexer = Lex("/* /* */");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kComment, "/* /* */", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 8, true, true, false});
}

TEST_F(LexerTest, BlockCommentStarSlashSeparatedByLineSplice) {
  // Input bytes:  /  *  SPACE  *  \  \n  /
  const std::string input = MakeBytes({'/', '*', ' ', '*', '\\', '\n', '/'});
  auto lexer = Lex(input);

  Token comment = lexer.NextToken();
  ExpectToken(comment, {TokenKind::kComment, input, 0, true, false, true});

  Token eof = lexer.NextToken();
  EXPECT_EQ(eof.GetKind(), TokenKind::kEOF);
  EXPECT_EQ(eof.GetLexeme(), "");
  EXPECT_EQ(eof.GetLocation().GetOffset() - base_, 7u);
  EXPECT_TRUE(eof.IsStartOfLine());
  EXPECT_TRUE(eof.HasLeadingSpace());
  EXPECT_FALSE(eof.NeedsCleaning());
}

//=== String and character literal tests ===//

TEST_F(LexerTest, EmptyStringLiteral) {
  auto lexer = Lex("\"\"");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kStringLiteral, "\"\"", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 2, false, false, false});
}

TEST_F(LexerTest, Utf8StringLiteral) {
  auto lexer = Lex("u8\"abc\"");
  ExpectToken(lexer.NextToken(), {TokenKind::kUtf8StringLiteral, "u8\"abc\"", 0,
                                  true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 7, false, false, false});
}

TEST_F(LexerTest, StringLiteralBackslashAtEndOfInput) {
  auto lexer = Lex("\"foo\\");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\"foo\\", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, StringLiteralInvalidUtf8) {
  const std::string input = MakeBytes({'"', static_cast<char>(0x80), '"'});
  auto lexer = Lex(input);

  ExpectToken(lexer.NextToken(),
              {TokenKind::kStringLiteral, input, 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, TruncatedFourByteUtf8ProducesBytewiseUnknownTokens) {
  const std::string input =
      MakeBytes({static_cast<char>(0xF0), static_cast<char>(0x90),
                 static_cast<char>(0x8D)});
  auto lexer = Lex(input);

  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, input.substr(0, 1), 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kUnknown, input.substr(1, 1), 1,
                                  false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kUnknown, input.substr(2, 1), 2,
                                  false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest,
       OverlongTwoByteUtf8AcrossLineSpliceProducesBytewiseUnknownTokens) {
  const std::string input =
      MakeBytes({static_cast<char>(0xC0), '\\', '\n', static_cast<char>(0x80)});
  auto lexer = Lex(input);

  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\xc0", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\\\n\x80", 1, false, false, true});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 4, false, false, false});
}

TEST_F(LexerTest, EmptyCharLiteral) {
  auto lexer = Lex("''");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kCharConstant, "''", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 2, false, false, false});
}

TEST_F(LexerTest, EmptyWideCharLiteral) {
  auto lexer = Lex("L''");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWideCharConstant, "L''", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, EmptyUtf16CharLiteral) {
  auto lexer = Lex("u''");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUtf16CharConstant, "u''", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, EmptyUtf32CharLiteral) {
  auto lexer = Lex("U''");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUtf32CharConstant, "U''", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 3, false, false, false});
}

TEST_F(LexerTest, U8CharLiteralIsIdentifierAndCharConstant) {
  auto lexer = Lex("u8'x'");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "u8", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kCharConstant, "'x'", 2, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, WideCharLiteralWithContent) {
  auto lexer = Lex("L'x'");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWideCharConstant, "L'x'", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 4, false, false, false});
}

TEST_F(LexerTest, UnterminatedCharLiteral) {
  auto lexer = Lex("'a");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "'a", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 2, false, false, false});
}

TEST_F(LexerTest, UnterminatedStringLiteral) {
  auto lexer = Lex("\"hello");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\"hello", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

TEST_F(LexerTest, NewlineInsideStringLiteral) {
  auto lexer = Lex("\"a\nb\"");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\"a", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNewLine, "\n", 2, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "b", 3, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "\"", 4, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

TEST_F(LexerTest, NewlineInsideCharLiteral) {
  auto lexer = Lex("'a\nb'");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "'a", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNewLine, "\n", 2, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "b", 3, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kUnknown, "'", 4, false, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 5, false, false, false});
}

//=== Punctuator tests ===//

TEST_F(LexerTest, DigraphsPreserveSpellingAndUseLongestMatch) {
  auto lexer = Lex("<::><%%>%:%:%:%");
  constexpr ExpectedToken expected[] = {
      {TokenKind::kLSquare, "<:", 0, true, false, false},
      {TokenKind::kRSquare, ":>", 2, false, false, false},
      {TokenKind::kLBrace, "<%", 4, false, false, false},
      {TokenKind::kRBrace, "%>", 6, false, false, false},
      {TokenKind::kHashHash, "%:%:", 8, false, false, false},
      {TokenKind::kHash, "%:", 12, false, false, false},
      {TokenKind::kPercent, "%", 14, false, false, false},
      {TokenKind::kEOF, "", 15, false, false, false},
  };
  for (const auto& token : expected) ExpectToken(lexer.NextToken(), token);
}

TEST_F(LexerTest, SplicedDigraphUsesLongestMatch) {
  auto lexer = Lex("%:\\\n%:");
  Token token = lexer.NextToken();
  ExpectToken(token, {TokenKind::kHashHash, "%:\\\n%:", 0, true, false, true});
  EXPECT_EQ(token.GetSpelling(), "%:%:");
  EXPECT_TRUE(lexer.NextToken().IsEOF());
}

TEST_F(LexerTest, LongestPunctuatorMatchWithUnknownFallback) {
  auto lexer = Lex(">>=>>...##@");

  constexpr ExpectedToken kExpected[] = {
      {TokenKind::kGreaterGreaterEqual, ">>=", 0, true, false, false},
      {TokenKind::kGreaterGreater, ">>", 3, false, false, false},
      {TokenKind::kEllipsis, "...", 5, false, false, false},
      {TokenKind::kHashHash, "##", 8, false, false, false},
      {TokenKind::kUnknown, "@", 10, false, false, false},
      {TokenKind::kEOF, "", 11, false, false, false},
  };

  for (const auto& expected : kExpected) {
    ExpectToken(lexer.NextToken(), expected);
  }
}

TEST_F(LexerTest, SlashEqualToken) {
  auto lexer = Lex("/=");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kSlashEqual, "/=", 0, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 2, false, false, false});
}

TEST_F(LexerTest, IdentifierStartingWithEncodingPrefix) {
  auto lexer = Lex("uint union Local");
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "uint", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 4, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "union", 5, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kWhitespace, " ", 10, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "Local", 11, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kEOF, "", 16, false, false, false});
}

//=== Whitespace and newline tests ===//

TEST_F(LexerTest, CarriageReturnAsNewline) {
  auto lexer = Lex("a\rb\r\nc");

  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "a", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNewLine, "\r", 1, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "b", 2, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNewLine, "\r\n", 3, false, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "c", 5, true, false, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 6, false, false, false});
}

TEST_F(LexerTest, LeadingSpaceAcrossCommentsAndNewlines) {
  auto lexer = Lex(" \t/*gap*/name\n// tail\nnext");

  constexpr ExpectedToken kExpected[] = {
      {TokenKind::kWhitespace, " \t", 0, true, false, false},
      {TokenKind::kComment, "/*gap*/", 2, true, true, false},
      {TokenKind::kIdentifier, "name", 9, true, true, false},
      {TokenKind::kNewLine, "\n", 13, false, false, false},
      {TokenKind::kComment, "// tail", 14, true, false, false},
      {TokenKind::kNewLine, "\n", 21, true, true, false},
      {TokenKind::kIdentifier, "next", 22, true, false, false},
      {TokenKind::kEOF, "", 26, false, false, false},
  };

  for (const auto& expected : kExpected) {
    ExpectToken(lexer.NextToken(), expected);
  }
}

//=== Mixed token stream tests ===//

TEST_F(LexerTest, MixedTokenStream) {
  auto lexer = Lex("foo /*x*/bar\n baz+=1.0e-3");

  constexpr ExpectedToken kExpected[] = {
      {TokenKind::kIdentifier, "foo", 0, true, false, false},
      {TokenKind::kWhitespace, " ", 3, false, false, false},
      {TokenKind::kComment, "/*x*/", 4, false, true, false},
      {TokenKind::kIdentifier, "bar", 9, false, true, false},
      {TokenKind::kNewLine, "\n", 12, false, false, false},
      {TokenKind::kWhitespace, " ", 13, true, false, false},
      {TokenKind::kIdentifier, "baz", 14, true, true, false},
      {TokenKind::kPlusEqual, "+=", 17, false, false, false},
      {TokenKind::kNumericConstant, "1.0e-3", 19, false, false, false},
      {TokenKind::kEOF, "", 25, false, false, false},
  };

  for (const auto& expected : kExpected) {
    ExpectToken(lexer.NextToken(), expected);
  }
}

TEST_F(LexerTest, LineSplicedTokensMarkedForCleaning) {
  const std::string input =
      MakeBytes({'a', 'b', '\\', '\n', 'c', 'd', ' ', '"', 'x', '\\', '\n',
                 'y', '"', ' ', '1', '\\', '\n', '2'});
  const std::string identifier = MakeBytes({'a', 'b', '\\', '\n', 'c', 'd'});
  const std::string string_literal =
      MakeBytes({'"', 'x', '\\', '\n', 'y', '"'});
  const std::string numeric = MakeBytes({'1', '\\', '\n', '2'});
  auto lexer = Lex(input);

  const ExpectedToken kExpected[] = {
      {TokenKind::kIdentifier, identifier, 0, true, false, true},
      {TokenKind::kWhitespace, " ", 6, false, false, false},
      {TokenKind::kStringLiteral, string_literal, 7, false, true, true},
      {TokenKind::kWhitespace, " ", 13, false, false, false},
      {TokenKind::kNumericConstant, numeric, 14, false, true, true},
      {TokenKind::kEOF, "", 18, false, false, false},
  };

  for (const auto& expected : kExpected) {
    ExpectToken(lexer.NextToken(), expected);
  }
}

//=== Edge case tests ===//

TEST_F(LexerTest, NullBytesBetweenTokens) {
  const std::string input =
      MakeBytes({'i', 'n', 't', '\0', 'x', '\0', '=', '\0', '1'});
  auto lexer = Lex(input);

  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "int", 0, true, false, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kIdentifier, "x", 4, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kEqual, "=", 6, false, true, false});
  ExpectToken(lexer.NextToken(),
              {TokenKind::kNumericConstant, "1", 8, false, true, false});
  ExpectToken(lexer.NextToken(), {TokenKind::kEOF, "", 9, false, false, false});
}

// Null bytes should set LeadingSpace (matching Clang behavior where null
// bytes are treated as whitespace). Currently our lexer skips null bytes
// without updating has_leading_space_, so this test documents the gap.
TEST_F(LexerTest, NullBytesSetLeadingSpace) {
  // Leading null byte before an identifier: Clang sets LeadingSpace.
  {
    auto lexer = Lex(MakeBytes({'\0', 'i', 'n', 't'}));
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "int", 1, true, true, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kEOF, "", 4, false, false, false});
  }

  // Null byte between two identifiers: Clang sets LeadingSpace on the second.
  {
    auto lexer = Lex(MakeBytes({'i', 'n', 't', '\0', 'x'}));
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "int", 0, true, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "x", 4, false, true, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kEOF, "", 5, false, false, false});
  }

  // Multiple consecutive null bytes: Clang treats them as a single
  // whitespace run (still LeadingSpace).
  {
    auto lexer = Lex(MakeBytes({'i', 'n', 't', '\0', '\0', 'x'}));
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "int", 0, true, false, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kIdentifier, "x", 5, false, true, false});
    ExpectToken(lexer.NextToken(),
                {TokenKind::kEOF, "", 6, false, false, false});
  }
}

}  // namespace
}  // namespace bcc

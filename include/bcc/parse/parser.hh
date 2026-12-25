#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <vector>

#include "bcc/basic/diagnostic.hh"
#include "bcc/lex/token.hh"
#include "bcc/pp/preprocessor.hh"
#include "bcc/sema/decl_spec.hh"
#include "bcc/sema/sema.hh"

namespace bcc {

/// \brief Recursive-descent parser for C11. Pulls tokens from the
///        Preprocessor and drives Sema's ActOn* interface; builds no AST
///        nodes itself (mirrors Clang's Parser).
class Parser {
 public:
  Parser(Preprocessor& pp, Sema& sema);

  Parser(const Parser&) = delete;
  Parser& operator=(const Parser&) = delete;

  /// \brief Parses the whole translation unit into the ASTContext's
  ///        TranslationUnitDecl.
  void ParseTranslationUnit();

 private:
  //===--------------------------------------------------------------------===//
  // Token stream primitives.
  //===--------------------------------------------------------------------===//

  const Token& Tok() const noexcept { return tok_; }
  bool TokIs(TokenKind k) const noexcept { return tok_.GetKind() == k; }

  /// \brief Consumes the current token, returning its location.
  SourceLocation ConsumeToken();

  /// \brief Consumes the current token if it is \p k; returns whether it was.
  bool TryConsumeToken(TokenKind k);

  /// \brief The token \p n ahead of the current one (n >= 1).
  Token GetLookAheadToken(unsigned n) { return pp_.LookAhead(n - 1); }
  Token NextToken() { return GetLookAheadToken(1); }

  /// \brief If the current token is \p k, consumes it; otherwise emits
  ///        \p diag_kind (with \p arg if nonempty) and returns true (error).
  bool ExpectAndConsume(TokenKind k, diag::DiagKind diag_kind,
                        std::string_view arg = {});
  bool ExpectAndConsumeSemi(diag::DiagKind diag_kind,
                            std::string_view arg = {});

  enum SkipFlags : unsigned {
    kStopAtSemi = 0x1,      ///< also stop (before) a ';' at nesting depth 0
    kStopBeforeMatch = 0x2  ///< leave the found token unconsumed
  };

  /// \brief Discards tokens until one of \p kinds (or EOF), balancing
  ///        parens/braces/brackets so a stop token inside nesting is skipped.
  ///        Returns true if a requested token was found.
  bool SkipUntil(std::initializer_list<TokenKind> kinds, unsigned flags = 0);

  /// \brief RAII scope: pushes a Scope for its lifetime.
  class ParseScope {
   public:
    ParseScope(Parser* p, unsigned flags) : parser_(p) {
      scope_ = std::make_unique<Scope>(p->sema_.GetCurScope(), flags);
      p->sema_.PushScope(scope_.get());
    }
    ~ParseScope() { parser_->sema_.PopScope(scope_.get()); }

    Scope* Get() noexcept { return scope_.get(); }

   private:
    Parser* parser_;
    std::unique_ptr<Scope> scope_;
  };

  /// \brief Tracks a matched delimiter pair, emitting the "to match this"
  ///        note when the closer is missing (Clang's
  ///        BalancedDelimiterTracker).
  class BalancedDelimiterTracker {
   public:
    BalancedDelimiterTracker(Parser& p, TokenKind open) : parser_(p),
                                                          open_kind_(open) {}

    /// Consumes the expected open token (asserts it is present).
    bool ConsumeOpen();
    /// Consumes the close token or diagnoses, noting the open location.
    bool ConsumeClose();

    SourceLocation GetOpenLocation() const noexcept { return open_loc_; }
    SourceLocation GetCloseLocation() const noexcept { return close_loc_; }

   private:
    Parser& parser_;
    TokenKind open_kind_;
    SourceLocation open_loc_;
    SourceLocation close_loc_;
  };

  DiagnosticBuilder Diag(SourceLocation loc, diag::DiagKind kind) {
    return sema_.GetDiagnostics().Report(loc, kind);
  }
  DiagnosticBuilder Diag(const Token& tok, diag::DiagKind kind) {
    return Diag(tok.GetLocation(), kind);
  }

  //===--------------------------------------------------------------------===//
  // Declarations (parse_decl.cc).
  //===--------------------------------------------------------------------===//

  void ParseExternalDeclaration();

  /// \brief True if the current token can begin a declaration specifier
  ///        (including a typedef-name, resolved through Sema).
  bool IsDeclarationSpecifier();

  /// \brief Whether \p tok begins a type-specifier/qualifier — the test used
  ///        inside parens to distinguish casts/compound literals from
  ///        expressions.
  bool IsTypeSpecifierStart(const Token& tok);

  void ParseDeclarationSpecifiers(DeclSpec& ds);

  /// \brief Parses declaration-specifiers declarator ... after the specifiers
  ///        are done: the init-declarator list or a function definition.
  ///        Returns the declarations made.
  std::vector<Decl*> ParseDeclGroup(DeclSpec& ds, DeclaratorContext context,
                                    SourceLocation* decl_end,
                                    bool allow_function_def);

  /// \brief Parses a full simple-declaration (specifiers + init-declarators
  ///        + ';'). Used at block scope and for-inits.
  std::vector<Decl*> ParseSimpleDeclaration(DeclaratorContext context,
                                            SourceLocation* decl_end);

  /// \brief One parsed `__attribute__((name(args)))` entry, pre-Sema.
  ///        Phase 0: collected for diagnostics only, then dropped
  ///        (parse-and-ignore); phase 1 will hand them to Sema
  ///        (docs/design/attribute.md).
  struct ParsedGnuAttr {
    const IdentifierInfo* name = nullptr;
    SourceLocation loc;
    bool has_args = false;
    /// For `aligned(N)`: the parsed constant expression (N); null if the
    /// argument failed to parse. Evaluated at the consuming position.
    Expr* align_arg = nullptr;
  };

  /// \brief Layout-affecting GNU attributes collected at a record/field
  ///        grammar position (phase 1: packed / aligned semantics).
  struct GnuLayoutAttrs {
    bool packed = false;
    uint64_t align = 0;  ///< bytes, power of two; 0 = none

    void Merge(const GnuLayoutAttrs& o) {
      packed |= o.packed;
      align = std::max(align, o.align);
    }
  };

  /// \brief Declaration-affecting GNU attributes collected at declaration
  ///        grammar positions (phase 2: noreturn / used / unused).
  struct GnuDeclAttrs {
    bool noreturn = false;
    bool used = false;
    bool unused = false;
    /// Location of the first contributing attribute (for diagnostics on
    /// attributes that cannot apply to the declared entity).
    SourceLocation loc;

    bool Any() const noexcept { return noreturn || used || unused; }
    void Merge(const GnuDeclAttrs& o) {
      noreturn |= o.noreturn;
      used |= o.used;
      unused |= o.unused;
      if (!loc.IsValid()) loc = o.loc;
    }
  };

  /// \brief Parses zero or more consecutive `__attribute__((...))`
  ///        specifiers. Grammar per GCC/Clang: double parens, comma-
  ///        separated attribute list, leading commas and empty lists
  ///        allowed, `__name__` spellings. Argument regions are balanced-
  ///        skipped, not interpreted — except `aligned(N)`, whose constant
  ///        expression is parsed into ParsedGnuAttr::align_arg.
  std::vector<ParsedGnuAttr> ParseGNUAttributes();

  /// \brief Skips a balanced `(...)` argument region; tok_ must be '('.
  void SkipGNUAttributeArgs();

  /// \brief Grammar-position hook: if the current token starts a GNU
  ///        attribute specifier, parses all consecutive ones, diagnoses
  ///        each name via the shared registry (unknown / semantics-pending
  ///        → warning; recognized-and-complete → silent) and drops them.
  ///        Never blocks compilation. At non-layout positions packed and
  ///        aligned are not implemented and warn honestly.
  void MaybeParseGNUAttributes();

  /// \brief Layout-position variant (tag definition / field / specifier-
  ///        trailing): packed and aligned are *consumed* into the result
  ///        (phase 1 semantics; no warning), everything else diagnosed as
  ///        in MaybeParseGNUAttributes. `aligned` arguments are validated
  ///        (ICE, power of two) and diagnosed on failure.
  GnuLayoutAttrs MaybeParseLayoutGNUAttributes();

  /// \brief Declaration-position variant (prefix/mid/postfix around a
  ///        declarator): noreturn / used / unused are consumed into the
  ///        result (phase 2 semantics — applied to the declared entity
  ///        via ApplyGnuDeclAttrs); packed / aligned warn (not
  ///        meaningful there yet); everything else diagnosed as usual.
  GnuDeclAttrs MaybeParseDeclGNUAttributes();

  /// \brief Attaches declaration attributes to \p decl: noreturn →
  ///        FunctionDecl (varies with C11 _Noreturn), used/unused →
  ///        FunctionDecl/VarDecl. Warns when an attribute cannot apply
  ///        (noreturn on a non-function, or nothing to attach to).
  void ApplyGnuDeclAttrs(Decl* decl, const GnuDeclAttrs& attrs);

  /// \brief Evaluates an `aligned` attribute's argument: the parsed ICE,
  ///        or 16 (GCC's __BIGGEST_ALIGNMENT__ on x86-64) when there is
  ///        no argument. Diagnoses and returns nullopt on a bad argument.
  std::optional<uint64_t> EvalGnuAlignArg(const ParsedGnuAttr& attr);

  /// \brief Diagnoses and drops a parsed attribute list. When \p layout
  ///        (or \p decl) is non-null, the corresponding kinds are
  ///        consumed into it instead of warned about.
  void ConsumeGnuAttrs(const std::vector<ParsedGnuAttr>& attrs,
                       GnuLayoutAttrs* layout, GnuDeclAttrs* decl);

  /// \brief Rejects packed records containing bit-fields: GCC packs them
  ///        across allocation units, a layout rule bcc does not model —
  ///        err instead of silently mis-laying-out.
  void CheckGnuPackedFields(RecordDecl* record, SourceLocation loc);

  /// Declaration attributes parsed at prefix positions (before the
  /// declaration specifiers) — drained by ParseDeclGroup, which owns the
  /// declarator they attach to.
  GnuDeclAttrs prefix_attrs_;

  void ParseDeclarator(Declarator& d);
  void ParseDirectDeclarator(Declarator& d);
  void ParseParenDeclarator(Declarator& d);
  void ParseFunctionDeclarator(Declarator& d, SourceLocation lparen);
  void ParseBracketDeclarator(Declarator& d);
  void ParseParameterDeclarationClause(
      std::vector<DeclaratorChunk::ParamInfo>& params, bool& is_variadic,
      Scope* proto_scope);

  void ParseStructUnionSpecifier(DeclSpec& ds, SourceLocation kw_loc,
                                 bool is_union);
  void ParseStructDeclarationList(RecordDecl* record, Scope* member_scope);
  void ParseEnumSpecifier(DeclSpec& ds, SourceLocation kw_loc);
  void ParseEnumBody(EnumDecl* enum_decl);
  void ParseStaticAssertDeclaration(std::vector<Decl*>* out);

  /// \brief Parses a type-name (for casts, sizeof, _Generic, compound
  ///        literals). Returns a null QualType on error.
  QualType ParseTypeName();

  //===--------------------------------------------------------------------===//
  // Expressions (parse_expr.cc).
  //===--------------------------------------------------------------------===//

  ExprResult ParseExpression();
  ExprResult ParseAssignmentExpression();

  /// \brief Parses a conditional-expression and verifies it is an ICE context
  ///        (the caller evaluates it).
  ExprResult ParseConstantExpression();

  ExprResult ParseCastExpression(bool is_unary_context);
  ExprResult ParseRHSOfBinaryExpression(ExprResult lhs, int min_prec);
  ExprResult ParsePostfixExpressionSuffix(ExprResult lhs,
                                          bool designator_only = false);
  bool ParseCallArguments(std::vector<Expr*>& args, SourceLocation& close);
  ExprResult ParseBuiltinOffsetOf(SourceLocation loc);
  ExprResult ParseSizeofAlignofExpression();
  ExprResult ParseGenericSelectionExpression();
  ExprResult ParseStringLiteralExpression();

  /// What a parenthesized construct after '(' turned out to be.
  enum class ParenParseOption : uint8_t {
    kExpression,       ///< (expr)
    kCompoundLiteral,  ///< (type){...}
    kCastExpr          ///< (type)expr
  };

  ExprResult ParseParenExpression(ParenParseOption& parse_kind,
                                  QualType& cast_type,
                                  SourceLocation& rparen_loc);

  //===--------------------------------------------------------------------===//
  // Statements (parse_stmt.cc).
  //===--------------------------------------------------------------------===//

  StmtResult ParseStatement();
  StmtResult ParseCompoundStatement(unsigned scope_flags);
  StmtResult ParseIfStatement();
  StmtResult ParseSwitchStatement();
  StmtResult ParseWhileStatement();
  StmtResult ParseDoStatement();
  StmtResult ParseForStatement();
  StmtResult ParseReturnStatement();
  StmtResult ParseCaseStatement();
  StmtResult ParseDefaultStatement();
  StmtResult ParseGotoStatement();
  StmtResult ParseLabeledStatement();
  StmtResult ParseExprStatement();

  /// \brief Parses `( expression )` for if/while/switch conditions.
  ExprResult ParseParenExprOrCondition(SourceLocation* rparen_loc = nullptr);

  //===--------------------------------------------------------------------===//
  // Initializers (parse_init.cc).
  //===--------------------------------------------------------------------===//

  ExprResult ParseInitializer();
  ExprResult ParseBraceInitializer();
  ExprResult ParseInitializerWithPotentialDesignator();

  //===--------------------------------------------------------------------===//
  // Function definitions (parse_decl.cc).
  //===--------------------------------------------------------------------===//

  Decl* ParseFunctionDefinition(Declarator& d);

  Preprocessor& pp_;
  Sema& sema_;
  Token tok_;
};

}  // namespace bcc

#include "bcc/ast/ast_context.hh"
#include "bcc/basic/gnu_attrs.hh"
#include "bcc/parse/parser.hh"
#include "bcc/pp/identifier_table.hh"

namespace bcc {

//===----------------------------------------------------------------------===//
// External declarations.
//===----------------------------------------------------------------------===//

void Parser::ParseExternalDeclaration() {
  TranslationUnitDecl* tu = sema_.GetASTContext().GetTranslationUnit();

  switch (tok_.GetKind()) {
    case TokenKind::kSemi:
      // Stray ';' at file scope: tolerated (C11 makes it a constraint
      // violation; Clang warns by default).
      ConsumeToken();
      return;
    case TokenKind::kStaticAssert: {
      std::vector<Decl*> decls;
      ParseStaticAssertDeclaration(&decls);
      for (Decl* d : decls) tu->AddDecl(d);
      return;
    }
    default:
      break;
  }

  // GNU attributes may prefix the declaration (`__attribute__((x)) int
  // f(void);`) — collected here, attached to the declarator by
  // ParseDeclGroup (which owns it).
  prefix_attrs_ = MaybeParseDeclGNUAttributes();
  if (TokIs(TokenKind::kSemi)) {
    // `__attribute__((x));` — an attribute-only declaration: nothing to
    // attach the attributes to.
    ConsumeToken();
    ApplyGnuDeclAttrs(nullptr, prefix_attrs_);
    prefix_attrs_ = {};
    return;
  }

  if (!IsDeclarationSpecifier()) {
    Diag(tok_, diag::err_expected) << "declaration";
    SkipUntil({TokenKind::kSemi});
    return;
  }

  DeclSpec ds;
  ParseDeclarationSpecifiers(ds);

  if (TokIs(TokenKind::kSemi)) {
    SourceLocation semi_loc = ConsumeToken();
    DeclResult r =
        sema_.ActOnEmptyDeclaration(sema_.GetCurScope(), ds, semi_loc);
    if (r.IsUsable()) tu->AddDecl(r.Get());
    return;
  }

  SourceLocation decl_end;
  std::vector<Decl*> decls =
      ParseDeclGroup(ds, DeclaratorContext::kFile, &decl_end,
                     /*allow_function_def=*/true);
  for (Decl* d : decls) tu->AddDecl(d);
}

//===----------------------------------------------------------------------===//
// GNU __attribute__ (phase 0: parse-and-ignore).
//
// Grammar (GCC extension, mirrored from Clang's ParseGNUAttributes):
//   attribute-specifier: __attribute__ ( ( attribute-list ) )
//   attribute-list: empty | attr (',' attr)*   — leading commas tolerated
//   attr: name | name '(' balanced-token-sequence ')'
//   name: identifier, or a keyword spelled as an attribute (e.g. const)
// The syntax layer never consults the attribute table — recognition and
// diagnostics happen in MaybeParseGNUAttributes via the shared registry
// (bcc/basic/gnu_attrs.hh), exactly like Clang defers to Sema.
//===----------------------------------------------------------------------===//

std::vector<Parser::ParsedGnuAttr> Parser::ParseGNUAttributes() {
  std::vector<ParsedGnuAttr> attrs;

  while (IsGnuAttributeStart(tok_.GetKind())) {
    ConsumeToken();

    if (!TryConsumeToken(TokenKind::kLParen)) {
      Diag(tok_, diag::err_expected_after) << "__attribute__" << "'('";
      SkipUntil({TokenKind::kRParen}, kStopAtSemi);
      return attrs;
    }
    if (!TryConsumeToken(TokenKind::kLParen)) {
      Diag(tok_, diag::err_expected_after) << "'('" << "'('";
      SkipUntil({TokenKind::kRParen}, kStopAtSemi);
      return attrs;
    }

    // The attribute list. Empty (`()`) is legal; so are leading commas
    // (`__attribute__((,,,foo))`) — Clang tolerates the same.
    do {
      while (TryConsumeToken(TokenKind::kComma)) {
      }

      if (!TokIs(TokenKind::kIdentifier) && !IsKeywordKind(tok_.GetKind())) {
        break;  // empty list, ')', or junk — the closer below diagnoses
      }

      ParsedGnuAttr attr;
      attr.name = tok_.GetIdentifierInfo();
      attr.loc = ConsumeToken();

      if (TokIs(TokenKind::kLParen)) {
        attr.has_args = true;
        // `aligned(N)` carries a constant expression we must keep (phase 1:
        // layout). Everything else is balanced-skipped.
        const std::string_view canonical =
            attr.name != nullptr ? attr.name->GetName() : std::string_view{};
        const bool is_aligned = LookupGnuAttr(canonical) == GnuAttrKind::kAligned;
        if (is_aligned) {
          ConsumeToken();  // '('
          ExprResult e = ParseConstantExpression();
          if (e.IsUsable()) attr.align_arg = e.Get();
          if (!TryConsumeToken(TokenKind::kRParen)) {
            Diag(tok_, diag::err_expected_rparen);
            SkipUntil({TokenKind::kRParen});
          }
        } else {
          SkipGNUAttributeArgs();
        }
      }
      attrs.push_back(attr);
    } while (TokIs(TokenKind::kComma));

    // Two closers; recover like Clang (skip to ')' or ';') so a broken
    // attribute never kills the surrounding declaration.
    for (int i = 0; i < 2; ++i) {
      if (ExpectAndConsume(TokenKind::kRParen, diag::err_expected_rparen)) {
        SkipUntil({TokenKind::kRParen}, kStopAtSemi);
      }
    }
  }

  return attrs;
}

void Parser::SkipGNUAttributeArgs() {
  // tok_ is '(' — the argument-region opener. Consume through the matching
  // ')', balancing (), [] and {} so nested groups (aligned(8),
  // format(printf, 1, 2), macro-expanded payloads) stay intact. String
  // literals are single tokens, so parens inside them cannot unbalance.
  ConsumeToken();
  unsigned depth = 1;
  while (depth > 0 && !TokIs(TokenKind::kEOF)) {
    switch (tok_.GetKind()) {
      case TokenKind::kLParen:
      case TokenKind::kLSquare:
      case TokenKind::kLBrace:
        ++depth;
        break;
      case TokenKind::kRParen:
      case TokenKind::kRSquare:
      case TokenKind::kRBrace:
        --depth;
        break;
      default:
        break;
    }
    ConsumeToken();
  }
}

void Parser::ConsumeGnuAttrs(const std::vector<ParsedGnuAttr>& attrs,
                             GnuLayoutAttrs* layout, GnuDeclAttrs* decl) {
  GnuDeclAttrs* out = decl;
  for (const ParsedGnuAttr& attr : attrs) {
    std::string_view name =
        attr.name != nullptr ? attr.name->GetName() : std::string_view{};
    switch (LookupGnuAttr(name)) {
      case GnuAttrKind::kUnknown:
        Diag(attr.loc, diag::warn_unknown_attribute_ignored) << name;
        break;
      case GnuAttrKind::kPacked:
        if (layout != nullptr) {
          layout->packed = true;  // consumed: layout semantics (phase 1)
        } else {
          Diag(attr.loc, diag::warn_attribute_ignored) << name;
        }
        break;
      case GnuAttrKind::kAligned:
        if (layout != nullptr) {
          if (std::optional<uint64_t> n = EvalGnuAlignArg(attr)) {
            layout->align = std::max(layout->align, *n);
          }
        } else {
          Diag(attr.loc, diag::warn_attribute_ignored) << name;
        }
        break;
      case GnuAttrKind::kNoReturn:
      case GnuAttrKind::kUsed:
      case GnuAttrKind::kUnused:
        // Declaration attributes (phase 2): consumed at declaration
        // positions — attached to the Decl by ApplyGnuDeclAttrs — and
        // warned about everywhere else (statement / layout positions).
        if (out != nullptr) {
          switch (LookupGnuAttr(name)) {
            case GnuAttrKind::kNoReturn: out->noreturn = true; break;
            case GnuAttrKind::kUsed:     out->used = true; break;
            default:                     out->unused = true; break;
          }
          if (!out->loc.IsValid()) out->loc = attr.loc;
        } else {
          Diag(attr.loc, diag::warn_attribute_ignored) << name;
        }
        break;
      case GnuAttrKind::kIgnored:
        break;  // parse-and-drop is complete for these
    }
  }
}

void Parser::MaybeParseGNUAttributes() {
  if (!IsGnuAttributeStart(tok_.GetKind())) return;
  ConsumeGnuAttrs(ParseGNUAttributes(), nullptr, nullptr);
}

Parser::GnuLayoutAttrs Parser::MaybeParseLayoutGNUAttributes() {
  GnuLayoutAttrs out;
  if (!IsGnuAttributeStart(tok_.GetKind())) return out;
  ConsumeGnuAttrs(ParseGNUAttributes(), &out, nullptr);
  return out;
}

Parser::GnuDeclAttrs Parser::MaybeParseDeclGNUAttributes() {
  GnuDeclAttrs out;
  if (!IsGnuAttributeStart(tok_.GetKind())) return out;
  ConsumeGnuAttrs(ParseGNUAttributes(), nullptr, &out);
  return out;
}

void Parser::ApplyGnuDeclAttrs(Decl* decl, const GnuDeclAttrs& attrs) {
  if (!attrs.Any()) return;

  auto warn_ignored = [&](std::string_view name) {
    Diag(attrs.loc, diag::warn_attribute_ignored) << name;
  };

  if (decl == nullptr) {
    // An attribute-only declaration: nothing to attach to.
    if (attrs.noreturn) warn_ignored("noreturn");
    if (attrs.used) warn_ignored("used");
    if (attrs.unused) warn_ignored("unused");
    return;
  }

  if (auto* fd = decl->As<FunctionDecl>()) {
    if (attrs.noreturn) fd->SetNoreturn();
    if (attrs.used) fd->SetUsed();
    if (attrs.unused) fd->SetUnused();
  } else if (auto* vd = decl->As<VarDecl>()) {
    // `used`/`unused` apply to variables; `noreturn` does not.
    if (attrs.noreturn) warn_ignored("noreturn");
    if (attrs.used) vd->SetUsed();
    if (attrs.unused) vd->SetUnused();
  } else {
    if (attrs.noreturn) warn_ignored("noreturn");
    if (attrs.used) warn_ignored("used");
    if (attrs.unused) warn_ignored("unused");
  }
}

std::optional<uint64_t> Parser::EvalGnuAlignArg(const ParsedGnuAttr& attr) {
  if (!attr.has_args) {
    // `__attribute__((aligned))`: the largest useful alignment — GCC's
    // __BIGGEST_ALIGNMENT__ is 16 on x86-64.
    return 16;
  }
  if (attr.align_arg == nullptr) return std::nullopt;  // already diagnosed
  std::optional<ICEValue> v = sema_.EvaluateICE(attr.align_arg);
  if (!v) {
    Diag(attr.loc, diag::err_expr_not_ice);
    return std::nullopt;
  }
  const uint64_t n = v->is_unsigned || v->value > 0
                         ? static_cast<uint64_t>(v->value)
                         : 0u;
  if (n == 0 || (n & (n - 1)) != 0) {
    Diag(attr.loc, diag::err_alignment_not_power_of_two);
    return std::nullopt;
  }
  return n;
}

void Parser::CheckGnuPackedFields(RecordDecl* record, SourceLocation loc) {
  // GCC packs bit-fields across allocation-unit boundaries inside packed
  // records — a layout rule bcc does not model. Refuse instead of
  // mis-laying-out (docs/design/attribute.md phase 1 scope).
  if (record == nullptr || !record->IsCompleteDefinition()) return;
  bool any_packed = record->IsPacked();
  if (!any_packed) {
    for (const FieldDecl* fd : record->GetFields()) {
      if (fd->IsPacked()) {
        any_packed = true;
        break;
      }
    }
  }
  if (!any_packed) return;
  // An under-aligned atomic cannot use the target's lock-free operations.
  auto contains_atomic = [](auto&& self, QualType t) -> bool {
    if (t.GetCanonical().HasAtomic()) return true;
    if (t->IsArrayType()) return self(self, t->GetArrayElementType());
    if (auto* rt = t->AsCanonical<RecordType>()) {
      for (const auto* sub : rt->GetDecl()->GetFields())
        if (self(self, sub->GetType())) return true;
    }
    return false;
  };
  for (const auto* field : record->GetFields()) {
    if ((field->IsPacked() || record->IsPacked()) &&
        contains_atomic(contains_atomic, field->GetType())) {
      Diag(field->GetLocation(), diag::err_atomic_operation)
          << "packed atomic members are unsupported";
      return;
    }
  }
  for (const FieldDecl* fd : record->GetFields()) {
    if (fd->IsBitField()) {
      Diag(loc, diag::err_codegen_cannot_compile)
          << "packed record containing bit-fields";
      return;
    }
  }
}

//===----------------------------------------------------------------------===//
// Declaration specifiers.
//===----------------------------------------------------------------------===//

bool Parser::IsDeclarationSpecifier() {
  switch (tok_.GetKind()) {
    case TokenKind::kTypedef:
    case TokenKind::kExtern:
    case TokenKind::kStatic:
    case TokenKind::kAuto:
    case TokenKind::kRegister:
    case TokenKind::kInline:
    case TokenKind::kNoreturn:
    case TokenKind::kAlignas:
      return true;
    default:
      return IsTypeSpecifierStart(tok_);
  }
}

bool Parser::IsTypeSpecifierStart(const Token& tok) {
  switch (tok.GetKind()) {
    case TokenKind::kVoid:
    case TokenKind::kChar:
    case TokenKind::kShort:
    case TokenKind::kInt:
    case TokenKind::kLong:
    case TokenKind::kFloat:
    case TokenKind::kDouble:
    case TokenKind::kSigned:
    case TokenKind::kUnsigned:
    case TokenKind::kBool:
    case TokenKind::kComplex:
    case TokenKind::kStruct:
    case TokenKind::kUnion:
    case TokenKind::kEnum:
    case TokenKind::kConst:
    case TokenKind::kVolatile:
    case TokenKind::kRestrict:
    case TokenKind::kAtomic:
      return true;
    case TokenKind::kIdentifier:
      return sema_.IsTypeName(tok.GetIdentifierInfo());
    default:
      return false;
  }
}

void Parser::ParseDeclarationSpecifiers(DeclSpec& ds) {
  using SCS = DeclSpec::SCS;
  using TSW = DeclSpec::TSW;
  using TSS = DeclSpec::TSS;
  using TST = DeclSpec::TST;

  auto report = [&](SourceLocation loc, std::string_view spelling,
                    std::string_view prev) {
    if (spelling == prev) {
      Diag(loc, diag::err_duplicate_declspec) << spelling;
    } else {
      Diag(loc, diag::err_invalid_decl_spec_combination) << prev;
    }
  };

  for (;;) {
    std::string_view prev;
    SourceLocation loc = tok_.GetLocation();

    switch (tok_.GetKind()) {
      // Storage-class specifiers.
      case TokenKind::kTypedef:
        if (!ds.SetStorageClass(SCS::kTypedef, loc, prev)) {
          report(loc, "typedef", prev);
        }
        break;
      case TokenKind::kExtern:
        if (!ds.SetStorageClass(SCS::kExtern, loc, prev)) {
          report(loc, "extern", prev);
        }
        break;
      case TokenKind::kStatic:
        if (!ds.SetStorageClass(SCS::kStatic, loc, prev)) {
          report(loc, "static", prev);
        }
        break;
      case TokenKind::kAuto:
        if (!ds.SetStorageClass(SCS::kAuto, loc, prev)) {
          report(loc, "auto", prev);
        }
        break;
      case TokenKind::kRegister:
        if (!ds.SetStorageClass(SCS::kRegister, loc, prev)) {
          report(loc, "register", prev);
        }
        break;

      // Function specifiers.
      case TokenKind::kInline:
        ds.SetInline(loc);
        break;
      case TokenKind::kNoreturn:
        ds.SetNoreturn(loc);
        break;

      // Type qualifiers.
      case TokenKind::kConst:
        ds.SetTypeQual(Qualifiers::kConst, loc);
        break;
      case TokenKind::kVolatile:
        ds.SetTypeQual(Qualifiers::kVolatile, loc);
        break;
      case TokenKind::kRestrict:
        ds.SetTypeQual(Qualifiers::kRestrict, loc);
        break;
      case TokenKind::kAtomic: {
        ConsumeToken();
        if (!TokIs(TokenKind::kLParen)) {
          ds.SetTypeQual(Qualifiers::kAtomic, loc);
          continue;
        }
        BalancedDelimiterTracker parens(*this, TokenKind::kLParen);
        parens.ConsumeOpen();
        QualType type = ParseTypeName();
        parens.ConsumeClose();
        if (!ds.SetTypeSpecType(TST::kAtomic, loc, prev)) {
          report(loc, "_Atomic", prev);
        } else {
          ds.SetAtomicType(type);
        }
        continue;
      }

      // _Alignas ( type-name | constant-expression ): parsed and ignored.
      case TokenKind::kAlignas: {
        ConsumeToken();
        if (TokIs(TokenKind::kLParen)) {
          ConsumeToken();
          SkipUntil({TokenKind::kRParen});
        } else {
          Diag(tok_, diag::err_expected) << "'('";
        }
        continue;
      }

      // Type-specifier width/sign.
      case TokenKind::kShort:
        if (!ds.SetTypeSpecWidth(TSW::kShort, loc, prev)) {
          report(loc, "short", prev);
        }
        break;
      case TokenKind::kLong:
        if (!ds.SetTypeSpecWidth(TSW::kLong, loc, prev)) {
          report(loc, "long", prev);
        }
        break;
      case TokenKind::kSigned:
        if (!ds.SetTypeSpecSign(TSS::kSigned, loc, prev)) {
          report(loc, "signed", prev);
        }
        break;
      case TokenKind::kUnsigned:
        if (!ds.SetTypeSpecSign(TSS::kUnsigned, loc, prev)) {
          report(loc, "unsigned", prev);
        }
        break;

      // Type specifiers.
      case TokenKind::kVoid:
        if (!ds.SetTypeSpecType(TST::kVoid, loc, prev)) {
          report(loc, "void", prev);
        }
        break;
      case TokenKind::kChar:
        if (!ds.SetTypeSpecType(TST::kChar, loc, prev)) {
          report(loc, "char", prev);
        }
        break;
      case TokenKind::kInt:
        if (!ds.SetTypeSpecType(TST::kInt, loc, prev)) {
          report(loc, "int", prev);
        }
        break;
      case TokenKind::kFloat:
        if (!ds.SetTypeSpecType(TST::kFloat, loc, prev)) {
          report(loc, "float", prev);
        }
        break;
      case TokenKind::kDouble:
        if (!ds.SetTypeSpecType(TST::kDouble, loc, prev)) {
          report(loc, "double", prev);
        }
        break;
      case TokenKind::kBool:
        if (!ds.SetTypeSpecType(TST::kBool, loc, prev)) {
          report(loc, "_Bool", prev);
        }
        break;

      case TokenKind::kStruct:
      case TokenKind::kUnion: {
        bool is_union = TokIs(TokenKind::kUnion);
        SourceLocation kw_loc = ConsumeToken();
        ParseStructUnionSpecifier(ds, kw_loc, is_union);
        continue;
      }
      case TokenKind::kEnum: {
        SourceLocation kw_loc = ConsumeToken();
        ParseEnumSpecifier(ds, kw_loc);
        continue;
      }

      case TokenKind::kIdentifier: {
        // A typedef-name acts as a type specifier — but only when no type
        // specifier has been seen yet (`T x;` vs `int T;`).
        if (ds.HasTypeSpecifier()) return;
        const IdentifierInfo* name = tok_.GetIdentifierInfo();
        if (!sema_.IsTypeName(name)) return;
        NamedDecl* d = sema_.LookupOrdinaryName(name);
        if (!ds.SetTypeSpecType(TST::kTypedefName, loc, prev)) {
          report(loc, name->GetName(), prev);
        } else {
          ds.SetTypedefDecl(d->As<TypedefDecl>());
        }
        break;
      }

      default:
        return;
    }
    ConsumeToken();
  }
}

//===----------------------------------------------------------------------===//
// struct / union / enum specifiers.
//===----------------------------------------------------------------------===//

void Parser::ParseStructUnionSpecifier(DeclSpec& ds, SourceLocation kw_loc,
                                       bool is_union) {
  // `struct __attribute__((packed)) S { ... }` — attributes between the
  // keyword and the tag.
  GnuLayoutAttrs attrs = MaybeParseLayoutGNUAttributes();

  const IdentifierInfo* name = nullptr;
  SourceLocation name_loc;
  if (TokIs(TokenKind::kIdentifier)) {
    name = tok_.GetIdentifierInfo();
    name_loc = ConsumeToken();
  }

  // `struct S __attribute__((packed)) { ... }` — attributes after the tag,
  // consumed before deciding the tag use kind.
  attrs.Merge(MaybeParseLayoutGNUAttributes());

  Sema::TagUseKind use;
  if (TokIs(TokenKind::kLBrace)) {
    use = Sema::TagUseKind::kDefinition;
  } else if (TokIs(TokenKind::kSemi)) {
    use = Sema::TagUseKind::kDeclaration;
  } else {
    use = Sema::TagUseKind::kReference;
  }

  if (!name && use != Sema::TagUseKind::kDefinition) {
    Diag(kw_loc, diag::err_illegal_decl_no_name)
        << (is_union ? "union" : "struct");
    return;
  }

  TagKind kind = is_union ? TagKind::kUnion : TagKind::kStruct;
  TagDecl* tag =
      sema_.ActOnTag(sema_.GetCurScope(), kind, use, kw_loc, name, name_loc);

  // The tag-level packed/aligned attributes (phase 1 layout semantics,
  // docs/design/attribute.md §4.5).
  if (RecordDecl* record = tag->As<RecordDecl>()) {
    if (attrs.packed) record->SetPacked();
    if (attrs.align != 0) record->SetAlignOverride(attrs.align);
  }

  if (TokIs(TokenKind::kLBrace)) {
    sema_.ActOnTagStartDefinition(tag);
    BalancedDelimiterTracker braces(*this, TokenKind::kLBrace);
    braces.ConsumeOpen();
    ParseStructDeclarationList(tag->As<RecordDecl>(), sema_.GetCurScope());
    braces.ConsumeClose();
    sema_.ActOnTagFinishDefinition(tag, braces.GetCloseLocation());
    CheckGnuPackedFields(tag->As<RecordDecl>(), kw_loc);
  }

  std::string_view prev;
  if (!ds.SetTypeSpecType(is_union ? DeclSpec::TST::kUnion
                                   : DeclSpec::TST::kStruct,
                          kw_loc, prev)) {
    Diag(kw_loc, diag::err_invalid_decl_spec_combination) << prev;
    return;
  }
  ds.SetTagDecl(tag);
}

void Parser::ParseStructDeclarationList(RecordDecl* record,
                                        Scope* member_scope) {
  while (!TokIs(TokenKind::kRBrace) && !TokIs(TokenKind::kEOF)) {
    if (TokIs(TokenKind::kSemi)) {
      ConsumeToken();  // stray ';' between members
      continue;
    }
    if (TokIs(TokenKind::kStaticAssert)) {
      ParseStaticAssertDeclaration(nullptr);
      continue;
    }

    // GNU attributes may prefix a member declaration
    // (`__attribute__((x)) int field;`).
    MaybeParseGNUAttributes();

    if (!IsDeclarationSpecifier()) {
      Diag(tok_, diag::err_expected) << "member declaration";
      SkipUntil({TokenKind::kSemi});
      continue;
    }

    DeclSpec ds;
    ParseDeclarationSpecifiers(ds);

    // `struct { ... };` with no declarator: an anonymous struct/union member
    // (C11 6.7.2.1p13), or a member-less tag declaration.
    if (TokIs(TokenKind::kSemi)) {
      ConsumeToken();
      TagDecl* inner = ds.GetTagDecl();
      if (inner && !inner->GetIdentifier() &&
          inner->GetKind() == DeclKind::kRecord) {
        Declarator anon(ds, DeclaratorContext::kMember);
        sema_.ActOnField(member_scope, record, anon, nullptr);
      } else if (!inner) {
        Diag(ds.GetBeginLoc(), diag::err_declaration_does_not_declare_anything);
      }
      continue;
    }

    for (;;) {
      Declarator d(ds, DeclaratorContext::kMember);
      GnuLayoutAttrs fattrs;
      if (!TokIs(TokenKind::kColon)) {
        ParseDeclarator(d);
        // GNU attributes after the member declarator
        // (`int x __attribute__((aligned(8)));`).
        fattrs = MaybeParseLayoutGNUAttributes();
      }

      Expr* bit_width = nullptr;
      if (TryConsumeToken(TokenKind::kColon)) {
        ExprResult width = ParseConstantExpression();
        if (width.IsUsable()) bit_width = width.Get();
      }

      FieldDecl* field =
          sema_.ActOnField(member_scope, record, d, bit_width);
      if (field != nullptr) {
        // Field-level packed/aligned (phase 1 layout semantics).
        if (fattrs.packed) field->SetPacked();
        if (fattrs.align != 0) field->SetAlignOverride(fattrs.align);
        if ((fattrs.packed || record->IsPacked()) && field->IsBitField()) {
          Diag(field->GetLocation(), diag::err_codegen_cannot_compile)
              << "packed record containing bit-fields";
        }
      }

      if (!TryConsumeToken(TokenKind::kComma)) break;
    }
    ExpectAndConsumeSemi(diag::err_expected_semi_declaration);
  }
}

void Parser::ParseEnumSpecifier(DeclSpec& ds, SourceLocation kw_loc) {
  const IdentifierInfo* name = nullptr;
  SourceLocation name_loc;
  if (TokIs(TokenKind::kIdentifier)) {
    name = tok_.GetIdentifierInfo();
    name_loc = ConsumeToken();
  }

  Sema::TagUseKind use;
  if (TokIs(TokenKind::kLBrace)) {
    use = Sema::TagUseKind::kDefinition;
  } else if (TokIs(TokenKind::kSemi)) {
    use = Sema::TagUseKind::kDeclaration;
  } else {
    use = Sema::TagUseKind::kReference;
  }

  if (!name && use != Sema::TagUseKind::kDefinition) {
    Diag(kw_loc, diag::err_illegal_decl_no_name) << "enum";
    return;
  }

  TagDecl* tag = sema_.ActOnTag(sema_.GetCurScope(), TagKind::kEnum, use,
                                kw_loc, name, name_loc);

  if (TokIs(TokenKind::kLBrace)) {
    sema_.ActOnTagStartDefinition(tag);
    ParseEnumBody(tag->As<EnumDecl>());
    sema_.ActOnTagFinishDefinition(tag, tok_.GetLocation());
  }

  std::string_view prev;
  if (!ds.SetTypeSpecType(DeclSpec::TST::kEnum, kw_loc, prev)) {
    Diag(kw_loc, diag::err_invalid_decl_spec_combination) << prev;
    return;
  }
  ds.SetTagDecl(tag);
}

void Parser::ParseEnumBody(EnumDecl* enum_decl) {
  BalancedDelimiterTracker braces(*this, TokenKind::kLBrace);
  braces.ConsumeOpen();

  EnumConstantDecl* last = nullptr;
  while (!TokIs(TokenKind::kRBrace) && !TokIs(TokenKind::kEOF)) {
    if (!TokIs(TokenKind::kIdentifier)) {
      Diag(tok_, diag::err_expected_ident);
      SkipUntil({TokenKind::kRBrace}, kStopBeforeMatch);
      break;
    }
    const IdentifierInfo* name = tok_.GetIdentifierInfo();
    SourceLocation id_loc = ConsumeToken();

    Expr* value = nullptr;
    if (TryConsumeToken(TokenKind::kEqual)) {
      ExprResult v = ParseConstantExpression();
      if (v.IsUsable()) value = v.Get();
    }

    EnumConstantDecl* ec = sema_.ActOnEnumConstant(
        sema_.GetCurScope(), enum_decl, last, id_loc, name, value);
    if (ec) last = ec;

    if (!TryConsumeToken(TokenKind::kComma)) break;
    // A trailing comma before '}' is valid C99/C11.
  }

  braces.ConsumeClose();
}

//===----------------------------------------------------------------------===//
// _Static_assert.
//===----------------------------------------------------------------------===//

void Parser::ParseStaticAssertDeclaration(std::vector<Decl*>* out) {
  SourceLocation kw_loc = ConsumeToken();  // _Static_assert

  BalancedDelimiterTracker parens(*this, TokenKind::kLParen);
  if (parens.ConsumeOpen()) {
    Diag(tok_, diag::err_expected) << "'('";
    SkipUntil({TokenKind::kSemi});
    return;
  }

  ExprResult cond = ParseConstantExpression();

  std::string message;
  if (TryConsumeToken(TokenKind::kComma)) {
    if (IsStringLiteralKind(tok_.GetKind())) {
      ExprResult msg = ParseStringLiteralExpression();
      if (msg.IsUsable()) {
        if (const auto* sl = msg.Get()->As<StringLiteral>()) {
          message = std::string(sl->GetBytes());
        }
      }
    } else {
      Diag(tok_, diag::err_static_assert_expected_string);
      SkipUntil({TokenKind::kRParen}, kStopBeforeMatch);
    }
  }

  parens.ConsumeClose();
  ExpectAndConsumeSemi(diag::err_expected_semi_declaration);

  if (!cond.IsUsable()) return;
  DeclResult r = sema_.ActOnStaticAssert(kw_loc, cond.Get(),
                                         std::move(message));
  if (out && r.IsUsable()) out->push_back(r.Get());
}

//===----------------------------------------------------------------------===//
// Declaration groups and simple declarations.
//===----------------------------------------------------------------------===//

std::vector<Decl*> Parser::ParseDeclGroup(DeclSpec& ds,
                                          DeclaratorContext context,
                                          SourceLocation* decl_end,
                                          bool allow_function_def) {
  std::vector<Decl*> decls;

  // Declaration attributes from every grammar position — prefix (before
  // the specifiers, drained here), mid (between specifiers and
  // declarator) and postfix (after the declarator) — attach to the first
  // declarator's declaration.
  GnuDeclAttrs dattrs = prefix_attrs_;
  prefix_attrs_ = {};

  // GNU attributes between the specifiers and the declarator. GCC applies
  // attributes trailing a struct definition to the record
  // (`struct S { ... } __attribute__((packed));`); at other mid positions
  // they attach to the declaration.
  if (IsGnuAttributeStart(tok_.GetKind())) {
    TagDecl* tag = ds.GetTagDecl();
    if (RecordDecl* rd = tag ? tag->As<RecordDecl>() : nullptr) {
      GnuLayoutAttrs lattrs = MaybeParseLayoutGNUAttributes();
      if (lattrs.packed) rd->SetPacked();
      if (lattrs.align != 0) rd->SetAlignOverride(lattrs.align);
      CheckGnuPackedFields(rd, rd->GetLocation());
    } else {
      dattrs.Merge(MaybeParseDeclGNUAttributes());
    }
    if (TokIs(TokenKind::kSemi)) {
      // `struct S { ... } __attribute__((packed));` — a specifier-only
      // declaration; the record consumed the layout attributes above.
      SourceLocation semi_loc = ConsumeToken();
      if (decl_end) *decl_end = semi_loc;
      DeclResult r =
          sema_.ActOnEmptyDeclaration(sema_.GetCurScope(), ds, semi_loc);
      if (r.IsUsable()) decls.push_back(r.Get());
      ApplyGnuDeclAttrs(nullptr, dattrs);
      return decls;
    }
  }

  Declarator d(ds, context);
  ParseDeclarator(d);
  // GNU attributes after the declarator (`int f(void)
  // __attribute__((x));`) attach to the declaration.
  dattrs.Merge(MaybeParseDeclGNUAttributes());

  // Function definition: a function declarator directly followed by '{'.
  if (allow_function_def && d.IsFunctionDeclarator() && !d.GetChunks().empty()) {
    if (TokIs(TokenKind::kLBrace)) {
      if (Decl* fn = ParseFunctionDefinition(d)) {
        ApplyGnuDeclAttrs(fn, dattrs);
        decls.push_back(fn);
      }
      if (decl_end) *decl_end = tok_.GetLocation();
      return decls;
    }
    // K&R parameter declarations between ')' and '{'.
    if (IsDeclarationSpecifier() && !TokIs(TokenKind::kSemi)) {
      Diag(tok_, diag::err_knr_definition_unsupported);
      SkipUntil({TokenKind::kLBrace}, kStopBeforeMatch);
      if (TokIs(TokenKind::kLBrace)) {
        ConsumeToken();
        SkipUntil({TokenKind::kRBrace});
      }
      return decls;
    }
  }

  auto process_declarator = [&](Declarator& declarator,
                                const GnuDeclAttrs& attrs) {
    DeclResult r = sema_.ActOnDeclarator(sema_.GetCurScope(), declarator);
    if (r.IsUsable()) ApplyGnuDeclAttrs(r.Get(), attrs);

    if (TokIs(TokenKind::kEqual)) {
      ConsumeToken();
      ExprResult init = ParseInitializer();
      if (r.IsUsable() && init.IsUsable()) {
        sema_.AddInitializerToDecl(r.Get(), init.Get());
      }
    }

    if (r.IsUsable()) {
      sema_.FinalizeDeclaration(r.Get());
      decls.push_back(r.Get());
    }
  };

  process_declarator(d, dattrs);
  while (TryConsumeToken(TokenKind::kComma)) {
    Declarator next(ds, context);
    ParseDeclarator(next);
    process_declarator(next, MaybeParseDeclGNUAttributes());
  }

  if (decl_end) *decl_end = tok_.GetLocation();

  if (TokIs(TokenKind::kLBrace) && d.IsFunctionDeclarator()) {
    // `int f(), g() {}` — a body after a declarator list.
    Diag(tok_, diag::err_expected_fn_body);
    ConsumeToken();
    SkipUntil({TokenKind::kRBrace});
    return decls;
  }

  ExpectAndConsumeSemi(diag::err_expected_semi_declaration);
  return decls;
}

std::vector<Decl*> Parser::ParseSimpleDeclaration(DeclaratorContext context,
                                                  SourceLocation* decl_end) {
  if (TokIs(TokenKind::kStaticAssert)) {
    std::vector<Decl*> decls;
    ParseStaticAssertDeclaration(&decls);
    if (decl_end) *decl_end = tok_.GetLocation();
    return decls;
  }

  // GNU attributes may prefix the specifiers at block scope / for-inits
  // — attached to the declarator below.
  prefix_attrs_ = MaybeParseDeclGNUAttributes();

  DeclSpec ds;
  ParseDeclarationSpecifiers(ds);

  if (TokIs(TokenKind::kSemi)) {
    SourceLocation semi_loc = ConsumeToken();
    if (decl_end) *decl_end = semi_loc;
    DeclResult r =
        sema_.ActOnEmptyDeclaration(sema_.GetCurScope(), ds, semi_loc);
    std::vector<Decl*> decls;
    if (r.IsUsable()) decls.push_back(r.Get());
    // No declarator to attach the prefix attributes to.
    ApplyGnuDeclAttrs(nullptr, prefix_attrs_);
    prefix_attrs_ = {};
    return decls;
  }

  return ParseDeclGroup(ds, context, decl_end, /*allow_function_def=*/false);
}

//===----------------------------------------------------------------------===//
// Declarators.
//===----------------------------------------------------------------------===//

void Parser::ParseDeclarator(Declarator& d) {
  if (TokIs(TokenKind::kStar)) {
    SourceLocation star_loc = ConsumeToken();
    uint8_t quals = 0;
    for (;;) {
      if (TokIs(TokenKind::kConst)) {
        quals |= Qualifiers::kConst;
      } else if (TokIs(TokenKind::kVolatile)) {
        quals |= Qualifiers::kVolatile;
      } else if (TokIs(TokenKind::kRestrict)) {
        quals |= Qualifiers::kRestrict;
      } else if (TokIs(TokenKind::kAtomic)) {
        quals |= Qualifiers::kAtomic;
      } else {
        break;
      }
      ConsumeToken();
    }
    ParseDeclarator(d);
    // Pointer chunks wrap everything parsed on the inside, so they are added
    // after the inner chunks (outermost last).
    d.AddChunk(DeclaratorChunk::MakePointer(quals, star_loc));
    return;
  }
  ParseDirectDeclarator(d);
}

void Parser::ParseDirectDeclarator(Declarator& d) {
  if (TokIs(TokenKind::kIdentifier)) {
    const IdentifierInfo* id = tok_.GetIdentifierInfo();
    if (d.GetContext() != DeclaratorContext::kTypeName) {
      d.SetIdentifier(id, ConsumeToken());
    } else {
      // A type-name has no declarator-id; an identifier here is an error the
      // caller will report when it fails to find the closing token.
      Diag(tok_, diag::err_unexpected_typedef_ident) << id->GetName();
      ConsumeToken();
      d.SetInvalid();
    }
  } else if (TokIs(TokenKind::kLParen)) {
    ParseParenDeclarator(d);
  } else {
    // No identifier: fine for abstract declarators (type-names, parameters);
    // otherwise the declaration is missing its name — the caller diagnoses
    // via Sema (declaration does not declare anything) or here for members.
    d.SetIdentifier(nullptr, tok_.GetLocation());
  }

  // Postfix declarator chunks bind tighter than any pointer prefix; they are
  // added first (innermost first).
  for (;;) {
    if (TokIs(TokenKind::kLParen)) {
      SourceLocation lparen = ConsumeToken();
      ParseFunctionDeclarator(d, lparen);
    } else if (TokIs(TokenKind::kLSquare)) {
      ParseBracketDeclarator(d);
    } else {
      return;
    }
  }
}

void Parser::ParseParenDeclarator(Declarator& d) {
  SourceLocation lparen = ConsumeToken();

  // '(' in a direct-declarator is either a grouping paren or a parameter
  // list of an omitted-name function declarator (abstract declarators like
  // `int(int)`). It is a parameter list if it starts with ')' or a
  // declaration specifier.
  if (TokIs(TokenKind::kRParen) || IsDeclarationSpecifier()) {
    d.SetIdentifier(nullptr, lparen);
    ParseFunctionDeclarator(d, lparen);
    return;
  }

  ParseDeclarator(d);

  if (!TryConsumeToken(TokenKind::kRParen)) {
    Diag(tok_, diag::err_expected_rparen);
    Diag(lparen, diag::note_to_match_this_lparen);
    SkipUntil({TokenKind::kRParen});
  }
}

void Parser::ParseFunctionDeclarator(Declarator& d, SourceLocation lparen) {
  std::vector<DeclaratorChunk::ParamInfo> params;
  bool is_variadic = false;
  bool has_proto = false;

  ParseScope proto_scope(this, Scope::kFnProto | Scope::kDecl);

  if (TokIs(TokenKind::kRParen)) {
    // `()` — unprototyped.
  } else if (TokIs(TokenKind::kIdentifier) &&
             !sema_.IsTypeName(tok_.GetIdentifierInfo())) {
    // K&R identifier list `f(a, b)`: parsed, but definitions using it are
    // rejected later; the type is unprototyped.
    while (TokIs(TokenKind::kIdentifier)) {
      ConsumeToken();
      if (!TryConsumeToken(TokenKind::kComma)) break;
    }
  } else {
    has_proto = true;
    ParseParameterDeclarationClause(params, is_variadic, proto_scope.Get());
  }

  if (!TryConsumeToken(TokenKind::kRParen)) {
    Diag(tok_, diag::err_expected_rparen);
    Diag(lparen, diag::note_to_match_this_lparen);
    SkipUntil({TokenKind::kRParen});
  }

  d.AddChunk(DeclaratorChunk::MakeFunction(has_proto, is_variadic,
                                           std::move(params), lparen));
}

void Parser::ParseParameterDeclarationClause(
    std::vector<DeclaratorChunk::ParamInfo>& params, bool& is_variadic,
    Scope* proto_scope) {
  bool first = true;
  for (;;) {
    if (TokIs(TokenKind::kEllipsis)) {
      ConsumeToken();
      is_variadic = true;
      return;
    }

    if (!IsDeclarationSpecifier()) {
      Diag(tok_, diag::err_parameter_requires_type);
      SkipUntil({TokenKind::kRParen}, kStopBeforeMatch);
      return;
    }

    DeclSpec ds;
    ParseDeclarationSpecifiers(ds);
    Declarator d(ds, DeclaratorContext::kPrototype);
    ParseDeclarator(d);

    // `(void)` — a prototype with no parameters (C11 6.7.6.3p10).
    if (first && !d.HasName() && d.GetChunks().empty() &&
        ds.GetTypeSpecType() == DeclSpec::TST::kVoid &&
        ds.GetTypeQuals() == 0 && TokIs(TokenKind::kRParen)) {
      return;
    }
    if (!first && !d.HasName() && d.GetChunks().empty() &&
        ds.GetTypeSpecType() == DeclSpec::TST::kVoid) {
      Diag(ds.GetTypeSpecLoc(), diag::err_void_only_param);
      if (!TryConsumeToken(TokenKind::kComma)) return;
      continue;
    }

    ParmVarDecl* param = sema_.ActOnParamDeclarator(proto_scope, d);
    params.push_back({d.GetIdentifier(), d.GetIdentifierLoc(), param});
    first = false;

    if (!TryConsumeToken(TokenKind::kComma)) return;
  }
}

void Parser::ParseBracketDeclarator(Declarator& d) {
  BalancedDelimiterTracker brackets(*this, TokenKind::kLSquare);
  brackets.ConsumeOpen();

  bool has_static = TryConsumeToken(TokenKind::kStatic);
  uint8_t quals = 0;
  for (;;) {
    if (TokIs(TokenKind::kConst)) {
      quals |= Qualifiers::kConst;
    } else if (TokIs(TokenKind::kVolatile)) {
      quals |= Qualifiers::kVolatile;
    } else if (TokIs(TokenKind::kRestrict)) {
      quals |= Qualifiers::kRestrict;
    } else if (TokIs(TokenKind::kAtomic)) {
      quals |= Qualifiers::kAtomic;
    } else {
      break;
    }
    ConsumeToken();
  }
  if (!has_static) has_static = TryConsumeToken(TokenKind::kStatic);

  Expr* size = nullptr;
  bool is_star = false;
  if (TokIs(TokenKind::kStar) &&
      NextToken().GetKind() == TokenKind::kRSquare) {
    ConsumeToken();
    is_star = true;
  } else if (!TokIs(TokenKind::kRSquare)) {
    ExprResult size_result = ParseAssignmentExpression();
    if (size_result.IsUsable()) {
      size = size_result.Get();
    } else {
      SkipUntil({TokenKind::kRSquare}, kStopBeforeMatch);
    }
  }

  brackets.ConsumeClose();
  d.AddChunk(DeclaratorChunk::MakeArray(size, has_static, is_star, quals,
                                        brackets.GetOpenLocation()));
}

//===----------------------------------------------------------------------===//
// Type names.
//===----------------------------------------------------------------------===//

QualType Parser::ParseTypeName() {
  DeclSpec ds;
  ParseDeclarationSpecifiers(ds);
  if (!ds.HasTypeSpecifier() && ds.GetTypeQuals() == 0) {
    Diag(tok_, diag::err_typename_requires_specqual);
    return {};
  }
  Declarator d(ds, DeclaratorContext::kTypeName);
  ParseDeclarator(d);
  if (d.IsInvalid()) return {};
  return sema_.ActOnTypeName(d);
}

//===----------------------------------------------------------------------===//
// Function definitions.
//===----------------------------------------------------------------------===//

Decl* Parser::ParseFunctionDefinition(Declarator& d) {
  ParseScope fn_scope(this, Scope::kFn | Scope::kDecl);

  FunctionDecl* fd = sema_.ActOnStartOfFunctionDef(fn_scope.Get(), d);

  StmtResult body = ParseCompoundStatement(Scope::kDecl);

  sema_.ActOnFinishFunctionBody(fd, body.IsUsable() ? body.Get() : nullptr);
  return fd;
}

}  // namespace bcc

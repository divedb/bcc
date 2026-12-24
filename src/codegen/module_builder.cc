#include "bcc/codegen/module_builder.hh"

#include "codegen_module.hh"

namespace bcc::codegen {

bool EmitModule(ASTContext& ctx, DiagnosticsEngine& diags, ir::Module& module) {
  if (diags.HasErrors()) return false;
  CodeGenModule cgm(ctx, diags, module);
  cgm.EmitTranslationUnit();
  return !diags.HasErrors();
}

}  // namespace bcc::codegen

#pragma once

namespace bcc {

class ASTContext;
class DiagnosticsEngine;

namespace ir {
class Module;
}

namespace codegen {

/// Lower a semantically checked translation unit into an empty module.
/// Returns false on errors. The caller owns the module and should discard
/// any partial IR on failure.
[[nodiscard]] bool EmitModule(ASTContext& ctx, DiagnosticsEngine& diags,
                              ir::Module& module);

}  // namespace codegen
}  // namespace bcc

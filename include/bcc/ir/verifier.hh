#pragma once

#include <string>
#include <vector>

namespace bcc::ir {

class Function;
class Module;

/// \brief Knobs for the IR checker. Defaults check structural validity
///        only. (Design: docs/llvm_comparison/opt/infra/ir-verifier.md;
///        Wave 0 delivers every dominance-free check — V1–V10, V13, the
///        structural part of V11, the cross-function part of V12, W1 and
///        the forward use-list audit. The dominance sub-checks of
///        V11/V12 arrive with ir::DominatorTree in Wave 1.)
struct VerifyOptions {
  /// W1: allocas must sit at the top of the entry block (bcc's codegen
  /// contract, not IR legality). Messages are prefixed "warning: ".
  bool warn_alloca_position = false;
  /// V14 (forward half): cross-check every use-list entry against its
  /// operand slot. Debug aid; off by default.
  bool debug_check_use_lists = false;
};

/// \brief Verifies one module: name uniqueness, global initializers, and
///        every function. Returns one message per violated invariant;
///        empty means valid. Message format: "<function>: <block>:
///        <message>" (function-level) / "module: <message>" (module
///        level); warnings carry a "warning: " prefix.
///
/// Pure reader — never mutates the IR, never aborts. bcc_ir deliberately
/// does not depend on bcc_basic, so messages are strings, not
/// DiagnosticsEngine diagnostics.
std::vector<std::string> VerifyModule(const Module& m,
                                       const VerifyOptions& opts = {});

/// \brief Verifies one function (declarations are trivially valid).
std::vector<std::string> VerifyFunction(const Function& f,
                                         const VerifyOptions& opts = {});

}  // namespace bcc::ir

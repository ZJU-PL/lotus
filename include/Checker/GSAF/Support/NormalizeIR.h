#pragma once

namespace llvm {
class Module;
}

namespace lotus::gsaf {

/// Run IR normalization and lowering passes before GVFG construction and GSAF
/// analysis. Returns true if the module was modified.
bool normalizeModuleForGSAF(llvm::Module &module);

} // namespace lotus::gsaf

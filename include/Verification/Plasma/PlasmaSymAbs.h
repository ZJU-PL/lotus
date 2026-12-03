//===-- Verification/Plasma/PlasmaSymAbs.h ------------------------------------===//
//
// Public API for the SymAbsAI-backed Plasma helper.
//
// This is intentionally narrower than the migrated Plasma engine: it uses
// SymAbsAI as a whole-block transfer engine on a single function's
// CFG. Calls are interpreted by SymAbsAI's own transformers and
// ModuleContext, not by Plasma's interprocedural call-summary machinery.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/SymAbs/PlasmaSymAbsOptions.h"

#include "llvm/ADT/ArrayRef.h"

#include <memory>

namespace llvm {
class BasicBlock;
class Function;
class Module;
} // namespace llvm

namespace symabs_ai {
class AbstractValue;
} // namespace symabs_ai

namespace lotus {
namespace plasma {

using SymAbsState = std::shared_ptr<symabs_ai::AbstractValue>;

/// Run the intraprocedural SymAbsAI-backed helper for one function
/// and compute the abstract state at `target` (after phi nodes in `target`).
///
/// Returns a null state for bottom/unreachable.
SymAbsState analyzeSymAbsTo(const llvm::Module &M, const llvm::Function &F,
                            const llvm::BasicBlock &target,
                            const PlasmaSymAbsOptions &options = {});

/// Convenience wrapper: reachability query using the selected abstract domain.
bool isReachableSymAbs(const llvm::Module &M, const llvm::Function &F,
                       const llvm::BasicBlock &target,
                       const PlasmaSymAbsOptions &options = {});

/// Compute the abstract state at the procedure exit (the synthetic EXIT node).
SymAbsState analyzeSymAbsToReturn(const llvm::Module &M,
                                  const llvm::Function &F,
                                  const PlasmaSymAbsOptions &options = {});

/// Run top-down CLAM-aligned interprocedural SymAbsAI analysis from \p entries
/// and return the abstract state at \p target in \p targetFunc.
SymAbsState analyzeSymAbsInterproceduralTo(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const llvm::BasicBlock &target,
    const PlasmaSymAbsOptions &options = {});

/// Run top-down CLAM-aligned interprocedural SymAbsAI analysis from \p entries
/// and return the abstract state at exit of \p targetFunc.
SymAbsState analyzeSymAbsInterproceduralToReturn(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const PlasmaSymAbsOptions &options = {});

} // namespace plasma
} // namespace lotus


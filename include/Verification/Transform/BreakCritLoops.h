/**
 * @file BreakCritLoops.h
 * @brief Pass for breaking critical loops for better slicing
 */

#pragma once

#include "llvm/IR/PassManager.h"

namespace llvm {
class Function;
} // namespace llvm

namespace lotus {
namespace verification {
namespace transform {

/**
 * @class BreakCritLoopsPass
 * @brief Breaks critical loops for better slicing and control dependence
 * analysis
 *
 * This pass identifies basic blocks that jump back to themselves via critical
 * edges (from simplifycfg pass) and splits these blocks to improve control
 * dependence computation. This is useful before running PDG-based slicing.
 */
class BreakCritLoopsPass : public llvm::PassInfoMixin<BreakCritLoopsPass> {
public:
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &FAM);
};

} // namespace transform
} // namespace verification
} // namespace lotus


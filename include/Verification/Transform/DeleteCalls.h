/**
 * @file DeleteCalls.h
 * @brief Pass for deleting specific function calls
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
 * @class DeleteCallsPass
 * @brief Deletes direct calls to specified functions
 *
 * This pass:
 * - Removes calls to functions specified via command-line option
 * - Replaces return values with UndefValue
 * - Useful for removing unwanted function calls during verification
 */
class DeleteCallsPass : public llvm::PassInfoMixin<DeleteCallsPass> {
public:
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &FAM);
};

} // namespace transform
} // namespace verification
} // namespace lotus


// NameBlock pass assigns names to unnamed basic blocks for debugging purposes.
// This helps with debugging and analysis by ensuring all blocks have readable
// names.

#include "Transform/NameBlock.h"

#include <llvm/ADT/Twine.h>

#define DEBUG_TYPE "name-block"

// New Pass Manager entry point. Assigns names to all unnamed basic blocks.
PreservedAnalyses NameBlockPass::run(Module &M, ModuleAnalysisManager &) {
  for (auto &F : M) {
    if (F.isDeclaration())
      continue;
    unsigned BI = 0;
    for (auto &B : F) {
      if (!B.hasName())
        B.setName(Twine("B") + Twine(++BI));
    }
  }
  // Naming blocks doesn't affect analyses
  return PreservedAnalyses::all();
}
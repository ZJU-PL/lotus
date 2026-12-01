#pragma once

#include "Analysis/CallGraph/Resolvers/FPA/MLTADFPass.h"

#include <set>

namespace lotus {
namespace fpa {

class KELPPass : public MLTADFPass {
private:
  std::set<llvm::CallInst *> simpleIndCalls;
  std::set<llvm::Function *> confinedAddrTakenFuncs;

public:
  KELPPass(GlobalContext *Ctx_) : MLTADFPass(Ctx_) { ID = "kelp analysis"; }

  bool doInitialization(llvm::Module *) override;
  bool doFinalization(llvm::Module *M) override;
  void analyzeIndCall(llvm::CallInst *CI, FuncSet *FS) override;
};

} // namespace fpa
} // namespace lotus

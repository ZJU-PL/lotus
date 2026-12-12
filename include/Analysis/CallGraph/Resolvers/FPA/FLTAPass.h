#pragma once

#include "Analysis/CallGraph/Resolvers/FPA/CallGraphPass.h"

namespace lotus {
namespace fpa {

class FLTAPass : public CallGraphPass {
public:
  llvm::DenseMap<size_t, FuncSet> MatchedFuncsMap;
  llvm::DenseMap<size_t, FuncSet> MatchedICallTypeMap;
  llvm::DenseMap<unsigned, llvm::SmallVector<llvm::Function *, 8>>
      NonVarArgAddrTakenByArity;
  llvm::SmallVector<llvm::Function *, 8> VarArgAddrTakenFuncs;
  bool AddrTakenIndexBuilt = false;

  FLTAPass(GlobalContext *Ctx_) : CallGraphPass(Ctx_) {
    ID = "first layer type analysis";
  }

  bool fuzzyTypeMatch(llvm::Type *Ty1, llvm::Type *Ty2, llvm::Module *M1,
                      llvm::Module *M2);
  void findCalleesWithType(llvm::CallInst *, FuncSet &);
  void analyzeIndCall(llvm::CallInst *CI, FuncSet *FS) override;
  bool doInitialization(llvm::Module *M) override;
};

} // namespace fpa
} // namespace lotus

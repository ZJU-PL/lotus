#pragma once

#include "Analysis/CallGraph/Resolvers/FPA/MLTAPass.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"

#include <set>

namespace lotus {
namespace fpa {

class MLTADFPass : public MLTAPass {
private:
  llvm::DenseSet<llvm::Instruction *> nonEscapeStores;

  bool resolveSFPImpl(llvm::Value *User, llvm::Value *V,
                      std::set<llvm::Function *> &callees,
                      std::set<llvm::Value *> &defUseSites,
                      std::set<llvm::Function *> &visitedFuncs,
                      llvm::SmallPtrSetImpl<llvm::Value *> &visitedValues);

public:
  MLTADFPass(GlobalContext *Ctx_) : MLTAPass(Ctx_) {
    ID = "data flow enhanced multi layer type analysis";
  }

  void typeConfineInStore(llvm::StoreInst *SI) override;
  void escapeFuncPointer(llvm::Value *PO, llvm::Instruction *I) override;

  bool resolveSFP(llvm::Value *User, llvm::Value *V,
                  std::set<llvm::Function *> &callees,
                  std::set<llvm::Value *> &defUseSites,
                  std::set<llvm::Function *> &visitedFuncs);
  bool justifyUsers(llvm::Value *value, llvm::Value *curUser);
};

} // namespace fpa
} // namespace lotus

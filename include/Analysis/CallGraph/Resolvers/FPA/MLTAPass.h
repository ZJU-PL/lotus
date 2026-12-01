#pragma once

#include "llvm/IR/Operator.h"

#include "Analysis/CallGraph/Resolvers/FPA/FLTAPass.h"

#include <list>
#include <map>
#include <set>
#include <utility>

namespace lotus {
namespace fpa {

using typeidx_t = std::pair<llvm::Type *, int>;
std::pair<llvm::Type *, int> typeidx_c(llvm::Type *Ty, int Idx);

using hashidx_t = std::pair<size_t, int>;
std::pair<size_t, int> hashidx_c(size_t Hash, int Idx);

class MLTAPass : public FLTAPass {
public:
  llvm::DenseMap<size_t, std::map<int, FuncSet>> typeIdxFuncsMap;
  std::map<size_t, std::map<int, std::set<hashidx_t>>> typeIdxPropMap;
  std::set<size_t> typeEscapeSet;
  std::set<size_t> typeCapSet;
  FuncSet StoredFuncs;
  std::map<llvm::Function *, std::map<llvm::Value *, llvm::Value *>>
      AliasStructPtrMap;

  MLTAPass(GlobalContext *Ctx_) : FLTAPass(Ctx_) {
    ID = "multi layer type analysis";
    Ctx->util.LoadElementsStructNameMap(Ctx->Modules);
  }

  void analyzeIndCall(llvm::CallInst *callInst, FuncSet *FS) override;
  bool doInitialization(llvm::Module *) override;

  void confineTargetFunction(llvm::Value *V, llvm::Function *F);
  bool typeConfineInInitializer(llvm::GlobalVariable *GV);
  bool typeConfineInFunction(llvm::Function *F);
  virtual void typeConfineInStore(llvm::StoreInst *SI);
  virtual void escapeFuncPointer(llvm::Value *PO, llvm::Instruction *I);
  bool typePropInFunction(llvm::Function *F);

  void collectAliasStructPtr(llvm::Function *F);

  bool getTargetsWithLayerType(size_t TyHash, int Idx, FuncSet &FS);

  bool isCompositeType(llvm::Type *Ty);
  llvm::Type *getFuncPtrType(llvm::Value *V);
  llvm::Value *recoverBaseType(llvm::Value *V);
  llvm::Function *getBaseFunction(llvm::Value *V);

  void escapeType(llvm::Value *V);
  void propagateType(llvm::Value *ToV, llvm::Type *FromTy, int Idx = -1);

  llvm::Type *getBaseType(llvm::Value *V, std::set<llvm::Value *> &Visited);
  llvm::Type *_getPhiBaseType(llvm::PHINode *PN,
                              std::set<llvm::Value *> &Visited);
  bool nextLayerBaseType(llvm::Value *V, std::list<typeidx_t> &TyList,
                         llvm::Value *&NextV, std::set<llvm::Value *> &Visited);
  bool getGEPLayerTypes(llvm::GEPOperator *GEP, std::list<typeidx_t> &TyList);
  bool getBaseTypeChain(std::list<typeidx_t> &Chain, llvm::Value *V,
                        bool &Complete);
  bool getDependentTypes(llvm::Type *Ty, int Idx, std::set<hashidx_t> &PropSet);
};

} // namespace fpa
} // namespace lotus

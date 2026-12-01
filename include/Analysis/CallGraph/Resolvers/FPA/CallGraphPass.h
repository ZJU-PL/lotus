#pragma once

#include "Analysis/CallGraph/Resolvers/FPA/Common.h"

#include <map>
#include <set>

#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

namespace lotus {
namespace fpa {

class CallGraphPass {
public:
  const char *ID;
  GlobalContext *Ctx;
  std::map<llvm::Module *, llvm::Type *> Int8PtrTy;
  std::map<llvm::Module *, llvm::Type *> IntPtrTy;
  std::map<llvm::Module *, const llvm::DataLayout *> DLMap;
  std::set<llvm::CallInst *> CallSet;
  std::set<llvm::CallInst *> ICallSet;
  std::set<llvm::CallInst *> VCallSet;
  std::set<llvm::CallInst *> MatchedICallSet;

  size_t MIdx;

  CallGraphPass(GlobalContext *Ctx_, const char *ID_ = nullptr)
      : ID(ID_), Ctx(Ctx_), MIdx(0) {}
  virtual ~CallGraphPass() = default;

  virtual bool doInitialization(llvm::Module *M);
  virtual bool doFinalization(llvm::Module *M);
  virtual bool doModulePass(llvm::Module *M);
  virtual void analyzeIndCall(llvm::CallInst *callInst, FuncSet *FS) = 0;

  void run(ModuleList &modules);
  void intersectFuncSets(FuncSet &FS1, FuncSet &FS2, FuncSet &FS);
  void unrollLoops(llvm::Function *F);
  bool isVirtualCall(llvm::CallInst *CI);
  bool isVirtualFunction(llvm::Function *F);
};

} // namespace fpa
} // namespace lotus

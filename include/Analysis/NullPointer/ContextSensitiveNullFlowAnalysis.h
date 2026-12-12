/** @file ContextSensitiveNullFlowAnalysis.h @brief Context-sensitive null flow analysis extending intra-procedural null flow. */
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Pass.h>

#include "Analysis/NullPointer/AliasAnalysisAdapter.h"
#include "Analysis/NullPointer/CallStringContext.h"

class DyckAliasAnalysis;
class NullEquivalenceAnalysis;

class ContextSensitiveNullFlowAnalysis : public llvm::ModulePass {
public:
  using Context = lotus::nullpointer::CallStringContext;

  struct ContextKey {
    llvm::Instruction *Inst = nullptr;
    Context Ctx;

    bool operator<(const ContextKey &Other) const {
      if (Inst != Other.Inst) {
        return Inst < Other.Inst;
      }
      return Ctx < Other.Ctx;
    }
  };

private:
  using InstCtxKey = std::pair<llvm::Instruction *, uint32_t>;

  DyckAliasAnalysis *DAA = nullptr;
  unsigned MaxContextDepth = 0;
  unsigned NumGlobalFacts = 0;
  unsigned NumSharedFacts = 0;

  llvm::DenseSet<const llvm::Function *> EntryFunctions;
  std::vector<Context> ContextPool;
  std::map<Context, uint32_t> ContextToId;
  llvm::DenseMap<InstCtxKey, llvm::BitVector> InFacts;
  llvm::DenseMap<llvm::Instruction *, llvm::SmallVector<uint32_t, 4>>
      ReachableContexts;
  llvm::DenseMap<const llvm::Function *,
                 std::unique_ptr<NullEquivalenceAnalysis>>
      Equivalence;
  llvm::DenseMap<llvm::Value *, unsigned> FactIds;
  llvm::DenseMap<const llvm::Function *, unsigned> FuncBitWidths;

  llvm::Value *canonicalizeValue(llvm::Value *V) const;

public:
  static char ID;

  ContextSensitiveNullFlowAnalysis();
  ~ContextSensitiveNullFlowAnalysis() override;

  void getAnalysisUsage(llvm::AnalysisUsage &AU) const override;
  bool runOnModule(llvm::Module &M) override;

  bool notNull(llvm::Value *Ptr, llvm::Instruction *Inst,
               const Context &Ctx) const;

  bool mayNullAcrossAllContexts(llvm::Value *Ptr,
                                llvm::Instruction *Inst) const;

  std::vector<Context> getReachableContexts(llvm::Instruction *Inst) const;

  std::string getContextString(const Context &Ctx) const;

  bool isEntryFunction(const llvm::Function *F) const;
};

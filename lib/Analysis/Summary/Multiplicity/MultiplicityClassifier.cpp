#include "Analysis/Summary/Multiplicity/MultiplicityClassifier.h"

#include "Alias/Infrastructure/Spec/AliasSpecManager.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>

namespace {

using namespace lotus::analysis::multiplicity;

bool isHeapAllocationFunction(
    const llvm::Function *function,
    const lotus::alias::AliasSpecManager &specs,
    llvm::DenseMap<const llvm::Function *, bool> &cache) {
  if (function == nullptr) {
    return false;
  }

  auto it = cache.find(function);
  if (it != cache.end()) {
    return it->second;
  }

  using lotus::alias::FunctionCategory;

  const auto category = specs.getCategory(function);
  const bool isHeap = category == FunctionCategory::Allocator ||
                      category == FunctionCategory::Reallocator;
  cache[function] = isHeap;
  return isHeap;
}

bool isLoopBearingFunction(llvm::Function &function) {
  if (function.empty()) {
    return false;
  }

  // Fast path for single-basic-block functions: a natural loop exists iff the
  // sole block has a self-edge.
  if (function.size() == 1) {
    const llvm::BasicBlock &entry = function.front();
    return llvm::is_contained(llvm::successors(&entry), &entry);
  }

  llvm::DominatorTree dominator_tree(function);
  llvm::LoopInfo loop_info;
  loop_info.analyze(dominator_tree);
  return loop_info.begin() != loop_info.end();
}

bool hasAtMostOneDirectCallSite(const llvm::Function &function) {
  unsigned count = 0;
  for (const llvm::Use &use : function.uses()) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
    if (call != nullptr && call->isCallee(&use)) {
      if (++count > 1) {
        return false;
      }
    }
  }
  return true;
}

} // namespace

namespace lotus {
namespace analysis {
namespace multiplicity {

MultiplicityResult classifyModuleMultiplicity(llvm::Module &M) {
  MultiplicityResult result;
  lotus::alias::AliasSpecManager specs;
  specs.initialize(M);

  llvm::DenseMap<const llvm::Function *, bool> heapAllocCache;

  for (llvm::GlobalVariable &global : M.globals()) {
    result.allocations[&global] = AllocationMultiplicity::Unique;
  }

  for (llvm::Function &function : M) {
    if (function.isDeclaration()) {
      continue;
    }

    bool computedLoops = false;
    bool hasLoop = false;
    auto functionHasLoops = [&]() -> bool {
      if (!computedLoops) {
        hasLoop = isLoopBearingFunction(function);
        computedLoops = true;
      }
      return hasLoop;
    };

    bool computedCallSites = false;
    bool atMostOneCallSite = false;
    auto functionHasAtMostOneCallSite = [&]() -> bool {
      if (!computedCallSites) {
        atMostOneCallSite = hasAtMostOneDirectCallSite(function);
        computedCallSites = true;
      }
      return atMostOneCallSite;
    };

    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
        result.allocations[alloca] = functionHasLoops()
                                         ? AllocationMultiplicity::Summary
                                         : AllocationMultiplicity::Unique;
        continue;
      }

      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }

      llvm::Function *callee = call->getCalledFunction();
      if (!isHeapAllocationFunction(callee, specs, heapAllocCache)) {
        continue;
      }

      auto *call_inst = llvm::dyn_cast<llvm::CallInst>(call);
      if (call_inst == nullptr) {
        result.allocations[call] = AllocationMultiplicity::Summary;
        continue;
      }

      if (functionHasLoops() || !functionHasAtMostOneCallSite()) {
        result.allocations[call_inst] = AllocationMultiplicity::Summary;
      } else {
        result.allocations[call_inst] = AllocationMultiplicity::Unique;
      }
    }
  }

  return result;
}

} // namespace multiplicity
} // namespace analysis
} // namespace lotus

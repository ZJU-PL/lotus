#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include "IR/ShadowMemSSA/ShadowMemSSA.h"
#include "ShadowMemIPOHelpers.h"

//===----------------------------------------------------------------------===//
/// @file IPRedundantLoadElimination.cpp
/// @brief Inter-procedural Redundant Load Elimination pass implementation
///===----------------------------------------------------------------------===//

namespace previrt {
namespace transforms {

using namespace llvm;
using namespace analysis;

static cl::opt<bool>
    OnlySingletonRLE("ip-rle-only-singleton",
                     cl::desc("IP RLE: consider only singleton memory regions"),
                     cl::Hidden, cl::init(true));

class IPRedundantLoadElimination : public ModulePass {
public:
  static char ID;

  IPRedundantLoadElimination() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    if (M.begin() == M.end())
      return false;

    const Function *ShadowLoadFn = M.getFunction("shadow.mem.load");
    if (!ShadowLoadFn || ShadowLoadFn->use_empty())
      return false;

    const bool SingletonOnly = OnlySingletonRLE;

    // Count qualifying (shadow.mem.load + LoadInst) pairs per BasicBlock via
    // use-list; only BBs with >= 2 qualifying loads can have redundancy.
    DenseMap<BasicBlock *, unsigned> BBLoadCount;
    DenseMap<Function *, unsigned> FuncCandBBCount;
    for (const User *U : ShadowLoadFn->users()) {
      const auto *CB = dyn_cast<CallBase>(U);
      if (!CB || CB->getCalledFunction() != ShadowLoadFn)
        continue;
      if (!detail::ShadowMemFnTable::matchesSingleton(
              CB, ShadowMemOp::MEM_SSA_LOAD, SingletonOnly))
        continue;
      auto NextIt = std::next(CB->getIterator());
      BasicBlock *BB = const_cast<BasicBlock *>(CB->getParent());
      if (NextIt == BB->end() || !isa<LoadInst>(&*NextIt))
        continue;
      unsigned &Cnt = BBLoadCount[BB];
      ++Cnt;
      if (Cnt == 2)
        ++FuncCandBBCount[BB->getParent()];
    }

    if (FuncCandBBCount.empty())
      return false;

    detail::ShadowMemFnTable Fns(M);
    unsigned NumRemoved = 0;
    DenseMap<std::pair<const Value *, const Value *>, LoadInst *> SeenLoads;

    auto processBB = [&](BasicBlock &BB, unsigned Remaining) {
      if (!SeenLoads.empty())
        SeenLoads.clear();

      for (auto It = BB.begin(), Et = BB.end(); It != Et && Remaining > 0;) {
        Instruction *I = &*It;
        auto *CB = dyn_cast<CallBase>(I);
        const Function *Callee = CB ? CB->getCalledFunction() : nullptr;

        if (!SeenLoads.empty() && I->mayWriteToMemory()) {
          if (!Callee || !Fns.isAnyShadowMemFn(Callee))
            SeenLoads.clear();
        }

        if (!CB || Callee != ShadowLoadFn ||
            !detail::ShadowMemFnTable::matchesSingleton(
                CB, ShadowMemOp::MEM_SSA_LOAD, SingletonOnly)) {
          ++It;
          continue;
        }

        auto NextIt = std::next(It);
        if (NextIt == Et) {
          ++It;
          continue;
        }
        auto *LI = dyn_cast<LoadInst>(&*NextIt);
        if (!LI) {
          ++It;
          continue;
        }

        --Remaining;
        const Value *TLVar = CB->getArgOperand(1);
        const Value *Ptr = LI->getPointerOperand()->stripPointerCasts();
        auto Key = std::make_pair(TLVar, Ptr);

        auto [Found, Inserted] = SeenLoads.try_emplace(Key, LI);
        if (Inserted) {
          // Ordered atomic loads have mayWriteToMemory() == true and must still
          // invalidate SeenLoads on the next step.
          It = !LI->mayWriteToMemory() ? std::next(NextIt) : NextIt;
          continue;
        }

        LoadInst *DomLoad = Found->second;
        LI->replaceAllUsesWith(DomLoad);

        auto AfterLI = std::next(NextIt);
        LI->eraseFromParent();
        if (CB->use_empty())
          CB->eraseFromParent();
        It = AfterLI;
        ++NumRemoved;
      }
    };

    // Preserve exact module/function/basic-block traversal order (important
    // when pointer-load elimination in an earlier BB enables matching pointers
    // in a subsequent BB).
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      auto FIt = FuncCandBBCount.find(&F);
      if (FIt == FuncCandBBCount.end())
        continue;
      unsigned RemBBs = FIt->second;
      for (BasicBlock &BB : F) {
        auto BIt = BBLoadCount.find(&BB);
        if (BIt == BBLoadCount.end() || BIt->second < 2)
          continue;
        processBB(BB, BIt->second);
        if (--RemBBs == 0)
          break;
      }
    }

    if (NumRemoved > 0) {
      errs() << "IP-RLE: removed " << NumRemoved << " redundant loads\n";
    }
    return NumRemoved > 0;
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override { (void)AU; }

  StringRef getPassName() const override {
    return "Interprocedural Redundant Load Elimination";
  }
};

char IPRedundantLoadElimination::ID = 0;

static RegisterPass<IPRedundantLoadElimination>
    X("ip-rle", "Interprocedural Redundant Load Elimination");

llvm::ModulePass *createIPRedundantLoadEliminationPass() {
  return new IPRedundantLoadElimination();
}

} // namespace transforms
} // namespace previrt

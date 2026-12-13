// Interprocedural store-to-load forwarding using MemorySSA instrumentation.
// Walks MemorySSA def-use chains to find a unique reaching store value for the
// same pointer. If exactly one value is found and no conflicts are seen, the
// load is replaced with that value.

//===----------------------------------------------------------------------===//
/// @file IPStoreToLoadForwarding.cpp
/// @brief Inter-procedural Store-to-Load Forwarding pass implementation
///===----------------------------------------------------------------------===//

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Optional.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include "IR/ShadowMemSSA/ShadowMemSSA.h"
#include "ShadowMemIPOHelpers.h"

#include <algorithm>
#include <tuple>

namespace previrt {
namespace transforms {

using namespace llvm;
using namespace analysis;

static cl::opt<bool> OnlySingletonForward(
    "ip-forward-only-singleton",
    cl::desc("IP Store-to-Load Forwarding: only singleton regions"), cl::Hidden,
    cl::init(true));

namespace {

struct QueryKey {
  const Value *StartVal;
  const Value *TargetPtr;
  const Type *TargetTy;

  bool operator==(const QueryKey &O) const {
    return StartVal == O.StartVal && TargetPtr == O.TargetPtr &&
           TargetTy == O.TargetTy;
  }
};

} // namespace
} // namespace transforms
} // namespace previrt

namespace llvm {
template <> struct DenseMapInfo<previrt::transforms::QueryKey> {
  static previrt::transforms::QueryKey getEmptyKey() {
    return {DenseMapInfo<const Value *>::getEmptyKey(), nullptr, nullptr};
  }
  static previrt::transforms::QueryKey getTombstoneKey() {
    return {DenseMapInfo<const Value *>::getTombstoneKey(), nullptr, nullptr};
  }
  static unsigned getHashValue(const previrt::transforms::QueryKey &K) {
    return detail::combineHashValue(
        detail::combineHashValue(
            DenseMapInfo<const Value *>::getHashValue(K.StartVal),
            DenseMapInfo<const Value *>::getHashValue(K.TargetPtr)),
        DenseMapInfo<const Type *>::getHashValue(K.TargetTy));
  }
  static bool isEqual(const previrt::transforms::QueryKey &A,
                      const previrt::transforms::QueryKey &B) {
    return A == B;
  }
};
} // namespace llvm

namespace previrt {
namespace transforms {
namespace {

static const Instruction *nextNonDebugInst(const Instruction *I) {
  if (!I)
    return nullptr;
  auto It = std::next(I->getIterator());
  auto End = I->getParent()->end();
  while (It != End && isa<DbgInfoIntrinsic>(&*It))
    ++It;
  return (It == End) ? nullptr : &*It;
}

class ForwardingSolver {
  detail::ShadowMemFnTable &Fns;
  detail::LazyShadowMemIndex &Index;
  bool SingletonOnly;

  SmallVector<const Value *, 64> Q;
  DenseSet<const Value *> Visited;
  DenseMap<const Function *, SmallVector<const CallBase *, 4>> DirectCallers;
  DenseMap<const CallBase *, const StoreInst *> ShadowStoreToSI;
  DenseMap<QueryKey, Optional<const Value *>> QueryCache;

  const SmallVector<const CallBase *, 4> &getDirectCallers(const Function *F) {
    auto It = DirectCallers.find(F);
    if (It != DirectCallers.end())
      return It->second;
    SmallVector<const CallBase *, 4> Callers;
    for (const Use &U : F->uses()) {
      const auto *CI = dyn_cast<CallBase>(U.getUser());
      if (CI && CI->getCalledFunction() == F)
        Callers.push_back(CI);
    }
    return DirectCallers.try_emplace(F, std::move(Callers)).first->second;
  }

  const StoreInst *getStoreForShadowStore(const CallBase *CB) {
    auto It = ShadowStoreToSI.find(CB);
    if (It != ShadowStoreToSI.end())
      return It->second;
    const auto *SI = dyn_cast_or_null<StoreInst>(nextNonDebugInst(CB));
    ShadowStoreToSI[CB] = SI;
    return SI;
  }

  void enqueueIfInstruction(const Value *V) {
    if (V && isa<Instruction>(V) && Visited.insert(V).second)
      Q.push_back(V);
  }

public:
  ForwardingSolver(detail::ShadowMemFnTable &Table,
                   detail::LazyShadowMemIndex &Idx, bool OnlySingleton)
      : Fns(Table), Index(Idx), SingletonOnly(OnlySingleton) {}

  void invalidateCache() { QueryCache.clear(); }

  const Value *findReachingStore(const Value *StartVal, const Value *TargetPtr,
                                 Type *TargetTy) {
    QueryKey Key{StartVal, TargetPtr, TargetTy};
    auto CacheIt = QueryCache.find(Key);
    if (CacheIt != QueryCache.end())
      return CacheIt->second.getValueOr(nullptr);

    Q.clear();
    Visited.clear();
    bool Conflict = false;
    const Value *ReachingStoreVal = nullptr;

    auto mergeStore = [&](const Value *Candidate, const Value *StorePtr) {
      if (Conflict || StorePtr != TargetPtr)
        return;
      if (!Candidate || Candidate->getType() != TargetTy) {
        Conflict = true;
        return;
      }
      if (!ReachingStoreVal) {
        ReachingStoreVal = Candidate;
        return;
      }
      if (ReachingStoreVal != Candidate)
        Conflict = true;
    };

    enqueueIfInstruction(StartVal);

    for (size_t Head = 0; Head < Q.size() && !Conflict; ++Head) {
      const Value *V = Q[Head];

      if (const auto *CB = dyn_cast<CallBase>(V)) {
        const ShadowMemOp Op = Fns.classify(CB);
        if (Op != ShadowMemOp::NON_MEM_SSA &&
            detail::ShadowMemFnTable::matchesSingleton(CB, Op, SingletonOnly)) {
          switch (Op) {
          case ShadowMemOp::MEM_SSA_STORE: {
            if (const StoreInst *SI = getStoreForShadowStore(CB)) {
              const Value *StorePtr =
                  SI->getPointerOperand()->stripPointerCasts();
              mergeStore(SI->getValueOperand(), StorePtr);
            }
            continue;
          }
          case ShadowMemOp::MEM_SSA_ARG_MOD:
          case ShadowMemOp::MEM_SSA_ARG_REF_MOD:
          case ShadowMemOp::MEM_SSA_ARG_NEW: {
            const int64_t Idx = detail::ShadowMemFnTable::getParamIdx(CB);
            const Function *Callee = Index.findCalledFunction(CB);
            if (Idx >= 0 && Callee) {
              if (const detail::LocalFunSummary *CalleeInfo =
                      Index.getFunction(Callee)) {
                enqueueIfInstruction(
                    CalleeInfo->getOutFormal(static_cast<unsigned>(Idx)));
              }
            }
            if (Op != ShadowMemOp::MEM_SSA_ARG_NEW)
              enqueueIfInstruction(CB->getArgOperand(1));
            continue;
          }
          case ShadowMemOp::MEM_SSA_FUN_IN: {
            const int64_t Idx = detail::ShadowMemFnTable::getParamIdx(CB);
            if (Idx >= 0) {
              const unsigned UIdx = static_cast<unsigned>(Idx);
              for (const CallBase *CI : getDirectCallers(CB->getFunction())) {
                const detail::LocalCallSiteSummary *CS = Index.getCallSite(CI);
                if (!CS || UIdx >= CS->numParams())
                  continue;
                const detail::LocalActualParam &Param = CS->param(UIdx);
                assert(Param.isRefMod(SingletonOnly) ||
                       Param.isMod(SingletonOnly) ||
                       Param.isNew(SingletonOnly));
                enqueueIfInstruction(Param.getPrimed(SingletonOnly));
              }
            }
            continue;
          }
          case ShadowMemOp::MEM_SSA_FUN_OUT: {
            const int64_t Idx = detail::ShadowMemFnTable::getParamIdx(CB);
            if (Idx < 0) {
              Conflict = true;
              continue;
            }
            const unsigned UIdx = static_cast<unsigned>(Idx);
            enqueueIfInstruction(CB->getArgOperand(1));
            const detail::LocalFunSummary *FunInfo =
                Index.getFunction(CB->getFunction());
            if (!FunInfo) {
              Conflict = true;
              continue;
            }
            enqueueIfInstruction(FunInfo->getInFormal(UIdx));
            for (const CallBase *Caller : getDirectCallers(CB->getFunction())) {
              const detail::LocalCallSiteSummary *CS =
                  Index.getCallSite(Caller);
              if (!CS) {
                Conflict = true;
                continue;
              }
              if (UIdx >= CS->numParams())
                continue;
              const detail::LocalActualParam &Param = CS->param(UIdx);
              if (!Param.isMod(SingletonOnly) &&
                  !Param.isRefMod(SingletonOnly) &&
                  !Param.isNew(SingletonOnly))
                continue;
              enqueueIfInstruction(Param.getNonPrimed(SingletonOnly));
            }
            continue;
          }
          case ShadowMemOp::MEM_SSA_ARG_INIT:
          case ShadowMemOp::MEM_SSA_GLOBAL_INIT:
          case ShadowMemOp::MEM_SSA_ARG_REF:
            continue;
          default:
            break;
          }
        }
      }

      if (const auto *PN = dyn_cast<PHINode>(V)) {
        for (const Value *OpVal : PN->incoming_values())
          enqueueIfInstruction(OpVal);
      }
    }

    const Value *Result = (!Conflict && ReachingStoreVal) ? ReachingStoreVal
                                                          : nullptr;
    QueryCache[Key] =
        Result ? Optional<const Value *>(Result) : Optional<const Value *>();
    return Result;
  }
};

} // namespace

class IPStoreToLoadForwarding : public ModulePass {
public:
  static char ID;

  IPStoreToLoadForwarding() : ModulePass(ID) {}

  bool runOnModule(Module &M) override {
    if (M.begin() == M.end())
      return false;

    Function *ShadowLoadFn = M.getFunction("shadow.mem.load");
    if (!ShadowLoadFn || ShadowLoadFn->use_empty())
      return false;

    const bool SingletonOnly = OnlySingletonForward;

    // Collect qualifying (shadow.mem.load, LoadInst) pairs directly via
    // use-list without scanning instructions of unrelated functions/blocks.
    struct LoadCand {
      CallBase *CB;
      LoadInst *LI;
    };
    DenseMap<BasicBlock *, SmallVector<LoadCand, 4>> BBToLoads;
    DenseMap<Function *, unsigned> FuncCandBBCount;

    for (User *U : ShadowLoadFn->users()) {
      auto *CB = dyn_cast<CallBase>(U);
      if (!CB || CB->getCalledFunction() != ShadowLoadFn)
        continue;
      if (!detail::ShadowMemFnTable::matchesSingleton(
              CB, ShadowMemOp::MEM_SSA_LOAD, SingletonOnly))
        continue;
      BasicBlock *BB = CB->getParent();
      auto NextIt = std::next(CB->getIterator());
      if (NextIt == BB->end())
        continue;
      auto *LI = dyn_cast<LoadInst>(&*NextIt);
      if (!LI)
        continue;
      auto &Vec = BBToLoads[BB];
      if (Vec.empty())
        ++FuncCandBBCount[BB->getParent()];
      Vec.push_back({CB, LI});
    }

    if (FuncCandBBCount.empty())
      return false;

    detail::ShadowMemFnTable Fns(M);
    detail::LazyShadowMemIndex Index(Fns, SingletonOnly);
    ForwardingSolver Solver(Fns, Index, SingletonOnly);
    unsigned NumForwarded = 0;

    // Process functions and blocks in deterministic module order, sorting
    // multi-load BBs by instruction order to preserve chained forwarding.
    DenseMap<const Instruction *, uint32_t> InstOrder;
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      auto FIt = FuncCandBBCount.find(&F);
      if (FIt == FuncCandBBCount.end())
        continue;
      unsigned RemBBs = FIt->second;
      for (BasicBlock &BB : F) {
        auto BIt = BBToLoads.find(&BB);
        if (BIt == BBToLoads.end())
          continue;
        auto &Loads = BIt->second;
        if (Loads.size() > 1) {
          InstOrder.clear();
          uint32_t Idx = 0;
          for (const Instruction &I : BB)
            InstOrder[&I] = Idx++;
          std::sort(Loads.begin(), Loads.end(),
                    [&](const LoadCand &A, const LoadCand &B) {
                      return InstOrder.lookup(A.CB) < InstOrder.lookup(B.CB);
                    });
        }

        for (LoadCand &Cand : Loads) {
          CallBase *CB = Cand.CB;
          LoadInst *LI = Cand.LI;
          const Value *Ptr = LI->getPointerOperand()->stripPointerCasts();
          const Value *ForwardVal = Solver.findReachingStore(
              CB->getArgOperand(1), Ptr, LI->getType());
          if (!ForwardVal)
            continue;

          // Only invalidate memoized BFS results if replacing LI can change a
          // stored value operand or any stripped pointer operand.
          bool MayAffectStores =
              LI->getType()->isPointerTy() && !LI->use_empty();
          if (!MayAffectStores) {
            for (const User *LU : LI->users()) {
              if (isa<StoreInst>(LU)) {
                MayAffectStores = true;
                break;
              }
            }
          }

          LI->replaceAllUsesWith(const_cast<Value *>(ForwardVal));
          LI->eraseFromParent();
          if (CB->use_empty())
            CB->eraseFromParent();
          if (MayAffectStores)
            Solver.invalidateCache();
          ++NumForwarded;
        }

        if (--RemBBs == 0)
          break;
      }
    }

    if (NumForwarded > 0) {
      errs() << "IP-Forward: forwarded " << NumForwarded << " loads\n";
    }
    return NumForwarded > 0;
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override { (void)AU; }

  StringRef getPassName() const override {
    return "Interprocedural Store-to-Load Forwarding";
  }
};

char IPStoreToLoadForwarding::ID = 0;

static RegisterPass<IPStoreToLoadForwarding>
    X("ip-forward", "Interprocedural Store-to-Load Forwarding");

llvm::ModulePass *createIPStoreToLoadForwardingPass() {
  return new IPStoreToLoadForwarding();
}

} // namespace transforms
} // namespace previrt

/*
   Inter-procedural Dead Store Elimination (IP-DSE) using ShadowMem/MemorySSA.

   Intent:
     Drop stores (and some global initializers) whose MemorySSA def-use chains
     never reach a shadow.mem.load. Works across calls via shadow.mem.arg.*,
     shadow.mem.in/out.
 */

//===----------------------------------------------------------------------===//
/// @file IPDeadStoreElimination.cpp
/// @brief Inter-procedural Dead Store Elimination pass implementation
///===----------------------------------------------------------------------===//

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/UnifyFunctionExitNodes.h"

#include "Alias/UnificationBased/seadsa/InitializePasses.hh"
#include "Alias/UnificationBased/seadsa/ShadowMem.hh"
#include "IR/ShadowMemSSA/ShadowMemSSA.h"
#include "ShadowMemIPOHelpers.h"

#include <algorithm>
#include <climits>
#include <cstdint>

static llvm::cl::opt<bool> OnlySingleton(
    "ipdse-only-singleton",
    llvm::cl::desc(
        "IP DSE: remove store only if operand is a singleton global var"),
    llvm::cl::Hidden, llvm::cl::init(true));

static llvm::cl::opt<unsigned>
    MaxLenDefUse("ipdse-max-def-use",
                 llvm::cl::desc("IP DSE: maximum length of the def-use chain"),
                 llvm::cl::Hidden, llvm::cl::init(UINT_MAX));

#define DSE_LOG(...)

namespace previrt {
namespace transforms {

using namespace llvm;
using namespace analysis;

static bool hasFunctionPtrParam(const Function *F) {
  const FunctionType *FTy = F->getFunctionType();
  for (unsigned i = 0, e = FTy->getNumParams(); i < e; ++i) {
    Type *ParamTy = FTy->getParamType(i);
    if (ParamTy->isPointerTy()) {
#if LLVM_VERSION_MAJOR >= 14
      return true;
#else
      if (PointerType *PT = dyn_cast<PointerType>(ParamTy)) {
        if (isa<FunctionType>(PT->getPointerElementType())) {
          return true;
        }
      }
#endif
    }
  }
  return false;
}

class IPDeadStoreElimination : public ModulePass {
  enum class StoreState : uint8_t { Removable, Keep };

  struct Candidate {
    const Instruction *ShadowMemInst;
    Value *Origin;
  };

public:
  static char ID;

  IPDeadStoreElimination() : ModulePass(ID) {
    llvm::PassRegistry &Registry = *llvm::PassRegistry::getPassRegistry();
    llvm::initializeShadowMemPassPass(Registry);
  }

  virtual bool runOnModule(Module &M) override {
    if (M.begin() == M.end()) {
      return false;
    }

    errs() << "Started interprocedural dead store elimination...\n";

    detail::ShadowMemFnTable Fns(M);
    const bool SingletonOnly = OnlySingleton;
    const unsigned MaxLen = MaxLenDefUse;

    SmallVector<Candidate, 64> Candidates;
    DenseMap<Value *, StoreState> ValueMap;

    auto registerCandidate = [&](const Instruction *ShadowI, Value *Origin) {
      Candidates.push_back({ShadowI, Origin});
      ValueMap.try_emplace(Origin, StoreState::Removable);
    };

    // --- collect all shadow.mem.store instructions via use-list in O(#stores)
    if (Fns.FnStore && !Fns.FnStore->use_empty()) {
      for (const User *U : Fns.FnStore->users()) {
        const auto *CB = dyn_cast<CallBase>(U);
        if (!CB || CB->getCalledFunction() != Fns.FnStore)
          continue;
        if (!detail::ShadowMemFnTable::matchesSingleton(
                CB, ShadowMemOp::MEM_SSA_STORE, SingletonOnly))
          continue;
        auto It = CB->getIterator();
        ++It;
        auto End = CB->getParent()->end();
        while (It != End && isa<DbgInfoIntrinsic>(&*It))
          ++It;
        if (It == End)
          continue;
        if (auto *SI = dyn_cast<StoreInst>(const_cast<Instruction *>(&*It)))
          registerCandidate(CB, SI);
      }
    }

    // --- collect all global initializers (only when init markers exist)
    if (Fns.FnArgInit || Fns.FnGlobalInit) {
      SmallPtrSet<const Function *, 8> VisitedInitFuncs;
      auto collectGlobalInits = [&](Function *F) {
        if (!F || F->isDeclaration() || !VisitedInitFuncs.insert(F).second)
          return;
        BasicBlock &EntryBB = F->getEntryBlock();
        for (Instruction &I : EntryBB) {
          const auto *CB = dyn_cast<CallBase>(&I);
          if (!CB)
            continue;
          const Function *Callee = CB->getCalledFunction();
          bool Match = false;
          if (Callee == Fns.FnArgInit && Fns.FnArgInit) {
            Match = detail::ShadowMemFnTable::isSingletonOp(
                CB, ShadowMemOp::MEM_SSA_ARG_INIT);
          } else if (Callee == Fns.FnGlobalInit && Fns.FnGlobalInit) {
            Match = true;
          }
          if (!Match)
            continue;
          if (auto *GV = const_cast<GlobalVariable *>(
                  dyn_cast_or_null<const GlobalVariable>(getShadowMemSingleton(
                      CB, ShadowMemOp::MEM_SSA_ARG_INIT)))) {
            if (GV->hasInitializer())
              registerCandidate(&I, GV);
          }
        }
      };

      if (Function *MainFn = M.getFunction("main"))
        collectGlobalInits(MainFn);
      for (Function &F : M) {
        if (F.hasFnAttribute("constructor") ||
            F.getName().startswith("__cxx_global_var_init") ||
            F.getName().startswith("_GLOBAL__sub_I_")) {
          collectGlobalInits(&F);
        }
      }
    }

    unsigned numUselessStores = 0;
    unsigned numUselessGvInit = 0;
    unsigned skippedChains = 0;

    if (!Candidates.empty()) {
      errs() << "Number of stores: " << Candidates.size() << "\n";

      // Origin-independent 2-phase graph reachability in O(V_reach + E_reach).
      detail::LazyShadowMemIndex Index(Fns, SingletonOnly);

      // Per-function caller summary cache for shadow.mem.out.
      struct FunCallerSummary {
        bool ConservativeKeep = false;
        SmallVector<const detail::LocalCallSiteSummary *, 4> CallSites;
      };
      DenseMap<const Function *, FunCallerSummary> CallerCache;
      DenseMap<const Function *, bool> FnPtrParamCache;

      auto checkFnPtrParam = [&](const Function *F) -> bool {
        auto It = FnPtrParamCache.find(F);
        if (It != FnPtrParamCache.end())
          return It->second;
        bool Res = hasFunctionPtrParam(F);
        FnPtrParamCache[F] = Res;
        return Res;
      };

      auto getCallerSummary = [&](const Function *F) -> const FunCallerSummary & {
        auto It = CallerCache.find(F);
        if (It != CallerCache.end())
          return It->second;
        FunCallerSummary Summary;
        for (const Use &U : F->uses()) {
          const auto *CI = dyn_cast<CallBase>(U.getUser());
          if (!CI)
            continue;
          const Function *CalledF = CI->getCalledFunction();
          if (!CalledF) {
            Summary.ConservativeKeep = true;
            continue;
          }
          const detail::LocalCallSiteSummary *CS = Index.getCallSite(CI);
          if (!CS || checkFnPtrParam(CalledF)) {
            Summary.ConservativeKeep = true;
            continue;
          }
          Summary.CallSites.push_back(CS);
        }
        return CallerCache.try_emplace(F, std::move(Summary)).first->second;
      };

      DenseMap<const Instruction *, uint32_t> NodeToId;
      SmallVector<const Instruction *, 128> IdToNode;
      SmallVector<uint32_t, 128> MinDist;
      SmallVector<uint8_t, 128> IsLive;
      SmallVector<SmallVector<uint32_t, 4>, 128> RevAdj;
      SmallVector<uint32_t, 128> OutDeg;
      SmallVector<uint32_t, 128> Worklist;

      auto getOrAddNode = [&](const Instruction *I, uint32_t Dist) -> uint32_t {
        auto [It, Inserted] =
            NodeToId.try_emplace(I, static_cast<uint32_t>(IdToNode.size()));
        if (Inserted) {
          uint32_t Id = It->second;
          IdToNode.push_back(I);
          MinDist.push_back(Dist);
          IsLive.push_back(0);
          RevAdj.emplace_back();
          OutDeg.push_back(0);
          Worklist.push_back(Id);
        }
        return It->second;
      };

      // Seed BFS/DFS with all candidate roots at distance 0.
      for (const Candidate &C : Candidates)
        getOrAddNode(C.ShadowMemInst, 0);

      // Phase 1: Forward graph discovery (BFS preserves exact MinDist when
      // MaxLen < UINT_MAX).
      SmallVector<uint32_t, 8> CurSuccs;
      for (size_t Head = 0; Head < Worklist.size(); ++Head) {
        const uint32_t U = Worklist[Head];
        const Instruction *Inst = IdToNode[U];

        // Check for any direct shadow.mem.load user first (matches original
        // short-circuit before inspecting other users).
        if (Fns.FnLoad) {
          bool HasLoad = false;
          for (const Use &UseRef : Inst->uses()) {
            const auto *CB = dyn_cast<CallBase>(UseRef.getUser());
            if (CB && CB->getCalledFunction() == Fns.FnLoad &&
                detail::ShadowMemFnTable::matchesSingleton(
                    CB, ShadowMemOp::MEM_SSA_LOAD, SingletonOnly)) {
              HasLoad = true;
              break;
            }
          }
          if (HasLoad) {
            IsLive[U] = 1;
            continue;
          }
        }

        if (MinDist[U] >= MaxLen)
          continue;

        CurSuccs.clear();
        bool LiveNow = false;
        const uint32_t NextDist = MinDist[U] + 1;

        auto addEdge = [&](const Instruction *Target) {
          uint32_t V = getOrAddNode(Target, NextDist);
          CurSuccs.push_back(V);
        };

        for (const Use &UseRef : Inst->uses()) {
          if (LiveNow)
            break;
          const auto *UI = dyn_cast<Instruction>(UseRef.getUser());
          if (!UI)
            continue;

          if (isa<PHINode>(UI)) {
            addEdge(UI);
            continue;
          }

          const auto *CB = dyn_cast<CallBase>(UI);
          if (!CB)
            continue;
          const Function *Callee = CB->getCalledFunction();
          if (!Callee)
            continue;

          const ShadowMemOp Op = Fns.classify(Callee);
          const bool MatchSingleton =
              Op != ShadowMemOp::NON_MEM_SSA &&
              detail::ShadowMemFnTable::matchesSingleton(CB, Op, SingletonOnly);

          if (MatchSingleton && Op == ShadowMemOp::MEM_SSA_STORE) {
            // Killing store stops forwarding along this branch.
            continue;
          } else if (MatchSingleton && Op == ShadowMemOp::MEM_SSA_ARG_REF) {
            LiveNow = true;
            break;
          } else if (MatchSingleton &&
                     (Op == ShadowMemOp::MEM_SSA_ARG_MOD ||
                      Op == ShadowMemOp::MEM_SSA_ARG_REF_MOD)) {
            int64_t Idx = detail::ShadowMemFnTable::getParamIdx(CB);
            if (Idx < 0)
              report_fatal_error(
                  "[IPDSE] cannot find index in shadow.mem function");
            const Function *CalleeF = Index.findCalledFunction(CB);
            if (!CalleeF) {
              errs() << "Warning: [IPDSE] cannot find callee for "
                        "shadow.mem.XXX; keeping store conservatively.\n";
              LiveNow = true;
              break;
            }
            const detail::LocalFunSummary *MemSsaFun =
                Index.getFunction(CalleeF);
            if (!MemSsaFun) {
              errs() << "Warning: [IPDSE] cannot find ShadowMemSSAFunction for "
                     << CalleeF->getName()
                     << "; keeping store conservatively.\n";
              LiveNow = true;
              break;
            }
            if (MemSsaFun->getNumInFormals() == 0) {
              errs() << "TODO: unexpected case function without "
                        "shadow.mem.in.\n";
              LiveNow = true;
              break;
            }
            const Value *CalleeInitArgV =
                MemSsaFun->getInFormal(static_cast<unsigned>(Idx));
            if (!CalleeInitArgV)
              report_fatal_error("[IPDSE] getInFormal returned nullptr");
            if (const auto *CalleeInitArg =
                    dyn_cast<Instruction>(CalleeInitArgV)) {
              addEdge(CalleeInitArg);
            } else {
              report_fatal_error("[IPDSE] expected to enqueue from callee");
            }
          } else if (MatchSingleton && Op == ShadowMemOp::MEM_SSA_FUN_IN) {
            for (const Use &InU : CB->uses()) {
              if (const auto *InUI = dyn_cast<Instruction>(InU.getUser()))
                addEdge(InUI);
            }
          } else if (MatchSingleton && Op == ShadowMemOp::MEM_SSA_FUN_OUT) {
            int64_t Idx = detail::ShadowMemFnTable::getParamIdx(CB);
            if (Idx < 0)
              report_fatal_error(
                  "[IPDSE] cannot find index in shadow.mem function");
            const unsigned UIdx = static_cast<unsigned>(Idx);
            const FunCallerSummary &Callers =
                getCallerSummary(CB->getFunction());
            if (Callers.ConservativeKeep) {
              LiveNow = true;
              break;
            }
            for (const detail::LocalCallSiteSummary *CS : Callers.CallSites) {
              if (UIdx >= CS->numParams()) {
                errs() << "TODO: unexpected case of callsite with no "
                          "actual parameters.\n";
                LiveNow = true;
                break;
              }
              const detail::LocalActualParam &Param = CS->param(UIdx);
              if (SingletonOnly) {
                if (!Param.isRefMod(true) && !Param.isMod(true) &&
                    !Param.isNew(true)) {
                  LiveNow = true;
                  break;
                }
              }
              assert(SingletonOnly || Param.isRefMod(false) ||
                     Param.isMod(false) || Param.isNew(false));
              if (const auto *CallerPrimed = dyn_cast_or_null<Instruction>(
                      Param.getPrimed(SingletonOnly))) {
                addEdge(CallerPrimed);
              } else {
                report_fatal_error("[IPDSE] expected to enqueue from caller");
              }
            }
          } else {
            errs() << "Warning: unexpected case during worklist processing "
                   << *UI << "\n";
          }
        }

        if (LiveNow) {
          IsLive[U] = 1;
        } else if (!CurSuccs.empty()) {
          if (CurSuccs.size() > 1) {
            std::sort(CurSuccs.begin(), CurSuccs.end());
            CurSuccs.erase(std::unique(CurSuccs.begin(), CurSuccs.end()),
                           CurSuccs.end());
          }
          for (uint32_t V : CurSuccs)
            RevAdj[V].push_back(U);
          OutDeg[U] = static_cast<uint32_t>(CurSuccs.size());
        }
      }

      // Phase 2: Backward liveness (and finite MaxLen bound) propagation.
      const uint32_t NumNodes = static_cast<uint32_t>(IdToNode.size());
      if (MaxLen == UINT_MAX) {
        SmallVector<uint32_t, 64> LiveQ;
        for (uint32_t u = 0; u < NumNodes; ++u)
          if (IsLive[u])
            LiveQ.push_back(u);
        for (size_t Head = 0; Head < LiveQ.size(); ++Head) {
          uint32_t v = LiveQ[Head];
          for (uint32_t p : RevAdj[v]) {
            if (!IsLive[p]) {
              IsLive[p] = 1;
              LiveQ.push_back(p);
            }
          }
        }
        for (const Candidate &C : Candidates) {
          uint32_t RootId = NodeToId.lookup(C.ShadowMemInst);
          if (IsLive[RootId])
            ValueMap[C.Origin] = StoreState::Keep;
        }
      } else {
        // Compute exact shortest distance from every node to any live trigger.
        SmallVector<uint32_t, 128> DistToLive(NumNodes, UINT_MAX);
        SmallVector<uint32_t, 64> LiveQ;
        for (uint32_t u = 0; u < NumNodes; ++u) {
          if (IsLive[u]) {
            DistToLive[u] = 0;
            LiveQ.push_back(u);
          }
        }
        for (size_t Head = 0; Head < LiveQ.size(); ++Head) {
          uint32_t v = LiveQ[Head];
          uint32_t NextD = DistToLive[v] + 1;
          if (NextD > MaxLen)
            continue;
          for (uint32_t p : RevAdj[v]) {
            if (DistToLive[p] > NextD) {
              DistToLive[p] = NextD;
              LiveQ.push_back(p);
            }
          }
        }

        // Compute longest walk on the non-live subgraph via Kahn's reverse
        // topological sort so any walk of length >= MaxLen (including cycles)
        // is soundly kept.
        SmallVector<uint32_t, 128> NonLiveOutDeg(NumNodes, 0);
        for (uint32_t v = 0; v < NumNodes; ++v) {
          if (IsLive[v])
            continue;
          for (uint32_t p : RevAdj[v]) {
            if (!IsLive[p])
              ++NonLiveOutDeg[p];
          }
        }
        SmallVector<uint32_t, 128> LongestWalk(NumNodes, 0);
        SmallVector<uint32_t, 64> TopoQ;
        for (uint32_t u = 0; u < NumNodes; ++u) {
          if (!IsLive[u] && NonLiveOutDeg[u] == 0)
            TopoQ.push_back(u);
        }
        for (size_t Head = 0; Head < TopoQ.size(); ++Head) {
          uint32_t v = TopoQ[Head];
          uint32_t W = LongestWalk[v] + 1;
          for (uint32_t p : RevAdj[v]) {
            if (IsLive[p])
              continue;
            if (W > LongestWalk[p])
              LongestWalk[p] = W;
            if (--NonLiveOutDeg[p] == 0)
              TopoQ.push_back(p);
          }
        }
        for (uint32_t u = 0; u < NumNodes; ++u) {
          if (!IsLive[u] && NonLiveOutDeg[u] > 0)
            LongestWalk[u] = UINT_MAX;
        }

        for (const Candidate &C : Candidates) {
          uint32_t RootId = NodeToId.lookup(C.ShadowMemInst);
          if (DistToLive[RootId] <= MaxLen) {
            ValueMap[C.Origin] = StoreState::Keep;
          } else if (LongestWalk[RootId] >= MaxLen) {
            ++skippedChains;
            ValueMap[C.Origin] = StoreState::Keep;
          }
        }
      }

      // Erase removable stores and tag useless global initializers in
      // deterministic candidate order.
      MDNode *UselessInitMD = nullptr;
      SmallPtrSet<Value *, 32> ProcessedOrigins;
      for (const Candidate &C : Candidates) {
        if (!ProcessedOrigins.insert(C.Origin).second)
          continue;
        auto It = ValueMap.find(C.Origin);
        if (It == ValueMap.end() || It->second != StoreState::Removable)
          continue;
        if (auto *SI = dyn_cast<StoreInst>(C.Origin)) {
          DSE_LOG(errs() << "[IPDSE] DELETED " << *SI << "\n");
          SI->eraseFromParent();
          ++numUselessStores;
        } else if (auto *GV = dyn_cast<GlobalVariable>(C.Origin)) {
          DSE_LOG(errs() << "[IPDSE] USELESS INITIALIZER " << *GV << "\n");
          ++numUselessGvInit;
          if (!UselessInitMD) {
            LLVMContext &Ctx = M.getContext();
            UselessInitMD =
                MDNode::get(Ctx, MDString::get(Ctx, "useless_initializer"));
          }
          GV->setMetadata("ipdse.useless_initializer", UselessInitMD);
        }
      }

      errs() << "\tNumber of deleted stores " << numUselessStores << "\n";
      errs() << "\tNumber of useless global initializers " << numUselessGvInit
             << "\n";
      errs() << "\tSkipped " << skippedChains
             << " def-use chains because they were too long\n";
      errs() << "Finished ip-dse\n";
    }

    return (numUselessStores > 0 || numUselessGvInit > 0);
  }

  virtual void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<llvm::UnifyFunctionExitNodesLegacyPass>();
    AU.addRequired<seadsa::ShadowMemPass>();
  }

  virtual StringRef getPassName() const override {
    return "Interprocedural Dead Store Elimination";
  }
};

char IPDeadStoreElimination::ID = 0;
} // namespace transforms
} // namespace previrt

static llvm::RegisterPass<previrt::transforms::IPDeadStoreElimination>
    X("ipdse", "Inter-procedural Dead Store Elimination");

namespace previrt {
namespace transforms {
llvm::ModulePass *createIPDeadStoreEliminationPass() {
  return new IPDeadStoreElimination();
}
} // namespace transforms
} // namespace previrt

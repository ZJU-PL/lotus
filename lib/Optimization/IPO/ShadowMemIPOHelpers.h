#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ErrorHandling.h"

#include "IR/ShadowMemSSA/ShadowMemSSA.h"

namespace previrt {
namespace transforms {
namespace detail {

using namespace llvm;
using namespace analysis;

/// Pre-resolved table of shadow.mem.* declarations in a Module for O(1)
/// pointer-based classification (avoiding repeated StringRef comparisons).
struct ShadowMemFnTable {
  const Function *FnLoad = nullptr;
  const Function *FnStore = nullptr;
  const Function *FnArgInit = nullptr;
  const Function *FnGlobalInit = nullptr;
  const Function *FnArgRef = nullptr;
  const Function *FnArgMod = nullptr;
  const Function *FnArgRefMod = nullptr;
  const Function *FnArgNew = nullptr;
  const Function *FnFunIn = nullptr;
  const Function *FnFunOut = nullptr;

  SmallDenseMap<const Function *, ShadowMemOp, 16> OpMap;
  SmallPtrSet<const Function *, 16> AllShadowMemFns;
  bool AllShadowMemPopulated = false;
  const Module &M;

  explicit ShadowMemFnTable(const Module &Mod) : M(Mod) {
    auto Reg = [&](const char *Name, ShadowMemOp Op, const Function *&Slot) {
      if (const Function *F = M.getFunction(Name)) {
        Slot = F;
        OpMap[F] = Op;
      }
    };
    Reg("shadow.mem.load", ShadowMemOp::MEM_SSA_LOAD, FnLoad);
    Reg("shadow.mem.store", ShadowMemOp::MEM_SSA_STORE, FnStore);
    Reg("shadow.mem.arg.init", ShadowMemOp::MEM_SSA_ARG_INIT, FnArgInit);
    Reg("shadow.mem.global.init", ShadowMemOp::MEM_SSA_GLOBAL_INIT,
        FnGlobalInit);
    Reg("shadow.mem.arg.ref", ShadowMemOp::MEM_SSA_ARG_REF, FnArgRef);
    Reg("shadow.mem.arg.mod", ShadowMemOp::MEM_SSA_ARG_MOD, FnArgMod);
    Reg("shadow.mem.arg.ref_mod", ShadowMemOp::MEM_SSA_ARG_REF_MOD,
        FnArgRefMod);
    Reg("shadow.mem.arg.new", ShadowMemOp::MEM_SSA_ARG_NEW, FnArgNew);
    Reg("shadow.mem.in", ShadowMemOp::MEM_SSA_FUN_IN, FnFunIn);
    Reg("shadow.mem.out", ShadowMemOp::MEM_SSA_FUN_OUT, FnFunOut);
  }

  ShadowMemOp classify(const Function *Callee) const {
    if (!Callee || OpMap.empty())
      return ShadowMemOp::NON_MEM_SSA;
    auto It = OpMap.find(Callee);
    return It == OpMap.end() ? ShadowMemOp::NON_MEM_SSA : It->second;
  }

  ShadowMemOp classify(const CallBase *CB) const {
    if (!CB)
      return ShadowMemOp::NON_MEM_SSA;
    return classify(CB->getCalledFunction());
  }

  bool isAnyShadowMemFn(const Function *Callee) {
    if (!Callee)
      return false;
    if (OpMap.count(Callee))
      return true;
    if (!AllShadowMemPopulated) {
      AllShadowMemPopulated = true;
      for (const Function &F : M) {
        if (F.getName().startswith("shadow.mem"))
          AllShadowMemFns.insert(&F);
      }
    }
    return AllShadowMemFns.count(Callee) != 0;
  }

  static bool isSingletonOp(const CallBase *CB, ShadowMemOp Op) {
    const Value *S = getShadowMemSingleton(CB, Op);
    return S && !isa<ConstantPointerNull>(S);
  }

  static bool matchesSingleton(const CallBase *CB, ShadowMemOp Op,
                               bool OnlySingleton) {
    return !OnlySingleton || isSingletonOp(CB, Op);
  }

  static int64_t getParamIdx(const CallBase *CB) {
    const Value *Arg = CB->getArgOperand(2);
    if (const auto *CI = dyn_cast<ConstantInt>(Arg))
      return CI->getSExtValue();
    return -1;
  }
};

struct LocalFunSummary {
  SmallDenseMap<unsigned, const Value *, 8> InFormals;
  SmallDenseMap<unsigned, const CallBase *, 8> OutFormals;

  const Value *getInFormal(unsigned Idx) const {
    auto It = InFormals.find(Idx);
    return It == InFormals.end() ? nullptr : It->second;
  }

  const CallBase *getOutFormal(unsigned Idx) const {
    auto It = OutFormals.find(Idx);
    return It == OutFormals.end() ? nullptr : It->second;
  }

  unsigned getNumInFormals() const { return InFormals.size(); }
  unsigned getNumOutFormals() const { return OutFormals.size(); }
};

struct LocalActualParam {
  const CallBase *CB = nullptr;
  ShadowMemOp Op = ShadowMemOp::NON_MEM_SSA;
  bool IsSingleton = false;

  bool isMod(bool OnlySingleton) const {
    return Op == ShadowMemOp::MEM_SSA_ARG_MOD &&
           (!OnlySingleton || IsSingleton);
  }
  bool isRefMod(bool OnlySingleton) const {
    return Op == ShadowMemOp::MEM_SSA_ARG_REF_MOD &&
           (!OnlySingleton || IsSingleton);
  }
  bool isNew(bool OnlySingleton) const {
    return Op == ShadowMemOp::MEM_SSA_ARG_NEW &&
           (!OnlySingleton || IsSingleton);
  }
  const Value *getNonPrimed(bool OnlySingleton) const {
    if (!CB)
      return nullptr;
    if ((Op == ShadowMemOp::MEM_SSA_ARG_REF ||
         Op == ShadowMemOp::MEM_SSA_ARG_MOD ||
         Op == ShadowMemOp::MEM_SSA_ARG_REF_MOD ||
         Op == ShadowMemOp::MEM_SSA_ARG_NEW) &&
        (!OnlySingleton || IsSingleton)) {
      return CB->getArgOperand(1);
    }
    return nullptr;
  }
  const Value *getPrimed(bool OnlySingleton) const {
    if (!CB)
      return nullptr;
    if ((Op == ShadowMemOp::MEM_SSA_ARG_MOD ||
         Op == ShadowMemOp::MEM_SSA_ARG_REF_MOD ||
         Op == ShadowMemOp::MEM_SSA_ARG_NEW) &&
        (!OnlySingleton || IsSingleton)) {
      return CB;
    }
    return nullptr;
  }
};

struct LocalCallSiteSummary {
  SmallVector<LocalActualParam, 4> Params;

  unsigned numParams() const { return Params.size(); }
  const LocalActualParam &param(unsigned Idx) const { return Params[Idx]; }
};

/// Lazy per-module ShadowMem index replacing eager full-module
/// ShadowMemSSACallsManager construction in IPO passes.
class LazyShadowMemIndex {
  ShadowMemFnTable &Fns;
  bool OnlySingleton;
  DenseMap<const Function *, LocalFunSummary> FunCache;
  DenseMap<const CallBase *, LocalCallSiteSummary> CSCache;
  DenseMap<const BasicBlock *, DenseMap<const CallBase *, const Function *>>
      BBArgToCallee;

public:
  LazyShadowMemIndex(ShadowMemFnTable &Table, bool SingletonOnly)
      : Fns(Table), OnlySingleton(SingletonOnly) {}

  const LocalFunSummary *getFunction(const Function *F) {
    if (!F || F->isDeclaration())
      return nullptr;
    auto It = FunCache.find(F);
    if (It != FunCache.end())
      return &It->second;

    LocalFunSummary Summary;
    if (Fns.FnFunIn || Fns.FnFunOut) {
      for (const BasicBlock &B : *F) {
        if (!isa<ReturnInst>(B.getTerminator()))
          continue;
        for (const Instruction &Inst : B) {
          const auto *CB = dyn_cast<CallBase>(&Inst);
          if (!CB)
            continue;
          const Function *Callee = CB->getCalledFunction();
          if (Callee == Fns.FnFunIn && Fns.FnFunIn) {
            if (ShadowMemFnTable::matchesSingleton(
                    CB, ShadowMemOp::MEM_SSA_FUN_IN, OnlySingleton)) {
              int64_t Idx = ShadowMemFnTable::getParamIdx(CB);
              if (Idx < 0)
                report_fatal_error(
                    "[IP-DSE] Cannot find index in shadow.mem function");
              Summary.InFormals.try_emplace(static_cast<unsigned>(Idx),
                                            CB->getArgOperand(1));
            }
          } else if (Callee == Fns.FnFunOut && Fns.FnFunOut) {
            if (ShadowMemFnTable::matchesSingleton(
                    CB, ShadowMemOp::MEM_SSA_FUN_OUT, OnlySingleton)) {
              int64_t Idx = ShadowMemFnTable::getParamIdx(CB);
              if (Idx < 0)
                report_fatal_error(
                    "[IP-DSE] Cannot find index in shadow.mem function");
              Summary.OutFormals.try_emplace(static_cast<unsigned>(Idx), CB);
            }
          }
        }
      }
    }
    auto [InsIt, _] = FunCache.try_emplace(F, std::move(Summary));
    return &InsIt->second;
  }

  const LocalCallSiteSummary *getCallSite(const CallBase *CI) {
    if (!CI)
      return nullptr;
    const Function *Callee = CI->getCalledFunction();
    if (!Callee || Fns.isAnyShadowMemFn(Callee))
      return nullptr;

    auto It = CSCache.find(CI);
    if (It != CSCache.end())
      return &It->second;

    LocalCallSiteSummary Summary;
    auto RIt = CI->getReverseIterator();
    ++RIt;
    for (auto REnd = CI->getParent()->rend(); RIt != REnd; ++RIt) {
      const auto *CB = dyn_cast<CallBase>(&*RIt);
      if (!CB)
        break;
      ShadowMemOp Op = Fns.classify(CB);
      if (Op == ShadowMemOp::MEM_SSA_ARG_REF ||
          Op == ShadowMemOp::MEM_SSA_ARG_MOD ||
          Op == ShadowMemOp::MEM_SSA_ARG_REF_MOD ||
          Op == ShadowMemOp::MEM_SSA_ARG_NEW) {
        int64_t Idx = ShadowMemFnTable::getParamIdx(CB);
        if (Idx < 0)
          report_fatal_error(
              "[IP-DSE] cannot find index in shadow.mem function");
        if (static_cast<size_t>(Idx) >= Summary.Params.size())
          Summary.Params.resize(static_cast<size_t>(Idx) + 1);
        LocalActualParam &P = Summary.Params[static_cast<size_t>(Idx)];
        P.CB = CB;
        P.Op = Op;
        P.IsSingleton = ShadowMemFnTable::isSingletonOp(CB, Op);
      } else {
        break;
      }
    }
    auto [InsIt, _] = CSCache.try_emplace(CI, std::move(Summary));
    return &InsIt->second;
  }

  /// O(1) amortized lookup for the nearest subsequent direct non-shadow.mem
  /// callee in the same BasicBlock (populated once per queried BB).
  const Function *findCalledFunction(const CallBase *MemSsaCB) {
    if (!MemSsaCB)
      return nullptr;
    const BasicBlock *BB = MemSsaCB->getParent();
    auto BBIt = BBArgToCallee.find(BB);
    if (BBIt == BBArgToCallee.end()) {
      DenseMap<const CallBase *, const Function *> Map;
      const Function *NextDirectCallee = nullptr;
      for (auto RIt = BB->rbegin(), REnd = BB->rend(); RIt != REnd; ++RIt) {
        const auto *CB = dyn_cast<CallBase>(&*RIt);
        if (!CB)
          continue;
        const Function *Callee = CB->getCalledFunction();
        if (!Callee)
          continue;
        if (Fns.isAnyShadowMemFn(Callee)) {
          Map[CB] = NextDirectCallee;
        } else {
          NextDirectCallee = Callee;
        }
      }
      BBIt = BBArgToCallee.try_emplace(BB, std::move(Map)).first;
    }
    return BBIt->second.lookup(MemSsaCB);
  }
};

} // namespace detail
} // namespace transforms
} // namespace previrt

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"

#include "Optimization/Prefetch/PrefetchHints.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace llvm {

namespace {
struct CaptureSigKey {
  size_t NumInstrs;
  size_t NumLoads;
  size_t NumPhis;

  bool operator==(const CaptureSigKey &O) const {
    return NumInstrs == O.NumInstrs && NumLoads == O.NumLoads &&
           NumPhis == O.NumPhis;
  }
};
} // namespace

template <> struct DenseMapInfo<CaptureSigKey> {
  static CaptureSigKey getEmptyKey() { return {~size_t(0), 0, 0}; }
  static CaptureSigKey getTombstoneKey() { return {~size_t(0) - 1, 0, 0}; }
  static unsigned getHashValue(const CaptureSigKey &K) {
    return detail::combineHashValue(
        detail::combineHashValue(DenseMapInfo<size_t>::getHashValue(K.NumInstrs),
                                 DenseMapInfo<size_t>::getHashValue(K.NumLoads)),
        DenseMapInfo<size_t>::getHashValue(K.NumPhis));
  }
  static bool isEqual(const CaptureSigKey &A, const CaptureSigKey &B) {
    return A == B;
  }
};

using namespace sampleprof;

bool SWPrefetchingLLVMPass::runOnFunction(Function &F) {
  bool modified = false;
  LoopInfo &LI = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
  const bool wantProfile =
      PrefetchDistanceProviderMode == PrefetchDistanceProvider::Profile;
  const bool wantLBR =
      PrefetchDistanceProviderMode == PrefetchDistanceProvider::LBR;
  const bool wantLLM =
      PrefetchDistanceProviderMode == PrefetchDistanceProvider::LLM;
  const bool wantStatic =
      PrefetchDistanceProviderMode == PrefetchDistanceProvider::StaticAnalysis;

  if (wantProfile && !Reader)
    return false;

  bool samplesExist = false;
  const FunctionSamples *SamplesReaded = nullptr;
  if (Reader) {
    SamplesReaded = Reader->getSamplesFor(F);
    if (SamplesReaded)
      samplesExist = true;
  }

  if (wantProfile && samplesExist) {
    SmallVector<Instruction *, 30> AllCurLoads;
    SmallVector<int64_t, 30> AllPrefetchDist;
    std::vector<SmallVector<Instruction *, 20>> AllCapturedInstrs;
    std::vector<SmallVector<Instruction *, 10>> AllCapturedPhis;
    std::vector<SmallVector<Instruction *, 10>> AllCapturedLoads;

    for (auto &BB : F) {
      if (!LI.getLoopFor(&BB))
        continue;
      for (auto &I : BB) {
        auto *curLoad = dyn_cast<LoadInst>(&I);
        if (!curLoad)
          continue;
        const ErrorOr<Hints> T = getHints(I, SamplesReaded);
        if (!T || T->empty())
          continue;

        Instruction *phi = nullptr;
        SmallVector<Instruction *, 10> Loads;
        SmallVector<Instruction *, 20> Instrs;
        SmallVector<Instruction *, 10> Phis;
        if (!SearchAlgorithm(curLoad, LI, phi, Loads, Instrs, Phis))
          continue;
        for (size_t index = 0; index < Phis.size(); ++index)
          Instrs.push_back(Phis[Phis.size() - 1 - index]);

        const size_t NumHints = T->size();
        size_t HintIdx = 0;
        for (const auto &S_V : *T) {
          ++HintIdx;
          AllCurLoads.push_back(curLoad);
          AllPrefetchDist.push_back(static_cast<int64_t>(S_V.second));
          if (HintIdx == NumHints) {
            AllCapturedInstrs.push_back(std::move(Instrs));
            AllCapturedPhis.push_back(std::move(Phis));
            AllCapturedLoads.push_back(std::move(Loads));
          } else {
            AllCapturedInstrs.push_back(Instrs);
            AllCapturedPhis.push_back(Phis);
            AllCapturedLoads.push_back(Loads);
          }
        }
      }
    }

    // O(N) detection of duplicate capture signatures belonging to >= 2 distinct
    // loads (replaces O(N^3) nested scans + std::find).
    bool correctMappingCheck = false;
    DenseMap<CaptureSigKey, Instruction *> SigToLoad;
    if (AllCurLoads.size() > 1) {
      SigToLoad.reserve(AllCurLoads.size());
      for (size_t i = 0, E = AllCurLoads.size(); i < E; ++i) {
        CaptureSigKey Key{AllCapturedInstrs[i].size(),
                          AllCapturedLoads[i].size(),
                          AllCapturedPhis[i].size()};
        auto [It, Inserted] = SigToLoad.try_emplace(Key, AllCurLoads[i]);
        if (!Inserted && It->second != nullptr && It->second != AllCurLoads[i]) {
          It->second = nullptr; // Sentinel: >= 2 distinct loads share signature
          correctMappingCheck = true;
        }
      }
    }

    SmallPtrSet<Instruction *, 16> AlreadyPrefetched;
    if (correctMappingCheck) {
      for (size_t j = 0, E = AllCurLoads.size(); j < E; ++j) {
        CaptureSigKey Key{AllCapturedInstrs[j].size(),
                          AllCapturedLoads[j].size(),
                          AllCapturedPhis[j].size()};
        if (SigToLoad.lookup(Key) == nullptr)
          continue;
        if (!AlreadyPrefetched.insert(AllCurLoads[j]).second)
          continue;
        if (AllCapturedPhis[j].size() > 1) {
          if (InjectPrefeches(AllCurLoads[j], LI, AllCapturedPhis[j],
                              AllCapturedLoads[j], AllCapturedInstrs[j],
                              AllPrefetchDist[j], true)) {
            modified = true;
          }
        } else if (AllCapturedPhis[j].size() == 1 &&
                   !AllCapturedLoads[j].empty()) {
          if (InjectPrefechesOnePhiPartOne(
                  AllCurLoads[j], LI, AllCapturedPhis[j], AllCapturedLoads[j],
                  AllCapturedInstrs[j], AllPrefetchDist[j], true)) {
            modified = true;
          }
        }
      }
    } else {
      for (size_t j = 0, E = AllCurLoads.size(); j < E; ++j) {
        if (!AlreadyPrefetched.insert(AllCurLoads[j]).second)
          continue;
        if (AllCapturedPhis[j].size() > 1) {
          if (InjectPrefeches(AllCurLoads[j], LI, AllCapturedPhis[j],
                              AllCapturedLoads[j], AllCapturedInstrs[j],
                              AllPrefetchDist[j], true)) {
            modified = true;
          }
        } else if (AllCapturedPhis[j].size() == 1) {
          if (InjectPrefechesOnePhiPartOne(
                  AllCurLoads[j], LI, AllCapturedPhis[j], AllCapturedLoads[j],
                  AllCapturedInstrs[j], AllPrefetchDist[j], true)) {
            modified = true;
          }
        }
      }
    }
  }

  auto parseDistanceList = [&](const cl::list<std::string> &Distances,
                               int64_t &Out) -> bool {
    if (Distances.empty())
      return false;
    for (const auto &e : Distances)
      Out = std::stoull(e);
    return true;
  };

  auto runStaticDistancePrefetch = [&](int64_t pd) {
    DenseMap<Instruction *, size_t> LoadToIdx;
    std::vector<SmallVector<Instruction *, 20>> AllDependentInstsx;
    std::vector<SmallVector<Instruction *, 10>> AllDependentPhisx;
    SmallVector<Instruction *, 10> StrideLoadsx;
    SmallVector<Instruction *, 10> StrideLoadsToKeepx;
    SmallVector<Instruction *, 10> IndirectLoadsx;
    SmallVector<Instruction *, 10> IndirectLoadsToKeepx;
    SmallVector<size_t, 10> LoadsIndexx;

    std::vector<SmallVector<Instruction *, 20>>
        AllDependentInstrsToIndirectLoadx;
    std::vector<SmallVector<Instruction *, 20>> AllDependentInstrsToStrideLoadx;
    std::vector<SmallVector<Instruction *, 10>> AllDependentPhisToStrideLoadx;
    std::vector<SmallVector<Instruction *, 10>> AllDependentPhisToIndirectLoadx;

    SmallPtrSet<Instruction *, 32> CurDepInstSet;

    for (auto &BB : F) {
      if (!LI.getLoopFor(&BB))
        continue;
      for (auto &I : BB) {
        auto *curLoad = dyn_cast<LoadInst>(&I);
        if (!curLoad)
          continue;
        Instruction *phi = nullptr;
        SmallVector<Instruction *, 10> DependentLoadsToCurLoadx;
        SmallVector<Instruction *, 20> DependentInstrsToCurLoadx;
        SmallVector<Instruction *, 10> DependentPhisx;
        if (!IsDep(curLoad, LI, phi, DependentLoadsToCurLoadx,
                   DependentInstrsToCurLoadx, DependentPhisx))
          continue;

        if (!DependentLoadsToCurLoadx.empty()) {
          bool BuiltSet = false;
          for (Instruction *s : DependentLoadsToCurLoadx) {
            auto It = LoadToIdx.find(s);
            if (It == LoadToIdx.end())
              continue;
            const size_t indexOfDepLoad = It->second;
            if (!BuiltSet) {
              CurDepInstSet.clear();
              CurDepInstSet.insert(DependentInstrsToCurLoadx.begin(),
                                   DependentInstrsToCurLoadx.end());
              BuiltSet = true;
            }
            const bool foundAny = llvm::any_of(
                AllDependentInstsx[indexOfDepLoad],
                [&](Instruction *d) { return CurDepInstSet.count(d) != 0; });
            if (foundAny) {
              IndirectLoadsx.push_back(curLoad);
              StrideLoadsx.push_back(s);
              AllDependentInstrsToIndirectLoadx.push_back(
                  DependentInstrsToCurLoadx);
              AllDependentInstrsToStrideLoadx.push_back(
                  AllDependentInstsx[indexOfDepLoad]);
              AllDependentPhisToIndirectLoadx.push_back(DependentPhisx);
              AllDependentPhisToStrideLoadx.push_back(
                  AllDependentPhisx[indexOfDepLoad]);
            }
          }
        }

        LoadToIdx[curLoad] = AllDependentInstsx.size();
        AllDependentInstsx.push_back(std::move(DependentInstrsToCurLoadx));
        AllDependentPhisx.push_back(std::move(DependentPhisx));
      }
    }

    // Build index of IndirectLoadsx -> positions to avoid O(M^2) pair scans.
    DenseMap<Instruction *, SmallVector<size_t, 2>> IndirectLoadIndices;
    IndirectLoadIndices.reserve(IndirectLoadsx.size());
    for (size_t y = 0, E = IndirectLoadsx.size(); y < E; ++y)
      IndirectLoadIndices[IndirectLoadsx[y]].push_back(y);

    SmallPtrSet<Instruction *, 16> LoadsToRemoveSet;
    for (size_t x = 0, E = StrideLoadsx.size(); x < E; ++x) {
      auto It = IndirectLoadIndices.find(StrideLoadsx[x]);
      if (It == IndirectLoadIndices.end())
        continue;
      for (size_t y : It->second) {
        if (AllDependentPhisToStrideLoadx[x] ==
            AllDependentPhisToIndirectLoadx[y]) {
          LoadsToRemoveSet.insert(StrideLoadsx[x]);
          break;
        }
      }
    }

    const size_t RemoveCount = LoadsToRemoveSet.size();
    for (size_t x = 0, E = StrideLoadsx.size(); x < E; ++x) {
      bool kept = true;
      if (RemoveCount > 0) {
        size_t Matched = LoadsToRemoveSet.count(StrideLoadsx[x]);
        if (IndirectLoadsx[x] != StrideLoadsx[x])
          Matched += LoadsToRemoveSet.count(IndirectLoadsx[x]);
        kept = RemoveCount > Matched;
      }
      if (kept) {
        StrideLoadsToKeepx.push_back(StrideLoadsx[x]);
        LoadsIndexx.push_back(x);
        IndirectLoadsToKeepx.push_back(IndirectLoadsx[x]);
      }
    }

    for (size_t x = 0, E = IndirectLoadsToKeepx.size(); x < E; ++x) {
      const size_t Idx = LoadsIndexx[x];
      if (InjectPrefechesOnePhiPartTwo(
              IndirectLoadsToKeepx[x], LI,
              AllDependentPhisToIndirectLoadx[Idx][0],
              AllDependentInstrsToIndirectLoadx[Idx], pd)) {
        modified = true;
      }
      if (InjectPrefechesOnePhiPartTwo(StrideLoadsToKeepx[x], LI,
                                       AllDependentPhisToStrideLoadx[Idx][0],
                                       AllDependentInstrsToStrideLoadx[Idx],
                                       pd * 2)) {
        modified = true;
      }
    }
  };

  if (wantProfile) {
    if (!AutoFDOMapping) {
      int64_t pd = 0;
      if (parseDistanceList(LBR_dist, pd))
        runStaticDistancePrefetch(pd);
    }
  } else if (wantLBR) {
    int64_t pd = 0;
    if (parseDistanceList(LBR_dist, pd))
      runStaticDistancePrefetch(pd);
  } else if (wantLLM) {
    int64_t pd = 0;
    if (parseDistanceList(LLM_dist, pd))
      runStaticDistancePrefetch(pd);
  } else if (wantStatic) {
    // Reserved for static-analysis driven distances.
  }
  return modified;
}

} // namespace llvm

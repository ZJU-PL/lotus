#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"

#include "AliasHelpers.h"
#include "InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/IntraSolver.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

namespace mono {
namespace detail {

constexpr uint32_t kCPInvalidIdx = std::numeric_limits<uint32_t>::max();

enum class CPTag : uint8_t {
  Absent = 0,
  Top = 1,
  Const = 2,
  Bottom = 3,
};

struct DenseCPState {
  bool Unreachable = true;
  std::vector<uint8_t> Tags;
  std::vector<int64_t> Consts;

  static DenseCPState makeBottomState() { return {}; }

  static DenseCPState makeEmptyReachable(uint32_t NumKeys) {
    DenseCPState S;
    S.Unreachable = false;
    S.Tags.assign(NumKeys, static_cast<uint8_t>(CPTag::Absent));
    S.Consts.assign(NumKeys, 0);
    return S;
  }

  CPTag getTag(uint32_t Idx) const {
    return static_cast<CPTag>(Tags[Idx]);
  }

  void setTop(uint32_t Idx) {
    Tags[Idx] = static_cast<uint8_t>(CPTag::Top);
  }

  void setConst(uint32_t Idx, int64_t V) {
    Tags[Idx] = static_cast<uint8_t>(CPTag::Const);
    Consts[Idx] = V;
  }

  void setBottom(uint32_t Idx) {
    Tags[Idx] = static_cast<uint8_t>(CPTag::Bottom);
  }

  void setEntry(uint32_t Idx, CPTag Tag, int64_t Val) {
    Tags[Idx] = static_cast<uint8_t>(Tag);
    Consts[Idx] = Val;
  }
};

class DenseCPDomain {
public:
  using value_type = DenseCPState;
  static constexpr bool is_legacy = false;

  explicit DenseCPDomain(uint32_t NumKeys = 0) : NumKeys(NumKeys) {}

  value_type bottom() const { return DenseCPState::makeBottomState(); }

  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    if (Lhs.Unreachable) {
      return Rhs;
    }
    if (Rhs.Unreachable) {
      return Lhs;
    }
    if (&Lhs == &Rhs) {
      return Lhs;
    }

    value_type Out;
    Out.Unreachable = false;
    Out.Tags.resize(NumKeys);
    Out.Consts.resize(NumKeys);

    const uint8_t *LT = Lhs.Tags.data();
    const uint8_t *RT = Rhs.Tags.data();
    const int64_t *LV = Lhs.Consts.data();
    const int64_t *RV = Rhs.Consts.data();
    uint8_t *OT = Out.Tags.data();
    int64_t *OV = Out.Consts.data();

    for (uint32_t I = 0; I < NumKeys; ++I) {
      const uint8_t A = LT[I];
      const uint8_t B = RT[I];
      if ((A | B) == 0u) {
        OT[I] = static_cast<uint8_t>(CPTag::Absent);
        OV[I] = 0;
      } else if (A == static_cast<uint8_t>(CPTag::Const) &&
                 B == static_cast<uint8_t>(CPTag::Const) && LV[I] == RV[I]) {
        OT[I] = static_cast<uint8_t>(CPTag::Const);
        OV[I] = LV[I];
      } else if (A == static_cast<uint8_t>(CPTag::Bottom)) {
        OT[I] = (B == 0u) ? static_cast<uint8_t>(CPTag::Top) : B;
        OV[I] = RV[I];
      } else if (B == static_cast<uint8_t>(CPTag::Bottom)) {
        OT[I] = (A == 0u) ? static_cast<uint8_t>(CPTag::Top) : A;
        OV[I] = LV[I];
      } else {
        OT[I] = static_cast<uint8_t>(CPTag::Top);
        OV[I] = 0;
      }
    }
    return Out;
  }

  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    if (&Lhs == &Rhs) {
      return true;
    }
    if (Lhs.Unreachable || Rhs.Unreachable) {
      return Lhs.Unreachable == Rhs.Unreachable;
    }
    const uint8_t *LT = Lhs.Tags.data();
    const uint8_t *RT = Rhs.Tags.data();
    const int64_t *LV = Lhs.Consts.data();
    const int64_t *RV = Rhs.Consts.data();
    for (uint32_t I = 0; I < NumKeys; ++I) {
      const uint8_t A = LT[I];
      const uint8_t B = RT[I];
      // Absent and Top both represent unknown values in equal().
      if (A <= 1u) {
        if (B > 1u) {
          return false;
        }
      } else if (A != B ||
                 (A == static_cast<uint8_t>(CPTag::Const) && LV[I] != RV[I])) {
        return false;
      }
    }
    return true;
  }

  value_type widen(const value_type &, const value_type &NewValue) const {
    return NewValue;
  }

private:
  uint32_t NumKeys = 0;
};

using DenseCPAnalysisTypes = LLVMMonoAnalysisTypes<DenseCPState, DenseCPDomain>;

struct CPOperandRef {
  bool IsConstInt = false;
  uint32_t Idx = kCPInvalidIdx;
  int64_t ConstVal = 0;

  void resolve(const DenseCPState &In, CPTag &OutTag, int64_t &OutVal) const {
    if (IsConstInt) {
      OutTag = CPTag::Const;
      OutVal = ConstVal;
      return;
    }
    if (Idx != kCPInvalidIdx) {
      CPTag T = In.getTag(Idx);
      if (T != CPTag::Absent) {
        OutTag = T;
        OutVal = In.Consts[Idx];
        return;
      }
    }
    OutTag = CPTag::Top;
    OutVal = 0;
  }
};

struct CPMemAliasInfo {
  llvm::SmallVector<uint32_t, 8> MustAliasPtrs;
  llvm::SmallVector<uint32_t, 8> MayAliasPtrs;
  llvm::SmallVector<uint32_t, 8> ResolveAliasPtrs;
};

struct CPInstInfo {
  enum class Kind : uint8_t { Other, IntAlloca, IntStore, Load, BinaryOp };
  Kind InstKind = Kind::Other;
  uint32_t SelfIdx = kCPInvalidIdx;
  uint32_t PtrIdx = kCPInvalidIdx;
  uint32_t MemInfoIdx = kCPInvalidIdx;
  unsigned Opcode = 0;
  CPOperandRef Op0;
  CPOperandRef Op1;
};

struct DenseCPContext {
  std::vector<const llvm::Value *> Keys;
  llvm::DenseMap<const llvm::Value *, uint32_t> KeyToIdx;
  std::vector<uint32_t> PointerKeyIdxs;
  PointerBaseGrouping Grouping;
  std::vector<CPMemAliasInfo> MemAliasInfos;
  llvm::DenseMap<const llvm::Value *, uint32_t> PtrBaseToMemInfo;
  llvm::DenseMap<llvm::Instruction *, CPInstInfo> InstInfos;
  AliasMemoizer *SharedMemo = nullptr;
  AliasMemoizer OwnedMemo;

  AliasMemoizer &memo() { return SharedMemo != nullptr ? *SharedMemo : OwnedMemo; }

  uint32_t getOrBuildMemInfo(const llvm::Value *Ptr) {
    if (Ptr == nullptr || !Ptr->getType()->isPointerTy()) {
      return kCPInvalidIdx;
    }
    AliasMemoizer &M = memo();
    const llvm::Value *PtrBase = M.stripCastsCached(Ptr);
    if (PtrBase == nullptr) {
      return kCPInvalidIdx;
    }
    auto It = PtrBaseToMemInfo.find(PtrBase);
    if (It != PtrBaseToMemInfo.end()) {
      return It->second;
    }
    uint32_t Idx = static_cast<uint32_t>(MemAliasInfos.size());
    MemAliasInfos.emplace_back();
    auto &Info = MemAliasInfos.back();
    const bool HaveAA = M.hasAA();

    if (M.usesDyckEquivClasses()) {
      uint32_t SelfGIdx = kCPInvalidIdx;
      auto BaseIt = Grouping.BaseToGroupIdx.find(PtrBase);
      if (BaseIt != Grouping.BaseToGroupIdx.end()) {
        SelfGIdx = BaseIt->second;
        const auto &SelfKeys = Grouping.Groups[SelfGIdx].MemberIdxs;
        Info.MustAliasPtrs.append(SelfKeys.begin(), SelfKeys.end());
        Info.ResolveAliasPtrs.append(SelfKeys.begin(), SelfKeys.end());
      }
      Grouping.forEachDyckMayAliasGroup(
          PtrBase, M, SelfGIdx, [&](const PointerBaseGroup &Group) {
            Info.MayAliasPtrs.append(Group.MemberIdxs.begin(),
                                     Group.MemberIdxs.end());
            Info.ResolveAliasPtrs.append(Group.MemberIdxs.begin(),
                                         Group.MemberIdxs.end());
          });
      PtrBaseToMemInfo.try_emplace(PtrBase, Idx);
      return Idx;
    }

    for (const auto &Group : Grouping.Groups) {
      if (Group.Base == PtrBase) {
        Info.MustAliasPtrs.append(Group.MemberIdxs.begin(),
                                  Group.MemberIdxs.end());
        if (HaveAA) {
          Info.ResolveAliasPtrs.append(Group.MemberIdxs.begin(),
                                       Group.MemberIdxs.end());
        }
        continue;
      }
      if (!HaveAA) {
        Info.MayAliasPtrs.append(Group.MemberIdxs.begin(),
                                 Group.MemberIdxs.end());
        continue;
      }
      auto Res = M.queryStrippedCached(PtrBase, Group.Base);
      if (Res == llvm::AliasResult::MustAlias) {
        Info.MustAliasPtrs.append(Group.MemberIdxs.begin(),
                                  Group.MemberIdxs.end());
        Info.ResolveAliasPtrs.append(Group.MemberIdxs.begin(),
                                     Group.MemberIdxs.end());
      } else if (Res != llvm::AliasResult::NoAlias) {
        Info.MayAliasPtrs.append(Group.MemberIdxs.begin(),
                                 Group.MemberIdxs.end());
        Info.ResolveAliasPtrs.append(Group.MemberIdxs.begin(),
                                     Group.MemberIdxs.end());
      }
    }

    PtrBaseToMemInfo.try_emplace(PtrBase, Idx);
    return Idx;
  }
};

inline bool functionNeedsCPAliasAnalysis(const llvm::Function &F) {
  for (const auto &BB : F) {
    for (const auto &I : BB) {
      if (llvm::isa<llvm::LoadInst>(&I)) {
        return true;
      }
      if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (Store->getValueOperand()->getType()->isIntegerTy()) {
          return true;
        }
      }
    }
  }
  return false;
}

inline DenseCPContext buildDenseCPContext(llvm::Function *F,
                                          lotus::AliasAnalysisWrapper *AA,
                                          AliasMemoizer *SharedMemo = nullptr) {
  DenseCPContext Ctx;
  Ctx.SharedMemo = SharedMemo;
  if (SharedMemo == nullptr) {
    Ctx.OwnedMemo.reset(AA);
  }
  auto InternKey = [&](const llvm::Value *V) -> uint32_t {
    if (V == nullptr) {
      return kCPInvalidIdx;
    }
    auto Res = Ctx.KeyToIdx.try_emplace(V, static_cast<uint32_t>(Ctx.Keys.size()));
    if (Res.second) {
      Ctx.Keys.push_back(V);
      if (V->getType()->isPointerTy()) {
        Ctx.PointerKeyIdxs.push_back(Res.first->second);
      }
    }
    return Res.first->second;
  };

  for (auto &BB : *F) {
    for (auto &I : BB) {
      if (const auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        if (Alloca->getAllocatedType()->isIntegerTy()) {
          InternKey(Alloca);
        }
      } else if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (Store->getValueOperand()->getType()->isIntegerTy()) {
          InternKey(Store->getPointerOperand());
        }
      } else if (const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        InternKey(Load);
      } else if (const auto *Bin = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        InternKey(Bin);
      }
    }
  }

  AliasMemoizer &Memo = Ctx.memo();
  for (uint32_t CandIdx : Ctx.PointerKeyIdxs) {
    Ctx.Grouping.addMember(Ctx.Keys[CandIdx], CandIdx, Memo);
  }
  Ctx.Grouping.buildDyckClasses(Memo);

  auto MakeOpRef = [&](const llvm::Value *V) -> CPOperandRef {
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(V)) {
      return CPOperandRef{true, kCPInvalidIdx, CI->getSExtValue()};
    }
    auto It = Ctx.KeyToIdx.find(V);
    return CPOperandRef{false, It == Ctx.KeyToIdx.end() ? kCPInvalidIdx : It->second, 0};
  };

  Ctx.InstInfos.reserve(estimateInstructionCount(*F));
  for (auto &BB : *F) {
    for (auto &I : BB) {
      CPInstInfo Info;
      if (const auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        if (Alloca->getAllocatedType()->isIntegerTy()) {
          Info.InstKind = CPInstInfo::Kind::IntAlloca;
          Info.SelfIdx = Ctx.KeyToIdx.lookup(Alloca);
        }
      } else if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        if (Store->getValueOperand()->getType()->isIntegerTy()) {
          Info.InstKind = CPInstInfo::Kind::IntStore;
          Info.PtrIdx = Ctx.KeyToIdx.lookup(Store->getPointerOperand());
          Info.Op0 = MakeOpRef(Store->getValueOperand());
          Info.MemInfoIdx = Ctx.getOrBuildMemInfo(Store->getPointerOperand());
        }
      } else if (const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        Info.InstKind = CPInstInfo::Kind::Load;
        Info.SelfIdx = Ctx.KeyToIdx.lookup(Load);
        auto PtrIt = Ctx.KeyToIdx.find(Load->getPointerOperand());
        Info.PtrIdx = PtrIt == Ctx.KeyToIdx.end() ? kCPInvalidIdx : PtrIt->second;
        Info.MemInfoIdx = Ctx.getOrBuildMemInfo(Load->getPointerOperand());
      } else if (const auto *Bin = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        Info.InstKind = CPInstInfo::Kind::BinaryOp;
        Info.SelfIdx = Ctx.KeyToIdx.lookup(Bin);
        Info.Opcode = Bin->getOpcode();
        Info.Op0 = MakeOpRef(Bin->getOperand(0));
        Info.Op1 = MakeOpRef(Bin->getOperand(1));
      }
      Ctx.InstInfos.try_emplace(&I, std::move(Info));
    }
  }

  return Ctx;
}

template <bool DivByZeroIsBottom, bool SkipBottomStore>
class DenseCPProblem final : public IntraMonoProblem<DenseCPAnalysisTypes> {
public:
  DenseCPProblem(llvm::Function *F, lotus::AliasAnalysisWrapper *AA,
                 DenseCPContext Ctx)
      : IntraMonoProblem<DenseCPAnalysisTypes>(
            {F}, AA, DenseCPDomain(static_cast<unsigned>(Ctx.Keys.size()))),
        Ctx(std::move(Ctx)) {}

  mono_container_t normalFlow(llvm::Instruction *Inst,
                              const mono_container_t &In) override {
    if (In.Unreachable) {
      return In;
    }
    auto It = Ctx.InstInfos.find(Inst);
    if (It == Ctx.InstInfos.end()) {
      return In;
    }
    const CPInstInfo &Info = It->second;
    if (Info.InstKind == CPInstInfo::Kind::Other) {
      return In;
    }

    mono_container_t Out = In;

    switch (Info.InstKind) {
    case CPInstInfo::Kind::IntAlloca:
      Out.setTop(Info.SelfIdx);
      return Out;

    case CPInstInfo::Kind::IntStore: {
      CPTag ValTag = CPTag::Top;
      int64_t ValConst = 0;
      Info.Op0.resolve(In, ValTag, ValConst);
      if (SkipBottomStore && ValTag == CPTag::Bottom) {
        return Out;
      }
      Out.setEntry(Info.PtrIdx, ValTag, ValConst);
      if (Info.MemInfoIdx != kCPInvalidIdx) {
        const auto &AliasInfo = Ctx.MemAliasInfos[Info.MemInfoIdx];
        for (uint32_t CandIdx : AliasInfo.MustAliasPtrs) {
          if (Out.getTag(CandIdx) != CPTag::Absent) {
            Out.setEntry(CandIdx, ValTag, ValConst);
          }
        }
        for (uint32_t CandIdx : AliasInfo.MayAliasPtrs) {
          if (Out.getTag(CandIdx) == CPTag::Absent) {
            continue;
          }
          CPTag OldTag = Out.getTag(CandIdx);
          int64_t OldVal = Out.Consts[CandIdx];
          if (SkipBottomStore) {
            // ConstantPropagation::weakJoin
            if (!(OldTag == ValTag &&
                  (OldTag != CPTag::Const || OldVal == ValConst))) {
              Out.setTop(CandIdx);
            }
          } else {
            // FullConstantPropagation::joinValues
            if (OldTag == CPTag::Bottom) {
              Out.setEntry(CandIdx, ValTag, ValConst);
            } else if (ValTag == CPTag::Bottom) {
              // Keep Old
            } else if (OldTag == CPTag::Const && ValTag == CPTag::Const &&
                       OldVal == ValConst) {
              // Keep Const
            } else {
              Out.setTop(CandIdx);
            }
          }
        }
      }
      return Out;
    }

    case CPInstInfo::Kind::Load: {
      if (Info.PtrIdx != kCPInvalidIdx && In.getTag(Info.PtrIdx) != CPTag::Absent) {
        Out.setEntry(Info.SelfIdx, In.getTag(Info.PtrIdx),
                     In.Consts[Info.PtrIdx]);
        return Out;
      }
      if (Info.MemInfoIdx != kCPInvalidIdx) {
        const auto &Aliases = Ctx.MemAliasInfos[Info.MemInfoIdx].ResolveAliasPtrs;
        bool Found = false;
        CPTag ResTag = CPTag::Top;
        int64_t ResVal = 0;
        for (uint32_t CandIdx : Aliases) {
          CPTag CT = In.getTag(CandIdx);
          if (CT == CPTag::Absent) {
            continue;
          }
          int64_t CV = In.Consts[CandIdx];
          if (!Found) {
            ResTag = CT;
            ResVal = CV;
            Found = true;
          } else if (!(ResTag == CT &&
                       (ResTag != CPTag::Const || ResVal == CV))) {
            Out.setTop(Info.SelfIdx);
            return Out;
          }
        }
        if (Found) {
          Out.setEntry(Info.SelfIdx, ResTag, ResVal);
          return Out;
        }
      }
      Out.setTop(Info.SelfIdx);
      return Out;
    }

    case CPInstInfo::Kind::BinaryOp: {
      CPTag LT = CPTag::Top;
      CPTag RT = CPTag::Top;
      int64_t LV = 0;
      int64_t RV = 0;
      Info.Op0.resolve(In, LT, LV);
      Info.Op1.resolve(In, RT, RV);
      if (LT == CPTag::Bottom || RT == CPTag::Bottom) {
        Out.setBottom(Info.SelfIdx);
        return Out;
      }
      if (LT != CPTag::Const || RT != CPTag::Const) {
        Out.setTop(Info.SelfIdx);
        return Out;
      }
      switch (Info.Opcode) {
      case llvm::Instruction::Add:
        Out.setConst(Info.SelfIdx, LV + RV);
        return Out;
      case llvm::Instruction::Sub:
        Out.setConst(Info.SelfIdx, LV - RV);
        return Out;
      case llvm::Instruction::Mul:
        Out.setConst(Info.SelfIdx, LV * RV);
        return Out;
      case llvm::Instruction::SDiv:
        if (RV == 0) {
          Out.setEntry(Info.SelfIdx,
                       DivByZeroIsBottom ? CPTag::Bottom : CPTag::Top, 0);
        } else {
          Out.setConst(Info.SelfIdx, LV / RV);
        }
        return Out;
      case llvm::Instruction::UDiv:
        if (RV == 0) {
          Out.setEntry(Info.SelfIdx,
                       DivByZeroIsBottom ? CPTag::Bottom : CPTag::Top, 0);
        } else {
          Out.setConst(Info.SelfIdx, static_cast<int64_t>(
                                         static_cast<uint64_t>(LV) /
                                         static_cast<uint64_t>(RV)));
        }
        return Out;
      case llvm::Instruction::SRem:
        if (RV == 0) {
          Out.setEntry(Info.SelfIdx,
                       DivByZeroIsBottom ? CPTag::Bottom : CPTag::Top, 0);
        } else {
          Out.setConst(Info.SelfIdx, LV % RV);
        }
        return Out;
      case llvm::Instruction::URem:
        if (RV == 0) {
          Out.setEntry(Info.SelfIdx,
                       DivByZeroIsBottom ? CPTag::Bottom : CPTag::Top, 0);
        } else {
          Out.setConst(Info.SelfIdx, static_cast<int64_t>(
                                         static_cast<uint64_t>(LV) %
                                         static_cast<uint64_t>(RV)));
        }
        return Out;
      default:
        Out.setTop(Info.SelfIdx);
        return Out;
      }
    }

    case CPInstInfo::Kind::Other:
      return Out;
    }
    return Out;
  }

  std::unordered_map<llvm::Instruction *, mono_container_t>
  initialSeeds() override {
    std::unordered_map<llvm::Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    Seeds[&F->getEntryBlock().front()] =
        DenseCPState::makeEmptyReachable(static_cast<uint32_t>(Ctx.Keys.size()));
    return Seeds;
  }

  const DenseCPContext &getContext() const { return Ctx; }

private:
  DenseCPContext Ctx;
};

} // namespace detail
} // namespace mono

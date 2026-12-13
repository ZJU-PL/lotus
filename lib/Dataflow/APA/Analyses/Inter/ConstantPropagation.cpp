#include "Dataflow/APA/Analyses/Inter/ConstantPropagation.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/InstructionSimplify.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"
#include "Dataflow/APA/LLVM/AliasClobberCache.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include "llvm/IR/IntrinsicInst.h"

#include <limits>
#include <vector>

namespace elimination {
namespace {

struct InterConstantPropagationAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = ConstantPropagationMap;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = ConstantPropagationDomain;
};

ConstantPropagationValue makeUnknown() { return ConstantPropagationValue(); }

ConstantPropagationValue makeOverdefined() {
  return ConstantPropagationValue::getOverdefined();
}

ConstantPropagationValue makeConst(const llvm::Constant *Value) {
  if (Value == nullptr) {
    return makeOverdefined();
  }
  return ConstantPropagationValue::get(const_cast<llvm::Constant *>(Value));
}

const llvm::Value *getMemKey(const llvm::Value *Ptr) {
  auto *Base = llvm::getUnderlyingObject(Ptr);
  return Base != nullptr ? Base : Ptr;
}

ConstantPropagationValue resolveValue(const ConstantPropagationMap &In,
                                      const llvm::Value *V) {
  if (auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    if (GV->isConstant() && GV->hasInitializer()) {
      return makeConst(GV->getInitializer());
    }
  }
  if (auto *C = llvm::dyn_cast<llvm::Constant>(V)) {
    return makeConst(C);
  }

  auto It = In.find(V);
  if (It != In.end()) {
    return It->second;
  }
  return makeUnknown();
}

bool isMutableMemoryKey(const llvm::Value *V) {
  return V != nullptr && V->getType()->isPointerTy() &&
         !AliasOracle::isImmutableMemory(V);
}

bool isExactScalarMemorySlot(const llvm::Value *Ptr) {
  if (Ptr == nullptr)
    return false;
  const llvm::Value *Stripped = Ptr->stripPointerCasts();
  if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(Stripped)) {
    if (!GEP->hasAllZeroIndices())
      return false;
    Stripped = GEP->getPointerOperand()->stripPointerCasts();
  }
  if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(Stripped)) {
    return !AI->getAllocatedType()->isAggregateType() &&
           !AI->isArrayAllocation();
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(Stripped)) {
    return !GV->getValueType()->isAggregateType();
  }
  return llvm::isa<llvm::Argument>(Stripped);
}

void markMaskBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
  const std::size_t PageIdx = Idx / ConstantPropagationMap::PAGE_SIZE;
  if (PageIdx >= Mask.size())
    Mask.resize(PageIdx + 1, 0);
  Mask[PageIdx] |= static_cast<std::uint16_t>(
      std::uint16_t{1} << (Idx % ConstantPropagationMap::PAGE_SIZE));
}

ConstantPropagationValue evalBinaryOp(const llvm::Instruction *Inst,
                                      const ConstantPropagationValue &Lhs,
                                      const ConstantPropagationValue &Rhs) {
  if (Lhs.isUnknown() || Rhs.isUnknown() || Lhs.isOverdefined() ||
      Rhs.isOverdefined()) {
    return makeOverdefined();
  }
  if (!Lhs.isConstant() || !Rhs.isConstant()) {
    return makeOverdefined();
  }
  if (Lhs.getConstant()->getType() != Inst->getOperand(0)->getType() ||
      Rhs.getConstant()->getType() != Inst->getOperand(1)->getType())
    return makeOverdefined();

  if (auto *LCI = llvm::dyn_cast<llvm::ConstantInt>(Lhs.getConstant())) {
    if (auto *RCI = llvm::dyn_cast<llvm::ConstantInt>(Rhs.getConstant())) {
      const auto &LA = LCI->getValue();
      const auto &RA = RCI->getValue();
      llvm::APInt Res(LA.getBitWidth(), 0);
      switch (Inst->getOpcode()) {
      case llvm::Instruction::Add:
        Res = LA + RA;
        break;
      case llvm::Instruction::Sub:
        Res = LA - RA;
        break;
      case llvm::Instruction::Mul:
        Res = LA * RA;
        break;
      case llvm::Instruction::SDiv:
      case llvm::Instruction::UDiv:
        if (RA.isZero()) {
          return makeOverdefined();
        }
        Res = Inst->getOpcode() == llvm::Instruction::SDiv ? LA.sdiv(RA)
                                                           : LA.udiv(RA);
        break;
      default:
        break;
      }
      if (Res.getBitWidth() == LA.getBitWidth()) {
        return makeConst(llvm::ConstantInt::get(Inst->getType(), Res));
      }
    }
  }

  auto *Folded = llvm::ConstantFoldBinaryOpOperands(
      Inst->getOpcode(), Lhs.getConstant(), Rhs.getConstant(),
      Inst->getModule()->getDataLayout());
  if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(Folded)) {
    return makeConst(C);
  }
  return makeOverdefined();
}

class InterElimConstantPropagationProblem
    : public LLVMInterEliminationProblem<
          InterConstantPropagationAnalysisTypes> {
public:
  explicit InterElimConstantPropagationProblem(
      llvm::Function *Entry, const AliasOracle &Alias,
      llvm::AssumptionCache *AC = nullptr, llvm::DominatorTree *DT = nullptr,
      llvm::TargetLibraryInfo *TLI = nullptr,
      const dataflow::controlflow::InterCFG *ICF = nullptr)
      : LLVMInterEliminationProblem<InterConstantPropagationAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF),
        DL(Entry != nullptr ? &Entry->getParent()->getDataLayout() : nullptr),
        Alias(Alias), AC(AC), DT(DT), TLI(TLI) {
    buildTransferCache(Entry != nullptr ? Entry->getParent() : nullptr);
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    if (Inst == nullptr)
      return In;
    auto It = Transfers.find(Inst);
    if (It == Transfers.end())
      return In;

    const auto U = this->getAbstractDomain().universe();
    if (In.universe() != U && In.empty())
      return normalFlow(Inst, this->bottom());

    const auto &Act = It->second;
    const bool SameUniverse = (In.universe() == U);

    auto ResolveOp = [&](const OperandRef &Op) -> ConstantPropagationValue {
      if (Op.IsStatic)
        return Op.StaticVal;
      if (SameUniverse) {
        const auto *V = In.lookupByIndex(Op.Idx);
        return V != nullptr ? *V : makeUnknown();
      }
      return resolveValue(In, Op.Raw);
    };

    auto WithDef = [&](std::size_t KeyIdx, const llvm::Value *KeyRaw,
                       const ConstantPropagationValue &Val) -> fact_t {
      if (SameUniverse) {
        if (const auto *Existing = In.lookupByIndex(KeyIdx)) {
          if (*Existing == Val)
            return In;
        }
        fact_t Out = In;
        Out.setByIndex(KeyIdx, Val);
        return Out;
      }
      if (const auto *Existing = In.lookup(KeyRaw)) {
        if (*Existing == Val)
          return In;
      }
      fact_t Out = In;
      Out.set(KeyRaw, Val);
      return Out;
    };

    switch (Act.Kind) {
    case TransferKind::AllocaInt:
      return WithDef(Act.DefIdx, Inst, makeUnknown());

    case TransferKind::Store: {
      const auto Val = ResolveOp(Act.Op0);
      const auto Stored =
          (Act.ExactScalarSlot && Val.isConstant()) ? Val : makeOverdefined();
      if (!Alias.isEnabled())
        return WithDef(Act.MemKeyIdx, Act.MemKeyRaw, Stored);

      const auto *Store = llvm::cast<llvm::StoreInst>(Inst);
      if (!Alias.usesLLVMAA() && SameUniverse) {
        const auto &Mask = ClobberCache.getStoreClobberMask(
            Alias, Store, Act.MemKeyIdx, U->Keys, isMutableMemoryKey);
        if (Mask.empty()) {
          return AliasOracle::isImmutableMemory(Act.MemKeyRaw)
                     ? In
                     : WithDef(Act.MemKeyIdx, Act.MemKeyRaw, Stored);
        }
        fact_t Out = In;
        if (!AliasOracle::isImmutableMemory(Act.MemKeyRaw))
          Out.setByIndex(Act.MemKeyIdx, Stored);
        Out.setMatchingPresent(Mask, makeOverdefined());
        return Out;
      }

      fact_t Out = In;
      if (!AliasOracle::isImmutableMemory(Act.MemKeyRaw)) {
        if (SameUniverse)
          Out.setByIndex(Act.MemKeyIdx, Stored);
        else
          Out.set(Act.MemKeyRaw, Stored);
      }
      ClobberCache.clobberStoreAliases(
          Alias, Store, Act.MemKeyIdx, Act.MemKeyRaw, Out, U, SameUniverse,
          isMutableMemoryKey, makeOverdefined(),
          [](const ConstantPropagationValue &V) { return V.isOverdefined(); });
      return Out;
    }

    case TransferKind::Load: {
      if (!Act.ExactScalarSlot)
        return WithDef(Act.DefIdx, Inst, makeOverdefined());
      const auto *Existing =
          SameUniverse ? In.lookupByIndex(Act.MemKeyIdx) : In.lookup(Act.MemKeyRaw);
      if (Existing != nullptr)
        return WithDef(Act.DefIdx, Inst, *Existing);
      if (Act.IsGlobalMemKey)
        return WithDef(Act.DefIdx, Inst, Act.Op0.StaticVal);
      return In;
    }

    case TransferKind::BinaryOp:
      return WithDef(Act.DefIdx, Inst,
                     evalBinaryOp(Inst, ResolveOp(Act.Op0),
                                  ResolveOp(Act.Op1)));

    case TransferKind::ICmp: {
      const auto *ICmp = llvm::cast<llvm::ICmpInst>(Inst);
      auto Lhs = ResolveOp(Act.Op0);
      auto Rhs = ResolveOp(Act.Op1);
      if (!Lhs.isConstant() || !Rhs.isConstant() ||
          Lhs.getConstant()->getType() != ICmp->getOperand(0)->getType() ||
          Rhs.getConstant()->getType() != ICmp->getOperand(1)->getType()) {
        return WithDef(Act.DefIdx, Inst, makeOverdefined());
      }
      auto *Folded = llvm::ConstantFoldCompareInstOperands(
          ICmp->getPredicate(), Lhs.getConstant(), Rhs.getConstant(), *DL);
      return WithDef(Act.DefIdx, Inst,
                     makeConst(llvm::dyn_cast_or_null<llvm::Constant>(Folded)));
    }

    case TransferKind::FCmp: {
      const auto *FCmp = llvm::cast<llvm::FCmpInst>(Inst);
      auto Lhs = ResolveOp(Act.Op0);
      auto Rhs = ResolveOp(Act.Op1);
      if (!Lhs.isConstant() || !Rhs.isConstant() ||
          Lhs.getConstant()->getType() != FCmp->getOperand(0)->getType() ||
          Rhs.getConstant()->getType() != FCmp->getOperand(1)->getType()) {
        return WithDef(Act.DefIdx, Inst, makeOverdefined());
      }
      auto *Folded = llvm::ConstantFoldCompareInstOperands(
          FCmp->getPredicate(), Lhs.getConstant(), Rhs.getConstant(), *DL);
      return WithDef(Act.DefIdx, Inst,
                     makeConst(llvm::dyn_cast_or_null<llvm::Constant>(Folded)));
    }

    case TransferKind::CallOrGeneric: {
      fact_t Out = In;
      if (Act.NeedsGenericFold) {
        llvm::SmallVector<llvm::Constant *, 4> Ops;
        Ops.reserve(Act.Ops.size());
        bool AllConst = true;
        for (std::size_t I = 0; I < Act.Ops.size(); ++I) {
          const auto CV = ResolveOp(Act.Ops[I]);
          if (!CV.isConstant()) {
            AllConst = false;
            break;
          }
          auto *C = CV.getConstant();
          if (C == nullptr || C->getType() != Inst->getOperand(I)->getType()) {
            AllConst = false;
            break;
          }
          Ops.push_back(C);
        }
        if (AllConst) {
          auto *Folded = llvm::ConstantFoldInstOperands(
              const_cast<llvm::Instruction *>(Inst), Ops, *DL);
          if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(Folded)) {
            if (SameUniverse)
              Out.setByIndex(Act.DefIdx, makeConst(C));
            else
              Out.set(Inst, makeConst(C));
            return Out;
          }
        }
        if (Act.HasStaticConstant) {
          if (SameUniverse)
            Out.setByIndex(Act.DefIdx, Act.StaticConstVal);
          else
            Out.set(Inst, Act.StaticConstVal);
          return Out;
        }
      }
      return Out;
    }
    }
    return In;
  }

  fact_t callFlow(n_t CallSite, f_t Callee, const fact_t &In) override {
    fact_t Out = filterGlobals(In);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr)
      return Out;

    const auto U = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == U);

    if (auto CallIt = DirectCalls.find(Call);
        CallIt != DirectCalls.end() && CallIt->second.Callee == Callee) {
      for (const auto &Arg : CallIt->second.Args) {
        ConstantPropagationValue Val = makeUnknown();
        if (Arg.ActualOp.IsStatic) {
          Val = Arg.ActualOp.StaticVal;
        } else if (SameUniverse) {
          if (const auto *Found = In.lookupByIndex(Arg.ActualOp.Idx))
            Val = *Found;
        } else {
          Val = resolveValue(In, Arg.ActualOp.Raw);
        }
        if (Arg.FormalIsPtr) {
          const auto *MemFound =
              SameUniverse ? In.lookupByIndex(Arg.ActualMemKeyIdx)
                           : In.lookup(Arg.ActualMemKeyRaw);
          if (MemFound != nullptr)
            Val = *MemFound;
        }
        Out.setByIndex(Arg.FormalIdx, Val);
      }
      return Out;
    }

    llvm_inter::forEachActualFormalPair(
        Call, Callee,
        [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned /*Index*/) {
          Out[Formal] = resolveValue(In, Actual);
          if (Formal->getType()->isPointerTy()) {
            auto *ActualKey = getMemKey(Actual);
            if (const auto *It = In.lookup(ActualKey)) {
              Out[Formal] = *It;
            }
          }
        });
    return Out;
  }

  fact_t returnFlow(n_t CallSite, f_t /*Callee*/, n_t ExitStmt, n_t /*RetSite*/,
                    const fact_t &In) override {
    fact_t Out = filterGlobals(In);

    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr) {
      return Out;
    }

    const auto U = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == U);
    auto *Callee = ExitStmt != nullptr ? ExitStmt->getFunction() : nullptr;

    if (Callee != nullptr && !In.empty()) {
      if (auto CallIt = DirectCalls.find(Call);
          CallIt != DirectCalls.end() && CallIt->second.Callee == Callee) {
        for (const auto &Arg : CallIt->second.Args) {
          if (!Arg.FormalIsPtr)
            continue;
          const auto *Found = SameUniverse ? In.lookupByIndex(Arg.FormalIdx)
                                           : In.lookup(Arg.FormalRaw);
          if (Found != nullptr)
            Out.setByIndex(Arg.ActualMemKeyIdx, *Found);
        }
      } else {
        llvm_inter::forEachActualFormalPair(
            Call, Callee,
            [&](llvm::Value *Actual, llvm::Argument *Formal,
                unsigned /*Index*/) {
              if (!Formal->getType()->isPointerTy())
                return;
              if (const auto *Found = In.lookup(Formal))
                Out[getMemKey(Actual)] = *Found;
            });
      }
    }

    if (Ret == nullptr || Call->getType()->isVoidTy())
      return Out;

    auto *RetVal = Ret->getReturnValue();
    if (RetVal == nullptr)
      return Out;

    ConstantPropagationValue RetConstVal = makeUnknown();
    if (auto RetIt = ReturnInfos.find(Ret); RetIt != ReturnInfos.end()) {
      const auto &Op = RetIt->second;
      if (Op.IsStatic)
        RetConstVal = Op.StaticVal;
      else if (SameUniverse) {
        if (const auto *Found = In.lookupByIndex(Op.Idx))
          RetConstVal = *Found;
      } else {
        RetConstVal = resolveValue(In, Op.Raw);
      }
    } else {
      RetConstVal = resolveValue(In, RetVal);
    }

    if (RetConstVal.isConstant() &&
        RetConstVal.getConstant()->getType() != Call->getType()) {
      RetConstVal = makeOverdefined();
    }
    if (auto CallIdxIt = CallSiteIndices.find(Call);
        CallIdxIt != CallSiteIndices.end()) {
      Out.setByIndex(CallIdxIt->second, RetConstVal);
    } else {
      Out[CallSite] = RetConstVal;
    }
    return Out;
  }

  fact_t callToRetFlow(n_t CallSite, n_t /*RetSite*/,
                       const std::vector<f_t> &Callees,
                       const fact_t &In) override {
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr) {
      return In;
    }

    const auto U = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == U);
    if (const auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(Call)) {
      if (llvm::isa<llvm::MemIntrinsic>(II)) {
        fact_t Out = In;
        if (SameUniverse && !Alias.isEnabled())
          syncUniverseMasks();
        ClobberCache.clobberCall(
            Alias, Call, Out, U, PointerMaskPages, isMutableMemoryKey,
            makeOverdefined(),
            [](const ConstantPropagationValue &V) { return V.isOverdefined(); });
        return Out;
      }
    }

    bool AllDefined = !Callees.empty();
    for (auto *Callee : Callees) {
      if (Callee == nullptr || Callee->isDeclaration() || Callee->empty()) {
        AllDefined = false;
        break;
      }
    }

    auto CallIdxIt = CallSiteIndices.find(Call);
    const bool HaveCallIdx = (CallIdxIt != CallSiteIndices.end());

    if (AllDefined) {
      if (In.empty())
        return In;
      fact_t Out = In;
      if (!Call->getType()->isVoidTy()) {
        if (SameUniverse && HaveCallIdx)
          Out.eraseByIndex(CallIdxIt->second);
        else
          Out.erase(CallSite);
      }
      if (Call->mayWriteToMemory()) {
        llvm::SmallPtrSet<const llvm::Value *, 8> HandledKeys;
        ClobberCache.eraseModifiedGlobals(Alias, Call, Out, U, SameUniverse,
                                          isMutableMemoryKey, HandledKeys);

        if (auto DirectIt = DirectCalls.find(Call);
            DirectIt != DirectCalls.end()) {
          for (const auto &Arg : DirectIt->second.Args) {
            if (Arg.FormalIsPtr && Arg.ActualIsExactScalarPtr) {
              HandledKeys.insert(Arg.ActualMemKeyRaw);
              if (SameUniverse && Arg.ActualMemKeyIdx != kInvalidIdx)
                Out.eraseByIndex(Arg.ActualMemKeyIdx);
              else
                Out.erase(Arg.ActualMemKeyRaw);
            }
          }
        } else {
          for (const auto &ArgOp : Call->args()) {
            const llvm::Value *Actual = ArgOp.get();
            if (Actual != nullptr && Actual->getType()->isPointerTy() &&
                isExactScalarMemorySlot(Actual)) {
              const llvm::Value *Key = getMemKey(Actual);
              HandledKeys.insert(Key);
              Out.erase(Key);
            }
          }
        }

        ClobberCache.clobberNonHandledCallAliases(
            Alias, Call, Out, U, SameUniverse, isMutableMemoryKey, HandledKeys,
            makeOverdefined(),
            [](const ConstantPropagationValue &V) { return V.isOverdefined(); });
      }
      return Out;
    }

    fact_t Out = In;
    if (Call->mayWriteToMemory()) {
      if (SameUniverse && !Alias.isEnabled())
        syncUniverseMasks();
      ClobberCache.clobberCall(
          Alias, Call, Out, U, PointerMaskPages, isMutableMemoryKey,
          makeOverdefined(),
          [](const ConstantPropagationValue &V) { return V.isOverdefined(); });
    }
    if (!Call->getType()->isVoidTy()) {
      const auto Overdefined = makeOverdefined();
      if (SameUniverse && HaveCallIdx)
        Out.setByIndex(CallIdxIt->second, Overdefined);
      else
        Out.set(CallSite, Overdefined);
    }
    return Out;
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry == nullptr || Entry->empty()) {
      return Seeds;
    }
    Seeds[&*Entry->getEntryBlock().begin()] = this->bottom();
    return Seeds;
  }

private:
  static constexpr std::size_t kInvalidIdx =
      (std::numeric_limits<std::size_t>::max)();

  enum class TransferKind : std::uint8_t {
    AllocaInt,
    Store,
    Load,
    BinaryOp,
    ICmp,
    FCmp,
    CallOrGeneric,
  };

  struct OperandRef {
    ConstantPropagationValue StaticVal;
    bool IsStatic = false;
    std::size_t Idx = kInvalidIdx;
    const llvm::Value *Raw = nullptr;
  };

  struct CompiledTransfer {
    TransferKind Kind = TransferKind::CallOrGeneric;
    std::size_t DefIdx = kInvalidIdx;
    std::size_t MemKeyIdx = kInvalidIdx;
    const llvm::Value *MemKeyRaw = nullptr;
    bool IsGlobalMemKey = false;
    bool ExactScalarSlot = true;
    bool MayWriteMemory = false;
    bool NeedsGenericFold = false;
    bool HasStaticConstant = false;
    ConstantPropagationValue StaticConstVal;
    OperandRef Op0;
    OperandRef Op1;
    llvm::SmallVector<OperandRef, 4> Ops;
  };

  struct DirectCallArg {
    OperandRef ActualOp;
    const llvm::Value *ActualMemKeyRaw = nullptr;
    std::size_t ActualMemKeyIdx = kInvalidIdx;
    const llvm::Argument *FormalRaw = nullptr;
    std::size_t FormalIdx = kInvalidIdx;
    bool FormalIsPtr = false;
    bool ActualIsExactScalarPtr = false;
  };

  struct DirectCallInfo {
    llvm::Function *Callee = nullptr;
    llvm::SmallVector<DirectCallArg, 4> Args;
  };

  const llvm::DataLayout *DL = nullptr;
  AliasOracle Alias;
  llvm::AssumptionCache *AC = nullptr;
  llvm::DominatorTree *DT = nullptr;
  llvm::TargetLibraryInfo *TLI = nullptr;
  llvm::DenseMap<const llvm::Instruction *, CompiledTransfer> Transfers;
  llvm::DenseMap<const llvm::CallBase *, DirectCallInfo> DirectCalls;
  llvm::DenseMap<const llvm::CallBase *, std::size_t> CallSiteIndices;
  llvm::DenseMap<const llvm::ReturnInst *, OperandRef> ReturnInfos;
  mutable std::vector<std::uint16_t> PointerMaskPages;
  mutable std::vector<std::uint16_t> GlobalMaskPages;
  mutable std::size_t SyncedUniverseCount = 0;
  mutable AliasClobberCache ClobberCache;

  void syncUniverseMasks() const {
    const auto U = this->getAbstractDomain().universe();
    const std::size_t CurSize = U->size();
    if (SyncedUniverseCount == CurSize)
      return;
    for (std::size_t Idx = SyncedUniverseCount; Idx < CurSize; ++Idx) {
      const llvm::Value *V = U->Keys[Idx];
      if (V == nullptr)
        continue;
      if (V->getType()->isPointerTy())
        markMaskBit(PointerMaskPages, Idx);
      if (llvm::isa<llvm::GlobalValue>(V))
        markMaskBit(GlobalMaskPages, Idx);
    }
    SyncedUniverseCount = CurSize;
  }

  fact_t filterGlobals(const fact_t &In) const {
    if (In.empty())
      return this->bottom();
    const auto U = this->getAbstractDomain().universe();
    if (In.universe() == U) {
      syncUniverseMasks();
      return fact_t::filterByMask(In, GlobalMaskPages);
    }
    fact_t Out = this->bottom();
    llvm_inter::copyGlobalValueFacts(In, Out);
    return Out;
  }

  void buildTransferCache(llvm::Module *M) {
    if (M == nullptr)
      return;
    const auto U = this->getAbstractDomain().universe();
    auto InternKey = [&](const llvm::Value *V) -> std::size_t {
      const std::size_t Idx = U->intern(V);
      if (V != nullptr) {
        if (V->getType()->isPointerTy() && !AliasOracle::isImmutableMemory(V))
          markMaskBit(PointerMaskPages, Idx);
        if (llvm::isa<llvm::GlobalValue>(V))
          markMaskBit(GlobalMaskPages, Idx);
      }
      return Idx;
    };
    auto CompileOp = [&](const llvm::Value *V) -> OperandRef {
      OperandRef Ref;
      Ref.Raw = V;
      if (auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(V)) {
        if (GV->isConstant() && GV->hasInitializer()) {
          Ref.IsStatic = true;
          Ref.StaticVal = makeConst(GV->getInitializer());
          return Ref;
        }
      }
      if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V)) {
        Ref.IsStatic = true;
        Ref.StaticVal = makeConst(C);
        return Ref;
      }
      if (V != nullptr)
        Ref.Idx = InternKey(V);
      return Ref;
    };

    for (auto &GV : M->global_values())
      InternKey(&GV);
    U->padToPageBoundary();
    for (auto &F : *M) {
      for (auto &Arg : F.args())
        InternKey(&Arg);
    }

    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (const auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(&I)) {
            if (auto *RetVal = Ret->getReturnValue())
              ReturnInfos.try_emplace(Ret, CompileOp(RetVal));
            continue;
          }

          if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (!Call->getType()->isVoidTy())
              CallSiteIndices.try_emplace(Call, InternKey(Call));
            if (auto *Callee = Call->getCalledFunction()) {
              DirectCallInfo Info;
              Info.Callee = Callee;
              llvm_inter::forEachActualFormalPair(
                  const_cast<llvm::CallBase *>(Call), Callee,
                  [&](llvm::Value *Actual, llvm::Argument *Formal,
                      unsigned /*Index*/) {
                    DirectCallArg Arg;
                    Arg.ActualOp = CompileOp(Actual);
                    Arg.FormalRaw = Formal;
                    Arg.FormalIdx = InternKey(Formal);
                    Arg.FormalIsPtr = Formal->getType()->isPointerTy();
                    if (Arg.FormalIsPtr) {
                      Arg.ActualMemKeyRaw = getMemKey(Actual);
                      Arg.ActualMemKeyIdx = InternKey(Arg.ActualMemKeyRaw);
                      Arg.ActualIsExactScalarPtr =
                          isExactScalarMemorySlot(Actual);
                    }
                    Info.Args.push_back(Arg);
                  });
              DirectCalls.try_emplace(Call, std::move(Info));
            }
          }

          if (const auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
            if (Alloca->getAllocatedType()->isIntegerTy()) {
              CompiledTransfer Act;
              Act.Kind = TransferKind::AllocaInt;
              Act.DefIdx = InternKey(Alloca);
              Transfers.try_emplace(&I, std::move(Act));
            }
            continue;
          }

          if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            auto *Ptr = Store->getPointerOperand();
            if (Ptr == nullptr)
              continue;
            CompiledTransfer Act;
            Act.Kind = TransferKind::Store;
            Act.MemKeyRaw = getMemKey(Ptr);
            Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
            Act.ExactScalarSlot = isExactScalarMemorySlot(Ptr);
            Act.Op0 = CompileOp(Store->getValueOperand());
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Load;
            Act.DefIdx = InternKey(Load);
            Act.MemKeyRaw = getMemKey(Load->getPointerOperand());
            Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
            Act.ExactScalarSlot =
                isExactScalarMemorySlot(Load->getPointerOperand());
            if (llvm::isa<llvm::GlobalVariable>(Act.MemKeyRaw)) {
              Act.IsGlobalMemKey = true;
              Act.Op0 = CompileOp(Act.MemKeyRaw);
            }
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (const auto *Op = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::BinaryOp;
            Act.DefIdx = InternKey(Op);
            Act.Op0 = CompileOp(Op->getOperand(0));
            Act.Op1 = CompileOp(Op->getOperand(1));
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (const auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::ICmp;
            Act.DefIdx = InternKey(ICmp);
            Act.Op0 = CompileOp(ICmp->getOperand(0));
            Act.Op1 = CompileOp(ICmp->getOperand(1));
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          if (const auto *FCmp = llvm::dyn_cast<llvm::FCmpInst>(&I)) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::FCmp;
            Act.DefIdx = InternKey(FCmp);
            Act.Op0 = CompileOp(FCmp->getOperand(0));
            Act.Op1 = CompileOp(FCmp->getOperand(1));
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }

          const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
          const bool MayWrite = (Call != nullptr && Call->mayWriteToMemory());
          const bool NeedsFold = (DL != nullptr && !I.getType()->isVoidTy());
          if (!MayWrite && !NeedsFold)
            continue;

          CompiledTransfer Act;
          Act.Kind = TransferKind::CallOrGeneric;
          Act.MayWriteMemory = MayWrite;
          Act.NeedsGenericFold = NeedsFold;
          if (NeedsFold) {
            Act.DefIdx = InternKey(&I);
            Act.Ops.reserve(I.getNumOperands());
            for (unsigned Idx = 0; Idx < I.getNumOperands(); ++Idx)
              Act.Ops.push_back(CompileOp(I.getOperand(Idx)));

            if (!llvm::isa<llvm::CastInst>(I)) {
              llvm::SimplifyQuery SQ(*DL, TLI, DT, AC, nullptr, true);
              SQ.CxtI = &I;
              if (auto *Simplified = llvm::SimplifyInstruction(&I, SQ)) {
                if (auto *C = llvm::dyn_cast<llvm::Constant>(Simplified)) {
                  Act.HasStaticConstant = true;
                  Act.StaticConstVal = makeConst(C);
                }
              }
            }
          }
          Transfers.try_emplace(&I, std::move(Act));
        }
      }
    }
    SyncedUniverseCount = U->size();
  }
};

} // namespace

InterConstantPropagationResult runInterElimConstantPropagation(
    llvm::Function *Entry, llvm::AAResults *AA, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, llvm::TargetLibraryInfo *TLI,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  return runInterElimConstantPropagation(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      AC, DT, TLI, ICF, std::move(Options));
}

InterConstantPropagationResult runInterElimConstantPropagation(
    llvm::Function *Entry, const AliasOracle &Alias, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, llvm::TargetLibraryInfo *TLI,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  InterConstantPropagationResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }

  InterElimConstantPropagationProblem Problem(Entry, Alias, AC, DT, TLI, ICF);
  InterEliminationSolver<InterConstantPropagationAnalysisTypes,
                         kDefaultInterElimConstantPropagationCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  return Out;
}

InterConstantPropagationResult runInterSummaryElimConstantPropagation(
    llvm::Function *Entry, llvm::AAResults *AA, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, llvm::TargetLibraryInfo *TLI,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  return runInterSummaryElimConstantPropagation(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      AC, DT, TLI, ICF, std::move(Options));
}

InterConstantPropagationResult runInterSummaryElimConstantPropagation(
    llvm::Function *Entry, const AliasOracle &Alias, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, llvm::TargetLibraryInfo *TLI,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  InterConstantPropagationResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }

  InterElimConstantPropagationProblem Problem(Entry, Alias, AC, DT, TLI, ICF);
  ForwardInterSummarySolver<
      InterConstantPropagationAnalysisTypes,
      kDefaultInterElimConstantPropagationCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination

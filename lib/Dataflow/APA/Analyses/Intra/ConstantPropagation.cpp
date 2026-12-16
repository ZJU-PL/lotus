#include "Dataflow/APA/Analyses/Intra/ConstantPropagation.h"

#include "../SolverKernels.h"

#include "Dataflow/APA/LLVM/AliasClobberCache.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/InstructionSimplify.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/ValueLattice.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include <limits>
#include <vector>

namespace elimination {
namespace {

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

bool isUnknown(const ConstantPropagationValue &V) { return V.isUnknown(); }

bool isOverdefined(const ConstantPropagationValue &V) {
  return V.isOverdefined();
}

bool isConst(const ConstantPropagationValue &V) { return V.isConstant(); }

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

bool isMemoryKey(const llvm::Value *V) {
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

void markPointerMaskBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
  const std::size_t PageIdx = Idx / ConstantPropagationMap::PAGE_SIZE;
  if (PageIdx >= Mask.size())
    Mask.resize(PageIdx + 1, 0);
  Mask[PageIdx] |= static_cast<std::uint16_t>(
      std::uint16_t{1} << (Idx % ConstantPropagationMap::PAGE_SIZE));
}

ConstantPropagationValue evalBinaryOp(const llvm::Instruction *Inst,
                                      const ConstantPropagationValue &Lhs,
                                      const ConstantPropagationValue &Rhs) {
  if (isUnknown(Lhs) || isUnknown(Rhs) || isOverdefined(Lhs) ||
      isOverdefined(Rhs)) {
    return makeOverdefined();
  }

  if (!isConst(Lhs) || !isConst(Rhs)) {
    return makeOverdefined();
  }

  auto *L = Lhs.getConstant();
  auto *R = Rhs.getConstant();
  if (Inst->getType()->isVoidTy()) {
    return makeOverdefined();
  }
  if (L->getType() != Inst->getOperand(0)->getType() ||
      R->getType() != Inst->getOperand(1)->getType())
    return makeOverdefined();
  if (auto *Folded = llvm::ConstantFoldBinaryOpOperands(
          Inst->getOpcode(), L, R, Inst->getModule()->getDataLayout())) {
    return makeConst(Folded);
  }
  return makeOverdefined();
}

ConstantPropagationValue evalICmp(const llvm::ICmpInst *ICmp,
                                  const ConstantPropagationValue &Lhs,
                                  const ConstantPropagationValue &Rhs) {
  if (ICmp == nullptr) {
    return makeOverdefined();
  }
  if (isUnknown(Lhs) || isUnknown(Rhs) || isOverdefined(Lhs) ||
      isOverdefined(Rhs)) {
    return makeOverdefined();
  }
  if (Lhs.isConstant() && Rhs.isConstant() &&
      (Lhs.getConstant()->getType() != ICmp->getOperand(0)->getType() ||
       Rhs.getConstant()->getType() != ICmp->getOperand(1)->getType()))
    return makeOverdefined();

  if (auto *C = Lhs.getCompare(ICmp->getPredicate(), ICmp->getType(), Rhs)) {
    if (llvm::isa<llvm::UndefValue>(C)) {
      return makeOverdefined();
    }
    return makeConst(C);
  }

  if (!isConst(Lhs) || !isConst(Rhs)) {
    return makeOverdefined();
  }

  auto *L = Lhs.getConstant();
  auto *R = Rhs.getConstant();
  auto *Folded = llvm::ConstantFoldCompareInstOperands(
      ICmp->getPredicate(), L, R, ICmp->getModule()->getDataLayout());
  if (auto *CI = llvm::dyn_cast_or_null<llvm::Constant>(Folded)) {
    return makeConst(CI);
  }
  return makeOverdefined();
}

ConstantPropagationValue evalSelect(const llvm::SelectInst *Select,
                                    const ConstantPropagationValue &Cond,
                                    const ConstantPropagationValue &TVal,
                                    const ConstantPropagationValue &FVal) {
  if (Select == nullptr) {
    return makeOverdefined();
  }
  if (const auto *C = Cond.asConstantInteger()) {
    return C->isZero() ? FVal : TVal;
  }
  ConstantPropagationValue Out = TVal;
  Out.mergeIn(FVal);
  return Out;
}

class ElimConstantPropagationProblem
    : public LLVMIntraEliminationProblem<ConstantPropagationMap,
                                         ConstantPropagationDomain> {
public:
  explicit ElimConstantPropagationProblem(
      llvm::Function *F, const AliasOracle &Alias,
      llvm::AssumptionCache *AC = nullptr, llvm::DominatorTree *DT = nullptr,
      llvm::TargetLibraryInfo *TLI = nullptr)
      : LLVMIntraEliminationProblem<ConstantPropagationMap,
                                    ConstantPropagationDomain>(F),
        DL(F != nullptr ? &F->getParent()->getDataLayout() : nullptr),
        Alias(Alias), AC(AC), DT(DT), TLI(TLI) {
    buildTransferCache(F);
  }

  ConstantPropagationMap
  applyTransfer(const transfer_t &T,
                const ConstantPropagationMap &In) const override {
    if (T == nullptr)
      return In;
    auto It = Transfers.find(T);
    if (It == Transfers.end())
      return In;

    const auto &Act = It->second;
    const auto U = this->getAbstractDomain().universe();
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

    auto WithDef =
        [&](std::size_t KeyIdx, const llvm::Value *KeyRaw,
            const ConstantPropagationValue &Val) -> ConstantPropagationMap {
      if (SameUniverse) {
        if (const auto *Existing = In.lookupByIndex(KeyIdx)) {
          if (*Existing == Val)
            return In;
        }
        ConstantPropagationMap Out = In;
        Out.setByIndex(KeyIdx, Val);
        return Out;
      }
      if (const auto *Existing = In.lookup(KeyRaw)) {
        if (*Existing == Val)
          return In;
      }
      ConstantPropagationMap Out = In;
      Out.set(KeyRaw, Val);
      return Out;
    };

    switch (Act.Kind) {
    case TransferKind::AllocaInt:
      return WithDef(Act.DefIdx, T, makeUnknown());

    case TransferKind::Store: {
      const auto Val = ResolveOp(Act.Op0);
      const auto Stored =
          (Act.ExactScalarSlot && Val.isConstant()) ? Val : makeOverdefined();
      if (!Alias.isEnabled())
        return WithDef(Act.MemKeyIdx, Act.MemKeyRaw, Stored);

      const auto *Store = llvm::cast<llvm::StoreInst>(T);
      if (!Alias.usesLLVMAA() && SameUniverse) {
        const auto &Mask = ClobberCache.getStoreClobberMask(
            Alias, Store, Act.MemKeyIdx, U->Keys, isMemoryKey);
        if (Mask.empty()) {
          return AliasOracle::isImmutableMemory(Act.MemKeyRaw)
                     ? In
                     : WithDef(Act.MemKeyIdx, Act.MemKeyRaw, Stored);
        }
        ConstantPropagationMap Out = In;
        if (!AliasOracle::isImmutableMemory(Act.MemKeyRaw))
          Out.setByIndex(Act.MemKeyIdx, Stored);
        Out.setMatchingPresent(Mask, makeOverdefined());
        return Out;
      }

      ConstantPropagationMap Out = In;
      if (!AliasOracle::isImmutableMemory(Act.MemKeyRaw)) {
        if (SameUniverse)
          Out.setByIndex(Act.MemKeyIdx, Stored);
        else
          Out.set(Act.MemKeyRaw, Stored);
      }
      ClobberCache.clobberStoreAliases(
          Alias, Store, Act.MemKeyIdx, Act.MemKeyRaw, Out, U, SameUniverse,
          isMemoryKey, makeOverdefined(),
          [](const ConstantPropagationValue &V) { return V.isOverdefined(); });
      return Out;
    }

    case TransferKind::Load: {
      if (!Act.ExactScalarSlot)
        return WithDef(Act.DefIdx, T, makeOverdefined());
      const auto *Existing =
          SameUniverse ? In.lookupByIndex(Act.MemKeyIdx) : In.lookup(Act.MemKeyRaw);
      if (Existing != nullptr)
        return WithDef(Act.DefIdx, T, *Existing);
      if (Act.IsGlobalMemKey)
        return WithDef(Act.DefIdx, T, Act.Op0.StaticVal);
      return In;
    }

    case TransferKind::BinaryOp:
      return WithDef(Act.DefIdx, T,
                     evalBinaryOp(T, ResolveOp(Act.Op0), ResolveOp(Act.Op1)));

    case TransferKind::Cast: {
      auto Src = ResolveOp(Act.Op0);
      if (!isConst(Src) || DL == nullptr)
        return WithDef(Act.DefIdx, T, makeOverdefined());
      auto *C = Src.getConstant();
      const auto *Cast = llvm::cast<llvm::CastInst>(T);
      if (C != nullptr &&
          llvm::CastInst::castIsValid(Cast->getOpcode(), C, Cast->getType())) {
        auto *Folded = llvm::ConstantFoldCastOperand(Cast->getOpcode(), C,
                                                     Cast->getType(), *DL);
        return WithDef(Act.DefIdx, T, makeConst(Folded));
      }
      return WithDef(Act.DefIdx, T, makeOverdefined());
    }

    case TransferKind::ICmp:
      return WithDef(Act.DefIdx, T,
                     evalICmp(llvm::cast<llvm::ICmpInst>(T), ResolveOp(Act.Op0),
                              ResolveOp(Act.Op1)));

    case TransferKind::FCmp: {
      const auto *FCmp = llvm::cast<llvm::FCmpInst>(T);
      auto Lhs = ResolveOp(Act.Op0);
      auto Rhs = ResolveOp(Act.Op1);
      if (!Lhs.isConstant() || !Rhs.isConstant() ||
          Lhs.getConstant()->getType() != FCmp->getOperand(0)->getType() ||
          Rhs.getConstant()->getType() != FCmp->getOperand(1)->getType()) {
        return WithDef(Act.DefIdx, T, makeOverdefined());
      }
      auto *Folded = llvm::ConstantFoldCompareInstOperands(
          FCmp->getPredicate(), Lhs.getConstant(), Rhs.getConstant(), *DL);
      return WithDef(Act.DefIdx, T,
                     makeConst(llvm::dyn_cast_or_null<llvm::Constant>(Folded)));
    }

    case TransferKind::Select: {
      const auto *Select = llvm::cast<llvm::SelectInst>(T);
      return WithDef(Act.DefIdx, T,
                     evalSelect(Select, ResolveOp(Act.Op0), ResolveOp(Act.Op1),
                                ResolveOp(Act.Op2)));
    }

    case TransferKind::Phi: {
      ConstantPropagationValue Acc = makeUnknown();
      for (const auto &Op : Act.Ops) {
        Acc.mergeIn(ResolveOp(Op));
        if (Acc.isOverdefined())
          break;
      }
      return WithDef(Act.DefIdx, T, Acc);
    }

    case TransferKind::Freeze: {
      auto Val = ResolveOp(Act.Op0);
      return WithDef(Act.DefIdx, T,
                     Val.isConstant() ? Val : makeOverdefined());
    }

    case TransferKind::CallOrGeneric: {
      ConstantPropagationMap Out = In;
      if (Act.MayWriteMemory) {
        if (SameUniverse && !Alias.isEnabled())
          syncPointerMask();
        ClobberCache.clobberCall(
            Alias, llvm::cast<llvm::CallBase>(T), Out, U, PointerMaskPages,
            isMemoryKey, makeOverdefined(),
            [](const ConstantPropagationValue &V) { return V.isOverdefined(); });
      }
      if (Act.NeedsGenericFold) {
        llvm::SmallVector<llvm::Constant *, 4> Ops;
        Ops.reserve(Act.Ops.size());
        bool AllConst = true;
        for (std::size_t I = 0; I < Act.Ops.size(); ++I) {
          const auto CV = ResolveOp(Act.Ops[I]);
          if (!isConst(CV)) {
            AllConst = false;
            break;
          }
          auto *C = CV.getConstant();
          if (C == nullptr || C->getType() != T->getOperand(I)->getType()) {
            AllConst = false;
            break;
          }
          Ops.push_back(C);
        }
        if (AllConst) {
          auto *Folded = llvm::ConstantFoldInstOperands(
              const_cast<llvm::Instruction *>(T), Ops, *DL);
          if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(Folded)) {
            if (SameUniverse)
              Out.setByIndex(Act.DefIdx, makeConst(C));
            else
              Out.set(T, makeConst(C));
            return Out;
          }
        }
        if (Act.HasStaticConstant) {
          if (SameUniverse)
            Out.setByIndex(Act.DefIdx, Act.StaticConstVal);
          else
            Out.set(T, Act.StaticConstVal);
          return Out;
        }
      }
      return Out;
    }
    }
    return In;
  }

  // meet is a symmetric join: for each key present in either map, merge the
  // two lattice values. Keys absent from one side are treated as Unknown
  // (bottom), so mergeIn(Unknown) leaves the other side unchanged — but we
  // must also handle keys present only in Lhs symmetrically.
  ConstantPropagationMap initialFact() const override { return this->bottom(); }

private:
  static constexpr std::size_t kInvalidIdx =
      (std::numeric_limits<std::size_t>::max)();

  enum class TransferKind : std::uint8_t {
    AllocaInt,
    Store,
    Load,
    BinaryOp,
    Cast,
    ICmp,
    FCmp,
    Select,
    Phi,
    Freeze,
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
    OperandRef Op2;
    llvm::SmallVector<OperandRef, 4> Ops;
  };

  const llvm::DataLayout *DL;
  AliasOracle Alias;
  llvm::AssumptionCache *AC = nullptr;
  llvm::DominatorTree *DT = nullptr;
  llvm::TargetLibraryInfo *TLI = nullptr;
  llvm::DenseMap<const llvm::Instruction *, CompiledTransfer> Transfers;
  mutable std::vector<std::uint16_t> PointerMaskPages;
  mutable std::size_t SyncedUniverseCount = 0;
  mutable AliasClobberCache ClobberCache;

  void syncPointerMask() const {
    const auto U = this->getAbstractDomain().universe();
    const std::size_t CurSize = U->size();
    if (SyncedUniverseCount == CurSize)
      return;
    for (std::size_t Idx = SyncedUniverseCount; Idx < CurSize; ++Idx) {
      if (isMemoryKey(U->Keys[Idx]))
        markPointerMaskBit(PointerMaskPages, Idx);
    }
    SyncedUniverseCount = CurSize;
  }

  void buildTransferCache(llvm::Function *F) {
    if (F == nullptr || F->isDeclaration())
      return;
    const auto U = this->getAbstractDomain().universe();
    auto MarkPointerKey = [&](std::size_t Idx, const llvm::Value *Key) {
      if (isMemoryKey(Key))
        markPointerMaskBit(PointerMaskPages, Idx);
    };
    auto InternKey = [&](const llvm::Value *V) -> std::size_t {
      const std::size_t Idx = U->intern(V);
      MarkPointerKey(Idx, V);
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

    for (auto &BB : *F) {
      for (auto &I : BB) {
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

        if (const auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Cast;
          Act.DefIdx = InternKey(Cast);
          Act.Op0 = CompileOp(Cast->getOperand(0));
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

        if (const auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Select;
          Act.DefIdx = InternKey(Select);
          Act.Op0 = CompileOp(Select->getCondition());
          Act.Op1 = CompileOp(Select->getTrueValue());
          Act.Op2 = CompileOp(Select->getFalseValue());
          Transfers.try_emplace(&I, std::move(Act));
          continue;
        }

        if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Phi;
          Act.DefIdx = InternKey(Phi);
          Act.Ops.reserve(Phi->getNumIncomingValues());
          for (const auto &Incoming : Phi->incoming_values())
            Act.Ops.push_back(CompileOp(Incoming.get()));
          Transfers.try_emplace(&I, std::move(Act));
          continue;
        }

        if (const auto *Freeze = llvm::dyn_cast<llvm::FreezeInst>(&I)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Freeze;
          Act.DefIdx = InternKey(Freeze);
          Act.Op0 = CompileOp(Freeze->getOperand(0));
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

          llvm::SimplifyQuery SQ(*DL, TLI, DT, AC, nullptr, true);
          SQ.CxtI = &I;
          if (auto *Simplified = llvm::SimplifyInstruction(&I, SQ)) {
            if (auto *C = llvm::dyn_cast<llvm::Constant>(Simplified)) {
              Act.HasStaticConstant = true;
              Act.StaticConstVal = makeConst(C);
            }
          }
        }
        Transfers.try_emplace(&I, std::move(Act));
      }
    }
    SyncedUniverseCount = U->size();
  }
};

} // namespace

ConstantPropagationResult
runIntraElimConstantPropagation(llvm::Function *F, EliminationOptions Opts) {
  return runIntraElimConstantPropagation(
      F, AliasOracle::defaultDyckAA(F != nullptr ? F->getParent() : nullptr),
      nullptr, nullptr, nullptr, Opts);
}

ConstantPropagationResult
runIntraElimConstantPropagation(llvm::Function *F, llvm::AAResults *AA,
                                EliminationOptions Opts) {
  return runIntraElimConstantPropagation(F, AA, nullptr, nullptr, nullptr,
                                         Opts);
}

ConstantPropagationResult runIntraElimConstantPropagation(
    llvm::Function *F, llvm::AAResults *AA, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, llvm::TargetLibraryInfo *TLI,
    EliminationOptions Opts) {
  return runIntraElimConstantPropagation(
      F, AliasOracle::resolve(AA, F != nullptr ? F->getParent() : nullptr), AC,
      DT, TLI, Opts);
}

ConstantPropagationResult runIntraElimConstantPropagation(
    llvm::Function *F, const AliasOracle &Alias, llvm::AssumptionCache *AC,
    llvm::DominatorTree *DT, llvm::TargetLibraryInfo *TLI,
    EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return ConstantPropagationResult{};
  }

  ElimConstantPropagationProblem Problem(F, Alias, AC, DT, TLI);
  IntraEliminationSolver<
      LLVMAnalysisTypes<ConstantPropagationMap, ConstantPropagationDomain>>
      Solver(Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination

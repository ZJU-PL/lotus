#include "Dataflow/APA/Analyses/Intra/Sign.h"

#include "../SolverKernels.h"

#include "Dataflow/APA/LLVM/AliasClobberCache.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"

#include <limits>
#include <vector>

namespace elimination {
namespace {

bool isIntegerLike(const llvm::Value *V) {
  return V != nullptr && V->getType()->isIntegerTy();
}

SignValue signOfConstant(const llvm::Constant *C) {
  if (const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(C)) {
    if (CI->isZero()) {
      return SignValue::zero();
    }
    return CI->isNegative() ? SignValue::negative() : SignValue::positive();
  }
  return SignValue::top();
}

const llvm::Value *getMemKey(const llvm::Value *Ptr) {
  auto *Base = llvm::getUnderlyingObject(Ptr);
  return Base != nullptr ? Base : Ptr;
}

SignValue resolveValue(const SignMap &In, const llvm::Value *V) {
  if (auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(V)) {
    if (GV->isConstant() && GV->hasInitializer() &&
        GV->getInitializer()->getType()->isIntegerTy()) {
      return signOfConstant(GV->getInitializer());
    }
  }
  if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V)) {
    return signOfConstant(C);
  }
  auto It = In.find(V);
  return It != In.end() ? It->second : SignValue::bottom();
}

SignValue negate(SignValue V) {
  std::uint8_t Mask = SignValue::None;
  if (V.mayBeNegative()) {
    Mask |= SignValue::Positive;
  }
  if (V.mayBeZero()) {
    Mask |= SignValue::Zero;
  }
  if (V.mayBePositive()) {
    Mask |= SignValue::Negative;
  }
  return SignValue(Mask);
}

SignValue addSigns(SignValue L, SignValue R) {
  std::uint8_t Mask = SignValue::None;
  auto AddCase = [&](SignValue A, SignValue B, SignValue Res) {
    if ((L.bits() & A.bits()) != 0 && (R.bits() & B.bits()) != 0) {
      Mask |= Res.bits();
    }
  };
  AddCase(SignValue::negative(), SignValue::negative(), SignValue::negative());
  AddCase(SignValue::negative(), SignValue::zero(), SignValue::negative());
  AddCase(SignValue::zero(), SignValue::negative(), SignValue::negative());
  AddCase(SignValue::zero(), SignValue::zero(), SignValue::zero());
  AddCase(SignValue::zero(), SignValue::positive(), SignValue::positive());
  AddCase(SignValue::positive(), SignValue::zero(), SignValue::positive());
  AddCase(SignValue::positive(), SignValue::positive(), SignValue::positive());
  AddCase(SignValue::negative(), SignValue::positive(), SignValue::top());
  AddCase(SignValue::positive(), SignValue::negative(), SignValue::top());
  return SignValue(Mask);
}

SignValue mulSigns(SignValue L, SignValue R) {
  std::uint8_t Mask = SignValue::None;
  if (L.mayBeZero() || R.mayBeZero()) {
    Mask |= SignValue::Zero;
  }
  if ((L.mayBeNegative() && R.mayBeNegative()) ||
      (L.mayBePositive() && R.mayBePositive())) {
    Mask |= SignValue::Positive;
  }
  if ((L.mayBeNegative() && R.mayBePositive()) ||
      (L.mayBePositive() && R.mayBeNegative())) {
    Mask |= SignValue::Negative;
  }
  return SignValue(Mask);
}

SignValue divSigns(SignValue L, SignValue R) {
  if (R.mayBeZero()) {
    return SignValue::top();
  }
  return mulSigns(L, R);
}

SignValue evalBinaryOp(unsigned Opcode, SignValue L, SignValue R) {
  if (L.isBottom() || R.isBottom()) {
    return SignValue::bottom();
  }
  switch (Opcode) {
  case llvm::Instruction::Add:
    return addSigns(L, R);
  case llvm::Instruction::Sub:
    return addSigns(L, negate(R));
  case llvm::Instruction::Mul:
    return mulSigns(L, R);
  case llvm::Instruction::SDiv:
  case llvm::Instruction::SRem:
    return divSigns(L, R);
  case llvm::Instruction::UDiv:
  case llvm::Instruction::URem:
  case llvm::Instruction::LShr:
    return SignValue::nonNegative();
  case llvm::Instruction::And:
    if (L == SignValue::zero() || R == SignValue::zero()) {
      return SignValue::zero();
    }
    return SignValue::top();
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
    if (L == SignValue::zero()) {
      return R;
    }
    if (R == SignValue::zero()) {
      return L;
    }
    return SignValue::top();
  default:
    return SignValue::top();
  }
}

SignValue evalCast(unsigned Opcode, bool IsI1, SignValue Src) {
  if (Src.isBottom()) {
    return SignValue::bottom();
  }
  switch (Opcode) {
  case llvm::Instruction::ZExt:
  case llvm::Instruction::PtrToInt:
    return SignValue::nonNegative();
  case llvm::Instruction::SExt:
    return Src;
  case llvm::Instruction::Trunc:
    return IsI1 ? SignValue::nonNegative() : SignValue::top();
  default:
    return SignValue::top();
  }
}

bool isMutableMemoryKey(const llvm::Value *V) {
  return V != nullptr && V->getType()->isPointerTy() &&
         !AliasOracle::isImmutableMemory(V);
}

bool isExactScalarIntSlot(const llvm::Value *Ptr) {
  if (Ptr == nullptr)
    return false;
  const llvm::Value *Stripped = Ptr->stripPointerCasts();
  if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(Stripped)) {
    if (!GEP->hasAllZeroIndices())
      return false;
    Stripped = GEP->getPointerOperand()->stripPointerCasts();
  }
  if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(Stripped)) {
    return AI->getAllocatedType()->isIntegerTy() && !AI->isArrayAllocation();
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(Stripped)) {
    return GV->getValueType()->isIntegerTy();
  }
  return llvm::isa<llvm::Argument>(Stripped);
}

void markPointerMaskBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
  const std::size_t PageIdx = Idx / SignMap::PAGE_SIZE;
  if (PageIdx >= Mask.size())
    Mask.resize(PageIdx + 1, 0);
  Mask[PageIdx] |=
      static_cast<std::uint16_t>(std::uint16_t{1} << (Idx % SignMap::PAGE_SIZE));
}

class ElimSignAnalysisProblem
    : public LLVMIntraEliminationProblem<SignMap, SignDomain> {
public:
  ElimSignAnalysisProblem(llvm::Function *F, const AliasOracle &Alias)
      : LLVMIntraEliminationProblem<SignMap, SignDomain>(F), Alias(Alias) {
    buildTransferCache(F);
  }

  SignMap applyTransfer(const transfer_t &T, const SignMap &In) const override {
    if (T == nullptr)
      return In;
    auto It = Transfers.find(T);
    if (It == Transfers.end())
      return In;

    const auto &Act = It->second;
    const auto U = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == U);

    auto ResolveOp = [&](const OperandRef &Op) -> SignValue {
      if (Op.IsStatic)
        return Op.StaticVal;
      if (SameUniverse) {
        const auto *V = In.lookupByIndex(Op.Idx);
        return V != nullptr ? *V : SignValue::bottom();
      }
      return resolveValue(In, Op.Raw);
    };

    auto WithDef = [&](std::size_t KeyIdx, const llvm::Value *KeyRaw,
                       SignValue Val) -> SignMap {
      if (SameUniverse) {
        if (const auto *Existing = In.lookupByIndex(KeyIdx)) {
          if (*Existing == Val)
            return In;
        }
        SignMap Out = In;
        Out.setByIndex(KeyIdx, Val);
        return Out;
      }
      if (const auto *Existing = In.lookup(KeyRaw)) {
        if (*Existing == Val)
          return In;
      }
      SignMap Out = In;
      Out.set(KeyRaw, Val);
      return Out;
    };

    switch (Act.Kind) {
    case TransferKind::AllocaInt:
      return WithDef(Act.DefIdx, T, SignValue::bottom());

    case TransferKind::Store: {
      const SignValue Stored =
          Act.ExactScalarSlot ? ResolveOp(Act.Op0) : SignValue::top();
      if (!Alias.isEnabled())
        return WithDef(Act.MemKeyIdx, Act.MemKeyRaw, Stored);

      const auto *Store = llvm::cast<llvm::StoreInst>(T);
      if (!Alias.usesLLVMAA() && SameUniverse) {
        const auto &Mask = ClobberCache.getStoreClobberMask(
            Alias, Store, Act.MemKeyIdx, U->Keys, isMutableMemoryKey);
        if (Mask.empty()) {
          return AliasOracle::isImmutableMemory(Act.MemKeyRaw)
                     ? In
                     : WithDef(Act.MemKeyIdx, Act.MemKeyRaw, Stored);
        }
        SignMap Out = In;
        if (!AliasOracle::isImmutableMemory(Act.MemKeyRaw))
          Out.setByIndex(Act.MemKeyIdx, Stored);
        Out.setMatchingPresent(Mask, SignValue::top());
        return Out;
      }

      SignMap Out = In;
      if (!AliasOracle::isImmutableMemory(Act.MemKeyRaw)) {
        if (SameUniverse)
          Out.setByIndex(Act.MemKeyIdx, Stored);
        else
          Out.set(Act.MemKeyRaw, Stored);
      }
      ClobberCache.clobberStoreAliases(
          Alias, Store, Act.MemKeyIdx, Act.MemKeyRaw, Out, U, SameUniverse,
          isMutableMemoryKey, SignValue::top(),
          [](const SignValue &V) { return V == SignValue::top(); });
      return Out;
    }

    case TransferKind::Load: {
      if (!Act.ExactScalarSlot)
        return WithDef(Act.DefIdx, T, SignValue::top());
      const auto *Existing =
          SameUniverse ? In.lookupByIndex(Act.MemKeyIdx) : In.lookup(Act.MemKeyRaw);
      return WithDef(Act.DefIdx, T,
                     Existing != nullptr ? *Existing : SignValue::top());
    }

    case TransferKind::BinaryOp:
      return WithDef(Act.DefIdx, T,
                     evalBinaryOp(Act.SubOpcode, ResolveOp(Act.Op0),
                                  ResolveOp(Act.Op1)));

    case TransferKind::Cast:
      return WithDef(Act.DefIdx, T,
                     evalCast(Act.SubOpcode, Act.IsI1, ResolveOp(Act.Op0)));

    case TransferKind::AssignConst:
      return WithDef(Act.DefIdx, T, Act.StaticVal);

    case TransferKind::Select: {
      const auto Cond = ResolveOp(Act.Op0);
      auto TrueVal = ResolveOp(Act.Op1);
      const auto FalseVal = ResolveOp(Act.Op2);
      if (Cond == SignValue::zero())
        return WithDef(Act.DefIdx, T, FalseVal);
      if (!Cond.mayBeZero() && !Cond.isBottom())
        return WithDef(Act.DefIdx, T, TrueVal);
      TrueVal.mergeIn(FalseVal);
      return WithDef(Act.DefIdx, T, TrueVal);
    }

    case TransferKind::Phi: {
      SignValue Acc = SignValue::bottom();
      const auto TopVal = SignValue::top();
      for (const auto &Op : Act.Ops) {
        Acc.mergeIn(ResolveOp(Op));
        if (Acc == TopVal)
          break;
      }
      return WithDef(Act.DefIdx, T, Acc);
    }

    case TransferKind::Freeze:
      return WithDef(Act.DefIdx, T, ResolveOp(Act.Op0));

    case TransferKind::Call: {
      SignMap Out = In;
      if (Act.MayWriteMemory) {
        if (SameUniverse && !Alias.isEnabled())
          syncPointerMask();
        ClobberCache.clobberCall(
            Alias, llvm::cast<llvm::CallBase>(T), Out, U, PointerMaskPages,
            isMutableMemoryKey, SignValue::top(),
            [](const SignValue &V) { return V == SignValue::top(); });
      }
      if (Act.CallReturnsInt) {
        if (SameUniverse)
          Out.setByIndex(Act.DefIdx, SignValue::top());
        else
          Out.set(T, SignValue::top());
      }
      return Out;
    }
    }
    return In;
  }

  SignMap initialFact() const override { return this->bottom(); }

private:
  static constexpr std::size_t kInvalidIdx =
      (std::numeric_limits<std::size_t>::max)();

  enum class TransferKind : std::uint8_t {
    AllocaInt,
    Store,
    Load,
    BinaryOp,
    Cast,
    AssignConst,
    Select,
    Phi,
    Freeze,
    Call,
  };

  struct OperandRef {
    SignValue StaticVal;
    bool IsStatic = false;
    std::size_t Idx = kInvalidIdx;
    const llvm::Value *Raw = nullptr;
  };

  struct CompiledTransfer {
    TransferKind Kind = TransferKind::AssignConst;
    unsigned SubOpcode = 0;
    bool IsI1 = false;
    bool ExactScalarSlot = true;
    bool MayWriteMemory = false;
    bool CallReturnsInt = false;
    SignValue StaticVal;
    std::size_t DefIdx = kInvalidIdx;
    std::size_t MemKeyIdx = kInvalidIdx;
    const llvm::Value *MemKeyRaw = nullptr;
    OperandRef Op0;
    OperandRef Op1;
    OperandRef Op2;
    llvm::SmallVector<OperandRef, 4> Ops;
  };

  AliasOracle Alias;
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
      const llvm::Value *V = U->Keys[Idx];
      if (V != nullptr && isMutableMemoryKey(V))
        markPointerMaskBit(PointerMaskPages, Idx);
    }
    SyncedUniverseCount = CurSize;
  }

  void buildTransferCache(llvm::Function *F) {
    if (F == nullptr)
      return;
    const auto U = this->getAbstractDomain().universe();
    auto InternKey = [&](const llvm::Value *V) -> std::size_t {
      const std::size_t Idx = U->intern(V);
      if (V != nullptr && isMutableMemoryKey(V))
        markPointerMaskBit(PointerMaskPages, Idx);
      return Idx;
    };
    auto CompileOp = [&](const llvm::Value *V) -> OperandRef {
      OperandRef Ref;
      Ref.Raw = V;
      if (auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(V)) {
        if (GV->isConstant() && GV->hasInitializer() &&
            GV->getInitializer()->getType()->isIntegerTy()) {
          Ref.IsStatic = true;
          Ref.StaticVal = signOfConstant(GV->getInitializer());
          return Ref;
        }
      }
      if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V)) {
        Ref.IsStatic = true;
        Ref.StaticVal = signOfConstant(C);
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
          if (Ptr != nullptr &&
              Store->getValueOperand()->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Store;
            Act.MemKeyRaw = getMemKey(Ptr);
            Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
            Act.ExactScalarSlot = isExactScalarIntSlot(Ptr);
            Act.Op0 = CompileOp(Store->getValueOperand());
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
          if (Load->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Load;
            Act.DefIdx = InternKey(Load);
            Act.MemKeyRaw = getMemKey(Load->getPointerOperand());
            Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
            Act.ExactScalarSlot = isExactScalarIntSlot(Load->getPointerOperand());
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *Op = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          if (Op->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::BinaryOp;
            Act.SubOpcode = Op->getOpcode();
            Act.DefIdx = InternKey(Op);
            Act.Op0 = CompileOp(Op->getOperand(0));
            Act.Op1 = CompileOp(Op->getOperand(1));
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
          if (Cast->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Cast;
            Act.SubOpcode = Cast->getOpcode();
            Act.IsI1 = Cast->getType()->isIntegerTy(1);
            Act.DefIdx = InternKey(Cast);
            Act.Op0 = CompileOp(Cast->getOperand(0));
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::AssignConst;
          Act.DefIdx = InternKey(ICmp);
          Act.StaticVal = SignValue::nonNegative();
          Transfers.try_emplace(&I, std::move(Act));
          continue;
        }

        if (const auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
          if (Select->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Select;
            Act.DefIdx = InternKey(Select);
            Act.Op0 = CompileOp(Select->getCondition());
            Act.Op1 = CompileOp(Select->getTrueValue());
            Act.Op2 = CompileOp(Select->getFalseValue());
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
          if (Phi->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Phi;
            Act.DefIdx = InternKey(Phi);
            Act.Ops.reserve(Phi->getNumIncomingValues());
            for (const auto &Incoming : Phi->incoming_values())
              Act.Ops.push_back(CompileOp(Incoming.get()));
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *Freeze = llvm::dyn_cast<llvm::FreezeInst>(&I)) {
          if (Freeze->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Freeze;
            Act.DefIdx = InternKey(Freeze);
            Act.Op0 = CompileOp(Freeze->getOperand(0));
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
          const bool MayWrite = Call->mayWriteToMemory();
          const bool ReturnsInt = Call->getType()->isIntegerTy();
          if (MayWrite || ReturnsInt) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Call;
            Act.MayWriteMemory = MayWrite;
            Act.CallReturnsInt = ReturnsInt;
            if (ReturnsInt)
              Act.DefIdx = InternKey(Call);
            Transfers.try_emplace(&I, std::move(Act));
          }
          continue;
        }

        if (isIntegerLike(&I)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::AssignConst;
          Act.DefIdx = InternKey(&I);
          Act.StaticVal = SignValue::top();
          Transfers.try_emplace(&I, std::move(Act));
        }
      }
    }
    SyncedUniverseCount = U->size();
  }
};

} // namespace

SignResult runIntraElimSign(llvm::Function *F, EliminationOptions Opts) {
  return runIntraElimSign(
      F, AliasOracle::defaultDyckAA(F != nullptr ? F->getParent() : nullptr),
      Opts);
}

SignResult runIntraElimSign(llvm::Function *F, llvm::AAResults *AA,
                            EliminationOptions Opts) {
  return runIntraElimSign(
      F, AliasOracle::resolve(AA, F != nullptr ? F->getParent() : nullptr),
      Opts);
}

SignResult runIntraElimSign(llvm::Function *F, const AliasOracle &Alias,
                            EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return SignResult{};
  }

  ElimSignAnalysisProblem Problem(F, Alias);
  IntraEliminationSolver<LLVMAnalysisTypes<SignMap, SignDomain>> Solver(Problem,
                                                                        Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination

#include "Dataflow/APA/Analyses/Inter/Sign.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"
#include "Dataflow/APA/LLVM/AliasClobberCache.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <limits>
#include <memory>
#include <vector>

namespace elimination {
namespace {

struct InterSignAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = SignMap;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = SignDomain;
};

bool isIntegerLike(const llvm::Value *V) {
  return V != nullptr && V->getType()->isIntegerTy();
}

SignValue signOfConstant(const llvm::Constant *C) {
  if (const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(C)) {
    if (CI->isZero())
      return SignValue::zero();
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
  if (auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V))
    return signOfConstant(C);
  auto It = In.find(V);
  return It != In.end() ? It->second : SignValue::bottom();
}

SignValue negate(SignValue V) {
  std::uint8_t Mask = SignValue::None;
  if (V.mayBeNegative())
    Mask |= SignValue::Positive;
  if (V.mayBeZero())
    Mask |= SignValue::Zero;
  if (V.mayBePositive())
    Mask |= SignValue::Negative;
  return SignValue(Mask);
}

SignValue addSigns(SignValue L, SignValue R) {
  std::uint8_t Mask = SignValue::None;
  auto AddCase = [&](SignValue A, SignValue B, SignValue Result) {
    if ((L.bits() & A.bits()) != 0 && (R.bits() & B.bits()) != 0)
      Mask |= Result.bits();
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
  if (L.mayBeZero() || R.mayBeZero())
    Mask |= SignValue::Zero;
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

SignValue evalBinaryOp(unsigned Opcode, SignValue L, SignValue R) {
  if (L.isBottom() || R.isBottom())
    return SignValue::bottom();
  switch (Opcode) {
  case llvm::Instruction::Add:
    return addSigns(L, R);
  case llvm::Instruction::Sub:
    return addSigns(L, negate(R));
  case llvm::Instruction::Mul:
    return mulSigns(L, R);
  case llvm::Instruction::SDiv:
  case llvm::Instruction::SRem:
    return R.mayBeZero() ? SignValue::top() : mulSigns(L, R);
  case llvm::Instruction::UDiv:
  case llvm::Instruction::URem:
  case llvm::Instruction::LShr:
    return SignValue::nonNegative();
  case llvm::Instruction::And:
    return L == SignValue::zero() || R == SignValue::zero() ? SignValue::zero()
                                                            : SignValue::top();
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
    if (L == SignValue::zero())
      return R;
    if (R == SignValue::zero())
      return L;
    return SignValue::top();
  default:
    return SignValue::top();
  }
}

SignValue evalCast(unsigned Opcode, bool IsI1, SignValue Src) {
  if (Src.isBottom())
    return SignValue::bottom();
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

void markMaskBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
  const std::size_t PageIdx = Idx / SignMap::PAGE_SIZE;
  if (PageIdx >= Mask.size())
    Mask.resize(PageIdx + 1, 0);
  Mask[PageIdx] |=
      static_cast<std::uint16_t>(std::uint16_t{1} << (Idx % SignMap::PAGE_SIZE));
}

class InterSignProblem final
    : public LLVMInterEliminationProblem<InterSignAnalysisTypes> {
public:
  InterSignProblem(llvm::Function *Entry, const AliasOracle &Alias,
                   const dataflow::controlflow::InterCFG *ICF)
      : LLVMInterEliminationProblem<InterSignAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF),
        Alias(Alias) {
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
                       SignValue Val) -> fact_t {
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
      return WithDef(Act.DefIdx, Inst, SignValue::bottom());

    case TransferKind::Store: {
      const SignValue Stored =
          Act.ExactScalarSlot ? ResolveOp(Act.Op0) : SignValue::top();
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
        Out.setMatchingPresent(Mask, SignValue::top());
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
          isMutableMemoryKey, SignValue::top(),
          [](const SignValue &V) { return V == SignValue::top(); });
      return Out;
    }

    case TransferKind::Load: {
      if (!Act.ExactScalarSlot)
        return WithDef(Act.DefIdx, Inst, SignValue::top());
      const auto *Existing =
          SameUniverse ? In.lookupByIndex(Act.MemKeyIdx) : In.lookup(Act.MemKeyRaw);
      return WithDef(Act.DefIdx, Inst,
                     Existing != nullptr ? *Existing : SignValue::top());
    }

    case TransferKind::BinaryOp:
      return WithDef(Act.DefIdx, Inst,
                     evalBinaryOp(Act.SubOpcode, ResolveOp(Act.Op0),
                                  ResolveOp(Act.Op1)));

    case TransferKind::Cast:
      return WithDef(Act.DefIdx, Inst,
                     evalCast(Act.SubOpcode, Act.IsI1, ResolveOp(Act.Op0)));

    case TransferKind::AssignConst:
      return WithDef(Act.DefIdx, Inst, Act.StaticVal);

    case TransferKind::Select: {
      const auto Cond = ResolveOp(Act.Op0);
      auto Value = Cond == SignValue::zero() ? ResolveOp(Act.Op2)
                                             : ResolveOp(Act.Op1);
      if (Cond.mayBeZero() && Cond != SignValue::zero())
        Value.mergeIn(ResolveOp(Act.Op2));
      return WithDef(Act.DefIdx, Inst, Value);
    }

    case TransferKind::Phi: {
      SignValue Value = SignValue::bottom();
      const auto TopVal = SignValue::top();
      for (const auto &Op : Act.Ops) {
        Value.mergeIn(ResolveOp(Op));
        if (Value == TopVal)
          break;
      }
      return WithDef(Act.DefIdx, Inst, Value);
    }

    case TransferKind::Freeze:
      return WithDef(Act.DefIdx, Inst, ResolveOp(Act.Op0));

    case TransferKind::CallClobber:
      return In;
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
        SignValue Val = SignValue::bottom();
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
        [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned) {
          Out[Formal] = resolveValue(In, Actual);
          if (Formal->getType()->isPointerTy()) {
            if (const auto *Found = In.lookup(getMemKey(Actual)))
              Out[Formal] = *Found;
          }
        });
    return Out;
  }

  fact_t returnFlow(n_t CallSite, f_t Callee, n_t ExitStmt, n_t,
                    const fact_t &In) override {
    fact_t Out = filterGlobals(In);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr)
      return Out;

    const auto U = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == U);

    if (!In.empty()) {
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
            [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned) {
              if (!Formal->getType()->isPointerTy())
                return;
              if (const auto *Found = In.lookup(Formal))
                Out[getMemKey(Actual)] = *Found;
            });
      }
    }

    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    if (llvm_inter::hasConcreteReturnValue(Call, Ret)) {
      SignValue RetSign = SignValue::bottom();
      if (auto RetIt = ReturnInfos.find(Ret); RetIt != ReturnInfos.end()) {
        const auto &Op = RetIt->second;
        if (Op.IsStatic)
          RetSign = Op.StaticVal;
        else if (SameUniverse) {
          if (const auto *Found = In.lookupByIndex(Op.Idx))
            RetSign = *Found;
        } else {
          RetSign = resolveValue(In, Op.Raw);
        }
      } else {
        RetSign = resolveValue(In, Ret->getReturnValue());
      }

      if (auto CallIdxIt = CallSiteIndices.find(Call);
          CallIdxIt != CallSiteIndices.end()) {
        Out.setByIndex(CallIdxIt->second, RetSign);
      } else {
        Out[CallSite] = RetSign;
      }
    }
    return Out;
  }

  fact_t callToRetFlow(n_t CallSite, n_t, const std::vector<f_t> &Callees,
                       const fact_t &In) override {
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr)
      return In;

    const auto U = this->getAbstractDomain().universe();
    const bool SameUniverse = (In.universe() == U);
    if (const auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(Call)) {
      if (llvm::isa<llvm::MemIntrinsic>(II)) {
        fact_t Out = In;
        if (SameUniverse && !Alias.isEnabled())
          syncUniverseMasks();
        ClobberCache.clobberCall(
            Alias, Call, Out, U, PointerMaskPages, isMutableMemoryKey,
            SignValue::top(),
            [](const SignValue &V) { return V == SignValue::top(); });
        return Out;
      }
    }

    bool AllDefined = !Callees.empty();
    for (auto *Callee : Callees)
      AllDefined &=
          Callee != nullptr && !Callee->isDeclaration() && !Callee->empty();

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
                isExactScalarIntSlot(Actual)) {
              const llvm::Value *Key = getMemKey(Actual);
              HandledKeys.insert(Key);
              Out.erase(Key);
            }
          }
        }

        ClobberCache.clobberNonHandledCallAliases(
            Alias, Call, Out, U, SameUniverse, isMutableMemoryKey, HandledKeys,
            SignValue::top(),
            [](const SignValue &V) { return V == SignValue::top(); });
      }
      return Out;
    }

    fact_t Out = In;
    if (Call->mayWriteToMemory()) {
      if (SameUniverse && !Alias.isEnabled())
        syncUniverseMasks();
      ClobberCache.clobberCall(
          Alias, Call, Out, U, PointerMaskPages, isMutableMemoryKey,
          SignValue::top(),
          [](const SignValue &V) { return V == SignValue::top(); });
    }
    if (!Call->getType()->isVoidTy()) {
      const auto TopVal = SignValue::top();
      if (SameUniverse && HaveCallIdx)
        Out.setByIndex(CallIdxIt->second, TopVal);
      else
        Out.set(CallSite, TopVal);
    }
    return Out;
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry != nullptr && !Entry->empty())
      Seeds[&Entry->getEntryBlock().front()] = this->bottom();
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
    Cast,
    AssignConst,
    Select,
    Phi,
    Freeze,
    CallClobber,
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
    SignValue StaticVal;
    std::size_t DefIdx = kInvalidIdx;
    std::size_t MemKeyIdx = kInvalidIdx;
    const llvm::Value *MemKeyRaw = nullptr;
    OperandRef Op0;
    OperandRef Op1;
    OperandRef Op2;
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

  AliasOracle Alias;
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
      if (isMutableMemoryKey(V))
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
        if (isMutableMemoryKey(V))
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
                  [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned) {
                    DirectCallArg Arg;
                    Arg.ActualOp = CompileOp(Actual);
                    Arg.FormalRaw = Formal;
                    Arg.FormalIdx = InternKey(Formal);
                    Arg.FormalIsPtr = Formal->getType()->isPointerTy();
                    if (Arg.FormalIsPtr) {
                      Arg.ActualMemKeyRaw = getMemKey(Actual);
                      Arg.ActualMemKeyIdx = InternKey(Arg.ActualMemKeyRaw);
                      Arg.ActualIsExactScalarPtr =
                          isExactScalarIntSlot(Actual);
                    }
                    Info.Args.push_back(Arg);
                  });
              DirectCalls.try_emplace(Call, std::move(Info));
            }
            if (Call->mayWriteToMemory()) {
              CompiledTransfer Act;
              Act.Kind = TransferKind::CallClobber;
              Transfers.try_emplace(&I, std::move(Act));
            }
            continue;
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
            if (Store->getValueOperand()->getType()->isIntegerTy()) {
              CompiledTransfer Act;
              Act.Kind = TransferKind::Store;
              Act.MemKeyRaw = getMemKey(Store->getPointerOperand());
              Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
              Act.ExactScalarSlot =
                  isExactScalarIntSlot(Store->getPointerOperand());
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
              Act.ExactScalarSlot =
                  isExactScalarIntSlot(Load->getPointerOperand());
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
            if (Freeze->getType()->isIntegerTy()) {
              CompiledTransfer Act;
              Act.Kind = TransferKind::Freeze;
              Act.DefIdx = InternKey(Freeze);
              Act.Op0 = CompileOp(Freeze->getOperand(0));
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
    }
    SyncedUniverseCount = U->size();
  }
};

} // namespace

InterSignResult runInterElimSign(llvm::Function *Entry,
                                 const dataflow::controlflow::InterCFG *ICF,
                                 EliminationOptions Options) {
  return runInterElimSign(
      Entry,
      AliasOracle::defaultDyckAA(Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterSignResult runInterElimSign(llvm::Function *Entry, llvm::AAResults *AA,
                                 const dataflow::controlflow::InterCFG *ICF,
                                 EliminationOptions Options) {
  return runInterElimSign(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterSignResult runInterElimSign(llvm::Function *Entry,
                                 const AliasOracle &Alias,
                                 const dataflow::controlflow::InterCFG *ICF,
                                 EliminationOptions Options) {
  InterSignResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }
  InterSignProblem Problem(Entry, Alias, ICF);
  InterEliminationSolver<InterSignAnalysisTypes,
                         kDefaultInterElimSignCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  return Out;
}

InterSignResult
runInterSummaryElimSign(llvm::Function *Entry,
                        const dataflow::controlflow::InterCFG *ICF,
                        PathSummaryEquationOptions Options) {
  return runInterSummaryElimSign(
      Entry,
      AliasOracle::defaultDyckAA(Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterSignResult
runInterSummaryElimSign(llvm::Function *Entry, llvm::AAResults *AA,
                        const dataflow::controlflow::InterCFG *ICF,
                        PathSummaryEquationOptions Options) {
  return runInterSummaryElimSign(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterSignResult
runInterSummaryElimSign(llvm::Function *Entry, const AliasOracle &Alias,
                        const dataflow::controlflow::InterCFG *ICF,
                        PathSummaryEquationOptions Options) {
  InterSignResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }
  InterSignProblem Problem(Entry, Alias, ICF);
  ForwardInterSummarySolver<InterSignAnalysisTypes,
                            kDefaultInterElimSignCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination

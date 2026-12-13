#include "Dataflow/APA/Domains/KnownBitsTransfer.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Operator.h"

#include <algorithm>

namespace elimination {
namespace {

void markMaskBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
  const std::size_t PageIdx = Idx / KnownBitsState::PAGE_SIZE;
  if (PageIdx >= Mask.size())
    Mask.resize(PageIdx + 1, 0);
  Mask[PageIdx] |= static_cast<std::uint16_t>(std::uint16_t{1}
                                              << (Idx % KnownBitsState::PAGE_SIZE));
}

bool isMutablePointerMaskKey(const llvm::Value *V) {
  if (V == nullptr || !V->getType()->isPointerTy())
    return false;
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    if (GV->isConstant())
      return false;
  }
  return true;
}

const llvm::Value *getMemKey(const llvm::Value *Ptr) {
  if (Ptr == nullptr)
    return nullptr;
  auto *Base = llvm::getUnderlyingObject(Ptr);
  return Base != nullptr ? Base : Ptr;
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
    return AI->getAllocatedType()->isIntegerTy() && !AI->isArrayAllocation();
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(Stripped)) {
    return GV->getValueType()->isIntegerTy();
  }
  return llvm::isa<llvm::Argument>(Stripped);
}

bool calleeMayReturn(const llvm::Function *Callee) {
  if (Callee == nullptr || Callee->isDeclaration() || Callee->empty())
    return false;
  for (const auto &BB : *Callee) {
    if (llvm::isa<llvm::ReturnInst>(BB.getTerminator()))
      return true;
  }
  return false;
}

KnownBitsValue knownBitsFromUnsignedRange(const llvm::APInt &Lo,
                                          const llvm::APInt &Hi) {
  const unsigned W = Lo.getBitWidth();
  if (Hi.ult(Lo))
    return KnownBitsValue::bottom();
  const llvm::APInt Diff = Lo ^ Hi;
  const unsigned DiffActive = Diff.getActiveBits();
  if (DiffActive >= W)
    return KnownBitsValue::unknown(W);
  const llvm::APInt HighMask = llvm::APInt::getHighBitsSet(W, W - DiffActive);
  return KnownBitsValue::fromMasks(HighMask & ~Lo, HighMask & Lo);
}

KnownBitsValue evalBinaryKnownBits(unsigned Opcode, unsigned DestWidth,
                                   const KnownBitsValue &LhsRaw,
                                   const KnownBitsValue &RhsRaw) {
  if (LhsRaw.isBottom() || RhsRaw.isBottom())
    return KnownBitsValue::bottom();

  const KnownBitsValue LhsVal = LhsRaw.normalizedToWidth(DestWidth);
  const KnownBitsValue RhsVal = RhsRaw.normalizedToWidth(DestWidth);
  if (DestWidth <= 64 && LhsVal.isPartial() && RhsVal.isPartial()) {
    const std::uint64_t LZ = LhsVal.zeroMask64();
    const std::uint64_t LO = LhsVal.oneMask64();
    const std::uint64_t RZ = RhsVal.zeroMask64();
    const std::uint64_t RO = RhsVal.oneMask64();
    switch (Opcode) {
    case llvm::Instruction::And:
      return KnownBitsValue::fromMasks64(DestWidth, LZ | RZ, LO & RO);
    case llvm::Instruction::Or:
      return KnownBitsValue::fromMasks64(DestWidth, LZ & RZ, LO | RO);
    case llvm::Instruction::Xor:
      return KnownBitsValue::fromMasks64(DestWidth, (LZ & RZ) | (LO & RO),
                                         (LZ & RO) | (LO & RZ));
    default:
      break;
    }
  }

  const llvm::KnownBits L = LhsVal.toLLVM(DestWidth);
  const llvm::KnownBits R = RhsVal.toLLVM(DestWidth);

  switch (Opcode) {
  case llvm::Instruction::And:
    return KnownBitsValue::fromLLVM(L & R);
  case llvm::Instruction::Or:
    return KnownBitsValue::fromLLVM(L | R);
  case llvm::Instruction::Xor:
    return KnownBitsValue::fromLLVM(L ^ R);
  case llvm::Instruction::Add:
    return KnownBitsValue::fromLLVM(
        llvm::KnownBits::computeForAddSub(true, false, L, R));
  case llvm::Instruction::Sub:
    return KnownBitsValue::fromLLVM(
        llvm::KnownBits::computeForAddSub(false, false, L, R));
  case llvm::Instruction::Mul:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::mul(L, R));
  case llvm::Instruction::Shl:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::shl(L, R));
  case llvm::Instruction::LShr:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::lshr(L, R));
  case llvm::Instruction::AShr:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::ashr(L, R));
  case llvm::Instruction::UDiv:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::udiv(L, R));
  case llvm::Instruction::URem:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::urem(L, R));
  case llvm::Instruction::SRem:
    return KnownBitsValue::fromLLVM(llvm::KnownBits::srem(L, R));
  case llvm::Instruction::SDiv:
    if (L.isConstant() && R.isConstant() && !R.getConstant().isZero() &&
        !(L.getConstant().isMinSignedValue() && R.getConstant().isAllOnes())) {
      return KnownBitsValue::constant(L.getConstant().sdiv(R.getConstant()));
    }
    if (L.isNonNegative() && R.isNonNegative()) {
      return KnownBitsValue::fromLLVM(llvm::KnownBits::udiv(L, R));
    }
    return KnownBitsValue::unknown(DestWidth);
  default:
    return KnownBitsValue::unknown(DestWidth);
  }
}

KnownBitsValue evalCastKnownBits(unsigned Opcode, unsigned DestWidth,
                                 unsigned SrcWidth,
                                 const KnownBitsValue &SrcRaw) {
  if (SrcRaw.isBottom())
    return KnownBitsValue::bottom();
  if (SrcWidth == 0 || SrcRaw.isTopAny() || SrcRaw.getBitWidth() != SrcWidth)
    return KnownBitsValue::unknown(DestWidth);

  if (SrcWidth <= 64 && DestWidth <= 64 && SrcRaw.isPartial()) {
    const std::uint64_t Z = SrcRaw.zeroMask64();
    const std::uint64_t O = SrcRaw.oneMask64();
    const std::uint64_t DestMask = detail::knownBitsWidthMask(DestWidth);
    const std::uint64_t SrcMask = detail::knownBitsWidthMask(SrcWidth);
    switch (Opcode) {
    case llvm::Instruction::ZExt:
      return KnownBitsValue::fromMasks64(DestWidth, Z | (DestMask & ~SrcMask),
                                         O & DestMask);
    case llvm::Instruction::Trunc:
      return KnownBitsValue::fromMasks64(DestWidth, Z & DestMask, O & DestMask);
    case llvm::Instruction::BitCast:
      return SrcWidth == DestWidth ? SrcRaw
                                   : KnownBitsValue::unknown(DestWidth);
    case llvm::Instruction::SExt: {
      std::uint64_t NewZ = Z;
      std::uint64_t NewO = O;
      if (DestWidth > SrcWidth) {
        const std::uint64_t ExtMask = DestMask & ~SrcMask;
        const std::uint64_t SignBit = std::uint64_t{1} << (SrcWidth - 1);
        if ((Z & SignBit) != 0)
          NewZ |= ExtMask;
        else if ((O & SignBit) != 0)
          NewO |= ExtMask;
      }
      return KnownBitsValue::fromMasks64(DestWidth, NewZ & DestMask,
                                         NewO & DestMask);
    }
    default:
      return KnownBitsValue::unknown(DestWidth);
    }
  }

  const llvm::KnownBits Src = SrcRaw.toLLVM(SrcWidth);
  switch (Opcode) {
  case llvm::Instruction::ZExt:
    return KnownBitsValue::fromLLVM(Src.zext(DestWidth));
  case llvm::Instruction::SExt:
    return KnownBitsValue::fromLLVM(Src.sext(DestWidth));
  case llvm::Instruction::Trunc:
    return KnownBitsValue::fromLLVM(Src.trunc(DestWidth));
  case llvm::Instruction::BitCast:
    return SrcWidth == DestWidth ? KnownBitsValue::fromLLVM(Src)
                                 : KnownBitsValue::unknown(DestWidth);
  default:
    return KnownBitsValue::unknown(DestWidth);
  }
}

llvm::Optional<bool> evalICmpPredicate(llvm::CmpInst::Predicate Pred,
                                       const llvm::KnownBits &L,
                                       const llvm::KnownBits &R) {
  switch (Pred) {
  case llvm::CmpInst::ICMP_EQ:
    return llvm::KnownBits::eq(L, R);
  case llvm::CmpInst::ICMP_NE:
    return llvm::KnownBits::ne(L, R);
  case llvm::CmpInst::ICMP_UGT:
    return llvm::KnownBits::ugt(L, R);
  case llvm::CmpInst::ICMP_UGE:
    return llvm::KnownBits::uge(L, R);
  case llvm::CmpInst::ICMP_ULT:
    return llvm::KnownBits::ult(L, R);
  case llvm::CmpInst::ICMP_ULE:
    return llvm::KnownBits::ule(L, R);
  case llvm::CmpInst::ICMP_SGT:
    return llvm::KnownBits::sgt(L, R);
  case llvm::CmpInst::ICMP_SGE:
    return llvm::KnownBits::sge(L, R);
  case llvm::CmpInst::ICMP_SLT:
    return llvm::KnownBits::slt(L, R);
  case llvm::CmpInst::ICMP_SLE:
    return llvm::KnownBits::sle(L, R);
  default:
    return llvm::None;
  }
}

KnownBitsValue evalICmpKnownBits(llvm::CmpInst::Predicate Pred,
                                 unsigned OpWidth,
                                 const KnownBitsValue &LhsRaw,
                                 const KnownBitsValue &RhsRaw) {
  if (LhsRaw.isBottom() || RhsRaw.isBottom())
    return KnownBitsValue::bottom();
  if (OpWidth == 0)
    return KnownBitsValue::unknown(1);
  if (OpWidth <= 64 &&
      (Pred == llvm::CmpInst::ICMP_EQ || Pred == llvm::CmpInst::ICMP_NE)) {
    const KnownBitsValue LVal = LhsRaw.normalizedToWidth(OpWidth);
    const KnownBitsValue RVal = RhsRaw.normalizedToWidth(OpWidth);
    const bool MustDisagree =
        (LVal.zeroMask64() & RVal.oneMask64()) != 0 ||
        (LVal.oneMask64() & RVal.zeroMask64()) != 0;
    if (MustDisagree) {
      return KnownBitsValue::constant(1, Pred == llvm::CmpInst::ICMP_NE ? 1u : 0u);
    }
    if (LVal.isConstant() && RVal.isConstant()) {
      const bool Equal = LVal.oneMask64() == RVal.oneMask64();
      return KnownBitsValue::constant(
          1, (Pred == llvm::CmpInst::ICMP_EQ ? Equal : !Equal) ? 1u : 0u);
    }
    return KnownBitsValue::unknown(1);
  }
  const llvm::KnownBits L = LhsRaw.normalizedToWidth(OpWidth).toLLVM(OpWidth);
  const llvm::KnownBits R = RhsRaw.normalizedToWidth(OpWidth).toLLVM(OpWidth);
  if (const llvm::Optional<bool> Res = evalICmpPredicate(Pred, L, R)) {
    return KnownBitsValue::constant(1, *Res ? 1u : 0u);
  }
  return KnownBitsValue::unknown(1);
}

bool isHandledPureIntIntrinsic(llvm::Intrinsic::ID ID) {
  switch (ID) {
  case llvm::Intrinsic::abs:
  case llvm::Intrinsic::bswap:
  case llvm::Intrinsic::bitreverse:
  case llvm::Intrinsic::umin:
  case llvm::Intrinsic::umax:
  case llvm::Intrinsic::smin:
  case llvm::Intrinsic::smax:
  case llvm::Intrinsic::cttz:
  case llvm::Intrinsic::ctlz:
  case llvm::Intrinsic::ctpop:
    return true;
  default:
    return false;
  }
}

KnownBitsValue evalIntrinsicKnownBits(llvm::Intrinsic::ID ID, unsigned DestWidth,
                                      const KnownBitsValue &Arg0,
                                      const KnownBitsValue &Arg1) {
  if (Arg0.isBottom())
    return KnownBitsValue::bottom();
  const llvm::KnownBits K0 = Arg0.normalizedToWidth(DestWidth).toLLVM(DestWidth);
  switch (ID) {
  case llvm::Intrinsic::abs:
    return KnownBitsValue::fromLLVM(K0.abs(false));
  case llvm::Intrinsic::bswap: {
    llvm::KnownBits Copy = K0;
    return KnownBitsValue::fromLLVM(Copy.byteSwap());
  }
  case llvm::Intrinsic::bitreverse: {
    llvm::KnownBits Copy = K0;
    return KnownBitsValue::fromLLVM(Copy.reverseBits());
  }
  case llvm::Intrinsic::umin:
  case llvm::Intrinsic::umax:
  case llvm::Intrinsic::smin:
  case llvm::Intrinsic::smax: {
    if (Arg1.isBottom())
      return KnownBitsValue::bottom();
    const llvm::KnownBits K1 = Arg1.normalizedToWidth(DestWidth).toLLVM(DestWidth);
    switch (ID) {
    case llvm::Intrinsic::umin:
      return KnownBitsValue::fromLLVM(llvm::KnownBits::umin(K0, K1));
    case llvm::Intrinsic::umax:
      return KnownBitsValue::fromLLVM(llvm::KnownBits::umax(K0, K1));
    case llvm::Intrinsic::smin:
      return KnownBitsValue::fromLLVM(llvm::KnownBits::smin(K0, K1));
    case llvm::Intrinsic::smax:
      return KnownBitsValue::fromLLVM(llvm::KnownBits::smax(K0, K1));
    default:
      break;
    }
    break;
  }
  case llvm::Intrinsic::cttz: {
    const unsigned SrcWidth =
        Arg0.isPartial() ? Arg0.getBitWidth() : DestWidth;
    const llvm::KnownBits Src = Arg0.normalizedToWidth(SrcWidth).toLLVM(SrcWidth);
    const unsigned Min = Src.countMinTrailingZeros();
    const unsigned Max = Src.countMaxTrailingZeros();
    return knownBitsFromUnsignedRange(llvm::APInt(DestWidth, Min),
                                      llvm::APInt(DestWidth, Max));
  }
  case llvm::Intrinsic::ctlz: {
    const unsigned SrcWidth =
        Arg0.isPartial() ? Arg0.getBitWidth() : DestWidth;
    const llvm::KnownBits Src = Arg0.normalizedToWidth(SrcWidth).toLLVM(SrcWidth);
    const unsigned Min = Src.countMinLeadingZeros();
    const unsigned Max = Src.countMaxLeadingZeros();
    return knownBitsFromUnsignedRange(llvm::APInt(DestWidth, Min),
                                      llvm::APInt(DestWidth, Max));
  }
  case llvm::Intrinsic::ctpop: {
    const unsigned SrcWidth =
        Arg0.isPartial() ? Arg0.getBitWidth() : DestWidth;
    const llvm::KnownBits Src = Arg0.normalizedToWidth(SrcWidth).toLLVM(SrcWidth);
    const unsigned Min = Src.countMinPopulation();
    const unsigned Max = Src.countMaxPopulation();
    return knownBitsFromUnsignedRange(llvm::APInt(DestWidth, Min),
                                      llvm::APInt(DestWidth, Max));
  }
  default:
    break;
  }
  return KnownBitsValue::unknown(DestWidth);
}

} // namespace

KnownBitsValue
KnownBitsCompiledProgram::knownBitsOfConstant(const llvm::Constant *C,
                                                const llvm::DataLayout *DL) {
  if (C == nullptr || !C->getType()->isIntegerTy())
    return KnownBitsValue::bottom();
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(C))
    return KnownBitsValue::constant(CI->getValue());
  const unsigned Width = C->getType()->getIntegerBitWidth();
  if (llvm::isa<llvm::ConstantPointerNull>(C))
    return KnownBitsValue::constant(Width, 0);
  if (DL != nullptr) {
    if (auto *Folded = llvm::ConstantFoldConstant(
            const_cast<llvm::Constant *>(C), *DL)) {
      if (const auto *FCI = llvm::dyn_cast<llvm::ConstantInt>(Folded))
        return KnownBitsValue::constant(FCI->getValue());
    }
  }
  return KnownBitsValue::unknown(Width);
}

void KnownBitsCompiledProgram::reset() {
  Transfers.clear();
  DirectCalls.clear();
  CallSiteIndices.clear();
  ReturnInfos.clear();
  FunctionIntArgs.clear();
  PointerMaskPages.clear();
  GlobalMaskPages.clear();
  SyncedUniverseCount = 0;
  ClobberCache.clear();
}

void KnownBitsCompiledProgram::syncUniverseMasks() const {
  if (!U)
    return;
  const std::size_t CurSize = U->size();
  if (SyncedUniverseCount == CurSize)
    return;
  for (std::size_t Idx = SyncedUniverseCount; Idx < CurSize; ++Idx) {
    const llvm::Value *V = U->Keys[Idx];
    if (V == nullptr)
      continue;
    if (isMutablePointerMaskKey(V))
      markMaskBit(PointerMaskPages, Idx);
    if (llvm::isa<llvm::GlobalValue>(V))
      markMaskBit(GlobalMaskPages, Idx);
  }
  SyncedUniverseCount = CurSize;
}

void KnownBitsCompiledProgram::compileFunction(
    llvm::Function *F, const KnownBitsDomain::universe_ptr &DomainU,
    llvm::AAResults *AliasAA) {
  compileFunction(
      F, DomainU,
      AliasOracle::resolve(AliasAA, F != nullptr ? F->getParent() : nullptr));
}

void KnownBitsCompiledProgram::compileFunction(
    llvm::Function *F, const KnownBitsDomain::universe_ptr &DomainU,
    const AliasOracle &AliasIn) {
  reset();
  U = DomainU ? DomainU : KnownBitsDomain::value_type::makeUniverse();
  Alias = AliasIn;
  DL = (F != nullptr && F->getParent() != nullptr)
           ? &F->getParent()->getDataLayout()
           : nullptr;
  if (F == nullptr || F->isDeclaration())
    return;
  compileFunctionBody(*F, false);
  SyncedUniverseCount = U->size();
}

void KnownBitsCompiledProgram::compileModule(
    llvm::Module *M, const KnownBitsDomain::universe_ptr &DomainU,
    llvm::AAResults *AliasAA) {
  compileModule(M, DomainU, AliasOracle::resolve(AliasAA, M));
}

void KnownBitsCompiledProgram::compileModule(
    llvm::Module *M, const KnownBitsDomain::universe_ptr &DomainU,
    const AliasOracle &AliasIn) {
  reset();
  U = DomainU ? DomainU : KnownBitsDomain::value_type::makeUniverse();
  Alias = AliasIn;
  DL = M != nullptr ? &M->getDataLayout() : nullptr;
  if (M == nullptr)
    return;

  auto InternKey = [&](const llvm::Value *V) -> std::size_t {
    const std::size_t Idx = U->intern(V);
    if (V != nullptr) {
      if (isMutablePointerMaskKey(V))
        markMaskBit(PointerMaskPages, Idx);
      if (llvm::isa<llvm::GlobalValue>(V))
        markMaskBit(GlobalMaskPages, Idx);
    }
    return Idx;
  };

  for (auto &GV : M->global_values())
    InternKey(&GV);
  U->padToPageBoundary();
  for (auto &F : *M) {
    for (auto &Arg : F.args())
      InternKey(&Arg);
  }
  for (auto &F : *M) {
    if (!F.isDeclaration())
      compileFunctionBody(F, true);
  }
  SyncedUniverseCount = U->size();
}

void KnownBitsCompiledProgram::compileFunctionBody(llvm::Function &F,
                                                   bool CollectInterMetadata) {
  auto InternKey = [&](const llvm::Value *V) -> std::size_t {
    const std::size_t Idx = U->intern(V);
    if (V != nullptr) {
      if (isMutablePointerMaskKey(V))
        markMaskBit(PointerMaskPages, Idx);
      if (llvm::isa<llvm::GlobalValue>(V))
        markMaskBit(GlobalMaskPages, Idx);
    }
    return Idx;
  };

  auto CompileOp = [&](const llvm::Value *V) -> OperandRef {
    OperandRef Ref;
    Ref.Raw = V;
    if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(V)) {
      if (GV->isConstant() && GV->hasInitializer() &&
          GV->getInitializer()->getType()->isIntegerTy()) {
        Ref.IsStatic = true;
        Ref.StaticVal = knownBitsOfConstant(GV->getInitializer(), DL);
        return Ref;
      }
    }
    if (const auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V)) {
      if (C->getType()->isIntegerTy()) {
        Ref.IsStatic = true;
        Ref.StaticVal = knownBitsOfConstant(C, DL);
        return Ref;
      }
    }
    if (V != nullptr)
      Ref.Idx = InternKey(V);
    return Ref;
  };

  auto &ArgList = FunctionIntArgs[&F];
  for (auto &Arg : F.args()) {
    if (Arg.getType()->isIntegerTy()) {
      ArgList.emplace_back(InternKey(&Arg), Arg.getType()->getIntegerBitWidth());
    }
  }

  for (auto &BB : F) {
    for (auto &I : BB) {
      if (CollectInterMetadata) {
        if (const auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(&I)) {
          if (auto *RetVal = Ret->getReturnValue();
              RetVal != nullptr && RetVal->getType()->isIntegerTy()) {
            ReturnInfos.try_emplace(Ret, CompileOp(RetVal));
          }
          continue;
        }
      }

      if (const auto *Branch = llvm::dyn_cast<llvm::BranchInst>(&I)) {
        if (Branch->isConditional() &&
            Branch->getSuccessor(0) != Branch->getSuccessor(1)) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Branch;
          Act.TrueBB = Branch->getSuccessor(0);
          Act.FalseBB = Branch->getSuccessor(1);
          Act.Op0 = CompileOp(Branch->getCondition());
          Transfers.try_emplace(&I, std::move(Act));
        }
        continue;
      }

      if (const auto *Switch = llvm::dyn_cast<llvm::SwitchInst>(&I)) {
        if (Switch->getCondition()->getType()->isIntegerTy()) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Switch;
          Act.Op0 = CompileOp(Switch->getCondition());
          Transfers.try_emplace(&I, std::move(Act));
        }
        continue;
      }

      if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (CollectInterMetadata && !Call->getType()->isVoidTy())
          CallSiteIndices.try_emplace(Call, InternKey(Call));
        if (CollectInterMetadata) {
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
                  Arg.FormalIsInt = Formal->getType()->isIntegerTy();
                  if (Arg.FormalIsInt)
                    Arg.FormalWidth = Formal->getType()->getIntegerBitWidth();
                  Arg.FormalIsPtr = Formal->getType()->isPointerTy();
                  if (Arg.FormalIsPtr) {
                    Arg.ActualMemKeyRaw = getMemKey(Actual);
                    Arg.ActualMemKeyIdx = InternKey(Arg.ActualMemKeyRaw);
                    Arg.ActualIsExactScalarPtr = isExactScalarMemorySlot(Actual);
                  }
                  Info.Args.push_back(Arg);
                });
            DirectCalls.try_emplace(Call, std::move(Info));
          }
        }

        if (const auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(Call)) {
          if (II->getIntrinsicID() == llvm::Intrinsic::assume) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Intrinsic;
            Act.PredOrIntrinID = llvm::Intrinsic::assume;
            Act.Op0 = CompileOp(II->getArgOperand(0));
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }
          if (isHandledPureIntIntrinsic(II->getIntrinsicID()) &&
              II->getType()->isIntegerTy()) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Intrinsic;
            Act.PredOrIntrinID = II->getIntrinsicID();
            Act.DestWidth = II->getType()->getIntegerBitWidth();
            Act.DefIdx = InternKey(II);
            Act.Op0 = CompileOp(II->getArgOperand(0));
            if (II->arg_size() >= 2)
              Act.Op1 = CompileOp(II->getArgOperand(1));
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }
          if (llvm::isa<llvm::MemIntrinsic>(II)) {
            CompiledTransfer Act;
            Act.Kind = TransferKind::Intrinsic;
            Act.PredOrIntrinID = II->getIntrinsicID();
            Act.IsMemIntrinsic = true;
            Act.MayWriteMemory = true;
            Act.MemKeyRaw = getMemKey(II->getArgOperand(0));
            Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
            Transfers.try_emplace(&I, std::move(Act));
            continue;
          }
        }

        const bool MayWrite = Call->mayWriteToMemory();
        const bool ReturnsInt = Call->getType()->isIntegerTy();
        if (MayWrite || ReturnsInt) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Call;
          Act.MayWriteMemory = MayWrite;
          Act.ReturnsInt = ReturnsInt;
          if (ReturnsInt) {
            Act.DestWidth = Call->getType()->getIntegerBitWidth();
            Act.DefIdx = InternKey(Call);
          }
          Transfers.try_emplace(&I, std::move(Act));
        }
        continue;
      }

      if (const auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        if (Alloca->getAllocatedType()->isIntegerTy() &&
            !Alloca->isArrayAllocation()) {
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
          Act.ExactScalarSlot = isExactScalarMemorySlot(Ptr);
          Act.DestWidth =
              Store->getValueOperand()->getType()->getIntegerBitWidth();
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
          Act.DestWidth = Load->getType()->getIntegerBitWidth();
          Act.MemKeyRaw = getMemKey(Load->getPointerOperand());
          Act.MemKeyIdx = InternKey(Act.MemKeyRaw);
          Act.ExactScalarSlot = isExactScalarMemorySlot(Load->getPointerOperand());
          if (const auto *GV =
                  llvm::dyn_cast_or_null<llvm::GlobalVariable>(Act.MemKeyRaw)) {
            if (GV->isConstant() && GV->hasInitializer() &&
                GV->getInitializer()->getType()->isIntegerTy()) {
              Act.HasStaticConstant = true;
              Act.StaticVal = knownBitsOfConstant(GV->getInitializer(), DL);
            }
          }
          Transfers.try_emplace(&I, std::move(Act));
        }
        continue;
      }

      if (const auto *Op = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        if (Op->getType()->isIntegerTy()) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::BinaryOp;
          Act.SubOpcode = Op->getOpcode();
          Act.DestWidth = Op->getType()->getIntegerBitWidth();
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
          Act.DestWidth = Cast->getType()->getIntegerBitWidth();
          Act.PredOrIntrinID = Cast->getOperand(0)->getType()->isIntegerTy()
                                   ? Cast->getOperand(0)->getType()->getIntegerBitWidth()
                                   : 0u;
          Act.DefIdx = InternKey(Cast);
          Act.Op0 = CompileOp(Cast->getOperand(0));
          Transfers.try_emplace(&I, std::move(Act));
        }
        continue;
      }

      if (const auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        CompiledTransfer Act;
        Act.Kind = TransferKind::ICmp;
        Act.PredOrIntrinID = static_cast<unsigned>(ICmp->getPredicate());
        Act.DestWidth = ICmp->getOperand(0)->getType()->isIntegerTy()
                            ? ICmp->getOperand(0)->getType()->getIntegerBitWidth()
                            : 0u;
        Act.DefIdx = InternKey(ICmp);
        Act.Op0 = CompileOp(ICmp->getOperand(0));
        Act.Op1 = CompileOp(ICmp->getOperand(1));
        Transfers.try_emplace(&I, std::move(Act));
        continue;
      }

      if (const auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        if (Select->getType()->isIntegerTy()) {
          CompiledTransfer Act;
          Act.Kind = TransferKind::Select;
          Act.DestWidth = Select->getType()->getIntegerBitWidth();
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
          Act.DestWidth = Phi->getType()->getIntegerBitWidth();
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

      if (I.getType()->isIntegerTy()) {
        CompiledTransfer Act;
        Act.Kind = TransferKind::UnknownInt;
        Act.DefIdx = InternKey(&I);
        Act.StaticVal =
            KnownBitsValue::unknown(I.getType()->getIntegerBitWidth());
        Transfers.try_emplace(&I, std::move(Act));
      }
    }
  }
}

KnownBitsState KnownBitsCompiledProgram::makeEntryState(llvm::Function *F) const {
  KnownBitsState Out(U, true);
  if (F == nullptr)
    return Out;
  auto It = FunctionIntArgs.find(F);
  if (It != FunctionIntArgs.end()) {
    for (const auto &Arg : It->second)
      Out.setByIndex(Arg.first, KnownBitsValue::unknown(Arg.second));
    return Out;
  }
  for (auto &Arg : F->args()) {
    if (Arg.getType()->isIntegerTy()) {
      Out.set(&Arg, KnownBitsValue::unknown(Arg.getType()->getIntegerBitWidth()));
    }
  }
  return Out;
}

KnownBitsValue KnownBitsCompiledProgram::resolveValue(const KnownBitsState &In,
                                                      const llvm::Value *V) const {
  if (V == nullptr || !In.isReachable())
    return KnownBitsValue::bottom();
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    if (GV->isConstant() && GV->hasInitializer() &&
        GV->getInitializer()->getType()->isIntegerTy()) {
      return knownBitsOfConstant(GV->getInitializer(), DL);
    }
  }
  if (const auto *C = llvm::dyn_cast<llvm::Constant>(V))
    return knownBitsOfConstant(C, DL);
  if (const auto *Found = In.lookup(V)) {
    if (V->getType()->isIntegerTy())
      return Found->normalizedToWidth(V->getType()->getIntegerBitWidth());
    return *Found;
  }
  return KnownBitsValue::bottom();
}

KnownBitsValue KnownBitsCompiledProgram::resolveOp(const KnownBitsState &In,
                                                   const OperandRef &Op,
                                                   bool SameUniverse) const {
  if (Op.IsStatic)
    return Op.StaticVal;
  if (SameUniverse && Op.Idx != kInvalidIdx) {
    const auto *Found = In.lookupByIndex(Op.Idx);
    if (Found == nullptr)
      return KnownBitsValue::bottom();
    if (Op.Raw != nullptr && Op.Raw->getType()->isIntegerTy())
      return Found->normalizedToWidth(Op.Raw->getType()->getIntegerBitWidth());
    return *Found;
  }
  return resolveValue(In, Op.Raw);
}

KnownBitsState KnownBitsCompiledProgram::withDef(const KnownBitsState &In,
                                                 std::size_t KeyIdx,
                                                 const llvm::Value *KeyRaw,
                                                 const KnownBitsValue &Val,
                                                 bool SameUniverse) const {
  if (!In.isReachable())
    return In;
  if (Val.isBottom())
    return In;
  if (SameUniverse && KeyIdx != kInvalidIdx) {
    if (const auto *Existing = In.lookupByIndex(KeyIdx)) {
      if (*Existing == Val)
        return In;
    }
    KnownBitsState Out = In;
    Out.setByIndex(KeyIdx, Val);
    return Out;
  }
  if (const auto *Existing = In.lookup(KeyRaw)) {
    if (*Existing == Val)
      return In;
  }
  KnownBitsState Out = In;
  Out.set(KeyRaw, Val);
  return Out;
}

void KnownBitsCompiledProgram::clobberMemoryByCall(
    const llvm::CallBase *Call, KnownBitsState &Out) const {
  if (Call == nullptr || !Out.isReachable() || Out.empty())
    return;
  if (!Alias.isEnabled() && U && Out.universe() == U)
    syncUniverseMasks();
  ClobberCache.clobberCall(
      Alias, Call, Out, U, PointerMaskPages, isMutablePointerMaskKey,
      KnownBitsValue::topAny(),
      [](const KnownBitsValue &V) { return V.isTopAny(); });
}

KnownBitsState KnownBitsCompiledProgram::filterGlobals(
    const KnownBitsState &In) const {
  if (!In.isReachable())
    return KnownBitsState(U, false);
  if (In.empty())
    return KnownBitsState(U, true);
  if (In.universe() == U) {
    syncUniverseMasks();
    return KnownBitsState::filterByMask(In, GlobalMaskPages);
  }
  KnownBitsState Out(U, true);
  for (const auto &Entry : In) {
    if (Entry.first != nullptr && llvm::isa<llvm::GlobalValue>(Entry.first))
      Out.set(Entry.first, Entry.second);
  }
  return Out;
}

bool KnownBitsCompiledProgram::refineValue(
    const KnownBitsState &Base, llvm::Optional<KnownBitsState> &Mut,
    const llvm::Value *V, const KnownBitsValue &Constraint, unsigned Depth,
    bool SameUniverse) const {
  const KnownBitsState &Cur = Mut ? *Mut : Base;
  if (V == nullptr || !V->getType()->isIntegerTy() || !Cur.isReachable())
    return Cur.isReachable();
  const unsigned Width = V->getType()->getIntegerBitWidth();
  const KnownBitsValue NormConstraint = Constraint.normalizedToWidth(Width);
  if (NormConstraint.isBottom())
    return false;

  if (const auto *C = llvm::dyn_cast<llvm::Constant>(V)) {
    const KnownBitsValue ConstKB = knownBitsOfConstant(C, DL);
    return !KnownBitsValue::meet(ConstKB, NormConstraint).isBottom();
  }

  // Only refine SSA values already tracked along this path so we do not conjure
  // out-of-scope values, and update them monotonically via meet.
  std::size_t Idx = kInvalidIdx;
  const KnownBitsValue *Existing = nullptr;
  if (SameUniverse && U) {
    Idx = U->find(V);
    if (Idx != KnownBitsMap::Universe::npos)
      Existing = Cur.lookupByIndex(Idx);
  } else {
    Existing = Cur.lookup(V);
  }

  if (Existing != nullptr) {
    const KnownBitsValue Refined = KnownBitsValue::meet(
        Existing->normalizedToWidth(Width), NormConstraint);
    if (Refined.isBottom())
      return false;
    if (Refined != *Existing) {
      if (!Mut)
        Mut.emplace(Base);
      if (SameUniverse && Idx != KnownBitsMap::Universe::npos)
        Mut->setByIndex(Idx, Refined);
      else
        Mut->set(V, Refined);
    }
  }

  if (Depth >= 4 || NormConstraint.isUnknown())
    return true;

  if (const auto *BinOp = llvm::dyn_cast<llvm::BinaryOperator>(V)) {
    if (auto *MaskCI = llvm::dyn_cast<llvm::ConstantInt>(BinOp->getOperand(1))) {
      const llvm::APInt &Mask = MaskCI->getValue();
      const llvm::KnownBits C = NormConstraint.toLLVM(Width);
      if (BinOp->getOpcode() == llvm::Instruction::And) {
        if ((C.One & ~Mask) != 0)
          return false;
        const KnownBitsValue OpConstraint =
            KnownBitsValue::fromMasks(C.Zero & Mask, C.One & Mask);
        return refineValue(Base, Mut, BinOp->getOperand(0), OpConstraint,
                           Depth + 1, SameUniverse);
      }
      if (BinOp->getOpcode() == llvm::Instruction::Or) {
        if ((C.Zero & Mask) != 0)
          return false;
        const KnownBitsValue OpConstraint =
            KnownBitsValue::fromMasks(C.Zero & ~Mask, C.One & ~Mask);
        return refineValue(Base, Mut, BinOp->getOperand(0), OpConstraint,
                           Depth + 1, SameUniverse);
      }
      if (BinOp->getOpcode() == llvm::Instruction::Xor) {
        const llvm::APInt NewZero = (C.Zero & ~Mask) | (C.One & Mask);
        const llvm::APInt NewOne = (C.Zero & Mask) | (C.One & ~Mask);
        return refineValue(Base, Mut, BinOp->getOperand(0),
                           KnownBitsValue::fromMasks(NewZero, NewOne),
                           Depth + 1, SameUniverse);
      }
    }
    return true;
  }

  if (const auto *Cast = llvm::dyn_cast<llvm::CastInst>(V)) {
    auto *Src = Cast->getOperand(0);
    if (!Src->getType()->isIntegerTy())
      return true;
    const unsigned SrcWidth = Src->getType()->getIntegerBitWidth();
    const llvm::KnownBits C = NormConstraint.toLLVM(Width);
    if (Cast->getOpcode() == llvm::Instruction::ZExt && Width > SrcWidth) {
      const llvm::APInt HighOne = C.One.extractBits(Width - SrcWidth, SrcWidth);
      if (!HighOne.isZero())
        return false;
      return refineValue(Base, Mut, Src,
                         KnownBitsValue::fromLLVM(C.trunc(SrcWidth)), Depth + 1,
                         SameUniverse);
    }
    if (Cast->getOpcode() == llvm::Instruction::Trunc && SrcWidth > Width) {
      return refineValue(
          Base, Mut, Src,
          KnownBitsValue::fromMasks(C.Zero.zext(SrcWidth), C.One.zext(SrcWidth)),
          Depth + 1, SameUniverse);
    }
    if (Cast->getOpcode() == llvm::Instruction::SExt && Width > SrcWidth) {
      const unsigned HighBits = Width - SrcWidth + 1;
      const llvm::APInt SignGroupZero = C.Zero.extractBits(HighBits, SrcWidth - 1);
      const llvm::APInt SignGroupOne = C.One.extractBits(HighBits, SrcWidth - 1);
      if (!SignGroupZero.isZero() && !SignGroupOne.isZero())
        return false;
      llvm::KnownBits Sub = C.trunc(SrcWidth);
      if (!SignGroupZero.isZero())
        Sub.Zero.setSignBit();
      if (!SignGroupOne.isZero())
        Sub.One.setSignBit();
      if (Sub.hasConflict())
        return false;
      return refineValue(Base, Mut, Src, KnownBitsValue::fromLLVM(Sub),
                         Depth + 1, SameUniverse);
    }
  }

  return true;
}

bool KnownBitsCompiledProgram::refineICmpConstraint(
    const KnownBitsState &Base, llvm::Optional<KnownBitsState> &Mut,
    llvm::ICmpInst *ICmp, bool AssumeTrue, bool SameUniverse) const {
  if (ICmp == nullptr || !ICmp->getOperand(0)->getType()->isIntegerTy())
    return true;
  const KnownBitsState &Cur = Mut ? *Mut : Base;
  const unsigned OpWidth = ICmp->getOperand(0)->getType()->getIntegerBitWidth();
  const auto Pred = AssumeTrue
                        ? ICmp->getPredicate()
                        : llvm::ICmpInst::getInversePredicate(
                              ICmp->getPredicate());
  llvm::Value *Lhs = ICmp->getOperand(0);
  llvm::Value *Rhs = ICmp->getOperand(1);
  const KnownBitsValue LRaw = resolveValue(Cur, Lhs);
  const KnownBitsValue RRaw = resolveValue(Cur, Rhs);
  if (LRaw.isBottom() || RRaw.isBottom())
    return true;

  const llvm::KnownBits LK = LRaw.normalizedToWidth(OpWidth).toLLVM(OpWidth);
  const llvm::KnownBits RK = RRaw.normalizedToWidth(OpWidth).toLLVM(OpWidth);
  if (const llvm::Optional<bool> StaticCmp = evalICmpPredicate(Pred, LK, RK)) {
    if (!*StaticCmp)
      return false;
  }

  switch (Pred) {
  case llvm::CmpInst::ICMP_EQ: {
    const KnownBitsValue Merged = KnownBitsValue::meet(
        KnownBitsValue::fromLLVM(LK), KnownBitsValue::fromLLVM(RK));
    if (Merged.isBottom())
      return false;
    return refineValue(Base, Mut, Lhs, Merged, 0, SameUniverse) &&
           refineValue(Base, Mut, Rhs, Merged, 0, SameUniverse);
  }
  case llvm::CmpInst::ICMP_NE: {
    auto CheckSingleBitMask = [&](llvm::Value *TestVal,
                                  const llvm::KnownBits &ZeroSide) -> bool {
      if (!ZeroSide.isZero())
        return true;
      auto *Bin = llvm::dyn_cast<llvm::BinaryOperator>(TestVal);
      if (Bin == nullptr || Bin->getOpcode() != llvm::Instruction::And)
        return true;
      if (auto *MaskCI = llvm::dyn_cast<llvm::ConstantInt>(Bin->getOperand(1))) {
        const llvm::APInt &Mask = MaskCI->getValue();
        if (Mask.isPowerOf2()) {
          return refineValue(Base, Mut, Bin->getOperand(0),
                             KnownBitsValue::fromMasks(
                                 llvm::APInt(OpWidth, 0), Mask),
                             0, SameUniverse);
        }
      }
      return true;
    };
    return CheckSingleBitMask(Lhs, RK) && CheckSingleBitMask(Rhs, LK);
  }
  case llvm::CmpInst::ICMP_ULT:
  case llvm::CmpInst::ICMP_ULE: {
    const llvm::APInt MaxR = RK.getMaxValue();
    if (Pred == llvm::CmpInst::ICMP_ULT && MaxR.isZero())
      return false;
    const llvm::APInt Bound =
        Pred == llvm::CmpInst::ICMP_ULT ? (MaxR - 1) : MaxR;
    const unsigned LZ = Bound.countLeadingZeros();
    if (LZ > 0) {
      const KnownBitsValue UpperMask = KnownBitsValue::fromMasks(
          llvm::APInt::getHighBitsSet(OpWidth, LZ), llvm::APInt(OpWidth, 0));
      if (!refineValue(Base, Mut, Lhs, UpperMask, 0, SameUniverse))
        return false;
    }
    return true;
  }
  case llvm::CmpInst::ICMP_UGT:
  case llvm::CmpInst::ICMP_UGE: {
    const llvm::APInt MaxL = LK.getMaxValue();
    if (Pred == llvm::CmpInst::ICMP_UGT && MaxL.isZero())
      return false;
    const llvm::APInt Bound =
        Pred == llvm::CmpInst::ICMP_UGT ? (MaxL - 1) : MaxL;
    const unsigned LZ = Bound.countLeadingZeros();
    if (LZ > 0) {
      const KnownBitsValue UpperMask = KnownBitsValue::fromMasks(
          llvm::APInt::getHighBitsSet(OpWidth, LZ), llvm::APInt(OpWidth, 0));
      if (!refineValue(Base, Mut, Rhs, UpperMask, 0, SameUniverse))
        return false;
    }
    return true;
  }
  case llvm::CmpInst::ICMP_SGE:
  case llvm::CmpInst::ICMP_SGT: {
    if (RK.isNonNegative()) {
      const KnownBitsValue NonNeg = KnownBitsValue::fromMasks(
          llvm::APInt::getSignMask(OpWidth), llvm::APInt(OpWidth, 0));
      if (!refineValue(Base, Mut, Lhs, NonNeg, 0, SameUniverse))
        return false;
    }
    if (LK.isNegative()) {
      const KnownBitsValue Neg = KnownBitsValue::fromMasks(
          llvm::APInt(OpWidth, 0), llvm::APInt::getSignMask(OpWidth));
      if (!refineValue(Base, Mut, Rhs, Neg, 0, SameUniverse))
        return false;
    }
    return true;
  }
  case llvm::CmpInst::ICMP_SLT:
  case llvm::CmpInst::ICMP_SLE: {
    if (RK.isNegative() || (Pred == llvm::CmpInst::ICMP_SLT && RK.isZero())) {
      const KnownBitsValue Neg = KnownBitsValue::fromMasks(
          llvm::APInt(OpWidth, 0), llvm::APInt::getSignMask(OpWidth));
      if (!refineValue(Base, Mut, Lhs, Neg, 0, SameUniverse))
        return false;
    }
    if (LK.isNonNegative()) {
      const KnownBitsValue NonNeg = KnownBitsValue::fromMasks(
          llvm::APInt::getSignMask(OpWidth), llvm::APInt(OpWidth, 0));
      if (!refineValue(Base, Mut, Rhs, NonNeg, 0, SameUniverse))
        return false;
    }
    return true;
  }
  default:
    return true;
  }
}

bool KnownBitsCompiledProgram::refineCondition(
    const KnownBitsState &Base, llvm::Optional<KnownBitsState> &Mut,
    const llvm::Value *Cond, bool AssumeTrue, bool SameUniverse,
    bool RecordCondValue) const {
  if (Cond == nullptr || !Cond->getType()->isIntegerTy(1))
    return true;
  if (RecordCondValue) {
    const KnownBitsValue Expected =
        KnownBitsValue::constant(1, AssumeTrue ? 1u : 0u);
    if (!refineValue(Base, Mut, Cond, Expected, 0, SameUniverse))
      return false;
  }
  if (auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(const_cast<llvm::Value *>(Cond)))
    return refineICmpConstraint(Base, Mut, ICmp, AssumeTrue, SameUniverse);
  return true;
}

KnownBitsState KnownBitsCompiledProgram::applyNormalInst(
    llvm::Instruction *Inst, const KnownBitsState &In,
    bool InterproceduralCalls) const {
  if (Inst == nullptr || !In.isReachable())
    return In;
  auto It = Transfers.find(Inst);
  if (It == Transfers.end())
    return In;

  const auto &Act = It->second;
  const bool SameUniverse = (U && In.universe() == U);

  switch (Act.Kind) {
  case TransferKind::Branch:
  case TransferKind::Switch:
    return In;

  case TransferKind::AllocaInt: {
    const bool Present = SameUniverse && Act.DefIdx != kInvalidIdx
                             ? In.lookupByIndex(Act.DefIdx) != nullptr
                             : In.lookup(Inst) != nullptr;
    if (!Present)
      return In;
    KnownBitsState Out = In;
    if (SameUniverse && Act.DefIdx != kInvalidIdx)
      Out.eraseByIndex(Act.DefIdx);
    else
      Out.erase(Inst);
    return Out;
  }

  case TransferKind::Store: {
    const KnownBitsValue Stored =
        Act.ExactScalarSlot
            ? resolveOp(In, Act.Op0, SameUniverse).normalizedToWidth(Act.DestWidth)
            : KnownBitsValue::topAny();
    if (Stored.isBottom())
      return In;
    if (!Alias.isEnabled())
      return withDef(In, Act.MemKeyIdx, Act.MemKeyRaw, Stored, SameUniverse);

    const auto *Store = llvm::cast<llvm::StoreInst>(Inst);
    if (U && !Alias.usesLLVMAA() && SameUniverse) {
      const auto &Mask = ClobberCache.getStoreClobberMask(
          Alias, Store, Act.MemKeyIdx, U->Keys, isMutablePointerMaskKey);
      if (Mask.empty()) {
        return AliasOracle::isImmutableMemory(Act.MemKeyRaw)
                   ? In
                   : withDef(In, Act.MemKeyIdx, Act.MemKeyRaw, Stored,
                             SameUniverse);
      }
      KnownBitsState Out =
          AliasOracle::isImmutableMemory(Act.MemKeyRaw)
              ? In
              : withDef(In, Act.MemKeyIdx, Act.MemKeyRaw, Stored, SameUniverse);
      Out.setMatchingPresent(Mask, KnownBitsValue::topAny());
      return Out;
    }

    KnownBitsState Out =
        AliasOracle::isImmutableMemory(Act.MemKeyRaw)
            ? In
            : withDef(In, Act.MemKeyIdx, Act.MemKeyRaw, Stored, SameUniverse);
    ClobberCache.clobberStoreAliases(
        Alias, Store, Act.MemKeyIdx, Act.MemKeyRaw, Out, U, SameUniverse,
        isMutablePointerMaskKey, KnownBitsValue::topAny(),
        [](const KnownBitsValue &V) { return V.isTopAny(); });
    return Out;
  }

  case TransferKind::Load: {
    if (Act.HasStaticConstant)
      return withDef(In, Act.DefIdx, Inst, Act.StaticVal, SameUniverse);
    if (!Act.ExactScalarSlot) {
      return withDef(In, Act.DefIdx, Inst,
                     KnownBitsValue::unknown(Act.DestWidth), SameUniverse);
    }
    const KnownBitsValue *Existing =
        (SameUniverse && Act.MemKeyIdx != kInvalidIdx)
            ? In.lookupByIndex(Act.MemKeyIdx)
            : In.lookup(Act.MemKeyRaw);
    const KnownBitsValue Loaded =
        (Existing != nullptr && !Existing->isBottom())
            ? Existing->normalizedToWidth(Act.DestWidth)
            : KnownBitsValue::unknown(Act.DestWidth);
    return withDef(In, Act.DefIdx, Inst, Loaded, SameUniverse);
  }

  case TransferKind::BinaryOp:
    return withDef(In, Act.DefIdx, Inst,
                   evalBinaryKnownBits(Act.SubOpcode, Act.DestWidth,
                                       resolveOp(In, Act.Op0, SameUniverse),
                                       resolveOp(In, Act.Op1, SameUniverse)),
                   SameUniverse);

  case TransferKind::Cast:
    return withDef(In, Act.DefIdx, Inst,
                   evalCastKnownBits(Act.SubOpcode, Act.DestWidth,
                                     Act.PredOrIntrinID,
                                     resolveOp(In, Act.Op0, SameUniverse)),
                   SameUniverse);

  case TransferKind::ICmp:
    return withDef(
        In, Act.DefIdx, Inst,
        evalICmpKnownBits(
            static_cast<llvm::CmpInst::Predicate>(Act.PredOrIntrinID),
            Act.DestWidth, resolveOp(In, Act.Op0, SameUniverse),
            resolveOp(In, Act.Op1, SameUniverse)),
        SameUniverse);

  case TransferKind::Select: {
    const KnownBitsValue Cond =
        resolveOp(In, Act.Op0, SameUniverse).normalizedToWidth(1);
    const KnownBitsValue TVal =
        resolveOp(In, Act.Op1, SameUniverse).normalizedToWidth(Act.DestWidth);
    const KnownBitsValue FVal =
        resolveOp(In, Act.Op2, SameUniverse).normalizedToWidth(Act.DestWidth);
    if (Cond.isBottom())
      return In;
    if (Cond.isConstant()) {
      return withDef(In, Act.DefIdx, Inst, Cond.isZero() ? FVal : TVal,
                     SameUniverse);
    }
    return withDef(In, Act.DefIdx, Inst, KnownBitsValue::join(TVal, FVal),
                   SameUniverse);
  }

  case TransferKind::Phi: {
    KnownBitsValue Acc = KnownBitsValue::bottom();
    for (const auto &Op : Act.Ops) {
      const KnownBitsValue Incoming =
          resolveOp(In, Op, SameUniverse).normalizedToWidth(Act.DestWidth);
      Acc = KnownBitsValue::join(Acc, Incoming);
      if (Acc.isUnknown() && !Acc.isBottom())
        break;
    }
    return withDef(In, Act.DefIdx, Inst, Acc, SameUniverse);
  }

  case TransferKind::Freeze:
    return withDef(In, Act.DefIdx, Inst, resolveOp(In, Act.Op0, SameUniverse),
                   SameUniverse);

  case TransferKind::Intrinsic: {
    if (Act.PredOrIntrinID == llvm::Intrinsic::assume) {
      const auto *Assume = llvm::cast<llvm::CallBase>(Inst);
      const KnownBitsValue CondVal = resolveOp(In, Act.Op0, SameUniverse);
      if (CondVal.isZero())
        return KnownBitsState(U ? U : In.universe(), false);
      llvm::Optional<KnownBitsState> Mut;
      if (!refineCondition(In, Mut, Assume->getArgOperand(0), true, SameUniverse,
                           !Assume->getArgOperand(0)->hasOneUse())) {
        return KnownBitsState(U ? U : In.universe(), false);
      }
      return Mut ? std::move(*Mut) : In;
    }
    if (Act.IsMemIntrinsic) {
      if (InterproceduralCalls)
        return In;
      KnownBitsState Out = In;
      clobberMemoryByCall(llvm::cast<llvm::CallBase>(Inst), Out);
      return Out;
    }
    const KnownBitsValue Res = evalIntrinsicKnownBits(
        static_cast<llvm::Intrinsic::ID>(Act.PredOrIntrinID), Act.DestWidth,
        resolveOp(In, Act.Op0, SameUniverse),
        Act.Op1.Raw != nullptr ? resolveOp(In, Act.Op1, SameUniverse)
                               : KnownBitsValue::bottom());
    return withDef(In, Act.DefIdx, Inst, Res, SameUniverse);
  }

  case TransferKind::Call: {
    if (InterproceduralCalls)
      return In;
    KnownBitsState Out = In;
    if (Act.MayWriteMemory)
      clobberMemoryByCall(llvm::cast<llvm::CallBase>(Inst), Out);
    if (Act.ReturnsInt) {
      const KnownBitsValue RetUnknown = KnownBitsValue::unknown(Act.DestWidth);
      if (SameUniverse && Act.DefIdx != kInvalidIdx)
        Out.setByIndex(Act.DefIdx, RetUnknown);
      else
        Out.set(Inst, RetUnknown);
    }
    return Out;
  }

  case TransferKind::UnknownInt:
    return withDef(In, Act.DefIdx, Inst, Act.StaticVal, SameUniverse);
  }
  return In;
}

KnownBitsState KnownBitsCompiledProgram::applyEdge(
    const KnownBitsEdgeTransfer &Transfer, const KnownBitsState &In,
    bool InterproceduralCalls) const {
  if (!In.isReachable() || Transfer.Src == nullptr)
    return In;

  auto It = Transfers.find(Transfer.Src);
  if (It != Transfers.end()) {
    const auto &Act = It->second;
    const bool SameUniverse = (U && In.universe() == U);
    if (Act.Kind == TransferKind::Branch) {
      if (Transfer.Dst == nullptr)
        return In;
      const auto *DstBB = Transfer.Dst->getParent();
      if (DstBB != Act.TrueBB && DstBB != Act.FalseBB)
        return In;
      const bool IsTrueEdge = (DstBB == Act.TrueBB);
      const KnownBitsValue CondVal = resolveOp(In, Act.Op0, SameUniverse);
      if (CondVal.isConstant() && (CondVal.isAllOnes() != IsTrueEdge)) {
        return KnownBitsState(U ? U : In.universe(), false);
      }
      const auto *Branch = llvm::cast<llvm::BranchInst>(Transfer.Src);
      const auto *Cond = Branch->getCondition();
      llvm::Optional<KnownBitsState> Mut;
      if (!refineCondition(In, Mut, Cond, IsTrueEdge, SameUniverse,
                           !Cond->hasOneUse())) {
        return KnownBitsState(U ? U : In.universe(), false);
      }
      return Mut ? std::move(*Mut) : In;
    }

    if (Act.Kind == TransferKind::Switch) {
      if (Transfer.Dst == nullptr)
        return In;
      const auto *Switch = llvm::cast<llvm::SwitchInst>(Transfer.Src);
      const auto *DstBB = Transfer.Dst->getParent();
      const unsigned Width = Switch->getCondition()->getType()->getIntegerBitWidth();
      const KnownBitsValue CondVal = resolveOp(In, Act.Op0, SameUniverse);

      if (DstBB == Switch->getDefaultDest()) {
        if (CondVal.isConstant()) {
          for (const auto &Case : Switch->cases()) {
            if (CondVal.getConstant() == Case.getCaseValue()->getValue())
              return KnownBitsState(U ? U : In.universe(), false);
          }
        }
        return In;
      }

      KnownBitsValue EdgeConstraint = KnownBitsValue::bottom();
      for (const auto &Case : Switch->cases()) {
        if (Case.getCaseSuccessor() == DstBB) {
          EdgeConstraint = KnownBitsValue::join(
              EdgeConstraint,
              KnownBitsValue::constant(Case.getCaseValue()->getValue()));
        }
      }
      if (EdgeConstraint.isBottom())
        return In;
      if (!CondVal.isBottom() &&
          KnownBitsValue::meet(CondVal.normalizedToWidth(Width), EdgeConstraint)
              .isBottom()) {
        return KnownBitsState(U ? U : In.universe(), false);
      }
      llvm::Optional<KnownBitsState> Mut;
      if (!refineValue(In, Mut, Switch->getCondition(), EdgeConstraint, 0,
                       SameUniverse)) {
        return KnownBitsState(U ? U : In.universe(), false);
      }
      return Mut ? std::move(*Mut) : In;
    }
  }

  return applyNormalInst(Transfer.Src, In, InterproceduralCalls);
}

KnownBitsState KnownBitsCompiledProgram::applyCallFlow(
    llvm::Instruction *CallSite, llvm::Function *Callee,
    const KnownBitsState &In) const {
  if (!In.isReachable())
    return KnownBitsState(U, false);

  KnownBitsState Out = filterGlobals(In);
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
  if (Call == nullptr || Callee == nullptr)
    return Out;

  const bool SameUniverse = (U && In.universe() == U);

  if (auto CallIt = DirectCalls.find(Call);
      CallIt != DirectCalls.end() && CallIt->second.Callee == Callee) {
    for (const auto &Arg : CallIt->second.Args) {
      if (Arg.FormalIsInt) {
        KnownBitsValue Val = resolveOp(In, Arg.ActualOp, SameUniverse);
        if (Val.isBottom())
          Val = KnownBitsValue::unknown(Arg.FormalWidth);
        else
          Val = Val.normalizedToWidth(Arg.FormalWidth);
        Out.setByIndex(Arg.FormalIdx, Val);
      } else if (Arg.FormalIsPtr && Arg.ActualIsExactScalarPtr) {
        const KnownBitsValue *MemFound =
            (SameUniverse && Arg.ActualMemKeyIdx != kInvalidIdx)
                ? In.lookupByIndex(Arg.ActualMemKeyIdx)
                : In.lookup(Arg.ActualMemKeyRaw);
        if (MemFound != nullptr)
          Out.setByIndex(Arg.FormalIdx, *MemFound);
      }
    }
    return Out;
  }

  llvm_inter::forEachActualFormalPair(
      Call, Callee,
      [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned) {
        if (Formal->getType()->isIntegerTy()) {
          const unsigned Width = Formal->getType()->getIntegerBitWidth();
          KnownBitsValue Val = resolveValue(In, Actual);
          if (Val.isBottom())
            Val = KnownBitsValue::unknown(Width);
          else
            Val = Val.normalizedToWidth(Width);
          Out.set(Formal, Val);
        } else if (Formal->getType()->isPointerTy() &&
                   isExactScalarMemorySlot(Actual)) {
          if (const auto *Found = In.lookup(getMemKey(Actual)))
            Out.set(Formal, *Found);
        }
      });

  for (auto &Arg : Callee->args()) {
    if (Arg.getType()->isIntegerTy() && Out.lookup(&Arg) == nullptr)
      Out.set(&Arg, KnownBitsValue::unknown(Arg.getType()->getIntegerBitWidth()));
  }
  return Out;
}

KnownBitsState KnownBitsCompiledProgram::applyReturnFlow(
    llvm::Instruction *CallSite, llvm::Function *Callee,
    llvm::Instruction *ExitStmt, const KnownBitsState &In) const {
  if (!In.isReachable())
    return KnownBitsState(U, false);

  KnownBitsState Out = filterGlobals(In);
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
  if (Call == nullptr)
    return Out;

  const bool SameUniverse = (U && In.universe() == U);

  if (!In.empty()) {
    if (auto CallIt = DirectCalls.find(Call);
        CallIt != DirectCalls.end() && CallIt->second.Callee == Callee) {
      for (const auto &Arg : CallIt->second.Args) {
        if (!Arg.FormalIsPtr)
          continue;
        const KnownBitsValue *Found =
            SameUniverse ? In.lookupByIndex(Arg.FormalIdx)
                         : In.lookup(Arg.FormalRaw);
        if (Found != nullptr) {
          Out.setByIndex(Arg.ActualMemKeyIdx,
                         Arg.ActualIsExactScalarPtr ? *Found
                                                    : KnownBitsValue::topAny());
        }
      }
    } else if (Callee != nullptr) {
      llvm_inter::forEachActualFormalPair(
          Call, Callee,
          [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned) {
            if (!Formal->getType()->isPointerTy())
              return;
            if (const auto *Found = In.lookup(Formal)) {
              Out.set(getMemKey(Actual),
                      isExactScalarMemorySlot(Actual) ? *Found
                                                      : KnownBitsValue::topAny());
            }
          });
    }
  }

  auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
  if (llvm_inter::hasConcreteReturnValue(Call, Ret) &&
      Call->getType()->isIntegerTy()) {
    const unsigned RetWidth = Call->getType()->getIntegerBitWidth();
    KnownBitsValue RetVal = KnownBitsValue::unknown(RetWidth);
    if (auto RetIt = ReturnInfos.find(Ret); RetIt != ReturnInfos.end()) {
      KnownBitsValue Resolved = resolveOp(In, RetIt->second, SameUniverse);
      if (!Resolved.isBottom())
        RetVal = Resolved.normalizedToWidth(RetWidth);
    } else {
      KnownBitsValue Resolved = resolveValue(In, Ret->getReturnValue());
      if (!Resolved.isBottom())
        RetVal = Resolved.normalizedToWidth(RetWidth);
    }

    if (auto CallIdxIt = CallSiteIndices.find(Call);
        CallIdxIt != CallSiteIndices.end()) {
      Out.setByIndex(CallIdxIt->second, RetVal);
    } else {
      Out.set(CallSite, RetVal);
    }
  }
  return Out;
}

KnownBitsState KnownBitsCompiledProgram::applyCallToRetFlow(
    llvm::Instruction *CallSite, const std::vector<llvm::Function *> &Callees,
    const KnownBitsState &In) const {
  if (!In.isReachable())
    return In;

  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
  if (Call == nullptr)
    return In;

  if (const auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(Call)) {
    if (II->getIntrinsicID() == llvm::Intrinsic::assume ||
        isHandledPureIntIntrinsic(II->getIntrinsicID())) {
      return In;
    }
    if (llvm::isa<llvm::MemIntrinsic>(II)) {
      KnownBitsState Out = In;
      clobberMemoryByCall(Call, Out);
      return Out;
    }
  }

  bool AllDefinedWithReturn = !Callees.empty();
  for (auto *Callee : Callees) {
    if (!calleeMayReturn(Callee)) {
      AllDefinedWithReturn = false;
      break;
    }
  }

  const bool SameUniverse = (U && In.universe() == U);
  auto CallIdxIt = CallSiteIndices.find(Call);
  const bool HaveCallIdx = (CallIdxIt != CallSiteIndices.end());

  if (AllDefinedWithReturn) {
    KnownBitsState Out = In;
    if (!Call->getType()->isVoidTy()) {
      if (SameUniverse && HaveCallIdx)
        Out.eraseByIndex(CallIdxIt->second);
      else
        Out.erase(CallSite);
    }
    if (Call->mayWriteToMemory()) {
      // Globals and passed-in pointer memory slots updated by the callee will
      // arrive from returnFlow; erasing stale pre-call mutable globals/arg
      // memory avoids diluting post-call updates on join. Non-direct aliasing
      // slots are weakly clobbered to topAny.
      llvm::SmallPtrSet<const llvm::Value *, 8> HandledKeys;
      ClobberCache.eraseModifiedGlobals(Alias, Call, Out, U, SameUniverse,
                                        isMutablePointerMaskKey, HandledKeys);
      if (auto DirectIt = DirectCalls.find(Call); DirectIt != DirectCalls.end()) {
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
          Alias, Call, Out, U, SameUniverse, isMutablePointerMaskKey,
          HandledKeys, KnownBitsValue::topAny(),
          [](const KnownBitsValue &V) { return V.isTopAny(); });
    }
    return Out;
  }

  KnownBitsState Out = In;
  if (Call->mayWriteToMemory())
    clobberMemoryByCall(Call, Out);
  if (Call->getType()->isIntegerTy()) {
    const KnownBitsValue UnknownRet =
        KnownBitsValue::unknown(Call->getType()->getIntegerBitWidth());
    if (SameUniverse && HaveCallIdx)
      Out.setByIndex(CallIdxIt->second, UnknownRet);
    else
      Out.set(CallSite, UnknownRet);
  }
  return Out;
}

} // namespace elimination

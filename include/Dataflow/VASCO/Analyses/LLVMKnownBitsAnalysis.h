#pragma once

#include "Dataflow/VASCO/Core/ProgramRepresentation.h"
#include "Dataflow/VASCO/Solver/ForwardInterProceduralAnalysis.h"
#include "Dataflow/VASCO/Support/LLVMAnalysisTypes.h"

#include <llvm/ADT/APInt.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace vasco {
namespace llvmir {

/// Tristate bitwise abstract value (`Zero`, `One`, or `Unknown` per bit) with
/// an explicit `Top` element for uninitialized/unreachable values.
///
/// For any non-Top element of width `W`:
/// - bit `i` of `Zero` is 1 iff bit `i` is definitely 0;
/// - bit `i` of `One` is 1 iff bit `i` is definitely 1;
/// - `(Zero & One) == 0` always holds.
///
/// The lattice height for width `W` is `W + 1` (finite), making it a natural
/// non-distributive client for VASCO value contexts.
struct KnownBitsValue {
  bool IsTop = true;
  llvm::APInt Zero{1, 0};
  llvm::APInt One{1, 0};

  static KnownBitsValue top() { return KnownBitsValue{}; }

  static KnownBitsValue unknown(unsigned BitWidth) {
    const unsigned Width = BitWidth == 0 ? 1 : BitWidth;
    KnownBitsValue Result;
    Result.IsTop = false;
    Result.Zero = llvm::APInt(Width, 0);
    Result.One = llvm::APInt(Width, 0);
    return Result;
  }

  static KnownBitsValue constant(const llvm::APInt &Value) {
    KnownBitsValue Result;
    Result.IsTop = false;
    Result.Zero = ~Value;
    Result.One = Value;
    return Result;
  }

  static KnownBitsValue constant(unsigned BitWidth, std::uint64_t Value,
                                 bool IsSigned = false) {
    return constant(llvm::APInt(BitWidth, Value, IsSigned));
  }

  static KnownBitsValue fromMasks(llvm::APInt ZeroMask, llvm::APInt OneMask) {
    KnownBitsValue Result;
    Result.IsTop = false;
    const llvm::APInt Conflict = ZeroMask & OneMask;
    if (!Conflict.isZero()) {
      ZeroMask &= ~Conflict;
      OneMask &= ~Conflict;
    }
    Result.Zero = std::move(ZeroMask);
    Result.One = std::move(OneMask);
    return Result;
  }

  bool isTop() const noexcept { return IsTop; }
  unsigned getBitWidth() const noexcept { return Zero.getBitWidth(); }
  bool isUnknown() const noexcept {
    return !IsTop && Zero.isZero() && One.isZero();
  }
  bool isConstant() const noexcept {
    return !IsTop && (Zero | One).isAllOnes();
  }
  const llvm::APInt &getConstant() const noexcept { return One; }

  bool isZero() const noexcept { return !IsTop && Zero.isAllOnes(); }
  bool isAllOnes() const noexcept { return !IsTop && One.isAllOnes(); }
  bool isNonZero() const noexcept { return !IsTop && !One.isZero(); }
  bool isNegative() const noexcept { return !IsTop && One.isNegative(); }
  bool isNonNegative() const noexcept { return !IsTop && Zero.isNegative(); }

  unsigned countMinTrailingZeros() const noexcept {
    return IsTop ? 0 : Zero.countTrailingOnes();
  }

  unsigned countMinLeadingZeros() const noexcept {
    return IsTop ? 0 : (~Zero).countLeadingZeros();
  }

  llvm::APInt getMinUnsignedValue() const { return One; }
  llvm::APInt getMaxUnsignedValue() const { return ~Zero; }

  llvm::APInt getMinSignedValue() const {
    const llvm::APInt SignBit = llvm::APInt::getSignedMinValue(getBitWidth());
    return One | (~Zero & SignBit);
  }

  llvm::APInt getMaxSignedValue() const {
    const llvm::APInt SignBit = llvm::APInt::getSignedMinValue(getBitWidth());
    return (~Zero & ~SignBit) | (One & SignBit);
  }

  std::size_t hash() const noexcept {
    if (IsTop) {
      return 0;
    }
    std::size_t Seed =
        vasco::detail::hashCombine(1u, static_cast<std::size_t>(getBitWidth()));
    const unsigned NumWords = Zero.getNumWords();
    const std::uint64_t *ZeroWords = Zero.getRawData();
    const std::uint64_t *OneWords = One.getRawData();
    for (unsigned I = 0; I < NumWords; ++I) {
      Seed = vasco::detail::hashCombine(
          Seed, std::hash<std::uint64_t>{}(ZeroWords[I]));
      Seed = vasco::detail::hashCombine(
          Seed, std::hash<std::uint64_t>{}(OneWords[I]));
    }
    return Seed;
  }

  bool operator==(const KnownBitsValue &Other) const {
    if (IsTop != Other.IsTop) {
      return false;
    }
    if (IsTop) {
      return true;
    }
    return Zero.getBitWidth() == Other.Zero.getBitWidth() &&
           Zero == Other.Zero && One == Other.One;
  }

  bool operator!=(const KnownBitsValue &Other) const {
    return !(*this == Other);
  }

  bool operator<(const KnownBitsValue &Other) const {
    if (IsTop != Other.IsTop) {
      return IsTop < Other.IsTop;
    }
    if (IsTop) {
      return false;
    }
    if (Zero.getBitWidth() != Other.Zero.getBitWidth()) {
      return Zero.getBitWidth() < Other.Zero.getBitWidth();
    }
    if (Zero != Other.Zero) {
      return Zero.ult(Other.Zero);
    }
    return One.ult(Other.One);
  }
};

inline KnownBitsValue meetKnownBits(const KnownBitsValue &LHS,
                                    const KnownBitsValue &RHS) {
  if (LHS.isTop()) {
    return RHS;
  }
  if (RHS.isTop()) {
    return LHS;
  }
  if (LHS.getBitWidth() != RHS.getBitWidth()) {
    return KnownBitsValue::unknown(LHS.getBitWidth());
  }
  return KnownBitsValue::fromMasks(LHS.Zero & RHS.Zero, LHS.One & RHS.One);
}

inline KnownBitsValue knownBitsAnd(const KnownBitsValue &LHS,
                                   const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  return KnownBitsValue::fromMasks(LHS.Zero | RHS.Zero, LHS.One & RHS.One);
}

inline KnownBitsValue knownBitsOr(const KnownBitsValue &LHS,
                                  const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  return KnownBitsValue::fromMasks(LHS.Zero & RHS.Zero, LHS.One | RHS.One);
}

inline KnownBitsValue knownBitsXor(const KnownBitsValue &LHS,
                                   const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  return KnownBitsValue::fromMasks((LHS.Zero & RHS.Zero) | (LHS.One & RHS.One),
                                   (LHS.Zero & RHS.One) | (LHS.One & RHS.Zero));
}

inline KnownBitsValue knownBitsAddSub(bool IsAdd, const KnownBitsValue &LHS,
                                      const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  const unsigned Width = LHS.getBitWidth();
  const llvm::APInt AMin = LHS.One;
  const llvm::APInt AMax = ~LHS.Zero;
  const llvm::APInt BMin = IsAdd ? RHS.One : RHS.Zero;
  const llvm::APInt BMax = IsAdd ? ~RHS.Zero : ~RHS.One;
  const llvm::APInt CarryIn(Width, IsAdd ? 0 : 1);

  const llvm::APInt SumMin = AMin + BMin + CarryIn;
  const llvm::APInt SumMax = AMax + BMax + CarryIn;
  const llvm::APInt CarryMin = SumMin ^ AMin ^ BMin;
  const llvm::APInt CarryMax = SumMax ^ AMax ^ BMax;
  const llvm::APInt KnownMask =
      (LHS.Zero | LHS.One) & (RHS.Zero | RHS.One) & ~(CarryMin ^ CarryMax);

  return KnownBitsValue::fromMasks(KnownMask & ~SumMin, KnownMask & SumMin);
}

inline KnownBitsValue knownBitsMul(const KnownBitsValue &LHS,
                                   const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  const unsigned Width = LHS.getBitWidth();
  if (LHS.isZero() || RHS.isZero()) {
    return KnownBitsValue::constant(llvm::APInt(Width, 0));
  }
  if (LHS.isConstant() && RHS.isConstant()) {
    return KnownBitsValue::constant(LHS.getConstant() * RHS.getConstant());
  }
  const unsigned TrailingZeros = std::min<unsigned>(
      Width, LHS.countMinTrailingZeros() + RHS.countMinTrailingZeros());
  return KnownBitsValue::fromMasks(
      llvm::APInt::getLowBitsSet(Width, TrailingZeros), llvm::APInt(Width, 0));
}

inline KnownBitsValue knownBitsShl(const KnownBitsValue &LHS,
                                   const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  const unsigned Width = LHS.getBitWidth();
  if (RHS.isConstant()) {
    const llvm::APInt &Amt = RHS.getConstant();
    if (Amt.uge(Width)) {
      return KnownBitsValue::unknown(Width);
    }
    const unsigned Shift = static_cast<unsigned>(Amt.getLimitedValue());
    return KnownBitsValue::fromMasks(
        LHS.Zero.shl(Shift) | llvm::APInt::getLowBitsSet(Width, Shift),
        LHS.One.shl(Shift));
  }
  const llvm::APInt MaxAmt = RHS.getMaxUnsignedValue();
  if (MaxAmt.ult(Width)) {
    const unsigned MinShift =
        static_cast<unsigned>(RHS.getMinUnsignedValue().getLimitedValue());
    const unsigned TrailingZeros =
        std::min<unsigned>(Width, LHS.countMinTrailingZeros() + MinShift);
    return KnownBitsValue::fromMasks(
        llvm::APInt::getLowBitsSet(Width, TrailingZeros),
        llvm::APInt(Width, 0));
  }
  return KnownBitsValue::unknown(Width);
}

inline KnownBitsValue knownBitsLShr(const KnownBitsValue &LHS,
                                    const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  const unsigned Width = LHS.getBitWidth();
  if (RHS.isConstant()) {
    const llvm::APInt &Amt = RHS.getConstant();
    if (Amt.uge(Width)) {
      return KnownBitsValue::unknown(Width);
    }
    const unsigned Shift = static_cast<unsigned>(Amt.getLimitedValue());
    return KnownBitsValue::fromMasks(
        LHS.Zero.lshr(Shift) | llvm::APInt::getHighBitsSet(Width, Shift),
        LHS.One.lshr(Shift));
  }
  return KnownBitsValue::unknown(Width);
}

inline KnownBitsValue knownBitsAShr(const KnownBitsValue &LHS,
                                    const KnownBitsValue &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return KnownBitsValue::top();
  }
  const unsigned Width = LHS.getBitWidth();
  if (RHS.isConstant()) {
    const llvm::APInt &Amt = RHS.getConstant();
    if (Amt.uge(Width)) {
      return KnownBitsValue::unknown(Width);
    }
    const unsigned Shift = static_cast<unsigned>(Amt.getLimitedValue());
    return KnownBitsValue::fromMasks(LHS.Zero.ashr(Shift), LHS.One.ashr(Shift));
  }
  return KnownBitsValue::unknown(Width);
}

/// Non-distributive interprocedural known-bits analysis over LLVM integer SSA
/// values. Tracks bit-level 0/1/unknown invariants across bitwise operations,
/// arithmetic carry propagation, shifts, casts, comparisons, and calls.
class KnownBitsAnalysis
    : public ForwardInterProceduralAnalysis<
          llvm::Function *, llvm::Instruction *, FlowMap<KnownBitsValue>> {
public:
  using MethodType = llvm::Function *;
  using NodeType = llvm::Instruction *;
  using DomainType = FlowMap<KnownBitsValue>;
  using ContextPtr = std::shared_ptr<Context<MethodType, NodeType, DomainType>>;

  explicit KnownBitsAnalysis(
      const ProgramRepresentation<MethodType, NodeType> &Program)
      : Program(Program) {}

  DomainType boundaryValue(const MethodType &EntryPoint) override {
    DomainType Boundary = topValue();
    if (EntryPoint != nullptr) {
      for (auto &Arg : EntryPoint->args()) {
        if (Arg.getType()->isIntegerTy()) {
          Boundary[ValueKey::forValue(&Arg)] =
              KnownBitsValue::unknown(Arg.getType()->getIntegerBitWidth());
        }
      }
    }
    return Boundary;
  }
  DomainType copy(const DomainType &Src) override { return Src; }

  DomainType meet(const DomainType &LHS, const DomainType &RHS) override {
    return meetFlowMaps(LHS, RHS, meetKnownBits);
  }

  const ProgramRepresentation<MethodType, NodeType> &
  programRepresentation() const override {
    return Program;
  }

  DomainType topValue() override { return {}; }

protected:
  DomainType normalFlowFunction(ContextPtr, const NodeType &Node,
                                const DomainType &InValue) override {
    DomainType OutValue = copy(InValue);

    if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(Node)) {
      if (Phi->getType()->isIntegerTy()) {
        KnownBitsValue Result = KnownBitsValue::top();
        for (unsigned I = 0; I < Phi->getNumIncomingValues(); ++I) {
          Result = meetKnownBits(
              Result, knownBitsOf(Phi->getIncomingValue(I), InValue));
        }
        assignValue(OutValue, ValueKey::forValue(Phi), Result);
      }
      return OutValue;
    }

    if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(Node)) {
      if (auto *RetVal = Ret->getReturnValue();
          RetVal && RetVal->getType()->isIntegerTy()) {
        assignValue(OutValue, ValueKey::returnValue(),
                    knownBitsOf(RetVal, InValue));
      }
      return OutValue;
    }

    if (Node->getType()->isIntegerTy()) {
      assignValue(OutValue, ValueKey::forValue(Node),
                  evaluateInstruction(Node, InValue));
    }

    return OutValue;
  }

  DomainType callEntryFlowFunction(ContextPtr, const MethodType &CalledMethod,
                                   const NodeType &Node,
                                   const DomainType &InValue) override {
    DomainType EntryValue = topValue();
    auto *Call = llvm::cast<llvm::CallBase>(Node);

    auto *ArgIt = CalledMethod->arg_begin();
    for (unsigned I = 0, E = Call->arg_size();
         I < E && ArgIt != CalledMethod->arg_end(); ++I, ++ArgIt) {
      if (!ArgIt->getType()->isIntegerTy()) {
        continue;
      }
      assignValue(EntryValue, ValueKey::forValue(&*ArgIt),
                  knownBitsOf(Call->getArgOperand(I), InValue));
    }

    return EntryValue;
  }

  DomainType callExitFlowFunction(ContextPtr, const MethodType &,
                                  const NodeType &Node,
                                  const DomainType &ExitValue) override {
    DomainType AfterCallValue = topValue();
    if (!Node->getType()->isIntegerTy()) {
      return AfterCallValue;
    }
    auto It = ExitValue.find(ValueKey::returnValue());
    if (It != ExitValue.end()) {
      assignValue(AfterCallValue, ValueKey::forValue(Node), It->second);
    }
    return AfterCallValue;
  }

  DomainType callLocalFlowFunction(ContextPtr, const NodeType &Node,
                                   const DomainType &InValue) override {
    DomainType AfterCallValue = copy(InValue);
    if (Node->getType()->isIntegerTy()) {
      AfterCallValue.erase(ValueKey::forValue(Node));
    }
    return AfterCallValue;
  }

  DomainType unknownCallFlowFunction(ContextPtr, const NodeType &Node,
                                     const DomainType &InValue) override {
    DomainType AfterCallValue = copy(InValue);
    if (Node->getType()->isIntegerTy()) {
      AfterCallValue[ValueKey::forValue(Node)] =
          KnownBitsValue::unknown(Node->getType()->getIntegerBitWidth());
    }
    return AfterCallValue;
  }

private:
  static void assignValue(DomainType &State, const ValueKey &Key,
                          const KnownBitsValue &Value) {
    if (Value.isTop()) {
      State.erase(Key);
    } else {
      State[Key] = Value;
    }
  }

  KnownBitsValue knownBitsOf(const llvm::Value *Value,
                             const DomainType &State) const {
    if (Value == nullptr || !Value->getType()->isIntegerTy()) {
      return KnownBitsValue::top();
    }
    const unsigned Width = Value->getType()->getIntegerBitWidth();
    if (auto *Int = llvm::dyn_cast<llvm::ConstantInt>(Value)) {
      return KnownBitsValue::constant(Int->getValue());
    }
    if (llvm::isa<llvm::Constant>(Value)) {
      return KnownBitsValue::unknown(Width);
    }

    auto It = State.find(ValueKey::forValue(Value));
    if (It != State.end()) {
      return It->second;
    }
    return KnownBitsValue::top();
  }

  KnownBitsValue evaluateBinaryOp(const llvm::BinaryOperator *BinOp,
                                  const DomainType &State) const {
    const unsigned Width = BinOp->getType()->getIntegerBitWidth();
    const KnownBitsValue LHS = knownBitsOf(BinOp->getOperand(0), State);
    const KnownBitsValue RHS = knownBitsOf(BinOp->getOperand(1), State);
    if (LHS.isTop() || RHS.isTop()) {
      return KnownBitsValue::top();
    }

    switch (BinOp->getOpcode()) {
    case llvm::Instruction::And:
      return knownBitsAnd(LHS, RHS);
    case llvm::Instruction::Or:
      return knownBitsOr(LHS, RHS);
    case llvm::Instruction::Xor:
      return knownBitsXor(LHS, RHS);
    case llvm::Instruction::Add:
      return knownBitsAddSub(true, LHS, RHS);
    case llvm::Instruction::Sub:
      return knownBitsAddSub(false, LHS, RHS);
    case llvm::Instruction::Mul:
      return knownBitsMul(LHS, RHS);
    case llvm::Instruction::Shl:
      return knownBitsShl(LHS, RHS);
    case llvm::Instruction::LShr:
      return knownBitsLShr(LHS, RHS);
    case llvm::Instruction::AShr:
      return knownBitsAShr(LHS, RHS);
    case llvm::Instruction::UDiv: {
      if (LHS.isConstant() && RHS.isConstant()) {
        if (RHS.getConstant().isZero()) {
          return KnownBitsValue::unknown(Width);
        }
        return KnownBitsValue::constant(
            LHS.getConstant().udiv(RHS.getConstant()));
      }
      if (RHS.isNonZero()) {
        const llvm::APInt MaxQ =
            LHS.getMaxUnsignedValue().udiv(RHS.getMinUnsignedValue());
        return KnownBitsValue::fromMasks(
            llvm::APInt::getHighBitsSet(Width, MaxQ.countLeadingZeros()),
            llvm::APInt(Width, 0));
      }
      return KnownBitsValue::unknown(Width);
    }
    case llvm::Instruction::URem: {
      if (LHS.isConstant() && RHS.isConstant()) {
        if (RHS.getConstant().isZero()) {
          return KnownBitsValue::unknown(Width);
        }
        return KnownBitsValue::constant(
            LHS.getConstant().urem(RHS.getConstant()));
      }
      if (RHS.isNonZero()) {
        const llvm::APInt LMax = LHS.getMaxUnsignedValue();
        const llvm::APInt RBound = RHS.getMaxUnsignedValue() - 1;
        const llvm::APInt MaxRem = LMax.ult(RBound) ? LMax : RBound;
        return KnownBitsValue::fromMasks(
            llvm::APInt::getHighBitsSet(Width, MaxRem.countLeadingZeros()),
            llvm::APInt(Width, 0));
      }
      return KnownBitsValue::unknown(Width);
    }
    case llvm::Instruction::SDiv:
      if (LHS.isConstant() && RHS.isConstant() && !RHS.getConstant().isZero() &&
          !(LHS.getConstant().isMinSignedValue() &&
            RHS.getConstant().isAllOnes())) {
        return KnownBitsValue::constant(
            LHS.getConstant().sdiv(RHS.getConstant()));
      }
      return KnownBitsValue::unknown(Width);
    case llvm::Instruction::SRem:
      if (LHS.isConstant() && RHS.isConstant() && !RHS.getConstant().isZero() &&
          !(LHS.getConstant().isMinSignedValue() &&
            RHS.getConstant().isAllOnes())) {
        return KnownBitsValue::constant(
            LHS.getConstant().srem(RHS.getConstant()));
      }
      return KnownBitsValue::unknown(Width);
    default:
      return KnownBitsValue::unknown(Width);
    }
  }

  KnownBitsValue evaluateICmp(const llvm::ICmpInst *ICmp,
                              const DomainType &State) const {
    if (!ICmp->getType()->isIntegerTy(1) ||
        !ICmp->getOperand(0)->getType()->isIntegerTy()) {
      return KnownBitsValue::unknown(1);
    }

    const KnownBitsValue LHS = knownBitsOf(ICmp->getOperand(0), State);
    const KnownBitsValue RHS = knownBitsOf(ICmp->getOperand(1), State);
    if (LHS.isTop() || RHS.isTop()) {
      return KnownBitsValue::top();
    }

    if (LHS.isConstant() && RHS.isConstant()) {
      const bool Outcome = llvm::ICmpInst::compare(
          LHS.getConstant(), RHS.getConstant(), ICmp->getPredicate());
      return KnownBitsValue::constant(1, Outcome ? 1 : 0);
    }

    const auto Pred = ICmp->getPredicate();
    const bool MustDisagree =
        !(LHS.Zero & RHS.One).isZero() || !(LHS.One & RHS.Zero).isZero();
    if (Pred == llvm::ICmpInst::ICMP_EQ && MustDisagree) {
      return KnownBitsValue::constant(1, 0);
    }
    if (Pred == llvm::ICmpInst::ICMP_NE && MustDisagree) {
      return KnownBitsValue::constant(1, 1);
    }

    const llvm::APInt LUMin = LHS.getMinUnsignedValue();
    const llvm::APInt LUMax = LHS.getMaxUnsignedValue();
    const llvm::APInt RUMin = RHS.getMinUnsignedValue();
    const llvm::APInt RUMax = RHS.getMaxUnsignedValue();

    const llvm::APInt LSMin = LHS.getMinSignedValue();
    const llvm::APInt LSMax = LHS.getMaxSignedValue();
    const llvm::APInt RSMin = RHS.getMinSignedValue();
    const llvm::APInt RSMax = RHS.getMaxSignedValue();

    switch (Pred) {
    case llvm::ICmpInst::ICMP_ULT:
      if (LUMax.ult(RUMin)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LUMin.uge(RUMax)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_ULE:
      if (LUMax.ule(RUMin)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LUMin.ugt(RUMax)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_UGT:
      if (LUMin.ugt(RUMax)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LUMax.ule(RUMin)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_UGE:
      if (LUMin.uge(RUMax)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LUMax.ult(RUMin)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_SLT:
      if (LSMax.slt(RSMin)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LSMin.sge(RSMax)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_SLE:
      if (LSMax.sle(RSMin)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LSMin.sgt(RSMax)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_SGT:
      if (LSMin.sgt(RSMax)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LSMax.sle(RSMin)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    case llvm::ICmpInst::ICMP_SGE:
      if (LSMin.sge(RSMax)) {
        return KnownBitsValue::constant(1, 1);
      }
      if (LSMax.slt(RSMin)) {
        return KnownBitsValue::constant(1, 0);
      }
      break;
    default:
      break;
    }

    return KnownBitsValue::unknown(1);
  }

  KnownBitsValue evaluateCast(const llvm::CastInst *Cast,
                              const DomainType &State) const {
    const unsigned DestWidth = Cast->getType()->getIntegerBitWidth();
    if (!Cast->getOperand(0)->getType()->isIntegerTy()) {
      return KnownBitsValue::unknown(DestWidth);
    }

    const KnownBitsValue Src = knownBitsOf(Cast->getOperand(0), State);
    if (Src.isTop()) {
      return KnownBitsValue::top();
    }

    const unsigned SrcWidth = Src.getBitWidth();
    switch (Cast->getOpcode()) {
    case llvm::Instruction::ZExt:
      return KnownBitsValue::fromMasks(
          Src.Zero.zext(DestWidth) |
              llvm::APInt::getHighBitsSet(DestWidth, DestWidth - SrcWidth),
          Src.One.zext(DestWidth));
    case llvm::Instruction::SExt:
      return KnownBitsValue::fromMasks(Src.Zero.sext(DestWidth),
                                       Src.One.sext(DestWidth));
    case llvm::Instruction::Trunc:
      return KnownBitsValue::fromMasks(Src.Zero.trunc(DestWidth),
                                       Src.One.trunc(DestWidth));
    case llvm::Instruction::BitCast:
      if (SrcWidth == DestWidth) {
        return Src;
      }
      return KnownBitsValue::unknown(DestWidth);
    default:
      return KnownBitsValue::unknown(DestWidth);
    }
  }

  KnownBitsValue evaluateInstruction(const NodeType &Node,
                                     const DomainType &State) const {
    if (auto *BinOp = llvm::dyn_cast<llvm::BinaryOperator>(Node)) {
      return evaluateBinaryOp(BinOp, State);
    }
    if (auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(Node)) {
      return evaluateICmp(ICmp, State);
    }
    if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(Node)) {
      return evaluateCast(Cast, State);
    }
    if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(Node)) {
      const KnownBitsValue Cond = knownBitsOf(Select->getCondition(), State);
      if (Cond.isTop()) {
        return KnownBitsValue::top();
      }
      if (Cond.isConstant()) {
        return Cond.getConstant().isZero()
                   ? knownBitsOf(Select->getFalseValue(), State)
                   : knownBitsOf(Select->getTrueValue(), State);
      }
      return meetKnownBits(knownBitsOf(Select->getTrueValue(), State),
                           knownBitsOf(Select->getFalseValue(), State));
    }
    return KnownBitsValue::unknown(Node->getType()->getIntegerBitWidth());
  }

  const ProgramRepresentation<MethodType, NodeType> &Program;
};

} // namespace llvmir
} // namespace vasco

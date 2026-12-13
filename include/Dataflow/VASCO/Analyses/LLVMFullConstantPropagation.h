#pragma once

#include "Dataflow/VASCO/Core/ProgramRepresentation.h"
#include "Dataflow/VASCO/Solver/ForwardInterProceduralAnalysis.h"
#include "Dataflow/VASCO/Support/LLVMAnalysisTypes.h"

#include <llvm/ADT/APInt.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace vasco {
namespace llvmir {

enum class ConstantValueKind : std::uint8_t {
  Top,
  Constant,
  Bottom,
};

/// Value-typed constant propagation lattice element supporting arbitrary-width
/// integer constants (`llvm::APInt`) without mutating `llvm::LLVMContext`
/// (keeping parallel VASCO scheduling thread-safe) as well as non-integer
/// `llvm::Constant` pointers.
struct ConstantValue {
  ConstantValueKind Kind = ConstantValueKind::Top;
  bool IsInteger = false;
  llvm::APInt IntValue{1, 0};
  const llvm::Constant *ConstPtr = nullptr;

  static ConstantValue top() { return ConstantValue{}; }

  static ConstantValue bottom() {
    ConstantValue Result;
    Result.Kind = ConstantValueKind::Bottom;
    return Result;
  }

  static ConstantValue integer(llvm::APInt Value) {
    ConstantValue Result;
    Result.Kind = ConstantValueKind::Constant;
    Result.IsInteger = true;
    Result.IntValue = std::move(Value);
    return Result;
  }

  static ConstantValue integer(unsigned BitWidth, std::int64_t Value,
                               bool IsSigned = true) {
    return integer(llvm::APInt(BitWidth, static_cast<std::uint64_t>(Value),
                               IsSigned));
  }

  static ConstantValue constant(const llvm::Constant *Value) {
    if (Value == nullptr) {
      return bottom();
    }
    if (auto *Int = llvm::dyn_cast<llvm::ConstantInt>(Value)) {
      return integer(Int->getValue());
    }
    ConstantValue Result;
    Result.Kind = ConstantValueKind::Constant;
    Result.IsInteger = false;
    Result.ConstPtr = Value;
    return Result;
  }

  bool isTop() const noexcept { return Kind == ConstantValueKind::Top; }
  bool isConstant() const noexcept {
    return Kind == ConstantValueKind::Constant;
  }
  bool isBottom() const noexcept { return Kind == ConstantValueKind::Bottom; }
  bool isIntegerConstant() const noexcept {
    return Kind == ConstantValueKind::Constant && IsInteger;
  }

  const llvm::APInt &getInteger() const noexcept { return IntValue; }
  const llvm::Constant *getConstant() const noexcept { return ConstPtr; }
  std::int64_t getSExtValue() const { return IntValue.getSExtValue(); }
  std::uint64_t getZExtValue() const { return IntValue.getZExtValue(); }

  std::size_t hash() const noexcept {
    std::size_t Seed = std::hash<std::uint8_t>{}(static_cast<std::uint8_t>(Kind));
    if (Kind != ConstantValueKind::Constant) {
      return Seed;
    }
    Seed = vasco::detail::hashCombine(Seed, IsInteger ? 1u : 0u);
    if (IsInteger) {
      Seed = vasco::detail::hashCombine(Seed, IntValue.getBitWidth());
      const std::uint64_t *Words = IntValue.getRawData();
      const unsigned NumWords = IntValue.getNumWords();
      for (unsigned I = 0; I < NumWords; ++I) {
        Seed = vasco::detail::hashCombine(Seed,
                                          std::hash<std::uint64_t>{}(Words[I]));
      }
      return Seed;
    }
    return vasco::detail::hashCombine(
        Seed, std::hash<const llvm::Constant *>{}(ConstPtr));
  }

  bool operator==(const ConstantValue &Other) const {
    if (Kind != Other.Kind) {
      return false;
    }
    if (Kind != ConstantValueKind::Constant) {
      return true;
    }
    if (IsInteger != Other.IsInteger) {
      return false;
    }
    if (IsInteger) {
      return IntValue.getBitWidth() == Other.IntValue.getBitWidth() &&
             IntValue == Other.IntValue;
    }
    return ConstPtr == Other.ConstPtr;
  }

  bool operator!=(const ConstantValue &Other) const {
    return !(*this == Other);
  }

  bool operator<(const ConstantValue &Other) const {
    if (Kind != Other.Kind) {
      return Kind < Other.Kind;
    }
    if (Kind != ConstantValueKind::Constant) {
      return false;
    }
    if (IsInteger != Other.IsInteger) {
      return IsInteger < Other.IsInteger;
    }
    if (IsInteger) {
      if (IntValue.getBitWidth() != Other.IntValue.getBitWidth()) {
        return IntValue.getBitWidth() < Other.IntValue.getBitWidth();
      }
      return IntValue.ult(Other.IntValue);
    }
    return ConstPtr < Other.ConstPtr;
  }
};

inline ConstantValue meetConstantValues(const ConstantValue &LHS,
                                        const ConstantValue &RHS) {
  if (LHS.isTop()) {
    return RHS;
  }
  if (RHS.isTop()) {
    return LHS;
  }
  if (LHS.isBottom() || RHS.isBottom()) {
    return ConstantValue::bottom();
  }
  return LHS == RHS ? LHS : ConstantValue::bottom();
}

/// Non-distributive interprocedural constant propagation over LLVM SSA values.
/// Evaluates arithmetic, bitwise, shift, comparison, cast, select, and phi
/// instructions across value contexts.
class FullConstantPropagationAnalysis
    : public ForwardInterProceduralAnalysis<
          llvm::Function *, llvm::Instruction *, FlowMap<ConstantValue>> {
public:
  using MethodType = llvm::Function *;
  using NodeType = llvm::Instruction *;
  using DomainType = FlowMap<ConstantValue>;
  using ContextPtr = std::shared_ptr<Context<MethodType, NodeType, DomainType>>;

  explicit FullConstantPropagationAnalysis(
      const ProgramRepresentation<MethodType, NodeType> &Program)
      : Program(Program) {}

  DomainType boundaryValue(const MethodType &EntryPoint) override {
    DomainType Boundary = topValue();
    if (EntryPoint != nullptr) {
      for (auto &Arg : EntryPoint->args()) {
        if (!Arg.getType()->isVoidTy()) {
          Boundary[ValueKey::forValue(&Arg)] = ConstantValue::bottom();
        }
      }
    }
    return Boundary;
  }
  DomainType copy(const DomainType &Src) override { return Src; }

  DomainType meet(const DomainType &LHS, const DomainType &RHS) override {
    return meetFlowMaps(LHS, RHS, meetConstantValues);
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
      if (!Phi->getType()->isVoidTy()) {
        assignValue(OutValue, ValueKey::forValue(Phi),
                    evaluatePhi(Phi, InValue));
      }
      return OutValue;
    }

    if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(Node)) {
      if (auto *RetVal = Ret->getReturnValue()) {
        assignValue(OutValue, ValueKey::returnValue(),
                    constantOf(RetVal, InValue));
      }
      return OutValue;
    }

    if (!Node->getType()->isVoidTy()) {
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
      assignValue(EntryValue, ValueKey::forValue(&*ArgIt),
                  constantOf(Call->getArgOperand(I), InValue));
    }

    return EntryValue;
  }

  DomainType callExitFlowFunction(ContextPtr, const MethodType &,
                                  const NodeType &Node,
                                  const DomainType &ExitValue) override {
    DomainType AfterCallValue = topValue();
    if (!Node->getType()->isVoidTy()) {
      auto It = ExitValue.find(ValueKey::returnValue());
      if (It != ExitValue.end()) {
        assignValue(AfterCallValue, ValueKey::forValue(Node), It->second);
      }
    }
    return AfterCallValue;
  }

  DomainType callLocalFlowFunction(ContextPtr, const NodeType &Node,
                                   const DomainType &InValue) override {
    DomainType AfterCallValue = copy(InValue);
    if (!Node->getType()->isVoidTy()) {
      AfterCallValue.erase(ValueKey::forValue(Node));
    }
    return AfterCallValue;
  }

  DomainType unknownCallFlowFunction(ContextPtr, const NodeType &Node,
                                     const DomainType &InValue) override {
    DomainType AfterCallValue = copy(InValue);
    if (!Node->getType()->isVoidTy()) {
      AfterCallValue[ValueKey::forValue(Node)] = ConstantValue::bottom();
    }
    return AfterCallValue;
  }

private:
  static void assignValue(DomainType &State, const ValueKey &Key,
                          const ConstantValue &Value) {
    if (Value.isTop()) {
      State.erase(Key);
    } else {
      State[Key] = Value;
    }
  }

  ConstantValue constantOf(const llvm::Value *Value,
                           const DomainType &State) const {
    if (Value == nullptr) {
      return ConstantValue::bottom();
    }
    if (llvm::isa<llvm::UndefValue>(Value)) {
      return ConstantValue::bottom();
    }
    if (auto *Int = llvm::dyn_cast<llvm::ConstantInt>(Value)) {
      return ConstantValue::integer(Int->getValue());
    }
    if (auto *Const = llvm::dyn_cast<llvm::Constant>(Value)) {
      return ConstantValue::constant(Const);
    }

    auto It = State.find(ValueKey::forValue(Value));
    if (It != State.end()) {
      return It->second;
    }
    return ConstantValue::top();
  }

  ConstantValue evaluatePhi(const llvm::PHINode *Phi,
                            const DomainType &State) const {
    ConstantValue Result = ConstantValue::top();
    for (unsigned I = 0; I < Phi->getNumIncomingValues(); ++I) {
      Result =
          meetConstantValues(Result, constantOf(Phi->getIncomingValue(I), State));
      if (Result.isBottom()) {
        return Result;
      }
    }
    return Result;
  }

  ConstantValue evaluateBinaryOp(const llvm::BinaryOperator *BinOp,
                                 const DomainType &State) const {
    if (!BinOp->getType()->isIntegerTy()) {
      return ConstantValue::bottom();
    }

    const ConstantValue LHS = constantOf(BinOp->getOperand(0), State);
    const ConstantValue RHS = constantOf(BinOp->getOperand(1), State);

    if (LHS.isTop() || RHS.isTop()) {
      return ConstantValue::top();
    }

    // Absorbing identities are monotone: Top -> Top, Const/Bottom with 0 -> 0.
    const unsigned Opcode = BinOp->getOpcode();
    if (Opcode == llvm::Instruction::Mul || Opcode == llvm::Instruction::And) {
      if ((LHS.isIntegerConstant() && LHS.getInteger().isZero()) ||
          (RHS.isIntegerConstant() && RHS.getInteger().isZero())) {
        const unsigned Width = BinOp->getType()->getIntegerBitWidth();
        return ConstantValue::integer(llvm::APInt(Width, 0));
      }
    }
    if (Opcode == llvm::Instruction::Or) {
      if ((LHS.isIntegerConstant() && LHS.getInteger().isAllOnes()) ||
          (RHS.isIntegerConstant() && RHS.getInteger().isAllOnes())) {
        const unsigned Width = BinOp->getType()->getIntegerBitWidth();
        return ConstantValue::integer(llvm::APInt::getAllOnes(Width));
      }
    }

    if (!LHS.isIntegerConstant() || !RHS.isIntegerConstant()) {
      return ConstantValue::bottom();
    }

    const llvm::APInt &L = LHS.getInteger();
    const llvm::APInt &R = RHS.getInteger();
    if (L.getBitWidth() != R.getBitWidth()) {
      return ConstantValue::bottom();
    }

    switch (Opcode) {
    case llvm::Instruction::Add:
      return ConstantValue::integer(L + R);
    case llvm::Instruction::Sub:
      return ConstantValue::integer(L - R);
    case llvm::Instruction::Mul:
      return ConstantValue::integer(L * R);
    case llvm::Instruction::UDiv:
      if (R.isZero()) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.udiv(R));
    case llvm::Instruction::SDiv:
      if (R.isZero() || (L.isMinSignedValue() && R.isAllOnes())) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.sdiv(R));
    case llvm::Instruction::URem:
      if (R.isZero()) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.urem(R));
    case llvm::Instruction::SRem:
      if (R.isZero() || (L.isMinSignedValue() && R.isAllOnes())) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.srem(R));
    case llvm::Instruction::Shl:
      if (R.uge(L.getBitWidth())) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.shl(R.getLimitedValue()));
    case llvm::Instruction::LShr:
      if (R.uge(L.getBitWidth())) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.lshr(R.getLimitedValue()));
    case llvm::Instruction::AShr:
      if (R.uge(L.getBitWidth())) {
        return ConstantValue::bottom();
      }
      return ConstantValue::integer(L.ashr(R.getLimitedValue()));
    case llvm::Instruction::And:
      return ConstantValue::integer(L & R);
    case llvm::Instruction::Or:
      return ConstantValue::integer(L | R);
    case llvm::Instruction::Xor:
      return ConstantValue::integer(L ^ R);
    default:
      return ConstantValue::bottom();
    }
  }

  ConstantValue evaluateICmp(const llvm::ICmpInst *ICmp,
                             const DomainType &State) const {
    if (!ICmp->getType()->isIntegerTy(1)) {
      return ConstantValue::bottom();
    }

    const ConstantValue LHS = constantOf(ICmp->getOperand(0), State);
    const ConstantValue RHS = constantOf(ICmp->getOperand(1), State);
    if (LHS.isTop() || RHS.isTop()) {
      return ConstantValue::top();
    }
    if (!LHS.isIntegerConstant() || !RHS.isIntegerConstant()) {
      return ConstantValue::bottom();
    }

    const llvm::APInt &L = LHS.getInteger();
    const llvm::APInt &R = RHS.getInteger();
    if (L.getBitWidth() != R.getBitWidth()) {
      return ConstantValue::bottom();
    }

    const bool Outcome = llvm::ICmpInst::compare(L, R, ICmp->getPredicate());
    return ConstantValue::integer(llvm::APInt(1, Outcome ? 1 : 0));
  }

  ConstantValue evaluateCast(const llvm::CastInst *Cast,
                             const DomainType &State) const {
    const ConstantValue Src = constantOf(Cast->getOperand(0), State);
    if (Src.isTop()) {
      return ConstantValue::top();
    }
    if (Src.isBottom()) {
      return ConstantValue::bottom();
    }

    if (Cast->getType()->isIntegerTy() && Src.isIntegerConstant()) {
      const unsigned DestWidth = Cast->getType()->getIntegerBitWidth();
      switch (Cast->getOpcode()) {
      case llvm::Instruction::ZExt:
        return ConstantValue::integer(Src.getInteger().zext(DestWidth));
      case llvm::Instruction::SExt:
        return ConstantValue::integer(Src.getInteger().sext(DestWidth));
      case llvm::Instruction::Trunc:
        return ConstantValue::integer(Src.getInteger().trunc(DestWidth));
      case llvm::Instruction::BitCast:
        if (Src.getInteger().getBitWidth() == DestWidth) {
          return Src;
        }
        return ConstantValue::bottom();
      default:
        return ConstantValue::bottom();
      }
    }

    if (Cast->getOpcode() == llvm::Instruction::BitCast &&
        !Src.isIntegerConstant()) {
      return Src;
    }

    return ConstantValue::bottom();
  }

  ConstantValue evaluateInstruction(const NodeType &Node,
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
      const ConstantValue Cond = constantOf(Select->getCondition(), State);
      if (Cond.isTop()) {
        return ConstantValue::top();
      }
      if (Cond.isIntegerConstant() && Cond.getInteger().getBitWidth() == 1) {
        return Cond.getInteger().isZero()
                   ? constantOf(Select->getFalseValue(), State)
                   : constantOf(Select->getTrueValue(), State);
      }
      return meetConstantValues(constantOf(Select->getTrueValue(), State),
                                constantOf(Select->getFalseValue(), State));
    }

    return ConstantValue::bottom();
  }

  const ProgramRepresentation<MethodType, NodeType> &Program;
};

} // namespace llvmir
} // namespace vasco

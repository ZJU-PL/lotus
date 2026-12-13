#pragma once

#include "Dataflow/VASCO/Core/ProgramRepresentation.h"
#include "Dataflow/VASCO/Solver/BackwardInterProceduralAnalysis.h"
#include "Dataflow/VASCO/Support/LLVMAnalysisTypes.h"

#include <llvm/IR/Argument.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>

#include <cstddef>
#include <set>
#include <utility>

namespace vasco {
namespace llvmir {

/// Lifted set lattice for backward must-dereference analysis.
///
/// - `IsTop == true` represents the universal top element (identity for set
///   intersection, used for uninitialized nodes and unanalysed recursive calls).
/// - `IsTop == false` represents a concrete set of pointer values guaranteed to
///   be dereferenced along every path to exit; the empty set is Bottom.
struct MustDereferenceSet {
  bool IsTop = true;
  std::set<ValueKey> Values;

  static MustDereferenceSet top() { return MustDereferenceSet{}; }

  static MustDereferenceSet empty() {
    MustDereferenceSet Result;
    Result.IsTop = false;
    return Result;
  }

  bool isTop() const noexcept { return IsTop; }
  bool isEmpty() const noexcept { return !IsTop && Values.empty(); }
  std::size_t size() const noexcept { return IsTop ? 0 : Values.size(); }

  std::size_t count(const ValueKey &Key) const {
    return IsTop ? 0 : Values.count(Key);
  }

  bool contains(const llvm::Value *Value) const {
    return !IsTop && Value != nullptr &&
           Values.count(ValueKey::forValue(Value)) != 0;
  }

  bool containsReturnValue() const {
    return !IsTop && Values.count(ValueKey::returnValue()) != 0;
  }

  void insert(const ValueKey &Key) {
    if (!IsTop) {
      Values.insert(Key);
    }
  }

  std::size_t erase(const ValueKey &Key) {
    return IsTop ? 0 : Values.erase(Key);
  }

  std::size_t hash() const noexcept {
    if (IsTop) {
      return 0;
    }
    std::size_t Seed =
        vasco::detail::hashCombine(1u, static_cast<std::size_t>(Values.size()));
    for (const auto &Key : Values) {
      Seed = vasco::detail::hashCombine(Seed, Key.hash());
    }
    return Seed;
  }

  bool operator==(const MustDereferenceSet &Other) const {
    if (IsTop != Other.IsTop) {
      return false;
    }
    if (IsTop) {
      return true;
    }
    return Values == Other.Values;
  }

  bool operator!=(const MustDereferenceSet &Other) const {
    return !(*this == Other);
  }

  bool operator<(const MustDereferenceSet &Other) const {
    if (IsTop != Other.IsTop) {
      return IsTop < Other.IsTop;
    }
    if (IsTop) {
      return false;
    }
    return Values < Other.Values;
  }
};

inline MustDereferenceSet intersectMustDereference(const MustDereferenceSet &LHS,
                                                   const MustDereferenceSet &RHS) {
  if (LHS.isTop()) {
    return RHS;
  }
  if (RHS.isTop()) {
    return LHS;
  }
  MustDereferenceSet Result = MustDereferenceSet::empty();
  auto LIt = LHS.Values.begin();
  auto RIt = RHS.Values.begin();
  auto Hint = Result.Values.end();
  while (LIt != LHS.Values.end() && RIt != RHS.Values.end()) {
    if (*LIt == *RIt) {
      Hint = Result.Values.emplace_hint(Hint, *LIt);
      ++LIt;
      ++RIt;
    } else if (*LIt < *RIt) {
      ++LIt;
    } else {
      ++RIt;
    }
  }
  return Result;
}

inline MustDereferenceSet unionMustDereference(const MustDereferenceSet &LHS,
                                               const MustDereferenceSet &RHS) {
  if (LHS.isTop() || RHS.isTop()) {
    return MustDereferenceSet::top();
  }
  if (LHS.Values.empty()) {
    return RHS;
  }
  if (RHS.Values.empty()) {
    return LHS;
  }
  if (LHS.Values.size() < RHS.Values.size()) {
    MustDereferenceSet Result = RHS;
    auto Hint = Result.Values.begin();
    for (const auto &Key : LHS.Values) {
      Hint = Result.Values.insert(Hint, Key);
    }
    return Result;
  }
  MustDereferenceSet Result = LHS;
  auto Hint = Result.Values.begin();
  for (const auto &Key : RHS.Values) {
    Hint = Result.Values.insert(Hint, Key);
  }
  return Result;
}

/// Backward interprocedural must-dereference (`nonnull` precondition) analysis.
///
/// Computes, at each program point, the set of pointer SSA values guaranteed to
/// be dereferenced before normal exit along every control-flow path. Value
/// contexts naturally distinguish callers that dereference a callee's return
/// value from callers that ignore it.
class MustDereferenceAnalysis
    : public BackwardInterProceduralAnalysis<
          llvm::Function *, llvm::Instruction *, MustDereferenceSet> {
public:
  using MethodType = llvm::Function *;
  using NodeType = llvm::Instruction *;
  using DomainType = MustDereferenceSet;
  using ContextPtr = std::shared_ptr<Context<MethodType, NodeType, DomainType>>;

  explicit MustDereferenceAnalysis(
      const ProgramRepresentation<MethodType, NodeType> &Program)
      : Program(Program) {}

  DomainType boundaryValue(const MethodType &) override {
    return MustDereferenceSet::empty();
  }

  DomainType copy(const DomainType &Src) override { return Src; }

  DomainType meet(const DomainType &LHS, const DomainType &RHS) override {
    return intersectMustDereference(LHS, RHS);
  }

  const ProgramRepresentation<MethodType, NodeType> &
  programRepresentation() const override {
    return Program;
  }

  DomainType topValue() override { return MustDereferenceSet::top(); }

  /// Returns true if `Arg` is guaranteed to be dereferenced across every
  /// analysed value context of its enclosing function.
  bool isArgumentMustDereferenced(const llvm::Argument *Arg) const {
    if (Arg == nullptr || !Arg->getType()->isPointerTy()) {
      return false;
    }
    auto *F = const_cast<llvm::Function *>(Arg->getParent());
    if (F == nullptr) {
      return false;
    }
    const auto &MethodContexts = this->getContexts(F);
    if (MethodContexts.empty()) {
      return false;
    }
    for (const auto &Ctx : MethodContexts) {
      if (!Ctx->getEntryValue().contains(Arg)) {
        return false;
      }
    }
    return true;
  }

  std::set<const llvm::Argument *>
  getMustDereferencedArguments(llvm::Function *Function) const {
    std::set<const llvm::Argument *> Result;
    if (Function == nullptr) {
      return Result;
    }
    for (const auto &Arg : Function->args()) {
      if (isArgumentMustDereferenced(&Arg)) {
        Result.insert(&Arg);
      }
    }
    return Result;
  }

protected:
  DomainType normalFlowFunction(ContextPtr, const NodeType &Node,
                                const DomainType &OutValue) override {
    if (llvm::isa<llvm::UnreachableInst>(Node)) {
      return MustDereferenceSet::empty();
    }
    if (OutValue.isTop()) {
      return MustDereferenceSet::top();
    }

    DomainType InValue = copy(OutValue);

    if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(Node)) {
      if (InValue.erase(ValueKey::returnValue()) != 0) {
        addTrackedPointer(Ret->getReturnValue(), InValue);
      }
      return InValue;
    }

    if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Node)) {
      killDefinition(Load, InValue);
      addTrackedPointer(Load->getPointerOperand(), InValue);
      return InValue;
    }

    if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(Node)) {
      addTrackedPointer(Store->getPointerOperand(), InValue);
      return InValue;
    }

    if (auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(Node)) {
      killDefinition(RMW, InValue);
      addTrackedPointer(RMW->getPointerOperand(), InValue);
      return InValue;
    }

    if (auto *CmpXchg = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(Node)) {
      killDefinition(CmpXchg, InValue);
      addTrackedPointer(CmpXchg->getPointerOperand(), InValue);
      return InValue;
    }

    if (auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(Node)) {
      if (InValue.erase(ValueKey::forValue(GEP)) != 0) {
        if (GEP->isInBounds() || GEP->hasAllZeroIndices()) {
          addTrackedPointer(GEP->getPointerOperand(), InValue);
        }
      }
      return InValue;
    }

    if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(Node)) {
      const bool WasRequired = InValue.erase(ValueKey::forValue(Cast)) != 0;
      if (WasRequired && (llvm::isa<llvm::BitCastInst>(Cast) ||
                          llvm::isa<llvm::AddrSpaceCastInst>(Cast))) {
        addTrackedPointer(Cast->getOperand(0), InValue);
      }
      return InValue;
    }

    if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(Node)) {
      if (InValue.erase(ValueKey::forValue(Select)) != 0) {
        const llvm::Value *T = stripPointerCasts(Select->getTrueValue());
        const llvm::Value *F = stripPointerCasts(Select->getFalseValue());
        if (T != nullptr && T == F) {
          addTrackedPointer(T, InValue);
        }
      }
      return InValue;
    }

    if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(Node)) {
      if (InValue.erase(ValueKey::forValue(Phi)) != 0 &&
          Phi->getNumIncomingValues() > 0) {
        const llvm::Value *Common =
            stripPointerCasts(Phi->getIncomingValue(0));
        for (unsigned I = 1; I < Phi->getNumIncomingValues(); ++I) {
          if (stripPointerCasts(Phi->getIncomingValue(I)) != Common) {
            Common = nullptr;
            break;
          }
        }
        if (Common != nullptr) {
          addTrackedPointer(Common, InValue);
        }
      }
      return InValue;
    }

    killDefinition(Node, InValue);
    return InValue;
  }

  DomainType callEntryFlowFunction(ContextPtr, const MethodType &CalledMethod,
                                   const NodeType &Node,
                                   const DomainType &EntryValue) override {
    if (EntryValue.isTop()) {
      return MustDereferenceSet::top();
    }

    DomainType InValue = MustDereferenceSet::empty();
    auto *Call = llvm::cast<llvm::CallBase>(Node);

    auto *FormalIt = CalledMethod->arg_begin();
    for (unsigned I = 0, E = Call->arg_size();
         I < E && FormalIt != CalledMethod->arg_end(); ++I, ++FormalIt) {
      if (!FormalIt->getType()->isPointerTy()) {
        continue;
      }
      if (EntryValue.count(ValueKey::forValue(&*FormalIt)) != 0) {
        addTrackedPointer(Call->getArgOperand(I), InValue);
      }
    }

    return InValue;
  }

  DomainType callExitFlowFunction(ContextPtr, const MethodType &,
                                  const NodeType &Node,
                                  const DomainType &OutValue) override {
    if (OutValue.isTop()) {
      return MustDereferenceSet::top();
    }

    DomainType ExitValue = MustDereferenceSet::empty();
    if (!Node->getType()->isVoidTy() && Node->getType()->isPointerTy() &&
        OutValue.count(ValueKey::forValue(Node)) != 0) {
      ExitValue.insert(ValueKey::returnValue());
    }
    return ExitValue;
  }

  DomainType callLocalFlowFunction(ContextPtr, const NodeType &Node,
                                   const DomainType &OutValue) override {
    if (OutValue.isTop()) {
      return MustDereferenceSet::top();
    }
    DomainType InValue = copy(OutValue);
    killDefinition(Node, InValue);
    return InValue;
  }

  DomainType unknownCallFlowFunction(ContextPtr, const NodeType &Node,
                                     const DomainType &OutValue) override {
    if (auto *Call = llvm::dyn_cast<llvm::CallBase>(Node)) {
      if (Call->doesNotReturn()) {
        return MustDereferenceSet::empty();
      }
    }
    return callLocalFlowFunction(nullptr, Node, OutValue);
  }

  DomainType combineCallFlow(ContextPtr, const NodeType &,
                             const DomainType &CallFlow,
                             const DomainType &LocalFlow) override {
    return unionMustDereference(CallFlow, LocalFlow);
  }

  bool shouldAnalyzeCall(ContextPtr, const NodeType &,
                         const DomainType &OutValue) const override {
    return !OutValue.isTop();
  }

private:
  static const llvm::Value *stripPointerCasts(const llvm::Value *Value) {
    const llvm::Value *Current = Value;
    while (Current != nullptr) {
      if (auto *BC = llvm::dyn_cast<llvm::BitCastInst>(Current)) {
        Current = BC->getOperand(0);
      } else if (auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastInst>(Current)) {
        Current = ASC->getOperand(0);
      } else {
        break;
      }
    }
    return Current;
  }

  static bool isTrackedPointer(const llvm::Value *Value) {
    return Value != nullptr && Value->getType()->isPointerTy() &&
           (llvm::isa<llvm::Argument>(Value) ||
            llvm::isa<llvm::Instruction>(Value) ||
            llvm::isa<llvm::GlobalVariable>(Value));
  }

  static void addTrackedPointer(const llvm::Value *Value, DomainType &State) {
    if (isTrackedPointer(Value)) {
      State.insert(ValueKey::forValue(Value));
    }
  }

  static void killDefinition(const llvm::Instruction *Inst, DomainType &State) {
    if (!Inst->getType()->isVoidTy()) {
      State.erase(ValueKey::forValue(Inst));
    }
  }

  const ProgramRepresentation<MethodType, NodeType> &Program;
};

} // namespace llvmir
} // namespace vasco

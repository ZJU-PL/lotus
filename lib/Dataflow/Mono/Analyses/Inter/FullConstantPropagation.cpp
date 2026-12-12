#include "Dataflow/Mono/Analyses/Inter/FullConstantPropagation.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "../InternalHelpers.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/InterSolver.h"

#include <algorithm>
#include <memory>

using namespace llvm;

namespace mono {
namespace {

FullConstantValue joinValues(const FullConstantValue &Lhs,
                             const FullConstantValue &Rhs) {
  if (Lhs.Tag == FullConstantTag::Bottom) {
    return Rhs;
  }
  if (Rhs.Tag == FullConstantTag::Bottom) {
    return Lhs;
  }
  if (Lhs.Tag == FullConstantTag::Const && Rhs.Tag == FullConstantTag::Const &&
      Lhs.ConstValue == Rhs.ConstValue) {
    return Lhs;
  }
  return FullConstantValue::top();
}

FullConstantValue resolveValue(const FullConstantPropagationState &In,
                               const Value *V) {
  if (In.Unreachable) {
    return FullConstantValue::bottom();
  }

  if (auto *CI = dyn_cast<ConstantInt>(V)) {
    return FullConstantValue::constant(CI->getSExtValue());
  }

  auto It = In.Values.find(V);
  if (It != In.Values.end()) {
    return It->second;
  }

  return FullConstantValue::top();
}

FullConstantValue evalBinaryOp(unsigned Opcode, const FullConstantValue &Lhs,
                               const FullConstantValue &Rhs) {
  if (Lhs.Tag == FullConstantTag::Bottom ||
      Rhs.Tag == FullConstantTag::Bottom) {
    return FullConstantValue::bottom();
  }
  if (Lhs.Tag != FullConstantTag::Const || Rhs.Tag != FullConstantTag::Const) {
    return FullConstantValue::top();
  }

  auto LV = Lhs.ConstValue;
  auto RV = Rhs.ConstValue;
  switch (Opcode) {
  case Instruction::Add:
    return FullConstantValue::constant(LV + RV);
  case Instruction::Sub:
    return FullConstantValue::constant(LV - RV);
  case Instruction::Mul:
    return FullConstantValue::constant(LV * RV);
  case Instruction::SDiv:
    if (RV == 0) {
      return FullConstantValue::top();
    }
    return FullConstantValue::constant(LV / RV);
  case Instruction::UDiv:
    if (RV == 0) {
      return FullConstantValue::top();
    }
    return FullConstantValue::constant(static_cast<uint64_t>(LV) /
                                       static_cast<uint64_t>(RV));
  case Instruction::SRem:
    if (RV == 0) {
      return FullConstantValue::top();
    }
    return FullConstantValue::constant(LV % RV);
  case Instruction::URem:
    if (RV == 0) {
      return FullConstantValue::top();
    }
    return FullConstantValue::constant(static_cast<uint64_t>(LV) %
                                       static_cast<uint64_t>(RV));
  default:
    return FullConstantValue::top();
  }
}

class InterMonoFullConstantPropagation : public InterMonoProblem<FullConstantPropagationAnalysisTypes> {
public:
  explicit InterMonoFullConstantPropagation(Function *Entry,
                                            lotus::AliasAnalysisWrapper *AA)
      : InterMonoProblem<FullConstantPropagationAnalysisTypes>(std::vector<Function *>{Entry}, AA),
        AA(AA), Memo(AA) {}

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    if (In.Unreachable) {
      return In;
    }

    mono_container_t Out = In;

    if (const auto *Alloca = dyn_cast<AllocaInst>(Inst)) {
      if (Alloca->getAllocatedType()->isIntegerTy()) {
        Out.Values[Alloca] = FullConstantValue::top();
      }
      return Out;
    }

    if (const auto *Store = dyn_cast<StoreInst>(Inst)) {
      if (!Store->getValueOperand()->getType()->isIntegerTy()) {
        return Out;
      }
      auto *Ptr = Store->getPointerOperand();
      Out.Values[Ptr] = resolveValue(In, Store->getValueOperand());
      writeAliases(Ptr, Out.Values[Ptr], Out);
      return Out;
    }

    if (const auto *Load = dyn_cast<LoadInst>(Inst)) {
      auto It = In.Values.find(Load->getPointerOperand());
      if (It != In.Values.end()) {
        Out.Values[Load] = It->second;
      } else {
        Out.Values[Load] = resolveAliasValue(Load->getPointerOperand(), In);
      }
      return Out;
    }

    if (const auto *Op = dyn_cast<BinaryOperator>(Inst)) {
      auto L = resolveValue(In, Op->getOperand(0));
      auto R = resolveValue(In, Op->getOperand(1));
      Out.Values[Op] = evalBinaryOp(Op->getOpcode(), L, R);
      return Out;
    }

    return Out;
  }

  mono_container_t callFlow(Instruction *CallSite, Function *Callee,
                            const mono_container_t &In) override {
    mono_container_t Out;
    if (In.Unreachable) {
      return Out;
    }
    Out.Unreachable = false;

    auto *Call = dyn_cast_or_null<CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr) {
      return Out;
    }

    auto *FormalIt = Callee->arg_begin();
    for (auto &Actual : Call->args()) {
      if (FormalIt == Callee->arg_end()) {
        break;
      }
      if (FormalIt->getType()->isIntegerTy()) {
        Out.Values[&*FormalIt] = resolveValue(In, Actual.get());
      }
      ++FormalIt;
    }

    for (const auto &Entry : In.Values) {
      if (isa<GlobalValue>(Entry.first)) {
        Out.Values.insert(Entry);
      }
    }

    return Out;
  }

  mono_container_t returnFlow(Instruction *CallSite, Function *Callee,
                              Instruction *ExitStmt, Instruction *RetSite,
                              const mono_container_t &In) override {
    (void)Callee;
    (void)RetSite;

    mono_container_t Out;
    if (In.Unreachable) {
      return Out;
    }
    Out.Unreachable = false;

    for (const auto &Entry : In.Values) {
      if (isa<GlobalValue>(Entry.first)) {
        Out.Values.insert(Entry);
      }
    }

    auto *Ret = dyn_cast_or_null<ReturnInst>(ExitStmt);
    auto *Call = dyn_cast_or_null<CallBase>(CallSite);
    if (Ret == nullptr || Call == nullptr) {
      return Out;
    }
    if (Call->getType()->isVoidTy()) {
      return Out;
    }

    auto *RetVal = Ret->getReturnValue();
    if (RetVal == nullptr || !RetVal->getType()->isIntegerTy()) {
      return Out;
    }

    Out.Values[CallSite] = resolveValue(In, RetVal);
    return Out;
  }

  mono_container_t callToRetFlow(Instruction *CallSite, Instruction *RetSite,
                                 ArrayRef<Function *> Callees,
                                 const mono_container_t &In) override {
    (void)RetSite;
    mono_container_t Out = In;
    if (In.Unreachable) {
      return Out;
    }

    auto *Call = dyn_cast_or_null<CallBase>(CallSite);
    if (Call == nullptr) {
      return Out;
    }
    if (Call->getType()->isVoidTy()) {
      return Out;
    }

    if (Callees.empty()) {
      Out.Values[CallSite] = FullConstantValue::top();
      return Out;
    }

    bool AllDefined = true;
    for (auto *Callee : Callees) {
      if (Callee == nullptr || Callee->isDeclaration() || Callee->empty()) {
        AllDefined = false;
        break;
      }
    }
    if (AllDefined) {
      Out.Values[CallSite] = FullConstantValue::bottom();
      return Out;
    }

    Out.Values[CallSite] = FullConstantValue::top();
    return Out;
  }

  std::unordered_map<Instruction *, mono_container_t> initialSeeds() override {
    std::unordered_map<Instruction *, mono_container_t> Seeds;
    Function *F = this->getEntryPoints().empty()
                      ? nullptr
                      : this->getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    mono_container_t Init;
    Init.Unreachable = false;
    Seeds[&F->getEntryBlock().front()] = Init;
    return Seeds;
  }

  std::vector<Function *>
  resolve_indirect_callees(Instruction *CallSite) const override {
    auto Callees = detail::resolveIndirectCalleesWithAA(CallSite, AA);
    if (!Callees.empty()) {
      return Callees;
    }
    return InterMonoProblem<FullConstantPropagationAnalysisTypes>::resolve_indirect_callees(CallSite);
  }

private:
  lotus::AliasAnalysisWrapper *AA;
  mutable detail::AliasMemoizer Memo;

  FullConstantValue resolveAliasValue(const Value *Ptr,
                                      const mono_container_t &In) const {
    if (!Memo.hasAA() || Ptr == nullptr || !Ptr->getType()->isPointerTy()) {
      return FullConstantValue::top();
    }

    bool Found = false;
    FullConstantValue Val = FullConstantValue::top();
    for (const auto &Entry : In.Values) {
      auto *Alias = Entry.first;
      if (Alias == nullptr || !Alias->getType()->isPointerTy()) {
        continue;
      }
      if (Memo.queryCached(Ptr, Alias) == AliasResult::NoAlias) {
        continue;
      }
      if (!Found) {
        Val = Entry.second;
        Found = true;
      } else if (!(Val == Entry.second)) {
        return FullConstantValue::top();
      }
    }
    return Found ? Val : FullConstantValue::top();
  }

  void writeAliases(const Value *Ptr, const FullConstantValue &Val,
                    mono_container_t &Out) const {
    if (Ptr == nullptr || !Ptr->getType()->isPointerTy()) {
      return;
    }
    for (auto &Entry : Out.Values) {
      const Value *Candidate = Entry.first;
      if (Candidate == nullptr || Candidate == Ptr ||
          !Candidate->getType()->isPointerTy()) {
        continue;
      }
      auto Cls = Memo.classifyPair(Ptr, Candidate);
      if (Cls == detail::AliasMemoizer::AliasClass::MustAlias) {
        Entry.second = Val;
      } else if (Cls == detail::AliasMemoizer::AliasClass::MayAlias) {
        Entry.second = joinValues(Entry.second, Val);
      }
    }
  }
};

} // namespace

InterMonoFullConstantPropagationAnalysisResult
runInterMonoFullConstantPropagation(Function *Entry) {
  InterMonoFullConstantPropagationAnalysisResult Result;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Result;
  }

  auto AA = detail::getOrCreateSharedDyckAA(Entry);
  InterMonoFullConstantPropagation Problem(Entry, AA.get());
  InterMonoSolver<FullConstantPropagationAnalysisTypes, kDefaultFullConstantPropagationCallStringLength>
      Solver(Problem);
  Solver.solve();

  Result.Results = Solver.takeResults();
  return Result;
}

} // namespace mono

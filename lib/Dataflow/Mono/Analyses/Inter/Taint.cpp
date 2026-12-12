#include "Dataflow/Mono/Analyses/Inter/Taint.h"

#include "llvm/IR/Instructions.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "../InternalHelpers.h"
#include "Dataflow/Mono/Domains/TaintDomain.h"
#include "Dataflow/Mono/Solver/InterSolver.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <cstdint>
#include <memory>

using namespace llvm;

namespace mono {
namespace {

class InterMonoTaintProblem : public InterMonoProblem<TaintAnalysisTypes> {
public:
  using mono_container_t = typename TaintAnalysisTypes::mono_container_t;

  InterMonoTaintProblem(Function *Entry, const MonoTaintConfig &Config,
                        lotus::AliasAnalysisWrapper *AA)
      : InterMonoProblem<TaintAnalysisTypes>({Entry}, AA), Config(Config),
        AA(AA), Memo(AA) {}

  mono_container_t normalFlow(Instruction *Inst,
                              const mono_container_t &In) override {
    if (auto *Call = dyn_cast<CallBase>(Inst)) {
      return applyCallSite(Call, resolveCallTargets(Call), In);
    }
    return applyInstructionFlow(Inst, In);
  }

  mono_container_t callFlow(Instruction *CallSite, Function *Callee,
                            const mono_container_t &In) override {
    mono_container_t Out;
    if (Callee == nullptr) {
      return Out;
    }

    auto *Call = dyn_cast<CallBase>(CallSite);
    if (Call == nullptr) {
      return Out;
    }

    auto *ArgIt = Callee->arg_begin();
    for (auto &Arg : Call->args()) {
      if (ArgIt == Callee->arg_end()) {
        break;
      }
      if (In.count(Arg.get())) {
        Out.insert(&*ArgIt);
      }
      ++ArgIt;
    }

    for (auto *Val : In) {
      if (isa<GlobalValue>(Val)) {
        Out.insert(Val);
      }
    }

    return Out;
  }

  mono_container_t returnFlow(Instruction *CallSite, Function *Callee,
                              Instruction *ExitStmt, Instruction *RetSite,
                              const mono_container_t &In) override {
    (void)RetSite;

    mono_container_t Out;
    for (auto *Val : In) {
      if (isa<GlobalValue>(Val)) {
        Out.insert(Val);
      }
    }

    auto *Ret = dyn_cast<ReturnInst>(ExitStmt);
    if (Ret != nullptr && CallSite != nullptr) {
      if (auto *RetVal = Ret->getReturnValue()) {
        if (In.count(RetVal) && !CallSite->getType()->isVoidTy()) {
          Out.insert(CallSite);
        }
      }
    }

    auto *Call = dyn_cast_or_null<CallBase>(CallSite);
    if (Call != nullptr && Callee != nullptr) {
      unsigned Index = 0;
      for (auto &Arg : Callee->args()) {
        if (Index >= Call->arg_size()) {
          break;
        }
        if (Arg.getType()->isPointerTy() && In.count(&Arg)) {
          taintAliases(Call->getArgOperand(Index), Out);
        }
        ++Index;
      }
    }

    return Out;
  }

  mono_container_t callToRetFlow(Instruction *CallSite, Instruction *RetSite,
                                 ArrayRef<Function *> Callees,
                                 const mono_container_t &In) override {
    (void)CallSite;
    (void)RetSite;
    (void)Callees;

    // Call-specific gen/kill effects are modeled in normalFlow() so the
    // call-to-return edge only needs to forward the already computed OUT set.
    return In;
  }

  std::unordered_map<Instruction *, mono_container_t> initialSeeds() override {
    std::unordered_map<Instruction *, mono_container_t> Seeds;
    auto *F = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (F == nullptr || F->empty()) {
      return Seeds;
    }
    auto &EntryFacts = Seeds[&F->getEntryBlock().front()];
    if (Config.SeedEntryArguments) {
      for (auto &Arg : F->args()) {
        EntryFacts.insert(&Arg);
      }
    }
    return Seeds;
  }

  std::vector<Function *>
  resolve_indirect_callees(Instruction *CallSite) const override {
    auto Callees = detail::resolveIndirectCalleesWithAA(CallSite, AA);
    if (!Callees.empty()) {
      return Callees;
    }
    return InterMonoProblem<TaintAnalysisTypes>::resolve_indirect_callees(
        CallSite);
  }

  const InterMonoTaintReport &getReport() const { return Report; }

private:
  enum FunctionFlags : uint8_t {
    FF_None = 0,
    FF_Source = 1 << 0,
    FF_Sink = 1 << 1,
    FF_Sanitizer = 1 << 2,
  };

  uint8_t getFunctionFlags(const Function *F) const {
    if (F == nullptr) {
      return FF_None;
    }
    auto It = FunctionFlagsCache.find(F);
    if (It != FunctionFlagsCache.end()) {
      return It->second;
    }
    uint8_t Flags = FF_None;
    const std::string Name = F->getName().str();
    if (Config.SourceFunctions.count(Name) > 0) {
      Flags |= FF_Source;
    }
    if (Config.SinkFunctions.count(Name) > 0) {
      Flags |= FF_Sink;
    }
    if (Config.SanitizerFunctions.count(Name) > 0) {
      Flags |= FF_Sanitizer;
    }
    FunctionFlagsCache.try_emplace(F, Flags);
    return Flags;
  }

  bool isTaintedValue(const Value *V, const mono_container_t &In) const {
    if (V == nullptr || In.empty()) {
      return false;
    }
    if (In.count(const_cast<Value *>(V))) {
      return true;
    }
    if (!V->getType()->isPointerTy()) {
      return false;
    }
    const bool HaveAA = Memo.hasAA();
    for (auto *Candidate : In) {
      if (Candidate == nullptr || !Candidate->getType()->isPointerTy()) {
        continue;
      }
      if (!HaveAA) {
        return true;
      }
      if (Memo.classifyPair(V, Candidate) !=
          detail::AliasMemoizer::AliasClass::NoAlias) {
        return true;
      }
    }
    return false;
  }

  void taintAliases(Value *Ptr, mono_container_t &Out) const {
    // classifyAliases(Ptr, Out) only adds Ptr itself plus candidates already
    // present in Out; inserting elements already in Out is a no-op.
    if (Ptr != nullptr && Ptr->getType()->isPointerTy()) {
      Out.insert(Ptr);
    }
  }

  void untaintMustAliases(Value *Ptr, mono_container_t &Out) const {
    if (Ptr == nullptr || !Ptr->getType()->isPointerTy() || Out.empty()) {
      return;
    }
    for (auto It = Out.begin(); It != Out.end();) {
      Value *Cand = *It;
      if (Cand != nullptr && Cand->getType()->isPointerTy() &&
          Memo.classifyPair(Ptr, Cand) ==
              detail::AliasMemoizer::AliasClass::MustAlias) {
        It = Out.erase(It);
      } else {
        ++It;
      }
    }
  }

  bool isSourceFunction(const Function *F) const {
    return (getFunctionFlags(F) & FF_Source) != 0;
  }

  bool isSinkFunction(const Function *F) const {
    return (getFunctionFlags(F) & FF_Sink) != 0;
  }

  bool isSanitizerFunction(const Function *F) const {
    return (getFunctionFlags(F) & FF_Sanitizer) != 0;
  }

  llvm::ArrayRef<Function *> resolveCallTargets(CallBase *Call) const {
    if (Call == nullptr) {
      return {};
    }
    auto It = CallTargetsCache.find(Call);
    if (It != CallTargetsCache.end()) {
      return It->second;
    }
    auto &Cached = CallTargetsCache[Call];
    if (auto *Direct = Call->getCalledFunction()) {
      Cached.push_back(Direct);
    } else {
      auto Resolved = resolve_indirect_callees(Call);
      Cached.append(Resolved.begin(), Resolved.end());
    }
    return Cached;
  }

  void recordSinkLeak(CallBase *Call, ArrayRef<Function *> Callees,
                      const mono_container_t &In) {
    if (Call == nullptr || !std::any_of(Callees.begin(), Callees.end(),
                                        [this](const Function *Callee) {
                                          return isSinkFunction(Callee);
                                        })) {
      return;
    }
    for (auto &Arg : Call->args()) {
      if (isTaintedValue(Arg.get(), In)) {
        Report.Leaks[Call].insert(Arg.get());
      }
    }
  }

  mono_container_t applyInstructionFlow(Instruction *Inst,
                                        const mono_container_t &In) {
    mono_container_t Out = In;

    if (auto *Store = dyn_cast<StoreInst>(Inst)) {
      if (isTaintedValue(Store->getValueOperand(), In)) {
        taintAliases(Store->getPointerOperand(), Out);
      } else if (isTaintedValue(Store->getPointerOperand(), In)) {
        // Strong update: clear only must-aliases. May-aliases are weak updates.
        untaintMustAliases(Store->getPointerOperand(), Out);
      }
      return Out;
    }

    if (auto *Load = dyn_cast<LoadInst>(Inst)) {
      if (isTaintedValue(Load->getPointerOperand(), In)) {
        Out.insert(Load);
      }
      return Out;
    }

    if (!Inst->getType()->isVoidTy()) {
      for (auto &Op : Inst->operands()) {
        if (isTaintedValue(Op.get(), In)) {
          Out.insert(Inst);
          break;
        }
      }
    }

    return Out;
  }

  void sanitizeCallResult(CallBase *Call, mono_container_t &Out) const {
    if (Call == nullptr || Call->getType()->isVoidTy()) {
      return;
    }
    Out.erase(Call);
  }

  mono_container_t applyCallSite(CallBase *Call, ArrayRef<Function *> Callees,
                                 const mono_container_t &In) {
    mono_container_t Out = applyInstructionFlow(Call, In);

    recordSinkLeak(Call, Callees, In);

    if (std::any_of(Callees.begin(), Callees.end(),
                    [this](const Function *Callee) {
                      return isSourceFunction(Callee);
                    })) {
      if (!Call->getType()->isVoidTy()) {
        Out.insert(Call);
      }
      if (Config.TaintPointerArgsFromSources) {
        for (auto &Arg : Call->args()) {
          if (Arg->getType()->isPointerTy()) {
            taintAliases(Arg.get(), Out);
          }
        }
      }
    }

    if (!Callees.empty() && std::all_of(Callees.begin(), Callees.end(),
                                        [this](const Function *Callee) {
                                          return isSanitizerFunction(Callee);
                                        })) {
      sanitizeCallResult(Call, Out);
    }

    return Out;
  }

  const MonoTaintConfig &Config;
  InterMonoTaintReport Report;
  lotus::AliasAnalysisWrapper *AA;
  mutable detail::AliasMemoizer Memo;
  mutable llvm::DenseMap<const Function *, uint8_t> FunctionFlagsCache;
  mutable llvm::DenseMap<const CallBase *, llvm::SmallVector<Function *, 2>>
      CallTargetsCache;
};

} // namespace

InterMonoTaintAnalysisResult
runInterMonoTaint(Function *Entry, const MonoTaintConfig &Config) {
  InterMonoTaintAnalysisResult Result;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Result;
  }

  auto AA = detail::getOrCreateSharedDyckAA(Entry);
  InterMonoTaintProblem Problem(Entry, Config, AA.get());
  InterMonoSolver<TaintAnalysisTypes, kDefaultTaintCallStringLength> Solver(
      Problem);
  Solver.solve();

  Result.Results = Solver.takeResults();
  Result.Report = Problem.getReport();
  return Result;
}

} // namespace mono

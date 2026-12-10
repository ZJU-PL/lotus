#include "Dataflow/APA/Analyses/Inter/NonNull.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/AssumeBundleQueries.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <limits>
#include <memory>

namespace elimination {
namespace detail {

struct InterNonNullAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = NonNullFact;
  using transfer_t = NonNullEdgeTransfer;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = NonNullDomain;
};

static NonNullDomain makeDomain(llvm::Function *Entry) {
  NonNullFact Universe;
  auto *M = Entry != nullptr ? Entry->getParent() : nullptr;
  if (M == nullptr)
    return NonNullDomain(Universe);
  for (auto &F : *M) {
    for (auto &Arg : F.args()) {
      if (Arg.getType()->isPointerTy())
        Universe.internIndex(&Arg);
    }
    for (auto &BB : F) {
      for (auto &I : BB) {
        if (I.getType()->isPointerTy())
          Universe.internIndex(&I);
        for (auto &Op : I.operands()) {
          if (Op->getType()->isPointerTy())
            Universe.internIndex(Op.get());
        }
      }
    }
  }
  return NonNullDomain(Universe);
}

static bool allCalleesDefined(const std::vector<llvm::Function *> &Callees) {
  if (Callees.empty())
    return false;
  for (auto *Callee : Callees) {
    if (Callee == nullptr || Callee->isDeclaration() || Callee->empty())
      return false;
  }
  return true;
}

class InterNonNullProblem final
    : public LLVMInterEliminationProblem<InterNonNullAnalysisTypes> {
public:
  InterNonNullProblem(llvm::Function *Entry, llvm::AssumptionCache *AC,
                      llvm::DominatorTree *DT,
                      const dataflow::controlflow::InterCFG *ICF)
      : LLVMInterEliminationProblem<InterNonNullAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF, makeDomain(Entry)),
        Entry(Entry), AC(AC), DT(DT),
        DL(Entry != nullptr ? &Entry->getParent()->getDataLayout() : nullptr) {
    buildTransferCache(Entry != nullptr ? Entry->getParent() : nullptr);
  }

  InterNonNullResult solve(const EliminationOptions &Options) {
    const auto PrefixMode = Options.Method == EliminationMethod::StateElimination
                                ? Options.NonNullPrefixMode
                                : ContextPrefixEvaluation::Generic;
    const bool SharePlans =
        Options.ShareNonNullProcedurePlans &&
        PrefixMode == ContextPrefixEvaluation::Local &&
        Options.Ordering == OrderingPolicy::HybridNoStar &&
        Options.Order.UseSparseElimination && !Options.EnableEAN &&
        !Options.EnableGreedy && !Options.Order.IsStarResultCached &&
        !Options.Order.RecordTrace && !Options.MeasurePeakNodes &&
        !Options.Order.MeasureLiveNodes;
    InterEliminationSolver<InterNonNullAnalysisTypes,
                           kDefaultInterElimNonNullCallStringLength>
        Solver(*this, Options, PrefixMode, SharePlans);
    auto Status = Solver.solve();
    InterNonNullResult Out;
    if (const auto *Result = Solver.getResults())
      Out = *Result;
    Out.setSolveStatus(Status);
    return Out;
  }

  transfer_t edgeTransfer(n_t Src, n_t Dst) const override {
    return {Src, Dst};
  }

  n_t transferNode(const transfer_t &Transfer) const override {
    return Transfer.Src;
  }

  n_t transferSuccessor(const transfer_t &Transfer) const override {
    return Transfer.Dst;
  }

  fact_t applyTransfer(const transfer_t &Transfer,
                       const fact_t &In) const override {
    if (Transfer.Src == nullptr)
      return In;
    auto It = Transfers.find(Transfer.Src);
    if (It == Transfers.end())
      return In;

    const auto &Compiled = It->second;
    const auto DomainU = this->getAbstractDomain().universe();
    if (In.universe() != DomainU) {
      if (!In.empty()) {
        fact_t Normalized(DomainU);
        Normalized.insert(In.begin(), In.end());
        return applyTransfer(Transfer, Normalized);
      }
      return applyTransfer(Transfer, fact_t(DomainU));
    }

    const auto *Dst = Transfer.Dst;
    bool AddBranch = false;
    if (Compiled.BranchPtrIdx != kInvalidIdx) {
      const bool TrueEdge =
          Compiled.BranchTrueBB == (Dst != nullptr ? Dst->getParent() : nullptr);
      AddBranch = (TrueEdge == Compiled.BranchOnTrueBB) &&
                  !In.testIndex(Compiled.BranchPtrIdx);
    }

    bool AddDep = false;
    switch (Compiled.Kind) {
    case CompiledTransfer::DepKind::None:
      break;
    case CompiledTransfer::DepKind::CastOrGEP:
      AddDep =
          In.testIndex(Compiled.Op0Idx) && !In.testIndex(Compiled.DefIdx);
      break;
    case CompiledTransfer::DepKind::Select:
      AddDep = In.testIndex(Compiled.Op0Idx) &&
               In.testIndex(Compiled.Op1Idx) &&
               !In.testIndex(Compiled.DefIdx);
      break;
    case CompiledTransfer::DepKind::Phi:
      if (!In.testIndex(Compiled.DefIdx)) {
        bool AllNonNull = true;
        for (const auto Idx : Compiled.PhiOps) {
          if (!In.testIndex(Idx)) {
            AllNonNull = false;
            break;
          }
        }
        AddDep = AllNonNull;
      }
      break;
    }

    const bool HasStatic = !Compiled.StaticFacts.empty();
    if (!HasStatic && !AddBranch && !AddDep)
      return In;

    fact_t Out = In;
    if (HasStatic)
      Out.unionWith(Compiled.StaticFacts);
    if (AddBranch)
      Out.setIndex(Compiled.BranchPtrIdx);
    if (AddDep)
      Out.setIndex(Compiled.DefIdx);
    return Out;
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    return applyTransfer({Inst, nullptr}, In);
  }

  fact_t callFlow(n_t CallSite, f_t Callee, const fact_t &In) override {
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr)
      return In;

    fact_t Out = In;
    llvm_inter::forEachActualFormalPair(
        Call, Callee,
        [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned Index) {
          if (!Formal->getType()->isPointerTy())
            return;
          if (In.count(Actual) ||
              Callee->hasParamAttribute(Index, llvm::Attribute::NonNull) ||
              Callee->hasParamAttribute(Index,
                                        llvm::Attribute::Dereferenceable)) {
            Out.insert(Formal);
          }
        });
    return Out;
  }

  fact_t returnFlow(n_t CallSite, f_t, n_t ExitStmt, n_t,
                    const fact_t &In) override {
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    if (llvm_inter::hasConcreteReturnValue(Call, Ret) &&
        In.count(Ret->getReturnValue())) {
      fact_t Out = In;
      Out.insert(CallSite);
      return Out;
    }
    return In;
  }

  fact_t returnFlowWithCallerFact(n_t CallSite, f_t, n_t ExitStmt, n_t,
                                  const fact_t &CalleeExit,
                                  const fact_t &CallerFact) override {
    fact_t Out = fact_t::joinUnion(CallerFact, CalleeExit);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    if (llvm_inter::hasConcreteReturnValue(Call, Ret) &&
        CalleeExit.count(Ret->getReturnValue())) {
      Out.insert(CallSite);
    }
    return Out;
  }

  fact_t callToRetFlow(n_t CallSite, n_t RetSite,
                       const std::vector<f_t> &Callees,
                       const fact_t &In) override {
    if (allCalleesDefined(Callees))
      return this->bottom();
    return applyTransfer({CallSite, RetSite}, In);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry == nullptr || Entry->empty())
      return Seeds;
    auto Initial = this->getAbstractDomain().empty();
    for (auto &Arg : Entry->args()) {
      if (Arg.getType()->isPointerTy() && Arg.hasNonNullAttr())
        Initial.insert(&Arg);
    }
    Seeds[&Entry->getEntryBlock().front()] = std::move(Initial);
    return Seeds;
  }

private:
  static constexpr std::size_t kInvalidIdx =
      (std::numeric_limits<std::size_t>::max)();

  struct CompiledTransfer {
    enum class DepKind : std::uint8_t { None, CastOrGEP, Select, Phi };

    fact_t StaticFacts;
    llvm::BasicBlock *BranchTrueBB = nullptr;
    std::size_t BranchPtrIdx = kInvalidIdx;
    bool BranchOnTrueBB = false;
    DepKind Kind = DepKind::None;
    std::size_t DefIdx = kInvalidIdx;
    std::size_t Op0Idx = kInvalidIdx;
    std::size_t Op1Idx = kInvalidIdx;
    llvm::SmallVector<std::size_t, 4> PhiOps;
  };

  llvm::Function *Entry = nullptr;
  llvm::AssumptionCache *AC = nullptr;
  llvm::DominatorTree *DT = nullptr;
  const llvm::DataLayout *DL = nullptr;
  llvm::DenseMap<n_t, CompiledTransfer> Transfers;

  static const llvm::Value *getNullCheckedPointer(const llvm::ICmpInst *Cmp) {
    if (Cmp == nullptr || !Cmp->isEquality())
      return nullptr;
    if (llvm::isa<llvm::ConstantPointerNull>(Cmp->getOperand(0)))
      return Cmp->getOperand(1);
    if (llvm::isa<llvm::ConstantPointerNull>(Cmp->getOperand(1)))
      return Cmp->getOperand(0);
    return nullptr;
  }

  bool isKnownNonNull(const llvm::Value *V,
                      const llvm::Instruction *Ctx) const {
    if (V == nullptr || !V->getType()->isPointerTy() || DL == nullptr)
      return false;
    const bool IsEntryFunction = Ctx != nullptr && Ctx->getFunction() == Entry;
    return llvm::isKnownNonZero(V, *DL, 0, IsEntryFunction ? AC : nullptr, Ctx,
                                IsEntryFunction ? DT : nullptr);
  }

  void addInstructionFacts(n_t Inst, fact_t &Out) const {
    if (Inst == nullptr)
      return;
    if (llvm::isa<llvm::AllocaInst>(Inst) || isKnownNonNull(Inst, Inst))
      Out.insert(Inst);
    if (auto *Call = llvm::dyn_cast<llvm::CallBase>(Inst)) {
      if (Call->getType()->isPointerTy() &&
          (Call->hasRetAttr(llvm::Attribute::NonNull) ||
           Call->hasRetAttr(llvm::Attribute::Dereferenceable))) {
        Out.insert(Call);
      }
      auto *Callee = Call->getCalledFunction();
      if (Callee != nullptr) {
        unsigned Index = 0;
        for (auto &Arg : Call->args()) {
          if (Arg->getType()->isPointerTy() &&
              (Callee->hasParamAttribute(Index, llvm::Attribute::NonNull) ||
               Callee->hasParamAttribute(Index,
                                         llvm::Attribute::Dereferenceable))) {
            Out.insert(Arg.get());
          }
          ++Index;
        }
      }
      if (Call->getIntrinsicID() == llvm::Intrinsic::assume &&
          !Call->arg_empty()) {
        auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(Call->getArgOperand(0));
        auto *Ptr = getNullCheckedPointer(Cmp);
        if (Ptr != nullptr && Cmp->getPredicate() == llvm::ICmpInst::ICMP_NE)
          Out.insert(Ptr);
      }
    }
  }

  void buildTransferCache(llvm::Module *M) {
    if (M == nullptr)
      return;
    const auto Empty = this->getAbstractDomain().empty();
    for (auto &F : *M) {
      for (auto &BB : F) {
        for (auto &I : BB) {
          CompiledTransfer Entry;
          Entry.StaticFacts = Empty;
          addInstructionFacts(&I, Entry.StaticFacts);

          if (auto *Branch = llvm::dyn_cast<llvm::BranchInst>(&I)) {
            if (Branch->isConditional()) {
              if (auto *Cmp =
                      llvm::dyn_cast<llvm::ICmpInst>(Branch->getCondition())) {
                if (auto *Ptr = getNullCheckedPointer(Cmp)) {
                  const std::size_t Idx = Entry.StaticFacts.findIndex(Ptr);
                  if (Idx != fact_t::Universe::npos) {
                    Entry.BranchTrueBB = Branch->getSuccessor(0);
                    Entry.BranchPtrIdx = Idx;
                    Entry.BranchOnTrueBB =
                        Cmp->getPredicate() == llvm::ICmpInst::ICMP_NE;
                  }
                }
              }
            }
          }

          if (I.getType()->isPointerTy()) {
            const std::size_t DefIdx = Entry.StaticFacts.findIndex(&I);
            if (DefIdx != fact_t::Universe::npos) {
              if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
                const std::size_t Op0Idx =
                    Entry.StaticFacts.findIndex(Cast->getOperand(0));
                if (Op0Idx != fact_t::Universe::npos) {
                  Entry.Kind = CompiledTransfer::DepKind::CastOrGEP;
                  Entry.DefIdx = DefIdx;
                  Entry.Op0Idx = Op0Idx;
                }
              } else if (auto *GEP =
                             llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
                const std::size_t Op0Idx =
                    Entry.StaticFacts.findIndex(GEP->getPointerOperand());
                if (Op0Idx != fact_t::Universe::npos) {
                  Entry.Kind = CompiledTransfer::DepKind::CastOrGEP;
                  Entry.DefIdx = DefIdx;
                  Entry.Op0Idx = Op0Idx;
                }
              } else if (auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
                const std::size_t Op0Idx =
                    Entry.StaticFacts.findIndex(Select->getTrueValue());
                const std::size_t Op1Idx =
                    Entry.StaticFacts.findIndex(Select->getFalseValue());
                if (Op0Idx != fact_t::Universe::npos &&
                    Op1Idx != fact_t::Universe::npos) {
                  Entry.Kind = CompiledTransfer::DepKind::Select;
                  Entry.DefIdx = DefIdx;
                  Entry.Op0Idx = Op0Idx;
                  Entry.Op1Idx = Op1Idx;
                }
              } else if (auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
                if (Phi->getNumIncomingValues() > 0) {
                  bool AllInUniverse = true;
                  Entry.PhiOps.reserve(Phi->getNumIncomingValues());
                  for (auto &Incoming : Phi->incoming_values()) {
                    const std::size_t OpIdx =
                        Entry.StaticFacts.findIndex(Incoming.get());
                    if (OpIdx == fact_t::Universe::npos) {
                      AllInUniverse = false;
                      Entry.PhiOps.clear();
                      break;
                    }
                    Entry.PhiOps.push_back(OpIdx);
                  }
                  if (AllInUniverse) {
                    Entry.Kind = CompiledTransfer::DepKind::Phi;
                    Entry.DefIdx = DefIdx;
                  }
                }
              }
            }
          }

          if (!Entry.StaticFacts.empty() ||
              Entry.BranchPtrIdx != kInvalidIdx ||
              Entry.Kind != CompiledTransfer::DepKind::None) {
            Transfers.try_emplace(&I, std::move(Entry));
          }
        }
      }
    }
  }
};

} // namespace detail

InterNonNullResult
runInterElimNonNull(llvm::Function *Entry, llvm::AssumptionCache *AC,
                    llvm::DominatorTree *DT,
                    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  if (Entry == nullptr || Entry->isDeclaration())
    return {};
  if (ICF != nullptr)
    Options.ShareNonNullProcedurePlans = false;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = std::make_unique<dataflow::controlflow::LLVMInterCFG>(
        Entry->getParent());
    ICF = OwnedICF.get();
  }
  detail::InterNonNullProblem Problem(Entry, AC, DT, ICF);
  return Problem.solve(Options);
}

InterNonNullResult
runInterSummaryElimNonNull(llvm::Function *Entry, llvm::AssumptionCache *AC,
                           llvm::DominatorTree *DT,
                           const dataflow::controlflow::InterCFG *ICF,
                           PathSummaryEquationOptions Options) {
  InterNonNullResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = std::make_unique<dataflow::controlflow::LLVMInterCFG>(
        Entry->getParent());
    ICF = OwnedICF.get();
  }
  detail::InterNonNullProblem Problem(Entry, AC, DT, ICF);
  ForwardInterSummarySolver<detail::InterNonNullAnalysisTypes,
                            kDefaultInterElimNonNullCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination

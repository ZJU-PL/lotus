/*
 *
 * Author: rainoftime
 */
#include "Dataflow/APA/Analyses/Inter/AffineEqualities.h"

#include "Dataflow/APA/Domains/AffineTransfer.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ContextSolver.h"

#include <algorithm>
#include <optional>
#include <unordered_set>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>

namespace elimination {

namespace {

using D = AffineRelationDomain;
using Relation = D::value_type;

struct AffineInterAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = Relation;
  struct transfer_t {
    llvm::Instruction *inst = nullptr;
    llvm::Instruction *succ = nullptr;
  };
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = AffineRelationDomain;
};

constexpr unsigned kDefaultInterAffineEqualitiesCallStringLength = 2;

class InterAffineEqualitiesProblem
    : public LLVMInterEliminationProblem<AffineInterAnalysisTypes>,
      private AffineTransferBuilder {
public:
  using transfer_t = typename AffineInterAnalysisTypes::transfer_t;

  explicit InterAffineEqualitiesProblem(
      llvm::Module &M, InterAffineVocabularyMode VocabularyMode,
      std::size_t MaxTrackedValues,
      const dataflow::controlflow::InterCFG *ICF = nullptr)
      : LLVMInterEliminationProblem<AffineInterAnalysisTypes>(
            findEntryPoints(M, ICF), ICF),
        VocabularyMode(VocabularyMode), MaxTrackedValues(MaxTrackedValues) {
    buildVocabulary(M, ICF);
    D::configure(&Vocabulary);
  }

  transfer_t edgeTransfer(n_t Src, n_t Dst) const override {
    return transfer_t{Src, Dst};
  }

  fact_t applyTransfer(const transfer_t &T, const fact_t &In) const override {
    if (T.inst == nullptr)
      return In;

    const auto Key = std::make_pair(T.inst, T.succ);
    if (NoOpEdges.contains(Key))
      return In;
    if (auto Found = EdgeTransferCache.find(Key);
        Found != EdgeTransferCache.end()) {
      return D::extend(Found->second, In);
    }

    Relation Composed = D::identity();
    bool HasTransfer = false;
    auto ComposeStep = [&](const Relation &Step) {
      if (!HasTransfer) {
        Composed = Step;
        HasTransfer = true;
      } else {
        Composed = D::extend(Step, Composed);
      }
    };

    if (!llvm::isa<llvm::PHINode>(T.inst) && instructionHasEffect(*T.inst))
      ComposeStep(instructionTransfer(*T.inst));

    if (auto *Succ = T.succ; Succ != nullptr && edgeHasCondition(*T.inst))
      ComposeStep(edgeTransferRelation(*T.inst, *Succ));
    if (auto *Succ = T.succ; Succ != nullptr && edgeEntersPhi(*T.inst, *Succ))
      ComposeStep(phiTransferForEdge(*T.inst, *Succ));

    if (!HasTransfer || Composed.identity) {
      if (NoOpEdges.size() < 65536)
        NoOpEdges.insert(Key);
      return In;
    }

    fact_t Out = D::extend(Composed, In);
    if (EdgeTransferCache.size() >= 256)
      EdgeTransferCache.clear();
    EdgeTransferCache.try_emplace(Key, std::move(Composed));
    return Out;
  }

  n_t transferNode(const transfer_t &T) const override { return T.inst; }
  n_t transferSuccessor(const transfer_t &T) const override { return T.succ; }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    return applyTransfer(edgeTransfer(Inst, n_t{}), In);
  }

  fact_t callFlow(n_t CallSite, f_t Callee, const fact_t &In) override {
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr)
      return D::zero();
    const auto Key = std::make_pair(Call, Callee);
    auto It = CallEntryCache.find(Key);
    if (It == CallEntryCache.end()) {
      if (CallEntryCache.size() >= 256)
        CallEntryCache.clear();
      It = CallEntryCache
               .try_emplace(Key, callEntryTransfer(*Call, *Callee))
               .first;
    }
    return D::project(D::extend(It->second, In));
  }

  fact_t returnFlow(n_t CallSite, f_t Callee, n_t ExitStmt, n_t RetSite,
                    const fact_t &In) override {
    return returnFlowWithCallerFact(CallSite, Callee, ExitStmt, RetSite, In,
                                    D::identity());
  }

  fact_t returnFlowWithCallerFact(n_t CallSite, f_t Callee, n_t ExitStmt,
                                  n_t RetSite, const fact_t &CalleeExit,
                                  const fact_t &CallerFact) override {
    (void)RetSite;
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr || ExitStmt == nullptr)
      return CallerFact;

    const auto Key = std::make_pair(Call, ExitStmt);
    auto It = CallReturnCache.find(Key);
    if (It == CallReturnCache.end()) {
      if (CallReturnCache.size() >= 256)
        CallReturnCache.clear();
      It = CallReturnCache
               .try_emplace(Key, callReturnTransfer(*Call, *Callee, ExitStmt))
               .first;
    }
    Relation returned = D::extend(It->second, CalleeExit);
    auto LocalIt = FunctionLocals.find(Call->getFunction());
    const std::vector<const llvm::Value *> &locals =
        LocalIt != FunctionLocals.end() ? LocalIt->second : EmptyLocals;
    return D::mergePreservingLocals(CallerFact, returned, locals);
  }

  fact_t callToRetFlow(n_t CallSite, n_t RetSite,
                       const std::vector<f_t> &Callees,
                       const fact_t &In) override {
    (void)RetSite;
    (void)Callees;
    if (CallSite == nullptr)
      return In;
    auto *Call = llvm::dyn_cast<llvm::CallBase>(CallSite);
    if (Call == nullptr || Call->getType()->isVoidTy() ||
        !D::isTrackedValue(Call))
      return In;
    auto It = ForgetCache.find(Call);
    if (It == ForgetCache.end()) {
      if (ForgetCache.size() >= 256)
        ForgetCache.clear();
      It = ForgetCache.try_emplace(Call, D::makeForget(Call)).first;
    }
    return D::extend(It->second, In);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    for (auto *Entry : getEntryPoints()) {
      if (Entry == nullptr || Entry->empty())
        continue;
      Seeds[&*Entry->getEntryBlock().begin()] = D::identity();
    }
    return Seeds;
  }

  std::size_t vocabularySize() const { return Vocabulary.values.size(); }

private:
  AffineRelationVocabulary Vocabulary;
  std::unordered_map<const llvm::Function *, std::vector<const llvm::Value *>>
      FunctionLocals;
  std::vector<const llvm::Value *> EmptyLocals;
  InterAffineVocabularyMode VocabularyMode;
  std::size_t MaxTrackedValues = 0;
  mutable llvm::DenseSet<std::pair<n_t, n_t>> NoOpEdges;
  mutable llvm::DenseMap<std::pair<n_t, n_t>, Relation> EdgeTransferCache;
  mutable llvm::DenseMap<std::pair<const llvm::CallBase *, const llvm::Function *>,
                         Relation>
      CallEntryCache;
  mutable llvm::DenseMap<std::pair<const llvm::CallBase *, const llvm::Instruction *>,
                         Relation>
      CallReturnCache;
  mutable llvm::DenseMap<const llvm::Value *, Relation> ForgetCache;

  static std::vector<llvm::Function *>
  findEntryPoints(llvm::Module &M, const dataflow::controlflow::InterCFG *ICF) {
    std::vector<llvm::Function *> Entries;
    if (auto *Main = M.getFunction("main"); Main != nullptr && !Main->empty())
      Entries.push_back(Main);
    if (Entries.empty()) {
      std::unordered_set<const llvm::Function *> Called;
      for (auto &F : M) {
        if (F.isDeclaration())
          continue;
        for (auto &BB : F) {
          for (auto &I : BB) {
            if (!llvm::isa<llvm::CallBase>(&I))
              continue;
            if (ICF != nullptr) {
              for (auto *Callee : ICF->getCalleesOfCallAt(&I)) {
                if (Callee != nullptr && !Callee->isDeclaration())
                  Called.insert(Callee);
              }
            } else if (auto *Callee =
                           llvm::cast<llvm::CallBase>(&I)->getCalledFunction()) {
              if (!Callee->isDeclaration())
                Called.insert(Callee);
            }
          }
        }
      }
      for (auto &F : M) {
        if (!F.isDeclaration() && !Called.count(&F)) {
          Entries.push_back(&F);
        }
      }
    }
    if (Entries.empty()) {
      for (auto &F : M) {
        if (!F.isDeclaration())
          Entries.push_back(&F);
      }
    }
    return Entries;
  }

  void buildVocabulary(llvm::Module &M,
                       const dataflow::controlflow::InterCFG *ICF) {
    std::unordered_set<const llvm::Function *> Reachable;
    const auto EntryPoints = findEntryPoints(M, ICF);
    std::unordered_set<const llvm::Function *> EntryFunctions(
        EntryPoints.begin(), EntryPoints.end());
    std::vector<llvm::Function *> Worklist = EntryPoints;
    while (!Worklist.empty()) {
      auto *F = Worklist.back();
      Worklist.pop_back();
      if (F == nullptr || F->isDeclaration() || !Reachable.insert(F).second)
        continue;
      for (auto &BB : *F) {
        for (auto &I : BB) {
          if (!llvm::isa<llvm::CallBase>(&I))
            continue;
          if (ICF != nullptr) {
            for (auto *Callee : ICF->getCalleesOfCallAt(&I)) {
              if (Callee != nullptr && !Callee->isDeclaration())
                Worklist.push_back(Callee);
            }
          } else if (auto *Callee =
                         llvm::cast<llvm::CallBase>(&I)->getCalledFunction()) {
            if (!Callee->isDeclaration())
              Worklist.push_back(Callee);
          }
        }
      }
    }

    if (VocabularyMode == InterAffineVocabularyMode::AllScalars) {
      for (const auto &F : M) {
        if (F.isDeclaration() || !Reachable.count(&F))
          continue;
        for (const auto &Arg : F.args())
          if (isTrackedScalar(&Arg))
            Vocabulary.values.push_back(&Arg);
        for (const auto &BB : F) {
          for (const auto &I : BB) {
            if (!isTrackedScalar(&I))
              continue;
            Vocabulary.values.push_back(&I);
            Vocabulary.localValues.push_back(&I);
            FunctionLocals[&F].push_back(&I);
          }
        }
      }
      finalizeVocabulary();
      return;
    }

    std::unordered_set<const llvm::Value *> Relevant;
    std::vector<const llvm::Value *> SliceWorklist;
    auto seed = [&](const llvm::Value *Value) {
      if (Value == nullptr || !isTrackedScalar(Value))
        return;
      if (!llvm::isa<llvm::Instruction>(Value) &&
          !llvm::isa<llvm::Argument>(Value))
        return;
      SliceWorklist.push_back(Value);
    };

    for (const auto &F : M) {
      if (F.isDeclaration() || !Reachable.count(&F))
        continue;
      if (EntryFunctions.count(&F))
        for (const auto &Arg : F.args())
          seed(&Arg);
      for (const auto &BB : F) {
        for (const auto &I : BB) {
          if (I.isTerminator())
            for (const auto &Op : I.operands())
              seed(Op.get());
          if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (isAssumeLikeCall(*Call) && !Call->arg_empty())
              seed(Call->getArgOperand(0));
            if (ICF != nullptr) {
              for (auto *Callee : ICF->getCalleesOfCallAt(
                       const_cast<llvm::Instruction *>(&I))) {
                if (Callee == nullptr || Callee->isDeclaration())
                  continue;
                auto *Formal = Callee->arg_begin();
                for (unsigned Index = 0;
                     Index < Call->arg_size() && Formal != Callee->arg_end();
                     ++Index, ++Formal) {
                  if (!isTrackedScalar(&*Formal))
                    continue;
                  seed(&*Formal);
                  seed(Call->getArgOperand(Index));
                }
              }
            } else if (auto *Callee = Call->getCalledFunction();
                       Callee != nullptr && !Callee->isDeclaration()) {
              auto *Formal = Callee->arg_begin();
              for (unsigned Index = 0;
                   Index < Call->arg_size() && Formal != Callee->arg_end();
                   ++Index, ++Formal) {
                if (!isTrackedScalar(&*Formal))
                  continue;
                seed(&*Formal);
                seed(Call->getArgOperand(Index));
              }
            }
          }
        }
      }
    }

    while (!SliceWorklist.empty()) {
      const auto *Value = SliceWorklist.back();
      SliceWorklist.pop_back();
      if (!Relevant.insert(Value).second)
        continue;
      if (const auto *Inst = llvm::dyn_cast<llvm::Instruction>(Value))
        for (const auto &Op : Inst->operands())
          seed(Op.get());
    }

    // Assign stable indices in module order after computing the slice.
    for (const auto &F : M) {
      if (F.isDeclaration() || !Reachable.count(&F))
        continue;
      for (const auto &Arg : F.args())
        if (Relevant.count(&Arg))
          Vocabulary.values.push_back(&Arg);
      for (const auto &BB : F) {
        for (const auto &I : BB) {
          if (!Relevant.count(&I))
            continue;
          Vocabulary.values.push_back(&I);
          Vocabulary.localValues.push_back(&I);
          FunctionLocals[&F].push_back(&I);
        }
      }
    }
    finalizeVocabulary();
  }

  void finalizeVocabulary() {
    if (MaxTrackedValues != 0 && Vocabulary.values.size() > MaxTrackedValues) {
      Vocabulary.values.resize(MaxTrackedValues);
      std::unordered_set<const llvm::Value *> Kept(Vocabulary.values.begin(),
                                                   Vocabulary.values.end());
      Vocabulary.localValues.erase(
          std::remove_if(
              Vocabulary.localValues.begin(), Vocabulary.localValues.end(),
              [&](const llvm::Value *Value) { return !Kept.count(Value); }),
          Vocabulary.localValues.end());
      for (auto &[Function, Locals] : FunctionLocals) {
        (void)Function;
        Locals.erase(std::remove_if(Locals.begin(), Locals.end(),
                                    [&](const llvm::Value *Value) {
                                      return !Kept.count(Value);
                                    }),
                     Locals.end());
      }
    }
    for (unsigned i = 0; i < Vocabulary.values.size(); ++i) {
      Vocabulary.indices[Vocabulary.values[i]] = i;
      Vocabulary.actualBitWidths[Vocabulary.values[i]] =
          Vocabulary.values[i]->getType()->getIntegerBitWidth();
    }
  }
};

} // namespace

InterAffineEqualitiesResult runInterElimAffineEqualities(llvm::Module &M,
    InterAffineEqualitiesOptions options) {
  (void)options.verbose;
  using Solver =
      InterEliminationSolver<AffineInterAnalysisTypes,
                             kDefaultInterAffineEqualitiesCallStringLength>;
  using ResultT = Solver::result_t;

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  const dataflow::controlflow::InterCFG *ICF = options.ICF;
  if (ICF == nullptr) {
    OwnedICF = makeDefaultInterCFG(&M);
    ICF = OwnedICF.get();
  }
  InterAffineEqualitiesProblem Problem(M, options.vocabulary,
                                       options.maxTrackedValues, ICF);
  if (options.verbose)
    llvm::errs() << "[inter-affine] tracked-values=" << Problem.vocabularySize()
                 << "\n";
  EliminationOptions ProcedureOptions;
  if (options.method.has_value()) {
    ProcedureOptions.Method = *options.method;
  } else {
    ProcedureOptions.Method = EliminationMethod::ADTSimple;
    if (options.ordering != OrderingPolicy::Default) {
      ProcedureOptions.Method = EliminationMethod::StateElimination;
    }
  }
  ProcedureOptions.Ordering = options.ordering;
  ProcedureOptions.Order = options.order;
  ProcedureOptions.InterContextK = options.InterContextK;
  ProcedureOptions.EnableEAN = options.enableEAN;
  ProcedureOptions.EnableGreedy = options.enableGreedy;
  // Only prefix factoring is valid for arbitrary guarded transfer functions.
  ProcedureOptions.EANLaws = options.eanLaws.has(ean::Law::LeftDistributive)
                                 ? ean::LawProfile::safeMinimal()
                                 : ean::LawProfile::none();
  ProcedureOptions.EANCost = options.eanCost;
  ProcedureOptions.EANBudget = options.eanBudget;
  ProcedureOptions.EANExtract = options.eanExtract;
  ProcedureOptions.EANMinNodes = options.eanMinNodes;
  ProcedureOptions.EANMonotone = options.eanMonotone;
  Solver SolverInstance(Problem, ProcedureOptions);

  InterAffineEqualitiesResult Out;
  Out.vocabulary = *D::getVocabulary();
  Out.trackedValues = Problem.vocabularySize();
  auto Status = SolverInstance.solve();
  Out.status = Status;
  Out.diagnostics = SolverInstance.getDiagnostics();
  if (options.enableEAN) {
    for (unsigned i = 0; i < static_cast<unsigned>(ean::Law::Count); ++i) {
      auto law = static_cast<ean::Law>(i);
      Out.diagnostics.ean_laws_restricted |=
          options.eanLaws.has(law) && !ProcedureOptions.EANLaws.has(law);
    }
  }

  const ResultT *Result = SolverInstance.getResults();
  if (Result == nullptr)
    return Out;

  llvm::DenseMap<const llvm::Instruction *,
                 llvm::SmallVector<ResultT::ContextKey, 2>>
      ContextsByInst;
  for (const auto &Entry : Result->getINMap())
    ContextsByInst[Entry.first.Inst].push_back(Entry.first);

  for (auto &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    Relation Summary = D::zero();
    bool HaveSummary = false;
    for (auto *Exit : ICF->getExitPointsOf(&F)) {
      if (Exit == nullptr)
        continue;
      auto CtxIt = ContextsByInst.find(Exit);
      if (CtxIt == ContextsByInst.end())
        continue;
      for (const auto &Key : CtxIt->second) {
        const auto *Fact = Result->tryOUT(Key);
        if (Fact == nullptr)
          continue;
        Summary = HaveSummary ? D::combine(Summary, *Fact) : *Fact;
        HaveSummary = true;
      }
    }
    if (HaveSummary)
      Out.summaries.emplace(AffineFunctionKey{&F}, std::move(Summary));

    for (auto &BB : F) {
      auto *EntryInst = BB.empty() ? nullptr : &*BB.begin();
      if (EntryInst == nullptr)
        continue;
      Relation BlockRelation = D::zero();
      bool HaveBlock = false;

      for (auto *PredBB : llvm::predecessors(&BB)) {
        auto *PredTerm = PredBB->getTerminator();
        if (PredTerm == nullptr)
          continue;
        auto CtxIt = ContextsByInst.find(PredTerm);
        if (CtxIt == ContextsByInst.end())
          continue;
        for (const auto &Key : CtxIt->second) {
          const auto *Fact = Result->tryOUT(Key);
          if (Fact == nullptr)
            continue;
          Relation EdgeRelation = Problem.applyTransfer(
              Problem.edgeTransfer(PredTerm, EntryInst), *Fact);
          BlockRelation = HaveBlock ? D::combine(BlockRelation, EdgeRelation)
                                    : EdgeRelation;
          HaveBlock = true;
        }
      }

      if (!HaveBlock) {
        auto CtxIt = ContextsByInst.find(EntryInst);
        if (CtxIt != ContextsByInst.end()) {
          for (const auto &Key : CtxIt->second) {
            const auto *Fact = Result->tryIN(Key);
            if (Fact == nullptr)
              continue;
            BlockRelation =
                HaveBlock ? D::combine(BlockRelation, *Fact) : *Fact;
            HaveBlock = true;
          }
        }
      }
      if (HaveBlock)
        Out.blockRelations.emplace(AffineBlockKey{&BB},
                                   std::move(BlockRelation));
    }
  }
  return Out;
}

} // namespace elimination

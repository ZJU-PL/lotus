#include "Dataflow/APA/Passes/EliminationPasses.h"

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace elimination {
namespace {

cl::opt<std::string> ElimMethodOpt(
    "elim-method",
    cl::desc("Elimination solver method: state|adt-simple|adt-delayed"),
    cl::init("state"));

cl::opt<bool> ElimReachPrint("elim-reachable-print",
                             cl::desc("Print elimination reachability facts"),
                             cl::init(false));

cl::opt<bool>
    ElimConstPrint("elim-constprop-print",
                   cl::desc("Print elimination constant propagation facts"),
                   cl::init(false));

cl::opt<bool>
    ElimUninitPrint("elim-uninit-print",
                    cl::desc("Print elimination uninitialized variable facts"),
                    cl::init(false));

cl::opt<bool>
    ElimRDPrint("elim-rd-print",
                cl::desc("Print elimination reaching definitions facts"),
                cl::init(false));

cl::opt<bool>
    ElimAvailPrint("elim-available-print",
                   cl::desc("Print elimination available expressions facts"),
                   cl::init(false));

cl::opt<bool> ElimLocksetPrint("elim-lockset-print",
                               cl::desc("Print elimination lockset facts"),
                               cl::init(false));

cl::opt<bool> ElimNonNullPrint("elim-nonnull-print",
                               cl::desc("Print elimination nonnull facts"),
                               cl::init(false));

cl::opt<bool> ElimSignPrint("elim-sign-print",
                            cl::desc("Print elimination sign-analysis facts"),
                            cl::init(false));

cl::opt<bool>
    ElimKnownBitsPrint("elim-known-bits-print",
                       cl::desc("Print elimination known-bits facts"),
                       cl::init(false));

cl::opt<bool> ElimUseMemorySSA(
    "elim-use-memssa",
    cl::desc("Use MemorySSA to refine elimination memory analyses"),
    cl::init(true));

EliminationOptions getElimOptions() {
  EliminationOptions Opts;
  if (ElimMethodOpt == "adt-simple") {
    Opts.Method = EliminationMethod::ADTSimple;
  } else if (ElimMethodOpt == "adt-delayed") {
    Opts.Method = EliminationMethod::ADTDelayed;
  } else {
    Opts.Method = EliminationMethod::StateElimination;
  }
  return Opts;
}

void printValueShort(raw_ostream &OS, const Value *V) {
  if (V == nullptr) {
    OS << "<null>";
    return;
  }
  V->printAsOperand(OS, false);
}

void printConstMap(raw_ostream &OS, const ConstantPropagationMap &Map) {
  if (Map.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto &Entry : Map) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    printValueShort(OS, Entry.first);
    OS << "=";
    if (Entry.second.isUnknown())
      OS << "unknown";
    else if (Entry.second.isUndef())
      OS << "undef";
    else if (Entry.second.isOverdefined())
      OS << "overdefined";
    else if (auto *C = Entry.second.getConstant())
      C->printAsOperand(OS, false);
  }
  OS << "}";
}

void printUninitSet(raw_ostream &OS, const UninitializedVariablesFact &Set) {
  if (Set.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto *V : Set) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    printValueShort(OS, V);
  }
  OS << "}";
}

template <typename SetT> void printValueSet(raw_ostream &OS, const SetT &Set) {
  if (Set.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto *V : Set) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    printValueShort(OS, V);
  }
  OS << "}";
}

void printInstSet(raw_ostream &OS, const std::set<const Instruction *> &Set) {
  if (Set.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto *I : Set) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    printValueShort(OS, I);
  }
  OS << "}";
}

void printSignValue(raw_ostream &OS, SignValue V) {
  if (V.isBottom()) {
    OS << "bottom";
    return;
  }
  OS << "{";
  bool First = true;
  auto PrintPart = [&](bool Enabled, StringRef Name) {
    if (!Enabled) {
      return;
    }
    if (!First) {
      OS << ",";
    }
    First = false;
    OS << Name;
  };
  PrintPart(V.mayBeNegative(), "neg");
  PrintPart(V.mayBeZero(), "zero");
  PrintPart(V.mayBePositive(), "pos");
  OS << "}";
}

void printSignMap(raw_ostream &OS, const SignMap &Map) {
  if (Map.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto &Entry : Map) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    printValueShort(OS, Entry.first);
    OS << "=";
    printSignValue(OS, Entry.second);
  }
  OS << "}";
}

template <typename SetT> void printExprSet(raw_ostream &OS, const SetT &Set) {
  if (Set.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto &Key : Set) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    OS << Instruction::getOpcodeName(Key.Opcode);
    if (Key.Opcode == Instruction::ICmp || Key.Opcode == Instruction::FCmp) {
      OS << ":"
         << CmpInst::getPredicateName(
                static_cast<CmpInst::Predicate>(Key.Predicate));
    }
    OS << "(";
    for (std::size_t I = 0; I < Key.Ops.size(); ++I) {
      if (I != 0) {
        OS << ", ";
      }
      printValueShort(OS, Key.Ops[I]);
    }
    OS << ")";
  }
  OS << "}";
}

void printKnownBitsState(raw_ostream &OS, const KnownBitsState &State) {
  if (!State.isReachable()) {
    OS << "bottom";
    return;
  }
  if (State.empty()) {
    OS << "{}";
    return;
  }
  OS << "{";
  bool First = true;
  for (const auto &Entry : State) {
    if (!First) {
      OS << ", ";
    }
    First = false;
    printValueShort(OS, Entry.first);
    OS << "=" << Entry.second.toString();
  }
  OS << "}";
}

const char *toString(EliminationMethod M) {
  switch (M) {
  case EliminationMethod::StateElimination:
    return "state";
  case EliminationMethod::ADTSimple:
    return "adt-simple";
  case EliminationMethod::ADTDelayed:
    return "adt-delayed";
  }
  return "unknown";
}

const char *toString(SolveStatus S) {
  switch (S) {
  case SolveStatus::Ok:
    return "ok";
  case SolveStatus::FallbackToState:
    return "fallback-to-state";
  case SolveStatus::NonConvergentStar:
    return "non-convergent-star";
  case SolveStatus::InvalidProblem:
    return "invalid-problem";
  }
  return "unknown";
}

const char *toString(FallbackReason R) {
  switch (R) {
  case FallbackReason::None:
    return "none";
  case FallbackReason::ADTRejected:
    return "adt-rejected";
  case FallbackReason::InvalidProblem:
    return "invalid-problem";
  }
  return "unknown";
}

const char *toString(ADTRejectionReason R) {
  switch (R) {
  case ADTRejectionReason::None:
    return "none";
  case ADTRejectionReason::EmptyTopologicalOrder:
    return "empty-topological-order";
  case ADTRejectionReason::DisconnectedFromEntry:
    return "disconnected-from-entry";
  case ADTRejectionReason::NonBackEdgeCycle:
    return "non-back-edge-cycle";
  case ADTRejectionReason::EntryNotFirst:
    return "entry-not-first";
  case ADTRejectionReason::MissingTopologicalNode:
    return "missing-topological-node";
  case ADTRejectionReason::InvalidImmediateDominator:
    return "invalid-immediate-dominator";
  case ADTRejectionReason::ADTConstructionFailed:
    return "adt-construction-failed";
  case ADTRejectionReason::MissingADTLeaf:
    return "missing-adt-leaf";
  case ADTRejectionReason::EdgeClassificationFailed:
    return "edge-classification-failed";
  case ADTRejectionReason::ForwardEdgeMissesIntervalEntry:
    return "forward-edge-misses-interval-entry";
  case ADTRejectionReason::BackEdgeMissesIntervalEntry:
    return "back-edge-misses-interval-entry";
  }
  return "unknown";
}

template <typename ResultT>
void printSolveMetadata(raw_ostream &OS, const ResultT &Result) {
  if (!Result.hasSolveMetadata()) {
    return;
  }
  const auto &Diag = Result.solveDiagnostics();
  OS << "  [solver] status=" << toString(Result.solveStatus())
     << ", requested=" << toString(Diag.requested_method)
     << ", executed=" << toString(Diag.executed_method)
     << ", used_adt=" << (Diag.used_adt ? "true" : "false")
     << ", fallback=" << toString(Diag.fallback_reason)
     << ", adt_reason=" << toString(Diag.adt_rejection_reason)
     << ", star_iters=" << Diag.star_iterations_total
     << ", max_star_hit=" << (Diag.max_star_hit ? "true" : "false") << "\n";
}

} // namespace

void ElimReachabilityPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
}

bool ElimReachabilityPass::runOnFunction(Function &F) {
  Result = runIntraElimReachability(&F, getElimOptions());
  if (ElimReachPrint) {
    errs() << "== Elimination Reachability: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        const auto *Fact = Result.tryIN(&I);
        errs() << " :: "
               << ((Fact != nullptr && *Fact) ? "reachable" : "unreachable")
               << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimConstantPropagationPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
  AU.addRequired<AAResultsWrapperPass>();
  AU.addRequired<AssumptionCacheTracker>();
  AU.addRequired<DominatorTreeWrapperPass>();
  AU.addRequired<TargetLibraryInfoWrapperPass>();
}

bool ElimConstantPropagationPass::runOnFunction(Function &F) {
  auto &AA = getAnalysis<AAResultsWrapperPass>().getAAResults();
  auto &AC = getAnalysis<AssumptionCacheTracker>().getAssumptionCache(F);
  auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
  auto &TLI = getAnalysis<TargetLibraryInfoWrapperPass>().getTLI(F);
  Result = runIntraElimConstantPropagation(&F, &AA, &AC, &DT, &TLI,
                                           getElimOptions());
  if (ElimConstPrint) {
    errs() << "== Elimination Constant Propagation: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printConstMap(errs(), *Fact);
        } else {
          const ConstantPropagationMap Empty{};
          printConstMap(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimReachingDefinitionsPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
  AU.addRequired<AAResultsWrapperPass>();
  AU.addRequired<MemorySSAWrapperPass>();
}

bool ElimReachingDefinitionsPass::runOnFunction(Function &F) {
  auto &AA = getAnalysis<AAResultsWrapperPass>().getAAResults();
  llvm::MemorySSA *MSSA = nullptr;
  if (ElimUseMemorySSA) {
    MSSA = &getAnalysis<MemorySSAWrapperPass>().getMSSA();
  }
  Result = runIntraElimReachingDefinitions(&F, &AA, MSSA, getElimOptions());
  if (ElimRDPrint) {
    errs() << "== Elimination Reaching Definitions: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printValueSet(errs(), *Fact);
        } else {
          const std::set<const Value *> Empty{};
          printValueSet(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimAvailableExpressionsPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
  AU.addRequired<AAResultsWrapperPass>();
  AU.addRequired<DominatorTreeWrapperPass>();
  AU.addRequired<TargetLibraryInfoWrapperPass>();
  AU.addRequired<MemorySSAWrapperPass>();
}

bool ElimAvailableExpressionsPass::runOnFunction(Function &F) {
  auto &AA = getAnalysis<AAResultsWrapperPass>().getAAResults();
  auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
  auto &TLI = getAnalysis<TargetLibraryInfoWrapperPass>().getTLI(F);
  llvm::MemorySSA *MSSA = nullptr;
  if (ElimUseMemorySSA) {
    MSSA = &getAnalysis<MemorySSAWrapperPass>().getMSSA();
  }
  Result = runIntraElimAvailableExpressions(&F, &AA, &DT, &TLI, MSSA,
                                            getElimOptions());
  if (ElimAvailPrint) {
    errs() << "== Elimination Available Expressions: " << F.getName()
           << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printExprSet(errs(), *Fact);
        } else {
          const std::set<ExpressionKey> Empty{};
          printExprSet(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimUninitializedVariablesPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
  AU.addRequired<AAResultsWrapperPass>();
  AU.addRequired<AssumptionCacheTracker>();
  AU.addRequired<DominatorTreeWrapperPass>();
}

bool ElimUninitializedVariablesPass::runOnFunction(Function &F) {
  auto &AA = getAnalysis<AAResultsWrapperPass>().getAAResults();
  auto &AC = getAnalysis<AssumptionCacheTracker>().getAssumptionCache(F);
  auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
  Result =
      runIntraElimUninitializedVariables(&F, &AA, &AC, &DT, getElimOptions());
  if (ElimUninitPrint) {
    errs() << "== Elimination Uninitialized Variables: " << F.getName()
           << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printUninitSet(errs(), *Fact);
        } else {
          const UninitializedVariablesFact Empty{};
          printUninitSet(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimLocksetPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
}

bool ElimLocksetPass::runOnFunction(Function &F) {
  Result = runIntraElimLockset(&F, getElimOptions());
  if (ElimLocksetPrint) {
    errs() << "== Elimination Lockset: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printValueSet(errs(), *Fact);
        } else {
          const LocksetFact Empty{};
          printValueSet(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimNonNullPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
  AU.addRequired<AssumptionCacheTracker>();
  AU.addRequired<DominatorTreeWrapperPass>();
}

bool ElimNonNullPass::runOnFunction(Function &F) {
  auto &AC = getAnalysis<AssumptionCacheTracker>().getAssumptionCache(F);
  auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
  Result = runIntraElimNonNull(&F, &AC, &DT, getElimOptions());
  if (ElimNonNullPrint) {
    errs() << "== Elimination NonNull: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printValueSet(errs(), *Fact);
        } else {
          const std::set<const Value *> Empty{};
          printValueSet(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimSignPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
}

bool ElimSignPass::runOnFunction(Function &F) {
  Result = runIntraElimSign(&F, getElimOptions());
  if (ElimSignPrint) {
    errs() << "== Elimination Sign Analysis: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printSignMap(errs(), *Fact);
        } else {
          const SignMap Empty{};
          printSignMap(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

void ElimKnownBitsPass::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
}

bool ElimKnownBitsPass::runOnFunction(Function &F) {
  Result = runIntraElimKnownBits(&F, getElimOptions());
  if (ElimKnownBitsPrint) {
    errs() << "== Elimination KnownBits Analysis: " << F.getName() << " ==\n";
    printSolveMetadata(errs(), Result);
    for (auto &BB : F) {
      for (auto &I : BB) {
        errs() << "  ";
        I.print(errs());
        errs() << " :: ";
        if (const auto *Fact = Result.tryIN(&I)) {
          printKnownBitsState(errs(), *Fact);
        } else {
          const KnownBitsState Empty{};
          printKnownBitsState(errs(), Empty);
        }
        errs() << "\n";
      }
    }
    errs() << "\n";
  }
  return false;
}

char ElimReachabilityPass::ID = 0;
static RegisterPass<ElimReachabilityPass>
    X("elim-reachable", "Elimination-based reachability (intra)");

char ElimConstantPropagationPass::ID = 0;
static RegisterPass<ElimConstantPropagationPass>
    Y("elim-constprop", "Elimination-based constant propagation (intra)");

char ElimReachingDefinitionsPass::ID = 0;
static RegisterPass<ElimReachingDefinitionsPass>
    RD("elim-rd", "Elimination-based reaching definitions (intra)");

char ElimAvailableExpressionsPass::ID = 0;
static RegisterPass<ElimAvailableExpressionsPass>
    AE("elim-available", "Elimination-based available expressions (intra)");

char ElimUninitializedVariablesPass::ID = 0;
static RegisterPass<ElimUninitializedVariablesPass>
    Z("elim-uninit", "Elimination-based uninitialized variables (intra)");

char ElimLocksetPass::ID = 0;
static RegisterPass<ElimLocksetPass>
    LS("elim-lockset", "Elimination-based may-lockset analysis (intra)");

char ElimNonNullPass::ID = 0;
static RegisterPass<ElimNonNullPass> NN("elim-nonnull",
                                        "Elimination-based nonnull (intra)");

char ElimSignPass::ID = 0;
static RegisterPass<ElimSignPass> SA("elim-sign",
                                     "Elimination-based sign analysis (intra)");

char ElimKnownBitsPass::ID = 0;
static RegisterPass<ElimKnownBitsPass>
    KB("elim-known-bits", "Elimination-based known-bits analysis (intra)");

} // namespace elimination

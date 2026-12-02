// lotus-verify-sifa.cpp - Sifa (Symbolic Interpretation with Fluid Abstractions) verifier tool.
// ./build/bin/lotus-verify-sifa tmp/sifa-demo/loop.bc --log-level=progress --symabs
//  Build bitcode without optnone so mem2reg can promote allocas to SSA

#include "Verification/Sifa/Sifa.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Sifa/Domain/Symbolic/EqDomain.h"
#include "Verification/Sifa/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Sifa/Domain/Numeric/GaugeDomain.h"
#include "Verification/Sifa/Domain/Core/ProductDomain.h"
#include "Verification/Sifa/Domain/Core/ReachabilityDomain.h"
#include "Verification/Sifa/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Interpreter/IcfgInterpreter.h"
#include "Verification/Sifa/Interpreter/WtoInterpreter.h"
#include "Verification/Sifa/Log/SifaLogger.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/PropertyChecker.h"
#include "Verification/Sifa/SifaSymAbs.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"
#include "Verification/Sifa/SymAbs/SifaSymAbsDomain.h"
#include "Verification/Sifa/SymAbs/SymAbsCallSummarizer.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/AbstractValue.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"
#include "Verification/Transform/VerificationPreprocess.h"

#include <memory>
#include <limits>
#include <queue>
#include <string>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using namespace lotus::sifa;

static cl::opt<std::string> InputFilename(cl::Positional,
                                          cl::desc("<input bitcode>"),
                                          cl::value_desc("bitcode"));

static cl::opt<std::string>
    FunctionName("function", cl::desc("Function to analyze (default: main)"),
                 cl::value_desc("name"));

static cl::opt<std::string>
    BlockLabel("block",
               cl::desc("Block name or index (default: return)"),
               cl::value_desc("label"));

static cl::opt<std::string>
    DomainOpt("abstract-domain",
              cl::desc("Native: Interval, Octagon, PackedOctagon, Wrapped, "
                       "SplitWrapped, SplitWrappedInterval, KnownBits, TNum, "
                       "SplitWrappedKnownBits, SplitWrappedCongruence, "
                       "Congruence, Gauge, GaugeCongruence, GaugeSplitWrapped, "
                       "IntervalCongruence, WrappedCongruence, "
                       "OctagonCongruence, OctagonSplitWrapped, "
                       "PackedOctagonSplitWrapped, "
                       "OctagonSplitWrappedKnownBits, "
                       "PackedOctagonSplitWrappedKnownBits, "
                       "Sign, SignExplicitValue, "
                       "TermSplitWrapped, PartitionedInterval, "
                       "PartitionedSplitWrapped, MemoryPackedOctagon, "
                       "Uninitialized, Lifetime, Eq, ExplicitValue, both; "
                       "or SymAbsAI domain(s) with --symabs"),
              cl::value_desc("domain"), cl::init("Interval"));

static cl::opt<bool> UseSymAbs("symabs",
                               cl::desc("Use SMT-backed SymbolicAbstraction"),
                               cl::init(false));

static cl::opt<bool>
    RepresentAll("represent-all",
                 cl::desc("Represent all SSA values in the invariant (e.g. i, "
                          "s); otherwise only named values"),
                 cl::init(false));

static cl::opt<int> WideningDelay(
    "widening-delay",
    cl::desc("Delay before first widening in SMT loop (higher => more precise "
             "intervals); default 20 for --symabs"),
    cl::init(-1));

static cl::opt<int> WideningFrequency(
    "widening-frequency",
    cl::desc("Widening frequency after delay (only with --symabs)"),
    cl::init(-1));

static cl::opt<int> SymAbsSolverTimeoutMs(
    "symabs-timeout",
    cl::desc("Per-query Z3 timeout in milliseconds for --symabs (default: 1000, "
             "0 = unlimited)"),
    cl::init(1000));

static cl::opt<bool> ReachabilityOnly("reachability",
                                      cl::desc("Only check reachability"),
                                      cl::init(false));

static cl::opt<bool>
    Interprocedural("interprocedural",
                    cl::desc("Enable interprocedural analysis across direct "
                             "calls (ICFG interpreter)"),
                    cl::init(false));

static cl::opt<std::string> EntryNames(
    "entry",
    cl::desc("Entry function(s) for --interprocedural, comma-separated "
             "(default: --function or 'main')"),
    cl::value_desc("names"));

static cl::opt<bool> ErrorLocations(
    "error-locations",
    cl::desc("With --interprocedural, check all error locations in the module "
             "(__VERIFIER_error, abort, __assert_fail, llvm.trap, etc.)"),
    cl::init(false));

static cl::opt<std::string> CheckProperties(
    "check",
    cl::desc("Run property checks: assert, divzero, shift, overflow, "
             "uoverflow, null, bof, uaf, double-free, uninitialized-read, "
             "alignment, ptrcompare, memsafety, memory-all, runtime, all "
             "(comma-separated)"),
    cl::value_desc("spec"));

static cl::opt<bool> CheckVerbose(
    "check-verbose",
    cl::desc("Also print Safe and Unreachable check sites in --check output"),
    cl::init(false));

static cl::opt<bool> BackwardRefinementOpt(
    "backward-refinement",
    cl::desc("Enable forward-backward warning refinement in --check mode"),
    cl::init(false));

static cl::opt<unsigned> BackwardRefinementDepthOpt(
    "backward-refinement-depth",
    cl::desc("Maximum CFG predecessor hops for backward warning refinement "
             "(default: 4)"),
    cl::init(4));

static cl::opt<bool> NoValidateSubset("no-validate-subset",
                                      cl::desc("Disable IR subset validation"),
                                      cl::init(false));

static cl::opt<std::string> AliasAnalysisOpt(
    "alias-analysis",
    cl::desc("Alias analysis for region memory: seadsa, seadsa-ci, sparrow, "
             "sparrow-1cfa, sparrow-2cfa, dyck, off (default: seadsa-ci)"),
    cl::value_desc("variant"), cl::init("seadsa-ci"));

static cl::opt<bool> PreprocessOpt(
    "preprocess",
    cl::desc("Run verification IR preprocessing before analysis (default: on)"),
    cl::init(true));

static cl::opt<bool> NoPreprocessOpt(
    "no-preprocess",
    cl::desc("Disable verification IR preprocessing"),
    cl::init(false));

static cl::opt<bool> DevirtOpt(
    "devirt",
    cl::desc("Devirtualize closed indirect calls during preprocessing"),
    cl::init(true));

static cl::opt<bool> PeelLoopsOpt(
    "peel-loops",
    cl::desc("Peel first iteration of small loops during preprocessing"),
    cl::init(false));

static cl::opt<bool> LowerUnsignedICmpOpt(
    "lower-unsigned-icmp",
    cl::desc("Lower unsigned range-check comparisons during preprocessing"),
    cl::init(false));

static cl::opt<unsigned> LoopWidenDelayOpt(
    "loop-widen-delay",
    cl::desc("Native loop unrolling/join delay before first widening (default: 2)"),
    cl::init(2));

static cl::opt<bool> NoNarrowingOpt(
    "no-narrowing",
    cl::desc("Disable descending narrowing refinement after loop widening"),
    cl::init(false));

static cl::opt<unsigned> NarrowingIterationsOpt(
    "narrowing-iterations",
    cl::desc("Maximum descending narrowing steps per loop (default: 2)"),
    cl::init(2));

static cl::opt<bool> NoThresholdsOpt(
    "no-thresholds",
    cl::desc("Disable static threshold widening for loops"),
    cl::init(false));

static cl::opt<std::string> EngineOpt(
    "engine",
    cl::desc("Fixpoint engine strategy: regex (RegexDAG, default) or wto "
             "(Bourdoncle WTO)"),
    cl::value_desc("regex|wto"), cl::init("regex"));

static cl::opt<unsigned> CallStringDepthOpt(
    "callstring-depth",
    cl::desc("Call-string context suffix length for interprocedural calls "
             "(default: unbounded)"),
    cl::init(std::numeric_limits<unsigned>::max()));

static cl::opt<unsigned> MaxCallCacheOpt(
    "max-call-cache",
    cl::desc("Max cached call-string entries per callee (default: unbounded)"),
    cl::init(std::numeric_limits<unsigned>::max()));

static cl::opt<bool> AnalyzeRecursiveOpt(
    "interprocedural-recursive",
    cl::desc("Compute precise recursive call summaries (default: off, CLAM-style)"),
    cl::init(false));

static bool isAliasAnalysisOff(StringRef variant) {
  StringRef v = variant.trim();
  return v.equals_insensitive("off") || v.equals_insensitive("none") ||
         v.equals_insensitive("false");
}

static bool specContainsToken(StringRef spec, StringRef needle) {
  SmallVector<StringRef, 8> parts;
  spec.split(parts, ',');
  for (StringRef part : parts) {
    if (part.trim() == needle)
      return true;
  }
  return false;
}

static cl::opt<bool> ListFunctions("list-functions", cl::desc("List functions"),
                                   cl::init(false));

static cl::opt<bool> ListBlocks("list-blocks", cl::desc("List basic blocks"),
                                cl::init(false));

static cl::opt<bool>
    ListDomains("list-domains",
                cl::desc("List available native and SymAbsAI abstract domains"),
                cl::init(false));

static cl::opt<bool> Verbose("verbose",
                             cl::desc("Print detailed state (SymAbs)"),
                             cl::init(false));

static cl::opt<std::string>
    LogLevel("log-level",
             cl::desc("none|error|warning|info|progress|debug|trace"),
             cl::value_desc("level"), cl::init("none"));

static llvm::BasicBlock *findBlock(llvm::Function &F,
                                   const std::string &label) {
  for (auto &BB : F)
    if (BB.hasName() && BB.getName() == label)
      return &BB;

  StringRef sr(label);
  if (sr.startswith("[") && sr.endswith("]") && sr.size() > 2)
    sr = sr.drop_front(1).drop_back(1);
  else if (sr.startswith("#") && sr.size() > 1)
    sr = sr.drop_front(1);

  unsigned idx = 0;
  if (!sr.empty() && !sr.getAsInteger(10, idx)) {
    unsigned cur = 0;
    for (auto &BB : F) {
      if (cur == idx)
        return &BB;
      ++cur;
    }
  }
  return nullptr;
}

static SifaLogLevel parseLogLevel(const std::string &s) {
  const std::pair<std::string, SifaLogLevel> levels[] = {
      {"error", SifaLogLevel::Error}, {"warning", SifaLogLevel::Warning},
      {"info", SifaLogLevel::Info},   {"progress", SifaLogLevel::Progress},
      {"debug", SifaLogLevel::Debug}, {"trace", SifaLogLevel::Trace}};
  for (const auto &p : levels)
    if (s == p.first)
      return p.second;
  return SifaLogLevel::None;
}

static bool materializeFunction(Function &F, const char *argv0) {
  if (F.isMaterializable()) {
    if (llvm::Error err = F.materialize()) {
      errs() << argv0 << ": error materializing function '" << F.getName()
             << "': " << toString(std::move(err)) << "\n";
      return false;
    }
  }
  return true;
}

static bool materializeAllModule(Module &M, const char *argv0);

static bool materializeClosure(Module &M, ArrayRef<Function *> roots,
                               bool recursive, const char *argv0) {
  for (GlobalVariable &gv : M.globals()) {
    if (gv.isMaterializable()) {
      if (llvm::Error err = gv.materialize()) {
        errs() << argv0 << ": error materializing global '" << gv.getName()
               << "': " << toString(std::move(err)) << "\n";
        return false;
      }
    }
  }
  std::unordered_set<Function *> seen;
  std::queue<Function *> work;
  for (Function *root : roots) {
    if (!root || root->isDeclaration())
      continue;
    if (!materializeFunction(*root, argv0))
      return false;
    if (!root->empty() && seen.insert(root).second)
      work.push(root);
  }
  if (!recursive)
    return true;
  bool sawIndirect = false;
  while (!work.empty()) {
    Function *cur = work.front();
    work.pop();
    for (BasicBlock &BB : *cur) {
      for (Instruction &I : BB) {
        auto *CB = dyn_cast<CallBase>(&I);
        if (!CB)
          continue;
        Value *op = CB->getCalledOperand()
                        ? CB->getCalledOperand()->stripPointerCasts()
                        : nullptr;
        Function *callee = dyn_cast_or_null<Function>(op);
        if (!callee) {
          if (!CB->isInlineAsm())
            sawIndirect = true;
          continue;
        }
        if (callee->isDeclaration())
          continue;
        if (!materializeFunction(*callee, argv0))
          return false;
        if (!callee->empty() && seen.insert(callee).second)
          work.push(callee);
      }
    }
  }
  if (sawIndirect) {
    return materializeAllModule(M, argv0);
  }
  return true;
}

static bool materializeAllModule(Module &M, const char *argv0) {
  if (llvm::Error err = M.materializeAll()) {
    errs() << argv0 << ": error materializing module: "
           << toString(std::move(err)) << "\n";
    return false;
  }
  return true;
}

template <typename DomainT, typename StateT>
static StateT analyzeToReturnGeneric(const llvm::Function &F,
                                     const StateT &initial,
                                     const DomainT &domain,
                                     const SifaOptions &options = {}) {
  SifaStats stats;
  NeverFluid<StateT> fluid;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  if (options.useLoopThresholds)
    loopOpts.thresholds =
        lotus::sifa::detail::collectSignedAndUnsignedThresholds(F);
  if (options.engine == SifaEngineKind::Wto) {
    WtoInterpreter<StateT> wto(stats, domain, fluid, std::move(loopOpts));
    return wto.interpretForReturn(F, initial);
  }
  DagInterpreter<Transition, StateT> ipr(stats, domain, fluid);
  FixpointLoopSummarizer<Transition, StateT> loopSum(stats, domain, fluid, ipr,
                                                     nullptr, loopOpts);
  ipr.setLoopSummarizer(loopSum);
  ProcedureResources res(stats, F, std::vector<llvm::BasicBlock *>{});
  return ipr.interpretForSingleMarker(res.getRegexDag(),
                                      res.getDagOverlayPathToReturn(), initial);
}

static std::string formatLoiLabel(const CallGraph::LOI &loi) {
  std::string fName =
      loi.first ? loi.first->getName().str() : std::string("<unknown>");
  std::string bbName =
      (loi.second && loi.second->hasName()) ? loi.second->getName().str()
                                            : std::string("(block)");
  return fName + "::" + bbName;
}

static void reportEqState(const std::string &label, const EqDomain &dom,
                          const EqState &state, bool reachabilityOnly) {
  if (reachabilityOnly) {
    outs() << label
           << (dom.isBottom(state) ? " is not reachable\n" : " is reachable\n");
  } else if (dom.isBottom(state)) {
    outs() << label << ": unreachable (bottom)\n";
  } else {
    outs() << label << ": state (eq domain)\n"
           << "  tracked values: " << state.keys().size();
    if (!state.memory().empty())
      outs() << ", memory regions: " << state.memory().size();
    outs() << "\n";
  }
}

static void reportExplicitState(const std::string &label,
                                const ExplicitValueDomain &dom,
                                const ExplicitValueState &state,
                                bool reachabilityOnly) {
  if (reachabilityOnly) {
    outs() << label
           << (dom.isBottom(state) ? " is not reachable\n" : " is reachable\n");
  } else if (dom.isBottom(state)) {
    outs() << label << ": unreachable (bottom)\n";
  } else {
    outs() << label << ": state (explicit value domain)\n"
           << "  constants: " << state.map_.size();
    if (!state.memory_.empty())
      outs() << ", memory regions: " << state.memory_.size();
    outs() << "\n";
  }
}

template <typename DomainT, typename StateT>
static void runInterproceduralErrorLocations(
    const Module &M, ArrayRef<const Function *> entryFuncs,
    const std::vector<CallGraph::LOI> &lois, const DomainT &dom,
    const StateT &initial, const char *domName, bool reachabilityOnly,
    const SifaOptions &sifaOpts,
    const std::function<void(const std::string &, const StateT &)> &printer,
    const symabs_ai::HeapRegionOracle *oracle = nullptr) {
  SifaLogger::setLevel(sifaOpts.logLevel);
  if (lois.empty()) {
    outs() << "No error locations found.\n";
    return;
  }
  SifaStats stats;
  NeverFluid<StateT> fluid;
  CallSummarizerOptions callOpts;
  callOpts.callStringDepth = sifaOpts.callStringDepth;
  callOpts.maxCacheEntriesPerCallee = sifaOpts.maxCallCacheEntries;
  callOpts.widenDelay = sifaOpts.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = sifaOpts.analyzeRecursiveFunctions;
  MapBasedStorage<const BasicBlock *, StateT> storage;
  if (sifaOpts.engine == SifaEngineKind::Wto) {
    WtoIcfgInterpreter<StateT> icfg(
        M, entryFuncs, lois, stats, dom, fluid, initial, oracle,
        LoopFixpointOptions{}, callOpts);
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<StateT> icfg(M, entryFuncs, lois, stats, dom, fluid, initial,
                                 oracle);
    icfg.setCallSummarizerOptions(callOpts);
    icfg.interpret(storage);
  }

  std::size_t reachableCount = 0;
  for (const auto &loi : lois) {
    auto it = storage.getMap().find(loi.second);
    const StateT &st =
        (it != storage.getMap().end()) ? it->second : dom.bottom();
    const bool isBot = dom.isBottom(st);
    if (!isBot)
      ++reachableCount;
    const std::string lbl = "Error location " + formatLoiLabel(loi);
    if (reachabilityOnly) {
      outs() << lbl << (isBot ? " is not reachable\n" : " is reachable\n");
    } else if (isBot) {
      outs() << lbl << ": unreachable (bottom)\n";
    } else {
      printer(lbl, st);
    }
  }
  outs() << "Reachable error locations (" << domName << "): " << reachableCount
         << " / " << lois.size() << "\n";
}

static bool validateSymAbsDomainSpec(const std::string &spec,
                                     std::string &errorMsg) {
  const auto &allDomains = symabs_ai::DomainConstructor::all();
  llvm::SmallVector<StringRef, 4> pieces;
  StringRef(spec).split(pieces, ',');
  unsigned validCount = 0;
  for (StringRef piece : pieces) {
    StringRef trimmed = piece.trim();
    if (trimmed.empty())
      continue;
    bool found = false;
    for (const auto &d : allDomains) {
      if (trimmed == d.name()) {
        found = true;
        break;
      }
    }
    if (!found) {
      errorMsg = "Unknown SymAbsAI abstract domain '" + trimmed.str() +
                 "'. Use --list-domains to see available options.";
      return false;
    }
    ++validCount;
  }
  if (validCount == 0) {
    errorMsg = "Empty --abstract-domain specification.";
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  cl::ParseCommandLineOptions(
      argc, argv, "Sifa - Symbolic Interpretation with Fluid Abstractions\n");

  if (ListDomains) {
    outs() << "Native Sifa domains:\n"
           << "  Interval\n"
           << "  Octagon\n"
           << "  PackedOctagon\n"
           << "  Wrapped\n"
           << "  SplitWrapped (alias: SplitWrappedInterval)\n"
           << "  KnownBits (alias: TNum)\n"
           << "  SplitWrappedKnownBits\n"
           << "  SplitWrappedCongruence\n"
           << "  Congruence\n"
           << "  Gauge\n"
           << "  GaugeCongruence\n"
           << "  GaugeSplitWrapped\n"
           << "  IntervalCongruence\n"
           << "  WrappedCongruence\n"
           << "  OctagonCongruence\n"
           << "  OctagonSplitWrapped\n"
           << "  PackedOctagonSplitWrapped\n"
           << "  OctagonSplitWrappedKnownBits\n"
           << "  PackedOctagonSplitWrappedKnownBits\n"
           << "  Sign\n"
           << "  SignExplicitValue\n"
           << "  TermSplitWrapped\n"
           << "  PartitionedInterval\n"
           << "  PartitionedSplitWrapped\n"
           << "  MemoryPackedOctagon\n"
           << "  Uninitialized\n"
           << "  Lifetime\n"
           << "  Eq\n"
           << "  ExplicitValue\n"
           << "  both (Interval + Octagon)\n\n"
           << "SymAbsAI domains (--symabs):\n";
    for (const auto &d : symabs_ai::DomainConstructor::all()) {
      outs() << "  " << d.name();
      if (!d.description().empty())
        outs() << " - " << d.description();
      outs() << "\n";
    }
    return 0;
  }

  SifaLogLevel logLevel = parseLogLevel(LogLevel.getValue());
  if (logLevel != SifaLogLevel::None) {
    SifaLogger::setOutputStream(&errs());
    SifaLogger::setLevel(logLevel);
  }

  if (InputFilename.empty()) {
    errs() << "Error: input bitcode required.\n";
    return 1;
  }
  SifaLogger::progress("Loading bitcode: " + InputFilename.getValue());

  LLVMContext context;
  SMDiagnostic err;
  std::unique_ptr<Module> module = getLazyIRFileModule(
      InputFilename, err, context, /*ShouldLazyLoadMetadata=*/true);
  if (!module) {
    err.print(argv[0], errs());
    return 1;
  }
  SifaLogger::progress("Module loaded");

  if (ListFunctions) {
    for (auto &F : *module)
      if (!F.isDeclaration())
        outs() << "  " << F.getName() << "\n";
    return 0;
  }

  if ((ErrorLocations || !EntryNames.empty()) && !Interprocedural) {
    errs() << "Error: --entry and --error-locations require --interprocedural\n";
    return 1;
  }
  if (ErrorLocations && !BlockLabel.empty()) {
    errs() << "Error: --error-locations cannot be combined with --block\n";
    return 1;
  }

  std::vector<PropertyKind> requestedProps;
  if (!CheckProperties.empty()) {
    std::string checkErr;
    if (!parseSifaPropertySpecs(CheckProperties.getValue(), requestedProps,
                                checkErr)) {
      errs() << "Error: " << checkErr << "\n";
      return 1;
    }
    if (ErrorLocations || ReachabilityOnly || !BlockLabel.empty()) {
      errs() << "Error: --check cannot be combined with --error-locations, "
                "--reachability, or --block\n";
      return 1;
    }
  }

  std::vector<Function *> entryMutFuncs;
  std::vector<const Function *> entryFuncs;
  if (Interprocedural && !EntryNames.empty()) {
    SmallVector<StringRef, 4> names;
    StringRef(EntryNames.getValue()).split(names, ',');
    for (StringRef raw : names) {
      StringRef name = raw.trim();
      if (name.empty())
        continue;
      Function *EF = module->getFunction(name);
      if (!EF) {
        errs() << "Error: Entry function '" << name << "' not found\n";
        return 1;
      }
      if (!EF->isDeclaration() && !materializeFunction(*EF, argv[0]))
        return 1;
      if (EF->isDeclaration() || EF->empty()) {
        errs() << "Error: Entry function '" << name
               << "' has no body (declaration or empty)\n";
        return 1;
      }
      entryMutFuncs.push_back(EF);
      entryFuncs.push_back(EF);
    }
    if (entryFuncs.empty()) {
      errs() << "Error: --entry did not specify any valid entry function\n";
      return 1;
    }
  }

  Function *targetFunc = nullptr;
  if (!FunctionName.empty()) {
    targetFunc = module->getFunction(FunctionName);
    if (!targetFunc) {
      errs() << "Error: Function '" << FunctionName.getValue()
             << "' not found\n";
      return 1;
    }
    if (!targetFunc->isDeclaration() &&
        !materializeFunction(*targetFunc, argv[0])) {
      return 1;
    }
  } else if (!entryMutFuncs.empty()) {
    targetFunc = entryMutFuncs.front();
  } else {
    targetFunc = module->getFunction("main");
    if (targetFunc && !targetFunc->isDeclaration()) {
      if (!materializeFunction(*targetFunc, argv[0]))
        return 1;
    }
    if (!targetFunc || targetFunc->isDeclaration() || targetFunc->empty()) {
      targetFunc = nullptr;
      for (auto &F : *module) {
        if (!F.isDeclaration()) {
          if (!materializeFunction(F, argv[0]))
            return 1;
          if (!F.empty()) {
            targetFunc = &F;
            break;
          }
        }
      }
    }
    if (!targetFunc) {
      errs() << "Error: Function 'main' (or any defined function) not found\n";
      return 1;
    }
  }

  if (Interprocedural && entryFuncs.empty()) {
    entryMutFuncs.push_back(targetFunc);
    entryFuncs.push_back(targetFunc);
  }

  const bool enablePreprocess = PreprocessOpt && !NoPreprocessOpt;
  if (enablePreprocess) {
    if (!materializeAllModule(*module, argv[0]))
      return 1;
    lotus::verification::transform::VerificationPreprocessOptions preOpts;
    preOpts.enable = true;
    preOpts.devirtualize = DevirtOpt;
    preOpts.peelLoops = PeelLoopsOpt;
    preOpts.lowerUnsignedICmp = LowerUnsignedICmpOpt;
    preOpts.aliasAnalysis = AliasAnalysisOpt.getValue();
    lotus::verification::transform::preprocessVerificationModule(*module,
                                                                 preOpts);
  }

  if (ListBlocks) {
    if (targetFunc->isDeclaration()) {
      outs() << "  (declaration - no basic blocks)\n";
      return 0;
    }
    unsigned idx = 0;
    for (auto &BB : *targetFunc) {
      outs() << "  [" << idx++ << "] "
             << (BB.hasName() ? BB.getName() : "(unnamed)") << "\n";
    }
    return 0;
  }

  if (!ErrorLocations && (targetFunc->isDeclaration() || targetFunc->empty())) {
    errs() << "Error: Function '" << targetFunc->getName()
           << "' has no body (declaration or empty)\n";
    return 1;
  }

  SifaEngineKind selectedEngine = SifaEngineKind::Regex;
  {
    StringRef engStr = StringRef(EngineOpt.getValue()).trim();
    if (engStr.empty() || engStr.equals_insensitive("regex") ||
        engStr.equals_insensitive("regexdag")) {
      selectedEngine = SifaEngineKind::Regex;
    } else if (engStr.equals_insensitive("wto")) {
      selectedEngine = SifaEngineKind::Wto;
    } else {
      errs() << "Error: unknown --engine '" << EngineOpt.getValue()
             << "'. Expected 'regex' or 'wto'.\n";
      return 1;
    }
  }

  SifaOptions sifaOpts;
  sifaOpts.logLevel = logLevel;
  sifaOpts.engine = selectedEngine;
  sifaOpts.loopWidenDelay = LoopWidenDelayOpt.getValue();
  sifaOpts.enableNarrowing = !NoNarrowingOpt.getValue();
  sifaOpts.narrowingIterations = NarrowingIterationsOpt.getValue();
  sifaOpts.useLoopThresholds = !NoThresholdsOpt.getValue();
  sifaOpts.callStringDepth = CallStringDepthOpt.getValue();
  sifaOpts.maxCallCacheEntries =
      std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
  sifaOpts.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
  try {
    if (!requestedProps.empty()) {
      if (UseSymAbs) {
        std::string domainErr;
        if (!validateSymAbsDomainSpec(DomainOpt.getValue(), domainErr)) {
          errs() << "Error: " << domainErr << "\n";
          return 1;
        }
        if (WideningFrequency.getNumOccurrences() > 0 &&
            WideningFrequency.getValue() <= 0) {
          errs() << "Error: --widening-frequency must be >= 1\n";
          return 1;
        }
      } else {
        StringRef domSpec = StringRef(DomainOpt.getValue()).trim();
        const bool okNative =
            domSpec.empty() ||
            domSpec.equals_insensitive("Interval") ||
            domSpec.equals_insensitive("Octagon") ||
            domSpec.equals_insensitive("PackedOctagon") ||
            domSpec.equals_insensitive("Wrapped") ||
            domSpec.equals_insensitive("WrappedInterval") ||
            domSpec.equals_insensitive("SplitWrapped") ||
            domSpec.equals_insensitive("SplitWrappedInterval") ||
            domSpec.equals_insensitive("KnownBits") ||
            domSpec.equals_insensitive("TNum") ||
            domSpec.equals_insensitive("SplitWrappedKnownBits") ||
            domSpec.equals_insensitive("SplitWrappedCongruence") ||
            domSpec.equals_insensitive("Congruence") ||
            domSpec.equals_insensitive("Gauge") ||
            domSpec.equals_insensitive("GaugeCongruence") ||
            domSpec.equals_insensitive("GaugeSplitWrapped") ||
            domSpec.equals_insensitive("IntervalCongruence") ||
            domSpec.equals_insensitive("WrappedCongruence") ||
            domSpec.equals_insensitive("OctagonCongruence") ||
            domSpec.equals_insensitive("OctagonSplitWrapped") ||
            domSpec.equals_insensitive("PackedOctagonSplitWrapped") ||
            domSpec.equals_insensitive("OctagonSplitWrappedKnownBits") ||
            domSpec.equals_insensitive("PackedOctagonSplitWrappedKnownBits") ||
            domSpec.equals_insensitive("Sign") ||
            domSpec.equals_insensitive("SignExplicitValue") ||
            domSpec.equals_insensitive("TermSplitWrapped") ||
            domSpec.equals_insensitive("PartitionedInterval") ||
            domSpec.equals_insensitive("PartitionedSplitWrapped") ||
            domSpec.equals_insensitive("MemoryPackedOctagon") ||
            domSpec.equals_insensitive("Uninitialized") ||
            domSpec.equals_insensitive("Lifetime") ||
            domSpec.equals_insensitive("Eq") ||
            domSpec.equals_insensitive("ExplicitValue") ||
            domSpec.equals_insensitive("both");
        if (!okNative) {
          errs() << "Error: unknown native abstract domain '"
                 << DomainOpt.getValue()
                 << "'. Use --list-domains to see supported native domains.\n";
          return 1;
        }
      }

      if (Interprocedural) {
        if (!materializeClosure(*module, entryMutFuncs, /*recursive=*/true,
                                argv[0])) {
          return 1;
        }
      }

      SifaPropertyOptions propOpts;
      propOpts.useSymAbs = UseSymAbs;
      propOpts.interprocedural = Interprocedural;
      propOpts.engine = selectedEngine;
      propOpts.aliasAnalysis = AliasAnalysisOpt.getValue();
      propOpts.loopWidenDelay = LoopWidenDelayOpt.getValue();
      propOpts.enableNarrowing = !NoNarrowingOpt.getValue();
      propOpts.narrowingIterations = NarrowingIterationsOpt.getValue();
      propOpts.useLoopThresholds = !NoThresholdsOpt.getValue();
      propOpts.enableBackwardRefinement = BackwardRefinementOpt.getValue();
      propOpts.backwardRefinementDepth = BackwardRefinementDepthOpt.getValue();
      propOpts.callStringDepth = CallStringDepthOpt.getValue();
      propOpts.maxCallCacheEntries =
          std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
      propOpts.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
      propOpts.logLevel = logLevel;
      propOpts.symAbsOptions.abstractDomain = DomainOpt.getValue();
      propOpts.symAbsOptions.representAllInstructions =
          (RepresentAll.getNumOccurrences() > 0) ? RepresentAll.getValue()
                                                 : true;
      propOpts.symAbsOptions.wideningDelay =
          WideningDelay.getNumOccurrences() ? WideningDelay.getValue() : 20;
      propOpts.symAbsOptions.wideningFrequency = WideningFrequency.getValue();
      propOpts.symAbsOptions.solverTimeoutMs = SymAbsSolverTimeoutMs.getValue();
      propOpts.symAbsOptions.validateLlvmSubset = !NoValidateSubset;
      propOpts.symAbsOptions.logLevel = logLevel;
      if (logLevel >= SifaLogLevel::Progress)
        propOpts.symAbsOptions.progressStream = &errs();

      const Function *filterFn =
          (Interprocedural && FunctionName.getNumOccurrences() == 0)
              ? nullptr
              : targetFunc;

      auto runAndPrintProps = [&](const std::string &domLabel) {
        propOpts.abstractDomain = domLabel;
        PropertyCheckReport report =
            Interprocedural
                ? analyzeInterproceduralProperties(*module, entryFuncs,
                                                   requestedProps, propOpts,
                                                   filterFn)
                : analyzeFunctionProperties(*module, *targetFunc,
                                            requestedProps, propOpts);
        outs() << "Abstract domain(s): " << domLabel << "\n";
        report.print(outs(), CheckVerbose || Verbose);
      };

      if (!UseSymAbs &&
          StringRef(DomainOpt.getValue()).trim().equals_insensitive("both")) {
        runAndPrintProps("Interval");
        runAndPrintProps("Octagon");
      } else {
        runAndPrintProps(DomainOpt.getValue());
      }

      outs() << "Sifa analysis completed successfully.\n";
      return 0;
    }

    if (UseSymAbs) {
      std::string domainErr;
      if (!validateSymAbsDomainSpec(DomainOpt.getValue(), domainErr)) {
        errs() << "Error: " << domainErr << "\n";
        return 1;
      }
      if (WideningFrequency.getNumOccurrences() > 0 &&
          WideningFrequency.getValue() <= 0) {
        errs() << "Error: --widening-frequency must be >= 1\n";
        return 1;
      }

      SifaSymAbsOptions options;
      options.abstractDomain = DomainOpt.getValue();
      options.engine = selectedEngine;
      options.representAllInstructions = RepresentAll;
      options.wideningDelay =
          WideningDelay.getNumOccurrences() ? WideningDelay.getValue() : 20;
      options.wideningFrequency = WideningFrequency.getValue();
      options.solverTimeoutMs = SymAbsSolverTimeoutMs.getValue();
      options.validateLlvmSubset = !NoValidateSubset;
      options.aliasAnalysis = AliasAnalysisOpt.getValue();
      options.useRegionModel =
          !isAliasAnalysisOff(AliasAnalysisOpt.getValue()) &&
          (AliasAnalysisOpt.getNumOccurrences() > 0 ||
           specContainsToken(DomainOpt.getValue(), "RegionValues"));
      options.callStringDepth = CallStringDepthOpt.getValue();
      options.maxCallCacheEntries =
          std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
      options.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
      options.loopWidenDelay = LoopWidenDelayOpt.getValue();
      options.enableNarrowing = !NoNarrowingOpt.getValue();
      options.narrowingIterations = NarrowingIterationsOpt.getValue();
      options.logLevel = logLevel;
      if (logLevel >= SifaLogLevel::Progress)
        options.progressStream = &errs();

      if (Interprocedural && ErrorLocations) {
        if (!materializeAllModule(*module, argv[0]))
          return 1;
      } else {
        std::vector<Function *> roots =
            Interprocedural ? entryMutFuncs : std::vector<Function *>{targetFunc};
        if (!materializeClosure(*module, roots, Interprocedural, argv[0])) {
          return 1;
        }
      }

      auto reportSymAbs = [&](const std::string &label, SymAbsState state) {
        if (ReachabilityOnly) {
          bool reachable = state && !state->isBottom();
          outs() << label
                 << (reachable ? " is reachable\n" : " is not reachable\n");
          return;
        }
        if (!state || state->isBottom()) {
          outs() << label << ": "
                 << (!state ? "unreachable (bottom)" : "bottom") << "\n";
          return;
        }
        outs() << label << ": state (top/non-bottom)\n";
        outs() << "Final invariant:\n";
        symabs_ai::PrettyPrinter pp(/*output_html=*/Verbose);
        state->prettyPrint(pp);
        outs() << pp.str() << "\n";
      };

      if (Interprocedural && ErrorLocations) {
        std::vector<CallGraph::LOI> lois =
            CallGraph::gatherErrorLocations(*module);
        if (lois.empty()) {
          outs() << "Abstract domain(s): " << options.abstractDomain << "\n";
          outs() << "No error locations found.\n";
          outs() << "Sifa analysis completed successfully.\n";
          return 0;
        }

        bool hasInvoke = false;
        for (Function &F : *module) {
          if (F.isDeclaration() || F.empty())
            continue;
          for (BasicBlock &BB : F) {
            if (isa<InvokeInst>(BB.getTerminator())) {
              hasInvoke = true;
              break;
            }
          }
          if (hasInvoke)
            break;
        }

        symabs_ai::configparser::Config cfg;
        cfg.set("ModuleContext", "Recursive", hasInvoke);
        if (hasInvoke) {
          cfg.set("ModuleContext", "MaxRecursionDepth", -1);
          cfg.set("ModuleContext", "MaxSummaryBlocks", 0);
        }
        cfg.set("Analyzer", "Variant", options.analyzerVariant);
        cfg.set("AbstractDomain", "Variant", options.abstractDomain);
        cfg.set("FunctionContext", "RepresentAllInstructions",
                options.representAllInstructions);
        const bool aaOff = isAliasAnalysisOff(options.aliasAnalysis);
        const bool hasRegionValues =
            specContainsToken(options.abstractDomain, "RegionValues");
        const bool useRegionModel =
            hasRegionValues || (options.useRegionModel && !aaOff);
        std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
        std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
        if (!aaOff && (useRegionModel || options.useRegionModel)) {
          aa = symabs_ai::createVerificationAliasAnalysis(*module,
                                                          options.aliasAnalysis);
          oracle =
              std::make_unique<symabs_ai::HeapRegionOracle>(*module, aa.get());
        }
        if (useRegionModel) {
          cfg.set("MemoryModel", "Variant", llvm::StringRef("RegionModel"));
          cfg.set("AliasAnalysis", "Variant", options.aliasAnalysis);
          if (entryMutFuncs.size() == 1 && entryMutFuncs.front() &&
              entryMutFuncs.front()->getName() == "main") {
            cfg.set("RegionModel", "SeedEntryGlobals", true);
          }
        } else {
          llvm::SmallVector<llvm::StringRef, 8> domParts;
          llvm::StringRef(options.abstractDomain).split(domParts, ',');
          for (llvm::StringRef part : domParts) {
            llvm::StringRef trimmed = part.trim();
            if (trimmed == "ValidRegion" || trimmed == "ConstRegion" ||
                trimmed == "VarRegion" || trimmed == "MemRegion" ||
                trimmed == "NoAlias") {
              cfg.set("MemoryModel", "Variant", llvm::StringRef("BlockModel"));
              break;
            }
          }
        }
        if (options.wideningDelay >= 0)
          cfg.set("Analyzer", "WideningDelay", options.wideningDelay);
        if (options.wideningFrequency >= 1)
          cfg.set("Analyzer", "WideningFrequency", options.wideningFrequency);
        cfg.set("Analyzer", "SolverTimeoutMs", options.solverTimeoutMs);
        cfg.set("Analyzer", "TransfCacheSize", options.transfCacheSize);

        symabs_ai::ModuleContext mctx(module.get(), cfg);
        if (oracle)
          mctx.setHeapRegionOracle(oracle.get());
        auto rootFctx = mctx.createFunctionContext(entryMutFuncs.front());
        auto fragDecomp =
            symabs_ai::FragmentDecomposition::For(*rootFctx);
        symabs_ai::DomainConstructor domCtor(rootFctx->getConfig());
        auto analyzer =
            symabs_ai::Analyzer::New(*rootFctx, fragDecomp, domCtor);
        SifaSymAbsDomain symDom(*rootFctx, domCtor, *analyzer);
        NeverFluid<SymAbsState> fluid;
        SifaStats stats;
        LoopFixpointOptions loopOpts;
        loopOpts.widenDelay = options.loopWidenDelay;
        loopOpts.enableNarrowing = options.enableNarrowing;
        loopOpts.narrowingIterations = options.narrowingIterations;
        CallSummarizerOptions callOpts;
        callOpts.callStringDepth = options.callStringDepth;
        callOpts.maxCacheEntriesPerCallee = options.maxCallCacheEntries;
        callOpts.widenDelay = options.loopWidenDelay;
        callOpts.analyzeRecursiveFunctions = options.analyzeRecursiveFunctions;
        SymAbsContextCallSummarizer summarizer(
            *module, symDom, fluid, callOpts, loopOpts, selectedEngine);
        symDom.setContextSensitiveCallSummaries(true);
        symDom.setReturnSummaryResolver(
            [&](const llvm::CallBase &call,
                const symabs_ai::FunctionContext &callerFctx,
                const symabs_ai::ValueMapping &vmOut,
                const llvm::Function *callee,
                const symabs_ai::AbstractValue *summaryToken) {
              return summarizer.resolveReturnConstraint(
                  call, callerFctx, vmOut, callee, summaryToken);
            });

        SymAbsState initSymState = symDom.top();
        if (entryFuncs.size() == 1) {
          symabs_ai::domains::seedEntryGlobalsInAbstractState(
              initSymState.get(), *rootFctx);
        }
        MapBasedStorage<const BasicBlock *, SymAbsState> storage;
        if (selectedEngine == SifaEngineKind::Wto) {
          WtoIcfgInterpreter<SymAbsState> icfg(
              *module, entryFuncs, lois, stats, symDom, fluid, initSymState,
              oracle.get(), loopOpts, callOpts);
          icfg.setCallSummarizerFactory([&](WtoInterpreter<SymAbsState> &) {
            return std::unique_ptr<ICallSummarizer<SymAbsState>>(
                new ForwardingSymAbsCallSummarizer(summarizer));
          });
          icfg.interpret(storage);
        } else {
          IcfgInterpreter<SymAbsState> icfg(*module, entryFuncs, lois, stats,
                                            symDom, fluid, initSymState,
                                            oracle.get());
          icfg.setLoopFixpointOptions(loopOpts);
          icfg.setCallSummarizerOptions(callOpts);
          icfg.setCallSummarizerFactory(
              [&](DagInterpreter<Transition, SymAbsState> &) {
                return std::unique_ptr<ICallSummarizer<SymAbsState>>(
                    new ForwardingSymAbsCallSummarizer(summarizer));
              });
          icfg.interpret(storage);
        }
        symDom.setReturnSummaryResolver({});
        outs() << "Abstract domain(s): " << options.abstractDomain << "\n";
        for (const auto &loi : lois) {
          auto it = storage.getMap().find(loi.second);
          SymAbsState st =
              (it != storage.getMap().end()) ? it->second : symDom.bottom();
          reportSymAbs("Error location " + formatLoiLabel(loi), std::move(st));
        }
      } else if (Interprocedural) {
        outs() << "Abstract domain(s): " << options.abstractDomain << "\n";
        if (!BlockLabel.empty()) {
          BasicBlock *targetBlock =
              findBlock(*targetFunc, BlockLabel.getValue());
          if (!targetBlock) {
            errs() << "Error: block '" << BlockLabel.getValue()
                   << "' not found\n";
            return 1;
          }
          SymAbsState state = analyzeSymAbsInterproceduralTo(
              *module, entryFuncs, *targetFunc, *targetBlock, options);
          reportSymAbs("Block " + BlockLabel.getValue(), std::move(state));
        } else {
          reportSymAbs("Return",
                       analyzeSymAbsInterproceduralToReturn(
                           *module, entryFuncs, *targetFunc, options));
        }
      } else {
        unsigned nBlocks = 0;
        for (auto &BB : *targetFunc)
          (void)BB, ++nBlocks;
        outs() << "Abstract domain(s): " << options.abstractDomain << "\n";
        SifaLogger::progress("Analyzing (SymAbs/SMT) function '" +
                             targetFunc->getName().str() + "' (" +
                             std::to_string(nBlocks) +
                             " blocks, domain: " + options.abstractDomain +
                             ")");

        if (!BlockLabel.empty()) {
          BasicBlock *targetBlock =
              findBlock(*targetFunc, BlockLabel.getValue());
          if (!targetBlock) {
            errs() << "Error: block '" << BlockLabel.getValue()
                   << "' not found\n";
            return 1;
          }
          SymAbsState state =
              analyzeSymAbsTo(*module, *targetFunc, *targetBlock, options);
          reportSymAbs("Block " + BlockLabel.getValue(), std::move(state));
        } else {
          reportSymAbs("Return",
                       analyzeSymAbsToReturn(*module, *targetFunc, options));
        }
      }
    } else {
      StringRef domSpec = StringRef(DomainOpt.getValue()).trim();
      const bool isPureReachability =
          ReachabilityOnly && DomainOpt.getNumOccurrences() == 0;
      const bool isInterval =
          !isPureReachability &&
          (domSpec.empty() || domSpec.equals_insensitive("Interval"));
      const bool isOctagon =
          !isPureReachability && domSpec.equals_insensitive("Octagon");
      const bool isPackedOctagon =
          !isPureReachability && domSpec.equals_insensitive("PackedOctagon");
      const bool isWrapped =
          !isPureReachability &&
          (domSpec.equals_insensitive("Wrapped") ||
           domSpec.equals_insensitive("WrappedInterval"));
      const bool isSplitWrapped =
          !isPureReachability &&
          (domSpec.equals_insensitive("SplitWrapped") ||
           domSpec.equals_insensitive("SplitWrappedInterval"));
      const bool isKnownBits =
          !isPureReachability &&
          (domSpec.equals_insensitive("KnownBits") ||
           domSpec.equals_insensitive("TNum"));
      const bool isSplitWrappedKB =
          !isPureReachability &&
          domSpec.equals_insensitive("SplitWrappedKnownBits");
      const bool isSplitWrappedCong =
          !isPureReachability &&
          domSpec.equals_insensitive("SplitWrappedCongruence");
      const bool isCongruence =
          !isPureReachability && domSpec.equals_insensitive("Congruence");
      const bool isGauge =
          !isPureReachability && domSpec.equals_insensitive("Gauge");
      const bool isGaugeCong =
          !isPureReachability && domSpec.equals_insensitive("GaugeCongruence");
      const bool isGaugeSW =
          !isPureReachability &&
          domSpec.equals_insensitive("GaugeSplitWrapped");
      const bool isIntervalCong =
          !isPureReachability &&
          domSpec.equals_insensitive("IntervalCongruence");
      const bool isWrappedCong =
          !isPureReachability &&
          domSpec.equals_insensitive("WrappedCongruence");
      const bool isOctagonCong =
          !isPureReachability &&
          domSpec.equals_insensitive("OctagonCongruence");
      const bool isOctagonSW =
          !isPureReachability &&
          domSpec.equals_insensitive("OctagonSplitWrapped");
      const bool isPackedOctagonSW =
          !isPureReachability &&
          domSpec.equals_insensitive("PackedOctagonSplitWrapped");
      const bool isOctagonSWKB =
          !isPureReachability &&
          domSpec.equals_insensitive("OctagonSplitWrappedKnownBits");
      const bool isPackedOctagonSWKB =
          !isPureReachability &&
          domSpec.equals_insensitive("PackedOctagonSplitWrappedKnownBits");
      const bool isSign =
          !isPureReachability && domSpec.equals_insensitive("Sign");
      const bool isSignExplicit =
          !isPureReachability &&
          domSpec.equals_insensitive("SignExplicitValue");
      const bool isTermSW =
          !isPureReachability &&
          domSpec.equals_insensitive("TermSplitWrapped");
      const bool isPartitionedInterval =
          !isPureReachability &&
          domSpec.equals_insensitive("PartitionedInterval");
      const bool isPartitionedSW =
          !isPureReachability &&
          domSpec.equals_insensitive("PartitionedSplitWrapped");
      const bool isMemoryPackedOctagon =
          !isPureReachability &&
          domSpec.equals_insensitive("MemoryPackedOctagon");
      const bool isUninitialized =
          !isPureReachability && domSpec.equals_insensitive("Uninitialized");
      const bool isLifetime =
          !isPureReachability && domSpec.equals_insensitive("Lifetime");
      const bool isEq = !isPureReachability && domSpec.equals_insensitive("Eq");
      const bool isExplicit =
          !isPureReachability && domSpec.equals_insensitive("ExplicitValue");
      const bool isBoth =
          !isPureReachability && domSpec.equals_insensitive("both");

      if (!isPureReachability && !isInterval && !isOctagon &&
          !isPackedOctagon && !isWrapped && !isSplitWrapped && !isKnownBits &&
          !isSplitWrappedKB && !isSplitWrappedCong && !isCongruence &&
          !isGauge && !isGaugeCong && !isGaugeSW && !isIntervalCong &&
          !isWrappedCong && !isOctagonCong && !isOctagonSW &&
          !isPackedOctagonSW && !isOctagonSWKB && !isPackedOctagonSWKB &&
          !isSign && !isSignExplicit && !isTermSW &&
          !isPartitionedInterval && !isPartitionedSW &&
          !isMemoryPackedOctagon && !isUninitialized && !isLifetime && !isEq &&
          !isExplicit && !isBoth) {
        errs() << "Error: unknown native abstract domain '" << DomainOpt.getValue()
               << "'. Use --list-domains to see supported native domains.\n";
        return 1;
      }

      if (Interprocedural) {
        if (ErrorLocations) {
          if (!materializeAllModule(*module, argv[0]))
            return 1;
        } else {
          if (!materializeClosure(*module, entryMutFuncs, /*recursive=*/true,
                                  argv[0]))
            return 1;
        }
      }

      std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
      std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
      if (!isPureReachability &&
          !isAliasAnalysisOff(AliasAnalysisOpt.getValue())) {
        aa = symabs_ai::createVerificationAliasAnalysis(
            *module, AliasAnalysisOpt.getValue());
        oracle =
            std::make_unique<symabs_ai::HeapRegionOracle>(*module, aa.get());
        sifaOpts.aliasAnalysis = aa.get();
        sifaOpts.regionOracle = oracle.get();
      }

      BasicBlock *targetBlock = nullptr;
      if (!BlockLabel.empty()) {
        targetBlock = findBlock(*targetFunc, BlockLabel.getValue());
        if (!targetBlock) {
          errs() << "Error: block '" << BlockLabel.getValue()
                 << "' not found\n";
          return 1;
        }
      }

      unsigned nBlocks = 0;
      for (auto &BB : *targetFunc)
        (void)BB, ++nBlocks;
      SifaLogger::progress(
          std::string(Interprocedural ? "Analyzing interprocedurally"
                                      : "Analyzing (instruction transfer, no SMT)") +
          " function '" + targetFunc->getName().str() + "' (" +
          std::to_string(nBlocks) + " blocks, domain: " +
          (isPureReachability ? "Reachability" : domSpec.str()) + ")");

      auto label = BlockLabel.empty() ? std::string("Return")
                                      : "Block " + BlockLabel.getValue();
      auto reportNative = [&](const std::string &lbl, bool bottom, auto &state,
                              const char *dom) {
        if (ReachabilityOnly) {
          outs() << lbl
                 << (bottom ? " is not reachable\n" : " is reachable\n");
          return;
        }
        if (bottom) {
          outs() << lbl << ": unreachable (bottom)\n";
          return;
        }
        outs() << lbl << ": state (" << dom << " domain)\n";
        state.print(outs());
      };

      std::vector<CallGraph::LOI> errorLois;
      if (Interprocedural && ErrorLocations)
        errorLois = CallGraph::gatherErrorLocations(*module);

      auto runNewNativeDomain = [&](const auto &dom, const auto &initial,
                                    const char *domName, auto &&printer) {
        using DomT = std::decay_t<decltype(dom)>;
        using StateT = std::decay_t<decltype(initial)>;
        if (Interprocedural && ErrorLocations) {
          runInterproceduralErrorLocations<DomT, StateT>(
              *module, entryFuncs, errorLois, dom, initial, domName,
              ReachabilityOnly, sifaOpts, printer, oracle.get());
        } else if (Interprocedural) {
          StateT state =
              targetBlock
                  ? analyzeInterproceduralTo<StateT>(*module, entryFuncs,
                                                     *targetFunc, *targetBlock,
                                                     initial, dom, sifaOpts)
                  : analyzeInterproceduralToReturn<StateT>(
                        *module, entryFuncs, *targetFunc, initial, dom,
                        sifaOpts);
          printer(label, state);
        } else {
          StateT state =
              targetBlock
                  ? analyzeTo<StateT>(*targetFunc, *targetBlock, initial, dom,
                                      sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc, initial, dom, sifaOpts);
          printer(label, state);
        }
      };

      if (isSplitWrapped) {
        SplitWrappedIntervalDomain dom(nullptr, aa.get(), oracle.get());
        runNewNativeDomain(
            dom, SplitWrappedIntervalState(false), "split-wrapped",
            [&](const std::string &lbl, const SplitWrappedIntervalState &st) {
              reportNative(lbl, dom.isBottom(st), st, "split-wrapped");
            });
      }
      if (isKnownBits) {
        KnownBitsDomain dom(nullptr, aa.get(), oracle.get());
        runNewNativeDomain(
            dom, KnownBitsState(false), "known-bits",
            [&](const std::string &lbl, const KnownBitsState &st) {
              reportNative(lbl, dom.isBottom(st), st, "known-bits");
            });
      }
      if (isSplitWrappedKB) {
        ReducedSplitWrappedKnownBitsDomain dom(nullptr, aa.get(), oracle.get());
        runNewNativeDomain(
            dom, ReducedSplitWrappedKnownBitsState(false),
            "split-wrapped+known-bits",
            [&](const std::string &lbl,
                const ReducedSplitWrappedKnownBitsState &st) {
              reportNative(lbl, dom.isBottom(st), st,
                           "split-wrapped+known-bits");
            });
      }
      if (isSplitWrappedCong) {
        SplitWrappedIntervalDomain swDom(nullptr, aa.get(), oracle.get());
        CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
        SplitWrappedCongruenceDomain dom(swDom, cDom);
        using S = SplitWrappedCongruenceDomain::State;
        runNewNativeDomain(
            dom, dom.top(), "split-wrapped+congruence",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.first,
                           "split-wrapped+congruence");
            });
      }
      if (isPackedOctagon) {
        PackedOctagonDomain dom(nullptr, aa.get(), oracle.get());
        runNewNativeDomain(
            dom, PackedOctagonState(false), "packed-octagon",
            [&](const std::string &lbl, const PackedOctagonState &st) {
              reportNative(lbl, dom.isBottom(st), st, "packed-octagon");
            });
      }
      if (isOctagonSW) {
        OctagonDomain oDom(nullptr, aa.get(), oracle.get());
        SplitWrappedIntervalDomain swDom(nullptr, aa.get(), oracle.get());
        OctagonSplitWrappedDomain dom(oDom, swDom);
        using S = OctagonSplitWrappedDomain::State;
        runNewNativeDomain(
            dom, dom.top(), "octagon+split-wrapped",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.first,
                           "octagon+split-wrapped");
            });
      }
      if (isPackedOctagonSW) {
        PackedOctagonDomain poDom(nullptr, aa.get(), oracle.get());
        SplitWrappedIntervalDomain swDom(nullptr, aa.get(), oracle.get());
        PackedOctagonSplitWrappedDomain dom(poDom, swDom);
        using S = PackedOctagonSplitWrappedDomain::State;
        runNewNativeDomain(
            dom, dom.top(), "packed-octagon+split-wrapped",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.first,
                           "packed-octagon+split-wrapped");
            });
      }
      if (isOctagonSWKB) {
        OctagonDomain oDom(nullptr, aa.get(), oracle.get());
        ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa.get(),
                                                   oracle.get());
        OctagonSplitWrappedKnownBitsDomain dom(oDom, swkbDom);
        using S = OctagonSplitWrappedKnownBitsDomain::State;
        runNewNativeDomain(
            dom, dom.top(), "octagon+split-wrapped+known-bits",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.first,
                           "octagon+split-wrapped+known-bits");
            });
      }
      if (isPackedOctagonSWKB) {
        PackedOctagonDomain poDom(nullptr, aa.get(), oracle.get());
        ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa.get(),
                                                   oracle.get());
        PackedOctagonSplitWrappedKnownBitsDomain dom(poDom, swkbDom);
        using S = PackedOctagonSplitWrappedKnownBitsDomain::State;
        runNewNativeDomain(
            dom, dom.top(), "packed-octagon+split-wrapped+known-bits",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.first,
                           "packed-octagon+split-wrapped+known-bits");
            });
      }
      if (isGaugeSW) {
        GaugeDomain gDom(nullptr, aa.get(), oracle.get());
        SplitWrappedIntervalDomain swDom(nullptr, aa.get(), oracle.get());
        GaugeSplitWrappedDomain dom(gDom, swDom);
        using S = GaugeSplitWrappedDomain::State;
        runNewNativeDomain(
            dom, dom.top(), "gauge+split-wrapped",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.first,
                           "gauge+split-wrapped");
            });
      }
      if (isSign) {
        SignDomain dom(nullptr, aa.get(), oracle.get());
        runNewNativeDomain(
            dom, SignState(false), "sign",
            [&](const std::string &lbl, const SignState &st) {
              reportNative(lbl, dom.isBottom(st), st, "sign");
            });
      }
      if (isSignExplicit) {
        ReducedSignExplicitValueDomain dom(nullptr, aa.get(), oracle.get());
        runNewNativeDomain(
            dom, ReducedSignExplicitValueState(false), "sign+explicit-value",
            [&](const std::string &lbl,
                const ReducedSignExplicitValueState &st) {
              reportNative(lbl, dom.isBottom(st), st, "sign+explicit-value");
            });
      }
      if (isTermSW) {
        EqDomain eqDom(nullptr, aa.get(), oracle.get());
        SplitWrappedIntervalDomain swDom(nullptr, aa.get(), oracle.get());
        TermNumericDomain<SplitWrappedIntervalDomain> dom(eqDom, swDom);
        using S = TermNumericDomain<SplitWrappedIntervalDomain>::State;
        runNewNativeDomain(
            dom, dom.top(), "term+split-wrapped",
            [&](const std::string &lbl, const S &st) {
              reportNative(lbl, dom.isBottom(st), st.second,
                           "term+split-wrapped");
            });
      }
      if (isPartitionedInterval) {
        IntervalDomain baseDom(nullptr, aa.get(), oracle.get());
        PartitionedIntervalDomain dom(baseDom);
        runNewNativeDomain(
            dom, dom.top(), "partitioned-interval",
            [&](const std::string &lbl, const PartitionedIntervalState &st) {
              reportNative(lbl, dom.isBottom(st), st, "partitioned-interval");
            });
      }
      if (isPartitionedSW) {
        SplitWrappedIntervalDomain baseDom(nullptr, aa.get(), oracle.get());
        PartitionedSplitWrappedDomain dom(baseDom);
        runNewNativeDomain(
            dom, dom.top(), "partitioned-split-wrapped",
            [&](const std::string &lbl,
                const PartitionedSplitWrappedState &st) {
              reportNative(lbl, dom.isBottom(st), st,
                           "partitioned-split-wrapped");
            });
      }
      if (isMemoryPackedOctagon) {
        PackedOctagonDomain baseDom(nullptr, aa.get(), oracle.get());
        MemoryPackedOctagonDomain dom(std::move(baseDom), oracle.get(),
                                      aa.get());
        runNewNativeDomain(
            dom, dom.top(), "memory-packed-octagon",
            [&](const std::string &lbl, const MemoryPackedOctagonState &st) {
              reportNative(lbl, dom.isBottom(st), st.base,
                           "memory-packed-octagon");
            });
      }
      if (isUninitialized) {
        UninitializedDomain dom(nullptr, aa.get(), oracle.get());
        UninitializedState init = dom.top();
        UninitializedDomain::seedGlobalInitializers(init, *module,
                                                    oracle.get());
        runNewNativeDomain(
            dom, init, "uninitialized",
            [&](const std::string &lbl, const UninitializedState &st) {
              reportNative(lbl, dom.isBottom(st), st, "uninitialized");
            });
      }
      if (isLifetime) {
        LifetimeDomain dom(nullptr, aa.get(), oracle.get());
        LifetimeState init = dom.top();
        LifetimeDomain::seedGlobals(init, *module, oracle.get());
        runNewNativeDomain(
            dom, init, "lifetime",
            [&](const std::string &lbl, const LifetimeState &st) {
              reportNative(lbl, dom.isBottom(st), st, "lifetime");
            });
      }

      if (Interprocedural && ErrorLocations) {
        const auto &lois = errorLois;
        if (isPureReachability) {
          ReachabilityDomain<Transition> dom;
          runInterproceduralErrorLocations<ReachabilityDomain<Transition>,
                                           bool>(
              *module, entryFuncs, lois, dom, true, "reachability", true,
              sifaOpts,
              [](const std::string &lbl, const bool &r) {
                outs() << lbl << (r ? " is reachable\n" : " is not reachable\n");
              },
              oracle.get());
        }
        if (isInterval || isBoth) {
          IntervalDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<IntervalDomain, IntervalState>(
              *module, entryFuncs, lois, dom, IntervalState(false), "interval",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const IntervalState &st) {
                reportNative(lbl, dom.isBottom(st), st, "interval");
              },
              oracle.get());
        }
        if (isOctagon || isBoth) {
          OctagonDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<OctagonDomain, OctagonState>(
              *module, entryFuncs, lois, dom, OctagonState(false), "octagon",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const OctagonState &st) {
                reportNative(lbl, dom.isBottom(st), st, "octagon");
              },
              oracle.get());
        }
        if (isEq) {
          EqDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<EqDomain, EqState>(
              *module, entryFuncs, lois, dom, EqState(false), "eq",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const EqState &st) {
                reportEqState(lbl, dom, st, ReachabilityOnly);
              },
              oracle.get());
        }
        if (isExplicit) {
          ExplicitValueDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<ExplicitValueDomain,
                                           ExplicitValueState>(
              *module, entryFuncs, lois, dom, ExplicitValueState(false),
              "explicit value", ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const ExplicitValueState &st) {
                reportExplicitState(lbl, dom, st, ReachabilityOnly);
              },
              oracle.get());
        }
        if (isWrapped) {
          WrappedIntervalDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<WrappedIntervalDomain,
                                           WrappedIntervalState>(
              *module, entryFuncs, lois, dom, WrappedIntervalState(false),
              "wrapped interval", ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const WrappedIntervalState &st) {
                reportNative(lbl, dom.isBottom(st), st, "wrapped");
              },
              oracle.get());
        }
        if (isCongruence) {
          CongruenceDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<CongruenceDomain, CongruenceState>(
              *module, entryFuncs, lois, dom, CongruenceState(false),
              "congruence", ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const CongruenceState &st) {
                reportNative(lbl, dom.isBottom(st), st, "congruence");
              },
              oracle.get());
        }
        if (isGauge) {
          GaugeDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<GaugeDomain, GaugeState>(
              *module, entryFuncs, lois, dom, GaugeState(false), "gauge",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const GaugeState &st) {
                reportNative(lbl, dom.isBottom(st), st, "gauge");
              },
              oracle.get());
        }
        if (isGaugeCong) {
          GaugeDomain iDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<GaugeDomain> dom(iDom, cDom);
          using S = ReducedNumericCongruenceDomain<GaugeDomain>::State;
          runInterproceduralErrorLocations<
              ReducedNumericCongruenceDomain<GaugeDomain>, S>(
              *module, entryFuncs, lois, dom, dom.top(), "gauge+congruence",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const S &st) {
                reportNative(lbl, dom.isBottom(st), st.first,
                             "gauge+congruence");
              },
              oracle.get());
        }
        if (isIntervalCong) {
          IntervalDomain iDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<IntervalDomain> dom(iDom, cDom);
          using S = ReducedNumericCongruenceDomain<IntervalDomain>::State;
          runInterproceduralErrorLocations<
              ReducedNumericCongruenceDomain<IntervalDomain>, S>(
              *module, entryFuncs, lois, dom, dom.top(), "interval+congruence",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const S &st) {
                reportNative(lbl, dom.isBottom(st), st.first,
                             "interval+congruence");
              },
              oracle.get());
        }
        if (isWrappedCong) {
          WrappedIntervalDomain wDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<WrappedIntervalDomain> dom(wDom, cDom);
          using S = ReducedNumericCongruenceDomain<WrappedIntervalDomain>::State;
          runInterproceduralErrorLocations<
              ReducedNumericCongruenceDomain<WrappedIntervalDomain>, S>(
              *module, entryFuncs, lois, dom, dom.top(), "wrapped+congruence",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const S &st) {
                reportNative(lbl, dom.isBottom(st), st.first,
                             "wrapped+congruence");
              },
              oracle.get());
        }
        if (isOctagonCong) {
          OctagonDomain oDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<OctagonDomain> dom(oDom, cDom);
          using S = ReducedNumericCongruenceDomain<OctagonDomain>::State;
          runInterproceduralErrorLocations<
              ReducedNumericCongruenceDomain<OctagonDomain>, S>(
              *module, entryFuncs, lois, dom, dom.top(), "octagon+congruence",
              ReachabilityOnly, sifaOpts,
              [&](const std::string &lbl, const S &st) {
                reportNative(lbl, dom.isBottom(st), st.first,
                             "octagon+congruence");
              },
              oracle.get());
        }
      } else if (Interprocedural) {
        if (isPureReachability) {
          ReachabilityDomain<Transition> dom;
          bool reachable =
              targetBlock
                  ? isReachableInterprocedural(*module, entryFuncs, *targetFunc,
                                               *targetBlock, sifaOpts)
                  : analyzeInterproceduralToReturn<bool>(
                        *module, entryFuncs, *targetFunc, true, dom, sifaOpts);
          outs() << label
                 << (reachable ? " is reachable\n" : " is not reachable\n");
        }
        if (isInterval || isBoth) {
          IntervalDomain dom(nullptr, aa.get(), oracle.get());
          IntervalState state =
              targetBlock
                  ? analyzeInterproceduralTo<IntervalState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        IntervalState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<IntervalState>(
                        *module, entryFuncs, *targetFunc, IntervalState(false),
                        dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "interval");
        }
        if (isOctagon || isBoth) {
          OctagonDomain dom(nullptr, aa.get(), oracle.get());
          OctagonState state =
              targetBlock
                  ? analyzeInterproceduralTo<OctagonState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        OctagonState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<OctagonState>(
                        *module, entryFuncs, *targetFunc, OctagonState(false),
                        dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "octagon");
        }
        if (isEq) {
          EqDomain dom(nullptr, aa.get(), oracle.get());
          EqState state =
              targetBlock
                  ? analyzeInterproceduralTo<EqState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        EqState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<EqState>(
                        *module, entryFuncs, *targetFunc, EqState(false), dom,
                        sifaOpts);
          reportEqState(label, dom, state, ReachabilityOnly);
        }
        if (isExplicit) {
          ExplicitValueDomain dom(nullptr, aa.get(), oracle.get());
          ExplicitValueState state =
              targetBlock
                  ? analyzeInterproceduralTo<ExplicitValueState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        ExplicitValueState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<ExplicitValueState>(
                        *module, entryFuncs, *targetFunc,
                        ExplicitValueState(false), dom, sifaOpts);
          reportExplicitState(label, dom, state, ReachabilityOnly);
        }
        if (isWrapped) {
          WrappedIntervalDomain dom(nullptr, aa.get(), oracle.get());
          WrappedIntervalState state =
              targetBlock
                  ? analyzeInterproceduralTo<WrappedIntervalState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        WrappedIntervalState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<WrappedIntervalState>(
                        *module, entryFuncs, *targetFunc,
                        WrappedIntervalState(false), dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "wrapped");
        }
        if (isCongruence) {
          CongruenceDomain dom(nullptr, aa.get(), oracle.get());
          CongruenceState state =
              targetBlock
                  ? analyzeInterproceduralTo<CongruenceState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        CongruenceState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<CongruenceState>(
                        *module, entryFuncs, *targetFunc,
                        CongruenceState(false), dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "congruence");
        }
        if (isGauge) {
          GaugeDomain dom(nullptr, aa.get(), oracle.get());
          GaugeState state =
              targetBlock
                  ? analyzeInterproceduralTo<GaugeState>(
                        *module, entryFuncs, *targetFunc, *targetBlock,
                        GaugeState(false), dom, sifaOpts)
                  : analyzeInterproceduralToReturn<GaugeState>(
                        *module, entryFuncs, *targetFunc, GaugeState(false),
                        dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "gauge");
        }
        if (isGaugeCong) {
          GaugeDomain iDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<GaugeDomain> dom(iDom, cDom);
          using S = ReducedNumericCongruenceDomain<GaugeDomain>::State;
          S state =
              targetBlock
                  ? analyzeInterproceduralTo<S>(*module, entryFuncs, *targetFunc,
                                                *targetBlock, dom.top(), dom,
                                                sifaOpts)
                  : analyzeInterproceduralToReturn<S>(
                        *module, entryFuncs, *targetFunc, dom.top(), dom,
                        sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "gauge+congruence");
        }
        if (isIntervalCong) {
          IntervalDomain iDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<IntervalDomain> dom(iDom, cDom);
          using S = ReducedNumericCongruenceDomain<IntervalDomain>::State;
          S state =
              targetBlock
                  ? analyzeInterproceduralTo<S>(*module, entryFuncs, *targetFunc,
                                                *targetBlock, dom.top(), dom,
                                                sifaOpts)
                  : analyzeInterproceduralToReturn<S>(
                        *module, entryFuncs, *targetFunc, dom.top(), dom,
                        sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "interval+congruence");
        }
        if (isWrappedCong) {
          WrappedIntervalDomain wDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<WrappedIntervalDomain> dom(wDom, cDom);
          using S = ReducedNumericCongruenceDomain<WrappedIntervalDomain>::State;
          S state =
              targetBlock
                  ? analyzeInterproceduralTo<S>(*module, entryFuncs, *targetFunc,
                                                *targetBlock, dom.top(), dom,
                                                sifaOpts)
                  : analyzeInterproceduralToReturn<S>(
                        *module, entryFuncs, *targetFunc, dom.top(), dom,
                        sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "wrapped+congruence");
        }
        if (isOctagonCong) {
          OctagonDomain oDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<OctagonDomain> dom(oDom, cDom);
          using S = ReducedNumericCongruenceDomain<OctagonDomain>::State;
          S state =
              targetBlock
                  ? analyzeInterproceduralTo<S>(*module, entryFuncs, *targetFunc,
                                                *targetBlock, dom.top(), dom,
                                                sifaOpts)
                  : analyzeInterproceduralToReturn<S>(
                        *module, entryFuncs, *targetFunc, dom.top(), dom,
                        sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "octagon+congruence");
        }
      } else {
        if (isPureReachability) {
          bool reachable = false;
          if (targetBlock) {
            reachable = isReachable(*targetFunc, *targetBlock, sifaOpts);
          } else {
            ReachabilityDomain<Transition> dom;
            reachable = analyzeToReturnGeneric(*targetFunc, true, dom, sifaOpts);
          }
          outs() << label
                 << (reachable ? " is reachable\n" : " is not reachable\n");
        }
        if (isInterval || isBoth) {
          IntervalState state =
              targetBlock ? analyzeToWithIntervalDomain(
                                *targetFunc, *targetBlock, IntervalState(false),
                                sifaOpts)
                          : analyzeToReturnWithIntervalDomain(
                                *targetFunc, IntervalState(false), sifaOpts);
          IntervalDomain dom(nullptr, aa.get(), oracle.get());
          reportNative(label, dom.isBottom(state), state, "interval");
        }
        if (isOctagon || isBoth) {
          OctagonState state =
              targetBlock
                  ? analyzeToWithOctagonDomain(*targetFunc, *targetBlock,
                                               OctagonState(false), sifaOpts)
                  : analyzeToReturnWithOctagonDomain(
                        *targetFunc, OctagonState(false), sifaOpts);
          OctagonDomain dom(nullptr, aa.get(), oracle.get());
          reportNative(label, dom.isBottom(state), state, "octagon");
        }
        if (isEq) {
          EqDomain dom(nullptr, aa.get(), oracle.get());
          EqState state =
              targetBlock ? analyzeToWithEqDomain(*targetFunc, *targetBlock,
                                                  EqState(false), sifaOpts)
                          : analyzeToReturnGeneric(*targetFunc, EqState(false),
                                                   dom, sifaOpts);
          reportEqState(label, dom, state, ReachabilityOnly);
        }
        if (isExplicit) {
          ExplicitValueDomain dom(nullptr, aa.get(), oracle.get());
          ExplicitValueState state =
              targetBlock
                  ? analyzeToWithExplicitValueDomain(
                        *targetFunc, *targetBlock, ExplicitValueState(false),
                        sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc,
                                           ExplicitValueState(false), dom,
                                           sifaOpts);
          reportExplicitState(label, dom, state, ReachabilityOnly);
        }
        if (isWrapped) {
          WrappedIntervalDomain dom(nullptr, aa.get(), oracle.get());
          WrappedIntervalState state =
              targetBlock ? analyzeTo<WrappedIntervalState>(
                                *targetFunc, *targetBlock,
                                WrappedIntervalState(false), dom, sifaOpts)
                          : analyzeToReturnGeneric(*targetFunc,
                                                   WrappedIntervalState(false),
                                                   dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "wrapped");
        }
        if (isCongruence) {
          CongruenceDomain dom(nullptr, aa.get(), oracle.get());
          CongruenceState state =
              targetBlock
                  ? analyzeTo<CongruenceState>(*targetFunc, *targetBlock,
                                               CongruenceState(false), dom,
                                               sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc, CongruenceState(false),
                                           dom, sifaOpts);
          reportNative(label, dom.isBottom(state), state, "congruence");
        }
        if (isGauge) {
          GaugeDomain dom(nullptr, aa.get(), oracle.get());
          GaugeState state =
              targetBlock ? analyzeTo<GaugeState>(*targetFunc, *targetBlock,
                                                  GaugeState(false), dom,
                                                  sifaOpts)
                          : analyzeToReturnGeneric(*targetFunc,
                                                   GaugeState(false), dom,
                                                   sifaOpts);
          reportNative(label, dom.isBottom(state), state, "gauge");
        }
        if (isGaugeCong) {
          GaugeDomain iDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<GaugeDomain> dom(iDom, cDom);
          using S = ReducedNumericCongruenceDomain<GaugeDomain>::State;
          S state =
              targetBlock
                  ? analyzeTo<S>(*targetFunc, *targetBlock, dom.top(), dom,
                                 sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc, dom.top(), dom,
                                           sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "gauge+congruence");
        }
        if (isIntervalCong) {
          IntervalDomain iDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<IntervalDomain> dom(iDom, cDom);
          using S = ReducedNumericCongruenceDomain<IntervalDomain>::State;
          S state =
              targetBlock
                  ? analyzeTo<S>(*targetFunc, *targetBlock, dom.top(), dom,
                                 sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc, dom.top(), dom,
                                           sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "interval+congruence");
        }
        if (isWrappedCong) {
          WrappedIntervalDomain wDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<WrappedIntervalDomain> dom(wDom, cDom);
          using S = ReducedNumericCongruenceDomain<WrappedIntervalDomain>::State;
          S state =
              targetBlock
                  ? analyzeTo<S>(*targetFunc, *targetBlock, dom.top(), dom,
                                 sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc, dom.top(), dom,
                                           sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "wrapped+congruence");
        }
        if (isOctagonCong) {
          OctagonDomain oDom(nullptr, aa.get(), oracle.get());
          CongruenceDomain cDom(nullptr, aa.get(), oracle.get());
          ReducedNumericCongruenceDomain<OctagonDomain> dom(oDom, cDom);
          using S = ReducedNumericCongruenceDomain<OctagonDomain>::State;
          S state =
              targetBlock
                  ? analyzeTo<S>(*targetFunc, *targetBlock, dom.top(), dom,
                                 sifaOpts)
                  : analyzeToReturnGeneric(*targetFunc, dom.top(), dom,
                                           sifaOpts);
          reportNative(label, dom.isBottom(state), state.first,
                       "octagon+congruence");
        }
      }
    }
    outs() << "Sifa analysis completed successfully.\n";
  } catch (const std::exception &e) {
    errs() << "Error during analysis: " << e.what() << "\n";
    return 1;
  }
  return 0;
}

// lotus-verify-sifa.cpp - Sifa (Symbolic Interpretation with Fluid Abstractions) verifier tool.
// ./build/bin/lotus-verify-sifa tmp/sifa-demo/loop.bc --log-level=progress --symabs
//  Build bitcode without optnone so mem2reg can promote allocas to SSA

#include "Verification/Sifa/Sifa.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Domain/EqDomain.h"
#include "Verification/Sifa/Domain/ExplicitValueDomain.h"
#include "Verification/Sifa/Domain/ReachabilityDomain.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Interpreter/IcfgInterpreter.h"
#include "Verification/Sifa/Log/SifaLogger.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/PropertyChecker.h"
#include "Verification/Sifa/SifaSymAbs.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"
#include "Verification/Sifa/SymAbs/SifaSymAbsDomain.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/AbstractValue.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"

#include <memory>
#include <queue>
#include <string>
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
              cl::desc("Native: Interval, Octagon, Eq, ExplicitValue, both; "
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
    cl::desc("Run Route-B property checks: assert, divzero, shift, overflow, "
             "null, bof, memsafety, runtime, all (comma-separated)"),
    cl::value_desc("spec"));

static cl::opt<bool> CheckVerbose(
    "check-verbose",
    cl::desc("Also print Safe and Unreachable check sites in --check output"),
    cl::init(false));

static cl::opt<bool> NoValidateSubset("no-validate-subset",
                                      cl::desc("Disable IR subset validation"),
                                      cl::init(false));

static cl::opt<std::string> AliasAnalysisOpt(
    "alias-analysis",
    cl::desc("Alias analysis for region memory: seadsa, seadsa-ci, sparrow, "
             "dyck, off (default: seadsa)"),
    cl::value_desc("variant"), cl::init("seadsa"));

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

class PassthroughSymAbsCallSummarizer final
    : public ICallSummarizer<SymAbsState> {
public:
  SymAbsState summarize(const std::string &,
                        const SymAbsState &stateAfterCall) override {
    return stateAfterCall;
  }
};

template <typename DomainT, typename StateT>
static StateT analyzeToReturnGeneric(const llvm::Function &F,
                                     const StateT &initial,
                                     const DomainT &domain) {
  SifaStats stats;
  NeverFluid<StateT> fluid;
  DagInterpreter<Transition, StateT> ipr(stats, domain, fluid);
  FixpointLoopSummarizer<Transition, StateT> loopSum(stats, domain, fluid, ipr);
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
    SifaLogLevel logLevel,
    const std::function<void(const std::string &, const StateT &)> &printer,
    const symabs_ai::HeapRegionOracle *oracle = nullptr) {
  SifaLogger::setLevel(logLevel);
  if (lois.empty()) {
    outs() << "No error locations found.\n";
    return;
  }
  SifaStats stats;
  NeverFluid<StateT> fluid;
  IcfgInterpreter<StateT> icfg(M, entryFuncs, lois, stats, dom, fluid, initial,
                               oracle);
  MapBasedStorage<const BasicBlock *, StateT> storage;
  icfg.interpret(storage);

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

  SifaOptions sifaOpts;
  sifaOpts.logLevel = logLevel;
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
        const bool okNative = domSpec.empty() ||
                              domSpec.equals_insensitive("Interval") ||
                              domSpec.equals_insensitive("Octagon") ||
                              domSpec.equals_insensitive("Eq") ||
                              domSpec.equals_insensitive("ExplicitValue") ||
                              domSpec.equals_insensitive("both");
        if (!okNative) {
          errs() << "Error: unknown native abstract domain '"
                 << DomainOpt.getValue()
                 << "'. Supported: Interval, Octagon, Eq, ExplicitValue, both\n";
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
      propOpts.aliasAnalysis = AliasAnalysisOpt.getValue();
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
      options.logLevel = logLevel;
      if (logLevel >= SifaLogLevel::Progress)
        options.progressStream = &errs();

      if (Interprocedural && ErrorLocations) {
        if (!materializeAllModule(*module, argv[0]))
          return 1;
      } else {
        std::vector<Function *> roots =
            Interprocedural ? entryMutFuncs : std::vector<Function *>{targetFunc};
        if (!materializeClosure(*module, roots, options.recursive, argv[0])) {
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

      const bool useIcfgSymAbs =
          Interprocedural &&
          (ErrorLocations || entryFuncs.size() != 1 ||
           entryFuncs.front() != targetFunc);
      if (useIcfgSymAbs) {
        std::vector<CallGraph::LOI> lois;
        if (ErrorLocations) {
          lois = CallGraph::gatherErrorLocations(*module);
          if (lois.empty()) {
            outs() << "Abstract domain(s): " << options.abstractDomain << "\n";
            outs() << "No error locations found.\n";
            outs() << "Sifa analysis completed successfully.\n";
            return 0;
          }
        } else {
          BasicBlock *targetBlock =
              BlockLabel.empty()
                  ? &targetFunc->getEntryBlock()
                  : findBlock(*targetFunc, BlockLabel.getValue());
          if (!targetBlock) {
            errs() << "Error: block '" << BlockLabel.getValue()
                   << "' not found\n";
            return 1;
          }
          lois.emplace_back(targetFunc, targetBlock);
        }

        symabs_ai::configparser::Config cfg;
        cfg.set("ModuleContext", "Recursive", options.recursive);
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
        SymAbsState initSymState = symDom.top();
        if (entryFuncs.size() == 1) {
          symabs_ai::domains::seedEntryGlobalsInAbstractState(
              initSymState.get(), *rootFctx);
        }
        IcfgInterpreter<SymAbsState> icfg(*module, entryFuncs, lois, stats,
                                          symDom, fluid, initSymState,
                                          oracle.get());
        icfg.setCallSummarizerFactory(
            [](DagInterpreter<Transition, SymAbsState> &) {
              return std::unique_ptr<ICallSummarizer<SymAbsState>>(
                  new PassthroughSymAbsCallSummarizer());
            });
        MapBasedStorage<const BasicBlock *, SymAbsState> storage;
        icfg.interpret(storage);
        outs() << "Abstract domain(s): " << options.abstractDomain << "\n";
        for (const auto &loi : lois) {
          auto it = storage.getMap().find(loi.second);
          SymAbsState st =
              (it != storage.getMap().end()) ? it->second : symDom.bottom();
          const std::string lbl =
              ErrorLocations
                  ? ("Error location " + formatLoiLabel(loi))
                  : (BlockLabel.empty()
                         ? ("Function " + targetFunc->getName().str() +
                            " entry")
                         : ("Block " + BlockLabel.getValue()));
          reportSymAbs(lbl, std::move(st));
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
      const bool isEq = !isPureReachability && domSpec.equals_insensitive("Eq");
      const bool isExplicit =
          !isPureReachability && domSpec.equals_insensitive("ExplicitValue");
      const bool isBoth =
          !isPureReachability && domSpec.equals_insensitive("both");

      if (!isPureReachability && !isInterval && !isOctagon && !isEq &&
          !isExplicit && !isBoth) {
        errs() << "Error: unknown native abstract domain '" << DomainOpt.getValue()
               << "'. Supported: Interval, Octagon, Eq, ExplicitValue, both\n";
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

      if (Interprocedural && ErrorLocations) {
        std::vector<CallGraph::LOI> lois =
            CallGraph::gatherErrorLocations(*module);
        if (isPureReachability) {
          ReachabilityDomain<Transition> dom;
          runInterproceduralErrorLocations<ReachabilityDomain<Transition>,
                                           bool>(
              *module, entryFuncs, lois, dom, true, "reachability", true,
              logLevel, [](const std::string &lbl, const bool &r) {
                outs() << lbl << (r ? " is reachable\n" : " is not reachable\n");
              },
              oracle.get());
        }
        if (isInterval || isBoth) {
          IntervalDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<IntervalDomain, IntervalState>(
              *module, entryFuncs, lois, dom, IntervalState(false), "interval",
              ReachabilityOnly, logLevel,
              [&](const std::string &lbl, const IntervalState &st) {
                reportNative(lbl, dom.isBottom(st), st, "interval");
              },
              oracle.get());
        }
        if (isOctagon || isBoth) {
          OctagonDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<OctagonDomain, OctagonState>(
              *module, entryFuncs, lois, dom, OctagonState(false), "octagon",
              ReachabilityOnly, logLevel,
              [&](const std::string &lbl, const OctagonState &st) {
                reportNative(lbl, dom.isBottom(st), st, "octagon");
              },
              oracle.get());
        }
        if (isEq) {
          EqDomain dom(nullptr, aa.get(), oracle.get());
          runInterproceduralErrorLocations<EqDomain, EqState>(
              *module, entryFuncs, lois, dom, EqState(false), "eq",
              ReachabilityOnly, logLevel,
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
              "explicit value", ReachabilityOnly, logLevel,
              [&](const std::string &lbl, const ExplicitValueState &st) {
                reportExplicitState(lbl, dom, st, ReachabilityOnly);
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
      } else {
        if (isPureReachability) {
          bool reachable = false;
          if (targetBlock) {
            reachable = isReachable(*targetFunc, *targetBlock, sifaOpts);
          } else {
            ReachabilityDomain<Transition> dom;
            reachable = analyzeToReturnGeneric(*targetFunc, true, dom);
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
                                                   dom);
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
                                           ExplicitValueState(false), dom);
          reportExplicitState(label, dom, state, ReachabilityOnly);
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

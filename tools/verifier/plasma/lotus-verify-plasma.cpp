// lotus-verify-plasma.cpp - Plasma (Path-expression LLVM Abstract Static Machine) verifier tool.
// ./build/bin/lotus-verify-plasma tmp/plasma-demo/loop.bc --log-level=progress --symabs
//  Build bitcode without optnone so mem2reg can promote allocas to SSA

#include "PlasmaCliNativeRunner.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/IcfgInterpreter.h"
#include "Verification/Plasma/Engine/LoiStorage.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Engine/WtoInterpreter.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/Plasma/Support/PlasmaLogger.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"
#include "Verification/Plasma/SymAbs/SymAbsCallSummarizer.h"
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

#include <algorithm>
#include <exception>
#include <limits>
#include <memory>
#include <queue>
#include <string>
#include <unordered_set>
#include <utility>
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
using namespace lotus::plasma;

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
              cl::desc("Native: Interval, Octagon, PackedOctagon, Zone, "
                       "PackedZone, Wrapped, SplitWrapped, "
                       "SplitWrappedInterval, KnownBits, TNum, "
                       "SplitWrappedKnownBits, SplitWrappedCongruence, "
                       "Congruence, Gauge, GaugeCongruence, GaugeSplitWrapped, "
                       "IntervalCongruence, WrappedCongruence, "
                       "OctagonCongruence, OctagonSplitWrapped, "
                       "PackedOctagonSplitWrapped, "
                       "OctagonSplitWrappedKnownBits, "
                       "PackedOctagonSplitWrappedKnownBits, "
                       "BVSOctagon, BVSFD2Octagon, BVSFD4Octagon, "
                       "BVSFD8Octagon, BVS, BVSFD2, BVSFD4, BVSFD8, "
                       "BVSZone, BVSFD2Zone, BVSFD4Zone, "
                       "BVME, BVI, BVMI, "
                       "ZoneCongruence, ZoneSplitWrapped, "
                       "PackedZoneSplitWrapped, ZoneSplitWrappedKnownBits, "
                       "PackedZoneSplitWrappedKnownBits, "
                       "Sign, SignExplicitValue, TermSplitWrapped, "
                       "PartitionedInterval, PartitionedSplitWrapped, "
                       "MemoryPackedOctagon, MemoryPackedZone, "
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

static cl::opt<unsigned> MaxCallCacheOpt(
    "max-call-cache",
    cl::desc("Max cached functional summary entries per callee (default: "
             "unbounded)"),
    cl::init(std::numeric_limits<unsigned>::max()));

static cl::opt<bool> AnalyzeRecursiveOpt(
    "interprocedural-recursive",
    cl::desc("Compute precise recursive call summaries (default: off, CLAM-style)"),
    cl::init(false));

static cl::opt<bool> ContextDiagnosisOpt(
    "context-diagnosis",
    cl::desc("Run demand-driven calling-context diagnosis on interprocedural "
             "warning/error sites (default: off)"),
    cl::init(false));

static cl::opt<unsigned> MaxRelationalVarsOpt(
    "max-relational-vars",
    cl::desc("Maximum tracked matrix variables in Zone/Octagon (default: 512)"),
    cl::init(512));

static cl::opt<unsigned> MaxPackSizeOpt(
    "max-pack-size",
    cl::desc("Maximum pack size in PackedZone/PackedOctagon (default: 128)"),
    cl::init(128));

static cl::opt<unsigned> MaxPartitionsOpt(
    "max-partitions",
    cl::desc("Maximum simultaneous partitions in PartitioningDomain "
             "(default: 32)"),
    cl::init(32));

static cl::opt<unsigned> MaxPartitionKeyVarsOpt(
    "max-partition-key-vars",
    cl::desc("Maximum predicate bindings per partition key (default: 8)"),
    cl::init(8));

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

static PlasmaLogLevel parseLogLevel(const std::string &s) {
  const std::pair<std::string, PlasmaLogLevel> levels[] = {
      {"error", PlasmaLogLevel::Error}, {"warning", PlasmaLogLevel::Warning},
      {"info", PlasmaLogLevel::Info},   {"progress", PlasmaLogLevel::Progress},
      {"debug", PlasmaLogLevel::Debug}, {"trace", PlasmaLogLevel::Trace}};
  for (const auto &p : levels)
    if (s == p.first)
      return p.second;
  return PlasmaLogLevel::None;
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

static bool isKnownNativeDomain(StringRef domSpec) {
  return domSpec.empty() || domSpec.equals_insensitive("Interval") ||
         domSpec.equals_insensitive("Octagon") ||
         domSpec.equals_insensitive("PackedOctagon") ||
         domSpec.equals_insensitive("Zone") ||
         domSpec.equals_insensitive("PackedZone") ||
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
         domSpec.equals_insensitive("BVSOctagon") ||
         domSpec.equals_insensitive("BVS") ||
         domSpec.equals_insensitive("BVS(OCT)") ||
         domSpec.equals_insensitive("BVSFD2Octagon") ||
         domSpec.equals_insensitive("BVSFD4Octagon") ||
         domSpec.equals_insensitive("BVSFD8Octagon") ||
         domSpec.equals_insensitive("BVSFD2") ||
         domSpec.equals_insensitive("BVSFD4") ||
         domSpec.equals_insensitive("BVSFD8") ||
         domSpec.equals_insensitive("BVSFD2(OCT)") ||
         domSpec.equals_insensitive("BVSFD4(OCT)") ||
         domSpec.equals_insensitive("BVSFD8(OCT)") ||
         domSpec.equals_insensitive("BVSZone") ||
         domSpec.equals_insensitive("BVSFD2Zone") ||
         domSpec.equals_insensitive("BVSFD4Zone") ||
         domSpec.equals_insensitive("BVME") ||
         domSpec.equals_insensitive("BVI") ||
         domSpec.equals_insensitive("BVMI") ||
         domSpec.equals_insensitive("ZoneCongruence") ||
         domSpec.equals_insensitive("ZoneSplitWrapped") ||
         domSpec.equals_insensitive("PackedZoneSplitWrapped") ||
         domSpec.equals_insensitive("ZoneSplitWrappedKnownBits") ||
         domSpec.equals_insensitive("PackedZoneSplitWrappedKnownBits") ||
         domSpec.equals_insensitive("Sign") ||
         domSpec.equals_insensitive("SignExplicitValue") ||
         domSpec.equals_insensitive("TermSplitWrapped") ||
         domSpec.equals_insensitive("PartitionedInterval") ||
         domSpec.equals_insensitive("PartitionedSplitWrapped") ||
         domSpec.equals_insensitive("MemoryPackedOctagon") ||
         domSpec.equals_insensitive("MemoryPackedZone") ||
         domSpec.equals_insensitive("Uninitialized") ||
         domSpec.equals_insensitive("Lifetime") ||
         domSpec.equals_insensitive("Eq") ||
         domSpec.equals_insensitive("ExplicitValue") ||
         domSpec.equals_insensitive("both");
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
      argc, argv, "Plasma - Path-expression LLVM Abstract Static Machine\n");

  if (ListDomains) {
    outs() << "Native Plasma domains:\n"
           << "  Interval\n"
           << "  Octagon\n"
           << "  PackedOctagon\n"
           << "  Zone\n"
           << "  PackedZone\n"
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
           << "  BVSOctagon\n"
           << "  BVS (alias: BVSOctagon)\n"
           << "  BVSFD2Octagon\n"
           << "  BVSFD4Octagon\n"
           << "  BVSFD8Octagon\n"
           << "  BVSFD2 / BVSFD4 / BVSFD8 (Octagon aliases)\n"
           << "  BVS(OCT), BVSFD2(OCT), BVSFD4(OCT), BVSFD8(OCT)\n"
           << "  BVSZone\n"
           << "  BVSFD2Zone\n"
           << "  BVSFD4Zone\n"
           << "  BVME (bit-vector memory + equality)\n"
           << "  BVI (bit-vector inequality)\n"
           << "  BVMI (bit-vector memory + inequality)\n"
           << "  ZoneCongruence\n"
           << "  ZoneSplitWrapped\n"
           << "  PackedZoneSplitWrapped\n"
           << "  ZoneSplitWrappedKnownBits\n"
           << "  PackedZoneSplitWrappedKnownBits\n"
           << "  Sign\n"
           << "  SignExplicitValue\n"
           << "  TermSplitWrapped\n"
           << "  PartitionedInterval\n"
           << "  PartitionedSplitWrapped\n"
           << "  MemoryPackedOctagon\n"
           << "  MemoryPackedZone\n"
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

  PlasmaLogLevel logLevel = parseLogLevel(LogLevel.getValue());
  if (logLevel != PlasmaLogLevel::None) {
    PlasmaLogger::setOutputStream(&errs());
    PlasmaLogger::setLevel(logLevel);
  }

  if (InputFilename.empty()) {
    errs() << "Error: input bitcode required.\n";
    return 1;
  }
  PlasmaLogger::progress("Loading bitcode: " + InputFilename.getValue());

  LLVMContext context;
  SMDiagnostic err;
  std::unique_ptr<Module> module = getLazyIRFileModule(
      InputFilename, err, context, /*ShouldLazyLoadMetadata=*/true);
  if (!module) {
    err.print(argv[0], errs());
    return 1;
  }
  PlasmaLogger::progress("Module loaded");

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
    if (!parsePlasmaPropertySpecs(CheckProperties.getValue(), requestedProps,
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
  std::shared_ptr<lotus::AliasAnalysisWrapper> precomputedAA;
  if (enablePreprocess) {
    if (!materializeAllModule(*module, argv[0]))
      return 1;
    lotus::verification::transform::VerificationPreprocessOptions preOpts;
    preOpts.enable = true;
    preOpts.devirtualize = DevirtOpt;
    preOpts.peelLoops = PeelLoopsOpt;
    preOpts.lowerUnsignedICmp = LowerUnsignedICmpOpt;
    preOpts.aliasAnalysis = AliasAnalysisOpt.getValue();
    lotus::verification::transform::preprocessVerificationModule(
        *module, preOpts, nullptr, &precomputedAA);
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

  PlasmaEngineKind selectedEngine = PlasmaEngineKind::Regex;
  {
    StringRef engStr = StringRef(EngineOpt.getValue()).trim();
    if (engStr.empty() || engStr.equals_insensitive("regex") ||
        engStr.equals_insensitive("regexdag")) {
      selectedEngine = PlasmaEngineKind::Regex;
    } else if (engStr.equals_insensitive("wto")) {
      selectedEngine = PlasmaEngineKind::Wto;
    } else {
      errs() << "Error: unknown --engine '" << EngineOpt.getValue()
             << "'. Expected 'regex' or 'wto'.\n";
      return 1;
    }
  }

  PlasmaOptions plasmaOpts;
  plasmaOpts.logLevel = logLevel;
  plasmaOpts.engine = selectedEngine;
  plasmaOpts.loopWidenDelay = LoopWidenDelayOpt.getValue();
  plasmaOpts.enableNarrowing = !NoNarrowingOpt.getValue();
  plasmaOpts.narrowingIterations = NarrowingIterationsOpt.getValue();
  plasmaOpts.useLoopThresholds = !NoThresholdsOpt.getValue();
  if (MaxCallCacheOpt.getNumOccurrences() > 0)
    plasmaOpts.maxCallCacheEntries =
        std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
  plasmaOpts.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
  if (MaxRelationalVarsOpt.getNumOccurrences() > 0)
    plasmaOpts.maxRelationalVars =
        std::max<unsigned>(1u, MaxRelationalVarsOpt.getValue());
  if (MaxPackSizeOpt.getNumOccurrences() > 0)
    plasmaOpts.maxPackSize =
        std::max<unsigned>(2u, MaxPackSizeOpt.getValue());
  if (MaxPartitionsOpt.getNumOccurrences() > 0)
    plasmaOpts.maxPartitions =
        std::max<unsigned>(1u, MaxPartitionsOpt.getValue());
  if (MaxPartitionKeyVarsOpt.getNumOccurrences() > 0)
    plasmaOpts.maxPartitionKeyVars =
        std::max<unsigned>(1u, MaxPartitionKeyVarsOpt.getValue());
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
        if (!isKnownNativeDomain(domSpec)) {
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

      PlasmaPropertyOptions propOpts;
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
      propOpts.enableContextDiagnosis = ContextDiagnosisOpt.getValue();
      if (MaxCallCacheOpt.getNumOccurrences() > 0)
        propOpts.maxCallCacheEntries =
            std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
      propOpts.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
      propOpts.logLevel = logLevel;
      propOpts.precomputedAliasAnalysis = precomputedAA;
      if (MaxRelationalVarsOpt.getNumOccurrences() > 0)
        propOpts.maxRelationalVars =
            std::max<unsigned>(1u, MaxRelationalVarsOpt.getValue());
      if (MaxPackSizeOpt.getNumOccurrences() > 0)
        propOpts.maxPackSize =
            std::max<unsigned>(2u, MaxPackSizeOpt.getValue());
      if (MaxPartitionsOpt.getNumOccurrences() > 0)
        propOpts.maxPartitions =
            std::max<unsigned>(1u, MaxPartitionsOpt.getValue());
      if (MaxPartitionKeyVarsOpt.getNumOccurrences() > 0)
        propOpts.maxPartitionKeyVars =
            std::max<unsigned>(1u, MaxPartitionKeyVarsOpt.getValue());
      propOpts.symAbsOptions.abstractDomain = DomainOpt.getValue();
      propOpts.symAbsOptions.precomputedAliasAnalysis = precomputedAA;
      propOpts.symAbsOptions.representAllInstructions =
          (RepresentAll.getNumOccurrences() > 0) ? RepresentAll.getValue()
                                                 : true;
      propOpts.symAbsOptions.wideningDelay =
          WideningDelay.getNumOccurrences() ? WideningDelay.getValue() : 20;
      propOpts.symAbsOptions.wideningFrequency = WideningFrequency.getValue();
      propOpts.symAbsOptions.solverTimeoutMs = SymAbsSolverTimeoutMs.getValue();
      propOpts.symAbsOptions.validateLlvmSubset = !NoValidateSubset;
      propOpts.symAbsOptions.logLevel = logLevel;
      if (logLevel >= PlasmaLogLevel::Progress)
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
        if (!propOpts.precomputedAliasAnalysis &&
            !isAliasAnalysisOff(propOpts.aliasAnalysis)) {
          precomputedAA = symabs_ai::createVerificationAliasAnalysis(
              *module, propOpts.aliasAnalysis);
          propOpts.precomputedAliasAnalysis = precomputedAA;
        }
        runAndPrintProps("Interval");
        runAndPrintProps("Octagon");
      } else {
        runAndPrintProps(DomainOpt.getValue());
      }

      outs() << "Plasma analysis completed successfully.\n";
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

      PlasmaSymAbsOptions options;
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
      if (MaxCallCacheOpt.getNumOccurrences() > 0)
        options.maxCallCacheEntries =
            std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
      options.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
      options.loopWidenDelay = LoopWidenDelayOpt.getValue();
      options.enableNarrowing = !NoNarrowingOpt.getValue();
      options.narrowingIterations = NarrowingIterationsOpt.getValue();
      options.logLevel = logLevel;
      options.precomputedAliasAnalysis = precomputedAA;
      if (logLevel >= PlasmaLogLevel::Progress)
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
          outs() << "Plasma analysis completed successfully.\n";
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
          aa = precomputedAA
                   ? precomputedAA
                   : symabs_ai::createVerificationAliasAnalysis(
                         *module, options.aliasAnalysis);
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
        PlasmaSymAbsDomain symDom(*rootFctx, domCtor, *analyzer);
        NeverFluid<SymAbsState> fluid;
        PlasmaStats stats;
        LoopFixpointOptions loopOpts;
        loopOpts.widenDelay = options.loopWidenDelay;
        loopOpts.enableNarrowing = options.enableNarrowing;
        loopOpts.narrowingIterations = options.narrowingIterations;
        CallSummarizerOptions callOpts;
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
        if (selectedEngine == PlasmaEngineKind::Wto) {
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
        PlasmaLogger::progress("Analyzing (SymAbs/SMT) function '" +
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
      if (!isPureReachability && !isKnownNativeDomain(domSpec)) {
        errs() << "Error: unknown native abstract domain '"
               << DomainOpt.getValue()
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
        aa = precomputedAA
                 ? precomputedAA
                 : symabs_ai::createVerificationAliasAnalysis(
                       *module, AliasAnalysisOpt.getValue());
        oracle =
            std::make_unique<symabs_ai::HeapRegionOracle>(*module, aa.get());
        plasmaOpts.aliasAnalysis = aa.get();
        plasmaOpts.regionOracle = oracle.get();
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
      PlasmaLogger::progress(
          std::string(Interprocedural ? "Analyzing interprocedurally"
                                      : "Analyzing (instruction transfer, no SMT)") +
          " function '" + targetFunc->getName().str() + "' (" +
          std::to_string(nBlocks) + " blocks, domain: " +
          (isPureReachability ? "Reachability" : domSpec.str()) + ")");

      auto label = BlockLabel.empty() ? std::string("Return")
                                      : "Block " + BlockLabel.getValue();
      std::vector<CallGraph::LOI> errorLois;
      if (Interprocedural && ErrorLocations)
        errorLois = CallGraph::gatherErrorLocations(*module);

      const PlasmaCliNativeContext nativeCtx{
          *module,
          *targetFunc,
          targetBlock,
          entryFuncs,
          errorLois,
          plasmaOpts,
          aa.get(),
          oracle.get(),
          label,
          Interprocedural.getValue(),
          ErrorLocations.getValue(),
          ReachabilityOnly.getValue(),
          isPureReachability ? StringRef("Reachability") : domSpec};

      // Note: 'both' runs Interval (Basic) followed by Octagon (Relational),
      // so do not short-circuit across the dispatchers.
      const bool ranBasic = runPlasmaCliBasicDomains(nativeCtx);
      const bool ranRelational = runPlasmaCliRelationalDomains(nativeCtx);
      const bool ranProduct = runPlasmaCliProductDomains(nativeCtx);
      if (!ranBasic && !ranRelational && !ranProduct) {
        errs() << "Error: unknown native abstract domain '"
               << DomainOpt.getValue()
               << "'. Use --list-domains to see supported native domains.\n";
        return 1;
      }
    }
    outs() << "Plasma analysis completed successfully.\n";
  } catch (const std::exception &e) {
    errs() << "Error during analysis: " << e.what() << "\n";
    return 1;
  }
  return 0;
}

// lotus-verify-symabs-ai.cpp - SymAbsAI static analysis tool
#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Engine/InterproceduralAnalyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/MemorySafetyTracker.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Reporting.h"
#include "Verification/SymAbsAI/Utils/Utils.h"
#include "Verification/Transform/VerificationPreprocess.h"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using namespace symabs_ai;
static void listConfigurationFiles() {
  const char *configDirs[] = {"../config/symabs-ai", "../../config/symabs-ai",
                              "../../../config/symabs-ai",
                              "./config/symabs-ai"};

  outs() << "Available configuration files:\n";
  bool foundAny = false;
  for (const char *dir : configDirs) {
    std::error_code EC;
    sys::fs::directory_iterator DirIt(dir, EC), DirEnd;
    if (EC)
      continue;

    SmallVector<std::string, 32> configs;
    for (; DirIt != DirEnd && !EC; DirIt.increment(EC)) {
      StringRef path = DirIt->path();
      if (path.endswith(".conf")) {
        configs.push_back(path.str());
        foundAny = true;
      }
    }
    if (!configs.empty()) {
      std::sort(configs.begin(), configs.end());
      for (const auto &cfg : configs)
        outs() << "  " << cfg << "\n";
    }
  }
  if (!foundAny) {
    outs() << "No configuration files found in config/symabs-ai/\n";
  }
  outs() << "\nSee config/symabs-ai/README.md for details.\n";
}

static cl::opt<std::string> InputFilename(cl::Positional,
                                          cl::desc("<input bitcode file>"),
                                          cl::value_desc("bitcode"));

static cl::opt<std::string> ConfigFile(
    "config",
    cl::desc("Configuration file (see config/symabs-ai/ for examples)"),
    cl::value_desc("file"));

static cl::opt<std::string> FunctionName(
    "function",
    cl::desc("Function to analyze (default: main or first function)"),
    cl::value_desc("name"));

static cl::opt<std::string> AbstractDomainName(
    "abstract-domain",
    cl::desc("Abstract domain (use --list-domains for available options)"),
    cl::value_desc("domain"));

static cl::opt<bool> Verbose("verbose", cl::desc("Enable verbose output"),
                             cl::init(false));

static cl::opt<bool> ListFunctions("list-functions",
                                   cl::desc("List all functions in the module"),
                                   cl::init(false));

static cl::opt<bool>
    ListDomains("list-domains", cl::desc("List all available abstract domains"),
                cl::init(false));

static cl::opt<bool> ListConfigs("list-configs",
                                 cl::desc("List available configuration files"),
                                 cl::init(false));

static cl::opt<bool>
    ShowAllBlocks("show-all-blocks",
                  cl::desc("Show analysis results for all basic blocks"),
                  cl::init(false));

static cl::opt<bool>
    ShowExitBlocks("show-exit-blocks",
                   cl::desc("Show analysis results at exit blocks (return "
                            "statements) [default: enabled]"),
                   cl::init(false));

static cl::opt<std::string> FragmentStrategy(
    "fragment-strategy",
    cl::desc("Fragment strategy (Edges|Function|Headers|Body|Backedges)"),
    cl::value_desc("strategy"));

static cl::opt<std::string> MemoryModelVariant(
    "memory-model",
    cl::desc("Memory model "
             "(NoMemory|BlockModel|Aligned|LittleEndian|RegionModel)"),
    cl::value_desc("variant"));

static cl::opt<std::string> AliasAnalysisVariant(
    "alias-analysis",
    cl::desc("Alias analysis for region memory: seadsa, seadsa-ci, sparrow, "
             "sparrow-1cfa, sparrow-2cfa, dyck, off (default: seadsa-ci)"),
    cl::value_desc("variant"), cl::init("seadsa-ci"));

static cl::opt<int> WideningDelay("widening-delay",
                                  cl::desc("Iterations before widening"),
                                  cl::init(-1));

static cl::opt<int> WideningFrequency("widening-frequency",
                                      cl::desc("Widen every N iterations"),
                                      cl::init(-1));

static cl::opt<bool>
    CheckAssertions("check-assertions",
                    cl::desc("Check for possibly violated assertions"),
                    cl::init(false));

static cl::opt<bool> CheckMemSafety(
    "check-memsafety",
    cl::desc("Check for null dereference and buffer overflow issues"),
    cl::init(false));

static cl::opt<std::string> CheckProperties(
    "check",
    cl::desc("Check comma-separated properties: assert, divzero, shift, "
             "overflow, uoverflow, null, bof, uaf, double-free, "
             "uninitialized-read, alignment, ptrcompare, memsafety, memory-all, "
             "runtime, all"),
    cl::value_desc("spec"));

static cl::opt<bool> CheckVerbose(
    "check-verbose",
    cl::desc("Also list Safe and Unreachable sites in --check output"),
    cl::init(false));

static cl::opt<bool> RepresentAll(
    "represent-all",
    cl::desc("Represent all unnamed SSA instructions in the abstract state"),
    cl::init(false));

static cl::opt<bool> Interprocedural(
    "interprocedural",
    cl::desc("Enable CLAM-style top-down context-sensitive interprocedural "
             "analysis (default: off, intraprocedural)"),
    cl::init(false));

static cl::opt<std::string> EntryNames(
    "entry",
    cl::desc("Entry function(s) for --interprocedural, comma-separated "
             "(default: --function or 'main')"),
    cl::value_desc("names"));

static cl::opt<unsigned> CallStringDepthOpt(
    "callstring-depth",
    cl::desc("Call-string context suffix length for --interprocedural "
             "(default: unbounded)"),
    cl::init(std::numeric_limits<unsigned>::max()));

static cl::opt<unsigned> MaxCallCacheOpt(
    "max-call-cache",
    cl::desc("Max cached call-string entries per callee for --interprocedural "
             "(default: unbounded)"),
    cl::init(std::numeric_limits<unsigned>::max()));

static cl::opt<bool> AnalyzeRecursiveOpt(
    "interprocedural-recursive",
    cl::desc("Compute precise recursive call summaries in --interprocedural "
             "(default: off, CLAM-style)"),
    cl::init(false));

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

static std::vector<Function *>
gatherReachableDefinedFunctions(Module &M, Function *entry,
                                const HeapRegionOracle *oracle = nullptr) {
  std::vector<Function *> result;
  std::unordered_set<Function *> visited;
  std::deque<Function *> queue;
  if (entry && !entry->isDeclaration() && !entry->empty() &&
      visited.insert(entry).second) {
    queue.push_back(entry);
    result.push_back(entry);
  }
  bool sawUnknownIndirect = false;
  auto explore = [&]() {
    while (!queue.empty()) {
      Function *cur = queue.front();
      queue.pop_front();
      for (BasicBlock &BB : *cur) {
        for (Instruction &I : BB) {
          auto *CB = dyn_cast<CallBase>(&I);
          if (!CB)
            continue;
          const Function *direct = CB->getCalledFunction();
          if (direct) {
            auto *mutCallee = const_cast<Function *>(direct);
            if (!mutCallee->isDeclaration() && !mutCallee->empty() &&
                visited.insert(mutCallee).second) {
              queue.push_back(mutCallee);
              result.push_back(mutCallee);
            }
            continue;
          }
          if (CB->isInlineAsm())
            continue;
          if (const Function *castCallee = getDirectCalledFunction(*CB)) {
            auto *mutCallee = const_cast<Function *>(castCallee);
            if (!mutCallee->isDeclaration() && !mutCallee->empty() &&
                visited.insert(mutCallee).second) {
              queue.push_back(mutCallee);
              result.push_back(mutCallee);
            }
          } else if (oracle) {
            const ResolvedCallTargets rct = oracle->resolveCallTargets(*CB);
            if (rct.isClosed) {
              for (const Function *tgt : rct.targets) {
                auto *mutCallee = const_cast<Function *>(tgt);
                if (mutCallee && !mutCallee->isDeclaration() &&
                    !mutCallee->empty() && visited.insert(mutCallee).second) {
                  queue.push_back(mutCallee);
                  result.push_back(mutCallee);
                }
              }
            } else {
              sawUnknownIndirect = true;
            }
          } else {
            sawUnknownIndirect = true;
          }
        }
      }
    }
  };
  explore();
  if (sawUnknownIndirect) {
    for (Function &F : M) {
      if (F.isDeclaration() || F.empty())
        continue;
      if (F.hasAddressTaken() && visited.insert(&F).second) {
        result.push_back(&F);
        queue.push_back(&F);
      }
    }
    explore();
  }
  return result;
}

int main(int argc, char **argv) {
  cl::ParseCommandLineOptions(
      argc, argv,
      "SymAbsAI Static Analyzer - Abstract Interpretation for LLVM IR\n");
  VerboseEnable = Verbose;

  if (ListConfigs) {
    listConfigurationFiles();
    return 0;
  }

  if (ListDomains) {
    const auto &domains = DomainConstructor::all();
    if (domains.empty()) {
      outs() << "No abstract domains registered.\n";
      return 0;
    }
    outs() << "Available abstract domains:\n";
    for (const auto &domain : domains) {
      outs() << "  " << domain.name();
      if (!domain.description().empty())
        outs() << " - " << domain.description();
      outs() << "\n";
    }
    return 0;
  }

  if (InputFilename.empty()) {
    errs() << "Error: input bitcode file required.\n";
    return 1;
  }

  LLVMContext context;
  SMDiagnostic err;
  std::unique_ptr<Module> module = parseIRFile(InputFilename, err, context);
  if (!module) {
    err.print(argv[0], errs());
    return 1;
  }

  if (ListFunctions) {
    outs() << "Functions in module:\n";
    for (auto &F : *module)
      if (!F.isDeclaration())
        outs() << "  " << F.getName() << "\n";
    return 0;
  }

  if (!EntryNames.empty() && !Interprocedural) {
    errs() << "Error: --entry requires --interprocedural\n";
    return 1;
  }

  std::vector<Function *> entryFuncs;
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
      if (EF->isDeclaration() || EF->empty()) {
        errs() << "Error: Entry function '" << name
               << "' has no body (declaration or empty)\n";
        return 1;
      }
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
  } else if (!entryFuncs.empty()) {
    targetFunc = entryFuncs.front();
  } else {
    targetFunc = module->getFunction("main");
    if (!targetFunc)
      for (auto &F : *module)
        if (!F.isDeclaration()) {
          targetFunc = &F;
          break;
        }
  }

  if (Interprocedural && entryFuncs.empty() && targetFunc) {
    entryFuncs.push_back(targetFunc);
  }

  if (!targetFunc) {
    errs() << "Error: Function '"
           << (FunctionName.empty() ? "main" : FunctionName.getValue())
           << "' not found\n";
    return 1;
  }
  if (targetFunc->isDeclaration() || targetFunc->empty()) {
    errs() << "Error: Function '" << targetFunc->getName()
           << "' has no body (declaration or empty)\n";
    return 1;
  }

  const bool enablePreprocess = PreprocessOpt && !NoPreprocessOpt;
  std::shared_ptr<lotus::AliasAnalysisWrapper> precomputedAA;
  if (enablePreprocess) {
    lotus::verification::transform::VerificationPreprocessOptions preOpts;
    preOpts.enable = true;
    preOpts.devirtualize = DevirtOpt;
    preOpts.peelLoops = PeelLoopsOpt;
    preOpts.lowerUnsignedICmp = LowerUnsignedICmpOpt;
    preOpts.aliasAnalysis = AliasAnalysisVariant.getValue();
    lotus::verification::transform::preprocessVerificationModule(
        *module, preOpts, nullptr, &precomputedAA);
  }

  try {
    const bool hasExternalConfig =
        !ConfigFile.empty() ||
        (std::getenv("SYMBOLIC_ABSTRACTION_CONFIG") != nullptr);
    configparser::Config config =
        ConfigFile.empty() ? configparser::Config()
                           : configparser::Config(ConfigFile.getValue());

    auto isValidMemoryModel = [](StringRef mm) {
      return mm == "NoMemory" || mm == "BlockModel" || mm == "Aligned" ||
             mm == "LittleEndian" || mm == "RegionModel";
    };
    if (!MemoryModelVariant.getValue().empty() &&
        !isValidMemoryModel(MemoryModelVariant.getValue())) {
      errs() << "Error: unknown memory model '" << MemoryModelVariant.getValue()
             << "'. Supported: NoMemory, BlockModel, Aligned, LittleEndian, "
                "RegionModel\n";
      return 1;
    }

    if (!FragmentStrategy.getValue().empty())
      config.set("FragmentDecomposition", "Strategy",
                 FragmentStrategy.getValue());
    if (!MemoryModelVariant.getValue().empty())
      config.set("MemoryModel", "Variant", MemoryModelVariant.getValue());
    if (WideningDelay >= 0)
      config.set("Analyzer", "WideningDelay", WideningDelay.getValue());
    if (WideningFrequency >= 0)
      config.set("Analyzer", "WideningFrequency", WideningFrequency.getValue());

    bool moduleHasInvoke = false;
    if (Interprocedural) {
      for (Function &F : *module) {
        if (F.isDeclaration() || F.empty())
          continue;
        for (BasicBlock &BB : F) {
          if (isa<InvokeInst>(BB.getTerminator())) {
            moduleHasInvoke = true;
            break;
          }
        }
        if (moduleHasInvoke)
          break;
      }
    }
    if (Interprocedural) {
      config.set("ModuleContext", "Recursive", moduleHasInvoke);
      if (moduleHasInvoke) {
        config.set("ModuleContext", "MaxRecursionDepth", -1);
        config.set("ModuleContext", "MaxSummaryBlocks", 0);
      }
    } else {
      config.set("ModuleContext", "Recursive", false);
    }
    if (!hasExternalConfig)
      config.set("Analyzer", "SolverTimeoutMs", 1000);

    std::vector<PropertyKind> requestedProps;
    if (!CheckProperties.empty()) {
      std::string checkErr;
      if (!parseSymAbsPropertySpecs(CheckProperties.getValue(), requestedProps,
                                    checkErr)) {
        errs() << "Error: " << checkErr << "\n";
        return 1;
      }
    }
    const bool runningChecks =
        !requestedProps.empty() || CheckAssertions || CheckMemSafety;
    if (RepresentAll.getNumOccurrences() > 0) {
      config.set("FunctionContext", "RepresentAllInstructions",
                 RepresentAll.getValue());
    } else if (runningChecks && !hasExternalConfig) {
      // Preserve full precision/recall on unnamed/stripped SSA bitcode in property checking unless overridden explicitly.
      config.set("FunctionContext", "RepresentAllInstructions", true);
    }

    const StringRef aaRef = StringRef(AliasAnalysisVariant.getValue()).trim();
    const bool aaOff = aaRef.equals_insensitive("off") ||
                       aaRef.equals_insensitive("none") ||
                       aaRef.equals_insensitive("false");
    if (MemoryModelVariant.getValue().empty() &&
        config.get<std::string>("MemoryModel", "Variant", "").empty() &&
        !aaOff) {
      config.set("MemoryModel", "Variant", StringRef("RegionModel"));
    }
    if (AliasAnalysisVariant.getNumOccurrences() > 0 ||
        config.get<std::string>("AliasAnalysis", "Variant", "").empty()) {
      config.set("AliasAnalysis", "Variant", AliasAnalysisVariant.getValue());
    }
    std::string memoryVariant =
        config.get<std::string>("MemoryModel", "Variant", "NoMemory");
    if (!isValidMemoryModel(memoryVariant)) {
      errs() << "Error: unknown memory model '" << memoryVariant
             << "' in configuration.\n";
      return 1;
    }

    const auto &allDomains = DomainConstructor::all();
    auto findRegisteredDomain = [&](StringRef name) -> const DomainConstructor * {
      for (const auto &d : allDomains) {
        if (d.name() == name)
          return &d;
      }
      return nullptr;
    };
    auto containsToken = [](StringRef spec, StringRef needle) {
      SmallVector<StringRef, 8> pieces;
      spec.split(pieces, ',');
      for (StringRef p : pieces) {
        if (p.trim() == needle)
          return true;
      }
      return false;
    };

    DomainConstructor domain;
    std::string domainSource;
    bool fallbackToFirst = false;

    if (!AbstractDomainName.getValue().empty()) {
      SmallVector<StringRef, 8> pieces;
      StringRef(AbstractDomainName.getValue()).split(pieces, ',');
      unsigned validCount = 0;
      for (StringRef piece : pieces) {
        StringRef trimmed = piece.trim();
        if (trimmed.empty())
          continue;
        if (!findRegisteredDomain(trimmed)) {
          errs() << "Error: unknown domain '" << trimmed
                 << "'. Use --list-domains.\n";
          return 1;
        }
        ++validCount;
      }
      if (validCount == 0) {
        errs() << "Error: empty --abstract-domain specification.\n";
        return 1;
      }
      config.set("AbstractDomain", "Variant", AbstractDomainName.getValue());
      domainSource = "command line";
    }

    DomainConstructor configuredDomain = config.get<DomainConstructor>(
        "AbstractDomain", "Variant", DomainConstructor());
    std::string domainSpec =
        config.get<std::string>("AbstractDomain", "Variant", "");
    if (!AbstractDomainName.empty()) {
      domainSpec = AbstractDomainName.getValue();
    } else if (!configuredDomain.isInvalid()) {
      domainSource = !hasExternalConfig ? "built-in defaults" : "config";
    } else if (!allDomains.empty()) {
      domainSpec = findRegisteredDomain("Interval")
                       ? std::string("Interval")
                       : allDomains.front().name();
      config.set("AbstractDomain", "Variant", domainSpec);
      configuredDomain = config.get<DomainConstructor>(
          "AbstractDomain", "Variant", DomainConstructor());
      fallbackToFirst = true;
      domainSource = "built-in default";
    }

    if (memoryVariant == "RegionModel" && !aaOff) {
      if (const DomainConstructor *rvDom =
              findRegisteredDomain("RegionValues")) {
        if (!domainSpec.empty()) {
          if (!containsToken(domainSpec, "RegionValues")) {
            domainSpec += ", RegionValues";
            config.set("AbstractDomain", "Variant", domainSpec);
          }
          domain = config.get<DomainConstructor>("AbstractDomain", "Variant",
                                                 DomainConstructor());
        } else if (!configuredDomain.isInvalid()) {
          domain = DomainConstructor::product(
              std::vector<DomainConstructor>{configuredDomain, *rvDom});
        } else {
          domain = *rvDom;
        }
      } else {
        domain = config.get<DomainConstructor>("AbstractDomain", "Variant",
                                               DomainConstructor());
      }
    } else {
      domain = !domainSpec.empty()
                   ? config.get<DomainConstructor>("AbstractDomain", "Variant",
                                                   DomainConstructor())
                   : configuredDomain;
    }

    if (domain.isInvalid()) {
      if (AbstractDomainName.empty())
        errs() << "Error: no abstract domains registered.\n";
      else
        errs() << "Error: unknown domain '" << AbstractDomainName.getValue()
               << "'. Use --list-domains.\n";
      return 1;
    }

    if (runningChecks && targetFunc->getName() == "main" &&
        memoryVariant == "RegionModel") {
      config.set("RegionModel", "SeedEntryGlobals", true);
    }

    std::string configSource;
    if (!ConfigFile.empty()) {
      configSource = ConfigFile.getValue();
    } else if (const char *env = std::getenv("SYMBOLIC_ABSTRACTION_CONFIG")) {
      configSource = std::string(env) + " (SYMBOLIC_ABSTRACTION_CONFIG)";
    } else {
      configSource = "<built-in defaults>";
    }

    const bool usingBuiltInDefaults = configSource == "<built-in defaults>";

    auto classifyOrigin = [&](bool setViaCLI) -> std::string {
      if (setViaCLI)
        return "command line";
      if (usingBuiltInDefaults)
        return "default";
      return "config";
    };

    std::string fragmentStrategyValue = config.get<std::string>(
        "FragmentDecomposition", "Strategy", "Edges");
    std::string fragmentOrigin =
        classifyOrigin(!FragmentStrategy.getValue().empty());

    std::string analyzerVariant =
        config.get<std::string>("Analyzer", "Variant", "UnilateralAnalyzer");
    bool incremental = config.get<bool>("Analyzer", "Incremental", true);
    int wideningDelay = config.get<int>("Analyzer", "WideningDelay", 1);
    int wideningFrequency = config.get<int>("Analyzer", "WideningFrequency", 1);
    std::string wideningOrigin =
        classifyOrigin(WideningDelay >= 0 || WideningFrequency >= 0);

    int addressBits = config.get<int>("MemoryModel", "AddressBits", -1);
    std::string memoryOrigin =
        classifyOrigin(!MemoryModelVariant.getValue().empty());

    printEffectiveConfiguration(
        configSource, domain.name(), domainSource, fallbackToFirst,
        fragmentStrategyValue, fragmentOrigin, analyzerVariant, incremental,
        wideningDelay, wideningFrequency, wideningOrigin, memoryVariant,
        addressBits, memoryOrigin);

    outs() << "Analyzing function: " << targetFunc->getName() << "\n";

    if (!isInSSAForm(targetFunc)) {
      errs() << "Warning: Not in SSA form. Run mem2reg pass first.\n";
    }

    std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
    std::unique_ptr<HeapRegionOracle> oracle;
    if (!aaOff && (memoryVariant == "RegionModel" || runningChecks)) {
      aa = precomputedAA ? precomputedAA
                         : createVerificationAliasAnalysis(
                               *module, AliasAnalysisVariant.getValue());
      oracle = std::make_unique<HeapRegionOracle>(*module, aa.get());
    }

    ModuleContext mctx(module.get(), config);
    if (oracle)
      mctx.setHeapRegionOracle(oracle.get());

    // Check requested properties (--check, --check-assertions, --check-memsafety).
    std::vector<PropertyKind> effectiveProps = requestedProps;
    if (effectiveProps.empty()) {
      if (CheckAssertions)
        effectiveProps.push_back(PropertyKind::Assertion);
      else if (CheckMemSafety) {
        effectiveProps.push_back(PropertyKind::NullDereference);
        effectiveProps.push_back(PropertyKind::BufferOverflow);
      }
    }

    if (!Interprocedural) {
      FunctionContext fctx(targetFunc, &mctx);
      auto fragments = FragmentDecomposition::For(fctx);
      auto analyzer = Analyzer::New(fctx, fragments, domain);

      if (!effectiveProps.empty()) {
        const PropertyCheckReport report = checkFunctionProperties(
            analyzer.get(), targetFunc, effectiveProps, oracle.get());
        report.print(outs(), CheckVerbose || Verbose || requestedProps.empty());
        const std::size_t violations = report.totals.potentialViolations();
        return (violations < 128) ? static_cast<int>(violations) : 1;
      }

      printEntryResult(analyzer.get(), targetFunc);
      if (ShowAllBlocks) {
        printAllBlocksResults(analyzer.get(), targetFunc);
      } else {
        printExitBlocksResults(analyzer.get(), targetFunc);
      }

      outs() << "Analysis completed successfully.\n";
      return 0;
    }

    InterproceduralOptions ipOpts;
    ipOpts.callStringDepth = CallStringDepthOpt.getValue();
    ipOpts.maxCacheEntriesPerCallee =
        std::max<unsigned>(1u, MaxCallCacheOpt.getValue());
    ipOpts.analyzeRecursiveFunctions = AnalyzeRecursiveOpt.getValue();
    if (WideningDelay >= 0)
      ipOpts.widenDelay = static_cast<unsigned>(WideningDelay.getValue());
    ipOpts.seedEntryGlobals =
        (entryFuncs.size() == 1 && entryFuncs.front()->getName() == "main" &&
         memoryVariant == "RegionModel");

    InterproceduralAnalyzer interAnalyzer(mctx, entryFuncs, ipOpts);
    interAnalyzer.analyze();

    if (!effectiveProps.empty()) {
      PropertyCheckReport totalReport;
      totalReport.properties.assign(effectiveProps.begin(), effectiveProps.end());
      std::vector<const Function *> constEntries(entryFuncs.begin(),
                                                 entryFuncs.end());
      const std::unordered_set<const BasicBlock *> mustBlocks =
          computeMustReachableBlocks(constEntries);
      SymAbsCallAssumptionHook callHook = interAnalyzer.makeCheckCallHook();

      std::vector<Function *> funcsToCheck;
      if (FunctionName.getNumOccurrences() > 0) {
        funcsToCheck.push_back(targetFunc);
      } else {
        std::unordered_set<Function *> seen;
        for (Function *rf : interAnalyzer.reachableFunctions()) {
          if (rf && !rf->isDeclaration() && !rf->empty() &&
              seen.insert(rf).second)
            funcsToCheck.push_back(rf);
        }
        for (Function *ef : entryFuncs) {
          for (Function *gf :
               gatherReachableDefinedFunctions(*module, ef, oracle.get())) {
            if (gf && !gf->isDeclaration() && !gf->empty() &&
                seen.insert(gf).second)
              funcsToCheck.push_back(gf);
          }
        }
      }

      for (Function *fn : funcsToCheck) {
        const FunctionContext *fnCtx = interAnalyzer.functionContextFor(fn);
        std::unique_ptr<FunctionContext> fallbackCtx;
        if (!fnCtx) {
          fallbackCtx = mctx.createFunctionContext(fn);
          fnCtx = fallbackCtx.get();
        }
        std::map<const BasicBlock *, MemorySafetyState> fnMemoryStates;
        if (oracle)
          fnMemoryStates = computeFunctionMemorySafetyStates(
              *fn, oracle.get(), module->getDataLayout());
        for (BasicBlock &bb : *fn) {
          const MemorySafetyState *memoryState = nullptr;
          if (auto it = fnMemoryStates.find(&bb); it != fnMemoryStates.end())
            memoryState = &it->second;
          const AbstractValue *bbState = interAnalyzer.at(fn, &bb);
          std::unique_ptr<AbstractValue> bottomFallback;
          if (!bbState) {
            bottomFallback =
                DomainConstructor(fnCtx->getConfig()).makeBottom(*fnCtx, &bb,
                                                                  false);
            bbState = bottomFallback.get();
          }
          checkBlockWithSymAbsState(*fnCtx, &bb, bbState, effectiveProps,
                                    totalReport, callHook,
                                    mustBlocks.count(&bb) > 0, oracle.get(),
                                    memoryState);
        }
      }
      totalReport.print(outs(),
                        CheckVerbose || Verbose || requestedProps.empty());
      const std::size_t violations = totalReport.totals.potentialViolations();
      return (violations < 128) ? static_cast<int>(violations) : 1;
    }

    auto printValue = [](const AbstractValue *val) {
      if (!val || val->isBottom()) {
        outs() << "bottom\n";
        return;
      }
      PrettyPrinter pp(true);
      val->prettyPrint(pp);
      outs() << pp.str() << "\n";
    };

    if (!targetFunc->empty()) {
      outs() << "\nAnalysis result at entry:\n";
      printValue(interAnalyzer.at(targetFunc, &targetFunc->getEntryBlock()));
    }
    if (ShowAllBlocks) {
      outs() << "\nAnalysis results for all basic blocks:\n";
      for (BasicBlock &BB : *targetFunc) {
        outs() << "\n--- Basic block: " << BB.getName() << " ---\n";
        outs() << "At beginning:\n";
        printValue(interAnalyzer.at(targetFunc, &BB));
        outs() << "After execution:\n";
        printValue(interAnalyzer.after(targetFunc, &BB));
      }
    } else {
      outs() << "\nAnalysis results at exit blocks:\n";
      for (BasicBlock &BB : *targetFunc) {
        if (isa<ReturnInst>(BB.getTerminator())) {
          outs() << "\n--- Exit block: " << BB.getName() << " ---\n";
          printValue(interAnalyzer.after(targetFunc, &BB));
        }
      }
    }

    outs() << "Analysis completed successfully.\n";

  } catch (const std::exception &e) {
    errs() << "Error during analysis: " << e.what() << "\n";
    return 1;
  }
  return 0;
}

#include "Verification/Plasma/PlasmaSymAbs.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/HeapRegionOracle.h"
#include "Verification/Plasma/Interpreter/DagInterpreter.h"
#include "Verification/Plasma/Interpreter/IcfgInterpreter.h"
#include "Verification/Plasma/Interpreter/NoOpEnterCallRegistrar.h"
#include "Verification/Plasma/Interpreter/WtoInterpreter.h"
#include "Verification/Plasma/Log/PlasmaLogger.h"
#include "Verification/Plasma/Procedure/ProcedureResources.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"
#include "Verification/Plasma/Storage/MapBasedStorage.h"
#include "Verification/Plasma/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"
#include "Verification/Plasma/SymAbs/SymAbsCallSummarizer.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <queue>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

using namespace lotus::plasma;

namespace {
bool profileEnabled() { return std::getenv("LOTUS_PLASMA_PROFILE") != nullptr; }

/// Owns the SymAbsAI module/function/Z3 context alongside the returned
/// AbstractValue so Z3 expressions in `state` never outlive `z3::context`.
/// Declaration order ensures `state` is destroyed BEFORE `mctx`!
struct SymAbsResultOwner {
  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  std::unique_ptr<symabs_ai::ModuleContext> mctx;
  std::unique_ptr<symabs_ai::FunctionContext> fctx;
  std::unique_ptr<symabs_ai::FragmentDecomposition> fragDecomp;
  std::unique_ptr<symabs_ai::DomainConstructor> dom;
  std::unique_ptr<symabs_ai::Analyzer> analyzer;
  std::unique_ptr<PlasmaSymAbsDomain> symDom;
  SymAbsState state;
};

bool domainNeedsBlockModel(llvm::StringRef spec) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  spec.split(parts, ',');
  for (llvm::StringRef part : parts) {
    llvm::StringRef trimmed = part.trim();
    if (trimmed == "ValidRegion" || trimmed == "ConstRegion" ||
        trimmed == "VarRegion" || trimmed == "MemRegion" ||
        trimmed == "NoAlias") {
      return true;
    }
  }
  return false;
}

bool domainNeedsRegionModel(llvm::StringRef spec) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  spec.split(parts, ',');
  for (llvm::StringRef part : parts) {
    if (part.trim() == "RegionValues") {
      return true;
    }
  }
  return false;
}

bool isAliasAnalysisOffSpec(llvm::StringRef spec) {
  llvm::StringRef v = spec.trim();
  return v.equals_insensitive("off") || v.equals_insensitive("none") ||
         v.equals_insensitive("false");
}

void attachPrecomputedRegionOracle(
    const llvm::Module &M, const PlasmaSymAbsOptions &options,
    const std::shared_ptr<SymAbsResultOwner> &owner) {
  const bool aaOff = isAliasAnalysisOffSpec(options.aliasAnalysis);
  const bool wantsRegion = domainNeedsRegionModel(options.abstractDomain) ||
                           (options.useRegionModel && !aaOff);
  if (!aaOff && wantsRegion && options.precomputedAliasAnalysis) {
    owner->aa = options.precomputedAliasAnalysis;
    owner->oracle =
        std::make_unique<symabs_ai::HeapRegionOracle>(M, owner->aa.get());
    owner->mctx->setHeapRegionOracle(owner->oracle.get());
  }
}

void logProfileTiming(const char *stage,
                      std::chrono::steady_clock::duration elapsed) {
  if (!profileEnabled()) {
    return;
  }
  const auto ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
  llvm::errs() << "[plasma-profile] " << stage << ": " << ms << " ms\n";
}
} // namespace

static bool isSupportedSymAbsValueType(llvm::Type *ty,
                                       const PlasmaSymAbsOptions &opt) {
  if (!ty)
    return false;
  if (ty->isVoidTy())
    return true;
  // Non-value/control-only types that can appear as operands (e.g., branch
  // targets).
  if (ty->isLabelTy() || ty->isMetadataTy() || ty->isTokenTy())
    return true;
  if (ty->isPointerTy())
    return true;
  if (ty->isIntegerTy())
    return ty->getIntegerBitWidth() <= 64;
  if (opt.allowDouble && ty->isDoubleTy())
    return true;
  return false;
}

static bool isUnsupportedSymAbsInstruction(const llvm::Instruction &I) {
  // These are either not encoded at all (placeholder `true`) or rely on LLVM
  // exception handling machinery we currently don't model.
  return llvm::isa<llvm::IndirectBrInst>(I) || llvm::isa<llvm::InvokeInst>(I) ||
         llvm::isa<llvm::ResumeInst>(I) || llvm::isa<llvm::LandingPadInst>(I) ||
         llvm::isa<llvm::CleanupReturnInst>(I) ||
         llvm::isa<llvm::CatchReturnInst>(I) ||
         llvm::isa<llvm::CatchSwitchInst>(I) ||
         llvm::isa<llvm::FuncletPadInst>(I) ||
         llvm::isa<llvm::CleanupPadInst>(I) ||
         llvm::isa<llvm::CatchPadInst>(I) || llvm::isa<llvm::FenceInst>(I) ||
         llvm::isa<llvm::AtomicCmpXchgInst>(I) ||
         llvm::isa<llvm::AtomicRMWInst>(I) || llvm::isa<llvm::VAArgInst>(I) ||
         llvm::isa<llvm::ExtractElementInst>(I) ||
         llvm::isa<llvm::InsertElementInst>(I) ||
         llvm::isa<llvm::ShuffleVectorInst>(I) ||
         llvm::isa<llvm::ExtractValueInst>(I) ||
         llvm::isa<llvm::InsertValueInst>(I) ||
         llvm::isa<llvm::AddrSpaceCastInst>(I);
}

static void validateLlvmSubsetOrThrow(const llvm::Module &M,
                                      const llvm::Function &F,
                                      const PlasmaSymAbsOptions &opt) {
  if (!opt.validateLlvmSubset)
    return;

  std::vector<std::string> issues;
  issues.reserve(16);

  auto addIssue = [&](llvm::Twine msg) {
    if (issues.size() < 20)
      issues.push_back(msg.str());
  };

  // Validate `F` and, when recursive summaries are enabled, all reachable
  // defined direct callees.
  std::vector<const llvm::Function *> toValidate;
  std::unordered_set<const llvm::Function *> seenFuncs;
  std::queue<const llvm::Function *> fwork;
  toValidate.push_back(&F);
  seenFuncs.insert(&F);
  fwork.push(&F);
  while (opt.recursive && !fwork.empty()) {
    const llvm::Function *curF = fwork.front();
    fwork.pop();
    for (const llvm::BasicBlock &BB : *curF) {
      for (const llvm::Instruction &I : BB) {
        const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!CB)
          continue;
        const llvm::Function *callee = CB->getCalledFunction();
        if (callee && !callee->isDeclaration() && !callee->empty() &&
            seenFuncs.insert(callee).second) {
          toValidate.push_back(callee);
          fwork.push(callee);
        }
      }
    }
  }

  const llvm::DataLayout &DL = M.getDataLayout();
  const unsigned ptrBits = std::max(1u, DL.getPointerSizeInBits(0));

  for (const llvm::Function *curF : toValidate) {
    std::string fnTag =
        (curF == &F) ? std::string()
                     : (" (in callee `" + curF->getName().str() + "`)");

    for (const llvm::Argument &A : curF->args()) {
      if (!isSupportedSymAbsValueType(A.getType(), opt)) {
        std::string s;
        llvm::raw_string_ostream os(s);
        os << "unsupported argument type" << fnTag << ": ";
        A.getType()->print(os);
        addIssue(os.str());
      }
    }
    if (!isSupportedSymAbsValueType(curF->getReturnType(), opt)) {
      std::string s;
      llvm::raw_string_ostream os(s);
      os << "unsupported return type" << fnTag << ": ";
      curF->getReturnType()->print(os);
      addIssue(os.str());
    }

    for (const llvm::BasicBlock &BB : *curF) {
      for (const llvm::Instruction &I : BB) {
        if (isUnsupportedSymAbsInstruction(I)) {
          addIssue(llvm::Twine("unsupported instruction") + fnTag + ": " +
                   llvm::Instruction::getOpcodeName(I.getOpcode()));
          continue;
        }

        // Types must be representable by SymAbsAI's Z3 encoding.
        if (!isSupportedSymAbsValueType(I.getType(), opt)) {
          std::string s;
          llvm::raw_string_ostream os(s);
          os << "unsupported instruction result type" << fnTag << " in "
             << I.getOpcodeName() << ": ";
          I.getType()->print(os);
          addIssue(os.str());
        }

        for (const llvm::Use &U : I.operands()) {
          llvm::Value *V = U.get();
          if (!V)
            continue;
          if (!isSupportedSymAbsValueType(V->getType(), opt)) {
            std::string s;
            llvm::raw_string_ostream os(s);
            os << "unsupported operand type" << fnTag << " used by "
               << I.getOpcodeName() << ": ";
            V->getType()->print(os);
            addIssue(os.str());
          }
        }

        // Floating-point casts are not supported (double-only model).
        if (llvm::isa<llvm::FPTruncInst>(I) || llvm::isa<llvm::FPExtInst>(I)) {
          addIssue(llvm::Twine("unsupported floating-point cast") + fnTag +
                   ": " + llvm::Instruction::getOpcodeName(I.getOpcode()));
        }

        // Avoid known crash in getelementptr encoding when index bitwidth > ptr
        // bitwidth.
        if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
          for (const auto *idxIt = GEP->idx_begin(); idxIt != GEP->idx_end();
               ++idxIt) {
            llvm::Value *Idx = idxIt->get();
            if (!Idx)
              continue;
            llvm::Type *Ty = Idx->getType();
            if (Ty->isIntegerTy() && Ty->getIntegerBitWidth() > ptrBits) {
              addIssue(llvm::Twine("unsupported gep index width (> pointer width)") +
                       fnTag);
              break;
            }
          }
        }

        if (issues.size() >= 20)
          break;
      }
      if (issues.size() >= 20)
        break;
    }
    if (issues.size() >= 20)
      break;
  }

  if (issues.empty())
    return;

  std::string msg;
  llvm::raw_string_ostream os(msg);
  os << "PlasmaSymAbs: unsupported LLVM IR for function `" << F.getName()
     << "`.\n";
  os << "Supported subset: integers (<=64-bit), pointers";
  if (opt.allowDouble)
    os << ", and double";
  os << ".\n";
  os << "Issues (first " << issues.size() << "):\n";
  for (const auto &s : issues)
    os << "  - " << s << "\n";
  throw std::invalid_argument(os.str());
}

static symabs_ai::configparser::Config
makeConfig(const PlasmaSymAbsOptions &opt, bool forceRecursive = false) {
  symabs_ai::configparser::Config cfg;
  const bool enableRecursive = opt.recursive || forceRecursive;
  cfg.set("ModuleContext", "Recursive", enableRecursive);
  if (enableRecursive) {
    cfg.set("ModuleContext", "MaxRecursionDepth", -1);
    cfg.set("ModuleContext", "MaxSummaryBlocks", 0);
  }
  cfg.set("Analyzer", "Variant", opt.analyzerVariant);
  cfg.set("AbstractDomain", "Variant", opt.abstractDomain);
  cfg.set("FunctionContext", "RepresentAllInstructions",
          opt.representAllInstructions);
  const llvm::StringRef aaRef = llvm::StringRef(opt.aliasAnalysis).trim();
  const bool aaOff = aaRef.equals_insensitive("off") ||
                     aaRef.equals_insensitive("none") ||
                     aaRef.equals_insensitive("false");
  if (domainNeedsRegionModel(opt.abstractDomain) ||
      (opt.useRegionModel && !aaOff)) {
    cfg.set("MemoryModel", "Variant", llvm::StringRef("RegionModel"));
    cfg.set("AliasAnalysis", "Variant", opt.aliasAnalysis);
  } else if (domainNeedsBlockModel(opt.abstractDomain)) {
    cfg.set("MemoryModel", "Variant", llvm::StringRef("BlockModel"));
  }
  if (opt.wideningDelay >= 0)
    cfg.set("Analyzer", "WideningDelay", opt.wideningDelay);
  if (opt.wideningFrequency >= 1)
    cfg.set("Analyzer", "WideningFrequency", opt.wideningFrequency);
  cfg.set("Analyzer", "SolverTimeoutMs", opt.solverTimeoutMs);
  cfg.set("Analyzer", "TransfCacheSize", opt.transfCacheSize);
  return cfg;
}

static SymAbsState runForTarget(const llvm::Module &M, const llvm::Function &F,
                                llvm::BasicBlock *target,
                                const PlasmaSymAbsOptions &options) {
  const auto overallStart = std::chrono::steady_clock::now();

  auto stageStart = std::chrono::steady_clock::now();
  validateLlvmSubsetOrThrow(M, F, options);
  logProfileTiming("validateLlvmSubset",
                   std::chrono::steady_clock::now() - stageStart);

  // Configure PlasmaLogger from options.
  PlasmaLogLevel level = options.logLevel;
  if (options.progressStream && level == PlasmaLogLevel::None)
    level = PlasmaLogLevel::Progress;
  if (level != PlasmaLogLevel::None) {
    PlasmaLogger::setOutputStream(options.progressStream ? options.progressStream
                                                       : &llvm::errs());
    PlasmaLogger::setLevel(level);
  }

  symabs_ai::Analyzer::resetBestTransformerCallCount();
  symabs_ai::Analyzer::resetSmtSolverCallCount();
  auto cfg = makeConfig(options);

  // SymAbsAI expects non-const pointers (it mutates analysis state
  // and queries IR properties through non-const APIs).
  auto *mod = const_cast<llvm::Module *>(&M);
  auto *fun = const_cast<llvm::Function *>(&F);

  auto owner = std::make_shared<SymAbsResultOwner>();

  PlasmaLogger::progress("Building module context...");
  stageStart = std::chrono::steady_clock::now();
  owner->mctx = std::make_unique<symabs_ai::ModuleContext>(mod, cfg);
  attachPrecomputedRegionOracle(M, options, owner);
  logProfileTiming("ModuleContext",
                   std::chrono::steady_clock::now() - stageStart);
  PlasmaLogger::progress("Building function context and analyzer...");
  stageStart = std::chrono::steady_clock::now();
  owner->fctx = owner->mctx->createFunctionContext(fun);
  owner->fragDecomp = std::make_unique<symabs_ai::FragmentDecomposition>(
      symabs_ai::FragmentDecomposition::For(*owner->fctx));
  const auto fcfg = owner->fctx->getConfig();
  owner->dom = std::make_unique<symabs_ai::DomainConstructor>(fcfg);
  owner->analyzer =
      symabs_ai::Analyzer::New(*owner->fctx, *owner->fragDecomp, *owner->dom);
  logProfileTiming("FunctionContext+Analyzer",
                   std::chrono::steady_clock::now() - stageStart);

  PlasmaStats stats;
  PlasmaSymAbsDomain domain(*owner->fctx, *owner->dom, *owner->analyzer);
  NeverFluid<SymAbsState> fluid;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;

  auto initial = domain.makeTopAt(&fun->getEntryBlock(), /*after=*/false);

  PlasmaLogger::progress("Running fixpoint interpretation...");
  stageStart = std::chrono::steady_clock::now();
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoInterpreter<SymAbsState> wto(stats, domain, fluid, std::move(loopOpts));
    owner->state = wto.interpretToBlock(*fun, *target, initial);
  } else {
    DagInterpreter<Transition, SymAbsState> ipr(stats, domain, fluid);
    FixpointLoopSummarizer<Transition, SymAbsState> loopSum(
        stats, domain, fluid, ipr, nullptr, loopOpts);
    ipr.setLoopSummarizer(loopSum);

    PlasmaLogger::progress("Building procedure resources (regex DAG)...");
    auto resStart = std::chrono::steady_clock::now();
    ProcedureResources res(stats, *fun, {target});
    logProfileTiming("ProcedureResources",
                     std::chrono::steady_clock::now() - resStart);
    owner->state = ipr.interpretForSingleMarker(
        res.getRegexDag(), res.getDagOverlayPathToLois(), initial);
  }
  logProfileTiming("Interpret", std::chrono::steady_clock::now() - stageStart);
  PlasmaLogger::progress(
      "bestTransformer calls: " +
      std::to_string(symabs_ai::Analyzer::getBestTransformerCallCount()) +
      ", SMT solver calls: " +
      std::to_string(symabs_ai::Analyzer::getSmtSolverCallCount()));
  if (profileEnabled()) {
    llvm::errs() << "[plasma-profile] bestTransformer calls: "
                 << symabs_ai::Analyzer::getBestTransformerCallCount()
                 << ", SMT solver calls: "
                 << symabs_ai::Analyzer::getSmtSolverCallCount() << "\n";
    logProfileTiming("Total", std::chrono::steady_clock::now() - overallStart);
  }
  if (!owner->state)
    return nullptr;
  return SymAbsState(owner, owner->state.get());
}

static SymAbsState runForReturn(const llvm::Module &M, const llvm::Function &F,
                                const PlasmaSymAbsOptions &options) {
  const auto overallStart = std::chrono::steady_clock::now();

  auto stageStart = std::chrono::steady_clock::now();
  validateLlvmSubsetOrThrow(M, F, options);
  logProfileTiming("validateLlvmSubset",
                   std::chrono::steady_clock::now() - stageStart);

  // Configure PlasmaLogger from options.
  PlasmaLogLevel level = options.logLevel;
  if (options.progressStream && level == PlasmaLogLevel::None)
    level = PlasmaLogLevel::Progress;
  if (level != PlasmaLogLevel::None) {
    PlasmaLogger::setOutputStream(options.progressStream ? options.progressStream
                                                       : &llvm::errs());
    PlasmaLogger::setLevel(level);
  }

  symabs_ai::Analyzer::resetBestTransformerCallCount();
  symabs_ai::Analyzer::resetSmtSolverCallCount();
  auto cfg = makeConfig(options);

  auto *mod = const_cast<llvm::Module *>(&M);
  auto *fun = const_cast<llvm::Function *>(&F);

  auto owner = std::make_shared<SymAbsResultOwner>();

  PlasmaLogger::progress("Building module context...");
  stageStart = std::chrono::steady_clock::now();
  owner->mctx = std::make_unique<symabs_ai::ModuleContext>(mod, cfg);
  attachPrecomputedRegionOracle(M, options, owner);
  logProfileTiming("ModuleContext",
                   std::chrono::steady_clock::now() - stageStart);
  PlasmaLogger::progress("Building function context and analyzer...");
  stageStart = std::chrono::steady_clock::now();
  owner->fctx = owner->mctx->createFunctionContext(fun);
  owner->fragDecomp = std::make_unique<symabs_ai::FragmentDecomposition>(
      symabs_ai::FragmentDecomposition::For(*owner->fctx));
  const auto fcfg = owner->fctx->getConfig();
  owner->dom = std::make_unique<symabs_ai::DomainConstructor>(fcfg);
  owner->analyzer =
      symabs_ai::Analyzer::New(*owner->fctx, *owner->fragDecomp, *owner->dom);
  logProfileTiming("FunctionContext+Analyzer",
                   std::chrono::steady_clock::now() - stageStart);

  PlasmaStats stats;
  PlasmaSymAbsDomain domain(*owner->fctx, *owner->dom, *owner->analyzer);
  NeverFluid<SymAbsState> fluid;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;

  auto initial = domain.makeTopAt(&fun->getEntryBlock(), /*after=*/false);

  PlasmaLogger::progress("Running fixpoint interpretation...");
  stageStart = std::chrono::steady_clock::now();
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoInterpreter<SymAbsState> wto(stats, domain, fluid, std::move(loopOpts));
    owner->state = wto.interpretForReturn(*fun, initial);
  } else {
    DagInterpreter<Transition, SymAbsState> ipr(stats, domain, fluid);
    FixpointLoopSummarizer<Transition, SymAbsState> loopSum(
        stats, domain, fluid, ipr, nullptr, loopOpts);
    ipr.setLoopSummarizer(loopSum);

    PlasmaLogger::progress("Building procedure resources (regex DAG)...");
    auto resStart = std::chrono::steady_clock::now();
    ProcedureResources res(stats, *fun, std::vector<llvm::BasicBlock *>{});
    logProfileTiming("ProcedureResources",
                     std::chrono::steady_clock::now() - resStart);
    owner->state = ipr.interpretForSingleMarker(
        res.getRegexDag(), res.getDagOverlayPathToReturn(), initial);
  }
  logProfileTiming("Interpret", std::chrono::steady_clock::now() - stageStart);
  PlasmaLogger::progress(
      "bestTransformer calls: " +
      std::to_string(symabs_ai::Analyzer::getBestTransformerCallCount()) +
      ", SMT solver calls: " +
      std::to_string(symabs_ai::Analyzer::getSmtSolverCallCount()));
  if (profileEnabled()) {
    llvm::errs() << "[plasma-profile] bestTransformer calls: "
                 << symabs_ai::Analyzer::getBestTransformerCallCount()
                 << ", SMT solver calls: "
                 << symabs_ai::Analyzer::getSmtSolverCallCount() << "\n";
    logProfileTiming("Total", std::chrono::steady_clock::now() - overallStart);
  }
  if (!owner->state)
    return nullptr;
  return SymAbsState(owner, owner->state.get());
}

SymAbsState lotus::plasma::analyzeSymAbsTo(const llvm::Module &M,
                                         const llvm::Function &F,
                                         const llvm::BasicBlock &target,
                                         const PlasmaSymAbsOptions &options) {
  return runForTarget(M, F, const_cast<llvm::BasicBlock *>(&target), options);
}

bool lotus::plasma::isReachableSymAbs(const llvm::Module &M,
                                    const llvm::Function &F,
                                    const llvm::BasicBlock &target,
                                    const PlasmaSymAbsOptions &options) {
  const SymAbsState out = analyzeSymAbsTo(M, F, target, options);
  return out && !out->isBottom();
}

SymAbsState
lotus::plasma::analyzeSymAbsToReturn(const llvm::Module &M,
                                   const llvm::Function &F,
                                   const PlasmaSymAbsOptions &options) {
  return runForReturn(M, F, options);
}

namespace {

bool moduleHasInvoke(const llvm::Module &M) {
  for (const llvm::Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;
    for (const llvm::BasicBlock &BB : F) {
      if (llvm::isa<llvm::InvokeInst>(BB.getTerminator()))
        return true;
    }
  }
  return false;
}

SymAbsState runInterproceduralSymAbs(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, llvm::BasicBlock *targetBlockOrNull,
    const PlasmaSymAbsOptions &options) {
  if (entries.empty() || targetFunc.isDeclaration() || targetFunc.empty())
    return nullptr;

  PlasmaSymAbsOptions validateOpts = options;
  validateOpts.recursive = true;
  for (const llvm::Function *entry : entries) {
    if (entry && !entry->isDeclaration() && !entry->empty())
      validateLlvmSubsetOrThrow(M, *entry, validateOpts);
  }

  PlasmaLogLevel level = options.logLevel;
  if (options.progressStream && level == PlasmaLogLevel::None)
    level = PlasmaLogLevel::Progress;
  if (level != PlasmaLogLevel::None) {
    PlasmaLogger::setOutputStream(options.progressStream ? options.progressStream
                                                       : &llvm::errs());
    PlasmaLogger::setLevel(level);
  }

  const bool hasInvoke = moduleHasInvoke(M);
  auto cfg = makeConfig(options, /*forceRecursive=*/hasInvoke);
  if (!hasInvoke)
    cfg.set("ModuleContext", "Recursive", false);

  auto owner = std::make_shared<SymAbsResultOwner>();
  const bool aaOff = isAliasAnalysisOffSpec(options.aliasAnalysis);
  const bool wantsRegion =
      domainNeedsRegionModel(options.abstractDomain) ||
      (options.useRegionModel && !aaOff);
  if (!aaOff && wantsRegion) {
    owner->aa = options.precomputedAliasAnalysis
                    ? options.precomputedAliasAnalysis
                    : symabs_ai::createVerificationAliasAnalysis(
                          const_cast<llvm::Module &>(M), options.aliasAnalysis);
    owner->oracle = std::make_unique<symabs_ai::HeapRegionOracle>(
        M, owner->aa.get());
  }
  if (wantsRegion && entries.size() == 1 && entries.front() &&
      entries.front()->getName() == "main") {
    cfg.set("RegionModel", "SeedEntryGlobals", true);
  }

  auto *mod = const_cast<llvm::Module *>(&M);
  auto *rootFn = const_cast<llvm::Function *>(entries.front());
  owner->mctx = std::make_unique<symabs_ai::ModuleContext>(mod, cfg);
  if (owner->oracle)
    owner->mctx->setHeapRegionOracle(owner->oracle.get());
  owner->fctx = owner->mctx->createFunctionContext(rootFn);
  owner->fragDecomp = std::make_unique<symabs_ai::FragmentDecomposition>(
      symabs_ai::FragmentDecomposition::For(*owner->fctx));
  owner->dom =
      std::make_unique<symabs_ai::DomainConstructor>(owner->fctx->getConfig());
  owner->analyzer = symabs_ai::Analyzer::New(
      *owner->fctx, *owner->fragDecomp, *owner->dom);
  owner->symDom = std::make_unique<PlasmaSymAbsDomain>(
      *owner->fctx, *owner->dom, *owner->analyzer);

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

  SymAbsContextCallSummarizer summarizer(M, *owner->symDom, fluid, callOpts,
                                         loopOpts, options.engine);
  owner->symDom->setContextSensitiveCallSummaries(true);
  owner->symDom->setReturnSummaryResolver(
      [&](const llvm::CallBase &call,
          const symabs_ai::FunctionContext &callerFctx,
          const symabs_ai::ValueMapping &vmOut, const llvm::Function *callee,
          const symabs_ai::AbstractValue *summaryToken) {
        return summarizer.resolveReturnConstraint(call, callerFctx, vmOut,
                                                  callee, summaryToken);
      });

  SymAbsState icfgInitial = owner->symDom->top();
  if (entries.size() == 1) {
    symabs_ai::domains::seedEntryGlobalsInAbstractState(icfgInitial.get(),
                                                        *owner->fctx);
  }

  llvm::BasicBlock *queryBB =
      targetBlockOrNull
          ? targetBlockOrNull
          : const_cast<llvm::BasicBlock *>(&targetFunc.getEntryBlock());
  std::vector<CallGraph::LOI> lois = {{&targetFunc, queryBB}};
  MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<SymAbsState> icfg(
        M, entries, lois, stats, *owner->symDom, fluid, icfgInitial,
        owner->oracle.get(), loopOpts, callOpts);
    icfg.setCallSummarizerFactory([&](WtoInterpreter<SymAbsState> &) {
      return std::unique_ptr<ICallSummarizer<SymAbsState>>(
          new ForwardingSymAbsCallSummarizer(summarizer));
    });
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<SymAbsState> icfg(
        M, entries, lois, stats, *owner->symDom, fluid, icfgInitial,
        owner->oracle.get());
    icfg.setLoopFixpointOptions(loopOpts);
    icfg.setCallSummarizerOptions(callOpts);
    icfg.setCallSummarizerFactory([&](DagInterpreter<Transition, SymAbsState> &) {
      return std::unique_ptr<ICallSummarizer<SymAbsState>>(
          new ForwardingSymAbsCallSummarizer(summarizer));
    });
    icfg.interpret(storage);
  }

  auto it = storage.getMap().find(queryBB);
  if (it == storage.getMap().end() || owner->symDom->isBottom(it->second)) {
    owner->symDom->setReturnSummaryResolver({});
    return nullptr;
  }

  if (targetBlockOrNull) {
    owner->state = it->second;
  } else if (options.engine == PlasmaEngineKind::Wto) {
    WtoInterpreter<SymAbsState> wto(stats, *owner->symDom, fluid, loopOpts);
    owner->state = wto.interpretForReturn(targetFunc, it->second, &summarizer);
  } else {
    DagInterpreter<Transition, SymAbsState> ipr(stats, *owner->symDom, fluid);
    FixpointLoopSummarizer<Transition, SymAbsState> loopSum(
        stats, *owner->symDom, fluid, ipr, nullptr, loopOpts);
    ipr.setLoopSummarizer(loopSum);
    ipr.setCallSummarizer(&summarizer);
    const ProcedureResources res(stats, targetFunc,
                                 std::vector<llvm::BasicBlock *>{},
                                 std::vector<const llvm::Function *>{});
    owner->state = ipr.interpretForSingleMarker(
        res.getRegexDag(), res.getDagOverlayPathToReturn(), it->second);
  }

  owner->symDom->setReturnSummaryResolver({});
  if (!owner->state)
    return nullptr;
  return SymAbsState(owner, owner->state.get());
}

} // namespace

SymAbsState lotus::plasma::analyzeSymAbsInterproceduralTo(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const llvm::BasicBlock &target,
    const PlasmaSymAbsOptions &options) {
  return runInterproceduralSymAbs(M, entries, targetFunc,
                                  const_cast<llvm::BasicBlock *>(&target),
                                  options);
}

SymAbsState lotus::plasma::analyzeSymAbsInterproceduralToReturn(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const PlasmaSymAbsOptions &options) {
  return runInterproceduralSymAbs(M, entries, targetFunc, nullptr, options);
}

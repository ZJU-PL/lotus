//===-- Verification/Plasma/PropertyChecker.cpp -----------------------------===//
//
// Assertion and runtime/memory-safety property checker orchestration for Plasma.
//
// Contains LOI & reachable-function gathering, threshold collection, companion
// analyses (LifetimeDomain, UninitializedDomain), NativeCheckContext setup,
// native domain dispatch, and the public entrypoints.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Checker/NativePropertyRunner.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Plasma/Engine/Summarizers/LoopThresholds.h"
#include "Verification/Plasma/Memory/ReferenceBounds.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/MemorySafetyTracker.h"
#include "Verification/SymAbsAI/Core/Integration/OverflowSites.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace lotus::plasma;

namespace {

using lotus::plasma::detail::isErrorTrapCall;
using lotus::plasma::detail::isPredicateAssertName;
using lotus::plasma::detail::wantsProp;
using symabs_ai::getDirectCalledFunction;

bool blockContainsCheckSite(const llvm::BasicBlock &BB,
                            llvm::ArrayRef<PropertyKind> properties) {
  const bool wantAssert = wantsProp(properties, PropertyKind::Assertion);
  const bool wantDivZero = wantsProp(properties, PropertyKind::DivisionByZero);
  const bool wantShift = wantsProp(properties, PropertyKind::ShiftOutOfBounds);
  const bool wantOverflow =
      wantsProp(properties, PropertyKind::SignedIntOverflow);
  const bool wantNull = wantsProp(properties, PropertyKind::NullDereference);
  const bool wantBof = wantsProp(properties, PropertyKind::BufferOverflow);
  const bool wantExtraMemory =
      wantsProp(properties, PropertyKind::UseAfterFree) ||
      wantsProp(properties, PropertyKind::DoubleFree) ||
      wantsProp(properties, PropertyKind::UninitializedRead) ||
      wantsProp(properties, PropertyKind::PointerAlignment);
  const bool wantDoubleFree = wantsProp(properties, PropertyKind::DoubleFree);
  const bool wantPtrCompare =
      wantsProp(properties, PropertyKind::PointerCompare);
  const bool wantUnsignedOverflow =
      wantsProp(properties, PropertyKind::UnsignedIntOverflow);

  for (const llvm::Instruction &I : BB) {
    if (llvm::isa<llvm::PHINode>(&I))
      continue;
    if (wantAssert) {
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
          if ((isPredicateAssertName(callee->getName()) &&
               CB->arg_size() >= 1) ||
              isErrorTrapCall(*CB)) {
            return true;
          }
        }
      }
    }
    if (wantDivZero && (I.getOpcode() == llvm::Instruction::SDiv ||
                        I.getOpcode() == llvm::Instruction::UDiv ||
                        I.getOpcode() == llvm::Instruction::SRem ||
                        I.getOpcode() == llvm::Instruction::URem)) {
      return true;
    }
    if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                      I.getOpcode() == llvm::Instruction::LShr ||
                      I.getOpcode() == llvm::Instruction::AShr)) {
      return true;
    }
    if ((wantOverflow && symabs_ai::isSignedOverflowSite(I)) ||
        (wantUnsignedOverflow && symabs_ai::isUnsignedOverflowSite(I)))
      return true;
    if ((wantNull || wantBof) &&
        (llvm::isa<llvm::LoadInst>(&I) || llvm::isa<llvm::StoreInst>(&I) ||
         llvm::isa<llvm::AtomicRMWInst>(&I) ||
         llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
         llvm::isa<llvm::AnyMemIntrinsic>(&I))) {
      return true;
    }
    if (wantExtraMemory &&
        (llvm::isa<llvm::LoadInst>(&I) || llvm::isa<llvm::StoreInst>(&I) ||
         llvm::isa<llvm::AtomicRMWInst>(&I) ||
         llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
         llvm::isa<llvm::AllocaInst>(&I) ||
         llvm::isa<llvm::AnyMemIntrinsic>(&I)))
      return true;
    if (wantPtrCompare) {
      if (const auto *IC = llvm::dyn_cast<llvm::ICmpInst>(&I))
        if (IC->getOperand(0)->getType()->isPointerTy() && IC->isRelational())
          return true;
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I))
        if (BO->getOpcode() == llvm::Instruction::Sub &&
            llvm::isa<llvm::PtrToIntInst>(BO->getOperand(0)) &&
            llvm::isa<llvm::PtrToIntInst>(BO->getOperand(1)))
          return true;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      const auto kind = symabs_ai::classifyLibcMemoryOp(*CB);
      if (kind == symabs_ai::LibcMemoryOpKind::Free) {
        if (wantBof || wantDoubleFree)
          return true;
      } else if (kind != symabs_ai::LibcMemoryOpKind::None &&
                 kind != symabs_ai::LibcMemoryOpKind::Realloc &&
                 (wantNull || wantBof || wantExtraMemory)) {
        return true;
      } else if (wantNull && !CB->isInlineAsm() && CB->getCalledOperand() &&
                 !getDirectCalledFunction(*CB)) {
        return true;
      }
    }
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Companion Domain Runner (LifetimeDomain & UninitializedDomain, compiled once)
//===----------------------------------------------------------------------===//

template <typename CompanionDomT> struct CompanionAnalysis {
  using State = typename CompanionDomT::State;

  CompanionDomT domain;
  PlasmaStats stats;
  NeverFluid<State> fluid;
  MapBasedStorage<const llvm::BasicBlock *, State> storage;
  std::unique_ptr<IcfgInterpreter<State>> icfg;
  std::unique_ptr<DagInterpreter<Transition, State>> dagIpr;
  std::unique_ptr<FixpointLoopSummarizer<Transition, State>> loopSum;
  std::unique_ptr<WtoInterpreter<State>> wtoIpr;
  std::unique_ptr<InterpretCallSummarizer<State>> callSum;

  CompanionAnalysis(lotus::AliasAnalysisWrapper *aa,
                    const symabs_ai::HeapRegionOracle *oracle)
      : domain(nullptr, aa, oracle) {}

  State entryStateFor(const llvm::BasicBlock *bb) const {
    auto it = storage.getMap().find(bb);
    return (it != storage.getMap().end()) ? it->second : domain.bottom();
  }
};

template <typename CompanionDomT>
std::unique_ptr<CompanionAnalysis<CompanionDomT>> runCompanionDomainAnalysis(
    const llvm::Module &M, const std::vector<CallGraph::LOI> &lois,
    bool interprocedural, llvm::ArrayRef<const llvm::Function *> icfgEntries,
    const llvm::Function *singleEntryFn,
    const typename CompanionDomT::State &initialState, PlasmaEngineKind engine,
    const LoopFixpointOptions &loopOpts, const CallSummarizerOptions &callOpts,
    const symabs_ai::HeapRegionOracle *oracle) {
  using State = typename CompanionDomT::State;
  auto comp = std::make_unique<CompanionAnalysis<CompanionDomT>>(
      oracle ? oracle->getAliasAnalysis() : nullptr, oracle);

  if (!interprocedural) {
    if (!singleEntryFn)
      return comp;
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(lois.size());
    for (const auto &loi : lois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));
    NoOpEnterCallRegistrar<State> noop;
    if (engine == PlasmaEngineKind::Wto) {
      WtoInterpreter<State> wtoIpr(comp->stats, comp->domain, comp->fluid,
                                   loopOpts);
      std::unordered_set<const llvm::BasicBlock *> loiSet(loiBlocks.begin(),
                                                          loiBlocks.end());
      std::unordered_set<const llvm::Function *> emptyEnters;
      wtoIpr.interpretProcedure(*singleEntryFn, initialState, loiSet,
                                emptyEnters, comp->storage, noop, nullptr);
    } else {
      ProcedureResources res(comp->stats, *singleEntryFn, loiBlocks);
      DagInterpreter<Transition, State> ipr(comp->stats, comp->domain,
                                            comp->fluid);
      FixpointLoopSummarizer<Transition, State> loopSum(
          comp->stats, comp->domain, comp->fluid, ipr, nullptr, loopOpts);
      ipr.setLoopSummarizer(loopSum);
      ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                             initialState, comp->storage, noop);
    }
    comp->storage.addDefaultsAndGetMap(loiBlocks, comp->domain.bottom());
    return comp;
  }

  if (engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<State> wtoIcfg(M, icfgEntries, lois, comp->stats,
                                      comp->domain, comp->fluid, initialState,
                                      oracle, loopOpts, callOpts);
    wtoIcfg.setProgramEntry(singleEntryFn);
    wtoIcfg.interpret(comp->storage);
    comp->wtoIpr = std::make_unique<WtoInterpreter<State>>(
        comp->stats, comp->domain, comp->fluid, loopOpts);
    WtoInterpreter<State> *wtoPtr = comp->wtoIpr.get();
    auto *csHolder = &comp->callSum;
    comp->callSum = std::make_unique<InterpretCallSummarizer<State>>(
        comp->stats, M, comp->domain,
        [wtoPtr, csHolder](const llvm::Function &callee,
                           const State &entryIn) -> State {
          return wtoPtr->interpretForReturn(callee, entryIn, csHolder->get());
        },
        callOpts);
  } else {
    comp->icfg = std::make_unique<IcfgInterpreter<State>>(
        M, icfgEntries, lois, comp->stats, comp->domain, comp->fluid,
        initialState, oracle);
    comp->icfg->setProgramEntry(singleEntryFn);
    comp->icfg->setLoopFixpointOptions(loopOpts);
    comp->icfg->setCallSummarizerOptions(callOpts);
    comp->icfg->interpret(comp->storage);
    comp->dagIpr = std::make_unique<DagInterpreter<Transition, State>>(
        comp->stats, comp->domain, comp->fluid);
    comp->loopSum = std::make_unique<FixpointLoopSummarizer<Transition, State>>(
        comp->stats, comp->domain, comp->fluid, *comp->dagIpr, nullptr,
        loopOpts);
    comp->dagIpr->setLoopSummarizer(*comp->loopSum);
    comp->callSum = std::make_unique<InterpretCallSummarizer<State>>(
        comp->stats, M, comp->icfg->procedureResourceCache(), *comp->dagIpr,
        comp->domain, callOpts);
    comp->dagIpr->setCallSummarizer(comp->callSum.get());
  }
  return comp;
}

std::vector<int64_t> trimThresholdsCentered(std::vector<int64_t> raw,
                                            std::size_t maxCount) {
  std::sort(raw.begin(), raw.end());
  raw.erase(std::unique(raw.begin(), raw.end()), raw.end());
  if (raw.size() <= maxCount || maxCount < 2)
    return raw;
  std::vector<int64_t> kept;
  kept.reserve(maxCount);
  const auto zeroIt = std::lower_bound(raw.begin(), raw.end(), int64_t{0});
  const std::size_t zeroPos = static_cast<std::size_t>(zeroIt - raw.begin());
  const std::size_t negBudget = std::min<std::size_t>(zeroPos, maxCount / 4);
  const std::size_t startIdx = zeroPos - negBudget;
  const std::size_t endIdx = std::min(raw.size(), startIdx + maxCount - 2);
  kept.push_back(raw.front());
  for (std::size_t i = startIdx; i < endIdx; ++i)
    kept.push_back(raw[i]);
  kept.push_back(raw.back());
  std::sort(kept.begin(), kept.end());
  kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
  return kept;
}

std::vector<int64_t> collectPropertyThresholds(const llvm::Function &F,
                                               std::size_t maxCount = 64) {
  std::vector<int64_t> raw = collectLoopThresholds(F, maxCount);
  auto pushWithNeighbors = [&](int64_t c) {
    raw.push_back(c);
    if (c > std::numeric_limits<int64_t>::min())
      raw.push_back(c - 1);
    if (c < std::numeric_limits<int64_t>::max())
      raw.push_back(c + 1);
  };
  auto pushConst = [&](const llvm::Value *v) {
    const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
    if (!CI || CI->getBitWidth() <= 1 || CI->getBitWidth() > 64)
      return;
    const int64_t s = CI->getSExtValue();
    pushWithNeighbors(s);
    if (CI->getBitWidth() < 64) {
      const int64_t u = static_cast<int64_t>(CI->getZExtValue());
      if (u != s)
        pushWithNeighbors(u);
    }
  };
  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        pushConst(Cmp->getOperand(0));
        pushConst(Cmp->getOperand(1));
      } else if (const auto *SW = llvm::dyn_cast<llvm::SwitchInst>(&I)) {
        unsigned added = 0;
        for (const auto &c : SW->cases()) {
          pushConst(c.getCaseValue());
          if (++added >= 16)
            break;
        }
      }
      if (raw.size() >= maxCount * 4)
        break;
    }
    if (raw.size() >= maxCount * 4)
      break;
  }
  return trimThresholdsCentered(std::move(raw), maxCount);
}

PropertyCheckReport dispatchNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options) {
  llvm::StringRef domSpec = llvm::StringRef(options.abstractDomain).trim();
  if (auto rep = detail::dispatchBasicNativePropertyChecks(
          M, entryFunctions, filterFunction, properties, interprocedural, aa,
          oracle, options, domSpec)) {
    return std::move(*rep);
  }
  if (auto rep = detail::dispatchRelationalNativePropertyChecks(
          M, entryFunctions, filterFunction, properties, interprocedural, aa,
          oracle, options, domSpec)) {
    return std::move(*rep);
  }
  if (auto rep = detail::dispatchProductNativePropertyChecks(
          M, entryFunctions, filterFunction, properties, interprocedural, aa,
          oracle, options, domSpec)) {
    return std::move(*rep);
  }
  throw std::invalid_argument(
      "Unsupported native domain for property checking: '" + domSpec.str() +
      "'. Supported: Interval, Octagon, PackedOctagon, Zone, PackedZone, "
      "BVSOctagon, BVSFD2Octagon, BVSFD4Octagon, BVSFD8Octagon, "
      "BVSZone, BVSFD2Zone, BVSFD4Zone, BVME, BVI, BVMI, "
      "Wrapped, SplitWrapped, SplitWrappedInterval, KnownBits, TNum, "
      "SplitWrappedKnownBits, SplitWrappedCongruence, Congruence, Gauge, "
      "GaugeCongruence, GaugeSplitWrapped, IntervalCongruence, "
      "WrappedCongruence, OctagonCongruence, OctagonSplitWrapped, "
      "PackedOctagonSplitWrapped, OctagonSplitWrappedKnownBits, "
      "PackedOctagonSplitWrappedKnownBits, ZoneCongruence, ZoneSplitWrapped, "
      "PackedZoneSplitWrapped, ZoneSplitWrappedKnownBits, "
      "PackedZoneSplitWrappedKnownBits, Sign, SignExplicitValue, "
      "TermSplitWrapped, PartitionedInterval, PartitionedSplitWrapped, "
      "MemoryPackedOctagon, MemoryPackedZone, Uninitialized, Lifetime, Eq, "
      "ExplicitValue.");
}

} // namespace

namespace lotus {
namespace plasma {
namespace detail {

bool isPredicateAssertName(llvm::StringRef name) {
  return name == "__VERIFIER_assert" || name == "__ikos_assert" ||
         name == "__clam_assert" || name == "clam_assert" ||
         name == "verifier.assert";
}

bool isErrorTrapCall(const llvm::CallBase &CB) {
  const llvm::Function *callee = getDirectCalledFunction(CB);
  if (!callee)
    return false;
  llvm::StringRef name = callee->getName();
  if (name == "__assert_fail" || name == "__assert_rtn" ||
      name == "__assert_func" || name == "__VERIFIER_error" ||
      name == "__VERIFIER_abort" || name == "llvm.trap" ||
      name == "llvm.debugtrap" || name == "__builtin_trap" ||
      name == "verifier.error" || name == "seahorn.fail" ||
      name == "__seahorn_error" || name.startswith("__ubsan_handle_")) {
    return true;
  }
  return callee->doesNotReturn() && name.contains_insensitive("assert") &&
         !isPredicateAssertName(name);
}

bool isAliasAnalysisEnabled(llvm::StringRef spec) {
  llvm::StringRef v = spec.trim();
  return !v.equals_insensitive("off") && !v.equals_insensitive("none") &&
         !v.equals_insensitive("false");
}

std::vector<CallGraph::LOI>
gatherCheckLoisForFunctions(llvm::ArrayRef<const llvm::Function *> funcs,
                            llvm::ArrayRef<PropertyKind> properties) {
  std::vector<CallGraph::LOI> lois;
  for (const llvm::Function *F : funcs) {
    if (!F || F->isDeclaration() || F->empty())
      continue;
    for (const llvm::BasicBlock &BB : *F) {
      if (blockContainsCheckSite(BB, properties)) {
        lois.emplace_back(F, const_cast<llvm::BasicBlock *>(&BB));
      }
    }
  }
  return lois;
}

ReachableFunctions gatherReachableDefinedFunctions(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const symabs_ai::HeapRegionOracle *oracle) {
  ReachableFunctions out;
  std::unordered_set<const llvm::Function *> visited;
  std::deque<const llvm::Function *> queue;
  for (const llvm::Function *F : entries) {
    if (F && !F->isDeclaration() && !F->empty() && visited.insert(F).second) {
      queue.push_back(F);
      out.all.push_back(F);
    }
  }
  bool sawUnknownIndirect = false;
  auto exploreQueue = [&]() {
    while (!queue.empty()) {
      const llvm::Function *cur = queue.front();
      queue.pop_front();
      for (const llvm::BasicBlock &BB : *cur) {
        for (const llvm::Instruction &I : BB) {
          const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
          if (!CB)
            continue;
          const llvm::Function *directCallee = CB->getCalledFunction();
          if (directCallee) {
            if (!directCallee->isDeclaration() && !directCallee->empty() &&
                visited.insert(directCallee).second) {
              queue.push_back(directCallee);
              out.all.push_back(directCallee);
            }
            continue;
          }
          if (CB->isInlineAsm())
            continue;
          if (const llvm::Function *castCallee = getDirectCalledFunction(*CB)) {
            // Bitcast direct calls are not followed by CallGraph::buildCalls;
            // seed them as top-initialized indirect entries so they are still
            // analyzed soundly.
            if (!castCallee->isDeclaration() && !castCallee->empty() &&
                visited.insert(castCallee).second) {
              out.indirectEntries.push_back(castCallee);
              out.all.push_back(castCallee);
              queue.push_back(castCallee);
            }
          } else if (oracle) {
            const symabs_ai::ResolvedCallTargets rct =
                oracle->resolveCallTargets(*CB);
            if (rct.isClosed) {
              for (const llvm::Function *tgt : rct.targets) {
                if (tgt && !tgt->isDeclaration() && !tgt->empty() &&
                    visited.insert(tgt).second) {
                  out.indirectEntries.push_back(tgt);
                  out.all.push_back(tgt);
                  queue.push_back(tgt);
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

  exploreQueue();
  if (sawUnknownIndirect) {
    if (!M.isMaterialized()) {
      if (llvm::Error err = const_cast<llvm::Module &>(M).materializeAll()) {
        llvm::consumeError(std::move(err));
        return out;
      }
    }
    for (const llvm::Function &F : M) {
      if (F.isDeclaration() || F.empty())
        continue;
      if (F.hasAddressTaken() && visited.insert(&F).second) {
        out.indirectEntries.push_back(&F);
        out.all.push_back(&F);
        queue.push_back(&F);
      }
    }
    exploreQueue();
  }
  return out;
}

void seedNonZeroEntryGlobals(
    NonZeroState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(eg.key, eg.value.intVal.isZero()
                                                 ? NonZeroFact::Zero
                                                 : NonZeroFact::NonZero);
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.regionMemory().strongUpdate(eg.key, NonZeroFact::Zero);
      } else if (eg.value.kind ==
                 symabs_ai::ConstantScalarInit::Kind::Pointer) {
        st.regionMemory().strongUpdate(eg.key, NonZeroFact::NonZero);
      }
    }
  }
}

struct NativeCheckContextImpl {
  ReferenceBounds referenceBounds;
  std::unordered_map<
      const llvm::Function *,
      std::map<const llvm::BasicBlock *, symabs_ai::MemorySafetyState>>
      memoryStatesByFunction;
  std::unordered_set<const llvm::BasicBlock *> mustBlocks;
  std::unique_ptr<CompanionAnalysis<LifetimeDomain>> lifeComp;
  std::unique_ptr<CompanionAnalysis<UninitializedDomain>> uninitComp;
};

NativeCheckContext::NativeCheckContext() = default;
NativeCheckContext::~NativeCheckContext() = default;
NativeCheckContext::NativeCheckContext(NativeCheckContext &&) noexcept = default;
NativeCheckContext &
NativeCheckContext::operator=(NativeCheckContext &&) noexcept = default;

bool NativeCheckContext::isMustReachable(const llvm::BasicBlock *bb) const {
  return impl && impl->mustBlocks.count(bb) > 0;
}

ReferenceBounds &NativeCheckContext::referenceBounds() const {
  return impl->referenceBounds;
}

const symabs_ai::MemorySafetyState *
NativeCheckContext::memoryStateFor(const llvm::Function *F,
                                   const llvm::BasicBlock *bb) const {
  if (!impl)
    return nullptr;
  auto msIt = impl->memoryStatesByFunction.find(F);
  if (msIt == impl->memoryStatesByFunction.end())
    return nullptr;
  auto blockIt = msIt->second.find(bb);
  return (blockIt != msIt->second.end()) ? &blockIt->second : nullptr;
}

const LifetimeDomain *NativeCheckContext::lifetimeDomain() const {
  return (impl && impl->lifeComp) ? &impl->lifeComp->domain : nullptr;
}

ICallSummarizer<LifetimeState> *
NativeCheckContext::lifetimeCallSummarizer() const {
  return (impl && impl->lifeComp) ? impl->lifeComp->callSum.get() : nullptr;
}

LifetimeState
NativeCheckContext::lifetimeEntryStateFor(const llvm::BasicBlock *bb) const {
  return (impl && impl->lifeComp) ? impl->lifeComp->entryStateFor(bb)
                                  : LifetimeState::top();
}

const UninitializedDomain *NativeCheckContext::uninitDomain() const {
  return (impl && impl->uninitComp) ? &impl->uninitComp->domain : nullptr;
}

ICallSummarizer<UninitializedState> *
NativeCheckContext::uninitCallSummarizer() const {
  return (impl && impl->uninitComp) ? impl->uninitComp->callSum.get() : nullptr;
}

UninitializedState
NativeCheckContext::uninitEntryStateFor(const llvm::BasicBlock *bb) const {
  return (impl && impl->uninitComp) ? impl->uninitComp->entryStateFor(bb)
                                    : UninitializedState::top();
}

NativeCheckContext prepareNativeCheckContext(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions *propOpts) {
  NativeCheckContext ctx;
  if (properties.empty() || entryFunctions.empty())
    return ctx;

  ReachableFunctions reachableFns;
  std::vector<const llvm::Function *> targetFuncs;
  if (filterFunction) {
    targetFuncs.push_back(filterFunction);
  } else if (interprocedural) {
    reachableFns = gatherReachableDefinedFunctions(M, entryFunctions, oracle);
    targetFuncs = reachableFns.all;
  } else {
    targetFuncs.assign(entryFunctions.begin(), entryFunctions.end());
  }

  ctx.lois = gatherCheckLoisForFunctions(targetFuncs, properties);
  if (ctx.lois.empty())
    return ctx;

  ctx.empty = false;
  ctx.impl = std::make_unique<NativeCheckContextImpl>();

  ctx.enableBackwardRefinement =
      propOpts && propOpts->enableBackwardRefinement;
  ctx.backwardRefinementDepth =
      propOpts ? propOpts->backwardRefinementDepth : 4;
  ctx.enableContextDiagnosis =
      interprocedural && propOpts && propOpts->enableContextDiagnosis;
  ctx.contextDiagnosisDepth = propOpts ? propOpts->contextDiagnosisDepth : 2;
  ctx.contextDiagnosisMaxContexts =
      propOpts ? propOpts->contextDiagnosisMaxContexts : 8;
  ctx.contextDiagnosisMaxBlocks =
      propOpts ? propOpts->contextDiagnosisMaxBlocks : 64;

  // When backward warning refinement is enabled, also collect forward entry
  // states for CFG predecessor blocks up to `backwardRefinementDepth` hops
  // from check sites so backward CFG traversal has sound predecessor
  // invariants.
  ctx.interpretLois = ctx.lois;
  for (const auto &loi : ctx.lois)
    ctx.analyzedBlockSet.insert(loi.second);
  if (ctx.enableContextDiagnosis) {
    if (filterFunction && reachableFns.all.empty()) {
      reachableFns = gatherReachableDefinedFunctions(M, entryFunctions, oracle);
    }
    ctx.targetFunctions =
        filterFunction ? reachableFns.all : targetFuncs;
    std::unordered_set<const llvm::BasicBlock *> seenInterpretBlocks;
    seenInterpretBlocks.reserve(ctx.interpretLois.size() * 2 + 16);
    for (const auto &loi : ctx.interpretLois) {
      if (loi.second)
        seenInterpretBlocks.insert(loi.second);
    }
    for (const llvm::Function *caller : ctx.targetFunctions) {
      if (!caller || caller->isDeclaration() || caller->empty())
        continue;
      for (const llvm::BasicBlock &BB : *caller) {
        if (seenInterpretBlocks.count(&BB))
          continue;
        bool hasDirectDefinedCall = false;
        for (const llvm::Instruction &I : BB) {
          const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
          if (!CB || llvm::isa<llvm::InvokeInst>(CB))
            continue;
          const llvm::Function *callee = CB->getCalledFunction();
          if (callee && !callee->isDeclaration() && !callee->empty() &&
              callee->size() <= ctx.contextDiagnosisMaxBlocks) {
            hasDirectDefinedCall = true;
            break;
          }
        }
        if (hasDirectDefinedCall) {
          seenInterpretBlocks.insert(&BB);
          ctx.interpretLois.emplace_back(
              caller, const_cast<llvm::BasicBlock *>(&BB));
        }
      }
    }
  }
  if (ctx.enableBackwardRefinement && ctx.backwardRefinementDepth > 0) {
    struct PredQueueItem {
      const llvm::Function *fn;
      const llvm::BasicBlock *bb;
      unsigned depth;
    };
    std::deque<PredQueueItem> q;
    for (const auto &loi : ctx.lois)
      q.push_back({loi.first, loi.second, 0});
    while (!q.empty()) {
      PredQueueItem curItem = q.front();
      q.pop_front();
      if (curItem.depth >= ctx.backwardRefinementDepth || !curItem.bb)
        continue;
      for (const llvm::BasicBlock *pred : llvm::predecessors(curItem.bb)) {
        if (!pred)
          continue;
        if (ctx.analyzedBlockSet.insert(pred).second) {
          ctx.interpretLois.emplace_back(curItem.fn,
                                         const_cast<llvm::BasicBlock *>(pred));
          q.push_back({curItem.fn, pred, curItem.depth + 1});
        }
      }
    }
  }

  const bool wantLifetimeCompanion =
      wantsProp(properties, PropertyKind::UseAfterFree) ||
      wantsProp(properties, PropertyKind::DoubleFree);
  const bool wantUninitCompanion =
      wantsProp(properties, PropertyKind::UninitializedRead);
  const bool needsMemoryTracker =
      wantLifetimeCompanion || wantUninitCompanion ||
      wantsProp(properties, PropertyKind::PointerAlignment) ||
      wantsProp(properties, PropertyKind::PointerCompare);
  if (oracle && needsMemoryTracker) {
    for (const llvm::Function *tf : targetFuncs) {
      if (tf && !tf->isDeclaration() && !tf->empty())
        ctx.impl->memoryStatesByFunction.emplace(
            tf, symabs_ai::computeFunctionMemorySafetyStates(
                    *tf, oracle, M.getDataLayout()));
    }
  }

  ctx.impl->mustBlocks =
      interprocedural
          ? symabs_ai::computeMustReachableBlocks(entryFunctions)
          : symabs_ai::computeMustReachableBlocks(
                llvm::ArrayRef<const llvm::Function *>{entryFunctions.front()});

  ctx.engine = propOpts ? propOpts->engine : PlasmaEngineKind::Regex;
  if (propOpts) {
    ctx.loopOpts.widenDelay = propOpts->loopWidenDelay;
    ctx.loopOpts.enableNarrowing = propOpts->enableNarrowing;
    ctx.loopOpts.narrowingIterations = propOpts->narrowingIterations;
    ctx.callOpts.maxCacheEntriesPerCallee = propOpts->maxCallCacheEntries;
    ctx.callOpts.widenDelay = propOpts->loopWidenDelay;
    ctx.callOpts.analyzeRecursiveFunctions =
        propOpts->analyzeRecursiveFunctions;
  }

  const bool largeInterprocModule = interprocedural && targetFuncs.size() > 16;
  if (largeInterprocModule &&
      ctx.callOpts.maxCacheEntriesPerCallee >=
          static_cast<std::size_t>(std::numeric_limits<unsigned>::max())) {
    // Prevent exponential callee re-evaluation across large call graphs while
    // preserving common caller invariants via functional input caching & widening.
    ctx.callOpts.maxCacheEntriesPerCallee = 4;
    ctx.callOpts.maxWidenedSummarySteps = 2;
    ctx.callOpts.exemptSmallWrappers = true;
  }

  LoopFixpointOptions companionLoopOpts = ctx.loopOpts;
  companionLoopOpts.widenDelay = 0;
  companionLoopOpts.enableNarrowing = false;
  companionLoopOpts.usePerLoopThresholds = false;
  companionLoopOpts.thresholds.clear();

  CallSummarizerOptions companionCallOpts = ctx.callOpts;
  companionCallOpts.widenDelay = 0;
  if (largeInterprocModule &&
      companionCallOpts.maxCacheEntriesPerCallee > 2) {
    companionCallOpts.maxCacheEntriesPerCallee = 2;
    companionCallOpts.maxWidenedSummarySteps = 2;
    companionCallOpts.exemptSmallWrappers = true;
  }

  if (!interprocedural) {
    const llvm::Function &F = *entryFunctions.front();
    if (!propOpts || propOpts->useLoopThresholds) {
      ctx.loopOpts.usePerLoopThresholds = true;
      ctx.loopOpts.thresholds = collectPropertyThresholds(F);
    }

    if (wantLifetimeCompanion) {
      LifetimeState lifeInit = LifetimeState::top();
      LifetimeDomain::seedGlobals(lifeInit, M, oracle);
      ctx.impl->lifeComp = runCompanionDomainAnalysis<LifetimeDomain>(
          M, ctx.lois, /*interprocedural=*/false, {}, &F, lifeInit, ctx.engine,
          companionLoopOpts, ctx.callOpts, oracle);
    }
    if (wantUninitCompanion) {
      UninitializedState uninitInit = UninitializedState::top();
      UninitializedDomain::seedGlobalInitializers(uninitInit, M, oracle);
      ctx.impl->uninitComp = runCompanionDomainAnalysis<UninitializedDomain>(
          M, ctx.lois, /*interprocedural=*/false, {}, &F, uninitInit,
          ctx.engine, companionLoopOpts, ctx.callOpts, oracle);
    }
    return ctx;
  }

  ctx.icfgEntries.assign(entryFunctions.begin(), entryFunctions.end());
  for (const llvm::Function *indFn : reachableFns.indirectEntries)
    ctx.icfgEntries.push_back(indFn);
  if (!propOpts || propOpts->useLoopThresholds) {
    ctx.loopOpts.usePerLoopThresholds = true;
    // Keep a compact fallback threshold set for the Regex engine; WTO collects
    // exact per-loop thresholds on demand to avoid O(T^d) blowup in nested
    // loops across unrelated callees.
    std::vector<int64_t> modThresholds;
    for (const llvm::Function *tf : targetFuncs) {
      if (!tf || tf->isDeclaration() || tf->empty())
        continue;
      auto ft = collectPropertyThresholds(*tf, 16);
      modThresholds.insert(modThresholds.end(), ft.begin(), ft.end());
      if (modThresholds.size() > 128)
        break;
    }
    ctx.loopOpts.thresholds =
        trimThresholdsCentered(std::move(modThresholds), 16);
  }

  const auto *programEntry =
      entryFunctions.size() == 1 ? entryFunctions.front() : nullptr;
  if (wantLifetimeCompanion) {
    LifetimeState lifeInit = LifetimeState::top();
    LifetimeDomain::seedGlobals(lifeInit, M, oracle);
    ctx.impl->lifeComp = runCompanionDomainAnalysis<LifetimeDomain>(
        M, ctx.lois, /*interprocedural=*/true, ctx.icfgEntries, programEntry,
        lifeInit, ctx.engine, companionLoopOpts, companionCallOpts, oracle);
  }
  if (wantUninitCompanion) {
    UninitializedState uninitInit = UninitializedState::top();
    UninitializedDomain::seedGlobalInitializers(uninitInit, M, oracle);
    ctx.impl->uninitComp = runCompanionDomainAnalysis<UninitializedDomain>(
        M, ctx.lois, /*interprocedural=*/true, ctx.icfgEntries, programEntry,
        uninitInit, ctx.engine, companionLoopOpts, companionCallOpts, oracle);
  }
  return ctx;
}

} // namespace detail
} // namespace plasma
} // namespace lotus

PropertyCheckReport
lotus::plasma::analyzeFunctionProperties(const llvm::Module &M,
                                       const llvm::Function &F,
                                       llvm::ArrayRef<PropertyKind> properties,
                                       const PlasmaPropertyOptions &options) {
  if (F.isDeclaration() || F.empty() || properties.empty()) {
    PropertyCheckReport empty;
    empty.properties.assign(properties.begin(), properties.end());
    return empty;
  }
  if (options.interprocedural) {
    const llvm::Function *entry = &F;
    return analyzeInterproceduralProperties(M, entry, properties, options,
                                            /*filterFunction=*/nullptr);
  }
  if (options.logLevel != PlasmaLogLevel::None)
    PlasmaLogger::setLevel(options.logLevel);

  const llvm::Function *entry = &F;
  if (options.useSymAbs) {
    return detail::runSymAbsPropertyChecks(M, entry, &F, properties, options);
  }

  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  if (detail::isAliasAnalysisEnabled(options.aliasAnalysis)) {
    aa = options.precomputedAliasAnalysis
             ? options.precomputedAliasAnalysis
             : symabs_ai::createVerificationAliasAnalysis(
                   const_cast<llvm::Module &>(M), options.aliasAnalysis);
    oracle = std::make_unique<symabs_ai::HeapRegionOracle>(M, aa.get());
  }

  return dispatchNativePropertyChecks(M, entry, &F, properties, false, aa.get(),
                                      oracle.get(), options);
}

PropertyCheckReport lotus::plasma::analyzeInterproceduralProperties(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    llvm::ArrayRef<PropertyKind> properties, const PlasmaPropertyOptions &options,
    const llvm::Function *filterFunction) {
  if (properties.empty() || entryFunctions.empty()) {
    PropertyCheckReport empty;
    empty.properties.assign(properties.begin(), properties.end());
    return empty;
  }
  if (options.logLevel != PlasmaLogLevel::None)
    PlasmaLogger::setLevel(options.logLevel);

  PlasmaPropertyOptions ipOpts = options;
  ipOpts.interprocedural = true;

  if (ipOpts.useSymAbs) {
    return detail::runSymAbsPropertyChecks(M, entryFunctions, filterFunction,
                                           properties, ipOpts);
  }

  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  if (detail::isAliasAnalysisEnabled(ipOpts.aliasAnalysis)) {
    aa = ipOpts.precomputedAliasAnalysis
             ? ipOpts.precomputedAliasAnalysis
             : symabs_ai::createVerificationAliasAnalysis(
                   const_cast<llvm::Module &>(M), ipOpts.aliasAnalysis);
    oracle = std::make_unique<symabs_ai::HeapRegionOracle>(M, aa.get());
    if (entryFunctions.size() == 1 && entryFunctions.front())
      oracle->prepareGlobalScalars(*entryFunctions.front());
  }

  return dispatchNativePropertyChecks(M, entryFunctions, filterFunction,
                                      properties, true, aa.get(), oracle.get(),
                                      ipOpts);
}

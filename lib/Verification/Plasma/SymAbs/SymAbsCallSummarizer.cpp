//===-- Verification/Plasma/SymAbs/SymAbsCallSummarizer.cpp -----------------===//
//
// CLAM-aligned context-sensitive call summarizer for Plasma + SymAbsAI.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/SymAbs/SymAbsCallSummarizer.h"

#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/EnterCallRegistrar.h"
#include "Verification/Plasma/Engine/WtoInterpreter.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/SymAbsAI/Core/Foundation/ConcreteState.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"

#include <iterator>
#include <unordered_set>

using namespace lotus::plasma;

namespace {

bool isRepresentableIntOrPtrType(llvm::Type *ty) {
  return ty && (ty->isPointerTy() ||
                (ty->isIntegerTy() && ty->getIntegerBitWidth() >= 1 &&
                 ty->getIntegerBitWidth() <= 64));
}

std::optional<z3::expr>
callerValueExpr(const symabs_ai::FunctionContext &callerFctx,
                const symabs_ai::ValueMapping &vmCaller, llvm::Value *val) {
  if (!val)
    return std::nullopt;
  z3::context &z3 = callerFctx.getZ3();
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(val)) {
    if (CI->getBitWidth() >= 1 && CI->getBitWidth() <= 64) {
      return z3::expr(symabs_ai::ConcreteState::Value(
          &z3, CI->getZExtValue(), static_cast<int>(CI->getBitWidth())));
    }
    return std::nullopt;
  }
  if (llvm::isa<llvm::ConstantPointerNull>(val))
    return callerFctx.getMemoryModel().make_nullptr();
  if (callerFctx.isRepresentedValue(val) &&
      isRepresentableIntOrPtrType(val->getType())) {
    return vmCaller.getFullRepresentation(val);
  }
  return std::nullopt;
}

} // namespace

struct SymAbsContextCallSummarizer::StackGuard {
  std::vector<ActiveFrame> &frames;
  StackGuard(std::vector<ActiveFrame> &f, ActiveFrame frame) : frames(f) {
    frames.push_back(std::move(frame));
  }
  ~StackGuard() {
    if (!frames.empty())
      frames.pop_back();
  }
};

SymAbsContextCallSummarizer::SymAbsContextCallSummarizer(
    const llvm::Module &M, const PlasmaSymAbsDomain &symDom,
    const IFluid<SymAbsState> &fluid, CallSummarizerOptions options,
    LoopFixpointOptions loopOptions, PlasmaEngineKind engine)
    : M_(M), symDom_(symDom), fluid_(fluid), options_(options),
      loopOptions_(std::move(loopOptions)), engine_(engine) {}

SymAbsState
SymAbsContextCallSummarizer::summarize(const std::string &calleeName,
                                       const SymAbsState &inputAfterCall) {
  return summarizeInternal(nullptr, calleeName, inputAfterCall);
}

SymAbsState SymAbsContextCallSummarizer::summarizeCall(
    const Transition &t, const std::string &calleeName,
    const SymAbsState &inputAfterCall) {
  return summarizeInternal(t.call, calleeName, inputAfterCall);
}

SymAbsState SymAbsContextCallSummarizer::makeTokenForSummary(
    const llvm::Function &callee,
    std::shared_ptr<const CalleeExitSummary> summary) {
  if (!summary || summary->branches.empty())
    return symDom_.bottom();
  SymAbsState token = symDom_.makeTopAt(
      &const_cast<llvm::Function &>(callee).getEntryBlock(), /*after=*/false);
  tokenMap_.insert_or_assign(token.get(), TokenEntry{token, std::move(summary)});
  return token;
}

bool SymAbsContextCallSummarizer::exitSummaryLeq(
    const CalleeExitSummary &lhs, const CalleeExitSummary &rhs) const {
  for (const CalleeReturnBranch &lb : lhs.branches) {
    if (!lb.stateBeforeRet || symDom_.isBottom(lb.stateBeforeRet))
      continue;
    const CalleeReturnBranch *match = nullptr;
    for (const CalleeReturnBranch &rb : rhs.branches) {
      if (rb.retBB == lb.retBB && rb.retInst == lb.retInst) {
        match = &rb;
        break;
      }
    }
    if (!match || !match->stateBeforeRet ||
        !symDom_.leq(lb.stateBeforeRet, match->stateBeforeRet)) {
      return false;
    }
  }
  return true;
}

std::shared_ptr<const SymAbsContextCallSummarizer::CalleeExitSummary>
SymAbsContextCallSummarizer::joinExitSummaries(const llvm::Function &callee,
                                               const CalleeExitSummary &lhs,
                                               const CalleeExitSummary &rhs,
                                               bool widen) const {
  auto out = std::make_shared<CalleeExitSummary>();
  out->callee = &callee;
  for (const CalleeReturnBranch &lb : lhs.branches) {
    if (lb.stateBeforeRet && !symDom_.isBottom(lb.stateBeforeRet))
      out->branches.push_back(lb);
  }
  for (const CalleeReturnBranch &rb : rhs.branches) {
    if (!rb.stateBeforeRet || symDom_.isBottom(rb.stateBeforeRet))
      continue;
    bool merged = false;
    for (CalleeReturnBranch &ob : out->branches) {
      if (ob.retBB == rb.retBB && ob.retInst == rb.retInst) {
        SymAbsState joined = symDom_.join(ob.stateBeforeRet, rb.stateBeforeRet);
        ob.stateBeforeRet =
            widen ? symDom_.widen(ob.stateBeforeRet, joined) : std::move(joined);
        merged = true;
        break;
      }
    }
    if (!merged)
      out->branches.push_back(rb);
  }
  return out;
}

SymAbsState SymAbsContextCallSummarizer::evaluateWithRecursionFixpoint(
    const llvm::Function *callee, const SymAbsState &initialIn,
    std::shared_ptr<const CalleeExitSummary> &outSum) {
  auto emptySum = std::make_shared<CalleeExitSummary>();
  emptySum->callee = callee;

  ActiveFrame frame;
  frame.fn = callee;
  frame.entryInput = initialIn;
  frame.backInput = symDom_.bottom();
  frame.summaryGuess = emptySum;
  frame.summaryToken = symDom_.bottom();

  const std::size_t frameIdx = activeFrames_.size();
  StackGuard guard(activeFrames_, std::move(frame));

  std::shared_ptr<const CalleeExitSummary> finalSum;
  bool converged = false;
  bool wasDirty = false;
  const unsigned maxIters = std::max(1u, options_.maxRecursionIterations);
  for (unsigned iter = 0; iter < maxIters; ++iter) {
    ActiveFrame &curFrame = activeFrames_[frameIdx];
    curFrame.sawRecursiveCall = false;
    curFrame.backInput = symDom_.bottom();
    curFrame.dirty = false;

    const SymAbsState curIn = curFrame.entryInput;
    auto candSummary = computeCalleeExitSummary(*callee, curIn);

    ActiveFrame &afterFrame = activeFrames_[frameIdx];
    wasDirty = afterFrame.dirty;
    if (!afterFrame.sawRecursiveCall) {
      finalSum = std::move(candSummary);
      converged = true;
      break;
    }

    const SymAbsState oldIn = afterFrame.entryInput;
    const std::shared_ptr<const CalleeExitSummary> oldSum =
        afterFrame.summaryGuess;
    const SymAbsState mergedIn = symDom_.join(oldIn, afterFrame.backInput);
    if (symDom_.leq(mergedIn, oldIn) && exitSummaryLeq(*candSummary, *oldSum)) {
      SymAbsState bestIn = mergedIn;
      std::shared_ptr<const CalleeExitSummary> bestSum = candSummary;
      constexpr unsigned kMaxNarrowingIters = 2;
      for (unsigned nIter = 0; nIter < kMaxNarrowingIters; ++nIter) {
        if (nIter == 0 && symDom_.equal(bestIn, oldIn) &&
            exitSummaryLeq(*oldSum, *bestSum)) {
          break;
        }
        ActiveFrame &nf = activeFrames_[frameIdx];
        nf.sawRecursiveCall = false;
        nf.backInput = symDom_.bottom();
        nf.dirty = false;
        nf.entryInput = bestIn;
        nf.summaryGuess = bestSum;
        nf.summaryToken = makeTokenForSummary(*callee, bestSum);

        auto narrowed = computeCalleeExitSummary(*callee, bestIn);
        ActiveFrame &afterNf = activeFrames_[frameIdx];
        wasDirty = wasDirty || afterNf.dirty;
        if (!afterNf.sawRecursiveCall) {
          bestSum = std::move(narrowed);
          break;
        }
        const SymAbsState nextIn = symDom_.join(bestIn, afterNf.backInput);
        if (!symDom_.leq(nextIn, bestIn) ||
            !exitSummaryLeq(*narrowed, *bestSum)) {
          break;
        }
        const bool same = symDom_.equal(nextIn, bestIn) &&
                          exitSummaryLeq(*bestSum, *narrowed);
        bestIn = nextIn;
        bestSum = std::move(narrowed);
        if (same)
          break;
      }
      finalSum = std::move(bestSum);
      converged = true;
      break;
    }

    const bool doWiden = (iter >= options_.widenDelay);
    auto nextSum =
        joinExitSummaries(*callee, *oldSum, *candSummary, doWiden);
    afterFrame.entryInput =
        doWiden ? symDom_.widen(oldIn, mergedIn) : mergedIn;
    afterFrame.summaryGuess = nextSum;
    afterFrame.summaryToken = makeTokenForSummary(*callee, nextSum);
  }

  lastFrameWasDirty_ = wasDirty;
  if (!converged) {
    outSum.reset();
    return symDom_.makeTopAt(
        &const_cast<llvm::Function *>(callee)->getEntryBlock(),
        /*after=*/false);
  }
  outSum = finalSum;
  return makeTokenForSummary(*callee, std::move(finalSum));
}

SymAbsState SymAbsContextCallSummarizer::summarizeInternal(
    const llvm::CallBase *callSite, const std::string &calleeName,
    const SymAbsState &inputAfterCall) {
  if (symDom_.isBottom(inputAfterCall))
    return symDom_.bottom();

  const llvm::Function *callee = M_.getFunction(calleeName);
  if (!callee || callee->isDeclaration() || callee->empty())
    return inputAfterCall;

  // 1. Check active call stack first for direct or mutual recursion cycles.
  for (std::size_t i = activeFrames_.size(); i > 0; --i) {
    const std::size_t idx = i - 1;
    if (activeFrames_[idx].fn == callee) {
      if (!options_.analyzeRecursiveFunctions) {
        return symDom_.makeTopAt(
            &const_cast<llvm::Function *>(callee)->getEntryBlock(),
            /*after=*/false);
      }
      activeFrames_[idx].sawRecursiveCall = true;
      activeFrames_[idx].backInput =
          symDom_.join(activeFrames_[idx].backInput, inputAfterCall);
      for (std::size_t k = idx + 1; k < activeFrames_.size(); ++k)
        activeFrames_[k].dirty = true;
      return activeFrames_[idx].summaryToken;
    }
  }

  (void)callSite;
  // 2. Functional cache lookup keyed by (callee, entry).
  auto &entries = resultCache_[callee];
  for (const auto &entry : entries) {
    if (symDom_.equal(entry.input, inputAfterCall))
      return entry.token;
  }

  // 3. Optional call-depth limit (unbounded by default).
  if (activeFrames_.size() >= options_.maxCallDepth) {
    return symDom_.makeTopAt(
        &const_cast<llvm::Function *>(callee)->getEntryBlock(),
        /*after=*/false);
  }

  // 4. Optional per-callee summary cache budget (unbounded by default).
  if (entries.size() >= options_.maxCacheEntriesPerCallee) {
    auto topIt = topSummaryCache_.find(callee);
    if (topIt != topSummaryCache_.end())
      return topIt->second.token;

    SymAbsState topIn = symDom_.makeTopAt(
        &const_cast<llvm::Function *>(callee)->getEntryBlock(),
        /*after=*/false);
    std::shared_ptr<const CalleeExitSummary> summary;
    SymAbsState token =
        evaluateWithRecursionFixpoint(callee, topIn, summary);
    if (!lastFrameWasDirty_) {
      topSummaryCache_.emplace(
          callee, CachedEntry{topIn, token, std::move(summary)});
    }
    return token;
  }

  std::shared_ptr<const CalleeExitSummary> summary;
  SymAbsState token =
      evaluateWithRecursionFixpoint(callee, inputAfterCall, summary);
  if (!lastFrameWasDirty_) {
    resultCache_[callee].push_back(
        CachedEntry{inputAfterCall, token, std::move(summary)});
  }
  return token;
}

std::optional<z3::expr> SymAbsContextCallSummarizer::resolveReturnConstraint(
    const llvm::CallBase &call, const symabs_ai::FunctionContext &callerFctx,
    const symabs_ai::ValueMapping &vmCallAfter, const llvm::Function *callee,
    const symabs_ai::AbstractValue *summaryToken) const {
  if (!callee || !summaryToken)
    return std::nullopt;
  auto tIt = tokenMap_.find(summaryToken);
  if (tIt == tokenMap_.end() || tIt->second.token.expired() ||
      tIt->second.summary->callee != callee)
    return std::nullopt;

  const CalleeExitSummary &summary = *tIt->second.summary;
  z3::context &z3 = callerFctx.getZ3();
  if (summary.branches.empty())
    return z3.bool_val(false);

  const symabs_ai::FunctionContext &calleeFctx =
      symDom_.functionContextFor(callee);
  const std::string callTag =
      std::to_string(reinterpret_cast<std::uintptr_t>(&call));

  std::optional<z3::expr> callerResultExpr;
  if (!call.getType()->isVoidTy() &&
      isRepresentableIntOrPtrType(call.getType())) {
    auto *mutCall = const_cast<llvm::CallBase *>(&call);
    if (callerFctx.isRepresentedValue(mutCall))
      callerResultExpr = vmCallAfter.getFullRepresentation(mutCall);
  }

  auto renameAllConstants = [&](const z3::expr &e,
                                const std::string &prefix) -> z3::expr {
    const std::vector<z3::expr> consts = ::expr_constants(e);
    if (consts.empty())
      return e;
    z3::expr_vector src(z3), dst(z3);
    for (const z3::expr &c : consts) {
      const std::string newName = prefix + c.decl().name().str();
      src.push_back(c);
      dst.push_back(z3.constant(newName.c_str(), c.get_sort()));
    }
    return z3::expr(e).substitute(src, dst);
  };

  z3::expr disj = z3.bool_val(false);
  const auto *oracle = callerFctx.getModuleContext().getHeapRegionOracle();
  const auto *rm = dynamic_cast<const symabs_ai::memory::RegionModel *>(
      &callerFctx.getMemoryModel());
  const auto returnEdge = Transition::makeReturnSummary(
      0, call.getParent(), call.getParent(), 0, 0, callee, &call);
  const RegionCallFrame frame(rm ? oracle : nullptr, returnEdge);
  bool addedBranch = false;
  for (std::size_t bIdx = 0; bIdx < summary.branches.size(); ++bIdx) {
    const CalleeReturnBranch &br = summary.branches[bIdx];
    if (!br.retBB || !br.retInst || !br.stateBeforeRet ||
        br.stateBeforeRet->isBottom()) {
      continue;
    }
    addedBranch = true;
    auto calleeFrag = symabs_ai::FragmentDecomposition::FragmentForBody(
        calleeFctx, br.retBB);
    auto vmRet = symabs_ai::ValueMapping::before(
        calleeFctx, calleeFrag, const_cast<llvm::ReturnInst *>(br.retInst));
    const std::string branchPrefix =
        "__SYMRET_" + callTag + "_" + std::to_string(bIdx) + "_";

    z3::expr branchCond =
        renameAllConstants(br.stateBeforeRet->toFormula(vmRet, z3), branchPrefix);

    // The branch formula already contains the callee's region constraints.
    // Connect only its mapped outputs to the caller, using the same renamed
    // memory as that formula. A missing input/output slot remains unconstrained.
    if (rm && oracle) {
      const auto exitMem = renameAllConstants(vmRet.memory(), branchPrefix);
      const auto callerMem = vmCallAfter.memory();
      for (const auto &src : calleeFctx.regionSlots()) {
        auto key = frame.outputKey(src.key);
        const auto *dst = key ? callerFctx.findRegionSlot(*key) : nullptr;
        if (!dst || dst->isPointer != src.isPointer || dst->intBits != src.intBits)
          continue;
        if (src.isPointer)
          branchCond = branchCond &&
                       (rm->slotPtrExpr(exitMem, src.slotId) ==
                        rm->slotPtrExpr(callerMem, dst->slotId));
        else
          branchCond = branchCond &&
                       (rm->slotIntExpr(exitMem, src.slotId, src.intBits) ==
                        rm->slotIntExpr(callerMem, dst->slotId, dst->intBits));
      }
    }

    unsigned actualIdx = 0;
    for (const llvm::Argument &formal : callee->args()) {
      while (actualIdx < call.arg_size() &&
             call.getArgOperand(actualIdx)->getType()->isMetadataTy()) {
        ++actualIdx;
      }
      if (actualIdx >= call.arg_size())
        break;
      llvm::Value *actual = call.getArgOperand(actualIdx);
      ++actualIdx;
      if (!calleeFctx.isRepresentedValue(
              const_cast<llvm::Argument *>(&formal))) {
        continue;
      }
      if (!isRepresentableIntOrPtrType(formal.getType()) ||
          !isRepresentableIntOrPtrType(actual->getType())) {
        continue;
      }
      z3::expr formalRenamed = renameAllConstants(
          vmRet.getFullRepresentation(const_cast<llvm::Argument *>(&formal)),
          branchPrefix);
      if (auto actualExpr = callerValueExpr(callerFctx, vmCallAfter, actual)) {
        if (z3::eq(formalRenamed.get_sort(), actualExpr->get_sort())) {
          branchCond = branchCond && (formalRenamed == *actualExpr);
        }
      }
    }

    if (callerResultExpr && br.retInst->getNumOperands() > 0) {
      llvm::Value *retVal = br.retInst->getReturnValue();
      std::optional<z3::expr> retRenamed;
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(retVal)) {
        if (CI->getBitWidth() >= 1 && CI->getBitWidth() <= 64) {
          retRenamed = z3::expr(symabs_ai::ConcreteState::Value(
              &z3, CI->getZExtValue(), static_cast<int>(CI->getBitWidth())));
        }
      } else if (llvm::isa<llvm::ConstantPointerNull>(retVal)) {
        retRenamed = calleeFctx.getMemoryModel().make_nullptr();
      } else if (calleeFctx.isRepresentedValue(retVal) &&
                 isRepresentableIntOrPtrType(retVal->getType())) {
        retRenamed = renameAllConstants(vmRet.getFullRepresentation(retVal),
                                        branchPrefix);
      }
      if (retRenamed &&
          z3::eq(retRenamed->get_sort(), callerResultExpr->get_sort())) {
        branchCond = branchCond && (*callerResultExpr == *retRenamed);
      }
    }

    disj = disj || branchCond;
  }

  if (!addedBranch)
    return std::nullopt;
  return disj;
}

const SymAbsContextCallSummarizer::CalleeResources &
SymAbsContextCallSummarizer::getOrCreateResources(const llvm::Function &callee) {
  auto it = procResMap_.find(&callee);
  if (it != procResMap_.end())
    return *it->second;
  auto entry = std::make_unique<CalleeResources>();
  auto *mutCallee = const_cast<llvm::Function *>(&callee);
  for (llvm::BasicBlock &BB : *mutCallee) {
    if (llvm::isa<llvm::ReturnInst>(BB.getTerminator()))
      entry->retBlocks.push_back(&BB);
  }
  if (!entry->retBlocks.empty()) {
    entry->procRes = std::make_unique<ProcedureResources>(
        localStats_, callee, entry->retBlocks,
        std::vector<const llvm::Function *>{});
  }
  auto inserted = procResMap_.emplace(&callee, std::move(entry));
  return *inserted.first->second;
}

std::shared_ptr<const SymAbsContextCallSummarizer::CalleeExitSummary>
SymAbsContextCallSummarizer::computeCalleeExitSummary(
    const llvm::Function &callee, const SymAbsState &entryState) {
  auto summary = std::make_shared<CalleeExitSummary>();
  summary->callee = &callee;
  const CalleeResources &cRes = getOrCreateResources(callee);
  if (cRes.retBlocks.empty() || !cRes.procRes)
    return summary;

  MapBasedStorage<const llvm::BasicBlock *, SymAbsState> retStorage;
  NoOpEnterCallRegistrar<SymAbsState> noop;
  if (engine_ == PlasmaEngineKind::Wto) {
    WtoInterpreter<SymAbsState> wtoIpr(localStats_, symDom_, fluid_,
                                        loopOptions_);
    std::unordered_set<const llvm::BasicBlock *> loiSet(
        cRes.retBlocks.begin(), cRes.retBlocks.end());
    std::unordered_set<const llvm::Function *> emptyEnters;
    wtoIpr.interpretProcedure(callee, entryState, loiSet, emptyEnters,
                              retStorage, noop, this);
  } else {
    DagInterpreter<Transition, SymAbsState> localDag(localStats_, symDom_,
                                                     fluid_);
    FixpointLoopSummarizer<Transition, SymAbsState> localLoopSum(
        localStats_, symDom_, fluid_, localDag, nullptr, loopOptions_);
    localDag.setLoopSummarizer(localLoopSum);
    localDag.setCallSummarizer(this);
    localDag.interpretWithCalls(cRes.procRes->getRegexDag(),
                                cRes.procRes->getDagOverlayPathToLois(),
                                entryState, retStorage, noop);
  }

  auto firstNonPhiInBlock = [](llvm::BasicBlock *bb) -> const llvm::Instruction * {
    for (const llvm::Instruction &I : *bb) {
      if (!llvm::isa<llvm::PHINode>(&I))
        return &I;
    }
    return nullptr;
  };

  for (llvm::BasicBlock *retBB : cRes.retBlocks) {
    auto rIt = retStorage.getMap().find(retBB);
    if (rIt == retStorage.getMap().end() || symDom_.isBottom(rIt->second))
      continue;
    const auto *retInst =
        llvm::dyn_cast<llvm::ReturnInst>(retBB->getTerminator());
    if (!retInst)
      continue;

    SymAbsState cur = rIt->second;
    const llvm::Instruction *segStart = firstNonPhiInBlock(retBB);
    if (segStart && segStart != retInst && !symDom_.isBottom(cur)) {
      for (llvm::BasicBlock::const_iterator bIt = segStart->getIterator(),
                                            bEnd = retBB->end();
           bIt != bEnd && &*bIt != retInst && !symDom_.isBottom(cur); ++bIt) {
        const llvm::Instruction &I = *bIt;
        const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!CB)
          continue;
        const llvm::Function *nestedCallee = CB->getCalledFunction();
        if (!nestedCallee || nestedCallee->isDeclaration() ||
            nestedCallee->empty() || llvm::isa<llvm::InvokeInst>(CB)) {
          continue;
        }
        if (segStart != &I) {
          cur = symDom_.post(
              Transition::makeEdge(0, retBB, retBB, 0, 1, segStart, &I), cur);
          if (symDom_.isBottom(cur))
            break;
        }
        const Transition callT = Transition::makeReturnSummary(
            0, retBB, retBB, 0, 1, nestedCallee, CB);
        const SymAbsState afterNestedCall = symDom_.postCall(callT, cur);
        const SymAbsState nestedSum = summarizeCall(
            callT, nestedCallee->getName().str(), afterNestedCall);
        cur = symDom_.postReturn(callT, cur, nestedSum);
        auto nextIt = std::next(bIt);
        segStart = (nextIt != bEnd) ? &*nextIt : retInst;
      }
      if (!symDom_.isBottom(cur) && segStart && segStart != retInst) {
        cur = symDom_.post(
            Transition::makeEdge(0, retBB, retBB, 0, 1, segStart, retInst), cur);
      }
    }

    if (!symDom_.isBottom(cur)) {
      summary->branches.push_back(
          CalleeReturnBranch{retBB, retInst, std::move(cur)});
    }
  }
  return summary;
}

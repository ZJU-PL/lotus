/**
 * @file InterproceduralAnalyzer.cpp
 * @brief Top-down, CLAM-aligned context-sensitive interprocedural analyzer
 *        for SymAbsAI.
 */
#include "Verification/SymAbsAI/Core/Engine/InterproceduralAnalyzer.h"

#include "Verification/SymAbsAI/Core/Foundation/ConcreteState.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>

#include <algorithm>
#include <deque>
#include <string>

namespace symabs_ai {

namespace {

bool isRepresentableIntOrPtrOrFp(const FunctionContext &fctx, llvm::Type *ty) {
  if (!ty)
    return false;
  return ty->isPointerTy() ||
         (ty->isIntegerTy() && ty->getIntegerBitWidth() >= 1 &&
          ty->getIntegerBitWidth() <= 64);
}

std::optional<z3::expr> callerValueExpr(const FunctionContext &callerFctx,
                                        const ValueMapping &vmCaller,
                                        llvm::Value *val) {
  if (!val)
    return std::nullopt;
  z3::context &z3 = callerFctx.getZ3();
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(val)) {
    if (CI->getBitWidth() >= 1 && CI->getBitWidth() <= 64) {
      return z3::expr(ConcreteState::Value(&z3, CI->getZExtValue(),
                                           static_cast<int>(CI->getBitWidth())));
    }
    return std::nullopt;
  }
  if (llvm::isa<llvm::ConstantPointerNull>(val))
    return callerFctx.getMemoryModel().make_nullptr();
  if (callerFctx.isRepresentedValue(val) &&
      isRepresentableIntOrPtrOrFp(callerFctx, val->getType())) {
    return vmCaller.getFullRepresentation(val);
  }
  return std::nullopt;
}

} // namespace

struct InterproceduralAnalyzer::StackGuard {
  std::vector<ActiveFrame> &frames;
  std::vector<const llvm::CallBase *> &callStack;
  bool pushedCallSite;
  StackGuard(std::vector<ActiveFrame> &f,
             std::vector<const llvm::CallBase *> &cs, ActiveFrame frame,
             const llvm::CallBase *site)
      : frames(f), callStack(cs), pushedCallSite(site != nullptr) {
    frames.push_back(std::move(frame));
    if (pushedCallSite)
      callStack.push_back(site);
  }
  ~StackGuard() {
    if (pushedCallSite && !callStack.empty())
      callStack.pop_back();
    if (!frames.empty())
      frames.pop_back();
  }
};

std::size_t InterproceduralAnalyzer::CallStringKeyHash::operator()(
    const CallStringKey &cs) const noexcept {
  std::size_t h = 0x9e3779b97f4a7c15ULL;
  for (const llvm::CallBase *cb : cs) {
    h ^= std::hash<const void *>{}(cb) + 0x9e3779b97f4a7c15ULL + (h << 6) +
         (h >> 2);
  }
  return h;
}

InterproceduralAnalyzer::InterproceduralAnalyzer(
    ModuleContext &mctx, llvm::ArrayRef<llvm::Function *> entries,
    const InterproceduralOptions &options)
    : mctx_(mctx), options_(options) {
  for (llvm::Function *fn : entries) {
    if (fn && !fn->isDeclaration() && !fn->empty())
      entries_.push_back(fn);
  }
}

InterproceduralAnalyzer::~InterproceduralAnalyzer() = default;

InterproceduralAnalyzer::FunctionBundle &
InterproceduralAnalyzer::getOrCreateBundle(const llvm::Function *fn) {
  auto it = bundles_.find(fn);
  if (it != bundles_.end())
    return *it->second;
  auto b = std::make_unique<FunctionBundle>();
  b->fctx = mctx_.createFunctionContext(const_cast<llvm::Function *>(fn));
  b->domainCtor = DomainConstructor(b->fctx->getConfig());
  b->fragDecomp = std::make_unique<FragmentDecomposition>(
      FragmentDecomposition::ForWithCallSplitting(*b->fctx));
  b->helperAnalyzer =
      Analyzer::New(*b->fctx, *b->fragDecomp, b->domainCtor);
  auto inserted = bundles_.emplace(fn, std::move(b));
  return *inserted.first->second;
}

const FunctionContext *
InterproceduralAnalyzer::functionContextFor(const llvm::Function *fn) const {
  auto it = bundles_.find(fn);
  return (it != bundles_.end() && it->second) ? it->second->fctx.get()
                                              : nullptr;
}

const Analyzer *
InterproceduralAnalyzer::baseAnalyzerFor(const llvm::Function *fn) const {
  auto it = bundles_.find(fn);
  return (it != bundles_.end() && it->second) ? it->second->helperAnalyzer.get()
                                              : nullptr;
}

const AbstractValue *InterproceduralAnalyzer::at(const llvm::Function *fn,
                                                 llvm::BasicBlock *bb) const {
  auto fnIt = mergedAt_.find(fn);
  if (fnIt == mergedAt_.end())
    return nullptr;
  auto bbIt = fnIt->second.find(bb);
  return bbIt != fnIt->second.end() ? bbIt->second.get() : nullptr;
}

const AbstractValue *
InterproceduralAnalyzer::after(const llvm::Function *fn,
                               llvm::BasicBlock *bb) const {
  auto fnIt = mergedAfter_.find(fn);
  if (fnIt == mergedAfter_.end())
    return nullptr;
  auto bbIt = fnIt->second.find(bb);
  return bbIt != fnIt->second.end() ? bbIt->second.get() : nullptr;
}

void InterproceduralAnalyzer::recordFunctionReachable(llvm::Function *fn) {
  if (!fn || fn->isDeclaration() || fn->empty())
    return;
  if (reachableSet_.insert(fn).second)
    reachableOrder_.push_back(fn);
}

void InterproceduralAnalyzer::computeRecursiveSccFunctions() {
  recursiveFns_.clear();
  const HeapRegionOracle *oracle = mctx_.getHeapRegionOracle();

  if (entries_.empty() || !entries_.front() || !entries_.front()->getParent())
    return;
  std::vector<const llvm::Function *> nodes;
  std::unordered_map<const llvm::Function *, std::size_t> idxMap;
  llvm::Module *M = entries_.front()->getParent();
  for (llvm::Function &F : *M) {
    if (F.isDeclaration() || F.empty())
      continue;
    idxMap[&F] = nodes.size();
    nodes.push_back(&F);
  }
  const std::size_t N = nodes.size();
  if (N == 0)
    return;

  std::vector<std::vector<std::size_t>> adj(N);
  std::vector<bool> selfLoop(N, false);
  for (std::size_t u = 0; u < N; ++u) {
    const llvm::Function *F = nodes[u];
    for (const llvm::BasicBlock &BB : *F) {
      for (const llvm::Instruction &I : BB) {
        const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!CB || CB->isInlineAsm())
          continue;
        auto addTarget = [&](const llvm::Function *tgt) {
          if (!tgt)
            return;
          auto it = idxMap.find(tgt);
          if (it == idxMap.end())
            return;
          if (it->second == u)
            selfLoop[u] = true;
          adj[u].push_back(it->second);
        };
        if (const llvm::Function *direct = getDirectCalledFunction(*CB)) {
          addTarget(direct);
        } else if (oracle) {
          const ResolvedCallTargets rct = oracle->resolveCallTargets(*CB);
          if (rct.isClosed) {
            for (const llvm::Function *tgt : rct.targets)
              addTarget(tgt);
          }
        }
      }
    }
  }

  std::vector<int> dfn(N, -1);
  std::vector<int> low(N, 0);
  std::vector<uint8_t> onStack(N, 0);
  std::vector<std::size_t> tarjanStack;
  int nextDfn = 0;

  struct Frame {
    std::size_t u;
    std::size_t e;
  };
  std::vector<Frame> stack;
  for (std::size_t s = 0; s < N; ++s) {
    if (dfn[s] != -1)
      continue;
    dfn[s] = low[s] = nextDfn++;
    tarjanStack.push_back(s);
    onStack[s] = 1;
    stack.push_back({s, 0});
    while (!stack.empty()) {
      Frame &top = stack.back();
      std::size_t u = top.u;
      if (top.e < adj[u].size()) {
        std::size_t v = adj[u][top.e++];
        if (dfn[v] == -1) {
          dfn[v] = low[v] = nextDfn++;
          tarjanStack.push_back(v);
          onStack[v] = 1;
          stack.push_back({v, 0});
        } else if (onStack[v]) {
          low[u] = std::min(low[u], dfn[v]);
        }
      } else {
        stack.pop_back();
        if (!stack.empty()) {
          std::size_t p = stack.back().u;
          low[p] = std::min(low[p], low[u]);
        }
        if (low[u] == dfn[u]) {
          std::vector<std::size_t> scc;
          while (true) {
            std::size_t w = tarjanStack.back();
            tarjanStack.pop_back();
            onStack[w] = 0;
            scc.push_back(w);
            if (w == u)
              break;
          }
          if (scc.size() > 1 || selfLoop[scc.front()]) {
            for (std::size_t w : scc)
              recursiveFns_.insert(nodes[w]);
          }
        }
      }
    }
  }
}

InterproceduralAnalyzer::CallStringKey
InterproceduralAnalyzer::buildCallStringKey(
    const llvm::CallBase *callSite) const {
  CallStringKey key;
  if (options_.callStringDepth == 0)
    return key;
  const unsigned keepPrev = callSite ? (options_.callStringDepth - 1)
                                     : options_.callStringDepth;
  const std::size_t avail = callStack_.size();
  const std::size_t start =
      (avail > keepPrev) ? (avail - keepPrev) : std::size_t{0};
  for (std::size_t i = start; i < avail; ++i)
    key.push_back(callStack_[i]);
  if (callSite)
    key.push_back(callSite);
  return key;
}

std::shared_ptr<AbstractValue>
InterproceduralAnalyzer::makeBottomAt(const llvm::Function *fn,
                                      llvm::BasicBlock *bb, bool after) {
  FunctionBundle &b = getOrCreateBundle(fn);
  return std::shared_ptr<AbstractValue>(
      b.domainCtor.makeBottom(*b.fctx, bb, after).release());
}

std::shared_ptr<AbstractValue>
InterproceduralAnalyzer::makeTopAt(const llvm::Function *fn,
                                   llvm::BasicBlock *bb, bool after) {
  auto v = makeBottomAt(fn, bb, after);
  if (v)
    v->havoc();
  return v;
}

bool InterproceduralAnalyzer::absLeq(
    const std::shared_ptr<AbstractValue> &a,
    const std::shared_ptr<AbstractValue> &b) const {
  if (!a || a->isBottom())
    return true;
  if (!b || b->isBottom())
    return false;
  return (*a) <= (*b);
}

bool InterproceduralAnalyzer::absEqual(
    const std::shared_ptr<AbstractValue> &a,
    const std::shared_ptr<AbstractValue> &b) const {
  return absLeq(a, b) && absLeq(b, a);
}

std::shared_ptr<AbstractValue>
InterproceduralAnalyzer::absJoin(const std::shared_ptr<AbstractValue> &a,
                                 const std::shared_ptr<AbstractValue> &b) const {
  if (!a || a->isBottom())
    return b;
  if (!b || b->isBottom())
    return a;
  std::shared_ptr<AbstractValue> out(a->clone());
  out->joinWith(*b);
  return out;
}

std::shared_ptr<AbstractValue>
InterproceduralAnalyzer::absWiden(const std::shared_ptr<AbstractValue> &prev,
                                  const std::shared_ptr<AbstractValue> &next) const {
  if (!prev || prev->isBottom())
    return next;
  if (!next || next->isBottom())
    return prev;
  std::shared_ptr<AbstractValue> out(prev->clone());
  out->joinWith(*next);
  out->widen();
  return out;
}

std::shared_ptr<AbstractValue>
InterproceduralAnalyzer::projectEnterCallState(const llvm::CallBase &call,
                                               const FunctionContext &callerFctx,
                                               const AbstractValue &callerState,
                                               const ValueMapping &vmBefore,
                                               const llvm::Function &callee) {
  llvm::BasicBlock *calleeEntry =
      &const_cast<llvm::Function &>(callee).getEntryBlock();
  if (callerState.isBottom())
    return makeBottomAt(&callee, calleeEntry, /*after=*/false);

  FunctionBundle &calleeBundle = getOrCreateBundle(&callee);
  const FunctionContext &calleeFctx = *calleeBundle.fctx;
  auto calleeEntryFrag =
      FragmentDecomposition::FragmentForBody(calleeFctx, calleeEntry);
  auto calleeVm = ValueMapping::atBeginning(calleeFctx, calleeEntryFrag);

  z3::context &z3 = callerFctx.getZ3();
  z3::expr phi = callerState.toFormula(vmBefore, z3);
  phi = phi && (vmBefore.memory() == calleeVm.memory());

  unsigned actualIdx = 0;
  for (const llvm::Argument &formal : callee.args()) {
    while (actualIdx < call.arg_size() &&
           call.getArgOperand(actualIdx)->getType()->isMetadataTy()) {
      ++actualIdx;
    }
    if (actualIdx >= call.arg_size())
      break;
    llvm::Value *actual = call.getArgOperand(actualIdx);
    ++actualIdx;
    if (!calleeFctx.isRepresentedValue(const_cast<llvm::Argument *>(&formal)))
      continue;
    if (isRepresentableIntOrPtrOrFp(calleeFctx, formal.getType()) &&
        isRepresentableIntOrPtrOrFp(callerFctx, actual->getType())) {
      z3::expr formalExpr =
          calleeVm.getFullRepresentation(const_cast<llvm::Argument *>(&formal));
      if (auto actualExpr = callerValueExpr(callerFctx, vmBefore, actual)) {
        if (z3::eq(formalExpr.get_sort(), actualExpr->get_sort()))
          phi = phi && (formalExpr == *actualExpr);
      }
    }
  }

  for (const auto &represented : calleeFctx.representedValues()) {
    llvm::Value *value = represented;
    if (llvm::isa<llvm::Argument>(value))
      continue;
    if (callerFctx.isRepresentedValue(value)) {
      z3::expr calleeExpr = calleeVm.getFullRepresentation(value);
      z3::expr callerExpr = vmBefore.getFullRepresentation(value);
      if (z3::eq(calleeExpr.get_sort(), callerExpr.get_sort()))
        phi = phi && (calleeExpr == callerExpr);
    }
  }

  auto out = makeBottomAt(&callee, calleeEntry, /*after=*/false);
  calleeBundle.helperAnalyzer->strongestConsequence(out.get(), phi, calleeVm);
  return out;
}

std::optional<z3::expr>
InterproceduralAnalyzer::resolveReturnConstraint(
    const llvm::CallBase &call, const FunctionContext &callerFctx,
    const ValueMapping &vmAfter, const llvm::Function *callee,
    const CalleeExitSummary *summaryOrNull) {
  if (!callee || !summaryOrNull)
    return std::nullopt;
  z3::context &z3 = callerFctx.getZ3();
  if (summaryOrNull->branches.empty())
    return z3.bool_val(false);

  const FunctionBundle &calleeBundle = getOrCreateBundle(callee);
  const FunctionContext &calleeFctx = *calleeBundle.fctx;
  const std::string callTag =
      std::to_string(reinterpret_cast<std::uintptr_t>(&call));

  std::optional<z3::expr> callerResultExpr;
  if (!call.getType()->isVoidTy() &&
      isRepresentableIntOrPtrOrFp(callerFctx, call.getType())) {
    auto *mutCall = const_cast<llvm::CallBase *>(&call);
    if (callerFctx.isRepresentedValue(mutCall))
      callerResultExpr = vmAfter.getFullRepresentation(mutCall);
  }

  auto renameAllConstants = [&](const z3::expr &e,
                                const std::string &prefix) -> z3::expr {
    const std::vector<z3::expr> consts = expr_constants(e);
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
  bool addedBranch = false;
  for (std::size_t bIdx = 0; bIdx < summaryOrNull->branches.size(); ++bIdx) {
    const CalleeReturnBranch &br = summaryOrNull->branches[bIdx];
    if (!br.retBB || !br.retInst || !br.stateBeforeRet ||
        br.stateBeforeRet->isBottom()) {
      continue;
    }
    addedBranch = true;
    auto calleeFrag =
        FragmentDecomposition::FragmentForBody(calleeFctx, br.retBB);
    auto vmRet = ValueMapping::before(
        calleeFctx, calleeFrag, const_cast<llvm::ReturnInst *>(br.retInst));
    const std::string branchPrefix =
        "__SYMABS_RET_" + callTag + "_" + std::to_string(bIdx) + "_";

    z3::expr branchCond =
        renameAllConstants(br.stateBeforeRet->toFormula(vmRet, z3), branchPrefix);

    std::vector<const AbstractValue *> retComps;
    br.stateBeforeRet->gatherFlattenedSubcomponents(&retComps);
    const HeapRegionOracle *oracle = mctx_.getHeapRegionOracle();
    for (const AbstractValue *comp : retComps) {
      if (!comp || comp->isTop() || comp->isBottom())
        continue;
      if (const auto *rsi =
              dynamic_cast<const domains::RegionSlotInterval *>(comp)) {
        if (oracle &&
            oracle->isLocalAllocaOf(rsi->slotInfo().key.regionId, *callee))
          continue;
        if (callerFctx.findRegionSlot(rsi->slotInfo().key))
          branchCond = branchCond && rsi->toFormula(vmAfter, z3);
      } else if (const auto *rsn =
                     dynamic_cast<const domains::RegionSlotNonNull *>(comp)) {
        if (oracle &&
            oracle->isLocalAllocaOf(rsn->slotInfo().key.regionId, *callee))
          continue;
        if (callerFctx.findRegionSlot(rsn->slotInfo().key))
          branchCond = branchCond && rsn->toFormula(vmAfter, z3);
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
      if (!isRepresentableIntOrPtrOrFp(calleeFctx, formal.getType()) ||
          !isRepresentableIntOrPtrOrFp(callerFctx, actual->getType())) {
        continue;
      }
      z3::expr formalRenamed = renameAllConstants(
          vmRet.getFullRepresentation(const_cast<llvm::Argument *>(&formal)),
          branchPrefix);
      if (auto actualExpr = callerValueExpr(callerFctx, vmAfter, actual)) {
        if (z3::eq(formalRenamed.get_sort(), actualExpr->get_sort()))
          branchCond = branchCond && (formalRenamed == *actualExpr);
      }
    }

    if (callerResultExpr && br.retInst->getNumOperands() > 0) {
      llvm::Value *retVal = br.retInst->getReturnValue();
      std::optional<z3::expr> retRenamed;
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(retVal)) {
        if (CI->getBitWidth() >= 1 && CI->getBitWidth() <= 64) {
          retRenamed = z3::expr(ConcreteState::Value(
              &z3, CI->getZExtValue(), static_cast<int>(CI->getBitWidth())));
        }
      } else if (llvm::isa<llvm::ConstantPointerNull>(retVal)) {
        retRenamed = calleeFctx.getMemoryModel().make_nullptr();
      } else if (calleeFctx.isRepresentedValue(retVal) &&
                 isRepresentableIntOrPtrOrFp(calleeFctx, retVal->getType())) {
        retRenamed =
            renameAllConstants(vmRet.getFullRepresentation(retVal), branchPrefix);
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

bool InterproceduralAnalyzer::exitSummaryLeq(
    const CalleeExitSummary &lhs, const CalleeExitSummary &rhs) const {
  for (const CalleeReturnBranch &lb : lhs.branches) {
    if (!lb.stateBeforeRet || lb.stateBeforeRet->isBottom())
      continue;
    const CalleeReturnBranch *match = nullptr;
    for (const CalleeReturnBranch &rb : rhs.branches) {
      if (rb.retBB == lb.retBB && rb.retInst == lb.retInst) {
        match = &rb;
        break;
      }
    }
    if (!match || !absLeq(lb.stateBeforeRet, match->stateBeforeRet))
      return false;
  }
  return true;
}

std::shared_ptr<const InterproceduralAnalyzer::CalleeExitSummary>
InterproceduralAnalyzer::joinExitSummaries(const llvm::Function &callee,
                                           const CalleeExitSummary &lhs,
                                           const CalleeExitSummary &rhs,
                                           bool widen) const {
  auto out = std::make_shared<CalleeExitSummary>();
  out->callee = &callee;
  for (const CalleeReturnBranch &lb : lhs.branches) {
    if (lb.stateBeforeRet && !lb.stateBeforeRet->isBottom())
      out->branches.push_back(lb);
  }
  for (const CalleeReturnBranch &rb : rhs.branches) {
    if (!rb.stateBeforeRet || rb.stateBeforeRet->isBottom())
      continue;
    bool merged = false;
    for (CalleeReturnBranch &ob : out->branches) {
      if (ob.retBB == rb.retBB && ob.retInst == rb.retInst) {
        auto joined = absJoin(ob.stateBeforeRet, rb.stateBeforeRet);
        ob.stateBeforeRet =
            widen ? absWiden(ob.stateBeforeRet, joined) : std::move(joined);
        merged = true;
        break;
      }
    }
    if (!merged)
      out->branches.push_back(rb);
  }
  return out;
}

void InterproceduralAnalyzer::mergeAnalyzerBlockStates(llvm::Function &fn,
                                                       Analyzer &analyzer) {
  auto &atMap = mergedAt_[&fn];
  auto &afterMap = mergedAfter_[&fn];
  for (llvm::BasicBlock &bb : fn) {
    if (const AbstractValue *atVal = analyzer.at(&bb)) {
      std::shared_ptr<AbstractValue> copy(atVal->clone());
      auto it = atMap.find(&bb);
      if (it == atMap.end())
        atMap.emplace(&bb, std::move(copy));
      else
        it->second = absJoin(it->second, copy);
    }
    if (const AbstractValue *afterVal = analyzer.after(&bb)) {
      std::shared_ptr<AbstractValue> copy(afterVal->clone());
      auto it = afterMap.find(&bb);
      if (it == afterMap.end())
        afterMap.emplace(&bb, std::move(copy));
      else
        it->second = absJoin(it->second, copy);
    }
  }

  const HeapRegionOracle *oracle = mctx_.getHeapRegionOracle();
  for (llvm::BasicBlock &bb : fn) {
    for (llvm::Instruction &I : bb) {
      const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (!CB || CB->isInlineAsm())
        continue;
      if (getDirectCalledFunction(*CB))
        continue;
      if (oracle) {
        const ResolvedCallTargets rct = oracle->resolveCallTargets(*CB);
        if (rct.isClosed) {
          for (const llvm::Function *tgt : rct.targets) {
            if (tgt && !tgt->isDeclaration() && !tgt->empty() &&
                reachableSet_.count(const_cast<llvm::Function *>(tgt)) == 0) {
              pendingIndirectTargets_.push_back(
                  const_cast<llvm::Function *>(tgt));
            }
          }
          continue;
        }
      }
      sawOpenIndirect_ = true;
    }
  }
}

InterproceduralAnalyzer::EvalOutcome
InterproceduralAnalyzer::analyzeCalleeOnce(llvm::Function &callee,
                                           const AbstractValue &entryState,
                                           bool mergeBlockStates) {
  recordFunctionReachable(&callee);
  FunctionBundle &b = getOrCreateBundle(&callee);
  auto localAnalyzer = Analyzer::New(*b.fctx, *b.fragDecomp, b.domainCtor);
  localAnalyzer->setEntryState(entryState);
  localAnalyzer->setDirectCallConstraintHook(
      [this](const llvm::CallBase &call, const FunctionContext &callerFctx,
             const AbstractValue &stateBeforeCall, const ValueMapping &vmBefore,
             const ValueMapping &vmAfter) {
        return handleDirectCall(call, callerFctx, stateBeforeCall, vmBefore,
                                vmAfter);
      });

  auto sum = std::make_shared<CalleeExitSummary>();
  sum->callee = &callee;
  for (llvm::BasicBlock &bb : callee) {
    const auto *retInst = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!retInst)
      continue;
    const AbstractValue *afterVal = localAnalyzer->after(&bb);
    if (!afterVal || afterVal->isBottom())
      continue;
    std::shared_ptr<AbstractValue> copy(afterVal->clone());
    sum->branches.push_back(CalleeReturnBranch{&bb, retInst, std::move(copy)});
  }

  if (mergeBlockStates)
    mergeAnalyzerBlockStates(callee, *localAnalyzer);
  else {
    // Ensure exit blocks also record reachability and indirect calls.
    for (llvm::BasicBlock &bb : callee)
      (void)localAnalyzer->at(&bb);
  }

  return EvalOutcome{std::move(sum), /*topFallback=*/false};
}

InterproceduralAnalyzer::EvalOutcome
InterproceduralAnalyzer::evaluateWithRecursionFixpoint(
    llvm::Function &callee, const llvm::CallBase *callSite,
    std::shared_ptr<AbstractValue> entryIn, bool mergeBlockStates) {
  llvm::BasicBlock *entryBB = &callee.getEntryBlock();
  auto emptySum = std::make_shared<CalleeExitSummary>();
  emptySum->callee = &callee;

  ActiveFrame frame;
  frame.fn = &callee;
  frame.entryInput = entryIn;
  frame.backInput = makeBottomAt(&callee, entryBB, /*after=*/false);
  frame.summaryGuess = emptySum;
  frame.guessTopFallback = false;

  const std::size_t frameIdx = activeFrames_.size();
  StackGuard guard(activeFrames_, callStack_, std::move(frame), callSite);

  if (!options_.analyzeRecursiveFunctions && recursiveFns_.count(&callee) > 0) {
    // CLAM default: when not solving recursive summaries precisely, analyze
    // recursive SCC entry from TOP so callees remain sound over all paths.
    activeFrames_[frameIdx].entryInput =
        makeTopAt(&callee, entryBB, /*after=*/false);
    EvalOutcome out = analyzeCalleeOnce(
        callee, *activeFrames_[frameIdx].entryInput, mergeBlockStates);
    lastFrameWasDirty_ = activeFrames_[frameIdx].dirty;
    return out;
  }

  std::shared_ptr<const CalleeExitSummary> finalSum;
  bool converged = false;
  bool wasDirty = false;
  const unsigned maxIters = std::max(1u, options_.maxRecursionIterations);
  for (unsigned iter = 0; iter < maxIters; ++iter) {
    ActiveFrame &curFrame = activeFrames_[frameIdx];
    curFrame.sawRecursiveCall = false;
    curFrame.backInput = makeBottomAt(&callee, entryBB, /*after=*/false);
    curFrame.dirty = false;

    const auto curIn = curFrame.entryInput;
    EvalOutcome cand = analyzeCalleeOnce(
        callee, *curIn, /*mergeBlockStates=*/mergeBlockStates &&
                            !recursiveFns_.count(&callee));

    ActiveFrame &afterFrame = activeFrames_[frameIdx];
    wasDirty = afterFrame.dirty;
    if (!afterFrame.sawRecursiveCall) {
      if (mergeBlockStates && (recursiveFns_.count(&callee) || iter > 0)) {
        // Converged on non-recursive path; record states from curIn.
        (void)analyzeCalleeOnce(callee, *curIn, /*mergeBlockStates=*/true);
      }
      finalSum = std::move(cand.summary);
      converged = true;
      break;
    }

    if (!options_.analyzeRecursiveFunctions) {
      finalSum = std::move(cand.summary);
      converged = true;
      break;
    }

    const auto oldIn = afterFrame.entryInput;
    const auto oldSum = afterFrame.summaryGuess;
    const auto mergedIn = absJoin(oldIn, afterFrame.backInput);
    if (!afterFrame.guessTopFallback && absLeq(mergedIn, oldIn) &&
        cand.summary && exitSummaryLeq(*cand.summary, *oldSum)) {
      auto bestIn = mergedIn;
      std::shared_ptr<const CalleeExitSummary> bestSum = cand.summary;
      constexpr unsigned kMaxNarrowingIters = 2;
      for (unsigned nIter = 0; nIter < kMaxNarrowingIters; ++nIter) {
        if (nIter == 0 && absEqual(bestIn, oldIn) &&
            exitSummaryLeq(*oldSum, *bestSum)) {
          break;
        }
        ActiveFrame &nf = activeFrames_[frameIdx];
        nf.sawRecursiveCall = false;
        nf.backInput = makeBottomAt(&callee, entryBB, /*after=*/false);
        nf.entryInput = bestIn;
        nf.summaryGuess = bestSum;
        nf.guessTopFallback = false;
        nf.dirty = false;

        EvalOutcome narrowed =
            analyzeCalleeOnce(callee, *bestIn, /*mergeBlockStates=*/false);
        ActiveFrame &afterNf = activeFrames_[frameIdx];
        wasDirty = wasDirty || afterNf.dirty;
        if (!afterNf.sawRecursiveCall) {
          if (narrowed.summary) {
            bestSum = std::move(narrowed.summary);
            bestIn = afterNf.entryInput;
          }
          break;
        }
        const auto nextIn = absJoin(bestIn, afterNf.backInput);
        if (!narrowed.summary || !absLeq(nextIn, bestIn) ||
            !exitSummaryLeq(*narrowed.summary, *bestSum)) {
          break;
        }
        const bool same =
            absEqual(nextIn, bestIn) &&
            exitSummaryLeq(*bestSum, *narrowed.summary);
        bestIn = nextIn;
        bestSum = std::move(narrowed.summary);
        if (same)
          break;
      }
      activeFrames_[frameIdx].entryInput = bestIn;
      activeFrames_[frameIdx].summaryGuess = bestSum;
      activeFrames_[frameIdx].guessTopFallback = false;
      if (mergeBlockStates)
        (void)analyzeCalleeOnce(callee, *bestIn, /*mergeBlockStates=*/true);
      finalSum = std::move(bestSum);
      converged = true;
      break;
    }

    const bool doWiden = (iter >= options_.widenDelay);
    auto nextSum =
        cand.summary ? joinExitSummaries(callee, *oldSum, *cand.summary, doWiden)
                     : oldSum;
    afterFrame.entryInput = doWiden ? absWiden(oldIn, mergedIn) : mergedIn;
    afterFrame.summaryGuess = std::move(nextSum);
    afterFrame.guessTopFallback = false;
  }

  lastFrameWasDirty_ = wasDirty;
  if (!converged) {
    if (mergeBlockStates) {
      auto topEntry = makeTopAt(&callee, entryBB, /*after=*/false);
      (void)analyzeCalleeOnce(callee, *topEntry, /*mergeBlockStates=*/true);
    }
    return EvalOutcome{nullptr, /*topFallback=*/true};
  }
  return EvalOutcome{std::move(finalSum), /*topFallback=*/false};
}

InterproceduralAnalyzer::EvalOutcome
InterproceduralAnalyzer::summarizeCall(llvm::Function &callee,
                                       const llvm::CallBase *callSite,
                                       std::shared_ptr<AbstractValue> calleeEntry,
                                       bool mergeBlockStates) {
  if (!calleeEntry || calleeEntry->isBottom()) {
    auto emptySum = std::make_shared<CalleeExitSummary>();
    emptySum->callee = &callee;
    return EvalOutcome{std::move(emptySum), /*topFallback=*/false};
  }
  if (callee.isDeclaration() || callee.empty())
    return EvalOutcome{nullptr, /*topFallback=*/true};

  // 1. Check active call stack for direct or mutual recursion cycles.
  for (std::size_t i = activeFrames_.size(); i > 0; --i) {
    const std::size_t idx = i - 1;
    if (activeFrames_[idx].fn == &callee) {
      if (!options_.analyzeRecursiveFunctions)
        return EvalOutcome{nullptr, /*topFallback=*/true};
      activeFrames_[idx].sawRecursiveCall = true;
      activeFrames_[idx].backInput =
          absJoin(activeFrames_[idx].backInput, calleeEntry);
      for (std::size_t k = idx + 1; k < activeFrames_.size(); ++k)
        activeFrames_[k].dirty = true;
      if (activeFrames_[idx].guessTopFallback)
        return EvalOutcome{nullptr, /*topFallback=*/true};
      return EvalOutcome{activeFrames_[idx].summaryGuess,
                         /*topFallback=*/false};
    }
  }

  const CallStringKey csKey = buildCallStringKey(callSite);

  // 2. Look up exact context-sensitive cache keyed by (callee, callString, entry).
  auto &calleeBuckets = resultCache_[&callee];
  auto &entries = calleeBuckets[csKey];
  for (const auto &e : entries) {
    if (absEqual(e.entryState, calleeEntry))
      return EvalOutcome{e.summary, e.topFallback};
  }

  // 3. Optional call depth cap (unbounded by default).
  if (activeFrames_.size() >= options_.maxCallDepth)
    return EvalOutcome{nullptr, /*topFallback=*/true};

  // 4. Optional summary cache cap per callee (unbounded by default).
  if (entries.size() >= options_.maxCacheEntriesPerCallee ||
      (entries.empty() &&
       calleeBuckets.size() >= options_.maxCacheEntriesPerCallee)) {
    auto topIt = topSummaryCache_.find(&callee);
    if (topIt != topSummaryCache_.end())
      return EvalOutcome{topIt->second.summary, topIt->second.topFallback};
    if (entries.empty())
      calleeBuckets.erase(csKey);
    auto topEntry = makeTopAt(&callee, &callee.getEntryBlock(), /*after=*/false);
    EvalOutcome out = evaluateWithRecursionFixpoint(
        callee, callSite, topEntry, mergeBlockStates);
    if (!lastFrameWasDirty_) {
      topSummaryCache_.emplace(
          &callee, CachedEntry{CallStringKey{}, topEntry, out.summary,
                               out.topFallback});
    }
    return out;
  }

  EvalOutcome out = evaluateWithRecursionFixpoint(
      callee, callSite, calleeEntry, mergeBlockStates);
  if (!lastFrameWasDirty_) {
    resultCache_[&callee][csKey].push_back(
        CachedEntry{csKey, std::move(calleeEntry), out.summary, out.topFallback});
  }
  return out;
}

std::optional<z3::expr> InterproceduralAnalyzer::handleDirectCall(
    const llvm::CallBase &call, const FunctionContext &callerFctx,
    const AbstractValue &stateBeforeCall, const ValueMapping &vmBefore,
    const ValueMapping &vmAfter) {
  const llvm::Function *callee = getDirectCalledFunction(call);
  if (!callee || callee->isDeclaration() || callee->empty())
    return std::nullopt;
  auto *mutCallee = const_cast<llvm::Function *>(callee);

  std::shared_ptr<AbstractValue> entryIn = projectEnterCallState(
      call, callerFctx, stateBeforeCall, vmBefore, *mutCallee);
  EvalOutcome outcome = summarizeCall(*mutCallee, &call, std::move(entryIn),
                                      /*mergeBlockStates=*/true);
  if (outcome.topFallback || !outcome.summary)
    return std::nullopt;
  return resolveReturnConstraint(call, callerFctx, vmAfter, callee,
                                 outcome.summary.get());
}

void InterproceduralAnalyzer::analyze() {
  if (analyzed_)
    return;
  analyzed_ = true;
  if (entries_.empty())
    return;

  computeRecursiveSccFunctions();

  for (llvm::Function *entry : entries_) {
    if (!entry || entry->isDeclaration() || entry->empty())
      continue;
    FunctionBundle &b = getOrCreateBundle(entry);
    auto initState = makeTopAt(entry, &entry->getEntryBlock(), /*after=*/false);
    if (options_.seedEntryGlobals && entries_.size() == 1 &&
        entry->getName() == "main") {
      domains::seedEntryGlobalsInAbstractState(initState.get(), *b.fctx);
    }
    (void)evaluateWithRecursionFixpoint(*entry, nullptr, std::move(initState),
                                        /*mergeBlockStates=*/true);
  }

  for (std::size_t i = 0; i < pendingIndirectTargets_.size(); ++i) {
    llvm::Function *fn = pendingIndirectTargets_[i];
    if (!fn || fn->isDeclaration() || fn->empty() || reachableSet_.count(fn) > 0)
      continue;
    auto initState = makeTopAt(fn, &fn->getEntryBlock(), /*after=*/false);
    (void)evaluateWithRecursionFixpoint(*fn, nullptr, std::move(initState),
                                        /*mergeBlockStates=*/true);
  }

  if (sawOpenIndirect_ && !entries_.empty() && entries_.front()->getParent()) {
    llvm::Module *M = entries_.front()->getParent();
    for (llvm::Function &F : *M) {
      if (F.isDeclaration() || F.empty())
        continue;
      if (!F.hasAddressTaken() || reachableSet_.count(&F) > 0)
        continue;
      auto initState = makeTopAt(&F, &F.getEntryBlock(), /*after=*/false);
      (void)evaluateWithRecursionFixpoint(F, nullptr, std::move(initState),
                                          /*mergeBlockStates=*/true);
    }
  }
}

namespace {
bool isSafeHookCallToStep(const llvm::CallBase &CB) {
  if (CB.isTerminator())
    return false;
  auto typeOk = [](llvm::Type *ty) -> bool {
    if (!ty || ty->isVoidTy())
      return true;
    if (ty->isLabelTy() || ty->isMetadataTy() || ty->isTokenTy())
      return true;
    return ty->isPointerTy() ||
           (ty->isIntegerTy() && ty->getIntegerBitWidth() >= 1 &&
            ty->getIntegerBitWidth() <= 64);
  };
  if (!typeOk(CB.getType()))
    return false;
  for (const auto &op : CB.operands()) {
    llvm::Value *v = op.get();
    if (!v || !typeOk(v->getType()))
      return false;
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      if (CI->getBitWidth() > 64)
        return false;
    }
  }
  return true;
}
} // namespace

SymAbsCallAssumptionHook InterproceduralAnalyzer::makeCheckCallHook() {
  return [this](const llvm::CallBase &CB, z3::solver &solver,
                InstructionSemantics &instSem, const Fragment &frag,
                const ValueMapping &vmBefore) {
    const llvm::Function *callee = getDirectCalledFunction(CB);
    if (!callee || callee->isDeclaration() || callee->empty() ||
        llvm::isa<llvm::InvokeInst>(&CB)) {
      if (isSafeHookCallToStep(CB)) {
        solver.add(instSem.visit(const_cast<llvm::CallBase &>(CB)));
      }
      return;
    }
    llvm::BasicBlock *cbBlock = const_cast<llvm::BasicBlock *>(CB.getParent());
    const llvm::Function *callerFn = cbBlock ? cbBlock->getParent() : nullptr;
    if (!callerFn)
      return;
    const FunctionBundle &callerBundle = getOrCreateBundle(callerFn);
    const FunctionContext &callerFctx = *callerBundle.fctx;
    z3::context &z3 = callerFctx.getZ3();
    const z3::expr_vector assertions = solver.assertions();
    z3::expr conj = z3.bool_val(true);
    for (unsigned ai = 0; ai < assertions.size(); ++ai)
      conj = conj && assertions[ai];

    auto beforeState = makeBottomAt(callerFn, cbBlock, /*after=*/true);
    callerBundle.helperAnalyzer->strongestConsequence(beforeState.get(), conj,
                                                      vmBefore);
    if (!beforeState || beforeState->isBottom()) {
      solver.add(z3.bool_val(false));
      return;
    }

    auto vmAfter = ValueMapping::after(callerFctx, frag,
                                       const_cast<llvm::CallBase *>(&CB));
    if (auto retC =
            handleDirectCall(CB, callerFctx, *beforeState, vmBefore, vmAfter)) {
      solver.add(*retC);
    }
    if (callee->onlyReadsMemory() || callee->doesNotAccessMemory() ||
        CB.getMetadata("symbolic_abstraction")) {
      solver.add(vmBefore.memory() == vmAfter.memory());
    } else {
      solver.add(callerFctx.getMemoryModel().callInst(vmBefore.memory(),
                                                      vmAfter.memory(), CB));
    }
  };
}

} // namespace symabs_ai

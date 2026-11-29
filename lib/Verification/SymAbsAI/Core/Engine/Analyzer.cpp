/**
 * @file Analyzer.cpp
 * @brief Base analyzer class for fixpoint computation in SymAbsAI.
 *
 * This file contains the base Analyzer class implementation, which provides
 * the core fixpoint iteration logic and factory methods. The concrete analyzer
 * variants are implemented in separate files:
 * - UnilateralAnalyzer.cpp
 * - BilateralAnalyzer.cpp

 * Author: rainoftime
 */
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"

#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/InstructionSemantics.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/Repr.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Utils.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <atomic>
#include <iterator>
#include <optional>
#include <queue>
#include <string>
#include <unordered_set>

#include <llvm/IR/CFG.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Timer.h>

namespace symabs_ai {

namespace {
std::atomic<std::uint64_t> g_bestTransformerCalls{0};
std::atomic<std::uint64_t> g_smtSolverCalls{0};
} // namespace

void Analyzer::resetBestTransformerCallCount() { g_bestTransformerCalls = 0; }
std::uint64_t Analyzer::getBestTransformerCallCount() {
  return g_bestTransformerCalls.load();
}
void Analyzer::countBestTransformerCall() { ++g_bestTransformerCalls; }

void Analyzer::resetSmtSolverCallCount() { g_smtSolverCalls = 0; }
std::uint64_t Analyzer::getSmtSolverCallCount() {
  return g_smtSolverCalls.load();
}
void Analyzer::countSmtSolverCall() { ++g_smtSolverCalls; }
Analyzer::Analyzer(const FunctionContext &fctx, const FragmentDecomposition &fd,
                   const DomainConstructor &dom, mode_t mode)
    : FunctionContext_(fctx), Fragments_(fd), Domain_(dom), Mode_(mode),
      CurrentFragment_(nullptr) {
  // initialize AbstractionPoints_ and FragMap_
  AbstractionPoints_.insert(Fragment::EXIT);
  for (auto &frag : Fragments_) {
    AbstractionPoints_.insert(frag.getStart());
    AbstractionPoints_.insert(frag.getEnd());

    for (auto *loc : frag.locations())
      FragMap_[loc].insert(&frag);
  }

  // initialize Results_ and Stable_
  auto *entry = &fctx.getFunction()->getEntryBlock();
  Stable_.insert(entry);
  Results_[entry] = createInitialValue(Domain_, entry, false);

  // abstract value associated with the entry node has to be top, except if
  // we only deliver dynamic results
  if (mode == FULL && Results_[entry]) {
    Results_[entry]->havoc();
    if (fctx.getConfig().get<bool>("RegionModel", "SeedEntryGlobals", false)) {
      domains::seedEntryGlobalsInAbstractState(Results_[entry].get(), fctx);
    }
  }

  // Emit a CSV header in verbose output. Must match rows printed in
  // checkWithStats(). First column always contains "STATS" to make it
  // easy to filter out statistics using grep.
  if (VerboseEnable)
    vout << "STATS,function,fragment,result,time,conflicts,added_eqs\n";
}

std::unique_ptr<Analyzer> Analyzer::New(const FunctionContext &fctx,
                                        const FragmentDecomposition &frag,
                                        const DomainConstructor &domain,
                                        mode_t mode) {
  std::string variant = fctx.getConfig().get<std::string>("Analyzer", "Variant",
                                                          "UnilateralAnalyzer");

  if (variant == "UnilateralAnalyzer") {
    return std::make_unique<UnilateralAnalyzer>(fctx, frag, domain, mode);
  } else if (variant == "BilateralAnalyzer") {
    return std::make_unique<BilateralAnalyzer>(fctx, frag, domain, mode);
  } else if (variant == "OMTAnalyzer") {
    return std::make_unique<OMTAnalyzer>(fctx, frag, domain, mode);
  } else {
    llvm_unreachable("unknown analyzer variant");
  }
}

std::unique_ptr<Analyzer> Analyzer::New(const FunctionContext &fctx,
                                        const FragmentDecomposition &frag,
                                        mode_t mode) {
  return Analyzer::New(fctx, frag, DomainConstructor(fctx.getConfig()), mode);
}

void Analyzer::setEntryState(const AbstractValue &entryState) {
  assert(!FixpointComputed_);
  auto *entry = &FunctionContext_.getFunction()->getEntryBlock();
  Stable_.insert(entry);
  Results_[entry] = unique_ptr<AbstractValue>(entryState.clone());
}

namespace {
llvm::Instruction *firstNonPhiInBlock(llvm::BasicBlock *bb) {
  if (!bb)
    return nullptr;
  for (llvm::Instruction &I : *bb) {
    if (!llvm::isa<llvm::PHINode>(&I))
      return &I;
  }
  return nullptr;
}

const llvm::Function *getDirectDefinedCallee(const llvm::CallBase &CB) {
  if (llvm::isa<llvm::InvokeInst>(&CB) || CB.isInlineAsm())
    return nullptr;
  const llvm::Value *op =
      CB.getCalledOperand() ? CB.getCalledOperand()->stripPointerCasts()
                             : nullptr;
  const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(op);
  if (!callee || callee->isDeclaration() || callee->empty())
    return nullptr;
  return callee;
}

z3::expr renameDefinedFrom(const FunctionContext &fctx, const Fragment &frag,
                           const ValueMapping &vm,
                           const llvm::BasicBlock *bb,
                           const llvm::Instruction *fromInst,
                           z3::expr formula, const std::string &prefix) {
  if (!bb || !fromInst)
    return formula;
  z3::context &z3 = fctx.getZ3();
  z3::expr_vector src(z3), dst(z3);
  for (auto it = fromInst->getIterator(), end = bb->end(); it != end; ++it) {
    auto *mutI = const_cast<llvm::Instruction *>(&*it);
    if (!mutI->getType()->isVoidTy() && fctx.isRepresentedValue(mutI) &&
        frag.defines(mutI)) {
      z3::expr cur = vm.getFullRepresentation(mutI);
      const std::string oldName =
          prefix + std::to_string(reinterpret_cast<std::uintptr_t>(mutI));
      src.push_back(cur);
      dst.push_back(z3.constant(oldName.c_str(), cur.get_sort()));
    }
  }
  if (!src.empty())
    formula = formula.substitute(src, dst);
  return formula;
}
} // namespace

bool Analyzer::fragmentHasInterceptedCall(const Fragment &fragment) const {
  if (!DirectCallHook_)
    return false;
  llvm::BasicBlock *bb = fragment.getStart();
  if (!bb || bb == Fragment::EXIT)
    return false;
  const bool singleBlockFrag =
      (fragment.edges().empty() && fragment.includesEndBody()) ||
      (fragment.edges().size() == 1 && !fragment.includesEndBody());
  if (!singleBlockFrag)
    return false;
  for (const llvm::Instruction &I : *bb) {
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (getDirectDefinedCallee(*CB))
        return true;
    }
  }
  return false;
}

bool Analyzer::executeSegmentedBestTransformer(const AbstractValue *input,
                                             const Fragment &fragment,
                                             AbstractValue *result) const {
  if (!input || input->isBottom() || !result)
    return false;
  llvm::BasicBlock *bb = fragment.getStart();
  llvm::BasicBlock *dst = fragment.getEnd();
  if (!bb || bb == Fragment::EXIT)
    return false;

  const bool crossesEdge =
      !fragment.edges().empty() && !fragment.includesEndBody();
  llvm::Instruction *segStart = firstNonPhiInBlock(bb);
  if (!segStart)
    return false;

  z3::context &z3 = FunctionContext_.getZ3();
  InstructionSemantics instSem(FunctionContext_, fragment);
  const AbstractValue *curVal = input;
  std::unique_ptr<AbstractValue> ownedCur;
  bool firstSeg = true;
  unsigned stepTag = 0;

  for (auto it = segStart->getIterator(), end = bb->end(); it != end; ++it) {
    auto *CB = llvm::dyn_cast<llvm::CallBase>(&*it);
    if (!CB)
      continue;
    const llvm::Function *callee = getDirectDefinedCallee(*CB);
    if (!callee)
      continue;

    if (segStart != CB) {
      auto vmIn = ValueMapping::before(FunctionContext_, fragment, segStart);
      auto vmOut = ValueMapping::before(FunctionContext_, fragment, CB);
      z3::expr phi = curVal->toFormula(vmIn, z3);
      if (firstSeg) {
        phi = phi && FunctionContext_.getMemoryModel().init_memory(vmIn.memory());
      } else {
        phi = renameDefinedFrom(
            FunctionContext_, fragment, vmIn, bb, segStart, std::move(phi),
            "__SEG_OLD_" + std::to_string(stepTag++) + "_");
      }
      for (auto segIt = segStart->getIterator(); &*segIt != CB; ++segIt) {
        llvm::Instruction &I = *segIt;
        phi = phi && instSem.visit(I);
      }
      if (FunctionContext_.getConfig().get<bool>("FunctionContext",
                                                "AssumeNoUndef", false)) {
        phi = phi && !FunctionContext_.getUndefinedBehaviorFlag();
      }
      auto mid = Domain_.makeBottom(FunctionContext_, bb, /*after=*/true);
      strongestConsequence(mid.get(), phi, vmOut);
      if (mid->isBottom())
        return false;
      ownedCur = std::move(mid);
      curVal = ownedCur.get();
      firstSeg = false;
    }

    auto vmBefore = ValueMapping::before(FunctionContext_, fragment, CB);
    auto vmAfter = ValueMapping::after(FunctionContext_, fragment, CB);
    z3::expr beforeFormula = curVal->toFormula(vmBefore, z3);
    if (firstSeg) {
      beforeFormula =
          beforeFormula &&
          FunctionContext_.getMemoryModel().init_memory(vmBefore.memory());
    } else {
      beforeFormula = renameDefinedFrom(
          FunctionContext_, fragment, vmBefore, bb, CB,
          std::move(beforeFormula),
          "__SEG_OLD_" + std::to_string(stepTag++) + "_");
    }

    std::optional<z3::expr> retConstraint =
        DirectCallHook_(*CB, FunctionContext_, *curVal, vmBefore, vmAfter);
    z3::expr phi = beforeFormula;
    if (retConstraint)
      phi = phi && *retConstraint;

    if (callee->onlyReadsMemory() || callee->doesNotAccessMemory() ||
        CB->getMetadata("symbolic_abstraction")) {
      phi = phi && (vmBefore.memory() == vmAfter.memory());
    } else {
      phi = phi && FunctionContext_.getMemoryModel().callInst(
                       vmBefore.memory(), vmAfter.memory(), *CB);
    }

    auto afterCall = Domain_.makeBottom(FunctionContext_, bb, /*after=*/true);
    strongestConsequence(afterCall.get(), phi, vmAfter);
    if (afterCall->isBottom())
      return false;
    ownedCur = std::move(afterCall);
    curVal = ownedCur.get();
    firstSeg = false;

    auto nextIt = std::next(it);
    segStart = (nextIt != end) ? &*nextIt : nullptr;
  }

  z3::expr tailPhi = z3.bool_val(true);
  if (segStart) {
    auto vmTailIn = ValueMapping::before(FunctionContext_, fragment, segStart);
    tailPhi = curVal->toFormula(vmTailIn, z3);
    if (firstSeg) {
      tailPhi = tailPhi &&
                FunctionContext_.getMemoryModel().init_memory(vmTailIn.memory());
    } else {
      tailPhi = renameDefinedFrom(
          FunctionContext_, fragment, vmTailIn, bb, segStart,
          std::move(tailPhi), "__SEG_OLD_" + std::to_string(stepTag++) + "_");
    }
    for (auto segIt = segStart->getIterator(), end = bb->end(); segIt != end;
         ++segIt) {
      llvm::Instruction &I = *segIt;
      if (!crossesEdge && I.isTerminator())
        continue;
      tailPhi = tailPhi && instSem.visit(I);
    }
  } else {
    auto vmTail = ValueMapping::atEnd(FunctionContext_, fragment);
    tailPhi = curVal->toFormula(vmTail, z3);
  }

  if (crossesEdge) {
    const llvm::Instruction *term = bb->getTerminator();
    if (term) {
      auto vmBeforeTerm = ValueMapping::before(
          FunctionContext_, fragment, const_cast<llvm::Instruction *>(term));
      auto vmOut = ValueMapping::atEnd(FunctionContext_, fragment);
      tailPhi = tailPhi && FunctionContext_.getEdgeVariable(bb, dst);
      tailPhi = tailPhi && FunctionContext_.getMemoryModel().copy(
                               vmBeforeTerm.memory(), vmOut.memory());
      auto vmStart = ValueMapping::atBeginning(FunctionContext_, fragment);
      for (llvm::Value *value : FunctionContext_.representedValues()) {
        if (!fragment.defines(value)) {
          tailPhi = tailPhi && (vmStart.getFullRepresentation(value) ==
                                vmOut.getFullRepresentation(value));
        }
      }
      for (const auto &edge : fragment.edges()) {
        for (llvm::Instruction &I : fragment.edgePhis(edge)) {
          tailPhi = tailPhi && instSem.visit(I);
        }
      }
      if (FunctionContext_.getConfig().get<bool>("FunctionContext",
                                                "AssumeNoUndef", false)) {
        tailPhi = tailPhi && !FunctionContext_.getUndefinedBehaviorFlag();
      }
      return strongestConsequence(result, tailPhi, vmOut);
    }
  }

  if (FunctionContext_.getConfig().get<bool>("FunctionContext",
                                            "AssumeNoUndef", false)) {
    tailPhi = tailPhi && !FunctionContext_.getUndefinedBehaviorFlag();
  }

  auto vmOut = ValueMapping::atEnd(FunctionContext_, fragment);
  return strongestConsequence(result, tailPhi, vmOut);
}

bool Analyzer::bestTransformer(const AbstractValue *input,
                               const Fragment &fragment,
                               AbstractValue *result) const {
  assert(Mode_ != ONLY_DYNAMIC);
  if (!input || input->isBottom())
    return false;
  countBestTransformerCall();
  if (fragmentHasInterceptedCall(fragment))
    return executeSegmentedBestTransformer(input, fragment, result);

  std::optional<VOutBlock> vout_block;
  if (VerboseEnable)
    vout_block.emplace("best transformer for " + repr(fragment));
  CurrentFragment_ = &fragment;
  if (VerboseEnable) {
    VOutBlock vb("input");
    vout << *input;
  }

  z3::expr formula = FunctionContext_.formulaFor(fragment);
  ValueMapping vm_before =
      ValueMapping::atBeginning(FunctionContext_, fragment);

  z3::expr av_formula = input->toFormula(vm_before, FunctionContext_.getZ3());

#ifndef NDEBUG
  if (VerboseEnable) {
    vout << "Analyzer::bestTransformer input->toFormula {{{\n"
         << av_formula << "\n"
         << "}}}\n";

    if (is_unsat(formula && av_formula)) {
      vout << "Analyzer::bestTransformer input->toFormula is UNSATISFIABLE\n";
    }
  }
#endif

  ValueMapping vm_after = ValueMapping::atEnd(FunctionContext_, fragment);
  bool res = strongestConsequence(result, formula && av_formula, vm_after);

  if (VerboseEnable) {
    VOutBlock vb("result");
    vout << *result;
  }

  CurrentFragment_ = nullptr;
  return res;
}

/**
 * Lazily computes the abstract state at the beginning of a basic block.
 *
 * For non-abstraction points, this derives the state by composing a
 * sub-fragment from the closest abstraction point. For abstraction points,
 * it iterates a global fixpoint over all incoming fragments, using the
 * influence relation `Infl_` to invalidate and recompute dependents when
 * a point’s state gets refined. Dynamic results from `ResultStore` are
 * merged in when available.
 */
const Fragment *Analyzer::findSingleEdgeFragment(llvm::BasicBlock *src,
                                                 llvm::BasicBlock *dst) const {
  if (!src)
    return nullptr;
  auto it = FragMap_.find(src);
  if (it == FragMap_.end())
    return nullptr;
  for (const Fragment *f : it->second) {
    if (f->getStart() == src && f->getEnd() == dst && !f->includesEndBody() &&
        f->edges().size() == 1 && f->edges().count({src, dst})) {
      return f;
    }
  }
  return nullptr;
}

void Analyzer::stabilizeAll() {
  if (FixpointComputed_)
    return;
  FixpointComputed_ = true;

  if (Mode_ != FULL)
    return;

  std::unordered_map<llvm::BasicBlock *, std::vector<const Fragment *>>
      incomingByEnd;
  std::unordered_map<llvm::BasicBlock *, std::vector<const Fragment *>>
      outgoingByStart;
  for (const auto &frag : Fragments_) {
    incomingByEnd[frag.getEnd()].push_back(&frag);
    outgoingByStart[frag.getStart()].push_back(&frag);
  }

  for (llvm::BasicBlock *ap : AbstractionPoints_) {
    if (!Results_[ap])
      Results_[ap] = createInitialValue(Domain_, ap, false);
  }

  std::queue<llvm::BasicBlock *> work;
  std::unordered_set<llvm::BasicBlock *> inWork;
  auto enqueueSuccs = [&](llvm::BasicBlock *start) {
    auto it = outgoingByStart.find(start);
    if (it == outgoingByStart.end())
      return;
    for (const Fragment *frag : it->second) {
      llvm::BasicBlock *dst = frag->getEnd();
      if (inWork.insert(dst).second)
        work.push(dst);
    }
  };

  auto *entry = &FunctionContext_.getFunction()->getEntryBlock();
  if (Results_[entry] && !Results_[entry]->isBottom())
    enqueueSuccs(entry);

  // Only widen/havoc at cycle-cutting targets of retreating edges in the
  // fragment graph so non-header basic blocks retain narrowed branch facts.
  std::unordered_set<llvm::BasicBlock *> wideningPoints;
  {
    std::unordered_map<llvm::BasicBlock *, uint8_t> color; // 0=unvis,1=active,2=done
    auto dfsWalk = [&](llvm::BasicBlock *root) {
      if (!root || color[root] != 0)
        return;
      std::vector<std::pair<llvm::BasicBlock *, size_t>> stack;
      color[root] = 1;
      stack.emplace_back(root, 0);
      while (!stack.empty()) {
        auto &top = stack.back();
        llvm::BasicBlock *u = top.first;
        auto outIt = outgoingByStart.find(u);
        if (outIt == outgoingByStart.end() ||
            top.second >= outIt->second.size()) {
          color[u] = 2;
          stack.pop_back();
          continue;
        }
        const Fragment *frag = outIt->second[top.second++];
        llvm::BasicBlock *v = frag->getEnd();
        if (!v)
          continue;
        const uint8_t c = color[v];
        if (c == 0) {
          color[v] = 1;
          stack.emplace_back(v, 0);
        } else if (c == 1) {
          wideningPoints.insert(v);
        }
      }
    };
    dfsWalk(entry);
    for (llvm::BasicBlock *ap : AbstractionPoints_)
      dfsWalk(ap);
  }

  std::unordered_map<llvm::BasicBlock *, unsigned> updateCount;
  constexpr unsigned kOuterWideningThreshold = 3;
  constexpr unsigned kOuterHavocCap = 24;
  constexpr unsigned kNonHeaderHavocCap = 64;

  while (!work.empty()) {
    llvm::BasicBlock *loc = work.front();
    work.pop();
    inWork.erase(loc);

    AbstractValue *output = Results_[loc].get();
    if (!output)
      continue;

    bool updated = false;
    auto inIt = incomingByEnd.find(loc);
    if (inIt != incomingByEnd.end()) {
      for (const Fragment *frag : inIt->second) {
        AbstractValue *input = Results_[frag->getStart()].get();
        if (!input || input->isBottom())
          continue;
        if (bestTransformer(input, *frag, output))
          updated = true;
      }
    }

    if (updated) {
      unsigned &cnt = updateCount[loc];
      ++cnt;
      if (wideningPoints.count(loc)) {
        if (cnt >= kOuterHavocCap) {
          if (!output->isTop())
            output->havoc();
          else
            continue;
        } else if (cnt >= kOuterWideningThreshold) {
          output->widen();
        }
      } else if (cnt >= kNonHeaderHavocCap) {
        if (!output->isTop())
          output->havoc();
        else
          continue;
      }
      enqueueSuccs(loc);
    }
  }

  for (llvm::BasicBlock *ap : AbstractionPoints_)
    Stable_.insert(ap);
}

AbstractValue *Analyzer::at(llvm::BasicBlock *location) {
  auto *store = FunctionContext_.getModuleContext().getResultStore();
  if (store) {
    ResultStore::Key key(0); // Dummy key since dynamic analysis is disabled
    unique_ptr<AbstractValue> res =
        store->get(key, const_cast<FunctionContext *>(&FunctionContext_));
    if (res) {
      if (!Results_[location]) {
        Results_[location] = createInitialValue(Domain_, location, false);
      }
      Results_[location]->joinWith(*res.get());
      Stable_.insert(location);
      goto end;
    }
  }

  {
    if (AbstractionPoints_.find(location) == AbstractionPoints_.end()) {
      // for non-abstraction-points, only fixpoints are stored in Results_
      if (Results_[location])
        goto end;
      else
        Results_[location] = createInitialValue(Domain_, location, false);

      if (Mode_ == ONLY_DYNAMIC) {
        if (VerboseEnable) {
          vout << "Results for non-abstraction point " << repr(location)
               << " are not being computed in the ONLY_DYNAMIC mode\n";
        }
        goto end;
      }

      stabilizeAll();
      for (auto *parent_frag : FragMap_[location]) {
        auto sub_frag = FragmentDecomposition::SubFragment(
            *parent_frag, parent_frag->getStart(), location);

        std::optional<VOutBlock> vb;
        if (VerboseEnable) {
          vb.emplace("Computing result for non-abstraction point: " +
                     repr(sub_frag));
        }

        AbstractValue *input = Results_[sub_frag.getStart()].get();
        bestTransformer(input, sub_frag, Results_[location].get());
      }

      goto end;
    }

    if (Stable_.find(location) != Stable_.end())
      goto end;

    if (!Results_[location])
      Results_[location] = createInitialValue(Domain_, location, false);

    if (Mode_ != FULL) {
      if (VerboseEnable) {
        vout << "Result at abstraction point " << repr(location)
             << " will not be computed in unsound mode.\n";
        VOutBlock vo("Already-present result");
        vout << repr(*Results_[location].get()) << "\n";
      }
      goto end;
    }

    stabilizeAll();
  }

end:

  if (store && Mode_ != ONLY_DYNAMIC) {
    ResultStore::Key key(0); // Dummy key since dynamic analysis is disabled
    store->put(key, *Results_[location].get());
  }
  return Results_[location].get();
}

/**
 * Returns the abstract state after executing a basic block.
 *
 * If the block is an abstraction point, this applies a single “body-only”
 * transformer to the already stabilized entry state. Otherwise it composes
 * an appropriate sub-fragment ending after the block and applies the best
 * transformer starting from the nearest abstraction point.
 */
AbstractValue *Analyzer::after(llvm::BasicBlock *location) {
  auto itr = BBEndResults_.find(location);
  if (itr != BBEndResults_.end())
    return itr->second.get(); // return cached result

  BBEndResults_[location] = createInitialValue(Domain_, location, true);
  AbstractValue *output = BBEndResults_[location].get();

  if (Mode_ == ONLY_DYNAMIC)
    return output;

  if (AbstractionPoints_.find(location) != AbstractionPoints_.end()) {
    // compute a single transformer just for the body of this BB
    auto frag =
        FragmentDecomposition::FragmentForBody(FunctionContext_, location);
    std::optional<VOutBlock> vb;
    if (VerboseEnable)
      vb.emplace("Computing result for the body of " + repr(location));
    AbstractValue *input = at(location);
    bestTransformer(input, frag, output);
  } else {
    for (auto *parent_frag : FragMap_[location]) {
      auto sub_frag = FragmentDecomposition::SubFragment(
          *parent_frag, parent_frag->getStart(), location, true);

      std::optional<VOutBlock> vb;
      if (VerboseEnable)
        vb.emplace("Computing result for BB end: " + repr(sub_frag));
      AbstractValue *input = at(sub_frag.getStart());
      bestTransformer(input, sub_frag, output);
    }
  }

  return output;
}

void Analyzer::applySolverTimeout(z3::solver &solver) const {
  const int timeoutMs =
      FunctionContext_.getConfig().get<int>("Analyzer", "SolverTimeoutMs", 1000);
  if (timeoutMs > 0) {
    z3::params p(solver.ctx());
    p.set("timeout", static_cast<unsigned>(timeoutMs));
    solver.set(p);
  }
}

z3::check_result
Analyzer::checkWithStats(z3::solver *solver,
                         std::vector<z3::expr> *assumptions) const {
  countSmtSolverCall();
  if (!VerboseEnable) {
    return (assumptions == nullptr || assumptions->empty())
               ? solver->check()
               : solver->check(assumptions->size(), &(*assumptions)[0]);
  }

  z3::check_result z3_answer;

  // wrap the solver inside time measurements
  llvm::TimeRecord time_rec;
  time_rec -= llvm::TimeRecord::getCurrentTime(true);
  if (assumptions == nullptr || assumptions->size() == 0)
    z3_answer = solver->check();
  else
    z3_answer = solver->check(assumptions->size(), &(*assumptions)[0]);
  time_rec += llvm::TimeRecord::getCurrentTime(false);

  // extract some of the Z3 statistics
  auto stats = solver->statistics();
  unsigned conflicts = 0, added_eqs = 0;
  for (unsigned i = 0; i < stats.size(); ++i) {
    if (stats.key(i) == "conflicts")
      conflicts = stats.uint_value(i);

    if (stats.key(i) == "added eqs")
      added_eqs = stats.uint_value(i);
  }

  // emit a CSV record
  vout << "STATS," << repr(FunctionContext_.getFunction()) << ","
       << (uintptr_t)CurrentFragment_ << "," << repr(z3_answer) << ","
       << time_rec.getWallTime() << "," << conflicts << "," << added_eqs
       << "\n";

  return z3_answer;
}

std::unique_ptr<AbstractValue>
Analyzer::createInitialValue(DomainConstructor &domain, llvm::BasicBlock *bb,
                             bool after) const {
  if (after)
    return domain.makeBottom(FunctionContext_, bb, after);

  auto *store = FunctionContext_.getModuleContext().getResultStore();

  if (!store)
    return domain.makeBottom(FunctionContext_, bb, after);

  ResultStore::Key key(0); // Dummy key since dynamic analysis is disabled
  unique_ptr<AbstractValue> res =
      store->get(key, const_cast<FunctionContext *>(&FunctionContext_));
  if (!res)
    res = domain.makeBottom(FunctionContext_, bb, after);

  return res;
}

} // namespace symabs_ai

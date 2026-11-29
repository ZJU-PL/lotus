/**
 * @file UnilateralAnalyzer.cpp
 * @brief Unilateral (forward) analyzer implementation with incremental SMT
 solving. See Algorithm 6 in: Thakur, A. V. (2014, August). Symbolic
 Abstraction: Algorithms and Applications (Ph.D. dissertation). Computer
 Sciences Department, University of Wisconsin, Madison.

 * Author: rainoftime
 */
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/Repr.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Utils.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <optional>

namespace symabs_ai {
/**
 * Computes the best transformer for a fragment using a unilateral (forward)
 * abstract interpretation scheme.
 *
 * The method optionally reuses an incremental SMT solver per fragment:
 * it caches the fragment's semantic formula and then, for each distinct
 * input abstract value, adds a guarded copy of its formula under a fresh
 * indicator variable. This allows multiple calls with different inputs
 * to share solver state while keeping them logically separated via
 * assumptions.
 */
bool UnilateralAnalyzer::bestTransformer(const AbstractValue *input,
                                         const Fragment &fragment,
                                         AbstractValue *result) const {
  if (!input || input->isBottom())
    return false;
  Analyzer::countBestTransformerCall();
  if (fragmentHasInterceptedCall(fragment))
    return executeSegmentedBestTransformer(input, fragment, result);
  if (std::getenv("LOTUS_TRACE_BEST_TRANSFORMER")) {
    std::cerr << "  [UnilateralAnalyzer::bestTransformer entered #"
              << Analyzer::getBestTransformerCallCount() << "]\n";
  }
  std::optional<VOutBlock> vout_block;
  if (VerboseEnable)
    vout_block.emplace("best transformer for " + repr(fragment));
  CurrentFragment_ = &fragment;
  z3::context &ctx = FunctionContext_.getZ3();
  bool incremental =
      FunctionContext_.getConfig().get<bool>("Analyzer", "Incremental", true);
  int cacheLimit =
      FunctionContext_.getConfig().get<int>("Analyzer", "TransfCacheSize", 16);
  std::vector<z3::expr> assumptions;

  if (VerboseEnable) {
    VOutBlock vb("input");
    vout << *input;
  }

  // Find an appropriate LRU-cached entry or allocate a fresh solver entry.
  // Bounding TransfCache_ avoids keeping hundreds of live Z3 solver arenas in
  // memory on large functions while retaining incremental reuse inside loops.
  unique_ptr<TransfCacheData> temp_entry; // lives through whole call
  TransfCacheData *cache_entry = nullptr;
  auto cacheIt =
      (incremental && cacheLimit > 0) ? TransfCache_.find(&fragment) : TransfCache_.end();
  if (cacheIt != TransfCache_.end()) {
    TransfCacheLru_.splice(TransfCacheLru_.begin(), TransfCacheLru_,
                           cacheIt->second.lruIt);
    cache_entry = cacheIt->second.data.get();
  } else {
    // Determine whether it's a temporary fragment (in which case we must
    // not store a cache entry for it). If incremental SMT is disabled or
    // cacheLimit <= 0, treat everything like a temporary fragment.
    bool temp_frag = true;
    if (incremental && cacheLimit > 0) {
      for (auto &frag : Fragments_) {
        if (&frag == &fragment) {
          temp_frag = false;
          break;
        }
      }
    }

    // Allocate either LRU-cached entry or temporary entry.
    if (temp_frag) {
      temp_entry.reset(new TransfCacheData(ctx));
      cache_entry = temp_entry.get();
    } else {
      while (TransfCache_.size() >= static_cast<std::size_t>(cacheLimit) &&
             !TransfCacheLru_.empty()) {
        const Fragment *victim = TransfCacheLru_.back();
        TransfCacheLru_.pop_back();
        TransfCache_.erase(victim);
      }
      TransfCacheLru_.push_front(&fragment);
      auto data = make_unique<TransfCacheData>(ctx);
      cache_entry = data.get();
      TransfCache_.emplace(
          &fragment,
          TransfCacheEntry{std::move(data), TransfCacheLru_.begin()});
    }

    // Initialize the solver entry with timeout and fragment semantics.
    applySolverTimeout(cache_entry->solver);
    cache_entry->solver.add(FunctionContext_.formulaFor(fragment));
  }

  // generate the formula for the input abstract value
  ValueMapping vm_before =
      ValueMapping::atBeginning(FunctionContext_, fragment);
  z3::expr av_formula = input->toFormula(vm_before, ctx);

  if (incremental) {
    // fill the assumption vector with old indicator input variables
    for (auto &ind_var : cache_entry->ind_vars)
      assumptions.push_back(!ind_var);

    // Create a fresh activation literal and guard `av_formula` by
    // `ind_var => av_formula` (NOT `==`, otherwise assuming `!ind_var` on
    // later calls asserts `!av_formula`, making overlapping/top inputs UNSAT).
    std::ostringstream ind_var_name;
    ind_var_name << INPUT_VAR_PREFIX << cache_entry->ind_vars.size();
    z3::expr ind_var = ctx.bool_const(ind_var_name.str().c_str());
    cache_entry->solver.add(z3::implies(ind_var, av_formula));
    assumptions.push_back(ind_var);
    cache_entry->ind_vars.push_back(ind_var);
  } else {
    // non-incremental case: don't bother with indicator variables
    cache_entry->solver.add(av_formula);
  }

  ValueMapping vm_after = ValueMapping::atEnd(FunctionContext_, fragment);
  bool res = strongestConsequence(result, vm_after, &cache_entry->solver,
                                  &assumptions);

  if (VerboseEnable) {
    VOutBlock vb("result");
    vout << *result;
  }

  CurrentFragment_ = nullptr;
  return res;
}

/**
 * Model-enumeration loop for computing the strongest abstract consequence.
 *
 * Starting from the current abstract value `result`, repeatedly ask the
 * solver for a model that violates `result` (by asserting ¬γ(result)).
 * Each model is turned into a `ConcreteState` and joined into `result`
 * via `updateWith`. Widening is triggered after a configurable number
 * of iterations. The loop terminates once no counterexample model exists,
 * at which point `result` is a greatest fixpoint below the concrete
 * semantics and the original input.
 */
bool UnilateralAnalyzer::strongestConsequence(
    AbstractValue *result, const ValueMapping &vmap, z3::solver *solver,
    std::vector<z3::expr> *assumptions) const {
  bool changed = false;
  unsigned int loop_count = 0;
  auto config = FunctionContext_.getConfig();
  int widen_delay = std::max(0, config.get<int>("Analyzer", "WideningDelay", 20));
  int widen_frequency =
      std::max(1, config.get<int>("Analyzer", "WideningFrequency", 10));

  struct SolverPushGuard {
    z3::solver *s;
    explicit SolverPushGuard(z3::solver *sol) : s(sol) {
      if (s)
        s->push();
    }
    ~SolverPushGuard() {
      if (s)
        s->pop();
    }
  } pushGuard(solver);

  bool batchDone = false;
  auto applyBatchFalsify = [&](auto &self,
                               const std::vector<const AbstractValue *> &active,
                               size_t lo, size_t hi, int &budget,
                               bool &timedOut) -> bool {
    if (lo >= hi || budget <= 0)
      return false;
    // Cap each conjunction chunk at 32 predicates to prevent quadratic array /
    // BV relevancy-watch growth inside Z3 on functions with 100+ globals.
    if (hi - lo > 32) {
      bool anyChanged = false;
      for (size_t s = lo; s < hi && budget > 0 && !timedOut; s += 32) {
        size_t e = std::min(hi, s + 32);
        if (self(self, active, s, e, budget, timedOut))
          anyChanged = true;
      }
      return anyChanged;
    }

    z3::expr conj = solver->ctx().bool_val(true);
    size_t nonTopInSlice = 0;
    for (size_t i = lo; i < hi; ++i) {
      if (!active[i]->isTop() && !active[i]->isBottom()) {
        conj = conj && !active[i]->toFormula(vmap, solver->ctx());
        ++nonTopInSlice;
      }
    }
    if (nonTopInSlice == 0)
      return false;

    --budget;
    solver->push();
    solver->add(conj);
    auto ans = checkWithStats(solver, assumptions);
    if (ans == z3::unknown) {
      solver->pop();
      timedOut = true;
      return false;
    }
    if (ans == z3::sat) {
      z3::model model = solver->get_model();
      solver->pop();
      auto cstate = ConcreteState(vmap, model);
      return result->updateWith(cstate);
    }
    solver->pop();
    if (nonTopInSlice < 16 || budget <= 0)
      return false;
    const size_t mid = lo + (hi - lo) / 2;
    bool leftChanged = self(self, active, lo, mid, budget, timedOut);
    if (timedOut)
      return leftChanged;
    bool rightChanged = self(self, active, mid, hi, budget, timedOut);
    return leftChanged || rightChanged;
  };

  while (true) {
    if (!batchDone && !result->isBottom() && !result->isTop()) {
      std::vector<const AbstractValue *> allComps;
      result->gatherFlattenedSubcomponents(&allComps);
      std::vector<const AbstractValue *> active;
      active.reserve(allComps.size());
      for (const AbstractValue *c : allComps) {
        if (c && !c->isBottom() && !c->isTop())
          active.push_back(c);
      }
      if (active.size() >= 8) {
        int budget = 16;
        bool timedOut = false;
        bool batchChanged = applyBatchFalsify(applyBatchFalsify, active, 0,
                                              active.size(), budget, timedOut);
        if (timedOut) {
          bool wasTop = result->isTop();
          result->havoc();
          return changed || !wasTop;
        }
        if (batchChanged) {
          changed = true;
          ++loop_count;
          int widen_n = static_cast<int>(loop_count) - widen_delay;
          if (widen_n >= 0 && (widen_n % widen_frequency) == 0) {
            if (VerboseEnable)
              vout << "widening!\n";
            bool timedOutWiden = false;
            auto probeAndUpdate = [&](const z3::expr &pred) -> z3::check_result {
              solver->push();
              solver->add(pred);
              auto ans = checkWithStats(solver, assumptions);
              if (ans == z3::sat) {
                auto cstate = ConcreteState(vmap, solver->get_model());
                solver->pop();
                result->updateWith(cstate);
                return z3::sat;
              }
              solver->pop();
              return ans;
            };
            if (!result->trySolverGuidedWiden(vmap, solver->ctx(),
                                              probeAndUpdate, timedOutWiden)) {
              if (timedOutWiden) {
                bool wasTop = result->isTop();
                result->havoc();
                return changed || !wasTop;
              }
              result->widen();
            }
          }
          continue;
        }
      }
      batchDone = true;
    }

    ++loop_count;
    if (VerboseEnable) {
      vout << "loop iteration: " << loop_count << "\n";
      VOutBlock vob("candidate result");
      vout << *result;
    }

    z3::expr constraint = !result->toFormula(vmap, solver->ctx());
    solver->add(constraint);

    if (VerboseEnable) {
      VOutBlock vob("candidate result constraint");
      vout << constraint;
    }

    auto z3_answer = checkWithStats(solver, assumptions);
    if (z3_answer == z3::unknown) {
      bool wasTop = result->isTop();
      result->havoc();
      return changed || !wasTop;
    }

    if (z3_answer == z3::unsat)
      break;

    z3::model model = solver->get_model();
    if (VerboseEnable)
      vout << "model {{{\n" << model << "}}}\n";

    auto cstate = ConcreteState(vmap, model);
    bool here_changed = result->updateWith(cstate);

    if (!here_changed) {
      if (VerboseEnable) {
        vout << "ERROR: updateWith() returned false\n";
        VOutBlock vob("faulty abstract value");
        vout << *result;
      }
      assert(here_changed);
      break;
    }

    int widen_n = static_cast<int>(loop_count) - widen_delay;
    if (widen_n >= 0 && (widen_n % widen_frequency) == 0) {
      if (VerboseEnable)
        vout << "widening!\n";
      bool timedOutWiden = false;
      auto probeAndUpdate = [&](const z3::expr &pred) -> z3::check_result {
        solver->push();
        solver->add(pred);
        auto ans = checkWithStats(solver, assumptions);
        if (ans == z3::sat) {
          auto probeCstate = ConcreteState(vmap, solver->get_model());
          solver->pop();
          result->updateWith(probeCstate);
          return z3::sat;
        }
        solver->pop();
        return ans;
      };
      if (!result->trySolverGuidedWiden(vmap, solver->ctx(), probeAndUpdate,
                                        timedOutWiden)) {
        if (timedOutWiden) {
          bool wasTop = result->isTop();
          result->havoc();
          return changed || !wasTop;
        }
        result->widen();
      }
    }

    changed = true;
  }

  return changed;
}

} // namespace symabs_ai

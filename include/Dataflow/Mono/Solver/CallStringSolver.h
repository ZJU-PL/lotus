/**
 * @file CallStringInterProceduralDataFlow.h
 * @brief A lightweight call-string based inter-procedural monotone data-flow
 * engine
 *
 * This file provides a reusable, context-sensitive interprocedural dataflow
 * analysis engine based on the call-string approach. It's designed to be
 * framework-agnostic and can be used independently of the InterMonoSolver.
 *
 * ## Overview
 *
 * The implementation maintains separate IN/OUT lattices per (Instruction,
 * CallString) pair, where the call string is bounded to length K. When K is
 * exceeded, the oldest call site is dropped (FIFO truncation), falling back to
 * less precise context.
 *
 * ### Key Design Principles
 *
 * 1. **Separation of Concerns**: The engine handles CFG traversal, context
 * management, and fixpoint iteration. The client provides analysis-specific
 * transfer functions.
 *
 * 2. **Flexibility**: Supports arbitrary container types (std::set,
 * BitVectorSet, etc.) and custom lattice operations via callbacks.
 *
 * 3. **Efficiency**: Uses worklist-based fixpoint iteration with lazy context
 *    initialization and precise successor/predecessor computation.
 *
 * 4. **Compatibility**: API mirrors intraprocedural solvers but extends
 * transfer functions to receive predecessor context for precise call/return
 * handling.
 *
 * ## Call-String Context Sensitivity
 *
 * **What is a call string?**
 * A call string is a sequence of call sites that led to the current program
 * point:
 *   - Empty context: [] (the root call string)
 *   - 1-call-string: [call_1]
 *   - 2-call-string: [call_1, call_2]
 *   - K-call-string: [call_1, ..., call_K]
 *
 * For K>0, [] is an ordinary root context, not a collapsed caller summary.
 * Only K=0 is context-insensitive.
 *
 * **Example:**
 * ```
 * void foo() { bar(); }       // call_1
 * void bar() { baz(); }       // call_2
 * void baz() { x = 1; }       // x defined here
 *
 * Contexts at x=1:
 * - K=0: [] (context-insensitive: x defined somewhere)
 * - K=1: [call_2] (x defined when called from bar)
 * - K=2: [call_1, call_2] (x defined when foo→bar→baz)
 * ```
 *
 * **Precision vs Performance:**
 * - K=0: Fast, least precise (context-insensitive)
 * - K=1: Moderate, distinguishes direct callers
 * - K=2: Slower, distinguishes call paths of length 2
 * - K=3+: Slowest, high precision (diminishing returns)
 *
 * **Typical values:** K ∈ {0, 1, 2, 3}. Most analyses use K=1 or K=2.
 *
 * ## Architecture
 *
 * ### Components
 *
 * 1. **CallStringInterProceduralDataFlowEngine**: Main fixpoint engine
 *    - Manages worklist, context propagation, and fixpoint iteration
 *    - Delegates analysis-specific logic to callbacks
 *
 * 2. **ContextSensitiveDataFlowResult**: Result container
 *    - Stores GEN/KILL (context-insensitive, per-instruction)
 *    - Stores IN/OUT (context-sensitive, per (Instruction, Context) pair)
 *    - Provides efficient lookup and iteration
 *
 * 3. **CallStringCTX**: Context representation
 *    - Bounded deque of call sites with K-limit
 *    - Automatic FIFO truncation on overflow
 *    - Hash/equality support for use in maps
 *
 * ### Data Flow Equations (Forward Analysis)
 *
 * For each (Instruction, Context) pair:
 *
 * ```
 * IN[n, ctx]  = merge { OUT[p, ctx_p] | (p, ctx_p) is a predecessor of (n, ctx)
 * } OUT[n, ctx] = transfer(IN[n, ctx], GEN[n], KILL[n])
 * ```
 *
 * **Predecessor computation** handles three edge types:
 * 1. **Normal edges**: p → n within the same function, same context
 * 2. **Call edges**: call_site → callee_entry, context = caller_ctx +
 * [call_site]
 * 3. **Return edges**: return → ret_site, context = callee_ctx - [last_call]
 *
 * ### Worklist Algorithm
 *
 * ```
 * 1. Initialize worklist with seed (Instruction, Context) pairs
 * 2. While worklist not empty:
 *    a. Dequeue (n, ctx)
 *    b. Compute IN[n, ctx] from predecessors
 *    c. Compute OUT[n, ctx] from IN[n, ctx]
 *    d. If IN or OUT changed:
 *       - Enqueue all successors of (n, ctx)
 * 3. Return fixed-point results
 * ```
 *
 * ## Usage Example
 *
 * ### Simple Forward Taint Analysis (K=1)
 *
 * ```cpp
 * using Engine = CallStringInterProceduralDataFlowEngine<1, std::set<Value*>>;
 * using Result = Engine::ResultTy;
 *
 * Engine engine;
 *
 * // Define transfer functions
 * auto computeGEN = [](Instruction *I, Result *DF) {
 *   if (isTaintSource(I)) {
 *     DF->GEN(I).insert(I);
 *   }
 * };
 *
 * auto computeIN = [](Instruction *I, Instruction *Pred,
 *                     const Context &PredCtx,
 *                     std::set<Value*> &IN, Result *DF) {
 *   // Union: taint flows if present on any path
 *   auto &PredOut = DF->OUT(Pred, PredCtx);
 *   IN.insert(PredOut.begin(), PredOut.end());
 * };
 *
 * auto computeOUT = [](Instruction *I, const Context &Ctx,
 *                      std::set<Value*> &OUT, Result *DF) {
 *   OUT = DF->IN(I, Ctx);
 *   // Propagate taint through uses
 *   for (auto *Operand : I->operands()) {
 *     if (OUT.count(Operand)) {
 *       OUT.insert(I);
 *     }
 *   }
 * };
 *
 * auto equal = [](const auto &L, const auto &R) { return L == R; };
 *
 * auto results = engine.applyForward(
 *   EntryFunc, ICFG, computeGEN, initIN, initOUT,
 *   computeIN, computeOUT, equal
 * );
 *
 * // Query results
 * for (auto &[Key, Facts] : results->getINMap()) {
 *   llvm::errs() << "At " << *Key.Inst << " with context ";
 *   Key.Ctx.print(llvm::errs()) << ": ";
 *   printFacts(Facts);
 * }
 * ```
 *
 * ## Callback Reference
 *
 * The engine requires several callbacks to define analysis behavior:
 *
 * ### computeGEN(Instruction *I, Result *DF)
 * Computes GEN[I] - facts generated by instruction I (context-insensitive).
 * Called once per instruction before fixpoint iteration.
 *
 * ### computeKILL(Instruction *I, Result *DF)
 * Computes KILL[I] - facts killed by instruction I (context-insensitive).
 * Called once per instruction before fixpoint iteration.
 *
 * ### initializeIN(Instruction *I, Container &IN)
 * Initializes IN[I, ctx] when a new (I, ctx) pair is first seen.
 * Typically sets IN to bottom (empty set) or top (universal set).
 *
 * ### initializeOUT(Instruction *I, Container &OUT)
 * Initializes OUT[I, ctx] when a new (I, ctx) pair is first seen.
 *
 * ### computeIN(Instruction *I, Instruction *Pred, Context &PredCtx, Container
 * &IN, Result *DF) Merges predecessor OUT into current IN. Called for each
 * predecessor edge.
 * **Key insight:** Receives predecessor context to handle call/return
 * precisely.
 *
 * Example (union-based):
 * ```cpp
 * auto &PredOut = DF->OUT(Pred, PredCtx);
 * IN.insert(PredOut.begin(), PredOut.end());
 * ```
 *
 * ### computeOUT(Instruction *I, Context &Ctx, Container &OUT, Result *DF)
 * Computes OUT from IN, GEN, and KILL for instruction I in context Ctx.
 *
 * Example (standard monotone):
 * ```cpp
 * OUT = DF->IN(I, Ctx);
 * OUT.insert(DF->GEN(I).begin(), DF->GEN(I).end());
 * for (auto *K : DF->KILL(I)) {
 *   OUT.erase(K);
 * }
 * ```
 *
 * ### equal(Container &L, Container &R)
 * Tests if two fact sets are equal (for fixpoint detection).
 *
 * ## Advanced Features
 *
 * ### Seed-Based Initialization
 *
 * Use `applyForwardFromSeeds()` to start from specific (Instruction, Context)
 * pairs with pre-initialized facts. This supports:
 * - Multiple entry points
 * - Mid-function analysis seeds
 * - Incremental analysis (start from previous results)
 *
 * Example:
 * ```cpp
 * std::vector<ContextKey> seeds = {
 *   {FirstInst, Context()},
 *   {TaintSource, Context()}
 * };
 * std::map<ContextKey, Container> seedFacts;
 * seedFacts[{TaintSource, Context()}].insert(taintedValue);
 *
 * auto results = engine.applyForwardFromSeeds(
 *   Module, seeds, ICFG, seedFacts, ...
 * );
 * ```
 *
 * ### Custom ICFG
 *
 * Provide your own ICFG implementation for:
 * - Indirect call resolution
 * - Virtual dispatch handling
 * - Concurrency modeling
 * - Exception handling
 *
 * The engine uses ICFG::getSuccsOf(), getPredsOf(), getCalleesOfCallAt(),
 * getReturnSitesOfCallAt(), and related queries.
 *
 * ### Bit-Vector Optimization
 *
 * For large universes, use BitVectorSet as the container:
 * ```cpp
 * using Engine = CallStringInterProceduralDataFlowEngine<2,
 * BitVectorSet<Value*>>;
 * ```
 * This reduces memory by ~30x and speeds up set operations by ~5-10x.
 *
 * ## Performance Characteristics
 *
 * ### Time Complexity
 * - Worst case: O(K * N * E * |L|)
 *   - K: call-string depth
 *   - N: number of instructions
 *   - E: number of CFG edges
 *   - |L|: lattice height (iterations to fixpoint)
 *
 * ### Space Complexity
 * - O(K^d * N * |Facts|)
 *   - d: maximum call depth
 *   - |Facts|: average fact set size
 *
 * ## References
 *
 * - Sharir & Pnueli (1981): "Two Approaches to Interprocedural Data Flow
 * Analysis"
 * - Reps, Horwitz, Sagiv (1995): "Precise Interprocedural Dataflow Analysis via
 * Graph Reachability"
 * - Phasar framework: https://github.com/secure-software-engineering/phasar
 *
 * @see InterMonoSolver for the problem-based wrapper around this engine
 * @see CallStringCTX for context representation details
 * @see ContextSensitiveDataFlowResult for result container details
 */

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "Dataflow/ControlFlow/FlowDirection.h"
#include "Dataflow/ControlFlow/InterCFG.h"
#include "Dataflow/Mono/Core/CallStringContext.h"
#include "Utils/LLVM/FunctionUtils.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mono {
template <typename AnalysisTypesT, unsigned K> class InterMonoSolver;
} // namespace mono

namespace dataflow {

/**
 * @brief Context-sensitive dataflow analysis result container
 *
 * This class stores the results of a context-sensitive dataflow analysis,
 * maintaining separate lattice values for each (Instruction, Context) pair.
 *
 * **Storage strategy:**
 * - GEN/KILL: Per-instruction, context-insensitive (shared across all contexts)
 * - IN/OUT: Per (Instruction, Context) pair, context-sensitive
 *
 * This matches the standard monotone framework where GEN/KILL are local
 * properties of an instruction, while IN/OUT depend on the calling context.
 *
 * **Memory layout example** (K=1, 3 instructions, 2 call sites):
 * ```
 * GEN:  { inst1 → {v1}, inst2 → {v2}, inst3 → {} }
 * KILL: { inst1 → {},   inst2 → {v1}, inst3 → {} }
 *
 * IN:   { (inst1, [])      → {v1, v2},
 *         (inst1, [call1]) → {v1},
 *         (inst2, [])      → {v2},
 *         (inst2, [call2]) → {} }
 *
 * OUT:  { (inst1, [])      → {v1, v2, v3},
 *         (inst1, [call1]) → {v1, v3},
 *         ... }
 * ```
 *
 * **Usage:**
 * ```cpp
 * Result->GEN(inst).insert(value);           // Add to GEN set
 * auto &in = Result->IN(inst, context);      // Get IN facts
 * Result->OUT(key) = newFacts;               // Update OUT facts
 *
 * // Iterate all contexts
 * for (auto &[key, facts] : Result->getINMap()) {
 *   processContext(key.Inst, key.Ctx, facts);
 * }
 * ```
 *
 * @tparam K Maximum call-string length
 * @tparam ContainerT Fact container type (e.g., std::set<Value*>,
 * BitVectorSet<Value*>)
 */
template <unsigned K, typename ContainerT,
          typename NodeT = llvm::Instruction *>
class ContextSensitiveDataFlowResult {
public:
  using n_t = NodeT;
  using Context = mono::CallStringCTX<n_t, K>;

  /**
   * @brief Key type for context-sensitive fact storage
   *
   * Combines an instruction pointer with its calling context to uniquely
   * identify a program point in the context-sensitive analysis.
   *
   * **Ordering:** First by instruction pointer, then by context. This
   * clustering improves cache locality when iterating results.
   */
  struct ContextKey {
    n_t Inst;
    Context Ctx;

    bool operator==(const ContextKey &Rhs) const {
      return Inst == Rhs.Inst && Ctx == Rhs.Ctx;
    }

    bool operator!=(const ContextKey &Rhs) const { return !(*this == Rhs); }

    bool operator<(const ContextKey &Rhs) const {
      if (Inst != Rhs.Inst) {
        return Inst < Rhs.Inst;
      }
      return Ctx < Rhs.Ctx;
    }
  };

  struct ContextKeyHash {
    size_t operator()(const ContextKey &Key) const noexcept {
      size_t H = std::hash<n_t>{}(Key.Inst);
      H ^= (H >> 30);
      H *= 0xbf58476d1ce4e5b9ULL;
      const size_t CH = std::hash<Context>{}(Key.Ctx);
      return H ^ (CH + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2));
    }
  };

  ContextSensitiveDataFlowResult() = default;

  ContainerT &GEN(n_t Inst) { return Gens[Inst]; }
  ContainerT &KILL(n_t Inst) { return Kills[Inst]; }

  ContainerT &IN(const ContextKey &Key) { return Ins[Key]; }
  ContainerT &OUT(const ContextKey &Key) { return Outs[Key]; }
  ContainerT &IN(n_t Inst, const Context &Ctx) {
    return IN(ContextKey{Inst, Ctx});
  }
  ContainerT &OUT(n_t Inst, const Context &Ctx) {
    return OUT(ContextKey{Inst, Ctx});
  }

  void setIN(n_t Inst, const Context &Ctx, ContainerT Value) {
    Ins.insert_or_assign(ContextKey{Inst, Ctx}, std::move(Value));
  }
  void setOUT(n_t Inst, const Context &Ctx, ContainerT Value) {
    Outs.insert_or_assign(ContextKey{Inst, Ctx}, std::move(Value));
  }

  void setMissingFactFallback(const ContainerT &Fallback) {
    MissingFactFallback = Fallback;
  }

  void setMissingFactFallback(ContainerT &&Fallback) {
    MissingFactFallback = std::move(Fallback);
  }

  // Replace shared static empty containers with a per-instance fallback.
  // Solvers can configure it to `bottom()` so raw result queries remain
  // lattice-aware for must-analyses and other non-empty top elements.
  const ContainerT &IN(const ContextKey &Key) const {
    auto It = Ins.find(Key);
    if (It == Ins.end()) {
      return MissingFactFallback;
    }
    return It->second;
  }

  const ContainerT &OUT(const ContextKey &Key) const {
    auto It = Outs.find(Key);
    if (It == Outs.end()) {
      return MissingFactFallback;
    }
    return It->second;
  }
  const ContainerT &IN(n_t Inst, const Context &Ctx) const {
    return IN(ContextKey{Inst, Ctx});
  }
  const ContainerT &OUT(n_t Inst, const Context &Ctx) const {
    return OUT(ContextKey{Inst, Ctx});
  }

  bool hasContext(const ContextKey &Key) const {
    return Ins.find(Key) != Ins.end() || Outs.find(Key) != Outs.end();
  }

  std::pair<ContainerT *, ContainerT *>
  ensureStoragePair(const ContextKey &Key, bool &NewlyInserted) {
    auto InRes = Ins.try_emplace(Key);
    auto OutRes = Outs.try_emplace(Key);
    NewlyInserted = InRes.second && OutRes.second;
    return {&InRes.first->second, &OutRes.first->second};
  }

  const std::map<ContextKey, ContainerT> &getINMap() const { return Ins; }

  const std::map<ContextKey, ContainerT> &getOUTMap() const { return Outs; }

  const std::map<n_t, ContainerT> &getGENMap() const {
    return Gens;
  }

  const std::map<n_t, ContainerT> &getKILLMap() const {
    return Kills;
  }

private:
  std::map<n_t, ContainerT> Gens;
  std::map<n_t, ContainerT> Kills;
  std::map<ContextKey, ContainerT> Ins;
  std::map<ContextKey, ContainerT> Outs;
  /// Per-instance fallback returned for missing keys.
  /// Defaults to a value-initialized container and can be overridden by the
  /// solver with the lattice's `bottom()` element.
  ContainerT MissingFactFallback{};
};

/**
 * @brief Call-string interprocedural forward dataflow engine
 *
 * This is the main fixpoint iteration engine for context-sensitive
 * interprocedural monotone dataflow analysis.
 *
 * **Responsibilities:**
 * 1. Worklist management and fixpoint iteration
 * 2. Context propagation across call/return edges
 * 3. Lazy initialization of (Instruction, Context) pairs
 * 4. Predecessor/successor computation with context transitions
 *
 * **Thread safety:** Not thread-safe. Create one instance per analysis.
 *
 * @tparam K Maximum call-string length (typical: 0-3)
 * @tparam ContainerT Fact container type (must support insert, erase, ==)
 */
template <unsigned K, typename ContainerT>
class CallStringInterProceduralDataFlowEngine {
public:
  using ResultTy = ContextSensitiveDataFlowResult<K, ContainerT>;
  using Context = typename ResultTy::Context;
  using ContextKey = typename ResultTy::ContextKey;
  using ICFG = dataflow::controlflow::InterCFG;

  CallStringInterProceduralDataFlowEngine() = default;

  /**
   * @brief Run forward dataflow analysis from a single entry function
   *
   * This is the main entry point for analysis from a single entry function.
   * The analysis starts at the entry block's first instruction with an empty
   * call-string context.
   *
   *
   * @return unique_ptr to result container (never null on success)
   */
  std::unique_ptr<ResultTy> applyForward(
      llvm::Function *Entry, const ICFG *ICF,
      std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
      std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
      std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
      std::function<void(llvm::Instruction *Inst, ContainerT &OUT)>
          initializeOUT,
      std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                         const Context &PredCtx, const Context &CurrentCtx,
                         ContainerT &IN, ResultTy *DF)>
          computeIN,
      std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                         ContainerT &OUT, ResultTy *DF)>
          computeOUT,
      std::function<bool(const ContainerT &, const ContainerT &)> equal);

  /**
   * @brief Run forward dataflow analysis from explicit seed points
   * (Phasar-compatible)
   *
   * This is a more flexible variant that supports:
   * - Multiple entry points
   * - Mid-function analysis seeds
   * - Pre-initialized fact sets at specific (instruction, context) pairs
   *
   * This API is compatible with Phasar's InterMonoSolver initialization
   * strategy.
   *
   * **Use cases:**
   * - Analyzing multiple entry points simultaneously
   * - Incremental analysis (start from previous fixpoint)
   * - Taint analysis (inject taint at specific sources)
   * - Test generation (start from specific states)
   *
   * **Seed initialization:**
   * The `SeedIns` map allows pre-populating IN facts for specific (inst, ctx)
   * pairs. These facts are preserved during fixpoint iteration:
   * ```
   * IN[seed_inst, seed_ctx] = SeedIns[{seed_inst, seed_ctx}] ∪ (merge from
   * preds)
   * ```
   *
   * **Parameters:**
   * - @param M The module containing all code to analyze
   * - @param Seeds Initial (instruction, context) pairs to start analysis
   * - @param ICF Interprocedural control flow graph
   * - @param SeedIns Pre-initialized IN facts for seeds (may be empty)
   * - (other params same as applyForward)
   *
   * @return Ownership of result container
   *
   * **Example - Multi-entry taint analysis:**
   * ```cpp
   * std::vector<ContextKey> seeds;
   * std::map<ContextKey, std::set<Value*>> seedFacts;
   *
   * // Seed 1: main() entry
   * seeds.push_back({&*main->begin()->begin(), Context()});
   *
   * // Seed 2: Taint source with initial taint
   * auto *source = findTaintSource();
   * seeds.push_back({source, Context()});
   * seedFacts[{source, Context()}].insert(source);
   *
   * auto results = engine.applyForwardFromSeeds(module, seeds, icfg,
   * seedFacts, ...);
   * ```
   */
  std::unique_ptr<ResultTy> applyForwardFromSeeds(
      llvm::Module *M, const std::vector<ContextKey> &Seeds, const ICFG *ICF,
      const std::map<ContextKey, ContainerT> &SeedIns,
      std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
      std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
      std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
      std::function<void(llvm::Instruction *Inst, ContainerT &OUT)>
          initializeOUT,
      std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                         const Context &PredCtx, const Context &CurrentCtx,
                         ContainerT &IN, ResultTy *DF)>
          computeIN,
      std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                         ContainerT &OUT, ResultTy *DF)>
          computeOUT,
      std::function<bool(const ContainerT &, const ContainerT &)> equal);

  std::unique_ptr<ResultTy> applyBackward(
      llvm::Function *Entry, const ICFG *ICF,
      std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
      std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
      std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
      std::function<void(llvm::Instruction *Inst, ContainerT &OUT)>
          initializeOUT,
      std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                         const Context &PredCtx, const Context &CurrentCtx,
                         ContainerT &IN, ResultTy *DF)>
          computeIN,
      std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                         ContainerT &OUT, ResultTy *DF)>
          computeOUT,
      std::function<bool(const ContainerT &, const ContainerT &)> equal);

  std::unique_ptr<ResultTy> applyBackwardFromSeeds(
      llvm::Module *M, const std::vector<ContextKey> &Seeds, const ICFG *ICF,
      const std::map<ContextKey, ContainerT> &SeedIns,
      std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
      std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
      std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
      std::function<void(llvm::Instruction *Inst, ContainerT &OUT)>
          initializeOUT,
      std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                         const Context &PredCtx, const Context &CurrentCtx,
                         ContainerT &IN, ResultTy *DF)>
          computeIN,
      std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                         ContainerT &OUT, ResultTy *DF)>
          computeOUT,
      std::function<bool(const ContainerT &, const ContainerT &)> equal);


  std::unique_ptr<ResultTy> applyForward(
      llvm::Function *Entry, const ICFG *ICF,
      std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
      std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
      std::function<void(llvm::Instruction *Inst, ContainerT &OUT)>
          initializeOUT,
      std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                         const Context &PredCtx, const Context &CurrentCtx,
                         ContainerT &IN, ResultTy *DF)>
          computeIN,
      std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                         ContainerT &OUT, ResultTy *DF)>
          computeOUT,
      std::function<bool(const ContainerT &, const ContainerT &)> equal) {
    auto EmptyKill = [](llvm::Instruction *, ResultTy *) {};
    return applyForward(Entry, ICF, computeGEN, std::move(EmptyKill),
                        std::move(initializeIN), std::move(initializeOUT),
                        std::move(computeIN), std::move(computeOUT),
                        std::move(equal));
  }

private:
  template <typename AnalysisTypesT, unsigned SolverK>
  friend class mono::InterMonoSolver;

  using ContextKeyHash = typename ResultTy::ContextKeyHash;

  struct CachedICFData {
    const ICFG *ICF = nullptr;
    dataflow::controlflow::FlowDirection Dir =
        dataflow::controlflow::FlowDirection::Forward;
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<llvm::Instruction *, 4>>
        ReturnSitesCache;
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<llvm::Function *, 2>>
        CalleesCache;
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<llvm::Instruction *, 2>>
        IntraSuccsCache;
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<llvm::Instruction *, 2>>
        IntraPredsCache;
    llvm::DenseMap<const llvm::Function *,
                   llvm::SmallVector<llvm::Instruction *, 2>>
        StartPointsCache;
    llvm::DenseMap<const llvm::Function *,
                   llvm::SmallVector<llvm::Instruction *, 4>>
        ExitPointsCache;
    llvm::DenseMap<const llvm::Function *,
                   llvm::SmallVector<llvm::Instruction *, 4>>
        CallersCache;
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<llvm::Instruction *, 4>>
        CallToReturns;
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<llvm::Instruction *, 4>>
        ContinuationToCalls;
    llvm::DenseSet<const llvm::Function *> IndexedContFunctions;
    llvm::DenseMap<const llvm::Instruction *, uint32_t> InstRPO;
    llvm::DenseSet<const llvm::Function *> IndexedRPOFunctions;

    void computeFunctionRPO(llvm::Function &Fn) {
      if (Fn.empty()) {
        return;
      }
      std::vector<llvm::BasicBlock *> PostOrder;
      llvm::DenseSet<const llvm::BasicBlock *> Visited;
      if (Dir == dataflow::controlflow::FlowDirection::Forward) {
        struct Frame {
          llvm::BasicBlock *BB;
          llvm::succ_iterator It;
          llvm::succ_iterator End;
        };
        std::vector<Frame> Stack;
        auto VisitFrom = [&](llvm::BasicBlock *Root) {
          if (!Visited.insert(Root).second) {
            return;
          }
          Stack.push_back({Root, llvm::succ_begin(Root), llvm::succ_end(Root)});
          while (!Stack.empty()) {
            auto &Top = Stack.back();
            if (Top.It != Top.End) {
              llvm::BasicBlock *Succ = *Top.It++;
              if (Visited.insert(Succ).second) {
                Stack.push_back(
                    {Succ, llvm::succ_begin(Succ), llvm::succ_end(Succ)});
              }
            } else {
              PostOrder.push_back(Top.BB);
              Stack.pop_back();
            }
          }
        };
        VisitFrom(&Fn.getEntryBlock());
        for (auto &BB : Fn) {
          VisitFrom(&BB);
        }
        uint32_t Seq = 0;
        for (auto It = PostOrder.rbegin(); It != PostOrder.rend(); ++It) {
          for (auto &I : **It) {
            InstRPO.try_emplace(&I, Seq++);
          }
        }
      } else {
        struct BFrame {
          llvm::BasicBlock *BB;
          llvm::pred_iterator It;
          llvm::pred_iterator End;
        };
        std::vector<BFrame> BStack;
        auto BVisitFrom = [&](llvm::BasicBlock *Root) {
          if (!Visited.insert(Root).second) {
            return;
          }
          BStack.push_back(
              {Root, llvm::pred_begin(Root), llvm::pred_end(Root)});
          while (!BStack.empty()) {
            auto &Top = BStack.back();
            if (Top.It != Top.End) {
              llvm::BasicBlock *Pred = *Top.It++;
              if (Visited.insert(Pred).second) {
                BStack.push_back(
                    {Pred, llvm::pred_begin(Pred), llvm::pred_end(Pred)});
              }
            } else {
              PostOrder.push_back(Top.BB);
              BStack.pop_back();
            }
          }
        };
        for (auto &BB : Fn) {
          if (llvm::succ_empty(&BB) ||
              llvm::isa<llvm::ReturnInst>(BB.getTerminator())) {
            BVisitFrom(&BB);
          }
        }
        for (auto &BB : Fn) {
          BVisitFrom(&BB);
        }
        uint32_t Seq = 0;
        for (auto It = PostOrder.rbegin(); It != PostOrder.rend(); ++It) {
          for (auto IIt = (*It)->rbegin(); IIt != (*It)->rend(); ++IIt) {
            InstRPO.try_emplace(&*IIt, Seq++);
          }
        }
      }
    }

    uint32_t getInstRPO(const llvm::Instruction *Inst) {
      if (Inst == nullptr) {
        return 0;
      }
      auto *Fn = const_cast<llvm::Function *>(Inst->getFunction());
      if (Fn == nullptr) {
        return 0;
      }
      if (IndexedRPOFunctions.insert(Fn).second) {
        computeFunctionRPO(*Fn);
      }
      auto It = InstRPO.find(Inst);
      return It == InstRPO.end() ? 0u : It->second;
    }

    llvm::ArrayRef<llvm::Instruction *>
    getReturnSites(llvm::Instruction *Call) {
      auto It = ReturnSitesCache.find(Call);
      if (It != ReturnSitesCache.end()) {
        return It->second;
      }
      auto &Entry = ReturnSitesCache[Call];
      for (auto *Cont : ICF->getReturnSitesOfCallAt(Call)) {
        if (Cont != nullptr) {
          Entry.push_back(Cont);
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Function *> getCallees(llvm::Instruction *Call) {
      auto It = CalleesCache.find(Call);
      if (It != CalleesCache.end()) {
        return It->second;
      }
      auto &Entry = CalleesCache[Call];
      if (ICF != nullptr && Call != nullptr && ICF->isCallSite(Call)) {
        for (auto *Callee : ICF->getCalleesOfCallAt(Call)) {
          if (Callee != nullptr && !Callee->isDeclaration() &&
              !Callee->empty()) {
            Entry.push_back(Callee);
          }
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Instruction *>
    getStartPoints(llvm::Function *F) {
      auto It = StartPointsCache.find(F);
      if (It != StartPointsCache.end()) {
        return It->second;
      }
      auto &Entry = StartPointsCache[F];
      for (auto *Start : ICF->getStartPointsOf(F)) {
        if (Start != nullptr) {
          Entry.push_back(Start);
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Instruction *> getExitPoints(llvm::Function *F) {
      auto It = ExitPointsCache.find(F);
      if (It != ExitPointsCache.end()) {
        return It->second;
      }
      auto &Entry = ExitPointsCache[F];
      for (auto *Exit : ICF->getExitPointsOf(F)) {
        if (Exit != nullptr) {
          Entry.push_back(Exit);
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Instruction *> getCallers(llvm::Function *F) {
      auto It = CallersCache.find(F);
      if (It != CallersCache.end()) {
        return It->second;
      }
      auto &Entry = CallersCache[F];
      if (ICF != nullptr && F != nullptr) {
        for (auto *Caller : ICF->getCallersOf(F)) {
          if (Caller != nullptr) {
            Entry.push_back(Caller);
          }
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Instruction *>
    getForwardPreds(llvm::Instruction *Inst) {
      auto It = IntraPredsCache.find(Inst);
      if (It != IntraPredsCache.end()) {
        return It->second;
      }
      auto &Entry = IntraPredsCache[Inst];
      for (auto *Pred :
           ICF->getPredsOf(Inst, dataflow::controlflow::FlowDirection::Forward)) {
        if (Pred != nullptr) {
          Entry.push_back(Pred);
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Instruction *>
    getForwardSuccs(llvm::Instruction *Inst) {
      auto It = IntraSuccsCache.find(Inst);
      if (It != IntraSuccsCache.end()) {
        return It->second;
      }
      auto &Entry = IntraSuccsCache[Inst];
      for (auto *Succ :
           ICF->getSuccsOf(Inst, dataflow::controlflow::FlowDirection::Forward)) {
        if (Succ != nullptr) {
          Entry.push_back(Succ);
        }
      }
      return Entry;
    }

    llvm::ArrayRef<llvm::Instruction *>
    getCallsReturningTo(llvm::Instruction *Inst) {
      if (Inst != nullptr) {
        if (auto *Fn = Inst->getFunction()) {
          if (IndexedContFunctions.insert(Fn).second) {
            for (auto &BB : *Fn) {
              for (auto &I : BB) {
                if (ICF->isCallSite(&I)) {
                  for (auto *Cont : getReturnSites(&I)) {
                    ContinuationToCalls[Cont].push_back(&I);
                  }
                }
              }
            }
          }
        }
      }
      auto It = ContinuationToCalls.find(Inst);
      return It == ContinuationToCalls.end()
                 ? llvm::ArrayRef<llvm::Instruction *>{}
                 : llvm::ArrayRef<llvm::Instruction *>{It->second};
    }

    llvm::ArrayRef<llvm::Instruction *>
    getReturnsForCall(llvm::Instruction *CallInst) {
      auto It = CallToReturns.find(CallInst);
      if (It != CallToReturns.end()) {
        return It->second;
      }
      auto &Returns = CallToReturns[CallInst];
      for (auto *Callee : getCallees(CallInst)) {
        for (auto *RetInst : getExitPoints(Callee)) {
          Returns.push_back(RetInst);
        }
      }
      return Returns;
    }
  };

  void computeGenKill(
      llvm::Module *M,
      std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
      std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
      ResultTy *DF);

  void computePredecessors(const ContextKey &Key, CachedICFData &Cache,
                           dataflow::controlflow::FlowDirection Dir,
                           std::vector<ContextKey> &Out);

  void computeSuccessors(const ContextKey &Key, CachedICFData &Cache,
                         dataflow::controlflow::FlowDirection Dir,
                         std::vector<ContextKey> &Out);

  template <typename GenFn, typename KillFn, typename InitInFn,
            typename InitOutFn, typename MergePredFn, typename CompOutFn,
            typename EqualFn>
  std::unique_ptr<ResultTy> applyFromSeedsImpl(
      llvm::Module *M, const std::vector<ContextKey> &Seeds, const ICFG *ICF,
      const std::map<ContextKey, ContainerT> &SeedIns,
      dataflow::controlflow::FlowDirection Dir, GenFn &&computeGEN,
      KillFn &&computeKILL, InitInFn &&initializeIN,
      InitOutFn &&initializeOUT, MergePredFn &&mergePred,
      CompOutFn &&computeOUT, EqualFn &&equal, bool RunGenKill,
      bool PureComputeOut);
};

// ---- Header-only template implementation ----

template <unsigned K, typename ContainerT>
void CallStringInterProceduralDataFlowEngine<K, ContainerT>::computeGenKill(
    llvm::Module *M,
    std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
    std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
    ResultTy *DF) {
  for (auto &F : *M) {
    if (F.isDeclaration()) {
      continue;
    }
    for (auto &BB : F) {
      for (auto &I : BB) {
        computeGEN(&I, DF);
        computeKILL(&I, DF);
      }
    }
  }
}

template <unsigned K, typename ContainerT>
void CallStringInterProceduralDataFlowEngine<K, ContainerT>::computeSuccessors(
    const ContextKey &Key, CachedICFData &Cache,
    dataflow::controlflow::FlowDirection Dir, std::vector<ContextKey> &Result) {
  Result.clear();
  auto *Inst = Key.Inst;
  const auto &Ctx = Key.Ctx;

  if (Dir == dataflow::controlflow::FlowDirection::Backward) {
    if (Cache.ICF->isStartPoint(
            Inst, dataflow::controlflow::FlowDirection::Forward)) {
      if (!Ctx.empty()) {
        auto CallerCtx = Ctx;
        auto *CallInst = CallerCtx.pop_back();
        if (CallInst != nullptr) {
          Result.push_back({CallInst, std::move(CallerCtx)});
        }
      } else if (K == 0 && Cache.ICF != nullptr) {
        for (auto *CallInst : Cache.getCallers(Inst->getFunction())) {
          Result.push_back({CallInst, Ctx});
        }
      }
      return;
    }

    if (auto *Call = llvm::dyn_cast<llvm::CallBase>(Inst)) {
      for (auto *Cont : Cache.getReturnSites(Call)) {
        Result.push_back({Cont, Ctx});
      }
      return;
    }

    auto ContCtx = Ctx;
    llvm::Instruction *CallInstFromCtx = nullptr;
    if (!ContCtx.empty()) {
      CallInstFromCtx = ContCtx.pop_back();
    }

    llvm::SmallVector<llvm::Instruction *, 4> CallSites;
    if (CallInstFromCtx != nullptr) {
      CallSites.push_back(CallInstFromCtx);
    } else {
      for (auto *PredInst : Cache.getForwardPreds(Inst)) {
        if (llvm::isa<llvm::CallBase>(PredInst)) {
          for (auto *RetSite : Cache.getReturnSites(PredInst)) {
            if (RetSite == Inst) {
              CallSites.push_back(PredInst);
              break;
            }
          }
        }
      }
    }

    for (auto *CallSite : CallSites) {
      Context ExitCtx = Ctx;
      if (CallInstFromCtx == nullptr) {
        ExitCtx.push_back(CallSite);
      }
      for (auto *Callee : Cache.getCallees(CallSite)) {
        for (auto *Exit : Cache.getExitPoints(Callee)) {
          Result.push_back({Exit, ExitCtx});
        }
      }
    }

    if (CallInstFromCtx != nullptr) {
      for (auto *PredInst : Cache.getForwardPreds(Inst)) {
        if (PredInst != CallInstFromCtx) {
          Result.push_back({PredInst, Ctx});
        }
      }
      return;
    }

    for (auto *PredInst : Cache.getForwardPreds(Inst)) {
      Result.push_back({PredInst, Ctx});
    }
    return;
  }

  if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(Inst)) {
    if (!Ctx.empty()) {
      auto CallerCtx = Ctx;
      auto *CallInst = CallerCtx.pop_back();
      for (auto *Cont : Cache.getReturnSites(CallInst)) {
        Result.push_back({Cont, CallerCtx});
      }
    } else if (K == 0 && Cache.ICF != nullptr) {
      for (auto *CallInst : Cache.getCallers(Ret->getFunction())) {
        for (auto *Cont : Cache.getReturnSites(CallInst)) {
          Result.push_back({Cont, Ctx});
        }
      }
    }
    return;
  }

  auto Callees = Cache.getCallees(Inst);
  if (!Callees.empty()) {
    for (auto *SuccInst : Cache.getReturnSites(Inst)) {
      Result.push_back({SuccInst, Ctx});
    }

    Context CalleeCtx = Ctx;
    CalleeCtx.push_back(Inst);
    for (auto *Callee : Callees) {
      for (auto *Start : Cache.getStartPoints(Callee)) {
        Result.push_back({Start, CalleeCtx});
      }
    }
    return;
  }

  for (auto *SuccInst : Cache.getForwardSuccs(Inst)) {
    Result.push_back({SuccInst, Ctx});
  }
}

template <unsigned K, typename ContainerT>
void CallStringInterProceduralDataFlowEngine<K, ContainerT>::computePredecessors(
    const ContextKey &Key, CachedICFData &Cache,
    dataflow::controlflow::FlowDirection Dir, std::vector<ContextKey> &Result) {
  Result.clear();
  auto *Inst = Key.Inst;
  const auto &Ctx = Key.Ctx;

  if (Dir == dataflow::controlflow::FlowDirection::Backward) {
    if (auto *Call = llvm::dyn_cast<llvm::CallBase>(Inst)) {
      Context CalleeCtx = Ctx;
      CalleeCtx.push_back(Call);
      for (auto *Callee : Cache.getCallees(Call)) {
        for (auto *Start : Cache.getStartPoints(Callee)) {
          Result.push_back({Start, CalleeCtx});
        }
      }
      for (auto *Cont : Cache.getReturnSites(Call)) {
        Result.push_back({Cont, Ctx});
      }
      return;
    }

    if (Cache.ICF->isExitInst(
            Inst, dataflow::controlflow::FlowDirection::Forward)) {
      if (!Ctx.empty()) {
        auto CallerCtx = Ctx;
        auto *CallInst = CallerCtx.pop_back();
        for (auto *Cont : Cache.getReturnSites(CallInst)) {
          Result.push_back({Cont, CallerCtx});
        }
      } else if (K == 0 && Cache.ICF != nullptr) {
        for (auto *CallInst : Cache.getCallers(Inst->getFunction())) {
          for (auto *Cont : Cache.getReturnSites(CallInst)) {
            Result.push_back({Cont, Ctx});
          }
        }
      }
      return;
    }

    for (auto *PredInst : Cache.getForwardSuccs(Inst)) {
      Result.push_back({PredInst, Ctx});
    }
    return;
  }

  if (lotus::llvm_utils::isFunctionEntryInstruction(Inst)) {
    if (!Ctx.empty()) {
      auto CallerCtx = Ctx;
      auto *CallInst = CallerCtx.pop_back();
      if (CallInst != nullptr) {
        Result.push_back({CallInst, std::move(CallerCtx)});
      }
    } else if (K == 0 && Cache.ICF != nullptr) {
      for (auto *CallInst : Cache.getCallers(Inst->getFunction())) {
        Result.push_back({CallInst, Ctx});
      }
    }
    return;
  }

  for (auto *CallInst : Cache.getCallsReturningTo(Inst)) {
    auto Returns = Cache.getReturnsForCall(CallInst);
    if (Returns.empty()) {
      continue;
    }
    Context RetCtx = Ctx;
    RetCtx.push_back(CallInst);
    for (auto *RetInst : Returns) {
      Result.push_back({RetInst, RetCtx});
    }
  }

  for (auto *PredInst : Cache.getForwardPreds(Inst)) {
    Result.push_back({PredInst, Ctx});
  }
}

template <unsigned K, typename ContainerT>
std::unique_ptr<
    typename CallStringInterProceduralDataFlowEngine<K, ContainerT>::ResultTy>
CallStringInterProceduralDataFlowEngine<K, ContainerT>::applyForward(
    llvm::Function *Entry, const ICFG *ICF,
    std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
    std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
    std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
    std::function<void(llvm::Instruction *Inst, ContainerT &OUT)> initializeOUT,
    std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                       const Context &PredCtx, const Context &CurrentCtx,
                       ContainerT &IN, ResultTy *DF)>
        computeIN,
    std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                       ContainerT &OUT, ResultTy *DF)>
        computeOUT,
    std::function<bool(const ContainerT &, const ContainerT &)> equal) {
  assert(ICF != nullptr &&
         "CallStringInterProceduralDataFlowEngine::applyForward: "
         "ICF must not be null");
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }

  auto *Module = Entry->getParent();
  Context EmptyCtx;
  ContextKey EntryKey{&*Entry->getEntryBlock().begin(), EmptyCtx};
  std::vector<ContextKey> Seeds{EntryKey};
  std::map<ContextKey, ContainerT> SeedIns;
  return applyForwardFromSeeds(
      Module, Seeds, ICF, SeedIns, std::move(computeGEN),
      std::move(computeKILL), std::move(initializeIN), std::move(initializeOUT),
      std::move(computeIN), std::move(computeOUT), std::move(equal));
}

template <unsigned K, typename ContainerT>
std::unique_ptr<
    typename CallStringInterProceduralDataFlowEngine<K, ContainerT>::ResultTy>
CallStringInterProceduralDataFlowEngine<K, ContainerT>::applyBackward(
    llvm::Function *Entry, const ICFG *ICF,
    std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
    std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
    std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
    std::function<void(llvm::Instruction *Inst, ContainerT &OUT)> initializeOUT,
    std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                       const Context &PredCtx, const Context &CurrentCtx,
                       ContainerT &IN, ResultTy *DF)>
        computeIN,
    std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                       ContainerT &OUT, ResultTy *DF)>
        computeOUT,
    std::function<bool(const ContainerT &, const ContainerT &)> equal) {
  assert(ICF != nullptr &&
         "CallStringInterProceduralDataFlowEngine::applyBackward: "
         "ICF must not be null");
  if (Entry == nullptr || Entry->isDeclaration()) {
    return nullptr;
  }

  auto *Module = Entry->getParent();
  Context EmptyCtx;
  std::vector<ContextKey> Seeds;
  for (auto *Exit : ICF->getExitPointsOf(Entry)) {
    if (Exit != nullptr) {
      Seeds.push_back(ContextKey{Exit, EmptyCtx});
    }
  }
  std::map<ContextKey, ContainerT> SeedIns;
  return applyBackwardFromSeeds(
      Module, Seeds, ICF, SeedIns, std::move(computeGEN),
      std::move(computeKILL), std::move(initializeIN), std::move(initializeOUT),
      std::move(computeIN), std::move(computeOUT), std::move(equal));
}

template <unsigned K, typename ContainerT>
template <typename GenFn, typename KillFn, typename InitInFn,
          typename InitOutFn, typename MergePredFn, typename CompOutFn,
          typename EqualFn>
std::unique_ptr<
    typename CallStringInterProceduralDataFlowEngine<K, ContainerT>::ResultTy>
CallStringInterProceduralDataFlowEngine<K, ContainerT>::applyFromSeedsImpl(
    llvm::Module *M, const std::vector<ContextKey> &Seeds, const ICFG *ICF,
    const std::map<ContextKey, ContainerT> &SeedIns,
    dataflow::controlflow::FlowDirection Dir, GenFn &&computeGEN,
    KillFn &&computeKILL, InitInFn &&initializeIN, InitOutFn &&initializeOUT,
    MergePredFn &&mergePred, CompOutFn &&computeOUT, EqualFn &&equal,
    bool RunGenKill, bool PureComputeOut) {
  assert(ICF != nullptr && "CallStringInterProceduralDataFlowEngine::"
                           "applyFromSeedsImpl: ICF must not be null");
  if (M == nullptr || (Seeds.empty() && SeedIns.empty())) {
    return {};
  }

  auto DF = std::make_unique<ResultTy>();
  if (RunGenKill) {
    computeGenKill(M, computeGEN, computeKILL, DF.get());
  }

  CachedICFData Cache;
  Cache.ICF = ICF;
  Cache.Dir = Dir;

  struct NodeSlot {
    ContextKey Key;
    ContainerT *InPtr = nullptr;
    ContainerT *OutPtr = nullptr;
    uint32_t Depth = 0;
    uint32_t CtxId = 0;
    uint32_t InstRPO = 0;
    bool InQueue = false;
    bool Processed = false;
    bool HasSeed = false;
  };

  struct WorkItem {
    uint32_t Depth;
    uint32_t CtxId;
    uint32_t InstRPO;
    uint32_t SlotId;

    bool operator<(const WorkItem &Other) const {
      if (Depth != Other.Depth) {
        return Depth < Other.Depth;
      }
      if (CtxId != Other.CtxId) {
        return CtxId < Other.CtxId;
      }
      if (InstRPO != Other.InstRPO) {
        return InstRPO > Other.InstRPO;
      }
      return SlotId > Other.SlotId;
    }
  };

  std::deque<NodeSlot> Slots;
  std::unordered_map<ContextKey, uint32_t, ContextKeyHash> KeyToSlot;
  std::unordered_map<Context, uint32_t> CtxToId;
  uint32_t NextCtxId = 0;
  std::unordered_map<uint32_t, const ContainerT *> SeedValBySlot;
  std::priority_queue<WorkItem> Queue;

  auto GetOrInitSlot = [&](const ContextKey &Key) -> uint32_t {
    auto Res = KeyToSlot.emplace(Key, static_cast<uint32_t>(Slots.size()));
    if (Res.second) {
      bool NewlyInserted = false;
      auto Pair = DF->ensureStoragePair(Key, NewlyInserted);
      if (NewlyInserted) {
        initializeIN(Key.Inst, *Pair.first);
        initializeOUT(Key.Inst, *Pair.second);
      }
      auto CIt = CtxToId.try_emplace(Key.Ctx, NextCtxId);
      if (CIt.second) {
        ++NextCtxId;
      }
      Slots.push_back(NodeSlot{Key, Pair.first, Pair.second,
                               static_cast<uint32_t>(Key.Ctx.size()),
                               CIt.first->second, Cache.getInstRPO(Key.Inst),
                               false, false, false});
    }
    return Res.first->second;
  };

  auto EnqueueSlot = [&](uint32_t SlotId) {
    NodeSlot &Slot = Slots[SlotId];
    if (!Slot.InQueue) {
      Slot.InQueue = true;
      Queue.push(WorkItem{Slot.Depth, Slot.CtxId, Slot.InstRPO, SlotId});
    }
  };

  for (const auto &Seed : Seeds) {
    EnqueueSlot(GetOrInitSlot(Seed));
  }
  for (const auto &Seed : SeedIns) {
    uint32_t SlotId = GetOrInitSlot(Seed.first);
    Slots[SlotId].HasSeed = true;
    SeedValBySlot[SlotId] = &Seed.second;
    *Slots[SlotId].InPtr = Seed.second;
    EnqueueSlot(SlotId);
  }

  std::vector<ContextKey> NeighborKeys;
  std::vector<uint32_t> NeighborSlots;
  ContainerT NewIn;
  ContainerT OldOut;

  while (!Queue.empty()) {
    const uint32_t CurId = Queue.top().SlotId;
    Queue.pop();
    NodeSlot &CurSlot = Slots[CurId];
    CurSlot.InQueue = false;

    const bool FirstProcess = !CurSlot.Processed;
    CurSlot.Processed = true;

    const ContextKey CurrentKey = CurSlot.Key;
    ContainerT *InPtr = CurSlot.InPtr;
    ContainerT *OutPtr = CurSlot.OutPtr;

    computePredecessors(CurrentKey, Cache, Dir, NeighborKeys);
    NeighborSlots.clear();
    NeighborSlots.reserve(NeighborKeys.size());
    for (const auto &PredKey : NeighborKeys) {
      NeighborSlots.push_back(GetOrInitSlot(PredKey));
    }

    if (CurSlot.HasSeed) {
      NewIn = *SeedValBySlot[CurId];
      for (size_t I = 0; I < NeighborKeys.size(); ++I) {
        mergePred(CurrentKey.Inst, NeighborKeys[I].Inst, NeighborKeys[I].Ctx,
                  CurrentKey.Ctx, *Slots[NeighborSlots[I]].OutPtr, NewIn,
                  /*FirstPred=*/false, DF.get());
      }
    } else if (NeighborKeys.empty()) {
      initializeIN(CurrentKey.Inst, NewIn);
    } else {
      for (size_t I = 0; I < NeighborKeys.size(); ++I) {
        mergePred(CurrentKey.Inst, NeighborKeys[I].Inst, NeighborKeys[I].Ctx,
                  CurrentKey.Ctx, *Slots[NeighborSlots[I]].OutPtr, NewIn,
                  /*FirstPred=*/(I == 0), DF.get());
      }
    }

    const bool InChanged = !equal(NewIn, *InPtr);
    if (InChanged) {
      std::swap(*InPtr, NewIn);
    }

    bool OutChanged = false;
    if (FirstProcess) {
      computeOUT(CurrentKey.Inst, CurrentKey.Ctx, *InPtr, *OutPtr, DF.get());
      OutChanged = true;
    } else if (!PureComputeOut || InChanged) {
      OldOut = *OutPtr;
      computeOUT(CurrentKey.Inst, CurrentKey.Ctx, *InPtr, *OutPtr, DF.get());
      OutChanged = !equal(*OutPtr, OldOut);
    }

    if (FirstProcess || OutChanged || InChanged) {
      computeSuccessors(CurrentKey, Cache, Dir, NeighborKeys);
      for (const auto &SuccKey : NeighborKeys) {
        EnqueueSlot(GetOrInitSlot(SuccKey));
      }
    }
  }

  return DF;
}

template <unsigned K, typename ContainerT>
std::unique_ptr<
    typename CallStringInterProceduralDataFlowEngine<K, ContainerT>::ResultTy>
CallStringInterProceduralDataFlowEngine<K, ContainerT>::applyForwardFromSeeds(
    llvm::Module *M, const std::vector<ContextKey> &Seeds, const ICFG *ICF,
    const std::map<ContextKey, ContainerT> &SeedIns,
    std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
    std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
    std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
    std::function<void(llvm::Instruction *Inst, ContainerT &OUT)> initializeOUT,
    std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                       const Context &PredCtx, const Context &CurrentCtx,
                       ContainerT &IN, ResultTy *DF)>
        computeIN,
    std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                       ContainerT &OUT, ResultTy *DF)>
        computeOUT,
    std::function<bool(const ContainerT &, const ContainerT &)> equal) {
  auto MergeAdapter = [&](llvm::Instruction *Inst,
                          llvm::Instruction *PredInst, const Context &PredCtx,
                          const Context &CurrentCtx, const ContainerT &,
                          ContainerT &IN, bool FirstPred, ResultTy *DF) {
    if (FirstPred) {
      initializeIN(Inst, IN);
    }
    computeIN(Inst, PredInst, PredCtx, CurrentCtx, IN, DF);
  };
  auto OutAdapter = [&](llvm::Instruction *Inst, const Context &Ctx,
                        const ContainerT &, ContainerT &OUT, ResultTy *DF) {
    computeOUT(Inst, Ctx, OUT, DF);
  };
  return applyFromSeedsImpl(
      M, Seeds, ICF, SeedIns, dataflow::controlflow::FlowDirection::Forward,
      computeGEN, computeKILL, initializeIN, initializeOUT, MergeAdapter,
      OutAdapter, equal, /*RunGenKill=*/true, /*PureComputeOut=*/false);
}

template <unsigned K, typename ContainerT>
std::unique_ptr<
    typename CallStringInterProceduralDataFlowEngine<K, ContainerT>::ResultTy>
CallStringInterProceduralDataFlowEngine<K, ContainerT>::applyBackwardFromSeeds(
    llvm::Module *M, const std::vector<ContextKey> &Seeds, const ICFG *ICF,
    const std::map<ContextKey, ContainerT> &SeedIns,
    std::function<void(llvm::Instruction *, ResultTy *)> computeGEN,
    std::function<void(llvm::Instruction *, ResultTy *)> computeKILL,
    std::function<void(llvm::Instruction *Inst, ContainerT &IN)> initializeIN,
    std::function<void(llvm::Instruction *Inst, ContainerT &OUT)> initializeOUT,
    std::function<void(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                       const Context &PredCtx, const Context &CurrentCtx,
                       ContainerT &IN, ResultTy *DF)>
        computeIN,
    std::function<void(llvm::Instruction *Inst, const Context &Ctx,
                       ContainerT &OUT, ResultTy *DF)>
        computeOUT,
    std::function<bool(const ContainerT &, const ContainerT &)> equal) {
  auto MergeAdapter = [&](llvm::Instruction *Inst,
                          llvm::Instruction *PredInst, const Context &PredCtx,
                          const Context &CurrentCtx, const ContainerT &,
                          ContainerT &IN, bool FirstPred, ResultTy *DF) {
    if (FirstPred) {
      initializeIN(Inst, IN);
    }
    computeIN(Inst, PredInst, PredCtx, CurrentCtx, IN, DF);
  };
  auto OutAdapter = [&](llvm::Instruction *Inst, const Context &Ctx,
                        const ContainerT &, ContainerT &OUT, ResultTy *DF) {
    computeOUT(Inst, Ctx, OUT, DF);
  };
  return applyFromSeedsImpl(
      M, Seeds, ICF, SeedIns, dataflow::controlflow::FlowDirection::Backward,
      computeGEN, computeKILL, initializeIN, initializeOUT, MergeAdapter,
      OutAdapter, equal, /*RunGenKill=*/true, /*PureComputeOut=*/false);
}

} // namespace dataflow


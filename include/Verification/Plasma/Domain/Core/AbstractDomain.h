//===-- Verification/Plasma/Domain/AbstractDomain.h -------------------------===//
//
// Minimal abstract domain interface for Plasma's regex interpreter.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace llvm {
class Value;
} // namespace llvm

namespace lotus {
namespace plasma {

/// Result of isEqBottom or isSubsetEq when the check may
/// over-approximate inputs. getLhs/getRhs are the (possibly altered) states
/// used for the check; isTrueForAbstraction() is the boolean result.
template <typename StateT> struct ResultForAlteredInputs {
  StateT lhs;
  StateT rhs;
  bool result = false;
  bool abstracted = false;

  ResultForAlteredInputs() = default;
  ResultForAlteredInputs(StateT l, StateT r, bool res = false,
                         bool abstracted = false)
      : lhs(std::move(l)), rhs(std::move(r)), result(res),
        abstracted(abstracted) {}

  const StateT &getLhs() const { return lhs; }
  const StateT &getRhs() const { return rhs; }
  bool isTrueForAbstraction() const { return result; }
  bool wasAbstracted() const { return abstracted; }
  bool wasAbstractedInputs() const { return abstracted; }
};

template <typename LabelT, typename StateT> class AbstractDomain {
public:
  using Label = LabelT;
  using State = StateT;
  using SubsetEqResult = ResultForAlteredInputs<State>;
  using EqBottomResult =
      ResultForAlteredInputs<State>; // lhs = altered pred, rhs unused

  virtual ~AbstractDomain() = default;

  virtual State top() const = 0;
  virtual State bottom() const = 0;
  virtual bool isBottom(const State &s) const = 0;
  virtual bool isTop(const State &s) const { return leq(top(), s); }

  virtual bool isBottomLiteral(const State &s) const { return isBottom(s); }

  /// Over-approximation for fluid abstraction: α(s) ⊇ s. Default: identity.
  virtual State alpha(const State &s) const { return s; }

  /// Equality-to-bottom check (may over-approximate for termination). Default:
  /// isBottom(s).
  virtual bool isEqBottom(const State &s) const { return isBottom(s); }

  virtual EqBottomResult isEqBottomResult(const State &s) const {
    return EqBottomResult(s, s, isBottom(s), false);
  }

  virtual bool leq(const State &a, const State &b) const = 0;

  /// Equality for cache key lookup (e.g. FixpointLoopSummarizer). Default:
  /// leq(a,b) && leq(b,a).
  virtual bool equal(const State &a, const State &b) const {
    return leq(a, b) && leq(b, a);
  }

  virtual SubsetEqResult subsetEq(const State &subset,
                                  const State &superset) const {
    return SubsetEqResult(subset, superset, leq(subset, superset), false);
  }

  virtual State join(const State &a, const State &b) const = 0;
  virtual State widen(const State &previous, const State &next) const = 0;

  /// Widening with static sorted thresholds (defaults to standard widen).
  virtual State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const {
    (void)thresholds;
    return widen(previous, next);
  }

  /// Narrowing (descending iteration refinement). Default: no-op (previous).
  virtual State narrow(const State &previous, const State &next) const {
    (void)next;
    return previous;
  }
  /// Narrowing with static sorted thresholds (defaults to standard narrow).
  virtual State
  narrowWithThresholds(const State &previous, const State &next,
                       const std::vector<int64_t> &thresholds) const {
    (void)thresholds;
    return narrow(previous, next);
  }
  virtual bool supportsNarrowing() const { return false; }

  /// True for domains whose widening interpolates directly from the first
  /// ascending step (e.g., Gauge domain introducing loop counters immediately).
  virtual bool prefersImmediateInterpolationWidening() const { return false; }

  /// True iff `post` supports splitting a block segment `[segmentStart, term)`
  /// from its terminator edge `[term, nullptr)` (allows O(E) switch/branch
  /// fanout without repeating body transfer per successor).
  virtual bool supportsSplitBlockTransfer() const { return true; }

  /// Meet (greatest lower bound); used e.g. by ReUseSupersetCallSummarizer.
  /// Default: return \p a (override for domains that support meet).
  virtual State meet(const State &a, const State &b) const {
    (void)b;
    return a;
  }
  /// Whether meet() is a real greatest-lower-bound operation for this domain.
  virtual bool supportsMeet() const { return false; }

  /// Transfer function for a literal transition label.
  virtual State post(const Label &t, const State &in) const = 0;

  /// Whether backwardPost() implements non-trivial backward refinement.
  virtual bool supportsBackwardPost() const { return false; }

  /// Sound backward transfer (pre-image refinement): refines \p preInvariant
  /// using target \p postState after transition \p t. Default: identity.
  virtual State backwardPost(const Label &t, const State &preInvariant,
                             const State &postState) const {
    (void)t;
    (void)postState;
    return preInvariant;
  }

  /// State after entering a call (caller state projected to callee context).
  /// Used for interprocedural interpretation at ReturnSummary edges.
  virtual State postCall(const Label &t, const State &callerState) const {
    (void)t;
    return postCall(callerState);
  }
  virtual State postCall(const State &callerState) const { return callerState; }

  /// State after return: combine caller state with callee summary.
  /// Default: join(callerState, summary); override for precise return handling.
  virtual State postReturn(const Label &t, const State &callerState,
                           const State &calleeSummary) const {
    (void)t;
    return postReturn(callerState, calleeSummary);
  }
  virtual State postReturn(const State &callerState,
                           const State &calleeSummary) const {
    return join(callerState, calleeSummary);
  }

  /// Optional polymorphic variable-management & state-compaction hooks for
  /// generic engines (WTO dead-variable pruning, call-summary canonicalization,
  /// and wrappers like StatsWrapperDomain / CompoundDomain).
  virtual bool supportsForget() const { return false; }
  virtual State forgetVars(State s,
                           const std::vector<const llvm::Value *> &vars) const {
    (void)vars;
    return s;
  }

  virtual bool supportsProject() const { return false; }
  virtual State projectVars(State s,
                            const std::set<const llvm::Value *> &keep) const {
    (void)keep;
    return s;
  }

  virtual bool supportsRename() const { return false; }
  virtual State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    (void)names;
    return s;
  }

  virtual bool supportsExpand() const { return false; }
  virtual State expandVar(State s, const llvm::Value *var,
                          const llvm::Value *newVar) const {
    (void)var;
    (void)newVar;
    return s;
  }

  virtual bool supportsMinimize() const { return false; }
  virtual State minimizeState(State s) const { return s; }
};

} // namespace plasma
} // namespace lotus


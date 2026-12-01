//===-- Verification/Sifa/Domain/IDomain.h --------------------------------===//
//
// Abstract domain interface for Sifa.
//
// Unlike classical abstract interpretation, Sifa domains may work with
// arbitrary state representations and over-approximate on demand (alpha,
// relation checks). ResultForAlteredInputs carries possibly abstracted inputs.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/Domain/Core/AbstractDomain.h"

namespace lotus {
namespace sifa {

/// Abstract domain for Symbolic Interpretation with Fluid Abstractions (Sifa).
/// Operators work with any state; abstraction (alpha) is applied when the
/// fluid policy requests it.
template <typename StateT> class IDomain {
public:
  using State = StateT;
  using Result = ResultForAlteredInputs<State>;

  virtual ~IDomain() = default;

  /// Join: over-approximation of union (logical disjunction). (p1 ∨ p2) → j.
  virtual State join(const State &lhs, const State &rhs) const = 0;

  /// Widening: ensures fixpoint in finite iterations on infinite sequences.
  virtual State widen(const State &oldState, const State &widenWith) const = 0;

  /// Check unsatisfiability (equiv. false). May over-approximate input.
  virtual Result isEqBottom(const State &pred) const = 0;

  /// Check subset: subset ⊆ superset. May over-approximate both inputs.
  virtual Result isSubsetEq(const State &subset,
                            const State &superset) const = 0;

  /// Abstraction: over-approximate state (∀ p : p → α(p)). Ideally idempotent.
  virtual State alpha(const State &pred) const = 0;
};

} // namespace sifa
} // namespace lotus


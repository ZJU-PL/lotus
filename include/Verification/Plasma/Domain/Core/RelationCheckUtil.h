//===-- Verification/Plasma/Domain/RelationCheckUtil.h ----------------------===//
//
// Relation checks isEqBottom / isSubsetEq.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/IDomain.h"
#include "Verification/Plasma/Domain/Core/SymbolicTools.h"

namespace lotus {
namespace plasma {

template <typename LabelT, typename StateT> class RelationCheckUtil {
public:
  using Domain = AbstractDomain<LabelT, StateT>;
  using State = StateT;
  using Result = ResultForAlteredInputs<State>;
  using Tools = SymbolicTools<LabelT, StateT>;

  static Result isEqBottom_SolverAlphaSolver(const Tools &,
                                             const Domain &domain,
                                             const State &s) {
    return isEqBottom_SolverAlphaSolver(domain, s);
  }
  static Result isEqBottom_SolverAlphaSolver(const Domain &domain,
                                             const State &s) {
    Result r(s, domain.bottom(), domain.isBottom(s), false);
    return r;
  }
  
  static Result isSubsetEq_SolverAlphaSolver(const Tools &,
                                             const Domain &domain,
                                             const State &subset,
                                             const State &superset) {
    return isSubsetEq_SolverAlphaSolver(domain, subset, superset);
  }
  static Result isSubsetEq_SolverAlphaSolver(const Domain &domain,
                                             const State &subset,
                                             const State &superset) {
    Result r(subset, superset, domain.leq(subset, superset), false);
    return r;
  }

  /// Convenience aliases (same as *_SolverAlphaSolver in lotus).
  static Result isEqBottom(const Domain &domain, const State &s) {
    return isEqBottom_SolverAlphaSolver(domain, s);
  }
  static Result isSubsetEq(const Domain &domain, const State &subset,
                           const State &superset) {
    return isSubsetEq_SolverAlphaSolver(domain, subset, superset);
  }
};

} // namespace plasma
} // namespace lotus


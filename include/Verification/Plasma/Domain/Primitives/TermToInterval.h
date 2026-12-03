//===-- Verification/Plasma/Domain/TermToInterval.h -------------------------===//
//
// Term/Value to interval conversion.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"

#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace lotus {
namespace plasma {

struct TermToInterval {
  static constexpr unsigned kMaxRecursionDepth = 64;

  static Interval evaluate(
      const llvm::Value *V,
      const std::unordered_map<const llvm::Value *, Interval> &varToInterval) {
    std::unordered_set<const llvm::Value *> visiting;
    return evaluateImpl(V, varToInterval, visiting, 0);
  }
  template <typename Term>
  static Interval evaluate(const Term &,
                           const std::unordered_map<const void *, Interval> &) {
    throw std::runtime_error(
        "TermToInterval::evaluate(SMT): SMT-only; use evaluate(Value*, ...).");
  }

private:
  static Interval evaluateImpl(
      const llvm::Value *V,
      const std::unordered_map<const llvm::Value *, Interval> &varToInterval,
      std::unordered_set<const llvm::Value *> &visiting, unsigned depth) {
    if (!V)
      return Interval::top();
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
      if (C->getBitWidth() > 64)
        return Interval::top();
      int64_t val =
          C->getBitWidth() == 1 ? (C->isZero() ? 0 : 1) : C->getSExtValue();
      Interval i;
      i.lo = val;
      i.hi = val;
      i.isBottom_ = false;
      return i;
    }
    auto it = varToInterval.find(V);
    if (it != varToInterval.end())
      return it->second;

    if (depth >= kMaxRecursionDepth)
      return Interval::top();
    if (!visiting.insert(V).second)
      return Interval::top();

    struct VisitGuard {
      std::unordered_set<const llvm::Value *> &set;
      const llvm::Value *val;
      ~VisitGuard() { set.erase(val); }
    } guard{visiting, V};

    if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
      // Reuse the LLVM ConstantRange transfer so this helper has the same
      // machine-width, signed/unsigned, poison-safe arithmetic as the native
      // Plasma domains.  The recursive callback supplies intervals for operands.
      if (auto scalar = machine_integer::transfer(
              *I, [&](const llvm::Value *operand) {
                return evaluateImpl(operand, varToInterval, visiting,
                                    depth + 1);
              }))
        return *scalar;

      if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(I)) {
        const Interval condition =
            evaluateImpl(select->getCondition(), varToInterval, visiting,
                         depth + 1);
        const Interval trueValue =
            evaluateImpl(select->getTrueValue(), varToInterval, visiting,
                         depth + 1);
        const Interval falseValue =
            evaluateImpl(select->getFalseValue(), varToInterval, visiting,
                         depth + 1);
        if (condition.isBottom() || trueValue.isBottom() ||
            falseValue.isBottom())
          return Interval::bottom();
        if (condition.isPoint() && condition.lo)
          return *condition.lo == 0 ? falseValue : trueValue;
        return trueValue.join(falseValue);
      }

      if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(I)) {
        Interval result = Interval::bottom();
        for (const llvm::Value *incoming : phi->incoming_values()) {
          Interval inc =
              evaluateImpl(incoming, varToInterval, visiting, depth + 1);
          result = result.isBottom() ? inc : result.join(inc);
        }
        return result.isBottom() ? Interval::top() : result;
      }
    }
    return Interval::top();
  }
};

} // namespace plasma
} // namespace lotus


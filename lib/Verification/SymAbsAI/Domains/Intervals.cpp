#include "Verification/SymAbsAI/Domains/Intervals.h"

#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/ParamStrategy.h"
// #include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <algorithm>

#include <z3++.h>

using namespace symabs_ai;
using namespace domains;
using std::unique_ptr;

void Interval::havoc() {
  Bottom_ = false;
  Lower_ = Min_;
  Upper_ = Max_;
}

bool Interval::isTop() const { return (Lower_ == Min_) && (Upper_ == Max_); }

bool Interval::joinWith(const AbstractValue &av_other) {
  auto other = dynamic_cast<const Interval &>(av_other);

  if (other.isBottom())
    return false;

  if (Bottom_) {
    Bottom_ = false;
    Lower_ = other.Lower_;
    Upper_ = other.Upper_;
    assert(checkValid());
    return true;
  } else {
    if (other.Lower_ < Lower_ || other.Upper_ > Upper_) {
      Lower_ = std::min(other.Lower_, Lower_);
      Upper_ = std::max(other.Upper_, Upper_);
      assert(checkValid());
      return true;
    }
    return false;
  }
}

bool Interval::meetWith(const AbstractValue &av_other) {
  auto other = dynamic_cast<const Interval &>(av_other);

  if (Bottom_)
    return false;
  if (other.Bottom_) {
    Bottom_ = true;
    Lower_ = 0;
    Upper_ = 0;
    assert(checkValid());
    return true;
  }
  if (other.Lower_ > Lower_ || other.Upper_ < Upper_) {
    Lower_ = std::max(other.Lower_, Lower_);
    Upper_ = std::min(other.Upper_, Upper_);
    if (!checkValid()) {
      Bottom_ = true;
      Lower_ = 0;
      Upper_ = 0;
    }
    assert(checkValid());
    return true;
  }
  return false;
}

bool Interval::updateWith(const ConcreteState &cstate) {
  int64_t val = (int64_t)cstate[Value_];
  if (Bottom_) {
    Bottom_ = false;
    Lower_ = val;
    Upper_ = val;
    assert(checkValid());
    return true;
  } else {
    if (val < Lower_) {
      Lower_ = val;
      assert(checkValid());
      return true;
    }
    if (val > Upper_) {
      Upper_ = val;
      assert(checkValid());
      return true;
    }
    // no change to bounds
    return false;
  }
}

z3::expr Interval::toFormula(const ValueMapping &vmap,
                             z3::context &zctx) const {
  z3::expr result = zctx.bool_val(true);

  if (Bottom_) {
    result = zctx.bool_val(false);
  } else if (isTop()) {
    // not really necessary but maybe easier to read
    result = zctx.bool_val(true);
  } else {
    unsigned bw = FunctionContext_.sortForType(Value_->getType()).bv_size();
    z3::expr l = zctx.bv_val((int64_t)Lower_, bw);
    z3::expr u = zctx.bv_val((int64_t)Upper_, bw);
    result = ((vmap[Value_] >= l) && (vmap[Value_] <= u));
  }
  return result;
}

int64_t Interval::getLowerBound() const {
  assert(!isBottom());
  return Lower_;
}

int64_t Interval::getUpperBound() const {
  assert(!isBottom());
  return Upper_;
}

// TODO: this function is needed for the @BilateralAnalyzer.cpp, but it seems not all abstract domains
// implement this function.
void Interval::abstractConsequence(const AbstractValue &av_other) {
  auto other = dynamic_cast<const Interval &>(av_other);
  if (Bottom_)
    return;

  uint64_t delta_l =
      static_cast<uint64_t>(Lower_) - static_cast<uint64_t>(other.Lower_);
  // positive as Lower_ >= other.Lower_
  uint64_t delta_u =
      static_cast<uint64_t>(other.Upper_) - static_cast<uint64_t>(Upper_);
  // positive as Upper_ <= other.Upper_

  Lower_ = static_cast<int64_t>(static_cast<uint64_t>(Lower_) - (delta_l / 2));
  Upper_ = static_cast<int64_t>(static_cast<uint64_t>(Upper_) + (delta_u / 2));
  assert(checkValid());
}

void Interval::prettyPrint(PrettyPrinter &out) const {
  out << Value_ << pp::rightarrow;

  if (isTop()) {
    out << pp::top;
  } else if (isBottom()) {
    out << pp::bottom;
  } else {
    out << "[" << Lower_ << ", " << Upper_ << "]";
  }
}

void Interval::resetToBottom() {
  Lower_ = 0;
  Upper_ = 0;
  PrevLower_ = Min_;
  PrevUpper_ = Max_;
  Bottom_ = true;
}

bool Interval::isJoinableWith(const AbstractValue &other) const {
  if (auto *other_val = dynamic_cast<const Interval *>(&other)) {
    if (other_val->Value_ == Value_) {
      return true;
    }
  }
  return false;
}

void Interval::widen() {
  if (isBottom() || isTop()) {
    PrevLower_ = Lower_;
    PrevUpper_ = Upper_;
    return;
  }

  // If lower bound is still monotonically increasing (>=), keep it.
  // Otherwise we lost precision on that side -> send it to -inf.
  if (Lower_ < PrevLower_)
    Lower_ = Min_;

  // If upper bound is still monotonically decreasing (<=), keep it.
  // Otherwise send to +inf.
  if (Upper_ > PrevUpper_)
    Upper_ = Max_;

  PrevLower_ = Lower_;
  PrevUpper_ = Upper_;
}

bool Interval::trySolverGuidedWiden(const ValueMapping &vmap,
                                    z3::context &zctx,
                                    const SolverProbeFn &probeAndUpdate,
                                    bool &timedOut) {
  if (isBottom() || isTop()) {
    PrevLower_ = Lower_;
    PrevUpper_ = Upper_;
    return true;
  }

  const unsigned bw = FunctionContext_.sortForType(Value_->getType()).bv_size();
  if (bw <= 2 || bw > 64)
    return false;

  const bool widenLower = (Lower_ < PrevLower_) && (Lower_ > Min_);
  const bool widenUpper = (Upper_ > PrevUpper_) && (Upper_ < Max_);
  if (!widenLower && !widenUpper) {
    PrevLower_ = Lower_;
    PrevUpper_ = Upper_;
    return true;
  }

  using i128 = __int128;
  z3::expr var = vmap[Value_];
  auto bvConst = [&](int64_t v) -> z3::expr { return zctx.bv_val(v, bw); };
  constexpr int kMaxBinarySteps = 32;

  if (widenUpper && Upper_ < Max_) {
    const z3::check_result maxAns = probeAndUpdate(var == bvConst(Max_));
    if (maxAns == z3::unknown) {
      timedOut = true;
      return false;
    }
    if (maxAns == z3::unsat) {
      i128 lo = Upper_;
      i128 hi = static_cast<i128>(Max_) - 1;
      if (lo < 0) {
        const z3::check_result gt0 = probeAndUpdate(z3::sgt(var, bvConst(0)));
        if (gt0 == z3::unknown) {
          timedOut = true;
          return false;
        }
        if (gt0 == z3::unsat) {
          hi = 0;
          const z3::check_result eq0 = probeAndUpdate(var == bvConst(0));
          if (eq0 == z3::unknown) {
            timedOut = true;
            return false;
          }
          if (eq0 == z3::sat) {
            lo = std::max(lo, static_cast<i128>(Upper_));
          } else {
            hi = -1;
            if (lo < hi) {
              const z3::check_result eqNeg1 = probeAndUpdate(var == bvConst(-1));
              if (eqNeg1 == z3::unknown) {
                timedOut = true;
                return false;
              }
              if (eqNeg1 == z3::sat)
                lo = std::max(lo, static_cast<i128>(Upper_));
              else
                hi = -2;
            }
          }
        } else {
          lo = std::max(lo, static_cast<i128>(Upper_));
        }
      }
      if (lo < hi) {
        i128 step = 8;
        while (lo + step <= hi) {
          const int64_t cand = static_cast<int64_t>(lo + step);
          const z3::check_result r =
              probeAndUpdate(z3::sge(var, bvConst(cand)));
          if (r == z3::unknown) {
            timedOut = true;
            return false;
          }
          if (r == z3::unsat) {
            hi = static_cast<i128>(cand) - 1;
            break;
          }
          lo = std::max(lo, static_cast<i128>(Upper_));
          if (step > (hi - lo) / 4 + 1)
            break;
          step *= 8;
        }
        int steps = 0;
        while (lo < hi && steps < kMaxBinarySteps) {
          ++steps;
          const i128 mid = lo + (hi - lo + 1) / 2;
          const z3::check_result r = probeAndUpdate(
              z3::sge(var, bvConst(static_cast<int64_t>(mid))));
          if (r == z3::unknown) {
            timedOut = true;
            return false;
          }
          if (r == z3::sat)
            lo = std::max(lo, static_cast<i128>(Upper_));
          else
            hi = mid - 1;
        }
        if (lo < hi && hi >= Upper_)
          Upper_ = static_cast<int64_t>(hi);
      }
    }
  }

  if (widenLower && Lower_ > Min_) {
    const z3::check_result minAns = probeAndUpdate(var == bvConst(Min_));
    if (minAns == z3::unknown) {
      timedOut = true;
      return false;
    }
    if (minAns == z3::unsat) {
      i128 lo = static_cast<i128>(Min_) + 1;
      i128 hi = Lower_;
      if (hi > 0) {
        const z3::check_result lt0 = probeAndUpdate(z3::slt(var, bvConst(0)));
        if (lt0 == z3::unknown) {
          timedOut = true;
          return false;
        }
        if (lt0 == z3::unsat) {
          lo = 0;
          const z3::check_result eq0 = probeAndUpdate(var == bvConst(0));
          if (eq0 == z3::unknown) {
            timedOut = true;
            return false;
          }
          if (eq0 == z3::sat) {
            hi = std::min(hi, static_cast<i128>(Lower_));
          } else {
            lo = 1;
            if (lo < hi) {
              const z3::check_result eq1 = probeAndUpdate(var == bvConst(1));
              if (eq1 == z3::unknown) {
                timedOut = true;
                return false;
              }
              if (eq1 == z3::sat)
                hi = std::min(hi, static_cast<i128>(Lower_));
              else
                lo = 2;
            }
          }
        } else {
          hi = std::min(hi, static_cast<i128>(Lower_));
        }
      }
      if (lo < hi) {
        i128 step = 8;
        while (hi - step >= lo) {
          const int64_t cand = static_cast<int64_t>(hi - step);
          const z3::check_result r =
              probeAndUpdate(z3::sle(var, bvConst(cand)));
          if (r == z3::unknown) {
            timedOut = true;
            return false;
          }
          if (r == z3::unsat) {
            lo = static_cast<i128>(cand) + 1;
            break;
          }
          hi = std::min(hi, static_cast<i128>(Lower_));
          if (step > (hi - lo) / 4 + 1)
            break;
          step *= 8;
        }
        int steps = 0;
        while (lo < hi && steps < kMaxBinarySteps) {
          ++steps;
          const i128 mid = lo + (hi - lo) / 2;
          const z3::check_result r = probeAndUpdate(
              z3::sle(var, bvConst(static_cast<int64_t>(mid))));
          if (r == z3::unknown) {
            timedOut = true;
            return false;
          }
          if (r == z3::sat)
            hi = std::min(hi, static_cast<i128>(Lower_));
          else
            lo = mid + 1;
        }
        if (lo < hi && lo <= Lower_)
          Lower_ = static_cast<int64_t>(lo);
      }
    }
  }

  assert(checkValid());
  PrevLower_ = Lower_;
  PrevUpper_ = Upper_;
  return true;
}

int64_t ThresholdInterval::getUpperThreshold(int64_t i) {
  for (auto it = Thresholds_.begin(); it < Thresholds_.end(); ++it) {
    if (*it >= i)
      return *it;
  }
  return Max_;
}

int64_t ThresholdInterval::getLowerThreshold(int64_t i) {
  for (auto it = Thresholds_.rbegin(); it < Thresholds_.rend(); ++it) {
    if (*it <= i)
      return *it;
  }
  return Min_;
}

bool ThresholdInterval::joinWith(const AbstractValue &av_other) {
  assert(isJoinableWith(av_other));
  bool changed = Interval::joinWith(av_other);
  if (changed && Lower_ != Upper_) {
    Lower_ = getLowerThreshold(Lower_);
    Upper_ = getUpperThreshold(Upper_);
  }
  return changed;
}

bool ThresholdInterval::meetWith(const AbstractValue &av_other) {
  assert(isJoinableWith(av_other));
  // no adjustment necessary because the result is either a singleton or in
  // thresholds anyway
  return Interval::meetWith(av_other);
}

bool ThresholdInterval::updateWith(const ConcreteState &cstate) {
  bool changed = Interval::updateWith(cstate);
  if (changed && Lower_ != Upper_) {
    Lower_ = getLowerThreshold(Lower_);
    Upper_ = getUpperThreshold(Upper_);
  }
  return changed;
}

void ThresholdInterval::abstractConsequence(const AbstractValue &av_other) {
  auto other = dynamic_cast<const ThresholdInterval &>(av_other);
  if (Bottom_)
    return;

  uint64_t delta_l =
      static_cast<uint64_t>(Lower_) - static_cast<uint64_t>(other.Lower_);
  // positive as Lower_ >= other.Lower_
  uint64_t delta_u =
      static_cast<uint64_t>(other.Upper_) - static_cast<uint64_t>(Upper_);
  // positive as Upper_ <= other.Upper_

  int64_t candidate_l = getLowerThreshold(
      static_cast<int64_t>(static_cast<uint64_t>(Lower_) - (delta_l / 2)));
  int64_t candidate_u = getUpperThreshold(
      static_cast<int64_t>(static_cast<uint64_t>(Upper_) + (delta_u / 2)));

  if (candidate_l > other.Lower_)
    Lower_ = candidate_l;
  if (candidate_u < other.Upper_)
    Upper_ = candidate_u;

  assert(checkValid());
}

bool ThresholdInterval::isJoinableWith(const AbstractValue &other) const {
  if (const auto *other_val = dynamic_cast<const ThresholdInterval *>(&other)) {
    if (other_val->Value_ != Value_)
      return false;
    if (other_val->Thresholds_ != Thresholds_)
      return false;
    return true;
  }
  return false;
}

unique_ptr<AbstractValue>
ThresholdInterval::ForPowersOfTwo(const FunctionContext &fctx,
                                  llvm::BasicBlock *bb, bool after) {
  Product *result = new Product(fctx);

  for (auto value : fctx.valuesAvailableIn(bb, after)) {
    std::vector<int64_t> th;

    z3::sort sort = fctx.sortForType(value->getType());
    if (!sort.is_bv())
      continue;

    for (int i = 0; i < (int)sort.bv_size() - 1; i++) {
      int64_t v = (1L << i);
      th.push_back(v);
      th.push_back(-v);
    }
    th.push_back(0);
    unique_ptr<AbstractValue> ptr(
        new ThresholdInterval(fctx, value, std::move(th)));
    result->add(std::move(ptr));
  }

  result->finalize();
  return std::unique_ptr<AbstractValue>(result);
}

namespace {
DomainConstructor::Register main("Interval",
                                 "interval domain for single values",
                                 params::ForNonPointers<Interval>);

DomainConstructor::Register
    pow2("Interval/Pow2",
         "restricted interval domain for single values with "
         "either identical lower and upper bounds or bounds "
         "that are powers of two",
         ThresholdInterval::ForPowersOfTwo);
} // namespace

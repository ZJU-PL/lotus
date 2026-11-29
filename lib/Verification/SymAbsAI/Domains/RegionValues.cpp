#include "Verification/SymAbsAI/Domains/RegionValues.h"

#include "Verification/SymAbsAI/Core/Foundation/ConcreteState.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <algorithm>
#include <string>

#include <z3++.h>

namespace symabs_ai {
namespace domains {

namespace {
std::string formatSlotLabel(const FunctionContext &fctx,
                            const RegionSlotInfo &slot) {
  std::string label;
  if (const HeapRegionOracle *oracle =
          fctx.getModuleContext().getHeapRegionOracle()) {
    if (const RegionMeta *meta = oracle->getRegionMeta(slot.key.regionId)) {
      if (meta->canonicalAlloc && meta->canonicalAlloc->hasName()) {
        label = meta->canonicalAlloc->getName().str();
      }
    }
  }
  if (label.empty())
    label = "region#" + std::to_string(slot.key.regionId);
  if (slot.key.offset > 0)
    label += "+" + std::to_string(slot.key.offset);
  return label;
}
} // namespace

RegionSlotInterval::RegionSlotInterval(const FunctionContext &fctx,
                                       const memory::RegionModel *rm,
                                       RegionSlotInfo slot)
    : Fctx_(fctx), RM_(rm), Slot_(std::move(slot)) {
  const unsigned bw = Slot_.intBits;
  assert(bw >= 1 && bw <= 64);
  if (bw == 64) {
    Max_ = std::numeric_limits<int64_t>::max();
    Min_ = std::numeric_limits<int64_t>::min();
  } else {
    const int64_t half = int64_t{1} << (bw - 1);
    Max_ = half - 1;
    Min_ = -half;
  }
  PrevLower_ = Min_;
  PrevUpper_ = Max_;
  assert(checkValid());
}

bool RegionSlotInterval::checkValid() const {
  if (Lower_ < Min_ || Upper_ > Max_)
    return false;
  if (Bottom_)
    return !(Lower_ || Upper_);
  return Lower_ <= Upper_;
}

void RegionSlotInterval::forceConstant(int64_t val) {
  if (val < Min_ || val > Max_) {
    havoc();
    return;
  }
  Bottom_ = false;
  Lower_ = val;
  Upper_ = val;
  PrevLower_ = Min_;
  PrevUpper_ = Max_;
}

void RegionSlotInterval::havoc() {
  Bottom_ = false;
  Lower_ = Min_;
  Upper_ = Max_;
}

void RegionSlotInterval::resetToBottom() {
  Lower_ = 0;
  Upper_ = 0;
  PrevLower_ = Min_;
  PrevUpper_ = Max_;
  Bottom_ = true;
}

bool RegionSlotInterval::isJoinableWith(const AbstractValue &other) const {
  if (const auto *o = dynamic_cast<const RegionSlotInterval *>(&other)) {
    return o->Slot_.slotId == Slot_.slotId && !o->Slot_.isPointer &&
           o->Slot_.intBits == Slot_.intBits;
  }
  return false;
}

bool RegionSlotInterval::joinWith(const AbstractValue &av_other) {
  const auto &other = dynamic_cast<const RegionSlotInterval &>(av_other);
  if (other.isBottom())
    return false;
  if (Bottom_) {
    Bottom_ = false;
    Lower_ = other.Lower_;
    Upper_ = other.Upper_;
    assert(checkValid());
    return true;
  }
  if (other.Lower_ < Lower_ || other.Upper_ > Upper_) {
    Lower_ = std::min(other.Lower_, Lower_);
    Upper_ = std::max(other.Upper_, Upper_);
    assert(checkValid());
    return true;
  }
  return false;
}

bool RegionSlotInterval::meetWith(const AbstractValue &av_other) {
  const auto &other = dynamic_cast<const RegionSlotInterval &>(av_other);
  if (Bottom_)
    return false;
  if (other.Bottom_) {
    resetToBottom();
    return true;
  }
  if (other.Lower_ > Lower_ || other.Upper_ < Upper_) {
    Lower_ = std::max(other.Lower_, Lower_);
    Upper_ = std::min(other.Upper_, Upper_);
    if (!checkValid()) {
      Lower_ = 0;
      Upper_ = 0;
      Bottom_ = true;
    }
    return true;
  }
  return false;
}

bool RegionSlotInterval::updateWith(const ConcreteState &cstate) {
  const z3::model *model = cstate.getModel();
  if (model == nullptr || RM_ == nullptr)
    return false;

  z3::expr slotVar = RM_->slotIntExpr(cstate.getValueMapping().memory(),
                                      Slot_.slotId, Slot_.intBits);
  z3::expr evalExpr = model->eval(slotVar, true);
  uint64_t raw = 0;
  if (!evalExpr.is_bv() ||
      !Z3_get_numeral_uint64(evalExpr.ctx(), evalExpr, &raw)) {
    const bool wasTop = isTop();
    havoc();
    return !wasTop;
  }

  int64_t val = static_cast<int64_t>(raw);
  if (Slot_.intBits < 64 && (raw & (uint64_t{1} << (Slot_.intBits - 1)))) {
    val = static_cast<int64_t>(raw | (~((uint64_t{1} << Slot_.intBits) - 1)));
  }

  if (Bottom_) {
    Bottom_ = false;
    Lower_ = val;
    Upper_ = val;
    assert(checkValid());
    return true;
  }
  bool changed = false;
  if (val < Lower_) {
    Lower_ = val;
    changed = true;
  }
  if (val > Upper_) {
    Upper_ = val;
    changed = true;
  }
  assert(checkValid());
  return changed;
}

z3::expr RegionSlotInterval::toFormula(const ValueMapping &vmap,
                                       z3::context &zctx) const {
  if (Bottom_)
    return zctx.bool_val(false);
  if (isTop() || RM_ == nullptr)
    return zctx.bool_val(true);

  z3::expr var = RM_->slotIntExpr(vmap.memory(), Slot_.slotId, Slot_.intBits);
  z3::expr l = zctx.bv_val(static_cast<int64_t>(Lower_), Slot_.intBits);
  z3::expr u = zctx.bv_val(static_cast<int64_t>(Upper_), Slot_.intBits);
  return z3::sge(var, l) && z3::sle(var, u);
}

void RegionSlotInterval::abstractConsequence(const AbstractValue &av_other) {
  const auto &other = dynamic_cast<const RegionSlotInterval &>(av_other);
  if (Bottom_)
    return;
  uint64_t delta_l =
      static_cast<uint64_t>(Lower_) - static_cast<uint64_t>(other.Lower_);
  uint64_t delta_u =
      static_cast<uint64_t>(other.Upper_) - static_cast<uint64_t>(Upper_);
  Lower_ = static_cast<int64_t>(static_cast<uint64_t>(Lower_) - (delta_l / 2));
  Upper_ = static_cast<int64_t>(static_cast<uint64_t>(Upper_) + (delta_u / 2));
  assert(checkValid());
}

void RegionSlotInterval::prettyPrint(PrettyPrinter &out) const {
  out << formatSlotLabel(Fctx_, Slot_) << " -> ";
  if (isTop())
    out << pp::top;
  else if (isBottom())
    out << pp::bottom;
  else
    out << "[" << Lower_ << ", " << Upper_ << "]";
}

void RegionSlotInterval::widen() {
  if (isBottom() || isTop()) {
    PrevLower_ = Lower_;
    PrevUpper_ = Upper_;
    return;
  }
  if (Lower_ < PrevLower_)
    Lower_ = Min_;
  if (Upper_ > PrevUpper_)
    Upper_ = Max_;
  PrevLower_ = Lower_;
  PrevUpper_ = Upper_;
}

bool RegionSlotInterval::trySolverGuidedWiden(
    const ValueMapping &vmap, z3::context &zctx,
    const SolverProbeFn &probeAndUpdate, bool &timedOut) {
  if (isBottom() || isTop() || RM_ == nullptr) {
    PrevLower_ = Lower_;
    PrevUpper_ = Upper_;
    return true;
  }

  const unsigned bw = Slot_.intBits;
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
  z3::expr var = RM_->slotIntExpr(vmap.memory(), Slot_.slotId, bw);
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

z3::expr RegionSlotNonNull::makePredicate(const ValueMapping &vmap) const {
  return !RM_->is_null_block(RM_->slotPtrExpr(vmap.memory(), Slot_.slotId));
}

bool RegionSlotNonNull::updateWith(const ConcreteState &cstate) {
  if (isTop())
    return false;
  const z3::model *model = cstate.getModel();
  if (model == nullptr || RM_ == nullptr)
    return false;

  z3::expr pred = makePredicate(cstate.getValueMapping());
  z3::expr res = model->eval(pred, true);
  const Z3_lbool bv = Z3_get_bool_value(res.ctx(), res);
  if (bv == Z3_L_TRUE) {
    if (Val_ == BOTTOM) {
      Val_ = TRUE;
      return true;
    }
    if (Val_ == TRUE)
      return false;
    Val_ = TOP;
    return true;
  }
  if (bv == Z3_L_FALSE) {
    if (Val_ == BOTTOM) {
      Val_ = FALSE;
      return true;
    }
    if (Val_ == FALSE)
      return false;
    Val_ = TOP;
    return true;
  }
  Val_ = TOP;
  return true;
}

void RegionSlotNonNull::prettyPrint(PrettyPrinter &out) const {
  out << "nonnull(slot#" << Slot_.slotId << ") -> ";
  switch (Val_) {
  case BOTTOM:
    out << pp::bottom;
    break;
  case TOP:
    out << pp::top;
    break;
  case TRUE:
    out << "non-null";
    break;
  case FALSE:
    out << "null";
    break;
  }
}

bool RegionSlotNonNull::isJoinableWith(const AbstractValue &other) const {
  if (const auto *o = dynamic_cast<const RegionSlotNonNull *>(&other)) {
    return o->Slot_.slotId == Slot_.slotId && o->Slot_.isPointer;
  }
  return false;
}

std::unique_ptr<AbstractValue>
RegionValues::Create(const FunctionContext &fctx, llvm::BasicBlock *, bool) {
  auto result = std::make_unique<RegionValues>(fctx);
  const auto *rm =
      dynamic_cast<const memory::RegionModel *>(&fctx.getMemoryModel());
  if (rm) {
    for (const RegionSlotInfo &slot : fctx.regionSlots()) {
      if (slot.isPointer) {
        result->add(std::make_unique<RegionSlotNonNull>(fctx, rm, slot));
      } else if (slot.intBits >= 1 && slot.intBits <= 64) {
        result->add(std::make_unique<RegionSlotInterval>(fctx, rm, slot));
      }
    }
  }
  result->finalize();
  return result;
}

void seedEntryGlobalsInAbstractState(AbstractValue *state,
                                     const FunctionContext &fctx) {
  if (!state || state->isBottom())
    return;
  if (!fctx.getFunction() || fctx.getFunction()->getName() != "main")
    return;
  const HeapRegionOracle *oracle =
      fctx.getModuleContext().getHeapRegionOracle();
  if (!oracle || oracle->hasGlobalCtors())
    return;

  std::vector<const AbstractValue *> comps;
  state->gatherFlattenedSubcomponents(&comps);
  for (const AbstractValue *c : comps) {
    if (const auto *rsi = dynamic_cast<const RegionSlotInterval *>(c)) {
      auto init = oracle->lookupGlobalInitForRegion(
          rsi->slotInfo().key, /*atProgramEntry=*/true,
          rsi->slotInfo().valueType);
      if (init.has_value() &&
          init->kind == ConstantScalarInit::Kind::Integer) {
        const_cast<RegionSlotInterval *>(rsi)->forceConstant(
            init->intVal.getSExtValue());
      }
    } else if (const auto *rsn = dynamic_cast<const RegionSlotNonNull *>(c)) {
      auto init = oracle->lookupGlobalInitForRegion(
          rsn->slotInfo().key, /*atProgramEntry=*/true,
          rsn->slotInfo().valueType);
      if (init.has_value()) {
        if (init->kind == ConstantScalarInit::Kind::NullPointer) {
          const_cast<RegionSlotNonNull *>(rsn)->forceBool(false);
        } else if (init->kind == ConstantScalarInit::Kind::Pointer) {
          const_cast<RegionSlotNonNull *>(rsn)->forceBool(true);
        }
      }
    }
  }
}

} // namespace domains
} // namespace symabs_ai

namespace {
symabs_ai::DomainConstructor::Register _regionValues(
    "RegionValues",
    "partitioned region scalar interval and pointer non-null domain",
    symabs_ai::domains::RegionValues::Create);
} // namespace

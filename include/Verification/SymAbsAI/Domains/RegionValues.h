/**
 * @file RegionValues.h
 * @brief Partitioned scalar memory-slot abstract domain (intervals + pointer non-null).
 *
 * Complements memory::RegionModel by abstracting scalar fields and globals
 * across fragments and loop headers so indirect/stack/global invariants are
 * retained in fixpoint state alongside SSA Value domains.
 */
#pragma once

#include "Verification/SymAbsAI/Core/Foundation/AbstractValue.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Domains/Boolean.h"
#include "Verification/SymAbsAI/Domains/Product.h"
#include "Verification/SymAbsAI/Utils/Utils.h"

#include <cstdint>
#include <limits>
#include <memory>

namespace symabs_ai {
namespace domains {

/** @brief Signed interval abstraction for a single scalar RegionModel slot. */
class RegionSlotInterval final : public AbstractValue {
private:
  const FunctionContext &Fctx_;
  const memory::RegionModel *RM_;
  RegionSlotInfo Slot_;
  int64_t Min_ = 0;
  int64_t Max_ = 0;
  int64_t PrevLower_ = std::numeric_limits<int64_t>::min();
  int64_t PrevUpper_ = std::numeric_limits<int64_t>::max();
  int64_t Lower_ = 0;
  int64_t Upper_ = 0;
  bool Bottom_ = true;

  bool checkValid() const;

public:
  RegionSlotInterval(const FunctionContext &fctx,
                     const memory::RegionModel *rm, RegionSlotInfo slot);

  const RegionSlotInfo &slotInfo() const { return Slot_; }
  int64_t getLowerBound() const {
    assert(!isBottom());
    return Lower_;
  }
  int64_t getUpperBound() const {
    assert(!isBottom());
    return Upper_;
  }

  /// Constrain/seed this slot to an initial point constant (used at main entry).
  void forceConstant(int64_t val);

  bool joinWith(const AbstractValue &av_other) override;
  bool meetWith(const AbstractValue &av_other) override;
  bool updateWith(const ConcreteState &cstate) override;
  z3::expr toFormula(const ValueMapping &vmap,
                     z3::context &zctx) const override;
  void havoc() override;
  AbstractValue *clone() const override { return new RegionSlotInterval(*this); }
  bool isTop() const override { return !Bottom_ && Lower_ == Min_ && Upper_ == Max_; }
  bool isBottom() const override { return Bottom_; }
  void abstractConsequence(const AbstractValue &av_other) override;
  void prettyPrint(PrettyPrinter &out) const override;
  void resetToBottom() override;
  bool isJoinableWith(const AbstractValue &other) const override;
  void widen() override;
  bool trySolverGuidedWiden(const ValueMapping &vmap, z3::context &zctx,
                            const SolverProbeFn &probeAndUpdate,
                            bool &timedOut) override;
};

/** @brief Four-valued non-null abstraction for a pointer-typed RegionModel slot. */
class RegionSlotNonNull final : public BooleanValue {
private:
  const memory::RegionModel *RM_;
  RegionSlotInfo Slot_;

protected:
  z3::expr makePredicate(const ValueMapping &vmap) const override;

public:
  RegionSlotNonNull(const FunctionContext &fctx,
                    const memory::RegionModel *rm, RegionSlotInfo slot)
      : BooleanValue(fctx), RM_(rm), Slot_(std::move(slot)) {}

  const RegionSlotInfo &slotInfo() const { return Slot_; }
  void forceBool(bool nonNull) { Val_ = nonNull ? TRUE : FALSE; }

  bool updateWith(const ConcreteState &cstate) override;
  void prettyPrint(PrettyPrinter &out) const override;
  AbstractValue *clone() const override { return new RegionSlotNonNull(*this); }
  bool isJoinableWith(const AbstractValue &other) const override;
};

/** @brief Cartesian product of RegionSlotInterval/RegionSlotNonNull for active slots. */
class RegionValues final : public Product {
public:
  explicit RegionValues(const FunctionContext &fctx) : Product(fctx) {}

  static std::unique_ptr<AbstractValue>
  Create(const FunctionContext &fctx, llvm::BasicBlock *bb, bool after);
};

/// Constrain any RegionSlotInterval / RegionSlotNonNull subcomponents inside
/// \p state to their program-entry global initializers when \p fctx is `main`
/// and no global constructors are present.
void seedEntryGlobalsInAbstractState(AbstractValue *state,
                                     const FunctionContext &fctx);

} // namespace domains
} // namespace symabs_ai

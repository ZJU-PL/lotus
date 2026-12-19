//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryDomain.h --------===//
//
// Bit-vector memory-map domain M from TR-1789.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

enum class BitVectorMemoryEndianness { Little, Big };

/// A memory view constraint `value = mm[address]`.
struct BitVectorMemoryConstraint {
  const llvm::Value *value = nullptr;
  LinearExpression address;
  unsigned bitWidth = 0;

  bool operator==(const BitVectorMemoryConstraint &other) const {
    return value == other.value && bitWidth == other.bitWidth &&
           bitvector_detail::sameExpression(address, other.address);
  }
};

struct BitVectorMemoryStore {
  LinearExpression address;
  LinearExpression value;
  unsigned bitWidth = 0;
  bool operator==(const BitVectorMemoryStore &other) const {
    return bitWidth == other.bitWidth &&
           bitvector_detail::sameExpression(address, other.address) &&
           bitvector_detail::sameExpression(value, other.value);
  }
};

struct BitVectorMemoryByteFact {
  LinearExpression base;
  int64_t offset = 0;
  uint8_t value = 0;
  bool operator==(const BitVectorMemoryByteFact &other) const {
    return offset == other.offset && value == other.value &&
           bitvector_detail::sameExpression(base, other.base);
  }
};

class BitVectorMemoryState {
public:
  BitVectorMemoryState() = default;
  explicit BitVectorMemoryState(bool bottom) : bottom_(bottom) {}

  bool isBottom() const { return bottom_; }
  bool operator==(const BitVectorMemoryState &other) const {
    if (bottom_ != other.bottom_ ||
        constraints_.size() != other.constraints_.size() ||
        stores_.size() != other.stores_.size() ||
        byteFacts_.size() != other.byteFacts_.size())
      return false;
    for (const auto &c : constraints_)
      if (std::find(other.constraints_.begin(), other.constraints_.end(), c) ==
          other.constraints_.end())
        return false;
    for (const auto &s : stores_)
      if (std::find(other.stores_.begin(), other.stores_.end(), s) ==
          other.stores_.end())
        return false;
    for (const auto &f : byteFacts_)
      if (std::find(other.byteFacts_.begin(), other.byteFacts_.end(), f) ==
          other.byteFacts_.end())
        return false;
    return true;
  }
  bool operator!=(const BitVectorMemoryState &other) const {
    return !(*this == other);
  }
  void setBottom(bool bottom) {
    bottom_ = bottom;
    if (bottom_) {
      constraints_.clear();
      stores_.clear();
      byteFacts_.clear();
    }
  }
  const std::vector<BitVectorMemoryConstraint> &constraints() const {
    return constraints_;
  }
  std::vector<BitVectorMemoryConstraint> &constraints() { return constraints_; }
  const std::vector<BitVectorMemoryStore> &stores() const { return stores_; }
  std::vector<BitVectorMemoryStore> &stores() { return stores_; }
  const std::vector<BitVectorMemoryByteFact> &byteFacts() const {
    return byteFacts_;
  }
  std::vector<BitVectorMemoryByteFact> &byteFacts() { return byteFacts_; }
  void addByteFact(BitVectorMemoryByteFact fact) {
    if (bottom_)
      return;
    for (const auto &existing : byteFacts_) {
      if (existing.offset == fact.offset &&
          bitvector_detail::sameExpression(existing.base, fact.base)) {
        if (existing.value != fact.value)
          setBottom(true);
        return;
      }
    }
    byteFacts_.push_back(std::move(fact));
  }
  void addStore(BitVectorMemoryStore store) {
    if (bottom_)
      return;
    for (const auto &existing : stores_) {
      if (existing == store)
        return;
      if (existing.bitWidth == store.bitWidth &&
          bitvector_detail::sameExpression(existing.address, store.address) &&
          existing.value.terms.empty() && store.value.terms.empty()) {
        if (existing.bitWidth >= 1 && existing.bitWidth <= 64) {
          const uint64_t v1 =
              existing.value.constant.bits(existing.bitWidth).getZExtValue();
          const uint64_t v2 =
              store.value.constant.bits(store.bitWidth).getZExtValue();
          if (v1 != v2) {
            setBottom(true);
            return;
          }
          return;
        }
      }
    }
    stores_.push_back(std::move(store));
  }
  void clearMemoryFacts() {
    constraints_.clear();
    stores_.clear();
    byteFacts_.clear();
  }
  void addConstraint(BitVectorMemoryConstraint constraint) {
    if (bottom_ || !constraint.value)
      return;
    for (const auto &old : constraints_)
      if (old == constraint)
        return;
    constraints_.push_back(std::move(constraint));
  }
  void forget(const llvm::Value *value) {
    constraints_.erase(
        std::remove_if(constraints_.begin(), constraints_.end(),
                       [&](const BitVectorMemoryConstraint &constraint) {
                         return constraint.value == value ||
                                bitvector_detail::containsVariable(
                                    constraint.address, value);
                       }),
        constraints_.end());
    stores_.erase(
        std::remove_if(
            stores_.begin(), stores_.end(),
            [&](const BitVectorMemoryStore &store) {
              return bitvector_detail::containsVariable(store.address, value) ||
                     bitvector_detail::containsVariable(store.value, value);
            }),
        stores_.end());
    byteFacts_.erase(std::remove_if(byteFacts_.begin(), byteFacts_.end(),
                                    [&](const BitVectorMemoryByteFact &fact) {
                                      return bitvector_detail::containsVariable(
                                          fact.base, value);
                                    }),
                     byteFacts_.end());
  }
  void print(llvm::raw_ostream &out) const {
    if (bottom_) {
      out << "bottom\n";
      return;
    }
    out << "memory constraints: " << constraints_.size() << "\n";
    for (const auto &constraint : constraints_) {
      if (constraint.value)
        constraint.value->printAsOperand(out, false);
      out << " = mm[";
      out << "linear expression";
      out << "] (" << constraint.bitWidth << " bits)\n";
    }
  }

private:
  bool bottom_ = false;
  std::vector<BitVectorMemoryConstraint> constraints_;
  std::vector<BitVectorMemoryStore> stores_;
  std::vector<BitVectorMemoryByteFact> byteFacts_;
};

/// Non-relational memory-map domain M from TR-1789.
class BitVectorMemoryDomain final
    : public AbstractDomain<Transition, BitVectorMemoryState> {
public:
  using State = BitVectorMemoryState;

  explicit BitVectorMemoryDomain(
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little)
      : endianness_(endianness) {}
  BitVectorMemoryEndianness endianness() const { return endianness_; }

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &state) const override { return state.isBottom(); }
  bool isTop(const State &state) const override {
    return !state.isBottom() && state.constraints().empty() &&
           state.stores().empty() && state.byteFacts().empty();
  }
  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    // M's join is intersection of constraints, hence its order is reverse
    // subset: more remembered views are more precise.
    for (const auto &constraint : b.constraints()) {
      if (std::find(a.constraints().begin(), a.constraints().end(),
                    constraint) == a.constraints().end())
        return false;
    }
    for (const auto &store : b.stores()) {
      if (std::find(a.stores().begin(), a.stores().end(), store) ==
          a.stores().end())
        return false;
    }
    for (const auto &fact : b.byteFacts()) {
      if (std::find(a.byteFacts().begin(), a.byteFacts().end(), fact) ==
          a.byteFacts().end())
        return false;
    }
    return true;
  }
  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State out;
    for (const auto &x : a.constraints())
      if (std::find(b.constraints().begin(), b.constraints().end(), x) !=
          b.constraints().end())
        out.addConstraint(x);
    for (const auto &x : a.stores())
      if (std::find(b.stores().begin(), b.stores().end(), x) !=
          b.stores().end())
        out.addStore(x);
    for (const auto &fact : a.byteFacts())
      if (std::find(b.byteFacts().begin(), b.byteFacts().end(), fact) !=
          b.byteFacts().end())
        out.addByteFact(fact);
    return out;
  }
  State meet(const State &a, const State &b) const override {
    if (a.isBottom() || b.isBottom())
      return bottom();
    State out = a;
    for (const auto &constraint : b.constraints())
      out.addConstraint(constraint);
    for (const auto &store : b.stores())
      out.addStore(store);
    for (const auto &fact : b.byteFacts())
      out.addByteFact(fact);
    return out;
  }
  bool supportsMeet() const override { return true; }
  State widen(const State &a, const State &b) const override {
    return join(a, b);
  }
  State narrow(const State &a, const State &b) const override {
    return meet(a, b);
  }
  bool supportsNarrowing() const override { return true; }

  State post(const Transition &transition, const State &input) const override {
    if (input.isBottom() || transition.kind != TransitionKind::Edge ||
        !transition.source)
      return input;
    State out = input;
    const llvm::DataLayout *dl =
        bitvector_detail::dataLayoutForBlock(transition.source);
    bool active = transition.segmentStart == nullptr;
    for (const llvm::Instruction &instruction : *transition.source) {
      if (!active && &instruction == transition.segmentStart)
        active = true;
      if (!active)
        continue;
      if (transition.stopBefore && &instruction == transition.stopBefore)
        break;
      if (llvm::isa<llvm::PHINode>(instruction))
        continue;

      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        if (store->isVolatile() || store->isAtomic()) {
          out.clearMemoryFacts();
          continue;
        }
        BitVectorMemoryStore write;
        const unsigned addrBits =
            bitvector_detail::pointerBitWidth(store->getPointerOperand(), dl);
        write.address = bitvector_detail::extractAddressExpression(
            store->getPointerOperand(), dl);
        write.value =
            bitvector_detail::valueExpression(store->getValueOperand());
        if (store->getValueOperand()->getType()->isIntegerTy())
          write.bitWidth =
              store->getValueOperand()->getType()->getIntegerBitWidth();
        if (write.bitWidth && write.bitWidth <= 64 &&
            !bitvector_detail::containsUndefOrPoison(write.address)) {
          out.constraints().erase(
              std::remove_if(out.constraints().begin(), out.constraints().end(),
                             [&](const BitVectorMemoryConstraint &view) {
                               return bitvector_detail::mayOverlap(
                                   view.address, view.bitWidth, write.address,
                                   write.bitWidth, addrBits);
                             }),
              out.constraints().end());
          out.stores().erase(
              std::remove_if(out.stores().begin(), out.stores().end(),
                             [&](const BitVectorMemoryStore &old) {
                               return bitvector_detail::mayOverlap(
                                   old.address, old.bitWidth, write.address,
                                   write.bitWidth, addrBits);
                             }),
              out.stores().end());
          out.byteFacts().erase(
              std::remove_if(out.byteFacts().begin(), out.byteFacts().end(),
                             [&](const BitVectorMemoryByteFact &fact) {
                               LinearExpression factAddress = fact.base;
                               factAddress.constant =
                                   factAddress.constant + fact.offset;
                               return bitvector_detail::mayOverlap(
                                   factAddress, 8, write.address,
                                   write.bitWidth, addrBits);
                             }),
              out.byteFacts().end());
          if (!bitvector_detail::containsUndefOrPoison(write.value))
            out.addStore(std::move(write));
        } else {
          out.clearMemoryFacts();
        }
      } else if (const auto *call =
                     llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        if (!call->doesNotAccessMemory() && !call->onlyReadsMemory())
          out.clearMemoryFacts();
        if (!call->getType()->isVoidTy())
          out.forget(call);
      } else if (const auto *load =
                     llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        out.forget(load);
        if (load->isVolatile() || load->isAtomic()) {
          // Volatile/atomic loads may observe external concurrent writes and
          // must not be assumed equal to prior reads or cached stores.
          out.clearMemoryFacts();
        } else if (load->getType()->isIntegerTy() &&
                   load->getType()->getIntegerBitWidth() <= 64) {
          LinearExpression addr = bitvector_detail::extractAddressExpression(
              load->getPointerOperand(), dl);
          if (!bitvector_detail::containsUndefOrPoison(addr)) {
            BitVectorMemoryConstraint constraint;
            constraint.value = load;
            constraint.address = std::move(addr);
            constraint.bitWidth = load->getType()->getIntegerBitWidth();
            out.addConstraint(std::move(constraint));
          }
        }
      } else if (instruction.mayWriteToMemory()) {
        // Soundly invalidate memory facts on atomic RMW / cmpxchg / other
        // memory-writing instructions not handled above.
        out.clearMemoryFacts();
        if (!instruction.getType()->isVoidTy())
          out.forget(&instruction);
      } else if (!instruction.getType()->isVoidTy()) {
        // Redefining any SSA value in a loop invalidates stale memory facts
        // referencing its previous iteration value.
        out.forget(&instruction);
      }
    }

    // Forget any PHI targets updated when entering `transition.target` so
    // stale loop-carried address/value memory views never survive soundly.
    if (transition.target && !transition.stopBefore &&
        transition.landsAtBlockEntry()) {
      for (const llvm::PHINode &phi : transition.target->phis())
        out.forget(&phi);
    }
    return out;
  }
  State backwardPost(const Transition &, const State &pre,
                     const State &) const override {
    return pre;
  }
  bool supportsBackwardPost() const override { return false; }
  State postCall(const Transition &, const State &caller) const override {
    if (caller.isBottom())
      return bottom();
    // Soundly drop caller-frame memory facts at callee entry so recursive
    // frames never alias caller-local memory views.
    return top();
  }
  State postReturn(const Transition &transition, const State &caller,
                   const State &summary) const override {
    if (caller.isBottom() || summary.isBottom())
      return bottom();
    State out = caller;
    if (transition.call) {
      if (!transition.call->doesNotAccessMemory() &&
          !transition.call->onlyReadsMemory())
        out.clearMemoryFacts();
      if (!transition.call->getType()->isVoidTy())
        out.forget(transition.call);
    }
    return out;
  }
  bool supportsForget() const override { return true; }
  State
  forgetVars(State state,
             const std::vector<const llvm::Value *> &values) const override {
    for (const llvm::Value *value : values)
      state.forget(value);
    return state;
  }
  bool supportsProject() const override { return true; }
  State projectVars(State state,
                    const std::set<const llvm::Value *> &keep) const override {
    state.constraints().erase(
        std::remove_if(state.constraints().begin(), state.constraints().end(),
                       [&](const BitVectorMemoryConstraint &constraint) {
                         if (!keep.count(constraint.value))
                           return true;
                         for (const auto &term : constraint.address.terms)
                           if (!keep.count(term.first))
                             return true;
                         return false;
                       }),
        state.constraints().end());
    state.stores().erase(
        std::remove_if(state.stores().begin(), state.stores().end(),
                       [&](const BitVectorMemoryStore &store) {
                         for (const auto &term : store.address.terms)
                           if (!keep.count(term.first))
                             return true;
                         for (const auto &term : store.value.terms)
                           if (!keep.count(term.first))
                             return true;
                         return false;
                       }),
        state.stores().end());
    state.byteFacts().erase(
        std::remove_if(state.byteFacts().begin(), state.byteFacts().end(),
                       [&](const BitVectorMemoryByteFact &fact) {
                         for (const auto &term : fact.base.terms)
                           if (!keep.count(term.first))
                             return true;
                         return false;
                       }),
        state.byteFacts().end());
    return state;
  }
  bool supportsRename() const override { return true; }
  State renameVars(State state,
                   const std::map<const llvm::Value *, const llvm::Value *>
                       &names) const override {
    if (state.isBottom() || names.empty())
      return state;
    auto renameExpr = [&](LinearExpression expression) {
      std::map<const llvm::Value *, Integer> terms;
      for (const auto &term : expression.terms) {
        auto it = names.find(term.first);
        const llvm::Value *target = it == names.end() ? term.first : it->second;
        terms[target] = terms[target] + term.second;
      }
      for (auto it = terms.begin(); it != terms.end();) {
        if (it->second == 0)
          it = terms.erase(it);
        else
          ++it;
      }
      expression.terms = std::move(terms);
      return expression;
    };
    State out;
    for (auto constraint : state.constraints()) {
      auto result = names.find(constraint.value);
      if (result != names.end())
        constraint.value = result->second;
      constraint.address = renameExpr(std::move(constraint.address));
      out.addConstraint(std::move(constraint));
    }
    for (auto store : state.stores()) {
      store.address = renameExpr(std::move(store.address));
      store.value = renameExpr(std::move(store.value));
      out.addStore(std::move(store));
      if (out.isBottom())
        return out;
    }
    for (auto fact : state.byteFacts()) {
      fact.base = renameExpr(std::move(fact.base));
      out.addByteFact(std::move(fact));
      if (out.isBottom())
        return out;
    }
    return out;
  }
  State expandVar(State state, const llvm::Value *value,
                  const llvm::Value *newValue) const override {
    if (state.isBottom() || !value || !newValue || value == newValue)
      return state;
    state.forget(newValue);
    const std::size_t origCount = state.constraints().size();
    for (std::size_t i = 0; i < origCount; ++i) {
      if (state.constraints()[i].value == value) {
        auto copy = state.constraints()[i];
        copy.value = newValue;
        state.addConstraint(std::move(copy));
      }
    }
    return state;
  }
  bool supportsExpand() const override { return true; }
  static std::optional<BitVectorMemoryConstraint>
  query(const State &state, const llvm::Value *value) {
    for (const auto &constraint : state.constraints())
      if (constraint.value == value)
        return constraint;
    return std::nullopt;
  }
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &constraint : state.constraints()) {
      if (constraint.value)
        result.push_back(constraint.value);
      for (const auto &term : constraint.address.terms)
        result.push_back(term.first);
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  }

private:
  BitVectorMemoryEndianness endianness_;
};

using M = BitVectorMemoryDomain;

} // namespace plasma
} // namespace lotus

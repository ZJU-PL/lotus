#include "Dataflow/WPDS/Core/GenKillTransformer.h"

namespace wpds {

GenKillTransformer::GenKillTransformer() : count(0), value() {}

GenKillTransformer::GenKillTransformer(const DataFlowFacts &kill,
                                       const DataFlowFacts &gen)
    : count(0), value(kill, gen) {}

GenKillTransformer::GenKillTransformer(
    const DataFlowFacts &kill, const DataFlowFacts &gen,
    const std::map<Value *, DataFlowFacts> &flow)
    : count(0), value(kill, gen, flow) {}

GenKillTransformer::GenKillTransformer(const GenKillValue &value)
    : count(0), value(value) {}

GenKillTransformer::GenKillTransformer(GenKillValue &&value)
    : count(0), value(std::move(value)) {}

GenKillTransformer::GenKillTransformer(const GenKillValue &value, int)
    : count(1), value(value) {}

GenKillTransformer *
GenKillTransformer::fromNormalized(GenKillValue &&normalized) {
  switch (normalized.getKind()) {
  case GenKillValue::Kind::One:
    return GenKillTransformer::one();
  case GenKillValue::Kind::Bottom:
    return GenKillTransformer::bottom();
  case GenKillValue::Kind::Zero:
    return GenKillTransformer::zero();
  case GenKillValue::Kind::Ordinary:
    return new GenKillTransformer(std::move(normalized));
  }
  return nullptr;
}

GenKillTransformer *
GenKillTransformer::makeGenKillTransformer(const DataFlowFacts &kill,
                                           const DataFlowFacts &gen) {
  return makeGenKillTransformer(kill, gen, {});
}

GenKillTransformer *GenKillTransformer::makeGenKillTransformer(
    const DataFlowFacts &kill, const DataFlowFacts &gen,
    const std::map<Value *, DataFlowFacts> &flow) {
  return fromNormalized(GenKillValue::normalized(kill, gen, flow));
}

GenKillTransformer *
GenKillTransformer::makeGenKillTransformer(DataFlowFacts &&kill,
                                           DataFlowFacts &&gen) {
  return fromNormalized(
      GenKillValue::normalized(std::move(kill), std::move(gen)));
}

GenKillTransformer *GenKillTransformer::makeGenKillTransformerFlowEdges(
    DataFlowFacts &&kill, DataFlowFacts &&gen,
    const std::pair<Value *, Value *> *edges, std::size_t numEdges) {
  return fromNormalized(GenKillValue::normalizedFlowEdges(
      std::move(kill), std::move(gen), edges, numEdges));
}

GenKillTransformer *
GenKillTransformer::makeGenKillTransformer(const GenKillValue &value) {
  return fromNormalized(GenKillValue(value));
}

GenKillTransformer *GenKillTransformer::one() {
  static GenKillTransformer *ONE =
      new GenKillTransformer(GenKillValue::one(), 1);
  return ONE;
}

GenKillTransformer *GenKillTransformer::zero() {
  static GenKillTransformer *ZERO =
      new GenKillTransformer(GenKillValue::zero(), 1);
  return ZERO;
}

GenKillTransformer *GenKillTransformer::bottom() {
  static GenKillTransformer *BOTTOM =
      new GenKillTransformer(GenKillValue::bottom(), 1);
  return BOTTOM;
}

GenKillTransformer *
GenKillTransformer::materializeNormalized(GenKillValue &&result,
                                          GenKillTransformer *lhs,
                                          GenKillTransformer *rhs) {
  switch (result.getKind()) {
  case GenKillValue::Kind::One:
    return GenKillTransformer::one();
  case GenKillValue::Kind::Zero:
    return GenKillTransformer::zero();
  case GenKillValue::Kind::Bottom:
    return GenKillTransformer::bottom();
  case GenKillValue::Kind::Ordinary:
    if (lhs != nullptr && result.equal(lhs->getValue())) {
      return lhs;
    }
    if (rhs != nullptr && result.equal(rhs->getValue())) {
      return rhs;
    }
    return new GenKillTransformer(std::move(result));
  }
  return nullptr;
}

GenKillTransformer *GenKillTransformer::extend(GenKillTransformer *other) {
  if (this == zero() || other == zero() ||
      value.getKind() == GenKillValue::Kind::Zero ||
      other->value.getKind() == GenKillValue::Kind::Zero) {
    return zero();
  }
  if (this == one() || value.getKind() == GenKillValue::Kind::One) {
    return other->value.getKind() == GenKillValue::Kind::One ? one() : other;
  }
  if (other == one() || other->value.getKind() == GenKillValue::Kind::One) {
    return this;
  }
  return materializeNormalized(value.extend(other->value), this, other);
}

GenKillTransformer *GenKillTransformer::combine(GenKillTransformer *other) {
  if (this == other) {
    return this;
  }
  if (this == zero() || value.getKind() == GenKillValue::Kind::Zero) {
    return other->value.getKind() == GenKillValue::Kind::Zero ? zero() : other;
  }
  if (other == zero() || other->value.getKind() == GenKillValue::Kind::Zero) {
    return this;
  }
  if (this == bottom() || other == bottom() ||
      value.getKind() == GenKillValue::Kind::Bottom ||
      other->value.getKind() == GenKillValue::Kind::Bottom) {
    return bottom();
  }
  if (value.subsumes(other->value)) {
    return this;
  }
  if (other->value.subsumes(value)) {
    return other;
  }
  return materializeNormalized(value.combine(other->value), this, other);
}

GenKillTransformer *GenKillTransformer::diff(GenKillTransformer *other) {
  return equal(other) ? zero() : this;
}

GenKillTransformer *GenKillTransformer::quasiOne() const { return one(); }

bool GenKillTransformer::equal(GenKillTransformer *other) const {
  if (this == other) {
    return true;
  }
  return other != nullptr && value.equal(other->value);
}

DataFlowFacts GenKillTransformer::apply(const DataFlowFacts &input) {
  return value.apply(input);
}

const DataFlowFacts &GenKillTransformer::getKill() const {
  return value.getKill();
}

const DataFlowFacts &GenKillTransformer::getGen() const {
  return value.getGen();
}

const std::map<Value *, DataFlowFacts> &GenKillTransformer::getFlow() const {
  return value.getFlow();
}

const GenKillValue &GenKillTransformer::getValue() const { return value; }

std::ostream &GenKillTransformer::print(std::ostream &os) const {
  return value.print(os);
}

} // namespace wpds

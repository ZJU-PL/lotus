/*
 *
 * Author: rainoftime
 */
#include "Dataflow/NPA/Domains/TaintDomain.h"
#include "Dataflow/NPA/Solver/NPASolver.h"

#include <utility>
#include <vector>

namespace npa {

// Share the Newton solver across all clients of this transformer.
template struct NPASolver<TaintTransformer>;

TaintTransformer::value_type TaintTransformer::zero() { return {}; }

TaintTransformer::value_type TaintTransformer::one() {
  value_type result;
  result.identity = true;
  return result;
}

TaintTransformer::fact_type TaintTransformer::row(
    const value_type &transfer, unsigned input) {
  if (const fact_type *override = transfer.rows.find(input))
    return *override;
  if (transfer.identity)
    return fact_type::singleton(input);
  return {};
}

void TaintTransformer::setRow(value_type &transfer, unsigned input,
                              fact_type newRow) {
  const bool isDefault =
      transfer.identity ? newRow.isSingleton(input) : newRow.empty();
  if (isDefault) {
    transfer.rows.erase(input);
    return;
  }
  transfer.rows.set(input, std::move(newRow));
}

bool TaintTransformer::equal(const value_type &a, const value_type &b) {
  return a == b;
}

TaintTransformer::value_type
TaintTransformer::combine(const value_type &a, const value_type &b) {
  if (equal(a, b))
    return a;
  if (!a.identity && a.rows.empty() && a.gen.empty())
    return b;
  if (!b.identity && b.rows.empty() && b.gen.empty())
    return a;

  const bool result_identity = a.identity || b.identity;
  const value_type *base = nullptr;
  const value_type *other = nullptr;
  if (a.identity == result_identity && b.identity == result_identity) {
    if (a.rows.size() >= b.rows.size()) {
      base = &a;
      other = &b;
    } else {
      base = &b;
      other = &a;
    }
  } else if (a.identity == result_identity) {
    base = &a;
    other = &b;
  } else {
    base = &b;
    other = &a;
  }

  value_type result = *base;
  result.identity = result_identity;
  result.gen = a.gen;
  result.gen |= b.gen;

  other->rows.forEach([&](unsigned input, const fact_type &otherRow) {
    const fact_type *baseRow = base->rows.find(input);
    fact_type joined =
        baseRow ? *baseRow
                : (base->identity ? fact_type::singleton(input) : fact_type{});
    joined |= otherRow;
    setRow(result, input, std::move(joined));
  });

  if (other->identity) {
    base->rows.forEach([&](unsigned input, const fact_type &baseRow) {
      if (other->rows.find(input))
        return;
      if (baseRow.test(input))
        return;
      fact_type joined = baseRow;
      joined.set(input);
      setRow(result, input, std::move(joined));
    });
  }
  return result;
}

TaintTransformer::value_type
TaintTransformer::ndetCombine(const value_type &a, const value_type &b) {
  return combine(a, b);
}

TaintTransformer::value_type
TaintTransformer::condCombine(bool phi, const value_type &t,
                              const value_type &e) {
  return phi ? t : e;
}

TaintTransformer::fact_type TaintTransformer::applyRelation(
    const value_type &transfer, const fact_type &input) {
  if (input.empty())
    return {};
  if (transfer.rows.empty())
    return transfer.identity ? input : fact_type{};

  if (transfer.rows.size() * 2 < input.count()) {
    if (transfer.identity) {
      fact_type result = input;
      fact_type::Accumulator added;
      bool hasAdded = false;
      transfer.rows.forEach([&](unsigned key, const fact_type &outputs) {
        if (!input.test(key))
          return;
        if (!outputs.test(key))
          result.reset(key);
        if (!outputs.empty()) {
          added.orSet(outputs);
          hasAdded = true;
        }
      });
      if (hasAdded)
        result |= added.build();
      return result;
    }
    fact_type::Accumulator acc;
    transfer.rows.forEach([&](unsigned key, const fact_type &outputs) {
      if (input.test(key))
        acc.orSet(outputs);
    });
    return acc.build();
  }

  fact_type::Accumulator acc;
  input.forEach([&](unsigned source) {
    if (const fact_type *outputs = transfer.rows.find(source)) {
      acc.orSet(*outputs);
      return;
    }
    if (transfer.identity)
      acc.setBit(source);
  });
  return acc.build();
}

TaintTransformer::value_type
TaintTransformer::extend(const value_type &a, const value_type &b) {
  // a after b: a composed with b.
  if (!a.identity && a.rows.empty() && a.gen.empty())
    return zero();
  if (a.identity && a.rows.empty() && a.gen.empty())
    return b;
  if (b.identity && b.rows.empty() && b.gen.empty())
    return a;

  if (a.rows.empty()) {
    value_type result;
    if (!a.identity) {
      result.gen = a.gen;
      return result;
    }
    result.identity = b.identity;
    result.rows = b.rows;
    result.gen = b.gen;
    result.gen |= a.gen;
    return result;
  }

  if (b.rows.empty()) {
    value_type result;
    result.identity = a.identity && b.identity;
    if (b.identity)
      result.rows = a.rows;
    result.gen = applyRelation(a, b.gen);
    result.gen |= a.gen;
    return result;
  }

  const bool result_identity = a.identity && b.identity;
  value_type result;
  result.identity = result_identity;
  if (b.identity == result_identity)
    result.rows = b.rows;

  b.rows.forEach([&](unsigned input, const fact_type &bRow) {
    setRow(result, input, applyRelation(a, bRow));
  });
  if (b.identity) {
    a.rows.forEach([&](unsigned input, const fact_type &aRow) {
      if (!b.rows.find(input))
        setRow(result, input, aRow);
    });
  }

  result.gen = applyRelation(a, b.gen);
  result.gen |= a.gen;
  return result;
}

TaintTransformer::value_type
TaintTransformer::extend_lin(const value_type &a, const value_type &b) {
  return extend(a, b);
}

TaintTransformer::value_type
TaintTransformer::subtract(const value_type &a, const value_type &) {
  return a;
}

TaintTransformer::value_type
TaintTransformer::star(const value_type &value) {
  value_type closure = one();
  for (;;) {
    value_type next = combine(closure, extend(value, closure));
    if (equal(next, closure))
      return next;
    closure = std::move(next);
  }
}

TaintTransformer::fact_type
TaintTransformer::apply(const value_type &transfer, const fact_type &input) {
  fact_type result = applyRelation(transfer, input);
  result |= transfer.gen;
  return result;
}

void TaintTransformer::addEdge(value_type &transfer, unsigned from,
                               unsigned to) {
  fact_type outputs = row(transfer, from);
  outputs.set(to);
  setRow(transfer, from, std::move(outputs));
}

void TaintTransformer::addGen(value_type &transfer, unsigned bit) {
  transfer.gen.set(bit);
}

void TaintTransformer::clearInput(value_type &transfer, unsigned input) {
  setRow(transfer, input, {});
}

void TaintTransformer::clearOutput(value_type &transfer, unsigned output) {
  std::vector<std::pair<unsigned, fact_type>> updates;
  transfer.rows.forEach([&](unsigned input, const fact_type &outputs) {
    if (!outputs.test(output))
      return;
    fact_type updated = outputs;
    updated.reset(output);
    updates.emplace_back(input, std::move(updated));
  });
  for (auto &update : updates)
    setRow(transfer, update.first, std::move(update.second));

  if (transfer.identity) {
    fact_type outputRow = row(transfer, output);
    outputRow.reset(output);
    setRow(transfer, output, std::move(outputRow));
  }
  transfer.gen.reset(output);
}

void TaintTransformer::kill(value_type &transfer, unsigned bit) {
  clearInput(transfer, bit);
  clearOutput(transfer, bit);
}

} // namespace npa

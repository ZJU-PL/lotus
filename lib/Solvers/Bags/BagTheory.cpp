#include "Solvers/Bags/BagTheory.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace lotus::bags {
using namespace z3;
namespace {
// No sound translation is available for this attempt. In particular, an
// unknown support must never be used to produce a concrete model.
struct Incomplete {};
sort domain(expr bag) {
  if (!bag.is_array() || !bag.get_sort().array_range().is_int())
    throw std::invalid_argument("expected a bag");
  return bag.get_sort().array_domain();
}
void same(sort a, sort b) {
  if (!eq(a, b))
    throw std::invalid_argument("incompatible bag sorts");
}
expr positive(expr n) { return ite(n > 0, n, n.ctx().int_val(0)); }
} // namespace

BagTheory::BagTheory(z3::solver &s, unsigned bound)
    : solver(s), ctx(s.ctx()), limit(bound) {}

expr BagTheory::fresh(sort type) {
  return expr(ctx, Z3_mk_fresh_const(ctx, "bags", type));
}

const std::vector<expr> *BagTheory::keys(expr bag) const {
  auto it = support.find(bag);
  return it == support.end() ? nullptr : &it->second;
}

expr BagTheory::empty(sort element) {
  expr b = const_array(element, ctx.int_val(0));
  support.emplace(b, Keys{});
  return b;
}

expr BagTheory::build(sort element, const Keys &xs, const Unary &counts) {
  expr b = empty(element);
  Keys active;
  for (auto x : xs) {
    auto n = counts(x).simplify();
    if ((n == 0).simplify().is_true())
      continue;
    active.push_back(x);
    b = store(b, x, n);
  }
  support.emplace(b, std::move(active));
  return b;
}

expr BagTheory::variable(sort element) {
  if (element.is_bool()) {
    return build(element, {ctx.bool_val(false), ctx.bool_val(true)},
                 [&](expr) { return positive(fresh(ctx.int_sort())); });
  }
  restricted = true;
  if (!limit) {
    expr b = fresh(ctx.array_sort(element, ctx.int_sort()));
    expr x = fresh(element);
    solver.add(forall(x, select(b, x) >= 0));
    return b;
  }
  expr b = empty(element);
  Keys xs;
  for (unsigned i = 0; i < limit; ++i) {
    expr x =
        element.is_array() ? variable(element.array_domain()) : fresh(element);
    expr n = fresh(ctx.int_sort());
    solver.add(n >= 0);
    b = store(b, x, n);
    xs.push_back(x);
  }
  support.emplace(b, std::move(xs));
  return b;
}

expr BagTheory::make(expr x, expr n) {
  if (!n.is_int())
    throw std::invalid_argument("bag multiplicity must be Int");
  return build(x.get_sort(), {x}, [&](expr) { return positive(n); });
}

expr BagTheory::count(expr x, expr b) {
  same(x.get_sort(), domain(b));
  auto n = select(b, x).simplify();
  // In the unrestricted encoding every finite sample is a lower bound
  // on cardinality. Guard against keys that alias only in the model.
  if (!limit && !keys(b)) {
    auto &xs = observed[b];
    expr unseen = ctx.bool_val(true);
    for (auto y : xs) {
      if (eq(x, y))
        return n;
      unseen = unseen && x != y;
    }
    xs.push_back(x);
    auto &total = totals.emplace(b, ctx.int_val(0)).first->second;
    total = total + ite(unseen, n, ctx.int_val(0));
    solver.add(apply(sizes, b, ctx.int_sort()) >= total);
  }
  return n;
}

// Hash-cons the bodies modulo the fresh name of their argument. This is
// especially useful for equivalent queries with separately named lambdas.
expr BagTheory::canonical(expr variable, expr body) {
  auto ty = variable.get_sort();
  auto it = parameters.emplace(ty.id(), variable).first;
  expr_vector from(ctx), to(ctx);
  from.push_back(variable);
  to.push_back(it->second);
  return body.substitute(from, to).simplify();
}

// A finite result needs only keys from its operands. In refutation mode
// define the array extensionally over the entire element sort.
expr BagTheory::pointwise(expr a, expr b, const Unary &counts) {
  same(domain(a), domain(b));
  if (keys(a) && keys(b)) {
    Keys xs = *keys(a);
    for (auto x : *keys(b))
      if (std::none_of(xs.begin(), xs.end(), [&](expr y) { return eq(x, y); }))
        xs.push_back(x);
    return build(domain(a), xs, counts);
  }
  if (limit)
    throw Incomplete{};
  expr r = fresh(a.get_sort()), x = fresh(domain(a));
  auto value = counts(x);
  auto key = lambda(parameters.emplace(domain(a).id(), x).first->second,
                    canonical(x, value));
  if (definitions.count(key))
    return definitions.at(key);
  definitions.emplace(key, r);
  solver.add(forall(x, select(r, x) == value));
  return r;
}

expr BagTheory::combine(Op op, expr a, expr b) {
  expr r = pointwise(a, b, [&](expr x) {
    expr n = count(x, a), m = count(x, b);
    switch (op) {
    case Op::Sum:
      return n + m;
    case Op::Max:
      return ite(n > m, n, m);
    case Op::Min:
      return ite(n < m, n, m);
    case Op::Subtract:
      return positive(n - m);
    case Op::Remove:
      return ite(m > 0, ctx.int_val(0), n);
    }
    throw std::invalid_argument("invalid bag operation");
  });
  if (!keys(r)) {
    auto u = card(a), v = card(b), w = card(r);
    switch (op) {
    case Op::Sum:
      solver.add(w == u + v);
      break;
    case Op::Max:
      solver.add(w >= u && w >= v && w <= u + v);
      break;
    case Op::Min:
      solver.add(w <= u && w <= v);
      break;
    case Op::Subtract:
      solver.add(w >= u - v && w <= u);
      break;
    case Op::Remove:
      solver.add(w <= u);
      break;
    }
  }
  return r;
}

expr BagTheory::setof(expr a) {
  auto r = pointwise(a, a, [&](expr x) {
    return ite(count(x, a) > 0, ctx.int_val(1), ctx.int_val(0));
  });
  if (!keys(r))
    solver.add(card(r) <= card(a));
  return r;
}

expr BagTheory::subbag(expr a, expr b) {
  return combine(Op::Subtract, a, b) == empty(domain(a));
}

expr BagTheory::conditional(expr test, expr a, expr b) {
  if (!test.is_bool())
    throw std::invalid_argument("expected Boolean condition");
  if (!a.is_array())
    return ite(test, a, b);
  return pointwise(a, b,
                   [&](expr x) { return ite(test, count(x, a), count(x, b)); });
}

expr BagTheory::apply(std::map<unsigned, func_decl> &functions, expr bag,
                      sort range) {
  auto t = bag.get_sort();
  auto it = functions.find(t.id());
  if (it == functions.end()) {
    Z3_sort in = t;
    auto f = func_decl(ctx, Z3_mk_fresh_func_decl(ctx, "bags", 1, &in, range));
    it = functions.emplace(t.id(), f).first;
  }
  return it->second(bag);
}

expr BagTheory::choose(expr b) {
  if (chosen.count(b))
    return chosen.at(b);
  auto x = apply(choices, b, domain(b));
  solver.add(b == empty(domain(b)) || count(x, b) > 0);
  chosen.emplace(b, x);
  return x;
}

// Charge a key once, even if two different expressions denote it.
static expr first(const std::vector<expr> &keys, size_t i) {
  auto test = keys[i].ctx().bool_val(true);
  for (size_t j = 0; j < i; ++j)
    test = test && keys[i] != keys[j];
  return test.simplify();
}

expr BagTheory::card(expr b) {
  auto element = domain(b);
  if (auto xs = keys(b)) {
    auto n = ctx.int_val(0);
    for (size_t i = 0; i < xs->size(); ++i)
      n = n + ite(first(*xs, i), count(xs->at(i), b), ctx.int_val(0));
    if (!limit)
      solver.add(apply(sizes, b, ctx.int_sort()) == n);
    return n.simplify();
  }
  if (limit)
    throw Incomplete{};
  auto n = apply(sizes, b, ctx.int_sort());
  auto x = fresh(element);
  solver.add(n >= 0 && ((n == 0) == (b == empty(element))));
  solver.add(forall(x, select(b, x) <= n));
  return n;
}

expr BagTheory::filter(expr b, const Unary &p) {
  return pointwise(
      b, b, [&](expr x) { return ite(p(x), count(x, b), ctx.int_val(0)); });
}

expr BagTheory::map(expr b, const Unary &f) {
  if (auto xs = keys(b)) {
    auto ty = domain(b);
    auto sample = xs->empty()
                      ? (ty.is_array() ? empty(ty.array_domain()) : fresh(ty))
                      : xs->front();
    auto r = empty(f(sample).get_sort());
    Keys ys;
    for (size_t i = 0; i < xs->size(); ++i) {
      expr key = xs->at(i), y = f(key);
      if (!y.is_array())
        y = y.simplify();
      expr n = ite(first(*xs, i), count(key, b), ctx.int_val(0));
      r = store(r, y, (count(y, r) + n).simplify());
      ys.push_back(y);
    }
    support.emplace(r, std::move(ys));
    return r;
  }
  if (limit)
    throw Incomplete{};
  auto x = fresh(domain(b)), image = f(x).simplify();
  if (eq(x, image))
    return b;
  expr r = variable(image.get_sort()), y = fresh(image.get_sort());
  solver.add(card(r) == card(b));
  solver.add(forall(x, count(image, r) >= count(x, b)));
  solver.add(forall(
      y, implies(count(y, r) > 0, exists(x, image == y && count(x, b) > 0))));
  // Two different images require a contributing input on which the
  // multiplicities or functions differ.
  for (auto m : mappings) {
    if (!eq(m.source.get_sort(), b.get_sort()) ||
        !eq(m.target.get_sort(), r.get_sort()))
      continue;
    if (eq(m.source, b) &&
        eq(canonical(m.argument, m.image), canonical(x, image)))
      return m.target;
    expr_vector from(ctx), to(ctx);
    from.push_back(m.argument);
    to.push_back(x);
    auto other = m.image.substitute(from, to);
    solver.add(implies(r != m.target,
                       exists(x, count(x, b) != count(x, m.source) ||
                                     (count(x, b) > 0 && image != other))));
  }
  mappings.push_back({b, x, image, r});
  return r;
}

expr BagTheory::fold(expr b, expr initial, const Binary &f) {
  auto xs = keys(b);
  if (!xs)
    throw Incomplete{};
  expr result = initial;
  for (size_t i = 0; i < xs->size(); ++i) {
    auto x = xs->at(i);
    auto n = ite(first(*xs, i), count(x, b), ctx.int_val(0)).simplify();
    unsigned times;
    if (!n.is_numeral_u(times) || times > 1024) {
      // Fast path for folds such as sum and count: a step of acc + k,
      // where k is independent of acc, iterates to acc + n*k.
      if (result.is_arith()) {
        auto acc = fresh(result.get_sort());
        auto step = f(x, acc).simplify();
        auto delta = f(x, ctx.num_val(0, result.get_sort())).simplify();
        if (eq(step, (acc + delta).simplify())) {
          result = (result + n * delta).simplify();
          continue;
        }
      }
      restricted = true;
      if (!limit)
        throw Incomplete{};
      times = limit;
      solver.add(n <= ctx.int_val(times));
    }
    for (unsigned j = 0; j < times; ++j) {
      auto next = f(x, result);
      same(next.get_sort(), initial.get_sort());
      result = ite(n > ctx.int_val(j), next, result).simplify();
    }
  }
  return result;
}

expr BagTheory::product(expr a, expr b, const Binary &pair,
                        const Binary &matches) {
  auto x = fresh(domain(a)), y = fresh(domain(b));
  auto key = pair(x, y);
  auto mult = [&](expr i, expr j) {
    return ite(matches(i, j), count(i, a) * count(j, b), ctx.int_val(0));
  };
  if (!keys(a) || !keys(b)) {
    if (limit)
      throw Incomplete{};
    auto r = variable(key.get_sort());
    solver.add(forall(x, y, count(key, r) == mult(x, y)));
    return r;
  }
  auto r = empty(key.get_sort());
  Keys xs;
  for (auto i : *keys(a))
    for (auto j : *keys(b)) {
      auto z = pair(i, j).simplify();
      r = store(r, z, mult(i, j).simplify());
      xs.push_back(z);
    }
  support.emplace(r, std::move(xs));
  return r;
}

expr BagTheory::partition(expr b, const Binary &related) {
  auto element = domain(b);
  if (auto xs = keys(b)) {
    auto r = empty(b.get_sort());
    Keys groups;
    for (auto x : *xs) {
      auto group = filter(b, [&](expr y) { return x == y || related(x, y); });
      r = store(
          r, group,
          ite(count(x, b) > 0, ctx.int_val(1), count(group, r)).simplify());
      groups.push_back(group);
    }
    support.emplace(r, std::move(groups));
    return r;
  }
  if (limit)
    throw Incomplete{};
  auto r = variable(b.get_sort());
  solver.add((r == empty(b.get_sort())) == (b == empty(element)));
  auto x = fresh(element), y = fresh(element), g = fresh(b.get_sort());
  auto member = count(g, r) > 0 && count(x, g) > 0;
  solver.add(
      forall(g, x, y,
             implies(member, count(y, g) == ite(x == y || related(x, y),
                                                count(y, b), ctx.int_val(0)))));
  solver.add(forall(x, implies(count(x, b) > 0, exists(g, member))));
  solver.add(forall(g, implies(count(g, r) > 0, exists(x, count(x, g) > 0))));
  return r;
}

check_result
solve(context &ctx, const std::function<void(BagTheory &)> &assertions,
      const std::function<void(BagTheory &, const model &)> &onModel,
      Options options) {
  using namespace std::chrono;
  auto start = steady_clock::now();
  // Interleave one unrestricted refutation attempt with increasing model sizes.
  if (!options.maxSupport)
    throw std::invalid_argument("max-support must be positive");
  std::vector<unsigned> bounds{1, 0};
  for (unsigned n = 2; n < options.maxSupport && n > 0; n *= 2)
    bounds.push_back(n);
  if (options.maxSupport > 1)
    bounds.push_back(options.maxSupport);
  for (auto n : bounds) {
    z3::solver s(ctx);
    BagTheory theory(s, n);
    try {
      assertions(theory);
    } catch (const Incomplete &) {
      continue;
    }
    unsigned ms = n ? 0 : 1500;
    if (options.timeoutMs) {
      auto elapsed =
          duration_cast<milliseconds>(steady_clock::now() - start).count();
      if (elapsed >= options.timeoutMs)
        return unknown;
      unsigned remaining = options.timeoutMs - elapsed;
      ms = ms ? std::min(ms, remaining) : remaining;
    }
    if (ms)
      s.set("timeout", ms);
    auto result = s.check();
    if (result == unsat && (!n || theory.exact()))
      return unsat;
    if (result == sat && n) {
      if (onModel)
        onModel(theory, s.get_model());
      return sat;
    }
  }
  return unknown;
}

} // namespace lotus::bags

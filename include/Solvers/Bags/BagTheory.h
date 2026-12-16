#pragma once

#include <functional>
#include <map>
#include <vector>

#include <z3++.h>

namespace lotus::bags {

enum class Op { Sum, Max, Min, Subtract, Remove };
using Unary = std::function<z3::expr(z3::expr)>;
using Binary = std::function<z3::expr(z3::expr, z3::expr)>;

/// One Z3 encoding of a problem. A positive support limit searches for a
/// concrete finite model; zero relaxes finiteness for refutation only.
/// Use solve() to combine the two directions safely.
class BagTheory {
public:
  BagTheory(z3::solver &solver, unsigned supportLimit);
  z3::solver &solver;
  z3::context &ctx;
  const unsigned limit;
  z3::expr fresh(z3::sort type);
  z3::expr variable(z3::sort element);
  z3::expr empty(z3::sort element);
  z3::expr make(z3::expr key, z3::expr multiplicity);
  z3::expr count(z3::expr key, z3::expr bag);
  z3::expr combine(Op op, z3::expr a, z3::expr b);
  z3::expr setof(z3::expr bag);
  z3::expr subbag(z3::expr a, z3::expr b);
  z3::expr card(z3::expr bag);
  z3::expr choose(z3::expr bag);
  z3::expr conditional(z3::expr test, z3::expr a, z3::expr b);
  z3::expr filter(z3::expr bag, const Unary &predicate);
  z3::expr map(z3::expr bag, const Unary &function);
  z3::expr fold(z3::expr bag, z3::expr initial, const Binary &function);
  z3::expr product(z3::expr a, z3::expr b, const Binary &pair,
                   const Binary &matches);
  z3::expr partition(z3::expr bag, const Binary &related);
  bool exact() const { return !restricted; }
  const std::vector<z3::expr> *keys(z3::expr bag) const;

private:
  struct Less {
    bool operator()(const z3::expr &x, const z3::expr &y) const {
      return x.id() < y.id();
    }
  };
  using Keys = std::vector<z3::expr>;
  std::map<z3::expr, Keys, Less> support;
  std::map<z3::expr, Keys, Less> observed;
  std::map<z3::expr, z3::expr, Less> totals;
  std::map<z3::expr, z3::expr, Less> chosen;
  std::map<unsigned, z3::expr> parameters;
  std::map<z3::expr, z3::expr, Less> definitions;
  z3::expr canonical(z3::expr variable, z3::expr body);
  std::map<unsigned, z3::func_decl> choices, sizes;
  struct Mapping {
    z3::expr source, argument, image, target;
  };
  std::vector<Mapping> mappings;
  bool restricted = false;
  z3::expr build(z3::sort element, const Keys &keys, const Unary &counts);
  z3::expr pointwise(z3::expr a, z3::expr b, const Unary &counts);
  z3::expr apply(std::map<unsigned, z3::func_decl> &functions, z3::expr bag,
                 z3::sort range);
};

struct Options {
  unsigned maxSupport = 8;
  unsigned timeoutMs = 0;
  bool produceModels = false;
};

/// Rebuild the formula for each encoding, invoking onModel only for a
/// concrete solution. A bound alone can never establish unsatisfiability.
z3::check_result
solve(z3::context &context, const std::function<void(BagTheory &)> &assertions,
      const std::function<void(BagTheory &, const z3::model &)> &onModel = {},
      Options options = {});

} // namespace lotus::bags

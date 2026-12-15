#include "SepConvolution.h"

#include "HeapConvolution.h"
#include "SparseConvolution.h"

#include <algorithm>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace lotus::sep::detail {
namespace {

// Known finite sort capacities, saturated well above the table budget.
// Uninterpreted locations in quantifier-free SL use the same extensible
// universe convention as the CEGAR engine.
constexpr uint64_t large = uint64_t{1} << 32;

std::optional<uint64_t> capacity(const Sort &s,
                                 std::unordered_set<uint64_t> path = {}) {
  if (s.isBoolean())
    return 2;
  if (s.isBitVector())
    return uint64_t{1} << std::min(32u, s.getBitVectorSize());
  if (s.isInteger() || s.isReal() || s.isUninterpretedSort())
    return std::nullopt;
  if (s.isDatatype()) {
    if (!path.insert(s.getId()).second)
      return std::nullopt; // Recursive, possibly through another datatype.
    uint64_t count = 0;
    for (const auto &ctor : s.getDatatypeDecl().constructors) {
      uint64_t product = 1;
      for (const auto &field : ctor.selectors) {
        auto n = capacity(field.sort, path);
        if (!n)
          return std::nullopt;
        product = *n > large / product ? large : *n * product;
      }
      count = std::min(large, count + product);
    }
    return count;
  }
  if (s.isSet() || s.isArray()) {
    auto values = s.isSet() ? std::optional<uint64_t>(2)
                            : capacity(s.getArrayElementSort(), path);
    if (!values || *values == 1)
      return values;
    auto indices = capacity(
        s.isSet() ? s.getSetElementSort() : s.getArrayIndexSort(), path);
    if (!indices)
      return std::nullopt;
    uint64_t count = 1;
    for (uint64_t i = 0; i < *indices; ++i) {
      if (count > large / *values)
        return large;
      count *= *values;
    }
    return count;
  }
  throw Incomplete{"unsupported heap sort"};
}

struct Cell {
  z3::expr address;
  std::vector<z3::expr> values;
};

// A candidate is described by the truth of its pure atoms, the alias
// partition (including nil), and equality of data at each alias class.
// Only these observations may be used to rule out other interpretations.
struct Candidate {
  z3::model model;
  z3::expr_vector observations;
  std::vector<Cell> cells;
  std::unordered_map<uint64_t, bool> pure;
  std::unordered_map<uint64_t, std::pair<size_t, size_t>> points;

  explicit Candidate(z3::model m)
      : model(std::move(m)), observations(model.ctx()) {}

  bool observe(const z3::expr &p) {
    auto v = model.eval(p, true);
    if (!v.is_true() && !v.is_false())
      throw Incomplete{"undetermined background predicate"};
    observations.push_back(v.is_true() ? p : !p);
    return v.is_true();
  }

  void addPoint(uint64_t id, const z3::expr &address, const z3::expr &data,
                const z3::expr &nil) {
    if (observe(address == nil))
      return; // nil never has a singleton state
    size_t i = 0;
    while (i < cells.size() && !observe(address == cells[i].address))
      ++i;
    if (i == cells.size())
      cells.push_back({address, {}});
    auto &values = cells[i].values;
    size_t j = 0;
    while (j < values.size() && !observe(data == values[j]))
      ++j;
    if (j == values.size())
      values.push_back(data);
    points.emplace(id, std::make_pair(i, j + 1));
  }
};

// The number of anonymous allocated AND free cells observable by a term.
// For a split, only the allocated count is divided; for an extension,
// only the free count is divided. Summing both child budgets suffices
// for either direction. Boolean connectives do not split resources.
struct Formula {
  Z3Bridge &tr;
  std::vector<Term> roots;
  std::vector<Term> atoms;
  std::vector<Term> points;
  Term exactCell;
  std::unordered_map<uint64_t, size_t> bounds;
  std::unordered_map<uint64_t, bool> spatial;
  std::unordered_set<uint64_t> required;
  std::unordered_set<uint64_t> shared;
  size_t threshold = 0;

  explicit Formula(Z3Bridge &tr) : tr(tr) {}

  bool isSpatial(const Term &t) {
    auto it = spatial.find(t.getId());
    if (it != spatial.end())
      return it->second;
    Kind op = t.getKind();
    // Even pure quantifiers can restrict an uninterpreted universe.
    if (op == Kind::FORALL || op == Kind::EXISTS)
      throw Incomplete{"quantified input"};
    bool result = op == Kind::SEP_EMP || op == Kind::SEP_PTO ||
                  op == Kind::SEP_STAR || op == Kind::SEP_WAND;
    for (auto &child : t)
      result |= isSpatial(child);
    spatial.emplace(t.getId(), result);
    return result;
  }

  size_t analyze(const Term &t) {
    auto it = bounds.find(t.getId());
    if (it != bounds.end()) {
      shared.insert(t.getId());
      return it->second;
    }
    size_t k = 0;
    const auto op = t.getKind();
    if (!isSpatial(t)) {
      atoms.push_back(t);
    } else if (op == Kind::SEP_PTO) {
      if (isSpatial(t[0]) || isSpatial(t[1]))
        throw Incomplete{"spatial points-to operand"};
      points.push_back(t);
      k = 1;
    } else if (op == Kind::SEP_EMP) {
      k = 1;
    } else {
      switch (op) {
      case Kind::NOT:
      case Kind::AND:
      case Kind::OR:
      case Kind::XOR:
      case Kind::IMPLIES:
      case Kind::ITE:
      case Kind::DISTINCT:
      case Kind::EQUAL:
      case Kind::SEP_STAR:
      case Kind::SEP_WAND:
        break;
      default:
        throw Incomplete{"unsupported spatial context (expected QF-SL)"};
      }
      for (const auto &child : t) {
        if (!child.getSort().isBoolean())
          throw Incomplete{"non-Boolean spatial operand"};
        size_t n = analyze(child);
        k = op == Kind::SEP_STAR || op == Kind::SEP_WAND
                ? std::min<size_t>(k + n, 1048577)
                : std::max(k, n);
      }
    }
    bounds.emplace(t.getId(), k);
    return k;
  }

  // Assert mandatory pure conjuncts in Z3 immediately. For a required
  // star of points-to atoms non-nilness and distinctness are necessary,
  // avoiding enumeration of infeasible alias partitions.
  void assertRoot(z3::solver &solver, const Term &t, const z3::expr &nil) {
    if (!required.insert(t.getId()).second)
      return;
    if (t.getKind() == Kind::AND) {
      for (auto &child : t)
        assertRoot(solver, child, nil);
    } else if (!isSpatial(t)) {
      solver.add(tr.toZ3Expr(t));
    } else {
      threshold = std::max(threshold, analyze(t));
      roots.push_back(t);
      if (t.getKind() == Kind::SEP_PTO) {
        solver.add(tr.toZ3Expr(t[0]) != nil);
        // All assertions describe the very same heap. A top-level
        // singleton therefore fixes every other top-level singleton.
        if (exactCell.isNull())
          exactCell = t;
        else {
          solver.add(tr.toZ3Expr(t[0]) == tr.toZ3Expr(exactCell[0]));
          solver.add(tr.toZ3Expr(t[1]) == tr.toZ3Expr(exactCell[1]));
        }
      }
      if (t.getKind() == Kind::SEP_STAR) {
        z3::expr_vector addresses(nil.ctx());
        addresses.push_back(nil);
        for (auto &c : t)
          if (c.getKind() == Kind::SEP_PTO)
            addresses.push_back(tr.toZ3Expr(c[0]));
        if (addresses.size() > 1)
          solver.add(z3::distinct(addresses));
      }
    }
  }
};

// A large finite domain is indistinguishable from one with 2*k anonymous
// slots: keep counts below k at each end and one state for the middle.
// In contrast an infinite domain can never be exhausted.
struct Domain {
  uint64_t available;
  size_t limit;
  bool infinite;
  std::vector<size_t> bases;

  Domain(const Candidate &c, const Sort &loc, const Sort &data, size_t k) {
    auto n = capacity(loc);
    infinite = !n;
    available = n ? *n - 1 - c.cells.size() : k;
    limit = infinite ? k : std::min<uint64_t>(available, 2 * k);
    auto d = capacity(data);
    for (const auto &cell : c.cells) {
      // One further digit represents any data unequal to all values
      // tested at this address. It must actually exist, even in wands.
      size_t base = 1 + cell.values.size() + (!d || *d > cell.values.size());
      bases.push_back(base);
    }
    if (limit > MaxAnonymous)
      throw Incomplete{"anonymous convolution limit exceeded"};
  }

  uint64_t expand(size_t count) const {
    if (!infinite && available > limit && count > limit / 2)
      return available - (limit - count);
    return count;
  }
};

// Keep exact single heaps independent of both table indexing and the
// support representation. Only materialize the user-selected backend
// when a result is no longer a single heap.
using Value = std::variant<HeapState, Table, Support>;

class Evaluator {
  const Candidate &candidate;
  const Domain &domain;
  const Formula &formula;
  const ConvolutionOptions &options;
  SparseConvolution sparse;
  std::optional<HeapConvolution> dense;
  std::unordered_map<uint64_t, Value> cache;
  size_t cachedBytes = 0;

  HeapConvolution &kernel() {
    if (!dense) {
      size_t n = domain.limit + 1;
      if (n > options.maxStates)
        throw Incomplete{"heap state limit exceeded"};
      for (auto b : domain.bases) {
        if (n > options.maxStates / b)
          throw Incomplete{"heap state limit exceeded"};
        n *= b;
      }
      dense.emplace(domain.bases, domain.limit, domain.infinite);
    }
    return *dense;
  }

  HeapState decode(size_t state) const {
    HeapState h;
    for (size_t base : domain.bases) {
      h.digits.push_back(state % base);
      state /= base;
    }
    h.count = state;
    return h;
  }

  size_t encode(const HeapState &h) const {
    size_t i = h.count;
    for (size_t j = domain.bases.size(); j > 0; --j)
      i = i * domain.bases[j - 1] + h.digits[j - 1];
    return i;
  }

  Value constant(bool value) {
    if (options.sparse)
      return Support{{}, value};
    return Table(kernel().size(), value);
  }

  Value materialize(HeapState h) {
    if (options.sparse)
      return sparse.unit(h);
    Table result(kernel().size());
    result[encode(h)] = 1;
    return result;
  }

  void expand(Value &v) {
    if (auto *h = std::get_if<HeapState>(&v))
      v = materialize(std::move(*h));
  }

  bool join(HeapState &a, const HeapState &b) const {
    if (!domain.infinite && a.count + b.count > domain.limit)
      return false;
    a.count = std::min(domain.limit, a.count + b.count);
    for (size_t i = 0; i < a.digits.size(); ++i) {
      if (a.digits[i] && b.digits[i])
        return false;
      a.digits[i] += b.digits[i];
    }
    return true;
  }

  // A singleton on the left fixes the extension. Forward: scatter the
  // right support into its unions. Transpose: gather Q at these unions;
  // an incompatible extension makes the implication vacuously true.
  Table shift(const HeapState &fixed, const Table &rhs, bool wand) const {
    Table result(rhs.size(), wand);
    size_t offset = encode(fixed) % dense->namedSize();
    for (size_t i = 0; i < rhs.size(); ++i) {
      if (!wand && !rhs[i])
        continue;
      size_t rest = i;
      bool compatible = true;
      for (size_t j = 0; j < domain.bases.size(); ++j) {
        auto base = domain.bases[j];
        if (fixed.digits[j] && rest % base) {
          compatible = false;
          break;
        }
        rest /= base;
      }
      if (!compatible ||
          (!domain.infinite && rest + fixed.count > domain.limit))
        continue;
      size_t joined =
          i + offset +
          std::min(fixed.count, domain.limit - rest) * dense->namedSize();
      if (wand)
        result[i] = rhs[joined];
      else
        result[joined] = 1;
    }
    return result;
  }

  Value negate(Value a) {
    expand(a);
    if (auto *s = std::get_if<Support>(&a))
      s->negated = !s->negated;
    else
      for (auto &v : std::get<Table>(a))
        v = !v;
    return a;
  }

  Value combine(Kind op, Value a, Value b) {
    if (op == Kind::SEP_STAR && std::holds_alternative<HeapState>(b))
      std::swap(a, b);
    if (auto *left = std::get_if<HeapState>(&a)) {
      if (op == Kind::SEP_STAR && std::holds_alternative<HeapState>(b)) {
        if (join(*left, std::get<HeapState>(b)))
          return a;
        return constant(false);
      }
      if (!options.sparse && (op == Kind::SEP_STAR || op == Kind::SEP_WAND)) {
        expand(b);
        return shift(*left, std::get<Table>(b), op == Kind::SEP_WAND);
      }
    }
    expand(a);
    expand(b);
    if (options.sparse) {
      auto &x = std::get<Support>(a), &y = std::get<Support>(b);
      switch (op) {
      case Kind::SEP_STAR:
        return sparse.star(x, y);
      case Kind::SEP_WAND:
        return sparse.wand(x, y);
      case Kind::AND:
        return sparse.intersect(x, y);
      case Kind::OR:
        return sparse.unite(x, y);
      case Kind::IMPLIES:
        x.negated = !x.negated;
        return sparse.unite(x, y);
      case Kind::XOR:
      case Kind::DISTINCT:
      case Kind::EQUAL: {
        auto either = sparse.unite(x, y);
        auto both = sparse.intersect(x, y);
        both.negated = !both.negated;
        auto diff = sparse.intersect(either, both);
        if (op == Kind::EQUAL)
          diff.negated = !diff.negated;
        return diff;
      }
      default:
        throw Incomplete{"unexpected Boolean connective"};
      }
    }
    auto &x = std::get<Table>(a), &y = std::get<Table>(b);
    if (op == Kind::SEP_STAR)
      return kernel().star(x, y);
    if (op == Kind::SEP_WAND)
      return kernel().wand(x, y);
    for (size_t h = 0; h < x.size(); ++h) {
      switch (op) {
      case Kind::AND:
        x[h] &= y[h];
        break;
      case Kind::OR:
        x[h] |= y[h];
        break;
      case Kind::DISTINCT:
      case Kind::XOR:
        x[h] ^= y[h];
        break;
      case Kind::EQUAL:
        x[h] = x[h] == y[h];
        break;
      case Kind::IMPLIES:
        x[h] = !x[h] || y[h];
        break;
      default:
        throw Incomplete{"unexpected Boolean connective"};
      }
    }
    return a;
  }

  Value eval(const Term &t) {
    if (!formula.shared.count(t.getId()))
      return compute(t);
    auto it = cache.find(t.getId());
    if (it != cache.end())
      return it->second;
    auto result = compute(t);
    if (auto *h = std::get_if<HeapState>(&result))
      cachedBytes += h->digits.size() * sizeof(size_t);
    else if (auto *s = std::get_if<Support>(&result))
      for (auto &box : s->boxes)
        cachedBytes += sizeof(Box) + box.allowed.size();
    else
      cachedBytes += std::get<Table>(result).size();
    if (cachedBytes > (64u << 20))
      throw Incomplete{"shared table cache limit exceeded"};
    cache.emplace(t.getId(), result);
    return result;
  }

  Value compute(const Term &t) {
    const auto op = t.getKind();
    auto pure = candidate.pure.find(t.getId());
    if (pure != candidate.pure.end())
      return constant(pure->second);
    if (op == Kind::SEP_EMP || op == Kind::SEP_PTO) {
      HeapState h;
      h.digits.resize(domain.bases.size());
      if (op == Kind::SEP_PTO) {
        auto it = candidate.points.find(t.getId());
        if (it == candidate.points.end())
          return constant(false);
        auto [cell, digit] = it->second;
        h.digits[cell] = digit;
      }
      if (options.singleton)
        return h;
      return materialize(std::move(h));
    }
    Value a = eval(t[0]);
    if (op == Kind::NOT)
      return negate(std::move(a));
    if (op == Kind::ITE) {
      auto yes = combine(Kind::AND, a, eval(t[1]));
      auto no = combine(Kind::AND, negate(std::move(a)), eval(t[2]));
      return combine(Kind::OR, std::move(yes), std::move(no));
    }
    if (op == Kind::DISTINCT && t.getNumChildren() > 2)
      return constant(false);
    for (size_t i = 1; i < t.getNumChildren(); ++i)
      a = combine(op, std::move(a), eval(t[i]));
    return a;
  }

public:
  Evaluator(const Candidate &c, const Domain &d, const Formula &f,
            const ConvolutionOptions &opts)
      : candidate(c), domain(d), formula(f), options(opts),
        sparse(d.bases, d.limit, d.infinite, opts.maxStates) {}

  std::optional<HeapState> solve() {
    if (formula.roots.empty())
      return HeapState{std::vector<size_t>(domain.bases.size())};
    auto sat = eval(formula.roots.front());
    for (size_t i = 1; i < formula.roots.size(); ++i)
      sat = combine(Kind::AND, std::move(sat), eval(formula.roots[i]));
    if (auto *h = std::get_if<HeapState>(&sat))
      return *h;
    if (auto *s = std::get_if<Support>(&sat))
      return sparse.witness(*s);
    auto &table = std::get<Table>(sat);
    auto it = std::find(table.begin(), table.end(), 1);
    if (it == table.end())
      return std::nullopt;
    return decode(it - table.begin());
  }
};

// Re-solve under the entire observation diagram. This permits fresh
// values for Other and anonymous addresses without relying on Z3's
// default interpretation of an otherwise unconstrained symbol.
z3::model materialize(z3::solver &solver, const Candidate &c,
                      const Domain &domain, const HeapState &state,
                      const z3::expr &nil, const z3::sort &data,
                      HeapEntries &heap) {
  auto &ctx = nil.ctx();
  auto fresh = [&](const z3::sort &s) {
    return z3::expr(ctx, Z3_mk_fresh_const(ctx, "sep_witness", s));
  };
  solver.add(z3::mk_and(c.observations));
  HeapEntries symbolic;
  z3::expr_vector addresses(ctx);
  addresses.push_back(nil);
  for (size_t i = 0; i < c.cells.size(); ++i) {
    auto &cell = c.cells[i];
    addresses.push_back(cell.address);
    size_t digit = state.digits[i];
    if (!digit)
      continue;
    if (digit <= cell.values.size())
      symbolic.emplace_back(cell.address, cell.values[digit - 1]);
    else {
      auto other = fresh(data);
      for (const auto &v : cell.values)
        solver.add(other != v);
      symbolic.emplace_back(cell.address, other);
    }
  }
  uint64_t anonymous = domain.expand(state.count);
  if (anonymous > 4096)
    throw Incomplete{"satisfying heap too large to print"};
  auto value = fresh(data);
  for (uint64_t i = 0; i < anonymous; ++i) {
    auto addr = fresh(nil.get_sort());
    symbolic.emplace_back(addr, value);
    addresses.push_back(addr);
  }
  if (anonymous)
    solver.add(z3::distinct(addresses));
  if (solver.check() != z3::sat)
    throw Incomplete{"cannot realize heap witnesses"};
  auto m = solver.get_model();
  for (const auto &[addr, val] : symbolic)
    heap.emplace_back(m.eval(addr, true), m.eval(val, true));
  return m;
}

} // namespace

Result solveConvolution(Z3Bridge &tr, const Sort &loc, const Sort &data,
                        const std::vector<Term> &assertions,
                        const ConvolutionOptions &options, bool produceModels,
                        std::optional<z3::model> &model,
                        HeapEntries &heap) try {
  z3::solver solver(tr.z3Context());
  auto nil = tr.getNilConst(loc);
  Formula f(tr);
  for (const auto &t : assertions)
    f.assertRoot(solver, t, nil);
  for (unsigned i = 0; i < 4096; ++i) {
    auto status = solver.check();
    if (status == z3::unsat)
      return Result(Result::UNSAT);
    if (status == z3::unknown)
      return Result(Result::UNKNOWN, solver.reason_unknown());
    Candidate c(solver.get_model());
    for (const auto &atom : f.atoms)
      c.pure.emplace(atom.getId(), c.observe(tr.toZ3Expr(atom)));
    for (const auto &point : f.points)
      c.addPoint(point.getId(), tr.toZ3Expr(point[0]), tr.toZ3Expr(point[1]),
                 nil);
    Domain domain(c, loc, data, f.threshold);
    auto state = Evaluator(c, domain, f, options).solve();
    if (state) {
      if (produceModels)
        model.emplace(materialize(solver, c, domain, *state, nil,
                                  tr.toZ3Sort(data), heap));
      return Result(Result::SAT);
    }
    if (c.observations.empty())
      return Result(Result::UNSAT);
    solver.add(!z3::mk_and(c.observations));
  }
  throw Incomplete{"background interpretation limit exceeded"};
} catch (const Incomplete &e) {
  return Result(Result::UNKNOWN, "convolution: " + e.reason);
}

} // namespace lotus::sep::detail

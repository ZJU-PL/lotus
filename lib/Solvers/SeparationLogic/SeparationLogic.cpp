#include "Solvers/SeparationLogic/SeparationLogic.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

namespace lotus::sl {
namespace {

using F = std::shared_ptr<const Formula>;

F make(Formula::Kind k, std::vector<F> c = {}) {
  auto p = std::shared_ptr<Formula>(new Formula(k));
  p->d_children = std::move(c);
  return p;
}

bool eval(const Formula &f, const Heap &h) {
  const auto &c = f.children();
  switch (f.kind()) {
  case Formula::Kind::True:
    return true;
  case Formula::Kind::False:
    return false;
  case Formula::Kind::Equal:
    return f.left() == f.right();
  case Formula::Kind::Emp:
    return h.empty();
  case Formula::Kind::Pto:
    return h.size() == 1 && h.count(f.left()) && f.left() != "nil" &&
           h.at(f.left()) == f.right();
  case Formula::Kind::Not:
    return !eval(*c[0], h);
  case Formula::Kind::And:
    for (const auto &x : c)
      if (!eval(*x, h))
        return false;
    return true;
  case Formula::Kind::Or:
    for (const auto &x : c)
      if (eval(*x, h))
        return true;
    return false;
  case Formula::Kind::Star: {
    if (c.empty())
      return h.empty();
    std::vector<Value> keys;
    keys.reserve(h.size());
    for (const auto &p : h)
      keys.push_back(p.first);
    const size_t n = keys.size();
    const size_t parts = c.size();
    std::function<bool(size_t, Heap)> go = [&](size_t i, Heap used) -> bool {
      if (i == parts)
        return used.size() == h.size();
      const size_t limit = size_t(1) << n;
      for (size_t mask = 0; mask < limit; ++mask) {
        Heap sub;
        bool overlap = false;
        for (size_t j = 0; j < n; ++j) {
          if (mask & (size_t(1) << j)) {
            if (used.count(keys[j]))
              overlap = true;
            else
              sub[keys[j]] = h.at(keys[j]);
          }
        }
        if (!overlap && eval(*c[i], sub)) {
          auto next = used;
          next.insert(sub.begin(), sub.end());
          if (go(i + 1, next))
            return true;
        }
      }
      return false;
    };
    return go(0, {});
  }
  case Formula::Kind::Wand:
    return false;
  }
  return false;
}

void collectSyms(const F &f, std::set<Value> &syms) {
  if (f->kind() == Formula::Kind::Pto || f->kind() == Formula::Kind::Equal) {
    syms.insert(f->left());
    syms.insert(f->right());
  }
  for (const auto &c : f->children())
    collectSyms(c, syms);
}

sep::Term toSepTerm(sep::TermManager &tm, const sep::Sort &valSort,
                    const std::unordered_map<Value, sep::Term> &symMap,
                    const F &f) {
  switch (f->kind()) {
  case Formula::Kind::True:
    return tm.mkTrue();
  case Formula::Kind::False:
    return tm.mkFalse();
  case Formula::Kind::Equal:
    return tm.mkTerm(sep::Kind::EQUAL,
                     {symMap.at(f->left()), symMap.at(f->right())});
  case Formula::Kind::Emp:
    return tm.mkSepEmp();
  case Formula::Kind::Pto:
    return tm.mkTerm(sep::Kind::SEP_PTO,
                     {symMap.at(f->left()), symMap.at(f->right())});
  case Formula::Kind::Not:
    return tm.mkTerm(sep::Kind::NOT,
                     {toSepTerm(tm, valSort, symMap, f->children()[0])});
  case Formula::Kind::And: {
    if (f->children().empty())
      return tm.mkTrue();
    if (f->children().size() == 1)
      return toSepTerm(tm, valSort, symMap, f->children()[0]);
    std::vector<sep::Term> cs;
    for (const auto &c : f->children())
      cs.push_back(toSepTerm(tm, valSort, symMap, c));
    return tm.mkTerm(sep::Kind::AND, cs);
  }
  case Formula::Kind::Or: {
    if (f->children().empty())
      return tm.mkFalse();
    if (f->children().size() == 1)
      return toSepTerm(tm, valSort, symMap, f->children()[0]);
    std::vector<sep::Term> cs;
    for (const auto &c : f->children())
      cs.push_back(toSepTerm(tm, valSort, symMap, c));
    return tm.mkTerm(sep::Kind::OR, cs);
  }
  case Formula::Kind::Star: {
    if (f->children().empty())
      return tm.mkSepEmp();
    if (f->children().size() == 1)
      return toSepTerm(tm, valSort, symMap, f->children()[0]);
    std::vector<sep::Term> cs;
    for (const auto &c : f->children())
      cs.push_back(toSepTerm(tm, valSort, symMap, c));
    return tm.mkTerm(sep::Kind::SEP_STAR, cs);
  }
  case Formula::Kind::Wand:
    return tm.mkTerm(sep::Kind::SEP_WAND,
                     {toSepTerm(tm, valSort, symMap, f->children()[0]),
                      toSepTerm(tm, valSort, symMap, f->children()[1])});
  }
  return tm.mkFalse();
}

} // namespace

std::shared_ptr<const Formula> Formula::truth(bool v) {
  return make(v ? Kind::True : Kind::False);
}
std::shared_ptr<const Formula> Formula::equal(Value a, Value b) {
  auto p = std::shared_ptr<Formula>(new Formula(Kind::Equal));
  p->d_left = std::move(a);
  p->d_right = std::move(b);
  return p;
}
std::shared_ptr<const Formula> Formula::emp() { return make(Kind::Emp); }
std::shared_ptr<const Formula> Formula::pto(Value a, Value b) {
  auto p = std::shared_ptr<Formula>(new Formula(Kind::Pto));
  p->d_left = std::move(a);
  p->d_right = std::move(b);
  return p;
}
std::shared_ptr<const Formula> Formula::star(std::vector<F> x) {
  return make(Kind::Star, std::move(x));
}
std::shared_ptr<const Formula> Formula::wand(F a, F b) {
  return make(Kind::Wand, {std::move(a), std::move(b)});
}
std::shared_ptr<const Formula> Formula::neg(F x) {
  return make(Kind::Not, {std::move(x)});
}
std::shared_ptr<const Formula> Formula::all(std::vector<F> x) {
  return make(Kind::And, std::move(x));
}
std::shared_ptr<const Formula> Formula::any(std::vector<F> x) {
  return make(Kind::Or, std::move(x));
}

bool Solver::satisfies(const Formula &f, const Heap &h) { return eval(f, h); }

Result Solver::check(const F &f) const {
  std::set<Value> syms;
  collectSyms(f, syms);

  sep::TermManager tm;
  sep::Solver slv(tm);
  slv.setLogic("QF_ALL");
  slv.setOption("produce-models", "true");
  slv.setOption("incremental", "false");
  sep::Sort intSort = tm.getIntegerSort();
  slv.declareSepHeap(intSort, intSort);

  // Map distinct syntactic ground constants (and "nil") to distinct integers
  std::unordered_map<Value, sep::Term> symMap;
  int64_t nextVal = 1;
  sep::Term nilTerm = tm.mkSepNil(intSort);
  symMap["nil"] = nilTerm;
  slv.assertFormula(tm.mkTerm(sep::Kind::EQUAL, {nilTerm, tm.mkInteger(0)}));
  for (const auto &s : syms) {
    if (s == "nil")
      continue;
    sep::Term c = tm.mkConst(intSort, s);
    symMap[s] = c;
    slv.assertFormula(tm.mkTerm(sep::Kind::EQUAL, {c, tm.mkInteger(nextVal++)}));
  }

  slv.assertFormula(toSepTerm(tm, intSort, symMap, f));
  sep::Result r = slv.checkSat();
  if (!r.isSat())
    return {false, {}};

  std::unordered_map<int64_t, Value> invMap;
  for (const auto &kv : symMap) {
    if (kv.first == "nil")
      continue;
    invMap[slv.getValue(kv.second).getInt64Value()] = kv.first;
  }

  auto decodeVal = [&](int64_t v) -> Value {
    auto it = invMap.find(v);
    if (it != invMap.end())
      return it->second;
    if (v == 0)
      return "nil";
    return "__fresh_" + std::to_string(v);
  };

  Heap outHeap;
  sep::Term heapExpr = slv.getValueSepHeap();
  if (heapExpr.getKind() == sep::Kind::SEP_PTO) {
    outHeap[decodeVal(heapExpr[0].getInt64Value())] =
        decodeVal(heapExpr[1].getInt64Value());
  } else if (heapExpr.getKind() == sep::Kind::SEP_STAR) {
    for (const auto &child : heapExpr) {
      if (child.getKind() == sep::Kind::SEP_PTO) {
        outHeap[decodeVal(child[0].getInt64Value())] =
            decodeVal(child[1].getInt64Value());
      }
    }
  }
  return {true, std::move(outHeap)};
}

} // namespace lotus::sl

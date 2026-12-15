#include "Solvers/SeparationLogic/SepSolver.h"
#include "Solvers/SeparationLogic/SepZ3Bridge.h"
#include "SepConvolution.h"

#include "z3++.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lotus::sep {

namespace {

// ---------------------------------------------------------------------------
// Logic Metadata
// ---------------------------------------------------------------------------

struct LogicInfo {
  bool isSet = false;
  std::string rawName;
  bool isQuantified = true;
  bool sepEnabled = false;

  void parse(const std::string &logic) {
    if (logic.empty())
      throw SepException("Empty logic string");
    rawName = logic;
    isSet = true;

    std::string rest = logic;
    if (rest.rfind("HO_", 0) == 0)
      rest = rest.substr(3);

    if (rest == "QF_ALL") {
      isQuantified = false;
      sepEnabled = true;
    } else if (rest == "ALL" || rest == "HORN") {
      isQuantified = true;
      sepEnabled = true;
    } else if (rest == "QF_SAT") {
      isQuantified = false;
      sepEnabled = false;
    } else if (rest == "SAT") {
      isQuantified = true;
      sepEnabled = false;
    } else {
      if (rest.rfind("QF_", 0) == 0) {
        isQuantified = false;
        rest = rest.substr(3);
      } else {
        isQuantified = true;
      }
      sepEnabled = (rest.rfind("SEP_", 0) == 0 || rest == "SEP");
    }
  }
};

// ---------------------------------------------------------------------------
// AST Inspection Helpers
// ---------------------------------------------------------------------------

bool containsAnySepKind(const Term &term, Term *firstOffending = nullptr) {
  std::vector<Term> stack{term};
  std::unordered_set<uint64_t> seen;
  while (!stack.empty()) {
    Term cur = stack.back();
    stack.pop_back();
    if (!seen.insert(cur.getId()).second)
      continue;
    Kind k = cur.getKind();
    if (k == Kind::SEP_EMP || k == Kind::SEP_PTO || k == Kind::SEP_STAR ||
        k == Kind::SEP_WAND || k == Kind::SEP_NIL) {
      if (firstOffending)
        *firstOffending = cur;
      return true;
    }
    for (size_t i = 0; i < cur.getNumChildren(); ++i)
      stack.push_back(cur[i]);
  }
  return false;
}

bool containsBoundVar(const Term &term) {
  std::vector<Term> stack{term};
  std::unordered_set<uint64_t> seen;
  while (!stack.empty()) {
    Term cur = stack.back();
    stack.pop_back();
    if (!seen.insert(cur.getId()).second)
      continue;
    if (cur.getKind() == Kind::BOUND_VARIABLE)
      return true;
    for (size_t i = 0; i < cur.getNumChildren(); ++i)
      stack.push_back(cur[i]);
  }
  return false;
}

void collectFreeConsts(const Term &term, std::vector<Term> &out,
                       std::unordered_set<uint64_t> &seenIds) {
  std::vector<Term> stack{term};
  std::unordered_set<uint64_t> visited;
  while (!stack.empty()) {
    Term cur = stack.back();
    stack.pop_back();
    if (!visited.insert(cur.getId()).second)
      continue;
    if (cur.getKind() == Kind::CONSTANT && seenIds.insert(cur.getId()).second)
      out.push_back(cur);
    for (size_t i = 0; i < cur.getNumChildren(); ++i)
      stack.push_back(cur[i]);
  }
}

void collectUninterpFuncTerms(const Term &term, std::vector<Term> &ufApps,
                              std::unordered_set<uint64_t> &seenIds) {
  std::vector<Term> stack{term};
  std::unordered_set<uint64_t> visited;
  while (!stack.empty()) {
    Term cur = stack.back();
    stack.pop_back();
    if (!visited.insert(cur.getId()).second)
      continue;
    if (cur.getKind() == Kind::APPLY_UF && !containsBoundVar(cur) &&
        seenIds.insert(cur.getId()).second)
      ufApps.push_back(cur);
    for (size_t i = 0; i < cur.getNumChildren(); ++i)
      stack.push_back(cur[i]);
  }
}

void validateHeapTypesInTerm(const Term &term, const Sort &locSort,
                             const Sort &dataSort) {
  std::vector<Term> stack{term};
  std::unordered_set<uint64_t> seen;
  while (!stack.empty()) {
    Term cur = stack.back();
    stack.pop_back();
    if (!seen.insert(cur.getId()).second)
      continue;
    Kind k = cur.getKind();
    if (k == Kind::SEP_PTO) {
      if (cur[0].getSort() != locSort || cur[1].getSort() != dataSort) {
        std::ostringstream oss;
        oss << "ERROR: the separation logic heap type has already been set to "
            << locSort << " -> " << dataSort
            << " but we have a constraint that uses different heap types, "
               "offending atom is "
            << cur << " with associated heap type " << cur[0].getSort()
            << " -> " << cur[1].getSort();
        throw SepException(oss.str());
      }
    } else if (k == Kind::SEP_NIL) {
      if (cur.getSort() != locSort) {
        std::ostringstream oss;
        oss << "ERROR: sep.nil sort " << cur.getSort()
            << " does not match declared heap location sort " << locSort;
        throw SepException(oss.str());
      }
    }
    for (size_t i = 0; i < cur.getNumChildren(); ++i)
      stack.push_back(cur[i]);
  }
}

bool isFiniteSort(const Sort &s) {
  switch (s.getKind()) {
  case SortKind::BOOL:
  case SortKind::BITVECTOR:
    return true;
  case SortKind::INT:
  case SortKind::REAL:
  case SortKind::UNINTERPRETED:
  case SortKind::ARRAY:
  case SortKind::SET:
  case SortKind::FUNCTION:
    return false;
  case SortKind::DATATYPE: {
    const auto &dt = s.getDatatypeDecl();
    for (const auto &c : dt.constructors) {
      for (const auto &sel : c.selectors) {
        if (sel.sort == s || !isFiniteSort(sel.sort))
          return false;
      }
    }
    return true;
  }
  default:
    return false;
  }
}

bool isMonotonicLocationSort(const Sort &s, bool isQuantified) {
  if (s.isUninterpretedSort())
    return !isQuantified;
  return !isFiniteSort(s);
}

// ---------------------------------------------------------------------------
// Preprocessing: sep-pre-skolem-emp, polarity purification, positive exists
// ---------------------------------------------------------------------------

void getPolarity(Kind k, size_t childIdx, bool hasPol, bool pol, bool &outHasPol,
                 bool &outPol) {
  if (k == Kind::AND || k == Kind::OR || k == Kind::SEP_STAR) {
    outHasPol = hasPol;
    outPol = pol;
  } else if (k == Kind::IMPLIES) {
    outHasPol = hasPol;
    outPol = (childIdx == 0) ? !pol : pol;
  } else if (k == Kind::NOT) {
    outHasPol = hasPol;
    outPol = !pol;
  } else if (k == Kind::ITE) {
    outHasPol = (childIdx != 0) && hasPol;
    outPol = pol;
  } else if (k == Kind::FORALL || k == Kind::EXISTS) {
    outHasPol = (childIdx == 1) && hasPol;
    outPol = pol;
  } else {
    outHasPol = false;
    outPol = false;
  }
}

void getEntailPolarity(Kind k, size_t childIdx, bool hasPol, bool pol,
                       bool &outHasPol, bool &outPol) {
  if (k == Kind::AND || k == Kind::OR || k == Kind::SEP_STAR) {
    outHasPol = hasPol && pol != (k == Kind::OR);
    outPol = pol;
  } else if (k == Kind::IMPLIES) {
    outHasPol = hasPol && !pol;
    outPol = (childIdx == 0) ? !pol : pol;
  } else if (k == Kind::NOT) {
    outHasPol = hasPol;
    outPol = !pol;
  } else {
    outHasPol = false;
    outPol = false;
  }
}

Term applyPreSkolemEmp(TermManager &tm, const Sort &locSort,
                       const Sort &dataSort, const Term &n, bool pol,
                       std::map<std::pair<bool, uint64_t>, Term> &cache) {
  auto key = std::make_pair(pol, n.getId());
  auto it = cache.find(key);
  if (it != cache.end())
    return it->second;

  Term res = n;
  if (n.getKind() == Kind::SEP_EMP) {
    if (!pol) {
      Term ex = tm.mkConst(locSort, "__pre_ex");
      Term ey = tm.mkConst(dataSort, "__pre_ey");
      res = tm.mkTerm(
          Kind::NOT,
          {tm.mkTerm(Kind::SEP_STAR,
                     {tm.mkTerm(Kind::SEP_PTO, {ex, ey}), tm.mkTrue()})});
    }
  } else if (n.getKind() != Kind::FORALL && n.getKind() != Kind::EXISTS &&
             n.getNumChildren() > 0) {
    std::vector<Term> children;
    bool changed = false;
    for (size_t i = 0; i < n.getNumChildren(); ++i) {
      bool newHasPol = false, newPol = false;
      getPolarity(n.getKind(), i, true, pol, newHasPol, newPol);
      Term nc = n[i];
      if (newHasPol) {
        nc = applyPreSkolemEmp(tm, locSort, dataSort, n[i], newPol, cache);
        changed = changed || (nc != n[i]);
      }
      children.push_back(nc);
    }
    if (changed)
      res = tm.mkTerm(n.getKind(), n.getIndices(), children);
  }
  cache[key] = res;
  return res;
}

Term purifySpatialBooleanConnectives(
    TermManager &tm, const Term &n, std::unordered_map<uint64_t, Term> &cache) {
  auto it = cache.find(n.getId());
  if (it != cache.end())
    return it->second;

  Kind k = n.getKind();
  if (n.getNumChildren() == 0) {
    cache[n.getId()] = n;
    return n;
  }

  std::vector<Term> cs;
  bool changed = false;
  for (size_t i = 0; i < n.getNumChildren(); ++i) {
    if ((k == Kind::FORALL || k == Kind::EXISTS) && i == 0) {
      cs.push_back(n[i]);
    } else if (k == Kind::APPLY_UF && i == 0) {
      cs.push_back(n[i]);
    } else {
      Term c = purifySpatialBooleanConnectives(tm, n[i], cache);
      changed = changed || (c != n[i]);
      cs.push_back(c);
    }
  }

  Term res = n;
  if (k == Kind::EQUAL && cs[0].getSort().isBoolean() &&
      (TermManager::isSpatial(cs[0]) || TermManager::isSpatial(cs[1]))) {
    Term imp1 = tm.mkTerm(Kind::IMPLIES, {cs[0], cs[1]});
    Term imp2 = tm.mkTerm(Kind::IMPLIES, {cs[1], cs[0]});
    res = tm.mkTerm(Kind::AND, {imp1, imp2});
  } else if (k == Kind::DISTINCT && cs[0].getSort().isBoolean()) {
    bool anySpatial = false;
    for (const auto &c : cs) {
      if (TermManager::isSpatial(c)) {
        anySpatial = true;
        break;
      }
    }
    if (anySpatial) {
      std::vector<Term> pairs;
      for (size_t i = 0; i < cs.size(); ++i) {
        for (size_t j = i + 1; j < cs.size(); ++j) {
          Term eq = tm.mkTerm(Kind::EQUAL, {cs[i], cs[j]});
          pairs.push_back(purifySpatialBooleanConnectives(
              tm, tm.mkTerm(Kind::NOT, {eq}), cache));
        }
      }
      res = (pairs.size() == 1) ? pairs[0] : tm.mkTerm(Kind::AND, pairs);
    } else if (changed) {
      res = tm.mkTerm(k, cs);
    }
  } else if (k == Kind::XOR &&
             (TermManager::isSpatial(cs[0]) || TermManager::isSpatial(cs[1]))) {
    Term cur = cs[0];
    for (size_t i = 1; i < cs.size(); ++i) {
      Term a = cur, b = cs[i];
      Term c1 = tm.mkTerm(Kind::OR, {a, b});
      Term c2 = tm.mkTerm(
          Kind::OR, {tm.mkTerm(Kind::NOT, {a}), tm.mkTerm(Kind::NOT, {b})});
      cur = tm.mkTerm(Kind::AND, {c1, c2});
    }
    res = cur;
  } else if (k == Kind::ITE && TermManager::isSpatial(cs[0])) {
    Term c1 = tm.mkTerm(Kind::IMPLIES, {cs[0], cs[1]});
    Term c2 = tm.mkTerm(Kind::IMPLIES, {tm.mkTerm(Kind::NOT, {cs[0]}), cs[2]});
    res = tm.mkTerm(Kind::AND, {c1, c2});
  } else if (changed) {
    if (k == Kind::APPLY_CONSTRUCTOR || k == Kind::APPLY_SELECTOR ||
        k == Kind::APPLY_TESTER)
      res = tm.mkNamedOpTerm(k, n.getOpName(), n.getSort(), cs);
    else if (k == Kind::CONST_ARRAY)
      res = tm.mkConstArray(n.getSort(), cs[0]);
    else
      res = tm.mkTerm(k, n.getIndices(), cs);
  }

  cache[n.getId()] = res;
  return res;
}

Term substBoundVars(TermManager &tm, const Term &n,
                    const std::unordered_map<uint64_t, Term> &sub,
                    std::unordered_map<uint64_t, Term> &cache) {
  auto sIt = sub.find(n.getId());
  if (sIt != sub.end())
    return sIt->second;
  auto cIt = cache.find(n.getId());
  if (cIt != cache.end())
    return cIt->second;
  if (n.getNumChildren() == 0)
    return n;

  Kind k = n.getKind();
  std::unordered_map<uint64_t, Term> subCopy;
  const std::unordered_map<uint64_t, Term> *useSub = &sub;
  if (k == Kind::FORALL || k == Kind::EXISTS) {
    subCopy = sub;
    for (const auto &v : n[0])
      subCopy.erase(v.getId());
    useSub = &subCopy;
  }
  std::vector<Term> cs;
  bool changed = false;
  for (size_t i = 0; i < n.getNumChildren(); ++i) {
    if ((k == Kind::FORALL || k == Kind::EXISTS) && i == 0) {
      cs.push_back(n[i]);
    } else if (k == Kind::APPLY_UF && i == 0) {
      cs.push_back(n[i]);
    } else {
      std::unordered_map<uint64_t, Term> localCache;
      Term c = (useSub == &sub)
                   ? substBoundVars(tm, n[i], sub, cache)
                   : substBoundVars(tm, n[i], *useSub, localCache);
      changed = changed || (c != n[i]);
      cs.push_back(c);
    }
  }
  Term res = n;
  if (changed) {
    if (k == Kind::APPLY_CONSTRUCTOR || k == Kind::APPLY_SELECTOR ||
        k == Kind::APPLY_TESTER)
      res = tm.mkNamedOpTerm(k, n.getOpName(), n.getSort(), cs);
    else if (k == Kind::CONST_ARRAY)
      res = tm.mkConstArray(n.getSort(), cs[0]);
    else
      res = tm.mkTerm(k, n.getIndices(), cs);
  }
  if (useSub == &sub)
    cache[n.getId()] = res;
  return res;
}

Term skolemizeTopExistentials(TermManager &tm, const Term &n, bool pol) {
  Kind k = n.getKind();
  if (k == Kind::NOT) {
    Term inner = skolemizeTopExistentials(tm, n[0], !pol);
    return (inner == n[0]) ? n : tm.mkTerm(Kind::NOT, {inner});
  }
  if ((k == Kind::AND && pol) || (k == Kind::OR && !pol)) {
    std::vector<Term> cs;
    bool changed = false;
    for (const auto &c : n) {
      Term sc = skolemizeTopExistentials(tm, c, pol);
      changed = changed || (sc != c);
      cs.push_back(sc);
    }
    return changed ? tm.mkTerm(k, cs) : n;
  }
  if ((k == Kind::EXISTS && pol) || (k == Kind::FORALL && !pol)) {
    std::unordered_map<uint64_t, Term> sub;
    for (const auto &bv : n[0]) {
      sub[bv.getId()] = tm.mkConst(bv.getSort(), "__sk_" + bv.getSymbol());
    }
    std::unordered_map<uint64_t, Term> cache;
    Term inst = substBoundVars(tm, n[1], sub, cache);
    return skolemizeTopExistentials(tm, inst, pol);
  }
  return n;
}

// ---------------------------------------------------------------------------
// Z3 Translation Layer
// ---------------------------------------------------------------------------










// ---------------------------------------------------------------------------
// Set Representation: Bounded Boolean Vectors OR Unbounded Array Loc Bool
// ---------------------------------------------------------------------------

bool astEqual(const z3::expr &a, const z3::expr &b) {
  return Z3_is_eq_ast(a.ctx(), a, b);
}

void addUniqueZ3Val(std::vector<z3::expr> &vec, const z3::expr &v) {
  for (const auto &x : vec) {
    if (astEqual(x, v))
      return;
  }
  vec.push_back(v);
}

void removeZ3Val(std::vector<z3::expr> &vec, const z3::expr &v) {
  vec.erase(std::remove_if(vec.begin(), vec.end(),
                           [&](const z3::expr &x) { return astEqual(x, v); }),
            vec.end());
}

struct SetRep {
  bool isBounded = false;
  std::optional<z3::expr> arrayExpr;
  std::vector<z3::expr> univ;
  std::vector<z3::expr> mem;

  static SetRep makeUnbounded(const z3::expr &arr) {
    SetRep s;
    s.isBounded = false;
    s.arrayExpr = arr;
    return s;
  }

  static SetRep makeBounded(std::vector<z3::expr> u, std::vector<z3::expr> m) {
    SetRep s;
    s.isBounded = true;
    s.univ = std::move(u);
    s.mem = std::move(m);
    return s;
  }
};

// Extract finite set elements from an arbitrary Z3 Array Loc Bool expression
// (used only when boundKind == BOUND_INVALID).
bool extractFiniteSetFromModelExpr(const z3::model &m, const z3::expr &rawExpr,
                                   const z3::sort &locSort,
                                   std::vector<z3::expr> &outValues);

bool collectLambdaEqDisjuncts(const z3::model &m, const z3::expr &body,
                              std::vector<z3::expr> &outValues) {
  if (body.is_false())
    return true;
  if (body.is_true())
    return false;
  if (body.is_app()) {
    Z3_decl_kind dk = body.decl().decl_kind();
    if (dk == Z3_OP_EQ) {
      z3::expr a = body.arg(0);
      z3::expr b = body.arg(1);
      if (a.is_var() && !b.is_var()) {
        addUniqueZ3Val(outValues, m.eval(b, true));
        return true;
      }
      if (b.is_var() && !a.is_var()) {
        addUniqueZ3Val(outValues, m.eval(a, true));
        return true;
      }
      return false;
    }
    if (dk == Z3_OP_OR) {
      for (unsigned i = 0; i < body.num_args(); ++i) {
        if (!collectLambdaEqDisjuncts(m, body.arg(i), outValues))
          return false;
      }
      return true;
    }
    if (dk == Z3_OP_ITE) {
      z3::expr cond = body.arg(0);
      z3::expr th = body.arg(1);
      z3::expr el = body.arg(2);
      if (th.is_true() && collectLambdaEqDisjuncts(m, cond, outValues) &&
          collectLambdaEqDisjuncts(m, el, outValues)) {
        return true;
      }
      return false;
    }
  }
  return false;
}

bool extractFiniteSetFromModelExpr(const z3::model &m, const z3::expr &rawExpr,
                                   const z3::sort &locSort,
                                   std::vector<z3::expr> &outValues) {
  outValues.clear();
  z3::expr e = m.eval(rawExpr, true);

  if (locSort.is_bool()) {
    z3::expr t = m.ctx().bool_val(true);
    z3::expr f = m.ctx().bool_val(false);
    if (m.eval(z3::select(e, t), true).is_true())
      outValues.push_back(t);
    if (m.eval(z3::select(e, f), true).is_true())
      outValues.push_back(f);
    return true;
  }
  if (locSort.sort_kind() == Z3_UNINTERPRETED_SORT) {
    Z3_ast_vector univ = Z3_model_get_sort_universe(m.ctx(), m, locSort);
    if (univ) {
      z3::expr_vector uvec(m.ctx(), univ);
      for (unsigned i = 0; i < uvec.size(); ++i) {
        if (m.eval(z3::select(e, uvec[i]), true).is_true())
          addUniqueZ3Val(outValues, uvec[i]);
      }
      return true;
    }
  }

  if (e.is_quantifier() && e.is_lambda())
    return collectLambdaEqDisjuncts(m, e.body(), outValues);
  if (!e.is_app())
    return false;

  Z3_decl_kind dk = e.decl().decl_kind();
  if (dk == Z3_OP_CONST_ARRAY)
    return e.arg(0).is_false();
  if (dk == Z3_OP_STORE) {
    std::vector<z3::expr> base;
    if (!extractFiniteSetFromModelExpr(m, e.arg(0), locSort, base))
      return false;
    z3::expr idx = m.eval(e.arg(1), true);
    z3::expr val = m.eval(e.arg(2), true);
    if (val.is_true())
      addUniqueZ3Val(base, idx);
    else if (val.is_false())
      removeZ3Val(base, idx);
    else
      return false;
    outValues = std::move(base);
    return true;
  }
  if (dk == Z3_OP_SET_UNION || dk == Z3_OP_SET_INTERSECT ||
      dk == Z3_OP_SET_DIFFERENCE || dk == Z3_OP_ARRAY_MAP) {
    if (e.num_args() == 2) {
      std::vector<z3::expr> a, b;
      if (extractFiniteSetFromModelExpr(m, e.arg(0), locSort, a) &&
          extractFiniteSetFromModelExpr(m, e.arg(1), locSort, b)) {
        for (const auto &v : a) {
          if (m.eval(z3::select(e, v), true).is_true())
            addUniqueZ3Val(outValues, v);
        }
        for (const auto &v : b) {
          if (m.eval(z3::select(e, v), true).is_true())
            addUniqueZ3Val(outValues, v);
        }
        return true;
      }
    }
  }
  if (dk == Z3_OP_AS_ARRAY) {
    Z3_func_decl fd = Z3_get_as_array_func_decl(m.ctx(), e);
    z3::func_decl f(m.ctx(), fd);
    if (m.has_interp(f)) {
      z3::func_interp fi = m.get_func_interp(f);
      if (fi.else_value().is_false()) {
        for (unsigned i = 0; i < fi.num_entries(); ++i) {
          z3::func_entry ent = fi.entry(i);
          if (ent.value().is_true() && ent.num_args() == 1)
            addUniqueZ3Val(outValues, m.eval(ent.arg(0), true));
        }
        return true;
      }
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// Bound Analysis (port of TheorySep::processAssertion)
// ---------------------------------------------------------------------------

enum class BoundKind { BOUND_DEFAULT, BOUND_STRICT, BOUND_INVALID };

struct BoundInfo {
  BoundKind kind = BoundKind::BOUND_DEFAULT;
  size_t cardMax = 0;
  std::vector<Term> typeRefs;

  void analyze(const std::vector<Term> &assertions) {
    std::map<int, std::map<uint64_t, size_t>> visited;
    std::map<int, std::map<uint64_t, std::vector<Term>>> refs;
    std::map<int, std::map<uint64_t, bool>> refsStrict;
    for (const auto &a : assertions)
      process(a, visited, refs, refsStrict, true, true, false);
  }

  size_t process(const Term &n,
                 std::map<int, std::map<uint64_t, size_t>> &visited,
                 std::map<int, std::map<uint64_t, std::vector<Term>>> &refs,
                 std::map<int, std::map<uint64_t, bool>> &refsStrict, bool pol,
                 bool hasPol, bool underSpatial) {
    int index = hasPol ? (pol ? 1 : -1) : 0;
    uint64_t id = n.getId();
    auto it = visited[index].find(id);
    if (it != visited[index].end())
      return it->second;

    size_t card = 0;
    Kind k = n.getKind();
    if (k == Kind::SEP_EMP) {
      if (hasPol && pol) {
        refs[index][id].clear();
        refsStrict[index][id] = true;
      } else {
        card = 1;
      }
    } else if (k == Kind::SEP_PTO) {
      if (containsBoundVar(n[0])) {
        if (kind != BoundKind::BOUND_STRICT && kind != BoundKind::BOUND_INVALID)
          kind = BoundKind::BOUND_INVALID;
      } else {
        refs[index][id].push_back(n[0]);
      }
      if (hasPol && pol) {
        refsStrict[index][id] = true;
      } else {
        card = 1;
      }
    } else {
      bool isSpatialOp = (k == Kind::SEP_WAND || k == Kind::SEP_STAR);
      bool newUnderSpatial = underSpatial || isSpatialOp;
      bool refStrict = isSpatialOp;
      for (size_t i = 0; i < n.getNumChildren(); ++i) {
        if ((k == Kind::FORALL || k == Kind::EXISTS) && i == 0)
          continue;
        if (k == Kind::APPLY_UF && i == 0)
          continue;
        bool newHasPol = false, newPol = false;
        getEntailPolarity(k, i, hasPol, pol, newHasPol, newPol);
        int newIndex = newHasPol ? (newPol ? 1 : -1) : 0;
        size_t ccard = process(n[i], visited, refs, refsStrict, newPol,
                               newHasPol, newUnderSpatial);
        if (k == Kind::SEP_STAR) {
          card += ccard;
        } else if (k == Kind::SEP_WAND) {
          if (i == 1)
            card = ccard;
        } else if (ccard > card) {
          card = ccard;
        }

        if (newUnderSpatial) {
          bool add = true;
          uint64_t cid = n[i].getId();
          if (refsStrict[newIndex].count(cid)) {
            if (!isSpatialOp) {
              if (!refsStrict[index].count(id))
                refsStrict[index][id] = true;
              else
                add = false;
            }
          } else {
            if (isSpatialOp)
              refStrict = false;
          }
          if (add) {
            for (const auto &r : refs[newIndex][cid]) {
              if (std::find(refs[index][id].begin(), refs[index][id].end(), r) ==
                  refs[index][id].end()) {
                refs[index][id].push_back(r);
              }
            }
          }
        }
      }
      if (isSpatialOp && refStrict && k == Kind::SEP_STAR && hasPol && pol)
        refsStrict[index][id] = true;
    }
    visited[index][id] = card;

    if (!underSpatial && (!refs[index][id].empty() || card > 0)) {
      bool add = true;
      if (refsStrict[index].count(id)) {
        if (kind != BoundKind::BOUND_STRICT) {
          kind = BoundKind::BOUND_STRICT;
          cardMax = card;
        } else {
          add = false;
        }
      } else {
        add = (kind != BoundKind::BOUND_STRICT);
      }
      for (const auto &r : refs[index][id]) {
        if (std::find(typeRefs.begin(), typeRefs.end(), r) == typeRefs.end())
          typeRefs.push_back(r);
      }
      if (add && card > cardMax)
        cardMax = card;
    }
    return card;
  }
};

// ---------------------------------------------------------------------------
// Core Separation Logic CEGAR Engine
// ---------------------------------------------------------------------------

using DataLookup = std::function<z3::expr(const z3::expr &)>;

struct Obligation {
  enum class Kind { NEG_STAR, POS_WAND };
  Kind kind;
  Term formula;
  SetRep labelSet;
  DataLookup dataLookup;
  z3::expr guardLit;
  z3::expr activeCond;
  std::vector<Term> posPtoTerms;
};

void collectPositivePtoTerms(const Term &f, std::vector<Term> &out) {
  Kind k = f.getKind();
  if (k == Kind::SEP_PTO) {
    out.push_back(f);
  } else if (k == Kind::AND || k == Kind::SEP_STAR || k == Kind::OR) {
    for (size_t i = 0; i < f.getNumChildren(); ++i)
      collectPositivePtoTerms(f[i], out);
  }
}

size_t computeWandAntecedentCard(const Term &f) {
  Kind k = f.getKind();
  if (k == Kind::SEP_EMP)
    return 0;
  if (k == Kind::SEP_PTO)
    return 1;
  if (k == Kind::SEP_STAR) {
    size_t sum = 0;
    for (size_t i = 0; i < f.getNumChildren(); ++i)
      sum += computeWandAntecedentCard(f[i]);
    return sum;
  }
  if (k == Kind::NOT && f[0].getKind() == Kind::SEP_EMP)
    return 1;
  if (k == Kind::NOT && f[0].getKind() == Kind::SEP_PTO)
    return 1;
  size_t m = 0;
  for (size_t i = 0; i < f.getNumChildren(); ++i) {
    if ((k == Kind::FORALL || k == Kind::EXISTS) && i == 0)
      continue;
    if (k == Kind::APPLY_UF && i == 0)
      continue;
    m = std::max(m, computeWandAntecedentCard(f[i]));
  }
  return m;
}

class SepSolverEngine {
public:
  TermManager &tm;
  Z3Bridge &tr;
  z3::context &zctx;
  z3::solver &z3Slv;
  Sort locSort;
  Sort dataSort;
  bool isQuantified;
  bool sepMinRefine;

  z3::sort zLocSort;
  z3::sort zDataSort;
  z3::expr nilZ3;

  BoundKind boundKind = BoundKind::BOUND_DEFAULT;
  std::vector<z3::expr> refUniverseZ3;
  std::set<std::string> emittedLemmaKeys;
  std::vector<Obligation> obligations;
  bool hasIncompleteQuantSpatial = false;
  uint64_t freshCounter = 0;
  int recursionDepth = 0;

  SepSolverEngine(TermManager &tm_, Z3Bridge &tr_, z3::solver &slv_,
                  const Sort &locS, const Sort &dataS, bool isQuant,
                  bool minRefine, int depth = 0)
      : tm(tm_), tr(tr_), zctx(tr_.z3Context()), z3Slv(slv_), locSort(locS),
        dataSort(dataS), isQuantified(isQuant), sepMinRefine(minRefine),
        zLocSort(tr.toZ3Sort(locS)), zDataSort(tr.toZ3Sort(dataS)),
        nilZ3(tr.getNilConst(locS)), recursionDepth(depth) {}

  z3::sort setSortZ3() const {
    return z3::sort(zctx, Z3_mk_set_sort(zctx, zLocSort));
  }

  z3::expr freshLocVar(const char *prefix) {
    std::string name = std::string(prefix) + "_" +
                       std::to_string(recursionDepth) + "_" +
                       std::to_string(freshCounter++);
    return zctx.constant(name.c_str(), zLocSort);
  }

  z3::expr freshBoolVar(const char *prefix) {
    std::string name = std::string(prefix) + "_" +
                       std::to_string(recursionDepth) + "_" +
                       std::to_string(freshCounter++);
    return zctx.bool_const(name.c_str());
  }

  z3::func_decl freshMapDecl(const char *prefix) {
    std::string name = std::string(prefix) + "_" +
                       std::to_string(recursionDepth) + "_" +
                       std::to_string(freshCounter++);
    return zctx.function(name.c_str(), zLocSort, zDataSort);
  }

  z3::func_decl freshSkolemSetFunc(const char *prefix,
                                   const z3::sort_vector &dom) {
    std::string name = std::string(prefix) + "_" +
                       std::to_string(recursionDepth) + "_" +
                       std::to_string(freshCounter++);
    return zctx.function(name.c_str(), dom, setSortZ3());
  }

  z3::func_decl freshSkolemMapFunc(const char *prefix,
                                   const z3::sort_vector &dom) {
    std::string name = std::string(prefix) + "_" +
                       std::to_string(recursionDepth) + "_" +
                       std::to_string(freshCounter++);
    z3::sort_vector full = dom;
    full.push_back(zLocSort);
    return zctx.function(name.c_str(), full, zDataSort);
  }

  // ---- SetRep Operations ----

  SetRep freshBoundedSetOver(const char *prefix,
                             const std::vector<z3::expr> &univ) {
    std::vector<z3::expr> mem;
    mem.reserve(univ.size());
    for (size_t i = 0; i < univ.size(); ++i)
      mem.push_back(freshBoolVar(prefix));
    // Extensionality over potentially aliasing universe terms
    for (size_t i = 0; i < univ.size(); ++i) {
      for (size_t j = i + 1; j < univ.size(); ++j) {
        if (!astEqual(univ[i], univ[j]))
          z3Slv.add(z3::implies(univ[i] == univ[j], mem[i] == mem[j]));
      }
    }
    return SetRep::makeBounded(univ, std::move(mem));
  }

  SetRep freshSetVar(const char *prefix,
                     const std::vector<z3::expr> *overrideUniv = nullptr) {
    if (overrideUniv != nullptr)
      return freshBoundedSetOver(prefix, *overrideUniv);
    if (boundKind != BoundKind::BOUND_INVALID)
      return freshBoundedSetOver(prefix, refUniverseZ3);
    std::string name = std::string(prefix) + "_" +
                       std::to_string(recursionDepth) + "_" +
                       std::to_string(freshCounter++);
    return SetRep::makeUnbounded(zctx.constant(name.c_str(), setSortZ3()));
  }

  SetRep makeSetFromElems(const std::vector<z3::expr> &elems,
                          const std::vector<z3::expr> *overrideUniv = nullptr) {
    if (boundKind == BoundKind::BOUND_INVALID && overrideUniv == nullptr) {
      z3::expr u = z3::empty_set(zLocSort);
      for (const auto &e : elems)
        u = z3::store(u, e, zctx.bool_val(true));
      return SetRep::makeUnbounded(u);
    }
    const auto &u = overrideUniv ? *overrideUniv : refUniverseZ3;
    std::vector<z3::expr> mem;
    mem.reserve(u.size());
    for (const auto &r : u) {
      z3::expr_vector eqs(zctx);
      for (const auto &el : elems)
        eqs.push_back(r == el);
      mem.push_back(eqs.empty() ? zctx.bool_val(false) : z3::mk_or(eqs));
    }
    return SetRep::makeBounded(u, std::move(mem));
  }

  z3::expr setMember(const z3::expr &loc, const SetRep &s) const {
    if (!s.isBounded)
      return z3::select(*s.arrayExpr, loc);
    z3::expr_vector disj(zctx);
    for (size_t i = 0; i < s.univ.size(); ++i)
      disj.push_back((loc == s.univ[i]) && s.mem[i]);
    return disj.empty() ? zctx.bool_val(false) : z3::mk_or(disj);
  }

  z3::expr setIsEmpty(const SetRep &s) const {
    if (!s.isBounded)
      return *s.arrayExpr == z3::empty_set(zLocSort);
    z3::expr_vector conj(zctx);
    for (const auto &b : s.mem)
      conj.push_back(!b);
    return conj.empty() ? zctx.bool_val(true) : z3::mk_and(conj);
  }

  z3::expr setEqualsSingleton(const SetRep &s, const z3::expr &loc) const {
    if (!s.isBounded) {
      z3::expr sng =
          z3::store(z3::empty_set(zLocSort), loc, zctx.bool_val(true));
      return *s.arrayExpr == sng;
    }
    z3::expr_vector inU(zctx);
    z3::expr_vector match(zctx);
    for (size_t i = 0; i < s.univ.size(); ++i) {
      inU.push_back(s.univ[i] == loc);
      match.push_back(s.mem[i] == (s.univ[i] == loc));
    }
    z3::expr hasLoc = inU.empty() ? zctx.bool_val(false) : z3::mk_or(inU);
    return hasLoc && (match.empty() ? zctx.bool_val(true) : z3::mk_and(match));
  }

  static bool sameUniv(const SetRep &a, const SetRep &b) {
    if (a.univ.size() != b.univ.size())
      return false;
    for (size_t i = 0; i < a.univ.size(); ++i) {
      if (!astEqual(a.univ[i], b.univ[i]))
        return false;
    }
    return true;
  }

  SetRep setUnion(const std::vector<SetRep> &sets) const {
    if (sets.empty()) {
      return (boundKind != BoundKind::BOUND_INVALID)
                 ? SetRep::makeBounded(
                       refUniverseZ3,
                       std::vector<z3::expr>(refUniverseZ3.size(),
                                             zctx.bool_val(false)))
                 : SetRep::makeUnbounded(z3::empty_set(zLocSort));
    }
    if (!sets[0].isBounded) {
      z3::expr u = *sets[0].arrayExpr;
      for (size_t i = 1; i < sets.size(); ++i)
        u = z3::set_union(u, *sets[i].arrayExpr);
      return SetRep::makeUnbounded(u);
    }
    bool allSame = true;
    for (size_t i = 1; i < sets.size(); ++i) {
      if (!sets[i].isBounded || !sameUniv(sets[0], sets[i])) {
        allSame = false;
        break;
      }
    }
    if (allSame) {
      std::vector<z3::expr> mem;
      mem.reserve(sets[0].univ.size());
      for (size_t j = 0; j < sets[0].univ.size(); ++j) {
        z3::expr_vector d(zctx);
        for (const auto &s : sets)
          d.push_back(s.mem[j]);
        mem.push_back(z3::mk_or(d));
      }
      return SetRep::makeBounded(sets[0].univ, std::move(mem));
    }
    std::vector<z3::expr> mergedU;
    for (const auto &s : sets) {
      for (const auto &u : s.univ)
        addUniqueZ3Val(mergedU, u);
    }
    std::vector<z3::expr> mem;
    mem.reserve(mergedU.size());
    for (const auto &r : mergedU) {
      z3::expr_vector d(zctx);
      for (const auto &s : sets)
        d.push_back(setMember(r, s));
      mem.push_back(z3::mk_or(d));
    }
    return SetRep::makeBounded(std::move(mergedU), std::move(mem));
  }

  z3::expr setEquals(const SetRep &a, const SetRep &b) const {
    if (!a.isBounded && !b.isBounded)
      return *a.arrayExpr == *b.arrayExpr;
    if (a.isBounded && b.isBounded && sameUniv(a, b)) {
      z3::expr_vector eqs(zctx);
      for (size_t i = 0; i < a.mem.size(); ++i)
        eqs.push_back(a.mem[i] == b.mem[i]);
      return eqs.empty() ? zctx.bool_val(true) : z3::mk_and(eqs);
    }
    z3::expr_vector eqs(zctx);
    for (size_t i = 0; i < a.univ.size(); ++i)
      eqs.push_back(a.mem[i] == setMember(a.univ[i], b));
    for (size_t j = 0; j < b.univ.size(); ++j)
      eqs.push_back(b.mem[j] == setMember(b.univ[j], a));
    return eqs.empty() ? zctx.bool_val(true) : z3::mk_and(eqs);
  }

  z3::expr setDisjoint(const SetRep &a, const SetRep &b) const {
    if (!a.isBounded && !b.isBounded) {
      return z3::set_intersect(*a.arrayExpr, *b.arrayExpr) ==
             z3::empty_set(zLocSort);
    }
    if (a.isBounded && b.isBounded && sameUniv(a, b)) {
      z3::expr_vector conj(zctx);
      for (size_t i = 0; i < a.mem.size(); ++i)
        conj.push_back(!(a.mem[i] && b.mem[i]));
      return conj.empty() ? zctx.bool_val(true) : z3::mk_and(conj);
    }
    if (a.isBounded) {
      z3::expr_vector conj(zctx);
      for (size_t i = 0; i < a.univ.size(); ++i)
        conj.push_back(!(a.mem[i] && setMember(a.univ[i], b)));
      return conj.empty() ? zctx.bool_val(true) : z3::mk_and(conj);
    }
    z3::expr_vector conj(zctx);
    for (size_t i = 0; i < b.univ.size(); ++i)
      conj.push_back(!(b.mem[i] && setMember(b.univ[i], a)));
    return conj.empty() ? zctx.bool_val(true) : z3::mk_and(conj);
  }

  z3::expr setNotHasNil(const SetRep &s) const {
    if (!s.isBounded)
      return !z3::select(*s.arrayExpr, nilZ3);
    z3::expr_vector conj(zctx);
    for (size_t i = 0; i < s.univ.size(); ++i)
      conj.push_back(z3::implies(s.mem[i], s.univ[i] != nilZ3));
    return conj.empty() ? zctx.bool_val(true) : z3::mk_and(conj);
  }

  // ---- Formula Encoder ----
  // Invariant: encode(t, pol, L, ...) returns a formula meaning `t` HOLDS on L.
  // `pol` indicates whether `t` occurs under an even (`true`) or odd (`false`)
  // number of negations.
  z3::expr encode(const Term &t, bool pol, const SetRep &L,
                  const DataLookup &dataLookup, bool inQuant,
                  const std::unordered_map<uint64_t, z3::expr> &boundEnv,
                  const z3::expr_vector *boundVars,
                  const z3::expr &activeCond,
                  std::vector<SetRep> *outStarChildren = nullptr) {
    if (!TermManager::isSpatial(t))
      return tr.toZ3Expr(t, boundEnv);

    Kind k = t.getKind();
    if (k == Kind::SEP_EMP)
      return setIsEmpty(L);

    if (k == Kind::SEP_PTO) {
      z3::expr zloc = tr.toZ3Expr(t[0], boundEnv);
      z3::expr zdata = tr.toZ3Expr(t[1], boundEnv);
      return setEqualsSingleton(L, zloc) && (zloc != nilZ3) &&
             (dataLookup(zloc) == zdata);
    }

    if (k == Kind::NOT) {
      return !encode(t[0], !pol, L, dataLookup, inQuant, boundEnv, boundVars,
                     activeCond);
    }
    if (k == Kind::AND) {
      z3::expr_vector args(zctx);
      for (size_t i = 0; i < t.getNumChildren(); ++i)
        args.push_back(encode(t[i], pol, L, dataLookup, inQuant, boundEnv,
                              boundVars, activeCond));
      return z3::mk_and(args);
    }
    if (k == Kind::OR) {
      z3::expr_vector args(zctx);
      for (size_t i = 0; i < t.getNumChildren(); ++i)
        args.push_back(encode(t[i], pol, L, dataLookup, inQuant, boundEnv,
                              boundVars, activeCond));
      return z3::mk_or(args);
    }
    if (k == Kind::IMPLIES) {
      z3::expr a = encode(t[0], !pol, L, dataLookup, inQuant, boundEnv,
                          boundVars, activeCond);
      z3::expr b = encode(t[1], pol, L, dataLookup, inQuant, boundEnv,
                          boundVars, activeCond);
      return z3::implies(a, b);
    }
    if (k == Kind::ITE) {
      z3::expr cond = tr.toZ3Expr(t[0], boundEnv);
      z3::expr th = encode(t[1], pol, L, dataLookup, inQuant, boundEnv,
                           boundVars, activeCond);
      z3::expr el = encode(t[2], pol, L, dataLookup, inQuant, boundEnv,
                           boundVars, activeCond);
      return z3::ite(cond, th, el);
    }

    if (k == Kind::FORALL || k == Kind::EXISTS) {
      std::unordered_map<uint64_t, z3::expr> subEnv = boundEnv;
      z3::expr_vector bvs(zctx);
      if (boundVars) {
        for (unsigned i = 0; i < boundVars->size(); ++i)
          bvs.push_back((*boundVars)[i]);
      }
      for (const auto &v : t[0]) {
        std::string vname =
            v.getSymbol() + "__qbv_" + std::to_string(recursionDepth) + "_" +
            std::to_string(freshCounter++);
        z3::expr zv = zctx.constant(vname.c_str(), tr.toZ3Sort(v.getSort()));
        bvs.push_back(zv);
        subEnv.insert_or_assign(v.getId(), zv);
      }
      z3::expr_vector localBvs(zctx);
      for (size_t i = bvs.size() - t[0].getNumChildren(); i < bvs.size(); ++i)
        localBvs.push_back(bvs[static_cast<unsigned>(i)]);
      z3::expr body = encode(t[1], pol, L, dataLookup, true, subEnv, &bvs,
                             activeCond);
      return (k == Kind::FORALL) ? z3::forall(localBvs, body)
                                 : z3::exists(localBvs, body);
    }

    if (k == Kind::SEP_STAR) {
      size_t nc = t.getNumChildren();
      bool closed = !inQuant || !containsBoundVar(t);

      if (pol) {
        std::vector<SetRep> Ls;
        Ls.reserve(nc);
        if (closed) {
          const std::vector<z3::expr> *useUniv =
              L.isBounded ? &L.univ : nullptr;
          for (size_t i = 0; i < nc; ++i)
            Ls.push_back(freshSetVar("__Lc", useUniv));
        } else {
          // Inside quantifier with bound vars: must use Set function (unbounded
          // Array Loc Bool)
          if (L.isBounded) {
            // Convert bounded L to array expr inside quantifier
            z3::expr arr = z3::empty_set(zLocSort);
            for (size_t i = 0; i < L.univ.size(); ++i) {
              arr = z3::ite(L.mem[i],
                            z3::store(arr, L.univ[i], zctx.bool_val(true)),
                            arr);
            }
            SetRep arrL = SetRep::makeUnbounded(arr);
            z3::sort_vector dom(zctx);
            for (unsigned i = 0; i < boundVars->size(); ++i)
              dom.push_back((*boundVars)[i].get_sort());
            for (size_t i = 0; i < nc; ++i) {
              z3::func_decl fd = freshSkolemSetFunc("__Lcf", dom);
              Ls.push_back(SetRep::makeUnbounded(fd(*boundVars)));
            }
            z3::expr_vector conj(zctx);
            conj.push_back(setEquals(arrL, setUnion(Ls)));
            for (size_t i = 0; i < nc; ++i) {
              for (size_t j = i + 1; j < nc; ++j)
                conj.push_back(setDisjoint(Ls[i], Ls[j]));
            }
            for (size_t i = 0; i < nc; ++i) {
              conj.push_back(encode(t[i], true, Ls[i], dataLookup, inQuant,
                                    boundEnv, boundVars, activeCond));
            }
            return z3::mk_and(conj);
          }
          z3::sort_vector dom(zctx);
          for (unsigned i = 0; i < boundVars->size(); ++i)
            dom.push_back((*boundVars)[i].get_sort());
          for (size_t i = 0; i < nc; ++i) {
            z3::func_decl fd = freshSkolemSetFunc("__Lcf", dom);
            Ls.push_back(SetRep::makeUnbounded(fd(*boundVars)));
          }
        }
        if (outStarChildren)
          *outStarChildren = Ls;

        z3::expr_vector conj(zctx);
        conj.push_back(setEquals(L, setUnion(Ls)));
        for (size_t i = 0; i < nc; ++i) {
          for (size_t j = i + 1; j < nc; ++j)
            conj.push_back(setDisjoint(Ls[i], Ls[j]));
        }
        for (size_t i = 0; i < nc; ++i) {
          conj.push_back(encode(t[i], true, Ls[i], dataLookup, inQuant,
                                boundEnv, boundVars, activeCond));
        }
        return z3::mk_and(conj);
      }

      // pol == false: universal over partitions!
      if (!closed) {
        hasIncompleteQuantSpatial = true;
        return freshBoolVar("__qstar_incomplete");
      }

      z3::expr pO = freshBoolVar("__G_star");
      const std::vector<z3::expr> *useUniv = L.isBounded ? &L.univ : nullptr;
      std::vector<SetRep> Ls;
      Ls.reserve(nc);
      for (size_t i = 0; i < nc; ++i)
        Ls.push_back(freshSetVar("__Ln", useUniv));

      z3::expr witnessActive = activeCond && pO;
      z3::expr_vector witness(zctx);
      witness.push_back(setEquals(L, setUnion(Ls)));
      for (size_t i = 0; i < nc; ++i) {
        for (size_t j = i + 1; j < nc; ++j)
          witness.push_back(setDisjoint(Ls[i], Ls[j]));
      }
      for (size_t i = 0; i < nc; ++i) {
        witness.push_back(encode(t[i], true, Ls[i], dataLookup, false, boundEnv,
                                 nullptr, witnessActive));
      }
      z3Slv.add(z3::implies(pO, z3::mk_and(witness)));

      obligations.push_back(Obligation{Obligation::Kind::NEG_STAR, t, L,
                                       dataLookup, pO, activeCond, {}});
      return pO;
    }

    if (k == Kind::SEP_WAND) {
      bool closed = !inQuant || !containsBoundVar(t);
      if (!pol) {
        // Negative wand: existential witness extension (Lext, Mext).
        // Remember invariant: encode(wand, false) MUST represent `wand` itself!
        // So we build `counterexample = (Lext # L /\ nil !in Lext /\ F1 /\ ~F2)`
        // and return `!counterexample`!
        SetRep Lext;
        DataLookup Mext;
        if (closed) {
          if (L.isBounded) {
            std::vector<z3::expr> extU = L.univ;
            size_t extraCnt =
                std::max<size_t>(1, computeWandAntecedentCard(t[0]));
            bool monoLoc = isMonotonicLocationSort(locSort, isQuantified);
            for (size_t i = 0; i < extraCnt; ++i) {
              z3::expr w = freshLocVar("__wneg");
              if (monoLoc) {
                z3Slv.add(w != nilZ3);
                for (const auto &u : extU)
                  z3Slv.add(w != u);
              }
              extU.push_back(w);
            }
            Lext = freshBoundedSetOver("__Lw", extU);
          } else {
            Lext = freshSetVar("__Lw");
          }
          z3::func_decl Mdecl = freshMapDecl("__Mw");
          Mext = [Mdecl](const z3::expr &loc) { return Mdecl(loc); };
        } else {
          z3::sort_vector dom(zctx);
          for (unsigned i = 0; i < boundVars->size(); ++i)
            dom.push_back((*boundVars)[i].get_sort());
          z3::func_decl Ldecl = freshSkolemSetFunc("__Lwf", dom);
          z3::func_decl Mdecl = freshSkolemMapFunc("__Mwf", dom);
          Lext = SetRep::makeUnbounded(Ldecl(*boundVars));
          z3::expr_vector bvsCopy = *boundVars;
          Mext = [Mdecl, bvsCopy](const z3::expr &loc) {
            z3::expr_vector args(loc.ctx());
            for (unsigned i = 0; i < bvsCopy.size(); ++i)
              args.push_back(bvsCopy[i]);
            args.push_back(loc);
            return Mdecl(args);
          };
        }

        // Note: Lcomb and Mcomb combine L and Lext. If inQuant && L.isBounded,
        // keep Lcomb unbounded so it matches Lext.
        SetRep Luse = L;
        if (!closed && L.isBounded) {
          z3::expr arr = z3::empty_set(zLocSort);
          for (size_t i = 0; i < L.univ.size(); ++i) {
            arr = z3::ite(L.mem[i],
                          z3::store(arr, L.univ[i], zctx.bool_val(true)),
                          arr);
          }
          Luse = SetRep::makeUnbounded(arr);
        }
        SetRep Lcomb = setUnion({Luse, Lext});
        DataLookup Mcomb = [this, Luse, dataLookup, Mext](const z3::expr &loc) {
          return z3::ite(setMember(loc, Luse), dataLookup(loc), Mext(loc));
        };

        z3::expr_vector ce(zctx);
        ce.push_back(setDisjoint(Lext, Luse));
        ce.push_back(setNotHasNil(Lext));
        ce.push_back(encode(t[0], true, Lext, Mext, inQuant, boundEnv,
                            boundVars, activeCond));
        ce.push_back(!encode(t[1], false, Lcomb, Mcomb, inQuant, boundEnv,
                             boundVars, activeCond));
        return !z3::mk_and(ce);
      }

      // pol == true: positive wand (universal over disjoint extensions)
      if (!closed) {
        hasIncompleteQuantSpatial = true;
        return freshBoolVar("__qwand_incomplete");
      }

      z3::expr pW = freshBoolVar("__G_wand");
      SetRep Lext;
      if (L.isBounded) {
        std::vector<z3::expr> extU = L.univ;
        size_t extraCnt = std::max<size_t>(1, computeWandAntecedentCard(t[0]));
        bool monoLoc = isMonotonicLocationSort(locSort, isQuantified);
        for (size_t i = 0; i < extraCnt; ++i) {
          z3::expr w = freshLocVar("__wpos");
          if (monoLoc) {
            z3Slv.add(w != nilZ3);
            for (const auto &u : extU)
              z3Slv.add(w != u);
          }
          extU.push_back(w);
        }
        Lext = freshBoundedSetOver("__Lwp", extU);
      } else {
        Lext = freshSetVar("__Lwp");
      }

      z3::func_decl Mdecl = freshMapDecl("__Mwp");
      DataLookup Mext = [Mdecl](const z3::expr &loc) { return Mdecl(loc); };
      SetRep Lcomb = setUnion({L, Lext});
      DataLookup Mcomb = [this, L, dataLookup, Mext](const z3::expr &loc) {
        return z3::ite(setMember(loc, L), dataLookup(loc), Mext(loc));
      };

      z3::expr ceActive = activeCond && !pW;
      z3::expr_vector ce(zctx);
      ce.push_back(setDisjoint(Lext, L));
      ce.push_back(setNotHasNil(Lext));
      ce.push_back(
          encode(t[0], true, Lext, Mext, false, boundEnv, nullptr, ceActive));
      ce.push_back(!encode(t[1], false, Lcomb, Mcomb, false, boundEnv, nullptr,
                           ceActive));
      z3Slv.add(z3::implies(!pW, z3::mk_and(ce)));

      std::vector<Term> ptoTerms;
      collectPositivePtoTerms(t[0], ptoTerms);
      obligations.push_back(Obligation{Obligation::Kind::POS_WAND, t, L,
                                       dataLookup, pW, activeCond,
                                       std::move(ptoTerms)});
      return pW;
    }

    throw SepException("Unhandled spatial term kind in encode");
  }

  z3::expr pickSymbolicRep(const z3::model &m, const z3::expr &val,
                           const std::vector<z3::expr> &candidates) const {
    for (const auto &c : candidates) {
      if (astEqual(m.eval(c, true), val))
        return c;
    }
    return val;
  }

  void pinParentModel(z3::solver &subSlv, const z3::model &parentModel,
                      const Term &scopeTerm,
                      const std::vector<z3::expr> &extraExprs) {
    std::vector<Term> consts;
    std::unordered_set<uint64_t> seenC;
    collectFreeConsts(scopeTerm, consts, seenC);
    for (const auto &c : consts) {
      if (c.getSort().isFunction())
        continue;
      z3::expr zc = tr.toZ3Expr(c, {});
      subSlv.add(zc == parentModel.eval(zc, true));
    }
    subSlv.add(nilZ3 == parentModel.eval(nilZ3, true));
    for (const auto &ex : extraExprs)
      subSlv.add(ex == parentModel.eval(ex, true));

    std::vector<Term> ufApps;
    std::unordered_set<uint64_t> seenU;
    collectUninterpFuncTerms(scopeTerm, ufApps, seenU);
    for (const auto &u : ufApps) {
      z3::expr zu = tr.toZ3Expr(u, {});
      subSlv.add(zu == parentModel.eval(zu, true));
    }

    std::unordered_set<uint64_t> seenSorts;
    std::vector<Sort> workSorts{locSort, dataSort};
    for (const auto &c : consts)
      workSorts.push_back(c.getSort());
    for (const auto &s : workSorts) {
      if (!s.isUninterpretedSort() || !seenSorts.insert(s.getId()).second)
        continue;
      z3::sort zs = tr.toZ3Sort(s);
      Z3_ast_vector univ = Z3_model_get_sort_universe(zctx, parentModel, zs);
      if (univ) {
        z3::expr_vector uvec(zctx, univ);
        if (uvec.size() > 1)
          subSlv.add(z3::distinct(uvec));
        if (uvec.size() >= 1 && containsQuantifier(scopeTerm)) {
          z3::expr bv = zctx.constant(
              ("__univ_x_" + std::to_string(recursionDepth) + "_" +
               std::to_string(freshCounter++)).c_str(), zs);
          z3::expr_vector eqs(zctx);
          for (unsigned i = 0; i < uvec.size(); ++i)
            eqs.push_back(bv == uvec[i]);
          subSlv.add(z3::forall(bv, z3::mk_or(eqs)));
        }
      }
    }
  }

  static bool containsQuantifier(const Term &t) {
    std::vector<Term> stack{t};
    std::unordered_set<uint64_t> seen;
    while (!stack.empty()) {
      Term cur = stack.back();
      stack.pop_back();
      if (!seen.insert(cur.getId()).second)
        continue;
      if (cur.getKind() == Kind::FORALL || cur.getKind() == Kind::EXISTS)
        return true;
      for (size_t i = 0; i < cur.getNumChildren(); ++i)
        stack.push_back(cur[i]);
    }
    return false;
  }

  bool extractHeapValues(const z3::model &m, const SetRep &L,
                         std::vector<z3::expr> &outVals) const {
    outVals.clear();
    if (L.isBounded) {
      for (size_t i = 0; i < L.univ.size(); ++i) {
        if (m.eval(L.mem[i], true).is_true())
          addUniqueZ3Val(outVals, m.eval(L.univ[i], true));
      }
      return true;
    }
    return extractFiniteSetFromModelExpr(m, *L.arrayExpr, zLocSort, outVals);
  }

  DataLookup makeFixedDataLookup(const z3::model &parentModel,
                                 const DataLookup &parentLookup,
                                 const std::vector<z3::expr> &vals) {
    std::vector<std::pair<z3::expr, z3::expr>> pairs;
    pairs.reserve(vals.size());
    for (const auto &v : vals)
      pairs.emplace_back(v, parentModel.eval(parentLookup(v), true));
    z3::expr fallback = zctx.constant(
        ("__dfallback_" + std::to_string(freshCounter++)).c_str(), zDataSort);
    return [pairs, fallback](const z3::expr &loc) {
      z3::expr cur = fallback;
      for (auto it = pairs.rbegin(); it != pairs.rend(); ++it)
        cur = z3::ite(loc == it->first, it->second, cur);
      return cur;
    };
  }

  Result runCegar(std::optional<z3::model> &outModel, bool collectFinalModel) {
    constexpr int kMaxCegarIterations = 2000;
    for (int iter = 0; iter < kMaxCegarIterations; ++iter) {
      z3::check_result res = z3Slv.check();
      if (res == z3::unsat)
        return Result(Result::UNSAT);
      if (res == z3::unknown)
        return Result(Result::UNKNOWN, z3Slv.reason_unknown());

      z3::model m = z3Slv.get_model();

      size_t numObs = obligations.size();
      std::vector<bool> active(numObs, false);
      for (size_t i = 0; i < numObs; ++i) {
        const auto &ob = obligations[i];
        if (!m.eval(ob.activeCond, true).is_true())
          continue;
        z3::expr gv = m.eval(ob.guardLit, true);
        active[i] = (ob.kind == Obligation::Kind::NEG_STAR) ? gv.is_false()
                                                             : gv.is_true();
      }

      bool refined = false;
      bool incomplete = hasIncompleteQuantSpatial;

      // Refine inner / negative-star obligations before instantiating positive
      // magic wands so auxiliary NEG_STAR guards inside previous wand lemmas
      // settle before spawning fresh counterexample witnesses.
      for (int pass = 0; pass < 2; ++pass) {
        if (pass == 1 && refined)
          break;
        for (size_t i = 0; i < numObs; ++i) {
          if (!active[i])
            continue;
          bool isNegStar =
              (obligations[i].kind == Obligation::Kind::NEG_STAR);
          if ((pass == 0) != isNegStar)
            continue;

          Obligation ob = obligations[i];

          std::vector<z3::expr> domainVals;
          if (!extractHeapValues(m, ob.labelSet, domainVals)) {
            incomplete = true;
            continue;
          }

          if (ob.kind == Obligation::Kind::NEG_STAR) {
          if (recursionDepth > 16) {
            incomplete = true;
            continue;
          }
          z3::solver subSlv(zctx);
          SepSolverEngine subEng(tm, tr, subSlv, locSort, dataSort,
                                 isQuantified, sepMinRefine,
                                 recursionDepth + 1);
          subEng.boundKind = BoundKind::BOUND_STRICT;
          subEng.refUniverseZ3 = domainVals;

          SetRep fixedL = subEng.makeSetFromElems(domainVals, &domainVals);
          DataLookup fixedM = makeFixedDataLookup(m, ob.dataLookup, domainVals);
          subEng.pinParentModel(subSlv, m, ob.formula, {});

          std::vector<SetRep> subChildLs;
          z3::expr body = subEng.encode(
              ob.formula, true, fixedL, fixedM, false, {}, nullptr,
              zctx.bool_val(true), &subChildLs);
          subSlv.add(body);

          std::optional<z3::model> subModel;
          Result subRes = subEng.runCegar(subModel, true);

          if (subRes.isUnsat())
            continue;
          if (subRes.isUnknown() || !subModel.has_value()) {
            incomplete = true;
            continue;
          }

          std::vector<z3::expr> candTerms;
          candTerms.reserve(ob.labelSet.univ.size() + refUniverseZ3.size() +
                            domainVals.size());
          for (const auto &r : ob.labelSet.univ)
            candTerms.push_back(r);
          for (const auto &r : refUniverseZ3)
            candTerms.push_back(r);
          for (const auto &dv : domainVals)
            candTerms.push_back(dv);

          size_t nc = subChildLs.size();
          std::vector<SetRep> symTs;
          symTs.reserve(nc);
          const std::vector<z3::expr> *targetU =
              ob.labelSet.isBounded ? &ob.labelSet.univ : nullptr;
          for (size_t c = 0; c < nc; ++c) {
            std::vector<z3::expr> partVals;
            subEng.extractHeapValues(*subModel, subChildLs[c], partVals);
            std::vector<z3::expr> partSyms;
            for (const auto &pv : partVals)
              partSyms.push_back(pickSymbolicRep(m, pv, candTerms));
            symTs.push_back(makeSetFromElems(partSyms, targetU));
          }

          z3::expr lemActive = ob.activeCond && !ob.guardLit;
          z3::expr_vector conj(zctx);
          conj.push_back(setEquals(ob.labelSet, setUnion(symTs)));
          for (size_t a = 0; a < nc; ++a) {
            for (size_t b = a + 1; b < nc; ++b)
              conj.push_back(setDisjoint(symTs[a], symTs[b]));
          }
          for (size_t c = 0; c < nc; ++c) {
            conj.push_back(encode(ob.formula[c], false, symTs[c], ob.dataLookup,
                                  false, {}, nullptr, lemActive));
          }
          z3::expr lemma = ob.guardLit || !z3::mk_and(conj);
          std::string lkey =
              "NS:" + std::to_string(ob.guardLit.id()) + ":" + lemma.to_string();
          if (emittedLemmaKeys.insert(lkey).second) {
            z3Slv.add(lemma);
            refined = true;
          } else {
            incomplete = true;
          }
        } else {
          // POS_WAND
          if (recursionDepth > 16) {
            incomplete = true;
            continue;
          }
          z3::solver subSlv(zctx);
          SepSolverEngine subEng(tm, tr, subSlv, locSort, dataSort,
                                 isQuantified, sepMinRefine,
                                 recursionDepth + 1);

          Term f1 = ob.formula[0];
          Term f2 = ob.formula[1];

          std::vector<z3::expr> extraPool;
          size_t needFresh = std::max<size_t>(1, computeWandAntecedentCard(f1));
          bool monoLoc = isMonotonicLocationSort(locSort, isQuantified);

          std::vector<z3::expr> allCandLocs = ob.labelSet.univ;
          for (const auto &r : refUniverseZ3)
            addUniqueZ3Val(allCandLocs, r);
          for (const auto &dv : domainVals)
            addUniqueZ3Val(allCandLocs, dv);

          if (boundKind != BoundKind::BOUND_INVALID) {
            for (size_t k = 0; k < needFresh; ++k) {
              z3::expr w = freshLocVar("__wext");
              if (monoLoc) {
                subSlv.add(w != nilZ3);
                for (const auto &r : ob.labelSet.univ)
                  subSlv.add(w != r);
                for (const auto &r : refUniverseZ3)
                  subSlv.add(w != r);
                for (const auto &pw : extraPool)
                  subSlv.add(w != pw);
              }
              extraPool.push_back(w);
              allCandLocs.push_back(w);
            }
            subEng.boundKind = BoundKind::BOUND_DEFAULT;
            subEng.refUniverseZ3 = allCandLocs;
          } else {
            subEng.boundKind = BoundKind::BOUND_INVALID;
          }

          SetRep fixedL = subEng.makeSetFromElems(
              domainVals, subEng.boundKind != BoundKind::BOUND_INVALID
                              ? &subEng.refUniverseZ3
                              : nullptr);
          DataLookup fixedM = makeFixedDataLookup(m, ob.dataLookup, domainVals);
          subEng.pinParentModel(subSlv, m, ob.formula, refUniverseZ3);

          if (monoLoc && boundKind != BoundKind::BOUND_INVALID) {
            for (const auto &w : extraPool) {
              for (const auto &dv : domainVals)
                subSlv.add(w != dv);
            }
          }

          SetRep Lext = subEng.freshSetVar("__sub_Lext");
          z3::func_decl MextDecl = subEng.freshMapDecl("__sub_Mext");
          DataLookup Mext = [MextDecl](const z3::expr &loc) {
            return MextDecl(loc);
          };
          subSlv.add(subEng.setDisjoint(Lext, fixedL));
          subSlv.add(subEng.setNotHasNil(Lext));

          SetRep Lcomb = subEng.setUnion({fixedL, Lext});
          DataLookup Mcomb = [&subEng, fixedL, fixedM,
                              Mext](const z3::expr &loc) {
            return z3::ite(subEng.setMember(loc, fixedL), fixedM(loc),
                           Mext(loc));
          };

          subSlv.add(subEng.encode(f1, true, Lext, Mext, false, {}, nullptr,
                                   zctx.bool_val(true)));
          subSlv.add(!subEng.encode(f2, false, Lcomb, Mcomb, false, {}, nullptr,
                                    zctx.bool_val(true)));

          std::optional<z3::model> subModel;
          Result subRes = subEng.runCegar(subModel, true);

          if (subRes.isUnsat())
            continue;
          if (subRes.isUnknown() || !subModel.has_value()) {
            incomplete = true;
            continue;
          }

          std::vector<z3::expr> extVals;
          if (!subEng.extractHeapValues(*subModel, Lext, extVals)) {
            incomplete = true;
            continue;
          }

          std::vector<z3::expr> mainExtSyms;
          std::vector<std::pair<z3::expr, z3::expr>> witnessDataPairs;

          for (const auto &ev : extVals) {
            z3::expr symLoc(zctx);
            bool matchedExisting = false;
            auto tryMatch = [&](const std::vector<z3::expr> &pool) {
              for (const auto &r : pool) {
                if (astEqual(m.eval(r, true), ev)) {
                  symLoc = r;
                  matchedExisting = true;
                  return true;
                }
              }
              return false;
            };
            if (!tryMatch(ob.labelSet.univ))
              tryMatch(refUniverseZ3);
            if (!matchedExisting) {
              if (boundKind != BoundKind::BOUND_INVALID && monoLoc) {
                symLoc = freshLocVar("__wmain");
                z3Slv.add(symLoc != nilZ3);
                for (const auto &r : ob.labelSet.univ)
                  z3Slv.add(symLoc != r);
                for (const auto &r : refUniverseZ3)
                  z3Slv.add(symLoc != r);
                for (const auto &prev : mainExtSyms)
                  z3Slv.add(symLoc != prev);
              } else if (locSort.isUninterpretedSort()) {
                symLoc = freshLocVar("__wmain_u");
              } else {
                symLoc = ev;
              }
            }
            mainExtSyms.push_back(symLoc);

            z3::expr evData = subModel->eval(Mext(ev), true);
            z3::expr symData = evData;
            for (const auto &pto : ob.posPtoTerms) {
              if (containsBoundVar(pto))
                continue;
              z3::expr pl = tr.toZ3Expr(pto[0], {});
              z3::expr pd = tr.toZ3Expr(pto[1], {});
              if (astEqual(subModel->eval(pl, true), ev) &&
                  astEqual(subModel->eval(pd, true), evData)) {
                symData = pd;
                break;
              }
            }
            if (dataSort.isUninterpretedSort() && symData.is_const() &&
                astEqual(symData, evData)) {
              std::string nm = "__dw_" + std::to_string(freshCounter++);
              z3::expr dw = zctx.constant(nm.c_str(), zDataSort);
              if (!isQuantified) {
                for (const auto &pto : ob.posPtoTerms) {
                  if (!containsBoundVar(pto)) {
                    z3::expr pd = tr.toZ3Expr(pto[1], {});
                    if (!astEqual(subModel->eval(pd, true), evData))
                      z3Slv.add(dw != pd);
                  }
                }
              }
              symData = dw;
            }
            witnessDataPairs.emplace_back(symLoc, symData);
          }

          std::vector<z3::expr> textU;
          if (ob.labelSet.isBounded) {
            textU = ob.labelSet.univ;
            for (const auto &s : mainExtSyms)
              addUniqueZ3Val(textU, s);
          }
          SetRep Text = makeSetFromElems(
              mainExtSyms, ob.labelSet.isBounded ? &textU : nullptr);

          z3::expr fallbackD = zctx.constant(
              ("__dfall_" + std::to_string(freshCounter++)).c_str(),
              zDataSort);
          DataLookup Mwitness = [witnessDataPairs,
                                 fallbackD](const z3::expr &loc) {
            z3::expr cur = fallbackD;
            for (auto it = witnessDataPairs.rbegin();
                 it != witnessDataPairs.rend(); ++it)
              cur = z3::ite(loc == it->first, it->second, cur);
            return cur;
          };

          SetRep LcombMain = setUnion({ob.labelSet, Text});
          DataLookup McombMain = [this, L = ob.labelSet, baseM = ob.dataLookup,
                                  Mwitness](const z3::expr &loc) {
            return z3::ite(setMember(loc, L), baseM(loc), Mwitness(loc));
          };

          z3::expr lemActive = ob.activeCond && ob.guardLit;
          z3::expr_vector disj(zctx);
          disj.push_back(!ob.guardLit);
          disj.push_back(!setDisjoint(Text, ob.labelSet));
          for (const auto &s : mainExtSyms)
            disj.push_back(s == nilZ3);
          disj.push_back(
              !encode(f1, false, Text, Mwitness, false, {}, nullptr, lemActive));
          disj.push_back(encode(f2, true, LcombMain, McombMain, false, {},
                                nullptr, lemActive));

          z3::expr lemma = z3::mk_or(disj);
          std::string lkey =
              "PW:" + std::to_string(ob.guardLit.id()) + ":" + lemma.to_string();
          if (emittedLemmaKeys.insert(lkey).second) {
            z3Slv.add(lemma);
            refined = true;
          } else {
            incomplete = true;
          }
        }
        }
      }

      if (!refined) {
        if (incomplete)
          return Result(Result::UNKNOWN, "incomplete separation logic check");
        if (collectFinalModel)
          outModel.emplace(std::move(m));
        return Result(Result::SAT);
      }
    }
    return Result(Result::UNKNOWN, "separation logic CEGAR iteration limit");
  }
};

} // namespace

// ---------------------------------------------------------------------------
// Solver Public API Implementation
// ---------------------------------------------------------------------------

struct Solver::Impl {
  LogicInfo logic;
  bool sepEnabledOpt = true;
  bool sepMinRefineOpt = false;
  bool sepPreSkolemEmpOpt = false;
  bool produceModelsOpt = false;
  bool incrementalOpt = false;
  detail::ConvolutionOptions convolution;
  std::unordered_map<std::string, std::string> options;

  bool hasHeap = false;
  Sort locSort;
  Sort dataSort;
  bool checkSatCalled = false;

  std::vector<Term> assertions;
  std::vector<size_t> scopeMarks;

  Result lastResult;
  std::unique_ptr<z3::context> z3Ctx;
  std::unique_ptr<Z3Bridge> translator;
  std::optional<z3::model> lastModel;
  Term lastHeapModel;
  Term lastNilModel;
  bool hasHeapModel = false;

  void resetSolveState() {
    lastResult = Result();
    lastModel.reset();
    translator.reset();
    z3Ctx.reset();
    lastHeapModel = Term();
    lastNilModel = Term();
    hasHeapModel = false;
  }
};

Solver::Solver(TermManager &tm) : d_tm(tm), d_impl(std::make_unique<Impl>()) {}
Solver::~Solver() = default;

void Solver::setLogic(const std::string &logic) {
  if (d_impl->checkSatCalled) {
    throw SepException(
        "Cannot set logic in Solver after the engine has finished initializing.");
  }
  d_impl->logic.parse(logic);
}

bool Solver::isLogicSet() const { return d_impl->logic.isSet; }
std::string Solver::getLogic() const { return d_impl->logic.rawName; }

void Solver::setOption(const std::string &option, const std::string &value) {
  std::string key = option;
  if (!key.empty() && key[0] == ':')
    key = key.substr(1);

  auto asBool = [&](const std::string &v) {
    if (v == "true" || v == "1")
      return true;
    if (v == "false" || v == "0")
      return false;
    throw SepException("Expected Boolean value for option " + key + ": " + v);
  };

  if (key == "sep-engine") {
    if (value != "cegar" && value != "convolution" && value != "auto")
      throw SepException("Expected cegar, convolution or auto for sep-engine");
  } else if (key == "sep-convolution-method") {
    if (value != "dense" && value != "sparse")
      throw SepException("Expected dense or sparse for sep-convolution-method");
    d_impl->convolution.sparse = value == "sparse";
  } else if (key == "sep-convolution-singleton") {
    d_impl->convolution.singleton = asBool(value);
  } else if (key == "sep-convolution-max-states") {
    size_t limit = 0;
    const char *end = value.data() + value.size();
    auto parsed = std::from_chars(value.data(), end, limit);
    if (parsed.ec != std::errc{} || parsed.ptr != end || !limit ||
        limit > detail::MaxHeapStates)
      throw SepException("Expected 1..1048576 for sep-convolution-max-states");
    d_impl->convolution.maxStates = limit;
  } else if (key == "produce-models")
    d_impl->produceModelsOpt = asBool(value);
  else if (key == "incremental") {
    bool inc = asBool(value);
    if (inc && d_impl->hasHeap)
      throw SepException(
          "separation logic is incompatible with incremental solving.");
    d_impl->incrementalOpt = inc;
  } else if (key == "sep")
    d_impl->sepEnabledOpt = asBool(value);
  else if (key == "sep-min-refine")
    d_impl->sepMinRefineOpt = asBool(value);
  else if (key == "sep-pre-skolem-emp")
    d_impl->sepPreSkolemEmpOpt = asBool(value);
  d_impl->options[key] = value;
}

std::string Solver::getOption(const std::string &option) const {
  std::string key = option;
  if (!key.empty() && key[0] == ':')
    key = key.substr(1);
  auto it = d_impl->options.find(key);
  if (it != d_impl->options.end())
    return it->second;
  if (key == "sep-engine")
    return "cegar";
  if (key == "sep-convolution-method")
    return d_impl->convolution.sparse ? "sparse" : "dense";
  if (key == "sep-convolution-singleton")
    return d_impl->convolution.singleton ? "true" : "false";
  if (key == "sep-convolution-max-states")
    return std::to_string(d_impl->convolution.maxStates);
  if (key == "produce-models")
    return d_impl->produceModelsOpt ? "true" : "false";
  if (key == "incremental")
    return d_impl->incrementalOpt ? "true" : "false";
  if (key == "sep")
    return d_impl->sepEnabledOpt ? "true" : "false";
  if (key == "sep-min-refine")
    return d_impl->sepMinRefineOpt ? "true" : "false";
  if (key == "sep-pre-skolem-emp")
    return d_impl->sepPreSkolemEmpOpt ? "true" : "false";
  return "";
}

void Solver::declareSepHeap(const Sort &locSort, const Sort &dataSort) {
  if (d_impl->checkSatCalled) {
    throw SepException(
        "Cannot set logic in SolverEngine after the engine has finished "
        "initializing.");
  }
  if (!d_impl->logic.isSet)
    throw SepException("cannot call 'declareSepHeap()' if logic is not set");
  if (!d_impl->logic.sepEnabled) {
    throw SepException(
        "Cannot declare heap if not using the separation logic theory.");
  }
  if (!d_impl->sepEnabledOpt) {
    throw SepException(
        "Separation logic not available in this configuration, try --sep.");
  }
  if (d_impl->incrementalOpt) {
    throw SepException(
        "separation logic is incompatible with incremental solving.");
  }
  if (d_impl->hasHeap) {
    std::ostringstream oss;
    oss << "ERROR: cannot declare heap types for separation logic more than "
           "once.  We are declaring heap of type "
        << locSort << " -> " << dataSort << ", but we already have "
        << d_impl->locSort << " -> " << d_impl->dataSort;
    throw SepException(oss.str());
  }
  d_impl->hasHeap = true;
  d_impl->locSort = locSort;
  d_impl->dataSort = dataSort;
}

bool Solver::hasSepHeap() const { return d_impl->hasHeap; }
Sort Solver::getSepLocSort() const { return d_impl->locSort; }
Sort Solver::getSepDataSort() const { return d_impl->dataSort; }

void Solver::assertFormula(const Term &term) {
  if (term.isNull() || !term.getSort().isBoolean())
    throw SepException("assertFormula expects a Boolean term");
  d_impl->assertions.push_back(term);
}

std::vector<Term> Solver::getAssertions() const { return d_impl->assertions; }

void Solver::push(uint32_t nscopes) {
  if (d_impl->hasHeap) {
    throw SepException(
        "separation logic is incompatible with incremental solving.");
  }
  for (uint32_t i = 0; i < nscopes; ++i)
    d_impl->scopeMarks.push_back(d_impl->assertions.size());
}

void Solver::pop(uint32_t nscopes) {
  if (d_impl->hasHeap) {
    throw SepException(
        "separation logic is incompatible with incremental solving.");
  }
  if (nscopes > d_impl->scopeMarks.size())
    throw SepException("pop depth exceeds push depth");
  for (uint32_t i = 0; i < nscopes; ++i) {
    size_t sz = d_impl->scopeMarks.back();
    d_impl->scopeMarks.pop_back();
    d_impl->assertions.resize(sz);
  }
  d_impl->resetSolveState();
}

void Solver::resetAssertions() {
  d_impl->assertions.clear();
  d_impl->scopeMarks.clear();
  d_impl->checkSatCalled = false;
  d_impl->resetSolveState();
}

void Solver::reset() {
  d_impl->logic = LogicInfo();
  d_impl->hasHeap = false;
  d_impl->locSort = Sort();
  d_impl->dataSort = Sort();
  resetAssertions();
}

Result Solver::checkSat() {
  if (d_impl->checkSatCalled && !d_impl->incrementalOpt) {
    throw SepException("Cannot make multiple queries unless incremental "
                       "solving is enabled (try --incremental)");
  }
  if (!d_impl->logic.isSet)
    d_impl->logic.parse("ALL");
  d_impl->checkSatCalled = true;
  d_impl->resetSolveState();

  for (const auto &a : d_impl->assertions) {
    Term offending;
    if (containsAnySepKind(a, &offending)) {
      if (!d_impl->logic.sepEnabled || !d_impl->sepEnabledOpt) {
        throw SepException(
            "Separation logic not available in this configuration, try --sep.");
      }
      if (!d_impl->hasHeap) {
        std::ostringstream oss;
        oss << "ERROR: the type of the separation logic heap has not been "
               "declared (e.g. via a declare-heap command), and we have a "
               "separation logic constraint "
            << offending;
        throw SepException(oss.str());
      }
      validateHeapTypesInTerm(a, d_impl->locSort, d_impl->dataSort);
    }
  }

  d_impl->z3Ctx = std::make_unique<z3::context>();
  d_impl->translator = std::make_unique<Z3Bridge>(
      d_tm, *d_impl->z3Ctx,
      Z3BridgeOptions{true, false, "__sep_nil", "sep.emp"});
  z3::context &ctx = *d_impl->z3Ctx;
  Z3Bridge &tr = *d_impl->translator;
  z3::solver z3Slv(ctx);

  if (!d_impl->hasHeap) {
    for (const auto &a : d_impl->assertions) {
      Term rw = d_tm.rewrite(a);
      z3Slv.add(tr.toZ3Expr(rw));
    }
    z3::check_result res = z3Slv.check();
    if (res == z3::sat) {
      if (d_impl->produceModelsOpt)
        d_impl->lastModel.emplace(z3Slv.get_model());
      d_impl->lastResult = Result(Result::SAT);
    } else if (res == z3::unsat) {
      d_impl->lastResult = Result(Result::UNSAT);
    } else {
      d_impl->lastResult = Result(Result::UNKNOWN, z3Slv.reason_unknown());
    }
    return d_impl->lastResult;
  }

  auto saveHeap = [&](const detail::HeapEntries &cells) {
    std::vector<Term> ptos;
    for (const auto &[loc, data] : cells) {
      Term l = tr.valueFromZ3(loc, d_impl->locSort);
      Term d = tr.valueFromZ3(data, d_impl->dataSort);
      ptos.push_back(d_tm.mkTerm(Kind::SEP_PTO, {l, d}));
    }
    if (ptos.empty())
      d_impl->lastHeapModel = d_tm.mkSepEmp();
    else if (ptos.size() == 1)
      d_impl->lastHeapModel = ptos[0];
    else
      d_impl->lastHeapModel = d_tm.mkTerm(Kind::SEP_STAR, ptos);
    auto nil = tr.getNilConst(d_impl->locSort);
    auto val = d_impl->lastModel->eval(nil, true);
    d_impl->lastNilModel = d_tm.mkTerm(
        Kind::EQUAL, {d_tm.mkSepNil(d_impl->locSort),
                      tr.valueFromZ3(val, d_impl->locSort)});
    d_impl->hasHeapModel = true;
  };

  const auto engine = getOption("sep-engine");
  if (engine != "cegar") {
    detail::HeapEntries heap;
    Result result = detail::solveConvolution(
        tr, d_impl->locSort, d_impl->dataSort, d_impl->assertions,
        d_impl->convolution, d_impl->produceModelsOpt,
        d_impl->lastModel, heap);
    if (engine != "auto" || !result.isUnknown()) {
      d_impl->lastResult = result;
      if (result.isSat() && d_impl->produceModelsOpt)
        saveHeap(heap);
      return result;
    }
  }

  std::vector<Term> proc;
  proc.reserve(d_impl->assertions.size());
  std::map<std::pair<bool, uint64_t>, Term> skolemEmpCache;
  std::unordered_map<uint64_t, Term> purifyCache;
  for (const auto &a : d_impl->assertions) {
    Term cur = d_tm.rewrite(a);
    if (d_impl->sepPreSkolemEmpOpt)
      cur = applyPreSkolemEmp(d_tm, d_impl->locSort, d_impl->dataSort, cur,
                              true, skolemEmpCache);
    cur = purifySpatialBooleanConnectives(d_tm, cur, purifyCache);
    cur = skolemizeTopExistentials(d_tm, cur, true);
    cur = d_tm.rewrite(cur);
    proc.push_back(cur);
  }

  BoundInfo bounds;
  bounds.analyze(proc);

  SepSolverEngine eng(d_tm, tr, z3Slv, d_impl->locSort, d_impl->dataSort,
                      d_impl->logic.isQuantified, d_impl->sepMinRefineOpt);
  eng.boundKind = bounds.kind;

  // Build candidate reference universe BEFORE allocating Lbase!
  std::vector<z3::expr> typeRefsZ3;
  for (const auto &r : bounds.typeRefs)
    typeRefsZ3.push_back(tr.toZ3Expr(r, {}));

  size_t nEmp =
      (bounds.kind != BoundKind::BOUND_INVALID) ? bounds.cardMax : 0;
  if (nEmp == 0 && typeRefsZ3.empty())
    nEmp = 1;

  std::vector<z3::expr> cardZ3;
  bool mono =
      isMonotonicLocationSort(d_impl->locSort, d_impl->logic.isQuantified);
  for (size_t i = 0; i < nEmp; ++i) {
    z3::expr e = eng.freshLocVar("__e");
    if (mono) {
      for (const auto &r : typeRefsZ3)
        z3Slv.add(e != r);
      for (const auto &prev : cardZ3)
        z3Slv.add(e != prev);
    }
    cardZ3.push_back(e);
  }

  eng.refUniverseZ3 = typeRefsZ3;
  eng.refUniverseZ3.insert(eng.refUniverseZ3.end(), cardZ3.begin(),
                           cardZ3.end());

  SetRep Lbase = eng.freshSetVar("__Lb");
  z3::func_decl MbaseDecl = eng.freshMapDecl("__Mb");
  DataLookup Mbase = [MbaseDecl](const z3::expr &loc) {
    return MbaseDecl(loc);
  };

  z3Slv.add(eng.setNotHasNil(Lbase));

  z3::expr topActive = ctx.bool_val(true);
  for (const auto &a : proc) {
    z3::expr encoded =
        eng.encode(a, true, Lbase, Mbase, false, {}, nullptr, topActive);
    z3Slv.add(encoded);
  }

  std::optional<z3::model> finalModel;
  Result res = eng.runCegar(finalModel, true);
  d_impl->lastResult = res;

  if ((res.isSat() || res.isUnknown()) && finalModel.has_value()) {
    d_impl->lastModel.emplace(std::move(*finalModel));
    std::vector<z3::expr> heapVals;
    if (eng.extractHeapValues(*d_impl->lastModel, Lbase, heapVals)) {
      detail::HeapEntries cells;
      for (const auto &lv : heapVals) {
        cells.emplace_back(lv, d_impl->lastModel->eval(Mbase(lv), true));
      }
      saveHeap(cells);
    }
  }
  return res;
}

Term Solver::getValue(const Term &term) const {
  if (!d_impl->produceModelsOpt) {
    throw SepException("cannot get value unless model generation is enabled "
                       "(try --produce-models)");
  }
  if (!d_impl->lastResult.isSat() && !d_impl->lastResult.isUnknown())
    throw SepException("can only get value after SAT or UNKNOWN response.");
  if (!d_impl->lastModel.has_value())
    throw SepException("No model is available.");
  if (TermManager::isSpatial(term))
    throw SepException("Cannot evaluate spatial formula with getValue()");

  z3::expr ze = d_impl->translator->toZ3Expr(term);
  z3::expr val = d_impl->lastModel->eval(ze, true);
  return d_impl->translator->valueFromZ3(val, term.getSort());
}

std::vector<Term> Solver::getValue(const std::vector<Term> &terms) const {
  std::vector<Term> res;
  res.reserve(terms.size());
  for (const auto &t : terms)
    res.push_back(getValue(t));
  return res;
}

Term Solver::getValueSepHeap() const {
  if (!d_impl->logic.sepEnabled) {
    throw SepException("cannot obtain separation logic expressions if not "
                       "using the separation logic theory.");
  }
  if (!d_impl->produceModelsOpt) {
    throw SepException("cannot get separation heap term unless model "
                       "generation is enabled (try --produce-models)");
  }
  if (!d_impl->lastResult.isSat() && !d_impl->lastResult.isUnknown()) {
    throw SepException(
        "can only get separation heap term after SAT or UNKNOWN response.");
  }
  if (!d_impl->hasHeapModel)
    throw SepException("Failed to obtain heap expression from model.");
  return d_impl->lastHeapModel;
}

Term Solver::getValueSepNil() const {
  if (!d_impl->logic.sepEnabled) {
    throw SepException("cannot obtain separation logic expressions if not "
                       "using the separation logic theory.");
  }
  if (!d_impl->produceModelsOpt) {
    throw SepException("cannot get separation nil term unless model "
                       "generation is enabled (try --produce-models)");
  }
  if (!d_impl->lastResult.isSat() && !d_impl->lastResult.isUnknown()) {
    throw SepException(
        "can only get separation nil term after SAT or UNKNOWN response.");
  }
  if (!d_impl->hasHeapModel)
    throw SepException("Failed to obtain nil expression from model.");
  return d_impl->lastNilModel;
}

std::vector<Term> Solver::getDeclaredConsts() const {
  std::vector<Term> res;
  std::unordered_set<uint64_t> seen;
  for (const auto &a : d_impl->assertions)
    collectFreeConsts(a, res, seen);
  return res;
}

std::string Solver::getModelString() const {
  if (!d_impl->produceModelsOpt)
    throw SepException("cannot get model unless model generation is enabled");
  if (!d_impl->lastResult.isSat() && !d_impl->lastResult.isUnknown())
    throw SepException("can only get model after SAT or UNKNOWN response.");
  std::ostringstream oss;
  oss << "(\n";
  for (const auto &c : getDeclaredConsts()) {
    if (!c.getSort().isFunction()) {
      Term val = getValue(c);
      oss << "(define-fun " << c.toString() << " () "
          << c.getSort().toString() << " " << val.toString() << ")\n";
    }
  }
  oss << ")\n";
  if (d_impl->hasHeapModel) {
    oss << "(heap\n"
        << d_impl->lastHeapModel.toString() << "\n"
        << d_impl->lastNilModel.toString() << "\n)\n";
  }
  return oss.str();
}

} // namespace lotus::sep

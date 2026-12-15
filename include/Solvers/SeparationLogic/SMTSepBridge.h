#pragma once

#include "Solvers/SMT/LIBSMT/SMTExpr.h"
#include "Solvers/SMT/LIBSMT/SMTFactory.h"
#include "Solvers/SMT/LIBSMT/SMTModel.h"
#include "Solvers/SMT/LIBSMT/SMTSolver.h"
#include "Solvers/SMT/LIBSMT/Z3Expr.h"
#include "Solvers/SeparationLogic/SepZ3Bridge.h"

#include <string>
#include <utility>
#include <vector>

namespace lotus::sep {

// ---------------------------------------------------------------------------
// Direct SMTExpr Separation Logic Constructors (via SMTFactory / LIBSMT)
// ---------------------------------------------------------------------------

namespace detail {

inline z3::sort alignZ3Sort(z3::context &dstCtx, const z3::sort &srcSort) {
  if (&srcSort.ctx() == &dstCtx)
    return srcSort;
  TermManager tm;
  Z3Bridge from(tm, srcSort.ctx());
  Z3Bridge to(tm, dstCtx);
  return to.toZ3Sort(from.toSepSort(srcSort));
}

} // namespace detail

/** Builds a symbolic SMTExpr `sep.emp` owned by factory. */
inline SMTExpr smtEmp(SMTFactory &factory) {
  return factory.createSMTExprFromZ3(z3Emp(factory.getZ3Ctx()));
}

/** Builds a symbolic SMTExpr `(as sep.nil <locSort>)` owned by factory. */
inline SMTExpr smtNil(SMTFactory &factory, const z3::sort &locSort) {
  z3::sort localSort = detail::alignZ3Sort(factory.getZ3Ctx(), locSort);
  return factory.createSMTExprFromZ3(z3Nil(localSort));
}

/** Builds a symbolic `sep.nil` matching the sort of a location exemplar. */
inline SMTExpr smtNilFor(const SMTExpr &locExemplar) {
  return locExemplar.getSMTFactory().createSMTExprFromZ3(
      z3Nil(locExemplar.getZ3Expr().get_sort()));
}

/** Builds a symbolic SMTExpr `(pto loc data)`. */
inline SMTExpr smtPto(const SMTExpr &loc, const SMTExpr &data) {
  SMTFactory &factory = loc.getSMTFactory();
  SMTExpr d =
      (&data.getSMTFactory() == &factory) ? data : factory.translate(data);
  return factory.createSMTExprFromZ3(z3Pto(loc.getZ3Expr(), d.getZ3Expr()));
}

/** Builds a symbolic SMTExpr `(sep parts...)` from an SMTExprVec. */
inline SMTExpr smtSep(const SMTExprVec &parts) {
  SMTFactory &factory = parts.getSMTFactory();
  if (parts.empty())
    return smtEmp(factory);
  z3::expr_vector zparts(factory.getZ3Ctx());
  for (unsigned i = 0; i < parts.size(); ++i)
    zparts.push_back(parts[i].getZ3Expr());
  return factory.createSMTExprFromZ3(z3Star(zparts));
}

/** Builds a symbolic SMTExpr `(sep parts...)` from a vector of SMTExpr. */
inline SMTExpr smtSep(const std::vector<SMTExpr> &parts) {
  if (parts.empty())
    throw SepException("smtSep(vector) requires at least one part");
  SMTFactory &factory = parts[0].getSMTFactory();
  z3::expr_vector zparts(factory.getZ3Ctx());
  for (const auto &p : parts) {
    SMTExpr aligned =
        (&p.getSMTFactory() == &factory) ? p : factory.translate(p);
    zparts.push_back(aligned.getZ3Expr());
  }
  return factory.createSMTExprFromZ3(z3Star(zparts));
}

/** Variadic helper for building SMTExpr `(sep e1 e2 ...)` formulas. */
template <typename... Args>
inline SMTExpr smtSep(const SMTExpr &first, const Args &...rest) {
  std::vector<SMTExpr> parts{first, rest...};
  return smtSep(parts);
}

/** Builds a symbolic SMTExpr `(wand antecedent consequent)`. */
inline SMTExpr smtWand(const SMTExpr &antecedent, const SMTExpr &consequent) {
  SMTFactory &factory = antecedent.getSMTFactory();
  SMTExpr c = (&consequent.getSMTFactory() == &factory)
                  ? consequent
                  : factory.translate(consequent);
  return factory.createSMTExprFromZ3(
      z3Wand(antecedent.getZ3Expr(), c.getZ3Expr()));
}

// ---------------------------------------------------------------------------
// SMTExpr / Z3Expr <-> lotus::sep::Term Conversions
// ---------------------------------------------------------------------------

inline Term toSepTerm(TermManager &tm, const SMTExpr &expr) {
  return toSepTerm(tm, expr.getZ3Expr());
}

inline SMTExpr toSMTExpr(SMTFactory &factory, const Term &term) {
  return factory.createSMTExprFromZ3(toZ3Expr(factory.getZ3Ctx(), term));
}

inline Term toSepTerm(TermManager &tm, const Z3Expr &expr) {
  return toSepTerm(tm, expr.getExpr());
}

inline Z3Expr toZ3ExprWrap(z3::context &ctx, const Term &term) {
  return Z3Expr(toZ3Expr(ctx, term));
}

inline void importSMTSolverAssertions(Z3SepSolver &dst, SMTSolver &src) {
  SMTExprVec vec = src.assertions();
  z3::context &dstCtx = dst.z3Context();
  for (unsigned i = 0; i < vec.size(); ++i) {
    const z3::expr &e = vec[i].getZ3Expr();
    if (&e.ctx() == &dstCtx) {
      dst.add(e);
    } else {
      dst.add(z3::expr(dstCtx, Z3_translate(e.ctx(), e, dstCtx)));
    }
  }
}

// ---------------------------------------------------------------------------
// Opt-in Natural DSL Extensions for SMTExpr and Z3Expr
// ---------------------------------------------------------------------------

namespace dsl {

inline SMTExpr emp(SMTFactory &factory) { return smtEmp(factory); }
inline SMTExpr nil(SMTFactory &factory, const z3::sort &locSort) {
  return smtNil(factory, locSort);
}
inline SMTExpr pto(const SMTExpr &loc, const SMTExpr &data) {
  return smtPto(loc, data);
}
inline SMTExpr sep(const SMTExprVec &parts) { return smtSep(parts); }
inline SMTExpr sep(const std::vector<SMTExpr> &parts) { return smtSep(parts); }
template <typename... Args>
inline SMTExpr sep(const SMTExpr &first, const Args &...rest) {
  return smtSep(first, rest...);
}
inline SMTExpr star(const SMTExprVec &parts) { return smtSep(parts); }
inline SMTExpr star(const std::vector<SMTExpr> &parts) { return smtSep(parts); }
template <typename... Args>
inline SMTExpr star(const SMTExpr &first, const Args &...rest) {
  return smtSep(first, rest...);
}
inline SMTExpr wand(const SMTExpr &antecedent, const SMTExpr &consequent) {
  return smtWand(antecedent, consequent);
}

// Overloads for LIBSMT's Z3Expr wrapper
inline Z3Expr pto(const Z3Expr &loc, const Z3Expr &data) {
  return Z3Expr(z3Pto(loc.getExpr(), data.getExpr()));
}
inline Z3Expr sep(const std::vector<Z3Expr> &parts) {
  if (parts.empty())
    return Z3Expr(z3Emp(Z3Expr::getContext()));
  z3::context &ctx = parts[0].getExpr().ctx();
  z3::expr_vector vec(ctx);
  for (const auto &p : parts)
    vec.push_back(p.getExpr());
  return Z3Expr(z3Star(vec));
}
template <typename... Args>
inline Z3Expr sep(const Z3Expr &first, const Args &...rest) {
  std::vector<Z3Expr> parts{first, rest...};
  return sep(parts);
}
template <typename... Args>
inline Z3Expr star(const Z3Expr &first, const Args &...rest) {
  std::vector<Z3Expr> parts{first, rest...};
  return sep(parts);
}
inline Z3Expr wand(const Z3Expr &antecedent, const Z3Expr &consequent) {
  return Z3Expr(z3Wand(antecedent.getExpr(), consequent.getExpr()));
}

} // namespace dsl

// ---------------------------------------------------------------------------
// SMTSolver-style Separation Logic Solver Wrapper over SMTFactory / SMTExpr
// ---------------------------------------------------------------------------

/**
 * Provides an SMTSolver-compatible C++ API for solving separation logic
 * formulas constructed with SMTExpr / SMTFactory, and exchanging constraints
 * and models with SMTSolver.
 */
class SMTSepSolver {
public:
  explicit SMTSepSolver(SMTFactory &factory)
      : d_factory(factory), d_z3Solver(factory.getZ3Ctx()) {}

  SMTFactory &getSMTFactory() const { return d_factory; }

  void setLogic(const std::string &logic) { d_z3Solver.setLogic(logic); }
  void setOption(const std::string &option, const std::string &value) {
    d_z3Solver.setOption(option, value);
  }

  void declareHeap(const z3::sort &locSort, const z3::sort &dataSort) {
    z3::context &ctx = d_factory.getZ3Ctx();
    d_z3Solver.declareHeap(detail::alignZ3Sort(ctx, locSort),
                           detail::alignZ3Sort(ctx, dataSort));
  }

  void declareIntHeap() {
    z3::context &ctx = d_factory.getZ3Ctx();
    d_z3Solver.declareHeap(ctx.int_sort(), ctx.int_sort());
  }

  void declareBitVecHeap(unsigned locBits, unsigned dataBits = 0) {
    z3::context &ctx = d_factory.getZ3Ctx();
    unsigned db = (dataBits == 0) ? locBits : dataBits;
    d_z3Solver.declareHeap(ctx.bv_sort(locBits), ctx.bv_sort(db));
  }

  void declareUninterpretedHeap(const std::string &locName = "Loc",
                                const std::string &dataName = "Data") {
    z3::context &ctx = d_factory.getZ3Ctx();
    d_z3Solver.declareHeap(ctx.uninterpreted_sort(locName.c_str()),
                           ctx.uninterpreted_sort(dataName.c_str()));
  }

  bool hasHeap() const { return d_z3Solver.hasHeap(); }

  // Spatial SMTExpr helpers tied to this solver's factory/heap
  SMTExpr emp() const { return smtEmp(d_factory); }
  SMTExpr nil() const { return d_factory.createSMTExprFromZ3(d_z3Solver.nil()); }
  SMTExpr nil(const z3::sort &locSort) const {
    return smtNil(d_factory, locSort);
  }
  SMTExpr pto(const SMTExpr &loc, const SMTExpr &data) const {
    return smtPto(loc, data);
  }
  SMTExpr sep(const SMTExprVec &parts) const { return smtSep(parts); }
  SMTExpr sep(const std::vector<SMTExpr> &parts) const { return smtSep(parts); }
  template <typename... Args>
  SMTExpr sep(const SMTExpr &first, const Args &...rest) const {
    return smtSep(first, rest...);
  }
  SMTExpr wand(const SMTExpr &antecedent, const SMTExpr &consequent) const {
    return smtWand(antecedent, consequent);
  }

  void add(const SMTExpr &expr) {
    SMTExpr aligned = (&expr.getSMTFactory() == &d_factory)
                          ? expr
                          : d_factory.translate(expr);
    d_z3Solver.add(aligned.getZ3Expr());
  }

  void addAll(const SMTExprVec &vec) {
    for (unsigned i = 0; i < vec.size(); ++i)
      add(vec[i]);
  }

  void addAll(const std::vector<SMTExpr> &vec) {
    for (const auto &e : vec)
      add(e);
  }

  /** Imports all active assertions from a LIBSMT SMTSolver. */
  void addAssertionsFrom(SMTSolver &smtSolver) {
    addAll(smtSolver.assertions());
  }

  void push(unsigned nscopes = 1) { d_z3Solver.push(nscopes); }
  void pop(unsigned nscopes = 1) { d_z3Solver.pop(nscopes); }
  void resetAssertions() { d_z3Solver.resetAssertions(); }
  void reset() { d_z3Solver.reset(); }

  SMTExprVec assertions() const {
    return d_factory.createSMTExprVecFromZ3(d_z3Solver.assertions());
  }

  SMTSolver::SMTResultType check() {
    z3::check_result res = d_z3Solver.check();
    if (res == z3::sat)
      return SMTSolver::SMTRT_Sat;
    if (res == z3::unsat)
      return SMTSolver::SMTRT_Unsat;
    return SMTSolver::SMTRT_Unknown;
  }

  Result lastResult() const { return d_z3Solver.lastResult(); }

  /** Evaluates a pure SMTExpr under the last SAT/UNKNOWN model. */
  SMTExpr eval(const SMTExpr &expr) const {
    SMTExpr aligned = (&expr.getSMTFactory() == &d_factory)
                          ? expr
                          : d_factory.translate(expr);
    return d_factory.createSMTExprFromZ3(d_z3Solver.eval(aligned.getZ3Expr()));
  }

  /** Returns the separation heap model (`sep`, `pto`, `sep.emp`) as SMTExpr. */
  SMTExpr getHeapExpr() const {
    return d_factory.createSMTExprFromZ3(d_z3Solver.getHeap());
  }

  /** Returns `(= sep.nil <val>)` as an SMTExpr. */
  SMTExpr getNilExpr() const {
    return d_factory.createSMTExprFromZ3(d_z3Solver.getNilValue());
  }

  /** Returns concrete `(location, data)` pairs from the heap model. */
  std::vector<std::pair<SMTExpr, SMTExpr>> getHeapEntries() const {
    auto raw = d_z3Solver.getHeapEntries();
    std::vector<std::pair<SMTExpr, SMTExpr>> out;
    out.reserve(raw.size());
    for (const auto &kv : raw) {
      out.emplace_back(d_factory.createSMTExprFromZ3(kv.first),
                       d_factory.createSMTExprFromZ3(kv.second));
    }
    return out;
  }

  /**
   * Exports pure SMT constraints derived from the solved heap model:
   * nil assignment, non-nilness of every allocated cell, and pairwise
   * distinctness of allocated cell addresses.
   */
  SMTExprVec getPureHeapConstraints() const {
    SMTExprVec facts = d_factory.createEmptySMTExprVec();
    if (!hasHeap())
      return facts;

    SMTExpr nilEq = getNilExpr();
    facts.push_back(nilEq, true);

    z3::expr nilSym = d_z3Solver.nil();
    SMTExpr nilExpr = d_factory.createSMTExprFromZ3(nilSym);

    auto entries = getHeapEntries();
    for (const auto &kv : entries)
      facts.push_back(kv.first != nilExpr, true);

    if (entries.size() >= 2) {
      z3::expr_vector locs(d_factory.getZ3Ctx());
      for (const auto &kv : entries)
        locs.push_back(kv.first.getZ3Expr());
      facts.push_back(d_factory.createSMTExprFromZ3(z3::distinct(locs)), true);
    }
    return facts;
  }

  /** Pushes derived pure heap constraints into a LIBSMT SMTSolver. */
  void exportHeapFactsTo(SMTSolver &dst) const {
    SMTExprVec facts = getPureHeapConstraints();
    if (&dst.getSMTFactory() == &d_factory) {
      dst.addAll(facts);
    } else {
      dst.addAll(dst.getSMTFactory().translate(facts));
    }
  }

  std::string getModelString() const { return d_z3Solver.getModelString(); }

  Z3SepSolver &z3SepSolver() { return d_z3Solver; }
  const Z3SepSolver &z3SepSolver() const { return d_z3Solver; }

private:
  SMTFactory &d_factory;
  Z3SepSolver d_z3Solver;
};

} // namespace lotus::sep

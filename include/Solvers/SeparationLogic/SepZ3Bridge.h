#pragma once

#include "Solvers/SeparationLogic/SepSolver.h"
#include "Solvers/SeparationLogic/SepTypes.h"
#include "z3++.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus::sep {

/** Configuration controlling symbol preservation vs internal mangling. */
struct Z3BridgeOptions {
  bool mangleSymbols = false;
  bool allowSpatial = true;
  std::string nilSymbol = "sep.nil";
  std::string empSymbol = "sep.emp";
};

/**
 * Bidirectional AST and sort bridge between lotus::sep and z3::expr.
 * Preserves symbol identities and datatype definitions across round-trips.
 */
class Z3Bridge {
public:
  Z3Bridge(TermManager &tm, z3::context &ctx, Z3BridgeOptions opts = {});
  ~Z3Bridge();

  Z3Bridge(const Z3Bridge &) = delete;
  Z3Bridge &operator=(const Z3Bridge &) = delete;

  TermManager &termManager() { return d_tm; }
  const TermManager &termManager() const { return d_tm; }
  z3::context &z3Context() { return d_ctx; }
  const z3::context &z3Context() const { return d_ctx; }

  /** Collects Array(T, Bool) subexpressions used in Z3 set operations. */
  void collectSetContext(const z3::expr &ze);

  /** Translates a Z3 sort into a lotus::sep::Sort. */
  Sort toSepSort(const z3::sort &zs, bool asSetSort = false);

  /** Translates a lotus::sep::Sort into a Z3 sort. */
  z3::sort toZ3Sort(const Sort &s);

  /** Translates a FUNCTION-sorted sep constant into a Z3 func_decl. */
  z3::func_decl toZ3FuncDecl(const Term &fnConst);

  /** Returns the Z3 sep.nil constant for locSort. */
  z3::expr getNilConst(const Sort &locSort);

  /** Translates a Z3 expression (including spatial DSL nodes) to a sep::Term. */
  Term toSepTerm(const z3::expr &ze);

  /** Translates a sep::Term into a Z3 expression. */
  z3::expr toZ3Expr(const Term &t);

  /** Translates a sep::Term into a Z3 expression with an explicit bound env. */
  z3::expr toZ3Expr(const Term &t,
                    const std::unordered_map<uint64_t, z3::expr> &boundEnv);

  /** Reconstructs a canonical sep value Term from a evaluated Z3 model expr. */
  Term valueFromZ3(const z3::expr &e, const Sort &s);

  void clearCaches();

private:
  struct Impl;
  TermManager &d_tm;
  z3::context &d_ctx;
  std::unique_ptr<Impl> d_impl;
};

// ---------------------------------------------------------------------------
// Direct z3::expr Separation Logic Constructors
// ---------------------------------------------------------------------------

/** Builds a symbolic Z3 spatial `sep.emp` node of Bool sort. */
z3::expr z3Emp(z3::context &ctx);

/** Builds a symbolic Z3 `(as sep.nil <locSort>)` constant. */
z3::expr z3Nil(const z3::sort &locSort);

/** Builds a symbolic Z3 `(pto loc data)` node of Bool sort. */
z3::expr z3Pto(const z3::expr &loc, const z3::expr &data);

/** Builds a symbolic Z3 `(sep parts...)` node of Bool sort. */
z3::expr z3Star(const z3::expr_vector &parts);

/** Builds a symbolic Z3 `(sep parts...)` node from a vector of z3::expr. */
z3::expr z3Star(const std::vector<z3::expr> &parts);

/** Variadic helper for building Z3 `(sep e1 e2 ...)` formulas. */
template <typename... Args>
inline z3::expr z3Star(const z3::expr &first, const Args &...rest) {
  std::vector<z3::expr> parts{first, rest...};
  return z3Star(parts);
}

/** Builds a symbolic Z3 `(wand antecedent consequent)` node of Bool sort. */
z3::expr z3Wand(const z3::expr &antecedent, const z3::expr &consequent);

// ---------------------------------------------------------------------------
// Stateless Convenience Conversion Functions
// ---------------------------------------------------------------------------

Sort toSepSort(TermManager &tm, const z3::sort &zs);
z3::sort toZ3Sort(z3::context &ctx, const Sort &s);
Term toSepTerm(TermManager &tm, const z3::expr &ze);
z3::expr toZ3Expr(z3::context &ctx, const Term &term);

// ---------------------------------------------------------------------------
// Opt-in Natural DSL for z3::expr Separation Logic Construction
// ---------------------------------------------------------------------------

namespace dsl {

inline z3::expr emp(z3::context &ctx) { return z3Emp(ctx); }
inline z3::expr nil(const z3::sort &locSort) { return z3Nil(locSort); }
inline z3::expr pto(const z3::expr &loc, const z3::expr &data) {
  return z3Pto(loc, data);
}
inline z3::expr sep(const z3::expr_vector &parts) { return z3Star(parts); }
inline z3::expr sep(const std::vector<z3::expr> &parts) {
  return z3Star(parts);
}
template <typename... Args>
inline z3::expr sep(const z3::expr &first, const Args &...rest) {
  return z3Star(first, rest...);
}
inline z3::expr star(const z3::expr_vector &parts) { return z3Star(parts); }
inline z3::expr star(const std::vector<z3::expr> &parts) {
  return z3Star(parts);
}
template <typename... Args>
inline z3::expr star(const z3::expr &first, const Args &...rest) {
  return z3Star(first, rest...);
}
inline z3::expr wand(const z3::expr &antecedent, const z3::expr &consequent) {
  return z3Wand(antecedent, consequent);
}

} // namespace dsl

// ---------------------------------------------------------------------------
// z3::solver-style Wrapper over lotus::sep::Solver
// ---------------------------------------------------------------------------

/**
 * Provides a z3::solver-like C++ interface over lotus::sep::Solver.
 * Supports push/pop, incremental re-checking, direct z3::expr assertions,
 * pure expression evaluation, and heap model extraction as z3::expr.
 */
class Z3SepSolver {
public:
  explicit Z3SepSolver(z3::context &ctx);
  ~Z3SepSolver();

  Z3SepSolver(const Z3SepSolver &) = delete;
  Z3SepSolver &operator=(const Z3SepSolver &) = delete;

  z3::context &z3Context() { return d_ctx; }
  const z3::context &z3Context() const { return d_ctx; }

  void setLogic(const std::string &logic);
  void setOption(const std::string &option, const std::string &value);

  void declareHeap(const z3::sort &locSort, const z3::sort &dataSort);
  bool hasHeap() const;

  // Spatial formula helpers bound to this solver's context/heap
  z3::expr emp() const { return z3Emp(d_ctx); }
  z3::expr nil() const;
  z3::expr nil(const z3::sort &locSort) const { return z3Nil(locSort); }
  z3::expr pto(const z3::expr &loc, const z3::expr &data) const {
    return z3Pto(loc, data);
  }
  z3::expr sep(const z3::expr_vector &parts) const { return z3Star(parts); }
  z3::expr sep(const std::vector<z3::expr> &parts) const {
    return z3Star(parts);
  }
  template <typename... Args>
  z3::expr sep(const z3::expr &first, const Args &...rest) const {
    return z3Star(first, rest...);
  }
  z3::expr wand(const z3::expr &antecedent, const z3::expr &consequent) const {
    return z3Wand(antecedent, consequent);
  }

  void add(const z3::expr &constraint);
  void add(const z3::expr_vector &constraints);
  void add(const std::vector<z3::expr> &constraints);
  void addFrom(const z3::solver &z3Solver);

  void push(unsigned nscopes = 1);
  void pop(unsigned nscopes = 1);
  void resetAssertions();
  void reset();

  z3::expr_vector assertions() const;

  z3::check_result check();
  Result lastResult() const;

  /** Evaluates a pure z3::expr under the last SAT/UNKNOWN model. */
  z3::expr eval(const z3::expr &expr) const;

  /** Returns the separation logic heap model (`sep`, `pto`, `sep.emp`) as z3::expr. */
  z3::expr getHeap() const;

  /** Returns the `(= sep.nil <val>)` model constraint as z3::expr. */
  z3::expr getNilValue() const;

  /** Returns concrete `(location, data)` pairs of the heap model. */
  std::vector<std::pair<z3::expr, z3::expr>> getHeapEntries() const;

  std::string getModelString() const;

private:
  struct Impl;
  z3::context &d_ctx;
  std::unique_ptr<Impl> d_impl;
};

} // namespace lotus::sep

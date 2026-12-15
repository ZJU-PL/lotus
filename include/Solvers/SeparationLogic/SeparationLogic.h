#pragma once

#include "Solvers/SeparationLogic/SepSmt2Parser.h"
#include "Solvers/SeparationLogic/SepSolver.h"
#include "Solvers/SeparationLogic/SepTypes.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace lotus::sl {

using Value = std::string;
using Heap = std::map<Value, Value>;

class Formula {
public:
  enum class Kind { True, False, Equal, Emp, Pto, Star, Wand, Not, And, Or };
  Kind kind() const { return d_kind; }
  const std::vector<std::shared_ptr<const Formula>> &children() const {
    return d_children;
  }
  const std::string &left() const { return d_left; }
  const std::string &right() const { return d_right; }

  static std::shared_ptr<const Formula> truth(bool value);
  static std::shared_ptr<const Formula> equal(Value a, Value b);
  static std::shared_ptr<const Formula> emp();
  static std::shared_ptr<const Formula> pto(Value location, Value data);
  static std::shared_ptr<const Formula>
      star(std::vector<std::shared_ptr<const Formula>>);
  static std::shared_ptr<const Formula>
  wand(std::shared_ptr<const Formula> antecedent,
       std::shared_ptr<const Formula> consequent);
  static std::shared_ptr<const Formula> neg(std::shared_ptr<const Formula>);
  static std::shared_ptr<const Formula>
      all(std::vector<std::shared_ptr<const Formula>>);
  static std::shared_ptr<const Formula>
      any(std::vector<std::shared_ptr<const Formula>>);

public:
  explicit Formula(Kind k) : d_kind(k) {}
  Kind d_kind;
  std::string d_left, d_right;
  std::vector<std::shared_ptr<const Formula>> d_children;
};

struct Result {
  bool sat = false;
  Heap heap;
};

/** Finite-model and SMT-backed solver for ground SL(T)_{Loc,Data} formulas.
 * Kept for backwards compatibility with the lotus::sl API and backed by
 * lotus::sep::Solver.
 */
class Solver {
public:
  Result check(const std::shared_ptr<const Formula> &formula) const;
  static bool satisfies(const Formula &, const Heap &);
};

} // namespace lotus::sl

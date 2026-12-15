#pragma once

#include "Solvers/SeparationLogic/SepSolver.h"
#include "Solvers/SeparationLogic/SepTypes.h"

#include <iostream>
#include <memory>
#include <string>

namespace lotus::sep {

/** SMT-LIB 2.6 + separation logic parser and script interpreter.
 * Supports cvc5's separation logic commands and syntax:
 * (set-logic ...), (declare-heap (Loc Data)), sep.emp, (as sep.nil Sort),
 * (pto l d), (sep ...), (wand ...), (declare-sort ...), (define-sort ...),
 * (declare-datatype ...), (declare-datatypes ...), (declare-const ...),
 * (declare-fun ...), (define-fun ...), (assert ...), (check-sat),
 * (get-model), (get-value ...), (set-option ...), (set-info ...), etc.
 */
class Smt2Runner {
public:
  Smt2Runner(TermManager &tm, Solver &solver, std::ostream &out = std::cout,
             std::ostream &err = std::cerr);
  ~Smt2Runner();

  /** Execute all SMT-LIB2 commands in the given string. Returns exit code
   * (0 on success, non-zero on syntax/logic/expected-status error).
   */
  int runString(const std::string &script);

  /** Execute all SMT-LIB2 commands in the given file. */
  int runFile(const std::string &filename);

  /** Return the result of the most recent (check-sat), if any. */
  const Result &lastResult() const;

private:
  struct Impl;
  std::unique_ptr<Impl> d_impl;
};

} // namespace lotus::sep

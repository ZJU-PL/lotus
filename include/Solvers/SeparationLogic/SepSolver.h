#pragma once

#include "Solvers/SeparationLogic/SepTypes.h"

#include <memory>
#include <string>
#include <vector>

namespace lotus::sep {

/** Separation logic solver compatible with cvc5's SL(T)_{Loc,Data} theory. */
class Solver {
public:
  explicit Solver(TermManager &tm);
  ~Solver();

  Solver(const Solver &) = delete;
  Solver &operator=(const Solver &) = delete;

  TermManager &getTermManager() { return d_tm; }
  const TermManager &getTermManager() const { return d_tm; }

  void setLogic(const std::string &logic);
  bool isLogicSet() const;
  std::string getLogic() const;

  void setOption(const std::string &option, const std::string &value);
  std::string getOption(const std::string &option) const;

  void declareSepHeap(const Sort &locSort, const Sort &dataSort);
  bool hasSepHeap() const;
  Sort getSepLocSort() const;
  Sort getSepDataSort() const;

  void assertFormula(const Term &term);
  std::vector<Term> getAssertions() const;

  Result checkSat();

  Term getValue(const Term &term) const;
  std::vector<Term> getValue(const std::vector<Term> &terms) const;
  Term getValueSepHeap() const;
  Term getValueSepNil() const;

  std::vector<Term> getDeclaredConsts() const;
  std::string getModelString() const;

  void push(uint32_t nscopes = 1);
  void pop(uint32_t nscopes = 1);
  void resetAssertions();
  void reset();

private:
  struct Impl;
  TermManager &d_tm;
  std::unique_ptr<Impl> d_impl;
};

} // namespace lotus::sep

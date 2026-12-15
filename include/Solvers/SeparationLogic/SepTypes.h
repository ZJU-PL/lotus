#pragma once

#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lotus::sep {

class TermManager;

/** Exception thrown by the separation logic API and SMT-LIB2 frontend. */
class SepException : public std::runtime_error {
public:
  explicit SepException(const std::string &msg) : std::runtime_error(msg) {}
};

/** Sort categories supported by the separation logic solver. */
enum class SortKind {
  NULL_SORT,
  BOOL,
  INT,
  REAL,
  BITVECTOR,
  UNINTERPRETED,
  ARRAY,
  SET,
  DATATYPE,
  FUNCTION,
};

/** Term operator kinds, mirroring cvc5::Kind for core, theories, and sep. */
enum class Kind {
  NULL_TERM,

  // Values and symbols
  CONSTANT,
  VARIABLE,
  BOUND_VARIABLE,
  CONST_BOOLEAN,
  CONST_INTEGER,
  CONST_RATIONAL,
  CONST_BITVECTOR,

  // Separation logic
  SEP_NIL,
  SEP_EMP,
  SEP_PTO,
  SEP_STAR,
  SEP_WAND,

  // Boolean / core
  NOT,
  AND,
  OR,
  IMPLIES,
  XOR,
  ITE,
  EQUAL,
  DISTINCT,

  // Arithmetic
  ADD,
  SUB,
  NEG,
  MULT,
  INTS_DIVISION,
  INTS_MODULUS,
  DIVISION,
  ABS,
  LT,
  LEQ,
  GT,
  GEQ,
  TO_REAL,
  TO_INTEGER,
  IS_INTEGER,

  // Bit-vectors
  BITVECTOR_CONCAT,
  BITVECTOR_EXTRACT,
  BITVECTOR_SIGN_EXTEND,
  BITVECTOR_ZERO_EXTEND,
  BITVECTOR_REPEAT,
  BITVECTOR_ROTATE_LEFT,
  BITVECTOR_ROTATE_RIGHT,
  BITVECTOR_NOT,
  BITVECTOR_NEG,
  BITVECTOR_AND,
  BITVECTOR_OR,
  BITVECTOR_XOR,
  BITVECTOR_NAND,
  BITVECTOR_NOR,
  BITVECTOR_XNOR,
  BITVECTOR_ADD,
  BITVECTOR_SUB,
  BITVECTOR_MULT,
  BITVECTOR_UDIV,
  BITVECTOR_UREM,
  BITVECTOR_SDIV,
  BITVECTOR_SREM,
  BITVECTOR_SMOD,
  BITVECTOR_SHL,
  BITVECTOR_LSHR,
  BITVECTOR_ASHR,
  BITVECTOR_ULT,
  BITVECTOR_ULE,
  BITVECTOR_UGT,
  BITVECTOR_UGE,
  BITVECTOR_SLT,
  BITVECTOR_SLE,
  BITVECTOR_SGT,
  BITVECTOR_SGE,
  BITVECTOR_COMP,
  BITVECTOR_UBV_TO_INT,
  INT_TO_BITVECTOR,

  // Arrays & sets
  SELECT,
  STORE,
  CONST_ARRAY,
  SET_EMPTY,
  SET_SINGLETON,
  SET_UNION,
  SET_INTER,
  SET_MINUS,
  SET_COMPLEMENT,
  SET_MEMBER,
  SET_SUBSET,

  // Uninterpreted functions & datatypes
  APPLY_UF,
  APPLY_CONSTRUCTOR,
  APPLY_SELECTOR,
  APPLY_TESTER,

  // Binders
  VARIABLE_LIST,
  FORALL,
  EXISTS,
};

struct SortImpl;
struct TermImpl;
struct DatatypeDecl;

/** Immutable handle to a sort managed by TermManager. */
class Sort {
public:
  Sort() = default;
  explicit Sort(std::shared_ptr<const SortImpl> impl)
      : d_impl(std::move(impl)) {}

  bool isNull() const { return !d_impl; }
  uint64_t getId() const;
  SortKind getKind() const;
  bool isBoolean() const { return getKind() == SortKind::BOOL; }
  bool isInteger() const { return getKind() == SortKind::INT; }
  bool isReal() const { return getKind() == SortKind::REAL; }
  bool isBitVector() const { return getKind() == SortKind::BITVECTOR; }
  bool isUninterpretedSort() const {
    return getKind() == SortKind::UNINTERPRETED;
  }
  bool isArray() const { return getKind() == SortKind::ARRAY; }
  bool isSet() const { return getKind() == SortKind::SET; }
  bool isDatatype() const { return getKind() == SortKind::DATATYPE; }
  bool isFunction() const { return getKind() == SortKind::FUNCTION; }

  uint32_t getBitVectorSize() const;
  std::string getName() const;
  Sort getArrayIndexSort() const;
  Sort getArrayElementSort() const;
  Sort getSetElementSort() const;
  std::vector<Sort> getFunctionDomainSorts() const;
  Sort getFunctionCodomainSort() const;
  const DatatypeDecl &getDatatypeDecl() const;

  std::string toString() const;
  bool operator==(const Sort &other) const;
  bool operator!=(const Sort &other) const { return !(*this == other); }
  bool operator<(const Sort &other) const;

  const std::shared_ptr<const SortImpl> &impl() const { return d_impl; }

private:
  std::shared_ptr<const SortImpl> d_impl;
};

struct DatatypeSelectorDecl {
  std::string name;
  std::string sortName; // non-empty if referencing a mutually-recursive DT
  Sort sort;
};

struct DatatypeConstructorDecl {
  std::string name;
  std::vector<DatatypeSelectorDecl> selectors;
};

struct DatatypeDecl {
  std::string name;
  std::vector<DatatypeConstructorDecl> constructors;
};

std::ostream &operator<<(std::ostream &os, const Sort &s);

/** Immutable AST handle managed by TermManager. */
class Term {
public:
  Term() = default;
  explicit Term(std::shared_ptr<const TermImpl> impl)
      : d_impl(std::move(impl)) {}

  bool isNull() const { return !d_impl; }
  uint64_t getId() const;
  Kind getKind() const;
  Sort getSort() const;
  size_t getNumChildren() const;
  Term operator[](size_t index) const;

  std::vector<Term>::const_iterator begin() const;
  std::vector<Term>::const_iterator end() const;

  bool isBooleanValue() const;
  bool getBooleanValue() const;
  bool isIntegerValue() const;
  std::string getIntegerValue() const;
  int64_t getInt64Value() const;
  bool isRealValue() const;
  std::string getRealValue() const;
  bool isBitVectorValue() const;
  uint32_t getBitVectorSize() const;
  std::string getBitVectorValue(uint32_t base = 2) const;
  uint64_t getUInt64Value() const;

  std::string getSymbol() const;
  const std::vector<uint32_t> &getIndices() const;
  std::string getOpName() const;

  std::string toString() const;
  bool operator==(const Term &other) const;
  bool operator!=(const Term &other) const { return !(*this == other); }
  bool operator<(const Term &other) const;

  const std::shared_ptr<const TermImpl> &impl() const { return d_impl; }

private:
  std::shared_ptr<const TermImpl> d_impl;
};

std::ostream &operator<<(std::ostream &os, const Term &t);

/** Result returned by Solver::checkSat(). */
class Result {
public:
  enum Status { NONE, SAT, UNSAT, UNKNOWN };

  Result() = default;
  explicit Result(Status st, std::string explanation = "")
      : d_status(st), d_explanation(std::move(explanation)) {}

  bool isNull() const { return d_status == NONE; }
  bool isSat() const { return d_status == SAT; }
  bool isUnsat() const { return d_status == UNSAT; }
  bool isUnknown() const { return d_status == UNKNOWN; }
  Status getStatus() const { return d_status; }
  const std::string &getUnknownExplanation() const { return d_explanation; }

  std::string toString() const;
  bool operator==(const Result &other) const {
    return d_status == other.d_status;
  }
  bool operator!=(const Result &other) const { return !(*this == other); }

private:
  Status d_status = NONE;
  std::string d_explanation;
};

std::ostream &operator<<(std::ostream &os, const Result &r);

/** Factory for sorts and terms, providing a cvc5-compatible C++ API. */
class TermManager {
public:
  TermManager();
  ~TermManager();

  // Sorts
  Sort getBooleanSort();
  Sort getIntegerSort();
  Sort getRealSort();
  Sort mkBitVectorSort(uint32_t size);
  Sort mkUninterpretedSort(const std::string &name = "");
  Sort mkArraySort(const Sort &indexSort, const Sort &elemSort);
  Sort mkSetSort(const Sort &elemSort);
  Sort mkFunctionSort(const std::vector<Sort> &sorts, const Sort &codomain);
  Sort mkDatatypeSort(const DatatypeDecl &decl);
  std::vector<Sort> mkDatatypeSorts(const std::vector<DatatypeDecl> &decls);

  // Constants and values
  Term mkTrue();
  Term mkFalse();
  Term mkBoolean(bool val);
  Term mkInteger(int64_t val);
  Term mkInteger(const std::string &val);
  Term mkReal(const std::string &val);
  Term mkReal(int64_t num, int64_t den = 1);
  Term mkBitVector(uint32_t size, uint64_t val = 0);
  Term mkBitVector(uint32_t size, const std::string &val, uint32_t base);

  Term mkConst(const Sort &sort, const std::string &symbol = "");
  Term mkVar(const Sort &sort, const std::string &symbol = "");

  // Separation logic terms
  Term mkSepEmp();
  Term mkSepNil(const Sort &sort);

  // Compound terms
  Term mkTerm(Kind kind, const std::vector<Term> &children = {});
  Term mkTerm(Kind kind, const std::vector<uint32_t> &indices,
              const std::vector<Term> &children);
  Term mkNamedOpTerm(Kind kind, const std::string &opName, const Sort &sort,
                     const std::vector<Term> &children = {});
  Term mkConstArray(const Sort &arraySort, const Term &val);
  Term mkEmptySet(const Sort &setSort);

  /** Simplify/normalize a term using cvc5-compatible sep & pure rewrites. */
  Term rewrite(const Term &term);

  /** True if the term is a spatial term (contains sep.emp, pto, sep, wand). */
  static bool isSpatial(const Term &term);

private:
  struct Impl;
  std::unique_ptr<Impl> d_impl;

  Term intern(std::shared_ptr<const TermImpl> node);
  Sort internSort(std::shared_ptr<const SortImpl> node);
};

} // namespace lotus::sep

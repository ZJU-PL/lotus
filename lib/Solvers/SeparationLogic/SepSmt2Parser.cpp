#include "Solvers/SeparationLogic/SepSmt2Parser.h"

#include <cctype>
#include <cstdint>
#include <exception>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lotus::sep {

namespace {

// ---------------------------------------------------------------------------
// S-Expression Lexer & Parser
// ---------------------------------------------------------------------------

struct SExpr {
  enum class Type { ATOM, STRING, LIST };
  Type type = Type::ATOM;
  std::string text;
  std::vector<SExpr> list;

  bool isAtom() const { return type == Type::ATOM; }
  bool isString() const { return type == Type::STRING; }
  bool isList() const { return type == Type::LIST; }
};

class SExprParser {
public:
  explicit SExprParser(const std::string &src) : d_src(src) {}

  bool parseNext(SExpr &out) {
    skipWsAndComments();
    if (d_pos >= d_src.size())
      return false;
    out = parseExpr();
    return true;
  }

private:
  const std::string &d_src;
  size_t d_pos = 0;

  void skipWsAndComments() {
    while (d_pos < d_src.size()) {
      unsigned char ch = static_cast<unsigned char>(d_src[d_pos]);
      if (std::isspace(ch)) {
        ++d_pos;
      } else if (d_src[d_pos] == ';') {
        while (d_pos < d_src.size() && d_src[d_pos] != '\n')
          ++d_pos;
      } else {
        break;
      }
    }
  }

  SExpr parseExpr() {
    skipWsAndComments();
    if (d_pos >= d_src.size())
      throw SepException("Unexpected end of SMT-LIB2 input");

    char ch = d_src[d_pos];
    if (ch == '(') {
      ++d_pos;
      SExpr node;
      node.type = SExpr::Type::LIST;
      while (true) {
        skipWsAndComments();
        if (d_pos >= d_src.size())
          throw SepException("Unterminated '(' in SMT-LIB2 input");
        if (d_src[d_pos] == ')') {
          ++d_pos;
          return node;
        }
        node.list.push_back(parseExpr());
      }
    }
    if (ch == ')')
      throw SepException("Unexpected ')' in SMT-LIB2 input");

    if (ch == '"') {
      ++d_pos;
      std::string s;
      while (d_pos < d_src.size()) {
        if (d_src[d_pos] == '"') {
          if (d_pos + 1 < d_src.size() && d_src[d_pos + 1] == '"') {
            s.push_back('"');
            d_pos += 2;
          } else {
            ++d_pos;
            SExpr node;
            node.type = SExpr::Type::STRING;
            node.text = std::move(s);
            return node;
          }
        } else {
          s.push_back(d_src[d_pos++]);
        }
      }
      throw SepException("Unterminated string literal");
    }

    if (ch == '|') {
      ++d_pos;
      std::string s;
      while (d_pos < d_src.size() && d_src[d_pos] != '|')
        s.push_back(d_src[d_pos++]);
      if (d_pos >= d_src.size())
        throw SepException("Unterminated quoted symbol |...|");
      ++d_pos;
      SExpr node;
      node.type = SExpr::Type::ATOM;
      node.text = std::move(s);
      return node;
    }

    std::string sym;
    while (d_pos < d_src.size()) {
      unsigned char c = static_cast<unsigned char>(d_src[d_pos]);
      if (std::isspace(c) || c == '(' || c == ')' || c == ';')
        break;
      sym.push_back(d_src[d_pos++]);
    }
    SExpr node;
    node.type = SExpr::Type::ATOM;
    node.text = std::move(sym);
    return node;
  }
};

// ---------------------------------------------------------------------------
// Term Substitution for define-fun macros
// ---------------------------------------------------------------------------

Term substituteTerm(TermManager &tm, const Term &n,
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
  std::unordered_map<uint64_t, Term> localSub;
  const auto *activeSub = &sub;
  if (k == Kind::FORALL || k == Kind::EXISTS) {
    localSub = sub;
    for (const auto &v : n[0])
      localSub.erase(v.getId());
    activeSub = &localSub;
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
      Term nc = (activeSub == &sub)
                    ? substituteTerm(tm, n[i], sub, cache)
                    : substituteTerm(tm, n[i], *activeSub, localCache);
      changed = changed || (nc != n[i]);
      cs.push_back(nc);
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
  if (activeSub == &sub)
    cache[n.getId()] = res;
  return res;
}

bool isNumeralString(const std::string &s) {
  if (s.empty())
    return false;
  for (unsigned char c : s) {
    if (!std::isdigit(c))
      return false;
  }
  return true;
}

bool isDecimalString(const std::string &s) {
  auto dot = s.find('.');
  if (dot == std::string::npos || dot == 0 || dot + 1 >= s.size())
    return false;
  return isNumeralString(s.substr(0, dot)) && isNumeralString(s.substr(dot + 1));
}

} // namespace

struct Smt2Runner::Impl {
  TermManager &tm;
  Solver &solver;
  std::ostream &out;
  std::ostream &err;
  Result lastResult;

  // Symbol tables
  struct SortMacro {
    std::vector<std::string> params;
    SExpr body;
  };
  struct FunMacro {
    std::vector<Term> params;
    Sort retSort;
    Term body;
  };
  struct DtOpInfo {
    enum class Role { CONSTRUCTOR, SELECTOR };
    Role role;
    Sort dtSort;
    std::string opName;
    std::vector<Sort> argSorts;
    Sort retSort;
  };

  std::unordered_map<std::string, Sort> sorts;
  std::unordered_map<std::string, SortMacro> sortMacros;
  std::unordered_map<std::string, Term> globals;
  std::vector<Term> declaredZeroArityConsts;
  std::unordered_map<std::string, FunMacro> funMacros;
  std::unordered_map<std::string, DtOpInfo> dtOps;
  std::vector<std::unordered_map<std::string, Term>> scopes;
  bool sepOperatorsActive = false;

  Impl(TermManager &tm_, Solver &slv_, std::ostream &o, std::ostream &e)
      : tm(tm_), solver(slv_), out(o), err(e) {
    sorts["Bool"] = tm.getBooleanSort();
    sorts["Int"] = tm.getIntegerSort();
    sorts["Real"] = tm.getRealSort();
  }

  void resetTables() {
    sorts.clear();
    sortMacros.clear();
    globals.clear();
    declaredZeroArityConsts.clear();
    funMacros.clear();
    dtOps.clear();
    scopes.clear();
    sepOperatorsActive = false;
    sorts["Bool"] = tm.getBooleanSort();
    sorts["Int"] = tm.getIntegerSort();
    sorts["Real"] = tm.getRealSort();
  }

  void enableSepIfNeeded() {
    if (sepOperatorsActive)
      return;
    // Activated automatically when logic supports sep (QF_ALL, ALL, SEP_*, etc.)
    sepOperatorsActive = true;
  }

  Sort parseSort(const SExpr &se) {
    if (se.isAtom()) {
      auto it = sorts.find(se.text);
      if (it != sorts.end())
        return it->second;
      auto mit = sortMacros.find(se.text);
      if (mit != sortMacros.end() && mit->second.params.empty())
        return parseSort(mit->second.body);
      throw SepException("Unknown sort: " + se.text);
    }
    if (!se.isList() || se.list.empty())
      throw SepException("Malformed sort expression");
    const auto &head = se.list[0];
    if (head.isAtom() && head.text == "_") {
      if (se.list.size() == 3 && se.list[1].isAtom() &&
          se.list[1].text == "BitVec" && se.list[2].isAtom()) {
        uint32_t w = static_cast<uint32_t>(std::stoul(se.list[2].text));
        return tm.mkBitVectorSort(w);
      }
      throw SepException("Unsupported indexed sort");
    }
    if (head.isAtom() && head.text == "Array" && se.list.size() == 3) {
      return tm.mkArraySort(parseSort(se.list[1]), parseSort(se.list[2]));
    }
    if (head.isAtom() && head.text == "Set" && se.list.size() == 2) {
      return tm.mkSetSort(parseSort(se.list[1]));
    }
    if (head.isAtom()) {
      auto mit = sortMacros.find(head.text);
      if (mit != sortMacros.end() &&
          mit->second.params.size() == se.list.size() - 1) {
        std::unordered_map<std::string, Sort> saved;
        for (size_t i = 0; i < mit->second.params.size(); ++i) {
          const std::string &pname = mit->second.params[i];
          auto sit = sorts.find(pname);
          if (sit != sorts.end())
            saved[pname] = sit->second;
          sorts[pname] = parseSort(se.list[i + 1]);
        }
        Sort res = parseSort(mit->second.body);
        for (const auto &pname : mit->second.params) {
          auto sit = saved.find(pname);
          if (sit != saved.end())
            sorts[pname] = sit->second;
          else
            sorts.erase(pname);
        }
        return res;
      }
    }
    throw SepException("Unsupported sort expression");
  }

  Term lookupVar(const std::string &sym) const {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
      auto fit = it->find(sym);
      if (fit != it->end())
        return fit->second;
    }
    auto git = globals.find(sym);
    if (git != globals.end())
      return git->second;
    return Term();
  }

  Term parseTerm(const SExpr &se) {
    if (se.isAtom()) {
      const std::string &s = se.text;
      if (s == "true")
        return tm.mkTrue();
      if (s == "false")
        return tm.mkFalse();
      if (s == "sep.emp")
        return tm.mkSepEmp();
      if (s == "sep.nil") {
        // Placeholder Bool sort as in cvc5 Smt2State::addSepOperators
        return tm.mkSepNil(tm.getBooleanSort());
      }
      if (isNumeralString(s))
        return tm.mkInteger(s);
      if (isDecimalString(s))
        return tm.mkReal(s);
      if (s.rfind("#x", 0) == 0 && s.size() > 2) {
        std::string hex = s.substr(2);
        return tm.mkBitVector(static_cast<uint32_t>(hex.size() * 4), hex, 16);
      }
      if (s.rfind("#b", 0) == 0 && s.size() > 2) {
        std::string bin = s.substr(2);
        return tm.mkBitVector(static_cast<uint32_t>(bin.size()), bin, 2);
      }

      Term local = lookupVar(s);
      if (!local.isNull()) {
        if (local.getSort().isFunction() &&
            local.getSort().getFunctionDomainSorts().empty())
          return local;
        return local;
      }

      // 0-ary define-fun
      auto fit = funMacros.find(s);
      if (fit != funMacros.end() && fit->second.params.empty())
        return fit->second.body;

      // 0-ary datatype constructor
      auto dit = dtOps.find(s);
      if (dit != dtOps.end() && dit->second.role == DtOpInfo::Role::CONSTRUCTOR &&
          dit->second.argSorts.empty()) {
        return tm.mkNamedOpTerm(Kind::APPLY_CONSTRUCTOR, s, dit->second.dtSort,
                                {});
      }

      // Accept shorthand signed numeric literals like `-1` and `-1.5` (cvc5 ext)
      if (s.size() > 1 && s[0] == '-' && isNumeralString(s.substr(1)))
        return tm.mkInteger(s);
      if (s.size() > 3 && s[0] == '-' && isDecimalString(s.substr(1)))
        return tm.mkReal(s);

      throw SepException("Unknown symbol: " + s);
    }

    if (!se.isList() || se.list.empty())
      throw SepException("Malformed term expression");

    const SExpr &head = se.list[0];

    // Special binder / syntactic forms
    if (head.isAtom()) {
      const std::string &op = head.text;

      if (op == "!") {
        if (se.list.size() < 2)
          throw SepException("Malformed '!' annotation");
        return parseTerm(se.list[1]);
      }

      if (op == "as") {
        if (se.list.size() != 3)
          throw SepException("Malformed 'as' expression");
        Sort s = parseSort(se.list[2]);
        if (se.list[1].isAtom()) {
          const std::string &sym = se.list[1].text;
          if (sym == "sep.nil")
            return tm.mkSepNil(s);
          if (sym == "set.empty")
            return tm.mkEmptySet(s);
          if (sym == "const") {
            // (as const (Array I E)) shouldn't stand alone; handled in ((as const ...) v)
            throw SepException("Bare (as const ...) without value");
          }
          auto dit = dtOps.find(sym);
          if (dit != dtOps.end() &&
              dit->second.role == DtOpInfo::Role::CONSTRUCTOR &&
              dit->second.argSorts.empty()) {
            return tm.mkNamedOpTerm(Kind::APPLY_CONSTRUCTOR, sym, s, {});
          }
        }
        return parseTerm(se.list[1]);
      }

      if (op == "_") {
        if (se.list.size() == 3 && se.list[1].isAtom() &&
            se.list[1].text.rfind("bv", 0) == 0 && se.list[2].isAtom()) {
          std::string valStr = se.list[1].text.substr(2);
          uint32_t w = static_cast<uint32_t>(std::stoul(se.list[2].text));
          return tm.mkBitVector(w, valStr, 10);
        }
        throw SepException("Malformed bare indexed term");
      }

      if (op == "let") {
        if (se.list.size() != 3 || !se.list[1].isList())
          throw SepException("Malformed 'let' expression");
        std::unordered_map<std::string, Term> frame;
        for (const auto &binding : se.list[1].list) {
          if (!binding.isList() || binding.list.size() != 2 ||
              !binding.list[0].isAtom())
            throw SepException("Malformed 'let' binding");
          frame[binding.list[0].text] = parseTerm(binding.list[1]);
        }
        scopes.push_back(std::move(frame));
        Term body = parseTerm(se.list[2]);
        scopes.pop_back();
        return body;
      }

      if (op == "forall" || op == "exists") {
        if (se.list.size() != 3 || !se.list[1].isList())
          throw SepException("Malformed quantifier expression");
        std::unordered_map<std::string, Term> frame;
        std::vector<Term> bvs;
        for (const auto &vdecl : se.list[1].list) {
          if (!vdecl.isList() || vdecl.list.size() != 2 ||
              !vdecl.list[0].isAtom())
            throw SepException("Malformed quantifier variable");
          Sort vs = parseSort(vdecl.list[1]);
          Term v = tm.mkVar(vs, vdecl.list[0].text);
          frame[vdecl.list[0].text] = v;
          bvs.push_back(v);
        }
        scopes.push_back(std::move(frame));
        Term body = parseTerm(se.list[2]);
        scopes.pop_back();
        Term vl = tm.mkTerm(Kind::VARIABLE_LIST, bvs);
        return tm.mkTerm(op == "forall" ? Kind::FORALL : Kind::EXISTS,
                         {vl, body});
      }
    }

    // Indexed head ((_ op i1 ...) args...) or ((as const ...) val)
    if (head.isList() && !head.list.empty() && head.list[0].isAtom()) {
      if (head.list[0].text == "as" && head.list.size() == 3 &&
          head.list[1].isAtom() && head.list[1].text == "const" &&
          se.list.size() == 2) {
        Sort arrSort = parseSort(head.list[2]);
        return tm.mkConstArray(arrSort, parseTerm(se.list[1]));
      }
      if (head.list[0].text == "_" && head.list.size() >= 2 &&
          head.list[1].isAtom()) {
        const std::string &iop = head.list[1].text;
        if (iop == "is" && head.list.size() == 3 && head.list[2].isAtom() &&
            se.list.size() == 2) {
          const std::string &cname = head.list[2].text;
          Term arg = parseTerm(se.list[1]);
          return tm.mkNamedOpTerm(Kind::APPLY_TESTER, cname,
                                  tm.getBooleanSort(), {arg});
        }
        std::vector<uint32_t> idxs;
        for (size_t i = 2; i < head.list.size(); ++i) {
          if (!head.list[i].isAtom())
            throw SepException("Invalid index in '_' operator");
          idxs.push_back(static_cast<uint32_t>(std::stoul(head.list[i].text)));
        }
        std::vector<Term> args;
        for (size_t i = 1; i < se.list.size(); ++i)
          args.push_back(parseTerm(se.list[i]));
        if (iop == "extract")
          return tm.mkTerm(Kind::BITVECTOR_EXTRACT, idxs, args);
        if (iop == "sign_extend")
          return tm.mkTerm(Kind::BITVECTOR_SIGN_EXTEND, idxs, args);
        if (iop == "zero_extend")
          return tm.mkTerm(Kind::BITVECTOR_ZERO_EXTEND, idxs, args);
        if (iop == "repeat")
          return tm.mkTerm(Kind::BITVECTOR_REPEAT, idxs, args);
        if (iop == "rotate_left")
          return tm.mkTerm(Kind::BITVECTOR_ROTATE_LEFT, idxs, args);
        if (iop == "rotate_right")
          return tm.mkTerm(Kind::BITVECTOR_ROTATE_RIGHT, idxs, args);
        if (iop == "int2bv" || iop == "int_to_bv")
          return tm.mkTerm(Kind::INT_TO_BITVECTOR, idxs, args);
        throw SepException("Unsupported indexed operator: " + iop);
      }
    }

    if (!head.isAtom())
      throw SepException("Unsupported operator application");

    const std::string &op = head.text;
    std::vector<Term> args;
    args.reserve(se.list.size() - 1);
    for (size_t i = 1; i < se.list.size(); ++i)
      args.push_back(parseTerm(se.list[i]));

    // User-defined function macros (define-fun)
    auto mIt = funMacros.find(op);
    if (mIt != funMacros.end()) {
      const FunMacro &fm = mIt->second;
      if (fm.params.size() != args.size())
        throw SepException("Arity mismatch calling define-fun " + op);
      std::unordered_map<uint64_t, Term> sub;
      for (size_t i = 0; i < args.size(); ++i)
        sub[fm.params[i].getId()] = args[i];
      std::unordered_map<uint64_t, Term> cache;
      return substituteTerm(tm, fm.body, sub, cache);
    }

    // Datatype constructors / selectors
    auto dtIt = dtOps.find(op);
    if (dtIt != dtOps.end()) {
      if (dtIt->second.role == DtOpInfo::Role::CONSTRUCTOR) {
        return tm.mkNamedOpTerm(Kind::APPLY_CONSTRUCTOR, op, dtIt->second.dtSort,
                                args);
      }
      return tm.mkNamedOpTerm(Kind::APPLY_SELECTOR, op, dtIt->second.retSort,
                              args);
    }

    // Uninterpreted functions
    Term fnTerm = lookupVar(op);
    if (!fnTerm.isNull() && fnTerm.getSort().isFunction()) {
      std::vector<Term> uargs;
      uargs.push_back(fnTerm);
      uargs.insert(uargs.end(), args.begin(), args.end());
      return tm.mkTerm(Kind::APPLY_UF, uargs);
    }

    // Separation logic operators
    if (op == "pto")
      return tm.mkTerm(Kind::SEP_PTO, args);
    if (op == "sep")
      return tm.mkTerm(Kind::SEP_STAR, args);
    if (op == "wand")
      return tm.mkTerm(Kind::SEP_WAND, args);

    // Core Boolean
    if (op == "not")
      return tm.mkTerm(Kind::NOT, args);
    if (op == "and")
      return (args.size() == 1) ? args[0] : tm.mkTerm(Kind::AND, args);
    if (op == "or")
      return (args.size() == 1) ? args[0] : tm.mkTerm(Kind::OR, args);
    if (op == "xor")
      return (args.size() == 1) ? args[0] : tm.mkTerm(Kind::XOR, args);
    if (op == "=>") {
      if (args.size() < 2)
        throw SepException("'=>' expects at least 2 arguments");
      Term acc = args.back();
      for (size_t i = args.size() - 1; i > 0; --i)
        acc = tm.mkTerm(Kind::IMPLIES, {args[i - 1], acc});
      return acc;
    }
    if (op == "ite")
      return tm.mkTerm(Kind::ITE, args);
    if (op == "=") {
      if (args.size() < 2)
        throw SepException("'=' expects at least 2 arguments");
      if (args.size() == 2)
        return tm.mkTerm(Kind::EQUAL, args);
      std::vector<Term> eqs;
      for (size_t i = 0; i + 1 < args.size(); ++i)
        eqs.push_back(tm.mkTerm(Kind::EQUAL, {args[i], args[i + 1]}));
      return tm.mkTerm(Kind::AND, eqs);
    }
    if (op == "distinct")
      return tm.mkTerm(Kind::DISTINCT, args);

    // Arithmetic
    if (op == "+")
      return (args.size() == 1) ? args[0] : tm.mkTerm(Kind::ADD, args);
    if (op == "-")
      return tm.mkTerm(Kind::SUB, args);
    if (op == "*")
      return (args.size() == 1) ? args[0] : tm.mkTerm(Kind::MULT, args);
    if (op == "div")
      return tm.mkTerm(Kind::INTS_DIVISION, args);
    if (op == "mod")
      return tm.mkTerm(Kind::INTS_MODULUS, args);
    if (op == "/")
      return tm.mkTerm(Kind::DIVISION, args);
    if (op == "abs")
      return tm.mkTerm(Kind::ABS, args);
    if (op == "<")
      return tm.mkTerm(Kind::LT, args);
    if (op == "<=")
      return tm.mkTerm(Kind::LEQ, args);
    if (op == ">")
      return tm.mkTerm(Kind::GT, args);
    if (op == ">=")
      return tm.mkTerm(Kind::GEQ, args);
    if (op == "to_real")
      return tm.mkTerm(Kind::TO_REAL, args);
    if (op == "to_int")
      return tm.mkTerm(Kind::TO_INTEGER, args);
    if (op == "is_int")
      return tm.mkTerm(Kind::IS_INTEGER, args);

    // Bit-vectors
    if (op == "concat")
      return tm.mkTerm(Kind::BITVECTOR_CONCAT, args);
    if (op == "bvnot")
      return tm.mkTerm(Kind::BITVECTOR_NOT, args);
    if (op == "bvneg")
      return tm.mkTerm(Kind::BITVECTOR_NEG, args);
    if (op == "bvand")
      return tm.mkTerm(Kind::BITVECTOR_AND, args);
    if (op == "bvor")
      return tm.mkTerm(Kind::BITVECTOR_OR, args);
    if (op == "bvxor")
      return tm.mkTerm(Kind::BITVECTOR_XOR, args);
    if (op == "bvnand")
      return tm.mkTerm(Kind::BITVECTOR_NAND, args);
    if (op == "bvnor")
      return tm.mkTerm(Kind::BITVECTOR_NOR, args);
    if (op == "bvxnor")
      return tm.mkTerm(Kind::BITVECTOR_XNOR, args);
    if (op == "bvadd")
      return tm.mkTerm(Kind::BITVECTOR_ADD, args);
    if (op == "bvsub")
      return tm.mkTerm(Kind::BITVECTOR_SUB, args);
    if (op == "bvmul")
      return tm.mkTerm(Kind::BITVECTOR_MULT, args);
    if (op == "bvudiv")
      return tm.mkTerm(Kind::BITVECTOR_UDIV, args);
    if (op == "bvurem")
      return tm.mkTerm(Kind::BITVECTOR_UREM, args);
    if (op == "bvsdiv")
      return tm.mkTerm(Kind::BITVECTOR_SDIV, args);
    if (op == "bvsrem")
      return tm.mkTerm(Kind::BITVECTOR_SREM, args);
    if (op == "bvsmod")
      return tm.mkTerm(Kind::BITVECTOR_SMOD, args);
    if (op == "bvshl")
      return tm.mkTerm(Kind::BITVECTOR_SHL, args);
    if (op == "bvlshr")
      return tm.mkTerm(Kind::BITVECTOR_LSHR, args);
    if (op == "bvashr")
      return tm.mkTerm(Kind::BITVECTOR_ASHR, args);
    if (op == "bvult")
      return tm.mkTerm(Kind::BITVECTOR_ULT, args);
    if (op == "bvule")
      return tm.mkTerm(Kind::BITVECTOR_ULE, args);
    if (op == "bvugt")
      return tm.mkTerm(Kind::BITVECTOR_UGT, args);
    if (op == "bvuge")
      return tm.mkTerm(Kind::BITVECTOR_UGE, args);
    if (op == "bvslt")
      return tm.mkTerm(Kind::BITVECTOR_SLT, args);
    if (op == "bvsle")
      return tm.mkTerm(Kind::BITVECTOR_SLE, args);
    if (op == "bvsgt")
      return tm.mkTerm(Kind::BITVECTOR_SGT, args);
    if (op == "bvsge")
      return tm.mkTerm(Kind::BITVECTOR_SGE, args);
    if (op == "bvcomp")
      return tm.mkTerm(Kind::BITVECTOR_COMP, args);
    if (op == "bv2int" || op == "ubv_to_int" || op == "bv2nat")
      return tm.mkTerm(Kind::BITVECTOR_UBV_TO_INT, args);

    // Arrays / Sets
    if (op == "select")
      return tm.mkTerm(Kind::SELECT, args);
    if (op == "store")
      return tm.mkTerm(Kind::STORE, args);
    if (op == "set.singleton")
      return tm.mkTerm(Kind::SET_SINGLETON, args);
    if (op == "set.union")
      return tm.mkTerm(Kind::SET_UNION, args);
    if (op == "set.inter")
      return tm.mkTerm(Kind::SET_INTER, args);
    if (op == "set.minus")
      return tm.mkTerm(Kind::SET_MINUS, args);
    if (op == "set.complement")
      return tm.mkTerm(Kind::SET_COMPLEMENT, args);
    if (op == "set.member")
      return tm.mkTerm(Kind::SET_MEMBER, args);
    if (op == "set.subset")
      return tm.mkTerm(Kind::SET_SUBSET, args);

    throw SepException("Unknown operator: " + op);
  }

  DatatypeDecl parseDatatypeDecl(const std::string &dtName, const SExpr &body,
                                 const std::unordered_set<std::string> &groupNames) {
    if (!body.isList())
      throw SepException("Malformed datatype declaration for " + dtName);
    DatatypeDecl decl;
    decl.name = dtName;
    for (const auto &csexpr : body.list) {
      if (!csexpr.isList() || csexpr.list.empty() || !csexpr.list[0].isAtom())
        throw SepException("Malformed datatype constructor");
      DatatypeConstructorDecl ctor;
      ctor.name = csexpr.list[0].text;
      for (size_t i = 1; i < csexpr.list.size(); ++i) {
        const SExpr &ssexpr = csexpr.list[i];
        if (!ssexpr.isList() || ssexpr.list.size() != 2 ||
            !ssexpr.list[0].isAtom())
          throw SepException("Malformed datatype selector");
        DatatypeSelectorDecl sel;
        sel.name = ssexpr.list[0].text;
        if (ssexpr.list[1].isAtom() && groupNames.count(ssexpr.list[1].text))
          sel.sortName = ssexpr.list[1].text;
        else
          sel.sort = parseSort(ssexpr.list[1]);
        ctor.selectors.push_back(std::move(sel));
      }
      decl.constructors.push_back(std::move(ctor));
    }
    return decl;
  }

  void registerDatatypes(const std::vector<std::string> &names,
                         const std::vector<SExpr> &bodies) {
    std::unordered_set<std::string> groupNames(names.begin(), names.end());
    std::vector<DatatypeDecl> decls;
    decls.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i)
      decls.push_back(parseDatatypeDecl(names[i], bodies[i], groupNames));
    std::vector<Sort> created = tm.mkDatatypeSorts(decls);
    for (size_t i = 0; i < names.size(); ++i) {
      sorts[names[i]] = created[i];
      const DatatypeDecl &resolved = created[i].getDatatypeDecl();
      for (const auto &c : resolved.constructors) {
        std::vector<Sort> argSorts;
        for (const auto &sel : c.selectors) {
          argSorts.push_back(sel.sort);
          dtOps[sel.name] = {DtOpInfo::Role::SELECTOR, created[i], sel.name,
                             {created[i]}, sel.sort};
        }
        dtOps[c.name] = {DtOpInfo::Role::CONSTRUCTOR, created[i], c.name,
                         std::move(argSorts), created[i]};
      }
    }
  }

  void execCommand(const SExpr &cmd, bool &shouldExit) {
    if (!cmd.isList() || cmd.list.empty() || !cmd.list[0].isAtom())
      throw SepException("Malformed SMT-LIB2 command");

    const std::string &cname = cmd.list[0].text;

    if (cname == "set-logic") {
      if (cmd.list.size() != 2 || !cmd.list[1].isAtom())
        throw SepException("Malformed set-logic");
      solver.setLogic(cmd.list[1].text);
    } else if (cname == "set-info") {
      // Informational metadata
    } else if (cname == "set-option") {
      if (cmd.list.size() != 3 || !cmd.list[1].isAtom())
        throw SepException("Malformed set-option");
      std::string val =
          cmd.list[2].isAtom() ? cmd.list[2].text : cmd.list[2].text;
      solver.setOption(cmd.list[1].text, val);
    } else if (cname == "declare-sort") {
      if (cmd.list.size() != 3 || !cmd.list[1].isAtom())
        throw SepException("Malformed declare-sort");
      sorts[cmd.list[1].text] = tm.mkUninterpretedSort(cmd.list[1].text);
    } else if (cname == "define-sort") {
      if (cmd.list.size() != 4 || !cmd.list[1].isAtom() ||
          !cmd.list[2].isList())
        throw SepException("Malformed define-sort");
      SortMacro sm;
      for (const auto &p : cmd.list[2].list) {
        if (!p.isAtom())
          throw SepException("Malformed define-sort parameter");
        sm.params.push_back(p.text);
      }
      sm.body = cmd.list[3];
      if (sm.params.empty())
        sorts[cmd.list[1].text] = parseSort(sm.body);
      else
        sortMacros[cmd.list[1].text] = std::move(sm);
    } else if (cname == "declare-datatype") {
      if (cmd.list.size() != 3 || !cmd.list[1].isAtom())
        throw SepException("Malformed declare-datatype");
      registerDatatypes({cmd.list[1].text}, {cmd.list[2]});
    } else if (cname == "declare-datatypes") {
      if (cmd.list.size() != 3 || !cmd.list[1].isList() ||
          !cmd.list[2].isList())
        throw SepException("Malformed declare-datatypes");
      std::vector<std::string> names;
      for (const auto &sd : cmd.list[1].list) {
        if (!sd.isList() || sd.list.empty() || !sd.list[0].isAtom())
          throw SepException("Malformed sort-dec in declare-datatypes");
        names.push_back(sd.list[0].text);
      }
      if (names.size() != cmd.list[2].list.size())
        throw SepException("declare-datatypes count mismatch");
      registerDatatypes(names, cmd.list[2].list);
    } else if (cname == "declare-heap") {
      if (cmd.list.size() != 2 || !cmd.list[1].isList() ||
          cmd.list[1].list.size() != 2)
        throw SepException("Malformed declare-heap");
      Sort locS = parseSort(cmd.list[1].list[0]);
      Sort dataS = parseSort(cmd.list[1].list[1]);
      solver.declareSepHeap(locS, dataS);
    } else if (cname == "declare-const") {
      if (cmd.list.size() != 3 || !cmd.list[1].isAtom())
        throw SepException("Malformed declare-const");
      Sort s = parseSort(cmd.list[2]);
      Term c = tm.mkConst(s, cmd.list[1].text);
      globals[cmd.list[1].text] = c;
      declaredZeroArityConsts.push_back(c);
    } else if (cname == "declare-fun") {
      if (cmd.list.size() != 4 || !cmd.list[1].isAtom() ||
          !cmd.list[2].isList())
        throw SepException("Malformed declare-fun");
      std::vector<Sort> dom;
      for (const auto &ps : cmd.list[2].list)
        dom.push_back(parseSort(ps));
      Sort ret = parseSort(cmd.list[3]);
      if (dom.empty()) {
        Term c = tm.mkConst(ret, cmd.list[1].text);
        globals[cmd.list[1].text] = c;
        declaredZeroArityConsts.push_back(c);
      } else {
        Sort fs = tm.mkFunctionSort(dom, ret);
        globals[cmd.list[1].text] = tm.mkConst(fs, cmd.list[1].text);
      }
    } else if (cname == "define-fun") {
      if (cmd.list.size() != 5 || !cmd.list[1].isAtom() ||
          !cmd.list[2].isList())
        throw SepException("Malformed define-fun");
      FunMacro fm;
      std::unordered_map<std::string, Term> frame;
      for (const auto &param : cmd.list[2].list) {
        if (!param.isList() || param.list.size() != 2 ||
            !param.list[0].isAtom())
          throw SepException("Malformed parameter in define-fun");
        Sort ps = parseSort(param.list[1]);
        Term bv = tm.mkVar(ps, param.list[0].text);
        fm.params.push_back(bv);
        frame[param.list[0].text] = bv;
      }
      fm.retSort = parseSort(cmd.list[3]);
      scopes.push_back(std::move(frame));
      fm.body = parseTerm(cmd.list[4]);
      scopes.pop_back();
      funMacros[cmd.list[1].text] = std::move(fm);
    } else if (cname == "assert") {
      if (cmd.list.size() != 2)
        throw SepException("Malformed assert");
      solver.assertFormula(parseTerm(cmd.list[1]));
    } else if (cname == "check-sat") {
      if (cmd.list.size() != 1)
        throw SepException("Malformed check-sat");
      lastResult = solver.checkSat();
      out << lastResult.toString() << "\n";
    } else if (cname == "get-model") {
      if (cmd.list.size() != 1)
        throw SepException("Malformed get-model");
      out << "(\n";
      for (const auto &c : declaredZeroArityConsts) {
        Term val = solver.getValue(c);
        out << "(define-fun " << c.toString() << " () "
            << c.getSort().toString() << " " << val.toString() << ")\n";
      }
      out << ")\n";
      if (solver.hasSepHeap()) {
        out << "(heap\n"
            << solver.getValueSepHeap().toString() << "\n"
            << solver.getValueSepNil().toString() << "\n)\n";
      }
    } else if (cname == "get-value") {
      if (cmd.list.size() != 2 || !cmd.list[1].isList())
        throw SepException("Malformed get-value");
      out << "(";
      for (size_t i = 0; i < cmd.list[1].list.size(); ++i) {
        Term t = parseTerm(cmd.list[1].list[i]);
        Term v = solver.getValue(t);
        if (i > 0)
          out << " ";
        out << "(" << t.toString() << " " << v.toString() << ")";
      }
      out << ")\n";
    } else if (cname == "echo") {
      if (cmd.list.size() != 2)
        throw SepException("Malformed echo");
      out << cmd.list[1].text << "\n";
    } else if (cname == "push") {
      uint32_t n = 1;
      if (cmd.list.size() == 2 && cmd.list[1].isAtom())
        n = static_cast<uint32_t>(std::stoul(cmd.list[1].text));
      solver.push(n);
    } else if (cname == "pop") {
      uint32_t n = 1;
      if (cmd.list.size() == 2 && cmd.list[1].isAtom())
        n = static_cast<uint32_t>(std::stoul(cmd.list[1].text));
      solver.pop(n);
    } else if (cname == "reset-assertions") {
      solver.resetAssertions();
    } else if (cname == "reset") {
      solver.reset();
      resetTables();
    } else if (cname == "exit") {
      shouldExit = true;
    } else {
      throw SepException("Unsupported SMT-LIB2 command: " + cname);
    }
  }
};

Smt2Runner::Smt2Runner(TermManager &tm, Solver &solver, std::ostream &out,
                       std::ostream &err)
    : d_impl(std::make_unique<Impl>(tm, solver, out, err)) {}

Smt2Runner::~Smt2Runner() = default;

int Smt2Runner::runString(const std::string &script) {
  try {
    SExprParser parser(script);
    SExpr cmd;
    bool shouldExit = false;
    while (!shouldExit && parser.parseNext(cmd)) {
      d_impl->execCommand(cmd, shouldExit);
    }
    return 0;
  } catch (const SepException &e) {
    d_impl->err << "(error \"" << e.what() << "\n\")\n";
    return 1;
  } catch (const std::exception &e) {
    d_impl->err << "(error \"" << e.what() << "\n\")\n";
    return 1;
  }
}

int Smt2Runner::runFile(const std::string &filename) {
  std::ifstream in(filename);
  if (!in.is_open()) {
    d_impl->err << "(error \"Cannot open file: " << filename << "\")\n";
    return 1;
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return runString(ss.str());
}

const Result &Smt2Runner::lastResult() const { return d_impl->lastResult; }

} // namespace lotus::sep

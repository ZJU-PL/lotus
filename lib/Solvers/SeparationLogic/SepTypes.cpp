#include "Solvers/SeparationLogic/SepTypes.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace lotus::sep {

namespace {

bool isSimpleSmtSymbol(const std::string &s) {
  if (s.empty())
    return false;
  if (std::isdigit(static_cast<unsigned char>(s[0])))
    return false;
  for (unsigned char ch : s) {
    if (std::isalnum(ch))
      continue;
    switch (ch) {
    case '~':
    case '!':
    case '@':
    case '$':
    case '%':
    case '^':
    case '&':
    case '*':
    case '_':
    case '-':
    case '+':
    case '=':
    case '<':
    case '>':
    case '.':
    case '?':
    case '/':
      continue;
    default:
      return false;
    }
  }
  return true;
}

std::string quoteSmtSymbol(const std::string &s) {
  if (isSimpleSmtSymbol(s))
    return s;
  return "|" + s + "|";
}

std::string bvDecimalToBinary(const std::string &dec, uint32_t width) {
  // Parse decimal string via repeated division by 2 to support arbitrary widths.
  std::string num = dec;
  while (num.size() > 1 && num[0] == '0')
    num.erase(num.begin());
  if (num == "0")
    return std::string(width, '0');
  std::string bits;
  while (num != "0" && bits.size() < width) {
    int carry = 0;
    std::string next;
    for (char ch : num) {
      int cur = carry * 10 + (ch - '0');
      int q = cur / 2;
      carry = cur % 2;
      if (!next.empty() || q != 0)
        next.push_back(static_cast<char>('0' + q));
    }
    bits.push_back(carry ? '1' : '0');
    num = next.empty() ? "0" : next;
  }
  while (bits.size() < width)
    bits.push_back('0');
  std::reverse(bits.begin(), bits.end());
  return bits;
}

std::string bvHexToBinary(const std::string &hex, uint32_t width) {
  std::string bits;
  for (char c : hex) {
    int v = 0;
    if (c >= '0' && c <= '9')
      v = c - '0';
    else if (c >= 'a' && c <= 'f')
      v = 10 + (c - 'a');
    else if (c >= 'A' && c <= 'F')
      v = 10 + (c - 'A');
    else
      throw SepException("Invalid hex digit in bit-vector literal: " + hex);
    for (int b = 3; b >= 0; --b)
      bits.push_back(((v >> b) & 1) ? '1' : '0');
  }
  if (bits.size() < width)
    bits = std::string(width - bits.size(), '0') + bits;
  else if (bits.size() > width)
    bits = bits.substr(bits.size() - width);
  return bits;
}

std::string bvBinaryToBase(const std::string &bits, uint32_t base) {
  if (base == 2)
    return bits;
  if (base == 16) {
    std::string padded = bits;
    while (padded.size() % 4 != 0)
      padded.insert(padded.begin(), '0');
    std::string out;
    for (size_t i = 0; i < padded.size(); i += 4) {
      int v = ((padded[i] - '0') << 3) | ((padded[i + 1] - '0') << 2) |
              ((padded[i + 2] - '0') << 1) | (padded[i + 3] - '0');
      out.push_back(
          static_cast<char>(v < 10 ? ('0' + v) : ('a' + (v - 10))));
    }
    return out;
  }
  if (base == 10) {
    std::string dec = "0";
    for (char b : bits) {
      int carry = (b == '1') ? 1 : 0;
      for (auto it = dec.rbegin(); it != dec.rend(); ++it) {
        int v = (*it - '0') * 2 + carry;
        *it = static_cast<char>('0' + (v % 10));
        carry = v / 10;
      }
      if (carry)
        dec.insert(dec.begin(), static_cast<char>('0' + carry));
    }
    return dec;
  }
  throw SepException("Unsupported bit-vector base: " + std::to_string(base));
}

bool parseSignedInt64(const std::string &s, int64_t &out) {
  if (s.empty())
    return false;
  char *end = nullptr;
  long long v = std::strtoll(s.c_str(), &end, 10);
  if (end != s.c_str() + s.size())
    return false;
  out = static_cast<int64_t>(v);
  return true;
}

std::string kindToSmtName(Kind k) {
  switch (k) {
  case Kind::SEP_EMP:
    return "sep.emp";
  case Kind::SEP_NIL:
    return "sep.nil";
  case Kind::SEP_PTO:
    return "pto";
  case Kind::SEP_STAR:
    return "sep";
  case Kind::SEP_WAND:
    return "wand";
  case Kind::NOT:
    return "not";
  case Kind::AND:
    return "and";
  case Kind::OR:
    return "or";
  case Kind::IMPLIES:
    return "=>";
  case Kind::XOR:
    return "xor";
  case Kind::ITE:
    return "ite";
  case Kind::EQUAL:
    return "=";
  case Kind::DISTINCT:
    return "distinct";
  case Kind::ADD:
    return "+";
  case Kind::SUB:
  case Kind::NEG:
    return "-";
  case Kind::MULT:
    return "*";
  case Kind::INTS_DIVISION:
    return "div";
  case Kind::INTS_MODULUS:
    return "mod";
  case Kind::DIVISION:
    return "/";
  case Kind::ABS:
    return "abs";
  case Kind::LT:
    return "<";
  case Kind::LEQ:
    return "<=";
  case Kind::GT:
    return ">";
  case Kind::GEQ:
    return ">=";
  case Kind::TO_REAL:
    return "to_real";
  case Kind::TO_INTEGER:
    return "to_int";
  case Kind::IS_INTEGER:
    return "is_int";
  case Kind::BITVECTOR_CONCAT:
    return "concat";
  case Kind::BITVECTOR_EXTRACT:
    return "extract";
  case Kind::BITVECTOR_SIGN_EXTEND:
    return "sign_extend";
  case Kind::BITVECTOR_ZERO_EXTEND:
    return "zero_extend";
  case Kind::BITVECTOR_REPEAT:
    return "repeat";
  case Kind::BITVECTOR_ROTATE_LEFT:
    return "rotate_left";
  case Kind::BITVECTOR_ROTATE_RIGHT:
    return "rotate_right";
  case Kind::BITVECTOR_NOT:
    return "bvnot";
  case Kind::BITVECTOR_NEG:
    return "bvneg";
  case Kind::BITVECTOR_AND:
    return "bvand";
  case Kind::BITVECTOR_OR:
    return "bvor";
  case Kind::BITVECTOR_XOR:
    return "bvxor";
  case Kind::BITVECTOR_NAND:
    return "bvnand";
  case Kind::BITVECTOR_NOR:
    return "bvnor";
  case Kind::BITVECTOR_XNOR:
    return "bvxnor";
  case Kind::BITVECTOR_ADD:
    return "bvadd";
  case Kind::BITVECTOR_SUB:
    return "bvsub";
  case Kind::BITVECTOR_MULT:
    return "bvmul";
  case Kind::BITVECTOR_UDIV:
    return "bvudiv";
  case Kind::BITVECTOR_UREM:
    return "bvurem";
  case Kind::BITVECTOR_SDIV:
    return "bvsdiv";
  case Kind::BITVECTOR_SREM:
    return "bvsrem";
  case Kind::BITVECTOR_SMOD:
    return "bvsmod";
  case Kind::BITVECTOR_SHL:
    return "bvshl";
  case Kind::BITVECTOR_LSHR:
    return "bvlshr";
  case Kind::BITVECTOR_ASHR:
    return "bvashr";
  case Kind::BITVECTOR_ULT:
    return "bvult";
  case Kind::BITVECTOR_ULE:
    return "bvule";
  case Kind::BITVECTOR_UGT:
    return "bvugt";
  case Kind::BITVECTOR_UGE:
    return "bvuge";
  case Kind::BITVECTOR_SLT:
    return "bvslt";
  case Kind::BITVECTOR_SLE:
    return "bvsle";
  case Kind::BITVECTOR_SGT:
    return "bvsgt";
  case Kind::BITVECTOR_SGE:
    return "bvsge";
  case Kind::BITVECTOR_COMP:
    return "bvcomp";
  case Kind::BITVECTOR_UBV_TO_INT:
    return "bv2int";
  case Kind::INT_TO_BITVECTOR:
    return "int2bv";
  case Kind::SELECT:
    return "select";
  case Kind::STORE:
    return "store";
  case Kind::SET_EMPTY:
    return "set.empty";
  case Kind::SET_SINGLETON:
    return "set.singleton";
  case Kind::SET_UNION:
    return "set.union";
  case Kind::SET_INTER:
    return "set.inter";
  case Kind::SET_MINUS:
    return "set.minus";
  case Kind::SET_COMPLEMENT:
    return "set.complement";
  case Kind::SET_MEMBER:
    return "set.member";
  case Kind::SET_SUBSET:
    return "set.subset";
  case Kind::FORALL:
    return "forall";
  case Kind::EXISTS:
    return "exists";
  default:
    return "";
  }
}

bool isIndexedKind(Kind k) {
  switch (k) {
  case Kind::BITVECTOR_EXTRACT:
  case Kind::BITVECTOR_SIGN_EXTEND:
  case Kind::BITVECTOR_ZERO_EXTEND:
  case Kind::BITVECTOR_REPEAT:
  case Kind::BITVECTOR_ROTATE_LEFT:
  case Kind::BITVECTOR_ROTATE_RIGHT:
  case Kind::INT_TO_BITVECTOR:
    return true;
  default:
    return false;
  }
}

} // namespace

struct SortImpl {
  uint64_t id = 0;
  SortKind kind = SortKind::NULL_SORT;
  uint32_t bvSize = 0;
  std::string name;
  std::vector<Sort> children; // array: [idx, elem], set: [elem], fn: [dom..., codom]
  DatatypeDecl dtDecl;
};

struct TermImpl {
  uint64_t id = 0;
  Kind kind = Kind::NULL_TERM;
  Sort sort;
  bool boolVal = false;
  std::string textVal; // symbol, integer/real decimal, bv binary, or opName
  uint32_t bvSize = 0;
  std::vector<uint32_t> indices;
  std::vector<Term> children;
};

// ---------------------------------------------------------------------------
// Sort
// ---------------------------------------------------------------------------

uint64_t Sort::getId() const { return d_impl ? d_impl->id : 0; }

SortKind Sort::getKind() const {
  return d_impl ? d_impl->kind : SortKind::NULL_SORT;
}

uint32_t Sort::getBitVectorSize() const {
  if (!isBitVector())
    throw SepException("Sort is not a bit-vector sort");
  return d_impl->bvSize;
}

std::string Sort::getName() const {
  if (!d_impl)
    throw SepException("Null sort has no name");
  return d_impl->name;
}

Sort Sort::getArrayIndexSort() const {
  if (!isArray())
    throw SepException("Sort is not an array sort");
  return d_impl->children[0];
}

Sort Sort::getArrayElementSort() const {
  if (!isArray())
    throw SepException("Sort is not an array sort");
  return d_impl->children[1];
}

Sort Sort::getSetElementSort() const {
  if (!isSet())
    throw SepException("Sort is not a set sort");
  return d_impl->children[0];
}

std::vector<Sort> Sort::getFunctionDomainSorts() const {
  if (!isFunction())
    throw SepException("Sort is not a function sort");
  return std::vector<Sort>(d_impl->children.begin(),
                           d_impl->children.end() - 1);
}

Sort Sort::getFunctionCodomainSort() const {
  if (!isFunction())
    throw SepException("Sort is not a function sort");
  return d_impl->children.back();
}

const DatatypeDecl &Sort::getDatatypeDecl() const {
  if (!isDatatype())
    throw SepException("Sort is not a datatype sort");
  return d_impl->dtDecl;
}

std::string Sort::toString() const {
  if (!d_impl)
    return "null";
  switch (d_impl->kind) {
  case SortKind::NULL_SORT:
    return "null";
  case SortKind::BOOL:
    return "Bool";
  case SortKind::INT:
    return "Int";
  case SortKind::REAL:
    return "Real";
  case SortKind::BITVECTOR:
    return "(_ BitVec " + std::to_string(d_impl->bvSize) + ")";
  case SortKind::UNINTERPRETED:
  case SortKind::DATATYPE:
    return quoteSmtSymbol(d_impl->name);
  case SortKind::ARRAY:
    return "(Array " + d_impl->children[0].toString() + " " +
           d_impl->children[1].toString() + ")";
  case SortKind::SET:
    return "(Set " + d_impl->children[0].toString() + ")";
  case SortKind::FUNCTION: {
    std::ostringstream oss;
    oss << "(->";
    for (const auto &c : d_impl->children)
      oss << " " << c.toString();
    oss << ")";
    return oss.str();
  }
  }
  return "null";
}

bool Sort::operator==(const Sort &other) const {
  return d_impl == other.d_impl;
}

bool Sort::operator<(const Sort &other) const {
  uint64_t a = d_impl ? d_impl->id : 0;
  uint64_t b = other.d_impl ? other.d_impl->id : 0;
  return a < b;
}

std::ostream &operator<<(std::ostream &os, const Sort &s) {
  return os << s.toString();
}

// ---------------------------------------------------------------------------
// Term
// ---------------------------------------------------------------------------

uint64_t Term::getId() const { return d_impl ? d_impl->id : 0; }

Kind Term::getKind() const {
  return d_impl ? d_impl->kind : Kind::NULL_TERM;
}

Sort Term::getSort() const {
  return d_impl ? d_impl->sort : Sort();
}

size_t Term::getNumChildren() const {
  return d_impl ? d_impl->children.size() : 0;
}

Term Term::operator[](size_t index) const {
  if (!d_impl || index >= d_impl->children.size())
    throw SepException("Term child index out of bounds");
  return d_impl->children[index];
}

std::vector<Term>::const_iterator Term::begin() const {
  static const std::vector<Term> empty;
  return d_impl ? d_impl->children.begin() : empty.begin();
}

std::vector<Term>::const_iterator Term::end() const {
  static const std::vector<Term> empty;
  return d_impl ? d_impl->children.end() : empty.end();
}

bool Term::isBooleanValue() const {
  return getKind() == Kind::CONST_BOOLEAN;
}

bool Term::getBooleanValue() const {
  if (!isBooleanValue())
    throw SepException("Term is not a Boolean value");
  return d_impl->boolVal;
}

bool Term::isIntegerValue() const {
  return getKind() == Kind::CONST_INTEGER;
}

std::string Term::getIntegerValue() const {
  if (!isIntegerValue())
    throw SepException("Term is not an integer value");
  return d_impl->textVal;
}

int64_t Term::getInt64Value() const {
  if (!isIntegerValue())
    throw SepException("Term is not an integer value");
  int64_t v = 0;
  if (!parseSignedInt64(d_impl->textVal, v))
    throw SepException("Integer value does not fit in int64_t: " +
                       d_impl->textVal);
  return v;
}

bool Term::isRealValue() const { return getKind() == Kind::CONST_RATIONAL; }

std::string Term::getRealValue() const {
  if (!isRealValue())
    throw SepException("Term is not a real value");
  return d_impl->textVal;
}

bool Term::isBitVectorValue() const {
  return getKind() == Kind::CONST_BITVECTOR;
}

uint32_t Term::getBitVectorSize() const {
  if (isBitVectorValue())
    return d_impl->bvSize;
  if (!getSort().isNull() && getSort().isBitVector())
    return getSort().getBitVectorSize();
  throw SepException("Term does not have bit-vector sort");
}

std::string Term::getBitVectorValue(uint32_t base) const {
  if (!isBitVectorValue())
    throw SepException("Term is not a bit-vector value");
  return bvBinaryToBase(d_impl->textVal, base);
}

uint64_t Term::getUInt64Value() const {
  if (!isBitVectorValue())
    throw SepException("Term is not a bit-vector value");
  if (d_impl->bvSize > 64)
    throw SepException("Bit-vector value exceeds 64 bits");
  uint64_t v = 0;
  for (char b : d_impl->textVal)
    v = (v << 1) | (b == '1' ? 1ULL : 0ULL);
  return v;
}

std::string Term::getSymbol() const {
  if (!d_impl || (d_impl->kind != Kind::CONSTANT &&
                  d_impl->kind != Kind::VARIABLE &&
                  d_impl->kind != Kind::BOUND_VARIABLE)) {
    throw SepException("Term has no symbol");
  }
  return d_impl->textVal;
}

const std::vector<uint32_t> &Term::getIndices() const {
  static const std::vector<uint32_t> empty;
  return d_impl ? d_impl->indices : empty;
}

std::string Term::getOpName() const {
  return d_impl ? d_impl->textVal : "";
}

std::string Term::toString() const {
  if (!d_impl)
    return "null";
  const Kind k = d_impl->kind;
  switch (k) {
  case Kind::NULL_TERM:
    return "null";
  case Kind::CONSTANT:
  case Kind::VARIABLE:
  case Kind::BOUND_VARIABLE:
    return quoteSmtSymbol(d_impl->textVal);
  case Kind::CONST_BOOLEAN:
    return d_impl->boolVal ? "true" : "false";
  case Kind::CONST_INTEGER:
    if (!d_impl->textVal.empty() && d_impl->textVal[0] == '-')
      return "(- " + d_impl->textVal.substr(1) + ")";
    return d_impl->textVal;
  case Kind::CONST_RATIONAL: {
    auto ensureDec = [](const std::string &v) {
      return (v.find('.') == std::string::npos) ? (v + ".0") : v;
    };
    auto slash = d_impl->textVal.find('/');
    if (slash == std::string::npos) {
      if (!d_impl->textVal.empty() && d_impl->textVal[0] == '-')
        return "(- " + ensureDec(d_impl->textVal.substr(1)) + ")";
      return ensureDec(d_impl->textVal);
    }
    std::string num = d_impl->textVal.substr(0, slash);
    std::string den = d_impl->textVal.substr(slash + 1);
    bool neg = !num.empty() && num[0] == '-';
    if (neg)
      num = num.substr(1);
    std::string res = "(/ " + ensureDec(num) + " " + ensureDec(den) + ")";
    return neg ? "(- " + res + ")" : res;
  }
  case Kind::CONST_BITVECTOR:
    return "#b" + d_impl->textVal;
  case Kind::SEP_EMP:
    return "sep.emp";
  case Kind::SEP_NIL:
    return "(as sep.nil " + d_impl->sort.toString() + ")";
  case Kind::SET_EMPTY:
    return "(as set.empty " + d_impl->sort.toString() + ")";
  case Kind::CONST_ARRAY:
    return "((as const " + d_impl->sort.toString() + ") " +
           d_impl->children[0].toString() + ")";
  case Kind::VARIABLE_LIST: {
    std::ostringstream oss;
    oss << "(";
    for (size_t i = 0; i < d_impl->children.size(); ++i) {
      if (i > 0)
        oss << " ";
      const Term &v = d_impl->children[i];
      oss << "(" << v.toString() << " " << v.getSort().toString() << ")";
    }
    oss << ")";
    return oss.str();
  }
  case Kind::APPLY_UF: {
    std::ostringstream oss;
    oss << "(" << d_impl->children[0].toString();
    for (size_t i = 1; i < d_impl->children.size(); ++i)
      oss << " " << d_impl->children[i].toString();
    oss << ")";
    return oss.str();
  }
  case Kind::APPLY_CONSTRUCTOR:
  case Kind::APPLY_SELECTOR: {
    if (d_impl->children.empty())
      return quoteSmtSymbol(d_impl->textVal);
    std::ostringstream oss;
    oss << "(" << quoteSmtSymbol(d_impl->textVal);
    for (const auto &c : d_impl->children)
      oss << " " << c.toString();
    oss << ")";
    return oss.str();
  }
  case Kind::APPLY_TESTER:
    return "((_ is " + quoteSmtSymbol(d_impl->textVal) + ") " +
           d_impl->children[0].toString() + ")";
  default: {
    std::ostringstream oss;
    oss << "(";
    if (isIndexedKind(k)) {
      oss << "(_ " << kindToSmtName(k);
      for (uint32_t idx : d_impl->indices)
        oss << " " << idx;
      oss << ")";
    } else {
      oss << kindToSmtName(k);
    }
    for (const auto &c : d_impl->children)
      oss << " " << c.toString();
    oss << ")";
    return oss.str();
  }
  }
}

bool Term::operator==(const Term &other) const {
  return d_impl == other.d_impl;
}

bool Term::operator<(const Term &other) const {
  return getId() < other.getId();
}

std::ostream &operator<<(std::ostream &os, const Term &t) {
  return os << t.toString();
}

// ---------------------------------------------------------------------------
// Result
// ---------------------------------------------------------------------------

std::string Result::toString() const {
  switch (d_status) {
  case SAT:
    return "sat";
  case UNSAT:
    return "unsat";
  case UNKNOWN:
    return "unknown";
  case NONE:
    return "none";
  }
  return "none";
}

std::ostream &operator<<(std::ostream &os, const Result &r) {
  return os << r.toString();
}

// ---------------------------------------------------------------------------
// TermManager
// ---------------------------------------------------------------------------

struct TermManager::Impl {
  uint64_t nextSortId = 1;
  uint64_t nextTermId = 1;
  uint64_t nextAnonSymId = 0;

  Sort boolSort;
  Sort intSort;
  Sort realSort;
  std::unordered_map<uint32_t, Sort> bvSorts;
  std::unordered_map<std::string, Sort> uninterpSorts;
  std::map<std::pair<uint64_t, uint64_t>, Sort> arraySorts;
  std::unordered_map<uint64_t, Sort> setSorts;
  std::map<std::vector<uint64_t>, Sort> fnSorts;

  Term trueTerm;
  Term falseTerm;
  Term sepEmpTerm;

  struct TermKey {
    Kind kind;
    uint64_t sortId;
    bool boolVal;
    std::string textVal;
    uint32_t bvSize;
    std::vector<uint32_t> indices;
    std::vector<uint64_t> childIds;

    bool operator<(const TermKey &o) const {
      if (kind != o.kind)
        return kind < o.kind;
      if (sortId != o.sortId)
        return sortId < o.sortId;
      if (boolVal != o.boolVal)
        return boolVal < o.boolVal;
      if (bvSize != o.bvSize)
        return bvSize < o.bvSize;
      if (textVal != o.textVal)
        return textVal < o.textVal;
      if (indices != o.indices)
        return indices < o.indices;
      return childIds < o.childIds;
    }
  };

  std::map<TermKey, std::shared_ptr<const TermImpl>> termCache;
  // Named symbols are NOT deduplicated across calls to mkConst unless same
  // explicitly if fresh symbol requested; mkConst/mkVar each produce distinct
  // symbols when symbol is empty, or hash-consed? Wait: in cvc5, calling
  // mkConst(Int, "x") twice creates TWO distinct constants with the same print
  // name! We follow cvc5 semantics for mkConst/mkVar unless identical handle is
  // reused.
  std::unordered_map<TermImpl *, Term> rewriteCache;
};

TermManager::TermManager() : d_impl(std::make_unique<Impl>()) {
  auto mkBuiltinSort = [&](SortKind k, const std::string &name) {
    auto s = std::make_shared<SortImpl>();
    s->id = d_impl->nextSortId++;
    s->kind = k;
    s->name = name;
    return Sort(s);
  };
  d_impl->boolSort = mkBuiltinSort(SortKind::BOOL, "Bool");
  d_impl->intSort = mkBuiltinSort(SortKind::INT, "Int");
  d_impl->realSort = mkBuiltinSort(SortKind::REAL, "Real");

  d_impl->trueTerm = mkBoolean(true);
  d_impl->falseTerm = mkBoolean(false);
  auto emp = std::make_shared<TermImpl>();
  emp->kind = Kind::SEP_EMP;
  emp->sort = d_impl->boolSort;
  d_impl->sepEmpTerm = intern(emp);
}

TermManager::~TermManager() = default;

Sort TermManager::internSort(std::shared_ptr<const SortImpl> node) {
  auto mutableNode = std::const_pointer_cast<SortImpl>(node);
  mutableNode->id = d_impl->nextSortId++;
  return Sort(mutableNode);
}

Term TermManager::intern(std::shared_ptr<const TermImpl> node) {
  Impl::TermKey key;
  key.kind = node->kind;
  key.sortId = node->sort.impl() ? node->sort.impl()->id : 0;
  key.boolVal = node->boolVal;
  key.textVal = node->textVal;
  key.bvSize = node->bvSize;
  key.indices = node->indices;
  key.childIds.reserve(node->children.size());
  for (const auto &c : node->children)
    key.childIds.push_back(c.getId());

  auto it = d_impl->termCache.find(key);
  if (it != d_impl->termCache.end())
    return Term(it->second);

  auto mutableNode = std::const_pointer_cast<TermImpl>(node);
  mutableNode->id = d_impl->nextTermId++;
  d_impl->termCache.emplace(std::move(key), mutableNode);
  return Term(mutableNode);
}

Sort TermManager::getBooleanSort() { return d_impl->boolSort; }
Sort TermManager::getIntegerSort() { return d_impl->intSort; }
Sort TermManager::getRealSort() { return d_impl->realSort; }

Sort TermManager::mkBitVectorSort(uint32_t size) {
  if (size == 0)
    throw SepException("Bit-vector sort width must be > 0");
  auto it = d_impl->bvSorts.find(size);
  if (it != d_impl->bvSorts.end())
    return it->second;
  auto s = std::make_shared<SortImpl>();
  s->kind = SortKind::BITVECTOR;
  s->bvSize = size;
  Sort res = internSort(s);
  d_impl->bvSorts[size] = res;
  return res;
}

Sort TermManager::mkUninterpretedSort(const std::string &name) {
  std::string actual =
      name.empty() ? ("__U" + std::to_string(d_impl->nextAnonSymId++)) : name;
  // In cvc5, mkUninterpretedSort("U") creates a distinct sort per call unless
  // looked up by parser symbol table. Wait: if two calls share a name in C++?
  // Wait: in cvc5 API, each mkUninterpretedSort creates a fresh sort object;
  // parser stores the name->Sort map. Follow cvc5 behavior!
  auto s = std::make_shared<SortImpl>();
  s->kind = SortKind::UNINTERPRETED;
  s->name = actual;
  return internSort(s);
}

Sort TermManager::mkArraySort(const Sort &indexSort, const Sort &elemSort) {
  if (indexSort.isNull() || elemSort.isNull())
    throw SepException("Null sort in mkArraySort");
  auto key = std::make_pair(indexSort.impl()->id, elemSort.impl()->id);
  auto it = d_impl->arraySorts.find(key);
  if (it != d_impl->arraySorts.end())
    return it->second;
  auto s = std::make_shared<SortImpl>();
  s->kind = SortKind::ARRAY;
  s->children = {indexSort, elemSort};
  Sort res = internSort(s);
  d_impl->arraySorts[key] = res;
  return res;
}

Sort TermManager::mkSetSort(const Sort &elemSort) {
  if (elemSort.isNull())
    throw SepException("Null sort in mkSetSort");
  uint64_t eid = elemSort.impl()->id;
  auto it = d_impl->setSorts.find(eid);
  if (it != d_impl->setSorts.end())
    return it->second;
  auto s = std::make_shared<SortImpl>();
  s->kind = SortKind::SET;
  s->children = {elemSort};
  Sort res = internSort(s);
  d_impl->setSorts[eid] = res;
  return res;
}

Sort TermManager::mkFunctionSort(const std::vector<Sort> &sorts,
                                 const Sort &codomain) {
  if (sorts.empty())
    return codomain;
  if (codomain.isNull())
    throw SepException("Null codomain sort in mkFunctionSort");
  std::vector<uint64_t> key;
  key.reserve(sorts.size() + 1);
  std::vector<Sort> children;
  children.reserve(sorts.size() + 1);
  for (const auto &s : sorts) {
    if (s.isNull())
      throw SepException("Null domain sort in mkFunctionSort");
    key.push_back(s.impl()->id);
    children.push_back(s);
  }
  key.push_back(codomain.impl()->id);
  children.push_back(codomain);
  auto it = d_impl->fnSorts.find(key);
  if (it != d_impl->fnSorts.end())
    return it->second;
  auto s = std::make_shared<SortImpl>();
  s->kind = SortKind::FUNCTION;
  s->children = std::move(children);
  Sort res = internSort(s);
  d_impl->fnSorts[key] = res;
  return res;
}

Sort TermManager::mkDatatypeSort(const DatatypeDecl &decl) {
  auto res = mkDatatypeSorts({decl});
  return res.at(0);
}

std::vector<Sort>
TermManager::mkDatatypeSorts(const std::vector<DatatypeDecl> &decls) {
  if (decls.empty())
    throw SepException("mkDatatypeSorts requires at least one datatype");
  std::vector<std::shared_ptr<SortImpl>> impls;
  std::unordered_map<std::string, Sort> nameToSort;
  for (const auto &d : decls) {
    auto s = std::make_shared<SortImpl>();
    s->id = d_impl->nextSortId++;
    s->kind = SortKind::DATATYPE;
    s->name = d.name;
    s->dtDecl = d;
    Sort sortHandle(s);
    if (nameToSort.count(d.name))
      throw SepException("Duplicate datatype name: " + d.name);
    nameToSort[d.name] = sortHandle;
    impls.push_back(std::move(s));
  }
  for (auto &s : impls) {
    for (auto &ctor : s->dtDecl.constructors) {
      for (auto &sel : ctor.selectors) {
        if (sel.sort.isNull()) {
          if (!sel.sortName.empty()) {
            auto it = nameToSort.find(sel.sortName);
            if (it == nameToSort.end())
              throw SepException("Unknown sort in datatype selector: " +
                                 sel.sortName);
            sel.sort = it->second;
          } else {
            throw SepException("Datatype selector '" + sel.name +
                               "' has null sort");
          }
        }
      }
    }
  }
  std::vector<Sort> result;
  result.reserve(impls.size());
  for (const auto &s : impls)
    result.emplace_back(s);
  return result;
}

Term TermManager::mkTrue() { return d_impl->trueTerm; }
Term TermManager::mkFalse() { return d_impl->falseTerm; }

Term TermManager::mkBoolean(bool val) {
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::CONST_BOOLEAN;
  t->sort = d_impl->boolSort;
  t->boolVal = val;
  return intern(t);
}

Term TermManager::mkInteger(int64_t val) {
  return mkInteger(std::to_string(val));
}

Term TermManager::mkInteger(const std::string &val) {
  if (val.empty())
    throw SepException("Empty integer string");
  size_t pos = (val[0] == '-') ? 1 : 0;
  if (pos >= val.size())
    throw SepException("Invalid integer string: " + val);
  for (size_t i = pos; i < val.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(val[i])))
      throw SepException("Invalid integer string: " + val);
  }
  std::string norm = val;
  bool neg = (norm[0] == '-');
  std::string digits = neg ? norm.substr(1) : norm;
  while (digits.size() > 1 && digits[0] == '0')
    digits.erase(digits.begin());
  if (digits == "0")
    neg = false;
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::CONST_INTEGER;
  t->sort = d_impl->intSort;
  t->textVal = neg ? ("-" + digits) : digits;
  return intern(t);
}

Term TermManager::mkReal(const std::string &val) {
  if (val.empty())
    throw SepException("Empty real string");
  // Normalize decimal like "1.5" to rational "15/10" or keep canonical string
  std::string s = val;
  auto dot = s.find('.');
  if (dot != std::string::npos) {
    bool neg = (s[0] == '-');
    std::string intPart = neg ? s.substr(1, dot - 1) : s.substr(0, dot);
    std::string fracPart = s.substr(dot + 1);
    if (intPart.empty() || fracPart.empty())
      throw SepException("Invalid real decimal: " + val);
    std::string num = intPart + fracPart;
    while (num.size() > 1 && num[0] == '0')
      num.erase(num.begin());
    std::string den = "1" + std::string(fracPart.size(), '0');
    if (num == "0")
      s = "0";
    else
      s = (neg ? "-" : "") + num + "/" + den;
  }
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::CONST_RATIONAL;
  t->sort = d_impl->realSort;
  t->textVal = s;
  return intern(t);
}

Term TermManager::mkReal(int64_t num, int64_t den) {
  if (den == 0)
    throw SepException("Division by zero in mkReal");
  if (den < 0) {
    num = -num;
    den = -den;
  }
  if (den == 1)
    return mkReal(std::to_string(num));
  return mkReal(std::to_string(num) + "/" + std::to_string(den));
}

Term TermManager::mkBitVector(uint32_t size, uint64_t val) {
  if (size == 0)
    throw SepException("Bit-vector width must be > 0");
  std::string bits(size, '0');
  for (uint32_t i = 0; i < size && i < 64; ++i) {
    if ((val >> i) & 1ULL)
      bits[size - 1 - i] = '1';
  }
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::CONST_BITVECTOR;
  t->sort = mkBitVectorSort(size);
  t->bvSize = size;
  t->textVal = std::move(bits);
  return intern(t);
}

Term TermManager::mkBitVector(uint32_t size, const std::string &val,
                              uint32_t base) {
  if (size == 0)
    throw SepException("Bit-vector width must be > 0");
  std::string bits;
  if (base == 2) {
    for (char c : val) {
      if (c != '0' && c != '1')
        throw SepException("Invalid binary bit-vector: " + val);
    }
    bits = val;
    if (bits.size() < size)
      bits = std::string(size - bits.size(), '0') + bits;
    else if (bits.size() > size)
      bits = bits.substr(bits.size() - size);
  } else if (base == 16) {
    bits = bvHexToBinary(val, size);
  } else if (base == 10) {
    bits = bvDecimalToBinary(val, size);
  } else {
    throw SepException("Unsupported bit-vector base: " + std::to_string(base));
  }
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::CONST_BITVECTOR;
  t->sort = mkBitVectorSort(size);
  t->bvSize = size;
  t->textVal = std::move(bits);
  return intern(t);
}

Term TermManager::mkConst(const Sort &sort, const std::string &symbol) {
  if (sort.isNull())
    throw SepException("Cannot create constant with null sort");
  auto t = std::make_shared<TermImpl>();
  t->id = d_impl->nextTermId++;
  t->kind = Kind::CONSTANT;
  t->sort = sort;
  t->textVal = symbol.empty()
                   ? ("__c" + std::to_string(d_impl->nextAnonSymId++))
                   : symbol;
  return Term(t);
}

Term TermManager::mkVar(const Sort &sort, const std::string &symbol) {
  if (sort.isNull())
    throw SepException("Cannot create variable with null sort");
  auto t = std::make_shared<TermImpl>();
  t->id = d_impl->nextTermId++;
  t->kind = Kind::BOUND_VARIABLE;
  t->sort = sort;
  t->textVal = symbol.empty()
                   ? ("__v" + std::to_string(d_impl->nextAnonSymId++))
                   : symbol;
  return Term(t);
}

Term TermManager::mkSepEmp() { return d_impl->sepEmpTerm; }

Term TermManager::mkSepNil(const Sort &sort) {
  if (sort.isNull())
    throw SepException("Cannot create sep.nil with null sort");
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::SEP_NIL;
  t->sort = sort;
  return intern(t);
}

Term TermManager::mkConstArray(const Sort &arraySort, const Term &val) {
  if (!arraySort.isArray())
    throw SepException("mkConstArray requires an array sort");
  if (val.getSort() != arraySort.getArrayElementSort())
    throw SepException("Const array value sort mismatch");
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::CONST_ARRAY;
  t->sort = arraySort;
  t->children = {val};
  return intern(t);
}

Term TermManager::mkEmptySet(const Sort &setSort) {
  if (!setSort.isSet())
    throw SepException("mkEmptySet requires a set sort");
  auto t = std::make_shared<TermImpl>();
  t->kind = Kind::SET_EMPTY;
  t->sort = setSort;
  return intern(t);
}

Term TermManager::mkNamedOpTerm(Kind kind, const std::string &opName,
                                const Sort &sort,
                                const std::vector<Term> &children) {
  auto t = std::make_shared<TermImpl>();
  t->kind = kind;
  t->sort = sort;
  t->textVal = opName;
  t->children = children;
  return intern(t);
}

Term TermManager::mkTerm(Kind kind, const std::vector<Term> &children) {
  return mkTerm(kind, {}, children);
}

Term TermManager::mkTerm(Kind kind, const std::vector<uint32_t> &indices,
                         const std::vector<Term> &children) {
  auto requireCount = [&](size_t exact) {
    if (children.size() != exact)
      throw SepException("Unexpected number of children for term kind");
  };
  auto requireMinCount = [&](size_t minN) {
    if (children.size() < minN)
      throw SepException("Too few children for term kind");
  };
  for (const auto &c : children) {
    if (c.isNull())
      throw SepException("Null child passed to mkTerm");
  }

  Sort resSort;
  switch (kind) {
  case Kind::SEP_EMP:
    requireCount(0);
    return d_impl->sepEmpTerm;

  case Kind::SEP_PTO:
    requireCount(2);
    resSort = d_impl->boolSort;
    break;

  case Kind::SEP_STAR:
    requireMinCount(2);
    for (const auto &c : children) {
      if (!c.getSort().isBoolean())
        throw SepException("child of sep star is not Boolean");
    }
    resSort = d_impl->boolSort;
    break;

  case Kind::SEP_WAND:
    requireCount(2);
    for (const auto &c : children) {
      if (!c.getSort().isBoolean())
        throw SepException("child of sep magic wand is not Boolean");
    }
    resSort = d_impl->boolSort;
    break;

  case Kind::NOT:
    requireCount(1);
    if (!children[0].getSort().isBoolean())
      throw SepException("NOT expects Boolean child");
    resSort = d_impl->boolSort;
    break;

  case Kind::AND:
  case Kind::OR:
  case Kind::XOR:
    requireMinCount(2);
    for (const auto &c : children) {
      if (!c.getSort().isBoolean())
        throw SepException("Boolean connective expects Boolean children");
    }
    resSort = d_impl->boolSort;
    break;

  case Kind::IMPLIES:
    requireCount(2);
    if (!children[0].getSort().isBoolean() || !children[1].getSort().isBoolean())
      throw SepException("IMPLIES expects Boolean children");
    resSort = d_impl->boolSort;
    break;

  case Kind::ITE:
    requireCount(3);
    if (!children[0].getSort().isBoolean())
      throw SepException("ITE condition must be Boolean");
    if (children[1].getSort() != children[2].getSort()) {
      if ((children[1].getSort().isInteger() && children[2].getSort().isReal()) ||
          (children[1].getSort().isReal() && children[2].getSort().isInteger()))
        resSort = d_impl->realSort;
      else
        throw SepException("ITE branch sorts do not match");
    } else {
      resSort = children[1].getSort();
    }
    break;

  case Kind::EQUAL:
    requireCount(2);
    if (children[0].getSort() != children[1].getSort()) {
      bool arithCompat = (children[0].getSort().isInteger() &&
                          children[1].getSort().isReal()) ||
                         (children[0].getSort().isReal() &&
                          children[1].getSort().isInteger());
      if (!arithCompat)
        throw SepException("EQUAL sorts do not match: " +
                           children[0].getSort().toString() + " vs " +
                           children[1].getSort().toString());
    }
    resSort = d_impl->boolSort;
    break;

  case Kind::DISTINCT:
    requireMinCount(2);
    for (size_t i = 1; i < children.size(); ++i) {
      if (children[i].getSort() != children[0].getSort()) {
        bool arithCompat = (children[0].getSort().isInteger() &&
                            children[i].getSort().isReal()) ||
                           (children[0].getSort().isReal() &&
                            children[i].getSort().isInteger());
        if (!arithCompat)
          throw SepException("DISTINCT sorts do not match");
      }
    }
    resSort = d_impl->boolSort;
    break;

  case Kind::ADD:
  case Kind::MULT: {
    requireMinCount(2);
    bool anyReal = false;
    for (const auto &c : children) {
      if (c.getSort().isReal())
        anyReal = true;
      else if (!c.getSort().isInteger())
        throw SepException("Arithmetic operator expects Int or Real");
    }
    resSort = anyReal ? d_impl->realSort : d_impl->intSort;
    break;
  }

  case Kind::SUB: {
    if (children.size() == 1) {
      if (!children[0].getSort().isInteger() && !children[0].getSort().isReal())
        throw SepException("NEG expects Int or Real");
      auto t = std::make_shared<TermImpl>();
      t->kind = Kind::NEG;
      t->sort = children[0].getSort();
      t->children = children;
      return intern(t);
    }
    requireMinCount(2);
    bool anyReal = false;
    for (const auto &c : children) {
      if (c.getSort().isReal())
        anyReal = true;
      else if (!c.getSort().isInteger())
        throw SepException("SUB expects Int or Real");
    }
    resSort = anyReal ? d_impl->realSort : d_impl->intSort;
    break;
  }

  case Kind::NEG:
  case Kind::ABS:
    requireCount(1);
    if (!children[0].getSort().isInteger() && !children[0].getSort().isReal())
      throw SepException("Unary arithmetic expects Int or Real");
    resSort = children[0].getSort();
    break;

  case Kind::INTS_DIVISION:
  case Kind::INTS_MODULUS:
    requireCount(2);
    if (!children[0].getSort().isInteger() || !children[1].getSort().isInteger())
      throw SepException("div/mod expect Int");
    resSort = d_impl->intSort;
    break;

  case Kind::DIVISION:
    requireCount(2);
    if ((!children[0].getSort().isInteger() && !children[0].getSort().isReal()) ||
        (!children[1].getSort().isInteger() && !children[1].getSort().isReal()))
      throw SepException("/ expects Int or Real");
    resSort = d_impl->realSort;
    break;

  case Kind::LT:
  case Kind::LEQ:
  case Kind::GT:
  case Kind::GEQ:
    requireMinCount(2);
    for (const auto &c : children) {
      if (!c.getSort().isInteger() && !c.getSort().isReal())
        throw SepException("Comparison expects Int or Real");
    }
    resSort = d_impl->boolSort;
    break;

  case Kind::TO_REAL:
    requireCount(1);
    resSort = d_impl->realSort;
    break;

  case Kind::TO_INTEGER:
    requireCount(1);
    resSort = d_impl->intSort;
    break;

  case Kind::IS_INTEGER:
    requireCount(1);
    resSort = d_impl->boolSort;
    break;

  case Kind::BITVECTOR_CONCAT: {
    requireMinCount(2);
    uint32_t total = 0;
    for (const auto &c : children)
      total += c.getSort().getBitVectorSize();
    resSort = mkBitVectorSort(total);
    break;
  }

  case Kind::BITVECTOR_EXTRACT: {
    requireCount(1);
    if (indices.size() != 2 || indices[0] < indices[1] ||
        indices[0] >= children[0].getSort().getBitVectorSize())
      throw SepException("Invalid extract indices");
    resSort = mkBitVectorSort(indices[0] - indices[1] + 1);
    break;
  }

  case Kind::BITVECTOR_SIGN_EXTEND:
  case Kind::BITVECTOR_ZERO_EXTEND: {
    requireCount(1);
    if (indices.size() != 1)
      throw SepException("Expected 1 index for bv extend");
    resSort =
        mkBitVectorSort(children[0].getSort().getBitVectorSize() + indices[0]);
    break;
  }

  case Kind::BITVECTOR_REPEAT: {
    requireCount(1);
    if (indices.size() != 1 || indices[0] == 0)
      throw SepException("Expected positive repeat count");
    resSort =
        mkBitVectorSort(children[0].getSort().getBitVectorSize() * indices[0]);
    break;
  }

  case Kind::BITVECTOR_ROTATE_LEFT:
  case Kind::BITVECTOR_ROTATE_RIGHT:
    requireCount(1);
    if (indices.size() != 1)
      throw SepException("Expected 1 index for bv rotate");
    resSort = children[0].getSort();
    break;

  case Kind::BITVECTOR_NOT:
  case Kind::BITVECTOR_NEG:
    requireCount(1);
    if (!children[0].getSort().isBitVector())
      throw SepException("Expected bit-vector child");
    resSort = children[0].getSort();
    break;

  case Kind::BITVECTOR_AND:
  case Kind::BITVECTOR_OR:
  case Kind::BITVECTOR_XOR:
  case Kind::BITVECTOR_NAND:
  case Kind::BITVECTOR_NOR:
  case Kind::BITVECTOR_XNOR:
  case Kind::BITVECTOR_ADD:
  case Kind::BITVECTOR_SUB:
  case Kind::BITVECTOR_MULT:
  case Kind::BITVECTOR_UDIV:
  case Kind::BITVECTOR_UREM:
  case Kind::BITVECTOR_SDIV:
  case Kind::BITVECTOR_SREM:
  case Kind::BITVECTOR_SMOD:
  case Kind::BITVECTOR_SHL:
  case Kind::BITVECTOR_LSHR:
  case Kind::BITVECTOR_ASHR: {
    requireMinCount(2);
    Sort s0 = children[0].getSort();
    if (!s0.isBitVector())
      throw SepException("Expected bit-vector children");
    for (size_t i = 1; i < children.size(); ++i) {
      if (children[i].getSort() != s0)
        throw SepException("Bit-vector widths do not match");
    }
    resSort = s0;
    break;
  }

  case Kind::BITVECTOR_ULT:
  case Kind::BITVECTOR_ULE:
  case Kind::BITVECTOR_UGT:
  case Kind::BITVECTOR_UGE:
  case Kind::BITVECTOR_SLT:
  case Kind::BITVECTOR_SLE:
  case Kind::BITVECTOR_SGT:
  case Kind::BITVECTOR_SGE:
    requireCount(2);
    if (!children[0].getSort().isBitVector() ||
        children[0].getSort() != children[1].getSort())
      throw SepException("Bit-vector comparison sort mismatch");
    resSort = d_impl->boolSort;
    break;

  case Kind::BITVECTOR_COMP:
    requireCount(2);
    if (!children[0].getSort().isBitVector() ||
        children[0].getSort() != children[1].getSort())
      throw SepException("bvcomp sort mismatch");
    resSort = mkBitVectorSort(1);
    break;

  case Kind::BITVECTOR_UBV_TO_INT:
    requireCount(1);
    if (!children[0].getSort().isBitVector())
      throw SepException("bv2int expects bit-vector");
    resSort = d_impl->intSort;
    break;

  case Kind::INT_TO_BITVECTOR:
    requireCount(1);
    if (!children[0].getSort().isInteger() || indices.size() != 1 ||
        indices[0] == 0)
      throw SepException("Invalid int2bv arguments");
    resSort = mkBitVectorSort(indices[0]);
    break;

  case Kind::SELECT:
    requireCount(2);
    if (!children[0].getSort().isArray() ||
        children[0].getSort().getArrayIndexSort() != children[1].getSort())
      throw SepException("Invalid array select sorts");
    resSort = children[0].getSort().getArrayElementSort();
    break;

  case Kind::STORE:
    requireCount(3);
    if (!children[0].getSort().isArray() ||
        children[0].getSort().getArrayIndexSort() != children[1].getSort() ||
        children[0].getSort().getArrayElementSort() != children[2].getSort())
      throw SepException("Invalid array store sorts");
    resSort = children[0].getSort();
    break;

  case Kind::SET_SINGLETON:
    requireCount(1);
    resSort = mkSetSort(children[0].getSort());
    break;

  case Kind::SET_UNION:
  case Kind::SET_INTER:
  case Kind::SET_MINUS:
    requireCount(2);
    if (!children[0].getSort().isSet() ||
        children[0].getSort() != children[1].getSort())
      throw SepException("Set binary operator sort mismatch");
    resSort = children[0].getSort();
    break;

  case Kind::SET_COMPLEMENT:
    requireCount(1);
    if (!children[0].getSort().isSet())
      throw SepException("Set complement expects Set");
    resSort = children[0].getSort();
    break;

  case Kind::SET_MEMBER:
    requireCount(2);
    if (!children[1].getSort().isSet() ||
        children[0].getSort() != children[1].getSort().getSetElementSort())
      throw SepException("set.member sort mismatch");
    resSort = d_impl->boolSort;
    break;

  case Kind::SET_SUBSET:
    requireCount(2);
    if (!children[0].getSort().isSet() ||
        children[0].getSort() != children[1].getSort())
      throw SepException("set.subset sort mismatch");
    resSort = d_impl->boolSort;
    break;

  case Kind::APPLY_UF: {
    requireMinCount(2);
    Sort fs = children[0].getSort();
    if (!fs.isFunction())
      throw SepException("First child of APPLY_UF must have function sort");
    auto dom = fs.getFunctionDomainSorts();
    if (dom.size() + 1 != children.size())
      throw SepException("Function application arity mismatch");
    for (size_t i = 0; i < dom.size(); ++i) {
      if (children[i + 1].getSort() != dom[i])
        throw SepException("Function argument sort mismatch");
    }
    resSort = fs.getFunctionCodomainSort();
    break;
  }

  case Kind::VARIABLE_LIST:
    requireMinCount(1);
    resSort = d_impl->boolSort; // placeholder
    break;

  case Kind::FORALL:
  case Kind::EXISTS:
    requireCount(2);
    if (children[0].getKind() != Kind::VARIABLE_LIST ||
        !children[1].getSort().isBoolean())
      throw SepException("Quantifier expects VARIABLE_LIST and Boolean body");
    resSort = d_impl->boolSort;
    break;

  default:
    throw SepException("Unsupported kind in mkTerm");
  }

  // Normalize chainable arithmetic comparisons (<, <=, >, >=) and n-ary
  // EQUAL/ADD/MULT/SUB/AND/OR/XOR into clean canonical AST forms when >2 args:
  if ((kind == Kind::LT || kind == Kind::LEQ || kind == Kind::GT ||
       kind == Kind::GEQ) &&
      children.size() > 2) {
    std::vector<Term> pairs;
    for (size_t i = 0; i + 1 < children.size(); ++i)
      pairs.push_back(mkTerm(kind, {children[i], children[i + 1]}));
    return mkTerm(Kind::AND, pairs);
  }

  auto t = std::make_shared<TermImpl>();
  t->kind = kind;
  t->sort = resSort;
  t->indices = indices;
  t->children = children;
  return intern(t);
}

bool TermManager::isSpatial(const Term &term) {
  if (term.isNull())
    return false;
  std::vector<Term> work{term};
  std::set<uint64_t> seen;
  while (!work.empty()) {
    Term cur = work.back();
    work.pop_back();
    if (!seen.insert(cur.getId()).second)
      continue;
    Kind k = cur.getKind();
    if (k == Kind::SEP_EMP || k == Kind::SEP_PTO || k == Kind::SEP_STAR ||
        k == Kind::SEP_WAND)
      return true;
    // Note: sep.nil is a Loc term, not a Boolean spatial predicate by itself,
    // though its presence triggers heap typing checks in the solver.
    if (cur.getSort().isBoolean() || k == Kind::FORALL || k == Kind::EXISTS) {
      for (const auto &c : cur)
        work.push_back(c);
    }
  }
  return false;
}

namespace {

void collectAndChildren(const Term &n, std::vector<Term> &spatial,
                        std::vector<Term> &pure) {
  if (n.getKind() == Kind::AND) {
    for (const auto &c : n)
      collectAndChildren(c, spatial, pure);
    return;
  }
  if (TermManager::isSpatial(n)) {
    if (std::find(spatial.begin(), spatial.end(), n) == spatial.end())
      spatial.push_back(n);
  } else {
    if (!(n.isBooleanValue() && n.getBooleanValue()) &&
        std::find(pure.begin(), pure.end(), n) == pure.end()) {
      pure.push_back(n);
    }
  }
}

void collectStarChildren(TermManager &tm, const Term &n,
                         std::vector<Term> &spatial, std::vector<Term> &pure) {
  for (const auto &c : n) {
    if (c.getKind() == Kind::SEP_EMP) {
      spatial.push_back(c);
    } else if (c.getKind() == Kind::SEP_STAR) {
      collectStarChildren(tm, c, spatial, pure);
    } else if (c.getKind() == Kind::SEP_PTO || c.getKind() == Kind::SEP_WAND) {
      spatial.push_back(c);
    } else {
      std::vector<Term> tempSpatial;
      collectAndChildren(c, tempSpatial, pure);
      Term toAdd;
      if (tempSpatial.empty()) {
        Term tr = tm.mkTrue();
        if (std::find(spatial.begin(), spatial.end(), tr) == spatial.end())
          toAdd = tr;
      } else if (tempSpatial.size() == 1) {
        toAdd = tempSpatial[0];
      } else {
        toAdd = tm.mkTerm(Kind::AND, tempSpatial);
      }
      if (!toAdd.isNull()) {
        if (toAdd.getKind() == Kind::SEP_STAR) {
          collectStarChildren(tm, toAdd, spatial, pure);
        } else if (toAdd.getKind() != Kind::SEP_EMP || spatial.empty()) {
          spatial.push_back(toAdd);
        }
      }
    }
  }
}

Term foldPureNode(TermManager &tm, Kind k, const std::vector<uint32_t> &indices,
                  const std::vector<Term> &cs) {
  switch (k) {
  case Kind::NOT:
    if (cs[0].isBooleanValue())
      return tm.mkBoolean(!cs[0].getBooleanValue());
    if (cs[0].getKind() == Kind::NOT)
      return cs[0][0];
    return tm.mkTerm(Kind::NOT, cs);

  case Kind::AND: {
    std::vector<Term> flat;
    for (const auto &c : cs) {
      if (c.isBooleanValue()) {
        if (!c.getBooleanValue())
          return tm.mkFalse();
      } else if (c.getKind() == Kind::AND) {
        for (const auto &sc : c)
          flat.push_back(sc);
      } else {
        flat.push_back(c);
      }
    }
    if (flat.empty())
      return tm.mkTrue();
    if (flat.size() == 1)
      return flat[0];
    return tm.mkTerm(Kind::AND, flat);
  }

  case Kind::OR: {
    std::vector<Term> flat;
    for (const auto &c : cs) {
      if (c.isBooleanValue()) {
        if (c.getBooleanValue())
          return tm.mkTrue();
      } else if (c.getKind() == Kind::OR) {
        for (const auto &sc : c)
          flat.push_back(sc);
      } else {
        flat.push_back(c);
      }
    }
    if (flat.empty())
      return tm.mkFalse();
    if (flat.size() == 1)
      return flat[0];
    return tm.mkTerm(Kind::OR, flat);
  }

  case Kind::IMPLIES:
    if (cs[0].isBooleanValue())
      return cs[0].getBooleanValue() ? cs[1] : tm.mkTrue();
    if (cs[1].isBooleanValue())
      return cs[1].getBooleanValue() ? tm.mkTrue()
                                     : tm.mkTerm(Kind::NOT, {cs[0]});
    return tm.mkTerm(Kind::IMPLIES, cs);

  case Kind::ITE:
    if (cs[0].isBooleanValue())
      return cs[0].getBooleanValue() ? cs[1] : cs[2];
    if (cs[1] == cs[2])
      return cs[1];
    return tm.mkTerm(Kind::ITE, cs);

  case Kind::EQUAL:
    if (cs[0] == cs[1])
      return tm.mkTrue();
    if (cs[0].isBooleanValue() && cs[1].isBooleanValue())
      return tm.mkBoolean(cs[0].getBooleanValue() == cs[1].getBooleanValue());
    if (cs[0].isIntegerValue() && cs[1].isIntegerValue()) {
      int64_t a = 0, b = 0;
      if (parseSignedInt64(cs[0].getIntegerValue(), a) &&
          parseSignedInt64(cs[1].getIntegerValue(), b))
        return tm.mkBoolean(a == b);
    }
    if (cs[0].isBitVectorValue() && cs[1].isBitVectorValue()) {
      return tm.mkBoolean(cs[0].getBitVectorValue(2) ==
                          cs[1].getBitVectorValue(2));
    }
    return tm.mkTerm(Kind::EQUAL, cs);

  case Kind::ADD: {
    bool allInt64 = true;
    int64_t sum = 0;
    for (const auto &c : cs) {
      int64_t v = 0;
      if (!c.isIntegerValue() || !parseSignedInt64(c.getIntegerValue(), v)) {
        allInt64 = false;
        break;
      }
      sum += v;
    }
    if (allInt64)
      return tm.mkInteger(sum);
    return tm.mkTerm(Kind::ADD, cs);
  }

  case Kind::SUB: {
    bool allInt64 = true;
    int64_t acc = 0;
    for (size_t i = 0; i < cs.size(); ++i) {
      int64_t v = 0;
      if (!cs[i].isIntegerValue() ||
          !parseSignedInt64(cs[i].getIntegerValue(), v)) {
        allInt64 = false;
        break;
      }
      acc = (i == 0) ? v : (acc - v);
    }
    if (allInt64)
      return tm.mkInteger(acc);
    return tm.mkTerm(Kind::SUB, cs);
  }

  case Kind::NEG:
    if (cs[0].isIntegerValue()) {
      int64_t v = 0;
      if (parseSignedInt64(cs[0].getIntegerValue(), v))
        return tm.mkInteger(-v);
    }
    return tm.mkTerm(Kind::NEG, cs);

  case Kind::LT:
  case Kind::LEQ:
  case Kind::GT:
  case Kind::GEQ:
    if (cs.size() == 2 && cs[0].isIntegerValue() && cs[1].isIntegerValue()) {
      int64_t a = 0, b = 0;
      if (parseSignedInt64(cs[0].getIntegerValue(), a) &&
          parseSignedInt64(cs[1].getIntegerValue(), b)) {
        if (k == Kind::LT)
          return tm.mkBoolean(a < b);
        if (k == Kind::LEQ)
          return tm.mkBoolean(a <= b);
        if (k == Kind::GT)
          return tm.mkBoolean(a > b);
        return tm.mkBoolean(a >= b);
      }
    }
    return tm.mkTerm(k, cs);

  default:
    return tm.mkTerm(k, indices, cs);
  }
}

Term rewriteRec(TermManager &tm, const Term &n,
                std::unordered_map<uint64_t, Term> &cache) {
  auto it = cache.find(n.getId());
  if (it != cache.end())
    return it->second;

  Kind k = n.getKind();
  if (n.getNumChildren() == 0) {
    cache[n.getId()] = n;
    return n;
  }

  std::vector<Term> newChildren;
  newChildren.reserve(n.getNumChildren());
  for (size_t i = 0; i < n.getNumChildren(); ++i) {
    if ((k == Kind::FORALL || k == Kind::EXISTS) && i == 0)
      newChildren.push_back(n[i]);
    else if (k == Kind::APPLY_UF && i == 0)
      newChildren.push_back(n[i]);
    else
      newChildren.push_back(rewriteRec(tm, n[i], cache));
  }

  Term res;
  if (k == Kind::SEP_STAR) {
    Term raw = tm.mkTerm(Kind::SEP_STAR, newChildren);
    std::vector<Term> spatial;
    std::vector<Term> pure;
    collectStarChildren(tm, raw, spatial, pure);

    // Strip redundant sep.emp when multiple spatial children exist
    std::vector<Term> filtered;
    for (const auto &s : spatial) {
      if (s.getKind() == Kind::SEP_EMP)
        continue;
      if (s.isBooleanValue() && s.getBooleanValue()) {
        // 'true' in sep acts like neutral only if we don't lose non-emp
        // Wait: (sep true (pto x a)) is NOT (pto x a)! Keep 'true' unless
        // another 'true' already exists!
        if (std::find(filtered.begin(), filtered.end(), s) == filtered.end())
          filtered.push_back(s);
        continue;
      }
      filtered.push_back(s);
    }
    if (filtered.empty()) {
      // All spatial children were sep.emp
      bool sawEmp = false;
      for (const auto &s : spatial) {
        if (s.getKind() == Kind::SEP_EMP) {
          sawEmp = true;
          break;
        }
      }
      if (sawEmp)
        filtered.push_back(tm.mkSepEmp());
    }

    // If pure contains false, entire sep collapses to false!
    for (const auto &p : pure) {
      if (p.isBooleanValue() && !p.getBooleanValue()) {
        res = tm.mkFalse();
        cache[n.getId()] = res;
        return res;
      }
    }

    if (!filtered.empty()) {
      Term schild = (filtered.size() == 1)
                        ? filtered[0]
                        : tm.mkTerm(Kind::SEP_STAR, filtered);
      if (!(schild.isBooleanValue() && schild.getBooleanValue()))
        pure.push_back(schild);
    }
    if (pure.empty())
      res = tm.mkTrue();
    else if (pure.size() == 1)
      res = pure[0];
    else
      res = foldPureNode(tm, Kind::AND, {}, pure);
  } else if (k == Kind::APPLY_CONSTRUCTOR || k == Kind::APPLY_SELECTOR ||
             k == Kind::APPLY_TESTER) {
    res = tm.mkNamedOpTerm(k, n.getOpName(), n.getSort(), newChildren);
  } else if (k == Kind::CONST_ARRAY) {
    res = tm.mkConstArray(n.getSort(), newChildren[0]);
  } else {
    res = foldPureNode(tm, k, n.getIndices(), newChildren);
  }

  // Re-run once if outer became SEP_STAR after folding (e.g., (or false (sep ...)))
  if (res != n && res.getKind() == Kind::SEP_STAR)
    res = rewriteRec(tm, res, cache);

  cache[n.getId()] = res;
  return res;
}

} // namespace

Term TermManager::rewrite(const Term &term) {
  if (term.isNull())
    return term;
  std::unordered_map<uint64_t, Term> cache;
  return rewriteRec(*this, term, cache);
}

} // namespace lotus::sep

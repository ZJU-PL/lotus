//===-- PathExpressions/Regex.h - Regular expressions for path labels ---===//
//
// Migrated from Ultimate Library-PathExpressions (v0.3.1).
// Original Java package:
// de.uni_freiburg.informatik.ultimate.lib.pathexpressions.regex
//
// Provides the regex AST, structural equality, a visitor interface, Tarjan's
// simplification operators, and faithful string renderings.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <typeindex>
#include <utility>
#include <vector>

namespace lotus {
namespace pathexpressions {

template <typename L> class Union;
template <typename L> class Concatenation;
template <typename L> class Star;
template <typename L> class Literal;
template <typename L> class Epsilon;
template <typename L> class EmptySet;

template <typename L, typename RET, typename ARG> struct IRegexVisitor {
  virtual ~IRegexVisitor() = default;
  virtual RET visit(const Union<L> &re, ARG arg) = 0;
  virtual RET visit(const Concatenation<L> &re, ARG arg) = 0;
  virtual RET visit(const Star<L> &re, ARG arg) = 0;
  virtual RET visit(const Literal<L> &re, ARG arg) = 0;
  virtual RET visit(const Epsilon<L> &re, ARG arg) = 0;
  virtual RET visit(const EmptySet<L> &re, ARG arg) = 0;
};

template <typename L> class IRegex {
public:
  virtual ~IRegex() = default;

  virtual bool isEpsilon() const { return false; }
  virtual bool isEmptySet() const { return false; }

  virtual std::string toString() const = 0;
  virtual std::size_t hashCode() const = 0;
  virtual bool equals(const IRegex<L> &other) const = 0;

  template <typename RET, typename ARG>
  RET accept(IRegexVisitor<L, RET, ARG> &visitor, ARG arg) const {
    if (auto p = dynamic_cast<const Union<L> *>(this)) {
      return visitor.visit(*p, arg);
    }
    if (auto p = dynamic_cast<const Concatenation<L> *>(this)) {
      return visitor.visit(*p, arg);
    }
    if (auto p = dynamic_cast<const Star<L> *>(this)) {
      return visitor.visit(*p, arg);
    }
    if (auto p = dynamic_cast<const Literal<L> *>(this)) {
      return visitor.visit(*p, arg);
    }
    if (auto p = dynamic_cast<const Epsilon<L> *>(this)) {
      return visitor.visit(*p, arg);
    }
    if (auto p = dynamic_cast<const EmptySet<L> *>(this)) {
      return visitor.visit(*p, arg);
    }
    // All concrete regexes must be one of the above.
    throw std::logic_error("Unknown IRegex dynamic type");
  }

  template <typename RET>
  RET accept(IRegexVisitor<L, RET, std::nullptr_t> &visitor) const {
    return accept(visitor, nullptr);
  }

  template <typename RET, typename ARG>
  std::enable_if_t<std::is_pointer<ARG>::value, RET>
  accept(IRegexVisitor<L, RET, ARG> &visitor) const {
    return accept(visitor, static_cast<ARG>(nullptr));
  }
};

template <typename L> using RegexRef = std::shared_ptr<const IRegex<L>>;

namespace detail {
inline std::size_t hashCombine(const std::size_t seed,
                               const std::size_t value) {
  // Similar spirit to Java's Objects.hash (not identical).
  return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

template <typename T> inline std::string toStringViaStream(const T &value) {
  std::ostringstream oss;
  oss << value;
  return oss.str();
}
} // namespace detail

template <typename L> class Epsilon final : public IRegex<L> {
public:
  bool isEpsilon() const override { return true; }
  std::string toString() const override { return "ε"; }
  std::size_t hashCode() const override { return 0xE11A; }
  bool equals(const IRegex<L> &other) const override {
    return dynamic_cast<const Epsilon<L> *>(&other) != nullptr;
  }
};

template <typename L> class EmptySet final : public IRegex<L> {
public:
  bool isEmptySet() const override { return true; }
  std::string toString() const override { return "∅"; }
  std::size_t hashCode() const override { return 0xE570; }
  bool equals(const IRegex<L> &other) const override {
    return dynamic_cast<const EmptySet<L> *>(&other) != nullptr;
  }
};

template <typename L> class Literal final : public IRegex<L> {
public:
  explicit Literal(L letter)
      : letter_(std::move(letter)), hash_(std::hash<L>()(letter_)) {}

  const L &getLetter() const { return letter_; }

  std::string toString() const override {
    return detail::toStringViaStream(letter_);
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (hash_ != other.hashCode())
      return false;
    const auto *o = dynamic_cast<const Literal<L> *>(&other);
    return o != nullptr && letter_ == o->letter_;
  }

private:
  L letter_;
  std::size_t hash_;
};

template <typename L> class Union final : public IRegex<L> {
public:
  Union(RegexRef<L> first, RegexRef<L> second)
      : first_(std::move(first)), second_(std::move(second)),
        hash_(detail::hashCombine(
            detail::hashCombine(0x554E49u, first_->hashCode()),
            second_->hashCode())) {}

  const RegexRef<L> &getFirst() const { return first_; }
  const RegexRef<L> &getSecond() const { return second_; }

  std::string toString() const override {
    return "{" + first_->toString() + " ∪ " + second_->toString() + "}";
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (hash_ != other.hashCode())
      return false;
    const auto *o = dynamic_cast<const Union<L> *>(&other);
    return o != nullptr && first_->equals(*o->first_) &&
           second_->equals(*o->second_);
  }

private:
  RegexRef<L> first_;
  RegexRef<L> second_;
  std::size_t hash_;
};

template <typename L> class Concatenation final : public IRegex<L> {
public:
  Concatenation(RegexRef<L> first, RegexRef<L> second)
      : first_(std::move(first)), second_(std::move(second)),
        hash_(detail::hashCombine(
            detail::hashCombine(0x434F4Eu, first_->hashCode()),
            second_->hashCode())) {}

  const RegexRef<L> &getFirst() const { return first_; }
  const RegexRef<L> &getSecond() const { return second_; }

  std::string toString() const override {
    return "(" + first_->toString() + "·" + second_->toString() + ")";
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (hash_ != other.hashCode())
      return false;
    const auto *o = dynamic_cast<const Concatenation<L> *>(&other);
    return o != nullptr && first_->equals(*o->first_) &&
           second_->equals(*o->second_);
  }

private:
  RegexRef<L> first_;
  RegexRef<L> second_;
  std::size_t hash_;
};

template <typename L> class Star final : public IRegex<L> {
public:
  explicit Star(RegexRef<L> inner)
      : inner_(std::move(inner)),
        hash_(detail::hashCombine(0x535441u, inner_->hashCode())) {}

  const RegexRef<L> &getInner() const { return inner_; }

  std::string toString() const override {
    return "[" + inner_->toString() + "]* ";
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (hash_ != other.hashCode())
      return false;
    const auto *o = dynamic_cast<const Star<L> *>(&other);
    return o != nullptr && inner_->equals(*o->inner_);
  }

private:
  RegexRef<L> inner_;
  std::size_t hash_;
};

template <typename L> struct Regex {
  static RegexRef<L> union_(RegexRef<L> a, RegexRef<L> b) {
    return std::make_shared<Union<L>>(std::move(a), std::move(b));
  }

  static RegexRef<L> concat(RegexRef<L> a, RegexRef<L> b) {
    return std::make_shared<Concatenation<L>>(std::move(a), std::move(b));
  }

  static RegexRef<L> star(RegexRef<L> a) {
    return std::make_shared<Star<L>>(std::move(a));
  }

  static RegexRef<L> literal(L letter) {
    return std::make_shared<Literal<L>>(std::move(letter));
  }

  static RegexRef<L> epsilon() {
    static RegexRef<L> instance = std::make_shared<Epsilon<L>>();
    return instance;
  }

  static RegexRef<L> emptySet() {
    static RegexRef<L> instance = std::make_shared<EmptySet<L>>();
    return instance;
  }

  static RegexRef<L> simplifiedUnion(RegexRef<L> a, RegexRef<L> b) {
    if (a->isEmptySet()) {
      return b;
    }
    if (b->isEmptySet()) {
      return a;
    }
    // Not part of Tarjan's simplification operator "[R]" but present in
    // Ultimate.
    if (a->equals(*b)) {
      return a;
    }
    // Distribute common prefix/suffix out of unions (including across nested
    // associative Concatenation chains and prefix/suffix absorption like
    // P ∪ (P · A)) to prevent exponential blowup in RegexToDag across
    // sequential diamonds.
    if (auto factored = tryFactorPair(a, b)) {
      return factored;
    }
    // If either operand is already a Union, flatten top-level disjuncts up to
    // a small bound and factor any matching pairs sharing a common prefix or
    // suffix.
    if (dynamic_cast<const Union<L> *>(a.get()) ||
        dynamic_cast<const Union<L> *>(b.get())) {
      std::vector<RegexRef<L>> arms;
      constexpr std::size_t kMaxMultiArms = 32;
      if (collectUnionArms(a, arms, kMaxMultiArms) &&
          collectUnionArms(b, arms, kMaxMultiArms)) {
        bool changed = false;
        bool mergedAny = true;
        while (mergedAny) {
          mergedAny = false;
          for (std::size_t i = 0; i < arms.size() && !mergedAny; ++i) {
            if (arms[i]->isEmptySet()) {
              arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(i));
              changed = true;
              mergedAny = true;
              break;
            }
            for (std::size_t j = i + 1; j < arms.size(); ++j) {
              if (arms[j]->isEmptySet()) {
                arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(j));
                changed = true;
                mergedAny = true;
                break;
              }
              if (arms[i]->equals(*arms[j])) {
                arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(j));
                changed = true;
                mergedAny = true;
                break;
              }
              if (auto merged = tryFactorPair(arms[i], arms[j])) {
                arms[i] = std::move(merged);
                arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(j));
                changed = true;
                mergedAny = true;
                break;
              }
            }
          }
        }
        if (arms.empty()) {
          return emptySet();
        }
        if (changed) {
          RegexRef<L> acc = std::move(arms[0]);
          for (std::size_t i = 1; i < arms.size(); ++i) {
            acc = union_(std::move(acc), std::move(arms[i]));
          }
          return acc;
        }
      }
    }
    return union_(std::move(a), std::move(b));
  }

private:
  static bool collectConcatFactors(const RegexRef<L> &r,
                                   std::vector<RegexRef<L>> &out,
                                   std::size_t maxFactors) {
    if (out.size() > maxFactors) {
      return false;
    }
    if (const auto *c = dynamic_cast<const Concatenation<L> *>(r.get())) {
      return collectConcatFactors(c->getFirst(), out, maxFactors) &&
             collectConcatFactors(c->getSecond(), out, maxFactors);
    }
    if (!r->isEpsilon()) {
      out.push_back(r);
    }
    return out.size() <= maxFactors;
  }

  static bool collectUnionArms(const RegexRef<L> &r,
                               std::vector<RegexRef<L>> &out,
                               std::size_t maxArms) {
    if (out.size() > maxArms) {
      return false;
    }
    if (const auto *u = dynamic_cast<const Union<L> *>(r.get())) {
      return collectUnionArms(u->getFirst(), out, maxArms) &&
             collectUnionArms(u->getSecond(), out, maxArms);
    }
    out.push_back(r);
    return out.size() <= maxArms;
  }

  static RegexRef<L> concatFromSlice(const std::vector<RegexRef<L>> &vec,
                                     std::size_t begin, std::size_t end) {
    if (begin >= end) {
      return epsilon();
    }
    RegexRef<L> acc = vec[begin];
    for (std::size_t i = begin + 1; i < end; ++i) {
      acc = simplifiedConcatenation(std::move(acc), vec[i]);
    }
    return acc;
  }

  static RegexRef<L> tryFactorPair(const RegexRef<L> &a, const RegexRef<L> &b) {
    std::vector<RegexRef<L>> va;
    std::vector<RegexRef<L>> vb;
    constexpr std::size_t kMaxFactors = 512;
    if (!collectConcatFactors(a, va, kMaxFactors) ||
        !collectConcatFactors(b, vb, kMaxFactors)) {
      // Fallback to O(1) immediate-child check on giant spines.
      if (const auto *ca = dynamic_cast<const Concatenation<L> *>(a.get())) {
        if (const auto *cb = dynamic_cast<const Concatenation<L> *>(b.get())) {
          if (ca->getFirst()->equals(*cb->getFirst())) {
            return simplifiedConcatenation(
                ca->getFirst(),
                simplifiedUnion(ca->getSecond(), cb->getSecond()));
          }
          if (ca->getSecond()->equals(*cb->getSecond())) {
            return simplifiedConcatenation(
                simplifiedUnion(ca->getFirst(), cb->getFirst()),
                ca->getSecond());
          }
        }
      }
      return nullptr;
    }

    const std::size_t minLen = std::min(va.size(), vb.size());
    if (minLen == 0) {
      return nullptr;
    }

    std::size_t pref = 0;
    while (pref < minLen && va[pref]->equals(*vb[pref])) {
      ++pref;
    }
    if (pref > 0) {
      RegexRef<L> prefix = concatFromSlice(va, 0, pref);
      RegexRef<L> remA = concatFromSlice(va, pref, va.size());
      RegexRef<L> remB = concatFromSlice(vb, pref, vb.size());
      return simplifiedConcatenation(
          std::move(prefix),
          simplifiedUnion(std::move(remA), std::move(remB)));
    }

    std::size_t suf = 0;
    while (suf < minLen &&
           va[va.size() - 1 - suf]->equals(*vb[vb.size() - 1 - suf])) {
      ++suf;
    }
    if (suf > 0) {
      RegexRef<L> remA = concatFromSlice(va, 0, va.size() - suf);
      RegexRef<L> remB = concatFromSlice(vb, 0, vb.size() - suf);
      RegexRef<L> suffix = concatFromSlice(va, va.size() - suf, va.size());
      return simplifiedConcatenation(
          simplifiedUnion(std::move(remA), std::move(remB)),
          std::move(suffix));
    }
    return nullptr;
  }

public:

  static RegexRef<L> simplifiedConcatenation(RegexRef<L> a, RegexRef<L> b) {
    if (a->isEmptySet() || b->isEmptySet()) {
      return emptySet();
    }
    if (a->isEpsilon()) {
      return b;
    }
    if (b->isEpsilon()) {
      return a;
    }
    return concat(std::move(a), std::move(b));
  }

  static RegexRef<L> simplifiedStar(RegexRef<L> reg) {
    if (reg->isEmptySet() || reg->isEpsilon()) {
      return epsilon();
    }
    if (dynamic_cast<const Star<L> *>(reg.get())) {
      return reg;
    }
    return star(std::move(reg));
  }
};

} // namespace pathexpressions
} // namespace lotus


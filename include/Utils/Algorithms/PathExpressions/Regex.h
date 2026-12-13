//===-- PathExpressions/Regex.h - Regular expressions for path labels ---===//
//
// Provides the regex AST, structural equality, a visitor interface, Tarjan's
// simplification operators, and faithful string renderings.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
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

enum class RegexKind : std::uint8_t {
  Union,
  Concatenation,
  Star,
  Literal,
  Epsilon,
  EmptySet
};

template <typename L> class IRegex {
public:
  virtual ~IRegex() = default;

  RegexKind getKind() const noexcept { return kind_; }

  virtual bool isEpsilon() const { return kind_ == RegexKind::Epsilon; }
  virtual bool isEmptySet() const { return kind_ == RegexKind::EmptySet; }

  virtual void appendToString(std::string &out) const = 0;
  virtual std::string toString() const {
    std::string out;
    appendToString(out);
    return out;
  }
  virtual std::size_t hashCode() const = 0;
  virtual bool equals(const IRegex<L> &other) const = 0;

  template <typename RET, typename ARG>
  RET accept(IRegexVisitor<L, RET, ARG> &visitor, ARG arg) const {
    switch (kind_) {
    case RegexKind::Union:
      return visitor.visit(*static_cast<const Union<L> *>(this), arg);
    case RegexKind::Concatenation:
      return visitor.visit(*static_cast<const Concatenation<L> *>(this), arg);
    case RegexKind::Star:
      return visitor.visit(*static_cast<const Star<L> *>(this), arg);
    case RegexKind::Literal:
      return visitor.visit(*static_cast<const Literal<L> *>(this), arg);
    case RegexKind::Epsilon:
      return visitor.visit(*static_cast<const Epsilon<L> *>(this), arg);
    case RegexKind::EmptySet:
      return visitor.visit(*static_cast<const EmptySet<L> *>(this), arg);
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

protected:
  explicit IRegex(RegexKind kind) noexcept : kind_(kind) {}

private:
  RegexKind kind_;
};

template <typename L> using RegexRef = std::shared_ptr<const IRegex<L>>;

namespace detail {
inline std::size_t hashCombine(const std::size_t seed,
                               const std::size_t value) {
  // Similar spirit to Java's Objects.hash (not identical).
  return seed ^ (value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2));
}

template <typename T> inline void appendValueToString(std::string &out, const T &value) {
  if constexpr (std::is_same_v<T, char>) {
    out.push_back(value);
  } else if constexpr (std::is_same_v<T, std::string>) {
    out.append(value);
  } else if constexpr (std::is_integral_v<T> && !std::is_same_v<T, bool> &&
                       !std::is_same_v<T, signed char> &&
                       !std::is_same_v<T, unsigned char> &&
                       !std::is_same_v<T, wchar_t> &&
                       !std::is_same_v<T, char16_t> &&
                       !std::is_same_v<T, char32_t>) {
    char buf[32];
    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc{}) {
      out.append(buf, ptr);
    } else {
      std::ostringstream oss;
      oss << value;
      out.append(oss.str());
    }
  } else {
    std::ostringstream oss;
    oss << value;
    out.append(oss.str());
  }
}
} // namespace detail

template <typename L> class Epsilon final : public IRegex<L> {
public:
  Epsilon() noexcept : IRegex<L>(RegexKind::Epsilon) {}
  void appendToString(std::string &out) const override { out.append("ε"); }
  std::size_t hashCode() const override { return 0xE11A; }
  bool equals(const IRegex<L> &other) const override {
    return other.getKind() == RegexKind::Epsilon;
  }
};

template <typename L> class EmptySet final : public IRegex<L> {
public:
  EmptySet() noexcept : IRegex<L>(RegexKind::EmptySet) {}
  void appendToString(std::string &out) const override { out.append("∅"); }
  std::size_t hashCode() const override { return 0xE570; }
  bool equals(const IRegex<L> &other) const override {
    return other.getKind() == RegexKind::EmptySet;
  }
};

template <typename L> class Literal final : public IRegex<L> {
public:
  explicit Literal(L letter)
      : IRegex<L>(RegexKind::Literal), letter_(std::move(letter)),
        hash_(std::hash<L>()(letter_)) {}

  const L &getLetter() const { return letter_; }

  void appendToString(std::string &out) const override {
    detail::appendValueToString(out, letter_);
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Literal)
      return false;
    const auto *o = static_cast<const Literal<L> *>(&other);
    return hash_ == o->hash_ && letter_ == o->letter_;
  }

private:
  L letter_;
  std::size_t hash_;
};

template <typename L> class Union final : public IRegex<L> {
public:
  Union(RegexRef<L> first, RegexRef<L> second)
      : IRegex<L>(RegexKind::Union), first_(std::move(first)),
        second_(std::move(second)),
        hash_(detail::hashCombine(
            detail::hashCombine(0x554E49u, first_->hashCode()),
            second_->hashCode())) {}

  const RegexRef<L> &getFirst() const { return first_; }
  const RegexRef<L> &getSecond() const { return second_; }

  void appendToString(std::string &out) const override {
    out.push_back('{');
    first_->appendToString(out);
    out.append(" ∪ ");
    second_->appendToString(out);
    out.push_back('}');
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Union)
      return false;
    const auto *o = static_cast<const Union<L> *>(&other);
    return hash_ == o->hash_ && first_->equals(*o->first_) &&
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
      : IRegex<L>(RegexKind::Concatenation), first_(std::move(first)),
        second_(std::move(second)),
        hash_(detail::hashCombine(
            detail::hashCombine(0x434F4Eu, first_->hashCode()),
            second_->hashCode())) {}

  const RegexRef<L> &getFirst() const { return first_; }
  const RegexRef<L> &getSecond() const { return second_; }

  void appendToString(std::string &out) const override {
    out.push_back('(');
    first_->appendToString(out);
    out.append("·");
    second_->appendToString(out);
    out.push_back(')');
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Concatenation)
      return false;
    const auto *o = static_cast<const Concatenation<L> *>(&other);
    return hash_ == o->hash_ && first_->equals(*o->first_) &&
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
      : IRegex<L>(RegexKind::Star), inner_(std::move(inner)),
        hash_(detail::hashCombine(0x535441u, inner_->hashCode())) {}

  const RegexRef<L> &getInner() const { return inner_; }

  void appendToString(std::string &out) const override {
    out.push_back('[');
    inner_->appendToString(out);
    out.append("]* ");
  }
  std::size_t hashCode() const override { return hash_; }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Star)
      return false;
    const auto *o = static_cast<const Star<L> *>(&other);
    return hash_ == o->hash_ && inner_->equals(*o->inner_);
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
    if (a->getKind() == RegexKind::EmptySet) {
      return b;
    }
    if (b->getKind() == RegexKind::EmptySet) {
      return a;
    }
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
    if (a->getKind() == RegexKind::Union || b->getKind() == RegexKind::Union) {
      std::vector<RegexRef<L>> arms;
      constexpr std::size_t kMaxMultiArms = 32;
      arms.reserve(kMaxMultiArms);
      if (collectUnionArms(a, arms, kMaxMultiArms)) {
        const std::size_t numA = arms.size();
        if (collectUnionArms(b, arms, kMaxMultiArms)) {
          bool changed = false;
          // Fast path when one side is a single (non-Union) arm: only test
          // that arm against the other side's arms first; if nothing merges,
          // no quadratic scan is needed.
          auto tryMergePair = [&](std::size_t idx1, std::size_t idx2) -> bool {
            if (arms[idx1]->equals(*arms[idx2])) {
              arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(idx2));
              return true;
            }
            if (auto merged = tryFactorPair(arms[idx1], arms[idx2])) {
              arms[idx1] = std::move(merged);
              arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(idx2));
              return true;
            }
            return false;
          };

          bool needFullPass = (numA > 1 && arms.size() - numA > 1);
          if (!needFullPass) {
            const std::size_t singleIdx = (numA == 1) ? 0 : (arms.size() - 1);
            const std::size_t otherBegin = (numA == 1) ? 1 : 0;
            const std::size_t otherEnd = (numA == 1) ? arms.size() : numA;
            for (std::size_t j = otherBegin; j < otherEnd; ++j) {
              if (arms[j]->getKind() == RegexKind::EmptySet) {
                arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(j));
                changed = true;
                needFullPass = true;
                break;
              }
              const std::size_t lo = std::min(singleIdx, j);
              const std::size_t hi = std::max(singleIdx, j);
              if (tryMergePair(lo, hi)) {
                changed = true;
                needFullPass = true;
                break;
              }
            }
          }

          if (needFullPass) {
            bool mergedAny = true;
            while (mergedAny) {
              mergedAny = false;
              for (std::size_t i = 0; i < arms.size() && !mergedAny; ++i) {
                if (arms[i]->getKind() == RegexKind::EmptySet) {
                  arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(i));
                  changed = true;
                  mergedAny = true;
                  break;
                }
                for (std::size_t j = i + 1; j < arms.size(); ++j) {
                  if (arms[j]->getKind() == RegexKind::EmptySet) {
                    arms.erase(arms.begin() + static_cast<std::ptrdiff_t>(j));
                    changed = true;
                    mergedAny = true;
                    break;
                  }
                  if (tryMergePair(i, j)) {
                    changed = true;
                    mergedAny = true;
                    break;
                  }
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
    }
    return union_(std::move(a), std::move(b));
  }

private:
  static const IRegex<L> *firstNonEpsilon(const IRegex<L> *r) {
    while (r->getKind() == RegexKind::Concatenation) {
      const auto *c = static_cast<const Concatenation<L> *>(r);
      const IRegex<L> *first = c->getFirst().get();
      if (first->getKind() == RegexKind::Epsilon) {
        r = c->getSecond().get();
      } else if (first->getKind() != RegexKind::Concatenation) {
        return first;
      } else {
        const IRegex<L> *res = firstNonEpsilon(first);
        if (res != nullptr) {
          return res;
        }
        r = c->getSecond().get();
      }
    }
    return r->getKind() == RegexKind::Epsilon ? nullptr : r;
  }

  static const IRegex<L> *lastNonEpsilon(const IRegex<L> *r) {
    while (r->getKind() == RegexKind::Concatenation) {
      const auto *c = static_cast<const Concatenation<L> *>(r);
      const IRegex<L> *second = c->getSecond().get();
      if (second->getKind() == RegexKind::Epsilon) {
        r = c->getFirst().get();
      } else if (second->getKind() != RegexKind::Concatenation) {
        return second;
      } else {
        const IRegex<L> *res = lastNonEpsilon(second);
        if (res != nullptr) {
          return res;
        }
        r = c->getFirst().get();
      }
    }
    return r->getKind() == RegexKind::Epsilon ? nullptr : r;
  }

  static bool collectConcatFactors(const RegexRef<L> &r,
                                   std::vector<RegexRef<L>> &out,
                                   std::size_t maxFactors) {
    if (out.size() > maxFactors) {
      return false;
    }
    if (r->getKind() == RegexKind::Concatenation) {
      const auto *c = static_cast<const Concatenation<L> *>(r.get());
      return collectConcatFactors(c->getFirst(), out, maxFactors) &&
             collectConcatFactors(c->getSecond(), out, maxFactors);
    }
    if (r->getKind() != RegexKind::Epsilon) {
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
    if (r->getKind() == RegexKind::Union) {
      const auto *u = static_cast<const Union<L> *>(r.get());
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
    // Fast zero-allocation pre-check: factoring can only succeed if the
    // leftmost or rightmost non-epsilon factors match.
    const IRegex<L> *leftA = firstNonEpsilon(a.get());
    const IRegex<L> *leftB = firstNonEpsilon(b.get());
    if (!leftA || !leftB) {
      return nullptr;
    }
    const bool prefixMatch =
        (leftA == leftB) ||
        (leftA->hashCode() == leftB->hashCode() && leftA->equals(*leftB));
    bool suffixMatch = false;
    if (!prefixMatch) {
      const IRegex<L> *rightA = lastNonEpsilon(a.get());
      const IRegex<L> *rightB = lastNonEpsilon(b.get());
      if (!rightA || !rightB) {
        return nullptr;
      }
      suffixMatch =
          (rightA == rightB) ||
          (rightA->hashCode() == rightB->hashCode() && rightA->equals(*rightB));
      if (!suffixMatch) {
        return nullptr;
      }
    }

    std::vector<RegexRef<L>> va;
    std::vector<RegexRef<L>> vb;
    constexpr std::size_t kMaxFactors = 512;
    if (!collectConcatFactors(a, va, kMaxFactors) ||
        !collectConcatFactors(b, vb, kMaxFactors)) {
      // Fallback to O(1) immediate-child check on giant spines.
      if (a->getKind() == RegexKind::Concatenation &&
          b->getKind() == RegexKind::Concatenation) {
        const auto *ca = static_cast<const Concatenation<L> *>(a.get());
        const auto *cb = static_cast<const Concatenation<L> *>(b.get());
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
      return nullptr;
    }

    const std::size_t minLen = std::min(va.size(), vb.size());
    if (minLen == 0) {
      return nullptr;
    }

    if (prefixMatch) {
      std::size_t pref = 1;
      while (pref < minLen && va[pref]->equals(*vb[pref])) {
        ++pref;
      }
      RegexRef<L> prefix = concatFromSlice(va, 0, pref);
      RegexRef<L> remA = concatFromSlice(va, pref, va.size());
      RegexRef<L> remB = concatFromSlice(vb, pref, vb.size());
      return simplifiedConcatenation(
          std::move(prefix),
          simplifiedUnion(std::move(remA), std::move(remB)));
    }

    std::size_t suf = 1;
    while (suf < minLen &&
           va[va.size() - 1 - suf]->equals(*vb[vb.size() - 1 - suf])) {
      ++suf;
    }
    RegexRef<L> remA = concatFromSlice(va, 0, va.size() - suf);
    RegexRef<L> remB = concatFromSlice(vb, 0, vb.size() - suf);
    RegexRef<L> suffix = concatFromSlice(va, va.size() - suf, va.size());
    return simplifiedConcatenation(
        simplifiedUnion(std::move(remA), std::move(remB)), std::move(suffix));
  }

public:

  static RegexRef<L> simplifiedConcatenation(RegexRef<L> a, RegexRef<L> b) {
    if (a->getKind() == RegexKind::EmptySet ||
        b->getKind() == RegexKind::EmptySet) {
      return emptySet();
    }
    if (a->getKind() == RegexKind::Epsilon) {
      return b;
    }
    if (b->getKind() == RegexKind::Epsilon) {
      return a;
    }
    return concat(std::move(a), std::move(b));
  }

  static RegexRef<L> simplifiedStar(RegexRef<L> reg) {
    if (reg->getKind() == RegexKind::EmptySet ||
        reg->getKind() == RegexKind::Epsilon) {
      return epsilon();
    }
    if (reg->getKind() == RegexKind::Star) {
      return reg;
    }
    return star(std::move(reg));
  }
};

} // namespace pathexpressions
} // namespace lotus


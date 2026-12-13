//===-- PathExpressions/Regex.h - Regular expressions for path labels ---===//
//
// Provides the regex AST, structural equality, a visitor interface, Tarjan's
// simplification operators, and faithful string renderings.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <array>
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
  std::size_t fastHash() const noexcept { return hash_; }

  virtual bool isEpsilon() const { return kind_ == RegexKind::Epsilon; }
  virtual bool isEmptySet() const { return kind_ == RegexKind::EmptySet; }

  virtual void appendToString(std::string &out) const = 0;
  virtual std::string toString() const {
    std::string out;
    appendToString(out);
    return out;
  }
  virtual std::size_t hashCode() const { return hash_; }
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
  IRegex(RegexKind kind, std::size_t hash) noexcept
      : kind_(kind), hash_(hash) {}

private:
  RegexKind kind_;
  std::size_t hash_;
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
  Epsilon() noexcept : IRegex<L>(RegexKind::Epsilon, 0xE11A) {}
  void appendToString(std::string &out) const override { out.append("ε"); }
  std::size_t hashCode() const override { return this->fastHash(); }
  bool equals(const IRegex<L> &other) const override {
    return other.getKind() == RegexKind::Epsilon;
  }
};

template <typename L> class EmptySet final : public IRegex<L> {
public:
  EmptySet() noexcept : IRegex<L>(RegexKind::EmptySet, 0xE570) {}
  void appendToString(std::string &out) const override { out.append("∅"); }
  std::size_t hashCode() const override { return this->fastHash(); }
  bool equals(const IRegex<L> &other) const override {
    return other.getKind() == RegexKind::EmptySet;
  }
};

template <typename L> class Literal final : public IRegex<L> {
public:
  explicit Literal(L letter)
      : IRegex<L>(RegexKind::Literal, std::hash<L>()(letter)),
        letter_(std::move(letter)) {}

  const L &getLetter() const { return letter_; }

  void appendToString(std::string &out) const override {
    detail::appendValueToString(out, letter_);
  }
  std::size_t hashCode() const override { return this->fastHash(); }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Literal ||
        this->fastHash() != other.fastHash())
      return false;
    const auto *o = static_cast<const Literal<L> *>(&other);
    return letter_ == o->letter_;
  }

private:
  L letter_;
};

template <typename L> class Union final : public IRegex<L> {
public:
  Union(RegexRef<L> first, RegexRef<L> second)
      : IRegex<L>(RegexKind::Union,
                  detail::hashCombine(
                      detail::hashCombine(0x554E49u, first->fastHash()),
                      second->fastHash())),
        first_(std::move(first)), second_(std::move(second)) {}

  const RegexRef<L> &getFirst() const { return first_; }
  const RegexRef<L> &getSecond() const { return second_; }

  void appendToString(std::string &out) const override {
    out.push_back('{');
    first_->appendToString(out);
    out.append(" ∪ ");
    second_->appendToString(out);
    out.push_back('}');
  }
  std::size_t hashCode() const override { return this->fastHash(); }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Union ||
        this->fastHash() != other.fastHash())
      return false;
    const auto *o = static_cast<const Union<L> *>(&other);
    return (first_ == o->first_ || first_->equals(*o->first_)) &&
           (second_ == o->second_ || second_->equals(*o->second_));
  }

private:
  RegexRef<L> first_;
  RegexRef<L> second_;
};

template <typename L> class Concatenation final : public IRegex<L> {
public:
  Concatenation(RegexRef<L> first, RegexRef<L> second)
      : IRegex<L>(RegexKind::Concatenation,
                  detail::hashCombine(
                      detail::hashCombine(0x434F4Eu, first->fastHash()),
                      second->fastHash())),
        first_(std::move(first)), second_(std::move(second)) {}

  const RegexRef<L> &getFirst() const { return first_; }
  const RegexRef<L> &getSecond() const { return second_; }

  void appendToString(std::string &out) const override {
    out.push_back('(');
    first_->appendToString(out);
    out.append("·");
    second_->appendToString(out);
    out.push_back(')');
  }
  std::size_t hashCode() const override { return this->fastHash(); }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Concatenation ||
        this->fastHash() != other.fastHash())
      return false;
    const auto *o = static_cast<const Concatenation<L> *>(&other);
    return (first_ == o->first_ || first_->equals(*o->first_)) &&
           (second_ == o->second_ || second_->equals(*o->second_));
  }

private:
  RegexRef<L> first_;
  RegexRef<L> second_;
};

template <typename L> class Star final : public IRegex<L> {
public:
  explicit Star(RegexRef<L> inner)
      : IRegex<L>(RegexKind::Star,
                  detail::hashCombine(0x535441u, inner->fastHash())),
        inner_(std::move(inner)) {}

  const RegexRef<L> &getInner() const { return inner_; }

  void appendToString(std::string &out) const override {
    out.push_back('[');
    inner_->appendToString(out);
    out.append("]* ");
  }
  std::size_t hashCode() const override { return this->fastHash(); }
  bool equals(const IRegex<L> &other) const override {
    if (this == &other)
      return true;
    if (other.getKind() != RegexKind::Star ||
        this->fastHash() != other.fastHash())
      return false;
    const auto *o = static_cast<const Star<L> *>(&other);
    return inner_ == o->inner_ || inner_->equals(*o->inner_);
  }

private:
  RegexRef<L> inner_;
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
    if (a == b || a->equals(*b)) {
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
    // a small bound into a stack buffer (zero heap alloc / refcount traffic on
    // non-merging misses) and factor any matching pairs.
    if (a->getKind() == RegexKind::Union || b->getKind() == RegexKind::Union) {
      constexpr std::size_t kMaxMultiArms = 32;
      std::array<const RegexRef<L> *, kMaxMultiArms> armPtrs;
      std::size_t numArms = 0;
      if (collectUnionArmPtrs(a, armPtrs.data(), numArms, kMaxMultiArms)) {
        const std::size_t numA = numArms;
        if (collectUnionArmPtrs(b, armPtrs.data(), numArms, kMaxMultiArms)) {
          const bool bothMulti = (numA > 1 && numArms - numA > 1);
          std::size_t firstHitLo = 0, firstHitHi = 0;
          RegexRef<L> firstMerged;
          bool foundHit = false;
          bool foundEmpty = false;

          if (!bothMulti) {
            const std::size_t singleIdx = (numA == 1) ? 0 : (numArms - 1);
            const std::size_t otherBegin = (numA == 1) ? 1 : 0;
            const std::size_t otherEnd = (numA == 1) ? numArms : numA;
            const RegexRef<L> &singleRef = *armPtrs[singleIdx];
            for (std::size_t j = otherBegin; j < otherEnd; ++j) {
              const RegexRef<L> &otherRef = *armPtrs[j];
              if (otherRef->getKind() == RegexKind::EmptySet) {
                firstHitHi = j;
                foundEmpty = true;
                foundHit = true;
                break;
              }
              const std::size_t lo = std::min(singleIdx, j);
              const std::size_t hi = std::max(singleIdx, j);
              if (singleRef == otherRef || singleRef->equals(*otherRef)) {
                firstHitLo = lo;
                firstHitHi = hi;
                foundHit = true;
                break;
              }
              if (auto merged = tryFactorPair(*armPtrs[lo], *armPtrs[hi])) {
                firstHitLo = lo;
                firstHitHi = hi;
                firstMerged = std::move(merged);
                foundHit = true;
                break;
              }
            }
            if (!foundHit) {
              return union_(std::move(a), std::move(b));
            }
          }

          // Materialize owned arms into a stack array only when merging.
          std::array<RegexRef<L>, kMaxMultiArms> arms;
          for (std::size_t i = 0; i < numArms; ++i) {
            arms[i] = *armPtrs[i];
          }
          std::size_t curSize = numArms;
          bool changed = false;
          std::uint32_t dirtyMask = 0;

          auto eraseAt = [&](std::size_t idx) {
            for (std::size_t k = idx + 1; k < curSize; ++k) {
              arms[k - 1] = std::move(arms[k]);
            }
            arms[curSize - 1].reset();
            --curSize;
            const std::uint32_t lower =
                (idx == 0) ? 0u : (dirtyMask & ((1u << idx) - 1u));
            const std::uint32_t upper =
                (idx + 1 >= 32) ? 0u : ((dirtyMask >> (idx + 1)) << idx);
            dirtyMask = lower | upper;
          };

          if (foundHit) {
            changed = true;
            if (foundEmpty) {
              eraseAt(firstHitHi);
              dirtyMask = (curSize >= 32) ? ~0u : ((1u << curSize) - 1u);
            } else {
              if (firstMerged) {
                arms[firstHitLo] = std::move(firstMerged);
                eraseAt(firstHitHi);
                dirtyMask = (1u << firstHitLo);
              } else {
                eraseAt(firstHitHi);
                dirtyMask = 0;
              }
            }
          } else {
            dirtyMask = (curSize >= 32) ? ~0u : ((1u << curSize) - 1u);
          }

          // Remove any EmptySet arms once before pairwise merging.
          for (std::size_t i = 0; i < curSize;) {
            if (arms[i]->getKind() == RegexKind::EmptySet) {
              eraseAt(i);
              changed = true;
            } else {
              ++i;
            }
          }

          while (dirtyMask != 0) {
            std::size_t i = 0;
            while (i < curSize && ((dirtyMask & (1u << i)) == 0)) {
              ++i;
            }
            if (i >= curSize) {
              break;
            }
            dirtyMask &= ~(1u << i);

            for (std::size_t j = 0; j < curSize; ++j) {
              if (j == i) {
                continue;
              }
              const std::size_t lo = std::min(i, j);
              const std::size_t hi = std::max(i, j);
              if (arms[lo] == arms[hi] || arms[lo]->equals(*arms[hi])) {
                eraseAt(hi);
                changed = true;
                break;
              }
              if (auto merged = tryFactorPair(arms[lo], arms[hi])) {
                if (merged->getKind() == RegexKind::EmptySet) {
                  eraseAt(hi);
                  eraseAt(lo);
                } else {
                  arms[lo] = std::move(merged);
                  eraseAt(hi);
                  dirtyMask |= (1u << lo);
                }
                changed = true;
                break;
              }
            }
          }

          if (curSize == 0) {
            return emptySet();
          }
          if (changed) {
            RegexRef<L> acc = std::move(arms[0]);
            for (std::size_t i = 1; i < curSize; ++i) {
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

  static bool collectUnionArmPtrs(const RegexRef<L> &r,
                                  const RegexRef<L> **out, std::size_t &count,
                                  std::size_t maxArms) {
    if (r->getKind() == RegexKind::Union) {
      const auto *u = static_cast<const Union<L> *>(r.get());
      return collectUnionArmPtrs(u->getFirst(), out, count, maxArms) &&
             collectUnionArmPtrs(u->getSecond(), out, count, maxArms);
    }
    if (count >= maxArms) {
      return false;
    }
    out[count++] = &r;
    return true;
  }

  struct FactorPtrBuf {
    static constexpr std::size_t kInlineCap = 64;
    std::array<const RegexRef<L> *, kInlineCap> inlineBuf;
    std::vector<const RegexRef<L> *> heapBuf;
    std::size_t count = 0;

    bool push(const RegexRef<L> *p, std::size_t maxFactors) {
      if (count >= maxFactors)
        return false;
      if (heapBuf.empty()) {
        if (count < kInlineCap) {
          inlineBuf[count++] = p;
          return true;
        }
        heapBuf.reserve(kInlineCap * 2);
        heapBuf.assign(inlineBuf.begin(), inlineBuf.end());
      }
      heapBuf.push_back(p);
      ++count;
      return true;
    }

    const RegexRef<L> *const *data() const noexcept {
      return heapBuf.empty() ? inlineBuf.data() : heapBuf.data();
    }
    std::size_t size() const noexcept { return count; }
  };

  static bool collectConcatFactorPtrs(const RegexRef<L> &r, FactorPtrBuf &out,
                                      std::size_t maxFactors) {
    if (r->getKind() == RegexKind::Concatenation) {
      const auto *c = static_cast<const Concatenation<L> *>(r.get());
      return collectConcatFactorPtrs(c->getFirst(), out, maxFactors) &&
             collectConcatFactorPtrs(c->getSecond(), out, maxFactors);
    }
    if (r->getKind() != RegexKind::Epsilon) {
      return out.push(&r, maxFactors);
    }
    return true;
  }

  static RegexRef<L> concatFromPtrSlice(const RegexRef<L> *const *ptrs,
                                        std::size_t begin, std::size_t end) {
    if (begin >= end) {
      return epsilon();
    }
    RegexRef<L> acc = *ptrs[begin];
    for (std::size_t i = begin + 1; i < end; ++i) {
      acc = simplifiedConcatenation(std::move(acc), *ptrs[i]);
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
        (leftA->fastHash() == leftB->fastHash() && leftA->equals(*leftB));
    bool suffixMatch = false;
    if (!prefixMatch) {
      const IRegex<L> *rightA = lastNonEpsilon(a.get());
      const IRegex<L> *rightB = lastNonEpsilon(b.get());
      if (!rightA || !rightB) {
        return nullptr;
      }
      suffixMatch =
          (rightA == rightB) ||
          (rightA->fastHash() == rightB->fastHash() && rightA->equals(*rightB));
      if (!suffixMatch) {
        return nullptr;
      }
    }

    FactorPtrBuf va;
    FactorPtrBuf vb;
    constexpr std::size_t kMaxFactors = 512;
    if (!collectConcatFactorPtrs(a, va, kMaxFactors) ||
        !collectConcatFactorPtrs(b, vb, kMaxFactors)) {
      // Fallback to O(1) immediate-child check on giant spines.
      if (a->getKind() == RegexKind::Concatenation &&
          b->getKind() == RegexKind::Concatenation) {
        const auto *ca = static_cast<const Concatenation<L> *>(a.get());
        const auto *cb = static_cast<const Concatenation<L> *>(b.get());
        if (ca->getFirst() == cb->getFirst() ||
            ca->getFirst()->equals(*cb->getFirst())) {
          return simplifiedConcatenation(
              ca->getFirst(),
              simplifiedUnion(ca->getSecond(), cb->getSecond()));
        }
        if (ca->getSecond() == cb->getSecond() ||
            ca->getSecond()->equals(*cb->getSecond())) {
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
    const RegexRef<L> *const *pa = va.data();
    const RegexRef<L> *const *pb = vb.data();

    if (prefixMatch) {
      std::size_t pref = 1;
      while (pref < minLen &&
             (*pa[pref] == *pb[pref] || (*pa[pref])->equals(**pb[pref]))) {
        ++pref;
      }
      RegexRef<L> prefix = concatFromPtrSlice(pa, 0, pref);
      RegexRef<L> remA = concatFromPtrSlice(pa, pref, va.size());
      RegexRef<L> remB = concatFromPtrSlice(pb, pref, vb.size());
      return simplifiedConcatenation(
          std::move(prefix),
          simplifiedUnion(std::move(remA), std::move(remB)));
    }

    std::size_t suf = 1;
    while (suf < minLen &&
           (*pa[va.size() - 1 - suf] == *pb[vb.size() - 1 - suf] ||
            (*pa[va.size() - 1 - suf])->equals(**pb[vb.size() - 1 - suf]))) {
      ++suf;
    }
    RegexRef<L> remA = concatFromPtrSlice(pa, 0, va.size() - suf);
    RegexRef<L> remB = concatFromPtrSlice(pb, 0, vb.size() - suf);
    RegexRef<L> suffix = concatFromPtrSlice(pa, va.size() - suf, va.size());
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


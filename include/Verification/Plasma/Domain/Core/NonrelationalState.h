//===-- Verification/Plasma/Domain/Core/NonrelationalState.h ----------------===//
//
// State as sparse map from variables to non-relational abstract values.
// Missing keys denote Top; an explicit isBottom_ flag represents Bottom.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Value.h"

#include "Verification/Plasma/Domain/Core/DomainTransform.h"

#include <map>
#include <optional>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace nonrelational_detail {

template <typename V, typename = void>
struct IsNonrelationalValue : std::false_type {};

template <typename V>
struct IsNonrelationalValue<
    V, std::void_t<decltype(std::declval<const V &>().join(
                       std::declval<const V &>())),
                   decltype(std::declval<const V &>().widen(
                       std::declval<const V &>())),
                   decltype(std::declval<const V &>().isTop()),
                   decltype(std::declval<const V &>().isBottom())>>
    : std::integral_constant<
          bool,
          std::is_same<decltype(std::declval<const V &>().join(
                           std::declval<const V &>())),
                       V>::value &&
              std::is_same<decltype(std::declval<const V &>().widen(
                               std::declval<const V &>())),
                           V>::value &&
              std::is_same<decltype(std::declval<const V &>().isTop()),
                           bool>::value &&
              std::is_same<decltype(std::declval<const V &>().isBottom()),
                           bool>::value> {};

template <typename V, typename = void> struct HasMeet : std::false_type {};
template <typename V>
struct HasMeet<V, std::void_t<decltype(std::declval<const V &>().meet(
                      std::declval<const V &>()))>> : std::true_type {};

template <typename V, typename = void> struct HasIntersect : std::false_type {};
template <typename V>
struct HasIntersect<
    V, std::void_t<decltype(std::declval<const V &>().intersect(
           std::declval<const V &>()))>> : std::true_type {};

template <typename V, typename = void> struct HasLeq : std::false_type {};
template <typename V>
struct HasLeq<V, std::void_t<decltype(std::declval<const V &>().leq(
                     std::declval<const V &>()))>> : std::true_type {};

template <typename V> V defaultMeet(const V &a, const V &b) {
  if constexpr (HasMeet<V>::value) {
    return a.meet(b);
  } else {
    static_assert(HasIntersect<V>::value,
                  "Value type must provide meet(rhs) or intersect(rhs)");
    return a.intersect(b);
  }
}

} // namespace nonrelational_detail

template <typename V> class NonrelationalState {
  static_assert(nonrelational_detail::IsNonrelationalValue<V>::value,
                "NonrelationalState<V> requires V to provide join, widen, "
                "isTop, and isBottom");

public:
  using Value = V;
  using Map = std::unordered_map<const llvm::Value *, V>;

  NonrelationalState() = default;
  explicit NonrelationalState(bool isBot) : isBottom_(isBot) {}
  explicit NonrelationalState(Map m) {
    for (auto &entry : m) {
      if (!entry.first) {
        continue;
      }
      if (entry.second.isBottom()) {
        isBottom_ = true;
        map_.clear();
        return;
      }
      if (!entry.second.isTop()) {
        map_.emplace(entry.first, std::move(entry.second));
      }
    }
  }

  static NonrelationalState top() { return NonrelationalState(false); }
  static NonrelationalState bottom() { return NonrelationalState(true); }

  bool isBottom() const {
    if (isBottom_) {
      return true;
    }
    for (const auto &p : map_) {
      if (p.second.isBottom()) {
        return true;
      }
    }
    return false;
  }

  bool isTop() const {
    if (isBottom()) {
      return false;
    }
    for (const auto &p : map_) {
      if (!p.second.isTop()) {
        return false;
      }
    }
    return true;
  }

  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      map_.clear();
    }
  }

  const Map &getMap() const { return map_; }
  Map &getMap() { return map_; }

  std::optional<V> get(const llvm::Value *v) const {
    if (isBottom_ || !v) {
      return std::nullopt;
    }
    auto it = map_.find(v);
    if (it == map_.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  void set(const llvm::Value *v, V val) {
    if (!v || isBottom_) {
      return;
    }
    if (val.isBottom()) {
      isBottom_ = true;
      map_.clear();
      return;
    }
    if (val.isTop()) {
      map_.erase(v);
    } else {
      map_[v] = std::move(val);
    }
  }

  void forget(const llvm::Value *v) {
    if (!v || isBottom_) {
      return;
    }
    map_.erase(v);
  }

  void forget(const std::vector<const llvm::Value *> &vars) {
    if (isBottom_) {
      return;
    }
    for (const llvm::Value *v : vars) {
      if (v) {
        map_.erase(v);
      }
    }
  }

  void project(const std::set<const llvm::Value *> &keep) {
    if (isBottom_) {
      return;
    }
    for (auto it = map_.begin(); it != map_.end();) {
      if (!llvm::isa<llvm::Constant>(it->first) && keep.count(it->first) == 0) {
        it = map_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names) {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom_ || names.empty()) {
      return;
    }
    Map snapshot;
    for (const auto &entry : names) {
      auto it = map_.find(entry.first);
      if (it != map_.end() && !it->second.isTop()) {
        snapshot.emplace(entry.first, it->second);
      }
      map_.erase(entry.first);
      map_.erase(entry.second);
    }
    for (const auto &entry : names) {
      auto it = snapshot.find(entry.first);
      if (it != snapshot.end()) {
        set(entry.second, it->second);
      }
    }
  }

  void expand(const llvm::Value *var, const llvm::Value *newVar) {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom_ || var == newVar) {
      return;
    }
    map_.erase(newVar);
    auto it = map_.find(var);
    if (it != map_.end() && !it->second.isTop()) {
      set(newVar, it->second);
    }
  }

  void minimize() {
    if (isBottom_) {
      map_.clear();
      return;
    }
    domain_transform::pruneExplicitTop(
        map_, [](const V &v) { return v.isTop(); });
  }

  NonrelationalState join(const NonrelationalState &other) const {
    if (isBottom()) {
      return other;
    }
    if (other.isBottom()) {
      return *this;
    }
    NonrelationalState r;
    for (const auto &p : map_) {
      const auto *var = p.first;
      const auto &val = p.second;
      auto o = other.map_.find(var);
      // Absent key denotes Top; join(val, Top) == Top (omitted).
      if (o == other.map_.end()) {
        continue;
      }
      V j = val.join(o->second);
      if (!j.isTop()) {
        r.map_[var] = std::move(j);
      }
    }
    return r;
  }

  NonrelationalState widen(const NonrelationalState &other) const {
    if (isBottom()) {
      return other;
    }
    if (other.isBottom()) {
      return *this;
    }
    NonrelationalState r;
    for (const auto &p : map_) {
      const auto *var = p.first;
      const auto &val = p.second;
      auto o = other.map_.find(var);
      // Absent key denotes Top; widen(val, Top) == Top (omitted).
      if (o == other.map_.end()) {
        continue;
      }
      V w = val.widen(o->second);
      if (!w.isTop()) {
        r.map_[var] = std::move(w);
      }
    }
    return r;
  }

  template <typename ValMeet>
  NonrelationalState meet(const NonrelationalState &other,
                          ValMeet &&valMeet) const {
    if (isBottom() || other.isBottom()) {
      return bottom();
    }
    NonrelationalState r;
    for (const auto &p : map_) {
      auto o = other.map_.find(p.first);
      if (o == other.map_.end()) {
        if (!p.second.isTop()) {
          r.map_[p.first] = p.second;
        }
      } else {
        V m = valMeet(p.second, o->second);
        if (m.isBottom()) {
          return bottom();
        }
        if (!m.isTop()) {
          r.map_[p.first] = std::move(m);
        }
      }
    }
    for (const auto &p : other.map_) {
      if (map_.find(p.first) == map_.end() && !p.second.isTop()) {
        r.map_[p.first] = p.second;
      }
    }
    return r;
  }

  NonrelationalState meet(const NonrelationalState &other) const {
    return meet(other, [](const V &a, const V &b) {
      return nonrelational_detail::defaultMeet(a, b);
    });
  }

  template <typename ValNarrow>
  NonrelationalState narrow(const NonrelationalState &other,
                            ValNarrow &&valNarrow) const {
    if (isBottom() || other.isBottom()) {
      return bottom();
    }
    NonrelationalState r;
    for (const auto &p : map_) {
      auto o = other.map_.find(p.first);
      if (o == other.map_.end()) {
        if (!p.second.isTop()) {
          r.map_[p.first] = p.second;
        }
      } else {
        V n = valNarrow(p.second, o->second);
        if (n.isBottom()) {
          return bottom();
        }
        if (!n.isTop()) {
          r.map_[p.first] = std::move(n);
        }
      }
    }
    for (const auto &p : other.map_) {
      if (map_.find(p.first) == map_.end() && !p.second.isTop()) {
        r.map_[p.first] = p.second;
      }
    }
    return r;
  }

  NonrelationalState narrow(const NonrelationalState &other) const {
    return narrow(other,
                  [](const V &a, const V &b) { return a.narrow(b); });
  }

  template <typename ValLeq>
  bool leq(const NonrelationalState &other, ValLeq &&valLeq) const {
    if (isBottom()) {
      return true;
    }
    if (other.isBottom()) {
      return false;
    }
    for (const auto &p : other.map_) {
      if (p.second.isTop()) {
        continue;
      }
      auto it = map_.find(p.first);
      if (it == map_.end()) {
        return false;
      }
      if (!valLeq(it->second, p.second)) {
        return false;
      }
    }
    return true;
  }

  bool leq(const NonrelationalState &other) const {
    static_assert(nonrelational_detail::HasLeq<V>::value,
                  "Value type must provide leq(rhs), or use leq(other, pred)");
    return leq(other, [](const V &a, const V &b) { return a.leq(b); });
  }

  bool operator==(const NonrelationalState &other) const {
    const bool aBot = isBottom();
    const bool bBot = other.isBottom();
    if (aBot || bBot) {
      return aBot == bBot;
    }
    std::size_t aCount = 0;
    for (const auto &p : map_) {
      if (p.second.isTop()) {
        continue;
      }
      ++aCount;
      auto o = other.map_.find(p.first);
      if (o == other.map_.end() || !(p.second == o->second)) {
        return false;
      }
    }
    std::size_t bCount = 0;
    for (const auto &p : other.map_) {
      if (!p.second.isTop()) {
        ++bCount;
      }
    }
    return aCount == bCount;
  }

  bool operator!=(const NonrelationalState &other) const {
    return !(*this == other);
  }

private:
  bool isBottom_ = false;
  Map map_;
};

} // namespace plasma
} // namespace lotus

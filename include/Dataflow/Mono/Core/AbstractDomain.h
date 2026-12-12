#pragma once

#include <type_traits>
#include <utility>

namespace mono {

template <typename ValueT> struct LegacyProblemDomain {
  using value_type = ValueT;
  static constexpr bool is_legacy = true;

  value_type bottom() const { return {}; }
  value_type join(const value_type &Lhs, const value_type &) const {
    return Lhs;
  }
  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return Lhs == Rhs;
  }
  value_type widen(const value_type &, const value_type &NewValue) const {
    return NewValue;
  }
};

namespace detail {

template <typename ContainerT, typename = void>
struct HasUnionWith : std::false_type {};
template <typename ContainerT>
struct HasUnionWith<
    ContainerT, std::void_t<decltype(std::declval<ContainerT &>().unionWith(
                    std::declval<const ContainerT &>()))>> : std::true_type {};

template <typename ContainerT, typename = void>
struct HasIntersectWith : std::false_type {};
template <typename ContainerT>
struct HasIntersectWith<
    ContainerT, std::void_t<decltype(std::declval<ContainerT &>().intersectWith(
                    std::declval<const ContainerT &>()))>> : std::true_type {};

template <typename ContainerT>
typename std::enable_if<HasUnionWith<ContainerT>::value, ContainerT>::type
unionContainers(const ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs == &Rhs) {
    return Lhs;
  }
  if (Lhs.size() < Rhs.size()) {
    ContainerT Out = Rhs;
    Out.unionWith(Lhs);
    return Out;
  }
  ContainerT Out = Lhs;
  Out.unionWith(Rhs);
  return Out;
}

template <typename ContainerT>
typename std::enable_if<!HasUnionWith<ContainerT>::value, ContainerT>::type
unionContainers(const ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs == &Rhs) {
    return Lhs;
  }
  if (Lhs.size() < Rhs.size()) {
    ContainerT Out = Rhs;
    Out.insert(Lhs.begin(), Lhs.end());
    return Out;
  }
  ContainerT Out = Lhs;
  Out.insert(Rhs.begin(), Rhs.end());
  return Out;
}

template <typename ContainerT>
typename std::enable_if<HasIntersectWith<ContainerT>::value, ContainerT>::type
intersectContainers(const ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs == &Rhs) {
    return Lhs;
  }
  ContainerT Out = Lhs;
  Out.intersectWith(Rhs);
  return Out;
}

template <typename ContainerT>
typename std::enable_if<!HasIntersectWith<ContainerT>::value, ContainerT>::type
intersectContainers(const ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs == &Rhs) {
    return Lhs;
  }
  ContainerT Out;
  if (Lhs.empty() || Rhs.empty()) {
    return Out;
  }
  const ContainerT &Small = Lhs.size() <= Rhs.size() ? Lhs : Rhs;
  const ContainerT &Large = Lhs.size() <= Rhs.size() ? Rhs : Lhs;
  for (const auto &Value : Small) {
    if (Large.count(Value) != 0) {
      Out.emplace_hint(Out.end(), Value);
    }
  }
  return Out;
}

template <typename ContainerT>
typename std::enable_if<HasUnionWith<ContainerT>::value, void>::type
unionInPlace(ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs != &Rhs) {
    Lhs.unionWith(Rhs);
  }
}

template <typename ContainerT>
typename std::enable_if<!HasUnionWith<ContainerT>::value, void>::type
unionInPlace(ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs != &Rhs) {
    Lhs.insert(Rhs.begin(), Rhs.end());
  }
}

template <typename ContainerT>
typename std::enable_if<HasIntersectWith<ContainerT>::value, void>::type
intersectInPlace(ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs != &Rhs) {
    Lhs.intersectWith(Rhs);
  }
}

template <typename ContainerT>
typename std::enable_if<!HasIntersectWith<ContainerT>::value, void>::type
intersectInPlace(ContainerT &Lhs, const ContainerT &Rhs) {
  if (&Lhs != &Rhs) {
    Lhs = intersectContainers(Lhs, Rhs);
  }
}

} // namespace detail

template <typename ContainerT> struct UnionDomain {
  using value_type = ContainerT;
  static constexpr bool is_legacy = false;

  value_type bottom() const { return {}; }

  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    return detail::unionContainers(Lhs, Rhs);
  }

  void joinInPlace(value_type &Lhs, const value_type &Rhs) const {
    detail::unionInPlace(Lhs, Rhs);
  }

  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return Lhs == Rhs;
  }

  value_type widen(const value_type &, const value_type &NewValue) const {
    return NewValue;
  }
};

template <typename ContainerT> class IntersectionDomain {
public:
  using value_type = ContainerT;
  static constexpr bool is_legacy = false;

  IntersectionDomain() = default;
  explicit IntersectionDomain(value_type Universe)
      : Universe(std::move(Universe)) {}

  void setUniverse(value_type NewUniverse) {
    Universe = std::move(NewUniverse);
  }

  const value_type &universe() const { return Universe; }
  value_type bottom() const { return Universe; }

  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    return detail::intersectContainers(Lhs, Rhs);
  }

  void joinInPlace(value_type &Lhs, const value_type &Rhs) const {
    detail::intersectInPlace(Lhs, Rhs);
  }

  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return Lhs == Rhs;
  }

  value_type widen(const value_type &, const value_type &NewValue) const {
    return NewValue;
  }

private:
  value_type Universe;
};

template <typename DomainT, typename = void>
struct IsMonoAbstractDomain : std::false_type {};

template <typename DomainT>
struct IsMonoAbstractDomain<
    DomainT,
    std::void_t<typename DomainT::value_type,
                decltype(std::declval<const DomainT &>().bottom()),
                decltype(std::declval<const DomainT &>().join(
                    std::declval<const typename DomainT::value_type &>(),
                    std::declval<const typename DomainT::value_type &>())),
                decltype(std::declval<const DomainT &>().equal(
                    std::declval<const typename DomainT::value_type &>(),
                    std::declval<const typename DomainT::value_type &>()))>>
    : std::true_type {};

} // namespace mono

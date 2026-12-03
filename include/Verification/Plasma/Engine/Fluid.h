//===-- Verification/Plasma/Engine/Fluid.h ----------------------------------===//
//
// Fluid abstraction policies and wrappers for Plasma interpreters.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/PlasmaStats.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <utility>

namespace lotus {
namespace plasma {

template <typename StateT> class IFluid {
public:
  virtual ~IFluid() = default;
  virtual bool shallBeAbstracted(const StateT &state) const = 0;
};

template <typename StateT> class AlwaysFluid final : public IFluid<StateT> {
public:
  bool shallBeAbstracted(const StateT &state) const override {
    (void)state;
    return true;
  }
};

template <typename StateT> class NeverFluid final : public IFluid<StateT> {
public:
  bool shallBeAbstracted(const StateT &state) const override {
    (void)state;
    return false;
  }
};

template <typename StateT> class SizeLimitFluid final : public IFluid<StateT> {
public:
  using SizeFn = std::function<std::size_t(const StateT &)>;

  /// Single limit (dag size). Use sizeFn(state) > limit; negative limit
  /// disables.
  SizeLimitFluid(std::ptrdiff_t maxDagSize, SizeFn sizeFn)
      : maxDagSize_(maxDagSize), sizeFn_(std::move(sizeFn)) {}

  SizeLimitFluid(std::ptrdiff_t maxDagSize, SizeFn sizeFn,
                 std::ptrdiff_t maxDisjuncts,
                 std::function<std::size_t(const StateT &)> disjunctFn)
      : maxDagSize_(maxDagSize), sizeFn_(std::move(sizeFn)),
        maxDisjuncts_(maxDisjuncts), disjunctFn_(std::move(disjunctFn)) {}

  bool shallBeAbstracted(const StateT &state) const override {
    if (maxDagSize_ >= 0 && sizeFn_ &&
        sizeFn_(state) > static_cast<std::size_t>(maxDagSize_))
      return true;
    if (maxDisjuncts_ >= 0 && disjunctFn_ &&
        disjunctFn_(state) > static_cast<std::size_t>(maxDisjuncts_))
      return true;
    return false;
  }

private:
  std::ptrdiff_t maxDagSize_ = -1;
  SizeFn sizeFn_;
  std::ptrdiff_t maxDisjuncts_ = -1;
  std::function<std::size_t(const StateT &)> disjunctFn_;
};

template <typename StateT>
class LogSizeWrapperFluid final : public IFluid<StateT> {
public:
  using SizeFn = std::function<std::size_t(const StateT &)>;
  using LogFn =
      std::function<void(const StateT &, std::size_t dagSize,
                         std::size_t disjuncts, bool abstractionApplied)>;

  explicit LogSizeWrapperFluid(IFluid<StateT> &inner) : inner_(inner) {}

  LogSizeWrapperFluid(IFluid<StateT> &inner, std::optional<SizeFn> sizeFn,
                      std::optional<SizeFn> disjunctFn,
                      std::optional<LogFn> logFn)
      : inner_(inner), sizeFn_(std::move(sizeFn)),
        disjunctFn_(std::move(disjunctFn)), logFn_(std::move(logFn)) {}

  bool shallBeAbstracted(const StateT &state) const override {
    std::size_t dagSize = sizeFn_ ? (*sizeFn_)(state) : 0;
    std::size_t disjuncts = disjunctFn_ ? (*disjunctFn_)(state) : 0;
    bool result = inner_.shallBeAbstracted(state);
    if (logFn_)
      (*logFn_)(state, dagSize, disjuncts, result);
    return result;
  }

private:
  IFluid<StateT> &inner_;
  std::optional<SizeFn> sizeFn_;
  std::optional<SizeFn> disjunctFn_;
  std::optional<LogFn> logFn_;
};

template <typename StateT>
class StatsWrapperFluid final : public IFluid<StateT> {
public:
  StatsWrapperFluid(PlasmaStats &stats, IFluid<StateT> &inner)
      : stats_(stats), inner_(inner) {}

  bool shallBeAbstracted(const StateT &state) const override {
    stats_.increment(PlasmaStats::Key::FLUID_QUERIES);
    stats_.start(PlasmaStats::Key::FLUID_QUERY_TIME);
    bool result = inner_.shallBeAbstracted(state);
    stats_.stop(PlasmaStats::Key::FLUID_QUERY_TIME);
    if (result)
      stats_.increment(PlasmaStats::Key::FLUID_YES_ANSWERS);
    return result;
  }

private:
  PlasmaStats &stats_;
  IFluid<StateT> &inner_;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/PlasmaSymAbs.h"
extern template class lotus::plasma::NeverFluid<bool>;
extern template class lotus::plasma::NeverFluid<lotus::plasma::SymAbsState>;

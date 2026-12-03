//===-- Verification/Plasma/Fluid/LogSizeWrapperFluid.h ---------------------===//
//
// Fluid wrapper that logs size before delegating.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Fluid/IFluid.h"

#include <cstddef>
#include <functional>
#include <optional>

namespace lotus {
namespace plasma {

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

} // namespace plasma
} // namespace lotus


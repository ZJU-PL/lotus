#pragma once

#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/SeaDsaRegions.h"
#include "Verification/Plasma/Support/Transition.h"

#include <optional>
#include <type_traits>

namespace lotus::plasma {

inline std::optional<int64_t> invariantScalar(const HeapRegionOracle *oracle,
                                              const llvm::LoadInst &load) {
  if (const auto *value = oracle ? oracle->invariantGlobalLoad(load) : nullptr)
    return value->getBitWidth() == 1 ? int64_t(!value->isZero())
                                     : value->getSExtValue();
  return std::nullopt;
}

/// Project actual memory into a callee's region namespace and import its
/// outputs back into the caller's. Missing keys stand for top, never zero.
/// Projection and merging are parallel copies, not stores: multiple exact
/// constraints and different smashed widths may describe a single field.
class RegionCallFrame {
public:
  using Key = symabs_ai::RegionKey;
  RegionCallFrame(const HeapRegionOracle *oracle, const Transition &t);

  const SeaDsaRegions::CallInterface *interface() const { return bindings_; }
  std::optional<uint32_t> calleeId(uint32_t actual) const;
  std::optional<uint32_t> callerId(uint32_t formal) const;
  PointerAbstractValue toCallee(const PointerAbstractValue &value) const;
  PointerAbstractValue toCaller(const PointerAbstractValue &value) const;

  /// Unused / new slots have no input. Read-only slots have no output:
  /// restore the corresponding actual cell, even if the summary lost it.
  std::optional<Key> inputKey(Key actual) const;
  std::optional<Key> outputKey(Key formal) const;
  bool preserved(Key actual) const;

  template <typename Memory>
  void project(const Memory &caller, Memory &result) const {
    result.clear();
    result.copyMappedFrom(caller, [&](Key k) { return inputKey(k); },
         [&](const auto &v) { return translate(v, true); });
  }

  template <typename Memory>
  void merge(const Memory &caller, const Memory &summary, Memory &result) const {
    result.clear();
    result.copyMappedFrom(summary, [&](Key k) { return outputKey(k); },
         [&](const auto &v) { return translate(v, false); });
    result.copyMappedFrom(caller,
         [&](Key k) -> std::optional<Key> {
           return preserved(k) ? std::optional<Key>(k) : std::nullopt;
         },
         [](const auto &v) { return v; });
  }

  template <typename Set>
  void projectZeros(const Set &caller, Set &result) const {
    result.clear();
    for (uint32_t id : caller)
      if (auto mapped = inputKey({id, -1, 0, true}))
        result.insert(mapped->regionId);
  }

  template <typename Set>
  void mergeZeros(const Set &caller, const Set &summary, Set &result) const {
    result.clear();
    for (uint32_t id : summary)
      if (auto mapped = outputKey({id, -1, 0, true}))
        result.insert(mapped->regionId);
    for (uint32_t id : caller)
      if (preserved({id, -1, 0, true}))
        result.insert(id);
  }

private:
  const HeapRegionOracle *oracle_;
  const llvm::Function *caller_;
  const llvm::Function *callee_;
  const SeaDsaRegions::CallInterface *bindings_ = nullptr;
  const symabs_ai::FunctionMemoryFootprint *footprint_ = nullptr;
  bool missingMapping_ = false;

  std::optional<Key> mapKey(Key key, bool toCallee) const;
  std::optional<uint32_t> mapId(uint32_t id, bool toCallee) const;
  PointerAbstractValue mapPointer(const PointerAbstractValue &value,
                                  bool toCallee) const;
  template <typename T> T translate(const T &value, bool toCallee) const {
    if constexpr (std::is_same_v<T, PointerAbstractValue>)
      return mapPointer(value, toCallee);
    else
      return value;
  }
};

} // namespace lotus::plasma

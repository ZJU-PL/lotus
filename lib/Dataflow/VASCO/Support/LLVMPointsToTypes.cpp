#include "Dataflow/VASCO/Support/LLVMPointsToTypes.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace vasco {
namespace llvmir {

namespace {

const MemoryLocationSet &emptyLocationSet() {
  static const MemoryLocationSet Empty;
  return Empty;
}

const PointsToGraph::RootMap &emptyRootMap() {
  static const PointsToGraph::RootMap Empty;
  return Empty;
}

const PointsToGraph::MemoryMap &emptyMemoryMap() {
  static const PointsToGraph::MemoryMap Empty;
  return Empty;
}

const MemoryLocation &globalSummaryLocation() {
  static const MemoryLocation Summary =
      MemoryLocation::summary(PointsToObject::summary());
  return Summary;
}

std::size_t hashLocationSet(const MemoryLocationSet &Set) noexcept {
  std::size_t Seed = Set.size();
  for (const auto &Loc : Set) {
    Seed = detail::combineHash(Seed, Loc.hash());
  }
  return Seed;
}

template <typename MapT>
std::size_t computeMapHash(const MapT &Map) noexcept {
  std::size_t Seed = Map.size();
  for (const auto &Entry : Map) {
    Seed = detail::combineHash(Seed, Entry.first.hash());
    Seed = detail::combineHash(Seed, hashLocationSet(Entry.second));
  }
  return Seed;
}

bool setContainsAll(const MemoryLocationSet &Sup,
                    const MemoryLocationSet &Sub) {
  if (Sub.empty()) {
    return true;
  }
  if (Sub.size() > Sup.size()) {
    return false;
  }
  return std::includes(Sup.begin(), Sup.end(), Sub.begin(), Sub.end());
}

template <typename MapT>
bool isMapSubset(const MapT &Sup, const MapT &Sub) {
  if (Sub.empty()) {
    return true;
  }
  if (Sub.size() > Sup.size()) {
    return false;
  }

  if (Sub.size() * 4 < Sup.size()) {
    for (const auto &Entry : Sub) {
      if (Entry.second.empty()) {
        continue;
      }
      auto It = Sup.find(Entry.first);
      if (It == Sup.end() || !setContainsAll(It->second, Entry.second)) {
        return false;
      }
    }
    return true;
  }

  auto SupIt = Sup.begin();
  for (const auto &Entry : Sub) {
    if (Entry.second.empty()) {
      continue;
    }
    while (SupIt != Sup.end() && SupIt->first < Entry.first) {
      ++SupIt;
    }
    if (SupIt == Sup.end() || !(SupIt->first == Entry.first) ||
        !setContainsAll(SupIt->second, Entry.second)) {
      return false;
    }
    ++SupIt;
  }
  return true;
}

template <typename MapT>
void mergeMapsInPlace(MapT &Dst, const MapT &Src) {
  if (Src.size() * 4 < Dst.size()) {
    for (const auto &Entry : Src) {
      if (Entry.second.empty()) {
        continue;
      }
      auto [It, Inserted] = Dst.try_emplace(Entry.first, Entry.second);
      if (!Inserted) {
        It->second.insert(Entry.second.begin(), Entry.second.end());
      }
    }
    return;
  }

  auto DstIt = Dst.begin();
  for (const auto &Entry : Src) {
    if (Entry.second.empty()) {
      continue;
    }
    while (DstIt != Dst.end() && DstIt->first < Entry.first) {
      ++DstIt;
    }
    if (DstIt != Dst.end() && DstIt->first == Entry.first) {
      DstIt->second.insert(Entry.second.begin(), Entry.second.end());
      ++DstIt;
    } else {
      DstIt = Dst.emplace_hint(DstIt, Entry.first, Entry.second);
      ++DstIt;
    }
  }
}

} // namespace

const PointsToGraph::RootMap &PointsToGraph::getRoots() const {
  return Roots ? Roots->Data : emptyRootMap();
}

const PointsToGraph::MemoryMap &PointsToGraph::getMemory() const {
  return Memory ? Memory->Data : emptyMemoryMap();
}

PointsToGraph::RootMap &PointsToGraph::ensureUniqueRoots() {
  if (!Roots) {
    Roots = std::make_shared<SharedRootMap>();
  } else if (Roots.use_count() > 1) {
    Roots = std::make_shared<SharedRootMap>(*Roots);
  } else {
    Roots->HashValid.store(false, std::memory_order_relaxed);
  }
  return Roots->Data;
}

PointsToGraph::MemoryMap &PointsToGraph::ensureUniqueMemory() {
  if (!Memory) {
    Memory = std::make_shared<SharedMemoryMap>();
  } else if (Memory.use_count() > 1) {
    Memory = std::make_shared<SharedMemoryMap>(*Memory);
  } else {
    Memory->HashValid.store(false, std::memory_order_relaxed);
  }
  return Memory->Data;
}

const MemoryLocationSet &
PointsToGraph::pointsTo(const PointsToValue &Value) const {
  if (!Roots) {
    return emptyLocationSet();
  }
  auto It = Roots->Data.find(Value);
  if (It == Roots->Data.end()) {
    return emptyLocationSet();
  }
  return It->second;
}

const MemoryLocationSet &
PointsToGraph::load(const MemoryLocation &Location) const {
  if (!Memory) {
    return emptyLocationSet();
  }
  auto It = Memory->Data.find(Location);
  if (It == Memory->Data.end()) {
    return emptyLocationSet();
  }
  return It->second;
}

void PointsToGraph::assign(const PointsToValue &Value,
                           const MemoryLocationSet &Targets) {
  if (Targets.empty()) {
    erase(Value);
    return;
  }
  if (Roots) {
    auto It = Roots->Data.find(Value);
    if (It != Roots->Data.end() && It->second == Targets) {
      return;
    }
  }
  ensureUniqueRoots()[Value] = Targets;
}

void PointsToGraph::erase(const PointsToValue &Value) {
  if (!Roots || Roots->Data.find(Value) == Roots->Data.end()) {
    return;
  }
  auto &Map = ensureUniqueRoots();
  Map.erase(Value);
  if (Map.empty()) {
    Roots.reset();
  }
}

void PointsToGraph::clearReturnValue() { erase(PointsToValue::returnValue()); }

void PointsToGraph::store(const MemoryLocation &Location,
                          const MemoryLocationSet &Targets, bool StrongUpdate) {
  if (StrongUpdate) {
    if (Targets.empty()) {
      if (!Memory || Memory->Data.find(Location) == Memory->Data.end()) {
        return;
      }
      auto &Map = ensureUniqueMemory();
      Map.erase(Location);
      if (Map.empty()) {
        Memory.reset();
      }
      return;
    }
    if (Memory) {
      auto It = Memory->Data.find(Location);
      if (It != Memory->Data.end() && It->second == Targets) {
        return;
      }
    }
    ensureUniqueMemory()[Location] = Targets;
    return;
  }

  if (Targets.empty()) {
    return;
  }

  if (Memory) {
    auto It = Memory->Data.find(Location);
    if (It != Memory->Data.end() && setContainsAll(It->second, Targets)) {
      return;
    }
  }

  auto &Map = ensureUniqueMemory();
  auto [It, Inserted] = Map.try_emplace(Location, Targets);
  if (!Inserted) {
    It->second.insert(Targets.begin(), Targets.end());
  }
}

void PointsToGraph::summarizeObject(const PointsToObject &Object) {
  const auto &SummaryLoc = globalSummaryLocation();
  const auto ObjSummaryLoc = MemoryLocation::summary(Object);
  const auto RangeBeginKey =
      MemoryLocation::exact(Object, std::numeric_limits<std::int64_t>::min());

  if (Memory) {
    bool NeedsMutation = false;
    bool SawObjSummary = false;
    for (auto It = Memory->Data.lower_bound(RangeBeginKey);
         It != Memory->Data.end() && It->first.Object == Object; ++It) {
      if (It->first == ObjSummaryLoc) {
        SawObjSummary = true;
      }
      if (It->second.find(SummaryLoc) == It->second.end()) {
        NeedsMutation = true;
        break;
      }
    }
    if (!NeedsMutation && SawObjSummary) {
      return;
    }
  }

  auto &Map = ensureUniqueMemory();
  for (auto It = Map.lower_bound(RangeBeginKey);
       It != Map.end() && It->first.Object == Object; ++It) {
    It->second.insert(SummaryLoc);
  }
  Map[ObjSummaryLoc].insert(SummaryLoc);
}

void PointsToGraph::unionRootsFrom(const PointsToGraph &Other) {
  if (this == &Other || !Other.Roots || Roots == Other.Roots) {
    return;
  }
  if (!Roots) {
    Roots = Other.Roots;
    return;
  }
  if (Roots.use_count() > 1 && isMapSubset(Roots->Data, Other.Roots->Data)) {
    return;
  }
  mergeMapsInPlace(ensureUniqueRoots(), Other.Roots->Data);
}

void PointsToGraph::unionMemoryFrom(const PointsToGraph &Other) {
  if (this == &Other || !Other.Memory || Memory == Other.Memory) {
    return;
  }
  if (!Memory) {
    Memory = Other.Memory;
    return;
  }
  if (Memory.use_count() > 1 && isMapSubset(Memory->Data, Other.Memory->Data)) {
    return;
  }
  mergeMapsInPlace(ensureUniqueMemory(), Other.Memory->Data);
}

void PointsToGraph::unionWith(const PointsToGraph &Other) {
  unionRootsFrom(Other);
  unionMemoryFrom(Other);
}

std::size_t PointsToGraph::hash() const {
  std::size_t RootHash = 0;
  if (Roots) {
    if (Roots->HashValid.load(std::memory_order_acquire)) {
      RootHash = Roots->CachedHash.load(std::memory_order_relaxed);
    } else {
      RootHash = computeMapHash(Roots->Data);
      Roots->CachedHash.store(RootHash, std::memory_order_relaxed);
      Roots->HashValid.store(true, std::memory_order_release);
    }
  }

  std::size_t MemHash = 0;
  if (Memory) {
    if (Memory->HashValid.load(std::memory_order_acquire)) {
      MemHash = Memory->CachedHash.load(std::memory_order_relaxed);
    } else {
      MemHash = computeMapHash(Memory->Data);
      Memory->CachedHash.store(MemHash, std::memory_order_relaxed);
      Memory->HashValid.store(true, std::memory_order_release);
    }
  }

  return detail::combineHash(RootHash, MemHash);
}

bool PointsToGraph::operator==(const PointsToGraph &Other) const {
  if (this == &Other) {
    return true;
  }

  if (Roots != Other.Roots) {
    if (!Roots || !Other.Roots) {
      return false;
    }
    if (Roots->Data.size() != Other.Roots->Data.size()) {
      return false;
    }
    if (Roots->HashValid.load(std::memory_order_acquire) &&
        Other.Roots->HashValid.load(std::memory_order_acquire) &&
        Roots->CachedHash.load(std::memory_order_relaxed) !=
            Other.Roots->CachedHash.load(std::memory_order_relaxed)) {
      return false;
    }
    if (!(Roots->Data == Other.Roots->Data)) {
      return false;
    }
  }

  if (Memory != Other.Memory) {
    if (!Memory || !Other.Memory) {
      return false;
    }
    if (Memory->Data.size() != Other.Memory->Data.size()) {
      return false;
    }
    if (Memory->HashValid.load(std::memory_order_acquire) &&
        Other.Memory->HashValid.load(std::memory_order_acquire) &&
        Memory->CachedHash.load(std::memory_order_relaxed) !=
            Other.Memory->CachedHash.load(std::memory_order_relaxed)) {
      return false;
    }
    if (!(Memory->Data == Other.Memory->Data)) {
      return false;
    }
  }

  return true;
}

std::string formatAllocationSiteKind(AllocationSiteKind Kind) {
  switch (Kind) {
  case AllocationSiteKind::Stack:
    return "stack";
  case AllocationSiteKind::Heap:
    return "heap";
  case AllocationSiteKind::Global:
    return "global";
  case AllocationSiteKind::Function:
    return "function";
  case AllocationSiteKind::Argument:
    return "argument";
  case AllocationSiteKind::Summary:
    return "summary";
  }
  return "summary";
}

} // namespace llvmir
} // namespace vasco

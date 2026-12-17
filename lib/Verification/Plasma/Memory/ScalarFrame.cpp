//===-- ScalarFrame.cpp - Native memory input/output interfaces ------------===//
#include "Verification/Plasma/Memory/ScalarFrame.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"

namespace lotus::plasma {
namespace {
using Key = RegionCallFrame::Key;
using Binding = SeaDsaRegions::Binding;
using Effect = SeaDsaRegions::Effect;

const SeaDsaRegions::Field &source(const Binding &binding, bool toCallee) {
  return toCallee ? binding.actual : binding.formal;
}

// A mapped field may be copied only when *both* sides identify the same
// bytes. An array's folded field offset is not an object-relative offset.
bool copyable(const Binding &binding) {
  const auto &a = binding.actual;
  const auto &f = binding.formal;
  return binding.compatible && a.typed() && f.typed() && a.compatibleWith(f) &&
         !a.isSequence && !f.isSequence && a.key.isValid() && f.key.isValid() &&
         !a.key.isWholeObject() && !f.key.isWholeObject() &&
         a.key.size == f.key.size;
}

bool sameBytes(const Key &x, const Key &y) {
  return x.regionId == y.regionId && x.offset == y.offset && x.size == y.size;
}
} // namespace

RegionCallFrame::RegionCallFrame(const HeapRegionOracle *oracle,
                                 const Transition &t)
    : oracle_(oracle),
      caller_(t.call ? t.call->getFunction()
                     : (t.source ? t.source->getParent() : nullptr)),
      callee_(t.callee) {
  if (!oracle_ || !callee_ || !t.call)
    return;
  if (const auto *regions = oracle_->seaDsaRegions()) {
    const auto *edge = regions->call(*t.call);
    if (edge && edge->callee == callee_)
      bindings_ = edge;
    // With separate per-function graphs, the absence of a caller ID in
    // the callee's footprint does not demonstrate lack of modification.
    if (!bindings_ || !bindings_->complete) {
      missingMapping_ = oracle_->getAliasAnalysis()->getConfig().ctxSens !=
                        lotus::AAConfig::ContextSensitivity::None;
      return;
    }
  }
  if (oracle_->getAliasAnalysis() && !callee_->isDeclaration())
    footprint_ = &oracle_->getTransitiveFunctionFootprint(*callee_);
}

std::optional<uint32_t> RegionCallFrame::mapId(uint32_t id,
                                               bool toCallee) const {
  if (missingMapping_)
    return std::nullopt;
  if (!bindings_)
    return id;
  const auto &index = toCallee ? bindings_->byActual : bindings_->byFormal;
  const auto &reverse = toCallee ? bindings_->byFormal : bindings_->byActual;
  const auto canonical = oracle_->canonicalizeRegionId(id);
  const auto ids = index.lookup(canonical);
  if (ids.empty())
    return reverse.count(canonical) ? std::nullopt : std::optional<uint32_t>(id);
  std::optional<uint32_t> mapped;
  for (size_t i : ids) {
    const auto &binding = bindings_->bindings[i];
    const auto &to = source(binding, !toCallee).key;
    if (!to.isValid() || (mapped && *mapped != to.regionId))
      return std::nullopt;
    mapped = to.regionId;
  }
  if (!mapped)
    return std::nullopt;
  if (*mapped == canonical && !bindings_->complete)
    return id;
  if (!bindings_->complete)
    return std::nullopt;
  const auto inverse = reverse.lookup(*mapped);
  if (inverse.empty())
    return std::nullopt;
  for (size_t i : inverse)
    if (source(bindings_->bindings[i], toCallee).key.regionId != canonical)
      return std::nullopt;
  if (*mapped == canonical)
    return id;
  if (id == canonical)
    return mapped;
  // A recent instance has an extra generation identity. Do not downgrade
  // it to the target's summary: that would revive older, freed instances.
  const auto *oldMeta = oracle_->getRegionMeta(canonical);
  const auto *newMeta = oracle_->getRegionMeta(*mapped);
  if (!oldMeta || !newMeta)
    return std::nullopt;
  // A wrapper's "new" node may include several allocation sites and have
  // no canonical LLVM allocator. The bijective return-only mapping itself
  // then names the same fresh generation on the two sides of this call.
  const bool returnOnly = llvm::all_of(ids, [&](size_t index) {
    return bindings_->bindings[index].effect == Effect::New;
  });
  if (!returnOnly && (!oldMeta->canonicalAlloc ||
                      oldMeta->canonicalAlloc != newMeta->canonicalAlloc))
    return std::nullopt;
  const auto recent = oracle_->getOrCreateRecentRegion(*mapped);
  if (!recent || recent == *mapped)
    return std::nullopt;
  return recent;
}

std::optional<uint32_t> RegionCallFrame::calleeId(uint32_t actual) const {
  return mapId(actual, true);
}

std::optional<uint32_t> RegionCallFrame::callerId(uint32_t formal) const {
  return mapId(formal, false);
}

PointerAbstractValue
RegionCallFrame::mapPointer(const PointerAbstractValue &value,
                            bool toCallee) const {
  if ((!bindings_ && !missingMapping_) || value.regionIds.empty())
    return value;
  auto result = value;
  result.regionIds.clear();
  for (uint32_t id : value.regionIds) {
    auto mapped = mapId(id, toCallee);
    if (!mapped) {
      result.kind = PointerAbstractValue::BaseKind::Unknown;
      result.regionIds.clear();
      return result;
    }
    result.regionIds.insert(*mapped);
  }
  return result;
}

PointerAbstractValue
RegionCallFrame::toCallee(const PointerAbstractValue &value) const {
  return mapPointer(value, true);
}

PointerAbstractValue
RegionCallFrame::toCaller(const PointerAbstractValue &value) const {
  return mapPointer(value, false);
}

std::optional<Key> RegionCallFrame::mapKey(Key key, bool toCallee) const {
  if (missingMapping_)
    return std::nullopt;
  if (!bindings_)
    return key;
  const auto &index = toCallee ? bindings_->byActual : bindings_->byFormal;
  const uint32_t canonical = oracle_->canonicalizeRegionId(key.regionId);
  const auto ids = index.lookup(canonical);
  if (ids.empty()) {
    // A formal-only id left in the caller (or vice versa) is not a second
    // source of input. Do not let it overwrite a renamed cell.
    const auto &reverse = toCallee ? bindings_->byFormal : bindings_->byActual;
    return reverse.count(canonical) ? std::nullopt : std::optional<Key>(key);
  }

  Key lookup = key;
  lookup.regionId = canonical;
  std::optional<Key> mapped;
  bool renamedObject = false;
  for (size_t i : ids) {
    const auto &binding = bindings_->bindings[i];
    const auto &from = source(binding, toCallee).key;
    const auto &to = source(binding, !toCallee).key;
    renamedObject |= to.regionId != canonical;
    // A return-only object has no input, including fields for which no
    // accessed type was recorded in the callee.
    if (toCallee && binding.effect == Effect::New)
      return std::nullopt;
    if (!from.overlaps(lookup))
      continue;
    // The original memory object needs no translation. In particular,
    // preserve the native domain's exact recent-instance and array facts.
    if (!binding.compatible)
      return std::nullopt;
    if (sameBytes(from, to) && from.isSummary == to.isSummary) {
      if (mapped && *mapped != key)
        return std::nullopt;
      mapped = key;
      continue;
    }
    if (!bindings_->complete || !copyable(binding) ||
        !sameBytes(from, lookup) ||
        (mapped && *mapped != to))
      return std::nullopt;
    mapped = to;
  }
  if (!mapped)
    return renamedObject ? std::nullopt : std::optional<Key>(key);
  // Many actuals can collapse onto one formal and conversely. Copying a
  // single representative in that case could turn a may-write into a
  // must-write. Keep top unless the reverse mapping agrees too.
  const auto &reverse = toCallee ? bindings_->byFormal : bindings_->byActual;
  const auto back = reverse.lookup(oracle_->canonicalizeRegionId(mapped->regionId));
  if (back.empty())
    return std::nullopt;
  const bool identity = *mapped == key && !renamedObject;
  for (size_t i : back) {
    const auto &binding = bindings_->bindings[i];
    const auto &dest = source(binding, !toCallee).key;
    const auto &original = source(binding, toCallee).key;
    if (identity && !sameBytes(dest, original))
      return std::nullopt;
    if (!identity && dest.overlaps(*mapped) &&
        (!copyable(binding) || !sameBytes(dest, *mapped) ||
         !sameBytes(original, lookup)))
      return std::nullopt;
  }
  if (key.regionId != canonical) {
    auto recent = mapId(key.regionId, toCallee);
    if (!recent)
      return std::nullopt;
    mapped->regionId = *recent;
    mapped->isSummary = key.isSummary;
  }
  return mapped;
}

std::optional<Key> RegionCallFrame::inputKey(Key key) const {
  if (!oracle_ || !callee_)
    return key;
  if ((caller_ && oracle_->isStrictlyLocalTo(key.regionId, *caller_)) ||
      oracle_->isLocalAllocaOf(key.regionId, *callee_))
    return std::nullopt;

  const auto effect = oracle_->scalarEffect(*callee_, key);
  if (effect == HeapRegionOracle::ScalarEffect::Unused)
    return std::nullopt;
  auto formal = mapKey(key, true);
  if (!formal || !footprint_ || effect != HeapRegionOracle::ScalarEffect::Untracked)
    return formal;
  auto canonical = *formal;
  canonical.regionId = oracle_->canonicalizeRegionId(formal->regionId);
  if (bindings_) {
    for (size_t i : bindings_->byFormal.lookup(canonical.regionId)) {
      const auto &binding = bindings_->bindings[i];
      if (binding.effect == Effect::ReadOnly &&
          binding.formal.key.overlaps(canonical))
        return formal;
    }
  }
  if (!footprint_->mayRead(canonical) && !footprint_->mayModify(canonical))
    return std::nullopt;
  return formal;
}

bool RegionCallFrame::preserved(Key actual) const {
  if (!oracle_)
    return false;
  if (caller_ && oracle_->isStrictlyLocalTo(actual.regionId, *caller_))
    return true;
  if (!callee_ || oracle_->isLocalAllocaOf(actual.regionId, *callee_))
    return false;
  auto effect = oracle_->scalarEffect(*callee_, actual);
  if (effect != HeapRegionOracle::ScalarEffect::Untracked)
    return effect != HeapRegionOracle::ScalarEffect::Modified;
  if (!footprint_ || footprint_->modifiesUnknownMemory)
    return false;
  auto formal = mapKey(actual, true);
  if (!formal)
    return false;
  formal->regionId = oracle_->canonicalizeRegionId(formal->regionId);
  return !footprint_->mayModify(*formal);
}

std::optional<Key> RegionCallFrame::outputKey(Key formal) const {
  if (oracle_ && callee_ && oracle_->isLocalAllocaOf(formal.regionId, *callee_))
    return std::nullopt;
  auto actual = mapKey(formal, false);
  if (!actual || preserved(*actual))
    return std::nullopt;
  return actual;
}

} // namespace lotus::plasma

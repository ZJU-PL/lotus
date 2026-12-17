// Native views live here so the LLVM heap oracle remains usable by SymAbsAI
// without linking the PLASMA analysis or constructing its domain state.
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/SeaDsaRegions.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"

namespace symabs_ai {

const lotus::plasma::SeaDsaRegions *HeapRegionOracle::seaDsaRegions() const {
  if (!hasSeaDsa())
    return nullptr;
  std::lock_guard<std::recursive_mutex> lock(cacheMutex_);
  if (!seaDsaRegions_)
    seaDsaRegions_ = std::make_shared<lotus::plasma::SeaDsaRegions>(*this);
  return seaDsaRegions_.get();
}

const lotus::plasma::SingletonScalars *HeapRegionOracle::singletonScalars() const {
  std::lock_guard<std::recursive_mutex> lock(cacheMutex_);
  if (!singletonScalars_ && seaDsaRegions())
    singletonScalars_ = std::make_shared<lotus::plasma::SingletonScalars>(*this);
  return singletonScalars_.get();
}

} // namespace symabs_ai

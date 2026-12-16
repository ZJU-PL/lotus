//===-- Verification/Plasma/Graphs/StarDagCache.h ---------------------------===//
//
// Cache DAGs for the inner regex of stars.
//
// Builds: compress(regexToDag(markRegex(inner, nullptr))).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/RegexDag/RegexDag.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDagCompressor.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDagUtils.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexToDag.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Support/Transition.h"

#include <cstdint>
#include <unordered_map>

namespace lotus {
namespace plasma {

template <typename L> class StarDagCache final {
public:
  using RegexRef = lotus::pathexpressions::RegexRef<L>;
  using Dag = RegexDag<L>;

  explicit StarDagCache(PlasmaStats &stats) : stats_(stats) {}

  const Dag &dagOf(const RegexRef &regex) {
    const auto it = cache_.find(regex);
    if (it != cache_.end()) {
      return it->second;
    }
    return cache_.emplace(regex, computeDagOf(regex)).first->second;
  }

private:
  Dag computeDagOf(const RegexRef &regex);

  PlasmaStats &stats_;
  std::uint32_t nextMarkerId_ = 1;
  struct RegexRefKeyHash {
    std::size_t operator()(const RegexRef &r) const {
      return r ? r->hashCode() : 0;
    }
  };
  struct RegexRefKeyEq {
    bool operator()(const RegexRef &a, const RegexRef &b) const {
      if (a == b)
        return true;
      if (!a || !b)
        return false;
      return a->equals(*b);
    }
  };
  std::unordered_map<RegexRef, Dag, RegexRefKeyHash, RegexRefKeyEq> cache_;
};

template <typename L>
typename StarDagCache<L>::Dag
StarDagCache<L>::computeDagOf(const RegexRef &regex) {
  RegexToDag<L> r2d;
  const auto marked =
      markRegex(regex, /*finalLocationAsMark=*/nullptr, nextMarkerId_++);
  r2d.add(marked);
  Dag dag = r2d.getDagAndReset();
  RegexDagCompressor<L> comp;
  comp.compress(dag);
  (void)stats_;
  return dag;
}

extern template class StarDagCache<Transition>;

} // namespace plasma
} // namespace lotus


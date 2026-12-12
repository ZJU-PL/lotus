#pragma once

#include "Dataflow/WPDS/Core/DataFlowFacts.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <ostream>
#include <set>
#include <utility>
#include <vector>

namespace wpds {

/// Solver-neutral, immutable-by-convention value for the WPDS GEN/KILL
/// semiring. Reference-counting adapters own copies of this value instead of
/// sharing an allocation between the legacy WPDS and WALi ownership schemes.
class GenKillValue {
public:
  enum class Kind { Ordinary, One, Zero, Bottom };

  GenKillValue();
  GenKillValue(const DataFlowFacts &kill, const DataFlowFacts &gen,
               const std::map<Value *, DataFlowFacts> &flow = {});
  GenKillValue(const GenKillValue &other);
  GenKillValue(GenKillValue &&other) noexcept;
  ~GenKillValue();

  GenKillValue &operator=(const GenKillValue &other);
  GenKillValue &operator=(GenKillValue &&other) noexcept;

  static GenKillValue one();
  static GenKillValue zero();
  static GenKillValue bottom();
  static GenKillValue
  normalized(const DataFlowFacts &kill, const DataFlowFacts &gen,
             const std::map<Value *, DataFlowFacts> &flow = {});
  static GenKillValue normalized(DataFlowFacts &&kill, DataFlowFacts &&gen);
  static GenKillValue
  normalizedFlowEdges(DataFlowFacts &&kill, DataFlowFacts &&gen,
                      const std::pair<Value *, Value *> *edges,
                      std::size_t numEdges);

  GenKillValue extend(const GenKillValue &other) const;
  GenKillValue combine(const GenKillValue &other) const;
  GenKillValue diff(const GenKillValue &other) const;
  GenKillValue quasiOne() const;
  bool equal(const GenKillValue &other) const;
  bool semanticallyEqual(const GenKillValue &other) const;
  bool subsumes(const GenKillValue &other) const;

  DataFlowFacts apply(const DataFlowFacts &input) const;

  Kind getKind() const;
  const DataFlowFacts &getKill() const;
  const DataFlowFacts &getGen() const;
  const std::map<Value *, DataFlowFacts> &getFlow() const;
  bool hasFlow() const noexcept { return flowBlock != nullptr; }
  std::ostream &print(std::ostream &os) const;

private:
  struct FlowEntry {
    std::uint32_t factId;
    DataFlowFacts targets;
  };

  struct FlowBlock {
    std::atomic<std::uint32_t> refCount{1};
    bool hasSelfFlowInKill = false;
    DataFlowFacts keySet;
    std::vector<std::uint32_t> wordStarts;
    std::vector<FlowEntry> entries;
    mutable std::mutex mapMutex;
    mutable std::unique_ptr<std::map<Value *, DataFlowFacts>> cachedMap;

    explicit FlowBlock(std::vector<FlowEntry> entries, bool hasSelfFlow);
  };

  GenKillValue(Kind kind, DataFlowFacts kill, DataFlowFacts gen,
               FlowBlock *flowBlock);

  static FlowBlock *createFlowBlock(const std::map<Value *, DataFlowFacts> &m,
                                    const DataFlowFacts *normKill,
                                    const DataFlowFacts *normGen,
                                    bool normalizeTargets);
  static FlowBlock *createFlowBlockFromEntries(std::vector<FlowEntry> entries,
                                               bool hasSelfFlow);
  static GenKillValue fromNormalizedComponents(DataFlowFacts &&normKill,
                                               DataFlowFacts &&normGen,
                                               FlowBlock *flowBlock);
  static std::set<Value *> collectRelevantValues(const GenKillValue &lhs,
                                                 const GenKillValue &rhs);

  DataFlowFacts applyNonConst(const DataFlowFacts &input) const;
  GenKillValue extendFallback(const GenKillValue &other) const;
  GenKillValue combineFallback(const GenKillValue &other) const;
  void releaseFlow() noexcept;

  Kind kind = Kind::Ordinary;
  DataFlowFacts kill;
  DataFlowFacts gen;
  FlowBlock *flowBlock = nullptr;
};

} // namespace wpds

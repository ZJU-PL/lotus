#pragma once

#include "Dataflow/VASCO/Core/DirectedGraph.h"
#include "Dataflow/VASCO/Support/PseudoTopologicalOrder.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vasco {

namespace detail {

inline unsigned countTrailingZeros64(std::uint64_t Value) noexcept {
  assert(Value != 0);
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<unsigned>(__builtin_ctzll(Value));
#else
  unsigned Count = 0;
  while ((Value & std::uint64_t{1}) == 0) {
    Value >>= 1;
    ++Count;
  }
  return Count;
#endif
}

template <typename N>
using NodeIdMap =
    std::conditional_t<IsStdHashable<N>::value,
                       std::unordered_map<N, std::size_t>,
                       std::map<N, std::size_t>>;

} // namespace detail

/// Dense, CSR-backed CFG layout whose node IDs `0 .. size()-1` are numbered
/// directly in pseudo-topological order for a fixed `(Graph, Reverse)` pair.
/// Built once per method and shared across all value contexts of that method.
template <typename N> class GraphLayout {
public:
  using GraphPtr = std::shared_ptr<const DirectedGraph<N>>;
  static constexpr std::size_t InvalidId =
      std::numeric_limits<std::size_t>::max();

  class IndexRange {
  public:
    IndexRange(const std::size_t *BeginPtr, const std::size_t *EndPtr) noexcept
        : BeginPtr(BeginPtr), EndPtr(EndPtr) {}

    const std::size_t *begin() const noexcept { return BeginPtr; }
    const std::size_t *end() const noexcept { return EndPtr; }
    std::size_t size() const noexcept {
      return static_cast<std::size_t>(EndPtr - BeginPtr);
    }
    bool empty() const noexcept { return BeginPtr == EndPtr; }
    std::size_t operator[](std::size_t Index) const noexcept {
      return BeginPtr[Index];
    }

  private:
    const std::size_t *BeginPtr = nullptr;
    const std::size_t *EndPtr = nullptr;
  };

  GraphLayout() = default;

  static std::shared_ptr<const GraphLayout<N>> build(GraphPtr Graph,
                                                     bool Reverse) {
    auto Layout = std::make_shared<GraphLayout<N>>();
    Layout->Graph = std::move(Graph);
    Layout->Reverse = Reverse;
    if (!Layout->Graph) {
      return Layout;
    }

    const auto RawNodes = Layout->Graph->nodes();
    const std::size_t RawCount = RawNodes.size();
    if (RawCount == 0) {
      return Layout;
    }

    std::vector<N> UniqueRawNodes;
    UniqueRawNodes.reserve(RawCount);
    detail::NodeIdMap<N> RawIndex;
    if constexpr (detail::IsStdHashable<N>::value) {
      RawIndex.reserve(RawCount);
    }
    for (const auto &Node : RawNodes) {
      auto [It, Inserted] = RawIndex.emplace(Node, UniqueRawNodes.size());
      if (Inserted) {
        UniqueRawNodes.push_back(Node);
      }
    }

    const std::size_t NumNodes = UniqueRawNodes.size();

    // Build raw CSR adjacency lists once from the DirectedGraph interface.
    std::vector<std::size_t> RawSuccOffsets(NumNodes + 1, 0);
    std::vector<std::size_t> RawSuccTargets;
    RawSuccTargets.reserve(NumNodes * 2);

    std::vector<std::size_t> RawPredOffsets(NumNodes + 1, 0);
    std::vector<std::size_t> RawPredTargets;
    RawPredTargets.reserve(NumNodes * 2);

    for (std::size_t RawId = 0; RawId < NumNodes; ++RawId) {
      RawSuccOffsets[RawId] = RawSuccTargets.size();
      for (const auto &Succ : Layout->Graph->succsOf(UniqueRawNodes[RawId])) {
        auto It = RawIndex.find(Succ);
        if (It != RawIndex.end()) {
          RawSuccTargets.push_back(It->second);
        }
      }

      RawPredOffsets[RawId] = RawPredTargets.size();
      for (const auto &Pred : Layout->Graph->predsOf(UniqueRawNodes[RawId])) {
        auto It = RawIndex.find(Pred);
        if (It != RawIndex.end()) {
          RawPredTargets.push_back(It->second);
        }
      }
    }
    RawSuccOffsets[NumNodes] = RawSuccTargets.size();
    RawPredOffsets[NumNodes] = RawPredTargets.size();

    std::vector<std::size_t> RawHeads;
    for (const auto &Head : Layout->Graph->heads()) {
      auto It = RawIndex.find(Head);
      if (It != RawIndex.end()) {
        RawHeads.push_back(It->second);
      }
    }
    std::vector<std::size_t> RawTails;
    for (const auto &Tail : Layout->Graph->tails()) {
      auto It = RawIndex.find(Tail);
      if (It != RawIndex.end()) {
        RawTails.push_back(It->second);
      }
    }

    // Compute pseudo-topological order via iterative DFS over dense raw IDs.
    const auto &DfsOffsets = Reverse ? RawPredOffsets : RawSuccOffsets;
    const auto &DfsTargets = Reverse ? RawPredTargets : RawSuccTargets;
    const auto &DfsSeeds = Reverse ? RawTails : RawHeads;

    std::vector<std::uint8_t> Visited(NumNodes, 0);
    std::vector<std::size_t> PostOrder;
    PostOrder.reserve(NumNodes);

    struct Frame {
      std::size_t RawId;
      std::size_t EdgePos;
    };
    std::vector<Frame> Stack;
    Stack.reserve(std::min<std::size_t>(NumNodes, 256));

    auto RunDfsFrom = [&](std::size_t StartRawId) {
      if (Visited[StartRawId]) {
        return;
      }
      Visited[StartRawId] = 1;
      Stack.push_back(Frame{StartRawId, DfsOffsets[StartRawId]});
      while (!Stack.empty()) {
        auto &Top = Stack.back();
        const std::size_t EdgeEnd = DfsOffsets[Top.RawId + 1];
        if (Top.EdgePos < EdgeEnd) {
          const std::size_t NextRawId = DfsTargets[Top.EdgePos++];
          if (!Visited[NextRawId]) {
            Visited[NextRawId] = 1;
            Stack.push_back(Frame{NextRawId, DfsOffsets[NextRawId]});
          }
        } else {
          PostOrder.push_back(Top.RawId);
          Stack.pop_back();
        }
      }
    };

    for (const std::size_t Seed : DfsSeeds) {
      RunDfsFrom(Seed);
    }
    for (std::size_t RawId = 0; RawId < NumNodes; ++RawId) {
      RunDfsFrom(RawId);
    }
    std::reverse(PostOrder.begin(), PostOrder.end());

    // Remap nodes into final 0..NumNodes-1 pseudo-topological IDs.
    std::vector<std::size_t> RawToFinal(NumNodes, InvalidId);
    Layout->Nodes.reserve(NumNodes);
    if constexpr (detail::IsStdHashable<N>::value) {
      Layout->NodeToId.reserve(NumNodes);
    }
    for (std::size_t FinalId = 0; FinalId < PostOrder.size(); ++FinalId) {
      const std::size_t RawId = PostOrder[FinalId];
      RawToFinal[RawId] = FinalId;
      Layout->Nodes.push_back(UniqueRawNodes[RawId]);
      Layout->NodeToId.emplace(Layout->Nodes.back(), FinalId);
    }

    Layout->SuccOffsets.resize(NumNodes + 1, 0);
    Layout->SuccTargets.reserve(RawSuccTargets.size());
    Layout->PredOffsets.resize(NumNodes + 1, 0);
    Layout->PredTargets.reserve(RawPredTargets.size());

    for (std::size_t FinalId = 0; FinalId < NumNodes; ++FinalId) {
      const std::size_t RawId = PostOrder[FinalId];

      Layout->SuccOffsets[FinalId] = Layout->SuccTargets.size();
      for (std::size_t E = RawSuccOffsets[RawId], End = RawSuccOffsets[RawId + 1];
           E < End; ++E) {
        Layout->SuccTargets.push_back(RawToFinal[RawSuccTargets[E]]);
      }

      Layout->PredOffsets[FinalId] = Layout->PredTargets.size();
      for (std::size_t E = RawPredOffsets[RawId], End = RawPredOffsets[RawId + 1];
           E < End; ++E) {
        Layout->PredTargets.push_back(RawToFinal[RawPredTargets[E]]);
      }
    }
    Layout->SuccOffsets[NumNodes] = Layout->SuccTargets.size();
    Layout->PredOffsets[NumNodes] = Layout->PredTargets.size();

    Layout->IsHead.assign(NumNodes, 0);
    Layout->Heads.reserve(RawHeads.size());
    for (const std::size_t RawHead : RawHeads) {
      const std::size_t FinalHead = RawToFinal[RawHead];
      if (!Layout->IsHead[FinalHead]) {
        Layout->IsHead[FinalHead] = 1;
        Layout->Heads.push_back(FinalHead);
      }
    }

    Layout->IsTail.assign(NumNodes, 0);
    Layout->Tails.reserve(RawTails.size());
    for (const std::size_t RawTail : RawTails) {
      const std::size_t FinalTail = RawToFinal[RawTail];
      if (!Layout->IsTail[FinalTail]) {
        Layout->IsTail[FinalTail] = 1;
        Layout->Tails.push_back(FinalTail);
      }
    }

    return Layout;
  }

  const GraphPtr &graph() const noexcept { return Graph; }
  bool isReverse() const noexcept { return Reverse; }
  std::size_t size() const noexcept { return Nodes.size(); }
  bool empty() const noexcept { return Nodes.empty(); }

  const std::vector<N> &nodes() const noexcept { return Nodes; }
  const N &nodeOf(std::size_t Id) const noexcept { return Nodes[Id]; }

  std::size_t findNode(const N &Node) const {
    auto It = NodeToId.find(Node);
    return It == NodeToId.end() ? InvalidId : It->second;
  }

  IndexRange predsOf(std::size_t Id) const noexcept {
    const std::size_t *Base = PredTargets.data();
    return IndexRange(Base + PredOffsets[Id], Base + PredOffsets[Id + 1]);
  }

  IndexRange succsOf(std::size_t Id) const noexcept {
    const std::size_t *Base = SuccTargets.data();
    return IndexRange(Base + SuccOffsets[Id], Base + SuccOffsets[Id + 1]);
  }

  const std::vector<std::size_t> &heads() const noexcept { return Heads; }
  const std::vector<std::size_t> &tails() const noexcept { return Tails; }

  bool isHead(std::size_t Id) const noexcept { return IsHead[Id] != 0; }
  bool isTail(std::size_t Id) const noexcept { return IsTail[Id] != 0; }

private:
  GraphPtr Graph;
  bool Reverse = false;
  std::vector<N> Nodes;
  detail::NodeIdMap<N> NodeToId;
  std::vector<std::size_t> PredOffsets;
  std::vector<std::size_t> PredTargets;
  std::vector<std::size_t> SuccOffsets;
  std::vector<std::size_t> SuccTargets;
  std::vector<std::size_t> Heads;
  std::vector<std::size_t> Tails;
  std::vector<std::uint8_t> IsHead;
  std::vector<std::uint8_t> IsTail;
};

/// Two-level bitset worklist over a `GraphLayout<N>` in exact pseudo-topological
/// order (`0 .. V-1` for indexed nodes, followed by unindexed fallback items if
/// any, followed by sentinel `V` representing `std::nullopt`).
template <typename N> class IndexedWorkList {
public:
  using WorkItem = std::optional<N>;
  using LayoutPtr = std::shared_ptr<const GraphLayout<N>>;

  class const_iterator {
  public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = WorkItem;
    using difference_type = std::ptrdiff_t;
    using pointer = const WorkItem *;
    using reference = const WorkItem &;

    const_iterator() = default;

    const WorkItem &operator*() const { return Current; }
    const WorkItem *operator->() const { return &Current; }

    const_iterator &operator++() {
      advance();
      return *this;
    }

    const_iterator operator++(int) {
      auto Copy = *this;
      ++(*this);
      return Copy;
    }

    bool operator==(const const_iterator &Other) const {
      if (Kind != Other.Kind || Owner != Other.Owner) {
        return false;
      }
      if (Kind == PositionKind::End || Kind == PositionKind::Sentinel) {
        return true;
      }
      if (Kind == PositionKind::Bit) {
        return BitId == Other.BitId;
      }
      return ExtraIt == Other.ExtraIt;
    }

    bool operator!=(const const_iterator &Other) const {
      return !(*this == Other);
    }

  private:
    friend class IndexedWorkList;

    enum class PositionKind : std::uint8_t {
      Bit,
      Extra,
      Sentinel,
      End,
    };

    const_iterator(const IndexedWorkList *Owner, PositionKind Kind,
                   std::size_t BitId = 0)
        : Owner(Owner), Kind(Kind), BitId(BitId) {
      syncCurrent();
    }

    const_iterator(const IndexedWorkList *Owner,
                   typename std::set<N>::const_iterator ExtraIt)
        : Owner(Owner), Kind(PositionKind::Extra), ExtraIt(ExtraIt) {
      syncCurrent();
    }

    void syncCurrent() {
      if (Kind == PositionKind::Bit) {
        Current = Owner->Layout->nodeOf(BitId);
      } else if (Kind == PositionKind::Extra) {
        Current = *ExtraIt;
      } else {
        Current.reset();
      }
    }

    void advance() {
      if (Kind == PositionKind::Bit) {
        const std::size_t NextBit = Owner->findNextNodeBit(BitId + 1);
        if (NextBit < Owner->SentinelId) {
          BitId = NextBit;
          syncCurrent();
          return;
        }
        moveToExtraOrSentinel();
      } else if (Kind == PositionKind::Extra) {
        ++ExtraIt;
        if (Owner->ExtraNodes && ExtraIt != Owner->ExtraNodes->end()) {
          syncCurrent();
          return;
        }
        moveToSentinelOrEnd();
      } else if (Kind == PositionKind::Sentinel) {
        Kind = PositionKind::End;
        Current.reset();
      }
    }

    void moveToExtraOrSentinel() {
      if (Owner->ExtraNodes && !Owner->ExtraNodes->empty()) {
        Kind = PositionKind::Extra;
        ExtraIt = Owner->ExtraNodes->begin();
        syncCurrent();
        return;
      }
      moveToSentinelOrEnd();
    }

    void moveToSentinelOrEnd() {
      if (Owner->HasSentinel) {
        Kind = PositionKind::Sentinel;
        Current.reset();
      } else {
        Kind = PositionKind::End;
        Current.reset();
      }
    }

    const IndexedWorkList *Owner = nullptr;
    PositionKind Kind = PositionKind::End;
    std::size_t BitId = 0;
    typename std::set<N>::const_iterator ExtraIt{};
    WorkItem Current{};
  };

  using iterator = const_iterator;

  IndexedWorkList() = default;

  explicit IndexedWorkList(LayoutPtr Layout) { resetLayout(std::move(Layout)); }

  void resetLayout(LayoutPtr NewLayout) {
    Layout = std::move(NewLayout);
    SentinelId = Layout ? Layout->size() : 0;
    const std::size_t WordCount = (SentinelId + 63) / 64;
    Words.assign(WordCount, 0);
    Summary.assign((WordCount + 63) / 64, 0);
    MinSummaryWord = Summary.size();
    NodeBitCount = 0;
    HasSentinel = false;
    ExtraNodes.reset();
  }

  bool empty() const noexcept {
    return NodeBitCount == 0 && !HasSentinel &&
           (!ExtraNodes || ExtraNodes->empty());
  }

  std::size_t size() const noexcept {
    return NodeBitCount + (HasSentinel ? 1 : 0) +
           (ExtraNodes ? ExtraNodes->size() : 0);
  }

  void clear() noexcept {
    if (NodeBitCount != 0) {
      std::fill(Words.begin(), Words.end(), std::uint64_t{0});
      std::fill(Summary.begin(), Summary.end(), std::uint64_t{0});
      NodeBitCount = 0;
      MinSummaryWord = Summary.size();
    }
    HasSentinel = false;
    if (ExtraNodes) {
      ExtraNodes->clear();
    }
  }

  void releaseStorage() {
    Words.clear();
    Words.shrink_to_fit();
    Summary.clear();
    Summary.shrink_to_fit();
    MinSummaryWord = 0;
    NodeBitCount = 0;
    HasSentinel = false;
    ExtraNodes.reset();
    Layout.reset();
    SentinelId = 0;
  }

  bool insertId(std::size_t Id) noexcept {
    assert(Id < SentinelId);
    const std::size_t WordIdx = Id >> 6;
    const std::uint64_t BitMask = std::uint64_t{1} << (Id & 63);
    if ((Words[WordIdx] & BitMask) != 0) {
      return false;
    }
    Words[WordIdx] |= BitMask;
    const std::size_t SumIdx = WordIdx >> 6;
    Summary[SumIdx] |= (std::uint64_t{1} << (WordIdx & 63));
    if (SumIdx < MinSummaryWord) {
      MinSummaryWord = SumIdx;
    }
    ++NodeBitCount;
    return true;
  }

  bool insertSentinel() noexcept {
    const bool Inserted = !HasSentinel;
    HasSentinel = true;
    return Inserted;
  }

  void insertAllNodes() noexcept {
    if (SentinelId == 0) {
      return;
    }
    const std::size_t FullWords = SentinelId >> 6;
    const unsigned RemBits = static_cast<unsigned>(SentinelId & 63);
    for (std::size_t W = 0; W < FullWords; ++W) {
      Words[W] = ~std::uint64_t{0};
    }
    if (RemBits != 0) {
      Words[FullWords] = (std::uint64_t{1} << RemBits) - 1;
    }

    const std::size_t WordCount = Words.size();
    const std::size_t FullSummary = WordCount >> 6;
    const unsigned RemSummary = static_cast<unsigned>(WordCount & 63);
    for (std::size_t S = 0; S < FullSummary; ++S) {
      Summary[S] = ~std::uint64_t{0};
    }
    if (RemSummary != 0) {
      Summary[FullSummary] = (std::uint64_t{1} << RemSummary) - 1;
    }

    NodeBitCount = SentinelId;
    MinSummaryWord = 0;
  }

  /// Fast O(1) pop of the next indexed node ID in pseudo-topological order.
  /// Returns `SentinelId` if the popped item is the synthetic finalization
  /// sentinel (`std::nullopt`), or `Id < SentinelId` for a real node.
  /// Precondition: `!empty()` and `!hasExtraNodes()`.
  std::size_t popMinIndexed() noexcept {
    if (NodeBitCount > 0) {
      while (MinSummaryWord < Summary.size() && Summary[MinSummaryWord] == 0) {
        ++MinSummaryWord;
      }
      assert(MinSummaryWord < Summary.size());
      const unsigned SumBit =
          detail::countTrailingZeros64(Summary[MinSummaryWord]);
      const std::size_t WordIdx = (MinSummaryWord << 6) | SumBit;
      std::uint64_t &Word = Words[WordIdx];
      const unsigned Bit = detail::countTrailingZeros64(Word);
      Word &= (Word - 1);
      if (Word == 0) {
        Summary[MinSummaryWord] &= ~(std::uint64_t{1} << SumBit);
      }
      --NodeBitCount;
      if (NodeBitCount == 0) {
        MinSummaryWord = Summary.size();
      }
      return (WordIdx << 6) | Bit;
    }
    assert(HasSentinel);
    HasSentinel = false;
    return SentinelId;
  }

  bool hasExtraNodes() const noexcept {
    return ExtraNodes && !ExtraNodes->empty();
  }

  std::size_t sentinelId() const noexcept { return SentinelId; }

  std::pair<const_iterator, bool> insert(const WorkItem &Item) {
    if (!Item.has_value()) {
      const bool Inserted = insertSentinel();
      return {const_iterator(this, const_iterator::PositionKind::Sentinel),
              Inserted};
    }
    if (Layout) {
      const std::size_t Id = Layout->findNode(*Item);
      if (Id != GraphLayout<N>::InvalidId) {
        const bool Inserted = insertId(Id);
        return {const_iterator(this, const_iterator::PositionKind::Bit, Id),
                Inserted};
      }
    }
    if (!ExtraNodes) {
      ExtraNodes.emplace();
    }
    auto [It, Inserted] = ExtraNodes->insert(*Item);
    return {const_iterator(this, It), Inserted};
  }

  const_iterator begin() const {
    if (NodeBitCount > 0) {
      const std::size_t FirstBit = findNextNodeBit(0);
      if (FirstBit < SentinelId) {
        return const_iterator(this, const_iterator::PositionKind::Bit, FirstBit);
      }
    }
    if (ExtraNodes && !ExtraNodes->empty()) {
      return const_iterator(this, ExtraNodes->begin());
    }
    if (HasSentinel) {
      return const_iterator(this, const_iterator::PositionKind::Sentinel);
    }
    return end();
  }

  const_iterator end() const {
    return const_iterator(this, const_iterator::PositionKind::End);
  }

  void erase(const_iterator Pos) {
    if (Pos.Kind == const_iterator::PositionKind::Bit) {
      eraseId(Pos.BitId);
    } else if (Pos.Kind == const_iterator::PositionKind::Extra) {
      if (ExtraNodes) {
        ExtraNodes->erase(Pos.ExtraIt);
      }
    } else if (Pos.Kind == const_iterator::PositionKind::Sentinel) {
      HasSentinel = false;
    }
  }

  std::size_t erase(const WorkItem &Item) {
    if (!Item.has_value()) {
      if (!HasSentinel) {
        return 0;
      }
      HasSentinel = false;
      return 1;
    }
    if (Layout) {
      const std::size_t Id = Layout->findNode(*Item);
      if (Id != GraphLayout<N>::InvalidId) {
        return eraseId(Id) ? 1 : 0;
      }
    }
    if (ExtraNodes) {
      return ExtraNodes->erase(*Item);
    }
    return 0;
  }

private:
  bool eraseId(std::size_t Id) noexcept {
    if (Id >= SentinelId) {
      return false;
    }
    const std::size_t WordIdx = Id >> 6;
    const std::uint64_t BitMask = std::uint64_t{1} << (Id & 63);
    if ((Words[WordIdx] & BitMask) == 0) {
      return false;
    }
    Words[WordIdx] &= ~BitMask;
    if (Words[WordIdx] == 0) {
      const std::size_t SumIdx = WordIdx >> 6;
      Summary[SumIdx] &= ~(std::uint64_t{1} << (WordIdx & 63));
    }
    --NodeBitCount;
    if (NodeBitCount == 0) {
      MinSummaryWord = Summary.size();
    }
    return true;
  }

  std::size_t findNextNodeBit(std::size_t StartBit) const noexcept {
    if (NodeBitCount == 0 || StartBit >= SentinelId) {
      return SentinelId;
    }
    std::size_t WordIdx = StartBit >> 6;
    const unsigned BitOffset = static_cast<unsigned>(StartBit & 63);
    const std::uint64_t FirstMask =
        Words[WordIdx] & (~std::uint64_t{0} << BitOffset);
    if (FirstMask != 0) {
      return (WordIdx << 6) | detail::countTrailingZeros64(FirstMask);
    }
    ++WordIdx;
    if (WordIdx >= Words.size()) {
      return SentinelId;
    }
    std::size_t SumIdx = WordIdx >> 6;
    const unsigned SubOffset = static_cast<unsigned>(WordIdx & 63);
    if (SumIdx < Summary.size()) {
      const std::uint64_t FirstSum =
          Summary[SumIdx] & (~std::uint64_t{0} << SubOffset);
      if (FirstSum != 0) {
        const std::size_t FoundWord =
            (SumIdx << 6) | detail::countTrailingZeros64(FirstSum);
        return (FoundWord << 6) | detail::countTrailingZeros64(Words[FoundWord]);
      }
      ++SumIdx;
      for (; SumIdx < Summary.size(); ++SumIdx) {
        if (Summary[SumIdx] != 0) {
          const std::size_t FoundWord =
              (SumIdx << 6) | detail::countTrailingZeros64(Summary[SumIdx]);
          return (FoundWord << 6) |
                 detail::countTrailingZeros64(Words[FoundWord]);
        }
      }
    }
    return SentinelId;
  }

  LayoutPtr Layout;
  std::size_t SentinelId = 0;
  std::vector<std::uint64_t> Words;
  std::vector<std::uint64_t> Summary;
  std::size_t MinSummaryWord = 0;
  std::size_t NodeBitCount = 0;
  bool HasSentinel = false;
  std::optional<std::set<N>> ExtraNodes;
};

} // namespace vasco

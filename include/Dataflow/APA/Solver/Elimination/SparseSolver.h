#pragma once

#include "Dataflow/APA/Core/PathExpr.h"
#include "Dataflow/APA/Solver/Elimination/DagMetrics.h"
#include "Dataflow/APA/Solver/Ordering/Selector.h"
#include "Dataflow/APA/Solver/Ordering/Signals.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace elimination {
namespace detail {

// Sorted flat adjacency. Keep up to two neighbors inline and use ascending
// node order in both storage modes.
template <typename Ref> class FlatAdjacency final {
public:
  using value_type = std::pair<std::size_t, Ref>;

  FlatAdjacency() = default;
  FlatAdjacency(const FlatAdjacency &) = default;
  FlatAdjacency &operator=(const FlatAdjacency &) = default;

  FlatAdjacency(FlatAdjacency &&Other) noexcept
      : Inline{std::move(Other.Inline[0]), std::move(Other.Inline[1])},
        Heap(std::move(Other.Heap)), InlineSize(Other.InlineSize),
        UsingHeap(Other.UsingHeap) {
    Other.InlineSize = 0;
    Other.UsingHeap = false;
  }

  FlatAdjacency &operator=(FlatAdjacency &&Other) noexcept {
    if (this != &Other) {
      clear();
      Inline[0] = std::move(Other.Inline[0]);
      Inline[1] = std::move(Other.Inline[1]);
      Heap = std::move(Other.Heap);
      InlineSize = Other.InlineSize;
      UsingHeap = Other.UsingHeap;
      Other.InlineSize = 0;
      Other.UsingHeap = false;
    }
    return *this;
  }

  std::size_t size() const noexcept {
    return UsingHeap ? Heap.size() : static_cast<std::size_t>(InlineSize);
  }
  bool empty() const noexcept { return size() == 0; }

  const value_type *begin() const noexcept {
    return UsingHeap ? Heap.data() : Inline;
  }
  const value_type *end() const noexcept { return begin() + size(); }
  value_type *begin() noexcept { return UsingHeap ? Heap.data() : Inline; }
  value_type *end() noexcept { return begin() + size(); }

  const value_type &operator[](std::size_t Index) const noexcept {
    return begin()[Index];
  }

  value_type *find(std::size_t Key) noexcept {
    if (!UsingHeap) {
      for (unsigned char I = 0; I < InlineSize; ++I) {
        if (Inline[I].first == Key)
          return &Inline[I];
      }
      return end();
    }
    auto *B = Heap.data();
    auto *E = B + Heap.size();
    auto *It = std::lower_bound(
        B, E, Key, [](const value_type &Entry, std::size_t K) {
          return Entry.first < K;
        });
    return (It != E && It->first == Key) ? It : E;
  }

  const value_type *find(std::size_t Key) const noexcept {
    if (!UsingHeap) {
      for (unsigned char I = 0; I < InlineSize; ++I) {
        if (Inline[I].first == Key)
          return &Inline[I];
      }
      return end();
    }
    const auto *B = Heap.data();
    const auto *E = B + Heap.size();
    const auto *It = std::lower_bound(
        B, E, Key, [](const value_type &Entry, std::size_t K) {
          return Entry.first < K;
        });
    return (It != E && It->first == Key) ? It : E;
  }

  bool contains(std::size_t Key) const noexcept { return find(Key) != end(); }

  void insertUnique(std::size_t Key, const Ref &Val) {
    if (!UsingHeap) {
      if (InlineSize == 0) {
        Inline[0] = {Key, Val};
        InlineSize = 1;
        return;
      }
      if (InlineSize == 1) {
        if (Inline[0].first < Key) {
          Inline[1] = {Key, Val};
        } else {
          Inline[1] = std::move(Inline[0]);
          Inline[0] = {Key, Val};
        }
        InlineSize = 2;
        return;
      }
      // Transition from inline-2 to heap vector (sorted ascending).
      Heap.reserve(4);
      if (Key < Inline[0].first) {
        Heap.emplace_back(Key, Val);
        Heap.push_back(std::move(Inline[0]));
        Heap.push_back(std::move(Inline[1]));
      } else if (Key < Inline[1].first) {
        Heap.push_back(std::move(Inline[0]));
        Heap.emplace_back(Key, Val);
        Heap.push_back(std::move(Inline[1]));
      } else {
        Heap.push_back(std::move(Inline[0]));
        Heap.push_back(std::move(Inline[1]));
        Heap.emplace_back(Key, Val);
      }
      Inline[0].second.reset();
      Inline[1].second.reset();
      InlineSize = 0;
      UsingHeap = true;
      return;
    }
    if (Heap.empty() || Heap.back().first < Key) {
      Heap.emplace_back(Key, Val);
      return;
    }
    auto It = std::lower_bound(
        Heap.begin(), Heap.end(), Key,
        [](const value_type &Entry, std::size_t K) { return Entry.first < K; });
    Heap.emplace(It, Key, Val);
  }

  void erase(std::size_t Key) {
    if (!UsingHeap) {
      if (InlineSize == 1) {
        if (Inline[0].first == Key) {
          Inline[0].second.reset();
          InlineSize = 0;
        }
        return;
      }
      if (InlineSize == 2) {
        if (Inline[0].first == Key) {
          Inline[0] = std::move(Inline[1]);
          Inline[1].second.reset();
          InlineSize = 1;
        } else if (Inline[1].first == Key) {
          Inline[1].second.reset();
          InlineSize = 1;
        }
      }
      return;
    }
    auto It = std::lower_bound(
        Heap.begin(), Heap.end(), Key,
        [](const value_type &Entry, std::size_t K) { return Entry.first < K; });
    if (It != Heap.end() && It->first == Key) {
      Heap.erase(It);
    }
  }

  void clear() noexcept {
    if (UsingHeap) {
      Heap.clear();
    } else {
      for (unsigned char I = 0; I < InlineSize; ++I) {
        Inline[I].second.reset();
      }
      InlineSize = 0;
    }
  }

private:
  value_type Inline[2];
  std::vector<value_type> Heap;
  unsigned char InlineSize = 0;
  bool UsingHeap = false;
};

template <typename TransferT> class SparseElimination final {
public:
  using Factory = PathExprFactory<TransferT>;
  using Ref = typename Factory::Ref;
  using Adjacency = std::map<std::size_t, Ref>;
  using FastAdj = FlatAdjacency<Ref>;

  SparseElimination(const Factory &Exprs, std::vector<Ref> Base,
                    OrderingPolicy Policy, OrderPolicyOptions Options = {},
                    bool Forward = true, std::vector<std::size_t> NodeIds = {},
                    bool IdentityDiagonal = true,
                    FastConstructionStrategy RequestedStrategy =
                        FastConstructionStrategy::Baseline)
      : Exprs(Exprs), Base(std::move(Base)), Policy(Policy),
        Options(std::move(Options)), Forward(Forward),
        NodeIds(std::move(NodeIds)),
        FastMode(Exprs.fastConstructionEnabled()),
        NeedsWarm(
            order::requirements(Policy).expression_growth ||
            order::requirements(Policy).star_exposure),
        Succ(FastMode ? 0 : this->Base.size()),
        Pred(FastMode ? 0 : this->Base.size()),
        FastSucc(FastMode ? this->Base.size() : 0),
        FastPred(FastMode ? this->Base.size() : 0),
        SelfWeight(this->Base.size()),
        Dead(FastMode ? 0 : this->Base.size(), false),
        FastDead(FastMode ? this->Base.size() : 0, 0u),
        AllocationBaseline(Exprs.allocationCount()),
        StarBaseline(Exprs.starAllocationCount()) {
    const auto N = this->Base.size();
    order::validateOrderOptions(this->Options, Policy, N);
    if (FastMode && Forward && Policy == OrderingPolicy::HybridNoStar &&
        !this->Options.RecordTrace && !this->Options.MeasureLiveNodes) {
      PrefixOrder = RequestedStrategy == FastConstructionStrategy::PrefixOrder ||
                    RequestedStrategy == FastConstructionStrategy::SCCPrefix;
      DeferWarming = (RequestedStrategy == FastConstructionStrategy::SCC ||
                      RequestedStrategy == FastConstructionStrategy::SCCPrefix) &&
                     N < UnassignedComponent;
    }
    const Ref Zero = Exprs.zero();
    for (auto &Root : this->Base) {
      if (!Root) {
        Root = Zero;
      }
    }
    if (FastMode) {
      if (PrefixOrder && !DeferWarming) {
        for (const auto &Root : this->Base)
          if (!Factory::isZero(Root))
            warmSize(Root);
      }
      if (IdentityDiagonal && N > 0) {
        const Ref One = Exprs.one();
        SelfWeight.assign(N, One);
        if (!DeferWarming)
          warmSize(One);
      }
    } else if (IdentityDiagonal) {
      for (std::size_t I = 0; I < N; ++I) {
        addEdge(I, I, Exprs.one());
      }
    }
  }

  void addEdge(std::size_t Source, std::size_t Target, const Ref &Weight) {
    if (Source >= Base.size() || Target >= Base.size()) {
      throw std::invalid_argument(
          "APA sparse edge endpoint is outside the graph");
    }
    if (!Weight || Factory::isZero(Weight)) {
      return;
    }
    if (FastMode) {
      addEdgeFast(Source, Target, Weight, !DeferWarming);
      return;
    }
    auto It = Succ[Source].find(Target);
    Ref Merged =
        It == Succ[Source].end() ? Weight : Exprs.unite(It->second, Weight);
    Succ[Source][Target] = Merged;
    Pred[Target][Source] = Merged;
    if (Source == Target) {
      SelfWeight[Source] = Merged;
    }
    warmSize(Merged);
  }

  OrderSignals signals(std::size_t Node) const {
    if (FastMode) {
      if (PrefixOrder) {
        return order::collectPrefixSignals<TransferT>(
            FastPred[Node], FastSucc[Node], Base[Node], SelfWeight[Node], Exprs,
            Options);
      }
      return order::collectSignals<TransferT>(
          Node, FastPred[Node], FastSucc[Node], SelfWeight[Node], Exprs,
          Options, order::requirements(Policy),
          [&](std::size_t Source, std::size_t Target) {
            return FastSucc[Source].contains(Target);
          },
          /*DiagonalInAdjacency=*/false);
    }
    return order::collectSignals<TransferT>(
        Node, Pred[Node], Succ[Node], SelfWeight[Node], Exprs, Options,
        order::requirements(Policy),
        [&](std::size_t Source, std::size_t Target) {
          return Succ[Source].count(Target) != 0;
        });
  }

  std::vector<Ref> solve() {
    if (Started) {
      throw std::logic_error(
          "APA sparse elimination is a one-shot construction");
    }
    Started = true;
    if (FastMode) {
      return solveFast();
    }
    const auto N = Base.size();
    const auto AllocStart = Exprs.allocationCount();
    Diagnostics.initial_allocated_nodes = AllocStart - AllocationBaseline;
    Diagnostics.regions = 1;
    std::vector<std::size_t> Ranks;
    {
      ScopedNanoseconds Timer(Diagnostics.metadata_time_ns);
      Ranks = reversePostorderRanks();
    }
    auto Selector = [&]() {
      ScopedNanoseconds Timer(Diagnostics.selection_time_ns);
      return order::OnlineOrderSelector(Policy, Options, std::move(Ranks),
                                        Diagnostics, NodeIds);
    }();
    RecStar.resize(N);
    RecBase.resize(N);
    RecPreds.resize(N);
    QuerySummaries.assign(N, Exprs.zero());
    std::vector<std::size_t> Permutation;
    Permutation.reserve(N);
    measureLive();

    for (std::size_t Step = 0; Step < N; ++Step) {
      const auto V = Selector.chooseNext(
          [&](std::size_t Node) { return signals(Node); },
          [&](std::size_t Node) {
            const auto Self =
                static_cast<std::size_t>(static_cast<bool>(SelfWeight[Node]));
            return Pred[Node].size() + Succ[Node].size() - 2 * Self;
          });
      const auto BeforeAlloc = Exprs.allocationCount();
      const auto BeforeStar = Exprs.starAllocationCount();
      const Ref WStar =
          Exprs.star(SelfWeight[V] ? SelfWeight[V] : Exprs.zero());
      RecStar[V] = WStar;
      RecBase[V] = Base[V];
      Adjacency Predecessors = Pred[V], Successors = Succ[V];
      Predecessors.erase(V);
      Successors.erase(V);
      RecPreds[V] = Predecessors;

      for (const auto &SC : Successors) {
        if (!Factory::isZero(Base[V])) {
          Base[SC.first] = Exprs.unite(
              Base[SC.first], compose(compose(Base[V], WStar), SC.second));
        }
        Selector.markDirty(SC.first);
      }
      std::size_t Bypasses = 0;
      for (const auto &PR : Predecessors) {
        const Ref Left = compose(PR.second, WStar);
        for (const auto &SC : Successors) {
          addEdge(PR.first, SC.first, compose(Left, SC.second));
          ++Bypasses;
        }
        Selector.markDirty(PR.first);
      }
      measureLive();
      for (const auto &PR : Predecessors) {
        Succ[PR.first].erase(V);
      }
      for (const auto &SC : Successors) {
        Pred[SC.first].erase(V);
      }
      Succ[V].clear();
      Pred[V].clear();
      SelfWeight[V].reset();
      Base[V] = Exprs.zero();
      Dead[V] = true;
      Permutation.push_back(V);
      const auto Live = measureLive();
      Diagnostics.bypasses += Bypasses;
      if (Options.RecordTrace) {
        const auto &Sample = Selector.selectedScore(V);
        EliminationStepTrace Trace;
        Trace.step = Step;
        Trace.node = Sample.node;
        Trace.signals = Sample.signals;
        Trace.score = Sample.score;
        Trace.allocated_nodes = Exprs.allocationCount() - BeforeAlloc;
        Trace.allocated_stars = Exprs.starAllocationCount() - BeforeStar;
        Trace.live_nodes = Live.first;
        Trace.live_edges = Live.second;
        Trace.active_nodes = LastActive.first;
        Trace.active_edges = LastActive.second;
        Trace.bypasses = Bypasses;
        Diagnostics.trace.push_back(std::move(Trace));
      }
    }

    const auto BeforeBacksubstitution = Exprs.allocationCount();
    Diagnostics.elimination_allocated_nodes =
        BeforeBacksubstitution - AllocStart;
    for (auto It = Permutation.rbegin(); It != Permutation.rend(); ++It) {
      const auto V = *It;
      Ref Acc = RecBase[V];
      for (const auto &PR : RecPreds[V]) {
        Acc = Exprs.unite(Acc, compose(QuerySummaries[PR.first], PR.second));
      }
      QuerySummaries[V] = compose(Acc, RecStar[V]);
      measureLive();
      RecStar[V].reset();
      RecBase[V].reset();
      RecPreds[V].clear();
      measureLive();
    }
    Diagnostics.backsubstitution_allocated_nodes =
        Exprs.allocationCount() - BeforeBacksubstitution;
    Diagnostics.allocated_nodes = Exprs.allocationCount() - AllocationBaseline;
    Diagnostics.allocated_stars = Exprs.starAllocationCount() - StarBaseline;
    return QuerySummaries;
  }

  const OrderingDiagnostics &diagnostics() const { return Diagnostics; }

private:
  static constexpr auto UnassignedComponent =
      std::numeric_limits<std::uint32_t>::max();

  void addEdgeFast(std::size_t Source, std::size_t Target, const Ref &Weight,
                   bool Warm = true) {
    if (Source == Target) {
      Ref &Slot = SelfWeight[Source];
      Ref Merged = Slot ? Exprs.unite(Slot, Weight) : Weight;
      if (Merged.get() != Slot.get())
        Slot = std::move(Merged);
      if (Warm)
        warmSize(Slot);
      return;
    }
    auto &Out = FastSucc[Source];
    auto *It = Out.find(Target);
    if (It == Out.end()) {
      Out.insertUnique(Target, Weight);
      FastPred[Target].insertUnique(Source, Weight);
      if (Warm)
        warmSize(Weight);
      return;
    }
    Ref Merged = Exprs.unite(It->second, Weight);
    if (Merged.get() != It->second.get()) {
      It->second = Merged;
      auto *Rev = FastPred[Target].find(Source);
      assert(Rev != FastPred[Target].end());
      Rev->second = Merged;
    }
    if (Warm)
      warmSize(Merged);
  }

  struct FastComponents {
    // A flat node array avoids an allocation for each acyclic singleton.
    std::vector<std::uint32_t> OfNode;
    std::vector<std::size_t> Nodes;
    std::vector<std::size_t> Offsets;
  };

  FastComponents partitionFastGraph() {
    ScopedNanoseconds Timer(Diagnostics.metadata_time_ns);
    const auto N = Base.size();
    FastComponents Components;
    Components.OfNode.assign(N, UnassignedComponent);
    Components.Nodes.reserve(N);
    Components.Offsets.reserve(N + 1);
    Components.Offsets.push_back(0);
    std::vector<std::uint32_t> Index(N, 0), Low(N, 0);
    std::vector<std::size_t> Active;
    Active.reserve(N);
    std::vector<std::pair<std::size_t, std::size_t>> DFS;
    DFS.reserve(N);
    std::uint32_t NextIndex = 0;
    auto Discover = [&](std::size_t V) {
      Index[V] = Low[V] = ++NextIndex;
      Active.push_back(V);
      DFS.emplace_back(V, 0);
    };
    for (std::size_t Root = 0; Root < N; ++Root) {
      if (Index[Root] != 0)
        continue;
      Discover(Root);
      while (!DFS.empty()) {
        auto &Frame = DFS.back();
        const auto V = Frame.first;
        const auto &Adj = FastSucc[V];
        if (Frame.second < Adj.size()) {
          const auto W = Adj[Frame.second++].first;
          if (Index[W] == 0)
            Discover(W);
          else if (Components.OfNode[W] == UnassignedComponent)
            Low[V] = std::min(Low[V], Index[W]);
          continue;
        }
        if (Low[V] == Index[V]) {
          const auto Id =
              static_cast<std::uint32_t>(Components.Offsets.size() - 1);
          for (;;) {
            const auto W = Active.back();
            Active.pop_back();
            Components.OfNode[W] = Id;
            Components.Nodes.push_back(W);
            if (W == V)
              break;
          }
          Components.Offsets.push_back(Components.Nodes.size());
        }
        DFS.pop_back();
        if (!DFS.empty()) {
          const auto Parent = DFS.back().first;
          Low[Parent] = std::min(Low[Parent], Low[V]);
        }
      }
    }
    return Components;
  }

  bool solveBySCC(std::size_t AllocStart) {
    if (!DeferWarming || Base.empty())
      return false;
    const auto N = Base.size();
    if (!NodeIds.empty() && NodeIds.size() != N)
      throw std::invalid_argument("APA ordering node-ID map has the wrong size");
    auto Components = partitionFastGraph();
    const auto Count = Components.Offsets.size() - 1;
    auto HasLoop = [&](std::size_t V) {
      return SelfWeight[V] && !Factory::isOne(SelfWeight[V]) &&
             !Factory::isZero(SelfWeight[V]);
    };
    if (Count == 1 && (N > 1 || HasLoop(0))) {
      // Solving the original graph avoids remapping a whole cyclic region.
      for (std::size_t V = 0; V < N; ++V) {
        if (PrefixOrder && !Factory::isZero(Base[V]))
          warmSize(Base[V]);
        if (SelfWeight[V])
          warmSize(SelfWeight[V]);
        for (const auto &Edge : FastSucc[V])
          warmSize(Edge.second);
      }
      return false;
    }

    Diagnostics.scc_construction = true;
    Diagnostics.regions = 0;
    QuerySummaries.assign(N, Exprs.zero());
    std::vector<std::uint32_t> LocalIds;
    // Tarjan emits sinks first, so process components in reverse order.
    for (std::size_t Remaining = Count; Remaining > 0; --Remaining) {
      const auto Id = Remaining - 1;
      const auto Begin = Components.Offsets[Id];
      const auto End = Components.Offsets[Id + 1];
      const auto Size = End - Begin;
      auto ComponentBase = [&](std::size_t V) {
        Ref Acc = std::move(Base[V]);
        for (const auto &Edge : FastPred[V])
          if (Components.OfNode[Edge.first] != Id)
            Acc = Exprs.unite(Acc,
                              compose(QuerySummaries[Edge.first], Edge.second));
        return Acc;
      };

      if (Size == 1 && !HasLoop(Components.Nodes[Begin])) {
        const auto V = Components.Nodes[Begin];
        QuerySummaries[V] = ComponentBase(V);
        ++Diagnostics.selected_nodes;
        continue;
      }

      if (LocalIds.empty())
        LocalIds.resize(N);
      std::sort(Components.Nodes.begin() + Begin,
                Components.Nodes.begin() + End);
      std::vector<Ref> SubBase(Size);
      std::vector<std::size_t> SubNodeIds(Size);
      for (std::size_t I = 0; I < Size; ++I) {
        const auto V = Components.Nodes[Begin + I];
        LocalIds[V] = static_cast<std::uint32_t>(I);
        SubNodeIds[I] = NodeIds.empty() ? V : NodeIds[V];
        SubBase[I] = ComponentBase(V);
      }

      SparseElimination Sub(
          Exprs, std::move(SubBase), Policy, Options, Forward,
          std::move(SubNodeIds), /*IdentityDiagonal=*/false,
          PrefixOrder ? FastConstructionStrategy::PrefixOrder
                      : FastConstructionStrategy::Baseline);
      for (std::size_t I = 0; I < Size; ++I) {
        const auto V = Components.Nodes[Begin + I];
        if (SelfWeight[V])
          Sub.addEdge(I, I, SelfWeight[V]);
        for (const auto &Edge : FastSucc[V])
          if (Components.OfNode[Edge.first] == Id)
            Sub.addEdge(I, LocalIds[Edge.first], Edge.second);
      }
      auto Summaries = Sub.solve();
      for (std::size_t I = 0; I < Size; ++I)
        QuerySummaries[Components.Nodes[Begin + I]] = std::move(Summaries[I]);
      Diagnostics.append(Sub.diagnostics());
    }

    const auto Total = Exprs.allocationCount();
    Diagnostics.regions = std::max<std::size_t>(1, Diagnostics.regions);
    Diagnostics.initial_allocated_nodes = AllocStart - AllocationBaseline;
    Diagnostics.backsubstitution_allocated_nodes =
        Total - AllocStart - Diagnostics.elimination_allocated_nodes;
    Diagnostics.allocated_nodes = Total - AllocationBaseline;
    Diagnostics.allocated_stars = Exprs.starAllocationCount() - StarBaseline;
    return true;
  }

  std::vector<Ref> solveFast() {
    const auto N = Base.size();
    const auto AllocStart = Exprs.allocationCount();
    Diagnostics.initial_allocated_nodes = AllocStart - AllocationBaseline;
    Diagnostics.regions = 1;
    Diagnostics.fast_construction = true;
    if (solveBySCC(AllocStart))
      return std::move(QuerySummaries);
    Diagnostics.prefix_ordering = PrefixOrder;
    std::vector<std::size_t> Ranks;
    {
      ScopedNanoseconds Timer(Diagnostics.metadata_time_ns);
      Ranks = reversePostorderRanksFast();
    }
    auto Selector = [&]() {
      ScopedNanoseconds Timer(Diagnostics.selection_time_ns);
      return order::OnlineOrderSelector(Policy, Options, std::move(Ranks),
                                        Diagnostics, NodeIds, true);
    }();
    const Ref Zero = Exprs.zero();
    RecStar.resize(N);
    RecBase.resize(N);
    FastRecPreds.resize(N);
    QuerySummaries.assign(N, Zero);
    std::vector<std::size_t> Permutation;
    Permutation.reserve(N);
    measureLiveFast();

    for (std::size_t Step = 0; Step < N; ++Step) {
      const auto V = Selector.chooseNext(
          [&](std::size_t Node) { return signals(Node); },
          [&](std::size_t Node) {
            return FastPred[Node].size() + FastSucc[Node].size();
          });
      const auto BeforeAlloc = Exprs.allocationCount();
      const auto BeforeStar = Exprs.starAllocationCount();
      const Ref WStar = Exprs.star(SelfWeight[V] ? SelfWeight[V] : Zero);
      RecStar[V] = WStar;
      RecBase[V] = Base[V];
      FastRecPreds[V] = std::move(FastPred[V]);
      const auto &Predecessors = FastRecPreds[V];
      const auto &Successors = FastSucc[V];

      if (!Successors.empty()) {
        if (!Factory::isZero(Base[V])) {
          const Ref BaseVStar = compose(Base[V], WStar);
          for (const auto &SC : Successors) {
            Base[SC.first] =
                Exprs.unite(Base[SC.first], compose(BaseVStar, SC.second));
            if (PrefixOrder)
              warmSize(Base[SC.first]);
            Selector.markDirty(SC.first);
          }
        } else {
          for (const auto &SC : Successors) {
            Selector.markDirty(SC.first);
          }
        }
      }
      std::size_t Bypasses = 0;
      for (const auto &PR : Predecessors) {
        const Ref Left = compose(PR.second, WStar);
        for (const auto &SC : Successors) {
          addEdgeFast(PR.first, SC.first, compose(Left, SC.second));
          ++Bypasses;
        }
        Selector.markDirty(PR.first);
      }
      measureLiveFast();
      for (const auto &PR : Predecessors) {
        FastSucc[PR.first].erase(V);
      }
      for (const auto &SC : Successors) {
        FastPred[SC.first].erase(V);
      }
      FastSucc[V].clear();
      SelfWeight[V].reset();
      Base[V] = Zero;
      FastDead[V] = 1u;
      Permutation.push_back(V);
      const auto Live = measureLiveFast();
      Diagnostics.bypasses += Bypasses;
      if (Options.RecordTrace) {
        const auto &Sample = Selector.selectedScore(V);
        EliminationStepTrace Trace;
        Trace.step = Step;
        Trace.node = Sample.node;
        Trace.signals = Sample.signals;
        Trace.score = Sample.score;
        Trace.allocated_nodes = Exprs.allocationCount() - BeforeAlloc;
        Trace.allocated_stars = Exprs.starAllocationCount() - BeforeStar;
        Trace.live_nodes = Live.first;
        Trace.live_edges = Live.second;
        Trace.active_nodes = LastActive.first;
        Trace.active_edges = LastActive.second;
        Trace.bypasses = Bypasses;
        Diagnostics.trace.push_back(std::move(Trace));
      }
    }

    const auto BeforeBacksubstitution = Exprs.allocationCount();
    Diagnostics.elimination_allocated_nodes =
        BeforeBacksubstitution - AllocStart;
    const bool TrackLive = Options.MeasureLiveNodes || Options.RecordTrace;
    for (auto It = Permutation.rbegin(); It != Permutation.rend(); ++It) {
      const auto V = *It;
      Ref Acc = TrackLive ? RecBase[V] : std::move(RecBase[V]);
      for (const auto &PR : FastRecPreds[V]) {
        Acc = Exprs.unite(Acc, compose(QuerySummaries[PR.first], PR.second));
      }
      QuerySummaries[V] = compose(Acc, RecStar[V]);
      if (TrackLive) {
        measureLiveFast();
      }
      RecStar[V].reset();
      RecBase[V].reset();
      FastRecPreds[V].clear();
      if (TrackLive) {
        measureLiveFast();
      }
    }
    Diagnostics.backsubstitution_allocated_nodes =
        Exprs.allocationCount() - BeforeBacksubstitution;
    Diagnostics.allocated_nodes = Exprs.allocationCount() - AllocationBaseline;
    Diagnostics.allocated_stars = Exprs.starAllocationCount() - StarBaseline;
    return QuerySummaries;
  }

  void warmSize(const Ref &Root) {
    if (NeedsWarm) {
      ScopedNanoseconds Timer(Diagnostics.metadata_time_ns);
      Exprs.cacheReachableNodeCount(Root, Options.DAGSizeCap);
    }
  }

  Ref compose(const Ref &A, const Ref &B) const {
    return Forward ? Exprs.concat(A, B) : Exprs.concat(B, A);
  }

  std::vector<std::size_t> reversePostorderRanksFast() const {
    const auto N = Base.size();
    const auto &InputSucc = Forward ? FastSucc : FastPred;
    std::vector<std::uint8_t> Seen(N, 0u);
    std::vector<std::size_t> Postorder;
    Postorder.reserve(N);
    std::vector<std::pair<std::size_t, std::size_t>> Stack;
    Stack.reserve(N);

    auto VisitRoot = [&](std::size_t Root) {
      if (Seen[Root]) {
        return;
      }
      Seen[Root] = 1u;
      Stack.emplace_back(Root, 0u);
      while (!Stack.empty()) {
        auto &Top = Stack.back();
        const auto &Adj = InputSucc[Top.first];
        if (Top.second >= Adj.size()) {
          Postorder.push_back(Top.first);
          Stack.pop_back();
          continue;
        }
        const auto Child = Adj[Top.second++].first;
        if (!Seen[Child]) {
          Seen[Child] = 1u;
          Stack.emplace_back(Child, 0u);
        }
      }
    };

    for (std::size_t I = 0; I < N; ++I) {
      if (!Factory::isZero(Base[I])) {
        VisitRoot(I);
      }
    }
    for (std::size_t I = 0; I < N; ++I) {
      VisitRoot(I);
    }
    std::vector<std::size_t> Ranks(N);
    for (std::size_t I = 0; I < N; ++I) {
      Ranks[Postorder[N - 1 - I]] = I;
    }
    return Ranks;
  }

  std::vector<std::size_t> reversePostorderRanks() const {
    const auto N = Base.size();
    const auto &InputSucc = Forward ? Succ : Pred;
    std::vector<bool> Seen(N, false);
    std::vector<std::size_t> Roots, Postorder;
    for (std::size_t I = 0; I < N; ++I) {
      if (!Factory::isZero(Base[I])) {
        Roots.push_back(I);
      }
    }
    for (std::size_t I = 0; I < N; ++I) {
      Roots.push_back(I);
    }
    using Frame = std::pair<std::size_t, typename Adjacency::const_iterator>;
    for (auto Root : Roots) {
      if (Seen[Root]) {
        continue;
      }
      Seen[Root] = true;
      std::vector<Frame> Stack{{Root, InputSucc[Root].begin()}};
      while (!Stack.empty()) {
        auto &Top = Stack.back();
        if (Top.second == InputSucc[Top.first].end()) {
          Postorder.push_back(Top.first);
          Stack.pop_back();
          continue;
        }
        const auto Child = (Top.second++)->first;
        if (!Seen[Child]) {
          Seen[Child] = true;
          Stack.emplace_back(Child, InputSucc[Child].begin());
        }
      }
    }
    std::vector<std::size_t> Ranks(N);
    for (std::size_t I = 0; I < N; ++I) {
      Ranks[Postorder[N - 1 - I]] = I;
    }
    return Ranks;
  }

  std::pair<std::size_t, std::size_t> measureLiveFast() {
    if (!Options.MeasureLiveNodes && !Options.RecordTrace) {
      return {0, 0};
    }
    std::vector<Ref> Roots;
    for (std::size_t I = 0; I < Base.size(); ++I) {
      if (!FastDead[I] && !Factory::isZero(Base[I])) {
        Roots.push_back(Base[I]);
      }
      if (SelfWeight[I]) {
        Roots.push_back(SelfWeight[I]);
      }
      for (const auto &Edge : FastSucc[I]) {
        Roots.push_back(Edge.second);
      }
    }
    LastActive = countDag<TransferT>(Roots);
    Diagnostics.peak_active_nodes =
        std::max(Diagnostics.peak_active_nodes, LastActive.first);
    Diagnostics.peak_active_edges =
        std::max(Diagnostics.peak_active_edges, LastActive.second);
    for (std::size_t I = 0; I < RecStar.size(); ++I) {
      Roots.push_back(RecStar[I]);
      Roots.push_back(RecBase[I]);
      Roots.push_back(QuerySummaries[I]);
      for (const auto &Edge : FastRecPreds[I])
        Roots.push_back(Edge.second);
    }
    const auto Live = countDag<TransferT>(Roots);
    Diagnostics.peak_live_nodes =
        std::max(Diagnostics.peak_live_nodes, Live.first);
    Diagnostics.peak_live_edges =
        std::max(Diagnostics.peak_live_edges, Live.second);
    return Live;
  }

  std::pair<std::size_t, std::size_t> measureLive() {
    if (!Options.MeasureLiveNodes && !Options.RecordTrace) {
      return {0, 0};
    }
    std::vector<Ref> Roots;
    for (std::size_t I = 0; I < Base.size(); ++I) {
      if (!Dead[I] && !Factory::isZero(Base[I])) {
        Roots.push_back(Base[I]);
      }
      for (const auto &Edge : Succ[I]) {
        Roots.push_back(Edge.second);
      }
    }
    LastActive = countDag<TransferT>(Roots);
    Diagnostics.peak_active_nodes =
        std::max(Diagnostics.peak_active_nodes, LastActive.first);
    Diagnostics.peak_active_edges =
        std::max(Diagnostics.peak_active_edges, LastActive.second);
    for (std::size_t I = 0; I < RecStar.size(); ++I) {
      Roots.push_back(RecStar[I]);
      Roots.push_back(RecBase[I]);
      Roots.push_back(QuerySummaries[I]);
      for (const auto &Edge : RecPreds[I])
        Roots.push_back(Edge.second);
    }
    const auto Live = countDag<TransferT>(Roots);
    Diagnostics.peak_live_nodes =
        std::max(Diagnostics.peak_live_nodes, Live.first);
    Diagnostics.peak_live_edges =
        std::max(Diagnostics.peak_live_edges, Live.second);
    return Live;
  }

  const Factory &Exprs;
  std::vector<Ref> Base;
  OrderingPolicy Policy;
  OrderPolicyOptions Options;
  bool Forward;
  std::vector<std::size_t> NodeIds;
  bool FastMode = false;
  bool PrefixOrder = false;
  bool DeferWarming = false;
  bool NeedsWarm = false;
  std::vector<Adjacency> Succ, Pred;
  std::vector<FastAdj> FastSucc, FastPred;
  std::vector<Ref> SelfWeight;
  std::vector<bool> Dead;
  std::vector<std::uint8_t> FastDead;
  OrderingDiagnostics Diagnostics;
  bool Started = false;
  std::size_t AllocationBaseline, StarBaseline;
  std::vector<Ref> RecStar, RecBase, QuerySummaries;
  std::vector<Adjacency> RecPreds;
  std::vector<FastAdj> FastRecPreds;
  std::pair<std::size_t, std::size_t> LastActive{0, 0};
};

} // namespace detail
} // namespace elimination

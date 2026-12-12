#pragma once

#include "Dataflow/VASCO/Core/DirectedGraph.h"
#include "Dataflow/VASCO/Core/GraphLayout.h"
#include "Dataflow/VASCO/Support/PseudoTopologicalOrder.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace vasco {

template <typename N> struct WorkItemComparator {
  using OrderMap = std::map<N, std::size_t>;

  std::shared_ptr<const OrderMap> Numbers = std::make_shared<const OrderMap>();

  bool operator()(const std::optional<N> &LHS,
                  const std::optional<N> &RHS) const {
    const auto RankOf = [&](const std::optional<N> &Item) -> std::size_t {
      if (!Item.has_value()) {
        return std::numeric_limits<std::size_t>::max();
      }
      auto It = Numbers->find(*Item);
      if (It == Numbers->end()) {
        return std::numeric_limits<std::size_t>::max() - 1;
      }
      return It->second;
    };

    const auto LRank = RankOf(LHS);
    const auto RRank = RankOf(RHS);
    if (LRank != RRank) {
      return LRank < RRank;
    }
    if (!LHS.has_value() || !RHS.has_value()) {
      return false;
    }
    return std::less<N>()(*LHS, *RHS);
  }
};

template <typename M, typename N, typename A> class Context {
public:
  using GraphPtr = std::shared_ptr<const DirectedGraph<N>>;
  using LayoutPtr = std::shared_ptr<const GraphLayout<N>>;
  using WorkItem = std::optional<N>;
  using WorkListType = IndexedWorkList<N>;

  struct SummarySnapshot {
    A Value;
    std::size_t Version = 0;
  };
  // Published summaries are immutable. C++17 atomic shared_ptr operations make
  // the generic value and its version visible as one coherent observation.
  using SummarySnapshotPtr = std::shared_ptr<const SummarySnapshot>;

  inline static std::size_t Count = 0;
  inline static std::size_t TotalNodes = 0;
  inline static std::size_t LiveNodes = 0;

  explicit Context(M Method)
      : Analysed(false), Method(std::move(Method)), Id(++Count) {}

  Context(M Method, GraphPtr Graph, bool Reverse)
      : Context(std::move(Method),
                Graph ? GraphLayout<N>::build(std::move(Graph), Reverse)
                      : LayoutPtr{}) {}

  Context(M Method, LayoutPtr Layout)
      : Analysed(false), Layout(std::move(Layout)),
        Graph(this->Layout ? this->Layout->graph() : GraphPtr{}),
        Method(std::move(Method)), Id(++Count), WorkList(this->Layout) {
    if (this->Layout) {
      const std::size_t NumNodes = this->Layout->size();
      TotalNodes += NumNodes;
      LiveNodes += NumNodes;
    }
  }

  bool operator<(const Context &Other) const { return Id < Other.Id; }

  void freeMemory() {
    if (Freed.load(std::memory_order_acquire)) {
      return;
    }
    if (Layout) {
      LiveNodes -= Layout->size();
    } else if (Graph) {
      LiveNodes -= Graph->size();
    }
    InValues.clear();
    InValues.shrink_to_fit();
    OutValues.clear();
    OutValues.shrink_to_fit();
    Evaluated.clear();
    Evaluated.shrink_to_fit();
    ExtraInValues.reset();
    ExtraOutValues.reset();
    EdgeValues.clear();
    Layout.reset();
    Graph.reset();
    WorkList.releaseStorage();
    WorkListOfEdges.clear();
    Freed.store(true, std::memory_order_release);
  }

  GraphPtr getControlFlowGraph() const { return Graph; }
  const LayoutPtr &getGraphLayout() const noexcept { return Layout; }

  static std::size_t getCount() { return Count; }

  const A &getEntryValue() const { return EntryValue; }
  const A &getExitValue() const { return ExitValue; }
  std::size_t getId() const noexcept { return Id; }
  const M &getMethod() const { return Method; }

  std::recursive_mutex &mutex() const { return Mutex; }

  void initializeValues(const A &TopValue) {
    if (!Layout) {
      return;
    }
    const std::size_t NumNodes = Layout->size();
    InValues.assign(NumNodes, TopValue);
    OutValues.assign(NumNodes, TopValue);
    Evaluated.assign(NumNodes, 0);
  }

  std::optional<A> getEdgeValue(const N &From, const N &To) const {
    auto It = EdgeValues.find(std::make_pair(From, To));
    if (It == EdgeValues.end()) {
      return std::nullopt;
    }
    return It->second;
  }

  void setEdgeValue(const N &From, const N &To, const A &Value) {
    EdgeValues[std::make_pair(From, To)] = Value;
  }

  const A &getValueAfterById(std::size_t NodeId) const noexcept {
    assert(NodeId < OutValues.size());
    return OutValues[NodeId];
  }

  const A &getValueBeforeById(std::size_t NodeId) const noexcept {
    assert(NodeId < InValues.size());
    return InValues[NodeId];
  }

  void setValueAfterById(std::size_t NodeId, const A &Value) {
    assert(NodeId < OutValues.size());
    OutValues[NodeId] = Value;
  }

  void setValueAfterById(std::size_t NodeId, A &&Value) {
    assert(NodeId < OutValues.size());
    OutValues[NodeId] = std::move(Value);
  }

  void setValueBeforeById(std::size_t NodeId, const A &Value) {
    assert(NodeId < InValues.size());
    InValues[NodeId] = Value;
  }

  void setValueBeforeById(std::size_t NodeId, A &&Value) {
    assert(NodeId < InValues.size());
    InValues[NodeId] = std::move(Value);
  }

  bool isNodeEvaluated(std::size_t NodeId) const noexcept {
    return NodeId < Evaluated.size() && Evaluated[NodeId] != 0;
  }

  void markNodeEvaluated(std::size_t NodeId) noexcept {
    if (NodeId < Evaluated.size()) {
      Evaluated[NodeId] = 1;
    }
  }

  const A &getValueAfter(const N &Node) const {
    if (Layout) {
      const std::size_t Id = Layout->findNode(Node);
      if (Id != GraphLayout<N>::InvalidId && Id < OutValues.size()) {
        return OutValues[Id];
      }
    }
    if (ExtraOutValues) {
      return ExtraOutValues->at(Node);
    }
    throw std::out_of_range("VASCO Context::getValueAfter: node not found");
  }

  const A &getValueBefore(const N &Node) const {
    if (Layout) {
      const std::size_t Id = Layout->findNode(Node);
      if (Id != GraphLayout<N>::InvalidId && Id < InValues.size()) {
        return InValues[Id];
      }
    }
    if (ExtraInValues) {
      return ExtraInValues->at(Node);
    }
    throw std::out_of_range("VASCO Context::getValueBefore: node not found");
  }

  WorkListType &getWorkList() noexcept { return WorkList; }
  const WorkListType &getWorkList() const noexcept { return WorkList; }

  std::deque<std::pair<N, N>> &getWorkListOfEdges() { return WorkListOfEdges; }
  const std::deque<std::pair<N, N>> &getWorkListOfEdges() const {
    return WorkListOfEdges;
  }

  bool isAnalysed() const noexcept {
    return Analysed.load(std::memory_order_acquire);
  }
  bool isFreed() const noexcept {
    return Freed.load(std::memory_order_acquire);
  }
  bool hasPublishedSummary() const noexcept {
    return NextSummaryVersion.load(std::memory_order_acquire) != 0;
  }

  SummarySnapshotPtr getSummarySnapshot() const {
    return std::atomic_load_explicit(&PublishedSummary,
                                     std::memory_order_acquire);
  }

  const SummarySnapshotPtr &getSummarySnapshotSequential() const noexcept {
    return PublishedSummary;
  }

  std::size_t getSummaryVersion() const {
    const auto Snapshot = getSummarySnapshot();
    return Snapshot ? Snapshot->Version : 0;
  }

  void markAnalysed() noexcept {
    Analysed.store(true, std::memory_order_release);
  }
  void unmarkAnalysed() noexcept {
    Analysed.store(false, std::memory_order_release);
  }

  std::size_t publishSummary(const A &Value) {
    const std::size_t Version =
        NextSummaryVersion.fetch_add(1, std::memory_order_relaxed) + 1;
    SummarySnapshotPtr Snapshot =
        std::make_shared<const SummarySnapshot>(SummarySnapshot{Value, Version});
    std::atomic_store_explicit(&PublishedSummary, std::move(Snapshot),
                               std::memory_order_release);
    markAnalysed();
    return Version;
  }

  std::size_t publishSummarySequential(const A &Value) {
    const std::size_t Version =
        NextSummaryVersion.fetch_add(1, std::memory_order_relaxed) + 1;
    PublishedSummary =
        std::make_shared<const SummarySnapshot>(SummarySnapshot{Value, Version});
    Analysed.store(true, std::memory_order_relaxed);
    return Version;
  }

  void setEntryValue(const A &Value) { EntryValue = Value; }
  void setEntryValue(A &&Value) { EntryValue = std::move(Value); }
  void setExitValue(const A &Value) { ExitValue = Value; }
  void setExitValue(A &&Value) { ExitValue = std::move(Value); }

  void setValueAfter(const N &Node, const A &Value) {
    if (Layout) {
      const std::size_t Id = Layout->findNode(Node);
      if (Id != GraphLayout<N>::InvalidId) {
        if (OutValues.size() < Layout->size()) {
          OutValues.resize(Layout->size());
        }
        OutValues[Id] = Value;
        return;
      }
    }
    if (!ExtraOutValues) {
      ExtraOutValues.emplace();
    }
    (*ExtraOutValues)[Node] = Value;
  }

  void setValueBefore(const N &Node, const A &Value) {
    if (Layout) {
      const std::size_t Id = Layout->findNode(Node);
      if (Id != GraphLayout<N>::InvalidId) {
        if (InValues.size() < Layout->size()) {
          InValues.resize(Layout->size());
        }
        InValues[Id] = Value;
        return;
      }
    }
    if (!ExtraInValues) {
      ExtraInValues.emplace();
    }
    (*ExtraInValues)[Node] = Value;
  }

private:
  std::atomic<bool> Analysed{false};
  std::atomic<bool> Freed{false};
  std::atomic<std::size_t> NextSummaryVersion{0};
  mutable SummarySnapshotPtr PublishedSummary;
  mutable std::recursive_mutex Mutex;
  LayoutPtr Layout;
  GraphPtr Graph;
  A EntryValue{};
  A ExitValue{};
  M Method;
  std::size_t Id = 0;

  std::vector<A> OutValues;
  std::vector<A> InValues;
  std::vector<std::uint8_t> Evaluated;
  std::optional<std::map<N, A>> ExtraOutValues;
  std::optional<std::map<N, A>> ExtraInValues;
  std::map<std::pair<N, N>, A> EdgeValues;

  WorkListType WorkList;
  std::deque<std::pair<N, N>> WorkListOfEdges;
};

} // namespace vasco

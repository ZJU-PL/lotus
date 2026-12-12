#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/ADT/DenseMap.h"

namespace elimination {

template <typename TransferT> class PathExprFactory {
public:
  enum class Kind { Zero, One, Atom, Union, Concat, Star };

  struct Expr final {
    explicit Expr(Kind K) : K(K), Id(K == Kind::One ? 1u : 0u) {}
    Expr(Kind K, TransferT Transfer, std::uint32_t Id = 0)
        : K(K), Id(Id),
          Transfer(std::make_shared<TransferT>(std::move(Transfer))) {}
    Expr(Kind K, std::shared_ptr<const Expr> L, std::shared_ptr<const Expr> R,
         std::uint32_t Id = 0)
        : K(K), Id(Id), L(std::move(L)), R(std::move(R)) {}
    Expr(Kind K, std::shared_ptr<const Expr> Sub, std::uint32_t Id = 0)
        : K(K), Id(Id), L(std::move(Sub)) {}

    Kind K;
    std::uint32_t Id = 0;
    std::shared_ptr<const TransferT> Transfer;
    std::shared_ptr<const Expr> L;
    std::shared_ptr<const Expr> R;
  };

  using Ref = std::shared_ptr<const Expr>;

  PathExprFactory() = default;
  explicit PathExprFactory(bool FastConstruction) : FastMeta(FastConstruction) {}

  bool fastConstructionEnabled() const { return FastMeta; }

  // Dynamic allocations only: static Zero/One singleton nodes are excluded.
  std::size_t allocationCount() const {
    return Atoms.size() + AtomIndex.size() + Unions.size() + Concats.size() +
           Stars.size();
  }
  std::size_t starAllocationCount() const { return Stars.size(); }

  // Metadata lives beside immutable nodes, keyed by root and cap. Construction
  // warms this cache; order scoring only reads it and never traverses the DAG.
  std::optional<std::size_t>
  cachedReachableNodeCount(const Ref &E, std::size_t Cap = 0) const {
    if (FastMeta && FastCapSet && E && Cap == FastCap) {
      const auto Id = E->Id;
      if (Id < FastCount.size() && NodesById[Id] == E.get() &&
          FastCount[Id] != 0) {
        return FastCount[Id] - 1u;
      }
    }
    if (FastMeta && Sizes.empty()) {
      return std::nullopt;
    }
    auto It = Sizes.find(E.get());
    if (It == Sizes.end()) {
      return std::nullopt;
    }
    auto Count = It->second.Counts.find(Cap);
    return Count == It->second.Counts.end()
               ? std::nullopt
               : std::optional<std::size_t>(Count->second);
  }

  std::size_t cacheReachableNodeCount(const Ref &E, std::size_t Cap = 0) const {
    if (FastMeta && E) {
      ensureFastBase();
      if (!FastCapSet && Cap < 0xFFFFFFFFu) {
        FastCap = Cap;
        FastCapSet = true;
      }
      const auto Id = E->Id;
      if (FastCapSet && Cap == FastCap && Id < NodesById.size() &&
          NodesById[Id] == E.get()) {
        if (Id >= FastCount.size()) {
          FastCount.resize(NodesById.size(), 0);
        }
        if (FastCount[Id] != 0) {
          return static_cast<std::size_t>(FastCount[Id] - 1u);
        }
        if (E->K == Kind::Zero) {
          FastCount[Id] = 1u;
          return 0u;
        }
        if (E->K == Kind::One || E->K == Kind::Atom) {
          FastCount[Id] = 2u;
          return 1u;
        }
        if (!Sizes.empty()) {
          if (auto Count = cachedReachableNodeCount(E, Cap)) {
            return *Count;
          }
        }
        const std::size_t Total = traverseFast(E.get(), Cap);
        if (Total < 0xFFFFFFFFu) {
          FastCount[Id] = static_cast<std::uint32_t>(Total + 1u);
        } else {
          auto &Entry = Sizes[E.get()];
          Entry.Root = E;
          Entry.Counts[Cap] = Total;
        }
        return Total;
      }
    }
    if (auto Count = cachedReachableNodeCount(E, Cap)) {
      return *Count;
    }
    std::unordered_set<const Expr *> Seen;
    std::vector<const Expr *> Pending;
    if (E && !isZero(E)) {
      Pending.push_back(E.get());
    }
    while (!Pending.empty() && (Cap == 0 || Seen.size() < Cap)) {
      const auto *Node = Pending.back();
      Pending.pop_back();
      if (!Seen.insert(Node).second) {
        continue;
      }
      if (Node->L) {
        Pending.push_back(Node->L.get());
      }
      if (Node->R) {
        Pending.push_back(Node->R.get());
      }
    }
    auto &Entry = Sizes[E.get()];
    Entry.Root =
        E; // Prevent address reuse for roots imported from other factories.
    Entry.Counts[Cap] = Seen.size();
    return Seen.size();
  }

  Ref zero() const {
    static const Ref Zero = std::make_shared<Expr>(Kind::Zero);
    return Zero;
  }

  Ref one() const {
    static const Ref One = std::make_shared<Expr>(Kind::One);
    return One;
  }

  Ref atom(TransferT T) const {
    if constexpr (is_equality_comparable<TransferT>::value &&
                  is_std_hashable<TransferT>::value) {
      const std::size_t H = std::hash<TransferT>{}(T);
      const auto Range = AtomIndex.equal_range(H);
      for (auto It = Range.first; It != Range.second; ++It) {
        if (*It->second->Transfer == T) {
          return It->second;
        }
      }
      auto Node = mintAtom(std::move(T));
      AtomIndex.emplace(H, Node);
      return Node;
    } else if constexpr (is_equality_comparable<TransferT>::value) {
      for (const auto &Existing : Atoms) {
        if (*Existing->Transfer == T) {
          return Existing;
        }
      }
      auto Node = mintAtom(std::move(T));
      Atoms.push_back(Node);
      return Node;
    } else {
      auto Node = mintAtom(std::move(T));
      Atoms.push_back(Node);
      return Node;
    }
  }

  Ref unite(const Ref &A, const Ref &B) const {
    if (isZero(A)) {
      return B;
    }
    if (isZero(B)) {
      return A;
    }
    if (A == B) {
      return A;
    }
    const BinaryKey Key{A.get(), B.get()};
    auto [It, Inserted] = Unions.try_emplace(Key);
    if (Inserted) {
      It->second = mintBinary(Kind::Union, A, B);
    }
    return It->second;
  }

  Ref concat(const Ref &A, const Ref &B) const {
    if (isZero(A) || isZero(B)) {
      return zero();
    }
    if (isOne(A)) {
      return B;
    }
    if (isOne(B)) {
      return A;
    }
    const BinaryKey Key{A.get(), B.get()};
    auto [It, Inserted] = Concats.try_emplace(Key);
    if (Inserted) {
      It->second = mintBinary(Kind::Concat, A, B);
    }
    return It->second;
  }

  Ref star(const Ref &A) const {
    if (isZero(A) || isOne(A)) {
      return one();
    }
    if (A->K == Kind::Star) {
      return A;
    }
    auto [It, Inserted] = Stars.try_emplace(A.get());
    if (Inserted) {
      It->second = mintStar(A);
    }
    return It->second;
  }

  static bool isZero(const Ref &E) { return E && E->K == Kind::Zero; }
  static bool isOne(const Ref &E) { return E && E->K == Kind::One; }

private:
  void ensureFastBase() const {
    if (NodesById.empty()) {
      NodesById.reserve(128);
      NodesById.push_back(zero().get());
      NodesById.push_back(one().get());
    }
  }

  std::uint32_t nextFastId() const {
    if (!FastMeta) {
      return 0u;
    }
    ensureFastBase();
    return static_cast<std::uint32_t>(NodesById.size());
  }

  Ref mintAtom(TransferT &&T) const {
    const auto Id = nextFastId();
    auto Node = std::make_shared<Expr>(Kind::Atom, std::move(T), Id);
    if (FastMeta) {
      NodesById.push_back(Node.get());
    }
    return Node;
  }

  Ref mintBinary(Kind K, const Ref &L, const Ref &R) const {
    const auto Id = nextFastId();
    auto Node = std::make_shared<Expr>(K, L, R, Id);
    if (FastMeta) {
      NodesById.push_back(Node.get());
    }
    return Node;
  }

  Ref mintStar(const Ref &Sub) const {
    const auto Id = nextFastId();
    auto Node = std::make_shared<Expr>(Kind::Star, Sub, Id);
    if (FastMeta) {
      NodesById.push_back(Node.get());
    }
    return Node;
  }

  std::size_t traverseFast(const Expr *Root, std::size_t Cap) const {
    const auto TableSize = NodesById.size();
    if (VisitStamp.size() < TableSize) {
      VisitStamp.resize(TableSize, 0u);
    }
    if (++CurrentStamp == 0u) {
      std::fill(VisitStamp.begin(), VisitStamp.end(), 0u);
      CurrentStamp = 1u;
    }
    const auto Stamp = CurrentStamp;
    PendingBuf.clear();
    PendingBuf.push_back(Root);
    std::unordered_set<const Expr *> ForeignSeen;
    std::size_t Count = 0;
    while (!PendingBuf.empty() && (Cap == 0 || Count < Cap)) {
      const auto *Node = PendingBuf.back();
      PendingBuf.pop_back();
      const auto NId = Node->Id;
      if (NId < TableSize && NodesById[NId] == Node) {
        if (VisitStamp[NId] == Stamp) {
          continue;
        }
        VisitStamp[NId] = Stamp;
      } else {
        if (!ForeignSeen.insert(Node).second) {
          continue;
        }
      }
      ++Count;
      if (Node->L) {
        PendingBuf.push_back(Node->L.get());
      }
      if (Node->R) {
        PendingBuf.push_back(Node->R.get());
      }
    }
    return Count;
  }

  template <typename T, typename = void>
  struct is_equality_comparable : std::false_type {};

  template <typename T>
  struct is_equality_comparable<
      T, std::void_t<decltype(std::declval<const T &>() ==
                              std::declval<const T &>())>> : std::true_type {};

  template <typename T, typename = void>
  struct is_std_hashable : std::false_type {};

  template <typename T>
  struct is_std_hashable<
      T, std::void_t<decltype(std::declval<std::hash<T>>()(
             std::declval<const T &>()))>> : std::true_type {};

  struct BinaryKey final {
    const Expr *L = nullptr;
    const Expr *R = nullptr;

    bool operator==(const BinaryKey &Other) const {
      return L == Other.L && R == Other.R;
    }
  };

  struct BinaryKeyInfo final {
    static BinaryKey getEmptyKey() {
      return {reinterpret_cast<const Expr *>(-1), nullptr};
    }
    static BinaryKey getTombstoneKey() {
      return {reinterpret_cast<const Expr *>(-2), nullptr};
    }
    static unsigned getHashValue(const BinaryKey &Key) {
      const auto L = reinterpret_cast<std::uintptr_t>(Key.L) >> 4;
      const auto R = reinterpret_cast<std::uintptr_t>(Key.R) >> 4;
      const std::size_t H =
          L ^ (R + 0x9e3779b97f4a7c15ULL + (L << 6) + (L >> 2));
      return static_cast<unsigned>(H ^ (H >> 32));
    }
    static bool isEqual(const BinaryKey &LHS, const BinaryKey &RHS) {
      return LHS.L == RHS.L && LHS.R == RHS.R;
    }
  };

  bool FastMeta = false;
  mutable bool FastCapSet = false;
  mutable std::size_t FastCap = 0;
  mutable std::uint32_t CurrentStamp = 0;
  // IDs are local to the factory; check the pointer before using a slot.
  mutable std::vector<const Expr *> NodesById;
  mutable std::vector<std::uint32_t> FastCount;
  mutable std::vector<std::uint32_t> VisitStamp;
  mutable std::vector<const Expr *> PendingBuf;

  mutable std::vector<Ref> Atoms;
  mutable std::unordered_multimap<std::size_t, Ref> AtomIndex;
  mutable llvm::DenseMap<BinaryKey, Ref, BinaryKeyInfo> Unions;
  mutable llvm::DenseMap<BinaryKey, Ref, BinaryKeyInfo> Concats;
  mutable llvm::DenseMap<const Expr *, Ref> Stars;
  struct SizeEntry final {
    Ref Root;
    std::unordered_map<std::size_t, std::size_t> Counts;
  };
  mutable std::unordered_map<const Expr *, SizeEntry> Sizes;
};

} // namespace elimination

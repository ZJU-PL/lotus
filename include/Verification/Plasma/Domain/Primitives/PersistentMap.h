//===-- Verification/Plasma/Domain/Primitives/PersistentMap.h ---------------===//
//
// Header-only C++17 persistent functional map backed by an immutable AVL tree
// (std::shared_ptr<const Node>). Provides O(1) copy, O(log N) path-copying
// set/erase, and pointer-identity short-circuiting for equality, leq,
// intersectKeys (sparse join/widen), and unionKeys (meet/narrow).
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace lotus {
namespace plasma {

namespace persistent_map_detail {
template <typename T> struct IsStdOptional : std::false_type {};
template <typename T>
struct IsStdOptional<std::optional<T>> : std::true_type {};

inline std::uint64_t allocateNodeId() noexcept {
  static std::atomic<std::uint64_t> nextId{1};
  return nextId.fetch_add(1, std::memory_order_relaxed);
}
} // namespace persistent_map_detail

/// Immutable, persistent ordered map with structural sharing.
///
/// Copying a PersistentMap is O(1). All mutating operations (`set`, `erase`)
/// return a new PersistentMap sharing unaffected subtrees. Tree operations
/// (`operator==`, `leq`, `intersectKeys`, `unionKeys`) short-circuit in O(1)
/// whenever two roots or corresponding subtrees share pointer identity.
template <typename Key, typename Value, typename Compare = std::less<Key>>
class PersistentMap {
private:
  struct Node {
    Key key;
    Value value;
    std::shared_ptr<const Node> left;
    std::shared_ptr<const Node> right;
    std::size_t size;
    int height;
    std::uint64_t id;

    Node(Key k, Value v, std::shared_ptr<const Node> l,
         std::shared_ptr<const Node> r, std::size_t sz, int h)
        : key(std::move(k)), value(std::move(v)), left(std::move(l)),
          right(std::move(r)), size(sz), height(h),
          id(persistent_map_detail::allocateNodeId()) {}
  };

  using NodePtr = std::shared_ptr<const Node>;

  explicit PersistentMap(NodePtr root, Compare comp = Compare())
      : root_(std::move(root)), comp_(std::move(comp)) {}

public:
  using key_type = Key;
  using mapped_type = Value;
  using key_compare = Compare;

  PersistentMap() = default;
  explicit PersistentMap(Compare comp) : comp_(std::move(comp)) {}

  PersistentMap(const PersistentMap &) = default;
  PersistentMap(PersistentMap &&) noexcept = default;
  PersistentMap &operator=(const PersistentMap &) = default;
  PersistentMap &operator=(PersistentMap &&) noexcept = default;

  bool empty() const noexcept { return root_ == nullptr; }
  std::size_t size() const noexcept { return nodeSize(root_); }

  /// True iff both maps share the exact same root node pointer.
  bool sameRoot(const PersistentMap &other) const noexcept {
    return root_ == other.root_;
  }

  /// Monotonically unique identifier of the current root (0 if empty).
  /// Identical `rootId()` implies `sameRoot()` without ABA collision risk.
  std::uint64_t rootId() const noexcept { return root_ ? root_->id : 0; }

  /// Traverse ONLY keys whose entries differ between `*this` and `other`,
  /// skipping any pointer-identical shared subtrees in O(1).
  /// Calls `onOnlyA(k, valA)`, `onOnlyB(k, valB)`, `onBothDiff(k, valA, valB)`
  /// when nodes at key `k` aren't identical (or `onBothSameOrDiff` via pointer).
  template <typename FnOnlyA, typename FnOnlyB, typename FnBoth>
  void forEachDiff(const PersistentMap &other, FnOnlyA &&onOnlyA,
                   FnOnlyB &&onOnlyB, FnBoth &&onBoth) const {
    if (root_ == other.root_)
      return;
    forEachDiffNodes(root_, other.root_, onOnlyA, onOnlyB, onBoth);
  }

  /// Early-exit traversal over keys in `*this` that are either missing in
  /// `other` (`onOnlySelf(k, valSelf)`) or differ from `other` by subtree
  /// identity (`onBoth(k, valSelf, valOther)`), skipping pointer-identical
  /// shared subtrees in O(1).
  template <typename FnOnlySelf, typename FnBoth>
  bool forEachLeftDiffWhile(const PersistentMap &other,
                            FnOnlySelf &&onOnlySelf, FnBoth &&onBoth) const {
    if (root_ == other.root_ || !root_)
      return true;
    return forEachLeftDiffWhileNodes(root_, other.root_, onOnlySelf, onBoth);
  }

  /// Look up \p k in O(log N); returns nullptr if absent.
  const Value *find(const Key &k) const { return findNode(root_, k); }

  bool contains(const Key &k) const { return find(k) != nullptr; }

  /// Functional insert/update in O(log N) via path-copying.
  PersistentMap set(const Key &k, Value v) const {
    return PersistentMap(insertNode(root_, k, std::move(v)), comp_);
  }

  /// Functional erase in O(log N) via path-copying.
  PersistentMap erase(const Key &k) const {
    NodePtr next = eraseNode(root_, k);
    if (next == root_) {
      return *this;
    }
    return PersistentMap(std::move(next), comp_);
  }

  /// In-order traversal calling fn(const Key &, const Value &) for every entry.
  template <typename Fn> void forEach(Fn &&fn) const {
    forEachNode(root_, fn);
  }

  /// Early-exit in-order traversal; stops immediately when fn returns false.
  template <typename Fn> bool forEachWhile(Fn &&fn) const {
    return forEachWhileNode(root_, fn);
  }

  /// Structural equality with O(1) pointer-identity and size short-circuiting.
  bool operator==(const PersistentMap &other) const {
    if (root_ == other.root_) {
      return true;
    }
    if (size() != other.size()) {
      return false;
    }
    auto eq = [](const Value &a, const Value &b) { return a == b; };
    return leqNodes(root_, other.root_, eq);
  }

  bool operator!=(const PersistentMap &other) const {
    return !(*this == other);
  }

  /// Sparse top-omitting lattice order check (`this <= other`).
  ///
  /// Missing keys represent Top, so `this <= other` holds iff every key `k`
  /// stored in `other` is also stored in `this` with `valLeq(this[k], other[k])`.
  /// Short-circuits in O(1) when `this->root_ == other.root_` or `other.empty()`.
  template <typename ValLeq>
  bool leq(const PersistentMap &other, ValLeq &&valLeq) const {
    if (root_ == other.root_ || !other.root_) {
      return true;
    }
    if (!root_) {
      return false;
    }
    return leqNodes(root_, other.root_, valLeq);
  }

  /// Key-set intersection for sparse top-omitting join / widen.
  ///
  /// Only keys present in BOTH maps are passed to `combine(lhsVal, rhsVal)`.
  /// `combine` may return either `Value` or `std::optional<Value>` (returning
  /// `std::nullopt` omits the key, e.g., when the combined value is Top).
  /// Short-circuits in O(1) whenever `lhs == rhs` by pointer identity.
  template <typename Combine>
  PersistentMap intersectKeys(const PersistentMap &other,
                              Combine &&combine) const {
    if (root_ == other.root_) {
      return *this;
    }
    if (!root_ || !other.root_) {
      return PersistentMap(nullptr, comp_);
    }
    return PersistentMap(intersectNodes(root_, other.root_, combine), comp_);
  }

  /// Key-set union for sparse top-omitting meet / narrow.
  ///
  /// Keys present in only one map are retained unchanged (meeting/narrowing
  /// with implicit Top). Keys present in both maps are combined via
  /// `combine(lhsVal, rhsVal)`, which may return `Value` or
  /// `std::optional<Value>` (`std::nullopt` omits the key).
  /// Short-circuits in O(1) whenever `lhs == rhs` by pointer identity.
  template <typename Combine>
  PersistentMap unionKeys(const PersistentMap &other, Combine &&combine) const {
    if (root_ == other.root_) {
      return *this;
    }
    if (!root_) {
      return other;
    }
    if (!other.root_) {
      return *this;
    }
    return PersistentMap(unionNodes(root_, other.root_, combine), comp_);
  }

private:
  static int nodeHeight(const NodePtr &n) noexcept { return n ? n->height : 0; }
  static std::size_t nodeSize(const NodePtr &n) noexcept {
    return n ? n->size : 0;
  }

  static NodePtr makeNode(Key k, Value v, NodePtr l, NodePtr r) {
    const int h = 1 + std::max(nodeHeight(l), nodeHeight(r));
    const std::size_t sz = 1 + nodeSize(l) + nodeSize(r);
    return std::make_shared<const Node>(std::move(k), std::move(v),
                                        std::move(l), std::move(r), sz, h);
  }

  static NodePtr balance(Key k, Value v, NodePtr l, NodePtr r) {
    const int bf = nodeHeight(l) - nodeHeight(r);
    if (bf > 1) {
      if (nodeHeight(l->left) >= nodeHeight(l->right)) {
        return makeNode(l->key, l->value, l->left,
                        makeNode(std::move(k), std::move(v), l->right,
                                 std::move(r)));
      }
      const NodePtr &lr = l->right;
      return makeNode(
          lr->key, lr->value,
          makeNode(l->key, l->value, l->left, lr->left),
          makeNode(std::move(k), std::move(v), lr->right, std::move(r)));
    }
    if (bf < -1) {
      if (nodeHeight(r->right) >= nodeHeight(r->left)) {
        return makeNode(
            r->key, r->value,
            makeNode(std::move(k), std::move(v), std::move(l), r->left),
            r->right);
      }
      const NodePtr &rl = r->left;
      return makeNode(
          rl->key, rl->value,
          makeNode(std::move(k), std::move(v), std::move(l), rl->left),
          makeNode(r->key, r->value, rl->right, r->right));
    }
    return makeNode(std::move(k), std::move(v), std::move(l), std::move(r));
  }

  static NodePtr joinRight(const NodePtr &l, Key k, Value v, const NodePtr &r) {
    if (nodeHeight(l->right) <= nodeHeight(r) + 1) {
      NodePtr t = makeNode(std::move(k), std::move(v), l->right, r);
      return balance(l->key, l->value, l->left, std::move(t));
    }
    NodePtr t = joinRight(l->right, std::move(k), std::move(v), r);
    return balance(l->key, l->value, l->left, std::move(t));
  }

  static NodePtr joinLeft(const NodePtr &l, Key k, Value v, const NodePtr &r) {
    if (nodeHeight(r->left) <= nodeHeight(l) + 1) {
      NodePtr t = makeNode(std::move(k), std::move(v), l, r->left);
      return balance(r->key, r->value, std::move(t), r->right);
    }
    NodePtr t = joinLeft(l, std::move(k), std::move(v), r->left);
    return balance(r->key, r->value, std::move(t), r->right);
  }

  static NodePtr joinTree(NodePtr l, Key k, Value v, NodePtr r) {
    if (nodeHeight(l) > nodeHeight(r) + 1) {
      return joinRight(l, std::move(k), std::move(v), r);
    }
    if (nodeHeight(r) > nodeHeight(l) + 1) {
      return joinLeft(l, std::move(k), std::move(v), r);
    }
    return makeNode(std::move(k), std::move(v), std::move(l), std::move(r));
  }

  static std::pair<NodePtr, NodePtr> extractMin(const NodePtr &n) {
    if (!n->left) {
      return {n, n->right};
    }
    auto res = extractMin(n->left);
    return {res.first, joinTree(std::move(res.second), n->key, n->value,
                                n->right)};
  }

  static NodePtr joinTwo(NodePtr l, NodePtr r) {
    if (!l) {
      return r;
    }
    if (!r) {
      return l;
    }
    auto minPair = extractMin(r);
    return joinTree(std::move(l), minPair.first->key, minPair.first->value,
                    std::move(minPair.second));
  }

  struct SplitResult {
    NodePtr less;
    NodePtr equal;
    NodePtr greater;
  };

  SplitResult split(const NodePtr &n, const Key &k) const {
    if (!n) {
      return {nullptr, nullptr, nullptr};
    }
    if (comp_(k, n->key)) {
      SplitResult sub = split(n->left, k);
      return {std::move(sub.less), std::move(sub.equal),
              joinTree(std::move(sub.greater), n->key, n->value, n->right)};
    }
    if (comp_(n->key, k)) {
      SplitResult sub = split(n->right, k);
      return {joinTree(n->left, n->key, n->value, std::move(sub.less)),
              std::move(sub.equal), std::move(sub.greater)};
    }
    return {n->left, n, n->right};
  }

  const Value *findNode(const NodePtr &n, const Key &k) const {
    const Node *cur = n.get();
    while (cur) {
      if (comp_(k, cur->key)) {
        cur = cur->left.get();
      } else if (comp_(cur->key, k)) {
        cur = cur->right.get();
      } else {
        return &cur->value;
      }
    }
    return nullptr;
  }

  NodePtr insertNode(const NodePtr &n, const Key &k, Value v) const {
    if (!n) {
      return makeNode(k, std::move(v), nullptr, nullptr);
    }
    if (comp_(k, n->key)) {
      return balance(n->key, n->value, insertNode(n->left, k, std::move(v)),
                     n->right);
    }
    if (comp_(n->key, k)) {
      return balance(n->key, n->value, n->left,
                     insertNode(n->right, k, std::move(v)));
    }
    return makeNode(n->key, std::move(v), n->left, n->right);
  }

  NodePtr eraseNode(const NodePtr &n, const Key &k) const {
    if (!n) {
      return nullptr;
    }
    if (comp_(k, n->key)) {
      NodePtr newL = eraseNode(n->left, k);
      if (newL == n->left) {
        return n;
      }
      return balance(n->key, n->value, std::move(newL), n->right);
    }
    if (comp_(n->key, k)) {
      NodePtr newR = eraseNode(n->right, k);
      if (newR == n->right) {
        return n;
      }
      return balance(n->key, n->value, n->left, std::move(newR));
    }
    return joinTwo(n->left, n->right);
  }

  template <typename Fn>
  static void forEachNode(const NodePtr &n, Fn &fn) {
    if (!n) {
      return;
    }
    forEachNode(n->left, fn);
    fn(n->key, n->value);
    forEachNode(n->right, fn);
  }

  template <typename Fn>
  static bool forEachWhileNode(const NodePtr &n, Fn &fn) {
    if (!n) {
      return true;
    }
    if (!forEachWhileNode(n->left, fn)) {
      return false;
    }
    if (!fn(n->key, n->value)) {
      return false;
    }
    return forEachWhileNode(n->right, fn);
  }

  template <typename ValLeq>
  bool leqNodes(const NodePtr &a, const NodePtr &b, ValLeq &valLeq) const {
    if (a == b || !b) {
      return true;
    }
    if (!a) {
      return false;
    }
    if (!comp_(a->key, b->key) && !comp_(b->key, a->key)) {
      return valLeq(a->value, b->value) &&
             leqNodes(a->left, b->left, valLeq) &&
             leqNodes(a->right, b->right, valLeq);
    }
    const Value *av = findNode(a, b->key);
    if (!av || !valLeq(*av, b->value)) {
      return false;
    }
    if (comp_(b->key, a->key)) {
      return leqNodes(a->left, b->left, valLeq) &&
             leqNodes(a, b->right, valLeq);
    }
    return leqNodes(a, b->left, valLeq) &&
           leqNodes(a->right, b->right, valLeq);
  }

  template <typename Combine>
  static std::optional<Value> invokeCombine(Combine &combine, const Value &a,
                                            const Value &b) {
    using Ret = std::decay_t<decltype(combine(a, b))>;
    if constexpr (persistent_map_detail::IsStdOptional<Ret>::value) {
      return combine(a, b);
    } else {
      return std::optional<Value>(combine(a, b));
    }
  }

  template <typename Combine>
  NodePtr intersectNodes(const NodePtr &a, const NodePtr &b,
                         Combine &combine) const {
    if (!a || !b) {
      return nullptr;
    }
    if (a == b) {
      return a;
    }
    if (!comp_(a->key, b->key) && !comp_(b->key, a->key)) {
      NodePtr left = intersectNodes(a->left, b->left, combine);
      NodePtr right = intersectNodes(a->right, b->right, combine);
      std::optional<Value> combined = invokeCombine(combine, a->value, b->value);
      if (combined.has_value()) {
        return joinTree(std::move(left), a->key, std::move(*combined),
                        std::move(right));
      }
      return joinTwo(std::move(left), std::move(right));
    }
    SplitResult sp = split(a, b->key);
    NodePtr left = intersectNodes(sp.less, b->left, combine);
    NodePtr right = intersectNodes(sp.greater, b->right, combine);
    if (sp.equal) {
      std::optional<Value> combined =
          invokeCombine(combine, sp.equal->value, b->value);
      if (combined.has_value()) {
        return joinTree(std::move(left), b->key, std::move(*combined),
                        std::move(right));
      }
    }
    return joinTwo(std::move(left), std::move(right));
  }

  template <typename Combine>
  NodePtr unionNodes(const NodePtr &a, const NodePtr &b,
                     Combine &combine) const {
    if (!a) {
      return b;
    }
    if (!b) {
      return a;
    }
    if (a == b) {
      return a;
    }
    if (!comp_(a->key, b->key) && !comp_(b->key, a->key)) {
      NodePtr left = unionNodes(a->left, b->left, combine);
      NodePtr right = unionNodes(a->right, b->right, combine);
      std::optional<Value> combined = invokeCombine(combine, a->value, b->value);
      if (combined.has_value()) {
        return joinTree(std::move(left), a->key, std::move(*combined),
                        std::move(right));
      }
      return joinTwo(std::move(left), std::move(right));
    }
    SplitResult sp = split(a, b->key);
    NodePtr left = unionNodes(sp.less, b->left, combine);
    NodePtr right = unionNodes(sp.greater, b->right, combine);
    if (sp.equal) {
      std::optional<Value> combined =
          invokeCombine(combine, sp.equal->value, b->value);
      if (combined.has_value()) {
        return joinTree(std::move(left), b->key, std::move(*combined),
                        std::move(right));
      }
      return joinTwo(std::move(left), std::move(right));
    }
    return joinTree(std::move(left), b->key, b->value, std::move(right));
  }

  template <typename FnOnlyA, typename FnOnlyB, typename FnBoth>
  void forEachDiffNodes(const NodePtr &a, const NodePtr &b, FnOnlyA &onOnlyA,
                        FnOnlyB &onOnlyB, FnBoth &onBoth) const {
    if (a == b)
      return;
    if (!a) {
      forEachNode(b, onOnlyB);
      return;
    }
    if (!b) {
      forEachNode(a, onOnlyA);
      return;
    }
    if (!comp_(a->key, b->key) && !comp_(b->key, a->key)) {
      forEachDiffNodes(a->left, b->left, onOnlyA, onOnlyB, onBoth);
      onBoth(a->key, a->value, b->value);
      forEachDiffNodes(a->right, b->right, onOnlyA, onOnlyB, onBoth);
      return;
    }

    // Zero-allocation two-cursor sorted diff for rotated/misaligned AVL
    // subtrees; shares raw Node* skip whenever both cursors reach an
    // identical Node*.
    struct Cursor {
      const Node *stack[128];
      int top = 0;
      void pushLeft(const Node *n) noexcept {
        while (n) {
          stack[top++] = n;
          n = n->left.get();
        }
      }
      const Node *peek() const noexcept { return top > 0 ? stack[top - 1] : nullptr; }
      void advance() noexcept {
        const Node *n = stack[--top];
        pushLeft(n->right.get());
      }
    };
    Cursor ca, cb;
    ca.pushLeft(a.get());
    cb.pushLeft(b.get());
    while (ca.top > 0 && cb.top > 0) {
      const Node *pa = ca.peek();
      const Node *pb = cb.peek();
      if (pa == pb) {
        --ca.top;
        --cb.top;
        continue;
      }
      if (comp_(pa->key, pb->key)) {
        onOnlyA(pa->key, pa->value);
        ca.advance();
      } else if (comp_(pb->key, pa->key)) {
        onOnlyB(pb->key, pb->value);
        cb.advance();
      } else {
        onBoth(pa->key, pa->value, pb->value);
        ca.advance();
        cb.advance();
      }
    }
    while (ca.top > 0) {
      const Node *pa = ca.peek();
      onOnlyA(pa->key, pa->value);
      ca.advance();
    }
    while (cb.top > 0) {
      const Node *pb = cb.peek();
      onOnlyB(pb->key, pb->value);
      cb.advance();
    }
  }

  template <typename FnOnlySelf, typename FnBoth>
  bool forEachLeftDiffWhileNodes(const NodePtr &a, const NodePtr &b,
                                 FnOnlySelf &onOnlySelf,
                                 FnBoth &onBoth) const {
    if (a == b || !a)
      return true;
    if (!b)
      return forEachWhileNode(a, onOnlySelf);
    if (!comp_(a->key, b->key) && !comp_(b->key, a->key)) {
      return forEachLeftDiffWhileNodes(a->left, b->left, onOnlySelf, onBoth) &&
             onBoth(a->key, a->value, b->value) &&
             forEachLeftDiffWhileNodes(a->right, b->right, onOnlySelf, onBoth);
    }

    struct Cursor {
      const Node *stack[128];
      int top = 0;
      void pushLeft(const Node *n) noexcept {
        while (n) {
          stack[top++] = n;
          n = n->left.get();
        }
      }
      const Node *peek() const noexcept {
        return top > 0 ? stack[top - 1] : nullptr;
      }
      void advance() noexcept {
        const Node *n = stack[--top];
        pushLeft(n->right.get());
      }
    };
    Cursor ca, cb;
    ca.pushLeft(a.get());
    cb.pushLeft(b.get());
    while (ca.top > 0 && cb.top > 0) {
      const Node *pa = ca.peek();
      const Node *pb = cb.peek();
      if (pa == pb) {
        --ca.top;
        --cb.top;
        continue;
      }
      if (comp_(pa->key, pb->key)) {
        if (!onOnlySelf(pa->key, pa->value))
          return false;
        ca.advance();
      } else if (comp_(pb->key, pa->key)) {
        cb.advance();
      } else {
        if (!onBoth(pa->key, pa->value, pb->value))
          return false;
        ca.advance();
        cb.advance();
      }
    }
    while (ca.top > 0) {
      const Node *pa = ca.peek();
      if (!onOnlySelf(pa->key, pa->value))
        return false;
      ca.advance();
    }
    return true;
  }

  NodePtr root_;
  Compare comp_{};
};

} // namespace plasma
} // namespace lotus

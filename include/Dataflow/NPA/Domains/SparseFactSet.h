#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>

namespace npa {

/**
 * Immutable persistent set of fact identifiers.
 *
 * The representation is a deterministic treap of 256-bit bitmap chunks
 * (`chunk = key >> 8`, 4 x 64-bit words per node). Updates preserve value
 * semantics while sharing unchanged subtrees and keeping tree height small on
 * dense IDs.
 */
class SparseFactSet {
public:
  static constexpr unsigned kWordsPerChunk = 4;
  using Words = std::array<std::uint64_t, kWordsPerChunk>;

private:
  struct Node;
  using NodePtr = std::shared_ptr<const Node>;

  static unsigned popcount64(std::uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_popcountll(x));
#else
    x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
    x = (x & UINT64_C(0x3333333333333333)) +
        ((x >> 2) & UINT64_C(0x3333333333333333));
    return static_cast<unsigned>(
        (((x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f)) *
         UINT64_C(0x0101010101010101)) >>
        56);
#endif
  }

  static unsigned ctz64(std::uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
    return static_cast<unsigned>(__builtin_ctzll(x));
#else
    unsigned n = 0;
    if ((x & UINT64_C(0xffffffff)) == 0) {
      n += 32;
      x >>= 32;
    }
    if ((x & UINT64_C(0xffff)) == 0) {
      n += 16;
      x >>= 16;
    }
    if ((x & UINT64_C(0xff)) == 0) {
      n += 8;
      x >>= 8;
    }
    if ((x & UINT64_C(0xf)) == 0) {
      n += 4;
      x >>= 4;
    }
    if ((x & UINT64_C(0x3)) == 0) {
      n += 2;
      x >>= 2;
    }
    if ((x & UINT64_C(0x1)) == 0) {
      n += 1;
    }
    return n;
#endif
  }

  static std::size_t popcountWords(const Words &w) {
    return static_cast<std::size_t>(popcount64(w[0])) + popcount64(w[1]) +
           popcount64(w[2]) + popcount64(w[3]);
  }

  static bool wordsEmpty(const Words &w) {
    return (w[0] | w[1] | w[2] | w[3]) == 0;
  }

  static Words makeSingleWord(unsigned wordIdx, std::uint64_t mask) {
    Words w{};
    w[wordIdx] = mask;
    return w;
  }

  static Words orWords(const Words &a, const Words &b) {
    return Words{{a[0] | b[0], a[1] | b[1], a[2] | b[2], a[3] | b[3]}};
  }

  static Words andWords(const Words &a, const Words &b) {
    return Words{{a[0] & b[0], a[1] & b[1], a[2] & b[2], a[3] & b[3]}};
  }

  static Words diffWords(const Words &a, const Words &b) {
    return Words{{a[0] & ~b[0], a[1] & ~b[1], a[2] & ~b[2], a[3] & ~b[3]}};
  }

  static bool containsAllWords(const Words &superset, const Words &subset) {
    return ((superset[0] & subset[0]) == subset[0]) &&
           ((superset[1] & subset[1]) == subset[1]) &&
           ((superset[2] & subset[2]) == subset[2]) &&
           ((superset[3] & subset[3]) == subset[3]);
  }

  struct Node {
    unsigned key;
    Words words;
    std::uint64_t priority;
    NodePtr left;
    NodePtr right;
    std::size_t size;

    Node(unsigned chunk, const Words &words, std::uint64_t priority,
         NodePtr left, NodePtr right)
        : key(chunk), words(words), priority(priority), left(std::move(left)),
          right(std::move(right)),
          size(popcountWords(words) + (this->left ? this->left->size : 0) +
               (this->right ? this->right->size : 0)) {}
  };

  struct SplitResult {
    NodePtr less;
    NodePtr greater;
    Words foundWords{};
  };

  NodePtr root_;

  static std::uint64_t priorityOf(unsigned chunk) {
    std::uint64_t value = static_cast<std::uint64_t>(chunk) +
                          UINT64_C(0x9e3779b97f4a7c15);
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
  }

  static bool hasHigherPriority(const NodePtr &lhs, const NodePtr &rhs) {
    if (lhs->priority != rhs->priority)
      return lhs->priority > rhs->priority;
    return lhs->key > rhs->key;
  }

  static bool hasHigherPriority(unsigned chunk, std::uint64_t priority,
                                const NodePtr &rhs) {
    if (priority != rhs->priority)
      return priority > rhs->priority;
    return chunk > rhs->key;
  }

  static NodePtr makeNode(unsigned chunk, const Words &words,
                          NodePtr left = nullptr, NodePtr right = nullptr) {
    if (wordsEmpty(words))
      return merge(std::move(left), std::move(right));
    return std::make_shared<Node>(chunk, words, priorityOf(chunk),
                                  std::move(left), std::move(right));
  }

  static NodePtr rebuild(const NodePtr &node, const Words &words, NodePtr left,
                         NodePtr right) {
    if (words == node->words && left == node->left && right == node->right)
      return node;
    return makeNode(node->key, words, std::move(left), std::move(right));
  }

  static NodePtr merge(NodePtr left, NodePtr right) {
    if (!left)
      return right;
    if (!right)
      return left;
    if (hasHigherPriority(left, right)) {
      NodePtr mergedRight = merge(left->right, std::move(right));
      return rebuild(left, left->words, left->left, std::move(mergedRight));
    }
    NodePtr mergedLeft = merge(std::move(left), right->left);
    return rebuild(right, right->words, std::move(mergedLeft), right->right);
  }

  static SplitResult split(const NodePtr &root, unsigned chunk) {
    if (!root)
      return {};
    if (chunk == root->key)
      return {root->left, root->right, root->words};
    if (chunk < root->key) {
      SplitResult parts = split(root->left, chunk);
      parts.greater =
          rebuild(root, root->words, std::move(parts.greater), root->right);
      return parts;
    }
    SplitResult parts = split(root->right, chunk);
    parts.less =
        rebuild(root, root->words, root->left, std::move(parts.less));
    return parts;
  }

  static bool testChunkBit(const Node *node, unsigned chunk, unsigned wordIdx,
                           std::uint64_t mask) {
    while (node) {
      if (chunk == node->key)
        return (node->words[wordIdx] & mask) != 0;
      node = chunk < node->key ? node->left.get() : node->right.get();
    }
    return false;
  }

  static bool testChunkAllWords(const Node *node, unsigned chunk,
                                const Words &words) {
    while (node) {
      if (chunk == node->key)
        return containsAllWords(node->words, words);
      node = chunk < node->key ? node->left.get() : node->right.get();
    }
    return false;
  }

  static NodePtr insertWords(const NodePtr &root, unsigned chunk,
                             const Words &words) {
    if (!root)
      return makeNode(chunk, words);
    if (chunk == root->key) {
      if (containsAllWords(root->words, words))
        return root;
      return makeNode(chunk, orWords(root->words, words), root->left,
                      root->right);
    }

    if (hasHigherPriority(chunk, priorityOf(chunk), root)) {
      SplitResult parts = split(root, chunk);
      return makeNode(chunk, orWords(parts.foundWords, words),
                      std::move(parts.less), std::move(parts.greater));
    }
    if (chunk < root->key) {
      NodePtr left = insertWords(root->left, chunk, words);
      return rebuild(root, root->words, std::move(left), root->right);
    }
    NodePtr right = insertWords(root->right, chunk, words);
    return rebuild(root, root->words, root->left, std::move(right));
  }

  static NodePtr eraseBit(const NodePtr &root, unsigned chunk, unsigned wordIdx,
                          std::uint64_t mask) {
    if (!root)
      return root;
    if (chunk == root->key) {
      Words next = root->words;
      next[wordIdx] &= ~mask;
      return rebuild(root, next, root->left, root->right);
    }
    if (chunk < root->key) {
      NodePtr left = eraseBit(root->left, chunk, wordIdx, mask);
      return rebuild(root, root->words, std::move(left), root->right);
    }
    NodePtr right = eraseBit(root->right, chunk, wordIdx, mask);
    return rebuild(root, root->words, root->left, std::move(right));
  }

  static NodePtr unite(NodePtr lhs, NodePtr rhs) {
    if (lhs == rhs || !rhs)
      return lhs;
    if (!lhs)
      return rhs;
    if (!rhs->left && !rhs->right) {
      if (testChunkAllWords(lhs.get(), rhs->key, rhs->words))
        return lhs;
      return insertWords(lhs, rhs->key, rhs->words);
    }
    if (!lhs->left && !lhs->right) {
      if (testChunkAllWords(rhs.get(), lhs->key, lhs->words))
        return rhs;
      return insertWords(rhs, lhs->key, lhs->words);
    }
    if (!hasHigherPriority(lhs, rhs))
      std::swap(lhs, rhs);

    SplitResult parts = split(rhs, lhs->key);
    NodePtr left = unite(lhs->left, std::move(parts.less));
    NodePtr right = unite(lhs->right, std::move(parts.greater));
    return rebuild(lhs, orWords(lhs->words, parts.foundWords),
                   std::move(left), std::move(right));
  }

  static NodePtr intersect(NodePtr lhs, NodePtr rhs) {
    if (lhs == rhs || !lhs)
      return lhs;
    if (!rhs)
      return nullptr;
    if (!hasHigherPriority(lhs, rhs))
      std::swap(lhs, rhs);

    SplitResult parts = split(rhs, lhs->key);
    NodePtr left = intersect(lhs->left, std::move(parts.less));
    NodePtr right = intersect(lhs->right, std::move(parts.greater));
    return rebuild(lhs, andWords(lhs->words, parts.foundWords),
                   std::move(left), std::move(right));
  }

  static NodePtr difference(const NodePtr &lhs, const NodePtr &rhs) {
    if (!lhs || !rhs)
      return lhs;
    if (lhs == rhs)
      return nullptr;

    SplitResult parts = split(rhs, lhs->key);
    NodePtr left = difference(lhs->left, parts.less);
    NodePtr right = difference(lhs->right, parts.greater);
    return rebuild(lhs, diffWords(lhs->words, parts.foundWords),
                   std::move(left), std::move(right));
  }

  static bool equalTrees(const NodePtr &lhs, const NodePtr &rhs) {
    if (lhs == rhs)
      return true;
    if (!lhs || !rhs || lhs->size != rhs->size || lhs->key != rhs->key ||
        lhs->words != rhs->words)
      return false;
    return equalTrees(lhs->left, rhs->left) &&
           equalTrees(lhs->right, rhs->right);
  }

  template <class Fn> static void forEachNode(const Node *node, Fn &fn) {
    if (!node)
      return;
    forEachNode(node->left.get(), fn);
    const unsigned chunkBase = node->key << 8;
    for (unsigned wi = 0; wi < kWordsPerChunk; ++wi) {
      std::uint64_t w = node->words[wi];
      const unsigned wordBase = chunkBase | (wi << 6);
      while (w != 0) {
        fn(wordBase + ctz64(w));
        w &= w - 1;
      }
    }
    forEachNode(node->right.get(), fn);
  }

  template <class Fn> static void forEachChunkNode(const Node *node, Fn &fn) {
    if (!node)
      return;
    forEachChunkNode(node->left.get(), fn);
    fn(node->key, node->words);
    forEachChunkNode(node->right.get(), fn);
  }

public:
  /// Flat accumulator for building a SparseFactSet from many bit/set unions
  /// without constructing intermediate persistent treap versions.
  class Accumulator {
  public:
    struct ChunkEntry {
      unsigned chunk;
      Words words;
      std::uint64_t priority;
      int left = -1;
      int right = -1;
    };

    Accumulator() { stackBuckets_.fill(kEmptySlot); }

    void setBit(unsigned key) {
      orChunk(key >> 8,
              makeSingleWord((key >> 6) & 3U, UINT64_C(1) << (key & 63U)));
    }

    void orChunk(unsigned chunk, const Words &words) {
      if (wordsEmpty(words))
        return;
      if (useHeap_) {
        orChunkHeap(chunk, words);
        return;
      }
      const std::size_t mask = stackBuckets_.size() - 1;
      std::size_t slot = static_cast<std::size_t>(priorityOf(chunk)) & mask;
      while (stackBuckets_[slot] != kEmptySlot) {
        const std::uint16_t idx = stackBuckets_[slot];
        if (stackEntries_[idx].chunk == chunk) {
          for (unsigned i = 0; i < kWordsPerChunk; ++i)
            stackEntries_[idx].words[i] |= words[i];
          return;
        }
        slot = (slot + 1) & mask;
      }
      if (stackCount_ >= kStackCap) {
        promoteToHeap();
        orChunkHeap(chunk, words);
        return;
      }
      const std::uint16_t idx = static_cast<std::uint16_t>(stackCount_++);
      stackEntries_[idx] = ChunkEntry{chunk, words, priorityOf(chunk), -1, -1};
      stackBuckets_[slot] = idx;
    }

    void orSet(const SparseFactSet &set) {
      set.forEachChunk(
          [&](unsigned chunk, const Words &w) { orChunk(chunk, w); });
    }

    SparseFactSet build() {
      const std::size_t n = useHeap_ ? heapEntries_.size() : stackCount_;
      if (n == 0)
        return {};
      ChunkEntry *arr = useHeap_ ? heapEntries_.data() : stackEntries_.data();
      if (n == 1) {
        SparseFactSet out;
        out.root_ = makeNode(arr[0].chunk, arr[0].words);
        return out;
      }
      std::sort(arr, arr + n, [](const ChunkEntry &a, const ChunkEntry &b) {
        return a.chunk < b.chunk;
      });
      // Build unique canonical Cartesian treap in O(n) time.
      std::array<int, 64> stackSpine{};
      std::vector<int> heapSpine;
      std::size_t spineLen = 0;
      int rootIdx = 0;
      for (std::size_t i = 0; i < n; ++i) {
        int lastPopped = -1;
        auto getSpine = [&](std::size_t pos) -> int {
          return spineLen <= stackSpine.size() ? stackSpine[pos]
                                               : heapSpine[pos];
        };
        while (spineLen > 0) {
          const int topIdx = getSpine(spineLen - 1);
          const bool topHigher =
              arr[topIdx].priority != arr[i].priority
                  ? arr[topIdx].priority > arr[i].priority
                  : arr[topIdx].chunk > arr[i].chunk;
          if (topHigher)
            break;
          lastPopped = topIdx;
          --spineLen;
        }
        arr[i].left = lastPopped;
        if (spineLen > 0) {
          arr[getSpine(spineLen - 1)].right = static_cast<int>(i);
        } else {
          rootIdx = static_cast<int>(i);
        }
        if (spineLen < stackSpine.size() && heapSpine.empty()) {
          stackSpine[spineLen++] = static_cast<int>(i);
        } else {
          if (heapSpine.empty())
            heapSpine.assign(stackSpine.begin(), stackSpine.begin() + spineLen);
          if (spineLen < heapSpine.size())
            heapSpine[spineLen] = static_cast<int>(i);
          else
            heapSpine.push_back(static_cast<int>(i));
          ++spineLen;
        }
      }
      SparseFactSet out;
      out.root_ = buildNodeRec(arr, rootIdx);
      return out;
    }

  private:
    static constexpr std::size_t kStackCap = 64;
    static constexpr std::uint16_t kEmptySlot = 0xFFFFu;
    static constexpr std::uint32_t kEmptyHeap = 0xFFFFFFFFu;

    static NodePtr buildNodeRec(const ChunkEntry *arr, int idx) {
      if (idx < 0)
        return nullptr;
      const ChunkEntry &e = arr[idx];
      return std::make_shared<Node>(e.chunk, e.words, e.priority,
                                    buildNodeRec(arr, e.left),
                                    buildNodeRec(arr, e.right));
    }

    void promoteToHeap() {
      useHeap_ = true;
      heapEntries_.assign(stackEntries_.begin(),
                          stackEntries_.begin() + stackCount_);
      rehashHeap(256);
    }

    void rehashHeap(std::size_t newSize) {
      heapBuckets_.assign(newSize, kEmptyHeap);
      const std::size_t mask = newSize - 1;
      for (std::uint32_t i = 0; i < heapEntries_.size(); ++i) {
        std::size_t slot =
            static_cast<std::size_t>(heapEntries_[i].priority) & mask;
        while (heapBuckets_[slot] != kEmptyHeap)
          slot = (slot + 1) & mask;
        heapBuckets_[slot] = i;
      }
    }

    void orChunkHeap(unsigned chunk, const Words &words) {
      if ((heapEntries_.size() + 1) * 2 > heapBuckets_.size())
        rehashHeap(heapBuckets_.size() * 2);
      const std::size_t mask = heapBuckets_.size() - 1;
      const std::uint64_t prio = priorityOf(chunk);
      std::size_t slot = static_cast<std::size_t>(prio) & mask;
      while (heapBuckets_[slot] != kEmptyHeap) {
        const std::uint32_t idx = heapBuckets_[slot];
        if (heapEntries_[idx].chunk == chunk) {
          for (unsigned i = 0; i < kWordsPerChunk; ++i)
            heapEntries_[idx].words[i] |= words[i];
          return;
        }
        slot = (slot + 1) & mask;
      }
      const std::uint32_t idx = static_cast<std::uint32_t>(heapEntries_.size());
      heapEntries_.push_back(ChunkEntry{chunk, words, prio, -1, -1});
      heapBuckets_[slot] = idx;
    }

    std::array<std::uint16_t, 128> stackBuckets_;
    std::array<ChunkEntry, kStackCap> stackEntries_;
    std::size_t stackCount_ = 0;
    bool useHeap_ = false;
    std::vector<ChunkEntry> heapEntries_;
    std::vector<std::uint32_t> heapBuckets_;
  };

  class const_iterator {
  public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = unsigned;
    using difference_type = std::ptrdiff_t;
    using pointer = const unsigned *;
    using reference = unsigned;

    const_iterator() = default;

    reference operator*() const {
      return (currentChunk_ << 8) | (currentWordIdx_ << 6) |
             ctz64(currentWordBits_);
    }

    const_iterator &operator++() {
      currentWordBits_ &= currentWordBits_ - 1;
      while (currentWordBits_ == 0) {
        ++currentWordIdx_;
        if (currentWordIdx_ < kWordsPerChunk) {
          currentWordBits_ = currentWords_[currentWordIdx_];
        } else {
          advanceNode();
          break;
        }
      }
      return *this;
    }

    const_iterator operator++(int) {
      const_iterator previous = *this;
      ++*this;
      return previous;
    }

    bool operator==(const const_iterator &other) const {
      if (currentWordBits_ == 0 || other.currentWordBits_ == 0)
        return currentWordBits_ == other.currentWordBits_;
      return currentChunk_ == other.currentChunk_ &&
             currentWordIdx_ == other.currentWordIdx_ &&
             ctz64(currentWordBits_) == ctz64(other.currentWordBits_);
    }

    bool operator!=(const const_iterator &other) const {
      return !(*this == other);
    }

  private:
    friend class SparseFactSet;

    explicit const_iterator(const Node *root) {
      pushLeft(root);
      advanceNode();
    }

    void pushNode(const Node *node) {
      if (stackTop_ < stack_.size()) {
        stack_[stackTop_++] = node;
      } else {
        overflow_.push_back(node);
      }
    }

    const Node *popNode() {
      if (!overflow_.empty()) {
        const Node *node = overflow_.back();
        overflow_.pop_back();
        return node;
      }
      if (stackTop_ > 0)
        return stack_[--stackTop_];
      return nullptr;
    }

    void pushLeft(const Node *node) {
      while (node) {
        pushNode(node);
        node = node->left.get();
      }
    }

    void advanceNode() {
      const Node *current = popNode();
      if (!current) {
        currentWordBits_ = 0;
        currentWordIdx_ = 0;
        currentChunk_ = 0;
        return;
      }
      currentChunk_ = current->key;
      currentWords_ = current->words;
      pushLeft(current->right.get());
      for (unsigned i = 0; i < kWordsPerChunk; ++i) {
        if (currentWords_[i] != 0) {
          currentWordIdx_ = i;
          currentWordBits_ = currentWords_[i];
          return;
        }
      }
      currentWordBits_ = 0;
    }

    std::array<const Node *, 64> stack_{};
    std::vector<const Node *> overflow_;
    std::size_t stackTop_ = 0;
    unsigned currentChunk_ = 0;
    unsigned currentWordIdx_ = 0;
    std::uint64_t currentWordBits_ = 0;
    Words currentWords_{};
  };

  static SparseFactSet singleton(unsigned key) {
    SparseFactSet result;
    result.root_ = makeNode(
        key >> 8, makeSingleWord((key >> 6) & 3U, UINT64_C(1) << (key & 63U)));
    return result;
  }

  bool empty() const { return !root_; }
  std::size_t count() const { return root_ ? root_->size : 0; }

  bool test(unsigned key) const {
    return testChunkBit(root_.get(), key >> 8, (key >> 6) & 3U,
                        UINT64_C(1) << (key & 63U));
  }

  bool isSingleton(unsigned key) const {
    return root_ && root_->size == 1 && root_->key == (key >> 8) &&
           (root_->words[(key >> 6) & 3U] == (UINT64_C(1) << (key & 63U)));
  }

  bool set(unsigned key) {
    const unsigned chunk = key >> 8;
    const unsigned wordIdx = (key >> 6) & 3U;
    const std::uint64_t mask = UINT64_C(1) << (key & 63U);
    if (testChunkBit(root_.get(), chunk, wordIdx, mask))
      return false;
    root_ = insertWords(root_, chunk, makeSingleWord(wordIdx, mask));
    return true;
  }

  bool reset(unsigned key) {
    const unsigned chunk = key >> 8;
    const unsigned wordIdx = (key >> 6) & 3U;
    const std::uint64_t mask = UINT64_C(1) << (key & 63U);
    if (!testChunkBit(root_.get(), chunk, wordIdx, mask))
      return false;
    root_ = eraseBit(root_, chunk, wordIdx, mask);
    return true;
  }

  void clear() { root_.reset(); }

  bool operator|=(const SparseFactSet &other) {
    NodePtr updated = unite(root_, other.root_);
    bool changed = updated != root_;
    root_ = std::move(updated);
    return changed;
  }

  bool operator&=(const SparseFactSet &other) {
    NodePtr updated = intersect(root_, other.root_);
    bool changed = updated != root_;
    root_ = std::move(updated);
    return changed;
  }

  bool intersectWithComplement(const SparseFactSet &other) {
    NodePtr updated = difference(root_, other.root_);
    bool changed = updated != root_;
    root_ = std::move(updated);
    return changed;
  }

  template <class Fn> void forEach(Fn &&fn) const {
    forEachNode(root_.get(), fn);
  }

  template <class Fn> void forEachChunk(Fn &&fn) const {
    forEachChunkNode(root_.get(), fn);
  }

  bool operator==(const SparseFactSet &other) const {
    return equalTrees(root_, other.root_);
  }

  bool operator!=(const SparseFactSet &other) const {
    return !(*this == other);
  }

  const_iterator begin() const { return const_iterator(root_.get()); }
  const_iterator end() const { return {}; }
};

} // namespace npa


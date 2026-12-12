#include "Analysis/CFG/SortTopo.h"

#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/IR/CFG.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>

using namespace llvm;

namespace llvm {
class BlockedEdges {
  llvm::SmallPtrSet<const BasicBlock *, 8> m_set;
  llvm::ArrayRef<std::pair<const BasicBlock *, const BasicBlock *>> m_edges;

public:
  explicit BlockedEdges(
      llvm::ArrayRef<std::pair<const BasicBlock *, const BasicBlock *>>
          sortedEdges)
      : m_edges(sortedEdges) {}

  bool insert(const BasicBlock *bb) { return m_set.insert(bb).second; }

  bool isBlockedEdge(const BasicBlock *src, const BasicBlock *dst) const {
    if (m_edges.empty())
      return false;
    return std::binary_search(m_edges.begin(), m_edges.end(),
                              std::make_pair(src, dst));
  }
};

template <> class po_iterator_storage<BlockedEdges, true> {
  BlockedEdges &Visited;

public:
  explicit po_iterator_storage(BlockedEdges &VSet) : Visited(VSet) {}
  po_iterator_storage(const po_iterator_storage &S) = default;

  bool insertEdge(llvm::Optional<const BasicBlock *> src,
                  const BasicBlock *dst) {
    if (!src)
      return Visited.insert(dst);

    if (!Visited.isBlockedEdge(*src, dst))
      return Visited.insert(dst);

    return false;
  }
  void finishPostorder(const BasicBlock *bb) {}
};

} // namespace llvm

void RevTopoSort(
    const llvm::Function &F,
    llvm::ArrayRef<std::pair<const llvm::BasicBlock *, const llvm::BasicBlock *>>
        sortedBackEdges,
    std::vector<const BasicBlock *> &out) {
  if (F.isDeclaration() || F.empty())
    return;

  out.reserve(out.size() + F.size());
  const llvm::Function *f = &F;
  llvm::BlockedEdges ble(sortedBackEdges);
  std::copy(po_ext_begin(f, ble), po_ext_end(f, ble), std::back_inserter(out));
}

void RevTopoSort(const llvm::Function &F,
                 std::vector<const BasicBlock *> &out) {
  if (F.isDeclaration() || F.empty())
    return;

  llvm::SmallVector<std::pair<const BasicBlock *, const BasicBlock *>, 8>
      backEdges;
  FindFunctionBackedges(F, backEdges);
  std::sort(backEdges.begin(), backEdges.end());

  RevTopoSort(F, backEdges, out);
}

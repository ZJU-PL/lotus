#pragma once

// Import: PathExprFactory<TransferT>::Ref DAG  ->  canonical e-graph.
//
// This realizes invariants I1–I3 of the paper's import step (docs, §III.A):
//   I2 (profile-relative canonical form): variadic joins are flattened, have 0
//       removed, are deduplicated and sorted; variadic sequences are flattened
//       and have 1 removed but are NEVER reordered.
//   I3 (root preservation): every input root maps to an e-class id, returned in
//       order, so the original expression is always recoverable.
//
// Flattening is done on the *Ref tree* (PathExprFactory's Union/Concat are
// binary, so `(a⊕b)⊕c` is literally `Union(Union(a,b),c)`), which is cleaner
// than post-hoc flattening inside the e-graph and needs no e-graph state. The
// per-node canonical form is then produced by the shared canon:: builders.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include "Dataflow/APA/Core/PathExpr.h"
#include "Dataflow/APA/EAN/AtomTable.h"
#include "Dataflow/APA/EAN/Canonical.h" // Graph + canon::join/seq/star
#include "Dataflow/APA/EAN/PathLang.h"

namespace elimination {
namespace ean {

template <typename TransferT> struct ImportResult {
  Graph g;
  std::vector<Id> roots;         // one canonical e-class id per input root (I3)
  AtomTable<TransferT> atoms;    // atom id <-> original Ref, for Export
};

namespace detail {

template <typename TransferT> class Importer {
public:
  using Factory = PathExprFactory<TransferT>;
  using Ref = typename Factory::Ref;
  using Kind = typename Factory::Kind;

  Graph g;
  std::vector<Id> roots;
  AtomTable<TransferT> atoms;
  CanonCache canon{g};

  Id importExpr(const Ref &e) {
    auto it = memo_.find(e.get());
    if (it != memo_.end()) {
      return it->second;
    }
    const Id result = importFresh(e);
    memo_.try_emplace(e.get(), result);
    return result;
  }

  void reserveHint(std::size_t rootCount) {
    memo_.reserve(std::max<std::size_t>(64, rootCount * 4));
  }

private:
  static constexpr std::uint32_t kMissingClass =
      std::numeric_limits<std::uint32_t>::max();

  Id importFresh(const Ref &e) {
    switch (e->K) {
    case Kind::Zero:
      return canon.zeroId();
    case Kind::One:
      return canon.oneId();
    case Kind::Atom: {
      const std::uint32_t atomId = atoms.intern(e);
      if (atomId < atomClassIds_.size() &&
          atomClassIds_[atomId] != kMissingClass) {
        return Id(atomClassIds_[atomId]);
      }
      const Id id = g.add(makeAtom(atomId));
      if (atomId >= atomClassIds_.size()) {
        atomClassIds_.resize(atomId + 1, kMissingClass);
      }
      atomClassIds_[atomId] = id.value();
      return id;
    }
    case Kind::Union: {
      const std::size_t base = leafPool_.size();
      collectGroup(e, Kind::Union);
      const Id id = canon::join(
          canon, llvm::ArrayRef<Id>(leafPool_.data() + base,
                                    leafPool_.size() - base));
      leafPool_.resize(base);
      return id;
    }
    case Kind::Concat: {
      const std::size_t base = leafPool_.size();
      collectGroup(e, Kind::Concat);
      const Id id = canon::seq(
          canon, llvm::ArrayRef<Id>(leafPool_.data() + base,
                                    leafPool_.size() - base));
      leafPool_.resize(base);
      return id;
    }
    case Kind::Star:
      return canon::star(canon, importExpr(e->L));
    }
    return canon.zeroId(); // unreachable; silences -Wreturn-type
  }

  // Flatten nested Union/Concat iteratively at the Ref level using persistent
  // pools so deep binary chains never allocate per-node SmallVectors or stack.
  void collectGroup(const Ref &root, Kind targetKind) {
    const std::size_t stackBase = flattenStack_.size();
    flattenStack_.push_back(&root);
    while (flattenStack_.size() > stackBase) {
      const Ref *cur = flattenStack_.back();
      flattenStack_.pop_back();
      if ((*cur)->K == targetKind) {
        flattenStack_.push_back(&(*cur)->R);
        flattenStack_.push_back(&(*cur)->L);
      } else {
        leafPool_.push_back(importExpr(*cur));
      }
    }
  }

  llvm::DenseMap<const typename Factory::Expr *, Id> memo_;
  std::vector<std::uint32_t> atomClassIds_;
  std::vector<Id> leafPool_;
  llvm::SmallVector<const Ref *, 32> flattenStack_;
};

} // namespace detail

// Import a batch of path-expression roots into a canonical e-graph.
template <typename TransferT>
ImportResult<TransferT>
importCanonical(const std::vector<typename PathExprFactory<TransferT>::Ref> &R) {
  detail::Importer<TransferT> imp;
  imp.reserveHint(R.size());
  imp.roots.reserve(R.size());
  for (const auto &r : R) {
    imp.roots.push_back(imp.importExpr(r));
  }
  imp.g.rebuild();
  for (auto &id : imp.roots) {
    id = imp.g.find(id);
  }
  return ImportResult<TransferT>{std::move(imp.g), std::move(imp.roots),
                                 std::move(imp.atoms)};
}

} // namespace ean
} // namespace elimination


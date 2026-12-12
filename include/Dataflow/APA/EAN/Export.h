#pragma once

// Export: canonical e-graph  ->  PathExprFactory<TransferT>::Ref.
//
// Node selection per e-class is the `pick` callback. It defaults to
// `nodes.front()` (fine when a class has a single e-node, e.g. right after
// import). Once saturation adds competing forms, the caller supplies a
// cost-driven pick (e.g. egg Extractor::findBestNode) so export materializes
// the cheapest representative. The recursive rebuild and the shared-node memo
// are independent of the pick.
//
// Cross-root sharing is recovered automatically: `memo_` keyed by canonical Id
// ensures each e-class is materialized once, and PathExprFactory's own
// hash-consing (unite/concat/star caches) collapses structurally equal nodes.
// Atoms are re-exported by reusing their original Ref verbatim (opaque to EAN).

#include <functional>
#include <type_traits>
#include <utility>
#include <vector>

#include "Dataflow/APA/Core/PathExpr.h"
#include "Dataflow/APA/EAN/AtomTable.h"
#include "Dataflow/APA/EAN/Import.h" // for the Graph type alias
#include "Dataflow/APA/EAN/PathLang.h"

namespace elimination {
namespace ean {

// Chooses which e-node represents a class during export. Returns a reference
// valid for the duration of the export call.
using PickFn = std::function<const PathLang &(Id)>;

namespace detail {

template <typename TransferT, typename VisitFnT> class VisitorExporter {
public:
  using Factory = PathExprFactory<TransferT>;
  using Ref = typename Factory::Ref;

  VisitorExporter(const Graph &g, const AtomTable<TransferT> &atoms, Factory &f,
                  VisitFnT visit_chosen)
      : g_(g), atoms_(atoms), f_(f), visit_chosen_(std::move(visit_chosen)),
        memo_(g.idSpaceSize()) {}

  Ref exportId(Id c) {
    c = g_.find(c);
    const std::size_t idx = c.index();
    if (idx < memo_.size() && memo_[idx]) {
      return memo_[idx];
    }
    Ref result;
    visit_chosen_(c, [&](const PathLang &n) { result = build(n); });
    if (idx >= memo_.size()) {
      memo_.resize(idx + 1);
    }
    memo_[idx] = result;
    return result;
  }

private:
  Ref build(const PathLang &n) {
    switch (n.kind()) {
    case PathKind::Zero:
      return f_.zero();
    case PathKind::One:
      return f_.one();
    case PathKind::Atom:
      return atoms_.atom(n.atomId());
    case PathKind::Star:
      return f_.star(exportId(n.children().front()));
    case PathKind::Join: {
      const auto &kids = n.children();
      Ref acc = exportId(kids.front());
      for (std::size_t i = 1; i < kids.size(); ++i) {
        acc = f_.unite(acc, exportId(kids[i]));
      }
      return acc;
    }
    case PathKind::Seq: {
      const auto &kids = n.children();
      Ref acc = exportId(kids.front());
      for (std::size_t i = 1; i < kids.size(); ++i) {
        acc = f_.concat(acc, exportId(kids[i]));
      }
      return acc;
    }
    }
    return f_.zero();
  }

  const Graph &g_;
  const AtomTable<TransferT> &atoms_;
  Factory &f_;
  VisitFnT visit_chosen_;
  std::vector<Ref> memo_;
};

template <typename TransferT> class Exporter {
public:
  using Factory = PathExprFactory<TransferT>;
  using Ref = typename Factory::Ref;

  Exporter(const Graph &g, const AtomTable<TransferT> &atoms, Factory &f,
           PickFn pick = {})
      : impl_(g, atoms, f, Dispatch{std::move(pick), g}) {}

  Ref exportId(Id c) { return impl_.exportId(c); }

private:
  struct Dispatch {
    PickFn p;
    const Graph &g;
    template <typename EmitFn> void operator()(Id c, EmitFn &&emit) const {
      if (p) {
        emit(p(c));
      } else {
        withSmallestNode(
            g, c, [](const PathLang &) { return true; },
            std::forward<EmitFn>(emit));
      }
    }
  };
  VisitorExporter<TransferT, Dispatch> impl_;
};

} // namespace detail

// Batch export using a zero-allocation callback `visitChosen(canon_id, emit)`.
template <typename TransferT, typename VisitFnT>
std::vector<typename PathExprFactory<TransferT>::Ref>
exportBatchWithVisitor(const ImportResult<TransferT> &imp,
                       PathExprFactory<TransferT> &F, VisitFnT &&visit_chosen) {
  detail::VisitorExporter<TransferT, std::decay_t<VisitFnT>> exp(
      imp.g, imp.atoms, F, std::forward<VisitFnT>(visit_chosen));
  std::vector<typename PathExprFactory<TransferT>::Ref> out;
  out.reserve(imp.roots.size());
  for (Id r : imp.roots) {
    out.push_back(exp.exportId(r));
  }
  return out;
}

// Export one e-class `root` back into factory `F`, returning an equivalent
// path-expression Ref. `pick` defaults to nodes.front().
template <typename TransferT>
typename PathExprFactory<TransferT>::Ref
exportTree(const Graph &g, const AtomTable<TransferT> &atoms, Id root,
           PathExprFactory<TransferT> &F, PickFn pick = {}) {
  detail::Exporter<TransferT> exp(g, atoms, F, std::move(pick));
  return exp.exportId(root);
}

// Batch convenience: export every root of an ImportResult into `F`, preserving
// cross-root sharing within a single Exporter (one shared memo).
template <typename TransferT>
std::vector<typename PathExprFactory<TransferT>::Ref>
exportBatch(const ImportResult<TransferT> &imp, PathExprFactory<TransferT> &F,
            PickFn pick = {}) {
  detail::Exporter<TransferT> exp(imp.g, imp.atoms, F, std::move(pick));
  std::vector<typename PathExprFactory<TransferT>::Ref> out;
  out.reserve(imp.roots.size());
  for (Id r : imp.roots) {
    out.push_back(exp.exportId(r));
  }
  return out;
}

} // namespace ean
} // namespace elimination


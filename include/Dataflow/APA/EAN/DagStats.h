#pragma once

// Structural statistics of a hash-consed path-expression DAG (a batch of
// PathExprFactory roots), for the EAN evaluation (paper Table VI). All measures
// are computed over the set of nodes reachable from the given roots.
//
//   uniqueNodes  – distinct hash-consed nodes (retained memory proxy)
//   uniqueEdges  – child links summed over unique nodes (factory construction)
//   unions/concats/stars/atoms/zeros/ones – unique-node counts by kind
//   expandedTree – occurrence multiplicity summed over roots (tree size)
//   maxDepth     – longest root-to-leaf path
//   sharing()    – expandedTree / uniqueNodes (how much hash-consing folds)

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

#include "Dataflow/APA/Core/PathExpr.h"

namespace elimination {
namespace ean {

struct DagStats {
  std::size_t uniqueNodes = 0;
  std::size_t uniqueEdges = 0;
  std::size_t unions = 0;
  std::size_t concats = 0;
  std::size_t stars = 0;
  std::size_t atoms = 0;
  std::size_t zeros = 0;
  std::size_t ones = 0;
  double expandedTree = 0.0;
  std::size_t maxDepth = 0;

  double sharing() const {
    return uniqueNodes ? expandedTree / static_cast<double>(uniqueNodes) : 0.0;
  }
};

template <typename TransferT>
DagStats computeDagStats(
    const std::vector<typename PathExprFactory<TransferT>::Ref> &roots) {
  using Factory = PathExprFactory<TransferT>;
  using Expr = typename Factory::Expr;
  using Kind = typename Factory::Kind;

  struct NodeInfo {
    std::size_t depth = 0;
    double mult = 0.0;
    std::uint8_t state = 0; // 1 = active/queued, 2 = done
  };

  DagStats st;
  llvm::DenseMap<const Expr *, NodeInfo> info;
  std::vector<const Expr *> post; // post-order (children before parents)
  llvm::SmallVector<std::pair<const Expr *, bool>, 64> stack;

  for (const auto &r : roots) {
    const Expr *root = r.get();
    if (!root) {
      continue;
    }
    auto [it, inserted] = info.try_emplace(root, NodeInfo{0, 0.0, 1});
    if (!inserted) {
      continue;
    }
    stack.emplace_back(root, false);
    while (!stack.empty()) {
      auto [e, expanded] = stack.back();
      stack.pop_back();
      if (!expanded) {
        if (info[e].state == 2) {
          continue;
        }
        stack.emplace_back(e, true);
        auto pushChild = [&](const Expr *c) {
          if (!c) {
            return;
          }
          auto [cit, cinserted] = info.try_emplace(c, NodeInfo{0, 0.0, 1});
          if (cinserted || cit->second.state != 2) {
            stack.emplace_back(c, false);
          }
        };
        if (e->K == Kind::Union || e->K == Kind::Concat) {
          pushChild(e->R.get());
          pushChild(e->L.get());
        } else if (e->K == Kind::Star) {
          pushChild(e->L.get());
        }
        continue;
      }
      auto &self = info[e];
      if (self.state == 2) {
        continue;
      }
      std::size_t childEdges = 0;
      std::size_t childDepth = 0;
      auto accChild = [&](const Expr *c) {
        if (c) {
          ++childEdges;
          childDepth = std::max(childDepth, info[c].depth);
        }
      };
      switch (e->K) {
      case Kind::Zero: ++st.zeros; break;
      case Kind::One: ++st.ones; break;
      case Kind::Atom: ++st.atoms; break;
      case Kind::Union: ++st.unions; accChild(e->L.get()); accChild(e->R.get()); break;
      case Kind::Concat: ++st.concats; accChild(e->L.get()); accChild(e->R.get()); break;
      case Kind::Star: ++st.stars; accChild(e->L.get()); break;
      }
      st.uniqueEdges += childEdges;
      self.depth = 1 + childDepth;
      self.state = 2;
      post.push_back(e);
    }
  }

  st.uniqueNodes = post.size();
  for (const auto &r : roots) {
    if (r) {
      auto it = info.find(r.get());
      if (it != info.end()) {
        st.maxDepth = std::max(st.maxDepth, it->second.depth);
        it->second.mult += 1.0;
      }
    }
  }

  // Expanded tree size = sum of occurrence multiplicities (top-down path counts;
  // reverse post-order = parents before children).
  for (auto it = post.rbegin(); it != post.rend(); ++it) {
    const Expr *e = *it;
    const double m = info[e].mult;
    if (e->K == Kind::Union || e->K == Kind::Concat) {
      if (const Expr *l = e->L.get()) {
        info[l].mult += m;
      }
      if (const Expr *r = e->R.get()) {
        info[r].mult += m;
      }
    } else if (e->K == Kind::Star) {
      if (const Expr *l = e->L.get()) {
        info[l].mult += m;
      }
    }
  }
  for (const Expr *e : post) {
    st.expandedTree += info[e].mult;
  }

  return st;
}

} // namespace ean
} // namespace elimination


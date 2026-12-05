// EAN M4 tests: reuse-aware batch extraction (Algorithm 2), the Eq. 5
// objective, cycle-safe extraction, and the switchable plateau mode.

#include "Dataflow/APA/EAN/BatchExtract.h"

#include "BoolKleene.h"
#include "Dataflow/APA/EAN/Canonical.h"
#include "Dataflow/APA/EAN/EAN.h"
#include "Dataflow/APA/EAN/Export.h"
#include "Dataflow/APA/EAN/Factorize.h"
#include "Dataflow/APA/EAN/Import.h"

#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>

// Frozen pre-optimization implementation: an independent compatibility oracle
// for discounted refinement, deterministic ties, and bounded work queues.
namespace elimination {
namespace ean {
namespace detail {
template <typename WNodeFn, typename DiscFn>
RelaxState frozenCycleSafeExtract(Graph &g, WNodeFn wNode, DiscFn disc,
                                  std::size_t passes) {
  RelaxState st;
  const auto ids = g.classIds();

  std::deque<Id> worklist;
  std::unordered_set<std::uint32_t> queued;
  for (Id c : ids) {
    worklist.push_back(c);
    queued.insert(g.find(c).value());
  }

  // Generous safety cap on total relaxations so a pathological input cannot
  // spin forever; under the auto pass count this is never reached, so output is
  // unchanged. passes==0 would mean "no bound" but the caller never passes 0.
  const std::size_t nclasses = ids.size() + 1;
  const std::size_t cap =
      passes == 0 ? std::numeric_limits<std::size_t>::max()
                  : (passes > std::numeric_limits<std::size_t>::max() / nclasses
                         ? std::numeric_limits<std::size_t>::max()
                         : passes * nclasses);
  std::size_t steps = 0;

  while (!worklist.empty()) {
    if (++steps > cap) {
      break;
    }
    Id c0 = worklist.front();
    worklist.pop_front();
    const std::uint32_t cid = g.find(c0).value();
    queued.erase(cid);

    bool improved = false;
    forEachNodeInOrder(g, c0, [&](uint32_t, const PathLang &n) {
      double cost = wNode(n);
      bool eligible = true;
      for (Id q : n.children()) {
        const std::uint32_t qid = g.find(q).value();
        const double cc = st.at(qid);
        if (cc == kInf) {
          eligible = false;
          break;
        }
        cost += cc * disc(qid);
      }
      if (eligible && cost < st.at(cid)) {
        st.cost[cid] = cost;
        st.chosen[cid] = n;
        improved = true;
      }
    });

    if (improved) {
      // This class's cost improved (or became finite): re-relax every class
      // that references it as a child.
      llvm::SmallVector<Id, 8> parents;
      g.forEachParentClass(g.find(c0),
                           [&](Id p) { parents.push_back(g.find(p)); });
      std::sort(parents.begin(), parents.end());
      parents.erase(std::unique(parents.begin(), parents.end()), parents.end());
      for (Id p : parents) {
        const std::uint32_t pc = g.find(p).value();
        if (queued.insert(pc).second) {
          worklist.push_back(g.find(p));
        }
      }
    }
  }
  return st;
}

} // namespace detail
inline ExtractResult frozenReuseAwareExtract(Graph &g,
                                             const std::vector<Id> &roots,
                                             const CostModel &cm,
                                             const ExtractOptions &opts) {
  PathCostFn wf(cm);
  auto wNode = [&](const PathLang &n) { return wf.opWeight(n); };
  const std::size_t passes =
      opts.relaxPasses ? opts.relaxPasses : g.numberOfClasses() + 1;

  auto noDisc = [](std::uint32_t) { return 1.0; };
  detail::RelaxState best =
      detail::frozenCycleSafeExtract(g, wNode, noDisc, passes);
  double bestCost = detail::dagCost(g, roots, best.chosen, cm);

  for (std::size_t k = 0; k < opts.reuseIters; ++k) {
    const auto freq = detail::referenceCounts(g, roots, best.chosen);
    auto disc = [&](std::uint32_t qid) {
      auto it = freq.find(qid);
      const double f =
          (it == freq.end()) ? 0.0 : static_cast<double>(it->second);
      const double extra = f > 1.0 ? f - 1.0 : 0.0;
      return 1.0 / (1.0 + opts.discountLambda * extra);
    };
    detail::RelaxState cand =
        detail::frozenCycleSafeExtract(g, wNode, disc, passes);
    const double candCost = detail::dagCost(g, roots, cand.chosen, cm);
    const bool unchanged = detail::sameSelection(cand.chosen, best.chosen);
    if (candCost < bestCost) {
      best = std::move(cand);
      bestCost = candCost;
    }
    if (unchanged) {
      break;
    }
  }

  return ExtractResult{std::move(best.chosen), bestCost};
}

} // namespace ean
} // namespace elimination

namespace {

using namespace lotus_test_ean;
namespace ean = elimination::ean;
using ean::CostModel;
using ean::ExtractOptions;
using ean::Graph;
using ean::Id;
using ean::LawProfile;
using ean::PathLang;
using Factory = elimination::PathExprFactory<int>;
using Ref = Factory::Ref;

void collectUnique(const Ref &e, std::unordered_set<const void *> &seen) {
  if (!e || !seen.insert(e.get()).second)
    return;
  if (e->L)
    collectUnique(e->L, seen);
  if (e->R)
    collectUnique(e->R, seen);
}
std::size_t countUnique(const std::vector<Ref> &roots) {
  std::unordered_set<const void *> seen;
  for (const auto &r : roots)
    collectUnique(r, seen);
  return seen.size();
}

Ref seq3(Factory &F, Ref x, Ref y, Ref z) {
  return F.concat(F.concat(x, y), z);
}

std::uint64_t g_seed = 0x5A1AD;
std::uint32_t rnd() {
  g_seed = g_seed * 6364136223846793005ull + 1442695040888963407ull;
  return static_cast<std::uint32_t>(g_seed >> 33);
}
Ref randExpr(Factory &F, int depth) {
  if (depth <= 0 || (rnd() % 3 == 0))
    return F.atom(static_cast<int>(rnd() % 5));
  switch (rnd() % 4) {
  case 0:
    return F.unite(randExpr(F, depth - 1), randExpr(F, depth - 1));
  case 1:
    return F.concat(randExpr(F, depth - 1), randExpr(F, depth - 1));
  case 2:
    return F.star(randExpr(F, depth - 1));
  default:
    return F.atom(static_cast<int>(rnd() % 5));
  }
}

struct GeneralPathCost {
  using Cost = double;
  ean::PathCostFn fn;
  template <typename Fn> double cost(const PathLang &node, Fn child_cost) {
    return fn.cost(node, child_cost);
  }
};

} // namespace

TEST(EanBatchExtract, AdditiveTreeCostMatchesGeneralWeightedExtraction) {
  Factory f;
  std::vector<Ref> roots;
  for (size_t i = 0; i < 30; ++i)
    roots.push_back(randExpr(f, 4));
  auto imp = ean::importCanonical<int>(roots);
  ean::factorizeToFixpoint(imp.g, LawProfile::kleeneAlgebra());
  auto fractional = CostModel::uniform();
  fractional.wAtom = 0.25;
  fractional.wJoin = 1.5;
  fractional.wSeq = 0.0;
  for (auto model : {CostModel::uniform(), CostModel::profiled(), fractional}) {
    lotus::egraph::Extractor<PathLang, lotus::egraph::NoAnalysis<PathLang>,
                             ean::PathCostFn>
        fast(imp.g, ean::PathCostFn(model));
    lotus::egraph::Extractor<PathLang, lotus::egraph::NoAnalysis<PathLang>,
                             GeneralPathCost>
        general(imp.g, GeneralPathCost{ean::PathCostFn(model)});
    for (Id c : imp.g.classIds())
      EXPECT_DOUBLE_EQ(fast.findBestCost(c), general.findBestCost(c));
  }
}

TEST(EanBatchExtract, InvalidWeightsRetainGeneralCostPath) {
  auto model = CostModel::uniform();
  model.wSeq = -0.25;
  ean::PathCostFn fn(model);
  EXPECT_FALSE(fn.isNonNegativeAdditive());
  Factory f;
  auto imp = ean::importCanonical<int>({f.concat(f.atom(0), f.atom(1))});
  lotus::egraph::Extractor<PathLang, lotus::egraph::NoAnalysis<PathLang>,
                           ean::PathCostFn>
      ex(imp.g, fn);
  EXPECT_DOUBLE_EQ(ex.findBestCost(imp.roots.front()), 1.75);
  model.wSeq = std::numeric_limits<double>::infinity();
  EXPECT_FALSE(ean::PathCostFn(model).isNonNegativeAdditive());
  model.wSeq = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(ean::PathCostFn(model).isNonNegativeAdditive());
}

// dagCost computes Eq. 5 correctly on tiny known graphs.
TEST(EanBatchExtract, DagCostFormula) {
  ExtractOptions o0;
  o0.reuseIters = 0;

  { // single atom: alpha*1 + wAtom*1 = 2
    Factory F;
    auto imp = ean::importCanonical<int>({F.atom(0)});
    double c =
        ean::reuseAwareExtract(imp.g, imp.roots, CostModel::uniform(), o0)
            .dagCost;
    EXPECT_DOUBLE_EQ(c, 2.0);
  }
  { // a·b: N_unique=3, opTerm=wAtom+wAtom+wSeq=3 -> 1*3+3 = 6
    Factory F;
    auto imp = ean::importCanonical<int>({F.concat(F.atom(0), F.atom(1))});
    double c =
        ean::reuseAwareExtract(imp.g, imp.roots, CostModel::uniform(), o0)
            .dagCost;
    EXPECT_DOUBLE_EQ(c, 6.0);
  }
  { // a·a with gamma=1: N_unique=2, opTerm=2, C_repeat=(2-1)*wAtom=1 -> 2+2+1 =
    // 5
    Factory F;
    CostModel cm = CostModel::uniform();
    cm.gamma = 1.0;
    auto imp = ean::importCanonical<int>({F.concat(F.atom(0), F.atom(0))});
    double c = ean::reuseAwareExtract(imp.g, imp.roots, cm, o0).dagCost;
    EXPECT_DOUBLE_EQ(c, 5.0);
  }
}

// A cyclic e-graph (star + its unfolding referencing itself) must extract to a
// finite expression and terminate.
TEST(EanBatchExtract, CycleSafeExtractsFiniteRepresentative) {
  Factory F;
  Ref a = F.atom(0);
  Ref starA = F.star(a);
  const Mat before = evalRef(starA);

  auto imp = ean::importCanonical<int>({starA});
  const Id starCls = imp.g.find(imp.roots[0]);
  const PathLang &starNode = imp.g[starCls].nodes.front();
  ASSERT_TRUE(ean::isStar(starNode));
  const Id aCls = imp.g.find(starNode.children()[0]);

  // Add the star unfolding  1 ⊕ a·(a*)  and merge it into the star class,
  // making the e-graph intentionally cyclic (the unfold refers back to a*).
  const Id aStar = ean::canon::seq(imp.g, {aCls, starCls}); // a·(a*)
  const Id unfold =
      ean::canon::join(imp.g, {ean::canon::oneId(imp.g), aStar}); // 1 ⊕ a·(a*)
  imp.g.uniteChecked(starCls, unfold);
  imp.g.rebuild();

  // Extraction must terminate and pick the finite star representative.
  auto res = ean::reuseAwareExtract(imp.g, {imp.g.find(starCls)},
                                    CostModel::uniform(), ExtractOptions{});
  const PathLang &chosen = res.chosen.at(imp.g.find(starCls).value());
  EXPECT_TRUE(ean::isStar(chosen)) << "extractor picked the cyclic unfold";

  Factory G;
  ean::PickFn pick = [&](Id c) -> const PathLang & {
    return res.chosen.at(imp.g.find(c).value());
  };
  Ref out =
      ean::exportTree<int>(imp.g, imp.atoms, imp.g.find(starCls), G, pick);
  EXPECT_TRUE(evalRef(out) == before);
}

// The reuse loop never yields a worse Eq. 5 cost than the initial tree solution
// (safety net), and export stays semantics-preserving.
TEST(EanBatchExtract, ReuseNeverWorseThanTree) {
  Factory F;
  Ref a = F.atom(0), b = F.atom(1), c = F.atom(2), d = F.atom(3);
  Ref p = F.unite(a, b);
  Ref r1 = F.unite(F.concat(p, c), F.concat(p, d));
  Ref r2 = F.concat(p, c);
  std::vector<Ref> R = {r1, r2};
  std::vector<Mat> before = {evalRef(r1), evalRef(r2)};

  auto imp = ean::importCanonical<int>(R);
  ean::factorizeToFixpoint(imp.g, LawProfile::kleeneAlgebra());

  CostModel cm = CostModel::uniform();
  ExtractOptions o0;
  o0.reuseIters = 0;
  ExtractOptions o3;
  o3.reuseIters = 3;
  const double cTree = ean::reuseAwareExtract(imp.g, imp.roots, cm, o0).dagCost;
  const double cReuse =
      ean::reuseAwareExtract(imp.g, imp.roots, cm, o3).dagCost;
  EXPECT_LE(cReuse, cTree + 1e-9);

  auto res = ean::reuseAwareExtract(imp.g, imp.roots, cm, o3);
  Factory G;
  ean::PickFn pick = [&](Id id) -> const PathLang & {
    return res.chosen.at(imp.g.find(id).value());
  };
  auto out = ean::exportBatch<int>(imp, G, pick);
  ASSERT_EQ(out.size(), 2u);
  EXPECT_TRUE(evalRef(out[0]) == before[0]);
  EXPECT_TRUE(evalRef(out[1]) == before[1]);
}

// Full ean() with reuse-aware extraction reduces nodes and preserves semantics
// in both plateau modes.
TEST(EanBatchExtract, EndToEndBothPlateauModes) {
  for (ExtractOptions::PlateauCost mode :
       {ExtractOptions::PlateauCost::Tree, ExtractOptions::PlateauCost::Dag}) {
    Factory F;
    Ref a = F.atom(0), b = F.atom(1), c = F.atom(2), d = F.atom(3),
        e = F.atom(4);
    Ref r =
        F.unite(F.unite(seq3(F, a, b, c), seq3(F, a, b, d)), seq3(F, a, b, e));
    const Mat before = evalRef(r);
    const std::size_t origUnique = countUnique({r});

    ExtractOptions opts;
    opts.plateauMode = mode;
    Factory G;
    auto out =
        ean::ean<int>({r}, LawProfile::kleeneAlgebra(), CostModel::uniform(),
                      ean::Budget::unbounded(), G, nullptr, opts);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(evalRef(out[0]) == before);
    EXPECT_LE(countUnique(out), origUnique);
  }
}

// Decisive byte-identical guard for the work-queue rewrite of cycleSafeExtract:
// the parent-pointer worklist must compute the SAME least fixpoint (identical
// chosen node and cost per class) as the previous whole-graph pass relaxation.
// A local copy of the naive relaxation is the reference oracle.
namespace {
ean::detail::RelaxState naiveCycleSafe(ean::Graph &g, std::size_t passes) {
  ean::PathCostFn wf(CostModel::uniform());
  auto wNode = [&](const PathLang &n) { return wf.opWeight(n); };
  auto disc = [](std::uint32_t) { return 1.0; };
  ean::detail::RelaxState st;
  const auto ids = g.classIds();
  for (std::size_t pass = 0; pass < passes; ++pass) {
    bool changed = false;
    for (Id c0 : ids) {
      const std::uint32_t cid = g.find(c0).value();
      const auto &cls = g[c0];
      for (const PathLang &n : cls.nodes) {
        double cost = wNode(n);
        bool eligible = true;
        for (Id q : n.children()) {
          const std::uint32_t qid = g.find(q).value();
          const double cc = st.at(qid);
          if (cc == ean::detail::kInf) {
            eligible = false;
            break;
          }
          cost += cc * disc(qid);
        }
        if (eligible && cost < st.at(cid)) {
          st.cost[cid] = cost;
          st.chosen[cid] = n;
          changed = true;
        }
      }
    }
    if (!changed)
      break;
  }
  return st;
}
} // namespace

TEST(EanBatchExtract, WorklistExtractMatchesNaive) {
  ean::PathCostFn wf(CostModel::uniform());
  auto wNode = [&](const PathLang &n) { return wf.opWeight(n); };
  auto disc = [](std::uint32_t) { return 1.0; };

  for (int t = 0; t < 300; ++t) {
    Factory F;
    std::vector<Ref> R;
    const int k = 1 + static_cast<int>(rnd() % 3);
    for (int i = 0; i < k; ++i)
      R.push_back(randExpr(F, 4));

    auto imp = ean::importCanonical<int>(R);
    // Grow alternatives so classes carry multiple nodes (non-trivial
    // extraction).
    ean::factorizeToFixpoint(imp.g, LawProfile::kleeneAlgebra());
    imp.g.rebuild();

    const std::size_t passes = imp.g.numberOfClasses() + 1;
    ean::detail::RelaxState wl =
        ean::detail::cycleSafeExtract(imp.g, wNode, disc, passes);
    ean::detail::RelaxState nv = naiveCycleSafe(imp.g, passes);

    ASSERT_EQ(wl.cost.size(), nv.cost.size()) << "trial " << t;
    for (const auto &kv : nv.cost) {
      auto it = wl.cost.find(kv.first);
      ASSERT_NE(it, wl.cost.end()) << "trial " << t << " class " << kv.first;
      EXPECT_DOUBLE_EQ(it->second, kv.second) << "trial " << t;
      auto cit = wl.chosen.find(kv.first);
      auto nit = nv.chosen.find(kv.first);
      ASSERT_NE(cit, wl.chosen.end());
      ASSERT_NE(nit, nv.chosen.end());
      EXPECT_TRUE(cit->second == nit->second)
          << "trial " << t << " class " << kv.first << ": chosen node differs";
    }
  }
}

TEST(EanBatchExtract, RandomizedDifferential) {
  for (int t = 0; t < 400; ++t) {
    Factory F;
    std::vector<Ref> R;
    std::vector<Mat> before;
    const int k = 1 + static_cast<int>(rnd() % 3);
    for (int i = 0; i < k; ++i) {
      Ref e = randExpr(F, 4);
      R.push_back(e);
      before.push_back(evalRef(e));
    }
    ExtractOptions opts;
    opts.reuseIters = 3;
    opts.plateauMode = (t % 2) ? ExtractOptions::PlateauCost::Dag
                               : ExtractOptions::PlateauCost::Tree;
    ean::Budget b = ean::Budget::unbounded();
    b.roundLimit = 200;

    Factory G;
    auto out = ean::ean<int>(R, LawProfile::kleeneAlgebra(),
                             CostModel::uniform(), b, G, nullptr, opts);
    ASSERT_EQ(out.size(), R.size()) << "trial " << t;
    for (std::size_t i = 0; i < R.size(); ++i) {
      EXPECT_TRUE(evalRef(out[i]) == before[i])
          << "trial " << t << " root " << i;
    }
  }
}

TEST(EanBatchExtract, DenseRefinementMatchesFrozenImplementation) {
  for (int trial = 0; trial < 40; ++trial) {
    Factory f;
    std::vector<Ref> roots;
    for (int i = 0; i < 4; ++i)
      roots.push_back(randExpr(f, 5));
    roots.push_back(roots.front()); // preserve external root multiplicity
    auto imp = ean::importCanonical<int>(roots);
    ean::factorizeToFixpoint(imp.g, LawProfile::kleeneAlgebra());
    auto repeated = CostModel::profiled();
    repeated.gamma = 0.75;
    for (auto cm : {CostModel::uniform(), CostModel::dag(), repeated}) {
      for (std::size_t iters : {0u, 1u, 3u, 8u}) {
        ExtractOptions opts;
        opts.reuseIters = iters;
        opts.discountLambda = trial % 2 ? 0.5 : 2.0;
        const auto expected =
            ean::frozenReuseAwareExtract(imp.g, imp.roots, cm, opts);
        const auto actual = ean::reuseAwareExtract(imp.g, imp.roots, cm, opts);
        EXPECT_DOUBLE_EQ(actual.dagCost, expected.dagCost) << "trial " << trial;
        EXPECT_TRUE(ean::detail::sameSelection(actual.chosen, expected.chosen))
            << "trial " << trial << " iterations " << iters;
      }
    }
  }
}

TEST(EanBatchExtract, DenseRelaxationPreservesDiscountedBoundedQueueResults) {
  for (int trial = 0; trial < 50; ++trial) {
    Factory f;
    auto imp = ean::importCanonical<int>({randExpr(f, 5), randExpr(f, 5)});
    ean::factorizeToFixpoint(imp.g, LawProfile::kleeneAlgebra());
    ean::PathCostFn cost(CostModel::profiled());
    auto weight = [&](const PathLang &n) { return cost.opWeight(n); };
    auto discount = [](std::uint32_t c) { return 1.0 / (1.0 + 0.5 * (c % 5)); };
    for (std::size_t passes : {0u, 1u, 2u}) {
      const auto expected =
          ean::detail::frozenCycleSafeExtract(imp.g, weight, discount, passes);
      const auto actual =
          ean::detail::cycleSafeExtract(imp.g, weight, discount, passes);
      EXPECT_EQ(actual.cost, expected.cost);
      EXPECT_TRUE(ean::detail::sameSelection(actual.chosen, expected.chosen));
    }
  }
}

TEST(EanBatchExtract, ZeroRepeatWeightDoesNotOverflowExpandedMultiplicity) {
  Graph g;
  auto root = g.add(ean::makeAtom(0));
  for (int i = 0; i < 1100; ++i)
    root = g.add(ean::makeSeq({root, root}));
  g.rebuild();
  auto cm = CostModel::uniform();
  cm.wAtom = cm.wSeq = 0.0;
  auto result = ean::reuseAwareExtract(g, {root}, cm, ExtractOptions{});
  EXPECT_DOUBLE_EQ(result.dagCost, 1101.0);
  EXPECT_EQ(result.chosen.size(), 1101u);
}

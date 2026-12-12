#pragma once

// Star-family rewrites (paper Table I, §III.C). M5 implements SLIDING:
//
//     (a·w)*·a  =  a·(w·a)*        (Kleene sliding; Law::Sliding)
//
// as a direct variadic-sequence pass, mirroring Factorize. It matches an
// adjacent pair inside a SEQ where the left element is a star whose body begins
// with the class that immediately follows it, and adds the "slid" form as an
// equivalent representation (the original is retained; extraction chooses).
// Star NORMALIZATION ((a*)*=a*, 0*=1*=1) is already enforced unconditionally by
// canon::star at construction, so it needs no rule here. Star UNFOLDING (which
// makes the e-graph cyclic) and the EXPLORE phase are deferred; cycle-safe
// extraction (M4) is already in place for when unfolding lands.
//
// Sliding does not create cycles; the rewritten star (w·a)* is an ordinary
// finite star. Termination follows from canonical hash-consing (re-running
// yields the same interned nodes → uniteChecked no-op).

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

#include "Dataflow/APA/EAN/Canonical.h"
#include "Dataflow/APA/EAN/LawProfile.h"
#include "Dataflow/APA/EAN/PathLang.h"

namespace elimination {
namespace ean {
namespace detail {

// If class `c` contains a star e-node, set `bodyClass` to its body's canonical
// class id and return true (smallest star node wins).
inline bool starBodyClass(const Graph &g, Id c, Id &bodyClass) {
  return withSmallestNode(g, c, isStar, [&](const PathLang &n) {
    bodyClass = g.find(n.children().front());
  });
}

struct SlideAction {
  Id classId; // the SEQ e-class gaining an alternative
  Id a{};     // first(body) == elems[splitIdx+1]
  Id bodySingle{};
  std::uint32_t seqEnode = 0;
  std::uint32_t seqLen = 0;
  std::uint32_t splitIdx = 0;
  std::uint32_t bodyOff = 0;
  std::uint32_t bodyLen = 0;
};

} // namespace detail

// One round of sliding over the whole e-graph. Returns the number of e-classes
// that gained a new representation.
inline std::size_t slideRound(Graph &g, const LawProfile &L) {
  if (!L.has(Law::Sliding)) {
    return 0;
  }

  // Phase A: scan (read-only — no add / no unite).
  constexpr std::uint32_t kUnvisited = std::numeric_limits<std::uint32_t>::max();
  constexpr std::uint32_t kNoStar = std::numeric_limits<std::uint32_t>::max() - 1;
  const std::size_t id_space = g.idSpaceSize();
  std::vector<std::uint32_t> star_body_cache(id_space, kUnvisited);
  std::vector<detail::CachedClassSlice> body_cache(id_space);
  std::vector<Id> body_pool;
  std::vector<detail::SlideAction> actions;
  llvm::SmallVector<Id, 16> elems;

  for (Id c : g.classIds()) {
    detail::forEachMatchingNodeInOrder(
        g, c,
        [](const PathLang &n) { return isSeq(n) && n.children().size() >= 2; },
        [&](uint32_t nidx, const PathLang &node) {
          elems.clear();
          elems.reserve(node.children().size());
          for (Id e : node.children()) {
            elems.push_back(g.find(e));
          }
          const std::uint32_t seqLen = static_cast<std::uint32_t>(elems.size());
          for (std::size_t i = 0; i + 1 < elems.size(); ++i) {
            const std::uint32_t lhs_id = elems[i].value();
            std::uint32_t cached_body = star_body_cache[lhs_id];
            if (cached_body == kUnvisited) {
              Id bodyClass;
              if (detail::starBodyClass(g, elems[i], bodyClass)) {
                cached_body = bodyClass.value();
              } else {
                cached_body = kNoStar;
              }
              star_body_cache[lhs_id] = cached_body;
            }
            if (cached_body == kNoStar) {
              continue;
            }

            const Id bodyClass(cached_body);
            const detail::CachedClassSlice body = detail::cachedClassChildren(
                g, bodyClass, isSeq, body_cache, body_pool);
            const Id firstBody =
                (body.len == 0) ? bodyClass : body_pool[body.offset];
            if (!(firstBody == elems[i + 1])) {
              continue; // trailing element must equal star body's first
            }

            detail::SlideAction act;
            act.classId = c;
            act.a = firstBody;
            act.bodySingle = bodyClass;
            act.seqEnode = nidx;
            act.seqLen = seqLen;
            act.splitIdx = static_cast<std::uint32_t>(i);
            act.bodyOff = body.offset;
            act.bodyLen = body.len;
            actions.push_back(act);
          }
        });
  }

  // Phase B: build the slid forms and unite them in.
  detail::CanonCache canon(g);
  llvm::SmallVector<Id, 16> rotated;
  llvm::SmallVector<Id, 16> new_elems;
  std::size_t changes = 0;
  for (const auto &act : actions) {
    Id newStarBody;
    if (act.bodyLen == 0) {
      newStarBody = act.bodySingle;
    } else {
      rotated.clear();
      rotated.reserve(act.bodyLen);
      const Id *b = body_pool.data() + act.bodyOff;
      rotated.append(b + 1, b + act.bodyLen);
      rotated.push_back(act.a);
      newStarBody = canon::seq(canon, rotated);
    }
    const Id newStar = canon::star(canon, newStarBody);

    new_elems.clear();
    new_elems.reserve(act.seqLen);
    // Existing e-node `act.seqEnode` stays intact before g.rebuild(), so its
    // child array can be read directly without an intermediate Phase-A pool.
    g.visitEnode(act.seqEnode, [&](const PathLang &origSeq) {
      const auto &orig = origSeq.children();
      if (act.splitIdx > 0) {
        new_elems.append(orig.begin(), orig.begin() + act.splitIdx);
      }
      new_elems.push_back(act.a);
      new_elems.push_back(newStar);
      if (act.splitIdx + 2 < act.seqLen) {
        new_elems.append(orig.begin() + act.splitIdx + 2, orig.end());
      }
    });
    const Id newSeq = canon::seq(canon, new_elems);
    if (g.uniteChecked(act.classId, newSeq).second) {
      ++changes;
    }
  }

  // canon::* dirties the e-graph even on memo hits; always restore clean state.
  g.rebuild();
  return changes;
}

} // namespace ean
} // namespace elimination


/**
 * @file AliasAnalysisWrapperBackend.cpp
 * @brief Backend query routing logic
 *
 * This file implements the core backend query routing logic that dispatches
 * alias queries to the appropriate underlying alias analysis backend based on
 * the configured AAConfig. It handles:
 * - Routing queries to individual backends (Andersen, DyckAA, CFL, TPA, etc.)
 * - Combined mode that merges results from multiple backends
 * - Helper function for combining alias results
 */

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "SeaDsaState.h"

#if LOTUS_AA_WRAPPER_ENABLE_DDA
#include "Alias/DemandDriven/DDA/FlowDDA.h"
#endif
#if LOTUS_AA_WRAPPER_ENABLE_CCLYZER
#include "Alias/InclusionBased/CclyzerAA/CclyzerAA.h"
#endif
#include "Alias/InclusionBased/SparrowAA/AndersenAA.h"
#if LOTUS_AA_WRAPPER_ENABLE_TPA
#include "Alias/InclusionBased/TPA/PointerAnalysis/Analysis/SemiSparsePointerAnalysis.h"
#include "Alias/InclusionBased/TPA/PointerAnalysis/Support/PtsSet.h"
#endif
#include "Alias/Specialized/UnderApproxAA/UnderApproxAA.h"
#include "Alias/UnificationBased/DyckAA/DyckAliasAnalysis.h"

#include <algorithm>
#include <optional>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AliasAnalysis.h>
#include <llvm/Analysis/CFLAndersAliasAnalysis.h>
#include <llvm/Analysis/CFLSteensAliasAnalysis.h>
#include <llvm/Analysis/MemoryLocation.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Operator.h>

using namespace llvm;
using namespace lotus;

namespace {
/**
 * @brief Combine alias results from multiple sound alias analysis backends
 *
 * Implements conservative merging of results from multiple backends. See
 * AliasAnalysisWrapperCore.cpp for detailed documentation.
 *
 * @param Results Array of alias results from different backends
 * @return Combined alias result
 */
llvm::AliasResult
combineAliasResults(llvm::ArrayRef<llvm::AliasResult> Results) {
  bool SawNo = false, SawMust = false, SawPartial = false;
  for (auto R : Results) {
    if (R == llvm::AliasResult::NoAlias)
      SawNo = true;
    else if (R == llvm::AliasResult::MustAlias)
      SawMust = true;
    else if (R == llvm::AliasResult::PartialAlias)
      SawPartial = true;
  }

  // Contradiction (shouldn't happen with sound analyses): fall back to
  // MayAlias.
  if (SawNo && SawMust)
    return llvm::AliasResult::MayAlias;
  if (SawNo)
    return llvm::AliasResult::NoAlias;
  if (SawMust)
    return llvm::AliasResult::MustAlias;
  if (SawPartial)
    return llvm::AliasResult::PartialAlias;
  return llvm::AliasResult::MayAlias;
}

const Function *parentFunctionOf(const Value *v) {
  if (const auto *I = dyn_cast<Instruction>(v))
    return I->getFunction();
  if (const auto *A = dyn_cast<Argument>(v))
    return A->getParent();
  return nullptr;
}

struct StrippedOffsetPtr {
  const Value *base = nullptr;
  int64_t extraOffset = 0;
  bool hasValidExtraOffset = true;
};

StrippedOffsetPtr unwrapPtrAndConstOffset(const Value *v,
                                          const DataLayout &dl) {
  StrippedOffsetPtr out;
  if (!v) {
    out.hasValidExtraOffset = false;
    return out;
  }
  const Value *cur = v->stripPointerCasts();
  if (isa<Instruction>(cur) || isa<Argument>(cur) || isa<GlobalValue>(cur)) {
    out.base = cur;
    return out;
  }
  if (const auto *GEP = dyn_cast<GEPOperator>(cur)) {
    APInt off(dl.getIndexSizeInBits(GEP->getPointerAddressSpace()), 0);
    if (GEP->accumulateConstantOffset(dl, off) && off.isSignedIntN(63)) {
      out.base = GEP->getPointerOperand()->stripPointerCasts();
      out.extraOffset = off.getSExtValue();
      return out;
    }
    out.base = GEP->getPointerOperand()->stripPointerCasts();
    out.hasValidExtraOffset = false;
    return out;
  }
  out.base = cur;
  return out;
}

std::optional<uint64_t> uniformAccessedTypeSize(const seadsa::Graph::Set &types,
                                                const DataLayout &dl) {
  if (types.isEmpty())
    return std::nullopt;
  auto it = types.begin();
  const Type *firstTy = *it;
  if (!firstTy || !firstTy->isSized())
    return std::nullopt;
  const uint64_t sz = dl.getTypeStoreSize(const_cast<Type *>(firstTy));
  ++it;
  for (; it != types.end(); ++it) {
    const Type *ty = *it;
    if (!ty || !ty->isSized() ||
        dl.getTypeStoreSize(const_cast<Type *>(ty)) != sz)
      return std::nullopt;
  }
  return sz;
}

struct SeaDsaResolvedCell {
  const seadsa::Graph *graph = nullptr;
  seadsa::Cell cell;
  const seadsa::Node *node = nullptr;
  unsigned offset = 0;
  bool validOffset = true;
};

bool resolveCellInGraph(const seadsa::Graph *graph, const StrippedOffsetPtr &p,
                        SeaDsaResolvedCell &out) {
  if (!graph || !p.base)
    return false;
  if (isa<GlobalValue>(p.base)) {
    if (!const_cast<seadsa::Graph *>(graph)->hasScalarCell(*p.base))
      return false;
  } else if (!graph->hasCell(*p.base)) {
    return false;
  }
  const seadsa::Cell &c = const_cast<seadsa::Graph *>(graph)->getCell(*p.base);
  if (c.isNull() || !c.getNode())
    return false;
  out.graph = graph;
  out.cell = c;
  out.node = c.getNode();
  const int64_t baseOff = static_cast<int64_t>(c.getOffset());
  if (!p.hasValidExtraOffset || baseOff + p.extraOffset < 0) {
    out.validOffset = false;
    out.offset = 0;
  } else {
    const int64_t totalOff = baseOff + p.extraOffset;
    if (p.extraOffset != 0 &&
        static_cast<uint64_t>(totalOff) >= out.node->size()) {
      out.validOffset = false;
      out.offset = 0;
    } else {
      out.offset = static_cast<unsigned>(totalOff);
    }
  }
  return true;
}

const seadsa::Graph *findCIGraph(const seadsa::GlobalAnalysis &ga,
                                 const Module &m) {
  for (const Function &F : m) {
    if (!F.isDeclaration() && ga.hasGraph(F))
      return &ga.getGraph(F);
  }
  return nullptr;
}

bool isUnsafeForNoAliasGlobal(const seadsa::Node *n) {
  if (!n)
    return true;
  const auto nt = n->getNodeType();
  return nt.global || nt.externGlobal || n->isExternal() ||
         n->isIncomplete() || n->isUnknown() || n->isIntToPtr() ||
         n->isPtrToInt();
}

bool areAllocSitesDisjoint(const seadsa::Node *n1, const seadsa::Node *n2) {
  if (!n1 || !n2)
    return false;
  const auto &s1 = n1->getAllocSites();
  const auto &s2 = n2->getAllocSites();
  if (s1.empty() || s2.empty())
    return false;
  for (const Value *a : s1) {
    if (s2.count(a) != 0)
      return false;
  }
  return true;
}

} // namespace

AliasResult AliasAnalysisWrapper::querySeaDsaLocations(
    const AliasAnalysisWrapper::SeaDsaState &state, const Module &module,
    const MemoryLocation &loc1, const MemoryLocation &loc2) {
  if (!state.globalAnalysis || !loc1.Ptr || !loc2.Ptr)
    return AliasResult::MayAlias;

  const DataLayout &dl = module.getDataLayout();
  const Value *p1raw = loc1.Ptr->stripPointerCasts();
  const Value *p2raw = loc2.Ptr->stripPointerCasts();
  if (!p1raw || !p2raw)
    return AliasResult::MayAlias;
  if (p1raw == p2raw)
    return AliasResult::MustAlias;

  const StrippedOffsetPtr u1 = unwrapPtrAndConstOffset(loc1.Ptr, dl);
  const StrippedOffsetPtr u2 = unwrapPtrAndConstOffset(loc2.Ptr, dl);
  if (!u1.base || !u2.base)
    return AliasResult::MayAlias;

  const Function *fn1 = parentFunctionOf(u1.base);
  const Function *fn2 = parentFunctionOf(u2.base);

  const seadsa::GlobalAnalysis &ga = *state.globalAnalysis;
  const seadsa::Graph *g1 = nullptr;
  const seadsa::Graph *g2 = nullptr;

  if (!state.isContextSensitive) {
    const seadsa::Graph *ciG = nullptr;
    if (fn1 && ga.hasGraph(*fn1))
      ciG = &ga.getGraph(*fn1);
    else if (fn2 && ga.hasGraph(*fn2))
      ciG = &ga.getGraph(*fn2);
    else
      ciG = findCIGraph(ga, module);
    g1 = ciG;
    g2 = ciG;
  } else {
    if (fn1 && ga.hasGraph(*fn1))
      g1 = &ga.getGraph(*fn1);
    if (fn2 && ga.hasGraph(*fn2))
      g2 = &ga.getGraph(*fn2);
    if (!g1 && isa<GlobalValue>(u1.base) && g2)
      g1 = g2;
    if (!g2 && isa<GlobalValue>(u2.base) && g1)
      g2 = g1;
  }

  SeaDsaResolvedCell rc1, rc2;
  const bool has1 = resolveCellInGraph(g1, u1, rc1);
  const bool has2 = resolveCellInGraph(g2, u2, rc2);

  if (!has1 && has2 && isa<GlobalValue>(u1.base) &&
      !isUnsafeForNoAliasGlobal(rc2.node)) {
    return AliasResult::NoAlias;
  }
  if (!has2 && has1 && isa<GlobalValue>(u2.base) &&
      !isUnsafeForNoAliasGlobal(rc1.node)) {
    return AliasResult::NoAlias;
  }

  if (!has1 || !has2)
    return AliasResult::MayAlias;

  const seadsa::Node *n1 = rc1.node;
  const seadsa::Node *n2 = rc2.node;

  if (n1->isIntToPtr() || n1->isPtrToInt() || n1->isUnknown() ||
      n2->isIntToPtr() || n2->isPtrToInt() || n2->isUnknown()) {
    return AliasResult::MayAlias;
  }

  if (rc1.graph != rc2.graph) {
    if (!n1->isExternal() && !n1->isIncomplete() && !n2->isExternal() &&
        !n2->isIncomplete() && areAllocSitesDisjoint(n1, n2)) {
      return AliasResult::NoAlias;
    }
    return AliasResult::MayAlias;
  }

  if (n1 != n2) {
    const bool extOrInc1 = n1->isExternal() || n1->isIncomplete();
    const bool extOrInc2 = n2->isExternal() || n2->isIncomplete();
    const auto nt1 = n1->getNodeType();
    const auto nt2 = n2->getNodeType();
    if (extOrInc1 && extOrInc2)
      return AliasResult::MayAlias;
    if (extOrInc1 && (nt2.global || nt2.externGlobal))
      return AliasResult::MayAlias;
    if (extOrInc2 && (nt1.global || nt1.externGlobal))
      return AliasResult::MayAlias;
    return AliasResult::NoAlias;
  }

  if (n1->isOffsetCollapsed() || n1->isArray() || !rc1.validOffset ||
      !rc2.validOffset) {
    return AliasResult::MayAlias;
  }

  unsigned o1 = rc1.offset;
  unsigned o2 = rc2.offset;
  const MemoryLocation *firstLoc = &loc1;
  if (o2 < o1) {
    std::swap(o1, o2);
    firstLoc = &loc2;
  }

  if (o1 == o2)
    return AliasResult::MayAlias;

  if (!n1->hasAccessedType(o1))
    return AliasResult::MayAlias;

  std::optional<uint64_t> sz1 =
      uniformAccessedTypeSize(n1->getAccessedType(o1), dl);
  if (!sz1.has_value())
    return AliasResult::MayAlias;

  uint64_t effectiveSz1 = *sz1;
  if (firstLoc->Size.hasValue() && firstLoc->Size.getValue() > effectiveSz1)
    effectiveSz1 = firstLoc->Size.getValue();

  return (static_cast<uint64_t>(o1) + effectiveSz1 > static_cast<uint64_t>(o2))
             ? AliasResult::MayAlias
             : AliasResult::NoAlias;
}

/**
 * @brief Route alias queries to the appropriate backend based on configuration
 *
 * This is the core query routing logic that dispatches alias queries to the
 * correct backend based on the configured implementation. It handles:
 * - Combined mode: queries multiple backends and merges results
 * - Individual backends: SparrowAA, DyckAA, TPA, CFL analyses, etc.
 * - Fast paths: pointer cast stripping, same-value detection
 *
 * @param v1 First pointer value
 * @param v2 Second pointer value
 * @return AliasResult from the appropriate backend, or MayAlias if
 * uninitialized
 *
 * @note Returns MayAlias conservatively if the wrapper is not initialized
 * @note Strips pointer casts before querying backends for better precision
 * @note Returns MustAlias immediately if both values (after cast stripping)
 *       are the same
 * @note In Combined mode, queries multiple backends and uses
 * combineAliasResults() to merge results conservatively
 * @note TPA backend uses points-to set intersection to determine aliasing:
 *       - If sets don't intersect -> NoAlias
 *       - If both are singletons and equal -> MustAlias
 *       - Otherwise -> MayAlias
 */
AliasResult AliasAnalysisWrapper::queryBackend(const Value *v1,
                                               const Value *v2) {
  if (!_initialized)
    return AliasResult::MayAlias;

  // stripPointerCasts() should not return null for valid pointers, but be
  // defensive
  const auto *v1s = v1->stripPointerCasts();
  const auto *v2s = v2->stripPointerCasts();
  if (!v1s || !v2s)
    return AliasResult::MayAlias; // Conservative fallback
  if (v1s == v2s)
    return AliasResult::MustAlias;

  auto mkLoc = [](const Value *v) {
    return MemoryLocation(v, LocationSize::beforeOrAfterPointer(), AAMDNodes());
  };

  if (_config.impl == AAConfig::Implementation::Combined) {
    SmallVector<AliasResult, 3> Rs;
    if (_andersen_aa)
      Rs.push_back(_andersen_aa->alias(mkLoc(v1s), mkLoc(v2s)));
    if (_dyck_aa && v1s && v2s) {
      Rs.push_back(
          _dyck_aa->mayAlias(const_cast<Value *>(v1s), const_cast<Value *>(v2s))
              ? AliasResult::MayAlias
              : AliasResult::NoAlias);
    }
    if (_llvm_aa)
      Rs.push_back(_llvm_aa->alias(mkLoc(v1), mkLoc(v2)));
    // If no backends returned results, return conservative MayAlias
    if (Rs.empty())
      return AliasResult::MayAlias;
    return combineAliasResults(Rs);
  }

  if (_andersen_aa)
    return _andersen_aa->alias(mkLoc(v1s), mkLoc(v2s));
  if (_seadsa_state)
    return querySeaDsaLocations(*_seadsa_state, *_module, mkLoc(v1), mkLoc(v2));
#if LOTUS_AA_WRAPPER_ENABLE_DDA
  if (_dda_aa)
    return _dda_aa->mayAlias(v1s, v2s) ? AliasResult::MayAlias
                                       : AliasResult::NoAlias;
#endif
  if (_dyck_aa)
    return _dyck_aa->mayAlias(const_cast<Value *>(v1s),
                              const_cast<Value *>(v2s))
               ? AliasResult::MayAlias
               : AliasResult::NoAlias;
  if (_llvm_aa)
    return _llvm_aa->alias(mkLoc(v1), mkLoc(v2));
  if (_underapprox_aa)
    return _underapprox_aa->mustAlias(v1, v2) ? AliasResult::MustAlias
                                              : AliasResult::NoAlias;
#if LOTUS_AA_WRAPPER_ENABLE_CCLYZER
  if (_cclyzer_aa && _cclyzer_aa->isInitialized())
    return _cclyzer_aa->alias(mkLoc(v1s), mkLoc(v2s));
#endif
  if (_cflanders_result)
    return _cflanders_result->query(mkLoc(v1), mkLoc(v2));
  if (_cflsteens_result)
    return _cflsteens_result->query(mkLoc(v1), mkLoc(v2));
#if LOTUS_AA_WRAPPER_ENABLE_TPA
  if (_tpa_aa) {
    // Get points-to sets for both values (context-insensitive)
    tpa::PtsSet pts1 = _tpa_aa->getPtsSet(v1s);
    tpa::PtsSet pts2 = _tpa_aa->getPtsSet(v2s);

    // Check if sets are empty (value not tracked)
    if (pts1.empty() || pts2.empty()) {
      // If we can't find one, conservatively return MayAlias
      return AliasResult::MayAlias;
    }

    // Check if sets intersect
    auto common = tpa::PtsSet::intersects(pts1, pts2);
    if (common.empty()) {
      return AliasResult::NoAlias;
    }

    // If both sets are singletons and equal, it's MustAlias
    if (pts1.size() == 1 && pts2.size() == 1 && pts1 == pts2) {
      return AliasResult::MustAlias;
    }

    // Otherwise, they may alias
    return AliasResult::MayAlias;
  }
#endif
  return AliasResult::MayAlias;
}

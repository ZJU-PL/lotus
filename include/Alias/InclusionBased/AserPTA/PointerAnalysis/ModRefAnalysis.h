/**
 * @file ModRefAnalysis.h
 * @brief Context- and field-sensitive Mod/Ref analysis backed by AserPTA.
 *
 * Computes intra- and inter-procedural modification (Mod) and reference (Ref)
 * summaries on top of a solved AserPTA SolverBase instance, leveraging:
 * - AserPTA's context-sensitive on-the-fly CallGraph<ctx>
 * - AserPTA's solved points-to sets (FIObject<ctx> / FSObject<ctx> + MemBlock)
 * - LLVM IR memory instructions (Load, Store, Atomic, VAArg, MemTransfer, MemSet)
 * - LLVM memory attributes and AliasSpecManager external specs
 */
#pragma once

#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Graph/CallGraph.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Graph/ConstraintGraph/ConstraintGraph.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/AllocSite.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/FieldInsensitive/FIObject.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/FieldSensitive/FSObject.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/FieldSensitive/MemBlock.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/PointerAnalysisPass.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Program/CallSite.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/PointsTo/PTSTrait.h"
#include "Alias/Infrastructure/Spec/AliasSpecManager.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SCCIterator.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/SparseBitVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>
#include <llvm/Pass.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdint>
#include <memory>
#include <queue>
#include <type_traits>
#include <utility>
#include <vector>

namespace aser {

/// Bitmask result of AserPTA Mod/Ref queries.
enum class ModRefResult : uint8_t {
  NoModRef = 0,
  Ref = 1 << 0,
  Mod = 1 << 1,
  ModRef = Ref | Mod
};

inline constexpr ModRefResult operator|(ModRefResult lhs, ModRefResult rhs) {
  return static_cast<ModRefResult>(static_cast<uint8_t>(lhs) |
                                   static_cast<uint8_t>(rhs));
}

inline constexpr ModRefResult operator&(ModRefResult lhs, ModRefResult rhs) {
  return static_cast<ModRefResult>(static_cast<uint8_t>(lhs) &
                                   static_cast<uint8_t>(rhs));
}

inline ModRefResult &operator|=(ModRefResult &lhs, ModRefResult rhs) {
  lhs = lhs | rhs;
  return lhs;
}

inline ModRefResult &operator&=(ModRefResult &lhs, ModRefResult rhs) {
  lhs = lhs & rhs;
  return lhs;
}

inline constexpr bool isNoModRef(ModRefResult res) {
  return res == ModRefResult::NoModRef;
}

inline constexpr bool isRefSet(ModRefResult res) {
  return (static_cast<uint8_t>(res) & static_cast<uint8_t>(ModRefResult::Ref)) !=
         0;
}

inline constexpr bool isModSet(ModRefResult res) {
  return (static_cast<uint8_t>(res) & static_cast<uint8_t>(ModRefResult::Mod)) !=
         0;
}

inline constexpr bool isModOrRefSet(ModRefResult res) {
  return res != ModRefResult::NoModRef;
}

inline const char *modRefResultToString(ModRefResult res) {
  switch (res) {
  case ModRefResult::NoModRef:
    return "NoModRef";
  case ModRefResult::Ref:
    return "Ref";
  case ModRefResult::Mod:
    return "Mod";
  case ModRefResult::ModRef:
    return "ModRef";
  }
  return "NoModRef";
}

/// Abstract memory modification and reference summary computed by ModRefAnalysis.
template <typename Solver> struct ModRefSummary {
  using ctx = typename Solver::ctx;
  using ObjTy = typename Solver::ObjTy;
  using BlockOffset = std::pair<const void *, size_t>;

  /// Exact modified / referenced CGObjNode IDs.
  llvm::SparseBitVector<> modObjs;
  llvm::SparseBitVector<> refObjs;

  /// Whole field-sensitive MemBlock<ctx>* accesses (used when an operation
  /// spans an aggregate block or unknown offsets, e.g., memset/memcpy/extcall).
  llvm::SmallPtrSet<const void *, 4> modWholeBlocks;
  llvm::SmallPtrSet<const void *, 4> refWholeBlocks;

  /// Field-sensitive (MemBlock<ctx>*, canonical physical offset) pairs for
  /// accesses resolved from un-materialized constant GEP expressions.
  llvm::DenseSet<BlockOffset> modBlockOffsets;
  llvm::DenseSet<BlockOffset> refBlockOffsets;

  /// Conservative universal/untracked side-effect flags.
  bool modUniversal = false;
  bool refUniversal = false;

  bool addModObj(NodeID id) { return modObjs.test_and_set(id); }
  bool addRefObj(NodeID id) { return refObjs.test_and_set(id); }

  bool addModWholeBlock(const void *block) {
    return block != nullptr && modWholeBlocks.insert(block).second;
  }

  bool addRefWholeBlock(const void *block) {
    return block != nullptr && refWholeBlocks.insert(block).second;
  }

  bool addModBlockOffset(const void *block, size_t offset) {
    return block != nullptr && modBlockOffsets.insert({block, offset}).second;
  }

  bool addRefBlockOffset(const void *block, size_t offset) {
    return block != nullptr && refBlockOffsets.insert({block, offset}).second;
  }

  bool isEmpty() const {
    return modObjs.empty() && refObjs.empty() && modWholeBlocks.empty() &&
           refWholeBlocks.empty() && modBlockOffsets.empty() &&
           refBlockOffsets.empty() && !modUniversal && !refUniversal;
  }

  bool hasMod() const {
    return !modObjs.empty() || !modWholeBlocks.empty() ||
           !modBlockOffsets.empty() || modUniversal;
  }

  bool hasRef() const {
    return !refObjs.empty() || !refWholeBlocks.empty() ||
           !refBlockOffsets.empty() || refUniversal;
  }

  bool touchesUniversal() const { return modUniversal || refUniversal; }

  bool merge(const ModRefSummary &other) {
    bool changed = false;
    if ((modObjs |= other.modObjs))
      changed = true;
    if ((refObjs |= other.refObjs))
      changed = true;
    for (const void *blk : other.modWholeBlocks) {
      if (modWholeBlocks.insert(blk).second)
        changed = true;
    }
    for (const void *blk : other.refWholeBlocks) {
      if (refWholeBlocks.insert(blk).second)
        changed = true;
    }
    for (const auto &bo : other.modBlockOffsets) {
      if (modBlockOffsets.insert(bo).second)
        changed = true;
    }
    for (const auto &bo : other.refBlockOffsets) {
      if (refBlockOffsets.insert(bo).second)
        changed = true;
    }
    if (other.modUniversal && !modUniversal) {
      modUniversal = true;
      changed = true;
    }
    if (other.refUniversal && !refUniversal) {
      refUniversal = true;
      changed = true;
    }
    return changed;
  }
};

/// Post-solving Mod/Ref analysis built on top of AserPTA.
template <typename Solver> class ModRefAnalysis {
public:
  using ctx = typename Solver::ctx;
  using CT = typename Solver::CT;
  using MMT = typename Solver::MMT;
  using Canonicalizer = typename MMT::Canonicalizer;
  using ObjTy = typename Solver::ObjTy;
  using MemModel = typename Solver::MemModel;
  using CallGraphTy = CallGraph<ctx>;
  using CallNodeTy = typename CallGraphTy::NodeType;
  using ConsGraphTy = ConstraintGraph<ctx>;
  using CGNodeTy = CGNodeBase<ctx>;
  using ObjNodeTy = CGObjNode<MemModel>;
  using Summary = ModRefSummary<Solver>;

private:
  using CtxFuncKey = std::pair<const ctx *, const llvm::Function *>;
  using CtxInstKey = std::pair<const ctx *, const llvm::Instruction *>;

  template <typename T, typename = void>
  struct HasMemBlockMethod : std::false_type {};
  template <typename T>
  struct HasMemBlockMethod<
      T, std::void_t<decltype(std::declval<const T *>()->getMemBlock())>>
      : std::true_type {};

  struct ResolvedPointer {
    llvm::SmallVector<NodeID, 8> objNodeIds;
    llvm::SmallVector<const ObjTy *, 8> objects;
    llvm::SmallVector<std::pair<const void *, size_t>, 4> unmaterializedOffsets;
    llvm::SmallVector<const void *, 4> fallbackWholeBlocks;
    bool hasUniversal = false;
    bool hasNullOnly = false;
    bool untracked = false;
  };

  const Solver *solver = nullptr;
  bool conservativeUnknownCalls = true;
  std::unique_ptr<lotus::alias::AliasSpecManager> ownedSpecMgr;
  const lotus::alias::AliasSpecManager *specMgr = nullptr;

  llvm::DenseMap<CtxFuncKey, Summary> ctxFuncSummaries;
  llvm::DenseMap<const llvm::Function *, Summary> funcSummaries;
  llvm::DenseMap<CtxInstKey, Summary> ctxCallSummaries;
  llvm::DenseMap<const llvm::Instruction *, Summary> callSummaries;
  llvm::DenseMap<const llvm::Function *, llvm::SmallVector<const ctx *, 4>>
      funcContexts;

  static const Summary &getEmptySummary() {
    static const Summary emptySummary;
    return emptySummary;
  }

  static llvm::StringRef stripNumericSuffix(llvm::StringRef name) {
    size_t dotPos = name.rfind('.');
    if (dotPos == llvm::StringRef::npos || dotPos == 0 ||
        dotPos + 1 >= name.size()) {
      return name;
    }
    llvm::StringRef suffix = name.substr(dotPos + 1);
    for (char ch : suffix) {
      if (ch < '0' || ch > '9') {
        return name;
      }
    }
    return name.substr(0, dotPos);
  }

  const lotus::FunctionSpec *
  lookupRawSpec(const llvm::Function *callee) const {
    if (!specMgr || !callee || !callee->hasName()) {
      return nullptr;
    }
    const auto &apiSpec = specMgr->getAPISpec();
    const llvm::StringRef rawName = callee->getName();
    if (const auto *spec = apiSpec.get(rawName.str())) {
      return spec;
    }
    const llvm::StringRef stripped = stripNumericSuffix(rawName);
    if (stripped != rawName) {
      if (const auto *spec = apiSpec.get(stripped.str())) {
        return spec;
      }
    }
    return nullptr;
  }

  static size_t canonicalBlockOffset(const void *blkVoid, size_t rawOffset) {
    if constexpr (HasMemBlockMethod<ObjTy>::value) {
      const auto *blk = static_cast<const MemBlock<ctx> *>(blkVoid);
      if (blk && blk->isAggregateBlock()) {
        if (const MemLayout *layout = blk->getLayout()) {
          size_t mutOffset = rawOffset;
          layout->indexPhysicalOffset(mutOffset);
          return mutOffset;
        }
      }
    }
    return rawOffset;
  }

  ResolvedPointer resolvePointer(const ctx *ptrCtx,
                                 const llvm::Value *ptrVal) const {
    ResolvedPointer out;
    if (!solver || !ptrVal || !ptrVal->getType()->isPointerTy()) {
      return out;
    }

    const ConsGraphTy *cg = solver->getConsGraph();
    if (!cg) {
      out.untracked = true;
      return out;
    }

    const NodeID nodeId = solver->getSuperNodeIDForValue(ptrCtx, ptrVal);
    if (nodeId != INVALID_NODE_ID) {
      const CGNodeTy *ptrNode = cg->getNode(nodeId);
      if (ptrNode->isNullPtr()) {
        out.hasNullOnly = true;
        return out;
      }
      if (ptrNode->isUniPtr()) {
        out.hasUniversal = true;
        return out;
      }

      if (PTSTrait<typename Solver::PtsTy>::isEmpty(nodeId)) {
        return out;
      }

      bool sawNonNullObj = false;
      bool sawNullObj = false;
      for (auto it = PTSTrait<typename Solver::PtsTy>::begin(nodeId),
                ie = PTSTrait<typename Solver::PtsTy>::end(nodeId);
           it != ie; ++it) {
        const NodeID objId = *it;
        const CGNodeTy *cgNode = cg->getNode(objId);
        const auto *objNode = llvm::dyn_cast<ObjNodeTy>(cgNode);
        if (!objNode) {
          continue;
        }
        const ObjTy *obj = objNode->getObject();
        if (obj->isNullObj()) {
          sawNullObj = true;
          continue;
        }
        if (obj->isUniversalObj()) {
          out.hasUniversal = true;
          sawNonNullObj = true;
          continue;
        }
        sawNonNullObj = true;
        out.objNodeIds.push_back(objId);
        out.objects.push_back(obj);
      }
      if (sawNullObj && !sawNonNullObj && !out.hasUniversal) {
        out.hasNullOnly = true;
      }
      return out;
    }

    // Fallback for un-canonicalized ConstantExpr GEP / cast operands (e.g.
    // when CanonicalizeGEPPass was not run prior to solver->analyze()).
    const llvm::Value *canon = Canonicalizer::canonicalize(ptrVal);
    if (llvm::isa<llvm::ConstantPointerNull>(canon)) {
      out.hasNullOnly = true;
      return out;
    }
    if (llvm::isa<llvm::UndefValue>(canon)) {
      out.hasUniversal = true;
      return out;
    }

    const llvm::Module *mod = solver->getLLVMModule();
    if (!mod) {
      out.untracked = true;
      return out;
    }

    const llvm::DataLayout &DL = mod->getDataLayout();
    llvm::APInt constOffset(DL.getIndexTypeSizeInBits(ptrVal->getType()), 0);
    const llvm::Value *baseVal =
        ptrVal->stripAndAccumulateConstantOffsets(DL, constOffset, true);
    if (baseVal && baseVal != ptrVal) {
      ResolvedPointer baseRes = resolvePointer(ptrCtx, baseVal);
      if (baseRes.hasUniversal) {
        out.hasUniversal = true;
      }
      if (baseRes.hasNullOnly && baseRes.objects.empty() &&
          !baseRes.hasUniversal && !baseRes.untracked) {
        out.hasNullOnly = true;
      }

      if constexpr (MMT::COLLAPSE_GEP || !HasMemBlockMethod<ObjTy>::value) {
        out.objNodeIds.append(baseRes.objNodeIds.begin(),
                              baseRes.objNodeIds.end());
        out.objects.append(baseRes.objects.begin(), baseRes.objects.end());
        out.untracked |= baseRes.untracked;
        return out;
      } else {
        for (size_t i = 0; i < baseRes.objects.size(); ++i) {
          const ObjTy *baseObj = baseRes.objects[i];
          const NodeID baseObjId = baseRes.objNodeIds[i];
          const MemBlock<ctx> *blk = baseObj->getMemBlock();
          if (!blk || blk->isFIBlock()) {
            out.objNodeIds.push_back(baseObjId);
            out.objects.push_back(baseObj);
            continue;
          }

          const int64_t signedDelta = constOffset.getSExtValue();
          const int64_t baseOff =
              static_cast<int64_t>(baseObj->getPhysicalOffset());
          if (signedDelta < -baseOff) {
            out.fallbackWholeBlocks.push_back(blk);
            continue;
          }
          const size_t rawOff = static_cast<size_t>(baseOff + signedDelta);
          if (const ObjTy *fieldObj = blk->getExistingObjectAt(rawOff)) {
            if (auto *fieldNode = fieldObj->getObjNodeOrNull()) {
              out.objNodeIds.push_back(fieldNode->getNodeID());
              out.objects.push_back(fieldObj);
              continue;
            }
          }
          out.unmaterializedOffsets.emplace_back(
              blk, canonicalBlockOffset(blk, rawOff));
        }
        for (const auto &bo : baseRes.unmaterializedOffsets) {
          const auto *blk = static_cast<const MemBlock<ctx> *>(bo.first);
          const int64_t signedDelta = constOffset.getSExtValue();
          const int64_t baseOff = static_cast<int64_t>(bo.second);
          if (signedDelta < -baseOff) {
            out.fallbackWholeBlocks.push_back(blk);
          } else {
            out.unmaterializedOffsets.emplace_back(
                blk, canonicalBlockOffset(
                         blk, static_cast<size_t>(baseOff + signedDelta)));
          }
        }
        out.fallbackWholeBlocks.append(baseRes.fallbackWholeBlocks.begin(),
                                       baseRes.fallbackWholeBlocks.end());
        out.untracked |= baseRes.untracked;
        return out;
      }
    }

    // Constant expressions or instructions not mapped in ConsGraph (e.g.
    // ExtractValue or uncanonicalized non-GEP expressions).
    out.untracked = true;
    return out;
  }

  template <typename PT>
  void recordResolvedPointer(const ResolvedPointer &resolved, Summary &summary,
                             bool isMod, bool isRef,
                             bool wholeBlockAccess) const {
    if (!isMod && !isRef) {
      return;
    }
    if (resolved.hasUniversal || resolved.untracked) {
      if (isMod)
        summary.modUniversal = true;
      if (isRef)
        summary.refUniversal = true;
    }

    auto markObject = [&](NodeID objId, const ObjTy *obj) {
      if (isMod)
        summary.addModObj(objId);
      if (isRef)
        summary.addRefObj(objId);

      if constexpr (HasMemBlockMethod<ObjTy>::value) {
        if (wholeBlockAccess && obj) {
          if (const MemBlock<ctx> *blk = obj->getMemBlock()) {
            if (blk->isAggregateBlock()) {
              if (isMod)
                summary.addModWholeBlock(blk);
              if (isRef)
                summary.addRefWholeBlock(blk);
              blk->forEachInstantiatedObject([&](const ObjTy *fieldObj) {
                if (!fieldObj)
                  return;
                if (auto *on = fieldObj->getObjNodeOrNull()) {
                  if (isMod)
                    summary.addModObj(on->getNodeID());
                  if (isRef)
                    summary.addRefObj(on->getNodeID());
                }
              });
            }
          }
        }
      }
    };

    for (size_t i = 0; i < resolved.objNodeIds.size(); ++i) {
      markObject(resolved.objNodeIds[i], resolved.objects[i]);
    }
    for (const auto &bo : resolved.unmaterializedOffsets) {
      if (wholeBlockAccess) {
        if (isMod)
          summary.addModWholeBlock(bo.first);
        if (isRef)
          summary.addRefWholeBlock(bo.first);
      } else {
        if (isMod)
          summary.addModBlockOffset(bo.first, bo.second);
        if (isRef)
          summary.addRefBlockOffset(bo.first, bo.second);
      }
    }
    for (const void *blk : resolved.fallbackWholeBlocks) {
      if (isMod)
        summary.addModWholeBlock(blk);
      if (isRef)
        summary.addRefWholeBlock(blk);
    }
  }

  void recordPointerAccess(const ctx *ptrCtx, const llvm::Value *ptrVal,
                           Summary &summary, bool isMod, bool isRef,
                           bool wholeBlockAccess = false) const {
    if (!ptrVal || !ptrVal->getType()->isPointerTy()) {
      return;
    }
    ResolvedPointer resolved = resolvePointer(ptrCtx, ptrVal);
    recordResolvedPointer<typename Solver::PtsTy>(resolved, summary, isMod,
                                                  isRef, wholeBlockAccess);
  }

  void recordReachableMemoryAccess(const ctx *ptrCtx, const llvm::Value *ptrVal,
                                   Summary &summary, bool isMod,
                                   bool isRef) const {
    if (!ptrVal || !ptrVal->getType()->isPointerTy() || (!isMod && !isRef)) {
      return;
    }
    const ConsGraphTy *cg = solver->getConsGraph();
    if (!cg) {
      if (isMod)
        summary.modUniversal = true;
      if (isRef)
        summary.refUniversal = true;
      return;
    }

    ResolvedPointer root = resolvePointer(ptrCtx, ptrVal);
    recordResolvedPointer<typename Solver::PtsTy>(root, summary, isMod, isRef,
                                                  /*wholeBlockAccess=*/true);

    std::queue<NodeID> worklist;
    llvm::DenseSet<NodeID> visited;
    auto enqueueObjNode = [&](NodeID id) {
      if (visited.insert(id).second) {
        worklist.push(id);
      }
    };

    for (size_t i = 0; i < root.objNodeIds.size(); ++i) {
      enqueueObjNode(root.objNodeIds[i]);
      if constexpr (HasMemBlockMethod<ObjTy>::value) {
        if (const auto *blk = root.objects[i]->getMemBlock()) {
          blk->forEachInstantiatedObject([&](const ObjTy *fieldObj) {
            if (fieldObj) {
              if (auto *on = fieldObj->getObjNodeOrNull()) {
                enqueueObjNode(on->getNodeID());
              }
            }
          });
        }
      }
    }

    while (!worklist.empty()) {
      const NodeID curId = worklist.front();
      worklist.pop();
      if (PTSTrait<typename Solver::PtsTy>::isEmpty(curId)) {
        continue;
      }
      for (auto it = PTSTrait<typename Solver::PtsTy>::begin(curId),
                ie = PTSTrait<typename Solver::PtsTy>::end(curId);
           it != ie; ++it) {
        const NodeID nextId = *it;
        const auto *objNode = llvm::dyn_cast<ObjNodeTy>(cg->getNode(nextId));
        if (!objNode) {
          continue;
        }
        const ObjTy *obj = objNode->getObject();
        if (obj->isNullObj()) {
          continue;
        }
        if (obj->isUniversalObj()) {
          if (isMod)
            summary.modUniversal = true;
          if (isRef)
            summary.refUniversal = true;
          continue;
        }
        if (isMod)
          summary.addModObj(nextId);
        if (isRef)
          summary.addRefObj(nextId);

        if constexpr (HasMemBlockMethod<ObjTy>::value) {
          if (const auto *blk = obj->getMemBlock()) {
            if (blk->isAggregateBlock()) {
              if (isMod)
                summary.addModWholeBlock(blk);
              if (isRef)
                summary.addRefWholeBlock(blk);
              blk->forEachInstantiatedObject([&](const ObjTy *fieldObj) {
                if (fieldObj) {
                  if (auto *on = fieldObj->getObjNodeOrNull()) {
                    if (isMod)
                      summary.addModObj(on->getNodeID());
                    if (isRef)
                      summary.addRefObj(on->getNodeID());
                    enqueueObjNode(on->getNodeID());
                  }
                }
              });
            }
          }
        }
        enqueueObjNode(nextId);
      }
    }
  }

  bool isWholeBlockTransferLength(const llvm::Value *ptrVal,
                                  const llvm::Value *lenVal) const {
    const auto *constLen = llvm::dyn_cast_or_null<llvm::ConstantInt>(lenVal);
    if (!constLen) {
      return true;
    }
    if (constLen->isZero()) {
      return false;
    }
    const llvm::Module *mod = solver ? solver->getLLVMModule() : nullptr;
    if (!mod || !ptrVal) {
      return true;
    }
    const llvm::Value *stripped = ptrVal->stripPointerCasts();
    auto *ptrTy = llvm::dyn_cast<llvm::PointerType>(stripped->getType());
    if (!ptrTy || ptrTy->isOpaque()) {
      return true;
    }
    llvm::Type *elemTy = ptrTy->getNonOpaquePointerElementType();
    if (!elemTy || !elemTy->isSized() || !elemTy->isSingleValueType()) {
      return true;
    }
    const llvm::DataLayout &DL = mod->getDataLayout();
    const llvm::TypeSize storeSize = DL.getTypeStoreSize(elemTy);
    if (storeSize.isScalable()) {
      return true;
    }
    return constLen->getZExtValue() > storeSize.getFixedSize();
  }

  static bool isLengthDefinitelyZero(const llvm::Value *lenVal) {
    const auto *constLen = llvm::dyn_cast_or_null<llvm::ConstantInt>(lenVal);
    return constLen && constLen->isZero();
  }

  static bool isBenignAnnotationIntrinsic(llvm::Intrinsic::ID id) {
    switch (id) {
    case llvm::Intrinsic::dbg_declare:
    case llvm::Intrinsic::dbg_value:
    case llvm::Intrinsic::dbg_label:
    case llvm::Intrinsic::dbg_addr:
    case llvm::Intrinsic::lifetime_start:
    case llvm::Intrinsic::lifetime_end:
    case llvm::Intrinsic::invariant_start:
    case llvm::Intrinsic::invariant_end:
    case llvm::Intrinsic::assume:
    case llvm::Intrinsic::expect:
    case llvm::Intrinsic::expect_with_probability:
    case llvm::Intrinsic::donothing:
    case llvm::Intrinsic::is_constant:
    case llvm::Intrinsic::objectsize:
    case llvm::Intrinsic::bswap:
    case llvm::Intrinsic::ctlz:
    case llvm::Intrinsic::cttz:
    case llvm::Intrinsic::ctpop:
    case llvm::Intrinsic::fshl:
    case llvm::Intrinsic::fshr:
    case llvm::Intrinsic::bitreverse:
    case llvm::Intrinsic::sadd_with_overflow:
    case llvm::Intrinsic::uadd_with_overflow:
    case llvm::Intrinsic::ssub_with_overflow:
    case llvm::Intrinsic::usub_with_overflow:
    case llvm::Intrinsic::smul_with_overflow:
    case llvm::Intrinsic::umul_with_overflow:
    case llvm::Intrinsic::stacksave:
    case llvm::Intrinsic::stackrestore:
    case llvm::Intrinsic::eh_typeid_for:
    case llvm::Intrinsic::prefetch:
    case llvm::Intrinsic::var_annotation:
    case llvm::Intrinsic::ptr_annotation:
    case llvm::Intrinsic::annotation:
      return true;
    default:
      return false;
    }
  }

  static bool isWellKnownNoEffectLibCall(llvm::StringRef name) {
    return name == "abort" || name == "exit" || name == "_exit" ||
           name == "__assert_fail" || name == "rand" || name == "srand" ||
           name == "random" || name == "srandom" || name == "getpid" ||
           name == "getuid" || name == "geteuid" || name == "getgid" ||
           name == "getegid" || name == "clock" || name == "difftime" ||
           name == "putchar" || name == "getchar";
  }

  static bool isWellKnownAllocatorLibCall(llvm::StringRef name) {
    return name == "malloc" || name == "calloc" || name == "realloc" ||
           name == "valloc" || name == "memalign" || name == "aligned_alloc" ||
           name == "xmalloc" || name == "xcalloc" || name == "xrealloc" ||
           name == "_Znwm" || name == "_Znwj" || name == "_Znam" ||
           name == "_Znaj";
  }

  bool tryEvaluateBuiltinLibCall(const ctx *callerCtx,
                                 const llvm::CallBase *CB,
                                 const llvm::Function *callee,
                                 Summary &callSummary, bool readOnlyCall) const {
    if (!callee || !callee->hasName()) {
      return false;
    }
    const llvm::StringRef name = stripNumericSuffix(callee->getName());
    if (isWellKnownNoEffectLibCall(name)) {
      return true;
    }
    if (isWellKnownAllocatorLibCall(name)) {
      if ((name == "realloc" || name == "xrealloc") && CB->arg_size() >= 1) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      if (!readOnlyCall && CB->getType()->isPointerTy()) {
        recordPointerAccess(callerCtx, CB, callSummary, /*isMod=*/true,
                            /*isRef=*/false, /*wholeBlockAccess=*/true);
      }
      return true;
    }
    if ((name == "free" || name == "_ZdlPv" || name == "_ZdaPv") &&
        CB->arg_size() >= 1) {
      recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                          /*isMod=*/false, /*isRef=*/true,
                          /*wholeBlockAccess=*/true);
      return true;
    }
    if (name == "strlen" || name == "atoi" || name == "atol" ||
        name == "atof" || name == "puts" || name == "getenv" ||
        name == "system" || name == "strdup") {
      if (CB->arg_size() >= 1) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      if (name == "strdup" && !readOnlyCall && CB->getType()->isPointerTy()) {
        recordPointerAccess(callerCtx, CB, callSummary, /*isMod=*/true,
                            /*isRef=*/false, /*wholeBlockAccess=*/true);
      }
      return true;
    }
    if (name == "strcmp" || name == "strncmp" || name == "memcmp" ||
        name == "fputs") {
      if (CB->arg_size() >= 1) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      if (CB->arg_size() >= 2) {
        recordPointerAccess(callerCtx, CB->getArgOperand(1), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      return true;
    }
    if ((name == "strchr" || name == "strrchr" || name == "memchr") &&
        CB->arg_size() >= 1) {
      recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                          /*isMod=*/false, /*isRef=*/true,
                          /*wholeBlockAccess=*/true);
      return true;
    }
    if ((name == "memcpy" || name == "memmove" || name == "strcpy" ||
         name == "strncpy" || name == "strcat" || name == "strncat") &&
        CB->arg_size() >= 2) {
      if (!readOnlyCall) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      }
      recordPointerAccess(callerCtx, CB->getArgOperand(1), callSummary,
                          /*isMod=*/false, /*isRef=*/true,
                          /*wholeBlockAccess=*/true);
      return true;
    }
    if (name == "memset" && CB->arg_size() >= 1) {
      if (!readOnlyCall) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      }
      return true;
    }
    if (name == "printf" || name == "fprintf" || name == "sprintf" ||
        name == "snprintf") {
      const unsigned startIdx =
          (name == "fprintf" || name == "sprintf") ? 1u
          : (name == "snprintf" ? 2u : 0u);
      if ((name == "sprintf" || name == "snprintf") && !readOnlyCall &&
          CB->arg_size() >= 1) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      } else if (name == "fprintf" && CB->arg_size() >= 1) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      for (unsigned i = startIdx; i < CB->arg_size(); ++i) {
        recordPointerAccess(callerCtx, CB->getArgOperand(i), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      return true;
    }
    if (name == "pthread_create") {
      if (!readOnlyCall && CB->arg_size() >= 1) {
        recordPointerAccess(callerCtx, CB->getArgOperand(0), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      }
      if (CB->arg_size() >= 2) {
        recordPointerAccess(callerCtx, CB->getArgOperand(1), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      return true;
    }
    return false;
  }

  void applyUnknownCallModRef(const ctx *callerCtx, const llvm::CallBase *CB,
                              Summary &callSummary, bool readOnlyCall,
                              bool writeOnlyCall) const {
    if (!CB || CB->doesNotAccessMemory()) {
      return;
    }
    for (unsigned i = 0; i < CB->arg_size(); ++i) {
      const llvm::Value *arg = CB->getArgOperand(i);
      if (!arg || !arg->getType()->isPointerTy()) {
        continue;
      }
      if (CB->paramHasAttr(i, llvm::Attribute::ReadNone)) {
        continue;
      }
      const bool argCanMod =
          !readOnlyCall && !CB->paramHasAttr(i, llvm::Attribute::ReadOnly);
      const bool argCanRef =
          !writeOnlyCall && !CB->paramHasAttr(i, llvm::Attribute::WriteOnly);
      if (argCanMod || argCanRef) {
        recordReachableMemoryAccess(callerCtx, arg, callSummary, argCanMod,
                                    argCanRef);
      }
    }
    if (CB->getType()->isPointerTy()) {
      if (!readOnlyCall || !writeOnlyCall) {
        recordPointerAccess(callerCtx, CB, callSummary, !readOnlyCall,
                            !writeOnlyCall, /*wholeBlockAccess=*/true);
      }
    }

    const llvm::Function *callee = CB->getCalledFunction();
    const bool argMemOnly =
        CB->onlyAccessesArgMemory() ||
        (callee && callee->onlyAccessesArgMemory());
    if (conservativeUnknownCalls && !argMemOnly) {
      if (!readOnlyCall)
        callSummary.modUniversal = true;
      if (!writeOnlyCall)
        callSummary.refUniversal = true;
    }
  }

  void evaluateIntrinsicCall(const ctx *callerCtx, const llvm::IntrinsicInst *II,
                             Summary &callSummary) const {
    if (!II || isBenignAnnotationIntrinsic(II->getIntrinsicID()) ||
        II->doesNotAccessMemory()) {
      return;
    }
    switch (II->getIntrinsicID()) {
    case llvm::Intrinsic::vastart:
    case llvm::Intrinsic::vaend:
      if (II->arg_size() >= 1) {
        recordPointerAccess(callerCtx, II->getArgOperand(0), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      }
      return;
    case llvm::Intrinsic::vacopy:
      if (II->arg_size() >= 1) {
        recordPointerAccess(callerCtx, II->getArgOperand(0), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      }
      if (II->arg_size() >= 2) {
        recordPointerAccess(callerCtx, II->getArgOperand(1), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      return;
    case llvm::Intrinsic::masked_load:
    case llvm::Intrinsic::masked_gather:
      if (II->arg_size() >= 1) {
        recordPointerAccess(callerCtx, II->getArgOperand(0), callSummary,
                            /*isMod=*/false, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      }
      return;
    case llvm::Intrinsic::masked_store:
    case llvm::Intrinsic::masked_scatter:
      if (II->arg_size() >= 2) {
        recordPointerAccess(callerCtx, II->getArgOperand(1), callSummary,
                            /*isMod=*/true, /*isRef=*/false,
                            /*wholeBlockAccess=*/true);
      }
      return;
    default:
      applyUnknownCallModRef(
          callerCtx, II, callSummary, II->onlyReadsMemory(),
          II->hasFnAttr(llvm::Attribute::WriteOnly));
      return;
    }
  }

  void evaluateExternalCall(const ctx *callerCtx, const llvm::CallBase *CB,
                            const llvm::Function *callee,
                            Summary &callSummary) const {
    if (!CB || CB->doesNotAccessMemory() ||
        (callee && callee->doesNotAccessMemory())) {
      return;
    }
    const bool readOnlyCall =
        CB->onlyReadsMemory() || (callee && callee->onlyReadsMemory());
    const bool writeOnlyCall =
        CB->hasFnAttr(llvm::Attribute::WriteOnly) ||
        (callee && callee->hasFnAttribute(llvm::Attribute::WriteOnly));

    if (callee && specMgr) {
      if (const lotus::FunctionSpec *rawSpec = lookupRawSpec(callee)) {
        if ((rawSpec->isIgnored || rawSpec->isExit) &&
            rawSpec->modref.empty()) {
          return;
        }
        if (!rawSpec->modref.empty()) {
          for (const auto &mr : rawSpec->modref) {
            const bool isMod =
                !readOnlyCall && mr.op == lotus::SpecOpKind::Mod;
            const bool isRef =
                !writeOnlyCall && mr.op == lotus::SpecOpKind::Ref;
            if (!isMod && !isRef) {
              continue;
            }
            const bool reachable =
                mr.qualifier == lotus::QualifierKind::Region;
            auto applyToArg = [&](unsigned idx) {
              if (idx >= CB->arg_size())
                return;
              if (CB->paramHasAttr(idx, llvm::Attribute::ReadNone))
                return;
              const bool effMod =
                  isMod && !CB->paramHasAttr(idx, llvm::Attribute::ReadOnly);
              const bool effRef =
                  isRef && !CB->paramHasAttr(idx, llvm::Attribute::WriteOnly);
              const llvm::Value *arg = CB->getArgOperand(idx);
              if (reachable) {
                recordReachableMemoryAccess(callerCtx, arg, callSummary,
                                            effMod, effRef);
              } else {
                recordPointerAccess(callerCtx, arg, callSummary, effMod,
                                    effRef, /*wholeBlockAccess=*/true);
              }
            };

            switch (mr.target.kind) {
            case lotus::SelectorKind::Arg:
              if (mr.target.index >= 0) {
                applyToArg(static_cast<unsigned>(mr.target.index));
              }
              break;
            case lotus::SelectorKind::AfterArg:
              if (mr.target.index >= 0) {
                for (unsigned idx = static_cast<unsigned>(mr.target.index);
                     idx < CB->arg_size(); ++idx) {
                  applyToArg(idx);
                }
              }
              break;
            case lotus::SelectorKind::Ret:
              if (CB->getType()->isPointerTy()) {
                if (reachable) {
                  recordReachableMemoryAccess(callerCtx, CB, callSummary,
                                              isMod, isRef);
                } else {
                  recordPointerAccess(callerCtx, CB, callSummary, isMod,
                                      isRef, /*wholeBlockAccess=*/true);
                }
              }
              break;
            case lotus::SelectorKind::Static:
              if (isMod)
                callSummary.modUniversal = true;
              if (isRef)
                callSummary.refUniversal = true;
              break;
            case lotus::SelectorKind::Null:
              break;
            }
          }
          if (callee->getName() == "pthread_create") {
            // CtxModule redirects pthread_create to the thread start routine;
            // keep modref.spec's Arg0/Arg1 effects covered explicitly.
          }
          return;
        }
      }

      if (specMgr->isNoEffect(callee) || specMgr->isExitFunction(callee)) {
        return;
      }

      const lotus::alias::ModRefInfo mr = specMgr->getModRefInfo(callee);
      const bool hasSpecModRef = !mr.modifiedArgs.empty() ||
                                 !mr.referencedArgs.empty() ||
                                 mr.modifiesReturn || mr.referencesReturn;
      if (hasSpecModRef) {
        if (!readOnlyCall) {
          for (int idx : mr.modifiedArgs) {
            if (idx >= 0 && static_cast<unsigned>(idx) < CB->arg_size() &&
                !CB->paramHasAttr(static_cast<unsigned>(idx),
                                  llvm::Attribute::ReadNone) &&
                !CB->paramHasAttr(static_cast<unsigned>(idx),
                                  llvm::Attribute::ReadOnly)) {
              recordPointerAccess(
                  callerCtx, CB->getArgOperand(static_cast<unsigned>(idx)),
                  callSummary, /*isMod=*/true, /*isRef=*/false,
                  /*wholeBlockAccess=*/true);
            }
          }
          if (mr.modifiesReturn && CB->getType()->isPointerTy()) {
            recordPointerAccess(callerCtx, CB, callSummary, /*isMod=*/true,
                                /*isRef=*/false, /*wholeBlockAccess=*/true);
          }
        }
        if (!writeOnlyCall) {
          for (int idx : mr.referencedArgs) {
            if (idx >= 0 && static_cast<unsigned>(idx) < CB->arg_size() &&
                !CB->paramHasAttr(static_cast<unsigned>(idx),
                                  llvm::Attribute::ReadNone) &&
                !CB->paramHasAttr(static_cast<unsigned>(idx),
                                  llvm::Attribute::WriteOnly)) {
              recordPointerAccess(
                  callerCtx, CB->getArgOperand(static_cast<unsigned>(idx)),
                  callSummary, /*isMod=*/false, /*isRef=*/true,
                  /*wholeBlockAccess=*/true);
            }
          }
          if (mr.referencesReturn && CB->getType()->isPointerTy()) {
            recordPointerAccess(callerCtx, CB, callSummary, /*isMod=*/false,
                                /*isRef=*/true, /*wholeBlockAccess=*/true);
          }
        }
        return;
      }
    }

    if (tryEvaluateBuiltinLibCall(callerCtx, CB, callee, callSummary,
                                  readOnlyCall)) {
      return;
    }

    applyUnknownCallModRef(callerCtx, CB, callSummary, readOnlyCall,
                           writeOnlyCall);
  }

  void analyzeLocalFunction(const CallNodeTy *cgNode) {
    if (!cgNode || cgNode->isIndirectCall()) {
      return;
    }
    const CtxFunction<ctx> *ctxFun = cgNode->getTargetFun();
    if (!ctxFun || ctxFun->isExtFunction()) {
      return;
    }
    const llvm::Function *F = ctxFun->getFunction();
    if (!F || F->isDeclaration() || F->isIntrinsic()) {
      return;
    }

    const ctx *callerCtx = ctxFun->getContext();
    funcContexts[F].push_back(callerCtx);
    Summary &localSummary = ctxFuncSummaries[{callerCtx, F}];

    // Pre-index outgoing CallEdges by call Instruction* for fast lookup.
    llvm::DenseMap<const llvm::Instruction *,
                   llvm::SmallVector<const CallNodeTy *, 4>>
        callEdgesByInst;
    for (auto it = cgNode->edge_begin(), ie = cgNode->edge_end(); it != ie;
         ++it) {
      callEdgesByInst[(*it).first.getCallInstruction()].push_back((*it).second);
    }

    for (const llvm::Instruction &I : llvm::instructions(*F)) {
      if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        recordPointerAccess(callerCtx, LI->getPointerOperand(), localSummary,
                            /*isMod=*/false, /*isRef=*/true);
      } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        recordPointerAccess(callerCtx, SI->getPointerOperand(), localSummary,
                            /*isMod=*/true, /*isRef=*/false);
      } else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
        recordPointerAccess(callerCtx, CX->getPointerOperand(), localSummary,
                            /*isMod=*/true, /*isRef=*/true);
      } else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
        recordPointerAccess(callerCtx, RMW->getPointerOperand(), localSummary,
                            /*isMod=*/true, /*isRef=*/true);
      } else if (const auto *VA = llvm::dyn_cast<llvm::VAArgInst>(&I)) {
        recordPointerAccess(callerCtx, VA->getPointerOperand(), localSummary,
                            /*isMod=*/true, /*isRef=*/true,
                            /*wholeBlockAccess=*/true);
      } else if (const auto *MTI = llvm::dyn_cast<llvm::MemTransferInst>(&I)) {
        Summary &callSummary = ctxCallSummaries[{callerCtx, MTI}];
        if (!isLengthDefinitelyZero(MTI->getLength())) {
          const bool wholeDst =
              isWholeBlockTransferLength(MTI->getRawDest(), MTI->getLength());
          const bool wholeSrc =
              isWholeBlockTransferLength(MTI->getRawSource(), MTI->getLength());
          recordPointerAccess(callerCtx, MTI->getRawDest(), callSummary,
                              /*isMod=*/true, /*isRef=*/false, wholeDst);
          recordPointerAccess(callerCtx, MTI->getRawSource(), callSummary,
                              /*isMod=*/false, /*isRef=*/true, wholeSrc);
        }
        localSummary.merge(callSummary);
      } else if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        Summary &callSummary = ctxCallSummaries[{callerCtx, MSI}];
        if (!isLengthDefinitelyZero(MSI->getLength())) {
          const bool wholeDst =
              isWholeBlockTransferLength(MSI->getRawDest(), MSI->getLength());
          recordPointerAccess(callerCtx, MSI->getRawDest(), callSummary,
                              /*isMod=*/true, /*isRef=*/false, wholeDst);
        }
        localSummary.merge(callSummary);
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        Summary &callSummary = ctxCallSummaries[{callerCtx, CB}];
        if (CB->isInlineAsm()) {
          if (!CB->doesNotAccessMemory()) {
            applyUnknownCallModRef(
                callerCtx, CB, callSummary, CB->onlyReadsMemory(),
                CB->hasFnAttr(llvm::Attribute::WriteOnly));
          }
          localSummary.merge(callSummary);
          continue;
        }
        if (const auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(CB)) {
          evaluateIntrinsicCall(callerCtx, II, callSummary);
          localSummary.merge(callSummary);
          continue;
        }

        // If CtxModule intercepted pthread_create, still record Arg0/Arg1.
        if (const llvm::Function *directCallee =
                aser::CallSite(CB).getCalledFunction()) {
          if (directCallee->getName() == "pthread_create") {
            evaluateExternalCall(callerCtx, CB, directCallee, callSummary);
          }
        }

        auto edgeIt = callEdgesByInst.find(CB);
        if (edgeIt == callEdgesByInst.end() || edgeIt->second.empty()) {
          if (const llvm::Function *directCallee =
                  aser::CallSite(CB).getCalledFunction()) {
            if (directCallee->isDeclaration()) {
              evaluateExternalCall(callerCtx, CB, directCallee, callSummary);
            } else {
              applyUnknownCallModRef(
                  callerCtx, CB, callSummary, CB->onlyReadsMemory(),
                  CB->hasFnAttr(llvm::Attribute::WriteOnly));
            }
          } else {
            applyUnknownCallModRef(
                callerCtx, CB, callSummary, CB->onlyReadsMemory(),
                CB->hasFnAttr(llvm::Attribute::WriteOnly));
          }
        } else {
          for (const CallNodeTy *calleeNode : edgeIt->second) {
            if (!calleeNode) {
              continue;
            }
            if (calleeNode->isIndirectCall()) {
              const InDirectCallSite<ctx> *indCS = calleeNode->getTargetFunPtr();
              const ResolvedPointer fnPtrRes =
                  resolvePointer(callerCtx, indCS->getValue());
              const bool hasNoTargets =
                  indCS->getResolvedNode().empty() && !fnPtrRes.hasNullOnly;
              if (hasNoTargets || fnPtrRes.hasUniversal || fnPtrRes.untracked) {
                applyUnknownCallModRef(
                    callerCtx, CB, callSummary, CB->onlyReadsMemory(),
                    CB->hasFnAttr(llvm::Attribute::WriteOnly));
              }
            } else {
              const CtxFunction<ctx> *calleeCtxFun = calleeNode->getTargetFun();
              if (calleeCtxFun && calleeCtxFun->isExtFunction()) {
                evaluateExternalCall(callerCtx, CB, calleeCtxFun->getFunction(),
                                     callSummary);
              }
            }
          }
        }
        localSummary.merge(callSummary);
      }
    }
  }

  void propagateInterprocedural() {
    const CallGraphTy *cg = solver->getCallGraph();
    if (!cg || cg->getNodeNum() == 0) {
      return;
    }

    auto propagateScc = [&](const std::vector<const CallNodeTy *> &scc) {
      bool changed = true;
      while (changed) {
        changed = false;
        for (const CallNodeTy *callerNode : scc) {
          if (!callerNode || callerNode->isIndirectCall()) {
            continue;
          }
          const CtxFunction<ctx> *callerFun = callerNode->getTargetFun();
          if (!callerFun || callerFun->isExtFunction()) {
            continue;
          }
          Summary &callerSummary =
              ctxFuncSummaries[{callerFun->getContext(),
                                callerFun->getFunction()}];
          for (auto it = callerNode->edge_begin(), ie = callerNode->edge_end();
               it != ie; ++it) {
            const CallNodeTy *calleeNode = (*it).second;
            if (!calleeNode || calleeNode->isIndirectCall()) {
              continue;
            }
            const CtxFunction<ctx> *calleeFun = calleeNode->getTargetFun();
            if (!calleeFun || calleeFun->isExtFunction() ||
                calleeNode == callerNode) {
              continue;
            }
            auto calleeIt = ctxFuncSummaries.find(
                {calleeFun->getContext(), calleeFun->getFunction()});
            if (calleeIt != ctxFuncSummaries.end()) {
              changed |= callerSummary.merge(calleeIt->second);
            }
          }
        }
      }
    };

    llvm::SmallPtrSet<const CallNodeTy *, 32> visited;
    for (auto sccIt = llvm::scc_begin<const CallGraphTy>(*cg),
              sccEnd = llvm::scc_end<const CallGraphTy>(*cg);
         sccIt != sccEnd; ++sccIt) {
      const std::vector<const CallNodeTy *> &scc = *sccIt;
      for (const CallNodeTy *node : scc) {
        visited.insert(node);
      }
      propagateScc(scc);
    }

    // Defensive fixpoint for any disconnected components if present.
    std::vector<const CallNodeTy *> unvisited;
    for (const CallNodeTy *node : *cg) {
      if (!visited.count(node)) {
        unvisited.push_back(node);
      }
    }
    if (!unvisited.empty()) {
      propagateScc(unvisited);
    }
  }

  void finalizeCallSiteAndAggregatedSummaries() {
    const CallGraphTy *cg = solver->getCallGraph();
    if (!cg) {
      return;
    }

    for (const CallNodeTy *callerNode : *cg) {
      if (!callerNode || callerNode->isIndirectCall()) {
        continue;
      }
      const CtxFunction<ctx> *callerFun = callerNode->getTargetFun();
      if (!callerFun || callerFun->isExtFunction()) {
        continue;
      }
      const ctx *callerCtx = callerFun->getContext();
      for (auto it = callerNode->edge_begin(), ie = callerNode->edge_end();
           it != ie; ++it) {
        const llvm::Instruction *csInst = (*it).first.getCallInstruction();
        const CallNodeTy *calleeNode = (*it).second;
        if (!csInst || !calleeNode || calleeNode->isIndirectCall()) {
          continue;
        }
        const CtxFunction<ctx> *calleeFun = calleeNode->getTargetFun();
        if (!calleeFun || calleeFun->isExtFunction()) {
          continue;
        }
        auto calleeIt = ctxFuncSummaries.find(
            {calleeFun->getContext(), calleeFun->getFunction()});
        if (calleeIt != ctxFuncSummaries.end()) {
          ctxCallSummaries[{callerCtx, csInst}].merge(calleeIt->second);
        }
      }
    }

    for (const auto &kv : ctxFuncSummaries) {
      funcSummaries[kv.first.second].merge(kv.second);
    }
    for (const auto &kv : ctxCallSummaries) {
      callSummaries[kv.first.second].merge(kv.second);
    }
  }

  bool summaryTouchesResolvedPointer(const Summary &summary,
                                     const ResolvedPointer &ptr,
                                     bool checkMod) const {
    if (checkMod ? summary.modUniversal : summary.refUniversal) {
      return !ptr.hasNullOnly || ptr.hasUniversal || ptr.untracked;
    }
    if (ptr.hasUniversal || ptr.untracked) {
      return checkMod ? summary.hasMod() : summary.hasRef();
    }

    const llvm::SparseBitVector<> &objSet =
        checkMod ? summary.modObjs : summary.refObjs;
    const auto &wholeBlocks =
        checkMod ? summary.modWholeBlocks : summary.refWholeBlocks;
    const auto &blockOffsets =
        checkMod ? summary.modBlockOffsets : summary.refBlockOffsets;

    for (size_t i = 0; i < ptr.objNodeIds.size(); ++i) {
      const NodeID id = ptr.objNodeIds[i];
      if (objSet.test(id)) {
        return true;
      }
      if constexpr (HasMemBlockMethod<ObjTy>::value) {
        if (const ObjTy *obj = ptr.objects[i]) {
          if (const MemBlock<ctx> *blk = obj->getMemBlock()) {
            if (wholeBlocks.count(blk)) {
              return true;
            }
            if (!blockOffsets.empty()) {
              const size_t canOff =
                  canonicalBlockOffset(blk, obj->getPhysicalOffset());
              if (blockOffsets.count({blk, canOff})) {
                return true;
              }
            }
          }
        }
      }
    }

    if constexpr (HasMemBlockMethod<ObjTy>::value) {
      for (const auto &bo : ptr.unmaterializedOffsets) {
        if (wholeBlocks.count(bo.first) || blockOffsets.count(bo)) {
          return true;
        }
        const auto *blk = static_cast<const MemBlock<ctx> *>(bo.first);
        if (const ObjTy *fieldObj = blk->getExistingObjectAt(bo.second)) {
          if (auto *on = fieldObj->getObjNodeOrNull()) {
            if (objSet.test(on->getNodeID())) {
              return true;
            }
          }
        }
      }
      for (const void *blkVoid : ptr.fallbackWholeBlocks) {
        if (wholeBlocks.count(blkVoid)) {
          return true;
        }
        const auto *blk = static_cast<const MemBlock<ctx> *>(blkVoid);
        bool matched = false;
        blk->forEachInstantiatedObject([&](const ObjTy *fieldObj) {
          if (matched || !fieldObj)
            return;
          if (auto *on = fieldObj->getObjNodeOrNull()) {
            if (objSet.test(on->getNodeID())) {
              matched = true;
            }
          }
        });
        if (matched) {
          return true;
        }
        for (const auto &bo : blockOffsets) {
          if (bo.first == blkVoid) {
            return true;
          }
        }
      }
    }
    return false;
  }

  ModRefResult querySummaryWithResolvedPointer(const Summary &summary,
                                               const ResolvedPointer &ptr) const {
    ModRefResult res = ModRefResult::NoModRef;
    if (summaryTouchesResolvedPointer(summary, ptr, /*checkMod=*/true)) {
      res |= ModRefResult::Mod;
    }
    if (summaryTouchesResolvedPointer(summary, ptr, /*checkMod=*/false)) {
      res |= ModRefResult::Ref;
    }
    return res;
  }

  ModRefResult querySummaryWithValue(const Summary &summary, const ctx *ptrCtx,
                                     const llvm::Value *ptrVal) const {
    if (!ptrVal || !ptrVal->getType()->isPointerTy()) {
      return ModRefResult::NoModRef;
    }
    const ResolvedPointer ptr = resolvePointer(ptrCtx, ptrVal);
    return querySummaryWithResolvedPointer(summary, ptr);
  }

  llvm::SmallVector<const ctx *, 4>
  collectContextsForValue(const llvm::Value *ptrVal) const {
    llvm::SmallVector<const ctx *, 4> result;
    if (!ptrVal) {
      return result;
    }
    if (llvm::isa<llvm::GlobalValue>(ptrVal)) {
      result.push_back(CT::getGlobalCtx());
      return result;
    }
    const llvm::Function *owner = nullptr;
    if (const auto *inst = llvm::dyn_cast<llvm::Instruction>(ptrVal)) {
      owner = inst->getFunction();
    } else if (const auto *arg = llvm::dyn_cast<llvm::Argument>(ptrVal)) {
      owner = arg->getParent();
    }
    if (owner) {
      auto it = funcContexts.find(owner);
      if (it != funcContexts.end()) {
        result.append(it->second.begin(), it->second.end());
      }
    }
    if (result.empty()) {
      result.push_back(CT::getInitialCtx());
      if (CT::getGlobalCtx() != CT::getInitialCtx()) {
        result.push_back(CT::getGlobalCtx());
      }
    }
    return result;
  }

  void extractObjects(const llvm::SparseBitVector<> &ids,
                      std::vector<const ObjTy *> &out) const {
    if (!solver) {
      return;
    }
    const ConsGraphTy *cg = solver->getConsGraph();
    if (!cg) {
      return;
    }
    for (NodeID id : ids) {
      if (const auto *objNode = llvm::dyn_cast<ObjNodeTy>(cg->getNode(id))) {
        const ObjTy *obj = objNode->getObject();
        if (obj && !obj->isSpecialObj()) {
          out.push_back(obj);
        }
      }
    }
  }

  static bool summariesOverlap(const ConsGraphTy *cg, const Summary &lhs,
                               bool lhsMod, const Summary &rhs, bool rhsMod) {
    const auto &lhsObjs = lhsMod ? lhs.modObjs : lhs.refObjs;
    const auto &rhsObjs = rhsMod ? rhs.modObjs : rhs.refObjs;
    const auto &lhsBlocks = lhsMod ? lhs.modWholeBlocks : lhs.refWholeBlocks;
    const auto &rhsBlocks = rhsMod ? rhs.modWholeBlocks : rhs.refWholeBlocks;
    const auto &lhsOffsets = lhsMod ? lhs.modBlockOffsets : lhs.refBlockOffsets;
    const auto &rhsOffsets = rhsMod ? rhs.modBlockOffsets : rhs.refBlockOffsets;
    const bool lhsUni = lhsMod ? lhs.modUniversal : lhs.refUniversal;
    const bool rhsUni = rhsMod ? rhs.modUniversal : rhs.refUniversal;

    const bool lhsAny = lhsMod ? lhs.hasMod() : lhs.hasRef();
    const bool rhsAny = rhsMod ? rhs.hasMod() : rhs.hasRef();
    if ((lhsUni && rhsAny) || (rhsUni && lhsAny)) {
      return true;
    }
    if (lhsObjs.intersects(rhsObjs)) {
      return true;
    }
    for (const void *blk : lhsBlocks) {
      if (rhsBlocks.count(blk)) {
        return true;
      }
    }
    if constexpr (HasMemBlockMethod<ObjTy>::value) {
      auto objMatchesSummarySide = [&](const llvm::SparseBitVector<> &objs,
                                       const llvm::SmallPtrSet<const void *, 4> &blocks,
                                       const llvm::DenseSet<std::pair<const void *, size_t>> &offsets) {
        if (!cg || (blocks.empty() && offsets.empty())) {
          return false;
        }
        for (NodeID id : objs) {
          if (const auto *objNode = llvm::dyn_cast<ObjNodeTy>(cg->getNode(id))) {
            if (const ObjTy *obj = objNode->getObject()) {
              if (const MemBlock<ctx> *blk = obj->getMemBlock()) {
                if (blocks.count(blk)) {
                  return true;
                }
                if (!offsets.empty()) {
                  const size_t canOff =
                      canonicalBlockOffset(blk, obj->getPhysicalOffset());
                  if (offsets.count({blk, canOff})) {
                    return true;
                  }
                }
              }
            }
          }
        }
        return false;
      };
      if (objMatchesSummarySide(lhsObjs, rhsBlocks, rhsOffsets) ||
          objMatchesSummarySide(rhsObjs, lhsBlocks, lhsOffsets)) {
        return true;
      }
    }
    for (const auto &bo : lhsOffsets) {
      if (rhsOffsets.count(bo) || rhsBlocks.count(bo.first)) {
        return true;
      }
    }
    for (const auto &bo : rhsOffsets) {
      if (lhsBlocks.count(bo.first)) {
        return true;
      }
    }
    return false;
  }

public:
  ModRefAnalysis() = default;

  explicit ModRefAnalysis(
      const Solver &solvedPTA,
      const lotus::alias::AliasSpecManager *externalSpecMgr = nullptr,
      bool conservativeUnknown = true) {
    analyze(solvedPTA, externalSpecMgr, conservativeUnknown);
  }

  void analyze(const Solver &solvedPTA,
               const lotus::alias::AliasSpecManager *externalSpecMgr = nullptr,
               bool conservativeUnknown = true) {
    solver = &solvedPTA;
    conservativeUnknownCalls = conservativeUnknown;

    ctxFuncSummaries.clear();
    funcSummaries.clear();
    ctxCallSummaries.clear();
    callSummaries.clear();
    funcContexts.clear();

    const llvm::Module *mod = solver->getLLVMModule();
    if (externalSpecMgr != nullptr) {
      specMgr = externalSpecMgr;
    } else {
      if (!ownedSpecMgr) {
        ownedSpecMgr = std::make_unique<lotus::alias::AliasSpecManager>();
      }
      if (mod) {
        ownedSpecMgr->initialize(*mod);
      }
      specMgr = ownedSpecMgr.get();
    }

    const CallGraphTy *cg = solver->getCallGraph();
    if (!cg) {
      return;
    }

    for (const CallNodeTy *cgNode : *cg) {
      analyzeLocalFunction(cgNode);
    }
    propagateInterprocedural();
    finalizeCallSiteAndAggregatedSummaries();
  }

  bool hasSummary(const llvm::Function *F) const {
    return F != nullptr && funcSummaries.count(F) != 0;
  }

  bool hasSummary(const ctx *C, const llvm::Function *F) const {
    return F != nullptr && ctxFuncSummaries.count({C, F}) != 0;
  }

  bool hasCallSiteSummary(const llvm::Instruction *CS) const {
    return CS != nullptr && callSummaries.count(CS) != 0;
  }

  bool hasCallSiteSummary(const ctx *C, const llvm::Instruction *CS) const {
    return CS != nullptr && ctxCallSummaries.count({C, CS}) != 0;
  }

  const Summary &getFunctionSummary(const llvm::Function *F) const {
    auto it = funcSummaries.find(F);
    return it == funcSummaries.end() ? getEmptySummary() : it->second;
  }

  const Summary &getFunctionSummary(const ctx *C,
                                    const llvm::Function *F) const {
    auto it = ctxFuncSummaries.find({C, F});
    return it == ctxFuncSummaries.end() ? getEmptySummary() : it->second;
  }

  const Summary &getCallSiteSummary(const llvm::Instruction *CS) const {
    auto it = callSummaries.find(CS);
    return it == callSummaries.end() ? getEmptySummary() : it->second;
  }

  const Summary &getCallSiteSummary(const ctx *C,
                                    const llvm::Instruction *CS) const {
    auto it = ctxCallSummaries.find({C, CS});
    return it == ctxCallSummaries.end() ? getEmptySummary() : it->second;
  }

  void getModifiedObjects(const llvm::Function *F,
                          std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasSummary(F))
      return;
    extractObjects(getFunctionSummary(F).modObjs, out);
  }

  void getReferencedObjects(const llvm::Function *F,
                            std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasSummary(F))
      return;
    extractObjects(getFunctionSummary(F).refObjs, out);
  }

  void getModifiedObjects(const ctx *C, const llvm::Function *F,
                          std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasSummary(C, F))
      return;
    extractObjects(getFunctionSummary(C, F).modObjs, out);
  }

  void getReferencedObjects(const ctx *C, const llvm::Function *F,
                            std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasSummary(C, F))
      return;
    extractObjects(getFunctionSummary(C, F).refObjs, out);
  }

  void getCallSiteModifiedObjects(const llvm::Instruction *CS,
                                  std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasCallSiteSummary(CS))
      return;
    extractObjects(getCallSiteSummary(CS).modObjs, out);
  }

  void getCallSiteReferencedObjects(const llvm::Instruction *CS,
                                    std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasCallSiteSummary(CS))
      return;
    extractObjects(getCallSiteSummary(CS).refObjs, out);
  }

  void getCallSiteModifiedObjects(const ctx *C, const llvm::Instruction *CS,
                                  std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasCallSiteSummary(C, CS))
      return;
    extractObjects(getCallSiteSummary(C, CS).modObjs, out);
  }

  void getCallSiteReferencedObjects(const ctx *C, const llvm::Instruction *CS,
                                    std::vector<const ObjTy *> &out) const {
    out.clear();
    if (!hasCallSiteSummary(C, CS))
      return;
    extractObjects(getCallSiteSummary(C, CS).refObjs, out);
  }

  ModRefResult getObjectModRefInfo(const llvm::Function *F,
                                   const ObjTy *obj) const {
    if (!F || !obj) {
      return ModRefResult::NoModRef;
    }
    if (!hasSummary(F)) {
      if (F->doesNotAccessMemory())
        return ModRefResult::NoModRef;
      if (F->onlyReadsMemory())
        return conservativeUnknownCalls ? ModRefResult::Ref
                                        : ModRefResult::NoModRef;
      return conservativeUnknownCalls ? ModRefResult::ModRef
                                      : ModRefResult::NoModRef;
    }
    return getObjectModRefInfoFromSummary(getFunctionSummary(F), obj);
  }

  ModRefResult getObjectModRefInfo(const ctx *C, const llvm::Function *F,
                                   const ObjTy *obj) const {
    if (!F || !obj) {
      return ModRefResult::NoModRef;
    }
    if (!hasSummary(C, F)) {
      return getObjectModRefInfo(F, obj);
    }
    return getObjectModRefInfoFromSummary(getFunctionSummary(C, F), obj);
  }

  bool modifiesObject(const llvm::Function *F, const ObjTy *obj) const {
    return isModSet(getObjectModRefInfo(F, obj));
  }

  bool referencesObject(const llvm::Function *F, const ObjTy *obj) const {
    return isRefSet(getObjectModRefInfo(F, obj));
  }

  ModRefResult getModRefInfo(const ctx *funcCtx, const llvm::Function *F,
                             const ctx *ptrCtx, const llvm::Value *ptr) const {
    if (!F || !ptr || !ptr->getType()->isPointerTy()) {
      return ModRefResult::NoModRef;
    }
    if (!hasSummary(funcCtx, F)) {
      if (F->doesNotAccessMemory())
        return ModRefResult::NoModRef;
      if (F->onlyReadsMemory())
        return conservativeUnknownCalls ? ModRefResult::Ref
                                        : ModRefResult::NoModRef;
      return conservativeUnknownCalls ? ModRefResult::ModRef
                                      : ModRefResult::NoModRef;
    }
    return querySummaryWithValue(getFunctionSummary(funcCtx, F), ptrCtx, ptr);
  }

  ModRefResult getModRefInfo(const llvm::Function *F,
                             const llvm::Value *ptr) const {
    if (!F || !ptr || !ptr->getType()->isPointerTy()) {
      return ModRefResult::NoModRef;
    }
    if (!hasSummary(F)) {
      if (F->doesNotAccessMemory())
        return ModRefResult::NoModRef;
      if (F->onlyReadsMemory())
        return conservativeUnknownCalls ? ModRefResult::Ref
                                        : ModRefResult::NoModRef;
      return conservativeUnknownCalls ? ModRefResult::ModRef
                                      : ModRefResult::NoModRef;
    }
    const Summary &summary = getFunctionSummary(F);
    ModRefResult res = ModRefResult::NoModRef;
    for (const ctx *ptrCtx : collectContextsForValue(ptr)) {
      res |= querySummaryWithValue(summary, ptrCtx, ptr);
    }
    return res;
  }

  ModRefResult getModRefInfo(const ctx *callCtx, const llvm::CallBase *CB,
                             const ctx *ptrCtx, const llvm::Value *ptr) const {
    if (!CB || !ptr || !ptr->getType()->isPointerTy()) {
      return ModRefResult::NoModRef;
    }
    if (!hasCallSiteSummary(callCtx, CB)) {
      if (CB->doesNotAccessMemory())
        return ModRefResult::NoModRef;
      if (CB->onlyReadsMemory())
        return conservativeUnknownCalls ? ModRefResult::Ref
                                        : ModRefResult::NoModRef;
      return conservativeUnknownCalls ? ModRefResult::ModRef
                                      : ModRefResult::NoModRef;
    }
    return querySummaryWithValue(getCallSiteSummary(callCtx, CB), ptrCtx, ptr);
  }

  ModRefResult getModRefInfo(const llvm::CallBase *CB,
                             const llvm::Value *ptr) const {
    if (!CB || !ptr || !ptr->getType()->isPointerTy()) {
      return ModRefResult::NoModRef;
    }
    if (!hasCallSiteSummary(CB)) {
      if (CB->doesNotAccessMemory())
        return ModRefResult::NoModRef;
      if (CB->onlyReadsMemory())
        return conservativeUnknownCalls ? ModRefResult::Ref
                                        : ModRefResult::NoModRef;
      return conservativeUnknownCalls ? ModRefResult::ModRef
                                      : ModRefResult::NoModRef;
    }
    const Summary &summary = getCallSiteSummary(CB);
    ModRefResult res = ModRefResult::NoModRef;
    for (const ctx *ptrCtx : collectContextsForValue(ptr)) {
      res |= querySummaryWithValue(summary, ptrCtx, ptr);
    }
    return res;
  }

  /// LLVM-style call vs call ModRef: returns how CS1 accesses locations
  /// read or written by CS2 (Mod = CS1 writes something CS2 reads/writes;
  /// Ref = CS1 reads something CS2 writes).
  ModRefResult getModRefInfo(const llvm::CallBase *CS1,
                             const llvm::CallBase *CS2) const {
    if (!CS1 || !CS2 || CS1->doesNotAccessMemory() ||
        CS2->doesNotAccessMemory()) {
      return ModRefResult::NoModRef;
    }
    if (!hasCallSiteSummary(CS1) || !hasCallSiteSummary(CS2)) {
      ModRefResult res = ModRefResult::NoModRef;
      if (!CS1->onlyReadsMemory() && conservativeUnknownCalls)
        res |= ModRefResult::Mod;
      if (!CS2->onlyReadsMemory() && conservativeUnknownCalls)
        res |= ModRefResult::Ref;
      return res;
    }
    const ConsGraphTy *cg = solver ? solver->getConsGraph() : nullptr;
    const Summary &s1 = getCallSiteSummary(CS1);
    const Summary &s2 = getCallSiteSummary(CS2);
    ModRefResult res = ModRefResult::NoModRef;
    if (summariesOverlap(cg, s1, true, s2, true) ||
        summariesOverlap(cg, s1, true, s2, false)) {
      res |= ModRefResult::Mod;
    }
    if (summariesOverlap(cg, s1, false, s2, true)) {
      res |= ModRefResult::Ref;
    }
    return res;
  }

  ModRefResult getModRefInfo(const ctx *c1, const llvm::CallBase *CS1,
                             const ctx *c2, const llvm::CallBase *CS2) const {
    if (!CS1 || !CS2 || CS1->doesNotAccessMemory() ||
        CS2->doesNotAccessMemory()) {
      return ModRefResult::NoModRef;
    }
    if (!hasCallSiteSummary(c1, CS1) || !hasCallSiteSummary(c2, CS2)) {
      return getModRefInfo(CS1, CS2);
    }
    const ConsGraphTy *cg = solver ? solver->getConsGraph() : nullptr;
    const Summary &s1 = getCallSiteSummary(c1, CS1);
    const Summary &s2 = getCallSiteSummary(c2, CS2);
    ModRefResult res = ModRefResult::NoModRef;
    if (summariesOverlap(cg, s1, true, s2, true) ||
        summariesOverlap(cg, s1, true, s2, false)) {
      res |= ModRefResult::Mod;
    }
    if (summariesOverlap(cg, s1, false, s2, true)) {
      res |= ModRefResult::Ref;
    }
    return res;
  }

  bool mayInterfere(const llvm::Function *F1, const llvm::Function *F2) const {
    if (!F1 || !F2 || F1->doesNotAccessMemory() || F2->doesNotAccessMemory()) {
      return false;
    }
    if (!hasSummary(F1) || !hasSummary(F2)) {
      return !(F1->onlyReadsMemory() && F2->onlyReadsMemory()) &&
             conservativeUnknownCalls;
    }
    const ConsGraphTy *cg = solver ? solver->getConsGraph() : nullptr;
    const Summary &s1 = getFunctionSummary(F1);
    const Summary &s2 = getFunctionSummary(F2);
    return summariesOverlap(cg, s1, true, s2, true) ||
           summariesOverlap(cg, s1, true, s2, false) ||
           summariesOverlap(cg, s1, false, s2, true);
  }

  bool isReadOnly(const llvm::Function *F) const {
    if (!F)
      return false;
    if (F->onlyReadsMemory() || F->doesNotAccessMemory())
      return true;
    if (!hasSummary(F))
      return !conservativeUnknownCalls;
    return !getFunctionSummary(F).hasMod();
  }

  bool doesNotAccessMemory(const llvm::Function *F) const {
    if (!F)
      return false;
    if (F->doesNotAccessMemory())
      return true;
    if (!hasSummary(F))
      return !conservativeUnknownCalls;
    return getFunctionSummary(F).isEmpty();
  }

  void dump(llvm::raw_ostream &OS) const {
    const llvm::Module *mod = solver ? solver->getLLVMModule() : nullptr;
    if (!mod) {
      return;
    }
    for (const llvm::Function &F : *mod) {
      if (!hasSummary(&F)) {
        continue;
      }
      const Summary &s = getFunctionSummary(&F);
      OS << "Function " << F.getName() << ": Mod=" << s.modObjs.count()
         << " (blocks=" << s.modWholeBlocks.size()
         << ", uni=" << (s.modUniversal ? "yes" : "no") << ")"
         << ", Ref=" << s.refObjs.count()
         << " (blocks=" << s.refWholeBlocks.size()
         << ", uni=" << (s.refUniversal ? "yes" : "no") << ")\n";
    }
  }

private:
  ModRefResult getObjectModRefInfoFromSummary(const Summary &summary,
                                              const ObjTy *obj) const {
    if (!obj) {
      return ModRefResult::NoModRef;
    }
    if (obj->isNullObj()) {
      return ModRefResult::NoModRef;
    }
    if (obj->isUniversalObj()) {
      ModRefResult res = ModRefResult::NoModRef;
      if (summary.hasMod())
        res |= ModRefResult::Mod;
      if (summary.hasRef())
        res |= ModRefResult::Ref;
      return res;
    }
    const auto *objNode = obj->getObjNodeOrNull();
    ModRefResult res = ModRefResult::NoModRef;

    auto checkSide = [&](bool checkMod) -> bool {
      if (checkMod ? summary.modUniversal : summary.refUniversal) {
        return true;
      }
      const auto &objs = checkMod ? summary.modObjs : summary.refObjs;
      const auto &blocks =
          checkMod ? summary.modWholeBlocks : summary.refWholeBlocks;
      const auto &offsets =
          checkMod ? summary.modBlockOffsets : summary.refBlockOffsets;

      if (objNode && objs.test(objNode->getNodeID())) {
        return true;
      }
      if constexpr (HasMemBlockMethod<ObjTy>::value) {
        if (const MemBlock<ctx> *blk = obj->getMemBlock()) {
          if (blocks.count(blk)) {
            return true;
          }
          if (!offsets.empty()) {
            const size_t canOff =
                canonicalBlockOffset(blk, obj->getPhysicalOffset());
            if (offsets.count({blk, canOff})) {
              return true;
            }
          }
        }
      }
      return false;
    };

    if (checkSide(true))
      res |= ModRefResult::Mod;
    if (checkSide(false))
      res |= ModRefResult::Ref;
    return res;
  }
};

/// Legacy LLVM ModulePass computing ModRefAnalysis<Solver> over PointerAnalysisPass<Solver>.
template <typename Solver>
class ModRefAnalysisPass : public llvm::ModulePass {
private:
  ModRefAnalysis<Solver> modRef;
  const lotus::alias::AliasSpecManager *specMgr = nullptr;
  bool conservativeUnknown = true;

public:
  static char ID;

  ModRefAnalysisPass(
      const lotus::alias::AliasSpecManager *externalSpecMgr = nullptr,
      bool conservativeUnknownCalls = true)
      : llvm::ModulePass(ID), specMgr(externalSpecMgr),
        conservativeUnknown(conservativeUnknownCalls) {}

  void getAnalysisUsage(llvm::AnalysisUsage &AU) const override {
    AU.addRequired<PointerAnalysisPass<Solver>>();
    AU.setPreservesAll();
  }

  bool runOnModule(llvm::Module &M) override {
    (void)M;
    const auto &ptaPass = getAnalysis<PointerAnalysisPass<Solver>>();
    const Solver *pta = ptaPass.getPTA();
    assert(pta != nullptr && "PointerAnalysisPass did not produce a solver");
    modRef.analyze(*pta, specMgr, conservativeUnknown);
    return false;
  }

  const ModRefAnalysis<Solver> &getModRef() const { return modRef; }
  ModRefAnalysis<Solver> &getModRef() { return modRef; }
};

template <typename Solver> char ModRefAnalysisPass<Solver>::ID = 0;

} // namespace aser

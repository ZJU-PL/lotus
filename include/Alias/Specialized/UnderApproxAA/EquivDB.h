/**
 * @file EquivDB.h
 * @brief Function-local must-alias database backed by an access-path state
 *
 * The V2 under-approximation engine models must-alias facts with:
 * - canonical interned pointer references (value, access-path, fixed, fresh)
 * - expr_env: exact pointer expressions proven for SSA values
 * - must_store: singleton-slot memory facts
 *
 * The solver is a monotone forward dataflow analysis. Block joins are
 * intersections: only facts present in every predecessor survive.
 */

#pragma once

#include "Alias/Specialized/UnderApproxAA/AliasGraph.h"

#include <cstdint>
#include <memory>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Operator.h>

namespace llvm {
class BasicBlock;
class ConstantInt;
class DataLayout;
class DominatorTree;
class MemorySSA;
class Type;
class Value;
} // namespace llvm

namespace UnderApprox {

class EquivDB {
public:
  struct SharedContext;

  explicit EquivDB(llvm::Function &F, llvm::MemorySSA *MSSA = nullptr,
                   llvm::DominatorTree *DT = nullptr,
                   std::shared_ptr<SharedContext> Shared = nullptr);

  static std::shared_ptr<SharedContext> createSharedContext();
  static uint64_t computeFingerprint(const llvm::Function &F);

  bool mustAlias(const llvm::Value *A, const llvm::Value *B) const;

private:
  struct AccessPath {
    llvm::SmallVector<FieldLabel, 4> Fields;

    bool operator==(const AccessPath &Other) const {
      return Fields == Other.Fields;
    }
  };

  enum class RefKind : uint8_t { Invalid, Value, AccessPath, Fixed, Fresh };

  struct VarInfo {
    RefKind K = RefKind::Invalid;
    const llvm::Value *Base = nullptr;
    AccessPath Path;
  };

  /// Lightweight handle to an interned canonical pointer reference.
  struct PointerRef {
    VarId Var = static_cast<VarId>(-1);

    bool valid() const { return Var != static_cast<VarId>(-1); }

    bool operator==(const PointerRef &Other) const { return Var == Other.Var; }
  };

  struct PointerKey {
    RefKind K = RefKind::Invalid;
    const llvm::Value *Base = nullptr;
    AccessPath Path;

    bool operator==(const PointerKey &Other) const {
      return K == Other.K && Base == Other.Base && Path == Other.Path;
    }
  };

  /// DenseMapInfo-style traits for PointerKey.
  struct PointerKeyInfo {
    static PointerKey getEmptyKey() {
      PointerKey K;
      K.Base = llvm::DenseMapInfo<const llvm::Value *>::getEmptyKey();
      return K;
    }
    static PointerKey getTombstoneKey() {
      PointerKey K;
      K.Base = llvm::DenseMapInfo<const llvm::Value *>::getTombstoneKey();
      return K;
    }
    static unsigned getHashValue(const PointerKey &Key);
    static bool isEqual(const PointerKey &LHS, const PointerKey &RHS) {
      return LHS == RHS;
    }
  };

  struct SlotId {
    const llvm::Value *Object = nullptr;
    int64_t ByteOffset = 0;

    bool operator==(const SlotId &Other) const {
      return Object == Other.Object && ByteOffset == Other.ByteOffset;
    }
  };

  /// DenseMapInfo-style traits for SlotId.
  struct SlotIdInfo {
    static SlotId getEmptyKey() {
      return SlotId{llvm::DenseMapInfo<const llvm::Value *>::getEmptyKey(), 0};
    }
    static SlotId getTombstoneKey() {
      return SlotId{llvm::DenseMapInfo<const llvm::Value *>::getTombstoneKey(),
                    0};
    }
    static unsigned getHashValue(const SlotId &Slot);
    static bool isEqual(const SlotId &LHS, const SlotId &RHS) {
      return LHS == RHS;
    }
  };

  /// Structural index-expression node interned to uint32_t IDs (avoids string
  /// allocations during GEP path normalization).
  struct IndexExprNode {
    enum class Tag : uint8_t {
      Empty,
      Tombstone,
      Null,
      Const,
      Global,
      Arg,
      Unary,
      Binary,
      Leaf
    };

    Tag Kind = Tag::Leaf;
    unsigned OpOrArgNo = 0;
    uintptr_t ValA = 0;
    uintptr_t ValB = 0;

    bool operator==(const IndexExprNode &Other) const {
      return Kind == Other.Kind && OpOrArgNo == Other.OpOrArgNo &&
             ValA == Other.ValA && ValB == Other.ValB;
    }
  };

  struct IndexExprNodeInfo {
    static IndexExprNode getEmptyKey() {
      IndexExprNode N;
      N.Kind = IndexExprNode::Tag::Empty;
      return N;
    }
    static IndexExprNode getTombstoneKey() {
      IndexExprNode N;
      N.Kind = IndexExprNode::Tag::Tombstone;
      return N;
    }
    static unsigned getHashValue(const IndexExprNode &N);
    static bool isEqual(const IndexExprNode &LHS, const IndexExprNode &RHS) {
      return LHS == RHS;
    }
  };

  struct PathAtom {
    const llvm::Type *SourceElementType = nullptr;
    unsigned OperandIndex = 0;
    uint32_t ExprId = 0;

    bool operator==(const PathAtom &Other) const {
      return SourceElementType == Other.SourceElementType &&
             OperandIndex == Other.OperandIndex && ExprId == Other.ExprId;
    }
  };

  struct PathAtomInfo {
    static PathAtom getEmptyKey() {
      return PathAtom{llvm::DenseMapInfo<const llvm::Type *>::getEmptyKey(), 0,
                      0};
    }
    static PathAtom getTombstoneKey() {
      return PathAtom{llvm::DenseMapInfo<const llvm::Type *>::getTombstoneKey(),
                      0, 0};
    }
    static unsigned getHashValue(const PathAtom &Atom);
    static bool isEqual(const PathAtom &LHS, const PathAtom &RHS) {
      return LHS == RHS;
    }
  };

  struct SummaryRef {
    enum class Kind : uint8_t { Unknown, Arg, ArgPath, Null, Global, Fresh };

    Kind K = Kind::Unknown;
    int ArgNo = -1;
    AccessPath Path;
    const llvm::Value *Fixed = nullptr;

    bool operator==(const SummaryRef &Other) const {
      return K == Other.K && ArgNo == Other.ArgNo && Path == Other.Path &&
             Fixed == Other.Fixed;
    }
  };

  struct StoreEffect {
    int BaseArgNo = -1;
    AccessPath DestPath;
    SummaryRef RHS;
    int64_t ByteOffset = 0;
    bool HasConstantOffset = false;

    bool operator==(const StoreEffect &Other) const {
      return BaseArgNo == Other.BaseArgNo && DestPath == Other.DestPath &&
             RHS == Other.RHS && ByteOffset == Other.ByteOffset &&
             HasConstantOffset == Other.HasConstantOffset;
    }
  };

  struct FunctionSummary {
    SummaryRef ReturnRef;
    llvm::SmallVector<StoreEffect, 4> StrongStoreEffects;
    bool FreshReturn = false;
    bool StoreEffectsExact = false;
  };

  struct MustAliasState {
    llvm::DenseMap<const llvm::Value *, PointerRef> ExprEnv;
    llvm::DenseMap<SlotId, PointerRef, SlotIdInfo> MustStore;
  };

  // Core solver.
  MustAliasState buildEntryState();
  MustAliasState buildInState(const llvm::BasicBlock &BB);
  MustAliasState transferBlock(const llvm::BasicBlock &BB,
                               const MustAliasState &Input);
  void runDataflow();
  void finalizeQueryState();

  // State lattice.
  MustAliasState intersectStates(const MustAliasState &LHS,
                                 const MustAliasState &RHS);
  bool stateEquivalent(const MustAliasState &LHS, const MustAliasState &RHS);

  // Pointer-reference interning.
  PointerRef makeRootRef(RefKind Kind, const llvm::Value *Base);
  PointerRef makeAccessPathRef(PointerRef BaseRef, const AccessPath &Suffix);
  VarId internAccessPathVar(const PointerKey &Key);
  RefKind classifyRootKind(const llvm::Value *Base) const;

  // Value interpretation.
  PointerRef lookupValueRef(const llvm::Value *V, MustAliasState &State);
  PointerRef lookupValueRefReadOnly(const llvm::Value *V,
                                    const MustAliasState &State);
  PointerRef evaluateInstruction(const llvm::Instruction &I,
                                 MustAliasState &State);
  PointerRef evaluatePHI(const llvm::PHINode &PN);
  PointerRef evaluateSelect(const llvm::SelectInst &SI,
                            MustAliasState &State);
  PointerRef evaluateGEP(const llvm::GEPOperator &GEP, MustAliasState &State);
  PointerRef evaluateGEPReadOnly(const llvm::GEPOperator &GEP,
                                 const MustAliasState &State);
  PointerRef evaluateLoad(const llvm::LoadInst &LI, MustAliasState &State);
  PointerRef evaluateCall(const llvm::CallBase &CB, MustAliasState &State);
  PointerRef recoverLoadFromMemorySSA(const llvm::LoadInst &LI,
                                      MustAliasState &State);
  PointerRef recoverLoadFromDominatorTree(const llvm::LoadInst &LI,
                                          MustAliasState &State);

  // Memory model.
  bool tryGetSingletonSlot(const llvm::Value *Ptr, SlotId &Out) const;
  void killUnknownCallEffects(const llvm::CallBase &CB, MustAliasState &State);
  bool isNonEscapingLocalAlloca(const llvm::Value *Obj) const;
  bool slotReachableFromRefs(const SlotId &Slot,
                             const llvm::SmallVectorImpl<PointerRef> &ArgRefs);
  void ensureStoreIndex() const;
  bool dominatesInst(const llvm::Instruction *Def,
                     const llvm::Instruction *Use) const;

  // Path construction.
  bool buildGEPPath(const llvm::GEPOperator &GEP, AccessPath &Out);
  FieldLabel internPathAtom(const PathAtom &Atom);
  uint32_t internIndexExprNode(const IndexExprNode &Node) const;
  uint32_t normalizeIndexExpr(const llvm::Value *V, unsigned Depth = 0) const;

  // Summaries.
  const FunctionSummary &summarizeFunction(const llvm::Function *Callee,
                                           unsigned *OutMinDepDepth = nullptr) const;
  PointerRef instantiateSummaryRef(const SummaryRef &Ref,
                                   const llvm::CallBase &CB,
                                   MustAliasState &State);
  void applySummaryEffects(const FunctionSummary &Summary,
                           const llvm::CallBase &CB, MustAliasState &State);

  // Queries.
  PointerRef lookupQueryRef(const llvm::Value *V) const;

  const llvm::DataLayout &DL;
  llvm::Function &F;
  llvm::MemorySSA *MSSA;
  llvm::DominatorTree *DT;
  std::shared_ptr<SharedContext> SharedCtx;

  llvm::DenseMap<const llvm::BasicBlock *, MustAliasState> OutStates;
  mutable MustAliasState QueryState;

  llvm::DenseMap<PointerKey, VarId, PointerKeyInfo> PointerInterner;
  std::vector<VarInfo> VarTable;
  mutable llvm::DenseMap<const llvm::Value *, bool> NonEscapingAllocas;

  // Memoized pure helpers (the IR is not mutated during the DB's lifetime).
  struct SlotCacheEntry {
    bool Valid = false;
    SlotId Slot;
  };
  mutable llvm::DenseMap<const llvm::Value *, SlotCacheEntry> SlotCache;
  // Lazily built index used by the DominatorTree load-recovery fallback.
  mutable bool StoreIndexBuilt = false;
  mutable llvm::DenseMap<SlotId, llvm::SmallVector<const llvm::StoreInst *, 2>,
                         SlotIdInfo>
      StoresBySlot;
  mutable llvm::SmallVector<const llvm::Instruction *, 16> MayWriteInsts;
  mutable llvm::DenseSet<const llvm::Function *> SummaryChecked;
  struct LocalCachedSummary {
    unsigned MinDepDepth = 0;
    std::unique_ptr<FunctionSummary> Summary;
  };
  mutable llvm::DenseMap<const llvm::Function *, LocalCachedSummary>
      LocalSummaryCache;
  mutable llvm::DenseMap<const llvm::Function *, unsigned> SummaryActiveDepth;
  mutable unsigned SummaryCurrentDepth = 0;
};

} // namespace UnderApprox

//===-- HeapRegionOracle.h - Unified pointer/heap region oracle -----------===//
//
// Bridges Lotus pointer analyses (preferring SeaDsa + AliasSpecManager, with
// sound fallbacks for SparrowAA / DyckAA / TPA / AA-off) to a uniform
// partition-based region memory, ModRef, global initializer, bounds, and
// indirect-call oracle for both Plasma native domains and SymAbsAI.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

namespace llvm {
class Argument;
class CallBase;
class Constant;
class Type;
class Value;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {
class SeaDsaRegions;
class SingletonScalars;
} // namespace plasma
namespace alias {
class AliasSpecManager;
} // namespace alias
} // namespace lotus

namespace seadsa {
class GlobalAnalysis;
class Node;
} // namespace seadsa

namespace symabs_ai {

enum class AccessResolutionKind {
  ExactTargets,
  NullOnly,
  Unknown,
};

struct ResolvedAccess {
  AccessResolutionKind kind = AccessResolutionKind::Unknown;
  std::vector<RegionKey> targets;

  bool canStrongUpdate() const {
    return kind == AccessResolutionKind::ExactTargets && targets.size() == 1 &&
           targets.front().isSingletonScalar();
  }
};

struct CallModRefEffect {
  bool modifiesUnknownMemory = true;
  bool modifiesEscapedOrGlobals = false;
  bool returnsFreshAllocation = false;
  bool returnsZeroInitialized = false;
  bool returnsAliasToArg0 = false;
  bool returnsAliasSubpointer = false;
  bool returnsArg0OrNull = false;
  bool updatesOptind = false;
  std::optional<uint64_t> freshAllocSizeBytes;
  std::optional<int64_t> returnIntMin;
  std::optional<int64_t> returnIntMax;
  int returnIntMaxArgIdx = -1;
  std::optional<RegionKey> optindRegion;
  std::vector<RegionKey> modifiedRegions;
};

/// Transitive memory footprint of a defined function across its call closure,
/// keyed by canonical (summary) region IDs for CLAM/IKOS-style call framing.
struct FunctionMemoryFootprint {
  bool readsUnknownMemory = true;
  bool modifiesUnknownMemory = true;
  std::unordered_set<uint32_t> readRegions;
  std::unordered_set<uint32_t> modifiedRegions;

  // Preserve the byte spans alongside the whole-object index used by older
  // clients. Missing detail for a present object means the whole object.
  using Fields = std::unordered_map<uint32_t, std::vector<RegionKey>>;
  Fields readFields, modifiedFields;
  bool mayRead(const RegionKey &canonicalKey) const;
  bool mayModify(const RegionKey &canonicalKey) const;
};

struct ResolvedCallTargets {
  bool isClosed = false;
  std::vector<const llvm::Function *> targets;
};

struct PointerObjectFacts {
  bool mayBeNull = true;
  bool knownValidObject = false;
  std::optional<uint64_t> minRemainingBytes;
  std::optional<uint64_t> exactRemainingBytes;
};

struct DynamicAllocSizeArgs {
  int sizeArgIdx = -1;
  int countArgIdx = -1; // For 2-arg calloc-style (count * size)
};

struct ConstantScalarInit {
  enum class Kind { Integer, Pointer, NullPointer };
  Kind kind = Kind::Integer;
  llvm::APInt intVal;
  const llvm::Value *ptrTarget = nullptr;
};

struct RegionMeta {
  uint32_t regionId = 0;
  const llvm::Value *canonicalAlloc = nullptr;
  const llvm::Function *owningFunction = nullptr;
  bool isStackConfined = false; // Cannot be aliased externally/globals/inttoptr
  bool isStrictlyLocal = false; // Direct load/store/gep only inside owningFn (never escapes to callees)
  bool isGlobal = false;
  bool isHeap = false;
  bool isRecentInstance = false;
  uint32_t pairedSummaryRegionId = 0;
  std::optional<uint64_t> constantSizeBytes;
};

class HeapRegionOracle {
public:
  HeapRegionOracle(const llvm::Module &M,
                   lotus::AliasAnalysisWrapper *AA = nullptr);
  ~HeapRegionOracle();

  HeapRegionOracle(const HeapRegionOracle &) = delete;
  HeapRegionOracle &operator=(const HeapRegionOracle &) = delete;

  const llvm::Module &getModule() const { return module_; }
  const llvm::DataLayout &getDataLayout() const { return dl_; }
  lotus::AliasAnalysisWrapper *getAliasAnalysis() const { return aa_; }
  bool hasSeaDsa() const { return seadsa_ != nullptr; }
  /// Canonical object identity shared by access resolution and call mappings.
  std::optional<uint32_t> getSeaDsaRegionId(const llvm::Function &fn,
                                           const seadsa::Node &node) const;
  /// Byte coordinate of the allocation base in this graph; it can be
  /// negative when the formal denotes a suffix of a caller object.
  std::optional<int64_t> getSeaDsaObjectOrigin(const llvm::Function &fn,
                                              const seadsa::Node &node) const;

  // Native PLASMA views, created lazily by PlasmaAnalysis. Standalone
  // SymAbsAI users do not need to construct or link either analysis.
  const lotus::plasma::SeaDsaRegions *seaDsaRegions() const;
  const lotus::plasma::SingletonScalars *singletonScalars() const;

  /// Resolve memory access target(s) for \p ptr inside \p F.
  ResolvedAccess resolveAccess(const llvm::Function &F,
                               const llvm::Instruction *ctxInst,
                               const llvm::Value *ptr, uint64_t accessBytes,
                               const llvm::Type *accessType = nullptr) const;

  /// Resolve which regions are modified by call \p CB inside its parent fn.
  CallModRefEffect resolveModRef(const llvm::CallBase &CB) const;

  /// Canonicalize \p regionId by mapping recent-instance IDs to their paired
  /// summary ID (returns \p regionId unchanged otherwise).
  uint32_t canonicalizeRegionId(uint32_t regionId) const;

  /// Lazily computed transitive read/modify region footprint of defined
  /// function \p F across its call graph closure (for call-site Mod/Ref
  /// framing).
  const FunctionMemoryFootprint &
  getTransitiveFunctionFootprint(const llvm::Function &F) const;

  /// For whole-program checks, lift non-escaping integer fields to scalar
  /// inputs/outputs. Unclassified accesses always use the ordinary heap model.
  enum class ScalarEffect { Untracked, Unused, ReadOnly, Modified };
  void prepareGlobalScalars(const llvm::Function &entry);
  bool hasGlobalScalars() const { return !globalScalars_.empty(); }
  ScalarEffect scalarEffect(const llvm::Function &callee,
                            const RegionKey &key) const;
  const llvm::APInt *invariantGlobalLoad(const llvm::LoadInst &load) const;

  /// Resolve possible indirect call targets for \p CB.
  ResolvedCallTargets resolveCallTargets(const llvm::CallBase &CB) const;

  /// Extract constant global initializer at byte offset (only if GV isConstant).
  std::optional<ConstantScalarInit>
  lookupConstantGlobalValue(const llvm::GlobalVariable *GV, int64_t byteOffset,
                            uint64_t readBytes,
                            const llvm::Type *expectedType = nullptr) const;

  /// Extract global initializer valid at program entry (e.g. main entry).
  std::optional<ConstantScalarInit>
  lookupEntryGlobalValue(const llvm::GlobalVariable *GV, int64_t byteOffset,
                         uint64_t readBytes,
                         const llvm::Type *expectedType = nullptr) const;

  /// Look up constant initializer for a RegionKey backed by a GlobalVariable.
  std::optional<ConstantScalarInit>
  lookupGlobalInitForRegion(const RegionKey &key, bool atProgramEntry,
                            const llvm::Type *expectedType = nullptr) const;

  /// Resolve non-null and remaining-object-size bounds for \p ptr.
  PointerObjectFacts getPointerObjectFacts(const llvm::Function &F,
                                           const llvm::Value *ptr) const;

  /// Metadata for a previously allocated RegionId (or nullptr if unknown).
  const RegionMeta *getRegionMeta(uint32_t regionId) const;

  /// Canonical summary region id for an allocation instruction (AllocaInst or
  /// allocator CallBase) inside \p F, or std::nullopt if unknown/escaped.
  std::optional<uint32_t>
  getCanonicalAllocationRegionId(const llvm::Function &F,
                                 const llvm::Instruction &allocInst) const;

  /// Canonical region id for a non-declaration GlobalVariable.
  std::optional<uint32_t>
  getGlobalRegionId(const llvm::GlobalVariable *GV) const;

  /// Lazily return/create a recent-instance singleton region id paired with a
  /// summary allocation region id (for recency abstraction across loop visits).
  uint32_t getOrCreateRecentRegion(uint32_t summaryRegionId) const;

  /// Non-mutating lookup for an existing recent-instance region id paired with
  /// \p summaryRegionId.
  std::optional<uint32_t> findRecentRegion(uint32_t summaryRegionId) const;

  /// True iff \p regionId represents a single runtime allocation instance
  /// (so full-object writes/memsets overwrite every live byte of that region).
  bool isSingleLiveObjectRegion(uint32_t regionId) const;

  /// Constant backing object size in bytes if known for \p regionId.
  std::optional<uint64_t> getConstantObjectSizeBytes(uint32_t regionId) const;

  /// Dynamic allocation size argument indices for fresh allocation \p CB.
  DynamicAllocSizeArgs
  getDynamicAllocSizeArgs(const llvm::CallBase &CB) const;

  /// Extract constant array element range [min, max] for dynamic-index reads
  /// on a constant GlobalVariable backing \p regionId.
  std::optional<std::pair<int64_t, int64_t>>
  lookupConstantGlobalArrayRange(uint32_t regionId,
                                 const llvm::Type *expectedScalarType) const;

  /// True iff \p regionId is stack-confined to \p F and cannot be aliased by
  /// external calls or inttoptr/escaped pointers.
  bool isStackConfinedTo(uint32_t regionId, const llvm::Function &F) const;

  /// True iff \p regionId is a direct-only stack alloca owned by \p F whose
  /// address never escapes even to defined callees or memory stores.
  bool isStrictlyLocalTo(uint32_t regionId, const llvm::Function &F) const;

  /// True iff \p regionId is a local stack alloca owned by \p F (used on call return).
  bool isLocalAllocaOf(uint32_t regionId, const llvm::Function &F) const;

  struct ScalarRegionCandidate {
    RegionKey key;
    llvm::Type *valueType = nullptr;
    bool isPointer = false;
    unsigned intBits = 0;
  };

  struct EntryGlobalSlotInit {
    RegionKey key;
    ConstantScalarInit value;
    llvm::Type *valueType = nullptr;
    bool isPointer = false;
    unsigned intBits = 0;
  };

  bool hasGlobalCtors() const { return hasGlobalCtors_; }

  /// Canonical direct scalar/global/entry-alloca regions touched by \p F with
  /// uniform scalar type (capped to \p maxRegions for SymAbsAI scalability).
  std::vector<ScalarRegionCandidate>
  collectFunctionScalarCandidates(const llvm::Function &F,
                                  std::size_t maxRegions = 24) const;

  /// Collect non-const global scalar initializers valid at \p entryFn entry
  /// (only when \p entryFn is 'main' and no global ctors exist).
  std::vector<EntryGlobalSlotInit>
  collectEntryGlobalInitializers(const llvm::Function &entryFn,
                                 std::size_t maxSlots = 64) const;

  /// Canonical direct scalar/global/entry-alloca regions touched by \p F (capped
  /// to \p maxRegions for SymAbsAI partitioned model scalability).
  std::vector<RegionKey>
  collectFunctionScalarRegions(const llvm::Function &F,
                               std::size_t maxRegions = 32) const;

private:
  const llvm::Module &module_;
  const llvm::DataLayout &dl_;
  lotus::AliasAnalysisWrapper *aa_ = nullptr;
  const seadsa::GlobalAnalysis *seadsa_ = nullptr;
  std::unique_ptr<lotus::alias::AliasSpecManager> ownedSpecs_;
  const lotus::alias::AliasSpecManager *specs_ = nullptr;
  bool hasGlobalCtors_ = false;
  std::unordered_set<const llvm::Function *> recursiveFunctions_;
  std::unordered_map<const llvm::BasicBlock *, bool> loopBlocks_;

  mutable std::recursive_mutex cacheMutex_;
  mutable std::shared_ptr<const lotus::plasma::SeaDsaRegions> seaDsaRegions_;
  mutable std::shared_ptr<const lotus::plasma::SingletonScalars> singletonScalars_;
  mutable uint32_t nextRegionId_ = 1;
  mutable std::unordered_map<const llvm::Value *, uint32_t> valRegionIds_;
  mutable std::unordered_map<const seadsa::Node *, uint32_t> nodeRegionIds_;
  mutable std::unordered_map<const seadsa::Node *, std::optional<int64_t>>
      siteOrigins_;
  mutable std::unordered_map<uint32_t, RegionMeta> regionMeta_;
  mutable std::unordered_map<uint32_t, uint32_t> summaryToRecent_;
  mutable std::unordered_map<const llvm::Function *,
                             std::vector<const llvm::Value *>>
      fallbackFuncRegions_;

  struct SparrowEmptyArgState {
    bool initialized = false;
    bool hasEmptyArg = false;
    std::unordered_set<const llvm::Argument *> emptyArgs;
    std::unordered_set<const llvm::Value *> pollutedStoreTargets;
  };

  struct SparrowModSummary {
    bool computed = false;
    bool safe = false;
    std::vector<const llvm::Value *> modifiedObjects;
  };

  struct AccessCacheKey {
    const llvm::Function *fn = nullptr;
    const llvm::Value *ptr = nullptr;
    uint64_t accessBytes = 0;
    bool operator==(const AccessCacheKey &o) const noexcept {
      return fn == o.fn && ptr == o.ptr && accessBytes == o.accessBytes;
    }
  };
  struct AccessCacheKeyHash {
    std::size_t operator()(const AccessCacheKey &k) const noexcept {
      std::size_t h = std::hash<const void *>{}(k.fn);
      h ^= std::hash<const void *>{}(k.ptr) + 0x9e3779b97f4a7c15ULL +
           (h << 6) + (h >> 2);
      h ^= std::hash<uint64_t>{}(k.accessBytes) + 0x9e3779b97f4a7c15ULL +
           (h << 6) + (h >> 2);
      return h;
    }
  };
  struct PtrFactsCacheKey {
    const llvm::Function *fn = nullptr;
    const llvm::Value *ptr = nullptr;
    bool operator==(const PtrFactsCacheKey &o) const noexcept {
      return fn == o.fn && ptr == o.ptr;
    }
  };
  struct PtrFactsCacheKeyHash {
    std::size_t operator()(const PtrFactsCacheKey &k) const noexcept {
      std::size_t h = std::hash<const void *>{}(k.fn);
      h ^= std::hash<const void *>{}(k.ptr) + 0x9e3779b97f4a7c15ULL +
           (h << 6) + (h >> 2);
      return h;
    }
  };

  mutable std::unordered_map<AccessCacheKey, ResolvedAccess, AccessCacheKeyHash>
      resolveAccessCache_;
  mutable std::unordered_map<const llvm::CallBase *, CallModRefEffect>
      resolveModRefCache_;
  mutable std::unordered_map<PtrFactsCacheKey, PointerObjectFacts,
                             PtrFactsCacheKeyHash>
      pointerFactsCache_;
  mutable bool footprintsComputed_ = false;
  mutable std::unordered_map<const llvm::Function *, FunctionMemoryFootprint>
      transitiveFootprints_;
  mutable FunctionMemoryFootprint unknownFootprint_;

  struct GlobalScalar {
    std::unordered_set<const llvm::Function *> readers, writers;
  };
  std::map<RegionKey, GlobalScalar> globalScalars_;
  std::unordered_set<const llvm::Function *> scalarFunctions_;
  std::unordered_map<const llvm::LoadInst *, llvm::APInt> invariantLoads_;

  mutable std::unordered_map<const llvm::Function *, SparrowEmptyArgState>
      sparrowEmptyArgs_;
  mutable std::unordered_map<const llvm::Function *, SparrowModSummary>
      sparrowModSummaries_;

  void precomputeCallGraphCycles();
  void computeTransitiveFootprintsLocked() const;
  bool isBlockInLoop(const llvm::BasicBlock *bb) const;
  bool isFunctionRecursive(const llvm::Function *F) const;

  const SparrowEmptyArgState &
  getSparrowEmptyArgState(const llvm::Function &F) const;
  bool sparrowValueDependsOnEmptyArg(const llvm::Function &F,
                                     const llvm::Value *V) const;
  const SparrowModSummary &
  getOrComputeSparrowModSummary(const llvm::Function *callee) const;

  uint32_t getOrCreateValueRegion(const llvm::Value *val,
                                  const llvm::Function *owningFn,
                                  bool stackConfined) const;
  uint32_t getOrCreateNodeRegion(const seadsa::Node *node,
                                 const llvm::Function *owningFn,
                                 const llvm::Value *canonicalAlloc,
                                 bool stackConfined) const;

  const std::vector<const llvm::Value *> &
  getFallbackCandidateObjects(const llvm::Function &F) const;

  ResolvedAccess resolveAccessUncached(const llvm::Function &F,
                                       const llvm::Instruction *ctxInst,
                                       const llvm::Value *ptr,
                                       uint64_t accessBytes,
                                       const llvm::Type *accessType) const;
  CallModRefEffect resolveModRefUncached(const llvm::CallBase &CB) const;
  PointerObjectFacts getPointerObjectFactsUncached(const llvm::Function &F,
                                                   const llvm::Value *ptr) const;

  std::optional<ConstantScalarInit>
  extractConstantAt(const llvm::GlobalVariable *GV, int64_t byteOffset,
                    uint64_t readBytes, const llvm::Type *expectedType) const;
};

/// Build a heap/pointer alias analysis backend for verification tools
/// ("seadsa", "seadsa-ci", "sparrow", "sparrow-1cfa", "sparrow-2cfa", "dyck",
/// or "off"/"none"). Falls back cleanly to SeaDsa_CI or nullptr on backend
/// failure/unsupported IR.
std::shared_ptr<lotus::AliasAnalysisWrapper>
createVerificationAliasAnalysis(llvm::Module &M, llvm::StringRef variant);

} // namespace symabs_ai

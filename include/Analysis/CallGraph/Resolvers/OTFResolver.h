#pragma once

#include "Analysis/CallGraph/Resolver.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace llvm {
class Constant;
class GlobalVariable;
class Type;
} // namespace llvm

namespace lotus {

class DIBasedTypeHierarchy;
class RTAResolver;

class OTFResolver : public Resolver {
public:
  using AliasSetTy = llvm::DenseSet<const llvm::Value *>;
  using AliasProviderFn =
      std::function<std::vector<const llvm::Value *>(const llvm::Value *,
                                                     const llvm::Instruction *)>;

  OTFResolver(const llvm::Module *M, const LLVMVFTableProvider *VTP,
              const DIBasedTypeHierarchy *TH = nullptr,
              AliasProviderFn ExternalAliasProvider = nullptr);

  ~OTFResolver() override;

  void handlePossibleTargets(const llvm::CallBase *CallSite,
                             FunctionSetTy &CalleeTargets) override;

  void resolveVirtualCall(FunctionSetTy &PossibleTargets,
                          const llvm::CallBase *CallSite) override;

  void resolveFunctionPointer(FunctionSetTy &PossibleTargets,
                              const llvm::CallBase *CallSite) override;

  [[nodiscard]] std::string str() const override { return "OTF"; }

  [[nodiscard]] bool
  mutatesHelperAnalysisInformation() const noexcept override {
    return true;
  }

  void introduceAlias(const llvm::Value *V1, const llvm::Value *V2);

  [[nodiscard]] AliasSetTy getAliasSet(const llvm::Value *V,
                                       const llvm::Instruction *At = nullptr) const;

private:
  struct StructFieldKey {
    const llvm::Type *ElemTy = nullptr;
    llvm::SmallVector<uint64_t, 4> Indices;

    bool operator==(const StructFieldKey &Other) const {
      return ElemTy == Other.ElemTy && Indices == Other.Indices;
    }
  };
  struct StructFieldKeyHash {
    std::size_t operator()(const StructFieldKey &K) const noexcept;
  };

  void initializeIntraProceduralAliases();
  void ensureStructFieldIndex();
  RTAResolver *getOrCreateFallbackRTA();
  uint32_t getOrCreateNodeId(const llvm::Value *V);
  uint32_t findRoot(uint32_t Id) const;
  void uniteNodes(uint32_t A, uint32_t B);
  void collectAliasConstants(
      const llvm::Value *V, const llvm::Instruction *At,
      llvm::SmallVectorImpl<const llvm::Constant *> &Out) const;
  const std::vector<const llvm::Function *> &
  getCachedVTableFunctions(const llvm::GlobalVariable *GV) const;
  const llvm::SmallVector<const llvm::Function *, 4> &
  getCachedGlobalInitFunctions(const llvm::GlobalVariable *GV) const;
  const llvm::SmallVector<const llvm::Value *, 2> &
  getCachedPointerReturns(const llvm::Function *F);

  const DIBasedTypeHierarchy *TH = nullptr;
  std::unique_ptr<RTAResolver> FallbackRTA;
  AliasProviderFn ExternalAliasProvider;

  // Disjoint-Set Union with intrusive circular list + per-component Constants.
  llvm::DenseMap<const llvm::Value *, uint32_t> ValToId;
  std::vector<const llvm::Value *> IdToVal;
  mutable std::vector<uint32_t> Parent;
  std::vector<uint32_t> CompSize;
  std::vector<uint32_t> NextInComp;
  std::vector<llvm::SmallVector<const llvm::Constant *, 4>> CompConstants;

  // Caches for interprocedural call handling & indirect-call resolution.
  llvm::DenseSet<std::pair<const llvm::CallBase *, const llvm::Function *>>
      HandledEdges;
  llvm::DenseMap<const llvm::Function *, llvm::SmallVector<const llvm::Value *, 2>>
      PointerReturnsCache;
  bool StructFieldIndexBuilt = false;
  llvm::DenseMap<const llvm::Type *,
                 llvm::SmallVector<const llvm::GlobalVariable *, 4>>
      GlobalsByType;
  std::unordered_map<StructFieldKey,
                     llvm::SmallVector<const llvm::Function *, 4>,
                     StructFieldKeyHash>
      StoredFuncsByField;
  mutable llvm::DenseMap<const llvm::GlobalVariable *,
                         std::vector<const llvm::Function *>>
      CachedVTableFuncs;
  mutable llvm::DenseMap<const llvm::GlobalVariable *,
                         llvm::SmallVector<const llvm::Function *, 4>>
      CachedGlobalInitFuncs;
};

} // namespace lotus

//===-- Verification/Plasma/Domain/Numeric/ZoneTransfer.h -----------*- C++ -*-===//
//
// Internal interface for shared Zone / PackedZone LLVM IR transfer, condition
// refinement, PHI staging, memory/pointer effects, and linear constraint
// extraction (implemented once in ZoneTransfer.cpp).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <optional>
#include <set>
#include <vector>

namespace llvm {
class BasicBlock;
class CallBase;
class Function;
class GetElementPtrInst;
class Instruction;
class Value;
} // namespace llvm

namespace lotus {
namespace plasma {
namespace zone_detail {

std::optional<int64_t> getConstant(const llvm::Value *V);
bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *v);

PointerAbstractValue
narrowPointerWithThresholds(const PointerAbstractValue &a,
                            const PointerAbstractValue &b,
                            const std::vector<int64_t> &thresholds);
PointerAbstractValue narrowDescendingPointer(const PointerAbstractValue &a,
                                             const PointerAbstractValue &b);

PointerAbstractValue resolvePointerBase(
    const llvm::Value *V, const HeapRegionOracle *oracle,
    const llvm::DataLayout *dl, const llvm::Function *F,
    llvm::function_ref<std::optional<PointerAbstractValue>(const llvm::Value *)>
        ptrLookup,
    llvm::function_ref<Interval(const llvm::Value *)> intLookup,
    llvm::function_ref<void(const llvm::Value *, PointerAbstractValue &)>
        intersectMatrix);

class ZoneTransferEnv {
public:
  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  bool isBottom = false;

  virtual ~ZoneTransferEnv() = default;

  virtual void beforeInstruction() {}
  virtual Interval queryInterval(const llvm::Value *v) = 0;
  virtual std::optional<int64_t> queryDiffBound(const llvm::Value *v1,
                                                const llvm::Value *v2) = 0;
  virtual void ensureClosedForVar(const llvm::Value *v) = 0;

  virtual void forgetVar(const llvm::Value *v) = 0;
  virtual void assignConstant(const llvm::Value *res, int64_t c) = 0;
  virtual void assignCopy(const llvm::Value *res, const llvm::Value *src) = 0;
  virtual void assignOffset(const llvm::Value *res, const llvm::Value *src,
                            int64_t offset) = 0;
  virtual void assignInterval(const llvm::Value *res, const Interval &iv) = 0;
  virtual void tightenInterval(const llvm::Value *v, const Interval &iv) = 0;
  virtual void addDifferenceConstraint(const llvm::Value *lhs,
                                       const llvm::Value *rhs,
                                       int64_t bound) = 0;

  virtual void assignOpaqueTempFrom(const llvm::Value *tmpKey,
                                    const llvm::Value *src) = 0;
  virtual void assignFromOpaqueTemp(const llvm::Value *dst,
                                    const llvm::Value *tmpKey,
                                    const Interval &fallbackIv) = 0;
  virtual void forgetOpaqueTemp(const llvm::Value *tmpKey) = 0;

  virtual PointerAbstractValue resolvePointer(const llvm::Value *V,
                                              const HeapRegionOracle *oracle,
                                              const llvm::DataLayout *dl,
                                              const llvm::Function *F) = 0;
  virtual void setPointerValue(const llvm::Value *res,
                               const PointerAbstractValue &pv) = 0;
  virtual void havocPtrVars(const llvm::Value *v) = 0;
  virtual void havocAllMemory() = 0;
  virtual void havocRegionId(uint32_t regionId) = 0;
  virtual void havocNonConfinedRegions(const llvm::Function &F,
                                       const HeapRegionOracle *O) = 0;
  virtual void foldRecencyRegion(uint32_t summaryId, uint32_t recentId) = 0;

  virtual RegionMap &regionMemoryMap() = 0;
  virtual PointerRegionMap &pointerRegionMemoryMap() = 0;
  virtual std::set<uint32_t> &zeroInitRegionSet() = 0;

  virtual void onRelaxOverlappingRegion(const RegionKey &k) = 0;
  virtual void onUpdateOptind(const RegionKey &rk, const Interval &optIv) = 0;
  virtual void onFreshAllocResult(const llvm::CallBase *CB,
                                  const PointerAbstractValue &pv,
                                  const Interval &allocIv,
                                  const llvm::Value *directSzVar) = 0;
  virtual void onAllocaResult(const llvm::Value *res,
                              const PointerAbstractValue &pv,
                              const Interval &allocIv,
                              const llvm::Value *dynByteVar) = 0;
  virtual void onPtrCopy(const llvm::Value *res, const llvm::Value *src,
                         const PointerAbstractValue &pv) = 0;
  virtual void onStoreNullPtr(const RegionKey &k, const Interval &valIv) = 0;
  virtual void onStoreScalarSingleton(const RegionKey &k,
                                      const llvm::Value *valOp,
                                      const Interval &valIv) = 0;
  virtual void onLoadScalarSingleton(const llvm::Value *res,
                                     const RegionKey &k,
                                     const Interval &lv) = 0;
  virtual void onGepResult(const llvm::Value *res,
                           const llvm::GetElementPtrInst &GEP,
                           const PointerAbstractValue &basePtr,
                           const Interval &delta,
                           const PointerAbstractValue &gepPtr,
                           const llvm::DataLayout &dl) = 0;
  virtual Interval lookupRegionCell(const RegionKey &k) = 0;
};

void refineForConditionInto(ZoneTransferEnv &w, const llvm::Value *condition,
                            bool truthy,
                            const HeapRegionOracle *oracle = nullptr,
                            const llvm::DataLayout *dl = nullptr);
void refineForTakenEdgeInto(const Transition &t, ZoneTransferEnv &w,
                            const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl);
void applyIncomingPhisInto(const Transition &t, ZoneTransferEnv &w,
                           const HeapRegionOracle *oracle,
                           const llvm::DataLayout *dl);
void applyBlockTransferInto(ZoneTransferEnv &out, llvm::BasicBlock *bb,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore,
                            const HeapRegionOracle *O);
void applyBlockWiseHavocInto(ZoneTransferEnv &out, llvm::BasicBlock *bb,
                             const llvm::Instruction *segmentStart,
                             const llvm::Instruction *stopBefore,
                             const HeapRegionOracle *O);
void addConstraintsInto(ZoneTransferEnv &work,
                        const std::vector<LinearConstraint> &constraints);
void assignLinearInto(ZoneTransferEnv &work, const llvm::Value *destination,
                      const LinearExpression &inputExpression);

} // namespace zone_detail
} // namespace plasma
} // namespace lotus

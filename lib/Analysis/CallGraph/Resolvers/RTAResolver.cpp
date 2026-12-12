#include "Analysis/CallGraph/Resolvers/RTAResolver.h"
#include "Analysis/CallGraph/VirtualCallUtils.h"
#include "Analysis/CallGraph/VirtualCallUtils.h"
#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

namespace lotus {

RTAResolver::RTAResolver(const llvm::Module *M, const LLVMVFTableProvider *VTP,
                         const DIBasedTypeHierarchy *TH)
    : CHAResolver(M, VTP, TH) {
  resolveAllocatedCompositeTypes();
}

void RTAResolver::resolveAllocatedCompositeTypes() {
  if (!AllocatedCompositeTypes.empty() || !M) {
    return;
  }
  AllocatedCompositeTypes = collectAllocatedTypes(*M);
  AllocatedTypeSet.reserve(AllocatedCompositeTypes.size());
  for (const auto *Ty : AllocatedCompositeTypes) {
    AllocatedTypeSet.insert(Ty);
  }
}

void RTAResolver::resolveVirtualCall(FunctionSetTy &PossibleTargets,
                                     const llvm::CallBase *CallSite) {
  auto RetrievedVtableIndex = getVFTIndex(CallSite);
  if (!RetrievedVtableIndex.has_value()) {
    return;
  }

  auto VtableIndex = RetrievedVtableIndex.value();
  const auto *ReceiverType = getReceiverType(CallSite);
  if (!ReceiverType || !TH || !VTP) {
    return;
  }

  auto SubTypes = TH->subTypesOf(ReceiverType);
  const size_t NumSubTypes =
      static_cast<size_t>(std::distance(SubTypes.begin(), SubTypes.end()));
  if (NumSubTypes <= AllocatedTypeSet.size()) {
    for (const auto *PossibleType : SubTypes) {
      if (AllocatedTypeSet.count(PossibleType)) {
        if (const auto *Target = getNonPureVirtualVFTEntry(
                PossibleType, VtableIndex, CallSite, *VTP, ReceiverType)) {
          PossibleTargets.insert(Target);
        }
      }
    }
  } else {
    for (const auto *PossibleType : AllocatedCompositeTypes) {
      if (TH->isSubType(ReceiverType, PossibleType)) {
        if (const auto *Target = getNonPureVirtualVFTEntry(
                PossibleType, VtableIndex, CallSite, *VTP, ReceiverType)) {
          PossibleTargets.insert(Target);
        }
      }
    }
  }

  if (PossibleTargets.empty()) {
    for (const auto *FallbackTy : SubTypes) {
      if (const auto *Target = getNonPureVirtualVFTEntry(
              FallbackTy, VtableIndex, CallSite, *VTP, ReceiverType)) {
        PossibleTargets.insert(Target);
      }
    }
  }
}

} // namespace lotus

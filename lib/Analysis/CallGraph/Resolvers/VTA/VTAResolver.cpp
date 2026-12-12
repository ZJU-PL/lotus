#include "Analysis/CallGraph/Resolvers/VTA/VTAResolver.h"
#include "Analysis/CallGraph/Resolvers/RTAResolver.h"
#include "Analysis/CallGraph/VirtualCallUtils.h"
#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"

namespace lotus {

VTAResolver::VTAResolver(const llvm::Module *M, const LLVMVFTableProvider *VTP,
                         std::unique_ptr<Resolver> BaseRes)
    : Resolver(M, VTP), BaseResolver(std::move(BaseRes)) {
  if (!BaseResolver && M && VTP) {
    BaseResolver = std::make_unique<RTAResolver>(M, VTP, nullptr);
  }

  if (M && VTP && BaseResolver) {
    TAG = vta::computeTypeAssignmentGraph(*M, *VTP, *BaseResolver,
                                          &BaseCallCache);
    auto ComputedSCCs = vta::computeSCCs(TAG);
    auto Deps = vta::computeSCCDependencies(TAG, ComputedSCCs);
    // Tarjan's computeSCCs emits components in reverse topological order, so
    // iterating downward is a valid topological order without extra DFS.
    vta::SCCOrder Order;
    Order.SCCIds.reserve(ComputedSCCs.size());
    for (size_t I = ComputedSCCs.size(); I > 0; --I) {
      Order.SCCIds.push_back(static_cast<uint32_t>(I - 1));
    }
    TA = vta::propagateTypes(TAG, ComputedSCCs, Deps, Order);
    SCCs = std::move(ComputedSCCs);
  }
}

VTAResolver::VTAResolver(const llvm::Module *M, const LLVMVFTableProvider *VTP,
                         const CallGraph *BaseCG)
    : VTAResolver(M, VTP,
                  BaseCG ? std::make_unique<PrecomputedResolver>(M, VTP, BaseCG)
                         : nullptr) {}

const Resolver::FunctionSetTy &
VTAResolver::getBaseCallees(const llvm::CallBase *CallSite) {
  static const FunctionSetTy Empty;
  if (!BaseResolver) {
    return Empty;
  }
  auto It = BaseCallCache.find(CallSite);
  if (It != BaseCallCache.end()) {
    return It->second;
  }
  return BaseCallCache
      .try_emplace(CallSite, BaseResolver->resolveIndirectCall(CallSite))
      .first->second;
}

void VTAResolver::resolveVirtualCall(FunctionSetTy &PossibleTargets,
                                     const llvm::CallBase *CallSite) {
  auto RetrievedVtableIndex = getVFTIndex(CallSite);
  if (!RetrievedVtableIndex.has_value()) {
    return;
  }

  auto VtableIndex = RetrievedVtableIndex.value();
  const auto &BaseCallees = getBaseCallees(CallSite);

  auto ReceiverIdx = uint32_t(CallSite->hasStructRetAttr());
  if (CallSite->arg_size() > ReceiverIdx) {
    const auto *Receiver = CallSite->getArgOperand(ReceiverIdx);
    if (auto ReceiverNod = TAG.get({vta::Variable{Receiver}})) {
      if (*ReceiverNod < SCCs.SCCOfNode.size()) {
        auto SCC = SCCs.SCCOfNode[*ReceiverNod];
        const auto *ReceiverType = getReceiverType(CallSite);

        if (SCC < TA.TypesPerSCC.size() && VTP) {
          const auto &Types = TA.TypesPerSCC[SCC];
          for (auto Ty : Types) {
            if (const auto *DITy = Ty.dyn_cast<const llvm::DIType *>()) {
              if (const auto *Fun = getNonPureVirtualVFTEntry(
                      DITy, VtableIndex, CallSite, *VTP, ReceiverType)) {
                if (BaseCallees.empty() || BaseCallees.contains(Fun)) {
                  PossibleTargets.insert(Fun);
                }
              }
            }
          }
        }
      }
    }
  }

  auto *CalledOp = CallSite->getCalledOperand()->stripPointerCastsAndAliases();
  if (auto TNId = TAG.get({vta::Variable{CalledOp}})) {
    if (*TNId < SCCs.SCCOfNode.size()) {
      auto SCC = SCCs.SCCOfNode[*TNId];
      if (SCC < TA.TypesPerSCC.size()) {
        const auto &Types = TA.TypesPerSCC[SCC];
        for (auto Ty : Types) {
          if (const auto *Fun = Ty.dyn_cast<const llvm::Function *>()) {
            if (isConsistentCall(CallSite, Fun) &&
                (BaseCallees.empty() || BaseCallees.contains(Fun))) {
              PossibleTargets.insert(Fun);
            }
          }
        }
      }
    }
  }

  if (PossibleTargets.empty()) {
    PossibleTargets = BaseCallees;
  }
}

void VTAResolver::resolveFunctionPointer(FunctionSetTy &PossibleTargets,
                                         const llvm::CallBase *CallSite) {
  const auto &BaseCallees = getBaseCallees(CallSite);

  auto *CalledOp = CallSite->getCalledOperand()->stripPointerCastsAndAliases();
  if (auto TNId = TAG.get({vta::Variable{CalledOp}})) {
    if (*TNId < SCCs.SCCOfNode.size()) {
      auto SCC = SCCs.SCCOfNode[*TNId];
      if (SCC < TA.TypesPerSCC.size()) {
        const auto &Types = TA.TypesPerSCC[SCC];
        for (auto Ty : Types) {
          if (const auto *Fun = Ty.dyn_cast<const llvm::Function *>()) {
            if (isConsistentCall(CallSite, Fun) &&
                (BaseCallees.empty() || BaseCallees.contains(Fun))) {
              PossibleTargets.insert(Fun);
            }
          }
        }
      }
    }
  }

  if (PossibleTargets.empty()) {
    PossibleTargets = BaseCallees;
  }
}

} // namespace lotus

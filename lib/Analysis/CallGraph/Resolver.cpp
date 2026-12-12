#include "Analysis/CallGraph/Resolver.h"
#include "Analysis/CallGraph/CallGraph.h"
#include "Analysis/CallGraph/Resolvers/CHAResolver.h"
#include "Analysis/CallGraph/Resolvers/FPA/FPAResolver.h"
#include "Analysis/CallGraph/Resolvers/OTFResolver.h"
#include "Analysis/CallGraph/Resolvers/RTAResolver.h"
#include "Analysis/CallGraph/Resolvers/VTA/VTAResolver.h"
#include "Analysis/CallGraph/VirtualCallUtils.h"
#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ErrorHandling.h"

namespace lotus {

namespace {

const llvm::Type *canonicalMatchType(const llvm::Type *Ty) {
  return llvm::isa<llvm::PointerType>(Ty) ? nullptr : Ty;
}

uint64_t sanitizeDenseMapKey(llvm::hash_code Code) {
  uint64_t Val = static_cast<uint64_t>(Code);
  return Val >= (~uint64_t(0) - 1) ? 0 : Val;
}

uint64_t hashFunctionSignature(const llvm::Function *F) {
  llvm::hash_code Code = llvm::hash_combine(
      canonicalMatchType(F->getReturnType()),
      static_cast<uint64_t>(F->arg_size()));
  for (const auto &Param : F->args()) {
    Code = llvm::hash_combine(Code, canonicalMatchType(Param.getType()));
  }
  return sanitizeDenseMapKey(Code);
}

uint64_t hashCallSignature(const llvm::CallBase *CallSite) {
  llvm::hash_code Code = llvm::hash_combine(
      canonicalMatchType(CallSite->getType()),
      static_cast<uint64_t>(CallSite->arg_size()));
  for (const auto &ArgOp : CallSite->args()) {
    Code = llvm::hash_combine(Code, canonicalMatchType(ArgOp->getType()));
  }
  return sanitizeDenseMapKey(Code);
}

} // namespace

const llvm::Function *getNonPureVirtualVFTEntry(
    const llvm::DIType *T, unsigned Idx, const llvm::CallBase *CallSite,
    const LLVMVFTableProvider &VTP, const llvm::DIType *ReceiverType) {
  const auto &Indices = VTP.getVTableIndexInHierarchy(T, ReceiverType);
  if (Indices.empty()) {
    return nullptr;
  }
  auto VTIndex = *Indices.begin();

  if (const auto *VT = VTP.getVFTableOrNull(T, VTIndex)) {
    const auto *Target = VT->getFunction(Idx);
    if (Target &&
        Target->getName() != DIBasedTypeHierarchy::PureVirtualCallName &&
        isConsistentCall(CallSite, Target)) {
      return Target;
    }
  }

  return nullptr;
}

Resolver::Resolver(const llvm::Module *M, const LLVMVFTableProvider *VTP)
    : M(M), VTP(VTP) {}

void Resolver::handlePossibleTargets(const llvm::CallBase *CallSite,
                                     FunctionSetTy &PossibleTargets) {}

auto Resolver::resolveIndirectCall(const llvm::CallBase *CallSite)
    -> FunctionSetTy {
  FunctionSetTy PossibleTargets;
  if (VTP && isVirtualCall(CallSite, *VTP)) {
    resolveVirtualCall(PossibleTargets, CallSite);
  } else {
    resolveFunctionPointer(PossibleTargets, CallSite);
  }
  return PossibleTargets;
}

llvm::ArrayRef<const llvm::Function *> Resolver::getAddressTakenFunctions() {
  if (!AddressTakenFunctions) {
    auto &ATF = AddressTakenFunctions.emplace();
    if (M) {
      ATF.reserve(M->size() / 2);
      for (const auto &F : *M) {
        if (isAddressTakenFunction(&F)) {
          ATF.push_back(&F);
        }
      }
    }
  }

  return *AddressTakenFunctions;
}

void Resolver::ensureAddressTakenIndex() {
  if (AddrTakenIndexBuilt) {
    return;
  }
  auto ATF = getAddressTakenFunctions();
  NonVarArgAddrTakenBySig.reserve(ATF.size());
  for (const auto *F : ATF) {
    if (F->isVarArg()) {
      VarArgAddrTaken.push_back(F);
    } else {
      NonVarArgAddrTakenBySig[hashFunctionSignature(F)].push_back(F);
    }
  }
  AddrTakenIndexBuilt = true;
}

void Resolver::resolveFunctionPointer(FunctionSetTy &PossibleTargets,
                                      const llvm::CallBase *CallSite) {
  ensureAddressTakenIndex();
  auto It = NonVarArgAddrTakenBySig.find(hashCallSignature(CallSite));
  if (It != NonVarArgAddrTakenBySig.end()) {
    for (const auto *F : It->second) {
      if (isConsistentCall(CallSite, F)) {
        PossibleTargets.insert(F);
      }
    }
  }
  for (const auto *F : VarArgAddrTaken) {
    if (isConsistentCall(CallSite, F)) {
      PossibleTargets.insert(F);
    }
  }
}

void PrecomputedResolver::resolveVirtualCall(FunctionSetTy &PossibleTargets,
                                             const llvm::CallBase *CallSite) {
  resolveFunctionPointer(PossibleTargets, CallSite);
}

void PrecomputedResolver::resolveFunctionPointer(
    FunctionSetTy &PossibleTargets, const llvm::CallBase *CallSite) {
  if (BaseCG) {
    auto Callees = BaseCG->getCalleesOfCallAt(CallSite);
    PossibleTargets.insert(Callees.begin(), Callees.end());
  }
}

std::unique_ptr<Resolver>
Resolver::create(CallGraphAnalysisType Ty, const llvm::Module *M,
                 const LLVMVFTableProvider *VTP,
                 const DIBasedTypeHierarchy *TH) {
  switch (Ty) {
  case CallGraphAnalysisType::NORESOLVE:
    return std::make_unique<NOResolver>(M, VTP);
  case CallGraphAnalysisType::CHA:
    return std::make_unique<CHAResolver>(M, VTP, TH);
  case CallGraphAnalysisType::RTA:
    return std::make_unique<RTAResolver>(M, VTP, TH);
  case CallGraphAnalysisType::VTA:
    return std::make_unique<VTAResolver>(M, VTP, std::make_unique<RTAResolver>(M, VTP, TH));
  case CallGraphAnalysisType::OTF:
    return std::make_unique<OTFResolver>(M, VTP, TH);
  case CallGraphAnalysisType::FLTA:
  case CallGraphAnalysisType::MLTA:
  case CallGraphAnalysisType::MLTADF:
  case CallGraphAnalysisType::KELP:
    return std::make_unique<FPAResolver>(M, VTP, Ty);
  case CallGraphAnalysisType::Invalid:
    llvm::report_fatal_error("Invalid callgraph algorithm specified");
  }

  llvm_unreachable("All callgraph algorithms should be handled");
}

} // namespace lotus

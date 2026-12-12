#include "Analysis/CallGraph/Resolvers/OTFResolver.h"
#include "Analysis/CallGraph/Resolvers/RTAResolver.h"
#include "Analysis/CallGraph/VirtualCallUtils.h"
#include "Analysis/TypeHierarchy/DIBasedTypeHierarchy.h"
#include "Analysis/TypeHierarchy/LLVMVFTable.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"

namespace lotus {

std::size_t
OTFResolver::StructFieldKeyHash::operator()(const StructFieldKey &K) const noexcept {
  return static_cast<std::size_t>(
      llvm::hash_combine(K.ElemTy, llvm::hash_combine_range(K.Indices.begin(),
                                                            K.Indices.end())));
}

OTFResolver::OTFResolver(const llvm::Module *M,
                         const LLVMVFTableProvider *VTP,
                         const DIBasedTypeHierarchy *TH,
                         AliasProviderFn ExternalAliasProvider)
    : Resolver(M, VTP), TH(TH),
      ExternalAliasProvider(std::move(ExternalAliasProvider)) {
  initializeIntraProceduralAliases();
}

OTFResolver::~OTFResolver() = default;

RTAResolver *OTFResolver::getOrCreateFallbackRTA() {
  if (!FallbackRTA && M && VTP) {
    FallbackRTA = std::make_unique<RTAResolver>(M, VTP, TH);
  }
  return FallbackRTA.get();
}

uint32_t OTFResolver::getOrCreateNodeId(const llvm::Value *V) {
  auto [It, Inserted] =
      ValToId.try_emplace(V, static_cast<uint32_t>(IdToVal.size()));
  if (!Inserted) {
    return It->second;
  }
  const uint32_t Id = It->second;
  IdToVal.push_back(V);
  Parent.push_back(Id);
  CompSize.push_back(1);
  NextInComp.push_back(Id);
  CompConstants.emplace_back();
  if (const auto *C = llvm::dyn_cast<llvm::Constant>(V)) {
    CompConstants.back().push_back(C);
  }
  return Id;
}

uint32_t OTFResolver::findRoot(uint32_t Id) const {
  while (Parent[Id] != Id) {
    Parent[Id] = Parent[Parent[Id]];
    Id = Parent[Id];
  }
  return Id;
}

void OTFResolver::uniteNodes(uint32_t A, uint32_t B) {
  A = findRoot(A);
  B = findRoot(B);
  if (A == B) {
    return;
  }
  if (CompSize[A] < CompSize[B]) {
    std::swap(A, B);
  }
  Parent[B] = A;
  CompSize[A] += CompSize[B];
  std::swap(NextInComp[A], NextInComp[B]);
  if (!CompConstants[B].empty()) {
    auto &Dst = CompConstants[A];
    auto &Src = CompConstants[B];
    Dst.append(Src.begin(), Src.end());
    Src.clear();
  }
}

void OTFResolver::introduceAlias(const llvm::Value *V1, const llvm::Value *V2) {
  if (!V1 || !V2) {
    return;
  }
  const uint32_t Id1 = getOrCreateNodeId(V1);
  const uint32_t Id2 = getOrCreateNodeId(V2);
  uniteNodes(Id1, Id2);
  const auto *S1 = V1->stripPointerCastsAndAliases();
  if (S1 != V1) {
    uniteNodes(Id1, getOrCreateNodeId(S1));
  }
  const auto *S2 = V2->stripPointerCastsAndAliases();
  if (S2 != V2) {
    uniteNodes(Id2, getOrCreateNodeId(S2));
  }
}

void OTFResolver::initializeIntraProceduralAliases() {
  if (!M) {
    return;
  }

  for (const auto &F : *M) {
    if (F.isDeclaration()) {
      continue;
    }
    for (const auto &I : llvm::instructions(F)) {
      if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        const auto *Val = Store->getValueOperand();
        const auto *Ptr = Store->getPointerOperand();
        if (Val->getType()->isPointerTy()) {
          introduceAlias(Val, Ptr);
        }
      } else if (const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (Load->getType()->isPointerTy()) {
          introduceAlias(&I, Load->getPointerOperand());
        }
      } else if (const auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
        if (Cast->getType()->isPointerTy() &&
            Cast->getOperand(0)->getType()->isPointerTy()) {
          introduceAlias(&I, Cast->getOperand(0));
        }
      } else if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
        if (Phi->getType()->isPointerTy()) {
          for (const auto &Inc : Phi->incoming_values()) {
            introduceAlias(&I, Inc.get());
          }
        }
      } else if (const auto *Select = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        if (Select->getType()->isPointerTy()) {
          introduceAlias(&I, Select->getTrueValue());
          introduceAlias(&I, Select->getFalseValue());
        }
      } else if (const auto *GEP =
                     llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        introduceAlias(&I, GEP->getPointerOperand());
      }
    }
  }
}

void OTFResolver::ensureStructFieldIndex() {
  if (StructFieldIndexBuilt || !M) {
    return;
  }
  StructFieldIndexBuilt = true;

  for (const auto &Glob : M->globals()) {
    if (Glob.hasInitializer()) {
      GlobalsByType[Glob.getValueType()].push_back(&Glob);
    }
  }

  for (const auto &F : *M) {
    if (F.isDeclaration()) {
      continue;
    }
    for (const auto &I : llvm::instructions(F)) {
      const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I);
      if (!Store) {
        continue;
      }
      const auto *StoredFn = llvm::dyn_cast<llvm::Function>(
          Store->getValueOperand()->stripPointerCastsAndAliases());
      if (!StoredFn) {
        continue;
      }
      if (auto ConstAccess =
              getConstGEPFieldAccess(Store->getPointerOperand())) {
        const auto &[StoreBase, StoreIndices, StoreElemTy] = *ConstAccess;
        (void)StoreBase;
        StructFieldKey Key{
            StoreElemTy,
            llvm::SmallVector<uint64_t, 4>(StoreIndices.begin(),
                                           StoreIndices.end())};
        StoredFuncsByField[std::move(Key)].push_back(StoredFn);
      }
    }
  }
}

void OTFResolver::collectAliasConstants(
    const llvm::Value *V, const llvm::Instruction *At,
    llvm::SmallVectorImpl<const llvm::Constant *> &Out) const {
  if (!V) {
    return;
  }

  llvm::SmallDenseSet<uint32_t, 4> VisitedRoots;
  llvm::SmallPtrSet<const llvm::Constant *, 8> SeenConstants;

  auto VisitSeed = [&](const llvm::Value *Node) {
    if (!Node) {
      return;
    }
    auto HandleVal = [&](const llvm::Value *Val) {
      auto It = ValToId.find(Val);
      if (It != ValToId.end()) {
        const uint32_t Root = findRoot(It->second);
        if (VisitedRoots.insert(Root).second) {
          for (const auto *C : CompConstants[Root]) {
            if (SeenConstants.insert(C).second) {
              Out.push_back(C);
            }
          }
        }
      } else if (const auto *C = llvm::dyn_cast<llvm::Constant>(Val)) {
        if (SeenConstants.insert(C).second) {
          Out.push_back(C);
        }
      }
    };
    HandleVal(Node);
    const auto *Stripped = Node->stripPointerCastsAndAliases();
    if (Stripped != Node) {
      HandleVal(Stripped);
    }
  };

  VisitSeed(V);
  if (ExternalAliasProvider) {
    for (const auto *ExtAlias : ExternalAliasProvider(V, At)) {
      VisitSeed(ExtAlias);
    }
  }
}

OTFResolver::AliasSetTy
OTFResolver::getAliasSet(const llvm::Value *V,
                         const llvm::Instruction *At) const {
  AliasSetTy Result;
  if (!V) {
    return Result;
  }

  llvm::SmallDenseSet<uint32_t, 4> VisitedRoots;
  auto VisitSeed = [&](const llvm::Value *Node) {
    if (!Node) {
      return;
    }
    auto HandleVal = [&](const llvm::Value *Val) {
      Result.insert(Val);
      auto It = ValToId.find(Val);
      if (It != ValToId.end()) {
        const uint32_t Root = findRoot(It->second);
        if (VisitedRoots.insert(Root).second) {
          uint32_t Curr = Root;
          do {
            const llvm::Value *Member = IdToVal[Curr];
            Result.insert(Member);
            Curr = NextInComp[Curr];
          } while (Curr != Root);
        }
      }
    };
    HandleVal(Node);
    const auto *Stripped = Node->stripPointerCastsAndAliases();
    if (Stripped != Node) {
      HandleVal(Stripped);
    }
  };

  VisitSeed(V);
  if (ExternalAliasProvider) {
    for (const auto *ExtAlias : ExternalAliasProvider(V, At)) {
      VisitSeed(ExtAlias);
    }
  }

  return Result;
}

const llvm::SmallVector<const llvm::Value *, 2> &
OTFResolver::getCachedPointerReturns(const llvm::Function *F) {
  auto [It, Inserted] = PointerReturnsCache.try_emplace(F);
  if (Inserted) {
    for (const auto &BB : *F) {
      if (const auto *Ret =
              llvm::dyn_cast_or_null<llvm::ReturnInst>(BB.getTerminator())) {
        if (const auto *RetVal = Ret->getReturnValue()) {
          It->second.push_back(RetVal);
        }
      }
    }
  }
  return It->second;
}

const std::vector<const llvm::Function *> &
OTFResolver::getCachedVTableFunctions(const llvm::GlobalVariable *GV) const {
  auto [It, Inserted] = CachedVTableFuncs.try_emplace(GV);
  if (Inserted && GV->hasInitializer()) {
    if (const auto *PCS =
            llvm::dyn_cast<llvm::ConstantStruct>(GV->getInitializer())) {
      It->second = LLVMVFTable::getVFVectorFromIRVTable(*PCS);
    }
  }
  return It->second;
}

const llvm::SmallVector<const llvm::Function *, 4> &
OTFResolver::getCachedGlobalInitFunctions(
    const llvm::GlobalVariable *GV) const {
  auto [It, Inserted] = CachedGlobalInitFuncs.try_emplace(GV);
  if (!Inserted) {
    return It->second;
  }
  if (!GV->hasInitializer()) {
    return It->second;
  }
  const auto *InitCA =
      llvm::dyn_cast<llvm::ConstantAggregate>(GV->getInitializer());
  if (!InitCA) {
    return It->second;
  }

  llvm::SmallVector<const llvm::ConstantAggregate *, 8> Worklist{InitCA};
  llvm::SmallPtrSet<const llvm::ConstantAggregate *, 8> Visited;
  llvm::SmallPtrSet<const llvm::Function *, 8> SeenFuncs;
  while (!Worklist.empty()) {
    const auto *CA = Worklist.pop_back_val();
    if (!Visited.insert(CA).second) {
      continue;
    }
    for (const auto &Op : CA->operands()) {
      if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(Op)) {
        if (CE->getType()->isPointerTy() && CE->isCast()) {
          if (const auto *F =
                  llvm::dyn_cast<llvm::Function>(CE->getOperand(0))) {
            if (SeenFuncs.insert(F).second) {
              It->second.push_back(F);
            }
          }
        }
      }
      if (const auto *F = llvm::dyn_cast<llvm::Function>(Op)) {
        if (SeenFuncs.insert(F).second) {
          It->second.push_back(F);
        }
      } else if (const auto *SubCA =
                     llvm::dyn_cast<llvm::ConstantAggregate>(Op)) {
        Worklist.push_back(SubCA);
      } else if (const auto *SubGV =
                     llvm::dyn_cast<llvm::GlobalVariable>(Op)) {
        if (SubGV->hasInitializer()) {
          if (const auto *GVCA = llvm::dyn_cast<llvm::ConstantAggregate>(
                  SubGV->getInitializer())) {
            Worklist.push_back(GVCA);
          }
        }
      }
    }
  }
  return It->second;
}

void OTFResolver::handlePossibleTargets(const llvm::CallBase *CallSite,
                                        FunctionSetTy &CalleeTargets) {
  for (const auto *CalleeTarget : CalleeTargets) {
    if (!CalleeTarget || CalleeTarget->isDeclaration()) {
      continue;
    }
    if (!HandledEdges.insert(std::make_pair(CallSite, CalleeTarget)).second) {
      continue;
    }

    const unsigned NumArgs = static_cast<unsigned>(
        std::min<size_t>(CallSite->arg_size(), CalleeTarget->arg_size()));
    for (unsigned Idx = 0; Idx < NumArgs; ++Idx) {
      const auto *Actual = CallSite->getArgOperand(Idx);
      const auto *Formal = CalleeTarget->getArg(Idx);
      if (Actual->getType()->isPointerTy() &&
          Formal->getType()->isPointerTy()) {
        introduceAlias(Actual, Formal);
      }
    }

    if (CalleeTarget->getReturnType()->isPointerTy()) {
      for (const auto *RetVal : getCachedPointerReturns(CalleeTarget)) {
        introduceAlias(CallSite, RetVal);
      }
    }
  }
}

void OTFResolver::resolveVirtualCall(FunctionSetTy &PossibleTargets,
                                     const llvm::CallBase *CallSite) {
  auto RetrievedVtableIndex = getVFTIndexAndVT(CallSite);
  if (!RetrievedVtableIndex.has_value()) {
    if (auto *RTA = getOrCreateFallbackRTA()) {
      RTA->resolveVirtualCall(PossibleTargets, CallSite);
    }
    return;
  }

  auto [VtablePtr, VtableIndex] = RetrievedVtableIndex.value();
  llvm::SmallVector<const llvm::Constant *, 8> Constants;
  collectAliasConstants(VtablePtr, CallSite, Constants);

  for (const auto *P : Constants) {
    if (const auto *PGV = llvm::dyn_cast<llvm::GlobalVariable>(P)) {
      if (PGV->hasName() &&
          PGV->getName().startswith(DIBasedTypeHierarchy::VTablePrefix) &&
          PGV->hasInitializer()) {
        const auto &VFs = getCachedVTableFunctions(PGV);
        if (VtableIndex >= VFs.size()) {
          continue;
        }
        const auto *Callee = VFs[VtableIndex];
        if (!Callee || !Callee->hasName() ||
            Callee->getName() == DIBasedTypeHierarchy::PureVirtualCallName ||
            !isConsistentCall(CallSite, Callee)) {
          continue;
        }
        PossibleTargets.insert(Callee);
      }
    }
  }

  if (PossibleTargets.empty()) {
    if (auto *RTA = getOrCreateFallbackRTA()) {
      RTA->resolveVirtualCall(PossibleTargets, CallSite);
    }
  }
}

void OTFResolver::resolveFunctionPointer(FunctionSetTy &PossibleTargets,
                                         const llvm::CallBase *CallSite) {
  if (!CallSite->getCalledOperand()) {
    return;
  }

  if (auto StructVCall = getStructVCallInfo(CallSite)) {
    const auto &[BasePtr, Indices, SourceElemTy] = *StructVCall;
    llvm::SmallVector<const llvm::Constant *, 8> BaseConstants;
    collectAliasConstants(BasePtr, CallSite, BaseConstants);

    for (const auto *BaseAlias : BaseConstants) {
      if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(BaseAlias)) {
        if (GV->hasInitializer()) {
          if (const auto *TargetFn =
                  walkConstInitPath(GV->getInitializer(), Indices)) {
            if (isConsistentCall(CallSite, TargetFn)) {
              PossibleTargets.insert(TargetFn);
            }
          }
        }
      }
    }

    if (M) {
      ensureStructFieldIndex();

      auto GlobIt = GlobalsByType.find(SourceElemTy);
      if (GlobIt != GlobalsByType.end()) {
        for (const auto *Glob : GlobIt->second) {
          if (const auto *TargetFn =
                  walkConstInitPath(Glob->getInitializer(), Indices)) {
            if (isConsistentCall(CallSite, TargetFn)) {
              PossibleTargets.insert(TargetFn);
            }
          }
        }
      }

      StructFieldKey Key{
          SourceElemTy,
          llvm::SmallVector<uint64_t, 4>(Indices.begin(), Indices.end())};
      auto StoreIt = StoredFuncsByField.find(Key);
      if (StoreIt != StoredFuncsByField.end()) {
        for (const auto *StoredFn : StoreIt->second) {
          if (isConsistentCall(CallSite, StoredFn)) {
            PossibleTargets.insert(StoredFn);
          }
        }
      }
    }
  }

  llvm::SmallVector<const llvm::Constant *, 8> Constants;
  collectAliasConstants(CallSite->getCalledOperand(), CallSite, Constants);

  for (const auto *P : Constants) {
    if (const auto *F = llvm::dyn_cast<llvm::Function>(P)) {
      if (isConsistentCall(CallSite, F)) {
        PossibleTargets.insert(F);
      }
      continue;
    }

    if (const auto *GVP = llvm::dyn_cast<llvm::GlobalVariable>(P)) {
      for (const auto *F : getCachedGlobalInitFunctions(GVP)) {
        if (isConsistentCall(CallSite, F)) {
          PossibleTargets.insert(F);
        }
      }
    } else if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(P)) {
      for (const auto &Op : CE->operands()) {
        if (const auto *GVOp = llvm::dyn_cast<llvm::GlobalVariable>(Op)) {
          for (const auto *F : getCachedGlobalInitFunctions(GVOp)) {
            if (isConsistentCall(CallSite, F)) {
              PossibleTargets.insert(F);
            }
          }
        }
      }
    }
  }

  if (PossibleTargets.empty()) {
    Resolver::resolveFunctionPointer(PossibleTargets, CallSite);
  }
}

} // namespace lotus

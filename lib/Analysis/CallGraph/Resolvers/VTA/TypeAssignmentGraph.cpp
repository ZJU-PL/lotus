#include "Analysis/CallGraph/Resolvers/VTA/TypeAssignmentGraph.h"
#include "Analysis/CallGraph/Resolver.h"
#include "Analysis/CallGraph/VirtualCallUtils.h"
#include "Analysis/TypeHierarchy/LLVMVFTableProvider.h"

#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

namespace lotus::vta {

static void printNodeImpl(llvm::raw_ostream &OS, Variable Var) {
  OS << "var-";
  if (Var.Val) {
    if (Var.Val->hasName()) {
      OS << Var.Val->getName();
    } else {
      OS << *Var.Val;
    }
  }
}

static void printNodeImpl(llvm::raw_ostream &OS, Field Fld) {
  OS << "fld-";
  if (Fld.Base) {
    OS << Fld.Base->getName();
  }
  OS << '+' << Fld.ByteOffset;
}

static void printNodeImpl(llvm::raw_ostream &OS, Return Ret) {
  OS << "ret-";
  if (Ret.Fun) {
    OS << Ret.Fun->getName();
  }
}

void printNode(llvm::raw_ostream &OS, const TAGNode &TN) {
  std::visit([&OS](auto Nod) { printNodeImpl(OS, Nod); }, TN.Label);
}

void TypeAssignmentGraph::print(llvm::raw_ostream &OS) const {
  OS << "digraph TAG {\n";
  for (size_t Ctr = 0; Ctr < Nodes.size(); ++Ctr) {
    OS << "  " << Ctr << " [label=\"";
    printNode(OS, Nodes[Ctr]);
    OS << "\"];\n";
  }
  for (size_t Ctr = 0; Ctr < Adj.size(); ++Ctr) {
    for (auto Tgt : Adj[Ctr]) {
      OS << "  " << Ctr << " -> " << Tgt << ";\n";
    }
  }
  OS << "}\n";
}

static void addFields(const llvm::Module &M, TypeAssignmentGraph &TAG,
                      const llvm::DataLayout &DL) {
  size_t PointerSize = DL.getPointerSize();
  llvm::DebugInfoFinder DIF;
  DIF.processModule(M);

  for (const auto *DITy : DIF.types()) {
    if (const auto *CompTy = llvm::dyn_cast_or_null<llvm::DICompositeType>(DITy)) {
      if (CompTy->getTag() == llvm::dwarf::DW_TAG_structure_type ||
          CompTy->getTag() == llvm::dwarf::DW_TAG_class_type) {
        size_t Offset = 0;
        if (auto Elements = CompTy->getElements()) {
          for (const auto *Elem : Elements) {
            if (const auto *Derived = llvm::dyn_cast_or_null<llvm::DIDerivedType>(Elem)) {
              Offset = Derived->getOffsetInBits() / 8;
              TAG.getOrInsert({Field{CompTy, Offset}});
            }
          }
        }
        TAG.getOrInsert({Field{CompTy, SIZE_MAX}});
      }
    }
  }
}

static void addGlobals(const llvm::Module &M, TypeAssignmentGraph &TAG) {
  for (const auto &Glob : M.globals()) {
    if (Glob.getValueType()->isIntOrIntVectorTy() ||
        Glob.getValueType()->isFloatingPointTy()) {
      continue;
    }
    auto GlobName = Glob.getName();
    if (GlobName.startswith("_ZTV") || GlobName.startswith("_ZTI") ||
        GlobName.startswith("_ZTS")) {
      continue;
    }
    TAG.getOrInsert({Variable{&Glob}});
  }
}

static void initializeWithFun(const llvm::Function *Fun, TypeAssignmentGraph &TAG) {
  for (const auto &Param : Fun->args()) {
    TAG.getOrInsert({Variable{&Param}});
  }
  TAG.getOrInsert({Return{Fun}});

  for (const auto &I : llvm::instructions(Fun)) {
    if (I.getType()->isVoidTy() || llvm::isa<llvm::DbgInfoIntrinsic>(&I)) {
      continue;
    }
    if (I.getType()->isPointerTy() || I.getType()->isAggregateType() ||
        llvm::isa<llvm::CastInst>(&I) || llvm::isa<llvm::LoadInst>(&I) ||
        llvm::isa<llvm::PHINode>(&I) || llvm::isa<llvm::CallBase>(&I)) {
      TAG.getOrInsert({Variable{&I}});
    }
  }
}

using GEPCacheTy =
    llvm::DenseMap<const llvm::GetElementPtrInst *, std::optional<TAGNodeId>>;

static std::optional<TAGNodeId>
getGEPNode(const llvm::GetElementPtrInst *GEP, TypeAssignmentGraph &TAG,
           const llvm::DataLayout &DL, GEPCacheTy &GEPCache) {
  auto It = GEPCache.find(GEP);
  if (It != GEPCache.end()) {
    return It->second;
  }

  auto Offs = [&]() -> size_t {
    llvm::APInt Offs(64, 0);
    if (GEP->accumulateConstantOffset(DL, Offs)) {
      return Offs.getZExtValue();
    }
    return SIZE_MAX;
  }();

  std::optional<TAGNodeId> Result = std::nullopt;
  if (auto *VarTy = getVarTypeFromIR(GEP)) {
    if (auto Direct = TAG.get({Field{VarTy, Offs}})) {
      Result = Direct;
    } else {
      Result = TAG.get({Field{VarTy, SIZE_MAX}});
    }
  }
  GEPCache[GEP] = Result;
  return Result;
}

static void handleAlloca(const llvm::AllocaInst *Alloca, TypeAssignmentGraph &TAG,
                         const LLVMVFTableProvider &VTP) {
  auto TNId = TAG.get({Variable{Alloca}});
  if (!TNId) {
    return;
  }

  const auto *VarTy = getVarTypeFromIR(Alloca);
  if (!VarTy) {
    return;
  }
  const auto *CompTy = llvm::dyn_cast_or_null<llvm::DICompositeType>(stripPointerTypes(VarTy));
  if (CompTy && VTP.hasVFTable(CompTy)) {
    TAG.TypeEntryPoints[*TNId].insert(CompTy);
  }
}

static void handleLoad(const llvm::LoadInst *Load, TypeAssignmentGraph &TAG,
                       const llvm::DataLayout &DL, GEPCacheTy &GEPCache) {
  auto To = TAG.get({Variable{Load}});
  if (!To) {
    return;
  }

  auto From = TAG.get({Variable{Load->getPointerOperand()}});
  if (From) {
    TAG.addEdgeRaw(*From, *To);
  }

  if (const auto *GEP =
          llvm::dyn_cast<llvm::GetElementPtrInst>(Load->getPointerOperand())) {
    if (auto GEPNodeId = getGEPNode(GEP, TAG, DL, GEPCache)) {
      TAG.addEdgeRaw(*GEPNodeId, *To);
    }
  }
}

static void handleGEP(const llvm::GetElementPtrInst *GEP,
                      TypeAssignmentGraph &TAG, const llvm::DataLayout &DL,
                      GEPCacheTy &GEPCache) {
  auto To = TAG.get({Variable{GEP}});
  if (!To) {
    return;
  }
  auto From = TAG.get({Variable{GEP->getPointerOperand()}});
  if (From) {
    TAG.addEdgeRaw(*From, *To);
  }

  if (auto GEPNodeId = getGEPNode(GEP, TAG, DL, GEPCache)) {
    TAG.addEdgeRaw(*GEPNodeId, *To);
  }
}

static void handleStore(const llvm::StoreInst *Store, TypeAssignmentGraph &TAG,
                        const llvm::DataLayout &DL, GEPCacheTy &GEPCache) {
  const auto *BaseFn = llvm::dyn_cast_or_null<llvm::Function>(
      Store->getValueOperand()->stripPointerCastsAndAliases());

  if (const auto *GEPDest =
          llvm::dyn_cast<llvm::GetElementPtrInst>(Store->getPointerOperand())) {
    if (auto GEPNodeId = getGEPNode(GEPDest, TAG, DL, GEPCache)) {
      if (BaseFn) {
        TAG.TypeEntryPoints[*GEPNodeId].insert(BaseFn);
      } else {
        auto From = TAG.get({Variable{Store->getValueOperand()}});
        if (From) {
          TAG.addEdgeRaw(*From, *GEPNodeId);
        }
      }
    }
  }

  auto DestId = TAG.get({Variable{Store->getPointerOperand()}});
  if (DestId) {
    if (BaseFn) {
      TAG.TypeEntryPoints[*DestId].insert(BaseFn);
    } else {
      auto From = TAG.get({Variable{Store->getValueOperand()}});
      if (From) {
        TAG.addEdgeRaw(*From, *DestId);
      }
    }
  }
}

static void handlePhi(const llvm::PHINode *Phi, TypeAssignmentGraph &TAG) {
  auto To = TAG.get({Variable{Phi}});
  if (!To) {
    return;
  }
  for (const auto &Inc : Phi->incoming_values()) {
    auto From = TAG.get({Variable{Inc.get()}});
    if (From) {
      TAG.addEdgeRaw(*From, *To);
    }
  }
}

static void handleCall(
    const llvm::CallBase *Call, TypeAssignmentGraph &TAG, Resolver &BaseRes,
    const LLVMVFTableProvider &VTP,
    llvm::DenseMap<const llvm::CallBase *, Resolver::FunctionSetTy>
        *BaseCallCache) {
  auto CSNod = TAG.get({Variable{Call}});

  if (const auto *MDNode = Call->getMetadata("heapallocsite")) {
    if (const auto *CompTy = llvm::dyn_cast_or_null<llvm::DICompositeType>(MDNode)) {
      if (CSNod && (CompTy->getTag() == llvm::dwarf::DW_TAG_structure_type ||
                    CompTy->getTag() == llvm::dwarf::DW_TAG_class_type)) {
        TAG.TypeEntryPoints[*CSNod].insert(CompTy);
      }
    }
  }

  llvm::SmallVector<std::optional<TAGNodeId>, 4> Args;
  llvm::SmallVector<const llvm::Function *, 4> EntryFnArgs;
  Args.reserve(Call->arg_size());
  EntryFnArgs.reserve(Call->arg_size());

  for (const auto &Arg : Call->args()) {
    Args.push_back(TAG.get({Variable{Arg.get()}}));
    EntryFnArgs.push_back(llvm::dyn_cast<llvm::Function>(
        Arg.get()->stripPointerCastsAndAliases()));
  }

  const auto HandleCallTarget = [&](const llvm::Function *Callee) {
    if (Callee->isDeclaration()) {
      return;
    }

    for (const auto &[Param, Arg] : llvm::zip(Callee->args(), Args)) {
      auto ParamNodId = TAG.get({Variable{&Param}});
      if (!ParamNodId) {
        continue;
      }

      if (Param.getArgNo() < EntryFnArgs.size() &&
          EntryFnArgs[Param.getArgNo()]) {
        TAG.TypeEntryPoints[*ParamNodId].insert(EntryFnArgs[Param.getArgNo()]);
      }

      if (Arg.has_value()) {
        TAG.addEdgeRaw(*Arg, *ParamNodId);
      }
    }

    if (CSNod) {
      auto RetNod = TAG.get({Return{Callee}});
      if (RetNod) {
        TAG.addEdgeRaw(*RetNod, *CSNod);
      }
    }
  };

  if (const auto *StaticCallee = llvm::dyn_cast_or_null<llvm::Function>(
          Call->getCalledOperand()->stripPointerCastsAndAliases())) {
    HandleCallTarget(StaticCallee);
  } else {
    auto Callees = BaseRes.resolveIndirectCall(Call);
    for (const auto *Callee : Callees) {
      HandleCallTarget(Callee);
    }
    if (BaseCallCache) {
      (*BaseCallCache)[Call] = std::move(Callees);
    }
  }
}

static void handleReturn(const llvm::ReturnInst *Ret,
                         TypeAssignmentGraph &TAG) {
  auto TNId = TAG.get({Return{Ret->getFunction()}});
  if (!TNId) {
    return;
  }

  if (const auto *RetVal = Ret->getReturnValue()) {
    const auto *Base = RetVal->stripPointerCastsAndAliases();
    if (const auto *RetFun = llvm::dyn_cast<llvm::Function>(Base)) {
      TAG.TypeEntryPoints[*TNId].insert(RetFun);
      return;
    }

    auto From = TAG.get({Variable{Base}});
    if (From) {
      TAG.addEdgeRaw(*From, *TNId);
    }
  }
}

TypeAssignmentGraph computeTypeAssignmentGraph(
    const llvm::Module &M, const LLVMVFTableProvider &VTP, Resolver &BaseRes,
    llvm::DenseMap<const llvm::CallBase *, Resolver::FunctionSetTy>
        *BaseCallCache) {
  TypeAssignmentGraph TAG;
  const auto &DL = M.getDataLayout();

  addFields(M, TAG, DL);
  addGlobals(M, TAG);

  for (const auto &F : M) {
    if (!F.isDeclaration()) {
      initializeWithFun(&F, TAG);
    }
  }

  GEPCacheTy GEPCache;
  for (const auto &F : M) {
    if (F.isDeclaration()) {
      continue;
    }
    for (const auto &I : llvm::instructions(F)) {
      if (llvm::isa<llvm::DbgInfoIntrinsic>(&I)) {
        continue;
      }
      if (const auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        handleAlloca(Alloca, TAG, VTP);
      } else if (const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        handleLoad(Load, TAG, DL, GEPCache);
      } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        handleGEP(GEP, TAG, DL, GEPCache);
      } else if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        handleStore(Store, TAG, DL, GEPCache);
      } else if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
        handlePhi(Phi, TAG);
      } else if (const auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
        auto From = TAG.get({Variable{Cast->getOperand(0)}});
        auto To = TAG.get({Variable{Cast}});
        if (From && To) {
          TAG.addEdgeRaw(*From, *To);
        }
      } else if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
        handleCall(Call, TAG, BaseRes, VTP, BaseCallCache);
      } else if (const auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(&I)) {
        handleReturn(Ret, TAG);
      }
    }
  }

  TAG.deduplicateEdges();
  return TAG;
}

} // namespace lotus::vta

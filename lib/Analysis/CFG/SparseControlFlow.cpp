#include "Analysis/CFG/SparseControlFlow.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"

namespace lotus {

namespace {

bool isNonPointerType(const llvm::Type *Ty) {
  if (const auto *Struct = llvm::dyn_cast<llvm::StructType>(Ty)) {
    for (const auto *ElemTy : Struct->elements()) {
      if (!ElemTy->isSingleValueType() || ElemTy->isVectorTy()) {
        return false;
      }
    }
    return true;
  }
  if (const auto *Vec = llvm::dyn_cast<llvm::VectorType>(Ty)) {
    return !Vec->getElementType()->isPointerTy();
  }
  return Ty->isSingleValueType();
}

bool isNonAddressTakenVariable(
    const llvm::Value *Val,
    llvm::DenseMap<const llvm::Value *, bool> *Cache = nullptr) {
  const auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(Val);
  if (!Alloca) {
    return false;
  }
  if (Cache) {
    auto It = Cache->find(Alloca);
    if (It != Cache->end()) {
      return It->second;
    }
  }
  bool Result = true;
  for (const auto &Use : Alloca->uses()) {
    if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(Use.getUser())) {
      if (Use == Store->getValueOperand()) {
        Result = false;
        break;
      }
    } else if (const auto *Call =
                   llvm::dyn_cast<llvm::CallBase>(Use.getUser())) {
      auto ArgNo = Use.getOperandNo();
      if (Call->paramHasAttr(ArgNo, llvm::Attribute::StructRet)) {
        continue;
      }
      if (Call->paramHasAttr(ArgNo, llvm::Attribute::NoCapture) &&
          isNonPointerType(Call->getType())) {
        continue;
      }
      Result = false;
      break;
    }
  }
  if (Cache) {
    (*Cache)[Alloca] = Result;
  }
  return Result;
}

struct FactQueryInfo {
  const llvm::Value *Val;
  const llvm::Value *Stripped;
  bool IsPointer;
  bool IsGlobal;
  bool IsNonAddrTaken;

  FactQueryInfo(const llvm::Value *V,
                llvm::DenseMap<const llvm::Value *, bool> *Cache)
      : Val(V), Stripped(V ? V->stripPointerCastsAndAliases() : nullptr),
        IsPointer(V && V->getType()->isPointerTy()),
        IsGlobal(V && llvm::isa<llvm::GlobalValue>(V)),
        IsNonAddrTaken(IsPointer && isNonAddressTakenVariable(V, Cache)) {}
};

bool checkMayAliasWithInfo(
    const FactQueryInfo &Info, const llvm::Value *Ptr2,
    const SparseLLVMControlFlow::AliasCheckFn &MayAlias,
    llvm::DenseMap<const llvm::Value *, bool> *Cache) {
  if (Info.Val == Ptr2 ||
      Info.Stripped == Ptr2->stripPointerCastsAndAliases()) {
    return true;
  }
  if (Info.IsNonAddrTaken || isNonAddressTakenVariable(Ptr2, Cache)) {
    return false;
  }
  if (MayAlias) {
    return MayAlias(Info.Val, Ptr2);
  }
  return false;
}

bool shouldKeepInstFast(const llvm::Instruction *Inst,
                        const FactQueryInfo &Info, bool KnownBlockStart,
                        bool CheckBlockStart,
                        const SparseLLVMControlFlow::AliasCheckFn &MayAlias,
                        llvm::DenseMap<const llvm::Value *, bool> *Cache) {
  if (!Inst || !Info.Val) {
    return true;
  }
  if (KnownBlockStart || Inst == Info.Val ||
      SparseLLVMControlFlow::isExitInst(Inst) ||
      (CheckBlockStart && SparseLLVMControlFlow::isStartInst(Inst))) {
    return true;
  }
  if (SparseLLVMControlFlow::isNoopIntrinsic(Inst)) {
    return false;
  }
  if (Info.IsGlobal && llvm::isa<llvm::CallBase>(Inst)) {
    return true;
  }

  for (const auto *Op : Inst->operand_values()) {
    if (Op == Info.Val) {
      return true;
    }
    if (!Info.IsPointer || !Op->getType()->isPointerTy()) {
      continue;
    }
    if (checkMayAliasWithInfo(Info, Op, MayAlias, Cache)) {
      return true;
    }
  }

  return false;
}

void buildSparseCFG(SparseLLVMBasedCFG::vgraph_t &SCFG,
                    const llvm::Function *Fun, const llvm::Value *Val,
                    const SparseLLVMControlFlow::AliasCheckFn &MayAlias,
                    llvm::DenseMap<const llvm::Value *, bool> *Cache) {
  if (!Fun || Fun->isDeclaration() || Fun->empty()) {
    return;
  }

  const auto *Entry = &Fun->getEntryBlock().front();
  if (llvm::isa<llvm::DbgInfoIntrinsic>(Entry)) {
    Entry = Entry->getNextNonDebugInstruction();
  }
  if (!Entry) {
    return;
  }

  const FactQueryInfo Info(Val, Cache);

  struct WorkItem {
    const llvm::Instruction *From;
    const llvm::Instruction *To;
    bool IsBlockStart;
  };
  llvm::SmallVector<WorkItem, 32> WL;

  auto EnqueueSuccs = [&](const llvm::Instruction *Curr,
                          const llvm::Instruction *Node) {
    if (const auto *Next = Node->getNextNonDebugInstruction()) {
      WL.push_back({Curr, Next, false});
      return;
    }
    const auto *BB = Node->getParent();
    if (!BB) {
      return;
    }
    for (const auto *SuccBB : llvm::successors(BB)) {
      const auto *First = &SuccBB->front();
      if (llvm::isa<llvm::DbgInfoIntrinsic>(First)) {
        First = First->getNextNonDebugInstruction();
      }
      if (First) {
        WL.push_back({Curr, First, true});
      }
    }
  };

  EnqueueSuccs(Entry, Entry);

  llvm::SmallDenseSet<const llvm::Instruction *, 32> Handled;

  while (!WL.empty()) {
    auto [From, To, IsBlockStart] = WL.pop_back_val();

    const auto *Curr = From;
    if (shouldKeepInstFast(To, Info, IsBlockStart, false, MayAlias, Cache)) {
      Curr = To;
      auto [It, Inserted] = SCFG.try_emplace(From, To);
      if (!Inserted && It->second != To) {
        It->second = nullptr;
      }
    }

    if (!Handled.insert(To).second) {
      continue;
    }

    EnqueueSuccs(Curr, To);
  }
}

const llvm::Instruction *
advanceToNextUserImpl(const llvm::Instruction *Succ, const llvm::Value *Fact,
                      const SparseLLVMControlFlow::AliasCheckFn &MayAlias,
                      llvm::DenseMap<const llvm::Value *, bool> *Cache) {
  if (!Succ || !Fact) {
    return Succ;
  }
  if (Succ == Fact || SparseLLVMControlFlow::isExitInst(Succ) ||
      SparseLLVMControlFlow::isStartInst(Succ)) {
    return Succ;
  }
  if (llvm::isa<llvm::CallBase>(Succ) &&
      !SparseLLVMControlFlow::isNoopIntrinsic(Succ) &&
      llvm::isa<llvm::GlobalValue>(Fact)) {
    return Succ;
  }

  const FactQueryInfo Info(Fact, Cache);
  const auto *Save = Succ;
  bool IsBlockStart = false;
  while (!shouldKeepInstFast(Succ, Info, IsBlockStart, false, MayAlias,
                             Cache)) {
    const auto *NextSucc = Succ->getNextNonDebugInstruction();
    if (!NextSucc) {
      const auto *Parent = Succ->getParent();
      if (llvm::succ_size(Parent) == 1) {
        const auto *SuccBB = *llvm::succ_begin(Parent);
        Succ = &SuccBB->front();
        if (llvm::isa<llvm::DbgInfoIntrinsic>(Succ)) {
          Succ = Succ->getNextNonDebugInstruction();
        }
        if (Succ != Save && llvm::pred_size(SuccBB) == 1) {
          IsBlockStart = true;
          continue;
        }
        return Succ;
      }
      break;
    }
    Succ = NextSucc;
    IsBlockStart = false;
  }
  return Succ;
}

} // namespace

bool SparseLLVMControlFlow::isStartInst(const llvm::Instruction *Inst) {
  if (!Inst) {
    return false;
  }
  const auto *BB = Inst->getParent();
  if (!BB) {
    return false;
  }
  const auto *First = &BB->front();
  if (llvm::isa<llvm::DbgInfoIntrinsic>(First)) {
    First = First->getNextNonDebugInstruction();
  }
  return Inst == First;
}

bool SparseLLVMControlFlow::isExitInst(const llvm::Instruction *Inst) {
  return Inst &&
         (llvm::isa<llvm::ReturnInst>(Inst) ||
          llvm::isa<llvm::ResumeInst>(Inst) ||
          llvm::isa<llvm::UnreachableInst>(Inst));
}

bool SparseLLVMControlFlow::isNoopIntrinsic(const llvm::Instruction *Inst) {
  if (!Inst) {
    return false;
  }
  if (llvm::isa<llvm::DbgInfoIntrinsic>(Inst)) {
    return true;
  }
  const auto *II = llvm::dyn_cast<llvm::IntrinsicInst>(Inst);
  return II && II->isAssumeLikeIntrinsic() && II->getType()->isVoidTy();
}

llvm::SmallVector<const llvm::Instruction *, 2>
SparseLLVMControlFlow::getNormalSuccsOf(const llvm::Instruction *Inst) {
  llvm::SmallVector<const llvm::Instruction *, 2> Succs;
  if (!Inst) {
    return Succs;
  }

  if (const auto *Next = Inst->getNextNonDebugInstruction()) {
    Succs.push_back(Next);
    return Succs;
  }

  const auto *BB = Inst->getParent();
  if (!BB) {
    return Succs;
  }

  for (const auto *SuccBB : llvm::successors(BB)) {
    const auto *First = &SuccBB->front();
    if (llvm::isa<llvm::DbgInfoIntrinsic>(First)) {
      First = First->getNextNonDebugInstruction();
    }
    if (First) {
      Succs.push_back(First);
    }
  }

  return Succs;
}

bool SparseLLVMControlFlow::shouldKeepInst(const llvm::Instruction *Inst,
                                           const llvm::Value *Val,
                                           const AliasCheckFn &MayAlias) {
  const FactQueryInfo Info(Val, nullptr);
  return shouldKeepInstFast(Inst, Info, false, true, MayAlias, nullptr);
}

const llvm::Instruction *
SparseLLVMControlFlow::advanceToNextUser(const llvm::Instruction *Succ,
                                         const llvm::Value *Fact,
                                         const AliasCheckFn &MayAlias) {
  return advanceToNextUserImpl(Succ, Fact, MayAlias, nullptr);
}

SparseLLVMBasedICFG::SparseLLVMBasedICFG(const CallGraph *CG,
                                         AliasCheckFn MayAlias)
    : CG(CG), MayAlias(std::move(MayAlias)) {}

const SparseLLVMBasedCFG &
SparseLLVMBasedICFG::getSparseCFG(const llvm::Function *Fun,
                                  const llvm::Value *Val) const {
  auto &Slot = Cache[std::make_pair(Fun, Val)];
  if (!Slot) {
    Slot = std::make_unique<SparseLLVMBasedCFG>();
    buildSparseCFG(Slot->VGraph, Fun, Val, MayAlias, &NonAddrTakenCache);
  }
  return *Slot;
}

const llvm::Instruction *
SparseLLVMBasedICFG::advanceToNextUser(const llvm::Instruction *Succ,
                                       const llvm::Value *Fact) const {
  return advanceToNextUserImpl(Succ, Fact, MayAlias, &NonAddrTakenCache);
}

llvm::SmallVector<const llvm::Instruction *, 2>
SparseLLVMBasedICFG::getSparseSuccsOf(const llvm::Instruction *Inst,
                                      const llvm::Value *Fact) const {
  llvm::SmallVector<const llvm::Instruction *, 2> Result;
  if (!Inst) {
    return Result;
  }

  if (Fact) {
    const auto &SCFG = getSparseCFG(Inst->getFunction(), Fact);
    if (const auto *UniqueNext = SCFG.nextUserOrNull(Inst)) {
      Result.push_back(UniqueNext);
      return Result;
    }
  }

  for (const auto *Succ : SparseLLVMControlFlow::getNormalSuccsOf(Inst)) {
    if (Fact) {
      Result.push_back(advanceToNextUser(Succ, Fact));
    } else {
      Result.push_back(Succ);
    }
  }
  return Result;
}

} // namespace lotus

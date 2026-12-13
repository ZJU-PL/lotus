#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"

#include "Optimization/Prefetch/PrefetchHints.h"

#include <algorithm>

namespace llvm {

bool SWPrefetchingLLVMPass::InjectPrefechesOnePhiPartTwo(
    Instruction *I, LoopInfo &LI, Instruction *Phi,
    SmallVector<Instruction *, 20> &DepInstrs, int64_t prefetchDist) {
  bool nonCanonical = false;
  Instruction *phi = Phi;
  SmallDenseMap<Instruction *, Value *, 32> Transforms;
  IRBuilder<> Builder(I);
  LLVMContext &Ctx = I->getFunction()->getParent()->getContext();

  Loop *curLoop = LI.getLoopFor(phi->getParent());
  Value *EndCond = getLoopEndCondxxx(curLoop);
  PHINode *CanonIV = nullptr;
  bool CheckedCanonIV = false;
  auto getCanonIV = [&]() -> PHINode * {
    if (!CheckedCanonIV) {
      CanonIV = getCanonicalishInductionVariable(curLoop);
      CheckedCanonIV = true;
    }
    return CanonIV;
  };

  if (!EndCond) {
    SmallVector<Instruction *, 4> DepPhiInsts;
    SmallPtrSet<Instruction *, 32> DepInstrSet;
    bool HasNullDep = false;
    bool BuiltDepSet = false;
    const size_t OrigSize = DepInstrs.size();
    for (size_t i = 0; i < OrigSize; ++i) {
      Instruction *curDep = DepInstrs[i];
      if (curDep != phi)
        continue;

      if (BasicBlock *B = curLoop->getExitingBlock()) {
        for (Instruction &J : llvm::reverse(*B)) {
          auto *CI = dyn_cast<CmpInst>(&J);
          if (!CI)
            continue;
          DepPhiInsts.push_back(CI);
          for (Value *Op : CI->operands()) {
            if (auto *OPInstr = dyn_cast<Instruction>(Op))
              DepPhiInsts.push_back(OPInstr);
          }
        }
      }
      if (curDep == getCanonIV()) {
        Instruction *NewInstr = dyn_cast<Instruction>(Builder.CreateAdd(
            curDep,
            curDep->getType()->isIntegerTy(64)
                ? ConstantInt::get(Type::getInt64Ty(Ctx), prefetchDist)
                : ConstantInt::get(Type::getInt32Ty(Ctx), prefetchDist)));
        Transforms.try_emplace(curDep, NewInstr);
        if (!BuiltDepSet) {
          for (Instruction *D : DepInstrs) {
            if (D)
              DepInstrSet.insert(D);
            else
              HasNullDep = true;
          }
          BuiltDepSet = true;
        }
        for (Instruction *s : DepPhiInsts) {
          DepInstrs.push_back(s);
          if (s)
            DepInstrSet.insert(s);
          else
            HasNullDep = true;
        }
        for (Instruction *s : DepPhiInsts) {
          for (Value *ops : s->operands()) {
            Instruction *m = dyn_cast<Instruction>(ops);
            bool Present = m ? (DepInstrSet.count(m) != 0) : HasNullDep;
            if (!Present && !isa<ConstantInt>(ops)) {
              DepInstrs.push_back(m);
              if (m)
                DepInstrSet.insert(m);
              else
                HasNullDep = true;
            }
          }
        }
      }
    }
  } else {
    for (Instruction *curDep : DepInstrs) {
      if (Transforms.count(curDep))
        continue;
      if (curDep != phi)
        continue;
      if (curDep == getCanonIV()) {
        Instruction *IncInstr = GetIncomingValue(curLoop, phi);
        ConstantInt *UpdateInd = getValueAddedToIndVar(curLoop, IncInstr);
        Instruction *mod = nullptr;
        if (UpdateInd->isNegative()) {
          int64_t curprefetchDist = 0 - prefetchDist;
          Instruction *NewInstr = dyn_cast<Instruction>(Builder.CreateAdd(
              curDep, curDep->getType()->isIntegerTy(64)
                          ? ConstantInt::get(Type::getInt64Ty(Ctx),
                                             curprefetchDist)
                          : ConstantInt::get(Type::getInt32Ty(Ctx),
                                             curprefetchDist)));
          if (EndCond->getType() != NewInstr->getType()) {
            Instruction *cast = CastInst::CreateIntegerCast(
                EndCond, NewInstr->getType(), true);
            Builder.Insert(cast);
            Value *cmp = Builder.CreateICmp(CmpInst::ICMP_SGT, cast, NewInstr);
            mod = dyn_cast<Instruction>(
                Builder.CreateSelect(cmp, cast, NewInstr));
          } else {
            Value *cmp =
                Builder.CreateICmp(CmpInst::ICMP_SGT, EndCond, NewInstr);
            mod = dyn_cast<Instruction>(
                Builder.CreateSelect(cmp, EndCond, NewInstr));
          }
          (void)mod;
          Transforms.try_emplace(curDep, NewInstr);
        } else {
          Instruction *NewInstr = dyn_cast<Instruction>(Builder.CreateAdd(
              curDep,
              curDep->getType()->isIntegerTy(64)
                  ? ConstantInt::get(Type::getInt64Ty(Ctx), prefetchDist)
                  : ConstantInt::get(Type::getInt32Ty(Ctx), prefetchDist)));
          if (EndCond->getType() != NewInstr->getType()) {
            Instruction *cast = CastInst::CreateIntegerCast(
                EndCond, NewInstr->getType(), true);
            Builder.Insert(cast);
            Value *cmp = Builder.CreateICmp(CmpInst::ICMP_SLT, cast, NewInstr);
            mod = dyn_cast<Instruction>(
                Builder.CreateSelect(cmp, cast, NewInstr));
          } else {
            Value *cmp =
                Builder.CreateICmp(CmpInst::ICMP_SLT, EndCond, NewInstr);
            mod = dyn_cast<Instruction>(
                Builder.CreateSelect(cmp, EndCond, NewInstr));
          }
          Transforms.try_emplace(curDep, mod);
        }
      } else {
        nonCanonical = true;
      }
    }
  }

  if (nonCanonical) {
    GetElementPtrInst *newPhi =
        dyn_cast<GetElementPtrInst>(Builder.CreateInBoundsGEP(
            phi->getType(), phi,
            phi->getType()->isIntegerTy(64)
                ? ConstantInt::get(Type::getInt64Ty(Ctx), prefetchDist)
                : ConstantInt::get(Type::getInt32Ty(Ctx), prefetchDist)));
    Transforms.try_emplace(phi, newPhi);
  }

  for (int index = static_cast<int>(DepInstrs.size()) - 1; index >= 0;
       --index) {
    Instruction *curDep = DepInstrs[index];
    if (!isa<PHINode>(curDep)) {
      Instruction *NewInstr = curDep->clone();
      Use *OpListNewInstr = NewInstr->getOperandList();
      const unsigned NumOps = NewInstr->getNumOperands();
      for (unsigned operandIndex = 0; operandIndex < NumOps; ++operandIndex) {
        if (auto *opIsInstr =
                dyn_cast<Instruction>(OpListNewInstr[operandIndex].get())) {
          auto It = Transforms.find(opIsInstr);
          if (It != Transforms.end())
            NewInstr->setOperand(operandIndex, It->second);
        }
      }
      NewInstr->insertBefore(I);
      Transforms.try_emplace(curDep, NewInstr);
    }
  }

  Type *I8Ptr = Type::getInt8PtrTy(Ctx);
  Type *I32 = Type::getInt32Ty(Ctx);
  Function *PrefetchFunc = Intrinsic::getDeclaration(
      I->getFunction()->getParent(), Intrinsic::prefetch, I8Ptr);
  Instruction *oldGep = dyn_cast<Instruction>(I->getOperand(0));
  Instruction *gep = dyn_cast<Instruction>(Transforms.lookup(oldGep));
  Instruction *cast = dyn_cast<Instruction>(Builder.CreateBitCast(gep, I8Ptr));
  Value *ar[] = {cast, ConstantInt::get(I32, 0), ConstantInt::get(I32, 3),
                 ConstantInt::get(I32, 1)};
  CallInst *call = CallInst::Create(PrefetchFunc, ar);
  call->insertBefore(I);
  return true;
}

bool SWPrefetchingLLVMPass::InjectPrefechesOnePhiPartOne(
    Instruction *I, LoopInfo &LI, SmallVector<Instruction *, 10> &Phi,
    SmallVector<Instruction *, 10> &CapturedLoads,
    SmallVector<Instruction *, 20> &DepInstrs, int64_t prefetchDist,
    bool ItIsIndirectLoad) {
  bool done = false;
  Instruction *phi = nullptr;
  SmallVector<Instruction *, 10> DependentLoadsToCurLoadx;
  SmallVector<Instruction *, 20> DependentInstrsToCurLoadx;
  SmallVector<Instruction *, 10> DependentPhisx;

  (void)Phi;
  (void)CapturedLoads;
  (void)ItIsIndirectLoad;

  if (IsDep(I, LI, phi, DependentLoadsToCurLoadx, DependentInstrsToCurLoadx,
            DependentPhisx)) {
    Instruction *SearchPhi = nullptr;
    SmallVector<Instruction *, 10> SearchLoads;
    SmallVector<Instruction *, 20> SearchInstrs;
    SmallVector<Instruction *, 10> SearchPhis;
    for (int index = static_cast<int>(DependentLoadsToCurLoadx.size()) - 1;
         index >= 0; --index) {
      if (IsDep(DependentLoadsToCurLoadx[index], LI, SearchPhi, SearchLoads,
                SearchInstrs, SearchPhis)) {
        if (DependentPhisx[0] == SearchPhis[0]) {
          if (InjectPrefechesOnePhiPartTwo(I, LI, DependentPhisx[0],
                                           DependentInstrsToCurLoadx,
                                           prefetchDist)) {
            done = true;
          }
          if (InjectPrefechesOnePhiPartTwo(DependentLoadsToCurLoadx[index], LI,
                                           SearchPhis[0], SearchInstrs,
                                           prefetchDist * 2)) {
            done = true;
          }
        }
      }
    }
  }
  return done;
}

} // namespace llvm

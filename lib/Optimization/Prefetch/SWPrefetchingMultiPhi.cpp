#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/Transforms/Utils/ValueMapper.h"

#include "Optimization/Prefetch/PrefetchHints.h"

#include <algorithm>
#include <vector>

namespace llvm {

namespace {

static inline void
remapInstructionOperands(Instruction *NewInstr,
                         const SmallDenseMap<Instruction *, Value *, 32> &Map) {
  Use *OpList = NewInstr->getOperandList();
  const unsigned NumOps = NewInstr->getNumOperands();
  for (unsigned idx = 0; idx < NumOps; ++idx) {
    if (auto *OpInst = dyn_cast<Instruction>(OpList[idx].get())) {
      auto It = Map.find(OpInst);
      if (It != Map.end())
        NewInstr->setOperand(idx, It->second);
    }
  }
}

} // namespace

bool SWPrefetchingLLVMPass::InjectPrefeches(
    Instruction *curLoad, LoopInfo &LI,
    SmallVector<Instruction *, 10> &CapturedPhis,
    SmallVector<Instruction *, 10> &CapturedLoads,
    SmallVector<Instruction *, 20> &CapturedInstrs, int64_t prefetchDist,
    bool ItIsIndirectLoad) {
  Loop *curLoadLoop = LI.getLoopFor(curLoad->getParent());
  Loop *IndirectLoadLoop = nullptr;
  if (ItIsIndirectLoad) {
    IndirectLoad = curLoad;
    IndirectLoads = CapturedLoads;
    IndirectInstrs = CapturedInstrs;
    IndirectPhis = CapturedPhis;
    IndirectPrefetchDist = prefetchDist;
    IndirectLoadLoop = curLoadLoop;
  }

  bool done = false;
  bool PrefetchGetElem = false;
  Instruction *phi = nullptr;
  bool donePrefetchingForPhi = false;
  LLVMContext &Ctx = curLoad->getFunction()->getParent()->getContext();

  if (CapturedPhis.size() == 1) {
    phi = CapturedPhis[0];
    SmallDenseMap<Instruction *, Value *, 32> Transforms;
    IRBuilder<> Builder(curLoad);
    Loop *PhiLoop = LI.getLoopFor(phi->getParent());

    for (Instruction *curDep : CapturedInstrs) {
      if (Transforms.count(curDep))
        continue;
      if (curDep != phi)
        continue;
      if (PhiLoop != curLoadLoop)
        continue;
      if (!CheckLoopCond(PhiLoop))
        return done;

      Instruction *IncInstr = GetIncomingValue(PhiLoop, phi);
      if (!IncInstr)
        continue;

      if (IncInstr->getOpcode() == Instruction::Add &&
          IncInstr->getOperand(0) == phi) {
        errs() << "ADD\n";
        Instruction *NewInstr = nullptr;
        Instruction *mod = nullptr;
        if (isa<ConstantInt>(IncInstr->getOperand(1))) {
          if (CmpInst *compareInstr = getCompareInstrADD(PhiLoop, IncInstr)) {
            Value *EndCond = nullptr;
            bool Changed = false;
            if (PhiLoop->makeLoopInvariant(compareInstr->getOperand(0),
                                           Changed)) {
              EndCond = compareInstr->getOperand(0);
            }
            if (PhiLoop->makeLoopInvariant(compareInstr->getOperand(1),
                                           Changed)) {
              EndCond = compareInstr->getOperand(1);
            }
            if (ConstantInt *UpdateInd =
                    getValueAddedToIndVar(PhiLoop, IncInstr)) {
              if (UpdateInd->isNegative()) {
                int64_t curPrefetchDist = 0 - prefetchDist;
                NewInstr = dyn_cast<Instruction>(Builder.CreateAdd(
                    curDep, curDep->getType()->isIntegerTy(64)
                                ? ConstantInt::get(Type::getInt64Ty(Ctx),
                                                   curPrefetchDist)
                                : ConstantInt::get(Type::getInt32Ty(Ctx),
                                                   curPrefetchDist)));

                if (EndCond != nullptr) {
                  if (EndCond->getType() != NewInstr->getType()) {
                    Instruction *cast = CastInst::CreateIntegerCast(
                        EndCond, NewInstr->getType(), true);
                    Builder.Insert(cast);
                    Value *cmp =
                        Builder.CreateICmp(CmpInst::ICMP_SGT, cast, NewInstr);
                    mod = dyn_cast<Instruction>(
                        Builder.CreateSelect(cmp, cast, NewInstr));
                  } else {
                    Value *cmp = Builder.CreateICmp(CmpInst::ICMP_SGT, EndCond,
                                                    NewInstr);
                    mod = dyn_cast<Instruction>(
                        Builder.CreateSelect(cmp, EndCond, NewInstr));
                  }
                }
                (void)mod;
                Transforms.try_emplace(curDep, NewInstr);
                donePrefetchingForPhi = true;
              } else {
                NewInstr = dyn_cast<Instruction>(Builder.CreateAdd(
                    curDep, curDep->getType()->isIntegerTy(64)
                                ? ConstantInt::get(Type::getInt64Ty(Ctx),
                                                   prefetchDist)
                                : ConstantInt::get(Type::getInt32Ty(Ctx),
                                                   prefetchDist)));
                if (EndCond != nullptr) {
                  if (EndCond->getType() != NewInstr->getType()) {
                    Instruction *cast = CastInst::CreateIntegerCast(
                        EndCond, NewInstr->getType(), true);
                    Builder.Insert(cast);
                    Value *cmp =
                        Builder.CreateICmp(CmpInst::ICMP_SLT, cast, NewInstr);
                    mod = dyn_cast<Instruction>(
                        Builder.CreateSelect(cmp, cast, NewInstr));
                  } else {
                    Value *cmp = Builder.CreateICmp(CmpInst::ICMP_SLT, EndCond,
                                                    NewInstr);
                    mod = dyn_cast<Instruction>(
                        Builder.CreateSelect(cmp, EndCond, NewInstr));
                  }
                  Transforms.try_emplace(curDep, mod);
                } else {
                  Transforms.try_emplace(curDep, NewInstr);
                }
                donePrefetchingForPhi = true;
              }
            }
          }
        }
      }
      if (IncInstr->getOpcode() == Instruction::Mul &&
          IncInstr->getOperand(0) == phi) {
        errs() << "Mul\n";
      }

      if (IncInstr->getOpcode() == Instruction::GetElementPtr &&
          IncInstr->getOperand(0) == phi) {
        GetElementPtrInst *NewInstr = nullptr;
        SmallVector<Instruction *, 10> NextPhiDependencies;
        NextPhiDependencies.push_back(IncInstr);
        if (isa<ConstantInt>(IncInstr->getOperand(1))) {
          if (CmpInst *compareInstr =
                  getCompareInstrGetElememntPtr(PhiLoop, IncInstr)) {
            Value *EndCond = nullptr;
            bool Changed = false;
            if (PhiLoop->makeLoopInvariant(compareInstr->getOperand(0),
                                           Changed)) {
              EndCond = compareInstr->getOperand(0);
              NextPhiDependencies.push_back(
                  dyn_cast<Instruction>(compareInstr->getOperand(0)));
            } else if (PhiLoop->makeLoopInvariant(compareInstr->getOperand(1),
                                                  Changed)) {
              EndCond = compareInstr->getOperand(1);
              NextPhiDependencies.push_back(
                  dyn_cast<Instruction>(compareInstr->getOperand(1)));
            } else if (compareInstr->getOperand(1) != IncInstr &&
                       compareInstr->getOperand(0) == IncInstr) {
              EndCond = compareInstr->getOperand(1);
              NextPhiDependencies.push_back(
                  dyn_cast<Instruction>(compareInstr->getOperand(1)));
            } else if (compareInstr->getOperand(0) != IncInstr &&
                       compareInstr->getOperand(0) == IncInstr) {
              EndCond = compareInstr->getOperand(0);
              NextPhiDependencies.push_back(
                  dyn_cast<Instruction>(compareInstr->getOperand(0)));
            }

            (void)EndCond;
            NextPhiDependencies.push_back(compareInstr);
            getValueAddedToIndVar(PhiLoop, IncInstr);
            for (Instruction *Dep : NextPhiDependencies) {
              if (Dep && Dep->getOpcode() == Instruction::GetElementPtr) {
                if (Dep->getOperand(0) == curDep ||
                    Dep->getOperand(1) == curDep) {
                  NewInstr =
                      dyn_cast<GetElementPtrInst>(Builder.CreateInBoundsGEP(
                          curDep->getType(), curDep,
                          curDep->getType()->isIntegerTy(64)
                              ? ConstantInt::get(Type::getInt64Ty(Ctx),
                                                 prefetchDist)
                              : ConstantInt::get(Type::getInt32Ty(Ctx),
                                                 prefetchDist)));
                  Transforms.try_emplace(curDep, NewInstr);
                  donePrefetchingForPhi = true;
                  PrefetchGetElem = true;
                }
              }
            }
          } else {
            NewInstr = dyn_cast<GetElementPtrInst>(Builder.CreateInBoundsGEP(
                phi->getType(), phi,
                ConstantInt::get(Type::getInt64Ty(Ctx), prefetchDist)));
            Transforms.try_emplace(phi, NewInstr);
            donePrefetchingForPhi = true;
            PrefetchGetElem = true;
          }
        }
      }
    }

    if (donePrefetchingForPhi) {
      for (int index = static_cast<int>(CapturedInstrs.size()) - 1; index >= 0;
           --index) {
        Instruction *curDep = CapturedInstrs[index];
        if (!isa<PHINode>(curDep)) {
          Instruction *NewInstr = curDep->clone();
          remapInstructionOperands(NewInstr, Transforms);
          NewInstr->insertBefore(curLoad);
          Transforms.try_emplace(curDep, NewInstr);
        }
      }

      Type *I32 = Type::getInt32Ty(Ctx);
      Instruction *oldGep = dyn_cast<Instruction>(curLoad->getOperand(0));
      Instruction *gep = dyn_cast<Instruction>(Transforms.lookup(oldGep));
      if (!PrefetchGetElem) {
        Type *I8Ptr = Type::getInt8PtrTy(Ctx);
        Function *PrefetchFunc = Intrinsic::getDeclaration(
            curLoad->getFunction()->getParent(), Intrinsic::prefetch, I8Ptr);
        Instruction *cast =
            dyn_cast<Instruction>(Builder.CreateBitCast(gep, I8Ptr));
        Value *ar[] = {cast, ConstantInt::get(I32, 0), ConstantInt::get(I32, 3),
                       ConstantInt::get(I32, 1)};
        CallInst *call = CallInst::Create(PrefetchFunc, ar);
        call->insertBefore(curLoad);
      } else {
        Function *PrefetchFunc = Intrinsic::getDeclaration(
            curLoad->getFunction()->getParent(), Intrinsic::prefetch,
            curLoad->getOperand(0)->getType());
        Value *ar[] = {gep, ConstantInt::get(I32, 0), ConstantInt::get(I32, 3),
                       ConstantInt::get(I32, 1)};
        CallInst *call = CallInst::Create(PrefetchFunc, ar);
        call->insertBefore(curLoad);
      }

      if (!IndirectLoads.empty() && IndirectLoadLoop != nullptr) {
        SmallPtrSet<Instruction *, 16> IndirectPhiSet(IndirectPhis.begin(),
                                                      IndirectPhis.end());
        SmallPtrSet<Instruction *, 32> IndirectInstrSet(IndirectInstrs.begin(),
                                                        IndirectInstrs.end());
        for (size_t index = 0; index < IndirectLoads.size(); ++index) {
          Instruction *curStrideLoad = IndirectLoads[index];
          Loop *curStrideLoadLoop = LI.getLoopFor(curStrideLoad->getParent());
          if (curStrideLoadLoop != IndirectLoadLoop)
            continue;
          Instruction *StridePhi = nullptr;
          SmallVector<Instruction *, 10> StrideLoads;
          SmallVector<Instruction *, 20> StrideInstrs;
          SmallVector<Instruction *, 10> StridePhis;
          if (!SearchAlgorithm(curStrideLoad, LI, StridePhi, StrideLoads,
                               StrideInstrs, StridePhis))
            continue;
          for (size_t i = 0; i < StridePhis.size(); ++i)
            StrideInstrs.push_back(StridePhis[StridePhis.size() - 1 - i]);
          bool AllPhisFound = llvm::all_of(StridePhis, [&](Instruction *P) {
            return IndirectPhiSet.count(P) != 0;
          });
          bool AllInstrsFound =
              AllPhisFound &&
              llvm::all_of(StrideInstrs, [&](Instruction *Ins) {
                return IndirectInstrSet.count(Ins) != 0;
              });
          if (AllInstrsFound) {
            int64_t StridePrefetchDist = IndirectPrefetchDist * (index + 2);
            if (InjectPrefeches(curStrideLoad, LI, StridePhis, StrideLoads,
                                StrideInstrs, StridePrefetchDist, false)) {
              done = true;
            }
          }
        }
      }

      done = true;
    }
  } else {
    if (prefetchDist > 1000) {
      prefetchDist = prefetchDist / 1000;
      SmallVector<Instruction *, 16> new_instructions;
      ValueToValueMapTy vmap;
      SmallDenseMap<Instruction *, Value *, 32> Transforms;
      SmallPtrSet<Value *, 16> CapturedPhiSet(CapturedPhis.begin(),
                                              CapturedPhis.end());
      Instruction *last = nullptr;

      for (Instruction *p : CapturedPhis) {
        Loop *curPLoop = LI.getLoopFor(p->getParent());
        if (curPLoop == curLoadLoop)
          continue;
        phi = p;
        BasicBlock *PEB = curPLoop->getExitingBlock();
        if (!PEB)
          continue;

        SmallVector<Instruction *, 8> DepPhiInsts;
        bool CIexist = llvm::any_of(
            *PEB, [](const Instruction &J) { return isa<CmpInst>(J); });
        if (CIexist) {
          for (Instruction &J : *PEB) {
            if (!isa<BranchInst>(J) && !isa<CallInst>(J) && !isa<PHINode>(J))
              DepPhiInsts.push_back(&J);
          }
        }

        if (!DepPhiInsts.empty()) {
          Instruction *insertPt = phi->getParent()->getFirstNonPHIOrDbg();
          for (Instruction *inst : DepPhiInsts) {
            auto *new_inst = inst->clone();
            if (new_inst->getOpcode() == Instruction::Add) {
              Value *val = new_inst->getOperand(0)->getType()->isIntegerTy(64)
                               ? ConstantInt::get(Type::getInt64Ty(Ctx),
                                                  prefetchDist)
                               : ConstantInt::get(Type::getInt32Ty(Ctx),
                                                  prefetchDist);
              new_inst->setOperand(1, val);
            }
            new_inst->insertBefore(insertPt);
            new_instructions.push_back(new_inst);
            vmap[inst] = new_inst;
            last = new_inst;
            insertPt = new_inst->getNextNode();
          }

          for (Instruction *i : new_instructions) {
            RemapInstruction(i, vmap,
                             RF_NoModuleLevelChanges | RF_IgnoreMissingLocals);
          }
        }

        IRBuilder<> Builder(last->getNextNode());
        Instruction *NewInstr = dyn_cast<Instruction>(Builder.CreateAdd(
            phi, phi->getType()->isIntegerTy(64)
                     ? ConstantInt::get(Type::getInt64Ty(Ctx), prefetchDist)
                     : ConstantInt::get(Type::getInt32Ty(Ctx), prefetchDist)));
        Transforms.try_emplace(phi, NewInstr);
        Instruction *x = NewInstr;

        Instruction *SLoad = nullptr;
        for (int index = static_cast<int>(CapturedInstrs.size()) - 1;
             index >= 0; --index) {
          Instruction *CI = CapturedInstrs[index];
          if (curLoadLoop == LI.getLoopFor(CI->getParent()) &&
              isa<LoadInst>(CI)) {
            SLoad = CI;
          }
        }

        SmallVector<Instruction *, 20> SInstrs;
        if (SLoad) {
          Instruction *Sphi = nullptr;
          SmallVector<Instruction *, 10> SLoads;
          SmallVector<Instruction *, 10> SPhis;
          if (SearchAlgorithm(SLoad, LI, Sphi, SLoads, SInstrs, SPhis)) {
            for (size_t i = 0; i < SPhis.size(); ++i)
              SInstrs.push_back(SPhis[SPhis.size() - 1 - i]);
          }
        }

        const SmallVector<Instruction *, 20> &InstrsToInsert =
            SLoad ? SInstrs : CapturedInstrs;
        int start_index = 0;
        for (int index = static_cast<int>(InstrsToInsert.size()) - 1;
             index >= 0; --index) {
          Instruction *curDep = InstrsToInsert[index];
          if (llvm::is_contained(curDep->operands(), phi)) {
            start_index = index;
            break;
          }
        }

        Instruction *last_gap = nullptr;
        Instruction *curDep = InstrsToInsert[start_index];
        if (!isa<PHINode>(curDep)) {
          Instruction *NewClone = curDep->clone();
          remapInstructionOperands(NewClone, Transforms);
          NewClone->insertAfter(x);
          last_gap = NewClone;
          Transforms.try_emplace(curDep, NewClone);
          x = NewClone;
        }
        for (int index = start_index - 1; index >= 0; --index) {
          Instruction *curDep2 = InstrsToInsert[index];
          if (isa<PHINode>(curDep2))
            continue;
          Instruction *NewClone = curDep2->clone();
          if (isa<GetElementPtrInst>(curDep2)) {
            last_gap = curDep2;
            if (CapturedPhiSet.count(curDep2->getOperand(1))) {
              NewClone->setOperand(1,
                                   ConstantInt::get(Type::getInt64Ty(Ctx), 0));
            }
          }
          remapInstructionOperands(NewClone, Transforms);
          NewClone->insertAfter(x);
          Transforms.try_emplace(curDep2, NewClone);
          x = NewClone;
        }

        Type *I8Ptr = Type::getInt8PtrTy(Ctx);
        Type *I32 = Type::getInt32Ty(Ctx);
        Function *PrefetchFunc = Intrinsic::getDeclaration(
            curLoad->getFunction()->getParent(), Intrinsic::prefetch, I8Ptr);
        Instruction *gep = dyn_cast<Instruction>(Transforms.lookup(last_gap));
        Instruction *cast =
            dyn_cast<Instruction>(Builder.CreateBitCast(gep, I8Ptr));
        Value *ar[] = {cast, ConstantInt::get(I32, 0), ConstantInt::get(I32, 3),
                       ConstantInt::get(I32, 1)};
        CallInst *call = CallInst::Create(PrefetchFunc, ar);
        call->insertAfter(cast);
      }
    } else {
      SmallVector<Instruction *, 10> InnerPhis;
      for (int index = static_cast<int>(CapturedPhis.size()) - 1; index >= 0;
           --index) {
        if (LI.getLoopFor(CapturedPhis[index]->getParent()) == curLoadLoop) {
          InnerPhis.push_back(CapturedPhis[index]);
          if (InjectPrefeches(curLoad, LI, InnerPhis, CapturedLoads,
                              CapturedInstrs, prefetchDist, true)) {
            done = true;
          }
        }
      }
    }
  }
  return done;
}

} // namespace llvm

// LowerGlobalConstantArraySelect pass converts global constant array accesses
// (G[a]) into switch statements that return the appropriate array element.
// This helps simplify analysis by making array access patterns explicit.

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/Debug.h>
#include "Transform/LowerGlobalConstantArraySelect.h"

#define DEBUG_TYPE "LowerGlobalConstantArraySelect"

static cl::opt<unsigned>
    MaxConstantGlobalArray("popeye-lcga-max",
                           cl::desc("set the max number of elements of a "
                                    "global array that we try to handle"),
                           cl::init(15));

static ConstantDataArray *getEligibleConstArray(GlobalVariable *GV,
                                                unsigned MaxElems) {
  if (!GV || !GV->hasInitializer())
    return nullptr;
  auto *CDA = dyn_cast_or_null<ConstantDataArray>(GV->getInitializer());
  if (!CDA || CDA->getNumElements() > MaxElems ||
      !CDA->getElementType()->isIntegerTy())
    return nullptr;
  return CDA;
}

// Main pass entry point. Scans eligible global constant arrays and their GEP
// users directly, replacing accesses with function calls that use switch
// statements for element selection.
PreservedAnalyses
LowerGlobalConstantArraySelect::run(Module &M, ModuleAnalysisManager &) {
  const unsigned MaxElems = MaxConstantGlobalArray.getValue();

  SmallVector<std::pair<GlobalVariable *, ConstantDataArray *>, 8> EligibleGVs;
  for (GlobalVariable &GV : M.globals()) {
    if (auto *CDA = getEligibleConstArray(&GV, MaxElems)) {
      if (!GV.use_empty())
        EligibleGVs.emplace_back(&GV, CDA);
    }
  }
  if (EligibleGVs.empty())
    return PreservedAnalyses::all();

  SmallVector<Instruction *, 16> ToRemoveLd;
  SmallVector<Instruction *, 16> ToRemoveGep;
  SmallPtrSet<Function *, 8> ModifiedFuncs;
  bool Changed = false;

  for (auto &Entry : EligibleGVs) {
    GlobalVariable *GP = Entry.first;
    ConstantDataArray *ConstArray = Entry.second;
    Type *ElmtTy = ConstArray->getElementType();

    SmallVector<GetElementPtrInst *, 8> MatchingGEPs;
    for (User *U : GP->users()) {
      auto *GEP = dyn_cast<GetElementPtrInst>(U);
      if (!GEP || GEP->getPointerOperand() != GP || GEP->getNumIndices() != 2)
        continue;
      auto *FirstIndex = dyn_cast_or_null<ConstantInt>(GEP->getOperand(1));
      if (!FirstIndex || !FirstIndex->isZero())
        continue;
      if (isa<ConstantInt>(GEP->getOperand(2)))
        continue;
      auto *NextInst = dyn_cast_or_null<LoadInst>(GEP->getNextNode());
      if (!NextInst || NextInst->getPointerOperand() != GEP)
        continue;
      MatchingGEPs.push_back(GEP);
    }

    for (GetElementPtrInst *GEP : MatchingGEPs) {
      Changed = true;
      ModifiedFuncs.insert(GEP->getFunction());
      Value *Idx = GEP->getOperand(2);

      Function *&Func = SelectFuncMap[GP];
      if (!Func) {
        auto *FuncTy =
            FunctionType::get(ElmtTy, ArrayRef<Type *>(Idx->getType()), false);
        Func = Function::Create(FuncTy, GlobalValue::InternalLinkage, "select",
                                M);
        initialize(Func, ConstArray);
        ModifiedFuncs.insert(Func);
      }

      auto *Call = CallInst::Create(Func->getFunctionType(), Func,
                                    ArrayRef<Value *>(Idx), "", GEP);
      for (User *User : GEP->users()) {
        if (auto *LD = dyn_cast<LoadInst>(User)) {
          LD->replaceAllUsesWith(Call);
          ToRemoveLd.push_back(LD);
        }
      }
      ToRemoveGep.push_back(GEP);
    }
  }

  if (!Changed)
    return PreservedAnalyses::all();

  for (auto *I : ToRemoveLd)
    I->eraseFromParent();
  for (auto *I : ToRemoveGep)
    if (I->user_empty())
      I->eraseFromParent();

  for (Function *F : ModifiedFuncs) {
    if (verifyFunction(*F, &errs()))
      llvm_unreachable("Error: LowerGlobalConstantArraySelect fails...");
  }

  return PreservedAnalyses::none();
}

// Check if an instruction is a GEP that accesses a global constant array with a
// variable index. Returns true if the pattern matches: GEP accessing a global
// constant array followed by a load.
bool LowerGlobalConstantArraySelect::isSelectGlobalConstantArray(
    Instruction &I) {
  auto *GEP = dyn_cast<GetElementPtrInst>(&I);
  if (!GEP)
    return false;

  auto *GVPtr = dyn_cast<GlobalVariable>(GEP->getPointerOperand());
  if (!getEligibleConstArray(GVPtr, MaxConstantGlobalArray.getValue()))
    return false;

  if (GEP->getNumIndices() != 2)
    return false;
  auto *FirstIndex = dyn_cast_or_null<ConstantInt>(GEP->getOperand(1));
  if (!FirstIndex || !FirstIndex->isZero())
    return false;
  if (isa<ConstantInt>(GEP->getOperand(2)))
    return false;

  auto *NextInst = dyn_cast_or_null<LoadInst>(I.getNextNode());
  return NextInst && NextInst->getPointerOperand() == GEP;
}

// Initialize a function that implements array element selection using a switch
// statement. Creates a switch on the index parameter that returns the
// corresponding array element.
void LowerGlobalConstantArraySelect::initialize(Function *F,
                                                ConstantDataArray *CDA) {
  auto &Ctx = F->getContext();
  auto *Entry = BasicBlock::Create(Ctx, "", F, nullptr);
  auto *Idx = F->getArg(0);
  auto *IdxTy = cast<IntegerType>(Idx->getType());
  const unsigned NumElems = CDA->getNumElements();

  auto *Default = BasicBlock::Create(Ctx, "default", F, nullptr);
  new UnreachableInst(Ctx, Default);
  auto *RetBlock = BasicBlock::Create(Ctx, "ret", F, nullptr);
  auto *RetVal = PHINode::Create(F->getReturnType(), NumElems, "", RetBlock);
  ReturnInst::Create(Ctx, RetVal, RetBlock);

  auto *SI = SwitchInst::Create(Idx, Default, NumElems, Entry);
  for (unsigned K = 0; K < NumElems; ++K) {
    BasicBlock *CaseBB = BasicBlock::Create(Ctx, "", F, RetBlock);
    SI->addCase(ConstantInt::get(IdxTy, K), CaseBB);
    BranchInst::Create(RetBlock, CaseBB);
    RetVal->addIncoming(ConstantInt::get(Ctx, CDA->getElementAsAPInt(K)),
                        CaseBB);
  }
}

#include "Verification/Transform/InstrumentNontermination.h"

#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/LoopPass.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

#include <utility>

using namespace llvm;

static cl::opt<bool> insertHeader(
    "instrument-nontermination-mark-header",
    cl::desc("Insert a function that marks the header of the loop"),
    cl::init(false));

namespace {

bool CloneMetadata(const Instruction *i1, Instruction *i2) {
  if (i1->hasMetadata()) {
    i2->setDebugLoc(i1->getDebugLoc());
    return true;
  }
  return false;
}

} // namespace

namespace lotus {
namespace verification {
namespace transform {

char InstrumentNonterminationPass::ID = 0;

static Function *getHeaderFun(Module *M) {
  auto &Ctx = M->getContext();
  auto F = M->getOrInsertFunction("__INSTR_check_nontermination_header",
                                  Type::getVoidTy(Ctx));
  return cast<Function>(F.getCallee()->stripPointerCasts());
}

static Function *getAssertFun(Module *M) {
  auto &Ctx = M->getContext();
  auto F = M->getOrInsertFunction("__INSTR_check_nontermination",
                                  Type::getVoidTy(Ctx), Type::getInt1Ty(Ctx));
  return cast<Function>(F.getCallee()->stripPointerCasts());
}

static Function *getFailFun(Module *M) {
  auto &Ctx = M->getContext();
  auto F = M->getOrInsertFunction("__INSTR_fail", Type::getVoidTy(Ctx));
  auto *fail = cast<Function>(F.getCallee()->stripPointerCasts());
  fail->setDoesNotReturn();
  return fail;
}

bool InstrumentNonterminationPass::runOnLoop(Loop *L, LPPassManager & /*LPM*/) {
  // For now, we detect only non-nested loops
  if (L->getParentLoop()) {
    return false;
  }

  auto *header = L->getHeader();
  assert(header);
  Function *F = header->getParent();
  auto *M = F->getParent();

  // Collect variables used in the loop (allocas and globals) in deterministic
  // encounter order without RB-tree overhead.
  SmallSetVector<Value *, 16> usedValues;
  for (auto *block : L->blocks()) {
    for (auto &I : *block) {
      Value *ptr = nullptr;
      if (auto *LI = dyn_cast<LoadInst>(&I)) {
        ptr = LI->getPointerOperand();
      } else if (auto *SI = dyn_cast<StoreInst>(&I)) {
        ptr = SI->getPointerOperand();
      }
      if (ptr && (isa<AllocaInst>(ptr) || isa<GlobalVariable>(ptr))) {
        usedValues.insert(ptr);
      }
    }
  }

  if (usedValues.empty()) {
    // Empty loop - insert fail call
    Function *fail = getFailFun(M);
    for (BasicBlock *Pred : predecessors(header)) {
      if (L->contains(Pred)) {
        auto *term = Pred->getTerminator();
        auto *CI = CallInst::Create(fail);
        CloneMetadata(term, CI);
        CI->insertBefore(term);
      }
    }
    errs() << "Instrumented an empty loop with abort.\n";
    return true;
  }

  // Create copies of variables in the entry block
  Instruction *entryInsertPt = &*F->getEntryBlock().getFirstInsertionPt();
  SmallVector<std::pair<Value *, AllocaInst *>, 16> mapping;
  mapping.reserve(usedValues.size());
  for (Value *v : usedValues) {
    AllocaInst *newVal = nullptr;
    if (auto *G = dyn_cast<GlobalVariable>(v)) {
      newVal = new AllocaInst(G->getValueType(),
                              G->getType()->getAddressSpace(), nullptr, "",
                              entryInsertPt);
    } else if (auto *AI = dyn_cast<AllocaInst>(v)) {
      newVal = new AllocaInst(AI->getAllocatedType(), AI->getAddressSpace(),
                              nullptr, "", entryInsertPt);
    }
    if (newVal)
      mapping.emplace_back(v, newVal);
  }

  if (mapping.empty())
    return false;

  // Store state at loop header
  auto *where = header->getFirstNonPHIOrDbg();
  Instruction *headerTerm = header->getTerminator();
  for (const auto &it : mapping) {
    Type *elemTy = it.second->getAllocatedType();
    auto *LI = new LoadInst(elemTy, it.first, "", where);
    auto *SI = new StoreInst(LI, it.second, false, LI->getAlign(), where);
    CloneMetadata(headerTerm, LI);
    CloneMetadata(headerTerm, SI);
  }

  if (insertHeader) {
    Function *headerFun = getHeaderFun(M);
    auto *CI = CallInst::Create(headerFun);
    CloneMetadata(headerTerm, CI);
    CI->insertBefore(headerTerm);
  }

  // Compare old and new values after each iteration
  Function *assertFun = getAssertFun(M);
  for (BasicBlock *Pred : predecessors(header)) {
    if (!L->contains(Pred))
      continue;

    auto *term = Pred->getTerminator();
    Instruction *lastCond = nullptr;

    for (const auto &it : mapping) {
      Type *elemTy = it.second->getAllocatedType();
      auto *newVal = new LoadInst(elemTy, it.first, "", term);
      auto *oldVal = new LoadInst(elemTy, it.second, "", term);
      auto *cmp = new ICmpInst(term, ICmpInst::ICMP_EQ, newVal, oldVal, "");

      CloneMetadata(term, newVal);
      CloneMetadata(term, oldVal);
      CloneMetadata(term, cmp);

      if (lastCond) {
        lastCond =
            BinaryOperator::Create(Instruction::And, lastCond, cmp, "", term);
      } else {
        lastCond = cmp;
      }
    }

    if (lastCond) {
      auto *CI = CallInst::Create(assertFun, {lastCond}, "", term);
      CloneMetadata(term, CI);
    }
  }

  errs() << "Instrumented a loop with non-termination checks\n";
  return true;
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::InstrumentNonterminationPass>
    X("instrument-nontermination",
      "Insert trivial checks for state space cycles");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createInstrumentNonterminationPass() {
  return new InstrumentNonterminationPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus

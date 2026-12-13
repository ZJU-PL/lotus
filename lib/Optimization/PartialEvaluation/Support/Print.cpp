//===- Print.cpp ----------------------------------------------------------===//
//
// The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//

// Implement a cache of textual representations of instructions,
// mostly for debug mode.  Otherwise the operator<< implementation
// completely indexes the bitcode file on every run.  This is also
// punitively expensive for the DOT output code.

// Per default this is implemented simply using LLVM's basic
// operator<<(Instruction&). To get an efficient implementation see
// utils/fast-printing.patch which must be applied to
// VMCore/AsmWriter.cpp and LLVM_EFFICIENT_PRINTING defined to disable
// the simple implementations below.

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/Support/FormattedStream.h"
#include "llvm/Support/raw_ostream.h"

#include "Optimization/PartialEvaluation/LLPE.h"

using namespace llvm;

// Build a mapping from every Instruction in F to its text representation,
// perhaps the brief version.
DenseMap<const Value *, std::string> &
LLPEAnalysisPass::getFunctionCache(const Function *F, bool brief) {

  DenseMap<const Function *, DenseMap<const Value *, std::string> *> &Map =
      brief ? briefFunctionTextCache : functionTextCache;
  DenseMap<const Function *, DenseMap<const Value *, std::string> *>::iterator
      FI = Map.find(F);

  if (FI == Map.end()) {
    DenseMap<const Value *, std::string> *FullMap = functionTextCache[F] =
        new DenseMap<const Value *, std::string>();
    DenseMap<const Value *, std::string> *BriefMap = briefFunctionTextCache[F] =
        new DenseMap<const Value *, std::string>();
    getInstructionsText(persistPrinter, F, *FullMap, *BriefMap);
    return brief ? *BriefMap : *FullMap;
  } else {
    return *(FI->second);
  }
}

// Build a mapping for every GlobalValue to its text representation.
void LLPEAnalysisPass::populateGVCaches(const Module *M) {

  getGVText(persistPrinter, M, GVCache, GVCacheBrief);
}

DenseMap<const GlobalVariable *, std::string> &
LLPEAnalysisPass::getGVCache(bool brief) {

  return brief ? GVCacheBrief : GVCache;
}

// Use the text-representation cache to describe *V.
void LLPEAnalysisPass::printValue(raw_ostream &ROS, const Value *V,
                                  bool brief) {

  if (!cacheDisabled) {

    if (isa<Instruction>(V) || isa<Argument>(V)) {

      const Function *VF;
      if (const Instruction *I = dyn_cast<Instruction>(V))
        VF = I->getParent()->getParent();
      else
        VF = cast<Argument>(V)->getParent();

      DenseMap<const Value *, std::string> &Map = getFunctionCache(VF, brief);
      ROS << Map[V];
      return;

    } else if (const GlobalVariable *GV = dyn_cast<GlobalVariable>(V)) {

      DenseMap<const GlobalVariable *, std::string> &Map = getGVCache(brief);
      ROS << Map[GV];
      return;
    }
  }

  if (brief) {

    if (const GlobalValue *GV = dyn_cast<GlobalValue>(V)) {

      ROS << GV->getName();
      return;
    }

    // Otherwise print in full:
  }

  ROS << *V;
}

// Similarly, describe a shadow-value.
void LLPEAnalysisPass::printValue(raw_ostream &Stream, ShadowValue V,
                                  bool brief) {

  if (V.isInval()) {
    Stream << "NULL";
  } else if (V.isConstantInt()) {
    Stream << (*V.getNonPointerType()) << " " << V.u.CI;
  } else if (Value *V2 = V.getVal()) {
    printValue(Stream, V2, brief);
  } else if (ShadowInstruction *SI = V.getInst()) {
    printValue(Stream, SI->invar->I, brief);
    Stream << "@";
    SI->parent->IA->describe(Stream);
  } else if (ShadowArg *SA = V.getArg()) {
    printValue(Stream, SA->invar->A, brief);
  } else if (ShadowGV *GV = V.getGV()) {
    printValue(Stream, GV->G, brief);
  } else if (V.isPtrIdx()) {
    if (V.u.PtrOrFd.frame == -1)
      Stream << "G/H alloc " << V.u.PtrOrFd.idx;
    else
      Stream << "S alloc " << V.u.PtrOrFd.frame << " / " << V.u.PtrOrFd.idx;
  } else if (V.isFdIdx()) {
    Stream << "FD ";
    if (V.t == SHADOWVAL_FDIDX64)
      Stream << "[64] ";
    Stream << V.u.PtrOrFd.idx;
  }
}

// This never happens at present. Might be appropriate if you wanted to print
// Values that do and don't occur in the original program interchangably.
void LLPEAnalysisPass::disableValueCache() { cacheDisabled = true; }

// Print a dead-store-elimination map entry, which indicates whether or not a
// particular store instruction is needed, has been committed as a concrete
// instruction, etc.
void DSEMapPointer::print(raw_ostream &RSO, bool brief) {

  if (!M)
    return;

  for (DSEMapTy::iterator it = M->Map.begin(), itend = M->Map.end();
       it != itend; ++it) {

    errs() << it.start() << "-" << it.stop() << ": { ";
    const DSEMapEntry &entry = it.value();

    for (DSEMapEntry::const_iterator eit = entry.begin(), eend = entry.end();
         eit != eend; ++eit) {

      TrackedStore *TS = *eit;

      if (eit != entry.begin())
        RSO << ", ";
      if (!TS)
        RSO << "NULL!";
      else if (TS->isNeeded) {
        RSO << "[needed]";
      } else {
        if (!TS->isCommitted)
          RSO << itcache(TS->I, brief);
        else if (!TS->committedInsts)
          RSO << "[committed-unknown]";
        else {
          RSO << "[committed] ";
          for (uint32_t i = 0, ilim = TS->nCommittedInsts; i != ilim; ++i) {
            if (i != 0)
              RSO << ", ";
            RSO << (*(TS->committedInsts[i]));
          }
          RSO << " in block "
              << cast<Instruction>((Value *)TS->committedInsts[0])
                     ->getParent()
                     ->getName();
        }
        RSO << " (" << TS->outstandingBytes << ")";
      }
    }

    errs() << " }\n";
  }
}

namespace llvm {

raw_ostream &operator<<(raw_ostream &Stream, const IntegrationAttempt &P) {

  P.describe(Stream);
  return Stream;
}

} // namespace llvm

#ifndef LLVM_EFFICIENT_PRINTING

// Efficient cached printing backed by a shared lazy ModuleSlotTracker.

PersistPrinter::PersistPrinter(const Module *M) : M(M) {}

PersistPrinter::~PersistPrinter() = default;

ModuleSlotTracker &PersistPrinter::getTracker(const Module *FallbackM) {
  const Module *TargetM = M ? M : FallbackM;
  if (!MST || MST->getModule() != TargetM)
    MST = std::make_unique<ModuleSlotTracker>(TargetM,
                                              /*ShouldInitializeAllMetadata=*/true);
  return *MST;
}

PersistPrinter *llvm::getPersistPrinter(Module *M) {
  return new PersistPrinter(M);
}

void llvm::getInstructionsText(PersistPrinter *PP, const Function *IF,
                               DenseMap<const Value *, std::string> &IMap,
                               DenseMap<const Value *, std::string> &BriefMap) {

  std::unique_ptr<ModuleSlotTracker> LocalMST;
  ModuleSlotTracker *MSTPtr;
  if (PP) {
    MSTPtr = &PP->getTracker(IF->getParent());
  } else {
    LocalMST = std::make_unique<ModuleSlotTracker>(
        IF->getParent(), /*ShouldInitializeAllMetadata=*/true);
    MSTPtr = LocalMST.get();
  }
  ModuleSlotTracker &MST = *MSTPtr;
  MST.incorporateFunction(*IF);

  size_t EstCount = IF->arg_size();
  for (const BasicBlock &BB : *IF)
    EstCount += BB.size();
  IMap.reserve(EstCount);
  BriefMap.reserve(EstCount);

  std::string instText;
  raw_string_ostream RSO(instText);

  for (const BasicBlock &BB : *IF) {
    for (const Instruction &I : BB) {
      instText.clear();
      I.print(RSO, MST);
      RSO.flush();

      IMap[&I] = instText;
      if (I.getType()->isVoidTy()) {
        BriefMap[&I] = instText;
      } else {
        size_t EqPos = instText.find('=');
        BriefMap[&I] =
            (EqPos != std::string::npos && EqPos > 0)
                ? instText.substr(0, EqPos - 1)
                : instText;
      }
    }
  }

  for (const Argument &A : IF->args()) {
    instText.clear();
    A.print(RSO, MST);
    RSO.flush();

    IMap[&A] = instText;
    BriefMap[&A] = instText;
  }
}

void llvm::getGVText(
    PersistPrinter *PP, const Module *M,
    DenseMap<const GlobalVariable *, std::string> &GVMap,
    DenseMap<const GlobalVariable *, std::string> &BriefGVMap) {

  std::unique_ptr<ModuleSlotTracker> LocalMST;
  ModuleSlotTracker *MSTPtr;
  if (PP) {
    MSTPtr = &PP->getTracker(M);
  } else {
    LocalMST = std::make_unique<ModuleSlotTracker>(
        M, /*ShouldInitializeAllMetadata=*/true);
    MSTPtr = LocalMST.get();
  }
  ModuleSlotTracker &MST = *MSTPtr;

  std::string GVText;
  raw_string_ostream RSO(GVText);

  for (const GlobalVariable &GV : M->globals()) {
    GVText.clear();
    GV.print(RSO, MST);
    RSO.flush();

    GVMap[&GV] = GVText;
    BriefGVMap[&GV] = GVText;
  }
}

#endif

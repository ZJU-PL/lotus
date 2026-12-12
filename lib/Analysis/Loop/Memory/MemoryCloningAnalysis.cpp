/*
 * Copyright 2026 Lotus contributors
 */
#include "Analysis/Loop/Memory/MemoryCloningAnalysis.h"

#include "Analysis/CFG/Dominator.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

#include <algorithm>
#include <cassert>
#include <queue>

namespace lotus {
namespace analysis {
namespace loop {

llvm::AllocaInst *ClonableMemoryObject::getAllocation(void) const {
  return this->allocation;
}

uint64_t ClonableMemoryObject::getAllocationSizeInBits(void) const {
  return this->sizeInBits;
}

bool ClonableMemoryObject::mustAliasAMemoryLocationWithinObject(
    llvm::Value *pointer) const {
  if (pointer == this->allocation) {
    return true;
  }
  return this->castsAndGEPs.count(
             llvm::dyn_cast_or_null<llvm::Instruction>(pointer)) != 0;
}

bool ClonableMemoryObject::isInstructionCastOrGEPOfLocation(
    llvm::Instruction *inst) const {
  return this->castsAndGEPs.count(inst) != 0;
}

bool ClonableMemoryObject::isInstructionStoringLocation(
    llvm::Instruction *inst) const {
  return this->storingInstructions.count(inst) != 0;
}

bool ClonableMemoryObject::isInstructionLoadingLocation(
    llvm::Instruction *inst) const {
  return this->nonStoringInstructions.count(inst) != 0 ||
         this->loadInstructions.count(inst) != 0;
}

bool ClonableMemoryObject::isInstructionUsingLocationWithoutStoring(
    llvm::Instruction *inst) const {
  return this->nonStoringInstructions.count(inst) != 0;
}

void ClonableMemoryObject::addPointer(llvm::Instruction *inst) {
  this->castsAndGEPs.insert(inst);
}

void ClonableMemoryObject::addStore(llvm::Instruction *inst) {
  this->storingInstructions.insert(inst);
}

void ClonableMemoryObject::addLoad(llvm::Instruction *inst) {
  this->loadInstructions.insert(inst);
}

void ClonableMemoryObject::addNonStoringUse(llvm::Instruction *inst) {
  this->nonStoringInstructions.insert(inst);
}

std::unordered_set<llvm::Instruction *>
ClonableMemoryObject::getLocationPointerInstructions(void) const {
  return this->castsAndGEPs;
}

void ClonableMemoryObject::setClonable(bool clonable) {
  this->clonable = clonable;
}

void ClonableMemoryObject::setNeedsInitialization(bool needsInitialization) {
  this->needsInitialization = needsInitialization;
}

void ClonableMemoryObject::setObjectScope(llvm::AllocaInst *,
                                          LoopStructure *loop,
                                          const noelle::DominatorSummary &DS) {
  if (this->lifetimeStarts.empty() || this->lifetimeEnds.empty()) {
    return;
  }

  if (this->storingInstructions.empty() && this->loadInstructions.empty() &&
      this->nonStoringInstructions.empty()) {
    return;
  }

  auto dominatesAllUses = [&](llvm::Instruction *start,
                              llvm::Instruction *end) -> bool {
    auto checkSet = [&](const std::unordered_set<llvm::Instruction *> &uses) {
      for (auto *use : uses) {
        if (!loop->isIncluded(use) || !DS.DT.dominates(start, use) ||
            !DS.PDT.dominates(end, use)) {
          return false;
        }
      }
      return true;
    };
    return checkSet(this->storingInstructions) &&
           checkSet(this->loadInstructions) &&
           checkSet(this->nonStoringInstructions);
  };

  for (auto *start : this->lifetimeStarts) {
    for (auto *end : this->lifetimeEnds) {
      if (!DS.DT.dominates(start, end)) {
        continue;
      }
      if (dominatesAllUses(start, end)) {
        this->scopeWithinLoop = true;
        return;
      }
    }
  }
}

bool ClonableMemoryObject::isMemCpyInstrinsicCall(llvm::CallInst *call) {
  if (call == nullptr) {
    return false;
  }
  auto *calledFn = call->getCalledFunction();
  return calledFn != nullptr && calledFn->hasName() &&
         calledFn->getName().contains("llvm.memcpy");
}

bool ClonableMemoryObject::identifyStoresAndOtherUsers(
    LoopStructure *loop,
    const noelle::DominatorSummary &DS) {
  std::queue<llvm::Instruction *> allocationUses;
  allocationUses.push(this->allocation);
  while (!allocationUses.empty()) {
    auto *I = allocationUses.front();
    allocationUses.pop();

    for (auto *user : I->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
        allocationUses.push(cast);
        this->castsAndGEPs.insert(cast);
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        allocationUses.push(gep);
        this->castsAndGEPs.insert(gep);
        continue;
      }

      auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
      if (inst == nullptr) {
        return false;
      }

      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        if (store->getPointerOperand() != I) {
          return false;
        }
        this->storingInstructions.insert(store);
      } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
        if (load->getPointerOperand() != I) {
          return false;
        }
        this->loadInstructions.insert(load);
      } else if (auto *call = llvm::dyn_cast<llvm::CallInst>(inst)) {
        if (call->isLifetimeStartOrEnd()) {
          if (loop->isIncluded(call) && call->arg_size() > 1 &&
              call->getArgOperand(1)->stripPointerCasts() == this->allocation) {
            if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call)) {
              if (intrinsic->getIntrinsicID() ==
                  llvm::Intrinsic::lifetime_start) {
                this->lifetimeStarts.push_back(call);
              } else if (intrinsic->getIntrinsicID() ==
                         llvm::Intrinsic::lifetime_end) {
                this->lifetimeEnds.push_back(call);
              }
            }
          }
          continue;
        }
        bool isMemCpy = isMemCpyInstrinsicCall(call);
        bool isDestinationUse =
            call->arg_size() >= 3 && call->getArgOperand(0) == I;
        bool isSourceUse = call->arg_size() >= 3 && call->getArgOperand(1) == I;
        if (!isMemCpy || (!isDestinationUse && !isSourceUse)) {
          return false;
        }
        if (isDestinationUse) {
          this->storingInstructions.insert(call);
        }
        if (isSourceUse) {
          this->loadInstructions.insert(call);
        }
      } else {
        return false;
      }

      if (!loop->isIncluded(inst) &&
          !DS.DT.dominates(inst->getParent(), loop->getHeader())) {
        return false;
      }

      if (llvm::isa<llvm::InvokeInst>(inst)) {
        return false;
      }
    }
  }

  return true;
}

bool ClonableMemoryObject::isThereAMemoryDependenceBetweenLoopIterations(
    LoopStructure *loop,
    llvm::AllocaInst *,
    LoopDependenceGraph *ldg,
    const std::unordered_set<llvm::Instruction *> &insts) const {
  for (auto *inst : insts) {
    if (!loop->isIncluded(inst)) {
      continue;
    }
    auto functor = [loop](llvm::Value *fromValue, LoopDependenceEdge *d) {
      auto *otherInst = llvm::dyn_cast<llvm::Instruction>(fromValue);
      return otherInst != nullptr && loop->isIncluded(otherInst) &&
             d->isLoopCarried();
    };

    if (ldg->iterateOverDependencesTo(inst, false, false, true, functor) ||
        ldg->iterateOverDependencesFrom(inst, false, false, true, functor)) {
      return true;
    }
  }

  return false;
}

bool ClonableMemoryObject::isThereRAWThroughMemoryBetweenLoopIterations(
    LoopStructure *loop,
    llvm::AllocaInst *allocation,
    LoopDependenceGraph *ldg) const {
  return this->isThereRAWThroughMemoryBetweenLoopIterations(
      loop, allocation, ldg, this->loadInstructions);
}

bool ClonableMemoryObject::isThereRAWThroughMemoryBetweenLoopIterations(
    LoopStructure *loop,
    llvm::AllocaInst *,
    LoopDependenceGraph *ldg,
    const std::unordered_set<llvm::Instruction *> &insts) const {
  for (auto *inst : insts) {
    if (!loop->isIncluded(inst)) {
      continue;
    }
    auto functor = [loop](llvm::Value *fromValue, LoopDependenceEdge *d) {
      auto *otherInst = llvm::dyn_cast<llvm::Instruction>(fromValue);
      return otherInst != nullptr && loop->isIncluded(otherInst) &&
             d->getKind() == LoopDependenceEdgeKind::Memory &&
             d->getMemoryKind() == LoopDependenceMemoryKind::Raw &&
             d->isLoopCarried();
    };
    if (ldg->iterateOverDependencesTo(inst, false, false, true, functor)) {
      return true;
    }
  }
  return false;
}

bool ClonableMemoryObject::isThereRAWThroughMemoryFromOutsideToLoop(
    LoopStructure *loop,
    llvm::AllocaInst *allocation,
    LoopDependenceGraph *ldg) const {
  return this->isThereRAWThroughMemoryFromOutsideToLoop(
             loop, allocation, ldg, this->loadInstructions) ||
         this->isThereRAWThroughMemoryFromOutsideToLoop(
             loop, allocation, ldg, this->nonStoringInstructions);
}

bool ClonableMemoryObject::isThereRAWThroughMemoryFromOutsideToLoop(
    LoopStructure *loop,
    llvm::AllocaInst *,
    LoopDependenceGraph *ldg,
    const std::unordered_set<llvm::Instruction *> &insts) const {
  for (auto *inst : insts) {
    if (!loop->isIncluded(inst)) {
      continue;
    }
    auto functor = [loop](llvm::Value *fromValue, LoopDependenceEdge *d) {
      auto *otherInst = llvm::dyn_cast<llvm::Instruction>(fromValue);
      return otherInst != nullptr && !loop->isIncluded(otherInst) &&
             d->getKind() == LoopDependenceEdgeKind::Memory &&
             d->getMemoryKind() == LoopDependenceMemoryKind::Raw;
    };
    if (ldg->iterateOverDependencesTo(inst, false, false, true, functor)) {
      return true;
    }
  }
  return false;
}

bool ClonableMemoryObject::isThereRAWThroughMemoryFromLoopToOutside(
    LoopStructure *loop,
    llvm::AllocaInst *allocation,
    LoopDependenceGraph *ldg) const {
  return this->isThereRAWThroughMemoryFromLoopToOutside(
             loop, allocation, ldg, this->storingInstructions) ||
         this->isThereRAWThroughMemoryFromLoopToOutside(
             loop, allocation, ldg, this->nonStoringInstructions);
}

bool ClonableMemoryObject::isThereRAWThroughMemoryFromLoopToOutside(
    LoopStructure *loop,
    llvm::AllocaInst *,
    LoopDependenceGraph *ldg,
    const std::unordered_set<llvm::Instruction *> &insts) const {
  for (auto *inst : insts) {
    if (!loop->isIncluded(inst)) {
      continue;
    }
    auto functor = [loop](llvm::Value *toValue, LoopDependenceEdge *d) {
      auto *otherInst = llvm::dyn_cast<llvm::Instruction>(toValue);
      return otherInst != nullptr && !loop->isIncluded(otherInst) &&
             d->getKind() == LoopDependenceEdgeKind::Memory &&
             d->getMemoryKind() == LoopDependenceMemoryKind::Raw;
    };
    if (ldg->iterateOverDependencesFrom(inst, false, false, true, functor)) {
      return true;
    }
  }
  return false;
}

bool ClonableMemoryObject::identifyInitialStoringInstructions(
    LoopStructure *loop,
    const noelle::DominatorSummary &DS) {
  std::unordered_set<llvm::Instruction *> instructionsNeedingCoverage;
  instructionsNeedingCoverage.insert(this->nonStoringInstructions.begin(),
                                     this->nonStoringInstructions.end());
  instructionsNeedingCoverage.insert(this->loadInstructions.begin(),
                                     this->loadInstructions.end());

  for (auto *instToCover : instructionsNeedingCoverage) {
    bool belongsToExistingSet = false;
    for (auto &overrideSet : this->overrideSets) {
      auto *dominatingBlock = overrideSet->dominatingBlockOfNonStoringInsts;
      if (DS.DT.dominates(dominatingBlock, instToCover->getParent())) {
        overrideSet->subsequentNonStoringInstructions.insert(instToCover);
        belongsToExistingSet = true;
        break;
      }
    }
    if (belongsToExistingSet) {
      continue;
    }
    auto overrideSet = std::make_unique<OverrideSet>();
    overrideSet->dominatingBlockOfNonStoringInsts = instToCover->getParent();
    overrideSet->subsequentNonStoringInstructions.insert(instToCover);
    this->overrideSets.push_back(std::move(overrideSet));
  }

  for (auto *storingInstruction : this->storingInstructions) {
    if (!loop->isIncluded(storingInstruction)) {
      continue;
    }
    for (auto &overrideSet : this->overrideSets) {
      bool dominatesEveryUse = true;
      for (auto *use : overrideSet->subsequentNonStoringInstructions) {
        if (!DS.DT.dominates(storingInstruction, use)) {
          dominatesEveryUse = false;
          break;
        }
      }
      if (dominatesEveryUse) {
        overrideSet->initialStoringInstructions.insert(storingInstruction);
      }
    }
  }

  for (const auto &overrideSet : this->overrideSets) {
    if (overrideSet->initialStoringInstructions.empty()) {
      return false;
    }
  }

  return true;
}

bool ClonableMemoryObject::areOverrideSetsFullyCoveringTheAllocationSpace(
    void) const {
  if (this->overrideSets.empty()) {
    return false;
  }
  for (const auto &overrideSet : this->overrideSets) {
    if (!this->isOverrideSetFullyCoveringTheAllocationSpace(overrideSet.get())) {
      return false;
    }
  }
  return true;
}

bool ClonableMemoryObject::isOverrideSetFullyCoveringTheAllocationSpace(
    OverrideSet *overrideSet) const {
  if (this->sizeInBits == 0 || this->sizeInBits % 8 != 0) {
    return false;
  }

  const auto &DL = this->allocation->getModule()->getDataLayout();
  uint64_t allocationSize = this->sizeInBits / 8;
  std::vector<std::pair<uint64_t, uint64_t>> writtenRanges;
  auto addWrittenRange = [&](llvm::Value *pointer, uint64_t bytes) {
    int64_t offset = 0;
    auto *base = llvm::GetPointerBaseWithConstantOffset(pointer, offset, DL);
    if (base != this->allocation || offset < 0 || bytes == 0) {
      return;
    }
    auto start = static_cast<uint64_t>(offset);
    if (start > allocationSize || bytes > allocationSize - start) {
      return;
    }
    writtenRanges.emplace_back(start, start + bytes);
  };

  for (auto *storingInstruction : overrideSet->initialStoringInstructions) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(storingInstruction)) {
      auto storeSize = DL.getTypeStoreSize(store->getValueOperand()->getType());
      if (storeSize.isScalable()) {
        continue;
      }
      addWrittenRange(store->getPointerOperand(), storeSize.getFixedSize());
    } else if (auto *call = llvm::dyn_cast<llvm::CallInst>(storingInstruction)) {
      if (!isMemCpyInstrinsicCall(call)) {
        continue;
      }
      auto *bytesStoredConst =
          llvm::dyn_cast<llvm::ConstantInt>(call->getOperand(2));
      if (bytesStoredConst == nullptr) {
        continue;
      }
      addWrittenRange(call->getArgOperand(0), bytesStoredConst->getZExtValue());
    }
  }

  if (writtenRanges.empty()) {
    return false;
  }
  std::sort(writtenRanges.begin(), writtenRanges.end());
  uint64_t coveredUntil = 0;
  for (const auto &range : writtenRanges) {
    if (range.first > coveredUntil) {
      return false;
    }
    coveredUntil = std::max(coveredUntil, range.second);
    if (coveredUntil == allocationSize) {
      return true;
    }
  }
  return false;
}

ClonableMemoryObject::ClonableMemoryObject(llvm::AllocaInst *allocation,
                                           uint64_t sizeInBits,
                                           LoopStructure *loop,
                                           const noelle::DominatorSummary &DS,
                                           LoopDependenceGraph *ldg)
    : allocation{allocation}, sizeInBits{sizeInBits}, loop{loop} {
  this->allocatedType = allocation->getAllocatedType();
  if (!this->identifyStoresAndOtherUsers(loop, DS)) {
    return;
  }
  if (this->storingInstructions.empty() && this->loadInstructions.empty() &&
      this->nonStoringInstructions.empty()) {
    return;
  }
  this->setObjectScope(allocation, loop, DS);

  if (!this->isThereAMemoryDependenceBetweenLoopIterations(
          loop, allocation, ldg, this->storingInstructions) &&
      !this->isThereAMemoryDependenceBetweenLoopIterations(
          loop, allocation, ldg, this->nonStoringInstructions) &&
      !this->scopeWithinLoop) {
    return;
  }

  if (this->isThereRAWThroughMemoryBetweenLoopIterations(loop, allocation, ldg)) {
    return;
  }

  if (this->scopeWithinLoop) {
    this->clonable = true;
    return;
  }

  if (!this->isThereRAWThroughMemoryFromLoopToOutside(loop, allocation, ldg)) {
    if (!this->isThereRAWThroughMemoryFromOutsideToLoop(loop, allocation, ldg)) {
      this->clonable = true;
      return;
    }

    this->needsInitialization = true;
    this->clonable = true;
    return;
  }
}

bool ClonableMemoryObject::isClonableLocation(void) const {
  return this->clonable;
}

bool ClonableMemoryObject::doPrivateCopiesNeedToBeInitialized(void) const {
  return this->needsInitialization;
}

MemoryCloningAnalysis::MemoryCloningAnalysis(
    LoopStructure *loop,
    const noelle::DominatorSummary &DS,
    LoopDependenceGraph *ldg) {
  assert(loop != nullptr);
  assert(ldg != nullptr);

  auto *function = loop->getFunction();
  auto &entryBlock = function->getEntryBlock();
  const auto &DL = function->getParent()->getDataLayout();

  for (auto &I : entryBlock) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&I);
    if (alloca == nullptr) {
      continue;
    }
    auto sizeInBitsOptional = alloca->getAllocationSizeInBits(DL);
    if (!sizeInBitsOptional.hasValue()) {
      continue;
    }

    auto location = std::make_unique<ClonableMemoryObject>(
        alloca, sizeInBitsOptional.getValue(), loop, DS, ldg);
    if (!location->isClonableLocation()) {
      continue;
    }
    auto *rawLoc = location.get();
    this->clonableMemoryLocations.push_back(std::move(location));
    auto indexInst = [&](llvm::Instruction *inst) {
      if (inst == nullptr) {
        return;
      }
      auto &vec = this->objectsByInstruction[inst];
      if (std::find(vec.begin(), vec.end(), rawLoc) == vec.end()) {
        vec.push_back(rawLoc);
      }
    };
    indexInst(rawLoc->getAllocation());
    for (auto *inst : rawLoc->castsAndGEPs) {
      indexInst(inst);
    }
    for (auto *inst : rawLoc->storingInstructions) {
      indexInst(inst);
    }
    for (auto *inst : rawLoc->loadInstructions) {
      indexInst(inst);
    }
    for (auto *inst : rawLoc->nonStoringInstructions) {
      indexInst(inst);
    }
    for (auto *inst : rawLoc->lifetimeStarts) {
      indexInst(inst);
    }
    for (auto *inst : rawLoc->lifetimeEnds) {
      indexInst(inst);
    }
  }
}

std::unordered_set<ClonableMemoryObject *>
MemoryCloningAnalysis::getClonableMemoryObjects(void) const {
  std::unordered_set<ClonableMemoryObject *> locations;
  for (const auto &location : this->clonableMemoryLocations) {
    locations.insert(location.get());
  }
  return locations;
}

std::unordered_set<ClonableMemoryObject *>
MemoryCloningAnalysis::getClonableMemoryObjectsFor(
    llvm::Instruction *inst) const {
  std::unordered_set<ClonableMemoryObject *> locations;
  if (inst == nullptr) {
    return locations;
  }
  auto it = this->objectsByInstruction.find(inst);
  if (it != this->objectsByInstruction.end()) {
    locations.insert(it->second.begin(), it->second.end());
  }
  if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(inst)) {
    if (callInst->isLifetimeStartOrEnd() && callInst->arg_size() > 1) {
      auto *argInst =
          llvm::dyn_cast_or_null<llvm::Instruction>(callInst->getArgOperand(1));
      if (argInst != nullptr) {
        auto argIt = this->objectsByInstruction.find(argInst);
        if (argIt != this->objectsByInstruction.end()) {
          for (auto *loc : argIt->second) {
            if (loc->mustAliasAMemoryLocationWithinObject(argInst)) {
              locations.insert(loc);
            }
          }
        }
      }
    }
  }
  return locations;
}

} // namespace loop
} // namespace analysis
} // namespace lotus

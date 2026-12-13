/**
 * @file RAIILockTracker.cpp
 * @brief RAII Lock Lifetime Tracking Implementation
 *
 * @author rainoftime
 * @date 2026
 */

#include "Concurrency/LockSet/RAIILockTracker.h"

#include "Concurrency/API/CppThreading.h"
#include "Concurrency/API/ThreadAPI.h"

#include <algorithm>
#include <deque>
#include <iterator>
#include <unordered_set>

#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>

namespace RAIILock {

namespace {

const llvm::Instruction *
findImpreciseLifetimeBoundary(const llvm::Value *lockObject,
                              const llvm::Function *F,
                              const llvm::Instruction *stop_before) {
  if (!lockObject || !F) {
    return nullptr;
  }

  std::deque<const llvm::Value *> worklist;
  std::unordered_set<const llvm::Value *> visited;
  std::unordered_set<const llvm::Instruction *> use_insts;
  const llvm::Instruction *last_use = nullptr;

  worklist.push_back(lockObject);
  visited.insert(lockObject);

  while (!worklist.empty()) {
    const llvm::Value *current = worklist.front();
    worklist.pop_front();

    for (const llvm::User *user : current->users()) {
      const llvm::Value *derived = llvm::dyn_cast<llvm::Value>(user);
      if (!derived || !visited.insert(derived).second) {
        continue;
      }

      if (const auto *inst = llvm::dyn_cast<llvm::Instruction>(user)) {
        use_insts.insert(inst);
      }

      if (llvm::isa<llvm::BitCastInst>(user) ||
          llvm::isa<llvm::GetElementPtrInst>(user) ||
          llvm::isa<llvm::PHINode>(user) || llvm::isa<llvm::SelectInst>(user)) {
        worklist.push_back(derived);
      }
    }
  }

  for (llvm::const_inst_iterator I = llvm::inst_begin(F), E = llvm::inst_end(F);
       I != E; ++I) {
    const llvm::Instruction *inst = &*I;
    if (inst == stop_before) {
      break;
    }
    if (use_insts.count(inst) != 0) {
      last_use = inst;
    }
  }

  return last_use ? last_use->getNextNode() : nullptr;
}

} // namespace

bool RAIILockTracker::isRAIILockConstructor(const llvm::Instruction *inst) {
  const auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
  if (!call)
    return false;

  const auto *func = call->getCalledFunction();
  if (!func) {
    func = llvm::dyn_cast<llvm::Function>(
        call->getCalledOperand()->stripPointerCasts());
  }
  if (!func || !func->hasName())
    return false;

  llvm::StringRef name = func->getName();
  if (CppThreadingModel::isLockWrapperMoveConstructor(name)) {
    return false;
  }
  return CppThreadingModel::isLockGuardConstructor(name) ||
         CppThreadingModel::isUniqueLockConstructor(name) ||
         CppThreadingModel::isScopedLockConstructor(name) ||
         CppThreadingModel::isSharedLockConstructor(name);
}

bool RAIILockTracker::isRAIILockDestructor(const llvm::Instruction *inst) {
  const auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
  if (!call)
    return false;

  const auto *func = call->getCalledFunction();
  if (!func) {
    func = llvm::dyn_cast<llvm::Function>(
        call->getCalledOperand()->stripPointerCasts());
  }
  if (!func || !func->hasName())
    return false;

  llvm::StringRef name = func->getName();
  return CppThreadingModel::isLockGuardDestructor(name) ||
         CppThreadingModel::isUniqueLockDestructor(name) ||
         CppThreadingModel::isScopedLockDestructor(name) ||
         CppThreadingModel::isSharedLockDestructor(name);
}

bool RAIILockTracker::isSharedLock(const llvm::Instruction *inst) {
  ThreadAPI *thread_api = ThreadAPI::getThreadAPI();
  const ThreadAPI::LockSemantics semantics =
      thread_api->describeLockSemantics(inst);
  return semantics.is_acquire && semantics.mode == ThreadAPI::LockMode::Shared;
}

OwnershipKind RAIILockTracker::getOwnershipKind(const llvm::CallBase *ctor) {
  if (!ctor) {
    return OwnershipKind::Unknown;
  }

  const auto *func = ctor->getCalledFunction();
  if (!func) {
    func = llvm::dyn_cast<llvm::Function>(
        ctor->getCalledOperand()->stripPointerCasts());
  }
  if (!func || !func->hasName()) {
    return OwnershipKind::Unknown;
  }

  llvm::StringRef name = func->getName();
  if (CppThreadingModel::isDeferLockConstructor(name)) {
    return OwnershipKind::Deferred;
  }
  if (CppThreadingModel::isTryToLockConstructor(name)) {
    return OwnershipKind::Try;
  }
  if (CppThreadingModel::isAdoptLockConstructor(name)) {
    return OwnershipKind::Adopt;
  }
  return OwnershipKind::Immediate;
}

const llvm::Value *
RAIILockTracker::findLockObjectForConstructor(const llvm::CallBase *ctor) {
  if (!ctor || ctor->getNumOperands() == 0)
    return nullptr;

  // The 'this' pointer is typically the first argument. Preserve constant-
  // offset GEP identity so distinct struct fields (e.g. s.g1 vs s.g2) do not
  // collapse onto the enclosing struct base.
  llvm::Value *thisPtr = ctor->getArgOperand(0);
  if (!thisPtr)
    return nullptr;

  thisPtr = thisPtr->stripPointerCasts();
  if (llvm::isa<llvm::GEPOperator>(thisPtr)) {
    return thisPtr;
  }
  if (const llvm::Value *base = llvm::getUnderlyingObject(thisPtr, 32)) {
    return base->stripPointerCasts();
  }
  return thisPtr;
}

bool RAIILockTracker::constructorCanReachWithoutReconstruction(
    const llvm::CallBase *ctor, const llvm::Instruction *target,
    const llvm::Value *lockObject) {
  if (!ctor || !target || !lockObject ||
      ctor->getFunction() != target->getFunction()) {
    return false;
  }

  struct WorkItem {
    const llvm::BasicBlock *block;
    bool initial_visit;
  };
  std::deque<WorkItem> worklist;
  std::unordered_set<const llvm::BasicBlock *> visited_from_entry;
  worklist.push_back({ctor->getParent(), true});

  while (!worklist.empty()) {
    WorkItem item = worklist.front();
    worklist.pop_front();

    auto it = item.block->begin();
    if (item.initial_visit) {
      it = std::next(ctor->getIterator());
    }

    bool reconstructed = false;
    for (; it != item.block->end(); ++it) {
      const llvm::Instruction *inst = &*it;
      if (inst == target) {
        return true;
      }
      if (!isRAIILockConstructor(inst)) {
        continue;
      }
      const auto *other_ctor = llvm::dyn_cast<llvm::CallBase>(inst);
      if (other_ctor && other_ctor != ctor &&
          findLockObjectForConstructor(other_ctor) == lockObject) {
        reconstructed = true;
        break;
      }
    }
    if (reconstructed) {
      continue;
    }

    for (const llvm::BasicBlock *succ : llvm::successors(item.block)) {
      if (visited_from_entry.insert(succ).second) {
        worklist.push_back({succ, false});
      }
    }
  }
  return false;
}

std::vector<const llvm::Value *>
RAIILockTracker::extractUnderlyingLocks(const llvm::CallBase *ctor) {
  std::vector<const llvm::Value *> locks;
  if (!ctor) {
    return locks;
  }

  const auto *func = ctor->getCalledFunction();
  if (!func) {
    func = llvm::dyn_cast<llvm::Function>(
        ctor->getCalledOperand()->stripPointerCasts());
  }
  llvm::StringRef name = func ? func->getName() : llvm::StringRef();
  unsigned last_lock_arg = ctor->arg_size();
  if ((CppThreadingModel::isAdoptLockConstructor(name) ||
       CppThreadingModel::isDeferLockConstructor(name) ||
       CppThreadingModel::isTryToLockConstructor(name)) &&
      last_lock_arg > 2) {
    last_lock_arg = 2;
  }

  for (unsigned idx = 1; idx < last_lock_arg; ++idx) {
    const llvm::Value *lock = ctor->getArgOperand(idx);
    if (lock) {
      locks.push_back(lock);
    }
  }

  return locks;
}

std::vector<const llvm::Instruction *>
RAIILockTracker::findDestructorsForLockObject(const llvm::Value *lockObject,
                                              const llvm::Function *F) {
  std::vector<const llvm::Instruction *> destructors;
  bool hasExplicitDestructor = false;

  if (!lockObject || !F)
    return destructors;

  auto addIfMissing = [&](const llvm::Instruction *inst) {
    if (!inst) {
      return;
    }
    if (std::find(destructors.begin(), destructors.end(), inst) ==
        destructors.end()) {
      destructors.push_back(inst);
    }
  };

  auto sameLockSlot = [](const llvm::Value *lhs, const llvm::Value *rhs) {
    if (!lhs || !rhs)
      return false;
    lhs = lhs->stripPointerCasts();
    rhs = rhs->stripPointerCasts();
    if (lhs == rhs)
      return true;
    const llvm::Value *lhsBase = llvm::isa<llvm::GEPOperator>(lhs)
                                     ? lhs
                                     : llvm::getUnderlyingObject(lhs, 32);
    const llvm::Value *rhsBase = llvm::isa<llvm::GEPOperator>(rhs)
                                     ? rhs
                                     : llvm::getUnderlyingObject(rhs, 32);
    if (lhsBase && rhsBase &&
        lhsBase->stripPointerCasts() == rhsBase->stripPointerCasts()) {
      return true;
    }
    const auto *lhsInst = llvm::dyn_cast<llvm::Instruction>(lhs);
    const auto *rhsInst = llvm::dyn_cast<llvm::Instruction>(rhs);
    const llvm::Module *M =
        lhsInst && lhsInst->getModule()
            ? lhsInst->getModule()
            : (rhsInst ? rhsInst->getModule() : nullptr);
    if (M && lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy()) {
      int64_t lhsOff = 0;
      int64_t rhsOff = 0;
      const llvm::Value *lb =
          llvm::GetPointerBaseWithConstantOffset(lhs, lhsOff, M->getDataLayout());
      const llvm::Value *rb =
          llvm::GetPointerBaseWithConstantOffset(rhs, rhsOff, M->getDataLayout());
      if (lb && rb && lb->stripPointerCasts() == rb->stripPointerCasts() &&
          lhsOff == rhsOff) {
        return true;
      }
    }
    return false;
  };

  // Look for destructor calls that operate on this lock object
  for (llvm::const_inst_iterator I = inst_begin(F), E = inst_end(F); I != E;
       ++I) {
    const llvm::Instruction *inst = &*I;

    if (!isRAIILockDestructor(inst))
      continue;

    const auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
    if (!call)
      continue;

    // Check if this destructor operates on our lock object
    if (call->arg_size() > 0) {
      llvm::Value *thisPtr = call->getArgOperand(0)->stripPointerCasts();
      if (sameLockSlot(thisPtr, lockObject)) {
        hasExplicitDestructor = true;
        addIfMissing(inst);
      }
    }
  }

  // If no explicit destructors found, look for lifetime.end intrinsics
  // or function exits as implicit destructor locations
  if (!hasExplicitDestructor) {
    for (llvm::const_inst_iterator I = inst_begin(F), E = inst_end(F); I != E;
         ++I) {
      const llvm::Instruction *inst = &*I;

      // Check for llvm.lifetime.end
      if (const auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(inst)) {
        if (intrinsic->getIntrinsicID() == llvm::Intrinsic::lifetime_end) {
          llvm::Value *tracked =
              intrinsic->getArgOperand(1)->stripPointerCasts();
          if (sameLockSlot(tracked, lockObject)) {
            addIfMissing(inst);
          }
        }
      }
    }
  }

  return destructors;
}

void RAIILockTracker::processConstructor(const llvm::CallBase *ctor,
                                         const llvm::Function *F) {
  const llvm::Value *lockObj = findLockObjectForConstructor(ctor);
  if (!lockObj)
    return;

  LockLifetime lifetime;
  lifetime.lockObject = lockObj;
  lifetime.constructor = ctor;
  lifetime.underlyingLocks = extractUnderlyingLocks(ctor);
  lifetime.ownership = getOwnershipKind(ctor);
  const llvm::Function *ctorFunc = ctor->getCalledFunction();
  if (!ctorFunc) {
    ctorFunc = llvm::dyn_cast<llvm::Function>(
        ctor->getCalledOperand()->stripPointerCasts());
  }
  lifetime.isScoped = ctorFunc && CppThreadingModel::isScopedLockConstructor(
                                      ctorFunc->getName());
  lifetime.sharedModes.assign(lifetime.underlyingLocks.size(),
                              isSharedLock(ctor));

  // Keep only destructor/lifetime-end sites that belong to this constructor
  // instance. Reused wrapper storage can carry multiple disjoint lifetimes.
  for (const llvm::Instruction *inst :
       findDestructorsForLockObject(lockObj, F)) {
    if (!inst ||
        !constructorCanReachWithoutReconstruction(ctor, inst, lockObj)) {
      continue;
    }
    lifetime.destructors.push_back(inst);
  }
  lifetime.hasPreciseLifetimeEnd = !lifetime.destructors.empty();
  if (!lifetime.hasPreciseLifetimeEnd) {
    if (ctor->getParent() != &F->getEntryBlock()) {
      lifetime.impreciseLifetimeBoundary =
          findImpreciseLifetimeBoundary(lockObj, F, nullptr);
    }
  }

  lockLifetimes.emplace(lockObj, std::move(lifetime));
}

void RAIILockTracker::analyzeFunction(const llvm::Function *F) {
  if (!F)
    return;

  // Clear previous state
  lockLifetimes.clear();
  processedDestructors.clear();

  // First pass: find all RAII lock constructors
  for (llvm::const_inst_iterator I = inst_begin(F), E = inst_end(F); I != E;
       ++I) {
    const llvm::Instruction *inst = &*I;

    if (!isRAIILockConstructor(inst))
      continue;

    const auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
    if (call) {
      processConstructor(call, F);
    }
  }
}

const LockLifetime *
RAIILockTracker::getLockLifetime(const llvm::Value *lockObject) const {
  auto it = lockLifetimes.find(lockObject);
  if (it != lockLifetimes.end()) {
    return &it->second;
  }
  return nullptr;
}

} // namespace RAIILock

/**
 * @file LinuxKernelRCUAnalysis.cpp
 * @brief Linux Kernel RCU Analysis Implementation
 *
 * @author Lotus Analysis Framework
 * @date 2026
 */

#include "Concurrency/LinuxKernel/LinuxKernelRCUAnalysis.h"

#include "Concurrency/LinuxKernel/LinuxKernelProcessModel.h"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <llvm/Analysis/PostDominators.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Instructions.h>

using namespace llvm;

namespace kernel {

void LinuxKernelRCUAnalysis::analyzeRCU() {
  read_sections_.clear();
  grace_periods_.clear();
  inst_must_rcu_sections_.clear();
  rcu_diagnostics_.clear();

  identifyReadSections();
  identifyGracePeriods();
  matchCallbacksToGracePeriods();

  rcu_diagnostics_["total_read_sections"] = read_sections_.size();
  rcu_diagnostics_["total_grace_periods"] = grace_periods_.size();
}

void LinuxKernelRCUAnalysis::identifyReadSections() {
  // Compute CFG-sensitive minimum RCU nesting depth per (flavor, domain) so
  // temporary unlock/relock gaps or branch-only locks never mask missing RCU
  // read-side sections.
  using RCUKey = std::pair<RCUFlavor, const Value *>;
  using DepthMap = std::map<RCUKey, unsigned>;

  auto intersectDepths = [](const DepthMap &lhs, const DepthMap &rhs) {
    DepthMap merged;
    for (const auto &entry : lhs) {
      auto it = rhs.find(entry.first);
      if (it != rhs.end()) {
        unsigned depth = std::min(entry.second, it->second);
        if (depth > 0) {
          merged[entry.first] = depth;
        }
      }
    }
    return merged;
  };

  for (const Function &function : process_model_.getModule()) {
    if (function.isDeclaration() || function.empty()) {
      continue;
    }
    std::map<const BasicBlock *, DepthMap> in_depths;
    std::map<const BasicBlock *, DepthMap> out_depths;
    std::set<const BasicBlock *> initialized;
    std::vector<const BasicBlock *> worklist;
    const BasicBlock *entry = &function.getEntryBlock();
    in_depths[entry] = {};
    initialized.insert(entry);
    worklist.push_back(entry);

    while (!worklist.empty()) {
      const BasicBlock *block = worklist.back();
      worklist.pop_back();
      DepthMap state = in_depths[block];
      for (const Instruction &inst : *block) {
        for (const KernelOperation *op :
             process_model_.getOperationsForInstruction(&inst)) {
          RCUKey key{op->rcu_flavor, op->rcu_domain};
          if (op->kind == OperationKind::RCU_READ_LOCK) {
            state[key] = std::min(state[key] + 1U, 16U);
          } else if (op->kind == OperationKind::RCU_READ_UNLOCK) {
            auto it = state.find(key);
            if (it != state.end()) {
              if (it->second <= 1U) {
                state.erase(it);
              } else {
                --it->second;
              }
            }
          }
        }
      }
      if (out_depths.count(block) != 0 && out_depths[block] == state) {
        continue;
      }
      out_depths[block] = state;
      for (const BasicBlock *succ : successors(block)) {
        if (initialized.insert(succ).second) {
          in_depths[succ] = state;
          worklist.push_back(succ);
        } else {
          DepthMap merged = intersectDepths(in_depths[succ], state);
          if (merged != in_depths[succ]) {
            in_depths[succ] = std::move(merged);
            worklist.push_back(succ);
          }
        }
      }
    }

    for (const BasicBlock &block : function) {
      if (initialized.count(&block) == 0) {
        continue;
      }
      DepthMap state = in_depths[&block];
      for (const Instruction &inst : block) {
        if (!state.empty()) {
          auto &active = inst_must_rcu_sections_[&inst];
          for (const auto &entry_kv : state) {
            if (entry_kv.second > 0) {
              active.insert(entry_kv.first);
            }
          }
        }
        for (const KernelOperation *op :
             process_model_.getOperationsForInstruction(&inst)) {
          RCUKey key{op->rcu_flavor, op->rcu_domain};
          if (op->kind == OperationKind::RCU_READ_LOCK) {
            state[key] = std::min(state[key] + 1U, 16U);
          } else if (op->kind == OperationKind::RCU_READ_UNLOCK) {
            auto it = state.find(key);
            if (it != state.end()) {
              if (it->second <= 1U) {
                state.erase(it);
              } else {
                --it->second;
              }
            }
          }
        }
      }
    }
  }

  struct OpenSection {
    const KernelOperation *outer = nullptr;
    unsigned depth = 0;
  };
  std::map<std::tuple<const Function *, RCUFlavor, const Value *>, OpenSection>
      open_sections;

  for (const auto &op : process_model_.getAllOperations()) {
    auto key =
        std::make_tuple(op.inst->getFunction(), op.rcu_flavor, op.rcu_domain);
    auto &open = open_sections[key];
    if (op.kind == OperationKind::RCU_READ_LOCK) {
      if (open.depth++ == 0) {
        open.outer = &op;
      }
      continue;
    }

    if (op.kind != OperationKind::RCU_READ_UNLOCK || open.depth == 0) {
      continue;
    }
    if (--open.depth != 0) {
      continue;
    }

    RCUCriticalSection section;
    section.read_lock = open.outer->inst;
    section.read_unlock = op.inst;
    section.function = op.inst->getFunction();
    section.domain = op.rcu_domain;
    section.flavor = op.rcu_flavor;

    DominatorTree dominators(*const_cast<Function *>(section.function));
    PostDominatorTree post_dominators;
    post_dominators.recalculate(*const_cast<Function *>(section.function));

    for (const KernelOperation *candidate :
         process_model_.getOperationsInFunction(section.function)) {
      if (!dominators.dominates(section.read_lock, candidate->inst) ||
          !post_dominators.dominates(section.read_unlock, candidate->inst)) {
        continue;
      }
      if (candidate->kind == OperationKind::RCU_DEREFERENCE ||
          candidate->kind == OperationKind::RCU_ASSIGN ||
          candidate->kind == OperationKind::ATOMIC_READ ||
          candidate->kind == OperationKind::ATOMIC_RMW) {
        section.protected_accesses.push_back(candidate->inst);
      }
    }

    read_sections_.push_back(section);
    open.outer = nullptr;
  }
}

void LinuxKernelRCUAnalysis::identifyGracePeriods() {
  for (const auto &op : process_model_.getAllOperations()) {
    if (op.kind != OperationKind::RCU_SYNC &&
        op.kind != OperationKind::RCU_CALL) {
      continue;
    }

    RCUGracePeriod grace_period;
    grace_period.sync_inst = op.inst;
    grace_period.function = op.inst->getFunction();
    grace_period.domain = op.rcu_domain;
    grace_period.flavor = op.rcu_flavor;
    if (op.kind == OperationKind::RCU_CALL) {
      grace_period.callbacks.push_back(op.inst);
    }
    grace_periods_.push_back(grace_period);
  }
}

void LinuxKernelRCUAnalysis::matchCallbacksToGracePeriods() {
  for (auto &section : read_sections_) {
    for (const auto &grace_period : grace_periods_) {
      const KernelOperation *grace_op =
          process_model_.getOperationForInstruction(grace_period.sync_inst);
      if (grace_op == nullptr || grace_op->kind != OperationKind::RCU_SYNC) {
        continue;
      }
      if (grace_period.function != section.function) {
        continue;
      }
      if (grace_period.flavor != section.flavor ||
          grace_period.domain != section.domain) {
        continue;
      }
      DominatorTree dominators(*const_cast<Function *>(section.function));
      if (!dominators.dominates(section.read_unlock, grace_period.sync_inst)) {
        continue;
      }
      section.has_sync = true;
      section.sync_point = grace_period.sync_inst;
      break;
    }
  }
}

bool LinuxKernelRCUAnalysis::isWithinRCUSection(
    const Instruction *inst, RCUFlavor required_flavor,
    const Value *required_domain) const {
  if (inst == nullptr) {
    return false;
  }
  auto found = inst_must_rcu_sections_.find(inst);
  if (found == inst_must_rcu_sections_.end()) {
    return false;
  }
  for (const auto &active : found->second) {
    const RCUFlavor active_flavor = active.first;
    const Value *active_domain = active.second;
    if (required_flavor != RCUFlavor::UNKNOWN &&
        active_flavor != RCUFlavor::UNKNOWN &&
        active_flavor != required_flavor) {
      continue;
    }
    if (required_flavor == RCUFlavor::SRCU || required_domain != nullptr) {
      if (active_domain == nullptr || required_domain == nullptr ||
          !process_model_.mustAlias(active_domain, required_domain)) {
        continue;
      }
    }
    return true;
  }
  return false;
}

const LinuxKernelRCUAnalysis::RCUCriticalSection *
LinuxKernelRCUAnalysis::getEnclosingSection(const Instruction *inst) const {
  if (inst == nullptr) {
    return nullptr;
  }

  for (const auto &section : read_sections_) {
    if (section.function != inst->getFunction()) {
      continue;
    }
    DominatorTree dominators(*const_cast<Function *>(section.function));
    PostDominatorTree post_dominators;
    post_dominators.recalculate(*const_cast<Function *>(section.function));
    if (!dominators.dominates(section.read_lock, inst) ||
        (section.read_unlock != nullptr &&
         !post_dominators.dominates(section.read_unlock, inst))) {
      continue;
    }
    return &section;
  }

  return nullptr;
}

std::vector<const Instruction *>
LinuxKernelRCUAnalysis::findReadSideWithoutGracePeriod() const {
  // Readers do not owe a grace period.  Reclamation is an updater-side
  // obligation after unpublishing an object.
  return {};
}

std::vector<std::pair<const Instruction *, const Instruction *>>
LinuxKernelRCUAnalysis::findRCUConflicts() const {
  // Reader/updater overlap is a normal property of RCU.  A conflict requires
  // an explicit unsafe reclamation relation, not merely an assignment during
  // a lexically scanned reader section.
  return {};
}

std::vector<const Instruction *>
LinuxKernelRCUAnalysis::findRCUDoubleFree() const {
  // Multiple callback submissions involving the same domain are not a double
  // free.  Proving duplicate reclamation requires callback/lifetime state.
  return {};
}

std::vector<const Instruction *>
LinuxKernelRCUAnalysis::findDerefAfterFree() const {
  // synchronize_rcu() waits for pre-existing readers; it does not free an
  // object.  Do not invent a release point from a grace-period call.
  return {};
}

std::vector<const Instruction *>
LinuxKernelRCUAnalysis::findUnsafeReclamation() const {
  std::vector<const Instruction *> result;
  std::map<const Function *, std::unique_ptr<DominatorTree>> dominators;

  for (const auto &reclaim : process_model_.getAllOperations()) {
    if (reclaim.kind != OperationKind::RCU_RECLAIM ||
        reclaim.rcu_target == nullptr) {
      continue;
    }

    auto findRetiredUnpublish = [&](const Value *target)
        -> const KernelOperation * {
      std::vector<const Value *> worklist;
      std::set<const Value *> visited;
      if (target != nullptr) {
        worklist.push_back(target);
      }
      while (!worklist.empty()) {
        const Value *curr = worklist.back();
        worklist.pop_back();
        if (curr == nullptr) {
          continue;
        }
        curr = curr->stripPointerCasts();
        if (!visited.insert(curr).second) {
          continue;
        }
        if (const auto *inst = dyn_cast<Instruction>(curr)) {
          const KernelOperation *op =
              process_model_.getOperationForInstruction(inst);
          if (op != nullptr && op->kind == OperationKind::RCU_ASSIGN &&
              op->returns_retired_pointer) {
            return op;
          }
        }
        if (const auto *phi = dyn_cast<PHINode>(curr)) {
          for (const Value *incoming : phi->incoming_values()) {
            worklist.push_back(incoming);
          }
        } else if (const auto *sel = dyn_cast<SelectInst>(curr)) {
          worklist.push_back(sel->getTrueValue());
          worklist.push_back(sel->getFalseValue());
        } else if (const auto *load = dyn_cast<LoadInst>(curr)) {
          if (const auto *slot =
                  dyn_cast<AllocaInst>(load->getPointerOperand()->stripPointerCasts())) {
            for (const User *user : slot->users()) {
              if (const auto *store = dyn_cast<StoreInst>(user)) {
                if (store->getPointerOperand()->stripPointerCasts() == slot) {
                  worklist.push_back(store->getValueOperand());
                }
              }
            }
          }
        }
      }
      return nullptr;
    };

    const KernelOperation *unpublish = findRetiredUnpublish(reclaim.rcu_target);
    if (unpublish == nullptr) {
      continue;
    }

    const Function *function = reclaim.inst->getFunction();
    auto &dt = dominators[function];
    if (!dt) {
      dt = std::make_unique<DominatorTree>(*const_cast<Function *>(function));
    }

    bool safe = false;
    for (const auto &sync : process_model_.getAllOperations()) {
      if (sync.kind != OperationKind::RCU_SYNC ||
          sync.inst->getFunction() != function ||
          sync.rcu_flavor != unpublish->rcu_flavor ||
          sync.rcu_domain != unpublish->rcu_domain) {
        continue;
      }
      if (dt->dominates(unpublish->inst, sync.inst) &&
          dt->dominates(sync.inst, reclaim.inst)) {
        safe = true;
        break;
      }
    }
    if (!safe) {
      result.push_back(reclaim.inst);
    }
  }

  return result;
}

std::vector<const Instruction *>
LinuxKernelRCUAnalysis::findDerefInWrongSection() const {
  std::vector<const Instruction *> result;
  for (const auto &op : process_model_.getAllOperations()) {
    if (op.kind == OperationKind::RCU_DEREFERENCE && op.requires_rcu_section &&
        !isWithinRCUSection(op.inst, op.rcu_flavor, op.rcu_domain)) {
      result.push_back(op.inst);
    }
  }
  return result;
}

} // namespace kernel

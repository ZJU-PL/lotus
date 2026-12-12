#include "Analysis/Profile/Hot.h"

#include <algorithm>
#include <cassert>
#include <utility>

#include <llvm/IR/CFG.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>

namespace lotus {
namespace analysis {
namespace profile {

Hot::Hot(llvm::Module &module, BFIProvider get_bfi, BPIProvider get_bpi)
    : get_bfi_(std::move(get_bfi)), get_bpi_(std::move(get_bpi)) {
  analyzeProfiles(module);
}

bool Hot::isAvailable(void) const { return hasBeenExecuted(); }

void Hot::analyzeProfiles(llvm::Module &module) {
  size_t total_bbs = 0;
  size_t defined_funcs = 0;
  for (auto &function : module) {
    if (!function.empty()) {
      ++defined_funcs;
      total_bbs += function.size();
    }
  }
  bb_profiles_.reserve(total_bbs);
  function_profiles_.reserve(defined_funcs);

  for (auto &function : module) {
    if (function.empty()) {
      continue;
    }

    auto &bfi = get_bfi_(function);
    auto &bpi = get_bpi_(function);
    auto &fn_profile = function_profiles_[&function];

    for (auto &basic_block : function) {
      auto count = bfi.getBlockProfileCount(&basic_block);
      const uint64_t invocations = count.hasValue() ? count.getValue() : 0;
      const uint64_t static_insts = static_cast<uint64_t>(
          std::distance(basic_block.begin(), basic_block.end()));
      const uint64_t self_insts = invocations * static_insts;

      if (&function.getEntryBlock() == &basic_block) {
        fn_profile.invocations = invocations;
      }
      fn_profile.self_insts += self_insts;
      module_self_insts_ += self_insts;

      auto &bb_prof = bb_profiles_[&basic_block];
      bb_prof.invocations = invocations;
      bb_prof.static_insts = static_insts;
      bb_prof.total_insts = self_insts;

      for (auto *successor : llvm::successors(&basic_block)) {
        auto probability = bpi.getEdgeProbability(&basic_block, successor);
        if (probability.isUnknown()) {
          continue;
        }
        auto numerator = static_cast<double>(probability.getNumerator());
        auto denominator = static_cast<double>(probability.getDenominator());
        setBranchFrequency(&basic_block, successor, numerator / denominator);
      }
    }
  }

  computeProgramInvocations(module);
}

uint64_t Hot::getStaticInstructions(
    const llvm::Instruction *instruction) const {
  assert(instruction != nullptr);
  return 1;
}

bool Hot::hasBeenExecuted(const llvm::Instruction *instruction) const {
  return getInvocations(instruction) > 0;
}

uint64_t Hot::getInvocations(const llvm::Instruction *instruction) const {
  assert(instruction != nullptr);
  auto invocations = getInvocations(instruction->getParent());

  auto *call = llvm::dyn_cast<llvm::CallBase>(instruction);
  if (!call) {
    return invocations;
  }

  auto *callee = call->getCalledFunction();
  if (!callee || callee->empty()) {
    return invocations;
  }

  return std::min(invocations, getInvocations(callee));
}

uint64_t Hot::getSelfInstructions(const llvm::Instruction *instruction) const {
  return getInvocations(instruction);
}

uint64_t Hot::getTotalInstructions(const llvm::Instruction *instruction) const {
  auto it = instruction_total_insts_.find(instruction);
  if (it != instruction_total_insts_.end()) {
    return it->second;
  }
  return getInvocations(instruction);
}

double Hot::getDynamicTotalInstructionCoverage(
    const llvm::Instruction *instruction) const {
  auto module_total = getTotalInstructions();
  if (module_total == 0) {
    return 0;
  }
  return static_cast<double>(getTotalInstructions(instruction)) /
         static_cast<double>(module_total);
}

uint64_t Hot::getStaticInstructions(
    const llvm::BasicBlock *basic_block) const {
  assert(basic_block != nullptr);
  auto it = bb_profiles_.find(basic_block);
  if (it != bb_profiles_.end()) {
    return it->second.static_insts;
  }
  return static_cast<uint64_t>(
      std::distance(basic_block->begin(), basic_block->end()));
}

uint64_t Hot::getStaticInstructions(
    const llvm::BasicBlock *basic_block,
    const std::function<bool(const llvm::Instruction *)> &predicate) const {
  assert(basic_block != nullptr);
  uint64_t count = 0;
  for (const auto &instruction : *basic_block) {
    if (predicate(&instruction)) {
      ++count;
    }
  }
  return count;
}

bool Hot::hasBeenExecuted(const llvm::BasicBlock *basic_block) const {
  return getInvocations(basic_block) > 0;
}

uint64_t Hot::getInvocations(const llvm::BasicBlock *basic_block) const {
  assert(basic_block != nullptr);
  auto it = bb_profiles_.find(basic_block);
  return it == bb_profiles_.end() ? 0 : it->second.invocations;
}

uint64_t Hot::getSelfInstructions(const llvm::BasicBlock *basic_block) const {
  assert(basic_block != nullptr);
  auto it = bb_profiles_.find(basic_block);
  if (it != bb_profiles_.end()) {
    return it->second.invocations * it->second.static_insts;
  }
  return 0;
}

uint64_t Hot::getTotalInstructions(const llvm::BasicBlock *basic_block) const {
  assert(basic_block != nullptr);
  auto it = bb_profiles_.find(basic_block);
  if (it != bb_profiles_.end()) {
    return it->second.total_insts;
  }
  return 0;
}

uint64_t Hot::getStaticInstructions(const llvm::Loop *loop) const {
  assert(loop != nullptr);
  uint64_t count = 0;
  for (auto *basic_block : loop->blocks()) {
    count += getStaticInstructions(basic_block);
  }
  return count;
}

uint64_t Hot::getStaticInstructions(
    const llvm::Loop *loop,
    const std::function<bool(const llvm::Instruction *)> &predicate) const {
  assert(loop != nullptr);
  uint64_t count = 0;
  for (auto *basic_block : loop->blocks()) {
    count += getStaticInstructions(basic_block, predicate);
  }
  return count;
}

bool Hot::hasBeenExecuted(const llvm::Loop *loop) const {
  return getInvocations(loop) > 0;
}

uint64_t Hot::getInvocations(const llvm::Loop *loop) const {
  assert(loop != nullptr);
  auto *preheader = loop->getLoopPreheader();
  if (preheader) {
    return getInvocations(preheader);
  }
  return getInvocations(loop->getHeader());
}

uint64_t Hot::getIterations(const llvm::Loop *loop) const {
  assert(loop != nullptr);
  auto *header = loop->getHeader();
  auto header_invocations = getInvocations(header);
  uint64_t successor_invocations = 0;
  for (auto *successor : llvm::successors(header)) {
    if (loop->contains(successor)) {
      successor_invocations += getInvocations(successor);
    }
  }
  return header_invocations == successor_invocations ? header_invocations
                                                     : header_invocations - 1;
}

uint64_t Hot::getSelfInstructions(const llvm::Loop *loop) const {
  uint64_t total = 0;
  for (auto *basic_block : loop->blocks()) {
    total += getSelfInstructions(basic_block);
  }
  return total;
}

uint64_t Hot::getTotalInstructions(const llvm::Loop *loop) const {
  uint64_t total = 0;
  for (auto *basic_block : loop->blocks()) {
    total += getTotalInstructions(basic_block);
  }
  return total;
}

double Hot::getDynamicTotalInstructionCoverage(const llvm::Loop *loop) const {
  auto module_total = getTotalInstructions();
  if (module_total == 0) {
    return 0;
  }
  return static_cast<double>(getTotalInstructions(loop)) /
         static_cast<double>(module_total);
}

double Hot::getAverageTotalInstructionsPerInvocation(
    const llvm::Loop *loop) const {
  auto invocations = getInvocations(loop);
  if (invocations == 0) {
    return 0;
  }
  return static_cast<double>(getTotalInstructions(loop)) /
         static_cast<double>(invocations);
}

double Hot::getAverageLoopIterationsPerInvocation(const llvm::Loop *loop) const {
  auto invocations = getInvocations(loop);
  if (invocations == 0) {
    return 0;
  }
  return static_cast<double>(getIterations(loop)) /
         static_cast<double>(invocations);
}

double Hot::getAverageTotalInstructionsPerIteration(const llvm::Loop *loop) const {
  auto iterations = getAverageLoopIterationsPerInvocation(loop);
  if (iterations == 0) {
    return 0;
  }
  return getAverageTotalInstructionsPerInvocation(loop) / iterations;
}

uint64_t Hot::getStaticInstructions(
    const lotus::analysis::loop::LoopStructure *loop) const {
  assert(loop != nullptr);
  uint64_t count = 0;
  for (auto *basic_block : loop->getBasicBlocks()) {
    count += getStaticInstructions(basic_block);
  }
  return count;
}

uint64_t Hot::getStaticInstructions(
    const lotus::analysis::loop::LoopStructure *loop,
    const std::function<bool(const llvm::Instruction *)> &predicate) const {
  assert(loop != nullptr);
  uint64_t count = 0;
  for (auto *basic_block : loop->getBasicBlocks()) {
    count += getStaticInstructions(basic_block, predicate);
  }
  return count;
}

bool Hot::hasBeenExecuted(
    const lotus::analysis::loop::LoopStructure *loop) const {
  return getInvocations(loop) > 0;
}

uint64_t Hot::getInvocations(
    const lotus::analysis::loop::LoopStructure *loop) const {
  assert(loop != nullptr);
  auto *preheader = loop->getPreHeader();
  return preheader ? getInvocations(preheader) : getInvocations(loop->getHeader());
}

uint64_t Hot::getIterations(
    const lotus::analysis::loop::LoopStructure *loop) const {
  assert(loop != nullptr);
  auto *header = loop->getHeader();
  auto header_invocations = getInvocations(header);
  uint64_t successor_invocations = 0;
  for (auto *successor : llvm::successors(header)) {
    if (loop->isIncluded(successor)) {
      successor_invocations += getInvocations(successor);
    }
  }
  return header_invocations == successor_invocations ? header_invocations
                                                     : header_invocations - 1;
}

uint64_t Hot::getSelfInstructions(
    const lotus::analysis::loop::LoopStructure *loop) const {
  uint64_t total = 0;
  for (auto *basic_block : loop->getBasicBlocks()) {
    total += getSelfInstructions(basic_block);
  }
  return total;
}

uint64_t Hot::getTotalInstructions(
    const lotus::analysis::loop::LoopStructure *loop) const {
  uint64_t total = 0;
  for (auto *basic_block : loop->getBasicBlocks()) {
    total += getTotalInstructions(basic_block);
  }
  return total;
}

double Hot::getDynamicTotalInstructionCoverage(
    const lotus::analysis::loop::LoopStructure *loop) const {
  auto module_total = getTotalInstructions();
  if (module_total == 0) {
    return 0;
  }
  return static_cast<double>(getTotalInstructions(loop)) /
         static_cast<double>(module_total);
}

double Hot::getAverageTotalInstructionsPerInvocation(
    const lotus::analysis::loop::LoopStructure *loop) const {
  auto invocations = getInvocations(loop);
  if (invocations == 0) {
    return 0;
  }
  return static_cast<double>(getTotalInstructions(loop)) /
         static_cast<double>(invocations);
}

double Hot::getAverageLoopIterationsPerInvocation(
    const lotus::analysis::loop::LoopStructure *loop) const {
  auto invocations = getInvocations(loop);
  if (invocations == 0) {
    return 0;
  }
  return static_cast<double>(getIterations(loop)) /
         static_cast<double>(invocations);
}

double Hot::getAverageTotalInstructionsPerIteration(
    const lotus::analysis::loop::LoopStructure *loop) const {
  auto iterations = getAverageLoopIterationsPerInvocation(loop);
  if (iterations == 0) {
    return 0;
  }
  return getAverageTotalInstructionsPerInvocation(loop) / iterations;
}

uint64_t Hot::getStaticInstructions(const llvm::Function *function) const {
  assert(function != nullptr);
  uint64_t total = 0;
  for (const auto &basic_block : *function) {
    total += getStaticInstructions(&basic_block);
  }
  return total;
}

uint64_t Hot::getStaticInstructions(
    const llvm::Function *function,
    const std::function<bool(const llvm::Instruction *)> &predicate) const {
  assert(function != nullptr);
  uint64_t total = 0;
  for (const auto &basic_block : *function) {
    total += getStaticInstructions(&basic_block, predicate);
  }
  return total;
}

bool Hot::hasBeenExecuted(const llvm::Function *function) const {
  return getInvocations(function) > 0;
}

uint64_t Hot::getInvocations(const llvm::Function *function) const {
  assert(function != nullptr);
  auto it = function_profiles_.find(function);
  return it == function_profiles_.end() ? 0 : it->second.invocations;
}

uint64_t Hot::getSelfInstructions(const llvm::Function *function) const {
  auto it = function_profiles_.find(function);
  return it == function_profiles_.end() ? 0 : it->second.self_insts;
}

uint64_t Hot::getTotalInstructions(const llvm::Function *function) const {
  auto it = function_profiles_.find(function);
  return it == function_profiles_.end() ? 0 : it->second.total_insts;
}

double Hot::getDynamicTotalInstructionCoverage(
    const llvm::Function *function) const {
  auto module_total = getTotalInstructions();
  if (module_total == 0) {
    return 0;
  }
  return static_cast<double>(getTotalInstructions(function)) /
         static_cast<double>(module_total);
}

bool Hot::hasBeenExecuted(void) const { return getSelfInstructions() > 0; }

uint64_t Hot::getInvocations(void) const { return hasBeenExecuted() ? 1 : 0; }

uint64_t Hot::getSelfInstructions(void) const { return module_self_insts_; }

uint64_t Hot::getTotalInstructions(void) const { return getSelfInstructions(); }

double Hot::getBranchFrequency(const llvm::BasicBlock *source,
                               const llvm::BasicBlock *target) const {
  auto it = branch_probability_.find(std::make_pair(source, target));
  return it == branch_probability_.end() ? 0 : it->second;
}

void Hot::computeProgramInvocations(llvm::Module &module) {
  computeTotalInstructions(module);
}

void Hot::computeTotalInstructions(llvm::Module &module) {
  llvm::DenseSet<const llvm::Function *> acyclic_finalized;
  llvm::DenseSet<const llvm::Function *> evaluation_stack;

  for (auto &function : module) {
    if (function.empty() || acyclic_finalized.count(&function)) {
      continue;
    }
    evaluation_stack.clear();
    computeTotalInstructions(function, evaluation_stack, acyclic_finalized);
  }

  for (auto &function : module) {
    if (function.empty()) {
      continue;
    }
    auto fn_it = function_profiles_.find(&function);
    if (fn_it == function_profiles_.end() || fn_it->second.invocations == 0) {
      continue;
    }

    auto total = fn_it->second.total_insts;
    auto invocations = fn_it->second.invocations;
    auto per_invocation = total / invocations;
    auto leftover = total;
    const llvm::Instruction *last_caller = nullptr;

    for (auto &use : function.uses()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
      if (!call) {
        continue;
      }
      auto *caller_bb = call->getParent();
      const uint64_t bb_inv = getInvocations(caller_bb);
      const uint64_t call_inv = std::min(bb_inv, invocations);
      if (call_inv == 0) {
        continue;
      }
      auto *caller = static_cast<const llvm::Instruction *>(call);
      last_caller = caller;
      auto caller_total = per_invocation * call_inv;
      instruction_total_insts_[caller] = caller_total + 1;
      leftover -= caller_total;
    }

    if (leftover > 0 && last_caller) {
      instruction_total_insts_[last_caller] += leftover;
    }
  }

  // Finalize per-BB total instruction counts so getTotalInstructions(BB) is
  // O(1) and getTotalInstructions(Loop) is O(|BBs|).
  for (auto &function : module) {
    if (function.empty()) {
      continue;
    }
    for (auto &basic_block : function) {
      auto &bb_prof = bb_profiles_[&basic_block];
      if (bb_prof.invocations == 0) {
        bb_prof.total_insts = 0;
        continue;
      }
      uint64_t total = bb_prof.invocations * bb_prof.static_insts;
      for (const auto &instruction : basic_block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (!call) {
          continue;
        }
        auto inst_it = instruction_total_insts_.find(call);
        if (inst_it != instruction_total_insts_.end()) {
          total = total - bb_prof.invocations + inst_it->second;
          continue;
        }
        auto *callee = call->getCalledFunction();
        if (callee && !callee->empty()) {
          const uint64_t call_inv =
              std::min(bb_prof.invocations, getInvocations(callee));
          total = total - bb_prof.invocations + call_inv;
        }
      }
      bb_prof.total_insts = total;
    }
  }
}

bool Hot::computeTotalInstructions(
    llvm::Function &function,
    llvm::DenseSet<const llvm::Function *> &evaluation_stack,
    llvm::DenseSet<const llvm::Function *> &acyclic_finalized) {
  evaluation_stack.insert(&function);

  auto fn_it = function_profiles_.find(&function);
  if (fn_it == function_profiles_.end() || fn_it->second.invocations == 0) {
    setFunctionTotalInstructions(&function, 0);
    acyclic_finalized.insert(&function);
    return false;
  }

  bool hit_cycle = false;
  uint64_t total = 0;
  for (auto &basic_block : function) {
    auto bb_it = bb_profiles_.find(&basic_block);
    if (bb_it == bb_profiles_.end() || bb_it->second.invocations == 0) {
      continue;
    }
    const uint64_t bb_invocations = bb_it->second.invocations;
    total += bb_invocations * bb_it->second.static_insts;

    for (auto &instruction : basic_block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (!call) {
        continue;
      }
      auto *callee = call->getCalledFunction();
      if (!callee || callee->empty()) {
        continue;
      }
      const uint64_t callee_invocations = getInvocations(callee);
      const uint64_t instruction_invocations =
          std::min(bb_invocations, callee_invocations);
      total -= (bb_invocations - instruction_invocations);
      if (instruction_invocations == 0) {
        continue;
      }

      uint64_t callee_total = 0;
      if (!isFunctionTotalInstructionsAvailable(*callee)) {
        if (evaluation_stack.count(callee)) {
          callee_total = 1;
          hit_cycle = true;
        } else {
          if (computeTotalInstructions(*callee, evaluation_stack,
                                       acyclic_finalized)) {
            hit_cycle = true;
          }
          callee_total = getTotalInstructions(callee);
        }
      } else {
        callee_total = getTotalInstructions(callee);
      }

      if (callee_total == 0) {
        continue;
      }
      total += (callee_total / callee_invocations) * instruction_invocations;
    }
  }

  setFunctionTotalInstructions(&function, total);
  if (!hit_cycle) {
    acyclic_finalized.insert(&function);
  }
  return hit_cycle;
}

void Hot::setBasicBlockInvocations(const llvm::BasicBlock *basic_block,
                                   uint64_t invocations) {
  assert(basic_block != nullptr);
  auto *function = basic_block->getParent();
  if (&function->getEntryBlock() == basic_block) {
    function_profiles_[function].invocations = invocations;
  }
  bb_profiles_[basic_block].invocations = invocations;
}

void Hot::setFunctionTotalInstructions(const llvm::Function *function,
                                       uint64_t total_instructions) {
  auto &prof = function_profiles_[function];
  prof.total_insts = total_instructions;
  prof.has_total_insts = true;
}

bool Hot::isFunctionTotalInstructionsAvailable(
    const llvm::Function &function) const {
  auto it = function_profiles_.find(&function);
  return it != function_profiles_.end() && it->second.has_total_insts;
}

void Hot::setBranchFrequency(const llvm::BasicBlock *source,
                             const llvm::BasicBlock *target,
                             double branch_frequency) {
  branch_probability_[std::make_pair(source, target)] = branch_frequency;
}

} // namespace profile
} // namespace analysis
} // namespace lotus

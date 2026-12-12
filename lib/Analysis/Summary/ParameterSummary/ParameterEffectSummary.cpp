#include "Analysis/Summary/ParameterSummary/ParameterEffectSummary.h"
#include "Analysis/Summary/ParameterSummary/ResourceTable.h"

#include <cstdint>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Module.h>

namespace lotus::analysis::parametersummary {
namespace {

const llvm::Value *normalizeValue(const llvm::Value *value) {
  return value == nullptr ? nullptr : value->stripPointerCasts();
}

bool lookupParamIndex(const llvm::DenseMap<const llvm::Value *, unsigned> &params,
                      const llvm::Value *value, unsigned &param_index) {
  auto it = params.find(normalizeValue(value));
  if (it == params.end())
    return false;
  param_index = it->second;
  return true;
}

llvm::DenseMap<const llvm::Value *, unsigned>
buildParamIndexMap(const llvm::Function &function) {
  llvm::DenseMap<const llvm::Value *, unsigned> params;
  for (const llvm::Argument &argument : function.args())
    params[normalizeValue(&argument)] = argument.getArgNo();
  return params;
}

llvm::SmallPtrSet<const llvm::Value *, 8>
collectReturnedValues(const llvm::Function &function) {
  llvm::SmallPtrSet<const llvm::Value *, 8> returned_values;
  for (const llvm::BasicBlock &bb : function) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret)
      continue;
    if (const llvm::Value *value = normalizeValue(ret->getReturnValue()))
      returned_values.insert(value);
  }
  return returned_values;
}

ParameterEffectSummary buildDeclarationSummary(
    const llvm::Function &function, const ResourceTable &table) {
  ParameterEffectSummary summary;
  summary.func = &function;

  llvm::StringRef name = function.getName();
  if (table.hasRole(name, ResourceRole::Deallocator) ||
      table.hasRole(name, ResourceRole::Release) ||
      table.hasRole(name, ResourceRole::Unlock)) {
    summary.paramFreed[0] = true;
  }
  if (table.hasRole(name, ResourceRole::Dereference))
    summary.paramDereferenced[0] = true;
  if (table.hasRole(name, ResourceRole::Allocator))
    summary.returnIsAllocated = true;

  return summary;
}

bool hasTopologicalOrdering(llvm::Module &module) {
  // Only defined non-intrinsic functions can have outgoing direct-call edges
  // and thus participate in a cycle.
  llvm::DenseMap<const llvm::Function *, uint32_t> func_ids;
  llvm::SmallVector<const llvm::Function *, 32> defined_funcs;
  for (const llvm::Function &function : module) {
    if (function.isIntrinsic() || function.isDeclaration())
      continue;
    uint32_t id = static_cast<uint32_t>(defined_funcs.size());
    func_ids[&function] = id;
    defined_funcs.push_back(&function);
  }

  const size_t n = defined_funcs.size();
  if (n == 0)
    return true;

  std::vector<llvm::SmallVector<uint32_t, 4>> adj(n);
  llvm::SmallPtrSet<const llvm::Function *, 8> seen_callees;
  for (size_t id = 0; id < n; ++id) {
    seen_callees.clear();
    const llvm::Function *function = defined_funcs[id];
    for (const llvm::Instruction &instruction : llvm::instructions(*function)) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (!call)
        continue;
      const llvm::Function *callee = call->getCalledFunction();
      if (!callee || callee->isIntrinsic() || callee->isDeclaration())
        continue;
      if (callee == function)
        return false; // Immediate self-cycle.
      if (!seen_callees.insert(callee).second)
        continue;
      auto it = func_ids.find(callee);
      if (it != func_ids.end())
        adj[id].push_back(it->second);
    }
  }

  // Iterative 3-color DFS: 0 = unvisited, 1 = on stack, 2 = done.
  std::vector<uint8_t> color(n, 0);
  llvm::SmallVector<std::pair<uint32_t, size_t>, 32> stack;
  for (uint32_t start = 0; start < n; ++start) {
    if (color[start] != 0)
      continue;
    color[start] = 1;
    stack.push_back({start, 0});
    while (!stack.empty()) {
      auto &top = stack.back();
      const auto &neighbors = adj[top.first];
      if (top.second < neighbors.size()) {
        uint32_t next = neighbors[top.second++];
        if (color[next] == 1)
          return false;
        if (color[next] == 0) {
          color[next] = 1;
          stack.push_back({next, 0});
        }
      } else {
        color[top.first] = 2;
        stack.pop_back();
      }
    }
  }

  return true;
}

ParameterEffectSummary computeDefinedFunctionSummary(
    const llvm::Function &function, const ParameterEffectSummaryMap &summaries,
    bool compose_transitively) {
  ParameterEffectSummary summary;
  summary.func = &function;

  auto params = buildParamIndexMap(function);
  llvm::SmallPtrSet<const llvm::Value *, 8> returned_values;
  if (compose_transitively)
    returned_values = collectReturnedValues(function);

  for (const llvm::Instruction &instruction : llvm::instructions(function)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      unsigned param_index = 0;
      if (lookupParamIndex(params, load->getPointerOperand(), param_index))
        summary.paramDereferenced[param_index] = true;
      continue;
    }

    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      unsigned param_index = 0;
      if (lookupParamIndex(params, store->getPointerOperand(), param_index))
        summary.paramDereferenced[param_index] = true;
      continue;
    }

    const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (!call || !compose_transitively)
      continue;

    const llvm::Function *callee = call->getCalledFunction();
    if (!callee)
      continue;

    auto callee_it = summaries.find(callee);
    if (callee_it == summaries.end())
      continue;

    const ParameterEffectSummary &callee_summary = callee_it->second;
    for (unsigned arg_index = 0; arg_index < call->arg_size(); ++arg_index) {
      unsigned param_index = 0;
      if (!lookupParamIndex(params, call->getArgOperand(arg_index), param_index))
        continue;

      if (callee_summary.paramFreed.lookup(arg_index))
        summary.paramFreed[param_index] = true;
      if (callee_summary.paramDereferenced.lookup(arg_index))
        summary.paramDereferenced[param_index] = true;
    }

    if (callee_summary.returnIsAllocated && !call->getType()->isVoidTy() &&
        returned_values.contains(normalizeValue(call))) {
      summary.returnIsAllocated = true;
    }
  }

  return summary;
}

} // namespace

ParameterEffectSummaryMap computeParameterEffectSummaries(
    llvm::Module &module, const ResourceTable &table) {
  ParameterEffectSummaryMap summaries;
  const bool compose_transitively = hasTopologicalOrdering(module);

  for (llvm::Function &function : module) {
    if (function.isIntrinsic())
      continue;
    if (function.isDeclaration()) {
      summaries[&function] = buildDeclarationSummary(function, table);
    }
  }

  for (llvm::Function &function : module) {
    if (function.isIntrinsic() || function.isDeclaration())
      continue;
    summaries[&function] =
        computeDefinedFunctionSummary(function, summaries, compose_transitively);
  }

  return summaries;
}

ParameterEffectSummaryMap computeParameterEffectSummaries(llvm::Module &module) {
  ResourceTable table = ResourceTable::fromModuleSpecs(module);
  return computeParameterEffectSummaries(module, table);
}

} // namespace lotus::analysis::parametersummary

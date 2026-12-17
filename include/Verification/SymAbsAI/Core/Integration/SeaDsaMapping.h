#pragma once

#include "llvm/IR/InstrTypes.h"

#include "Alias/UnificationBased/seadsa/Mapper.hh"

namespace symabs_ai {

/// Seed the SeaDSA simulation with the callee's globals, return and pointer
/// arguments. Do not use mkCell (or getCell on globals) here: both can create
/// new graph nodes during what must be a read-only client query.
inline bool mapCallCells(const llvm::CallBase &call,
                         const llvm::Function &target, seadsa::Graph &callee,
                         seadsa::Graph &caller,
                         seadsa::SimulationMapper &mapper) {
  if (call.isInlineAsm() || call.arg_size() < target.arg_size())
    return false;

  auto bind = [&](const seadsa::Cell &formal, const llvm::Value &actual) {
    if (formal.isNull())
      return true;
    const auto *cell = caller.findCell(actual);
    if (!cell || cell->isNull())
      return false;
    seadsa::Cell copy = *cell;
    return mapper.insert(formal, copy);
  };

  for (const auto &kv : callee.globals())
    if (!bind(*kv.second, *kv.first))
      return false;
  if (callee.hasRetCell(target) && !bind(callee.getRetCell(target), call))
    return false;
  for (const auto &arg : target.args()) {
    const auto *formal = callee.findCell(arg);
    if (!arg.getType()->isPointerTy() || !formal)
      continue;
    const auto *actual = call.getArgOperand(arg.getArgNo());
    if (!actual->getType()->isPointerTy() || !bind(*formal, *actual))
      return false;
  }
  return true;
}

} // namespace symabs_ai

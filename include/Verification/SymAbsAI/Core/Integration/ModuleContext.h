/**
 * @file ModuleContext.h
 * @brief Top-level SymAbsAI context for an LLVM module, owning the
 * Z3 context, configuration, and optional dynamic result store.
 */
#pragma once

#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"
#include "Verification/SymAbsAI/Core/Integration/ResultStore.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Utils.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include <llvm/Analysis/TargetLibraryInfo.h>
#include <z3++.h>

namespace llvm {
class Function;
class CallInst;
class ReturnInst;
class DataLayout;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus

namespace symabs_ai {
class Analyzer;
class FunctionContext;
class HeapRegionOracle;

/**
 * Encapsulates module-wide state needed by SymAbsAI analyses.
 *
 * Responsible for constructing per-function `FunctionContext`s, managing
 * shared SMT infrastructure (Z3 context, data layout, library info), and
 * optionally synthesizing summary formulas for functions.
 */
class ModuleContext {
private:
  llvm::Module *Module_;
  configparser::Config Config_;
  mutable unique_ptr<z3::context> Z3Context_;
  unique_ptr<ResultStore> Store_;
  mutable std::set<llvm::Function *> RecurFuncs_;
  mutable std::map<llvm::Function *, z3::expr> FormulaCache_;
  mutable int RecurDepth_ = 0;
  unique_ptr<llvm::DataLayout> DataLayout_;
  unique_ptr<llvm::TargetLibraryInfo> TLI_;
  const HeapRegionOracle *ExternalOracle_ = nullptr;
  mutable std::shared_ptr<lotus::AliasAnalysisWrapper> OwnedAA_;
  mutable unique_ptr<HeapRegionOracle> OwnedOracle_;
  mutable bool TriedAutoOracle_ = false;
  mutable std::map<RegionKey, uint32_t> RegionSlotIds_;

  z3::expr formulaForBuiltin(llvm::Function *function) const;
  z3::expr substituteReturn(z3::expr formula, ValueMapping vmap,
                            llvm::ReturnInst *ret) const;
  std::set<z3::symbol> getSharedSymbols(FunctionContext *fctx) const;

public:
  static std::string readGlobalString(llvm::Module *module, const char *name);

  ModuleContext(llvm::Module *module, configparser::Config config);
  ~ModuleContext();

  void setHeapRegionOracle(const HeapRegionOracle *oracle);
  const HeapRegionOracle *getHeapRegionOracle() const;
  uint32_t getOrAssignRegionSlot(const RegionKey &key) const;
  std::optional<uint32_t> findRegionSlotId(const RegionKey &key) const;

  z3::expr formulaFor(llvm::Function *function) const;

  unique_ptr<FunctionContext> createFunctionContext(llvm::Function *f) const;

  ResultStore *getResultStore() const { return Store_.get(); }
  llvm::DataLayout *getDataLayout() const { return DataLayout_.get(); }
  llvm::TargetLibraryInfo *getTargetLibraryInfo() const { return TLI_.get(); }

  z3::context &getZ3() const { return *Z3Context_; }
  configparser::Config getConfig() const { return Config_; }

  z3::symbol getReturnSymbol() const {
    return Z3Context_->str_symbol("__RETURN__");
  }
};
} // namespace symabs_ai

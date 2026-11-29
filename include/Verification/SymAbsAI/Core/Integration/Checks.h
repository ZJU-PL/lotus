/**
 * @file Checks.h
 * @brief Checker helpers for assertion violation and runtime/memory-safety reporting.
 *
 * Provides structured Route-B post-analysis checkers (Assertion, DivisionByZero,
 * ShiftOutOfBounds, SignedIntOverflow, NullDereference, BufferOverflow) on top
 * of SymAbsAI abstract states, plus backward-compatible CLI helper functions.
 */
#pragma once

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instruction.h>

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace llvm {
class CallBase;
class raw_ostream;
} // namespace llvm

namespace z3 {
class solver;
} // namespace z3

namespace symabs_ai {
class AbstractValue;
class Analyzer;
class Fragment;
class FunctionContext;
class InstructionSemantics;
class ValueMapping;

enum class PropertyKind {
  Assertion,
  DivisionByZero,
  ShiftOutOfBounds,
  SignedIntOverflow,
  NullDereference,
  BufferOverflow,
};

enum class PropertyVerdict {
  Safe,
  Warning,
  Error,
  Unreachable,
};

struct PropertyCheckFinding {
  PropertyKind kind = PropertyKind::Assertion;
  PropertyVerdict verdict = PropertyVerdict::Warning;
  const llvm::Function *function = nullptr;
  const llvm::BasicBlock *block = nullptr;
  const llvm::Instruction *instruction = nullptr;
  std::string detail;
};

struct PropertyKindCounts {
  std::size_t safe = 0;
  std::size_t warning = 0;
  std::size_t error = 0;
  std::size_t unreachable = 0;

  std::size_t total() const { return safe + warning + error + unreachable; }
  std::size_t potentialViolations() const { return warning + error; }
};

struct PropertyCheckReport {
  std::vector<PropertyKind> properties;
  std::vector<PropertyCheckFinding> findings;
  std::map<PropertyKind, PropertyKindCounts> byProperty;
  PropertyKindCounts totals;

  void addFinding(PropertyCheckFinding finding);
  void print(llvm::raw_ostream &out, bool includeSafeAndUnreachable = false) const;
};

const char *propertyKindName(PropertyKind kind);
const char *propertyVerdictName(PropertyVerdict verdict);

/// Parse a comma-separated property spec string. Supported tokens:
///   assertion | assert | reachability
///   divzero | division-by-zero | dbz
///   shift | shiftoob | shift-oob
///   overflow | signed-overflow | soverflow
///   null | nullderef | null-deref
///   bof | buffer-overflow | bounds
///   memsafety (NullDereference, BufferOverflow)
///   runtime (DivisionByZero, ShiftOutOfBounds, SignedIntOverflow, NullDereference, BufferOverflow)
///   all (all 6 property kinds)
bool parseSymAbsPropertySpecs(llvm::StringRef spec,
                              std::vector<PropertyKind> &out,
                              std::string &errorMsg);

using SymAbsCallAssumptionHook = std::function<void(
    const llvm::CallBase &, z3::solver &, InstructionSemantics &,
    const Fragment &, const ValueMapping &)>;

/// Route-B per-block checker: given an abstract state valid at entry to \p bb
/// (after PHIs, before non-PHI instructions), incrementally steps a Z3 solver
/// across \p bb and evaluates every requested property at each check site
/// before stepping that instruction's transition.
void checkBlockWithSymAbsState(
    const FunctionContext &fctx, llvm::BasicBlock *bb,
    const AbstractValue *entryState, llvm::ArrayRef<PropertyKind> properties,
    PropertyCheckReport &report,
    const SymAbsCallAssumptionHook &callAssumptionHook = {});

/// Run Route-B property checks over all basic blocks in \p targetFunc using
/// \p analyzer->at(&BB).
PropertyCheckReport checkFunctionProperties(
    Analyzer *analyzer, llvm::Function *targetFunc,
    llvm::ArrayRef<PropertyKind> properties);

} // namespace symabs_ai

/**
 * Runs the assertion violation check on the given function using the
 * provided analyzer state. Prints results to llvm::outs().
 * @param analyzer The SymAbsAI analyzer with computed abstract state.
 * @param targetFunc The function to check for assertion violations.
 * @returns A small non-negative number of potential violations; clamps large counts.
 */
int runAssertionCheck(symabs_ai::Analyzer *analyzer,
                      llvm::Function *targetFunc);

/**
 * Runs a memory-safety check (NullDereference + BufferOverflow) using Route-B
 * post-analysis queries on the analyzer state. Prints results to llvm::outs().
 * @param analyzer The SymAbsAI analyzer with computed abstract state.
 * @param targetFunc The function to check for memory-safety violations.
 * @returns A small non-negative number of potential violations; clamps large counts.
 */
int runMemSafetyCheck(symabs_ai::Analyzer *analyzer,
                      llvm::Function *targetFunc);

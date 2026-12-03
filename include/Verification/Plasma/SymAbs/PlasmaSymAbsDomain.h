//===-- Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h -----------------------===//
//
// SymAbsAI-backed Plasma domain implemented using whole-block CFG edges, with an
// SMT fallback for segmented intra-block transfers that do not fit
// bestTransformer's fragment shape.
//
// The public PlasmaSymAbs helpers remain intraprocedural, but this domain lazily
// materializes per-function SymAbsAI state so EnterCall / ReturnSummary
// transitions can preserve direct-call interprocedural semantics when used via
// IcfgInterpreter.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Support/PlasmaLogger.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/Fragment.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

namespace llvm {
class CallBase;
} // namespace llvm

namespace z3 {
class expr;
} // namespace z3

namespace symabs_ai {
class FunctionContext;
class FragmentDecomposition;
class ModuleContext;
} // namespace symabs_ai

namespace lotus {
namespace plasma {

using SymAbsState = std::shared_ptr<symabs_ai::AbstractValue>;

class PlasmaSymAbsDomain final : public AbstractDomain<Transition, SymAbsState> {
public:
  using Label = Transition;
  using State = SymAbsState;

  /// post() logs progress via PlasmaLogger when log level is Debug or higher.
  PlasmaSymAbsDomain(const symabs_ai::FunctionContext &fctx,
                   const symabs_ai::DomainConstructor &domainCtor,
                   const symabs_ai::Analyzer &analyzer)
      : fctx_(fctx), domainCtor_(domainCtor), analyzer_(analyzer) {}
  ~PlasmaSymAbsDomain() override;

  State top() const override;
  State bottom() const override { return nullptr; }
  bool isBottom(const State &s) const override { return !s || s->isBottom(); }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return isBottom(a);
    return (*a) <= (*b);
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    std::unique_ptr<symabs_ai::AbstractValue> out(a->clone());
    out->joinWith(*b);
    return State(out.release());
  }

  State widen(const State &previous, const State &next) const override {
    if (isBottom(previous))
      return next;
    if (isBottom(next))
      return previous;
    std::unique_ptr<symabs_ai::AbstractValue> out(previous->clone());
    out->joinWith(*next);
    out->widen();
    return State(out.release());
  }

  State meet(const State &a, const State &b) const override;
  bool supportsMeet() const override { return true; }

  State post(const Label &t, const State &in) const override;
  bool supportsSplitBlockTransfer() const override { return false; }
  State postCall(const Label &t, const State &callerState) const override;
  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override;

  /// Create a location-appropriate bottom value (SymAbsAI makeBottom).
  State makeBottomAt(llvm::BasicBlock *bb, bool after) const;

  /// Create a location-appropriate top value.
  State makeTopAt(llvm::BasicBlock *bb, bool after) const;

  /// Return (lazily materializing if needed) the FunctionContext used for \p fn.
  const symabs_ai::FunctionContext &
  functionContextFor(const llvm::Function *fn) const;

  /// Return (lazily materializing if needed) the Analyzer used for \p fn.
  const symabs_ai::Analyzer &analyzerFor(const llvm::Function *fn) const;

  /// Callback returning a caller-context Z3 constraint binding a CallBase's
  /// result given the callee summary AbstractValue* (used when context-sensitive
  /// call summaries are enabled).
  using ReturnSummaryResolver = std::function<std::optional<z3::expr>(
      const llvm::CallBase &, const symabs_ai::FunctionContext &,
      const symabs_ai::ValueMapping &, const llvm::Function *,
      const symabs_ai::AbstractValue *)>;

  void setContextSensitiveCallSummaries(bool enabled) {
    contextSensitiveSummaries_ = enabled;
  }
  void setReturnSummaryResolver(ReturnSummaryResolver resolver) {
    returnSummaryResolver_ = std::move(resolver);
  }

private:
  struct Bundle {
    std::unique_ptr<symabs_ai::FunctionContext> fctx;
    std::unique_ptr<symabs_ai::FragmentDecomposition> fragDecomp;
    symabs_ai::DomainConstructor domainCtor;
    std::unique_ptr<symabs_ai::Analyzer> analyzer;
  };

  State fallbackPost(const Label &t, const State &in) const;
  State fallbackReturnSummary(const Label &t, const State &in) const;
  State projectEnterCall(const Label &t, const State &callerState) const;
  State projectEnterCallTarget(const llvm::Function *callee,
                               llvm::BasicBlock *calleeEntry,
                               llvm::BasicBlock *callerBB,
                               const llvm::CallBase *call,
                               const State &callerState) const;
  bool supportsBestTransformer(const Label &t) const;
  const Bundle &bundleFor(const llvm::Function *fn) const;
  const Bundle &bundleFor(const Label &t) const;
  const Bundle &bundleFor(llvm::BasicBlock *bb) const;
  State makeBottomAt(const Bundle &bundle, llvm::BasicBlock *bb,
                     bool after) const;
  State makeTopAt(const Bundle &bundle, llvm::BasicBlock *bb, bool after) const;
  const symabs_ai::FunctionContext &rootContext() const { return fctx_; }

  const symabs_ai::FunctionContext &fctx_;
  const symabs_ai::DomainConstructor &domainCtor_;
  const symabs_ai::Analyzer &analyzer_;
  bool contextSensitiveSummaries_ = false;
  ReturnSummaryResolver returnSummaryResolver_;
  mutable std::uint64_t postCount_ = 0;
  mutable std::unordered_map<const llvm::Function *, std::unique_ptr<Bundle>>
      bundles_;
};

} // namespace plasma
} // namespace lotus


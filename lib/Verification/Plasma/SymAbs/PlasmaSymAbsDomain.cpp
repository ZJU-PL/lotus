#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"

#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"

#include "Verification/Plasma/Support/PlasmaLogger.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"
#include "Verification/SymAbsAI/Core/Foundation/FloatingPointModel.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Foundation/InstructionSemantics.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/Combinators.h"
#include "Verification/SymAbsAI/Domains/Product.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <stdexcept>
#include <string>
#include <vector>

using namespace lotus::plasma;

namespace {

const llvm::Instruction *firstNonPhi(const llvm::BasicBlock *bb) {
  if (!bb)
    return nullptr;
  for (const llvm::Instruction &I : *bb) {
    if (!llvm::isa<llvm::PHINode>(&I))
      return &I;
  }
  return nullptr;
}

llvm::BasicBlock *transitionTarget(const Transition &t) {
  return t.target ? t.target : symabs_ai::Fragment::EXIT;
}

bool isBlockEntryPoint(const Transition &t) {
  return t.sourceOrdinal == 0 && (!t.target || t.targetOrdinal == 0);
}

const llvm::Function *owningFunction(llvm::BasicBlock *bb) {
  if (!bb || bb == symabs_ai::Fragment::EXIT) {
    return nullptr;
  }
  return bb->getParent();
}

bool isRepresentableSortType(const symabs_ai::FunctionContext &fctx,
                             llvm::Type *type) {
  if (!type)
    return false;
  if (type->isIntegerTy() || type->isPointerTy())
    return true;
  return type->isFloatingPointTy() &&
         fctx.getFloatingPointModel().supportsType(type);
}

z3::expr valueExprAtCall(const symabs_ai::FunctionContext &fctx,
                         const symabs_ai::ValueMapping &vm,
                         llvm::Value *value) {
  if (fctx.isRepresentedValue(value)) {
    return vm.getFullRepresentation(value);
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    return makeConstantInt(&fctx.getZ3(), constant);
  }
  if (llvm::isa<llvm::ConstantPointerNull>(value)) {
    return fctx.getMemoryModel().make_nullptr();
  }
  return vm.getFullRepresentation(value);
}

z3::expr directCallSummaryFormula(const symabs_ai::FunctionContext &fctx,
                                  const symabs_ai::ValueMapping &vmBefore,
                                  const symabs_ai::ValueMapping &vmAfter,
                                  const llvm::CallBase &call) {
  auto &z3 = fctx.getZ3();
  llvm::Function *callee = call.getCalledFunction();
  if (!callee) {
    return z3.bool_val(true);
  }

  const auto &mctx = fctx.getModuleContext();
  z3::expr rawExpr = mctx.formulaFor(callee);
  z3::expr_vector src(z3), dst(z3);

  auto *formalIt = callee->arg_begin();
  auto *formalEnd = callee->arg_end();
  const auto *actualIt = call.arg_begin();
  const auto *actualEnd = call.arg_end();
  const std::string callTag =
      std::to_string(reinterpret_cast<std::uintptr_t>(&call));
  unsigned argIdx = 0;
  for (; formalIt != formalEnd && actualIt != actualEnd;
       ++formalIt, ++actualIt, ++argIdx) {
    llvm::Value *actual = *actualIt;
    if (actual->getType()->isMetadataTy() || !formalIt->hasName()) {
      continue;
    }
    if (!isRepresentableSortType(fctx, formalIt->getType())) {
      continue;
    }
    z3::sort formalSort = fctx.sortForType(formalIt->getType());
    const std::string formalName = formalIt->getName().str();
    if (isRepresentableSortType(fctx, actual->getType())) {
      z3::expr actualExpr = valueExprAtCall(fctx, vmBefore, actual);
      if (z3::eq(actualExpr.get_sort(), formalSort)) {
        src.push_back(z3.constant(formalName.c_str(), formalSort));
        dst.push_back(actualExpr);
        continue;
      }
    }
    const std::string freshArg = "__UNMATCHED_ARG_" + callTag + "_" +
                                 std::to_string(argIdx);
    src.push_back(z3.constant(formalName.c_str(), formalSort));
    dst.push_back(z3.constant(freshArg.c_str(), formalSort));
  }

  if (isRepresentableSortType(fctx, callee->getReturnType())) {
    z3::sort retSort = fctx.sortForType(callee->getReturnType());
    if (!call.getType()->isVoidTy() &&
        isRepresentableSortType(fctx, call.getType())) {
      z3::expr resultExpr =
          vmAfter.getFullRepresentation(const_cast<llvm::CallBase *>(&call));
      if (z3::eq(resultExpr.get_sort(), retSort)) {
        src.push_back(z3.constant(mctx.getReturnSymbol(), retSort));
        dst.push_back(resultExpr);
      } else {
        const std::string freshRet = "__UNMATCHED_RET_" + callTag;
        src.push_back(z3.constant(mctx.getReturnSymbol(), retSort));
        dst.push_back(z3.constant(freshRet.c_str(), retSort));
      }
    } else {
      const std::string freshRet = "__UNMATCHED_RET_" + callTag;
      src.push_back(z3.constant(mctx.getReturnSymbol(), retSort));
      dst.push_back(z3.constant(freshRet.c_str(), retSort));
    }
  }

  z3::expr result = rawExpr.substitute(src, dst);
  if (callee->onlyReadsMemory() || callee->doesNotAccessMemory() ||
      call.getMetadata("symbolic_abstraction")) {
    result = result && (vmBefore.memory() == vmAfter.memory());
  } else {
    result = result && fctx.getMemoryModel().callInst(vmBefore.memory(),
                                                      vmAfter.memory(), call);
  }
  return result;
}

z3::expr
preserveUnchangedRepresentedValues(const symabs_ai::FunctionContext &fctx,
                                   const symabs_ai::Fragment &frag,
                                   const symabs_ai::ValueMapping &vmBefore,
                                   const symabs_ai::ValueMapping &vmAfter) {
  z3::expr preserved = fctx.getZ3().bool_val(true);
  for (const auto &value : fctx.representedValues()) {
    llvm::Value *llvmValue = value;
    if (!frag.defines(llvmValue)) {
      preserved = preserved && (vmBefore.getFullRepresentation(llvmValue) ==
                                vmAfter.getFullRepresentation(llvmValue));
    }
  }
  return preserved;
}

} // namespace

PlasmaSymAbsDomain::~PlasmaSymAbsDomain() = default;

SymAbsState PlasmaSymAbsDomain::top() const {
  llvm::Function *fn = fctx_.getFunction();
  if (!fn || fn->empty())
    return nullptr;
  llvm::BasicBlock *entry = &*fn->begin();
  return makeTopAt(entry, /*after=*/false);
}

namespace {

bool hasContradictoryProductConjunct(const symabs_ai::AbstractValue *val) {
  if (!val)
    return true;
  if (dynamic_cast<const symabs_ai::domains::If *>(val) != nullptr)
    return false;
  if (val->isBottom())
    return true;
  if (const auto *prod =
          dynamic_cast<const symabs_ai::domains::Product *>(val)) {
    for (const auto &child : prod->getValues()) {
      if (hasContradictoryProductConjunct(child.get()))
        return true;
    }
  }
  return false;
}

} // namespace

SymAbsState PlasmaSymAbsDomain::meet(const State &a, const State &b) const {
  if (isBottom(a) || isBottom(b))
    return bottom();
  if (a.get() == b.get())
    return a;
  if (a->isTop())
    return b;
  if (b->isTop())
    return a;
  if (!a->isJoinableWith(*b))
    return a;
  std::unique_ptr<symabs_ai::AbstractValue> out(a->clone());
  out->meetWith(*b);
  if (out->isBottom() || hasContradictoryProductConjunct(out.get()))
    return bottom();
  return State(out.release());
}

const PlasmaSymAbsDomain::Bundle &
PlasmaSymAbsDomain::bundleFor(const llvm::Function *fn) const {
  if (!fn || fn == fctx_.getFunction()) {
    static Bundle rootBundle{nullptr, nullptr, symabs_ai::DomainConstructor(),
                             nullptr};
    return rootBundle;
  }

  auto it = bundles_.find(fn);
  if (it != bundles_.end()) {
    return *it->second;
  }

  auto bundle = std::make_unique<Bundle>();
  auto fctx = fctx_.getModuleContext().createFunctionContext(
      const_cast<llvm::Function *>(fn));
  bundle->domainCtor = symabs_ai::DomainConstructor(fctx->getConfig());
  auto fragDecomp =
      std::make_unique<symabs_ai::FragmentDecomposition>(
          symabs_ai::FragmentDecomposition::For(*fctx));
  bundle->analyzer =
      symabs_ai::Analyzer::New(*fctx, *fragDecomp, bundle->domainCtor);
  bundle->fctx = std::move(fctx);
  bundle->fragDecomp = std::move(fragDecomp);

  auto inserted = bundles_.emplace(fn, std::move(bundle));
  return *inserted.first->second;
}

const PlasmaSymAbsDomain::Bundle &
PlasmaSymAbsDomain::bundleFor(const Label &t) const {
  if (const llvm::Function *fn = owningFunction(t.source)) {
    if (fn != fctx_.getFunction()) {
      return bundleFor(fn);
    }
  }
  if (const llvm::Function *fn = owningFunction(t.target)) {
    if (fn != fctx_.getFunction()) {
      return bundleFor(fn);
    }
  }
  if (t.callee && t.callee != fctx_.getFunction()) {
    return bundleFor(t.callee);
  }
  static Bundle rootBundle{nullptr, nullptr, symabs_ai::DomainConstructor(),
                           nullptr};
  return rootBundle;
}

const PlasmaSymAbsDomain::Bundle &
PlasmaSymAbsDomain::bundleFor(llvm::BasicBlock *bb) const {
  if (const llvm::Function *fn = owningFunction(bb)) {
    if (fn != fctx_.getFunction()) {
      return bundleFor(fn);
    }
  }
  static Bundle rootBundle{nullptr, nullptr, symabs_ai::DomainConstructor(),
                           nullptr};
  return rootBundle;
}

SymAbsState PlasmaSymAbsDomain::makeBottomAt(const Bundle &bundle,
                                           llvm::BasicBlock *bb,
                                           bool after) const {
  if (bundle.fctx) {
    auto v = bundle.domainCtor.makeBottom(*bundle.fctx, bb, after);
    return SymAbsState(v.release());
  }
  auto v = domainCtor_.makeBottom(fctx_, bb, after);
  return SymAbsState(v.release());
}

SymAbsState PlasmaSymAbsDomain::makeTopAt(const Bundle &bundle,
                                        llvm::BasicBlock *bb,
                                        bool after) const {
  SymAbsState v = makeBottomAt(bundle, bb, after);
  if (v) {
    v->havoc();
  }
  return v;
}

SymAbsState PlasmaSymAbsDomain::makeBottomAt(llvm::BasicBlock *bb,
                                           bool after) const {
  return makeBottomAt(bundleFor(bb), bb, after);
}

SymAbsState PlasmaSymAbsDomain::makeTopAt(llvm::BasicBlock *bb,
                                        bool after) const {
  return makeTopAt(bundleFor(bb), bb, after);
}

const symabs_ai::FunctionContext &
PlasmaSymAbsDomain::functionContextFor(const llvm::Function *fn) const {
  const Bundle &bundle = bundleFor(fn);
  return bundle.fctx ? *bundle.fctx : fctx_;
}

const symabs_ai::Analyzer &
PlasmaSymAbsDomain::analyzerFor(const llvm::Function *fn) const {
  const Bundle &bundle = bundleFor(fn);
  return bundle.analyzer ? *bundle.analyzer : analyzer_;
}

bool PlasmaSymAbsDomain::supportsBestTransformer(const Label &t) const {
  if (t.kind != TransitionKind::Edge || !t.source)
    return false;
  if (t.stopBefore != nullptr)
    return false;
  if (!isBlockEntryPoint(t))
    return false;
  const llvm::Instruction *blockStart = firstNonPhi(t.source);
  return t.segmentStart == nullptr || t.segmentStart == blockStart;
}

SymAbsState PlasmaSymAbsDomain::fallbackReturnSummary(const Label &t,
                                                    const State &in) const {
  const Bundle &bundle = bundleFor(owningFunction(t.source));
  const symabs_ai::FunctionContext &fctx = bundle.fctx ? *bundle.fctx : fctx_;
  const symabs_ai::Analyzer &analyzer = bundle.analyzer ? *bundle.analyzer
                                                        : analyzer_;
  const auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(t.call);
  if (!call) {
    return makeTopAt(bundle, transitionTarget(t), /*after=*/false);
  }
  if (const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call)) {
    auto frag =
        symabs_ai::FragmentDecomposition::FragmentForBody(fctx, t.source);
    symabs_ai::InstructionSemantics instSem(fctx, frag);
    auto vmIn = symabs_ai::ValueMapping::before(
        fctx, frag, const_cast<llvm::CallInst *>(callInst));
    auto vmOut = symabs_ai::ValueMapping::after(
        fctx, frag, const_cast<llvm::CallInst *>(callInst));

    z3::expr inFormula = in->toFormula(vmIn, fctx.getZ3());
    auto *mutCall = const_cast<llvm::CallInst *>(callInst);
    if (!callInst->getType()->isVoidTy() && !frag.defines(mutCall) &&
        fctx.isRepresentedValue(mutCall)) {
      z3::expr_vector src(fctx.getZ3()), dst(fctx.getZ3());
      z3::expr curRep = vmIn.getFullRepresentation(mutCall);
      const std::string oldName =
          "__SEG_OLD_CALL_" +
          std::to_string(reinterpret_cast<std::uintptr_t>(callInst));
      src.push_back(curRep);
      dst.push_back(fctx.getZ3().constant(oldName.c_str(), curRep.get_sort()));
      inFormula = inFormula.substitute(src, dst);
    }

    z3::expr phi = inFormula && instSem.visit(*mutCall);

    auto out = makeBottomAt(bundle, t.source, /*after=*/true);
    analyzer.strongestConsequence(out.get(), phi, vmOut);
    return out;
  }

  if (const auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(call)) {
    std::set<symabs_ai::Fragment::edge> edges;
    edges.insert({t.source, transitionTarget(t)});
    symabs_ai::Fragment frag(fctx, t.source, transitionTarget(t), edges,
                             /*includes_end_body=*/false);
    symabs_ai::InstructionSemantics instSem(fctx, frag);

    auto vmIn = symabs_ai::ValueMapping::before(
        fctx, frag, const_cast<llvm::InvokeInst *>(invoke));
    auto vmOut = symabs_ai::ValueMapping::atEnd(fctx, frag);

    z3::expr phi = in->toFormula(vmIn, fctx.getZ3());
    phi = phi && directCallSummaryFormula(fctx, vmIn, vmOut, *invoke);
    phi = phi && preserveUnchangedRepresentedValues(fctx, frag, vmIn, vmOut);

    for (llvm::BasicBlock *succ : llvm::successors(t.source)) {
      z3::expr edgeVar = fctx.getEdgeVariable(t.source, succ);
      phi = phi && (succ == t.target ? edgeVar : !edgeVar);
    }
    for (const auto &edge : frag.edges()) {
      for (llvm::Instruction &I : frag.edgePhis(edge)) {
        phi = phi && instSem.visit(I);
      }
    }

    auto out = makeBottomAt(bundle, t.target, /*after=*/false);
    analyzer.strongestConsequence(out.get(), phi, vmOut);
    return out;
  }

  return makeTopAt(bundle, transitionTarget(t), /*after=*/false);
}

SymAbsState PlasmaSymAbsDomain::projectEnterCallTarget(
    const llvm::Function *callee, llvm::BasicBlock *calleeEntry,
    llvm::BasicBlock *callerBB, const llvm::CallBase *call,
    const State &callerState) const {
  if (!call || !callee || !callerBB || !calleeEntry) {
    return callerState;
  }

  const Bundle &callerBundle = bundleFor(owningFunction(callerBB));
  const Bundle &calleeBundle = bundleFor(callee);
  const symabs_ai::FunctionContext &callerFctx =
      callerBundle.fctx ? *callerBundle.fctx : fctx_;
  const symabs_ai::FunctionContext &calleeFctx =
      calleeBundle.fctx ? *calleeBundle.fctx : fctx_;
  const symabs_ai::Analyzer &calleeAnalyzer =
      calleeBundle.analyzer ? *calleeBundle.analyzer : analyzer_;

  auto callerFrag =
      symabs_ai::FragmentDecomposition::FragmentForBody(callerFctx, callerBB);
  auto callerVm = symabs_ai::ValueMapping::before(
      callerFctx, callerFrag,
      const_cast<llvm::Instruction *>(llvm::cast<llvm::Instruction>(call)));
  auto calleeEntryFrag = symabs_ai::FragmentDecomposition::FragmentForBody(
      calleeFctx, calleeEntry);
  auto calleeVm = symabs_ai::ValueMapping::atBeginning(calleeFctx,
                                                       calleeEntryFrag);

  z3::expr phi = callerState->toFormula(callerVm, callerFctx.getZ3());
  const auto *oracle = callerFctx.getModuleContext().getHeapRegionOracle();
  const auto *rm = dynamic_cast<const symabs_ai::memory::RegionModel *>(
      &callerFctx.getMemoryModel());
  if (oracle && rm && oracle->hasSeaDsa()) {
    const auto enter = Transition::makeEnterCall(0, callerBB, calleeEntry, 0, 0,
                                                 callee, call);
    const RegionCallFrame frame(oracle, enter);
    // SSA memory names are local to a function. Two entry blocks can both be
    // named "entry": explicitly separate the states before the parallel copy.
    auto &z = callerFctx.getZ3();
    const z3::expr before(z, Z3_mk_fresh_const(z, "call_memory", rm->sort()));
    z3::expr_vector from(z), to(z);
    from.push_back(callerVm.memory());
    to.push_back(before);
    phi = phi.substitute(from, to);
    const z3::expr after = calleeVm.memory();
    phi = phi && rm->sameAllocationState(before, after);
    for (const auto &src : callerFctx.regionSlots()) {
      const auto key = frame.inputKey(src.key);
      const auto *dst = key ? calleeFctx.findRegionSlot(*key) : nullptr;
      if (!dst || dst->isPointer != src.isPointer || dst->intBits != src.intBits)
        continue;
      if (src.isPointer)
        phi = phi && (rm->slotPtrExpr(before, src.slotId) ==
                      rm->slotPtrExpr(after, dst->slotId));
      else
        phi = phi && (rm->slotIntExpr(before, src.slotId, src.intBits) ==
                      rm->slotIntExpr(after, dst->slotId, dst->intBits));
    }
  } else {
    phi = phi && (callerVm.memory() == calleeVm.memory());
  }

  unsigned actualIndex = 0;
  for (const auto &formal : callee->args()) {
    if (!calleeFctx.isRepresentedValue(const_cast<llvm::Argument *>(&formal))) {
      ++actualIndex;
      continue;
    }
    while (actualIndex < call->arg_size() &&
           call->getArgOperand(actualIndex)->getType()->isMetadataTy()) {
      ++actualIndex;
    }
    if (actualIndex >= call->arg_size()) {
      break;
    }
    llvm::Value *actual = call->getArgOperand(actualIndex);
    if (isRepresentableSortType(calleeFctx, formal.getType()) &&
        isRepresentableSortType(callerFctx, actual->getType())) {
      z3::expr formalExpr =
          calleeVm.getFullRepresentation(const_cast<llvm::Argument *>(&formal));
      z3::expr actualExpr = valueExprAtCall(callerFctx, callerVm, actual);
      if (z3::eq(formalExpr.get_sort(), actualExpr.get_sort())) {
        phi = phi && (formalExpr == actualExpr);
      }
    }
    ++actualIndex;
  }

  for (const auto &represented : calleeFctx.representedValues()) {
    llvm::Value *value = represented;
    if (llvm::isa<llvm::Argument>(value)) {
      continue;
    }
    if (callerFctx.isRepresentedValue(value)) {
      z3::expr calleeExpr = calleeVm.getFullRepresentation(value);
      z3::expr callerExpr = callerVm.getFullRepresentation(value);
      if (z3::eq(calleeExpr.get_sort(), callerExpr.get_sort())) {
        phi = phi && (calleeExpr == callerExpr);
      }
    }
  }

  auto out = makeBottomAt(calleeBundle, calleeEntry, /*after=*/false);
  calleeAnalyzer.strongestConsequence(out.get(), phi, calleeVm);
  return out;
}

SymAbsState PlasmaSymAbsDomain::projectEnterCall(const Label &t,
                                               const State &callerState) const {
  return projectEnterCallTarget(t.callee, t.target, t.source, t.call,
                                callerState);
}

SymAbsState PlasmaSymAbsDomain::fallbackPost(const Label &t,
                                           const State &in) const {
  if (!t.source) {
    throw std::logic_error("PlasmaSymAbs fallback requires a source block");
  }

  const Bundle &bundle = bundleFor(owningFunction(t.source));
  const symabs_ai::FunctionContext &fctx = bundle.fctx ? *bundle.fctx : fctx_;
  const symabs_ai::Analyzer &analyzer = bundle.analyzer ? *bundle.analyzer
                                                        : analyzer_;

  const bool crossesEdge =
      t.stopBefore == nullptr && (!t.target || t.landsAtBlockEntry());
  std::vector<symabs_ai::Fragment::edge> edges;
  if (crossesEdge) {
    edges.push_back({t.source, transitionTarget(t)});
  }

  symabs_ai::Fragment frag(fctx, t.source, transitionTarget(t), edges,
                           /*includes_end_body=*/false);
  symabs_ai::InstructionSemantics instSem(fctx, frag);

  const llvm::Instruction *segmentStart =
      t.segmentStart ? t.segmentStart : firstNonPhi(t.source);
  if (!segmentStart) {
    return makeTopAt(bundle,
                     crossesEdge ? transitionTarget(t) : t.source,
                     /*after=*/!crossesEdge);
  }
  if (t.stopBefore == segmentStart) {
    return in;
  }

  auto vmIn = symabs_ai::ValueMapping::before(
      fctx, frag, const_cast<llvm::Instruction *>(segmentStart));
  z3::expr inFormula = in->toFormula(vmIn, fctx.getZ3());

  if (!crossesEdge) {
    z3::expr_vector src(fctx.getZ3()), dst(fctx.getZ3());
    for (auto it = const_cast<llvm::Instruction *>(segmentStart)->getIterator(),
              end = t.source->end();
         it != end; ++it) {
      llvm::Instruction &I = *it;
      if (&I == t.stopBefore)
        break;
      if (!I.getType()->isVoidTy() && !frag.defines(&I) &&
          fctx.isRepresentedValue(&I)) {
        z3::expr curRep = vmIn.getFullRepresentation(&I);
        const std::string oldName =
            "__SEG_OLD_" +
            std::to_string(reinterpret_cast<std::uintptr_t>(&I));
        src.push_back(curRep);
        dst.push_back(
            fctx.getZ3().constant(oldName.c_str(), curRep.get_sort()));
      }
    }
    if (!src.empty()) {
      inFormula = inFormula.substitute(src, dst);
    }
  }

  z3::expr phi = inFormula;

  for (auto it = const_cast<llvm::Instruction *>(segmentStart)->getIterator(),
            end = t.source->end();
       it != end; ++it) {
    llvm::Instruction &I = *it;
    if (&I == t.stopBefore) {
      break;
    }
    phi = phi && instSem.visit(I);
  }

  if (crossesEdge) {
    const llvm::Instruction *terminator = t.source->getTerminator();
    if (terminator && terminator != t.stopBefore) {
      z3::expr chosen = fctx.getEdgeVariable(t.source, transitionTarget(t));
      for (llvm::BasicBlock *succ : llvm::successors(t.source)) {
        z3::expr edgeVar = fctx.getEdgeVariable(t.source, succ);
        phi = phi && (succ == t.target ? edgeVar : !edgeVar);
      }
      if (llvm::isa<llvm::ReturnInst>(terminator) && !t.target) {
        phi = phi && chosen;
      }

      auto vmBeforeTerm = symabs_ai::ValueMapping::before(
          fctx, frag, const_cast<llvm::Instruction *>(terminator));
      auto vmOut = symabs_ai::ValueMapping::atEnd(fctx, frag);
      phi = phi &&
            fctx.getMemoryModel().copy(vmBeforeTerm.memory(), vmOut.memory());
      phi = phi && preserveUnchangedRepresentedValues(fctx, frag, vmIn, vmOut);

      for (const auto &edge : frag.edges()) {
        for (llvm::Instruction &I : frag.edgePhis(edge)) {
          phi = phi && instSem.visit(I);
        }
      }

      auto out = makeBottomAt(bundle, t.target, /*after=*/false);
      analyzer.strongestConsequence(out.get(), phi, vmOut);
      return out;
    }
  }

  auto out = makeBottomAt(bundle, t.source, /*after=*/true);
  auto vmOut = t.stopBefore ? symabs_ai::ValueMapping::before(
                                  fctx, frag,
                                  const_cast<llvm::Instruction *>(t.stopBefore))
                            : symabs_ai::ValueMapping::atEnd(fctx, frag);
  analyzer.strongestConsequence(out.get(), phi, vmOut);
  return out;
}

SymAbsState PlasmaSymAbsDomain::post(const Label &t, const State &in) const {
  if (isBottom(in)) {
    return bottom();
  }
  if (t.kind == TransitionKind::Marker) {
    // Markers are handled in DagInterpreter; treat as identity here.
    return in;
  }
  if (t.kind != TransitionKind::Edge) {
    return fallbackPost(t, in);
  }
  if (!supportsBestTransformer(t)) {
    return fallbackPost(t, in);
  }

  const Bundle &bundle = bundleFor(owningFunction(t.source));
  const symabs_ai::FunctionContext &fctx = bundle.fctx ? *bundle.fctx : fctx_;
  const symabs_ai::Analyzer &analyzer = bundle.analyzer ? *bundle.analyzer
                                                        : analyzer_;
  llvm::BasicBlock *src = t.source;
  llvm::BasicBlock *dst = transitionTarget(t);

  // Result is a bottom at the end location (state at dst after phi nodes).
  auto out = (bundle.fctx ? bundle.domainCtor.makeBottom(fctx, dst, false)
                          : domainCtor_.makeBottom(fctx_, dst, false));
  if (PlasmaLogger::isEnabled(PlasmaLogLevel::Debug)) {
    ++postCount_;
    if (postCount_ <= 10 || postCount_ % 25 == 0 || postCount_ == 11) {
      auto srcName =
          src ? (src->getName().empty() ? "(entry)" : src->getName().str())
              : "?";
      auto dstName =
          dst ? (dst->getName().empty() ? "(exit)" : dst->getName().str())
              : "EXIT";
      PlasmaLogger::debug("bestTransformer #" + std::to_string(postCount_) +
                        ": " + srcName + " -> " + dstName);
    }
  }
  if (const symabs_ai::Fragment *cachedFrag =
          analyzer.findSingleEdgeFragment(src, dst)) {
    analyzer.bestTransformer(in.get(), *cachedFrag, out.get());
  } else {
    std::set<symabs_ai::Fragment::edge> edges;
    edges.insert({src, dst});
    const symabs_ai::Fragment frag(fctx, src, dst, edges,
                                   /*includes_end_body=*/false);
    analyzer.bestTransformer(in.get(), frag, out.get());
  }
  return SymAbsState(out.release());
}

SymAbsState PlasmaSymAbsDomain::postCall(const Label &t,
                                       const State &callerState) const {
  if (isBottom(callerState))
    return bottom();
  if (t.kind == TransitionKind::ReturnSummary && t.call) {
    if (contextSensitiveSummaries_ && t.callee && !t.callee->empty() &&
        !llvm::isa<llvm::InvokeInst>(t.call)) {
      return projectEnterCallTarget(
          t.callee, &const_cast<llvm::Function *>(t.callee)->getEntryBlock(),
          t.source, t.call, callerState);
    }
    return fallbackReturnSummary(t, callerState);
  }
  if (t.kind == TransitionKind::EnterCall && t.target) {
    return projectEnterCall(t, callerState);
  }
  return callerState;
}

SymAbsState PlasmaSymAbsDomain::postReturn(const Label &t,
                                         const State &callerState,
                                         const State &calleeSummary) const {
  if (isBottom(callerState) || isBottom(calleeSummary))
    return bottom();
  if (!contextSensitiveSummaries_ || !t.call || !t.callee || !t.source ||
      llvm::isa<llvm::InvokeInst>(t.call)) {
    return calleeSummary;
  }

  const auto *callInst = llvm::dyn_cast<llvm::CallInst>(t.call);
  if (!callInst)
    return calleeSummary;

  const Bundle &bundle = bundleFor(owningFunction(t.source));
  const symabs_ai::FunctionContext &fctx = bundle.fctx ? *bundle.fctx : fctx_;
  const symabs_ai::Analyzer &analyzer =
      bundle.analyzer ? *bundle.analyzer : analyzer_;

  auto frag =
      symabs_ai::FragmentDecomposition::FragmentForBody(fctx, t.source);
  auto vmIn = symabs_ai::ValueMapping::before(
      fctx, frag, const_cast<llvm::CallInst *>(callInst));
  auto vmOut = symabs_ai::ValueMapping::after(
      fctx, frag, const_cast<llvm::CallInst *>(callInst));

  z3::expr inFormula = callerState->toFormula(vmIn, fctx.getZ3());
  auto *mutCall = const_cast<llvm::CallInst *>(callInst);
  if (!callInst->getType()->isVoidTy() && !frag.defines(mutCall) &&
      fctx.isRepresentedValue(mutCall)) {
    z3::expr_vector src(fctx.getZ3()), dst(fctx.getZ3());
    z3::expr curRep = vmIn.getFullRepresentation(mutCall);
    const std::string oldName =
        "__SEG_OLD_CALL_" +
        std::to_string(reinterpret_cast<std::uintptr_t>(callInst));
    src.push_back(curRep);
    dst.push_back(fctx.getZ3().constant(oldName.c_str(), curRep.get_sort()));
    inFormula = inFormula.substitute(src, dst);
  }

  z3::expr phi = inFormula;
  if (returnSummaryResolver_) {
    if (auto retConstr = returnSummaryResolver_(
            *callInst, fctx, vmOut, t.callee, calleeSummary.get())) {
      phi = phi && *retConstr;
    }
  }
  if (t.callee->onlyReadsMemory() || t.callee->doesNotAccessMemory()) {
    phi = phi && (vmIn.memory() == vmOut.memory());
  } else {
    phi = phi && fctx.getMemoryModel().callInst(vmIn.memory(), vmOut.memory(),
                                                *callInst);
  }

  auto out = makeBottomAt(bundle, t.source, /*after=*/true);
  analyzer.strongestConsequence(out.get(), phi, vmOut);
  return out;
}

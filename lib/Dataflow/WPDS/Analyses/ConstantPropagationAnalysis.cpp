/**
 * @file ConstantPropagationAnalysis.cpp
 * @brief Constant propagation analysis using WPDS-based dataflow engine
 *        Actually implements "Varying Analysis" - values NOT in the set are
 * Constant. Author: rainoftime
 */

#include "Dataflow/WPDS/Analyses/ConstantPropagationAnalysis.h"

#include "Dataflow/Mono/Support/Result.h"
#include "Dataflow/WPDS/InterProceduralDataFlow.h"

#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using wpds::DataFlowFacts;
using wpds::GenKillTransformer;
using wpds::InterProceduralDataFlowEngine;
using wpds::MemoryObjectFact;

// Coarse may-style demo:
// The set tracks "varying" SSA values and pointer-typed memory proxies.
// This is not a precise memory-aware constant propagation framework.

namespace {

bool isAlwaysTrackableValue(const Value *v) {
  return isa<Instruction>(v) || isa<Argument>(v) || isa<GlobalValue>(v);
}

class ConstantPropagationContext {
public:
  explicit ConstantPropagationContext(Module &module) {
    for (Function &F : module) {
      if (F.isDeclaration()) {
        continue;
      }
      for (BasicBlock &BB : F) {
        for (Instruction &I : BB) {
          if (auto *SI = dyn_cast<StoreInst>(&I)) {
            if (Value *ptr =
                    MemoryObjectFact::getRepresentative(SI->getPointerOperand())) {
              if (!isAlwaysTrackableValue(ptr)) {
                nonObjectStoreTargets.insert(ptr);
              }
            }
          }
        }
      }
    }
  }

  bool canBeVarying(Value *v) const {
    if (v == nullptr) {
      return false;
    }
    if (isAlwaysTrackableValue(v)) {
      return true;
    }
    return !nonObjectStoreTargets.empty() && nonObjectStoreTargets.count(v) != 0;
  }

  GenKillTransformer *createTransformer(Instruction *I) const {
    if (auto *AI = dyn_cast<AllocaInst>(I)) {
      DataFlowFacts gen;
      gen.addFact(AI);
      return GenKillTransformer::makeGenKillTransformer(
          DataFlowFacts::EmptySet(), std::move(gen));
    }

    if (auto *CI = dyn_cast<CallBase>(I)) {
      if (CI->getType()->isVoidTy()) {
        return GenKillTransformer::one();
      }
      DataFlowFacts gen;
      gen.addFact(CI);
      return GenKillTransformer::makeGenKillTransformer(
          DataFlowFacts::EmptySet(), std::move(gen));
    }

    if (auto *SI = dyn_cast<StoreInst>(I)) {
      Value *ptr = MemoryObjectFact::getRepresentative(SI->getPointerOperand());
      if (ptr == nullptr) {
        return GenKillTransformer::one();
      }
      DataFlowFacts kill;
      kill.addFact(ptr);
      Value *val = SI->getValueOperand();
      if (canBeVarying(val)) {
        std::pair<Value *, Value *> edge{val, ptr};
        return GenKillTransformer::makeGenKillTransformerFlowEdges(
            std::move(kill), DataFlowFacts::EmptySet(), &edge, 1);
      }
      return GenKillTransformer::makeGenKillTransformer(
          std::move(kill), DataFlowFacts::EmptySet());
    }

    if (auto *LI = dyn_cast<LoadInst>(I)) {
      Value *ptr = MemoryObjectFact::getRepresentative(LI->getPointerOperand());
      if (!canBeVarying(ptr)) {
        return GenKillTransformer::one();
      }
      std::pair<Value *, Value *> edge{ptr, LI};
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
    }

    if (auto *BI = dyn_cast<BinaryOperator>(I)) {
      SmallVector<std::pair<Value *, Value *>, 2> edges;
      Value *op0 = BI->getOperand(0);
      Value *op1 = BI->getOperand(1);
      if (canBeVarying(op0)) {
        edges.emplace_back(op0, I);
      }
      if (op1 != op0 && canBeVarying(op1)) {
        edges.emplace_back(op1, I);
      }
      if (edges.empty()) {
        return GenKillTransformer::one();
      }
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), edges.data(),
          edges.size());
    }

    if (auto *PHI = dyn_cast<PHINode>(I)) {
      SmallVector<std::pair<Value *, Value *>, 8> edges;
      for (Value *inc : PHI->incoming_values()) {
        if (canBeVarying(inc)) {
          edges.emplace_back(inc, I);
        }
      }
      if (edges.empty()) {
        return GenKillTransformer::one();
      }
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), edges.data(),
          edges.size());
    }

    if (auto *CI = dyn_cast<CastInst>(I)) {
      Value *op0 = CI->getOperand(0);
      if (!canBeVarying(op0)) {
        return GenKillTransformer::one();
      }
      std::pair<Value *, Value *> edge{op0, I};
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
    }

    if (auto *GEPI = dyn_cast<GetElementPtrInst>(I)) {
      SmallVector<std::pair<Value *, Value *>, 4> edges;
      Value *ptrOp = GEPI->getPointerOperand();
      if (canBeVarying(ptrOp)) {
        edges.emplace_back(ptrOp, I);
      }
      if (Value *ptr = MemoryObjectFact::getRepresentative(ptrOp)) {
        if (ptr != ptrOp && canBeVarying(ptr)) {
          edges.emplace_back(ptr, I);
        }
      }
      for (auto &idx : GEPI->indices()) {
        Value *iv = idx.get();
        if (canBeVarying(iv)) {
          edges.emplace_back(iv, I);
        }
      }
      if (edges.empty()) {
        return GenKillTransformer::one();
      }
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), edges.data(),
          edges.size());
    }

    if (auto *SI = dyn_cast<SelectInst>(I)) {
      SmallVector<std::pair<Value *, Value *>, 3> edges;
      Value *cond = SI->getCondition();
      Value *tv = SI->getTrueValue();
      Value *fv = SI->getFalseValue();
      if (canBeVarying(cond)) {
        edges.emplace_back(cond, I);
      }
      if (tv != cond && canBeVarying(tv)) {
        edges.emplace_back(tv, I);
      }
      if (fv != cond && fv != tv && canBeVarying(fv)) {
        edges.emplace_back(fv, I);
      }
      if (edges.empty()) {
        return GenKillTransformer::one();
      }
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), edges.data(),
          edges.size());
    }

    return GenKillTransformer::one();
  }

private:
  DenseSet<Value *> nonObjectStoreTargets;
};

} // namespace

std::unique_ptr<mono::DataFlowResult>
runConstantPropagationAnalysis(Module &module) {
  return runConstantPropagationAnalysis(module, {});
}

std::unique_ptr<mono::DataFlowResult>
runConstantPropagationAnalysis(Module &module,
                               wpds::WPDSBackendOptions options) {
  return runConstantPropagationAnalysis(module, options, nullptr, nullptr);
}

std::unique_ptr<mono::DataFlowResult>
runConstantPropagationAnalysis(Module &module, wpds::WPDSBackendOptions options,
                               wpds::WPDSBackendStatistics *statistics,
                               std::string *error) {
  InterProceduralDataFlowEngine engine(options);
  std::set<Value *> initial;

  // Arguments of main are varying
  if (Function *mainFn = module.getFunction("main")) {
    for (auto &Arg : mainFn->args()) {
      initial.insert(&Arg);
      if (Arg.getType()->isPointerTy()) {
        MemoryObjectFact::addRepresentativeFact(initial, &Arg);
      }
    }
  }
  // External globals without initializer are varying initially
  for (auto &G : module.globals()) {
    if (!G.hasInitializer() && G.hasExternalLinkage()) {
      initial.insert(&G);
      MemoryObjectFact::addRepresentativeFact(initial, &G);
    }
  }

  ConstantPropagationContext context(module);
  auto result = engine.runForwardAnalysis(
      module,
      [&context](Instruction *I) { return context.createTransformer(I); },
      initial);
  if (statistics != nullptr) {
    *statistics = engine.getLastBackendStatistics();
  }
  if (error != nullptr) {
    *error = engine.getLastError();
  }
  return result;
}

void demoConstantPropagationAnalysis(Module &module) {
  auto result = runConstantPropagationAnalysis(module);

  errs()
      << "[WPDS][ConstantProp] Analysis Results (Values Provably Constant):\n";
  for (auto &F : module) {
    if (F.isDeclaration())
      continue;
    errs() << "Function: " << F.getName() << "\n";

    for (auto &BB : F) {
      for (auto &I : BB) {
        if (I.getType()->isVoidTy())
          continue;

        const std::set<Value *> &out = result->OUT(&I);

        // If I is NOT in OUT set, it is Constant
        // (Assuming it's not Dead/Unreachable - standard DF assumes all
        // reachable)
        if (out.find(&I) == out.end()) {
          errs() << "  Constant: ";
          I.print(errs());
          errs() << "\n";
        }
      }
    }
  }
}

/**
 * @file UninitializedVariablesAnalysis.cpp
 * @brief Implementation of uninitialized variables analysis using WPDS-based
 * dataflow engine Author: rainoftime
 */

#include "Dataflow/WPDS/Analyses/UninitializedVariablesAnalysis.h"

#include "Dataflow/Mono/Support/Result.h"
#include "Dataflow/WPDS/InterProceduralDataFlow.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using wpds::DataFlowFacts;
using wpds::GenKillTransformer;
using wpds::InterProceduralDataFlowEngine;
using wpds::MemoryObjectFact;

namespace {

bool canBeUninitializedValue(Value *v) {
  return v != nullptr &&
         (isa<Instruction>(v) || isa<Argument>(v) || isa<GlobalValue>(v));
}

GenKillTransformer *createUninitTransformer(Instruction *I) {
  if (auto *AI = dyn_cast<AllocaInst>(I)) {
    DataFlowFacts gen;
    gen.addFact(AI);
    return GenKillTransformer::makeGenKillTransformer(
        DataFlowFacts::EmptySet(), std::move(gen));
  }

  if (auto *SI = dyn_cast<StoreInst>(I)) {
    if (Value *rep =
            MemoryObjectFact::getRepresentative(SI->getPointerOperand())) {
      DataFlowFacts kill;
      kill.addFact(rep);
      return GenKillTransformer::makeGenKillTransformer(
          std::move(kill), DataFlowFacts::EmptySet());
    }
    return GenKillTransformer::one();
  }

  if (auto *LI = dyn_cast<LoadInst>(I)) {
    Value *rep = MemoryObjectFact::getRepresentative(LI->getPointerOperand());
    if (!canBeUninitializedValue(rep)) {
      return GenKillTransformer::one();
    }
    std::pair<Value *, Value *> edge{rep, LI};
    return GenKillTransformer::makeGenKillTransformerFlowEdges(
        DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
  }

  if (auto *BC = dyn_cast<BitCastInst>(I)) {
    Value *rep = MemoryObjectFact::getRepresentative(BC->getOperand(0));
    if (!canBeUninitializedValue(rep)) {
      return GenKillTransformer::one();
    }
    std::pair<Value *, Value *> edge{rep, BC};
    return GenKillTransformer::makeGenKillTransformerFlowEdges(
        DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
  }

  if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
    Value *rep = MemoryObjectFact::getRepresentative(GEP->getPointerOperand());
    if (!canBeUninitializedValue(rep)) {
      return GenKillTransformer::one();
    }
    std::pair<Value *, Value *> edge{rep, GEP};
    return GenKillTransformer::makeGenKillTransformerFlowEdges(
        DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
  }

  if (auto *PHI = dyn_cast<PHINode>(I)) {
    SmallVector<std::pair<Value *, Value *>, 8> edges;
    for (Value *inc : PHI->incoming_values()) {
      if (canBeUninitializedValue(inc)) {
        edges.emplace_back(inc, PHI);
      }
    }
    if (edges.empty()) {
      return GenKillTransformer::one();
    }
    return GenKillTransformer::makeGenKillTransformerFlowEdges(
        DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), edges.data(),
        edges.size());
  }

  if (auto *SEL = dyn_cast<SelectInst>(I)) {
    SmallVector<std::pair<Value *, Value *>, 2> edges;
    Value *tv = SEL->getTrueValue();
    Value *fv = SEL->getFalseValue();
    if (canBeUninitializedValue(tv)) {
      edges.emplace_back(tv, SEL);
    }
    if (fv != tv && canBeUninitializedValue(fv)) {
      edges.emplace_back(fv, SEL);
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

} // namespace

void demoUninitializedVariablesAnalysis(Module &module) {
  auto result = runUninitializedVariablesAnalysis(module);

  // Report: a load of a possibly uninitialized location
  for (auto &F : module) {
    if (F.isDeclaration())
      continue;
    for (auto &BB : F) {
      for (auto &I : BB) {
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          Value *ptr =
              MemoryObjectFact::getRepresentative(LI->getPointerOperand());
          const std::set<Value *> &in = result->IN(&I);

          // Check if ptr or any source of ptr is in IN set
          if (ptr != nullptr && in.count(ptr)) {
            errs() << "[WPDS][Uninit] Potentially uninitialized read at: ";
            if (!I.getFunction()->getName().empty()) {
              errs() << I.getFunction()->getName();
              errs() << ": ";
            }
            if (!I.getName().empty())
              errs() << I.getName();
            else
              errs() << "<unnamed-inst>";
            errs() << " (Pointer: " << ptr->getName() << ")\n";
          }
        }
      }
    }
  }
}

std::unique_ptr<mono::DataFlowResult>
runUninitializedVariablesAnalysis(Module &module) {
  return runUninitializedVariablesAnalysis(module, {});
}

std::unique_ptr<mono::DataFlowResult>
runUninitializedVariablesAnalysis(Module &module,
                                  wpds::WPDSBackendOptions options) {
  return runUninitializedVariablesAnalysis(module, options, nullptr, nullptr);
}

std::unique_ptr<mono::DataFlowResult> runUninitializedVariablesAnalysis(
    Module &module, wpds::WPDSBackendOptions options,
    wpds::WPDSBackendStatistics *statistics, std::string *error) {
  InterProceduralDataFlowEngine engine(options);
  std::set<Value *> initial;
  auto result =
      engine.runForwardAnalysis(module, createUninitTransformer, initial);
  if (statistics != nullptr) {
    *statistics = engine.getLastBackendStatistics();
  }
  if (error != nullptr) {
    *error = engine.getLastError();
  }
  return result;
}

static void printValueSet(raw_ostream &OS, const std::set<Value *> &S) {
  OS << "{";
  bool first = true;
  for (auto *V : S) {
    if (!first)
      OS << ", ";
    first = false;
    if (auto *I = dyn_cast<Instruction>(V)) {
      if (!I->getName().empty())
        OS << I->getName();
      else
        OS << "<inst>";
    } else if (auto *A = dyn_cast<Argument>(V)) {
      if (!A->getName().empty())
        OS << A->getName();
      else
        OS << "<arg>";
    } else if (auto *G = dyn_cast<GlobalValue>(V)) {
      OS << G->getName();
    } else {
      OS << "<val>";
    }
  }
  OS << "}";
}

void queryAnalysisResults(Module &module, const mono::DataFlowResult &result,
                          Instruction *targetInst) {
  (void)module;
  if (!targetInst)
    return;
  auto *itF = targetInst->getFunction();
  (void)itF;
  errs() << "[WPDS][Query] IN  = ";
  printValueSet(errs(),
                const_cast<mono::DataFlowResult &>(result).IN(targetInst));
  errs() << "\n";
  errs() << "[WPDS][Query] GEN = ";
  printValueSet(errs(),
                const_cast<mono::DataFlowResult &>(result).GEN(targetInst));
  errs() << "\n";
  errs() << "[WPDS][Query] KILL= ";
  printValueSet(errs(),
                const_cast<mono::DataFlowResult &>(result).KILL(targetInst));
  errs() << "\n";
  errs() << "[WPDS][Query] OUT = ";
  printValueSet(errs(),
                const_cast<mono::DataFlowResult &>(result).OUT(targetInst));
  errs() << "\n";
}

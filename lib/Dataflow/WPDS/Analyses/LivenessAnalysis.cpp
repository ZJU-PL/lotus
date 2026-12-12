/**
 * @file LivenessAnalysis.cpp
 * @brief Liveness analysis using WPDS-based dataflow engine
 * Author: rainoftime
 */

#include "Dataflow/WPDS/Analyses/LivenessAnalysis.h"

#include "Dataflow/Mono/Support/Result.h"
#include "Dataflow/WPDS/InterProceduralDataFlow.h"

#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using wpds::DataFlowFacts;
using wpds::GenKillTransformer;
using wpds::InterProceduralDataFlowEngine;

// Liveness is a backward analysis
// GEN: variables used (read) by instruction
// KILL: variables defined (written) by instruction

static GenKillTransformer *createLivenessTransformer(Instruction *I) {
  DataFlowFacts gen;
  DataFlowFacts kill;

  // Definitions kill liveness (covers LoadInst results too).
  if (!I->getType()->isVoidTy()) {
    kill.addFact(I);
  }

  // Uses generate liveness (covers StoreInst val/ptr and LoadInst ptr too).
  for (Use &U : I->operands()) {
    Value *V = U.get();
    if (isa<Instruction>(V) || isa<Argument>(V)) {
      gen.addFact(V);
    }
  }

  if (gen.isEmpty() && kill.isEmpty()) {
    return GenKillTransformer::one();
  }
  return GenKillTransformer::makeGenKillTransformer(std::move(kill),
                                                    std::move(gen));
}

std::unique_ptr<mono::DataFlowResult> runLivenessAnalysis(Module &module) {
  return runLivenessAnalysis(module, {});
}

std::unique_ptr<mono::DataFlowResult>
runLivenessAnalysis(Module &module, wpds::WPDSBackendOptions options) {
  return runLivenessAnalysis(module, options, nullptr, nullptr);
}

std::unique_ptr<mono::DataFlowResult>
runLivenessAnalysis(Module &module, wpds::WPDSBackendOptions options,
                    wpds::WPDSBackendStatistics *statistics,
                    std::string *error) {
  InterProceduralDataFlowEngine engine(options);
  std::set<Value *> initial; // Start with empty set (nothing live at exit)
  auto result =
      engine.runBackwardAnalysis(module, createLivenessTransformer, initial);
  if (statistics != nullptr) {
    *statistics = engine.getLastBackendStatistics();
  }
  if (error != nullptr) {
    *error = engine.getLastError();
  }
  return result;
}

std::unique_ptr<wpds::PreparedAnalysis>
prepareLivenessAnalysis(Module &module, wpds::WPDSBackendOptions options,
                        std::string *error) {
  InterProceduralDataFlowEngine engine(options);
  auto prepared =
      engine.prepareBackwardAnalysis(module, createLivenessTransformer);
  if (error != nullptr) {
    *error = engine.getLastError();
  }
  return prepared;
}

void demoLivenessAnalysis(Module &module) {
  auto result = runLivenessAnalysis(module);

  errs() << "[WPDS][Liveness] Analysis Results:\n";
  for (auto &F : module) {
    if (F.isDeclaration())
      continue;
    errs() << "Function: " << F.getName() << "\n";

    for (auto &BB : F) {
      for (auto &I : BB) {
        const std::set<Value *> &in = result->IN(&I);
        if (!in.empty()) {
          errs() << "  Instruction: ";
          I.print(errs());
          errs() << "\n    Live-in: " << in.size() << " variables\n";
          for (auto *V : in) {
            errs() << "      ";
            if (auto *Inst = dyn_cast<Instruction>(V)) {
              errs() << Inst->getName();
            } else if (auto *Arg = dyn_cast<Argument>(V)) {
              errs() << Arg->getName();
            }
            errs() << "\n";
          }
        }
      }
    }
  }
}

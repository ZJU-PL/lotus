/**
 * @file TaintAnalysis.cpp
 * @brief Taint analysis using WPDS-based dataflow engine
 * Author: rainoftime
 */

#include "Dataflow/WPDS/Analyses/TaintAnalysis.h"

#include "Dataflow/Mono/Support/Result.h"
#include "Dataflow/WPDS/InterProceduralDataFlow.h"

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;
using wpds::DataFlowFacts;
using wpds::GenKillTransformer;
using wpds::InterProceduralDataFlowEngine;
using wpds::MemoryObjectFact;

// Taint analysis tracks which SSA values may be tainted. This is a coarse
// demonstration over Value* facts: external calls are approximated
// conservatively and memory/aliasing updates are not modeled precisely.

namespace {

bool isAlwaysTrackableValue(const Value *v) {
  return isa<Instruction>(v) || isa<Argument>(v) || isa<GlobalValue>(v);
}

enum CallFlags : std::uint8_t {
  kFlagSource = 1u << 0,
  kFlagSanitizer = 1u << 1,
};

std::uint8_t classifyFunctionName(const Function *F) {
  if (F == nullptr) {
    return 0;
  }
  StringRef name = F->getName();
  std::uint8_t flags = 0;
  if (name.contains("input") || name.contains("read") ||
      name.contains("recv") || name.contains("scanf") ||
      name.contains("getenv") || name.contains("gets") ||
      name.contains("fgets") || name.contains("fread") ||
      name.contains("socket") || name.contains("listen") ||
      name.contains("accept")) {
    flags |= kFlagSource;
  }
  if (name.contains("sanitize") || name.contains("escape") ||
      name.contains("validate") || name.contains("check_") ||
      name.contains("auth")) {
    flags |= kFlagSanitizer;
  }
  return flags;
}

class TaintContext {
public:
  explicit TaintContext(Module &module) {
    for (Function &F : module) {
      if (F.isDeclaration()) {
        continue;
      }
      for (BasicBlock &BB : F) {
        for (Instruction &I : BB) {
          Value *target = nullptr;
          if (auto *SI = dyn_cast<StoreInst>(&I)) {
            target = MemoryObjectFact::getRepresentative(SI->getPointerOperand());
          } else if (auto *MI = dyn_cast<MemCpyInst>(&I)) {
            target = MemoryObjectFact::getRepresentative(MI->getDest());
          } else if (auto *MMI = dyn_cast<MemMoveInst>(&I)) {
            target = MemoryObjectFact::getRepresentative(MMI->getDest());
          }
          if (target != nullptr && !isAlwaysTrackableValue(target)) {
            nonObjectWriteTargets.insert(target);
          }
        }
      }
    }
  }

  bool canBeTainted(Value *v) const {
    if (v == nullptr) {
      return false;
    }
    if (isAlwaysTrackableValue(v)) {
      return true;
    }
    return !nonObjectWriteTargets.empty() && nonObjectWriteTargets.count(v) != 0;
  }

  std::uint8_t getCallFlags(const Function *F) {
    if (F == nullptr) {
      return 0;
    }
    auto it = callFlagCache.find(F);
    if (it != callFlagCache.end()) {
      return it->second;
    }
    const std::uint8_t flags = classifyFunctionName(F);
    callFlagCache.try_emplace(F, flags);
    return flags;
  }

  GenKillTransformer *createTransformer(Instruction *I) {
    if (auto *SI = dyn_cast<StoreInst>(I)) {
      Value *val = SI->getValueOperand();
      Value *srcRep = MemoryObjectFact::getRepresentative(val);
      if (!canBeTainted(srcRep)) {
        return GenKillTransformer::one();
      }
      Value *dstRep = MemoryObjectFact::getRepresentative(SI->getPointerOperand());
      if (dstRep == nullptr || srcRep == dstRep) {
        return GenKillTransformer::one();
      }
      std::pair<Value *, Value *> edge{srcRep, dstRep};
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
    }

    if (auto *LI = dyn_cast<LoadInst>(I)) {
      Value *srcRep = MemoryObjectFact::getRepresentative(LI->getPointerOperand());
      if (!canBeTainted(srcRep)) {
        return GenKillTransformer::one();
      }
      std::pair<Value *, Value *> edge{srcRep, LI};
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
    }

    if (auto *PHI = dyn_cast<PHINode>(I)) {
      SmallVector<std::pair<Value *, Value *>, 8> edges;
      for (Value *inc : PHI->incoming_values()) {
        if (canBeTainted(inc)) {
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

    if (auto *BI = dyn_cast<BinaryOperator>(I)) {
      SmallVector<std::pair<Value *, Value *>, 2> edges;
      Value *op0 = BI->getOperand(0);
      Value *op1 = BI->getOperand(1);
      if (canBeTainted(op0)) {
        edges.emplace_back(op0, I);
      }
      if (op1 != op0 && canBeTainted(op1)) {
        edges.emplace_back(op1, I);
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
      if (!canBeTainted(op0)) {
        return GenKillTransformer::one();
      }
      std::pair<Value *, Value *> edge{op0, I};
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
    }

    if (auto *GEPI = dyn_cast<GetElementPtrInst>(I)) {
      Value *ptrOp = GEPI->getPointerOperand();
      if (!canBeTainted(ptrOp)) {
        return GenKillTransformer::one();
      }
      std::pair<Value *, Value *> edge{ptrOp, I};
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), &edge, 1);
    }

    if (auto *SI = dyn_cast<SelectInst>(I)) {
      SmallVector<std::pair<Value *, Value *>, 2> edges;
      Value *tv = SI->getTrueValue();
      Value *fv = SI->getFalseValue();
      if (canBeTainted(tv)) {
        edges.emplace_back(tv, I);
      }
      if (fv != tv && canBeTainted(fv)) {
        edges.emplace_back(fv, I);
      }
      if (edges.empty()) {
        return GenKillTransformer::one();
      }
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          DataFlowFacts::EmptySet(), DataFlowFacts::EmptySet(), edges.data(),
          edges.size());
    }

    if (auto *CI = dyn_cast<CallBase>(I)) {
      const std::uint8_t flags = getCallFlags(CI->getCalledFunction());
      DataFlowFacts gen;
      DataFlowFacts kill;
      SmallVector<std::pair<Value *, Value *>, 2> edges;

      if ((flags & kFlagSource) != 0 && !CI->getType()->isVoidTy()) {
        gen.addFact(CI);
      }
      if ((flags & kFlagSanitizer) != 0) {
        for (Use &U : CI->operands()) {
          Value *V = U.get();
          if (isa<Instruction>(V) || isa<Argument>(V)) {
            kill.addFact(V);
            if (V->getType()->isPointerTy()) {
              MemoryObjectFact::addRepresentativeFact(kill, V);
            }
          }
        }
      }
      if (auto *MI = dyn_cast<MemCpyInst>(CI)) {
        Value *srcRep = MemoryObjectFact::getRepresentative(MI->getSource());
        Value *dstRep = MemoryObjectFact::getRepresentative(MI->getDest());
        if (canBeTainted(srcRep) && dstRep != nullptr && srcRep != dstRep) {
          edges.emplace_back(srcRep, dstRep);
        }
      } else if (auto *MMI = dyn_cast<MemMoveInst>(CI)) {
        Value *srcRep = MemoryObjectFact::getRepresentative(MMI->getSource());
        Value *dstRep = MemoryObjectFact::getRepresentative(MMI->getDest());
        if (canBeTainted(srcRep) && dstRep != nullptr && srcRep != dstRep) {
          edges.emplace_back(srcRep, dstRep);
        }
      }

      if (gen.isEmpty() && kill.isEmpty() && edges.empty()) {
        return GenKillTransformer::one();
      }
      return GenKillTransformer::makeGenKillTransformerFlowEdges(
          std::move(kill), std::move(gen), edges.data(), edges.size());
    }

    return GenKillTransformer::one();
  }

private:
  DenseSet<Value *> nonObjectWriteTargets;
  DenseMap<const Function *, std::uint8_t> callFlagCache;
};

} // namespace

std::unique_ptr<mono::DataFlowResult> runTaintAnalysis(Module &module) {
  return runTaintAnalysis(module, {});
}

std::unique_ptr<mono::DataFlowResult>
runTaintAnalysis(Module &module, wpds::WPDSBackendOptions options) {
  return runTaintAnalysis(module, options, nullptr, nullptr);
}

std::unique_ptr<mono::DataFlowResult>
runTaintAnalysis(Module &module, wpds::WPDSBackendOptions options,
                 wpds::WPDSBackendStatistics *statistics, std::string *error) {
  InterProceduralDataFlowEngine engine(options);
  std::set<Value *> initial;

  // Mark main arguments as tainted (common assumption for CLI/CGI apps)
  if (Function *mainFn = module.getFunction("main")) {
    for (auto &Arg : mainFn->args()) {
      initial.insert(&Arg);
    }
  }

  TaintContext context(module);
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

void demoTaintAnalysis(Module &module) {
  auto result = runTaintAnalysis(module);

  errs() << "[WPDS][Taint] Analysis Results:\n";
  for (auto &F : module) {
    if (F.isDeclaration())
      continue;

    for (auto &BB : F) {
      for (auto &I : BB) {
        const std::set<Value *> &in = result->IN(&I);

        // Check for sinks
        if (auto *CI = dyn_cast<CallBase>(&I)) {
          if (Function *F = CI->getCalledFunction()) {
            StringRef name = F->getName();
            // Check for dangerous sinks
            if (name.contains("system") || name.contains("exec") ||
                name.contains("strcpy") || name.contains("sprintf") ||
                name.contains("printf")) { // printf can be format string vuln

              bool taintedArg = false;
              for (auto &arg : CI->args()) {
                if (in.count(arg.get())) {
                  taintedArg = true;
                  break;
                }
              }

              if (taintedArg) {
                errs()
                    << "    [WARNING] Tainted data flows into dangerous sink: "
                    << name << " at instruction: ";
                I.print(errs());
                errs() << "\n";
              }
            }
          }
        }
      }
    }
  }
}

#include "Analysis/NullPointer/ContextSensitiveNullFlowAnalysis.h"

#include "Alias/UnificationBased/DyckAA/DyckAliasAnalysis.h"
#include "Alias/UnificationBased/DyckAA/DyckCallGraphNode.h"
#include "Analysis/NullPointer/API.h"
#include "Analysis/NullPointer/NullEquivalenceAnalysis.h"
#include "Dataflow/ControlFlow/InterCFG.h"
#include "Utils/LLVM/RecursiveTimer.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include <llvm/IR/IntrinsicInst.h>
#include <llvm/Support/CommandLine.h>

using namespace llvm;

namespace lotus {
namespace nullpointer {
namespace testing {

static int ContextDepthOverride = -1;

void setContextSensitiveNullContextDepthOverrideForTesting(int Depth) {
  ContextDepthOverride = Depth;
}

} // namespace testing
} // namespace nullpointer
} // namespace lotus

namespace {

static cl::opt<unsigned> CSContextDepth(
    "cs-context-depth", cl::init(3), cl::Hidden,
    cl::desc("Maximum call-string depth for context-sensitive null analysis."));
static cl::opt<unsigned> LegacyCSNFAMaxDepth(
    "csnfa-max-depth", cl::init(0), cl::Hidden,
    cl::desc("Deprecated alias for -cs-context-depth."));
static cl::opt<unsigned> LegacyCSNCAMaxDepth(
    "csnca-max-depth", cl::init(0), cl::Hidden,
    cl::desc("Deprecated alias for -cs-context-depth."));
static cl::opt<unsigned> LegacyCSNFARound(
    "csnfa-round", cl::init(0), cl::Hidden,
    cl::desc("Deprecated no-op compatibility option."));
static cl::opt<unsigned> LegacyCSNCARound(
    "csnca-round", cl::init(0), cl::Hidden,
    cl::desc("Deprecated no-op compatibility option."));
static cl::opt<bool> LegacyCSVerbose(
    "cs-verbose", cl::init(false), cl::Hidden,
    cl::desc("Deprecated no-op compatibility option."));
static cl::opt<bool> LegacyCSPrintPerFunction(
    "cs-print-per-function", cl::init(false), cl::Hidden,
    cl::desc("Deprecated no-op compatibility option."));

unsigned configuredContextDepth() {
  if (lotus::nullpointer::testing::ContextDepthOverride >= 0) {
    return static_cast<unsigned>(
        lotus::nullpointer::testing::ContextDepthOverride);
  }
  if (LegacyCSNFAMaxDepth.getNumOccurrences() > 0) {
    return LegacyCSNFAMaxDepth;
  }
  if (LegacyCSNCAMaxDepth.getNumOccurrences() > 0) {
    return LegacyCSNCAMaxDepth;
  }
  return CSContextDepth;
}

bool isGuaranteedNonNullValue(Value *V) {
  if (!V || !V->getType()->isPointerTy()) {
    return false;
  }
  V = V->stripPointerCastsAndAliases();
  if (isa<GlobalValue>(V)) {
    return true;
  }
  if (auto *Arg = dyn_cast<Argument>(V)) {
    return Arg->hasNonNullAttr();
  }
  if (auto *I = dyn_cast<Instruction>(V)) {
    if (auto *CB = dyn_cast<CallBase>(I)) {
      return CB->hasRetAttr(Attribute::NonNull);
    }
    return API::isStackAllocate(I);
  }
  return false;
}

bool isKnownMemoryIntrinsic(const CallBase *CB) {
  auto *Callee = CB ? CB->getCalledFunction() : nullptr;
  if (!Callee || !Callee->isIntrinsic()) {
    return false;
  }
  auto ID = Callee->getIntrinsicID();
  return ID >= Intrinsic::memcpy &&
         ID <= Intrinsic::memset_element_unordered_atomic;
}

const Function *ownerFunctionOf(const Value *V) {
  if (const auto *Arg = dyn_cast<Argument>(V)) {
    return Arg->getParent();
  }
  if (const auto *I = dyn_cast<Instruction>(V)) {
    return I->getFunction();
  }
  return nullptr;
}

bool intersectBitVectorInPlace(BitVector &Dst, const BitVector &Src) {
  const unsigned Before = Dst.count();
  Dst &= Src;
  return Dst.count() != Before;
}

void collectReturnSites(CallBase *CB, SmallVectorImpl<Instruction *> &Out) {
  if (auto *Invoke = dyn_cast<InvokeInst>(CB)) {
    if (auto *Normal = Invoke->getNormalDest()) {
      Out.push_back(&Normal->front());
    }
    if (auto *Unwind = Invoke->getUnwindDest()) {
      Out.push_back(&Unwind->front());
    }
    return;
  }
  if (auto *CBR = dyn_cast<CallBrInst>(CB)) {
    if (auto *Def = CBR->getDefaultDest()) {
      Out.push_back(&Def->front());
    }
    for (unsigned I = 0; I < CBR->getNumIndirectDests(); ++I) {
      if (auto *Dest = CBR->getIndirectDest(I)) {
        Out.push_back(&Dest->front());
      }
    }
    return;
  }
  if (auto *Next = CB->getNextNode()) {
    Out.push_back(Next);
  }
}

void collectNormalSuccs(Instruction *Inst,
                        SmallVectorImpl<Instruction *> &Out) {
  if (!Inst) {
    return;
  }
  if (Inst->isTerminator()) {
    for (unsigned I = 0; I < Inst->getNumSuccessors(); ++I) {
      if (auto *SuccBB = Inst->getSuccessor(I)) {
        Out.push_back(&SuccBB->front());
      }
    }
    return;
  }
  if (auto *Next = Inst->getNextNode()) {
    Out.push_back(Next);
  }
}

} // namespace

char ContextSensitiveNullFlowAnalysis::ID = 0;
static RegisterPass<ContextSensitiveNullFlowAnalysis>
    X("csnfa", "context-sensitive null value flow");

ContextSensitiveNullFlowAnalysis::ContextSensitiveNullFlowAnalysis()
    : ModulePass(ID) {}

ContextSensitiveNullFlowAnalysis::~ContextSensitiveNullFlowAnalysis() = default;

void ContextSensitiveNullFlowAnalysis::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.setPreservesAll();
  AU.addRequired<DyckAliasAnalysis>();
}

Value *ContextSensitiveNullFlowAnalysis::canonicalizeValue(Value *V) const {
  if (!V || !V->getType()->isPointerTy()) {
    return nullptr;
  }
  V = V->stripPointerCastsAndAliases();
  if (isa<ConstantPointerNull>(V)) {
    return nullptr;
  }
  if (isa<GlobalValue>(V)) {
    return V;
  }
  if (auto *Arg = dyn_cast<Argument>(V)) {
    auto It = Equivalence.find(Arg->getParent());
    return It == Equivalence.end() ? V : It->second->get(V);
  }
  if (auto *I = dyn_cast<Instruction>(V)) {
    auto It = Equivalence.find(I->getFunction());
    return It == Equivalence.end() ? V : It->second->get(V);
  }
  return V;
}

bool ContextSensitiveNullFlowAnalysis::runOnModule(Module &M) {
  RecursiveTimer Timer("Running Context-Sensitive NFA");

  EntryFunctions.clear();
  ContextPool.clear();
  ContextToId.clear();
  InFacts.clear();
  ReachableContexts.clear();
  Equivalence.clear();
  FactIds.clear();
  FuncBitWidths.clear();
  NumGlobalFacts = 0;
  NumSharedFacts = 0;
  MaxContextDepth = configuredContextDepth();

  DAA = &getAnalysis<DyckAliasAnalysis>();

  for (auto &F : M) {
    if (!F.empty()) {
      Equivalence.try_emplace(&F, std::make_unique<NullEquivalenceAnalysis>(&F));
    }
  }

  auto *DCG = DAA->getDyckCallGraph();
  DenseSet<const Function *> FunctionsWithInternalCallers;
  DenseSet<const Function *> ExternalEntryFunctions;
  if (DCG) {
    if (auto *ExternalNode = DCG->getFunction(nullptr)) {
      for (auto It = ExternalNode->child_begin(), End = ExternalNode->child_end();
           It != End; ++It) {
        if (auto *EntryFunc = (*It)->getLLVMFunction()) {
          ExternalEntryFunctions.insert(EntryFunc);
        }
      }
    }

    for (auto It = DCG->nodes_begin(), End = DCG->nodes_end(); It != End; ++It) {
      auto *CallerNode = *It;
      if (!CallerNode) {
        continue;
      }
      auto *Caller = CallerNode->getLLVMFunction();
      if (!Caller) {
        continue;
      }
      for (auto EdgeIt = CallerNode->child_edge_begin(),
                EdgeEnd = CallerNode->child_edge_end();
           EdgeIt != EdgeEnd; ++EdgeIt) {
        auto *CalleeNode = EdgeIt->second;
        if (!CalleeNode) {
          continue;
        }
        if (auto *Callee = CalleeNode->getLLVMFunction()) {
          FunctionsWithInternalCallers.insert(Callee);
        }
      }
    }
  }

  for (auto &F : M) {
    if (!F.empty() && !FunctionsWithInternalCallers.count(&F)) {
      EntryFunctions.insert(&F);
    }
  }
  if (EntryFunctions.empty()) {
    for (auto &F : M) {
      if (!F.empty() && ExternalEntryFunctions.count(&F)) {
        EntryFunctions.insert(&F);
      }
    }
  }
  if (EntryFunctions.empty()) {
    for (auto &F : M) {
      if (!F.empty()) {
        EntryFunctions.insert(&F);
      }
    }
  }

  // Partition fact IDs:
  //   [0, NumGlobalFacts): GlobalValue pointers (propagate across calls)
  //   [NumGlobalFacts, NumSharedFacts): other module-level non-function Values
  //   [NumSharedFacts, FuncBitWidths[F]): function-local Arguments/Instructions
  for (auto &G : M.globals()) {
    if (G.getType()->isPointerTy()) {
      if (auto *Canonical = canonicalizeValue(&G)) {
        if (FactIds.try_emplace(Canonical, NumGlobalFacts).second) {
          ++NumGlobalFacts;
        }
      }
    }
  }

  // Collect any additional GlobalValue or module-level Constant pointer operands
  // and build per-function exit & call-callee tables in one linear module pass.
  DenseMap<const Function *, SmallVector<ReturnInst *, 4>> FunctionExits;
  DenseMap<CallBase *, SmallVector<Function *, 4>> CallCallees;
  DenseMap<const Function *, SmallVector<CallBase *, 4>> FunctionCallers;
  SmallVector<Value *, 32> SharedNonGlobals;

  auto RegisterGlobalOrShared = [&](Value *V) {
    auto *Canonical = canonicalizeValue(V);
    if (!Canonical || ownerFunctionOf(Canonical) != nullptr) {
      return;
    }
    if (isa<GlobalValue>(Canonical)) {
      if (FactIds.try_emplace(Canonical, NumGlobalFacts).second) {
        ++NumGlobalFacts;
      }
    } else {
      SharedNonGlobals.push_back(Canonical);
    }
  };

  for (auto &F : M) {
    if (F.empty()) {
      continue;
    }
    auto *CallerNode = DCG ? DCG->getFunction(&F) : nullptr;
    for (auto &BB : F) {
      if (auto *Ret = dyn_cast_or_null<ReturnInst>(BB.getTerminator())) {
        FunctionExits[&F].push_back(Ret);
      }
      for (auto &I : BB) {
        if (auto *CB = dyn_cast<CallBase>(&I)) {
          auto &Callees = CallCallees[CB];
          auto AddCallee = [&](Function *Callee) {
            if (!Callee) {
              return;
            }
            if (!llvm::is_contained(Callees, Callee)) {
              Callees.push_back(Callee);
              FunctionCallers[Callee].push_back(CB);
            }
          };
          if (CallerNode) {
            auto *Resolved = CallerNode->getCall(CB);
            if (auto *CC = dyn_cast_or_null<CommonCall>(Resolved)) {
              AddCallee(CC->getCalledFunction());
            } else if (auto *PC = dyn_cast_or_null<PointerCall>(Resolved)) {
              for (auto *Callee : *PC) {
                AddCallee(Callee);
              }
            }
          }
          if (Callees.empty()) {
            AddCallee(CB->getCalledFunction());
          }
        }
        for (auto &Use : I.operands()) {
          if (Use->getType()->isPointerTy()) {
            RegisterGlobalOrShared(Use.get());
          }
        }
      }
    }
  }

  NumSharedFacts = NumGlobalFacts;
  for (Value *Canonical : SharedNonGlobals) {
    if (FactIds.try_emplace(Canonical, NumSharedFacts).second) {
      ++NumSharedFacts;
    }
  }

  for (auto &F : M) {
    if (F.empty()) {
      continue;
    }
    unsigned NextLocalId = NumSharedFacts;
    auto RegisterLocal = [&](Value *V) {
      auto *Canonical = canonicalizeValue(V);
      if (!Canonical || ownerFunctionOf(Canonical) != &F) {
        return;
      }
      if (FactIds.try_emplace(Canonical, NextLocalId).second) {
        ++NextLocalId;
      }
    };
    for (auto &Arg : F.args()) {
      if (Arg.getType()->isPointerTy()) {
        RegisterLocal(&Arg);
      }
    }
    for (auto &BB : F) {
      for (auto &I : BB) {
        if (I.getType()->isPointerTy()) {
          RegisterLocal(&I);
        }
        for (auto &Use : I.operands()) {
          if (Use->getType()->isPointerTy()) {
            RegisterLocal(Use.get());
          }
        }
      }
    }
    FuncBitWidths[&F] = NextLocalId;
  }

  auto InternContext = [&](const Context &Ctx) -> uint32_t {
    auto [It, Inserted] =
        ContextToId.try_emplace(Ctx, static_cast<uint32_t>(ContextPool.size()));
    if (Inserted) {
      ContextPool.push_back(Ctx);
    }
    return It->second;
  };
  const uint32_t EmptyCtxId = InternContext(Context());
  DenseMap<std::pair<uint32_t, CallBase *>, uint32_t> AppendContextCache;

  auto AppendContextId = [&](uint32_t BaseCtxId, CallBase *CB) -> uint32_t {
    if (MaxContextDepth == 0) {
      return EmptyCtxId;
    }
    auto Key = std::make_pair(BaseCtxId, CB);
    auto It = AppendContextCache.find(Key);
    if (It != AppendContextCache.end()) {
      return It->second;
    }
    Context NextCtx = ContextPool[BaseCtxId];
    NextCtx.append(CB, MaxContextDepth);
    uint32_t NextId = InternContext(NextCtx);
    AppendContextCache[Key] = NextId;
    return NextId;
  };

  auto SetFact = [this](BitVector &Facts, const Function *CurF, Value *V) {
    auto *Canonical = canonicalizeValue(V);
    if (!Canonical) {
      return;
    }
    const Function *Owner = ownerFunctionOf(Canonical);
    if (Owner && Owner != CurF) {
      return;
    }
    auto It = FactIds.find(Canonical);
    if (It != FactIds.end() && It->second < Facts.size()) {
      Facts.set(It->second);
    }
  };

  auto TestFact = [this](const BitVector &Facts, const Function *CurF,
                         Value *V) {
    if (isGuaranteedNonNullValue(V)) {
      return true;
    }
    auto *Canonical = canonicalizeValue(V);
    if (!Canonical) {
      return false;
    }
    const Function *Owner = ownerFunctionOf(Canonical);
    if (Owner && Owner != CurF) {
      return false;
    }
    auto It = FactIds.find(Canonical);
    return It != FactIds.end() && It->second < Facts.size() &&
           Facts.test(It->second);
  };

  auto FilterGlobals = [this](const BitVector &Facts, unsigned TargetWidth) {
    BitVector Filtered(TargetWidth, false);
    if (NumGlobalFacts == 0) {
      return Filtered;
    }
    for (int B = Facts.find_first();
         B >= 0 && static_cast<unsigned>(B) < NumGlobalFacts;
         B = Facts.find_next(B)) {
      Filtered.set(static_cast<unsigned>(B));
    }
    return Filtered;
  };

  auto ApplyLocalTransfer = [&](Instruction *Inst, const BitVector &In,
                                BitVector &Out) {
    Out = In;
    if (!Inst) {
      return;
    }
    const Function *CurF = Inst->getFunction();

    switch (Inst->getOpcode()) {
    case Instruction::Load:
      SetFact(Out, CurF, cast<LoadInst>(Inst)->getPointerOperand());
      break;
    case Instruction::Store:
      SetFact(Out, CurF, cast<StoreInst>(Inst)->getPointerOperand());
      break;
    case Instruction::GetElementPtr:
      SetFact(Out, CurF, cast<GetElementPtrInst>(Inst)->getPointerOperand());
      break;
    case Instruction::Alloca:
      SetFact(Out, CurF, Inst);
      break;
    case Instruction::AddrSpaceCast:
    case Instruction::BitCast:
      if (TestFact(In, CurF, Inst->getOperand(0))) {
        SetFact(Out, CurF, Inst);
      }
      break;
    case Instruction::PHI:
    case Instruction::Select:
      if (Inst->getType()->isPointerTy()) {
        bool AllNonNull = true;
        for (Value *Op : Inst->operands()) {
          if (!Op->getType()->isPointerTy()) {
            continue;
          }
          if (!TestFact(In, CurF, Op)) {
            AllNonNull = false;
            break;
          }
        }
        if (AllNonNull) {
          SetFact(Out, CurF, Inst);
        }
      }
      break;
    case Instruction::Call:
    case Instruction::Invoke:
    case Instruction::CallBr: {
      auto *CB = cast<CallBase>(Inst);
      if (CB->getType()->isPointerTy() && CB->hasRetAttr(Attribute::NonNull)) {
        SetFact(Out, CurF, CB);
      }
      if (isKnownMemoryIntrinsic(CB)) {
        for (Value *Arg : CB->args()) {
          if (Arg->getType()->isPointerTy()) {
            SetFact(Out, CurF, Arg);
          }
        }
      }
      if (!CB->getCalledFunction() &&
          CB->getCalledOperand()->getType()->isPointerTy()) {
        SetFact(Out, CurF, CB->getCalledOperand());
      }
      break;
    }
    default:
      break;
    }
  };

  auto GetBranchNonNullCandidate = [&](Instruction *Inst,
                                       Instruction *Succ) -> Value * {
    auto *Br = dyn_cast<BranchInst>(Inst);
    if (!Br || !Br->isConditional()) {
      return nullptr;
    }
    auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
    if (!Cmp || !Cmp->isEquality()) {
      return nullptr;
    }
    auto *Op0 = Cmp->getOperand(0);
    auto *Op1 = Cmp->getOperand(1);
    if (!Op0->getType()->isPointerTy() || !Op1->getType()->isPointerTy()) {
      return nullptr;
    }
    auto *NullOp = dyn_cast<ConstantPointerNull>(Op0);
    Value *Candidate = Op1;
    if (!NullOp) {
      NullOp = dyn_cast<ConstantPointerNull>(Op1);
      Candidate = Op0;
    }
    if (!NullOp) {
      return nullptr;
    }

    int SuccIndex = -1;
    for (unsigned I = 0; I < Br->getNumSuccessors(); ++I) {
      if (&Br->getSuccessor(I)->front() == Succ) {
        SuccIndex = static_cast<int>(I);
        break;
      }
    }
    if (SuccIndex < 0) {
      return nullptr;
    }

    bool NonNullBranch =
        (Cmp->getPredicate() == ICmpInst::ICMP_EQ && SuccIndex == 1) ||
        (Cmp->getPredicate() == ICmpInst::ICMP_NE && SuccIndex == 0);
    return NonNullBranch ? Candidate : nullptr;
  };

  std::deque<InstCtxKey> Queue;
  DenseSet<InstCtxKey> InQueue;
  using FuncCtxKey = std::pair<const Function *, uint32_t>;
  using CallerContKey = std::pair<CallBase *, uint32_t>;
  DenseMap<FuncCtxKey, SmallVector<CallerContKey, 4>> ReturnProvenance;
  DenseSet<std::pair<FuncCtxKey, CallerContKey>> ReturnProvenanceSeen;

  auto MergeState = [&](const InstCtxKey &Key, const BitVector &Incoming) {
    auto [It, Inserted] = InFacts.try_emplace(Key, Incoming);
    bool Changed = Inserted;
    if (Inserted) {
      ReachableContexts[Key.first].push_back(Key.second);
    } else {
      Changed = intersectBitVectorInPlace(It->second, Incoming);
    }

    if (Changed && InQueue.insert(Key).second) {
      Queue.push_back(Key);
    }
  };

  auto RecordReturnProvenance = [&](Function *Callee, uint32_t CalleeCtxId,
                                    CallBase *Call, uint32_t CallerCtxId) {
    if (!Callee || !Call) {
      return;
    }
    FuncCtxKey ProvKey{Callee, CalleeCtxId};
    CallerContKey Cont{Call, CallerCtxId};
    if (!ReturnProvenanceSeen.insert(std::make_pair(ProvKey, Cont)).second) {
      return;
    }
    ReturnProvenance[ProvKey].push_back(Cont);

    auto ExitsIt = FunctionExits.find(Callee);
    if (ExitsIt == FunctionExits.end()) {
      return;
    }
    for (ReturnInst *Exit : ExitsIt->second) {
      InstCtxKey ExitKey{Exit, CalleeCtxId};
      if (InFacts.count(ExitKey) && InQueue.insert(ExitKey).second) {
        Queue.push_back(ExitKey);
      }
    }
  };

  for (const auto *EntryConst : EntryFunctions) {
    auto *Entry = const_cast<Function *>(EntryConst);
    if (Entry->empty()) {
      continue;
    }
    Instruction *StartInst = &Entry->getEntryBlock().front();
    BitVector Seed(FuncBitWidths.lookup(Entry), false);
    for (auto &Arg : Entry->args()) {
      if (Arg.getType()->isPointerTy() && Arg.hasNonNullAttr()) {
        SetFact(Seed, Entry, &Arg);
      }
    }
    MergeState({StartInst, EmptyCtxId}, Seed);
  }

  BitVector LocalOut;
  BitVector ReturnFacts;
  BitVector EdgeFacts;
  SmallVector<Instruction *, 4> Succs;

  while (!Queue.empty()) {
    InstCtxKey Key = Queue.front();
    Queue.pop_front();
    InQueue.erase(Key);

    auto FactsIt = InFacts.find(Key);
    if (FactsIt == InFacts.end()) {
      continue;
    }

    Instruction *Inst = Key.first;
    const uint32_t CtxId = Key.second;
    const Function *CurF = Inst->getFunction();
    const BitVector In = FactsIt->second;
    ApplyLocalTransfer(Inst, In, LocalOut);

    auto PropagateReturnToCall = [&](ReturnInst *Ret, CallBase *Call,
                                     uint32_t CallerCtxId) {
      if (!Call) {
        return;
      }

      auto CallIt = InFacts.find({Call, CallerCtxId});
      if (CallIt == InFacts.end()) {
        return;
      }

      ApplyLocalTransfer(Call, CallIt->second, ReturnFacts);
      if (auto *RetVal = Ret->getReturnValue()) {
        if (Call->getType()->isPointerTy() && TestFact(In, CurF, RetVal)) {
          SetFact(ReturnFacts, Call->getFunction(), Call);
        }
      }

      Succs.clear();
      collectReturnSites(Call, Succs);
      for (Instruction *RetSite : Succs) {
        MergeState({RetSite, CallerCtxId}, ReturnFacts);
      }
    };

    if (auto *CB = dyn_cast<CallBase>(Inst)) {
      auto CalleesIt = CallCallees.find(CB);
      const bool HasAnyCallee =
          CalleesIt != CallCallees.end() && !CalleesIt->second.empty();
      bool HasDefinedCallee = false;
      bool HasExternalPath = !HasAnyCallee;

      if (HasAnyCallee) {
        for (Function *Callee : CalleesIt->second) {
          if (!Callee || Callee->isDeclaration() || Callee->empty()) {
            HasExternalPath = true;
            continue;
          }

          HasDefinedCallee = true;
          const uint32_t CalleeCtxId = AppendContextId(CtxId, CB);
          RecordReturnProvenance(Callee, CalleeCtxId, CB, CtxId);
          BitVector CalleeFacts =
              FilterGlobals(LocalOut, FuncBitWidths.lookup(Callee));
          const unsigned ArgCount = std::min<unsigned>(
              CB->arg_size(), static_cast<unsigned>(Callee->arg_size()));
          for (unsigned I = 0; I < ArgCount; ++I) {
            auto *Actual = CB->getArgOperand(I);
            auto *Formal = Callee->getArg(I);
            if (!Formal->getType()->isPointerTy()) {
              continue;
            }
            if (Formal->hasNonNullAttr() || TestFact(LocalOut, CurF, Actual)) {
              SetFact(CalleeFacts, Callee, Formal);
            }
          }

          MergeState({&Callee->getEntryBlock().front(), CalleeCtxId},
                     CalleeFacts);
        }
      }

      if (!HasDefinedCallee || HasExternalPath) {
        Succs.clear();
        collectReturnSites(CB, Succs);
        for (Instruction *RetSite : Succs) {
          MergeState({RetSite, CtxId}, LocalOut);
        }
      }
      continue;
    }

    if (auto *Ret = dyn_cast<ReturnInst>(Inst)) {
      auto ProvIt = ReturnProvenance.find({CurF, CtxId});
      if (ProvIt != ReturnProvenance.end()) {
        // Copy small list in case MergeState does not invalidate, or iterate by
        // index (ReturnProvenance is not mutated inside PropagateReturnToCall).
        for (const auto &Continuation : ProvIt->second) {
          PropagateReturnToCall(Ret, Continuation.first, Continuation.second);
        }
      } else if (CtxId == EmptyCtxId) {
        auto CallersIt = FunctionCallers.find(CurF);
        if (CallersIt != FunctionCallers.end()) {
          for (CallBase *Caller : CallersIt->second) {
            PropagateReturnToCall(Ret, Caller, EmptyCtxId);
          }
        }
      }
      continue;
    }

    Succs.clear();
    collectNormalSuccs(Inst, Succs);
    for (Instruction *Succ : Succs) {
      if (Value *Candidate = GetBranchNonNullCandidate(Inst, Succ)) {
        EdgeFacts = LocalOut;
        SetFact(EdgeFacts, CurF, Candidate);
        MergeState({Succ, CtxId}, EdgeFacts);
      } else {
        MergeState({Succ, CtxId}, LocalOut);
      }
    }
  }

  return false;
}

bool ContextSensitiveNullFlowAnalysis::notNull(Value *Ptr, Instruction *Inst,
                                               const Context &Ctx) const {
  if (!Ptr || !Inst || !Ptr->getType()->isPointerTy()) {
    return false;
  }
  if (isGuaranteedNonNullValue(Ptr)) {
    return true;
  }

  auto CtxIt = ContextToId.find(Ctx);
  if (CtxIt == ContextToId.end()) {
    return false;
  }

  auto It = InFacts.find({Inst, CtxIt->second});
  if (It == InFacts.end()) {
    return false;
  }

  auto *Canonical = canonicalizeValue(Ptr);
  if (!Canonical) {
    return false;
  }
  const Function *Owner = ownerFunctionOf(Canonical);
  if (Owner && Owner != Inst->getFunction()) {
    return false;
  }
  auto IdIt = FactIds.find(Canonical);
  return IdIt != FactIds.end() && IdIt->second < It->second.size() &&
         It->second.test(IdIt->second);
}

bool ContextSensitiveNullFlowAnalysis::mayNullAcrossAllContexts(
    Value *Ptr, Instruction *Inst) const {
  if (!Ptr || !Inst || !Ptr->getType()->isPointerTy()) {
    return true;
  }

  auto ReachIt = ReachableContexts.find(Inst);
  if (ReachIt == ReachableContexts.end() || ReachIt->second.empty()) {
    return true;
  }

  if (isGuaranteedNonNullValue(Ptr)) {
    return false;
  }

  auto *Canonical = canonicalizeValue(Ptr);
  if (!Canonical) {
    return true;
  }
  const Function *Owner = ownerFunctionOf(Canonical);
  if (Owner && Owner != Inst->getFunction()) {
    return true;
  }
  auto IdIt = FactIds.find(Canonical);
  if (IdIt == FactIds.end()) {
    return true;
  }
  const unsigned FactId = IdIt->second;

  for (uint32_t CtxId : ReachIt->second) {
    auto FactIt = InFacts.find({Inst, CtxId});
    if (FactIt == InFacts.end() || FactId >= FactIt->second.size() ||
        !FactIt->second.test(FactId)) {
      return true;
    }
  }
  return false;
}

std::vector<ContextSensitiveNullFlowAnalysis::Context>
ContextSensitiveNullFlowAnalysis::getReachableContexts(Instruction *Inst) const {
  std::vector<Context> Result;
  auto It = ReachableContexts.find(Inst);
  if (It == ReachableContexts.end()) {
    return Result;
  }
  Result.reserve(It->second.size());
  for (uint32_t CtxId : It->second) {
    Result.push_back(ContextPool[CtxId]);
  }
  std::sort(Result.begin(), Result.end());
  return Result;
}

std::string
ContextSensitiveNullFlowAnalysis::getContextString(const Context &Ctx) const {
  return Ctx.str();
}

bool ContextSensitiveNullFlowAnalysis::isEntryFunction(const Function *F) const {
  return F && EntryFunctions.count(F);
}

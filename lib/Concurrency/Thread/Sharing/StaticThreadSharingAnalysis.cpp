/*
Scalable thread sharing analysis, ICSE 16. Jeff Huang

This analysis identifies memory locations that are accessed by multiple threads.
It serves as a prerequisite for race detection.

Dependencies:
- SeaDSA (DsaAnalysis): shared-ness is reported per allocation/field from
SeaDSA's graph; aggressive collapsing can over-approximate shared, weak
precision can under-approximate.
- m_threads_complete: when false, some thread entry points were unknown (e.g.
  indirect fork); sharing results may under-approximate (fewer locations marked
  shared) and should be interpreted conservatively.

Soundness/Approximations:
- Shared Data: Considers data shared if accessed by >1 thread, or written by a
multi-run thread.
- Uncollapsed Globals: Uses the accessing pointer as a proxy for the memory
location, which is a reasonable approximation when SeaDSA collapses globals.
- Immutable Data: Distinguishes between reads and writes to ignore immutable
shared data.
*/
#include "Concurrency/Thread/Sharing/StaticThreadSharingAnalysis.h"

#include <algorithm>

#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CallGraph.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/UnificationBased/seadsa/DsaAnalysis.hh"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "Alias/UnificationBased/seadsa/Graph.hh"
#include "Concurrency/API/ThreadAPI.h"
#include "Concurrency/Thread/Sharing/ThreadLocalAnalysis.h"
#include "Concurrency/Thread/ThreadMultiplicity.h"

using namespace llvm;
using namespace seadsa;

namespace {

constexpr int kSummaryField = -1;

struct MemoryAccess {
  const Value *Ptr = nullptr;
  bool IsWrite = false;
  bool ForceSummary = false;
  uint64_t AccessBytes = 1;
};

const Value *getGlobalAccessKey(const Value *V) {
  if (!V) {
    return nullptr;
  }
  V = V->stripPointerCasts();
  if (const auto *CE = dyn_cast<ConstantExpr>(V)) {
    if (CE->isCast()) {
      V = CE->getOperand(0)->stripPointerCasts();
    }
  }
  return dyn_cast<GlobalValue>(V);
}

const Value *getAccessKey(const Value *V) {
  if (!V) {
    return nullptr;
  }
  V = V->stripPointerCasts();
  if (const auto *CE = dyn_cast<ConstantExpr>(V)) {
    if (CE->isCast()) {
      V = CE->getOperand(0)->stripPointerCasts();
    }
  }
  return V;
}

bool isStableAccessKey(const Value *V) {
  V = getAccessKey(V);
  return V && (isa<Argument>(V) || isa<AllocaInst>(V) || isa<GlobalValue>(V) ||
               isa<CallBase>(V));
}

std::vector<const Value *> collectAccessKeys(
    const Value *Ptr, Node *N, Graph &G,
    std::unordered_map<
        const Graph *,
        std::unordered_map<const Node *, std::vector<const Value *>>>
        &globalKeysCache) {
  std::vector<const Value *> keys;
  auto addUnique = [&](const Value *V) {
    if (V && std::find(keys.begin(), keys.end(), V) == keys.end()) {
      keys.push_back(V);
    }
  };

  const auto &allocSites = N->getAllocSites();
  for (const Value *allocSite : allocSites) {
    addUnique(allocSite);
  }

  if (keys.empty() && N->getNodeType().global) {
    auto cacheIt = globalKeysCache.find(&G);
    if (cacheIt == globalKeysCache.end()) {
      auto &nodeToGlobals = globalKeysCache[&G];
      for (const auto &KV : G.globals()) {
        if (!KV.second) {
          continue;
        }
        const Node *globalNode = KV.second->getNode();
        if (!globalNode) {
          continue;
        }
        if (const Value *globalKey = getGlobalAccessKey(KV.first)) {
          auto &vec = nodeToGlobals[globalNode];
          if (std::find(vec.begin(), vec.end(), globalKey) == vec.end()) {
            vec.push_back(globalKey);
          }
        }
      }
      cacheIt = globalKeysCache.find(&G);
    }
    auto nodeIt = cacheIt->second.find(N);
    if (nodeIt != cacheIt->second.end()) {
      for (const Value *globalKey : nodeIt->second) {
        addUnique(globalKey);
      }
    }

    if (keys.empty()) {
      if (const Value *globalKey = getGlobalAccessKey(Ptr)) {
        addUnique(globalKey);
      }
    }
  }

  if (keys.empty()) {
    if (isStableAccessKey(Ptr)) {
      addUnique(getAccessKey(Ptr));
    }
    if (const Value *obj = getUnderlyingObject(Ptr)) {
      if (isStableAccessKey(obj)) {
        addUnique(getAccessKey(obj));
      }
    }
  }

  return keys;
}

uint64_t getTypeStoreBytes(const DataLayout &DL, Type *Ty) {
  if (!Ty || !Ty->isSized()) {
    return 1;
  }
  uint64_t bytes = DL.getTypeStoreSize(Ty);
  return bytes > 0 ? bytes : 1;
}

SmallVector<MemoryAccess, 2> collectMemoryAccesses(const Instruction &I) {
  SmallVector<MemoryAccess, 2> accesses;
  const DataLayout &DL = I.getModule()->getDataLayout();

  if (const auto *LI = dyn_cast<LoadInst>(&I)) {
    accesses.push_back(
        {LI->getPointerOperand(), false, false,
         getTypeStoreBytes(DL, LI->getType())});
    return accesses;
  }
  if (const auto *SI = dyn_cast<StoreInst>(&I)) {
    accesses.push_back(
        {SI->getPointerOperand(), true, false,
         getTypeStoreBytes(DL, SI->getValueOperand()->getType())});
    return accesses;
  }
  if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
    uint64_t bytes = getTypeStoreBytes(DL, RMW->getType());
    accesses.push_back({RMW->getPointerOperand(), false, false, bytes});
    accesses.push_back({RMW->getPointerOperand(), true, false, bytes});
    return accesses;
  }
  if (const auto *CmpXchg = dyn_cast<AtomicCmpXchgInst>(&I)) {
    uint64_t bytes =
        getTypeStoreBytes(DL, CmpXchg->getCompareOperand()->getType());
    accesses.push_back({CmpXchg->getPointerOperand(), false, false, bytes});
    accesses.push_back({CmpXchg->getPointerOperand(), true, false, bytes});
    return accesses;
  }
  if (const auto *MemSet = dyn_cast<MemSetInst>(&I)) {
    accesses.push_back({MemSet->getDest(), true, true, 1});
    return accesses;
  }
  if (const auto *Transfer = dyn_cast<MemTransferInst>(&I)) {
    accesses.push_back({Transfer->getSource(), false, true, 1});
    accesses.push_back({Transfer->getDest(), true, true, 1});
    return accesses;
  }

  return accesses;
}

bool isArrayLikeAccess(const Value *Ptr, const Node &N) {
  if (N.isArray()) {
    return true;
  }

  const Value *current = Ptr;
  while (current) {
    current = current->stripPointerCasts();
    if (const auto *GEP = dyn_cast<GEPOperator>(current)) {
      if (GEP->getSourceElementType()->isArrayTy()) {
        return true;
      }
      current = GEP->getPointerOperand();
      continue;
    }
    break;
  }

  if (const Value *obj = getUnderlyingObject(Ptr)) {
    if (Type *type = obj->getType()) {
      if (type->isPointerTy() && type->getPointerElementType()->isArrayTy()) {
        return true;
      }
    }
  }

  return false;
}

int getAccessFieldKey(const Value *Ptr, const Cell &C, const Node &N) {
  if (N.isOffsetCollapsed() || isArrayLikeAccess(Ptr, N)) {
    return kSummaryField;
  }
  return static_cast<int>(C.getOffset());
}

} // namespace

namespace lotus {

char StaticThreadSharingAnalysis::ID = 0;

StaticThreadSharingAnalysis::StaticThreadSharingAnalysis()
    : ModulePass(ID), m_dsa(nullptr) {}

void StaticThreadSharingAnalysis::getAnalysisUsage(AnalysisUsage &AU) const {
  AU.addRequired<DsaAnalysis>();
  AU.addRequired<CallGraphWrapperPass>();
  AU.setPreservesAll();
}

bool StaticThreadSharingAnalysis::runOnModule(Module &M) {
  m_allocAccesses.clear();
  m_threads.clear();
  m_thread_spawn_counts.clear();
  m_fork_functions.clear();
  m_visited_functions.clear();
  m_non_escaping_allocas.clear();
  m_graph_global_keys_cache.clear();
  m_alloc_classification_cache.clear();
  m_threads_complete = true;
  m_access_paths_complete = true;

  // Identify provably non-escaping stack allocas so escaped stack slots in
  // multi-run threads are not falsely treated as per-instance thread-local.
  ThreadLocal::ThreadLocalAnalysis tla(M);
  tla.analyze();
  for (const Function &F : M) {
    if (F.isDeclaration()) {
      continue;
    }
    for (const Instruction &I : instructions(F)) {
      if (const auto *AI = dyn_cast<AllocaInst>(&I)) {
        if (tla.isThreadLocal(AI)) {
          m_non_escaping_allocas.insert(AI);
        }
      }
    }
  }

  // Get SeaDSA analysis
  DsaAnalysis &dsaPass = getAnalysis<DsaAnalysis>();
  m_dsa = &dsaPass.getDsaAnalysis();

  findStaticThreads(M);

  errs() << "StaticThreadSharingAnalysis: Found " << m_threads.size()
         << " static threads.\n";

  for (const Function *threadEntry : m_threads) {
    visitThread(threadEntry);
  }

  for (const Function *forkFunc : m_fork_functions) {
    if (m_visited_functions.count(forkFunc) == 0) {
      m_threads_complete = false;
      break;
    }
  }

  return false;
}

void StaticThreadSharingAnalysis::findStaticThreads(Module &M) {
  ThreadAPI *api = ThreadAPI::getThreadAPI();
  concurrency::ThreadMultiplicityAnalysis multiplicity(
      M, &getAnalysis<CallGraphWrapperPass>().getCallGraph());

  auto recordThreadEntry = [this](const Function *entryFunc, bool may_repeat) {
    if (!entryFunc) {
      return;
    }
    ++m_thread_spawn_counts[entryFunc];
    if (may_repeat) {
      m_thread_spawn_counts[entryFunc] =
          std::max<unsigned>(m_thread_spawn_counts[entryFunc], 2);
    }
    if (std::find(m_threads.begin(), m_threads.end(), entryFunc) ==
        m_threads.end()) {
      m_threads.push_back(entryFunc);
    }
  };

  // Add main as a thread
  if (Function *Main = M.getFunction("main")) {
    m_threads.push_back(Main);
  } else {
    m_threads_complete = false;
  }

  for (Function &F : M) {
    for (inst_iterator I = inst_begin(F), E = inst_end(F); I != E; ++I) {
      if (api->isTDFork(&*I)) {
        m_fork_functions.insert(&F);
        const Value *entry = api->getForkedFun(&*I);
        const bool may_repeat =
            multiplicity.instructionMayExecuteMultipleTimes(&*I);
        if (!entry) {
          m_threads_complete = false;
          continue;
        }
        if (const Function *entryFunc = dyn_cast<Function>(entry)) {
          recordThreadEntry(entryFunc, may_repeat);
        } else {
          const Value *stripped = entry->stripPointerCasts();
          if (const Function *f = dyn_cast<Function>(stripped)) {
            recordThreadEntry(f, may_repeat);
          } else {
            m_threads_complete = false;
          }
        }
      }
    }
  }
}

void StaticThreadSharingAnalysis::visitThread(const Function *ThreadEntry) {
  std::set<const Function *> visited;
  visitMethod(ThreadEntry, ThreadEntry, visited);
}

void StaticThreadSharingAnalysis::visitMethod(
    const Function *F, const Function *ThreadEntry,
    std::set<const Function *> &Visited) {
  // Traverses the call graph reachable from ThreadEntry.
  // For each function, it iterates all instructions to find memory accesses
  // (Loads/Stores). It resolves the memory location using SeaDSA's graph.

  if (!F || F->isDeclaration() || Visited.count(F))
    return;
  Visited.insert(F);
  m_visited_functions.insert(F);

  ThreadAPI *api = ThreadAPI::getThreadAPI();
  SmallVector<const Function *, 8> directCallees;
  auto isModeledOrPureExternal = [&](const CallBase *CB,
                                     const Function *callee) {
    if (CB->doesNotAccessMemory() || callee->doesNotAccessMemory()) {
      return true;
    }
    if (api && api->getType(CB) != ThreadAPI::TD_DUMMY) {
      return true;
    }
    if (isa<MemSetInst>(CB) || isa<MemTransferInst>(CB) ||
        isa<DbgInfoIntrinsic>(CB)) {
      return true;
    }
    if (const auto *intr = dyn_cast<IntrinsicInst>(CB)) {
      if (intr->getIntrinsicID() == Intrinsic::lifetime_start ||
          intr->getIntrinsicID() == Intrinsic::lifetime_end ||
          intr->getIntrinsicID() == Intrinsic::assume) {
        return true;
      }
    }
    StringRef name = callee->getName();
    return name == "malloc" || name == "calloc" || name == "realloc" ||
           name == "free" || name == "aligned_alloc" || name == "_Znwm" ||
           name == "_Znam" || name == "_ZdlPv" || name == "_ZdaPv";
  };

  // Access analysis
  if (!m_dsa->hasGraph(*F)) {
    m_access_paths_complete = false;
  } else {
    Graph &G = m_dsa->getGraph(*F);
    for (const BasicBlock &BB : *F) {
      for (const Instruction &I : BB) {
        if (const auto *CB = dyn_cast<CallBase>(&I)) {
          const Value *called = CB->getCalledOperand();
          const Function *direct =
              CB->getCalledFunction()
                  ? CB->getCalledFunction()
                  : dyn_cast_or_null<Function>(
                        called ? called->stripPointerCasts() : nullptr);
          if (!direct) {
            m_access_paths_complete = false;
          } else if (direct->isDeclaration()) {
            if (!isModeledOrPureExternal(CB, direct)) {
              m_access_paths_complete = false;
            }
          } else {
            directCallees.push_back(direct);
          }
        }
        for (const MemoryAccess &access : collectMemoryAccesses(I)) {
          recordAccess(access.Ptr, access.IsWrite, ThreadEntry, G,
                       access.ForceSummary, access.AccessBytes);
        }
      }
    }
  }

  for (const Function *Callee : directCallees) {
    visitMethod(Callee, ThreadEntry, Visited);
  }

  // Call graph traversal
  // Use LLVM CallGraph for basic traversal
  // Note: SeaDSA has its own CallGraph which might be more precise for indirect
  // calls But we use getAnalysis<CallGraphWrapperPass> for
  // simplicity/compatibility
  CallGraph &CG = getAnalysis<CallGraphWrapperPass>().getCallGraph();
  CallGraphNode *CGN = CG[F];
  if (CGN) {
    for (auto &CallRecord : *CGN) {
      if (Function *Callee = CallRecord.second->getFunction()) {
        visitMethod(Callee, ThreadEntry, Visited);
      }
    }
  }
}

void StaticThreadSharingAnalysis::recordAccess(const Value *Ptr, bool isWrite,
                                               const Function *ThreadEntry,
                                               Graph &G, bool forceSummary,
                                               uint64_t accessBytes) {
  if (!Ptr) {
    m_access_paths_complete = false;
    return;
  }

  if (!G.hasCell(*Ptr)) {
    m_access_paths_complete = false;
    return;
  }
  const Cell &C = G.getCell(*Ptr);
  Node *N = C.getNode();
  if (!N) {
    m_access_paths_complete = false;
    return;
  }

  const int fieldKey =
      forceSummary ? kSummaryField : getAccessFieldKey(Ptr, C, *N);
  std::vector<const Value *> accessKeys =
      collectAccessKeys(Ptr, N, G, m_graph_global_keys_cache);
  if (accessKeys.empty()) {
    m_access_paths_complete = false;
    return;
  }
  for (const Value *Alloc : accessKeys) {
    AccessInfo &Info = m_allocAccesses[Alloc][fieldKey];
    Info.MaxAccessBytes = std::max(Info.MaxAccessBytes, accessBytes);
    if (isWrite)
      Info.Writers.insert(ThreadEntry);
    else
      Info.Readers.insert(ThreadEntry);
  }
}

bool StaticThreadSharingAnalysis::isMultiRunThread(
    const Function *ThreadEntry) const {
  if (!ThreadEntry || ThreadEntry->getName() == "main")
    return false;
  auto It = m_thread_spawn_counts.find(ThreadEntry);
  if (It == m_thread_spawn_counts.end())
    return false;
  return It->second > 1;
}

StaticThreadSharingAnalysis::SharingClassification
StaticThreadSharingAnalysis::classify(const Value *AllocSite) const {
  if (!m_threads_complete) {
    return SharingClassification::MaybeShared;
  }

  auto cached = m_alloc_classification_cache.find(AllocSite);
  if (cached != m_alloc_classification_cache.end()) {
    return cached->second;
  }

  auto cacheAndReturn = [&](SharingClassification result) {
    m_alloc_classification_cache.emplace(AllocSite, result);
    return result;
  };

  auto it = m_allocAccesses.find(AllocSite);
  if (it == m_allocAccesses.end()) {
    return cacheAndReturn(m_access_paths_complete
                              ? SharingClassification::DefinitelyThreadLocal
                              : SharingClassification::MaybeShared);
  }

  // Check if any field (including kSummaryField and overlapping byte intervals)
  // is shared.
  const Value *strippedAlloc = AllocSite ? AllocSite->stripPointerCasts() : nullptr;
  const bool perInstanceLocal =
      strippedAlloc && isa<AllocaInst>(strippedAlloc) &&
      m_non_escaping_allocas.count(strippedAlloc) != 0;

  auto fieldsOverlap = [](int lhsKey, uint64_t lhsBytes, int rhsKey,
                          uint64_t rhsBytes) {
    if (lhsKey == kSummaryField || rhsKey == kSummaryField) {
      return true;
    }
    const int64_t lhsStart = lhsKey;
    const int64_t rhsStart = rhsKey;
    const int64_t lhsEnd = lhsStart + static_cast<int64_t>(std::max<uint64_t>(1, lhsBytes));
    const int64_t rhsEnd = rhsStart + static_cast<int64_t>(std::max<uint64_t>(1, rhsBytes));
    return lhsStart < rhsEnd && rhsStart < lhsEnd;
  };

  for (const auto &pair : it->second) {
    std::set<const Function *> mergedWriters;
    std::set<const Function *> mergedReaders;
    for (const auto &other : it->second) {
      if (!fieldsOverlap(pair.first, pair.second.MaxAccessBytes, other.first,
                         other.second.MaxAccessBytes)) {
        continue;
      }
      mergedWriters.insert(other.second.Writers.begin(),
                           other.second.Writers.end());
      mergedReaders.insert(other.second.Readers.begin(),
                           other.second.Readers.end());
    }

    const size_t writerCount = mergedWriters.size();
    if (writerCount == 0) {
      continue;
    }

    size_t distinctThreads = writerCount;
    for (const Function *reader : mergedReaders) {
      if (mergedWriters.count(reader) == 0) {
        ++distinctThreads;
        if (distinctThreads > 1) {
          break;
        }
      }
    }
    bool multi_run_writer =
        !perInstanceLocal &&
        std::any_of(mergedWriters.begin(), mergedWriters.end(),
                    [this](const Function *F) { return isMultiRunThread(F); });

    if (distinctThreads > 1 || multi_run_writer) {
      return cacheAndReturn(SharingClassification::DefinitelyShared);
    }
  }
  return cacheAndReturn(m_access_paths_complete
                            ? SharingClassification::DefinitelyThreadLocal
                            : SharingClassification::MaybeShared);
}

bool StaticThreadSharingAnalysis::isShared(const Value *AllocSite) const {
  return classify(AllocSite) != SharingClassification::DefinitelyThreadLocal;
}

StaticThreadSharingAnalysis::SharingClassification
StaticThreadSharingAnalysis::classify(const Instruction *Inst) const {
  if (!m_dsa || !m_threads_complete)
    return SharingClassification::MaybeShared;

  const Function *F = Inst->getFunction();
  if (!m_dsa->hasGraph(*F))
    return SharingClassification::MaybeShared;

  Graph &G = m_dsa->getGraph(*F);
  SharingClassification strongest =
      SharingClassification::DefinitelyThreadLocal;

  SmallVector<MemoryAccess, 2> accesses = collectMemoryAccesses(*Inst);
  if (accesses.empty()) {
    return SharingClassification::DefinitelyThreadLocal;
  }

  for (const MemoryAccess &access : accesses) {
    if (!access.Ptr || !G.hasCell(*access.Ptr)) {
      strongest = SharingClassification::MaybeShared;
      continue;
    }

    const Cell &C = G.getCell(*access.Ptr);
    Node *N = C.getNode();
    if (!N) {
      strongest = SharingClassification::MaybeShared;
      continue;
    }

    std::vector<const Value *> accessKeys =
        collectAccessKeys(access.Ptr, N, G, m_graph_global_keys_cache);
    if (accessKeys.empty()) {
      strongest = SharingClassification::MaybeShared;
      continue;
    }

    for (const Value *Alloc : accessKeys) {
      SharingClassification classification = classify(Alloc);
      if (classification == SharingClassification::DefinitelyShared) {
        return classification;
      }
      if (classification == SharingClassification::MaybeShared) {
        strongest = SharingClassification::MaybeShared;
      }
    }
  }

  return strongest;
}

bool StaticThreadSharingAnalysis::isShared(const Instruction *Inst) const {
  return classify(Inst) != SharingClassification::DefinitelyThreadLocal;
}

} // namespace lotus

#include "Alias/Specialized/UnderApproxAA/EquivDB.h"

#include "Alias/Specialized/UnderApproxAA/Canonical.h"

#include <algorithm>
#include <deque>
#include <vector>

#include <llvm/ADT/Hashing.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/MemorySSA.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>

using namespace llvm;
using namespace UnderApprox;

namespace {

constexpr VarId kInvalidVar = static_cast<VarId>(-1);

inline bool isPointerValue(const Value *V) {
  return V && V->getType()->isPointerTy();
}

bool isFreshAllocationRoot(const Value *V) {
  if (isa<AllocaInst>(V))
    return true;

  if (isAllocationCall(V))
    return true;

  const auto *CB = dyn_cast<CallBase>(V);
  return CB && CB->getType()->isPointerTy() &&
         CB->hasRetAttr(Attribute::NoAlias);
}

inline bool mayWriteThroughCall(const CallBase &CB) {
  return !CB.onlyReadsMemory() && !CB.doesNotAccessMemory();
}

inline void fpMixVal(uint64_t &H, uint64_t V) {
  H = ((H << 5) | (H >> 59)) ^ V;
  H *= 0x517cc1b727220a95ULL;
}

inline uint64_t fpPtrVal(const void *P) {
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(P));
}

} // namespace

struct EquivDB::SharedContext {
  DenseMap<PathAtom, FieldLabel, PathAtomInfo> PathInterner;
  DenseMap<IndexExprNode, uint32_t, IndexExprNodeInfo> IndexNodeInterner;
  DenseMap<const Value *, uint32_t> IndexExprCache;
  struct CachedSummary {
    uint64_t Fingerprint = 0;
    std::unique_ptr<FunctionSummary> Summary;
  };
  DenseMap<const Function *, CachedSummary> SummaryCache;
  FieldLabel NextFieldLabel = 1;
};

std::shared_ptr<EquivDB::SharedContext> EquivDB::createSharedContext() {
  return std::make_shared<SharedContext>();
}

uint64_t EquivDB::computeFingerprint(const Function &F) {
  uint64_t H0 = fpPtrVal(&F) ^ (static_cast<uint64_t>(F.arg_size()) << 32) ^
                static_cast<uint64_t>(F.size());
  uint64_t H1 = 0x9e3779b97f4a7c15ULL;

  for (const Argument &A : F.args()) {
    fpMixVal(H0, A.getArgNo());
    fpMixVal(H1, fpPtrVal(A.getType()));
  }

  for (const BasicBlock &BB : F) {
    fpMixVal(H0, BB.size());
    for (const Instruction &I : BB) {
      const uint64_t Meta =
          (static_cast<uint64_t>(I.getOpcode()) << 32) | I.getNumOperands();
      fpMixVal(H0, fpPtrVal(&I) ^ Meta);
      fpMixVal(H1, fpPtrVal(I.getType()));
      for (const Use &U : I.operands())
        fpMixVal(H0, fpPtrVal(U.get()));
    }
  }

  uint64_t H = H0 ^ ((H1 << 13) | (H1 >> 51));
  H ^= H >> 32;
  H *= 0x9e3779b97f4a7c15ULL;
  H ^= H >> 29;
  return H;
}

unsigned EquivDB::PointerKeyInfo::getHashValue(const PointerKey &Key) {
  hash_code H = hash_combine(static_cast<unsigned>(Key.K), Key.Base);
  for (FieldLabel F : Key.Path.Fields)
    H = hash_combine(H, F);
  return static_cast<unsigned>(H);
}

unsigned EquivDB::SlotIdInfo::getHashValue(const SlotId &Slot) {
  return static_cast<unsigned>(hash_combine(Slot.Object, Slot.ByteOffset));
}

unsigned EquivDB::IndexExprNodeInfo::getHashValue(const IndexExprNode &N) {
  return static_cast<unsigned>(
      hash_combine(static_cast<unsigned>(N.Kind), N.OpOrArgNo, N.ValA, N.ValB));
}

unsigned EquivDB::PathAtomInfo::getHashValue(const PathAtom &Atom) {
  return static_cast<unsigned>(
      hash_combine(Atom.SourceElementType, Atom.OperandIndex, Atom.ExprId));
}

EquivDB::EquivDB(Function &Func, MemorySSA *MemSSA, DominatorTree *DomTree,
                 std::shared_ptr<SharedContext> Shared)
    : DL(Func.getParent()->getDataLayout()), F(Func), MSSA(MemSSA),
      DT(DomTree),
      SharedCtx(Shared ? std::move(Shared) : createSharedContext()) {
  if (F.empty())
    return;

  runDataflow();
  finalizeQueryState();
}

EquivDB::RefKind EquivDB::classifyRootKind(const Value *Base) const {
  if (!Base)
    return RefKind::Invalid;
  if (isa<GlobalValue>(Base) || isa<ConstantPointerNull>(Base))
    return RefKind::Fixed;
  if (isFreshAllocationRoot(Base))
    return RefKind::Fresh;
  return RefKind::Value;
}

EquivDB::PointerRef EquivDB::makeRootRef(RefKind Kind, const Value *Base) {
  if (!Base)
    return PointerRef{};

  PointerKey Key;
  Key.K = Kind;
  Key.Base = Base;

  auto It = PointerInterner.find(Key);
  if (It != PointerInterner.end())
    return PointerRef{It->second};

  VarId Var = static_cast<VarId>(VarTable.size());
  VarInfo Info;
  Info.K = Kind;
  Info.Base = Base;
  VarTable.push_back(std::move(Info));
  PointerInterner.try_emplace(std::move(Key), Var);
  return PointerRef{Var};
}

VarId EquivDB::internAccessPathVar(const PointerKey &Key) {
  auto It = PointerInterner.find(Key);
  if (It != PointerInterner.end())
    return It->second;

  VarId Var = static_cast<VarId>(VarTable.size());
  VarInfo Info;
  Info.K = RefKind::AccessPath;
  Info.Base = Key.Base;
  Info.Path = Key.Path;
  VarTable.push_back(std::move(Info));
  PointerInterner.try_emplace(Key, Var);
  return Var;
}

EquivDB::PointerRef EquivDB::makeAccessPathRef(PointerRef BaseRef,
                                               const AccessPath &Suffix) {
  if (!BaseRef.valid())
    return PointerRef{};

  const VarInfo &BaseInfo = VarTable[BaseRef.Var];
  const Value *RootBase = BaseInfo.Base;
  if (BaseInfo.Path.Fields.empty() && Suffix.Fields.empty())
    return BaseRef;

  PointerKey Key;
  Key.K = RefKind::AccessPath;
  Key.Base = RootBase;
  Key.Path.Fields.reserve(BaseInfo.Path.Fields.size() + Suffix.Fields.size());
  if (BaseInfo.K == RefKind::AccessPath)
    Key.Path = BaseInfo.Path;
  Key.Path.Fields.append(Suffix.Fields.begin(), Suffix.Fields.end());

  if (Key.Path.Fields.empty())
    return makeRootRef(classifyRootKind(RootBase), RootBase);

  return PointerRef{internAccessPathVar(Key)};
}

EquivDB::MustAliasState EquivDB::buildEntryState() {
  MustAliasState State;
  for (Argument &Arg : F.args()) {
    if (!Arg.getType()->isPointerTy())
      continue;
    State.ExprEnv[&Arg] = makeRootRef(RefKind::Value, &Arg);
  }
  return State;
}

EquivDB::MustAliasState EquivDB::intersectStates(const MustAliasState &LHS,
                                                 const MustAliasState &RHS) {
  MustAliasState Result;

  // Iterate the smaller map in each intersection.
  if (!LHS.ExprEnv.empty() && !RHS.ExprEnv.empty()) {
    const auto &SmallEnv =
        LHS.ExprEnv.size() <= RHS.ExprEnv.size() ? LHS.ExprEnv : RHS.ExprEnv;
    const auto &LargeEnv =
        LHS.ExprEnv.size() <= RHS.ExprEnv.size() ? RHS.ExprEnv : LHS.ExprEnv;
    Result.ExprEnv.reserve(SmallEnv.size());
    for (const auto &KV : SmallEnv) {
      auto It = LargeEnv.find(KV.first);
      if (It != LargeEnv.end() && KV.second == It->second)
        Result.ExprEnv[KV.first] = KV.second;
    }
  }

  if (!LHS.MustStore.empty() && !RHS.MustStore.empty()) {
    const auto &SmallStore = LHS.MustStore.size() <= RHS.MustStore.size()
                                 ? LHS.MustStore
                                 : RHS.MustStore;
    const auto &LargeStore = LHS.MustStore.size() <= RHS.MustStore.size()
                                 ? RHS.MustStore
                                 : LHS.MustStore;
    Result.MustStore.reserve(SmallStore.size());
    for (const auto &KV : SmallStore) {
      auto It = LargeStore.find(KV.first);
      if (It != LargeStore.end() && KV.second == It->second)
        Result.MustStore.try_emplace(KV.first, KV.second);
    }
  }

  return Result;
}

bool EquivDB::stateEquivalent(const MustAliasState &LHS,
                              const MustAliasState &RHS) {
  if (LHS.ExprEnv.size() != RHS.ExprEnv.size() ||
      LHS.MustStore.size() != RHS.MustStore.size())
    return false;

  for (const auto &KV : LHS.ExprEnv) {
    auto It = RHS.ExprEnv.find(KV.first);
    if (It == RHS.ExprEnv.end() || !(KV.second == It->second))
      return false;
  }

  for (const auto &KV : LHS.MustStore) {
    auto It = RHS.MustStore.find(KV.first);
    if (It == RHS.MustStore.end() || !(KV.second == It->second))
      return false;
  }

  return true;
}

EquivDB::MustAliasState EquivDB::buildInState(const BasicBlock &BB) {
  if (&BB == &F.getEntryBlock())
    return buildEntryState();

  auto PI = pred_begin(&BB);
  auto PE = pred_end(&BB);
  if (PI == PE)
    return MustAliasState();

  static const MustAliasState EmptyState;
  auto OutOf = [&](const BasicBlock *B) -> const MustAliasState & {
    auto It = OutStates.find(B);
    return It == OutStates.end() ? EmptyState : It->second;
  };

  const BasicBlock *FirstPred = *PI++;
  if (PI == PE)
    return OutOf(FirstPred);

  MustAliasState Result = intersectStates(OutOf(FirstPred), OutOf(*PI));
  for (++PI; PI != PE; ++PI)
    Result = intersectStates(Result, OutOf(*PI));
  return Result;
}

uint32_t EquivDB::internIndexExprNode(const IndexExprNode &Node) const {
  auto Ins = SharedCtx->IndexNodeInterner.try_emplace(
      Node, static_cast<uint32_t>(SharedCtx->IndexNodeInterner.size() + 1));
  return Ins.first->second;
}

uint32_t EquivDB::normalizeIndexExpr(const Value *V, unsigned Depth) const {
  if (!V) {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Null;
    return internIndexExprNode(Node);
  }

  if (Depth > 8) {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Leaf;
    Node.ValA = reinterpret_cast<uintptr_t>(V);
    return internIndexExprNode(Node);
  }

  V = stripNoopArithmetic(V);

  if (const auto *CI = dyn_cast<ConstantInt>(V)) {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Const;
    Node.ValA = reinterpret_cast<uintptr_t>(CI);
    return internIndexExprNode(Node);
  }

  if (const auto *GV = dyn_cast<GlobalValue>(V)) {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Global;
    Node.ValA = reinterpret_cast<uintptr_t>(GV);
    return internIndexExprNode(Node);
  }

  if (const auto *Arg = dyn_cast<Argument>(V)) {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Arg;
    Node.OpOrArgNo = Arg->getArgNo();
    Node.ValA = reinterpret_cast<uintptr_t>(Arg->getType());
    return internIndexExprNode(Node);
  }

  const auto *Op = dyn_cast<Operator>(V);
  if (!Op || !V->getType()->isIntegerTy()) {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Leaf;
    Node.ValA = reinterpret_cast<uintptr_t>(V);
    return internIndexExprNode(Node);
  }

  switch (Op->getOpcode()) {
  case Instruction::ZExt:
  case Instruction::SExt:
  case Instruction::Trunc:
  case Instruction::Freeze: {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Unary;
    Node.OpOrArgNo = Op->getOpcode();
    Node.ValA = normalizeIndexExpr(Op->getOperand(0), Depth + 1);
    return internIndexExprNode(Node);
  }
  case Instruction::Add:
  case Instruction::Mul:
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor: {
    uint32_t L = normalizeIndexExpr(Op->getOperand(0), Depth + 1);
    uint32_t R = normalizeIndexExpr(Op->getOperand(1), Depth + 1);
    if (L > R)
      std::swap(L, R);
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Binary;
    Node.OpOrArgNo = Op->getOpcode();
    Node.ValA = L;
    Node.ValB = R;
    return internIndexExprNode(Node);
  }
  case Instruction::Sub:
  case Instruction::Shl:
  case Instruction::AShr:
  case Instruction::LShr: {
    uint32_t L = normalizeIndexExpr(Op->getOperand(0), Depth + 1);
    uint32_t R = normalizeIndexExpr(Op->getOperand(1), Depth + 1);
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Binary;
    Node.OpOrArgNo = Op->getOpcode();
    Node.ValA = L;
    Node.ValB = R;
    return internIndexExprNode(Node);
  }
  default: {
    IndexExprNode Node;
    Node.Kind = IndexExprNode::Tag::Leaf;
    Node.ValA = reinterpret_cast<uintptr_t>(V);
    return internIndexExprNode(Node);
  }
  }
}

FieldLabel EquivDB::internPathAtom(const PathAtom &Atom) {
  auto Ins = SharedCtx->PathInterner.try_emplace(Atom, SharedCtx->NextFieldLabel);
  if (Ins.second)
    ++SharedCtx->NextFieldLabel;
  return Ins.first->second;
}

bool EquivDB::buildGEPPath(const GEPOperator &GEP, AccessPath &Out) {
  Out.Fields.clear();
  const Type *SourceTy = GEP.getSourceElementType();
  Out.Fields.reserve(GEP.getNumOperands());
  for (unsigned I = 1, E = GEP.getNumOperands(); I < E; ++I) {
    const Value *Idx = GEP.getOperand(I);
    auto CIt = SharedCtx->IndexExprCache.find(Idx);
    uint32_t ExprId;
    if (CIt != SharedCtx->IndexExprCache.end()) {
      ExprId = CIt->second;
    } else {
      ExprId = normalizeIndexExpr(Idx);
      SharedCtx->IndexExprCache.try_emplace(Idx, ExprId);
    }

    PathAtom Atom;
    Atom.SourceElementType = SourceTy;
    Atom.OperandIndex = I;
    Atom.ExprId = ExprId;
    Out.Fields.push_back(internPathAtom(Atom));
  }
  return true;
}

EquivDB::PointerRef EquivDB::lookupValueRef(const Value *V,
                                            MustAliasState &State) {
  if (!isPointerValue(V))
    return PointerRef{};

  auto It = State.ExprEnv.find(V);
  if (It != State.ExprEnv.end())
    return It->second;

  if (isa<ConstantPointerNull>(V) || isa<GlobalValue>(V))
    return makeRootRef(RefKind::Fixed, V);

  const Value *Stripped = stripNoopCasts(V);
  if (Stripped != V)
    return lookupValueRef(Stripped, State);

  if (const auto *GEP = dyn_cast<GEPOperator>(V))
    return evaluateGEP(*GEP, State);

  if (const auto *Op = dyn_cast<Operator>(V)) {
    if (Op->getOpcode() == Instruction::IntToPtr) {
      const Value *IntVal = stripNoopArithmetic(Op->getOperand(0));
      if (const auto *PTI = dyn_cast<Operator>(IntVal))
        if (PTI->getOpcode() == Instruction::PtrToInt)
          return lookupValueRef(PTI->getOperand(0), State);
    }
  }

  if (const auto *Arg = dyn_cast<Argument>(V)) {
    PointerRef Ref = makeRootRef(RefKind::Value, Arg);
    State.ExprEnv[V] = Ref;
    return Ref;
  }

  if (const auto *AI = dyn_cast<AllocaInst>(V)) {
    PointerRef Ref = makeRootRef(RefKind::Fresh, AI);
    State.ExprEnv[V] = Ref;
    return Ref;
  }

  if (const auto *CB = dyn_cast<CallBase>(V))
    if (CB->hasRetAttr(Attribute::NoAlias) || isAllocationCall(CB)) {
      PointerRef Ref = makeRootRef(RefKind::Fresh, CB);
      State.ExprEnv[V] = Ref;
      return Ref;
    }

  return PointerRef{};
}

EquivDB::PointerRef EquivDB::evaluateGEPReadOnly(const GEPOperator &GEP,
                                                 const MustAliasState &State) {
  PointerRef BaseRef = lookupValueRefReadOnly(GEP.getPointerOperand(), State);
  if (!BaseRef.valid())
    return PointerRef{};

  if (GEP.hasAllZeroIndices())
    return BaseRef;

  AccessPath Path;
  if (!buildGEPPath(GEP, Path))
    return PointerRef{};

  return makeAccessPathRef(BaseRef, Path);
}

EquivDB::PointerRef EquivDB::lookupValueRefReadOnly(const Value *V,
                                                    const MustAliasState &State) {
  if (!isPointerValue(V))
    return PointerRef{};

  auto It = State.ExprEnv.find(V);
  if (It != State.ExprEnv.end())
    return It->second;

  if (isa<ConstantPointerNull>(V) || isa<GlobalValue>(V))
    return makeRootRef(RefKind::Fixed, V);

  const Value *Stripped = stripNoopCasts(V);
  if (Stripped != V)
    return lookupValueRefReadOnly(Stripped, State);

  if (const auto *GEP = dyn_cast<GEPOperator>(V))
    return evaluateGEPReadOnly(*GEP, State);

  if (const auto *Op = dyn_cast<Operator>(V)) {
    if (Op->getOpcode() == Instruction::IntToPtr) {
      const Value *IntVal = stripNoopArithmetic(Op->getOperand(0));
      if (const auto *PTI = dyn_cast<Operator>(IntVal))
        if (PTI->getOpcode() == Instruction::PtrToInt)
          return lookupValueRefReadOnly(PTI->getOperand(0), State);
    }
  }

  if (const auto *Arg = dyn_cast<Argument>(V))
    return makeRootRef(RefKind::Value, Arg);

  if (const auto *AI = dyn_cast<AllocaInst>(V))
    return makeRootRef(RefKind::Fresh, AI);

  if (const auto *CB = dyn_cast<CallBase>(V))
    if (CB->hasRetAttr(Attribute::NoAlias) || isAllocationCall(CB))
      return makeRootRef(RefKind::Fresh, CB);

  return PointerRef{};
}

EquivDB::PointerRef EquivDB::evaluatePHI(const PHINode &PN) {
  if (!PN.getType()->isPointerTy())
    return PointerRef{};

  static const MustAliasState EmptyState;
  PointerRef Common;
  bool Seen = false;

  for (unsigned I = 0, E = PN.getNumIncomingValues(); I < E; ++I) {
    const BasicBlock *Pred = PN.getIncomingBlock(I);
    const Value *InV = PN.getIncomingValue(I);

    auto PIt = OutStates.find(Pred);
    const MustAliasState &PredState =
        PIt != OutStates.end() ? PIt->second : EmptyState;
    PointerRef Incoming = lookupValueRefReadOnly(InV, PredState);
    if (!Incoming.valid())
      return PointerRef{};

    if (!Seen) {
      Common = Incoming;
      Seen = true;
      continue;
    }

    if (!(Common == Incoming))
      return PointerRef{};
  }

  return Common;
}

EquivDB::PointerRef EquivDB::evaluateSelect(const SelectInst &SI,
                                            MustAliasState &State) {
  if (!SI.getType()->isPointerTy())
    return PointerRef{};

  if (const auto *Cond = dyn_cast<ConstantInt>(SI.getCondition())) {
    return lookupValueRef(Cond->isOne() ? SI.getTrueValue() : SI.getFalseValue(),
                          State);
  }

  PointerRef T = lookupValueRef(SI.getTrueValue(), State);
  if (!T.valid())
    return PointerRef{};
  PointerRef FRef = lookupValueRef(SI.getFalseValue(), State);
  if (FRef.valid() && T == FRef)
    return T;
  return PointerRef{};
}

EquivDB::PointerRef EquivDB::evaluateGEP(const GEPOperator &GEP,
                                         MustAliasState &State) {
  PointerRef BaseRef = lookupValueRef(GEP.getPointerOperand(), State);
  if (!BaseRef.valid())
    return PointerRef{};

  if (GEP.hasAllZeroIndices())
    return BaseRef;

  AccessPath Path;
  if (!buildGEPPath(GEP, Path))
    return PointerRef{};

  return makeAccessPathRef(BaseRef, Path);
}

bool EquivDB::tryGetSingletonSlot(const Value *Ptr, SlotId &Out) const {
  if (!isPointerValue(Ptr))
    return false;

  auto Ins = SlotCache.try_emplace(Ptr);
  if (!Ins.second) {
    if (Ins.first->second.Valid)
      Out = Ins.first->second.Slot;
    return Ins.first->second.Valid;
  }
  SlotCacheEntry &Entry = Ins.first->second;

  unsigned AddrSpace = Ptr->getType()->getPointerAddressSpace();
  APInt Offset(DL.getPointerSizeInBits(AddrSpace), 0);
  const Value *Base = Ptr->stripAndAccumulateInBoundsConstantOffsets(DL, Offset);
  const Value *Obj = getUnderlyingObject(Ptr);
  if (!Obj || Base != Obj)
    return false;

  if (!isa<AllocaInst>(Obj) && !isa<GlobalVariable>(Obj) &&
      !isFreshAllocationRoot(Obj))
    return false;

  Entry.Valid = true;
  Entry.Slot.Object = Obj;
  Entry.Slot.ByteOffset = Offset.getSExtValue();
  Out = Entry.Slot;
  return true;
}

EquivDB::PointerRef EquivDB::evaluateLoad(const LoadInst &LI,
                                          MustAliasState &State) {
  if (!LI.getType()->isPointerTy())
    return PointerRef{};

  SlotId Slot;
  if (!tryGetSingletonSlot(LI.getPointerOperand(), Slot))
    return PointerRef{};

  auto It = State.MustStore.find(Slot);
  if (It != State.MustStore.end())
    return It->second;

  PointerRef Ref = recoverLoadFromMemorySSA(LI, State);
  if (Ref.valid())
    return Ref;

  Ref = recoverLoadFromDominatorTree(LI, State);
  if (Ref.valid())
    return Ref;

  return PointerRef{};
}

bool EquivDB::dominatesInst(const Instruction *Def,
                            const Instruction *Use) const {
  if (!DT || !Def || !Use || Def == Use)
    return false;
  return DT->dominates(Def, Use);
}

EquivDB::PointerRef EquivDB::recoverLoadFromMemorySSA(const LoadInst &LI,
                                                      MustAliasState &State) {
  if (!MSSA)
    return PointerRef{};

  SlotId LoadSlot;
  if (!tryGetSingletonSlot(LI.getPointerOperand(), LoadSlot))
    return PointerRef{};

  MemoryAccess *MA = MSSA->getMemoryAccess(&LI);
  if (!MA)
    return PointerRef{};

  MemorySSAWalker *Walker = MSSA->getWalker();
  MemoryAccess *Clob = nullptr;
  if (Walker) {
    Clob = Walker->getClobberingMemoryAccess(MA);
  } else if (auto *MUD = dyn_cast<MemoryUseOrDef>(MA)) {
    Clob = MUD->getDefiningAccess();
  }
  if (!Clob)
    return PointerRef{};

  SmallVector<PointerRef, 4> StoredRefs;
  SmallPtrSet<const MemoryAccess *, 8> Visited;

  auto Collect = [&](auto &Self, MemoryAccess *Access) -> bool {
    if (!Access || !Visited.insert(Access).second)
      return false;

    if (auto *Phi = dyn_cast<MemoryPhi>(Access)) {
      if (Phi->getNumIncomingValues() == 0)
        return false;

      for (const Use &IncU : Phi->incoming_values()) {
        auto *Incoming = cast<MemoryAccess>(IncU.get());
        if (!Self(Self, Incoming))
          return false;
      }
      return !StoredRefs.empty();
    }

    auto *MUD = dyn_cast<MemoryUseOrDef>(Access);
    auto *SI = MUD ? dyn_cast_or_null<StoreInst>(MUD->getMemoryInst()) : nullptr;
    if (!SI)
      return false;

    SlotId StoreSlot;
    if (!tryGetSingletonSlot(SI->getPointerOperand(), StoreSlot) ||
        !(StoreSlot == LoadSlot))
      return false;

    PointerRef Stored = lookupValueRef(SI->getValueOperand(), State);
    if (!Stored.valid())
      return false;

    StoredRefs.push_back(Stored);
    return true;
  };

  if (!Collect(Collect, Clob) || StoredRefs.empty())
    return PointerRef{};

  PointerRef Common = StoredRefs.front();
  for (const PointerRef &Ref : StoredRefs)
    if (!(Ref == Common))
      return PointerRef{};

  return Common;
}

void EquivDB::ensureStoreIndex() const {
  if (StoreIndexBuilt)
    return;
  StoreIndexBuilt = true;
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      if (const auto *SI = dyn_cast<StoreInst>(&I)) {
        SlotId StoreSlot;
        if (tryGetSingletonSlot(SI->getPointerOperand(), StoreSlot))
          StoresBySlot[StoreSlot].push_back(SI);
      }
      if (I.mayWriteToMemory())
        MayWriteInsts.push_back(&I);
    }
  }
}

EquivDB::PointerRef
EquivDB::recoverLoadFromDominatorTree(const LoadInst &LI, MustAliasState &State) {
  if (MSSA || !DT)
    return PointerRef{};

  SlotId LoadSlot;
  if (!tryGetSingletonSlot(LI.getPointerOperand(), LoadSlot))
    return PointerRef{};

  ensureStoreIndex();

  const StoreInst *UniqueStore = nullptr;
  auto SIt = StoresBySlot.find(LoadSlot);
  if (SIt != StoresBySlot.end()) {
    for (const StoreInst *SI : SIt->second) {
      if (!dominatesInst(SI, &LI))
        continue;

      if (UniqueStore && UniqueStore != SI)
        return PointerRef{};
      UniqueStore = SI;
    }
  }

  if (!UniqueStore)
    return PointerRef{};

  for (const Instruction *I : MayWriteInsts) {
    if (I == UniqueStore || I == &LI)
      continue;
    if (!dominatesInst(UniqueStore, I) || !dominatesInst(I, &LI))
      continue;
    return PointerRef{};
  }

  return lookupValueRef(UniqueStore->getValueOperand(), State);
}

const EquivDB::FunctionSummary &
EquivDB::summarizeFunction(const Function *Callee,
                           unsigned *OutMinDepDepth) const {
  static const FunctionSummary EmptySummary{};
  static constexpr unsigned kNoDep = ~0u;
  if (!Callee)
    return EmptySummary;

  auto ActiveIt = SummaryActiveDepth.find(Callee);
  if (ActiveIt != SummaryActiveDepth.end()) {
    if (OutMinDepDepth && ActiveIt->second < *OutMinDepDepth)
      *OutMinDepDepth = ActiveIt->second;
    return EmptySummary;
  }

  if (SummaryChecked.count(Callee)) {
    auto CacheIt = SharedCtx->SummaryCache.find(Callee);
    if (CacheIt != SharedCtx->SummaryCache.end())
      return *CacheIt->second.Summary;
  }

  auto LocalIt = LocalSummaryCache.find(Callee);
  if (LocalIt != LocalSummaryCache.end()) {
    if (OutMinDepDepth && LocalIt->second.MinDepDepth < *OutMinDepDepth)
      *OutMinDepDepth = LocalIt->second.MinDepDepth;
    return *LocalIt->second.Summary;
  }

  const uint64_t FP = computeFingerprint(*Callee);
  auto CacheIt = SharedCtx->SummaryCache.find(Callee);
  if (CacheIt != SharedCtx->SummaryCache.end() &&
      CacheIt->second.Fingerprint == FP) {
    SummaryChecked.insert(Callee);
    return *CacheIt->second.Summary;
  }

  const unsigned MyDepth = ++SummaryCurrentDepth;
  SummaryActiveDepth[Callee] = MyDepth;
  unsigned LocalMinDep = kNoDep;

  auto SummaryPtr = std::make_unique<FunctionSummary>();
  FunctionSummary &Summary = *SummaryPtr;
  auto Finish = [&](std::unique_ptr<FunctionSummary> Result)
      -> const FunctionSummary & {
    const FunctionSummary *Raw = Result.get();
    SummaryActiveDepth.erase(Callee);
    --SummaryCurrentDepth;
    if (SummaryCurrentDepth == 0) {
      LocalSummaryCache.clear();
    }
    if (LocalMinDep < MyDepth) {
      // Depended on an active ancestor strictly above MyDepth: keep local to
      // this top-level traversal and propagate the dependency upward.
      if (SummaryCurrentDepth > 0) {
        auto &LSlot = LocalSummaryCache[Callee];
        LSlot.MinDepDepth = LocalMinDep;
        LSlot.Summary = std::move(Result);
      } else {
        // Should not happen (MyDepth == 1 implies LocalMinDep >= 1), keep safe.
        LocalSummaryCache[Callee] = {LocalMinDep, std::move(Result)};
      }
      if (OutMinDepDepth && LocalMinDep < *OutMinDepDepth)
        *OutMinDepDepth = LocalMinDep;
    } else {
      auto &Slot = SharedCtx->SummaryCache[Callee];
      Slot.Fingerprint = FP;
      Slot.Summary = std::move(Result);
      SummaryChecked.insert(Callee);
    }
    return *Raw;
  };

  if (Callee->isDeclaration() || Callee->empty())
    return Finish(std::move(SummaryPtr));

  // Fast-path: if Callee does not return a pointer and contains no stores or
  // memory-writing calls, its summary cannot produce a pointer return or store
  // effects.
  if (!Callee->getReturnType()->isPointerTy()) {
    bool HasWrite = false;
    bool SawRet = false;
    for (const BasicBlock &BB : *Callee) {
      if (isa<ReturnInst>(BB.getTerminator()))
        SawRet = true;
      for (const Instruction &I : BB) {
        if (isa<StoreInst>(I)) {
          HasWrite = true;
          break;
        }
        if (const auto *CB = dyn_cast<CallBase>(&I)) {
          if (mayWriteThroughCall(*CB)) {
            HasWrite = true;
            break;
          }
        }
      }
      if (HasWrite)
        break;
    }
    if (!HasWrite) {
      Summary.StoreEffectsExact = SawRet;
      return Finish(std::move(SummaryPtr));
    }
  }

  struct SummarySlotKey {
    int BaseArgNo = -1;
    AccessPath DestPath;
    int64_t ByteOffset = 0;

    bool operator==(const SummarySlotKey &Other) const {
      return BaseArgNo == Other.BaseArgNo && ByteOffset == Other.ByteOffset &&
             DestPath == Other.DestPath;
    }
  };

  struct SummarySlotKeyInfo {
    static SummarySlotKey getEmptyKey() {
      SummarySlotKey K;
      K.BaseArgNo = -2;
      return K;
    }
    static SummarySlotKey getTombstoneKey() {
      SummarySlotKey K;
      K.BaseArgNo = -3;
      return K;
    }
    static unsigned getHashValue(const SummarySlotKey &Key) {
      hash_code H = hash_combine(Key.BaseArgNo, Key.ByteOffset);
      for (FieldLabel F : Key.DestPath.Fields)
        H = hash_combine(H, F);
      return static_cast<unsigned>(H);
    }
    static bool isEqual(const SummarySlotKey &LHS, const SummarySlotKey &RHS) {
      return LHS == RHS;
    }
  };

  struct SummaryState {
    DenseMap<const Value *, SummaryRef> Env;
    DenseMap<SummarySlotKey, SummaryRef, SummarySlotKeyInfo> Stores;

    SummaryState() : Env(0), Stores(0) {}
  };

  DenseMap<const BasicBlock *, SummaryState> SummaryOut;
  bool StoreEffectsExact = true;

  auto statesEqual = [](const SummaryState &LHS, const SummaryState &RHS) {
    if (LHS.Env.size() != RHS.Env.size() || LHS.Stores.size() != RHS.Stores.size())
      return false;

    for (const auto &KV : LHS.Env) {
      auto It = RHS.Env.find(KV.first);
      if (It == RHS.Env.end() || !(KV.second == It->second))
        return false;
    }

    for (const auto &KV : LHS.Stores) {
      auto It = RHS.Stores.find(KV.first);
      if (It == RHS.Stores.end() || !(KV.second == It->second))
        return false;
    }

    return true;
  };

  auto intersectStates = [&](const SummaryState &LHS,
                             const SummaryState &RHS) -> SummaryState {
    SummaryState Result;

    if (!LHS.Env.empty() && !RHS.Env.empty()) {
      const auto &SmallEnv =
          LHS.Env.size() <= RHS.Env.size() ? LHS.Env : RHS.Env;
      const auto &LargeEnv =
          LHS.Env.size() <= RHS.Env.size() ? RHS.Env : LHS.Env;
      Result.Env.reserve(SmallEnv.size());
      for (const auto &KV : SmallEnv) {
        auto It = LargeEnv.find(KV.first);
        if (It != LargeEnv.end() && KV.second == It->second)
          Result.Env[KV.first] = KV.second;
      }
    }

    for (const auto &KV : LHS.Stores) {
      auto It = RHS.Stores.find(KV.first);
      if (It != RHS.Stores.end() && KV.second == It->second) {
        Result.Stores.try_emplace(KV.first, KV.second);
      } else {
        StoreEffectsExact = false;
      }
    }
    for (const auto &KV : RHS.Stores)
      if (LHS.Stores.find(KV.first) == LHS.Stores.end())
        StoreEffectsExact = false;

    return Result;
  };

  auto buildEntryState = [&]() -> SummaryState {
    SummaryState State;
    for (const Argument &Arg : Callee->args()) {
      if (!Arg.getType()->isPointerTy())
        continue;
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Arg;
      Ref.ArgNo = static_cast<int>(Arg.getArgNo());
      State.Env[&Arg] = Ref;
    }
    return State;
  };

  std::function<SummaryRef(const Value *, SummaryState &)> lookupSummaryValue;
  std::function<SummaryRef(const Value *, const SummaryState &)>
      lookupSummaryValueReadOnly;

  auto tryGetSummarySlot = [&](const Value *Ptr, SummaryState &State,
                               SummarySlotKey &Out) -> bool {
    if (!isPointerValue(Ptr))
      return false;

    unsigned AddrSpace = Ptr->getType()->getPointerAddressSpace();
    APInt Offset(DL.getPointerSizeInBits(AddrSpace), 0);
    const Value *Base =
        Ptr->stripAndAccumulateInBoundsConstantOffsets(DL, Offset);
    SummaryRef BaseRef = lookupSummaryValue(Base, State);
    if (BaseRef.K != SummaryRef::Kind::Arg &&
        BaseRef.K != SummaryRef::Kind::ArgPath)
      return false;

    Out.BaseArgNo = BaseRef.ArgNo;
    Out.DestPath = BaseRef.Path;
    Out.ByteOffset = Offset.getSExtValue();
    return true;
  };

  auto summaryArgMayReachSlot = [&](SummaryRef Ref,
                                    const SummarySlotKey &Slot) -> bool {
    if (Ref.K != SummaryRef::Kind::Arg && Ref.K != SummaryRef::Kind::ArgPath)
      return false;
    return Ref.ArgNo == Slot.BaseArgNo;
  };

  auto instantiateLocalSummaryRef =
      [&](const SummaryRef &Ref, const CallBase &CB,
          SummaryState &State) -> SummaryRef {
    switch (Ref.K) {
    case SummaryRef::Kind::Arg:
      if (Ref.ArgNo >= 0 && static_cast<unsigned>(Ref.ArgNo) < CB.arg_size())
        return lookupSummaryValue(
            CB.getArgOperand(static_cast<unsigned>(Ref.ArgNo)), State);
      return SummaryRef{};
    case SummaryRef::Kind::ArgPath:
      if (Ref.ArgNo < 0 || static_cast<unsigned>(Ref.ArgNo) >= CB.arg_size())
        return SummaryRef{};
      {
        SummaryRef Base = lookupSummaryValue(
            CB.getArgOperand(static_cast<unsigned>(Ref.ArgNo)), State);
        if (Base.K != SummaryRef::Kind::Arg &&
            Base.K != SummaryRef::Kind::ArgPath)
          return SummaryRef{};
        SummaryRef Result;
        Result.K = SummaryRef::Kind::ArgPath;
        Result.ArgNo = Base.ArgNo;
        Result.Path = Base.Path;
        Result.Path.Fields.append(Ref.Path.Fields.begin(), Ref.Path.Fields.end());
        return Result;
      }
    case SummaryRef::Kind::Null:
    case SummaryRef::Kind::Global:
    case SummaryRef::Kind::Fresh:
      return Ref;
    case SummaryRef::Kind::Unknown:
      return SummaryRef{};
    }

    return SummaryRef{};
  };

  auto applyLocalSummaryEffects =
      [&](const FunctionSummary &Nested, const CallBase &CB,
          SummaryState &State) {
    for (const StoreEffect &Effect : Nested.StrongStoreEffects) {
      if (!Effect.HasConstantOffset || Effect.BaseArgNo < 0 ||
          static_cast<unsigned>(Effect.BaseArgNo) >= CB.arg_size())
        continue;

      SummaryRef Base = lookupSummaryValue(
          CB.getArgOperand(static_cast<unsigned>(Effect.BaseArgNo)), State);
      if (Base.K != SummaryRef::Kind::Arg &&
          Base.K != SummaryRef::Kind::ArgPath)
        continue;

      SummarySlotKey Slot;
      Slot.BaseArgNo = Base.ArgNo;
      Slot.DestPath = Base.Path;
      Slot.DestPath.Fields.append(Effect.DestPath.Fields.begin(),
                                  Effect.DestPath.Fields.end());
      Slot.ByteOffset = Effect.ByteOffset;

      SummaryRef RHS = instantiateLocalSummaryRef(Effect.RHS, CB, State);
      if (RHS.K == SummaryRef::Kind::Unknown)
        continue;
      State.Stores[Slot] = RHS;
    }
  };

  auto killSummaryCallEffects = [&](const CallBase &CB, SummaryState &State) {
    if (CB.onlyReadsMemory() || CB.doesNotAccessMemory())
      return;

    if (!CB.onlyAccessesArgMemory()) {
      State.Stores.clear();
      StoreEffectsExact = false;
      return;
    }

    SmallVector<SummaryRef, 4> ArgRefs;
    bool ArgRefsBuilt = false;
    auto getArgRefs = [&]() -> const SmallVectorImpl<SummaryRef> & {
      if (!ArgRefsBuilt) {
        ArgRefsBuilt = true;
        for (const Value *Arg : CB.args()) {
          if (!isPointerValue(Arg))
            continue;
          ArgRefs.push_back(lookupSummaryValue(Arg, State));
        }
      }
      return ArgRefs;
    };

    for (auto It = State.Stores.begin(); It != State.Stores.end();) {
      auto Cur = It++;
      bool Reachable = false;
      for (const SummaryRef &ArgRef : getArgRefs()) {
        if (summaryArgMayReachSlot(ArgRef, Cur->first)) {
          Reachable = true;
          break;
        }
      }

      if (Reachable) {
        State.Stores.erase(Cur);
        StoreEffectsExact = false;
      }
    }
  };

  const SummaryState EmptySummaryState;

  auto evaluateSummaryPHI = [&](const PHINode &PN) -> SummaryRef {
    if (!PN.getType()->isPointerTy())
      return SummaryRef{};

    SummaryRef Common;
    bool Seen = false;
    for (unsigned I = 0, E = PN.getNumIncomingValues(); I < E; ++I) {
      const BasicBlock *Pred = PN.getIncomingBlock(I);
      const Value *InV = PN.getIncomingValue(I);

      auto PIt = SummaryOut.find(Pred);
      const SummaryState &PredState =
          PIt != SummaryOut.end() ? PIt->second : EmptySummaryState;
      SummaryRef Cur = lookupSummaryValueReadOnly(InV, PredState);
      if (Cur.K == SummaryRef::Kind::Unknown)
        return SummaryRef{};
      if (!Seen) {
        Common = Cur;
        Seen = true;
      } else if (!(Common == Cur)) {
        return SummaryRef{};
      }
    }
    return Common;
  };

  auto evaluateSummarySelect = [&](const SelectInst &SI,
                                   SummaryState &State) -> SummaryRef {
    if (!SI.getType()->isPointerTy())
      return SummaryRef{};

    if (const auto *Cond = dyn_cast<ConstantInt>(SI.getCondition()))
      return lookupSummaryValue(Cond->isOne() ? SI.getTrueValue()
                                              : SI.getFalseValue(),
                                State);

    SummaryRef T = lookupSummaryValue(SI.getTrueValue(), State);
    if (T.K == SummaryRef::Kind::Unknown)
      return SummaryRef{};
    SummaryRef FRef = lookupSummaryValue(SI.getFalseValue(), State);
    return T == FRef ? T : SummaryRef{};
  };

  auto evaluateSummaryGEP = [&](const GEPOperator &GEP,
                                const SummaryState &State,
                                bool ReadOnly) -> SummaryRef {
    SummaryRef Base = ReadOnly
                          ? lookupSummaryValueReadOnly(GEP.getPointerOperand(), State)
                          : lookupSummaryValue(GEP.getPointerOperand(),
                                               const_cast<SummaryState &>(State));
    if (Base.K == SummaryRef::Kind::Unknown)
      return SummaryRef{};

    if (GEP.hasAllZeroIndices())
      return Base;

    if (Base.K != SummaryRef::Kind::Arg && Base.K != SummaryRef::Kind::ArgPath)
      return SummaryRef{};

    AccessPath Suffix;
    if (!const_cast<EquivDB *>(this)->buildGEPPath(GEP, Suffix))
      return SummaryRef{};

    SummaryRef Result;
    Result.K = SummaryRef::Kind::ArgPath;
    Result.ArgNo = Base.ArgNo;
    Result.Path = Base.Path;
    Result.Path.Fields.append(Suffix.Fields.begin(), Suffix.Fields.end());
    return Result;
  };

  auto evaluateSummaryLoad = [&](const LoadInst &LI,
                                 SummaryState &State) -> SummaryRef {
    if (!LI.getType()->isPointerTy())
      return SummaryRef{};

    SummarySlotKey Slot;
    if (!tryGetSummarySlot(LI.getPointerOperand(), State, Slot))
      return SummaryRef{};

    auto It = State.Stores.find(Slot);
    if (It == State.Stores.end())
      return SummaryRef{};
    return It->second;
  };

  auto evaluateSummaryCall = [&](const CallBase &CB,
                                 SummaryState &State) -> SummaryRef {
    const FunctionSummary &Nested =
        summarizeFunction(CB.getCalledFunction(), &LocalMinDep);

    if (Nested.StoreEffectsExact) {
      applyLocalSummaryEffects(Nested, CB, State);
    } else if (mayWriteThroughCall(CB)) {
      killSummaryCallEffects(CB, State);
    }

    SummaryRef Ret = instantiateLocalSummaryRef(Nested.ReturnRef, CB, State);
    if (Ret.K == SummaryRef::Kind::Unknown &&
        (Nested.FreshReturn || isAllocationCall(&CB) ||
         CB.hasRetAttr(Attribute::NoAlias))) {
      Ret.K = SummaryRef::Kind::Fresh;
    }
    return Ret;
  };

  lookupSummaryValueReadOnly = [&](const Value *V,
                                   const SummaryState &State) -> SummaryRef {
    if (!isPointerValue(V))
      return SummaryRef{};

    auto It = State.Env.find(V);
    if (It != State.Env.end())
      return It->second;

    if (isa<ConstantPointerNull>(V)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Null;
      Ref.Fixed = V;
      return Ref;
    }

    if (isa<GlobalValue>(V)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Global;
      Ref.Fixed = V;
      return Ref;
    }

    const Value *Stripped = stripNoopCasts(V);
    if (Stripped != V)
      return lookupSummaryValueReadOnly(Stripped, State);

    if (const auto *GEP = dyn_cast<GEPOperator>(V))
      return evaluateSummaryGEP(*GEP, State, true);

    if (const auto *Op = dyn_cast<Operator>(V)) {
      if (Op->getOpcode() == Instruction::IntToPtr) {
        const Value *IntVal = stripNoopArithmetic(Op->getOperand(0));
        if (const auto *PTI = dyn_cast<Operator>(IntVal))
          if (PTI->getOpcode() == Instruction::PtrToInt)
            return lookupSummaryValueReadOnly(PTI->getOperand(0), State);
      }
    }

    if (const auto *Arg = dyn_cast<Argument>(V)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Arg;
      Ref.ArgNo = static_cast<int>(Arg->getArgNo());
      return Ref;
    }

    if (isa<AllocaInst>(V) ||
        (isa<CallBase>(V) &&
         (cast<CallBase>(V)->hasRetAttr(Attribute::NoAlias) ||
          isAllocationCall(V)))) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Fresh;
      return Ref;
    }

    return SummaryRef{};
  };

  lookupSummaryValue = [&](const Value *V, SummaryState &State) -> SummaryRef {
    if (!isPointerValue(V))
      return SummaryRef{};

    auto It = State.Env.find(V);
    if (It != State.Env.end())
      return It->second;

    if (isa<ConstantPointerNull>(V)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Null;
      Ref.Fixed = V;
      return Ref;
    }

    if (isa<GlobalValue>(V)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Global;
      Ref.Fixed = V;
      return Ref;
    }

    const Value *Stripped = stripNoopCasts(V);
    if (Stripped != V)
      return lookupSummaryValue(Stripped, State);

    if (const auto *GEP = dyn_cast<GEPOperator>(V))
      return evaluateSummaryGEP(*GEP, State, false);

    if (const auto *Op = dyn_cast<Operator>(V)) {
      if (Op->getOpcode() == Instruction::IntToPtr) {
        const Value *IntVal = stripNoopArithmetic(Op->getOperand(0));
        if (const auto *PTI = dyn_cast<Operator>(IntVal))
          if (PTI->getOpcode() == Instruction::PtrToInt)
            return lookupSummaryValue(PTI->getOperand(0), State);
      }
    }

    if (const auto *Arg = dyn_cast<Argument>(V)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Arg;
      Ref.ArgNo = static_cast<int>(Arg->getArgNo());
      State.Env[V] = Ref;
      return Ref;
    }

    if (isa<AllocaInst>(V) ||
        (isa<CallBase>(V) &&
         (cast<CallBase>(V)->hasRetAttr(Attribute::NoAlias) ||
          isAllocationCall(V)))) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Fresh;
      State.Env[V] = Ref;
      return Ref;
    }

    return SummaryRef{};
  };

  auto evaluateSummaryInstruction = [&](const Instruction &I,
                                        SummaryState &State) -> SummaryRef {
    if (!I.getType()->isPointerTy())
      return SummaryRef{};

    if (isa<BitCastInst>(I) || isa<AddrSpaceCastInst>(I) ||
        isa<IntrinsicInst>(I) || isa<FreezeInst>(I)) {
      const Value *Stripped = stripNoopCasts(&I);
      if (Stripped != &I)
        return lookupSummaryValue(Stripped, State);
      if (const auto *FI = dyn_cast<FreezeInst>(&I))
        return lookupSummaryValue(FI->getOperand(0), State);
    }

    if (isa<AllocaInst>(I)) {
      SummaryRef Ref;
      Ref.K = SummaryRef::Kind::Fresh;
      return Ref;
    }

    if (const auto *PN = dyn_cast<PHINode>(&I))
      return evaluateSummaryPHI(*PN);

    if (const auto *SI = dyn_cast<SelectInst>(&I))
      return evaluateSummarySelect(*SI, State);

    if (isa<GetElementPtrInst>(I))
      return evaluateSummaryGEP(*cast<GEPOperator>(&I), State, false);

    if (const auto *LI = dyn_cast<LoadInst>(&I))
      return evaluateSummaryLoad(*LI, State);

    if (const auto *CB = dyn_cast<CallBase>(&I))
      return evaluateSummaryCall(*CB, State);

    if (const auto *ITP = dyn_cast<IntToPtrInst>(&I)) {
      const Value *IntVal = stripNoopArithmetic(ITP->getOperand(0));
      if (const auto *PTI = dyn_cast<PtrToIntInst>(IntVal))
        return lookupSummaryValue(PTI->getOperand(0), State);
    }

    return SummaryRef{};
  };

  auto transferSummaryBlock = [&](const BasicBlock &BB,
                                  const SummaryState &Input) -> SummaryState {
    SummaryState State = Input;

    for (const Instruction &I : BB) {
      if (!isa<PHINode>(I))
        break;
      if (!I.getType()->isPointerTy())
        continue;
      SummaryRef Ref = evaluateSummaryPHI(cast<PHINode>(I));
      if (Ref.K == SummaryRef::Kind::Unknown)
        State.Env.erase(&I);
      else
        State.Env[&I] = Ref;
    }

    for (const Instruction &I : BB) {
      if (isa<PHINode>(I))
        continue;

      if (const auto *SI = dyn_cast<StoreInst>(&I)) {
        SummarySlotKey Slot;
        SummaryRef PtrRef = lookupSummaryValue(SI->getPointerOperand(), State);
        SummaryRef RHS = lookupSummaryValue(SI->getValueOperand(), State);
        if (tryGetSummarySlot(SI->getPointerOperand(), State, Slot) &&
            RHS.K != SummaryRef::Kind::Unknown) {
          State.Stores[Slot] = RHS;
        } else if (tryGetSummarySlot(SI->getPointerOperand(), State, Slot)) {
          State.Stores.erase(Slot);
          StoreEffectsExact = false;
        } else if (PtrRef.K == SummaryRef::Kind::Arg ||
                   PtrRef.K == SummaryRef::Kind::ArgPath ||
                   PtrRef.K == SummaryRef::Kind::Unknown) {
          StoreEffectsExact = false;
          State.Stores.clear();
        }
        continue;
      }

      if (const auto *CB = dyn_cast<CallBase>(&I)) {
        SummaryRef Ret = evaluateSummaryCall(*CB, State);
        if (I.getType()->isPointerTy()) {
          if (Ret.K == SummaryRef::Kind::Unknown)
            State.Env.erase(&I);
          else
            State.Env[&I] = Ret;
        }
        continue;
      }

      if (!I.getType()->isPointerTy())
        continue;

      SummaryRef Ref = evaluateSummaryInstruction(I, State);
      if (Ref.K == SummaryRef::Kind::Unknown)
        State.Env.erase(&I);
      else
        State.Env[&I] = Ref;
    }

    return State;
  };

  auto summaryOutOf = [&](const BasicBlock *B) -> const SummaryState & {
    auto It = SummaryOut.find(B);
    return It == SummaryOut.end() ? EmptySummaryState : It->second;
  };

  if (Callee->size() == 1) {
    const BasicBlock &EntryBB = Callee->getEntryBlock();
    SummaryOut[&EntryBB] = transferSummaryBlock(EntryBB, buildEntryState());
  } else {
    DenseMap<const BasicBlock *, unsigned> BBToIdx;
    std::vector<const BasicBlock *> Blocks;
    Blocks.reserve(Callee->size());
    ReversePostOrderTraversal<const Function *> RPOT(Callee);
    for (const BasicBlock *BB : RPOT) {
      BBToIdx[BB] = static_cast<unsigned>(Blocks.size());
      Blocks.push_back(BB);
    }
    if (Blocks.size() < Callee->size()) {
      for (const BasicBlock &BB : *Callee) {
        if (BBToIdx.try_emplace(&BB, static_cast<unsigned>(Blocks.size()))
                .second) {
          Blocks.push_back(&BB);
        }
      }
    }

    std::vector<char> InWorklist(Blocks.size(), 1);
    std::deque<unsigned> Worklist;
    for (unsigned I = 0; I < Blocks.size(); ++I)
      Worklist.push_back(I);

    while (!Worklist.empty()) {
      unsigned Idx = Worklist.front();
      Worklist.pop_front();
      InWorklist[Idx] = 0;
      const BasicBlock *BB = Blocks[Idx];

      SummaryState InState;
      if (BB == &Callee->getEntryBlock()) {
        InState = buildEntryState();
      } else {
        auto PI = pred_begin(BB);
        auto PE = pred_end(BB);
        if (PI != PE) {
          InState = summaryOutOf(*PI++);
          for (; PI != PE; ++PI)
            InState = intersectStates(InState, summaryOutOf(*PI));
        }
      }

      SummaryState OutState = transferSummaryBlock(*BB, InState);
      auto OutIt = SummaryOut.find(BB);
      const SummaryState &PrevOut =
          OutIt == SummaryOut.end() ? EmptySummaryState : OutIt->second;
      if (!statesEqual(PrevOut, OutState)) {
        if (OutIt != SummaryOut.end())
          OutIt->second = std::move(OutState);
        else
          SummaryOut.try_emplace(BB, std::move(OutState));
        for (const BasicBlock *Succ : successors(BB)) {
          unsigned SuccIdx = BBToIdx[Succ];
          if (!InWorklist[SuccIdx]) {
            InWorklist[SuccIdx] = 1;
            Worklist.push_back(SuccIdx);
          }
        }
      }
    }
  }

  bool SawReturn = false;
  SummaryRef CommonReturn;
  bool SeenReturnRef = false;
  SummaryState ExitStores;
  bool HaveExitStores = false;

  for (const BasicBlock &BB : *Callee) {
    const auto *RI = dyn_cast<ReturnInst>(BB.getTerminator());
    if (!RI)
      continue;

    SawReturn = true;
    auto OutIt = SummaryOut.find(&BB);
    const SummaryState &State =
        OutIt != SummaryOut.end() ? OutIt->second : EmptySummaryState;
    SummaryRef Cur =
        lookupSummaryValueReadOnly(RI->getReturnValue(), State);
    if (!SeenReturnRef) {
      CommonReturn = Cur;
      SeenReturnRef = true;
    } else if (!(CommonReturn == Cur)) {
      CommonReturn = SummaryRef{};
    }

    if (!HaveExitStores) {
      ExitStores = State;
      HaveExitStores = true;
    } else {
      ExitStores = intersectStates(ExitStores, State);
    }
  }

  if (SawReturn)
    Summary.ReturnRef = CommonReturn;
  Summary.FreshReturn = Summary.ReturnRef.K == SummaryRef::Kind::Fresh;
  Summary.StoreEffectsExact = StoreEffectsExact && HaveExitStores;

  if (Summary.StoreEffectsExact) {
    Summary.StrongStoreEffects.reserve(ExitStores.Stores.size());
    for (const auto &KV : ExitStores.Stores) {
      StoreEffect Effect;
      Effect.BaseArgNo = KV.first.BaseArgNo;
      Effect.DestPath = KV.first.DestPath;
      Effect.ByteOffset = KV.first.ByteOffset;
      Effect.HasConstantOffset = true;
      Effect.RHS = KV.second;
      Summary.StrongStoreEffects.push_back(std::move(Effect));
    }
  }

  return Finish(std::move(SummaryPtr));
}

EquivDB::PointerRef EquivDB::instantiateSummaryRef(const SummaryRef &Ref,
                                                   const CallBase &CB,
                                                   MustAliasState &State) {
  switch (Ref.K) {
  case SummaryRef::Kind::Arg:
    if (Ref.ArgNo >= 0 && static_cast<unsigned>(Ref.ArgNo) < CB.arg_size())
      return lookupValueRef(CB.getArgOperand(static_cast<unsigned>(Ref.ArgNo)),
                            State);
    return PointerRef{};
  case SummaryRef::Kind::ArgPath:
    if (Ref.ArgNo >= 0 && static_cast<unsigned>(Ref.ArgNo) < CB.arg_size()) {
      PointerRef Base =
          lookupValueRef(CB.getArgOperand(static_cast<unsigned>(Ref.ArgNo)),
                         State);
      if (Base.valid())
        return makeAccessPathRef(Base, Ref.Path);
    }
    return PointerRef{};
  case SummaryRef::Kind::Null:
  case SummaryRef::Kind::Global:
    return makeRootRef(RefKind::Fixed, Ref.Fixed);
  case SummaryRef::Kind::Fresh:
    return makeRootRef(RefKind::Fresh, &CB);
  case SummaryRef::Kind::Unknown:
    return PointerRef{};
  }

  return PointerRef{};
}

void EquivDB::applySummaryEffects(const FunctionSummary &Summary,
                                  const CallBase &CB, MustAliasState &State) {
  for (const StoreEffect &Effect : Summary.StrongStoreEffects) {
    if (!Effect.HasConstantOffset || Effect.BaseArgNo < 0 ||
        static_cast<unsigned>(Effect.BaseArgNo) >= CB.arg_size())
      continue;

    SlotId BaseSlot;
    if (!tryGetSingletonSlot(CB.getArgOperand(static_cast<unsigned>(Effect.BaseArgNo)),
                             BaseSlot))
      continue;

    PointerRef RHS = instantiateSummaryRef(Effect.RHS, CB, State);
    if (!RHS.valid())
      continue;

    SlotId Dest = BaseSlot;
    Dest.ByteOffset += Effect.ByteOffset;
    State.MustStore[Dest] = RHS;
  }
}

bool EquivDB::slotReachableFromRefs(
    const SlotId &Slot, const SmallVectorImpl<PointerRef> &ArgRefs) {
  PointerRef SlotRoot = makeRootRef(classifyRootKind(Slot.Object), Slot.Object);
  if (!SlotRoot.valid())
    return true;
  const Value *SlotBase = VarTable[SlotRoot.Var].Base;

  for (const PointerRef &ArgRef : ArgRefs)
    if (ArgRef.Var == SlotRoot.Var || VarTable[ArgRef.Var].Base == SlotBase)
      return true;

  return false;
}

bool EquivDB::isNonEscapingLocalAlloca(const Value *Obj) const {
  auto It = NonEscapingAllocas.find(Obj);
  if (It != NonEscapingAllocas.end())
    return It->second;

  const auto *AI = dyn_cast<AllocaInst>(Obj);
  if (!AI)
    return false;

  SmallVector<const Value *, 8> WorkList;
  SmallPtrSet<const Value *, 16> Seen;
  WorkList.push_back(AI);
  bool Escapes = false;

  while (!WorkList.empty() && !Escapes) {
    const Value *Cur = WorkList.pop_back_val();
    if (!Seen.insert(Cur).second)
      continue;

    for (const User *U : Cur->users()) {
      if (isa<LoadInst>(U))
        continue;

      if (const auto *SI = dyn_cast<StoreInst>(U)) {
        if (SI->getValueOperand() == Cur)
          Escapes = true;
        continue;
      }

      if (isa<GetElementPtrInst>(U) || isa<BitCastInst>(U) ||
          isa<PHINode>(U) || isa<SelectInst>(U) || isa<FreezeInst>(U) ||
          isa<AddrSpaceCastInst>(U)) {
        WorkList.push_back(U);
        continue;
      }

      if (const auto *II = dyn_cast<IntrinsicInst>(U)) {
        switch (II->getIntrinsicID()) {
        case Intrinsic::launder_invariant_group:
        case Intrinsic::strip_invariant_group:
          WorkList.push_back(U);
          continue;
        default:
          Escapes = true;
          continue;
        }
      }

      Escapes = true;
    }
  }

  NonEscapingAllocas[Obj] = !Escapes;
  return !Escapes;
}

void EquivDB::killUnknownCallEffects(const CallBase &CB, MustAliasState &State) {
  if (CB.onlyReadsMemory() || CB.doesNotAccessMemory())
    return;

  if (State.MustStore.empty())
    return;

  SmallVector<PointerRef, 4> ArgRefs;
  bool ArgRefsBuilt = false;
  auto getArgRefs = [&]() -> const SmallVectorImpl<PointerRef> & {
    if (!ArgRefsBuilt) {
      ArgRefsBuilt = true;
      for (const Value *Arg : CB.args()) {
        if (!isPointerValue(Arg))
          continue;
        PointerRef ArgRef = lookupValueRef(Arg, State);
        if (ArgRef.valid())
          ArgRefs.push_back(ArgRef);
      }
    }
    return ArgRefs;
  };

  const bool ArgMemOnly = CB.onlyAccessesArgMemory();
  for (auto It = State.MustStore.begin(); It != State.MustStore.end();) {
    auto Cur = It++;
    const SlotId &Slot = Cur->first;
    bool Preserve = false;

    if (ArgMemOnly) {
      Preserve = !slotReachableFromRefs(Slot, getArgRefs());
    } else {
      Preserve = isa<AllocaInst>(Slot.Object) &&
                 isNonEscapingLocalAlloca(Slot.Object) &&
                 !slotReachableFromRefs(Slot, getArgRefs());
    }

    if (!Preserve)
      State.MustStore.erase(Cur);
  }
}

EquivDB::PointerRef EquivDB::evaluateCall(const CallBase &CB,
                                          MustAliasState &State) {
  const FunctionSummary &Summary = summarizeFunction(CB.getCalledFunction());

  if (Summary.StoreEffectsExact) {
    applySummaryEffects(Summary, CB, State);
  } else {
    killUnknownCallEffects(CB, State);
  }

  PointerRef Ret = instantiateSummaryRef(Summary.ReturnRef, CB, State);
  if (!Ret.valid() &&
      (Summary.FreshReturn || isAllocationCall(&CB) ||
       CB.hasRetAttr(Attribute::NoAlias))) {
    Ret = makeRootRef(RefKind::Fresh, &CB);
  }

  return Ret;
}

EquivDB::PointerRef EquivDB::evaluateInstruction(const Instruction &I,
                                                 MustAliasState &State) {
  if (!I.getType()->isPointerTy())
    return PointerRef{};

  if (isa<BitCastInst>(I) || isa<AddrSpaceCastInst>(I) ||
      isa<IntrinsicInst>(I) || isa<FreezeInst>(I)) {
    const Value *Stripped = stripNoopCasts(&I);
    if (Stripped != &I)
      return lookupValueRef(Stripped, State);
    if (const auto *FI = dyn_cast<FreezeInst>(&I))
      return lookupValueRef(FI->getOperand(0), State);
  }

  if (isa<AllocaInst>(I))
    return makeRootRef(RefKind::Fresh, &I);

  if (const auto *PN = dyn_cast<PHINode>(&I))
    return evaluatePHI(*PN);

  if (const auto *SI = dyn_cast<SelectInst>(&I))
    return evaluateSelect(*SI, State);

  if (isa<GetElementPtrInst>(I))
    return evaluateGEP(*cast<GEPOperator>(&I), State);

  if (const auto *LI = dyn_cast<LoadInst>(&I))
    return evaluateLoad(*LI, State);

  if (const auto *CB = dyn_cast<CallBase>(&I))
    return evaluateCall(*CB, State);

  if (const auto *ITP = dyn_cast<IntToPtrInst>(&I)) {
    const Value *IntVal = stripNoopArithmetic(ITP->getOperand(0));
    if (const auto *PTI = dyn_cast<PtrToIntInst>(IntVal))
      return lookupValueRef(PTI->getOperand(0), State);
  }

  return PointerRef{};
}

EquivDB::MustAliasState EquivDB::transferBlock(const BasicBlock &BB,
                                               const MustAliasState &Input) {
  MustAliasState State = Input;

  for (const Instruction &I : BB) {
    if (!isa<PHINode>(I))
      break;
    if (I.getType()->isPointerTy()) {
      PointerRef Ref = evaluatePHI(cast<PHINode>(I));
      if (Ref.valid())
        State.ExprEnv[&I] = Ref;
      else
        State.ExprEnv.erase(&I);
    }
  }

  for (const Instruction &I : BB) {
    if (isa<PHINode>(I))
      continue;

    if (const auto *SI = dyn_cast<StoreInst>(&I)) {
      SlotId Slot;
      if (tryGetSingletonSlot(SI->getPointerOperand(), Slot)) {
        PointerRef Val = lookupValueRef(SI->getValueOperand(), State);
        if (Val.valid())
          State.MustStore[Slot] = Val;
        else
          State.MustStore.erase(Slot);
      }
      continue;
    }

    if (const auto *CB = dyn_cast<CallBase>(&I)) {
      PointerRef Ret = evaluateCall(*CB, State);
      if (I.getType()->isPointerTy()) {
        if (Ret.valid())
          State.ExprEnv[&I] = Ret;
        else
          State.ExprEnv.erase(&I);
      }
      continue;
    }

    if (!I.getType()->isPointerTy())
      continue;

    PointerRef Ref = evaluateInstruction(I, State);
    if (Ref.valid())
      State.ExprEnv[&I] = Ref;
    else
      State.ExprEnv.erase(&I);
  }

  return State;
}

void EquivDB::runDataflow() {
  if (F.size() == 1) {
    const BasicBlock &EntryBB = F.getEntryBlock();
    OutStates[&EntryBB] = transferBlock(EntryBB, buildEntryState());
    return;
  }

  DenseMap<const BasicBlock *, unsigned> BBToIdx;
  std::vector<const BasicBlock *> Blocks;
  Blocks.reserve(F.size());
  ReversePostOrderTraversal<const Function *> RPOT(&F);
  for (const BasicBlock *BB : RPOT) {
    BBToIdx[BB] = static_cast<unsigned>(Blocks.size());
    Blocks.push_back(BB);
  }
  if (Blocks.size() < F.size()) {
    for (const BasicBlock &BB : F) {
      if (BBToIdx.try_emplace(&BB, static_cast<unsigned>(Blocks.size()))
              .second) {
        Blocks.push_back(&BB);
      }
    }
  }

  static const MustAliasState EmptyState;
  std::vector<char> InWorklist(Blocks.size(), 1);
  std::deque<unsigned> Worklist;
  for (unsigned I = 0; I < Blocks.size(); ++I)
    Worklist.push_back(I);

  while (!Worklist.empty()) {
    unsigned Idx = Worklist.front();
    Worklist.pop_front();
    InWorklist[Idx] = 0;
    const BasicBlock *BB = Blocks[Idx];

    MustAliasState In = buildInState(*BB);
    MustAliasState Out = transferBlock(*BB, In);

    auto OutIt = OutStates.find(BB);
    const MustAliasState &PrevOut =
        OutIt == OutStates.end() ? EmptyState : OutIt->second;
    if (!stateEquivalent(PrevOut, Out)) {
      if (OutIt != OutStates.end())
        OutIt->second = std::move(Out);
      else
        OutStates.try_emplace(BB, std::move(Out));
      for (const BasicBlock *Succ : successors(BB)) {
        unsigned SuccIdx = BBToIdx[Succ];
        if (!InWorklist[SuccIdx]) {
          InWorklist[SuccIdx] = 1;
          Worklist.push_back(SuccIdx);
        }
      }
    }
  }
}

void EquivDB::finalizeQueryState() {
  QueryState = MustAliasState();

  for (Argument &Arg : F.args()) {
    if (Arg.getType()->isPointerTy())
      QueryState.ExprEnv[&Arg] = makeRootRef(RefKind::Value, &Arg);
  }

  for (const BasicBlock &BB : F) {
    auto OutIt = OutStates.find(&BB);
    if (OutIt == OutStates.end())
      continue;
    const MustAliasState &State = OutIt->second;
    for (const auto &KV : State.ExprEnv) {
      if (isPointerValue(KV.first))
        QueryState.ExprEnv[KV.first] = KV.second;
    }
  }

  OutStates.clear();
}

EquivDB::PointerRef EquivDB::lookupQueryRef(const Value *V) const {
  auto It = QueryState.ExprEnv.find(V);
  if (It != QueryState.ExprEnv.end())
    return It->second;

  return const_cast<EquivDB *>(this)->lookupValueRef(V, QueryState);
}

bool EquivDB::mustAlias(const Value *A, const Value *B) const {
  if (!isPointerValue(A) || !isPointerValue(B))
    return false;

  PointerRef RefA = lookupQueryRef(A);
  if (!RefA.valid())
    return false;
  PointerRef RefB = lookupQueryRef(B);
  return RefB.valid() && RefA == RefB;
}

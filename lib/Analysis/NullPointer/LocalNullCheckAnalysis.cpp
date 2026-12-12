/*
 *  Canary features a fast unification-based alias analysis for C programs
 *  Copyright (C) 2021 Qingkai Shi <qingkaishi@gmail.com>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU Affero General Public License as published
 *  by the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Affero General Public License for more details.
 *
 *  You should have received a copy of the GNU Affero General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "Analysis/NullPointer/LocalNullCheckAnalysis.h"

#include "Analysis/NullPointer/API.h"

#include <deque>

#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Type.h>

namespace {

bool allIncomingEdgesUnreachable(Function *F, Instruction *Inst,
                                 const std::set<Edge> &UnreachableEdges) {
  if (Inst != &Inst->getParent()->front()) {
    return UnreachableEdges.count({Inst->getPrevNode(), 0});
  }

  if (Inst->getParent() == &F->getEntryBlock()) {
    return false;
  }

  bool AllPredUnreachable = true;
  for (auto PIt = pred_begin(Inst->getParent()), PE = pred_end(Inst->getParent());
       PIt != PE; ++PIt) {
    auto *PredTerm = (*PIt)->getTerminator();
    for (unsigned J = 0; J < PredTerm->getNumSuccessors(); ++J) {
      if (PredTerm->getSuccessor(J) != Inst->getParent())
        continue;
      if (!UnreachableEdges.count({PredTerm, J})) {
        AllPredUnreachable = false;
        break;
      }
    }
    if (!AllPredUnreachable)
      break;
  }
  return AllPredUnreachable;
}

} // namespace

namespace lotus {
namespace nullpointer {
namespace testing {

bool allIncomingEdgesUnreachableForTesting(Function *F, Instruction *Inst,
                                           const std::set<Edge> &Unreachable) {
  return ::allIncomingEdgesUnreachable(F, Inst, Unreachable);
}

} // namespace testing
} // namespace nullpointer
} // namespace lotus

LocalNullCheckAnalysis::LocalNullCheckAnalysis(NullFlowAnalysis *NFA,
                                               Function *F)
    : F(F), NEA(F), NFA(NFA), DT(*F) {
  // init nca
  for (unsigned K = 0; K < F->arg_size(); ++K) {
    auto *Arg = F->getArg(K);
    if (!Arg->getType()->isPointerTy())
      continue;
    auto *ArgX = NEA.get(Arg);
    if (NFA->notNull(Arg) || NFA->notNull(ArgX))
      continue;
    unsigned ID = PtrIDMap.size();
    PtrIDMap[ArgX] = ID;
  }
  for (auto &I : instructions(*F)) {
    for (unsigned K = 0; K < I.getNumOperands(); ++K) {
      auto *Op = I.getOperand(K);
      if (!Op->getType()->isPointerTy())
        continue;
      auto *OpX = NEA.get(Op);
      if (NFA->notNull(OpX) || NFA->notNull(Op))
        continue;
      auto It = PtrIDMap.find(OpX);
      if (It != PtrIDMap.end())
        continue;
      unsigned ID = PtrIDMap.size();
      PtrIDMap[NEA.get(OpX)] = ID;
    }
  }

  for (auto &B : *F)
    for (auto &I : B)
      InstNonNullMap[&I] = 0;

  label();
}

LocalNullCheckAnalysis::~LocalNullCheckAnalysis() = default;

bool LocalNullCheckAnalysis::mayNull(Value *Ptr, Instruction *Inst) {
  // not used as a ptr
  if (!Ptr->getType()->isPointerTy())
    return false;

  // must be nonnull
  if (NFA->notNull(Ptr) || NFA->notNull(NEA.get(Ptr)))
    return false;

  // ptrs in unreachable blocks are considered nonnull
  if (allIncomingEdgesUnreachable(F, Inst, UnreachableEdges))
    return false;

  // check nca results
  bool IsOperand = false;
  unsigned K = 0;
  for (; K < Inst->getNumOperands(); ++K) {
    if (Ptr == Inst->getOperand(K)) {
      IsOperand = true;
      break;
    }
  }
  assert(IsOperand && "Ptr must be an operand of Inst!");
  if (K >= 32)
    return true; // more than 32 operands in this weird instruction
  auto It = InstNonNullMap.find(Inst);
  assert(It != InstNonNullMap.end());
  return !(It->second & (1 << K));
}

void LocalNullCheckAnalysis::run() {
  if (!PtrIDMap.empty()) {
    // 1. init dense edge-indexed dataflow facts
    init();

    // 2. fixed-point algorithm for null check analysis
    nca();

    // 3. tag possible null pointers at each instruction
    tag();
  }

  // 4. label unreachable edges
  label();
}

void LocalNullCheckAnalysis::releaseTemporaryState() {
  std::vector<BitVector>().swap(DataflowFacts);
  std::vector<Edge>().swap(IDToEdge);
  EdgeToID.clear();
  PtrIDMap.clear();
  DT.reset();
}

void LocalNullCheckAnalysis::init() {
  if (IDToEdge.empty()) {
    // Index 0 is the synthetic entry edge {nullptr, 0}.
    IDToEdge.emplace_back(nullptr, 0);
    EdgeToID[{nullptr, 0}] = 0;
    for (auto &I : instructions(*F)) {
      if (I.isTerminator()) {
        for (unsigned K = 0; K < I.getNumSuccessors(); ++K) {
          unsigned Id = static_cast<unsigned>(IDToEdge.size());
          IDToEdge.emplace_back(&I, K);
          EdgeToID[{&I, K}] = Id;
        }
      } else {
        unsigned Id = static_cast<unsigned>(IDToEdge.size());
        IDToEdge.emplace_back(&I, 0);
        EdgeToID[{&I, 0}] = Id;
      }
    }
  }
  const unsigned NumPtrs = static_cast<unsigned>(PtrIDMap.size());
  DataflowFacts.assign(IDToEdge.size(), BitVector(NumPtrs, false));
}

void LocalNullCheckAnalysis::tag() {
  BitVector ResultOfMerging;
  SmallVector<unsigned, 4> IncomingEdges;
  for (auto &I : instructions(*F)) {
    auto &B = *I.getParent();
    IncomingEdges.clear();
    if (&I == &*B.begin()) {
      for (auto PIt = pred_begin(&B), PE = pred_end(&B); PIt != PE; ++PIt) {
        auto *Term = (*PIt)->getTerminator();
        for (unsigned K = 0; K < Term->getNumSuccessors(); ++K) {
          if (Term->getSuccessor(K) == I.getParent()) {
            IncomingEdges.push_back(EdgeToID.lookup({Term, K}));
          }
        }
      }
    } else {
      IncomingEdges.push_back(EdgeToID.lookup({I.getPrevNode(), 0}));
    }
    const BitVector *NonNulls;
    if (IncomingEdges.empty()) {
      NonNulls = &DataflowFacts[0];
    } else if (IncomingEdges.size() == 1) {
      NonNulls = &DataflowFacts[IncomingEdges[0]];
    } else {
      merge(IncomingEdges, ResultOfMerging);
      NonNulls = &ResultOfMerging;
    }
    auto &Orig = InstNonNullMap[&I];
    for (unsigned K = 0; K < I.getNumOperands(); ++K) {
      auto *OpK = I.getOperand(K);
      auto It = PtrIDMap.find(NEA.get(OpK));
      if (It == PtrIDMap.end())
        continue;
      auto OpKMustNonNull = NonNulls->test(It->second);
      if (OpKMustNonNull) {
        if (K < 32)
          Orig = Orig | (1 << K);
        if (isa<ReturnInst>(&I)) {
          NFA->add(F, OpK);
        } else if (auto *CI = dyn_cast<CallInst>(&I)) {
          if (K < CI->arg_size())
            NFA->add(F, CI, K);
        } else {
          // ... omit others
        }
      }
    }
  }
}

void LocalNullCheckAnalysis::merge(llvm::ArrayRef<unsigned> IncomingEdgeIDs,
                                   BitVector &Result) {
  Result = DataflowFacts[IncomingEdgeIDs[0]];
  for (size_t I = 1; I < IncomingEdgeIDs.size(); ++I) {
    Result &= DataflowFacts[IncomingEdgeIDs[I]];
  }
}

void LocalNullCheckAnalysis::transfer(Edge E, const BitVector &In,
                                      BitVector &Out) {
  // assume In, evaluate E's fact as Out
  Out = In;

  auto Set = [this, &Out](Value *Ptr) {
    size_t PtrID = UINT64_MAX;
    Ptr = NEA.get(Ptr);
    auto It = PtrIDMap.find(Ptr);
    if (It != PtrIDMap.end())
      PtrID = It->second;
    if (PtrID < Out.size())
      Out.set(PtrID);
  };

  auto Count = [this, &In](Value *Ptr) -> bool {
    size_t PtrID = UINT64_MAX;
    Ptr = NEA.get(Ptr);
    auto It = PtrIDMap.find(Ptr);
    if (It != PtrIDMap.end())
      PtrID = It->second;
    if (PtrID < In.size())
      return In.test(PtrID);
    else
      return true;
  };

  // analyze each instruction type
  auto *Inst = E.first;
  auto BrNo = E.second;
  switch (Inst->getOpcode()) {
  case Instruction::Load:
  case Instruction::Store:
  case Instruction::GetElementPtr:
    Set(getPointerOperand(Inst));
    break;
  case Instruction::Alloca:
    Set(Inst);
    break;
  case Instruction::AddrSpaceCast:
  case Instruction::BitCast:
    if (Count(Inst->getOperand(0)))
      Set(Inst);
    break;
  case Instruction::PHI:
  case Instruction::Select:
    if (Inst->getType()->isPointerTy()) {
      bool AllNonNull = true;
      for (unsigned K = 0; K < Inst->getNumOperands(); ++K) {
        auto *Op = Inst->getOperand(K);
        if (!Op->getType()->isPointerTy())
          continue;
        if (!Count(Op)) {
          AllNonNull = false;
          break;
        }
      }
      if (AllNonNull)
        Set(Inst);
    }
    break;
  case Instruction::Call: {
    auto *CI = (CallInst *)Inst;
    if (auto *Callee = CI->getCalledFunction()) {
      if (Callee->isIntrinsic() &&
          Callee->getIntrinsicID() >= Intrinsic::memcpy &&
          Callee->getIntrinsicID() <=
              Intrinsic::memset_element_unordered_atomic) {
        for (unsigned K = 0; K < CI->arg_size(); ++K) {
          auto *Op = CI->getArgOperand(K);
          if (!Op->getType()->isPointerTy())
            continue;
          Set(Op);
        }
      } else if (lotus::nullpointer::testing::
                     isContextInsensitiveGuaranteedNonNullValueForTesting(CI))
        Set(Inst);
    } else {
      Set(CI->getCalledOperand());
    }
  } break;
  case Instruction::Br: {
    auto *BrInst = (BranchInst *)Inst;
    if (!BrInst->isConditional())
      break;
    auto *CmpInst = dyn_cast<ICmpInst>(BrInst->getCondition());
    if (!CmpInst)
      break;

    auto *Op0 = CmpInst->getOperand(0);
    auto *Op1 = CmpInst->getOperand(1);
    if (CmpInst->getPredicate() == CmpInst::ICMP_EQ && BrNo == 1 ||
        CmpInst->getPredicate() == CmpInst::ICMP_NE && BrNo == 0) {
      if (isa<ConstantPointerNull>(Op0))
        Set(Op1);
      else if (isa<ConstantPointerNull>(Op1))
        Set(Op0);
    }
  } break;
  default:
    break;
  }
}

void LocalNullCheckAnalysis::nca() {
  const unsigned NumEdges = static_cast<unsigned>(IDToEdge.size());
  if (NumEdges <= 1)
    return;

  BitVector UnreachableBits(NumEdges, false);
  for (const auto &UE : UnreachableEdges) {
    auto It = EdgeToID.find(UE);
    if (It != EdgeToID.end())
      UnreachableBits.set(It->second);
  }

  // Precompute incoming edge IDs for basic-block entry instructions.
  llvm::DenseMap<BasicBlock *, SmallVector<unsigned, 4>> BlockIncomingEdges;
  BlockIncomingEdges.reserve(F->size());
  for (auto &B : *F) {
    auto &In = BlockIncomingEdges[&B];
    for (auto *Pred : predecessors(&B)) {
      auto *Term = Pred->getTerminator();
      for (unsigned K = 0; K < Term->getNumSuccessors(); ++K) {
        if (Term->getSuccessor(K) == &B) {
          In.push_back(EdgeToID.lookup({Term, K}));
        }
      }
    }
  }

  std::deque<unsigned> WorkList;
  BitVector InWorkList(NumEdges, false);
  for (unsigned Id = 1; Id < NumEdges; ++Id) {
    if (!UnreachableBits.test(Id)) {
      WorkList.push_back(Id);
      InWorkList.set(Id);
    }
  }

  BitVector ResultOfMerging;
  BitVector ResultOfTransfer;
  while (!WorkList.empty()) {
    const unsigned EdgeId = WorkList.front();
    WorkList.pop_front();
    InWorkList.reset(EdgeId);

    const Edge E = IDToEdge[EdgeId];
    auto *EdgeInst = E.first;
    auto &EdgeFact = DataflowFacts[EdgeId];

    // 1. merge
    const BitVector *NonNulls = nullptr;
    if (EdgeInst == &(EdgeInst->getParent()->front())) {
      const auto &Incoming = BlockIncomingEdges[EdgeInst->getParent()];
      if (Incoming.empty()) {
        NonNulls = &DataflowFacts[0];
      } else if (Incoming.size() == 1) {
        NonNulls = &DataflowFacts[Incoming[0]];
      } else {
        merge(Incoming, ResultOfMerging);
        NonNulls = &ResultOfMerging;
      }
    } else {
      NonNulls = &DataflowFacts[EdgeId - 1];
    }

    // 2. transfer
    transfer(E, *NonNulls, ResultOfTransfer);

    // 3. enqueue changed successors with deduplication
    if (ResultOfTransfer != EdgeFact) {
      EdgeFact.swap(ResultOfTransfer);
      auto *NextInst = EdgeInst->isTerminator()
                           ? &EdgeInst->getSuccessor(E.second)->front()
                           : EdgeInst->getNextNode();
      if (NextInst->isTerminator()) {
        for (unsigned K = 0; K < NextInst->getNumSuccessors(); ++K) {
          const unsigned NextId = EdgeToID.lookup({NextInst, K});
          if (!UnreachableBits.test(NextId) && !InWorkList.test(NextId)) {
            InWorkList.set(NextId);
            WorkList.push_back(NextId);
          }
        }
      } else {
        const unsigned NextId = EdgeToID.lookup({NextInst, 0});
        if (!UnreachableBits.test(NextId) && !InWorkList.test(NextId)) {
          InWorkList.set(NextId);
          WorkList.push_back(NextId);
        }
      }
    }
  }
}

void LocalNullCheckAnalysis::label() {
  for (auto &I : instructions(*F)) {
    auto *Br = dyn_cast<BranchInst>(&I);
    if (!Br || !Br->isConditional())
      continue;

    auto *ICmp = dyn_cast<ICmpInst>(Br->getCondition());
    if (!ICmp)
      continue;
    auto Predicate = ICmp->getPredicate();
    if (Predicate != CmpInst::ICMP_EQ && Predicate != CmpInst::ICMP_NE)
      continue;
    auto *Op0 = ICmp->getOperand(0);
    auto *Op1 = ICmp->getOperand(1);

    if (Predicate == CmpInst::ICMP_EQ) {
      if (isa<ConstantPointerNull>(Op0)) {
        // null == op1
        if (!mayNull(Op1, ICmp))
          label({Br, 0});
      } else if (isa<ConstantPointerNull>(Op1)) {
        // op0 == null
        if (!mayNull(Op0, ICmp))
          label({Br, 0});
      }
    } else {
      if (isa<ConstantPointerNull>(Op0)) {
        if (!mayNull(Op1, ICmp))
          label({Br, 1});
      } else if (isa<ConstantPointerNull>(Op1)) {
        if (!mayNull(Op0, ICmp))
          label({Br, 1});
      }
    }
  }
}

void LocalNullCheckAnalysis::label(Edge E) {
  // have been labeled before, skip
  if (UnreachableEdges.count(E))
    return;
  UnreachableEdges.insert(E);

  assert(E.first->isTerminator());
  auto *Start = E.first->getParent();
  auto *End = E.first->getSuccessor(E.second);

  std::set<BasicBlock *> UnreachableBlocks;
  SmallVector<BasicBlock *, 10> Candidates;
  DT.getDescendants(End, Candidates);
  for (auto *B : Candidates) {
    if (!DT.dominates({Start, End}, B))
      continue;
    UnreachableBlocks.insert(B);
  }

  for (auto *B : UnreachableBlocks) {
    for (auto &I : *B) {
      if (I.isTerminator()) {
        for (unsigned K = 0; K < I.getNumSuccessors(); ++K) {
          if (UnreachableBlocks.count(I.getSuccessor(K))) {
            UnreachableEdges.emplace(&I, K);
          }
        }
      } else {
        UnreachableEdges.emplace(&I, 0);
      }
    }
  }
}

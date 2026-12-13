//===-- NisseAnalysis.cpp
//--------------------------------------------------===//
// Copyright (C) 2023 Leon Frenot
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the implementation of NisseAnalysis, KSAnalysis and
/// AnalysisUtils
///
//===----------------------------------------------------------------------===//

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include "Transform/Nisse/Nisse.h"
#include "Utils/ADT/UnionFind.h"

#include <system_error>
#include <vector>

#define DEBUG_TYPE "nisse" // This goes after any #includes.
STATISTIC(NumCounters, "The # of counters");
STATISTIC(Loops, "The # of loops");
STATISTIC(SESECounters, "The # of SESE counters found");
STATISTIC(SESEUsed, "The # of SESE counters used");

using namespace llvm;
using namespace std;

namespace nisse {

namespace {

static void writeRemoveBB(raw_ostream &os, StringRef s) {
  size_t pos = s.find('.');
  if (pos == StringRef::npos) {
    if (s.size() == 2)
      os << '0';
    else if (s.size() > 2)
      os << s.drop_front(2);
    return;
  }

  StringRef bb1 = s.slice(0, pos);
  if (bb1.size() == 2)
    os << '0';
  else if (bb1.size() > 2)
    os << bb1.drop_front(2);

  StringRef aux = s.drop_front(pos + 1);
  if (aux == "loopexit") {
    os << ".le";
    return;
  }
  if (aux == "preheader") {
    os << ".ph";
    return;
  }

  size_t usPos = aux.find('_');
  if (usPos == StringRef::npos) {
    os << '.' << aux;
    return;
  }
  StringRef bb2 = aux.slice(0, usPos);
  StringRef args = aux.drop_front(usPos + 1);
  os << '_';
  if (bb2.size() == 2)
    os << '0';
  else if (bb2.size() > 2)
    os << bb2.drop_front(2);
  if (args == "crit_edge") {
    os << ".ce";
  } else {
    os << '.' << args;
  }
}

} // namespace

BlockPtr AnalysisUtil::findReturnBlock(Function &F) {
  UnreachableInst *unreach = nullptr;
  for (BasicBlock &BB : F) {
    auto *term = BB.getTerminator();
    if (isa<ReturnInst>(term)) {
      return &BB;
    }
    if (auto *RI = dyn_cast<UnreachableInst>(term))
      unreach = RI;
  }
  return unreach ? unreach->getParent() : &F.getEntryBlock();
}

string AnalysisUtil::removebb(const string &s) {
  string out;
  out.reserve(s.size());
  raw_string_ostream os(out);
  writeRemoveBB(os, s);
  return out;
}

// Initialize the analysis key.
AnalysisKey NisseAnalysis::Key;
// Initialize the analysis key.
AnalysisKey KSAnalysis::Key;

multiset<Edge> AnalysisUtil::generateEdges(Function &F) {
  multiset<Edge> edges;
  int index = 0;
  for (auto &BB : F) {
    for (auto *Succ : successors(&BB)) {
      edges.emplace_hint(edges.end(), &BB, Succ, index++);
    }
  }
  edges.emplace_hint(edges.begin(), findReturnBlock(F), &F.getEntryBlock(),
                     index++, 0);
  return edges;
}

std::pair<std::multiset<Edge>, std::multiset<Edge>>
AnalysisUtil::generateSTrev(Function &F, std::multiset<Edge> &edges) {
  multiset<Edge> ST;
  multiset<Edge> rev;

  // Map each BasicBlock to a unique index for the union-find structure.
  DenseMap<BlockPtr, unsigned> bb_index;
  bb_index.reserve(F.size());
  unsigned idx = 0;
  for (auto &BB : F) {
    bb_index.try_emplace(&BB, idx++);
  }
  UnionFind uf(idx);

  // Iterate in descending (weight, index) order directly without building a
  // second multiset copy. Insert with begin() hints since elements arrive in
  // strictly decreasing order.
  for (auto it = edges.rbegin(), end = edges.rend(); it != end; ++it) {
    const Edge &e = *it;
    const unsigned u = bb_index.lookup(e.getOrigin());
    const unsigned v = bb_index.lookup(e.getDest());
    const unsigned ru = uf.find(u);
    const unsigned rv = uf.find(v);
    if (ru != rv) {
      ST.emplace_hint(ST.begin(), e);
      uf.merge(ru, rv);
    } else {
      NumCounters++;
      if (e.isSESE()) {
        SESEUsed++;
      }
      rev.emplace_hint(rev.begin(), e);
    }
  }
  return {std::move(ST), std::move(rev)};
}

bool NisseAnalysis::IsSESERegion(const BlockPtr &B1, const BlockPtr &B2) {
  if (LI->getLoopFor(B1) != LI->getLoopFor(B2))
    return false;
  if (!PDT)
    PDT = &CurrentFAM->getResult<PostDominatorTreeAnalysis>(*CurrentFunc);
  return (DT->dominates(B1, B2) && PDT->dominates(B2, B1)) ||
         (PDT->dominates(B1, B2) && DT->dominates(B2, B1));
}

void NisseAnalysis::initFunctionInfo(Function &F,
                                     FunctionAnalysisManager &FAM) {
  this->CurrentFAM = &FAM;
  this->CurrentFunc = &F;
  this->DT = &FAM.getResult<DominatorTreeAnalysis>(F);
  this->LI = &FAM.getResult<LoopAnalysis>(F);
  this->SE = nullptr;
  this->PDT = nullptr;
}

bool NisseAnalysis::identifyInductionVariable(
    ScalarEvolution &SE, std::vector<Edge> &edges,
    const EdgeIndexMap &edgeIndex, PHINode *PHI, BlockPtr incomingBlock,
    BlockPtr backBlock, BlockPtr firstBlock,
    SmallVectorImpl<BlockPtr> &exitBlocks, bool &exitBlocksComputed, Loop *L) {
  if (!SE.isSCEVable(PHI->getType()))
    return false;
  const SCEV *SCEV_PHI = SE.getSCEV(PHI);
  if (!SE.containsAddRecurrence(SCEV_PHI))
    return false;
  const auto *AddRecExpr = dyn_cast<SCEVAddRecExpr>(SCEV_PHI);
  if (!AddRecExpr || !AddRecExpr->isAffine())
    return false;
  // Affine induction variable found
  Value *IndVar = PHI;
  const SCEV *IncrementSCEV = AddRecExpr->getStepRecurrence(SE);
  const auto *IncrementSCEVCst = dyn_cast<SCEVConstant>(IncrementSCEV);
  if (!IncrementSCEVCst)
    return false;
  auto EdgeIt = edgeIndex.find({backBlock, firstBlock});
  if (EdgeIt == edgeIndex.end())
    return false;

  if (!exitBlocksComputed) {
    SmallVector<BlockPtr, 4> tmpExits;
    L->getExitBlocks(tmpExits);
    exitBlocks.assign(tmpExits.begin(), tmpExits.end());
    exitBlocksComputed = true;
  }

  const APInt *IncrementValue = &IncrementSCEVCst->getValue()->getValue();
  auto *val = PHI->getIncomingValueForBlock(incomingBlock);
  edges[EdgeIt->second].setSESE(IndVar, val, IncrementValue, exitBlocks);
  return true;
}

bool NisseAnalysis::identifyBranchVariable(
    std::vector<Edge> &edges, const EdgeIndexMap &edgeIndex, PHINode *PHI,
    BlockPtr incomingBlock, BlockPtr backBlock,
    SmallVectorImpl<BlockPtr> &exitBlocks, bool &exitBlocksComputed, Loop *L) {
  long value = 0;
  SmallPtrSet<Value *, 16> definitions;
  SmallVector<Value *, 16> worklist;
  BlockPtr opBlock = nullptr;
  std::pair<BlockPtr, BlockPtr> targetEdge{nullptr, nullptr};

  definitions.insert(PHI);
  worklist.push_back(PHI->getIncomingValueForBlock(backBlock));
  size_t head = 0;
  while (head < worklist.size()) {
    Value *val = worklist[head++];
    if (!definitions.insert(val).second)
      continue;

    if (auto *InnerPHI = dyn_cast<PHINode>(val)) {
      for (unsigned i = 0, e = InnerPHI->getNumIncomingValues(); i < e; ++i) {
        worklist.push_back(InnerPHI->getIncomingValue(i));
      }
      continue;
    }

    if (auto *BIN = dyn_cast<BinaryOperator>(val)) {
      const unsigned opcode = BIN->getOpcode();
      if (opcode != Instruction::Add && opcode != Instruction::Sub) {
        return false;
      }
      int constantOp = -1;
      long constantVal = 0;
      for (int i = 0; i < 2; i++) {
        Value *operand = BIN->getOperand(i);
        if (auto *constant = dyn_cast<ConstantInt>(operand)) {
          if (constantOp != -1) {
            return false;
          }
          constantOp = i;
          constantVal = constant->getValue().getSExtValue();
        }
      }
      if (constantOp != -1) {
        if (opBlock != nullptr) {
          if (!IsSESERegion(opBlock, BIN->getParent())) {
            return false;
          }
        } else {
          opBlock = BIN->getParent();
        }
        value += constantVal;
        worklist.push_back(BIN->getOperand(1 - constantOp));
        if (targetEdge.first == nullptr) {
          BlockPtr block = BIN->getParent();
          if (BlockPtr pred = block->getUniquePredecessor()) {
            targetEdge = {pred, block};
          } else if (BlockPtr succ = block->getUniqueSuccessor()) {
            targetEdge = {block, succ};
          }
        }
      }
      continue;
    }

    return false;
  }

  if (targetEdge.first == nullptr || value == 0) {
    return false;
  }
  auto EdgeIt = edgeIndex.find(targetEdge);
  if (EdgeIt == edgeIndex.end()) {
    return false;
  }

  if (!exitBlocksComputed) {
    SmallVector<BlockPtr, 4> tmpExits;
    L->getExitBlocks(tmpExits);
    exitBlocks.assign(tmpExits.begin(), tmpExits.end());
    exitBlocksComputed = true;
  }

  APInt incrAP(64, value, true);
  edges[EdgeIt->second].setSESE(PHI, PHI->getIncomingValueForBlock(incomingBlock),
                                &incrAP, exitBlocks);
  return true;
}

void NisseAnalysis::identifyWellFoundedEdges(Loop *L, ScalarEvolution &SE,
                                             std::vector<Edge> &edges,
                                             const EdgeIndexMap &edgeIndex) {
  BlockPtr incomingBlock = nullptr, backBlock = nullptr;
  if (!L->getIncomingAndBackEdge(incomingBlock, backBlock))
    return;
  auto *firstBlock = incomingBlock->getSingleSuccessor();
  if (firstBlock == nullptr || firstBlock->phis().empty())
    return;

  SmallVector<BlockPtr, 4> exitBlocks;
  bool exitBlocksComputed = false;
  for (auto &PHI : firstBlock->phis()) {
    if (identifyInductionVariable(SE, edges, edgeIndex, &PHI, incomingBlock,
                                  backBlock, firstBlock, exitBlocks,
                                  exitBlocksComputed, L)) {
      SESECounters++;
      continue;
    }
    if (identifyBranchVariable(edges, edgeIndex, &PHI, incomingBlock, backBlock,
                               exitBlocks, exitBlocksComputed, L)) {
      SESECounters++;
      continue;
    }
  }
}

void AnalysisUtil::printGraph(Function &F, multiset<Edge> &edges,
                              pair<multiset<Edge>, multiset<Edge>> &STrev) {
  SmallString<64> fileName(F.getName());
  fileName.append(".graph");

  errs() << "Writing '" << fileName << "'...\n";

  std::error_code EC;
  raw_fd_ostream file(fileName, EC, sys::fs::OF_Text);
  if (EC)
    return;

  file << F.size();
  for (auto &BB : F) {
    file << ' ';
    writeRemoveBB(file, BB.getName());
  }
  file << '\n';

  file << edges.size();
  for (const auto &e : edges) {
    file << '\t' << e.getIndex() << ' ';
    writeRemoveBB(file, e.getOrigin()->getName());
    file << ' ';
    writeRemoveBB(file, e.getDest()->getName());
    file << '\n';
  }

  file << STrev.first.size();
  for (const auto &e : STrev.first) {
    file << ' ' << e.getIndex();
  }
  file << '\n';

  file << STrev.second.size();
  for (const auto &e : STrev.second) {
    file << ' ' << e.getIndex();
  }
}

NisseAnalysis::Result NisseAnalysis::run(Function &F,
                                         FunctionAnalysisManager &FAM) {
  initFunctionInfo(F, FAM);

  if (LI->empty()) {
    auto edges = AnalysisUtil::generateEdges(F);
    auto STrev = AnalysisUtil::generateSTrev(F, edges);
    AnalysisUtil::printGraph(F, edges, STrev);
    return std::make_tuple(std::move(edges), std::move(STrev.first),
                           std::move(STrev.second));
  }

  // Build flat edge array + O(1) (origin, dest) -> first-edge index map to
  // avoid O(P * E) linear scans over std::multiset<Edge>.
  std::vector<Edge> flatEdges;
  EdgeIndexMap edgeIndex;
  int index = 0;
  for (auto &BB : F) {
    for (auto *Succ : successors(&BB)) {
      const size_t pos = flatEdges.size();
      flatEdges.emplace_back(&BB, Succ, index++);
      edgeIndex.try_emplace({&BB, Succ}, pos);
    }
  }
  BlockPtr retBB = AnalysisUtil::findReturnBlock(F);
  const size_t retPos = flatEdges.size();
  flatEdges.emplace_back(retBB, &F.getEntryBlock(), index++, 0);
  // Return edge has weight 0 (< weight 1), so it precedes any parallel
  // (retBB, entryBB) edge in multiset order.
  edgeIndex[{retBB, &F.getEntryBlock()}] = retPos;

  SE = &FAM.getResult<ScalarEvolutionAnalysis>(F);
  auto loops = LI->getLoopsInPreorder();
  Loops += loops.size();
  for (auto *loop : loops) {
    identifyWellFoundedEdges(loop, *SE, flatEdges, edgeIndex);
  }

  multiset<Edge> edges;
  for (auto &e : flatEdges) {
    edges.emplace_hint(edges.end(), std::move(e));
  }

  auto STrev = AnalysisUtil::generateSTrev(F, edges);

  AnalysisUtil::printGraph(F, edges, STrev);

  return std::make_tuple(std::move(edges), std::move(STrev.first),
                         std::move(STrev.second));
}

KSAnalysis::Result KSAnalysis::run(Function &F, FunctionAnalysisManager &FAM) {
  (void)FAM;
  auto edges = AnalysisUtil::generateEdges(F);

  auto STrev = AnalysisUtil::generateSTrev(F, edges);

  AnalysisUtil::printGraph(F, edges, STrev);

  return std::make_tuple(std::move(edges), std::move(STrev.first),
                         std::move(STrev.second));
}

} // namespace nisse
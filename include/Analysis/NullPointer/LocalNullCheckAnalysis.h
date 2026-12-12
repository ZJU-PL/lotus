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

/** @file LocalNullCheckAnalysis.h @brief Local (intra-procedural) null check analysis. */
#pragma once

#include <set>
#include <vector>

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Instruction.h>
#include <llvm/Pass.h>

// #include "Alias/UnificationBased/DyckAA/DyckValueFlowAnalysis.h"
#include "Analysis/NullPointer/NullEquivalenceAnalysis.h"
#include "Analysis/NullPointer/NullFlowAnalysis.h"

using namespace llvm;

using Edge = std::pair<Instruction *, unsigned>;

class LocalNullCheckAnalysis {
private:
  /// Mapping an instruction to a mask, if ith bit of mask is set, it must not
  /// be null pointer
  llvm::DenseMap<Instruction *, int32_t> InstNonNullMap;

  /// Ptr -> ID
  llvm::DenseMap<Value *, size_t> PtrIDMap;

  /// Dense edge indexing for fast dataflow fixpoint computation
  llvm::DenseMap<Edge, unsigned> EdgeToID;
  std::vector<Edge> IDToEdge;
  std::vector<BitVector> DataflowFacts;

  /// unreachable edges collected during nca
  std::set<Edge> UnreachableEdges;

  /// The function we analyze
  Function *F;

  /// ptr groups
  NullEquivalenceAnalysis NEA;

  /// nfa
  NullFlowAnalysis *NFA;

  /// dt
  DominatorTree DT;

public:
  LocalNullCheckAnalysis(NullFlowAnalysis *NFA, Function *F);

  ~LocalNullCheckAnalysis();

  /// \p Ptr must be an operand of \p Inst
  /// return true if \p Ptr at \p Inst may be a null pointer
  bool mayNull(Value *Ptr, Instruction *Inst);

  void run();

  /// Release temporary dataflow structures not needed after all rounds finish.
  void releaseTemporaryState();

private:
  void nca();

  void merge(llvm::ArrayRef<unsigned> IncomingEdgeIDs, BitVector &Result);

  void transfer(Edge, const BitVector &, BitVector &);

  void tag();

  void init();

  void label();

  void label(Edge);
};

namespace lotus {
namespace nullpointer {
namespace testing {

bool allIncomingEdgesUnreachableForTesting(llvm::Function *F,
                                           llvm::Instruction *Inst,
                                           const std::set<Edge> &Unreachable);

} // namespace testing
} // namespace nullpointer
} // namespace lotus


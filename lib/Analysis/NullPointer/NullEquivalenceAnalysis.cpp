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

#include "Analysis/NullPointer/NullEquivalenceAnalysis.h"

#include <llvm/IR/Instructions.h>

NullEquivalenceAnalysis::NullEquivalenceAnalysis(Function *F) {
  for (auto &B : *F) {
    for (auto &I : B) {
      if (auto *Cast = dyn_cast<CastInst>(&I)) {
        unite(&I, Cast->getOperand(0));
      } else if (auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
        unite(&I, GEP->getPointerOperand());
      } else if (isa<PHINode>(&I) && I.getNumOperands() == 1) {
        unite(&I, I.getOperand(0));
      }
    }
  }
}

void NullEquivalenceAnalysis::unite(Value *A, Value *B) {
  Value *RA = get(A);
  Value *RB = get(B);
  if (RA != RB) {
    Parent[RA] = RB;
  }
}

Value *NullEquivalenceAnalysis::get(Value *V) {
  auto It = Parent.find(V);
  if (It == Parent.end()) {
    return V;
  }
  Value *Root = It->second;
  while (true) {
    auto NextIt = Parent.find(Root);
    if (NextIt == Parent.end() || NextIt->second == Root) {
      break;
    }
    Root = NextIt->second;
  }
  // Path compression
  Value *Curr = V;
  while (Curr != Root) {
    auto CurrIt = Parent.find(Curr);
    Value *Next = CurrIt->second;
    CurrIt->second = Root;
    Curr = Next;
  }
  return Root;
}

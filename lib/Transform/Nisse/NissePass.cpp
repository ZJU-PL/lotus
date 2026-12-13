//===-- NissePass.cpp --------------------------------------------------===//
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
/// This file contains the implementation of the NissePass
///
//===----------------------------------------------------------------------===//

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include "Transform/Nisse/Nisse.h"

#include <system_error>

static llvm::cl::opt<bool>
    DisableProfilePrinting("nisse-disable-print", llvm::cl::init(false),
                           llvm::cl::desc("Disable Profile Printing"));

using namespace llvm;
using namespace std;

namespace nisse {

std::pair<llvm::Value *, llvm::Value *>
NissePass::insertEntryFn(Function &F, multiset<Edge> &reverseSTEdges) {
  int size = reverseSTEdges.size();
  IRBuilder<> builder(&F.getEntryBlock(), F.getEntryBlock().begin());
  auto *I = builder.getInt32Ty();
  ArrayType *arrayType = ArrayType::get(I, size);
  Value *indexList[] = {builder.getInt32(0)};
  auto *zero = builder.getInt8(0);

  auto *counterInst = builder.CreateAlloca(arrayType, nullptr, "counter-array");
  auto *cast = builder.CreateGEP(I, counterInst, indexList);
  builder.CreateMemSet(cast, zero, size * 4, counterInst->getAlign());

  auto *indexInst = builder.CreateAlloca(arrayType, nullptr, "index-array");
  int index = 0;
  for (const auto &e : reverseSTEdges) {
    auto *indexCst = builder.getInt32(e.getIndex());
    Value *elemIdx[] = {builder.getInt32(index++)};

    auto *elemPtr = builder.CreateGEP(I, indexInst, elemIdx);
    builder.CreateStore(indexCst, elemPtr);
  }

  return {counterInst, indexInst};
}

void NissePass::insertExitFn(llvm::Module &M, llvm::Function &F,
                             llvm::Value *counterInst, llvm::Value *indexInst,
                             int size) {
  LLVMContext &Ctx = M.getContext();

  Type *r_type = Type::getVoidTy(Ctx);
  Value *actualCounter = counterInst ? counterInst : CounterArray;
  Value *actualIndex = indexInst ? indexInst : IndexArray;

  Type *a_types[] = {actualCounter->getType(), actualIndex->getType(),
                     Type::getInt32Ty(Ctx)};
  Value *a_vals[] = {actualCounter, actualIndex,
                     ConstantInt::get(Type::getInt32Ty(Ctx), size)};

  FunctionType *f_type = FunctionType::get(r_type, a_types, false);
  FunctionCallee f_call =
      M.getOrInsertFunction("nisse_pass_print_data", f_type);

  for (BasicBlock &BB : F) {
    Instruction *Terminator = BB.getTerminator();
    if (isa<ReturnInst>(Terminator)) {
      IRBuilder<> builder(Terminator);
      builder.CreateCall(f_call, a_vals);
    }
  }
}

PreservedAnalyses NissePass::run(Module &M, ModuleAnalysisManager &MAM) {
  LLVMContext &Ctx = M.getContext();
  FunctionAnalysisManager &FAM =
      MAM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();

  NumEdges = 0;
  Offset = 0;

  SmallVector<std::pair<Function *, const std::multiset<Edge> *>, 32>
      FuncEdges;
  {
    std::error_code EC;
    raw_fd_ostream outfile("info.prof", EC, sys::fs::OF_Text);
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      auto &edges = FAM.getResult<NisseAnalysis>(F);
      const auto &reverseSTEdges = get<2>(edges);
      int size = static_cast<int>(reverseSTEdges.size());
      FuncEdges.emplace_back(&F, &reverseSTEdges);

      if (size == 1) {
        errs() << "Function '" << F.getName()
               << "' has only 1 edge to instrument. Skipping...\n";
        continue;
      }

      NumEdges += size;
      if (!EC)
        outfile << F.getName() << ' ' << size << '\n';
    }
  }

  // Initialize global variables
  ArrayType *CounterArrayType = ArrayType::get(Type::getInt64Ty(Ctx), NumEdges);
  CounterArray = new GlobalVariable(
      M, CounterArrayType, false, GlobalValue::ExternalLinkage,
      Constant::getNullValue(CounterArrayType), "counter-array");

  ArrayType *IndexArrayType = ArrayType::get(Type::getInt32Ty(Ctx), NumEdges);
  IndexArray =
      new GlobalVariable(M, IndexArrayType, false, GlobalValue::ExternalLinkage,
                         Constant::getNullValue(IndexArrayType), "index-array");

  for (const auto &Entry : FuncEdges) {
    Function &F = *Entry.first;
    const auto &reverseSTEdges = *Entry.second;
    int size = static_cast<int>(reverseSTEdges.size());

    if (size == 1) {
      if (!DisableProfilePrinting && F.getName() == "main")
        this->insertExitFn(M, F, CounterArray, IndexArray, NumEdges);
      continue;
    }

    // Equivalent to InsertEntryFn for IndexArray
    IRBuilder<> builder(&F.getEntryBlock(), F.getEntryBlock().begin());
    Type *Int32Ty = builder.getInt32Ty();

    int index = Offset;
    for (const auto &e : reverseSTEdges) {
      auto *indexCst = builder.getInt32(e.getIndex());
      Value *indexList[] = {builder.getInt32(index++)};

      auto *cast = builder.CreateGEP(Int32Ty, IndexArray, indexList);
      builder.CreateStore(indexCst, cast);
    }

    index = Offset;
    for (const auto &p : reverseSTEdges) {
      p.insertIncrFn(index++, CounterArray);
    }

    if (!DisableProfilePrinting && F.getName() == "main")
      this->insertExitFn(M, F, CounterArray, IndexArray, NumEdges);

    Offset += size;
  }

  return PreservedAnalyses::all();
}

PreservedAnalyses KSPass::run(Module &M, ModuleAnalysisManager &MAM) {
  LLVMContext &Ctx = M.getContext();
  FunctionAnalysisManager &FAM =
      MAM.getResult<FunctionAnalysisManagerModuleProxy>(M).getManager();

  NumEdges = 0;
  Offset = 0;

  SmallVector<std::pair<Function *, const std::multiset<Edge> *>, 32>
      FuncEdges;
  {
    std::error_code EC;
    raw_fd_ostream outfile("info.prof", EC, sys::fs::OF_Text);
    for (Function &F : M) {
      if (F.isDeclaration())
        continue;
      auto &edges = FAM.getResult<KSAnalysis>(F);
      const auto &reverseSTEdges = get<2>(edges);
      int size = static_cast<int>(reverseSTEdges.size());
      FuncEdges.emplace_back(&F, &reverseSTEdges);

      if (size == 1) {
        errs() << "Function '" << F.getName()
               << "' has only 1 edge to instrument. Skipping...\n";
        continue;
      }

      NumEdges += size;
      if (!EC)
        outfile << F.getName() << ' ' << size << '\n';
    }
  }

  // Initialize global variables
  ArrayType *CounterArrayType = ArrayType::get(Type::getInt64Ty(Ctx), NumEdges);
  CounterArray = new GlobalVariable(
      M, CounterArrayType, false, GlobalValue::ExternalLinkage,
      Constant::getNullValue(CounterArrayType), "counter-array");

  ArrayType *IndexArrayType = ArrayType::get(Type::getInt32Ty(Ctx), NumEdges);
  IndexArray =
      new GlobalVariable(M, IndexArrayType, false, GlobalValue::ExternalLinkage,
                         Constant::getNullValue(IndexArrayType), "index-array");

  for (const auto &Entry : FuncEdges) {
    Function &F = *Entry.first;
    const auto &reverseSTEdges = *Entry.second;
    int size = static_cast<int>(reverseSTEdges.size());

    if (size == 1) {
      if (!DisableProfilePrinting && F.getName() == "main")
        this->insertExitFn(M, F, CounterArray, IndexArray, NumEdges);
      continue;
    }

    // Equivalent to InsertEntryFn for IndexArray
    IRBuilder<> builder(&F.getEntryBlock(), F.getEntryBlock().begin());
    Type *Int32Ty = builder.getInt32Ty();

    int index = Offset;
    for (const auto &e : reverseSTEdges) {
      auto *indexCst = builder.getInt32(e.getIndex());
      Value *indexList[] = {builder.getInt32(index++)};

      auto *cast = builder.CreateGEP(Int32Ty, IndexArray, indexList);
      builder.CreateStore(indexCst, cast);
    }

    index = Offset;
    for (const auto &p : reverseSTEdges) {
      p.insertIncrFn(index++, CounterArray);
    }

    if (!DisableProfilePrinting && F.getName() == "main")
      this->insertExitFn(M, F, CounterArray, IndexArray, NumEdges);

    Offset += size;
  }

  return PreservedAnalyses::all();
}

} // namespace nisse

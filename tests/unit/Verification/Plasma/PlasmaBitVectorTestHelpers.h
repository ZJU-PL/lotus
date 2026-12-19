#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

namespace plasma_bitvector_test {

struct TestIR {
  llvm::LLVMContext context;
  llvm::Module module;
  llvm::Function *function = nullptr;
  llvm::BasicBlock *block = nullptr;
  llvm::Value *value = nullptr;
  llvm::Value *result = nullptr;

  TestIR() : module("bit-vector-domains", context) {
    auto *functionType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    function = llvm::Function::Create(
        functionType, llvm::GlobalValue::ExternalLinkage, "f", module);
    block = llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(block);
    auto *slot = builder.CreateAlloca(llvm::Type::getInt8Ty(context));
    value = builder.CreateLoad(llvm::Type::getInt8Ty(context), slot, "x");
    result = builder.CreateAdd(
        value, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 1), "y");
    builder.CreateRetVoid();
  }
};

} // namespace plasma_bitvector_test

#include "Verification/Transform/RenameVerifierFuns.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>

using namespace llvm;

static cl::opt<std::string> source_name("rename-verifier-funs-source",
                                        cl::desc("Specify source filename"),
                                        cl::value_desc("filename"));

namespace lotus {
namespace verification {
namespace transform {

char RenameVerifierFunsPass::ID = 0;

static StringRef getName(StringRef line) {
  auto nextToken = [&](size_t &pos) -> StringRef {
    while (pos < line.size() &&
           std::isspace(static_cast<unsigned char>(line[pos]))) {
      ++pos;
    }
    const size_t start = pos;
    while (pos < line.size() &&
           !std::isspace(static_cast<unsigned char>(line[pos]))) {
      ++pos;
    }
    return line.slice(start, pos);
  };

  size_t pos = 0;
  StringRef sub;
  StringRef var;
  while (true) {
    sub = nextToken(pos);
    if (sub.empty())
      break;
    if (sub == "=")
      break;
    var = sub;
  }

  if (!var.empty() && sub == "=") {
    StringRef rhs = nextToken(pos);
    if (rhs.startswith("__VERIFIER_nondet_"))
      return var;
  }

  return "--";
}

static void replaceCall(Module &M, CallInst *CI, unsigned line, StringRef var,
                        Type *i8PtrTy,
                        DenseMap<Function *, FunctionCallee> &namedCache) {
  LLVMContext &Ctx = M.getContext();
  SmallString<96> name;
  name.append(CI->getFunction()->getName());
  name.push_back(':');
  name.append(var);
  name.push_back(':');
  name.append(std::to_string(line));

  Function *called_func = CI->getCalledFunction();
  FunctionCallee new_func;
  auto It = namedCache.find(called_func);
  if (It != namedCache.end()) {
    new_func = It->second;
  } else {
    SmallString<64> newFnName(called_func->getName());
    newFnName.append("_named");
    new_func = M.getOrInsertFunction(newFnName, called_func->getAttributes(),
                                     called_func->getReturnType(), i8PtrTy);
    namedCache.try_emplace(called_func, new_func);
  }

  Constant *name_const = ConstantDataArray::getString(Ctx, name);
  GlobalVariable *nameG =
      new GlobalVariable(M, name_const->getType(), true /*constant*/,
                         GlobalVariable::PrivateLinkage, name_const);
  Value *arg = ConstantExpr::getPointerCast(nameG, i8PtrTy);

  CallInst *new_CI = CallInst::Create(new_func, {arg}, "", CI);
  if (CI->hasMetadata())
    new_CI->copyMetadata(*CI);
  new_CI->setAttributes(CI->getAttributes());

  CI->replaceAllUsesWith(new_CI);
  CI->eraseFromParent();
}

bool RenameVerifierFunsPass::runOnModule(Module &M) {
  if (source_name.empty()) {
    // Skip if no source file specified
    return false;
  }

  // Collect calls to replace
  SmallVector<std::pair<unsigned, CallInst *>, 32> calls_to_replace;
  SmallVector<unsigned, 32> needed_lines;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;

    StringRef name = F.getName();
    if (!name.startswith("__VERIFIER_nondet_"))
      continue;

    for (User *U : F.users()) {
      if (auto *CI = dyn_cast<CallInst>(U)) {
        const DebugLoc &Loc = CI->getDebugLoc();
        if (Loc) {
          const unsigned lineNum = Loc.getLine();
          calls_to_replace.emplace_back(lineNum, CI);
          needed_lines.push_back(lineNum);
        }
      }
    }
  }

  if (calls_to_replace.empty())
    return false;

  std::sort(needed_lines.begin(), needed_lines.end());
  needed_lines.erase(std::unique(needed_lines.begin(), needed_lines.end()),
                     needed_lines.end());

  // Parse variable names directly while scanning only up to max needed line.
  DenseMap<unsigned, std::string> lineVars;
  lineVars.reserve(needed_lines.size());
  std::ifstream file(source_name);
  if (!file.is_open()) {
    errs() << "Couldn't open file: " << source_name << "\n";
    return false;
  }

  unsigned n = 1;
  size_t nextIdx = 0;
  std::string line;
  while (nextIdx < needed_lines.size() && getline(file, line)) {
    if (n == needed_lines[nextIdx]) {
      lineVars.try_emplace(n, getName(line).str());
      ++nextIdx;
    }
    ++n;
  }
  file.close();

  // Replace calls
  Type *i8PtrTy = Type::getInt8PtrTy(M.getContext());
  DenseMap<Function *, FunctionCallee> namedCache;
  for (auto &pr : calls_to_replace) {
    unsigned line_num = pr.first;
    CallInst *CI = pr.second;

    auto It = lineVars.find(line_num);
    if (It == lineVars.end())
      continue;

    replaceCall(M, CI, line_num, It->second, i8PtrTy, namedCache);
  }

  return !calls_to_replace.empty();
}

} // namespace transform
} // namespace verification
} // namespace lotus

static llvm::RegisterPass<
    lotus::verification::transform::RenameVerifierFunsPass>
    X("rename-verifier-funs",
      "Replace calls to verifier functions with calls to named versions");

namespace lotus {
namespace verification {
namespace transform {

llvm::Pass *createRenameVerifierFunsPass() {
  return new RenameVerifierFunsPass();
}

} // namespace transform
} // namespace verification
} // namespace lotus

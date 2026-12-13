#include "Utils/Parallel/Scheduler/Task.h"

using namespace llvm;

std::string FunctionTask::toString() {
  if (Func && Func->hasName()) {
    llvm::StringRef Name = Func->getName();
    std::string Out;
    Out.reserve(14 + Name.size());
    Out.append("FunctionTask[");
    Out.append(Name.data(), Name.size());
    Out.push_back(']');
    return Out;
  }
  return "FunctionTask[anonymous]";
}

std::string SCCFunctionTask::toString() {
  std::string Out = "SCCFunctionTask[";
  Out += std::to_string(Funcs.size());
  Out += " functions";
  if (!Funcs.empty() && Funcs.front() && Funcs.front()->hasName()) {
    llvm::StringRef Name = Funcs.front()->getName();
    Out += ", first=";
    Out.append(Name.data(), Name.size());
  }
  Out.push_back(']');
  return Out;
}

std::string GCTask::toString() {
  std::string Out = "GCTask[";
  Out += std::to_string(FuncVec.size());
  Out += " functions]";
  return Out;
}

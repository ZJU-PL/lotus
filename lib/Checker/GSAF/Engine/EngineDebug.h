#pragma once

#include "Checker/GSAF/Support/Options.h"

#include <llvm/Support/Debug.h>

#define DEBUG_TYPE "gsaf-function-analyzer"

#define GSAF_TAINT_WRAPPER_STR "\033[0;31m*Taint wrapper: \033[0m"
#define GSAF_BUG_STR "\033[0;31m*Bug: \033[0m"
#define GSAF_SKIP_STR "\033[0;32m#Skip: \033[0m"
#define GSAF_OUT_SUMMARY_SEP_START                                             \
  "\033[0;34m/*==----------Out-Summary Start--------==*/\033[0m"
#define GSAF_OUT_SUMMARY_SEP_END                                               \
  "\033[0;34m/*==-----------Out-Summary End---------==*/\033[0m"

#define GSAF_DEBUG_CONSTRAINTS(Ctx, X)                                         \
  do {                                                                         \
    if (GSAFOptions::DebugConstraints && (Ctx).F->hasName() &&                 \
        (Ctx).F->getName() == GSAFOptions::DebugFunction) {                    \
      X;                                                                       \
    }                                                                          \
  } while (0)

#define GSAF_DEBUG_TRACE(Ctx, X)                                               \
  do {                                                                         \
    if (GSAFOptions::DebugTrace && (Ctx).F->hasName() &&                       \
        (Ctx).F->getName() == GSAFOptions::DebugFunction) {                    \
      X;                                                                       \
    }                                                                          \
  } while (0)

#define GSAF_DEBUG_GRAPH(Ctx, X)                                               \
  do {                                                                         \
    if (GSAFOptions::DotGVFGValFlow && (Ctx).F->hasName() &&                   \
        (Ctx).F->getName() == GSAFOptions::DebugFunction) {                    \
      X;                                                                       \
    }                                                                          \
  } while (0)

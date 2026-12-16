# APA-based (Algebraic Program Analysis) dataflow solver.
#
# Header-only framework components live under include/Dataflow/APA/.
# APADataFlow contains compiled domains, LLVM analyses, and pass wrappers.

set(APA_SOURCES
  Analyses/SolverKernels.cpp
  LLVM/AliasSupport.cpp
  Domains/AffineRelationDomain.cpp
  Domains/AffineTransfer.cpp
  Domains/KnownBitsTransfer.cpp
  Passes/EliminationPasses.cpp
  Analyses/Intra/Reachability.cpp
  Analyses/Intra/ConstantPropagation.cpp
  Analyses/Intra/ReachingDefinitions.cpp
  Analyses/Intra/AvailableExpressions.cpp
  Analyses/Intra/UninitializedVariables.cpp
  Analyses/Intra/Lockset.cpp
  Analyses/Intra/NonNull.cpp
  Analyses/Intra/Sign.cpp
  Analyses/Intra/KnownBits.cpp
  Analyses/Intra/AffineEqualities.cpp
  Analyses/Inter/Reachability.cpp
  Analyses/Inter/AvailableExpressions.cpp
  Analyses/Inter/ConstantPropagation.cpp
  Analyses/Inter/Lockset.cpp
  Analyses/Inter/NonNull.cpp
  Analyses/Inter/ReachingDefinitions.cpp
  Analyses/Inter/Sign.cpp
  Analyses/Inter/KnownBits.cpp
  Analyses/Inter/UninitializedVariables.cpp
  Analyses/Inter/AffineEqualities.cpp
)

llvm_map_components_to_libnames(apa_llvm_libs
  Analysis
  Core
  Support
)

add_library(APADataFlow STATIC ${APA_SOURCES})
target_link_libraries(APADataFlow PUBLIC
  ${apa_llvm_libs}
  CanaryAliasAnalysisWrapper
)

add_library(APADataFlowDrivers STATIC
  Tooling/APAFormatting.cpp
  Tooling/APADiagnostics.cpp
  Tooling/APADriver.cpp
)
target_link_libraries(APADataFlowDrivers PUBLIC
  APADataFlow
  CanaryDataflowTooling
)

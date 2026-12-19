add_library(GSAF STATIC
  # API
  API/Models.cpp
  API/Trace.cpp
  API/VulnerabilityRegistry.cpp
  API/VulnerabilityWrapper.cpp

  # Engine
  Engine/Checker.cpp
  Engine/FunctionAnalysisContext.cpp
  Engine/FunctionAnalyzer.cpp
  Engine/Solver.cpp
  Engine/Summaries.cpp
  Engine/SummaryInliner.cpp
  Engine/Traversal.cpp

  # Built-in checkers
  Checkers/NullPointerDereference.cpp
  Checkers/Taint.cpp
  Checkers/UseAfterFree.cpp
  Checkers/UseOfUninitializedVariable.cpp

  # Report
  Report/ReportDecorator.cpp

  # Support
  Support/CheckerServices.cpp
  Support/GraphQueries.cpp
  Support/NormalizeIR.cpp
  Support/Options.cpp
)

file(READ ${PROJECT_SOURCE_DIR}/config/gsaf/api.json GSAF_API_DEFAULTS)
file(READ ${PROJECT_SOURCE_DIR}/config/gsaf/taint.json GSAF_TAINT_DEFAULTS)
configure_file(API/DefaultModels.h.in DefaultModels.h @ONLY)
target_include_directories(GSAF PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

llvm_map_components_to_libnames(gsaf_llvm_libs
  analysis core passes scalaropts support transformutils)

target_link_libraries(GSAF PUBLIC CanaryGuardedValueFlow CanarySMT Annotation
  CanaryParallel CanaryPlatform CanaryCFG CheckerFramework CanaryLLVMUtils
  CanaryMemoryAnalysis CanaryNullPointer CanaryTransform ${gsaf_llvm_libs})

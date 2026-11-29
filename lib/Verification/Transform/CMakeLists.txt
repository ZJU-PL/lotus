add_subdirectory(FailureDirectedTrimming)

add_library(VerificationPreprocessLib STATIC
  DevirtFunctions.cpp
  VerificationPreprocess.cpp
)

llvm_map_components_to_libnames(verification_preprocess_llvm_libs
  analysis core passes scalaropts support transformutils)

target_link_libraries(VerificationPreprocessLib PUBLIC
  CanaryAliasAnalysisWrapper
  SeaDsaAnalysis
  CanaryTransform
  ${verification_preprocess_llvm_libs}
)

add_library(VerificationTransform STATIC
  BreakCritLoops.cpp
  BreakInfiniteLoops.cpp
  DeleteUndefined.cpp
  FlattenLoops.cpp
  InitializeUninitialized.cpp
  InstrumentAlloc.cpp
  InstrumentNontermination.cpp
  InternalizeGlobals.cpp
  MakeNondet.cpp
  MarkVolatile.cpp
  PrepareOverflows.cpp
  RemoveConstantExprs.cpp
  RemoveErrorCalls.cpp
  RemoveInfiniteLoops.cpp
  RemoveReadOnlyAttr.cpp
  RenameVerifierFuns.cpp
  ReplaceAsserts.cpp
  ReplaceLifetimeMarkers.cpp
  ReplaceUBSan.cpp
  FindExits.cpp
  DummyMarker.cpp
  Unrolling.cpp
  ExplicitConsdes.cpp
  DeleteCalls.cpp
  ReplaceVerifierAtomic.cpp
)

# Plasma: Path-expression & WTO LLVM Abstract Static Machine
# Layout mirrors include/Verification/Plasma/ cleanly by layer:
#   Support/    - Transition, PlasmaLogger, PlasmaStats, BlockTransferPolicy, EngineKind
#   Memory/     - HeapRegionOracle, RegionMemory, RegionMemoryMap
#   Graphs/     - CallGraph, ProcedureGraph*, ProcedureResources, caches, RegexDag/
#   Engine/     - WtoInterpreter (and explicit instantiations), Dag/Icfg/Regex interpreters,
#                 Fluid, LoiStorage, Worklist, EnterCallRegistrar, Summarizers/
#   Domain/     - Core/, Primitives/, Numeric/, Symbolic/
#   SymAbs/     - PlasmaSymAbsDomain, SymAbsCallSummarizer
#   Checker/    - NativeBlockChecker, PropertyChecker*Domains, SymAbsPropertyChecker
#   Root:       - Plasma.cpp, PlasmaSymAbs.cpp, PropertyChecker.cpp

set(PLASMA_SOURCES
  # Support
  Support/PlasmaLogger.cpp
  Support/PlasmaStats.cpp
  Support/Transition.cpp
  # Graphs (call graph, procedure graphs/resources, caches, RegexDag instantiations)
  Graphs/CallGraph.cpp
  Graphs/ProcedureGraph.cpp
  Graphs/ProcedureGraphBuilder.cpp
  Graphs/ProcedureResources.cpp
  Graphs/ProcedureResourceCache.cpp
  Graphs/StarDagCache.cpp
  Graphs/TopsortCache.cpp
  # Domain (Core / Primitives / Numeric / Symbolic)
  Domain/Core/ProductDomain.cpp
  Domain/Primitives/IntervalValue.cpp
  Domain/Primitives/OctagonMatrix.cpp
  Domain/Primitives/PointerAbstractValue.cpp
  Domain/Primitives/ZoneMatrix.cpp
  Domain/Numeric/CongruenceDomain.cpp
  Domain/Numeric/BitVector/BitVectorSmithNormalForm.cpp
  Domain/Numeric/BitVector/BitVectorSymbolicAbstraction.cpp
  Domain/Numeric/GaugeDomain.cpp
  Domain/Numeric/IntervalDomain.cpp
  Domain/Numeric/KnownBitsDomain.cpp
  Domain/Numeric/OctagonDomain.cpp
  Domain/Numeric/OctagonState.cpp
  Domain/Numeric/PackedOctagonDomain.cpp
  Domain/Numeric/PackedZoneDomain.cpp
  Domain/Numeric/SplitWrappedIntervalDomain.cpp
  Domain/Numeric/WrappedIntervalDomain.cpp
  Domain/Numeric/ZoneDomain.cpp
  Domain/Numeric/ZoneTransfer.cpp
  Domain/Symbolic/EqDomain.cpp
  Domain/Symbolic/ExplicitValueDomain.cpp
  Domain/Symbolic/LifetimeDomain.cpp
  Domain/Symbolic/NonZeroDomain.cpp
  Domain/Symbolic/SignDomain.cpp
  Domain/Symbolic/UninitializedDomain.cpp
  # Native, independent region analysis and reference checks.
  Memory/ReferenceBounds.cpp
  Memory/RegionModel.cpp
  Memory/ScalarFrame.cpp
  Memory/SeaDsaRegions.cpp
  Memory/SingletonScalars.cpp
  # Engine (WTO interpreter + explicit interpreter/fluid/storage/worklist/summarizer instantiations)
  Engine/WtoInterpreter.cpp
  # SymAbs (domain implementations)
  SymAbs/SymAbsCallSummarizer.cpp
  SymAbs/PlasmaSymAbsDomain.cpp
  # Checker (type-erased block checker, SymAbs checker, split domain TUs)
  Checker/ContextDiagnosis.cpp
  Checker/NativeBlockChecker.cpp
  Checker/SymAbsPropertyChecker.cpp
  Checker/PropertyCheckerBasicDomains.cpp
  Checker/PropertyCheckerRelationalDomains.cpp
  Checker/PropertyCheckerProductDomains.cpp
  # Root entrypoints
  PropertyChecker.cpp
  Plasma.cpp
  PlasmaSymAbs.cpp
)

add_library(PlasmaAnalysis STATIC ${PLASMA_SOURCES})
target_link_libraries(PlasmaAnalysis PUBLIC SymAbsAIAnalysis VerificationPreprocessLib)

install(TARGETS PlasmaAnalysis DESTINATION lib)

# Plasma exposes public domain headers, including the bit-vector domain family
# added here. Keep the installed include tree usable for downstream clients.
install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/Verification/Plasma
        DESTINATION include/Verification)

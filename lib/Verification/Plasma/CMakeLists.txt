# Plasma: Path-expression LLVM Abstract Static Machine
# Layout mirrors include/Verification/Plasma/ for clarity.
#
# Subdirs with sources:
#   Caches/     - ProcedureResourceCache, StarDagCache, TopsortCache
#   Cfg/        - Transition (ostream, etc.)
#   Fluid/      - explicit instantiations (NeverFluid)
#   Interpreter/ - explicit instantiations (DagInterpreter, IcfgInterpreter)
#   Procedure/  - ProcedureGraph, ProcedureGraphBuilder, ProcedureResources
#   RegexDag/   - explicit instantiations (RegexDag, BackwardClosedOverlay, RegexDagNode)
#   Statistics/ - PlasmaStats
#   Storage/    - explicit instantiations (MapBasedStorage)
#   Summarizers/ - explicit instantiations (FixpointLoopSummarizer)
#   SymAbs/     - PlasmaSymAbsDomain
#   Worklist/   - explicit instantiations (PriorityWorklist)
# Root: Plasma.cpp, PlasmaSymAbs.cpp, CallGraph.cpp
#
# Template impl in headers/.tpp; explicit instantiations in corresponding lib dirs.

set(PLASMA_SOURCES
  # Call graph (interprocedural)
  CallGraph.cpp
  # Log
  Log/PlasmaLogger.cpp
  # Caches
  Caches/ProcedureResourceCache.cpp
  Caches/StarDagCache.cpp
  Caches/TopsortCache.cpp
  # Cfg
  Cfg/Transition.cpp
  # Domain (Core / Primitives / Numeric / Symbolic)
  Domain/Core/ProductDomain.cpp
  Domain/Primitives/IntervalValue.cpp
  Domain/Primitives/OctagonMatrix.cpp
  Domain/Primitives/PointerAbstractValue.cpp
  Domain/Primitives/ZoneMatrix.cpp
  Domain/Numeric/CongruenceDomain.cpp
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
  # Fluid (explicit instantiations)
  Fluid/Instances.cpp
  # Interpreter (explicit instantiations + WTO engine)
  Interpreter/Instances.cpp
  Interpreter/WtoInterpreter.cpp
  # Procedure (procedure graph + builder + resources)
  Procedure/ProcedureGraph.cpp
  Procedure/ProcedureGraphBuilder.cpp
  Procedure/ProcedureResources.cpp
  # RegexDag (explicit instantiations)
  RegexDag/Instances.cpp
  # Statistics
  Statistics/PlasmaStats.cpp
  # Storage (explicit instantiations)
  Storage/Instances.cpp
  # Summarizers (explicit instantiations)
  Summarizers/Instances.cpp
  # SymAbs (domain implementations)
  SymAbs/SymAbsCallSummarizer.cpp
  SymAbs/PlasmaSymAbsDomain.cpp
  # Worklist (explicit instantiations)
  Worklist/Instances.cpp
  # Checker (type-erased block checker, SymAbs checker, split domain TUs)
  Checker/NativeBlockChecker.cpp
  Checker/SymAbsPropertyChecker.cpp
  Checker/PropertyCheckerBasicDomains.cpp
  Checker/PropertyCheckerRelationalDomains.cpp
  Checker/PropertyCheckerProductDomains.cpp
  # Root
  PropertyChecker.cpp
  Plasma.cpp
  PlasmaSymAbs.cpp
)

add_library(PlasmaAnalysis STATIC ${PLASMA_SOURCES})
target_link_libraries(PlasmaAnalysis PUBLIC SymAbsAIAnalysis VerificationPreprocessLib)

install(TARGETS PlasmaAnalysis DESTINATION lib)

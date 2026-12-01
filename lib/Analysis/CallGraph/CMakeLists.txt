set(CanaryCallGraph_SOURCES
  CallGraph.cpp
  CallGraphBuilder.cpp
  Resolver.cpp
  VirtualCallUtils.cpp
  Resolvers/CHAResolver.cpp
  Resolvers/RTAResolver.cpp
  Resolvers/OTFResolver.cpp
  Resolvers/VTA/VTAResolver.cpp
  Resolvers/VTA/TypeAssignmentGraph.cpp
  Resolvers/VTA/TypePropagator.cpp
  Resolvers/FPA/FPAResolver.cpp
  Resolvers/FPA/Common.cpp
  Resolvers/FPA/CallGraphPass.cpp
  Resolvers/FPA/FLTAPass.cpp
  Resolvers/FPA/MLTAPass.cpp
  Resolvers/FPA/MLTAPassUtil.cpp
  Resolvers/FPA/MLTADFPass.cpp
  Resolvers/FPA/KELPPass.cpp
)
add_library(CanaryCallGraph STATIC ${CanaryCallGraph_SOURCES})
target_link_libraries(CanaryCallGraph CanaryTypeHierarchy CanaryLLVMUtils CanaryCFG)

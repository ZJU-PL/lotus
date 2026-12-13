add_lotus_test_suite(optimization_tests
  SOURCES
    OptimizationPassTest.cpp
  LINK_LIBS
    CanaryOptimizationScalar
    CanaryOptimizationIPO
    CanarySWPrefetching
    CanaryOptimizationPipeline
    CanaryPE
    CanaryShadowMemSSA
    SeaDsaAnalysis
    CanaryLLVMUtils
    LLVMPasses
)

if(APPLE)
  target_link_options(optimization_tests PRIVATE
    -Wl,-force_load,$<TARGET_FILE:CanaryPE>
  )
else()
  target_link_options(optimization_tests PRIVATE
    -Wl,--whole-archive $<TARGET_FILE:CanaryPE> -Wl,--no-whole-archive
  )
endif()

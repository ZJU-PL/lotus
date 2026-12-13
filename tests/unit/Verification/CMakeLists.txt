add_subdirectory(Plasma)

lotus_collect_test_sources(verification_tests
  FailureDirectedTrimmingTest.cpp
  VerificationTransformTest.cpp
  BooleanProgramFrontendTest.cpp
  SymAbsAIInterproceduralTest.cpp
  Mosaic/MosaicCHCParserTest.cpp
  Mosaic/MosaicPreprocessorTest.cpp
  DriverTest.cpp)

# Component and Plasma verification tests are linked into one binary.
add_lotus_collected_test_suite(verification_tests
  LINK_LIBS
    FailureDirectedTrimming
    VerificationTransform
    VerificationFrontend
    VerificationDriver
    MosaicVerification
    PlasmaAnalysis
    NPADataFlow
  TIMEOUT 900)

# Ensure static-archive DomainConstructor::Register initializers in
# SymAbsAIAnalysis are linked into verification_tests (matches lotus-verify-plasma).
if(APPLE)
  target_link_options(verification_tests PRIVATE
    "LINKER:-force_load,$<TARGET_FILE:SymAbsAIAnalysis>")
endif()

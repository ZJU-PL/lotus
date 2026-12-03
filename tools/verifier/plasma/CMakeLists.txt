# Plasma (Path-expression LLVM Abstract Static Machine) verifier tool

add_executable(lotus-verify-plasma
  lotus-verify-plasma.cpp
  PlasmaCliNativeBasic.cpp
  PlasmaCliNativeRelational.cpp
  PlasmaCliNativeProducts.cpp
)

target_link_libraries(lotus-verify-plasma PRIVATE
  PlasmaAnalysis
)

# Ensure static-archive DomainConstructor::Register initializers in
# SymAbsAIAnalysis are linked without pulling in every unused archive object.
if(APPLE)
  target_link_options(lotus-verify-plasma PRIVATE
    "LINKER:-force_load,$<TARGET_FILE:SymAbsAIAnalysis>")
endif()

install(TARGETS lotus-verify-plasma DESTINATION bin)

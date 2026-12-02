# Sifa (Symbolic Interpretation with Fluid Abstractions) verifier tool

add_executable(lotus-verify-sifa
  lotus-verify-sifa.cpp
  SifaCliNativeBasic.cpp
  SifaCliNativeRelational.cpp
  SifaCliNativeProducts.cpp
)

target_link_libraries(lotus-verify-sifa PRIVATE
  SifaAnalysis
)

# Ensure static-archive DomainConstructor::Register initializers in
# SymAbsAIAnalysis are linked without pulling in every unused archive object.
if(APPLE)
  target_link_options(lotus-verify-sifa PRIVATE
    "LINKER:-force_load,$<TARGET_FILE:SymAbsAIAnalysis>")
endif()

install(TARGETS lotus-verify-sifa DESTINATION bin)

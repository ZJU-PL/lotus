add_subdirectory(datalog)

# add_executable(lotus-solver-bags lotus-solver-bags.cpp)
# target_link_libraries(lotus-solver-bags PRIVATE LotusBags)
# install(TARGETS lotus-solver-bags RUNTIME DESTINATION bin)

add_executable(lotus-solver-sep lotus-solver-sep.cpp)
target_link_libraries(lotus-solver-sep PRIVATE LotusSeparationLogic)
install(TARGETS lotus-solver-sep RUNTIME DESTINATION bin)

if(LOTUS_ENABLE_OWL)
  set(LLVM_LINK_COMPONENTS
      LLVMSupport)

  add_executable(lotus-solver-owl lotus-solver-owl.cpp)
  target_link_libraries(lotus-solver-owl PRIVATE
      CanarySMT
      ${LLVM_LINK_COMPONENTS}
      ${Z3_LIBRARIES})
endif()

if(LOTUS_ENABLE_SMT_STABILIZER)
  add_executable(lotus-solver-smt-stabilizer lotus-solver-smt-stabilizer.cpp)
  target_link_libraries(lotus-solver-smt-stabilizer PRIVATE LotusSMTStabilizer)
  set_target_properties(lotus-solver-smt-stabilizer PROPERTIES
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF)
endif()

# TODO (maybe do not create independent binaries for slot and staub?)
# slot
# staub

add_library(LotusBags STATIC BagTheory.cpp BagSmt2.cpp)
target_link_libraries(LotusBags PUBLIC ${Z3_LIBRARIES})

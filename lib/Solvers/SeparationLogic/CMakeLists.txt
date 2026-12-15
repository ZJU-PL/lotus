add_library(LotusSeparationLogic STATIC
  SepTypes.cpp
  SepSolver.cpp
  SepZ3Bridge.cpp
  SepSmt2Parser.cpp
  SeparationLogic.cpp
)

target_link_libraries(LotusSeparationLogic PUBLIC
  ${Z3_LIBRARIES}
)

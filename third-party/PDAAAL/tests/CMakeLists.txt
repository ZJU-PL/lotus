function(pdaaal_add_test test_name)
  add_executable(${test_name} "${test_name}.cpp")

  set_target_properties(${test_name} PROPERTIES
    CXX_EXTENSIONS OFF
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
  )

  target_compile_features(${test_name} PRIVATE cxx_std_17)

  target_compile_options(${test_name} PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4>
    $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
  )

  if(PDAAAL_ENABLE_ASAN)
    target_compile_options(${test_name} PRIVATE -fno-omit-frame-pointer -fsanitize=address)
    target_link_options(${test_name} PRIVATE -fsanitize=address)
  endif()

  target_link_libraries(${test_name} PRIVATE
    pdaaal::pdaaal
    Boost::unit_test_framework
  )

  get_target_property(_boost_utf_type Boost::unit_test_framework TYPE)
  if(_boost_utf_type STREQUAL "SHARED_LIBRARY")
    target_compile_definitions(${test_name} PRIVATE BOOST_TEST_DYN_LINK)
  endif()

  add_test(NAME ${test_name} COMMAND ${test_name})
endfunction()

set(PDAAAL_LIBRARY_TESTS
  AutomatonPathTest
  FutSetTest
  NFAParserTest
  NFATest
  PAutomatonTest
  PDAFactoryTest
  PDATest
  ParsingPDAFactoryTest
  ReducerTest
  SolverTest
  WeightTest
)

foreach(test_name IN LISTS PDAAAL_LIBRARY_TESTS)
  pdaaal_add_test(${test_name})
endforeach()

set(PDAAAL_CLI_TESTS
  ParserTest
  VerificationTest
)

foreach(test_name IN LISTS PDAAAL_CLI_TESTS)
  pdaaal_add_test(${test_name})
  target_include_directories(${test_name} PRIVATE "${PROJECT_SOURCE_DIR}/tools")
endforeach()

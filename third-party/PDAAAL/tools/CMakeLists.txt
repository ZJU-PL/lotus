if(DEFINED ENV{GITHUB_SHA})
  set(PDAAAL_GIT_HASH "$ENV{GITHUB_SHA}")
else()
  find_package(Git QUIET)
  if(GIT_FOUND)
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" rev-parse HEAD
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
      OUTPUT_VARIABLE PDAAAL_GIT_HASH
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
      RESULT_VARIABLE _git_rev_parse_result
    )
    if(NOT _git_rev_parse_result EQUAL 0)
      set(PDAAAL_GIT_HASH "unknown")
    endif()
  else()
    set(PDAAAL_GIT_HASH "unknown")
  endif()
endif()

configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/Version.h.in"
  "${CMAKE_CURRENT_BINARY_DIR}/generated/Version.h"
  @ONLY
)

add_executable(pdaaal-cli
  main.cpp
  parsing/Parsing.cpp
)

set_target_properties(pdaaal-cli PROPERTIES
  OUTPUT_NAME pdaaal
  CXX_EXTENSIONS OFF
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

target_compile_features(pdaaal-cli PRIVATE cxx_std_17)

target_compile_options(pdaaal-cli PRIVATE
  $<$<CXX_COMPILER_ID:MSVC>:/W4>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
)

if(PDAAAL_ENABLE_ASAN)
  target_compile_options(pdaaal-cli PRIVATE -fno-omit-frame-pointer -fsanitize=address)
  target_link_options(pdaaal-cli PRIVATE -fsanitize=address)
endif()

target_include_directories(pdaaal-cli PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

target_link_libraries(pdaaal-cli PRIVATE
  pdaaal::pdaaal
  Boost::program_options
)

if(PDAAAL_INSTALL)
  install(TARGETS pdaaal-cli
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
  )
endif()

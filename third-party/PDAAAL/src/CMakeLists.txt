add_library(pdaaal
  AutomatonPath.cpp
  NFA.cpp
  internal/PAutomaton.cpp
  internal/PDA.cpp
  internal/Reducer.cpp
  parsing/NFAParser.cpp
  utils/SAXHandlerHelpers.cpp
)
add_library(pdaaal::pdaaal ALIAS pdaaal)

target_compile_features(pdaaal PUBLIC cxx_std_17)
set_target_properties(pdaaal PROPERTIES
  CXX_EXTENSIONS OFF
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

target_compile_options(pdaaal PRIVATE
  $<$<CXX_COMPILER_ID:MSVC>:/W4>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra -Wpedantic>
)

if(PDAAAL_ENABLE_ASAN)
  target_compile_options(pdaaal PUBLIC -fno-omit-frame-pointer -fsanitize=address)
  target_link_options(pdaaal PUBLIC -fsanitize=address)
endif()

target_include_directories(pdaaal PUBLIC
  $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)

target_link_libraries(pdaaal PUBLIC
  Boost::headers
  ptrie
  ${PDAAAL_PEGTL_TARGET}
  absl::hash
  nlohmann_json::nlohmann_json
)

if(PDAAAL_INSTALL)
  include(CMakePackageConfigHelpers)

  install(DIRECTORY "${PROJECT_SOURCE_DIR}/include/pdaaal"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )

  install(TARGETS pdaaal
    EXPORT pdaaal-targets
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    INCLUDES DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
  )

  install(EXPORT pdaaal-targets
    FILE pdaaal-targets.cmake
    NAMESPACE pdaaal::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/pdaaal"
  )

  configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/pdaaal-config.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/pdaaal-config.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/pdaaal"
  )

  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/pdaaal-config-version.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
  )

  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/pdaaal-config.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/pdaaal-config-version.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/pdaaal"
  )
endif()

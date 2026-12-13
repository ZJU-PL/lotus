cmake_minimum_required(VERSION 3.18)

if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
if(POLICY CMP0167)
  cmake_policy(SET CMP0167 NEW)
endif()

project(pdaaal VERSION 1.1.0 LANGUAGES CXX)

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(PDAAAL_IS_TOP_LEVEL ON)
else()
  set(PDAAAL_IS_TOP_LEVEL OFF)
endif()

if(PDAAAL_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Choose the type of build." FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

option(PDAAAL_BUILD_CLI "Build the standalone pdaaal CLI tool" ${PDAAAL_IS_TOP_LEVEL})
option(PDAAAL_BUILD_TESTS "Build PDAAAL unit tests" ${PDAAAL_IS_TOP_LEVEL})
option(PDAAAL_FETCH_DEPENDENCIES "Fetch missing third-party dependencies via FetchContent" ON)
option(PDAAAL_ENABLE_ASAN "Enable AddressSanitizer instrumentation" OFF)
option(PDAAAL_INSTALL "Generate install rules for PDAAAL" ${PDAAAL_IS_TOP_LEVEL})

include(GNUInstallDirs)

if(PDAAAL_IS_TOP_LEVEL)
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

set(_pdaaal_boost_components)
if(PDAAAL_BUILD_CLI)
  list(APPEND _pdaaal_boost_components program_options)
endif()
if(PDAAAL_BUILD_TESTS)
  list(APPEND _pdaaal_boost_components unit_test_framework)
endif()

if(_pdaaal_boost_components)
  find_package(Boost 1.70 REQUIRED COMPONENTS ${_pdaaal_boost_components})
elseif(NOT TARGET Boost::headers)
  find_package(Boost 1.70 REQUIRED)
endif()

include(FetchContent)

find_package(ptrie QUIET)
if(NOT TARGET ptrie)
  if(NOT PDAAAL_FETCH_DEPENDENCIES)
    message(FATAL_ERROR "ptrie not found and PDAAAL_FETCH_DEPENDENCIES is OFF")
  endif()
  FetchContent_Declare(
    ptrie
    GIT_REPOSITORY https://github.com/petergjoel/ptrie.git
    GIT_TAG f45e1a39524a95a28684aa75b169afa476ac025c
  )
  FetchContent_MakeAvailable(ptrie)
endif()

find_package(pegtl CONFIG QUIET)
if(NOT TARGET taocpp::pegtl AND NOT TARGET pegtl)
  if(NOT PDAAAL_FETCH_DEPENDENCIES)
    message(FATAL_ERROR "PEGTL not found and PDAAAL_FETCH_DEPENDENCIES is OFF")
  endif()
  set(PEGTL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(PEGTL_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    pegtl
    URL https://github.com/taocpp/PEGTL/archive/refs/tags/3.2.5.tar.gz
    URL_HASH SHA512=e531eaeef614d822e4bddbc6662fbe116cc1536fa308109f28ce5433607e6102f4e754a31094f9c349e4319914da6c83450dd2e8fa10dcfc3eee5a5dca547c14
  )
  FetchContent_MakeAvailable(pegtl)
endif()

if(TARGET taocpp::pegtl)
  set(PDAAAL_PEGTL_TARGET taocpp::pegtl)
else()
  set(PDAAAL_PEGTL_TARGET pegtl)
endif()

find_package(absl CONFIG QUIET)
if(NOT TARGET absl::hash)
  if(NOT PDAAAL_FETCH_DEPENDENCIES)
    message(FATAL_ERROR "Abseil (absl::hash) not found and PDAAAL_FETCH_DEPENDENCIES is OFF")
  endif()
  set(ABSL_ENABLE_INSTALL ${PDAAAL_INSTALL} CACHE BOOL "" FORCE)
  set(ABSL_PROPAGATE_CXX_STD ON CACHE BOOL "" FORCE)
  set(ABSL_BUILD_TESTING OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    absl
    URL https://github.com/abseil/abseil-cpp/archive/refs/tags/20211102.0.tar.gz
    URL_HASH SHA512=fed68aa434c02ec6faa9d1c81f1ad35b60ec024b44957e2e0ac31e6075e385c06a3e1b616afeb4bb7c2413191fd7827d82e1f9f0796b52ed21fb2c41dd9031cf
  )
  FetchContent_MakeAvailable(absl)
endif()

find_package(nlohmann_json CONFIG QUIET)
if(NOT TARGET nlohmann_json::nlohmann_json)
  if(NOT PDAAAL_FETCH_DEPENDENCIES)
    message(FATAL_ERROR "nlohmann_json not found and PDAAAL_FETCH_DEPENDENCIES is OFF")
  endif()
  set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
  set(JSON_Install ${PDAAAL_INSTALL} CACHE BOOL "" FORCE)
  FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.10.5/json.tar.xz
    URL_HASH SHA512=feb7dbdd1f1b6318131821f55d1411f0435262601c65eca368ccf3418750fd6348a37a3cd9d0694b31ccacfc91d02fbbecf94af52429005f8898490a5233c37d
  )
  FetchContent_MakeAvailable(nlohmann_json)
endif()

add_subdirectory(src)

if(PDAAAL_BUILD_CLI)
  add_subdirectory(tools)
endif()

if(PDAAAL_BUILD_TESTS)
  include(CTest)
  add_subdirectory(tests)
endif()

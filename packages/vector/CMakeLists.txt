cmake_minimum_required(VERSION 3.16)
project(csilk_vector VERSION 2.1.1 LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(CSILK_BUILD_SHARED "Build shared csilk_vector library" OFF)
option(CSILK_BUILD_TESTS "Build csilk_vector unit tests" ON)
option(CSILK_BUILD_BENCHMARKS "Build csilk_vector benchmarks" OFF)

find_package(csilk 2.0.0 REQUIRED)
find_package(CURL REQUIRED)

if(MSVC)
  set(_csilk_vector_warn /W4)
else()
  set(_csilk_vector_warn -Wall -Wextra)
endif()

# ── Embedded HNSW sub-target (standalone: no CURL, no remote drivers) ──────
# Owns the HNSW graph engine, snapshot/mmap I/O, SIMD distance kernels and
# the embedded DB facades (new_embedded*, save_embedded, upsert/search/free
# dispatch). Downstream projects that only need the embedded backend link
# csilk_vector::hnsw and skip libcurl entirely.
set(CSILK_VECTOR_HNSW_SOURCES
    src/vector_hnsw.c
    src/vector_hnsw_io.c
    src/vector_simd.c
    src/vector_embedded.c
    src/hnsw_plugin.c
)

add_library(csilk_vector_hnsw STATIC ${CSILK_VECTOR_HNSW_SOURCES})
add_library(csilk_vector::hnsw ALIAS csilk_vector_hnsw)
set_target_properties(csilk_vector_hnsw PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    EXPORT_NAME hnsw
)
target_compile_features(csilk_vector_hnsw PUBLIC c_std_23)
target_compile_options(csilk_vector_hnsw PRIVATE ${_csilk_vector_warn})
target_include_directories(csilk_vector_hnsw PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(csilk_vector_hnsw PUBLIC csilk::runtime csilk::base)
if(UNIX)
  target_link_libraries(csilk_vector_hnsw PUBLIC m)
endif()

# ── Umbrella target: embedded HNSW + remote (qdrant/milvus) drivers ──────
set(CSILK_VECTOR_SOURCES
    src/vector.c
    src/milvus.c
    src/qdrant.c
)

add_library(csilk_vector STATIC ${CSILK_VECTOR_SOURCES})
add_library(csilk_vector::vector ALIAS csilk_vector)
set_target_properties(csilk_vector PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    EXPORT_NAME vector
)
target_compile_features(csilk_vector PUBLIC c_std_23)
target_compile_options(csilk_vector PRIVATE ${_csilk_vector_warn})
target_include_directories(csilk_vector PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(csilk_vector PUBLIC csilk_vector::hnsw CURL::libcurl)
if(UNIX)
  target_link_libraries(csilk_vector PUBLIC m)
endif()

set(_install_targets csilk_vector)
if(CSILK_BUILD_SHARED)
  add_library(csilk_vector_shared SHARED
      ${CSILK_VECTOR_HNSW_SOURCES}
      ${CSILK_VECTOR_SOURCES}
  )
  add_library(csilk_vector::vector_shared ALIAS csilk_vector_shared)
  set_target_properties(csilk_vector_shared PROPERTIES
      VERSION ${PROJECT_VERSION}
      SOVERSION 1
      EXPORT_NAME vector_shared
  )
  # On MSVC the import library of a DLL named csilk_vector would collide
  # with the static csilk_vector.lib, so keep the target name there.
  if(NOT MSVC)
    set_target_properties(csilk_vector_shared PROPERTIES OUTPUT_NAME csilk_vector)
  endif()
  target_compile_features(csilk_vector_shared PUBLIC c_std_23)
  target_compile_options(csilk_vector_shared PRIVATE ${_csilk_vector_warn})
  target_include_directories(csilk_vector_shared PUBLIC
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
      $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
      PRIVATE
      $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
  )
  target_link_libraries(csilk_vector_shared PUBLIC csilk::runtime csilk::base CURL::libcurl)
  if(UNIX)
    target_link_libraries(csilk_vector_shared PUBLIC m)
  endif()
  list(APPEND _install_targets csilk_vector_shared)
endif()

# Two export sets: the curl-free HNSW backend and the curl-dependent umbrella,
# so the package config can load csilk_vector::hnsw without libcurl.
install(TARGETS csilk_vector_hnsw
    EXPORT csilk_vector_hnsw-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(TARGETS ${_install_targets}
    EXPORT csilk_vector-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT csilk_vector_hnsw-targets
    NAMESPACE csilk_vector::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_vector
)
install(EXPORT csilk_vector-targets
    NAMESPACE csilk_vector::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_vector
)

configure_package_config_file(
    cmake/csilk_vector-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_vector-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_vector
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_vector-config-version.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_vector-config.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_vector-config-version.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_vector
)

configure_file(cmake/csilk-vector.pc.in ${CMAKE_CURRENT_BINARY_DIR}/csilk-vector.pc @ONLY)
configure_file(cmake/csilk-vector-hnsw.pc.in ${CMAKE_CURRENT_BINARY_DIR}/csilk-vector-hnsw.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/csilk-vector.pc
    ${CMAKE_CURRENT_BINARY_DIR}/csilk-vector-hnsw.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

if(CSILK_BUILD_TESTS)
  enable_testing()
  foreach(_t
      test_vector_db
      test_vector_simd
      test_vector_hnsw
      test_vector_db_embedded
      test_vector_milvus_qdrant_mock)
    add_executable(${_t} tests/${_t}.c)
    target_compile_features(${_t} PRIVATE c_std_23)
    target_compile_options(${_t} PRIVATE -Wall -Wextra -UNDEBUG)
    target_include_directories(${_t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    if(_t STREQUAL "test_vector_hnsw" OR _t STREQUAL "test_vector_db_embedded" OR _t STREQUAL "test_vector_simd")
      # Standalone proof: these exercise only the embedded backend and must
      # link the sub-target alone (no umbrella, no CURL).
      target_link_libraries(${_t} PRIVATE csilk_vector::hnsw)
    else()
      target_link_libraries(${_t} PRIVATE csilk_vector::vector)
    endif()
    add_test(NAME ${_t} COMMAND ${_t} WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    if(_t STREQUAL "test_vector_milvus_qdrant_mock")
      set_tests_properties(${_t} PROPERTIES TIMEOUT 60)
    endif()
  endforeach()
endif()

if(CSILK_BUILD_BENCHMARKS)
  add_executable(bench_hnsw benchmarks/bench_hnsw.c)
  target_compile_features(bench_hnsw PRIVATE c_std_23)
  target_compile_options(bench_hnsw PRIVATE -O2)
  target_include_directories(bench_hnsw PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(bench_hnsw PRIVATE csilk_vector::hnsw)
endif()

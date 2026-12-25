cmake_minimum_required(VERSION 3.24)
project(csilk_workflow VERSION 2.1.1 LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

option(CSILK_BUILD_SHARED "Build shared csilk_workflow library" OFF)
option(CSILK_BUILD_TESTS "Build csilk_workflow unit tests" ON)
option(CSILK_BUILD_EXAMPLES "Build csilk_workflow examples" OFF)
option(CSILK_WORKFLOW_UI_AUTO_REGISTER
       "Auto-register the workflow UI route (GET /workflow/ui) when the library loads" ON)
set(CSILK_WF_CLUSTER_MAX_BINDINGS "128" CACHE STRING
    "Default maximum active task bindings tracked in csilk_wf_cluster_sm_t (<=65536)")

find_package(csilk 2.0.0 REQUIRED)
if(NOT TARGET csilk::mq)
  message(FATAL_ERROR "csilk_workflow requires csilk built with -DCSILK_ENABLE_MQ=ON (or -DCSILK_BUILD_STABLE=ON)")
endif()
find_package(csilk_ai 2.1.0 REQUIRED)
find_package(csilk_vector 2.1.0 REQUIRED)
find_package(csilk_raft 2.1.0 REQUIRED)
find_package(Threads REQUIRED)
find_package(csilk_wasm 2.0.0 QUIET)

# Locate libyaml if csilk::yaml was not exported by the installed csilk package
if(NOT TARGET csilk::yaml)
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(YAML QUIET IMPORTED_TARGET yaml>=0.2.0)
  endif()
  if(TARGET PkgConfig::YAML)
    add_library(csilk_wf_yaml INTERFACE)
    target_link_libraries(csilk_wf_yaml INTERFACE PkgConfig::YAML)
  else()
    find_library(YAML_LIB NAMES yaml libyaml REQUIRED)
    find_path(YAML_INCLUDE_DIR yaml.h PATH_SUFFIXES yaml REQUIRED)
    add_library(csilk_wf_yaml INTERFACE)
    target_include_directories(csilk_wf_yaml INTERFACE "${YAML_INCLUDE_DIR}")
    target_link_libraries(csilk_wf_yaml INTERFACE "${YAML_LIB}")
  endif()
  set(_csilk_wf_yaml_target csilk_wf_yaml)
else()
  set(_csilk_wf_yaml_target csilk::yaml)
endif()

set(CSILK_WORKFLOW_CORE_SOURCES
    src/common/wal.c
    src/wf_ctx.c
    src/dag/wf_graph.c
    src/dag/wf_node.c
    src/dag/wf_run.c
    src/dag/wf_resume.c
    src/dag/workflow_loader.c
    src/dag/workflow_dsl.c
    src/dag/workflow_manager.c
    src/policy/wf_monitor.c
    src/policy/wf_trace.c
    src/policy/workflow_wal.c
    src/policy/workflow_debug.c
)
set(CSILK_WORKFLOW_AGENT_SOURCES
    src/agent/wf_ai_utils.c
    src/agent/wf_ai_nodes.c
    src/agent/wf_ai_agents.c
    src/agent/wf_ai_react_loop.c
    src/agent/skill.c
    src/agent/skill_remote.c
    src/agent/skill_exec.c
    src/agent/wf_tools.c
)
set(CSILK_WORKFLOW_GRID_SOURCES
    src/grid/wf_grid.c
    src/grid/wf_cluster_sm.c
    src/grid/wf_distributed.c
)

# --- Domain sub-targets ----------------------------------------------------
#
# The package builds three domain libraries plus a convenience umbrella:
#
#   csilk_workflow::core    DAG engine, DSL/loader, persistence, tracing, UI
#   csilk_workflow::agent   ReAct loop, agent nodes, skills, tool registry
#   csilk_workflow::grid    work-stealing grid, Raft cluster state machine
#   csilk_workflow::workflow INTERFACE umbrella linking all three
#
# Downstream projects keep linking csilk_workflow::workflow; link the
# sub-targets directly to pull in only the domains they use.

add_library(csilk_workflow_core STATIC ${CSILK_WORKFLOW_CORE_SOURCES})
add_library(csilk_workflow::core ALIAS csilk_workflow_core)
set_target_properties(csilk_workflow_core PROPERTIES
    OUTPUT_NAME csilk_workflow_core
    POSITION_INDEPENDENT_CODE ON
    EXPORT_NAME core
)
target_compile_features(csilk_workflow_core PUBLIC c_std_23)
target_compile_options(csilk_workflow_core PRIVATE $<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra>)
if(CSILK_WORKFLOW_UI_AUTO_REGISTER)
  target_compile_definitions(csilk_workflow_core PRIVATE CSILK_WORKFLOW_UI_AUTO_REGISTER=1)
endif()
target_include_directories(csilk_workflow_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(csilk_workflow_core PUBLIC
    csilk::app
    csilk::http
    csilk::runtime
    csilk::base
    csilk::mq
    Threads::Threads
)
target_link_libraries(csilk_workflow_core PRIVATE ${_csilk_wf_yaml_target})
if(UNIX)
  target_link_libraries(csilk_workflow_core PUBLIC m)
endif()

add_library(csilk_workflow_agent STATIC ${CSILK_WORKFLOW_AGENT_SOURCES})
add_library(csilk_workflow::agent ALIAS csilk_workflow_agent)
set_target_properties(csilk_workflow_agent PROPERTIES
    OUTPUT_NAME csilk_workflow_agent
    POSITION_INDEPENDENT_CODE ON
    EXPORT_NAME agent
)
target_compile_features(csilk_workflow_agent PUBLIC c_std_23)
target_compile_options(csilk_workflow_agent PRIVATE $<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra>)
# Compile the seccomp/namespace skill sandbox on Linux (skill_exec.c checks
# for the kernel headers itself) so CSILK_SKILL_SANDBOX_* flags are enforced.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_compile_definitions(csilk_workflow_agent PRIVATE CSILK_HAS_SECCOMP_SANDBOX=1)
endif()
target_include_directories(csilk_workflow_agent PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(csilk_workflow_agent PUBLIC
    csilk_workflow::core
    csilk_ai::ai
    csilk_vector::vector
    csilk::mq
)

add_library(csilk_workflow_grid STATIC ${CSILK_WORKFLOW_GRID_SOURCES})
add_library(csilk_workflow::grid ALIAS csilk_workflow_grid)
set_target_properties(csilk_workflow_grid PROPERTIES
    OUTPUT_NAME csilk_workflow_grid
    POSITION_INDEPENDENT_CODE ON
    EXPORT_NAME grid
)
target_compile_features(csilk_workflow_grid PUBLIC c_std_23)
target_compile_options(csilk_workflow_grid PRIVATE $<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra>)
target_compile_definitions(csilk_workflow_grid PRIVATE
    CSILK_WF_CLUSTER_MAX_BINDINGS=${CSILK_WF_CLUSTER_MAX_BINDINGS}
)
target_include_directories(csilk_workflow_grid PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
)
target_link_libraries(csilk_workflow_grid PUBLIC
    csilk_workflow::core
    csilk_raft::raft
    csilk::mq
)

# --- Umbrella target (keeps the historical csilk_workflow::workflow name) ---
add_library(csilk_workflow INTERFACE)
add_library(csilk_workflow::workflow ALIAS csilk_workflow)
set_target_properties(csilk_workflow PROPERTIES EXPORT_NAME workflow)
#
# The agent and grid domains auto-register loader type resolvers / cluster
# state via GCC/Clang constructors. In static (archive) consumption those
# objects are dead-stripped unless forced in, so the umbrella links them
# whole-archive — mirroring csilk's WHOLE_ARCHIVE pattern for openapi.
target_link_libraries(csilk_workflow INTERFACE
    csilk_workflow::core
    $<LINK_LIBRARY:WHOLE_ARCHIVE,csilk_workflow::agent>
    $<LINK_LIBRARY:WHOLE_ARCHIVE,csilk_workflow::grid>
)

set(_install_targets csilk_workflow csilk_workflow_core csilk_workflow_agent csilk_workflow_grid)
if(_csilk_wf_yaml_target STREQUAL "csilk_wf_yaml")
  list(APPEND _install_targets csilk_wf_yaml)
endif()

if(CSILK_BUILD_SHARED)
  add_library(csilk_workflow_shared SHARED src/csilk_workflow_shared_stub.c)
  add_library(csilk_workflow::workflow_shared ALIAS csilk_workflow_shared)
  set_target_properties(csilk_workflow_shared PROPERTIES
      OUTPUT_NAME csilk_workflow
      VERSION ${PROJECT_VERSION}
      SOVERSION 1
      EXPORT_NAME workflow_shared
  )
  target_compile_features(csilk_workflow_shared PUBLIC c_std_23)
  # Single .so embedding all three domain archives (stable soname surface).
  target_link_libraries(csilk_workflow_shared PRIVATE
      $<LINK_LIBRARY:WHOLE_ARCHIVE,csilk_workflow_core>
      $<LINK_LIBRARY:WHOLE_ARCHIVE,csilk_workflow_agent>
      $<LINK_LIBRARY:WHOLE_ARCHIVE,csilk_workflow_grid>
      ${_csilk_wf_yaml_target}
  )
  target_link_libraries(csilk_workflow_shared PUBLIC
      csilk::app
      csilk::http
      csilk::runtime
      csilk::base
      csilk::mq
      csilk_ai::ai
      csilk_vector::vector
      csilk_raft::raft
      Threads::Threads
  )
  if(UNIX)
    target_link_libraries(csilk_workflow_shared PUBLIC m)
  endif()
  list(APPEND _install_targets csilk_workflow_shared)
endif()

install(TARGETS ${_install_targets}
    EXPORT csilk_workflow-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES share/csilk/workflow_ui.html
    DESTINATION ${CMAKE_INSTALL_DATADIR}/csilk
)
install(EXPORT csilk_workflow-targets
    NAMESPACE csilk_workflow::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_workflow
)

configure_package_config_file(
    cmake/csilk_workflow-config.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_workflow-config.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_workflow
)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_workflow-config-version.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_workflow-config.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/csilk_workflow-config-version.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/csilk_workflow
)

configure_file(cmake/csilk-workflow.pc.in ${CMAKE_CURRENT_BINARY_DIR}/csilk-workflow.pc @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/csilk-workflow.pc
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

if(CSILK_BUILD_TESTS)
  enable_testing()
  set(CSILK_WORKFLOW_TESTS
      test_workflow_agentic
      test_workflow_agent_engine
      test_workflow_agent_multi
      test_workflow_agent_hitl
      test_workflow_budget
      test_workflow_context
      test_workflow_control
      test_workflow_distributed
      test_workflow_dx
      test_workflow_exec
      test_workflow_filters
      test_workflow_graph
      test_workflow_interactive
      test_workflow_jsonpath
      test_workflow_lifecycle
      test_workflow_loader
      test_workflow_monitor
      test_workflow_parallel
      test_workflow_parallel_tools
      test_workflow_persistence
      test_workflow_retry
      test_workflow_schema
      test_workflow_streaming
      test_workflow_timeout
      test_workflow_tools
      test_workflow_tracing
      test_workflow_dsl
      test_workflow_hotreload
      test_wf_cluster_sm
      test_wf_wasm_node
      test_ai_react_loop
      test_agent_memory
      test_wf_tools_monitor
      test_wf_grid
      test_wf_grid_integration
      test_wf_grid_raft
      test_ai_skill
  )
  foreach(_t IN LISTS CSILK_WORKFLOW_TESTS)
    add_executable(${_t} tests/${_t}.c)
    target_compile_features(${_t} PRIVATE c_std_23)
    target_compile_options(${_t} PRIVATE $<$<NOT:$<C_COMPILER_ID:MSVC>>:-Wall;-Wextra;-UNDEBUG>)
    target_include_directories(${_t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${_t} PRIVATE csilk_workflow::workflow)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_compile_definitions(${_t} PRIVATE CSILK_HAS_SECCOMP_SANDBOX=1)
    endif()
    if(_t STREQUAL "test_wf_wasm_node" AND TARGET csilk_wasm::wasm)
      target_compile_definitions(${_t} PRIVATE CSILK_HAS_WASM=1)
      target_link_libraries(${_t} PRIVATE csilk_wasm::wasm)
    endif()
    add_test(NAME ${_t} COMMAND ${_t} WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    if(_t STREQUAL "test_agent_memory")
      set_tests_properties(${_t} PROPERTIES TIMEOUT 60)
    endif()
  endforeach()
endif()

if(CSILK_BUILD_EXAMPLES)
  foreach(_ex example_ai_workflow example_workflow_ui)
    add_executable(${_ex} examples/${_ex}.c)
    target_compile_features(${_ex} PRIVATE c_std_23)
    target_link_libraries(${_ex} PRIVATE csilk_workflow::workflow)
  endforeach()
endif()

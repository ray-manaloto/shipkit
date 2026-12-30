include(CMakeDependentOption)

# LLVM can find its own libc++ even when the Linux loader has no entry for it.
# Use the compiler's search order for build targets only.
if(
  PROJECT_IS_TOP_LEVEL
  AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
  AND SHIPKIT_COMPILER STREQUAL "clang23"
)
  find_path(
    _shipkit_libcxx_dir
    NAMES libc++.so.1
    PATHS ${CMAKE_CXX_IMPLICIT_LINK_DIRECTORIES}
    NO_DEFAULT_PATH
    NO_CACHE
  )
  if(_shipkit_libcxx_dir)
    list(APPEND CMAKE_BUILD_RPATH "${_shipkit_libcxx_dir}")
  endif()
endif()

if(PROJECT_IS_TOP_LEVEL)
  cmake_dependent_option(
    shipkit_DEVELOPER_MODE
    "Enable developer mode"
    ON
    "PROJECT_IS_TOP_LEVEL"
    OFF
  )

  option(SHIPKIT_XRAY "Trace worktree classification with LLVM XRay" OFF)
  if(SHIPKIT_XRAY)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT SHIPKIT_COMPILER STREQUAL "clang23")
      message(FATAL_ERROR "Shipkit XRay profiling requires Clang 23 on Linux")
    endif()
    # A child traced between fork and exec can flush a copy of the parent's XRay buffer.
    set_property(
      SOURCE src/lib/worktree.cpp
      APPEND
      PROPERTY COMPILE_OPTIONS -fxray-instrument -fxray-instruction-threshold=1
    )
    add_link_options(-fxray-instrument)
  endif()

  option(SHIPKIT_BUILD_METRICS "Measure compile, link and test commands" OFF)
  if(SHIPKIT_BUILD_METRICS)
    if(CMAKE_VERSION VERSION_LESS 4.5)
      message(FATAL_ERROR "Build metrics require CMake 4.5 or newer for process metrics")
    endif()
    # Index once so the test step cannot replace the compile and link records.
    cmake_instrumentation(
      API_VERSION 1
      DATA_VERSION 1.2
      HOOKS postCMakeWorkflow
      OPTIONS trace processMetrics compileTrace
    )
    add_compile_options("$<$<COMPILE_LANG_AND_ID:CXX,Clang>:-ftime-trace>")
  endif()
endif()

set(warning_guard "")
if(NOT PROJECT_IS_TOP_LEVEL)
  option(
    shipkit_INCLUDES_WITH_SYSTEM
    "Use SYSTEM modifier for shipkit's includes, disabling warnings"
    ON
  )
  mark_as_advanced(shipkit_INCLUDES_WITH_SYSTEM)
  if(shipkit_INCLUDES_WITH_SYSTEM)
    set(warning_guard SYSTEM)
  endif()
endif()

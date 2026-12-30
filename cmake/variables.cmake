include(CMakeDependentOption)

if(PROJECT_IS_TOP_LEVEL)
  cmake_dependent_option(
    shipkit_DEVELOPER_MODE
    "Enable developer mode"
    ON
    "PROJECT_IS_TOP_LEVEL"
    OFF
  )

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

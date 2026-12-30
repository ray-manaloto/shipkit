include(CMakeDependentOption)

if(PROJECT_IS_TOP_LEVEL)
  cmake_dependent_option(
    shipkit_DEVELOPER_MODE
    "Enable developer mode"
    ON
    "PROJECT_IS_TOP_LEVEL"
    OFF
  )

  option(SHIPKIT_XRAY "Instrument Shipkit for LLVM XRay tracing" OFF)
  if(SHIPKIT_XRAY)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT SHIPKIT_COMPILER STREQUAL "clang23")
      message(FATAL_ERROR "Shipkit XRay profiling requires Clang 23 on Linux")
    endif()
    add_compile_options(-fxray-instrument -fxray-instruction-threshold=1)
    add_link_options(-fxray-instrument)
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

include(CMakeDependentOption)

if(PROJECT_IS_TOP_LEVEL)
  cmake_dependent_option(
    shipkit_DEVELOPER_MODE
    "Enable developer mode"
    ON
    "PROJECT_IS_TOP_LEVEL"
    OFF
  )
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

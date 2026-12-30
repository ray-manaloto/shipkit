find_package(ut CONFIG REQUIRED)

add_executable(shipkit-tests unit_tests.cpp)
target_compile_features(shipkit-tests PRIVATE cxx_std_26)
target_link_libraries(shipkit-tests PRIVATE shipkit::shipkit ut::ut)
target_compile_options(
  shipkit-tests
  PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
)

add_test(NAME shipkit-tests COMMAND shipkit-tests)
add_test(
  NAME shipkit-vcpkg-upgrade
  COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg-upgrade.cmake"
)
set_tests_properties(shipkit-vcpkg-upgrade PROPERTIES TIMEOUT 60)

find_program(HERDR_CLI hc)
find_program(BETTERLEAKS_CLI betterleaks)
find_package(Python3 QUIET COMPONENTS Interpreter)
if(HERDR_CLI AND BETTERLEAKS_CLI AND Python3_Interpreter_FOUND)
  add_test(
    NAME shipkit-self-land
    COMMAND
      "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/self_land.py"
      "$<TARGET_FILE:shipkit>" "${HERDR_CLI}" "${CMAKE_CXX_COMPILER}"
  )
  set_tests_properties(shipkit-self-land PROPERTIES TIMEOUT 75)
endif()

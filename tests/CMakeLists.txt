find_package(ut CONFIG REQUIRED)

add_executable(shipkit-tests unit_tests.cpp)
target_compile_features(shipkit-tests PRIVATE cxx_std_26)
target_link_libraries(shipkit-tests PRIVATE shipkit::shipkit ut::ut)
target_compile_options(
  shipkit-tests
  PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
)

add_test(NAME shipkit-tests COMMAND shipkit-tests)

find_program(HERDR_CLI hc)
find_program(BETTERLEAKS_CLI betterleaks)
find_package(Python3 QUIET COMPONENTS Interpreter)
find_program(GIT_CLI git)
if(Python3_Interpreter_FOUND AND GIT_CLI)
  add_test(
    NAME shipkit-vcpkg-upgrade
    COMMAND
      "${Python3_EXECUTABLE}" -I -B -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}" -p
      "test_*.py"
  )
  set_tests_properties(
    shipkit-vcpkg-upgrade
    PROPERTIES WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" TIMEOUT 60
  )
endif()
if(HERDR_CLI AND BETTERLEAKS_CLI AND Python3_Interpreter_FOUND)
  add_test(
    NAME shipkit-self-land
    COMMAND
      "${Python3_EXECUTABLE}" -I -B "${CMAKE_CURRENT_SOURCE_DIR}/self_land.py"
      "$<TARGET_FILE:shipkit>" "${HERDR_CLI}" "${CMAKE_CXX_COMPILER}"
  )
  set_tests_properties(shipkit-self-land PROPERTIES TIMEOUT 75)
endif()

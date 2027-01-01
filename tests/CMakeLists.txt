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

# The program itself, also where the self-landing test lacks its tools. The audit only reads, and / is no repository.
add_test(NAME shipkit-version COMMAND shipkit --version)
add_test(NAME shipkit-refusal COMMAND shipkit worktree audit)
set_tests_properties(
  shipkit-refusal
  PROPERTIES
    WORKING_DIRECTORY /
    PASS_REGULAR_EXPRESSION "git worktree list --porcelain"
    FAIL_REGULAR_EXPRESSION "Sanitizer;runtime error:"
)

if(SHIPKIT_SANITIZER STREQUAL "rtsan")
  add_executable(shipkit-realtime realtime.cpp)
  target_link_libraries(shipkit-realtime PRIVATE shipkit::shipkit)
  add_test(NAME realtime-slug COMMAND shipkit-realtime task-2 slug/invalid)
  add_test(NAME realtime-must-detect COMMAND shipkit-realtime --lock)
  set_tests_properties(
    realtime-must-detect
    PROPERTIES
      PASS_REGULAR_EXPRESSION
        "RealtimeSanitizer: unsafe-library-call[\r\n]+Intercepted call to real-time unsafe function .pthread_mutex_lock."
  )
endif()

if(
  PROJECT_IS_TOP_LEVEL
  AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
  AND SHIPKIT_COMPILER STREQUAL "clang23"
  AND NOT CMAKE_CROSSCOMPILING
)
  find_program(_shipkit_loader NAMES ld.so NO_CACHE)
  if(_shipkit_loader)
    add_test(
      NAME shipkit-clang23-loader
      COMMAND "${_shipkit_loader}" --inhibit-cache "$<TARGET_FILE:shipkit>" --version
    )
    set_tests_properties(
      shipkit-clang23-loader
      PROPERTIES ENVIRONMENT_MODIFICATION "LD_LIBRARY_PATH=unset:;LD_PRELOAD=unset:"
    )
  endif()
endif()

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
  # SIGTERM first, so that the test can stop its private Herdr server.
  set_tests_properties(
    shipkit-self-land
    PROPERTIES TIMEOUT 75 TIMEOUT_SIGNAL_NAME SIGTERM TIMEOUT_SIGNAL_GRACE_PERIOD 10
  )
endif()

# A tiny project with one planted fault at a time (FAULT). It proves that the C++ check catches each of them.
cmake_minimum_required(VERSION 3.31)
project(check-faults LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

if(CHECK STREQUAL "coverage")
  add_executable(faults covered/covered.cpp)
  add_library(library STATIC inactive/inactive.cpp hidden/hidden.cpp)
  set(_flags --coverage)
else()
  find_package(Threads REQUIRED)
  add_executable(faults sanitized/faults.cpp)
  add_library(library STATIC sanitized/library.cpp)
  target_link_libraries(faults PRIVATE Threads::Threads)
  if(CHECK STREQUAL "tsan")
    set(_flags -fsanitize=thread)
  elseif(FAULT STREQUAL "address-only")
    set(_flags -fsanitize=address)
  else()
    set(_flags -fsanitize=address,undefined -fno-sanitize-recover=undefined)
  endif()
endif()
target_link_libraries(faults PRIVATE library)
if(NOT FAULT STREQUAL "uninstrumented")
  target_compile_options(faults PRIVATE ${_flags})
  target_link_options(faults PRIVATE ${_flags})
  if(NOT FAULT STREQUAL "plain-library")
    target_compile_options(library PRIVATE ${_flags})
  endif()
endif()
if(FAULT STREQUAL "unity")
  set_target_properties(library PROPERTIES UNITY_BUILD ON COMPILE_OPTIONS "")
elseif(FAULT STREQUAL "no-null")
  target_compile_options(library PRIVATE -fno-sanitize=null)
elseif(FAULT STREQUAL "above")
  target_sources(library PRIVATE ../check-faults-above/above.cpp)
  set_source_files_properties(
    ../check-faults-above/above.cpp
    PROPERTIES COMPILE_OPTIONS -fno-sanitize=all
  )
elseif(FAULT STREQUAL "no-gcov")
  unset(COVERAGE_COMMAND CACHE)
elseif(FAULT STREQUAL "debug-map")
  target_compile_options(faults PRIVATE "-fdebug-prefix-map=${CMAKE_SOURCE_DIR}=.")
elseif(FAULT STREQUAL "runs-in-build")
  add_custom_command(TARGET faults POST_BUILD COMMAND faults)
endif()
if(FAULT STREQUAL "prefix-map")
  target_compile_options(faults PRIVATE "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=/elsewhere")
endif()

enable_testing()
if(FAULT STREQUAL "more-tests")
  # It exists only for a preset with this configuration and moves the numbers of all others.
  add_test(NAME debug-only CONFIGURATIONS Debug COMMAND "${CMAKE_COMMAND}" -E true)
endif()
if(NOT FAULT STREQUAL "no-test")
  if(FAULT STREQUAL "argument")
    add_test(NAME faults COMMAND "${CMAKE_COMMAND}" -E echo $<TARGET_FILE:faults>)
  elseif(FAULT STREQUAL "test-unset")
    add_test(
      NAME faults
      COMMAND "${CMAKE_COMMAND}" -E env --unset=ASAN_OPTIONS $<TARGET_FILE:faults>
    )
  else()
    add_test(NAME faults COMMAND faults "${FAULT}")
  endif()
  set_tests_properties(faults PROPERTIES SKIP_RETURN_CODE 77)
endif()
if(FAULT STREQUAL "more-tests")
  add_test(NAME idle COMMAND faults skipped)
  set_tests_properties(idle PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME smoke COMMAND "${CMAKE_COMMAND}" -E true)
elseif(FAULT STREQUAL "skipped-options")
  # It runs, finds something, hides it and then counts as skipped.
  add_test(NAME idle COMMAND faults skipped-heap)
  set_tests_properties(
    idle
    PROPERTIES
      SKIP_RETURN_CODE 77
      ENVIRONMENT "ASAN_OPTIONS=abort_on_error=0:exitcode=77:log_path=${CMAKE_BINARY_DIR}/hidden"
  )
elseif(FAULT STREQUAL "twin")
  # Two tests with one name: the program is disabled, the other one passes.
  set_tests_properties(faults PROPERTIES DISABLED ON)
  file(
    WRITE "${CMAKE_BINARY_DIR}/twin/CMakeLists.txt"
    "add_test(NAME faults COMMAND \"${CMAKE_COMMAND}\" -E true)\n"
  )
  add_subdirectory("${CMAKE_BINARY_DIR}/twin" twin-build)
elseif(FAULT STREQUAL "other-program")
  # A program that no source of the repository explains.
  file(WRITE "${CMAKE_BINARY_DIR}/other.cpp" "int main() { return 0; }\n")
  add_executable(other "${CMAKE_BINARY_DIR}/other.cpp")
  add_test(NAME other COMMAND other)
endif()
if(FAULT STREQUAL "skipped")
  add_test(NAME smoke COMMAND "${CMAKE_COMMAND}" -E true)
elseif(FAULT STREQUAL "known-leak")
  set_tests_properties(
    faults
    PROPERTIES ENVIRONMENT "LSAN_OPTIONS=suppressions=${CMAKE_SOURCE_DIR}/known-leak.txt"
  )
elseif(FAULT STREQUAL "known-race")
  set_tests_properties(
    faults
    PROPERTIES
      ENVIRONMENT_MODIFICATION
        "TSAN_OPTIONS=path_list_prepend:suppressions=${CMAKE_SOURCE_DIR}/known-race.txt"
  )
elseif(FAULT STREQUAL "test-modification")
  set_tests_properties(
    faults
    PROPERTIES ENVIRONMENT_MODIFICATION "ASAN_OPTIONS=set:halt_on_error=1"
  )
elseif(FAULT STREQUAL "test-options")
  set_tests_properties(faults PROPERTIES ENVIRONMENT "ASAN_OPTIONS=halt_on_error=1")
endif()

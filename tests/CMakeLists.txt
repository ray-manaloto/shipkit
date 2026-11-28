find_package(ut CONFIG REQUIRED)

add_executable(shipkit-tests unit_tests.cpp)
target_compile_features(shipkit-tests PRIVATE cxx_std_26)
target_link_libraries(shipkit-tests PRIVATE shipkit::shipkit ut::ut)
target_compile_options(
  shipkit-tests
  PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
)

add_test(NAME shipkit-tests COMMAND shipkit-tests)

cmake_minimum_required(VERSION 3.31)

include(cmake/prelude.cmake)

project(shipkit VERSION 0.1.10 LANGUAGES CXX)

include(cmake/project-is-top-level.cmake)
include(cmake/variables.cmake)

find_package(CLI11 CONFIG REQUIRED)
find_package(glaze CONFIG REQUIRED)

add_library(
  shipkit-lib
  STATIC
  src/lib/agent_processes.cpp
  src/lib/config.cpp
  src/lib/git.cpp
  src/lib/github.cpp
  src/lib/herdr_tidy.cpp
  src/lib/learn.cpp
  src/lib/pr_land.cpp
  src/lib/pr_merged.cpp
  src/lib/pr_ship.cpp
  src/lib/process.cpp
  src/lib/pwf.cpp
  src/lib/worktree.cpp
)
add_library(shipkit::shipkit ALIAS shipkit-lib)
set_target_properties(shipkit-lib PROPERTIES OUTPUT_NAME shipkit)

target_compile_features(shipkit-lib PUBLIC cxx_std_26)
target_compile_definitions(shipkit-lib PUBLIC SHIPKIT_VERSION="${PROJECT_VERSION}")
target_include_directories(
  shipkit-lib
  ${warning_guard}
  PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include> $<INSTALL_INTERFACE:include>
)
target_link_libraries(shipkit-lib PUBLIC glaze::glaze)

if(shipkit_DEVELOPER_MODE)
  target_compile_options(
    shipkit-lib
    PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
  )
endif()

add_executable(shipkit src/cli/main.cpp)
target_compile_features(shipkit PRIVATE cxx_std_26)
target_link_libraries(shipkit PRIVATE shipkit::shipkit CLI11::CLI11)

if(shipkit_DEVELOPER_MODE)
  target_compile_options(
    shipkit
    PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
  )
endif()

include(GNUInstallDirs)
install(
  TARGETS shipkit-lib shipkit
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/shipkit DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

if(shipkit_DEVELOPER_MODE)
  include(cmake/dev-mode.cmake)
endif()

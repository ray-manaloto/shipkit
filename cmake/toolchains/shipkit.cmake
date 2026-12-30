# Toolchain for shipkit presets (cmake/presets/shipkit.json) and vcpkg triplets.
#
#   SHIPKIT_COMPILER       gcc16 | gcc14 | clang23 | appleclang | linux-gcc | linux-clang
#   SHIPKIT_SANITIZER      none | asan | tsan | rtsan
#   SHIPKIT_HARDENING      none | fast | extensive | debug
#   SHIPKIT_STATIC_STDLIB  OFF | ON (Linux static libstdc++/libgcc for portable release binaries)

include_guard(GLOBAL)

set(
  SHIPKIT_COMPILER
  "appleclang"
  CACHE STRING
  "Compiler: gcc16, gcc14, clang23, appleclang, linux-gcc, or linux-clang"
)
set(SHIPKIT_SANITIZER "none" CACHE STRING "Sanitizer: none, asan, tsan, or rtsan")
set(
  SHIPKIT_HARDENING
  "none"
  CACHE STRING
  "Standard library hardening: none, fast, extensive, or debug"
)
option(SHIPKIT_STATIC_STDLIB "Link libstdc++ and libgcc statically on Linux" OFF)

list(
  APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES
  SHIPKIT_COMPILER
  SHIPKIT_SANITIZER
  SHIPKIT_HARDENING
  SHIPKIT_STATIC_STDLIB
  SHIPKIT_PORT_BUILD
  CMAKE_OSX_DEPLOYMENT_TARGET
)

if(CMAKE_HOST_APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "15.0" CACHE STRING "Minimum macOS deployment target")
endif()

set(_shipkit_flags "")
set(_shipkit_cxx_only "")
set(_shipkit_link "")
set(_shipkit_libcxx OFF)

if(SHIPKIT_COMPILER STREQUAL "gcc16")
  set(_shipkit_cxx g++-16)
  set(_shipkit_c gcc-16)
elseif(SHIPKIT_COMPILER STREQUAL "gcc14")
  set(_shipkit_cxx g++-14)
  set(_shipkit_c gcc-14)
elseif(SHIPKIT_COMPILER STREQUAL "linux-gcc")
  set(_shipkit_cxx g++)
  set(_shipkit_c gcc)
elseif(SHIPKIT_COMPILER STREQUAL "clang23")
  set(_shipkit_cxx clang++)
  set(_shipkit_c clang)
  set(_shipkit_libcxx ON)
elseif(SHIPKIT_COMPILER STREQUAL "linux-clang")
  set(_shipkit_cxx clang++)
  set(_shipkit_c clang)
elseif(SHIPKIT_COMPILER STREQUAL "appleclang")
  set(_shipkit_cxx /usr/bin/clang++)
  set(_shipkit_c /usr/bin/clang)
else()
  message(FATAL_ERROR "Unsupported SHIPKIT_COMPILER '${SHIPKIT_COMPILER}'")
endif()

if(DEFINED ENV{SHIPKIT_CXX} AND NOT "$ENV{SHIPKIT_CXX}" STREQUAL "")
  set(_shipkit_cxx "$ENV{SHIPKIT_CXX}")
endif()
if(DEFINED ENV{SHIPKIT_CC} AND NOT "$ENV{SHIPKIT_CC}" STREQUAL "")
  set(_shipkit_c "$ENV{SHIPKIT_CC}")
endif()
if(NOT CMAKE_CXX_COMPILER)
  set(CMAKE_CXX_COMPILER "${_shipkit_cxx}")
endif()
if(NOT CMAKE_C_COMPILER)
  set(CMAKE_C_COMPILER "${_shipkit_c}")
endif()

if(NOT DEFINED CMAKE_CXX_STANDARD AND NOT SHIPKIT_PORT_BUILD)
  set(CMAKE_CXX_STANDARD 26)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
endif()

if(SHIPKIT_PORT_BUILD AND DEFINED VCPKG_TARGET_ARCHITECTURE)
  if(NOT DEFINED CMAKE_SYSTEM_PROCESSOR)
    if(VCPKG_TARGET_ARCHITECTURE STREQUAL "x64")
      set(CMAKE_SYSTEM_PROCESSOR x86_64 CACHE STRING "")
    elseif(VCPKG_TARGET_ARCHITECTURE STREQUAL "arm64" AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
      set(CMAKE_SYSTEM_PROCESSOR arm64 CACHE STRING "")
    elseif(VCPKG_TARGET_ARCHITECTURE STREQUAL "arm64")
      set(CMAKE_SYSTEM_PROCESSOR aarch64 CACHE STRING "")
    endif()
  endif()
  if(
    CMAKE_SYSTEM_NAME STREQUAL CMAKE_HOST_SYSTEM_NAME
    AND CMAKE_SYSTEM_PROCESSOR STREQUAL CMAKE_HOST_SYSTEM_PROCESSOR
  )
    set(CMAKE_CROSSCOMPILING OFF CACHE BOOL "")
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    list(APPEND _shipkit_flags -fPIC)
  endif()
endif()

if(_shipkit_libcxx)
  list(APPEND _shipkit_cxx_only -stdlib=libc++)
  list(APPEND _shipkit_link -stdlib=libc++)
endif()

if(SHIPKIT_HARDENING STREQUAL "none")
  if(_shipkit_libcxx)
    list(APPEND _shipkit_cxx_only -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE)
  endif()
elseif(SHIPKIT_HARDENING MATCHES "^(fast|extensive|debug)$")
  if(_shipkit_libcxx OR SHIPKIT_COMPILER STREQUAL "appleclang")
    string(TOUPPER "${SHIPKIT_HARDENING}" _shipkit_mode)
    list(APPEND _shipkit_cxx_only -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_${_shipkit_mode})
  else()
    list(APPEND _shipkit_cxx_only -D_GLIBCXX_ASSERTIONS)
  endif()
else()
  message(FATAL_ERROR "Unsupported SHIPKIT_HARDENING '${SHIPKIT_HARDENING}'")
endif()

if(SHIPKIT_SANITIZER STREQUAL "asan")
  list(
    APPEND _shipkit_flags
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
    -fno-sanitize-recover=undefined
  )
  list(APPEND _shipkit_link -fsanitize=address,undefined)
  if(
    SHIPKIT_PORT_BUILD
    AND
      (
        SHIPKIT_COMPILER STREQUAL "clang23"
        OR SHIPKIT_COMPILER STREQUAL "appleclang"
        OR SHIPKIT_COMPILER STREQUAL "linux-clang"
      )
  )
    list(APPEND _shipkit_flags -fno-sanitize=function)
  endif()
  if(SHIPKIT_COMPILER MATCHES "gcc")
    list(APPEND _shipkit_flags -fno-sanitize=null,nonnull-attribute,returns-nonnull-attribute)
  endif()
elseif(SHIPKIT_SANITIZER STREQUAL "tsan")
  if(SHIPKIT_COMPILER MATCHES "^gcc" AND CMAKE_HOST_APPLE)
    message(FATAL_ERROR "GCC on macOS has no ThreadSanitizer runtime")
  endif()
  list(APPEND _shipkit_flags -fsanitize=thread -fno-omit-frame-pointer)
  list(APPEND _shipkit_link -fsanitize=thread)
elseif(SHIPKIT_SANITIZER STREQUAL "rtsan")
  if(NOT SHIPKIT_COMPILER STREQUAL "clang23")
    message(FATAL_ERROR "Shipkit RealtimeSanitizer requires Clang 23")
  endif()
  list(APPEND _shipkit_flags -fsanitize=realtime -fno-omit-frame-pointer)
  list(APPEND _shipkit_link -fsanitize=realtime)
elseif(NOT SHIPKIT_SANITIZER STREQUAL "none")
  message(FATAL_ERROR "Unsupported SHIPKIT_SANITIZER '${SHIPKIT_SANITIZER}'")
endif()

if(
  SHIPKIT_STATIC_STDLIB
  AND
    (
      CMAKE_SYSTEM_NAME STREQUAL "Linux"
      OR (NOT CMAKE_SYSTEM_NAME AND CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    )
  AND NOT _shipkit_libcxx
  AND NOT SHIPKIT_PORT_BUILD
)
  list(APPEND _shipkit_link -static-libstdc++ -static-libgcc)
endif()

list(JOIN _shipkit_flags " " _shipkit_common)
list(JOIN _shipkit_cxx_only " " _shipkit_cxx_extra)
list(JOIN _shipkit_link " " _shipkit_link_flags)
string(STRIP "${_shipkit_common} ${_shipkit_cxx_extra}" CMAKE_CXX_FLAGS_INIT)
set(CMAKE_C_FLAGS_INIT "${_shipkit_common}")
foreach(_kind EXE SHARED MODULE)
  set(CMAKE_${_kind}_LINKER_FLAGS_INIT "${_shipkit_link_flags}")
endforeach()

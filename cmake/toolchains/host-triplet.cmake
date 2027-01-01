# Toolchain wrapper for gcc16-debug, clang23-debug and the presets in cmake/presets/checks.json: choose
# the vcpkg triplet of this host, <arch>-<os>-<SHIPKIT_COMPILER>[-<SHIPKIT_SANITIZER>], then load the
# vcpkg toolchain. Explicit per-platform presets (linux-x64-gcc16-debug, ...) set VCPKG_TARGET_TRIPLET
# themselves and keep using vcpkg.cmake directly.

include_guard(GLOBAL)

if(NOT DEFINED ENV{VCPKG_ROOT} OR "$ENV{VCPKG_ROOT}" STREQUAL "")
  message(
    FATAL_ERROR
    "VCPKG_ROOT is not set; run through mise or the dotfiles-v2 guest environment"
  )
endif()

if(NOT VCPKG_TARGET_TRIPLET)
  if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(arm64|ARM64|aarch64)$")
    set(_shipkit_arch arm64)
  elseif(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(_shipkit_arch x64)
  else()
    message(FATAL_ERROR "No shipkit triplet for host processor '${CMAKE_HOST_SYSTEM_PROCESSOR}'")
  endif()

  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    set(_shipkit_os osx)
  elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    set(_shipkit_os linux)
  else()
    message(FATAL_ERROR "No shipkit triplet for host system '${CMAKE_HOST_SYSTEM_NAME}'")
  endif()

  set(_shipkit_triplet "${_shipkit_arch}-${_shipkit_os}-${SHIPKIT_COMPILER}")
  if(SHIPKIT_SANITIZER MATCHES "^(asan|tsan)$")
    string(APPEND _shipkit_triplet "-${SHIPKIT_SANITIZER}")
  endif()
  set(VCPKG_TARGET_TRIPLET "${_shipkit_triplet}" CACHE STRING "vcpkg triplet for this host")
endif()

include("$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")

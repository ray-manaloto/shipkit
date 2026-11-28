include_guard(GLOBAL)

if(NOT DEFINED SHIPKIT_COMPILER OR NOT CMAKE_CXX_COMPILER_LOADED)
  return()
endif()

set(_id "${CMAKE_CXX_COMPILER_ID}")
set(_ver "${CMAKE_CXX_COMPILER_VERSION}")
set(_ok FALSE)
if(SHIPKIT_COMPILER STREQUAL "gcc16")
  if(_id STREQUAL "GNU" AND _ver VERSION_GREATER_EQUAL 16 AND _ver VERSION_LESS 17)
    set(_ok TRUE)
  endif()
  set(_want "GCC 16")
elseif(SHIPKIT_COMPILER STREQUAL "gcc14")
  if(_id STREQUAL "GNU" AND _ver VERSION_GREATER_EQUAL 14 AND _ver VERSION_LESS 15)
    set(_ok TRUE)
  endif()
  set(_want "GCC 14")
elseif(SHIPKIT_COMPILER STREQUAL "linux-gcc")
  if(_id STREQUAL "GNU" AND _ver VERSION_GREATER_EQUAL 14)
    set(_ok TRUE)
  endif()
  set(_want "GCC 14+")
elseif(SHIPKIT_COMPILER STREQUAL "clang23")
  if(_id STREQUAL "Clang" AND _ver VERSION_GREATER_EQUAL 23 AND _ver VERSION_LESS 24)
    set(_ok TRUE)
  endif()
  set(_want "LLVM Clang 23")
elseif(SHIPKIT_COMPILER STREQUAL "linux-clang")
  if(_id STREQUAL "Clang" AND _ver VERSION_GREATER_EQUAL 18)
    set(_ok TRUE)
  endif()
  set(_want "Clang 18+")
elseif(SHIPKIT_COMPILER STREQUAL "appleclang")
  if(_id STREQUAL "AppleClang")
    set(_ok TRUE)
  endif()
  set(_want "AppleClang")
endif()

if(NOT _ok)
  message(
    FATAL_ERROR
    "SHIPKIT_COMPILER=${SHIPKIT_COMPILER} expects ${_want}, but found ${_id} ${_ver} at ${CMAKE_CXX_COMPILER}"
  )
endif()

message(
  STATUS
  "shipkit: ${SHIPKIT_COMPILER} = ${_id} ${_ver} (${CMAKE_CXX_COMPILER}), "
  "sanitizer ${SHIPKIT_SANITIZER}, hardening ${SHIPKIT_HARDENING}, static_stdlib ${SHIPKIT_STATIC_STDLIB}"
)

set(VCPKG_TARGET_ARCHITECTURE arm64)
set(_shipkit_compiler clang23)
set(_shipkit_sanitizer asan)
include("${CMAKE_CURRENT_LIST_DIR}/common/linux.cmake")

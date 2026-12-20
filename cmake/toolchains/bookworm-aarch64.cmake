# SPDX-License-Identifier: MIT
# CMake toolchain for Debian Bookworm ARM64 / compat-flutter-v1 subengine.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)

if(NOT DEFINED OF_SYSROOT OR OF_SYSROOT STREQUAL "")
    if(DEFINED ENV{BOOKWORM_SYSROOT} AND NOT "$ENV{BOOKWORM_SYSROOT}" STREQUAL "")
        set(OF_SYSROOT "$ENV{BOOKWORM_SYSROOT}" CACHE PATH "Debian Bookworm arm64 sysroot")
    else()
        get_filename_component(_of_bw_sysroot "${CMAKE_CURRENT_LIST_DIR}/../../../build/bookworm-sysroot" ABSOLUTE)
        set(OF_SYSROOT "${_of_bw_sysroot}" CACHE PATH "Debian Bookworm arm64 sysroot")
    endif()
endif()

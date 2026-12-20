# SPDX-License-Identifier: MIT
# CMake toolchain for P5 / X3S / X3 stock firmware (AArch64 glibc <= 2.29 / 2.27).
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)

if(NOT DEFINED OF_SYSROOT OR OF_SYSROOT STREQUAL "")
    if(DEFINED ENV{P5_SYSROOT} AND NOT "$ENV{P5_SYSROOT}" STREQUAL "")
        set(OF_SYSROOT "$ENV{P5_SYSROOT}" CACHE PATH "P5/X3S/X3 sysroot")
    else()
        get_filename_component(_of_p5_sysroot "${CMAKE_CURRENT_LIST_DIR}/../../../build/p5-sysroot" ABSOLUTE)
        set(OF_SYSROOT "${_of_p5_sysroot}" CACHE PATH "P5/X3S/X3 sysroot")
    endif()
endif()

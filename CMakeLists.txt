# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
project(OpenFalcon LANGUAGES C CXX)

set(OF_PLATFORM "openpenos" CACHE STRING "Target OS platform: openpenos | youdao_stock | host")
set_property(CACHE OF_PLATFORM PROPERTY STRINGS openpenos youdao_stock host)

set(OF_BUILD_TARGET "miniapp_bin" CACHE STRING "Primary runtime artifact: miniapp_bin | libfalcon_so")
set_property(CACHE OF_BUILD_TARGET PROPERTY STRINGS miniapp_bin libfalcon_so)

set(OF_DISPLAY "wayland" CACHE STRING "Display backend: wayland | drm")
set_property(CACHE OF_DISPLAY PROPERTY STRINGS wayland drm)

option(OF_GLIBC_COMPAT_229 "Emit hidden shims for Buildroot glibc <= 2.29 / GLIBCXX <= 3.4.27" OFF)
set(OF_SYSROOT "" CACHE PATH "Explicit sysroot path for cross toolchains built without --with-sysroot")

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# Sysroot handling for cross compilers (e.g. Arch aarch64-linux-gnu-gcc without built-in sysroot)
set(OF_EXTRA_C_FLAGS "")
set(OF_EXTRA_CXX_FLAGS "")
set(OF_EXTRA_LD_FLAGS "")

if(OF_SYSROOT)
    execute_process(
        COMMAND ${CMAKE_CXX_COMPILER} -dumpfullversion
        OUTPUT_VARIABLE OF_GCC_VER
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    execute_process(
        COMMAND ${CMAKE_CXX_COMPILER} -dumpversion
        OUTPUT_VARIABLE OF_GCC_SHORT_VER
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    string(REGEX MATCH "^[0-9]+" OF_GCC_MAJOR "${OF_GCC_VER}")
    execute_process(
        COMMAND ${CMAKE_C_COMPILER} -print-file-name=include
        OUTPUT_VARIABLE OF_GCC_INC
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )

    set(OF_SYS_INC_FLAGS
        "-nostdinc"
        "-isystem" "${OF_GCC_INC}"
    )
    if(EXISTS "${OF_SYSROOT}/usr/include/aarch64-linux-gnu")
        list(APPEND OF_SYS_INC_FLAGS "-isystem" "${OF_SYSROOT}/usr/include/aarch64-linux-gnu")
    endif()
    list(APPEND OF_SYS_INC_FLAGS
        "-isystem" "${OF_SYSROOT}/usr/include"
        "-isystem" "${OF_SYSROOT}/usr/include/cairo"
    )

    set(OF_EXTRA_C_FLAGS ${OF_SYS_INC_FLAGS})
    set(OF_CXX_STDLIB_INCS "")
    foreach(CXX_VER_CAND "${OF_GCC_VER}" "${OF_GCC_SHORT_VER}" "${OF_GCC_MAJOR}")
        if(CXX_VER_CAND AND EXISTS "/usr/aarch64-linux-gnu/include/c++/${CXX_VER_CAND}")
            list(APPEND OF_CXX_STDLIB_INCS
                "-isystem" "/usr/aarch64-linux-gnu/include/c++/${CXX_VER_CAND}"
                "-isystem" "/usr/aarch64-linux-gnu/include/c++/${CXX_VER_CAND}/aarch64-linux-gnu"
            )
            break()
        endif()
    endforeach()
    set(OF_EXTRA_CXX_FLAGS
        "-nostdinc++"
        "-D_GLIBCXX_USE_CXX11_ABI=1"
        ${OF_CXX_STDLIB_INCS}
        ${OF_SYS_INC_FLAGS}
    )

    set(OF_LIB_DIRS "")
    foreach(CAND_DIR
        "${OF_SYSROOT}/usr/lib/aarch64-linux-gnu"
        "${OF_SYSROOT}/lib/aarch64-linux-gnu"
        "${OF_SYSROOT}/usr/lib"
        "${OF_SYSROOT}/lib")
        if(EXISTS "${CAND_DIR}")
            list(APPEND OF_LIB_DIRS "${CAND_DIR}")
        endif()
    endforeach()

    if(EXISTS "${OF_SYSROOT}/usr/lib/aarch64-linux-gnu/crt1.o")
        list(APPEND OF_EXTRA_LD_FLAGS "-B${OF_SYSROOT}/usr/lib/aarch64-linux-gnu")
    elseif(EXISTS "${OF_SYSROOT}/usr/lib/crt1.o")
        list(APPEND OF_EXTRA_LD_FLAGS "-B${OF_SYSROOT}/usr/lib")
    endif()

    string(REPLACE ";" ":" OF_RPATH_LINK "${OF_LIB_DIRS}")
    foreach(LD_DIR ${OF_LIB_DIRS})
        list(APPEND OF_EXTRA_LD_FLAGS "-L${LD_DIR}")
    endforeach()
    if(OF_RPATH_LINK)
        list(APPEND OF_EXTRA_LD_FLAGS "-Wl,-rpath-link,${OF_RPATH_LINK}")
    endif()
else()
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(HOST_DEPS QUIET cairo wayland-client libjpeg zlib)
        if(HOST_DEPS_INCLUDE_DIRS)
            foreach(INC_DIR ${HOST_DEPS_INCLUDE_DIRS})
                list(APPEND OF_EXTRA_C_FLAGS "-I${INC_DIR}")
                list(APPEND OF_EXTRA_CXX_FLAGS "-I${INC_DIR}")
            endforeach()
        endif()
    endif()
    if(EXISTS "/usr/include/cairo")
        list(APPEND OF_EXTRA_C_FLAGS "-I/usr/include/cairo")
        list(APPEND OF_EXTRA_CXX_FLAGS "-I/usr/include/cairo")
    endif()
endif()

string(JOIN " " OF_C_FLAGS_STR ${OF_EXTRA_C_FLAGS})
string(JOIN " " OF_CXX_FLAGS_STR ${OF_EXTRA_CXX_FLAGS})
string(JOIN " " OF_LD_FLAGS_STR ${OF_EXTRA_LD_FLAGS})

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2 -D_GNU_SOURCE -DCONFIG_VERSION=\\\"2025-09-13\\\" ${OF_C_FLAGS_STR}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -D_GNU_SOURCE -DCONFIG_VERSION=\\\"2025-09-13\\\" -Wno-invalid-offsetof ${OF_CXX_FLAGS_STR}")
set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${OF_LD_FLAGS_STR}")
set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} ${OF_LD_FLAGS_STR}")

if(OF_PLATFORM STREQUAL "youdao_stock")
    add_compile_definitions(OF_PLATFORM_YOUDAO_STOCK=1)
elseif(OF_PLATFORM STREQUAL "host")
    add_compile_definitions(OF_PLATFORM_HOST=1)
else()
    add_compile_definitions(OF_PLATFORM_OPENPENOS=1)
endif()

if(OF_BUILD_TARGET STREQUAL "libfalcon_so")
    add_compile_definitions(OF_TARGET_LIBFALCON_SO=1)
else()
    add_compile_definitions(OF_TARGET_MINIAPP_BIN=1)
endif()

if(OF_DISPLAY STREQUAL "drm")
    add_compile_definitions(OF_DISPLAY_DRM=1)
else()
    add_compile_definitions(OF_DISPLAY_WAYLAND=1)
endif()

set(OF_COMPAT_SRCS "")
if(OF_GLIBC_COMPAT_229)
    add_compile_definitions(OF_GLIBC_COMPAT_229=1)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -mno-outline-atomics")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-semantic-interposition -mno-outline-atomics")
    set(OF_COMPAT_SRCS src/platform/glibc_229_compat.cpp)
endif()

include_directories(
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer"
)

# 1. libquickjs.so
add_library(quickjs SHARED
    third_party/quickjs/quickjs.c
    third_party/quickjs/libregexp.c
    third_party/quickjs/libunicode.c
    third_party/quickjs/cutils.c
    third_party/quickjs/dtoa.c
    ${OF_COMPAT_SRCS}
)
set_target_properties(quickjs PROPERTIES OUTPUT_NAME "quickjs")
target_link_libraries(quickjs PRIVATE m dl pthread)

# 2. libJQuickBase.so
add_library(JQuickBase SHARED
    src/jquick_base/jquick_base.cpp
    ${OF_COMPAT_SRCS}
)
set_target_properties(JQuickBase PROPERTIES OUTPUT_NAME "JQuickBase")
target_link_libraries(JQuickBase PRIVATE quickjs pthread dl)

# 3. libjsapi_proxy.so
add_library(jsapi_proxy SHARED
    src/jsapi_proxy/jsapi_proxy.cpp
    src/jsapi_proxy/jq_object_tpl.cpp
    ${OF_COMPAT_SRCS}
)
set_target_properties(jsapi_proxy PROPERTIES OUTPUT_NAME "jsapi_proxy")
target_link_libraries(jsapi_proxy PRIVATE JQuickBase quickjs dl pthread)

# 4. Core runtime sources
set(OF_RUNTIME_SRCS
    src/abi/jquick_json.cpp
    src/abi/jquick_pkg_bridge.cpp
    src/layout/flexbox.cpp
    src/layout/richtext.cpp
    src/dom/dom_bindings.cpp
    src/ipc/pkg_manager.cpp
    src/jsapi/system_jsapis.cpp
    src/platform/stock_platform.cpp
    src/runtime/main.cpp
    ${OF_COMPAT_SRCS}
)

set(OF_DISPLAY_LIBS "")
if(OF_DISPLAY STREQUAL "wayland")
    list(APPEND OF_RUNTIME_SRCS
        src/renderer/xdg-shell-protocol.c
        src/renderer/wl_gles_renderer.cpp
        src/renderer/wl_cairo_window.cpp
    )
    list(APPEND OF_DISPLAY_LIBS wayland-egl EGL GLESv2 wayland-client cairo jpeg z)
endif()

set(OF_PLATFORM_LIBS "")
if(NOT OF_PLATFORM STREQUAL "youdao_stock")
    list(APPEND OF_RUNTIME_SRCS
        src/runtime/power_manager.cpp
        src/runtime/aid_client.cpp
        src/runtime/audio_player.cpp
    )
    list(APPEND OF_PLATFORM_LIBS asound)
endif()

if(OF_BUILD_TARGET STREQUAL "libfalcon_so")
    add_library(falcon SHARED ${OF_RUNTIME_SRCS})
    set_target_properties(falcon PROPERTIES OUTPUT_NAME "falcon")
    target_link_libraries(falcon PRIVATE
        jsapi_proxy JQuickBase quickjs
        ${OF_DISPLAY_LIBS} ${OF_PLATFORM_LIBS}
        dl pthread m
    )
else()
    add_executable(miniapp ${OF_RUNTIME_SRCS})
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64" OR OF_SYSROOT)
        set(OF_MULTIARCH "aarch64-linux-gnu")
    else()
        set(OF_MULTIARCH "x86_64-linux-gnu")
    endif()
    target_link_options(miniapp PRIVATE
        "-rdynamic"
        "-Wl,-rpath,\$ORIGIN/../lib/${OF_MULTIARCH}:\$ORIGIN"
    )
    target_link_libraries(miniapp PRIVATE
        jsapi_proxy JQuickBase quickjs
        ${OF_DISPLAY_LIBS} ${OF_PLATFORM_LIBS}
        dl pthread m
    )
endif()

# 5. miniapp_cli control utility
add_executable(miniapp_cli
    src/cli/miniapp_cli.cpp
    ${OF_COMPAT_SRCS}
)
target_link_libraries(miniapp_cli PRIVATE pthread)

# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
project(OpenFalcon LANGUAGES C CXX ASM)

set(OF_PLATFORM "openpenos" CACHE STRING "Target OS platform: openpenos | youdao_stock | host")
set_property(CACHE OF_PLATFORM PROPERTY STRINGS openpenos youdao_stock host)

set(OF_BUILD_TARGET "miniapp_bin" CACHE STRING "Primary runtime artifact: miniapp_bin | libfalcon_so")
set_property(CACHE OF_BUILD_TARGET PROPERTY STRINGS miniapp_bin libfalcon_so)

set(OF_DISPLAY "wayland" CACHE STRING "Display backend: wayland | kms | shm_proxy")
set_property(CACHE OF_DISPLAY PROPERTY STRINGS wayland kms shm_proxy)

option(OF_GLIBC_COMPAT_229 "Emit hidden shims for Buildroot glibc <= 2.29 / GLIBCXX <= 3.4.27" OFF)
option(OF_GLIBC_COMPAT_236 "Emit hidden shims for Buildroot glibc <= 2.36 / GLIBCXX <= 3.4.29" OFF)
option(OF_STATIC_CAIRO "Link Cairo/Pixman/FreeType statically with hidden visibility" OFF)
option(OF_USE_DRM "Enable libdrm KMS dumb-buffer scanout in kms_display.cpp" ON)
option(OF_USE_TSLIB "Enable tslib touchscreen filtering in kms_display.cpp" ON)
option(OF_USE_ASOUND "Enable libasound ALSA output in audio_player.cpp" ON)
option(OF_BUILD_FLUTTER_SUBENGINE "Build standalone flutter_subengine Sidecar binary only" OFF)
set(OF_SYSROOT "" CACHE PATH "Explicit sysroot path for cross toolchains built without --with-sysroot")
set(OF_DEPS_DIR "" CACHE PATH "Optional staging prefix for cross-compiled static deps & headers")
set(OF_DYNAMIC_LINKER "" CACHE STRING "Optional ELF PT_INTERP dynamic linker override (e.g. compat32 uClibc)")
set(OF_CUSTOM_RPATH "" CACHE STRING "Optional custom RPATH for standalone sub-engine binary")

set(OF_VERSION_STR "0.4.3-beta.31" CACHE STRING "OpenFalcon release version string")
add_compile_definitions(OF_VERSION_STRING="${OF_VERSION_STR}")

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

execute_process(
    COMMAND ${CMAKE_CXX_COMPILER} -dumpmachine
    OUTPUT_VARIABLE OF_COMPILER_TRIPLE
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(OF_COMPILER_TRIPLE MATCHES "^aarch64")
    set(OF_MULTIARCH "aarch64-linux-gnu")
elseif(OF_COMPILER_TRIPLE MATCHES "^arm.*gnueabihf")
    set(OF_MULTIARCH "arm-linux-gnueabihf")
elseif(OF_COMPILER_TRIPLE MATCHES "^arm")
    set(OF_MULTIARCH "arm-linux-gnu")
elseif(OF_COMPILER_TRIPLE MATCHES "^riscv64")
    set(OF_MULTIARCH "riscv64-linux-gnu")
else()
    set(OF_MULTIARCH "x86_64-linux-gnu")
endif()

# Sysroot handling for cross compilers (e.g. distro cross-gcc without built-in sysroot or standalone SDKs)
set(OF_EXTRA_C_FLAGS "")
set(OF_EXTRA_CXX_FLAGS "")
set(OF_EXTRA_LD_FLAGS "")

if(OF_SYSROOT AND OF_COMPILER_TRIPLE MATCHES "(uclibc|buildroot)")
    set(OF_EXTRA_C_FLAGS "--sysroot=${OF_SYSROOT}")
    set(OF_EXTRA_CXX_FLAGS "--sysroot=${OF_SYSROOT}")
    set(OF_EXTRA_LD_FLAGS
        "--sysroot=${OF_SYSROOT}"
        "-L${OF_SYSROOT}/usr/lib"
        "-L${OF_SYSROOT}/lib"
        "-Wl,-rpath-link,${OF_SYSROOT}/usr/lib:${OF_SYSROOT}/lib"
    )
elseif(OF_SYSROOT)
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
    get_filename_component(OF_TC_DIR1 "${OF_GCC_INC}" DIRECTORY)
    get_filename_component(OF_TC_DIR2 "${OF_TC_DIR1}" DIRECTORY)
    get_filename_component(OF_TC_DIR3 "${OF_TC_DIR2}" DIRECTORY)
    get_filename_component(OF_TC_DIR4 "${OF_TC_DIR3}" DIRECTORY)
    get_filename_component(OF_TOOLCHAIN_ROOT "${OF_TC_DIR4}" DIRECTORY)

    set(OF_SYS_INC_FLAGS
        "-nostdinc"
        "-isystem" "${OF_GCC_INC}"
    )
    if(EXISTS "${OF_SYSROOT}/usr/include/${OF_MULTIARCH}")
        list(APPEND OF_SYS_INC_FLAGS "-isystem" "${OF_SYSROOT}/usr/include/${OF_MULTIARCH}")
    endif()
    list(APPEND OF_SYS_INC_FLAGS
        "-isystem" "${OF_SYSROOT}/usr/include"
        "-isystem" "${OF_SYSROOT}/usr/include/cairo"
    )
    if(EXISTS "${OF_SYSROOT}/usr/include/freetype2")
        list(APPEND OF_SYS_INC_FLAGS "-isystem" "${OF_SYSROOT}/usr/include/freetype2")
    endif()

    set(OF_EXTRA_C_FLAGS ${OF_SYS_INC_FLAGS})
    set(OF_CXX_STDLIB_INCS "")
    set(OF_CXX_ROOT_CANDS
        "/usr/${OF_COMPILER_TRIPLE}/include/c++"
        "/usr/${OF_MULTIARCH}/include/c++"
        "${OF_TOOLCHAIN_ROOT}/${OF_COMPILER_TRIPLE}/include/c++"
        "${OF_SYSROOT}/usr/include/c++"
    )
    foreach(CXX_ROOT ${OF_CXX_ROOT_CANDS})
        foreach(CXX_VER_CAND "${OF_GCC_VER}" "${OF_GCC_SHORT_VER}" "${OF_GCC_MAJOR}")
            if(CXX_VER_CAND AND EXISTS "${CXX_ROOT}/${CXX_VER_CAND}")
                list(APPEND OF_CXX_STDLIB_INCS "-isystem" "${CXX_ROOT}/${CXX_VER_CAND}")
                if(EXISTS "${CXX_ROOT}/${CXX_VER_CAND}/${OF_COMPILER_TRIPLE}")
                    list(APPEND OF_CXX_STDLIB_INCS "-isystem" "${CXX_ROOT}/${CXX_VER_CAND}/${OF_COMPILER_TRIPLE}")
                elseif(EXISTS "${CXX_ROOT}/${CXX_VER_CAND}/${OF_MULTIARCH}")
                    list(APPEND OF_CXX_STDLIB_INCS "-isystem" "${CXX_ROOT}/${CXX_VER_CAND}/${OF_MULTIARCH}")
                elseif(EXISTS "${OF_SYSROOT}/usr/include/${OF_MULTIARCH}/c++/${CXX_VER_CAND}")
                    list(APPEND OF_CXX_STDLIB_INCS "-isystem" "${OF_SYSROOT}/usr/include/${OF_MULTIARCH}/c++/${CXX_VER_CAND}")
                endif()
                break()
            endif()
        endforeach()
        if(OF_CXX_STDLIB_INCS)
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
        "${OF_SYSROOT}/usr/lib/${OF_MULTIARCH}"
        "${OF_SYSROOT}/lib/${OF_MULTIARCH}"
        "${OF_SYSROOT}/usr/lib64"
        "${OF_SYSROOT}/lib64"
        "${OF_SYSROOT}/usr/lib"
        "${OF_SYSROOT}/lib")
        if(EXISTS "${CAND_DIR}")
            list(APPEND OF_LIB_DIRS "${CAND_DIR}")
        endif()
    endforeach()

    if(EXISTS "${OF_SYSROOT}/usr/lib/${OF_MULTIARCH}/crt1.o")
        list(APPEND OF_EXTRA_LD_FLAGS "-B${OF_SYSROOT}/usr/lib/${OF_MULTIARCH}")
    elseif(EXISTS "${OF_SYSROOT}/usr/lib64/crt1.o")
        list(APPEND OF_EXTRA_LD_FLAGS "-B${OF_SYSROOT}/usr/lib64")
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

if(OF_DEPS_DIR)
    set(OF_DEP_INC_FLAGS "")
    foreach(DEP_INC
        "${OF_DEPS_DIR}/include"
        "${OF_DEPS_DIR}/include/cairo"
        "${OF_DEPS_DIR}/include/freetype2"
        "${OF_DEPS_DIR}/include/libdrm")
        if(EXISTS "${DEP_INC}")
            list(APPEND OF_DEP_INC_FLAGS "-isystem" "${DEP_INC}")
        endif()
    endforeach()
    if(OF_DEP_INC_FLAGS)
        set(OF_EXTRA_C_FLAGS ${OF_DEP_INC_FLAGS} ${OF_EXTRA_C_FLAGS})
        set(OF_EXTRA_CXX_FLAGS ${OF_DEP_INC_FLAGS} ${OF_EXTRA_CXX_FLAGS})
    endif()
    if(EXISTS "${OF_DEPS_DIR}/lib")
        set(OF_EXTRA_LD_FLAGS "-L${OF_DEPS_DIR}/lib" "-Wl,-rpath-link,${OF_DEPS_DIR}/lib" ${OF_EXTRA_LD_FLAGS})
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
    add_compile_definitions(OF_PLATFORM_YOUDAO_STOCK=1 OF_WITH_BUILTIN_HW_JSAPIS=1)
elseif(OF_PLATFORM STREQUAL "host")
    add_compile_definitions(OF_PLATFORM_HOST=1 OF_WITH_BUILTIN_HW_JSAPIS=1)
else()
    add_compile_definitions(OF_PLATFORM_OPENPENOS=1 OF_WITH_BUILTIN_HW_JSAPIS=1)
endif()

if(OF_BUILD_TARGET STREQUAL "libfalcon_so")
    add_compile_definitions(OF_TARGET_LIBFALCON_SO=1)
else()
    add_compile_definitions(OF_TARGET_MINIAPP_BIN=1)
endif()

set(OF_SHM_PROXY_HAS_FREETYPE FALSE)
if(OF_STATIC_CAIRO OR
   (OF_DEPS_DIR AND EXISTS "${OF_DEPS_DIR}/include/freetype2/ft2build.h") OR
   (OF_SYSROOT AND EXISTS "${OF_SYSROOT}/usr/include/freetype2/ft2build.h") OR
   (NOT OF_SYSROOT AND EXISTS "/usr/include/freetype2/ft2build.h"))
    set(OF_SHM_PROXY_HAS_FREETYPE TRUE)
endif()

if(OF_DISPLAY STREQUAL "wayland")
    add_compile_definitions(OF_DISPLAY_WAYLAND=1)
    if(OF_STATIC_CAIRO)
        add_compile_definitions(OF_USE_FREETYPE_FONTS=1)
    endif()
elseif(OF_DISPLAY STREQUAL "kms")
    add_compile_definitions(OF_DISPLAY_KMS=1 OF_USE_FREETYPE_FONTS=1)
    if(OF_USE_DRM)
        add_compile_definitions(OF_HAVE_DRM=1)
    endif()
    if(OF_USE_TSLIB)
        add_compile_definitions(OF_HAVE_TSLIB=1)
    endif()
elseif(OF_DISPLAY STREQUAL "shm_proxy")
    add_compile_definitions(OF_DISPLAY_SHM_PROXY=1)
    if(OF_SHM_PROXY_HAS_FREETYPE)
        add_compile_definitions(OF_USE_FREETYPE_FONTS=1)
    endif()
else()
    message(FATAL_ERROR "Unsupported OF_DISPLAY='${OF_DISPLAY}'. Expected 'wayland', 'kms', or 'shm_proxy'.")
endif()

if(OF_STATIC_CAIRO)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -ffunction-sections -fdata-sections")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -ffunction-sections -fdata-sections")
endif()

set(OF_COMPAT_SRCS "")
if(OF_GLIBC_COMPAT_229 OR OF_GLIBC_COMPAT_236)
    if(OF_GLIBC_COMPAT_229)
        add_compile_definitions(OF_GLIBC_COMPAT_229=1)
        if(OF_MULTIARCH STREQUAL "aarch64-linux-gnu")
            set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fno-builtin-exp -fno-builtin-log -fno-builtin-log2 -fno-builtin-pow")
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-builtin-exp -fno-builtin-log -fno-builtin-log2 -fno-builtin-pow")
        endif()
    endif()
    if(OF_GLIBC_COMPAT_236)
        add_compile_definitions(OF_GLIBC_COMPAT_236=1)
    endif()
    if(OF_MULTIARCH STREQUAL "aarch64-linux-gnu")
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -mno-outline-atomics")
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-semantic-interposition -mno-outline-atomics")
    else()
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-semantic-interposition")
    endif()
    set(OF_COMPAT_SRCS src/platform/glibc_229_compat.cpp)
    set_source_files_properties(src/platform/glibc_229_compat.cpp PROPERTIES COMPILE_OPTIONS "-fno-builtin")
endif()

include_directories(
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/renderer"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

# Generate jsfm_bootstrap.h from standalone JS source files
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(OF_JSFM_PRE_JS "${CMAKE_CURRENT_SOURCE_DIR}/src/dom/jsfm_pre_vue.js")
set(OF_JSFM_POST_JS "${CMAKE_CURRENT_SOURCE_DIR}/src/dom/jsfm_post_vue.js")
set(OF_JSFM_GEN_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/jsfm_bootstrap.h")
add_custom_command(
    OUTPUT "${OF_JSFM_GEN_HDR}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_jsfm_header.py"
            "${OF_JSFM_PRE_JS}" "${OF_JSFM_POST_JS}" "${OF_JSFM_GEN_HDR}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_jsfm_header.py"
            "${OF_JSFM_PRE_JS}" "${OF_JSFM_POST_JS}"
    COMMENT "Generating jsfm_bootstrap.h from standalone JS sources"
)
add_custom_target(of_jsfm_header DEPENDS "${OF_JSFM_GEN_HDR}")

# 0. Static yyjson core (MIT, ANSI C, hidden visibility — unified JSON parser)
add_library(yyjson_core STATIC
    third_party/yyjson/yyjson.c
)
target_include_directories(yyjson_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson"
)
set_target_properties(yyjson_core PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(yyjson_core PRIVATE -ffunction-sections -fdata-sections)

if(OF_BUILD_FLUTTER_SUBENGINE)
    add_executable(flutter_subengine
        src/flutter_subengine/main.cpp
        ${OF_COMPAT_SRCS}
    )
    target_include_directories(flutter_subengine PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flutter_embedder"
    )
    set(OF_FLUTTER_RPATH "\$ORIGIN/../lib:\$ORIGIN")
    if(OF_CUSTOM_RPATH)
        set(OF_FLUTTER_RPATH "\$ORIGIN/../lib:${OF_CUSTOM_RPATH}:\$ORIGIN")
    endif()
    set_target_properties(flutter_subengine PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "${OF_FLUTTER_RPATH}"
    )
    target_link_options(flutter_subengine PRIVATE "-Wl,--disable-new-dtags" "-Wl,--exclude-libs,libyyjson_core.a")
    target_link_libraries(flutter_subengine PRIVATE yyjson_core dl pthread m)
    return()
endif()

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
    src/jsapi_proxy/jsapi_trace.cpp
    ${OF_COMPAT_SRCS}
)
set_target_properties(jsapi_proxy PROPERTIES OUTPUT_NAME "jsapi_proxy")
target_link_libraries(jsapi_proxy PRIVATE JQuickBase quickjs dl pthread)

if(OF_CUSTOM_RPATH)
    foreach(OF_CORE_SHLIB quickjs JQuickBase jsapi_proxy)
        set_target_properties(${OF_CORE_SHLIB} PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "${OF_CUSTOM_RPATH}:\$ORIGIN"
        )
    endforeach()
endif()

# 3.5. Static googlepinyin core (Apache-2.0, hidden visibility inside runtime)
add_library(googlepinyin_core STATIC
    third_party/googlepinyin/share/dictlist.cpp
    third_party/googlepinyin/share/dicttrie.cpp
    third_party/googlepinyin/share/lpicache.cpp
    third_party/googlepinyin/share/matrixsearch.cpp
    third_party/googlepinyin/share/mystdlib.cpp
    third_party/googlepinyin/share/ngram.cpp
    third_party/googlepinyin/share/pinyinime.cpp
    third_party/googlepinyin/share/searchutility.cpp
    third_party/googlepinyin/share/spellingtable.cpp
    third_party/googlepinyin/share/spellingtrie.cpp
    third_party/googlepinyin/share/splparser.cpp
    third_party/googlepinyin/share/userdict.cpp
    third_party/googlepinyin/share/utf16char.cpp
)
target_include_directories(googlepinyin_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/googlepinyin/include"
)
set_target_properties(googlepinyin_core PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_link_libraries(googlepinyin_core PRIVATE m pthread)

# 3.6. Static miniaudio + stb_vorbis offline audio decoders (MIT-0 / Unlicense)
add_library(miniaudio_core STATIC
    third_party/miniaudio/miniaudio_impl.c
    third_party/miniaudio/stb_vorbis.c
)
target_include_directories(miniaudio_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniaudio"
)
set_target_properties(miniaudio_core PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    C_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON
)
target_link_libraries(miniaudio_core PRIVATE m)

# 3.7. Static libunibreak core (Zlib, UAX #14 line breaking, hidden visibility)
add_library(unibreak_core STATIC
    third_party/libunibreak/linebreak.c
    third_party/libunibreak/linebreakdata.c
    third_party/libunibreak/linebreakdef.c
    third_party/libunibreak/eastasianwidthdef.c
    third_party/libunibreak/emojidef.c
    third_party/libunibreak/unibreakbase.c
    third_party/libunibreak/unibreakdef.c
)
target_include_directories(unibreak_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libunibreak"
)
set_target_properties(unibreak_core PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
    POSITION_INDEPENDENT_CODE ON
)
target_compile_options(unibreak_core PRIVATE -ffunction-sections -fdata-sections)

set_source_files_properties(src/ime/pinyin_dict_blob.S PROPERTIES
    COMPILE_OPTIONS "-I${CMAKE_CURRENT_SOURCE_DIR}/third_party/googlepinyin/data"
)

# 4. Core runtime sources (platform-agnostic core + runtime JSON DeviceProfile)
set(OF_PLATFORM_CORE_SRCS
    src/platform/device_profile.cpp
    src/platform/sys_config_store.cpp
    src/platform/runtime_env.cpp
    src/platform/vfs_storage.cpp
    src/platform/app_manifest.cpp
    src/platform/runtime_capabilities.cpp
    src/platform/shell_prefs.cpp
    src/platform/edge_gesture.cpp
    src/platform/sidecar_registry.cpp
    src/platform/mini_json.cpp
    src/platform/elf_got_patcher.cpp
)

set(OF_RUNTIME_SRCS
    src/abi/jquick_json.cpp
    src/abi/jquick_pkg_bridge.cpp
    src/layout/flexbox.cpp
    src/layout/css_parser.cpp
    src/layout/richtext.cpp
    src/layout/text_breaker.cpp
    src/dom/dom_bindings.cpp
    src/dom/dom_canvas2d.cpp
    src/dom/dom_input_events.cpp
    src/dom/dom_video.cpp
    src/ipc/pkg_manager.cpp
    src/jsapi/system_jsapis.cpp
    src/jsapi/jsapi_audio_conn.cpp
    src/jsapi/jsapi_pm_am.cpp
    src/jsapi/jsapi_ai_ocr_asr.cpp
    src/jsapi/jsapi_fs_storage.cpp
    src/jsapi/jsapi_crypto_zip_sqlite.cpp
    src/jsapi/jsapi_http_ws.cpp
    ${OF_PLATFORM_CORE_SRCS}
    src/hal/device_hal.cpp
    src/hal/hal_display_power.cpp
    src/hal/hal_audio_route.cpp
    src/hal/hal_connectivity.cpp
    src/hal/hal_input_keys.cpp
    src/hal/host_audio_mixer.cpp
    src/renderer/display_list.cpp
    src/renderer/window_image_cache.cpp
    src/renderer/window_overlays.cpp
    src/renderer/font_manager.cpp
    src/ime/pinyin_dict_blob.S
    src/ime/pinyin_engine.cpp
    src/ime/ime_controller.cpp
    src/ime/ime_localsend.cpp
    src/ime/ime_painter.cpp
    src/runtime/audio_player.cpp
    src/runtime/sfx_mixer.cpp
    src/media/mpv_addon_runner.cpp
    src/media/gst_pipeline_underlay.cpp
    src/runtime/compat_audit.cpp
    src/runtime/guardrail_rules.cpp
    src/runtime/guardrail_policy.cpp
    src/runtime/cmodule_inspector.cpp
    src/runtime/intent_broker.cpp
    src/runtime/media_session.cpp
    src/runtime/notification_center.cpp
    src/runtime/power_manager.cpp
    src/runtime/aid_client.cpp
    src/runtime/vhal.cpp
    src/runtime/vhal_elf_patcher.cpp
    src/runtime/crash_diagnostics.cpp
    src/runtime/elf_abi_probe.cpp
    src/runtime/app_plugin_inspector.cpp
    src/runtime/subengine_host.cpp
    src/runtime/stock_sidecar_coordinator.cpp
    src/runtime/debug_http_server.cpp
    src/runtime/subengine_rpc_router.cpp
    src/runtime/panel_slide_controller.cpp
    src/runtime/session_manager.cpp
    src/runtime/main.cpp
    ${OF_COMPAT_SRCS}
)

set(OF_DISPLAY_LIBS "")
set(OF_FALCON_RPATH "\$ORIGIN")
set(OF_EXTRA_TARGET_LINK_OPTS "")
if(OF_DISPLAY STREQUAL "wayland")
    list(APPEND OF_RUNTIME_SRCS
        src/renderer/xdg-shell-protocol.c
        src/renderer/wl_gles_renderer.cpp
        src/renderer/wl_cairo_window.cpp
        src/platform/self_weston_supervisor.cpp
    )
    if(OF_STATIC_CAIRO AND OF_DEPS_DIR)
        set(OF_FALCON_RPATH "\$ORIGIN:/usr/lib:\$ORIGIN/../gpu-runtime/lib:/userdisk/openfalcon/gpu-runtime/lib:\$ORIGIN/../gpu-runtime/mali/lib:/userdisk/openfalcon/gpu-runtime/mali/lib")
        list(APPEND OF_DISPLAY_LIBS
            wayland-egl EGL GLESv2 wayland-client
            "${OF_DEPS_DIR}/lib/libcairo.a"
            "${OF_DEPS_DIR}/lib/libpixman-1.a"
            "${OF_DEPS_DIR}/lib/libfreetype.a"
            png16 jpeg z
        )
        list(APPEND OF_EXTRA_TARGET_LINK_OPTS
            "-Wl,--gc-sections"
            "-Wl,--exclude-libs,ALL"
            "-Wl,--disable-new-dtags"
        )
    else()
        list(APPEND OF_DISPLAY_LIBS wayland-egl EGL GLESv2 wayland-client cairo jpeg z)
    endif()
elseif(OF_DISPLAY STREQUAL "kms")
    list(APPEND OF_RUNTIME_SRCS
        src/renderer/wl_cairo_window.cpp
        src/renderer/kms_display.cpp
    )
    set(OF_KMS_OPT_LIBS "")
    if(OF_USE_DRM)
        list(APPEND OF_KMS_OPT_LIBS drm)
    endif()
    if(OF_USE_TSLIB)
        list(APPEND OF_KMS_OPT_LIBS ts)
    endif()
    if(OF_STATIC_CAIRO AND OF_DEPS_DIR)
        list(APPEND OF_DISPLAY_LIBS
            "${OF_DEPS_DIR}/lib/libcairo.a"
            "${OF_DEPS_DIR}/lib/libpixman-1.a"
            "${OF_DEPS_DIR}/lib/libfreetype.a"
            ${OF_KMS_OPT_LIBS} png16 jpeg z
        )
        list(APPEND OF_EXTRA_TARGET_LINK_OPTS "-Wl,--gc-sections" "-Wl,--exclude-libs,ALL")
    else()
        list(APPEND OF_DISPLAY_LIBS ${OF_KMS_OPT_LIBS} cairo freetype png16 jpeg z)
    endif()
elseif(OF_DISPLAY STREQUAL "shm_proxy")
    list(APPEND OF_RUNTIME_SRCS
        src/renderer/wl_cairo_window.cpp
        src/renderer/shm_proxy_display.cpp
    )
    if(OF_STATIC_CAIRO AND OF_DEPS_DIR)
        list(APPEND OF_DISPLAY_LIBS
            "${OF_DEPS_DIR}/lib/libcairo.a"
            "${OF_DEPS_DIR}/lib/libpixman-1.a"
            "${OF_DEPS_DIR}/lib/libfreetype.a"
            png16 jpeg z
        )
        list(APPEND OF_EXTRA_TARGET_LINK_OPTS "-Wl,--gc-sections" "-Wl,--exclude-libs,ALL")
    elseif(OF_SHM_PROXY_HAS_FREETYPE)
        list(APPEND OF_DISPLAY_LIBS cairo freetype png16 jpeg z)
        list(APPEND OF_EXTRA_TARGET_LINK_OPTS "-Wl,--as-needed")
    else()
        list(APPEND OF_DISPLAY_LIBS cairo jpeg z)
        list(APPEND OF_EXTRA_TARGET_LINK_OPTS "-Wl,--as-needed")
    endif()
endif()

if(OF_DYNAMIC_LINKER)
    list(APPEND OF_EXTRA_TARGET_LINK_OPTS "-Wl,--dynamic-linker,${OF_DYNAMIC_LINKER}")
endif()

set(OF_PLATFORM_LIBS "")
if(OF_PLATFORM STREQUAL "youdao_stock")
    list(APPEND OF_RUNTIME_SRCS
        src/platform/stock_dal_symbols.cpp
        src/platform/stock_platform.cpp
        src/platform/stock_ocr_voice.cpp
    )
else()
    list(APPEND OF_RUNTIME_SRCS
        src/platform/openpenos_platform.cpp
    )
endif()

if(OF_BUILD_TARGET STREQUAL "libfalcon_so")
    add_library(falcon SHARED ${OF_RUNTIME_SRCS})
    add_dependencies(falcon of_jsfm_header)
    set_target_properties(falcon PROPERTIES
        OUTPUT_NAME "falcon"
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "${OF_FALCON_RPATH}"
    )
    target_link_options(falcon PRIVATE ${OF_EXTRA_TARGET_LINK_OPTS}
        "-Wl,--exclude-libs,libgooglepinyin_core.a"
        "-Wl,--exclude-libs,libminiaudio_core.a"
        "-Wl,--exclude-libs,libyyjson_core.a"
        "-Wl,--exclude-libs,libunibreak_core.a"
    )
    target_link_libraries(falcon PRIVATE
        jsapi_proxy JQuickBase quickjs googlepinyin_core miniaudio_core yyjson_core unibreak_core
        ${OF_DISPLAY_LIBS} ${OF_PLATFORM_LIBS}
        dl pthread m
    )

    add_executable(miniapp
        src/runtime/host_main.cpp
        ${OF_COMPAT_SRCS}
    )
    set_target_properties(miniapp PROPERTIES
        BUILD_WITH_INSTALL_RPATH TRUE
        INSTALL_RPATH "\$ORIGIN/../lib:\$ORIGIN"
    )
    target_link_options(miniapp PRIVATE
        "-Wl,--disable-new-dtags"
        "-Wl,--allow-shlib-undefined"
        ${OF_EXTRA_TARGET_LINK_OPTS}
    )
    target_link_libraries(miniapp PRIVATE falcon dl pthread)

    set(OF_HAS_WAYLAND_SERVER FALSE)
    if(OF_SYSROOT)
        if(EXISTS "${OF_SYSROOT}/usr/lib/libwayland-server.so" OR
           EXISTS "${OF_SYSROOT}/usr/lib/${OF_MULTIARCH}/libwayland-server.so" OR
           EXISTS "${OF_SYSROOT}/lib/libwayland-server.so" OR
           EXISTS "${OF_SYSROOT}/lib/${OF_MULTIARCH}/libwayland-server.so" OR
           (OF_DEPS_DIR AND EXISTS "${OF_DEPS_DIR}/lib/libwayland-server.so"))
            set(OF_HAS_WAYLAND_SERVER TRUE)
        endif()
    else()
        set(OF_HAS_WAYLAND_SERVER TRUE)
    endif()

    if(OF_PLATFORM STREQUAL "youdao_stock")
        set(OF_SIDECAR_SRCS
            src/stock_sidecar/stock_sidecar_preload.cpp
            src/stock_sidecar/sidecar_wayland_server.cpp
            src/stock_sidecar/sidecar_virtual_drm_fb.cpp
            src/stock_sidecar/sidecar_posix_hooks.cpp
            src/stock_sidecar/sidecar_stock_hooks.cpp
            src/stock_sidecar/sidecar_qjs_polyfills.cpp
            src/runtime/guardrail_rules.cpp
            src/platform/mini_json.cpp
            src/platform/elf_got_patcher.cpp
            src/platform/stock_dal_symbols.cpp
            src/platform/stock_ocr_voice.cpp
            ${OF_COMPAT_SRCS}
        )
        if(OF_DISPLAY STREQUAL "wayland" AND OF_HAS_WAYLAND_SERVER)
            list(APPEND OF_SIDECAR_SRCS src/renderer/xdg-shell-protocol.c)
        endif()
        add_library(of_stock_sidecar SHARED
            ${OF_SIDECAR_SRCS}
        )
        set_target_properties(of_stock_sidecar PROPERTIES
            OUTPUT_NAME "of_stock_sidecar"
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "\$ORIGIN"
        )
        target_link_options(of_stock_sidecar PRIVATE "-Wl,--disable-new-dtags" "-Wl,--exclude-libs,libyyjson_core.a")
        if(OF_DISPLAY STREQUAL "wayland" AND OF_HAS_WAYLAND_SERVER)
            set_target_properties(of_stock_sidecar PROPERTIES
                INSTALL_RPATH "\$ORIGIN:/usr/lib:\$ORIGIN/../gpu-runtime/lib:/userdisk/openfalcon/gpu-runtime/lib"
            )
            target_compile_definitions(of_stock_sidecar PRIVATE OF_SIDECAR_HAS_WAYLAND=1)
            target_link_libraries(of_stock_sidecar PRIVATE yyjson_core wayland-server dl pthread)
        else()
            target_compile_definitions(of_stock_sidecar PRIVATE OF_SIDECAR_HAS_WAYLAND=0)
            target_link_libraries(of_stock_sidecar PRIVATE yyjson_core dl pthread)
        endif()
    endif()

    set(OF_HAS_SYSROOT_ASOUND FALSE)
    if(OF_SYSROOT)
        if(EXISTS "${OF_SYSROOT}/usr/include/alsa/pcm_ioplug.h" AND
           (EXISTS "${OF_SYSROOT}/usr/lib/libasound.so" OR
            EXISTS "${OF_SYSROOT}/usr/lib/${OF_MULTIARCH}/libasound.so" OR
            EXISTS "${OF_SYSROOT}/lib/libasound.so" OR
            EXISTS "${OF_SYSROOT}/lib/${OF_MULTIARCH}/libasound.so"))
            set(OF_HAS_SYSROOT_ASOUND TRUE)
        endif()
    elseif(EXISTS "/usr/include/alsa/pcm_ioplug.h")
        set(OF_HAS_SYSROOT_ASOUND TRUE)
    endif()

    set(OF_IS_UCLIBC_SYSROOT FALSE)
    if(OF_SYSROOT AND EXISTS "${OF_SYSROOT}/lib/libc.so.0")
        set(OF_IS_UCLIBC_SYSROOT TRUE)
    endif()

    if(OF_PLATFORM STREQUAL "youdao_stock" AND OF_USE_ASOUND AND NOT OF_IS_UCLIBC_SYSROOT)
        add_library(asound_module_pcm_ofshm SHARED
            src/hal/alsa_pcm_ofshm.c
        )
        set_target_properties(asound_module_pcm_ofshm PROPERTIES
            OUTPUT_NAME "asound_module_pcm_ofshm"
        )
        target_compile_definitions(asound_module_pcm_ofshm PRIVATE PIC=1)
        if(OF_HAS_SYSROOT_ASOUND)
            target_compile_definitions(asound_module_pcm_ofshm PRIVATE OF_HAS_ALSA_HEADERS=1)
            target_link_libraries(asound_module_pcm_ofshm PRIVATE asound)
        else()
            target_compile_definitions(asound_module_pcm_ofshm PRIVATE OF_HAS_ALSA_HEADERS=0)
            target_link_options(asound_module_pcm_ofshm PRIVATE "-Wl,--allow-shlib-undefined")
        endif()
    endif()
else()
    add_executable(miniapp ${OF_RUNTIME_SRCS})
    add_dependencies(miniapp of_jsfm_header)
    set(OF_BIN_RPATH "\$ORIGIN/../lib/${OF_MULTIARCH}:\$ORIGIN")
    if(OF_CUSTOM_RPATH)
        set(OF_BIN_RPATH "\$ORIGIN/../lib:${OF_CUSTOM_RPATH}:\$ORIGIN")
        set_target_properties(miniapp PROPERTIES
            BUILD_WITH_INSTALL_RPATH TRUE
            INSTALL_RPATH "${OF_BIN_RPATH}"
        )
    endif()
    target_link_options(miniapp PRIVATE
        "-rdynamic"
        "-Wl,-rpath,${OF_BIN_RPATH}"
        "-Wl,--exclude-libs,libgooglepinyin_core.a"
        "-Wl,--exclude-libs,libminiaudio_core.a"
        "-Wl,--exclude-libs,libyyjson_core.a"
        "-Wl,--exclude-libs,libunibreak_core.a"
        ${OF_EXTRA_TARGET_LINK_OPTS}
    )
    if(OF_SYSROOT)
        target_link_options(miniapp PRIVATE "-Wl,--allow-shlib-undefined")
    endif()
    target_link_libraries(miniapp PRIVATE
        jsapi_proxy JQuickBase quickjs googlepinyin_core miniaudio_core yyjson_core unibreak_core
        ${OF_DISPLAY_LIBS} ${OF_PLATFORM_LIBS}
        dl pthread m
    )
endif()

# 5. miniapp_cli control utility
add_executable(miniapp_cli
    src/cli/miniapp_cli.cpp
    ${OF_COMPAT_SRCS}
)
target_compile_options(miniapp_cli PRIVATE -ffunction-sections -fdata-sections)
target_link_options(miniapp_cli PRIVATE "-Wl,--gc-sections" "-Wl,--exclude-libs,libyyjson_core.a")
target_link_libraries(miniapp_cli PRIVATE yyjson_core pthread)

# 5b. Pure-C libmpv worker executable (runs under compat-flutter-v1 ld-linux on stock devices)
add_executable(of-mpv-worker
    src/media/of_mpv_worker.c
)
set_target_properties(of-mpv-worker PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
)
target_include_directories(of-mpv-worker PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(of-mpv-worker PRIVATE dl pthread m)

# 5c. Pure-C GStreamer worker executable (universal fallback using firmware GStreamer)
add_executable(of-gst-worker
    src/media/of_gst_worker.c
)
set_target_properties(of-gst-worker PROPERTIES
    C_STANDARD 99
    C_STANDARD_REQUIRED ON
)
target_include_directories(of-gst-worker PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(of-gst-worker PRIVATE dl pthread m)

# 6. amr_compat_scan offline zero-execution .amr & ELF compatibility scanner (host tool)
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(amr_compat_scan
        src/cli/amr_compat_scan.cpp
    )
    target_link_options(amr_compat_scan PRIVATE
        "-Wl,-rpath,\$ORIGIN"
    )
    target_link_libraries(amr_compat_scan PRIVATE quickjs z dl pthread m)

    # Shared host-only static archives so unit test suites avoid 8x duplicate compilation
    # (kept out of libfalcon.so to preserve -Wl,--exclude-libs,ALL ABI symbol exports).
    add_library(of_test_platform_core STATIC
        ${OF_PLATFORM_CORE_SRCS}
        src/abi/jquick_json.cpp
        src/runtime/intent_broker.cpp
    )
    target_compile_options(of_test_platform_core PRIVATE -ffunction-sections -fdata-sections)
    target_link_libraries(of_test_platform_core PUBLIC JQuickBase quickjs yyjson_core dl pthread m)

    add_library(of_test_guardrail_core STATIC
        src/runtime/guardrail_rules.cpp
        src/runtime/guardrail_policy.cpp
    )
    target_compile_options(of_test_guardrail_core PRIVATE -ffunction-sections -fdata-sections)
    target_link_libraries(of_test_guardrail_core PUBLIC of_test_platform_core)

    add_library(of_test_hal_core STATIC
        src/hal/device_hal.cpp
        src/hal/hal_display_power.cpp
        src/hal/hal_audio_route.cpp
        src/hal/hal_connectivity.cpp
        src/hal/hal_input_keys.cpp
        src/hal/host_audio_mixer.cpp
    )
    target_include_directories(of_test_hal_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/hal")
    target_compile_options(of_test_hal_core PRIVATE -ffunction-sections -fdata-sections)
    target_link_libraries(of_test_hal_core PUBLIC of_test_platform_core)

    # 7. IME engine & controller unit test
    add_executable(ime_engine_test
        src/ime/ime_engine_test.cpp
        src/ime/pinyin_dict_blob.S
        src/ime/pinyin_engine.cpp
        src/ime/ime_controller.cpp
        src/ime/ime_localsend.cpp
        src/ime/ime_painter.cpp
        src/renderer/font_manager.cpp
    )
    target_link_libraries(ime_engine_test PRIVATE googlepinyin_core cairo freetype fontconfig m pthread)

    # 8. Multi-slot dynamic touch conditioning unit test
    add_executable(touch_filter_test
        src/runtime/touch_filter_test.cpp
    )
    target_link_libraries(touch_filter_test PRIVATE m)

    # 9. Package manager security, Stock A/B override & X3S visibility unit test
    add_executable(pkg_security_test
        src/ipc/pkg_security_test.cpp
        src/ipc/pkg_manager.cpp
        src/abi/jquick_pkg_bridge.cpp
        src/media/gst_pipeline_underlay.cpp
    )
    target_compile_options(pkg_security_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(pkg_security_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(pkg_security_test PRIVATE of_test_guardrail_core z)

    # 10. 12-device profile resolution & sibling-preservation golden matrix test
    add_executable(profile_matrix_test
        src/platform/profile_matrix_test.cpp
    )
    target_compile_definitions(profile_matrix_test PRIVATE
        OF_PROFILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/profiles"
    )
    target_compile_options(profile_matrix_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(profile_matrix_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(profile_matrix_test PRIVATE of_test_platform_core)

    # 11. Standalone JS bootstrap compilation & runtime smoke test
    add_executable(jsfm_bootstrap_test
        src/dom/jsfm_bootstrap_test.cpp
    )
    add_dependencies(jsfm_bootstrap_test of_jsfm_header)
    target_link_options(jsfm_bootstrap_test PRIVATE "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(jsfm_bootstrap_test PRIVATE quickjs dl pthread m)

    # 12. Lifecycle memory tier, shell preferences & guardrail engine-routing unit test
    add_executable(lifecycle_policy_test
        src/runtime/lifecycle_policy_test.cpp
    )
    target_compile_definitions(lifecycle_policy_test PRIVATE
        OF_PROFILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/profiles"
    )
    target_compile_options(lifecycle_policy_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(lifecycle_policy_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(lifecycle_policy_test PRIVATE of_test_guardrail_core)

    # 13. Display power, DRM DPMS commit gate, wake transition & Sitronix touch-resume policy unit test
    add_executable(display_power_test
        src/hal/display_power_test.cpp
    )
    target_link_libraries(display_power_test PRIVATE m)

    # 14. Shared guardrail rules (Host/Sidecar/VHAL parity), multi-session isolation & VHAL caller attribution test
    add_executable(guardrail_rules_test
        src/runtime/guardrail_rules_test.cpp
        src/runtime/vhal_elf_patcher.cpp
    )
    target_compile_options(guardrail_rules_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(guardrail_rules_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(guardrail_rules_test PRIVATE of_test_guardrail_core)

    # 15. Headless HAL key state machine, audio curve/headset parsing & HalWindowBridge decoupling test
    add_executable(hal_input_audio_test
        src/hal/hal_input_audio_test.cpp
    )
    target_compile_options(hal_input_audio_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(hal_input_audio_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(hal_input_audio_test PRIVATE of_test_hal_core)

    # 16. Stock integration: chunked SubEngine IPC, mini_json/OCR/Voice, Wi-Fi parsing, DAL registry & quirk isolation
    add_executable(stock_integration_test
        src/platform/stock_integration_test.cpp
        src/platform/stock_dal_symbols.cpp
        src/platform/stock_ocr_voice.cpp
    )
    target_compile_definitions(stock_integration_test PRIVATE
        OF_PROFILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/profiles"
    )
    target_compile_options(stock_integration_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(stock_integration_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(stock_integration_test PRIVATE of_test_hal_core)

    # 17. Sidecar lifecycle, tiered memory retention, SidecarRegistry & AppPluginInspector
    add_executable(sidecar_lifecycle_test
        src/runtime/sidecar_lifecycle_test.cpp
        src/runtime/app_plugin_inspector.cpp
        src/runtime/elf_abi_probe.cpp
        src/runtime/crash_diagnostics.cpp
    )
    target_compile_definitions(sidecar_lifecycle_test PRIVATE
        OF_PROFILES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/profiles"
    )
    target_include_directories(sidecar_lifecycle_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime")
    target_compile_options(sidecar_lifecycle_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(sidecar_lifecycle_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(sidecar_lifecycle_test PRIVATE of_test_platform_core)

    # 18. Phase 7/8/9 render pipeline: atlas, DirtyRectSet, KMS rotation, SceneDirtyTracker, DOM fast-path & DisplayList
    add_executable(render_pipeline_test
        src/renderer/render_pipeline_test.cpp
        src/renderer/display_list.cpp
        src/layout/flexbox.cpp
        src/layout/css_parser.cpp
        src/layout/richtext.cpp
        src/layout/text_breaker.cpp
        src/renderer/font_manager.cpp
        src/runtime/compat_audit.cpp
    )
    target_compile_options(render_pipeline_test PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(render_pipeline_test PRIVATE "-Wl,--gc-sections" "-Wl,-rpath,\$ORIGIN")
    target_link_libraries(render_pipeline_test PRIVATE of_test_platform_core unibreak_core cairo freetype fontconfig)
endif()

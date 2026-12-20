# SPDX-License-Identifier: MIT
# Thin compatibility wrapper delegating to CMakeLists.txt while preserving
# CLI variables (BOARD, CROSS_COMPILE, SYSROOT, BUILD_DIR, DESTDIR) used by OpenPenOS.

BOARD ?=
CROSS_COMPILE ?=
SYSROOT ?=
OF_PLATFORM ?=
OF_BUILD_TARGET ?=
OF_DISPLAY ?= wayland
OF_GLIBC_COMPAT_229 ?= OFF
OF_GLIBC_COMPAT_236 ?= OFF

CC  := $(CROSS_COMPILE)gcc
CXX := $(CROSS_COMPILE)g++

CMAKE_GEN := $(shell command -v ninja >/dev/null 2>&1 && echo "-G Ninja" || echo "")

ifeq ($(strip $(CROSS_COMPILE)),)
  BUILD_DIR ?= build/host
  MULTIARCH := x86_64-linux-gnu
  EFFECTIVE_PLATFORM := $(if $(strip $(OF_PLATFORM)),$(OF_PLATFORM),host)
  EFFECTIVE_TARGET   := $(if $(strip $(OF_BUILD_TARGET)),$(OF_BUILD_TARGET),miniapp_bin)
  CMAKE_CROSS_ARGS   :=
else
  EFFECTIVE_PLATFORM := $(if $(strip $(OF_PLATFORM)),$(OF_PLATFORM),openpenos)
  EFFECTIVE_TARGET   := $(if $(strip $(OF_BUILD_TARGET)),$(OF_BUILD_TARGET),miniapp_bin)
  COMPILER_TRIPLE    := $(shell $(CXX) -dumpmachine 2>/dev/null)
  ifneq ($(findstring arm,$(COMPILER_TRIPLE)),)
    ifeq ($(findstring aarch64,$(COMPILER_TRIPLE)),)
      CMAKE_PROC := arm
      MULTIARCH  := $(if $(findstring gnueabihf,$(COMPILER_TRIPLE)),arm-linux-gnueabihf,arm-linux-gnu)
    else
      CMAKE_PROC := aarch64
      MULTIARCH  := aarch64-linux-gnu
    endif
  else
    CMAKE_PROC := aarch64
    MULTIARCH  := aarch64-linux-gnu
  endif
  BUILD_DIR ?= $(if $(strip $(BOARD)),build/$(EFFECTIVE_PLATFORM)-$(BOARD),build/$(CMAKE_PROC))
  CMAKE_CROSS_ARGS   := -DCMAKE_SYSTEM_NAME=Linux \
                        -DCMAKE_SYSTEM_PROCESSOR=$(CMAKE_PROC) \
                        -DCMAKE_C_COMPILER=$(CC) \
                        -DCMAKE_CXX_COMPILER=$(CXX) \
                        -DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER
  ifneq ($(strip $(SYSROOT)),)
    CMAKE_CROSS_ARGS += -DOF_SYSROOT=$(abspath $(SYSROOT))
  endif
endif

P5_SYSROOT ?= $(abspath ../build/p5-sysroot)
P5_BUILD_DIR ?= build/p5-stock
P5_COMPAT64_BUILD_DIR ?= build/p5-compat64

R3_TOOLCHAIN_BIN ?= $(abspath ../build/r3-toolchain/bin)
R3_SYSROOT ?= $(abspath ../build/r3-sysroot)
R3_DEPS_DIR ?= $(abspath ../build/r3-deps)
R3_BUILD_DIR ?= build/r3-stock
COMPAT32_UCLIBC_BUILD_DIR ?= build/compat32-uclibc
COMPAT32_UCLIBC_PACK_DIR ?= build/compat32-uclibc-pack
BOOKWORM_SYSROOT ?= $(abspath ../build/bookworm-sysroot)
FLUTTER_V1_BUILD_DIR ?= build/compat-flutter-v1
FLUTTER_V1_PACK_DIR ?= build/compat-flutter-v1-pack
HOST_FLUTTER_V1_BUILD_DIR ?= build/host-flutter-v1
HOST_FLUTTER_V1_PACK_DIR ?= build/host-flutter-v1-pack

X7P_SYSROOT ?= $(abspath ../build/x7p-sysroot)
X7P_DEPS_DIR ?= $(abspath ../build/x7p-deps)
X7P_BUILD_DIR ?= build/x7p-stock

X5_TOOLCHAIN_BIN ?= $(abspath ../build/x5-toolchain/bin)
X5_SYSROOT ?= $(abspath ../build/x5-sysroot)
X5_DEPS_DIR ?= $(abspath ../build/x5-deps)
X5_BUILD_DIR ?= build/x5-stock

.PHONY: all check p5-stock x3s-stock x3-stock r3-stock compat32-uclibc-deps compat32-uclibc compat32-uclibc-pack compat-flutter-v1-deps compat-flutter-v1 compat-flutter-v1-pack host-flutter-v1-pack addon-mpv-v1-pack flutter-demo-amr addons-all x7p-stock x7-stock p6-stock x5-stock x6p-cv1826-stock x6p-rk3562-stock x6p-stock stock-all clean install

all:
	@cmake -S . -B $(BUILD_DIR) $(CMAKE_GEN) \
		$(CMAKE_CROSS_ARGS) \
		-DOF_PLATFORM=$(EFFECTIVE_PLATFORM) \
		-DOF_BUILD_TARGET=$(EFFECTIVE_TARGET) \
		-DOF_DISPLAY=$(OF_DISPLAY) \
		-DOF_GLIBC_COMPAT_229=$(OF_GLIBC_COMPAT_229) \
		-DOF_GLIBC_COMPAT_236=$(OF_GLIBC_COMPAT_236)
	@cmake --build $(BUILD_DIR) --parallel

p5-stock:
	@cmake -S . -B $(P5_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
		-DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DOF_SYSROOT=$(P5_SYSROOT) \
		-DOF_PLATFORM=youdao_stock \
		-DOF_BUILD_TARGET=libfalcon_so \
		-DOF_DISPLAY=wayland \
		-DOF_GLIBC_COMPAT_229=ON
	@cmake --build $(P5_BUILD_DIR) --parallel
	@cp -f third_party/vue2/vue.runtime.common.prod.js $(P5_BUILD_DIR)/vue.runtime.common.prod.js
	@cmake -S . -B $(P5_COMPAT64_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
		-DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DOF_SYSROOT=$(P5_SYSROOT) \
		-DOF_PLATFORM=openpenos \
		-DOF_BUILD_TARGET=miniapp_bin \
		-DOF_DISPLAY=shm_proxy \
		-DOF_USE_ASOUND=ON \
		-DOF_GLIBC_COMPAT_229=ON \
		-DOF_CUSTOM_RPATH="/userdisk/openfalcon/compat-flutter-v1/lib:/userdisk/openfalcon/current/lib"
	@cmake --build $(P5_COMPAT64_BUILD_DIR) --target miniapp --parallel
	@cp -f $(P5_COMPAT64_BUILD_DIR)/miniapp $(P5_BUILD_DIR)/miniapp64
	@aarch64-linux-gnu-strip --strip-unneeded $(P5_BUILD_DIR)/miniapp64
	@if [ -f "$(BOOKWORM_SYSROOT)/lib/aarch64-linux-gnu/librt.so.1" ]; then \
		mkdir -p $(P5_BUILD_DIR)/bookworm-stubs; \
		for _stub in librt.so.1 libresolv.so.2 libutil.so.1 libanl.so.1; do \
			if [ -f "$(BOOKWORM_SYSROOT)/lib/aarch64-linux-gnu/$${_stub}" ]; then \
				cp -f "$(BOOKWORM_SYSROOT)/lib/aarch64-linux-gnu/$${_stub}" $(P5_BUILD_DIR)/bookworm-stubs/$${_stub}; \
				chmod 0755 $(P5_BUILD_DIR)/bookworm-stubs/$${_stub}; \
				aarch64-linux-gnu-strip --strip-unneeded $(P5_BUILD_DIR)/bookworm-stubs/$${_stub} || true; \
			fi; \
		done; \
	fi

# X3S and X3 stock firmware share the AArch64 Buildroot glibc <= 2.29 Wayland runtime binary with P5
# paired with their board device_profile.json at packaging/deployment time.
x3s-stock: p5-stock
x3-stock: p5-stock

r3-stock:
	@cmake -S . -B $(R3_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=arm \
		-DCMAKE_C_COMPILER=$(R3_TOOLCHAIN_BIN)/arm-linux-gcc \
		-DCMAKE_CXX_COMPILER=$(R3_TOOLCHAIN_BIN)/arm-linux-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DCMAKE_C_FLAGS="-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard" \
		-DCMAKE_CXX_FLAGS="-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard" \
		-DOF_SYSROOT=$(R3_SYSROOT) \
		-DOF_DEPS_DIR=$(R3_DEPS_DIR) \
		-DOF_PLATFORM=youdao_stock \
		-DOF_BUILD_TARGET=libfalcon_so \
		-DOF_DISPLAY=kms \
		-DOF_STATIC_CAIRO=ON \
		-DOF_GLIBC_COMPAT_229=OFF
	@cmake --build $(R3_BUILD_DIR) --parallel
	@cp -f third_party/vue2/vue.runtime.common.prod.js $(R3_BUILD_DIR)/vue.runtime.common.prod.js

compat32-uclibc-deps:
	@R3_SYSROOT=$(R3_SYSROOT) R3_DEPS_DIR=$(R3_DEPS_DIR) ./tools/build-compat32.sh deps

compat32-uclibc: compat32-uclibc-deps
	@cmake -S . -B $(COMPAT32_UCLIBC_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=arm \
		-DCMAKE_C_COMPILER=$(R3_TOOLCHAIN_BIN)/arm-linux-gcc \
		-DCMAKE_CXX_COMPILER=$(R3_TOOLCHAIN_BIN)/arm-linux-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DCMAKE_C_FLAGS="-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard" \
		-DCMAKE_CXX_FLAGS="-mcpu=cortex-a7 -mfpu=neon-vfpv4 -mfloat-abi=hard" \
		-DOF_SYSROOT=$(R3_SYSROOT) \
		-DOF_DEPS_DIR=$(R3_DEPS_DIR) \
		-DOF_PLATFORM=openpenos \
		-DOF_BUILD_TARGET=miniapp_bin \
		-DOF_DISPLAY=shm_proxy \
		-DOF_STATIC_CAIRO=ON \
		-DOF_USE_ASOUND=OFF \
		-DOF_GLIBC_COMPAT_229=OFF \
		-DOF_DYNAMIC_LINKER=/userdisk/openfalcon/compat32-uclibc/lib/ld-uClibc.so.1 \
		-DOF_CUSTOM_RPATH=/userdisk/openfalcon/compat32-uclibc/lib
	@cmake --build $(COMPAT32_UCLIBC_BUILD_DIR) --parallel
	@cp -f third_party/vue2/vue.runtime.common.prod.js $(COMPAT32_UCLIBC_BUILD_DIR)/vue.runtime.common.prod.js

compat32-uclibc-pack: compat32-uclibc
	@R3_SYSROOT=$(R3_SYSROOT) R3_DEPS_DIR=$(R3_DEPS_DIR) \
		COMPAT32_UCLIBC_BUILD_DIR=$(abspath $(COMPAT32_UCLIBC_BUILD_DIR)) \
		COMPAT32_UCLIBC_PACK_DIR=$(abspath $(COMPAT32_UCLIBC_PACK_DIR)) \
		./tools/build-compat32.sh package

compat-flutter-v1-deps:
	@BOOKWORM_SYSROOT=$(BOOKWORM_SYSROOT) ./tools/build-compat-flutter.sh deps --arch aarch64

compat-flutter-v1: compat-flutter-v1-deps
	@cmake -S . -B $(FLUTTER_V1_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
		-DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DOF_SYSROOT=$(BOOKWORM_SYSROOT) \
		-DOF_BUILD_FLUTTER_SUBENGINE=ON \
		-DOF_CUSTOM_RPATH=/userdisk/openfalcon/compat-flutter-v1/lib
	@cmake --build $(FLUTTER_V1_BUILD_DIR) --target flutter_subengine --parallel

compat-flutter-v1-pack: compat-flutter-v1
	@BOOKWORM_SYSROOT=$(BOOKWORM_SYSROOT) \
		FLUTTER_V1_BUILD_DIR=$(abspath $(FLUTTER_V1_BUILD_DIR)) \
		FLUTTER_V1_PACK_DIR=$(abspath $(FLUTTER_V1_PACK_DIR)) \
		./tools/build-compat-flutter.sh package --arch aarch64

host-flutter-v1-pack:
	@./tools/build-compat-flutter.sh deps --arch x86_64
	@cmake -S . -B $(HOST_FLUTTER_V1_BUILD_DIR) $(CMAKE_GEN) \
		-DOF_BUILD_FLUTTER_SUBENGINE=ON
	@cmake --build $(HOST_FLUTTER_V1_BUILD_DIR) --target flutter_subengine --parallel
	@FLUTTER_V1_BUILD_DIR=$(abspath $(HOST_FLUTTER_V1_BUILD_DIR)) \
		FLUTTER_V1_PACK_DIR=$(abspath $(HOST_FLUTTER_V1_PACK_DIR)) \
		./tools/build-compat-flutter.sh package --arch x86_64

flutter-demo-amr:
	@./tools/build-flutter-amr.sh --with-host-x64

addon-mpv-v1-pack: compat-flutter-v1-pack
	@./tools/build-addon-mpv.sh

addons-all: compat32-uclibc-pack compat-flutter-v1-pack addon-mpv-v1-pack

x7p-stock:
	@cmake -S . -B $(X7P_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
		-DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DCMAKE_C_FLAGS="-mcpu=cortex-a53" \
		-DCMAKE_CXX_FLAGS="-mcpu=cortex-a53" \
		-DOF_SYSROOT=$(X7P_SYSROOT) \
		-DOF_DEPS_DIR=$(X7P_DEPS_DIR) \
		-DOF_PLATFORM=youdao_stock \
		-DOF_BUILD_TARGET=libfalcon_so \
		-DOF_DISPLAY=wayland \
		-DOF_STATIC_CAIRO=ON \
		-DOF_GLIBC_COMPAT_236=ON
	@cmake --build $(X7P_BUILD_DIR) --parallel
	@cp -f third_party/vue2/vue.runtime.common.prod.js $(X7P_BUILD_DIR)/vue.runtime.common.prod.js

x5-stock:
	@cmake -S . -B $(X5_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=arm \
		-DCMAKE_C_COMPILER=$(X5_TOOLCHAIN_BIN)/arm-linux-gcc \
		-DCMAKE_CXX_COMPILER=$(X5_TOOLCHAIN_BIN)/arm-linux-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DCMAKE_C_FLAGS="-mcpu=cortex-a53 -mfpu=neon-fp-armv8 -mfloat-abi=hard" \
		-DCMAKE_CXX_FLAGS="-mcpu=cortex-a53 -mfpu=neon-fp-armv8 -mfloat-abi=hard -Wno-psabi" \
		-DOF_SYSROOT=$(X5_SYSROOT) \
		-DOF_DEPS_DIR=$(X5_DEPS_DIR) \
		-DOF_PLATFORM=youdao_stock \
		-DOF_BUILD_TARGET=libfalcon_so \
		-DOF_DISPLAY=kms \
		-DOF_USE_DRM=OFF \
		-DOF_USE_TSLIB=OFF \
		-DOF_STATIC_CAIRO=ON \
		-DOF_GLIBC_COMPAT_229=OFF
	@cmake --build $(X5_BUILD_DIR) --parallel
	@cp -f third_party/vue2/vue.runtime.common.prod.js $(X5_BUILD_DIR)/vue.runtime.common.prod.js

# Youdao X6 Pro has two hardware generations under `melon_platform`:
#   - YDPX6-1 (CV1826, armv7l, glibc 2.23, fbdev+static-cairo): shares binary with x5-stock + profiles/youdao-x6pro-stock.json
#   - YDPX6-2 (RK3562, aarch64, glibc 2.36, wayland+gles2): shares binary with x7p-stock + profiles/youdao-x6pro-rk3562-stock.json
x6p-cv1826-stock: x5-stock
x6p-rk3562-stock: x7p-stock
x6p-stock: x6p-cv1826-stock x6p-rk3562-stock
x7-stock: x7p-stock
p6-stock: x7p-stock

stock-all: r3-stock x5-stock x6p-stock p5-stock x7p-stock compat32-uclibc-pack

install: all
	install -d $(DESTDIR)/usr/bin
	install -d $(DESTDIR)/usr/lib/$(MULTIARCH)
	install -d $(DESTDIR)/usr/share/openfalcon/apps/openpen-home
	install -d $(DESTDIR)/usr/share/openfalcon/apps/openfalcon-sysui
	install -d $(DESTDIR)/usr/share/openfalcon/apps/openfalcon-video
	install -d $(DESTDIR)/usr/share/openfalcon/profiles
	@if [ -f $(BUILD_DIR)/miniapp ]; then \
		install -m 0755 $(BUILD_DIR)/miniapp $(DESTDIR)/usr/bin/miniapp; \
	fi
	@if [ -f $(BUILD_DIR)/miniapp64 ]; then \
		install -m 0755 $(BUILD_DIR)/miniapp64 $(DESTDIR)/usr/bin/miniapp64; \
	fi
	@if [ -f $(BUILD_DIR)/libfalcon.so ]; then \
		install -m 0755 $(BUILD_DIR)/libfalcon.so $(DESTDIR)/usr/lib/$(MULTIARCH)/libfalcon.so; \
	fi
	@if [ -f $(BUILD_DIR)/libof_stock_sidecar.so ]; then \
		install -m 0755 $(BUILD_DIR)/libof_stock_sidecar.so $(DESTDIR)/usr/lib/$(MULTIARCH)/libof_stock_sidecar.so; \
	fi
	@if [ -f $(BUILD_DIR)/libasound_module_pcm_ofshm.so ]; then \
		install -d $(DESTDIR)/usr/lib/$(MULTIARCH)/alsa-lib; \
		install -m 0755 $(BUILD_DIR)/libasound_module_pcm_ofshm.so $(DESTDIR)/usr/lib/$(MULTIARCH)/alsa-lib/libasound_module_pcm_ofshm.so; \
	fi
	@if [ -d $(BUILD_DIR)/bookworm-stubs ] && ls $(BUILD_DIR)/bookworm-stubs/*.so* >/dev/null 2>&1; then \
		install -d $(DESTDIR)/usr/lib/$(MULTIARCH)/bookworm-stubs; \
		install -m 0755 $(BUILD_DIR)/bookworm-stubs/*.so* $(DESTDIR)/usr/lib/$(MULTIARCH)/bookworm-stubs/; \
	fi
	@if [ -f $(BUILD_DIR)/of-mpv-worker ]; then \
		install -m 0755 $(BUILD_DIR)/of-mpv-worker $(DESTDIR)/usr/bin/of-mpv-worker; \
	fi
	@if [ -f $(BUILD_DIR)/of-gst-worker ]; then \
		install -m 0755 $(BUILD_DIR)/of-gst-worker $(DESTDIR)/usr/bin/of-gst-worker; \
	fi
	install -m 0755 $(BUILD_DIR)/miniapp_cli $(DESTDIR)/usr/bin/miniapp_cli
	install -m 0755 $(BUILD_DIR)/libquickjs.so $(DESTDIR)/usr/lib/$(MULTIARCH)/libquickjs.so
	install -m 0755 $(BUILD_DIR)/libJQuickBase.so $(DESTDIR)/usr/lib/$(MULTIARCH)/libJQuickBase.so
	install -m 0755 $(BUILD_DIR)/libjsapi_proxy.so $(DESTDIR)/usr/lib/$(MULTIARCH)/libjsapi_proxy.so
	install -m 0644 third_party/vue2/vue.runtime.common.prod.js $(DESTDIR)/usr/share/openfalcon/vue.runtime.common.prod.js
	install -m 0644 apps/openpen-home/* $(DESTDIR)/usr/share/openfalcon/apps/openpen-home/
	install -m 0644 apps/openfalcon-sysui/* $(DESTDIR)/usr/share/openfalcon/apps/openfalcon-sysui/
	install -m 0644 apps/openfalcon-video/* $(DESTDIR)/usr/share/openfalcon/apps/openfalcon-video/
	@if ls profiles/*.json >/dev/null 2>&1; then \
		install -m 0644 profiles/*.json $(DESTDIR)/usr/share/openfalcon/profiles/; \
	fi

check:
	@cmake -S . -B build/host $(CMAKE_GEN)
	@cmake --build build/host --parallel
	@./build/host/ime_engine_test
	@./build/host/touch_filter_test
	@./build/host/pkg_security_test
	@./build/host/profile_matrix_test
	@./build/host/jsfm_bootstrap_test
	@./build/host/lifecycle_policy_test
	@./build/host/display_power_test
	@./build/host/guardrail_rules_test
	@./build/host/hal_input_audio_test
	@./build/host/stock_integration_test
	@./build/host/sidecar_lifecycle_test
	@./build/host/render_pipeline_test

clean:
	rm -rf build

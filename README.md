# OpenFalcon

**OpenFalcon** is a 100% clean-room, MIT-licensed open-source MiniApp runtime for smart dictionary pens and embedded Linux strip displays (such as the Youdao Dictionary Pen X3S running [OpenPenOS](https://github.com/openpenos)).

It executes `.amr` MiniApp packages (including community stores such as `PStore` and Vue 2 `nvue` applications) without extracting or redistributing any proprietary firmware binaries.

## Key Features

- **Data-Driven Multi-Platform Architecture (`RuntimePlatformProfile` + `IPlatformBackend`)**: Separates hardware/distro policies via `profiles/*.json` and platform backends (`openpenos`, `youdao_stock`, `host`), isolating per-device quirks, screen geometry, memory limits, storage paths, and `supportsLeftHandMode`. Builds either as the standalone `miniapp` runtime executable or as a drop-in `libfalcon.so` (`OF_PLATFORM=youdao_stock`) that coexists directly on stock Youdao Dictionary Pen firmware (e.g. P5 / X7 Pro / X5 / R3) alongside `libjsapi_export.so` and OEM hardware daemons.
- **Security-Hardened QuickJS Engine (`2025-09-13`)**: Backports 2025–2026 QuickJS memory-safety fixes while seamlessly deserializing legacy QuickJS `2020-07-05` (`BC_VERSION = 1`) `.js.bin` ES modules and preserving the 64-bit `JSValue` C ABI.
- **32-bit `ILP32` & 64-bit `LP64` Clean-Room Native Plugin ABI (`libJQuickBase.so`, `libjsapi_proxy.so`, `libfalcon.so`)**: Supports both `aarch64` (`glibc`) and `armv7l` (`uClibc-ng`) stock system & per-app `libjsapi_*.so` native extensions with `RTLD_LOCAL` symbol isolation (`JQuick::ObjectTemplate`, `JQuick::Json`, `JQuick::IotPackageManager`, `JQuick::Looper`, `JQuick::Handler`, `JQuick::ThreadPool`, `JQuick::sp<T>`), plus built-in Falcon SDK JSAPIs.
- **Dual Display Backends (`OF_DISPLAY=wayland` & `OF_DISPLAY=kms`) & FontManager**:
  - **Wayland (`OF_DISPLAY=wayland`)**: Pure-black (`#000000`) Wayland-EGL + OpenGL ES 2.0 batched strip renderer (`wl_gles_renderer.cpp`) with analytical SDF anti-aliased rounded rectangles/borders, `background-image` & `<slider>` carousel support, W3C `z-index` stacking contexts, cached `GL_TEXTURE_2D` glyph labels & PNG/JPEG/WebP async `libcurl` image loader, Left/Right-Hand Grip 180° display & touch rotation (when `supportsLeftHandMode` is enabled), `0fps` idle sleep, and automatic `Cairo-SHM` fallback (`OPENFALCON_RENDERER=shm`).
  - **Direct DRM/KMS (`OF_DISPLAY=kms`)**: Zero-Wayland KMS/DRM dumb-buffer page-flipping backend (`kms_display.cpp`) with hardware-less software `RGB565`/`XRGB8888` panel rotation, `fbdev` fallback, and `tslib`/evdev touch input, plus FreeType-direct `FontManager` (`font_manager.cpp`) parsing stock `fonts.xml` without `fontconfig` and optional static Cairo/Pixman/FreeType linking (`OF_STATIC_CAIRO=ON`).
- **On-Device OCR & Speech Integration (`openpen-aid`)**: Connects to `/run/openpen/ai.sock` on OpenPenOS for live pen-tip scan & PDM voice events, and delegates directly to stock hardware JSAPIs when built with `OF_PLATFORM=youdao_stock`.
- **Game Runtime, `FlutterV1` & `native-game-v1` Sub-Engines**: Supports 5-slot multi-touch (`input.multitouch`), batched Canvas 2D (`canvas.batch`, `canvas.putRgba`, `image-rendering: pixelated` nearest-neighbor scaling via `GL_NEAREST` / Pixman NEON), low-latency polyphonic `SfxMixer` (`audio.sfx`), and passive `evdev` hardware key forwarding (`PEN_TIP`, `PEN_BTN`, `FUNC`, volume) on both `openpenos` and `youdao_stock`. Zero-copy `native-game-v1` C/C++ sub-engines (`include/openfalcon/openfalcon_game.h`) support headless EGL/GLES FBO rendering (`gpu.gles2`) on 64-bit Mali pens (`P5`, `X3S`, `X6 Pro RK3562`, `X7 Pro`) and CPU software rendering with sub-resolution upscaling (`of_game_set_render_size`) on ≥256 MiB 32-bit `glibc` pens (`CV1826 X5` / `X6 Pro Gen1`), while `FlutterV1` / `NativeGameV1` sessions on the back stack are pinned against low-memory eviction across transient Control Center (`openfalcon-sysui`) overlays.
- **Built-in `.amr` Package Manager & `miniapp_cli`**: Pure `zlib` `.amr` installer/uninstaller (with stock A/B slot `packages.json` read-only compatibility) and HTTP-over-Unix-socket (`/var/run/miniapp-dbg.socket`) control & live introspection tool (`dumpDom`, `dumpVue`, `eval`, `disasm`, `compat`, `trace`).
- **Zero-Decompile Compatibility Diagnostics & `amr_compat_scan`**: Runtime boundary auditor (`OPENFALCON_COMPAT_AUDIT=1|mock`), live Vue 2 VM inspector & single-function QuickJS `BC_VERSION=1`/`5` bytecode disassembler, cross-target JSONL JSAPI flight recorder/replayer (`OPENFALCON_TRACE_JSAPI` / `OPENFALCON_REPLAY_JSAPI`), and offline batch `.amr` / `ELF32` / `ELF64` ABI symbol scanner (`amr_compat_scan`).

## Building

OpenFalcon uses CMake (`CMakeLists.txt`) with a compatibility `Makefile` wrapper supporting six target profiles:

### 1. Host (`x86_64` Wayland desktop window & multi-device simulation)
```bash
make -j$(nproc)
./build/host/miniapp --windowed --profile profiles/youdao-x3s.json --socket /tmp/miniapp-dbg.socket
./build/host/miniapp --windowed --profile profiles/youdao-p5-openpenos.json --socket /tmp/miniapp-dbg.socket
```

### 2. OpenPenOS (`aarch64` Debian Bookworm sysroot, per-board isolated build)
```bash
make -j$(nproc) \
  BOARD=youdao-x3s \
  CROSS_COMPILE=aarch64-linux-gnu- \
  SYSROOT=/path/to/OpenPenOS/build/bookworm-sysroot
```
On target devices, board hardware parameters, screen geometry, and platform quirks are loaded at runtime from `/etc/openfalcon/device_profile.json` (or `--profile <path>` / `OPENFALCON_PROFILE`).

### 3. Stock Youdao P5 (`aarch64` Buildroot `glibc 2.29` sysroot + Wayland)
```bash
make p5-stock -j$(nproc) \
  P5_SYSROOT=/path/to/OpenPenOS/build/p5-sysroot
```

### 4. Stock Youdao R3 (`armv7l` Cortex-A7 `uClibc-ng` + Direct DRM/KMS + Static Cairo/FreeType)
```bash
../scripts/setup-r3-sdk.sh
make r3-stock -j$(nproc)
```

### 5. Stock Youdao X7 Pro (`aarch64` RK3562 `glibc 2.36` / `GLIBCXX 3.4.29` + Direct DRM/KMS + Static Cairo/FreeType)
```bash
../scripts/setup-x7p-sdk.sh
make x7p-stock -j$(nproc)
../scripts/deploy-x7p-stock.sh deploy   # reversible staging under /userdisk/openfalcon ('restore' returns to stock)
```

### 6. Stock Youdao X5 (`armv7l` CV1826 `glibc 2.23` / `GLIBCXX 3.4.22` + Direct Double-Buffered FBDEV + Static Cairo/FreeType)
```bash
../scripts/setup-x5-sdk.sh
make x5-stock -j$(nproc)
```

### 7. 32-bit `uClibc-ng` Compatibility Sub-Engine (`OF_DISPLAY=shm_proxy` for 64-bit Stock Targets)
```bash
# Build 32-bit uClibc dependencies (sqlite3 + mbedTLS libcurl), sub-engine binary, and self-contained runtime pack
make compat32-uclibc-pack -j$(nproc)

# Or build all stock flavors (r3, x5, p5/x3s, x7p) + compat32-uclibc-pack in one command
make stock-all -j$(nproc)
```

## License

MIT License. Bundled third-party components (`third_party/quickjs` and `third_party/vue2`) are distributed under their respective MIT licenses, and `third_party/googlepinyin` (AOSP PinyinIME) is distributed under the Apache License 2.0.

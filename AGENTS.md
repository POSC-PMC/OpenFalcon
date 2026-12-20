# OpenFalcon 子模块 Agent 速查指南

> 当在 `OpenPenOS` 工作区内工作时，请同时遵守根级 [../AGENTS.md](../AGENTS.md) 中的多仓拓扑、跨机型矩阵与 IDA 缓存规范。  
> 完整架构复盘与早期路线图见 [docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md](docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md)；Phase 6 后复盘、弹幕掉帧根因与第三方库选型见 [docs/POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md](docs/POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md)。  
> **自动生成符号与行号速查**：见 [docs/CODE_MAP.md](docs/CODE_MAP.md)（修改大文件后执行 `python3 ../scripts/gen-code-map.py` 刷新，`--check` 校验过期）。

---

## 1. 目录职责边界

| 目录 | 职责说明 |
| :--- | :--- |
| `src/abi/` | Clean-room `JQuick::Json` 与 `IotPackageManager` 桥接 |
| `src/jquick_base/` | `libJQuickBase.so`：`Looper` / `Handler` / `ThreadPool` / `sp<T>` |
| `src/jsapi_proxy/` | `libjsapi_proxy.so`：`ObjectTemplate` 与跨平台 JSAPI 追踪 (`jsapi_trace.cpp`) |
| `src/dom/` | `dom_bindings.cpp` (2,601 LOC，QuickJS 引导/DOM 树/样式/KV)、`dom_canvas2d.cpp` (594 LOC，FNV-1a opcode + 脏子矩形追踪)、`dom_input_events.cpp` (2,282 LOC，命中测试/动画/`onTouch`/按键)、`dom_internal.h` (22 LOC)、`<video>` worker (`dom_video.cpp`, 1.6k LOC)、独立 JS 引导 (`jsfm_pre_vue.js` 2.1k / `jsfm_post_vue.js` 2.4k + `tools/gen_jsfm_header.py`) 与单测 (`jsfm_bootstrap_test.cpp`) |
| `src/layout/` | `flexbox.cpp` (1,012 LOC)、`css_parser.cpp` (1,339 LOC，栈归一化 + FNV-1a `switch` 分发)、`text_breaker.{h,cpp}` (49/401 LOC，`third_party/libunibreak 6.1` UAX #14 + 词元/段落缓存)、`richtext.cpp` (1,504 LOC) |
| `src/renderer/` | `display_list.{h,cpp}` (1,019 LOC，统一后端无关 `DisplayList` 录制/裁剪省略/`z-index` 堆叠)、`wl_gles_renderer.cpp` (2,503 LOC，分页 Skyline Atlas + 16 槽位 Ring VBO + 4 槽位 DMA-BUF `EGLImage` + `<canvas>` 局部 `glTexSubImage2D` + `replayDisplayList`)、`wl_cairo_window.cpp` (2,837 LOC，**三后端共用编译**，Wayland SHM 脏区裁剪 + `replayDisplayList`)、`window_image_cache.cpp` (1,395 LOC)、`window_overlays.cpp` (868 LOC)、`wl_window_internal.h`、`kms_display.cpp` (1,441 LOC，乒乓脏区局部旋转)、`render_pipeline_test.cpp` (848 LOC)、`shm_proxy_display.cpp`、`font_manager.cpp`；辅助头文件：`include/openfalcon/{dirty_region.h,dom_style_fastpath.h,evdev_touch_tracker.h,display_list.h,text_breaker.h}`、`third_party/{stb/stb_rect_pack.h,yyjson,libunibreak}` |
| `src/platform/` | 拆分后的平台模块：`device_profile.cpp` (1.2k LOC)、`sys_config_store.cpp` (351 LOC)、`runtime_env.cpp`（统一 `RuntimeEnvConfig`）、`self_weston_supervisor.cpp` (549 LOC)、`sidecar_registry.{h,cpp}` (97/609，统一 `addons/<id>` 布局与分级驻留策略)、`elf_got_patcher.{h,cpp}` (41/261，共享 GOT/PLT 补丁 + RELRO 恢复)、`mini_json.{h,cpp}` (55/219，基于 `third_party/yyjson 0.13.0`)、`stock_dal_symbols.{h,cpp}` (55/329，原厂 DAL 符号与 `PROT_NONE` 守卫页)、`stock_ocr_voice.cpp` (1,267)、`stock_platform.cpp` (669)、`stock_integration_test.cpp` (355)、`vfs_storage.cpp`、`app_manifest.cpp`、`runtime_capabilities.cpp`、`shell_prefs.cpp`、`edge_gesture.cpp`、`profile_matrix_test.cpp`、`glibc_229_compat.cpp` |
| `src/hal/` | `device_hal.cpp` (467 LOC，`HalWindowBridge` 解耦渲染器 + 统一 grip-hand 回调)、`hal_display_power.cpp` (599 LOC)、`hal_audio_route.cpp` (785 LOC，进程内 `AlsaDyn`)、`hal_connectivity.cpp` (869 LOC，零 fork ioctl/UNIX socket、可 join 异步扫描队列与 DHCP 回退)、`hal_input_keys.cpp` (301 LOC)、`hal_key_policy.h` (181 LOC)、`device_hal_internal.h`、`display_power_test.cpp`、`hal_input_audio_test.cpp` (225 LOC)、`host_audio_mixer.cpp`、`alsa_pcm_ofshm.c` |
| `src/ime/` | 拼音输入法引擎、绘制、LocalSend 接收与单测 (`ime_engine_test.cpp`) |
| `src/ipc/` | `.amr` 包管理 (`pkg_manager.cpp`) 与安全/覆盖单测 (`pkg_security_test.cpp`) |
| `src/jsapi/` | `jsapi_internal.h` (125)、`system_jsapis.cpp` (5,535)、`jsapi_audio_conn.cpp` (905：`volume`/`soundPlayer`/`wifi`/`bluetooth`/`headSetInfo`)、`jsapi_pm_am.cpp` (629：`pm`/`$am`/`updater`/`brightness`)、`jsapi_ai_ocr_asr.cpp` (542：`ocr`/`scan`/`asr`/`voice`/`ai`)、`jsapi_fs_storage.cpp` (1,020)、`jsapi_crypto_zip_sqlite.cpp` (1,330)、`jsapi_http_ws.cpp` (2,356) |
| `src/media/` | `gst_pipeline_underlay.{h,cpp}` (997 LOC，GStreamer 管线改写与 BGRx `<hole>` 帧桥)、`mpv_addon_runner.cpp`、`of_mpv_worker.c`、`openfalcon_mpv_bridge.c`（独立源码化，自动升级 `rkmpp` 零拷贝 `DRMPRIME → RGA2`）、`of_gst_worker.c` |
| `src/runtime/` | `RuntimeHost` 已拆分为 6 模块：`runtime_host.h` (598，`visibility("hidden")`)、`main.cpp` (2,159，引导/`init`/`shutdown`/`runLoop`)、`session_manager.cpp` (4,344，会话/Intent/Service/插件/Sidecar)、`debug_http_server.cpp` (1,752，39 路由)、`subengine_rpc_router.cpp` (889，43 RPC)、`panel_slide_controller.cpp` (862，顶栏滑窗/Shell/IME 同步)；配套：`crash_diagnostics.{h,cpp}` (520)、`elf_abi_probe.{h,cpp}` (627)、`app_plugin_inspector.{h,cpp}` (60/627)、`subengine_host.{h,cpp}` (177/1,517) + `subengine_ipc.h` (441)、`stock_sidecar_coordinator.{h,cpp}` (158/333)、`aid_client.cpp` (202)、`guardrail_rules.{h,cpp}` (521)、`guardrail_policy.cpp` (823)、`cmodule_inspector.cpp` (878)、`vhal.cpp` (1,959)、`vhal_elf_patcher.cpp` (189)、`intent_broker.cpp`、`touch_filter_test.cpp` (405，含 `EvdevTouchTracker` 单测)、`lifecycle_policy_test.cpp`、`guardrail_rules_test.cpp`、`sidecar_lifecycle_test.cpp` (272) |
| `src/stock_sidecar/` | `libof_stock_sidecar.so`（5 模块拆分，零 `JS_`/`JQuick`/`yyjson_` 未定义符号）：`sidecar_internal.h` (377)、`stock_sidecar_preload.cpp` (1,583)、`sidecar_wayland_server.cpp` (858)、`sidecar_virtual_drm_fb.cpp` (1,831)、`sidecar_posix_hooks.cpp` (604)、`sidecar_stock_hooks.cpp` (369)、`sidecar_qjs_polyfills.{h,cpp}` (1,626) |
| `apps/` | 内置 MiniApp：`openpen-home`、`openfalcon-sysui`、`openfalcon-video` |
| `profiles/` | 12 份设备能力 JSON 配置（改硬件差异优先改这里；运行时使用正交能力解析器 `effectiveCompositorTopology()` / `effectiveStockSidecarBackend()` / `effectiveGpuBootstrapPolicy()` / `effectiveRamTier()`） |

---

## 2. 常见任务 → 首读文件与精确行号（零 `grep` 直达表）

| 高频任务 | 首读文件与精确行号 | 补充文档 / 诊断命令 |
| :--- | :--- | :--- |
| **显示 / 弹幕掉帧** | `src/renderer/display_list.cpp` (`L887` `roundedContainerNeedsChildClip`, `L1008` `recordDomDisplayList`)；`wl_gles_renderer.cpp` (`L1169` `resolveTextTex`, `L1454` `resolveCanvasTex`, `L1531` `flushBatch`, `L1887` `replayDisplayList`, `L2259` `renderTargetPass`)；`wl_cairo_window.cpp` (`L1649` `replayDisplayList`, `L2076` `paintNode`, `L2293` `renderAndPresent`)；`src/layout/text_breaker.cpp` (`libunibreak`)；`kms_display.cpp` (`L660` `blitCanvasToTarget`, `L898` `renderAndPresent`) | [POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md](docs/POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md) · [display-rendering-weston-and-greenui-re.md](../docs/re-archive/display-rendering-weston-and-greenui-re.md) · `/displayDiag` |
| **触控偏移 / 去重** | `include/openfalcon/evdev_touch_tracker.h`（共享 5 槽位 MT-B + `yd_hal_tap` 去重 + 坐标映射）；`src/renderer/wl_cairo_window.cpp` (`L828` `initWaylandEvdevFallback`, `L872` `drainWaylandEvdevEvents`, `L2809` `exportTouchDiagJson`)；`kms_display.cpp` (`L421` `initTouch`, `L1118` `drainTslibEvents`, `L1199` `drainEvdevEvents`)；`src/dom/dom_input_events.cpp` (`L1365` `onTouch`) | `touch_filter_test` · `/touchDiag` · `/touchMode` |
| **物理按键 / 息屏 / 背光** | `src/hal/hal_input_keys.cpp` · `hal_key_policy.h` · `hal_display_power.cpp`；`src/runtime/power_manager.cpp`；`src/runtime/subengine_rpc_router.cpp` (`L183` `device.setBrightness`, `L700` `device.setBrightnessPercent`) | [device-sleep-prevention.md](docs/device-sleep-prevention.md) · `display_power_test` · `hal_input_audio_test` |
| **原厂 Sidecar / Hook** | `src/stock_sidecar/stock_sidecar_preload.cpp` · `sidecar_wayland_server.cpp` · `sidecar_virtual_drm_fb.cpp` · `sidecar_stock_hooks.cpp`；`src/runtime/stock_sidecar_coordinator.cpp`；`debug_http_server.cpp` (`L204` `/stock-diag`, `L218` `/sidecar-diag`)；`session_manager.cpp` (`L4338` `hibernateStockSidecar`) | [STOCK_SIDECAR_RE_AND_ADAPTATION.md](docs/STOCK_SIDECAR_RE_AND_ADAPTATION.md) · `sidecar_lifecycle_test` · `miniapp_cli sidecar-diag` |
| **Flutter / mpv 子引擎** | `src/flutter_subengine/main.cpp` (DMA-BUF 4 槽位环 + `EGL_KHR_fence_sync` + `GL_EXT_read_format_bgra`/NEON 回退)；`src/runtime/subengine_host.cpp` (`SCM_RIGHTS` FD 传输)；`src/media/{mpv_addon_runner.cpp,of_mpv_worker.c,openfalcon_mpv_bridge.c,gst_pipeline_underlay.cpp}` | [ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md](docs/ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md) · `../openfalcon-sdk/AGENTS.md` |
| **JSAPI 新增 / 排障** | `src/jsapi/system_jsapis.cpp` (`L282` `global`, `L1024` `systemInfo`, `L3221` Clipboard/IME/Dev)；`jsapi_audio_conn.cpp` (`L55`/`L537`)；`jsapi_pm_am.cpp` (`L54`)；`jsapi_ai_ocr_asr.cpp` (`L55`)；`jsapi_fs_storage.cpp` (`L44`/`L639`/`L760`)；`jsapi_crypto_zip_sqlite.cpp` (`L43`/`L679`/`L777`)；`jsapi_http_ws.cpp` (`L44`/`L1548`) | [CODE_MAP.md](docs/CODE_MAP.md) 第 2 节 · `/mod-diag` · `/trace` |
| **跨机型 Profile / OTA** | `profiles/*.json`；`src/platform/device_profile.cpp` (`L127` `applyStockCfgJson`, `L371` `applyDeviceProfileJsonText`, `L789` `exportEffectiveProfileDiagJson`)；`../openfalcon-hub/scripts/publish-ota.sh` (`L126–L218`, `L303+`)；`../openfalcon-sdk/packages/cli/src/presets.ts`（10 机型自动契约门禁） | `profile_matrix_test` · `../scripts/check-contracts.sh` · `miniapp_cli profile-diag` |
| **构建工具链 / 单测** | `Makefile` · `CMakeLists.txt`（主机单测共享静态库 `of_test_{platform,guardrail,hal}_core`）· `CMakePresets.json` · `cmake/toolchains/*.cmake` · `tools/lib/elf_closure_check.py` · `tools/build-{addon-mpv,compat32,compat-flutter}.sh` | `make check` · `python3 ../scripts/gen-code-map.py --check` |

---

## 3. 构建矩阵与关键编译宏

`Makefile` 为 `CMakeLists.txt` 的薄封装，核心宏决定编译分支：

- `OF_PLATFORM`: `openpenos` | `youdao_stock` | `host`
- `OF_BUILD_TARGET`: `miniapp_bin` | `libfalcon_so`
- `OF_DISPLAY`: `wayland` | `kms` | `shm_proxy`（注意 `wl_cairo_window.cpp` 在三者下均参与编译）
- `OF_GLIBC_COMPAT_229=ON`（`p5-stock`: P5 / X3S / X3 `glibc 2.27`）| `OF_GLIBC_COMPAT_236=ON`（`x7p-stock`: RK3562 全系）
- `OF_STATIC_CAIRO=ON`（`r3-stock` / `x5-stock` / `x7p-stock`）
- `OF_USE_DRM=OFF`（`x5-stock` 强制直写 `fbdev`）

常用构建目标：
```bash
make -j$(nproc)                 # Host (x86_64)
make p5-stock -j$(nproc)        # P5 / X3S / X3 (aarch64 glibc<=2.29 + miniapp64)
make x7p-stock -j$(nproc)       # X7P Std / Y02-1 / X7 / X6P-RK3562 / P6 (aarch64 glibc<=2.36)
make x5-stock -j$(nproc)        # X5 / X6P-CV1826 (armv7l glibc 2.23 fbdev)
make r3-stock -j$(nproc)        # R3 (armv7l uClibc-ng DRM)
make compat32-uclibc-pack       # 32-bit uClibc shm_proxy 子引擎包
make compat-flutter-v1-pack     # FlutterV1 子引擎包
make addon-mpv-v1-pack          # mpv 硬件/软件视频解码扩展包
```

---

## 4. 核心文档与 RE 指南

- [docs/POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md](docs/POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md) — Phase 6 后复盘、弹幕掉帧根因、三方库选型与 Phase 7–10 路线图
- [docs/CODE_MAP.md](docs/CODE_MAP.md) — 自动生成的符号与行号速查表（`../scripts/gen-code-map.py`）
- [docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md](docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md) — 架构复盘、3 处现存隐患与拆分路线图
- [../docs/re-archive/display-rendering-weston-and-greenui-re.md](../docs/re-archive/display-rendering-weston-and-greenui-re.md) — 原厂 `libfalcon.so` / Weston 10 / Mali 渲染能力逆向归档
- [docs/STOCK_SIDECAR_RE_AND_ADAPTATION.md](docs/STOCK_SIDECAR_RE_AND_ADAPTATION.md) — `wl_shell` vs `xdg_wm_base` / `DRMNativeWindow` / `FBNativeWindow` 逆向契约
- [docs/RK3562_GPU_RUNTIME_RE_AND_ADAPTATION.md](docs/RK3562_GPU_RUNTIME_RE_AND_ADAPTATION.md) — RK3562 四变体 Mali/DT 准入与 `finit_module` `-EEXIST` 陷阱
- [docs/ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md](docs/ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md) — Rockchip VPU `rkmpp` + `RGA2` DMA-BUF 视频管线
- [docs/device-sleep-prevention.md](docs/device-sleep-prevention.md) — 全机型休眠/唤醒与防休眠机制
- [docs/stock-falcon-symbols.md](docs/stock-falcon-symbols.md) — 原厂 `libfalcon.so` 关键符号表

---

## 5. 改完代码后的强制最小验证与诊断

任何 C++ 运行时修改提交前，必须通过 Host 构建与 **12 套单测**（或在根仓执行 `make check` 联动契约校验与 Hub Rust 测试）；修改大文件后同步执行 `python3 ../scripts/gen-code-map.py` 刷新 `docs/CODE_MAP.md`：

```bash
make check                      # 构建 build/host 并运行全部 12 套单测：
# ime_engine_test / touch_filter_test / pkg_security_test / profile_matrix_test /
# jsfm_bootstrap_test / lifecycle_policy_test / display_power_test /
# guardrail_rules_test / hal_input_audio_test / stock_integration_test /
# sidecar_lifecycle_test / render_pipeline_test

# 诊断生效设备配置、能力枚举、resolutionTrace 溯源与活跃环境变量
miniapp_cli profile-diag        # 对应运行时 HTTP 端点 /profile-diag
# 诊断原厂 DAL 符号解析、守卫页状态与 OCR/Voice Hook 统计
miniapp_cli stock-diag          # 对应运行时 HTTP 端点 /stock-diag
# 诊断 Sidecar 驻留状态、内存分级阈值、插件缓存与 addons 布局
miniapp_cli sidecar-diag        # 对应运行时 HTTP 端点 /sidecar-diag
```

环境变量读取统一收口于 `include/openfalcon/runtime_env.h`（`readRuntimeEnvSnapshot()`）。同时留意双仓共享文件：`include/openfalcon/openfalcon_game.h` 与 `src/platform/glibc_229_compat.cpp`（与 `../openfalcon-sdk/native/` 保持一致，由 `../scripts/check-contracts.sh` 字节级校验）。

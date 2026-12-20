# OpenFalcon 子模块 Agent 速查指南

> 当在 `OpenPenOS` 工作区内工作时，请同时遵守根级 [../AGENTS.md](../AGENTS.md) 中的多仓拓扑、跨机型矩阵与 IDA 缓存规范。  
> 完整架构复盘、3 处现存隐患与四期重构路线图见 [docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md](docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md)。

---

## 1. 目录职责边界

| 目录 | 职责说明 |
| :--- | :--- |
| `src/abi/` | Clean-room `JQuick::Json` 与 `IotPackageManager` 桥接 |
| `src/jquick_base/` | `libJQuickBase.so`：`Looper` / `Handler` / `ThreadPool` / `sp<T>` |
| `src/jsapi_proxy/` | `libjsapi_proxy.so`：`ObjectTemplate` 与跨平台 JSAPI 追踪 (`jsapi_trace.cpp`) |
| `src/dom/` | DOM 绑定与 Canvas 2D (`dom_bindings.cpp`, 5.3k LOC)、`<video>` worker (`dom_video.cpp`, 1.6k LOC)、独立 JS 引导 (`jsfm_pre_vue.js` 2.1k / `jsfm_post_vue.js` 2.4k + `tools/gen_jsfm_header.py`) 与单测 (`jsfm_bootstrap_test.cpp`) |
| `src/layout/` | Flexbox 布局与富文本 (`flexbox.cpp`, `richtext.cpp`) |
| `src/renderer/` | `wl_gles_renderer.cpp`、`wl_cairo_window.cpp` (5.2k LOC，**三后端共用编译**)、`kms_display.cpp`、`shm_proxy_display.cpp`、`font_manager.cpp` |
| `src/platform/` | 拆分后的平台模块：`device_profile.cpp` (1.2k LOC)、`sys_config_store.cpp` (351 LOC)、`runtime_env.cpp`（统一 `RuntimeEnvConfig`）、`self_weston_supervisor.cpp` (549 LOC)、`sidecar_registry.{h,cpp}` (97/609，统一 `addons/<id>` 布局与分级驻留策略)、`elf_got_patcher.{h,cpp}` (41/261，共享 GOT/PLT 补丁 + RELRO 恢复)、`mini_json.{h,cpp}` (55/423，零依赖 RFC 8259 JSON)、`stock_dal_symbols.{h,cpp}` (55/329，原厂 DAL 符号与 `PROT_NONE` 守卫页)、`stock_ocr_voice.cpp` (1,267)、`stock_platform.cpp` (669)、`stock_integration_test.cpp` (297)、`vfs_storage.cpp`、`app_manifest.cpp`、`runtime_capabilities.cpp`、`shell_prefs.cpp`、`edge_gesture.cpp`、`profile_matrix_test.cpp`、`glibc_229_compat.cpp` |
| `src/hal/` | `device_hal.cpp` (467 LOC，`HalWindowBridge` 解耦渲染器 + 统一 grip-hand 回调)、`hal_display_power.cpp` (599 LOC)、`hal_audio_route.cpp` (785 LOC，进程内 `AlsaDyn`)、`hal_connectivity.cpp` (869 LOC，零 fork ioctl/UNIX socket、可 join 异步扫描队列与 DHCP 回退)、`hal_input_keys.cpp` (301 LOC)、`hal_key_policy.h` (181 LOC)、`device_hal_internal.h`、`display_power_test.cpp`、`hal_input_audio_test.cpp` (225 LOC)、`host_audio_mixer.cpp`、`alsa_pcm_ofshm.c` |
| `src/ime/` | 拼音输入法引擎、绘制、LocalSend 接收与单测 (`ime_engine_test.cpp`) |
| `src/ipc/` | `.amr` 包管理 (`pkg_manager.cpp`) 与安全/覆盖单测 (`pkg_security_test.cpp`) |
| `src/jsapi/` | `jsapi_internal.h`、`jsapi_fs_storage.cpp` (1.0k)、`jsapi_crypto_zip_sqlite.cpp` (1.3k)、`jsapi_http_ws.cpp` (2.4k)、`system_jsapis.cpp` (7.4k LOC：`wifi` 迁移至 `DeviceHalHub`、真实 `bluetooth`/`headSetInfo` JSAPI、原厂 `asr`/`ocr`/`ai` 桥接) |
| `src/media/` | `gst_pipeline_underlay.{h,cpp}` (997 LOC，GStreamer 管线改写与 BGRx `<hole>` 帧桥)、`mpv_addon_runner.cpp`、`of_mpv_worker.c`、`of_gst_worker.c` |
| `src/runtime/` | 主运行时 `main.cpp` (10.2k LOC，新增 `/stock-diag`、`/sidecar-diag`)、`crash_diagnostics.{h,cpp}` (520)、`elf_abi_probe.{h,cpp}` (627)、`app_plugin_inspector.{h,cpp}` (60/627，单遍缓存扫描)、`subengine_host.{h,cpp}` (175/1,376) + `subengine_ipc.h` (302，256KB 分片 IPC)、`stock_sidecar_coordinator.{h,cpp}` (158/333，分级驻留与覆盖免疫)、`aid_client.cpp` (202)、`guardrail_rules.{h,cpp}` (521，零依赖共享规则)、`guardrail_policy.cpp` (814)、`cmodule_inspector.cpp` (878)、`vhal.cpp` (1,959)、`vhal_internal.h`、`vhal_elf_patcher.cpp` (189，复用 `elf_got_patcher`)、`intent_broker.cpp`、`touch_filter_test.cpp`、`lifecycle_policy_test.cpp`、`guardrail_rules_test.cpp`、`sidecar_lifecycle_test.cpp` (272) |
| `src/stock_sidecar/` | `libof_stock_sidecar.so`（5 模块拆分，零 `JS_`/`JQuick` 未定义符号）：`sidecar_internal.h` (377)、`stock_sidecar_preload.cpp` (1,583)、`sidecar_wayland_server.cpp` (858)、`sidecar_virtual_drm_fb.cpp` (1,831)、`sidecar_posix_hooks.cpp` (604)、`sidecar_stock_hooks.cpp` (407)、`sidecar_qjs_polyfills.{h,cpp}` (1,626) |
| `apps/` | 内置 MiniApp：`openpen-home`、`openfalcon-sysui`、`openfalcon-video` |
| `profiles/` | 12 份设备能力 JSON 配置（改硬件差异优先改这里；运行时使用正交能力解析器 `effectiveCompositorTopology()` / `effectiveStockSidecarBackend()` / `effectiveGpuBootstrapPolicy()` / `effectiveRamTier()`） |

---

## 2. 构建矩阵与关键编译宏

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

## 3. 核心文档与 RE 指南

- [docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md](docs/ARCHITECTURE_REVIEW_AND_ROADMAP.md) — 架构复盘、3 处现存隐患与拆分路线图
- [docs/STOCK_SIDECAR_RE_AND_ADAPTATION.md](docs/STOCK_SIDECAR_RE_AND_ADAPTATION.md) — `wl_shell` vs `xdg_wm_base` / `DRMNativeWindow` / `FBNativeWindow` 逆向契约
- [docs/RK3562_GPU_RUNTIME_RE_AND_ADAPTATION.md](docs/RK3562_GPU_RUNTIME_RE_AND_ADAPTATION.md) — RK3562 四变体 Mali/DT 准入与 `finit_module` `-EEXIST` 陷阱
- [docs/ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md](docs/ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md) — Rockchip VPU `rkmpp` + `RGA2` DMA-BUF 视频管线
- [docs/device-sleep-prevention.md](docs/device-sleep-prevention.md) — 全机型休眠/唤醒与防休眠机制
- [docs/stock-falcon-symbols.md](docs/stock-falcon-symbols.md) — 原厂 `libfalcon.so` 关键符号表

---

## 4. 改完代码后的强制最小验证与诊断

任何 C++ 运行时修改提交前，必须通过 Host 构建与 **11 套单测**（或在根仓执行 `make check` 联动契约校验与 Hub Rust 测试）：

```bash
make check                      # 构建 build/host 并运行全部 11 套单测：
# ime_engine_test / touch_filter_test / pkg_security_test / profile_matrix_test /
# jsfm_bootstrap_test / lifecycle_policy_test / display_power_test /
# guardrail_rules_test / hal_input_audio_test / stock_integration_test /
# sidecar_lifecycle_test

# 诊断生效设备配置、能力枚举、resolutionTrace 溯源与活跃环境变量
miniapp_cli profile-diag        # 对应运行时 HTTP 端点 /profile-diag
# 诊断原厂 DAL 符号解析、守卫页状态与 OCR/Voice Hook 统计
miniapp_cli stock-diag          # 对应运行时 HTTP 端点 /stock-diag
# 诊断 Sidecar 驻留状态、内存分级阈值、插件缓存与 addons 布局
miniapp_cli sidecar-diag        # 对应运行时 HTTP 端点 /sidecar-diag
```

环境变量读取统一收口于 `include/openfalcon/runtime_env.h`（`readRuntimeEnvSnapshot()`）。同时留意双仓共享文件：`include/openfalcon/openfalcon_game.h` 与 `src/platform/glibc_229_compat.cpp`（与 `../openfalcon-sdk/native/` 保持一致，由 `../scripts/check-contracts.sh` 字节级校验）。

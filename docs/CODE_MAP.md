# OpenFalcon 自动生成符号与行号速查表（CODE_MAP）

> **本文件由 [scripts/gen-code-map.py](../../scripts/gen-code-map.py) 自动生成，请勿手工编辑。**  
> 修改大文件后运行 `python3 scripts/gen-code-map.py` 刷新；使用 `--check` 可校验是否过期。

## 1. `src/runtime/main.cpp`（10,215 LOC）

### 1.1 `RuntimeHost` 关键方法
| 行号 | 方法 |
| ---: | :--- |
| `L94` | `class RuntimeHost` |
| `L96` | `init` |
| `L949` | `dispatchPackageBridgeEventToSessions` |
| `L975` | `syncPackagesAndNotifyHome` |
| `L1418` | `setShellModeOnMain` |
| `L1870` | `launchApp` |
| `L2788` | `runLoop` |
| `L3575` | `makeSessionHooks` |
| `L4573` | `startAppServiceByKey` |
| `L5215` | `handleSubEngineRpc` |
| `L6544` | `pruneBackgroundSessions` |
| `L7162` | `handleControlCommand` |
| `L9271` | `handlePanelPullMove` |
| `L9425` | `tickPanelSlide` |
| `L9443` | `renderOrCaptureScene` |
| `L9779` | `hibernateStockSidecar` |
| `L10212` | `main` |

### 1.2 调试 HTTP 端点（`handleControlCommand`，共 39 处匹配）
| 行号 | 端点 |
| ---: | :--- |
| `L7163` | `/ping` |
| `L7193` | `/dumpDom` |
| `L7194` | `/eval` |
| `L7195` | `/trace` |
| `L7196` | `/guardrail` |
| `L7198` | `/mod-diag` |
| `L7257` | `/profile-diag` |
| `L7261` | `/stock-diag` |
| `L7275` | `/sidecar-diag` |
| `L7309` | `/touch` |
| `L7365` | `/install` |
| `L7384` | `/uninstall` |
| `L7417` | `/start` |
| `L7447` | `/stop` |
| `L7464` | `/list` |
| `L7478` | `/running` |
| `L7539` | `/capture` |
| `L7565` | `/memoryUsage` |
| `L7656` | `/grip` |
| `L7686` | `/touchMode` |
| `L7704` | `/trimImageCache` |
| `L7716` | `/dumpDom` |
| `L7725` | `/compat` |
| `L7759` | `/dumpVue` |
| `L7798` | `/eval` |
| `L7799` | `/disasm` |
| `L7800` | `/decompile` |
| `L7886` | `/trace` |
| `L7925` | `/guardrail` |
| `L7979` | `/displayDiag` |
| `L7988` | `/touchDiag` |
| `L8010` | `/services` |
| `L8065` | `/logs` |
| `L8090` | `/doctor` |
| `L8186` | `/pkg-diag` |
| `L8216` | `/pkg-reload` |
| `L8242` | `/mod-diag` |
| `L8309` | `/net-diag` |
| `L8631` | `/ime-diag` |

### 1.3 SubEngine RPC 方法（`handleSubEngineRpc`，共 43 项）
| 行号 | RPC 方法 |
| ---: | :--- |
| `L5219` | `device.getInfo` |
| `L5264` | `device.setBrightness` |
| `L5273` | `device.setGripHand` |
| `L5288` | `device.showToast` |
| `L5295` | `audio.getVolume` |
| `L5322` | `audio.getRoute` |
| `L5336` | `audio.setManualSpeaker` |
| `L5346` | `media.updateSession` |
| `L5370` | `media.clearSession` |
| `L5377` | `notification.post` |
| `L5402` | `notification.dismiss` |
| `L5426` | `app.finish` |
| `L5432` | `app.launch` |
| `L5444` | `system.getSnapshot` |
| `L5448` | `shell.getConfig` |
| `L5489` | `shell.switchDesktop` |
| `L5500` | `shell.selectHome` |
| `L5517` | `shell.selectSysUi` |
| `L5528` | `shell.goHome` |
| `L5538` | `shell.openControlShade` |
| `L5547` | `shell.closeControlShade` |
| `L5553` | `shell.openMultitasking` |
| `L5560` | `shell.openSystemSettings` |
| `L5577` | `shell.openStockSettings` |
| `L5585` | `asr.start` |
| `L5588` | `asr.stop` |
| `L5589` | `asr.cancel` |
| `L5601` | `ai.getStatus` |
| `L5612` | `shell.switchToStockRuntime` |
| `L5634` | `pm.listAppsWithVisibility` |
| `L5675` | `pm.setAppVisibility` |
| `L5697` | `pm.hideOpenFalconOnlyOnStock` |
| `L5708` | `pm.getRunningApps` |
| `L5730` | `pm.stopApp` |
| `L5745` | `pm.uninstallApp` |
| `L5781` | `device.setBrightnessPercent` |
| `L5792` | `device.setWifiEnabled` |
| `L5804` | `device.setBluetoothEnabled` |
| `L5816` | `notification.list` |
| `L5838` | `notification.clear` |
| `L5852` | `notification.markRead` |
| `L5861` | `media.getSession` |
| `L5879` | `media.dispatchControl` |

## 2. `src/jsapi/` 模块分段行号

### `src/jsapi/system_jsapis.cpp`（7,398 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L259` | "global" module (Text Input / System Controls) |
| `L1001` | "systemInfo" module |
| `L1091` | "batteryInfo" module |
| `L1107` | "volume" & "soundPlayer" modules |
| `L1589` | "wifi", "bluetooth" & "headSetInfo" modules |
| `L1873` | "pm" & "$am" modules |
| `L2946` | "ocr" / "scan" / "asr" / "voice" / "ai" modules (openpen-aid) |
| `L5022` | Clipboard / WakeLock / IME / Memory / Broadcast / Dev Inspector |

### `src/jsapi/jsapi_fs_storage.cpp`（1,020 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L44` | "fs" module |
| `L639` | "path" module |
| `L760` | "storage" module |

### `src/jsapi/jsapi_crypto_zip_sqlite.cpp`（1,330 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L43` | "crypto" module (RFC 1321 MD5 + Hash class) |
| `L679` | "zip" module (ZipFile + unzip) |
| `L777` | "sqlite3" module (dlopen libsqlite3.so.0) |

### `src/jsapi/jsapi_http_ws.cpp`（2,356 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L44` | "http" / "$http" / "fetch" module |
| `L1548` | Clean-room RFC 6455 WebSocket client |

## 3. 渲染 / 布局 / DOM / SubEngine / VHAL / PMS 关键锚点

### `src/renderer/wl_cairo_window.cpp`（5,530 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L1542` | `void WlCairoWindow::initWaylandEvdevFallback()` |
| `L1663` | `void WlCairoWindow::drainWaylandEvdevEvents()` |
| `L1851` | `bool WlCairoWindow::init(bool x3sStripMode, int logicalW, int logicalH, int stripOffsetY, bool manageSysConfig)` |
| `L2059` | `void WlCairoWindow::shutdown()` |
| `L2515` | `void WlCairoWindow::initHostVfb()` |
| `L3317` | `void WlCairoWindow::paintNode(cairo_t *cr, DomNode *node)` |
| `L4217` | `void WlCairoWindow::paintPowerMenuOverlay(cairo_t *cr)` |
| `L4398` | `void WlCairoWindow::paintIntentChooserOverlay(cairo_t *cr)` |
| `L4659` | `void WlCairoWindow::paintToastOverlay(cairo_t *cr)` |
| `L4707` | `void WlCairoWindow::paintHeadsUpOverlay(cairo_t *cr)` |
| `L4885` | `void WlCairoWindow::paintScene(cairo_t *cr, DomNode *root, bool flip180)` |
| `L4986` | `void WlCairoWindow::renderAndPresent(DomNode *root)` |
| `L5335` | `bool WlCairoWindow::captureViewportPng(const std::string &outPath, DomNode *root)` |
| `L5465` | `std::string WlCairoWindow::exportDisplayDiagJson() const` |
| `L5502` | `std::string WlCairoWindow::exportTouchDiagJson() const` |

### `src/renderer/wl_gles_renderer.cpp`（2,917 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L211` | `bool Gles2Renderer::init(struct wl_display *display, struct wl_surface *surface, int bufW, int bufH)` |
| `L672` | `void Gles2Renderer::shutdown()` |
| `L717` | `uint32_t Gles2Renderer::uploadCairoSurface(cairo_surface_t *surf, uint32_t existingTex, int *outW, int *outH)` |
| `L835` | `const Gles2Renderer::GlTexEntry *Gles2Renderer::resolveImageTex(` |
| `L1128` | `const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveTextTex(` |
| `L1296` | `const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveRichTextTex(` |
| `L1393` | `const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveGradientTex(` |
| `L1474` | `const Gles2Renderer::CanvasTexEntry *Gles2Renderer::resolveCanvasTex(DomNode *node)` |
| `L1521` | `void Gles2Renderer::flushBatch()` |
| `L1672` | `void Gles2Renderer::pushClip(float x, float y, float w, float h, const Radii4 &radii)` |
| `L1732` | `void Gles2Renderer::pushClip(float x, float y, float w, float h, float radius)` |
| `L1736` | `void Gles2Renderer::popClip()` |
| `L1745` | `void Gles2Renderer::emitSolidRoundedRect(float x, float y, float w, float h, const Radii4 &radii,` |
| `L1786` | `void Gles2Renderer::emitSolidRoundedRect(float x, float y, float w, float h, float radius,` |
| `L1791` | `void Gles2Renderer::emitRoundedBorder(float x, float y, float w, float h, const Radii4 &radii, float borderW,` |
| `L1833` | `void Gles2Renderer::emitRoundedBorder(float x, float y, float w, float h, float radius, float borderW,` |
| `L1838` | `void Gles2Renderer::emitTexturedQuad(uint32_t tex, float x, float y, float w, float h,` |
| `L2072` | `void Gles2Renderer::paintNodeGl(DomNode *node,` |
| `L2673` | `void Gles2Renderer::renderTargetPass(int targetW,` |
| `L2804` | `void Gles2Renderer::renderAndPresent(DomNode *root,` |
| `L2841` | `bool Gles2Renderer::captureViewportPng(const std::string &outPath,` |

### `src/renderer/kms_display.cpp`（1,635 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L213` | `bool KmsDisplayBackend::initDrm(const RuntimePlatformProfile &profile)` |
| `L366` | `bool KmsDisplayBackend::initDrm(const RuntimePlatformProfile &) { return false; }` |
| `L369` | `bool KmsDisplayBackend::initFbdev(const RuntimePlatformProfile &profile)` |
| `L421` | `bool KmsDisplayBackend::initTouch(const RuntimePlatformProfile &profile)` |
| `L506` | `bool KmsDisplayBackend::init(const RuntimePlatformProfile &profile, int logicalW, int logicalH)` |
| `L608` | `void KmsDisplayBackend::setScreenPower(bool on)` |
| `L665` | `void KmsDisplayBackend::blitCanvasToTarget(uint8_t *dst, uint32_t dstPitch, int dstW, int dstH, int dstBpp) const` |
| `L897` | `void KmsDisplayBackend::renderAndPresent(const std::function<void(cairo_t *cr)> &paintFn)` |
| `L903` | `void KmsDisplayBackend::renderAndPresent(` |
| `L1148` | `void KmsDisplayBackend::drainTslibEvents()` |
| `L1229` | `void KmsDisplayBackend::drainEvdevEvents()` |
| `L1471` | `bool KmsDisplayBackend::captureRawFramebufferPng(const std::string &outPath) const` |

### `src/layout/flexbox.cpp`（2,202 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L241` | `CssLength parseCssLength(const std::string &raw)` |
| `L286` | `ColorRGBA parseCssColor(const std::string &raw)` |
| `L602` | `void applyStyleProp(ComputedStyle &st, const std::string &rawKey, const std::string &rawVal,` |
| `L1261` | `void measureIntrinsic(DomNode *node, float availW, float vw, float vh, cairo_t *cr,` |
| `L1567` | `void layoutSubtree(DomNode *node, float x, float y, float w, float h,` |
| `L2197` | `void computeFlexLayout(DomNode *root, float viewportW, float viewportH, cairo_t *measureCr)` |

### `src/dom/dom_bindings.cpp`（5,299 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L880` | `JSValue js_of_set_text(JSContext *ctx, JSValueConst, int, JSValueConst *argv)` |
| `L899` | `JSValue js_of_apply_cached_style(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L932` | `JSValue js_of_apply_style_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L1153` | `static JSValue execCanvasOp(DomBridge *bridge, JSContext *ctx, int32_t id, int opArgc, JSValueConst *opArgv)` |
| `L1417` | `JSValue js_of_canvas_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L1521` | `JSValue js_of_canvas_put_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L1594` | `JSValue js_of_video_cmd(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L2297` | `void DomBridge::attachContext(JSContext *ctx, const std::string &vueRuntimeJs,` |
| `L2873` | `void DomBridge::storeCachedStyle(const std::string &cacheKey, const ComputedStyle &st)` |

### `src/flutter_subengine/main.cpp`（2,547 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L683` | `bool run(int argc, char **argv)` |
| `L1038` | `bool initHeadlessEgl()` |
| `L1646` | `uint32_t onGlRequestFbo(const FlutterFrameInfo *info)` |
| `L1735` | `bool onGlPresent()` |
| `L1866` | `bool onSoftwarePresent(const void *allocation, size_t rowBytes, size_t height)` |
| `L1933` | `void onPlatformMessage(const FlutterPlatformMessage *msg)` |
| `L2114` | `void handleTouch(uint32_t rawPhase, uint32_t slot, float x, float y)` |
| `L2198` | `void drainIpc()` |
| `L2337` | `void eventLoop()` |
| `L2365` | `void cleanup()` |

### `src/runtime/subengine_host.cpp`（1,517 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L42` | `SubEngineCandidate detectSubEngineForApp(const std::string &workspaceDir,` |
| `L59` | `bool SubEngineHostController::start(const SubEngineCandidate &cand,` |
| `L556` | `bool SubEngineHostController::startStockSidecar(const openfalcon::RuntimePlatformProfile &profile,` |
| `L876` | `bool SubEngineHostController::waitFirstFrameReady(int timeoutMs)` |
| `L963` | `void SubEngineHostController::shutdown()` |
| `L1238` | `void SubEngineHostController::pollEvents(bool &outDirty,` |

### `src/runtime/vhal.cpp`（1,959 LOC）
| 行号 | 符号签名 |
| ---: | :--- |

### `src/ipc/pkg_manager.cpp`（2,840 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L731` | `bool PackageManager::reload(JSContext *parseCtx)` |

## 4. `openfalcon/src/` 模块文件行数清单

| 目录 | 文件（按 LOC 降序） |
| :--- | :--- |
| `src/abi` | `jquick_pkg_bridge.cpp` (797), `jquick_json.cpp` (573) |
| `src/cli` | `amr_compat_scan.cpp` (2386), `miniapp_cli.cpp` (487) |
| `src/dom` | `dom_bindings.cpp` (5299), `jsfm_post_vue.js` (2443), `jsfm_pre_vue.js` (2136), `dom_video.cpp` (1642), `jsfm_bootstrap_test.cpp` (109), `dom_internal.h` (13) |
| `src/flutter_subengine` | `main.cpp` (2547) |
| `src/hal` | `hal_connectivity.cpp` (869), `host_audio_mixer.cpp` (867), `hal_audio_route.cpp` (785), `hal_display_power.cpp` (599), `device_hal.cpp` (467), `alsa_pcm_ofshm.c` (428), `hal_input_keys.cpp` (301), `hal_input_audio_test.cpp` (225), `alsa_dyn.h` (165), `display_power_test.cpp` (151), `device_hal_internal.h` (35) |
| `src/ime` | `ime_localsend.cpp` (1787), `ime_controller.cpp` (1452), `ime_painter.cpp` (1371), `pinyin_engine.cpp` (1173), `ime_engine_test.cpp` (778) |
| `src/ipc` | `pkg_manager.cpp` (2840), `pkg_security_test.cpp` (663) |
| `src/jquick_base` | `jquick_base.cpp` (1223) |
| `src/jsapi` | `system_jsapis.cpp` (7398), `jsapi_http_ws.cpp` (2356), `jsapi_crypto_zip_sqlite.cpp` (1330), `jsapi_fs_storage.cpp` (1020), `jsapi_internal.h` (81) |
| `src/jsapi_proxy` | `jq_object_tpl.cpp` (1505), `jsapi_proxy.cpp` (1494), `jsapi_trace.cpp` (509) |
| `src/layout` | `flexbox.cpp` (2202), `richtext.cpp` (1499) |
| `src/media` | `of_gst_worker.c` (1164), `gst_pipeline_underlay.cpp` (997), `of_mpv_worker.c` (759), `mpv_addon_runner.cpp` (578), `openfalcon_mpv_bridge.c` (147) |
| `src/platform` | `stock_ocr_voice.cpp` (1267), `device_profile.cpp` (1182), `stock_platform.cpp` (669), `sidecar_registry.cpp` (609), `self_weston_supervisor.cpp` (549), `mini_json.cpp` (423), `sys_config_store.cpp` (351), `stock_dal_symbols.cpp` (329), `stock_integration_test.cpp` (297), `vfs_storage.cpp` (292), `glibc_229_compat.cpp` (262), `openpenos_platform.cpp` (262), `profile_matrix_test.cpp` (262), `elf_got_patcher.cpp` (261), `shell_prefs.cpp` (207), `app_manifest.cpp` (201), `edge_gesture.cpp` (163), `runtime_capabilities.cpp` (160), `runtime_env.cpp` (137), `platform_fs_utils.h` (92) |
| `src/renderer` | `wl_cairo_window.cpp` (5530), `wl_gles_renderer.cpp` (2917), `xdg-shell-client-protocol.h` (2392), `xdg-shell-server-protocol.h` (2392), `kms_display.cpp` (1635), `render_pipeline_test.cpp` (552), `font_manager.cpp` (469), `shm_proxy_display.cpp` (395), `wl_gles_renderer.h` (335), `xdg-shell-protocol.c` (184) |
| `src/runtime` | `main.cpp` (10215), `vhal.cpp` (1959), `subengine_host.cpp` (1517), `audio_player.cpp` (1481), `intent_broker.cpp` (1076), `cmodule_inspector.cpp` (878), `guardrail_policy.cpp` (823), `app_plugin_inspector.cpp` (627), `elf_abi_probe.cpp` (593), `guardrail_rules.cpp` (521), `crash_diagnostics.cpp` (520), `sfx_mixer.cpp` (511), `power_manager.cpp` (397), `media_session.cpp` (345), `stock_sidecar_coordinator.cpp` (333), `compat_audit.cpp` (306), `sidecar_lifecycle_test.cpp` (272), `guardrail_rules_test.cpp` (255), `lifecycle_policy_test.cpp` (247), `notification_center.cpp` (208), `touch_filter_test.cpp` (207), `aid_client.cpp` (202), `vhal_elf_patcher.cpp` (189), `subengine_host.h` (179), `stock_sidecar_coordinator.h` (158), `app_plugin_inspector.h` (60), `elf_abi_probe.h` (57), `crash_diagnostics.h` (32), `vhal_internal.h` (23), `host_main.cpp` (8) |
| `src/stock_sidecar` | `sidecar_virtual_drm_fb.cpp` (1831), `sidecar_qjs_polyfills.cpp` (1626), `stock_sidecar_preload.cpp` (1583), `sidecar_wayland_server.cpp` (858), `sidecar_posix_hooks.cpp` (604), `sidecar_stock_hooks.cpp` (407), `sidecar_internal.h` (377), `sidecar_qjs_polyfills.h` (27) |


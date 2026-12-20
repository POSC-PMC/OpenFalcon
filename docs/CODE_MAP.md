# OpenFalcon 自动生成符号与行号速查表（CODE_MAP）

> **本文件由 [scripts/gen-code-map.py](../../scripts/gen-code-map.py) 自动生成，请勿手工编辑。**  
> 修改大文件后运行 `python3 scripts/gen-code-map.py` 刷新；使用 `--check` 可校验是否过期。

## 1. `RuntimeHost`（`runtime_host.h` 598 LOC · `main.cpp` 2,159 LOC）

### 1.1 `RuntimeHost` 关键方法
| 文件 | 行号 | 方法 |
| :--- | ---: | :--- |
| `src/runtime/main.cpp` | `L8` | `init` |
| `src/runtime/main.cpp` | `L939` | `runLoop` |
| `src/runtime/main.cpp` | `L1982` | `falcon_entry` |
| `src/runtime/main.cpp` | `L2156` | `main` |
| `src/runtime/session_manager.cpp` | `L11` | `dispatchPackageBridgeEventToSessions` |
| `src/runtime/session_manager.cpp` | `L37` | `syncPackagesAndNotifyHome` |
| `src/runtime/session_manager.cpp` | `L399` | `launchApp` |
| `src/runtime/session_manager.cpp` | `L1501` | `makeSessionHooks` |
| `src/runtime/session_manager.cpp` | `L2499` | `startAppServiceByKey` |
| `src/runtime/session_manager.cpp` | `L3162` | `pruneBackgroundSessions` |
| `src/runtime/session_manager.cpp` | `L4246` | `ensureStockSidecarAlive` |
| `src/runtime/session_manager.cpp` | `L4338` | `hibernateStockSidecar` |
| `src/runtime/panel_slide_controller.cpp` | `L296` | `setShellModeOnMain` |
| `src/runtime/panel_slide_controller.cpp` | `L517` | `handlePanelPullMove` |
| `src/runtime/panel_slide_controller.cpp` | `L671` | `tickPanelSlide` |
| `src/runtime/panel_slide_controller.cpp` | `L689` | `renderOrCaptureScene` |
| `src/runtime/subengine_rpc_router.cpp` | `L134` | `handleSubEngineRpc` |
| `src/runtime/debug_http_server.cpp` | `L105` | `handleControlCommand` |

### 1.2 调试 HTTP 端点（`src/runtime/debug_http_server.cpp`，共 39 处匹配）
| 行号 | 端点 |
| ---: | :--- |
| `L106` | `/ping` |
| `L136` | `/dumpDom` |
| `L137` | `/eval` |
| `L138` | `/trace` |
| `L139` | `/guardrail` |
| `L141` | `/mod-diag` |
| `L200` | `/profile-diag` |
| `L204` | `/stock-diag` |
| `L218` | `/sidecar-diag` |
| `L252` | `/touch` |
| `L308` | `/install` |
| `L327` | `/uninstall` |
| `L360` | `/start` |
| `L390` | `/stop` |
| `L407` | `/list` |
| `L421` | `/running` |
| `L482` | `/capture` |
| `L508` | `/memoryUsage` |
| `L599` | `/grip` |
| `L629` | `/touchMode` |
| `L647` | `/trimImageCache` |
| `L659` | `/dumpDom` |
| `L668` | `/compat` |
| `L702` | `/dumpVue` |
| `L741` | `/eval` |
| `L742` | `/disasm` |
| `L743` | `/decompile` |
| `L829` | `/trace` |
| `L868` | `/guardrail` |
| `L922` | `/displayDiag` |
| `L931` | `/touchDiag` |
| `L953` | `/services` |
| `L1008` | `/logs` |
| `L1033` | `/doctor` |
| `L1129` | `/pkg-diag` |
| `L1159` | `/pkg-reload` |
| `L1185` | `/mod-diag` |
| `L1252` | `/net-diag` |
| `L1574` | `/ime-diag` |

### 1.3 SubEngine RPC 方法（`src/runtime/subengine_rpc_router.cpp`，共 43 项）
| 行号 | RPC 方法 |
| ---: | :--- |
| `L138` | `device.getInfo` |
| `L183` | `device.setBrightness` |
| `L192` | `device.setGripHand` |
| `L207` | `device.showToast` |
| `L214` | `audio.getVolume` |
| `L241` | `audio.getRoute` |
| `L255` | `audio.setManualSpeaker` |
| `L265` | `media.updateSession` |
| `L289` | `media.clearSession` |
| `L296` | `notification.post` |
| `L321` | `notification.dismiss` |
| `L345` | `app.finish` |
| `L351` | `app.launch` |
| `L363` | `system.getSnapshot` |
| `L367` | `shell.getConfig` |
| `L408` | `shell.switchDesktop` |
| `L419` | `shell.selectHome` |
| `L436` | `shell.selectSysUi` |
| `L447` | `shell.goHome` |
| `L457` | `shell.openControlShade` |
| `L466` | `shell.closeControlShade` |
| `L472` | `shell.openMultitasking` |
| `L479` | `shell.openSystemSettings` |
| `L496` | `shell.openStockSettings` |
| `L504` | `asr.start` |
| `L507` | `asr.stop` |
| `L508` | `asr.cancel` |
| `L520` | `ai.getStatus` |
| `L531` | `shell.switchToStockRuntime` |
| `L553` | `pm.listAppsWithVisibility` |
| `L594` | `pm.setAppVisibility` |
| `L616` | `pm.hideOpenFalconOnlyOnStock` |
| `L627` | `pm.getRunningApps` |
| `L649` | `pm.stopApp` |
| `L664` | `pm.uninstallApp` |
| `L700` | `device.setBrightnessPercent` |
| `L711` | `device.setWifiEnabled` |
| `L723` | `device.setBluetoothEnabled` |
| `L735` | `notification.list` |
| `L757` | `notification.clear` |
| `L771` | `notification.markRead` |
| `L780` | `media.getSession` |
| `L798` | `media.dispatchControl` |

## 2. `src/jsapi/` 模块分段行号

### `src/jsapi/system_jsapis.cpp`（5,535 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L282` | "global" module (Text Input / System Controls) |
| `L1024` | "systemInfo" module |
| `L1114` | "batteryInfo" module |
| `L3221` | Clipboard / WakeLock / IME / Memory / Broadcast / Dev Inspector |

### `src/jsapi/jsapi_audio_conn.cpp`（905 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L55` | "volume" & "soundPlayer" modules |
| `L537` | "wifi", "bluetooth" & "headSetInfo" modules |

### `src/jsapi/jsapi_pm_am.cpp`（629 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L54` | "pm" & "$am" modules |

### `src/jsapi/jsapi_ai_ocr_asr.cpp`（542 LOC）
| 行号 | 分段 / 模块 |
| ---: | :--- |
| `L55` | "ocr" / "scan" / "asr" / "voice" / "ai" modules (openpen-aid) |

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

### `src/renderer/display_list.cpp`（1,019 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L11` | `DisplayRadii4 normalizeDisplayRadii4(DisplayRadii4 r, float w, float h)` |
| `L35` | `DisplayRadii4 resolveNodeRadii4(const ComputedStyle &st, float w, float h)` |
| `L887` | `bool roundedContainerNeedsChildClip(DomNode *node, const DisplayRadii4 &r)` |
| `L944` | `ImageFitMode resolveNodeImageFitMode(const DomNode *node, std::string *outLegacyResizeKey)` |
| `L973` | `void computeImageFitRect(ImageFitMode mode,` |
| `L1008` | `void recordDomDisplayList(DomNode *root, const DisplayListRecordParams &params, DisplayList &outList)` |

### `src/renderer/wl_cairo_window.cpp`（2,837 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L828` | `void WlCairoWindow::initWaylandEvdevFallback()` |
| `L872` | `void WlCairoWindow::drainWaylandEvdevEvents()` |
| `L888` | `bool WlCairoWindow::init(bool x3sStripMode, int logicalW, int logicalH, int stripOffsetY, bool manageSysConfig)` |
| `L1096` | `void WlCairoWindow::shutdown()` |
| `L1485` | `void WlCairoWindow::initHostVfb()` |
| `L1649` | `void WlCairoWindow::replayDisplayList(cairo_t *cr, const DisplayList &dl)` |
| `L2076` | `void WlCairoWindow::paintNode(cairo_t *cr, DomNode *node)` |
| `L2189` | `void WlCairoWindow::paintScene(cairo_t *cr, DomNode *root, bool flip180)` |
| `L2293` | `void WlCairoWindow::renderAndPresent(DomNode *root)` |
| `L2642` | `bool WlCairoWindow::captureViewportPng(const std::string &outPath, DomNode *root)` |
| `L2772` | `std::string WlCairoWindow::exportDisplayDiagJson() const` |
| `L2809` | `std::string WlCairoWindow::exportTouchDiagJson() const` |

### `src/renderer/window_image_cache.cpp`（1,395 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L755` | `void WlCairoWindow::clearScaledSprites()` |
| `L778` | `void WlCairoWindow::invalidateCachedImage(const std::string &src)` |
| `L831` | `void WlCairoWindow::trimImageCache()` |
| `L879` | `void WlCairoWindow::insertImageCacheEntry(const std::string &src, cairo_surface_t *surf, int origW, int origH,` |
| `L935` | `void WlCairoWindow::drainCompletedImageDecodes()` |
| `L964` | `cairo_surface_t *WlCairoWindow::resolveImageSurface(const std::string &src, DomNode *ownerNode)` |
| `L1288` | `cairo_surface_t *WlCairoWindow::resolveScaledSprite(const std::string &src,` |

### `src/renderer/window_overlays.cpp`（868 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L19` | `void WlCairoWindow::showToast(const std::string &msg, int64_t durationMs)` |
| `L37` | `void WlCairoWindow::showHeadsUpBanner(uint64_t id,` |
| `L65` | `void WlCairoWindow::openIme(const std::string &uuid, const std::string &initialText,` |
| `L278` | `void WlCairoWindow::paintPowerMenuOverlay(cairo_t *cr)` |
| `L459` | `void WlCairoWindow::paintIntentChooserOverlay(cairo_t *cr)` |
| `L720` | `void WlCairoWindow::paintToastOverlay(cairo_t *cr)` |
| `L759` | `std::string WlCairoWindow::hudOverlaySignature() const` |
| `L768` | `void WlCairoWindow::paintHeadsUpOverlay(cairo_t *cr)` |

### `src/renderer/wl_gles_renderer.cpp`（2,503 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L212` | `bool Gles2Renderer::init(struct wl_display *display, struct wl_surface *surface, int bufW, int bufH)` |
| `L673` | `void Gles2Renderer::shutdown()` |
| `L718` | `uint32_t Gles2Renderer::uploadCairoSurface(cairo_surface_t *surf, uint32_t existingTex, int *outW, int *outH)` |
| `L876` | `const Gles2Renderer::GlTexEntry *Gles2Renderer::resolveImageTex(` |
| `L1169` | `const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveTextTex(` |
| `L1276` | `const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveRichTextTex(` |
| `L1373` | `const Gles2Renderer::TextTexEntry *Gles2Renderer::resolveGradientTex(` |
| `L1454` | `const Gles2Renderer::CanvasTexEntry *Gles2Renderer::resolveCanvasTex(DomNode *node)` |
| `L1531` | `void Gles2Renderer::flushBatch()` |
| `L1570` | `void Gles2Renderer::pushClip(float x, float y, float w, float h, const Radii4 &radii)` |
| `L1630` | `void Gles2Renderer::pushClip(float x, float y, float w, float h, float radius)` |
| `L1634` | `void Gles2Renderer::popClip()` |
| `L1643` | `void Gles2Renderer::emitSolidRoundedRect(float x, float y, float w, float h, const Radii4 &radii,` |
| `L1684` | `void Gles2Renderer::emitSolidRoundedRect(float x, float y, float w, float h, float radius,` |
| `L1689` | `void Gles2Renderer::emitRoundedBorder(float x, float y, float w, float h, const Radii4 &radii, float borderW,` |
| `L1731` | `void Gles2Renderer::emitRoundedBorder(float x, float y, float w, float h, float radius, float borderW,` |
| `L1736` | `void Gles2Renderer::emitTexturedQuad(uint32_t tex, float x, float y, float w, float h,` |
| `L1887` | `void Gles2Renderer::replayDisplayList(const DisplayList &dl,` |
| `L2222` | `void Gles2Renderer::paintNodeGl(DomNode *node,` |
| `L2259` | `void Gles2Renderer::renderTargetPass(int targetW,` |
| `L2390` | `void Gles2Renderer::renderAndPresent(DomNode *root,` |
| `L2427` | `bool Gles2Renderer::captureViewportPng(const std::string &outPath,` |

### `src/renderer/kms_display.cpp`（1,441 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L213` | `bool KmsDisplayBackend::initDrm(const RuntimePlatformProfile &profile)` |
| `L366` | `bool KmsDisplayBackend::initDrm(const RuntimePlatformProfile &) { return false; }` |
| `L369` | `bool KmsDisplayBackend::initFbdev(const RuntimePlatformProfile &profile)` |
| `L421` | `bool KmsDisplayBackend::initTouch(const RuntimePlatformProfile &profile)` |
| `L490` | `bool KmsDisplayBackend::init(const RuntimePlatformProfile &profile, int logicalW, int logicalH)` |
| `L603` | `void KmsDisplayBackend::setScreenPower(bool on)` |
| `L660` | `void KmsDisplayBackend::blitCanvasToTarget(uint8_t *dst, uint32_t dstPitch, int dstW, int dstH, int dstBpp) const` |
| `L892` | `void KmsDisplayBackend::renderAndPresent(const std::function<void(cairo_t *cr)> &paintFn)` |
| `L898` | `void KmsDisplayBackend::renderAndPresent(` |
| `L1118` | `void KmsDisplayBackend::drainTslibEvents()` |
| `L1199` | `void KmsDisplayBackend::drainEvdevEvents()` |
| `L1277` | `bool KmsDisplayBackend::captureRawFramebufferPng(const std::string &outPath) const` |

### `src/layout/flexbox.cpp`（1,012 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L71` | `void measureIntrinsic(DomNode *node, float availW, float vw, float vh, cairo_t *cr,` |
| `L377` | `void layoutSubtree(DomNode *node, float x, float y, float w, float h,` |
| `L1007` | `void computeFlexLayout(DomNode *root, float viewportW, float viewportH, cairo_t *measureCr)` |

### `src/layout/css_parser.cpp`（1,339 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L580` | `CssLength parseCssLength(const std::string &raw)` |
| `L605` | `ColorRGBA parseCssColor(const std::string &raw)` |
| `L683` | `void applyStyleProp(ComputedStyle &st, const std::string &rawKey, const std::string &rawVal,` |

### `src/layout/text_breaker.cpp`（401 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L156` | `double measureCachedTextAdvance(cairo_t *cr,` |
| `L168` | `std::vector<size_t> computeUax14BreakOffsets(std::string_view para,` |
| `L192` | `WrappedTextResult wrapPlainText(cairo_t *cr,` |

### `src/dom/dom_bindings.cpp`（2,601 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L878` | `JSValue js_of_set_text(JSContext *ctx, JSValueConst, int, JSValueConst *argv)` |
| `L897` | `JSValue js_of_apply_cached_style(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L930` | `JSValue js_of_apply_style_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L1151` | `JSValue js_of_video_cmd(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L1854` | `void DomBridge::attachContext(JSContext *ctx, const std::string &vueRuntimeJs,` |
| `L2430` | `void DomBridge::storeCachedStyle(const std::string &cacheKey, const ComputedStyle &st)` |

### `src/dom/dom_canvas2d.cpp`（594 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L89` | `JSValue execCanvasOp(DomBridge *bridge, JSContext *ctx, int32_t id, int opArgc, JSValueConst *opArgv)` |
| `L412` | `JSValue js_of_canvas_cmd(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L420` | `JSValue js_of_canvas_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L455` | `JSValue js_of_image_probe(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L475` | `JSValue js_of_canvas_get_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |
| `L524` | `JSValue js_of_canvas_put_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv)` |

### `src/dom/dom_input_events.cpp`（2,282 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L488` | `bool computeNodeScreenRect(DomNode *node, float vw, float vh,` |
| `L1085` | `int64_t DomBridge::tickAnimations(int64_t nowMs)` |
| `L1365` | `void DomBridge::onTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot)` |
| `L2228` | `bool DomBridge::dispatchNavigateBack()` |

### `src/flutter_subengine/main.cpp`（2,542 LOC）
| 行号 | 符号签名 |
| ---: | :--- |
| `L678` | `bool run(int argc, char **argv)` |
| `L1033` | `bool initHeadlessEgl()` |
| `L1641` | `uint32_t onGlRequestFbo(const FlutterFrameInfo *info)` |
| `L1730` | `bool onGlPresent()` |
| `L1861` | `bool onSoftwarePresent(const void *allocation, size_t rowBytes, size_t height)` |
| `L1928` | `void onPlatformMessage(const FlutterPlatformMessage *msg)` |
| `L2109` | `void handleTouch(uint32_t rawPhase, uint32_t slot, float x, float y)` |
| `L2193` | `void drainIpc()` |
| `L2332` | `void eventLoop()` |
| `L2360` | `void cleanup()` |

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
| `src/abi` | `jquick_pkg_bridge.cpp` (797), `jquick_json.cpp` (459) |
| `src/cli` | `amr_compat_scan.cpp` (2386), `miniapp_cli.cpp` (481) |
| `src/dom` | `dom_bindings.cpp` (2601), `jsfm_post_vue.js` (2443), `dom_input_events.cpp` (2282), `jsfm_pre_vue.js` (2136), `dom_video.cpp` (1642), `dom_canvas2d.cpp` (594), `jsfm_bootstrap_test.cpp` (109), `dom_internal.h` (22) |
| `src/flutter_subengine` | `main.cpp` (2542) |
| `src/hal` | `hal_connectivity.cpp` (869), `host_audio_mixer.cpp` (867), `hal_audio_route.cpp` (785), `hal_display_power.cpp` (599), `device_hal.cpp` (467), `alsa_pcm_ofshm.c` (428), `hal_input_keys.cpp` (301), `hal_input_audio_test.cpp` (225), `alsa_dyn.h` (165), `display_power_test.cpp` (151), `device_hal_internal.h` (35) |
| `src/ime` | `ime_localsend.cpp` (1787), `ime_controller.cpp` (1452), `ime_painter.cpp` (1371), `pinyin_engine.cpp` (1173), `ime_engine_test.cpp` (778) |
| `src/ipc` | `pkg_manager.cpp` (2840), `pkg_security_test.cpp` (663) |
| `src/jquick_base` | `jquick_base.cpp` (1223) |
| `src/jsapi` | `system_jsapis.cpp` (5535), `jsapi_http_ws.cpp` (2356), `jsapi_crypto_zip_sqlite.cpp` (1330), `jsapi_fs_storage.cpp` (1020), `jsapi_audio_conn.cpp` (905), `jsapi_pm_am.cpp` (629), `jsapi_ai_ocr_asr.cpp` (542), `jsapi_internal.h` (125) |
| `src/jsapi_proxy` | `jq_object_tpl.cpp` (1505), `jsapi_proxy.cpp` (1494), `jsapi_trace.cpp` (509) |
| `src/layout` | `richtext.cpp` (1504), `css_parser.cpp` (1339), `flexbox.cpp` (1012), `text_breaker.cpp` (401) |
| `src/media` | `of_gst_worker.c` (1164), `gst_pipeline_underlay.cpp` (997), `of_mpv_worker.c` (759), `mpv_addon_runner.cpp` (578), `openfalcon_mpv_bridge.c` (147) |
| `src/platform` | `stock_ocr_voice.cpp` (1267), `device_profile.cpp` (1182), `stock_platform.cpp` (669), `sidecar_registry.cpp` (609), `self_weston_supervisor.cpp` (549), `stock_integration_test.cpp` (355), `sys_config_store.cpp` (351), `stock_dal_symbols.cpp` (329), `vfs_storage.cpp` (292), `glibc_229_compat.cpp` (262), `profile_matrix_test.cpp` (262), `elf_got_patcher.cpp` (261), `openpenos_platform.cpp` (234), `mini_json.cpp` (219), `shell_prefs.cpp` (207), `app_manifest.cpp` (201), `edge_gesture.cpp` (163), `runtime_capabilities.cpp` (160), `runtime_env.cpp` (137), `platform_fs_utils.h` (92) |
| `src/renderer` | `wl_cairo_window.cpp` (2837), `wl_gles_renderer.cpp` (2503), `xdg-shell-client-protocol.h` (2392), `xdg-shell-server-protocol.h` (2392), `kms_display.cpp` (1441), `window_image_cache.cpp` (1395), `display_list.cpp` (1019), `window_overlays.cpp` (868), `render_pipeline_test.cpp` (848), `font_manager.cpp` (469), `shm_proxy_display.cpp` (395), `wl_gles_renderer.h` (344), `xdg-shell-protocol.c` (184), `wl_window_internal.h` (23) |
| `src/runtime` | `session_manager.cpp` (4344), `main.cpp` (2159), `vhal.cpp` (1959), `debug_http_server.cpp` (1752), `subengine_host.cpp` (1517), `audio_player.cpp` (1481), `intent_broker.cpp` (1076), `subengine_rpc_router.cpp` (889), `cmodule_inspector.cpp` (878), `panel_slide_controller.cpp` (862), `guardrail_policy.cpp` (823), `app_plugin_inspector.cpp` (627), `runtime_host.h` (598), `elf_abi_probe.cpp` (593), `guardrail_rules.cpp` (521), `crash_diagnostics.cpp` (520), `sfx_mixer.cpp` (511), `touch_filter_test.cpp` (405), `power_manager.cpp` (397), `media_session.cpp` (345), `stock_sidecar_coordinator.cpp` (333), `compat_audit.cpp` (306), `sidecar_lifecycle_test.cpp` (272), `guardrail_rules_test.cpp` (255), `lifecycle_policy_test.cpp` (247), `notification_center.cpp` (208), `aid_client.cpp` (202), `vhal_elf_patcher.cpp` (189), `subengine_host.h` (179), `stock_sidecar_coordinator.h` (158), `app_plugin_inspector.h` (60), `elf_abi_probe.h` (57), `crash_diagnostics.h` (32), `vhal_internal.h` (23), `host_main.cpp` (8) |
| `src/stock_sidecar` | `sidecar_virtual_drm_fb.cpp` (1831), `sidecar_qjs_polyfills.cpp` (1626), `stock_sidecar_preload.cpp` (1583), `sidecar_wayland_server.cpp` (858), `sidecar_posix_hooks.cpp` (604), `sidecar_internal.h` (377), `sidecar_stock_hooks.cpp` (369), `sidecar_qjs_polyfills.h` (27) |


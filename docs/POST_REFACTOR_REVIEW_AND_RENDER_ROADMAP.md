# OpenFalcon Post-Phase-6 深度架构复盘、显示/弹幕掉帧剖析与三方库演进路线图

> **审计基线**：`OpenPenOS@048c507` + `openfalcon@a6eb455` + `openfalcon-hub@949bddb` + `openfalcon-sdk@04d017a` + `piliplus-openfalcon@304521b`（审计时间：2026-12-20）  
> **前序文档**：Phase 0–6 落地记录见 [ARCHITECTURE_REVIEW_AND_ROADMAP.md](ARCHITECTURE_REVIEW_AND_ROADMAP.md)；原厂显示/脏矩形/Weston/Mali 逆向证据见 [../../docs/re-archive/display-rendering-weston-and-greenui-re.md](../../docs/re-archive/display-rendering-weston-and-greenui-re.md)；自动生成的精确行号导航见 [CODE_MAP.md](CODE_MAP.md)。

---

## 一、Phase 0–6 之后的现状评估：为什么仍会“改一处坏多处 / 跨机型误伤”

Phase 0–6 已成功落地多项关键治理：三端护栏规则合一（`guardrail_rules.{h,cpp}`）、`SidecarRegistry` 统一布局、`stock_sidecar/` 5 模块拆分、`DeviceHalHub` 零 fork、`jsfm_{pre,post}_vue.js` 独立源码化以及 11 套主机 C++ 单测（`make check`）。

但在代码体量跨过 **122k LOC**（`openfalcon/src + include + tools`）之后，仍存在 **5 条核心结构断裂带**，它们是近期“改 Bug 引入新 Bug、修 A 机型坏 B 机型”的残余根因：

### 1. 四大残余巨石文件仍占 28,268 LOC（占 C++ 主体约 23%）

| 文件 | 当前行数 | 条件宏 / 全局静态 | 残余混杂职责与风险 |
| :--- | ---: | :--- | :--- |
| `src/runtime/main.cpp` | **10,215** | **80 处 `#if/#ifdef`** | `class RuntimeHost`（`L94–L10038`，**9,944 行全部内联在匿名命名空间单类中，无头文件边界**），仍混杂会话/后台服务生命周期、SubEngine RPC 路由（`handleSubEngineRpc` `L5215+`）、~2,100 行手写调试 HTTP 服务端（`handleControlCommand` `L7162+`）、顶部下拉物理动画（`L9271+`）与 `StockSidecar` 休眠协调 |
| `src/jsapi/system_jsapis.cpp` | **7,398** | **17 处可变 `static`** | 仍堆叠 8 个互不相关业务域：`global`/IME（`L259`）、`systemInfo`/`batteryInfo`（`L1001`/`L1091`）、`volume`/`soundPlayer`（`L1107`）、`wifi`/`bluetooth`/`headSetInfo`（`L1589`）、`pm`/`$am`（`L1873`）、`ocr`/`asr`/`ai`（`L2946`）、Clipboard/WakeLock/Broadcast/Inspector（`L5022`） |
| `src/dom/dom_bindings.cpp` | **5,331** | + `jsfm_{pre,post}_vue.js` (4,558) + `sim-runtime.js` (2,802) | **共 12,691 LOC**；DOM 树变更与 `<canvas>` 2D Cairo 绘制耦合，且真机 JSFM 与 SDK 浏览器模拟器 `sim-runtime.js` 双轨手工维护，极易语义漂移 |
| `src/renderer/wl_cairo_window.cpp` | **5,324** | **70 处 `#if/#ifdef`** | 虽名为 `WlCairoWindow`，却被 `wayland` / `kms` / `shm_proxy` **全部三种显示后端共同编译**，内嵌 Wayland 客户端协议、原厂 `evdev` 触控回退、异步图片下载解码池、CPU Cairo 全套 DOM 绘制（`paintNode` `L3298–L3975`）以及 ~600 行硬编码 C++ Cairo 系统弹窗（`PowerMenu`/`IntentChooser`/`Toast`/`HeadsUpBanner` `L4136–L4734`） |

### 2. 双渲染后端手工双写（`WlCairoWindow::paintNode` vs `Gles2Renderer::paintNodeGl`）
`wl_cairo_window.cpp:3298–3975` 与 `wl_gles_renderer.cpp:1593–2134` 各自维护了一套 540–680 行的递归 DOM 绘制与裁剪实现。任何 CSS 属性、圆角裁剪、`<hole>` 穿透、`<seekbar>` 或文字排版改动都必须在两套语义略异的代码里改两遍；漏改或边界微差即表现为**“GPU 机型（P5/X7P）正常、CPU 机型（X5/R3/X7 `orange`）破损”**或反之。

### 3. 双份原厂 `evdev` 多点触控状态机
`WlCairoWindow::drainWaylandEvdevEvents`（`wl_cairo_window.cpp:1540+`）与 `KmsDisplayBackend::drainEvdevEvents`（`kms_display.cpp:1118+`）各自独立维护 5 槽位 MT-B 与 `yd_hal_tap` 合成触控过滤逻辑。修复某一类触摸屏（如 `sitronix_ts_spi` 去重或 `hyn_ts` 偏移）时，必须手动同步两处。

### 4. 单线程“JS + 布局 + 光栅化 + 显示提交”串行主循环
对比逆向确认的原厂 `WLNativeWindow::draw @ 0x290670`（主线程只录制 `DisplayListOp`，投递独立 `JQuick::HandlerThread("render")` 执行 `syncDraw`），OpenFalcon 仍在单线程串行执行 QuickJS 回调、Flexbox 布局、FreeType/Cairo 文字光栅化与 EGL/DRM 提交。任何一次文字测量或图片上传抖动都会直接卡住触控与帧提交。

### 5. 多仓契约盲区
- `openfalcon-hub`、`openfalcon-sdk`、`piliplus-openfalcon` 仍未通过 `.gitmodules` 或版本锁文件锁定兼容基线；
- `scripts/check-contracts.sh` 已守护 `openfalcon_game.h`、`glibc_229_compat.cpp`、`boards/*/openfalcon_profile.json` 和 OTA 路由，但**尚未校验 `openfalcon-sdk/packages/cli/src/presets.ts` 与 `openfalcon/profiles/*.json` 的分辨率/能力字段一致性**。

---

## 二、编译与构建系统混乱点审计与整洁化蓝图

| 问题位置 | 混乱表现与隐患 | 整洁化方案 |
| :--- | :--- | :--- |
| **`openfalcon/CMakeLists.txt:55–205`** | 手工使用 `-nostdinc` / `-nostdinc++` 并向上爬 5 层目录猜测 GCC 头文件路径，**混用宿主机高版本 GCC 的 `libstdc++` 头文件去链接目标机旧版 `libstdc++.so.6.0.27/29`**——这正是此前诱发 `CXXABI_1.3.15` `__cxa_call_terminate` 等符号泄漏问题的根因 | 拆分为标准 `cmake/toolchains/{p5-glibc229,x7p-glibc236,x5-armv7-glibc223,r3-armv7-uclibc,bookworm-arm64}.cmake` 与 `CMakePresets.json`，彻底移除手工路径猜测 |
| **`openfalcon/CMakeLists.txt:751–901`** | 11 套主机 C++ 单测无共享 `STATIC`/`OBJECT` 库目标，每个 `add_executable(*_test ...)` 手工罗列 8–15 个 `.cpp` 并依赖 `--gc-sections` 裁剪未使用符号；`make check` 时 `${OF_PLATFORM_CORE_SRCS}` 被重复编译 **7 遍** | 抽离 `of_platform_core`、`of_hal_core`、`of_guardrail_core` 静态库目标供主运行时与 11 套单测共用，显著缩短增量构建与单测耗时 |
| **`openfalcon/CMakeLists.txt:308–328` + `Makefile:89–128`** | 顶层用 `if(OF_BUILD_FLUTTER_SUBENGINE) ... return()` 劫持整个 CMake 流程；`Makefile` 中 `p5-stock` 串行调用两次 `cmake`（主库 + `miniapp64`）并手工拷贝 `bookworm-stubs` | 将 `flutter_subengine`、`miniapp64` 拆为独立 CMake 子工程或 Preset 目标，消除顶层提前 `return()` |
| **`scripts/setup-*-sdk.sh` (1,325 LOC) + `openfalcon/tools/build-*.sh` (1,886 LOC)** | • 重复实现 Debian 包下载与 sysroot 组装；<br>• `sqlite3` 在 `build-compat32.sh:127` 与 `build-compat-flutter.sh:205` 各写了一套独立交叉编译脚本；<br>• 两份复制粘贴的内联 Python `DT_NEEDED` 闭包校验器（`build-compat32.sh:45` vs `build-compat-flutter.sh:85`）；<br>• `build-addon-mpv.sh:231` 用脆弱的 Python 字符串替换直接改写 FFmpeg `rkmppdec.c` | 收敛为共享工具 `tools/lib/elf_closure_check.py`、`tools/lib/deb_sysroot.py`、`tools/lib/build_sqlite3.sh` 以及标准 `tools/patches/*.patch` |

---

## 三、弹幕等“大量小矩形移动”场景掉帧全链路剖析

针对当前 OpenFalcon 生态里的三条真实渲染路径，逐行定位出 **8 大具体瓶颈**：

### 路径 A：原生 DOM / Vue 大量移动小节点（GLES2，`wl_gles_renderer.cpp` + `dom_bindings.cpp`）

1. **零 Glyph / Sprite Atlas → DrawCall 与 VBO 重分配退化为 1:1**
   - `resolveTextTex`（`wl_gles_renderer.cpp:751–916`）为**每一条 `<text>` 分配独立 `GL_TEXTURE_2D`**，且按完整 `box.w × box.h` 创建 Cairo 离屏画布，6 帧未命中即回收（`L702`）；
   - 绘制 $N$ 条弹幕时，`emitTexturedQuad`（`L1400`）每次因 `mBoundTex != tex` 触发 **`flushBatch()`**（共 $N$ 次），而 `flushBatch`（`L1127`）每次都调用 `glBufferData(GL_ARRAY_BUFFER, ..., GL_STREAM_DRAW)` 在 Mali 驱动内重分配缓冲，批大小从理论数千顶点直接退化为 **1 个矩形 / DrawCall**。
   - **额外视觉缺陷**：`wl_gles_renderer.cpp:2002` 执行 `std::round(nx)` 强制整像素对齐，导致慢速滚动弹幕出现肉眼可见的 1px 步进抖动。

2. **每帧全属性字典跨 FFI 解析 + `left/top` 冒泡重排 + `mStyleCache` 雪崩**
   - `js_of_apply_style_batch`（`dom_bindings.cpp:985–1060`）每帧遍历节点全部样式属性过 QuickJS FFI 转 C 字符串，在 `flexbox.cpp:58` 中走 `std::istringstream` 分词；
   - 若弹幕使用 `left`/`top` 动画（即使是 `position: absolute`），`sameLayoutStyle`（`dom_bindings.cpp:937`）返回 `false`，调用 `markLayoutDirty()` 冒泡至根节点重跑布局；
   - 即便使用 `transform: translateX(...)`，只要父容器未显式声明 `overflow: hidden`，仍会触发重排（`L1044`）；
   - 更隐蔽的性能悬崖：动态坐标不断写入 `storeCachedStyle`（`dom_bindings.cpp:2921`），达到 **2,048 条即执行 `mStyleCache.clear()`**——**60 条弹幕每秒仅需 ~34 帧（约 0.56 秒）就会反复清空一次全局样式缓存！**

### 路径 B：CPU Cairo / KMS / FBDEV 与 `<canvas>` 2D 路径

3. **零脏矩形（Dirty-Rect）追踪与全屏 Damage**
   - `paintScene`（`wl_cairo_window.cpp:4820`）每帧全屏清黑、全树遍历重绘，且无单字形位图缓存——每条文本每帧重跑 `O(N log N)` 二分查找 `measureCairoTextWithFallback` 折行与 FreeType 光栅化；
   - Wayland SHM 提交始终传全屏 `wl_surface_damage_buffer(mSurface, 0, 0, mBufW, mBufH)`（`wl_cairo_window.cpp:5169`），导致 Weston Pixman 合成器（如 X7 `orange_platform`）每帧全屏重混；
   - `KmsDisplayBackend::blitCanvasToTarget`（`kms_display.cpp:648–877`）每帧对整屏像素执行纯 C++ 标量旋转拷贝（对比原厂 `DRMNativeWindow::processDirtyRect @ 0x2c8010` + `software_rotate @ 0x2c8530` 仅旋转乒乓合并脏区）。

4. **`<canvas>` 2D 纯 CPU 光栅化 + 整帧纹理上传**
   - `js_of_canvas_batch`（`dom_bindings.cpp:1480`）通过 JS 二维字符串数组传递指令，即使在带 Mali-G52 的机型上也 100% 走 CPU Cairo 绘制；
   - 随后 `resolveCanvasTex`（`wl_gles_renderer.cpp:1090`）每帧把整张 `800 × 254 × 4 = 812 KB` 画布通过 `glTexSubImage2D` 全量上传回 GPU。

### 路径 C：`FlutterSubEngine`（如 `piliplus-openfalcon` 视频+弹幕同屏）的“单帧 8 次拷贝 + `glFinish()` 阻塞”

```mermaid
flowchart LR
    V["libmpv / rkmpp-copy<br/>(controller.dart:890 绕过零拷贝)"] -->|"CPU 软拷 NV12→BGRA"| D1["mpv_software_surface.dart:227<br/>Uint8List.fromList (~510KB GC 拷贝)"]
    D1 -->|"decodeImageFromPixels"| FBO["Flutter 离屏 GLES FBO<br/>(视频+弹幕合成)"]
    FBO -->|"glFinish() 阻塞 TBDR<br/>+ glReadPixels() (~1MB GPU→CPU)"| SW["onGlPresent (main.cpp:1429)<br/>标量循环翻转 Y + 换 R/B"]
    SW -->|"写入 memfd SHM + IPC"| UP["宿主 wl_gles_renderer.cpp:1108<br/>glTexSubImage2D (~1MB CPU→GPU)"]
    UP -->|"全屏四边形绘制"| W["Weston 合成器再混一次"]
```

5. **`glFinish()` 管线停顿**：`flutter_subengine/main.cpp:1429–1450` 每帧强制阻塞排空 Mali TBDR 管线并同步回读像素；
6. **纯标量 Y 轴翻转 + R/B 通道交换**：紧跟 `glReadPixels()` 之后用双层 `for` 循环逐像素搬运 ~1 MB 到 `memfd` SHM；
7. **视频层绕过 RGA2 零拷贝**：`piliplus-openfalcon/lib/plugin/pl_player/controller.dart:890` 硬编码 `'rkmpp-copy'`，未走 `libmpv_sw_rga2.c` 的 `'rkmpp'` 零拷贝 `DRMPRIME → RGA2` 管线；
8. **同 GPU 反复回读再上传**：Flutter 与宿主明明运行在**同一颗 Mali GPU** 上，却以 `GPU → CPU → Dart 堆 → GPU → CPU → SHM → GPU → Weston` 的极端绕路搬运每一帧。

---

## 四、重复造的轮子清单与成熟三方库选型矩阵

> **选型硬约束**：必须兼顾 R3 (`armv7l`, `uClibc-ng`, `<256MB` RAM)、X5/X6P-Gen1 (`armv7l`, `glibc 2.23`) 以及 P5/X7P (`aarch64`) 的包体积与交叉编译可行性。

| 领域 | 当前自研轮子（问题） | 推荐成熟三方库 / 方案 | 许可证 / 体积估算 | 兼容与替换说明 |
| :--- | :--- | :--- | :--- | :--- |
| **GPU 弹幕 / 文字批处理** | `resolveTextTex` 单节点独立纹理 + `glBufferData` | **`stb_rect_pack.h`** + FreeType A8 字形缓存 → `1024×1024` 动态 Glyph/Sprite Atlas + 环形流式 VBO + `EGL_KHR_partial_update` | Public Domain / ~15 KB | 零重依赖；100 条弹幕压至 **1–2 DrawCall** |
| **SubEngine 零拷贝帧共享** | `glFinish` + `glReadPixels` + SHM + `glTexSubImage2D` | 原生 **`gbm_bo` + `EGL_EXT_image_dma_buf_import` + `EGL_KHR_fence_sync`**（或 `wl_subsurface` + `zwp_linux_dmabuf_v1`） | 系统/驱动内置，0 KB | 已通过 IDA 与 `libmali.so` 验证 P5/RK3562 均支持；无 DMA-BUF 机型保留脏区 SHM 回退 |
| **CPU 脏矩形与局部旋转** | 全屏涂黑重绘 + 全屏 damage + 标量旋转 | **已静态链接的 `libpixman-1`**（`pixman_region32_t` 乒乓双缓冲脏区，对齐原厂 `processDirtyRect`）+ 局部 NEON 旋转 | **0 KB 新增** | 立即缓解 X5/R3/X7 (`orange`) CPU 帧耗时与 Weston Pixman 全屏重混 |
| **统一 2D / `<canvas>` / Lottie** | Cairo & GLES2 两套 `paintNode` 双写；CPU `<canvas>` | **近期**：统一 `DisplayList`；<br>**进阶评估**：**`ThorVG`**（SW+GLES2 双后端 + 原生 Lottie）或 **`Blend2D`**（ARM32/AArch64 SIMD 2D） | MIT ~250 KB / Zlib | **不推荐引入完整现代 Skia**：体积 15–25 MB 且 GN 构建极重，不适合 R3 `uClibc-ng` 主包 |
| **Flexbox 布局引擎** | `src/layout/flexbox.cpp` (2,192 LOC) | **Meta `Yoga`**（零外部依赖，与原厂 `libfalcon.so` 100% 同源同语义） | MIT / ~80 KB | 替代 ~1,600 行手写 Flexbox，可通过 A/B Golden 单测平滑切换 |
| **文本断行** | 4 处复制粘贴的 `O(N log N)` Cairo 二分查找 | **`libunibreak`**（UAX #14）+ 字形 advance 缓存表 `O(N)` 单遍折行（复杂语种按需 `HarfBuzz`） | Zlib / ~25 KB | 彻底消除每帧重复测量文本宽度 |
| **JSON 解析（5 套合一）** | `mini_json`、`elf_abi_probe`、`flutter_subengine`、`JQuick::Json`、手拼字符串 | **`yyjson`**（纯 C99 单对 `.c/.h`，兼容 `uClibc-ng`） | MIT / ~60 KB | 统一非 ABI JSON 解析/序列化；`JQuick::Json` 保留原厂 ABI 外壳内部委托 |
| **CSS 属性解析** | 1,000 行 `if-else` + `std::istringstream` | `constexpr` FNV-1a / `gperf` 查找表 + `std::string_view` 零分配解析 + 动画快车道 | 0 KB | 仅更新 `transform`/`opacity`/`absolute left/top` 时免冒泡重排且不污染 `mStyleCache` |
| **调试 HTTP / WS / ZIP** | `main.cpp` 2.1k LOC 手写 HTTP；手写 WS/ZIP/MD5 | **`cpp-httplib`**（单头文件，支持 `AF_UNIX`）或声明式路由表；**`wslay`** / `libcurl` WS；**`miniz`** | MIT / 单文件轻量 | 直接削减 `main.cpp` ~1,800 LOC 与自研协议维护负担 |

---

## 五、分阶段演进路线图（Phase 7–10）

每一步均可独立验证、独立回退，严守零跨机型误伤原则：

### Phase 7：弹幕与显示止血快赢（✅ 已落地）
1. **DOM 动画快车道**：修复 `storeCachedStyle` 2,048 条全量清空雪崩；对 `position: absolute/fixed` 且仅变更 `left`/`top`/`transform`/`opacity` 的更新，仅标记局部视觉脏框、不冒泡父级 `intrinsicDirty`。
2. **GLES2 Glyph / Sprite Atlas**：引入 `stb_rect_pack.h` 构建 `1024×1024` 动态字形/小图图集，合并弹幕为 **1–2 个 DrawCall**；使用 16 槽位环形流式 VBO 避免每次 `glBufferData` 重分配；增加亚像素平滑开关消除 1px 抖动。
3. **CPU / KMS / Wayland SHM 脏区**：接入 `DirtyRectSet` 实现双缓冲乒乓脏矩形；向 Weston 提交精确 `wl_surface_damage_buffer`；KMS 旋转改为仅处理脏矩形子区域。

### Phase 8：SubEngine / Flutter / 视频零拷贝管线（✅ 已落地）
1. **`flutter_subengine` 零拷贝帧共享**：在支持 `EGL_EXT_image_dma_buf_import` + `EGL_KHR_fence_sync` 的机型上通过 4 槽位 DMA-BUF 环 + `SCM_RIGHTS` + fence 零拷贝共享；不支持的机型回退脏区 SHM + NEON swizzle。
2. **`piliplus-openfalcon` 视频层**：升级为 `rkmpp` 零拷贝 `DRMPRIME → RGA2` 管线与 `openfalcon_mpv_bridge.c`。

### Phase 9：统一 `DisplayList` + 三大巨石拆分 + CMake 工具链现代化（✅ 已落地）
1. 抽取统一 `DisplayList` 录制层（`display_list.{h,cpp}`），消除 `paintNode` 与 `paintNodeGl` 双写；合并 `evdev` 多点触控状态机为 `include/openfalcon/evdev_touch_tracker.h`。
2. 拆解三大巨石：`main.cpp`（10,215 → 2,159 LOC）、`system_jsapis.cpp`（7,398 → 5,535 LOC）、`wl_cairo_window.cpp`（5,530 → 2,897 LOC）。
3. 构建系统现代化：落地 `cmake/toolchains/*.cmake`、`CMakePresets.json`、`of_test_{platform,guardrail,hal}_core`、`tools/lib/elf_closure_check.py` 与 `scripts/check-contracts.sh [5/5]` SDK 预设契约门禁。

### Phase 10：成熟三方库收敛、`dom_bindings` 三拆与 `<canvas>` 局部上传（✅ 本轮落地）
1. **统一 JSON 层（`third_party/yyjson` `0.13.0`, MIT）**：将 `mini_json.cpp`、`jquick_json.cpp`（保持 `JQuick::Json` ABI 导出不变）、`flutter_subengine/main.cpp`、`sidecar_stock_hooks.cpp`、`openpenos_platform.cpp`、`miniapp_cli.cpp` 全部收敛至 `yyjson_core`（隐藏符号、`--exclude-libs`）。
2. **统一 UAX #14 文本断行与缓存（`third_party/libunibreak` `6.1`, Zlib）**：新增 `text_breaker.{h,cpp}`（`O(N)` 断行 + `mutex` 保护的词元/段落缓存，兼容 `uClibc-ng`），消除 `flexbox.cpp`、`wl_cairo_window.cpp`、`wl_gles_renderer.cpp` 与 `richtext.cpp` 的 4 处二分查找重复实现，修复英文单词腰斩与中文行首标点禁则。
3. **CSS 哈希分发与 `flexbox.cpp` 瘦身**：拆出 `src/layout/css_parser.cpp`（栈缓冲区零堆分配规范化 + 编译期 `static_assert` 零冲突 FNV-1a `switch` 分发），`flexbox.cpp` 由 2,202 → **1,012 LOC**。
4. **`dom_bindings.cpp` 三拆与 `<canvas>` 局部 GPU 上传**：拆出 `dom_canvas2d.cpp`（594 LOC，FNV-1a opcode + 设备空间脏子矩形追踪）与 `dom_input_events.cpp`（2,282 LOC），`dom_bindings.cpp` 由 5,299 → **2,601 LOC**；`Gles2Renderer::resolveCanvasTex` 支持 `<75%` 面积时局部 `glTexSubImage2D` 上传。
5. **工具脚本去重**：抽取 `tools/lib/build_sqlite3.sh` 统一 `compat32-uclibc` 与 `compat-flutter-v1` 的 `sqlite3` 交叉编译逻辑。
6. **后续可选演进**：Meta `Yoga`（搭配 A/B Golden 单测平滑评估替换 `flexbox.cpp`）与按需评估 `ThorVG` / `Blend2D` 加速 `<canvas>` 2D 与 Lottie 动画。

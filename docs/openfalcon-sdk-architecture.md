# OpenFalcon SDK 架构设计与代码仓库组织方案

## 1. 背景与核心定位

当前 [OpenFalcon](../README.md) 已经完成了对存量 `.amr` 小程序生态的 Clean-Room 兼容，并跑通了跨代际硬件与固件环境的初步适配：

| 代表机型 | SoC / 架构 | C 库与系统环境 | 内存规模 | 屏幕规格与显示后端 | 典型硬件差异点 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Youdao R3** (`y11_platform`) | RV1106 (`armv7l` 单核 A7) | Buildroot + **`uClibc-ng`** | **128 MB** | `640×172` (`16bpp`, KMS `270°` + `tslib`) | 无 3D GPU、不支持左右手翻转、`/tmp` 容量极小 |
| **Youdao X3S** (`x3s_platform`) | RK3566 (`aarch64` 四核 A55) | OpenPenOS (`glibc 2.36`) / 原厂 | 512 MB ~ 1 GB | `800×254` (`32bpp`, Wayland + Mali-G52 GLES2) | `800×480` 物理屏居中裁切 (`yOffset=113`)、独立 `openpen-aid` |
| **Youdao X7 Pro** (`popcorn_platform`) | RK3562/A53 (`aarch64`) | Buildroot (`glibc <= 2.36`) | 1 GB+ | `936×280` (`32bpp`, KMS `270°` + SPI `evdev`) | 分阶段挂载 `/oem/secondary`、顶部下拉控制栏常驻 |
| **Youdao P5** (`almond_platform`) | RK3566 (`aarch64` 四核 A55) | OpenPenOS / 原厂 (`glibc 2.29`) | **1 GB** | `960×280` (`32bpp`, Wayland + Mali-G52 GLES2) | 原厂 `keepScreenOn` 假触控回声、RK817 dB 音量曲线 |

### 1.1 历史开发痛点
1. **原厂 JSAPI 过度阉割，逼迫开发者重复造 `.so`**：缺乏二进制随机文件读写、流式下载、内置全文检索数据库、多通道混音和高性能画布，导致社区应用普遍私自捆绑 `libcurl`、`libsqlite3`、`popen` 甚至直写 `/dev/fb0` 的 `libjsapi_*.so`。
2. **「一机一编」的嵌入式 ABI 炼狱**：一旦引入 C++ `JQuick` `.so`，开发者必须同时面对 32 位 `armhf` vs 64 位 `aarch64`、`uClibc-ng` vs `glibc 2.29` vs `glibc 2.36`、以及系统动态库缺失/符号污染（见 [`src/runtime/main.cpp`](../src/runtime/main.cpp)）。
3. **条形屏尺寸与内存跨度极大**：高度从 `172px` 到 `280px`、长宽比从 `3.15` 到 `3.72`，可用应用内存相差 **15 倍以上**，硬编码像素与常驻内存假设在跨机运行时极易出现裁切或 OOM。

### 1.2 OpenFalcon SDK 一句话定位
> **底层由各机型专属编译的 `OpenFalcon Runtime`（配合 `device_profile.json`）一次性吞下所有 Linux ABI、显示后端与硬件怪癖；向上通过 `OpenFalcon SDK` 提供一套「纯逻辑优先、按档位弹性伸缩、一包通跑全系词典笔」的现代 TypeScript + WebAssembly 开发标准。**

> [!IMPORTANT]
> **运行边界与原厂优雅兜底**：OpenFalcon SDK 构建的新应用**专属于 OpenFalcon 运行时**（不再为迁就原厂残缺接口做业务层降级，彻底甩掉旧语法与旧 API 包袱）。为了防止未安装 OpenFalcon 的原厂固件用户误装后白屏或闪退，构建工具会自动注入一套 **~1.5KB 的双入口引导兜底桩（Stock Fallback Stub）**：在原厂固件点开时弹出极简高对比度提示卡片**「请先安装 OpenFalcon + 返回桌面」**；在 OpenFalcon 上则零开销直进真实应用入口。

---

## 2. 整体系统架构

```mermaid
flowchart TB
    subgraph DevTools["OpenFalcon SDK 开发者工具链 (Host PC)"]
        Vite["@openfalcon/vite-plugin (SFC / JSX / CSS 校验 / 去 VDOM 编译)"]
        Packages["@openfalcon/sdk + @openfalcon/ui + @openfalcon/game"]
        WasmBuild["Wasm / Zig 纯 C 插件构建器 (免固件 Sysroot)"]
        SimCLI["falcon CLI (Host 桌面多机型视口模拟器 + 热重载 + ADB 调试)"]
    end

    subgraph Pkg[".amr 通用应用包 (Universal Package v2)"]
        Manifest["manifest.json (含 openfalcon.entry 与能力声明)"]
        Stub["根目录 app.js.bin (原厂 BC_VERSION=1 兜底提示桩)"]
        JSBundle["of_app/* (现代 ES Modules + 安装期端侧 .js.bin mmap)"]
        ExtMod["可选通用扩展: module.wasm 或 lib/{arm,arm64}/addon.so"]
    end

    subgraph Runtime["OpenFalcon C++ Runtime (libfalcon.so / miniapp)"]
        CoreEngine["统一 QuickJS 引擎 + 生命周期状态快照调度器"]
        StdJSAPI["标准内置模块矩阵 (流式 Net / FS / SQLite FTS5 / AudioMixer / AI)"]
        CanvasPipe["双通道画布引擎 (共享 Framebuffer + Float32Array 指令批处理)"]
        ExtHost["安全扩展宿主 (轻量 WAMR/wasm3 + 纯 C Function-Table ABI)"]
        Compat["存量兼容层 (Vue2 Runtime / JQuick C++ ABI / 旧模块别名)"]
    end

    subgraph HAL["硬件分档与平台抽象层 (device_profile.json)"]
        Lite["Lite 档 (如 R3 128MB): KMS/fbdev 16bpp + 单实例销毁快照 + 预缩放解码"]
        Pro["Pro 档 (如 X3S/P5/X7P 1GB): Wayland GLES2 / KMS 32bpp + 多应用热驻留"]
        WebView["按需独立进程 WebView 容器 (仅 Pro 档 WPE WebKit 懒加载)"]
    end

    DevTools --> Pkg
    Pkg --> Runtime
    CoreEngine --> StdJSAPI
    CoreEngine --> CanvasPipe
    CoreEngine --> ExtHost
    CoreEngine -. "旧包按需挂载" .-> Compat
    Runtime --> HAL
    Pro -. "hasCapability('ui.webview')" .-> WebView
```

### 核心架构取舍：为什么不搞「QuickJS / V8 双底座」？
- **所有档位统一采用 QuickJS 执行小程序逻辑**：空载内存 ~400KB，配合安装期端侧编译 `.js.bin` + `mmap` 只读页映射，在 128MB RV1106 上保证存活，在 1GB RK3566 上换来 **<50ms 瞬开与极低待机功耗**，同时彻底避免双 JS 引擎带来的行为不一致与双份 C++ 绑定维护成本。
- **高配机型的富 Web 需求下沉为独立进程 `<webview>` 组件**：1GB 机型真正需要重引擎的场景是复杂 MDX 词典词条、KaTeX 公式、SVG 或现成 H5。通过 Wayland 下的轻量 **WPE WebKit** 子进程按需拉起、用完即毁，既不污染 3MB 的核心 Runtime，又让高配设备吃满完整浏览器生态。

---

## 3. 跨机型差异抹平机制

基于现有的 [`include/openfalcon/platform_config.h`](../include/openfalcon/platform_config.h) 与 [`src/platform/device_profile.cpp`](../src/platform/device_profile.cpp)，SDK 从四个维度替开发者屏蔽底层分裂：

### 3.1 虚拟存储路径协议（消灭硬编码路径）
屏蔽不同固件 `/userdata`、`/userdisk`、`/userdisk/secondary` 以及小内存机型 `/tmp` 重定向差异，所有 SDK 文件/数据库/媒体接口统一接受标准 URI：
- `app://`：应用包内只读资源目录（自动处理原厂 `a`/`b` 槽位目录）。
- `data://`：当前机型对应的应用私有持久化目录（对应 `resolveAppDataDirectory`）。
- `tmp://`：安全临时目录（1GB 机型走内存 `/tmp`，128MB R3 自动路由至 `/userdisk/openfalcon/tmp`）。
- `shared://`：用户 USB 挂载可见的公共媒体/词库目录（需在 `manifest.json` 声明权限）。

### 3.2 条形屏弹性尺寸单位 `spx`（消灭纵向裁切）
针对 `640×172`（R3）到 `960×280`（P5）长宽比不一致的问题，传统的按宽度缩放（`750rpx`）会导致更扁平的 R3 发生纵向溢出。
- **新增高度基准单位 `spx`（Strip Pixel）**：定义默认逻辑视口高度为 **`240spx`**（可通过 `manifest.json` 的 `openfalcon.designHeight` 自定义，默认 `1spx = screenHeight / 240.0`）。
  - 在 R3 (`172px` 高) 上：`1spx ≈ 0.717px`，逻辑宽度自动折算为 `893spx`；
  - 在 X3S (`254px` 高) 上：`1spx ≈ 1.058px`，逻辑宽度为 `756spx`；
  - 在 P5 (`280px` 高) 上：`1spx ≈ 1.167px`，逻辑宽度为 `823spx`。
- **效果**：纵向卡片、顶栏、字号使用 `spx` 永远刚好一屏放下不裁切；横向多余或收窄的空间通过 Flexbox (`flex: 1`) 或横向 `<scroller>` 自然消化。

### 3.3 面向「随时被杀」的统一状态生命周期（跨 128MB ~ 1GB）
- **Pro 档（1GB）**：切后台默认保留 `JSContext` 热驻留（上限由 `memory.maxIdleBackgroundApps` 控制）。
- **Lite 档（128MB，`maxIdleBackgroundApps = 0`）**：应用退后台或跳转其他应用时，Runtime 触发状态采集钩子后**立即销毁 `JSContext` 与 DOM 树**，回收全部堆内存。
- **SDK 透明托管**：提供声明式 `definePageState(key, initialState)`。在 Lite 档切走时自动序列化为小 JSON 存入 `tmp://state/`，返回时冷启动自动恢复数据与滚动偏移，应用层无需编写两套保活代码。

### 3.4 硬件能力分档与优雅降级
通过 `device.getCapabilities()` 与 CSS/渲染层自动降级协同：
- **色彩与特效降级**：R3 (`16bpp` `RGB565` 软件渲染) 自动关闭高开销模糊、复杂渐变改用纯色高对比边框避免色带，过渡动画按需降帧或瞬切。
- **内存水位协同**：监听系统内存压力与 `openpen-aid` 扫描激活信号，自动触发 C++ 层预缩放解码缓存清理（`trimImageCache`）与 `JS_RunGC()`，并向前端广播 `onMemoryWarning`。

---

## 4. 标准内置模块矩阵（终结 90% 自造 `.so`）

通过将高频底层需求纳入 OpenFalcon C++ 标准库（命名空间统一收敛在 `@openfalcon/sdk`，与历史脏别名彻底隔离），绝大多数复杂应用均可实现 **纯 JS 零 `.so` 分发**：

| 模块路径 | 核心解决的旧生态痛点 | 关键 API 设计亮点 |
| :--- | :--- | :--- |
| `@openfalcon/sdk/net` | 自编 `libcurl.so` 下大文件、调流式 LLM | 支持 `fetch` 二进制 `ArrayBuffer`、**`downloadToFile` 流式直写磁盘（零 JS 堆占用）**、**SSE 流式迭代器**、WebSocket、受控局域网 TCP/UDP Socket |
| `@openfalcon/sdk/fs` | 无法随机读取几十 MB 离线词库文件 | 基于句柄的 `open/read(buffer, offset, len)/write/seek` 随机块读写 + 流式 `zip`/`gzip` 解压 |
| `@openfalcon/sdk/sqlite` | 每个应用私塞几 MB 的 `libsqlite3.so` | 宿主统一内置开启 **FTS5 全文检索** 的 SQLite3，支持参数化绑定与游标分页查询 |
| `@openfalcon/sdk/ai` | 原厂只吐文本，拿不到扫描图做公式/错题 | 对接 `openpen-aid`（原厂模式下自动桥接原厂识别事件）：支持订阅 **拼接原图切片**、笔速状态、实时麦克风音量波形 `asr_level` 与离线/在线转写 |
| `@openfalcon/sdk/device` | 硬编码 sysfs 调背光、踩 `keepScreenOn` 假点击坑 | 归一化 `0~100` 音量/亮度、安全 `setKeepScreenOn(bool)`、握笔左右手状态监听、实体按键（笔尖键/侧键/返回键）事件拦截 |
| `@openfalcon/sdk/media` | 后台放歌被杀、音频焦点混乱 | 标准化 `BackgroundAudio` 会话（自动联动桌面状态栏胶囊）与录音流 |
| `@openfalcon/sdk/process` | 为了跑一句脚本编 4 个平台 `popen` `.so` | 需在 `manifest.json` 显式申请 `permission.process`，提供异步流式 `spawn`（仅限授权工具类应用） |

---

## 5. 原生画布与小游戏引擎设计（`@openfalcon/game`）

针对模拟器、复古像素游戏、音游与可视化动效，改造现有 [`src/dom/dom_bindings.cpp`](../src/dom/dom_bindings.cpp) 的逐条字符串画布实现，提供**双通道硬件自适应画布**与**四大游戏外围配套**：

```mermaid
sequenceDiagram
    participant Game as 游戏逻辑 (JS 或 Wasm)
    participant Buf as 共享内存 (Framebuffer 或 Float32 指令环)
    participant Host as OpenFalcon 主循环 (VSync 对齐)
    participant Out as 显示后端 (GLES2 FBO 或 KMS NEON Blitter)

    Host->>Game: VSync 唤醒 requestAnimationFrame(now, dt)
    alt 通道 A: framebuffer 模式 (模拟器 / 像素级渲染)
        Game->>Buf: 直接读写 Uint32Array / Uint16Array 像素内存
        Game->>Host: fb.present(dirtyRect) (每帧仅 1 次调用)
        Host->>Out: 自动处理 270度/180度旋转 + 16/32bpp 转换 + 整数倍缩放上屏
    else 通道 B: 2d 批处理模式 (精灵 / 矢量小游戏)
        Game->>Buf: drawImage / fillRect 写入 Float32Array 操作码 (0 次 C++ 调用)
        Game->>Host: ctx.flush() (每帧仅 1 次批量提交)
        Host->>Out: Pro 档走 GLES2 SpriteBatch (1 DrawCall) / Lite 档走 Pixman 快速路径
    end
```

### 5.1 双通道 `<canvas>` 接口
1. **`canvas.getContext('framebuffer', { width, height, format })`**：
   - 返回零拷贝 `ArrayBuffer`（可直接映射进 Wasm 线性内存），彻底取代社区直接 `open("/dev/fb0")` 的野生 `.so`。
   - Runtime 底层统一利用 [`include/openfalcon/kms_display.h`](../include/openfalcon/kms_display.h) 或 [`src/renderer/wl_gles_renderer.cpp`](../src/renderer/wl_gles_renderer.cpp) 完成面板物理旋转、色深转换与硬件缩放。在 R3 上以 `320×86` 渲染再 2x 放大，单核 A7 亦可满帧运行。
2. **`canvas.getContext('2d')`（批量指令缓冲升级）**：
   - 补齐 `createImageBitmap` 与图集切片 `drawImage(img, sx, sy, sw, sh, dx, dy, dw, dh)`。
   - 颜色与样式在 JS 侧预解析为数值，绘制指令写入共享 `Float32Array`，帧末一次性提交；GLES2 机型绕过 Cairo 直接合批进 GPU FBO。
3. **内置视口缩放属性 `scaleMode="fit | fixed-height"`**：
   - `fit` 模式在纯黑条形屏上等比居中（两侧黑边与机身自然融合），并自动将物理触控坐标逆变换为画布逻辑坐标。

### 5.2 四大词典笔游戏配套能力
1. **硬件 VSync 帧驱动**：将 `requestAnimationFrame` 绑定至 Wayland `wl_surface.frame` 与 KMS `onPageFlipComplete`，消除撕裂与掉帧时的回调堆积。
2. **沉浸式游戏模式 (`game.setImmersive(true)`)**：
   - 临时挂起左边缘 22px 退出与顶部 26px 下拉手势（改为双滑唤出退出浮层或长按返回键退出），避免左手虚拟摇杆和音游顶轨误触。
3. **多点触控与「笔尖扳机键」**：
   - 完整透传 `ABS_MT_SLOT` / `wl_touch` 多指触点数组 `touches[]`；在游戏模式下临时拦截笔头微动开关（不触发扫描灯与 OCR），将其映射为食指肩键 `Key.PEN_TRIGGER`。
4. **低延迟音效混音器 (`@openfalcon/game/audio`)**：
   - C++ 音频线程内置 8 通道整数混音环，支持内存预解码短音效微秒级并发触发（`sfx.play`）以及模拟器专用的 `createPcmStream` 环形缓冲写入。

---

## 6. 原生扩展新规范（攻克最后 10% 原生算力需求）

对于确需 C / C++ / Rust 编写的算法密集型模块（如专有加密词库解析器、模拟器核心、特种解码器），彻底摒弃绑定 `JQuick` C++ 虚表与固件 sysroot 的旧模式，提供两级现代扩展机制：

### 6.1 首选：内置轻量 WebAssembly（一次编译，全架构通跑）
- 在 OpenFalcon Runtime 内置纯 C 实现的轻量解释/AOT 引擎（如 `wasm3` 或 `WAMR`，代码体积仅 **60~120 KB**，无外部依赖，直接兼容 R3 `uClibc` 与 64 位 `glibc`）。
- 开发者使用 Rust / C / C++ 编译生成 **单个 `.wasm` 模块** 放入 `.amr`：
  - **跨架构免重编**：同一份 `.wasm` 在 `armv7` (R3)、`aarch64` (X3S/P5/X7P) 与 `x86_64` (Host 模拟器) 上直接运行。
  - **内存安全隔离**：Wasm 越界访问只抛出 JS 异常，绝不会导致整个 `miniapp` 宿主进程 `SIGSEGV` 崩溃。

### 6.2 兜底：纯 C 函数指针表 ABI（`openfalcon/addon_abi.h`）
针对极少数必须压榨 ARM NEON 指令集或操作底层描述符的原生库：
- **零外部符号依赖**：宿主通过唯一入口 `OF_AddonInit(const OpenFalconAddonEnv *env)` 注入纯 C 函数指针结构体（涵盖 QuickJS 值读写、`ArrayBuffer` 裸指针获取、线程池投递、日志与虚拟路径解析）。
- **收敛编译目标，彻底脱离固件 Sysroot**：插件不链接 `libstdc++`、不链接 `libJQuickBase.so`、不直接链接系统 `libcurl`/`libsqlite3`。配合 SDK CLI 封装的 `zig cc` 构建命令，在任何电脑上一键产出 `lib/arm/addon.so`（覆盖全系 32 位笔）与 `lib/arm64/addon.so`（`glibc 2.17` 基线，覆盖全系 64 位笔），**开发者永远无需提取任何机型的固件 rootfs**。

---

## 7. `.amr` v2 通用包规范与双入口兜底协议

保持现有 `.amr`（ZIP 压缩包）目录结构 100% 向后兼容，在 `manifest.json` 中扩展可选的 `openfalcon` 字段：

```json
{
  "appName": "星际音游",
  "appid": "org.openpen.rhythm",
  "version": "1.0.0",
  "icon": "assets/icon.png",
  "openfalcon": {
    "entry": "of_app/app.js",
    "minApiLevel": 1,
    "scaleMode": "fixed-height",
    "designHeight": 240,
    "permissions": ["audio.background", "storage.shared"],
    "requires": [],
    "optionalCapabilities": ["canvas.glesBatch", "input.penTrigger"]
  }
}
```

> [!TIP]
> **源码可见性选项与构建期字节码预编译（`openfalcon.openSource`）**：在 `falcon create` 或首次交互式构建时，SDK 会询问开发者是否愿意在 `.amr` 中公开可读 JS 源码（公开源码有助于包括 OpenFalcon 团队在内的其他开发者排查和协助调试问题），并将结果记录至 `manifest.json` 的 `openfalcon.openSource`：
> - 当 `openfalcon.openSource = true` 时：`of_app/` 保留可读 ES Module `.js`，方便开源协作与调试；
> - 当 `openfalcon.openSource = false`（或非交互默认发布模式）时：`@openfalcon/vite-plugin` 会在构建期先经 `esbuild` 压缩混淆，再通过内置与 Runtime 同源的 QuickJS WASM 编译器（`BC_VERSION = 5`、`JS_STRIP_DEBUG`）预编译为跨 32/64 位通用的 `of_app/*.js.bin`，并剥离 `.js` 与 `.map` 源码，在保护闭源开发者源码的同时消除 R3 单核 A7 启动时的解析耗时与 AST 内存峰值。

### 7.2 原厂固件与低版本兜底机制：「双入口物理隔离引导桩」

**为什么不能在单个 `app.js` 第一行写 `if (!window.__openfalcon__)` 来兜底？**
1. **ES Module 静态链接早于代码执行**：QuickJS 在执行第一行业务代码之前，会先静态解析整个模块的 `import` 依赖树与 ES2023+ 语法。一旦业务代码引用了 `@openfalcon/sdk/*`，原厂 `libfalcon.so` 会在模块加载阶段直接抛出 `ReferenceError: could not load module` 并白屏卡死，根本走不到运行时的 `if` 分支。
2. **字节码版本限制**：部分原厂固件优先/强制读取 QuickJS `2020-07-05`（`BC_VERSION = 1`）格式的 `.js.bin` 字节码。

**解决方案：打包期自动注入双入口物理隔离结构**

```text
org.openpen.rhythm.amr (ZIP)
├── manifest.json            # 原厂桌面正常识别图标与名称；OpenFalcon 读取其中的 openfalcon.entry
├── app.js.bin               # [构建插件内置静态注入 ~1.5KB] BC_VERSION=1 兜底 App 壳 (32/64 位通用字节码)
├── index.js.bin             # [构建插件内置静态注入] 纯黑告警页：「请先安装 OpenFalcon」+ 返回桌面按钮
└── of_app/                  # [真实业务代码区 — 原厂 libfalcon.so 完全不会触碰此目录]
    ├── app.js
    ├── pages/
    └── addon.wasm
```

```mermaid
flowchart LR
    Tap["用户在桌面点击应用图标"] --> CheckEngine{"当前运行引擎?"}
    CheckEngine -- "原厂旧版 libfalcon.so" --> LoadStub["忽略 openfalcon 字段\n加载根目录 BC_VERSION=1 app.js.bin"]
    LoadStub --> ShowGuard["渲染 ≤160px 高对比提示卡片:\n'请先安装 OpenFalcon'\n点击按钮调用 finish() 安全返回桌面"]

    CheckEngine -- "OpenFalcon Runtime" --> CheckVer{"满足 minApiLevel\n与 requires 硬件能力?"}
    CheckVer -- "版本过低或硬件不支持" --> SysAlert["C++ 宿主直接渲染系统级提示:\n'请升级 OpenFalcon' 或 '当前机型硬件不支持'"]
    CheckVer -- "校验通过" --> BootReal["跳过根目录桩文件\n直接从 of_app/app.js 启动真实应用"]
```

- **零构建工具负担**：根目录的 `app.js.bin` + `index.js.bin` 不引用任何动态信息，可直接作为固定的静态二进制资源内置在 `@openfalcon/vite-plugin` 中拷贝进 `.amr`，开发者电脑完全不需要安装 2020 老版 `qjsc`。
- **极简无耦合、全机型屏幕安全**：不与任何第三方商店绑定，仅展示极简纯黑居中提示卡片（`请先安装 OpenFalcon` + `返回桌面` 按钮），总高度严格控制在 `<= 160px`，确保从最矮的 R3 (`640×172`) 到 P5 (`960×280`) 都能一屏完整显示并调用 `finish()` 安全退回桌面。
- **兼容过渡期旧版 OpenFalcon**：兜底桩内部同时判断 `globalThis.__of_boot_app` 特征——若用户在尚未支持 `openfalcon.entry` 的早期版 OpenFalcon 上打开该包，文案会自动切换为**「当前 OpenFalcon 版本过旧，请更新 OpenFalcon」**。

---

## 8. 代码仓库组织方案（`POSC-PMC` 组织架构）

为了保证 **`OpenPenOS` 固件编译链绝对纯净（C/C++ 环境零 Node.js / npm 依赖）**，同时让前端/应用开发者无需配置交叉编译工具链即可开箱开发，采用 **「C++ Runtime 仓 + SDK Monorepo 仓」双仓解耦架构**：

```mermaid
flowchart LR
    OS["POSC-PMC/OpenPenOS\n(内核 / Rootfs / openpen-aid / 板级镜像)"]
    RT["POSC-PMC/OpenFalcon\n(纯 C/C++ Runtime / KMS & GLES2 / Profiles)"]
    SDK["POSC-PMC/OpenFalcon-SDK\n(pnpm Monorepo / TS SDK / Vite / CLI / 示例)"]

    OS -- "git submodule (openfalcon/)" --> RT
    RT -- "同步单一头文件 addon_abi.h\n& 发布 host 模拟器预编译二进制" --> SDK
```

### 8.1 仓库职责边界与目录规划

#### 仓库一：`POSC-PMC/OpenFalcon`（现有 C++ Runtime 仓库，演进升级）
保持纯 CMake + C/C++ 结构，只新增标准模块实现、画布加速、轻量 Wasm 宿主与单头文件 C ABI 定义：
```text
OpenFalcon/
├── include/
│   ├── openfalcon/
│   │   ├── addon_abi.h          # [新增] 唯一对外承诺的纯 C 原生插件 ABI 头文件 (带 API_LEVEL)
│   │   ├── wasm_bridge.h        # [新增] 轻量 Wasm 宿主桥接
│   │   └── ...                  # 现有 renderer / kms_display / platform_config 等
│   └── jquick/                  # 存量闭源插件兼容层 (冻结维护，不再向新开发者推荐)
├── profiles/                    # 各机型硬件描述文件 (r3 / x3s / p5 / x7pro ...) -> 同步打包给 SDK 模拟器
├── src/
│   ├── canvas/                  # [新增] Framebuffer 零拷贝画布 & Float32 指令缓冲渲染器
│   ├── audio/                   # [新增] 低延迟多通道 SFX 混音器 & PCM 流
│   ├── jsapi/                   # 拆分重组标准模块 (net_stream, fs_handle, sqlite_fts, hal_device)
│   └── ...
└── third_party/
    ├── quickjs/
    ├── vue2/                    # 仅对未开启无 VDOM 模式的应用按需加载
    └── wamr/ (或 wasm3/)        # [新增] 极轻量纯 C WebAssembly 引擎
```

#### 仓库二：`POSC-PMC/OpenFalcon-SDK`（新建，面向应用开发者的 pnpm Workspace）
所有 npm 包、构建插件、UI 组件、CLI 与文档集中在一个 Monorepo 中统一发布与测试：
```text
OpenFalcon-SDK/
├── pnpm-workspace.yaml
├── packages/
│   ├── types/                   # @openfalcon/types: 全局 d.ts、manifest Schema、设备 Capability 类型
│   ├── sdk/                     # @openfalcon/sdk: 统一标准 API + usePageState + 虚拟路径与能力探测
│   ├── ui/                      # @openfalcon/ui: 纯黑条形屏组件库 (spx 适配、横向磁吸卡片、扫码/语音输入条)
│   ├── game/                    # @openfalcon/game: 2D 精灵批处理封装、虚拟摇杆、帧率监控、音效池助手
│   ├── vite-plugin/             # @openfalcon/vite-plugin: SFC/JSX 编译、CSS 检查、自动注入原厂兜底桩并打包 .amr
│   ├── addon-sdk/               # @openfalcon/addon-sdk: C 头文件 (addon_abi.h) + Rust crate 绑定与 Wasm 模板
│   └── cli/                     # @openfalcon/cli (`falcon` 命令):
│       ├── dev                  #   拉起桌面 Host 模拟器，目录直挂载热重载，快捷键秒切 R3/X3S/P5/X7P 视口
│       ├── build                #   构建生产环境通用 .amr (含可选 Wasm / zig cc 双架构原生编译)
│       ├── run / logs           #   通过 ADB / SSH 一键推送真机并通过 miniapp-dbg.socket 实时拉取日志与内存监控
│       └── inspect              #   自动化截图 (capture) + 模拟点击/滑动 (供开发者及 AI 编程助手自检 UI)
├── templates/                   # `npm create openfalcon@latest` 脚手架模板
│   ├── app-vue-ts/              # 标准条形屏工具/词典应用模板
│   ├── game-canvas-ts/          # 60fps 条形屏小游戏模板
│   └── app-wasm-rust/           # TS + Rust WebAssembly 高性能混合应用模板
└── docs/                        # 开发者文档、条形屏 HIG 设计指南、存量小程序迁移手册
```

### 8.2 跨仓库版本对齐机制
- 在 `OpenFalcon` 中定义单一递增整数 `OF_API_LEVEL`（起始为 `1`），并通过运行时接口暴露 `{ engine: "OpenFalcon", version: "0.2.0", apiLevel: 1, tier: "lite" | "pro" }`。
- `OpenFalcon` 每次打 Git Release Tag 时，CI 自动构建 Linux / macOS / Windows（WSL 或原生窗口后端）的 `host` 桌面模拟器二进制与最新 `profiles/*.json`，供 `@openfalcon/cli` 按需下载缓存，前端开发者无需自己编译 C++ 代码即可在本地切换四款词典笔真机参数调试。

---

## 9. 分阶段演进路线图（Roadmap）

1. **Milestone 1：立住工程化骨架与双入口打包协议**
   - 在 `OpenFalcon` C++ 启动流程中支持读取 `manifest.json -> openfalcon.entry`、`minApiLevel` / `requires` 校验、`spx` 弹性尺寸单位与虚拟路径协议。
   - 建立 `POSC-PMC/OpenFalcon-SDK` 仓库，完成 `@openfalcon/sdk` 与 `@openfalcon/vite-plugin`（SFC 编译 + 自动注入 `BC_VERSION=1` 原厂「请先安装 OpenFalcon」兜底桩打包 `.amr`）。
   - 在 `falcon dev` 中打通现有 `build/host/miniapp` + `OPENFALCON_PROFILE` 的多机型视口一键切换与热重载，并将内置 `openpen-home` 迁移为首个 SDK 标杆工程。
2. **Milestone 2：Runtime 核心抹平与小游戏画布**
   - 在 `OpenFalcon` C++ 侧落地安装期 `.js.bin` AOT 缓存、流式文件句柄/下载与 SSE 网络接口。
   - 落地 `<canvas>` 的 `framebuffer` 零拷贝模式、`2d` `Float32Array` 指令批处理、`drawImage`、多点触控、`game.setImmersive(true)` 与 SFX 混音器；同步推出 1~2 款跨 R3/X3S/P5/X7P 通跑的标杆小游戏/模拟器 Demo。
3. **Milestone 3：Strip-UI 组件库与跨平台原生扩展**
   - 发布 `@openfalcon/ui` 条形屏纯黑组件库。
   - 集成轻量 Wasm 宿主与 `addon_abi.h` 纯 C 插件接口，配套 CLI 一键构建。
4. **Milestone 4：极致减负与高配扩展**
   - 在 `@openfalcon/vite-plugin` 支持无 VDOM 细粒度编译模式（进一步压低 R3 128MB 内存占用）。
   - 在 1GB Pro 档机型上按需引入独立进程 `<webview>` 容器扩展。

# OpenFalcon 架构复盘、混乱根因剖析与维护演进路线图

> **审计基线**：`OpenPenOS` 主仓 + `openfalcon` (`5da5b0c` / `0.4.3-beta.31`) + `openfalcon-hub` (`v0.2.19`) + `openfalcon-sdk`（审计时间：2026-12-20）  
> **重构状态更新**：Phase 0–6 已全部落地并逐阶段验证通过（详见文末[六、Phase 0–3 落地记录与前后对比](#六phase-03-落地记录与前后对比)）。**Post-Phase-6 深度复盘（残余巨石、CMake 构建治理、弹幕掉帧 3 路径根因、三方库选型与 Phase 7–10 路线图）**请直接阅读 [POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md](POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md)。配套零冷启动导航见 [AGENTS.md](../../AGENTS.md)、[openfalcon/AGENTS.md](../AGENTS.md) 与自动生成的 [CODE_MAP.md](CODE_MAP.md)。

---

## 一、现状盘点：为什么到了“改一处坏多处”的临界点

项目在极短周期内高速演进，已同时覆盖 **12 份设备 Profile**、**4 套原厂编译产物（外加 OpenPenOS 主线内核与根文件系统）**、**4 种原厂显示/Sidecar 模式** 以及 **Flutter / native-game / compat32 / compat64 / mpv / gst 多个子引擎**。代码体量已跨过“靠人脑或单次 Agent 上下文全量理解”的临界点。

### 1. 代码规模与多仓拓扑

| 仓库目录 | 远端 / 追踪方式 | 非第三方自维护代码量 | 主要职责 |
| :--- | :--- | ---: | :--- |
| `.`（根目录） | `POSC-PMC/OpenPenOS.git` | ~15k+ LOC（脚本/驱动/服务/DTS） | Linux 6.1 BSP（`boards/youdao-{x3s,p5}`）、`bootmenu/`（`OpenPenBoot` + `kexec` + `zglue`）、`drivers/`、`rootfs/build-debian-rootfs.sh`、`services/openpen-aid` & `openpen-denial`、`scripts/setup-*-sdk.sh` & `deploy-*-stock.sh`、`docs/re-archive/` |
| `openfalcon/` | `POSC-PMC/OpenFalcon.git`（已写入 `.gitmodules`） | **119,523 LOC**（C/C++/JS，不含 `third_party/`） | 运行时主引擎、`libJQuickBase.so`、`libjsapi_proxy.so`、`libof_stock_sidecar.so`、内置 `apps/{openpen-home,openfalcon-sysui,openfalcon-video}`、`profiles/*.json`、子引擎与测试 |
| `openfalcon-hub/` | `POSC-PMC/openfalcon-hub.git`（**未纳入 `.gitmodules` 也未在 `.gitignore` 忽略**） | **21,443 LOC**（Rust/C/TS/JS/Vue） | `crates/{of-agent,of-ctl,of-relay,of-proto}`、`bridge/ofbridge.c`、`miniapp/`、`scripts/publish-ota.sh` |
| `openfalcon-sdk/` | `POSC-PMC/OpenFalcon-SDK.git`（**未纳入 `.gitmodules` 也未在 `.gitignore` 忽略**） | **18,067 LOC**（TS/JS/C/Dart） | `packages/{types,sdk,ui,vite-plugin,cli}`、`native/`、`flutter/`、VitePress 文档与 `sim-runtime.js` |
| `piliplus-openfalcon/` | `POSC-PMC/piliplus-openfalcon.git`（嵌套独立仓） | 第三方客户端移植 | Flutter 客户端移植（依赖 `openfalcon_flutter` 桥接） |

> **治理隐患**：`openfalcon`、`openfalcon-hub`、`openfalcon-sdk` 之间共享大量隐式契约（`OPENFALCON_*` 环境变量、Unix Socket HTTP/IPC、`device_profile.json` Schema、OTA 目录结构、`openfalcon_game.h` 与 `glibc_229_compat.cpp`），但只有 `openfalcon` 被 git submodule 锁定版本。任何一端单仓修改都可能造成跨仓静默失配。

### 2. 核心巨石文件清单（不含第三方代码）

| 文件 | 行数 | 混杂职责数量 | 主要风险 |
| :--- | ---: | :--- | :--- |
| `openfalcon/src/runtime/main.cpp` | **13,198** | 9+ 套状态机 | 单类 `RuntimeHost` 占 ~10,000 行，异步回调交叉改写 ~80 个成员字段 |
| `openfalcon/src/jsapi/system_jsapis.cpp` | **12,038** | 12+ 独立业务域 | ~98 个文件级 `static` 全局变量/互斥锁，多会话共存时存在串扰与泄漏风险 |
| `openfalcon/src/stock_sidecar/stock_sidecar_preload.cpp` | **7,237** | 6 类底层 Hook/协议 | 单一 `LD_PRELOAD` 同时承载双 Wayland 协议栈、虚拟 DRM/FBDEV、stat/open 拦截与 C++ 符号劫持 |
| `openfalcon/src/dom/dom_bindings.cpp` | **6,917** | 4 类引擎职责 | 混杂 DOM 树变更、Canvas 2D 批处理、触控调节与 `<video>` 子进程管理 |
| `openfalcon/src/renderer/wl_cairo_window.cpp` | **5,720** | 3 显示后端 + 内核加载 | 被全部 3 种 `OF_DISPLAY_*` 共用编译，且在渲染层直接 `finit_module` 加载 Mali `.ko` 与拉起 Weston |
| `openfalcon/src/dom/jsfm_bootstrap.h` | **4,572** | JS 运行时引导 | 以 C++ 原始字符串硬编码 4,572 行 JS，无 ESLint/TypeScript 校验与独立单测 |
| `openfalcon/src/platform/device_profile.cpp` | **1,985** | 6 类平台逻辑 | 含 66 处硬编码机型/平台引用，把配置解析、VFS 沙箱、清单缓存、能力矩阵、偏好持久化与边缘手势耦合在一起 |
| `openfalcon-sdk/packages/cli/assets/sim-runtime.js` | **2,802** | 浏览器端模拟实现 | 独立于 `jsfm_bootstrap.h` 与 `dom_bindings.cpp` 维护第三份 JS/DOM 语义 |

---

## 二、“改代码改出 Bug / 修一引入多”的根因剖析

### 1. `src/runtime/main.cpp`：无头文件边界的 10,000 行上帝类
整个文件没有对外拆分的内部头文件，全部实现挤在一个匿名命名空间中：
- `CrashBreadcrumbs` / `CrashSink`（`L206–L690`）
- `HostAbiCaps` / `FailedPluginDiag`（`L693–L1200`）
- `SubEngineCandidate` & `SubEngineHostController`（`L1205–L3022`）
- **`RuntimeHost` 单类（`L3023–L13020`，近 10,000 行）**，之后直接接 `falcon_entry`（`L13021`）与 `main`（`L13195`）

`RuntimeHost` 内部将 9 个本应正交的状态机揉在了一起，并通过 `postMainCallback` / `runOnMainThreadTimed` / `withSessionLooperScope` 等异步 lambda 交叉读写约 80 个共享成员字段：
1. 前台 `mSession` + `mBackgroundSessions` + headless service（`startAppServiceByKey` `L7491`）+ 用户保活固定（`L6450`）+ 低内存 OOM 回收（`pruneBackgroundSessions` `L9386`）；
2. `StockSidecar` 生命周期、Canvas Surface 挂载与自动休眠（`hibernateStockSidecar` `L12732`）；
3. 顶部控制面板（`openfalcon-sysui`）下拉滑动物理动画（`handlePanelPullMove` `L12062`、`tickPanelSlide`）；
4. 5 槽多点触控与游戏触控档位动态切换（`resolveEffectiveTouchProfile`、`mSubTouchPipe`）；
5. 物理按键、息屏/亮屏状态与 ALSA 播放占用检测（`runLoop` `L5688`）；
6. 包安装/卸载同步与别名解析（`syncPackagesAndNotifyHome` `L3872`、`launchApp` `L4772`）；
7. Unix Socket HTTP 调试/控制服务端（`handleControlCommand` `L10005–L11920`）。

**后果**：修改任何一个子流程（如 `sysui` 下拉动画或视频 OOM 防护），都很难在不通读数千行的前提下确认它是否破坏了 `mBackgroundSessions` 回收、Sidecar Canvas 分离或 `mSubTouchPipe` 取消逻辑。

### 2. `src/jsapi/system_jsapis.cpp`：98 个文件级 `static` 状态的多会话隐患
文件把 12+ 个互不相关的模块全部堆在一个编译单元内：Audio/Sound 事件（`L86–L1620`）、Wi-Fi（`L1623+`）、HTTP/cURL（`HttpCurlApi` `L2093+`）、FS & VFS 沙箱（`extractFsPathArg` `L4027+`）、KV Storage（`L4743+`）、Crypto MD5/SHA1/SHA256/HMAC（`L4934+`）、Zip（`L5571+`）、SQLite3 `dlopen`（`L5668+`）、C 模块注册/追踪（`ModSpec` `L6194+`）、WebSocket 线程（`WsSessionState` `L6977+`）、`openpen-aid` OCR/ASR（`L7660+`）、Service/Intent/Shell 代理（`L8140+`）。

更关键的是，它依赖 `static WlCairoWindow *g_win`、`g_pkg`、`g_pwr`、`g_hooks`、`g_wsRegistry`、`g_httpCancelFlags`（`L59–L68`、`L2033`、`L7003`）等**进程级单例**，而不是按 `JsSession` / `RuntimeHost` 绑定的上下文对象。在如今 `openfalcon-sysui`、`openpen-home`、保活应用与后台服务常驻共存的架构下，会话切换、销毁和异步回调极易产生竞态与资源泄漏。

### 3. `src/stock_sidecar/stock_sidecar_preload.cpp`：四模式 `LD_PRELOAD` 耦合体
单个 7,237 行动态库 `libof_stock_sidecar.so` 同时承担：
- 扫描原厂 `libfalcon.so` ELF 符号自动判定显示模式（`detectStockDisplayMode` `L3136`）；
- 内嵌迷你 Wayland 合成器，同时维护老版 `wl_shell`（`L1848`）与 RK3562 Buildroot 2021.11 的 `xdg_wm_base`（`L1912`）；
- 虚拟 DRM/KMS ioctl + memfd（`SidecarDisplayMode::DrmEvdev`）；
- 虚拟 `/dev/fb0` memfd（`SidecarDisplayMode::FbdevEvdev`）；
- 虚拟 `evdev` 触控与按键注入；
- glibc/uClibc 全家族 `__xstat`/`stat64`/`open` 路径与 Socket 重定向（`L5728–L5895`）；
- 原厂 C++ mangled 符号劫持（`FalconStack`、`YButtonEventModulePrivate`、`YRecordCenterPrivate` `L5909–L6060`）。

### 4. `src/renderer/wl_cairo_window.cpp`：严重越层与三后端宏交织
根据 `CMakeLists.txt:436,457,480`，该文件被**全部三种显示目标**（`OF_DISPLAY_WAYLAND`、`OF_DISPLAY_KMS`、`OF_DISPLAY_SHM_PROXY`）共同编译，内部充斥大量 `#if defined(OF_DISPLAY_...)` 条件块。更严重的是，窗口渲染类内部直接调用了 `syscall(SYS_finit_module, ...)`（`L1541–L1795`）加载 RK3562 内核模块（`pen_gpu_power.ko`、`pen_gpu_platform.ko`、`bifrost_kbase.ko`、`pen_system_heap.ko`）并负责拉起/清理自管 `weston` 进程（`L1563–L1950`），严重违反分层原则。

### 5. `src/dom/dom_bindings.cpp` + `jsfm_bootstrap.h` + `sim-runtime.js`：三重实现与零静态检查
- `jsfm_bootstrap.h` 把 4,572 行 JS 包裹在 C++ 头文件字符串中，改 JS 必须重编 C++ 且无法享受 JS linter/单测；
- `dom_bindings.cpp` 把 DOM 绑定、Canvas 2D 批处理（`L1454+`）、触控预处理与 `<video>` 外部解码进程管理（`mpv`/`gst`/`ffmpeg` worker，`L5314–L6720`）混在一起；
- `openfalcon-sdk/packages/cli/assets/sim-runtime.js`（2,802 行）另起炉灶维护浏览器模拟器语义，容易与真机运行时行为漂移。

### 6. `src/platform/device_profile.cpp` 与 55+ 未文档化环境变量
- `device_profile.cpp`（1,985 行）把 6 种不同职责塞进同一个文件，且包含 66 处硬编码机型/平台名判断；
- 全仓散落 **55+ 个 `OPENFALCON_*` / `OF_*` 环境变量**（分散在 15+ 个 C++ 文件的 `getenv(...)` 调用中），由 `of-agent`（`switcher.rs`）、`deploy-*-stock.sh` 与子引擎拉起器各自注入，缺乏统一 Schema、默认值与优先级说明。

---

## 三、“修好 A 机型改坏 B 机型”的根因剖析（附本次审计新发现的 3 处现存隐患）

### 1. 4 套原厂编译产物复用 10+ 种截然不同的固件与硬件拓扑

| 编译产物 | ABI / 显示后端 | 共用机型（`platformId`） | 关键硬件/固件差异（极易误伤点） |
| :--- | :--- | :--- | :--- |
| **`p5-stock`** | `aarch64` / `glibc <= 2.29`（含 `GLIBC_2.17` math `.symver`） / `OF_DISPLAY=wayland` | **P5** (`almond_platform`)<br>**X3S** (`cherry3566_platform`)<br>**X3** (`cherry3326_platform`) | P5/X3S 是 RK3566 `wl_shell` + `glibc 2.29`；X3S 需额外打包 `x3s-extra-libs`；**X3 是 RK3326 `glibc 2.27`**，且需 `libjpeg.so.62` + `libpng16` 垫片 |
| **`x7p-stock`** | `aarch64` / `glibc <= 2.36` / `OF_DISPLAY=wayland` + 静态 Cairo | **X7P 标准版** (`popcorn_platform`)<br>**X7P 长续航版** (`y02_1_platform`)<br>**X7** (`orange_platform`)<br>**X6 Pro Gen2** (`melon_pro_platform`)<br>**P6** (`olive_platform`) | **同一份二进制横跨 4 种相反 GPU/Wayland 拓扑**：<br>• `popcorn`：DT GPU `okay`，无原厂 Mali，自管 Weston + `admit_enabled=1` + Sidecar `DrmEvdev`<br>• `y02_1`：原厂 `g13p0` Mali 常驻 `/dev/mali0` + `yd_hal_tap` 内核去重怪癖，仍需 `pen_system_heap.ko` (`141e209`)，自管 Weston + Sidecar `DrmEvdev`<br>• `orange`：DT GPU **`disabled`** (`71ad42f`)，需 `admit_disabled=1`，`480x960` DRM (`960x266 @ yoffset=107`) + `hyn_ts tp_xoffset=113`<br>• `melon_pro` / `olive`：**原厂 Weston (`wayland-0`) 常驻** + `g13p0` Mali，直连外部 Wayland（不带 `gpu-runtime`），Sidecar 必须走 **`xdg_wm_base`**（无 `wl_shell`！`a26a929`） |
| **`x5-stock`** | `armv7l` / `glibc 2.23` / `OF_DISPLAY=kms` (`OF_USE_DRM=OFF` = 直写 `fbdev`) + 静态 Cairo | **X5** (`coco_platform`)<br>**X6 Pro Gen1** (`melon_platform`) | **注意商品名冲突**：同叫“X6 Pro”，Gen1 (`melon_platform`) 是 32 位 CV1826 `x5-stock`，Gen2 (`melon_pro_platform`) 是 64 位 RK3562 `x7p-stock` |
| **`r3-stock`** | `armv7l` Cortex-A7 / `uClibc-ng` / `OF_DISPLAY=kms` (DRM dumb-buffer) + 静态 Cairo | **R3** (`y11_platform`) | `<256MB` 低内存档位、`640x172` 超窄屏、无 `glibc`、必须警惕 OOM 与小屏布局溢出 |

### 2. 五级 Profile 覆写流水线与 6 处分散的机型元数据
运行时最终生效配置经过 **5 层串联覆写**：
1. `platform_config.h` 编译期 `#ifdef` 默认值；
2. 打包的 `device_profile.json`；
3. 原厂 `/usr/configs/config.json` 与 `/etc/miniapp/resources/cfg.json`（`applyStockCfgJson`）；
4. `inferModelFromSkuAndScreenWithDt` 基于 SKU/分辨率/DT 的启发式推断；
5. `shell_prefs.json` 与 `OPENFALCON_*` 环境变量。

近期多个修复提交（如 `4cace00`、`29b70d8`、`66cb054`）均源于其中某一层静默覆盖了另一款共包机型的字段。同时，机型元数据被重复维护在 **6 个没有自动化一致性校验的地方**：
- `openfalcon/profiles/*.json`（12 份）
- `boards/*/openfalcon_profile.json`（2 份）
- `openfalcon/src/platform/device_profile.cpp` 与 `include/openfalcon/device_identity.h`
- `openfalcon-hub`（`recon.rs`、`switcher.rs`、`updater.rs`、`scripts/publish-ota.sh`）
- `openfalcon-sdk/packages/cli/src/presets.ts`
- `scripts/deploy-*-stock.sh`

### 3. 审计发现的 3 个现存 Bug / 代码漂移（**均已在 Phase 0 修复并纳入 `scripts/check-contracts.sh` 门禁**）

> **状态**：以下 3 项隐患已在 Phase 0 修复并提交验证，由 `scripts/check-contracts.sh` 持续拦截回归。

1. **[LIVE BUG #1] `BOARD=youdao-p5` 构建 Rootfs 时静默装入过期且方向反转的 Profile**
   - **位置**：`rootfs/build-debian-rootfs.sh:939-945`
   - **现象**：脚本检查 `[ -f "${ROOT_DIR}/openfalcon/profiles/${BOARD}.json" ]`。这对 `youdao-x3s` 命中 `youdao-x3s.json`，但对 `youdao-p5` **未命中**（实际文件名为 `openfalcon/profiles/youdao-p5-openpenos.json`），于是静默回退到停留在 12 月 9 日的 `boards/youdao-p5/openfalcon_profile.json`。
   - **实际漂移内容**：
     - `topPanelAppId`: `""`（正确值应为 `"openfalcon-sysui"`）
     - `protectedResidentAppIds`: `[]`（正确值应为 `["openfalcon-sysui"]`）
     - **`gripRightRotates180`: `true`（正确值应为 `false`，会导致 P5 OpenPenOS 握持旋转 180° 反转！）**
   - 另：`boards/youdao-x3s/openfalcon_profile.json` 也同样落后于 `openfalcon/profiles/youdao-x3s.json`。
   - **修复建议**：删除两份 `boards/*/openfalcon_profile.json` 副本（改为符号链接或直接在 `build-debian-rootfs.sh` 中显式映射 `youdao-p5 -> youdao-p5-openpenos.json`）。

2. **[LIVE BUG #2] `glibc_229_compat.cpp` 在两个仓库间发生双向漂移，`openfalcon_game.h` 手工双份拷贝**
   - **位置**：`openfalcon/src/platform/glibc_229_compat.cpp` vs `openfalcon-sdk/native/compat/glibc_229_compat.cpp`
   - **现象**：
     - `openfalcon/` 版本包含 12 月 18 日新增的 `exp/log/log2/pow@GLIBC_2.17` `.symver` 降级钉死，但 `openfalcon-sdk/` 版本**缺失**——用 SDK 编译且依赖 `<cmath>` 的 `native-game-v1` 插件在 **X3 (`glibc 2.27`)** 上可能加载失败；
     - 反向地，`openfalcon-sdk/` 版本包含 GCC 14 的 `__cxa_call_terminate`（`CXXABI_1.3.15`）及 `__of_glibc229_csu_init`（解决高版本宿主机 `Scrt1.o` 在 `glibc <= 2.33` 上漏跑静态构造函数），而 `openfalcon/` 版本**缺失**；
     - 此外 `openfalcon_game.h`（1,265 行）也是双仓手工复制，目前虽然一致但毫无自动化校验保护。
   - **修复建议**：取两份 `glibc_229_compat.cpp` 的并集（保留 `_STAT_VER_LINUX` 按架构定义 + `GLIBC_2.17` math `.symver` + `__cxa_call_terminate` + `__of_glibc229_csu_init`），同步到两仓，并增加 CI/本地一致性校验脚本。

3. **[DRIFT #3] 版本常量与逆向文档索引漂移**
   - `openfalcon/include/openfalcon/platform_config.h:13` 仍硬编码 `kOpenFalconVersion = "0.4.0"`，而实际发布版本已到 `0.4.3-beta.31`。
   - `docs/re-archive/README.md` 存在 2 条断链（误写 `../openfalcon/docs/...` 而非 `../../openfalcon/docs/...`），漏索引了 `display-power-brightness-and-video-re.md` 以及 `openfalcon/docs/` 下的 3 篇核心 RE 文档（`STOCK_SIDECAR_RE_AND_ADAPTATION.md`、`RK3562_GPU_RUNTIME_RE_AND_ADAPTATION.md`、`ROCKCHIP_VPU_RGA_RE_AND_ACCEL.md`），也未列出本地已缓存的 20 个 IDA Pro 9.3 `.i64` 数据库（`build/ida-cache/`，共 453 MB）。*（注：文档索引与断链已随本次复盘顺手修复。）*

---

## 四、为什么每次 Agent 启动都要花 5 分钟读代码

此前缺乏协作索引时，每个新会话的 Agent 都不得不重复付出以下高昂探索成本：
1. **缺少 `AGENTS.md`**：每次都要 `ls`、`find`、`git log` 重新建立 4 仓拓扑与构建矩阵心智模型；
2. **巨石文件迫使分片通读**：想找 `RuntimeHost` 的一个方法或 `system_jsapis.cpp` 的某个模块，需要反复 `grep` + 多次读取 200~800 行上下文；
3. **逆向知识分散**：RE 结论分散在 `docs/re-archive/` 与 `openfalcon/docs/` 两处，且没有 `.i64` 缓存清单，容易重复跑 IDA 全量分析；
4. **隐式跨机型陷阱无处警示**：Agent 往往在改完代码或被真机报 Bug 后才发现 `x7p-stock` 共包覆盖 5 种差异巨大的 RK3562 变体，或误把“X6 Pro”当成单机型。

本次已建立根级 [AGENTS.md](../../AGENTS.md) 与子模块级 [openfalcon/AGENTS.md](../AGENTS.md) 固化拓扑、共享矩阵、巨石文件行号跳转表与 IDA 缓存工作流，可直接把冷启动时间压到 ~15 秒内。

---

## 五、演进与维护路线图（低 Token 成本、零真机回归风险）

核心原则：**先立自动化防线 → 再收束设备能力轴 → 再做纯机械拆分（零业务逻辑变更） → 最后补无头状态机测试**。每一期都保证可随时中断、每次提交独立可验证。

### Phase 0：止血与自动化防线（1~2 天，极低风险）
1. **修复 3 处现存隐患**：
   - 修复 `rootfs/build-debian-rootfs.sh:939-945` 中 `youdao-p5` Profile 路径映射，移除过期的 `boards/*/openfalcon_profile.json` 重复副本；
   - 合并 `openfalcon/` 与 `openfalcon-sdk/` 两份 `glibc_229_compat.cpp` 的并集；
   - 同步 `kOpenFalconVersion` 或改为由 CMake/单一版本源注入。
2. **新增 `scripts/check-contracts.sh`（<0.5s 静态门禁）**：
   - `diff -q` 校验双仓共享文件（`openfalcon_game.h`、`glibc_229_compat.cpp`）完全一致；
   - 校验全部 `openfalcon/profiles/*.json` 语法与必填字段合法，且每个 profile 均在 `openfalcon-hub/scripts/publish-ota.sh` 有对应路由；
   - 检查版本常量一致性。
3. **新增主机端 `profile_matrix_test`（<0.2s C++ 单测）**：
   - 读取全部 12 份 `openfalcon/profiles/*.json`，结合模拟的原厂 `cfg.json` / SKU / DT 样本喂给 `detectPlatformProfile()`，用 Golden 断言锁定关键字段（`platformId`、`screen`、`topPanelAppId`、`gripRightRotates180`、`homeKeyCodes`、`quirks` 等）。
   - **收益**：在编译期拦截 ~90% 的“改 A 机型覆盖 B 机型配置”回归。

### Phase 1：能力轴驱动的设备模型重构（彻底终结跨机型误伤）
1. **用正交能力枚举替代代码里的机型名/板名判断**：
   在 `RuntimePlatformProfile` 中显式引入以下正交字段（由 JSON 直接声明，运行时代码只判断能力、不判断机型）：
   - `CompositorMode`: `ExternalWayland | SelfManagedWeston | DirectDrm | DirectFbdev`
   - `StockSidecarMode`: `Disabled | WaylandWlShell | WaylandXdg | DrmEvdev | FbdevEvdev`
   - `GpuBootstrapMode`: `None | PreloadedFwMali | GuardedKernelModule`
   - `RamTier`: `Sub128M | Sub256M | Std512M | High1G`
2. **冻结配置生命周期 + 来源可观测**：
   - 启动完成解析后，将 `RuntimePlatformProfile` 暴露为不可变 `const` 引用，禁止运行期随意原地修改；
   - 新增 `miniapp_cli effectiveProfile` 命令，打印每个关键字段的最终值及来源层（`default` / `profile.json` / `stock cfg.json` / `heuristic` / `shell_prefs` / `env`），大幅缩短真机排障时间。
3. **收口 55+ 环境变量**：
   - 新增单一 `RuntimeEnvConfig::fromEnv()` 结构体集中读取全部 `OPENFALCON_*` / `OF_*` 环境变量，并输出精简环境变量文档。
4. **单一数据源生成跨仓配置**：
   - 以 `openfalcon/profiles/*.json` 为唯一真源，通过小脚本生成或校验 `openfalcon-sdk/packages/cli/src/presets.ts` 与 `openfalcon-hub/scripts/publish-ota.sh` 路由表。

### Phase 2：绞杀者模式拆解 6 个巨石文件（纯机械切分、不改业务逻辑）
**低 Token 省钱铁律**：每次 commit 只抽离 **1 个独立文件**，不顺手改业务逻辑，拆完立刻跑 `cmake --build build/host && 测试`，把日后 Agent 每次修改需阅读的上下文从 13,000 行压降至 **<800 行**。

建议拆分目标布局：
1. **`src/runtime/main.cpp`（13.2k → <500 LOC）**：
   - `crash_sink.{h,cpp}`（`CrashBreadcrumbs` / `CrashSink`）
   - `abi_probe.{h,cpp}`（`HostAbiCaps` / `FailedPluginDiag`）
   - `subengine_controller.{h,cpp}`（`SubEngineCandidate` / `SubEngineHostController`）
   - `debug_http_server.{h,cpp}`（`handleControlCommand`）
   - `panel_slide_controller.{h,cpp}`（`handlePanelPullMove` / `tickPanelSlide`）
   - `stock_sidecar_manager.{h,cpp}`（`StockSidecar` 挂载与休眠）
   - `session_manager.{h,cpp}`（前后台会话、保活、service、OOM 回收）
2. **`src/jsapi/system_jsapis.cpp`（12.0k → 8 个领域文件）**：
   - 将 98 个 `static` 全局变量收敛进 `JsApiHostContext` 与 per-`JsSession` 上下文；
   - 拆分为 `src/jsapi/{net_http,net_ws,fs_vfs,crypto_zip,sqlite,wifi_bt,media_aid,shell_intent}.cpp`。
3. **`src/renderer/wl_cairo_window.cpp`（5.7k → 分层隔离）**：
   - 将 Mali `.ko` `finit_module` 与自管 Weston 进程管理抽离到 `src/platform/rk3562_gpu_weston_bootstrap.{h,cpp}`；
   - 按 `OF_DISPLAY` 拆分 `wayland_window.cpp`、`kms_window_bridge.cpp`、`shm_proxy_window_bridge.cpp`，消除宏交织。
4. **`src/stock_sidecar/stock_sidecar_preload.cpp`（7.2k → 5 个模块）**：
   - `src/stock_sidecar/{wayland_compositor,drm_emu,fbdev_emu,vfs_stat_hooks,falcon_symbol_hooks}.cpp`。
5. **`src/dom/dom_bindings.cpp` & `jsfm_bootstrap.h`**：
   - 把 `jsfm_bootstrap.h` 还原为独立 `src/dom/jsfm_bootstrap.js`，由 CMake 构建期生成头文件，并接入基础 JS 语法检查；
   - 从 `dom_bindings.cpp` 抽离 `<video>` 子进程管理至 `src/media/dom_video_player.cpp`。
6. **`src/platform/device_profile.cpp`（2.0k → 职责单一）**：
   - 拆出 `vfs_uri_resolver.cpp`、`app_manifest_cache.cpp`、`runtime_capabilities.cpp`、`shell_prefs.cpp`、`edge_gesture.cpp`。

### Phase 3：无头状态机测试与多仓协同门禁
1. **主机端无头 `RuntimeHost` 状态机单测**：
   - 在 `x86_64` 不依赖真机测试关键生命周期组合：`openpen-home` ↔ 普通应用 ↔ `openfalcon-sysui` 下拉 ↔ `StockSidecar` 休眠/唤醒 ↔ 音频保活 ↔ `<256MB` OOM 驱逐。
2. **统一 `make check` 门禁（<5s）**：
   - 串联 `ime_engine_test`、`touch_filter_test`、`pkg_security_test`、`profile_matrix_test`、`openfalcon-hub` 的 `cargo test` 及 `scripts/check-contracts.sh`。
3. **多仓版本锁步规范**：
   - 在发版脚本与文档中显式记录兼容的 `openfalcon` commit + `openfalcon-hub` tag + `openfalcon-sdk` API level，避免跨仓升级断层。

---

## 附：本次审计验证时可立即复用的现有基建
- **已有主机 C++ 单测**：`openfalcon/src/ime/ime_engine_test.cpp`、`src/runtime/touch_filter_test.cpp`、`src/ipc/pkg_security_test.cpp`
- **已有 Hub Rust 单测**：`openfalcon-hub/crates/{of-agent,of-relay,of-ctl}` 共 **34 个 `#[test]`**
- **已有 SDK CI**：`openfalcon-sdk/.github/workflows/ci.yml`、`packages/cli/test/`
- **已有 IDA Pro 9.3 缓存**：`build/ida-cache/*.i64`（20 个数据库，453 MB），详见 [docs/re-archive/README.md](../../docs/re-archive/README.md)

---

## 六、Phase 0–3 落地记录与前后对比

> 所有阶段均以本地原子 commit 提交（未 `git push`），回退锚点：`OpenPenOS@eb15796`、`openfalcon@5da5b0c`、`openfalcon-sdk@d8ea233`。

| 阶段 | 核心交付 | 状态 |
| :--- | :--- | :--- |
| **Phase 0（止血与防线）** | 修复 `build-debian-rootfs.sh` `youdao-p5` profile 路径映射并将 `boards/youdao-{p5,x3s}/openfalcon_profile.json` 改为符号链接；取并集同步两仓 `glibc_229_compat.cpp`；CMake 注入 `kOpenFalconVersion="0.4.3-beta.31"`；新增 `scripts/check-contracts.sh` 与 12 机型 Golden `profile_matrix_test` | **已落地完成** |
| **Phase 1（能力轴与可观测）** | 新增 `RuntimeEnvConfig` (`include/openfalcon/runtime_env.h`, `src/platform/runtime_env.cpp`)；`RuntimePlatformProfile` 引入 4 组正交能力枚举与 `resolutionTrace` 溯源；`wl_cairo_window.cpp` 移除硬编码 `y02_1_platform`；新增 `/profile-diag` 与 `miniapp_cli profile-diag` | **已落地完成** |
| **Phase 2A（平台/渲染/DOM 拆分）** | `device_profile.cpp` 拆出 6 个单一职责模块；抽离 `self_weston_supervisor.{h,cpp}`（Mali `.ko` & Weston）；`jsfm_bootstrap.h` 还原为 `jsfm_pre_vue.js` + `jsfm_post_vue.js` + `tools/gen_jsfm_header.py` + `jsfm_bootstrap_test`；抽离 `dom_video.cpp` | **已落地完成** |
| **Phase 2B（运行时/JSAPI/Sidecar 拆分）** | `main.cpp` 抽离 `crash_diagnostics.{h,cpp}`、`elf_abi_probe.{h,cpp}`、`subengine_host.{h,cpp}`；`system_jsapis.cpp` 抽离 `jsapi_internal.h` + `jsapi_{fs_storage,crypto_zip_sqlite,http_ws}.cpp`；`stock_sidecar_preload.cpp` 抽离 `sidecar_qjs_polyfills.{h,cpp}` | **已落地完成** |
| **Phase 3（状态机单测与统一门禁）** | 新增 `lifecycle_policy_test.cpp`（低内存 R3 / 1GB 保活 / `ShellPreferences` / `Guardrail` 引擎路由）；新增 `scripts/check-all.sh` 与根级/`openfalcon/` `make check` 门禁；刷新 `AGENTS.md` 与本文档 | **已落地完成** |

### 巨石文件瘦身对比

| 原文件 | 重构前 | 重构后 | 抽离出的独立模块 |
| :--- | ---: | ---: | :--- |
| `src/runtime/main.cpp` | 13,198 | **10,268** | `crash_diagnostics` (520)、`elf_abi_probe` (627)、`subengine_host` (439) |
| `src/jsapi/system_jsapis.cpp` | 12,038 | **7,502** | `jsapi_fs_storage` (1,020)、`jsapi_crypto_zip_sqlite` (1,330)、`jsapi_http_ws` (2,356) |
| `src/stock_sidecar/stock_sidecar_preload.cpp` | 7,237 | **5,664** | `sidecar_qjs_polyfills` (1,626) |
| `src/dom/dom_bindings.cpp` | 6,917 | **5,330** | `dom_video` (1,641) |
| `src/renderer/wl_cairo_window.cpp` | 5,720 | **5,244** | `self_weston_supervisor` (549) |
| `src/dom/jsfm_bootstrap.h` | 4,572 | **已移除** | `jsfm_pre_vue.js` (2,115) + `jsfm_post_vue.js` (2,443) + 构建期生成 |
| `src/platform/device_profile.cpp` | 1,985 | **1,164** | `vfs_storage` (292)、`app_manifest` (201)、`runtime_capabilities` (250)、`shell_prefs` (194)、`edge_gesture` (163)、`runtime_env` (131) |

### Phase 4（HAL、VHAL 与护栏专项重构）—— 已落地完成

| 主题 | 核心交付 | 新增/拆分模块与单测 |
| :--- | :--- | :--- |
| **三端护栏规则合一** | 消除 Host Guardrail / `libof_stock_sidecar.so` / VHAL 5 处真实漂移（守护进程防杀名单、`packages.json.{tmp,bak}`、`/root` 与 `/tmp/openfalcon-dbg.socket` + `/var/run/miniapp-dbg.socket` + `/run/miniapp-dbg.socket`、块设备/内核模块/作用域挂载、`evtest --grab` 静默中和），区分 `FsGuardSurface::JsOrPluginFs` 与 `SidecarPreload`（放行字符设备与 `/proc`/`/sys`） | `include/openfalcon/guardrail_rules.h` (72)、`src/runtime/guardrail_rules.cpp` (521)（零 QuickJS/JQuick 符号，同时链入 `libof_stock_sidecar.so`） |
| **`guardrail.cpp` (2,922 LOC) 职责拆分** | 删除巨石 `guardrail.cpp`，将占比 1/3 的 GStreamer 管线改写与 `<hole>` BGRx 帧桥迁回 `src/media/`，切断 `wl_cairo_window.cpp` / `wl_gles_renderer.cpp` 对 `guardrail.h` 的反向依赖 | `src/media/gst_pipeline_underlay.{h,cpp}` (51/997)、`src/runtime/guardrail_policy.cpp` (814)、`src/runtime/cmodule_inspector.cpp` (878) |
| **多会话并发归属与 RELRO 加固** | QuickJS/FS/VHAL 改用 `effectiveGuardrailModeForApp(appId)` 消除 `g_guardrailMode` 跨会话串扰；VHAL 通过 `PT_LOAD` 地址区间登记与 `vhalResolveCallerAppId(__builtin_return_address(0))` 识别原生插件线程归属，并按页恢复 `PT_GNU_RELRO` 内部 `PROT_READ` 权限 | `src/runtime/vhal_internal.h` (23)、`src/runtime/vhal_elf_patcher.cpp` (308)、`src/runtime/vhal.cpp` (1,959)、`src/runtime/guardrail_rules_test.cpp` (255) |
| **HAL 零阻塞与去反向依赖** | `DeviceHalHub` 以 `HalWindowBridge` 替换 `WlCairoWindow*`；`device_identity.h` (390→94 LOC) 下沉文件/ioctl I/O 至 `sys_config_store.cpp`；OpenPenOS `PowerManager` 背光读写统一走 `DeviceHalHub`；消除 `vhal.cpp` 5× `amixer` shell fork，Wi-Fi/蓝牙改用 `AF_BLUETOOTH` ioctl、`SIOCGIFADDR`、`wpa_supplicant` UNIX socket 与后台异步队列 | `src/hal/device_hal.cpp` (450)、`hal_display_power.cpp` (599)、`hal_audio_route.cpp` (785)、`hal_connectivity.cpp` (486)、`hal_input_keys.cpp` (301)、`include/openfalcon/hal_key_policy.h` (181)、`src/platform/sys_config_store.cpp` (351)、`src/hal/hal_input_audio_test.cpp` (225) |

> Host C++ 单测已由 7 套扩充至 **9 套**（新增 `guardrail_rules_test` 与 `hal_input_audio_test`），均由 `make check` 统一门禁驱动。

### Phase 5（原厂系统 Hook、OCR/语音、连接控制与 SubEngine 分片 IPC 重构）—— 已落地完成

| 主题 | 核心交付 | 新增/重构模块与单测 |
| :--- | :--- | :--- |
| **256KB 分片 SubEngine IPC** | 在保持 `OfSubEngineShmHeader` (64B) 与 `OfSubEngineMsg` (2048B) 固定布局的前提下，新增 `PayloadChunk` (200) 分片重组器（8 槽位有界）、能力位协商与专用 `InjectTestOcr` (117) / `SyncStockToggle` (118) 操作码（移除 `VoiceControl` `param0 == 99u` 魔数） | `include/openfalcon/subengine_ipc.h` (302)、`src/runtime/subengine_host.h`、`src/flutter_subengine/main.cpp`、`src/stock_sidecar/stock_sidecar_preload.cpp` (5,457) |
| **零 QuickJS 共享基础设施与 `/stock-diag`** | 抽取统一 GOT/PLT 补丁器（含 `PT_GNU_RELRO` 按页恢复）、RFC 8259 轻量 JSON 解析器（深度上限 64、`\uXXXX` 与代理对）与原厂 DAL 符号层（尾部 `PROT_NONE` 守卫页替代裸 `calloc(64/256)`、`screenOnOff` 返回类型修正、`OPENFALCON_STOCK_ASR_APP_KEY`/`SECRET` 环境变量覆盖）；新增 `miniapp_cli stock-diag` / `/stock-diag` | `include/openfalcon/elf_got_patcher.h` (41)、`src/platform/elf_got_patcher.cpp` (261)、`include/openfalcon/mini_json.h` (55)、`src/platform/mini_json.cpp` (423)、`include/openfalcon/stock_dal_symbols.h` (55)、`src/platform/stock_dal_symbols.cpp` (329)、`src/runtime/vhal_elf_patcher.cpp` (189)、`src/runtime/aid_client.cpp` (202)、`src/platform/stock_ocr_voice.cpp` (1,267) |
| **HAL 连接控制、真实 BT/耳机 JSAPI 与原厂 AI 桥接** | `wifi` JSAPI 迁移至 `DeviceHalHub`（消除 `system("wpa_cli")`、1600ms 阻塞休眠与 detached 线程，增加 Buildroot DHCP 回退）；`bluetooth`/`headSetInfo` 替换为真实 HAL 模块；无 `ai.sock` 时 `asr`/`ocr`/`ai` 自动桥接原厂 Hook（返回 `"backend":"stock"`）；将 X7P 握持反转一次性迁移收敛为 `PlatformQuirks::migrateInvertedGripHandOnce` 并消除 `.weston_spin_drm.conf` mtime 回声；新增 `normalizeStockSettingsPage` 与统一 `getSystemSnapshot` | `src/hal/device_hal.cpp` (467)、`src/hal/hal_connectivity.cpp` (869)、`src/platform/stock_platform.cpp` (669)、`src/jsapi/system_jsapis.cpp` (7,398)、`src/runtime/main.cpp` (10,416)、`profiles/youdao-x7pro-stock.json`、`src/platform/stock_integration_test.cpp` (297) |

> Host C++ 单测已进一步扩充至 **10 套**（新增 `stock_integration_test`），均由 `scripts/check-all.sh` / `make check` 统一门禁驱动；全部 4 个原厂目标的 `libof_stock_sidecar.so` 均已通过 `readelf -Ws` 验证零 `JS_`/`JQuick` 未定义符号。

### Phase 6（Sidecar 统一注册表、插件缓存、`StockSidecar` 分级驻留与 5 模块拆分）—— 已落地完成

| 主题 | 核心交付 | 新增/重构模块与单测 |
| :--- | :--- | :--- |
| **统一 `SidecarRegistry` 与 `addons/<id>` 规范布局** | C++ 与 `of-agent` 统一收口 addon/worker/gpu-runtime/extra-libs 发现与元数据解析（`addon.json`/`addon_meta.json`）；`of-agent` 安装至 `addons/<id>` 并为 `compat32-uclibc`/`compat32-glibc`/`compat-flutter-v1` 维护顶层相对符号链接以兼容硬编码 ELF `PT_INTERP`/`DT_RUNPATH`，同时保留未迁移设备的顶层目录回退 | `include/openfalcon/sidecar_registry.h` (97)、`src/platform/sidecar_registry.cpp` (609)、`openfalcon-hub/crates/of-agent/src/{storage.rs,updater.rs}` |
| **分级内存驻留 + 覆盖免疫 `StockSidecarCoordinator`** | 消除下拉 `openfalcon-sysui` 即触发硬编码 `<200MB` / `45s` 强杀 `StockSidecar` 的问题：`overlayPinned` 暂停/清零 `hiddenElapsedMs` 并免除常规低内存卸载（仅紧急 OOM 可回收）；按 `DeviceRamTier` + 实时 `MemAvailable` 分级（`High1GPlus` 充足内存 `abundantIdleTimeoutMs=0` 永久热驻留，`Standard512M` 600s/90s/85MB，`Sub256M` 严格遵循低内存铁律 30s/10s/32MB），支持 `keepAlive`/`backStack`、`MemoryPolicyConfig` 与环境变量覆盖；新增 `miniapp_cli sidecar-diag` / `/sidecar-diag` | `src/runtime/stock_sidecar_coordinator.{h,cpp}` (158/333)、`src/runtime/main.cpp` (10,215)、`src/cli/miniapp_cli.cpp` |
| **单遍缓存 `AppPluginInspector` 与 `subengine_host.h` 瘦身** | 用单遍 `(workspaceDir, mtime)` 缓存、64KB 分块滑窗扫描器替代 3 处重复目录与 32MB 整文件扫描；将 `subengine_host.h` 从 1,526 LOC 压至纯声明 175 LOC，实现迁入 `subengine_host.cpp` | `src/runtime/app_plugin_inspector.{h,cpp}` (60/627)、`src/runtime/subengine_host.{h,cpp}` (175/1,376) |
| **`src/stock_sidecar/` 5 模块拆分** | 将 5,457 LOC 的 `stock_sidecar_preload.cpp` 按职责拆分为 5 个内聚模块（保持 4 个原厂目标 `libof_stock_sidecar.so` 零 `JS_`/`JQuick` 未定义符号及全部 `LD_PRELOAD` `GLOBAL DEFAULT` 导出） | `sidecar_internal.h` (377)、`stock_sidecar_preload.cpp` (1,583)、`sidecar_wayland_server.cpp` (858)、`sidecar_virtual_drm_fb.cpp` (1,831)、`sidecar_posix_hooks.cpp` (604)、`sidecar_stock_hooks.cpp` (407) |
| **单测扩充与 P5 实机验证** | 新增 `sidecar_lifecycle_test.cpp` 覆盖 `High1GPlus`/`Standard512M`/`Sub256M`、覆盖免疫、`SidecarRegistry` 双布局与 64KB 跨块边界扫描；实机 P5 (`p5-stock-0.4.3-beta.33-local`) 验证 `memAvailableKB` 177–190 MB 下拉 `openfalcon-sysui` 6s (`overlayPinned: true`, `hiddenElapsedMs: 0`, `hibernateCount: 0`)、返回桌面 6s (`nextHibernateInMs: -1`) 与热恢复同一 `pid: 31951` (`coldSpawnCount: 1`) | `src/runtime/sidecar_lifecycle_test.cpp` (272) |

> Host C++ 单测已扩充至 **11 套**（新增 `sidecar_lifecycle_test`），均由 `scripts/check-all.sh` / `make check` 统一门禁驱动；`p5-stock`+`p5-compat64`、`x7p-stock`、`x5-stock`、`r3-stock`、`compat32-uclibc` 与 `compat-flutter-v1` 全部交叉编译通过。

### 后续演进建议（已升级为 Phase 7–10 完整路线图）
详细的残余巨石拆解、CMake 工具链治理、弹幕掉帧剖析、成熟三方库替换选型与 Phase 7–10 分阶段计划，见 [POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md](POST_REFACTOR_REVIEW_AND_RENDER_ROADMAP.md)。

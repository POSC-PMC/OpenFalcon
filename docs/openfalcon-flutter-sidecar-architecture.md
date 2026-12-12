# OpenFalcon Flutter Sidecar (`compat-flutter-v1`) 架构与工程组织设计

## 1. 背景、定位与设计原则

在 [OpenFalcon SDK 架构设计](./openfalcon-sdk-architecture.md) 中，OpenFalcon 已经确立了「统一 QuickJS + `240spx` 条形屏弹性布局 + 虚拟路径协议」的核心框架；随后为了在 64 位机型上直接运行存量 32 位 `uClibc-ng` 原生插件应用，OpenFalcon 落地了 **`compat32-uclibc` 兼容子引擎（Sidecar）架构**：由 64 位宿主通过 `SubEngineHostController`（见 [`src/runtime/main.cpp`](../src/runtime/main.cpp)）按需拉起自带 `ld-uClibc` 与私有库闭包的独立子进程，并经由共享内存帧通道（`OPENFALCON_SHM_FD`）与 `SOCK_SEQPACKET` 控制通道（`OPENFALCON_IPC_FD`）无缝接入宿主的合成、手势与输入法管线。

沿着完全一致的 Sidecar 工程范式，本文档设计面向 **64 位高配机型** 的 **`compat-flutter-v1` Flutter 扩展子引擎**：在不膨胀 OpenFalcon 核心二进制、不针对老固件重编 Flutter Engine、不割裂词典笔系统交互的前提下，让高配词典笔以独立 Addon 的形式运行完整 Flutter（Dart AOT + Skia）生态应用。

### 1.1 目标机型与非目标边界

| 机型 / 目标 | SoC / 架构 | 内存 / 显示栈 | 系统 C 库 | Flutter Sidecar 支持策略 |
| :--- | :--- | :--- | :--- | :--- |
| **Youdao X7 Pro** (`popcorn_platform`) | RK3562 (4×A53 `aarch64`) | 1 GB+ / 自托管 Weston 10 + Mali-G52 | `glibc 2.36` / `GLIBCXX 3.4.29` | **首发主力**：内存充裕，已就绪 Mali GPU Runtime，Phase 1 SHM 与 Phase 2 DMA-BUF 均可直通 |
| **Youdao X6 Pro (RK3562 / `X62`)** (`melon_platform`) | RK3562 (4×A53 `aarch64`) | 1 GB / 原厂 Weston 11 + Mali-G52 | `glibc 2.36` / `GLIBCXX 3.4.29` | **主力支持**：与 X7 Pro 同 ABI，`compat-flutter-v1` 与 `media-mpv-v1` 原生运行 |
| **Youdao P5** (`almond_platform`) | RK3566 (4×A55 `aarch64`) | 1 GB / Wayland + Mali-G52 (`r25p0`) | 原厂 **`glibc 2.29`**（或 OpenPenOS `2.36`） | **主力支持**：通过 Sidecar 自带 `glibc 2.36` 闭包直接隔离运行，免去老 sysroot 重编引擎 |
| **Youdao X3S** (`x3s_platform`) | RK3566 (4×A55 `aarch64`) | 512 MB–1 GB / Wayland + Mali-G52 | 原厂 `glibc 2.29`（或 OpenPenOS `2.36`） | **有条件支持**：1 GB 版正常使用；512 MB 版强制启用后台即毁回收策略防 OOM |
| **Host Simulator** (`x86_64`) | `x86_64` Linux 桌面 | Wayland 窗口（多机型视口模拟） | 宿主机 `glibc` | **开发调试必备**：配套 `host-flutter-v1` 运行时，支持 `falcon flutter dev` 热重载 |
| **Youdao R3 / X5 / X6 Pro (CV1826 / `X61`)**（低配） | RV1106 / CV1826 (`armv7l`) | 128 MB–256 MB / KMS 或 FBDEV 无 3D GPU | `uClibc-ng` / `glibc 2.23` | **明确不支持**：通过 `requires: ["runtime.flutter.v1"]` 触发宿主纯黑 Guard Page 拦截 |

> [!IMPORTANT]
> **未安装 OpenFalcon 原厂固件的兜底策略**：与所有 OpenFalcon SDK 应用一致，Flutter `.amr` 包根目录仍由打包器自动注入 ~1.5 KB 的 `BC_VERSION=1` 原厂兜底提示桩（`app.js.bin` + `index.js.bin`）。在未安装 OpenFalcon 的原厂固件上点开会展示「请先安装 OpenFalcon + 返回桌面」，绝不白屏或闪退；在低配机或未安装 `compat-flutter-v1` Addon 的高配 OpenFalcon 上，则会触发 C++ 宿主的系统级 Guard Page 指引前往 OpenFalcon Hub 安装扩展。

### 1.2 四大核心设计原则

1. **主仓与核心二进制零膨胀**：核心 `libfalcon.so` / `miniapp` 维持 3–5 MB 体积与秒级 CMake 编译，不引入 Dart VM、Skia 或 ICU 数据依赖；不运行 Flutter 应用的用户零空间与内存开销。
2. **自包含 `glibc 2.36` 运行库闭包**：仿照 [`tools/build-compat32.sh`](../tools/build-compat32.sh) 打包 `ld-uClibc` 闭包的思路，`compat-flutter-v1` 在包内自携带 Debian Bookworm `ld-linux-aarch64.so.1`（`glibc 2.36`）与完整 C/C++ 运行库闭包。子进程彻底运行在私有链接命名空间中，**无需为兼容 P5/X3S 原厂 `glibc 2.29` 去交叉重编 20 GB 的 Flutter Engine 源码，实现全系 64 位机型一包通跑**。
3. **宿主统一合成与词典笔交互 100% 继承**：Sidecar 不创建独立 Wayland 顶层窗口抢占桌面或破坏定制合成器状态，而是作为纯无头渲染引擎将帧像素/DMA-BUF 注入宿主 `SubEngineHostController` 管理的代理 `<canvas>` 节点。由此天然继承：
   - P5（`960×266`, `yOffset=107`）与 X3S（`800×254`, `yOffset=113`）的物理屏居中裁切；
   - 180° 左右手握持动态翻转；
   - 顶部下拉控制栏（`mSlideOverlay`）、左边缘滑动返回（`EdgeGestureRecognizer`）、纯黑电源菜单、Toast 与 `miniapp_cli` 截图；
   - 宿主自带纯黑拼音/笔尖扫描/语音转写输入法（`ImeController`）。
4. **按世代冻结 AOT ABI（`compat-flutter-v1`）**：Flutter Release AOT 产物 `libapp.so` 与 `libflutter_engine.so` 存在严格的 Dart VM Snapshot Hash 强绑定。OpenFalcon 通过「Addon 世代冻结」机制彻底化解该风险：`compat-flutter-v1` 永久锁定单一经过验证的 Flutter LTS commit；未来若需升级至新世代 Engine，以 `compat-flutter-v2` 并存发布，存量 `.amr` 永不失效。

---

## 2. 整体系统架构与 `compat32` 逐层对照

### 2.1 系统全景架构

```mermaid
flowchart TB
    subgraph Dev["OpenFalcon-SDK (应用开发者侧)"]
        CLI["falcon flutter (create / dev / build)"]
        DartPkg["openfalcon_flutter Dart 插件 + 240spx 条形屏套件"]
        AmrPack["dual-entry .amr 打包器 (BC_VERSION=1 桩 + of_flutter/)"]
        CLI --> DartPkg --> AmrPack
    end

    subgraph Hub["OpenFalcon Hub (按需 OTA 分发)"]
        OtaIdx["OtaIndex.addons['compat-flutter-v1']"]
        Agent["of-agent 按需下载/校验签名/卸载 (/userdisk/openfalcon/compat-flutter-v1)"]
        OtaIdx --> Agent
    end

    subgraph Host["64-bit OpenFalcon 宿主进程 (libfalcon.so / miniapp)"]
        Detect["SubEngineCandidate 检测 (Compat32 / FlutterV1)"]
        SubCtrl["SubEngineHostController (进程托管与内存水位回收)"]
        ProxyDom["代理 DomBridge (单 canvas 节点)"]
        GLES["Gles2Renderer (180°翻转 / 顶栏叠加 / 电源菜单 / 截图)"]
        IME["WlCairoWindow IME & EdgeGestureRecognizer"]
        HAL["IPlatformBackend (openpen-aid 扫描语音 / 硬件按键 / 背光音量)"]
        Detect --> SubCtrl
        SubCtrl --> ProxyDom --> GLES
        SubCtrl <--> IME
        SubCtrl <--> HAL
    end

    subgraph Sidecar["compat-flutter-v1 独立 Sidecar 子进程"]
        LD["自带 ld-linux-aarch64.so.1 (glibc 2.36 私有闭包)"]
        Runner["bin/flutter_subengine (~1200 行纯 C++17 Embedder)"]
        Eng["libflutter_engine.so + icudtl.dat (zh/en) + libapp.so"]
        LD --> Runner --> Eng
    end

    AmrPack --> Detect
    Agent --> Sidecar
    SubCtrl -- "OPENFALCON_SHM_FD (Phase 1 双缓冲 SHM)\n或 SCM_RIGHTS DMA-BUF fd (Phase 2 GPU 零拷贝)" --> Runner
    SubCtrl <-- "OPENFALCON_IPC_FD (SOCK_SEQPACKET):\nTouch / Back / Rotate / Lifecycle / IME / ChannelRpc" --> Runner
```

### 2.2 与现有 `compat32-uclibc` Sidecar 的复用与演进对照

| 架构维度 | 现有 `compat32-uclibc` 方案 | `compat-flutter-v1` 方案 | 关系说明 |
| :--- | :--- | :--- | :--- |
| **宿主生命周期管理** | `SubEngineHostController` (`fork` + `setpgid` + `waitpid` + `socketpair`) | 同一套 `SubEngineHostController` 泛化 `SubEngineKind` | **直接复用** |
| **动态链接器启动** | `-Wl,--dynamic-linker` 固定写入 `PT_INTERP` 绝对路径 | 宿主显式 `execv("<compatBaseDir>/lib/ld-linux-aarch64.so.1", ["--inhibit-cache", "--library-path", ...])` | **微调增强**：安装路径完全位置无关 |
| **帧传输通道** | `OPENFALCON_SHM_FD` 双缓冲 `ARGB32` memfd + `OfSubMsgType::FramePresented` | Phase 1 直写同一 `OPENFALCON_SHM_FD`；Phase 2 扩展 `SCM_RIGHTS` 传递 GBM DMA-BUF fd | **平滑演进**：Phase 1 零改动宿主渲染器 |
| **宿主合成管线** | 代理 `DomNode("canvas")` 挂载 `cairo_surface_t` 进入 `Gles2Renderer` | 复用同一代理 `DomNode("canvas")`；Phase 2 新增 `EGLImageKHR` 纹理直绑分支 | **直接复用 + 增量扩展** |
| **输入法与手势** | 子进程内置完整 `ImeController`；仅接收 `TouchEvent` / `NavigateBack` | 拦截 `flutter/textinput` 委托宿主 `WlCairoWindow::openIme()`；返回栈两段式握手 | **扩展 `OfSubMsgType`** |
| **存储 / 网络 / 数据库** | 子进程跑 QuickJS + JSAPI + 3 层 VHAL GOT/PLT 钩子 | Dart `dart:io` + 随包 `libsqlite3.so` FFI 原生直连，环境变量注入四大虚拟路径映射 | **大幅简化**：无需 VHAL 劫持 |
| **后台驻留与内存回收** | 常驻后台（单进程仅 ~8–15 MB） | 退后台先发 `LifecycleShow(false)` 停 Ticker；按 `MemAvailable` 水位及时销毁进程归还 50–100 MB | **差异化内存策略** |
| **OTA 分发与安装** | `OtaIndex.addons["compat32-uclibc"]`（`auto_with_runtime: true`） | `OtaIndex.addons["compat-flutter-v1"]`（`auto_with_runtime: false`，Hub 独立开关安装/卸载） | **直接复用 `AddonTrack`** |

---

## 3. 代码仓库组织方案（`POSC-PMC` 多仓协同边界）

为了保持 **`OpenPenOS` 固件编译链与 `OpenFalcon` 核心 C/C++ 仓库的绝对纯净**（严禁把 Flutter SDK、Dart Toolchain 或 20 GB Chromium `depot_tools` 拉入核心构建树），采用 **「三仓协同 + 一个上游预编译 Engine 仓」** 的职责划分：

```mermaid
flowchart LR
    OS["POSC-PMC/OpenPenOS\n(内核 / Rootfs / openpen-aid / 板级脚本)"]
    OF["POSC-PMC/OpenFalcon\n(C++ Runtime + flutter_subengine 源码 + 打包脚本)"]
    ENG["POSC-PMC/flutter-engine-openfalcon\n(独立 CI 仓: 编译并发布锁定版本的 Engine & gen_snapshot)"]
    SDK["POSC-PMC/OpenFalcon-SDK\n(pnpm Monorepo + openfalcon_flutter Dart 包 + falcon CLI)"]
    HUB["POSC-PMC/openfalcon-hub\n(of-agent + 签名 OTA 索引 + Hub 按需下载 UI)"]

    OS -- "git submodule (openfalcon/)" --> OF
    ENG -- "Release Tarball\n(build-compat-flutter.sh 按需拉取缓存)" --> OF
    ENG -- "gen_snapshot 工具链\n(falcon flutter build 按需拉取)" --> SDK
    OF -- "host-flutter-v1 + profiles\n(falcon flutter dev 模拟器底座)" --> SDK
    OF -- "compat-flutter-v1-pack\n(publish-ota.sh 签名打包)" --> HUB
```

### 3.1 仓库一：`POSC-PMC/OpenFalcon`（核心 Runtime + 轻量 `flutter_subengine` 源码）

将 `flutter_subengine` 的 C++ 源码直接放在 `OpenFalcon` 仓库内的核心原因：它与 `src/runtime/main.cpp` **共享同一份 [`include/openfalcon/subengine_ipc.h`](../include/openfalcon/subengine_ipc.h)**，能保证 IPC 结构体布局（`static_assert` 尺寸校验）与消息枚举零漂移；同时 **`flutter_subengine` 编译期零外部 `.so` 依赖**，仅依赖一个 MIT/BSD-3-Clause 许可的单头文件 `flutter_embedder.h`，运行时再通过 `dlopen` 绑定 `libflutter_engine.so` 与设备侧 `libmali.so`/`libgbm.so`。

```text
OpenFalcon/
├── third_party/
│   ├── quickjs/
│   ├── vue2/
│   ├── googlepinyin/
│   └── flutter_embedder/
│       └── flutter_embedder.h           # [新增] 仅 ~80KB 单头文件 (BSD-3-Clause)，锁死 ABI v1 版本
├── include/openfalcon/
│   ├── subengine_ipc.h                  # [扩展] 保持兼容 compat32，新增 IME / ChannelRpc / DMA-BUF 消息
│   └── ...
├── src/
│   ├── runtime/main.cpp                 # [扩展] 泛化 SubEngineKind，支持 FlutterV1 检测与 MemAvailable 回收
│   ├── renderer/wl_gles_renderer.cpp    # [扩展] Phase 2 支持外部 DMA-BUF fd -> EGLImageKHR 纹理直绑
│   └── flutter_subengine/               # [新增] ~1,200 行纯 C++17 独立二进制源码 (不编入 libfalcon.so)
│       ├── main.cpp                     #   事件循环 (poll OPENFALCON_IPC_FD + VSync/Timer)、dlopen 加载器
│       ├── shm_software_renderer.cpp    #   Phase 1: kSoftware 软渲染直写 OPENFALCON_SHM_FD
│       ├── gbm_dmabuf_renderer.cpp      #   Phase 2: GBM BO + EGL surfaceless + SCM_RIGHTS fd 导出
│       ├── channel_bridge.cpp           #   flutter/textinput, flutter/navigation, openfalcon/* 通道路由
│       └── font_bootstrap.cpp           #   挂载宿主传入的固件系统 CJK 字体，消除冗余字体打包
├── tools/
│   ├── build-compat32.sh                # 现有 32 位打包脚本
│   └── build-compat-flutter.sh          # [新增] 下载缓存 Engine + 抽取 Bookworm glibc 闭包 + DT_NEEDED 校验
├── CMakeLists.txt                       # [扩展] 新增 OF_BUILD_FLUTTER_SUBENGINE 开关
└── Makefile                             # [扩展] 新增 compat-flutter-v1-pack / host-flutter-v1-pack 目标
```

### 3.2 仓库二：`POSC-PMC/flutter-engine-openfalcon`（独立的 Engine 编译 CI 仓）

- **定位**：纯粹的 Upstream 编译流水线仓，**不被任何其他仓库作为 submodule 引入**。
- **职责**：
  - 锁定单一 Flutter Engine LTS Tag（例如 Flutter `3.27.x` / Dart `3.6.x` 作为 `v1` 基线），在 CI 中应用轻量裁剪补丁：
    1. 将 ICU 数据 `icudtl.dat` 按词典笔常用语种（简体中文 / 繁体中文 / 英文 / 日韩 / 音标符号等）裁剪，从 ~10.5 MB 压缩至 **~3–4 MB**；
    2. 开启 `--embedder-for-target --no-prebuilt-dart-sdk --runtime-mode=release`（Release stripped `libflutter_engine.so`）；
    3. 基于 **Debian Bookworm `glibc 2.36` sysroot** 交叉编译，保证与 `compat-flutter-v1` 运行库闭包严格对齐。
  - 在 GitHub Releases 发布产物清单与 `engine-abi.json`（含 `flutterVersion`、`dartSnapshotHash`、`sha256`）：
    - `flutter-engine-v1-linux-arm64.tar.xz`（真机 `libflutter_engine.so` + 裁剪 `icudtl.dat`）
    - `flutter-engine-v1-linux-x64.tar.xz`（Host 模拟器 `libflutter_engine.so` + `icudtl.dat`）
    - `gen_snapshot-v1-{linux-x64,linux-arm64,macos-arm64,win-x64}.tar.xz`（供 `OpenFalcon-SDK` 在开发者电脑上产出完全匹配的 `libapp.so`）

### 3.3 仓库三：`POSC-PMC/OpenFalcon-SDK`（应用开发者工具链与 Dart 插件）

复用现有 Monorepo 中的 `BC_VERSION=1` 原厂兜底桩生成器（[`stub-bc-v1.ts`](../../openfalcon-sdk/packages/vite-plugin/src/stub-bc-v1.ts)）、`.amr` 打包逻辑（[`pack-amr.ts`](../../openfalcon-sdk/packages/vite-plugin/src/pack-amr.ts)）以及 `@openfalcon/cli` 的 Host 模拟器启动器：

```text
OpenFalcon-SDK/
├── packages/
│   ├── types/src/index.ts               # [扩展] KnownCapability 增加 "runtime.flutter.v1"；manifest 增加 runtime 字段
│   ├── vite-plugin/src/stub-bc-v1.ts    # [复用] 抽取通用 .amr + BC_VERSION=1 兜底桩打包工具给 CLI 共用
│   └── cli/src/
│       ├── index.ts                     # 现有 falcon 命令入口
│       └── flutter.ts                   # [新增] `falcon flutter {create, doctor, dev, build, install}` 子命令
└── flutter/                             # [新增] Dart / Flutter 侧工作区（不干扰 pnpm TypeScript 构建）
    ├── packages/openfalcon_flutter/     # pub 包：Device / AI(扫描与语音) / Storage(app://,data://) / 240spx 主题
    └── templates/starter_flutter_strip/ # 纯黑 240spx 条形屏 Flutter 示例模板（含 ABI 版本校验配置）
```

### 3.4 仓库四：`POSC-PMC/openfalcon-hub`（Addon 签名发布与设备端按需管理）

复用 [`crates/of-proto/src/ota.rs`](../../openfalcon-hub/crates/of-proto/src/ota.rs) 中已设计的 `OtaIndex.addons` 体系与 [`scripts/publish-ota.sh`](../../openfalcon-hub/scripts/publish-ota.sh) 的 `pack_addon` 流程：
- 在 `OtaIndex.addons` 中注册 `"compat-flutter-v1"`：
  - `host_arch: "aarch64"`
  - `target_abi: "aarch64-flutter-v1"`
  - `install_rel_dir: "compat-flutter-v1"`
  - `auto_with_runtime: false`（与 `compat32-uclibc` 区分：**不随核心 OTA 强制下发**，由用户在 Hub「扩展引擎」页按需安装/卸载）。
- `crates/of-agent` 将现有的 `compat32` 检测/安装/清理逻辑泛化为通用 `AddonTrack` 调度器，支持同时汇报 `compat32-uclibc` 与 `compat-flutter-v1` 的本地版本与磁盘占用，并允许在低配机型（`arch != "aarch64"` 或低内存机型）隐藏安装入口。

---

## 4. 编译系统与自包含 Sidecar 打包设计

### 4.1 CMake 增量配置（`OpenFalcon/CMakeLists.txt`）

保持主目标（`miniapp` / `libfalcon.so`）编译条件完全不变，仅新增一个默认关闭的独立开关：

```cmake
option(OF_BUILD_FLUTTER_SUBENGINE "Build standalone flutter_subengine Sidecar binary" OFF)
```

当 `OF_BUILD_FLUTTER_SUBENGINE=ON` 时，仅编译极轻量的 `flutter_subengine` 可执行文件：
- **头文件**：`include/`、`third_party/flutter_embedder/`
- **源文件**：`src/flutter_subengine/*.cpp`（以及可选的 `OF_COMPAT_SRCS`）
- **链接库**：`PRIVATE dl pthread m`（**不链接** `libflutter_engine.so`、`libcairo`、`libwayland`、`libGLESv2` 或 `libmali`——所有图形与引擎符号全部在启动时通过 `dlopen` + 函数指针表解析，彻底消除交叉编译期的 Sysroot 图形库依赖与 glibc 符号版本污染）。

### 4.2 Makefile 目标矩阵（与 `compat32-uclibc` 完全对称）

```makefile
FLUTTER_V1_BUILD_DIR ?= build/compat-flutter-v1
FLUTTER_V1_PACK_DIR  ?= build/compat-flutter-v1-pack
HOST_FLUTTER_V1_BUILD_DIR ?= build/host-flutter-v1
HOST_FLUTTER_V1_PACK_DIR  ?= build/host-flutter-v1-pack

.PHONY: compat-flutter-v1-deps compat-flutter-v1 compat-flutter-v1-pack \
        host-flutter-v1-pack addons-all

compat-flutter-v1-deps:
	@./tools/build-compat-flutter.sh deps --arch aarch64

compat-flutter-v1: compat-flutter-v1-deps
	@cmake -S . -B $(FLUTTER_V1_BUILD_DIR) $(CMAKE_GEN) \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
		-DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER \
		-DOF_SYSROOT=$(abspath ../build/bookworm-sysroot) \
		-DOF_BUILD_FLUTTER_SUBENGINE=ON \
		-DOF_CUSTOM_RPATH=/userdisk/openfalcon/compat-flutter-v1/lib
	@cmake --build $(FLUTTER_V1_BUILD_DIR) --target flutter_subengine --parallel

compat-flutter-v1-pack: compat-flutter-v1
	@FLUTTER_V1_BUILD_DIR=$(abspath $(FLUTTER_V1_BUILD_DIR)) \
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

addons-all: compat32-uclibc-pack compat-flutter-v1-pack
```

> [!TIP]
> 注意 `make stock-all` 仍保持核心固件与 `compat32-uclibc-pack` 的快速构建；只有需要发布 Flutter 扩展时才调用 `make compat-flutter-v1-pack` 或 `make addons-all`，常规开发者日常编译核心 OpenFalcon 耗时零增加。

### 4.3 `tools/build-compat-flutter.sh` 打包目录结构与体积预算

仿照 [`tools/build-compat32.sh`](../tools/build-compat32.sh) 的三步流水线（`deps` -> `package` -> `verify_pack_closure`），从 `POSC-PMC/flutter-engine-openfalcon` 下载缓存预编译包，并从 Debian Bookworm arm64 sysroot 抽取最小运行库闭包：

```text
compat-flutter-v1-pack/                     # 解压后总体积 ~33 MB (tar.gz 下载包 ~13–15 MB)
├── engine-abi.json                         # ABI 元数据: {"abi":"flutter-v1","dartSnapshotHash":"...","flutter":"3.27.x"}
├── bin/
│   └── flutter_subengine                   # ~150 KB (stripped C++17 Embedder)
├── lib/
│   ├── ld-linux-aarch64.so.1 -> ld-2.36.so # Bookworm glibc 2.36 动态链接器 (~160 KB)
│   ├── ld-2.36.so
│   ├── libc.so.6                           # glibc 2.36 核心库 (~1.6 MB)
│   ├── libm.so.6                           # (~550 KB)
│   ├── libpthread.so.0 / libdl.so.2 / librt.so.1
│   ├── libgcc_s.so.1                       # (~100 KB)
│   ├── libstdc++.so.6 -> libstdc++.so.6.0.30 # (~2.1 MB)
│   ├── libz.so.1                           # (~110 KB)
│   ├── libsqlite3.so.0                     # 供 Dart FFI 直接访问 SQLite FTS5 (~1.3 MB)
│   └── libflutter_engine.so                # stripped Release ARM64 Engine (~23–26 MB)
└── share/
    └── icudtl.dat                          # zh/en/音标裁剪版 ICU 数据 (~3.5 MB)
```

#### 关键改进：位置无关的动态链接器启动方式
`compat32-uclibc` 目前在编译时通过 `-DOF_DYNAMIC_LINKER=/userdisk/openfalcon/...` 将绝对路径写入 ELF `PT_INTERP`；若实际部署在 `/userdata/openfalcon/...` 或开发测试目录会受限。在 `compat-flutter-v1` 中：
1. `flutter_subengine` 保持标准 `PT_INTERP`（方便开发机直接运行测试）。
2. 宿主 `SubEngineHostController` 在 `fork()` 后的子进程中，若检测到包内存在 `<compatBaseDir>/lib/ld-linux-aarch64.so.1`，直接以**显式动态链接器引导**方式启动：
   ```text
   execv("<compatBaseDir>/lib/ld-linux-aarch64.so.1",
         ["ld-linux-aarch64.so.1",
          "--inhibit-cache",
          "--library-path", "<compatBaseDir>/lib",
          "<compatBaseDir>/bin/flutter_subengine", ...])
   ```
3. `--inhibit-cache` 禁止读取系统 `/etc/ld.so.cache`，强制所有 `DT_NEEDED` 从私有 `lib/` 解析；仅在 `dlopen` 设备原生硬件驱动（如 `/usr/lib/libmali.so.1`）时由 `flutter_subengine` 按绝对路径加载。从而实现 **Sidecar 安装目录 100% 位置无关**。
4. `build-compat-flutter.sh` 复用 `verify_pack_closure` 脚本遍历 `bin/` 与 `lib/` 下所有 ELF 的 `readelf -d`，确保除预期由设备提供的可选 GPU 驱动（按需 `dlopen` 加载）外，**静态 `DT_NEEDED` 100% 闭合于 `lib/` 目录内**。

---

## 5. 双阶渲染管线与条形屏视口适配

### 5.1 Phase 1：`OPENFALCON_SHM_FD` 软渲染基线（MVP 快速闭环）

Phase 1 完全复用现有 [`include/openfalcon/subengine_ipc.h`](../include/openfalcon/subengine_ipc.h) 与 `SubEngineHostController`，**宿主渲染层零代码修改**即可在 Host 模拟器、X7 Pro、P5、X3S 全线点亮：
- `flutter_subengine` 配置 `FlutterRendererConfig.type = kSoftware`。
- `surface_present_callback(void *user_data, const void *allocation, size_t row_bytes, size_t height)` 收到 Flutter 渲染出的 `BGRA8888` 缓冲。
- **零像素格式转换**：在小端 `aarch64` / `x86_64` 架构上，Flutter 软渲染输出的 `BGRA8888` 与宿主 `CAIRO_FORMAT_ARGB32` 内存字节序完全同为 `[B, G, R, A]`。加之词典笔条形屏总像素极低（`960×266` 仅 **1.02 MB/帧**），直接按行拷贝写入 `mUiShmMap + uiOffset[nextSlot]` 并原子更新 `uiReadySlot` / `uiFrameSeq` 后发送 `OfSubMsgType::FramePresented` 即可。

### 5.2 Phase 2：Mali-G52 GBM + `SCM_RIGHTS` DMA-BUF 零拷贝 GPU 快车道

经实测检查，P5 固件 `libmali.so.1.9.0` 与 X7 Pro `gpu-runtime` 的 `libmali.so.1` / `libgbm.so.1` 均完整导出 `gbm_create_device`、`gbm_bo_create`、`gbm_bo_get_fd` 并支持 `EGL_KHR_surfaceless_context`、`EGL_EXT_image_dma_buf_import` 与 `EGL_KHR_gl_texture_2D_image`。同时由于 `glibc` / `libstdc++` 的符号版本向下兼容特性，运行在 `glibc 2.36` 闭包中的子进程可直接 `dlopen` 设备的 `libmali.so`（不链接系统旧 C 库）。

```mermaid
sequenceDiagram
    participant Host as "64-bit OpenFalcon 宿主 (Gles2Renderer)"
    participant IPC as "OPENFALCON_IPC_FD (SOCK_SEQPACKET)"
    participant Sub as "flutter_subengine (Mali EGL + GBM)"

    Note over Sub: 启动探测 /dev/dri/renderD128 (或 card0) + dlopen 设备 libmali.so
    Sub->>Sub: gbm_bo_create x2 (ARGB8888/XRGB8888, logicalW x logicalH)
    Sub->>Sub: gbm_bo_get_fd(bo[0..1]) + EGLImageKHR 绑定至 2 个 GL_TEXTURE_2D + FBO
    Sub->>IPC: sendmsg(SCM_RIGHTS, fds=[dmabuf_0, dmabuf_1], DmabufPlanesReady)
    IPC->>Host: recvmsg 提取 2 个 fd -> eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT) -> GL_TEXTURE_2D

    loop 60fps VSync 帧循环
        Host->>IPC: FrameAck (或 TouchEvent)
        Sub->>Sub: Flutter Skia GLES 直接渲染进 FBO[nextSlot] + eglFenceSync 同步
        Sub->>IPC: FramePresented(slot=nextSlot, kind=Dmabuf)
        Host->>Host: 1 次 DrawCall 绘制对应 DMA-BUF 纹理 + 叠加顶栏/IME/180度翻转
    end
```

- **自动降级保障**：当运行在无 GBM 的桌面 Host、需要 `captureViewportPng` 离线抓取纯软件像素缓冲、或某台设备的 Mali DDK 无法创建 `renderD128` GBM 设备时，`flutter_subengine` 自动回退至 Phase 1 SHM 通道，上层应用完全无感知。

### 5.3 `240spx` 条形屏逻辑坐标系原生映射

为了让 Flutter 开发者与 OpenFalcon TS/Vue 开发者遵循同一套 `240spx` 条形屏设计规范，在 `flutter_subengine` 向引擎发送 `FlutterWindowMetricsEvent` 时，直接按如下公式设定 `pixel_ratio`（其中 `designHeight` 默认为 `240.0`，可从 `manifest.json` 的 `openfalcon.designHeight` 读取）：

```text
physical_width  = logicalW
physical_height = logicalH
pixel_ratio     = logicalH / designHeight
```

各高配机型映射效果如下（**Flutter 内的 `1.0` 逻辑像素 dp 即严格等于 `1 spx`**）：

| 代表机型 | 宿主逻辑视口 (`logicalW × logicalH`) | `pixel_ratio` (`designHeight=240`) | Flutter `MediaQuery.size` (`w × h`) | 物理屏裁切与 180° 翻转 |
| :--- | :--- | :--- | :--- | :--- |
| **Youdao X3S** | `800 × 254` (`yOffset=113`) | `1.0583` | `755.9 × 240.0` | 由宿主 `WlCairoWindow` 透明承担 |
| **Youdao P5** | `960 × 266` (`yOffset=107`) | `1.1083` | `866.2 × 240.0` | 由宿主 `WlCairoWindow` 透明承担 |
| **Youdao X7 Pro** | `936 × 280` (`yOffset=0`) | `1.1667` | `802.3 × 240.0` | 由宿主 `WlCairoWindow` 透明承担 |

**收益**：Flutter 开发者直接以固定 `240.0` 高度编写 `Scaffold`、导航栏和卡片，纵向在全系高配词典笔上**永不裁切溢出**，横向宽度自适应消化，与 `@openfalcon/ui` 的 `240spx` 规范保持完全一致。

---

## 6. SubEngine IPC 协议 v2 扩展与系统能力桥接

在完全兼容现有 [`include/openfalcon/subengine_ipc.h`](../include/openfalcon/subengine_ipc.h)（`OfSubEngineShmHeader` 64 字节、`OfSubEngineMsg` 2048 字节）的基础上，扩充以下消息与通道能力：

### 6.1 `OfSubMsgType` 增量消息枚举

| 消息方向 | 枚举名 | 关键载荷字段 | 语义说明 |
| :--- | :--- | :--- | :--- |
| Child -> Host | `DmabufPlanesReady = 4` | `param0` (格式 FourCC)、`param1` (stride) + `SCM_RIGHTS` 2×fd | Phase 2 传递双缓冲 GBM DMA-BUF 文件描述符 |
| Child -> Host | `ImeOpenRequest = 5` | `param0` (maxLen/inputType)、`text` (JSON: `initialText`, `placeholder`) | 拦截 `flutter/textinput` 唤起宿主纯黑系统输入法 |
| Child -> Host | `ImeCloseRequest = 6` | — | 失焦或页面关闭时收起宿主输入法 |
| Child -> Host | `ChannelRpcReq = 7` | `param0` (reqId)、`param1` (shmPayloadBytes)、`text` (JSON) | Flutter 请求宿主执行硬件/AI 操作（背光、音量、保持常亮等） |
| Host -> Child | `FrameAck = 105` | `param0` (frameSeq)、`timestampMs` (vsyncTimeNs/1e6) | 宿主呈现完上一帧后回执，用于 `FlutterEngineOnVsync` 节流 |
| Host -> Child | `ImeResult = 106` | `param0` (confirmed: 0/1)、`text` (UTF-8 结果文本) | 宿主 IME（拼音/扫描/语音）确认或取消后回填 Flutter 输入框 |
| Host -> Child | `ChannelRpcResp = 107` | `param0` (reqId)、`param1` (shmPayloadBytes)、`text` (JSON) | 宿主 RPC 响应回传给 Dart `Completer` |
| Host -> Child | `AidEvent = 108` | `param0` (evKind)、`param1` (shmPayloadBytes)、`text` (JSON) | 实时转发 `openpen-aid` 笔尖扫描（含原图切片路径）、语音波形、实体按键事件 |

> [!NOTE]
> **大载荷通道扩展**：当 `ChannelRpc` 或 `AidEvent` 的 JSON 载荷超过 `OfSubEngineMsg::text[1936]` 上限时，直接复用共享 memfd 尾部的 64 KB 环形扩展槽（由 `OfSubEngineShmHeader` 扩展字段或独立 `OPENFALCON_RPC_FD` 映射），避免拆包重组复杂度。

### 6.2 关键交互协议细节

1. **多点触控与返回栈两段式握手**：
   - 复用 `TouchEvent` 中原本未使用的 `param1` 传递 `pointerSlot`（0..9），映射到 `FlutterPointerEvent.device`，原生支持双指缩放与多键并发触控。
   - 宿主边缘左滑或物理返回键发送 `NavigateBack` -> `flutter_subengine` 触发 `flutter/navigation` 的 `popRoute` 回调 -> 若 Dart `Navigator` 返回 `handled = true`，则留在应用内部完成页面返回；若返回 `false`（已位于根路由），`flutter_subengine` 主动回发 `NavRequest(appId="", forceClose=true)` 通知宿主切回桌面。
2. **零代码继承扫描与语音输入法**：
   - `channel_bridge.cpp` 接管 Flutter 内置的 `flutter/textinput` 文本输入通道（`TextInput.setClient` / `TextInput.show` / `TextInput.hide`）。
   - 当任何 Flutter `TextField` 获焦弹出键盘时，发 `ImeOpenRequest` 唤起宿主 `WlCairoWindow::openIme()`；用户在词典笔上无论是点拼音键盘、直接按压笔尖扫描词句、还是点击语音麦克风转写，最终文本统一经 `ImeResult` 写回 Flutter `TextEditingValue`，**所有 Flutter 应用零成本获得词典笔级输入体验**。
3. **虚拟路径与系统字体直通环境变量**：
   - 宿主 `SubEngineHostController::start()` 启动子进程时注入：
     - `OPENFALCON_DIR_APP`（`app://` 只读包根路径）
     - `OPENFALCON_DIR_DATA`（`data://` 对应当前固件的持久化数据目录）
     - `OPENFALCON_DIR_TMP`（`tmp://` 临时目录）
     - `OPENFALCON_DIR_SHARED`（`shared://` 公共词库/媒体目录，受 `manifest.json` 权限控制）
     - `OPENFALCON_DEFAULT_FONT_PATH`（由宿主 [`font_manager.cpp`](../src/renderer/font_manager.cpp) 解析出的系统内置中文字体绝对路径，如 `HarmonyOS Sans SC` / `Noto Sans SC`）
   - `dart:io` 文件、HTTPS 网络请求与随包 `libsqlite3.so` FFI 均在子进程内原生直连运行（无需像 `compat32` 那样经过 JSAPI 代理和 VHAL 拦截）；`font_bootstrap.cpp` 将系统字体注册为引擎默认 CJK 回退字体，使单个 Flutter `.amr` 包省去 10–15 MB 字体冗余。

---

## 7. 进程生命周期、内存水位控制与稳定性隔离

`compat32` 子进程平均仅占用 **8–15 MB RSS**，因此 [`src/runtime/main.cpp`](../src/runtime/main.cpp) 的 `suspendCurrentSession()` 允许其常驻后台；而 Flutter Sidecar 单实例空载即占 **45–80 MB RSS**，复杂图文应用可达 **100–160 MB**，因此必须实施针对性的 **`SubEngineMemoryPolicy`**：

1. **后台即时冻结与状态保存**：用户切回桌面或下拉切换其他应用时，宿主立即发送 `LifecycleShow(false)`。`flutter_subengine` 向引擎发送 `AppLifecycleState.paused`，停止所有 VSync/动画 Ticker 并将 GPU 纹理缓存通知缩减，同时通知 Dart 层把页面草稿持久化到 `data://`。
2. **基于 `/proc/meminfo` `MemAvailable` 的动态驱逐**：
   - 启动任何新应用或从后台挂起 Flutter 会话时，宿主检测 `/proc/meminfo` 的 `MemAvailable` 以及当前机型内存档位：
     - **512 MB 机型（如 X3S 低配版）**或 `MemAvailable < 220 MB`：切后台或开启下一个重型应用时，直接对后台 Flutter 子进程调用 `shutdown()`，**由内核立即 100% 回收全部匿名页与图形缓冲**；
     - **1 GB+ 机型且内存充裕（`MemAvailable >= 220 MB`）**：允许最多保留 **1 个** 冻结态 Flutter 子进程热驻留，实现秒切回原页面；一旦出现第二个 Flutter 应用或收到系统低内存预警，立即淘汰旧实例。
3. **进程级故障隔离**：子进程处于独立进程组 `setpgid(0, 0)`，若第三方 Flutter 应用因 Dart FFI 越界或 Skia/GPU 异常崩溃，宿主通过 `waitpid(WNOHANG)` / `POLLHUP` 感知后立即清理 `mSlotSurfaces` 与 DMA-BUF fd、弹出 Toast 提示并安全退回桌面，**OpenFalcon 主进程、桌面与常驻顶栏绝不连带崩溃**。

---

## 8. `.amr` v2 应用包结构与 `falcon flutter` 开发工作流

### 8.1 `.amr` 包格式规范

100% 沿用现有 `.amr`（ZIP）结构与双入口物理隔离兜底协议，单个典型业务 Flutter `.amr` 包体积仅 **2–4 MB**：

```text
org.openpen.ai_reader.amr (ZIP)
├── manifest.json                  # 声明 openfalcon.runtime = "flutter-v1"
├── app.js.bin                     # [SDK 自动注入 ~1.5KB] BC_VERSION=1 原厂固件兜底桩
├── index.js.bin                   # [SDK 自动注入] 纯黑告警卡：「请先安装 OpenFalcon」+ 返回桌面
└── of_flutter/
    ├── abi.json                   # {"abi":"flutter-v1","dartSnapshotHash":"<32-hex>","engine":"3.27.x"}
    ├── libapp.so                  # ARM64 Dart AOT 产物 (~1.8–3.5 MB)
    └── flutter_assets/            # 图片、Lottie、词库索引、AssetManifest 等纯业务资源
```

`manifest.json` 关键字段示例：

```json
{
  "appName": "AI 精读助手",
  "appid": "org.openpen.ai_reader",
  "version": "1.0.0",
  "icon": "assets/icon.png",
  "openfalcon": {
    "runtime": "flutter-v1",
    "entry": "of_flutter/",
    "minApiLevel": 2,
    "designHeight": 240,
    "permissions": ["ai.ocr", "storage.shared"],
    "requires": ["runtime.flutter.v1", "gpu.gles2"]
  }
}
```

### 8.2 启动检测与引导分流流程

```mermaid
flowchart LR
    Tap["用户在桌面点击应用图标"] --> Stock{"当前引擎环境?"}
    Stock -- "原厂旧版 libfalcon.so" --> Stub["加载根目录 app.js.bin\n提示 '请先安装 OpenFalcon'"]
    Stock -- "OpenFalcon Runtime" --> CheckHost{"是否为 64 位高配机型?"}
    CheckHost -- "否 (R3 / X5 / X6P 等)" --> GuardArch["宿主渲染 Guard Page:\n'当前机型硬件不支持此应用'"]
    CheckHost -- "是 (X7P / P5 / X3S)" --> CheckAddon{"本地已安装\ncompat-flutter-v1?"}
    CheckAddon -- "否" --> GuardAddon["宿主渲染 Guard Page:\n'此应用依赖 Flutter 扩展引擎 v1\n(请在 OpenFalcon Hub 更新页安装)'"]
    CheckAddon -- "是" --> CheckHash{"校验 of_flutter/abi.json\n与 engine-abi.json 一致?"}
    CheckHash -- "不匹配" --> GuardAbi["宿主渲染 Guard Page:\n'应用与当前 Flutter 引擎版本不匹配'"]
    CheckHash -- "通过" --> Launch["SubEngineHostController 启动\nld-linux-aarch64.so.1 -> flutter_subengine"]
```

### 8.3 `falcon flutter` 开发者工作流（`OpenFalcon-SDK`）

1. **`falcon flutter create my_app`**：基于 `starter_flutter_strip` 初始化项目，写入锁定的 Flutter LTS 版本配置（`.fvmrc`）与 `openfalcon_flutter` 依赖。
2. **`falcon flutter dev --profile x7pro`**：拉起桌面 `OpenFalcon Host` 模拟器 + `host-flutter-v1` Sidecar（JIT 模式运行以支持标准 Flutter Hot Reload），同时保留宿主模拟器快捷键切换 `x3s` (`800×254`) / `p5` (`960×266`) / `x7pro` (`936×280`) 视口与 `180°` 左右手翻转测试。
3. **`falcon flutter build`**：按 `engine-abi.json` 自动校验本地或缓存的 `gen_snapshot` 版本，编译 ARM64 Release `libapp.so`，写入 `of_flutter/abi.json`，注入 `BC_VERSION=1` 原厂兜底桩，最终输出通用 `.amr` 包。

---

## 9. 分阶段实施路线图（Milestones）

1. **Milestone 1：最小闭环验证（1–2 周，Phase 1 SHM 基线）**
   - 在 `OpenFalcon` 引入 `third_party/flutter_embedder/flutter_embedder.h`、最小化 `src/flutter_subengine/`（仅 `kSoftware` 写 `OPENFALCON_SHM_FD` + 触控/返回通道）与 `tools/build-compat-flutter.sh`。
   - 泛化 [`src/runtime/main.cpp`](../src/runtime/main.cpp) 的 `SubEngineCandidate` 支持 `FlutterV1`，并用显式 `ld-linux-aarch64.so.1` 方式拉起子进程。
   - **验收指标**：在 `Host`、**X7 Pro**（`glibc 2.36`）与 **P5 原厂**（`glibc 2.29`）三端跑通首帧启动、动画帧率、`240spx` 视口映射、180° 翻转与边缘返回，实测首帧冷启耗时与空载/带列表页面 RSS 峰值。
2. **Milestone 2：词典笔原生交互融合与内存治理**
   - 扩展 `OfSubMsgType` 打通系统 IME 委托（实现 Flutter `TextField` 直接笔尖扫描/语音上屏）、系统 CJK 字体共享、`ChannelRpc`（`openfalcon/ai`、`openfalcon/device`）以及 `MemAvailable` 后台动态回收策略。
   - 在 `OpenFalcon-SDK` 发布 `openfalcon_flutter` 初版 Dart 包与 `falcon flutter` CLI 工作流。
3. **Milestone 3：Mali DMA-BUF 零拷贝与 Hub 按需 OTA 上线**
   - 在 `flutter_subengine` 落地 GBM BO + `SCM_RIGHTS` DMA-BUF 导出，在 [`src/renderer/wl_gles_renderer.cpp`](../src/renderer/wl_gles_renderer.cpp) 增加 `EGLImageKHR` 纹理直绑（保留截图/异常自动回退 SHM 兜底）。
   - 建立 `POSC-PMC/flutter-engine-openfalcon` CI 仓库产出裁剪 ICU 的稳定版引擎，在 `OpenFalcon-Hub` 上线 `compat-flutter-v1` 按需安装与卸载管理。

# OpenFalcon StockSidecar 逆向与跨机型适配指南

本文档沉淀使用 **IDA Pro 9.3** 与在线/本地取证对有道词典笔原厂 `libfalcon.so` / `miniapp` 引擎进行逆向分析的标准工作流、关键数据结构、Wayland / FB / DRM 显示后端契约以及远程防休眠调试方法，供后续适配新机型与维护 `libof_stock_sidecar.so` 复用。

---

## 一、IDA Pro 9.3 无头反编译工作流

本机 IDA Pro 9.3 位于 `/home/xiaoheng/ida-pro-9.3/`，分析产物 `.i64` 统一缓存至 `build/ida-cache/`（避免每次重跑 30 秒完整自动分析）：

1. **提取目标笔端 `libfalcon.so` 与关联二进制**：
   - 可复用 `of-ctl pull-sysroot <配对码|SA-ID> ../build/<model>-stock-cache` 自动拉取 `recon.json` 与 `/usr/lib/libfalcon.so`、`ld-linux-aarch64.so.1` 等共享库。
2. **命令行无头批处理 + Hex-Rays 批量反编译**：
   ```bash
   TVHEADLESS=1 /home/xiaoheng/ida-pro-9.3/idat -A \
     -L/tmp/ida_analysis.log \
     -S"/path/to/export_decompile.py" \
     -o"/home/xiaoheng/Documents/youdao/OpenPenOS/build/ida-cache/<model>_libfalcon.i64" \
     "/home/xiaoheng/Documents/youdao/OpenPenOS/build/<model>-stock-cache/syslibs/libfalcon.so"
   ```
3. **IDAPython 关键要点**：
   - 脚本开头先调用 `ida_auto.auto_wait()` 与 `ida_hexrays.init_hexrays_plugin()`，结尾调用 `idc.qexit(0)`，否则 `idat` 不会退出。
   - 若 `.i64` 已生成，后续可直接把 `.i64` 传给 `idat -A -S"..." <.i64>` 做增量查询，耗时从 ~30s 降至 ~2s。
   - 已有常用 `.i64` 缓存：
     - `build/ida-cache/x6p_rk3562_libfalcon.i64`（RK3562 X6 Pro，`aarch64` glibc 2.36，`WLNativeWindow` + `xdg_wm_base`）
     - `build/ida-cache/x7p_y02_1_libfalcon.i64`（RK3562 X7 Pro，`aarch64` glibc 2.36，`DRMNativeWindow`）
     - `build/ida-cache/x7_orange_libfalcon.i64`（RK3562 X7，`orange_platform`，`aarch64` glibc 2.36，`DRMNativeWindow` + `hyn_ts` `tp_xoffset=113`）

---

## 二、原厂显示后端分类与关键二进制特征

`libof_stock_sidecar.so` 启动时在 `detectStockDisplayMode()`（`src/stock_sidecar/stock_sidecar_preload.cpp`）中扫描 `/usr/lib/libfalcon.so` 导出的 C++ RTTI/符号自动路由：

| 机型 / SoC | 典型代号 (`platformId`) | `libfalcon.so` 窗口类特征符号 | Sidecar 后端模式 | Wayland Shell / 底层协议 |
| :--- | :--- | :--- | :--- | :--- |
| P5 / X3 / X3S (RK3566 / RK3326) | `almond_platform`, `cherry3566_platform`, `cherry3326_platform` | `_ZN7greenui14WLNativeWindow` | `SidecarDisplayMode::Wayland` | `wl_shell` |
| **X6 Pro (RK3562)** / P6 (RK3562) | `melon_pro_platform`, `olive_platform` | `_ZN7greenui14WLNativeWindow` | `SidecarDisplayMode::Wayland` | **`xdg_wm_base` + `xdg_surface` + `xdg_toplevel`** |
| X7 Pro / X7 (RK3562 DRM 直出) | `popcorn_platform`, `y02_1_platform`, `orange_platform` | `_ZN7greenui15DRMNativeWindow` | `SidecarDisplayMode::DrmEvdev` | libdrm 虚拟句柄 + evdev 注入 |
| R3 / X5 / **X6 Pro (CV1826)** | `y11_platform`, `coco_platform`, `melon_platform` | `_ZN7greenui14FBNativeWindow` | `SidecarDisplayMode::FbdevEvdev` | `/dev/fb0` memfd 拦截 + evdev 注入 |

> **关键坑点**：同样是带 `_ZN7greenui14WLNativeWindow` 的固件，老款 Wayland（P5/X3S/X3）绑定 **`wl_shell`**，而 RK3562 Buildroot 2021.11（X6 Pro RK3562 / P6）完全移除了 `wl_shell`，只绑定 **`xdg_wm_base`**。若 Sidecar 未在 `wl_global_create` 注册 `xdg_wm_base_interface`，`NativeWindow::create()` 内 `*(uint64_t*)(win + 168)` 为 `NULL`，在调用 `wl_proxy_marshal_constructor(NULL, 2, &xdg_surface_interface, ...)` 时立即空指针崩溃，表现就是 Sidecar 循环重拉或原厂桌面卡死。

---

## 三、X6P RK3562 `greenui::WLNativeWindow` 逆向细节

来自 `build/ida-cache/x6p_rk3562_libfalcon.i64`（`greenui::NativeWindow::create @ 0x28f660` 及关联虚函数/监听器）：

### 1. 对象内存布局 (`sizeof(WLNativeWindow) == 0x150`, 336 字节)
- `+0x08 / +0x0c` (`+8 / +12`)：`logicalWidth` / `logicalHeight`（由 `WLNativeWindow::setSize` 写入，X6P 为 `960 x 266`）
- `+0x38` (`+56`)：`greenui::Choreographer*`
- `+0x80` (`+128`)：`struct wl_display*`（`jquick_get_wayland_display()` 返回此字段）
- `+0x88` (`+136`)：`struct wl_registry*`
- `+0x90` (`+144`)：`struct wl_compositor*`
- `+0x98` (`+152`)：`struct wl_shm*`
- `+0xa0` (`+160`)：`struct wl_surface*`（`jquick_get_wayland_main_surface()` 返回此字段，供 GStreamer `waylandsink` 获取父 surface）
- `+0xa8` (`+168`)：`struct xdg_wm_base*`
- `+0xb0` (`+176`)：`struct xdg_surface*`
- `+0xb8` (`+184`)：`struct xdg_toplevel*`
- `+0xc0` (`+192`)：`struct wl_seat*`
- `+0xc8` (`+200`)：`struct wl_touch*`
- `+0xd0` (`+208`)、`+0xe8` (`+232`)：双缓冲 `wl_shm` 槽位（各 24 字节：`[+0] wl_buffer*`, `[+8] void* mmapPtr`, `[+16] bool busy`）
- `+0x108 / +0x10c` (`+264 / +268`)：`surfaceWidth` / `surfaceHeight`（由 `xdg_toplevel.configure` 回调 `setSurfaceSize` 写入，`960 x 480`）
- `+0x110 / +0x114` (`+272 / +276`)：`posX` / `posY`（由 `/etc/miniapp/resources/cfg.json` 的 `xoffset=0, yoffset=107` 设置）
- `+0x148` (`+328`)：`seatVersion`（决定释放 `wl_touch` 时调 `destroy` 还是 `wl_touch_release`）

### 2. 启动握手与致命断言
1. `wl_display_connect(nullptr)` 连接到环境变量 `WAYLAND_DISPLAY`（Sidecar 设为 `/tmp/of-stock-wl-<pid>`）。
2. 发送 `wl_display.get_registry` + `wl_display_dispatch` + `wl_display_roundtrip`；`handle_global (0x28eea8)` 按字符串匹配：
   - `"wl_compositor"` (ver 1)
   - `"xdg_wm_base"` (ver 1)
   - `"wl_shm"` (ver 1，期待 `WL_SHM_FORMAT_ARGB8888 = 0`)
   - `"wl_seat"` (按 `wl_global` 广播版本绑定；`seat_handle_capabilities (0x28f00c)` 在 `caps & WL_SEAT_CAPABILITY_TOUCH` 时创建 `wl_touch`)
3. 依次调用 `xdg_wm_base_get_xdg_surface` -> `xdg_surface_get_toplevel` -> `xdg_toplevel_set_maximized`（opcode 9），紧接着直接执行 **`wl_display_dispatch` + `wl_display_roundtrip`**（注意：此处**未先做空 `wl_surface.commit`**，而是依赖服务端在 `get_toplevel` / `set_maximized` 时立刻下发 `xdg_toplevel.configure(960, 480, states)` + `xdg_surface.configure(serial)`）。
4. `roundtrip` 返回后立即读取 `cfg.json` 中的 `screen.{width, height, xoffset, yoffset}` 并校检：
   ```cpp
   assert((uint32_t)(xoffset + logicalW) <= surfaceW && (uint32_t)(yoffset + logicalH) <= surfaceH);
   ```
   若服务端没有在 `roundtrip` 内发回有效 `(surfaceW, surfaceH)`，此处直接打印 `Failed to create NativeWindow, size mismatch` 并 `abort()`。

### 3. 绘制与触控坐标系契约
- **绘制（`syncDraw @ 0x2903dc`）**：先调用 `SkCanvas::translate(posX, posY)`（`0, 107`）与 `clipRect(0, 0, 960, 266)`，再渲染进 `960x480` 的 `ARGB8888` SHM 缓冲并提交 `wl_surface`。Sidecar 服务端 `surfaceCommit()` 以 `(srcX=g_xOffset, srcY=g_yOffset)` 裁剪出 `960x266` 有效条带写入 Host 共享帧缓冲。
- **触控（`inputTouchEvent @ 0x28fc04`）**：收到 Wayland `wl_touch` 坐标后执行 `MotionEvent::offsetLocation(-posX, -posY)`（`-0, -107`）。因此 Sidecar 的 `emitTouchEventToWayland(phase, lx, ly, ts)` 需发送 `(lx + g_xOffset, ly + g_yOffset)`，两端坐标正好互逆抵消。
- **`xdg_toplevel.close` (`sub_28EA3C`)**：若服务端发送了 `xdg_toplevel.close`，客户端直接 `pthread_kill(self, 9)` 自杀，Sidecar 内切勿误发该事件。

---

## 三（附）、X7 (`orange_platform`) `greenui::DRMNativeWindow` 逆向细节

来自 `build/ida-cache/x7_orange_libfalcon.i64`（`greenui::NativeWindow::create @ 0x2c9da0`、`greenui::winInputLoop @ 0x2cbeb0`、`greenui::DRMNativeWindow::drmPushBuffer @ 0x2c7930`）：
- **显示物理与逻辑条带几何**：物理 DRM 面板为 `480x960`，`/etc/miniapp/resources/cfg.json` 配置逻辑视口 `960x266`、`xoffset=0, yoffset=107, direction=270`；`DRMNativeWindow::software_rotate` 将 `960x266` 旋转并写入 `480x960` FB 的对应条带偏移区，再通过 `drmModeSetPlane(0, 0, 480, 960)` 提交扫描输出。
- **触控坐标契约**：触摸芯片 `/dev/input/by-path/hyn_ts` 上报原始 `ABS_MT_POSITION_X` `[0..480]`、`ABS_MT_POSITION_Y` `[0..960]`（`tp_direction=270, tp_xoffset=113, tp_yoffset=0`）。`winInputLoop` 读取 `EV_ABS` 后先执行 `(rawX - _tp_xoffset)` 与 `(rawY - _tp_yoffset)`，再在 `tp_direction == 270` 分支下映射为 `x_logical = logicalW - (rawY - tp_yoffset) - 1`、`y_logical = rawX - tp_xoffset`。因此 `libof_stock_sidecar.so` 在 `SidecarDisplayMode::DrmEvdev` 下通过环境变量 `OPENFALCON_STOCK_TP_XOFFSET=113`、`OPENFALCON_STOCK_YOFFSET=107` 与 `480x960` 虚拟 DRM 缓冲即可与原厂引擎完全对齐。

---

## 四、其他 Sidecar Hook 校验要点

适配新机型前，建议用 `nm -D build/<model>-stock-cache/syslibs/libfalcon.so` 确认以下符号签名完全一致：
- `_ZN6falcon11FalconStack8instanceEv`
- `_ZN6falcon11FalconStack22addStartAppInterceptorEPFbRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES8_RKSt3mapIS6_S6_St4lessIS6_ESaISt4pairIS7_S6_EEEE`
- `_ZN6falcon14startFalconAppERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_RKSt3mapIS5_S5_St4lessIS5_ESaISt4pairIS6_S5_EEE`
- `_ZN6falcon14closeFalconAppERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEb`
- `_ZN6JQuick18notifyAppLifecycleENS_14LifecycleStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE`
- `_ZN7greenui12NativeWindow12bootCompleteEv`
- `_ZN7greenui13Choreographer12mainInstanceEv` / `startBarrierEv` / `stopBarrierEv`

---

## 五、远程真机调试防休眠手段

有道 Buildroot 词典笔由 `/etc/input-event-daemon.conf` 触发定时休眠（不同机型阈值不同，例如部分机型为 `30s -> 60s -> 600s`，X7 为 `570s` 调暗 -> `600s` `hal-screen off` -> `1200s` 执行 `/usr/bin/system_sleep_wakeup`）。远程 `of-ctl` 排障期间避免失联与触控休眠的方式：
1. 续期远程配对会话：
   ```bash
   ./target/release/of-ctl renew <6位码> 14400
   ```
2. 创建 `/tmp/mp3playing` 哨兵阻止 `system_sleep_wakeup` 关停 `wlan0` 进深度休眠，并定期执行 `/usr/bin/hal-screen keep` 刷新 30s 亮屏定时器（注意调试完成后务必清理 `/tmp/mp3playing` 与后台循环，避免影响用户续航）：
   ```sh
   touch /tmp/mp3playing
   hal-screen on; hal-screen reset; hal-screen keep
   nohup sh -c 'i=0; while [ $i -lt 240 ] && [ -f /tmp/mp3playing ]; do hal-screen keep >/dev/null 2>&1; sleep 15; i=$((i+1)); done; rm -f /tmp/mp3playing /tmp/of_keepawake.pid' >/dev/null 2>&1 </dev/null &
   echo $! > /tmp/of_keepawake.pid
   ```

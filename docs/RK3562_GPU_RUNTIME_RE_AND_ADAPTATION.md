# RK3562 GPU Runtime 逆向与多变体适配指南

本文档记录基于 **IDA Pro 9.3** 与远程真机取证对有道 RK3562 系列词典笔 Mali-G52（`gpu@ff320000`）内核准入机制、DeviceTree 差异、`finit_module` 陷阱及自管 Weston 链路的技术沉淀，供后续维护 `openfalcon/src/renderer/wl_cairo_window.cpp` 与 `build/x7p-gpu-runtime/` 复用。

---

## 一、四款 RK3562 机型 GPU / Wayland 拓扑对比

| 机型 | `platformId` / 主板 | 内核版本 | `/proc/device-tree/gpu@ff320000/status` | 原厂 `/usr/lib/libmali.so.1` & `/dev/mali0` | 原厂合成器 | OpenFalcon 渲染与 GPU 加载策略 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **X7** | `orange_platform` (`RK3562 ORANGE LP4 V10`) | `5.10.160 #5` | **`disabled`**（未注册 `ff320000.gpu`） | 无 | 无（DRM 直扫 `480x960`，逻辑条带 `960x266 @ yOffset=107`） | `pen_gpu_power.ko` + `pen_gpu_platform.ko` (**`admit_disabled=1`** `trial=...`) + `bifrost_kbase.ko` + `pen_system_heap.ko` + 自管 Weston (`960x480 rotate-90`) |
| **X7 Pro 标准版** | `popcorn_platform` (`RK3562 Y02 LP4 V10`) | `5.10.160 #13/#18` | `okay`（开机已存在 `ff320000.gpu`） | 无 | 无（DRM 直扫 `280x936`，逻辑 `936x280`） | `pen_gpu_power.ko` + `pen_gpu_platform.ko` (**`admit_enabled=1`** `trial=...`) + `bifrost_kbase.ko` + `pen_system_heap.ko` + 自管 Weston (`936x280 rotate-90`) |
| **X7 Pro 长续航版** | `y02_1_platform` (`RK3562 Y02-1`) | `5.10.160 #24` | `okay` | 有（固件 `g13p0` Mali 常驻 `/dev/mali0`） | 无（DRM 直扫） | 跳过 `pen_gpu_*` / `bifrost_kbase` / `pen_system_heap`，自管 Weston 直接复用 `/usr/lib/libmali.so.1` |
| **X6 Pro RK3562** | `melon_pro_platform` (`RK3562 M02`) | `5.10.160` | `okay` | 有（固件 `g13p0` Mali） | 有（原厂 Weston `wayland-0`） | 直接作为 Wayland 客户端连接，不启动自管 Weston |

> 即使物理 SoC 均为 RK3562（Mali-G52 `0x2 arch 7.4.0 r1p0`），X7（`orange_platform`）在出厂 DeviceTree 中将 `/gpu@ff320000` 设为 `status = "disabled"`，内核启动阶段不会实例化 `/sys/bus/platform/devices/ff320000.gpu`。

---

## 二、IDA Pro 9.3 逆向分析：`pen_gpu_platform.ko` vs `x7_gpu_dt_enable.ko`

已有 `.i64` 缓存与文本导出位置：
- `build/ida-cache/pen_gpu_platform.i64` -> `build/re-dumps/pen_gpu_platform.txt`
- `build/ida-cache/pen_gpu_power.i64` -> `build/re-dumps/pen_gpu_power.txt`
- `build/ida-cache/bifrost_kbase.i64` -> `build/re-dumps/bifrost_kbase.txt`
- `build/ida-cache/x7_gpu_dt_enable.i64` -> `build/re-dumps/x7_gpu_dt_enable.txt`

复跑无头导出命令示例：
```bash
TVHEADLESS=1 /home/xiaoheng/ida-pro-9.3/idat -A \
  -o"$(pwd)/build/ida-cache/x7_gpu_dt_enable.i64" \
  -S"$(pwd)/docs/re-archive/scripts/ida_dump_x7p_gpu.py $(pwd)/build/re-dumps/x7_gpu_dt_enable.txt" \
  "$(pwd)/build/re-bins/x7/x7_gpu_dt_enable.ko"
```

### 1. `pen_gpu_platform.ko` 双向准入机制 (`init_module @ 0x61c`)
逆向 `version=guarded-platform-4` 确认其原生支持 `okay` 与 `disabled` 两种 DT 状态（要求 `trial` 为 16 位小写十六进制串，默认 `"6f70656e66616c63"`）：
1. 读取节点 `/gpu@ff320000` 并校验 `of_device_is_compatible(node, "arm,mali-bifrost")`。
2. 关键分支：
   ```c
   if (admit_disabled == admit_enabled || strlen(trial) != 16 || ...)
       return -EPERM; // -1
   if ((uint8_t)admit_enabled != (uint8_t)of_device_is_available(node))
       return -EEXIST; // -17 ！注意此处返回的是 -EEXIST
   ```
3. **`admit_enabled=1`（X7 Pro `popcorn_platform`）**：调用 `of_find_device_by_node(node)` 借用既有 `ff320000.gpu`（`borrowed=1 dt_unchanged=1 guarded=1`），校验 1 段内存资源 (`0xff320000..0xff323fff`)、3 个 IRQ、`0xffffffff` DMA mask，然后将 `dev->driver_override` 设为 `"pen-gpu-hold-<trial>"` 以阻止无关驱动绑定。
4. **`admit_disabled=1`（X7 `orange_platform`）**：当 `of_find_device_by_node(node)` 为 NULL 时，在不修改 DeviceTree 的前提下调用 `of_device_alloc(node, "ff320000.gpu", 0)`，设置 `driver_override = "pen-gpu-hold-<trial>"`、`bus = &platform_bus_type` 并调用 `device_add()`（日志：`created=1 dt_unchanged=1 guarded=1`）。随后 `bifrost_kbase.ko` 携带 `pen_platform_trial=<trial>` 通过导出的 `pen_gpu_platform_{get_device,allow_driver,begin_release,end_release}` 握手将 `driver_override` 切换为 `"pen-mali-<trial>"` 完成 probe，生成 `/dev/mali0`。
5. **`rmmod` 退出 (`cleanup_module @ 0x9fc`)**：`borrowed=1` 时恢复原 `driver_override`；`created=1` 时调用 `platform_device_unregister()` 注销临时平台设备。

### 2. 第三方 `x7_gpu_dt_enable.ko` 实现对比 (`init_module @ 0x17c`)
在 X7 第三方浏览器包（`/userdisk/denial/packages/gpu-orange-*/`）中见到的 `x7_gpu_dt_enable.ko` 采用另一种思路：
- 需用户态从 `/proc/kallsyms` 解析内核未导出符号 `of_update_property` 的地址作为模块参数 `of_update_property_addr` 传入；
- 若 DT `gpu@ff320000` 已有 `OF_POPULATED`（`*(node + 192) & 8`）则用原子操作清除该标志；
- 动态将 `status` 属性替换为 `"okay"` 后调用 `of_platform_device_create(node, 0, 0)`，卸载时通过 `x7_restore_status()` 还原为 `"disabled"`。
- 该方式对 `CONFIG_KALLSYMS` 地址布局有外部参数依赖；在 OpenFalcon 中使用自研套件内 `pen_gpu_platform.ko` 的 `admit_disabled=1` 路径更简洁且零 DT 改写、无需 `kallsyms`。

---

## 三、X7 GPU 修复中的关键工程陷阱与实现要点

位于 [wl_cairo_window.cpp](file:///home/xiaoheng/Documents/youdao/OpenPenOS/openfalcon/src/renderer/wl_cairo_window.cpp)：

1. **`finit_module(2)` 返回 `-EEXIST` 的语义混淆**：
   - `pen_gpu_platform_init()` 在 `admit_enabled` 与 DT `status` 不匹配时返回 **`-17` (`-EEXIST`)**。
   - 若加载器简单地将 `finit_module` 的 `errno == EEXIST` 当成“模块已加载”并返回 `true`，则会掩盖模块初始化失败，导致后续加载 `bifrost_kbase.ko` 报 `No such device` 并退出。
   - 修复：`isKernelModuleLoaded(modName)` 二次核查 `/sys/module/<modName>` 是否存在，仅在模块真实驻留内核时将 `EEXIST` 视为已加载。
2. **基于运行时 DT / sysfs 状态自适应选择准入参数（不写死机型名）**：
   - `isDtGpuNodeAvailable()` 读取 `/proc/device-tree/gpu@ff320000/status`（清理末尾 `\0` 与空白）：当值既非 `"okay"` 也非 `"ok"`（如 X7 的 `"disabled"`）时返回 `false`。
   - 结合 `access("/sys/bus/platform/devices/ff320000.gpu", F_OK) == 0`：优先按 DT 与平台设备状态选择 `admit_enabled=1` 或 `admit_disabled=1`；若首次加载未驻留 `/sys/module/pen_gpu_platform`，自动用相反参数回退重试一次，从而同时覆盖干净开机（DT `disabled`）与第三方软件加载过 `x7_gpu_dt_enable.ko` 遗留 DT 状态（`okay`）的混合场景。
3. **验证要点（已于真机 `839909` 验证通过）**：
   - `dmesg` 出现 `pen_gpu_platform trial=6f70656e66616c63 created=1 dt_unchanged=1 guarded=1` 与 `pen-mali-6f70656e66616c63 ff320000.gpu: Probed as mali0`；
   - `/dev/mali0` 与 `/dev/dma_heap/system` 就绪；
   - `Weston (960x480 rotate-90)` 与 `Mali-G52 | OpenGL ES 3.2 v1.g29p1` 正常启动。

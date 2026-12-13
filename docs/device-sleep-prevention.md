# 有道词典笔全机型防休眠、防息屏与电源管理机制指南

本文整理了有道词典笔各代原厂固件（Stock OS）、OpenFalcon 运行时（Stock 模式与 OpenPenOS 原生 Debian 模式）以及 OpenPenOS 第二桌面 Denial 的屏幕休眠、息屏与深睡关机链路，并提供**远程调试临时阻止休眠**与**持久化配置**的标准操作命令。

---

## 1. 全机型硬件代际与电源管理矩阵

| 代际 | 典型机型（硬件代号） | SoC 与 ABI | 原厂 PCBA (`get_pcba_version`) | OpenFalcon `boardId` / `platformId` / SKU | 原厂显示架构 | 原厂 Idle 配置模板 (`/etc/input-event-daemon_*.conf`) | 深睡动作（默认 `bright_time + 600s`） |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **Gen 0** | **R1** (`YDPR1-1`) | ASR3603 (`CraneG` Cortex-R5, AliOS RTOS) | N/A | 不支持 | RTOS LCD | N/A | PMIC `PM813` 硬件休眠 |
| **Gen 1** | **词典笔 2 / 3 / X3 / 早期 Qt X3S** (`YDP021` / `YDP031` / 早期 `YDP032`) | RK3326 / 早期 RK3566 (AArch64 glibc, Qt `YoudaoDictPen`) | `Dictpen2.0_V0`, `Dictpen2.0_V4`, `Cherry_V0`, 早期 `Cherry-3566` / `Kiwi-3566_V0` | 旧版 Qt | Weston DRM (`modetest` / `.weston_drm.conf`) | 直接 bind-mount `/etc/input-event-daemon_*.conf` | `screen_onoff` -> `system_sleep_wakeup suspend` (`mem` + 3h/8h RTC 自动关机) |
| **Gen 2a** | **Q3 / R3 / RV1106 & CV1813 轻量系列** (`YDPR3-1` 等) | Rockchip **RV1106** ARMv7 **uClibc-ng** (128MB RAM) / CV1813 | `Y11_RV1106_V0` (`Peach`, `Pear`, `Y06`, `Y09`, `Y24`, `Y08_CV1813_V0`) | `youdao-r3` / `y11_platform` / `OVERHEAD_Y11WG_SKU_CHN_PRO` | KMS/DRM (`640x172` 16bpp, `axs_ts`) | `input-event-daemon_Y11.conf` -> `/data/cfg/input-event-daemon.conf` | **无 S3 `mem` 休眠！** 直接执行 **`system_power_off`** (`poweroff`) |
| **Gen 2b-CV** | **X5** (`YDPX5-1`) / **P6** / **S6** / **X6 Pro CV1826 版** (`YDPX6-1`) | Cvitek **CV1826** ARMv7 glibc 2.23 | `Cherry_Cvitek_1826_V0`, `Cherry_Cvitek_1826_V1_5G`, `Plum_V0`, `CV1826_Melon_V0` | `youdao-x5` (`coco_platform`, `OVERHEAD_X51_SKU_CHN_PLUS`), `youdao-s6` (`plum_platform`), `youdao-x6pro` (`melon_platform`) | `/dev/fb0` (`cvifb`, X5 `800x254` 32bpp 旋转 270°) | `input-event-daemon_Coco.conf` / `_Plum.conf` | `hal-screen` -> `system_sleep_wakeup` (**`echo host > /proc/cviusb/otg_role` 断 ADB** + Wi-Fi/BT 下电 + `mem` + 8h RTC 关机) |
| **Gen 2b-RK66** | **X3S** (`YDP033`/`YDP032` Falcon) / **P5** (`YDPP5-1`) | Rockchip **RK3566** AArch64 glibc | `Cherry-3566_V0`, `Kiwi-3566_V0`, `Almond_V0` | `youdao-x3s` (`x3s_platform`), `youdao-p5` (`almond_platform`) | 原厂 Weston (`800x254` / `960x266`) | `input-event-daemon_Cherry-3566.conf`, `_Almond.conf` | `hal-screen` -> `system_sleep_wakeup` (`8723ds`/`bes2600` 下电 + `mem` + 8h RTC 关机) |
| **Gen 2b-RK62** | **X6 Pro RK3562 版** (`YDPX6-2`) / **X7 Pro** (`YDPY02`, `Y02-1`) | Rockchip **RK3562** AArch64 glibc 2.36 | `RK3562_Melon_V0`, `RK3562_Y02_V0`, `RK3562_Y02-1_V0`, `RK3562_Popcorn_V0` | `youdao-x6pro` (`melon_platform`), `youdao-x7pro` (`popcorn_platform` / `y02_1_platform`) | X6P 原厂 Weston；X7P 原厂 `DRMNativeWindow`（OpenFalcon 自托管 Weston） | `_Melon_pro.conf`, `_Y02*.conf`, `_Y02-1*.conf`, `_Popcorn.conf` (+ `freq_adj`) | `hal-screen` -> `system_sleep_wakeup` (`bes2600 WIFI_OFF` + `mem` + 3h / 动态“超级待机” RTC 关机) |

> **特殊机型提示**：部分较新的 RK3562/RK3326S 固件（如 `Y07`、`Y16`、`Y20`）中，`/usr/bin/input-event-handle` 将 `system_sleep_time` 设为 `bright_time + 3` 秒（而非 `+ 600` 秒），息屏后 3 秒就会触发 `system_sleep_wakeup`。

### 常见误认组件澄清
- **`pm-guard`**：不是原厂电源管理守护进程，而是第三方（PStore 生态）调试端口 `/var/run/miniapp-dbg.socket` 的代理进程，与休眠/息屏完全无关。
- **`ResourceManager`**：负责 `/userdisk/uresource/` 离线词典/语音包校验与下载，仅在 OTA 时监听 UBUS 中止下载，不参与 CPU/屏幕电源策略。

---

## 2. 原厂固件 Idle -> 降亮度 -> 息屏 -> 深睡/关机触发链路

1. **开机配置绑定 (`/etc/init.d/S99input-event-daemon`)**：
   - 开机根据 `get_pcba_version` 拷贝 `/etc/input-event-daemon_<Board>.conf` 到 `/data/cfg/input-event-daemon.conf`（`/data` 为 `/userdata` 软链；其中 X7 Pro `RK3562_Y02_V0` / `RK3562_Y02-1_V0` 还会读取 `/sys/devices/platform/ff730000.saradc/iio:device0/in_voltage2_raw` 在 `300..400` 时选择 `_dvt2.conf`），并执行：
     `mount --bind /data/cfg/input-event-daemon.conf /etc/input-event-daemon.conf`
   - 随后 `/usr/bin/input-event-handle init` 读取 `/usr/bin/sys_config bright_time`（部分机型默认 `60` 秒，X7 Pro `Y02-1` 默认实测 `180` 秒），覆写 `[Idle]` 段的三级定时器：
     - `bright_time - 30`：`hal-screen down`（背光降暗；如 `Y02-1` 为 `150s`）
     - `bright_time`：`len_onoff.sh off; hal-screen off; freq_adj low`（关闭扫描头 LED、背光置 0、`bl_power=4`、Weston `compositor:state:off` 或 DRM CRTC `vop2_crtc_atomic_disable vp0`、挂起触摸 IC `ts_suspend`、降 CPU 频率、写入 `screen_on=0 > /tmp/.screen_state`；如 `Y02-1` 为 `180s`。注意：`Y02-1` / `platform_version == 37` 的原厂 `libydhal_devices.so` 在 `hal-screen off` 会写 `sitronix_ts_spi.0/ts_suspend = 1`，但 `hal-screen on` 与 `yd_hal_screen_reset` 仅在 `platform_version == 24/32` 且背光仍为 `0` 时唤醒该节点，因此仅调用 `hal-screen on` 会导致触摸屏卡死在 `ts_suspend = true`）
     - `bright_time + 600`（`Y07/Y16/Y20` 为 `+ 3`；`Y02-1` 为 `780s`）：触发 `/usr/bin/system_sleep_wakeup`（Gen 2a R3 为 `/usr/bin/system_power_off`）
   - 若固件命中 `Almond_V0` 或 `RK3562_*`（含 `RK3562_Y02-1_V0`），开机还会触发一次 `/usr/bin/runGsorChger` 以在充电时亮屏并调整充电电流。
2. **`/usr/bin/input-event-daemon` 内部机制**：
   - 监听 `/dev/input/by-path/*`（如 X7 Pro `Y02-1` 为 `led_control`、`sitronix_ts_spi`、`gpio-keys`、`fake-keys`，并 `inputlisten = /dev/input/by-path/lcd_gamma`）输入事件及 `inotify` 监控 `/tmp/.screen_state` (`[exlisten]`)；任意事件都会把闲置计时清零并执行 `[Idle] reset`（`hal-screen reset; system_post_wakeup`）。
   - 未受 `guardian_run` 守护。收到 **`SIGUSR1`** 会重载配置并重置计时；收到 **`SIGUSR2`** 会直接干净退出。
   - **重要**：OpenFalcon / `of-agent` 远程调试点击通过 UNIX socket 注入（`touch tap`）或 Sidecar IPC 注入，**不会产生内核 evdev 输入事件**，因此无法重置 `input-event-daemon` 的计时器。
3. **`/usr/bin/system_sleep_wakeup` / `system_power_off` 抑制检查与断网风险**：
   - 执行真正断网/深睡前，脚本会先写入 `0 > /tmp/wait_for_sleep_flag`，然后依次检查：
     1. `/data/cfg/ota_shm_data` 第 9 字节非 0（OTA 进行中）
     2. **`/tmp/mp3playing` 文件存在**（`check_mp3_status` 连续 3 次、每次间隔 2 秒轮询，任一次存在即命中）
     3. USB 充电中：`/sys/class/power_supply/battery/status` 为 `Charging` 或 `Full`（部分 R3 家族查 `/sys/class/power_supply/charger/online == 1`）
     4. （较新 RK3562 机型如 X7 Pro `Y02-1`）`/tmp/in_call` 或 `/tmp/miniapp_downloading` 存在（同样各自最多 3×2s 检测）
   - 只要命中任意一项，脚本就会进入 `while true` 循环每 60 秒重新轮询等待，**既不关闭 Wi-Fi/USB OTG，也不进入 `mem` 休眠或 `poweroff`**。
   - 若所有抑制条件均不满足，则会执行 `dev_suspend`（在 CV1826 上执行 `echo host > /proc/cviusb/otg_role` **立即断开 ADB**，在 RTL8723DS/BES2600 机型上 `ifconfig wlan0 down` / `rmmod 8723ds` / `WIFI_OFF > /dev/bes2600` **立即断开 Wi-Fi/SSH**），写入 RTC wakealarm（`Y02` / `Y02-1` / `Y03` / `Orange` 为 `+10800` 秒即 3 小时，且重试 5 次；`Melon` / `Olive` 按 `VENDOR_CUSTOM_ID_20` 待机功耗与电量动态估算；`Y07` / `Y20` 按 `idle_poweroff_time` 与 `bag_mode` 配置），最后 `echo mem > /sys/power/state`。
   - 注：系统后台 `watch_ntpd.sh` 常见一个 `sleep 480` 子进程，与休眠无关。

---

## 3. 远程调试临时阻止休眠（零写盘，重启失效）

> 为什么需要同时做两层？  
> 1. `touch /tmp/mp3playing` 阻止 `system_sleep_wakeup` / `system_power_off`（即使拔掉 USB 也不会断 Wi-Fi、进 `mem` 休眠或 R3 自动关机）。  
> 2. 暂停或停止 `input-event-daemon` 阻止 30s 降亮度与 60s 息屏（避免屏幕变黑、触摸 IC 挂起或 Weston 冻结）。

### 3.1 所有 Gen 2 原厂固件（X5 / X6 Pro / X3S / P5 / X7 Pro / R3 / S6）

**开启防休眠 + 立即点亮屏幕**：
```sh
# 1. 阻塞深睡/关机脚本（位于 tmpfs，即使拔线也不会断网或关机）
touch /tmp/mp3playing /tmp/of_keep_awake
killall -9 system_sleep_wakeup system_power_off 2>/dev/null || true

# 2. 原地暂停 input-event-daemon，阻止 30s 降暗与 60s 息屏（不修改任何持久配置）
kill -STOP $(pidof input-event-daemon) 2>/dev/null || true

# 3. 若当前已息屏或降频，立即恢复屏幕、触摸 IC 与 CPU 频率
[ -x /usr/bin/freq_adj ] && /usr/bin/freq_adj high || true
/usr/bin/hal-screen on
for p in \
  /sys/devices/platform/ff220000.spi/spi_master/spi0/spi0.0/sitronix_ts_spi.0/ts_suspend \
  /sys/devices/platform/4190000.spi1/spi_master/spi1/spi1.0/sitronix_ts_spi.0/ts_suspend \
  /sys/kernel/touchscreen/tp_suspend; do
  [ -w "$p" ] && echo 0 > "$p"
done
```
*(若想彻底退出进程而非挂起，也可用 `/etc/init.d/S99input-event-daemon stop`，注意其无守护进程不会自启。)*

**调试结束后立即恢复原厂休眠策略（无需重启）**：
```sh
rm -f /tmp/mp3playing /tmp/of_keep_awake
kill -CONT $(pidof input-event-daemon) 2>/dev/null || /etc/init.d/S99input-event-daemon start
kill -USR1 $(pidof input-event-daemon) 2>/dev/null || true
touch /tmp/.screen_state
```

### 3.2 Gen 1 早期 Linux Qt 机型（词典笔 2 / 3 / 早期 Qt X3S，无 `hal-screen`）

**开启防休眠**：
```sh
touch /tmp/mp3playing /tmp/audio_key_active
echo 1 > /tmp/audio_key_active
killall -9 system_sleep_wakeup 2>/dev/null || true
kill -STOP $(pidof input-event-daemon) 2>/dev/null || true
/usr/bin/screen_onoff on
```

**恢复**：
```sh
rm -f /tmp/mp3playing /tmp/audio_key_active
kill -CONT $(pidof input-event-daemon) 2>/dev/null || /etc/init.d/S99input-event-daemon start
kill -USR1 $(pidof input-event-daemon) 2>/dev/null || true
```

---

## 4. 持久化配置（重启后仍然生效，不破坏只读根分区）

由于 Gen 2 原厂根分区（`/`）多为只读 SquashFS/EROFS，且每次开机 `S99input-event-daemon` 会先用 `/etc/input-event-daemon_<Board>.conf` 覆盖 `/data/cfg/input-event-daemon.conf` 再运行 `input-event-handle init`，因此**直接编辑 `/userdata/cfg/input-event-daemon.conf` 会在重启后失效**。

**正确方式**：通过官方 `input-event-handle` / `sys_config` 持久化 `bright_time`（存入 `/userdata/cfg/sys_config.conf`）：
```sh
# 将息屏时间设为 86400 秒（24 小时），对应：降暗=86370s，息屏=86400s，深睡=87000s
/usr/bin/input-event-handle set 86400
```
- **注意返回值**：在 P5、X5、X6P-CV1826 等机型上执行后输出 `0` 并自动发 `SIGUSR1` 重载；在个别 `Popcorn` / `Melon` 固件版本中若 `input-event-handle` 检查模板失败输出 `-1`，可直接执行：
  ```sh
  sys_config bright_time 86400
  /etc/init.d/S99input-event-daemon restart
  ```
- **恢复原厂默认 60 秒**：
  ```sh
  /usr/bin/input-event-handle set 60
  ```

---

## 5. OpenFalcon 运行时与 OpenPenOS 原生系统防休眠说明

| 运行环境 | 休眠/息屏控制主体 | 默认行为 | 防休眠 / 恢复方法 |
| :--- | :--- | :--- | :--- |
| **OpenFalcon 原厂寄生模式** (`YoudaoStockBackend`) | 仍由底层原厂 `input-event-daemon` 控制（X7 Pro 自托管 Weston 会写 `idle-time=0`）；`enableKeyMonitor` 启用时短按电源键触发 `DeviceHalHub::setScreenOff` | 同原厂（默认 30s/60s/660s）；通过 `filterSyntheticKeepAwakeTap` 过滤原厂 `(1024, 1025)` 伪触摸保活点击 | 使用第 3 节的原厂临时抑制命令（`touch /tmp/mp3playing` + `kill -STOP $(pidof input-event-daemon)`） |
| **OpenFalcon 原生 Debian 模式** (`OpenPenOsBackend` + `PowerManager`) | `rootfs` 禁用 systemd `logind` 电源键且 Weston `idle-time=0`，**永不进入内核 `mem` 休眠**（Wi-Fi/SSH 不断）；仅由 `openfalcon::PowerManager` 控制背光与停止渲染 | **20s** 降亮度（`backlightDim`），**45s** 熄屏停渲染（`kScreenOffTimeoutMs`） | 创建 `/tmp/of_keep_awake`（或设环境变量 `OPENFALCON_KEEP_AWAKE=1`）即可跳过 `PowerManager` 自动降暗/熄屏；删除 `/tmp/of_keep_awake` 恢复 |
| **OpenPenOS 第二桌面 Denial** (`openpenos-denial-session`) | `deniald` 通过 `DENIAL_PEN_POWER_FD` 独占电源键，`run-denial-openpenos.sh` 强制写入 `idleLockEnabled: false` | 禁用系统 `Suspend`/`Hibernate` 与锁屏，仅保留用户在 Denial 设置中的 `idleBlankSeconds` | 在 Denial 设置关闭自动熄屏，或编辑 `/mnt/userdisk/denial/config/denial/settings.json` 中的 `idleBlankSeconds` |

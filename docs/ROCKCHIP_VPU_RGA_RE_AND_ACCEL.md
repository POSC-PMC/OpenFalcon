# Rockchip VPU (`rkmpp`) 与 RGA2 (`/dev/rga`) 逆向 ABI 与视频硬件加速适配文档

> 本文档整理自有道词典笔 P5（Rockchip RK3562 平台，`aarch64`）实机分析与 IDA Pro 9.3 (`idat` Hex-Rays) 反编译验证结果，供后续 `media-mpv-v1`、`of-mpv-worker` 及其他音视频/图像管线复用。

---

## 1. P5 硬件加速设备节点与系统库清单

实机路径与权限：

| 类别 | 路径 | 说明 |
| :--- | :--- | :--- |
| VPU / MPP | `/dev/mpp_service` | `crw------- root:root (247, 0)`，Rockchip Media Process Platform 内核服务节点 |
| RGA2 2D 加速 | `/dev/rga` | `crw------- root:root (10, 56)`，支持 NV12→RGB/BGRA 色彩空间转换、缩放、裁剪与旋转 |
| DRM 显示 | `/dev/dri/card0` / `/dev/dri/renderD128` | `platform-display-subsystem` |
| DRM NPU | `/dev/dri/card1` / `/dev/dri/renderD129` | `platform-fde40000.npu` |
| 厂商 MPP 库 | `/usr/lib/librockchip_mpp.so.0`（符号链接 `.so.1` / `.so`） | 与当前内核 `/dev/mpp_service` 客户端表匹配的厂商动态库（`build-addon-mpv.sh` 将自建版本放在 `lib/fallback/` 以优先命中厂商库） |
| 厂商 VPU 库 | `/usr/lib/librockchip_vpu.so.0` | 旧版兼容封装 |
| 厂商 RGA 库 | `/usr/lib/librga.so.2.0.0`（`84,664` bytes） | 依赖：`libdrm.so.2`, `libstdc++.so.6`, `libgcc_s.so.1`, `libpthread.so.0`, `libc.so.6` |
| GStreamer 插件 | `/usr/lib/gstreamer-1.0/libgstrockchipmpp.so` | 系统自带 MPP 解码插件 |

---

## 2. `/usr/lib/librga.so.2.0.0` ABI 逆向（IDA Pro 9.3）

通过 `/home/xiaoheng/ida-pro-9.3/idat` Hex-Rays 批量反编译及 `aarch64-linux-gnu-objdump` 指令核验得到精确结构布局与常量。

### 2.1 导出 C / C++ 关键函数

| 符号 | 地址 | 用途 |
| :--- | :--- | :--- |
| `c_RkRgaInit` | `0x9860` | 初始化全局 `Singleton<RockchipRga>` 并打开 `/dev/rga` |
| `c_RkRgaBlit` | `0x9a70` | 执行 Blit / CSC / 缩放（调用 `RockchipRga::RkRgaBlit`） |
| `c_RkRgaGetAllocBufferCache` | `0x9d60` | 分配带 cache 的 DRM/DMA-BUF 缓冲（调用 `RkRgaGetAllocBufferExt(..., flags=2)`） |
| `c_RkRgaGetMmap` | `0x9e30` | 通过 `drmIoctl(0xC01064B3)` + `mmap64` 映射 `bo_t` |
| `c_RkRgaUnmap` | `0x9ed0` | `munmap(bo->ptr, bo->size)` 并清零 `bo->ptr` |
| `c_RkRgaFree` | `0x9f70` | 释放 GEM handle 并 `close(bo->fd)` |
| `c_RkRgaGetBufferFd` | `0xa010` | 调用 `drmPrimeHandleToFD(bo->fd, bo->handle, 0, out_fd)` 导出 dma-buf fd |
| `_Z7RgaBlitP8rga_infoS0_S0_` | `0x60b0` | 底层 Blit 参数装配与 `ioctl` 提交 |
| `_Z20get_string_by_formatPci` | `0x8970` | `RK_FORMAT_*` 枚举值与格式名映射 |
| `improcess` | `0xb520` | `im2d` 统一入口（内部封装 `rga_info_t` 并调用 `RockchipRga::RkRgaBlit`） |

### 2.2 精确结构体字节偏移

#### `bo_t`（`OfRgaBo`，建议按 64 字节对齐分配）

| 偏移 | 类型 | 字段 | 逆向依据 |
| :--- | :--- | :--- | :--- |
| `+0` | `int32_t` | `fd` | `RkRgaGetMmap`: `ldr w0, [x19]` 传给 `drmIoctl`；`RkRgaFree`: `ldr w1, [x1]` |
| `+8` | `void *` | `ptr` | `RkRgaGetMmap`: `str x0, [x19, #8]`；`RkRgaUnmap`: `ldp x0, x1, [x1, #8]` |
| `+16` | `size_t` | `size` | `RkRgaAllocBuffer`: `str x2, [x19, #16]`；`RkRgaGetMmap`: `ldr x1, [x19, #16]` |
| `+24` | `size_t` | `offset` | 预留字段 |
| `+32` | `size_t` | `pitch` | `RkRgaAllocBuffer`: `str x1, [x19, #32]` |
| `+40` | `uint32_t` | `handle` | `RkRgaAllocBuffer`: `str w0, [x19, #40]`；`RkRgaGetBufferFd`: `ldr w1, [x1, #40]` |

#### `rga_info_t`（`OfRgaInfo`，总长 **`680` / `0x2A8` bytes**）

由 `improcess @ 0xb520` 中的 `memset(v170, 0, 0x2A8u)` 与 `RgaBlit @ 0x60b0` 验证：

| 偏移 | 类型 | 字段 | 说明 |
| :--- | :--- | :--- | :--- |
| `+0` | `int32_t` | `fd` | DMA-BUF fd（使用 `virAddr` 时置 `-1`） |
| `+8` | `void *` | `virAddr` | 用户态虚拟地址（使用 `fd` 时置 `NULL`） |
| `+16` | `void *` | `phyAddr` | 物理地址（通常置 `NULL`） |
| `+24` | `uint32_t` | `hnd` | 可选缓冲句柄 |
| `+28` | `int32_t` | `format_legacy` | 旧格式字段（置 0，使用 `rect_fmt`） |
| `+32` | `int32_t` | `rect.xoffset` | 源/目标裁剪左上 X（YUV 须 2 像素对齐） |
| `+36` | `int32_t` | `rect.yoffset` | 源/目标裁剪左上 Y（YUV 须 2 像素对齐） |
| `+40` | `int32_t` | `rect.width` | 有效宽（YUV 须 2 像素对齐） |
| `+44` | `int32_t` | `rect.height` | 有效高（YUV 须 2 像素对齐） |
| `+48` | `int32_t` | `rect.wstride` | 像素步长（`hor_stride`，注意 NV12 为像素/字节单位） |
| `+52` | `int32_t` | `rect.hstride` | 垂直步长（`ver_stride` = `uv_offset / hor_stride`） |
| `+56` | `int32_t` | `rect.format` | `RK_FORMAT_*` 像素格式编码 |
| `+64` | `uint32_t` | `blend` | 混合模式（纯拷贝/CSC 置 0） |
| `+68` | `int32_t` | `bufferSize` | 可选缓冲大小 |
| `+72` | `int32_t` | `rotation` | 旋转/翻转标志 |
| `+76` | `int32_t` | `color` | 填充色 |
| `+80` | `int32_t` | `testLog` | 日志标志 |
| `+84` | `int32_t` | `mmuFlag` | **必须置 `1`**（否则 IOMMU 映射关闭，dma-buf / virAddr blit 失败） |

### 2.3 格式码与 `ioctl` 号

由 `_Z20get_string_by_formatPci @ 0x8970` 提取：

| 枚举 | 十进制 | 十六进制 | 字符串 |
| :--- | :--- | :--- | :--- |
| `RK_FORMAT_RGBA_8888` | `0` | `0x0000` | `"rgba8888"` |
| `RK_FORMAT_RGBX_8888` | `256` | `0x0100` | `"rgbx8888"` |
| `RK_FORMAT_RGB_888` | `512` | `0x0200` | `"rgb888"` |
| `RK_FORMAT_BGRA_8888` | `768` | `0x0300` | `"bgra8888"` |
| `RK_FORMAT_RGB_565` | `1024` | `0x0400` | `"rgb565"` |
| `RK_FORMAT_BGR_888` | `1792` | `0x0700` | `"bgr888"` |
| `RK_FORMAT_YCbCr_420_SP` (NV12) | `2560` | `0x0A00` | `"nv12"` |
| `RK_FORMAT_YCbCr_420_P` | `2816` | `0x0B00` | `"cbcr420p"` |
| `RK_FORMAT_YCrCb_420_SP` (NV21) | `3584` | `0x0E00` | `"crcb420sp"` |
| `RK_FORMAT_YCrCb_420_P` | `3840` | `0x0F00` | `"crcb420p"` |
| `RK_FORMAT_YCbCr_420_SP_10B` | `8192` | `0x2000` | `"nv12_10"` |

由 `RgaBlit @ 0x60b0` 提取的 `ioctl` 命令号：
- `RGA_BLIT_SYNC = 20503` (`0x5017`)
- `RGA_BLIT_ASYNC = 20504` (`0x5018`)

### 2.4 厂商 `librga.so.2.0.0` 三个关键陷阱

1. **`c_RkRgaGetAllocBufferCache` / `c_RkRgaGetMmap` 恒返回 `0`**：反汇编 `0x9dc4` 与 `0x9e74` 可见，无论底层 `drmIoctl` / `mmap64` 成功与否，外层 C 包装均固定执行 `mov w0, #0; ret`。调用方**必须**手动检查 `bo.handle != 0` 与 `bo.ptr != NULL`。
2. **`stdout` 污染**：`RockchipRga::RockchipRga()` 与错误路径会直接 `printf` / `putchar` 到标准输出。切勿在需要以 `stdout` 作为二进制/协议通道的进程内直接调用 `librga`（`of-mpv-worker` 使用独立 `ctrl_fd` + 共享内存，且将 `stdout` 重定向至 `/dev/null`，完全安全）。
3. **强制 `mmuFlag = 1`**：`rga_info_t + 84` 必须置 `1`，否则在 Rockchip 内核 RGA2 驱动上不会启用 IOMMU 寻址。

---

## 3. `mpv 0.35.1` + `rkmpp` + `RGA2` 零拷贝管线架构

### 3.1 为什么先前 VPU 硬解未生效

`of_mpv_worker.c` 此前传入了：
```c
ws.api.set_option_string(ws.mpv, "hwdec", "rkmpp-copy,auto-copy");
```
但在 `mpv 0.35.1` 的 `video/decode/vd_lavc.c:488` 中，`select_and_set_hwdec()` 对 `--hwdec` 执行整串等值比较（`bstr_equals0(opt, hwdec->method_name)`），**不支持逗号分隔列表**！因此 `"rkmpp-copy,auto-copy"` 匹配失败并静默回退到纯 CPU 软解，`/proc/<pid>/fd` 下没有任何 `/dev/mpp_service` 句柄。

修复后按设备能力传入单一方法名：
- 存在 `/dev/mpp_service` 且存在 `/dev/rga` + `librga.so.2` → `"rkmpp"`（零拷贝输出 `IMGFMT_DRMPRIME`）
- 仅存在 `/dev/mpp_service` → `"rkmpp-copy"`
- 均不存在 → `"auto-copy"`

### 3.2 `libmpv_sw.c` 中的 `IMGFMT_DRMPRIME` → RGA2 Blit 流程

持久化补丁位于 [libmpv_sw_rga2.c](file:///home/xiaoheng/Documents/youdao/OpenPenOS/openfalcon/tools/patches/libmpv_sw_rga2.c)，并在 [build-addon-mpv.sh](file:///home/xiaoheng/Documents/youdao/OpenPenOS/openfalcon/tools/build-addon-mpv.sh) 的 `patch_mpv_rga()` 中自动合入：

1. **零拷贝接收**：`check_format()` 在 `p->has_rga` 时直接放行 `IMGFMT_DRMPRIME`（避免 `vd_lavc` 调用 `mp_image_hw_download()` 走 CPU 回拷）。
2. **解析 `AVDRMFrameDescriptor`**：从 `img->planes[0]` 读取 FFmpeg `rkmppdec.c` 填充的 dma-buf `fd`（`desc->objects[0].fd`）、像素格式（`OF_DRM_FORMAT_NV12 = 0x3231564Eu`）、`hor_stride = layer->planes[0].pitch` 与 `ver_stride = layer->planes[1].offset / pitch`。
3. **三级输出策略**：
   - **一级（全零拷贝）**：RGA2 直接从 MPP dma-buf `fd` 做 NV12→BGRA8888 色彩转换与缩放，写入 SHM 目标虚拟地址 `dst_ptr`。
   - **二级（Cached RGA Bounce BO）**：若当前内核 `/dev/rga` 拒绝 `memfd` 虚拟地址，自动置位 `vir_dst_failed` 并分配/复用 cached `bo_t`，RGA2 写入 `bounce_fd` 后按行 `memcpy` 有效视频矩形到 SHM。
   - **三级（软解兜底）**：若格式/步长不满足 RGA2 对齐约束，调用 `mp_image_hw_download()` + `libswscale`（配合 `sws-scaler=fast-bilinear`、`sws-fast=yes`）。
4. **跳过多余 Alpha 循环**：`of_mpv_worker.c` 启动时将两块 SHM 槽位预触发缺页并填充为不透明黑 `0xFF000000u`，`clear_letterbox_opaque_black()` 保持黑边不透明；采样验证首像素与中心像素 Alpha 已为 `0xFF` 后跳过 738 KB 的整帧 CPU `|= 0xFF000000u` 遍历。

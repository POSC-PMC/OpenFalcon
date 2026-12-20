// SPDX-License-Identifier: MIT
#include "sidecar_internal.h"

using namespace openfalcon::sidecar_internal;

namespace openfalcon::sidecar_internal {

namespace {
struct OfDrmGetCap {
    uint64_t capability;
    uint64_t value;
};
struct OfDrmSetClientCap {
    uint64_t capability;
    uint64_t value;
};
struct OfDrmModeCreateDumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};
struct OfDrmModeMapDumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};
struct OfDrmModeDestroyDumb {
    uint32_t handle;
};
struct OfDrmVersion {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char *name;
    size_t date_len;
    char *date;
    size_t desc_len;
    char *desc;
};
struct OfDrmUnique {
    size_t unique_len;
    char *unique;
};
struct OfDrmGemClose {
    uint32_t handle;
    uint32_t pad;
};

static_assert(sizeof(OfDrmModeCreateDumb) == 32, "OfDrmModeCreateDumb size");
static_assert(sizeof(OfDrmModeMapDumb) == 16, "OfDrmModeMapDumb size");

struct OfDrmModeInfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char name[32];
};
static_assert(sizeof(OfDrmModeInfo) == 68, "OfDrmModeInfo size");

struct OfDrmModeRes {
    int count_fbs;
    uint32_t *fbs;
    int count_crtcs;
    uint32_t *crtcs;
    int count_connectors;
    uint32_t *connectors;
    int count_encoders;
    uint32_t *encoders;
    uint32_t min_width, max_width;
    uint32_t min_height, max_height;
};

struct OfDrmModeConnector {
    uint32_t connector_id;
    uint32_t encoder_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    int connection;
    uint32_t mmWidth, mmHeight;
    int subpixel;
    int count_modes;
    OfDrmModeInfo *modes;
    int count_props;
    uint32_t *props;
    uint64_t *prop_values;
    int count_encoders;
    uint32_t *encoders;
};

struct OfDrmModeEncoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

struct OfDrmModeCrtc {
    uint32_t crtc_id;
    uint32_t buffer_id;
    uint32_t x, y, width, height;
    int mode_valid;
    OfDrmModeInfo mode;
    int gamma_size;
};

struct OfDrmModePlaneRes {
    uint32_t count_planes;
    uint32_t *planes;
};

struct OfDrmModePlane {
    uint32_t count_formats;
    uint32_t *formats;
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t crtc_x, crtc_y;
    uint32_t x, y;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
};

struct OfDrmModeObjectProperties {
    uint32_t count_props;
    uint32_t *props;
    uint64_t *prop_values;
};

struct OfDrmModePropertyRes {
    uint32_t prop_id;
    uint32_t flags;
    char name[32];
    int count_values;
    uint64_t *values;
    int count_enums;
    void *enums;
    int count_blobs;
    uint32_t *blob_ids;
};

struct VirtualDrmDumbBuf {
    uint32_t handle = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bpp = 32;
    uint32_t pitch = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint8_t *map = nullptr;
};

struct VirtualDrmFb {
    uint32_t fbId = 0;
    uint32_t handle = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;
    uint32_t fourcc = 0x34325241u; // AR24
};

constexpr uint32_t kVirtDrmConnId = 70;
constexpr uint32_t kVirtDrmEncId = 71;
constexpr uint32_t kVirtDrmCrtcId = 50;
constexpr uint32_t kVirtDrmPlaneId = 40;
constexpr uint32_t kVirtDrmPropZposId = 30;
constexpr uint32_t kVirtDrmPropTypeId = 31;

uint64_t g_vdrmNextOffset = 0;
uint32_t g_vdrmNextHandle = 1;
uint32_t g_vdrmNextFbId = 101;
uint32_t g_vdrmCurrentFbId = 0;
std::unordered_set<int> g_vdrmFds;
std::unordered_map<uint32_t, VirtualDrmDumbBuf> g_vdrmDumbBufs;
std::unordered_map<uint32_t, VirtualDrmFb> g_vdrmFbs;
std::unordered_set<void *> g_virtualDrmAllocs;
std::atomic<bool> g_vdrmPlaneActive{false};

} // namespace

// --- Direct fbdev / DRM + evdev Headless Sidecar Backends (e.g. X5 CV1826, X7P RK3562) ---

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, __u32)
#endif

void presentRotatedOrLinearBufferToHostShm(const uint8_t *srcBase,
                                           uint32_t physW,
                                           uint32_t physH,
                                           uint32_t lineLen,
                                           bool is16bppRgb565) {
    if (!g_shmMap || !g_hdr || !srcBase || lineLen < 2 || physW == 0 || physH == 0) return;

    const int lw = static_cast<int>(g_hdr->width);
    const int lh = static_cast<int>(g_hdr->height);
    const int dstStride32 = static_cast<int>(g_hdr->stride / 4);
    if (lw <= 0 || lh <= 0 || dstStride32 < lw) return;

    auto &comp = sidecarComp();
    std::lock_guard<std::mutex> lk(comp.mu);
    comp.uiW = lw;
    comp.uiH = lh;
    comp.uiHasAlphaCutout = false;
    comp.uiBuf.resize(static_cast<size_t>(lw) * static_cast<size_t>(lh));
    uint32_t *dst32 = comp.uiBuf.data();
    const int rot = ((g_fbRotation % 360) + 360) % 360;

    auto rgb565ToXrgb8888 = [](uint16_t p) -> uint32_t {
        uint32_t r = ((p >> 11) & 0x1Fu);
        uint32_t g = ((p >> 5) & 0x3Fu);
        uint32_t b = (p & 0x1Fu);
        r = (r << 3) | (r >> 2);
        g = (g << 2) | (g >> 4);
        b = (b << 3) | (b >> 2);
        return 0xFF000000u | (r << 16) | (g << 8) | b;
    };

    const bool swapped = (rot == 90 || rot == 270);
    const int spanAlongW = static_cast<int>(swapped ? physH : physW);
    const int spanAlongH = static_cast<int>(swapped ? physW : physH);
    const int offX = (g_xOffset > 0 && spanAlongW >= lw + g_xOffset) ? g_xOffset : 0;
    const int offY = (g_yOffset > 0 && spanAlongH >= lh + g_yOffset) ? g_yOffset : 0;

    if (is16bppRgb565) {
        const uint16_t *src16 = reinterpret_cast<const uint16_t *>(srcBase);
        const int srcStride16 = static_cast<int>(lineLen / 2);
        if (rot == 270 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(src16[static_cast<size_t>(offX + lw - 1 - lx) * static_cast<size_t>(srcStride16) + (offY + ly)]);
                }
            }
        } else if (rot == 90 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(src16[static_cast<size_t>(offX + lx) * static_cast<size_t>(srcStride16) + (offY + lh - 1 - ly)]);
                }
            }
        } else if (rot == 180 && static_cast<int>(physW) >= offX + lw && static_cast<int>(physH) >= offY + lh) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint16_t *srow = src16 + static_cast<size_t>(offY + lh - 1 - ly) * static_cast<size_t>(srcStride16);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(srow[offX + lw - 1 - lx]);
                }
            }
        } else {
            const int availW = std::max(0, static_cast<int>(physW) - offX);
            const int availH = std::max(0, static_cast<int>(physH) - offY);
            const int copyW = std::min<int>(lw, availW);
            const int copyH = std::min<int>(lh, availH);
            for (int ly = 0; ly < copyH; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint16_t *srow = src16 + static_cast<size_t>(offY + ly) * static_cast<size_t>(srcStride16) + offX;
                for (int lx = 0; lx < copyW; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(srow[lx]);
                }
                for (int lx = copyW; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
            for (int ly = copyH; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
        }
    } else {
        const uint32_t *src32 = reinterpret_cast<const uint32_t *>(srcBase);
        const int vfbStride32 = static_cast<int>(lineLen / 4);
        if (rot == 270 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = src32[static_cast<size_t>(offX + lw - 1 - lx) * static_cast<size_t>(vfbStride32) + (offY + ly)] | 0xFF000000u;
                }
            }
        } else if (rot == 90 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = src32[static_cast<size_t>(offX + lx) * static_cast<size_t>(vfbStride32) + (offY + lh - 1 - ly)] | 0xFF000000u;
                }
            }
        } else if (rot == 180 && static_cast<int>(physW) >= offX + lw && static_cast<int>(physH) >= offY + lh) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint32_t *srow = src32 + static_cast<size_t>(offY + lh - 1 - ly) * static_cast<size_t>(vfbStride32);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = srow[offX + lw - 1 - lx] | 0xFF000000u;
                }
            }
        } else {
            const int availW = std::max(0, static_cast<int>(physW) - offX);
            const int availH = std::max(0, static_cast<int>(physH) - offY);
            const int copyW = std::min<int>(lw, availW);
            const int copyH = std::min<int>(lh, availH);
            for (int ly = 0; ly < copyH; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint32_t *srow = src32 + static_cast<size_t>(offY + ly) * static_cast<size_t>(vfbStride32) + offX;
                for (int lx = 0; lx < copyW; ++lx) {
                    drow[lx] = srow[lx] | 0xFF000000u;
                }
                for (int lx = copyW; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
            for (int ly = copyH; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
        }
    }

    compositeAndPresentLocked(comp, true);
    g_vfbPresentedSeq.fetch_add(1u, std::memory_order_release);
}

void presentVirtualFbToHostShm() {
    if (!g_shmMap || !g_hdr || !g_vfbMap || g_vfbSize == 0) return;

    uint32_t physW = g_vfbVar.xres;
    uint32_t physH = g_vfbVar.yres;
    uint32_t lineLen = g_vfbFix.line_length;
    uint32_t yOff = g_vfbVar.yoffset;
    if (lineLen < 4 || physW == 0 || physH == 0) return;
    if (static_cast<size_t>(yOff + physH) * static_cast<size_t>(lineLen) > g_vfbSize) {
        yOff = 0;
    }

    const uint8_t *srcBase = g_vfbMap + static_cast<size_t>(yOff) * static_cast<size_t>(lineLen);
    presentRotatedOrLinearBufferToHostShm(srcBase, physW, physH, lineLen, g_vfbVar.bits_per_pixel == 16);
}

void presentVirtualDrmFbToHostShm(uint32_t fbId) {
    if (fbId == 0) return;
    g_vdrmLatestFbId.store(fbId, std::memory_order_release);
    if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
        g_hdr && __atomic_load_n(&g_hdr->bootDone, __ATOMIC_ACQUIRE) != 0) {
        g_vdrmPendingWhileHidden.store(true, std::memory_order_release);
        if (__atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
            setSidecarChoreographerPaused(true);
        }
        return;
    }
    const uint8_t *srcMap = nullptr;
    uint32_t w = 0, h = 0, pitch = 0, fourcc = 0;
    uint64_t mapSize = 0;
    {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        auto fit = g_vdrmFbs.find(fbId);
        if (fit == g_vdrmFbs.end()) return;
        auto dit = g_vdrmDumbBufs.find(fit->second.handle);
        if (dit == g_vdrmDumbBufs.end() || !dit->second.map) return;
        g_vdrmCurrentFbId = fbId;
        srcMap = dit->second.map;
        mapSize = dit->second.size;
        w = fit->second.width ? fit->second.width : dit->second.width;
        h = fit->second.height ? fit->second.height : dit->second.height;
        pitch = fit->second.pitch ? fit->second.pitch : dit->second.pitch;
        fourcc = fit->second.fourcc;
    }
    if (!srcMap || w == 0 || h == 0 || pitch == 0) return;
    if (static_cast<uint64_t>(pitch) * static_cast<uint64_t>(h) > mapSize) return;
    const bool is16 = (fourcc == 0x36314752u); // RG16 / RGB565
    presentRotatedOrLinearBufferToHostShm(srcMap, w, h, pitch, is16);
    if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
        setSidecarChoreographerPaused(true);
    }
}

bool isVirtualFbPath(const char *path) {
    if (!path || !path[0]) return false;
    return std::strcmp(path, "/dev/fb0") == 0 || std::strcmp(path, "/dev/graphics/fb0") == 0;
}

bool isVirtualDrmPath(const char *path) {
    if (!path || !path[0]) return false;
    if (std::strcmp(path, g_drmDevPath) == 0) return true;
    if (g_drmRealPath[0] && std::strcmp(path, g_drmRealPath) == 0) return true;
    char resolved[PATH_MAX] = {};
    if (::realpath(path, resolved)) {
        if (std::strcmp(resolved, g_drmDevPath) == 0) return true;
        if (g_drmRealPath[0] && std::strcmp(resolved, g_drmRealPath) == 0) return true;
    }
    return false;
}

bool isVirtualDrmFd(int fd) {
    if (fd < 0) return false;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    return g_vdrmFds.count(fd) > 0;
}

void registerVirtualDrmAlloc(void *p) {
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    g_virtualDrmAllocs.insert(p);
}

bool takeVirtualDrmAlloc(void *p) {
    if (!p) return false;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    return g_virtualDrmAllocs.erase(p) > 0;
}

void fillVirtualModeInfo(OfDrmModeInfo &m) {
    std::memset(&m, 0, sizeof(m));
    const uint16_t w = static_cast<uint16_t>(g_vdrmPhysW);
    const uint16_t h = static_cast<uint16_t>(g_vdrmPhysH);
    m.clock = 18000;
    m.hdisplay = w;
    m.hsync_start = static_cast<uint16_t>(w + 10);
    m.hsync_end = static_cast<uint16_t>(w + 20);
    m.htotal = static_cast<uint16_t>(w + 40);
    m.vdisplay = h;
    m.vsync_start = static_cast<uint16_t>(h + 4);
    m.vsync_end = static_cast<uint16_t>(h + 8);
    m.vtotal = static_cast<uint16_t>(h + 16);
    m.vrefresh = 60;
    m.flags = 0;
    m.type = 0x48; // DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED
    std::snprintf(m.name, sizeof(m.name), "%ux%u", g_vdrmPhysW, g_vdrmPhysH);
}

int handleVirtualDrmIoctl(unsigned long request, void *argPtr) {
    const unsigned long req32 = request & 0xFFFFFFFFUL;
    const unsigned long cmdVersion = static_cast<unsigned long>(DRM_IOWR(0x00, OfDrmVersion)) & 0xFFFFFFFFUL;
    const unsigned long cmdGetUnique = static_cast<unsigned long>(DRM_IOWR(0x01, OfDrmUnique)) & 0xFFFFFFFFUL;
    const unsigned long cmdGemClose = static_cast<unsigned long>(DRM_IOW(0x09, OfDrmGemClose)) & 0xFFFFFFFFUL;
    const unsigned long cmdGetCap = static_cast<unsigned long>(DRM_IOWR(0x0C, OfDrmGetCap)) & 0xFFFFFFFFUL;
    const unsigned long cmdSetClientCap = static_cast<unsigned long>(DRM_IOW(0x0D, OfDrmSetClientCap)) & 0xFFFFFFFFUL;
    const unsigned long cmdCreateDumb = static_cast<unsigned long>(DRM_IOWR(0xB2, OfDrmModeCreateDumb)) & 0xFFFFFFFFUL;
    const unsigned long cmdMapDumb = static_cast<unsigned long>(DRM_IOWR(0xB3, OfDrmModeMapDumb)) & 0xFFFFFFFFUL;
    const unsigned long cmdDestroyDumb = static_cast<unsigned long>(DRM_IOWR(0xB4, OfDrmModeDestroyDumb)) & 0xFFFFFFFFUL;

    auto copyDrmField = [](char *dst, size_t &dstLen, const char *src) {
        const size_t slen = std::strlen(src);
        if (dst && dstLen > 0) {
            const size_t n = std::min(dstLen, slen);
            if (n > 0) std::memcpy(dst, src, n);
            if (dstLen > n) dst[n] = '\0';
        }
        dstLen = slen;
    };

    if (req32 == cmdVersion && argPtr) {
        auto *v = static_cast<OfDrmVersion *>(argPtr);
        v->version_major = 1;
        v->version_minor = 0;
        v->version_patchlevel = 0;
        copyDrmField(v->name, v->name_len, "rockchip");
        copyDrmField(v->date, v->date_len, "20140818");
        copyDrmField(v->desc, v->desc_len, "OpenFalcon Virtual Rockchip DRM");
        return 0;
    }
    if (req32 == cmdGetUnique && argPtr) {
        auto *u = static_cast<OfDrmUnique *>(argPtr);
        copyDrmField(u->unique, u->unique_len, "platform:display-subsystem");
        return 0;
    }
    if (req32 == cmdGemClose) {
        return 0;
    }

    if (req32 == cmdGetCap && argPtr) {
        auto *cap = static_cast<OfDrmGetCap *>(argPtr);
        cap->value = 1;
        return 0;
    }
    if (req32 == cmdSetClientCap) {
        return 0;
    }
    if (req32 == cmdCreateDumb && argPtr && g_vdrmMemfd >= 0) {
        auto *cd = static_cast<OfDrmModeCreateDumb *>(argPtr);
        const uint32_t bpp = cd->bpp ? cd->bpp : 32u;
        const uint32_t bytesPerPx = (bpp + 7u) / 8u;
        const uint32_t pitch = cd->width * bytesPerPx;
        const uint64_t rawSize = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(cd->height);
        const uint64_t alignedSize = (rawSize + 4095ULL) & ~4095ULL;
        if (alignedSize == 0) {
            errno = EINVAL;
            return -1;
        }
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        const uint64_t offset = g_vdrmNextOffset;
        if (::ftruncate(g_vdrmMemfd, static_cast<off_t>(offset + alignedSize)) != 0) {
            return -1;
        }
        void *mapped = ::mmap(nullptr, static_cast<size_t>(alignedSize),
                              PROT_READ | PROT_WRITE, MAP_SHARED, g_vdrmMemfd,
                              static_cast<off_t>(offset));
        if (mapped == MAP_FAILED) {
            return -1;
        }
        std::memset(mapped, 0, static_cast<size_t>(alignedSize));
        const uint32_t handle = g_vdrmNextHandle++;
        g_vdrmNextOffset = offset + alignedSize;

        VirtualDrmDumbBuf db;
        db.handle = handle;
        db.width = cd->width;
        db.height = cd->height;
        db.bpp = bpp;
        db.pitch = pitch;
        db.offset = offset;
        db.size = alignedSize;
        db.map = static_cast<uint8_t *>(mapped);
        g_vdrmDumbBufs[handle] = db;

        cd->handle = handle;
        cd->pitch = pitch;
        cd->size = rawSize;
        return 0;
    }
    if (req32 == cmdMapDumb && argPtr) {
        auto *md = static_cast<OfDrmModeMapDumb *>(argPtr);
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        auto it = g_vdrmDumbBufs.find(md->handle);
        if (it == g_vdrmDumbBufs.end()) {
            errno = ENOENT;
            return -1;
        }
        md->pad = 0;
        md->offset = it->second.offset;
        return 0;
    }
    if (req32 == cmdDestroyDumb && argPtr) {
        auto *dd = static_cast<OfDrmModeDestroyDumb *>(argPtr);
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        auto it = g_vdrmDumbBufs.find(dd->handle);
        if (it != g_vdrmDumbBufs.end()) {
            if (it->second.map && it->second.size > 0) {
                ::munmap(it->second.map, static_cast<size_t>(it->second.size));
            }
            g_vdrmDumbBufs.erase(it);
        }
        return 0;
    }
    return 0;
}

bool isVirtualInputPath(const char *path) {
    if (!path || !path[0]) return false;
    return std::strncmp(path, "/dev/input/", 11) == 0 || std::strcmp(path, "/dev/input") == 0;
}

bool isTouchscreenPath(const char *path) {
    if (!path || !path[0]) return false;
    if (g_touchDevPath[0] && std::strcmp(path, g_touchDevPath) == 0) return true;
    if (g_touchRealPath[0] && std::strcmp(path, g_touchRealPath) == 0) return true;
    char resolved[PATH_MAX] = {};
    if (::realpath(path, resolved)) {
        if (g_touchRealPath[0] && std::strcmp(resolved, g_touchRealPath) == 0) return true;
        if (g_touchDevPath[0] && std::strcmp(resolved, g_touchDevPath) == 0) return true;
    }
    return std::strstr(path, "i2c-event") != nullptr ||
           std::strstr(path, "touch") != nullptr ||
           std::strstr(path, "sitronix") != nullptr ||
           std::strstr(path, "hyn_ts") != nullptr ||
           std::strstr(path, "axs_ts") != nullptr ||
           std::strstr(path, "ts_spi") != nullptr;
}

bool hasSecondaryVfbOpen() {
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    return !g_secondaryVfbFds.empty();
}

uint64_t sampleVfbPageHash() {
    if (!g_vfbMap || g_vfbSize == 0 || g_vfbVar.yres == 0 || g_vfbFix.line_length < 4) return 0;
    uint32_t yOff = g_vfbVar.yoffset;
    if (static_cast<size_t>(yOff + g_vfbVar.yres) * static_cast<size_t>(g_vfbFix.line_length) > g_vfbSize) {
        yOff = 0;
    }
    const size_t base = static_cast<size_t>(yOff) * static_cast<size_t>(g_vfbFix.line_length);
    const size_t pageBytes = static_cast<size_t>(g_vfbVar.yres) * static_cast<size_t>(g_vfbFix.line_length);
    const size_t wordCount = std::min(pageBytes, g_vfbSize - base) / 4;
    if (wordCount == 0) return 0;
    const uint32_t *p = reinterpret_cast<const uint32_t *>(g_vfbMap + base);
    const size_t step = std::max<size_t>(1, wordCount / 96);
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < wordCount; i += step) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

void writeSecondaryEvdevTouch(uint32_t phase, float lx, float ly, int64_t tsMs) {
    std::vector<int> writeFds;
    {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        for (const auto &kv : g_virtualInputFds) {
            if (kv.second.isSecondaryTouch && kv.second.writeFd >= 0) {
                writeFds.push_back(kv.second.writeFd);
            }
        }
    }
    if (writeFds.empty()) return;

    const int lw = (g_hdr && g_hdr->width > 0) ? static_cast<int>(g_hdr->width) : 800;
    const int lh = (g_hdr && g_hdr->height > 0) ? static_cast<int>(g_hdr->height) : 254;
    const int tpDir = ((g_tpDirection % 360) + 360) % 360;
    int rx = 0;
    int ry = 0;
    if (tpDir == 270) {
        rx = g_tpXOffset + static_cast<int>(ly);
        ry = g_tpYOffset + std::max(0, (lw - 1) - static_cast<int>(lx));
    } else if (tpDir == 90) {
        rx = g_tpXOffset + std::max(0, (lh - 1) - static_cast<int>(ly));
        ry = g_tpYOffset + static_cast<int>(lx);
    } else if (tpDir == 180) {
        rx = g_tpXOffset + std::max(0, (lw - 1) - static_cast<int>(lx));
        ry = g_tpYOffset + std::max(0, (lh - 1) - static_cast<int>(ly));
    } else {
        rx = g_tpXOffset + static_cast<int>(lx);
        ry = g_tpYOffset + static_cast<int>(ly);
    }

    struct input_event evs[8]{};
    int cnt = 0;
    const int64_t effMs = (tsMs > 0) ? tsMs : monotonicMs64();
    auto pushEv = [&](uint16_t type, uint16_t code, int32_t val) {
        if (cnt >= 8) return;
        evs[cnt].time.tv_sec = static_cast<long>(effMs / 1000LL);
        evs[cnt].time.tv_usec = static_cast<long>((effMs % 1000LL) * 1000LL);
        evs[cnt].type = type;
        evs[cnt].code = code;
        evs[cnt].value = val;
        ++cnt;
    };

    pushEv(EV_ABS, ABS_MT_SLOT, 0);
    if (phase == 0 || phase == 1) {
        if (phase == 0) {
            pushEv(EV_ABS, ABS_MT_TRACKING_ID, 1);
            pushEv(EV_KEY, BTN_TOUCH, 1);
        }
        pushEv(EV_ABS, ABS_MT_POSITION_X, rx);
        pushEv(EV_ABS, ABS_MT_POSITION_Y, ry);
        pushEv(EV_ABS, ABS_X, rx);
        pushEv(EV_ABS, ABS_Y, ry);
    } else {
        pushEv(EV_ABS, ABS_MT_TRACKING_ID, -1);
        pushEv(EV_KEY, BTN_TOUCH, 0);
    }
    pushEv(EV_SYN, SYN_REPORT, 0);

    const size_t bytes = static_cast<size_t>(cnt) * sizeof(struct input_event);
    for (int wfd : writeFds) {
        (void)::write(wfd, evs, bytes);
    }
}

void *fbdevSidecarLoopThread(void * /*arg*/) {
    uint64_t lastHash = 0;
    bool hasHash = false;
    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        struct pollfd pfd{g_ipcFd, POLLIN, 0};
        int prc = ::poll(&pfd, 1, 30);
        if (prc > 0) {
            onHostIpcReadable(g_ipcFd, static_cast<uint32_t>(pfd.revents), nullptr);
        }
        openfalcon::StockOcrVoiceBridge::instance().tick(monotonicMs64());
        if (g_displayMode == SidecarDisplayMode::FbdevEvdev &&
            __atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) && hasSecondaryVfbOpen()) {
            uint64_t h = sampleVfbPageHash();
            if (!hasHash || h != lastHash) {
                lastHash = h;
                hasHash = true;
                presentVirtualFbToHostShm();
            }
        }
    }
    return nullptr;
}

int openVirtualSidecarDevice(const char *pathname, int flags) {
    if (!pathname || !pathname[0] || !isSidecarOwner() || g_displayMode == SidecarDisplayMode::Wayland) return -2;
    if (g_displayMode == SidecarDisplayMode::DrmEvdev && isVirtualDrmPath(pathname) && g_vdrmMemfd >= 0) {
        int dupFd = ::fcntl(g_vdrmMemfd, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
        if (dupFd < 0) return -1;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        g_vdrmFds.insert(dupFd);
        return dupFd;
    }
    if (g_displayMode == SidecarDisplayMode::FbdevEvdev && isVirtualFbPath(pathname) && g_vfbMemfd >= 0) {
        int dupFd = ::fcntl(g_vfbMemfd, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
        if (dupFd < 0) return -1;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        if (g_primaryVfbFd < 0) {
            g_primaryVfbFd = dupFd;
        } else {
            g_secondaryVfbFds.insert(dupFd);
        }
        g_vfbFds.insert(dupFd);
        return dupFd;
    }
    if (isVirtualInputPath(pathname)) {
        if (std::strncmp(pathname, "/dev/input/mouse", 16) == 0) {
            errno = ENOENT;
            return -1;
        }
        int pfd[2] = {-1, -1};
        if (::pipe(pfd) != 0) {
            return -1;
        }
        if (flags & O_CLOEXEC) (void)::fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        if (flags & O_NONBLOCK) (void)::fcntl(pfd[0], F_SETFL, O_NONBLOCK);
        (void)::fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(pfd[1], F_SETFL, O_NONBLOCK);

        const bool isTouch = isTouchscreenPath(pathname);
        VirtualInputFdInfo info;
        info.writeFd = pfd[1];
        info.isTouch = isTouch;
        {
            std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
            if (isTouch) {
                info.isSecondaryTouch = g_primaryTouchSeen;
                g_primaryTouchSeen = true;
            }
            g_virtualInputFds[pfd[0]] = info;
        }
        return pfd[0];
    }
    return -2;
}


int closeVirtualSidecarFd(int fd) {
    int writeFdToClose = -1;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    g_vdrmFds.erase(fd);
    if (g_vfbFds.erase(fd) > 0) {
        if (g_primaryVfbFd == fd) g_primaryVfbFd = -1;
        g_secondaryVfbFds.erase(fd);
    }
    auto it = g_virtualInputFds.find(fd);
    if (it != g_virtualInputFds.end()) {
        writeFdToClose = it->second.writeFd;
        g_virtualInputFds.erase(it);
    }
    return writeFdToClose;
}

int handleVirtualFbEvdevIoctl(int fd, unsigned long request, void *argPtr) {
        if (g_displayMode != SidecarDisplayMode::Wayland) {
            bool isVfb = false;
            bool isVdrm = false;
            bool isVirtIn = false;
            bool isTouchIn = false;
            {
                std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
                isVfb = (g_vfbFds.count(fd) > 0);
                isVdrm = (g_vdrmFds.count(fd) > 0);
                auto itIn = g_virtualInputFds.find(fd);
                if (itIn != g_virtualInputFds.end()) {
                    isVirtIn = true;
                    isTouchIn = itIn->second.isTouch;
                }
            }
            if (isVdrm) {
                return handleVirtualDrmIoctl(request, argPtr);
            }
            if (isVfb) {
                switch (request) {
                    case FBIOGET_FSCREENINFO:
                        if (argPtr) {
                            std::memcpy(argPtr, &g_vfbFix, sizeof(g_vfbFix));
                        }
                        return 0;
                    case FBIOGET_VSCREENINFO:
                        if (argPtr) {
                            std::memcpy(argPtr, &g_vfbVar, sizeof(g_vfbVar));
                        }
                        return 0;
                    case FBIOPUT_VSCREENINFO:
                        if (argPtr) {
                            const auto *reqVar = static_cast<const struct fb_var_screeninfo *>(argPtr);
                            uint32_t maxY = (g_vfbVar.yres_virtual > g_vfbVar.yres)
                                                ? (g_vfbVar.yres_virtual - g_vfbVar.yres)
                                                : 0;
                            g_vfbVar.yoffset = std::min(reqVar->yoffset, maxY);
                            presentVirtualFbToHostShm();
                        }
                        return 0;
                    case FBIOPAN_DISPLAY:
                        if (argPtr) {
                            const auto *reqVar = static_cast<const struct fb_var_screeninfo *>(argPtr);
                            uint32_t maxY = (g_vfbVar.yres_virtual > g_vfbVar.yres)
                                                ? (g_vfbVar.yres_virtual - g_vfbVar.yres)
                                                : 0;
                            g_vfbVar.yoffset = std::min(reqVar->yoffset, maxY);
                            presentVirtualFbToHostShm();
                        }
                        return 0;
                    case FBIO_WAITFORVSYNC:
                        ::usleep(__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) ? 8000 : 25000);
                        return 0;
                    case FBIOBLANK:
                        return 0;
                    default:
                        return 0;
                }
            }
            if (isVirtIn && _IOC_TYPE(request) == 'E') {
                if (request != static_cast<unsigned long>(EVIOCGRAB)) {
                    const unsigned long nr = _IOC_NR(request);
                    const unsigned long sz = _IOC_SIZE(request);
                    if (nr == 0x01 && argPtr) { // EVIOCGVERSION
                        *static_cast<int *>(argPtr) = 0x010001;
                        return 0;
                    }
                    if (nr == 0x02 && argPtr && isTouchIn && g_cachedTouchCaps.valid) { // EVIOCGID
                        std::memcpy(argPtr, &g_cachedTouchCaps.id,
                                    std::min<size_t>(sz, sizeof(g_cachedTouchCaps.id)));
                        return 0;
                    }
                    if (nr == 0x06 && argPtr && sz > 0) { // EVIOCGNAME
                        const char *nm = (isTouchIn && g_cachedTouchCaps.valid)
                                             ? g_cachedTouchCaps.name
                                             : "OpenFalcon Virtual Input";
                        std::snprintf(static_cast<char *>(argPtr), sz, "%s", nm);
                        return static_cast<int>(std::min<size_t>(sz, std::strlen(static_cast<char *>(argPtr)) + 1));
                    }
                    if (nr >= 0x20 && nr < 0x40 && argPtr && sz > 0) { // EVIOCGBIT
                        std::memset(argPtr, 0, sz);
                        if (isTouchIn && g_cachedTouchCaps.valid) {
                            const unsigned long ev = nr - 0x20;
                            if (ev == 0) {
                                std::memcpy(argPtr, g_cachedTouchCaps.evBits,
                                            std::min<size_t>(sz, sizeof(g_cachedTouchCaps.evBits)));
                            } else if (ev == EV_KEY) {
                                std::memcpy(argPtr, g_cachedTouchCaps.keyBits,
                                            std::min<size_t>(sz, sizeof(g_cachedTouchCaps.keyBits)));
                            } else if (ev == EV_ABS) {
                                std::memcpy(argPtr, g_cachedTouchCaps.absBits,
                                            std::min<size_t>(sz, sizeof(g_cachedTouchCaps.absBits)));
                            }
                        }
                        return static_cast<int>(sz);
                    }
                    if (nr >= 0x40 && nr < 0x80 && argPtr) { // EVIOCGABS
                        const unsigned long code = nr - 0x40;
                        if (isTouchIn && g_cachedTouchCaps.valid && code < ABS_CNT) {
                            std::memcpy(argPtr, &g_cachedTouchCaps.absInfo[code],
                                        sizeof(struct input_absinfo));
                        } else {
                            std::memset(argPtr, 0, sizeof(struct input_absinfo));
                        }
                        return 0;
                    }
                    return 0;
                }
            }
        }

    return -2;
}

void cleanupVirtualDisplayOnFini() {
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    for (auto &kv : g_virtualInputFds) {
        if (kv.second.writeFd >= 0) ::close(kv.second.writeFd);
    }
    g_virtualInputFds.clear();
    g_vfbFds.clear();
    g_secondaryVfbFds.clear();
    g_vdrmFds.clear();
    for (auto &kv : g_vdrmDumbBufs) {
        if (kv.second.map && kv.second.size > 0) {
            ::munmap(kv.second.map, static_cast<size_t>(kv.second.size));
        }
    }
    g_vdrmDumbBufs.clear();
    g_vdrmFbs.clear();
}

} // namespace openfalcon::sidecar_internal

// --- Virtual DRM (KMS Dumb Buffer) Interpositions for DRMNativeWindow (e.g. X7P) ---

namespace {

bool shouldInterposeDrm(int fd) {
    return isSidecarOwner() && g_displayMode == SidecarDisplayMode::DrmEvdev && isVirtualDrmFd(fd);
}

template <typename T>
T *allocZeroed(size_t count = 1) {
    return static_cast<T *>(std::calloc(count, sizeof(T)));
}

} // namespace

extern "C" int drmIoctl(int fd, unsigned long request, void *arg) {
    if (shouldInterposeDrm(fd)) {
        return handleVirtualDrmIoctl(request, arg);
    }
    using Fn = int (*)(int, unsigned long, void *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmIoctl"));
    if (orig) return orig(fd, request, arg);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    if (shouldInterposeDrm(fd)) {
        (void)capability;
        if (value) *value = 1;
        return 0;
    }
    using Fn = int (*)(int, uint64_t, uint64_t *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmGetCap"));
    if (orig) return orig(fd, capability, value);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmSetClientCap(int fd, uint64_t capability, uint64_t value) {
    if (shouldInterposeDrm(fd)) {
        (void)capability;
        (void)value;
        return 0;
    }
    using Fn = int (*)(int, uint64_t, uint64_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmSetClientCap"));
    if (orig) return orig(fd, capability, value);
    errno = ENOSYS;
    return -1;
}

extern "C" OfDrmModeRes *drmModeGetResources(int fd) {
    if (shouldInterposeDrm(fd)) {
        auto *res = allocZeroed<OfDrmModeRes>();
        if (!res) return nullptr;
        res->count_crtcs = 1;
        res->crtcs = allocZeroed<uint32_t>(1);
        res->crtcs[0] = kVirtDrmCrtcId;
        res->count_connectors = 1;
        res->connectors = allocZeroed<uint32_t>(1);
        res->connectors[0] = kVirtDrmConnId;
        res->count_encoders = 1;
        res->encoders = allocZeroed<uint32_t>(1);
        res->encoders[0] = kVirtDrmEncId;
        res->min_width = 0;
        res->max_width = 4096;
        res->min_height = 0;
        res->max_height = 4096;
        registerVirtualDrmAlloc(res);
        return res;
    }
    using Fn = OfDrmModeRes *(*)(int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetResources"));
    return orig ? orig(fd) : nullptr;
}

extern "C" void drmModeFreeResources(OfDrmModeRes *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->fbs);
        std::free(ptr->crtcs);
        std::free(ptr->connectors);
        std::free(ptr->encoders);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeRes *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeResources"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeConnector *drmModeGetConnector(int fd, uint32_t connectorId) {
    if (shouldInterposeDrm(fd)) {
        (void)connectorId;
        auto *conn = allocZeroed<OfDrmModeConnector>();
        if (!conn) return nullptr;
        conn->connector_id = kVirtDrmConnId;
        conn->encoder_id = kVirtDrmEncId;
        conn->connector_type = 16; // DRM_MODE_CONNECTOR_DSI
        conn->connector_type_id = 1;
        conn->connection = 1; // DRM_MODE_CONNECTED
        conn->mmWidth = 30;
        conn->mmHeight = 100;
        conn->subpixel = 1;
        conn->count_modes = 1;
        conn->modes = allocZeroed<OfDrmModeInfo>(1);
        fillVirtualModeInfo(conn->modes[0]);
        conn->count_encoders = 1;
        conn->encoders = allocZeroed<uint32_t>(1);
        conn->encoders[0] = kVirtDrmEncId;
        registerVirtualDrmAlloc(conn);
        return conn;
    }
    using Fn = OfDrmModeConnector *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetConnector"));
    return orig ? orig(fd, connectorId) : nullptr;
}

extern "C" void drmModeFreeConnector(OfDrmModeConnector *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->modes);
        std::free(ptr->props);
        std::free(ptr->prop_values);
        std::free(ptr->encoders);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeConnector *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeConnector"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeEncoder *drmModeGetEncoder(int fd, uint32_t encoder_id) {
    if (shouldInterposeDrm(fd)) {
        (void)encoder_id;
        auto *enc = allocZeroed<OfDrmModeEncoder>();
        if (!enc) return nullptr;
        enc->encoder_id = kVirtDrmEncId;
        enc->encoder_type = 5; // DRM_MODE_ENCODER_DSI
        enc->crtc_id = kVirtDrmCrtcId;
        enc->possible_crtcs = 1;
        enc->possible_clones = 1;
        registerVirtualDrmAlloc(enc);
        return enc;
    }
    using Fn = OfDrmModeEncoder *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetEncoder"));
    return orig ? orig(fd, encoder_id) : nullptr;
}

extern "C" void drmModeFreeEncoder(OfDrmModeEncoder *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeEncoder *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeEncoder"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeCrtc *drmModeGetCrtc(int fd, uint32_t crtcId) {
    if (shouldInterposeDrm(fd)) {
        (void)crtcId;
        auto *crtc = allocZeroed<OfDrmModeCrtc>();
        if (!crtc) return nullptr;
        crtc->crtc_id = kVirtDrmCrtcId;
        {
            std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
            crtc->buffer_id = g_vdrmCurrentFbId;
        }
        crtc->width = g_vdrmPhysW;
        crtc->height = g_vdrmPhysH;
        crtc->mode_valid = 1;
        fillVirtualModeInfo(crtc->mode);
        registerVirtualDrmAlloc(crtc);
        return crtc;
    }
    using Fn = OfDrmModeCrtc *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetCrtc"));
    return orig ? orig(fd, crtcId) : nullptr;
}

extern "C" void drmModeFreeCrtc(OfDrmModeCrtc *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeCrtc *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeCrtc"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModePlaneRes *drmModeGetPlaneResources(int fd) {
    if (shouldInterposeDrm(fd)) {
        auto *pr = allocZeroed<OfDrmModePlaneRes>();
        if (!pr) return nullptr;
        pr->count_planes = 1;
        pr->planes = allocZeroed<uint32_t>(1);
        pr->planes[0] = kVirtDrmPlaneId;
        registerVirtualDrmAlloc(pr);
        return pr;
    }
    using Fn = OfDrmModePlaneRes *(*)(int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetPlaneResources"));
    return orig ? orig(fd) : nullptr;
}

extern "C" void drmModeFreePlaneResources(OfDrmModePlaneRes *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->planes);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModePlaneRes *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreePlaneResources"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModePlane *drmModeGetPlane(int fd, uint32_t plane_id) {
    if (shouldInterposeDrm(fd)) {
        (void)plane_id;
        auto *pl = allocZeroed<OfDrmModePlane>();
        if (!pl) return nullptr;
        pl->count_formats = 2;
        pl->formats = allocZeroed<uint32_t>(2);
        pl->formats[0] = 0x34325241u; // AR24
        pl->formats[1] = 0x36314752u; // RG16
        pl->plane_id = kVirtDrmPlaneId;
        pl->crtc_id = kVirtDrmCrtcId;
        pl->possible_crtcs = 1;
        registerVirtualDrmAlloc(pl);
        return pl;
    }
    using Fn = OfDrmModePlane *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetPlane"));
    return orig ? orig(fd, plane_id) : nullptr;
}

extern "C" void drmModeFreePlane(OfDrmModePlane *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->formats);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModePlane *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreePlane"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeObjectProperties *drmModeObjectGetProperties(int fd,
                                                                 uint32_t object_id,
                                                                 uint32_t object_type) {
    if (shouldInterposeDrm(fd)) {
        (void)object_id;
        (void)object_type;
        auto *ops = allocZeroed<OfDrmModeObjectProperties>();
        if (!ops) return nullptr;
        ops->count_props = 2;
        ops->props = allocZeroed<uint32_t>(2);
        ops->prop_values = allocZeroed<uint64_t>(2);
        ops->props[0] = kVirtDrmPropTypeId;
        ops->prop_values[0] = 1; // DRM_PLANE_TYPE_PRIMARY
        ops->props[1] = kVirtDrmPropZposId;
        ops->prop_values[1] = 1;
        registerVirtualDrmAlloc(ops);
        return ops;
    }
    using Fn = OfDrmModeObjectProperties *(*)(int, uint32_t, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeObjectGetProperties"));
    return orig ? orig(fd, object_id, object_type) : nullptr;
}

extern "C" void drmModeFreeObjectProperties(OfDrmModeObjectProperties *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->props);
        std::free(ptr->prop_values);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeObjectProperties *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeObjectProperties"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModePropertyRes *drmModeGetProperty(int fd, uint32_t propertyId) {
    if (shouldInterposeDrm(fd)) {
        auto *prop = allocZeroed<OfDrmModePropertyRes>();
        if (!prop) return nullptr;
        prop->prop_id = propertyId;
        prop->flags = 2; // DRM_MODE_PROP_RANGE
        if (propertyId == kVirtDrmPropTypeId) {
            std::snprintf(prop->name, sizeof(prop->name), "type");
        } else {
            std::snprintf(prop->name, sizeof(prop->name), "zpos");
        }
        prop->count_values = 2;
        prop->values = allocZeroed<uint64_t>(2);
        prop->values[0] = 0;
        prop->values[1] = 7;
        registerVirtualDrmAlloc(prop);
        return prop;
    }
    using Fn = OfDrmModePropertyRes *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetProperty"));
    return orig ? orig(fd, propertyId) : nullptr;
}

extern "C" void drmModeFreeProperty(OfDrmModePropertyRes *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->values);
        std::free(ptr->enums);
        std::free(ptr->blob_ids);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModePropertyRes *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeProperty"));
    if (orig) orig(ptr);
}

extern "C" void drmModeFreeModeInfo(OfDrmModeInfo *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeInfo *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeModeInfo"));
    if (orig) orig(ptr);
}

extern "C" int drmModeObjectSetProperty(int fd,
                                        uint32_t object_id,
                                        uint32_t object_type,
                                        uint32_t property_id,
                                        uint64_t value) {
    if (shouldInterposeDrm(fd)) {
        (void)object_id;
        (void)object_type;
        (void)property_id;
        (void)value;
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, uint64_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeObjectSetProperty"));
    if (orig) return orig(fd, object_id, object_type, property_id, value);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeCreatePropertyBlob(int fd, const void *data, size_t size, uint32_t *id) {
    if (shouldInterposeDrm(fd)) {
        (void)data;
        (void)size;
        if (id) *id = 1;
        return 0;
    }
    using Fn = int (*)(int, const void *, size_t, uint32_t *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeCreatePropertyBlob"));
    if (orig) return orig(fd, data, size, id);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeDestroyPropertyBlob(int fd, uint32_t id) {
    if (shouldInterposeDrm(fd)) {
        (void)id;
        return 0;
    }
    using Fn = int (*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeDestroyPropertyBlob"));
    if (orig) return orig(fd, id);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeAddFB(int fd,
                            uint32_t width,
                            uint32_t height,
                            uint8_t depth,
                            uint8_t bpp,
                            uint32_t pitch,
                            uint32_t bo_handle,
                            uint32_t *buf_id) {
    if (shouldInterposeDrm(fd)) {
        (void)depth;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        const uint32_t fbId = g_vdrmNextFbId++;
        VirtualDrmFb fb;
        fb.fbId = fbId;
        fb.handle = bo_handle;
        fb.width = width;
        fb.height = height;
        fb.pitch = pitch;
        fb.fourcc = (bpp == 16) ? 0x36314752u : 0x34325241u;
        g_vdrmFbs[fbId] = fb;
        if (buf_id) *buf_id = fbId;
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeAddFB"));
    if (orig) return orig(fd, width, height, depth, bpp, pitch, bo_handle, buf_id);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeAddFB2(int fd,
                             uint32_t width,
                             uint32_t height,
                             uint32_t pixel_format,
                             const uint32_t bo_handles[4],
                             const uint32_t pitches[4],
                             const uint32_t offsets[4],
                             uint32_t *buf_id,
                             uint32_t flags) {
    if (shouldInterposeDrm(fd)) {
        (void)offsets;
        (void)flags;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        const uint32_t fbId = g_vdrmNextFbId++;
        VirtualDrmFb fb;
        fb.fbId = fbId;
        fb.handle = bo_handles ? bo_handles[0] : 0;
        fb.width = width;
        fb.height = height;
        fb.pitch = pitches ? pitches[0] : 0;
        fb.fourcc = pixel_format;
        g_vdrmFbs[fbId] = fb;
        if (buf_id) *buf_id = fbId;
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, const uint32_t[4],
                       const uint32_t[4], const uint32_t[4], uint32_t *, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeAddFB2"));
    if (orig) return orig(fd, width, height, pixel_format, bo_handles, pitches, offsets, buf_id, flags);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeRmFB(int fd, uint32_t bufferId) {
    if (shouldInterposeDrm(fd)) {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        g_vdrmFbs.erase(bufferId);
        return 0;
    }
    using Fn = int (*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeRmFB"));
    if (orig) return orig(fd, bufferId);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeSetCrtc(int fd,
                              uint32_t crtcId,
                              uint32_t bufferId,
                              uint32_t x,
                              uint32_t y,
                              uint32_t *connectors,
                              int count,
                              void *mode) {
    if (shouldInterposeDrm(fd)) {
        (void)crtcId;
        (void)x;
        (void)y;
        (void)connectors;
        (void)count;
        (void)mode;
        if (bufferId != 0 && !g_vdrmPlaneActive.load(std::memory_order_acquire)) {
            presentVirtualDrmFbToHostShm(bufferId);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *, int, void *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeSetCrtc"));
    if (orig) return orig(fd, crtcId, bufferId, x, y, connectors, count, mode);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeSetPlane(int fd,
                               uint32_t plane_id,
                               uint32_t crtc_id,
                               uint32_t fb_id,
                               uint32_t flags,
                               int32_t crtc_x,
                               int32_t crtc_y,
                               uint32_t crtc_w,
                               uint32_t crtc_h,
                               uint32_t src_x,
                               uint32_t src_y,
                               uint32_t src_w,
                               uint32_t src_h) {
    if (shouldInterposeDrm(fd)) {
        (void)plane_id;
        (void)crtc_id;
        (void)flags;
        (void)crtc_x;
        (void)crtc_y;
        (void)crtc_w;
        (void)crtc_h;
        (void)src_x;
        (void)src_y;
        (void)src_w;
        (void)src_h;
        if (fb_id != 0) {
            g_vdrmPlaneActive.store(true, std::memory_order_release);
            presentVirtualDrmFbToHostShm(fb_id);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, uint32_t,
                       int32_t, int32_t, uint32_t, uint32_t,
                       uint32_t, uint32_t, uint32_t, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeSetPlane"));
    if (orig) return orig(fd, plane_id, crtc_id, fb_id, flags,
                          crtc_x, crtc_y, crtc_w, crtc_h,
                          src_x, src_y, src_w, src_h);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModePageFlip(int fd, uint32_t crtc_id, uint32_t fb_id, uint32_t flags, void *user_data) {
    if (shouldInterposeDrm(fd)) {
        (void)crtc_id;
        (void)flags;
        (void)user_data;
        if (fb_id != 0) {
            presentVirtualDrmFbToHostShm(fb_id);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, void *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModePageFlip"));
    if (orig) return orig(fd, crtc_id, fb_id, flags, user_data);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeDirtyFB(int fd, uint32_t bufferId, void *clips, uint32_t num_clips) {
    if (shouldInterposeDrm(fd)) {
        (void)clips;
        (void)num_clips;
        if (bufferId != 0) {
            presentVirtualDrmFbToHostShm(bufferId);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, void *, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeDirtyFB"));
    if (orig) return orig(fd, bufferId, clips, num_clips);
    errno = ENOSYS;
    return -1;
}

// Suppress stock HAL keep-awake synthetic taps inside hosted StockSidecar so they cannot
// write raw (1024, 1024) evdev packets into the shared touchscreen device.
extern "C" int yd_hal_tap(uint64_t packedXY, unsigned int action) {
    if (isSidecarOwner()) {
        (void)packedXY;
        (void)action;
        return 0;
    }
    using Fn = int (*)(uint64_t, unsigned int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "yd_hal_tap"));
    if (orig) return orig(packedXY, action);
    return 0;
}

// Virtualize Stock GStreamer video sinks (kmssink / waylandsink / rkximagesink) inside
// StockSidecar into an appsink feeding updateSidecarVideoFrame(), fixing black-screen playback
// on both DRM and Wayland devices without hardware plane collisions.
namespace {

struct SidecarGstMapInfoAbi {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size;
    size_t maxsize;
    void *user_data[4];
    void *_gst_reserved[4];
    void *_extra_guard[8];
};

struct SidecarGstApi {
    void *hApp = nullptr;
    void (*g_object_set)(void *, const char *, ...) = nullptr;
    void *(*g_object_ref)(void *) = nullptr;
    void (*g_object_unref)(void *) = nullptr;
    void (*g_object_weak_ref)(void *, void (*)(void *, void *), void *) = nullptr;
    void *(*gst_element_factory_make)(const char *, const char *) = nullptr;
    void *(*gst_bin_new)(const char *) = nullptr;
    void (*gst_bin_add_many)(void *, void *, ...) = nullptr;
    int (*gst_element_link_many)(void *, void *, ...) = nullptr;
    void *(*gst_element_get_static_pad)(void *, const char *) = nullptr;
    void *(*gst_ghost_pad_new)(const char *, void *) = nullptr;
    int (*gst_element_add_pad)(void *, void *) = nullptr;
    int (*gst_element_get_state)(void *, int *, int *, uint64_t) = nullptr;
    void *(*gst_caps_from_string)(const char *) = nullptr;
    void *(*gst_sample_get_buffer)(void *) = nullptr;
    void *(*gst_sample_get_caps)(void *) = nullptr;
    void *(*gst_caps_get_structure)(void *, unsigned int) = nullptr;
    int (*gst_structure_get_int)(void *, const char *, int *) = nullptr;
    int (*gst_buffer_map)(void *, SidecarGstMapInfoAbi *, int) = nullptr;
    void (*gst_buffer_unmap)(void *, SidecarGstMapInfoAbi *) = nullptr;
    void (*gst_mini_object_unref)(void *) = nullptr;
    void (*gst_app_sink_set_caps)(void *, void *) = nullptr;
    void (*gst_app_sink_set_drop)(void *, int) = nullptr;
    void (*gst_app_sink_set_emit_signals)(void *, int) = nullptr;
    void (*gst_app_sink_set_max_buffers)(void *, unsigned int) = nullptr;
    void (*gst_app_sink_set_wait_on_eos)(void *, int) = nullptr;
    void *(*gst_app_sink_try_pull_sample)(void *, uint64_t) = nullptr;
    bool loaded = false;
};

SidecarGstApi &sidecarGstApi(void *(*origFactory)(const char *, const char *)) {
    static SidecarGstApi api;
    static std::once_flag once;
    std::call_once(once, [origFactory]() {
        api.gst_element_factory_make = origFactory;
        auto resolve = [](void *hAlt, const char *sym) -> void * {
            void *p = ::dlsym(RTLD_DEFAULT, sym);
            if (!p && hAlt) p = ::dlsym(hAlt, sym);
            return p;
        };
        api.hApp = ::dlopen("libgstapp-1.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
        if (!api.hApp) api.hApp = ::dlopen("libgstapp-1.0.so", RTLD_LAZY | RTLD_GLOBAL);
        void *hGst = ::dlopen("libgstreamer-1.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
        void *hGobj = ::dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);

        api.g_object_set = reinterpret_cast<decltype(api.g_object_set)>(resolve(hGobj, "g_object_set"));
        api.g_object_ref = reinterpret_cast<decltype(api.g_object_ref)>(resolve(hGobj, "g_object_ref"));
        api.g_object_unref = reinterpret_cast<decltype(api.g_object_unref)>(resolve(hGobj, "g_object_unref"));
        api.g_object_weak_ref = reinterpret_cast<decltype(api.g_object_weak_ref)>(resolve(hGobj, "g_object_weak_ref"));
        api.gst_bin_new = reinterpret_cast<decltype(api.gst_bin_new)>(resolve(hGst, "gst_bin_new"));
        api.gst_bin_add_many = reinterpret_cast<decltype(api.gst_bin_add_many)>(resolve(hGst, "gst_bin_add_many"));
        api.gst_element_link_many = reinterpret_cast<decltype(api.gst_element_link_many)>(resolve(hGst, "gst_element_link_many"));
        api.gst_element_get_static_pad = reinterpret_cast<decltype(api.gst_element_get_static_pad)>(resolve(hGst, "gst_element_get_static_pad"));
        api.gst_ghost_pad_new = reinterpret_cast<decltype(api.gst_ghost_pad_new)>(resolve(hGst, "gst_ghost_pad_new"));
        api.gst_element_add_pad = reinterpret_cast<decltype(api.gst_element_add_pad)>(resolve(hGst, "gst_element_add_pad"));
        api.gst_element_get_state = reinterpret_cast<decltype(api.gst_element_get_state)>(resolve(hGst, "gst_element_get_state"));
        api.gst_caps_from_string = reinterpret_cast<decltype(api.gst_caps_from_string)>(resolve(hGst, "gst_caps_from_string"));
        api.gst_sample_get_buffer = reinterpret_cast<decltype(api.gst_sample_get_buffer)>(resolve(hGst, "gst_sample_get_buffer"));
        api.gst_sample_get_caps = reinterpret_cast<decltype(api.gst_sample_get_caps)>(resolve(hGst, "gst_sample_get_caps"));
        api.gst_caps_get_structure = reinterpret_cast<decltype(api.gst_caps_get_structure)>(resolve(hGst, "gst_caps_get_structure"));
        api.gst_structure_get_int = reinterpret_cast<decltype(api.gst_structure_get_int)>(resolve(hGst, "gst_structure_get_int"));
        api.gst_buffer_map = reinterpret_cast<decltype(api.gst_buffer_map)>(resolve(hGst, "gst_buffer_map"));
        api.gst_buffer_unmap = reinterpret_cast<decltype(api.gst_buffer_unmap)>(resolve(hGst, "gst_buffer_unmap"));
        api.gst_mini_object_unref = reinterpret_cast<decltype(api.gst_mini_object_unref)>(resolve(hGst, "gst_mini_object_unref"));

        api.gst_app_sink_set_caps = reinterpret_cast<decltype(api.gst_app_sink_set_caps)>(resolve(api.hApp, "gst_app_sink_set_caps"));
        api.gst_app_sink_set_drop = reinterpret_cast<decltype(api.gst_app_sink_set_drop)>(resolve(api.hApp, "gst_app_sink_set_drop"));
        api.gst_app_sink_set_emit_signals = reinterpret_cast<decltype(api.gst_app_sink_set_emit_signals)>(resolve(api.hApp, "gst_app_sink_set_emit_signals"));
        api.gst_app_sink_set_max_buffers = reinterpret_cast<decltype(api.gst_app_sink_set_max_buffers)>(resolve(api.hApp, "gst_app_sink_set_max_buffers"));
        api.gst_app_sink_set_wait_on_eos = reinterpret_cast<decltype(api.gst_app_sink_set_wait_on_eos)>(resolve(api.hApp, "gst_app_sink_set_wait_on_eos"));
        api.gst_app_sink_try_pull_sample = reinterpret_cast<decltype(api.gst_app_sink_try_pull_sample)>(resolve(api.hApp, "gst_app_sink_try_pull_sample"));

        api.loaded = (api.gst_element_factory_make && api.g_object_set && api.g_object_ref &&
                      api.g_object_unref && api.g_object_weak_ref && api.gst_bin_new &&
                      api.gst_bin_add_many && api.gst_element_link_many &&
                      api.gst_element_get_static_pad && api.gst_ghost_pad_new &&
                      api.gst_element_add_pad && api.gst_caps_from_string &&
                      api.gst_sample_get_buffer && api.gst_sample_get_caps &&
                      api.gst_caps_get_structure && api.gst_structure_get_int &&
                      api.gst_buffer_map && api.gst_buffer_unmap && api.gst_mini_object_unref &&
                      api.gst_app_sink_set_caps && api.gst_app_sink_set_drop &&
                      api.gst_app_sink_set_emit_signals && api.gst_app_sink_set_max_buffers &&
                      api.gst_app_sink_set_wait_on_eos && api.gst_app_sink_try_pull_sample);
    });
    return api;
}

struct SidecarGstSinkCtx {
    SidecarGstApi *api = nullptr;
    void *bin = nullptr;
    void *appsink = nullptr;
    uint64_t token = 0;
    std::atomic<bool> hasExplicitRect{false};
    std::atomic<int> rectX{0};
    std::atomic<int> rectY{0};
    std::atomic<int> rectW{0};
    std::atomic<int> rectH{0};
    std::atomic<bool> stop{false};
    std::atomic<int> refs{2};
};

std::mutex g_sidecarSinkBinsMutex;
std::unordered_map<void *, SidecarGstSinkCtx *> g_sidecarSinkBins;

void onSidecarGstBinFinalized(void *data, void * /*whereTheObjectWas*/) {
    auto *ctx = static_cast<SidecarGstSinkCtx *>(data);
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        if (ctx->bin) {
            g_sidecarSinkBins.erase(ctx->bin);
        }
    }
    ctx->stop.store(true, std::memory_order_release);
    clearSidecarVideoFrameIfToken(ctx->token);
    if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
}

void *sidecarGstVideoPullThread(void *arg) {
    pthread_detach(pthread_self());
    auto *ctx = static_cast<SidecarGstSinkCtx *>(arg);
    SidecarGstApi *api = ctx->api;
    bool hadPlaying = false;
    while (!ctx->stop.load(std::memory_order_acquire)) {
        void *sample = api->gst_app_sink_try_pull_sample(ctx->appsink, 25ULL * 1000000ULL);
        if (sample) {
            hadPlaying = true;
            void *caps = api->gst_sample_get_caps(sample);
            void *buf = api->gst_sample_get_buffer(sample);
            if (caps && buf) {
                void *st = api->gst_caps_get_structure(caps, 0);
                int fw = 0, fh = 0;
                if (st && api->gst_structure_get_int(st, "width", &fw) &&
                    api->gst_structure_get_int(st, "height", &fh) && fw > 0 && fh > 0) {
                    SidecarGstMapInfoAbi map{};
                    if (api->gst_buffer_map(buf, &map, 1 /* GST_MAP_READ */)) {
                        if (map.data && map.size >= static_cast<size_t>(fw) * 4u) {
                            size_t rowBytes = (map.size >= static_cast<size_t>(fh) * static_cast<size_t>(fw) * 4u)
                                                  ? (map.size / static_cast<size_t>(fh))
                                                  : (static_cast<size_t>(fw) * 4u);
                            int stridePx = static_cast<int>(rowBytes / 4u);
                            if (stridePx >= fw) {
                                const bool hasRect = ctx->hasExplicitRect.load(std::memory_order_acquire);
                                const int dx = hasRect ? ctx->rectX.load(std::memory_order_relaxed) : 0;
                                const int dy = hasRect ? ctx->rectY.load(std::memory_order_relaxed) : 0;
                                const int dw = hasRect ? ctx->rectW.load(std::memory_order_relaxed) : 0;
                                const int dh = hasRect ? ctx->rectH.load(std::memory_order_relaxed) : 0;
                                updateSidecarVideoFrame(ctx->token,
                                                        reinterpret_cast<const uint32_t *>(map.data),
                                                        fw, fh, stridePx,
                                                        hasRect, dx, dy, dw, dh);
                            }
                        }
                        api->gst_buffer_unmap(buf, &map);
                    }
                }
            }
            api->gst_mini_object_unref(sample);
        } else if (hadPlaying && api->gst_element_get_state) {
            int curState = 0;
            api->gst_element_get_state(ctx->appsink, &curState, nullptr, 0);
            if (curState <= 2 /* GST_STATE_READY */) {
                hadPlaying = false;
                clearSidecarVideoFrameIfToken(ctx->token);
            }
        }
    }
    if (ctx->appsink) api->g_object_unref(ctx->appsink);
    if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
    return nullptr;
}

} // namespace

extern "C" int gst_video_overlay_set_render_rectangle(void *overlay, int x, int y, int width, int height) {
    using Fn = int (*)(void *, int, int, int, int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "gst_video_overlay_set_render_rectangle"));

    SidecarGstSinkCtx *foundCtx = nullptr;
    if (overlay && isSidecarOwner()) {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        auto it = g_sidecarSinkBins.find(overlay);
        if (it != g_sidecarSinkBins.end()) {
            foundCtx = it->second;
        }
    }
    if (foundCtx) {
        const int offX = (g_displayMode == SidecarDisplayMode::Wayland) ? g_xOffset : 0;
        const int offY = (g_displayMode == SidecarDisplayMode::Wayland) ? g_yOffset : 0;
        const int adjX = x - offX;
        const int adjY = y - offY;
        if (width > 0 && height > 0) {
            foundCtx->rectX.store(adjX, std::memory_order_relaxed);
            foundCtx->rectY.store(adjY, std::memory_order_relaxed);
            foundCtx->rectW.store(width, std::memory_order_relaxed);
            foundCtx->rectH.store(height, std::memory_order_relaxed);
            foundCtx->hasExplicitRect.store(true, std::memory_order_release);
            auto &comp = sidecarComp();
            std::lock_guard<std::mutex> lk(comp.mu);
            if (comp.videoActive && comp.videoToken == foundCtx->token) {
                comp.videoExplicitRect = true;
                comp.videoDstX = adjX;
                comp.videoDstY = adjY;
                comp.videoDstW = width;
                comp.videoDstH = height;
                if (__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE)) {
                    compositeAndPresentLocked(comp, true);
                }
            }
        }
        return 1;
    }
    return orig ? orig(overlay, x, y, width, height) : 0;
}

extern "C" void gst_video_overlay_set_window_handle(void *overlay, uintptr_t handle) {
    using Fn = void (*)(void *, uintptr_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "gst_video_overlay_set_window_handle"));

    if (overlay && isSidecarOwner()) {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        if (g_sidecarSinkBins.find(overlay) != g_sidecarSinkBins.end()) {
            return;
        }
    }
    if (orig) orig(overlay, handle);
}

extern "C" void *gst_element_factory_make(const char *factoryname, const char *name) {
    using Fn = void *(*)(const char *, const char *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "gst_element_factory_make"));
    if (!orig) return nullptr;

    if (!isSidecarOwner() || !g_shmMap || !g_hdr || !factoryname) {
        return orig(factoryname, name);
    }

    if (std::strcmp(factoryname, "souphttpsrc") == 0) {
        void *src = orig(factoryname, name);
        if (src) {
            SidecarGstApi &api = sidecarGstApi(orig);
            if (api.g_object_set) {
                api.g_object_set(src, "ssl-strict", 0, nullptr);
            }
        }
        return src;
    }

    const bool isKms = (std::strcmp(factoryname, "kmssink") == 0);
    const bool isWayland = (std::strcmp(factoryname, "waylandsink") == 0);
    const bool isRk = (std::strcmp(factoryname, "rkximagesink") == 0);
    if (!isKms && !isWayland && !isRk) {
        return orig(factoryname, name);
    }

    SidecarGstApi &api = sidecarGstApi(orig);
    if (!api.loaded) {
        return orig(factoryname, name);
    }

    const int rot = ((g_fbRotation % 360) + 360) % 360;
    int flipMethod = 0;
    if (isKms && g_displayMode != SidecarDisplayMode::Wayland) {
        if (rot == 270) flipMethod = 1;       /* clockwise */
        else if (rot == 90) flipMethod = 3;   /* counterclockwise */
        else if (rot == 180) flipMethod = 2;  /* rotate-180 */
    }
    const bool needFlip = (flipMethod != 0);

    void *bin = api.gst_bin_new(name ? name : "of_sidecar_vsink_bin");
    void *conv = orig("videoconvert", nullptr);
    void *flip = needFlip ? orig("videoflip", nullptr) : nullptr;
    void *appsink = orig("appsink", "of_sidecar_appsink");
    if (!bin || !conv || !appsink || (needFlip && !flip)) {
        if (bin) api.g_object_unref(bin);
        if (conv) api.g_object_unref(conv);
        if (flip) api.g_object_unref(flip);
        if (appsink) api.g_object_unref(appsink);
        return orig(factoryname, name);
    }

    if (flip) {
        // Undo Stock DRM VideoPlayer's pre-kmssink rotation so composite receives landscape frames
        api.g_object_set(flip, "method", flipMethod, nullptr);
    }

    void *caps = api.gst_caps_from_string("video/x-raw,format=BGRx");
    if (caps) {
        api.gst_app_sink_set_caps(appsink, caps);
        api.gst_mini_object_unref(caps);
    }
    api.gst_app_sink_set_emit_signals(appsink, 0);
    api.gst_app_sink_set_drop(appsink, 1);
    api.gst_app_sink_set_max_buffers(appsink, 2u);
    api.gst_app_sink_set_wait_on_eos(appsink, 0);
    api.g_object_set(appsink, "sync", 1, nullptr);

    bool linked = false;
    if (flip) {
        api.gst_bin_add_many(bin, conv, flip, appsink, nullptr);
        linked = (api.gst_element_link_many(conv, flip, appsink, nullptr) != 0);
    } else {
        api.gst_bin_add_many(bin, conv, appsink, nullptr);
        linked = (api.gst_element_link_many(conv, appsink, nullptr) != 0);
    }
    void *sinkPad = linked ? api.gst_element_get_static_pad(conv, "sink") : nullptr;
    if (!linked || !sinkPad) {
        if (sinkPad) api.g_object_unref(sinkPad);
        api.g_object_unref(bin);
        return orig(factoryname, name);
    }
    void *ghost = api.gst_ghost_pad_new("sink", sinkPad);
    api.gst_element_add_pad(bin, ghost);
    api.g_object_unref(sinkPad);

    auto *ctx = new SidecarGstSinkCtx();
    ctx->api = &api;
    ctx->bin = bin;
    ctx->appsink = api.g_object_ref(appsink);
    ctx->token = g_nextVideoToken.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        g_sidecarSinkBins[bin] = ctx;
    }
    api.g_object_weak_ref(bin, onSidecarGstBinFinalized, ctx);

    pthread_t th{};
    if (pthread_create(&th, nullptr, sidecarGstVideoPullThread, ctx) != 0) {
        api.g_object_unref(ctx->appsink);
        ctx->appsink = nullptr;
        ctx->stop.store(true, std::memory_order_release);
        ctx->refs.fetch_sub(1, std::memory_order_acq_rel);
    }
    std::fprintf(stderr, "[StockSidecar] Virtualized GStreamer '%s' into appsink compositor (token=%llu)\n",
                 factoryname, static_cast<unsigned long long>(ctx->token));
    return bin;
}


// SPDX-License-Identifier: MIT
#include "openfalcon/kms_display.h"
#include "openfalcon/renderer.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(OF_HAVE_DRM)
#include <drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#endif

#if defined(OF_HAVE_TSLIB)
#include <tslib.h>
#endif

namespace openfalcon {

namespace {

#if defined(OF_HAVE_DRM)
static_assert(sizeof(drmModeModeInfo) <= 68, "mModeStorage too small for drmModeModeInfo");
#endif
static_assert(sizeof(struct fb_var_screeninfo) <= 160, "mFbVinfoStorage too small for fb_var_screeninfo");

int64_t kmsMonotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

int64_t kmsMonotonicUs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000LL + ts.tv_nsec / 1000LL;
}

#if defined(OF_HAVE_DRM)
void drmPageFlipHandler(int /*fd*/, unsigned int /*sequence*/, unsigned int /*tv_sec*/,
                        unsigned int /*tv_usec*/, void *user_data) {
    if (auto *self = static_cast<KmsDisplayBackend *>(user_data)) {
        self->onPageFlipComplete();
    }
}
#endif

bool testBit(const unsigned long *bits, int bit) {
    constexpr int bitsPerWord = static_cast<int>(sizeof(unsigned long) * 8);
    return (bits[bit / bitsPerWord] & (1UL << (bit % bitsPerWord))) != 0;
}

std::string findTouchEvdevPath() {
    for (const char *cand : {
             "/dev/input/by-path/sitronix_ts_spi",
             "/dev/input/by-path/platform-4020000.i2c-event",
             "/dev/input/by-path/platform-ffa00000.i2c-event",
             "/dev/input/by-path/axs_ts",
             "/dev/input/touchscreen0"}) {
        if (access(cand, R_OK) == 0) return cand;
    }
    DIR *dir = opendir("/dev/input");
    if (!dir) return {};
    std::string fallback;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        std::string p = std::string("/dev/input/") + ent->d_name;
        int fd = open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long evBits[(EV_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)]{};
        unsigned long absBits[(ABS_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)]{};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits) >= 0 && testBit(evBits, EV_ABS) &&
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0) {
            if (testBit(absBits, ABS_MT_POSITION_X) && testBit(absBits, ABS_MT_POSITION_Y)) {
                close(fd);
                closedir(dir);
                return p;
            }
            if (fallback.empty() && testBit(absBits, ABS_X) && testBit(absBits, ABS_Y)) {
                fallback = p;
            }
        }
        close(fd);
    }
    closedir(dir);
    return fallback;
}

inline uint16_t argb8888ToRgb565(uint32_t px) {
    uint32_t r5 = (px >> 19) & 0x1Fu;
    uint32_t g6 = (px >> 10) & 0x3Fu;
    uint32_t b5 = (px >> 3) & 0x1Fu;
    return static_cast<uint16_t>((r5 << 11) | (g6 << 5) | b5);
}

} // namespace

KmsDisplayBackend::~KmsDisplayBackend() {
    shutdown();
}

void KmsDisplayBackend::onPageFlipComplete() {
    mFlipPending = false;
}

#if defined(OF_HAVE_DRM)
bool KmsDisplayBackend::createDumbBuffer(DumbBuffer &buf, uint32_t w, uint32_t h, int bpp) {
    struct drm_mode_create_dumb creq{};
    creq.width = w;
    creq.height = h;
    creq.bpp = static_cast<uint32_t>(bpp);
    if (drmIoctl(mDrmFd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        fprintf(stderr, "[OpenFalcon/KMS] DRM_IOCTL_MODE_CREATE_DUMB(%ux%u bpp=%d) failed: %s\n",
                w, h, bpp, strerror(errno));
        return false;
    }

    buf.width = w;
    buf.height = h;
    buf.handle = creq.handle;
    buf.pitch = creq.pitch;
    buf.size = creq.size;

    uint32_t depth = (bpp == 16) ? 16 : 24;
    if (drmModeAddFB(mDrmFd, w, h, depth, static_cast<uint8_t>(bpp), buf.pitch, buf.handle, &buf.fbId) != 0) {
        fprintf(stderr, "[OpenFalcon/KMS] drmModeAddFB failed: %s\n", strerror(errno));
        destroyDumbBuffer(buf);
        return false;
    }

    struct drm_mode_map_dumb mreq{};
    mreq.handle = buf.handle;
    if (drmIoctl(mDrmFd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        fprintf(stderr, "[OpenFalcon/KMS] DRM_IOCTL_MODE_MAP_DUMB failed: %s\n", strerror(errno));
        destroyDumbBuffer(buf);
        return false;
    }

    void *mapped = mmap(nullptr, static_cast<size_t>(buf.size), PROT_READ | PROT_WRITE,
                        MAP_SHARED, mDrmFd, static_cast<off_t>(mreq.offset));
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "[OpenFalcon/KMS] mmap dumb buffer failed: %s\n", strerror(errno));
        destroyDumbBuffer(buf);
        return false;
    }
    buf.map = static_cast<uint8_t *>(mapped);
    memset(buf.map, 0, static_cast<size_t>(buf.size));
    return true;
}

void KmsDisplayBackend::destroyDumbBuffer(DumbBuffer &buf) {
    if (buf.map && buf.size > 0) {
        munmap(buf.map, static_cast<size_t>(buf.size));
        buf.map = nullptr;
    }
    if (buf.fbId && mDrmFd >= 0) {
        drmModeRmFB(mDrmFd, buf.fbId);
        buf.fbId = 0;
    }
    if (buf.handle && mDrmFd >= 0) {
        struct drm_mode_destroy_dumb dreq{};
        dreq.handle = buf.handle;
        drmIoctl(mDrmFd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        buf.handle = 0;
    }
    buf.pitch = 0;
    buf.size = 0;
}

uint32_t KmsDisplayBackend::findDpmsPropertyId() {
    if (mDrmFd < 0 || !mConnId) return 0;
    drmModeConnector *conn = drmModeGetConnector(mDrmFd, mConnId);
    if (!conn) return 0;
    uint32_t found = 0;
    for (int i = 0; i < conn->count_props; ++i) {
        drmModePropertyRes *prop = drmModeGetProperty(mDrmFd, conn->props[i]);
        if (prop) {
            if (strcmp(prop->name, "DPMS") == 0) {
                found = prop->prop_id;
            }
            drmModeFreeProperty(prop);
            if (found) break;
        }
    }
    drmModeFreeConnector(conn);
    return found;
}

void KmsDisplayBackend::applyConnectorDpms(int dpmsValue) {
    if (mDrmFd < 0 || !mConnId || !mHasDpmsProp) return;
    if (drmModeConnectorSetProperty(mDrmFd, mConnId, mDpmsPropId, static_cast<uint64_t>(dpmsValue)) != 0) {
        // Re-query DPMS prop ID once in case DRM state changed
        uint32_t pid = findDpmsPropertyId();
        if (pid) {
            mDpmsPropId = pid;
            drmModeConnectorSetProperty(mDrmFd, mConnId, mDpmsPropId, static_cast<uint64_t>(dpmsValue));
        }
    }
}

bool KmsDisplayBackend::initDrm(const RuntimePlatformProfile &profile) {
    if (profile.display.drmDevice == "none") {
        return false;
    }
    const char *devPath = profile.display.drmDevice.empty() ? "/dev/dri/card0" : profile.display.drmDevice.c_str();
    mDrmFd = open(devPath, O_RDWR | O_CLOEXEC);
    if (mDrmFd < 0) {
        fprintf(stderr, "[OpenFalcon/KMS] Cannot open %s: %s\n", devPath, strerror(errno));
        return false;
    }
    // Clear master drop shouldn't fail fatal; attempt setMaster in case previous process lingered
    drmSetMaster(mDrmFd);

    drmModeRes *res = drmModeGetResources(mDrmFd);
    if (!res) {
        fprintf(stderr, "[OpenFalcon/KMS] drmModeGetResources failed on %s: %s\n", devPath, strerror(errno));
        close(mDrmFd);
        mDrmFd = -1;
        return false;
    }

    drmModeConnector *chosenConn = nullptr;
    drmModeConnector *fallbackConn = nullptr;
    for (int i = 0; i < res->count_connectors; ++i) {
        drmModeConnector *c = drmModeGetConnector(mDrmFd, res->connectors[i]);
        if (!c) continue;
        if (c->count_modes <= 0) {
            drmModeFreeConnector(c);
            continue;
        }
        if (profile.display.drmConnectorId > 0 &&
            static_cast<int>(c->connector_id) == profile.display.drmConnectorId) {
            chosenConn = c;
            break;
        }
        if (c->connection == DRM_MODE_CONNECTED && !chosenConn) {
            chosenConn = c;
        } else if (!fallbackConn) {
            fallbackConn = c;
        } else {
            drmModeFreeConnector(c);
        }
    }
    if (!chosenConn) chosenConn = fallbackConn;
    else if (fallbackConn) drmModeFreeConnector(fallbackConn);

    if (!chosenConn || chosenConn->count_modes <= 0) {
        fprintf(stderr, "[OpenFalcon/KMS] No usable DRM connector with modes found\n");
        if (chosenConn) drmModeFreeConnector(chosenConn);
        drmModeFreeResources(res);
        close(mDrmFd);
        mDrmFd = -1;
        return false;
    }

    mConnId = chosenConn->connector_id;
    // Choose preferred mode, else mode[0]
    int modeIdx = 0;
    for (int i = 0; i < chosenConn->count_modes; ++i) {
        if (chosenConn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            modeIdx = i;
            break;
        }
    }
    drmModeModeInfo mode = chosenConn->modes[modeIdx];
    memcpy(mModeStorage, &mode, sizeof(mode));
    mHasMode = true;
    mModeW = mode.hdisplay;
    mModeH = mode.vdisplay;

    uint32_t crtcId = 0;
    uint32_t encId = chosenConn->encoder_id;
    if (encId) {
        drmModeEncoder *enc = drmModeGetEncoder(mDrmFd, encId);
        if (enc) {
            crtcId = enc->crtc_id;
            if (!crtcId) {
                for (int c = 0; c < res->count_crtcs; ++c) {
                    if (enc->possible_crtcs & (1u << c)) {
                        crtcId = res->crtcs[c];
                        break;
                    }
                }
            }
            drmModeFreeEncoder(enc);
        }
    }
    if (!crtcId) {
        for (int e = 0; e < chosenConn->count_encoders && !crtcId; ++e) {
            drmModeEncoder *enc = drmModeGetEncoder(mDrmFd, chosenConn->encoders[e]);
            if (!enc) continue;
            for (int c = 0; c < res->count_crtcs; ++c) {
                if (enc->possible_crtcs & (1u << c)) {
                    crtcId = res->crtcs[c];
                    encId = enc->encoder_id;
                    break;
                }
            }
            drmModeFreeEncoder(enc);
        }
    }

    drmModeFreeConnector(chosenConn);
    drmModeFreeResources(res);

    if (!crtcId) {
        fprintf(stderr, "[OpenFalcon/KMS] Failed to find CRTC for connector %u\n", mConnId);
        close(mDrmFd);
        mDrmFd = -1;
        return false;
    }

    mEncId = encId;
    mCrtcId = crtcId;
    mSavedCrtc = drmModeGetCrtc(mDrmFd, mCrtcId);
    mDpmsPropId = findDpmsPropertyId();
    mHasDpmsProp = (mDpmsPropId != 0);

    if (!createDumbBuffer(mBuffers[0], mModeW, mModeH, mDrmBpp) ||
        !createDumbBuffer(mBuffers[1], mModeW, mModeH, mDrmBpp)) {
        destroyDumbBuffer(mBuffers[0]);
        destroyDumbBuffer(mBuffers[1]);
        if (mSavedCrtc) {
            drmModeFreeCrtc(static_cast<drmModeCrtc *>(mSavedCrtc));
            mSavedCrtc = nullptr;
        }
        close(mDrmFd);
        mDrmFd = -1;
        return false;
    }

    mFrontBuf = 0;
    mScreenOn = true;
    applyConnectorDpms(DRM_MODE_DPMS_ON);

    drmModeModeInfo activeMode{};
    memcpy(&activeMode, mModeStorage, sizeof(activeMode));
    if (drmModeSetCrtc(mDrmFd, mCrtcId, mBuffers[mFrontBuf].fbId, 0, 0, &mConnId, 1, &activeMode) != 0) {
        fprintf(stderr, "[OpenFalcon/KMS] Initial drmModeSetCrtc(conn=%u, crtc=%u, %ux%u) failed: %s\n",
                mConnId, mCrtcId, mModeW, mModeH, strerror(errno));
        // Keep initialized and retry on render if temporary, else caller can inspect
        mNeedSetCrtc = true;
    }

    fprintf(stderr, "[OpenFalcon/KMS] DRM initialized: %s conn=%u crtc=%u mode=%ux%u@%uHz bpp=%d rot=%d\n",
            devPath, mConnId, mCrtcId, mModeW, mModeH, activeMode.vrefresh, mDrmBpp, mPanelRotation);
    return true;
}
#else
bool KmsDisplayBackend::createDumbBuffer(DumbBuffer &, uint32_t, uint32_t, int) { return false; }
void KmsDisplayBackend::destroyDumbBuffer(DumbBuffer &) {}
uint32_t KmsDisplayBackend::findDpmsPropertyId() { return 0; }
void KmsDisplayBackend::applyConnectorDpms(int) {}
bool KmsDisplayBackend::initDrm(const RuntimePlatformProfile &) { return false; }
#endif

bool KmsDisplayBackend::initFbdev(const RuntimePlatformProfile &profile) {
    const char *fbPath = profile.display.fbDevice.empty() ? "/dev/fb0" : profile.display.fbDevice.c_str();
    mFbFd = open(fbPath, O_RDWR | O_CLOEXEC);
    if (mFbFd < 0) {
        fprintf(stderr, "[OpenFalcon/FBDEV] Cannot open %s: %s\n", fbPath, strerror(errno));
        return false;
    }
    struct fb_var_screeninfo vinfo{};
    struct fb_fix_screeninfo finfo{};
    if (ioctl(mFbFd, FBIOGET_VSCREENINFO, &vinfo) != 0 ||
        ioctl(mFbFd, FBIOGET_FSCREENINFO, &finfo) != 0) {
        fprintf(stderr, "[OpenFalcon/FBDEV] ioctl screeninfo failed: %s\n", strerror(errno));
        close(mFbFd);
        mFbFd = -1;
        return false;
    }
    mFbW = static_cast<int>(vinfo.xres);
    mFbH = static_cast<int>(vinfo.yres);
    mFbBpp = static_cast<int>(vinfo.bits_per_pixel);
    mFbPitch = finfo.line_length ? finfo.line_length : static_cast<uint32_t>(mFbW * (mFbBpp / 8));
    const uint32_t yVirt = (vinfo.yres_virtual > 0) ? vinfo.yres_virtual : vinfo.yres;
    mFbYVirt = yVirt;
    mFbName = finfo.id[0] ? std::string(finfo.id, strnlen(finfo.id, sizeof(finfo.id))) : std::string("fbdev");
    memcpy(mFbVinfoStorage, &vinfo, sizeof(vinfo));
    mHasFbVinfo = true;
    mFbMapSize = static_cast<size_t>(mFbPitch) * static_cast<size_t>(yVirt);
    if (mFbMapSize == 0 || (finfo.smem_len > 0 && mFbMapSize > finfo.smem_len)) {
        mFbMapSize = finfo.smem_len ? finfo.smem_len : (static_cast<size_t>(mFbPitch) * static_cast<size_t>(mFbH));
    }
    void *mapped = mmap(nullptr, mFbMapSize, PROT_READ | PROT_WRITE, MAP_SHARED, mFbFd, 0);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "[OpenFalcon/FBDEV] mmap failed: %s\n", strerror(errno));
        close(mFbFd);
        mFbFd = -1;
        return false;
    }
    mFbMap = static_cast<uint8_t *>(mapped);
    mFbDoubleBuffered = (mFbH > 0) &&
                        (yVirt >= static_cast<uint32_t>(mFbH * 2)) &&
                        (mFbMapSize >= static_cast<size_t>(mFbPitch) * static_cast<size_t>(mFbH * 2));
    mFbFrontPage = (mFbDoubleBuffered && vinfo.yoffset >= static_cast<uint32_t>(mFbH)) ? 1 : 0;
    if (!mFbDoubleBuffered && (vinfo.xoffset != 0 || vinfo.yoffset != 0)) {
        vinfo.xoffset = 0;
        vinfo.yoffset = 0;
        (void)ioctl(mFbFd, FBIOPAN_DISPLAY, &vinfo);
    }
    mScreenOn = true;
    fprintf(stderr, "[OpenFalcon/FBDEV] Initialized: %s (%dx%d yvirt=%u bpp=%d pitch=%u dbuf=%d page=%d rot=%d)\n",
            fbPath, mFbW, mFbH, yVirt, mFbBpp, mFbPitch, mFbDoubleBuffered ? 1 : 0, mFbFrontPage, mPanelRotation);
    return true;
}

bool KmsDisplayBackend::initTouch(const RuntimePlatformProfile &profile) {
    std::string dev = profile.display.touchDevice;
    if (dev.empty() || access(dev.c_str(), R_OK) != 0) {
        std::string probed = findTouchEvdevPath();
        if (!probed.empty()) dev = probed;
    }
    if (dev.empty()) {
        fprintf(stderr, "[OpenFalcon/KMS] Warning: no touchscreen device found\n");
        return false;
    }

#if defined(OF_HAVE_TSLIB)
    if (profile.display.useTslib) {
        setenv("TSLIB_TSDEVICE", dev.c_str(), 0);
        mTs = ts_setup(dev.c_str(), 1 /* nonblock */);
        if (mTs) {
            mTouchDevPath = dev;
            mTouchFd = ts_fd(mTs);
            fprintf(stderr, "[OpenFalcon/KMS] Touch via tslib: %s (fd=%d, tpDir=%d, offset=(%d,%d))\n",
                    dev.c_str(), mTouchFd, mTpDirection, mTpXOffset, mTpYOffset);
            return true;
        }
        fprintf(stderr, "[OpenFalcon/KMS] ts_setup(%s) returned null, falling back to raw evdev\n", dev.c_str());
    }
#endif

    mTouchFd = open(dev.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (mTouchFd < 0) {
        fprintf(stderr, "[OpenFalcon/KMS] Failed to open touch %s: %s\n", dev.c_str(), strerror(errno));
        return false;
    }

    mTouchDevPath = dev;
    auto isInitSynthetic = [&](int rawVal, int maxV, int span) -> bool {
        if (!profile.quirks.filterSyntheticKeepAwakeTap) return false;
        int limit = (maxV > 0) ? maxV : span;
        return limit > 0 && (rawVal > limit + 16 || (limit < 1000 && rawVal >= 1000));
    };
    const int xInitSpan = (mTpDirection == 90 || mTpDirection == 270) ? mLogicalH : mLogicalW;
    const int yInitSpan = (mTpDirection == 90 || mTpDirection == 270) ? mLogicalW : mLogicalH;
    struct input_absinfo absX{}, absY{};
    if (ioctl(mTouchFd, EVIOCGABS(ABS_MT_POSITION_X), &absX) == 0 &&
        ioctl(mTouchFd, EVIOCGABS(ABS_MT_POSITION_Y), &absY) == 0 &&
        absX.maximum > absX.minimum && absY.maximum > absY.minimum) {
        mEvdevMtActive = true;
        mEvdevMinX = absX.minimum;
        mEvdevMaxX = absX.maximum;
        mEvdevMinY = absY.minimum;
        mEvdevMaxY = absY.maximum;
        mEvdevSlots[0].rawXIsSynthetic = isInitSynthetic(absX.value, mEvdevMaxX, xInitSpan);
        mEvdevSlots[0].rawYIsSynthetic = isInitSynthetic(absY.value, mEvdevMaxY, yInitSpan);
    } else if (ioctl(mTouchFd, EVIOCGABS(ABS_X), &absX) == 0 &&
               ioctl(mTouchFd, EVIOCGABS(ABS_Y), &absY) == 0 &&
               absX.maximum > absX.minimum && absY.maximum > absY.minimum) {
        mEvdevMtActive = false;
        mEvdevMinX = absX.minimum;
        mEvdevMaxX = absX.maximum;
        mEvdevMinY = absY.minimum;
        mEvdevMaxY = absY.maximum;
        mEvdevSlots[0].rawXIsSynthetic = isInitSynthetic(absX.value, mEvdevMaxX, xInitSpan);
        mEvdevSlots[0].rawYIsSynthetic = isInitSynthetic(absY.value, mEvdevMaxY, yInitSpan);
    }
    fprintf(stderr, "[OpenFalcon/KMS] Touch via raw evdev: %s (fd=%d, mt=%d, range=[%d..%d]x[%d..%d])\n",
            dev.c_str(), mTouchFd, mEvdevMtActive ? 1 : 0, mEvdevMinX, mEvdevMaxX, mEvdevMinY, mEvdevMaxY);
    return true;
}

void KmsDisplayBackend::shutdownTouch() {
#if defined(OF_HAVE_TSLIB)
    if (mTs) {
        ts_close(mTs);
        mTs = nullptr;
        mTouchFd = -1;
    }
#endif
    if (mTouchFd >= 0) {
        close(mTouchFd);
        mTouchFd = -1;
    }
    for (int s = 0; s < 5; ++s) {
        mEvdevSlots[s] = EvdevSlotState{};
    }
    mTouchDown = false;
}

bool KmsDisplayBackend::init(const RuntimePlatformProfile &profile, int logicalW, int logicalH) {
    shutdown();

    mLogicalW = std::max(1, logicalW);
    mLogicalH = std::max(1, logicalH);
    mContentW = (profile.screenWidth > 0) ? std::min(mLogicalW, profile.screenWidth) : mLogicalW;
    mContentH = (profile.screenHeight > 0) ? std::min(mLogicalH, profile.screenHeight) : mLogicalH;
    mStripOffsetY = (profile.stripMode && profile.yOffset > 0 && mLogicalH >= mContentH + profile.yOffset)
                        ? profile.yOffset
                        : 0;
    mPanelRotation = ((profile.display.panelRotation % 360) + 360) % 360;
    mDrmBpp = (profile.display.drmBpp == 16) ? 16 : 32;
    mTpDirection = ((profile.display.tpDirection % 360) + 360) % 360;
    mTpXOffset = profile.display.tpXOffset;
    mTpYOffset = profile.display.tpYOffset;
    mFilterSyntheticTap = profile.quirks.filterSyntheticKeepAwakeTap;
    mEvdevSyntheticFrame = false;

    if (!initDrm(profile) && !initFbdev(profile)) {
        return false;
    }

    mCanvasSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, mLogicalW, mLogicalH);
    if (!mCanvasSurface || cairo_surface_status(mCanvasSurface) != CAIRO_STATUS_SUCCESS) {
        shutdown();
        return false;
    }
    mCanvasCr = cairo_create(mCanvasSurface);
    if (!mCanvasCr || cairo_status(mCanvasCr) != CAIRO_STATUS_SUCCESS) {
        shutdown();
        return false;
    }

    (void)initTouch(profile);
    return true;
}

void KmsDisplayBackend::shutdown() {
    shutdownTouch();

    if (mCanvasCr) {
        cairo_destroy(mCanvasCr);
        mCanvasCr = nullptr;
    }
    if (mCanvasSurface) {
        cairo_surface_destroy(mCanvasSurface);
        mCanvasSurface = nullptr;
    }

#if defined(OF_HAVE_DRM)
    if (mDrmFd >= 0) {
        if (mSavedCrtc) {
            auto *saved = static_cast<drmModeCrtc *>(mSavedCrtc);
            if (saved->buffer_id != 0) {
                drmModeSetCrtc(mDrmFd, saved->crtc_id, saved->buffer_id, saved->x, saved->y,
                               &mConnId, 1, saved->mode_valid ? &saved->mode : nullptr);
            }
            drmModeFreeCrtc(saved);
            mSavedCrtc = nullptr;
        }
        destroyDumbBuffer(mBuffers[0]);
        destroyDumbBuffer(mBuffers[1]);
        drmDropMaster(mDrmFd);
        close(mDrmFd);
        mDrmFd = -1;
    }
#endif

    if (mFbMap && mFbMapSize > 0) {
        munmap(mFbMap, mFbMapSize);
        mFbMap = nullptr;
    }
    mFbMapSize = 0;
    mFbYVirt = 0;
    mFbDoubleBuffered = false;
    mFbFrontPage = 0;
    mLastFbPresentMs = 0;
    mHasFbVinfo = false;
    mCanvasValid = false;
    mRotateBufValid = false;
    mTargetDamageHistory.invalidateAll();
    mFbPageGen[0] = mFbPageGen[1] = 0;
    mBuffers[0].paintedGen = mBuffers[1].paintedGen = 0;
    mLastDirtyRectCount = 0;
    mLastDirtyAreaPct = 100;
    mFbName.clear();
    mTouchDevPath.clear();
    if (mFbFd >= 0) {
        close(mFbFd);
        mFbFd = -1;
    }

    mConnId = 0;
    mEncId = 0;
    mCrtcId = 0;
    mDpmsPropId = 0;
    mHasDpmsProp = false;
    mHasMode = false;
    mFlipPending = false;
    mNeedSetCrtc = false;
}

void KmsDisplayBackend::setScreenPower(bool on) {
#if defined(OF_HAVE_DRM)
    if (mDrmFd >= 0) {
        if (on && !mScreenOn) {
            applyConnectorDpms(DRM_MODE_DPMS_ON);
            mNeedSetCrtc = true;
            mCanvasValid = false;
            mRotateBufValid = false;
            mTargetDamageHistory.invalidateAll();
            mBuffers[0].paintedGen = mBuffers[1].paintedGen = 0;
        } else if (!on && mScreenOn) {
            applyConnectorDpms(DRM_MODE_DPMS_OFF);
        }
        mScreenOn = on;
        return;
    }
#endif
    if (mFbFd >= 0 && on != mScreenOn) {
        (void)ioctl(mFbFd, FBIOBLANK, on ? FB_BLANK_UNBLANK : FB_BLANK_POWERDOWN);
        mScreenOn = on;
        if (on) {
            mCanvasValid = false;
            mRotateBufValid = false;
            mTargetDamageHistory.invalidateAll();
            mFbPageGen[0] = mFbPageGen[1] = 0;
        }
    }
}

bool KmsDisplayBackend::canPresentFrame(int64_t nowMs) const {
    if (mDrmFd < 0) {
        if (mFbFd >= 0 && mLastFbPresentMs > 0) {
            return (nowMs - mLastFbPresentMs) >= 15;
        }
        return true;
    }
    if (!mFlipPending) return true;
    // Safety fallback if vblank event wasn't delivered (e.g. DPMS transition)
    return (nowMs - mFlipSubmitMs) >= 100;
}

int64_t KmsDisplayBackend::nextFrameWaitMs(int64_t nowMs) const {
    if (mDrmFd < 0) {
        if (mFbFd >= 0 && mLastFbPresentMs > 0) {
            int64_t elapsed = nowMs - mLastFbPresentMs;
            if (elapsed < 15) {
                return std::clamp<int64_t>(16 - elapsed, 1, 16);
            }
        }
        return 0;
    }
    if (!mFlipPending) return 0;
    int64_t elapsed = nowMs - mFlipSubmitMs;
    if (elapsed >= 100) return 0;
    return std::clamp<int64_t>(17 - elapsed, 1, 17);
}

void KmsDisplayBackend::blitCanvasToTarget(uint8_t *dst, uint32_t dstPitch, int dstW, int dstH, int dstBpp) const {
    if (!mCanvasSurface || !dst || dstPitch == 0 || dstW <= 0 || dstH <= 0) return;
    if (dstBpp != 16 && dstBpp != 24 && dstBpp != 32) return;
    const uint32_t bytesPerPx = static_cast<uint32_t>(dstBpp / 8);
    dstW = std::min(dstW, static_cast<int>(dstPitch / bytesPerPx));
    if (dstW <= 0) return;
    const uint8_t *srcBase = cairo_image_surface_get_data(mCanvasSurface);
    const int srcW = cairo_image_surface_get_width(mCanvasSurface);
    const int srcH = cairo_image_surface_get_height(mCanvasSurface);
    const int srcStride = cairo_image_surface_get_stride(mCanvasSurface);
    if (!srcBase || srcW <= 0 || srcH <= 0) return;

    constexpr int kTile = 16;
    const size_t totalBytes = static_cast<size_t>(dstPitch) * static_cast<size_t>(dstH);

    if (dstBpp == 16) {
        if (mRotateBuf.size() < totalBytes) {
            mRotateBuf.assign(totalBytes, 0);
        }
        const uint32_t dstStride16 = dstPitch >> 1;
        uint16_t *stage16 = reinterpret_cast<uint16_t *>(mRotateBuf.data());

        if (mPanelRotation == 270) {
            // (sx, sy) -> (dx = sy, dy = copyW - 1 - sx), tiled 16x16 in L1 cache
            const int copyW = std::min(srcW, dstH);
            const int copyH = std::min(srcH, dstW);
            const int srcYBase = (srcH > dstW) ? (srcH - dstW) / 2 : 0;
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy0 = 0; sy0 < copyH; sy0 += kTile) {
                const int syEnd = std::min(sy0 + kTile, copyH);
                for (int sx0 = 0; sx0 < copyW; sx0 += kTile) {
                    const int sxEnd = std::min(sx0 + kTile, copyW);
                    for (int sy = sy0; sy < syEnd; ++sy) {
                        const uint32_t *__restrict srcRow =
                            reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                        uint16_t *__restrict dstCol = stage16 + sy;
                        uint32_t dstOffset = static_cast<uint32_t>(copyW - 1 - sx0) * dstStride16;
                        for (int sx = sx0; sx < sxEnd; ++sx) {
                            dstCol[dstOffset] = argb8888ToRgb565(srcRow[sx]);
                            dstOffset -= dstStride16;
                        }
                    }
                }
            }
        } else if (mPanelRotation == 90) {
            // (sx, sy) -> (dx = copyH - 1 - sy, dy = sx), tiled 16x16 in L1 cache
            const int copyW = std::min(srcW, dstH);
            const int copyH = std::min(srcH, dstW);
            const int srcYBase = (srcH > dstW) ? (srcH - dstW) / 2 : 0;
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy0 = 0; sy0 < copyH; sy0 += kTile) {
                const int syEnd = std::min(sy0 + kTile, copyH);
                for (int sx0 = 0; sx0 < copyW; sx0 += kTile) {
                    const int sxEnd = std::min(sx0 + kTile, copyW);
                    for (int sy = sy0; sy < syEnd; ++sy) {
                        const uint32_t *__restrict srcRow =
                            reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                        uint16_t *__restrict dstCol = stage16 + (copyH - 1 - sy);
                        uint32_t dstOffset = static_cast<uint32_t>(sx0) * dstStride16;
                        for (int sx = sx0; sx < sxEnd; ++sx) {
                            dstCol[dstOffset] = argb8888ToRgb565(srcRow[sx]);
                            dstOffset += dstStride16;
                        }
                    }
                }
            }
        } else if (mPanelRotation == 180) {
            const int copyW = std::min(srcW, dstW);
            const int copyH = std::min(srcH, dstH);
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                uint16_t *__restrict dstRow = stage16 + static_cast<uint32_t>(copyH - 1 - sy) * dstStride16;
                for (int sx = 0; sx < copyW; ++sx) {
                    dstRow[copyW - 1 - sx] = argb8888ToRgb565(srcRow[sx]);
                }
            }
        } else {
            const int copyW = std::min(srcW, dstW);
            const int copyH = std::min(srcH, dstH);
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                uint16_t *__restrict dstRow = stage16 + static_cast<uint32_t>(sy) * dstStride16;
                for (int sx = 0; sx < copyW; ++sx) {
                    dstRow[sx] = argb8888ToRgb565(srcRow[sx]);
                }
            }
        }
        memcpy(dst, mRotateBuf.data(), totalBytes);
    } else if (dstBpp == 24) {
        auto writePixel24 = [](uint8_t *p, uint32_t argb) {
            p[0] = static_cast<uint8_t>(argb & 0xFFu);
            p[1] = static_cast<uint8_t>((argb >> 8) & 0xFFu);
            p[2] = static_cast<uint8_t>((argb >> 16) & 0xFFu);
        };
        if (mPanelRotation == 0) {
            const int copyW = std::min(srcW, dstW);
            const int copyH = std::min(srcH, dstH);
            if (copyW <= 0 || copyH <= 0) return;
            if (mRotateBuf.size() < static_cast<size_t>(copyW) * 3) {
                mRotateBuf.resize(static_cast<size_t>(copyW) * 3);
            }
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow =
                    reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                uint8_t *__restrict rowBuf = mRotateBuf.data();
                for (int sx = 0; sx < copyW; ++sx) {
                    writePixel24(rowBuf + static_cast<size_t>(sx) * 3, srcRow[sx]);
                }
                memcpy(dst + static_cast<size_t>(sy) * dstPitch, rowBuf, static_cast<size_t>(copyW) * 3);
            }
            return;
        }
        if (mRotateBuf.size() < totalBytes) {
            mRotateBuf.assign(totalBytes, 0);
        }
        uint8_t *stage24 = mRotateBuf.data();
        if (mPanelRotation == 270) {
            const int copyW = std::min(srcW, dstH);
            const int copyH = std::min(srcH, dstW);
            const int srcYBase = (srcH > dstW) ? (srcH - dstW) / 2 : 0;
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow =
                    reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                for (int sx = 0; sx < copyW; ++sx) {
                    size_t off = static_cast<size_t>(copyW - 1 - sx) * dstPitch + static_cast<size_t>(sy) * 3;
                    writePixel24(stage24 + off, srcRow[sx]);
                }
            }
        } else if (mPanelRotation == 90) {
            const int copyW = std::min(srcW, dstH);
            const int copyH = std::min(srcH, dstW);
            const int srcYBase = (srcH > dstW) ? (srcH - dstW) / 2 : 0;
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow =
                    reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                for (int sx = 0; sx < copyW; ++sx) {
                    size_t off = static_cast<size_t>(sx) * dstPitch + static_cast<size_t>(copyH - 1 - sy) * 3;
                    writePixel24(stage24 + off, srcRow[sx]);
                }
            }
        } else if (mPanelRotation == 180) {
            const int copyW = std::min(srcW, dstW);
            const int copyH = std::min(srcH, dstH);
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow =
                    reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                uint8_t *dstRow = stage24 + static_cast<size_t>(copyH - 1 - sy) * dstPitch;
                for (int sx = 0; sx < copyW; ++sx) {
                    writePixel24(dstRow + static_cast<size_t>(copyW - 1 - sx) * 3, srcRow[sx]);
                }
            }
        }
        memcpy(dst, mRotateBuf.data(), totalBytes);
    } else {
        // 32-bpp XRGB8888: stage rotated pixels in cached RAM, then burst-memcpy to write-combine DRM BO
        const uint32_t dstStride32 = dstPitch >> 2;
        if (mPanelRotation == 0) {
            const int copyW = std::min(srcW, dstW);
            const int copyH = std::min(srcH, dstH);
            for (int sy = 0; sy < copyH; ++sy) {
                const uint8_t *srcRow = srcBase + sy * srcStride;
                uint8_t *dstRow = dst + static_cast<size_t>(sy) * dstPitch;
                memcpy(dstRow, srcRow, static_cast<size_t>(copyW) * 4);
            }
            return;
        }

        if (mRotateBuf.size() < totalBytes) {
            mRotateBuf.assign(totalBytes, 0);
        }
        uint32_t *stage32 = reinterpret_cast<uint32_t *>(mRotateBuf.data());

        if (mPanelRotation == 270) {
            const int copyW = std::min(srcW, dstH);
            const int copyH = std::min(srcH, dstW);
            const int srcYBase = (srcH > dstW) ? (srcH - dstW) / 2 : 0;
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy0 = 0; sy0 < copyH; sy0 += kTile) {
                const int syEnd = std::min(sy0 + kTile, copyH);
                for (int sx0 = 0; sx0 < copyW; sx0 += kTile) {
                    const int sxEnd = std::min(sx0 + kTile, copyW);
                    for (int sy = sy0; sy < syEnd; ++sy) {
                        const uint32_t *__restrict srcRow =
                            reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                        uint32_t *__restrict dstCol = stage32 + sy;
                        uint32_t dstOffset = static_cast<uint32_t>(copyW - 1 - sx0) * dstStride32;
                        for (int sx = sx0; sx < sxEnd; ++sx) {
                            dstCol[dstOffset] = srcRow[sx];
                            dstOffset -= dstStride32;
                        }
                    }
                }
            }
        } else if (mPanelRotation == 90) {
            const int copyW = std::min(srcW, dstH);
            const int copyH = std::min(srcH, dstW);
            const int srcYBase = (srcH > dstW) ? (srcH - dstW) / 2 : 0;
            if (copyW <= 0 || copyH <= 0) return;
            for (int sy0 = 0; sy0 < copyH; sy0 += kTile) {
                const int syEnd = std::min(sy0 + kTile, copyH);
                for (int sx0 = 0; sx0 < copyW; sx0 += kTile) {
                    const int sxEnd = std::min(sx0 + kTile, copyW);
                    for (int sy = sy0; sy < syEnd; ++sy) {
                        const uint32_t *__restrict srcRow =
                            reinterpret_cast<const uint32_t *>(srcBase + (srcYBase + sy) * srcStride);
                        uint32_t *__restrict dstCol = stage32 + (copyH - 1 - sy);
                        uint32_t dstOffset = static_cast<uint32_t>(sx0) * dstStride32;
                        for (int sx = sx0; sx < sxEnd; ++sx) {
                            dstCol[dstOffset] = srcRow[sx];
                            dstOffset += dstStride32;
                        }
                    }
                }
            }
        } else if (mPanelRotation == 180) {
            const int copyW = std::min(srcW, dstW);
            const int copyH = std::min(srcH, dstH);
            for (int sy = 0; sy < copyH; ++sy) {
                const uint32_t *__restrict srcRow = reinterpret_cast<const uint32_t *>(srcBase + sy * srcStride);
                uint32_t *__restrict dstRow = stage32 + static_cast<uint32_t>(copyH - 1 - sy) * dstStride32;
                for (int sx = 0; sx < copyW; ++sx) {
                    dstRow[copyW - 1 - sx] = srcRow[sx];
                }
            }
        }
        memcpy(dst, mRotateBuf.data(), totalBytes);
    }
}

void KmsDisplayBackend::renderAndPresent(const std::function<void(cairo_t *cr)> &paintFn) {
    renderAndPresent([&paintFn](cairo_t *cr, const std::vector<DirtyRectI> &) {
        if (paintFn) paintFn(cr);
    }, nullptr);
}

void KmsDisplayBackend::renderAndPresent(
    const std::function<void(cairo_t *cr, const std::vector<DirtyRectI> &activeClipRects)> &paintFn,
    const DirtyRectSet *canvasDamage) {
    if (!mCanvasCr || !mCanvasSurface || !paintFn) return;

    const int srcW = cairo_image_surface_get_width(mCanvasSurface);
    const int srcH = cairo_image_surface_get_height(mCanvasSurface);
    const int srcStride = cairo_image_surface_get_stride(mCanvasSurface);

    DirtyRectSet effCanvasDmg(srcW, srcH);
    if (!mCanvasValid || !canvasDamage) {
        effCanvasDmg.markFull();
    } else {
        effCanvasDmg = *canvasDamage;
    }

    auto determineBackGen = [&]() -> uint64_t {
#if defined(OF_HAVE_DRM)
        if (mDrmFd >= 0) return mBuffers[1 - mFrontBuf].paintedGen;
#endif
        if (mFbDoubleBuffered && mFbFd >= 0) return mFbPageGen[1 - mFbFrontPage];
        return mFbPageGen[0];
    };

    if (effCanvasDmg.empty() && mCanvasValid && mRotateBufValid &&
        determineBackGen() == mTargetDamageHistory.currentGen() &&
        mTargetDamageHistory.currentGen() > 0) {
        mLastDirtyRectCount = 0;
        mLastDirtyAreaPct = 0;
        return;
    }

    int64_t t0 = kmsMonotonicUs();
    int64_t tPaint = t0;
    if (!effCanvasDmg.empty()) {
        std::vector<DirtyRectI> clipVec;
        cairo_save(mCanvasCr);
        if (!effCanvasDmg.isFull()) {
            clipVec = effCanvasDmg.rects();
            for (const auto &dr : clipVec) {
                cairo_rectangle(mCanvasCr,
                                static_cast<double>(dr.x), static_cast<double>(dr.y),
                                static_cast<double>(dr.w), static_cast<double>(dr.h));
            }
            cairo_clip(mCanvasCr);
        }
        paintFn(mCanvasCr, clipVec);
        cairo_restore(mCanvasCr);
        cairo_surface_flush(mCanvasSurface);
        mCanvasValid = true;
        tPaint = kmsMonotonicUs();
        mLastPaintUs = tPaint - t0;
    } else {
        mLastPaintUs = 0;
    }

    auto recordFrameTiming = [&](int64_t totalUs) {
        mLastFrameUs = totalUs;
        mRecentFrameUs[mFrameCount % kFrameHistCap] = totalUs;
        ++mFrameCount;
        if (mFrameHistCount < kFrameHistCap) ++mFrameHistCount;
    };

    const uint8_t *srcBase = cairo_image_surface_get_data(mCanvasSurface);

    auto updateStageAndCopy = [&](uint8_t *dst, uint32_t dstPitch, int dstW, int dstH,
                                  int dstBpp, uint64_t &ioBufGen) {
        const size_t totalBytes = static_cast<size_t>(dstPitch) * static_cast<size_t>(dstH);
        if (mRotateBuf.size() < totalBytes) {
            mRotateBuf.assign(totalBytes, 0);
            mRotateBufValid = false;
        }
        DirtyRectSet rotSrcDmg = effCanvasDmg;
        if (!mRotateBufValid) {
            rotSrcDmg.reset(srcW, srcH);
            rotSrcDmg.markFull();
        }
        if (!rotSrcDmg.empty()) {
            DirtyRectSet stageDmg = rotateArgb32DirtyRegionToStage(
                srcBase, srcW, srcH, srcStride,
                mRotateBuf.data(), dstPitch, dstW, dstH, dstBpp,
                mPanelRotation, rotSrcDmg);
            mRotateBufValid = true;
            if (!stageDmg.empty() || mTargetDamageHistory.currentGen() == 0) {
                if (stageDmg.empty()) stageDmg.markFull();
                mTargetDamageHistory.pushFrameDamage(stageDmg);
            }
        }
        DirtyRectSet copyDmg = mTargetDamageHistory.damageSince(ioBufGen, dstW, dstH);
        mLastDirtyRectCount = copyDmg.isFull() ? 1 : copyDmg.rects().size();
        mLastDirtyAreaPct = copyDmg.areaPercent();
        copyStageRegionToTarget(dst, mRotateBuf.data(), dstPitch, dstW, dstH, dstBpp, copyDmg);
        ioBufGen = mTargetDamageHistory.currentGen();
    };

#if defined(OF_HAVE_DRM)
    if (mDrmFd >= 0) {
        int backIdx = 1 - mFrontBuf;
        DumbBuffer &back = mBuffers[backIdx];
        updateStageAndCopy(back.map, back.pitch, static_cast<int>(back.width),
                           static_cast<int>(back.height), mDrmBpp, back.paintedGen);
        int64_t tBlit = kmsMonotonicUs();
        mLastBlitRotateUs = tBlit - tPaint;

        if (mNeedSetCrtc) {
            applyConnectorDpms(DRM_MODE_DPMS_ON);
            drmModeModeInfo activeMode{};
            memcpy(&activeMode, mModeStorage, sizeof(activeMode));
            if (drmModeSetCrtc(mDrmFd, mCrtcId, back.fbId, 0, 0, &mConnId, 1, &activeMode) == 0) {
                mFrontBuf = backIdx;
                mNeedSetCrtc = false;
                mFlipPending = false;
            }
        } else {
            int rc = drmModePageFlip(mDrmFd, mCrtcId, back.fbId, DRM_MODE_PAGE_FLIP_EVENT, this);
            if (rc == 0) {
                mFrontBuf = backIdx;
                mFlipPending = true;
                mFlipSubmitMs = kmsMonotonicMs();
            } else {
                // Fallback to synchronous SetCrtc if CRTC wasn't bound or resumed from DPMS Off
                applyConnectorDpms(DRM_MODE_DPMS_ON);
                drmModeModeInfo activeMode{};
                memcpy(&activeMode, mModeStorage, sizeof(activeMode));
                if (drmModeSetCrtc(mDrmFd, mCrtcId, back.fbId, 0, 0, &mConnId, 1, &activeMode) == 0) {
                    mFrontBuf = backIdx;
                }
                mFlipPending = false;
            }
        }
        int64_t tEnd = kmsMonotonicUs();
        mLastPresentIoctlUs = tEnd - tBlit;
        recordFrameTiming(tEnd - t0);
        return;
    }
#endif
    if (mFbMap && mFbMapSize > 0 && mFbPitch > 0) {
        const int safeFbH = static_cast<int>(
            std::min<size_t>(static_cast<size_t>(std::max(0, mFbH)), mFbMapSize / mFbPitch));
        if (safeFbH <= 0) return;
        const size_t pageBytes = static_cast<size_t>(mFbPitch) * static_cast<size_t>(safeFbH);
        if (mFbDoubleBuffered && pageBytes * 2 > mFbMapSize) {
            mFbDoubleBuffered = false;
        }
        if (mFbDoubleBuffered && mFbFd >= 0) {
            const int backPage = 1 - mFbFrontPage;
            updateStageAndCopy(mFbMap + static_cast<size_t>(backPage) * pageBytes,
                               mFbPitch, mFbW, safeFbH, mFbBpp, mFbPageGen[backPage]);
            int64_t tBlit = kmsMonotonicUs();
            mLastBlitRotateUs = tBlit - tPaint;

            struct fb_var_screeninfo vinfo{};
            bool haveVinfo = mHasFbVinfo;
            if (haveVinfo) {
                memcpy(&vinfo, mFbVinfoStorage, sizeof(vinfo));
            } else if (ioctl(mFbFd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
                memcpy(mFbVinfoStorage, &vinfo, sizeof(vinfo));
                mHasFbVinfo = true;
                haveVinfo = true;
            }
            if (haveVinfo) {
                vinfo.xoffset = 0;
                vinfo.yoffset = static_cast<uint32_t>(backPage * safeFbH);
                if (ioctl(mFbFd, FBIOPAN_DISPLAY, &vinfo) == 0) {
                    mFbFrontPage = backPage;
                    memcpy(mFbVinfoStorage, &vinfo, sizeof(vinfo));
                } else {
                    ++mPanFailCount;
                    mFbDoubleBuffered = false;
                    vinfo.yoffset = 0;
                    (void)ioctl(mFbFd, FBIOPAN_DISPLAY, &vinfo);
                    memcpy(mFbVinfoStorage, &vinfo, sizeof(vinfo));
                    DirtyRectSet fullCopy(mFbW, safeFbH);
                    fullCopy.markFull();
                    copyStageRegionToTarget(mFbMap, mRotateBuf.data(), mFbPitch, mFbW, safeFbH, mFbBpp, fullCopy);
                    mTargetDamageHistory.invalidateAll();
                    mFbPageGen[0] = mFbPageGen[1] = 0;
                }
            } else {
                DirtyRectSet fullCopy(mFbW, safeFbH);
                fullCopy.markFull();
                copyStageRegionToTarget(mFbMap, mRotateBuf.data(), mFbPitch, mFbW, safeFbH, mFbBpp, fullCopy);
                mTargetDamageHistory.invalidateAll();
                mFbPageGen[0] = mFbPageGen[1] = 0;
            }
            mLastPresentIoctlUs = kmsMonotonicUs() - tBlit;
        } else {
            updateStageAndCopy(mFbMap, mFbPitch, mFbW, safeFbH, mFbBpp, mFbPageGen[0]);
            mLastBlitRotateUs = kmsMonotonicUs() - tPaint;
            mLastPresentIoctlUs = 0;
        }
        mLastFbPresentMs = kmsMonotonicMs();
    }

    recordFrameTiming(kmsMonotonicUs() - t0);
}

void KmsDisplayBackend::emitMappedTouch(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs, uint32_t pointerSlot) {
    int x = rawX - mTpXOffset;
    int y = rawY - mTpYOffset;
    const int contentW = (mContentW > 0) ? mContentW : mLogicalW;
    const int contentH = (mContentH > 0) ? mContentH : mLogicalH;
    double sx = 0.0;
    double sy = 0.0;

    switch (mTpDirection) {
        case 90:
            sx = static_cast<double>(y);
            sy = static_cast<double>(mStripOffsetY + (contentH - 1 - x));
            break;
        case 180:
            sx = static_cast<double>(contentW - 1 - x);
            sy = static_cast<double>(mStripOffsetY + (contentH - 1 - y));
            break;
        case 270:
            sx = static_cast<double>(mLogicalW - 1 - y);
            sy = static_cast<double>(mStripOffsetY + x);
            break;
        default: // 0
            sx = static_cast<double>(x);
            sy = static_cast<double>(mStripOffsetY + y);
            break;
    }

    sx = std::clamp(sx, 0.0, static_cast<double>(mLogicalW - 1));
    sy = std::clamp(sy, 0.0, static_cast<double>(mLogicalH - 1));

    if (pointerSlot == 0) {
        TouchDiagSample sample;
        sample.tsMs = eventTimeMs;
        sample.phase = static_cast<uint8_t>(phase);
        sample.rawX = rawX;
        sample.rawY = rawY;
        sample.logicalX = static_cast<float>(sx);
        sample.logicalY = static_cast<float>(sy);
        sample.droppedSynthetic = false;
        mTouchRing[mTouchRingHead] = sample;
        mTouchRingHead = (mTouchRingHead + 1) % kTouchRingCap;
        if (mTouchRingCount < kTouchRingCap) ++mTouchRingCount;
    }

    if (!mTouchCb) return;
    mTouchCb(phase, sx, sy, eventTimeMs, pointerSlot);
}

void KmsDisplayBackend::drainTslibEvents() {
#if defined(OF_HAVE_TSLIB)
    if (!mTs) return;

    struct ts_sample_mt *sampMt[1] = {nullptr};
    struct ts_sample_mt mtSlot{};
    sampMt[0] = &mtSlot;

    bool havePendingMove = false;
    int pendingMoveX = mLastRawX;
    int pendingMoveY = mLastRawY;
    int64_t pendingMoveMs = 0;

    for (int iter = 0; iter < 64; ++iter) {
        int ret = ts_read_mt(mTs, sampMt, 1, 1);
        if (ret == 0 || (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            break;
        }
        if (ret < 0) {
            // Fallback to single-touch ts_read if driver doesn't emit MT
            struct ts_sample samp{};
            ret = ts_read(mTs, &samp, 1);
            if (ret <= 0) break;
            int64_t evMs = kmsMonotonicMs();
            bool pressed = (samp.pressure > 0);
            if (pressed) {
                mLastRawX = samp.x;
                mLastRawY = samp.y;
                if (!mTouchDown) {
                    mTouchDown = true;
                    havePendingMove = false;
                    emitMappedTouch(TouchPhase::Down, mLastRawX, mLastRawY, evMs);
                } else {
                    havePendingMove = true;
                    pendingMoveX = mLastRawX;
                    pendingMoveY = mLastRawY;
                    pendingMoveMs = evMs;
                }
            } else if (mTouchDown) {
                if (havePendingMove) {
                    emitMappedTouch(TouchPhase::Move, pendingMoveX, pendingMoveY, pendingMoveMs);
                    havePendingMove = false;
                }
                mTouchDown = false;
                emitMappedTouch(TouchPhase::Up, samp.x, samp.y, evMs);
            }
            continue;
        }
        if (!(mtSlot.valid & TSLIB_MT_VALID)) continue;

        int64_t evMs = kmsMonotonicMs();
        bool pressed = (mtSlot.pressure > 0 && mtSlot.tracking_id != -1 && mtSlot.pen_down != 0);
        if (pressed) {
            mLastRawX = mtSlot.x;
            mLastRawY = mtSlot.y;
            if (!mTouchDown) {
                mTouchDown = true;
                havePendingMove = false;
                emitMappedTouch(TouchPhase::Down, mLastRawX, mLastRawY, evMs);
            } else {
                havePendingMove = true;
                pendingMoveX = mLastRawX;
                pendingMoveY = mLastRawY;
                pendingMoveMs = evMs;
            }
        } else if (mTouchDown) {
            if (havePendingMove) {
                emitMappedTouch(TouchPhase::Move, pendingMoveX, pendingMoveY, pendingMoveMs);
                havePendingMove = false;
            }
            mTouchDown = false;
            emitMappedTouch(TouchPhase::Up, mLastRawX, mLastRawY, evMs);
        }
    }

    if (havePendingMove && mTouchDown) {
        emitMappedTouch(TouchPhase::Move, pendingMoveX, pendingMoveY, pendingMoveMs);
    }
#endif
}

void KmsDisplayBackend::drainEvdevEvents() {
    if (mTouchFd < 0) return;

    auto scaleAxis = [](int val, int minV, int maxV, int span, int tpOffset) -> int {
        if (maxV <= minV || span <= 1) return val;
        if (minV == 0 && (maxV == span || maxV + 1 == span)) return val;
        // Uncropped 1:1 touch sensor over an offset strip viewport (e.g. X5 480px sensor over 254px strip, tpXOffset=113)
        if (minV == 0 && tpOffset > 0 && (maxV + 1 >= span + tpOffset) &&
            (maxV + 1 <= span + tpOffset * 2 + 32)) {
            return val;
        }
        double norm = static_cast<double>(val - minV) / static_cast<double>(maxV - minV);
        return static_cast<int>(norm * static_cast<double>(span - 1) + 0.5);
    };

    const int xTargetSpan = (mTpDirection == 90 || mTpDirection == 270) ? mLogicalH : mLogicalW;
    const int yTargetSpan = (mTpDirection == 90 || mTpDirection == 270) ? mLogicalW : mLogicalH;

    auto isSyntheticTapCoord = [&](int rawVal, int maxV, int span) -> bool {
        if (!mFilterSyntheticTap) return false;
        int limit = (maxV > 0) ? maxV : span;
        return limit > 0 && (rawVal > limit + 16 || (limit < 1000 && rawVal >= 1000));
    };

    bool syncPendingDown[5]{};
    bool syncPendingUp[5]{};
    bool frameHasSyntheticCoord[5]{};
    bool havePendingMove[5]{};
    int pendingMoveX[5]{};
    int pendingMoveY[5]{};
    int64_t pendingMoveMs[5]{};
    for (int s = 0; s < 5; ++s) {
        pendingMoveX[s] = mEvdevSlots[s].lastRawX;
        pendingMoveY[s] = mEvdevSlots[s].lastRawY;
    }

    struct input_event ev[64];
    for (;;) {
        ssize_t n = read(mTouchFd, ev, sizeof(ev));
        if (n <= 0) break;
        size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
        for (size_t i = 0; i < count; ++i) {
            const auto &e = ev[i];
            if (e.type == EV_ABS) {
                if (e.code == ABS_MT_SLOT) {
                    mEvdevSlot = e.value;
                } else if (mEvdevSlot >= 0 && mEvdevSlot < 5) {
                    int s = mEvdevSlot;
                    auto &st = mEvdevSlots[s];
                    if (e.code == ABS_MT_POSITION_X || (s == 0 && e.code == ABS_X)) {
                        if (isSyntheticTapCoord(e.value, mEvdevMaxX, xTargetSpan)) {
                            frameHasSyntheticCoord[s] = true;
                            st.syntheticFrame = true;
                            st.rawXIsSynthetic = true;
                        } else {
                            st.rawXIsSynthetic = false;
                            st.lastRawX = scaleAxis(e.value, mEvdevMinX, mEvdevMaxX, xTargetSpan, mTpXOffset);
                            st.hasCoords = true;
                            if (s == 0) mLastRawX = st.lastRawX;
                        }
                    } else if (e.code == ABS_MT_POSITION_Y || (s == 0 && e.code == ABS_Y)) {
                        if (isSyntheticTapCoord(e.value, mEvdevMaxY, yTargetSpan)) {
                            frameHasSyntheticCoord[s] = true;
                            st.syntheticFrame = true;
                            st.rawYIsSynthetic = true;
                        } else {
                            st.rawYIsSynthetic = false;
                            st.lastRawY = scaleAxis(e.value, mEvdevMinY, mEvdevMaxY, yTargetSpan, mTpYOffset);
                            st.hasCoords = true;
                            if (s == 0) mLastRawY = st.lastRawY;
                        }
                    } else if (e.code == ABS_MT_TRACKING_ID) {
                        mEvdevMtActive = true;
                        if (e.value >= 0) syncPendingDown[s] = true;
                        else syncPendingUp[s] = true;
                    }
                }
            } else if (e.type == EV_KEY && e.code == BTN_TOUCH) {
                if (e.value != 0) {
                    if (!mEvdevMtActive) syncPendingDown[0] = true;
                } else {
                    for (int s = 0; s < 5; ++s) {
                        if (mEvdevSlots[s].down) syncPendingUp[s] = true;
                    }
                }
            } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                int64_t evMs = kmsMonotonicMs();
                for (int s = 0; s < 5; ++s) {
                    auto &st = mEvdevSlots[s];
                    if (!frameHasSyntheticCoord[s] && st.hasCoords && !st.rawXIsSynthetic && !st.rawYIsSynthetic) {
                        st.syntheticFrame = false;
                    }
                    const bool isSynthSlot = st.syntheticFrame || st.rawXIsSynthetic || st.rawYIsSynthetic;
                    if (isSynthSlot) {
                        if (s == 0) {
                            ++mSyntheticDropCount;
                            TouchDiagSample dropSample;
                            dropSample.tsMs = evMs;
                            dropSample.phase = static_cast<uint8_t>(syncPendingDown[s] ? TouchPhase::Down : (syncPendingUp[s] ? TouchPhase::Up : TouchPhase::Move));
                            dropSample.rawX = st.lastRawX;
                            dropSample.rawY = st.lastRawY;
                            dropSample.droppedSynthetic = true;
                            mTouchRing[mTouchRingHead] = dropSample;
                            mTouchRingHead = (mTouchRingHead + 1) % kTouchRingCap;
                            if (mTouchRingCount < kTouchRingCap) ++mTouchRingCount;
                        }
                        if (st.down) {
                            // Keep active real finger alive across stock keep-awake synthetic taps
                            st.synthHoldUntilMs = evMs + 180;
                            havePendingMove[s] = false;
                        }
                        if (syncPendingUp[s] && !st.down) {
                            st.syntheticFrame = false;
                        } else if (!syncPendingDown[s]) {
                            st.syntheticFrame = false;
                        }
                        frameHasSyntheticCoord[s] = false;
                        st.hasCoords = false;
                        syncPendingDown[s] = false;
                        syncPendingUp[s] = false;
                        continue;
                    }
                    if (st.down && st.synthHoldUntilMs > 0) {
                        st.synthHoldUntilMs = 0;
                        if (syncPendingDown[s]) {
                            syncPendingDown[s] = false;
                            if (st.hasCoords && !syncPendingUp[s]) {
                                havePendingMove[s] = true;
                                pendingMoveX[s] = st.lastRawX;
                                pendingMoveY[s] = st.lastRawY;
                                pendingMoveMs[s] = evMs;
                            }
                        }
                    }
                    if (syncPendingDown[s] && !st.down) {
                        st.down = true;
                        st.synthHoldUntilMs = 0;
                        syncPendingDown[s] = false;
                        havePendingMove[s] = false;
                        emitMappedTouch(TouchPhase::Down, st.lastRawX, st.lastRawY, evMs, static_cast<uint32_t>(s));
                    } else if (syncPendingUp[s] && st.down) {
                        if (havePendingMove[s]) {
                            emitMappedTouch(TouchPhase::Move, pendingMoveX[s], pendingMoveY[s], pendingMoveMs[s], static_cast<uint32_t>(s));
                            havePendingMove[s] = false;
                        }
                        st.down = false;
                        st.synthHoldUntilMs = 0;
                        syncPendingUp[s] = false;
                        emitMappedTouch(TouchPhase::Up, st.lastRawX, st.lastRawY, evMs, static_cast<uint32_t>(s));
                    } else if (st.down && st.hasCoords) {
                        havePendingMove[s] = true;
                        pendingMoveX[s] = st.lastRawX;
                        pendingMoveY[s] = st.lastRawY;
                        pendingMoveMs[s] = evMs;
                    }
                    frameHasSyntheticCoord[s] = false;
                    st.hasCoords = false;
                    syncPendingDown[s] = false;
                    syncPendingUp[s] = false;
                }
                bool anyDown = false;
                for (int s = 0; s < 5; ++s) {
                    if (mEvdevSlots[s].down) { anyDown = true; break; }
                }
                mTouchDown = anyDown;
            }
        }
    }

    for (int s = 0; s < 5; ++s) {
        if (havePendingMove[s] && mEvdevSlots[s].down) {
            emitMappedTouch(TouchPhase::Move, pendingMoveX[s], pendingMoveY[s], pendingMoveMs[s], static_cast<uint32_t>(s));
        }
    }
}

void KmsDisplayBackend::appendPollFds(std::vector<struct pollfd> &pfds) const {
    if (mDrmFd >= 0) {
        pfds.push_back(pollfd{mDrmFd, POLLIN, 0});
    }
    if (mTouchFd >= 0) {
        pfds.push_back(pollfd{mTouchFd, POLLIN, 0});
    }
}

void KmsDisplayBackend::processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) {
    size_t idx = startIdx;
    if (mDrmFd >= 0) {
#if defined(OF_HAVE_DRM)
        if (idx < pfds.size() && (pfds[idx].revents & POLLIN)) {
            drmEventContext evCtx{};
            evCtx.version = DRM_EVENT_CONTEXT_VERSION;
            evCtx.page_flip_handler = drmPageFlipHandler;
            drmHandleEvent(mDrmFd, &evCtx);
        }
#endif
        ++idx;
    }
    if (mTouchFd >= 0) {
        if (idx < pfds.size() && (pfds[idx].revents & POLLIN)) {
            if (mTs) drainTslibEvents();
            else drainEvdevEvents();
        }
    }
}

int64_t KmsDisplayBackend::checkTouchTimers(int64_t nowMs) {
    int64_t best = -1;
    for (int s = 0; s < 5; ++s) {
        auto &st = mEvdevSlots[s];
        if (st.down && st.synthHoldUntilMs > 0) {
            if (nowMs >= st.synthHoldUntilMs) {
                st.down = false;
                st.synthHoldUntilMs = 0;
                st.hasCoords = false;
                st.syntheticFrame = false;
                emitMappedTouch(TouchPhase::Up, st.lastRawX, st.lastRawY, nowMs, static_cast<uint32_t>(s));
            } else {
                int64_t rem = st.synthHoldUntilMs - nowMs;
                if (best < 0 || rem < best) best = rem;
            }
        }
    }
    bool anyDown = false;
    for (int s = 0; s < 5; ++s) {
        if (mEvdevSlots[s].down) { anyDown = true; break; }
    }
    mTouchDown = anyDown;
    return best;
}

std::string KmsDisplayBackend::rendererName() const {
    if (mDrmFd >= 0) {
        return "Cairo-KMS(" + std::to_string(mModeW) + "x" + std::to_string(mModeH) +
               "@" + std::to_string(mDrmBpp) + "bpp)";
    }
    if (mFbFd >= 0) {
        return "Cairo-FBDEV(" + std::to_string(mFbW) + "x" + std::to_string(mFbH) + ")";
    }
    return "Cairo-KMS";
}

bool KmsDisplayBackend::captureRawFramebufferPng(const std::string &outPath) const {
    if (outPath.empty()) return false;
    const uint8_t *src = nullptr;
    uint32_t pitch = 0;
    int w = 0;
    int h = 0;
    int bpp = 0;
    if (mDrmFd >= 0) {
        const DumbBuffer &front = mBuffers[mFrontBuf];
        src = front.map;
        pitch = front.pitch;
        w = static_cast<int>(front.width);
        h = static_cast<int>(front.height);
        bpp = mDrmBpp;
    } else if (mFbMap && mFbW > 0 && mFbH > 0) {
        const size_t pageBytes = static_cast<size_t>(mFbPitch) * static_cast<size_t>(mFbH);
        const size_t offset = mFbDoubleBuffered ? (static_cast<size_t>(mFbFrontPage) * pageBytes) : 0;
        if (offset + static_cast<size_t>(mFbPitch) * static_cast<size_t>(mFbH) <= mFbMapSize) {
            src = mFbMap + offset;
            pitch = mFbPitch;
            w = mFbW;
            h = mFbH;
            bpp = mFbBpp;
        }
    }
    if (!src || w <= 0 || h <= 0 || pitch == 0) return false;

    cairo_surface_t *snap = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    if (!snap || cairo_surface_status(snap) != CAIRO_STATUS_SUCCESS) {
        if (snap) cairo_surface_destroy(snap);
        return false;
    }
    uint8_t *dstBase = cairo_image_surface_get_data(snap);
    const int dstStride = cairo_image_surface_get_stride(snap);
    for (int y = 0; y < h; ++y) {
        if (bpp == 16) {
            const uint16_t *srow = reinterpret_cast<const uint16_t *>(src + static_cast<size_t>(y) * pitch);
            uint32_t *drow = reinterpret_cast<uint32_t *>(dstBase + y * dstStride);
            for (int x = 0; x < w; ++x) {
                uint16_t px = srow[x];
                uint32_t r = ((px >> 11) & 0x1Fu) * 255u / 31u;
                uint32_t g = ((px >> 5) & 0x3Fu) * 255u / 63u;
                uint32_t b = (px & 0x1Fu) * 255u / 31u;
                drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        } else {
            const uint32_t *srow = reinterpret_cast<const uint32_t *>(src + static_cast<size_t>(y) * pitch);
            uint32_t *drow = reinterpret_cast<uint32_t *>(dstBase + y * dstStride);
            for (int x = 0; x < w; ++x) {
                drow[x] = srow[x] | 0xFF000000u;
            }
        }
    }
    cairo_surface_mark_dirty(snap);
    cairo_status_t st = cairo_surface_write_to_png(snap, outPath.c_str());
    cairo_surface_destroy(snap);
    return st == CAIRO_STATUS_SUCCESS;
}

std::string KmsDisplayBackend::exportDisplayDiagJson() const {
    int64_t avgFrameUs = 0;
    int64_t maxFrameUs = 0;
    if (mFrameHistCount > 0) {
        int64_t sum = 0;
        for (size_t i = 0; i < mFrameHistCount; ++i) {
            sum += mRecentFrameUs[i];
            if (mRecentFrameUs[i] > maxFrameUs) maxFrameUs = mRecentFrameUs[i];
        }
        avgFrameUs = sum / static_cast<int64_t>(mFrameHistCount);
    }
    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"backend\":\"%s\",\"screenOn\":%s,"
             "\"logicalW\":%d,\"logicalH\":%d,\"panelRotation\":%d,"
             "\"fbName\":\"%s\",\"fbW\":%d,\"fbH\":%d,\"fbYVirt\":%u,\"fbPitch\":%u,\"fbBpp\":%d,"
             "\"fbDoubleBuffered\":%s,\"fbFrontPage\":%d,\"panFailCount\":%llu,"
             "\"drmW\":%u,\"drmH\":%u,\"drmBpp\":%d,\"flipPending\":%s,"
             "\"frameCount\":%llu,\"lastFrameUs\":%lld,\"lastPaintUs\":%lld,"
             "\"lastBlitRotateUs\":%lld,\"lastPresentIoctlUs\":%lld,"
             "\"avgFrameUs\":%lld,\"maxFrameUs\":%lld,"
             "\"lastDirtyRects\":%zu,\"lastDirtyAreaPct\":%d}",
             (mDrmFd >= 0) ? "drm" : ((mFbFd >= 0) ? "fbdev" : "none"),
             mScreenOn ? "true" : "false",
             mLogicalW, mLogicalH, mPanelRotation,
             mFbName.c_str(), mFbW, mFbH, mFbYVirt, mFbPitch, mFbBpp,
             mFbDoubleBuffered ? "true" : "false", mFbFrontPage,
             static_cast<unsigned long long>(mPanFailCount),
             mModeW, mModeH, mDrmBpp, mFlipPending ? "true" : "false",
             static_cast<unsigned long long>(mFrameCount),
             static_cast<long long>(mLastFrameUs),
             static_cast<long long>(mLastPaintUs),
             static_cast<long long>(mLastBlitRotateUs),
             static_cast<long long>(mLastPresentIoctlUs),
             static_cast<long long>(avgFrameUs),
             static_cast<long long>(maxFrameUs),
             mLastDirtyRectCount,
             mLastDirtyAreaPct);
    return buf;
}

void KmsDisplayBackend::clearTouchDiag() {
    mTouchRingHead = 0;
    mTouchRingCount = 0;
    mSyntheticDropCount = 0;
}

bool KmsDisplayBackend::lastTouchSample(float &outLx, float &outLy, TouchPhase &outPhase, int64_t &outTsMs) const {
    for (size_t off = 0; off < mTouchRingCount; ++off) {
        size_t idx = (mTouchRingHead + kTouchRingCap - 1 - off) % kTouchRingCap;
        const auto &s = mTouchRing[idx];
        if (s.droppedSynthetic) continue;
        outLx = s.logicalX;
        outLy = s.logicalY;
        outPhase = static_cast<TouchPhase>(s.phase);
        outTsMs = s.tsMs;
        return true;
    }
    return false;
}

std::string KmsDisplayBackend::exportTouchDiagJson() const {
    auto phaseName = [](uint8_t p) -> const char * {
        switch (static_cast<TouchPhase>(p)) {
            case TouchPhase::Down: return "down";
            case TouchPhase::Move: return "move";
            case TouchPhase::Up: return "up";
            case TouchPhase::Cancel: return "cancel";
            default: return "unknown";
        }
    };
    std::string out;
    char hdr[512];
    snprintf(hdr, sizeof(hdr),
             "{\"driver\":\"%s\",\"device\":\"%s\",\"mt\":%s,"
             "\"minX\":%d,\"maxX\":%d,\"minY\":%d,\"maxY\":%d,"
             "\"tpDirection\":%d,\"tpXOffset\":%d,\"tpYOffset\":%d,"
             "\"filterSyntheticTap\":%s,\"syntheticDropCount\":%llu,\"samples\":[",
             mTs ? "tslib" : ((mTouchFd >= 0) ? "evdev" : "none"),
             mTouchDevPath.c_str(),
             mEvdevMtActive ? "true" : "false",
             mEvdevMinX, mEvdevMaxX, mEvdevMinY, mEvdevMaxY,
             mTpDirection, mTpXOffset, mTpYOffset,
             mFilterSyntheticTap ? "true" : "false",
             static_cast<unsigned long long>(mSyntheticDropCount));
    out = hdr;
    const size_t startIdx = (mTouchRingHead + kTouchRingCap - mTouchRingCount) % kTouchRingCap;
    for (size_t i = 0; i < mTouchRingCount; ++i) {
        if (i > 0) out += ",";
        const auto &s = mTouchRing[(startIdx + i) % kTouchRingCap];
        char sbuf[192];
        snprintf(sbuf, sizeof(sbuf),
                 "{\"tsMs\":%lld,\"phase\":\"%s\",\"rawX\":%d,\"rawY\":%d,"
                 "\"lx\":%.1f,\"ly\":%.1f,\"droppedSynthetic\":%s}",
                 static_cast<long long>(s.tsMs),
                 phaseName(s.phase),
                 s.rawX, s.rawY,
                 s.logicalX, s.logicalY,
                 s.droppedSynthetic ? "true" : "false");
        out += sbuf;
    }
    out += "]}";
    return out;
}

} // namespace openfalcon

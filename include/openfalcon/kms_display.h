// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/platform_config.h"

#include <cairo/cairo.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <poll.h>
#include <string>
#include <vector>

struct tsdev;

namespace openfalcon {

enum class TouchPhase : uint8_t;

class KmsDisplayBackend {
public:
    using TouchCallback = std::function<void(TouchPhase phase, double sx, double sy, int64_t eventTimeMs)>;

    KmsDisplayBackend() = default;
    ~KmsDisplayBackend();

    bool init(const RuntimePlatformProfile &profile, int logicalW, int logicalH);
    void shutdown();

    void setTouchCallback(TouchCallback cb) { mTouchCb = std::move(cb); }

    bool isReady() const { return mDrmFd >= 0 || mFbFd >= 0; }
    bool isDrm() const { return mDrmFd >= 0; }
    bool canPresentFrame(int64_t nowMs) const;
    int64_t nextFrameWaitMs(int64_t nowMs) const;

    void renderAndPresent(const std::function<void(cairo_t *cr)> &paintFn);
    void setScreenPower(bool on);

    void appendPollFds(std::vector<struct pollfd> &pfds) const;
    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx);

    std::string rendererName() const;
    int64_t lastFrameUs() const { return mLastFrameUs; }

    void onPageFlipComplete();

private:
    struct DumbBuffer {
        uint32_t fbId = 0;
        uint32_t handle = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t pitch = 0;
        uint64_t size = 0;
        uint8_t *map = nullptr;
    };

    bool initDrm(const RuntimePlatformProfile &profile);
    bool initFbdev(const RuntimePlatformProfile &profile);
    bool createDumbBuffer(DumbBuffer &buf, uint32_t w, uint32_t h, int bpp);
    void destroyDumbBuffer(DumbBuffer &buf);
    uint32_t findDpmsPropertyId();
    void applyConnectorDpms(int dpmsValue);

    bool initTouch(const RuntimePlatformProfile &profile);
    void shutdownTouch();
    void drainTslibEvents();
    void drainEvdevEvents();
    void emitMappedTouch(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs);

    void blitCanvasToTarget(uint8_t *dst, uint32_t dstPitch, int dstW, int dstH, int dstBpp) const;

    TouchCallback mTouchCb;

    int mLogicalW = 640;
    int mLogicalH = 172;
    int mPanelRotation = 270;
    int mDrmBpp = 16;
    int mTpDirection = 0;
    int mTpXOffset = 0;
    int mTpYOffset = 0;

    // DRM/KMS state
    int mDrmFd = -1;
    uint32_t mConnId = 0;
    uint32_t mEncId = 0;
    uint32_t mCrtcId = 0;
    uint32_t mDpmsPropId = 0;
    bool mHasDpmsProp = false;
    bool mScreenOn = true;
    uint32_t mModeW = 0;
    uint32_t mModeH = 0;
    uint8_t mModeStorage[68]{}; // sizeof(drmModeModeInfo) on Linux is 68 bytes
    bool mHasMode = false;
    void *mSavedCrtc = nullptr;
    DumbBuffer mBuffers[2]{};
    int mFrontBuf = 0;
    bool mFlipPending = false;
    bool mNeedSetCrtc = false;
    int64_t mFlipSubmitMs = 0;

    // /dev/fb0 fallback state
    int mFbFd = -1;
    uint8_t *mFbMap = nullptr;
    size_t mFbMapSize = 0;
    uint32_t mFbPitch = 0;
    int mFbW = 0;
    int mFbH = 0;
    int mFbBpp = 16;

    // Persistent logical ARGB32 canvas + cached staging buffer for write-combine burst memcpy
    cairo_surface_t *mCanvasSurface = nullptr;
    cairo_t *mCanvasCr = nullptr;
    mutable std::vector<uint8_t> mRotateBuf;

    // Touch state (tslib + raw evdev fallback)
    struct tsdev *mTs = nullptr;
    int mTouchFd = -1;
    bool mTouchDown = false;
    bool mFilterSyntheticTap = false;
    bool mEvdevSyntheticFrame = false;
    int mLastRawX = 0;
    int mLastRawY = 0;
    bool mEvdevMtActive = false;
    bool mEvdevHasCoords = false;
    int mEvdevSlot = 0;
    int mEvdevMinX = 0;
    int mEvdevMaxX = 0;
    int mEvdevMinY = 0;
    int mEvdevMaxY = 0;

    int64_t mLastFrameUs = 0;
};

} // namespace openfalcon

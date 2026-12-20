// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dirty_region.h"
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
    using TouchCallback = std::function<void(TouchPhase phase, double sx, double sy, int64_t eventTimeMs, uint32_t pointerSlot)>;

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
    void renderAndPresent(const std::function<void(cairo_t *cr, const std::vector<DirtyRectI> &activeClipRects)> &paintFn,
                          const DirtyRectSet *canvasDamage);
    void setScreenPower(bool on);

    void appendPollFds(std::vector<struct pollfd> &pfds) const;
    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx);
    int64_t checkTouchTimers(int64_t nowMs);

    std::string rendererName() const;
    int64_t lastFrameUs() const { return mLastFrameUs; }
    bool captureRawFramebufferPng(const std::string &outPath) const;
    std::string exportDisplayDiagJson() const;
    std::string exportTouchDiagJson() const;
    void clearTouchDiag();
    bool lastTouchSample(float &outLx, float &outLy, TouchPhase &outPhase, int64_t &outTsMs) const;

    void onPageFlipComplete();

private:
    struct TouchDiagSample {
        int64_t tsMs = 0;
        uint8_t phase = 0;
        int rawX = 0;
        int rawY = 0;
        float logicalX = 0.0f;
        float logicalY = 0.0f;
        bool droppedSynthetic = false;
    };

    struct DumbBuffer {
        uint32_t fbId = 0;
        uint32_t handle = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t pitch = 0;
        uint64_t size = 0;
        uint8_t *map = nullptr;
        uint64_t paintedGen = 0;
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
    void emitMappedTouch(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs, uint32_t pointerSlot = 0);

    void blitCanvasToTarget(uint8_t *dst, uint32_t dstPitch, int dstW, int dstH, int dstBpp) const;

    TouchCallback mTouchCb;

    int mLogicalW = 640;
    int mLogicalH = 172;
    int mContentW = 640;
    int mContentH = 172;
    int mStripOffsetY = 0;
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

    // /dev/fb0 scanout & double-buffer panning state
    int mFbFd = -1;
    uint8_t *mFbMap = nullptr;
    size_t mFbMapSize = 0;
    uint32_t mFbPitch = 0;
    int mFbW = 0;
    int mFbH = 0;
    uint32_t mFbYVirt = 0;
    int mFbBpp = 16;
    bool mFbDoubleBuffered = false;
    int mFbFrontPage = 0;
    int64_t mLastFbPresentMs = 0;
    uint8_t mFbVinfoStorage[160]{};
    bool mHasFbVinfo = false;
    std::string mFbName;

    // Persistent logical ARGB32 canvas + cached staging buffer for write-combine burst memcpy
    cairo_surface_t *mCanvasSurface = nullptr;
    cairo_t *mCanvasCr = nullptr;
    mutable std::vector<uint8_t> mRotateBuf;
    bool mCanvasValid = false;
    bool mRotateBufValid = false;
    DamageHistoryRing mTargetDamageHistory;
    uint64_t mFbPageGen[2]{0, 0};
    size_t mLastDirtyRectCount = 0;
    int mLastDirtyAreaPct = 100;

    // Touch state (tslib + raw evdev fallback)
    struct tsdev *mTs = nullptr;
    int mTouchFd = -1;
    std::string mTouchDevPath;
    bool mTouchDown = false;
    bool mFilterSyntheticTap = false;
    bool mEvdevSyntheticFrame = false;
    int mLastRawX = 0;
    int mLastRawY = 0;
    bool mEvdevMtActive = false;
    bool mEvdevHasCoords = false;
    int mEvdevSlot = 0;
    struct EvdevSlotState {
        bool down = false;
        bool hasCoords = false;
        bool syntheticFrame = false;
        bool rawXIsSynthetic = false;
        bool rawYIsSynthetic = false;
        int lastRawX = 0;
        int lastRawY = 0;
        int64_t synthHoldUntilMs = 0;
    };
    EvdevSlotState mEvdevSlots[5]{};
    int mEvdevMinX = 0;
    int mEvdevMaxX = 0;
    int mEvdevMinY = 0;
    int mEvdevMaxY = 0;

    static constexpr size_t kTouchRingCap = 32;
    TouchDiagSample mTouchRing[kTouchRingCap]{};
    size_t mTouchRingHead = 0;
    size_t mTouchRingCount = 0;
    uint64_t mSyntheticDropCount = 0;

    int64_t mLastFrameUs = 0;
    int64_t mLastPaintUs = 0;
    int64_t mLastBlitRotateUs = 0;
    int64_t mLastPresentIoctlUs = 0;
    uint64_t mFrameCount = 0;
    uint64_t mPanFailCount = 0;
    static constexpr size_t kFrameHistCap = 60;
    int64_t mRecentFrameUs[kFrameHistCap]{};
    size_t mFrameHistCount = 0;
};

} // namespace openfalcon

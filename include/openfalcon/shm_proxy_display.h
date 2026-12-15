// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/renderer.h"
#include "openfalcon/subengine_ipc.h"

#include <cairo/cairo.h>
#include <cstdint>
#include <functional>
#include <poll.h>
#include <string>
#include <vector>

namespace openfalcon {

class ShmProxyDisplayBackend {
public:
    using TouchCallback = std::function<void(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot)>;
    using BackCallback = std::function<void()>;
    using RotateCallback = std::function<void(bool rotate180)>;
    using LifecycleShowCallback = std::function<void(bool visible)>;
    using ShutdownCallback = std::function<void()>;
    using WakeCallback = std::function<void()>;

    ShmProxyDisplayBackend();
    ~ShmProxyDisplayBackend();

    bool init(int logicalW, int logicalH);
    void shutdown();

    bool isReady() const { return mReady; }
    std::string rendererName() const { return "Cairo-SHM-Proxy"; }
    int64_t lastFrameUs() const { return mLastFrameUs; }

    void setTouchCallback(TouchCallback cb) { mTouchCb = std::move(cb); }
    void setBackCallback(BackCallback cb) { mBackCb = std::move(cb); }
    void setRotateCallback(RotateCallback cb) { mRotateCb = std::move(cb); }
    void setLifecycleShowCallback(LifecycleShowCallback cb) { mLifecycleShowCb = std::move(cb); }
    void setShutdownCallback(ShutdownCallback cb) { mShutdownCb = std::move(cb); }
    void setWakeCallback(WakeCallback cb) { mWakeCb = std::move(cb); }

    bool canPresentFrame(int64_t nowMs) const;
    int64_t nextFrameWaitMs(int64_t nowMs) const;
    bool needsVfbPoll() const {
        return mHdr && (__atomic_load_n(&mHdr->vfbActive, __ATOMIC_ACQUIRE) != 0) && mVfbPanCount == 0;
    }
    void appendPollFds(std::vector<struct pollfd> &pfds) const;
    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx);

    void renderAndPresent(const std::function<void(cairo_t *)> &paintFn, bool hasHole);

    void notifyBootResult(bool bootFailed);
    void setVisible(bool visible);
    bool sendNavRequest(const std::string &appId, const std::string &page, bool forceClose);
    bool sendToastRequest(const std::string &msg, int64_t durationMs);

    static ShmProxyDisplayBackend *activeInstance();

private:
    bool sendMsg(const OfSubEngineMsg &msg);
    bool hasNonZeroVfbPixels(uint32_t yOffset) const;

    bool mReady = false;
    bool mVisible = true;
    int mShmFd = -1;
    int mVfbFd = -1;
    int mIpcFd = -1;

    uint8_t *mUiShmMap = nullptr;
    size_t mUiShmSize = 0;
    uint8_t *mVfbMap = nullptr;
    size_t mVfbSize = 0;

    OfSubEngineShmHeader *mHdr = nullptr;
    cairo_surface_t *mSlotSurfaces[2] = {nullptr, nullptr};
    int mCurSlot = 0;
    int mWidth = 0;
    int mHeight = 0;
    int mStride = 0;

    int64_t mLastPresentMs = 0;
    int64_t mLastFrameUs = 0;
    uint32_t mVfbPanCount = 0;
    bool mVfbEverVisible = false;

    TouchCallback mTouchCb;
    BackCallback mBackCb;
    RotateCallback mRotateCb;
    LifecycleShowCallback mLifecycleShowCb;
    ShutdownCallback mShutdownCb;
    WakeCallback mWakeCb;
};

} // namespace openfalcon

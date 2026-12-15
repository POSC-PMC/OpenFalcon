// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/dom_bridge.h"
#include "openfalcon/renderer.h"

#include <cstdint>
#include <functional>
#include <poll.h>
#include <string>
#include <vector>

namespace openfalcon {

class PowerManager {
public:
    using GoHomeCallback = std::function<void()>;
    using VoiceToggleCallback = std::function<void(const std::string &source)>;
    using VoiceActiveQueryCallback = std::function<bool()>;
    using RawKeyCallback = std::function<void(const std::string &keyName, bool down, uint32_t rawCode)>;

    PowerManager(WlCairoWindow *window, DomBridge *domBridge);
    ~PowerManager();

    void setDomBridge(DomBridge *domBridge) { mDomBridge = domBridge; }
    DomBridge *domBridge() const { return mDomBridge; }

    void init();
    void shutdown();

    void appendPollFds(std::vector<struct pollfd> &pfds) const;
    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx);
    int64_t checkIdleAndHoldTimers(int64_t nowMs);

    void notifyUserActivity();
    bool isScreenOff() const { return mScreenOff; }
    void setScreenOff(bool off);
    void setAppKeepScreenOn(bool on);
    bool appKeepScreenOn() const { return mAppKeepScreenOn; }

    int brightness() const { return mActiveBrightness; }
    void setBrightness(int level);

    void setGoHomeCallback(GoHomeCallback cb) { mGoHomeCb = std::move(cb); }
    void setVoiceCallbacks(VoiceToggleCallback toggleCb, VoiceActiveQueryCallback activeCb) {
        mVoiceToggleCb = std::move(toggleCb);
        mVoiceActiveCb = std::move(activeCb);
    }
    void setRawKeyCallback(RawKeyCallback cb) { mRawKeyCb = std::move(cb); }
    void executePowerAction(PowerAction action);

private:
    void writeBacklight(int val);
    int readBacklight() const;
    void performSingleBackClick();

    WlCairoWindow *mWindow = nullptr;
    DomBridge *mDomBridge = nullptr;
    GoHomeCallback mGoHomeCb;
    VoiceToggleCallback mVoiceToggleCb;
    VoiceActiveQueryCallback mVoiceActiveCb;
    RawKeyCallback mRawKeyCb;

    std::vector<int> mEvdevFds;
    int mActiveBrightness = 65;
    bool mDimmed = false;
    bool mScreenOff = false;
    bool mAppKeepScreenOn = false;
    int64_t mLastActivityMs = 0;

    int mHeldKeyCode = 0;
    int64_t mKeyDownMs = 0;
    bool mKeyHoldTriggered = false;

    int mPendingFuncClicks = 0;
    int64_t mFirstFuncClickUpMs = 0;
};

} // namespace openfalcon

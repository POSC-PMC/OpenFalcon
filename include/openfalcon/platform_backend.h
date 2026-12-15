// SPDX-License-Identifier: MIT
#pragma once

#include "jquick/jquick_abi.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"
#include "openfalcon/system_jsapis.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <poll.h>
#include <string>
#include <vector>

namespace openfalcon {

class DomBridge;
class PackageManager;
class WlCairoWindow;

struct PlatformHostCallbacks {
    std::function<void()> goHome;
    std::function<void()> navigateBack;
    std::function<void(const std::string &appId, const std::string &page)> launchApp;
    std::function<void()> wakeMainLooper;
    std::function<void(const std::string &evType, const std::string &rawJson)> enqueueAidEvent;
    std::function<void(const std::map<std::string, JQuickCModuleLoaderFn> &loaders)> onSystemJsapisUpdated;
    std::function<void()> onFontsReloaded;
    std::function<void(bool pullingToShow, float ly, int64_t eventTimeMs)> onPanelPullMove;
    std::function<void(bool pullingToShow, float ly, float vyPxPerSec, bool cancelled, int64_t eventTimeMs)> onPanelPullRelease;
    std::function<void(const std::string &keyName, bool down, uint32_t rawCode)> onRawKey;
};

struct BackendAudioStatus {
    bool active = false;
    bool playing = false;
    bool paused = false;
    std::string appId;
    std::string uuid;
    int64_t positionMs = 0;
    double rate = 1.0;
};

class EdgeGestureRecognizer {
public:
    bool onTouch(const RuntimePlatformProfile &profile,
                 WlCairoWindow *window,
                 TouchPhase phase,
                 float lx,
                 float ly,
                 int64_t eventTimeMs,
                 const std::string &currentAppId,
                 const std::string &homeAppId,
                 DomBridge *dom,
                 const PlatformHostCallbacks &hostCbs,
                 bool allowLeftSwipeBack = true,
                 bool immersiveMode = false);

    bool isTrackingPanelGesture() const {
        return mKind == Kind::TopOpenPanel || mKind == Kind::BottomClosePanel;
    }

private:
    enum class Kind : uint8_t {
        None = 0,
        LeftSwipeBack = 1,
        TopOpenPanel = 2,
        BottomClosePanel = 3
    };
    Kind mKind = Kind::None;
    bool mConsumed = false;
    float mDownX = 0.0f;
    float mDownY = 0.0f;
    float mLastX = 0.0f;
    float mLastY = 0.0f;
    float mVelY = 0.0f;
    int64_t mDownMs = 0;
    int64_t mLastSampleMs = 0;
};

class IPlatformBackend {
public:
    virtual ~IPlatformBackend() = default;

    virtual bool init(const RuntimePlatformProfile &profile,
                      WlCairoWindow *window,
                      PackageManager *pkgMgr,
                      const PlatformHostCallbacks &hostCbs) = 0;
    virtual void shutdown() = 0;

    virtual void onActiveDomChanged(DomBridge *dom) = 0;
    virtual void onSessionClosing(DomBridge *dom, const std::string &appId) = 0;
    virtual void onImeActiveChanged(bool /*active*/) {}

    virtual void registerSessionJsapis(WlCairoWindow *window,
                                       PackageManager *pkgMgr,
                                       const SystemSessionHooks &hooks) = 0;

    virtual bool onTouchIntercept(TouchPhase phase,
                                  float lx,
                                  float ly,
                                  int64_t eventTimeMs,
                                  const std::string &currentAppId,
                                  const std::string &homeAppId,
                                  DomBridge *dom,
                                  bool allowLeftSwipeBack = true,
                                  bool immersiveMode = false) = 0;
    virtual bool isTrackingPanelGesture() const = 0;

    virtual int64_t checkTimers(int64_t nowMs) = 0;
    virtual bool isScreenOff() const = 0;
    virtual void setScreenOff(bool off) = 0;
    virtual void setAppKeepScreenOn(bool /*on*/) {}
    virtual void notifyUserActivity() = 0;
    virtual void appendPollFds(std::vector<struct pollfd> &pfds) const = 0;
    virtual void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) = 0;

    virtual void stopAudioForApp(const std::string &appId) = 0;
    virtual BackendAudioStatus queryAudioStatus() const = 0;
    virtual int dispatchAidEvent(JSContext *ctx,
                                 const std::string &evType,
                                 const std::string &rawJson) = 0;
};

std::unique_ptr<IPlatformBackend> createPlatformBackend(const RuntimePlatformProfile &profile);

#if defined(OF_PLATFORM_YOUDAO_STOCK)
void ensureStockDbusSessionEnv();
#endif

} // namespace openfalcon

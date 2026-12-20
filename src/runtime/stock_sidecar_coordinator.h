// SPDX-License-Identifier: MIT
#pragma once

#if !defined(OF_DISPLAY_SHM_PROXY)

#include "app_plugin_inspector.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/sidecar_registry.h"
#include "subengine_host.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace openfalcon::runtime_internal {

struct CachedStockAudioRoute {
    bool valid = false;
    int stockType = 0;
    std::string btMac;
    std::string devName;
};

struct StockSidecarHostDeps {
    std::function<bool(const std::string &appId, bool &outIsPreset)> lookupAppIsPreset;
    std::function<std::set<std::string>()> collectProtectedPackageIds;
    std::function<std::vector<std::pair<std::string, std::string>>(bool includeSystem)> listInstalledAppDirs;
    std::function<bool()> isStockInForeground;
    std::function<bool()> isStockShellMode;
    std::function<bool()> isOverlayPinned;
    std::function<bool()> isPlayingAudio;
    std::function<bool()> isImeVoiceRecording;
    std::function<bool()> isImeOcrCapturing;
    std::function<bool()> hasBackStackStockSession;
    std::function<bool()> hasKeepAlivePinnedStockSession;
    std::function<void(bool markNonHomeDestroyed)> onBeforeHibernateDetach;
};

class StockSidecarCoordinator {
public:
    StockSidecarCoordinator() = default;

    SubEngineHostController *sidecar() const { return mSidecar.get(); }
    bool hasSidecar() const { return mSidecar != nullptr; }
    bool checkAlive() const { return mSidecar && mSidecar->checkAlive(); }
    void resetSidecarOnly() { mSidecar.reset(); }
    void shutdown();

    bool prewarmPending() const { return mPrewarmPending; }
    int64_t prewarmDueMs() const { return mPrewarmDueMs; }
    void schedulePrewarm(int64_t dueMs) {
        mPrewarmPending = true;
        mPrewarmDueMs = dueMs;
    }
    void cancelPrewarm() { mPrewarmPending = false; }

    int64_t hiddenSinceMs() const { return mHiddenSinceMs; }
    void resetHiddenTimer() { mHiddenSinceMs = 0; }
    void markHiddenIfNeeded(int64_t nowMs) {
        if (mHiddenSinceMs == 0) mHiddenSinceMs = nowMs;
    }

    int64_t lastBgStockCloseMs() const { return mLastBgStockCloseMs; }
    void noteBgStockClose(int64_t nowMs) { mLastBgStockCloseMs = nowMs; }

    CachedStockAudioRoute &cachedAudioRoute() { return mCachedAudioRoute; }

    bool touchHold() const { return mTouchHold; }
    bool forwardedDown() const { return mForwardedDown; }
    float holdDownLx() const { return mHoldDownLx; }
    float holdDownLy() const { return mHoldDownLy; }
    int64_t holdDownMs() const { return mHoldDownMs; }
    void setTouchHold(float lx, float ly, int64_t tsMs) {
        mTouchHold = true;
        mForwardedDown = false;
        mHoldDownLx = lx;
        mHoldDownLy = ly;
        mHoldDownMs = tsMs;
    }
    void markForwardedDown() {
        mTouchHold = false;
        mForwardedDown = true;
    }
    void clearTouchState() {
        mTouchHold = false;
        mForwardedDown = false;
    }

    bool ensureAlive(const openfalcon::RuntimePlatformProfile &profile,
                     const std::string &modDir,
                     const std::string &exeDir,
                     int logicalW,
                     int logicalH,
                     bool initialRotate180,
                     bool waitFirstFrame,
                     const StockSidecarHostDeps &deps);

    uint32_t buildAppPolicyBits(const std::string &appId,
                                const StockSidecarHostDeps &deps) const;

    void syncGuardrailPolicy(const openfalcon::RuntimePlatformProfile &profile,
                             const StockSidecarHostDeps &deps);

    bool detectExclusiveDrmConflict(const openfalcon::RuntimePlatformProfile &profile,
                                    bool isSubEngine,
                                    const std::string &appId,
                                    const std::string &workspaceDir,
                                    const std::string &appNameForUi,
                                    const openfalcon::AppOpenFalconManifest &ofManifest,
                                    std::string &outTitle,
                                    std::string &outDetail) const;

    bool shouldRouteAppToStockSidecar(const openfalcon::RuntimePlatformProfile &profile,
                                      bool isSubEngine,
                                      const std::string &appId,
                                      const std::string &workspaceDir,
                                      const openfalcon::AppOpenFalconManifest &ofManifest,
                                      const StockSidecarHostDeps &deps) const;

    bool hibernate(const char *reason,
                   bool forceIgnoreOcr,
                   const StockSidecarHostDeps &deps);

    // Evaluates tiered memory-aware retention policy and hibernates if required.
    // Returns next timer check deadline delta in ms (-1 = no timer wakeup needed).
    int64_t evaluateAndMaybeHibernate(const openfalcon::RuntimePlatformProfile &profile,
                                      int64_t nowMs,
                                      bool heavySubEngineLaunching,
                                      const StockSidecarHostDeps &deps);

    std::string exportDiagJson(const openfalcon::RuntimePlatformProfile &profile,
                               int64_t nowMs,
                               const StockSidecarHostDeps &deps) const;

private:
    std::unique_ptr<SubEngineHostController> mSidecar;
    bool mPrewarmPending = false;
    int64_t mPrewarmDueMs = 0;
    int64_t mHiddenSinceMs = 0;
    int64_t mLastBgStockCloseMs = 0;
    uint32_t mColdSpawnCount = 0;
    uint32_t mHibernateCount = 0;
    std::string mLastHibernateReason;
    CachedStockAudioRoute mCachedAudioRoute;
    bool mTouchHold = false;
    bool mForwardedDown = false;
    float mHoldDownLx = 0.0f;
    float mHoldDownLy = 0.0f;
    int64_t mHoldDownMs = 0;
};

} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)

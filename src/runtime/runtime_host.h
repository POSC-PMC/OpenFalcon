// SPDX-License-Identifier: MIT
#pragma once

#include "jquick/jquick_abi.h"
#include "jquick/jquick_pkg_bridge.h"
#include "openfalcon/audio_player.h"
#include "openfalcon/compat_audit.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/ime/ime_localsend.h"
#include "openfalcon/intent_broker.h"
#include "openfalcon/media_session.h"
#include "openfalcon/notification_center.h"
#include "openfalcon/aid_client.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_backend.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"
#if defined(OF_DISPLAY_SHM_PROXY)
#include "openfalcon/shm_proxy_display.h"
#endif
#if defined(OF_PLATFORM_YOUDAO_STOCK)
#include "openfalcon/stock_dal_symbols.h"
#include "openfalcon/stock_ocr_voice.h"
#endif
#include "openfalcon/subengine_ipc.h"
#include "openfalcon/system_jsapis.h"
#include "openfalcon/touch_filter.h"
#include "openfalcon/vhal.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#if __has_include(<execinfo.h>)
#include <execinfo.h>
#define OF_HAS_EXECINFO 1
#else
#define OF_HAS_EXECINFO 0
#endif
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <string>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_set>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#include <unordered_map>
#include <vector>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <gnu/libc-version.h>
#include <malloc.h>
#endif
#include <sys/resource.h>

#include "crash_diagnostics.h"
#include "elf_abi_probe.h"
#include "app_plugin_inspector.h"
#include "openfalcon/sidecar_registry.h"
#include "subengine_host.h"
#include "stock_sidecar_coordinator.h"


namespace openfalcon::runtime_internal {

class RuntimeHost;
extern __attribute__((visibility("hidden"))) RuntimeHost *g_activeHost;

class __attribute__((visibility("hidden"))) RuntimeHost {
public:
public:
    bool init(bool stripMode,
              const std::string &sockPath,
              const std::string &profilePath = "",
              int stripOverride = -1,
              const std::string &initialAppOverride = "",
              const std::string &initialPageOverride = "index",
              bool isSubEngine = false);

    void requestPkgRegistrySyncFromJs(const std::string & /*appId*/, bool /*hidden*/);

    void dispatchPackageBridgeEventToSessions(JQuick::ObserverType type, const JQuick::PackageInfo &info);

    void syncPackagesAndNotifyHome(openfalcon::StockPkgReloadSummary *outSummary = nullptr);

    static void registerRuntimeGlobalHooks(JSContext *ctx);

    void refreshAppLookupCaches(JSContext *parseCtx);

    bool findAppFast(const std::string &idOrAlias, openfalcon::MiniAppInfo &outInfo);

    std::string resolveAppDataDir(const std::string &appId);

    std::string resolveBuiltinAppDir(const std::string &appId) const;

    bool isValidShellProviderDir(const std::string &pkgDir,
                                 const openfalcon::AppOpenFalconManifest &ofm,
                                 const std::string &expectedRole) const;

    openfalcon::AppOpenFalconManifest loadManifestForApp(const std::string &appId, std::string *outPkgDir = nullptr);

    std::string builtinSysUiAppId() const;

    bool resolveSysUiTarget(const std::string &surface,
                            bool forceBuiltin,
                            std::string &outAppId,
                            std::string &outPage);

    void validateAndSyncShellPrefs(bool toastOnFallback);

    openfalcon::ShellConfigSnapshot buildShellConfigSnapshot();

    bool checkCallerShellPermission(const std::string &callerAppId,
                                    const std::string &permSpec,
                                    const std::string &apiName);

    void setShellModeOnMain(const std::string &mode);

    bool selectHomeAppOnMain(const std::string &appId, bool activateNow);

    bool selectSysUiAppOnMain(const std::string &appId);

    std::string resolveStockSettingsAppId();

    std::string currentHomeAppId() const;

    bool isStockShellModeActive() const;

    std::string resolveAppAlias(const std::string &idOrAlias);

    void enqueueStartService(const std::string &serviceKey);

    std::string normalizeServiceUrl(const std::string &rawUrl);

    static bool parseServiceKey(const std::string &serviceKey, std::string &outAppId, std::string &outSvcName);

    void requestHardwareBackFromPlugin();

    void requestLaunchFromPlugin(const std::string &appid, const std::string &page);

    void requestCloseFromPlugin(const std::string &appid, bool force);

    void shutdown();

    void eraseFromBackStack(const std::string &appId);

    std::string popPreviousAppOrHome();

    void showMissingAppToastThrottled(const std::string &appId);

    bool isStockVideoPlayerAppId(const std::string &id) const;

    bool isBackgroundOrOverlayStockApp(const std::string &id);

    bool canResolveLaunchTarget(const std::string &rawAppId, const std::string &entryPage = "");

    bool fallbackToBuiltinOpenpenHome(const std::string &failedAppId, bool forceCloseCurrent);

    bool launchApp(const std::string &rawAppId, const std::string &entryPage,
                   bool forceCloseCurrent = false, bool recordBackStack = true);

    void runLoop();

private:
    struct JsSession {
        std::string appId;
        std::string workspaceDir;
        std::string dataDir;
        openfalcon::AppOpenFalconManifest ofManifest;
        JSRuntime *rt = nullptr;
        JSContext *ctx = nullptr;
        JQuick::RuntimeOpaque rtOpaque;
        JQuick::AppContextOpaque ctxOpaque;
        std::unique_ptr<openfalcon::DomBridge> domBridge;
        int64_t lastActiveMs = 0;
        int64_t backgroundSinceMs = 0;
        int reapAttempts = 0;
        int64_t nextReapMs = 0;
        bool hasNativeJsapi = false;
        bool keepContextShell = false;
        bool shellCompacted = false;
        bool bootFailed = false;
        bool hasActiveServices = false;
        bool isStockSidecarProxy = false;
        bool stockSidecarDestroyed = false;
        int stockCanvasNodeId = 0;
        std::set<std::string> activeServices;
        std::vector<std::string> loadedPlugins;
        std::vector<std::string> failedPlugins;
        std::vector<FailedPluginDiag> failedPluginDiags;
        std::string guardReason;
        std::vector<std::string> activeShims;
        std::vector<std::string> cmoduleNames;
#if !defined(OF_DISPLAY_SHM_PROXY)
        std::unique_ptr<SubEngineHostController> subEngine;
#endif
    };

    static void configureSessionEntryGlobals(JSContext *ctx,
                                             const openfalcon::AppOpenFalconManifest &ofManifest);

    static bool isProcessAlsaPlaybackRunning();

    bool isProtectedResidentApp(const std::string &appId) const;

    bool isShellOrOverlayApp(const std::string &appId) const;

    template <typename Fn>
    void withSessionLooperScope(JsSession *sess, Fn &&fn) {
        JQuick::sp<JQuick::Looper> prevLooper = JQuick::Looper::getMainLooper();
        if (sess && sess->rtOpaque.mainLooper.get()) {
            JQuick::Looper::setMainLooper(sess->rtOpaque.mainLooper);
        }
        fn();
        JQuick::sp<JQuick::Looper> restoreLooper =
            (mSession && mSession->rtOpaque.mainLooper.get()) ? mSession->rtOpaque.mainLooper : prevLooper;
        JQuick::Looper::setMainLooper(restoreLooper);
    }

    void closeUiPagesKeepServices(JsSession *s);

    bool hasLiveSession(const std::string &appId) const;

    bool isAppPlayingAudio(const std::string &appId) const;

    openfalcon::DomBridge *activeDom() const;

    int maxPinnedKeepAliveApps() const;

    bool isUserKeepAlivePinned(const std::string &appId) const;

    std::vector<std::string> listUserKeepAlivePinned() const;

    bool setUserKeepAlivePinned(const std::string &appId, bool pinned, std::string &outErr);

    openfalcon::SystemSessionHooks makeSessionHooks();

    void resolveIntentTicketForApp(const std::string &callerAppId,
                                   int64_t promiseTicket,
                                   const std::string &resultJson);

    void cancelPendingIntentResultsForExitedApp(const std::string &exitedAppId);

    void executeResolvedIntentLaunch(const std::string &callerAppId,
                                     const openfalcon::IntentMatchCandidate &cand,
                                     const openfalcon::IntentRequestSpec &req,
                                     int64_t promiseTicket);

    void handleStartIntentOnMain(const std::string &callerAppId,
                                 const std::string &reqJson,
                                 int64_t promiseTicket);

    bool isLiveSession(const JsSession *ptr) const;

    JsSession *findLiveSession(const std::string &appId) const;

    JsSession *ensureBackgroundAppSessionForService(const std::string &rawAppId,
                                                     const std::string &serviceName);

    void prewarmResidentApp(const std::string &rawAppId);

    void startAppServiceByKey(const std::string &serviceKey);

    static bool hasAnyServiceConnection(const JsSession *s);

    bool isProtectedServiceSession(const JsSession *s) const;

    bool isIdleHeadlessServiceReapable(const JsSession *s) const;

    int64_t nextIdleHeadlessServiceReapMs(int64_t nowMs) const;

    bool pruneIdleHeadlessServiceSessions(int64_t nowMs);

    void checkPendingServicesAndCommands();

    bool stopAppById(const std::string &targetAppId);

    struct TempJsParser {
        JSRuntime *rt = nullptr;
        JSContext *ctx = nullptr;
        TempJsParser() {
            rt = JS_NewRuntime();
            if (rt) ctx = JS_NewContext(rt);
        }
        ~TempJsParser() {
            if (ctx) JS_FreeContext(ctx);
            if (rt) JS_FreeRuntime(rt);
        }
    };

    void wakeMainLooper();

    void drainPendingControlTasks();

    bool runOnMainThreadTimed(const std::function<void()> &fn, int timeoutMs = 3000);

    static void drainRuntimeJobs(JSRuntime *rt);

    void drainForegroundJobs();

    void drainJobs();

    int64_t drainAllLoopersAndJobs();

    static void onNativeCustomEnvChanged(const std::string &key);

    void enqueueCustomEnvUpdate(const std::string &key);

    void drainCustomEnvUpdates();

    bool controlStockVoiceFromHost(uint32_t action, std::string &outJson);

    bool queryStockAiStatusFromHost(std::string &outJson);

    std::string buildUnifiedSystemSnapshotJson();

#if !defined(OF_DISPLAY_SHM_PROXY)
    void handleSubEngineRpc(SubEngineHostController *sub,
                            const SubEngineHostController::ChannelRpcReqItem &rpc);
#endif

    void postMainCallback(std::function<void()> fn);

    void drainMainCallbacks();

    void dispatchMediaControlOnMain(const std::string &appId,
                                    openfalcon::MediaControlAction action,
                                    int64_t seekMs);

    void drainAidEvents();

    static void consumeSessionNavFlags(JsSession *s,
                                       std::string &outLaunchApp,
                                       std::string &outLaunchPage,
                                       bool &outWantClose,
                                       bool &outWantExit);

    void checkPendingNavigation();

    void suspendCurrentSession();

    bool isVideoProxyOwnerPinned(const std::string &id) const;

    bool isSessionPinnedFromEviction(const std::string &id) const;

    void evictIdleUnpinnedHeavySubEngines();

    void pruneBackgroundSessions();

    void runGcAcrossAllSessions();

    void destroySession(std::unique_ptr<JsSession> s, bool skipRemoteClose = false);

    int64_t reapRetiredSessions(bool shuttingDown);

    static bool isSystemCoreHelperLib(const std::string &fn);

    bool loadAppNativeLibraries(const std::string &libsDir,
                                std::vector<std::string> *outLoaded = nullptr,
                                std::vector<std::string> *outFailed = nullptr,
                                std::vector<FailedPluginDiag> *outFailedDiags = nullptr);

    void updateLastLaunchSnapshot();

    std::string buildBusyMainThreadJson(const std::string &uri);

    std::string handleControlCommand(const std::string &method, const std::string &uri, const std::string &body);

    static char *moduleNormalize(JSContext *ctx, const char *base_name, const char *name, void * /*opaque*/);

    static JSModuleDef *moduleLoader(JSContext *ctx, const char *module_name, void *opaque);

    openfalcon::RuntimePlatformProfile mProfile;
    std::string mHomeAppId = "openpen-home";
    openfalcon::WlCairoWindow mWindow;
    openfalcon::PackageManager mPkgMgr;
    openfalcon::ControlSocketServer mControlServer;
    openfalcon::ControlSocketServer mExtraControlServer;
    std::unique_ptr<openfalcon::IPlatformBackend> mBackend;

    std::string mVueRuntimeJs;
    std::string mExeDir;
    std::string mModDir;
    std::string mHomeAppDir;

    JSRuntime *mRt = nullptr;
    JSContext *mCtx = nullptr;
    std::unique_ptr<JsSession> mSession;
    std::vector<std::unique_ptr<JsSession>> mBackgroundSessions;
    std::vector<std::unique_ptr<JsSession>> mRetiredSessions;

    std::string mCurrentAppId;
    std::string mCurrentWorkspace;
    std::string mLastNativePluginAppId;
    std::vector<std::string> mAppBackStack;
    std::vector<std::string> mPinnedKeepAliveApps;
    struct PanelSlideState {
        bool active = false;
        bool dragging = false;
        bool settling = false;
        bool pullingToShow = true;
        bool targetOpen = false;
        bool notifiedPanelShow = false;
        float offsetY = 0.0f;
        float startOffsetY = 0.0f;
        float targetOffsetY = 0.0f;
        int64_t animStartMs = 0;
        int64_t animDurationMs = 180;
    };

    bool enqueueHostJsMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv);

    void drainPendingHostJsMsgs();

    bool hasPendingServiceWork();

    void scheduleDeferredLaunchCleanup();

    void presentPendingPressBeforeTransition();

    JsSession *peekUnderlyingSessionForTopPanel() const;

    JsSession *ensureResidentTopPanelReady();

    void notifyBackgroundTopPanelVisibility(JsSession *panelSess, bool visible);

    void handlePanelPullMove(bool pullingToShow, float ly, int64_t /*eventTimeMs*/);

    void handlePanelPullRelease(bool pullingToShow, float ly, float vyPxPerSec,
                                bool cancelled, int64_t eventTimeMs);

    void startAutoCloseTopPanel();

    void cancelPanelSlide(bool hideBackgroundPanelIfNotified = true);

    void commitPanelSlideFinish();

    int64_t tickPanelSlide(int64_t nowMs);

    bool renderOrCaptureScene(const std::string *captureOutPath);

    bool shouldCaptureImeOcr() const;

    void syncImeCaptureState();

    void syncImeLocalSendState(bool imeActive);

    openfalcon::ime::ImeLocalSendReceiver mImeLocalSend;

    PanelSlideState mPanelSlide;
    bool mTopPanelPrewarmPending = false;
    int64_t mTopPanelPrewarmDueMs = 0;
#if !defined(OF_DISPLAY_SHM_PROXY)
    bool isStockSidecarOverlayPinned() const;

    bool hasBackStackStockSession() const;

    bool hasKeepAlivePinnedStockSession() const;

    StockSidecarHostDeps makeStockSidecarDeps();

    bool ensureStockSidecarAlive(bool waitFirstFrame);

    uint32_t buildStockAppPolicyBits(const std::string &appId);

    void syncGuardrailPolicyToSidecar();

    bool detectExclusiveDrmConflict(const std::string &appId,
                                    const std::string &workspaceDir,
                                    const std::string &appNameForUi,
                                    const openfalcon::AppOpenFalconManifest &ofManifest,
                                    std::string &outTitle,
                                    std::string &outDetail) const;

    bool shouldRouteAppToStockSidecar(const std::string &appId,
                                      const std::string &workspaceDir,
                                      const openfalcon::AppOpenFalconManifest &ofManifest);

    void syncStockSidecarCanvas();

    void detachAllStockSidecarSurfaces(bool markNonHomeDestroyed);

    bool hibernateStockSidecar(const char *reason, bool forceForHeavySubEngine = false);

    StockSidecarCoordinator mStockCoord;
#endif
    bool mDeferredLaunchCleanupPending = false;
    int64_t mDeferredLaunchCleanupDueMs = 0;
    int64_t mLastIdleMemTrimMs = 0;
    int64_t mLastIdleGcMallocSize = -1;

    mutable std::mutex mControlMutex;
    uintptr_t mMainThreadId = 0;
    JQuick::sp<JQuick::Looper> mBootstrapLooper;
    JQuick::sp<JQuick::Looper> mActiveLooper;
    struct ControlSyncTask {
        std::mutex mtx;
        std::condition_variable cv;
        bool started = false;
        bool done = false;
        bool canceled = false;
        std::function<void()> work;
    };
    std::deque<std::shared_ptr<ControlSyncTask>> mPendingControlTasks;
    bool mAcceptingControlTasks = false;
    std::unordered_map<std::string, std::string> mAppDataDirCache;
    std::unordered_map<std::string, std::string> mAppAliasCache;
    std::unordered_map<std::string, std::pair<std::string, std::string>> mAppMetaCache;
    std::vector<std::function<void()>> mPendingMainCallbacks;
    std::string mCurrentAppIdCopy;
    struct LastLaunchSnapshot {
        std::string appId;
        bool bootFailed = false;
        std::string guardReason;
        std::vector<std::string> loadedPlugins;
        std::vector<std::string> failedPluginReasons;
    };
    LastLaunchSnapshot mLastLaunchSnapshot;
    std::string mPendingLaunchApp;
    std::string mPendingLaunchPage;
    bool mWakeScreenOnLaunch = false;
    bool mPendingForceCloseCurrent = false;
    std::string mLastMissingToastAppId;
    int64_t mLastMissingToastMs = 0;
    bool mPendingBackKey = false;
    std::vector<std::pair<std::string, bool>> mPendingCloseApps;
    std::vector<std::pair<std::string, std::string>> mPendingAidEvents;
    std::vector<std::string> mPendingCustomEnvKeys;
    struct PendingSvcCmd {
        std::string serviceKey;
        int32_t reqId = 0;
        std::string action;
        std::string paramsJson;
    };
    std::vector<std::string> mPendingFinishedServices;
    std::vector<std::string> mPendingServices;
    std::vector<uint64_t> mPendingProxyConnects;
    std::vector<PendingSvcCmd> mPendingServiceCommands;
    struct PendingHostJsMsg {
        void (*cb)(void *, int, char **) = nullptr;
        void *opaque = nullptr;
        std::vector<std::string> args;
        std::vector<uint8_t> hasArg;
    };
    std::vector<PendingHostJsMsg> mPendingHostJsMsgs;
    std::set<std::string> mNormalizedBootServices;
    std::set<std::string> mKeepScreenOnApps;
    int mAutoIntentChainDepth = 0;
    bool mWasScreenOff = false;
    void updateKeepScreenOnState();
    std::string serializeDomTreeJson(openfalcon::DomBridge *dom,
                                     const std::string &appId,
                                     bool includeOverflow);
    bool mIsSubEngine = false;
    openfalcon::TouchModePref mTouchModePref = openfalcon::TouchModePref::Auto;
    openfalcon::MultiSlotTouchPipeline mSubTouchPipe;

    openfalcon::TouchProfileKind resolveEffectiveTouchProfile() const;

    void cancelActiveSubEngineTouches(int64_t nowMs);

    void setTouchModeOnMain(const std::string &mode);

    std::string mActiveProfilePath;
    pid_t mActiveSubEnginePid = 0;
    std::string mActiveSubEngineSockPath;
    std::atomic<bool> mPendingPkgSync{false};
    int mStockPkgObsId = 0;
    pthread_t mMainThread{};
};

} // namespace openfalcon::runtime_internal

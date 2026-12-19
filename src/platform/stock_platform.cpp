// SPDX-License-Identifier: MIT
#include "openfalcon/platform_backend.h"
#include "openfalcon/audio_player.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/dom_node.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/media_session.h"
#include "openfalcon/renderer.h"
#include "openfalcon/sfx_mixer.h"
#include "openfalcon/stock_ocr_voice.h"
#include "jquick/jquick_pkg_bridge.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <limits.h>
#include <map>
#include <memory>
#include <set>
#include <signal.h>
#include <string>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {

namespace {

bool fileExists(const char *path) {
    struct stat st{};
    return path && stat(path, &st) == 0;
}

bool dirExists(const char *path) {
    struct stat st{};
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool isSecondaryPath(const std::string &p) {
    return p.rfind("/oem/secondary/", 0) == 0 || p.rfind("/userdisk/secondary/", 0) == 0;
}

} // namespace

void ensureStockDbusSessionEnv() {
    if (const char *cur = std::getenv("DBUS_SESSION_BUS_ADDRESS"); cur && cur[0]) {
        return;
    }

    static constexpr const char *kDbusConf = "/oem/YoudaoDictPen/output/configs/yd_dbus_session.conf";
    if (fileExists(kDbusConf)) {
        key_t key = ftok(kDbusConf, 1);
        if (key != static_cast<key_t>(-1)) {
            int shmid = shmget(key, 0, 0);
            if (shmid >= 0) {
                struct shmid_ds ds{};
                size_t maxLen = 524;
                if (shmctl(shmid, IPC_STAT, &ds) == 0 && ds.shm_segsz < maxLen) {
                    maxLen = ds.shm_segsz;
                }
                const void *ptr = shmat(shmid, nullptr, SHM_RDONLY);
                if (ptr != reinterpret_cast<const void *>(-1)) {
                    const auto *buf = static_cast<const unsigned char *>(ptr);
                    std::string addr;
                    for (size_t off = 0; off <= 16 && off + 5 <= maxLen; ++off) {
                        if (std::memcmp(buf + off, "unix:", 5) == 0) {
                            for (size_t i = off; i < maxLen && addr.size() < 511; ++i) {
                                unsigned char c = buf[i];
                                if (c >= 0x21 && c < 0x7f) {
                                    addr.push_back(static_cast<char>(c));
                                } else {
                                    break;
                                }
                            }
                            break;
                        }
                    }
                    shmdt(ptr);
                    if (addr.size() > 5) {
                        setenv("DBUS_SESSION_BUS_ADDRESS", addr.c_str(), 1);
                        fprintf(stderr, "[OpenFalcon/Stock] Seeded DBUS_SESSION_BUS_ADDRESS from YDbusEnv shm: %s\n",
                                addr.c_str());
                        return;
                    }
                }
            }
        }
    }

    void *openedHandle = dlopen("libyddal_base_ipc.so", RTLD_LAZY | RTLD_NOLOAD);
    void *lookupHandle = openedHandle ? openedHandle : RTLD_DEFAULT;
    using InstanceFn = void *(*)();
    using YDbusEnvFn = void (*)(void *);
    auto instanceFn = reinterpret_cast<InstanceFn>(
        dlsym(lookupHandle, "_ZN11YDALBASEAPI10YSingletonINS_8YDbusEnvEE8instanceEv"));
    auto ctor = reinterpret_cast<YDbusEnvFn>(
        dlsym(lookupHandle, "_ZN11YDALBASEAPI8YDbusEnvC1Ev"));
    auto initFn = reinterpret_cast<YDbusEnvFn>(
        dlsym(lookupHandle, "_ZN11YDALBASEAPI8YDbusEnv4initEv"));
    if (instanceFn && initFn) {
        void *inst = instanceFn();
        if (inst) {
            initFn(inst);
        }
        if (const char *addr = std::getenv("DBUS_SESSION_BUS_ADDRESS"); addr && addr[0]) {
            fprintf(stderr, "[OpenFalcon/Stock] Seeded DBUS_SESSION_BUS_ADDRESS via YSingleton<YDbusEnv>::init()\n");
        }
    } else if (ctor && initFn) {
        static void *sFallbackStorage = std::calloc(1, 1024);
        static bool sFallbackInited = false;
        if (sFallbackStorage && !sFallbackInited) {
            sFallbackInited = true;
            ctor(sFallbackStorage);
            initFn(sFallbackStorage);
            if (const char *addr = std::getenv("DBUS_SESSION_BUS_ADDRESS"); addr && addr[0]) {
                fprintf(stderr, "[OpenFalcon/Stock] Seeded DBUS_SESSION_BUS_ADDRESS via YDbusEnv::init()\n");
            }
        }
    }
    if (openedHandle) {
        dlclose(openedHandle);
    }
}

namespace {

WlCairoWindow *g_stockWin = nullptr;
bool g_stockGripRightRotates180 = true;

class YoudaoStockBackend final : public IPlatformBackend {
public:
    bool init(const RuntimePlatformProfile &profile,
              WlCairoWindow *window,
              PackageManager *pkgMgr,
              const PlatformHostCallbacks &hostCbs) override {
        mProfile = profile;
        mWindow = window;
        mPkgMgr = pkgMgr;
        mHostCbs = hostCbs;
        mDeferredSecondaryLibs.clear();
        mLoadedRealPaths.clear();
        mSecondaryInitialized = false;
        mLastPollCheckMs = 0;
        mWestonSpinMtimeSec = -1;
        mWestonSpinMtimeNsec = -1;
        mWestonSpinSize = -1;

        // In Sidecar mode, keep stock DBus/zlog/yddal isolated inside stock-falcon child process.
        if (!mProfile.quirks.useStockFalconSidecar) {
            ensureStockDbusSessionEnv();
        }

        // Note: LC_ALL / LANG / DBUS_SESSION_BUS_ADDRESS are seeded before worker/Wayland/EGL threads start,
        // avoiding runtime setenv()/getenv() races.

        g_stockWin = window;
        g_stockGripRightRotates180 = mProfile.gripRightRotates180;

        JQuick::registerScreenFlippedCallback([](bool flipped) {
            const bool isRightHand = g_stockGripRightRotates180 ? flipped : !flipped;
            const PenGripHand hand = isRightHand ? PenGripHand::Right : PenGripHand::Left;
            DeviceHalHub::instance().setGripHand(hand);
            if (g_stockWin) {
                g_stockWin->setGripHand(hand);
                g_stockWin->markDirty();
            }
            JQuick::setCustomEnvBool("IsRightHandMode", isRightHand);
        });

        JQuick::registerInjectKeyEventFunc([](JQuick::KeyAction action, KeyCode /*code*/, int /*flags*/) -> bool {
            if (action == JQuick::KeyDown && g_stockWin) {
                // Ensure fresh frame and hardware wake when a key wakes DSI/DPI panel from DPMS Off
                if (DeviceHalHub::instance().isScreenOff()) {
                    DeviceHalHub::instance().setScreenOff(false);
                } else {
                    g_stockWin->setScreenPower(true);
                    g_stockWin->markDirty();
                }
            }
            // Return false so YKeyEventTranslator forwards Power, Home, and Head keys to YButtonEventModule
            return false;
        });

        // Note: Do NOT call YBrightnessModule::keepScreenOn() on physical TouchPhase::Down!
        // Stock Linux `input-event-daemon` monitors touch evdev directly to reset the idle timer;
        // calling keepScreenOn() invokes yd_hal_tap() which injects synthetic (1025, 1025) events.

        bool hasSecondaryExportOnFs = false;
        for (const std::string &soPath : mProfile.storage.stockJsapiLibs) {
            if (isSecondaryPath(soPath) && fileExists(soPath.c_str())) {
                hasSecondaryExportOnFs = true;
                break;
            }
        }
        const bool secondaryReadyNow = !hasSecondaryExportOnFs || isSecondaryMountedNow();

        mSystemLoaders.clear();
        void *exportHandle = nullptr;
        if (mProfile.quirks.useStockJsapiExport && !mProfile.quirks.useStockFalconSidecar) {
#if defined(__UCLIBC__)
            // uClibc ld.so does not expose main binary DT_NEEDED libs into RTLD_GLOBAL for plugin dlopen().
            // Do NOT promote libyddal_*.so to RTLD_GLOBAL on glibc (e.g. X5), or their older weak C++
            // template instantiations (such as rapidjson::GenericValue) will interpose per-app plugins!
            for (const char *yLib : {"libyddal_base.so", "libyddal_base_core.so",
                                     "libyddal_business_core.so", "libyddal_base_nmt.so"}) {
                (void)dlopen(yLib, RTLD_LAZY | RTLD_GLOBAL);
            }
#endif
            JQuick::clearCModuleLoaders();
            bool loadedAny = false;
            for (const std::string &soPath : mProfile.storage.stockJsapiLibs) {
                if (soPath.empty() || !fileExists(soPath.c_str())) continue;
                if (!secondaryReadyNow && isSecondaryPath(soPath)) {
                    mDeferredSecondaryLibs.push_back(soPath);
                    continue;
                }
                void *h = loadOneStockPlugin(soPath);
                if (h) {
                    exportHandle = h;
                    loadedAny = true;
                }
            }
            mSystemLoaders = JQuick::snapshotCModuleLoaders();
            fprintf(stderr, "[OpenFalcon/Stock] Captured %zu stock hardware JSAPI modules (loaded=%d, secondaryReady=%d)\n",
                    mSystemLoaders.size(), loadedAny ? 1 : 0, secondaryReadyNow ? 1 : 0);

            if (fileExists("/usr/bin/hal-screen")) {
                (void)system("/usr/bin/hal-screen on >/dev/null 2>&1");
            }
            ensureStockScreenAwake(exportHandle);
            ensureButtonEventSingleton(exportHandle);

            StockOcrVoiceCallbacks cbs;
            cbs.emitAidEvent = [this](const std::string &evType, const std::string &rawJson) {
                if (mHostCbs.enqueueAidEvent) {
                    mHostCbs.enqueueAidEvent(evType, rawJson);
                }
            };
            cbs.isOcrCaptureActive = [this]() {
                return mWindow && mWindow->isImeActive();
            };
            StockOcrVoiceBridge::instance().init(mProfile.platformId, /*preloadMode=*/false, cbs);
            StockOcrVoiceBridge::instance().installHooks();
            if (mWindow) {
                mWindow->setImeVoiceCallback([this](bool cancelOnly) {
                    StockOcrVoiceBridge::instance().controlVoice(
                        cancelOnly ? StockVoiceAction::Cancel : StockVoiceAction::Toggle);
                    if (mHostCbs.wakeMainLooper) mHostCbs.wakeMainLooper();
                });
            }
        }

        if (secondaryReadyNow) {
            mSecondaryInitialized = true;
            JQuick::setIsSecondaryStartUp(true);
            JQuick::setCustomEnvBool("secondary_section_initialed", true);
        } else {
            mSecondaryInitialized = false;
            JQuick::setIsSecondaryStartUp(false);
            JQuick::setCustomEnvBool("secondary_section_initialed", false);
            fprintf(stderr, "[OpenFalcon/Stock] Waiting for /tmp/SecondaryStartupFlag or /userdisk/secondary mount...\n");
        }

        if (mProfile.quirks.useStockFalconSidecar) {
            if (fileExists("/usr/bin/hal-screen")) {
                (void)system("/usr/bin/hal-screen on >/dev/null 2>&1");
            }
            if (mProfile.supportsLeftHandMode && mWindow) {
                migrateInvertedX7pGripHandOnce();
                if (hasSavedGripHandPref()) {
                    seedWestonSpinStatBaseline();
                    JQuick::setCustomEnvBool("IsRightHandMode", mWindow->gripHand() == PenGripHand::Right);
                } else {
                    pollWestonSpinConfig();
                }
            }
        } else {
            migrateInvertedX7pGripHandOnce();
            syncInitialHandedness(exportHandle);
        }
        return true;
    }

    void shutdown() override {
        setAppKeepScreenOn(false);
        if (mWindow && mProfile.quirks.useStockJsapiExport && !mProfile.quirks.useStockFalconSidecar) {
            mWindow->setImeVoiceCallback(nullptr);
            StockOcrVoiceBridge::instance().shutdown();
        }
        if (g_stockWin) {
            g_stockWin->setPreTouchCallback(nullptr);
        }
        JQuick::registerScreenFlippedCallback(nullptr);
        JQuick::registerInjectKeyEventFunc(nullptr);
        g_stockWin = nullptr;
        mWindow = nullptr;
        mPkgMgr = nullptr;
        mSystemLoaders.clear();
        mDeferredSecondaryLibs.clear();
        mLoadedRealPaths.clear();
    }

    void onActiveDomChanged(DomBridge * /*dom*/) override {}
    void onSessionClosing(DomBridge * /*dom*/, const std::string & /*appId*/) override {}
    void onImeActiveChanged(bool active) override {
        if (!mProfile.quirks.useStockFalconSidecar && mProfile.quirks.useStockJsapiExport) {
            if (active) {
                StockOcrVoiceBridge::instance().installHooks();
            } else {
                StockOcrVoiceBridge::instance().onImeClosed();
            }
        }
    }

    void registerSessionJsapis(WlCairoWindow *window,
                               PackageManager *pkgMgr,
                               const SystemSessionHooks &hooks) override {
        if (!mSystemLoaders.empty()) {
            registerCoreSystemJsapis(window, pkgMgr, hooks);
            JQuick::restoreCModuleLoaders(mSystemLoaders);
        } else {
            registerAllSystemJsapis(window, pkgMgr, nullptr, hooks);
        }
    }

    bool onTouchIntercept(TouchPhase phase,
                          float lx,
                          float ly,
                          int64_t eventTimeMs,
                          const std::string &currentAppId,
                          const std::string &homeAppId,
                          DomBridge *dom,
                          bool allowLeftSwipeBack = true,
                          bool immersiveMode = false) override {
        return mEdgeGestures.onTouch(activeDeviceProfile(), mWindow, phase, lx, ly, eventTimeMs,
                                     currentAppId, homeAppId, dom, mHostCbs, allowLeftSwipeBack, immersiveMode);
    }

    bool isTrackingPanelGesture() const override {
        return mEdgeGestures.isTrackingPanelGesture();
    }

    int64_t checkTimers(int64_t nowMs) override {
        int64_t nextBridgeMs = -1;
        if (mAppKeepScreenOn && (mLastWakePingMs == 0 || (nowMs - mLastWakePingMs) >= 25000)) {
            mLastWakePingMs = nowMs;
            pingStockInputEventDaemon();
        }
        if (mProfile.quirks.useStockJsapiExport && !mProfile.quirks.useStockFalconSidecar) {
            nextBridgeMs = StockOcrVoiceBridge::instance().tick(nowMs);
        }
        auto mergeNext = [&](int64_t cand) -> int64_t {
            if (cand < 0) return nextBridgeMs;
            if (nextBridgeMs < 0) return cand;
            return std::min(nextBridgeMs, cand);
        };
        if (mAppKeepScreenOn) {
            int64_t remWake = 25000 - (nowMs - mLastWakePingMs);
            if (remWake > 0) nextBridgeMs = mergeNext(remWake);
        }
#if defined(OF_DISPLAY_WAYLAND)
        const int64_t spinIntervalMs = 1000;
#else
        if (mSecondaryInitialized) {
            return nextBridgeMs;
        }
#endif
        const int64_t pollIntervalMs = mSecondaryInitialized
#if defined(OF_DISPLAY_WAYLAND)
                                           ? spinIntervalMs
#else
                                           ? -1
#endif
                                           : 100;
        if (pollIntervalMs < 0) return nextBridgeMs;
        if (mLastPollCheckMs > 0 && (nowMs - mLastPollCheckMs) < pollIntervalMs) {
            return mergeNext(pollIntervalMs - (nowMs - mLastPollCheckMs));
        }
        mLastPollCheckMs = nowMs;

        if (!mSecondaryInitialized && isSecondaryMountedNow()) {
            completeSecondaryStartup();
        }
#if defined(OF_DISPLAY_WAYLAND)
        if (mProfile.supportsLeftHandMode && mWindow) {
            pollWestonSpinConfig();
        }
#endif

        if (!mSecondaryInitialized) return mergeNext(100);
#if defined(OF_DISPLAY_WAYLAND)
        if (mProfile.supportsLeftHandMode) return mergeNext(spinIntervalMs);
#endif
        return nextBridgeMs;
    }

    bool isScreenOff() const override { return DeviceHalHub::instance().isScreenOff(); }
    void setScreenOff(bool off) override {
        if (mWindow) mWindow->setScreenPower(!off);
        (void)DeviceHalHub::instance().setScreenOff(off);
        if (!off && mWindow) mWindow->markDirty();
    }
    void setAppKeepScreenOn(bool on) override {
        if (mAppKeepScreenOn == on) return;
        mAppKeepScreenOn = on;
        if (on) {
            int wfd = open("/tmp/of_app_wakelock", O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            if (wfd >= 0) close(wfd);
            if (!fileExists("/tmp/mp3playing")) {
                int mfd = open("/tmp/mp3playing", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
                if (mfd >= 0) {
                    close(mfd);
                    mCreatedStockMp3Flag = true;
                }
            }
            mLastWakePingMs = 0;
            pingStockInputEventDaemon();
        } else {
            unlink("/tmp/of_app_wakelock");
            if (mCreatedStockMp3Flag) {
                unlink("/tmp/mp3playing");
                mCreatedStockMp3Flag = false;
            }
        }
    }
    void notifyUserActivity() override {}
    void appendPollFds(std::vector<struct pollfd> & /*pfds*/) const override {}
    void processPollEvents(const std::vector<struct pollfd> & /*pfds*/, size_t /*startIdx*/) override {}

    void stopAudioForApp(const std::string &appId) override {
        if (!appId.empty()) {
            AudioPlayerEngine::instance().stopForApp(appId);
            SfxMixer::instance().unloadAllForApp(appId);
            MediaSessionManager::instance().clearSession(appId);
        }
    }
    BackendAudioStatus queryAudioStatus() const override {
        auto ms = MediaSessionManager::instance().currentSession();
        if (ms.active) {
            BackendAudioStatus out;
            out.active = true;
            out.playing = ms.playing;
            out.paused = ms.paused;
            out.appId = ms.appId;
            out.positionMs = ms.estimatedPositionMs();
            out.rate = ms.rate;
            return out;
        }
        auto st = AudioPlayerEngine::instance().status();
        BackendAudioStatus out;
        out.active = st.active;
        out.playing = st.playing;
        out.paused = st.paused;
        out.appId = st.appId;
        out.uuid = st.uuid;
        out.positionMs = st.positionMs;
        out.rate = st.rate;
        return out;
    }
    int dispatchAidEvent(JSContext *ctx,
                         const std::string &evType,
                         const std::string &rawJson) override {
        if (mSystemLoaders.empty()) {
            return dispatchAidEventToJs(ctx, evType, rawJson);
        }
        return 0;
    }

private:
    static bool isSecondaryMountedNow() {
        return JQuick::isSecondaryStartUp() ||
               fileExists("/tmp/SecondaryStartupFlag") ||
               dirExists("/userdisk/secondary/miniapp");
    }

    void *loadOneStockPlugin(const std::string &soPath) {
        if (soPath.empty() || !fileExists(soPath.c_str())) return nullptr;
        char resolvedBuf[PATH_MAX];
        std::string canon = realpath(soPath.c_str(), resolvedBuf) ? std::string(resolvedBuf) : soPath;
        if (!mLoadedRealPaths.insert(canon).second) return nullptr;

        void *h = nullptr;
        if (JQuick::loadSystemJsapiPlugin(soPath.c_str(), &h)) {
            fprintf(stderr, "[OpenFalcon/Stock] Loaded stock hardware JSAPI plugin: %s\n", soPath.c_str());
            return h ? h : reinterpret_cast<void *>(1);
        }
        fprintf(stderr, "[OpenFalcon/Stock] Warning: failed loading %s\n", soPath.c_str());
        return nullptr;
    }

    static void ensureStockScreenAwake(void *exportHandle) {
        using SingletonFn = void *(*)();
        using GetScreenStateFn = int (*)(void *);
        using ScreenOnOffFn = int (*)(void *, int);
        void *lookupHandle = (exportHandle && exportHandle != reinterpret_cast<void *>(1))
                                 ? exportHandle
                                 : RTLD_DEFAULT;
        auto resolveSym = [&](const char *sym) -> void * {
            void *p = dlsym(lookupHandle, sym);
            if (!p && lookupHandle != RTLD_DEFAULT) {
                p = dlsym(RTLD_DEFAULT, sym);
            }
            return p;
        };
        auto getInst = reinterpret_cast<SingletonFn>(
            resolveSym("_ZN11YDALBASEAPI10YSingletonIN7YDALAPI17YBrightnessModuleEE8instanceEv"));
        auto getState = reinterpret_cast<GetScreenStateFn>(
            resolveSym("_ZN7YDALAPI17YBrightnessModule14getScreenStateEv"));
        auto setOnOff = reinterpret_cast<ScreenOnOffFn>(
            resolveSym("_ZN7YDALAPI17YBrightnessModule11screenOnOffEi"));
        if (!getInst || !getState || !setOnOff) return;
        if (void *inst = getInst()) {
            if (getState(inst) == 0) {
                setOnOff(inst, 1);
                fprintf(stderr, "[OpenFalcon/Stock] Woke sleeping screen via YBrightnessModule::screenOnOff(1)\n");
            }
        }
    }

    static void ensureButtonEventSingleton(void *exportHandle) {
        using SingletonFn = void *(*)();
        void *lookupHandle = (exportHandle && exportHandle != reinterpret_cast<void *>(1))
                                 ? exportHandle
                                 : RTLD_DEFAULT;
        auto getBtnInst = reinterpret_cast<SingletonFn>(
            dlsym(lookupHandle, "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI18YButtonEventModuleEE8instanceEv"));
        if (!getBtnInst && lookupHandle != RTLD_DEFAULT) {
            getBtnInst = reinterpret_cast<SingletonFn>(
                dlsym(RTLD_DEFAULT, "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI18YButtonEventModuleEE8instanceEv"));
        }
        if (getBtnInst) {
            (void)getBtnInst();
        }
    }

    void completeSecondaryStartup() {
        mSecondaryInitialized = true;
        fprintf(stderr, "[OpenFalcon/Stock] Secondary section mounted; loading secondary JSAPIs & fonts\n");

        void *secondaryExportHandle = nullptr;
        if (!mDeferredSecondaryLibs.empty()) {
            falcon::setJSModuleContext("");
            auto savedLoaders = JQuick::snapshotCModuleLoaders();
            JQuick::clearCModuleLoaders();
            JQuick::restoreCModuleLoaders(mSystemLoaders);
            for (const std::string &soPath : mDeferredSecondaryLibs) {
                void *h = loadOneStockPlugin(soPath);
                if (h && h != reinterpret_cast<void *>(1)) {
                    secondaryExportHandle = h;
                }
            }
            mDeferredSecondaryLibs.clear();
            mSystemLoaders = JQuick::snapshotCModuleLoaders();
            JQuick::clearCModuleLoaders();
            JQuick::restoreCModuleLoaders(savedLoaders);
            if (mHostCbs.onSystemJsapisUpdated) {
                mHostCbs.onSystemJsapisUpdated(mSystemLoaders);
            }
        }

        ensureButtonEventSingleton(secondaryExportHandle);
        syncInitialHandedness(secondaryExportHandle);
        if (mProfile.quirks.useStockJsapiExport && !mProfile.quirks.useStockFalconSidecar) {
            StockOcrVoiceBridge::instance().installHooks();
        }

        reloadFontManager();
        clearLayoutFontCaches();
        if (mHostCbs.onFontsReloaded) {
            mHostCbs.onFontsReloaded();
        }
        reloadStockPackageBridge();
        if (mPkgMgr) mPkgMgr->invalidateCache();
        JQuick::setIsSecondaryStartUp(true);
        JQuick::setCustomEnvBool("secondary_section_initialed", true);
        if (mWindow) mWindow->markDirty();
    }

    void migrateInvertedX7pGripHandOnce() {
        if (mProfile.boardId != "youdao-x7pro" || !mProfile.supportsLeftHandMode || !mWindow) {
            return;
        }
        if (detail::readSysConfigValue("x7p_grip_v2") == "1") {
            return;
        }
        if (pollWestonSpinConfig()) {
            detail::writeSysConfigValue("x7p_grip_v2", "1");
            return;
        }
        if (hasSavedGripHandPref() && queryGripHand() == PenGripHand::Left) {
            saveGripHand(PenGripHand::Right);
            mWindow->setGripHand(PenGripHand::Right);
            setActiveWindowRotated180(mWindow->isRotated180());
            JQuick::setCustomEnvBool("IsRightHandMode", true);
        }
        detail::writeSysConfigValue("x7p_grip_v2", "1");
    }

    void seedWestonSpinStatBaseline() {
        constexpr const char *kSpinConf = "/tmp/.weston_spin_drm.conf";
        struct stat st{};
        if (stat(kSpinConf, &st) == 0) {
            mWestonSpinMtimeSec = static_cast<int64_t>(st.st_mtim.tv_sec);
            mWestonSpinMtimeNsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
            mWestonSpinSize = static_cast<int64_t>(st.st_size);
        }
    }

    bool pollWestonSpinConfig() {
        constexpr const char *kSpinConf = "/tmp/.weston_spin_drm.conf";
        struct stat st{};
        if (stat(kSpinConf, &st) != 0) return false;
        const int64_t msec = static_cast<int64_t>(st.st_mtim.tv_sec);
        const int64_t mnsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
        const int64_t sz = static_cast<int64_t>(st.st_size);
        if (msec == mWestonSpinMtimeSec && mnsec == mWestonSpinMtimeNsec && sz == mWestonSpinSize) {
            return true;
        }
        mWestonSpinMtimeSec = msec;
        mWestonSpinMtimeNsec = mnsec;
        mWestonSpinSize = sz;

        std::ifstream ifs(kSpinConf);
        if (!ifs) return false;
        std::string line;
        std::getline(ifs, line);
        const bool has180 = (line.find("rotate180") != std::string::npos);
        const bool has0 = (line.find("rotate0") != std::string::npos);
        if (has180 || has0) {
            const bool isRightHand = mProfile.gripRightRotates180 ? has180 : !has180;
            const PenGripHand newHand = isRightHand ? PenGripHand::Right : PenGripHand::Left;
            saveGripHand(newHand);
            mWindow->setGripHand(newHand);
            setActiveWindowRotated180(mWindow->isRotated180());
            JQuick::setCustomEnvBool("IsRightHandMode", isRightHand);
            mWindow->markDirty();
            return true;
        }
        return false;
    }

    void syncInitialHandedness(void *exportHandle) {
        if (!mProfile.supportsLeftHandMode || !mWindow) return;
        if (hasSavedGripHandPref() && mProfile.quirks.westonHandlesSpinRotation) {
            seedWestonSpinStatBaseline();
            JQuick::setCustomEnvBool("IsRightHandMode", mWindow->gripHand() == PenGripHand::Right);
            return;
        }
        if (pollWestonSpinConfig()) return;
        if (hasSavedGripHandPref()) {
            JQuick::setCustomEnvBool("IsRightHandMode", mWindow->gripHand() == PenGripHand::Right);
            return;
        }

        // Query persisted handedness from YSystemInfoModule::Instance()->getScreenFliped() when available (e.g. X7P)
        void *lookupHandle = (exportHandle && exportHandle != reinterpret_cast<void *>(1))
                                 ? exportHandle
                                 : RTLD_DEFAULT;
        using SysInfoInstFn = void *(*)();
        using GetScreenFlipedFn = bool (*)(void *);
        auto instFn = reinterpret_cast<SysInfoInstFn>(
            dlsym(lookupHandle, "_ZN7YDALAPI17YSystemInfoModule8InstanceEv"));
        auto flipFn = reinterpret_cast<GetScreenFlipedFn>(
            dlsym(lookupHandle, "_ZN7YDALAPI17YSystemInfoModule15getScreenFlipedEv"));
        if (!instFn || !flipFn) {
            instFn = reinterpret_cast<SysInfoInstFn>(
                dlsym(RTLD_DEFAULT, "_ZN7YDALAPI17YSystemInfoModule8InstanceEv"));
            flipFn = reinterpret_cast<GetScreenFlipedFn>(
                dlsym(RTLD_DEFAULT, "_ZN7YDALAPI17YSystemInfoModule15getScreenFlipedEv"));
        }
        if (instFn && flipFn) {
            if (void *inst = instFn()) {
                bool flipped = flipFn(inst);
                const bool isRightHand = mProfile.gripRightRotates180 ? flipped : !flipped;
                mWindow->setGripHand(isRightHand ? PenGripHand::Right : PenGripHand::Left);
                JQuick::setCustomEnvBool("IsRightHandMode", isRightHand);
                return;
            }
        }

        // Fallback for coco_platform (e.g. X5): YSettingManagerModule::instance()->isRightHandMode()
        auto setMgrInstFn = reinterpret_cast<SysInfoInstFn>(
            dlsym(lookupHandle, "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI21YSettingManagerModuleEE8instanceEv"));
        auto isRightFn = reinterpret_cast<GetScreenFlipedFn>(
            dlsym(lookupHandle, "_ZNK7YDALAPI21YSettingManagerModule15isRightHandModeEv"));
        if (!setMgrInstFn || !isRightFn) {
            setMgrInstFn = reinterpret_cast<SysInfoInstFn>(
                dlsym(RTLD_DEFAULT, "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI21YSettingManagerModuleEE8instanceEv"));
            isRightFn = reinterpret_cast<GetScreenFlipedFn>(
                dlsym(RTLD_DEFAULT, "_ZNK7YDALAPI21YSettingManagerModule15isRightHandModeEv"));
        }
        if (setMgrInstFn && isRightFn) {
            if (void *inst = setMgrInstFn()) {
                bool isRightHand = isRightFn(inst);
                mWindow->setGripHand(isRightHand ? PenGripHand::Right : PenGripHand::Left);
                JQuick::setCustomEnvBool("IsRightHandMode", isRightHand);
            }
        }
    }

    static void pingStockInputEventDaemon() {
        DIR *d = opendir("/proc");
        if (!d) return;
        struct dirent *ent = nullptr;
        while ((ent = readdir(d)) != nullptr) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            std::string commPath = std::string("/proc/") + ent->d_name + "/comm";
            std::ifstream ifs(commPath);
            std::string comm;
            if (ifs && std::getline(ifs, comm)) {
                while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) comm.pop_back();
                if (comm == "input-event-dae" || comm == "input-event-daemon") {
                    long pid = std::strtol(ent->d_name, nullptr, 10);
                    if (pid > 1) (void)kill(static_cast<pid_t>(pid), SIGUSR1);
                }
            }
        }
        closedir(d);
    }

    RuntimePlatformProfile mProfile;
    WlCairoWindow *mWindow = nullptr;
    PackageManager *mPkgMgr = nullptr;
    PlatformHostCallbacks mHostCbs;
    std::map<std::string, JQuickCModuleLoaderFn> mSystemLoaders;
    std::vector<std::string> mDeferredSecondaryLibs;
    std::set<std::string> mLoadedRealPaths;
    bool mSecondaryInitialized = false;
    bool mAppKeepScreenOn = false;
    bool mCreatedStockMp3Flag = false;
    int64_t mLastWakePingMs = 0;
    int64_t mLastPollCheckMs = 0;
    int64_t mWestonSpinMtimeSec = -1;
    int64_t mWestonSpinMtimeNsec = -1;
    int64_t mWestonSpinSize = -1;
    EdgeGestureRecognizer mEdgeGestures;
};

} // namespace

std::unique_ptr<IPlatformBackend> createPlatformBackend(const RuntimePlatformProfile & /*profile*/) {
    return std::make_unique<YoudaoStockBackend>();
}

} // namespace openfalcon

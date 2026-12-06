// SPDX-License-Identifier: MIT
#include "openfalcon/platform_backend.h"

#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <limits.h>
#include <map>
#include <memory>
#include <set>
#include <sys/stat.h>

namespace openfalcon {

namespace {

bool fileExists(const char *path) {
    struct stat st{};
    return path && stat(path, &st) == 0;
}

WlCairoWindow *g_stockWin = nullptr;

class YoudaoStockBackend final : public IPlatformBackend {
public:
    bool init(const RuntimePlatformProfile &profile,
              WlCairoWindow *window,
              PackageManager * /*pkgMgr*/,
              const PlatformHostCallbacks &hostCbs) override {
        mProfile = profile;
        mWindow = window;
        mHostCbs = hostCbs;

        // Ensure fontconfig/libc have zh_CN UTF-8 locale even when launched from minimal daemon env
        setenv("LC_ALL", "zh_CN.utf8", 0);
        setenv("LANG", "zh_CN.utf8", 0);

        g_stockWin = window;

        JQuick::registerScreenFlippedCallback([](bool flipped) {
            if (g_stockWin) {
                g_stockWin->setGripHand(flipped ? PenGripHand::Right : PenGripHand::Left);
                g_stockWin->markDirty();
            }
        });

        JQuick::registerInjectKeyEventFunc([](JQuick::KeyAction action, KeyCode /*code*/, int /*flags*/) -> bool {
            if (action == JQuick::KeyDown && g_stockWin) {
                // Ensure fresh frame is presented immediately when Power button wakes DSI/DPI panel from DPMS Off
                g_stockWin->setScreenPower(true);
                g_stockWin->markDirty();
            }
            // Return false so YKeyEventTranslator forwards Power, Home, and Head keys to YButtonEventModule
            return false;
        });

        // Note: Do NOT call YBrightnessModule::keepScreenOn() on physical TouchPhase::Down!
        // Stock Linux `input-event-daemon` monitors touch evdev directly to reset the idle timer;
        // calling keepScreenOn() invokes yd_hal_tap() which injects synthetic (1025, 1025) events.

        mSystemLoaders.clear();
        if (mProfile.quirks.useStockJsapiExport) {
#if defined(__arm__)
            // uClibc ld.so does not expose main binary DT_NEEDED libs into RTLD_GLOBAL for plugin dlopen()
            for (const char *yLib : {"libyddal_base.so", "libyddal_base_core.so",
                                     "libyddal_business_core.so", "libyddal_base_nmt.so"}) {
                (void)dlopen(yLib, RTLD_LAZY | RTLD_GLOBAL);
            }
#endif
            JQuick::clearCModuleLoaders();
            bool loadedAny = false;
            void *exportHandle = nullptr;
            std::set<std::string> loadedRealPaths;
            for (const std::string &soPath : mProfile.storage.stockJsapiLibs) {
                if (soPath.empty() || !fileExists(soPath.c_str())) continue;
                char resolvedBuf[PATH_MAX];
                std::string canon = realpath(soPath.c_str(), resolvedBuf) ? std::string(resolvedBuf) : soPath;
                if (!loadedRealPaths.insert(canon).second) continue;

                void *h = nullptr;
                if (JQuick::loadSystemJsapiPlugin(soPath.c_str(), &h)) {
                    fprintf(stderr, "[OpenFalcon/Stock] Loaded stock hardware JSAPI plugin: %s\n", soPath.c_str());
                    if (h) exportHandle = h;
                    loadedAny = true;
                } else {
                    fprintf(stderr, "[OpenFalcon/Stock] Warning: failed loading %s\n", soPath.c_str());
                }
            }
            mSystemLoaders = JQuick::snapshotCModuleLoaders();
            fprintf(stderr, "[OpenFalcon/Stock] Captured %zu stock hardware JSAPI modules (loaded=%d)\n",
                    mSystemLoaders.size(), loadedAny ? 1 : 0);

            if (fileExists("/usr/bin/hal-screen")) {
                (void)system("/usr/bin/hal-screen on >/dev/null 2>&1");
            }
            using SingletonFn = void *(*)();
            if (exportHandle) {
                if (auto getBtnInst = reinterpret_cast<SingletonFn>(
                        dlsym(exportHandle, "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI18YButtonEventModuleEE8instanceEv"))) {
                    (void)getBtnInst();
                }
            }
        }
        return true;
    }

    void shutdown() override {
        if (g_stockWin) {
            g_stockWin->setPreTouchCallback(nullptr);
        }
        JQuick::registerScreenFlippedCallback(nullptr);
        JQuick::registerInjectKeyEventFunc(nullptr);
        g_stockWin = nullptr;
        mWindow = nullptr;
        mSystemLoaders.clear();
    }

    void onActiveDomChanged(DomBridge * /*dom*/) override {}
    void onSessionClosing(DomBridge * /*dom*/, const std::string & /*appId*/) override {}

    void registerSessionJsapis(WlCairoWindow *window,
                               PackageManager *pkgMgr,
                               const SystemSessionHooks &hooks) override {
        registerCoreSystemJsapis(window, pkgMgr, hooks);
        if (!mSystemLoaders.empty()) {
            JQuick::restoreCModuleLoaders(mSystemLoaders);
        }
    }

    bool onTouchIntercept(TouchPhase phase,
                          float lx,
                          float ly,
                          int64_t eventTimeMs,
                          const std::string &currentAppId,
                          const std::string &homeAppId,
                          DomBridge *dom) override {
        return mEdgeGestures.onTouch(mProfile, mWindow, phase, lx, ly, eventTimeMs,
                                     currentAppId, homeAppId, dom, mHostCbs);
    }

    int64_t checkTimers(int64_t /*nowMs*/) override { return -1; }
    bool isScreenOff() const override { return false; }
    void setScreenOff(bool /*off*/) override {}
    void notifyUserActivity() override {}
    void appendPollFds(std::vector<struct pollfd> & /*pfds*/) const override {}
    void processPollEvents(const std::vector<struct pollfd> & /*pfds*/, size_t /*startIdx*/) override {}

    void stopAudioForApp(const std::string & /*appId*/) override {}
    BackendAudioStatus queryAudioStatus() const override { return {}; }
    int dispatchAidEvent(JSContext * /*ctx*/,
                         const std::string & /*evType*/,
                         const std::string & /*rawJson*/) override {
        return 0;
    }

private:
    RuntimePlatformProfile mProfile;
    WlCairoWindow *mWindow = nullptr;
    PlatformHostCallbacks mHostCbs;
    std::map<std::string, JQuickCModuleLoaderFn> mSystemLoaders;
    EdgeGestureRecognizer mEdgeGestures;
};

} // namespace

std::unique_ptr<IPlatformBackend> createPlatformBackend(const RuntimePlatformProfile & /*profile*/) {
    return std::make_unique<YoudaoStockBackend>();
}

} // namespace openfalcon

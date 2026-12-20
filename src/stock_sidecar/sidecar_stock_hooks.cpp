// SPDX-License-Identifier: MIT
#include "sidecar_internal.h"

using namespace openfalcon::sidecar_internal;

extern "C" JSContext *JS_NewContext(JSRuntime *rt) {
    using Fn = JSContext *(*)(JSRuntime *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "JS_NewContext"));
    ensureStockSidecarJqPolyfills();
    return orig ? orig(rt) : nullptr;
}

extern "C" void _ZN6falcon16initSettingPanelEv() {
    ensureStockSidecarJqPolyfills();
    if (isSidecarOwner()) {
        static bool sLogged = false;
        if (!sLogged) {
            sLogged = true;
            std::fprintf(stderr, "[StockSidecar] Suppressed stock falcon::initSettingPanel()\n");
        }
        return;
    }
    using Fn = void (*)();
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "_ZN6falcon16initSettingPanelEv"));
    if (orig) orig();
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeButtonClickEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeButtonClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeDoubleClickEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeDoubleClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate21onHomeButtonLongPressEv(void *self) {
    if (isSidecarOwner() && g_hostImeCaptureWanted.load(std::memory_order_acquire)) {
        return;
    }
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate21onHomeButtonLongPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcmPv(
    void *self, char *data, unsigned long len, void *ud) {
    if (isSidecarOwner()) {
        openfalcon::StockOcrVoiceBridge::instance().handlePreloadTextMsg(
            self, data, static_cast<size_t>(len), ud);
        return;
    }
    using Fn = void (*)(void *, char *, unsigned long, void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcmPv"));
    if (orig) orig(self, data, len, ud);
}

extern "C" void _ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcjPv(
    void *self, char *data, unsigned int len, void *ud) {
    if (isSidecarOwner()) {
        openfalcon::StockOcrVoiceBridge::instance().handlePreloadTextMsg(
            self, data, static_cast<size_t>(len), ud);
        return;
    }
    using Fn = void (*)(void *, char *, unsigned int, void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcjPv"));
    if (orig) orig(self, data, len, ud);
}

extern "C" int _ZN7greenui7post_fbEPvRKNS_4RectEii(void *src, const void *dirty, int w, int h) {
    using Fn = int (*)(void *, const void *, int, int);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7greenui7post_fbEPvRKNS_4RectEii"));
    const uint32_t beforeSeq = g_vfbPresentedSeq.load(std::memory_order_acquire);
    int rc = 0;
    if (orig) {
        rc = orig(src, dirty, w, h);
    }
    if (isSidecarOwner() && g_displayMode == SidecarDisplayMode::FbdevEvdev &&
        g_vfbPresentedSeq.load(std::memory_order_acquire) == beforeSeq) {
        presentVirtualFbToHostShm();
    }
    return rc;
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate22onPowerButtonLongPressEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate22onPowerButtonLongPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonPressEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate19onPowerButtonReleseEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate19onPowerButtonReleseEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonClickEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN6JQuick13setScreenFlipEb(bool flip) {
    if (isSidecarOwner()) {
        // OpenFalcon Host (WlCairoWindow) already handles 180-degree compositing & touch transform;
        // suppress stock internal buffer flip to prevent double-rotation.
        return;
    }
    using Fn = void (*)(bool);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "_ZN6JQuick13setScreenFlipEb"));
    if (orig) orig(flip);
}

extern "C" void _ZN7greenui12NativeWindow12bootCompleteEv(void *self) {
    static auto orig = reinterpret_cast<BootCompleteFn>(
        ::dlsym(RTLD_NEXT, "_ZN7greenui12NativeWindow12bootCompleteEv"));
    if (orig) {
        orig(self);
    }
    if (!isSidecarOwner()) return;
    ensureStockSidecarJqPolyfills();

    auto stackInstFn = reinterpret_cast<FalconStackInstFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN6falcon11FalconStack8instanceEv"));
    auto addIntFn = reinterpret_cast<FalconStackAddIntFn>(::dlsym(
        RTLD_DEFAULT,
        "_ZN6falcon11FalconStack22addStartAppInterceptorEPFbRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES8_RKSt3mapIS6_S6_St4lessIS6_ESaISt4pairIS7_S6_EEEE"));
    if (stackInstFn && addIntFn) {
        if (void *st = stackInstFn()) {
            addIntFn(st, onStockStartAppIntercept);
        }
    }

    {
        openfalcon::StockOcrVoiceCallbacks cbs;
        cbs.emitAidEvent = [](const std::string &evType, const std::string &rawJson) {
            sendHostMsg(openfalcon::OfSubMsgType::AidEvent, 0u, 0u, evType, rawJson);
        };
        cbs.isOcrCaptureActive = []() {
            return g_hostImeCaptureWanted.load(std::memory_order_acquire);
        };
        const char *platEnv = std::getenv("OPENFALCON_STOCK_PLATFORM_ID");
        const char *platId = (platEnv && platEnv[0]) ? platEnv : "almond_platform";
        openfalcon::StockOcrVoiceBridge::instance().init(platId, /*preloadMode=*/true, cbs);
        openfalcon::StockOcrVoiceBridge::instance().installHooks();
    }

    std::string pendingApp, pendingPage;
    std::map<std::string, std::string> pendingParams;
    bool hasPending = false;
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        __atomic_store_n(&g_bootCompleted, true, __ATOMIC_RELEASE);
        if (rs.hasPendingLaunch && !rs.pendingApp.empty()) {
            hasPending = true;
            pendingApp = std::move(rs.pendingApp);
            pendingPage = std::move(rs.pendingPage);
            pendingParams = std::move(rs.pendingParams);
            rs.pendingParams.clear();
            rs.hasPendingLaunch = false;
        }
    }
    std::fprintf(stderr, "[StockSidecar] Stock bootComplete() finished (pendingLaunch=%s)\n",
                 hasPending ? pendingApp.c_str() : "none");
    if (hasPending) {
        callStockStartApp(pendingApp, pendingPage, pendingParams);
    } else if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
               g_hdr && __atomic_load_n(&g_hdr->bootDone, __ATOMIC_ACQUIRE) != 0) {
        setSidecarChoreographerPaused(true);
    }
}

static bool isSidecarBgOrOverlayCategory(const std::string &cat) {
    return cat == "GUIDE" ||
           cat == "IM_PANEL_DICT" ||
           cat == "IM_PANEL" ||
           cat == "Youdao_IM" ||
           cat == "INPUT_METHOD" ||
           cat == "PARENTCONTROL" ||
           cat == "USER_CENTER" ||
           cat == "RECORD_SERVICES" ||
           cat == "HOME_MODE";
}

static bool extractJsonStringFieldAfter(const std::string &txt, size_t start, size_t limit,
                                        const char *key, std::string &out) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t kpos = txt.find(pat, start);
    if (kpos == std::string::npos || kpos >= limit) return false;
    size_t p = txt.find(':', kpos + pat.size());
    if (p == std::string::npos || p >= limit) return false;
    ++p;
    while (p < limit && (txt[p] == ' ' || txt[p] == '\t' || txt[p] == '\n' || txt[p] == '\r')) ++p;
    if (p >= limit || txt[p] != '"') return false;
    ++p;
    std::string val;
    while (p < limit && txt[p] != '"') {
        if (txt[p] == '\\' && p + 1 < limit) {
            ++p;
        }
        val.push_back(txt[p++]);
    }
    out = std::move(val);
    return !out.empty();
}

static void collectSidecarBgIdsFromRegistry(const char *path, std::unordered_set<std::string> &out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return;
    std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (txt.empty()) return;

    size_t i = 0;
    bool inStr = false;
    while (i < txt.size()) {
        char c = txt[i];
        if (c == '"' && (i == 0 || txt[i - 1] != '\\')) {
            inStr = !inStr;
            ++i;
            continue;
        }
        if (inStr) {
            ++i;
            continue;
        }
        if (c == '{') {
            size_t objStart = i;
            int depth = 1;
            size_t j = i + 1;
            bool innerStr = false;
            while (j < txt.size() && depth > 0) {
                char jc = txt[j];
                if (jc == '"' && txt[j - 1] != '\\') {
                    innerStr = !innerStr;
                } else if (!innerStr) {
                    if (jc == '{') ++depth;
                    else if (jc == '}') --depth;
                }
                ++j;
            }
            if (depth == 0) {
                std::string appId, cat;
                if (!extractJsonStringFieldAfter(txt, objStart, j, "id", appId)) {
                    (void)extractJsonStringFieldAfter(txt, objStart, j, "appid", appId);
                }
                if (!appId.empty()) {
                    if (!extractJsonStringFieldAfter(txt, objStart, j, "Category", cat)) {
                        (void)extractJsonStringFieldAfter(txt, objStart, j, "category", cat);
                    }
                    const bool hasInvisible = (txt.find("\"Invisible\":true", objStart) < j) ||
                                              (txt.find("\"Invisible\": true", objStart) < j);
                    if (isSidecarBgOrOverlayCategory(cat) || hasInvisible) {
                        out.insert(appId);
                    }
                }
            }
        }
        ++i;
    }
}

static bool isSidecarBgOrOverlayStockApp(const std::string &appId) {
    if (appId.empty()) return false;
    if (appId == "8001671616562847" || // PARENTCONTROL usage timer daemon
        appId == "8080282263329158" || // userCenter background daemon
        appId == "8080282888534774" || // stock power overlay
        appId == "8001666679481944" || // stock guide / IME overlay
        appId == "8080272540443923") { // legacy X3S IME
        return true;
    }
    static std::once_flag sOnce;
    static std::unordered_set<std::string> *sBgIds = new std::unordered_set<std::string>();
    std::call_once(sOnce, []() {
        collectSidecarBgIdsFromRegistry("/etc/miniapp/resources/local_packages.json", *sBgIds);
        collectSidecarBgIdsFromRegistry("/oem/secondary/etc/miniapp/resources/local_packages.json", *sBgIds);
    });
    return sBgIds->count(appId) > 0;
}

extern "C" void _ZN6JQuick18notifyAppLifecycleENS_14LifecycleStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE(
    int state,
    const std::string &appId) {
    static auto orig = reinterpret_cast<NotifyLifecycleFn>(::dlsym(
        RTLD_NEXT,
        "_ZN6JQuick18notifyAppLifecycleENS_14LifecycleStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
    if (orig) {
        orig(state, appId);
    }
    if (!isSidecarOwner() || appId.empty()) {
        return;
    }
    if (state == 4) {
        if (appId != g_stockHomeId && appId != g_stockPanelId && !isOpenFalconOwnedApp(appId)) {
            {
                auto &rs = runtimeState();
                std::lock_guard<std::mutex> lk(rs.mutex);
                if (rs.currentStockApp == appId) {
                    rs.currentStockApp.clear();
                    rs.currentStockPage = "index";
                }
                if (rs.hostTrackedApp == appId) {
                    rs.hostTrackedApp.clear();
                }
            }
            sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, appId, "__stock_destroyed__");
        }
        return;
    }
    if (state != 2) {
        return;
    }
    if (isHostImeOrOcrCapturing() && !isOpenFalconOwnedApp(appId)) {
        return;
    }
    {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        gs.activeAppId = appId;
        gs.activeIsPreset = (gs.presetApps.count(appId) > 0);
        auto it = gs.appOverrides.find(appId);
        gs.hasExplicitActiveMode = (it != gs.appOverrides.end());
        gs.explicitActiveMode = gs.hasExplicitActiveMode ? it->second : gs.globalMode;
    }

    std::string notifyApp;
    std::string notifyPage;
    bool hideToHostHome = false;
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        if (rs.currentStockApp != appId) {
            rs.currentStockPage = "index";
        }
        rs.currentStockApp = appId;
        if (appId == g_stockHomeId) {
            const bool hadBootHome = __atomic_exchange_n(&g_bootHomeSeen, true, __ATOMIC_ACQ_REL);
            if (hadBootHome && __atomic_load_n(&g_visible, __ATOMIC_ACQUIRE)) {
                if (!__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
                    onSidecarVisibilityChanged(false);
                    rs.hostTrackedApp.clear();
                    hideToHostHome = true;
                } else if (rs.hostTrackedApp != appId) {
                    rs.hostTrackedApp = appId;
                    notifyApp = appId;
                    notifyPage = "__stock_resumed__";
                }
            }
        } else if (appId != g_stockPanelId && !isOpenFalconOwnedApp(appId)) {
            const bool isBgStockDaemon = isSidecarBgOrOverlayStockApp(appId);
            if (!isBgStockDaemon) {
                const bool closeInducedResume =
                    (g_inFlightCloseCount.load(std::memory_order_acquire) > 0) ||
                    (monotonicMs64() < g_suppressCloseResumeUntilMs.load(std::memory_order_acquire));
                if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
                    __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                    if (!closeInducedResume) {
                        onSidecarVisibilityChanged(true);
                        rs.hostTrackedApp = appId;
                        notifyApp = appId;
                        notifyPage = "__stock_resumed__";
                    }
                } else if (__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) && appId != rs.hostTrackedApp) {
                    rs.hostTrackedApp = appId;
                    notifyApp = appId;
                    notifyPage = "__stock_resumed__";
                }
            }
        }
    }

    if (hideToHostHome) {
        std::fprintf(stderr, "[StockSidecar] Stock returned to stock home '%s'; returning to OpenFalcon home\n",
                     appId.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, "", "index");
    } else if (!notifyApp.empty()) {
        std::fprintf(stderr, "[StockSidecar] Stock resumed '%s'; syncing foreground to OpenFalcon Host\n",
                     notifyApp.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, notifyApp, notifyPage);
    }
}


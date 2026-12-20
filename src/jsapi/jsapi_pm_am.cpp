// SPDX-License-Identifier: MIT
#include "jsapi_internal.h"
#include "jquick/jquick_abi.h"
#include "jquick/jquick_pkg_bridge.h"
#include "openfalcon/compat_audit.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/intent_broker.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/posix_path_utils.h"
#include "openfalcon/vhal.h"
#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
#include "openfalcon/aid_client.h"
#include "openfalcon/audio_player.h"
#include "openfalcon/power_manager.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace openfalcon {
namespace jsapi_internal {

namespace {
static WlCairoWindow *&g_win = jsapiHostCtx().win;
static PackageManager *&g_pkg = jsapiHostCtx().pkg;
static PowerManager *&g_pwr = jsapiHostCtx().pwr;
static SystemSessionHooks &g_hooks = jsapiHostCtx().hooks;
} // namespace

// ======================= "pm" & "$am" modules =======================
JSValue serializeStockPkgToJs(JSContext *ctx, const JQuick::PackageInfo &p) {
    JSValue item = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, item, "appid", JS_NewString(ctx, p.appid.c_str()));
    JS_SetPropertyStr(ctx, item, "name", JS_NewString(ctx, p.name.c_str()));
    JS_SetPropertyStr(ctx, item, "appName", JS_NewString(ctx, p.name.c_str()));
    if (!p.props.is_null()) {
        std::string dumped = p.props.dump();
        JSValue parsed = JS_ParseJSON(ctx, dumped.c_str(), dumped.size(), "<props>");
        if (!JS_IsException(parsed)) {
            JS_SetPropertyStr(ctx, item, "props", parsed);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    if (!p.category.empty()) {
        JS_SetPropertyStr(ctx, item, "category", JS_NewString(ctx, p.category.c_str()));
    }
    JS_SetPropertyStr(ctx, item, "invisible", JS_NewBool(ctx, (p.flag & 0x3000) != 0));
    JS_SetPropertyStr(ctx, item, "version", JS_NewString(ctx, p.version.c_str()));
    JS_SetPropertyStr(ctx, item, "icon", JS_NewString(ctx, p.icon.c_str()));
    JS_SetPropertyStr(ctx, item, "installPath", JS_NewString(ctx, p.installPath.c_str()));
    JS_SetPropertyStr(ctx, item, "path", JS_NewString(ctx, p.installPath.c_str()));
    JS_SetPropertyStr(ctx, item, "dataDir", JS_NewString(ctx, p.dataDir.c_str()));
    JS_SetPropertyStr(ctx, item, "flag", JS_NewInt32(ctx, p.flag));
    bool canUninstall = p.props.is_object() && p.props["supportUnInstall"].bool_value();
    if ((p.flag & 0x1) != 0 ||
        openfalcon::isCoreNonOverwritableSystemApp(p.appid, p.category, p.flag) ||
        openfalcon::isSystemShellOrOverlayAppId(p.appid)) {
        canUninstall = false;
    }
    JS_SetPropertyStr(ctx, item, "supportUninstall", JS_NewBool(ctx, canUninstall));
    return item;
}

JSValue js_pm_list(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const auto &prof = activeDeviceProfile();
    JSValue arr = JS_NewArray(ctx);
    if (prof.quirks.useStockPackageBridge) {
        auto pkgs = JQuick::PackageManager::instance()->getInstalledPackages();
        uint32_t idx = 0;
        for (const auto &p : pkgs) {
            JS_SetPropertyUint32(ctx, arr, idx++, serializeStockPkgToJs(ctx, p));
        }
    } else if (g_pkg) {
        auto apps = g_pkg->listInstalledApps(ctx, false);
        uint32_t idx = 0;
        for (const auto &a : apps) {
            if (a.appid == prof.defaultHomeAppId) continue;
            JSValue item = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, item, "appid", JS_NewString(ctx, a.appid.c_str()));
            JS_SetPropertyStr(ctx, item, "name", JS_NewString(ctx, a.appName.c_str()));
            JS_SetPropertyStr(ctx, item, "appName", JS_NewString(ctx, a.appName.c_str()));
            JS_SetPropertyStr(ctx, item, "version", JS_NewString(ctx, a.version.c_str()));
            JS_SetPropertyStr(ctx, item, "icon", JS_NewString(ctx, a.iconPath.empty() ? "" : ("file://" + a.iconPath).c_str()));
            JS_SetPropertyStr(ctx, item, "installPath", JS_NewString(ctx, a.pkgDir.c_str()));
            JS_SetPropertyStr(ctx, item, "path", JS_NewString(ctx, a.pkgDir.c_str()));
            JS_SetPropertyStr(ctx, item, "supportUninstall", JS_NewBool(ctx, a.supportUninstall));
            JS_SetPropertyUint32(ctx, arr, idx++, item);
        }
    }
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_pm_getPackagesByCategory(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue arr = JS_NewArray(ctx);
    std::string cat;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { cat = s; JS_FreeCString(ctx, s); }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        cat = extractOptStrProp(ctx, argv[0], "category", "");
    }
    if (!cat.empty()) {
        auto pkgs = JQuick::PackageManager::instance()->getPackagesByCategory(cat);
        uint32_t idx = 0;
        for (const auto &p : pkgs) {
            JS_SetPropertyUint32(ctx, arr, idx++, serializeStockPkgToJs(ctx, p));
        }
    }
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_am_startApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string appId, page = "index";
    JSValue paramsObj = JS_UNDEFINED;

    auto serializeParamsIntoPage = [&](JSValueConst obj) {
        if (!JS_IsObject(obj)) return;
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, obj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
            return;
        }
        std::string qs;
        for (uint32_t i = 0; i < len; ++i) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            JSValue vv = JS_GetProperty(ctx, obj, tab[i].atom);
            if (JS_IsString(vv) || JS_IsNumber(vv) || JS_IsBool(vv)) {
                const char *vs = JS_ToCString(ctx, vv);
                if (k && vs) {
                    if (!qs.empty()) qs.push_back('&');
                    qs += urlEncodeComponent(k) + "=" + urlEncodeComponent(vs);
                }
                if (vs) JS_FreeCString(ctx, vs);
            }
            if (k) JS_FreeCString(ctx, k);
            JS_FreeValue(ctx, vv);
            JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
        if (!qs.empty()) {
            page += (page.find('?') == std::string::npos ? "?" : "&") + qs;
        }
    };

    if (argc > 0 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { appId = s; JS_FreeCString(ctx, s); }
        if (argc > 1 && JS_IsString(argv[1])) {
            const char *p = JS_ToCString(ctx, argv[1]);
            if (p) { page = p; JS_FreeCString(ctx, p); }
        } else if (argc > 1 && JS_IsObject(argv[1])) {
            paramsObj = JS_DupValue(ctx, argv[1]);
        }
        if (argc > 2 && JS_IsObject(argv[2])) {
            if (!JS_IsUndefined(paramsObj)) JS_FreeValue(ctx, paramsObj);
            paramsObj = JS_DupValue(ctx, argv[2]);
        }
    } else if (argc > 0 && JS_IsObject(argv[0])) {
        JSValue av = JS_GetPropertyStr(ctx, argv[0], "appid");
        if (JS_IsUndefined(av)) { JS_FreeValue(ctx, av); av = JS_GetPropertyStr(ctx, argv[0], "appID"); }
        if (JS_IsString(av)) {
            const char *s = JS_ToCString(ctx, av);
            if (s) { appId = s; JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, av);
        JSValue pv = JS_GetPropertyStr(ctx, argv[0], "page");
        if (JS_IsString(pv)) {
            const char *p = JS_ToCString(ctx, pv);
            if (p) { page = p; JS_FreeCString(ctx, p); }
        }
        JS_FreeValue(ctx, pv);

        static const char *kParamKeys[] = {"params", "param", "query", "options"};
        for (const char *pk : kParamKeys) {
            JSValue cand = JS_GetPropertyStr(ctx, argv[0], pk);
            if (JS_IsObject(cand)) {
                paramsObj = cand;
                break;
            }
            JS_FreeValue(ctx, cand);
        }
    }
    if (!JS_IsUndefined(paramsObj)) {
        serializeParamsIntoPage(paramsObj);
        JS_FreeValue(ctx, paramsObj);
    }
    if (appId.empty()) return JS_FALSE;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue req = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, req, "appId", JS_NewString(ctx, appId.c_str()));
    JS_SetPropertyStr(ctx, req, "page", JS_NewString(ctx, page.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_pending_launch", req);
    JS_FreeValue(ctx, global);
    if (DomBridge *bridge = DomBridge::fromContext(ctx)) {
        bridge->markPendingNav();
    }
    return JS_TRUE;
}

JSValue js_pm_uninstall(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!g_pkg || argc < 1) return JS_FALSE;
    if (!checkCallerShellPermission(ctx, "shell.settings", "pm.uninstall")) return JS_FALSE;
    const char *id = JS_ToCString(ctx, argv[0]);
    std::string err;
    bool ok = false;
    if (id) {
        if (!g_pkg->canUninstallApp(ctx, id, &err, nullptr)) {
            JS_FreeCString(ctx, id);
            return JS_FALSE;
        }
        if (g_hooks.stopAudioForApp) g_hooks.stopAudioForApp(id);
        if (g_hooks.stopApp) g_hooks.stopApp(id);
        ok = g_pkg->uninstallApp(ctx, id, err);
        JS_FreeCString(ctx, id);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_pm_getRunningApps(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string &homeId = activeDeviceProfile().defaultHomeAppId;
    JSValue arr = JS_NewArray(ctx);
    if (g_hooks.listRunningApps) {
        auto running = g_hooks.listRunningApps();
        uint32_t idx = 0;
        for (const auto &r : running) {
            if (r.appId == homeId) continue;
            JSValue item = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, item, "appid", JS_NewString(ctx, r.appId.c_str()));
            JS_SetPropertyStr(ctx, item, "foreground", JS_NewBool(ctx, r.foreground));
            JS_SetPropertyStr(ctx, item, "playingAudio", JS_NewBool(ctx, r.playingAudio));
            JS_SetPropertyStr(ctx, item, "pausedAudio", JS_NewBool(ctx, r.pausedAudio));
            JS_SetPropertyStr(ctx, item, "pinned", JS_NewBool(ctx, r.pinned));
            JS_SetPropertyStr(ctx, item, "hasActiveServices", JS_NewBool(ctx, r.hasActiveServices));
            JS_SetPropertyStr(ctx, item, "jsHeapBytes", JS_NewInt64(ctx, r.jsHeapBytes));
            JS_SetPropertyStr(ctx, item, "backgroundSinceMs", JS_NewInt64(ctx, r.backgroundSinceMs));
            JS_SetPropertyUint32(ctx, arr, idx++, item);
        }
    }
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_pm_isAppPinned(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string appId;
    if (JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { appId = cs; JS_FreeCString(ctx, cs); }
    } else if (JS_IsObject(argv[0])) {
        appId = extractOptStrProp(ctx, argv[0], "appid", extractOptStrProp(ctx, argv[0], "appId", ""));
    }
    if (appId.empty() || !g_hooks.isAppPinned) return JS_FALSE;
    return JS_NewBool(ctx, g_hooks.isAppPinned(appId));
}

JSValue js_pm_getPinnedApps(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue arr = JS_NewArray(ctx);
    if (g_hooks.listPinnedApps) {
        const auto list = g_hooks.listPinnedApps();
        for (uint32_t i = 0; i < list.size(); ++i) {
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, list[i].c_str()));
        }
    }
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_pm_getMaxPinnedApps(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewInt32(ctx, g_hooks.getMaxPinnedApps ? g_hooks.getMaxPinnedApps() : 4);
}

JSValue js_pm_setAppPinned(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.launcher|shell.sysui|shell.settings", "setAppPinned")) {
        JSValue fail = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, fail, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, fail, "appid", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, fail, "pinned", JS_FALSE);
        JS_SetPropertyStr(ctx, fail, "count", JS_NewInt32(ctx, g_hooks.listPinnedApps ? static_cast<int32_t>(g_hooks.listPinnedApps().size()) : 0));
        JS_SetPropertyStr(ctx, fail, "maxPinned", JS_NewInt32(ctx, g_hooks.getMaxPinnedApps ? g_hooks.getMaxPinnedApps() : 4));
        JS_SetPropertyStr(ctx, fail, "error", JS_NewString(ctx, "permission_denied"));
        return fail;
    }
    std::string appId;
    bool wantPinned = false;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        appId = extractOptStrProp(ctx, argv[0], "appid", "");
        if (appId.empty()) appId = extractOptStrProp(ctx, argv[0], "appId", "");
        JSValue pv = JS_GetPropertyStr(ctx, argv[0], "pinned");
        if (JS_IsBool(pv)) wantPinned = JS_ToBool(ctx, pv) > 0;
        JS_FreeValue(ctx, pv);
    } else if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { appId = cs; JS_FreeCString(ctx, cs); }
        if (argc >= 2) wantPinned = JS_ToBool(ctx, argv[1]) > 0;
    }
    std::string err;
    bool ok = false;
    if (g_hooks.setAppPinned && !appId.empty()) {
        ok = g_hooks.setAppPinned(appId, wantPinned, err);
    } else {
        err = appId.empty() ? "empty_appid" : "unsupported";
    }
    const bool nowPinned = (!appId.empty() && g_hooks.isAppPinned) ? g_hooks.isAppPinned(appId) : (ok ? wantPinned : false);
    const int32_t count = g_hooks.listPinnedApps ? static_cast<int32_t>(g_hooks.listPinnedApps().size()) : 0;
    const int32_t maxPinned = g_hooks.getMaxPinnedApps ? g_hooks.getMaxPinnedApps() : 4;
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, res, "appid", JS_NewString(ctx, appId.c_str()));
    JS_SetPropertyStr(ctx, res, "pinned", JS_NewBool(ctx, nowPinned));
    JS_SetPropertyStr(ctx, res, "count", JS_NewInt32(ctx, count));
    JS_SetPropertyStr(ctx, res, "maxPinned", JS_NewInt32(ctx, maxPinned));
    if (!err.empty()) {
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, err.c_str()));
    }
    return res;
}

JSValue js_pm_getAudioStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string &homeId = activeDeviceProfile().defaultHomeAppId;
    SessionAudioSnapshot st = g_hooks.queryAudioStatus ? g_hooks.queryAudioStatus() : SessionAudioSnapshot{};
    const auto ms = openfalcon::MediaSessionManager::instance().currentSession();
    if (!st.active && ms.active) {
        st.active = true;
        st.playing = ms.playing;
        st.paused = ms.paused;
        st.appId = ms.appId;
        st.positionMs = ms.estimatedPositionMs();
        st.rate = ms.rate;
    }
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "active", JS_NewBool(ctx, st.active));
    JS_SetPropertyStr(ctx, obj, "playing", JS_NewBool(ctx, st.playing));
    JS_SetPropertyStr(ctx, obj, "paused", JS_NewBool(ctx, st.paused));
    JS_SetPropertyStr(ctx, obj, "appid", JS_NewString(ctx, st.appId.c_str()));
    JS_SetPropertyStr(ctx, obj, "uuid", JS_NewString(ctx, st.uuid.c_str()));
    JS_SetPropertyStr(ctx, obj, "positionMs", JS_NewInt64(ctx, st.positionMs));
    JS_SetPropertyStr(ctx, obj, "rate", JS_NewFloat64(ctx, st.rate));
    std::string appName = ms.active ? ms.appName : std::string();
    std::string iconPath = ms.active ? ms.iconPath : std::string();
    if (appName.empty() && g_pkg && !st.appId.empty() && st.appId != homeId) {
        MiniAppInfo info;
        if (g_pkg->findApp(ctx, st.appId, info)) {
            appName = info.appName;
            if (iconPath.empty()) iconPath = info.iconPath;
        }
    }
    JS_SetPropertyStr(ctx, obj, "appName", JS_NewString(ctx, appName.c_str()));
    JS_SetPropertyStr(ctx, obj, "iconPath", JS_NewString(ctx, iconPath.c_str()));
    JS_SetPropertyStr(ctx, obj, "title", JS_NewString(ctx, ms.title.c_str()));
    JS_SetPropertyStr(ctx, obj, "artist", JS_NewString(ctx, ms.artist.c_str()));
    JS_SetPropertyStr(ctx, obj, "coverUri", JS_NewString(ctx, ms.coverUri.c_str()));
    JS_SetPropertyStr(ctx, obj, "actionUrl", JS_NewString(ctx, ms.actionUrl.c_str()));
    JS_SetPropertyStr(ctx, obj, "durationMs", JS_NewInt64(ctx, ms.durationMs));
    JS_SetPropertyStr(ctx, obj, "explicitSdk", JS_NewBool(ctx, ms.explicitSdk));
    JS_SetPropertyStr(ctx, obj, "capabilitiesMask", JS_NewUint32(ctx, ms.capabilitiesMask));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_pm_stopApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string appId;
    if (JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { appId = s; JS_FreeCString(ctx, s); }
    } else if (JS_IsObject(argv[0])) {
        appId = extractOptStrProp(ctx, argv[0], "appid", extractOptStrProp(ctx, argv[0], "appID", ""));
    }
    if (appId.empty()) return JS_FALSE;
    const std::string callerApp = JQuick::getAppid(ctx);
    if (!callerApp.empty() && callerApp != appId &&
        !checkCallerShellPermission(ctx, "shell.launcher|shell.sysui", "pm.stopApp")) {
        return JS_FALSE;
    }
    if (g_hooks.stopAudioForApp) g_hooks.stopAudioForApp(appId);
    bool ok = g_hooks.stopApp ? g_hooks.stopApp(appId) : false;
    return JS_NewBool(ctx, ok);
}

JSValue js_am_getTopApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string &homeId = activeDeviceProfile().defaultHomeAppId;
    std::string topId;
    if (g_hooks.listRunningApps) {
        auto running = g_hooks.listRunningApps();
        for (const auto &r : running) {
            if (r.foreground && r.appId != homeId) {
                topId = r.appId;
                break;
            }
        }
        if (topId.empty() && !running.empty()) topId = running.front().appId;
    }
    JSValue val = JS_NewString(ctx, topId.c_str());
    invokeSuccessIfPresent(ctx, argc, argv, val);
    return val;
}

JSValue js_am_moveToBack(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue fn = JS_GetPropertyStr(ctx, global, "__of_exit_app");
    if (JS_IsFunction(ctx, fn)) {
        JSValue r = JS_Call(ctx, fn, global, 0, nullptr);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, global);
    return JS_TRUE;
}

JSValue js_am_closeApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc >= 1) {
        return js_pm_stopApp(ctx, JS_UNDEFINED, argc, argv);
    }
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue fn = JS_GetPropertyStr(ctx, global, "__of_close_app");
    if (JS_IsFunction(ctx, fn)) {
        JSValue r = JS_Call(ctx, fn, global, 0, nullptr);
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, global);
    return JS_TRUE;
}

JSValue js_am_hasWindowFocus(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    return JS_NewBool(ctx, dom ? dom->isForeground() : true);
}

JSValue js_am_isAttachedToWindow(JSContext *, JSValueConst, int, JSValueConst *) {
    return JS_TRUE;
}

JSValue js_pm_getPackageInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string appId;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { appId = s; JS_FreeCString(ctx, s); }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        appId = extractOptStrProp(ctx, argv[0], "appid", extractOptStrProp(ctx, argv[0], "appID", ""));
    }
    if (appId.empty()) {
        appId = JQuick::getAppid(ctx);
    }
    if (activeDeviceProfile().quirks.useStockPackageBridge) {
        JQuick::PackageInfo pInfo;
        if (JQuick::PackageManager::instance()->getPackageInfo(appId, pInfo)) {
            JSValue item = serializeStockPkgToJs(ctx, pInfo);
            invokeSuccessIfPresent(ctx, argc, argv, item);
            return item;
        }
    }
    MiniAppInfo info;
    if (!g_pkg || appId.empty() || !g_pkg->findApp(ctx, appId, info)) {
        return JS_NULL;
    }
    JSValue item = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, item, "appid", JS_NewString(ctx, info.appid.c_str()));
    JS_SetPropertyStr(ctx, item, "appName", JS_NewString(ctx, info.appName.c_str()));
    JS_SetPropertyStr(ctx, item, "version", JS_NewString(ctx, info.version.c_str()));
    JS_SetPropertyStr(ctx, item, "icon", JS_NewString(ctx, info.iconPath.empty() ? "" : ("file://" + info.iconPath).c_str()));
    JS_SetPropertyStr(ctx, item, "path", JS_NewString(ctx, info.pkgDir.c_str()));
    JS_SetPropertyStr(ctx, item, "supportUninstall", JS_NewBool(ctx, info.supportUninstall));
    invokeSuccessIfPresent(ctx, argc, argv, item);
    return item;
}

JSValue js_pm_installPackage(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!g_pkg || argc < 1) return JS_NewInt32(ctx, -1);
    std::string rawPath;
    if (JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { rawPath = s; JS_FreeCString(ctx, s); }
    } else if (JS_IsObject(argv[0])) {
        rawPath = extractOptStrProp(ctx, argv[0], "path", extractOptStrProp(ctx, argv[0], "filePath", ""));
    }
    std::string path = resolveFsPath(ctx, rawPath, false);
    std::string outAppId, outErr;
    bool ok = !path.empty() && g_pkg->installAmr(ctx, path, outAppId, outErr);
    return JS_NewInt32(ctx, ok ? 0 : -1);
}

JSValue js_brightness_setAutoSleepTime(JSContext *, JSValueConst, int, JSValueConst *) {
    return JS_TRUE;
}

JSValue js_screen_setAutoOff(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
    bool on = (argc > 0) ? (JS_ToBool(ctx, argv[0]) > 0) : true;
    if (!on && g_pwr) {
        g_pwr->notifyUserActivity();
    }
#else
    (void)argc;
    (void)argv;
#endif
    return makeResolvedPromise(ctx, JS_TRUE);
}


JSValue js_updater_getUpdateInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, 0)); // ST_UP_TO_DATE
    JS_SetPropertyStr(ctx, obj, "hasUpdate", JS_FALSE);
    JS_SetPropertyStr(ctx, obj, "version", JS_NewString(ctx, "1.0.0"));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return makeResolvedPromise(ctx, obj);
}

JSValue js_updater_failAsync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue res = JS_NewInt32(ctx, 1);
    invokeSuccessIfPresent(ctx, argc, argv, res);
    return makeResolvedPromise(ctx, res);
}

JSModuleDef *loadPmModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getInstalledPackages", js_pm_list, 1},
        {"getPackagesByCategory", js_pm_getPackagesByCategory, 1},
        {"listPackages", js_pm_list, 1},
        {"getPackageInfo", js_pm_getPackageInfo, 1},
        {"installPackage", js_pm_installPackage, 1},
        {"removePackage", js_pm_uninstall, 1},
        {"getRunningApps", js_pm_getRunningApps, 1},
        {"listRunningApps", js_pm_getRunningApps, 1},
        {"isAppPinned", js_pm_isAppPinned, 1},
        {"getPinnedApps", js_pm_getPinnedApps, 1},
        {"listPinnedApps", js_pm_getPinnedApps, 1},
        {"getMaxPinnedApps", js_pm_getMaxPinnedApps, 0},
        {"setAppPinned", js_pm_setAppPinned, 2},
        {"getAudioStatus", js_pm_getAudioStatus, 1},
        {"startApp", js_am_startApp, 2},
        {"launch", js_am_startApp, 2},
        {"stopApp", js_pm_stopApp, 1},
        {"killApp", js_pm_stopApp, 1},
        {"uninstall", js_pm_uninstall, 1},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"subscribe", js_global_on, 2},
        {"unsubscribe", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "PM");
}

JSModuleDef *loadAmModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"startApp", js_am_startApp, 2},
        {"launch", js_am_startApp, 2},
        {"stopApp", js_pm_stopApp, 1},
        {"killApp", js_pm_stopApp, 1},
        {"getRunningApps", js_pm_getRunningApps, 1},
        {"getTopApp", js_am_getTopApp, 1},
        {"moveToBack", js_am_moveToBack, 0},
        {"hide", js_am_moveToBack, 0},
        {"closeApp", js_am_closeApp, 1},
        {"hasWindowFocus", js_am_hasWindowFocus, 0},
        {"isAttachedToWindow", js_am_isAttachedToWindow, 0},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"subscribe", js_global_on, 2},
        {"unsubscribe", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "AM");
}




#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
JSModuleDef *loadBrightnessModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getBrightness", js_global_getBrightness, 0},
        {"setBrightness", js_global_setBrightness, 1},
        {"setAutoSleepTime", js_brightness_setAutoSleepTime, 1},
        {"setAutoOff", js_screen_setAutoOff, 1},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Brightness");
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

JSModuleDef *loadUpdaterModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"isReady", js_stub_true, 0},
        {"getUpdateInfo", js_updater_getUpdateInfo, 1},
        {"startDownload", js_updater_failAsync, 1},
        {"installUpdate", js_updater_failAsync, 1},
        {"markCacheExpired", js_updater_failAsync, 1},
        {"clearCache", js_noop_stub, 0},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"subscribe", js_global_on, 2},
        {"unsubscribe", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Updater");
}


} // namespace jsapi_internal
} // namespace openfalcon

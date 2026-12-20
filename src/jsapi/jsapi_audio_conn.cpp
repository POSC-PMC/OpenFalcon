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

#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
// ======================= "volume" & "soundPlayer" modules =======================

JSValue js_volume_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int pct = openfalcon::DeviceHalHub::instance().getVolumePercent();
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "volume", JS_NewInt32(ctx, pct));
    JS_SetPropertyStr(ctx, obj, "value", JS_NewInt32(ctx, pct));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_volume_set(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int32_t pct = openfalcon::DeviceHalHub::instance().getVolumePercent();
    if (argc > 0) {
        if (JS_IsNumber(argv[0])) {
            double d = static_cast<double>(pct);
            JS_ToFloat64(ctx, &d, argv[0]);
            pct = static_cast<int32_t>(std::lround(d));
        } else if (JS_IsObject(argv[0])) {
            for (const char *k : {"volume", "value", "level"}) {
                JSValue v = JS_GetPropertyStr(ctx, argv[0], k);
                if (JS_IsNumber(v)) {
                    double d = static_cast<double>(pct);
                    JS_ToFloat64(ctx, &d, v);
                    pct = static_cast<int32_t>(std::lround(d));
                    JS_FreeValue(ctx, v);
                    break;
                }
                JS_FreeValue(ctx, v);
            }
        }
    }
    pct = std::clamp<int32_t>(pct, 0, 100);
    (void)openfalcon::DeviceHalHub::instance().setVolumePercent(pct);
    pct = openfalcon::DeviceHalHub::instance().getVolumePercent();

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "volume", JS_NewInt32(ctx, pct));
    JS_SetPropertyStr(ctx, obj, "value", JS_NewInt32(ctx, pct));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    JS_FreeValue(ctx, obj);
    return JS_NewInt32(ctx, pct);
}

void emitSoundEventToMap(JSContext *ctx, const char *mapProp, const char *evName,
                         const std::string &uuid, JSValueConst evObj) {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, mapProp);
    if (JS_IsObject(map)) {
        JSValue arr = JS_GetPropertyStr(ctx, map, evName);
        if (JS_IsArray(ctx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                if (JS_IsFunction(ctx, fn)) {
                    JSValue cbArgs[2] = {
                        JS_NewString(ctx, uuid.c_str()),
                        JS_DupValue(ctx, evObj)
                    };
                    JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 2, cbArgs);
                    JS_FreeValue(ctx, r);
                    JS_FreeValue(ctx, cbArgs[0]);
                    JS_FreeValue(ctx, cbArgs[1]);
                }
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
}

JSValue js_sound_playFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string rawSrc;
    int64_t startMs = 0;
    double rate = 1.0;
    double vol = AudioPlayerEngine::instance().volume();
    bool loop = false;
    bool hasOptsObject = false;
    std::vector<std::pair<std::string, std::string>> headers;

    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            rawSrc = s;
            JS_FreeCString(ctx, s);
        }
        if (argc >= 2 && JS_IsNumber(argv[1])) {
            double d = 0.0;
            if (JS_ToFloat64(ctx, &d, argv[1]) == 0 && d > 0.0) {
                startMs = static_cast<int64_t>(std::llround(d));
            }
        }
        if (argc >= 3 && JS_IsNumber(argv[2])) {
            double r = 1.0;
            if (JS_ToFloat64(ctx, &r, argv[2]) == 0 && r > 0.05) {
                rate = r;
            }
        }
        // Note: argv[3] / argv[4] in SoundPlayer.playFile(path, posMs, rate, interrupt, autoPlay)
        // are NOT loop flags; loop defaults to false unless explicitly specified via options object.
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        hasOptsObject = true;
        for (const char *k : {"src", "url", "path", "filePath", "file"}) {
            JSValue sv = JS_GetPropertyStr(ctx, argv[0], k);
            if (JS_IsString(sv)) {
                const char *s = JS_ToCString(ctx, sv);
                if (s) {
                    rawSrc = s;
                    JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, sv);
                if (!rawSrc.empty()) break;
            } else {
                JS_FreeValue(ctx, sv);
            }
        }
        for (const char *k : {"startPosition", "position", "startMs", "offset"}) {
            JSValue pv = JS_GetPropertyStr(ctx, argv[0], k);
            if (JS_IsNumber(pv)) {
                double d = 0.0;
                if (JS_ToFloat64(ctx, &d, pv) == 0 && d > 0.0) {
                    startMs = static_cast<int64_t>(std::llround(d));
                }
                JS_FreeValue(ctx, pv);
                break;
            }
            JS_FreeValue(ctx, pv);
        }
        for (const char *k : {"rate", "playbackRate", "speed"}) {
            JSValue rv = JS_GetPropertyStr(ctx, argv[0], k);
            if (JS_IsNumber(rv)) {
                double r = 1.0;
                if (JS_ToFloat64(ctx, &r, rv) == 0 && r > 0.05) {
                    rate = r;
                }
                JS_FreeValue(ctx, rv);
                break;
            }
            JS_FreeValue(ctx, rv);
        }
        JSValue vv = JS_GetPropertyStr(ctx, argv[0], "volume");
        if (JS_IsNumber(vv)) {
            double v = 1.0;
            if (JS_ToFloat64(ctx, &v, vv) == 0 && v >= 0.0) {
                vol = (v > 1.0) ? (v / 100.0) : v;
            }
        }
        JS_FreeValue(ctx, vv);

        JSValue lv = JS_GetPropertyStr(ctx, argv[0], "loop");
        if (JS_IsBool(lv)) loop = JS_ToBool(ctx, lv) > 0;
        JS_FreeValue(ctx, lv);

        JSValue hv = JS_GetPropertyStr(ctx, argv[0], "headers");
        if (JS_IsObject(hv)) {
            JSPropertyEnum *props = nullptr;
            uint32_t propLen = 0;
            if (JS_GetOwnPropertyNames(ctx, &props, &propLen, hv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0 && props) {
                for (uint32_t pi = 0; pi < propLen; ++pi) {
                    const char *pk = JS_AtomToCString(ctx, props[pi].atom);
                    if (pk) {
                        JSValue pv = JS_GetProperty(ctx, hv, props[pi].atom);
                        const char *pvs = JS_ToCString(ctx, pv);
                        if (pvs && pvs[0]) headers.emplace_back(pk, pvs);
                        if (pvs) JS_FreeCString(ctx, pvs);
                        JS_FreeValue(ctx, pv);
                        JS_FreeCString(ctx, pk);
                    }
                    JS_FreeAtom(ctx, props[pi].atom);
                }
                js_free(ctx, props);
            }
        }
        JS_FreeValue(ctx, hv);
    }

    std::string resolvedSrc = resolveAppLocalPath(ctx, rawSrc);
    std::string appId = JQuick::getAppid(ctx);
    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));

    std::string uuid, err;
    bool ok = AudioPlayerEngine::instance().play(
        appId, resolvedSrc, startMs, rate, vol, loop, uuid, err,
        [looper, ctx](const std::string &ev, const std::string &streamUuid,
                      const std::string &, int64_t posMs, const std::string &errMsg) {
            if (!looper.get()) return;
            class SoundEventTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                std::string mEvent;
                std::string mUuid;
                int64_t mPosMs;
                std::string mErr;
                SoundEventTask(JSContext *c, std::string e, std::string u, int64_t p, std::string er)
                    : mCtx(c), mEvent(std::move(e)), mUuid(std::move(u)), mPosMs(p), mErr(std::move(er)) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom) return;

                    JSValue evObj = JS_NewObject(mCtx);
                    JS_SetPropertyStr(mCtx, evObj, "uuid", JS_NewString(mCtx, mUuid.c_str()));
                    JS_SetPropertyStr(mCtx, evObj, "id", JS_NewString(mCtx, mUuid.c_str()));
                    if (mEvent == "metadata") {
                        JS_SetPropertyStr(mCtx, evObj, "durationMs", JS_NewInt64(mCtx, mPosMs));
                        JS_SetPropertyStr(mCtx, evObj, "duration", JS_NewInt64(mCtx, mPosMs));
                        JS_SetPropertyStr(mCtx, evObj, "position", JS_NewInt64(mCtx, 0));
                        for (const char *n : {"loadedmetadata", "info", "durationChanged", "metadata"}) {
                            emitSoundEventToMap(mCtx, "__of_sound_evmap", n, mUuid, evObj);
                        }
                    } else if (mEvent == "timeupdate") {
                        auto st = AudioPlayerEngine::instance().status();
                        JS_SetPropertyStr(mCtx, evObj, "position", JS_NewInt64(mCtx, mPosMs));
                        JS_SetPropertyStr(mCtx, evObj, "positionMs", JS_NewInt64(mCtx, mPosMs));
                        JS_SetPropertyStr(mCtx, evObj, "durationMs", JS_NewInt64(mCtx, st.durationMs));
                        JS_SetPropertyStr(mCtx, evObj, "duration", JS_NewInt64(mCtx, st.durationMs));
                        for (const char *n : {"timeupdate", "positionChanged"}) {
                            emitSoundEventToMap(mCtx, "__of_sound_evmap", n, mUuid, evObj);
                        }
                    } else if (mEvent == "finish") {
                        JS_SetPropertyStr(mCtx, evObj, "position", JS_NewInt64(mCtx, mPosMs));
                        JS_SetPropertyStr(mCtx, evObj, "state", JS_NewString(mCtx, "stopped"));
                        for (const char *n : {"playFinished", "finish", "ended", "complete", "stateChanged"}) {
                            emitSoundEventToMap(mCtx, "__of_sound_evmap", n, mUuid, evObj);
                        }
                        emitSoundEventToMap(mCtx, "__of_global_evmap", "playFinished", mUuid, evObj);
                    } else if (mEvent == "error") {
                        JS_SetPropertyStr(mCtx, evObj, "position", JS_NewInt64(mCtx, mPosMs));
                        JS_SetPropertyStr(mCtx, evObj, "state", JS_NewString(mCtx, "error"));
                        JS_SetPropertyStr(mCtx, evObj, "error", JS_NewString(mCtx, mErr.c_str()));
                        JS_SetPropertyStr(mCtx, evObj, "message", JS_NewString(mCtx, mErr.c_str()));
                        for (const char *n : {"playError", "error", "stateChanged"}) {
                            emitSoundEventToMap(mCtx, "__of_sound_evmap", n, mUuid, evObj);
                        }
                        emitSoundEventToMap(mCtx, "__of_global_evmap", "playError", mUuid, evObj);
                    }
                    JS_FreeValue(mCtx, evObj);

                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                    dom->markWindowDirty();
                }
            };
            looper->enqueueAt(new SoundEventTask(ctx, ev, streamUuid, posMs, errMsg),
                              jquick_get_current_time(), 0);
        }, headers);

    if (!ok) {
        std::string msg = err.empty() ? "audio playback failed" : err;
        if (hasOptsObject) {
            JSValue errObj = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, msg.c_str()));
            JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, msg.c_str()));
            bool handled = false;
            JSValue failFn = JS_GetPropertyStr(ctx, argv[0], "fail");
            if (JS_IsFunction(ctx, failFn)) {
                handled = true;
                JSValue r = JS_Call(ctx, failFn, argv[0], 1, &errObj);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, failFn);
            JSValue compFn = JS_GetPropertyStr(ctx, argv[0], "complete");
            if (JS_IsFunction(ctx, compFn)) {
                JSValue r = JS_Call(ctx, compFn, argv[0], 1, &errObj);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, compFn);
            JS_FreeValue(ctx, errObj);
            if (handled) return JS_NewString(ctx, "");
        }
        return JS_ThrowInternalError(ctx, "%s", msg.c_str());
    }

    JSValue uuidVal = JS_NewString(ctx, uuid.c_str());
    if (hasOptsObject) {
        invokeSuccessIfPresent(ctx, argc, argv, uuidVal);
    }
    return uuidVal;
}

std::string extractOptionalUuidArg(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        std::string u = s ? s : "";
        if (s) JS_FreeCString(ctx, s);
        return u;
    }
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue uv = JS_GetPropertyStr(ctx, argv[0], "uuid");
        std::string u;
        if (JS_IsString(uv)) {
            const char *s = JS_ToCString(ctx, uv);
            if (s) { u = s; JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, uv);
        return u;
    }
    return {};
}

JSValue js_sound_pause(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid = extractOptionalUuidArg(ctx, argc, argv);
    if (uuid.empty()) {
        std::string callerApp = JQuick::getAppid(ctx);
        auto st = AudioPlayerEngine::instance().status();
        if (!st.active) return JS_FALSE;
        if (!callerApp.empty() && st.appId != callerApp &&
            !hasCallerShellPermissionSilent(ctx, "shell.launcher|shell.sysui")) {
            return JS_FALSE;
        }
    }
    bool ok = AudioPlayerEngine::instance().pause(uuid);
    return JS_NewBool(ctx, ok);
}

JSValue js_sound_resume(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid = extractOptionalUuidArg(ctx, argc, argv);
    if (uuid.empty()) {
        std::string callerApp = JQuick::getAppid(ctx);
        auto st = AudioPlayerEngine::instance().status();
        if (!st.active) return JS_FALSE;
        if (!callerApp.empty() && st.appId != callerApp &&
            !hasCallerShellPermissionSilent(ctx, "shell.launcher|shell.sysui")) {
            return JS_FALSE;
        }
    }
    bool ok = AudioPlayerEngine::instance().resume(uuid);
    return JS_NewBool(ctx, ok);
}

JSValue js_sound_stop(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid = extractOptionalUuidArg(ctx, argc, argv);
    if (!uuid.empty()) {
        return JS_NewBool(ctx, AudioPlayerEngine::instance().stop(uuid));
    }
    std::string callerApp = JQuick::getAppid(ctx);
    if (callerApp.empty() || hasCallerShellPermissionSilent(ctx, "shell.launcher|shell.sysui")) {
        return JS_NewBool(ctx, AudioPlayerEngine::instance().stop(""));
    }
    AudioPlayerEngine::instance().stopForApp(callerApp);
    return JS_TRUE;
}

JSValue js_sound_seek(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid;
    int64_t posMs = 0;
    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsNumber(argv[1])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { uuid = s; JS_FreeCString(ctx, s); }
        double d = 0.0;
        JS_ToFloat64(ctx, &d, argv[1]);
        posMs = std::max<int64_t>(0, static_cast<int64_t>(std::llround(d)));
    } else if (argc >= 1 && JS_IsNumber(argv[0])) {
        double d = 0.0;
        JS_ToFloat64(ctx, &d, argv[0]);
        posMs = std::max<int64_t>(0, static_cast<int64_t>(std::llround(d)));
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        uuid = extractOptionalUuidArg(ctx, argc, argv);
        for (const char *k : {"position", "time", "offset", "positionMs"}) {
            JSValue pv = JS_GetPropertyStr(ctx, argv[0], k);
            if (JS_IsNumber(pv)) {
                double d = 0.0;
                JS_ToFloat64(ctx, &d, pv);
                posMs = std::max<int64_t>(0, static_cast<int64_t>(std::llround(d)));
                JS_FreeValue(ctx, pv);
                break;
            }
            JS_FreeValue(ctx, pv);
        }
    }
    return JS_NewBool(ctx, AudioPlayerEngine::instance().seek(posMs, uuid));
}

JSValue js_sound_setRate(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid;
    double rate = 1.0;
    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsNumber(argv[1])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { uuid = s; JS_FreeCString(ctx, s); }
        JS_ToFloat64(ctx, &rate, argv[1]);
    } else if (argc >= 1 && JS_IsNumber(argv[0])) {
        JS_ToFloat64(ctx, &rate, argv[0]);
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        uuid = extractOptionalUuidArg(ctx, argc, argv);
        for (const char *k : {"rate", "playbackRate", "speed"}) {
            JSValue rv = JS_GetPropertyStr(ctx, argv[0], k);
            if (JS_IsNumber(rv)) {
                JS_ToFloat64(ctx, &rate, rv);
                JS_FreeValue(ctx, rv);
                break;
            }
            JS_FreeValue(ctx, rv);
        }
    }
    return JS_NewBool(ctx, AudioPlayerEngine::instance().setRate(rate, uuid));
}

JSValue js_sound_setVolume(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    double vol = 1.0;
    if (argc >= 1 && JS_IsNumber(argv[0])) {
        JS_ToFloat64(ctx, &vol, argv[0]);
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue vv = JS_GetPropertyStr(ctx, argv[0], "volume");
        if (JS_IsNumber(vv)) JS_ToFloat64(ctx, &vol, vv);
        JS_FreeValue(ctx, vv);
    }
    if (vol > 1.0) vol /= 100.0;
    AudioPlayerEngine::instance().setVolume(vol);
    return JS_TRUE;
}

JSValue js_sound_getVolume(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewFloat64(ctx, AudioPlayerEngine::instance().volume());
}

JSValue js_sound_isPlaying(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    auto st = AudioPlayerEngine::instance().status();
    return JS_NewBool(ctx, st.playing);
}

JSValue js_sound_getPosition(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    auto st = AudioPlayerEngine::instance().status();
    return JS_NewInt64(ctx, st.positionMs);
}

JSValue js_sound_getDuration(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    auto st = AudioPlayerEngine::instance().status();
    return JS_NewInt64(ctx, st.durationMs);
}

JSValue js_sound_setLoop(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid;
    bool loop = false;
    if (argc >= 2 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { uuid = s; JS_FreeCString(ctx, s); }
        loop = JS_ToBool(ctx, argv[1]) > 0;
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        uuid = extractOptionalUuidArg(ctx, argc, argv);
        JSValue lv = JS_GetPropertyStr(ctx, argv[0], "loop");
        if (!JS_IsUndefined(lv)) loop = JS_ToBool(ctx, lv) > 0;
        JS_FreeValue(ctx, lv);
    } else if (argc >= 1) {
        loop = JS_ToBool(ctx, argv[0]) > 0;
    }
    return JS_NewBool(ctx, AudioPlayerEngine::instance().setLoop(loop, uuid));
}

JSValue js_sound_getStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    auto st = AudioPlayerEngine::instance().status();
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "active", JS_NewBool(ctx, st.active));
    JS_SetPropertyStr(ctx, obj, "playing", JS_NewBool(ctx, st.playing));
    JS_SetPropertyStr(ctx, obj, "paused", JS_NewBool(ctx, st.paused));
    JS_SetPropertyStr(ctx, obj, "loop", JS_NewBool(ctx, st.loop));
    JS_SetPropertyStr(ctx, obj, "uuid", JS_NewString(ctx, st.uuid.c_str()));
    JS_SetPropertyStr(ctx, obj, "appid", JS_NewString(ctx, st.appId.c_str()));
    JS_SetPropertyStr(ctx, obj, "source", JS_NewString(ctx, st.source.c_str()));
    JS_SetPropertyStr(ctx, obj, "positionMs", JS_NewInt64(ctx, st.positionMs));
    JS_SetPropertyStr(ctx, obj, "position", JS_NewInt64(ctx, st.positionMs));
    JS_SetPropertyStr(ctx, obj, "durationMs", JS_NewInt64(ctx, st.durationMs));
    JS_SetPropertyStr(ctx, obj, "duration", JS_NewInt64(ctx, st.durationMs));
    JS_SetPropertyStr(ctx, obj, "rate", JS_NewFloat64(ctx, st.rate));
    JS_SetPropertyStr(ctx, obj, "volume", JS_NewFloat64(ctx, st.volume));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_sound_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    registerAidEventListener(ctx, "__of_sound_evmap", argc, argv);
    return JS_UNDEFINED;
}

JSValue js_sound_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    unregisterAidEventListener(ctx, "__of_sound_evmap", argc, argv);
    return JS_UNDEFINED;
}

// ======================= "wifi", "bluetooth" & "headSetInfo" modules =======================
JSValue buildWifiScanJsArray(JSContext *ctx, const std::vector<HalWifiScanEntry> &entries) {
    JSValue arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < entries.size(); ++i) {
        const auto &e = entries[i];
        JSValue item = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, item, "ssid", JS_NewString(ctx, e.ssid.c_str()));
        JS_SetPropertyStr(ctx, item, "bssid", JS_NewString(ctx, e.bssid.c_str()));
        JS_SetPropertyStr(ctx, item, "rssi", JS_NewInt32(ctx, e.rssi));
        JS_SetPropertyStr(ctx, item, "freq", JS_NewInt32(ctx, e.freq));
        JS_SetPropertyStr(ctx, item, "flags", JS_NewString(ctx, e.flags.c_str()));
        JS_SetPropertyStr(ctx, item, "security", JS_NewString(ctx, e.security.c_str()));
        JS_SetPropertyStr(ctx, item, "secure", JS_NewBool(ctx, e.secure));
        JS_SetPropertyUint32(ctx, arr, i, item);
    }
    return arr;
}

JSValue js_wifi_status(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const HalWifiSummary sum = DeviceHalHub::instance().getWifiSummary(false);
    const char *state = sum.connected ? "COMPLETED" : (sum.enabled ? "DISCONNECTED" : "INTERFACE_DISABLED");
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "enabled", JS_NewBool(ctx, sum.enabled));
    JS_SetPropertyStr(ctx, obj, "connected", JS_NewBool(ctx, sum.connected));
    JS_SetPropertyStr(ctx, obj, "state", JS_NewString(ctx, state));
    JS_SetPropertyStr(ctx, obj, "ssid", JS_NewString(ctx, sum.ssid.c_str()));
    JS_SetPropertyStr(ctx, obj, "ip", JS_NewString(ctx, sum.ip.c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_wifi_scan(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    bool hasAsyncCb = false;
    if (argc > 0 && JS_IsObject(argv[0])) {
        JSValue suc = JS_GetPropertyStr(ctx, argv[0], "success");
        JSValue comp = JS_GetPropertyStr(ctx, argv[0], "complete");
        hasAsyncCb = JS_IsFunction(ctx, suc) || JS_IsFunction(ctx, comp);
        JS_FreeValue(ctx, suc);
        JS_FreeValue(ctx, comp);
    } else if (argc > 0 && JS_IsFunction(ctx, argv[0])) {
        hasAsyncCb = true;
    }

    JSRuntime *rt = JS_GetRuntime(ctx);
    JQuick::sp<JQuick::Looper> looper = JQuick::getJSLooper(rt);
    if (hasAsyncCb && looper.get()) {
        uint64_t reqId = static_cast<uint64_t>(nextWifiScanSeq());
        std::string key = std::to_string(reqId);

        JSValue global = JS_GetGlobalObject(ctx);
        JSValue map = JS_GetPropertyStr(ctx, global, "__of_wifi_scan_cbs");
        if (!JS_IsObject(map)) {
            JS_FreeValue(ctx, map);
            map = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, global, "__of_wifi_scan_cbs", JS_DupValue(ctx, map));
        }
        JS_SetPropertyStr(ctx, map, key.c_str(), JS_DupValue(ctx, argv[0]));
        JS_FreeValue(ctx, map);
        JS_FreeValue(ctx, global);

        DeviceHalHub::instance().requestWifiScanAsync(
            [looper, rt, ctx, key](std::vector<HalWifiScanEntry> results) {
                class WifiScanDoneTask : public JQuick::Task {
                public:
                    JSRuntime *mRt;
                    JSContext *mCtx;
                    std::string mKey;
                    std::vector<HalWifiScanEntry> mEntries;
                    WifiScanDoneTask(JSRuntime *r, JSContext *c, std::string k,
                                     std::vector<HalWifiScanEntry> &&ents)
                        : mRt(r), mCtx(c), mKey(std::move(k)), mEntries(std::move(ents)) {}
                    void run() override {
                        if (!QJS_IsLiveRuntime(mRt)) return;
                        DomBridge *dom = DomBridge::fromContext(mCtx);
                        if (!dom) return;

                        JSValue global = JS_GetGlobalObject(mCtx);
                        JSValue map = JS_GetPropertyStr(mCtx, global, "__of_wifi_scan_cbs");
                        if (JS_IsObject(map)) {
                            JSValue cbTarget = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                            JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                            JS_DeleteProperty(mCtx, map, prop, 0);
                            JS_FreeAtom(mCtx, prop);

                            if (!JS_IsUndefined(cbTarget)) {
                                JSValue arr = buildWifiScanJsArray(mCtx, mEntries);
                                JSValueConst arg = cbTarget;
                                invokeSuccessIfPresent(mCtx, 1, &arg, arr);
                                JS_FreeValue(mCtx, arr);
                            }
                            JS_FreeValue(mCtx, cbTarget);
                        }
                        JS_FreeValue(mCtx, map);
                        JS_FreeValue(mCtx, global);

                        JSContext *c1 = nullptr;
                        while (JS_ExecutePendingJob(mRt, &c1) > 0) {}
                        dom->markWindowDirty();
                    }
                };
                looper->enqueueAt(new WifiScanDoneTask(rt, ctx, key, std::move(results)),
                                  jquick_get_current_time(), 0);
            });
        return JS_TRUE;
    }

    // Non-blocking synchronous path: schedule background scan and return latest cached results immediately.
    DeviceHalHub::instance().requestWifiScanAsync({});
    auto entries = DeviceHalHub::instance().getCachedWifiScanResults(/*allowQuickSocketRead=*/true);
    JSValue arr = buildWifiScanJsArray(ctx, entries);
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_wifi_connect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    HalWifiConnectParams params;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { params.ssid = s; JS_FreeCString(ctx, s); }
        if (argc >= 2 && JS_IsString(argv[1])) {
            const char *p = JS_ToCString(ctx, argv[1]);
            if (p) { params.password = p; JS_FreeCString(ctx, p); }
        }
        if (argc >= 3 && JS_IsString(argv[2])) {
            const char *sec = JS_ToCString(ctx, argv[2]);
            if (sec) { params.security = sec; JS_FreeCString(ctx, sec); }
        }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        params.ssid = extractOptStrProp(ctx, argv[0], "ssid", "");
        params.password = extractOptStrProp(ctx, argv[0], "password", "");
        params.security = extractOptStrProp(ctx, argv[0], "security", "");
        params.identity = extractOptStrProp(ctx, argv[0], "identity", "");
    }
    if (params.ssid.empty()) return JS_FALSE;
    bool ok = DeviceHalHub::instance().connectWifi(params);
    invokeSuccessIfPresent(ctx, argc, argv, JS_NewBool(ctx, ok));
    return JS_NewBool(ctx, ok);
}

JSValue js_wifi_disconnect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    bool ok = DeviceHalHub::instance().disconnectWifi();
    invokeSuccessIfPresent(ctx, argc, argv, JS_NewBool(ctx, ok));
    return JS_NewBool(ctx, ok);
}

JSValue js_bt_getStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const HalBluetoothSummary bt = DeviceHalHub::instance().getBluetoothSummary(false);
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "supported", JS_NewBool(ctx, bt.supported));
    JS_SetPropertyStr(ctx, obj, "enabled", JS_NewBool(ctx, bt.enabled));
    JS_SetPropertyStr(ctx, obj, "connected", JS_NewBool(ctx, bt.connected));
    JS_SetPropertyStr(ctx, obj, "state", JS_NewInt32(ctx, bt.connected ? 2 : (bt.enabled ? 1 : 0)));
    JS_SetPropertyStr(ctx, obj, "deviceName", JS_NewString(ctx, bt.deviceName.c_str()));
    JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, bt.deviceName.c_str()));
    JS_SetPropertyStr(ctx, obj, "deviceMac", JS_NewString(ctx, bt.deviceMac.c_str()));
    JS_SetPropertyStr(ctx, obj, "address", JS_NewString(ctx, bt.deviceMac.c_str()));
    JS_SetPropertyStr(ctx, obj, "mac", JS_NewString(ctx, bt.deviceMac.c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_bt_isEnabled(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewBool(ctx, DeviceHalHub::instance().getBluetoothSummary(false).enabled);
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_bt_isConnected(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewBool(ctx, DeviceHalHub::instance().getBluetoothSummary(false).connected);
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_bt_getConnectedDevices(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const HalBluetoothSummary bt = DeviceHalHub::instance().getBluetoothSummary(false);
    JSValue arr = JS_NewArray(ctx);
    if (bt.connected) {
        JSValue dev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, dev, "name", JS_NewString(ctx, bt.deviceName.c_str()));
        JS_SetPropertyStr(ctx, dev, "deviceName", JS_NewString(ctx, bt.deviceName.c_str()));
        JS_SetPropertyStr(ctx, dev, "address", JS_NewString(ctx, bt.deviceMac.c_str()));
        JS_SetPropertyStr(ctx, dev, "mac", JS_NewString(ctx, bt.deviceMac.c_str()));
        JS_SetPropertyStr(ctx, dev, "connected", JS_TRUE);
        JS_SetPropertyUint32(ctx, arr, 0, dev);
    }
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_bt_setEnable(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "bluetooth.setEnable")) {
        return JS_FALSE;
    }
    bool en = true;
    if (argc >= 1) en = (JS_ToBool(ctx, argv[0]) > 0);
    bool ok = DeviceHalHub::instance().setBluetoothEnabled(en);
    JSValue v = JS_NewBool(ctx, ok);
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_bt_enable(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "bluetooth.enable")) {
        return JS_FALSE;
    }
    JSValue v = JS_NewBool(ctx, DeviceHalHub::instance().setBluetoothEnabled(true));
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_bt_disable(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "bluetooth.disable")) {
        return JS_FALSE;
    }
    JSValue v = JS_NewBool(ctx, DeviceHalHub::instance().setBluetoothEnabled(false));
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_bt_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    registerAidEventListener(ctx, "__of_bt_evmap", argc, argv);
    return JS_UNDEFINED;
}

JSValue js_bt_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    unregisterAidEventListener(ctx, "__of_bt_evmap", argc, argv);
    return JS_UNDEFINED;
}

int stockHeadsetTypeFromAudioKind(AudioOutputKind kind) {
    switch (kind) {
        case AudioOutputKind::UsbDigitalHeadset: return 2;
        case AudioOutputKind::AnalogHeadset:     return 3;
        case AudioOutputKind::BluetoothA2dp:     return 4;
        case AudioOutputKind::Speaker:
        default:                                 return 0;
    }
}

JSValue js_headset_getStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const AudioRouteState rt = DeviceHalHub::instance().currentAudioRoute();
    const bool connected = (rt.kind != AudioOutputKind::Speaker);
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "connected", JS_NewBool(ctx, connected));
    JS_SetPropertyStr(ctx, obj, "type", JS_NewInt32(ctx, stockHeadsetTypeFromAudioKind(rt.kind)));
    JS_SetPropertyStr(ctx, obj, "kind", JS_NewString(ctx, audioOutputKindToString(rt.kind)));
    JS_SetPropertyStr(ctx, obj, "deviceName", JS_NewString(ctx, rt.deviceName.c_str()));
    JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, rt.deviceName.c_str()));
    JS_SetPropertyStr(ctx, obj, "btMac", JS_NewString(ctx, rt.btMac.c_str()));
    JS_SetPropertyStr(ctx, obj, "address", JS_NewString(ctx, rt.btMac.c_str()));
    JS_SetPropertyStr(ctx, obj, "manualSpeakerOverride", JS_NewBool(ctx, rt.manualSpeakerOverride));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_headset_isConnected(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const AudioRouteState rt = DeviceHalHub::instance().currentAudioRoute();
    JSValue v = JS_NewBool(ctx, rt.kind != AudioOutputKind::Speaker);
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_headset_selectSpeaker(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "headSetInfo.selectSpeaker")) {
        return JS_FALSE;
    }
    bool force = true;
    if (argc >= 1) force = (JS_ToBool(ctx, argv[0]) > 0);
    JSValue v = JS_NewBool(ctx, DeviceHalHub::instance().setManualSpeakerOverride(force));
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_headset_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    registerAidEventListener(ctx, "__of_headset_evmap", argc, argv);
    return JS_UNDEFINED;
}

JSValue js_headset_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    unregisterAidEventListener(ctx, "__of_headset_evmap", argc, argv);
    return JS_UNDEFINED;
}

JSModuleDef *loadVolumeModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getVolume", js_volume_get, 1},
        {"setVolume", js_volume_set, 1},
        {"on", js_noop_stub, 2},
        {"off", js_noop_stub, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Volume");
}

JSModuleDef *loadSoundModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"playFile", js_sound_playFile, 5},
        {"play", js_sound_playFile, 3},
        {"playUrl", js_sound_playFile, 3},
        {"start", js_sound_playFile, 3},
        {"pause", js_sound_pause, 1},
        {"resume", js_sound_resume, 1},
        {"stop", js_sound_stop, 1},
        {"seek", js_sound_seek, 2},
        {"seekTo", js_sound_seek, 2},
        {"setRate", js_sound_setRate, 2},
        {"setPlaybackRate", js_sound_setRate, 2},
        {"setSpeed", js_sound_setRate, 2},
        {"setVolume", js_sound_setVolume, 1},
        {"getVolume", js_sound_getVolume, 0},
        {"isPlaying", js_sound_isPlaying, 0},
        {"getPosition", js_sound_getPosition, 0},
        {"getCurrentTime", js_sound_getPosition, 0},
        {"getDuration", js_sound_getDuration, 0},
        {"setLoop", js_sound_setLoop, 2},
        {"getStatus", js_sound_getStatus, 1},
        {"getState", js_sound_getStatus, 1},
        {"on", js_sound_on, 2},
        {"off", js_sound_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "SoundPlayer");
}

JSModuleDef *loadWifiModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getStatus", js_wifi_status, 1},
        {"getWifiInfo", js_wifi_status, 1},
        {"scan", js_wifi_scan, 1},
        {"getScanResults", js_wifi_scan, 1},
        {"connect", js_wifi_connect, 3},
        {"disconnect", js_wifi_disconnect, 1},
        {"on", js_noop_stub, 2},
        {"off", js_noop_stub, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Wifi");
}

JSModuleDef *loadBluetoothModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getStatus", js_bt_getStatus, 1},
        {"getBluetoothStatus", js_bt_getStatus, 1},
        {"isEnabled", js_bt_isEnabled, 0},
        {"getEnable", js_bt_isEnabled, 0},
        {"isConnected", js_bt_isConnected, 0},
        {"getConnectedDevices", js_bt_getConnectedDevices, 0},
        {"getPairedDevices", js_bt_getConnectedDevices, 0},
        {"enable", js_bt_enable, 0},
        {"disable", js_bt_disable, 0},
        {"setEnable", js_bt_setEnable, 1},
        {"on", js_bt_on, 2},
        {"off", js_bt_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Bluetooth");
}

JSModuleDef *loadHeadSetInfoModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getStatus", js_headset_getStatus, 1},
        {"getHeadSetStatus", js_headset_getStatus, 1},
        {"isConnected", js_headset_isConnected, 0},
        {"selectSpeaker", js_headset_selectSpeaker, 1},
        {"on", js_headset_on, 2},
        {"off", js_headset_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "HeadSetInfo");
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

} // namespace jsapi_internal
} // namespace openfalcon

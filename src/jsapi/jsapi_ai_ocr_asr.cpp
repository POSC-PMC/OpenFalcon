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
// ======================= "ocr" / "scan" / "asr" / "voice" / "ai" modules (openpen-aid) =======================
static uint64_t g_aidReqSeq = 1;

void registerAidEventListener(JSContext *ctx, const char *mapProp, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsFunction(ctx, argv[1])) return;
    const char *ev = JS_ToCString(ctx, argv[0]);
    if (!ev) return;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, mapProp);
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, mapProp, JS_DupValue(ctx, map));
    }
    JSValue arr = JS_GetPropertyStr(ctx, map, ev);
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, map, ev, JS_DupValue(ctx, arr));
    }
    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToUint32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, len, JS_DupValue(ctx, argv[1]));

    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    JS_FreeCString(ctx, ev);
}

void unregisterAidEventListener(JSContext *ctx, const char *mapProp, int argc, JSValueConst *argv) {
    if (argc < 1) return;
    const char *ev = JS_ToCString(ctx, argv[0]);
    if (!ev) return;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, mapProp);
    if (JS_IsObject(map)) {
        if (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) {
            JS_SetPropertyStr(ctx, map, ev, JS_NewArray(ctx));
        } else {
            JSValue arr = JS_GetPropertyStr(ctx, map, ev);
            if (JS_IsArray(ctx, arr)) {
                JSValue nextArr = JS_NewArray(ctx);
                uint32_t len = 0, outIdx = 0;
                JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                JS_ToUint32(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                    if (JS_VALUE_GET_PTR(fn) != JS_VALUE_GET_PTR(argv[1])) {
                        JS_SetPropertyUint32(ctx, nextArr, outIdx++, fn);
                    } else {
                        JS_FreeValue(ctx, fn);
                    }
                }
                JS_SetPropertyStr(ctx, map, ev, nextArr);
            }
            JS_FreeValue(ctx, arr);
        }
    }
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    JS_FreeCString(ctx, ev);
}

int emitAidEventMap(JSContext *ctx, const char *mapProp, const char *evName, JSValueConst payload) {
    int count = 0;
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
                    JSValue arg = JS_DupValue(ctx, payload);
                    JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
                    JS_FreeValue(ctx, arg);
                    JS_FreeValue(ctx, r);
                    ++count;
                }
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    return count;
}

JSValue callAidAsync(JSContext *ctx, const std::string &method, const std::string &path,
                     const std::string &jsonBody, int timeoutMs, int argc, JSValueConst *argv) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    JSValue optsVal = (argc >= 1 && JS_IsObject(argv[0]) && !JS_IsFunction(ctx, argv[0])) ? argv[0] : JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) cbVal = argv[0];
    else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) cbVal = argv[1];

    JSRuntime *rt = JS_GetRuntime(ctx);
    auto looper = JQuick::getJSLooper(rt);
    std::string reqKey = "a" + std::to_string(g_aidReqSeq++);

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_aid_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_aid_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "opts", JS_DupValue(ctx, optsVal));
    JS_SetPropertyStr(ctx, slot, "cb", JS_DupValue(ctx, cbVal));
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    auto completeAid = [looper, rt, ctx, reqKey](bool ok, const std::string &respJson) {
        if (!looper.get()) return;
        class AidDoneTask : public JQuick::Task {
        public:
            JSRuntime *mRt;
            JSContext *mCtx;
            std::string mKey;
            bool mOk;
            std::string mResp;
            AidDoneTask(JSRuntime *r, JSContext *c, std::string k, bool o, std::string resp)
                : mRt(r), mCtx(c), mKey(std::move(k)), mOk(o), mResp(std::move(resp)) {}
            void run() override {
                if (!QJS_IsLiveRuntime(mRt)) return;
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom) return;

                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_aid_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);

                    if (JS_IsObject(slot)) {
                        JSValue opts = JS_GetPropertyStr(mCtx, slot, "opts");
                        JSValue cb = JS_GetPropertyStr(mCtx, slot, "cb");
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");

                        JSValue resObj = JS_ParseJSON(mCtx, mResp.c_str(), mResp.size(), "<aid>");
                        if (JS_IsException(resObj)) {
                            JS_FreeValue(mCtx, JS_GetException(mCtx));
                            resObj = JS_NewObject(mCtx);
                            JS_SetPropertyStr(mCtx, resObj, "ok", JS_NewBool(mCtx, mOk));
                            JS_SetPropertyStr(mCtx, resObj, "raw", JS_NewString(mCtx, mResp.c_str()));
                        }

                        if (mOk) {
                            if (JS_IsObject(opts)) {
                                JSValue fn = JS_GetPropertyStr(mCtx, opts, "success");
                                if (JS_IsFunction(mCtx, fn)) {
                                    JSValue r = JS_Call(mCtx, fn, opts, 1, &resObj);
                                    JS_FreeValue(mCtx, r);
                                }
                                JS_FreeValue(mCtx, fn);
                            }
                            if (JS_IsFunction(mCtx, resolveFn)) {
                                JSValue r = JS_Call(mCtx, resolveFn, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        } else {
                            if (JS_IsObject(opts)) {
                                JSValue fn = JS_GetPropertyStr(mCtx, opts, "fail");
                                if (!JS_IsFunction(mCtx, fn)) {
                                    JS_FreeValue(mCtx, fn);
                                    fn = JS_GetPropertyStr(mCtx, opts, "error");
                                }
                                if (JS_IsFunction(mCtx, fn)) {
                                    JSValue r = JS_Call(mCtx, fn, opts, 1, &resObj);
                                    JS_FreeValue(mCtx, r);
                                }
                                JS_FreeValue(mCtx, fn);
                            }
                            if (JS_IsFunction(mCtx, rejectFn)) {
                                JSValue r = JS_Call(mCtx, rejectFn, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        }
                        if (JS_IsObject(opts)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, opts, "complete");
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue r = JS_Call(mCtx, fn, opts, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        if (JS_IsFunction(mCtx, cb)) {
                            JSValue r = JS_Call(mCtx, cb, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }

                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, opts);
                        JS_FreeValue(mCtx, cb);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);
                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(mRt, &c1) > 0) {}
                dom->markWindowDirty();
            }
        };
        looper->enqueueAt(new AidDoneTask(rt, ctx, reqKey, ok, respJson),
                          jquick_get_current_time(), 0);
    };

    if (::access(AidClient::socketPath().c_str(), F_OK) != 0) {
        std::string stockResp;
        bool handled = false;
        if (path == "/asr/start" && g_hooks.controlStockVoice) {
            handled = g_hooks.controlStockVoice(1u, stockResp);
        } else if (path == "/asr/stop" && g_hooks.controlStockVoice) {
            handled = g_hooks.controlStockVoice(2u, stockResp);
        } else if (path == "/asr/toggle" && g_hooks.controlStockVoice) {
            handled = g_hooks.controlStockVoice(0u, stockResp);
        } else if (path == "/asr/cancel" && g_hooks.controlStockVoice) {
            handled = g_hooks.controlStockVoice(3u, stockResp);
        } else if (path == "/status" && g_hooks.queryStockAiStatus) {
            handled = g_hooks.queryStockAiStatus(stockResp);
        } else if (path == "/models" && g_hooks.queryStockAiStatus) {
            stockResp = "{\"ok\":true,\"backend\":\"stock\",\"models\":["
                        "{\"id\":\"stock-default\",\"task\":\"asr\",\"active\":true},"
                        "{\"id\":\"stock-scan\",\"task\":\"ocr\",\"active\":true}]}";
            handled = true;
        } else if ((path == "/scan/start" || path == "/scan/stop") && g_hooks.queryStockAiStatus) {
            stockResp = "{\"ok\":true,\"backend\":\"stock\",\"hardwareTriggerOnly\":true,"
                        "\"message\":\"press pen tip to scan\"}";
            handled = true;
        }
        if (handled) {
            completeAid(true, stockResp);
            return promise;
        }
    }

    AidClient::requestAsync(method, path, jsonBody, timeoutMs, completeAid);
    return promise;
}

JSValue js_ocr_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    registerAidEventListener(ctx, "__of_ocr_evmap", argc, argv);
    return JS_UNDEFINED;
}
JSValue js_ocr_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    unregisterAidEventListener(ctx, "__of_ocr_evmap", argc, argv);
    return JS_UNDEFINED;
}
JSValue js_ocr_recognizeFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string path;
    bool singleLine = false;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { path = s; JS_FreeCString(ctx, s); }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        path = extractOptStrProp(ctx, argv[0], "path", extractOptStrProp(ctx, argv[0], "filePath", ""));
        JSValue sl = JS_GetPropertyStr(ctx, argv[0], "singleLine");
        if (JS_IsBool(sl)) singleLine = JS_ToBool(ctx, sl) > 0;
        JS_FreeValue(ctx, sl);
    }
    path = resolveAppLocalPath(ctx, path);
    std::string body = "{\"path\":\"" + escapeJson(path) + "\",\"single_line\":" + (singleLine ? "true" : "false") + "}";
    return callAidAsync(ctx, "POST", "/ocr/file", body, 15000, argc, argv);
}
JSValue js_ocr_startScan(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return callAidAsync(ctx, "POST", "/scan/start", "{}", 4000, argc, argv);
}
JSValue js_ocr_stopScan(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return callAidAsync(ctx, "POST", "/scan/stop", "{}", 4000, argc, argv);
}

JSValue js_asr_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    registerAidEventListener(ctx, "__of_asr_evmap", argc, argv);
    return JS_UNDEFINED;
}
JSValue js_asr_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    unregisterAidEventListener(ctx, "__of_asr_evmap", argc, argv);
    return JS_UNDEFINED;
}
JSValue js_asr_start(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string src = (argc >= 1 && JS_IsObject(argv[0])) ? extractOptStrProp(ctx, argv[0], "source", "jsapi") : "jsapi";
    return callAidAsync(ctx, "POST", "/asr/start", "{\"source\":\"" + escapeJson(src) + "\"}", 4000, argc, argv);
}
JSValue js_asr_stop(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return callAidAsync(ctx, "POST", "/asr/stop", "{\"wait\":true}", 25000, argc, argv);
}
JSValue js_asr_toggle(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string src = (argc >= 1 && JS_IsObject(argv[0])) ? extractOptStrProp(ctx, argv[0], "source", "jsapi") : "jsapi";
    return callAidAsync(ctx, "POST", "/asr/toggle",
                        "{\"source\":\"" + escapeJson(src) + "\",\"wait\":true}", 25000, argc, argv);
}
JSValue js_asr_cancel(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return callAidAsync(ctx, "POST", "/asr/cancel", "{}", 4000, argc, argv);
}
JSValue js_asr_recognizeFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string path, lang;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { path = s; JS_FreeCString(ctx, s); }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        path = extractOptStrProp(ctx, argv[0], "path", extractOptStrProp(ctx, argv[0], "filePath", ""));
        lang = extractOptStrProp(ctx, argv[0], "lang", extractOptStrProp(ctx, argv[0], "language", ""));
    }
    path = resolveAppLocalPath(ctx, path);
    std::string body = "{\"path\":\"" + escapeJson(path) + "\",\"lang\":\"" + escapeJson(lang) + "\"}";
    return callAidAsync(ctx, "POST", "/asr/file", body, 25000, argc, argv);
}

JSValue js_ai_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    registerAidEventListener(ctx, "__of_ai_evmap", argc, argv);
    return JS_UNDEFINED;
}
JSValue js_ai_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    unregisterAidEventListener(ctx, "__of_ai_evmap", argc, argv);
    return JS_UNDEFINED;
}
JSValue js_ai_getStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return callAidAsync(ctx, "GET", "/status", "", 4000, argc, argv);
}
JSValue js_ai_getModels(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return callAidAsync(ctx, "GET", "/models", "", 4000, argc, argv);
}
JSValue js_ai_selectModel(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string task, id;
    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsString(argv[1])) {
        const char *t = JS_ToCString(ctx, argv[0]);
        const char *m = JS_ToCString(ctx, argv[1]);
        if (t) { task = t; JS_FreeCString(ctx, t); }
        if (m) { id = m; JS_FreeCString(ctx, m); }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        task = extractOptStrProp(ctx, argv[0], "task", "");
        id = extractOptStrProp(ctx, argv[0], "id", extractOptStrProp(ctx, argv[0], "model", ""));
    }
    std::string body = "{\"task\":\"" + escapeJson(task) + "\",\"id\":\"" + escapeJson(id) + "\"}";
    return callAidAsync(ctx, "POST", "/models/select", body, 20000, argc, argv);
}

JSModuleDef *loadOcrModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"on", js_ocr_on, 2},
        {"off", js_ocr_off, 2},
        {"recognizeFile", js_ocr_recognizeFile, 1},
        {"recognize", js_ocr_recognizeFile, 1},
        {"startScan", js_ocr_startScan, 1},
        {"start", js_ocr_startScan, 1},
        {"stopScan", js_ocr_stopScan, 1},
        {"stop", js_ocr_stopScan, 1},
        {"getStatus", js_ai_getStatus, 1},
        {"getModels", js_ai_getModels, 1},
        {"selectModel", js_ai_selectModel, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Ocr");
}

JSModuleDef *loadAsrModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"on", js_asr_on, 2},
        {"off", js_asr_off, 2},
        {"start", js_asr_start, 1},
        {"stop", js_asr_stop, 1},
        {"toggle", js_asr_toggle, 1},
        {"cancel", js_asr_cancel, 1},
        {"recognizeFile", js_asr_recognizeFile, 1},
        {"transcribeFile", js_asr_recognizeFile, 1},
        {"getStatus", js_ai_getStatus, 1},
        {"getModels", js_ai_getModels, 1},
        {"selectModel", js_ai_selectModel, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Asr");
}

JSModuleDef *loadAiModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"on", js_ai_on, 2},
        {"off", js_ai_off, 2},
        {"getStatus", js_ai_getStatus, 1},
        {"getModels", js_ai_getModels, 1},
        {"selectModel", js_ai_selectModel, 2},
        {"recognizeImage", js_ocr_recognizeFile, 1},
        {"recognizeAudio", js_asr_recognizeFile, 1},
        {"startVoice", js_asr_start, 1},
        {"stopVoice", js_asr_stop, 1},
        {"toggleVoice", js_asr_toggle, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Ai");
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

} // namespace jsapi_internal

#if !defined(OF_WITH_BUILTIN_HW_JSAPIS)
int dispatchAidEventToJs(JSContext *, const std::string &, const std::string &) {
    return 0;
}
#else
int dispatchAidEventToJs(JSContext *ctx, const std::string &eventType, const std::string &rawJson) {
    if (!ctx || rawJson.empty()) return 0;

    JSValue obj = JS_ParseJSON(ctx, rawJson.c_str(), rawJson.size(), "<aid_event>");
    if (JS_IsException(obj)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return 0;
    }

    // Populate compatibility aliases expected by Falcon / PenMo dictionary pen apps
    JSValue tv = JS_GetPropertyStr(ctx, obj, "text");
    if (JS_IsString(tv)) {
        JS_SetPropertyStr(ctx, obj, "result", JS_DupValue(ctx, tv));
        JS_SetPropertyStr(ctx, obj, "ocrResult", JS_DupValue(ctx, tv));
        JS_SetPropertyStr(ctx, obj, "asrResult", JS_DupValue(ctx, tv));
        JS_SetPropertyStr(ctx, obj, "query", JS_DupValue(ctx, tv));
        JS_SetPropertyStr(ctx, obj, "mainQuery", JS_DupValue(ctx, tv));
        JS_SetPropertyStr(ctx, obj, "word", JS_DupValue(ctx, tv));
        JS_SetPropertyStr(ctx, obj, "sentence", JS_DupValue(ctx, tv));
    }
    JS_FreeValue(ctx, tv);

    int invoked = 0;
    if (eventType == "scan_start") {
        for (const char *ev : {"scanStart", "ocrStartChanged", "start"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_ocr_evmap", ev, obj);
        }
        invoked += jsapi_internal::emitAidEventMap(ctx, "__of_global_evmap", "ocrStartChanged", obj);
    } else if (eventType == "scan_result" || eventType == "ocr_result") {
        for (const char *ev : {"scanResult", "ocrResultChanged", "ocrCompleteChanged",
                               "scanWordResultChanged", "result"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_ocr_evmap", ev, obj);
        }
        invoked += jsapi_internal::emitAidEventMap(ctx, "__of_global_evmap", "ocrResultChanged", obj);
    } else if (eventType == "asr_start") {
        for (const char *ev : {"asrStart", "asrStartChanged", "voiceStart", "start"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
        invoked += jsapi_internal::emitAidEventMap(ctx, "__of_global_evmap", "asrStartChanged", obj);
    } else if (eventType == "asr_level") {
        for (const char *ev : {"asrLevel", "level"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
    } else if (eventType == "asr_stop" || eventType == "asr_cancel") {
        for (const char *ev : {"asrStop", "asrStopChanged", "voiceStop", "stop"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
        invoked += jsapi_internal::emitAidEventMap(ctx, "__of_global_evmap", "asrStopChanged", obj);
    } else if (eventType == "asr_result") {
        for (const char *ev : {"asrResult", "asrResultChanged", "voiceResultChanged", "result"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
        invoked += jsapi_internal::emitAidEventMap(ctx, "__of_global_evmap", "asrResultChanged", obj);
    } else if (eventType == "model_changed") {
        for (const char *ev : {"modelChanged", "change"}) {
            invoked += jsapi_internal::emitAidEventMap(ctx, "__of_ai_evmap", ev, obj);
        }
        invoked += jsapi_internal::emitAidEventMap(ctx, "__of_global_evmap", "aiModelChanged", obj);
    }

    JS_FreeValue(ctx, obj);
    if (invoked > 0) {
        JSContext *c1 = nullptr;
        while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &c1) > 0) {}
    }
    return invoked;
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

} // namespace openfalcon

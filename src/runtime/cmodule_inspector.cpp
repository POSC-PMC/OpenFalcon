// SPDX-License-Identifier: MIT
#include "openfalcon/guardrail.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/gst_pipeline_underlay.h"
#include "openfalcon/renderer.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {

namespace {

struct CModuleTraceEntry {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string appId;
    std::string memberPath;
    std::string argsJson;
    std::string resultJson;
    int64_t durationUs = 0;
    bool blocked = false;
    bool isException = false;
};

struct CModuleSchemaInfo {
    std::string moduleName;
    bool external = false;
    std::map<std::string, std::string> exports; // exportName -> kind / member list
};

std::mutex g_cmodDiagMutex;
// key: appId -> moduleName -> CModuleSchemaInfo
std::map<std::string, std::map<std::string, CModuleSchemaInfo>> g_cmodSchemas;
std::deque<CModuleTraceEntry> g_cmodTraceRing;
uint64_t g_nextCmodTraceSeq = 1;

int64_t cmodNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t cmodNowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string cmodJsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string cmodTruncate(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...(truncated)";
}

bool isKnownStockHardwareCModule(const std::string &modName) {
    static const std::unordered_set<std::string> kStockHw = {
        "dictpenHome", "lookup_word", "userCenter", "usercenter",
        "batteryInfo", "bluetooth", "buttonEvent", "global", "Global",
        "gsensor", "headSetInfo", "logmanager", "ota",
        "soundPlayer", "sound_player", "systemInfo", "SystemInfo",
        "uploadapplog", "volume", "brightness", "wifi",
        "dlink", "resource", "lte", "pin", "tel", "settings",
        "textbook", "streamTTS", "ocr", "scan", "asr",
        "voice", "speech", "recorder"
    };
    return kStockHw.count(modName) > 0;
}

std::string serializeJsShort(JSContext *ctx, JSValueConst v, size_t maxLen = 192) {
    if (!ctx || JS_IsUndefined(v)) return "undefined";
    if (JS_IsNull(v)) return "null";
    if (JS_IsBool(v)) return JS_ToBool(ctx, v) ? "true" : "false";
    if (JS_IsFunction(ctx, v)) return "\"[Function]\"";
    if (JS_IsException(v)) return "\"[Exception]\"";

    JSValue savedExc = JS_HasException(ctx) ? JS_GetException(ctx) : JS_UNDEFINED;
    JSValue jstr = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    std::string out;
    if (!JS_IsException(jstr) && JS_IsString(jstr)) {
        const char *cs = JS_ToCString(ctx, jstr);
        if (cs) {
            out = cs;
            JS_FreeCString(ctx, cs);
        }
    } else {
        if (JS_IsException(jstr)) JS_FreeValue(ctx, JS_GetException(ctx));
        const char *fb = JS_ToCString(ctx, v);
        if (fb) {
            out = "\"" + cmodJsonEscape(fb) + "\"";
            JS_FreeCString(ctx, fb);
        } else if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            out = "\"[Unprintable]\"";
        }
    }
    JS_FreeValue(ctx, jstr);
    if (!JS_IsUndefined(savedExc)) JS_Throw(ctx, savedExc);
    if (out.empty()) out = "null";
    return cmodTruncate(out, maxLen);
}

std::string resolveAppIdFromCtx(JSContext *ctx) {
    if (!ctx) return {};
    if (DomBridge *dom = DomBridge::fromContext(ctx)) {
        return dom->appId();
    }
    return {};
}

std::string resolveDataDirFromCtx(JSContext *ctx) {
    if (!ctx) return {};
    if (auto *op = static_cast<JQuick::AppContextOpaque *>(JS_GetContextOpaque(ctx))) {
        if (!op->dataDir.empty()) return op->dataDir;
        if (!op->workspace.empty()) return op->workspace;
    }
    return {};
}

std::string extractPropStr(JSContext *ctx, JSValueConst obj, const char *prop) {
    if (!ctx || !JS_IsObject(obj)) return {};
    JSValue v = JS_GetPropertyStr(ctx, obj, prop);
    std::string out;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            out = s;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    return out;
}

void pushStringArrayProp(JSContext *ctx, JSValueConst obj, const char *prop, std::vector<std::string> &out) {
    if (!ctx || !JS_IsObject(obj)) return;
    JSValue arr = JS_GetPropertyStr(ctx, obj, prop);
    if (JS_IsArray(ctx, arr)) {
        JSValue lenV = JS_GetPropertyStr(ctx, arr, "length");
        uint32_t len = 0;
        if (JS_ToUint32(ctx, &len, lenV) == 0) {
            if (len > 256) len = 256;
            for (uint32_t i = 0; i < len; ++i) {
                JSValue item = JS_GetPropertyUint32(ctx, arr, i);
                if (JS_IsString(item)) {
                    const char *s = JS_ToCString(ctx, item);
                    if (s && s[0]) out.emplace_back(s);
                    if (s) JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, item);
            }
        }
        JS_FreeValue(ctx, lenV);
    }
    JS_FreeValue(ctx, arr);
}

JSValue makeShellBlockedResult(JSContext *ctx, int code, const std::string &output) {
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, code));
    JS_SetPropertyStr(ctx, res, "output", JS_NewString(ctx, output.c_str()));
    JS_SetPropertyStr(ctx, res, "stdout", JS_NewString(ctx, output.c_str()));
    JS_SetPropertyStr(ctx, res, "stderr", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, res, "blocked", JS_TRUE);
    return res;
}

JSValue makeResolvedPromiseWithVal(JSContext *ctx, JSValue val) {
    JSValue funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, val);
        return promise;
    }
    JSValue res = JS_Call(ctx, funcs[0], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, res);
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JS_FreeValue(ctx, val);
    return promise;
}

JSValue makeFsActionBlockedResult(JSContext *ctx, const std::string &reason) {
    JSValue res = JS_NewObject(ctx);
    std::string msg = "[OpenFalcon Guardrail] Blocked: " + reason;
    JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
    JS_SetPropertyStr(ctx, res, "success", JS_FALSE);
    JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, -1));
    JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, msg.c_str()));
    JS_SetPropertyStr(ctx, res, "blocked", JS_TRUE);
    return res;
}

// Generic JS CFunctionData proxy wrapping CModule functions
// magic = 0 (normal external CModule with guardrails + trace)
// magic = 1 (read-only passthrough trace only, e.g. pstore_license — never alters behavior)
// data[0]: origFunc, data[1]: modName, data[2]: memberPath
JSValue cmoduleProxyTrampoline(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic, JSValue *func_data) {
    JSValue origFn = func_data[0];
    const char *modCStr = JS_ToCString(ctx, func_data[1]);
    const char *pathCStr = JS_ToCString(ctx, func_data[2]);
    std::string modName(modCStr ? modCStr : "");
    std::string memberPath(pathCStr ? pathCStr : "");
    if (modCStr) JS_FreeCString(ctx, modCStr);
    if (pathCStr) JS_FreeCString(ctx, pathCStr);

    const std::string appId = resolveAppIdFromCtx(ctx);
    const GuardrailMode effMode = effectiveGuardrailModeForApp(appId);
    const std::string fullApi = modName + "." + memberPath;
    const bool traceOn = isCModuleTraceEnabled();
    const bool passthroughOnly = (magic != 0);

    std::string argsJson;
    if (traceOn) {
        std::string a = "[";
        int lim = std::min(argc, 6);
        for (int i = 0; i < lim; ++i) {
            if (i > 0) a += ",";
            a += serializeJsShort(ctx, argv[i], 96);
        }
        if (argc > lim) a += ",\"...\"";
        a += "]";
        argsJson = std::move(a);
    }

    int64_t t0Us = traceOn ? cmodNowUs() : 0;

    auto finishTrace = [&](JSValueConst retVal, bool blocked, bool isExc) {
        if (!traceOn) return;
        int64_t dtUs = cmodNowUs() - t0Us;
        std::string rJson = isExc ? "\"[Exception]\"" : serializeJsShort(ctx, retVal, 160);
        std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
        CModuleTraceEntry e;
        e.seq = g_nextCmodTraceSeq++;
        e.timestampMs = cmodNowMs();
        e.appId = appId;
        e.memberPath = fullApi;
        e.argsJson = argsJson;
        e.resultJson = rJson;
        e.durationUs = dtUs;
        e.blocked = blocked;
        e.isException = isExc;
        if (g_cmodTraceRing.size() >= 200) g_cmodTraceRing.pop_front();
        g_cmodTraceRing.push_back(std::move(e));
    };

    if (!passthroughOnly && effMode != GuardrailMode::Off && !isKnownStockHardwareCModule(modName)) {
        const bool enforcing = (effMode == GuardrailMode::Enforce);
        if (DomBridge *dom = DomBridge::fromContext(ctx)) {
            if (dom->window()) {
                setActiveWindowRotated180(dom->window()->isRotated180());
            }
        }
        // 0. Virtualize Shell.getScreenSize to match compositor-safe video coordinate space
        if (memberPath == "Shell.getScreenSize") {
            VideoVirtualizedScreenSize vsz;
            if (computeVirtualizedScreenSizeForVideo(vsz)) {
                JSValue resObj = JS_NewObject(ctx);
                JS_SetPropertyStr(ctx, resObj, "width", JS_NewInt32(ctx, vsz.width));
                JS_SetPropertyStr(ctx, resObj, "height", JS_NewInt32(ctx, vsz.height));
                JS_SetPropertyStr(ctx, resObj, "rotation", JS_NewInt32(ctx, vsz.rotation));
                JS_SetPropertyStr(ctx, resObj, "xoffset", JS_NewInt32(ctx, vsz.xoffset));
                JS_SetPropertyStr(ctx, resObj, "yoffset", JS_NewInt32(ctx, vsz.yoffset));
                finishTrace(resObj, false, false);
                return resObj;
            }
        }
        // 1. bridge.Shell.* guardrails
        if (memberPath == "Shell.exec" || memberPath == "Shell.execAsync" ||
            memberPath == "Shell.writePty") {
            std::string cmd;
            if (memberPath == "Shell.writePty") {
                int argIdx = (argc >= 2 && JS_IsString(argv[1])) ? 1 : 0;
                if (argIdx < argc && JS_IsString(argv[argIdx])) {
                    const char *cs = JS_ToCString(ctx, argv[argIdx]);
                    if (cs) { cmd = cs; JS_FreeCString(ctx, cs); }
                }
            } else if (argc >= 1 && JS_IsString(argv[0])) {
                const char *cs = JS_ToCString(ctx, argv[0]);
                if (cs) { cmd = cs; JS_FreeCString(ctx, cs); }
            }
            if (!cmd.empty()) {
                std::string rewrittenCmd;
                if ((memberPath == "Shell.exec" || memberPath == "Shell.execAsync") &&
                    cmd.find("kmssink") != std::string::npos &&
                    !isVideoBackendBlocked()) {
                    rewrittenCmd = rewriteGstPipelineForDevice(cmd);
                }
                const std::string &cmdToCheck = rewrittenCmd.empty() ? cmd : rewrittenCmd;
                GuardrailVerdict v = classifyShellCommand(cmdToCheck, appId);
                if (v.blocked) {
                    const char *act = enforcing ? (v.neutralizeSuccess ? "sanitized" : "blocked") : "warned";
                    recordGuardrailEvent(appId, v.category, fullApi, act,
                                         cmodTruncate(v.target.empty() ? cmdToCheck : v.target, 160), v.reason);
                    if (enforcing) {
                        if (v.category == "input_grab") {
                            ::unlink("/data/shota_dualkey.sh");
                        }
                        if (memberPath == "Shell.writePty") {
                            finishTrace(JS_FALSE, true, false);
                            return JS_FALSE;
                        }
                        int code = v.neutralizeSuccess ? 0 : 126;
                        std::string outMsg = v.neutralizeSuccess ? "" : ("[OpenFalcon Guardrail] Blocked: " + v.reason);
                        JSValue resObj = makeShellBlockedResult(ctx, code, outMsg);
                        if (memberPath == "Shell.execAsync") {
                            if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
                                JSValue cbRes = JS_Call(ctx, argv[1], JS_UNDEFINED, 1, &resObj);
                                if (JS_IsException(cbRes)) JS_FreeValue(ctx, JS_GetException(ctx));
                                else JS_FreeValue(ctx, cbRes);
                            }
                            JSValue prom = makeResolvedPromiseWithVal(ctx, resObj);
                            finishTrace(prom, true, false);
                            return prom;
                        }
                        finishTrace(resObj, true, false);
                        return resObj;
                    }
                }
                if (!rewrittenCmd.empty() && argc >= 1 && JS_IsString(argv[0])) {
                    std::vector<JSValue> callArgs(argv, argv + argc);
                    callArgs[0] = JS_NewString(ctx, rewrittenCmd.c_str());
                    JSValue ret = JS_Call(ctx, origFn, this_val, argc, callArgs.data());
                    JS_FreeValue(ctx, callArgs[0]);
                    if (JS_IsException(ret)) {
                        finishTrace(JS_UNDEFINED, false, true);
                    } else {
                        finishTrace(ret, false, false);
                    }
                    return ret;
                }
            }
        } else if (memberPath == "Shell.toggleAdb") {
            if (argc >= 1 && !JS_ToBool(ctx, argv[0]) &&
                (guardrailCategoryFlags() & kGuardProtectCoreDaemons) != 0) {
                recordGuardrailEvent(appId, "adb_kill", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "adbd", "Refusing to disable/kill ADB daemon");
                if (enforcing) {
                    finishTrace(JS_FALSE, true, false);
                    return JS_FALSE;
                }
            }
        } else if (memberPath == "Shell.reloadDriver") {
            if ((guardrailCategoryFlags() & kGuardProtectCoreDaemons) != 0) {
                recordGuardrailEvent(appId, "boot_or_sys_mutation", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "kernel_module/surfaceflinger",
                                     "Refusing kernel module reload / display compositor kill");
                if (enforcing) {
                    finishTrace(JS_FALSE, true, false);
                    return JS_FALSE;
                }
            }
        } else if (memberPath == "Files.patchBluetoothAudio") {
            if ((guardrailCategoryFlags() & kGuardProtectSystemFs) != 0) {
                recordGuardrailEvent(appId, "boot_or_sys_mutation", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "/usr/bin/bluealsa",
                                     "Refusing system bind-mount over /usr/bin/bluealsa");
                if (enforcing) {
                    JSValue res = makeFsActionBlockedResult(ctx, "System /usr/bin/bluealsa bind-mount blocked");
                    finishTrace(res, true, false);
                    return res;
                }
            }
        } else if (memberPath == "Files.fsAction") {
            if (argc >= 1 && JS_IsObject(argv[0]) &&
                (guardrailCategoryFlags() & kGuardProtectSystemFs) != 0) {
                std::string act = guardrailToLowerAscii(extractPropStr(ctx, argv[0], "action"));
                if (act.empty()) act = guardrailToLowerAscii(extractPropStr(ctx, argv[0], "op"));
                if (act.empty()) act = guardrailToLowerAscii(extractPropStr(ctx, argv[0], "type"));
                const bool isReadOnly =
                    (act == "list" || act == "ls" || act == "stat" || act == "info" ||
                     act == "read" || act == "exists" || act == "search" || act == "head" ||
                     act == "tail" || act == "md5" || act == "sha256" || act == "df");
                if (!isReadOnly) {
                    std::vector<std::string> targets;
                    if (act != "cp" && act != "copy") {
                        for (const char *k : {"path", "src", "filePath", "from"}) {
                            std::string s = extractPropStr(ctx, argv[0], k);
                            if (!s.empty()) targets.push_back(std::move(s));
                        }
                    }
                    for (const char *k : {"dest", "to", "target", "newPath"}) {
                        std::string s = extractPropStr(ctx, argv[0], k);
                        if (!s.empty()) targets.push_back(std::move(s));
                    }
                    pushStringArrayProp(ctx, argv[0], "paths", targets);
                    pushStringArrayProp(ctx, argv[0], "targets", targets);
                    std::string dataDir = resolveDataDirFromCtx(ctx);
                    for (const std::string &tp : targets) {
                        std::string denyReason;
                        if (!checkFsMutationAllowed(appId, dataDir, fullApi, tp, denyReason, false)) {
                            recordGuardrailEvent(appId, "fs_protected", fullApi,
                                                 enforcing ? "blocked" : "warned",
                                                 tp, denyReason);
                            if (enforcing) {
                                JSValue res = makeFsActionBlockedResult(ctx, denyReason);
                                finishTrace(res, true, false);
                                return res;
                            }
                            break;
                        }
                    }
                }
            }
        } else if (memberPath == "Video.play" || memberPath == "Camera.openPreview") {
            if ((guardrailCategoryFlags() & kGuardProtectDisplayHijack) != 0 &&
                isVideoBackendBlocked()) {
                (void)probeDrmOverlayPlane(75);
                recordGuardrailEvent(appId, "drm_hijack", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "kmssink plane-id=75", queryDrmOverlayProbeDetail());
                if (enforcing) {
                    finishTrace(JS_FALSE, true, false);
                    return JS_FALSE;
                }
            }
        }
    }

    JSValue ret = JS_Call(ctx, origFn, this_val, argc, argv);
    if (JS_IsException(ret)) {
        finishTrace(JS_UNDEFINED, false, true);
        JSValue ex = JS_GetException(ctx);
        std::string errMsg;
        const char *es = JS_ToCString(ctx, ex);
        if (es) {
            errMsg = es;
            JS_FreeCString(ctx, es);
        }
        if (JS_IsObject(ex)) {
            JSValue stackVal = JS_GetPropertyStr(ctx, ex, "stack");
            if (!JS_IsUndefined(stackVal) && !JS_IsNull(stackVal) && !JS_IsException(stackVal)) {
                const char *ss = JS_ToCString(ctx, stackVal);
                if (ss && ss[0]) {
                    if (!errMsg.empty()) errMsg += " | ";
                    errMsg += ss;
                }
                if (ss) JS_FreeCString(ctx, ss);
            } else if (JS_IsException(stackVal)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            JS_FreeValue(ctx, stackVal);
        }
        recordJsErrorDiagnostic(appId, "cmodule:" + memberPath, errMsg);
        return JS_Throw(ctx, ex);
    } else {
        finishTrace(ret, false, false);
    }
    return ret;
}

void *getBuiltinObjectProtoPtr(JSContext *ctx) {
    if (!ctx) return nullptr;
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue objCtor = JS_GetPropertyStr(ctx, g, "Object");
    JSValue proto = JS_IsObject(objCtor) ? JS_GetPropertyStr(ctx, objCtor, "prototype") : JS_UNDEFINED;
    void *ptr = JS_IsObject(proto) ? JS_VALUE_GET_PTR(proto) : nullptr;
    JS_FreeValue(ctx, proto);
    JS_FreeValue(ctx, objCtor);
    JS_FreeValue(ctx, g);
    return ptr;
}

void protectCModuleObjectFromVueReactivity(JSContext *ctx,
                                           JSValueConst obj,
                                           int depth,
                                           std::unordered_set<void *> &visited) {
    if (!ctx || !JS_IsObject(obj) || depth > 3 || JS_IsFunction(ctx, obj) || JS_IsArray(ctx, obj)) {
        return;
    }
    void *ptr = JS_VALUE_GET_PTR(obj);
    if (!ptr || ptr == getBuiltinObjectProtoPtr(ctx) || !visited.insert(ptr).second) {
        return;
    }

    JSAtom vueAtom = JS_NewAtom(ctx, "_isVue");
    if (vueAtom != JS_ATOM_NULL) {
        JSPropertyDescriptor existing{};
        int has = JS_GetOwnProperty(ctx, &existing, obj, vueAtom);
        if (has > 0) {
            JS_FreeValue(ctx, existing.value);
            JS_FreeValue(ctx, existing.getter);
            JS_FreeValue(ctx, existing.setter);
        } else if (has == 0) {
            if (JS_DefinePropertyValue(ctx, obj, vueAtom, JS_TRUE, JS_PROP_CONFIGURABLE) < 0) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
        JS_FreeAtom(ctx, vueAtom);
    }

    if (depth >= 3) return;
    JSPropertyEnum *tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, obj, JS_GPN_STRING_MASK) < 0) {
        return;
    }
    for (uint32_t i = 0; i < len; ++i) {
        JSAtom atom = tab[i].atom;
        const char *kCStr = JS_AtomToCString(ctx, atom);
        if (!kCStr) continue;
        std::string propName(kCStr);
        JS_FreeCString(ctx, kCStr);
        if (propName == "__proto__" || propName == "constructor" ||
            propName == "_isVue" || propName == "__ob__") {
            continue;
        }
        JSPropertyDescriptor desc{};
        if (JS_GetOwnProperty(ctx, &desc, obj, atom) > 0) {
            if ((desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(desc.value)) {
                protectCModuleObjectFromVueReactivity(ctx, desc.value, depth + 1, visited);
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
    }
    JS_FreePropertyEnum(ctx, tab, len);
}

std::string summarizeJsObjectSchema(JSContext *ctx, JSValueConst obj, int depth) {
    if (!ctx) return "undefined";
    if (JS_IsFunction(ctx, obj)) {
        if (JS_IsConstructor(ctx, obj) && depth == 0) {
            std::vector<std::string> methods;
            JSValue cproto = JS_GetPropertyStr(ctx, obj, "prototype");
            if (JS_IsObject(cproto)) {
                JSPropertyEnum *tab = nullptr;
                uint32_t len = 0;
                if (JS_GetOwnPropertyNames(ctx, &tab, &len, cproto, JS_GPN_STRING_MASK) >= 0) {
                    for (uint32_t i = 0; i < len && methods.size() < 40; ++i) {
                        const char *k = JS_AtomToCString(ctx, tab[i].atom);
                        if (k) {
                            if (std::strcmp(k, "constructor") != 0 && std::strcmp(k, "__esModule") != 0 &&
                                std::strcmp(k, "__ob__") != 0 && std::strcmp(k, "_isVue") != 0) {
                                methods.emplace_back(k);
                            }
                            JS_FreeCString(ctx, k);
                        }
                    }
                    JS_FreePropertyEnum(ctx, tab, len);
                }
            }
            JS_FreeValue(ctx, cproto);
            if (methods.empty()) return "class";
            std::string s = "class{";
            size_t lim = std::min<size_t>(methods.size(), 24);
            for (size_t i = 0; i < lim; ++i) {
                if (i > 0) s += ",";
                s += methods[i];
            }
            if (methods.size() > lim) s += ",...";
            s += "}";
            return s;
        }
        return "function";
    }
    if (!JS_IsObject(obj) || depth > 1) return JS_IsArray(ctx, obj) ? "array" : "value";

    std::vector<std::string> names;
    auto collectFrom = [&](JSValueConst target) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, target, JS_GPN_STRING_MASK) < 0) return;
        for (uint32_t i = 0; i < len && names.size() < 40; ++i) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            if (k) {
                if (std::strcmp(k, "constructor") != 0 && std::strcmp(k, "__esModule") != 0 &&
                    std::strcmp(k, "__ob__") != 0 && std::strcmp(k, "_isVue") != 0) {
                    if (std::find(names.begin(), names.end(), k) == names.end()) {
                        names.emplace_back(k);
                    }
                }
                JS_FreeCString(ctx, k);
            }
        }
        JS_FreePropertyEnum(ctx, tab, len);
    };

    collectFrom(obj);
    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    JSValue proto = JS_GetPrototype(ctx, obj);
    if (JS_IsObject(proto) && JS_VALUE_GET_PTR(proto) != objProtoPtr) {
        collectFrom(proto);
    }
    JS_FreeValue(ctx, proto);

    std::string s = "object{";
    size_t lim = std::min<size_t>(names.size(), 24);
    for (size_t i = 0; i < lim; ++i) {
        if (i > 0) s += ",";
        s += names[i];
    }
    if (names.size() > lim) s += ",...";
    s += "}";
    return s;
}

void wrapExternalModuleObject(JSContext *ctx,
                              JSValueConst obj,
                              const std::string &modName,
                              const std::string &prefix,
                              bool passthroughOnly,
                              int depth,
                              std::unordered_set<void *> &visited) {
    if (!ctx || !JS_IsObject(obj) || depth > 2) return;
    void *ptr = JS_VALUE_GET_PTR(obj);
    if (!ptr || !visited.insert(ptr).second) return;

    auto wrapOwnOnTarget = [&](JSValueConst target) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, target, JS_GPN_STRING_MASK) < 0) {
            return;
        }

        for (uint32_t i = 0; i < len; ++i) {
            JSAtom atom = tab[i].atom;
            const char *kCStr = JS_AtomToCString(ctx, atom);
            if (!kCStr) continue;
            std::string propName(kCStr);
            JS_FreeCString(ctx, kCStr);
            if (propName == "__esModule" || propName == "constructor" || propName == "__proto__" ||
                propName == "__ob__" || propName == "_isVue") {
                continue;
            }

            JSPropertyDescriptor desc{};
            int gop = JS_GetOwnProperty(ctx, &desc, target, atom);
            if (gop <= 0) continue;

            const bool isGetSet = (desc.flags & JS_PROP_GETSET) != 0;
            if (!isGetSet) {
                std::string memberPath = prefix.empty() ? propName : (prefix + "." + propName);
                if (JS_IsFunction(ctx, desc.value)) {
                    if (JS_IsConstructor(ctx, desc.value)) {
                        if (depth < 2) {
                            JSValue cproto = JS_GetPropertyStr(ctx, desc.value, "prototype");
                            if (JS_IsObject(cproto) && JS_VALUE_GET_PTR(cproto) != getBuiltinObjectProtoPtr(ctx)) {
                                wrapExternalModuleObject(ctx, cproto, modName, memberPath + ".prototype",
                                                         passthroughOnly, depth + 1, visited);
                            }
                            JS_FreeValue(ctx, cproto);
                        }
                    } else if ((desc.flags & (JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE)) != 0) {
                        JSValue data[3] = {
                            JS_DupValue(ctx, desc.value),
                            JS_NewString(ctx, modName.c_str()),
                            JS_NewString(ctx, memberPath.c_str())
                        };
                        JSValue wrapped = JS_NewCFunctionData(ctx, cmoduleProxyTrampoline, 0,
                                                              passthroughOnly ? 1 : 0, 3, data);
                        JS_FreeValue(ctx, data[0]);
                        JS_FreeValue(ctx, data[1]);
                        JS_FreeValue(ctx, data[2]);
                        if (!JS_IsException(wrapped)) {
                            if (JS_DefinePropertyValue(ctx, target, atom, wrapped,
                                                       desc.flags & JS_PROP_C_W_E) < 0) {
                                JS_FreeValue(ctx, JS_GetException(ctx));
                            }
                        } else {
                            JS_FreeValue(ctx, JS_GetException(ctx));
                        }
                    }
                } else if (JS_IsObject(desc.value) && depth < 2) {
                    wrapExternalModuleObject(ctx, desc.value, modName, memberPath,
                                             passthroughOnly, depth + 1, visited);
                }
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }

        JS_FreePropertyEnum(ctx, tab, len);
    };

    wrapOwnOnTarget(obj);

    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    JSValue proto = JS_GetPrototype(ctx, obj);
    if (JS_IsObject(proto)) {
        void *pptr = JS_VALUE_GET_PTR(proto);
        if (pptr && pptr != objProtoPtr && visited.insert(pptr).second) {
            wrapOwnOnTarget(proto);
        }
    }
    JS_FreeValue(ctx, proto);
}

} // namespace

void setCModuleTraceEnabled(bool enabled) {
    g_cmodTraceEnabled.store(enabled, std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/CModTrace] %s\n", enabled ? "enabled" : "disabled");
}

int onCModuleInitialized(JSContext *ctx, JSModuleDef *m, void * /*opaque*/) {
    if (!ctx || !m) return 0;

    JSAtom modAtom = JS_GetModuleName(ctx, m);
    const char *mCStr = (modAtom != JS_ATOM_NULL) ? JS_AtomToCString(ctx, modAtom) : nullptr;
    std::string modName(mCStr ? mCStr : "");
    if (mCStr) JS_FreeCString(ctx, mCStr);
    if (modAtom != JS_ATOM_NULL) JS_FreeAtom(ctx, modAtom);
    if (modName.empty()) return 0;

    DomBridge *dom = DomBridge::fromContext(ctx);
    std::string appId = dom ? dom->appId() : "";
    bool isExternal = false;
    if (dom) {
        JQuickCModuleLoaderFn loader = dom->findCModuleLoader(modName);
        if (!loader) loader = JQuick::findCModuleLoader(modName.c_str());
        if (loader) {
            isExternal = dom->isExternalCModuleLoader(modName, loader);
        }
    }
    if (!isExternal && (modName == "bridge" || modName == "pstore_license")) {
        isExternal = true;
    }

    const int expCount = JS_GetModuleExportCount(m);
    CModuleSchemaInfo schema;
    schema.moduleName = modName;
    schema.external = isExternal;

    const bool isLicenseMod = (modName == "pstore_license");
    const bool isStockHwMod = isKnownStockHardwareCModule(modName);
    const bool passthroughOnly = isLicenseMod || isStockHwMod;
    const bool shouldWrap = isExternal && (!passthroughOnly || isCModuleTraceEnabled());

    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    std::unordered_set<void *> visitedObjs;
    std::unordered_set<void *> vueProtectedObjs;
    for (int i = 0; i < expCount; ++i) {
        JSAtom expAtom = JS_ATOM_NULL;
        JSValue expVal = JS_GetModuleExportValueAt(ctx, m, i, &expAtom);
        const char *eCStr = (expAtom != JS_ATOM_NULL) ? JS_AtomToCString(ctx, expAtom) : nullptr;
        std::string expName(eCStr ? eCStr : "");
        if (eCStr) JS_FreeCString(ctx, eCStr);
        if (expAtom != JS_ATOM_NULL) JS_FreeAtom(ctx, expAtom);

        if (JS_IsObject(expVal)) {
            protectCModuleObjectFromVueReactivity(ctx, expVal, 0, vueProtectedObjs);
        }

        if (!expName.empty()) {
            schema.exports[expName] = summarizeJsObjectSchema(ctx, expVal, 0);
        }

        if (shouldWrap && !expName.empty()) {
            if (JS_IsFunction(ctx, expVal)) {
                if (JS_IsConstructor(ctx, expVal)) {
                    JSValue cproto = JS_GetPropertyStr(ctx, expVal, "prototype");
                    if (JS_IsObject(cproto) && JS_VALUE_GET_PTR(cproto) != objProtoPtr) {
                        wrapExternalModuleObject(ctx, cproto, modName, expName + ".prototype",
                                                 passthroughOnly, 1, visitedObjs);
                    }
                    JS_FreeValue(ctx, cproto);
                } else {
                    JSValue data[3] = {
                        JS_DupValue(ctx, expVal),
                        JS_NewString(ctx, modName.c_str()),
                        JS_NewString(ctx, expName.c_str())
                    };
                    JSValue wrapped = JS_NewCFunctionData(ctx, cmoduleProxyTrampoline, 0,
                                                          passthroughOnly ? 1 : 0, 3, data);
                    JS_FreeValue(ctx, data[0]);
                    JS_FreeValue(ctx, data[1]);
                    JS_FreeValue(ctx, data[2]);
                    if (!JS_IsException(wrapped)) {
                        JS_SetModuleExport(ctx, m, expName.c_str(), wrapped);
                    } else {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                    }
                }
            } else if (JS_IsObject(expVal)) {
                const std::string subPrefix = (expName == "default") ? "" : expName;
                wrapExternalModuleObject(ctx, expVal, modName, subPrefix, passthroughOnly, 1, visitedObjs);
            }
        }

        JS_FreeValue(ctx, expVal);
    }

    {
        std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
        g_cmodSchemas[appId][modName] = std::move(schema);
    }
    return 0;
}

std::string exportCModuleSchemasJson(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
    auto it = g_cmodSchemas.find(appId);
    if (it == g_cmodSchemas.end()) return "{}";
    std::string out = "{";
    bool firstMod = true;
    for (const auto &mkv : it->second) {
        if (!mkv.second.external) continue;
        if (!firstMod) out += ",";
        firstMod = false;
        out += "\"" + cmodJsonEscape(mkv.first) + "\":{";
        bool firstExp = true;
        for (const auto &ekv : mkv.second.exports) {
            if (!firstExp) out += ",";
            firstExp = false;
            out += "\"" + cmodJsonEscape(ekv.first) + "\":\"" + cmodJsonEscape(ekv.second) + "\"";
        }
        out += "}";
    }
    out += "}";
    return out;
}

std::string exportCModuleTraceJson(size_t tail, bool clear) {
    std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
    std::string out = "{\"enabled\":" + std::string(isCModuleTraceEnabled() ? "true" : "false") +
                      ",\"count\":" + std::to_string(g_cmodTraceRing.size()) + ",\"calls\":[";
    size_t start = (tail < g_cmodTraceRing.size()) ? (g_cmodTraceRing.size() - tail) : 0;
    for (size_t i = start; i < g_cmodTraceRing.size(); ++i) {
        const auto &c = g_cmodTraceRing[i];
        if (i > start) out += ",";
        out += "{\"seq\":" + std::to_string(c.seq) +
               ",\"tsMs\":" + std::to_string(c.timestampMs) +
               ",\"appId\":\"" + cmodJsonEscape(c.appId) +
               "\",\"member\":\"" + cmodJsonEscape(c.memberPath) +
               "\",\"args\":" + (c.argsJson.empty() ? "[]" : c.argsJson) +
               ",\"result\":" + (c.resultJson.empty() ? "null" : c.resultJson) +
               ",\"durationUs\":" + std::to_string(c.durationUs) +
               ",\"blocked\":" + (c.blocked ? "true" : "false") +
               ",\"exception\":" + (c.isException ? "true" : "false") + "}";
    }
    out += "]}";
    if (clear) {
        g_cmodTraceRing.clear();
    }
    return out;
}

} // namespace openfalcon

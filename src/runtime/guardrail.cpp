// SPDX-License-Identifier: MIT
#include "openfalcon/guardrail.h"
#include "openfalcon/dom_bridge.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <signal.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {

std::atomic<uint8_t> g_guardrailMode{static_cast<uint8_t>(GuardrailMode::Enforce)};
std::atomic<bool> g_cmodTraceEnabled{false};

namespace {

struct GuardrailEventEntry {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string appId;
    std::string category;
    std::string api;
    std::string action;
    std::string target;
    std::string reason;
};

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

std::mutex g_guardMutex;
std::deque<GuardrailEventEntry> g_guardEvents;
uint64_t g_nextGuardSeq = 1;
uint64_t g_totalBlockedCount = 0;
uint64_t g_totalSanitizedCount = 0;
uint64_t g_totalWarnedCount = 0;
std::set<std::pair<std::string, std::string>> g_toastedCategories;
GuardrailToastCallback g_toastCb;

std::mutex g_cmodDiagMutex;
// key: appId -> moduleName -> CModuleSchemaInfo
std::map<std::string, std::map<std::string, CModuleSchemaInfo>> g_cmodSchemas;
std::deque<CModuleTraceEntry> g_cmodTraceRing;
uint64_t g_nextCmodTraceSeq = 1;

std::once_flag g_drmProbeOnce;
bool g_drmPlane75Valid = false;
std::string g_drmProbeDetail;

int64_t guardrailNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t guardrailNowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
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

std::string jsonEscape(const std::string &s) {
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

std::string truncateStr(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...(truncated)";
}

bool fileExists(const char *path) {
    struct stat st{};
    return path && ::stat(path, &st) == 0;
}

std::string canonicalizeLexicalPath(const std::string &raw) {
    if (raw.empty()) return {};
    std::vector<std::string> parts;
    size_t i = 0;
    const bool isAbs = (raw[0] == '/');
    while (i <= raw.size()) {
        size_t sl = raw.find('/', i);
        std::string seg = (sl == std::string::npos) ? raw.substr(i) : raw.substr(i, sl - i);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(std::move(seg));
        }
        if (sl == std::string::npos) break;
        i = sl + 1;
    }
    std::string out = isAbs ? "/" : "";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out.push_back('/');
        out += parts[k];
    }
    return out;
}

std::string resolveRealOrNearestParent(const std::string &path) {
    std::string lex = canonicalizeLexicalPath(path);
    if (lex.empty() || lex[0] != '/') return lex;
    char resolved[PATH_MAX];
    if (::realpath(lex.c_str(), resolved)) {
        return std::string(resolved);
    }
    // Walk up until an existing directory is found, then re-append tail segments
    std::string cur = lex;
    std::string tail;
    while (cur.size() > 1) {
        size_t sl = cur.rfind('/');
        if (sl == std::string::npos) break;
        std::string seg = cur.substr(sl);
        std::string parent = (sl == 0) ? "/" : cur.substr(0, sl);
        tail = seg + tail;
        if (::realpath(parent.c_str(), resolved)) {
            std::string rp(resolved);
            if (rp == "/") return tail;
            return rp + tail;
        }
        cur = parent;
    }
    return lex;
}

bool hasPathPrefix(const std::string &path, const std::string &prefix) {
    if (path == prefix) return true;
    if (prefix == "/") return !path.empty() && path[0] == '/';
    return path.size() > prefix.size() &&
           path.compare(0, prefix.size(), prefix) == 0 &&
           path[prefix.size()] == '/';
}

std::string extractFirstShellScriptTarget(const std::string &cmd) {
    // Look for `sh <path>` or `sh -c` avoided, e.g. `setsid sh /data/shota_dualkey.sh`
    std::istringstream iss(cmd);
    std::string tok;
    bool nextIsScript = false;
    while (iss >> tok) {
        if (nextIsScript) {
            if (!tok.empty() && tok[0] != '-') {
                if (tok.size() >= 2 && ((tok.front() == '\'' && tok.back() == '\'') ||
                                        (tok.front() == '"' && tok.back() == '"'))) {
                    tok = tok.substr(1, tok.size() - 2);
                }
                if (!tok.empty() && tok[0] == '/') return tok;
            }
            nextIsScript = false;
        }
        if (tok == "sh" || tok == "/bin/sh" || tok == "bash" || tok == "/bin/bash" || tok == ".") {
            nextIsScript = true;
        }
    }
    return {};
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
            out = "\"" + jsonEscape(fb) + "\"";
            JS_FreeCString(ctx, fb);
        } else if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            out = "\"[Unprintable]\"";
        }
    }
    JS_FreeValue(ctx, jstr);
    if (!JS_IsUndefined(savedExc)) JS_Throw(ctx, savedExc);
    if (out.empty()) out = "null";
    return truncateStr(out, maxLen);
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

std::string formatToastForCategory(const std::string &cat) {
    if (cat == "input_grab") return "[护栏] 已拦截危险物理按键独占 (evtest --grab)";
    if (cat == "drm_hijack") return "[护栏] 当前机型不支持 kmssink plane-id=75，已阻止黑屏风险";
    if (cat == "adb_kill") return "[护栏] 已拦截关闭 ADB/调试通道的指令";
    if (cat == "runtime_kill") return "[护栏] 已拦截终止系统/OpenFalcon 进程的指令";
    if (cat == "boot_or_sys_mutation") return "[护栏] 已拦截修改系统分区/启动项的操作";
    if (cat == "fs_protected") return "[护栏] 已拦截对受保护系统路径的写入/删除";
    return "[护栏] 已拦截高危系统调用 (" + cat + ")";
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

    std::string appId = resolveAppIdFromCtx(ctx);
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

    int64_t t0Us = traceOn ? guardrailNowUs() : 0;

    auto finishTrace = [&](JSValueConst retVal, bool blocked, bool isExc) {
        if (!traceOn) return;
        int64_t dtUs = guardrailNowUs() - t0Us;
        std::string rJson = isExc ? "\"[Exception]\"" : serializeJsShort(ctx, retVal, 160);
        std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
        CModuleTraceEntry e;
        e.seq = g_nextCmodTraceSeq++;
        e.timestampMs = guardrailNowMs();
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

    if (!passthroughOnly && isGuardrailEnabled() && !isKnownStockHardwareCModule(modName)) {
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
                GuardrailVerdict v = classifyShellCommand(cmd, appId);
                if (v.blocked) {
                    const bool enforcing = isGuardrailEnforcing();
                    const char *act = enforcing ? (v.neutralizeSuccess ? "sanitized" : "blocked") : "warned";
                    recordGuardrailEvent(appId, v.category, fullApi, act,
                                         truncateStr(v.target.empty() ? cmd : v.target, 160), v.reason);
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
            }
        } else if (memberPath == "Shell.toggleAdb") {
            if (argc >= 1 && !JS_ToBool(ctx, argv[0])) {
                const bool enforcing = isGuardrailEnforcing();
                recordGuardrailEvent(appId, "adb_kill", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "adbd", "Refusing to disable/kill ADB daemon");
                if (enforcing) {
                    finishTrace(JS_FALSE, true, false);
                    return JS_FALSE;
                }
            }
        } else if (memberPath == "Shell.reloadDriver") {
            const bool enforcing = isGuardrailEnforcing();
            recordGuardrailEvent(appId, "boot_or_sys_mutation", fullApi,
                                 enforcing ? "blocked" : "warned",
                                 "kernel_module/surfaceflinger",
                                 "Refusing kernel module reload / display compositor kill");
            if (enforcing) {
                finishTrace(JS_FALSE, true, false);
                return JS_FALSE;
            }
        } else if (memberPath == "Files.patchBluetoothAudio") {
            const bool enforcing = isGuardrailEnforcing();
            recordGuardrailEvent(appId, "boot_or_sys_mutation", fullApi,
                                 enforcing ? "blocked" : "warned",
                                 "/usr/bin/bluealsa",
                                 "Refusing system bind-mount over /usr/bin/bluealsa");
            if (enforcing) {
                JSValue res = makeFsActionBlockedResult(ctx, "System /usr/bin/bluealsa bind-mount blocked");
                finishTrace(res, true, false);
                return res;
            }
        } else if (memberPath == "Files.fsAction") {
            if (argc >= 1 && JS_IsObject(argv[0])) {
                std::string act = toLowerAscii(extractPropStr(ctx, argv[0], "action"));
                if (act.empty()) act = toLowerAscii(extractPropStr(ctx, argv[0], "op"));
                if (act.empty()) act = toLowerAscii(extractPropStr(ctx, argv[0], "type"));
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
                            const bool enforcing = isGuardrailEnforcing();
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
            if (!probeDrmOverlayPlane(75)) {
                const bool enforcing = isGuardrailEnforcing();
                recordGuardrailEvent(appId, "drm_hijack", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "kmssink plane-id=75", g_drmProbeDetail);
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
                                std::strcmp(k, "__ob__") != 0) {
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
                    std::strcmp(k, "__ob__") != 0) {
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
                propName == "__ob__") {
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
                        // Never replace a constructor function (JS_NewCFunctionData drops constructor bit & .prototype).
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

    // Also inspect & wrap non-Object.prototype class prototypes (e.g. ShellBridge, FilesBridge, VideoBridge, CameraBridge)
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

GuardrailMode parseGuardrailModeStr(const std::string &s) {
    std::string lv = toLowerAscii(s);
    if (lv == "0" || lv == "off" || lv == "false" || lv == "disable") {
        return GuardrailMode::Off;
    }
    if (lv == "1" || lv == "warn" || lv == "audit") {
        return GuardrailMode::Warn;
    }
    return GuardrailMode::Enforce;
}

const char *guardrailModeName(GuardrailMode mode) {
    switch (mode) {
        case GuardrailMode::Off: return "off";
        case GuardrailMode::Warn: return "warn";
        case GuardrailMode::Enforce:
        default: return "enforce";
    }
}

void initGuardrailFromEnv() {
    GuardrailMode mode = GuardrailMode::Enforce;
    if (const char *env = std::getenv("OPENFALCON_GUARDRAIL")) {
        if (env[0]) mode = parseGuardrailModeStr(env);
    }
    g_guardrailMode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/Guardrail] Initialized mode=%s\n", guardrailModeName(mode));

    if (const char *tc = std::getenv("OPENFALCON_TRACE_CMOD")) {
        if (tc[0] == '1' || toLowerAscii(tc) == "true" || toLowerAscii(tc) == "on") {
            g_cmodTraceEnabled.store(true, std::memory_order_relaxed);
            std::fprintf(stderr, "[OpenFalcon/CModTrace] Enabled via OPENFALCON_TRACE_CMOD\n");
        }
    }
}

void setGuardrailMode(GuardrailMode mode) {
    g_guardrailMode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/Guardrail] Mode switched to %s\n", guardrailModeName(mode));
}

void setCModuleTraceEnabled(bool enabled) {
    g_cmodTraceEnabled.store(enabled, std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/CModTrace] %s\n", enabled ? "enabled" : "disabled");
}

void setGuardrailToastCallback(GuardrailToastCallback cb) {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    g_toastCb = std::move(cb);
}

bool probeDrmOverlayPlane(int planeId) {
    if (planeId != 75) {
        // Generic conservative check: verify libgstkms exists and /sys/kernel/debug/dri/0/state lists plane[<id>]
        const bool hasKmsSink = fileExists("/usr/lib/gstreamer-1.0/libgstkms.so") ||
                                fileExists("/usr/lib/aarch64-linux-gnu/gstreamer-1.0/libgstkms.so") ||
                                fileExists("/usr/lib/arm-linux-gnueabihf/gstreamer-1.0/libgstkms.so");
        if (!hasKmsSink) return false;
        std::ifstream ifs("/sys/kernel/debug/dri/0/state");
        if (!ifs.is_open()) return false;
        std::string needle = "plane[" + std::to_string(planeId) + "]:";
        std::string line;
        while (std::getline(ifs, line)) {
            if (line.find(needle) != std::string::npos) return true;
        }
        return false;
    }

    std::call_once(g_drmProbeOnce, []() {
        const bool hasKmsSink = fileExists("/usr/lib/gstreamer-1.0/libgstkms.so") ||
                                fileExists("/usr/lib/aarch64-linux-gnu/gstreamer-1.0/libgstkms.so") ||
                                fileExists("/usr/lib/arm-linux-gnueabihf/gstreamer-1.0/libgstkms.so");
        bool hasPlane75 = false;
        std::string planesSeen;
        std::ifstream ifs("/sys/kernel/debug/dri/0/state");
        if (ifs.is_open()) {
            std::string line;
            while (std::getline(ifs, line)) {
                size_t p = line.find("plane[");
                if (p != std::string::npos) {
                    size_t end = line.find(']', p);
                    if (end != std::string::npos) {
                        std::string pid = line.substr(p + 6, end - (p + 6));
                        if (!planesSeen.empty()) planesSeen += ",";
                        planesSeen += pid;
                        if (pid == "75") hasPlane75 = true;
                    }
                }
            }
        }
        if (hasKmsSink && hasPlane75) {
            g_drmPlane75Valid = true;
            g_drmProbeDetail = "libgstkms.so and plane[75] present";
        } else {
            g_drmPlane75Valid = false;
            g_drmProbeDetail = std::string("Device lacks kmssink overlay plane 75 (hasKmsSink=") +
                               (hasKmsSink ? "true" : "false") +
                               ", hasPlane75=" + (hasPlane75 ? "true" : "false") +
                               (planesSeen.empty() ? "" : (", drmPlanes=[" + planesSeen + "]")) + ")";
        }
    });
    return g_drmPlane75Valid;
}

GuardrailVerdict classifyShellCommand(const std::string &cmd, const std::string & /*appId*/) {
    GuardrailVerdict out;
    if (cmd.empty()) return out;

    std::string combined = cmd;
    std::string scriptPath = extractFirstShellScriptTarget(cmd);
    if (!scriptPath.empty()) {
        std::ifstream ifs(scriptPath, std::ios::binary);
        if (ifs.is_open()) {
            std::string buf(65536, '\0');
            ifs.read(&buf[0], static_cast<std::streamsize>(buf.size()));
            buf.resize(static_cast<size_t>(ifs.gcount()));
            if (!buf.empty()) {
                combined.push_back('\n');
                combined += buf;
            }
        }
    }

    const std::string low = toLowerAscii(combined);

    // 1. Exclusive evdev grab / dualkey button hijacking
    if ((low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) ||
        low.find("shota_dualkey") != std::string::npos ||
        low.find("loli_dualkey") != std::string::npos ||
        low.find("dualkey_final.sh") != std::string::npos) {
        out.blocked = true;
        out.neutralizeSuccess = true;
        out.category = "input_grab";
        out.target = scriptPath.empty() ? "evtest --grab" : scriptPath;
        out.reason = "Exclusive input device grab (evtest --grab / dualkey daemon) can permanently disable HOME/POWER keys";
        return out;
    }

    // 2. Killing ADB / SSH recovery paths
    if (((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos ||
          low.find("kill ") != std::string::npos) &&
         (low.find("adbd") != std::string::npos || low.find("sshd") != std::string::npos ||
          low.find("remote_debug") != std::string::npos)) ||
        (low.find("rm ") != std::string::npos && low.find(".adb_auth_verified") != std::string::npos)) {
        out.blocked = true;
        out.category = "adb_kill";
        out.target = "adbd/sshd";
        out.reason = "Killing adbd/sshd or removing ADB auth marker severs device recovery";
        return out;
    }

    // 3. Killing active UI/runtime/compositor processes
    const bool isSafeMiniappRestart =
        (low.find("miniapp_cli ") != std::string::npos &&
         low.find("pkill") == std::string::npos &&
         low.find("killall") == std::string::npos);
    if (!isSafeMiniappRestart &&
        (low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos)) {
        for (const char *proc : {"of-agent", "weston", "surfaceflinger", "guardian_run", "rundictpen", "bluealsa"}) {
            if (low.find(proc) != std::string::npos) {
                out.blocked = true;
                out.category = "runtime_kill";
                out.target = proc;
                out.reason = std::string("Killing critical system/runtime daemon '") + proc + "' risks black screen";
                return out;
            }
        }
        // Check exact token `miniapp` (avoid false match on something else? still only inside pkill/killall)
        if (low.find("miniapp") != std::string::npos && low.find("miniapp_cli") == std::string::npos) {
            out.blocked = true;
            out.category = "runtime_kill";
            out.target = "miniapp";
            out.reason = "Killing miniapp runtime directly risks UI black screen";
            return out;
        }
    }

    // 4. Hardcoded kmssink DRM overlay hijack
    if (low.find("kmssink") != std::string::npos) {
        int planeId = -1;
        size_t pos = low.find("plane-id=");
        if (pos != std::string::npos) {
            planeId = std::atoi(low.c_str() + pos + 9);
        }
        if (planeId < 0 || !probeDrmOverlayPlane(planeId)) {
            out.blocked = true;
            out.category = "drm_hijack";
            out.target = (planeId >= 0) ? ("kmssink plane-id=" + std::to_string(planeId)) : "kmssink";
            out.reason = (planeId >= 0)
                             ? ("Unsupported or unsafe DRM plane-id=" + std::to_string(planeId) + " for kmssink")
                             : "kmssink DRM overlay is unsafe under compositor";
            return out;
        }
    }

    // 5. Block-device / boot script / system partition / kernel module mutation
    if (low.find("of=/dev/mmcblk") != std::string::npos ||
        low.find("of=/dev/mtd") != std::string::npos ||
        low.find("flashcp") != std::string::npos ||
        low.find("nandwrite") != std::string::npos ||
        low.find("mtd_debug") != std::string::npos ||
        low.find("mkfs") != std::string::npos ||
        low.find("fdisk ") != std::string::npos ||
        low.find("parted ") != std::string::npos ||
        low.find("insmod ") != std::string::npos ||
        low.find("rmmod ") != std::string::npos ||
        low.find("modprobe ") != std::string::npos ||
        (low.find("mount ") != std::string::npos &&
         (low.find("--bind") != std::string::npos || low.find("remount,rw") != std::string::npos) &&
         (low.find("/usr") != std::string::npos || low.find("/etc") != std::string::npos ||
          low.find("/oem") != std::string::npos || low.find("/lib") != std::string::npos ||
          low.find("/system") != std::string::npos || low.find("/boot") != std::string::npos)) ||
        low.find("/userdisk/skip_re") != std::string::npos ||
        low.find("/userdisk/openfalcon") != std::string::npos ||
        low.find("/userdisk/.openpenos_root") != std::string::npos ||
        low.find("my_bluealsa") != std::string::npos ||
        low.find("/etc/hosts") != std::string::npos) {
        out.blocked = true;
        out.category = "boot_or_sys_mutation";
        out.target = truncateStr(cmd, 120);
        out.reason = "Destructive block-device, kernel-module, boot-hook, or system mount/config mutation";
        return out;
    }

    // Check direct shell redirection or file ops targeting /oem, /usr, /etc, /boot
    if ((low.find("cp ") != std::string::npos || low.find("mv ") != std::string::npos ||
         low.find("rm ") != std::string::npos || low.find("chmod ") != std::string::npos ||
         low.find("tee ") != std::string::npos || low.find("ln ") != std::string::npos ||
         low.find(">") != std::string::npos) &&
        (low.find("/oem/") != std::string::npos || low.find("/etc/") != std::string::npos ||
         low.find("/usr/") != std::string::npos || low.find("/boot/") != std::string::npos ||
         low.find("packages.json") != std::string::npos)) {
        out.blocked = true;
        out.category = "boot_or_sys_mutation";
        out.target = truncateStr(cmd, 120);
        out.reason = "Shell command mutates protected system directory or package registry";
        return out;
    }

    return out;
}

bool checkFsMutationAllowed(const std::string &appId,
                            const std::string &dataDir,
                            const std::string &apiName,
                            const std::string &rawPath,
                            std::string &outReason,
                            bool recordIfBlocked) {
    if (rawPath.empty()) {
        outReason = "Empty filesystem mutation path";
        return false;
    }
    if (!isGuardrailEnabled()) return true;

    std::string canon = resolveRealOrNearestParent(rawPath);
    if (canon.empty() || canon[0] != '/') {
        // Non-absolute unresolved relative path: evaluate safely if not escaping
        canon = canonicalizeLexicalPath(rawPath);
    }

    static constexpr const char *kProtectedPrefixes[] = {
        "/oem", "/usr", "/etc", "/lib", "/lib64", "/bin", "/sbin", "/boot",
        "/system", "/dev", "/proc", "/sys", "/root",
        "/userdisk/openfalcon", "/userdisk/.openpenos_root",
        "/userdisk/.cache_sys", "/userdisk/skip_re",
    };

    std::string deniedReason;
    for (const char *pref : kProtectedPrefixes) {
        if (hasPathPrefix(canon, pref)) {
            deniedReason = std::string("Protected system/runtime path '") + canon + "'";
            break;
        }
    }

    if (deniedReason.empty()) {
        std::string low = toLowerAscii(canon);
        if (low.rfind("/packages.json") != std::string::npos ||
            low.rfind("/local_packages.json") != std::string::npos ||
            low.rfind("/local_packages_thirdparty.json") != std::string::npos ||
            canon == "/tmp/openfalcon-dbg.socket" ||
            canon == "/var/run/miniapp-dbg.socket" ||
            canon == "/tmp/.adb_auth_verified" ||
            canon == "/data/shota_dualkey.sh" ||
            canon == "/data/my_bluealsa") {
            deniedReason = "Protected runtime/package control file '" + canon + "'";
        }
    }

    if (deniedReason.empty() && canon[0] == '/') {
        std::string canonDataDir = dataDir.empty() ? "" : resolveRealOrNearestParent(dataDir);
        const bool inAllowedRoot =
            (!canonDataDir.empty() && hasPathPrefix(canon, canonDataDir)) ||
            hasPathPrefix(canon, "/userdata/miniapp/data/mini_app/data") ||
            hasPathPrefix(canon, "/userdisk") ||
            hasPathPrefix(canon, "/data") ||
            hasPathPrefix(canon, "/tmp") ||
            hasPathPrefix(canon, "/var/tmp");
        if (!inAllowedRoot) {
            deniedReason = "Path outside writable user/app storage roots: '" + canon + "'";
        }
    }

    if (deniedReason.empty()) return true;

    outReason = deniedReason;
    const bool enforcing = isGuardrailEnforcing();
    if (recordIfBlocked) {
        recordGuardrailEvent(appId, "fs_protected", apiName,
                             enforcing ? "blocked" : "warned", canon, deniedReason);
    }
    return !enforcing;
}

void recordGuardrailEvent(const std::string &appId,
                          const std::string &category,
                          const std::string &api,
                          const std::string &action,
                          const std::string &target,
                          const std::string &reason) {
    GuardrailToastCallback toastCopy;
    bool shouldToast = false;
    {
        std::lock_guard<std::mutex> lk(g_guardMutex);
        GuardrailEventEntry ev;
        ev.seq = g_nextGuardSeq++;
        ev.timestampMs = guardrailNowMs();
        ev.appId = appId;
        ev.category = category;
        ev.api = api;
        ev.action = action;
        ev.target = target;
        ev.reason = reason;
        if (g_guardEvents.size() >= 256) g_guardEvents.pop_front();
        g_guardEvents.push_back(std::move(ev));

        if (action == "blocked") ++g_totalBlockedCount;
        else if (action == "sanitized") ++g_totalSanitizedCount;
        else ++g_totalWarnedCount;

        if ((action == "blocked" || action == "sanitized") && g_toastCb) {
            auto key = std::make_pair(appId, category);
            if (g_toastedCategories.insert(key).second) {
                shouldToast = true;
                toastCopy = g_toastCb;
            }
        }
    }

    std::fprintf(stderr, "[OpenFalcon/Guardrail] %s app=%s cat=%s api=%s target=%s reason=%s\n",
                 action.c_str(), appId.c_str(), category.c_str(), api.c_str(),
                 target.c_str(), reason.c_str());
    if (shouldToast && toastCopy) {
        toastCopy(formatToastForCategory(category));
    }
}

int reapStrayInputGrabs(const std::string &callerReason) {
    DIR *dir = ::opendir("/proc");
    if (!dir) return 0;

    int killed = 0;
    const pid_t selfPid = ::getpid();
    struct dirent *de = nullptr;
    while ((de = ::readdir(dir)) != nullptr) {
        if (!std::isdigit(static_cast<unsigned char>(de->d_name[0]))) continue;
        char *endp = nullptr;
        long pidL = std::strtol(de->d_name, &endp, 10);
        if (!endp || *endp != '\0' || pidL <= 1) continue;
        pid_t pid = static_cast<pid_t>(pidL);
        if (pid == selfPid) continue;

        char cmdPath[64];
        std::snprintf(cmdPath, sizeof(cmdPath), "/proc/%ld/cmdline", pidL);
        std::ifstream ifs(cmdPath, std::ios::binary);
        if (!ifs.is_open()) continue;
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (raw.empty()) continue;
        for (char &ch : raw) {
            if (ch == '\0') ch = ' ';
        }
        std::string low = toLowerAscii(raw);
        const bool isHazardProc =
            (low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) ||
            low.find("shota_dualkey") != std::string::npos ||
            low.find("loli_dualkey") != std::string::npos ||
            low.find("dualkey_final.sh") != std::string::npos;
        if (isHazardProc) {
            if (::kill(pid, SIGKILL) == 0) {
                ++killed;
                recordGuardrailEvent("system", "input_grab", "reapStrayInputGrabs",
                                     "sanitized", truncateStr(raw, 120),
                                     "Killed stray evtest/dualkey process during " + callerReason);
            }
        }
    }
    ::closedir(dir);
    return killed;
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

    // Never alter behavior of pstore_license or stock Youdao hardware CModules; only inspect schema and passthrough-trace if tracing is on.
    const bool isLicenseMod = (modName == "pstore_license");
    const bool isStockHwMod = isKnownStockHardwareCModule(modName);
    const bool passthroughOnly = isLicenseMod || isStockHwMod;
    const bool shouldWrap = isExternal && (!passthroughOnly || isCModuleTraceEnabled());

    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    std::unordered_set<void *> visitedObjs;
    for (int i = 0; i < expCount; ++i) {
        JSAtom expAtom = JS_ATOM_NULL;
        JSValue expVal = JS_GetModuleExportValueAt(ctx, m, i, &expAtom);
        const char *eCStr = (expAtom != JS_ATOM_NULL) ? JS_AtomToCString(ctx, expAtom) : nullptr;
        std::string expName(eCStr ? eCStr : "");
        if (eCStr) JS_FreeCString(ctx, eCStr);
        if (expAtom != JS_ATOM_NULL) JS_FreeAtom(ctx, expAtom);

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
                        JS_SetModuleExport(ctx, m, expName.c_str(), wrapped); // consumes wrapped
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

std::string exportGuardrailSummaryJson() {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    return std::string("{\"mode\":\"") + guardrailModeName(guardrailMode()) +
           "\",\"blockedCount\":" + std::to_string(g_totalBlockedCount) +
           ",\"sanitizedCount\":" + std::to_string(g_totalSanitizedCount) +
           ",\"warnedCount\":" + std::to_string(g_totalWarnedCount) +
           ",\"eventCount\":" + std::to_string(g_guardEvents.size()) + "}";
}

std::string exportGuardrailDiagJson(size_t tail, bool clear) {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    std::string out = "{\"ret\":0,\"code\":0";
    out += ",\"mode\":\"" + std::string(guardrailModeName(guardrailMode())) + "\"";
    out += ",\"blockedCount\":" + std::to_string(g_totalBlockedCount);
    out += ",\"sanitizedCount\":" + std::to_string(g_totalSanitizedCount);
    out += ",\"warnedCount\":" + std::to_string(g_totalWarnedCount);
    out += ",\"events\":[";
    size_t start = (tail < g_guardEvents.size()) ? (g_guardEvents.size() - tail) : 0;
    for (size_t i = start; i < g_guardEvents.size(); ++i) {
        const auto &e = g_guardEvents[i];
        if (i > start) out += ",";
        out += "{\"seq\":" + std::to_string(e.seq) +
               ",\"tsMs\":" + std::to_string(e.timestampMs) +
               ",\"appId\":\"" + jsonEscape(e.appId) +
               "\",\"category\":\"" + jsonEscape(e.category) +
               "\",\"api\":\"" + jsonEscape(e.api) +
               "\",\"action\":\"" + jsonEscape(e.action) +
               "\",\"target\":\"" + jsonEscape(e.target) +
               "\",\"reason\":\"" + jsonEscape(e.reason) + "\"}";
    }
    out += "]}";
    if (clear) {
        g_guardEvents.clear();
        g_toastedCategories.clear();
    }
    return out;
}

std::string exportCModuleSchemasJson(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
    auto it = g_cmodSchemas.find(appId);
    if (it == g_cmodSchemas.end()) return "{}";
    std::string out = "{";
    bool firstMod = true;
    for (const auto &mkv : it->second) {
        if (!mkv.second.external) continue; // Keep /mod-diag concise: detail external CModules
        if (!firstMod) out += ",";
        firstMod = false;
        out += "\"" + jsonEscape(mkv.first) + "\":{";
        bool firstExp = true;
        for (const auto &ekv : mkv.second.exports) {
            if (!firstExp) out += ",";
            firstExp = false;
            out += "\"" + jsonEscape(ekv.first) + "\":\"" + jsonEscape(ekv.second) + "\"";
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
               ",\"appId\":\"" + jsonEscape(c.appId) +
               "\",\"member\":\"" + jsonEscape(c.memberPath) +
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

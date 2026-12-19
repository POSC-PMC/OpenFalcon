// SPDX-License-Identifier: MIT
#include "openfalcon/system_jsapis.h"
#include "jquick/jquick_abi.h"
#include "jquick/jquick_pkg_bridge.h"
#include "openfalcon/compat_audit.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/intent_broker.h"
#include "openfalcon/media_session.h"
#include "openfalcon/notification_center.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/posix_path_utils.h"
#include "openfalcon/sfx_mixer.h"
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
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <unordered_map>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <unistd.h>

namespace openfalcon {

namespace {

static WlCairoWindow *g_win = nullptr;
static PackageManager *g_pkg = nullptr;
static PowerManager *g_pwr = nullptr;
static SystemSessionHooks g_hooks;
static uint64_t g_imeSeq = 1;
static uint64_t g_wifiScanSeq = 1;
static uint64_t g_httpReqSeq = 1;
static std::atomic<uint64_t> g_shellReqSeq{1};
static std::mutex g_shellCancelMtx;
static std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> g_shellCancelFlags;

bool checkCallerShellPermission(JSContext *ctx, const char *permSpec, const char *apiName) {
    if (!g_hooks.checkShellPermission) return true;
    const std::string caller = JQuick::getAppid(ctx);
    return g_hooks.checkShellPermission(caller, permSpec ? permSpec : "", apiName ? apiName : "");
}

bool hasCallerShellPermissionSilent(JSContext *ctx, const char *permSpec) {
    return checkCallerShellPermission(ctx, permSpec, "");
}

std::string resolveAppLocalPath(JSContext *ctx, const std::string &p);
std::string resolveFsPath(JSContext *ctx, const std::string &p, bool forWrite = false);
std::string extractOptStrProp(JSContext *ctx, JSValueConst v, const char *prop, const std::string &def = "");
static std::string extractFsPathArg(JSContext *ctx, JSValueConst v);
static bool extractBinaryData(JSContext *ctx, JSValueConst v, const uint8_t **outPtr, size_t *outLen,
                              std::string &tmpStr, const char *&cstrToFree);
void registerAidEventListener(JSContext *ctx, const char *mapProp, int argc, JSValueConst *argv);
void unregisterAidEventListener(JSContext *ctx, const char *mapProp, int argc, JSValueConst *argv);

size_t utf8CodepointCount(const std::string &s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

JSValue makeResolvedPromise(JSContext *ctx, JSValue val) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, val);
        return promise;
    }
    JSValue ret = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, val);
    return promise;
}

JSValue makeRejectedPromise(JSContext *ctx, const std::string &msg) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    JSValue err = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, msg.c_str()));
    JSValue ret = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &err);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, err);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return promise;
}

bool mkdirRecursivePosix(const std::string &path) {
    if (path.empty()) return false;
    std::string cur;
    if (path[0] == '/') cur = "/";
    std::stringstream ss(path);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (seg.empty()) continue;
        if (!cur.empty() && cur.back() != '/') cur += '/';
        cur += seg;
        if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
            struct stat st{};
            if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                return false;
            }
        }
    }
    return true;
}

bool ensureParentDirPosix(const std::string &filePath) {
    size_t pos = filePath.find_last_of('/');
    if (pos == std::string::npos || pos == 0) return true;
    return mkdirRecursivePosix(filePath.substr(0, pos));
}

bool removeRecursivePosix(const std::string &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return ::unlink(path.c_str()) == 0;
    }
    DIR *d = ::opendir(path.c_str());
    if (!d) return false;
    bool ok = true;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (!removeRecursivePosix(path + "/" + ent->d_name)) ok = false;
    }
    ::closedir(d);
    if (::rmdir(path.c_str()) != 0) ok = false;
    return ok;
}

std::string readSysLine(const char *path, const std::string &fallback = "") {
    std::ifstream ifs(path);
    if (!ifs) return fallback;
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == '\0' || line.back() == ' ')) {
        line.pop_back();
    }
    return line.empty() ? fallback : line;
}

std::string runCmdCapture(const std::string &cmd) {
    FILE *fp = popen(cmd.c_str(), "r");
    if (!fp) return {};
    std::string out;
    char buf[512];
    while (fgets(buf, sizeof(buf), fp)) {
        out += buf;
    }
    pclose(fp);
    return out;
}

std::string readDeviceSerial() {
    return queryDeviceSerial(activeDeviceProfile().fallbackSn);
}

std::string escapeJson(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

void invokeSuccessIfPresent(JSContext *ctx, int argc, JSValueConst *argv, JSValue payload) {
    if (argc > 0 && JS_IsObject(argv[0]) && !JS_IsFunction(ctx, argv[0])) {
        JSValue suc = JS_GetPropertyStr(ctx, argv[0], "success");
        if (JS_IsFunction(ctx, suc)) {
            JSValue r = JS_Call(ctx, suc, argv[0], 1, &payload);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, suc);
        JSValue comp = JS_GetPropertyStr(ctx, argv[0], "complete");
        if (JS_IsFunction(ctx, comp)) {
            JSValue r = JS_Call(ctx, comp, argv[0], 0, nullptr);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, comp);
        if (argc > 1 && JS_IsFunction(ctx, argv[1])) {
            JSValue r = JS_Call(ctx, argv[1], JS_UNDEFINED, 1, &payload);
            JS_FreeValue(ctx, r);
        }
    } else if (argc > 0 && JS_IsFunction(ctx, argv[0])) {
        JSValue r = JS_Call(ctx, argv[0], JS_UNDEFINED, 1, &payload);
        JS_FreeValue(ctx, r);
    } else if (argc > 1 && JS_IsFunction(ctx, argv[1])) {
        JSValue r = JS_Call(ctx, argv[1], JS_UNDEFINED, 1, &payload);
        JS_FreeValue(ctx, r);
    }
}

// ======================= "global" module (Text Input / System Controls) =======================
JSValue js_global_on(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    static int32_t sNextToken = 1;
    const char *ev = nullptr;
    bool freeEv = false;
    JSValueConst fn = JS_UNDEFINED;
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        ev = "textEditFinished";
        fn = argv[0];
    } else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        ev = JS_ToCString(ctx, argv[0]);
        freeEv = true;
        fn = argv[1];
    } else {
        return JS_NewInt32(ctx, 0);
    }
    if (!ev) return JS_NewInt32(ctx, 0);

    int32_t tok = sNextToken++;
    if (sNextToken <= 0) sNextToken = 1;
    JSValue wrapped = JS_DupValue(ctx, fn);
    JS_SetPropertyStr(ctx, wrapped, "__of_tok", JS_NewInt32(ctx, tok));

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_global_evmap", JS_DupValue(ctx, map));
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
    JS_SetPropertyUint32(ctx, arr, len, wrapped);

    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    if (freeEv) JS_FreeCString(ctx, ev);
    return JS_NewInt32(ctx, tok);
}

JSValue js_global_off(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    const char *ev = nullptr;
    bool freeEv = false;
    bool clearAll = false;
    bool matchByTok = false;
    int32_t targetTok = 0;
    JSValueConst targetFn = JS_UNDEFINED;
    if (JS_IsFunction(ctx, argv[0])) {
        ev = "textEditFinished";
        targetFn = argv[0];
    } else if (argc == 1 && JS_IsNumber(argv[0])) {
        int32_t singleTok = 0;
        JS_ToInt32(ctx, &singleTok, argv[0]);
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
        if (JS_IsObject(map)) {
            JSPropertyEnum *tab = nullptr;
            uint32_t tabLen = 0;
            if (JS_GetOwnPropertyNames(ctx, &tab, &tabLen, map, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0 && tab) {
                for (uint32_t k = 0; k < tabLen; ++k) {
                    JSValue arr = JS_GetProperty(ctx, map, tab[k].atom);
                    if (JS_IsArray(ctx, arr)) {
                        JSValue nextArr = JS_NewArray(ctx);
                        uint32_t len = 0, outIdx = 0;
                        JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                        JS_ToUint32(ctx, &len, lv);
                        JS_FreeValue(ctx, lv);
                        for (uint32_t i = 0; i < len; ++i) {
                            JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                            JSValue tv = JS_GetPropertyStr(ctx, fn, "__of_tok");
                            int32_t ft = 0;
                            bool match = (JS_IsNumber(tv) && JS_ToInt32(ctx, &ft, tv) == 0 && ft == singleTok);
                            JS_FreeValue(ctx, tv);
                            if (!match) {
                                JS_SetPropertyUint32(ctx, nextArr, outIdx++, fn);
                            } else {
                                JS_FreeValue(ctx, fn);
                            }
                        }
                        JS_SetProperty(ctx, map, tab[k].atom, nextArr);
                    }
                    JS_FreeValue(ctx, arr);
                    JS_FreeAtom(ctx, tab[k].atom);
                }
                js_free(ctx, tab);
            }
        }
        JS_FreeValue(ctx, map);
        JS_FreeValue(ctx, global);
        return JS_UNDEFINED;
    } else {
        ev = JS_ToCString(ctx, argv[0]);
        freeEv = true;
        if (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) {
            clearAll = true;
        } else if (JS_IsNumber(argv[1])) {
            matchByTok = true;
            JS_ToInt32(ctx, &targetTok, argv[1]);
        } else {
            targetFn = argv[1];
        }
    }
    if (!ev) return JS_UNDEFINED;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
    if (JS_IsObject(map)) {
        if (clearAll) {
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
                    bool match = false;
                    if (matchByTok) {
                        JSValue tv = JS_GetPropertyStr(ctx, fn, "__of_tok");
                        int32_t ft = 0;
                        if (JS_IsNumber(tv) && JS_ToInt32(ctx, &ft, tv) == 0 && ft == targetTok) {
                            match = true;
                        }
                        JS_FreeValue(ctx, tv);
                    } else {
                        match = (JS_VALUE_GET_PTR(fn) == JS_VALUE_GET_PTR(targetFn));
                    }
                    if (!match) {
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
    if (freeEv) JS_FreeCString(ctx, ev);
    return JS_UNDEFINED;
}

#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
JSValue js_global_startTextEdit(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *domCheck = DomBridge::fromContext(ctx);
    if (!g_win || !domCheck || !domCheck->isForeground()) return JS_NewString(ctx, "");
    const uint64_t ctxGen = domCheck->contextGeneration();

    std::string initText;
    std::string placeholder = "输入文字...";
    int32_t maxLen = -1;
    int initialPage = 0;

    JSValue opts = JS_UNDEFINED;
    bool freeOpts = false;
    if (argc > 0) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) {
                opts = JS_ParseJSON(ctx, s, strlen(s), "<ime_opts>");
                freeOpts = true;
                JS_FreeCString(ctx, s);
            }
        } else if (JS_IsObject(argv[0])) {
            opts = argv[0];
        }
    }
    if (JS_IsObject(opts)) {
        JSValue tv = JS_GetPropertyStr(ctx, opts, "text");
        if (JS_IsString(tv)) {
            const char *s = JS_ToCString(ctx, tv);
            if (s) { initText = s; JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, tv);

        JSValue pv = JS_GetPropertyStr(ctx, opts, "placeholder");
        if (JS_IsString(pv)) {
            const char *s = JS_ToCString(ctx, pv);
            if (s) { placeholder = s; JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, pv);

        JSValue mv = JS_GetPropertyStr(ctx, opts, "maxlength");
        if (JS_IsNumber(mv)) JS_ToInt32(ctx, &maxLen, mv);
        JS_FreeValue(ctx, mv);

        JSValue caps = JS_GetPropertyStr(ctx, opts, "capsLockSwitchOn");
        if (JS_ToBool(ctx, caps) > 0) initialPage = 1;
        JS_FreeValue(ctx, caps);

        JSValue itv = JS_GetPropertyStr(ctx, opts, "inputType");
        if (JS_IsString(itv)) {
            const char *s = JS_ToCString(ctx, itv);
            if (s) {
                if (std::strcmp(s, "number") == 0 || std::strcmp(s, "digit") == 0 ||
                    std::strcmp(s, "phone") == 0 || std::strcmp(s, "tel") == 0) {
                    initialPage = 2;
                } else if (std::strcmp(s, "password") == 0 || std::strcmp(s, "ascii") == 0 ||
                           std::strcmp(s, "email") == 0 || std::strcmp(s, "url") == 0) {
                    initialPage = 3;
                }
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, itv);

        JSValue kmv = JS_GetPropertyStr(ctx, opts, "keyboardMode");
        if (JS_IsString(kmv)) {
            const char *s = JS_ToCString(ctx, kmv);
            if (s) {
                if (std::strcmp(s, "pinyin9") == 0) initialPage = 4;
                else if (std::strcmp(s, "pinyin26") == 0) initialPage = 5;
                JS_FreeCString(ctx, s);
            }
        }
        JS_FreeValue(ctx, kmv);
    }
    if (freeOpts) JS_FreeValue(ctx, opts);

    char uuidBuf[40];
    snprintf(uuidBuf, sizeof(uuidBuf), "a56a98a0-0000-4000-8000-%012llx",
             static_cast<unsigned long long>(g_imeSeq++));
    std::string uuid(uuidBuf);
    if (argc > 1 && JS_IsFunction(ctx, argv[1])) {
        JSValue gObj = JS_GetGlobalObject(ctx);
        JSValue cbMap = JS_GetPropertyStr(ctx, gObj, "__of_ime_once_cb");
        if (!JS_IsObject(cbMap)) {
            JS_FreeValue(ctx, cbMap);
            cbMap = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, gObj, "__of_ime_once_cb", JS_DupValue(ctx, cbMap));
        }
        JS_SetPropertyStr(ctx, cbMap, uuid.c_str(), JS_DupValue(ctx, argv[1]));
        JS_FreeValue(ctx, cbMap);
        JS_FreeValue(ctx, gObj);
    }
    g_win->openIme(uuid, initText, placeholder, maxLen,
        [ctx, ctxGen](const std::string &id, const std::string &finalText, bool confirmed) {
            DomBridge *dom = DomBridge::fromContext(ctx);
            if (!dom || dom->contextGeneration() != ctxGen) return;
            std::string jsonPayload =
                std::string("{\"text\":\"") + escapeJson(finalText) +
                "\",\"editConfirmed\":" + (confirmed ? "true" : "false") +
                ",\"editCanceled\":" + (confirmed ? "false" : "true") +
                ",\"cursorIndex\":" + std::to_string(utf8CodepointCount(finalText)) + "}";

            JSValue global = JS_GetGlobalObject(ctx);
            JSValue onceMap = JS_GetPropertyStr(ctx, global, "__of_ime_once_cb");
            if (JS_IsObject(onceMap)) {
                JSValue onceFn = JS_GetPropertyStr(ctx, onceMap, id.c_str());
                if (JS_IsFunction(ctx, onceFn)) {
                    JSValue cbArgs[2] = {
                        JS_NewString(ctx, id.c_str()),
                        JS_NewString(ctx, jsonPayload.c_str())
                    };
                    JSValue r = JS_Call(ctx, onceFn, global, 2, cbArgs);
                    if (JS_IsException(r)) {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                    } else {
                        JS_FreeValue(ctx, r);
                    }
                    JS_FreeValue(ctx, cbArgs[0]);
                    JS_FreeValue(ctx, cbArgs[1]);
                }
                JS_FreeValue(ctx, onceFn);
                JSAtom idAtom = JS_NewAtom(ctx, id.c_str());
                JS_DeleteProperty(ctx, onceMap, idAtom, 0);
                JS_FreeAtom(ctx, idAtom);
            }
            JS_FreeValue(ctx, onceMap);
            JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
            if (JS_IsObject(map)) {
                JSValue arr = JS_GetPropertyStr(ctx, map, "textEditFinished");
                if (JS_IsArray(ctx, arr)) {
                    uint32_t len = 0;
                    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                    JS_ToUint32(ctx, &len, lv);
                    JS_FreeValue(ctx, lv);
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                        if (JS_IsFunction(ctx, fn)) {
                            JSValue cbArgs[2] = {
                                JS_NewString(ctx, id.c_str()),
                                JS_NewString(ctx, jsonPayload.c_str())
                            };
                            JSValue r = JS_Call(ctx, fn, global, 2, cbArgs);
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

            JSValue falcon = JS_GetPropertyStr(ctx, global, "$falcon");
            if (JS_IsObject(falcon)) {
                JSValue trig = JS_GetPropertyStr(ctx, falcon, "trigger");
                if (JS_IsFunction(ctx, trig)) {
                    JSValue evObj = JS_ParseJSON(ctx, jsonPayload.c_str(), jsonPayload.size(), "<ime_ev>");
                    JSValue tArgs[2] = {JS_NewString(ctx, "textEditFinished"), evObj};
                    JSValue r = JS_Call(ctx, trig, falcon, 2, tArgs);
                    JS_FreeValue(ctx, r);
                    JS_FreeValue(ctx, tArgs[0]);
                    JS_FreeValue(ctx, tArgs[1]);
                }
                JS_FreeValue(ctx, trig);
            }
            JS_FreeValue(ctx, falcon);
            JS_FreeValue(ctx, global);

            JSContext *c1 = nullptr;
            while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &c1) > 0) {}
            dom->markWindowDirty();
        },
        initialPage,
        ctx);

    return JS_NewString(ctx, uuid.c_str());
}

JSValue js_global_closeTextEdit(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string uuid;
    if (argc > 0 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { uuid = s; JS_FreeCString(ctx, s); }
    }
    if (g_win) g_win->closeIme(uuid, false);
    return JS_TRUE;
}

JSValue js_global_getBrightness(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewInt32(ctx, g_pwr ? g_pwr->brightness() : activeDeviceProfile().hal.backlightDefault);
}

JSValue js_global_setBrightness(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int32_t lvl = activeDeviceProfile().hal.backlightDefault;
    if (argc > 0) JS_ToInt32(ctx, &lvl, argv[0]);
    if (g_pwr) g_pwr->setBrightness(lvl);
    return JS_TRUE;
}

JSValue js_global_getTopPanelShowing(JSContext *, JSValueConst, int, JSValueConst *) {
    return JS_FALSE;
}

JSValue js_global_openPowerMenu(JSContext *, JSValueConst, int, JSValueConst *) {
    if (g_win && g_pwr) {
        g_win->openPowerMenu([](PowerAction act) {
            if (g_pwr) g_pwr->executePowerAction(act);
        });
    }
    return JS_TRUE;
}

PenGripHand currentGripHand() {
    return g_win ? g_win->gripHand() : queryGripHand();
}

JSValue buildGripConfigJsObject(JSContext *ctx, PenGripHand hand) {
    const auto &prof = activeDeviceProfile();
    JSValue obj = JS_NewObject(ctx);
    const char *handStr = gripHandToString(hand);
    const char *ocrDir = ocrStitchDirectionToString(hand);
    int rotDeg = gripHandScreenRotationDeg(hand, prof.gripRightRotates180, prof.supportsLeftHandMode);
    int axisSign = static_cast<int>(gripHandToOcrStitchDirection(hand));
    JS_SetPropertyStr(ctx, obj, "gripHand", JS_NewString(ctx, handStr));
    JS_SetPropertyStr(ctx, obj, "handMode", JS_NewString(ctx, handStr));
    JS_SetPropertyStr(ctx, obj, "screenRotation", JS_NewInt32(ctx, rotDeg));
    JS_SetPropertyStr(ctx, obj, "supportsLeftHandMode", JS_NewBool(ctx, prof.supportsLeftHandMode));
    const std::string homeId = g_hooks.getHomeAppId ? g_hooks.getHomeAppId() : prof.defaultHomeAppId;
    const std::string panelId = g_hooks.getTopPanelAppId ? g_hooks.getTopPanelAppId() : prof.topPanelAppId;
    const std::string stockSetId = g_hooks.getStockSettingsAppId ? g_hooks.getStockSettingsAppId() : std::string("8080272425914438");
    const ShellConfigSnapshot sc = g_hooks.getShellConfig ? g_hooks.getShellConfig() : ShellConfigSnapshot{};
    const std::string selHome = !sc.selectedHomeAppId.empty() ? sc.selectedHomeAppId : loadShellPrefs(prof).selectedHomeAppId;
    const std::string selSysUi = !sc.selectedSysUiAppId.empty() ? sc.selectedSysUiAppId : loadShellPrefs(prof).selectedSysUiAppId;
    JS_SetPropertyStr(ctx, obj, "homeAppId", JS_NewString(ctx, homeId.c_str()));
    JS_SetPropertyStr(ctx, obj, "topPanelAppId", JS_NewString(ctx, panelId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppId", JS_NewString(ctx, selHome.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppName", JS_NewString(ctx, sc.selectedHomeAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppId", JS_NewString(ctx, selSysUi.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppName", JS_NewString(ctx, sc.selectedSysUiAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockHomeAppId", JS_NewString(ctx, prof.stockHomeAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockSettingsAppId", JS_NewString(ctx, stockSetId.c_str()));
    JS_SetPropertyStr(ctx, obj, "ocrStitchDirection", JS_NewString(ctx, ocrDir));
    JS_SetPropertyStr(ctx, obj, "ocrScanAxisSign", JS_NewInt32(ctx, axisSign));
    JS_SetPropertyStr(ctx, obj, "ocrSensorFlip180", JS_NewBool(ctx, isOcrSensorRotated180(hand, prof.gripRightRotates180, prof.supportsLeftHandMode)));
    return obj;
}

JSValue js_global_getGripHand(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, gripHandToString(currentGripHand()));
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_global_getGripConfig(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue obj = buildGripConfigJsObject(ctx, currentGripHand());
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_global_getOcrStitchDirection(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, ocrStitchDirectionToString(currentGripHand()));
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_global_setGripHand(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    PenGripHand hand = currentGripHand();
    if (argc > 0) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) {
                hand = parseGripHand(s, hand);
                JS_FreeCString(ctx, s);
            }
        } else if (JS_IsNumber(argv[0])) {
            int32_t num = 1;
            JS_ToInt32(ctx, &num, argv[0]);
            hand = (num == 0) ? PenGripHand::Left : PenGripHand::Right;
        } else if (JS_IsObject(argv[0])) {
            for (const char *k : {"gripHand", "handMode", "hand", "mode", "value"}) {
                JSValue pv = JS_GetPropertyStr(ctx, argv[0], k);
                if (JS_IsString(pv)) {
                    const char *s = JS_ToCString(ctx, pv);
                    if (s) {
                        hand = parseGripHand(s, hand);
                        JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, pv);
                    break;
                } else if (JS_IsNumber(pv)) {
                    int32_t num = 1;
                    JS_ToInt32(ctx, &num, pv);
                    hand = (num == 0) ? PenGripHand::Left : PenGripHand::Right;
                    JS_FreeValue(ctx, pv);
                    break;
                }
                JS_FreeValue(ctx, pv);
            }
        }
    }

    if (!activeDeviceProfile().supportsLeftHandMode) {
        hand = PenGripHand::Right;
    }
    DeviceHalHub::instance().setGripHand(hand);
    if (g_win) {
        g_win->setGripHand(hand);
    }

    JSValue payload = buildGripConfigJsObject(ctx, hand);
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
    if (JS_IsObject(map)) {
        JSValue arr = JS_GetPropertyStr(ctx, map, "gripHandChanged");
        if (JS_IsArray(ctx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                if (JS_IsFunction(ctx, fn)) {
                    JSValue r = JS_Call(ctx, fn, global, 1, &payload);
                    JS_FreeValue(ctx, r);
                }
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, map);

    JSValue falcon = JS_GetPropertyStr(ctx, global, "$falcon");
    if (JS_IsObject(falcon)) {
        JSValue trig = JS_GetPropertyStr(ctx, falcon, "trigger");
        if (JS_IsFunction(ctx, trig)) {
            JSValue tArgs[2] = {JS_NewString(ctx, "gripHandChanged"), JS_DupValue(ctx, payload)};
            JSValue r = JS_Call(ctx, trig, falcon, 2, tArgs);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, tArgs[0]);
            JS_FreeValue(ctx, tArgs[1]);
        }
        JS_FreeValue(ctx, trig);
    }
    JS_FreeValue(ctx, falcon);
    JS_FreeValue(ctx, global);

    invokeSuccessIfPresent(ctx, argc, argv, payload);
    JS_FreeValue(ctx, payload);
    return JS_NewString(ctx, gripHandToString(hand));
}

JSValue js_global_themeName(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewString(ctx, activeDeviceProfile().theme.c_str());
}

JSValue js_global_subThemeName(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewString(ctx, "");
}

JSValue js_global_getIsRightHandMode(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewBool(ctx, currentGripHand() == PenGripHand::Right);
}

JSValue js_global_setIsRightHandMode(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    bool isRight = true;
    if (argc > 0) {
        if (JS_IsBool(argv[0])) isRight = (JS_ToBool(ctx, argv[0]) != 0);
        else if (JS_IsNumber(argv[0])) {
            int32_t v = 1;
            JS_ToInt32(ctx, &v, argv[0]);
            isRight = (v != 0);
        }
    }
    JSValue handStr = JS_NewString(ctx, isRight ? "right" : "left");
    JSValue r = js_global_setGripHand(ctx, thisVal, 1, &handStr);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, handStr);
    JQuick::setCustomEnvBool("IsRightHandMode", isRight);
    return JS_TRUE;
}

JSValue js_global_trueStub(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_TRUE;
}

JSValue js_global_falseStub(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_FALSE;
}

bool queryDenialDesktopStatus(std::string &outVersion) {
    outVersion.clear();
    if (access("/mnt/userdisk/denial/current/run-denial-openpenos.sh", X_OK) != 0 ||
        access("/mnt/userdisk/denial/current/deniald", X_OK) != 0) {
        return false;
    }
    std::ifstream vf("/mnt/userdisk/denial/current/openpenos-release-version");
    if (vf.is_open()) {
        std::getline(vf, outVersion);
        while (!outVersion.empty() && (outVersion.back() == '\r' || outVersion.back() == '\n' || outVersion.back() == ' ')) {
            outVersion.pop_back();
        }
    }
    if (outVersion.empty()) outVersion = "0.1.x";
    return true;
}

std::string queryDefaultDesktopEnv() {
    std::ifstream fp("/userdata/cfg/sys_config.conf");
    if (!fp.is_open()) return "openfalcon";
    std::string line;
    while (std::getline(fp, line)) {
        if (line.rfind("desktop_env=", 0) == 0) {
            std::string v = line.substr(12);
            while (!v.empty() && (v.back() == '\r' || v.back() == '\n' || v.back() == ' ')) v.pop_back();
            if (v == "denial") return "denial";
            return "openfalcon";
        }
    }
    return "openfalcon";
}

bool writeDefaultDesktopEnv(const std::string &target) {
    if (target != "openfalcon" && target != "denial") return false;
    mkdir("/userdata", 0755);
    mkdir("/userdata/cfg", 0755);
    const std::string cfgPath = "/userdata/cfg/sys_config.conf";
    const std::string tmpPath = cfgPath + ".desktop.tmp";
    std::vector<std::string> lines;
    bool found = false;
    {
        std::ifstream in(cfgPath);
        std::string line;
        while (in.is_open() && std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("desktop_env=", 0) == 0) {
                lines.push_back("desktop_env=" + target);
                found = true;
            } else {
                lines.push_back(line);
            }
        }
    }
    if (!found) lines.push_back("desktop_env=" + target);
    {
        std::ofstream out(tmpPath, std::ios::trunc);
        if (!out.is_open()) return false;
        for (const auto &l : lines) out << l << "\n";
        out.flush();
        if (!out.good()) return false;
    }
    chmod(tmpPath.c_str(), 0644);
    return rename(tmpPath.c_str(), cfgPath.c_str()) == 0;
}

JSValue js_global_getDesktopInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string ver;
    bool installed = queryDenialDesktopStatus(ver);
    std::string defEnv = queryDefaultDesktopEnv();
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "current", JS_NewString(ctx, "openfalcon"));
    JS_SetPropertyStr(ctx, obj, "defaultDesktop", JS_NewString(ctx, defEnv.c_str()));
    JS_SetPropertyStr(ctx, obj, "denialInstalled", JS_NewBool(ctx, installed));
    JS_SetPropertyStr(ctx, obj, "denialVersion", JS_NewString(ctx, ver.c_str()));
    JS_SetPropertyStr(ctx, obj, "denialRoot", JS_NewString(ctx, "/mnt/userdisk/denial"));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_global_setDefaultDesktop(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string target;
    if (argc > 0) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) { target = s; JS_FreeCString(ctx, s); }
        } else if (JS_IsObject(argv[0])) {
            target = extractOptStrProp(ctx, argv[0], "desktop",
                     extractOptStrProp(ctx, argv[0], "target", ""));
        }
    }
    JSValue res = JS_NewObject(ctx);
    std::string ver;
    bool installed = queryDenialDesktopStatus(ver);
    if (target != "openfalcon" && target != "denial") {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "未知桌面类型"));
        return res;
    }
    if (target == "denial" && !installed) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "Denial 桌面尚未部署到 /mnt/userdisk/denial"));
        return res;
    }
    bool ok = writeDefaultDesktopEnv(target);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, res, "defaultDesktop", JS_NewString(ctx, target.c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, res);
    return res;
}

JSValue js_global_switchDesktop(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string target = "denial";
    bool persist = false;
    if (argc > 0) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) { target = s; JS_FreeCString(ctx, s); }
        } else if (JS_IsObject(argv[0])) {
            target = extractOptStrProp(ctx, argv[0], "desktop",
                     extractOptStrProp(ctx, argv[0], "target", "denial"));
            JSValue pv = JS_GetPropertyStr(ctx, argv[0], "persist");
            if (JS_IsBool(pv)) persist = (JS_ToBool(ctx, pv) != 0);
            JS_FreeValue(ctx, pv);
        }
    }
    if (argc > 1 && JS_IsBool(argv[1])) {
        persist = (JS_ToBool(ctx, argv[1]) != 0);
    }
    JSValue res = JS_NewObject(ctx);
    std::string ver;
    bool installed = queryDenialDesktopStatus(ver);
    if (target == "denial" && !installed) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "Denial 桌面尚未安装 (/mnt/userdisk/denial)"));
        return res;
    }
    if (target != "denial" && target != "openfalcon") {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "不支持的目标桌面"));
        return res;
    }
    if (persist) {
        writeDefaultDesktopEnv(target);
    }
    if (access("/usr/local/sbin/openpenos-desktop", X_OK) != 0) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "缺少 /usr/local/sbin/openpenos-desktop 切换器"));
        return res;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        execl("/usr/local/sbin/openpenos-desktop", "openpenos-desktop",
              "switch", target.c_str(), static_cast<char *>(nullptr));
        _exit(127);
    }
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, pid > 0));
    JS_SetPropertyStr(ctx, res, "target", JS_NewString(ctx, target.c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, res);
    return res;
}

JSValue js_sysinfo_getHandedness(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    const auto &prof = activeDeviceProfile();
    const int rot = gripHandScreenRotationDeg(currentGripHand(),
                                              prof.gripRightRotates180,
                                              prof.supportsLeftHandMode);
    return JS_NewInt32(ctx, rot != 0 ? 1 : 0);
}

JSValue js_sysinfo_setHandedness(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    bool isRight = true;
    if (argc > 0) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) {
                isRight = (parseGripHand(s, PenGripHand::Right) == PenGripHand::Right);
                JS_FreeCString(ctx, s);
            }
        } else if (JS_IsNumber(argv[0])) {
            int32_t v = 0;
            JS_ToInt32(ctx, &v, argv[0]);
            const bool wantFlip180 = (v != 0);
            const auto &prof = activeDeviceProfile();
            isRight = prof.gripRightRotates180 ? wantFlip180 : !wantFlip180;
        } else if (JS_IsBool(argv[0])) {
            isRight = (JS_ToBool(ctx, argv[0]) != 0);
        }
    }
    JSValue bval = JS_NewBool(ctx, isRight);
    JSValue r = js_global_setIsRightHandMode(ctx, thisVal, 1, &bval);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, bval);
    if (g_win) {
        setActiveWindowRotated180(g_win->isRotated180());
        g_win->markDirty();
    }
    return JS_UNDEFINED;
}

// ======================= "systemInfo" module =======================
JSValue js_sysinfo_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const auto &prof = activeDeviceProfile();
    JSValue obj = JS_NewObject(ctx);
    std::string sn = queryDeviceSerial(prof.fallbackSn);
    std::string sku = queryDeviceSku(prof.fallbackSku);
    std::string mac = queryDeviceWifiMac(prof.hal.wifiIface);
    PenGripHand grip = currentGripHand();
    int scrW = g_win ? g_win->logicalWidth() : prof.screenWidth;
    int scrH = g_win ? g_win->logicalHeight() : prof.screenHeight;
    JS_SetPropertyStr(ctx, obj, "sn", JS_NewString(ctx, sn.c_str()));
    JS_SetPropertyStr(ctx, obj, "SN", JS_NewString(ctx, sn.c_str()));
    JS_SetPropertyStr(ctx, obj, "deviceId", JS_NewString(ctx, sn.c_str()));
    JS_SetPropertyStr(ctx, obj, "uuid", JS_NewString(ctx, sn.c_str()));
    JS_SetPropertyStr(ctx, obj, "mac", JS_NewString(ctx, mac.c_str()));
    JS_SetPropertyStr(ctx, obj, "model", JS_NewString(ctx, prof.shortModel.c_str()));
    JS_SetPropertyStr(ctx, obj, "deviceName", JS_NewString(ctx, prof.deviceModel.c_str()));
    JS_SetPropertyStr(ctx, obj, "deviceType", JS_NewString(ctx, prof.deviceModel.c_str()));
    JS_SetPropertyStr(ctx, obj, "sku", JS_NewString(ctx, sku.c_str()));
    JS_SetPropertyStr(ctx, obj, "SKU", JS_NewString(ctx, sku.c_str()));
    JS_SetPropertyStr(ctx, obj, "platform", JS_NewString(ctx, prof.platformId.c_str()));
    JS_SetPropertyStr(ctx, obj, "theme", JS_NewString(ctx, prof.theme.c_str()));
    JS_SetPropertyStr(ctx, obj, "version", JS_NewString(ctx, prof.osVersion.c_str()));
    JS_SetPropertyStr(ctx, obj, "screenWidth", JS_NewInt32(ctx, scrW));
    JS_SetPropertyStr(ctx, obj, "screenHeight", JS_NewInt32(ctx, scrH));
    JS_SetPropertyStr(ctx, obj, "gripHand", JS_NewString(ctx, gripHandToString(grip)));
    JS_SetPropertyStr(ctx, obj, "handMode", JS_NewString(ctx, gripHandToString(grip)));
    JS_SetPropertyStr(ctx, obj, "screenRotation", JS_NewInt32(ctx, gripHandScreenRotationDeg(grip, prof.gripRightRotates180, prof.supportsLeftHandMode)));
    JS_SetPropertyStr(ctx, obj, "ocrStitchDirection", JS_NewString(ctx, ocrStitchDirectionToString(grip)));
    JS_SetPropertyStr(ctx, obj, "gpuAccelerated", JS_NewBool(ctx, g_win && g_win->isGpuAccelerated()));
    JS_SetPropertyStr(ctx, obj, "renderer", JS_NewString(ctx, g_win ? g_win->rendererName().c_str() : "Cairo-SHM"));
    JS_SetPropertyStr(ctx, obj, "engine", JS_NewString(ctx, "OpenFalcon"));
    JS_SetPropertyStr(ctx, obj, "apiLevel", JS_NewInt32(ctx, kOpenFalconApiLevel));
    JS_SetPropertyStr(ctx, obj, "tier", JS_NewString(ctx, runtimeDeviceTier(prof).c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_sysinfo_getSNInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, queryDeviceSerial(activeDeviceProfile().fallbackSn).c_str());
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_sysinfo_getSKU(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, queryDeviceSku(activeDeviceProfile().fallbackSku).c_str());
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_sysinfo_getMacInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, queryDeviceWifiMac(activeDeviceProfile().hal.wifiIface).c_str());
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_sysinfo_getVersion(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, activeDeviceProfile().osVersion.c_str());
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_sysinfo_getDeviceName(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue v = JS_NewString(ctx, activeDeviceProfile().deviceModel.c_str());
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_sysinfo_getSystemTime(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::time_t now = std::time(nullptr);
    struct tm lt{};
    localtime_r(&now, &lt);
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    JSValue v = JS_NewString(ctx, buf);
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

JSValue js_sysinfo_getAvailableSpace(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    struct statvfs vfs{};
    int64_t avail = 0;
    if (statvfs("/userdisk", &vfs) == 0 || statvfs("/", &vfs) == 0) {
        avail = static_cast<int64_t>(vfs.f_bavail) * static_cast<int64_t>(vfs.f_frsize);
    }
    JSValue v = JS_NewInt64(ctx, avail);
    invokeSuccessIfPresent(ctx, argc, argv, v);
    return v;
}

// ======================= "batteryInfo" module =======================
JSValue js_battery_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const auto &hal = activeDeviceProfile().hal;
    std::string capStr;
    std::string status;
    for (const auto &bp : hal.batteryPaths) {
        if (bp.empty()) continue;
        if (capStr.empty()) capStr = readSysLine((bp + "/capacity").c_str(), "");
        if (status.empty()) status = readSysLine((bp + "/status").c_str(), "");
        if (!capStr.empty() && !status.empty()) break;
    }
    if (capStr.empty()) capStr = "100";
    if (status.empty()) status = "Discharging";
    int cap = std::atoi(capStr.c_str());
    bool charging = (status == "Charging" || status == "Full");

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "level", JS_NewInt32(ctx, std::clamp(cap, 0, 100)));
    JS_SetPropertyStr(ctx, obj, "capacity", JS_NewInt32(ctx, std::clamp(cap, 0, 100)));
    JS_SetPropertyStr(ctx, obj, "charging", JS_NewBool(ctx, charging));
    JS_SetPropertyStr(ctx, obj, "isCharging", JS_NewBool(ctx, charging));
    JS_SetPropertyStr(ctx, obj, "status", JS_NewString(ctx, status.c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

// ======================= "volume" & "soundPlayer" modules =======================
// Codec volume mapping driven by HardwareHalConfig (supports RK817 dB register curve & linear ALSA %)
int codecRawToPercent(int raw, const HardwareHalConfig &hal) {
    if (raw <= 0) return 0;
    if (hal.volumeCurve == VolumeCurveKind::LinearPercent) {
        int hi = std::max(1, hal.volumeRawMax);
        return std::clamp((raw * 100 + hi / 2) / hi, 1, 100);
    }
    int rMin = std::max(1, hal.volumeRawMin);
    int rMax = std::max(rMin + 1, hal.volumeRawMax);
    int span = rMax - rMin;
    if (raw < rMin) return std::clamp((raw * 10 + rMin / 2) / rMin, 1, 10);
    int clamped = std::min(raw, rMax);
    return std::clamp(1 + ((clamped - rMin) * 99 + span / 2) / span, 1, 100);
}

int percentToCodecRaw(int pct, const HardwareHalConfig &hal) {
    pct = std::clamp(pct, 0, 100);
    if (pct == 0) return 0;
    if (hal.volumeCurve == VolumeCurveKind::LinearPercent) {
        return (pct * std::max(1, hal.volumeRawMax) + 50) / 100;
    }
    int rMin = std::max(1, hal.volumeRawMin);
    int span = std::max(1, hal.volumeRawMax - rMin);
    return rMin + ((pct - 1) * span + 49) / 99;
}

std::string sanitizeAlsaToken(const std::string &in) {
    std::string out;
    for (char c : in) {
        if (c != '\'' && c != '"' && c != '`' && c != '$') out.push_back(c);
    }
    return out;
}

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

// ======================= "wifi" module =======================
struct WifiScanEntry {
    std::string ssid;
    std::string bssid;
    int rssi = -100;
    int freq = 0;
    std::string flags;
    std::string security; // "OPEN", "PSK", "EAP"
    bool secure = false;
};

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string unescapeWpaString(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 1 < in.size()) {
            char n = in[i + 1];
            if (n == 'x' && i + 3 < in.size()) {
                int hi = hexNibble(in[i + 2]);
                int lo = hexNibble(in[i + 3]);
                if (hi >= 0 && lo >= 0) {
                    char byte = static_cast<char>((hi << 4) | lo);
                    if (byte != '\0') out.push_back(byte);
                    i += 3;
                    continue;
                }
            } else if (n == '\\' || n == '"' || n == '\'') {
                out.push_back(n);
                ++i;
                continue;
            } else if (n == 't') {
                out.push_back('\t');
                ++i;
                continue;
            } else if (n == 'n') {
                out.push_back('\n');
                ++i;
                continue;
            }
        }
        if (in[i] != '\r' && in[i] != '\n' && in[i] != '\0') {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::string toHexAscii(const std::string &in) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        out.push_back(kHex[(c >> 4) & 0xF]);
        out.push_back(kHex[c & 0xF]);
    }
    return out;
}

std::string shellQuoteWpaDoubleQuoted(const std::string &val) {
    // Produces single-quoted shell arg wrapping a wpa_cli double-quoted string: '"..."'
    std::string inner = "\"";
    for (char c : val) {
        if (c == '\\' || c == '"') inner.push_back('\\');
        inner.push_back(c);
    }
    inner.push_back('"');
    std::string sh = "'";
    for (char c : inner) {
        if (c == '\'') sh += "'\\''";
        else sh.push_back(c);
    }
    sh.push_back('\'');
    return sh;
}

std::string configuredWifiIface() {
    std::string raw = activeDeviceProfile().hal.wifiIface;
    std::string out;
    for (char c : raw) {
        if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        }
    }
    return out.empty() ? "wlan0" : out;
}

std::vector<WifiScanEntry> collectWifiScanEntries() {
    const std::string iface = configuredWifiIface();
    std::string raw = runCmdCapture("wpa_cli -i " + iface + " scan_results 2>/dev/null");
    std::istringstream iss(raw);
    std::string ln;
    bool first = true;
    std::unordered_map<std::string, size_t> bySsid;
    std::vector<WifiScanEntry> list;

    while (std::getline(iss, ln)) {
        if (first) { first = false; continue; } // header row
        // bssid \t freq \t signal \t flags \t ssid
        std::vector<std::string> cols;
        size_t pos = 0;
        for (int c = 0; c < 4; ++c) {
            size_t tab = ln.find('\t', pos);
            if (tab == std::string::npos) break;
            cols.push_back(ln.substr(pos, tab - pos));
            pos = tab + 1;
        }
        if (cols.size() != 4 || pos > ln.size()) continue;
        std::string ssid = unescapeWpaString(ln.substr(pos));
        bool nonSpace = false;
        for (unsigned char ch : ssid) {
            if (ch > 0x20) { nonSpace = true; break; }
        }
        if (!nonSpace) continue;

        WifiScanEntry e;
        e.bssid = cols[0];
        e.freq = std::atoi(cols[1].c_str());
        e.rssi = std::atoi(cols[2].c_str());
        e.flags = cols[3];
        e.ssid = ssid;
        if (e.flags.find("EAP") != std::string::npos) {
            e.security = "EAP";
            e.secure = true;
        } else if (e.flags.find("WPA") != std::string::npos ||
                   e.flags.find("SAE") != std::string::npos ||
                   e.flags.find("WEP") != std::string::npos) {
            e.security = "PSK";
            e.secure = true;
        } else {
            e.security = "OPEN";
            e.secure = false;
        }

        auto it = bySsid.find(e.ssid);
        if (it == bySsid.end()) {
            bySsid[e.ssid] = list.size();
            list.push_back(std::move(e));
        } else if (e.rssi > list[it->second].rssi) {
            list[it->second] = std::move(e);
        }
    }

    std::sort(list.begin(), list.end(), [](const WifiScanEntry &a, const WifiScanEntry &b) {
        return a.rssi > b.rssi;
    });
    return list;
}

JSValue buildWifiScanJsArray(JSContext *ctx, const std::vector<WifiScanEntry> &entries) {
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

std::string queryWlanIpv4() {
    const std::string iface = configuredWifiIface();
    std::string out = runCmdCapture("ip -4 -o addr show dev " + iface + " 2>/dev/null");
    size_t pos = out.find("inet ");
    if (pos == std::string::npos) return {};
    pos += 5;
    size_t slash = out.find('/', pos);
    size_t sp = out.find(' ', pos);
    size_t end = std::min(slash, sp);
    return (end == std::string::npos) ? out.substr(pos) : out.substr(pos, end - pos);
}

JSValue js_wifi_status(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string iface = configuredWifiIface();
    std::string st = runCmdCapture("wpa_cli -i " + iface + " status 2>/dev/null");
    std::string ssid, state = "DISCONNECTED", ip;
    std::istringstream iss(st);
    std::string ln;
    while (std::getline(iss, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        if (ln.rfind("ssid=", 0) == 0) ssid = unescapeWpaString(ln.substr(5));
        else if (ln.rfind("wpa_state=", 0) == 0) state = ln.substr(10);
        else if (ln.rfind("ip_address=", 0) == 0) ip = ln.substr(11);
    }
    if (ip.empty()) {
        ip = queryWlanIpv4();
    }
    bool connected = (state == "COMPLETED");
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "connected", JS_NewBool(ctx, connected));
    JS_SetPropertyStr(ctx, obj, "state", JS_NewString(ctx, state.c_str()));
    JS_SetPropertyStr(ctx, obj, "ssid", JS_NewString(ctx, ssid.c_str()));
    JS_SetPropertyStr(ctx, obj, "ip", JS_NewString(ctx, ip.c_str()));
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

    JQuick::sp<JQuick::Looper> looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (hasAsyncCb && looper.get()) {
        uint64_t reqId = g_wifiScanSeq++;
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

        std::string iface = configuredWifiIface();
        std::thread([looper, ctx, key, iface]() {
            (void)system(("ip link set " + iface + " up >/dev/null 2>&1").c_str());
            (void)system(("wpa_cli -i " + iface + " scan >/dev/null 2>&1").c_str());
            // RTL8723DS 2.4GHz full-channel scan takes ~1.5s-2.2s
            std::this_thread::sleep_for(std::chrono::milliseconds(1700));
            auto results = collectWifiScanEntries();
            if (results.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(900));
                results = collectWifiScanEntries();
            }

            class WifiScanDoneTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                std::string mKey;
                std::vector<WifiScanEntry> mEntries;
                WifiScanDoneTask(JSContext *c, std::string k, std::vector<WifiScanEntry> &&ents)
                    : mCtx(c), mKey(std::move(k)), mEntries(std::move(ents)) {}
                void run() override {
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
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                    dom->markWindowDirty();
                }
            };
            looper->enqueueAt(new WifiScanDoneTask(ctx, key, std::move(results)),
                              jquick_get_current_time(), 0);
        }).detach();

        return JS_TRUE;
    }

    // Synchronous fallback when called as `const list = wifi.scan()`
    const std::string iface = configuredWifiIface();
    (void)system(("ip link set " + iface + " up >/dev/null 2>&1").c_str());
    (void)system(("wpa_cli -i " + iface + " scan >/dev/null 2>&1").c_str());
    auto entries = collectWifiScanEntries();
    if (entries.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1600));
        entries = collectWifiScanEntries();
    }
    JSValue arr = buildWifiScanJsArray(ctx, entries);
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

int findOrCreateWpaNetworkId(const std::string &targetSsid) {
    const std::string iface = configuredWifiIface();
    std::string raw = runCmdCapture("wpa_cli -i " + iface + " list_networks 2>/dev/null");
    std::istringstream iss(raw);
    std::string ln;
    bool first = true;
    while (std::getline(iss, ln)) {
        if (first) { first = false; continue; }
        size_t t1 = ln.find('\t');
        if (t1 == std::string::npos) continue;
        size_t t2 = ln.find('\t', t1 + 1);
        std::string idStr = ln.substr(0, t1);
        std::string ssid = unescapeWpaString(
            t2 == std::string::npos ? ln.substr(t1 + 1) : ln.substr(t1 + 1, t2 - t1 - 1));
        if (ssid == targetSsid && !idStr.empty()) {
            return std::atoi(idStr.c_str());
        }
    }
    std::string netId = runCmdCapture("wpa_cli -i " + iface + " add_network 2>/dev/null");
    return netId.empty() ? -1 : std::atoi(netId.c_str());
}

JSValue js_wifi_connect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string ssid, psk, security, identity;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { ssid = s; JS_FreeCString(ctx, s); }
        if (argc >= 2 && JS_IsString(argv[1])) {
            const char *p = JS_ToCString(ctx, argv[1]);
            if (p) { psk = p; JS_FreeCString(ctx, p); }
        }
        if (argc >= 3 && JS_IsString(argv[2])) {
            const char *sec = JS_ToCString(ctx, argv[2]);
            if (sec) { security = sec; JS_FreeCString(ctx, sec); }
        }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        auto getStrProp = [&](const char *k) -> std::string {
            JSValue v = JS_GetPropertyStr(ctx, argv[0], k);
            std::string res;
            if (JS_IsString(v)) {
                const char *cs = JS_ToCString(ctx, v);
                if (cs) { res = cs; JS_FreeCString(ctx, cs); }
            }
            JS_FreeValue(ctx, v);
            return res;
        };
        ssid = getStrProp("ssid");
        psk = getStrProp("password");
        security = getStrProp("security");
        identity = getStrProp("identity");
    }
    if (ssid.empty()) return JS_FALSE;

    int nid = findOrCreateWpaNetworkId(ssid);
    if (nid < 0) return JS_FALSE;

    const std::string iface = configuredWifiIface();
    const std::string wpaSet = "wpa_cli -i " + iface + " set_network " + std::to_string(nid) + " ";
    std::string hexSsid = toHexAscii(ssid);
    (void)system((wpaSet + "ssid " + hexSsid + " >/dev/null 2>&1").c_str());
    (void)system((wpaSet + "scan_ssid 1 >/dev/null 2>&1").c_str());

    if (security == "EAP") {
        // Support "username:password" shorthand if identity was not passed separately
        if (identity.empty()) {
            size_t col = psk.find(':');
            if (col != std::string::npos) {
                identity = psk.substr(0, col);
                psk = psk.substr(col + 1);
            }
        }
        (void)system((wpaSet + "key_mgmt WPA-EAP >/dev/null 2>&1").c_str());
        (void)system((wpaSet + "eap PEAP >/dev/null 2>&1").c_str());
        (void)system((wpaSet + "phase2 '\"auth=MSCHAPV2\"' >/dev/null 2>&1").c_str());
        if (!identity.empty()) {
            (void)system((wpaSet + "identity " + shellQuoteWpaDoubleQuoted(identity) + " >/dev/null 2>&1").c_str());
        }
        if (!psk.empty()) {
            (void)system((wpaSet + "password " + shellQuoteWpaDoubleQuoted(psk) + " >/dev/null 2>&1").c_str());
        }
    } else if (security == "OPEN" || psk.empty()) {
        (void)system((wpaSet + "key_mgmt NONE >/dev/null 2>&1").c_str());
    } else {
        (void)system((wpaSet + "key_mgmt WPA-PSK >/dev/null 2>&1").c_str());
        (void)system((wpaSet + "psk " + shellQuoteWpaDoubleQuoted(psk) + " >/dev/null 2>&1").c_str());
    }

    std::string applyCmd =
        "(wpa_cli -i " + iface + " enable_network " + std::to_string(nid) +
        " && wpa_cli -i " + iface + " select_network " + std::to_string(nid) +
        " && wpa_cli -i " + iface + " save_config" +
        " && networkctl reconfigure " + iface + ") >/dev/null 2>&1 &";
    (void)system(applyCmd.c_str());
    invokeSuccessIfPresent(ctx, argc, argv, JS_TRUE);
    return JS_TRUE;
}

JSValue js_wifi_disconnect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string iface = configuredWifiIface();
    (void)system(("wpa_cli -i " + iface + " disconnect >/dev/null 2>&1 &").c_str());
    invokeSuccessIfPresent(ctx, argc, argv, JS_TRUE);
    return JS_TRUE;
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

// ======================= "http" / "$http" / "fetch" module =======================
static std::mutex g_httpCancelMutex;
static std::unordered_map<std::string, std::shared_ptr<std::atomic<bool>>> g_httpCancelFlags;

static std::shared_ptr<std::atomic<bool>> registerHttpCancelFlag(const std::string &reqId) {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lk(g_httpCancelMutex);
    g_httpCancelFlags[reqId] = flag;
    return flag;
}

static void unregisterHttpCancelFlag(const std::string &reqId) {
    std::lock_guard<std::mutex> lk(g_httpCancelMutex);
    g_httpCancelFlags.erase(reqId);
}

static bool abortHttpRequestById(const std::string &reqId) {
    std::shared_ptr<std::atomic<bool>> flag;
    {
        std::lock_guard<std::mutex> lk(g_httpCancelMutex);
        auto it = g_httpCancelFlags.find(reqId);
        if (it == g_httpCancelFlags.end()) return false;
        flag = it->second;
    }
    if (flag) {
        flag->store(true, std::memory_order_release);
        return true;
    }
    return false;
}

struct ScopedHttpCancelGuard {
    std::string reqId;
    ~ScopedHttpCancelGuard() {
        if (!reqId.empty()) unregisterHttpCancelFlag(reqId);
    }
};

struct HttpRequestSpec {
    std::string url;
    std::string method = "GET";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    long timeoutMs = 12000;
    long connectTimeoutMs = 6000;
    long idleTimeoutSec = 0;
    size_t maxBytes = 8 * 1024 * 1024;
    bool parseJsonData = false;
    bool responseBinary = false;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct HttpResponseData {
    bool netOk = false;
    bool aborted = false;
    int statusCode = 0;
    std::string body;
    std::string errorMsg;
    std::vector<std::pair<std::string, std::string>> headers;
};

class HttpCurlApi {
public:
    static HttpCurlApi &instance() {
        static HttpCurlApi inst;
        return inst;
    }

    bool ready() const { return mReady; }
    bool supportsWebSocket() const { return mReady && mEasySend && mEasyRecv; }

    void *easyInit() const { return mEasyInit ? mEasyInit() : nullptr; }
    int easySetoptRaw(void *curl, int opt, long v) const { return mEasySetopt ? mEasySetopt(curl, opt, v) : -1; }
    int easySetoptPtr(void *curl, int opt, const void *p) const { return mEasySetopt ? mEasySetopt(curl, opt, p) : -1; }
    int easyPerform(void *curl) const { return mEasyPerform ? mEasyPerform(curl) : -1; }
    int easyGetinfoLong(void *curl, int info, long *out) const { return mEasyGetinfo ? mEasyGetinfo(curl, info, out) : -1; }
    int easyGetinfoSocket(void *curl, int info, int *out) const {
        if (!mEasyGetinfo || !out) return -1;
        return mEasyGetinfo(curl, info, out);
    }
    int easySend(void *curl, const void *buf, size_t len, size_t *sent) const {
        return mEasySend ? mEasySend(curl, buf, len, sent) : -1;
    }
    int easyRecv(void *curl, void *buf, size_t len, size_t *recvd) const {
        return mEasyRecv ? mEasyRecv(curl, buf, len, recvd) : -1;
    }
    void easyCleanup(void *curl) const { if (mEasyCleanup && curl) mEasyCleanup(curl); }
    const char *easyStrerror(int rc) const { return mEasyStrerror ? mEasyStrerror(rc) : "curl error"; }
    void *slistAppend(void *l, const char *s) const { return mSlistAppend ? mSlistAppend(l, s) : nullptr; }
    void slistFreeAll(void *l) const { if (mSlistFreeAll && l) mSlistFreeAll(l); }

    HttpResponseData perform(const HttpRequestSpec &req) {
        if (!mReady) return performCliFallback(req);

        HttpResponseData out;
        void *curl = mEasyInit();
        if (!curl) {
            out.errorMsg = "curl_easy_init failed";
            return out;
        }

        void *slist = nullptr;
        for (const auto &kv : req.headers) {
            if (kv.first.empty()) continue;
            std::string line = kv.first + ": " + kv.second;
            slist = mSlistAppend(slist, line.c_str());
        }

        struct WriteState {
            std::string *buf = nullptr;
            size_t maxBytes = 8 * 1024 * 1024;
            std::atomic<bool> *cancelFlag = nullptr;
        } writeState{&out.body, req.maxBytes > 0 ? req.maxBytes : (16u * 1024u * 1024u), req.cancelFlag.get()};

        mEasySetopt(curl, 10002 /*CURLOPT_URL*/, req.url.c_str());
        mEasySetopt(curl, 52 /*CURLOPT_FOLLOWLOCATION*/, 1L);
        mEasySetopt(curl, 68 /*CURLOPT_MAXREDIRS*/, 5L);
        mEasySetopt(curl, 99 /*CURLOPT_NOSIGNAL*/, 1L);
        mEasySetopt(curl, 156 /*CURLOPT_CONNECTTIMEOUT_MS*/,
                    req.connectTimeoutMs > 0 ? req.connectTimeoutMs : std::min<long>(req.timeoutMs, 6000L));
        mEasySetopt(curl, 155 /*CURLOPT_TIMEOUT_MS*/, req.timeoutMs);
        mEasySetopt(curl, 10018 /*CURLOPT_USERAGENT*/, "OpenFalcon/1.0 (Linux; aarch64; X3S)");
        mEasySetopt(curl, 10102 /*CURLOPT_ACCEPT_ENCODING*/, "");
        if (slist) {
            mEasySetopt(curl, 10023 /*CURLOPT_HTTPHEADER*/, slist);
        }
        if (req.method != "GET") {
            mEasySetopt(curl, 10036 /*CURLOPT_CUSTOMREQUEST*/, req.method.c_str());
        }
        if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH") {
            mEasySetopt(curl, 10015 /*CURLOPT_POSTFIELDS*/, req.body.data());
            mEasySetopt(curl, 60 /*CURLOPT_POSTFIELDSIZE*/, static_cast<long>(req.body.size()));
        }

        mEasySetopt(curl, 20011 /*CURLOPT_WRITEFUNCTION*/, &HttpCurlApi::writeBodyCb);
        mEasySetopt(curl, 10001 /*CURLOPT_WRITEDATA*/, &writeState);
        mEasySetopt(curl, 20079 /*CURLOPT_HEADERFUNCTION*/, &HttpCurlApi::writeHeaderCb);
        mEasySetopt(curl, 10029 /*CURLOPT_HEADERDATA*/, &out.headers);
        if (req.cancelFlag) {
            mEasySetopt(curl, 43 /*CURLOPT_NOPROGRESS*/, 0L);
            mEasySetopt(curl, 20056 /*CURLOPT_PROGRESSFUNCTION*/, &HttpCurlApi::progressAbortCb);
            mEasySetopt(curl, 10057 /*CURLOPT_PROGRESSDATA*/, req.cancelFlag.get());
        }

        int rc = mEasyPerform(curl);
        long httpCode = 0;
        mEasyGetinfo(curl, 0x200002 /*CURLINFO_RESPONSE_CODE*/, &httpCode);
        if (slist) mSlistFreeAll(slist);
        mEasyCleanup(curl);

        out.statusCode = static_cast<int>(httpCode);
        if (req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire)) {
            out.netOk = false;
            out.aborted = true;
            out.errorMsg = "aborted";
        } else if (rc == 0) {
            out.netOk = true;
        } else {
            out.netOk = false;
            const char *es = mEasyStrerror ? mEasyStrerror(rc) : nullptr;
            out.errorMsg = es ? es : ("curl error " + std::to_string(rc));
        }
        return out;
    }

    using StreamHeadersFn = std::function<void(int statusCode, const std::vector<std::pair<std::string, std::string>> &headers)>;
    using StreamChunkFn = std::function<bool(const char *data, size_t len, double dltotal, double dlnow)>;

    HttpResponseData performStream(const HttpRequestSpec &req,
                                   const StreamHeadersFn &onHeaders,
                                   const StreamChunkFn &onChunk) {
        HttpResponseData out;
        if (!mReady) {
            HttpResponseData fb = performCliFallback(req);
            if (fb.netOk) {
                if (onHeaders) onHeaders(fb.statusCode, fb.headers);
                if (onChunk && !fb.body.empty()) (void)onChunk(fb.body.data(), fb.body.size(), fb.body.size(), fb.body.size());
                fb.body.clear();
            }
            return fb;
        }

        void *curl = mEasyInit();
        if (!curl) {
            out.errorMsg = "curl_easy_init failed";
            return out;
        }

        void *slist = nullptr;
        for (const auto &kv : req.headers) {
            if (kv.first.empty()) continue;
            std::string line = kv.first + ": " + kv.second;
            slist = mSlistAppend(slist, line.c_str());
        }

        struct StreamState {
            void *curl = nullptr;
            EasyGetinfoFn getinfo = nullptr;
            std::vector<std::pair<std::string, std::string>> headers;
            int statusCode = 0;
            bool headersEmitted = false;
            size_t totalBytes = 0;
            size_t maxBytes = 0;
            double contentLength = -1.0;
            std::atomic<bool> *cancelFlag = nullptr;
            StreamHeadersFn onHeaders;
            StreamChunkFn onChunk;
            bool chunkCallbackFailed = false;
        };
        StreamState st;
        st.curl = curl;
        st.getinfo = mEasyGetinfo;
        st.maxBytes = req.maxBytes;
        st.cancelFlag = req.cancelFlag.get();
        st.onHeaders = onHeaders;
        st.onChunk = onChunk;

        auto streamHdrCb = +[](char *ptr, size_t size, size_t nmemb, void *userdata) -> size_t {
            size_t total = size * nmemb;
            auto *s = static_cast<StreamState *>(userdata);
            if (s->cancelFlag && s->cancelFlag->load(std::memory_order_acquire)) return 0;
            std::string line(ptr, total);
            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
            if (line.rfind("HTTP/", 0) == 0) {
                s->headers.clear();
                s->statusCode = 0;
                s->contentLength = -1.0;
                size_t sp = line.find(' ');
                if (sp != std::string::npos) {
                    s->statusCode = std::atoi(line.c_str() + sp + 1);
                }
                return total;
            }
            if (line.empty()) {
                if (!s->headersEmitted && s->statusCode >= 200 && !(s->statusCode >= 300 && s->statusCode < 400)) {
                    s->headersEmitted = true;
                    if (s->onHeaders) s->onHeaders(s->statusCode, s->headers);
                }
                return total;
            }
            size_t colon = line.find(':');
            if (colon != std::string::npos && colon > 0) {
                std::string k = line.substr(0, colon);
                std::string v = line.substr(colon + 1);
                size_t b = 0;
                while (b < v.size() && (v[b] == ' ' || v[b] == '\t')) ++b;
                v.erase(0, b);
                std::string low = k;
                for (char &ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (low == "content-length") {
                    s->contentLength = std::strtod(v.c_str(), nullptr);
                }
                s->headers.emplace_back(std::move(k), std::move(v));
            }
            return total;
        };

        auto streamBodyCb = +[](char *ptr, size_t size, size_t nmemb, void *userdata) -> size_t {
            size_t total = size * nmemb;
            auto *s = static_cast<StreamState *>(userdata);
            if (s->cancelFlag && s->cancelFlag->load(std::memory_order_acquire)) return 0;
            if (!s->headersEmitted) {
                long code = 0;
                if (s->getinfo) s->getinfo(s->curl, 0x200002 /*CURLINFO_RESPONSE_CODE*/, &code);
                s->statusCode = static_cast<int>(code);
                s->headersEmitted = true;
                if (s->onHeaders) s->onHeaders(s->statusCode, s->headers);
            }
            if (s->maxBytes > 0 && s->totalBytes + total > s->maxBytes) {
                s->chunkCallbackFailed = true;
                return 0;
            }
            s->totalBytes += total;
            if (s->onChunk && total > 0) {
                if (!s->onChunk(ptr, total, s->contentLength, static_cast<double>(s->totalBytes))) {
                    s->chunkCallbackFailed = true;
                    return 0;
                }
            }
            return total;
        };

        mEasySetopt(curl, 10002 /*CURLOPT_URL*/, req.url.c_str());
        mEasySetopt(curl, 52 /*CURLOPT_FOLLOWLOCATION*/, 1L);
        mEasySetopt(curl, 68 /*CURLOPT_MAXREDIRS*/, 5L);
        mEasySetopt(curl, 99 /*CURLOPT_NOSIGNAL*/, 1L);
        mEasySetopt(curl, 156 /*CURLOPT_CONNECTTIMEOUT_MS*/,
                    req.connectTimeoutMs > 0 ? req.connectTimeoutMs : 10000L);
        mEasySetopt(curl, 155 /*CURLOPT_TIMEOUT_MS*/, req.timeoutMs);
        if (req.idleTimeoutSec > 0) {
            mEasySetopt(curl, 19 /*CURLOPT_LOW_SPEED_LIMIT*/, 1L);
            mEasySetopt(curl, 20 /*CURLOPT_LOW_SPEED_TIME*/, req.idleTimeoutSec);
        }
        mEasySetopt(curl, 10018 /*CURLOPT_USERAGENT*/, "OpenFalcon/1.0 (Linux; aarch64; X3S)");
        mEasySetopt(curl, 10102 /*CURLOPT_ACCEPT_ENCODING*/, "");
        if (slist) {
            mEasySetopt(curl, 10023 /*CURLOPT_HTTPHEADER*/, slist);
        }
        if (req.method != "GET") {
            mEasySetopt(curl, 10036 /*CURLOPT_CUSTOMREQUEST*/, req.method.c_str());
        }
        if (!req.body.empty() || req.method == "POST" || req.method == "PUT" || req.method == "PATCH") {
            mEasySetopt(curl, 10015 /*CURLOPT_POSTFIELDS*/, req.body.data());
            mEasySetopt(curl, 60 /*CURLOPT_POSTFIELDSIZE*/, static_cast<long>(req.body.size()));
        }

        mEasySetopt(curl, 20011 /*CURLOPT_WRITEFUNCTION*/, static_cast<size_t(*)(char*,size_t,size_t,void*)>(streamBodyCb));
        mEasySetopt(curl, 10001 /*CURLOPT_WRITEDATA*/, &st);
        mEasySetopt(curl, 20079 /*CURLOPT_HEADERFUNCTION*/, static_cast<size_t(*)(char*,size_t,size_t,void*)>(streamHdrCb));
        mEasySetopt(curl, 10029 /*CURLOPT_HEADERDATA*/, &st);
        if (req.cancelFlag) {
            mEasySetopt(curl, 43 /*CURLOPT_NOPROGRESS*/, 0L);
            mEasySetopt(curl, 20056 /*CURLOPT_PROGRESSFUNCTION*/, &HttpCurlApi::progressAbortCb);
            mEasySetopt(curl, 10057 /*CURLOPT_PROGRESSDATA*/, req.cancelFlag.get());
        }

        int rc = mEasyPerform(curl);
        long httpCode = 0;
        mEasyGetinfo(curl, 0x200002 /*CURLINFO_RESPONSE_CODE*/, &httpCode);
        if (slist) mSlistFreeAll(slist);
        mEasyCleanup(curl);

        out.statusCode = static_cast<int>(httpCode != 0 ? httpCode : st.statusCode);
        out.headers = std::move(st.headers);
        if (!st.headersEmitted && rc == 0 && !(req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire))) {
            st.headersEmitted = true;
            if (onHeaders) onHeaders(out.statusCode, out.headers);
        }

        if (req.cancelFlag && req.cancelFlag->load(std::memory_order_acquire)) {
            out.netOk = false;
            out.aborted = true;
            out.errorMsg = "aborted";
        } else if (rc == 0 && !st.chunkCallbackFailed) {
            out.netOk = true;
        } else {
            out.netOk = false;
            const char *es = mEasyStrerror ? mEasyStrerror(rc) : nullptr;
            out.errorMsg = st.chunkCallbackFailed ? "stream write limit or handler error"
                                                  : (es ? es : ("curl error " + std::to_string(rc)));
        }
        return out;
    }

private:
    using EasyInitFn = void *(*)();
    using EasySetoptFn = int (*)(void *, int, ...);
    using EasyPerformFn = int (*)(void *);
    using EasyGetinfoFn = int (*)(void *, int, ...);
    using EasyCleanupFn = void (*)(void *);
    using EasyStrerrorFn = const char *(*)(int);
    using EasySendFn = int (*)(void *, const void *, size_t, size_t *);
    using EasyRecvFn = int (*)(void *, void *, size_t, size_t *);
    using SlistAppendFn = void *(*)(void *, const char *);
    using SlistFreeAllFn = void (*)(void *);

    EasyInitFn mEasyInit = nullptr;
    EasySetoptFn mEasySetopt = nullptr;
    EasyPerformFn mEasyPerform = nullptr;
    EasyGetinfoFn mEasyGetinfo = nullptr;
    EasyCleanupFn mEasyCleanup = nullptr;
    EasyStrerrorFn mEasyStrerror = nullptr;
    EasySendFn mEasySend = nullptr;
    EasyRecvFn mEasyRecv = nullptr;
    SlistAppendFn mSlistAppend = nullptr;
    SlistFreeAllFn mSlistFreeAll = nullptr;
    bool mReady = false;

    HttpCurlApi() {
        void *h = RTLD_DEFAULT;
        if (!dlsym(h, "curl_easy_init")) {
            h = dlopen("libcurl.so.4", RTLD_LAZY | RTLD_GLOBAL);
        }
        if (!h) return;
        mEasyInit = reinterpret_cast<EasyInitFn>(dlsym(h, "curl_easy_init"));
        mEasySetopt = reinterpret_cast<EasySetoptFn>(dlsym(h, "curl_easy_setopt"));
        mEasyPerform = reinterpret_cast<EasyPerformFn>(dlsym(h, "curl_easy_perform"));
        mEasyGetinfo = reinterpret_cast<EasyGetinfoFn>(dlsym(h, "curl_easy_getinfo"));
        mEasyCleanup = reinterpret_cast<EasyCleanupFn>(dlsym(h, "curl_easy_cleanup"));
        mEasyStrerror = reinterpret_cast<EasyStrerrorFn>(dlsym(h, "curl_easy_strerror"));
        mEasySend = reinterpret_cast<EasySendFn>(dlsym(h, "curl_easy_send"));
        mEasyRecv = reinterpret_cast<EasyRecvFn>(dlsym(h, "curl_easy_recv"));
        mSlistAppend = reinterpret_cast<SlistAppendFn>(dlsym(h, "curl_slist_append"));
        mSlistFreeAll = reinterpret_cast<SlistFreeAllFn>(dlsym(h, "curl_slist_free_all"));
        mReady = mEasyInit && mEasySetopt && mEasyPerform && mEasyGetinfo &&
                 mEasyCleanup && mSlistAppend && mSlistFreeAll;
    }

    static int progressAbortCb(void *userdata, double, double, double, double) {
        auto *flag = static_cast<std::atomic<bool> *>(userdata);
        return (flag && flag->load(std::memory_order_acquire)) ? 1 : 0;
    }

    static size_t writeBodyCb(char *ptr, size_t size, size_t nmemb, void *userdata) {
        size_t total = size * nmemb;
        struct WriteState {
            std::string *buf;
            size_t maxBytes;
            std::atomic<bool> *cancelFlag;
        };
        auto *ws = static_cast<WriteState *>(userdata);
        if (ws->cancelFlag && ws->cancelFlag->load(std::memory_order_acquire)) {
            return 0;
        }
        if (ws->buf->size() + total > ws->maxBytes) {
            return 0;
        }
        ws->buf->append(ptr, total);
        return total;
    }

    static size_t writeHeaderCb(char *ptr, size_t size, size_t nmemb, void *userdata) {
        size_t total = size * nmemb;
        auto *hdrs = static_cast<std::vector<std::pair<std::string, std::string>> *>(userdata);
        std::string line(ptr, total);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.rfind("HTTP/", 0) == 0) {
            hdrs->clear();
            return total;
        }
        size_t colon = line.find(':');
        if (colon != std::string::npos && colon > 0) {
            std::string k = line.substr(0, colon);
            std::string v = line.substr(colon + 1);
            size_t b = 0;
            while (b < v.size() && (v[b] == ' ' || v[b] == '\t')) ++b;
            v.erase(0, b);
            hdrs->emplace_back(std::move(k), std::move(v));
        }
        return total;
    }

    static std::string shellQuoteSingle(const std::string &s) {
        std::string out = "'";
        for (char c : s) {
            if (c == '\'') out += "'\\''";
            else out.push_back(c);
        }
        out.push_back('\'');
        return out;
    }

    static HttpResponseData performCliFallback(const HttpRequestSpec &req) {
        HttpResponseData out;
        long sec = std::max<long>(2, (req.timeoutMs + 999) / 1000);
        std::string cmd = "curl -sS -L -m " + std::to_string(sec) + " -X " + shellQuoteSingle(req.method);
        for (const auto &kv : req.headers) {
            if (!kv.first.empty()) {
                cmd += " -H " + shellQuoteSingle(kv.first + ": " + kv.second);
            }
        }
        if (!req.body.empty()) {
            cmd += " --data-raw " + shellQuoteSingle(req.body);
        }
        cmd += " -w '\\n__OF_HTTP_STATUS__:%{http_code}' " + shellQuoteSingle(req.url) + " 2>&1";
        std::string raw = runCmdCapture(cmd);
        const std::string marker = "\n__OF_HTTP_STATUS__:";
        size_t pos = raw.rfind(marker);
        if (pos == std::string::npos) {
            out.errorMsg = raw.empty() ? "curl execution failed" : raw;
            return out;
        }
        std::string codeStr = raw.substr(pos + marker.size());
        out.statusCode = std::atoi(codeStr.c_str());
        out.body = raw.substr(0, pos);
        if (out.statusCode > 0) {
            out.netOk = true;
        } else {
            out.netOk = false;
            out.errorMsg = out.body.empty() ? "network request failed" : out.body;
            out.body.clear();
        }
        return out;
    }
};

std::string urlEncodeComponent(const std::string &s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

static bool tryExtractRawBytes(JSContext *ctx, JSValueConst v, std::string &out) {
    if (!JS_IsObject(v)) return false;
    size_t sz = 0;
    uint8_t *ab = JS_GetArrayBuffer(ctx, &sz, v);
    if (ab) {
        out.assign(reinterpret_cast<const char *>(ab), sz);
        return true;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));

    size_t byteOff = 0, byteLen = 0, bytesPerEl = 0;
    JSValue backed = JS_GetTypedArrayBuffer(ctx, v, &byteOff, &byteLen, &bytesPerEl);
    if (!JS_IsException(backed)) {
        size_t fullSz = 0;
        uint8_t *buf = JS_GetArrayBuffer(ctx, &fullSz, backed);
        if (!buf) JS_FreeValue(ctx, JS_GetException(ctx));
        if (buf && byteOff + byteLen <= fullSz) {
            out.assign(reinterpret_cast<const char *>(buf + byteOff), byteLen);
            JS_FreeValue(ctx, backed);
            return true;
        }
        JS_FreeValue(ctx, backed);
    } else {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    return false;
}

static void parseHttpRequestOptions(JSContext *ctx,
                                    int argc,
                                    JSValueConst *argv,
                                    const char *forcedMethod,
                                    bool isStreamDefault,
                                    HttpRequestSpec &spec,
                                    JSValue &optsVal,
                                    JSValue &cbVal,
                                    JSValue &errCbVal,
                                    std::string &customReqId) {
    optsVal = JS_UNDEFINED;
    cbVal = JS_UNDEFINED;
    errCbVal = JS_UNDEFINED;
    customReqId.clear();
    if (forcedMethod) spec.method = forcedMethod;
    if (isStreamDefault) {
        spec.timeoutMs = 0;
        spec.connectTimeoutMs = 10000L;
        spec.idleTimeoutSec = 60L;
        spec.maxBytes = 16u * 1024u * 1024u;
    }

    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (u) { spec.url = u; JS_FreeCString(ctx, u); }
        if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
            cbVal = argv[1];
        } else if (argc >= 2 && JS_IsObject(argv[1])) {
            optsVal = argv[1];
            if (argc >= 3 && JS_IsFunction(ctx, argv[2])) cbVal = argv[2];
        } else if (argc >= 2 && forcedMethod && strcmp(forcedMethod, "POST") == 0 && JS_IsString(argv[1])) {
            const char *b = JS_ToCString(ctx, argv[1]);
            if (b) { spec.body = b; JS_FreeCString(ctx, b); }
            if (argc >= 3 && JS_IsFunction(ctx, argv[2])) cbVal = argv[2];
        }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        optsVal = argv[0];
        if (argc >= 3 && JS_IsFunction(ctx, argv[1]) && JS_IsFunction(ctx, argv[2])) {
            cbVal = argv[1];
            errCbVal = argv[2];
        } else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
            cbVal = argv[1];
        }
    }

    bool hasContentType = false;
    if (JS_IsObject(optsVal)) {
        std::string optUrl = extractOptStrProp(ctx, optsVal, "url", "");
        if (!optUrl.empty()) spec.url = optUrl;

        customReqId = extractOptStrProp(ctx, optsVal, "requestId", "");

        if (!forcedMethod) {
            std::string m = extractOptStrProp(ctx, optsVal, "method", "");
            if (!m.empty()) {
                for (char &ch : m) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                spec.method = std::move(m);
            }
        }

        JSValue tv = JS_GetPropertyStr(ctx, optsVal, "timeout");
        double tnum = 0;
        if (JS_IsNumber(tv) && JS_ToFloat64(ctx, &tnum, tv) == 0) {
            if (tnum > 0) {
                long ms = (tnum <= 120.0) ? static_cast<long>(tnum * 1000.0) : static_cast<long>(tnum);
                spec.timeoutMs = std::clamp<long>(ms, 1000L, 600000L);
            } else if (tnum == 0 && isStreamDefault) {
                spec.timeoutMs = 0;
            }
        }
        JS_FreeValue(ctx, tv);

        JSValue ctv = JS_GetPropertyStr(ctx, optsVal, "connectTimeout");
        double ctnum = 0;
        if (JS_IsNumber(ctv) && JS_ToFloat64(ctx, &ctnum, ctv) == 0 && ctnum > 0) {
            long ms = (ctnum <= 120.0) ? static_cast<long>(ctnum * 1000.0) : static_cast<long>(ctnum);
            spec.connectTimeoutMs = std::clamp<long>(ms, 500L, 60000L);
        }
        JS_FreeValue(ctx, ctv);

        JSValue itv = JS_GetPropertyStr(ctx, optsVal, "idleTimeout");
        double itnum = 0;
        if (JS_IsNumber(itv) && JS_ToFloat64(ctx, &itnum, itv) == 0 && itnum >= 0) {
            long sec = (itnum > 1000.0) ? static_cast<long>(itnum / 1000.0) : static_cast<long>(itnum);
            spec.idleTimeoutSec = std::clamp<long>(sec, 0L, 600L);
        }
        JS_FreeValue(ctx, itv);

        JSValue mbv = JS_GetPropertyStr(ctx, optsVal, "maxBytes");
        double mbnum = 0;
        if (JS_IsNumber(mbv) && JS_ToFloat64(ctx, &mbnum, mbv) == 0 && mbnum >= 0) {
            spec.maxBytes = (mbnum == 0) ? (64u * 1024u * 1024u)
                                         : static_cast<size_t>(std::min<double>(mbnum, 64.0 * 1024.0 * 1024.0));
        }
        JS_FreeValue(ctx, mbv);

        for (const char *hk : {"headers", "header"}) {
            JSValue hv = JS_GetPropertyStr(ctx, optsVal, hk);
            if (JS_IsObject(hv)) {
                JSPropertyEnum *tab = nullptr;
                uint32_t len = 0;
                if (JS_GetOwnPropertyNames(ctx, &tab, &len, hv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                    for (uint32_t i = 0; i < len; ++i) {
                        const char *k = JS_AtomToCString(ctx, tab[i].atom);
                        JSValue vv = JS_GetProperty(ctx, hv, tab[i].atom);
                        const char *vs = JS_ToCString(ctx, vv);
                        if (k && vs) {
                            std::string ks(k);
                            std::string low = ks;
                            for (char &ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                            if (low == "content-type") hasContentType = true;
                            spec.headers.emplace_back(std::move(ks), std::string(vs));
                        }
                        if (vs) JS_FreeCString(ctx, vs);
                        if (k) JS_FreeCString(ctx, k);
                        JS_FreeValue(ctx, vv);
                        JS_FreeAtom(ctx, tab[i].atom);
                    }
                    js_free(ctx, tab);
                }
            }
            JS_FreeValue(ctx, hv);
        }

        JSValue dv = JS_GetPropertyStr(ctx, optsVal, "body");
        if (JS_IsUndefined(dv)) {
            JS_FreeValue(ctx, dv);
            dv = JS_GetPropertyStr(ctx, optsVal, "data");
        }
        if (!JS_IsUndefined(dv) && !JS_IsNull(dv)) {
            if (JS_IsString(dv)) {
                const char *s = JS_ToCString(ctx, dv);
                if (s) { spec.body = s; JS_FreeCString(ctx, s); }
            } else if (tryExtractRawBytes(ctx, dv, spec.body)) {
                // Binary body copied directly into spec.body
            } else if (JS_IsObject(dv)) {
                if (spec.method == "GET" || spec.method == "HEAD") {
                    JSPropertyEnum *tab = nullptr;
                    uint32_t len = 0;
                    if (JS_GetOwnPropertyNames(ctx, &tab, &len, dv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                        std::string qs;
                        for (uint32_t i = 0; i < len; ++i) {
                            const char *k = JS_AtomToCString(ctx, tab[i].atom);
                            JSValue vv = JS_GetProperty(ctx, dv, tab[i].atom);
                            if (!JS_IsUndefined(vv) && !JS_IsNull(vv)) {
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
                            spec.url += (spec.url.find('?') == std::string::npos ? "?" : "&") + qs;
                        }
                    }
                } else {
                    JSValue jsonStr = JS_JSONStringify(ctx, dv, JS_UNDEFINED, JS_UNDEFINED);
                    if (JS_IsString(jsonStr)) {
                        const char *s = JS_ToCString(ctx, jsonStr);
                        if (s) { spec.body = s; JS_FreeCString(ctx, s); }
                    }
                    JS_FreeValue(ctx, jsonStr);
                    if (!hasContentType) {
                        spec.headers.emplace_back("Content-Type", "application/json");
                    }
                }
            }
        }
        JS_FreeValue(ctx, dv);

        for (const char *rk : {"dataType", "responseType"}) {
            JSValue rv = JS_GetPropertyStr(ctx, optsVal, rk);
            if (JS_IsString(rv)) {
                const char *s = JS_ToCString(ctx, rv);
                if (s) {
                    if (strcmp(s, "json") == 0) spec.parseJsonData = true;
                    else if (strcmp(s, "arraybuffer") == 0 || strcmp(s, "binary") == 0 || strcmp(s, "buffer") == 0) {
                        spec.responseBinary = true;
                    }
                    JS_FreeCString(ctx, s);
                }
            }
            JS_FreeValue(ctx, rv);
        }
    }
}

static JSValue buildHeadersJsObj(JSContext *ctx, const std::vector<std::pair<std::string, std::string>> &headers) {
    JSValue hdrObj = JS_NewObject(ctx);
    for (const auto &kv : headers) {
        JS_SetPropertyStr(ctx, hdrObj, kv.first.c_str(), JS_NewString(ctx, kv.second.c_str()));
    }
    return hdrObj;
}

static JSValue js_http_abort_bound(JSContext *ctx, JSValueConst, int, JSValueConst *, int, JSValue *funcData) {
    const char *s = JS_ToCString(ctx, funcData[0]);
    bool ok = false;
    if (s) {
        ok = abortHttpRequestById(s);
        JS_FreeCString(ctx, s);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_http_abort(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *s = JS_ToCString(ctx, argv[0]);
    bool ok = false;
    if (s) {
        ok = abortHttpRequestById(s);
        JS_FreeCString(ctx, s);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_http_request_impl(JSContext *ctx, int argc, JSValueConst *argv, const char *forcedMethod) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    HttpRequestSpec spec;
    JSValue optsVal = JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    JSValue errCbVal = JS_UNDEFINED;
    std::string customReqId;
    parseHttpRequestOptions(ctx, argc, argv, forcedMethod, false, spec, optsVal, cbVal, errCbVal, customReqId);

    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (spec.url.empty() || !looper.get()) {
        JSValue errObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, errObj, "statusCode", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, "invalid url"));
        JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, "invalid url"));
        if (JS_IsObject(optsVal)) {
            JSValue failFn = JS_GetPropertyStr(ctx, optsVal, "fail");
            if (JS_IsFunction(ctx, failFn)) {
                JSValue r = JS_Call(ctx, failFn, optsVal, 1, &errObj);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, failFn);
            JSValue compFn = JS_GetPropertyStr(ctx, optsVal, "complete");
            if (JS_IsFunction(ctx, compFn)) {
                JSValue r = JS_Call(ctx, compFn, optsVal, 1, &errObj);
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, compFn);
        }
        if (JS_IsFunction(ctx, errCbVal)) {
            JSValue r = JS_Call(ctx, errCbVal, JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        } else if (JS_IsFunction(ctx, cbVal)) {
            JSValue r = JS_Call(ctx, cbVal, JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        if (JS_IsFunction(ctx, resolvingFuncs[1])) {
            JSValue r = JS_Call(ctx, resolvingFuncs[1], JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, errObj);
        JS_FreeValue(ctx, resolvingFuncs[0]);
        JS_FreeValue(ctx, resolvingFuncs[1]);
        return promise;
    }

    std::string reqKey = customReqId.empty() ? ("h" + std::to_string(g_httpReqSeq++)) : customReqId;
    spec.cancelFlag = registerHttpCancelFlag(reqKey);
    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JS_SetPropertyStr(ctx, promise, "reqId", JS_NewString(ctx, reqKey.c_str()));

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_http_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_http_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "opts", JS_DupValue(ctx, optsVal));
    JS_SetPropertyStr(ctx, slot, "cb", JS_DupValue(ctx, cbVal));
    JS_SetPropertyStr(ctx, slot, "errCb", JS_DupValue(ctx, errCbVal));
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, slot, "parseJson", JS_NewBool(ctx, spec.parseJsonData));
    JS_SetPropertyStr(ctx, slot, "responseBinary", JS_NewBool(ctx, spec.responseBinary));
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, spec = std::move(spec)]() mutable {
        ScopedHttpCancelGuard cancelGuard{reqKey};
        HttpResponseData resp = HttpCurlApi::instance().perform(spec);

        class HttpDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            HttpResponseData mResp;
            HttpDoneTask(JSContext *c, uint64_t cg, std::string k, HttpResponseData &&r)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mResp(std::move(r)) {}

            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;

                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);

                    if (JS_IsObject(slot)) {
                        JSValue opts = JS_GetPropertyStr(mCtx, slot, "opts");
                        JSValue cb = JS_GetPropertyStr(mCtx, slot, "cb");
                        JSValue errCb = JS_GetPropertyStr(mCtx, slot, "errCb");
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");
                        JSValue pjVal = JS_GetPropertyStr(mCtx, slot, "parseJson");
                        bool parseJson = JS_ToBool(mCtx, pjVal) > 0;
                        JS_FreeValue(mCtx, pjVal);
                        JSValue binVal = JS_GetPropertyStr(mCtx, slot, "responseBinary");
                        bool responseBinary = JS_ToBool(mCtx, binVal) > 0;
                        JS_FreeValue(mCtx, binVal);

                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "statusCode", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "status", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "ok",
                                          JS_NewBool(mCtx, mResp.netOk && mResp.statusCode >= 200 && mResp.statusCode < 300));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mResp.aborted));

                        JSValue hdrObj = buildHeadersJsObj(mCtx, mResp.headers);
                        JS_SetPropertyStr(mCtx, resObj, "headers", JS_DupValue(mCtx, hdrObj));
                        JS_SetPropertyStr(mCtx, resObj, "header", hdrObj);

                        if (mResp.netOk) {
                            if (responseBinary) {
                                JSValue ab = JS_NewArrayBufferCopy(
                                    mCtx, reinterpret_cast<const uint8_t *>(mResp.body.data()), mResp.body.size());
                                JS_SetPropertyStr(mCtx, resObj, "body", JS_DupValue(mCtx, ab));
                                JS_SetPropertyStr(mCtx, resObj, "data", ab);
                            } else {
                                JSValue bodyVal = JS_NewStringLen(mCtx, mResp.body.data(), mResp.body.size());
                                JS_SetPropertyStr(mCtx, resObj, "body", JS_DupValue(mCtx, bodyVal));
                                JS_SetPropertyStr(mCtx, resObj, "result", JS_DupValue(mCtx, bodyVal));
                                if (parseJson && !mResp.body.empty()) {
                                    JSValue parsed = JS_ParseJSON(mCtx, mResp.body.c_str(), mResp.body.size(), "<http_json>");
                                    if (JS_IsException(parsed)) {
                                        JS_FreeValue(mCtx, JS_GetException(mCtx));
                                        JS_SetPropertyStr(mCtx, resObj, "data", bodyVal);
                                    } else {
                                        JS_SetPropertyStr(mCtx, resObj, "data", parsed);
                                        JS_FreeValue(mCtx, bodyVal);
                                    }
                                } else {
                                    JS_SetPropertyStr(mCtx, resObj, "data", bodyVal);
                                }
                            }

                            if (JS_IsObject(opts)) {
                                JSValue sucFn = JS_GetPropertyStr(mCtx, opts, "success");
                                if (JS_IsFunction(mCtx, sucFn)) {
                                    JSValue r = JS_Call(mCtx, sucFn, opts, 1, &resObj);
                                    JS_FreeValue(mCtx, r);
                                }
                                JS_FreeValue(mCtx, sucFn);
                            }
                        } else {
                            JS_SetPropertyStr(mCtx, resObj, "error", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "errMsg", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "message", JS_NewString(mCtx, mResp.errorMsg.c_str()));

                            if (JS_IsObject(opts)) {
                                JSValue failFn = JS_GetPropertyStr(mCtx, opts, "fail");
                                if (!JS_IsFunction(mCtx, failFn)) {
                                    JS_FreeValue(mCtx, failFn);
                                    failFn = JS_GetPropertyStr(mCtx, opts, "error");
                                }
                                if (JS_IsFunction(mCtx, failFn)) {
                                    JSValue r = JS_Call(mCtx, failFn, opts, 1, &resObj);
                                    JS_FreeValue(mCtx, r);
                                }
                                JS_FreeValue(mCtx, failFn);
                            }
                        }

                        if (JS_IsObject(opts)) {
                            JSValue compFn = JS_GetPropertyStr(mCtx, opts, "complete");
                            if (JS_IsFunction(mCtx, compFn)) {
                                JSValue r = JS_Call(mCtx, compFn, opts, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                            JS_FreeValue(mCtx, compFn);
                        }

                        if (JS_IsFunction(mCtx, errCb)) {
                            JSValue targetCb = mResp.netOk ? cb : errCb;
                            if (JS_IsFunction(mCtx, targetCb)) {
                                JSValue r = JS_Call(mCtx, targetCb, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        } else if (JS_IsFunction(mCtx, cb)) {
                            JSValue r = JS_Call(mCtx, cb, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }

                        JSValue settleFn = mResp.netOk ? resolveFn : rejectFn;
                        if (JS_IsFunction(mCtx, settleFn)) {
                            JSValue r = JS_Call(mCtx, settleFn, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }

                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, opts);
                        JS_FreeValue(mCtx, cb);
                        JS_FreeValue(mCtx, errCb);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);

                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                dom->markWindowDirty();
            }
        };

        looper->enqueueAt(new HttpDoneTask(ctx, ctxGen, reqKey, std::move(resp)),
                          jquick_get_current_time(), 0);
    }).detach();

    return promise;
}

JSValue js_http_requestStream(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    HttpRequestSpec spec;
    JSValue optsVal = JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    JSValue errCbVal = JS_UNDEFINED;
    std::string customReqId;
    parseHttpRequestOptions(ctx, argc, argv, nullptr, true, spec, optsVal, cbVal, errCbVal, customReqId);

    bool binaryChunks = true;
    JSValue cbsObj = (argc >= 2 && JS_IsObject(argv[1]) && JS_IsObject(argv[0])) ? argv[1] : optsVal;
    auto pickFn = [&](const char *name) -> JSValue {
        if (JS_IsObject(cbsObj)) {
            JSValue f = JS_GetPropertyStr(ctx, cbsObj, name);
            if (JS_IsFunction(ctx, f)) return f;
            JS_FreeValue(ctx, f);
        }
        if (JS_IsObject(optsVal) && JS_VALUE_GET_PTR(cbsObj) != JS_VALUE_GET_PTR(optsVal)) {
            JSValue f = JS_GetPropertyStr(ctx, optsVal, name);
            if (JS_IsFunction(ctx, f)) return f;
            JS_FreeValue(ctx, f);
        }
        return JS_UNDEFINED;
    };
    if (JS_IsObject(optsVal)) {
        JSValue bv = JS_GetPropertyStr(ctx, optsVal, "binary");
        if (JS_IsBool(bv)) binaryChunks = JS_ToBool(ctx, bv) > 0;
        JS_FreeValue(ctx, bv);
    }

    JSValue onHeadersFn = pickFn("onHeaders");
    JSValue onChunkFn = pickFn("onChunk");
    JSValue onCompleteFn = pickFn("onComplete");
    JSValue onErrorFn = pickFn("onError");

    std::string reqKey = customReqId.empty() ? ("hs" + std::to_string(g_httpReqSeq++)) : customReqId;
    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (spec.url.empty() || !looper.get()) {
        JSValue errObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, errObj, "statusCode", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, "invalid url"));
        JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, "invalid url"));
        if (JS_IsFunction(ctx, onErrorFn)) {
            JSValue r = JS_Call(ctx, onErrorFn, JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        if (JS_IsFunction(ctx, resolvingFuncs[1])) {
            JSValue r = JS_Call(ctx, resolvingFuncs[1], JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, errObj);
        JS_FreeValue(ctx, onHeadersFn);
        JS_FreeValue(ctx, onChunkFn);
        JS_FreeValue(ctx, onCompleteFn);
        JS_FreeValue(ctx, onErrorFn);
        JS_FreeValue(ctx, resolvingFuncs[0]);
        JS_FreeValue(ctx, resolvingFuncs[1]);

        JSValue handle = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
        JS_SetPropertyStr(ctx, handle, "promise", promise);
        JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
        JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
        JS_FreeValue(ctx, keyVal);
        return handle;
    }

    spec.cancelFlag = registerHttpCancelFlag(reqKey);
    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_http_stream_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_http_stream_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "onHeaders", onHeadersFn);
    JS_SetPropertyStr(ctx, slot, "onChunk", onChunkFn);
    JS_SetPropertyStr(ctx, slot, "onComplete", onCompleteFn);
    JS_SetPropertyStr(ctx, slot, "onError", onErrorFn);
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, slot, "binary", JS_NewBool(ctx, binaryChunks));
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, spec = std::move(spec)]() mutable {
        ScopedHttpCancelGuard cancelGuard{reqKey};
        size_t totalBytes = 0;

        auto onHeaders = [&](int statusCode, const std::vector<std::pair<std::string, std::string>> &hdrs) {
            class StreamHdrTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                uint64_t mCtxGen;
                std::string mKey;
                int mStatus;
                std::vector<std::pair<std::string, std::string>> mHdrs;
                StreamHdrTask(JSContext *c, uint64_t cg, std::string k, int st,
                              std::vector<std::pair<std::string, std::string>> h)
                    : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mStatus(st), mHdrs(std::move(h)) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom || dom->contextGeneration() != mCtxGen) return;
                    JSValue global = JS_GetGlobalObject(mCtx);
                    JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_stream_cbs");
                    if (JS_IsObject(map)) {
                        JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                        if (JS_IsObject(slot)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, slot, "onHeaders");
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue info = JS_NewObject(mCtx);
                                JS_SetPropertyStr(mCtx, info, "status", JS_NewInt32(mCtx, mStatus));
                                JS_SetPropertyStr(mCtx, info, "statusCode", JS_NewInt32(mCtx, mStatus));
                                JS_SetPropertyStr(mCtx, info, "ok",
                                                  JS_NewBool(mCtx, mStatus >= 200 && mStatus < 300));
                                JS_SetPropertyStr(mCtx, info, "headers", buildHeadersJsObj(mCtx, mHdrs));
                                JSValue r = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &info);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                                JS_FreeValue(mCtx, info);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        JS_FreeValue(mCtx, slot);
                    }
                    JS_FreeValue(mCtx, map);
                    JS_FreeValue(mCtx, global);
                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                }
            };
            looper->enqueueAt(new StreamHdrTask(ctx, ctxGen, reqKey, statusCode, hdrs),
                              jquick_get_current_time(), 0);
        };

        auto onChunk = [&](const char *data, size_t len, double, double) -> bool {
            totalBytes += len;
            std::string chunk(data, len);
            class StreamChunkTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                uint64_t mCtxGen;
                std::string mKey;
                std::string mChunk;
                StreamChunkTask(JSContext *c, uint64_t cg, std::string k, std::string ch)
                    : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mChunk(std::move(ch)) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom || dom->contextGeneration() != mCtxGen) return;
                    JSValue global = JS_GetGlobalObject(mCtx);
                    JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_stream_cbs");
                    if (JS_IsObject(map)) {
                        JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                        if (JS_IsObject(slot)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, slot, "onChunk");
                            JSValue bv = JS_GetPropertyStr(mCtx, slot, "binary");
                            bool isBin = JS_ToBool(mCtx, bv) > 0;
                            JS_FreeValue(mCtx, bv);
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue arg = isBin
                                    ? JS_NewArrayBufferCopy(mCtx, reinterpret_cast<const uint8_t *>(mChunk.data()), mChunk.size())
                                    : JS_NewStringLen(mCtx, mChunk.data(), mChunk.size());
                                JSValue r = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &arg);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                                JS_FreeValue(mCtx, arg);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        JS_FreeValue(mCtx, slot);
                    }
                    JS_FreeValue(mCtx, map);
                    JS_FreeValue(mCtx, global);
                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                    dom->markWindowDirty();
                }
            };
            looper->enqueueAt(new StreamChunkTask(ctx, ctxGen, reqKey, std::move(chunk)),
                              jquick_get_current_time(), 0);
            return true;
        };

        HttpResponseData resp = HttpCurlApi::instance().performStream(spec, onHeaders, onChunk);

        class StreamDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            HttpResponseData mResp;
            size_t mTotalBytes;
            StreamDoneTask(JSContext *c, uint64_t cg, std::string k, HttpResponseData &&r, size_t tb)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mResp(std::move(r)), mTotalBytes(tb) {}
            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;
                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_stream_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);
                    if (JS_IsObject(slot)) {
                        JSValue onComp = JS_GetPropertyStr(mCtx, slot, "onComplete");
                        JSValue onErr = JS_GetPropertyStr(mCtx, slot, "onError");
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");

                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "statusCode", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "status", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "ok",
                                          JS_NewBool(mCtx, mResp.netOk && mResp.statusCode >= 200 && mResp.statusCode < 300));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mResp.aborted));
                        JS_SetPropertyStr(mCtx, resObj, "bytesReceived",
                                          JS_NewFloat64(mCtx, static_cast<double>(mTotalBytes)));
                        JS_SetPropertyStr(mCtx, resObj, "headers", buildHeadersJsObj(mCtx, mResp.headers));

                        if (mResp.netOk) {
                            if (JS_IsFunction(mCtx, onComp)) {
                                JSValue r = JS_Call(mCtx, onComp, JS_UNDEFINED, 1, &resObj);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                            }
                            if (JS_IsFunction(mCtx, resolveFn)) {
                                JSValue r = JS_Call(mCtx, resolveFn, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        } else {
                            JS_SetPropertyStr(mCtx, resObj, "error", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "message", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            if (JS_IsFunction(mCtx, onErr)) {
                                JSValue r = JS_Call(mCtx, onErr, JS_UNDEFINED, 1, &resObj);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                            }
                            if (JS_IsFunction(mCtx, rejectFn)) {
                                JSValue r = JS_Call(mCtx, rejectFn, JS_UNDEFINED, 1, &resObj);
                                JS_FreeValue(mCtx, r);
                            }
                        }
                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, onComp);
                        JS_FreeValue(mCtx, onErr);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);
                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                dom->markWindowDirty();
            }
        };
        looper->enqueueAt(new StreamDoneTask(ctx, ctxGen, reqKey, std::move(resp), totalBytes),
                          jquick_get_current_time(), 0);
    }).detach();

    JSValue handle = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
    JS_SetPropertyStr(ctx, handle, "promise", promise);
    JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
    JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
    JS_FreeValue(ctx, keyVal);
    return handle;
}

JSValue js_http_downloadToFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);

    HttpRequestSpec spec;
    JSValue optsVal = JS_UNDEFINED;
    JSValue cbVal = JS_UNDEFINED;
    JSValue errCbVal = JS_UNDEFINED;
    std::string customReqId;
    parseHttpRequestOptions(ctx, argc, argv, nullptr, true, spec, optsVal, cbVal, errCbVal, customReqId);
    if (spec.timeoutMs == 0) spec.timeoutMs = 120000L;

    std::string rawDest;
    JSValue onProgressFn = JS_UNDEFINED;
    if (JS_IsObject(optsVal)) {
        rawDest = extractOptStrProp(ctx, optsVal, "dest",
                                    extractOptStrProp(ctx, optsVal, "path",
                                                      extractOptStrProp(ctx, optsVal, "filePath", "")));
        JSValue pf = JS_GetPropertyStr(ctx, optsVal, "onProgress");
        if (JS_IsFunction(ctx, pf)) onProgressFn = pf;
        else JS_FreeValue(ctx, pf);
    }

    std::string resolvedDest = resolveFsPath(ctx, rawDest, true);
    std::string reqKey = customReqId.empty() ? ("hd" + std::to_string(g_httpReqSeq++)) : customReqId;
    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));

    if (spec.url.empty() || resolvedDest.empty() || !ensureParentDirPosix(resolvedDest) || !looper.get()) {
        std::string errMsg = spec.url.empty() ? "invalid url" : "EACCES: invalid destination path";
        JSValue errObj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, errObj, "statusCode", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "status", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, errObj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, errObj, "error", JS_NewString(ctx, errMsg.c_str()));
        JS_SetPropertyStr(ctx, errObj, "message", JS_NewString(ctx, errMsg.c_str()));
        if (JS_IsFunction(ctx, resolvingFuncs[1])) {
            JSValue r = JS_Call(ctx, resolvingFuncs[1], JS_UNDEFINED, 1, &errObj);
            JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, errObj);
        JS_FreeValue(ctx, onProgressFn);
        JS_FreeValue(ctx, resolvingFuncs[0]);
        JS_FreeValue(ctx, resolvingFuncs[1]);

        JSValue handle = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
        JS_SetPropertyStr(ctx, handle, "promise", promise);
        JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
        JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
        JS_FreeValue(ctx, keyVal);
        return handle;
    }

    spec.cancelFlag = registerHttpCancelFlag(reqKey);
    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_http_dl_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_http_dl_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "onProgress", onProgressFn);
    JS_SetPropertyStr(ctx, slot, "resolve", resolvingFuncs[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolvingFuncs[1]);
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, rawDest, resolvedDest, spec = std::move(spec)]() mutable {
        ScopedHttpCancelGuard cancelGuard{reqKey};
        std::string partPath = resolvedDest + ".part." + std::to_string(getpid());
        FILE *fp = ::fopen(partPath.c_str(), "wb");
        size_t bytesWritten = 0;
        bool ioErr = (fp == nullptr);
        int64_t lastProgressMs = 0;

        auto postProgress = [&](double received, double total) {
            class DlProgTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                uint64_t mCtxGen;
                std::string mKey;
                double mRecv;
                double mTotal;
                DlProgTask(JSContext *c, uint64_t cg, std::string k, double r, double t)
                    : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mRecv(r), mTotal(t) {}
                void run() override {
                    DomBridge *dom = DomBridge::fromContext(mCtx);
                    if (!dom || dom->contextGeneration() != mCtxGen) return;
                    JSValue global = JS_GetGlobalObject(mCtx);
                    JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_dl_cbs");
                    if (JS_IsObject(map)) {
                        JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                        if (JS_IsObject(slot)) {
                            JSValue fn = JS_GetPropertyStr(mCtx, slot, "onProgress");
                            if (JS_IsFunction(mCtx, fn)) {
                                JSValue ev = JS_NewObject(mCtx);
                                JS_SetPropertyStr(mCtx, ev, "received", JS_NewFloat64(mCtx, mRecv));
                                JS_SetPropertyStr(mCtx, ev, "total", JS_NewFloat64(mCtx, mTotal > 0 ? mTotal : 0));
                                double pct = (mTotal > 0) ? std::min(100.0, (mRecv * 100.0) / mTotal) : -1.0;
                                JS_SetPropertyStr(mCtx, ev, "percent", JS_NewFloat64(mCtx, pct));
                                JSValue r = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &ev);
                                if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                                JS_FreeValue(mCtx, r);
                                JS_FreeValue(mCtx, ev);
                            }
                            JS_FreeValue(mCtx, fn);
                        }
                        JS_FreeValue(mCtx, slot);
                    }
                    JS_FreeValue(mCtx, map);
                    JS_FreeValue(mCtx, global);
                    JSContext *c1 = nullptr;
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                }
            };
            looper->enqueueAt(new DlProgTask(ctx, ctxGen, reqKey, received, total),
                              jquick_get_current_time(), 0);
        };

        HttpResponseData resp;
        if (ioErr) {
            resp.errorMsg = "EIO: cannot open temporary download file";
        } else {
            spec.maxBytes = 0; // allow large downloads up to storage limit
            resp = HttpCurlApi::instance().performStream(
                spec,
                [](int, const std::vector<std::pair<std::string, std::string>> &) {},
                [&](const char *data, size_t len, double dltotal, double dlnow) -> bool {
                    if (len > 0 && ::fwrite(data, 1, len, fp) != len) {
                        ioErr = true;
                        return false;
                    }
                    bytesWritten += len;
                    struct timespec ts{};
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    int64_t nowMs = static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
                    if (lastProgressMs == 0 || (nowMs - lastProgressMs) >= 100) {
                        lastProgressMs = nowMs;
                        postProgress(dlnow > 0 ? dlnow : static_cast<double>(bytesWritten), dltotal);
                    }
                    return true;
                });
            ::fflush(fp);
            ::fsync(fileno(fp));
            ::fclose(fp);
            fp = nullptr;

            if (resp.netOk && !ioErr && resp.statusCode >= 200 && resp.statusCode < 300) {
                if (::rename(partPath.c_str(), resolvedDest.c_str()) != 0) {
                    resp.netOk = false;
                    resp.errorMsg = "EIO: failed moving downloaded file into place";
                    ::unlink(partPath.c_str());
                } else {
                    postProgress(static_cast<double>(bytesWritten), static_cast<double>(bytesWritten));
                }
            } else {
                ::unlink(partPath.c_str());
                if (ioErr && resp.errorMsg.empty()) resp.errorMsg = "EIO: disk write error";
            }
        }

        class DlDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            std::string mRawDest;
            std::string mResolvedDest;
            HttpResponseData mResp;
            size_t mBytesWritten;
            DlDoneTask(JSContext *c, uint64_t cg, std::string k, std::string rd, std::string resd,
                       HttpResponseData &&r, size_t bw)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mRawDest(std::move(rd)),
                  mResolvedDest(std::move(resd)), mResp(std::move(r)), mBytesWritten(bw) {}
            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;
                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_http_dl_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);
                    if (JS_IsObject(slot)) {
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");
                        const bool httpOk = mResp.netOk && mResp.statusCode >= 200 && mResp.statusCode < 300;
                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "statusCode", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "status", JS_NewInt32(mCtx, mResp.statusCode));
                        JS_SetPropertyStr(mCtx, resObj, "ok", JS_NewBool(mCtx, httpOk));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mResp.aborted));
                        JS_SetPropertyStr(mCtx, resObj, "path",
                                          JS_NewString(mCtx, mRawDest.empty() ? mResolvedDest.c_str() : mRawDest.c_str()));
                        JS_SetPropertyStr(mCtx, resObj, "resolvedPath", JS_NewString(mCtx, mResolvedDest.c_str()));
                        JS_SetPropertyStr(mCtx, resObj, "bytesWritten",
                                          JS_NewFloat64(mCtx, static_cast<double>(mBytesWritten)));
                        JS_SetPropertyStr(mCtx, resObj, "headers", buildHeadersJsObj(mCtx, mResp.headers));
                        if (!mResp.netOk) {
                            JS_SetPropertyStr(mCtx, resObj, "error", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                            JS_SetPropertyStr(mCtx, resObj, "message", JS_NewString(mCtx, mResp.errorMsg.c_str()));
                        }
                        JSValue settleFn = mResp.netOk ? resolveFn : rejectFn;
                        if (JS_IsFunction(mCtx, settleFn)) {
                            JSValue r = JS_Call(mCtx, settleFn, JS_UNDEFINED, 1, &resObj);
                            JS_FreeValue(mCtx, r);
                        }
                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);
                JSContext *c1 = nullptr;
                while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                dom->markWindowDirty();
            }
        };
        looper->enqueueAt(new DlDoneTask(ctx, ctxGen, reqKey, rawDest, resolvedDest, std::move(resp), bytesWritten),
                          jquick_get_current_time(), 0);
    }).detach();

    JSValue handle = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, handle, "id", JS_NewString(ctx, reqKey.c_str()));
    JS_SetPropertyStr(ctx, handle, "promise", promise);
    JSValue keyVal = JS_NewString(ctx, reqKey.c_str());
    JS_SetPropertyStr(ctx, handle, "abort", JS_NewCFunctionData(ctx, js_http_abort_bound, 0, 0, 1, &keyVal));
    JS_FreeValue(ctx, keyVal);
    return handle;
}

JSValue js_http_request(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_http_request_impl(ctx, argc, argv, nullptr);
}

JSValue js_http_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_http_request_impl(ctx, argc, argv, "GET");
}

JSValue js_http_post(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_http_request_impl(ctx, argc, argv, "POST");
}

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

JSValue js_noop_stub(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue empty = JS_NewObject(ctx);
    invokeSuccessIfPresent(ctx, argc, argv, empty);
    return empty;
}

JSValue js_stub_false(JSContext *, JSValueConst, int, JSValueConst *) { return JS_FALSE; }
JSValue js_stub_true(JSContext *, JSValueConst, int, JSValueConst *) { return JS_TRUE; }
JSValue js_stub_empty_array(JSContext *ctx, JSValueConst, int, JSValueConst *) { return JS_NewArray(ctx); }
JSValue js_stub_update_info(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "hasUpdate", JS_FALSE);
    JS_SetPropertyStr(ctx, obj, "version", JS_NewString(ctx, "1.0.0"));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

// ======================= "fs" module =======================
static std::string extractFsPathArg(JSContext *ctx, JSValueConst v) {
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        std::string out(s ? s : "");
        if (s) JS_FreeCString(ctx, s);
        return out;
    }
    if (JS_IsObject(v)) {
        return extractOptStrProp(ctx, v, "path", extractOptStrProp(ctx, v, "filePath", ""));
    }
    return {};
}

static bool extractBinaryData(JSContext *ctx, JSValueConst v, const uint8_t **outPtr, size_t *outLen,
                              std::string &tmpStr, const char *&cstrToFree) {
    cstrToFree = nullptr;
    if (JS_IsObject(v)) {
        size_t sz = 0;
        uint8_t *ab = JS_GetArrayBuffer(ctx, &sz, v);
        if (ab) {
            *outPtr = ab;
            *outLen = sz;
            return true;
        }
        JS_FreeValue(ctx, JS_GetException(ctx));

        size_t byteOff = 0, byteLen = 0, bytesPerEl = 0;
        JSValue backed = JS_GetTypedArrayBuffer(ctx, v, &byteOff, &byteLen, &bytesPerEl);
        if (!JS_IsException(backed)) {
            size_t fullSz = 0;
            uint8_t *buf = JS_GetArrayBuffer(ctx, &fullSz, backed);
            if (!buf) JS_FreeValue(ctx, JS_GetException(ctx));
            JS_FreeValue(ctx, backed);
            if (buf && byteOff + byteLen <= fullSz) {
                *outPtr = buf + byteOff;
                *outLen = byteLen;
                return true;
            }
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    size_t clen = 0;
    const char *cs = JS_ToCStringLen(ctx, &clen, v);
    if (cs) {
        cstrToFree = cs;
        *outPtr = reinterpret_cast<const uint8_t *>(cs);
        *outLen = clen;
        return true;
    }
    tmpStr.clear();
    return false;
}

JSValue js_fs_existsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    return JS_NewBool(ctx, !p.empty() && ::access(p.c_str(), F_OK) == 0);
}

JSValue js_fs_exists(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return makeResolvedPromise(ctx, js_fs_existsSync(ctx, thisVal, argc, argv));
}

static JSValue buildStatObject(JSContext *ctx, const std::string &path, bool *outOk) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) {
        *outOk = false;
        return JS_UNDEFINED;
    }
    struct stat lst{};
    const bool isLink = (::lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode));
    *outOk = true;
    JSValue obj = JS_NewObject(ctx);
    const double atimeMs = static_cast<double>(st.st_atim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_atim.tv_nsec) / 1000000.0;
    const double mtimeMs = static_cast<double>(st.st_mtim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_mtim.tv_nsec) / 1000000.0;
    const double ctimeMs = static_cast<double>(st.st_ctim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_ctim.tv_nsec) / 1000000.0;
    JS_SetPropertyStr(ctx, obj, "dev", JS_NewFloat64(ctx, static_cast<double>(st.st_dev)));
    JS_SetPropertyStr(ctx, obj, "ino", JS_NewFloat64(ctx, static_cast<double>(st.st_ino)));
    JS_SetPropertyStr(ctx, obj, "mode", JS_NewInt32(ctx, static_cast<int32_t>(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "nlink", JS_NewFloat64(ctx, static_cast<double>(st.st_nlink)));
    JS_SetPropertyStr(ctx, obj, "uid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_uid)));
    JS_SetPropertyStr(ctx, obj, "gid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_gid)));
    JS_SetPropertyStr(ctx, obj, "rdev", JS_NewFloat64(ctx, static_cast<double>(st.st_rdev)));
    JS_SetPropertyStr(ctx, obj, "size", JS_NewInt64(ctx, static_cast<int64_t>(st.st_size)));
    JS_SetPropertyStr(ctx, obj, "blocks", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blocks)));
    JS_SetPropertyStr(ctx, obj, "blksize", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blksize)));
    JS_SetPropertyStr(ctx, obj, "mtime", JS_NewInt64(ctx, static_cast<int64_t>(st.st_mtime)));
    JS_SetPropertyStr(ctx, obj, "atimeMs", JS_NewFloat64(ctx, atimeMs));
    JS_SetPropertyStr(ctx, obj, "mtimeMs", JS_NewFloat64(ctx, mtimeMs));
    JS_SetPropertyStr(ctx, obj, "ctimeMs", JS_NewFloat64(ctx, ctimeMs));
    JS_SetPropertyStr(ctx, obj, "birthtimeMs", JS_NewFloat64(ctx, ctimeMs));
    JS_SetPropertyStr(ctx, obj, "isFile", JS_NewBool(ctx, S_ISREG(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "isDirectory", JS_NewBool(ctx, S_ISDIR(st.st_mode)));
    JS_SetPropertyStr(ctx, obj, "isSymbolicLink", JS_NewBool(ctx, isLink));
    return obj;
}

JSValue js_fs_statSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    bool ok = false;
    JSValue obj = buildStatObject(ctx, p, &ok);
    return ok ? obj : JS_NULL;
}

JSValue js_fs_stat(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "stat: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    bool ok = false;
    JSValue obj = buildStatObject(ctx, p, &ok);
    if (!ok) return makeRejectedPromise(ctx, "ENOENT: no such file or directory: " + raw);
    return makeResolvedPromise(ctx, obj);
}

static bool isUserStorageRootDir(const std::string &resolvedPath) {
    if (resolvedPath.empty()) return false;
    std::string clean = resolvedPath;
    while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
    std::string userRoot = resolveUserStorageDirectory();
    while (userRoot.size() > 1 && userRoot.back() == '/') userRoot.pop_back();
    return clean == userRoot;
}

static bool isWithFileTypesOpt(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsObject(argv[1])) return false;
    JSValue v = JS_GetPropertyStr(ctx, argv[1], "withFileTypes");
    bool res = (JS_ToBool(ctx, v) > 0);
    JS_FreeValue(ctx, v);
    return res;
}

static int resolveDirentType(const std::string &dirPath, const struct dirent *ent) {
    if (!ent) return DT_UNKNOWN;
    if (ent->d_type != DT_UNKNOWN) return ent->d_type;
    struct stat lst{};
    if (::lstat((dirPath + "/" + ent->d_name).c_str(), &lst) != 0) return DT_UNKNOWN;
    switch (lst.st_mode & S_IFMT) {
    case S_IFREG: return DT_REG;
    case S_IFDIR: return DT_DIR;
    case S_IFLNK: return DT_LNK;
    case S_IFBLK: return DT_BLK;
    case S_IFCHR: return DT_CHR;
    case S_IFIFO: return DT_FIFO;
    case S_IFSOCK: return DT_SOCK;
    default: return DT_UNKNOWN;
    }
}

static JSValue js_fs_dirent_isType(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *, int magic) {
    JSValue dtVal = JS_GetPropertyStr(ctx, thisVal, "__of_dtype");
    int32_t dt = DT_UNKNOWN;
    JS_ToInt32(ctx, &dt, dtVal);
    JS_FreeValue(ctx, dtVal);
    return JS_NewBool(ctx, dt == magic);
}

static JSValue makeDirentObject(JSContext *ctx, const char *name, int dtype) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, name ? name : ""));
    JS_DefinePropertyValueStr(ctx, obj, "__of_dtype", JS_NewInt32(ctx, dtype), 0);
    static const struct {
        const char *name;
        int dt;
    } kDirentMethods[] = {
        {"isBlockDevice", DT_BLK},
        {"isCharacterDevice", DT_CHR},
        {"isDirectory", DT_DIR},
        {"isFIFO", DT_FIFO},
        {"isFile", DT_REG},
        {"isSocket", DT_SOCK},
        {"isSymbolicLink", DT_LNK},
    };
    for (const auto &m : kDirentMethods) {
        JS_SetPropertyStr(ctx, obj, m.name,
                          JS_NewCFunctionMagic(ctx, js_fs_dirent_isType, m.name, 0,
                                               JS_CFUNC_generic_magic, m.dt));
    }
    return obj;
}

static JSValue collectReaddirArray(JSContext *ctx, const std::string &dirPath, DIR *d, bool withFileTypes) {
    const bool filterStorageRoot = isUserStorageRootDir(dirPath);
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        if (filterStorageRoot && isBlockedUserStorageTopEntry(ent->d_name)) continue;
        JSValue item = withFileTypes
            ? makeDirentObject(ctx, ent->d_name, resolveDirentType(dirPath, ent))
            : JS_NewString(ctx, ent->d_name);
        JS_SetPropertyUint32(ctx, arr, idx++, item);
    }
    return arr;
}

JSValue js_fs_readdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewArray(ctx);
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    const bool withFileTypes = isWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return JS_NewArray(ctx);
    JSValue arr = collectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return arr;
}

JSValue js_fs_readdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "readdir: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    const bool withFileTypes = isWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return makeRejectedPromise(ctx, "ENOENT: cannot open directory: " + raw);
    JSValue arr = collectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return makeResolvedPromise(ctx, arr);
}

static bool isBinaryReadOpts(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2) return false;
    std::string enc;
    if (JS_IsString(argv[1])) {
        const char *s = JS_ToCString(ctx, argv[1]);
        if (s) { enc = s; JS_FreeCString(ctx, s); }
    } else if (JS_IsObject(argv[1])) {
        enc = extractOptStrProp(ctx, argv[1], "encoding", "");
    }
    return enc == "binary" || enc == "arraybuffer" || enc == "buffer";
}

JSValue js_fs_readFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    if (p.empty()) return JS_UNDEFINED;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return JS_UNDEFINED;
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) return JS_UNDEFINED;
    if (isBinaryReadOpts(ctx, argc, argv)) {
        return JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size());
    }
    return JS_NewStringLen(ctx, buf.data(), buf.size());
}

JSValue js_fs_readFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "readFile: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    if (p.empty()) return makeRejectedPromise(ctx, "EACCES: access denied or invalid path: " + raw);
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return makeRejectedPromise(ctx, "ENOENT: cannot read file: " + raw);
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) {
        return makeRejectedPromise(ctx, "EIO: failed reading file: " + raw);
    }
    JSValue out = isBinaryReadOpts(ctx, argc, argv)
        ? JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size())
        : JS_NewStringLen(ctx, buf.data(), buf.size());
    return makeResolvedPromise(ctx, out);
}

static bool writeFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut,
                          bool forceAppend = false) {
    if (argc < 2) { errOut = "writeFile: missing arguments"; return false; }
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    if (p.empty() || !ensureParentDirPosix(p)) {
        errOut = "EACCES: invalid write path: " + raw;
        return false;
    }
    bool append = forceAppend;
    if (!append && argc >= 3) {
        if (JS_IsString(argv[2])) {
            const char *m = JS_ToCString(ctx, argv[2]);
            if (m) { append = (strcmp(m, "a") == 0 || strcmp(m, "a+") == 0 || strcmp(m, "append") == 0); JS_FreeCString(ctx, m); }
        } else if (JS_IsObject(argv[2])) {
            JSValue av = JS_GetPropertyStr(ctx, argv[2], "append");
            if (JS_ToBool(ctx, av) > 0) append = true;
            JS_FreeValue(ctx, av);
            std::string flag = extractOptStrProp(ctx, argv[2], "flag", "");
            if (!flag.empty() && flag[0] == 'a') append = true;
        }
    }
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    std::string tmp;
    const char *cstr = nullptr;
    if (!extractBinaryData(ctx, argv[1], &ptr, &len, tmp, cstr)) {
        errOut = "EINVAL: unsupported write data";
        return false;
    }
    std::ios::openmode mode = std::ios::binary | (append ? std::ios::app : std::ios::trunc);
    std::ofstream ofs(p, mode);
    bool ok = false;
    if (ofs) {
        if (len > 0) ofs.write(reinterpret_cast<const char *>(ptr), static_cast<std::streamsize>(len));
        ok = ofs.good();
    }
    if (cstr) JS_FreeCString(ctx, cstr);
    if (!ok) errOut = "EIO: failed writing file: " + raw;
    return ok;
}

JSValue js_fs_writeFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, writeFileImpl(ctx, argc, argv, err, false));
}

JSValue js_fs_writeFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!writeFileImpl(ctx, argc, argv, err, false)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_appendFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, writeFileImpl(ctx, argc, argv, err, true));
}

JSValue js_fs_appendFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!writeFileImpl(ctx, argc, argv, err, true)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_mkdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    return JS_NewBool(ctx, mkdirRecursivePosix(p));
}

JSValue js_fs_mkdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "mkdir: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    if (!mkdirRecursivePosix(p)) return makeRejectedPromise(ctx, "EIO: mkdir failed: " + raw);
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_rmSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    if (p.empty() || isUserStorageRootDir(p)) return JS_FALSE;
    return JS_NewBool(ctx, removeRecursivePosix(p));
}

JSValue js_fs_rm(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "rm: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    if (p.empty() || isUserStorageRootDir(p) || !removeRecursivePosix(p)) {
        return makeRejectedPromise(ctx, "EIO: rm failed: " + raw);
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_fs_unlinkSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string p = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    return JS_NewBool(ctx, !p.empty() && (::unlink(p.c_str()) == 0 || errno == ENOENT));
}

JSValue js_fs_unlink(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return makeResolvedPromise(ctx, js_fs_unlinkSync(ctx, thisVal, argc, argv));
}

JSValue js_fs_rmdir(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return js_fs_rm(ctx, thisVal, argc, argv);
}

static bool renameFileImpl(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2) return false;
    std::string oldP = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), true);
    std::string newP = resolveFsPath(ctx, extractFsPathArg(ctx, argv[1]), true);
    if (oldP.empty() || newP.empty() || !ensureParentDirPosix(newP)) return false;
    return ::rename(oldP.c_str(), newP.c_str()) == 0;
}

JSValue js_fs_renameSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return JS_NewBool(ctx, renameFileImpl(ctx, argc, argv));
}

JSValue js_fs_rename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return makeRejectedPromise(ctx, "rename: missing arguments");
    if (!renameFileImpl(ctx, argc, argv)) {
        return makeRejectedPromise(ctx, "EIO: rename failed");
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

static bool copyFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut) {
    if (argc < 2) { errOut = "copyFile: missing arguments"; return false; }
    std::string srcP = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    std::string dstRaw = extractFsPathArg(ctx, argv[1]);
    std::string dstP = resolveFsPath(ctx, dstRaw, true);
    if (srcP.empty() || dstP.empty() || !ensureParentDirPosix(dstP)) {
        errOut = "EACCES: invalid copyFile path";
        return false;
    }
    bool allowOverwrite = true;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        if (JS_IsBool(argv[2])) {
            allowOverwrite = (JS_ToBool(ctx, argv[2]) > 0);
        } else if (JS_IsNumber(argv[2])) {
            int32_t flags = 0;
            JS_ToInt32(ctx, &flags, argv[2]);
            if ((flags & 1) != 0) allowOverwrite = false; // Node COPYFILE_EXCL
        }
    }
    if (!allowOverwrite && ::access(dstP.c_str(), F_OK) == 0) {
        errOut = "EEXIST: destination file already exists: " + dstRaw;
        return false;
    }
    std::ifstream ifs(srcP, std::ios::binary);
    if (!ifs) {
        errOut = "ENOENT: cannot open source file";
        return false;
    }
    std::ofstream ofs(dstP, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        errOut = "EIO: cannot open destination file";
        return false;
    }
    char buf[32768];
    while (ifs) {
        ifs.read(buf, sizeof(buf));
        std::streamsize n = ifs.gcount();
        if (n > 0) {
            ofs.write(buf, n);
            if (!ofs) { errOut = "EIO: copyFile write failed"; return false; }
        }
    }
    ofs.flush();
    return ofs.good();
}

JSValue js_fs_copyFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, copyFileImpl(ctx, argc, argv, err));
}

JSValue js_fs_copyFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!copyFileImpl(ctx, argc, argv, err)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_TRUE);
}

static bool readRangeImpl(JSContext *ctx, int argc, JSValueConst *argv, std::vector<uint8_t> &out, std::string &errOut) {
    out.clear();
    if (argc < 3) { errOut = "readRange: expected (path, offset, length)"; return false; }
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    int64_t offset = 0;
    int64_t length = 0;
    JS_ToInt64(ctx, &offset, argv[1]);
    JS_ToInt64(ctx, &length, argv[2]);
    if (p.empty() || offset < 0 || length < 0) {
        errOut = "EINVAL: invalid readRange arguments";
        return false;
    }
    size_t want = static_cast<size_t>(std::min<int64_t>(length, 16LL * 1024LL * 1024LL));
    int fd = ::open(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        errOut = "ENOENT: cannot open file: " + raw;
        return false;
    }
    out.resize(want);
    size_t got = 0;
    while (got < want) {
        ssize_t n = ::pread(fd, out.data() + got, want - got, static_cast<off_t>(offset + static_cast<int64_t>(got)));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        got += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(got);
    return true;
}

JSValue js_fs_readRangeSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::vector<uint8_t> buf;
    std::string err;
    if (!readRangeImpl(ctx, argc, argv, buf, err)) return JS_UNDEFINED;
    return JS_NewArrayBufferCopy(ctx, buf.data(), buf.size());
}

JSValue js_fs_readRange(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::vector<uint8_t> buf;
    std::string err;
    if (!readRangeImpl(ctx, argc, argv, buf, err)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, JS_NewArrayBufferCopy(ctx, buf.data(), buf.size()));
}

JSValue js_fs_writeRangeSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 3) return JS_NewInt32(ctx, -1);
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, true);
    int64_t offset = 0;
    JS_ToInt64(ctx, &offset, argv[1]);
    if (p.empty() || offset < 0 || !ensureParentDirPosix(p)) return JS_NewInt32(ctx, -1);
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    std::string tmp;
    const char *cstr = nullptr;
    if (!extractBinaryData(ctx, argv[2], &ptr, &len, tmp, cstr)) {
        return JS_NewInt32(ctx, -1);
    }
    int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    int64_t written = -1;
    if (fd >= 0) {
        size_t done = 0;
        bool ok = true;
        while (done < len) {
            ssize_t n = ::pwrite(fd, ptr + done, len - done, static_cast<off_t>(offset + static_cast<int64_t>(done)));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                ok = false;
                break;
            }
            done += static_cast<size_t>(n);
        }
        ::close(fd);
        if (ok) written = static_cast<int64_t>(done);
    }
    if (cstr) JS_FreeCString(ctx, cstr);
    return JS_NewInt64(ctx, written);
}

static JSValue buildStatfsObject(JSContext *ctx, const std::string &rawPath,
                                 bool allowFallback, std::string &errOut) {
    const bool hasExplicit = !rawPath.empty();
    std::string p = resolveFsPath(ctx, hasExplicit ? rawPath : "data://", false);
    if (p.empty() && allowFallback) p = "/userdisk";
    struct statvfs vfs{};
    if (p.empty() || ::statvfs(p.c_str(), &vfs) != 0) {
        if (!allowFallback ||
            (::statvfs("/userdisk", &vfs) != 0 && ::statvfs("/", &vfs) != 0)) {
            errOut = std::string("can not statvfs ") + (p.empty() ? rawPath : p) +
                     ", error: " + std::strerror(errno);
            return JS_UNDEFINED;
        }
    }
    const double fr = static_cast<double>(vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize);
    const double totalBytes = static_cast<double>(vfs.f_blocks) * fr;
    const double freeBytes = static_cast<double>(vfs.f_bfree) * fr;
    const double availBytes = static_cast<double>(vfs.f_bavail) * fr;
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "total", JS_NewFloat64(ctx, totalBytes));
    JS_SetPropertyStr(ctx, obj, "free", JS_NewFloat64(ctx, freeBytes));
    JS_SetPropertyStr(ctx, obj, "avail", JS_NewFloat64(ctx, availBytes));
    JS_SetPropertyStr(ctx, obj, "bsize", JS_NewFloat64(ctx, fr));
    JS_SetPropertyStr(ctx, obj, "blocks", JS_NewFloat64(ctx, static_cast<double>(vfs.f_blocks)));
    JS_SetPropertyStr(ctx, obj, "bfree", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bfree)));
    JS_SetPropertyStr(ctx, obj, "bavail", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bavail)));
    JS_SetPropertyStr(ctx, obj, "totalBytes", JS_NewFloat64(ctx, totalBytes));
    JS_SetPropertyStr(ctx, obj, "freeBytes", JS_NewFloat64(ctx, freeBytes));
    JS_SetPropertyStr(ctx, obj, "availableBytes", JS_NewFloat64(ctx, availBytes));
    return obj;
}

JSValue js_fs_statvfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = buildStatfsObject(ctx, raw, true, err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue js_fs_statfsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = buildStatfsObject(ctx, raw, raw.empty(), err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue js_fs_statfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = buildStatfsObject(ctx, raw, raw.empty(), err);
    if (JS_IsUndefined(obj)) return makeRejectedPromise(ctx, err);
    return makeResolvedPromise(ctx, obj);
}

// ======================= "path" module =======================
static std::vector<std::string> extractPathArgs(JSContext *ctx, int argc, JSValueConst *argv) {
    std::vector<std::string> parts;
    parts.reserve(static_cast<size_t>(std::max(0, argc)));
    for (int i = 0; i < argc; ++i) {
        if (JS_IsUndefined(argv[i]) || JS_IsNull(argv[i])) continue;
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            parts.emplace_back(s);
            JS_FreeCString(ctx, s);
        }
    }
    return parts;
}

JSValue js_path_join(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string out = pathutil::joinPosixPaths(extractPathArgs(ctx, argc, argv));
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_dirname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, ".");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string out = pathutil::dirnamePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_basename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string raw(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    std::string ext;
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *es = JS_ToCString(ctx, argv[1]);
        if (es) { ext = es; JS_FreeCString(ctx, es); }
    }
    std::string out = pathutil::basenamePosixPath(raw, ext);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_extname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string out = pathutil::extnamePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_normalize(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, ".");
    const char *s = JS_ToCString(ctx, argv[0]);
    std::string out = pathutil::normalizePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_resolve(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string base = resolveFsPath(ctx, "", false);
    std::string out = pathutil::resolvePosixPaths(extractPathArgs(ctx, argc, argv), base);
    return JS_NewStringLen(ctx, out.data(), out.size());
}

JSValue js_path_isAbsolute(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *s = JS_ToCString(ctx, argv[0]);
    bool abs = pathutil::isAbsolutePosixPath(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return JS_NewBool(ctx, abs);
}

JSValue js_path_parse(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw;
    if (argc >= 1) {
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { raw = s; JS_FreeCString(ctx, s); }
    }
    std::string root = pathutil::isAbsolutePosixPath(raw) ? "/" : "";
    std::string dir = raw.empty() ? "" : pathutil::dirnamePosixPath(raw);
    if (dir == "." && raw.find('/') == std::string::npos && raw.find('\\') == std::string::npos) {
        dir.clear();
    }
    std::string base = pathutil::basenamePosixPath(raw);
    if (base.empty() && root == "/") base.clear();
    std::string ext = pathutil::extnamePosixPath(raw);
    std::string name = (!ext.empty() && base.size() >= ext.size())
        ? base.substr(0, base.size() - ext.size())
        : base;
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "root", JS_NewStringLen(ctx, root.data(), root.size()));
    JS_SetPropertyStr(ctx, obj, "dir", JS_NewStringLen(ctx, dir.data(), dir.size()));
    JS_SetPropertyStr(ctx, obj, "base", JS_NewStringLen(ctx, base.data(), base.size()));
    JS_SetPropertyStr(ctx, obj, "ext", JS_NewStringLen(ctx, ext.data(), ext.size()));
    JS_SetPropertyStr(ctx, obj, "name", JS_NewStringLen(ctx, name.data(), name.size()));
    return obj;
}

JSValue js_path_format(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewString(ctx, "");
    std::string dir = extractOptStrProp(ctx, argv[0], "dir", "");
    std::string root = extractOptStrProp(ctx, argv[0], "root", "");
    std::string base = extractOptStrProp(ctx, argv[0], "base", "");
    if (base.empty()) {
        std::string name = extractOptStrProp(ctx, argv[0], "name", "");
        std::string ext = extractOptStrProp(ctx, argv[0], "ext", "");
        if (!ext.empty() && ext[0] != '.') ext.insert(ext.begin(), '.');
        base = name + ext;
    }
    std::string prefix = !dir.empty() ? dir : root;
    std::string out;
    if (prefix.empty()) {
        out = base;
    } else if (prefix.back() == '/' || prefix.back() == '\\') {
        out = prefix + base;
    } else {
        out = prefix + "/" + base;
    }
    return JS_NewStringLen(ctx, out.data(), out.size());
}

// ======================= "storage" module =======================
static std::string serializeJsStorageValue(JSContext *ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return "";
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        std::string out(s ? s : "");
        if (s) JS_FreeCString(ctx, s);
        return out;
    }
    if (JS_IsObject(v)) {
        JSValue json = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(json) && JS_IsString(json)) {
            const char *s = JS_ToCString(ctx, json);
            std::string out(s ? s : "");
            if (s) JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, json);
            return out;
        }
        if (JS_IsException(json)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, json);
    }
    const char *s = JS_ToCString(ctx, v);
    std::string out(s ? s : "");
    if (s) JS_FreeCString(ctx, s);
    return out;
}

JSValue js_storage_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = extractOptStrProp(ctx, argv[0], "key", "");
        bool found = false;
        std::string val = (dom && !key.empty()) ? dom->storageGet(key, found) : "";
        JSValue dataVal = JS_UNDEFINED;
        bool hasDefault = false;
        if (found) {
            dataVal = JS_NewString(ctx, val.c_str());
        } else {
            JSValue defProp = JS_GetPropertyStr(ctx, argv[0], "default");
            hasDefault = !JS_IsUndefined(defProp);
            dataVal = hasDefault ? defProp : JS_NewString(ctx, "");
        }
        bool ok = found || hasDefault;
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_NewBool(ctx, ok));
        JS_SetPropertyStr(ctx, res, "error", JS_NewInt32(ctx, ok ? 0 : 1));
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, ok ? 0 : -1));
        JS_SetPropertyStr(ctx, res, "data", dataVal);
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    std::string key;
    if (argc > 0) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { key = ks; JS_FreeCString(ctx, ks); }
    }
    bool found = false;
    std::string val = (dom && !key.empty()) ? dom->storageGet(key, found) : "";
    if (found) {
        return makeResolvedPromise(ctx, JS_NewString(ctx, val.c_str()));
    }
    if (argc > 1 && !JS_IsUndefined(argv[1])) {
        return makeResolvedPromise(ctx, JS_DupValue(ctx, argv[1]));
    }
    return makeResolvedPromise(ctx, JS_NewString(ctx, ""));
}

JSValue js_storage_set(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = extractOptStrProp(ctx, argv[0], "key", "");
        JSValue raw = JS_GetPropertyStr(ctx, argv[0], "data");
        if (JS_IsUndefined(raw)) {
            JS_FreeValue(ctx, raw);
            raw = JS_GetPropertyStr(ctx, argv[0], "value");
        }
        if (dom && !key.empty()) dom->storageSet(key, serializeJsStorageValue(ctx, raw));
        JS_FreeValue(ctx, raw);
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    if (dom && argc >= 2) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) {
            dom->storageSet(ks, serializeJsStorageValue(ctx, argv[1]));
            JS_FreeCString(ctx, ks);
        }
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_storage_keys(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    JSValue arr = JS_NewArray(ctx);
    if (dom) {
        auto keys = dom->storageKeys();
        for (uint32_t i = 0; i < keys.size(); ++i) {
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, keys[i].c_str()));
        }
    }
    if (argc > 0 && (JS_IsObject(argv[0]) || JS_IsFunction(ctx, argv[0]))) {
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, res, "data", JS_DupValue(ctx, arr));
        JS_SetPropertyStr(ctx, res, "keys", arr);
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    return makeResolvedPromise(ctx, arr);
}

JSValue js_storage_remove(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = extractOptStrProp(ctx, argv[0], "key", "");
        if (dom && !key.empty()) dom->storageRemove(key);
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    if (dom && argc > 0) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { dom->storageRemove(ks); JS_FreeCString(ctx, ks); }
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_storage_clear(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (DomBridge *dom = DomBridge::fromContext(ctx)) dom->storageClear();
    if (argc > 0 && (JS_IsObject(argv[0]) || JS_IsFunction(ctx, argv[0]))) {
        JSValue res = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, res, "success", JS_TRUE);
        JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        invokeSuccessIfPresent(ctx, argc, argv, res);
        return makeResolvedPromise(ctx, res);
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_storage_getItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (!dom || argc < 1) return JS_NULL;
    const char *ks = JS_ToCString(ctx, argv[0]);
    if (!ks) return JS_NULL;
    bool found = false;
    std::string val = dom->storageGet(ks, found);
    JS_FreeCString(ctx, ks);
    return found ? JS_NewString(ctx, val.c_str()) : JS_NULL;
}

JSValue js_storage_setItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (dom && argc >= 2) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { dom->storageSet(ks, serializeJsStorageValue(ctx, argv[1])); JS_FreeCString(ctx, ks); }
    }
    return JS_UNDEFINED;
}

JSValue js_storage_removeItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (dom && argc >= 1) {
        const char *ks = JS_ToCString(ctx, argv[0]);
        if (ks) { dom->storageRemove(ks); JS_FreeCString(ctx, ks); }
    }
    return JS_UNDEFINED;
}

JSValue js_storage_clearSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (DomBridge *dom = DomBridge::fromContext(ctx)) dom->storageClear();
    return JS_UNDEFINED;
}

JSValue js_storage_keysSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    JSValue arr = JS_NewArray(ctx);
    if (dom) {
        auto keys = dom->storageKeys();
        for (uint32_t i = 0; i < keys.size(); ++i) {
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, keys[i].c_str()));
        }
    }
    return arr;
}

// ======================= "crypto" module (RFC 1321 MD5 + Hash class) =======================
struct Md5Ctx {
    uint32_t state[4];
    uint64_t countBytes;
    uint8_t buffer[64];

    void init() {
        state[0] = 0x67452301U;
        state[1] = 0xefcdab89U;
        state[2] = 0x98badcfeU;
        state[3] = 0x10325476U;
        countBytes = 0;
        memset(buffer, 0, sizeof(buffer));
    }

    static uint32_t rotl(uint32_t x, uint32_t n) { return (x << n) | (x >> (32U - n)); }

    void transform(const uint8_t block[64]) {
        static const uint32_t kS[64] = {
            7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
            5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
            4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
            6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
        };
        static const uint32_t kT[64] = {
            0xd76aa478U,0xe8c7b756U,0x242070dbU,0xc1bdceeeU,0xf57c0fafU,0x4787c62aU,0xa8304613U,0xfd469501U,
            0x698098d8U,0x8b44f7afU,0xffff5bb1U,0x895cd7beU,0x6b901122U,0xfd987193U,0xa679438eU,0x49b40821U,
            0xf61e2562U,0xc040b340U,0x265e5a51U,0xe9b6c7aaU,0xd62f105dU,0x02441453U,0xd8a1e681U,0xe7d3fbc8U,
            0x21e1cde6U,0xc33707d6U,0xf4d50d87U,0x455a14edU,0xa9e3e905U,0xfcefa3f8U,0x676f02d9U,0x8d2a4c8aU,
            0xfffa3942U,0x8771f681U,0x6d9d6122U,0xfde5380cU,0xa4beea44U,0x4bdecfa9U,0xf6bb4b60U,0xbebfbc70U,
            0x289b7ec6U,0xeaa127faU,0xd4ef3085U,0x04881d05U,0xd9d4d039U,0xe6db99e5U,0x1fa27cf8U,0xc4ac5665U,
            0xf4292244U,0x432aff97U,0xab9423a7U,0xfc93a039U,0x655b59c3U,0x8f0ccc92U,0xffeff47dU,0x85845dd1U,
            0x6fa87e4fU,0xfe2ce6e0U,0xa3014314U,0x4e0811a1U,0xf7537e82U,0xbd3af235U,0x2ad7d2bbU,0xeb86d391U
        };
        uint32_t m[16];
        for (int i = 0; i < 16; ++i) {
            m[i] = static_cast<uint32_t>(block[i * 4]) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t f = 0, g = 0;
            if (i < 16) {
                f = (b & c) | ((~b) & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | ((~d) & c);
                g = (5U * i + 1U) % 16U;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3U * i + 5U) % 16U;
            } else {
                f = c ^ (b | (~d));
                g = (7U * i) % 16U;
            }
            uint32_t nextD = d;
            d = c;
            c = b;
            b = b + rotl(a + f + kT[i] + m[g], kS[i]);
            a = nextD;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    }

    void update(const uint8_t *data, size_t len) {
        size_t idx = static_cast<size_t>(countBytes & 63U);
        countBytes += len;
        size_t i = 0;
        if (idx > 0 && idx + len >= 64U) {
            size_t part = 64U - idx;
            memcpy(buffer + idx, data, part);
            transform(buffer);
            i = part;
            idx = 0;
        }
        while (i + 64U <= len) {
            transform(data + i);
            i += 64U;
        }
        if (i < len) {
            memcpy(buffer + idx, data + i, len - i);
        }
    }

    void finalRaw(uint8_t out[16]) {
        uint64_t totalBits = countBytes * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while ((countBytes & 63U) != 56U) update(&zero, 1);
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) lenBytes[i] = static_cast<uint8_t>((totalBits >> (8 * i)) & 0xffU);
        update(lenBytes, 8);
        for (int i = 0; i < 4; ++i) {
            uint32_t w = state[i];
            for (int b = 0; b < 4; ++b) {
                out[i * 4 + b] = static_cast<uint8_t>((w >> (8 * b)) & 0xffU);
            }
        }
    }

    std::string finalHex() {
        uint8_t raw[16];
        finalRaw(raw);
        static const char kHex[] = "0123456789abcdef";
        std::string out(32, '0');
        for (int i = 0; i < 16; ++i) {
            out[i * 2] = kHex[(raw[i] >> 4) & 0xf];
            out[i * 2 + 1] = kHex[raw[i] & 0xf];
        }
        return out;
    }
};

struct Sha1Ctx {
    uint32_t state[5];
    uint64_t countBytes;
    uint8_t buffer[64];

    void init() {
        state[0] = 0x67452301U;
        state[1] = 0xEFCDAB89U;
        state[2] = 0x98BADCFEU;
        state[3] = 0x10325476U;
        state[4] = 0xC3D2E1F0U;
        countBytes = 0;
        memset(buffer, 0, sizeof(buffer));
    }

    static uint32_t rotl(uint32_t x, uint32_t n) { return (x << n) | (x >> (32U - n)); }

    void transform(const uint8_t block[64]) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999U;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1U;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCU;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6U;
            }
            uint32_t tmp = rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rotl(b, 30);
            b = a;
            a = tmp;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
    }

    void update(const uint8_t *data, size_t len) {
        size_t idx = static_cast<size_t>(countBytes & 63U);
        countBytes += len;
        size_t i = 0;
        if (idx > 0 && idx + len >= 64U) {
            size_t part = 64U - idx;
            memcpy(buffer + idx, data, part);
            transform(buffer);
            i = part;
            idx = 0;
        }
        while (i + 64U <= len) {
            transform(data + i);
            i += 64U;
        }
        if (i < len) {
            memcpy(buffer + idx, data + i, len - i);
        }
    }

    void finalRaw(uint8_t out[20]) {
        uint64_t totalBits = countBytes * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while ((countBytes & 63U) != 56U) update(&zero, 1);
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) lenBytes[i] = static_cast<uint8_t>((totalBits >> (56 - 8 * i)) & 0xffU);
        update(lenBytes, 8);
        for (int i = 0; i < 5; ++i) {
            out[i * 4] = static_cast<uint8_t>((state[i] >> 24) & 0xffU);
            out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xffU);
            out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xffU);
            out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xffU);
        }
    }
};

struct Sha256Ctx {
    uint32_t state[8];
    uint64_t countBytes;
    uint8_t buffer[64];

    void init() {
        state[0] = 0x6a09e667U; state[1] = 0xbb67ae85U;
        state[2] = 0x3c6ef372U; state[3] = 0xa54ff53aU;
        state[4] = 0x510e527fU; state[5] = 0x9b05688cU;
        state[6] = 0x1f83d9abU; state[7] = 0x5be0cd19U;
        countBytes = 0;
        memset(buffer, 0, sizeof(buffer));
    }

    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32U - n)); }

    void transform(const uint8_t block[64]) {
        static const uint32_t kK[64] = {
            0x428a2f98U,0x71374491U,0xb5c0fbcfU,0xe9b5dba5U,0x3956c25bU,0x59f111f1U,0x923f82a4U,0xab1c5ed5U,
            0xd807aa98U,0x12835b01U,0x243185beU,0x550c7dc3U,0x72be5d74U,0x80deb1feU,0x9bdc06a7U,0xc19bf174U,
            0xe49b69c1U,0xefbe4786U,0x0fc19dc6U,0x240ca1ccU,0x2de92c6fU,0x4a7484aaU,0x5cb0a9dcU,0x76f988daU,
            0x983e5152U,0xa831c66dU,0xb00327c8U,0xbf597fc7U,0xc6e00bf3U,0xd5a79147U,0x06ca6351U,0x14292967U,
            0x27b70a85U,0x2e1b2138U,0x4d2c6dfcU,0x53380d13U,0x650a7354U,0x766a0abbU,0x81c2c92eU,0x92722c85U,
            0xa2bfe8a1U,0xa81a664bU,0xc24b8b70U,0xc76c51a3U,0xd192e819U,0xd6990624U,0xf40e3585U,0x106aa070U,
            0x19a4c116U,0x1e376c08U,0x2748774cU,0x34b0bcb5U,0x391c0cb3U,0x4ed8aa4aU,0x5b9cca4fU,0x682e6ff3U,
            0x748f82eeU,0x78a5636fU,0x84c87814U,0x8cc70208U,0x90befffaU,0xa4506cebU,0xbef9a3f7U,0xc67178f2U,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + kK[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }

    void update(const uint8_t *data, size_t len) {
        size_t idx = static_cast<size_t>(countBytes & 63U);
        countBytes += len;
        size_t i = 0;
        if (idx > 0 && idx + len >= 64U) {
            size_t part = 64U - idx;
            memcpy(buffer + idx, data, part);
            transform(buffer);
            i = part;
            idx = 0;
        }
        while (i + 64U <= len) {
            transform(data + i);
            i += 64U;
        }
        if (i < len) {
            memcpy(buffer + idx, data + i, len - i);
        }
    }

    void finalRaw(uint8_t out[32]) {
        uint64_t totalBits = countBytes * 8ULL;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0x00;
        while ((countBytes & 63U) != 56U) update(&zero, 1);
        uint8_t lenBytes[8];
        for (int i = 0; i < 8; ++i) lenBytes[i] = static_cast<uint8_t>((totalBits >> (56 - 8 * i)) & 0xffU);
        update(lenBytes, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4] = static_cast<uint8_t>((state[i] >> 24) & 0xffU);
            out[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xffU);
            out[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xffU);
            out[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xffU);
        }
    }
};

static std::string bytesToHex(const uint8_t *data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(len * 2, '0');
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0xf];
        out[i * 2 + 1] = kHex[data[i] & 0xf];
    }
    return out;
}

static std::string bytesToBase64(const uint8_t *data, size_t len) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t b0 = data[i];
        bool has1 = (i + 1) < len;
        bool has2 = (i + 2) < len;
        uint32_t b1 = has1 ? data[i + 1] : 0;
        uint32_t b2 = has2 ? data[i + 2] : 0;
        uint32_t t = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kB64[(t >> 18) & 0x3f]);
        out.push_back(kB64[(t >> 12) & 0x3f]);
        out.push_back(has1 ? kB64[(t >> 6) & 0x3f] : '=');
        out.push_back(has2 ? kB64[t & 0x3f] : '=');
    }
    return out;
}

static JSValue encodeDigestValue(JSContext *ctx, const uint8_t *raw, size_t len, const std::string &enc) {
    if (enc == "buffer" || enc == "arraybuffer" || enc == "binary") {
        return JS_NewArrayBufferCopy(ctx, raw, len);
    }
    if (enc == "base64") {
        std::string b64 = bytesToBase64(raw, len);
        return JS_NewStringLen(ctx, b64.data(), b64.size());
    }
    std::string hex = bytesToHex(raw, len);
    return JS_NewStringLen(ctx, hex.data(), hex.size());
}

static std::string normalizeHashAlg(const std::string &raw) {
    std::string out;
    for (unsigned char ch : raw) {
        if (ch == '-' || ch == '_') continue;
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (out == "sha1" || out == "sha256" || out == "md5") return out;
    return "md5";
}

static JSClassID g_hashClassId = 0;
struct HashWrap {
    std::string alg = "md5";
    Md5Ctx md5;
    Sha1Ctx sha1;
    Sha256Ctx sha256;

    void init(const std::string &a) {
        alg = normalizeHashAlg(a);
        md5.init();
        sha1.init();
        sha256.init();
    }

    void update(const uint8_t *data, size_t len) {
        if (alg == "sha256") sha256.update(data, len);
        else if (alg == "sha1") sha1.update(data, len);
        else md5.update(data, len);
    }

    size_t finishCopy(uint8_t out[32]) const {
        if (alg == "sha256") {
            Sha256Ctx c = sha256;
            c.finalRaw(out);
            return 32;
        }
        if (alg == "sha1") {
            Sha1Ctx c = sha1;
            c.finalRaw(out);
            return 20;
        }
        Md5Ctx c = md5;
        c.finalRaw(out);
        return 16;
    }
};
static void hashFinalizer(JSRuntime *, JSValue val) {
    if (auto *hw = static_cast<HashWrap *>(JS_GetOpaque(val, g_hashClassId))) delete hw;
}
static JSClassDef g_hashClassDef = {"Hash", hashFinalizer, nullptr, nullptr, nullptr};

static void ensureHashClassRegistered(JSContext *ctx) {
    if (g_hashClassId == 0) JS_NewClassID(&g_hashClassId);
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_hashClassId)) {
        JS_NewClass(rt, g_hashClassId, &g_hashClassDef);
    }
}

static bool computeFileHashRaw(const std::string &path, const std::string &alg, uint8_t out[32], size_t &outLen) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    HashWrap hw;
    hw.init(alg);
    uint8_t buf[16384];
    while (ifs) {
        ifs.read(reinterpret_cast<char *>(buf), sizeof(buf));
        std::streamsize n = ifs.gcount();
        if (n > 0) hw.update(buf, static_cast<size_t>(n));
    }
    outLen = hw.finishCopy(out);
    return true;
}

static void hmacSha256Raw(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen, uint8_t out[32]) {
    uint8_t kBlock[64];
    memset(kBlock, 0, sizeof(kBlock));
    if (keyLen > 64) {
        Sha256Ctx kc;
        kc.init();
        kc.update(key, keyLen);
        kc.finalRaw(kBlock);
    } else if (keyLen > 0) {
        memcpy(kBlock, key, keyLen);
    }
    uint8_t iPad[64], oPad[64];
    for (int i = 0; i < 64; ++i) {
        iPad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x36U);
        oPad[i] = static_cast<uint8_t>(kBlock[i] ^ 0x5cU);
    }
    uint8_t inner[32];
    Sha256Ctx ic;
    ic.init();
    ic.update(iPad, 64);
    if (dataLen > 0) ic.update(data, dataLen);
    ic.finalRaw(inner);

    Sha256Ctx oc;
    oc.init();
    oc.update(oPad, 64);
    oc.update(inner, 32);
    oc.finalRaw(out);
}

static JSValue hashOneShotImpl(JSContext *ctx, const std::string &alg, int argc, JSValueConst *argv) {
    HashWrap hw;
    hw.init(alg);
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        const uint8_t *ptr = nullptr;
        size_t len = 0;
        std::string tmp;
        const char *cstr = nullptr;
        if (extractBinaryData(ctx, argv[0], &ptr, &len, tmp, cstr)) {
            if (len > 0) hw.update(ptr, len);
            if (cstr) JS_FreeCString(ctx, cstr);
        }
    }
    std::string enc = "hex";
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *es = JS_ToCString(ctx, argv[1]);
        if (es) { enc = es; JS_FreeCString(ctx, es); }
    }
    uint8_t raw[32];
    size_t rawLen = hw.finishCopy(raw);
    return encodeDigestValue(ctx, raw, rawLen, enc);
}

JSValue js_crypto_md5(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return hashOneShotImpl(ctx, "md5", argc, argv);
}

JSValue js_crypto_sha1(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return hashOneShotImpl(ctx, "sha1", argc, argv);
}

JSValue js_crypto_sha256(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return hashOneShotImpl(ctx, "sha256", argc, argv);
}

JSValue js_crypto_hmacSha256(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_NewString(ctx, "");
    const uint8_t *kPtr = nullptr, *dPtr = nullptr;
    size_t kLen = 0, dLen = 0;
    std::string kTmp, dTmp;
    const char *kCstr = nullptr, *dCstr = nullptr;
    if (!extractBinaryData(ctx, argv[0], &kPtr, &kLen, kTmp, kCstr)) {
        return JS_NewString(ctx, "");
    }
    if (!extractBinaryData(ctx, argv[1], &dPtr, &dLen, dTmp, dCstr)) {
        if (kCstr) JS_FreeCString(ctx, kCstr);
        return JS_NewString(ctx, "");
    }
    uint8_t out[32];
    hmacSha256Raw(kPtr, kLen, dPtr, dLen, out);
    if (kCstr) JS_FreeCString(ctx, kCstr);
    if (dCstr) JS_FreeCString(ctx, dCstr);

    std::string enc = "hex";
    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *es = JS_ToCString(ctx, argv[2]);
        if (es) { enc = es; JS_FreeCString(ctx, es); }
    }
    return encodeDigestValue(ctx, out, 32, enc);
}

JSValue js_crypto_randomBytes(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int32_t n = 16;
    if (argc >= 1) JS_ToInt32(ctx, &n, argv[0]);
    n = std::clamp<int32_t>(n, 0, 65536);
    std::vector<uint8_t> buf(static_cast<size_t>(n), 0);
    if (n > 0) {
        int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        size_t got = 0;
        if (fd >= 0) {
            while (got < buf.size()) {
                ssize_t r = ::read(fd, buf.data() + got, buf.size() - got);
                if (r <= 0) break;
                got += static_cast<size_t>(r);
            }
            ::close(fd);
        }
        if (got < buf.size()) {
            uint64_t seed = static_cast<uint64_t>(std::time(nullptr)) ^
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ctx));
            for (size_t i = got; i < buf.size(); ++i) {
                seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                buf[i] = static_cast<uint8_t>((seed >> 32) & 0xffU);
            }
        }
    }
    return JS_NewArrayBufferCopy(ctx, buf.data(), buf.size());
}

JSValue js_crypto_randomUUID(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    uint8_t b[16] = {};
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t got = 0;
        while (got < sizeof(b)) {
            ssize_t r = ::read(fd, b + got, sizeof(b) - got);
            if (r <= 0) break;
            got += static_cast<size_t>(r);
        }
        ::close(fd);
    }
    b[6] = static_cast<uint8_t>((b[6] & 0x0fU) | 0x40U);
    b[8] = static_cast<uint8_t>((b[8] & 0x3fU) | 0x80U);
    char out[40];
    snprintf(out, sizeof(out),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return JS_NewString(ctx, out);
}

JSValue js_crypto_hashFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "hashFile: missing path");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string p = resolveFsPath(ctx, raw, false);
    std::string alg = "md5";
    if (argc >= 2 && JS_IsString(argv[1])) {
        const char *as = JS_ToCString(ctx, argv[1]);
        if (as) { alg = as; JS_FreeCString(ctx, as); }
    }
    uint8_t rawHash[32];
    size_t rawLen = 0;
    if (!computeFileHashRaw(p, alg, rawHash, rawLen)) {
        return makeRejectedPromise(ctx, "ENOENT: cannot hash file: " + raw);
    }
    std::string hex = bytesToHex(rawHash, rawLen);
    return makeResolvedPromise(ctx, JS_NewString(ctx, hex.c_str()));
}

JSValue js_hash_update(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *hw = static_cast<HashWrap *>(JS_GetOpaque(thisVal, g_hashClassId));
    if (hw && argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        const uint8_t *ptr = nullptr;
        size_t len = 0;
        std::string tmp;
        const char *cstr = nullptr;
        if (extractBinaryData(ctx, argv[0], &ptr, &len, tmp, cstr)) {
            if (len > 0) hw->update(ptr, len);
            if (cstr) JS_FreeCString(ctx, cstr);
        }
    }
    return JS_DupValue(ctx, thisVal);
}

JSValue js_hash_digest(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *hw = static_cast<HashWrap *>(JS_GetOpaque(thisVal, g_hashClassId));
    if (!hw) return JS_NewString(ctx, "");
    std::string enc = "hex";
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *es = JS_ToCString(ctx, argv[0]);
        if (es) { enc = es; JS_FreeCString(ctx, es); }
    }
    uint8_t raw[32];
    size_t rawLen = hw->finishCopy(raw);
    return encodeDigestValue(ctx, raw, rawLen, enc);
}

JSValue js_hash_ctor(JSContext *ctx, JSValueConst newTarget, int argc, JSValueConst *argv) {
    ensureHashClassRegistered(ctx);
    JSValue proto = JS_IsUndefined(newTarget) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, newTarget, "prototype");
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(ctx, proto, g_hashClassId)
        : JS_NewObjectClass(ctx, g_hashClassId);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    std::string alg = "md5";
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *as = JS_ToCString(ctx, argv[0]);
        if (as) { alg = as; JS_FreeCString(ctx, as); }
    }
    auto *hw = new HashWrap();
    hw->init(alg);
    JS_SetOpaque(obj, hw);
    JS_SetPropertyStr(ctx, obj, "update", JS_NewCFunction(ctx, js_hash_update, "update", 1));
    JS_SetPropertyStr(ctx, obj, "digest", JS_NewCFunction(ctx, js_hash_digest, "digest", 1));
    JS_SetPropertyStr(ctx, obj, "hashFile", JS_NewCFunction(ctx, js_crypto_hashFile, "hashFile", 2));
    return obj;
}

JSValue js_crypto_createHash(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_hash_ctor(ctx, JS_UNDEFINED, argc, argv);
}

// ======================= "zip" module (ZipFile + unzip) =======================
static JSClassID g_zipClassId = 0;
struct ZipWrap { std::string path; };
static void zipFinalizer(JSRuntime *, JSValue val) {
    if (auto *zw = static_cast<ZipWrap *>(JS_GetOpaque(val, g_zipClassId))) delete zw;
}
static JSClassDef g_zipClassDef = {"ZipFile", zipFinalizer, nullptr, nullptr, nullptr};

static void ensureZipClassRegistered(JSContext *ctx) {
    if (g_zipClassId == 0) JS_NewClassID(&g_zipClassId);
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_zipClassId)) {
        JS_NewClass(rt, g_zipClassId, &g_zipClassDef);
    }
}

static JSValue extractZipPromise(JSContext *ctx, const std::string &rawZip, const std::string &rawDest) {
    std::string zipPath = resolveFsPath(ctx, rawZip, false);
    std::string destDir = resolveFsPath(ctx, rawDest, true);
    if (zipPath.empty() || destDir.empty()) return makeRejectedPromise(ctx, "zip: invalid path");
    mkdirRecursivePosix(destDir);
    std::string err;
    if (!PackageManager::extractZipArchive(zipPath, destDir, err)) {
        return makeRejectedPromise(ctx, err.empty() ? "zip: extract failed" : err);
    }
    return makeResolvedPromise(ctx, JS_TRUE);
}

JSValue js_zip_extractall(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *zw = static_cast<ZipWrap *>(JS_GetOpaque(thisVal, g_zipClassId));
    if (!zw) return makeRejectedPromise(ctx, "ZipFile: invalid handle");
    std::string dest = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : "";
    return extractZipPromise(ctx, zw->path, dest);
}

JSValue js_zip_ctor(JSContext *ctx, JSValueConst newTarget, int argc, JSValueConst *argv) {
    ensureZipClassRegistered(ctx);
    JSValue proto = JS_IsUndefined(newTarget) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, newTarget, "prototype");
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(ctx, proto, g_zipClassId)
        : JS_NewObjectClass(ctx, g_zipClassId);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    auto *zw = new ZipWrap();
    if (argc >= 1) zw->path = extractFsPathArg(ctx, argv[0]);
    JS_SetOpaque(obj, zw);
    JS_SetPropertyStr(ctx, obj, "extractall", JS_NewCFunction(ctx, js_zip_extractall, "extractall", 1));
    JS_SetPropertyStr(ctx, obj, "extractAll", JS_NewCFunction(ctx, js_zip_extractall, "extractAll", 1));
    return obj;
}

JSValue js_zip_unzip(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return makeRejectedPromise(ctx, "unzip: missing zipPath or destDir");
    return extractZipPromise(ctx, extractFsPathArg(ctx, argv[0]), extractFsPathArg(ctx, argv[1]));
}

JSValue js_zip_packDir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return makeRejectedPromise(ctx, "packDir: missing srcDir or outZipPath");
    std::string srcDir = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    std::string outZip = resolveFsPath(ctx, extractFsPathArg(ctx, argv[1]), true);
    if (srcDir.empty() || outZip.empty()) {
        return makeRejectedPromise(ctx, "EACCES: invalid packDir path");
    }
    int fileCount = 0;
    size_t byteSize = 0;
    std::string err;
    if (!PackageManager::packDirectoryToZip(srcDir, outZip, fileCount, byteSize, err)) {
        return makeRejectedPromise(ctx, err.empty() ? "zip: packDir failed" : err);
    }
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "ok", JS_TRUE);
    JS_SetPropertyStr(ctx, res, "fileCount", JS_NewInt32(ctx, fileCount));
    JS_SetPropertyStr(ctx, res, "byteSize", JS_NewFloat64(ctx, static_cast<double>(byteSize)));
    return makeResolvedPromise(ctx, res);
}

JSValue js_zip_list(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return makeRejectedPromise(ctx, "zip.list: missing zipPath");
    std::string zipPath = resolveFsPath(ctx, extractFsPathArg(ctx, argv[0]), false);
    if (zipPath.empty()) return makeRejectedPromise(ctx, "zip.list: invalid path");
    std::vector<PackageManager::ZipEntrySummary> entries;
    std::string err;
    if (!PackageManager::listZipEntries(zipPath, entries, err)) {
        return makeRejectedPromise(ctx, err.empty() ? "zip.list failed" : err);
    }
    JSValue arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < entries.size(); ++i) {
        const auto &e = entries[i];
        JSValue item = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, item, "name", JS_NewString(ctx, e.name.c_str()));
        JS_SetPropertyStr(ctx, item, "size", JS_NewFloat64(ctx, static_cast<double>(e.uncompressedSize)));
        JS_SetPropertyStr(ctx, item, "compressedSize", JS_NewFloat64(ctx, static_cast<double>(e.compressedSize)));
        JS_SetPropertyStr(ctx, item, "isDirectory", JS_NewBool(ctx, e.isDirectory));
        JS_SetPropertyUint32(ctx, arr, i, item);
    }
    return makeResolvedPromise(ctx, arr);
}

// ======================= "sqlite3" module (dlopen libsqlite3.so.0) =======================
struct SqliteApi {
    bool loaded = false;
    void *handle = nullptr;
    int (*open_v2)(const char *, void **, int, const char *) = nullptr;
    int (*close_v2)(void *) = nullptr;
    const char *(*errmsg)(void *) = nullptr;
    int (*prepare_v2)(void *, const char *, int, void **, const char **) = nullptr;
    int (*finalize)(void *) = nullptr;
    int (*step)(void *) = nullptr;
    int (*reset)(void *) = nullptr;
    int (*clear_bindings)(void *) = nullptr;
    int (*column_count)(void *) = nullptr;
    const char *(*column_name)(void *, int) = nullptr;
    int (*column_type)(void *, int) = nullptr;
    int64_t (*column_int64)(void *, int) = nullptr;
    double (*column_double)(void *, int) = nullptr;
    const unsigned char *(*column_text)(void *, int) = nullptr;
    const void *(*column_blob)(void *, int) = nullptr;
    int (*column_bytes)(void *, int) = nullptr;
    int (*bind_parameter_count)(void *) = nullptr;
    const char *(*bind_parameter_name)(void *, int) = nullptr;
    int (*bind_parameter_index)(void *, const char *) = nullptr;
    int (*bind_null)(void *, int) = nullptr;
    int (*bind_int64)(void *, int, int64_t) = nullptr;
    int (*bind_double)(void *, int, double) = nullptr;
    int (*bind_text)(void *, int, const char *, int, void (*)(void *)) = nullptr;
    int (*bind_blob)(void *, int, const void *, int, void (*)(void *)) = nullptr;
    int (*changes)(void *) = nullptr;
    int64_t (*last_insert_rowid)(void *) = nullptr;
};

static SqliteApi &getSqliteApi() {
    static SqliteApi api;
    static std::once_flag once;
    std::call_once(once, []() {
        void *h = dlopen("libsqlite3.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!h) h = dlopen("libsqlite3.so", RTLD_LAZY | RTLD_LOCAL);
        if (!h) {
            fprintf(stderr, "[OpenFalcon] sqlite3 dlopen failed: %s\n", dlerror());
            return;
        }
        api.handle = h;
        auto sym = [h](const char *n) { return dlsym(h, n); };
        api.open_v2 = reinterpret_cast<decltype(api.open_v2)>(sym("sqlite3_open_v2"));
        api.close_v2 = reinterpret_cast<decltype(api.close_v2)>(sym("sqlite3_close_v2"));
        api.errmsg = reinterpret_cast<decltype(api.errmsg)>(sym("sqlite3_errmsg"));
        api.prepare_v2 = reinterpret_cast<decltype(api.prepare_v2)>(sym("sqlite3_prepare_v2"));
        api.finalize = reinterpret_cast<decltype(api.finalize)>(sym("sqlite3_finalize"));
        api.step = reinterpret_cast<decltype(api.step)>(sym("sqlite3_step"));
        api.reset = reinterpret_cast<decltype(api.reset)>(sym("sqlite3_reset"));
        api.clear_bindings = reinterpret_cast<decltype(api.clear_bindings)>(sym("sqlite3_clear_bindings"));
        api.column_count = reinterpret_cast<decltype(api.column_count)>(sym("sqlite3_column_count"));
        api.column_name = reinterpret_cast<decltype(api.column_name)>(sym("sqlite3_column_name"));
        api.column_type = reinterpret_cast<decltype(api.column_type)>(sym("sqlite3_column_type"));
        api.column_int64 = reinterpret_cast<decltype(api.column_int64)>(sym("sqlite3_column_int64"));
        api.column_double = reinterpret_cast<decltype(api.column_double)>(sym("sqlite3_column_double"));
        api.column_text = reinterpret_cast<decltype(api.column_text)>(sym("sqlite3_column_text"));
        api.column_blob = reinterpret_cast<decltype(api.column_blob)>(sym("sqlite3_column_blob"));
        api.column_bytes = reinterpret_cast<decltype(api.column_bytes)>(sym("sqlite3_column_bytes"));
        api.bind_parameter_count = reinterpret_cast<decltype(api.bind_parameter_count)>(sym("sqlite3_bind_parameter_count"));
        api.bind_parameter_name = reinterpret_cast<decltype(api.bind_parameter_name)>(sym("sqlite3_bind_parameter_name"));
        api.bind_parameter_index = reinterpret_cast<decltype(api.bind_parameter_index)>(sym("sqlite3_bind_parameter_index"));
        api.bind_null = reinterpret_cast<decltype(api.bind_null)>(sym("sqlite3_bind_null"));
        api.bind_int64 = reinterpret_cast<decltype(api.bind_int64)>(sym("sqlite3_bind_int64"));
        api.bind_double = reinterpret_cast<decltype(api.bind_double)>(sym("sqlite3_bind_double"));
        api.bind_text = reinterpret_cast<decltype(api.bind_text)>(sym("sqlite3_bind_text"));
        api.bind_blob = reinterpret_cast<decltype(api.bind_blob)>(sym("sqlite3_bind_blob"));
        api.changes = reinterpret_cast<decltype(api.changes)>(sym("sqlite3_changes"));
        api.last_insert_rowid = reinterpret_cast<decltype(api.last_insert_rowid)>(sym("sqlite3_last_insert_rowid"));
        api.loaded = api.open_v2 && api.close_v2 && api.prepare_v2 && api.finalize && api.step && api.reset;
    });
    return api;
}

static JSClassID g_sqliteDbClassId = 0;
static JSClassID g_sqliteStmtClassId = 0;
struct SqliteStmtWrap;
struct SqliteDbWrap {
    void *db = nullptr;
    std::vector<SqliteStmtWrap *> stmts;
};
struct SqliteStmtWrap {
    SqliteDbWrap *owner = nullptr;
    void *stmt = nullptr;
    void *db = nullptr;
};

static void sqliteDbFinalizer(JSRuntime *, JSValue val) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(val, g_sqliteDbClassId));
    if (!dw) return;
    auto &api = getSqliteApi();
    for (auto *sw : dw->stmts) {
        if (sw) {
            if (sw->stmt && api.finalize) api.finalize(sw->stmt);
            sw->stmt = nullptr;
            sw->owner = nullptr;
            sw->db = nullptr;
        }
    }
    dw->stmts.clear();
    if (dw->db && api.close_v2) api.close_v2(dw->db);
    dw->db = nullptr;
    delete dw;
}

static void sqliteStmtFinalizer(JSRuntime *, JSValue val) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(val, g_sqliteStmtClassId));
    if (!sw) return;
    auto &api = getSqliteApi();
    if (sw->stmt && api.finalize) api.finalize(sw->stmt);
    if (sw->owner) {
        auto &v = sw->owner->stmts;
        v.erase(std::remove(v.begin(), v.end(), sw), v.end());
    }
    delete sw;
}

static JSClassDef g_sqliteDbClassDef = {"Database", sqliteDbFinalizer, nullptr, nullptr, nullptr};
static JSClassDef g_sqliteStmtClassDef = {"Statement", sqliteStmtFinalizer, nullptr, nullptr, nullptr};

static void ensureSqliteClassesRegistered(JSContext *ctx) {
    if (g_sqliteDbClassId == 0) JS_NewClassID(&g_sqliteDbClassId);
    if (g_sqliteStmtClassId == 0) JS_NewClassID(&g_sqliteStmtClassId);
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_sqliteDbClassId)) JS_NewClass(rt, g_sqliteDbClassId, &g_sqliteDbClassDef);
    if (!JS_IsRegisteredClass(rt, g_sqliteStmtClassId)) JS_NewClass(rt, g_sqliteStmtClassId, &g_sqliteStmtClassDef);
}

static int bindOneSqliteParam(JSContext *ctx, const SqliteApi &api, void *stmt, int idx, JSValueConst v) {
    if (idx <= 0) return 0;
    auto transient = reinterpret_cast<void (*)(void *)>(-1);
    if (JS_IsNull(v) || JS_IsUndefined(v)) {
        return api.bind_null ? api.bind_null(stmt, idx) : 0;
    }
    if (JS_IsBool(v)) {
        return api.bind_int64 ? api.bind_int64(stmt, idx, JS_ToBool(ctx, v) ? 1 : 0) : 0;
    }
    if (JS_IsNumber(v)) {
        double d = 0.0;
        JS_ToFloat64(ctx, &d, v);
        double ip = 0.0;
        if (std::modf(d, &ip) == 0.0 && d >= -9007199254740991.0 && d <= 9007199254740991.0 && api.bind_int64) {
            return api.bind_int64(stmt, idx, static_cast<int64_t>(d));
        }
        return api.bind_double ? api.bind_double(stmt, idx, d) : 0;
    }
    if (JS_IsObject(v)) {
        size_t sz = 0;
        if (uint8_t *ab = JS_GetArrayBuffer(ctx, &sz, v)) {
            return api.bind_blob ? api.bind_blob(stmt, idx, ab, static_cast<int>(sz), transient) : 0;
        }
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    size_t slen = 0;
    const char *cs = JS_ToCStringLen(ctx, &slen, v);
    int rc = api.bind_text ? api.bind_text(stmt, idx, cs ? cs : "", static_cast<int>(slen), transient) : 0;
    if (cs) JS_FreeCString(ctx, cs);
    return rc;
}

static bool bindSqliteArgs(JSContext *ctx, const SqliteApi &api, void *stmt, int argc, JSValueConst *argv) {
    if (argc <= 0) return true;
    if (argc == 1 && JS_IsArray(ctx, argv[0])) {
        uint32_t len = 0;
        JSValue lv = JS_GetPropertyStr(ctx, argv[0], "length");
        JS_ToUint32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (uint32_t i = 0; i < len; ++i) {
            JSValue item = JS_GetPropertyUint32(ctx, argv[0], i);
            bindOneSqliteParam(ctx, api, stmt, static_cast<int>(i + 1), item);
            JS_FreeValue(ctx, item);
        }
        return true;
    }
    if (argc == 1 && JS_IsObject(argv[0])) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, argv[0], JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (uint32_t i = 0; i < len; ++i) {
                const char *k = JS_AtomToCString(ctx, tab[i].atom);
                JSValue val = JS_GetProperty(ctx, argv[0], tab[i].atom);
                if (k) {
                    int idx = api.bind_parameter_index ? api.bind_parameter_index(stmt, k) : 0;
                    if (idx == 0 && api.bind_parameter_index) {
                        for (const char *pfx : {":", "@", "$"}) {
                            std::string alt = std::string(pfx) + k;
                            idx = api.bind_parameter_index(stmt, alt.c_str());
                            if (idx > 0) break;
                        }
                    }
                    if (idx == 0) {
                        char *ep = nullptr;
                        long n = strtol(k, &ep, 10);
                        if (ep && *ep == '\0' && n > 0) idx = static_cast<int>(n);
                    }
                    if (idx > 0) bindOneSqliteParam(ctx, api, stmt, idx, val);
                    JS_FreeCString(ctx, k);
                }
                JS_FreeValue(ctx, val);
                JS_FreeAtom(ctx, tab[i].atom);
            }
            js_free(ctx, tab);
        }
        return true;
    }
    for (int i = 0; i < argc; ++i) {
        bindOneSqliteParam(ctx, api, stmt, i + 1, argv[i]);
    }
    return true;
}

static JSValue buildSqliteRow(JSContext *ctx, const SqliteApi &api, void *stmt) {
    JSValue row = JS_NewObject(ctx);
    int ncols = api.column_count ? api.column_count(stmt) : 0;
    for (int c = 0; c < ncols; ++c) {
        const char *cname = api.column_name ? api.column_name(stmt, c) : nullptr;
        if (!cname) continue;
        int ctype = api.column_type ? api.column_type(stmt, c) : 5;
        JSValue val = JS_NULL;
        if (ctype == 1 && api.column_int64) { // SQLITE_INTEGER
            val = JS_NewInt64(ctx, api.column_int64(stmt, c));
        } else if (ctype == 2 && api.column_double) { // SQLITE_FLOAT
            val = JS_NewFloat64(ctx, api.column_double(stmt, c));
        } else if (ctype == 3 && api.column_text) { // SQLITE_TEXT
            const unsigned char *t = api.column_text(stmt, c);
            int n = api.column_bytes ? api.column_bytes(stmt, c) : 0;
            val = t ? JS_NewStringLen(ctx, reinterpret_cast<const char *>(t), static_cast<size_t>(n)) : JS_NewString(ctx, "");
        } else if (ctype == 4 && api.column_blob) { // SQLITE_BLOB
            const void *b = api.column_blob(stmt, c);
            int n = api.column_bytes ? api.column_bytes(stmt, c) : 0;
            val = JS_NewArrayBufferCopy(ctx, static_cast<const uint8_t *>(b), static_cast<size_t>(std::max(0, n)));
        }
        JS_SetPropertyStr(ctx, row, cname, val);
    }
    return row;
}

JSValue js_stmt_bind(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_ThrowInternalError(ctx, "Statement finalized");
    api.reset(sw->stmt);
    if (api.clear_bindings) api.clear_bindings(sw->stmt);
    bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
    return JS_DupValue(ctx, thisVal);
}

JSValue js_stmt_step(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_FALSE;
    int rc = api.step(sw->stmt);
    if (rc == 100) return JS_TRUE; // SQLITE_ROW
    if (rc == 101) return JS_FALSE; // SQLITE_DONE
    const char *msg = (sw->db && api.errmsg) ? api.errmsg(sw->db) : "sqlite step error";
    return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite step error");
}

JSValue js_stmt_row(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_UNDEFINED;
    if (argc > 0) {
        api.reset(sw->stmt);
        if (api.clear_bindings) api.clear_bindings(sw->stmt);
        bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
        int rc = api.step(sw->stmt);
        if (rc != 100) return JS_UNDEFINED;
    }
    return buildSqliteRow(ctx, api, sw->stmt);
}

JSValue js_stmt_all(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_NewArray(ctx);
    api.reset(sw->stmt);
    if (argc > 0) {
        if (api.clear_bindings) api.clear_bindings(sw->stmt);
        bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
    }
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    while (true) {
        int rc = api.step(sw->stmt);
        if (rc == 100) {
            JS_SetPropertyUint32(ctx, arr, idx++, buildSqliteRow(ctx, api, sw->stmt));
        } else if (rc == 101) {
            break;
        } else {
            JS_FreeValue(ctx, arr);
            const char *msg = (sw->db && api.errmsg) ? api.errmsg(sw->db) : "sqlite step error";
            return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite step error");
        }
    }
    api.reset(sw->stmt);
    return arr;
}

JSValue js_stmt_run(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (!sw || !sw->stmt || !api.loaded) return JS_ThrowInternalError(ctx, "Statement finalized");
    api.reset(sw->stmt);
    if (argc > 0) {
        if (api.clear_bindings) api.clear_bindings(sw->stmt);
        bindSqliteArgs(ctx, api, sw->stmt, argc, argv);
    }
    int rc = 101;
    do {
        rc = api.step(sw->stmt);
    } while (rc == 100);
    api.reset(sw->stmt);
    if (rc != 101) {
        const char *msg = (sw->db && api.errmsg) ? api.errmsg(sw->db) : "sqlite run error";
        return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite run error");
    }
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "changes", JS_NewInt32(ctx, (sw->db && api.changes) ? api.changes(sw->db) : 0));
    JS_SetPropertyStr(ctx, res, "lastInsertRowid", JS_NewInt64(ctx, (sw->db && api.last_insert_rowid) ? api.last_insert_rowid(sw->db) : 0));
    return res;
}

JSValue js_stmt_reset(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (sw && sw->stmt && api.loaded) api.reset(sw->stmt);
    return JS_DupValue(ctx, thisVal);
}

JSValue js_stmt_clearBindings(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (sw && sw->stmt && api.clear_bindings) api.clear_bindings(sw->stmt);
    return JS_DupValue(ctx, thisVal);
}

JSValue js_stmt_finalize(JSContext *, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    if (sw && sw->stmt && api.finalize) {
        api.finalize(sw->stmt);
        sw->stmt = nullptr;
    }
    return JS_UNDEFINED;
}

JSValue js_stmt_columnNameList(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    JSValue arr = JS_NewArray(ctx);
    if (sw && sw->stmt && api.column_count && api.column_name) {
        int n = api.column_count(sw->stmt);
        for (int i = 0; i < n; ++i) {
            const char *c = api.column_name(sw->stmt, i);
            JS_SetPropertyUint32(ctx, arr, static_cast<uint32_t>(i), JS_NewString(ctx, c ? c : ""));
        }
    }
    return arr;
}

JSValue js_stmt_bindParameterList(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    auto *sw = static_cast<SqliteStmtWrap *>(JS_GetOpaque(thisVal, g_sqliteStmtClassId));
    auto &api = getSqliteApi();
    JSValue arr = JS_NewArray(ctx);
    if (sw && sw->stmt && api.bind_parameter_count && api.bind_parameter_name) {
        int n = api.bind_parameter_count(sw->stmt);
        for (int i = 1; i <= n; ++i) {
            const char *p = api.bind_parameter_name(sw->stmt, i);
            JS_SetPropertyUint32(ctx, arr, static_cast<uint32_t>(i - 1), JS_NewString(ctx, p ? p : "?"));
        }
    }
    return arr;
}

JSValue js_sqlite_db_open(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (!dw || !api.loaded) return JS_FALSE;
    if (dw->db) { api.close_v2(dw->db); dw->db = nullptr; }
    std::string raw = (argc >= 1) ? extractFsPathArg(ctx, argv[0]) : ":memory:";
    int flags = 6; // SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE
    bool explicitFlags = false;
    if (argc >= 2 && JS_IsNumber(argv[1])) {
        JS_ToInt32(ctx, &flags, argv[1]);
        explicitFlags = true;
    }
    const bool isAppReadOnlyUri = (raw.rfind("app://", 0) == 0);
    if (isAppReadOnlyUri && !explicitFlags) {
        flags = 1; // SQLITE_OPEN_READONLY
    }
    const bool wantWrite = (flags & 6) != 0;
    std::string path = (raw == ":memory:" || raw.empty()) ? raw : resolveFsPath(ctx, raw, wantWrite);
    if (raw != ":memory:" && !raw.empty() && path.empty()) {
        return JS_ThrowInternalError(ctx, "sqlite cannot open read-only virtual URI '%s' for writing", raw.c_str());
    }
    if (!path.empty() && path != ":memory:" && wantWrite) ensureParentDirPosix(path);
    int rc = api.open_v2(path.empty() ? ":memory:" : path.c_str(), &dw->db, flags, nullptr);
    if (rc != 0) {
        const char *msg = (dw->db && api.errmsg) ? api.errmsg(dw->db) : "sqlite open failed";
        if (dw->db) { api.close_v2(dw->db); dw->db = nullptr; }
        return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite open failed");
    }
    return JS_TRUE;
}

JSValue js_sqlite_db_close(JSContext *, JSValueConst thisVal, int, JSValueConst *) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (dw && api.loaded) {
        for (auto *sw : dw->stmts) {
            if (sw && sw->stmt && api.finalize) {
                api.finalize(sw->stmt);
                sw->stmt = nullptr;
            }
            if (sw) { sw->owner = nullptr; sw->db = nullptr; }
        }
        dw->stmts.clear();
        if (dw->db) { api.close_v2(dw->db); dw->db = nullptr; }
    }
    return JS_TRUE;
}

JSValue js_sqlite_db_exec(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (!dw || !dw->db || !api.loaded || argc < 1) return JS_ThrowInternalError(ctx, "Database not open");
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_FALSE;
    const char *tail = sql;
    while (tail && *tail) {
        while (*tail && (*tail == ' ' || *tail == '\t' || *tail == '\n' || *tail == '\r' || *tail == ';')) ++tail;
        if (!*tail) break;
        void *stmt = nullptr;
        const char *next = nullptr;
        int rc = api.prepare_v2(dw->db, tail, -1, &stmt, &next);
        if (rc != 0) {
            const char *msg = api.errmsg ? api.errmsg(dw->db) : "sqlite prepare error";
            JS_FreeCString(ctx, sql);
            return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite prepare error");
        }
        if (stmt) {
            int s = 101;
            do { s = api.step(stmt); } while (s == 100);
            api.finalize(stmt);
            if (s != 101) {
                const char *msg = api.errmsg ? api.errmsg(dw->db) : "sqlite exec error";
                JS_FreeCString(ctx, sql);
                return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite exec error");
            }
        }
        tail = (next && next > tail) ? next : nullptr;
    }
    JS_FreeCString(ctx, sql);
    return JS_TRUE;
}

JSValue js_sqlite_db_prepare(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    auto *dw = static_cast<SqliteDbWrap *>(JS_GetOpaque(thisVal, g_sqliteDbClassId));
    auto &api = getSqliteApi();
    if (!dw || !dw->db || !api.loaded || argc < 1) return JS_ThrowInternalError(ctx, "Database not open");
    const char *sql = JS_ToCString(ctx, argv[0]);
    if (!sql) return JS_ThrowInternalError(ctx, "Invalid SQL");
    void *stmt = nullptr;
    int rc = api.prepare_v2(dw->db, sql, -1, &stmt, nullptr);
    JS_FreeCString(ctx, sql);
    if (rc != 0 || !stmt) {
        const char *msg = api.errmsg ? api.errmsg(dw->db) : "sqlite prepare error";
        return JS_ThrowInternalError(ctx, "%s", msg ? msg : "sqlite prepare error");
    }
    JSValue stObj = JS_NewObjectClass(ctx, g_sqliteStmtClassId);
    auto *sw = new SqliteStmtWrap{dw, stmt, dw->db};
    dw->stmts.push_back(sw);
    JS_SetOpaque(stObj, sw);
    JS_SetPropertyStr(ctx, stObj, "bind", JS_NewCFunction(ctx, js_stmt_bind, "bind", 1));
    JS_SetPropertyStr(ctx, stObj, "step", JS_NewCFunction(ctx, js_stmt_step, "step", 0));
    JS_SetPropertyStr(ctx, stObj, "row", JS_NewCFunction(ctx, js_stmt_row, "row", 0));
    JS_SetPropertyStr(ctx, stObj, "get", JS_NewCFunction(ctx, js_stmt_row, "get", 0));
    JS_SetPropertyStr(ctx, stObj, "all", JS_NewCFunction(ctx, js_stmt_all, "all", 0));
    JS_SetPropertyStr(ctx, stObj, "run", JS_NewCFunction(ctx, js_stmt_run, "run", 0));
    JS_SetPropertyStr(ctx, stObj, "reset", JS_NewCFunction(ctx, js_stmt_reset, "reset", 0));
    JS_SetPropertyStr(ctx, stObj, "clearBindings", JS_NewCFunction(ctx, js_stmt_clearBindings, "clearBindings", 0));
    JS_SetPropertyStr(ctx, stObj, "finalize", JS_NewCFunction(ctx, js_stmt_finalize, "finalize", 0));
    JS_SetPropertyStr(ctx, stObj, "columnNameList", JS_NewCFunction(ctx, js_stmt_columnNameList, "columnNameList", 0));
    JS_SetPropertyStr(ctx, stObj, "bindParameterList", JS_NewCFunction(ctx, js_stmt_bindParameterList, "bindParameterList", 0));
    return stObj;
}

JSValue js_sqlite_db_ctor(JSContext *ctx, JSValueConst newTarget, int argc, JSValueConst *argv) {
    ensureSqliteClassesRegistered(ctx);
    auto &api = getSqliteApi();
    if (!api.loaded) return JS_ThrowInternalError(ctx, "libsqlite3 unavailable");
    JSValue proto = JS_IsUndefined(newTarget) ? JS_UNDEFINED : JS_GetPropertyStr(ctx, newTarget, "prototype");
    JSValue obj = JS_IsObject(proto)
        ? JS_NewObjectProtoClass(ctx, proto, g_sqliteDbClassId)
        : JS_NewObjectClass(ctx, g_sqliteDbClassId);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    auto *dw = new SqliteDbWrap();
    JS_SetOpaque(obj, dw);
    JS_SetPropertyStr(ctx, obj, "open", JS_NewCFunction(ctx, js_sqlite_db_open, "open", 2));
    JS_SetPropertyStr(ctx, obj, "close", JS_NewCFunction(ctx, js_sqlite_db_close, "close", 0));
    JS_SetPropertyStr(ctx, obj, "exec", JS_NewCFunction(ctx, js_sqlite_db_exec, "exec", 1));
    JS_SetPropertyStr(ctx, obj, "prepare", JS_NewCFunction(ctx, js_sqlite_db_prepare, "prepare", 1));
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        JSValue openRet = js_sqlite_db_open(ctx, obj, argc, argv);
        if (JS_IsException(openRet)) {
            JS_FreeValue(ctx, obj);
            return openRet;
        }
        JS_FreeValue(ctx, openRet);
    }
    return obj;
}

JSValue js_sqlite_open_fn(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return js_sqlite_db_ctor(ctx, JS_UNDEFINED, argc, argv);
}

// Helper to build a QuickJS C module exporting both named functions and `default` (+ optional alias)
struct ExportEntry {
    const char *name;
    JSCFunction *fn;
    int nargs;
};

struct ModSpec {
    const ExportEntry *list = nullptr;
    size_t count = 0;
    const char *alias = nullptr;
    JSCFunction *customCtor = nullptr;
    int ctorNargs = 1;
    const char *alias2 = nullptr;
};
static std::unordered_map<std::string, ModSpec> g_modSpecs;

std::vector<const char *> moduleSignalNames(const std::string &modNameStr) {
    if (modNameStr == "global" || modNameStr == "Global") {
        return {"textEditFinished", "gripHandChanged", "topPanelShowingStatusChanged"};
    }
    if (modNameStr == "soundPlayer" || modNameStr == "SoundPlayer" ||
        modNameStr == "sound_player" ||
        modNameStr == "audioPlayer" || modNameStr == "AudioPlayer" ||
        modNameStr == "mediaPlayer" || modNameStr == "MediaPlayer") {
        return {"playFinished", "playError", "playStarted", "playStopped"};
    }
    if (modNameStr == "brightness" || modNameStr == "Brightness") {
        return {"brightnessChanged"};
    }
    if (modNameStr == "bluetooth" || modNameStr == "Bluetooth") {
        return {"statusChanged", "connectStatusChanged"};
    }
    if (modNameStr == "headSetInfo" || modNameStr == "HeadSetInfo") {
        return {"connectStatusChanged"};
    }
    if (modNameStr == "buttonEvent" || modNameStr == "ButtonEvent") {
        return {"buttonEvent"};
    }
    if (modNameStr == "updater" || modNameStr == "ota") {
        return {"updateInfo"};
    }
    return {};
}

JSValue js_jqsignal_on(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv,
                       int /*magic*/, JSValue *funcData) {
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    JSValueConst args[2] = {funcData[0], argv[0]};
    return js_global_on(ctx, thisVal, 2, args);
}

JSValue js_jqsignal_off(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv,
                        int /*magic*/, JSValue *funcData) {
    if (argc < 1) {
        JSValueConst args[1] = {funcData[0]};
        return js_global_off(ctx, thisVal, 1, args);
    }
    JSValueConst args[2] = {funcData[0], argv[0]};
    return js_global_off(ctx, thisVal, 2, args);
}

JSValue createJqSignalObject(JSContext *ctx, const char *eventName) {
    JSValue sig = JS_NewObject(ctx);
    JSValue evStr = JS_NewString(ctx, eventName);
    JSValue onFn = JS_NewCFunctionData(ctx, js_jqsignal_on, 1, 0, 1, &evStr);
    JSValue offFn = JS_NewCFunctionData(ctx, js_jqsignal_off, 1, 0, 1, &evStr);
    JS_FreeValue(ctx, evStr);
    JS_SetPropertyStr(ctx, sig, "on", JS_DupValue(ctx, onFn));
    JS_SetPropertyStr(ctx, sig, "connect", onFn);
    JS_SetPropertyStr(ctx, sig, "off", JS_DupValue(ctx, offFn));
    JS_SetPropertyStr(ctx, sig, "disconnect", offFn);
    return sig;
}

JSValue js_cmod_alias_ctor(JSContext *ctx, JSValueConst /*thisVal*/, int /*argc*/,
                           JSValueConst * /*argv*/, int /*magic*/, JSValue *funcData) {
    JSValue base = JS_NewObjectProto(ctx, funcData[0]);
#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
    static const char kProxyHelperSrc[] =
        "(function(base){"
        "  function makeStubMember(name){"
        "    var fn=function(){"
        "      for(var i=0;i<arguments.length;i++){"
        "        var a=arguments[i];"
        "        if(a&&typeof a==='object'&&typeof a.success==='function'){"
        "          try{a.success({});}catch(_){}"
        "          if(typeof a.complete==='function'){try{a.complete({});}catch(_){}}"
        "          break;"
        "        }"
        "      }"
        "      if(/^(is|has|can|need|check|support|enable)/i.test(name))return false;"
        "      if(/List|Items|Devices|Array|History|Keys$/i.test(name))return [];"
        "      if(/Count|State|Status|Mode|Type|Level|Index|Code|Num|Size|Time$/i.test(name))return 0;"
        "      if(/Name|Path|Url|Text|Id|Version|Str|Info$/i.test(name))return '';"
        "      return undefined;"
        "    };"
        "    fn.on=function(){return 1;};"
        "    fn.off=function(){};"
        "    fn.connect=fn.on;"
        "    fn.disconnect=fn.off;"
        "    return fn;"
        "  }"
        "  return new Proxy(base,{"
        "    get:function(t,p,r){"
        "      if(p in t)return Reflect.get(t,p,r);"
        "      if(typeof p!=='string'||p==='then'||p==='__esModule'||"
        "         p==='toJSON'||p==='valueOf'||p==='toString'||p==='_isVue'){"
        "        return Reflect.get(t,p,r);"
        "      }"
        "      var s=makeStubMember(p);"
        "      t[p]=s;"
        "      return s;"
        "    }"
        "  });"
        "})";
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue wrapFn = JS_GetPropertyStr(ctx, global, "__of_wrap_cmod_inst");
    if (!JS_IsFunction(ctx, wrapFn)) {
        JS_FreeValue(ctx, wrapFn);
        wrapFn = JS_Eval(ctx, kProxyHelperSrc, sizeof(kProxyHelperSrc) - 1,
                         "<cmod_stub_proxy>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsFunction(ctx, wrapFn)) {
            JS_SetPropertyStr(ctx, global, "__of_wrap_cmod_inst", JS_DupValue(ctx, wrapFn));
        }
    }
    JS_FreeValue(ctx, global);
    if (JS_IsFunction(ctx, wrapFn)) {
        JSValue proxied = JS_Call(ctx, wrapFn, JS_UNDEFINED, 1, &base);
        JS_FreeValue(ctx, wrapFn);
        if (!JS_IsException(proxied)) {
            JS_FreeValue(ctx, base);
            return proxied;
        }
        JS_FreeValue(ctx, proxied);
    } else {
        JS_FreeValue(ctx, wrapFn);
    }
#endif
    return base;
}

struct TracedCModSlot {
    std::string modName;
    const ExportEntry *entry = nullptr;
};
std::mutex g_tracedSlotMutex;
std::vector<std::unique_ptr<TracedCModSlot>> g_tracedSlots;
std::map<std::pair<std::string, const char *>, int> g_tracedSlotIndex;

int getOrCreateTracedSlot(const std::string &modName, const ExportEntry *entry) {
    std::lock_guard<std::mutex> lk(g_tracedSlotMutex);
    auto key = std::make_pair(modName, entry->name);
    auto it = g_tracedSlotIndex.find(key);
    if (it != g_tracedSlotIndex.end()) return it->second;
    int idx = static_cast<int>(g_tracedSlots.size());
    auto slot = std::make_unique<TracedCModSlot>();
    slot->modName = modName;
    slot->entry = entry;
    g_tracedSlots.push_back(std::move(slot));
    g_tracedSlotIndex[key] = idx;
    return idx;
}

JSValue js_traced_cmod_dispatch(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv, int magic) {
    const TracedCModSlot *slot = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_tracedSlotMutex);
        if (magic >= 0 && static_cast<size_t>(magic) < g_tracedSlots.size()) {
            slot = g_tracedSlots[static_cast<size_t>(magic)].get();
        }
    }
    if (!slot || !slot->entry || !slot->entry->fn) return JS_UNDEFINED;
    if (!JQuick::isJsapiTraceActive()) {
        return slot->entry->fn(ctx, this_val, argc, argv);
    }

    const char *mod = slot->modName.c_str();
    const char *mem = slot->entry->name;
    if (JQuick::isJsapiReplayActive()) {
        std::string asyncPayload;
        if (JQuick::tryReplayJsapiAsyncCall(mod, mem, asyncPayload)) {
            JSValue parsed = asyncPayload.empty()
                                 ? JS_NewObject(ctx)
                                 : JS_ParseJSON(ctx, asyncPayload.c_str(), asyncPayload.size(), "<replay_async>");
            if (JS_IsException(parsed)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                parsed = JS_NewStringLen(ctx, asyncPayload.data(), asyncPayload.size());
            }
            if (argc > 1 && JS_IsFunction(ctx, argv[1])) {
                JSValue dup = JS_DupValue(ctx, parsed);
                JSValue r = JS_Call(ctx, argv[1], JS_UNDEFINED, 1, &dup);
                JS_FreeValue(ctx, r);
                JS_FreeValue(ctx, dup);
            } else if (argc > 0 && JS_IsObject(argv[0])) {
                JSValue succ = JS_GetPropertyStr(ctx, argv[0], "success");
                if (JS_IsFunction(ctx, succ)) {
                    JSValue dup = JS_DupValue(ctx, parsed);
                    JSValue r = JS_Call(ctx, succ, argv[0], 1, &dup);
                    JS_FreeValue(ctx, r);
                    JS_FreeValue(ctx, dup);
                }
                JS_FreeValue(ctx, succ);
                JSValue comp = JS_GetPropertyStr(ctx, argv[0], "complete");
                if (JS_IsFunction(ctx, comp)) {
                    JSValue dup = JS_DupValue(ctx, parsed);
                    JSValue r = JS_Call(ctx, comp, argv[0], 1, &dup);
                    JS_FreeValue(ctx, r);
                    JS_FreeValue(ctx, dup);
                }
                JS_FreeValue(ctx, comp);
            }
            if (JQuick::isJsapiRecordActive()) {
                JQuick::recordJsapiSyncCall(ctx, mod, mem, false, argc, argv, parsed);
            }
            return makeResolvedPromise(ctx, parsed);
        }

        JSValue syncReplayed = JS_UNDEFINED;
        if (JQuick::tryReplayJsapiSyncCall(ctx, mod, mem, argc, argv, syncReplayed)) {
            if (JQuick::isJsapiRecordActive()) {
                JQuick::recordJsapiSyncCall(ctx, mod, mem, false, argc, argv, syncReplayed);
            }
            return syncReplayed;
        }
    }

    JSValue ret = slot->entry->fn(ctx, this_val, argc, argv);
    if (JQuick::isJsapiRecordActive() && !JS_IsException(ret)) {
        JQuick::recordJsapiSyncCall(ctx, mod, mem, false, argc, argv, ret);
    }
    return ret;
}

int genericCModuleInit(JSContext *c, JSModuleDef *m) {
    JSAtom nameAtom = JS_GetModuleName(c, m);
    const char *mname = JS_AtomToCString(c, nameAtom);
    JS_FreeAtom(c, nameAtom);
    if (!mname) return -1;
    std::string modNameStr(mname);
    JS_FreeCString(c, mname);
    auto it = g_modSpecs.find(modNameStr);
    if (it == g_modSpecs.end()) return -1;

    const ModSpec &spec = it->second;
    JSValue defObj = JS_NewObject(c);
    for (size_t i = 0; i < spec.count; ++i) {
        int slotIdx = getOrCreateTracedSlot(modNameStr, &spec.list[i]);
        JSValue fnVal = JS_NewCFunctionMagic(
            c, js_traced_cmod_dispatch, spec.list[i].name, spec.list[i].nargs,
            JS_CFUNC_generic_magic, slotIdx);
        JS_SetPropertyStr(c, defObj, spec.list[i].name, JS_DupValue(c, fnVal));
        JS_SetModuleExport(c, m, spec.list[i].name, fnVal);
    }

    auto signals = moduleSignalNames(modNameStr);
    for (const char *sigName : signals) {
        JSValue sig = createJqSignalObject(c, sigName);
        JS_SetPropertyStr(c, defObj, sigName, JS_DupValue(c, sig));
        JS_SetModuleExport(c, m, sigName, sig);
    }

    if (modNameStr == "pm") {
        JS_SetPropertyStr(c, defObj, "SUCCESS", JS_NewInt32(c, 0));
        JS_SetModuleExport(c, m, "SUCCESS", JS_NewInt32(c, 0));
    } else if (modNameStr == "updater") {
        JS_SetPropertyStr(c, defObj, "ST_UP_TO_DATE", JS_NewInt32(c, 0));
        JS_SetPropertyStr(c, defObj, "ST_CHECK_PENDING", JS_NewInt32(c, 1));
        JS_SetPropertyStr(c, defObj, "ST_HAS_NEW_VERSION", JS_NewInt32(c, 2));
        JS_SetPropertyStr(c, defObj, "DL_SUCCESS", JS_NewInt32(c, 0));
        JS_SetPropertyStr(c, defObj, "INS_SUCCESS", JS_NewInt32(c, 0));
    } else if (modNameStr == "sqlite3") {
        JS_SetPropertyStr(c, defObj, "OPEN_READONLY", JS_NewInt32(c, 1));
        JS_SetPropertyStr(c, defObj, "OPEN_READWRITE", JS_NewInt32(c, 2));
        JS_SetPropertyStr(c, defObj, "OPEN_CREATE", JS_NewInt32(c, 4));
        JS_SetModuleExport(c, m, "OPEN_READONLY", JS_NewInt32(c, 1));
        JS_SetModuleExport(c, m, "OPEN_READWRITE", JS_NewInt32(c, 2));
        JS_SetModuleExport(c, m, "OPEN_CREATE", JS_NewInt32(c, 4));
    } else if (modNameStr == "path" || modNameStr == "node:path") {
        JS_SetPropertyStr(c, defObj, "sep", JS_NewString(c, "/"));
        JS_SetPropertyStr(c, defObj, "delimiter", JS_NewString(c, ":"));
        JS_SetModuleExport(c, m, "sep", JS_NewString(c, "/"));
        JS_SetModuleExport(c, m, "delimiter", JS_NewString(c, ":"));
        JSValue posixObj = JS_NewObject(c);
        for (size_t i = 0; i < spec.count; ++i) {
            JSValue prop = JS_GetPropertyStr(c, defObj, spec.list[i].name);
            JS_SetPropertyStr(c, posixObj, spec.list[i].name, prop);
        }
        JS_SetPropertyStr(c, posixObj, "sep", JS_NewString(c, "/"));
        JS_SetPropertyStr(c, posixObj, "delimiter", JS_NewString(c, ":"));
        JS_SetPropertyStr(c, defObj, "posix", JS_DupValue(c, posixObj));
        JS_SetModuleExport(c, m, "posix", posixObj);
    }

    attachCompatAuditProto(c, defObj, ("cmod:" + modNameStr).c_str());
    if (spec.alias) {
        JSValue ctor = JS_UNDEFINED;
        if (spec.customCtor) {
            ctor = JS_NewCFunction2(c, spec.customCtor, spec.alias, spec.ctorNargs, JS_CFUNC_constructor, 0);
            JSValue proto = JS_NewObject(c);
            JS_SetConstructor(c, ctor, proto);
            JS_FreeValue(c, proto);
            JS_SetPropertyStr(c, defObj, spec.alias, JS_DupValue(c, ctor));
            if (spec.alias2) {
                JS_SetPropertyStr(c, defObj, spec.alias2, JS_DupValue(c, ctor));
                JS_SetModuleExport(c, m, spec.alias2, JS_DupValue(c, ctor));
            }
            JS_SetModuleExport(c, m, spec.alias, ctor);
            JS_SetModuleExport(c, m, "default", defObj);
            return 0;
        } else {
            ctor = JS_NewCFunctionData(c, js_cmod_alias_ctor, 0, 0, 1, &defObj);
            JS_SetConstructorBit(c, ctor, 1);
            JS_SetConstructor(c, ctor, defObj);
            for (size_t i = 0; i < spec.count; ++i) {
                JSValue prop = JS_GetPropertyStr(c, defObj, spec.list[i].name);
                JS_SetPropertyStr(c, ctor, spec.list[i].name, prop);
            }
            for (const char *sigName : signals) {
                JSValue prop = JS_GetPropertyStr(c, defObj, sigName);
                JS_SetPropertyStr(c, ctor, sigName, prop);
            }
            if (modNameStr == "pm") {
                JS_SetPropertyStr(c, ctor, "SUCCESS", JS_NewInt32(c, 0));
            } else if (modNameStr == "updater") {
                JS_SetPropertyStr(c, ctor, "ST_UP_TO_DATE", JS_NewInt32(c, 0));
                JS_SetPropertyStr(c, ctor, "ST_CHECK_PENDING", JS_NewInt32(c, 1));
                JS_SetPropertyStr(c, ctor, "ST_HAS_NEW_VERSION", JS_NewInt32(c, 2));
                JS_SetPropertyStr(c, ctor, "DL_SUCCESS", JS_NewInt32(c, 0));
                JS_SetPropertyStr(c, ctor, "INS_SUCCESS", JS_NewInt32(c, 0));
            } else if (modNameStr == "path" || modNameStr == "node:path") {
                JS_SetPropertyStr(c, ctor, "sep", JS_GetPropertyStr(c, defObj, "sep"));
                JS_SetPropertyStr(c, ctor, "delimiter", JS_GetPropertyStr(c, defObj, "delimiter"));
                JS_SetPropertyStr(c, ctor, "posix", JS_GetPropertyStr(c, defObj, "posix"));
            }
            JS_SetPropertyStr(c, defObj, spec.alias, JS_DupValue(c, ctor));
            JS_SetPropertyStr(c, ctor, spec.alias, JS_DupValue(c, ctor));
            if (spec.alias2) {
                JS_SetPropertyStr(c, defObj, spec.alias2, JS_DupValue(c, ctor));
                JS_SetPropertyStr(c, ctor, spec.alias2, JS_DupValue(c, ctor));
                JS_SetModuleExport(c, m, spec.alias2, JS_DupValue(c, ctor));
            }
            JS_SetModuleExport(c, m, spec.alias, JS_DupValue(c, ctor));
            JS_SetModuleExport(c, m, "default", ctor);
            JS_FreeValue(c, defObj);
            return 0;
        }
    }
    JS_SetModuleExport(c, m, "default", defObj);
    return 0;
}

template <size_t N>
JSModuleDef *buildSimpleCModule(JSContext *ctx, const char *modName,
                                const ExportEntry (&entries)[N], const char *extraAlias = nullptr,
                                JSCFunction *customCtor = nullptr, int ctorNargs = 1,
                                const char *extraAlias2 = nullptr) {
    g_modSpecs[modName] = ModSpec{entries, N, extraAlias, customCtor, ctorNargs, extraAlias2};
    JSModuleDef *m = JS_NewCModule(ctx, modName, genericCModuleInit);
    if (!m) return nullptr;
    for (size_t i = 0; i < N; ++i) {
        JS_AddModuleExport(ctx, m, entries[i].name);
    }
    for (const char *sigName : moduleSignalNames(modName)) {
        JS_AddModuleExport(ctx, m, sigName);
    }
    if (strcmp(modName, "pm") == 0) {
        JS_AddModuleExport(ctx, m, "SUCCESS");
    } else if (strcmp(modName, "sqlite3") == 0) {
        JS_AddModuleExport(ctx, m, "OPEN_READONLY");
        JS_AddModuleExport(ctx, m, "OPEN_READWRITE");
        JS_AddModuleExport(ctx, m, "OPEN_CREATE");
    } else if (strcmp(modName, "path") == 0 || strcmp(modName, "node:path") == 0) {
        JS_AddModuleExport(ctx, m, "sep");
        JS_AddModuleExport(ctx, m, "delimiter");
        JS_AddModuleExport(ctx, m, "posix");
    }
    if (extraAlias) JS_AddModuleExport(ctx, m, extraAlias);
    if (extraAlias2) JS_AddModuleExport(ctx, m, extraAlias2);
    JS_AddModuleExport(ctx, m, "default");
    return m;
}

#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
JSValue js_ai_getStatus(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_ai_getModels(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);
JSValue js_ai_selectModel(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv);

JSModuleDef *loadGlobalModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"startTextEdit", js_global_startTextEdit, 1},
        {"closeTextEdit", js_global_closeTextEdit, 1},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"getBrightness", js_global_getBrightness, 0},
        {"setBrightness", js_global_setBrightness, 1},
        {"getTopPanelShowing", js_global_getTopPanelShowing, 0},
        {"openPowerMenu", js_global_openPowerMenu, 0},
        {"getGripHand", js_global_getGripHand, 1},
        {"setGripHand", js_global_setGripHand, 1},
        {"getGripConfig", js_global_getGripConfig, 1},
        {"getHandMode", js_global_getGripHand, 1},
        {"setHandMode", js_global_setGripHand, 1},
        {"getOcrStitchDirection", js_global_getOcrStitchDirection, 1},
        {"themeName", js_global_themeName, 0},
        {"subThemeName", js_global_subThemeName, 0},
        {"getIsRightHandMode", js_global_getIsRightHandMode, 0},
        {"setIsRightHandMode", js_global_setIsRightHandMode, 1},
        {"setHomeAppInitFinished", js_global_trueStub, 0},
        {"closeBootLogo", js_global_trueStub, 0},
        {"isOnline", js_global_trueStub, 0},
        {"getUseLLM", js_global_falseStub, 0},
        {"setUseLLM", js_global_trueStub, 1},
        {"getAiStatus", js_ai_getStatus, 1},
        {"getAiModels", js_ai_getModels, 1},
        {"selectAiModel", js_ai_selectModel, 2},
        {"getDesktopInfo", js_global_getDesktopInfo, 1},
        {"setDefaultDesktop", js_global_setDefaultDesktop, 1},
        {"switchDesktop", js_global_switchDesktop, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Global");
}

JSModuleDef *loadSystemInfoModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getSystemInfo", js_sysinfo_get, 1},
        {"getInfo", js_sysinfo_get, 1},
        {"getDeviceInfo", js_sysinfo_get, 1},
        {"getCommonParams", js_sysinfo_get, 1},
        {"storeInfo", js_sysinfo_get, 1},
        {"getSNInfo", js_sysinfo_getSNInfo, 1},
        {"getUUIDInfo", js_sysinfo_getSNInfo, 1},
        {"getSKU", js_sysinfo_getSKU, 1},
        {"getDeviceSKUInfo", js_sysinfo_getSKU, 1},
        {"getSKUSerial", js_sysinfo_getSKU, 1},
        {"getSKUCfg", js_sysinfo_getSKU, 1},
        {"getMacInfo", js_sysinfo_getMacInfo, 1},
        {"getVersion", js_sysinfo_getVersion, 1},
        {"getDeviceName", js_sysinfo_getDeviceName, 1},
        {"getDeviceType", js_sysinfo_getDeviceName, 1},
        {"getSystemTime", js_sysinfo_getSystemTime, 1},
        {"getAvailableSpace", js_sysinfo_getAvailableSpace, 1},
        {"getGripHand", js_global_getGripHand, 1},
        {"getHandMode", js_global_getGripHand, 1},
        {"getGripConfig", js_global_getGripConfig, 1},
        {"getHandedness", js_sysinfo_getHandedness, 0},
        {"setHandedness", js_sysinfo_setHandedness, 1},
        {"getAdbEnable", js_global_trueStub, 0},
        {"setAdbEnable", js_global_trueStub, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "SystemInfo");
}

JSModuleDef *loadBatteryModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getBatteryInfo", js_battery_get, 1},
        {"getInfo", js_battery_get, 1},
        {"on", js_noop_stub, 2},
        {"off", js_noop_stub, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "BatteryInfo");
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
#endif // OF_WITH_BUILTIN_HW_JSAPIS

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

JSModuleDef *loadFsModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"exists", js_fs_exists, 1},
        {"existsSync", js_fs_existsSync, 1},
        {"stat", js_fs_stat, 1},
        {"statSync", js_fs_statSync, 1},
        {"readdir", js_fs_readdir, 2},
        {"readdirSync", js_fs_readdirSync, 2},
        {"readFile", js_fs_readFile, 2},
        {"readFileSync", js_fs_readFileSync, 2},
        {"writeFile", js_fs_writeFile, 3},
        {"writeFileSync", js_fs_writeFileSync, 3},
        {"appendFile", js_fs_appendFile, 3},
        {"appendFileSync", js_fs_appendFileSync, 3},
        {"mkdir", js_fs_mkdir, 2},
        {"mkdirSync", js_fs_mkdirSync, 2},
        {"rm", js_fs_rm, 2},
        {"rmSync", js_fs_rmSync, 2},
        {"unlink", js_fs_unlink, 1},
        {"unlinkSync", js_fs_unlinkSync, 1},
        {"rmdir", js_fs_rmdir, 2},
        {"rmdirSync", js_fs_rmSync, 2},
        {"rename", js_fs_rename, 2},
        {"renameSync", js_fs_renameSync, 2},
        {"copyFile", js_fs_copyFile, 3},
        {"copyFileSync", js_fs_copyFileSync, 3},
        {"readRange", js_fs_readRange, 3},
        {"readRangeSync", js_fs_readRangeSync, 3},
        {"writeRangeSync", js_fs_writeRangeSync, 3},
        {"statvfs", js_fs_statvfs, 1},
        {"statfs", js_fs_statfs, 1},
        {"statfsSync", js_fs_statfsSync, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "FS");
}

JSModuleDef *loadPathModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"join", js_path_join, 2},
        {"dirname", js_path_dirname, 1},
        {"basename", js_path_basename, 2},
        {"extname", js_path_extname, 1},
        {"normalize", js_path_normalize, 1},
        {"resolve", js_path_resolve, 2},
        {"isAbsolute", js_path_isAbsolute, 1},
        {"parse", js_path_parse, 1},
        {"format", js_path_format, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Path");
}

JSModuleDef *loadStorageModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getStorage", js_storage_get, 2},
        {"setStorage", js_storage_set, 2},
        {"getStorageKeys", js_storage_keys, 1},
        {"removeStorage", js_storage_remove, 1},
        {"clearStorage", js_storage_clear, 1},
        {"getItem", js_storage_getItemSync, 1},
        {"setItem", js_storage_setItemSync, 2},
        {"removeItem", js_storage_removeItemSync, 1},
        {"clear", js_storage_clearSync, 0},
        {"keysSync", js_storage_keysSync, 0},
        {"getKeysSync", js_storage_keysSync, 0},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Storage");
}

JSModuleDef *loadCryptoModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"md5", js_crypto_md5, 1},
        {"sha1", js_crypto_sha1, 2},
        {"sha256", js_crypto_sha256, 2},
        {"hmacSha256", js_crypto_hmacSha256, 3},
        {"randomBytes", js_crypto_randomBytes, 1},
        {"randomUUID", js_crypto_randomUUID, 0},
        {"hashFile", js_crypto_hashFile, 2},
        {"createHash", js_crypto_createHash, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Hash", js_hash_ctor, 1);
}

JSModuleDef *loadZipModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"unzip", js_zip_unzip, 2},
        {"extract", js_zip_unzip, 2},
        {"packDir", js_zip_packDir, 2},
        {"zip", js_zip_packDir, 2},
        {"list", js_zip_list, 1},
    };
    return buildSimpleCModule(ctx, name, kEntries, "ZipFile", js_zip_ctor, 1);
}

JSModuleDef *loadSqlite3Module(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"open", js_sqlite_open_fn, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Database", js_sqlite_db_ctor, 2);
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

// ======================= Clean-room RFC 6455 WebSocket client =======================

static std::string wsBase64Encode(const uint8_t *data, size_t len) {
    static const char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16);
        if (i + 1 < len) v |= (static_cast<uint32_t>(data[i + 1]) << 8);
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3F]);
        out.push_back(kTbl[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3F] : '=');
    }
    return out;
}

static void wsFillRandomBytes(uint8_t *buf, size_t len) {
    int fd = ::open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < len) {
            ssize_t n = ::read(fd, buf + got, len - got);
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        ::close(fd);
        if (got == len) return;
    }
    uint64_t seed = static_cast<uint64_t>(jquick_get_current_time()) ^
                    reinterpret_cast<uintptr_t>(buf);
    for (size_t i = 0; i < len; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        buf[i] = static_cast<uint8_t>((seed >> 33) & 0xFF);
    }
}

struct WsParsedUrl {
    bool secure = false;
    std::string host;
    std::string hostHeader;
    std::string path = "/";
    int port = 80;
    std::string curlUrl;
};

static bool wsParseUrl(const std::string &raw, WsParsedUrl &out) {
    size_t schemeEnd = raw.find("://");
    if (schemeEnd == std::string::npos) return false;
    std::string scheme = raw.substr(0, schemeEnd);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (scheme == "wss" || scheme == "https") {
        out.secure = true;
        out.port = 443;
    } else if (scheme == "ws" || scheme == "http") {
        out.secure = false;
        out.port = 80;
    } else {
        return false;
    }

    size_t authStart = schemeEnd + 3;
    size_t pathStart = raw.find_first_of("/?#", authStart);
    std::string authority = (pathStart == std::string::npos)
                                ? raw.substr(authStart)
                                : raw.substr(authStart, pathStart - authStart);
    if (authority.empty()) return false;
    if (pathStart != std::string::npos) {
        out.path = raw.substr(pathStart);
        if (out.path.empty() || out.path[0] != '/') {
            out.path = "/" + out.path;
        }
        size_t hashPos = out.path.find('#');
        if (hashPos != std::string::npos) out.path.resize(hashPos);
    } else {
        out.path = "/";
    }

    out.hostHeader = authority;
    if (authority[0] == '[') {
        size_t br = authority.find(']');
        if (br == std::string::npos) return false;
        out.host = authority.substr(1, br - 1);
        if (br + 1 < authority.size() && authority[br + 1] == ':') {
            out.port = std::atoi(authority.substr(br + 2).c_str());
        }
    } else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            out.port = std::atoi(authority.substr(colon + 1).c_str());
        } else {
            out.host = authority;
        }
    }
    if (out.host.empty() || out.port <= 0 || out.port > 65535) return false;
    out.curlUrl = (out.secure ? "https://" : "http://") + authority + out.path;
    return true;
}

struct WsOutboundFrame {
    uint8_t opcode = 1;
    std::string payload;
    bool isClose = false;
};

struct WsSessionState {
    std::string id;
    std::string appId;
    std::string url;
    std::vector<std::string> protocols;
    std::vector<std::pair<std::string, std::string>> headers;
    bool verifySSL = true;
    int timeoutMs = 15000;

    std::atomic<int> readyState{0}; // 0=CONNECTING, 1=OPEN, 2=CLOSING, 3=CLOSED
    std::atomic<bool> stopRequested{false};
    std::atomic<int> closeCode{1000};
    std::string closeReason;

    std::mutex sendMtx;
    std::deque<WsOutboundFrame> sendQueue;

    std::mutex cbMtx;
    JSContext *ctx = nullptr;
    uint64_t ctxGen = 0;
    JQuick::sp<JQuick::Looper> looper;
    std::string cbMapKey;

    std::thread worker;
};

static std::mutex g_wsRegistryMtx;
static std::unordered_map<std::string, std::shared_ptr<WsSessionState>> g_wsRegistry;
static std::atomic<uint64_t> g_wsSeq{1};

static void dispatchWsEvent(const std::shared_ptr<WsSessionState> &st,
                            const std::string &type,
                            const std::string &textData = "",
                            const std::vector<uint8_t> &binData = {},
                            bool isBinary = false,
                            int code = 0,
                            const std::string &reason = "") {
    JSContext *ctx = nullptr;
    uint64_t ctxGen = 0;
    JQuick::sp<JQuick::Looper> looper;
    std::string key;
    {
        std::lock_guard<std::mutex> lk(st->cbMtx);
        ctx = st->ctx;
        ctxGen = st->ctxGen;
        looper = st->looper;
        key = st->cbMapKey;
    }
    if (!ctx || !looper.get() || key.empty()) return;

    class WsEventTask : public JQuick::Task {
    public:
        JSContext *mCtx;
        uint64_t mCtxGen;
        std::string mKey;
        std::string mType;
        std::string mText;
        std::vector<uint8_t> mBin;
        bool mIsBin;
        int mCode;
        std::string mReason;
        bool mRemoveCb;

        WsEventTask(JSContext *c, uint64_t cg, std::string k, std::string t,
                    std::string txt, std::vector<uint8_t> b, bool ib, int cd,
                    std::string rs, bool rm)
            : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mType(std::move(t)),
              mText(std::move(txt)), mBin(std::move(b)), mIsBin(ib),
              mCode(cd), mReason(std::move(rs)), mRemoveCb(rm) {}

        void run() override {
            DomBridge *dom = DomBridge::fromContext(mCtx);
            if (!dom || dom->contextGeneration() != mCtxGen) return;

            JSValue global = JS_GetGlobalObject(mCtx);
            JSValue map = JS_GetPropertyStr(mCtx, global, "__of_ws_cbs");
            if (JS_IsObject(map)) {
                JSValue fn = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                if (JS_IsFunction(mCtx, fn)) {
                    JSValue ev = JS_NewObject(mCtx);
                    JS_SetPropertyStr(mCtx, ev, "type", JS_NewString(mCtx, mType.c_str()));
                    if (mType == "message") {
                        if (mIsBin) {
                            JS_SetPropertyStr(mCtx, ev, "data",
                                              JS_NewArrayBufferCopy(mCtx, mBin.data(), mBin.size()));
                            JS_SetPropertyStr(mCtx, ev, "isBinary", JS_TRUE);
                        } else {
                            JS_SetPropertyStr(mCtx, ev, "data",
                                              JS_NewStringLen(mCtx, mText.data(), mText.size()));
                            JS_SetPropertyStr(mCtx, ev, "isBinary", JS_FALSE);
                        }
                    } else if (mType == "close") {
                        JS_SetPropertyStr(mCtx, ev, "code", JS_NewInt32(mCtx, mCode));
                        JS_SetPropertyStr(mCtx, ev, "reason", JS_NewString(mCtx, mReason.c_str()));
                    } else if (mType == "error") {
                        JS_SetPropertyStr(mCtx, ev, "message", JS_NewString(mCtx, mReason.c_str()));
                    }
                    JSValue ret = JS_Call(mCtx, fn, JS_UNDEFINED, 1, &ev);
                    if (JS_IsException(ret)) {
                        JSValue ex = JS_GetException(mCtx);
                        JS_FreeValue(mCtx, ex);
                    }
                    JS_FreeValue(mCtx, ret);
                    JS_FreeValue(mCtx, ev);
                }
                JS_FreeValue(mCtx, fn);
                if (mRemoveCb) {
                    JSAtom atom = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, atom, 0);
                    JS_FreeAtom(mCtx, atom);
                }
            }
            JS_FreeValue(mCtx, map);
            JS_FreeValue(mCtx, global);

            JSContext *c1 = nullptr;
            while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
            dom->markWindowDirty();
        }
    };

    looper->enqueueAt(
        new WsEventTask(ctx, ctxGen, key, type, textData, binData, isBinary, code, reason, type == "close"),
        jquick_get_current_time(), 0);
}

static bool wsSendAll(const HttpCurlApi &api, void *curl, int sockfd,
                      const uint8_t *data, size_t len,
                      std::atomic<bool> &stopFlag, int timeoutMs = 10000) {
    size_t sentTotal = 0;
    const int64_t deadline = jquick_get_current_time() + timeoutMs;
    while (sentTotal < len && !stopFlag.load(std::memory_order_acquire)) {
        size_t sent = 0;
        int rc = api.easySend(curl, data + sentTotal, len - sentTotal, &sent);
        if (rc == 0) {
            sentTotal += sent;
            continue;
        }
        if (rc == 81 /*CURLE_AGAIN*/) {
            if (jquick_get_current_time() >= deadline) return false;
            struct pollfd pfd{sockfd, POLLOUT, 0};
            ::poll(&pfd, 1, 50);
            continue;
        }
        return false;
    }
    return sentTotal == len;
}

static bool wsSendFrame(const HttpCurlApi &api, void *curl, int sockfd,
                        uint8_t opcode, const uint8_t *payload, size_t len,
                        std::atomic<bool> &stopFlag) {
    std::vector<uint8_t> frame;
    frame.reserve(14 + len);
    frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0F))); // FIN=1
    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(0x80 | len)); // MASK=1
    } else if (len <= 0xFFFF) {
        frame.push_back(0x80 | 126);
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(len & 0xFF));
    } else {
        frame.push_back(0x80 | 127);
        for (int i = 7; i >= 0; --i) {
            frame.push_back(static_cast<uint8_t>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF));
        }
    }
    uint8_t mask[4] = {};
    wsFillRandomBytes(mask, 4);
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < len; ++i) {
        frame.push_back(static_cast<uint8_t>(payload[i] ^ mask[i & 3]));
    }
    return wsSendAll(api, curl, sockfd, frame.data(), frame.size(), stopFlag);
}

static void runWsSessionThread(std::shared_ptr<WsSessionState> st) {
    const auto &api = HttpCurlApi::instance();
    WsParsedUrl parsed;
    if (!wsParseUrl(st->url, parsed)) {
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "Invalid WebSocket URL");
        dispatchWsEvent(st, "close", "", {}, false, 1002, "Invalid URL");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    if (!api.supportsWebSocket()) {
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "libcurl send/recv unavailable");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "WebSocket transport unavailable");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    void *curl = api.easyInit();
    if (!curl) {
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "curl_easy_init failed");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "init failed");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    api.easySetoptPtr(curl, 10002 /*CURLOPT_URL*/, parsed.curlUrl.c_str());
    api.easySetoptRaw(curl, 141 /*CURLOPT_CONNECT_ONLY*/, 1L);
    api.easySetoptRaw(curl, 99 /*CURLOPT_NOSIGNAL*/, 1L);
    api.easySetoptRaw(curl, 156 /*CURLOPT_CONNECTTIMEOUT_MS*/, static_cast<long>(std::max(1000, st->timeoutMs)));
    api.easySetoptRaw(curl, 64 /*CURLOPT_SSL_VERIFYPEER*/, st->verifySSL ? 1L : 0L);
    api.easySetoptRaw(curl, 81 /*CURLOPT_SSL_VERIFYHOST*/, st->verifySSL ? 2L : 0L);
    // Force HTTP/1.1 for RFC 6455 Upgrade handshake
    api.easySetoptRaw(curl, 84 /*CURLOPT_HTTP_VERSION*/, 2L /*CURL_HTTP_VERSION_1_1*/);

    int rc = api.easyPerform(curl);
    if (rc != 0 || st->stopRequested.load(std::memory_order_acquire)) {
        std::string errMsg = st->stopRequested.load(std::memory_order_acquire) ? "closed" : api.easyStrerror(rc);
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        if (!st->stopRequested.load(std::memory_order_acquire)) {
            dispatchWsEvent(st, "error", "", {}, false, 0, errMsg);
        }
        dispatchWsEvent(st, "close", "", {}, false, 1006, errMsg);
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    int sockfd = -1;
    if (api.easyGetinfoSocket(curl, 0x500000 + 44 /*CURLINFO_ACTIVESOCKET*/, &sockfd) != 0 || sockfd < 0) {
        long lastSock = -1;
        if (api.easyGetinfoLong(curl, 0x200000 + 29 /*CURLINFO_LASTSOCKET*/, &lastSock) == 0 && lastSock >= 0) {
            sockfd = static_cast<int>(lastSock);
        }
    }
    if (sockfd < 0) {
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "Failed to obtain active socket");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "no socket");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    uint8_t keyRaw[16] = {};
    wsFillRandomBytes(keyRaw, sizeof(keyRaw));
    std::string wsKey = wsBase64Encode(keyRaw, sizeof(keyRaw));

    std::string req = "GET " + parsed.path + " HTTP/1.1\r\n";
    req += "Host: " + parsed.hostHeader + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + wsKey + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    if (!st->protocols.empty()) {
        req += "Sec-WebSocket-Protocol: ";
        for (size_t i = 0; i < st->protocols.size(); ++i) {
            if (i > 0) req += ", ";
            req += st->protocols[i];
        }
        req += "\r\n";
    }
    for (const auto &kv : st->headers) {
        if (kv.first.empty()) continue;
        req += kv.first + ": " + kv.second + "\r\n";
    }
    req += "\r\n";

    if (!wsSendAll(api, curl, sockfd,
                   reinterpret_cast<const uint8_t *>(req.data()), req.size(),
                   st->stopRequested, std::max(5000, st->timeoutMs))) {
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        dispatchWsEvent(st, "error", "", {}, false, 0, "WebSocket handshake send failed");
        dispatchWsEvent(st, "close", "", {}, false, 1006, "handshake send failed");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    std::string rxBuf;
    const int64_t hsDeadline = jquick_get_current_time() + std::max(5000, st->timeoutMs);
    size_t hdrEnd = std::string::npos;
    while (hdrEnd == std::string::npos && !st->stopRequested.load(std::memory_order_acquire)) {
        uint8_t tmp[4096];
        size_t recvd = 0;
        int rrc = api.easyRecv(curl, tmp, sizeof(tmp), &recvd);
        if (rrc == 0) {
            if (recvd == 0) break;
            rxBuf.append(reinterpret_cast<const char *>(tmp), recvd);
            hdrEnd = rxBuf.find("\r\n\r\n");
            if (rxBuf.size() > 65536) break;
        } else if (rrc == 81 /*CURLE_AGAIN*/) {
            if (jquick_get_current_time() >= hsDeadline) break;
            struct pollfd pfd{sockfd, POLLIN, 0};
            ::poll(&pfd, 1, 50);
        } else {
            break;
        }
    }

    if (hdrEnd == std::string::npos || rxBuf.find(" 101") == std::string::npos ||
        rxBuf.find(" 101") > rxBuf.find("\r\n")) {
        api.easyCleanup(curl);
        st->readyState.store(3, std::memory_order_release);
        if (!st->stopRequested.load(std::memory_order_acquire)) {
            dispatchWsEvent(st, "error", "", {}, false, 0, "WebSocket upgrade rejected");
        }
        dispatchWsEvent(st, "close", "", {}, false, 1006, "upgrade rejected");
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry.erase(st->id);
        return;
    }

    std::vector<uint8_t> inBuf(rxBuf.begin() + static_cast<ptrdiff_t>(hdrEnd + 4), rxBuf.end());
    st->readyState.store(1, std::memory_order_release);
    dispatchWsEvent(st, "open");

    int finalCode = 1006;
    std::string finalReason;
    bool fragActive = false;
    uint8_t fragOpcode = 0;
    std::vector<uint8_t> fragBuf;
    bool sentCloseFrame = false;

    while (!st->stopRequested.load(std::memory_order_acquire)) {
        // Drain outbound queue
        std::deque<WsOutboundFrame> batch;
        {
            std::lock_guard<std::mutex> lk(st->sendMtx);
            batch.swap(st->sendQueue);
        }
        bool sendFailed = false;
        for (const auto &fr : batch) {
            if (!wsSendFrame(api, curl, sockfd, fr.opcode,
                             reinterpret_cast<const uint8_t *>(fr.payload.data()),
                             fr.payload.size(), st->stopRequested)) {
                sendFailed = true;
                break;
            }
            if (fr.isClose) {
                sentCloseFrame = true;
                st->stopRequested.store(true, std::memory_order_release);
                finalCode = st->closeCode.load(std::memory_order_acquire);
                finalReason = st->closeReason;
                break;
            }
        }
        if (sendFailed || sentCloseFrame) break;

        // Read available bytes
        uint8_t tmp[4096];
        size_t recvd = 0;
        int rrc = api.easyRecv(curl, tmp, sizeof(tmp), &recvd);
        if (rrc == 0) {
            if (recvd == 0) {
                finalCode = 1006;
                break;
            }
            inBuf.insert(inBuf.end(), tmp, tmp + recvd);
        } else if (rrc == 81 /*CURLE_AGAIN*/) {
            struct pollfd pfd{sockfd, POLLIN, 0};
            ::poll(&pfd, 1, 25);
        } else {
            finalCode = 1006;
            finalReason = api.easyStrerror(rrc);
            break;
        }

        // Parse RFC 6455 frames from inBuf
        while (inBuf.size() >= 2) {
            uint8_t b0 = inBuf[0];
            uint8_t b1 = inBuf[1];
            bool fin = (b0 & 0x80) != 0;
            uint8_t opcode = b0 & 0x0F;
            bool masked = (b1 & 0x80) != 0;
            uint64_t payloadLen = b1 & 0x7F;
            size_t off = 2;
            if (payloadLen == 126) {
                if (inBuf.size() < 4) break;
                payloadLen = (static_cast<uint64_t>(inBuf[2]) << 8) | inBuf[3];
                off = 4;
            } else if (payloadLen == 127) {
                if (inBuf.size() < 10) break;
                payloadLen = 0;
                for (int i = 0; i < 8; ++i) {
                    payloadLen = (payloadLen << 8) | inBuf[2 + i];
                }
                off = 10;
            }
            if (payloadLen > 16ULL * 1024ULL * 1024ULL) {
                st->stopRequested.store(true, std::memory_order_release);
                finalCode = 1009;
                finalReason = "Frame too large";
                break;
            }
            uint8_t maskKey[4] = {};
            if (masked) {
                if (inBuf.size() < off + 4) break;
                std::memcpy(maskKey, inBuf.data() + off, 4);
                off += 4;
            }
            if (inBuf.size() < off + payloadLen) break;

            std::vector<uint8_t> payload(inBuf.begin() + static_cast<ptrdiff_t>(off),
                                         inBuf.begin() + static_cast<ptrdiff_t>(off + payloadLen));
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i) {
                    payload[i] ^= maskKey[i & 3];
                }
            }
            inBuf.erase(inBuf.begin(), inBuf.begin() + static_cast<ptrdiff_t>(off + payloadLen));

            if (opcode == 0x09 /*PING*/) {
                wsSendFrame(api, curl, sockfd, 0x0A /*PONG*/, payload.data(), payload.size(), st->stopRequested);
            } else if (opcode == 0x0A /*PONG*/) {
                // Ignore unsolicited pong
            } else if (opcode == 0x08 /*CLOSE*/) {
                finalCode = 1000;
                finalReason.clear();
                if (payload.size() >= 2) {
                    finalCode = (static_cast<int>(payload[0]) << 8) | payload[1];
                    if (payload.size() > 2) {
                        finalReason.assign(reinterpret_cast<const char *>(payload.data() + 2), payload.size() - 2);
                    }
                }
                if (!sentCloseFrame) {
                    wsSendFrame(api, curl, sockfd, 0x08, payload.data(), payload.size(), st->stopRequested);
                    sentCloseFrame = true;
                }
                st->stopRequested.store(true, std::memory_order_release);
                break;
            } else if (opcode == 0x01 || opcode == 0x02) {
                if (fin) {
                    if (opcode == 0x01) {
                        dispatchWsEvent(st, "message",
                                        std::string(reinterpret_cast<const char *>(payload.data()), payload.size()),
                                        {}, false);
                    } else {
                        dispatchWsEvent(st, "message", "", payload, true);
                    }
                } else {
                    fragActive = true;
                    fragOpcode = opcode;
                    fragBuf = std::move(payload);
                }
            } else if (opcode == 0x00 && fragActive) {
                fragBuf.insert(fragBuf.end(), payload.begin(), payload.end());
                if (fin) {
                    if (fragOpcode == 0x01) {
                        dispatchWsEvent(st, "message",
                                        std::string(reinterpret_cast<const char *>(fragBuf.data()), fragBuf.size()),
                                        {}, false);
                    } else {
                        dispatchWsEvent(st, "message", "", fragBuf, true);
                    }
                    fragActive = false;
                    fragBuf.clear();
                }
            }
        }
    }

    api.easyCleanup(curl);
    st->readyState.store(3, std::memory_order_release);
    dispatchWsEvent(st, "close", "", {}, false, finalCode, finalReason);
    std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
    g_wsRegistry.erase(st->id);
}

JSValue js_http_wsConnect(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    auto st = std::make_shared<WsSessionState>();
    st->appId = JQuick::getAppid(ctx);
    uint64_t seq = g_wsSeq.fetch_add(1, std::memory_order_relaxed);
    st->id = "ws-" + std::to_string(seq);

    if (JS_IsString(argv[0])) {
        const char *u = JS_ToCString(ctx, argv[0]);
        if (u) { st->url = u; JS_FreeCString(ctx, u); }
    } else if (JS_IsObject(argv[0])) {
        st->url = extractOptStrProp(ctx, argv[0], "url", "");
        JSValue protV = JS_GetPropertyStr(ctx, argv[0], "protocols");
        if (JS_IsArray(ctx, protV)) {
            JSValue lenV = JS_GetPropertyStr(ctx, protV, "length");
            uint32_t len = 0;
            JS_ToUint32(ctx, &len, lenV);
            JS_FreeValue(ctx, lenV);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue iv = JS_GetPropertyUint32(ctx, protV, i);
                const char *ps = JS_ToCString(ctx, iv);
                if (ps && ps[0]) st->protocols.emplace_back(ps);
                if (ps) JS_FreeCString(ctx, ps);
                JS_FreeValue(ctx, iv);
            }
        } else if (JS_IsString(protV)) {
            const char *ps = JS_ToCString(ctx, protV);
            if (ps && ps[0]) st->protocols.emplace_back(ps);
            if (ps) JS_FreeCString(ctx, ps);
        }
        JS_FreeValue(ctx, protV);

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
                        if (pvs && pvs[0]) st->headers.emplace_back(pk, pvs);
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

        JSValue vsV = JS_GetPropertyStr(ctx, argv[0], "verifySSL");
        if (JS_IsBool(vsV)) st->verifySSL = JS_ToBool(ctx, vsV) > 0;
        JS_FreeValue(ctx, vsV);

        JSValue tmV = JS_GetPropertyStr(ctx, argv[0], "timeout");
        if (JS_IsNumber(tmV)) {
            int32_t t = 15000;
            if (JS_ToInt32(ctx, &t, tmV) == 0 && t > 0) st->timeoutMs = t;
        }
        JS_FreeValue(ctx, tmV);
    }

    if (st->url.empty()) return JS_NewString(ctx, "");

    if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue map = JS_GetPropertyStr(ctx, global, "__of_ws_cbs");
        if (!JS_IsObject(map)) {
            JS_FreeValue(ctx, map);
            map = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, global, "__of_ws_cbs", JS_DupValue(ctx, map));
        }
        JS_SetPropertyStr(ctx, map, st->id.c_str(), JS_DupValue(ctx, argv[1]));
        JS_FreeValue(ctx, map);
        JS_FreeValue(ctx, global);

        DomBridge *dom = DomBridge::fromContext(ctx);
        std::lock_guard<std::mutex> clk(st->cbMtx);
        st->ctx = ctx;
        st->ctxGen = dom ? dom->contextGeneration() : 0;
        st->looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
        st->cbMapKey = st->id;
    }

    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        g_wsRegistry[st->id] = st;
    }
    st->worker = std::thread(runWsSessionThread, st);
    st->worker.detach();
    return JS_NewString(ctx, st->id.c_str());
}

JSValue js_http_wsSend(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *idStr = JS_ToCString(ctx, argv[0]);
    if (!idStr) return JS_FALSE;
    std::string id(idStr);
    JS_FreeCString(ctx, idStr);

    std::shared_ptr<WsSessionState> st;
    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        auto it = g_wsRegistry.find(id);
        if (it != g_wsRegistry.end()) st = it->second;
    }
    if (!st || st->readyState.load(std::memory_order_acquire) != 1) return JS_FALSE;

    bool isBinary = (argc >= 3 && JS_IsBool(argv[2]) && JS_ToBool(ctx, argv[2]) > 0);
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    std::string tmpStr;
    const char *cstrToFree = nullptr;
    if (!extractBinaryData(ctx, argv[1], &ptr, &len, tmpStr, cstrToFree)) {
        return JS_FALSE;
    }

    WsOutboundFrame fr;
    fr.opcode = isBinary ? 0x02 : 0x01;
    if (ptr && len > 0) fr.payload.assign(reinterpret_cast<const char *>(ptr), len);
    if (cstrToFree) JS_FreeCString(ctx, cstrToFree);

    std::lock_guard<std::mutex> lk(st->sendMtx);
    if (st->sendQueue.size() > 512) return JS_FALSE;
    st->sendQueue.push_back(std::move(fr));
    return JS_TRUE;
}

JSValue js_http_wsClose(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *idStr = JS_ToCString(ctx, argv[0]);
    if (!idStr) return JS_FALSE;
    std::string id(idStr);
    JS_FreeCString(ctx, idStr);

    std::shared_ptr<WsSessionState> st;
    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        auto it = g_wsRegistry.find(id);
        if (it != g_wsRegistry.end()) st = it->second;
    }
    if (!st) return JS_FALSE;

    int32_t code = 1000;
    if (argc >= 2 && JS_IsNumber(argv[1])) JS_ToInt32(ctx, &code, argv[1]);
    std::string reason;
    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *rs = JS_ToCString(ctx, argv[2]);
        if (rs) { reason = rs; JS_FreeCString(ctx, rs); }
    }

    int cur = st->readyState.load(std::memory_order_acquire);
    if (cur == 3) return JS_TRUE;
    st->readyState.store(2, std::memory_order_release);
    st->closeCode.store(code, std::memory_order_release);
    st->closeReason = reason;

    WsOutboundFrame fr;
    fr.opcode = 0x08;
    fr.isClose = true;
    fr.payload.push_back(static_cast<char>((code >> 8) & 0xFF));
    fr.payload.push_back(static_cast<char>(code & 0xFF));
    fr.payload.append(reason);
    {
        std::lock_guard<std::mutex> lk(st->sendMtx);
        st->sendQueue.push_back(std::move(fr));
    }
    return JS_TRUE;
}

JSValue js_http_wsGetReadyState(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_NewInt32(ctx, 3);
    const char *idStr = JS_ToCString(ctx, argv[0]);
    if (!idStr) return JS_NewInt32(ctx, 3);
    std::string id(idStr);
    JS_FreeCString(ctx, idStr);

    std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
    auto it = g_wsRegistry.find(id);
    if (it == g_wsRegistry.end() || !it->second) return JS_NewInt32(ctx, 3);
    return JS_NewInt32(ctx, it->second->readyState.load(std::memory_order_acquire));
}

JSModuleDef *loadHttpModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"request", js_http_request, 2},
        {"fetch", js_http_request, 2},
        {"get", js_http_get, 2},
        {"post", js_http_post, 3},
        {"requestStream", js_http_requestStream, 2},
        {"downloadToFile", js_http_downloadToFile, 1},
        {"abort", js_http_abort, 1},
        {"wsConnect", js_http_wsConnect, 2},
        {"wsSend", js_http_wsSend, 3},
        {"wsClose", js_http_wsClose, 3},
        {"wsGetReadyState", js_http_wsGetReadyState, 1},
        {"on", js_noop_stub, 2},
        {"off", js_noop_stub, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Http");
}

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

    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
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

    AidClient::requestAsync(method, path, jsonBody, timeoutMs,
        [looper, ctx, reqKey](bool ok, const std::string &respJson) {
            if (!looper.get()) return;
            class AidDoneTask : public JQuick::Task {
            public:
                JSContext *mCtx;
                std::string mKey;
                bool mOk;
                std::string mResp;
                AidDoneTask(JSContext *c, std::string k, bool o, std::string r)
                    : mCtx(c), mKey(std::move(k)), mOk(o), mResp(std::move(r)) {}
                void run() override {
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
                    while (JS_ExecutePendingJob(JS_GetRuntime(mCtx), &c1) > 0) {}
                    dom->markWindowDirty();
                }
            };
            looper->enqueueAt(new AidDoneTask(ctx, reqKey, ok, respJson),
                              jquick_get_current_time(), 0);
        });
    return promise;
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

std::string resolveAppLocalPath(JSContext *ctx, const std::string &rawP) {
    if (rawP.empty()) return {};
    std::string p = rawP;
    if (p.rfind("bundle://", 0) == 0) {
        p = std::string("app://") + p.substr(9);
    }
    if (p.rfind("http://", 0) == 0 || p.rfind("https://", 0) == 0 ||
        p.rfind("data:", 0) == 0 || p.rfind("base64://", 0) == 0) return p;
    if (p[0] == '/') return p;
    if (p.rfind("file://", 0) == 0) return p.substr(7);
    auto *op = static_cast<JQuick::AppContextOpaque *>(JS_GetContextOpaque(ctx));
    std::string base = op ? op->workspace : ".";
    std::string dataBase = (op && !op->dataDir.empty()) ? op->dataDir : base;
    std::string appId = op ? op->appid : "";

    bool isVirt = false;
    std::string virtResolved = resolveVirtualUriPath(p, base, dataBase, appId, &isVirt, nullptr);
    if (isVirt) {
        return virtResolved;
    }

    if (p.rfind("internal://files/", 0) == 0) {
        return dataBase + "/files/" + p.substr(17);
    }
    if (p.rfind("internal://cache/", 0) == 0) {
        return dataBase + "/cache/" + p.substr(17);
    }
    if (p.rfind("internal://", 0) == 0) {
        return dataBase + "/" + p.substr(11);
    }
    if (p.rfind("falcon://", 0) == 0) {
        std::string rel = p.substr(9);
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        return base + "/" + rel;
    }
    return base + "/" + p;
}

std::string resolveFsPath(JSContext *ctx, const std::string &p, bool forWrite) {
    auto *op = static_cast<JQuick::AppContextOpaque *>(JS_GetContextOpaque(ctx));
    std::string base = op ? op->workspace : ".";
    std::string dataBase = (op && !op->dataDir.empty()) ? op->dataDir : base;
    std::string appId = op ? op->appid : "";
    if (p.empty()) return dataBase;

    auto enforceWriteGuard = [&](const std::string &candidate) -> std::string {
        if (!forWrite || candidate.empty()) return candidate;
        std::string reason;
        if (!checkFsMutationAllowed(appId, dataBase, "fs", candidate, reason, true)) {
            return {};
        }
        return candidate;
    };

    bool isVirt = false;
    bool virtReadOnly = false;
    std::string virtResolved = resolveVirtualUriPath(p, base, dataBase, appId, &isVirt, &virtReadOnly);
    if (isVirt) {
        if (virtResolved.empty() || (forWrite && virtReadOnly)) {
            return {};
        }
        return enforceWriteGuard(virtResolved);
    }

    if (p[0] == '/' || p.rfind("file://", 0) == 0 ||
        p.rfind("internal://", 0) == 0 || p.rfind("falcon://", 0) == 0) {
        return enforceWriteGuard(resolveAppLocalPath(ctx, p));
    }
    std::string dataPath = dataBase + "/" + p;
    if (!forWrite && ::access(dataPath.c_str(), F_OK) != 0) {
        std::string appPath = base + "/" + p;
        if (::access(appPath.c_str(), F_OK) == 0) return appPath;
    }
    return enforceWriteGuard(dataPath);
}

std::string extractOptStrProp(JSContext *ctx, JSValueConst v, const char *prop, const std::string &def) {
    if (!JS_IsObject(v)) return def;
    JSValue pv = JS_GetPropertyStr(ctx, v, prop);
    std::string out = def;
    if (JS_IsString(pv)) {
        const char *s = JS_ToCString(ctx, pv);
        if (s) { out = s; JS_FreeCString(ctx, s); }
    }
    JS_FreeValue(ctx, pv);
    return out;
}

#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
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

struct ServiceProxyEntry {
    uint64_t proxyId = 0;
    JSContext *ctx = nullptr;
    JSValue jsObj = JS_UNDEFINED;
    std::string serviceKey;
    bool connected = false;
};

struct PendingServiceCmd {
    JSContext *ctx = nullptr;
    JSValue cbFn = JS_UNDEFINED;
};

struct DeferredSvcMsg {
    std::string serviceKey;
    std::string topic;
    std::string payloadJson;
};

struct ServiceHub {
    std::mutex mtx;
    std::unordered_map<uint64_t, ServiceProxyEntry> proxies;
    std::unordered_map<int32_t, PendingServiceCmd> pendingCmds;
    std::unordered_set<std::string> readyServices;
    std::unordered_set<std::string> persistentServices;
    std::unordered_map<JSContext *, std::vector<DeferredSvcMsg>> deferredMsgs;
    uint64_t nextProxyId = 1;
    int32_t nextCmdSeq = 1;
    int32_t nextListenerToken = 1;
};

ServiceHub &serviceHub() {
    static ServiceHub hub;
    return hub;
}

uint64_t readProxyId(JSContext *ctx, JSValueConst thisVal) {
    if (!JS_IsObject(thisVal)) return 0;
    JSValue pv = JS_GetPropertyStr(ctx, thisVal, "__of_pid");
    uint64_t pid = 0;
    if (JS_IsNumber(pv)) {
        int64_t v = 0;
        if (JS_ToInt64(ctx, &v, pv) == 0 && v > 0) pid = static_cast<uint64_t>(v);
    }
    JS_FreeValue(ctx, pv);
    return pid;
}

JSValue parseJsonOrString(JSContext *ctx, const std::string &s) {
    if (s.empty()) return JS_UNDEFINED;
    JSValue v = JS_ParseJSON(ctx, s.c_str(), s.size(), "<service>");
    if (JS_IsException(v)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        return JS_NewStringLen(ctx, s.c_str(), s.size());
    }
    return v;
}

void invokeJsCallbackVoid(JSContext *ctx, JSValueConst thisObj, const char *methodName,
                          int argc = 0, JSValueConst *argv = nullptr) {
    if (!ctx || !JS_IsObject(thisObj)) return;
    JSValue fn = JS_GetPropertyStr(ctx, thisObj, methodName);
    if (JS_IsFunction(ctx, fn)) {
        JSValue r = JS_Call(ctx, fn, thisObj, argc, argv);
        if (JS_IsException(r)) {
            dumpQJSException(ctx);
        }
        JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, fn);
}

JSValue js_service_proxy_ctor(JSContext *ctx, JSValueConst newTarget, int /*argc*/, JSValueConst * /*argv*/) {
    JSValue proto = JS_UNDEFINED;
    if (!JS_IsUndefined(newTarget)) {
        proto = JS_GetPropertyStr(ctx, newTarget, "prototype");
    }
    JSValue obj = JS_IsObject(proto) ? JS_NewObjectProto(ctx, proto) : JS_NewObject(ctx);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;

    uint64_t pid = 0;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        pid = serviceHub().nextProxyId++;
    }
    JS_SetPropertyStr(ctx, obj, "__of_pid", JS_NewInt64(ctx, static_cast<int64_t>(pid)));
    JS_SetPropertyStr(ctx, obj, "_ofListeners", JS_NewObject(ctx));
    return obj;
}

JSValue js_service_proxy_isConnected(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    uint64_t pid = readProxyId(ctx, thisVal);
    if (pid == 0) return JS_FALSE;
    std::lock_guard<std::mutex> lk(serviceHub().mtx);
    auto it = serviceHub().proxies.find(pid);
    return JS_NewBool(ctx, it != serviceHub().proxies.end() && it->second.connected);
}

JSValue js_service_proxy_connect(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    if (!JS_IsObject(thisVal) || argc < 1) return JS_FALSE;
    std::string rawUrl = extractOptStrProp(ctx, argv[0], "url");
    if (rawUrl.empty() && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            rawUrl = cs;
            JS_FreeCString(ctx, cs);
        }
    }
    if (rawUrl.empty()) return JS_FALSE;

    std::string serviceKey = g_hooks.normalizeServiceUrl ? g_hooks.normalizeServiceUrl(rawUrl) : rawUrl;
    if (serviceKey.empty()) return JS_FALSE;

    uint64_t pid = readProxyId(ctx, thisVal);
    bool alreadyReady = false;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        if (pid == 0) {
            pid = serviceHub().nextProxyId++;
            JS_SetPropertyStr(ctx, thisVal, "__of_pid", JS_NewInt64(ctx, static_cast<int64_t>(pid)));
        }
        auto it = serviceHub().proxies.find(pid);
        if (it != serviceHub().proxies.end()) {
            if (!JS_IsUndefined(it->second.jsObj)) {
                JS_FreeValue(it->second.ctx, it->second.jsObj);
            }
            it->second.ctx = ctx;
            it->second.jsObj = JS_DupValue(ctx, thisVal);
            it->second.serviceKey = serviceKey;
            it->second.connected = false;
        } else {
            ServiceProxyEntry ent;
            ent.proxyId = pid;
            ent.ctx = ctx;
            ent.jsObj = JS_DupValue(ctx, thisVal);
            ent.serviceKey = serviceKey;
            ent.connected = false;
            serviceHub().proxies.emplace(pid, std::move(ent));
        }
        alreadyReady = (serviceHub().readyServices.count(serviceKey) > 0);
    }

    if (alreadyReady) {
        if (g_hooks.scheduleProxyConnected) {
            g_hooks.scheduleProxyConnected(pid);
        } else {
            notifyProxyConnectedById(pid);
        }
    } else if (g_hooks.requestStartService) {
        g_hooks.requestStartService(serviceKey);
    }
    return JS_TRUE;
}

JSValue js_service_proxy_disconnect(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *) {
    uint64_t pid = readProxyId(ctx, thisVal);
    std::string removedKey;
    JSContext *oldCtx = nullptr;
    JSValue oldObj = JS_UNDEFINED;
    bool wasConnected = false;
    bool stillHasConn = false;
    if (pid != 0) {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        auto it = serviceHub().proxies.find(pid);
        if (it != serviceHub().proxies.end()) {
            removedKey = it->second.serviceKey;
            oldCtx = it->second.ctx;
            oldObj = it->second.jsObj;
            wasConnected = it->second.connected;
            serviceHub().proxies.erase(it);
            for (const auto &kv : serviceHub().proxies) {
                if (kv.second.connected && kv.second.serviceKey == removedKey) {
                    stillHasConn = true;
                    break;
                }
            }
        }
    }
    if (oldCtx && !JS_IsUndefined(oldObj)) {
        JS_FreeValue(oldCtx, oldObj);
    }
    if (wasConnected) {
        if (!stillHasConn && g_hooks.notifyServiceLinkState && !removedKey.empty()) {
            g_hooks.notifyServiceLinkState(removedKey, false);
        }
        invokeJsCallbackVoid(ctx, thisVal, "onDisconnected");
    }
    return JS_TRUE;
}

JSValue js_service_proxy_sendCommand(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *actCs = JS_ToCString(ctx, argv[0]);
    if (!actCs) return JS_FALSE;
    std::string action(actCs);
    JS_FreeCString(ctx, actCs);

    uint64_t pid = readProxyId(ctx, thisVal);
    std::string serviceKey;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        auto it = serviceHub().proxies.find(pid);
        if (it != serviceHub().proxies.end()) {
            serviceKey = it->second.serviceKey;
        }
    }

    if (serviceKey.empty() || !g_hooks.dispatchServiceCommand) {
        if (argc >= 3 && JS_IsFunction(ctx, argv[2])) {
            JSValue args[2] = {JS_NewInt32(ctx, 50), JS_NewString(ctx, "")};
            JSValue r = JS_Call(ctx, argv[2], JS_UNDEFINED, 2, args);
            if (JS_IsException(r)) dumpQJSException(ctx);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, args[0]);
            JS_FreeValue(ctx, args[1]);
        }
        return JS_FALSE;
    }

    std::string paramsJson;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        JSValue jv = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsString(jv)) {
            const char *js = JS_ToCString(ctx, jv);
            if (js) {
                paramsJson = js;
                JS_FreeCString(ctx, js);
            }
        }
        if (JS_IsException(jv)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, jv);
    }

    int32_t reqId = 0;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        reqId = serviceHub().nextCmdSeq++;
        if (serviceHub().nextCmdSeq <= 0) serviceHub().nextCmdSeq = 1;
        if (argc >= 3 && JS_IsFunction(ctx, argv[2])) {
            PendingServiceCmd cmd;
            cmd.ctx = ctx;
            cmd.cbFn = JS_DupValue(ctx, argv[2]);
            serviceHub().pendingCmds.emplace(reqId, std::move(cmd));
        }
    }

    g_hooks.dispatchServiceCommand(serviceKey, reqId, action, paramsJson);
    return JS_TRUE;
}

JSValue js_service_proxy_on(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    if (!JS_IsObject(thisVal) || argc < 2 || !JS_IsFunction(ctx, argv[1])) {
        return JS_NewInt32(ctx, 0);
    }
    const char *topic = JS_ToCString(ctx, argv[0]);
    if (!topic) return JS_NewInt32(ctx, 0);

    int32_t tok = 0;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        tok = serviceHub().nextListenerToken++;
        if (serviceHub().nextListenerToken <= 0) serviceHub().nextListenerToken = 1;
    }

    JSValue map = JS_GetPropertyStr(ctx, thisVal, "_ofListeners");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, thisVal, "_ofListeners", JS_DupValue(ctx, map));
    }
    JSValue arr = JS_GetPropertyStr(ctx, map, topic);
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, map, topic, JS_DupValue(ctx, arr));
    }
    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToUint32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);

    JSValue item = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, item, "id", JS_NewInt32(ctx, tok));
    JS_SetPropertyStr(ctx, item, "fn", JS_DupValue(ctx, argv[1]));
    JS_SetPropertyUint32(ctx, arr, len, item);

    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, map);
    JS_FreeCString(ctx, topic);
    return JS_NewInt32(ctx, tok);
}

JSValue js_service_proxy_off(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    if (!JS_IsObject(thisVal) || argc < 1) return JS_UNDEFINED;
    const char *topic = JS_ToCString(ctx, argv[0]);
    if (!topic) return JS_UNDEFINED;

    JSValue map = JS_GetPropertyStr(ctx, thisVal, "_ofListeners");
    if (JS_IsObject(map)) {
        if (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) {
            JS_SetPropertyStr(ctx, map, topic, JS_NewArray(ctx));
        } else {
            bool byTok = JS_IsNumber(argv[1]);
            int32_t tok = 0;
            if (byTok) JS_ToInt32(ctx, &tok, argv[1]);
            JSValue arr = JS_GetPropertyStr(ctx, map, topic);
            if (JS_IsArray(ctx, arr)) {
                JSValue next = JS_NewArray(ctx);
                uint32_t len = 0, outIdx = 0;
                JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                JS_ToUint32(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue item = JS_GetPropertyUint32(ctx, arr, i);
                    bool remove = false;
                    if (byTok) {
                        JSValue idv = JS_GetPropertyStr(ctx, item, "id");
                        int32_t iid = 0;
                        if (JS_IsNumber(idv) && JS_ToInt32(ctx, &iid, idv) == 0 && iid == tok) {
                            remove = true;
                        }
                        JS_FreeValue(ctx, idv);
                    } else {
                        JSValue fnv = JS_GetPropertyStr(ctx, item, "fn");
                        remove = (JS_VALUE_GET_PTR(fnv) == JS_VALUE_GET_PTR(argv[1]));
                        JS_FreeValue(ctx, fnv);
                    }
                    if (!remove) {
                        JS_SetPropertyUint32(ctx, next, outIdx++, item);
                    } else {
                        JS_FreeValue(ctx, item);
                    }
                }
                JS_SetPropertyStr(ctx, map, topic, next);
            }
            JS_FreeValue(ctx, arr);
        }
    }
    JS_FreeValue(ctx, map);
    JS_FreeCString(ctx, topic);
    return JS_UNDEFINED;
}

int initServiceProxyModule(JSContext *ctx, JSModuleDef *m) {
    JSValue ctor = JS_NewCFunction2(ctx, js_service_proxy_ctor, "ServiceProxy", 0,
                                    JS_CFUNC_constructor_or_func, 0);
    JSValue proto = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, proto, "isConnected",
                      JS_NewCFunction(ctx, js_service_proxy_isConnected, "isConnected", 0));
    JS_SetPropertyStr(ctx, proto, "connect",
                      JS_NewCFunction(ctx, js_service_proxy_connect, "connect", 1));
    JS_SetPropertyStr(ctx, proto, "sendCommand",
                      JS_NewCFunction(ctx, js_service_proxy_sendCommand, "sendCommand", 3));
    JS_SetPropertyStr(ctx, proto, "disconnect",
                      JS_NewCFunction(ctx, js_service_proxy_disconnect, "disconnect", 0));
    JS_SetPropertyStr(ctx, proto, "on",
                      JS_NewCFunction(ctx, js_service_proxy_on, "on", 2));
    JS_SetPropertyStr(ctx, proto, "off",
                      JS_NewCFunction(ctx, js_service_proxy_off, "off", 2));
    JS_SetPropertyStr(ctx, proto, "subscribe",
                      JS_NewCFunction(ctx, js_service_proxy_on, "subscribe", 2));
    JS_SetPropertyStr(ctx, proto, "unsubscribe",
                      JS_NewCFunction(ctx, js_service_proxy_off, "unsubscribe", 2));
    JS_SetConstructor(ctx, ctor, proto);
    JS_FreeValue(ctx, proto);
    JS_SetModuleExport(ctx, m, "ServiceProxy", JS_DupValue(ctx, ctor));
    JS_SetModuleExport(ctx, m, "default", ctor);
    return 0;
}

JSValue js_service_start_stub(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc >= 1) {
        std::string rawUrl = extractOptStrProp(ctx, argv[0], "url");
        if (rawUrl.empty() && JS_IsString(argv[0])) {
            const char *cs = JS_ToCString(ctx, argv[0]);
            if (cs) {
                rawUrl = cs;
                JS_FreeCString(ctx, cs);
            }
        }
        if (!rawUrl.empty()) {
            std::string sk = g_hooks.normalizeServiceUrl ? g_hooks.normalizeServiceUrl(rawUrl) : rawUrl;
            if (!sk.empty() && g_hooks.requestStartService) {
                g_hooks.requestStartService(sk);
            }
        }
    }
    invokeSuccessIfPresent(ctx, argc, argv, JS_TRUE);
    return makeResolvedPromise(ctx, JS_TRUE);
}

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

JSModuleDef *loadServiceProxyModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = JS_NewCModule(ctx, name, initServiceProxyModule);
    if (!m) return nullptr;
    JS_AddModuleExport(ctx, m, "ServiceProxy");
    JS_AddModuleExport(ctx, m, "default");
    return m;
}

JSModuleDef *loadServiceModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"startService", js_service_start_stub, 2},
        {"startServiceProvider", js_service_start_stub, 2},
        {"stopService", js_stub_true, 1},
        {"stopProvider", js_stub_true, 1},
        {"tryFinishApp", js_stub_true, 0},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"subscribe", js_global_on, 2},
        {"unsubscribe", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "Service");
}

JSModuleDef *loadStubModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getInfo", js_noop_stub, 1},
        {"getStatus", js_noop_stub, 1},
        {"isConnected", js_stub_false, 0},
        {"isReady", js_stub_true, 0},
        {"getConnectedDevices", js_stub_empty_array, 0},
        {"getUpdateInfo", js_stub_update_info, 1},
        {"start", js_noop_stub, 1},
        {"stop", js_noop_stub, 1},
        {"report", js_noop_stub, 1},
        {"log", js_noop_stub, 2},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"subscribe", js_global_on, 2},
        {"unsubscribe", js_global_off, 2},
    };
    const char *alias = "StubModule";
    const char *alias2 = nullptr;
    if (strcmp(name, "bluetooth") == 0) { alias = "Bluetooth"; alias2 = "BlueTooth"; }
    else if (strcmp(name, "headSetInfo") == 0) alias = "HeadSetInfo";
    else if (strcmp(name, "buttonEvent") == 0) alias = "ButtonEvent";
    else if (strcmp(name, "gsensor") == 0) { alias = "GSensor"; alias2 = "Gsensor"; }
    else if (strcmp(name, "updater") == 0) alias = "Updater";
    else if (strcmp(name, "ota") == 0) alias = "Ota";
    else if (strcmp(name, "logmanager") == 0) alias = "LogManager";
    else if (strcmp(name, "dictpenHome") == 0) alias = "DictpenHome";
    else if (strcmp(name, "resource") == 0) alias = "Resource";
    else if (strcmp(name, "lte") == 0) alias = "Lte";
    else if (strcmp(name, "pin") == 0) alias = "Pin";
    else if (strcmp(name, "tel") == 0) alias = "Tel";
    else if (strcmp(name, "settings") == 0) alias = "Settings";
    else if (strcmp(name, "textbook") == 0) alias = "Textbook";
    else if (strcmp(name, "lookup_word") == 0) alias = "LookupWord";
    else if (strcmp(name, "streamTTS") == 0) alias = "StreamTTS";
    else if (strcmp(name, "userCenter") == 0 || strcmp(name, "usercenter") == 0) alias = "UserCenter";
    else if (strcmp(name, "uploadapplog") == 0) alias = "UploadAppLog";
    else if (strcmp(name, "dlink") == 0) alias = "DLink";
    return buildSimpleCModule(ctx, name, kEntries, alias, nullptr, 1, alias2);
}

JSValue js_im_empty_str(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewString(ctx, "");
}

JSModuleDef *loadImModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"supportChinese", js_stub_false, 0},
        {"searchWord", js_stub_empty_array, 1},
        {"getCandidates", js_stub_empty_array, 1},
        {"append", js_im_empty_str, 1},
        {"choose", js_im_empty_str, 1},
        {"delete", js_im_empty_str, 0},
        {"del", js_im_empty_str, 0},
        {"confirm", js_stub_true, 0},
        {"commit", js_stub_true, 0},
        {"clear", js_noop_stub, 0},
        {"reset", js_noop_stub, 0},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
        {"subscribe", js_global_on, 2},
        {"unsubscribe", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "IM");
}

JSValue js_openfalcon_getRuntimeInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const auto &prof = activeDeviceProfile();
    const bool gpuOk = g_win && g_win->isGpuAccelerated();
    const int scrW = g_win ? g_win->logicalWidth() : prof.screenWidth;
    const int scrH = g_win ? g_win->logicalHeight() : prof.screenHeight;

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "engine", JS_NewString(ctx, "OpenFalcon"));
    JS_SetPropertyStr(ctx, obj, "version", JS_NewString(ctx, kOpenFalconVersion));
    JS_SetPropertyStr(ctx, obj, "apiLevel", JS_NewInt32(ctx, kOpenFalconApiLevel));
    JS_SetPropertyStr(ctx, obj, "tier", JS_NewString(ctx, runtimeDeviceTier(prof).c_str()));
    JS_SetPropertyStr(ctx, obj, "boardId", JS_NewString(ctx, prof.boardId.c_str()));
    JS_SetPropertyStr(ctx, obj, "platformId", JS_NewString(ctx, prof.platformId.c_str()));
    JS_SetPropertyStr(ctx, obj, "shortModel", JS_NewString(ctx, prof.shortModel.c_str()));
    JS_SetPropertyStr(ctx, obj, "deviceModel", JS_NewString(ctx, prof.deviceModel.c_str()));
    JS_SetPropertyStr(ctx, obj, "osName", JS_NewString(ctx, prof.osName.c_str()));
    JS_SetPropertyStr(ctx, obj, "screenWidth", JS_NewInt32(ctx, scrW));
    JS_SetPropertyStr(ctx, obj, "screenHeight", JS_NewInt32(ctx, scrH));
    JS_SetPropertyStr(ctx, obj, "displayBpp", JS_NewInt32(ctx, prof.display.drmBpp));
    JS_SetPropertyStr(ctx, obj, "supportsLeftHandMode", JS_NewBool(ctx, prof.supportsLeftHandMode));
    const std::string homeId = g_hooks.getHomeAppId ? g_hooks.getHomeAppId() : prof.defaultHomeAppId;
    const std::string panelId = g_hooks.getTopPanelAppId ? g_hooks.getTopPanelAppId() : prof.topPanelAppId;
    const std::string stockSetId = g_hooks.getStockSettingsAppId ? g_hooks.getStockSettingsAppId() : std::string("8080272425914438");
    const ShellConfigSnapshot sc = g_hooks.getShellConfig ? g_hooks.getShellConfig() : ShellConfigSnapshot{};
    const std::string selHome = !sc.selectedHomeAppId.empty() ? sc.selectedHomeAppId : loadShellPrefs(prof).selectedHomeAppId;
    const std::string selSysUi = !sc.selectedSysUiAppId.empty() ? sc.selectedSysUiAppId : loadShellPrefs(prof).selectedSysUiAppId;
    JS_SetPropertyStr(ctx, obj, "homeAppId", JS_NewString(ctx, homeId.c_str()));
    JS_SetPropertyStr(ctx, obj, "topPanelAppId", JS_NewString(ctx, panelId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppId", JS_NewString(ctx, selHome.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppName", JS_NewString(ctx, sc.selectedHomeAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppId", JS_NewString(ctx, selSysUi.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppName", JS_NewString(ctx, sc.selectedSysUiAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockHomeAppId", JS_NewString(ctx, prof.stockHomeAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockSettingsAppId", JS_NewString(ctx, stockSetId.c_str()));
    JS_SetPropertyStr(ctx, obj, "gpuAccelerated", JS_NewBool(ctx, gpuOk));
    JS_SetPropertyStr(ctx, obj, "renderer", JS_NewString(ctx, g_win ? g_win->rendererName().c_str() : "Cairo-SHM"));
    JS_SetPropertyStr(ctx, obj, "maxIdleBackgroundApps",
                      JS_NewInt32(ctx, static_cast<int32_t>(prof.memory.maxIdleBackgroundApps)));
    JS_SetPropertyStr(ctx, obj, "jsHeapLimitBytes",
                      JS_NewFloat64(ctx, static_cast<double>(prof.memory.jsHeapLimitBytes)));
    JS_SetPropertyStr(ctx, obj, "imageCacheMaxBytes",
                      JS_NewFloat64(ctx, static_cast<double>(prof.memory.imageCacheMaxBytes)));
    JS_SetPropertyStr(ctx, obj, "touchMode",
                      JS_NewString(ctx, (g_hooks.getTouchMode ? g_hooks.getTouchMode() : loadTouchModePref(prof)).c_str()));
    JS_SetPropertyStr(ctx, obj, "effectiveTouchProfile",
                      JS_NewString(ctx, (g_hooks.getEffectiveTouchProfile ? g_hooks.getEffectiveTouchProfile() : std::string("standard")).c_str()));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_openfalcon_hasCapability(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *cs = JS_ToCString(ctx, argv[0]);
    if (!cs) return JS_FALSE;
    std::string cap(cs);
    JS_FreeCString(ctx, cs);
    const bool gpuOk = g_win && g_win->isGpuAccelerated();
    return JS_NewBool(ctx, hasRuntimeCapability(cap, gpuOk, activeDeviceProfile()));
}

JSValue js_openfalcon_getCapabilities(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const bool gpuOk = g_win && g_win->isGpuAccelerated();
    std::vector<std::string> caps = listRuntimeCapabilities(gpuOk, activeDeviceProfile());
    JSValue arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < caps.size(); ++i) {
        JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, caps[i].c_str()));
    }
    invokeSuccessIfPresent(ctx, argc, argv, arr);
    return arr;
}

JSValue js_openfalcon_resolvePath(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewString(ctx, "");
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string resolved = resolveAppLocalPath(ctx, raw);
    return JS_NewString(ctx, resolved.c_str());
}

JSValue buildMediaSessionJsObj(JSContext *ctx, const MediaSessionRecord &ms) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "active", JS_NewBool(ctx, ms.active));
    JS_SetPropertyStr(ctx, obj, "playing", JS_NewBool(ctx, ms.playing));
    JS_SetPropertyStr(ctx, obj, "paused", JS_NewBool(ctx, ms.paused));
    JS_SetPropertyStr(ctx, obj, "appId", JS_NewString(ctx, ms.appId.c_str()));
    JS_SetPropertyStr(ctx, obj, "appName", JS_NewString(ctx, ms.appName.c_str()));
    JS_SetPropertyStr(ctx, obj, "iconPath", JS_NewString(ctx, ms.iconPath.c_str()));
    JS_SetPropertyStr(ctx, obj, "title", JS_NewString(ctx, ms.title.c_str()));
    JS_SetPropertyStr(ctx, obj, "artist", JS_NewString(ctx, ms.artist.c_str()));
    JS_SetPropertyStr(ctx, obj, "coverUri", JS_NewString(ctx, ms.coverUri.c_str()));
    JS_SetPropertyStr(ctx, obj, "actionUrl", JS_NewString(ctx, ms.actionUrl.c_str()));
    JS_SetPropertyStr(ctx, obj, "positionMs", JS_NewInt64(ctx, ms.estimatedPositionMs()));
    JS_SetPropertyStr(ctx, obj, "durationMs", JS_NewInt64(ctx, ms.durationMs));
    JS_SetPropertyStr(ctx, obj, "rate", JS_NewFloat64(ctx, ms.rate));
    JS_SetPropertyStr(ctx, obj, "explicitSdk", JS_NewBool(ctx, ms.explicitSdk));
    JS_SetPropertyStr(ctx, obj, "capabilitiesMask", JS_NewUint32(ctx, ms.capabilitiesMask));
    return obj;
}

JSValue buildNotificationJsObj(JSContext *ctx, const NotificationItem &n) {
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "id", JS_NewFloat64(ctx, static_cast<double>(n.id)));
    JS_SetPropertyStr(ctx, obj, "appId", JS_NewString(ctx, n.appId.c_str()));
    JS_SetPropertyStr(ctx, obj, "appName", JS_NewString(ctx, n.appName.c_str()));
    JS_SetPropertyStr(ctx, obj, "tag", JS_NewString(ctx, n.tag.c_str()));
    JS_SetPropertyStr(ctx, obj, "title", JS_NewString(ctx, n.title.c_str()));
    JS_SetPropertyStr(ctx, obj, "body", JS_NewString(ctx, n.body.c_str()));
    JS_SetPropertyStr(ctx, obj, "actionUrl", JS_NewString(ctx, n.actionUrl.c_str()));
    JS_SetPropertyStr(ctx, obj, "priority", JS_NewInt32(ctx, static_cast<int32_t>(n.priority)));
    JS_SetPropertyStr(ctx, obj, "ongoing", JS_NewBool(ctx, n.ongoing));
    JS_SetPropertyStr(ctx, obj, "read", JS_NewBool(ctx, n.read));
    JS_SetPropertyStr(ctx, obj, "timestampMs", JS_NewInt64(ctx, n.timestampMs));
    return obj;
}

JSValue js_openfalcon_getSystemSnapshot(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    auto &hal = DeviceHalHub::instance();
    const auto &prof = activeDeviceProfile();
    const HalBatteryStatus bat = hal.getBatteryStatus();
    const HalWifiSummary wifiSum = hal.getWifiSummary(false);
    const HalBluetoothSummary btSum = hal.getBluetoothSummary(false);
    const AudioRouteState route = hal.currentAudioRoute();
    const MediaSessionRecord ms = MediaSessionManager::instance().currentSession();

    std::time_t tt = std::time(nullptr);
    std::tm tmBuf{};
    localtime_r(&tt, &tmBuf);
    char timeBuf[16];
    char dateBuf[16];
    snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min);
    snprintf(dateBuf, sizeof(dateBuf), "%02d-%02d", tmBuf.tm_mon + 1, tmBuf.tm_mday);

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "timeStr", JS_NewString(ctx, timeBuf));
    JS_SetPropertyStr(ctx, obj, "dateStr", JS_NewString(ctx, dateBuf));

    JSValue batObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, batObj, "level", JS_NewInt32(ctx, bat.level));
    JS_SetPropertyStr(ctx, batObj, "charging", JS_NewBool(ctx, bat.charging));
    JS_SetPropertyStr(ctx, obj, "battery", batObj);

    JSValue wifiObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, wifiObj, "enabled", JS_NewBool(ctx, wifiSum.enabled));
    JS_SetPropertyStr(ctx, wifiObj, "connected", JS_NewBool(ctx, wifiSum.connected));
    JS_SetPropertyStr(ctx, wifiObj, "ssid", JS_NewString(ctx, wifiSum.ssid.c_str()));
    JS_SetPropertyStr(ctx, wifiObj, "ip", JS_NewString(ctx, wifiSum.ip.c_str()));
    JS_SetPropertyStr(ctx, obj, "wifi", wifiObj);

    JSValue btObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, btObj, "supported", JS_NewBool(ctx, btSum.supported));
    JS_SetPropertyStr(ctx, btObj, "enabled", JS_NewBool(ctx, btSum.enabled));
    JS_SetPropertyStr(ctx, btObj, "connected", JS_NewBool(ctx, btSum.connected));
    JS_SetPropertyStr(ctx, btObj, "deviceName", JS_NewString(ctx, btSum.deviceName.c_str()));
    JS_SetPropertyStr(ctx, btObj, "deviceMac", JS_NewString(ctx, btSum.deviceMac.c_str()));
    JS_SetPropertyStr(ctx, obj, "bluetooth", btObj);

    JSValue rtObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, rtObj, "kind", JS_NewString(ctx, audioOutputKindToString(route.kind)));
    JS_SetPropertyStr(ctx, rtObj, "deviceName", JS_NewString(ctx, route.deviceName.c_str()));
    JS_SetPropertyStr(ctx, rtObj, "btMac", JS_NewString(ctx, route.btMac.c_str()));
    JS_SetPropertyStr(ctx, rtObj, "btConnected", JS_NewBool(ctx, route.btConnected));
    JS_SetPropertyStr(ctx, rtObj, "manualSpeakerOverride", JS_NewBool(ctx, route.manualSpeakerOverride));
    JS_SetPropertyStr(ctx, obj, "audioRoute", rtObj);

    JS_SetPropertyStr(ctx, obj, "volume", JS_NewInt32(ctx, hal.getVolumePercent()));
    JS_SetPropertyStr(ctx, obj, "brightness", JS_NewInt32(ctx, hal.getBrightnessPercent()));
    const PenGripHand curGrip = hal.getGripHand();
    const int curRot = gripHandScreenRotationDeg(curGrip, prof.gripRightRotates180, prof.supportsLeftHandMode);
    JS_SetPropertyStr(ctx, obj, "gripHand", JS_NewString(ctx, gripHandToString(curGrip)));
    JS_SetPropertyStr(ctx, obj, "supportsLeftHandMode", JS_NewBool(ctx, prof.supportsLeftHandMode));
    JS_SetPropertyStr(ctx, obj, "gripRightRotates180", JS_NewBool(ctx, prof.gripRightRotates180));
    JS_SetPropertyStr(ctx, obj, "screenRotation", JS_NewInt32(ctx, curRot));

    const std::string mode = g_hooks.getShellMode ? g_hooks.getShellMode() : loadShellModePref(prof);
    const auto gPol = getRuntimeGuardrailPolicy();
    const auto gStats = getGuardrailStats();
    const bool sidecarAvail = g_hooks.isStockSidecarAvailable
                                  ? g_hooks.isStockSidecarAvailable()
                                  : prof.quirks.useStockFalconSidecar;
    const std::string homeId = g_hooks.getHomeAppId ? g_hooks.getHomeAppId() : prof.defaultHomeAppId;
    const std::string panelId = g_hooks.getTopPanelAppId ? g_hooks.getTopPanelAppId() : prof.topPanelAppId;
    const std::string stockSetId = g_hooks.getStockSettingsAppId ? g_hooks.getStockSettingsAppId() : std::string("8080272425914438");
    const ShellConfigSnapshot sc = g_hooks.getShellConfig ? g_hooks.getShellConfig() : ShellConfigSnapshot{};
    const std::string selHome = !sc.selectedHomeAppId.empty() ? sc.selectedHomeAppId : loadShellPrefs(prof).selectedHomeAppId;
    const std::string selSysUi = !sc.selectedSysUiAppId.empty() ? sc.selectedSysUiAppId : loadShellPrefs(prof).selectedSysUiAppId;
    JS_SetPropertyStr(ctx, obj, "homeAppId", JS_NewString(ctx, homeId.c_str()));
    JS_SetPropertyStr(ctx, obj, "topPanelAppId", JS_NewString(ctx, panelId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppId", JS_NewString(ctx, selHome.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppName", JS_NewString(ctx, sc.selectedHomeAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppId", JS_NewString(ctx, selSysUi.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppName", JS_NewString(ctx, sc.selectedSysUiAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockHomeAppId", JS_NewString(ctx, prof.stockHomeAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockSettingsAppId", JS_NewString(ctx, stockSetId.c_str()));
    JS_SetPropertyStr(ctx, obj, "shellMode", JS_NewString(ctx, mode.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockShellAvailable", JS_NewBool(ctx, !prof.stockHomeAppId.empty()));
    JS_SetPropertyStr(ctx, obj, "stockSidecarAvailable", JS_NewBool(ctx, sidecarAvail));
    JS_SetPropertyStr(ctx, obj, "touchMode",
                      JS_NewString(ctx, (g_hooks.getTouchMode ? g_hooks.getTouchMode() : loadTouchModePref(prof)).c_str()));
    JS_SetPropertyStr(ctx, obj, "effectiveTouchProfile",
                      JS_NewString(ctx, (g_hooks.getEffectiveTouchProfile ? g_hooks.getEffectiveTouchProfile() : std::string("standard")).c_str()));
    JS_SetPropertyStr(ctx, obj, "guardrailMode", JS_NewString(ctx, guardrailModeName(gPol.globalMode)));
    JS_SetPropertyStr(ctx, obj, "guardrailInterceptCount",
                      JS_NewInt64(ctx, static_cast<int64_t>(gStats.blockedCount + gStats.sanitizedCount)));
    JS_SetPropertyStr(ctx, obj, "guardrailWarnCount",
                      JS_NewInt64(ctx, static_cast<int64_t>(gStats.warnedCount)));
    JS_SetPropertyStr(ctx, obj, "unreadNotifications",
                      JS_NewInt32(ctx, static_cast<int32_t>(NotificationCenter::instance().unreadCount())));
    JS_SetPropertyStr(ctx, obj, "mediaSession", buildMediaSessionJsObj(ctx, ms));
    invokeSuccessIfPresent(ctx, argc, argv, obj);
    return obj;
}

JSValue js_openfalcon_setVolume(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int pct = DeviceHalHub::instance().getVolumePercent();
    if (argc >= 1 && JS_IsNumber(argv[0])) {
        double d = static_cast<double>(pct);
        JS_ToFloat64(ctx, &d, argv[0]);
        pct = std::clamp(static_cast<int>(std::lround(d)), 0, 100);
        (void)DeviceHalHub::instance().setVolumePercent(pct);
    }
    return JS_NewInt32(ctx, DeviceHalHub::instance().getVolumePercent());
}

JSValue js_openfalcon_setBrightness(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int pct = DeviceHalHub::instance().getBrightnessPercent();
    if (argc >= 1 && JS_IsNumber(argv[0])) {
        double d = static_cast<double>(pct);
        JS_ToFloat64(ctx, &d, argv[0]);
        pct = std::clamp(static_cast<int>(std::lround(d)), 1, 100);
        (void)DeviceHalHub::instance().setBrightnessPercent(pct);
    }
    return JS_NewInt32(ctx, DeviceHalHub::instance().getBrightnessPercent());
}

JSValue js_openfalcon_setGripHand(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    PenGripHand grip = DeviceHalHub::instance().getGripHand();
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            grip = parseGripHand(cs, grip);
            JS_FreeCString(ctx, cs);
            DeviceHalHub::instance().setGripHand(grip);
            if (g_win) {
                setActiveWindowRotated180(g_win->isRotated180());
                g_win->markDirty();
            }
        }
    }
    return JS_NewString(ctx, gripHandToString(DeviceHalHub::instance().getGripHand()));
}

JSValue js_openfalcon_getTouchMode(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    const std::string mode = g_hooks.getTouchMode ? g_hooks.getTouchMode() : loadTouchModePref(activeDeviceProfile());
    return JS_NewString(ctx, mode.c_str());
}

JSValue js_openfalcon_setTouchMode(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string mode = g_hooks.getTouchMode ? g_hooks.getTouchMode() : loadTouchModePref(activeDeviceProfile());
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            const TouchModePref parsed = parseTouchModePref(cs, TouchModePref::Auto);
            mode = touchModePrefToString(parsed);
            JS_FreeCString(ctx, cs);
            if (g_hooks.setTouchMode) {
                (void)g_hooks.setTouchMode(mode);
            } else {
                saveTouchModePref(mode, activeDeviceProfile());
            }
        }
    }
    const std::string cur = g_hooks.getTouchMode ? g_hooks.getTouchMode() : loadTouchModePref(activeDeviceProfile());
    return JS_NewString(ctx, cur.c_str());
}

JSValue js_openfalcon_setWifiEnabled(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "openfalcon.setWifiEnabled")) {
        return JS_FALSE;
    }
    bool en = true;
    if (argc >= 1) en = (JS_ToBool(ctx, argv[0]) > 0);
    return JS_NewBool(ctx, DeviceHalHub::instance().setWifiEnabled(en));
}

JSValue js_openfalcon_setBluetoothEnabled(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "openfalcon.setBluetoothEnabled")) {
        return JS_FALSE;
    }
    bool en = true;
    if (argc >= 1) en = (JS_ToBool(ctx, argv[0]) > 0);
    return JS_NewBool(ctx, DeviceHalHub::instance().setBluetoothEnabled(en));
}

JSValue js_openfalcon_setManualSpeakerOverride(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.sysui|shell.settings", "openfalcon.setManualSpeakerOverride")) {
        return JS_FALSE;
    }
    bool force = false;
    if (argc >= 1) force = (JS_ToBool(ctx, argv[0]) > 0);
    return JS_NewBool(ctx, DeviceHalHub::instance().setManualSpeakerOverride(force));
}

JSValue js_openfalcon_getMediaSession(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return buildMediaSessionJsObj(ctx, MediaSessionManager::instance().currentSession());
}

JSValue js_openfalcon_dispatchMediaControl(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const auto cur = MediaSessionManager::instance().currentSession();
    if (!cur.active) {
        return JS_FALSE;
    }
    const std::string caller = JQuick::getAppid(ctx);
    const bool ownsSession = !caller.empty() && cur.appId == caller;
    const bool isShell = hasCallerShellPermissionSilent(ctx, "shell.launcher|shell.sysui");
    if (!ownsSession && !isShell) {
        (void)checkCallerShellPermission(ctx, "shell.launcher|shell.sysui", "openfalcon.dispatchMediaControl");
        return JS_FALSE;
    }
    std::string actStr;
    if (JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { actStr = cs; JS_FreeCString(ctx, cs); }
    }
    int64_t seekMs = 0;
    if (argc >= 2 && JS_IsNumber(argv[1])) {
        JS_ToInt64(ctx, &seekMs, argv[1]);
    }
    bool ok = MediaSessionManager::instance().dispatchControl(
        parseMediaControlAction(actStr), seekMs, isShell ? std::string() : caller);
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_updateMediaSession(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string appId = JQuick::getAppid(ctx);
    if (appId.empty() || argc < 1 || !JS_IsObject(argv[0])) return JS_FALSE;
    MediaSessionUpdate upd;
    auto optStr = [&](const char *k, bool &hasFlag, std::string &dst) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0], k);
        if (JS_IsString(v)) {
            const char *cs = JS_ToCString(ctx, v);
            if (cs) { dst = cs; JS_FreeCString(ctx, cs); hasFlag = true; }
        }
        JS_FreeValue(ctx, v);
    };
    optStr("title", upd.hasTitle, upd.title);
    optStr("artist", upd.hasArtist, upd.artist);
    optStr("coverUri", upd.hasCoverUri, upd.coverUri);
    optStr("actionUrl", upd.hasActionUrl, upd.actionUrl);
    JSValue dv = JS_GetPropertyStr(ctx, argv[0], "durationMs");
    if (JS_IsNumber(dv)) { JS_ToInt64(ctx, &upd.durationMs, dv); upd.hasDurationMs = true; }
    JS_FreeValue(ctx, dv);
    JSValue pv = JS_GetPropertyStr(ctx, argv[0], "positionMs");
    if (JS_IsNumber(pv)) { JS_ToInt64(ctx, &upd.positionMs, pv); upd.hasPositionMs = true; }
    JS_FreeValue(ctx, pv);
    JSValue rv = JS_GetPropertyStr(ctx, argv[0], "rate");
    if (JS_IsNumber(rv)) { JS_ToFloat64(ctx, &upd.rate, rv); upd.hasRate = true; }
    JS_FreeValue(ctx, rv);
    JSValue plv = JS_GetPropertyStr(ctx, argv[0], "playing");
    if (JS_IsBool(plv)) { upd.playing = (JS_ToBool(ctx, plv) > 0); upd.hasPlaying = true; }
    JS_FreeValue(ctx, plv);
    JSValue pav = JS_GetPropertyStr(ctx, argv[0], "paused");
    if (JS_IsBool(pav)) { upd.paused = (JS_ToBool(ctx, pav) > 0); upd.hasPaused = true; }
    JS_FreeValue(ctx, pav);
    JSValue cmv = JS_GetPropertyStr(ctx, argv[0], "capabilitiesMask");
    if (JS_IsNumber(cmv)) {
        uint32_t m = 0;
        JS_ToUint32(ctx, &m, cmv);
        upd.capabilitiesMask = m;
        upd.hasCapabilitiesMask = true;
    }
    JS_FreeValue(ctx, cmv);
    MediaSessionManager::instance().updateExplicitSession(appId, upd);
    return JS_TRUE;
}

JSValue js_openfalcon_clearMediaSession(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::string appId = JQuick::getAppid(ctx);
    if (!appId.empty()) MediaSessionManager::instance().clearSession(appId);
    return JS_TRUE;
}

JSValue js_openfalcon_onMediaAction(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue g = JS_GetGlobalObject(ctx);
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        JS_SetPropertyStr(ctx, g, "__of_dispatch_media_action", JS_DupValue(ctx, argv[0]));
    } else {
        JS_SetPropertyStr(ctx, g, "__of_dispatch_media_action", JS_UNDEFINED);
    }
    JS_FreeValue(ctx, g);
    return JS_UNDEFINED;
}

JSValue js_openfalcon_listNotifications(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    const auto items = NotificationCenter::instance().list();
    JSValue arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < items.size(); ++i) {
        JS_SetPropertyUint32(ctx, arr, i, buildNotificationJsObj(ctx, items[i]));
    }
    return arr;
}

JSValue js_openfalcon_postNotification(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewFloat64(ctx, 0.0);
    NotificationPostOptions opts;
    opts.appId = extractOptStrProp(ctx, argv[0], "appId", JQuick::getAppid(ctx));
    opts.appName = extractOptStrProp(ctx, argv[0], "appName", "");
    opts.tag = extractOptStrProp(ctx, argv[0], "tag", "");
    opts.title = extractOptStrProp(ctx, argv[0], "title", "");
    opts.body = extractOptStrProp(ctx, argv[0], "body", "");
    opts.actionUrl = extractOptStrProp(ctx, argv[0], "actionUrl", "");
    JSValue ongoingV = JS_GetPropertyStr(ctx, argv[0], "ongoing");
    if (JS_IsBool(ongoingV)) opts.ongoing = (JS_ToBool(ctx, ongoingV) > 0);
    JS_FreeValue(ctx, ongoingV);
    JSValue headsUpV = JS_GetPropertyStr(ctx, argv[0], "headsUp");
    if (JS_IsBool(headsUpV)) opts.headsUp = (JS_ToBool(ctx, headsUpV) > 0);
    JS_FreeValue(ctx, headsUpV);
    JSValue prioV = JS_GetPropertyStr(ctx, argv[0], "priority");
    if (JS_IsNumber(prioV)) {
        int32_t pv = 1;
        JS_ToInt32(ctx, &pv, prioV);
        opts.priority = (pv <= 0) ? NotificationPriority::Low
                      : (pv >= 2) ? NotificationPriority::High
                                  : NotificationPriority::Default;
    } else if (JS_IsString(prioV)) {
        const char *cs = JS_ToCString(ctx, prioV);
        if (cs) {
            std::string s(cs);
            JS_FreeCString(ctx, cs);
            if (s == "low") opts.priority = NotificationPriority::Low;
            else if (s == "high") opts.priority = NotificationPriority::High;
        }
    }
    JS_FreeValue(ctx, prioV);
    uint64_t id = NotificationCenter::instance().post(opts);
    return JS_NewFloat64(ctx, static_cast<double>(id));
}

JSValue js_openfalcon_dismissNotification(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    double d = 0.0;
    if (JS_ToFloat64(ctx, &d, argv[0]) != 0 || d <= 0.0) return JS_FALSE;
    const uint64_t targetId = static_cast<uint64_t>(d);
    const std::string caller = JQuick::getAppid(ctx);
    if (!caller.empty()) {
        bool ownedByCaller = false;
        const auto items = NotificationCenter::instance().list();
        for (const auto &it : items) {
            if (it.id == targetId) {
                ownedByCaller = (it.appId == caller);
                break;
            }
        }
        if (!ownedByCaller &&
            !checkCallerShellPermission(ctx, "shell.launcher|shell.sysui|shell.settings", "openfalcon.dismissNotification")) {
            return JS_FALSE;
        }
    }
    return JS_NewBool(ctx, NotificationCenter::instance().dismiss(targetId));
}

JSValue js_openfalcon_clearNotifications(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.launcher|shell.sysui|shell.settings", "openfalcon.clearNotifications")) {
        return JS_FALSE;
    }
    bool incOngoing = false;
    if (argc >= 1) incOngoing = (JS_ToBool(ctx, argv[0]) > 0);
    NotificationCenter::instance().clearAll(incOngoing);
    return JS_TRUE;
}

JSValue js_openfalcon_markNotificationsRead(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (!checkCallerShellPermission(ctx, "shell.launcher|shell.sysui|shell.settings", "openfalcon.markNotificationsRead")) {
        return JS_FALSE;
    }
    NotificationCenter::instance().markAllRead();
    return JS_TRUE;
}

JSValue js_openfalcon_openControlShade(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewBool(ctx, g_hooks.openControlShade && g_hooks.openControlShade());
}

JSValue js_openfalcon_closeControlShade(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewBool(ctx, g_hooks.closeControlShade && g_hooks.closeControlShade());
}

JSValue js_openfalcon_goHome(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewBool(ctx, g_hooks.goHome && g_hooks.goHome());
}

JSValue js_openfalcon_openMultitasking(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewBool(ctx, g_hooks.openMultitasking && g_hooks.openMultitasking());
}

JSValue js_openfalcon_openSystemSettings(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string tab;
    bool forceBuiltin = false;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            tab = cs;
            JS_FreeCString(ctx, cs);
        }
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue fb = JS_GetPropertyStr(ctx, argv[1], "forceBuiltin");
        if (JS_IsBool(fb)) forceBuiltin = (JS_ToBool(ctx, fb) > 0);
        JS_FreeValue(ctx, fb);
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        tab = extractOptStrProp(ctx, argv[0], "tab", "");
        JSValue fb = JS_GetPropertyStr(ctx, argv[0], "forceBuiltin");
        if (JS_IsBool(fb)) forceBuiltin = (JS_ToBool(ctx, fb) > 0);
        JS_FreeValue(ctx, fb);
    }
    if (forceBuiltin && g_hooks.openBuiltinSystemSettings) {
        return JS_NewBool(ctx, g_hooks.openBuiltinSystemSettings(tab));
    }
    return JS_NewBool(ctx, g_hooks.openSystemSettings && g_hooks.openSystemSettings(tab));
}

JSValue js_openfalcon_openBuiltinSystemSettings(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string tab;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            tab = cs;
            JS_FreeCString(ctx, cs);
        }
    }
    return JS_NewBool(ctx, g_hooks.openBuiltinSystemSettings && g_hooks.openBuiltinSystemSettings(tab));
}

JSValue js_openfalcon_openStockSettings(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string page = "index";
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            page = cs;
            JS_FreeCString(ctx, cs);
        }
    }
    if (page.empty() || page == "main") page = "index";
    else if (page == "bluetooth") page = "bt";
    return JS_NewBool(ctx, g_hooks.openStockSettings && g_hooks.openStockSettings(page));
}

JSValue buildShellProviderJsObj(JSContext *ctx, const ShellProviderInfo &sp) {
    JSValue item = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, item, "appid", JS_NewString(ctx, sp.appid.c_str()));
    JS_SetPropertyStr(ctx, item, "appName", JS_NewString(ctx, sp.appName.c_str()));
    JS_SetPropertyStr(ctx, item, "version", JS_NewString(ctx, sp.version.c_str()));
    JS_SetPropertyStr(ctx, item, "icon", JS_NewString(ctx, sp.iconPath.c_str()));
    JS_SetPropertyStr(ctx, item, "role", JS_NewString(ctx, sp.role.c_str()));
    JS_SetPropertyStr(ctx, item, "runtime", JS_NewString(ctx, sp.runtime.c_str()));
    JS_SetPropertyStr(ctx, item, "isBuiltin", JS_NewBool(ctx, sp.isBuiltin));
    JSValue sysuiObj = JS_NewObject(ctx);
    if (sp.role == "sysui") {
        JS_SetPropertyStr(ctx, sysuiObj, "shade", JS_NewString(ctx, sp.shadePage.c_str()));
        JS_SetPropertyStr(ctx, sysuiObj, "tasks", JS_NewString(ctx, sp.tasksPage.c_str()));
        JS_SetPropertyStr(ctx, sysuiObj, "settings", JS_NewString(ctx, sp.settingsPage.c_str()));
    }
    JS_SetPropertyStr(ctx, item, "sysui", sysuiObj);
    return item;
}

JSValue buildShellConfigJsObj(JSContext *ctx) {
    const auto &prof = activeDeviceProfile();
    ShellConfigSnapshot sc;
    if (g_hooks.getShellConfig) {
        sc = g_hooks.getShellConfig();
    } else {
        const ShellPreferences prefs = loadShellPrefs(prof);
        sc.shellMode = prefs.shellMode;
        sc.stockShellAvailable = !prof.stockHomeAppId.empty();
        sc.activeHomeAppId = prof.defaultHomeAppId;
        sc.selectedHomeAppId = prefs.selectedHomeAppId;
        sc.selectedHomeAppName = prefs.selectedHomeAppId;
        sc.activeSysUiAppId = prof.topPanelAppId;
        sc.selectedSysUiAppId = prefs.selectedSysUiAppId;
        sc.selectedSysUiAppName = prefs.selectedSysUiAppId;
        sc.stockHomeAppId = prof.stockHomeAppId;
    }

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "shellMode", JS_NewString(ctx, sc.shellMode.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockShellAvailable", JS_NewBool(ctx, sc.stockShellAvailable));
    JS_SetPropertyStr(ctx, obj, "activeHomeAppId", JS_NewString(ctx, sc.activeHomeAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppId", JS_NewString(ctx, sc.selectedHomeAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedHomeAppName", JS_NewString(ctx, sc.selectedHomeAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "activeSysUiAppId", JS_NewString(ctx, sc.activeSysUiAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppId", JS_NewString(ctx, sc.selectedSysUiAppId.c_str()));
    JS_SetPropertyStr(ctx, obj, "selectedSysUiAppName", JS_NewString(ctx, sc.selectedSysUiAppName.c_str()));
    JS_SetPropertyStr(ctx, obj, "stockHomeAppId", JS_NewString(ctx, sc.stockHomeAppId.c_str()));

    JSValue lArr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < sc.launchers.size(); ++i) {
        JS_SetPropertyUint32(ctx, lArr, i, buildShellProviderJsObj(ctx, sc.launchers[i]));
    }
    JS_SetPropertyStr(ctx, obj, "launchers", lArr);

    JSValue sArr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < sc.sysuis.size(); ++i) {
        JS_SetPropertyUint32(ctx, sArr, i, buildShellProviderJsObj(ctx, sc.sysuis[i]));
    }
    JS_SetPropertyStr(ctx, obj, "sysuis", sArr);
    return obj;
}

JSValue js_openfalcon_getShellConfig(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return buildShellConfigJsObj(ctx);
}

JSValue js_openfalcon_listShellProviders(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string roleFilter;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            roleFilter = cs;
            JS_FreeCString(ctx, cs);
        }
        if (roleFilter == "desktop") roleFilter = "launcher";
    }
    const ShellConfigSnapshot sc = g_hooks.getShellConfig ? g_hooks.getShellConfig() : ShellConfigSnapshot{};
    JSValue arr = JS_NewArray(ctx);
    uint32_t idx = 0;
    if (roleFilter.empty() || roleFilter == "launcher") {
        for (const auto &sp : sc.launchers) {
            JS_SetPropertyUint32(ctx, arr, idx++, buildShellProviderJsObj(ctx, sp));
        }
    }
    if (roleFilter.empty() || roleFilter == "sysui") {
        for (const auto &sp : sc.sysuis) {
            JS_SetPropertyUint32(ctx, arr, idx++, buildShellProviderJsObj(ctx, sp));
        }
    }
    return arr;
}

JSValue js_openfalcon_getShellMode(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::string mode = g_hooks.getShellMode ? g_hooks.getShellMode() : loadShellModePref();
    return JS_NewString(ctx, mode.c_str());
}

JSValue js_openfalcon_setShellMode(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.launcher|shell.sysui", "openfalcon.setShellMode")) {
        return JS_FALSE;
    }
    std::string mode = "toggle";
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { mode = cs; JS_FreeCString(ctx, cs); }
    }
    if (mode == "custom") mode = "openfalcon";
    if (mode == "toggle") {
        const std::string cur = g_hooks.getShellMode ? g_hooks.getShellMode() : loadShellModePref();
        mode = (cur == "stock") ? "openfalcon" : "stock";
    }
    if (mode != "stock" && mode != "openfalcon") return JS_FALSE;
    bool ok = g_hooks.setShellMode ? g_hooks.setShellMode(mode) : saveShellModePref(mode);
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_switchDesktop(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.launcher|shell.sysui", "openfalcon.switchDesktop")) {
        return JS_FALSE;
    }
    if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
        JSValue arg = JS_NewString(ctx, "toggle");
        JSValue r = js_openfalcon_setShellMode(ctx, thisVal, 1, &arg);
        JS_FreeValue(ctx, arg);
        return r;
    }
    return js_openfalcon_setShellMode(ctx, thisVal, argc, argv);
}

JSValue js_openfalcon_selectHomeApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.selectHomeApp")) {
        return JS_FALSE;
    }
    const char *cs = JS_ToCString(ctx, argv[0]);
    std::string appId = cs ? cs : "";
    if (cs) JS_FreeCString(ctx, cs);
    if (appId.empty()) return JS_FALSE;
    bool activateNow = true;
    if (argc >= 2 && JS_IsBool(argv[1])) {
        activateNow = (JS_ToBool(ctx, argv[1]) > 0);
    } else if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue av = JS_GetPropertyStr(ctx, argv[1], "activateNow");
        if (JS_IsBool(av)) activateNow = (JS_ToBool(ctx, av) > 0);
        JS_FreeValue(ctx, av);
    }
    bool ok = g_hooks.selectHomeApp ? g_hooks.selectHomeApp(appId, activateNow) : false;
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_selectSysUiApp(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.selectSysUiApp")) {
        return JS_FALSE;
    }
    const char *cs = JS_ToCString(ctx, argv[0]);
    std::string appId = cs ? cs : "";
    if (cs) JS_FreeCString(ctx, cs);
    if (appId.empty()) return JS_FALSE;
    bool ok = g_hooks.selectSysUiApp ? g_hooks.selectSysUiApp(appId) : false;
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_listAppsWithVisibility(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSValue arr = JS_NewArray(ctx);
    if (!g_pkg) return arr;
    const auto &prof = activeDeviceProfile();
    const bool sidecarAvail = g_hooks.isStockSidecarAvailable
                                  ? g_hooks.isStockSidecarAvailable()
                                  : prof.quirks.useStockFalconSidecar;
    const auto list = g_pkg->listAppsWithVisibility(ctx);
    for (uint32_t i = 0; i < list.size(); ++i) {
        const auto &a = list[i];
        const auto ov = getAppRuntimePolicyOverride(a.appid);
        const auto effEng = resolveEffectiveEngine(
            a.appid, a.isSystemPreset, a.isOpenFalconExclusive, a.onlyArm32Hint, sidecarAvail);
        const auto effGuard = resolveEffectiveGuardrailMode(a.appid);
        JSValue item = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, item, "appid", JS_NewString(ctx, a.appid.c_str()));
        JS_SetPropertyStr(ctx, item, "appName", JS_NewString(ctx, a.appName.c_str()));
        JS_SetPropertyStr(ctx, item, "version", JS_NewString(ctx, a.version.c_str()));
        JS_SetPropertyStr(ctx, item, "icon", JS_NewString(ctx, a.iconPath.c_str()));
        JS_SetPropertyStr(ctx, item, "runtime", JS_NewString(ctx, a.runtime.c_str()));
        JS_SetPropertyStr(ctx, item, "isOpenFalconExclusive", JS_NewBool(ctx, a.isOpenFalconExclusive));
        JS_SetPropertyStr(ctx, item, "isSystemPreset", JS_NewBool(ctx, a.isSystemPreset));
        JS_SetPropertyStr(ctx, item, "canToggleOpenFalcon", JS_NewBool(ctx, a.canToggleOpenFalcon));
        JS_SetPropertyStr(ctx, item, "canToggleStock", JS_NewBool(ctx, a.canToggleStock));
        JS_SetPropertyStr(ctx, item, "lockedOnStock", JS_NewBool(ctx, a.lockedOnStock));
        JS_SetPropertyStr(ctx, item, "showOnOpenFalcon", JS_NewBool(ctx, a.showOnOpenFalcon));
        JS_SetPropertyStr(ctx, item, "showOnStock", JS_NewBool(ctx, a.showOnStock));
        JS_SetPropertyStr(ctx, item, "enginePolicy", JS_NewString(ctx, appEngineChoiceName(ov.engine)));
        JS_SetPropertyStr(ctx, item, "effectiveEngine", JS_NewString(ctx, appEngineChoiceName(effEng)));
        JS_SetPropertyStr(ctx, item, "guardrailPolicy", JS_NewString(ctx, appGuardrailChoiceName(ov.guardrail)));
        JS_SetPropertyStr(ctx, item, "effectiveGuardrail", JS_NewString(ctx, guardrailModeName(effGuard)));
        JS_SetPropertyStr(ctx, item, "stockSidecarAvailable", JS_NewBool(ctx, sidecarAvail));
        JS_SetPropertyUint32(ctx, arr, i, item);
    }
    return arr;
}

JSValue js_openfalcon_setAppVisibility(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!g_pkg || argc < 2 || !JS_IsObject(argv[1])) return JS_FALSE;
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.setAppVisibility")) {
        return JS_FALSE;
    }
    std::string appId;
    if (JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { appId = cs; JS_FreeCString(ctx, cs); }
    }
    if (appId.empty()) return JS_FALSE;
    bool hasOf = false, showOf = true;
    bool hasStock = false, showStock = true;
    JSValue ofv = JS_GetPropertyStr(ctx, argv[1], "showOnOpenFalcon");
    if (JS_IsBool(ofv)) { hasOf = true; showOf = (JS_ToBool(ctx, ofv) > 0); }
    JS_FreeValue(ctx, ofv);
    JSValue stv = JS_GetPropertyStr(ctx, argv[1], "showOnStock");
    if (JS_IsBool(stv)) { hasStock = true; showStock = (JS_ToBool(ctx, stv) > 0); }
    JS_FreeValue(ctx, stv);
    bool ok = g_pkg->setAppVisibility(ctx, appId, hasOf, showOf, hasStock, showStock);
    if (ok) {
        JSValue g = JS_GetGlobalObject(ctx);
        JSValue notifyFn = JS_GetPropertyStr(ctx, g, "__of_notify_pkg_registry_changed");
        if (JS_IsFunction(ctx, notifyFn)) {
            JSValue args[2] = { JS_NewString(ctx, appId.c_str()), JS_FALSE };
            JSValue ret = JS_Call(ctx, notifyFn, g, 2, args);
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, args[0]);
        }
        JS_FreeValue(ctx, notifyFn);
        JS_FreeValue(ctx, g);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_hideOpenFalconOnlyOnStock(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (!g_pkg) return JS_FALSE;
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.hideOpenFalconOnlyOnStock")) {
        return JS_FALSE;
    }
    bool ok = g_pkg->hideOpenFalconExclusiveOnStock(ctx);
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue notifyFn = JS_GetPropertyStr(ctx, g, "__of_notify_pkg_registry_changed");
    if (JS_IsFunction(ctx, notifyFn)) {
        JSValue args[2] = { JS_NewString(ctx, ""), JS_FALSE };
        JSValue ret = JS_Call(ctx, notifyFn, g, 2, args);
        JS_FreeValue(ctx, ret);
        JS_FreeValue(ctx, args[0]);
    }
    JS_FreeValue(ctx, notifyFn);
    JS_FreeValue(ctx, g);
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_hasNativeModule(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *cs = JS_ToCString(ctx, argv[0]);
    if (!cs) return JS_FALSE;
    std::string mod(cs);
    JS_FreeCString(ctx, cs);
    if (mod == "openfalcon" || mod == "@openfalcon/runtime" || mod == "pm" || mod == "fs" ||
        mod == "storage" || mod == "kv" || mod == "system_kv" || mod == "http" || mod == "fetch" ||
        mod == "crypto" || mod == "zip" || mod == "sqlite3" || mod == "service") {
        return JS_TRUE;
    }
#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
    if (mod == "wifi" || mod == "volume" || mod == "sound" || mod == "batteryInfo" ||
        mod == "systemInfo" || mod == "global" || mod == "ai" || mod == "brightness") {
        return JS_TRUE;
    }
#endif
    return JS_FALSE;
}

JSValue buildGuardrailPolicyJsObj(JSContext *ctx) {
    const auto &prof = activeDeviceProfile();
    const bool sidecarAvail = g_hooks.isStockSidecarAvailable
                                  ? g_hooks.isStockSidecarAvailable()
                                  : prof.quirks.useStockFalconSidecar;
    const RuntimeGuardrailPolicy pol = getRuntimeGuardrailPolicy();
    const GuardrailStats st = getGuardrailStats();
    const auto events = getRecentGuardrailEvents(16);

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "globalMode", JS_NewString(ctx, guardrailModeName(pol.globalMode)));
    JS_SetPropertyStr(ctx, obj, "thirdPartyPreferEngine",
                      JS_NewString(ctx, appEngineChoiceName(pol.thirdPartyPreferEngine)));
    JS_SetPropertyStr(ctx, obj, "stockSidecarAvailable", JS_NewBool(ctx, sidecarAvail));
    JS_SetPropertyStr(ctx, obj, "protectInputGrab",
                      JS_NewBool(ctx, (pol.categoryFlags & kGuardProtectInputGrab) != 0));
    JS_SetPropertyStr(ctx, obj, "protectSystemFs",
                      JS_NewBool(ctx, (pol.categoryFlags & kGuardProtectSystemFs) != 0));
    JS_SetPropertyStr(ctx, obj, "protectCoreDaemons",
                      JS_NewBool(ctx, (pol.categoryFlags & kGuardProtectCoreDaemons) != 0));
    JS_SetPropertyStr(ctx, obj, "protectDisplayHijack",
                      JS_NewBool(ctx, (pol.categoryFlags & kGuardProtectDisplayHijack) != 0));

    JSValue stObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, stObj, "blockedCount", JS_NewInt64(ctx, static_cast<int64_t>(st.blockedCount)));
    JS_SetPropertyStr(ctx, stObj, "sanitizedCount", JS_NewInt64(ctx, static_cast<int64_t>(st.sanitizedCount)));
    JS_SetPropertyStr(ctx, stObj, "warnedCount", JS_NewInt64(ctx, static_cast<int64_t>(st.warnedCount)));
    JS_SetPropertyStr(ctx, stObj, "reapedGrabCount", JS_NewInt64(ctx, static_cast<int64_t>(st.reapedGrabCount)));
    JS_SetPropertyStr(ctx, obj, "stats", stObj);

    JSValue evArr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < events.size(); ++i) {
        const auto &e = events[i];
        JSValue eo = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, eo, "seq", JS_NewInt64(ctx, static_cast<int64_t>(e.seq)));
        JS_SetPropertyStr(ctx, eo, "timestampMs", JS_NewInt64(ctx, e.timestampMs));
        JS_SetPropertyStr(ctx, eo, "appId", JS_NewString(ctx, e.appId.c_str()));
        JS_SetPropertyStr(ctx, eo, "engine", JS_NewString(ctx, e.engine.c_str()));
        JS_SetPropertyStr(ctx, eo, "action", JS_NewString(ctx, e.action.c_str()));
        JS_SetPropertyStr(ctx, eo, "category", JS_NewString(ctx, e.category.c_str()));
        JS_SetPropertyStr(ctx, eo, "api", JS_NewString(ctx, e.api.c_str()));
        JS_SetPropertyStr(ctx, eo, "target", JS_NewString(ctx, e.target.c_str()));
        JS_SetPropertyStr(ctx, eo, "detail", JS_NewString(ctx, e.detail.c_str()));
        JS_SetPropertyUint32(ctx, evArr, i, eo);
    }
    JS_SetPropertyStr(ctx, obj, "recentEvents", evArr);
    return obj;
}

JSValue buildAppRuntimePolicyJsObj(JSContext *ctx, const std::string &appId) {
    const auto &prof = activeDeviceProfile();
    const bool sidecarAvail = g_hooks.isStockSidecarAvailable
                                  ? g_hooks.isStockSidecarAvailable()
                                  : prof.quirks.useStockFalconSidecar;
    bool isOfExcl = (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "8080261207849201");
    bool isPreset = false;
    bool onlyArm32Hint = false;
    if (g_pkg && !appId.empty()) {
        MiniAppInfo info;
        if (g_pkg->findApp(ctx, appId, info)) {
            isPreset = info.isSystemPreset || info.isSystem;
            if (isOpenFalconExclusiveManifest(info.appid, info.pkgDir)) {
                isOfExcl = true;
            }
            onlyArm32Hint =
                !info.pkgDir.empty() &&
                ((::access((info.pkgDir + "/libs/armeabi-v7a").c_str(), F_OK) == 0 ||
                  ::access((info.pkgDir + "/libs/armeabi").c_str(), F_OK) == 0) &&
                 ::access((info.pkgDir + "/libs/arm64-v8a").c_str(), F_OK) != 0);
        }
    }
    const auto ov = getAppRuntimePolicyOverride(appId);
    const auto effEng = resolveEffectiveEngine(appId, isPreset, isOfExcl, onlyArm32Hint, sidecarAvail);
    const auto effGuard = resolveEffectiveGuardrailMode(appId);

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "appId", JS_NewString(ctx, appId.c_str()));
    JS_SetPropertyStr(ctx, obj, "engine", JS_NewString(ctx, appEngineChoiceName(ov.engine)));
    JS_SetPropertyStr(ctx, obj, "guardrail", JS_NewString(ctx, appGuardrailChoiceName(ov.guardrail)));
    JS_SetPropertyStr(ctx, obj, "effectiveEngine", JS_NewString(ctx, appEngineChoiceName(effEng)));
    JS_SetPropertyStr(ctx, obj, "effectiveGuardrail", JS_NewString(ctx, guardrailModeName(effGuard)));
    JS_SetPropertyStr(ctx, obj, "isOpenFalconExclusive", JS_NewBool(ctx, isOfExcl));
    JS_SetPropertyStr(ctx, obj, "isSystemPreset", JS_NewBool(ctx, isPreset));
    JS_SetPropertyStr(ctx, obj, "stockSidecarAvailable", JS_NewBool(ctx, sidecarAvail));
    return obj;
}

JSValue js_openfalcon_getGuardrailPolicy(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return buildGuardrailPolicyJsObj(ctx);
}

JSValue js_openfalcon_setGuardrailPolicy(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.setGuardrailPolicy")) {
        return JS_FALSE;
    }
    if (argc >= 1 && JS_IsObject(argv[0])) {
        RuntimeGuardrailPolicy cur = getRuntimeGuardrailPolicy();
        bool hasMode = false;
        GuardrailMode nextMode = cur.globalMode;
        std::string modeStr = extractOptStrProp(ctx, argv[0], "globalMode", "");
        if (modeStr.empty()) modeStr = extractOptStrProp(ctx, argv[0], "mode", "");
        if (!modeStr.empty()) {
            nextMode = parseGuardrailModeStr(modeStr);
            hasMode = true;
        }

        bool hasPref = false;
        AppEngineChoice nextPref = cur.thirdPartyPreferEngine;
        std::string prefStr = extractOptStrProp(ctx, argv[0], "thirdPartyPreferEngine", "");
        if (!prefStr.empty()) {
            nextPref = parseAppEngineChoiceStr(prefStr, AppEngineChoice::StockSidecar);
            hasPref = true;
        }

        uint32_t nextFlags = cur.categoryFlags;
        auto readFlag = [&](const char *k, uint32_t bit) {
            JSValue v = JS_GetPropertyStr(ctx, argv[0], k);
            if (JS_IsBool(v)) {
                if (JS_ToBool(ctx, v) > 0) nextFlags |= bit;
                else nextFlags &= ~bit;
            }
            JS_FreeValue(ctx, v);
        };
        readFlag("protectInputGrab", kGuardProtectInputGrab);
        readFlag("protectSystemFs", kGuardProtectSystemFs);
        readFlag("protectCoreDaemons", kGuardProtectCoreDaemons);
        readFlag("protectDisplayHijack", kGuardProtectDisplayHijack);
        bool hasFlags = (nextFlags != cur.categoryFlags);

        if (hasMode || hasPref || hasFlags) {
            (void)updateGlobalGuardrailPolicy(
                hasMode ? &nextMode : nullptr,
                hasFlags ? &nextFlags : nullptr,
                hasPref ? &nextPref : nullptr);
            if (g_hooks.onAppRuntimePolicyChanged) {
                g_hooks.onAppRuntimePolicyChanged("");
            }
        }
    }
    return buildGuardrailPolicyJsObj(ctx);
}

JSValue js_openfalcon_getAppRuntimePolicy(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string appId;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { appId = cs; JS_FreeCString(ctx, cs); }
    }
    return buildAppRuntimePolicyJsObj(ctx, appId);
}

JSValue js_openfalcon_setAppRuntimePolicy(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsString(argv[0]) || !JS_IsObject(argv[1])) {
        return JS_FALSE;
    }
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.setAppRuntimePolicy")) {
        return JS_FALSE;
    }
    const char *cs = JS_ToCString(ctx, argv[0]);
    std::string appId(cs ? cs : "");
    if (cs) JS_FreeCString(ctx, cs);
    if (appId.empty()) return JS_FALSE;

    bool hasEng = false;
    AppEngineChoice eng = AppEngineChoice::Auto;
    std::string engStr = extractOptStrProp(ctx, argv[1], "engine", "");
    if (!engStr.empty()) {
        eng = parseAppEngineChoiceStr(engStr, AppEngineChoice::Auto);
        hasEng = true;
    }

    bool hasGuard = false;
    AppGuardrailChoice grd = AppGuardrailChoice::Inherit;
    std::string grdStr = extractOptStrProp(ctx, argv[1], "guardrail", "");
    if (!grdStr.empty()) {
        grd = parseAppGuardrailChoiceStr(grdStr, AppGuardrailChoice::Inherit);
        hasGuard = true;
    }

    if (hasEng || hasGuard) {
        (void)setAppRuntimePolicyOverride(appId, hasEng ? &eng : nullptr, hasGuard ? &grd : nullptr);
        if (g_hooks.onAppRuntimePolicyChanged) {
            g_hooks.onAppRuntimePolicyChanged(appId);
        }
    }
    return buildAppRuntimePolicyJsObj(ctx, appId);
}

JSValue js_openfalcon_reapInputGrabs(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.reapInputGrabs")) {
        return JS_FALSE;
    }
    int reaped = reapStrayInputGrabs("manual_ui");
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "reaped", JS_NewInt32(ctx, reaped));
    return obj;
}

JSValue js_openfalcon_clearGuardrailEvents(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.clearGuardrailEvents")) {
        return JS_FALSE;
    }
    clearGuardrailEvents();
    return JS_TRUE;
}

JSValue js_openfalcon_switchToStockRuntime(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (!checkCallerShellPermission(ctx, "shell.settings", "openfalcon.switchToStockRuntime")) {
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "ok", JS_FALSE);
        return obj;
    }
    const char *sockEnv = std::getenv("OPENFALCON_AGENT_SOCKET");
    const char *sockPath = (sockEnv && sockEnv[0]) ? sockEnv : "/tmp/of-agent.sock";
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    bool sent = false;
    if (fd >= 0) {
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockPath);
        if (::connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0) {
            const char *cmd = "{\"cmd\":\"restore_stock\"}\n";
            if (::write(fd, cmd, std::strlen(cmd)) > 0) {
                sent = true;
            }
        }
        ::close(fd);
    }
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, sent));
    return obj;
}

// ---------- Clipboard / WakeLock / IME / Memory / Broadcast / Dev Inspector ----------

static std::mutex g_clipboardMutex;
static std::string g_clipboardText;
static constexpr const char *kClipboardMirrorPath = "/tmp/openfalcon_clipboard.txt";
static constexpr size_t kClipboardMaxBytes = 65536;

static std::string readClipboardLocked() {
    std::ifstream ifs(kClipboardMirrorPath, std::ios::binary);
    if (ifs) {
        std::string buf(kClipboardMaxBytes, '\0');
        ifs.read(&buf[0], static_cast<std::streamsize>(kClipboardMaxBytes));
        buf.resize(static_cast<size_t>(ifs.gcount()));
        g_clipboardText = buf;
    }
    return g_clipboardText;
}

static bool writeClipboardLocked(const std::string &text) {
    g_clipboardText = text.size() > kClipboardMaxBytes ? text.substr(0, kClipboardMaxBytes) : text;
    std::ofstream ofs(kClipboardMirrorPath, std::ios::binary | std::ios::trunc);
    if (ofs) {
        ofs.write(g_clipboardText.data(), static_cast<std::streamsize>(g_clipboardText.size()));
    }
    return true;
}

JSValue js_openfalcon_getClipboardText(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::lock_guard<std::mutex> lk(g_clipboardMutex);
    const std::string txt = readClipboardLocked();
    return JS_NewStringLen(ctx, txt.data(), txt.size());
}

JSValue js_openfalcon_setClipboardText(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *cs = JS_ToCString(ctx, argv[0]);
    if (!cs) return JS_FALSE;
    std::string text(cs);
    JS_FreeCString(ctx, cs);
    std::lock_guard<std::mutex> lk(g_clipboardMutex);
    return JS_NewBool(ctx, writeClipboardLocked(text));
}

JSValue js_openfalcon_clearClipboard(JSContext *, JSValueConst, int, JSValueConst *) {
    std::lock_guard<std::mutex> lk(g_clipboardMutex);
    g_clipboardText.clear();
    std::remove(kClipboardMirrorPath);
    return JS_TRUE;
}

JSValue js_openfalcon_setKeepScreenOn(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!g_hooks.setKeepScreenOn) return JS_FALSE;
    const bool keepOn = (argc > 0) ? (JS_ToBool(ctx, argv[0]) > 0) : true;
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    return JS_NewBool(ctx, g_hooks.setKeepScreenOn(caller, keepOn));
}

JSValue js_openfalcon_isKeepScreenOn(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (!g_hooks.isKeepScreenOn) return JS_FALSE;
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    return JS_NewBool(ctx, g_hooks.isKeepScreenOn(caller));
}

JSValue js_openfalcon_setImmersiveMode(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    if (!dom) return JS_FALSE;
    bool on = (argc > 0) ? (JS_ToBool(ctx, argv[0]) > 0) : true;
    dom->setImmersiveMode(on);
    return JS_TRUE;
}

JSValue js_openfalcon_isImmersiveMode(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    DomBridge *dom = DomBridge::fromContext(ctx);
    return JS_NewBool(ctx, dom && dom->isImmersiveMode());
}

JSValue js_openfalcon_sfxLoad(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewInt32(ctx, -1);
    std::string raw = extractFsPathArg(ctx, argv[0]);
    std::string resolved = resolveAppLocalPath(ctx, raw);
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    int id = SfxMixer::instance().load(caller, resolved);
    return JS_NewInt32(ctx, id);
}

JSValue js_openfalcon_sfxUnload(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    int32_t sfxId = -1;
    JS_ToInt32(ctx, &sfxId, argv[0]);
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    return JS_NewBool(ctx, SfxMixer::instance().unload(caller, sfxId));
}

JSValue js_openfalcon_sfxPlay(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NewInt32(ctx, -1);
    int32_t sfxId = -1;
    JS_ToInt32(ctx, &sfxId, argv[0]);
    double volume = 1.0, rate = 1.0, pan = 0.0;
    bool loop = false;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v;
        v = JS_GetPropertyStr(ctx, argv[1], "volume");
        if (JS_IsNumber(v)) JS_ToFloat64(ctx, &volume, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "rate");
        if (JS_IsNumber(v)) JS_ToFloat64(ctx, &rate, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "pan");
        if (JS_IsNumber(v)) JS_ToFloat64(ctx, &pan, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "loop");
        loop = (JS_ToBool(ctx, v) > 0);
        JS_FreeValue(ctx, v);
    } else {
        if (argc >= 2 && JS_IsNumber(argv[1])) JS_ToFloat64(ctx, &volume, argv[1]);
        if (argc >= 3 && JS_IsNumber(argv[2])) JS_ToFloat64(ctx, &rate, argv[2]);
        if (argc >= 4 && JS_IsNumber(argv[3])) JS_ToFloat64(ctx, &pan, argv[3]);
        if (argc >= 5) loop = (JS_ToBool(ctx, argv[4]) > 0);
    }
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    return JS_NewInt32(ctx, SfxMixer::instance().play(caller, sfxId, volume, rate, pan, loop));
}

JSValue js_openfalcon_sfxStop(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int32_t voiceId = -1;
    if (argc >= 1 && JS_IsNumber(argv[0])) JS_ToInt32(ctx, &voiceId, argv[0]);
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    return JS_NewBool(ctx, SfxMixer::instance().stop(caller, voiceId));
}

JSValue js_openfalcon_sfxTone(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    double freqHz = 440.0;
    int32_t durMs = 120;
    std::string waveType = "square";
    double volume = 0.35;
    double slideToHz = 0.0;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[0], "freqHz");
        if (JS_IsNumber(v)) JS_ToFloat64(ctx, &freqHz, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[0], "durationMs");
        if (JS_IsNumber(v)) JS_ToInt32(ctx, &durMs, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[0], "volume");
        if (JS_IsNumber(v)) JS_ToFloat64(ctx, &volume, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[0], "slideToHz");
        if (JS_IsNumber(v)) JS_ToFloat64(ctx, &slideToHz, v);
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[0], "wave");
        if (JS_IsString(v)) {
            const char *ws = JS_ToCString(ctx, v);
            if (ws) { waveType = ws; JS_FreeCString(ctx, ws); }
        }
        JS_FreeValue(ctx, v);
    } else {
        if (argc >= 1 && JS_IsNumber(argv[0])) JS_ToFloat64(ctx, &freqHz, argv[0]);
        if (argc >= 2 && JS_IsNumber(argv[1])) JS_ToInt32(ctx, &durMs, argv[1]);
        if (argc >= 3 && JS_IsString(argv[2])) {
            const char *ws = JS_ToCString(ctx, argv[2]);
            if (ws) { waveType = ws; JS_FreeCString(ctx, ws); }
        }
        if (argc >= 4 && JS_IsNumber(argv[3])) JS_ToFloat64(ctx, &volume, argv[3]);
        if (argc >= 5 && JS_IsNumber(argv[4])) JS_ToFloat64(ctx, &slideToHz, argv[4]);
    }
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    return JS_NewInt32(ctx, SfxMixer::instance().playTone(caller, freqHz, durMs, waveType, volume, slideToHz));
}

static int parseImeInitialPage(JSContext *ctx, JSValueConst opts) {
    int initialPage = 0;
    JSValue caps = JS_GetPropertyStr(ctx, opts, "capsLockSwitchOn");
    if (JS_ToBool(ctx, caps) > 0) initialPage = 1;
    JS_FreeValue(ctx, caps);

    JSValue itv = JS_GetPropertyStr(ctx, opts, "inputType");
    if (JS_IsString(itv)) {
        const char *s = JS_ToCString(ctx, itv);
        if (s) {
            if (std::strcmp(s, "number") == 0 || std::strcmp(s, "digit") == 0 ||
                std::strcmp(s, "phone") == 0 || std::strcmp(s, "tel") == 0) {
                initialPage = 2;
            } else if (std::strcmp(s, "password") == 0 || std::strcmp(s, "ascii") == 0 ||
                       std::strcmp(s, "email") == 0 || std::strcmp(s, "url") == 0) {
                initialPage = 3;
            }
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, itv);

    JSValue kmv = JS_GetPropertyStr(ctx, opts, "keyboardMode");
    if (JS_IsString(kmv)) {
        const char *s = JS_ToCString(ctx, kmv);
        if (s) {
            if (std::strcmp(s, "pinyin9") == 0) initialPage = 4;
            else if (std::strcmp(s, "pinyin26") == 0) initialPage = 5;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, kmv);
    return initialPage;
}

JSValue js_openfalcon_openIme(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *domCheck = DomBridge::fromContext(ctx);
    if (!g_win || !domCheck || !domCheck->isForeground()) {
        return makeRejectedPromise(ctx, "openIme: foreground window unavailable");
    }
    const uint64_t ctxGen = domCheck->contextGeneration();

    std::string initText;
    std::string placeholder = "输入文字...";
    int32_t maxLen = -1;
    int initialPage = 0;
    if (argc > 0 && JS_IsObject(argv[0])) {
        initText = extractOptStrProp(ctx, argv[0], "text", "");
        placeholder = extractOptStrProp(ctx, argv[0], "placeholder", placeholder.c_str());
        JSValue mv = JS_GetPropertyStr(ctx, argv[0], "maxLength");
        if (!JS_IsNumber(mv)) {
            JS_FreeValue(ctx, mv);
            mv = JS_GetPropertyStr(ctx, argv[0], "maxlength");
        }
        if (JS_IsNumber(mv)) JS_ToInt32(ctx, &maxLen, mv);
        JS_FreeValue(ctx, mv);
        initialPage = parseImeInitialPage(ctx, argv[0]);
    }

    char uuidBuf[40];
    snprintf(uuidBuf, sizeof(uuidBuf), "pime0000-0000-4000-8000-%012llx",
             static_cast<unsigned long long>(g_imeSeq++));
    std::string uuid(uuidBuf);

    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }

    JSValue gObj = JS_GetGlobalObject(ctx);
    JSValue cbMap = JS_GetPropertyStr(ctx, gObj, "__of_ime_promise_cb");
    if (!JS_IsObject(cbMap)) {
        JS_FreeValue(ctx, cbMap);
        cbMap = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, gObj, "__of_ime_promise_cb", JS_DupValue(ctx, cbMap));
    }
    JS_SetPropertyStr(ctx, cbMap, uuid.c_str(), resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    JS_FreeValue(ctx, cbMap);
    JS_FreeValue(ctx, gObj);

    g_win->openIme(
        uuid, initText, placeholder, maxLen,
        [ctx, ctxGen](const std::string &id, const std::string &finalText, bool confirmed) {
            DomBridge *dom = DomBridge::fromContext(ctx);
            if (!dom || dom->contextGeneration() != ctxGen) return;
            JSValue global = JS_GetGlobalObject(ctx);
            JSValue cbMapLocal = JS_GetPropertyStr(ctx, global, "__of_ime_promise_cb");
            if (JS_IsObject(cbMapLocal)) {
                JSValue resolveFn = JS_GetPropertyStr(ctx, cbMapLocal, id.c_str());
                if (JS_IsFunction(ctx, resolveFn)) {
                    JSValue res = JS_NewObject(ctx);
                    JS_SetPropertyStr(ctx, res, "confirmed", JS_NewBool(ctx, confirmed));
                    JS_SetPropertyStr(ctx, res, "text",
                                      JS_NewStringLen(ctx, finalText.data(), finalText.size()));
                    JSValue callRet = JS_Call(ctx, resolveFn, JS_UNDEFINED, 1, &res);
                    if (JS_IsException(callRet)) {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                    } else {
                        JS_FreeValue(ctx, callRet);
                    }
                    JS_FreeValue(ctx, res);
                }
                JS_FreeValue(ctx, resolveFn);
                JSAtom idAtom = JS_NewAtom(ctx, id.c_str());
                JS_DeleteProperty(ctx, cbMapLocal, idAtom, 0);
                JS_FreeAtom(ctx, idAtom);
            }
            JS_FreeValue(ctx, cbMapLocal);
            JS_FreeValue(ctx, global);
        },
        initialPage, nullptr);
    return promise;
}

JSValue js_openfalcon_getMemoryInfo(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSMemoryUsage mu{};
    JS_ComputeMemoryUsage(JS_GetRuntime(ctx), &mu);

    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) pageSize = 4096;
    uint64_t vmBytes = 0;
    uint64_t rssBytes = 0;
    {
        std::ifstream statm("/proc/self/statm");
        uint64_t totalPages = 0, rssPages = 0;
        if (statm >> totalPages >> rssPages) {
            vmBytes = totalPages * static_cast<uint64_t>(pageSize);
            rssBytes = rssPages * static_cast<uint64_t>(pageSize);
        }
    }

    uint64_t sysTotalBytes = 0;
    uint64_t sysAvailBytes = 0;
    {
        std::ifstream meminfo("/proc/meminfo");
        std::string line;
        uint64_t memFreeBytes = 0;
        while (std::getline(meminfo, line)) {
            unsigned long long kb = 0;
            if (std::sscanf(line.c_str(), "MemTotal: %llu kB", &kb) == 1) {
                sysTotalBytes = static_cast<uint64_t>(kb) * 1024ULL;
            } else if (std::sscanf(line.c_str(), "MemAvailable: %llu kB", &kb) == 1) {
                sysAvailBytes = static_cast<uint64_t>(kb) * 1024ULL;
            } else if (std::sscanf(line.c_str(), "MemFree: %llu kB", &kb) == 1) {
                memFreeBytes = static_cast<uint64_t>(kb) * 1024ULL;
            }
        }
        if (sysAvailBytes == 0) sysAvailBytes = memFreeBytes;
    }

    const auto &prof = activeDeviceProfile();
    int64_t heapLimit = mu.malloc_limit > 0 ? mu.malloc_limit : static_cast<int64_t>(prof.memory.jsHeapLimitBytes);
    int32_t deviceRamMb = static_cast<int32_t>(sysTotalBytes / (1024ULL * 1024ULL));

    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "jsHeapUsedBytes", JS_NewInt64(ctx, mu.memory_used_size));
    JS_SetPropertyStr(ctx, obj, "jsHeapLimitBytes", JS_NewInt64(ctx, heapLimit));
    JS_SetPropertyStr(ctx, obj, "jsMallocSizeBytes", JS_NewInt64(ctx, mu.malloc_size));
    JS_SetPropertyStr(ctx, obj, "jsObjectCount", JS_NewInt64(ctx, mu.obj_count));
    JS_SetPropertyStr(ctx, obj, "jsMemoryUsedCount", JS_NewInt64(ctx, mu.memory_used_count));
    JS_SetPropertyStr(ctx, obj, "processRssBytes", JS_NewFloat64(ctx, static_cast<double>(rssBytes)));
    JS_SetPropertyStr(ctx, obj, "processVmBytes", JS_NewFloat64(ctx, static_cast<double>(vmBytes)));
    JS_SetPropertyStr(ctx, obj, "systemTotalBytes", JS_NewFloat64(ctx, static_cast<double>(sysTotalBytes)));
    JS_SetPropertyStr(ctx, obj, "systemAvailableBytes", JS_NewFloat64(ctx, static_cast<double>(sysAvailBytes)));
    JS_SetPropertyStr(ctx, obj, "deviceRamMb", JS_NewInt32(ctx, deviceRamMb));
    return obj;
}

JSValue js_openfalcon_emitBroadcast(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *actCs = JS_ToCString(ctx, argv[0]);
    if (!actCs) return JS_FALSE;
    std::string action(actCs);
    JS_FreeCString(ctx, actCs);
    if (action.empty()) return JS_FALSE;

    std::string payloadJson = "null";
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        JSValue jsonVal = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsString(jsonVal)) {
            const char *js = JS_ToCString(ctx, jsonVal);
            if (js) {
                payloadJson = js;
                JS_FreeCString(ctx, js);
            }
        } else if (JS_IsException(jsonVal)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, jsonVal);
    }

    if (!g_hooks.emitBroadcast) return JS_FALSE;
    std::string caller = JQuick::getAppid(ctx);
    if (caller.empty()) caller = "app";
    g_hooks.emitBroadcast(caller, action, payloadJson);
    return JS_TRUE;
}

JSValue js_openfalcon_onBroadcast(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    static int32_t sNextBroadcastTok = 1;
    std::string action = "*";
    JSValueConst fn = JS_UNDEFINED;
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        fn = argv[0];
    } else if (argc >= 2 && JS_IsString(argv[0]) && JS_IsFunction(ctx, argv[1])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            action = cs;
            JS_FreeCString(ctx, cs);
        }
        if (action.empty()) action = "*";
        fn = argv[1];
    } else {
        return JS_NewInt32(ctx, 0);
    }

    int32_t tok = sNextBroadcastTok++;
    if (sNextBroadcastTok <= 0) sNextBroadcastTok = 1;
    JSValue wrapped = JS_DupValue(ctx, fn);
    JS_SetPropertyStr(ctx, wrapped, "__of_btok", JS_NewInt32(ctx, tok));

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_broadcast_evmap");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_broadcast_evmap", JS_DupValue(ctx, map));
    }
    JSValue arr = JS_GetPropertyStr(ctx, map, action.c_str());
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, map, action.c_str(), JS_DupValue(ctx, arr));
    }
    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToUint32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, len, wrapped);

    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    return JS_NewInt32(ctx, tok);
}

JSValue js_openfalcon_offBroadcast(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_broadcast_evmap");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        JS_FreeValue(ctx, global);
        return JS_UNDEFINED;
    }

    const bool byTok = (argc == 1 && JS_IsNumber(argv[0]));
    int32_t targetTok = 0;
    if (byTok) JS_ToInt32(ctx, &targetTok, argv[0]);

    const bool fnOnly = (argc == 1 && JS_IsFunction(ctx, argv[0]));
    std::string targetAction;
    JSValueConst targetFn = fnOnly ? argv[0] : JS_UNDEFINED;
    bool clearActionAll = false;
    if (!byTok && !fnOnly && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            targetAction = cs;
            JS_FreeCString(ctx, cs);
        }
        if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
            targetFn = argv[1];
        } else {
            clearActionAll = true;
        }
    }

    auto filterArray = [&](const char *key) {
        JSValue arr = JS_GetPropertyStr(ctx, map, key);
        if (JS_IsArray(ctx, arr)) {
            if (clearActionAll) {
                JSAtom a = JS_NewAtom(ctx, key);
                JS_DeleteProperty(ctx, map, a, 0);
                JS_FreeAtom(ctx, a);
            } else {
                JSValue nextArr = JS_NewArray(ctx);
                uint32_t len = 0, outIdx = 0;
                JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                JS_ToUint32(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                    bool match = false;
                    if (byTok) {
                        JSValue tv = JS_GetPropertyStr(ctx, fn, "__of_btok");
                        int32_t ft = 0;
                        match = (JS_IsNumber(tv) && JS_ToInt32(ctx, &ft, tv) == 0 && ft == targetTok);
                        JS_FreeValue(ctx, tv);
                    } else if (JS_IsFunction(ctx, targetFn)) {
                        match = (JS_VALUE_GET_PTR(fn) == JS_VALUE_GET_PTR(targetFn));
                    }
                    if (!match) {
                        JS_SetPropertyUint32(ctx, nextArr, outIdx++, fn);
                    } else {
                        JS_FreeValue(ctx, fn);
                    }
                }
                JS_SetPropertyStr(ctx, map, key, nextArr);
            }
        }
        JS_FreeValue(ctx, arr);
    };

    if (!targetAction.empty()) {
        filterArray(targetAction.c_str());
    } else {
        JSPropertyEnum *tab = nullptr;
        uint32_t tabLen = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &tabLen, map, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0 && tab) {
            for (uint32_t i = 0; i < tabLen; ++i) {
                const char *k = JS_AtomToCString(ctx, tab[i].atom);
                if (k) {
                    filterArray(k);
                    JS_FreeCString(ctx, k);
                }
                JS_FreeAtom(ctx, tab[i].atom);
            }
            js_free(ctx, tab);
        }
    }

    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    return JS_UNDEFINED;
}

JSValue js_openfalcon_installPackage(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue res = JS_NewObject(ctx);
    if (!checkCallerShellPermission(ctx, "pm.install|dev.inspector|shell.launcher|shell.settings",
                                    "openfalcon.installPackage")) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "appId", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "permission denied: requires pm.install"));
        return res;
    }
    if (!g_pkg || argc < 1) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "appId", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "missing .amr path"));
        return res;
    }
    const std::string rawPath = extractFsPathArg(ctx, argv[0]);
    const std::string resolved = resolveFsPath(ctx, rawPath, false);
    if (resolved.empty()) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "appId", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "cannot resolve .amr path"));
        return res;
    }
    std::string outAppId, outErr;
    const bool ok = g_pkg->installAmr(ctx, resolved, outAppId, outErr);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, res, "appId", JS_NewString(ctx, outAppId.c_str()));
    JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, outErr.c_str()));
    return res;
}

static JSValue parseInspectorJsonOrFallback(JSContext *ctx, const std::string &json, JSValue fallback) {
    if (json.empty()) return fallback;
    JSValue parsed = JS_ParseJSON(ctx, json.data(), json.size(), "<inspector>");
    if (JS_IsException(parsed)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return fallback;
    }
    JS_FreeValue(ctx, fallback);
    return parsed;
}

JSValue js_openfalcon_getAppLogs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "dev.inspector", "openfalcon.getAppLogs")) {
        return JS_NULL;
    }
    size_t tail = 100;
    bool clear = false;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        int32_t tv = 100;
        JSValue jv = JS_GetPropertyStr(ctx, argv[0], "tail");
        if (JS_IsNumber(jv) && JS_ToInt32(ctx, &tv, jv) == 0 && tv > 0) {
            tail = static_cast<size_t>(std::min<int32_t>(tv, 2000));
        }
        JS_FreeValue(ctx, jv);
        JSValue cv = JS_GetPropertyStr(ctx, argv[0], "clear");
        if (JS_IsBool(cv)) clear = (JS_ToBool(ctx, cv) > 0);
        JS_FreeValue(ctx, cv);
    } else if (argc >= 1 && JS_IsNumber(argv[0])) {
        int32_t tv = 100;
        if (JS_ToInt32(ctx, &tv, argv[0]) == 0 && tv > 0) {
            tail = static_cast<size_t>(std::min<int32_t>(tv, 2000));
        }
        if (argc >= 2 && JS_IsBool(argv[1])) clear = (JS_ToBool(ctx, argv[1]) > 0);
    }
    const std::string json = openfalcon::exportJsLogRingJson(tail, clear);
    JSValue fallback = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, fallback, "verbose", JS_NewBool(ctx, openfalcon::isVerboseJsLogEnabled()));
    JS_SetPropertyStr(ctx, fallback, "entries", JS_NewArray(ctx));
    return parseInspectorJsonOrFallback(ctx, json, fallback);
}

JSValue js_openfalcon_setVerboseLogs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "dev.inspector", "openfalcon.setVerboseLogs")) {
        return JS_FALSE;
    }
    const bool enabled = (argc > 0) ? (JS_ToBool(ctx, argv[0]) > 0) : true;
    openfalcon::setVerboseJsLogEnabled(enabled);
    if (g_hooks.setVerboseJsLogs) g_hooks.setVerboseJsLogs(enabled);
    return JS_NewBool(ctx, openfalcon::isVerboseJsLogEnabled());
}

JSValue js_openfalcon_getAppErrors(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "dev.inspector", "openfalcon.getAppErrors")) {
        return JS_NULL;
    }
    size_t tail = 32;
    bool clear = false;
    if (argc >= 1 && JS_IsObject(argv[0])) {
        int32_t tv = 32;
        JSValue jv = JS_GetPropertyStr(ctx, argv[0], "tail");
        if (JS_IsNumber(jv) && JS_ToInt32(ctx, &tv, jv) == 0 && tv > 0) {
            tail = static_cast<size_t>(std::min<int32_t>(tv, 500));
        }
        JS_FreeValue(ctx, jv);
        JSValue cv = JS_GetPropertyStr(ctx, argv[0], "clear");
        if (JS_IsBool(cv)) clear = (JS_ToBool(ctx, cv) > 0);
        JS_FreeValue(ctx, cv);
    } else if (argc >= 1 && JS_IsNumber(argv[0])) {
        int32_t tv = 32;
        if (JS_ToInt32(ctx, &tv, argv[0]) == 0 && tv > 0) {
            tail = static_cast<size_t>(std::min<int32_t>(tv, 500));
        }
        if (argc >= 2 && JS_IsBool(argv[1])) clear = (JS_ToBool(ctx, argv[1]) > 0);
    }
    const std::string json = openfalcon::exportJsErrorDiagJson(tail, clear);
    JSValue fallback = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, fallback, "entries", JS_NewArray(ctx));
    return parseInspectorJsonOrFallback(ctx, json, fallback);
}

JSValue js_openfalcon_inspectAppDom(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!checkCallerShellPermission(ctx, "dev.inspector", "openfalcon.inspectAppDom")) {
        return JS_NULL;
    }
    std::string targetAppId;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            targetAppId = cs;
            JS_FreeCString(ctx, cs);
        }
    }
    if (!g_hooks.inspectAppDom) {
        JSValue empty = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, empty, "error", JS_NewString(ctx, "inspectAppDom hook unavailable"));
        return empty;
    }
    const std::string json = g_hooks.inspectAppDom(targetAppId);
    JSValue fallback = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, fallback, "error", JS_NewString(ctx, "empty dom report"));
    return parseInspectorJsonOrFallback(ctx, json, fallback);
}

JSValue js_openfalcon_captureViewport(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue res = JS_NewObject(ctx);
    if (!checkCallerShellPermission(ctx, "dev.inspector", "openfalcon.captureViewport")) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "path", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "permission denied: requires dev.inspector"));
        return res;
    }
    std::string rawOut = "internal://screenshots/viewport.png";
    if (argc >= 1 && JS_IsString(argv[0])) {
        rawOut = extractFsPathArg(ctx, argv[0]);
    }
    std::string resolvedOut = resolveFsPath(ctx, rawOut, true);
    if (resolvedOut.empty()) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "path", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "cannot resolve output path"));
        return res;
    }
    if (!g_hooks.captureViewport) {
        JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, res, "path", JS_NewString(ctx, resolvedOut.c_str()));
        JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, "captureViewport hook unavailable"));
        return res;
    }
    const bool ok = g_hooks.captureViewport(resolvedOut);
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, res, "path", JS_NewString(ctx, resolvedOut.c_str()));
    JS_SetPropertyStr(ctx, res, "uri", JS_NewString(ctx, rawOut.c_str()));
    return res;
}

static std::string shellToLowerAscii(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

static bool isLethalBrickingCommand(const std::string &cmd, std::string &categoryOut, std::string &reasonOut) {
    if (cmd.empty()) return false;
    const std::string low = shellToLowerAscii(cmd);

    if (low.find("of=/dev/mmcblk") != std::string::npos ||
        low.find("of=/dev/mtd") != std::string::npos ||
        low.find("flashcp") != std::string::npos ||
        low.find("nandwrite") != std::string::npos ||
        low.find("mtd_debug") != std::string::npos ||
        low.find("mkfs") != std::string::npos ||
        low.find("fdisk ") != std::string::npos ||
        low.find("parted ") != std::string::npos) {
        categoryOut = "boot_or_sys_mutation";
        reasonOut = "Direct raw block-device / flash / partition write risks permanent device bricking";
        return true;
    }

    if ((low.find("rm ") != std::string::npos || low.find("rm\t") != std::string::npos) &&
        (low.find(" -rf /") != std::string::npos || low.find(" -fr /") != std::string::npos ||
         low.find(" --no-preserve-root") != std::string::npos ||
         low.find(" / ") != std::string::npos ||
         (low.size() >= 2 && low.compare(low.size() - 2, 2, " /") == 0))) {
        categoryOut = "boot_or_sys_mutation";
        reasonOut = "Root filesystem recursive deletion risks permanent device bricking";
        return true;
    }

    if (((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos ||
          low.find("kill ") != std::string::npos) &&
         (low.find("adbd") != std::string::npos || low.find("sshd") != std::string::npos ||
          low.find("remote_debug") != std::string::npos)) ||
        (low.find("rm ") != std::string::npos && low.find(".adb_auth_verified") != std::string::npos)) {
        categoryOut = "adb_kill";
        reasonOut = "Terminating ADB/SSH recovery daemon or deleting auth marker severs unbrick recovery";
        return true;
    }
    return false;
}

static std::shared_ptr<std::atomic<bool>> registerShellCancelFlag(const std::string &key) {
    auto flag = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lk(g_shellCancelMtx);
    g_shellCancelFlags[key] = flag;
    return flag;
}

static void unregisterShellCancelFlag(const std::string &key) {
    std::lock_guard<std::mutex> lk(g_shellCancelMtx);
    g_shellCancelFlags.erase(key);
}

static bool abortShellRequestById(const std::string &key) {
    std::lock_guard<std::mutex> lk(g_shellCancelMtx);
    auto it = g_shellCancelFlags.find(key);
    if (it == g_shellCancelFlags.end() || !it->second) return false;
    it->second->store(true, std::memory_order_release);
    return true;
}

struct ShellExecSpec {
    std::string command;
    std::string cwd;
    long timeoutMs = 10000L;
    size_t maxOutputBytes = 32768u;
    std::shared_ptr<std::atomic<bool>> cancelFlag;
};

struct ShellExecResult {
    bool ok = false;
    int exitCode = -1;
    int signalNum = 0;
    std::string stdoutData;
    std::string stderrData;
    bool truncated = false;
    bool timedOut = false;
    bool aborted = false;
    double durationMs = 0.0;
};

static ShellExecResult runShellSubprocess(const ShellExecSpec &spec) {
    ShellExecResult out;
    const auto startTp = std::chrono::steady_clock::now();

    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe(outPipe) != 0) {
        out.stderrData = std::string("pipe(stdout) failed: ") + std::strerror(errno);
        return out;
    }
    if (::pipe(errPipe) != 0) {
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        out.stderrData = std::string("pipe(stderr) failed: ") + std::strerror(errno);
        return out;
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        out.stderrData = std::string("fork failed: ") + std::strerror(errno);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        return out;
    }

    if (pid == 0) {
        ::setpgid(0, 0);
        ::signal(SIGINT, SIG_DFL);
        ::signal(SIGTERM, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);

        int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            if (devNull > 2) ::close(devNull);
        }
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);

        for (int fd = 3; fd < 256; ++fd) {
            ::close(fd);
        }
        if (!spec.cwd.empty()) {
            (void)::chdir(spec.cwd.c_str());
        }
        ::execl("/bin/sh", "sh", "-c", spec.command.c_str(), static_cast<char *>(nullptr));
        ::_exit(127);
    }

    ::close(outPipe[1]);
    ::close(errPipe[1]);
    ::fcntl(outPipe[0], F_SETFL, O_NONBLOCK);
    ::fcntl(errPipe[0], F_SETFL, O_NONBLOCK);

    bool outOpen = true;
    bool errOpen = true;
    const auto deadline = startTp + std::chrono::milliseconds(spec.timeoutMs);

    auto drainPipeFd = [&](int fd, std::string &dst, bool &openFlag) {
        char buf[4096];
        while (true) {
            ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n > 0) {
                const size_t avail = (dst.size() < spec.maxOutputBytes) ? (spec.maxOutputBytes - dst.size()) : 0u;
                const size_t take = std::min(avail, static_cast<size_t>(n));
                if (take > 0) dst.append(buf, take);
                if (take < static_cast<size_t>(n)) out.truncated = true;
            } else if (n == 0) {
                openFlag = false;
                ::close(fd);
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                openFlag = false;
                ::close(fd);
                break;
            }
        }
    };

    bool killedForTimeoutOrAbort = false;
    while (outOpen || errOpen) {
        if (spec.cancelFlag && spec.cancelFlag->load(std::memory_order_acquire)) {
            out.aborted = true;
            killedForTimeoutOrAbort = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            out.timedOut = true;
            killedForTimeoutOrAbort = true;
            break;
        }

        struct pollfd fds[2];
        nfds_t nfds = 0;
        if (outOpen) {
            fds[nfds].fd = outPipe[0];
            fds[nfds].events = POLLIN | POLLHUP;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (errOpen) {
            fds[nfds].fd = errPipe[0];
            fds[nfds].events = POLLIN | POLLHUP;
            fds[nfds].revents = 0;
            ++nfds;
        }
        if (nfds == 0) break;

        (void)::poll(fds, nfds, 50);
        if (outOpen) drainPipeFd(outPipe[0], out.stdoutData, outOpen);
        if (errOpen) drainPipeFd(errPipe[0], out.stderrData, errOpen);
    }

    int status = 0;
    if (killedForTimeoutOrAbort) {
        ::kill(-pid, SIGTERM);
        for (int i = 0; i < 10; ++i) {
            pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid || w < 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (::waitpid(pid, &status, WNOHANG) == 0) {
            ::kill(-pid, SIGKILL);
            (void)::waitpid(pid, &status, 0);
        }
    } else {
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    if (outOpen) ::close(outPipe[0]);
    if (errOpen) ::close(errPipe[0]);

    if (WIFEXITED(status)) {
        out.exitCode = WEXITSTATUS(status);
        out.ok = (!out.aborted && !out.timedOut && out.exitCode == 0);
    } else if (WIFSIGNALED(status)) {
        out.signalNum = WTERMSIG(status);
        out.exitCode = 128 + out.signalNum;
        out.ok = false;
    }
    const auto endTp = std::chrono::steady_clock::now();
    out.durationMs = std::chrono::duration<double, std::milli>(endTp - startTp).count();
    return out;
}

JSValue js_openfalcon_classifyShellRisk(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue res = JS_NewObject(ctx);
    std::string cmd;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            cmd = cs;
            JS_FreeCString(ctx, cs);
        }
    }
    std::string lethalCat, lethalReason;
    const bool lethal = isLethalBrickingCommand(cmd, lethalCat, lethalReason);
    const std::string appId = JQuick::getAppid(ctx);
    const uint32_t allFlags = openfalcon::kGuardProtectInputGrab | openfalcon::kGuardProtectCoreDaemons |
                              openfalcon::kGuardProtectDisplayHijack | openfalcon::kGuardProtectSystemFs;
    openfalcon::GuardrailVerdict v = openfalcon::classifyShellCommandForPolicy(cmd, allFlags, appId);

    const bool hazardous = lethal || v.blocked;
    JS_SetPropertyStr(ctx, res, "hazardous", JS_NewBool(ctx, hazardous));
    JS_SetPropertyStr(ctx, res, "lethal", JS_NewBool(ctx, lethal));
    JS_SetPropertyStr(ctx, res, "category", JS_NewString(ctx, lethal ? lethalCat.c_str() : v.category.c_str()));
    JS_SetPropertyStr(ctx, res, "target", JS_NewString(ctx, v.target.c_str()));
    JS_SetPropertyStr(ctx, res, "reason", JS_NewString(ctx, lethal ? lethalReason.c_str() : v.reason.c_str()));
    return res;
}

JSValue js_openfalcon_abortShell(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    const char *cs = JS_ToCString(ctx, argv[0]);
    bool ok = false;
    if (cs) {
        ok = abortShellRequestById(cs);
        JS_FreeCString(ctx, cs);
    }
    return JS_NewBool(ctx, ok);
}

JSValue js_openfalcon_execShell(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    ShellExecSpec spec;
    std::string rawCwd;
    std::string customReqId;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) {
            spec.command = cs;
            JS_FreeCString(ctx, cs);
        }
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        spec.command = extractOptStrProp(ctx, argv[0], "command", "");
        rawCwd = extractOptStrProp(ctx, argv[0], "cwd", "");
        customReqId = extractOptStrProp(ctx, argv[0], "requestId", "");
        JSValue tv = JS_GetPropertyStr(ctx, argv[0], "timeoutMs");
        double tnum = 0;
        if (JS_IsNumber(tv) && JS_ToFloat64(ctx, &tnum, tv) == 0 && tnum > 0) {
            spec.timeoutMs = std::clamp<long>(static_cast<long>(tnum), 500L, 60000L);
        }
        JS_FreeValue(ctx, tv);
        JSValue mv = JS_GetPropertyStr(ctx, argv[0], "maxOutputBytes");
        double mnum = 0;
        if (JS_IsNumber(mv) && JS_ToFloat64(ctx, &mnum, mv) == 0 && mnum > 0) {
            spec.maxOutputBytes = std::clamp<size_t>(static_cast<size_t>(mnum), 1024u, 131072u);
        }
        JS_FreeValue(ctx, mv);
    }

    auto makeBlockedPromise = [&](int code, const std::string &errMsg, bool lethal,
                                  const std::string &cat, const std::string &reason) -> JSValue {
        JSValue obj = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, obj, "ok", JS_FALSE);
        JS_SetPropertyStr(ctx, obj, "blocked", JS_TRUE);
        JS_SetPropertyStr(ctx, obj, "lethal", JS_NewBool(ctx, lethal));
        JS_SetPropertyStr(ctx, obj, "exitCode", JS_NewInt32(ctx, code));
        JS_SetPropertyStr(ctx, obj, "stdout", JS_NewString(ctx, ""));
        JS_SetPropertyStr(ctx, obj, "stderr", JS_NewString(ctx, errMsg.c_str()));
        JS_SetPropertyStr(ctx, obj, "category", JS_NewString(ctx, cat.c_str()));
        JS_SetPropertyStr(ctx, obj, "guardrailReason", JS_NewString(ctx, reason.c_str()));
        JS_SetPropertyStr(ctx, obj, "truncated", JS_FALSE);
        JS_SetPropertyStr(ctx, obj, "timedOut", JS_FALSE);
        JS_SetPropertyStr(ctx, obj, "aborted", JS_FALSE);
        JS_SetPropertyStr(ctx, obj, "durationMs", JS_NewFloat64(ctx, 0.0));
        JSValue p = makeResolvedPromise(ctx, obj);
        if (!customReqId.empty()) {
            JS_SetPropertyStr(ctx, p, "reqId", JS_NewString(ctx, customReqId.c_str()));
        }
        return p;
    };

    if (!checkCallerShellPermission(ctx, "dev.shell", "openfalcon.execShell")) {
        return makeBlockedPromise(126, "permission denied: requires dev.shell", false,
                                  "shell_permission", "Missing manifest permission: dev.shell");
    }
    if (spec.command.empty()) {
        return makeBlockedPromise(2, "missing shell command", false, "invalid_argument", "empty command");
    }

    const std::string appId = JQuick::getAppid(ctx);
    std::string lethalCat, lethalReason;
    if (isLethalBrickingCommand(spec.command, lethalCat, lethalReason)) {
        openfalcon::recordGuardrailEvent(appId, lethalCat, "openfalcon.execShell", "blocked",
                                         spec.command.substr(0, 160), lethalReason, "openfalcon");
        return makeBlockedPromise(126, "[OpenFalcon BrickGuard] Blocked lethal command: " + lethalReason,
                                  true, lethalCat, lethalReason);
    }

    openfalcon::GuardrailVerdict v = openfalcon::classifyShellCommand(spec.command, appId);
    if (v.blocked) {
        const auto effGuard = openfalcon::resolveEffectiveGuardrailMode(appId);
        const bool enforcing = (effGuard == openfalcon::GuardrailMode::Enforce);
        openfalcon::recordGuardrailEvent(appId, v.category, "openfalcon.execShell",
                                         enforcing ? "blocked" : "warned",
                                         v.target.empty() ? spec.command.substr(0, 160) : v.target,
                                         v.reason, "openfalcon");
        if (enforcing) {
            return makeBlockedPromise(126, "[OpenFalcon Guardrail] Blocked: " + v.reason,
                                      false, v.category, v.reason);
        }
    }

    if (!rawCwd.empty()) {
        spec.cwd = resolveFsPath(ctx, rawCwd, false);
    } else {
        auto *op = static_cast<JQuick::AppContextOpaque *>(JS_GetContextOpaque(ctx));
        if (op) {
            spec.cwd = !op->dataDir.empty() ? op->dataDir : op->workspace;
        }
    }

    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (!looper.get()) {
        return makeBlockedPromise(-1, "JS looper unavailable", false, "runtime", "looper unavailable");
    }

    const std::string reqKey = customReqId.empty()
        ? ("sh" + std::to_string(g_shellReqSeq.fetch_add(1, std::memory_order_relaxed)))
        : customReqId;
    spec.cancelFlag = registerShellCancelFlag(reqKey);

    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        unregisterShellCancelFlag(reqKey);
        return promise;
    }
    JS_SetPropertyStr(ctx, promise, "reqId", JS_NewString(ctx, reqKey.c_str()));

    DomBridge *domNow = DomBridge::fromContext(ctx);
    const uint64_t ctxGen = domNow ? domNow->contextGeneration() : 0;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_shell_cbs");
    if (!JS_IsObject(map)) {
        JS_FreeValue(ctx, map);
        map = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_shell_cbs", JS_DupValue(ctx, map));
    }
    JSValue slot = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, slot, "resolve", resolving[0]);
    JS_SetPropertyStr(ctx, slot, "reject", resolving[1]);
    JS_SetPropertyStr(ctx, map, reqKey.c_str(), slot);
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    std::thread([looper, ctx, ctxGen, reqKey, spec = std::move(spec)]() mutable {
        ShellExecResult execRes = runShellSubprocess(spec);
        unregisterShellCancelFlag(reqKey);

        class ShellDoneTask : public JQuick::Task {
        public:
            JSContext *mCtx;
            uint64_t mCtxGen;
            std::string mKey;
            ShellExecResult mRes;
            ShellDoneTask(JSContext *c, uint64_t cg, std::string k, ShellExecResult &&r)
                : mCtx(c), mCtxGen(cg), mKey(std::move(k)), mRes(std::move(r)) {}

            void run() override {
                DomBridge *dom = DomBridge::fromContext(mCtx);
                if (!dom || dom->contextGeneration() != mCtxGen) return;

                JSValue global = JS_GetGlobalObject(mCtx);
                JSValue map = JS_GetPropertyStr(mCtx, global, "__of_shell_cbs");
                if (JS_IsObject(map)) {
                    JSValue slot = JS_GetPropertyStr(mCtx, map, mKey.c_str());
                    JSAtom prop = JS_NewAtom(mCtx, mKey.c_str());
                    JS_DeleteProperty(mCtx, map, prop, 0);
                    JS_FreeAtom(mCtx, prop);

                    if (JS_IsObject(slot)) {
                        JSValue resolveFn = JS_GetPropertyStr(mCtx, slot, "resolve");
                        JSValue rejectFn = JS_GetPropertyStr(mCtx, slot, "reject");

                        JSValue resObj = JS_NewObject(mCtx);
                        JS_SetPropertyStr(mCtx, resObj, "ok", JS_NewBool(mCtx, mRes.ok));
                        JS_SetPropertyStr(mCtx, resObj, "blocked", JS_FALSE);
                        JS_SetPropertyStr(mCtx, resObj, "lethal", JS_FALSE);
                        JS_SetPropertyStr(mCtx, resObj, "exitCode", JS_NewInt32(mCtx, mRes.exitCode));
                        JS_SetPropertyStr(mCtx, resObj, "signal", JS_NewInt32(mCtx, mRes.signalNum));
                        JS_SetPropertyStr(mCtx, resObj, "stdout",
                                          JS_NewStringLen(mCtx, mRes.stdoutData.data(), mRes.stdoutData.size()));
                        JS_SetPropertyStr(mCtx, resObj, "stderr",
                                          JS_NewStringLen(mCtx, mRes.stderrData.data(), mRes.stderrData.size()));
                        JS_SetPropertyStr(mCtx, resObj, "truncated", JS_NewBool(mCtx, mRes.truncated));
                        JS_SetPropertyStr(mCtx, resObj, "timedOut", JS_NewBool(mCtx, mRes.timedOut));
                        JS_SetPropertyStr(mCtx, resObj, "aborted", JS_NewBool(mCtx, mRes.aborted));
                        JS_SetPropertyStr(mCtx, resObj, "durationMs", JS_NewFloat64(mCtx, mRes.durationMs));

                        if (JS_IsFunction(mCtx, resolveFn)) {
                            JSValue r = JS_Call(mCtx, resolveFn, JS_UNDEFINED, 1, &resObj);
                            if (JS_IsException(r)) JS_FreeValue(mCtx, JS_GetException(mCtx));
                            else JS_FreeValue(mCtx, r);
                        }
                        JS_FreeValue(mCtx, resObj);
                        JS_FreeValue(mCtx, resolveFn);
                        JS_FreeValue(mCtx, rejectFn);
                    }
                    JS_FreeValue(mCtx, slot);
                }
                JS_FreeValue(mCtx, map);
                JS_FreeValue(mCtx, global);
                dom->markWindowDirty();
            }
        };

        looper->enqueueAt(new ShellDoneTask(ctx, ctxGen, reqKey, std::move(execRes)),
                          jquick_get_current_time(), 0);
    }).detach();

    return promise;
}

static std::atomic<int64_t> g_nextIntentTicket{1};
struct PendingIntentPromiseEntry {
    JSContext *ctx = nullptr;
    JSValue resolveFn = JS_UNDEFINED;
};
static std::mutex g_intentPromiseMtx;
static std::unordered_map<int64_t, PendingIntentPromiseEntry> g_intentPromises;

static std::string stringifyJsArgToJson(JSContext *ctx, JSValueConst val, const std::string &def = "{}") {
    if (JS_IsUndefined(val) || JS_IsNull(val)) return def;
    if (JS_IsString(val)) {
        const char *cs = JS_ToCString(ctx, val);
        std::string out = cs ? cs : def;
        if (cs) JS_FreeCString(ctx, cs);
        return out;
    }
    JSValue jv = JS_JSONStringify(ctx, val, JS_UNDEFINED, JS_UNDEFINED);
    std::string out = def;
    if (JS_IsString(jv)) {
        const char *cs = JS_ToCString(ctx, jv);
        if (cs) { out = cs; JS_FreeCString(ctx, cs); }
    } else if (JS_IsException(jv)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, jv);
    return out;
}

static JSValue parseIntentJsonValue(JSContext *ctx, const std::string &json, JSValue fallback) {
    if (json.empty()) return fallback;
    JSValue v = JS_ParseJSON(ctx, json.data(), json.size(), "<intent>");
    if (JS_IsException(v)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return fallback;
    }
    JS_FreeValue(ctx, fallback);
    return v;
}

JSValue js_openfalcon_queryIntentHandlers(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!g_hooks.queryIntentHandlersJson) return JS_NewArray(ctx);
    std::string reqJson = (argc >= 1) ? stringifyJsArgToJson(ctx, argv[0], "{}") : "{}";
    std::string caller = JQuick::getAppid(ctx);
    std::string resJson = g_hooks.queryIntentHandlersJson(caller, reqJson);
    return parseIntentJsonValue(ctx, resJson, JS_NewArray(ctx));
}

JSValue js_openfalcon_startIntent(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) return promise;

    auto resolveImm = [&](const std::string &json) {
        JSValue obj = parseIntentJsonValue(ctx, json, JS_NewObject(ctx));
        JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &obj);
        if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, obj);
        JS_FreeValue(ctx, resolving[0]);
        JS_FreeValue(ctx, resolving[1]);
    };

    if (!g_hooks.startIntentAsync) {
        resolveImm("{\"ok\":false,\"code\":\"UNSUPPORTED\",\"message\":\"Intent router unavailable\"}");
        return promise;
    }

    std::string reqJson = (argc >= 1) ? stringifyJsArgToJson(ctx, argv[0], "{}") : "{}";
    std::string caller = JQuick::getAppid(ctx);
    const int64_t ticket = g_nextIntentTicket.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_intentPromiseMtx);
        g_intentPromises[ticket] = PendingIntentPromiseEntry{ctx, resolving[0]};
    }
    JS_FreeValue(ctx, resolving[1]);
    g_hooks.startIntentAsync(caller, reqJson, ticket);
    return promise;
}

JSValue js_openfalcon_consumeLaunchIntent(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::string appId = JQuick::getAppid(ctx);
    IntentPayloadSpec payload;
    if (!IntentBroker::instance().peekOrConsumePendingIntent(appId, true, payload)) {
        return JS_NULL;
    }
    return parseIntentJsonValue(ctx, IntentBroker::payloadToJson(payload), JS_NULL);
}

JSValue js_openfalcon_getLaunchIntent(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::string appId = JQuick::getAppid(ctx);
    IntentPayloadSpec payload;
    if (!IntentBroker::instance().peekOrConsumePendingIntent(appId, false, payload)) {
        return JS_NULL;
    }
    return parseIntentJsonValue(ctx, IntentBroker::payloadToJson(payload), JS_NULL);
}

JSValue js_openfalcon_onIntent(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    static int32_t sNextIntentTok = 1;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);

    int32_t tok = sNextIntentTok++;
    if (sNextIntentTok <= 0) sNextIntentTok = 1;
    JSValue wrapped = JS_DupValue(ctx, argv[0]);
    JS_SetPropertyStr(ctx, wrapped, "__of_itok", JS_NewInt32(ctx, tok));

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue arr = JS_GetPropertyStr(ctx, global, "__of_intent_listeners");
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        arr = JS_NewArray(ctx);
        JS_SetPropertyStr(ctx, global, "__of_intent_listeners", JS_DupValue(ctx, arr));
    }
    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToUint32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    JS_SetPropertyUint32(ctx, arr, len, wrapped);
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, global);

    // If app was launched with a pending unconsumed intent, deliver immediately!
    std::string appId = JQuick::getAppid(ctx);
    IntentPayloadSpec pending;
    if (IntentBroker::instance().peekOrConsumePendingIntent(appId, true, pending)) {
        std::string json = IntentBroker::payloadToJson(pending);
        JSValue ev = parseIntentJsonValue(ctx, json, JS_NewObject(ctx));
        JSValue r = JS_Call(ctx, argv[0], JS_UNDEFINED, 1, &ev);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, ev);
    }
    return JS_NewInt32(ctx, tok);
}

JSValue js_openfalcon_offIntent(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue arr = JS_GetPropertyStr(ctx, global, "__of_intent_listeners");
    if (!JS_IsArray(ctx, arr)) {
        JS_FreeValue(ctx, arr);
        JS_FreeValue(ctx, global);
        return JS_UNDEFINED;
    }
    const bool byTok = JS_IsNumber(argv[0]);
    int32_t targetTok = 0;
    if (byTok) JS_ToInt32(ctx, &targetTok, argv[0]);
    JSValue nextArr = JS_NewArray(ctx);
    uint32_t len = 0, outIdx = 0;
    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToUint32(ctx, &len, lv);
    JS_FreeValue(ctx, lv);
    for (uint32_t i = 0; i < len; ++i) {
        JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
        bool match = false;
        if (byTok) {
            JSValue tv = JS_GetPropertyStr(ctx, fn, "__of_itok");
            int32_t ft = 0;
            match = (JS_IsNumber(tv) && JS_ToInt32(ctx, &ft, tv) == 0 && ft == targetTok);
            JS_FreeValue(ctx, tv);
        } else if (JS_IsFunction(ctx, argv[0])) {
            match = (JS_VALUE_GET_PTR(fn) == JS_VALUE_GET_PTR(argv[0]));
        }
        if (!match) JS_SetPropertyUint32(ctx, nextArr, outIdx++, fn);
        else JS_FreeValue(ctx, fn);
    }
    JS_SetPropertyStr(ctx, global, "__of_intent_listeners", nextArr);
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, global);
    return JS_UNDEFINED;
}

JSValue js_openfalcon_finishIntentResult(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!g_hooks.finishIntentResult) return JS_FALSE;
    std::string caller = JQuick::getAppid(ctx);
    std::string resJson = (argc >= 1) ? stringifyJsArgToJson(ctx, argv[0], "{}") : "{}";
    return JS_NewBool(ctx, g_hooks.finishIntentResult(caller, resJson));
}

JSValue js_openfalcon_persistUriPermission(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string uri = extractFsPathArg(ctx, argv[0]);
    std::string caller = JQuick::getAppid(ctx);
    return JS_NewBool(ctx, IntentBroker::instance().persistUriPermission(caller, uri));
}

JSValue js_openfalcon_releaseUriPermission(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string uri = extractFsPathArg(ctx, argv[0]);
    std::string caller = JQuick::getAppid(ctx);
    return JS_NewBool(ctx, IntentBroker::instance().releaseUriPermission(caller, uri));
}

JSValue js_openfalcon_getUriGrantInfo(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string uri = extractFsPathArg(ctx, argv[0]);
    std::string caller = JQuick::getAppid(ctx);
    return parseIntentJsonValue(ctx, IntentBroker::instance().getUriGrantInfoJson(caller, uri), JS_NULL);
}

JSValue js_openfalcon_getIntentDefaults(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return parseIntentJsonValue(ctx, IntentBroker::instance().getIntentDefaultsJson(), JS_NewObject(ctx));
}

JSValue js_openfalcon_clearIntentDefaults(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string appId;
    if (argc >= 1 && JS_IsString(argv[0])) {
        const char *cs = JS_ToCString(ctx, argv[0]);
        if (cs) { appId = cs; JS_FreeCString(ctx, cs); }
    }
    IntentBroker::instance().clearIntentDefaults(appId);
    return JS_TRUE;
}

JSValue js_openfalcon_isIntentChooserActive(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewBool(ctx, g_win && g_win->isIntentChooserActive());
}

JSValue js_openfalcon_cancelIntentChooser(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (g_win && g_win->isIntentChooserActive()) {
        g_win->closeIntentChooser(/*invokeCancel=*/true);
        return JS_TRUE;
    }
    return JS_FALSE;
}

JSModuleDef *loadDlinkModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"startIntent", js_openfalcon_startIntent, 1},
        {"open", js_openfalcon_startIntent, 1},
        {"queryHandlers", js_openfalcon_queryIntentHandlers, 1},
        {"startApp", js_am_startApp, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "DLink");
}

JSModuleDef *loadOpenFalconModule(JSContext *ctx, const char *name) {
    static const ExportEntry kEntries[] = {
        {"getRuntimeInfo", js_openfalcon_getRuntimeInfo, 1},
        {"hasCapability", js_openfalcon_hasCapability, 1},
        {"getCapabilities", js_openfalcon_getCapabilities, 1},
        {"resolvePath", js_openfalcon_resolvePath, 1},
        {"getSystemSnapshot", js_openfalcon_getSystemSnapshot, 1},
        {"setVolume", js_openfalcon_setVolume, 1},
        {"setBrightness", js_openfalcon_setBrightness, 1},
        {"setGripHand", js_openfalcon_setGripHand, 1},
        {"getTouchMode", js_openfalcon_getTouchMode, 0},
        {"setTouchMode", js_openfalcon_setTouchMode, 1},
        {"setWifiEnabled", js_openfalcon_setWifiEnabled, 1},
        {"setBluetoothEnabled", js_openfalcon_setBluetoothEnabled, 1},
        {"setManualSpeakerOverride", js_openfalcon_setManualSpeakerOverride, 1},
        {"getMediaSession", js_openfalcon_getMediaSession, 0},
        {"dispatchMediaControl", js_openfalcon_dispatchMediaControl, 2},
        {"updateMediaSession", js_openfalcon_updateMediaSession, 1},
        {"clearMediaSession", js_openfalcon_clearMediaSession, 0},
        {"onMediaAction", js_openfalcon_onMediaAction, 1},
        {"listNotifications", js_openfalcon_listNotifications, 0},
        {"postNotification", js_openfalcon_postNotification, 1},
        {"dismissNotification", js_openfalcon_dismissNotification, 1},
        {"clearNotifications", js_openfalcon_clearNotifications, 1},
        {"markNotificationsRead", js_openfalcon_markNotificationsRead, 0},
        {"openControlShade", js_openfalcon_openControlShade, 0},
        {"closeControlShade", js_openfalcon_closeControlShade, 0},
        {"goHome", js_openfalcon_goHome, 0},
        {"openMultitasking", js_openfalcon_openMultitasking, 0},
        {"openSystemSettings", js_openfalcon_openSystemSettings, 2},
        {"openBuiltinSystemSettings", js_openfalcon_openBuiltinSystemSettings, 1},
        {"openStockSettings", js_openfalcon_openStockSettings, 1},
        {"getShellConfig", js_openfalcon_getShellConfig, 0},
        {"listShellProviders", js_openfalcon_listShellProviders, 1},
        {"getShellMode", js_openfalcon_getShellMode, 0},
        {"setShellMode", js_openfalcon_setShellMode, 1},
        {"switchDesktop", js_openfalcon_switchDesktop, 1},
        {"selectHomeApp", js_openfalcon_selectHomeApp, 2},
        {"selectSysUiApp", js_openfalcon_selectSysUiApp, 1},
        {"listAppsWithVisibility", js_openfalcon_listAppsWithVisibility, 0},
        {"setAppVisibility", js_openfalcon_setAppVisibility, 2},
        {"hideOpenFalconOnlyOnStock", js_openfalcon_hideOpenFalconOnlyOnStock, 0},
        {"isAppPinned", js_pm_isAppPinned, 1},
        {"getPinnedApps", js_pm_getPinnedApps, 1},
        {"listPinnedApps", js_pm_getPinnedApps, 1},
        {"getMaxPinnedApps", js_pm_getMaxPinnedApps, 0},
        {"setAppPinned", js_pm_setAppPinned, 2},
        {"hasNativeModule", js_openfalcon_hasNativeModule, 1},
        {"getGuardrailPolicy", js_openfalcon_getGuardrailPolicy, 0},
        {"setGuardrailPolicy", js_openfalcon_setGuardrailPolicy, 1},
        {"getAppRuntimePolicy", js_openfalcon_getAppRuntimePolicy, 1},
        {"setAppRuntimePolicy", js_openfalcon_setAppRuntimePolicy, 2},
        {"reapInputGrabs", js_openfalcon_reapInputGrabs, 0},
        {"clearGuardrailEvents", js_openfalcon_clearGuardrailEvents, 0},
        {"switchToStockRuntime", js_openfalcon_switchToStockRuntime, 0},
        {"getClipboardText", js_openfalcon_getClipboardText, 0},
        {"setClipboardText", js_openfalcon_setClipboardText, 1},
        {"clearClipboard", js_openfalcon_clearClipboard, 0},
        {"setKeepScreenOn", js_openfalcon_setKeepScreenOn, 1},
        {"isKeepScreenOn", js_openfalcon_isKeepScreenOn, 0},
        {"setImmersiveMode", js_openfalcon_setImmersiveMode, 1},
        {"isImmersiveMode", js_openfalcon_isImmersiveMode, 0},
        {"sfxLoad", js_openfalcon_sfxLoad, 1},
        {"sfxUnload", js_openfalcon_sfxUnload, 1},
        {"sfxPlay", js_openfalcon_sfxPlay, 5},
        {"sfxStop", js_openfalcon_sfxStop, 1},
        {"sfxTone", js_openfalcon_sfxTone, 5},
        {"openIme", js_openfalcon_openIme, 1},
        {"getMemoryInfo", js_openfalcon_getMemoryInfo, 0},
        {"emitBroadcast", js_openfalcon_emitBroadcast, 2},
        {"onBroadcast", js_openfalcon_onBroadcast, 2},
        {"offBroadcast", js_openfalcon_offBroadcast, 2},
        {"installPackage", js_openfalcon_installPackage, 1},
        {"getAppLogs", js_openfalcon_getAppLogs, 1},
        {"setVerboseLogs", js_openfalcon_setVerboseLogs, 1},
        {"getAppErrors", js_openfalcon_getAppErrors, 1},
        {"queryIntentHandlers", js_openfalcon_queryIntentHandlers, 1},
        {"startIntent", js_openfalcon_startIntent, 1},
        {"consumeLaunchIntent", js_openfalcon_consumeLaunchIntent, 0},
        {"getLaunchIntent", js_openfalcon_getLaunchIntent, 0},
        {"onIntent", js_openfalcon_onIntent, 1},
        {"offIntent", js_openfalcon_offIntent, 1},
        {"finishIntentResult", js_openfalcon_finishIntentResult, 1},
        {"persistUriPermission", js_openfalcon_persistUriPermission, 1},
        {"releaseUriPermission", js_openfalcon_releaseUriPermission, 1},
        {"getUriGrantInfo", js_openfalcon_getUriGrantInfo, 1},
        {"getIntentDefaults", js_openfalcon_getIntentDefaults, 0},
        {"clearIntentDefaults", js_openfalcon_clearIntentDefaults, 1},
        {"isIntentChooserActive", js_openfalcon_isIntentChooserActive, 0},
        {"cancelIntentChooser", js_openfalcon_cancelIntentChooser, 0},
        {"inspectAppDom", js_openfalcon_inspectAppDom, 1},
        {"captureViewport", js_openfalcon_captureViewport, 1},
        {"classifyShellRisk", js_openfalcon_classifyShellRisk, 1},
        {"execShell", js_openfalcon_execShell, 1},
        {"abortShell", js_openfalcon_abortShell, 1},
        {"on", js_global_on, 2},
        {"off", js_global_off, 2},
    };
    return buildSimpleCModule(ctx, name, kEntries, "OpenFalcon");
}

} // namespace

void registerCoreSystemJsapis(WlCairoWindow *window,
                              PackageManager *pkgMgr,
                              const SystemSessionHooks &hooks) {
    g_win = window;
    g_pkg = pkgMgr;
    g_hooks = hooks;

    registerCModuleLoader("openfalcon", loadOpenFalconModule);
    registerCModuleLoader("@openfalcon/runtime", loadOpenFalconModule);
    registerCModuleLoader("pm", loadPmModule);
    registerCModuleLoader("$am", loadAmModule);
    registerCModuleLoader("am", loadAmModule);
    registerCModuleLoader("ams", loadAmModule);
    registerCModuleLoader("fs", loadFsModule);
    registerCModuleLoader("node:fs", loadFsModule);
    registerCModuleLoader("path", loadPathModule);
    registerCModuleLoader("node:path", loadPathModule);
    registerCModuleLoader("storage", loadStorageModule);
    registerCModuleLoader("system_kv", loadStorageModule);
    registerCModuleLoader("kv", loadStorageModule);
    registerCModuleLoader("crypto", loadCryptoModule);
    registerCModuleLoader("zip", loadZipModule);
    registerCModuleLoader("sqlite3", loadSqlite3Module);
    registerCModuleLoader("http", loadHttpModule);
    registerCModuleLoader("$http", loadHttpModule);
    registerCModuleLoader("fetch", loadHttpModule);
    registerCModuleLoader("updater", loadUpdaterModule);
    registerCModuleLoader("$service_proxy", loadServiceProxyModule);
    registerCModuleLoader("$service", loadServiceModule);
    registerCModuleLoader("service", loadServiceModule);
    registerCModuleLoader("im", loadImModule);
    registerCModuleLoader("dlink", loadDlinkModule);
}

void registerAllSystemJsapis(WlCairoWindow *window,
                             PackageManager *pkgMgr,
                             PowerManager *powerMgr,
                             const SystemSessionHooks &hooks) {
    g_pwr = powerMgr;

    registerCoreSystemJsapis(window, pkgMgr, hooks);

#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
    registerCModuleLoader("global", loadGlobalModule);
    registerCModuleLoader("Global", loadGlobalModule);
    registerCModuleLoader("systemInfo", loadSystemInfoModule);
    registerCModuleLoader("SystemInfo", loadSystemInfoModule);
    registerCModuleLoader("batteryInfo", loadBatteryModule);
    registerCModuleLoader("volume", loadVolumeModule);
    registerCModuleLoader("soundPlayer", loadSoundModule);
    registerCModuleLoader("sound_player", loadSoundModule);
    registerCModuleLoader("audioPlayer", loadSoundModule);
    registerCModuleLoader("mediaPlayer", loadSoundModule);
    registerCModuleLoader("wifi", loadWifiModule);
    registerCModuleLoader("brightness", loadBrightnessModule);
    registerCModuleLoader("screen", loadBrightnessModule);
    registerCModuleLoader("ocr", loadOcrModule);
    registerCModuleLoader("scan", loadOcrModule);
    registerCModuleLoader("asr", loadAsrModule);
    registerCModuleLoader("voice", loadAsrModule);
    registerCModuleLoader("speech", loadAsrModule);
    registerCModuleLoader("recorder", loadAsrModule);
    registerCModuleLoader("ai", loadAiModule);
    registerCModuleLoader("aiModel", loadAiModule);

    for (const char *stub : {"bluetooth", "headSetInfo", "buttonEvent", "gsensor",
                             "logmanager", "ota", "uploadapplog", "dictpenHome",
                             "resource", "lte", "pin", "tel", "settings",
                             "textbook", "lookup_word", "streamTTS",
                             "userCenter", "usercenter"}) {
        registerCModuleLoader(stub, loadStubModule);
    }
#endif
}

bool isBuiltinSystemCModuleLoader(JQuickCModuleLoaderFn fn) {
    if (!fn) return false;
    if (fn == loadOpenFalconModule || fn == loadPmModule || fn == loadAmModule ||
        fn == loadFsModule || fn == loadPathModule || fn == loadStorageModule || fn == loadCryptoModule ||
        fn == loadZipModule || fn == loadSqlite3Module || fn == loadHttpModule ||
        fn == loadUpdaterModule || fn == loadServiceProxyModule || fn == loadServiceModule ||
        fn == loadImModule || fn == loadStubModule) {
        return true;
    }
#if defined(OF_WITH_BUILTIN_HW_JSAPIS)
    if (fn == loadGlobalModule || fn == loadSystemInfoModule || fn == loadBatteryModule ||
        fn == loadVolumeModule || fn == loadSoundModule || fn == loadWifiModule ||
        fn == loadBrightnessModule || fn == loadOcrModule || fn == loadAsrModule ||
        fn == loadAiModule) {
        return true;
    }
#endif
    return false;
}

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
            invoked += emitAidEventMap(ctx, "__of_ocr_evmap", ev, obj);
        }
        invoked += emitAidEventMap(ctx, "__of_global_evmap", "ocrStartChanged", obj);
    } else if (eventType == "scan_result" || eventType == "ocr_result") {
        for (const char *ev : {"scanResult", "ocrResultChanged", "ocrCompleteChanged",
                               "scanWordResultChanged", "result"}) {
            invoked += emitAidEventMap(ctx, "__of_ocr_evmap", ev, obj);
        }
        invoked += emitAidEventMap(ctx, "__of_global_evmap", "ocrResultChanged", obj);
    } else if (eventType == "asr_start") {
        for (const char *ev : {"asrStart", "asrStartChanged", "voiceStart", "start"}) {
            invoked += emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
        invoked += emitAidEventMap(ctx, "__of_global_evmap", "asrStartChanged", obj);
    } else if (eventType == "asr_level") {
        for (const char *ev : {"asrLevel", "level"}) {
            invoked += emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
    } else if (eventType == "asr_stop" || eventType == "asr_cancel") {
        for (const char *ev : {"asrStop", "asrStopChanged", "voiceStop", "stop"}) {
            invoked += emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
        invoked += emitAidEventMap(ctx, "__of_global_evmap", "asrStopChanged", obj);
    } else if (eventType == "asr_result") {
        for (const char *ev : {"asrResult", "asrResultChanged", "voiceResultChanged", "result"}) {
            invoked += emitAidEventMap(ctx, "__of_asr_evmap", ev, obj);
        }
        invoked += emitAidEventMap(ctx, "__of_global_evmap", "asrResultChanged", obj);
    } else if (eventType == "model_changed") {
        for (const char *ev : {"modelChanged", "change"}) {
            invoked += emitAidEventMap(ctx, "__of_ai_evmap", ev, obj);
        }
        invoked += emitAidEventMap(ctx, "__of_global_evmap", "aiModelChanged", obj);
    }

    JS_FreeValue(ctx, obj);
    if (invoked > 0) {
        JSContext *c1 = nullptr;
        while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &c1) > 0) {}
    }
    return invoked;
}
#endif // OF_WITH_BUILTIN_HW_JSAPIS

namespace {

JSValue js_of_service_ready(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    const char *cs = JS_ToCString(ctx, argv[0]);
    if (cs) {
        notifyServiceReady(cs);
        JS_FreeCString(ctx, cs);
    }
    return JS_UNDEFINED;
}

JSValue js_of_service_send_message(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_UNDEFINED;
    const char *sk = JS_ToCString(ctx, argv[0]);
    const char *tp = JS_ToCString(ctx, argv[1]);
    const char *pl = (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2]))
                         ? JS_ToCString(ctx, argv[2])
                         : nullptr;
    if (sk && tp) {
        deliverServiceMessage(sk, tp, pl ? pl : "");
    }
    if (pl) JS_FreeCString(ctx, pl);
    if (tp) JS_FreeCString(ctx, tp);
    if (sk) JS_FreeCString(ctx, sk);
    return JS_UNDEFINED;
}

JSValue js_of_service_command_reply(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_UNDEFINED;
    int32_t reqId = 0;
    int32_t code = 0;
    JS_ToInt32(ctx, &reqId, argv[0]);
    JS_ToInt32(ctx, &code, argv[1]);
    std::string resJson;
    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        const char *rs = JS_ToCString(ctx, argv[2]);
        if (rs) {
            resJson = rs;
            JS_FreeCString(ctx, rs);
        }
    }
    deliverServiceCommandReply(reqId, code, resJson);
    return JS_UNDEFINED;
}

JSValue js_of_service_has_connection(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    const char *sk = JS_ToCString(ctx, argv[0]);
    bool has = false;
    if (sk) {
        has = serviceHasConnection(sk);
        JS_FreeCString(ctx, sk);
    }
    return JS_NewBool(ctx, has);
}

JSValue js_of_service_finish(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    const char *sk = JS_ToCString(ctx, argv[0]);
    if (sk && sk[0]) {
        std::string key(sk);
        unregisterServiceKey(key);
        if (g_hooks.requestStopService) {
            g_hooks.requestStopService(key);
        }
    }
    if (sk) JS_FreeCString(ctx, sk);
    return JS_UNDEFINED;
}

JSValue js_of_service_set_persistent(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_UNDEFINED;
    const char *sk = JS_ToCString(ctx, argv[0]);
    bool persist = JS_ToBool(ctx, argv[1]) > 0;
    if (sk && sk[0]) {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        if (persist) serviceHub().persistentServices.insert(sk);
        else serviceHub().persistentServices.erase(sk);
    }
    if (sk) JS_FreeCString(ctx, sk);
    return JS_UNDEFINED;
}

struct ScopedServiceCallbackContext {
    JQuick::sp<JQuick::Looper> prevLooper;
    explicit ScopedServiceCallbackContext(JSContext *ctx)
        : prevLooper(JQuick::Looper::getMainLooper()) {
        if (ctx) {
            auto targetLooper = JQuick::getJSLooper(ctx);
            if (targetLooper.get()) {
                JQuick::Looper::setMainLooper(targetLooper);
            }
        }
    }
    ~ScopedServiceCallbackContext() {
        JQuick::Looper::setMainLooper(prevLooper);
    }
};

void drainContextPendingJobs(JSContext *ctx) {
    if (!ctx) return;
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!rt) return;
    JSContext *pctx = nullptr;
    while (JS_ExecutePendingJob(rt, &pctx) > 0) {}
}

} // namespace

void registerServiceRuntimeGlobals(JSContext *ctx) {
    if (!ctx) return;
    JSValue g = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, g, "__of_service_ready",
                      JS_NewCFunction(ctx, js_of_service_ready, "__of_service_ready", 1));
    JS_SetPropertyStr(ctx, g, "__of_service_send_message",
                      JS_NewCFunction(ctx, js_of_service_send_message, "__of_service_send_message", 3));
    JS_SetPropertyStr(ctx, g, "__of_service_command_reply",
                      JS_NewCFunction(ctx, js_of_service_command_reply, "__of_service_command_reply", 3));
    JS_SetPropertyStr(ctx, g, "__of_service_has_connection",
                      JS_NewCFunction(ctx, js_of_service_has_connection, "__of_service_has_connection", 1));
    JS_SetPropertyStr(ctx, g, "__of_service_finish",
                      JS_NewCFunction(ctx, js_of_service_finish, "__of_service_finish", 1));
    JS_SetPropertyStr(ctx, g, "__of_service_set_persistent",
                      JS_NewCFunction(ctx, js_of_service_set_persistent, "__of_service_set_persistent", 2));
    JS_FreeValue(ctx, g);
}

void notifyProxyConnectedById(uint64_t proxyId) {
    JSContext *ctx = nullptr;
    JSValue obj = JS_UNDEFINED;
    std::string serviceKey;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        auto it = serviceHub().proxies.find(proxyId);
        if (it == serviceHub().proxies.end() || it->second.connected) return;
        it->second.connected = true;
        ctx = it->second.ctx;
        obj = JS_DupValue(ctx, it->second.jsObj);
        serviceKey = it->second.serviceKey;
    }
    if (ctx && JS_IsObject(obj)) {
        {
            ScopedServiceCallbackContext scope(ctx);
            invokeJsCallbackVoid(ctx, obj, "onConnected");
            drainContextPendingJobs(ctx);
        }
        if (g_hooks.notifyServiceLinkState && !serviceKey.empty()) {
            g_hooks.notifyServiceLinkState(serviceKey, true);
        }
        JS_FreeValue(ctx, obj);
    }
}

struct SvcTargetSnap {
    JSContext *ctx = nullptr;
    JSRuntime *rt = nullptr;
    JSValue obj = JS_UNDEFINED;
};

void notifyServiceReady(const std::string &serviceKey) {
    if (serviceKey.empty()) return;
    std::vector<SvcTargetSnap> toConnect;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        serviceHub().readyServices.insert(serviceKey);
        for (auto &kv : serviceHub().proxies) {
            if (kv.second.serviceKey == serviceKey && !kv.second.connected && kv.second.ctx) {
                kv.second.connected = true;
                toConnect.push_back(SvcTargetSnap{
                    kv.second.ctx,
                    JS_GetRuntime(kv.second.ctx),
                    JS_DupValue(kv.second.ctx, kv.second.jsObj)
                });
            }
        }
    }
    bool connectedAny = false;
    for (auto &item : toConnect) {
        DomBridge *b = DomBridge::fromContext(item.ctx);
        if (!b) {
            if (QJS_IsLiveRuntime(item.rt)) JS_FreeValueRT(item.rt, item.obj);
            continue;
        }
        connectedAny = true;
        {
            ScopedServiceCallbackContext scope(item.ctx);
            invokeJsCallbackVoid(item.ctx, item.obj, "onConnected");
            drainContextPendingJobs(item.ctx);
        }
        JS_FreeValue(item.ctx, item.obj);
    }
    if (connectedAny && g_hooks.notifyServiceLinkState) {
        g_hooks.notifyServiceLinkState(serviceKey, true);
    }
}

static void deliverServiceMessageToProxyObj(JSContext *ctx,
                                            JSValue obj,
                                            const std::string &topic,
                                            const std::string &payloadJson) {
    ScopedServiceCallbackContext scope(ctx);
    JSValue map = JS_GetPropertyStr(ctx, obj, "_ofListeners");
    if (JS_IsObject(map)) {
        JSValue arr = JS_GetPropertyStr(ctx, map, topic.c_str());
        if (JS_IsArray(ctx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            std::vector<JSValue> fns;
            fns.reserve(len);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue item = JS_GetPropertyUint32(ctx, arr, i);
                JSValue fn = JS_GetPropertyStr(ctx, item, "fn");
                if (JS_IsFunction(ctx, fn)) fns.push_back(fn);
                else JS_FreeValue(ctx, fn);
                JS_FreeValue(ctx, item);
            }
            if (!fns.empty()) {
                JSValue payload = parseJsonOrString(ctx, payloadJson);
                for (JSValue fn : fns) {
                    JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &payload);
                    if (JS_IsException(r)) dumpQJSException(ctx);
                    JS_FreeValue(ctx, r);
                    JS_FreeValue(ctx, fn);
                }
                JS_FreeValue(ctx, payload);
                drainContextPendingJobs(ctx);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, map);
}

void deliverServiceMessage(const std::string &serviceKey, const std::string &topic,
                           const std::string &payloadJson) {
    if (serviceKey.empty() || topic.empty()) return;
    std::vector<SvcTargetSnap> targets;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        for (const auto &kv : serviceHub().proxies) {
            if (kv.second.connected && kv.second.serviceKey == serviceKey && kv.second.ctx) {
                targets.push_back(SvcTargetSnap{
                    kv.second.ctx,
                    JS_GetRuntime(kv.second.ctx),
                    JS_DupValue(kv.second.ctx, kv.second.jsObj)
                });
            }
        }
    }
    std::unordered_set<JSContext *> deferredCtxs;
    for (auto &t : targets) {
        JSContext *ctx = t.ctx;
        JSRuntime *rt = t.rt;
        JSValue obj = t.obj;
        DomBridge *b = DomBridge::fromContext(ctx);
        if (!b) {
            if (QJS_IsLiveRuntime(rt)) JS_FreeValueRT(rt, obj);
            continue;
        }
        if (!b->isForeground() && !b->hasActiveServices()) {
            JS_FreeValue(ctx, obj);
            if (deferredCtxs.insert(ctx).second) {
                std::lock_guard<std::mutex> lk(serviceHub().mtx);
                auto &q = serviceHub().deferredMsgs[ctx];
                const bool adjDup = !q.empty() &&
                                    q.back().serviceKey == serviceKey &&
                                    q.back().topic == topic &&
                                    q.back().payloadJson == payloadJson;
                if (!adjDup) {
                    if (q.size() >= 64) {
                        q.erase(q.begin());
                    }
                    q.push_back(DeferredSvcMsg{serviceKey, topic, payloadJson});
                }
            }
            continue;
        }
        deliverServiceMessageToProxyObj(ctx, obj, topic, payloadJson);
        JS_FreeValue(ctx, obj);
    }
}

void flushDeferredServiceMessagesForContext(JSContext *ctx) {
    if (!ctx) return;
    std::vector<DeferredSvcMsg> queue;
    std::vector<std::pair<std::string, JSValue>> proxiesForCtx;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        auto dit = serviceHub().deferredMsgs.find(ctx);
        if (dit == serviceHub().deferredMsgs.end() || dit->second.empty()) {
            if (dit != serviceHub().deferredMsgs.end()) serviceHub().deferredMsgs.erase(dit);
            return;
        }
        queue.swap(dit->second);
        serviceHub().deferredMsgs.erase(dit);
        for (const auto &kv : serviceHub().proxies) {
            if (kv.second.ctx == ctx && kv.second.connected) {
                proxiesForCtx.emplace_back(kv.second.serviceKey, JS_DupValue(ctx, kv.second.jsObj));
            }
        }
    }
    for (const auto &msg : queue) {
        for (const auto &p : proxiesForCtx) {
            if (p.first == msg.serviceKey) {
                deliverServiceMessageToProxyObj(ctx, p.second, msg.topic, msg.payloadJson);
            }
        }
    }
    for (auto &p : proxiesForCtx) {
        JS_FreeValue(ctx, p.second);
    }
}

void deliverServiceCommandReply(int32_t reqId, int32_t code, const std::string &resultJson) {
    JSContext *ctx = nullptr;
    JSValue cb = JS_UNDEFINED;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        auto it = serviceHub().pendingCmds.find(reqId);
        if (it == serviceHub().pendingCmds.end()) return;
        ctx = it->second.ctx;
        cb = it->second.cbFn;
        serviceHub().pendingCmds.erase(it);
    }
    if (ctx && JS_IsFunction(ctx, cb)) {
        ScopedServiceCallbackContext scope(ctx);
        JSValue args[2] = {JS_NewInt32(ctx, code), parseJsonOrString(ctx, resultJson)};
        JSValue r = JS_Call(ctx, cb, JS_UNDEFINED, 2, args);
        if (JS_IsException(r)) dumpQJSException(ctx);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        drainContextPendingJobs(ctx);
    }
    if (ctx) JS_FreeValue(ctx, cb);
}

bool serviceHasConnection(const std::string &serviceKey) {
    return countServiceConnections(serviceKey) > 0;
}

bool isServicePersistent(const std::string &serviceKey) {
    if (serviceKey.empty()) return false;
    std::lock_guard<std::mutex> lk(serviceHub().mtx);
    return serviceHub().persistentServices.count(serviceKey) > 0;
}

size_t countServiceConnections(const std::string &serviceKey) {
    if (serviceKey.empty()) return 0;
    std::lock_guard<std::mutex> lk(serviceHub().mtx);
    size_t n = 0;
    for (const auto &kv : serviceHub().proxies) {
        if (kv.second.connected && kv.second.serviceKey == serviceKey) ++n;
    }
    return n;
}

size_t countDeferredServiceMessages(JSContext *ctx) {
    if (!ctx) return 0;
    std::lock_guard<std::mutex> lk(serviceHub().mtx);
    auto it = serviceHub().deferredMsgs.find(ctx);
    return (it != serviceHub().deferredMsgs.end()) ? it->second.size() : 0;
}

size_t countPendingServiceCommands() {
    std::lock_guard<std::mutex> lk(serviceHub().mtx);
    return serviceHub().pendingCmds.size();
}

void unregisterServiceKey(const std::string &serviceKey) {
    if (serviceKey.empty()) return;
    std::vector<SvcTargetSnap> dropped;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        serviceHub().readyServices.erase(serviceKey);
        serviceHub().persistentServices.erase(serviceKey);
        for (auto &kv : serviceHub().proxies) {
            if (kv.second.serviceKey == serviceKey && kv.second.connected && kv.second.ctx) {
                kv.second.connected = false;
                dropped.push_back(SvcTargetSnap{
                    kv.second.ctx,
                    JS_GetRuntime(kv.second.ctx),
                    JS_DupValue(kv.second.ctx, kv.second.jsObj)
                });
            }
        }
    }
    for (auto &d : dropped) {
        DomBridge *b = DomBridge::fromContext(d.ctx);
        if (!b) {
            if (QJS_IsLiveRuntime(d.rt)) JS_FreeValueRT(d.rt, d.obj);
            continue;
        }
        {
            ScopedServiceCallbackContext scope(d.ctx);
            invokeJsCallbackVoid(d.ctx, d.obj, "onDisconnected");
            drainContextPendingJobs(d.ctx);
        }
        JS_FreeValue(d.ctx, d.obj);
    }
}

void cleanupServiceProxiesForContext(JSContext *ctx) {
    if (!ctx) return;
    std::vector<JSValue> toFree;
    std::vector<std::string> maybeDisconnectedKeys;
    {
        std::lock_guard<std::mutex> lk(serviceHub().mtx);
        serviceHub().deferredMsgs.erase(ctx);
        for (auto it = serviceHub().proxies.begin(); it != serviceHub().proxies.end(); ) {
            if (it->second.ctx == ctx) {
                if (it->second.connected && !it->second.serviceKey.empty()) {
                    maybeDisconnectedKeys.push_back(it->second.serviceKey);
                }
                toFree.push_back(it->second.jsObj);
                it = serviceHub().proxies.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = serviceHub().pendingCmds.begin(); it != serviceHub().pendingCmds.end(); ) {
            if (it->second.ctx == ctx) {
                toFree.push_back(it->second.cbFn);
                it = serviceHub().pendingCmds.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (JSValue v : toFree) {
        JS_FreeValue(ctx, v);
    }
    if (g_hooks.notifyServiceLinkState) {
        for (const std::string &sk : maybeDisconnectedKeys) {
            if (!serviceHasConnection(sk)) {
                g_hooks.notifyServiceLinkState(sk, false);
            }
        }
    }
}

size_t countJsPackageListeners(JSContext *ctx) {
    if (!ctx) return 0;
    size_t count = 0;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
    if (JS_IsObject(map)) {
        JSValue arr = JS_GetPropertyStr(ctx, map, "package");
        if (JS_IsArray(ctx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                if (JS_IsFunction(ctx, fn)) ++count;
                JS_FreeValue(ctx, fn);
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);
    return count;
}

int dispatchStockPackageEventToJs(JSContext *ctx,
                                  JQuick::ObserverType type,
                                  const JQuick::PackageInfo &info) {
    if (!ctx) return 0;
    std::vector<JSValue> listeners;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_global_evmap");
    if (JS_IsObject(map)) {
        JSValue arr = JS_GetPropertyStr(ctx, map, "package");
        if (JS_IsArray(ctx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            listeners.reserve(len);
            for (uint32_t i = 0; i < len; ++i) {
                JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                if (JS_IsFunction(ctx, fn)) {
                    listeners.push_back(fn);
                } else {
                    JS_FreeValue(ctx, fn);
                }
            }
        }
        JS_FreeValue(ctx, arr);
    }
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    if (listeners.empty()) return 0;

    const char *typeStr = "updated";
    if (type == JQuick::OBS_INSTALLED) typeStr = "installed";
    else if (type == JQuick::OBS_REMOVED) typeStr = "removed";

    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, typeStr));
    JS_SetPropertyStr(ctx, ev, "info", serializeStockPkgToJs(ctx, info));

    for (JSValue fn : listeners) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &ev);
        if (JS_IsException(r)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, fn);
    }
    JS_FreeValue(ctx, ev);
    return static_cast<int>(listeners.size());
}

int dispatchBroadcastToJs(JSContext *ctx,
                          const std::string &senderAppId,
                          const std::string &action,
                          const std::string &payloadJson) {
    if (!ctx || action.empty()) return 0;
    std::vector<JSValue> listeners;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue map = JS_GetPropertyStr(ctx, global, "__of_broadcast_evmap");
    if (JS_IsObject(map)) {
        auto collectKey = [&](const char *key) {
            JSValue arr = JS_GetPropertyStr(ctx, map, key);
            if (JS_IsArray(ctx, arr)) {
                uint32_t len = 0;
                JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                JS_ToUint32(ctx, &len, lv);
                JS_FreeValue(ctx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
                    if (JS_IsFunction(ctx, fn)) {
                        listeners.push_back(fn);
                    } else {
                        JS_FreeValue(ctx, fn);
                    }
                }
            }
            JS_FreeValue(ctx, arr);
        };
        collectKey(action.c_str());
        if (action != "*") collectKey("*");
    }
    JS_FreeValue(ctx, map);
    JS_FreeValue(ctx, global);

    if (listeners.empty()) return 0;

    JSValue payload = JS_NULL;
    if (!payloadJson.empty()) {
        JSValue parsed = JS_ParseJSON(ctx, payloadJson.data(), payloadJson.size(), "<broadcast>");
        if (JS_IsException(parsed)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            payload = JS_NewStringLen(ctx, payloadJson.data(), payloadJson.size());
        } else {
            payload = parsed;
        }
    }

    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "action", JS_NewString(ctx, action.c_str()));
    JS_SetPropertyStr(ctx, ev, "senderAppId", JS_NewString(ctx, senderAppId.c_str()));
    JS_SetPropertyStr(ctx, ev, "payload", payload);
    JS_SetPropertyStr(ctx, ev, "timestampMs", JS_NewInt64(ctx, nowMs));

    for (JSValue fn : listeners) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &ev);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, fn);
    }
    JS_FreeValue(ctx, ev);
    return static_cast<int>(listeners.size());
}

int dispatchIntentToJs(JSContext *ctx, const std::string &intentJson) {
    if (!ctx || intentJson.empty()) return 0;
    std::vector<JSValue> listeners;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue arr = JS_GetPropertyStr(ctx, global, "__of_intent_listeners");
    if (JS_IsArray(ctx, arr)) {
        uint32_t len = 0;
        JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
        JS_ToUint32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (uint32_t i = 0; i < len; ++i) {
            JSValue fn = JS_GetPropertyUint32(ctx, arr, i);
            if (JS_IsFunction(ctx, fn)) {
                listeners.push_back(fn);
            } else {
                JS_FreeValue(ctx, fn);
            }
        }
    }
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, global);

    if (listeners.empty()) return 0;

    std::string appId = JQuick::getAppid(ctx);
    IntentPayloadSpec consumed;
    (void)IntentBroker::instance().peekOrConsumePendingIntent(appId, true, consumed);

    JSValue ev = parseIntentJsonValue(ctx, intentJson, JS_NewObject(ctx));
    for (JSValue fn : listeners) {
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &ev);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, fn);
    }
    JS_FreeValue(ctx, ev);
    return static_cast<int>(listeners.size());
}

void resolveIntentPromiseTicket(int64_t ticket, const std::string &resultJson) {
    if (ticket <= 0) return;
    PendingIntentPromiseEntry entry;
    {
        std::lock_guard<std::mutex> lk(g_intentPromiseMtx);
        auto it = g_intentPromises.find(ticket);
        if (it == g_intentPromises.end()) return;
        entry = it->second;
        g_intentPromises.erase(it);
    }
    if (!entry.ctx) return;
    JSValue resObj = parseIntentJsonValue(entry.ctx, resultJson, JS_NewObject(entry.ctx));
    JSValue r = JS_Call(entry.ctx, entry.resolveFn, JS_UNDEFINED, 1, &resObj);
    if (JS_IsException(r)) {
        JS_FreeValue(entry.ctx, JS_GetException(entry.ctx));
    }
    JS_FreeValue(entry.ctx, r);
    JS_FreeValue(entry.ctx, resObj);
    JS_FreeValue(entry.ctx, entry.resolveFn);
}

void cleanupPendingIntentPromisesForContext(JSContext *ctx) {
    if (!ctx) return;
    std::vector<JSValue> toFree;
    {
        std::lock_guard<std::mutex> lk(g_intentPromiseMtx);
        for (auto it = g_intentPromises.begin(); it != g_intentPromises.end(); ) {
            if (it->second.ctx == ctx) {
                toFree.push_back(it->second.resolveFn);
                it = g_intentPromises.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (JSValue fn : toFree) {
        JS_FreeValue(ctx, fn);
    }
}

void closeWebSocketsForApp(const std::string &appId) {
    if (appId.empty()) return;
    std::vector<std::shared_ptr<WsSessionState>> matched;
    {
        std::lock_guard<std::mutex> lk(g_wsRegistryMtx);
        for (auto &kv : g_wsRegistry) {
            if (kv.second && kv.second->appId == appId) {
                kv.second->stopRequested.store(true, std::memory_order_release);
                kv.second->readyState.store(2, std::memory_order_release);
                matched.push_back(kv.second);
            }
        }
    }
    for (auto &st : matched) {
        std::lock_guard<std::mutex> clk(st->cbMtx);
        st->ctx = nullptr;
        st->looper = nullptr;
    }
}

} // namespace openfalcon

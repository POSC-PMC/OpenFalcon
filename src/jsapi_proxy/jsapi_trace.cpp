// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace JQuick {

std::atomic<uint8_t> g_jsapiTraceFlags{0};

namespace {

constexpr uint8_t kFlagRecord = 1u;
constexpr uint8_t kFlagReplay = 2u;

struct ReplayQueue {
    std::vector<std::string> items;
    size_t cursor = 0;

    bool popOrRepeatLast(std::string &out) {
        if (items.empty()) return false;
        if (cursor < items.size()) {
            out = items[cursor++];
        } else {
            out = items.back();
        }
        return true;
    }
};

std::mutex g_traceMutex;
std::string g_recordPath;
std::string g_replayPath;
FILE *g_recordFp = nullptr;
uint64_t g_nextSeq = 1;
uint64_t g_recordedEvents = 0;
uint64_t g_loadedReplayEvents = 0;
uint64_t g_replayedSyncHits = 0;
uint64_t g_replayedAsyncHits = 0;

std::map<uint32_t, std::pair<std::string, std::string>> g_pendingAsyncMeta;
std::map<std::pair<std::string, std::string>, ReplayQueue> g_syncReplayByModMember;
std::map<std::string, ReplayQueue> g_syncReplayByMember;
std::map<std::pair<std::string, std::string>, ReplayQueue> g_asyncReplayByModMember;
std::map<std::string, ReplayQueue> g_asyncReplayByMember;

int64_t traceNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string jsonEscapeTrace(const std::string &s) {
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

std::string serializeJsValToJson(JSContext *ctx, JSValueConst v) {
    if (!ctx || JS_IsUndefined(v) || JS_IsNull(v)) return "null";
    if (JS_IsBool(v)) return JS_ToBool(ctx, v) ? "true" : "false";
    if (JS_IsFunction(ctx, v)) return "\"[Function]\"";
    if (JS_IsException(v)) return "\"[Exception]\"";

    // Preserve any existing pending exception on ctx
    JSValue savedExc = JS_HasException(ctx) ? JS_GetException(ctx) : JS_UNDEFINED;
    JSValue jstr = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    std::string out = "null";
    if (!JS_IsException(jstr) && JS_IsString(jstr)) {
        const char *cs = JS_ToCString(ctx, jstr);
        if (cs) {
            out = cs;
            JS_FreeCString(ctx, cs);
        }
    } else {
        if (JS_IsException(jstr)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        const char *fb = JS_ToCString(ctx, v);
        if (fb) {
            out = "\"" + jsonEscapeTrace(fb) + "\"";
            JS_FreeCString(ctx, fb);
        } else if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    JS_FreeValue(ctx, jstr);
    if (!JS_IsUndefined(savedExc)) {
        JS_Throw(ctx, savedExc);
    }
    if (out.size() > 16384) {
        out = "\"" + jsonEscapeTrace(out.substr(0, 4096)) + "...(truncated)\"";
    }
    return out;
}

std::string serializeArgArrayJson(JSContext *ctx, int argc, JSValueConst *argv) {
    std::string out = "[";
    for (int i = 0; i < argc; ++i) {
        if (i > 0) out += ",";
        out += serializeJsValToJson(ctx, argv[i]);
    }
    out += "]";
    return out;
}

void writeTraceLineLocked(const std::string &jsonLine) {
    if (!g_recordFp) return;
    std::fwrite(jsonLine.data(), 1, jsonLine.size(), g_recordFp);
    std::fputc('\n', g_recordFp);
    std::fflush(g_recordFp);
    ++g_recordedEvents;
}

std::string getObjStrProp(JSContext *ctx, JSValueConst obj, const char *prop) {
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

std::string getObjSubJson(JSContext *ctx, JSValueConst obj, const char *prop, bool &present) {
    JSValue v = JS_GetPropertyStr(ctx, obj, prop);
    if (JS_IsUndefined(v)) {
        present = false;
        JS_FreeValue(ctx, v);
        return {};
    }
    present = true;
    std::string out;
    if (JS_IsString(v) && std::strcmp(prop, "payload") == 0) {
        // Async callback payloads may be stored either as parsed JSON object or raw JSON string
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            out = s;
            JS_FreeCString(ctx, s);
        }
    } else {
        out = serializeJsValToJson(ctx, v);
    }
    JS_FreeValue(ctx, v);
    return out;
}

} // namespace

void initJsapiTraceFromEnv() {
    if (const char *recEnv = std::getenv("OPENFALCON_TRACE_JSAPI")) {
        if (recEnv[0]) {
            startJsapiRecord(recEnv);
        }
    }
    if (const char *repEnv = std::getenv("OPENFALCON_REPLAY_JSAPI")) {
        if (repEnv[0]) {
            std::string err;
            if (!startJsapiReplay(nullptr, repEnv, err)) {
                std::fprintf(stderr, "[OpenFalcon] OPENFALCON_REPLAY_JSAPI load failed (%s): %s\n",
                             repEnv, err.c_str());
            }
        }
    }
}

bool startJsapiRecord(const std::string &jsonlPath) {
    if (jsonlPath.empty()) return false;
    std::lock_guard<std::mutex> lk(g_traceMutex);
    if (g_recordFp) {
        std::fclose(g_recordFp);
        g_recordFp = nullptr;
    }
    g_recordFp = std::fopen(jsonlPath.c_str(), "ab");
    if (!g_recordFp) {
        std::fprintf(stderr, "[OpenFalcon] Failed to open JSAPI trace file for writing: %s\n",
                     jsonlPath.c_str());
        return false;
    }
    g_recordPath = jsonlPath;
    uint8_t cur = g_jsapiTraceFlags.load(std::memory_order_relaxed);
    g_jsapiTraceFlags.store(cur | kFlagRecord, std::memory_order_release);
    std::fprintf(stderr, "[OpenFalcon] JSAPI flight recorder active -> %s\n", jsonlPath.c_str());
    return true;
}

bool startJsapiReplay(JSContext *parseCtx, const std::string &jsonlPath, std::string &outErr) {
    std::ifstream ifs(jsonlPath);
    if (!ifs.is_open()) {
        outErr = "cannot open replay file: " + jsonlPath;
        return false;
    }

    JSRuntime *ownedRt = nullptr;
    JSContext *ctx = parseCtx;
    if (!ctx) {
        ownedRt = JS_NewRuntime();
        if (!ownedRt) {
            outErr = "JS_NewRuntime failed";
            return false;
        }
        ctx = JS_NewContext(ownedRt);
        if (!ctx) {
            JS_FreeRuntime(ownedRt);
            outErr = "JS_NewContext failed";
            return false;
        }
    }

    std::map<std::pair<std::string, std::string>, ReplayQueue> syncByMM;
    std::map<std::string, ReplayQueue> syncByM;
    std::map<std::pair<std::string, std::string>, ReplayQueue> asyncByMM;
    std::map<std::string, ReplayQueue> asyncByM;
    std::map<uint32_t, std::pair<std::string, std::string>> cbIdToMeta;
    uint64_t loaded = 0;

    std::string line;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        JSValue obj = JS_ParseJSON(ctx, line.c_str(), line.size(), "<trace_jsonl>");
        if (JS_IsException(obj)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            continue;
        }
        if (JS_IsObject(obj)) {
            std::string kind = getObjStrProp(ctx, obj, "kind");
            std::string mod = getObjStrProp(ctx, obj, "module");
            std::string mem = getObjStrProp(ctx, obj, "member");
            int32_t cbId = 0;
            JSValue cbVal = JS_GetPropertyStr(ctx, obj, "cbId");
            if (JS_IsNumber(cbVal)) JS_ToInt32(ctx, &cbId, cbVal);
            JS_FreeValue(ctx, cbVal);

            if (kind == "sync" && !mem.empty()) {
                bool hasRet = false;
                std::string retJson = getObjSubJson(ctx, obj, "ret", hasRet);
                if (hasRet) {
                    if (!mod.empty()) syncByMM[{mod, mem}].items.push_back(retJson);
                    syncByM[mem].items.push_back(retJson);
                    ++loaded;
                }
            } else if (kind == "async_call" && cbId > 0 && !mem.empty()) {
                cbIdToMeta[static_cast<uint32_t>(cbId)] = {mod, mem};
            } else if (kind == "async_cb") {
                if (mem.empty() && cbId > 0) {
                    auto mit = cbIdToMeta.find(static_cast<uint32_t>(cbId));
                    if (mit != cbIdToMeta.end()) {
                        mod = mit->second.first;
                        mem = mit->second.second;
                    }
                }
                bool hasPayload = false;
                std::string payload = getObjSubJson(ctx, obj, "payload", hasPayload);
                if (hasPayload && !mem.empty()) {
                    if (!mod.empty()) asyncByMM[{mod, mem}].items.push_back(payload);
                    asyncByM[mem].items.push_back(payload);
                    ++loaded;
                }
            }
        }
        JS_FreeValue(ctx, obj);
    }

    if (ownedRt) {
        JS_FreeContext(ctx);
        JS_FreeRuntime(ownedRt);
    }

    {
        std::lock_guard<std::mutex> lk(g_traceMutex);
        g_replayPath = jsonlPath;
        g_syncReplayByModMember = std::move(syncByMM);
        g_syncReplayByMember = std::move(syncByM);
        g_asyncReplayByModMember = std::move(asyncByMM);
        g_asyncReplayByMember = std::move(asyncByM);
        g_loadedReplayEvents = loaded;
        g_replayedSyncHits = 0;
        g_replayedAsyncHits = 0;
        uint8_t cur = g_jsapiTraceFlags.load(std::memory_order_relaxed);
        g_jsapiTraceFlags.store(cur | kFlagReplay, std::memory_order_release);
    }
    std::fprintf(stderr, "[OpenFalcon] JSAPI replay active <- %s (%llu responses loaded)\n",
                 jsonlPath.c_str(), static_cast<unsigned long long>(loaded));
    return true;
}

void stopJsapiTrace() {
    std::lock_guard<std::mutex> lk(g_traceMutex);
    g_jsapiTraceFlags.store(0, std::memory_order_release);
    if (g_recordFp) {
        std::fclose(g_recordFp);
        g_recordFp = nullptr;
    }
    g_recordPath.clear();
    g_replayPath.clear();
    g_syncReplayByModMember.clear();
    g_syncReplayByMember.clear();
    g_asyncReplayByModMember.clear();
    g_asyncReplayByMember.clear();
    g_pendingAsyncMeta.clear();
}

std::string exportJsapiTraceStatusJson() {
    std::lock_guard<std::mutex> lk(g_traceMutex);
    uint8_t flags = g_jsapiTraceFlags.load(std::memory_order_relaxed);
    bool rec = (flags & kFlagRecord) != 0;
    bool rep = (flags & kFlagReplay) != 0;
    std::string out = "{\"ret\":0,\"code\":0";
    out += ",\"recording\":" + std::string(rec ? "true" : "false");
    out += ",\"replaying\":" + std::string(rep ? "true" : "false");
    out += ",\"recordPath\":\"" + jsonEscapeTrace(g_recordPath) + "\"";
    out += ",\"replayPath\":\"" + jsonEscapeTrace(g_replayPath) + "\"";
    out += ",\"recordedEvents\":" + std::to_string(g_recordedEvents);
    out += ",\"loadedReplayResponses\":" + std::to_string(g_loadedReplayEvents);
    out += ",\"replayedSyncHits\":" + std::to_string(g_replayedSyncHits);
    out += ",\"replayedAsyncHits\":" + std::to_string(g_replayedAsyncHits);
    out += "}";
    return out;
}

void recordJsapiSyncCall(JSContext *ctx, const char *modName, const char *memberName,
                         bool isSetter, int argc, JSValueConst *argv, JSValueConst retVal) {
    if (!isJsapiRecordActive() || !memberName) return;
    std::string app = getAppid(ctx);
    std::string argsJson = serializeArgArrayJson(ctx, argc, argv);
    std::string retJson = serializeJsValToJson(ctx, retVal);
    int64_t ts = traceNowMs();

    std::lock_guard<std::mutex> lk(g_traceMutex);
    if (!g_recordFp) return;
    uint64_t seq = g_nextSeq++;
    std::string line = "{\"seq\":" + std::to_string(seq) +
                       ",\"tsMs\":" + std::to_string(ts) +
                       ",\"kind\":\"sync\"" +
                       ",\"app\":\"" + jsonEscapeTrace(app) + "\"" +
                       ",\"module\":\"" + jsonEscapeTrace(modName ? modName : "") + "\"" +
                       ",\"member\":\"" + jsonEscapeTrace(memberName) + "\"" +
                       ",\"isSetter\":" + (isSetter ? "true" : "false") +
                       ",\"args\":" + argsJson +
                       ",\"ret\":" + retJson + "}";
    writeTraceLineLocked(line);
}

bool tryReplayJsapiSyncCall(JSContext *ctx, const char *modName, const char *memberName,
                            int /*argc*/, JSValueConst * /*argv*/, JSValue &outRet) {
    if (!isJsapiReplayActive() || !ctx || !memberName) return false;
    std::string mod(modName ? modName : "");
    std::string mem(memberName);
    std::string retJson;
    {
        std::lock_guard<std::mutex> lk(g_traceMutex);
        bool found = false;
        if (!mod.empty()) {
            auto it = g_syncReplayByModMember.find({mod, mem});
            if (it != g_syncReplayByModMember.end()) {
                found = it->second.popOrRepeatLast(retJson);
            }
        }
        if (!found) {
            auto mit = g_syncReplayByMember.find(mem);
            if (mit != g_syncReplayByMember.end()) {
                found = mit->second.popOrRepeatLast(retJson);
            }
        }
        if (!found) return false;
        ++g_replayedSyncHits;
    }
    if (retJson == "null") {
        outRet = JS_NULL;
        return true;
    }
    JSValue parsed = JS_ParseJSON(ctx, retJson.c_str(), retJson.size(), "<replay_sync>");
    if (JS_IsException(parsed)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        outRet = JS_NewStringLen(ctx, retJson.data(), retJson.size());
    } else {
        outRet = parsed;
    }
    return true;
}

void recordJsapiAsyncCall(JSContext *ctx, const char *modName, const char *memberName,
                          uint32_t cbId, const std::string &paramsJson) {
    if (!isJsapiRecordActive() || !memberName) return;
    std::string app = getAppid(ctx);
    std::string mod(modName ? modName : "");
    std::string mem(memberName);
    int64_t ts = traceNowMs();

    std::lock_guard<std::mutex> lk(g_traceMutex);
    if (cbId > 0) {
        g_pendingAsyncMeta[cbId] = {mod, mem};
    }
    if (!g_recordFp) return;
    uint64_t seq = g_nextSeq++;
    std::string safeParams = paramsJson.empty() ? "{}" : paramsJson;
    std::string line = "{\"seq\":" + std::to_string(seq) +
                       ",\"tsMs\":" + std::to_string(ts) +
                       ",\"kind\":\"async_call\"" +
                       ",\"app\":\"" + jsonEscapeTrace(app) + "\"" +
                       ",\"module\":\"" + jsonEscapeTrace(mod) + "\"" +
                       ",\"member\":\"" + jsonEscapeTrace(mem) + "\"" +
                       ",\"cbId\":" + std::to_string(cbId) +
                       ",\"params\":" + safeParams + "}";
    writeTraceLineLocked(line);
}

void recordJsapiAsyncCallback(JSContext *ctx, uint32_t cbId, const std::string &payloadJson) {
    if (!isJsapiRecordActive()) return;
    std::string app = getAppid(ctx);
    int64_t ts = traceNowMs();

    std::lock_guard<std::mutex> lk(g_traceMutex);
    std::string mod, mem;
    auto it = g_pendingAsyncMeta.find(cbId);
    if (it != g_pendingAsyncMeta.end()) {
        mod = it->second.first;
        mem = it->second.second;
        g_pendingAsyncMeta.erase(it);
    }
    if (!g_recordFp) return;
    uint64_t seq = g_nextSeq++;
    std::string line = "{\"seq\":" + std::to_string(seq) +
                       ",\"tsMs\":" + std::to_string(ts) +
                       ",\"kind\":\"async_cb\"" +
                       ",\"app\":\"" + jsonEscapeTrace(app) + "\"" +
                       ",\"module\":\"" + jsonEscapeTrace(mod) + "\"" +
                       ",\"member\":\"" + jsonEscapeTrace(mem) + "\"" +
                       ",\"cbId\":" + std::to_string(cbId) +
                       ",\"payload\":\"" + jsonEscapeTrace(payloadJson) + "\"}";
    writeTraceLineLocked(line);
}

bool tryReplayJsapiAsyncCall(const char *modName, const char *memberName,
                             std::string &outPayloadJson) {
    if (!isJsapiReplayActive() || !memberName) return false;
    std::string mod(modName ? modName : "");
    std::string mem(memberName);
    std::lock_guard<std::mutex> lk(g_traceMutex);
    bool found = false;
    if (!mod.empty()) {
        auto it = g_asyncReplayByModMember.find({mod, mem});
        if (it != g_asyncReplayByModMember.end()) {
            found = it->second.popOrRepeatLast(outPayloadJson);
        }
    }
    if (!found) {
        auto mit = g_asyncReplayByMember.find(mem);
        if (mit != g_asyncReplayByMember.end()) {
            found = mit->second.popOrRepeatLast(outPayloadJson);
        }
    }
    if (found) ++g_replayedAsyncHits;
    return found;
}

void recordJsapiSignalEvent(JSContext *ctx, const char *kind, const char *modName,
                            const char *sigName, int argc, JSValueConst *argv) {
    if (!isJsapiRecordActive() || !kind || !sigName) return;
    std::string app = getAppid(ctx);
    std::string argsJson = serializeArgArrayJson(ctx, argc, argv);
    int64_t ts = traceNowMs();

    std::lock_guard<std::mutex> lk(g_traceMutex);
    if (!g_recordFp) return;
    uint64_t seq = g_nextSeq++;
    std::string line = "{\"seq\":" + std::to_string(seq) +
                       ",\"tsMs\":" + std::to_string(ts) +
                       ",\"kind\":\"" + jsonEscapeTrace(kind) + "\"" +
                       ",\"app\":\"" + jsonEscapeTrace(app) + "\"" +
                       ",\"module\":\"" + jsonEscapeTrace(modName ? modName : "") + "\"" +
                       ",\"signal\":\"" + jsonEscapeTrace(sigName) + "\"" +
                       ",\"args\":" + argsJson + "}";
    writeTraceLineLocked(line);
}

} // namespace JQuick

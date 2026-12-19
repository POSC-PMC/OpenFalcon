// SPDX-License-Identifier: MIT
#include "openfalcon/compat_audit.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/host_audio_mixer.h"
#include "openfalcon/mpv_addon_runner.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/richtext.h"
#include "openfalcon/system_jsapis.h"
#include "jsfm_bootstrap.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace openfalcon {

namespace {

int64_t bridgeMonotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

std::mutex g_bridgeRegistryMutex;
std::unordered_map<JSContext *, DomBridge *> g_bridgeRegistry;
std::unordered_map<JSRuntime *, DomBridge *> g_runtimeBridgeRegistry;
std::atomic<uint64_t> g_nextDomBridgeContextGen{1};
JSClassID g_domNodeGcClassId = 0;

DomBridge *lookupBridgeByRuntime(JSRuntime *rt);

// Bounded always-on JS error & unhandled Promise rejection ring (safe across runtime teardown: no JSValue stored)
struct JsErrorDiagEntry {
    int64_t tsMs = 0;
    uint64_t seq = 0;
    uint64_t count = 1;
    std::string appId;
    std::string source;
    std::string message;
};

struct PendingUnhandledRejection {
    uintptr_t rtPtr = 0;
    uintptr_t promisePtr = 0;
    std::string appId;
    std::string summary;
};

struct JsErrorDiagState {
    std::mutex mtx;
    uint64_t nextSeq = 1;
    std::deque<JsErrorDiagEntry> entries;
    std::vector<PendingUnhandledRejection> pending;
};

JsErrorDiagState &jsErrorDiagState() {
    static JsErrorDiagState st;
    return st;
}

std::string clipDiagStr(const std::string &s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    return s.substr(0, maxBytes) + "...";
}

std::string formatJsValueAndStack(JSContext *ctx, JSValueConst val) {
    if (!ctx) return "(null ctx)";
    std::string msg;
    const char *cs = JS_ToCString(ctx, val);
    if (cs) {
        msg = cs;
        JS_FreeCString(ctx, cs);
    }
    if (JS_IsObject(val)) {
        JSValue stackVal = JS_GetPropertyStr(ctx, val, "stack");
        if (!JS_IsUndefined(stackVal) && !JS_IsNull(stackVal) && !JS_IsException(stackVal)) {
            const char *ss = JS_ToCString(ctx, stackVal);
            if (ss && ss[0]) {
                if (!msg.empty()) msg += " | ";
                msg += ss;
            }
            if (ss) JS_FreeCString(ctx, ss);
        } else if (JS_IsException(stackVal)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, stackVal);
    }
    if (msg.empty()) msg = "(unknown error)";
    return clipDiagStr(msg, 768);
}

void hostPromiseRejectionTracker(JSContext *ctx,
                                 JSValueConst promise,
                                 JSValueConst reason,
                                 JS_BOOL is_handled,
                                 void * /*opaque*/) {
    if (!ctx) return;
    JSRuntime *rt = JS_GetRuntime(ctx);
    const uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt);
    const uintptr_t promPtr = reinterpret_cast<uintptr_t>(JS_VALUE_GET_PTR(promise));

    if (is_handled) {
        auto &st = jsErrorDiagState();
        std::lock_guard<std::mutex> lk(st.mtx);
        st.pending.erase(
            std::remove_if(st.pending.begin(), st.pending.end(),
                           [&](const PendingUnhandledRejection &p) {
                               return p.rtPtr == rtPtr && p.promisePtr == promPtr;
                           }),
            st.pending.end());
        return;
    }

    DomBridge *bridge = DomBridge::fromContext(ctx);
    std::string appId = bridge ? bridge->appId() : std::string();
    if (appId.empty()) {
        if (DomBridge *rbr = lookupBridgeByRuntime(rt)) {
            appId = rbr->appId();
        }
    }
    std::string summary = formatJsValueAndStack(ctx, reason);
    if (summary.find("InternalError:") != std::string::npos) {
        recordJsErrorDiagnostic(appId, "vm_internal_error", summary);
    }

    auto &st = jsErrorDiagState();
    std::lock_guard<std::mutex> lk(st.mtx);
    for (auto &p : st.pending) {
        if (p.rtPtr == rtPtr && p.promisePtr == promPtr) {
            p.appId = std::move(appId);
            p.summary = std::move(summary);
            return;
        }
    }
    if (st.pending.size() >= 64) {
        st.pending.erase(st.pending.begin());
    }
    st.pending.push_back(PendingUnhandledRejection{rtPtr, promPtr, std::move(appId), std::move(summary)});
}

void registerBridgeContext(JSContext *ctx, DomBridge *bridge) {
    if (!ctx) return;
    JSRuntime *rt = JS_GetRuntime(ctx);
    {
        std::lock_guard<std::mutex> lk(g_bridgeRegistryMutex);
        g_bridgeRegistry[ctx] = bridge;
        if (rt) {
            g_runtimeBridgeRegistry[rt] = bridge;
        }
    }
    if (rt) {
        JS_SetHostPromiseRejectionTracker(rt, hostPromiseRejectionTracker, nullptr);
    }
}

void unregisterBridgeContext(JSContext *ctx, DomBridge *bridge) {
    if (!ctx) return;
    JSRuntime *rt = JS_GetRuntime(ctx);
    {
        std::lock_guard<std::mutex> lk(g_bridgeRegistryMutex);
        auto it = g_bridgeRegistry.find(ctx);
        if (it != g_bridgeRegistry.end() && it->second == bridge) {
            g_bridgeRegistry.erase(it);
        }
        if (rt) {
            auto rit = g_runtimeBridgeRegistry.find(rt);
            if (rit != g_runtimeBridgeRegistry.end() && rit->second == bridge) {
                g_runtimeBridgeRegistry.erase(rit);
            }
        }
    }
    if (rt) {
        const uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt);
        auto &st = jsErrorDiagState();
        std::lock_guard<std::mutex> lk(st.mtx);
        st.pending.erase(
            std::remove_if(st.pending.begin(), st.pending.end(),
                           [&](const PendingUnhandledRejection &p) {
                               return p.rtPtr == rtPtr;
                           }),
            st.pending.end());
    }
}

DomBridge *lookupBridgeByRuntime(JSRuntime *rt) {
    if (!rt) return nullptr;
    std::lock_guard<std::mutex> lk(g_bridgeRegistryMutex);
    auto it = g_runtimeBridgeRegistry.find(rt);
    return (it != g_runtimeBridgeRegistry.end()) ? it->second : nullptr;
}

void domNodeGcFinalizer(JSRuntime *rt, JSValue val) {
    if (!rt || g_domNodeGcClassId == 0) return;
    intptr_t nid = reinterpret_cast<intptr_t>(JS_GetOpaque(val, g_domNodeGcClassId));
    if (nid <= 0) return;
    if (DomBridge *bridge = lookupBridgeByRuntime(rt)) {
        DomNode *n = bridge->getNode(static_cast<int>(nid));
        if (n && bridge->activeRoot() != n) {
            bridge->destroySingleNode(static_cast<int>(nid));
        }
    }
}

const JSClassDef kDomNodeGcClassDef = {
    "OfDomNodeGcRef",
    domNodeGcFinalizer,
    nullptr,
    nullptr,
    nullptr,
};

void ensureDomNodeGcClass(JSRuntime *rt) {
    if (!rt) return;
    JSClassID cid = 0;
    {
        std::lock_guard<std::mutex> lk(g_bridgeRegistryMutex);
        if (g_domNodeGcClassId == 0) {
            JS_NewClassID(&g_domNodeGcClassId);
        }
        cid = g_domNodeGcClassId;
    }
    if (cid != 0 && !JS_IsRegisteredClass(rt, cid)) {
        JS_NewClass(rt, cid, &kDomNodeGcClassDef);
    }
}

void drainPendingMicrotasks(JSContext *ctx) {
    if (!ctx) return;
    drainPendingMicrotasksAndRejections(JS_GetRuntime(ctx), ctx);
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
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

void mkdirsRecursive(const std::string &dir) {
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    if (!cur.empty()) mkdir(cur.c_str(), 0755);
}

class JsTimerTask : public JQuick::Task {
public:
    JSContext *mCtx;
    int mTimerId;
    int64_t mIntervalMs;
    bool mRepeat;
    bool mIsPageTimer;

    JsTimerTask(JSContext *ctx, int id, int64_t ms, bool repeat, bool isPageTimer = false)
        : mCtx(ctx), mTimerId(id), mIntervalMs(ms), mRepeat(repeat), mIsPageTimer(isPageTimer) {}

    void run() override {
        DomBridge *bridge = DomBridge::fromContext(mCtx);
        if (!bridge) return;
        if (bridge->consumeCancelledTimer(mTimerId)) {
            return;
        }
        if (mRepeat && !bridge->isForeground() && (mIsPageTimer || !bridge->hasActiveServices())) {
            // Pause repeating UI timers while suspended in background so idle resident apps
            // never steal main-thread CPU mid-interaction; keep timer queued to resume on foreground.
            auto looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            if (looper.get()) {
                const int64_t parkedDelayMs = std::max<int64_t>(mIntervalMs, 1000);
                looper->enqueueAt(new JsTimerTask(mCtx, mTimerId, mIntervalMs, true, mIsPageTimer),
                                  jquick_get_current_time() + parkedDelayMs, mTimerId);
            }
            return;
        }
        JSValue global = JS_GetGlobalObject(mCtx);
        JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_fire_timer");
        if (JS_IsFunction(mCtx, fn)) {
            JSValue arg = JS_NewInt32(mCtx, mTimerId);
            JSValue ret = JS_Call(mCtx, fn, global, 1, &arg);
            JS_FreeValue(mCtx, ret);
            JS_FreeValue(mCtx, arg);
            drainPendingMicrotasks(mCtx);
        }
        JS_FreeValue(mCtx, fn);
        JS_FreeValue(mCtx, global);

        bridge = DomBridge::fromContext(mCtx);
        if (!bridge) return;
        if (mRepeat && !bridge->consumeCancelledTimer(mTimerId)) {
            auto looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            if (looper.get()) {
                looper->enqueueAt(new JsTimerTask(mCtx, mTimerId, mIntervalMs, true, mIsPageTimer),
                                  jquick_get_current_time() + mIntervalMs, mTimerId);
            }
        }
    }
};

struct JsLogRingEntry {
    int64_t tsMs = 0;
    char lvl = 'I';
    std::string appId;
    std::string msg;
};

struct JsLogRingState {
    std::atomic<bool> verbose{false};
    std::once_flag initOnce;
    std::mutex mtx;
    std::deque<JsLogRingEntry> entries;
    size_t totalBytes = 0;
    uint64_t dropped = 0;
};

JsLogRingState &jsLogRing() {
    static JsLogRingState st;
    std::call_once(st.initOnce, [&]() {
        const char *env = std::getenv("OPENFALCON_JS_LOG");
        bool en = env && env[0] &&
                  (std::strcmp(env, "1") == 0 || std::strcmp(env, "true") == 0 ||
                   std::strcmp(env, "debug") == 0);
        st.verbose.store(en, std::memory_order_release);
    });
    return st;
}

void appendJsLogRing(char lvl, const std::string &appId, const char *msg) {
    if (!msg) msg = "";
    constexpr size_t kMaxRingBytes = 65536;
    constexpr size_t kMaxRingEntries = 200;
    constexpr size_t kMaxEntryMsgBytes = 1024;
    size_t len = std::strlen(msg);
    std::string clipped = (len > kMaxEntryMsgBytes) ? (std::string(msg, kMaxEntryMsgBytes) + "...") : std::string(msg, len);
    int64_t nowMs = bridgeMonotonicMs();

    auto &ring = jsLogRing();
    std::lock_guard<std::mutex> lk(ring.mtx);
    ring.totalBytes += clipped.size() + appId.size();
    ring.entries.push_back(JsLogRingEntry{nowMs, lvl, appId, std::move(clipped)});
    while (ring.entries.size() > kMaxRingEntries || ring.totalBytes > kMaxRingBytes) {
        if (ring.entries.empty()) break;
        const auto &front = ring.entries.front();
        size_t sz = front.msg.size() + front.appId.size();
        ring.totalBytes = (ring.totalBytes >= sz) ? (ring.totalBytes - sz) : 0;
        ring.entries.pop_front();
        ++ring.dropped;
    }
}

std::string jsonEscapeLogStr(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", c);
                    out += b;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// QuickJS C bindings
JSValue js_of_log(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const char *lvl = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
    const char lvlChar = (lvl && lvl[0]) ? lvl[0] : 'I';
    const bool verbose = isVerboseJsLogEnabled();
    if (!verbose && lvlChar != 'W' && lvlChar != 'E') {
        if (lvl) JS_FreeCString(ctx, lvl);
        return JS_UNDEFINED;
    }
    const char *msg = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
    const char *safeMsg = msg ? msg : "";
    DomBridge *bridge = DomBridge::fromContext(ctx);
    appendJsLogRing(lvlChar, bridge ? bridge->appId() : std::string(), safeMsg);
    if (!verbose) {
        constexpr size_t kMaxLogBytes = 1024;
        const size_t msgLen = std::strlen(safeMsg);
        if (msgLen > kMaxLogBytes) {
            fprintf(stderr, "[JS/%s] %.1024s...(truncated)\n", lvl ? lvl : "I", safeMsg);
        } else {
            fprintf(stderr, "[JS/%s] %s\n", lvl ? lvl : "I", safeMsg);
        }
    } else {
        fprintf(stderr, "[JS/%s] %s\n", lvl ? lvl : "I", safeMsg);
    }
    if (lvl) JS_FreeCString(ctx, lvl);
    if (msg) JS_FreeCString(ctx, msg);
    return JS_UNDEFINED;
}

JSValue js_of_monotonic_ms(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double ms = static_cast<double>(ts.tv_sec) * 1000.0 + static_cast<double>(ts.tv_nsec) / 1000000.0;
    return JS_NewFloat64(ctx, ms);
}

JSValue js_of_schedule_timer(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t id = 0, ms = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &ms, argv[1]);
    bool repeat = argc > 2 && JS_ToBool(ctx, argv[2]);
    bool isPageTimer = argc > 3 && JS_ToBool(ctx, argv[3]);
    int64_t delayMs = repeat ? std::max<int32_t>(4, ms) : std::max<int32_t>(0, ms);
    bridge->uncancelTimer(id);
    auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
    if (looper.get()) {
        looper->enqueueAt(new JsTimerTask(ctx, id, delayMs, repeat, isPageTimer),
                          jquick_get_current_time() + delayMs, id);
    }
    return JS_UNDEFINED;
}

JSValue js_of_cancel_timer(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    if (id > 0) bridge->cancelTimer(id);
    return JS_UNDEFINED;
}

bool isModalShown(const DomNode *n) {
    if (!n) return false;
    auto checkAttr = [&](const char *k) {
        auto it = n->attrs.find(k);
        if (it == n->attrs.end()) return false;
        const std::string &s = it->second;
        return !s.empty() && s != "false" && s != "0";
    };
    if (n->attrs.find("show") != n->attrs.end() || n->attrs.find("visible") != n->attrs.end()) {
        return checkAttr("show") || checkAttr("visible");
    }
    return checkAttr("floating");
}

void enforceModalStyle(const DomNode *n, ComputedStyle &st, float vw, float vh) {
    (void)vw;
    (void)vh;
    if (!n || n->tag != "modal") return;
    if (!isModalShown(n)) {
        st.displayNone = true;
    }
    if (st.position == PositionType::Relative) {
        st.position = PositionType::Fixed;
        if (st.left.isAuto()) st.left = CssLength{UnitType::Px, 0.0f};
        if (st.top.isAuto()) st.top = CssLength{UnitType::Px, 0.0f};
        if (st.width.isAuto()) st.width = CssLength{UnitType::Percent, 100.0f};
        if (st.height.isAuto()) st.height = CssLength{UnitType::Percent, 100.0f};
    }
    if (st.zIndex < 999) st.zIndex = 999;
    auto itFloat = n->attrs.find("floating");
    if (itFloat != n->attrs.end() && !itFloat->second.empty() &&
        itFloat->second != "false" && itFloat->second != "0") {
        auto hasRaw = [&](const char *k) { return n->rawStyle.find(k) != n->rawStyle.end(); };
        if (!hasRaw("justifyContent") && !hasRaw("justify-content")) {
            st.justifyContent = Justify::Center;
        }
        if (!hasRaw("alignItems") && !hasRaw("align-items")) {
            st.alignItems = Align::Center;
        }
        if (!st.backgroundColor.isVisible() &&
            !hasRaw("backgroundColor") && !hasRaw("background-color") && !hasRaw("background")) {
            st.backgroundColor = ColorRGBA{0.0f, 0.0f, 0.0f, 0.45f};
        }
    }
}

bool computeNodeScreenRect(DomNode *node, float vw, float vh,
                           float &outX, float &outY, float &outW, float &outH);

bool isKnownRenderedDomTag(const std::string &t) {
    static const std::unordered_set<std::string> kKnownTags = {
        "div", "text", "image", "img", "image-frame", "scroller", "list", "waterfall", "cell",
        "header", "textarea", "input", "richtext", "canvas", "video", "span", "p", "a",
        "button", "switch", "slider", "seekbar", "modal", "indicator", "loading",
        "refresh", "qrcode", "hole", "#text", "#comment"
    };
    return kKnownTags.count(t) > 0;
}

JSValue js_of_create_node(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_NewInt32(ctx, 0);
    const char *tag = JS_ToCString(ctx, argv[0]);
    std::string tagStr(tag ? tag : "div");
    if (isCompatAuditEnabled() && !isKnownRenderedDomTag(tagStr)) {
        recordCompatIssue("unhandled_dom_tag", "<" + tagStr + ">", "", bridge->appId());
    }
    int id = bridge->createNode(tagStr);
    if (DomNode *n = bridge->getNode(id)) {
        const auto &prof = activeDeviceProfile();
        float vw = bridge->window() ? static_cast<float>(bridge->window()->logicalWidth()) : static_cast<float>(prof.screenWidth);
        float vh = bridge->window() ? static_cast<float>(bridge->window()->logicalHeight()) : static_cast<float>(prof.screenHeight);
        enforceModalStyle(n, n->style, vw, vh);
    }
    if (tag) JS_FreeCString(ctx, tag);
    return JS_NewInt32(ctx, id);
}

JSValue js_of_create_text(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_NewInt32(ctx, 0);
    const char *txt = JS_ToCString(ctx, argv[0]);
    int id = bridge->createNode("#text");
    if (DomNode *n = bridge->getNode(id)) {
        n->text = txt ? txt : "";
        n->invalidateTextCache();
    }
    if (txt) JS_FreeCString(ctx, txt);
    return JS_NewInt32(ctx, id);
}

JSValue js_of_create_comment(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_NewInt32(ctx, 0);
    int id = bridge->createNode("#comment");
    const char *txt = JS_ToCString(ctx, argv[0]);
    if (DomNode *n = bridge->getNode(id)) {
        n->text = txt ? txt : "";
    }
    if (txt) JS_FreeCString(ctx, txt);
    return JS_NewInt32(ctx, id);
}

JSValue js_of_insert_before(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t pid = 0, cid = 0, rid = 0;
    JS_ToInt32(ctx, &pid, argv[0]);
    JS_ToInt32(ctx, &cid, argv[1]);
    JS_ToInt32(ctx, &rid, argv[2]);
    DomNode *p = bridge->getNode(pid);
    DomNode *c = bridge->getNode(cid);
    DomNode *r = rid > 0 ? bridge->getNode(rid) : nullptr;
    if (!p || !c || p == c) return JS_UNDEFINED;
    for (DomNode *anc = p; anc; anc = anc->parent) {
        if (anc == c) return JS_UNDEFINED;
    }
    if (r && (r == c || r->parent != p)) {
        r = nullptr;
    }

    if (c->parent) {
        DomNode *oldP = c->parent;
        auto &sibs = oldP->children;
        sibs.erase(std::remove(sibs.begin(), sibs.end(), c), sibs.end());
        oldP->textCacheValid = false;
        oldP->markLayoutDirty();
    }
    c->parent = p;
    if (r) {
        auto it = std::find(p->children.begin(), p->children.end(), r);
        p->children.insert(it, c);
    } else {
        p->children.push_back(c);
    }
    p->textCacheValid = false;
    c->markLayoutDirty();
    bridge->markWindowDirty();
    return JS_UNDEFINED;
}

JSValue js_of_remove_child(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t pid = 0, cid = 0;
    JS_ToInt32(ctx, &pid, argv[0]);
    JS_ToInt32(ctx, &cid, argv[1]);
    DomNode *p = bridge->getNode(pid);
    DomNode *c = bridge->getNode(cid);
    if (p && c) {
        p->children.erase(std::remove(p->children.begin(), p->children.end(), c), p->children.end());
        if (c->parent == p) c->parent = nullptr;
        p->textCacheValid = false;
        p->markLayoutDirty();
        bridge->markWindowDirty();
    }
    return JS_UNDEFINED;
}

JSValue js_of_set_attr(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    const char *k = JS_ToCString(ctx, argv[1]);
    std::string ks(k ? k : "");
    if (k) JS_FreeCString(ctx, k);
    if (ks.empty()) {
        return JS_UNDEFINED;
    }
    const char *v = nullptr;
    std::string vs;
    if (ks == "headers" && JS_IsObject(argv[2])) {
        JSValue jsonVal = JS_JSONStringify(ctx, argv[2], JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(jsonVal) && JS_IsString(jsonVal)) {
            const char *js = JS_ToCString(ctx, jsonVal);
            if (js) {
                vs = js;
                v = vs.c_str();
                JS_FreeCString(ctx, js);
            }
        }
        JS_FreeValue(ctx, jsonVal);
    } else {
        const char *cv = JS_ToCString(ctx, argv[2]);
        if (cv) {
            vs = cv;
            v = vs.c_str();
            JS_FreeCString(ctx, cv);
        }
    }

    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;
    if (ks == "__resetLoadmore") {
        n->lastLoadmoreContentH = -1.0f;
    } else if (n->tag == "slider" && ks == "index") {
        auto existingIdx = n->attrs.find(ks);
        bool sameIdx = (existingIdx != n->attrs.end() && existingIdx->second == vs);
        if (vs.empty()) n->attrs.erase(ks);
        else n->attrs[ks] = vs;
        int idx = vs.empty() ? 0 : std::max(0, std::atoi(vs.c_str()));
        if (sameIdx && bridge->hasActiveAnimation()) {
            return JS_UNDEFINED;
        }
        bridge->cancelScrollAnimation();
        n->pendingSliderIndex = idx;
        if (n->layoutValid) {
            if (n->isHorizontalScroller() && n->layout.w > 0.5f) {
                float maxX = std::max(0.0f, n->layout.contentW - n->layout.w);
                n->scrollX = std::clamp(idx * n->layout.w, 0.0f, maxX);
                n->scrollY = 0.0f;
                n->pendingSliderIndex = -1;
            } else if (!n->isHorizontalScroller() && n->layout.h > 0.5f) {
                float maxY = std::max(0.0f, n->layout.contentH - n->layout.h);
                n->scrollY = std::clamp(idx * n->layout.h, 0.0f, maxY);
                n->scrollX = 0.0f;
                n->pendingSliderIndex = -1;
            }
        } else {
            n->markLayoutDirty();
        }
        bridge->markWindowDirty();
    } else {
        if (ks == "__anim_cmd") {
            if (n->tag == "image-frame") {
                if (vs == "start" || vs == "play") {
                    n->imageFrameIndex = 0;
                    n->imageFrameCompletedLoops = 0;
                    n->imageFrameFinished = false;
                    n->imageFramePlaying = !n->imageFrames.empty();
                    n->imageFrameLastTickMs = 0;
                    bridge->markWindowDirty();
                } else if (vs == "resume") {
                    n->imageFrameFinished = false;
                    n->imageFramePlaying = !n->imageFrames.empty();
                    n->imageFrameLastTickMs = 0;
                    bridge->markWindowDirty();
                } else if (vs == "pause") {
                    n->imageFramePlaying = false;
                } else if (vs == "stop") {
                    n->imageFramePlaying = false;
                    n->imageFrameIndex = 0;
                    n->imageFrameCompletedLoops = 0;
                    n->imageFrameFinished = false;
                    bridge->markWindowDirty();
                }
            }
            return JS_UNDEFINED;
        }
        if (n->tag == "seekbar" && ks == "value" &&
            bridge->activeSeekbarNodeId() == id && bridge->isSeekbarDragging()) {
            return JS_UNDEFINED;
        }
        bool isVideoBoolAttr = (n->tag == "video" &&
                                (ks == "autoplay" || ks == "autoPlay" || ks == "auto-play" ||
                                 ks == "loop" || ks == "muted"));
        bool eraseAttr = (v == nullptr) || (vs.empty() && !isVideoBoolAttr);
        if (isVideoBoolAttr && v != nullptr && vs.empty()) {
            vs = "true";
        }
        auto existing = n->attrs.find(ks);
        bool unchanged = eraseAttr ? (existing == n->attrs.end())
                                   : (existing != n->attrs.end() && existing->second == vs);
        if (!unchanged) {
            if (eraseAttr) n->attrs.erase(ks);
            else n->attrs[ks] = vs;
            if (n->tag == "video") {
                bool truthy = !eraseAttr && vs != "false" && vs != "0";
                if (ks == "loop") {
                    bridge->handleVideoCommand(id, "setLoop", truthy ? 1.0 : 0.0);
                } else if (ks == "muted") {
                    bridge->handleVideoCommand(id, "setMuted", truthy ? 1.0 : 0.0);
                } else if (ks == "volume" && !eraseAttr) {
                    bridge->handleVideoCommand(id, "setVolume", std::strtod(vs.c_str(), nullptr));
                } else if (ks == "src") {
                    bridge->stopVideoPlayer(id);
                    if (n->canvasSurface) {
                        cairo_surface_destroy(n->canvasSurface);
                        n->canvasSurface = nullptr;
                        ++n->canvasGen;
                    }
                    if (!eraseAttr && !vs.empty()) {
                        auto hasAuto = [&](const char *ak) -> bool {
                            auto ait = n->attrs.find(ak);
                            return ait != n->attrs.end() && !ait->second.empty() &&
                                   ait->second != "false" && ait->second != "0";
                        };
                        if (hasAuto("autoplay") || hasAuto("autoPlay") || hasAuto("auto-play")) {
                            bridge->handleVideoCommand(id, "play", 0.0);
                        }
                    }
                } else if ((ks == "autoplay" || ks == "autoPlay" || ks == "auto-play") && truthy) {
                    if (n->attrs.count("src") && !n->attrs["src"].empty()) {
                        bridge->handleVideoCommand(id, "play", 0.0);
                    }
                } else if (ks == "headers" && !eraseAttr) {
                    if (n->attrs.count("src") && !n->attrs["src"].empty()) {
                        auto hasAuto = [&](const char *ak) -> bool {
                            auto ait = n->attrs.find(ak);
                            return ait != n->attrs.end() && !ait->second.empty() &&
                                   ait->second != "false" && ait->second != "0";
                        };
                        if (bridge->isVideoNodePlaying(id) ||
                            hasAuto("autoplay") || hasAuto("autoPlay") || hasAuto("auto-play")) {
                            bridge->handleVideoCommand(id, "play", 0.0);
                        }
                    }
                }
            }
            if (n->tag == "image-frame") {
                if (ks == "src") {
                    DomNode::parseImageFrameSrc(vs, n->imageFrames);
                    n->imageFrameIndex = 0;
                    n->imageFrameCompletedLoops = 0;
                    n->imageFrameFinished = false;
                    n->imageFrameLastTickMs = 0;
                    n->imageFramePlaying = (n->imageFrameAutoPlay && !n->imageFrames.empty());
                } else if (ks == "interval") {
                    int iv = vs.empty() ? 40 : std::atoi(vs.c_str());
                    n->imageFrameIntervalMs = std::max(16, iv);
                } else if (ks == "fps") {
                    int fps = vs.empty() ? 25 : std::max(1, std::atoi(vs.c_str()));
                    n->imageFrameIntervalMs = std::max(16, 1000 / fps);
                } else if (ks == "loopCount" || ks == "loop-count" || ks == "loop" || ks == "repeat") {
                    if (vs == "true" || vs == "infinite") {
                        n->imageFrameLoopCount = 0;
                    } else if (vs == "false") {
                        n->imageFrameLoopCount = 1;
                    } else if (vs.empty()) {
                        n->imageFrameLoopCount = 1;
                    } else {
                        int lc = std::atoi(vs.c_str());
                        n->imageFrameLoopCount = (lc <= 0) ? 0 : lc;
                    }
                } else if (ks == "autoPlay" || ks == "auto-play" || ks == "autoplay") {
                    bool ap = (vs != "false" && vs != "0");
                    n->imageFrameAutoPlay = ap;
                    if (ap && !n->imageFrames.empty() && !n->imageFramePlaying && !n->imageFrameFinished) {
                        n->imageFramePlaying = true;
                        n->imageFrameLastTickMs = 0;
                    } else if (!ap) {
                        n->imageFramePlaying = false;
                    }
                } else if (ks == "index" || ks == "frame") {
                    int idx = vs.empty() ? 0 : std::max(0, std::atoi(vs.c_str()));
                    n->imageFrameIndex = static_cast<size_t>(idx);
                }
            }
            if (ks == "src" ||
                (n->tag == "qrcode" &&
                 (ks == "qrcodeText" || ks == "value" || ks == "text" || ks == "content" ||
                  ks == "size" || ks == "backgroundSize" || ks == "qrSize" || ks == "qrScale"))) {
                n->attrs.erase("__natW");
                n->attrs.erase("__natH");
                n->clearInlineImage();
                n->notifiedImgHash = 0;
                n->notifiedImgState = 0;
                n->markLayoutDirty();
            } else if (ks == "lines") {
                n->style.maxLines = vs.empty() ? 0 : std::max(0, std::atoi(vs.c_str()));
                n->markLayoutDirty();
            } else if (ks == "show" || ks == "visible" || ks == "floating") {
                if (n->tag == "modal") {
                    n->style.displayNone = !isModalShown(n);
                    const auto &prof = activeDeviceProfile();
                    float vw = bridge->window() ? static_cast<float>(bridge->window()->logicalWidth()) : static_cast<float>(prof.screenWidth);
                    float vh = bridge->window() ? static_cast<float>(bridge->window()->logicalHeight()) : static_cast<float>(prof.screenHeight);
                    enforceModalStyle(n, n->style, vw, vh);
                    n->markLayoutDirty();
                }
            } else if (n->tag == "seekbar" && (ks == "value" || ks == "min" || ks == "max" || ks == "step")) {
                bridge->markWindowDirty();
            } else if (ks == "value" || ks == "min" || ks == "max" || ks == "step" ||
                       ks == "placeholder" || ks == "pseudoRef" || ks == "pseudo-ref" ||
                       ks == "scrollDirection" || ks == "scroll-direction" || ks == "vertical" ||
                       ks == "width" || ks == "height") {
                n->invalidateTextCache();
                n->markLayoutDirty();
            }
            bridge->markWindowDirty();
        }
    }
    return JS_UNDEFINED;
}

JSValue js_of_set_text(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    const char *t = JS_ToCString(ctx, argv[1]);
    std::string nextTxt(t ? t : "");
    if (t) JS_FreeCString(ctx, t);
    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;
    if (n->text != nextTxt) {
        n->text = std::move(nextTxt);
        n->invalidateTextCache();
        n->markLayoutDirty();
        bridge->markWindowDirty();
    }
    return JS_UNDEFINED;
}

JSValue js_of_apply_cached_style(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2) return JS_FALSE;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    const char *ck = JS_ToCString(ctx, argv[1]);
    if (!ck) return JS_FALSE;
    bool hit = bridge->applyCachedStyle(id, ck);
    JS_FreeCString(ctx, ck);
    return JS_NewBool(ctx, hit);
}

static inline bool sameCssLen(const CssLength &a, const CssLength &b) {
    return a.unit == b.unit && (a.isAuto() || std::fabs(a.value - b.value) < 1e-4f);
}

static inline bool sameFloat(float a, float b) {
    return std::fabs(a - b) < 1e-4f;
}

static bool sameLayoutStyle(const ComputedStyle &a, const ComputedStyle &b) {
    return a.displayNone == b.displayNone &&
           a.position == b.position &&
           a.flexDirection == b.flexDirection &&
           a.flexWrap == b.flexWrap &&
           sameFloat(a.flexGrow, b.flexGrow) &&
           sameFloat(a.flexShrink, b.flexShrink) &&
           a.flexShrinkExplicit == b.flexShrinkExplicit &&
           a.flexBasisFromFlexShorthand == b.flexBasisFromFlexShorthand &&
           sameCssLen(a.flexBasis, b.flexBasis) &&
           a.justifyContent == b.justifyContent &&
           a.alignItems == b.alignItems &&
           a.alignSelf == b.alignSelf &&
           sameCssLen(a.width, b.width) &&
           sameCssLen(a.height, b.height) &&
           sameCssLen(a.minWidth, b.minWidth) &&
           sameCssLen(a.minHeight, b.minHeight) &&
           sameCssLen(a.maxWidth, b.maxWidth) &&
           sameCssLen(a.maxHeight, b.maxHeight) &&
           sameCssLen(a.left, b.left) &&
           sameCssLen(a.top, b.top) &&
           sameCssLen(a.right, b.right) &&
           sameCssLen(a.bottom, b.bottom) &&
           sameCssLen(a.paddingTop, b.paddingTop) &&
           sameCssLen(a.paddingRight, b.paddingRight) &&
           sameCssLen(a.paddingBottom, b.paddingBottom) &&
           sameCssLen(a.paddingLeft, b.paddingLeft) &&
           sameCssLen(a.marginTop, b.marginTop) &&
           sameCssLen(a.marginRight, b.marginRight) &&
           sameCssLen(a.marginBottom, b.marginBottom) &&
           sameCssLen(a.marginLeft, b.marginLeft) &&
           sameCssLen(a.rowGap, b.rowGap) &&
           sameCssLen(a.columnGap, b.columnGap) &&
           sameFloat(a.borderTopWidth, b.borderTopWidth) &&
           sameFloat(a.borderRightWidth, b.borderRightWidth) &&
           sameFloat(a.borderBottomWidth, b.borderBottomWidth) &&
           sameFloat(a.borderLeftWidth, b.borderLeftWidth) &&
           a.zIndex == b.zIndex &&
           a.overflowHidden == b.overflowHidden &&
           a.overflowExplicit == b.overflowExplicit &&
           a.objectFit == b.objectFit &&
           sameFloat(a.fontSize, b.fontSize) &&
           a.fontWeight == b.fontWeight &&
           a.fontItalic == b.fontItalic &&
           a.textAlign == b.textAlign &&
           a.textDecoration == b.textDecoration &&
           a.hasExplicitFontSize == b.hasExplicitFontSize &&
           a.hasExplicitFontWeight == b.hasExplicitFontWeight &&
           a.hasExplicitFontItalic == b.hasExplicitFontItalic &&
           a.hasExplicitTextDecoration == b.hasExplicitTextDecoration &&
           a.textOverflowEllipsis == b.textOverflowEllipsis &&
           a.maxLines == b.maxLines &&
           sameFloat(a.lineHeight, b.lineHeight) &&
           sameFloat(a.letterSpacing, b.letterSpacing) &&
           sameFloat(a.scaleX, b.scaleX) &&
           sameFloat(a.scaleY, b.scaleY) &&
           sameFloat(a.rotateDeg, b.rotateDeg) &&
           sameCssLen(a.transformOriginX, b.transformOriginX) &&
           sameCssLen(a.transformOriginY, b.transformOriginY);
}

static inline float resolveTranslateOrZero(const CssLength &len, float refPx, float vw, float vh) {
    if (len.isAuto()) return 0.0f;
    float v = len.resolve(refPx, vw, vh);
    return std::isfinite(v) ? v : 0.0f;
}

JSValue js_of_apply_style_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2 || !JS_IsObject(argv[1])) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);

    ComputedStyle fresh;
    float vw = static_cast<float>(bridge->window()->logicalWidth());
    float vh = static_cast<float>(bridge->window()->logicalHeight());

    JSPropertyEnum *tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, argv[1], JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
        const float pxScale = bridge->pxScale();
        const float designH = bridge->designViewportHeight();
        for (uint32_t i = 0; i < len; ++i) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            JSValue v = JS_GetProperty(ctx, argv[1], tab[i].atom);
            const char *vs = JS_ToCString(ctx, v);
            if (k && vs) {
                applyStyleProp(fresh, k, vs, vw, vh, pxScale, designH);
            }
            if (vs) JS_FreeCString(ctx, vs);
            if (k) JS_FreeCString(ctx, k);
            JS_FreeValue(ctx, v);
            JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
    }

    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *ck = JS_ToCString(ctx, argv[2]);
        if (ck && ck[0]) {
            bridge->storeCachedStyle(ck, fresh);
        }
        if (ck) JS_FreeCString(ctx, ck);
    }

    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;

    if (fresh.maxLines == 0) {
        auto itLines = n->attrs.find("lines");
        if (itLines != n->attrs.end() && !itLines->second.empty()) {
            fresh.maxLines = std::max(0, std::atoi(itLines->second.c_str()));
        }
    }
    if (n->tag == "modal") {
        enforceModalStyle(n, fresh, vw, vh);
    }
    if (n->layoutValid && !n->intrinsicDirty && !n->subtreeLayoutDirty &&
        sameLayoutStyle(n->style, fresh)) {
        const float oldTx = resolveTranslateOrZero(n->style.translateX, n->layout.w, vw, vh);
        const float newTx = resolveTranslateOrZero(fresh.translateX, n->layout.w, vw, vh);
        const float oldTy = resolveTranslateOrZero(n->style.translateY, n->layout.h, vw, vh);
        const float newTy = resolveTranslateOrZero(fresh.translateY, n->layout.h, vw, vh);
        const float dx = newTx - oldTx;
        const float dy = newTy - oldTy;
        const bool noTranslateDelta = (std::fabs(dx) < 1e-4f && std::fabs(dy) < 1e-4f);
        const bool parentClipsChildren =
            (n->parent && n->parent->layoutValid && n->style.position != PositionType::Fixed &&
             (n->parent->isScrollable() ||
              (n->parent->style.overflowHidden && n->parent->style.overflowExplicit &&
               n->parent->layout.w > 0.1f && n->parent->layout.h > 0.1f)));
        if (noTranslateDelta || parentClipsChildren) {
            n->style = fresh;
            n->layout.x += dx;
            n->layout.y += dy;
            bridge->markWindowDirty();
            return JS_UNDEFINED;
        }
    }
    n->style = fresh;
    n->markLayoutDirty();
    bridge->markWindowDirty();
    return JS_UNDEFINED;
}

JSValue js_of_set_event_flag(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    const char *t = JS_ToCString(ctx, argv[1]);
    if (!t) return JS_UNDEFINED;
    std::string evName(t);
    JS_FreeCString(ctx, t);
    bool en = JS_ToBool(ctx, argv[2]) > 0;
    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;
    const char *ts = evName.c_str();
    if (strcmp(ts, "click") == 0 || strcmp(ts, "tap") == 0) n->hasEventClick = en;
    else if (strcmp(ts, "itemclick") == 0) n->hasEventItemClick = en;
    else if (strcmp(ts, "longpress") == 0) n->hasEventLongPress = en;
    else if (strcmp(ts, "scroll") == 0) n->hasEventScroll = en;
    else if (strcmp(ts, "scrollstart") == 0) n->hasEventScrollStart = en;
    else if (strcmp(ts, "scrollend") == 0) n->hasEventScrollEnd = en;
    else if (strcmp(ts, "scrolltolower") == 0) n->hasEventScrollToLower = en;
    else if (strncmp(ts, "touch", 5) == 0) n->hasEventTouch = en;
    else if (strcmp(ts, "input") == 0 || strcmp(ts, "change") == 0) n->hasEventInput = en;
    else if (strcmp(ts, "changing") == 0) n->hasEventChanging = en;
    else if (strcmp(ts, "dismiss") == 0) n->hasEventDismiss = en;
    else if (strcmp(ts, "appear") == 0) {
        n->hasEventAppear = en;
        bridge->registerAppearNode(id, n->hasEventAppear || n->hasEventDisappear);
        if (en) bridge->markWindowDirty();
    } else if (strcmp(ts, "disappear") == 0) {
        n->hasEventDisappear = en;
        bridge->registerAppearNode(id, n->hasEventAppear || n->hasEventDisappear);
    } else if (strcmp(ts, "load") == 0) {
        n->hasEventLoad = en;
        if (en) bridge->markWindowDirty();
    } else if (strcmp(ts, "error") == 0) {
        n->hasEventError = en;
        if (en) bridge->markWindowDirty();
    } else if (strcmp(ts, "loadmore") == 0) {
        n->hasEventLoadmore = en;
    } else if (strcmp(ts, "end") == 0) {
        n->hasEventEnd = en;
    } else if (strcmp(ts, "finish") == 0) {
        n->hasEventFinish = en;
    } else if (en && isCompatAuditEnabled()) {
        recordCompatIssue("unhandled_dom_event", "<" + n->tag + "> @" + evName, "", bridge->appId());
    }
    return JS_UNDEFINED;
}

JSValue js_of_get_rect(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    if (bridge) bridge->ensureLayout();
    DomNode *n = bridge ? bridge->getNode(id) : nullptr;
    JSValue obj = JS_NewObject(ctx);
    float x = 0, y = 0, w = 0, h = 0;
    if (n) {
        const auto &prof = activeDeviceProfile();
        float vw = (bridge && bridge->window()) ? static_cast<float>(bridge->window()->logicalWidth()) : static_cast<float>(prof.screenWidth);
        float vh = (bridge && bridge->window()) ? static_cast<float>(bridge->window()->logicalHeight()) : static_cast<float>(prof.screenHeight);
        computeNodeScreenRect(n, vw, vh, x, y, w, h);
    }
    float sc = bridge ? bridge->pxScale() : 1.0f;
    if (sc <= 0.0f) sc = 1.0f;
    x /= sc;
    y /= sc;
    w /= sc;
    h /= sc;
    JS_SetPropertyStr(ctx, obj, "x", JS_NewFloat64(ctx, x));
    JS_SetPropertyStr(ctx, obj, "y", JS_NewFloat64(ctx, y));
    JS_SetPropertyStr(ctx, obj, "left", JS_NewFloat64(ctx, x));
    JS_SetPropertyStr(ctx, obj, "top", JS_NewFloat64(ctx, y));
    JS_SetPropertyStr(ctx, obj, "width", JS_NewFloat64(ctx, w));
    JS_SetPropertyStr(ctx, obj, "height", JS_NewFloat64(ctx, h));
    JS_SetPropertyStr(ctx, obj, "right", JS_NewFloat64(ctx, x + w));
    JS_SetPropertyStr(ctx, obj, "bottom", JS_NewFloat64(ctx, y + h));
    return obj;
}

JSValue js_of_bind_node_gc(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!ctx || argc < 1) return JS_UNDEFINED;
    int32_t id = 0;
    if (JS_ToInt32(ctx, &id, argv[0]) != 0 || id <= 0) return JS_UNDEFINED;
    JSRuntime *rt = JS_GetRuntime(ctx);
    ensureDomNodeGcClass(rt);
    JSValue obj = JS_NewObjectProtoClass(ctx, JS_NULL, static_cast<int>(g_domNodeGcClassId));
    if (JS_IsException(obj)) return obj;
    JS_SetOpaque(obj, reinterpret_cast<void *>(static_cast<intptr_t>(id)));
    return obj;
}

JSValue js_of_destroy_subtree(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 1) return JS_UNDEFINED;
    int32_t id = 0;
    if (JS_ToInt32(ctx, &id, argv[0]) == 0 && id > 0) {
        bridge->destroySubtree(id);
    }
    return JS_UNDEFINED;
}

JSValue js_of_reload_image(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 1) return JS_UNDEFINED;
    int32_t id = 0;
    if (JS_ToInt32(ctx, &id, argv[0]) != 0 || id <= 0) return JS_UNDEFINED;
    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;
    n->attrs.erase("__natW");
    n->attrs.erase("__natH");
    n->clearInlineImage();
    n->notifiedImgHash = 0;
    n->notifiedImgState = 0;
    n->markLayoutDirty();
    if (bridge->window()) {
        std::string src = resolveNodeImageSrc(n);
        if (!src.empty()) {
            bridge->window()->invalidateCachedImage(src);
        }
    }
    bridge->markWindowDirty();
    return JS_UNDEFINED;
}

JSValue js_of_set_active_root(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    if (DomBridge *bridge = DomBridge::fromContext(ctx)) {
        bridge->setActiveRoot(id);
        if (id == 0) {
            bridge->setActivePageName("");
        } else if (argc >= 2 && JS_IsString(argv[1])) {
            const char *pn = JS_ToCString(ctx, argv[1]);
            if (pn) {
                bridge->setActivePageName(pn);
                JS_FreeCString(ctx, pn);
            }
        }
    }
    return JS_UNDEFINED;
}

JSValue js_of_scroll_to_node(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 1) return JS_FALSE;
    int32_t id = 0;
    double offset = 0.0;
    JS_ToInt32(ctx, &id, argv[0]);
    if (argc > 1) JS_ToFloat64(ctx, &offset, argv[1]);
    return JS_NewBool(ctx, bridge->scrollToNode(id, static_cast<float>(offset)));
}

static JSValue execCanvasOp(DomBridge *bridge, JSContext *ctx, int32_t id, int opArgc, JSValueConst *opArgv) {
    if (!bridge || opArgc < 1) return JS_UNDEFINED;
    const char *opCstr = JS_ToCString(ctx, opArgv[0]);
    if (!opCstr) return JS_UNDEFINED;
    std::string opStr(opCstr);
    JS_FreeCString(ctx, opCstr);

    // Extract all JS arguments before fetching DomNode * / CanvasDrawState & so
    // getter/GC re-entrancy cannot invalidate the node pointer mid-call.
    double dArgs[12] = {0.0};
    for (int i = 1; i < opArgc && i < 12; ++i) {
        if (JS_IsNumber(opArgv[i]) || JS_IsBool(opArgv[i]) || JS_IsString(opArgv[i])) {
            JS_ToFloat64(ctx, &dArgs[i], opArgv[i]);
        }
    }
    bool arcNeg = (opStr == "arc" && opArgc > 6 && JS_ToBool(ctx, opArgv[6]) > 0);
    bool smoothVal = (opStr == "imageSmoothing" && opArgc > 1 && JS_ToBool(ctx, opArgv[1]) > 0);
    std::string fsStr, ssStr, fntStr, taStr, txtStr, imgSrcStr;
    bool hasFs = false, hasSs = false, hasFnt = false, hasTa = false, hasTxt = false, hasImgSrc = false;
    int32_t imgSrcNodeId = 0;
    if (opStr == "state" && opArgc >= 7) {
        const char *fs = JS_ToCString(ctx, opArgv[1]);
        const char *ss = JS_ToCString(ctx, opArgv[2]);
        const char *fnt = JS_ToCString(ctx, opArgv[4]);
        const char *ta = JS_ToCString(ctx, opArgv[5]);
        if (fs) { fsStr = fs; hasFs = true; JS_FreeCString(ctx, fs); }
        if (ss) { ssStr = ss; hasSs = true; JS_FreeCString(ctx, ss); }
        if (fnt) { fntStr = fnt; hasFnt = true; JS_FreeCString(ctx, fnt); }
        if (ta) { taStr = ta; hasTa = true; JS_FreeCString(ctx, ta); }
    } else if ((opStr == "fillText" && opArgc >= 4) || (opStr == "measureText" && opArgc >= 2)) {
        const char *txt = JS_ToCString(ctx, opArgv[1]);
        if (txt) { txtStr = txt; hasTxt = true; JS_FreeCString(ctx, txt); }
    } else if (opStr == "drawImage" && opArgc >= 4) {
        if (JS_IsNumber(opArgv[1])) {
            JS_ToInt32(ctx, &imgSrcNodeId, opArgv[1]);
        } else if (JS_IsString(opArgv[1])) {
            const char *src = JS_ToCString(ctx, opArgv[1]);
            if (src) { imgSrcStr = src; hasImgSrc = true; JS_FreeCString(ctx, src); }
        }
    }

    DomNode *n = bridge->getNode(id);
    if (!n) return (opStr == "measureText") ? JS_NewFloat64(ctx, 0.0) : JS_UNDEFINED;

    int cw = n->attrs.count("width") ? std::max(1, std::atoi(n->attrs["width"].c_str()))
                                     : std::max(1, static_cast<int>(n->layout.w > 0 ? n->layout.w : 300));
    int ch = n->attrs.count("height") ? std::max(1, std::atoi(n->attrs["height"].c_str()))
                                      : std::max(1, static_cast<int>(n->layout.h > 0 ? n->layout.h : 150));
    DomBridge::CanvasDrawState &st = bridge->canvasState(id);
    if (!n->canvasSurface ||
        cairo_image_surface_get_width(n->canvasSurface) != cw ||
        cairo_image_surface_get_height(n->canvasSurface) != ch) {
        if (st.cr) {
            cairo_destroy(st.cr);
            st.cr = nullptr;
        }
        if (n->canvasSurface) cairo_surface_destroy(n->canvasSurface);
        n->canvasSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
        st.cr = cairo_create(n->canvasSurface);
    }
    cairo_t *cr = st.cr;
    auto argD = [&](int idx) -> double {
        return (idx >= 0 && idx < 12) ? dArgs[idx] : 0.0;
    };

    if (opStr == "state" && opArgc >= 7) {
        if (hasFs) st.fill = parseCssColor(fsStr);
        if (hasSs) st.stroke = parseCssColor(ssStr);
        st.lineWidth = argD(3);
        if (hasTa) {
            if (taStr == "center") st.textAlign = 1;
            else if (taStr == "right" || taStr == "end") st.textAlign = 2;
            else st.textAlign = 0;
        }
        if (hasFnt) {
            std::string fsLower = fntStr;
            for (char &c : fsLower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            st.fontBold = (fsLower.find("bold") != std::string::npos ||
                           fsLower.find("600") != std::string::npos ||
                           fsLower.find("700") != std::string::npos ||
                           fsLower.find("800") != std::string::npos);
            st.fontItalic = (fsLower.find("italic") != std::string::npos ||
                             fsLower.find("oblique") != std::string::npos);
            double parsedPx = 0.0;
            for (size_t i = 0; i < fsLower.size(); ++i) {
                if ((std::isdigit(static_cast<unsigned char>(fsLower[i])) || fsLower[i] == '.') &&
                    (i == 0 || std::isspace(static_cast<unsigned char>(fsLower[i - 1])))) {
                    char *endp = nullptr;
                    double cand = std::strtod(fsLower.c_str() + i, &endp);
                    if (endp && endp > fsLower.c_str() + i) {
                        while (*endp == ' ') ++endp;
                        if (strncmp(endp, "px", 2) == 0 && cand > 1.0) {
                            parsedPx = cand;
                            break;
                        }
                    }
                }
            }
            if (parsedPx <= 1.0) {
                double cand = std::strtod(fntStr.c_str(), nullptr);
                if (cand > 1.0) parsedPx = cand;
            }
            if (parsedPx > 1.0) st.fontSize = parsedPx;
        }
        st.alpha = std::clamp(argD(6), 0.0, 1.0);
    } else if (opStr == "imageSmoothing") {
        st.imageSmoothing = smoothVal;
    } else if (opStr == "save") {
        cairo_save(cr);
    } else if (opStr == "restore") {
        cairo_restore(cr);
    } else if (opStr == "scale") {
        cairo_scale(cr, argD(1), argD(2));
    } else if (opStr == "translate") {
        cairo_translate(cr, argD(1), argD(2));
    } else if (opStr == "rotate") {
        cairo_rotate(cr, argD(1));
    } else if (opStr == "transform" && opArgc >= 7) {
        cairo_matrix_t m;
        cairo_matrix_init(&m, argD(1), argD(2), argD(3), argD(4), argD(5), argD(6));
        cairo_transform(cr, &m);
    } else if (opStr == "setTransform" && opArgc >= 7) {
        cairo_matrix_t m;
        cairo_matrix_init(&m, argD(1), argD(2), argD(3), argD(4), argD(5), argD(6));
        cairo_set_matrix(cr, &m);
    } else if (opStr == "resetTransform") {
        cairo_identity_matrix(cr);
    } else if (opStr == "clearRect") {
        cairo_save(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        cairo_rectangle(cr, argD(1), argD(2), argD(3), argD(4));
        cairo_fill(cr);
        cairo_restore(cr);
        ++n->canvasGen;
        bridge->markWindowDirty();
    } else if (opStr == "fillRect") {
        cairo_set_source_rgba(cr, st.fill.r, st.fill.g, st.fill.b, st.fill.a * st.alpha);
        cairo_rectangle(cr, argD(1), argD(2), argD(3), argD(4));
        cairo_fill(cr);
        ++n->canvasGen;
        bridge->markWindowDirty();
    } else if (opStr == "strokeRect") {
        cairo_set_source_rgba(cr, st.stroke.r, st.stroke.g, st.stroke.b, st.stroke.a * st.alpha);
        cairo_set_line_width(cr, st.lineWidth);
        cairo_rectangle(cr, argD(1), argD(2), argD(3), argD(4));
        cairo_stroke(cr);
        ++n->canvasGen;
        bridge->markWindowDirty();
    } else if (opStr == "beginPath") {
        cairo_new_path(cr);
    } else if (opStr == "closePath") {
        cairo_close_path(cr);
    } else if (opStr == "moveTo") {
        cairo_move_to(cr, argD(1), argD(2));
    } else if (opStr == "lineTo") {
        cairo_line_to(cr, argD(1), argD(2));
    } else if (opStr == "arc") {
        if (arcNeg)
            cairo_arc_negative(cr, argD(1), argD(2), argD(3), argD(4), argD(5));
        else
            cairo_arc(cr, argD(1), argD(2), argD(3), argD(4), argD(5));
    } else if (opStr == "fill") {
        cairo_set_source_rgba(cr, st.fill.r, st.fill.g, st.fill.b, st.fill.a * st.alpha);
        cairo_fill(cr);
        ++n->canvasGen;
        bridge->markWindowDirty();
    } else if (opStr == "stroke") {
        cairo_set_source_rgba(cr, st.stroke.r, st.stroke.g, st.stroke.b, st.stroke.a * st.alpha);
        cairo_set_line_width(cr, st.lineWidth);
        cairo_stroke(cr);
        ++n->canvasGen;
        bridge->markWindowDirty();
    } else if (opStr == "fillText" && opArgc >= 4) {
        if (hasTxt) {
            selectUiFontFace(cr, defaultUiFontFamily(),
                             st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                             st.fontBold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, st.fontSize);
            cairo_set_source_rgba(cr, st.fill.r, st.fill.g, st.fill.b, st.fill.a * st.alpha);
            double tx = argD(2);
            double ty = argD(3);
            if (st.textAlign != 0) {
                cairo_text_extents_t ext{};
                cairo_text_extents(cr, txtStr.c_str(), &ext);
                double adv = ext.x_advance > 0.0 ? ext.x_advance : ext.width;
                if (st.textAlign == 1) tx -= adv * 0.5;
                else if (st.textAlign == 2) tx -= adv;
            }
            cairo_move_to(cr, tx, ty);
            cairo_show_text(cr, txtStr.c_str());
            ++n->canvasGen;
            bridge->markWindowDirty();
        }
    } else if (opStr == "measureText" && opArgc >= 2) {
        double w = 0.0;
        if (hasTxt) {
            selectUiFontFace(cr, defaultUiFontFamily(),
                             st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                             st.fontBold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, st.fontSize);
            cairo_text_extents_t ext{};
            cairo_text_extents(cr, txtStr.c_str(), &ext);
            w = ext.x_advance > 0.0 ? ext.x_advance : ext.width;
        }
        return JS_NewFloat64(ctx, w);
    } else if (opStr == "drawImage" && opArgc >= 4) {
        cairo_surface_t *srcSurf = nullptr;
        if (imgSrcNodeId > 0) {
            DomNode *srcNode = bridge->getNode(imgSrcNodeId);
            if (srcNode && srcNode->canvasSurface) {
                cairo_surface_flush(srcNode->canvasSurface);
                srcSurf = srcNode->canvasSurface;
            } else if (srcNode && bridge->window()) {
                auto itSrc = srcNode->attrs.find("src");
                if (itSrc != srcNode->attrs.end() && !itSrc->second.empty()) {
                    srcSurf = bridge->window()->resolveCanvasImageSurface(itSrc->second);
                }
            }
        } else if (hasImgSrc && !imgSrcStr.empty() && bridge->window()) {
            srcSurf = bridge->window()->resolveCanvasImageSurface(imgSrcStr);
        }
        if (srcSurf) {
            const int iw = cairo_image_surface_get_width(srcSurf);
            const int ih = cairo_image_surface_get_height(srcSurf);
            if (iw > 0 && ih > 0) {
                double sx = 0.0, sy = 0.0, sw = static_cast<double>(iw), sh = static_cast<double>(ih);
                double dx = 0.0, dy = 0.0, dw = sw, dh = sh;
                if (opArgc >= 10) {
                    sx = argD(2); sy = argD(3); sw = argD(4); sh = argD(5);
                    dx = argD(6); dy = argD(7); dw = argD(8); dh = argD(9);
                } else if (opArgc >= 6) {
                    dx = argD(2); dy = argD(3); dw = argD(4); dh = argD(5);
                } else {
                    dx = argD(2); dy = argD(3);
                }
                if (sw > 0.0 && sh > 0.0 && dw > 0.0 && dh > 0.0) {
                    cairo_save(cr);
                    cairo_rectangle(cr, dx, dy, dw, dh);
                    cairo_clip(cr);
                    cairo_translate(cr, dx, dy);
                    cairo_scale(cr, dw / sw, dh / sh);
                    cairo_set_source_surface(cr, srcSurf, -sx, -sy);
                    if (cairo_pattern_t *pat = cairo_get_source(cr)) {
                        cairo_pattern_set_filter(pat, st.imageSmoothing ? CAIRO_FILTER_BILINEAR : CAIRO_FILTER_NEAREST);
                    }
                    cairo_paint_with_alpha(cr, st.alpha);
                    cairo_restore(cr);
                    ++n->canvasGen;
                    bridge->markWindowDirty();
                }
            }
        }
    }
    return JS_UNDEFINED;
}

JSValue js_of_canvas_cmd(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    return execCanvasOp(bridge, ctx, id, argc - 1, argv + 1);
}

JSValue js_of_canvas_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2 || !JS_IsArray(ctx, argv[1])) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JSValue lenVal = JS_GetPropertyStr(ctx, argv[1], "length");
    uint32_t batchLen = 0;
    JS_ToUint32(ctx, &batchLen, lenVal);
    JS_FreeValue(ctx, lenVal);

    for (uint32_t i = 0; i < batchLen; ++i) {
        JSValue cmdArr = JS_GetPropertyUint32(ctx, argv[1], i);
        if (JS_IsArray(ctx, cmdArr)) {
            JSValue cLenVal = JS_GetPropertyStr(ctx, cmdArr, "length");
            uint32_t cLen = 0;
            JS_ToUint32(ctx, &cLen, cLenVal);
            JS_FreeValue(ctx, cLenVal);
            if (cLen > 0) {
                uint32_t clamped = std::min<uint32_t>(cLen, 12u);
                JSValue opArgs[12];
                for (uint32_t k = 0; k < clamped; ++k) {
                    opArgs[k] = JS_GetPropertyUint32(ctx, cmdArr, k);
                }
                JSValue r = execCanvasOp(bridge, ctx, id, static_cast<int>(clamped), opArgs);
                JS_FreeValue(ctx, r);
                for (uint32_t k = 0; k < clamped; ++k) {
                    JS_FreeValue(ctx, opArgs[k]);
                }
            }
        }
        JS_FreeValue(ctx, cmdArr);
    }
    return JS_UNDEFINED;
}

JSValue js_of_image_probe(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    JSValue res = JS_NewObject(ctx);
    int w = 0, h = 0;
    bool ok = false;
    if (bridge && bridge->window() && argc >= 1 && JS_IsString(argv[0])) {
        const char *src = JS_ToCString(ctx, argv[0]);
        if (src) {
            if (bridge->window()->resolveCanvasImageSurface(src, &w, &h) != nullptr && w > 0 && h > 0) {
                ok = true;
            }
            JS_FreeCString(ctx, src);
        }
    }
    JS_SetPropertyStr(ctx, res, "ok", JS_NewBool(ctx, ok));
    JS_SetPropertyStr(ctx, res, "width", JS_NewInt32(ctx, w));
    JS_SetPropertyStr(ctx, res, "height", JS_NewInt32(ctx, h));
    return res;
}

JSValue js_of_canvas_get_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 5) return JS_NULL;
    int32_t id = 0, sx = 0, sy = 0, sw = 0, sh = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &sx, argv[1]);
    JS_ToInt32(ctx, &sy, argv[2]);
    JS_ToInt32(ctx, &sw, argv[3]);
    JS_ToInt32(ctx, &sh, argv[4]);
    if (sw <= 0 || sh <= 0 || sw > 4096 || sh > 4096) return JS_NULL;

    const size_t outBytes = static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4ULL;
    std::vector<uint8_t> rgba(outBytes, 0);

    DomNode *n = bridge->getNode(id);
    if (n && n->canvasSurface) {
        cairo_surface_flush(n->canvasSurface);
        const int cw = cairo_image_surface_get_width(n->canvasSurface);
        const int ch = cairo_image_surface_get_height(n->canvasSurface);
        const int stride = cairo_image_surface_get_stride(n->canvasSurface);
        const uint8_t *srcData = cairo_image_surface_get_data(n->canvasSurface);
        if (srcData && cw > 0 && ch > 0) {
            for (int row = 0; row < sh; ++row) {
                int srcY = sy + row;
                if (srcY < 0 || srcY >= ch) continue;
                const uint8_t *srcRow = srcData + static_cast<size_t>(srcY) * static_cast<size_t>(stride);
                uint8_t *dstRow = rgba.data() + static_cast<size_t>(row) * static_cast<size_t>(sw) * 4ULL;
                for (int col = 0; col < sw; ++col) {
                    int srcX = sx + col;
                    if (srcX < 0 || srcX >= cw) continue;
                    const uint8_t *sp = srcRow + static_cast<size_t>(srcX) * 4ULL;
                    uint8_t b = sp[0], g = sp[1], r = sp[2], a = sp[3];
                    if (a > 0 && a < 255) {
                        r = static_cast<uint8_t>(std::min(255, (static_cast<int>(r) * 255) / a));
                        g = static_cast<uint8_t>(std::min(255, (static_cast<int>(g) * 255) / a));
                        b = static_cast<uint8_t>(std::min(255, (static_cast<int>(b) * 255) / a));
                    }
                    uint8_t *dp = dstRow + static_cast<size_t>(col) * 4ULL;
                    dp[0] = r;
                    dp[1] = g;
                    dp[2] = b;
                    dp[3] = a;
                }
            }
        }
    }
    return JS_NewArrayBufferCopy(ctx, rgba.data(), rgba.size());
}

JSValue js_of_canvas_put_image_data(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 7) return JS_UNDEFINED;
    int32_t id = 0, byteOff = 0, iw = 0, ih = 0, dx = 0, dy = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    JS_ToInt32(ctx, &byteOff, argv[2]);
    JS_ToInt32(ctx, &iw, argv[3]);
    JS_ToInt32(ctx, &ih, argv[4]);
    JS_ToInt32(ctx, &dx, argv[5]);
    JS_ToInt32(ctx, &dy, argv[6]);
    if (iw <= 0 || ih <= 0 || iw > 4096 || ih > 4096 || byteOff < 0) return JS_UNDEFINED;

    size_t bufLen = 0;
    uint8_t *bufPtr = JS_GetArrayBuffer(ctx, &bufLen, argv[1]);
    if (!bufPtr || static_cast<size_t>(byteOff) > bufLen) return JS_UNDEFINED;
    const size_t needBytes = static_cast<size_t>(iw) * static_cast<size_t>(ih) * 4ULL;
    if (bufLen - static_cast<size_t>(byteOff) < needBytes) return JS_UNDEFINED;
    const uint8_t *rgba = bufPtr + static_cast<size_t>(byteOff);

    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;

    int cw = n->attrs.count("width") ? std::max(1, std::atoi(n->attrs["width"].c_str()))
                                     : std::max(1, static_cast<int>(n->layout.w > 0 ? n->layout.w : iw));
    int ch = n->attrs.count("height") ? std::max(1, std::atoi(n->attrs["height"].c_str()))
                                      : std::max(1, static_cast<int>(n->layout.h > 0 ? n->layout.h : ih));
    DomBridge::CanvasDrawState &st = bridge->canvasState(id);
    if (!n->canvasSurface ||
        cairo_image_surface_get_width(n->canvasSurface) != cw ||
        cairo_image_surface_get_height(n->canvasSurface) != ch) {
        if (st.cr) {
            cairo_destroy(st.cr);
            st.cr = nullptr;
        }
        if (n->canvasSurface) cairo_surface_destroy(n->canvasSurface);
        n->canvasSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
        st.cr = cairo_create(n->canvasSurface);
    }
    if (!n->canvasSurface) return JS_UNDEFINED;

    cairo_surface_flush(n->canvasSurface);
    uint8_t *dstData = cairo_image_surface_get_data(n->canvasSurface);
    const int dstStride = cairo_image_surface_get_stride(n->canvasSurface);
    if (dstData) {
        for (int row = 0; row < ih; ++row) {
            int dstY = dy + row;
            if (dstY < 0 || dstY >= ch) continue;
            uint8_t *dstRow = dstData + static_cast<size_t>(dstY) * static_cast<size_t>(dstStride);
            const uint8_t *srcRow = rgba + static_cast<size_t>(row) * static_cast<size_t>(iw) * 4ULL;
            for (int col = 0; col < iw; ++col) {
                int dstX = dx + col;
                if (dstX < 0 || dstX >= cw) continue;
                const uint8_t *sp = srcRow + static_cast<size_t>(col) * 4ULL;
                uint8_t r = sp[0], g = sp[1], b = sp[2], a = sp[3];
                if (a < 255) {
                    r = static_cast<uint8_t>((static_cast<unsigned>(r) * a + 127u) / 255u);
                    g = static_cast<uint8_t>((static_cast<unsigned>(g) * a + 127u) / 255u);
                    b = static_cast<uint8_t>((static_cast<unsigned>(b) * a + 127u) / 255u);
                }
                uint8_t *dp = dstRow + static_cast<size_t>(dstX) * 4ULL;
                dp[0] = b;
                dp[1] = g;
                dp[2] = r;
                dp[3] = a;
            }
        }
        cairo_surface_mark_dirty(n->canvasSurface);
        ++n->canvasGen;
        bridge->markWindowDirty();
    }
    return JS_UNDEFINED;
}

JSValue js_of_video_cmd(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2) return JS_FALSE;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);
    const char *cmd = JS_ToCString(ctx, argv[1]);
    if (!cmd) return JS_FALSE;
    double arg = 0.0;
    if (argc >= 3 && (JS_IsNumber(argv[2]) || JS_IsBool(argv[2]) || JS_IsString(argv[2]))) {
        JS_ToFloat64(ctx, &arg, argv[2]);
    }
    std::string cmdStr(cmd);
    JS_FreeCString(ctx, cmd);
    return JS_NewBool(ctx, bridge->handleVideoCommand(id, cmdStr, arg));
}

JSValue js_of_storage_get(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_NULL;
    const char *k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_NULL;
    bool found = false;
    std::string val = bridge->storageGet(k, found);
    JS_FreeCString(ctx, k);
    if (!found) return JS_NULL;
    return JS_NewString(ctx, val.c_str());
}

JSValue js_of_storage_set(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    const char *k = JS_ToCString(ctx, argv[0]);
    const char *v = JS_ToCString(ctx, argv[1]);
    if (k) {
        bridge->storageSet(k, v ? v : "");
    }
    if (k) JS_FreeCString(ctx, k);
    if (v) JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

JSValue js_of_storage_remove(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return JS_UNDEFINED;
    const char *k = JS_ToCString(ctx, argv[0]);
    if (k) {
        bridge->storageRemove(k);
        JS_FreeCString(ctx, k);
    }
    return JS_UNDEFINED;
}

JSValue js_of_storage_clear(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    if (DomBridge *bridge = DomBridge::fromContext(ctx)) {
        bridge->storageClear();
    }
    return JS_UNDEFINED;
}

JSValue js_of_storage_keys(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSValue arr = JS_NewArray(ctx);
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge) return arr;
    auto keys = bridge->storageKeys();
    for (uint32_t i = 0; i < keys.size(); ++i) {
        JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, keys[i].c_str()));
    }
    return arr;
}

JSValue js_of_set_viewport(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 1) return JS_UNDEFINED;
    double w = 0.0;
    if (JS_ToFloat64(ctx, &w, argv[0]) == 0 && w > 0.0) {
        bridge->setDesignViewportWidth(static_cast<float>(w));
    }
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        double h = 0.0;
        if (JS_ToFloat64(ctx, &h, argv[1]) == 0 && h > 0.0) {
            bool scaleByH = (argc >= 3) ? (JS_ToBool(ctx, argv[2]) > 0) : bridge->isScaleByHeight();
            bridge->setDesignViewportHeight(static_cast<float>(h), scaleByH);
        }
    }
    return JS_UNDEFINED;
}

JSValue js_of_show_toast(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || !bridge->isForeground()) return JS_UNDEFINED;
    const char *msg = JS_ToCString(ctx, argv[0]);
    int32_t dur = 2200;
    if (argc > 1) JS_ToInt32(ctx, &dur, argv[1]);
    if (msg) {
        bridge->window()->showToast(msg, dur);
        JS_FreeCString(ctx, msg);
    }
    return JS_UNDEFINED;
}

JSValue js_of_is_ime_active(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    return JS_NewBool(ctx, bridge && bridge->isForeground() && bridge->window()->isImeActive());
}

JSValue js_of_is_node_mounted(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 1) return JS_FALSE;
    int32_t id = 0;
    if (JS_ToInt32(ctx, &id, argv[0]) != 0 || id <= 0) return JS_FALSE;
    return JS_NewBool(ctx, bridge->isNodeInActiveTree(id));
}

JSValue js_of_open_ime(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || !bridge->isForeground() || argc < 1) return JS_FALSE;
    const char *uuidS = JS_ToCString(ctx, argv[0]);
    const char *initS = (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1]))
                            ? JS_ToCString(ctx, argv[1])
                            : nullptr;
    const char *phS = (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2]))
                          ? JS_ToCString(ctx, argv[2])
                          : nullptr;
    int32_t maxLen = -1;
    if (argc >= 4) JS_ToInt32(ctx, &maxLen, argv[3]);

    std::string uuid(uuidS ? uuidS : "of-ime");
    std::string initVal(initS ? initS : "");
    std::string placeholder(phS ? phS : "");
    if (uuidS) JS_FreeCString(ctx, uuidS);
    if (initS) JS_FreeCString(ctx, initS);
    if (phS) JS_FreeCString(ctx, phS);

    const uint64_t ctxGen = bridge->contextGeneration();
    bridge->window()->openIme(
        uuid, initVal, placeholder, maxLen,
        [ctx, ctxGen](const std::string &cbUuid, const std::string &finalText, bool confirmed) {
            DomBridge *b = DomBridge::fromContext(ctx);
            if (!b || b->contextGeneration() != ctxGen) return;
            JSValue global = JS_GetGlobalObject(ctx);
            JSValue fn = JS_GetPropertyStr(ctx, global, "__of_invoke_ime_cb");
            if (JS_IsFunction(ctx, fn)) {
                JSValue args[3] = {
                    JS_NewString(ctx, cbUuid.c_str()),
                    JS_NewString(ctx, finalText.c_str()),
                    JS_NewBool(ctx, confirmed)
                };
                JSValue r = JS_Call(ctx, fn, global, 3, args);
                if (JS_IsException(r)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                } else {
                    JS_FreeValue(ctx, r);
                }
                for (int i = 0; i < 3; ++i) JS_FreeValue(ctx, args[i]);
                drainPendingMicrotasks(ctx);
            }
            JS_FreeValue(ctx, fn);
            JS_FreeValue(ctx, global);
        },
        0, ctx);
    return JS_TRUE;
}

JSValue js_of_open_element_ime(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || !bridge->isForeground() || argc < 4) return JS_UNDEFINED;
    int32_t nid = 0, maxLen = -1;
    JS_ToInt32(ctx, &nid, argv[0]);
    const char *val = JS_ToCString(ctx, argv[1]);
    const char *ph = JS_ToCString(ctx, argv[2]);
    JS_ToInt32(ctx, &maxLen, argv[3]);

    std::string initVal = val ? val : "";
    std::string placeholder = ph ? ph : "";
    if (val) JS_FreeCString(ctx, val);
    if (ph) JS_FreeCString(ctx, ph);

    if (!bridge->isNodeInActiveTree(nid)) return JS_UNDEFINED;

    int initialPage = 0;
    if (DomNode *n = bridge->getNode(nid)) {
        auto it = n->attrs.find("type");
        if (it != n->attrs.end()) {
            const std::string &t = it->second;
            if (t == "number" || t == "digit" || t == "tel" || t == "phone") {
                initialPage = 2;
            } else if (t == "password" || t == "email" || t == "url") {
                initialPage = 3;
            }
        }
    }

    const uint64_t ctxGen = bridge->contextGeneration();
    bridge->window()->openIme(
        "dom-ime-" + std::to_string(nid), initVal, placeholder, maxLen,
        [ctx, ctxGen, nid](const std::string &, const std::string &finalText, bool confirmed) {
            DomBridge *b = DomBridge::fromContext(ctx);
            if (!confirmed || !b || b->contextGeneration() != ctxGen) return;
            if (DomNode *n = b->getNode(nid)) {
                n->attrs["value"] = finalText;
                b->markWindowDirty();
            }
            JSValue global = JS_GetGlobalObject(ctx);
            JSValue fn = JS_GetPropertyStr(ctx, global, "__of_dispatch_dom_event");
            if (JS_IsFunction(ctx, fn)) {
                for (const char *evType : {"input", "change"}) {
                    JSValue extra = JS_NewObject(ctx);
                    JS_SetPropertyStr(ctx, extra, "value", JS_NewString(ctx, finalText.c_str()));
                    JSValue args[6] = {
                        JS_NewInt32(ctx, nid),
                        JS_NewString(ctx, evType),
                        JS_NewFloat64(ctx, 0),
                        JS_NewFloat64(ctx, 0),
                        JS_NewBool(ctx, false),
                        extra
                    };
                    JSValue r = JS_Call(ctx, fn, global, 6, args);
                    JS_FreeValue(ctx, r);
                    for (int i = 0; i < 6; ++i) JS_FreeValue(ctx, args[i]);
                }
                drainPendingMicrotasks(ctx);
            }
            JS_FreeValue(ctx, fn);
            JS_FreeValue(ctx, global);
        },
        initialPage,
        ctx);
    return JS_UNDEFINED;
}

JSValue js_of_require_jsapi(JSContext *ctx, JSValueConst, int, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name || !name[0]) {
        if (name) JS_FreeCString(ctx, name);
        return JS_UNDEFINED;
    }
    std::string modName(name);
    JS_FreeCString(ctx, name);

    JQuickCModuleLoaderFn loader = bridge ? bridge->findCModuleLoader(modName) : nullptr;
    if (!loader) loader = JQuick::findCModuleLoader(modName.c_str());
    if (!loader) {
        if (isCompatAuditEnabled()) {
            recordCompatIssue("missing_jsapi_module", modName,
                              "require/$falcon.jsapi", bridge ? bridge->appId() : "");
            if (isCompatAuditMockEnabled()) {
                JSValue global = JS_GetGlobalObject(ctx);
                JSValue mockFn = JS_GetPropertyStr(ctx, global, "__of_make_audit_mock_module");
                JSValue mockObj = JS_UNDEFINED;
                if (JS_IsFunction(ctx, mockFn)) {
                    JSValue arg = JS_NewString(ctx, modName.c_str());
                    mockObj = JS_Call(ctx, mockFn, global, 1, &arg);
                    JS_FreeValue(ctx, arg);
                    if (JS_IsException(mockObj)) {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                        mockObj = JS_UNDEFINED;
                    }
                }
                JS_FreeValue(ctx, mockFn);
                JS_FreeValue(ctx, global);
                return mockObj;
            }
        }
        return JS_UNDEFINED;
    }

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue cache = JS_GetPropertyStr(ctx, global, "__of_cmod_cache");
    if (!JS_IsObject(cache)) {
        JS_FreeValue(ctx, cache);
        cache = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, global, "__of_cmod_cache", JS_DupValue(ctx, cache));
    }
    JSValue hit = JS_GetPropertyStr(ctx, cache, modName.c_str());
    if (!JS_IsUndefined(hit)) {
        JS_FreeValue(ctx, cache);
        JS_FreeValue(ctx, global);
        return hit;
    }
    JS_FreeValue(ctx, hit);

    std::string snippet =
        "import * as _m from '" + modName + "';\n"
        "globalThis.__of_cmod_cache['" + modName + "'] = (_m && _m.default) ? Object.assign({}, _m, _m.default) : _m;\n";
    JSValue evalRes = JS_Eval(ctx, snippet.c_str(), snippet.size(), "<require_jsapi>", JS_EVAL_TYPE_MODULE);
    if (JS_IsException(evalRes)) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
    }
    JS_FreeValue(ctx, evalRes);
    drainPendingMicrotasks(ctx);

    JSValue out = JS_GetPropertyStr(ctx, cache, modName.c_str());
    if (isCompatAuditEnabled() && JS_IsObject(out)) {
        attachCompatAuditProto(ctx, out, ("jsapi:" + modName).c_str());
    }
    JS_FreeValue(ctx, cache);
    JS_FreeValue(ctx, global);
    return out;
}

JSValue js_of_compat_audit_mode(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    return JS_NewInt32(ctx, static_cast<int32_t>(compatAuditMode()));
}

JSValue js_of_disasm(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!ctx || argc < 1) return JS_NewString(ctx, "");
    bool rec = (argc >= 2) ? (JS_ToBool(ctx, argv[1]) > 0) : false;
    return JS_DumpFunctionBytecodeToString(ctx, argv[0], rec ? 1 : 0);
}

JSValue js_of_report_compat_issue(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (!isCompatAuditEnabled() || argc < 2) return JS_UNDEFINED;
    DomBridge *bridge = DomBridge::fromContext(ctx);
    const char *cat = JS_ToCString(ctx, argv[0]);
    const char *item = JS_ToCString(ctx, argv[1]);
    const char *detail = (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2]))
                             ? JS_ToCString(ctx, argv[2])
                             : nullptr;
    const char *stack = (argc >= 4 && !JS_IsUndefined(argv[3]) && !JS_IsNull(argv[3]))
                            ? JS_ToCString(ctx, argv[3])
                            : nullptr;
    if (cat && item) {
        recordCompatIssue(cat, item, detail ? detail : "",
                          bridge ? bridge->appId() : "",
                          stack ? stack : "");
    }
    if (cat) JS_FreeCString(ctx, cat);
    if (item) JS_FreeCString(ctx, item);
    if (detail) JS_FreeCString(ctx, detail);
    if (stack) JS_FreeCString(ctx, stack);
    return JS_UNDEFINED;
}

JSValue js_of_launch_app(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    const char *appId = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
    const char *page = argc > 1 ? JS_ToCString(ctx, argv[1]) : nullptr;
    bool ok = false;
    if (bridge && appId) {
        std::string aid(appId);
        std::string pg(page ? page : "index");
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue req = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, req, "appId", JS_NewString(ctx, aid.c_str()));
        JS_SetPropertyStr(ctx, req, "page", JS_NewString(ctx, pg.c_str()));
        JS_SetPropertyStr(ctx, global, "__of_pending_launch", req);
        JS_FreeValue(ctx, global);
        bridge->markPendingNav();
        ok = true;
    }
    if (appId) JS_FreeCString(ctx, appId);
    if (page) JS_FreeCString(ctx, page);
    return JS_NewBool(ctx, ok);
}

JSValue js_of_exit_app(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__of_pending_exit", JS_TRUE);
    JS_FreeValue(ctx, global);
    if (DomBridge *bridge = DomBridge::fromContext(ctx)) {
        bridge->markPendingNav();
    }
    return JS_UNDEFINED;
}

JSValue js_of_close_app(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc > 0 && JS_IsString(argv[0])) {
        const char *target = JS_ToCString(ctx, argv[0]);
        std::string targetId = target ? target : "";
        if (target) JS_FreeCString(ctx, target);
        if (!targetId.empty()) {
            DomBridge *bridge = DomBridge::fromContext(ctx);
            if (!bridge || targetId != bridge->appId()) {
                JQuick::closeAppForce(targetId, true);
                return JS_UNDEFINED;
            }
        }
    }
    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "__of_pending_close", JS_TRUE);
    JS_FreeValue(ctx, global);
    if (DomBridge *bridge = DomBridge::fromContext(ctx)) {
        bridge->markPendingNav();
    }
    return JS_UNDEFINED;
}

JSValue js_of_sync_custom_env(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    const char *ks = JS_ToCString(ctx, argv[0]);
    if (!ks || !ks[0]) {
        if (ks) JS_FreeCString(ctx, ks);
        return JS_UNDEFINED;
    }
    std::string key(ks);
    JS_FreeCString(ctx, ks);

    if (JS_IsBool(argv[1])) {
        JQuick::setCustomEnvBool(key, JS_ToBool(ctx, argv[1]) != 0);
    } else if (JS_IsNumber(argv[1])) {
        double dv = 0.0;
        if (JS_ToFloat64(ctx, &dv, argv[1]) == 0) {
            int32_t iv = 0;
            if (JS_ToInt32(ctx, &iv, argv[1]) == 0 && static_cast<double>(iv) == dv) {
                JQuick::setCustomEnvInt(key, iv);
            } else {
                JQuick::setCustomEnvDouble(key, dv);
            }
        }
    } else if (JS_IsString(argv[1])) {
        const char *vs = JS_ToCString(ctx, argv[1]);
        if (vs) {
            JQuick::setCustomEnvString(key, vs);
            JS_FreeCString(ctx, vs);
        }
    } else if (JS_IsObject(argv[1])) {
        JSValue jv = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
        const char *js = JS_ToCString(ctx, jv);
        if (js) {
            JQuick::setCustomEnvJson(key, js);
            JS_FreeCString(ctx, js);
        }
        JS_FreeValue(ctx, jv);
    }
    return JS_UNDEFINED;
}

} // namespace

DomBridge *DomBridge::fromContext(JSContext *ctx) {
    if (!ctx) return nullptr;
    std::lock_guard<std::mutex> lk(g_bridgeRegistryMutex);
    auto it = g_bridgeRegistry.find(ctx);
    return (it != g_bridgeRegistry.end()) ? it->second : nullptr;
}

DomBridge::DomBridge(WlCairoWindow *window) : mWindow(window) {}

DomBridge::~DomBridge() {
    detachContext();
}

void DomBridge::setForeground(bool fg) {
    mIsForeground = fg;
    if (!fg) {
        mPointerDown = false;
        mSeenMove = false;
        mDragging = false;
        mDownNodeId = 0;
        mRawDownNodeId = 0;
        mScrollNodeId = 0;
        mSeekbarNodeId = 0;
        mSeekbarDragging = false;
        mClickValid = false;
        mClickTargetId = 0;
        mLongPressNodeId = 0;
        mLongPressFired = false;
        mAbsorbedFlingTap = false;
        mTouchCancelledToChild = false;
        mDownHasTouchListener = false;
        mVelTracker.reset();
        cancelScrollAnimation();
    } else if (mWindow) {
        mWindow->setAppWorkspace(mWorkspaceDir, mDataDir, mAppId);
        if (mActiveRoot) mActiveRoot->markLayoutDirty();
        mWindow->markDirty();
    }
}

void DomBridge::markWindowDirty() {
    if (mIsForeground && mWindow) {
        mWindow->markDirty();
    }
}

void DomBridge::invalidateAllLayouts() {
    for (auto &kv : mNodes) {
        if (DomNode *n = kv.second.get()) {
            n->intrinsicDirty = true;
            n->subtreeLayoutDirty = true;
            n->layoutValid = false;
            n->intrinsicCache[0].valid = false;
            n->intrinsicCache[1].valid = false;
        }
    }
    markWindowDirty();
}

void DomBridge::setCoreCModuleLoaders(std::map<std::string, JQuickCModuleLoaderFn> loaders) {
    mCoreCModLoaders = std::move(loaders);
}

void DomBridge::setCModuleLoaders(std::map<std::string, JQuickCModuleLoaderFn> loaders) {
    mCModLoaders = std::move(loaders);
}

void DomBridge::mergeCModuleLoaders(const std::map<std::string, JQuickCModuleLoaderFn> &loaders) {
    for (const auto &kv : loaders) {
        if (!kv.first.empty() && kv.second && mCModLoaders.find(kv.first) == mCModLoaders.end()) {
            mCModLoaders.emplace(kv.first, kv.second);
        }
    }
}

JQuickCModuleLoaderFn DomBridge::findCModuleLoader(const std::string &name) const {
    auto it = mCModLoaders.find(name);
    return (it != mCModLoaders.end()) ? it->second : nullptr;
}

bool DomBridge::isExternalCModuleLoader(const std::string &name, JQuickCModuleLoaderFn fn) const {
    if (!fn) return false;
    if (isBuiltinSystemCModuleLoader(fn)) return false;
    auto it = mCoreCModLoaders.find(name);
    return (it == mCoreCModLoaders.end() || it->second != fn);
}

void DomBridge::saveKvStore() {
    if (mStorageFilePath.empty()) return;
    std::string tmp = mStorageFilePath + ".tmp";
    FILE *fp = fopen(tmp.c_str(), "wb");
    if (!fp) return;
    fputs("{\n", fp);
    size_t idx = 0;
    for (const auto &kv : mKvStore) {
        fprintf(fp, "  \"%s\": \"%s\"%s\n",
                jsonEscape(kv.first).c_str(),
                jsonEscape(kv.second).c_str(),
                (++idx < mKvStore.size()) ? "," : "");
    }
    fputs("}\n", fp);
    fclose(fp);
    rename(tmp.c_str(), mStorageFilePath.c_str());
    mKvDirty = false;
}

void DomBridge::flushKvStoreNow() {
    mKvFlushScheduled = false;
    if (mKvDirty) {
        saveKvStore();
    }
}

void DomBridge::scheduleKvFlush() {
    mKvDirty = true;
    if (mKvFlushScheduled || !mCtx) return;
    auto looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
    if (!looper.get()) {
        flushKvStoreNow();
        return;
    }
    mKvFlushScheduled = true;
    JSContext *ctx = mCtx;
    class FlushKvTask : public JQuick::Task {
    public:
        JSContext *c;
        explicit FlushKvTask(JSContext *ctx_) : c(ctx_) {}
        void run() override {
            if (DomBridge *b = DomBridge::fromContext(c)) {
                b->flushKvStoreNow();
            }
        }
    };
    looper->enqueueAt(new FlushKvTask(ctx), jquick_get_current_time() + 300, 0);
}

void DomBridge::loadKvStore(JSContext *ctx, const std::string &path) {
    flushKvStoreNow();
    mKvStore.clear();
    mKvDirty = false;
    mKvFlushScheduled = false;
    mStorageFilePath = path;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return;
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (content.empty() || !ctx) return;
    JSValue parsed = JS_ParseJSON(ctx, content.c_str(), content.size(), "<kv>");
    if (JS_IsObject(parsed)) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, parsed, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (uint32_t i = 0; i < len; ++i) {
                const char *k = JS_AtomToCString(ctx, tab[i].atom);
                JSValue v = JS_GetProperty(ctx, parsed, tab[i].atom);
                const char *vs = JS_ToCString(ctx, v);
                if (k && vs) mKvStore[k] = vs;
                if (vs) JS_FreeCString(ctx, vs);
                if (k) JS_FreeCString(ctx, k);
                JS_FreeValue(ctx, v);
                JS_FreeAtom(ctx, tab[i].atom);
            }
            js_free(ctx, tab);
        }
    }
    JS_FreeValue(ctx, parsed);
}

std::string DomBridge::storageGet(const std::string &key, bool &found) const {
    auto it = mKvStore.find(key);
    if (it == mKvStore.end()) {
        found = false;
        return {};
    }
    found = true;
    return it->second;
}

void DomBridge::storageSet(const std::string &key, std::string val) {
    auto it = mKvStore.find(key);
    if (it == mKvStore.end() || it->second != val) {
        mKvStore[key] = std::move(val);
        scheduleKvFlush();
    }
}

void DomBridge::storageRemove(const std::string &key) {
    if (mKvStore.erase(key) > 0) {
        scheduleKvFlush();
    }
}

void DomBridge::storageClear() {
    if (!mKvStore.empty()) {
        mKvStore.clear();
        scheduleKvFlush();
    }
}

std::vector<std::string> DomBridge::storageKeys() const {
    std::vector<std::string> keys;
    keys.reserve(mKvStore.size());
    for (const auto &kv : mKvStore) {
        keys.push_back(kv.first);
    }
    return keys;
}

float DomBridge::pxScale() const {
    if (mScaleByHeight && mDesignViewportHeight > 1.0f) {
        float defH = static_cast<float>(activeDeviceProfile().screenHeight);
        float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : defH;
        return vh / mDesignViewportHeight;
    }
    float defW = static_cast<float>(activeDeviceProfile().screenWidth);
    float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : defW;
    float dw = mDesignViewportWidth > 0.0f ? mDesignViewportWidth : vw;
    return vw / dw;
}

void DomBridge::setDesignViewportWidth(float width) {
    float clamped = std::clamp(width, 200.0f, 3840.0f);
    if (std::fabs(clamped - mDesignViewportWidth) < 0.01f && !mScaleByHeight) return;
    mDesignViewportWidth = clamped;
    mScaleByHeight = false;
    mStyleCache.clear();
    if (mActiveRoot) {
        mActiveRoot->markLayoutDirty();
    }
    markWindowDirty();
}

void DomBridge::setDesignViewportHeight(float height, bool scalePxByHeight) {
    float clamped = std::clamp(height, 60.0f, 2160.0f);
    if (std::fabs(clamped - mDesignViewportHeight) < 0.01f && mScaleByHeight == scalePxByHeight) return;
    mDesignViewportHeight = clamped;
    mScaleByHeight = scalePxByHeight;
    mStyleCache.clear();
    if (mActiveRoot) {
        mActiveRoot->markLayoutDirty();
    }
    markWindowDirty();
}

void DomBridge::cancelTimer(int id) {
    if (id > 0) mCancelledTimers.insert(id);
}

bool DomBridge::consumeCancelledTimer(int id) {
    auto it = mCancelledTimers.find(id);
    if (it == mCancelledTimers.end()) return false;
    mCancelledTimers.erase(it);
    return true;
}

void DomBridge::uncancelTimer(int id) {
    mCancelledTimers.erase(id);
}

void DomBridge::attachProxyMetadata(const std::string &appId,
                                    const std::string &workspaceDir,
                                    const std::string &dataDir,
                                    bool foreground) {
    mAppId = appId;
    mWorkspaceDir = workspaceDir;
    mDataDir = dataDir;
    mIsForeground = foreground;
    mHasPendingNavFlags = false;
    if (foreground && mWindow) {
        mWindow->setAppWorkspace(workspaceDir, dataDir, appId);
    }
}

void DomBridge::attachContext(JSContext *ctx, const std::string &vueRuntimeJs,
                              const std::string &appId, const std::string &workspaceDir,
                              const std::string &dataDir, bool foreground) {
    detachContext();
    const auto &prof = activeDeviceProfile();
    mCtx = ctx;
    mContextGen = g_nextDomBridgeContextGen.fetch_add(1, std::memory_order_relaxed);
    mAppId = appId;
    mWorkspaceDir = workspaceDir;
    mDataDir = dataDir;
    mIsForeground = foreground;
    mHasPendingNavFlags = false;
    mDesignViewportWidth = mWindow ? static_cast<float>(mWindow->logicalWidth())
                                   : static_cast<float>(prof.screenWidth);
    mSeekbarNodeId = 0;
    mScrollStartedEmitted = false;
    mCancelledTimers.clear();
    ensureDomNodeGcClass(JS_GetRuntime(ctx));
    registerBridgeContext(ctx, this);
    if (mIsForeground) {
        setCompatAuditCurrentApp(appId);
        if (mWindow) mWindow->setAppWorkspace(workspaceDir, dataDir, appId);
    }
    JQuick::registerCompatAuditObjectHook([](JSContext *c, JSValueConst obj, const char *label) {
        attachCompatAuditProto(c, obj, label);
    });

    JQuick::registerSeekbarDraggingQuery([](JSContext *c) -> bool {
        DomBridge *dom = DomBridge::fromContext(c);
        return dom && dom->isDraggingSeekbar();
    });

    if (prof.quirks.interceptStockTextEdit) {
        JQuick::registerTextEditHooks(
            [](JSContext *c, const std::string &uuid, const std::string &initText,
               const std::string &placeholder, int32_t maxLen, int initialPage,
               std::function<void(const std::string &, const std::string &)> onFinish) -> bool {
                DomBridge *dom = DomBridge::fromContext(c);
                if (!dom || !dom->isForeground() || !dom->window()) return false;
                const uint64_t ctxGen = dom->contextGeneration();
                dom->window()->openIme(
                    uuid, initText, placeholder, maxLen,
                    [c, ctxGen, onFinish = std::move(onFinish)](const std::string &id,
                                                                const std::string &finalText,
                                                                bool confirmed) {
                        DomBridge *d = DomBridge::fromContext(c);
                        if (!d || d->contextGeneration() != ctxGen) return;
                        size_t cpCount = 0;
                        for (unsigned char ch : finalText) {
                            if ((ch & 0xC0) != 0x80) ++cpCount;
                        }
                        std::string jsonPayload =
                            std::string("{\"text\":\"") + jsonEscape(finalText) +
                            "\",\"editConfirmed\":" + (confirmed ? "true" : "false") +
                            ",\"editCanceled\":" + (confirmed ? "false" : "true") +
                            ",\"cursorIndex\":" + std::to_string(cpCount) + "}";
                        if (onFinish) {
                            onFinish(id, jsonPayload);
                        }
                        JSValue global = JS_GetGlobalObject(c);
                        JSValue falcon = JS_GetPropertyStr(c, global, "$falcon");
                        if (JS_IsObject(falcon)) {
                            JSValue trig = JS_GetPropertyStr(c, falcon, "trigger");
                            if (JS_IsFunction(c, trig)) {
                                JSValue evObj = JS_ParseJSON(c, jsonPayload.c_str(),
                                                             jsonPayload.size(), "<ime_ev>");
                                JSValue tArgs[2] = {JS_NewString(c, "textEditFinished"), evObj};
                                JSValue r = JS_Call(c, trig, falcon, 2, tArgs);
                                JS_FreeValue(c, r);
                                JS_FreeValue(c, tArgs[0]);
                                JS_FreeValue(c, tArgs[1]);
                            }
                            JS_FreeValue(c, trig);
                        }
                        JS_FreeValue(c, falcon);
                        JS_FreeValue(c, global);
                        drainPendingMicrotasks(c);
                        d->markWindowDirty();
                    },
                    initialPage,
                    c);
                return true;
            },
            [](JSContext *c, const std::string &uuid) -> bool {
                DomBridge *dom = DomBridge::fromContext(c);
                if (!dom || !dom->window()) return false;
                dom->window()->closeIme(uuid, /*invokeCancel=*/true);
                dom->markWindowDirty();
                return true;
            });
    } else {
        JQuick::registerTextEditHooks(nullptr, nullptr);
    }

    mkdirsRecursive(dataDir);
    loadKvStore(ctx, dataDir + "/kv_storage.json");

    int scrW = mWindow ? mWindow->logicalWidth() : prof.screenWidth;
    int scrH = mWindow ? mWindow->logicalHeight() : prof.screenHeight;
    std::string platId = prof.platformId;
    JQuick::getEnv(platId);
    std::string devModel = prof.deviceModel;
    JQuick::getCustomEnvString("deviceModel", devModel);
    std::string themeName = prof.theme.empty() ? deriveThemeFromPlatformId(platId) : prof.theme;

    JSValue global = JS_GetGlobalObject(ctx);
    JS_SetPropertyStr(ctx, global, "$appid", JS_NewString(ctx, appId.c_str()));
    JS_SetPropertyStr(ctx, global, "$workspace", JS_NewString(ctx, workspaceDir.c_str()));
    JS_SetPropertyStr(ctx, global, "$dataDir", JS_NewString(ctx, dataDir.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_screenWidth", JS_NewInt32(ctx, scrW));
    JS_SetPropertyStr(ctx, global, "__of_screenHeight", JS_NewInt32(ctx, scrH));
    JS_SetPropertyStr(ctx, global, "__of_platform", JS_NewString(ctx, platId.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_theme", JS_NewString(ctx, themeName.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_deviceModel", JS_NewString(ctx, devModel.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_shortModel", JS_NewString(ctx, prof.shortModel.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_osName", JS_NewString(ctx, prof.osName.c_str()));
    JS_SetPropertyStr(ctx, global, "__of_engineVersion", JS_NewString(ctx, kOpenFalconVersion));
    JS_SetPropertyStr(ctx, global, "__of_apiLevel", JS_NewInt32(ctx, kOpenFalconApiLevel));
    JS_SetPropertyStr(ctx, global, "__of_tier", JS_NewString(ctx, runtimeDeviceTier(prof).c_str()));
    JS_SetPropertyStr(ctx, global, "__of_js_log_verbose", JS_NewBool(ctx, isVerboseJsLogEnabled()));

    static std::mutex sEnvJsonMtx;
    static bool sEnvJsonLoaded = false;
    static std::string sCachedCustomEnvJson;
    std::string customEnvJson;
    {
        std::lock_guard<std::mutex> lk(sEnvJsonMtx);
        if (!sEnvJsonLoaded) {
            for (const char *envPath : {"/userdisk/miniapp/resources/env.json", "/etc/miniapp/resources/env.json"}) {
                std::ifstream eifs(envPath, std::ios::binary);
                if (eifs.is_open()) {
                    std::ostringstream eoss;
                    eoss << eifs.rdbuf();
                    if (!eoss.str().empty()) {
                        sCachedCustomEnvJson = eoss.str();
                        break;
                    }
                }
            }
            sEnvJsonLoaded = true;
        }
        customEnvJson = sCachedCustomEnvJson;
    }
    JS_SetPropertyStr(ctx, global, "__of_customEnvJson", JS_NewString(ctx, customEnvJson.c_str()));
    std::string runtimeCustomEnvJson = JQuick::exportCustomEnvJson();
    JS_SetPropertyStr(ctx, global, "__of_runtimeCustomEnvJson", JS_NewString(ctx, runtimeCustomEnvJson.c_str()));

    auto regFn = [&](const char *name, JSCFunction *fn, int nargs) {
        JS_SetPropertyStr(ctx, global, name, JS_NewCFunction(ctx, fn, name, nargs));
    };
    regFn("__of_log", js_of_log, 2);
    regFn("__of_monotonic_ms", js_of_monotonic_ms, 0);
    regFn("__of_schedule_timer", js_of_schedule_timer, 4);
    regFn("__of_cancel_timer", js_of_cancel_timer, 1);
    regFn("__of_create_node", js_of_create_node, 1);
    regFn("__of_create_text", js_of_create_text, 1);
    regFn("__of_create_comment", js_of_create_comment, 1);
    regFn("__of_bind_node_gc", js_of_bind_node_gc, 1);
    regFn("__of_destroy_subtree", js_of_destroy_subtree, 1);
    regFn("__of_reload_image", js_of_reload_image, 1);
    regFn("__of_insert_before", js_of_insert_before, 3);
    regFn("__of_remove_child", js_of_remove_child, 2);
    regFn("__of_set_attr", js_of_set_attr, 3);
    regFn("__of_set_text", js_of_set_text, 2);
    regFn("__of_apply_style_Batch", js_of_apply_style_batch, 3);
    regFn("__of_apply_cached_style", js_of_apply_cached_style, 2);
    regFn("__of_set_event_flag", js_of_set_event_flag, 3);
    regFn("__of_get_rect", js_of_get_rect, 1);
    regFn("__of_set_active_root", js_of_set_active_root, 2);
    regFn("__of_scroll_to_node", js_of_scroll_to_node, 2);
    regFn("__of_canvas_cmd", js_of_canvas_cmd, 11);
    regFn("__of_canvas_batch", js_of_canvas_batch, 2);
    regFn("__of_image_probe", js_of_image_probe, 1);
    regFn("__of_canvas_get_image_data", js_of_canvas_get_image_data, 5);
    regFn("__of_canvas_put_image_data", js_of_canvas_put_image_data, 7);
    regFn("__of_video_cmd", js_of_video_cmd, 3);
    regFn("__of_storage_get", js_of_storage_get, 1);
    regFn("__of_storage_set", js_of_storage_set, 2);
    regFn("__of_storage_remove", js_of_storage_remove, 1);
    regFn("__of_storage_clear", js_of_storage_clear, 0);
    regFn("__of_storage_keys", js_of_storage_keys, 0);
    regFn("__of_set_viewport", js_of_set_viewport, 3);
    regFn("__of_show_toast", js_of_show_toast, 2);
    regFn("__of_is_ime_active", js_of_is_ime_active, 0);
    regFn("__of_is_node_mounted", js_of_is_node_mounted, 1);
    regFn("__of_open_ime", js_of_open_ime, 4);
    regFn("__of_open_element_ime", js_of_open_element_ime, 4);
    regFn("__of_require_jsapi", js_of_require_jsapi, 1);
    regFn("__of_launch_app", js_of_launch_app, 2);
    regFn("__of_exit_app", js_of_exit_app, 0);
    regFn("__of_close_app", js_of_close_app, 1);
    regFn("__of_sync_custom_env", js_of_sync_custom_env, 2);
    regFn("__of_compat_audit_mode", js_of_compat_audit_mode, 0);
    regFn("__of_report_compat_issue", js_of_report_compat_issue, 4);
    regFn("__of_disasm", js_of_disasm, 2);
    JS_FreeValue(ctx, global);

    struct BootstrapBytecodeCache {
        std::mutex mtx;
        std::vector<uint8_t> preVueBc;
        std::vector<uint8_t> vueBc;
        size_t vueSrcLen = 0;
        uint64_t vueSrcHash = 0;
        std::vector<uint8_t> postVueBc;
    };
    static BootstrapBytecodeCache sBootBc;

    auto fnvHashStr = [](const std::string &s) -> uint64_t {
        uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : s) {
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h;
    };

    auto evalCachedOrCompile = [&](std::vector<uint8_t> &slot, const char *src, size_t len, const char *fname) {
        std::vector<uint8_t> localBc;
        {
            std::lock_guard<std::mutex> lk(sBootBc.mtx);
            localBc = slot;
        }
        if (!localBc.empty()) {
            JSValue fn = JS_ReadObject(ctx, localBc.data(), localBc.size(), JS_READ_OBJ_BYTECODE);
            if (!JS_IsException(fn)) {
                JSValue r = JS_EvalFunction(ctx, fn); // consumes fn
                if (JS_IsException(r)) {
                    JSValue exc = JS_GetException(ctx);
                    const char *es = JS_ToCString(ctx, exc);
                    fprintf(stderr, "[OpenFalcon] Bootstrap bytecode exception in %s: %s\n", fname, es ? es : "?");
                    if (es) JS_FreeCString(ctx, es);
                    JS_FreeValue(ctx, exc);
                }
                JS_FreeValue(ctx, r);
                return;
            }
            JS_FreeValue(ctx, JS_GetException(ctx));
        }

        JSValue compiled = JS_Eval(ctx, src, len, fname, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(compiled)) {
            JSValue exc = JS_GetException(ctx);
            const char *es = JS_ToCString(ctx, exc);
            fprintf(stderr, "[OpenFalcon] Bootstrap compile exception in %s: %s\n", fname, es ? es : "?");
            if (es) JS_FreeCString(ctx, es);
            JS_FreeValue(ctx, exc);
            return;
        }
        size_t bcLen = 0;
        uint8_t *bcPtr = JS_WriteObject(ctx, &bcLen, compiled, JS_WRITE_OBJ_BYTECODE);
        if (bcPtr && bcLen > 0) {
            std::lock_guard<std::mutex> lk(sBootBc.mtx);
            if (slot.empty()) {
                slot.assign(bcPtr, bcPtr + bcLen);
            }
            js_free(ctx, bcPtr);
        } else if (bcPtr) {
            js_free(ctx, bcPtr);
        }
        JSValue r = JS_EvalFunction(ctx, compiled); // consumes compiled
        if (JS_IsException(r)) {
            JSValue exc = JS_GetException(ctx);
            const char *es = JS_ToCString(ctx, exc);
            fprintf(stderr, "[OpenFalcon] Bootstrap exception in %s: %s\n", fname, es ? es : "?");
            if (es) JS_FreeCString(ctx, es);
            JS_FreeValue(ctx, exc);
        }
        JS_FreeValue(ctx, r);
    };

    evalCachedOrCompile(sBootBc.preVueBc, kPreVueBootstrapJs, strlen(kPreVueBootstrapJs), "<pre_vue>");

    // Evaluate CommonJS Vue 2 runtime inside an isolated function scope so minified `var` names cannot shadow outer vars!
    const uint64_t vueHash = fnvHashStr(vueRuntimeJs);
    bool needVueRebuild = false;
    {
        std::lock_guard<std::mutex> lk(sBootBc.mtx);
        if (sBootBc.vueBc.empty() || sBootBc.vueSrcLen != vueRuntimeJs.size() || sBootBc.vueSrcHash != vueHash) {
            sBootBc.vueBc.clear();
            sBootBc.vueSrcLen = vueRuntimeJs.size();
            sBootBc.vueSrcHash = vueHash;
            needVueRebuild = true;
        }
    }
    if (needVueRebuild) {
        std::string vueWrapped =
            "(function(){ var __m = { exports: {} }; (function(module, exports){\n" +
            vueRuntimeJs +
            "\n})(__m, __m.exports); globalThis.Vue = __m.exports.default || __m.exports; })();";
        evalCachedOrCompile(sBootBc.vueBc, vueWrapped.c_str(), vueWrapped.size(), "<vue2_runtime>");
    } else {
        evalCachedOrCompile(sBootBc.vueBc, "", 0, "<vue2_runtime>");
    }
    evalCachedOrCompile(sBootBc.postVueBc, kPostVueBootstrapJs, strlen(kPostVueBootstrapJs), "<post_vue>");
    drainPendingMicrotasks(ctx);
}

void DomBridge::detachContext() {
    flushKvStoreNow();
    if (mWindow && mWindow->isImeActive() &&
        (mIsForeground || (mCtx && mWindow->imeOwnerTag() == mCtx))) {
        mWindow->closeIme("", /*invokeCancel=*/false);
    }
    if (mCtx) {
        unregisterBridgeContext(mCtx, this);
    }
    for (auto &kv : mCanvasStates) {
        if (kv.second.cr) cairo_destroy(kv.second.cr);
    }
    mCanvasStates.clear();
    destroyAllNodes();
    mStyleCache.clear();
    mCModLoaders.clear();
    mPendingScrollNodeId = 0;
    mCancelledTimers.clear();
    cancelScrollAnimation();
    clearActivePressImmediate();
    mVelTracker.reset();
    mPointerDown = false;
    mDragging = false;
    mDownNodeId = 0;
    mRawDownNodeId = 0;
    mScrollNodeId = 0;
    mSeekbarNodeId = 0;
    mClickTargetId = 0;
    mLongPressNodeId = 0;
    mContextGen = 0;
    mCtx = nullptr;
}

bool DomBridge::isNodeInActiveTree(int nodeId) const {
    if (!mActiveRoot || nodeId <= 0) return false;
    for (const DomNode *cur = getNode(nodeId); cur; cur = cur->parent) {
        if (cur == mActiveRoot) return true;
    }
    return false;
}

int DomBridge::createNode(const std::string &tag) {
    int id = mNextNodeId++;
    auto node = std::make_unique<DomNode>();
    node->id = id;
    node->tag = tag;
    if (tag == "image-frame") {
        mImageFrameNodes.insert(id);
    }
    mNodes[id] = std::move(node);
    return id;
}

DomNode *DomBridge::getNode(int id) const {
    auto it = mNodes.find(id);
    return (it != mNodes.end()) ? it->second.get() : nullptr;
}

void DomBridge::setActiveRoot(int nodeId) {
    DomNode *nextRoot = getNode(nodeId);
    if (nextRoot != mActiveRoot && mWindow) {
        if (mActiveRoot && mWindow->slideOverlayRoot() == mActiveRoot) {
            mWindow->clearSlideOverlay();
        }
        if (mWindow->isImeActive() && mWindow->imeOwnerTag() == mCtx &&
            mWindow->activeImeUuid().rfind("dom-ime-", 0) == 0) {
            mWindow->closeIme("", /*invokeCancel=*/false);
        }
    }
    mActiveRoot = nextRoot;
    if (mActiveRoot) mActiveRoot->markLayoutDirty();
    markWindowDirty();
}

void DomBridge::destroySingleNode(int id) {
    if (id <= 0) return;
    auto it = mNodes.find(id);
    if (it == mNodes.end()) return;
    DomNode *n = it->second.get();
    if (mWindow) {
        if (mWindow->slideOverlayRoot() == n) {
            mWindow->clearSlideOverlay();
        }
        std::string domImeUuid = "dom-ime-" + std::to_string(id);
        if (mWindow->isImeActive() && mWindow->imeOwnerTag() == mCtx &&
            mWindow->activeImeUuid() == domImeUuid) {
            mWindow->closeIme(domImeUuid, /*invokeCancel=*/false);
        }
    }
    if (mActiveRoot == n) mActiveRoot = nullptr;
    if (n->parent) {
        auto &sibs = n->parent->children;
        sibs.erase(std::remove(sibs.begin(), sibs.end(), n), sibs.end());
        n->parent->textCacheValid = false;
        n->parent = nullptr;
    }
    for (DomNode *ch : n->children) {
        if (ch && ch->parent == n) {
            ch->parent = nullptr;
        }
    }
    n->children.clear();
    mAppearNodes.erase(id);
    mImageFrameNodes.erase(id);
    auto cit = mCanvasStates.find(id);
    if (cit != mCanvasStates.end()) {
        if (cit->second.cr) cairo_destroy(cit->second.cr);
        mCanvasStates.erase(cit);
    }
    stopVideoPlayer(id);
    if (mScrollAnim.active && mScrollAnim.nodeId == id) cancelScrollAnimation();
    if (mPendingScrollNodeId == id) mPendingScrollNodeId = 0;
    if (mDownNodeId == id) mDownNodeId = 0;
    if (mRawDownNodeId == id) mRawDownNodeId = 0;
    if (mScrollNodeId == id) mScrollNodeId = 0;
    if (mSeekbarNodeId == id) mSeekbarNodeId = 0;
    if (mClickTargetId == id) mClickTargetId = 0;
    if (mLongPressNodeId == id) mLongPressNodeId = 0;
    if (mActivePress.active) {
        auto &vec = mActivePress.nodeIds;
        vec.erase(std::remove(vec.begin(), vec.end(), id), vec.end());
        if (mActivePress.rootNodeId == id || vec.empty()) {
            mActivePress.active = false;
            mActivePress.releasing = false;
            mActivePress.unrenderedDown = false;
            mActivePress.rootNodeId = 0;
        }
    }
    mNodes.erase(it);
}

void DomBridge::destroySubtree(int rootId) {
    DomNode *root = getNode(rootId);
    if (!root) return;
    std::vector<int> ids;
    std::vector<DomNode *> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        DomNode *cur = stack.back();
        stack.pop_back();
        if (!cur) continue;
        ids.push_back(cur->id);
        for (DomNode *ch : cur->children) {
            if (ch) stack.push_back(ch);
        }
    }
    for (auto it = ids.rbegin(); it != ids.rend(); ++it) {
        destroySingleNode(*it);
    }
}

void DomBridge::destroyAllNodes() {
    cancelScrollAnimation();
    if (mWindow && mWindow->hasSlideOverlay()) {
        DomNode *ovRoot = mWindow->slideOverlayRoot();
        bool ownsOverlay = (ovRoot == mActiveRoot && ovRoot != nullptr);
        if (!ownsOverlay && ovRoot) {
            for (const auto &kv : mNodes) {
                if (kv.second.get() == ovRoot) {
                    ownsOverlay = true;
                    break;
                }
            }
        }
        if (!ownsOverlay && !mAppId.empty() && mWindow->slideOverlayAppId() == mAppId) {
            ownsOverlay = true;
        }
        if (ownsOverlay) {
            mWindow->clearSlideOverlay();
        }
    }
    for (auto &kv : mCanvasStates) {
        if (kv.second.cr) cairo_destroy(kv.second.cr);
    }
    mCanvasStates.clear();
    {
        std::vector<int> vIds;
        vIds.reserve(mVideoPlayers.size());
        for (const auto &kv : mVideoPlayers) vIds.push_back(kv.first);
        for (int vid : vIds) stopVideoPlayer(vid);
        mVideoPlayers.clear();
    }
    mActiveRoot = nullptr;
    mActivePageName = "index";
    mAppearNodes.clear();
    mImageFrameNodes.clear();
    mNodes.clear();
}

void DomBridge::registerAppearNode(int nodeId, bool enabled) {
    if (enabled) {
        mAppearNodes.insert(nodeId);
    } else {
        mAppearNodes.erase(nodeId);
    }
}

bool DomBridge::scrollToNode(int nodeId, float offsetPx) {
    ensureLayout();
    DomNode *n = getNode(nodeId);
    if (!n) return false;

    DomNode *sc = nullptr;
    float relX = 0.0f;
    float relY = 0.0f;
    for (DomNode *cur = n; cur && cur->parent; cur = cur->parent) {
        relX += cur->layout.x;
        relY += cur->layout.y;
        if (cur->parent->isScrollable()) {
            sc = cur->parent;
            break;
        }
    }
    if (!sc) return false;
    if (mScrollAnim.active && mScrollAnim.nodeId == sc->id) {
        cancelScrollAnimation();
    }

    float maxY = std::max(0.0f, sc->layout.contentH - sc->layout.h);
    float maxX = std::max(0.0f, sc->layout.contentW - sc->layout.w);
    float nextX = sc->scrollX;
    float nextY = sc->scrollY;
    if (sc->isHorizontalScroller()) {
        nextX = std::clamp(relX + offsetPx, 0.0f, maxX);
    } else {
        nextY = std::clamp(relY + offsetPx, 0.0f, maxY);
    }
    if (std::fabs(nextX - sc->scrollX) > 0.01f || std::fabs(nextY - sc->scrollY) > 0.01f) {
        sc->scrollX = nextX;
        sc->scrollY = nextY;
        markWindowDirty();
        if (sc->hasEventScroll || sc->hasEventLoadmore) {
            mPendingScrollNodeId = sc->id;
            mPendingScrollLx = 0.0f;
            mPendingScrollLy = 0.0f;
        }
    }
    return true;
}

bool DomBridge::applyCachedStyle(int nodeId, const std::string &cacheKey) {
    auto it = mStyleCache.find(cacheKey);
    if (it == mStyleCache.end()) return false;
    DomNode *n = getNode(nodeId);
    if (!n) return true;
    ComputedStyle fresh = it->second;
    if (fresh.maxLines == 0) {
        auto itLines = n->attrs.find("lines");
        if (itLines != n->attrs.end() && !itLines->second.empty()) {
            fresh.maxLines = std::max(0, std::atoi(itLines->second.c_str()));
        }
    }
    if (n->tag == "modal") {
        const auto &prof = activeDeviceProfile();
        float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
        float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
        enforceModalStyle(n, fresh, vw, vh);
    }
    n->style = fresh;
    n->markLayoutDirty();
    markWindowDirty();
    return true;
}

void DomBridge::storeCachedStyle(const std::string &cacheKey, const ComputedStyle &st) {
    if (mStyleCache.size() >= 2048) {
        mStyleCache.clear();
    }
    mStyleCache[cacheKey] = st;
}

void DomBridge::ensureLayout() {
    if (!mActiveRoot || !mWindow) return;
    computeFlexLayout(mActiveRoot,
                      static_cast<float>(mWindow->logicalWidth()),
                      static_cast<float>(mWindow->logicalHeight()),
                      mWindow->getMeasureContext());
}

namespace {

struct HitStackingLayer {
    DomNode *node;
    float px;
    float py;
    float parentOffX;
    float parentOffY;
    int order;
};

void collectHitStackingLayers(DomNode *container,
                              float px,
                              float py,
                              float childOffX,
                              float childOffY,
                              float vw,
                              float vh,
                              bool onlyFixed,
                              int &orderCounter,
                              std::vector<HitStackingLayer> &posLayers,
                              std::vector<HitStackingLayer> &negLayers) {
    for (DomNode *ch : container->children) {
        if (!ch || ch->style.displayNone || ch->style.pointerEventsNone ||
            ch->tag == "#comment" || ch->tag == "#text") {
            continue;
        }
        if (ch->style.opacity <= 0.002f && !ch->hasEventClick && !ch->hasEventTouch) {
            continue;
        }
        const bool chViewportFixed = isViewportFixedNode(ch);
        if (ch->style.zIndex != 0) {
            if (onlyFixed && !chViewportFixed && !ch->hasFixedDescendant) {
                continue;
            }
            HitStackingLayer item{ch, px, py, childOffX, childOffY, orderCounter++};
            if (ch->style.zIndex > 0) posLayers.push_back(item);
            else negLayers.push_back(item);
            continue; // Nested stacking context handles its own descendants
        }
        if (ch->minSubtreeZ == 0 && ch->maxSubtreeZ == 0) {
            continue;
        }
        float cnx = chViewportFixed ? ch->layout.x : (childOffX + ch->layout.x);
        float cny = chViewportFixed ? ch->layout.y : (childOffY + ch->layout.y);
        bool nextOnlyFixed = chViewportFixed ? false : onlyFixed;
        float chPx = px;
        float chPy = py;
        if (!nextOnlyFixed && styleHas2DTransform(ch->style)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(ch->style, ch->layout.w, ch->layout.h, vw, vh, pivX, pivY);
            float lx = 0.0f, ly = 0.0f;
            inverseParentToLocal2D(px, py, cnx, cny, pivX, pivY,
                                   ch->style.rotateDeg, ch->style.scaleX, ch->style.scaleY,
                                   lx, ly);
            chPx = cnx + lx;
            chPy = cny + ly;
        }
        const bool chZero = (ch->layout.w <= 0.1f || ch->layout.h <= 0.1f);
        const bool chClips = ch->isScrollable() ||
                             (ch->style.overflowHidden && (!chZero || ch->style.overflowExplicit));
        if (chClips) {
            bool insideCh = (chPx >= cnx && chPx <= cnx + ch->layout.w &&
                             chPy >= cny && chPy <= cny + ch->layout.h);
            if (!insideCh) {
                if (!ch->hasFixedDescendant) continue;
                nextOnlyFixed = true;
            }
        }
        float subOffX = cnx - (ch->isScrollable() ? ch->scrollX : 0.0f);
        float subOffY = cny - (ch->isScrollable() ? ch->scrollY : 0.0f);
        collectHitStackingLayers(ch, chPx, chPy, subOffX, subOffY, vw, vh, nextOnlyFixed,
                                 orderCounter, posLayers, negLayers);
    }
}

bool isSeekbarDisabled(const DomNode *sb) {
    if (!sb) return true;
    auto it = sb->attrs.find("disabled");
    return it != sb->attrs.end() && (it->second == "true" || it->second == "1");
}

bool isScrollableEnabled(const DomNode *cur) {
    if (!cur || !cur->isScrollable()) return false;
    if (auto it = cur->attrs.find("scrollable"); it != cur->attrs.end() &&
        (it->second == "false" || it->second == "0")) {
        return false;
    }
    if (auto it = cur->attrs.find("scrollDirection"); it != cur->attrs.end() && it->second == "none") {
        return false;
    }
    if (auto it = cur->attrs.find("scroll-direction"); it != cur->attrs.end() && it->second == "none") {
        return false;
    }
    return true;
}

bool isScrollerAxisMatch(const DomNode *cur, bool horiz) {
    if (!isScrollableEnabled(cur)) return false;
    if (!cur->isSliderCarousel()) {
        auto itDir = cur->attrs.find("scrollDirection");
        if (itDir == cur->attrs.end()) itDir = cur->attrs.find("scroll-direction");
        if (itDir != cur->attrs.end() && itDir->second == "both") {
            return true;
        }
    }
    return horiz == cur->isHorizontalScroller();
}

bool isScrollableDirectionEnabled(const DomNode *cur, bool horiz) {
    if (!isScrollerAxisMatch(cur, horiz)) return false;
    return horiz ? (cur->layout.contentW > cur->layout.w + 1.0f)
                 : (cur->layout.contentH > cur->layout.h + 1.0f);
}

bool canScrollInDelta(const DomNode *cur, bool horiz, float totalDelta) {
    if (!isScrollableDirectionEnabled(cur, horiz)) return false;
    float curPos = horiz ? cur->scrollX : cur->scrollY;
    float maxPos = horiz
        ? std::max(0.0f, cur->layout.contentW - cur->layout.w)
        : std::max(0.0f, cur->layout.contentH - cur->layout.h);
    if (totalDelta < 0.0f) {
        return curPos < maxPos - 1.0f;
    }
    if (totalDelta > 0.0f) {
        return curPos > 1.0f;
    }
    return false;
}

bool isNodeActionableTarget(const DomNode *node) {
    if (!node) return false;
    if (node->tag == "seekbar") return !isSeekbarDisabled(node);
    if (node->tag == "input" || node->tag == "textarea" || node->tag == "modal") return true;
    if (node->hasEventClick || node->hasEventItemClick || node->hasEventLongPress || node->hasEventTouch) return true;
    return false;
}

bool isBlockingOverlayContainer(const DomNode *node) {
    if (!node) return false;
    if (node->tag == "modal") return true;
    if (node->style.position == PositionType::Fixed &&
        (node->style.backgroundColor.a >= 0.15f || !node->style.backgroundImage.empty()) &&
        node->layout.w >= 40.0f && node->layout.h >= 24.0f) {
        return true;
    }
    return false;
}

bool isNodeTouchInteractive(const DomNode *node) {
    if (!node) return false;
    if (isNodeActionableTarget(node)) return true;
    if (isScrollableEnabled(node)) {
        return (node->layout.contentW > node->layout.w + 1.0f) ||
               (node->layout.contentH > node->layout.h + 1.0f);
    }
    return false;
}

DomNode *hitTestImpl(DomNode *node, float px, float py, float offsetX, float offsetY,
                     float vw, float vh, bool isStackingRoot, bool onlyFixed, bool requireInteractive) {
    if (!node || node->style.displayNone || node->style.pointerEventsNone ||
        node->tag == "#comment" || node->tag == "#text") {
        return nullptr;
    }
    if (node->style.opacity <= 0.002f && !node->hasEventClick && !node->hasEventLongPress &&
        !node->hasEventTouch && node->tag != "seekbar") {
        return nullptr;
    }
    const bool selfIsFixed = isViewportFixedNode(node);
    if (onlyFixed && !selfIsFixed && !node->hasFixedDescendant) {
        return nullptr;
    }
    if (selfIsFixed) {
        onlyFixed = false;
    }

    float nx = selfIsFixed ? node->layout.x : (offsetX + node->layout.x);
    float ny = selfIsFixed ? node->layout.y : (offsetY + node->layout.y);

    if (!onlyFixed && !node->hasFixedDescendant && node->layoutValid) {
        if (px < nx + node->visualMinX || px > nx + node->visualMaxX ||
            py < ny + node->visualMinY || py > ny + node->visualMaxY) {
            return nullptr;
        }
    }

    float testPx = px;
    float testPy = py;
    if (!onlyFixed && styleHas2DTransform(node->style)) {
        float pivX = 0.0f, pivY = 0.0f;
        resolveTransformOrigin(node->style, node->layout.w, node->layout.h, vw, vh, pivX, pivY);
        float lx = 0.0f, ly = 0.0f;
        inverseParentToLocal2D(px, py, nx, ny, pivX, pivY,
                               node->style.rotateDeg, node->style.scaleX, node->style.scaleY,
                               lx, ly);
        testPx = nx + lx;
        testPy = ny + ly;
    }

    float nw = node->layout.w;
    float nh = node->layout.h;
    bool insideSelf = !onlyFixed && (testPx >= nx && testPx <= nx + nw && testPy >= ny && testPy <= ny + nh);
    const bool selfZero = (nw <= 0.1f || nh <= 0.1f);
    const bool selfClips = node->isScrollable() ||
                           (node->style.overflowHidden && (!selfZero || node->style.overflowExplicit));
    if (selfClips && !insideSelf) {
        if (!node->hasFixedDescendant) {
            return nullptr;
        }
        onlyFixed = true;
    }

    if (node->tag == "richtext") {
        if (!insideSelf || node->style.visibilityHidden) return nullptr;
        return (!requireInteractive || isNodeTouchInteractive(node) || isBlockingOverlayContainer(node))
            ? node
            : nullptr;
    }

    float childOffX = nx - (node->isScrollable() ? node->scrollX : 0.0f);
    float childOffY = ny - (node->isScrollable() ? node->scrollY : 0.0f);

    if (isStackingRoot && (node->minSubtreeZ < 0 || node->maxSubtreeZ > 0)) {
        std::vector<HitStackingLayer> posLayers;
        std::vector<HitStackingLayer> negLayers;
        int orderCounter = 0;
        collectHitStackingLayers(node, testPx, testPy, childOffX, childOffY, vw, vh, onlyFixed,
                                 orderCounter, posLayers, negLayers);

        auto cmpLayer = [](const HitStackingLayer &a, const HitStackingLayer &b) {
            if (a.node->style.zIndex != b.node->style.zIndex) {
                return a.node->style.zIndex < b.node->style.zIndex;
            }
            return a.order < b.order;
        };

        if (!posLayers.empty()) {
            std::sort(posLayers.begin(), posLayers.end(), cmpLayer);
            for (auto it = posLayers.rbegin(); it != posLayers.rend(); ++it) {
                DomNode *hit = hitTestImpl(it->node, it->px, it->py, it->parentOffX, it->parentOffY,
                                           vw, vh, /*isStackingRoot=*/true, onlyFixed, requireInteractive);
                if (hit) return hit;
            }
        }

        for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
            DomNode *ch = *it;
            if (!ch || ch->style.zIndex != 0) continue;
            DomNode *hit = hitTestImpl(ch, testPx, testPy, childOffX, childOffY,
                                       vw, vh, /*isStackingRoot=*/false, onlyFixed, requireInteractive);
            if (hit) return hit;
        }

        if (!negLayers.empty()) {
            std::sort(negLayers.begin(), negLayers.end(), cmpLayer);
            for (auto it = negLayers.rbegin(); it != negLayers.rend(); ++it) {
                DomNode *hit = hitTestImpl(it->node, it->px, it->py, it->parentOffX, it->parentOffY,
                                           vw, vh, /*isStackingRoot=*/true, onlyFixed, requireInteractive);
                if (hit) return hit;
            }
        }
        if (!insideSelf || node->style.visibilityHidden) return nullptr;
        return (!requireInteractive || isNodeTouchInteractive(node) || isBlockingOverlayContainer(node))
            ? node
            : nullptr;
    }

    for (auto it = node->children.rbegin(); it != node->children.rend(); ++it) {
        DomNode *ch = *it;
        if (!ch || (!isStackingRoot && ch->style.zIndex != 0)) continue;
        DomNode *hit = hitTestImpl(ch, testPx, testPy, childOffX, childOffY,
                                   vw, vh, /*isStackingRoot=*/false, onlyFixed, requireInteractive);
        if (hit) return hit;
    }
    if (!insideSelf || node->style.visibilityHidden) return nullptr;
    return (!requireInteractive || isNodeTouchInteractive(node) || isBlockingOverlayContainer(node))
        ? node
        : nullptr;
}

bool hasActionableAncestorInScope(const DomNode *node, const DomNode *scopeRoot) {
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        if (isNodeActionableTarget(cur)) return true;
        if (cur == scopeRoot) break;
    }
    return false;
}

bool isDescendantOfNode(const DomNode *node, const DomNode *ancestor) {
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        if (cur == ancestor) return true;
    }
    return false;
}

struct FatFingerCandidate {
    DomNode *node = nullptr;
    float score = 1e9f;
    int paintOrder = 0;
};

void collectFatFingerCandidates(DomNode *node, float px, float py, float radius,
                                float offsetX, float offsetY,
                                float clipX0, float clipY0, float clipX1, float clipY1,
                                float vw, float vh,
                                float maxAreaFilter, int &ioOrder,
                                FatFingerCandidate &best) {
    if (!node || node->style.displayNone || node->style.pointerEventsNone ||
        node->tag == "#comment" || node->tag == "#text") {
        return;
    }
    if (node->style.opacity <= 0.002f && !node->hasEventClick && !node->hasEventLongPress &&
        !node->hasEventTouch && node->tag != "seekbar") {
        return;
    }

    const bool selfIsFixed = isViewportFixedNode(node);
    float nx = selfIsFixed ? node->layout.x : (offsetX + node->layout.x);
    float ny = selfIsFixed ? node->layout.y : (offsetY + node->layout.y);
    float nw = node->layout.w;
    float nh = node->layout.h;

    float testPx = px;
    float testPy = py;
    bool didTransform = false;
    if (styleHas2DTransform(node->style)) {
        float pivX = 0.0f, pivY = 0.0f;
        resolveTransformOrigin(node->style, nw, nh, vw, vh, pivX, pivY);
        float lx = 0.0f, ly = 0.0f;
        inverseParentToLocal2D(px, py, nx, ny, pivX, pivY,
                               node->style.rotateDeg, node->style.scaleX, node->style.scaleY,
                               lx, ly);
        testPx = nx + lx;
        testPy = ny + ly;
        didTransform = true;
    }

    float curClipX0 = (selfIsFixed || didTransform) ? -1e5f : clipX0;
    float curClipY0 = (selfIsFixed || didTransform) ? -1e5f : clipY0;
    float curClipX1 = (selfIsFixed || didTransform) ? 1e5f : clipX1;
    float curClipY1 = (selfIsFixed || didTransform) ? 1e5f : clipY1;

    float vx0 = std::max(nx, curClipX0);
    float vy0 = std::max(ny, curClipY0);
    float vx1 = std::min(nx + nw, curClipX1);
    float vy1 = std::min(ny + nh, curClipY1);

    int myOrder = ++ioOrder;
    if (vx1 > vx0 + 0.5f && vy1 > vy0 + 0.5f && isNodeActionableTarget(node) && node->tag != "modal") {
        float area = (vx1 - vx0) * (vy1 - vy0);
        if (maxAreaFilter <= 0.0f || area <= maxAreaFilter) {
            float clx = std::clamp(testPx, vx0, vx1);
            float cly = std::clamp(testPy, vy0, vy1);
            float dx = testPx - clx;
            float dy = testPy - cly;
            float distSq = dx * dx + dy * dy;
            if (distSq <= radius * radius) {
                // Chromium TouchAdjustment-inspired metric: prioritize proximity, break ties toward compact controls
                float score = distSq + 0.032f * std::min(area, 3600.0f);
                if (score < best.score - 0.05f ||
                    (std::fabs(score - best.score) <= 0.05f && myOrder > best.paintOrder)) {
                    best.node = node;
                    best.score = score;
                    best.paintOrder = myOrder;
                }
            }
        }
    }

    float childClipX0 = curClipX0, childClipY0 = curClipY0;
    float childClipX1 = curClipX1, childClipY1 = curClipY1;
    const bool zeroBox = (nw <= 0.1f || nh <= 0.1f);
    if (node->isScrollable() || (node->style.overflowHidden && (!zeroBox || node->style.overflowExplicit))) {
        childClipX0 = std::max(childClipX0, nx);
        childClipY0 = std::max(childClipY0, ny);
        childClipX1 = std::min(childClipX1, nx + nw);
        childClipY1 = std::min(childClipY1, ny + nh);
        if (!node->hasFixedDescendant &&
            (testPx < childClipX0 - radius || testPx > childClipX1 + radius ||
             testPy < childClipY0 - radius || testPy > childClipY1 + radius)) {
            return;
        }
    }

    if (node->tag == "richtext") {
        return;
    }

    float childOffX = nx - (node->isScrollable() ? node->scrollX : 0.0f);
    float childOffY = ny - (node->isScrollable() ? node->scrollY : 0.0f);
    for (DomNode *ch : node->children) {
        collectFatFingerCandidates(ch, testPx, testPy, radius, childOffX, childOffY,
                                   childClipX0, childClipY0, childClipX1, childClipY1,
                                   vw, vh, maxAreaFilter, ioOrder, best);
    }
}

void mapScreenPointToNodeLocal(DomNode *node, float screenX, float screenY, float vw, float vh,
                               float &outLx, float &outLy) {
    if (!node) {
        outLx = screenX;
        outLy = screenY;
        return;
    }
    std::vector<DomNode *> chain;
    chain.reserve(16);
    for (DomNode *cur = node; cur; cur = cur->parent) {
        chain.push_back(cur);
        if (isViewportFixedNode(cur)) break;
    }
    float px = screenX, py = screenY;
    float offX = 0.0f, offY = 0.0f;
    for (size_t i = chain.size(); i-- > 0;) {
        DomNode *n = chain[i];
        float nx = isViewportFixedNode(n) ? n->layout.x : (offX + n->layout.x);
        float ny = isViewportFixedNode(n) ? n->layout.y : (offY + n->layout.y);
        float lx = px - nx;
        float ly = py - ny;
        if (styleHas2DTransform(n->style)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(n->style, n->layout.w, n->layout.h, vw, vh, pivX, pivY);
            inverseParentToLocal2D(px, py, nx, ny, pivX, pivY,
                                   n->style.rotateDeg, n->style.scaleX, n->style.scaleY,
                                   lx, ly);
        }
        if (i == 0) {
            outLx = lx;
            outLy = ly;
            return;
        }
        px = lx + (n->isScrollable() ? n->scrollX : 0.0f);
        py = ly + (n->isScrollable() ? n->scrollY : 0.0f);
        offX = 0.0f;
        offY = 0.0f;
    }
}

float computeNodeNetRotationDeg(const DomNode *node) {
    float deg = 0.0f;
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        deg += cur->style.rotateDeg;
        if (isViewportFixedNode(cur)) break;
    }
    return deg;
}

void rotateVectorToNodeLocal(const DomNode *node, float vx, float vy, float &outLx, float &outLy) {
    float deg = computeNodeNetRotationDeg(node);
    if (std::fabs(deg) <= 0.1f) {
        outLx = vx;
        outLy = vy;
        return;
    }
    float rad = deg * kOfDegToRad;
    float c = std::cos(rad);
    float s = std::sin(rad);
    outLx = vx * c + vy * s;
    outLy = -vx * s + vy * c;
}

bool computeNodeScreenRect(DomNode *node, float vw, float vh,
                           float &outX, float &outY, float &outW, float &outH) {
    if (!node) return false;
    float xs[4] = {0.0f, node->layout.w, node->layout.w, 0.0f};
    float ys[4] = {0.0f, 0.0f, node->layout.h, node->layout.h};
    for (DomNode *cur = node; cur; cur = cur->parent) {
        float nx = cur->layout.x;
        float ny = cur->layout.y;
        const bool selfViewportFixed = isViewportFixedNode(cur);
        if (!selfViewportFixed && cur->parent && cur->parent->isScrollable()) {
            nx -= cur->parent->scrollX;
            ny -= cur->parent->scrollY;
        }
        if (styleHas2DTransform(cur->style)) {
            float pivX = 0.0f, pivY = 0.0f;
            resolveTransformOrigin(cur->style, cur->layout.w, cur->layout.h, vw, vh, pivX, pivY);
            for (int k = 0; k < 4; ++k) {
                transformLocalToParent2D(xs[k], ys[k], nx, ny, pivX, pivY,
                                         cur->style.rotateDeg, cur->style.scaleX, cur->style.scaleY,
                                         xs[k], ys[k]);
            }
        } else {
            for (int k = 0; k < 4; ++k) {
                xs[k] += nx;
                ys[k] += ny;
            }
        }
        if (selfViewportFixed) break;
    }
    float minX = xs[0], maxX = xs[0], minY = ys[0], maxY = ys[0];
    for (int k = 1; k < 4; ++k) {
        minX = std::min(minX, xs[k]);
        maxX = std::max(maxX, xs[k]);
        minY = std::min(minY, ys[k]);
        maxY = std::max(maxY, ys[k]);
    }
    outX = minX;
    outY = minY;
    outW = maxX - minX;
    outH = maxY - minY;
    return true;
}

} // namespace

DomNode *DomBridge::hitTest(DomNode *node, float px, float py, float offsetX, float offsetY) {
    const auto &prof = activeDeviceProfile();
    float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    return hitTestImpl(node, px, py, offsetX, offsetY, vw, vh,
                       /*isStackingRoot=*/true, /*onlyFixed=*/false, /*requireInteractive=*/false);
}

DomNode *DomBridge::hitTestInteractive(DomNode *node, float px, float py, float offsetX, float offsetY) {
    const auto &prof = activeDeviceProfile();
    float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    return hitTestImpl(node, px, py, offsetX, offsetY, vw, vh,
                       /*isStackingRoot=*/true, /*onlyFixed=*/false, /*requireInteractive=*/true);
}

DomNode *DomBridge::hitTestTouchAdjusted(float px, float py, DomNode *&outRawHit) {
    outRawHit = nullptr;
    if (!mActiveRoot) return nullptr;

    DomNode *exactInteractive = hitTestInteractive(mActiveRoot, px, py, 0.0f, 0.0f);
    outRawHit = exactInteractive ? exactInteractive : hitTest(mActiveRoot, px, py, 0.0f, 0.0f);

    const auto &prof = activeDeviceProfile();
    const float vpW = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    const float vpH = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);

    // Determine whether touch landed on an opaque fixed overlay so fat-finger search stays inside that layer
    DomNode *blockingOverlay = nullptr;
    for (DomNode *cur = exactInteractive; cur; cur = cur->parent) {
        if (isBlockingOverlayContainer(cur)) {
            blockingOverlay = cur;
            break;
        }
    }

    if (exactInteractive && hasActionableAncestorInScope(exactInteractive, blockingOverlay)) {
        // Rescue compact child controls (checkboxes, +/- icons, small action pills) inside large clickable cards
        for (DomNode *cur = exactInteractive; cur; cur = cur->parent) {
            if (isNodeActionableTarget(cur)) {
                float parentArea = cur->layout.w * cur->layout.h;
                if (parentArea >= 9000.0f && !cur->children.empty()) {
                    float childPtX = 0.0f, childPtY = 0.0f;
                    mapScreenPointToNodeLocal(cur, px, py, vpW, vpH, childPtX, childPtY);
                    FatFingerCandidate childBest{};
                    int order = 0;
                    float childOffX = -(cur->isScrollable() ? cur->scrollX : 0.0f);
                    float childOffY = -(cur->isScrollable() ? cur->scrollY : 0.0f);
                    float maxChildArea = std::min(4200.0f, parentArea * 0.30f);
                    for (DomNode *ch : cur->children) {
                        collectFatFingerCandidates(ch, childPtX, childPtY, /*radius=*/7.0f,
                                                   childOffX, childOffY,
                                                   0.0f, 0.0f, cur->layout.w, cur->layout.h,
                                                   vpW, vpH, maxChildArea, order, childBest);
                    }
                    if (childBest.node) {
                        return childBest.node;
                    }
                }
                break;
            }
        }
        return exactInteractive;
    }

    // Exact point missed actionable controls: search finger-pad contact halo (~1.0mm = 13px)
    DomNode *scopeRoot = blockingOverlay ? blockingOverlay : mActiveRoot;
    float scopePtX = px, scopePtY = py;
    float scopeOffX = 0.0f, scopeOffY = 0.0f;
    if (scopeRoot != mActiveRoot) {
        if (scopeRoot->parent) {
            mapScreenPointToNodeLocal(scopeRoot->parent, px, py, vpW, vpH, scopePtX, scopePtY);
            if (!isViewportFixedNode(scopeRoot)) {
                scopeOffX = -(scopeRoot->parent->isScrollable() ? scopeRoot->parent->scrollX : 0.0f);
                scopeOffY = -(scopeRoot->parent->isScrollable() ? scopeRoot->parent->scrollY : 0.0f);
            }
        }
    }

    FatFingerCandidate best{};
    int order = 0;
    const float kHaloRadius = 13.0f;
    collectFatFingerCandidates(scopeRoot, scopePtX, scopePtY, kHaloRadius, scopeOffX, scopeOffY,
                               0.0f, 0.0f, vpW, vpH, vpW, vpH, /*maxAreaFilter=*/0.0f, order, best);
    if (best.node) {
        if (!blockingOverlay) {
            // Verify candidate's closest point is not covered by a higher opaque fixed overlay
            float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
            computeNodeScreenRect(best.node, vpW, vpH, rx, ry, rw, rh);
            float checkX = std::clamp(px, rx, rx + std::max(0.0f, rw));
            float checkY = std::clamp(py, ry, ry + std::max(0.0f, rh));
            DomNode *topAtCand = hitTestInteractive(mActiveRoot, checkX, checkY, 0.0f, 0.0f);
            for (DomNode *cur = topAtCand; cur; cur = cur->parent) {
                if (isBlockingOverlayContainer(cur) && !isDescendantOfNode(best.node, cur)) {
                    return exactInteractive ? exactInteractive : outRawHit;
                }
            }
        }
        return best.node;
    }

    return exactInteractive ? exactInteractive : outRawHit;
}

bool DomBridge::canHorizontalScrollRightAt(float lx, float ly) {
    if (!mActiveRoot) return false;
    ensureLayout();
    DomNode *hit = hitTestInteractive(mActiveRoot, lx, ly, 0.0f, 0.0f);
    if (!hit) hit = hitTest(mActiveRoot, lx, ly, 0.0f, 0.0f);
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (canScrollInDelta(cur, /*horiz=*/true, /*totalDelta=*/10.0f)) {
            return true;
        }
    }
    return false;
}

DomNode *DomBridge::findScrollableAncestor(DomNode *node) {
    for (DomNode *cur = node; cur; cur = cur->parent) {
        if (isScrollableEnabled(cur) &&
            (cur->layout.contentH > cur->layout.h + 1.0f || cur->layout.contentW > cur->layout.w + 1.0f)) {
            return cur;
        }
    }
    return nullptr;
}

namespace {

bool evaluateNodeAppearVisibility(DomNode *target, DomNode *activeRoot, float vpW, float vpH) {
    if (!target || !activeRoot) return false;
    std::vector<DomNode *> chain;
    chain.reserve(16);
    for (DomNode *cur = target; cur; cur = cur->parent) {
        if (cur->style.displayNone || cur->tag == "#comment" || cur->tag == "#text") {
            return false;
        }
        chain.push_back(cur);
        if (cur == activeRoot) break;
    }
    if (chain.empty() || chain.back() != activeRoot) {
        return false;
    }

    if (hasTransformedAncestor(target) || styleHas2DTransform(target->style)) {
        float rx = 0.0f, ry = 0.0f, rw = 0.0f, rh = 0.0f;
        computeNodeScreenRect(target, vpW, vpH, rx, ry, rw, rh);
        const float kMargin = 48.0f;
        return (rw > 0.1f && rh > 0.1f &&
                rx + rw >= -kMargin && rx <= vpW + kMargin &&
                ry + rh >= -kMargin && ry <= vpH + kMargin);
    }

    float offsetX = 0.0f, offsetY = 0.0f;
    float clipX0 = 0.0f, clipY0 = 0.0f, clipX1 = vpW, clipY1 = vpH;
    float nx = 0.0f, ny = 0.0f;

    for (size_t i = chain.size(); i-- > 0;) {
        DomNode *n = chain[i];
        const bool nFixed = isViewportFixedNode(n);
        nx = nFixed ? n->layout.x : (offsetX + n->layout.x);
        ny = nFixed ? n->layout.y : (offsetY + n->layout.y);
        if (i > 0) {
            if (nFixed) {
                clipX0 = 0.0f;
                clipY0 = 0.0f;
                clipX1 = vpW;
                clipY1 = vpH;
            }
            const bool nZero = (n->layout.w <= 0.1f || n->layout.h <= 0.1f);
            if (n->isScrollable() || (n->style.overflowHidden && (!nZero || n->style.overflowExplicit))) {
                clipX0 = std::max(clipX0, nx);
                clipY0 = std::max(clipY0, ny);
                clipX1 = std::min(clipX1, nx + n->layout.w);
                clipY1 = std::min(clipY1, ny + n->layout.h);
            }
            offsetX = nx - (n->isScrollable() ? n->scrollX : 0.0f);
            offsetY = ny - (n->isScrollable() ? n->scrollY : 0.0f);
        }
    }

    const float nw = target->layout.w;
    const float nh = target->layout.h;
    const float kMargin = 48.0f;
    return (nw > 0.1f && nh > 0.1f &&
            nx + nw >= clipX0 - kMargin && nx <= clipX1 + kMargin &&
            ny + nh >= clipY0 - kMargin && ny <= clipY1 + kMargin);
}

bool hasTouchListenerInChain(DomNode *node) {
    for (DomNode *cur = node; cur; cur = cur->parent) {
        if (cur->hasEventTouch) return true;
    }
    return false;
}

} // namespace

void DomBridge::emitDomEvent(int nodeId, const char *type, float x, float y, bool bubble, JSValue extraObj) {
    if (!mCtx || nodeId <= 0) {
        if (mCtx && !JS_IsUndefined(extraObj)) JS_FreeValue(mCtx, extraObj);
        return;
    }
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_dispatch_dom_event");
    if (JS_IsFunction(mCtx, fn)) {
        JSValue extra = JS_IsUndefined(extraObj) ? JS_NewObject(mCtx) : extraObj;
        extraObj = JS_UNDEFINED;
        if (strcmp(type, "scroll") == 0) {
            if (DomNode *sc = getNode(nodeId)) {
                float scScale = pxScale();
                if (scScale <= 0.0f) scScale = 1.0f;
                JSValue co = JS_NewObject(mCtx);
                JS_SetPropertyStr(mCtx, co, "x", JS_NewFloat64(mCtx, -sc->scrollX / scScale));
                JS_SetPropertyStr(mCtx, co, "y", JS_NewFloat64(mCtx, -sc->scrollY / scScale));
                JS_SetPropertyStr(mCtx, extra, "contentOffset", co);
                JSValue cs = JS_NewObject(mCtx);
                JS_SetPropertyStr(mCtx, cs, "width", JS_NewFloat64(mCtx, sc->layout.contentW / scScale));
                JS_SetPropertyStr(mCtx, cs, "height", JS_NewFloat64(mCtx, sc->layout.contentH / scScale));
                JS_SetPropertyStr(mCtx, extra, "contentSize", cs);
                JSValue det = JS_NewObject(mCtx);
                JS_SetPropertyStr(mCtx, det, "scrollLeft", JS_NewFloat64(mCtx, sc->scrollX / scScale));
                JS_SetPropertyStr(mCtx, det, "scrollTop", JS_NewFloat64(mCtx, sc->scrollY / scScale));
                JS_SetPropertyStr(mCtx, det, "scrollWidth", JS_NewFloat64(mCtx, sc->layout.contentW / scScale));
                JS_SetPropertyStr(mCtx, det, "scrollHeight", JS_NewFloat64(mCtx, sc->layout.contentH / scScale));
                JS_SetPropertyStr(mCtx, extra, "detail", det);
            }
        }
        float evScale = pxScale();
        if (evScale <= 0.0f) evScale = 1.0f;
        float cssX = x / evScale;
        float cssY = y / evScale;
        JSValue args[6] = {
            JS_NewInt32(mCtx, nodeId),
            JS_NewString(mCtx, type),
            JS_NewFloat64(mCtx, cssX),
            JS_NewFloat64(mCtx, cssY),
            JS_NewBool(mCtx, bubble),
            extra
        };
        JSValue ret = JS_Call(mCtx, fn, global, 6, args);
        JS_FreeValue(mCtx, ret);
        for (int i = 0; i < 6; ++i) JS_FreeValue(mCtx, args[i]);
        drainPendingMicrotasks(mCtx);
    } else if (!JS_IsUndefined(extraObj)) {
        JS_FreeValue(mCtx, extraObj);
    }
    JS_FreeValue(mCtx, fn);
    JS_FreeValue(mCtx, global);
}

void DomBridge::flushPreRenderEvents(bool forceFinalScroll) {
    if (!mCtx || mPendingScrollNodeId <= 0) return;
    int scId = mPendingScrollNodeId;
    float lx = mPendingScrollLx;
    float ly = mPendingScrollLy;
    mPendingScrollNodeId = 0;

    ensureLayout();
    DomNode *sc = getNode(scId);
    if (!sc) return;

    float maxY = std::max(0.0f, sc->layout.contentH - sc->layout.h);
    float maxX = std::max(0.0f, sc->layout.contentW - sc->layout.w);

    if (sc->hasEventScroll) {
        float accuracy = 10.0f;
        auto itAcc = sc->attrs.find("offset-accuracy");
        if (itAcc == sc->attrs.end()) itAcc = sc->attrs.find("offsetAccuracy");
        if (itAcc != sc->attrs.end()) {
            accuracy = std::max(1.0f, std::strtof(itAcc->second.c_str(), nullptr));
        }
        bool atBoundary = (sc->scrollY <= 0.5f) || (maxY > 0.0f && sc->scrollY >= maxY - 0.5f) ||
                          (sc->scrollX <= 0.5f) || (maxX > 0.0f && sc->scrollX >= maxX - 0.5f);
        if (forceFinalScroll || atBoundary ||
            std::fabs(sc->scrollY - sc->lastEmittedScrollY) >= accuracy ||
            std::fabs(sc->scrollX - sc->lastEmittedScrollX) >= accuracy) {
            sc->lastEmittedScrollX = sc->scrollX;
            sc->lastEmittedScrollY = sc->scrollY;
            emitDomEvent(sc->id, "scroll", lx, ly, false);
            sc = getNode(scId);
        }
    }

    if (sc && (sc->hasEventLoadmore || sc->hasEventScrollToLower) && (maxY > 0.0f || maxX > 0.0f)) {
        float offset = 80.0f;
        auto itOff = sc->attrs.find("loadmoreoffset");
        if (itOff == sc->attrs.end()) itOff = sc->attrs.find("lower-threshold");
        if (itOff == sc->attrs.end()) itOff = sc->attrs.find("lowerThreshold");
        if (itOff != sc->attrs.end()) {
            offset = std::max(20.0f, std::strtof(itOff->second.c_str(), nullptr));
        }
        if (sc->isHorizontalScroller()) {
            if (maxX > 0.0f && sc->scrollX >= maxX - offset &&
                std::fabs(sc->layout.contentW - sc->lastLoadmoreContentH) > 1.0f) {
                sc->lastLoadmoreContentH = sc->layout.contentW;
                if (sc->hasEventLoadmore) {
                    emitDomEvent(sc->id, "loadmore", lx, ly, false);
                    sc = getNode(scId);
                }
                if (sc && sc->hasEventScrollToLower) emitDomEvent(sc->id, "scrolltolower", lx, ly, false);
            }
        } else {
            if (maxY > 0.0f && sc->scrollY >= maxY - offset &&
                std::fabs(sc->layout.contentH - sc->lastLoadmoreContentH) > 1.0f) {
                sc->lastLoadmoreContentH = sc->layout.contentH;
                if (sc->hasEventLoadmore) {
                    emitDomEvent(sc->id, "loadmore", lx, ly, false);
                    sc = getNode(scId);
                }
                if (sc && sc->hasEventScrollToLower) emitDomEvent(sc->id, "scrolltolower", lx, ly, false);
            }
        }
    }
}

void DomBridge::flushPostRenderEvents() {
    if (!mCtx || !mWindow || !mIsForeground) return;

    auto imgEvents = mWindow->takePendingImageEvents();
    for (const auto &ev : imgEvents) {
        if (!getNode(ev.nodeId)) continue;
        if (ev.success) {
            JSValue extra = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, extra, "success", JS_TRUE);
            JS_SetPropertyStr(mCtx, extra, "naturalWidth", JS_NewInt32(mCtx, ev.naturalW));
            JS_SetPropertyStr(mCtx, extra, "naturalHeight", JS_NewInt32(mCtx, ev.naturalH));
            JSValue sz = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, sz, "naturalWidth", JS_NewInt32(mCtx, ev.naturalW));
            JS_SetPropertyStr(mCtx, sz, "naturalHeight", JS_NewInt32(mCtx, ev.naturalH));
            JS_SetPropertyStr(mCtx, extra, "size", sz);
            emitDomEvent(ev.nodeId, "load", 0.0f, 0.0f, false, extra);
        } else {
            JSValue extra = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, extra, "success", JS_FALSE);
            emitDomEvent(ev.nodeId, "error", 0.0f, 0.0f, false, extra);
        }
    }

    if (mActiveRoot && !mAppearNodes.empty()) {
        ensureLayout();
        const float vpW = static_cast<float>(mWindow->logicalWidth());
        const float vpH = static_cast<float>(mWindow->logicalHeight());
        std::vector<std::pair<int, bool>> appearEvents;
        for (int nid : mAppearNodes) {
            DomNode *n = getNode(nid);
            if (!n) continue;
            bool visible = evaluateNodeAppearVisibility(n, mActiveRoot, vpW, vpH);
            if (visible && !n->isAppeared) {
                n->isAppeared = true;
                if (n->hasEventAppear) appearEvents.emplace_back(nid, true);
            } else if (!visible && n->isAppeared) {
                n->isAppeared = false;
                if (n->hasEventDisappear) appearEvents.emplace_back(nid, false);
            }
        }
        for (const auto &ap : appearEvents) {
            if (!getNode(ap.first)) continue;
            emitDomEvent(ap.first, ap.second ? "appear" : "disappear", 0.0f, 0.0f, false);
        }
    }
}

static DomNode *findSeekbarTarget(DomNode *hit) {
    int depth = 0;
    for (DomNode *cur = hit; cur && depth < 2; cur = cur->parent, ++depth) {
        if (cur->tag == "seekbar" && !isSeekbarDisabled(cur)) return cur;
    }
    return nullptr;
}

static bool isNodeAttachedToActiveRoot(const DomNode *node, const DomNode *activeRoot) {
    if (!node || !activeRoot) return false;
    for (const DomNode *cur = node; cur; cur = cur->parent) {
        if (cur->style.displayNone) return false;
        if (cur == activeRoot) return true;
    }
    return false;
}

static int findClickTargetIdInChain(DomNode *hit) {
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (cur->hasEventClick || cur->hasEventItemClick || cur->tag == "input" || cur->tag == "textarea" || cur->tag == "modal") {
            return cur->id;
        }
    }
    return 0;
}

static int findLongPressTargetIdInChain(DomNode *hit) {
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (cur->hasEventLongPress) {
            return cur->id;
        }
    }
    return 0;
}

static double updateSeekbarFromTouch(DomNode *sb, float sx, float sy, float vw, float vh) {
    if (!sb) return 0.0;
    float lx = 0.0f, ly = 0.0f;
    mapScreenPointToNodeLocal(sb, sx, sy, vw, vh, lx, ly);
    (void)ly;
    float padL = sb->style.paddingLeft.resolve(sb->layout.w, vw, vh);
    float padR = sb->style.paddingRight.resolve(sb->layout.w, vw, vh);
    if (std::isnan(padL)) padL = 0.0f;
    if (std::isnan(padR)) padR = 0.0f;

    float thumbR = std::clamp(sb->layout.h * 0.34f, 5.0f, 9.0f);
    auto itHs = sb->attrs.find("handleSize");
    if (itHs == sb->attrs.end()) itHs = sb->attrs.find("handle-size");
    if (itHs != sb->attrs.end() && !itHs->second.empty()) {
        float hs = std::strtof(itHs->second.c_str(), nullptr);
        thumbR = (hs <= 0.0f) ? 0.0f : std::clamp(hs * 0.5f, 2.0f, sb->layout.h * 0.5f);
    }

    float trackX = padL + thumbR;
    float trackW = std::max(1.0f, sb->layout.w - padL - padR - thumbR * 2.0f);
    double ratio = std::clamp(static_cast<double>((lx - trackX) / trackW), 0.0, 1.0);

    double minV = 0.0, maxV = 100.0, stepV = 1.0;
    auto itMin = sb->attrs.find("min");
    if (itMin != sb->attrs.end() && !itMin->second.empty()) minV = std::strtod(itMin->second.c_str(), nullptr);
    auto itMax = sb->attrs.find("max");
    if (itMax != sb->attrs.end() && !itMax->second.empty()) maxV = std::strtod(itMax->second.c_str(), nullptr);
    if (maxV <= minV) maxV = minV + 100.0;
    auto itStep = sb->attrs.find("step");
    if (itStep != sb->attrs.end() && !itStep->second.empty()) stepV = std::strtod(itStep->second.c_str(), nullptr);
    double val = minV + ratio * (maxV - minV);
    if (stepV > 0.0) {
        val = minV + std::round((val - minV) / stepV) * stepV;
    }
    val = std::clamp(val, minV, maxV);
    char buf[64];
    if (std::fabs(val - std::round(val)) < 1e-4) {
        snprintf(buf, sizeof(buf), "%.0f", std::round(val));
    } else {
        snprintf(buf, sizeof(buf), "%.4g", val);
    }
    sb->attrs["value"] = buf;
    return val;
}

static JSValue makeValueExtra(JSContext *ctx, double val) {
    JSValue extra = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, extra, "value", JS_NewFloat64(ctx, val));
    JS_SetPropertyStr(ctx, extra, "lvalue", JS_NewInt32(ctx, 0));
    JSValue det = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, det, "value", JS_NewFloat64(ctx, val));
    JS_SetPropertyStr(ctx, det, "lvalue", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, extra, "detail", det);
    return extra;
}

static int findActiveStyledAncestorId(DomNode *hit) {
    for (DomNode *cur = hit; cur; cur = cur->parent) {
        if (cur->style.hasActiveStyle) return cur->id;
    }
    return 0;
}

static void collectActivatedSubtreeNodes(DomNode *node, bool isRoot, std::vector<int> &outIds, int &maxTransMs) {
    if (!node || node->style.displayNone || node->tag == "#comment" || node->tag == "#text") return;
    if (!isRoot && (node->hasEventClick || node->hasEventItemClick || node->hasEventLongPress)) {
        // Matches stock greenui::View::setActivated(child, true, /*fromParent=*/true):
        // stop propagating activation into nested independently clickable controls.
        return;
    }
    if (node->style.hasActiveStyle) {
        outIds.push_back(node->id);
        if (node->style.transitionDurationMs > maxTransMs) {
            maxTransMs = node->style.transitionDurationMs;
        }
    }
    for (DomNode *ch : node->children) {
        collectActivatedSubtreeNodes(ch, false, outIds, maxTransMs);
    }
}

void DomBridge::clearActivePressImmediate() {
    if (!mActivePress.active && mActivePress.nodeIds.empty()) return;
    bool changed = false;
    for (int nid : mActivePress.nodeIds) {
        if (DomNode *n = getNode(nid)) {
            if (n->activeBlend > 0.0f) {
                n->activeBlend = 0.0f;
                changed = true;
            }
        }
    }
    mActivePress.active = false;
    mActivePress.releasing = false;
    mActivePress.unrenderedDown = false;
    mActivePress.rootNodeId = 0;
    mActivePress.nodeIds.clear();
    if (changed) markWindowDirty();
}

void DomBridge::activatePressForTarget(int rootNodeId, int64_t nowMs) {
    clearActivePressImmediate();
    if (rootNodeId <= 0) return;
    DomNode *root = getNode(rootNodeId);
    if (!root) return;

    std::vector<int> ids;
    int maxTransMs = 0;
    collectActivatedSubtreeNodes(root, true, ids, maxTransMs);
    if (ids.empty()) {
        // Check if an ancestor wrapper holds the ':active' style for this hit target
        for (DomNode *anc = root->parent; anc; anc = anc->parent) {
            if (anc->style.hasActiveStyle) {
                ids.push_back(anc->id);
                maxTransMs = anc->style.transitionDurationMs;
                break;
            }
            if (anc->hasEventClick || anc->hasEventItemClick || anc->hasEventLongPress) break;
        }
    }
    if (ids.empty()) return;

    for (int nid : ids) {
        if (DomNode *n = getNode(nid)) {
            n->activeBlend = 1.0f;
        }
    }
    mActivePress.active = true;
    mActivePress.releasing = false;
    mActivePress.unrenderedDown = true;
    mActivePress.rootNodeId = rootNodeId;
    mActivePress.nodeIds = std::move(ids);
    mActivePress.downMs = nowMs;
    mActivePress.fadeStartMs = 0;
    mActivePress.fadeDurationMs = (maxTransMs > 0) ? std::clamp<int64_t>(maxTransMs, 70, 220) : 110;
    markWindowDirty();
}

void DomBridge::releaseActivePress(int64_t nowMs) {
    if (!mActivePress.active) return;
    if (mActivePress.releasing) return;
    constexpr int64_t kMinHoldMs = 85;
    mActivePress.releasing = true;
    mActivePress.fadeStartMs = std::max(nowMs, mActivePress.downMs + kMinHoldMs);
    markWindowDirty();
}

void DomBridge::cancelScrollAnimation() {
    mScrollAnim.active = false;
    mScrollAnim.nodeId = 0;
    mScrollAnim.velocity = 0.0f;
    mFlingScroller.stop();
}

int64_t DomBridge::tickAnimations(int64_t nowMs) {
    if (!mIsForeground || !mActiveRoot) return -1;
    int64_t nextWakeMs = -1;
    auto mergeWake = [&](int64_t w) {
        if (w < 0) return;
        if (nextWakeMs < 0 || w < nextWakeMs) nextWakeMs = w;
    };

    if (mActivePress.active && mActivePress.releasing) {
        if (nowMs < mActivePress.fadeStartMs) {
            mergeWake(std::min<int64_t>(16, mActivePress.fadeStartMs - nowMs));
        } else {
            float dur = static_cast<float>(std::max<int64_t>(1, mActivePress.fadeDurationMs));
            float t = std::clamp(static_cast<float>(nowMs - mActivePress.fadeStartMs) / dur, 0.0f, 1.0f);
            float blend = 1.0f - (t * (2.0f - t)); // smooth quad ease-out fade
            if (t >= 1.0f || blend <= 0.005f) {
                clearActivePressImmediate();
            } else {
                bool anyLive = false;
                for (int nid : mActivePress.nodeIds) {
                    if (DomNode *n = getNode(nid)) {
                        n->activeBlend = blend;
                        anyLive = true;
                    }
                }
                if (!anyLive) {
                    clearActivePressImmediate();
                } else {
                    markWindowDirty();
                    mergeWake(16);
                }
            }
        }
    }

    if (mPointerDown && !mDragging && !mLongPressFired && mLongPressNodeId > 0) {
        int64_t elapsed = nowMs - mDownTimeMs;
        if (elapsed >= 800) {
            mLongPressFired = true;
            mClickValid = false;
            int lpId = mLongPressNodeId;
            mLongPressNodeId = 0;
            if (DomNode *lpNode = getNode(lpId)) {
                (void)lpNode;
                emitDomEvent(lpId, "longpress", mLastX, mLastY, true);
                markWindowDirty();
            }
        } else {
            mergeWake(800 - elapsed);
        }
    }

    if (mScrollAnim.active) {
        DomNode *sc = getNode(mScrollAnim.nodeId);
        if (!sc) {
            cancelScrollAnimation();
            if (!mImageFrameNodes.empty()) {
        std::vector<int> frameIds(mImageFrameNodes.begin(), mImageFrameNodes.end());
        for (int fid : frameIds) {
            DomNode *fn = getNode(fid);
            if (!fn || !fn->imageFramePlaying || fn->imageFrames.empty()) continue;
            bool inActiveTree = false;
            for (DomNode *cur = fn; cur; cur = cur->parent) {
                if (cur == mActiveRoot) {
                    inActiveTree = true;
                    break;
                }
            }
            if (!inActiveTree) continue;

            const int64_t interval = std::max(16, fn->imageFrameIntervalMs);
            if (fn->imageFrameLastTickMs <= 0) {
                fn->imageFrameLastTickMs = nowMs;
                mergeWake(interval);
                continue;
            }
            const int64_t elapsed = nowMs - fn->imageFrameLastTickMs;
            if (elapsed < interval) {
                mergeWake(interval - elapsed);
                continue;
            }

            const size_t steps = static_cast<size_t>(elapsed / interval);
            fn->imageFrameLastTickMs += static_cast<int64_t>(steps) * interval;
            const size_t count = fn->imageFrames.size();
            const size_t totalPos = fn->imageFrameIndex + steps;

            if (fn->imageFrameLoopCount <= 0) {
                const size_t nextIdx = totalPos % count;
                if (nextIdx != fn->imageFrameIndex) {
                    fn->imageFrameIndex = nextIdx;
                    markWindowDirty();
                }
                mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
            } else {
                const size_t completedCycles = totalPos / count;
                const int nextCompletedLoops = fn->imageFrameCompletedLoops + static_cast<int>(completedCycles);
                if (nextCompletedLoops >= fn->imageFrameLoopCount) {
                    fn->imageFrameIndex = count - 1;
                    fn->imageFrameCompletedLoops = fn->imageFrameLoopCount;
                    fn->imageFramePlaying = false;
                    fn->imageFrameFinished = true;
                    const int nid = fn->id;
                    const bool doEnd = fn->hasEventEnd;
                    const bool doFinish = fn->hasEventFinish;
                    markWindowDirty();
                    if (doEnd) emitDomEvent(nid, "end", 0.0f, 0.0f, false);
                    if (doFinish && getNode(nid)) emitDomEvent(nid, "finish", 0.0f, 0.0f, false);
                } else {
                    const size_t nextIdx = totalPos % count;
                    fn->imageFrameCompletedLoops = nextCompletedLoops;
                    if (nextIdx != fn->imageFrameIndex) {
                        fn->imageFrameIndex = nextIdx;
                        markWindowDirty();
                    }
                    mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
                }
            }
        }
    }

    return nextWakeMs;
        }
        if (mScrollAnim.isSlider) {
            float dur = static_cast<float>(std::max<int64_t>(1, mScrollAnim.durationMs));
            float t = std::clamp(static_cast<float>(nowMs - mScrollAnim.startMs) / dur, 0.0f, 1.0f);
            float inv = 1.0f - t;
            float ease = 1.0f - inv * inv * inv;
            float pos = mScrollAnim.startPos + (mScrollAnim.targetPos - mScrollAnim.startPos) * ease;
            if (mScrollAnim.horizontal) {
                sc->scrollX = pos;
                sc->scrollY = 0.0f;
            } else {
                sc->scrollY = pos;
                sc->scrollX = 0.0f;
            }
            markWindowDirty();
            if (t >= 1.0f) {
                int sid = sc->id;
                cancelScrollAnimation();
                if (DomNode *scDone = getNode(sid); scDone && scDone->hasEventScrollEnd) {
                    emitDomEvent(sid, "scrollend", mLastX, mLastY, false);
                }
            } else {
                mergeWake(16);
            }
        } else {
            mScrollAnim.lastTickMs = nowMs;
            float curPos = mScrollAnim.horizontal ? sc->scrollX : sc->scrollY;
            float nextPos = curPos;
            float nextVel = 0.0f;
            bool stillRunning = mFlingScroller.update(nowMs, nextPos, nextVel);
            mScrollAnim.velocity = nextVel;

            float maxPos = mScrollAnim.horizontal
                ? std::max(0.0f, sc->layout.contentW - sc->layout.w)
                : std::max(0.0f, sc->layout.contentH - sc->layout.h);
            nextPos = std::clamp(nextPos, 0.0f, maxPos);

            if (mScrollAnim.horizontal) sc->scrollX = nextPos;
            else sc->scrollY = nextPos;

            if (std::fabs(nextPos - curPos) > 0.01f) {
                markWindowDirty();
                if (sc->hasEventScroll || sc->hasEventLoadmore || sc->hasEventScrollToLower) {
                    mPendingScrollNodeId = sc->id;
                    mPendingScrollLx = mLastX;
                    mPendingScrollLy = mLastY;
                }
            }

            if (!stillRunning) {
                int sid = sc->id;
                cancelScrollAnimation();
                flushPreRenderEvents(true);
                if (DomNode *scDone = getNode(sid); scDone && scDone->hasEventScrollEnd) {
                    emitDomEvent(sid, "scrollend", mLastX, mLastY, false);
                }
            } else {
                mergeWake(16);
            }
        }
    }

    if (!mImageFrameNodes.empty()) {
        std::vector<int> frameIds(mImageFrameNodes.begin(), mImageFrameNodes.end());
        for (int fid : frameIds) {
            DomNode *fn = getNode(fid);
            if (!fn || !fn->imageFramePlaying || fn->imageFrames.empty()) continue;
            bool inActiveTree = false;
            for (DomNode *cur = fn; cur; cur = cur->parent) {
                if (cur == mActiveRoot) {
                    inActiveTree = true;
                    break;
                }
            }
            if (!inActiveTree) continue;

            const int64_t interval = std::max(16, fn->imageFrameIntervalMs);
            if (fn->imageFrameLastTickMs <= 0) {
                fn->imageFrameLastTickMs = nowMs;
                mergeWake(interval);
                continue;
            }
            const int64_t elapsed = nowMs - fn->imageFrameLastTickMs;
            if (elapsed < interval) {
                mergeWake(interval - elapsed);
                continue;
            }

            const size_t steps = static_cast<size_t>(elapsed / interval);
            fn->imageFrameLastTickMs += static_cast<int64_t>(steps) * interval;
            const size_t count = fn->imageFrames.size();
            const size_t totalPos = fn->imageFrameIndex + steps;

            if (fn->imageFrameLoopCount <= 0) {
                const size_t nextIdx = totalPos % count;
                if (nextIdx != fn->imageFrameIndex) {
                    fn->imageFrameIndex = nextIdx;
                    markWindowDirty();
                }
                mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
            } else {
                const size_t completedCycles = totalPos / count;
                const int nextCompletedLoops = fn->imageFrameCompletedLoops + static_cast<int>(completedCycles);
                if (nextCompletedLoops >= fn->imageFrameLoopCount) {
                    fn->imageFrameIndex = count - 1;
                    fn->imageFrameCompletedLoops = fn->imageFrameLoopCount;
                    fn->imageFramePlaying = false;
                    fn->imageFrameFinished = true;
                    const int nid = fn->id;
                    const bool doEnd = fn->hasEventEnd;
                    const bool doFinish = fn->hasEventFinish;
                    markWindowDirty();
                    if (doEnd) emitDomEvent(nid, "end", 0.0f, 0.0f, false);
                    if (doFinish && getNode(nid)) emitDomEvent(nid, "finish", 0.0f, 0.0f, false);
                } else {
                    const size_t nextIdx = totalPos % count;
                    fn->imageFrameCompletedLoops = nextCompletedLoops;
                    if (nextIdx != fn->imageFrameIndex) {
                        fn->imageFrameIndex = nextIdx;
                        markWindowDirty();
                    }
                    mergeWake(std::max<int64_t>(1, interval - (nowMs - fn->imageFrameLastTickMs)));
                }
            }
        }
    }

    return nextWakeMs;
}

void DomBridge::emitTouchSlotEvent(uint32_t slot, int nodeId, const char *type, float x, float y, bool bubble) {
    if (!mCtx || nodeId <= 0) return;
    float evScale = pxScale();
    if (evScale <= 0.0f) evScale = 1.0f;

    JSValue extra = JS_NewObject(mCtx);
    JS_SetPropertyStr(mCtx, extra, "pointerId", JS_NewUint32(mCtx, slot));

    JSValue touchesArr = JS_NewArray(mCtx);
    uint32_t arrIdx = 0;
    for (uint32_t s = 0; s < kOfMaxTouchSlots; ++s) {
        if (!mTouchSlots[s].active) continue;
        float sx = mTouchSlots[s].lx / evScale;
        float sy = mTouchSlots[s].ly / evScale;
        JSValue pt = JS_NewObject(mCtx);
        JS_SetPropertyStr(mCtx, pt, "identifier", JS_NewUint32(mCtx, s));
        JS_SetPropertyStr(mCtx, pt, "clientX", JS_NewFloat64(mCtx, sx));
        JS_SetPropertyStr(mCtx, pt, "clientY", JS_NewFloat64(mCtx, sy));
        JS_SetPropertyStr(mCtx, pt, "pageX", JS_NewFloat64(mCtx, sx));
        JS_SetPropertyStr(mCtx, pt, "pageY", JS_NewFloat64(mCtx, sy));
        JS_SetPropertyStr(mCtx, pt, "screenX", JS_NewFloat64(mCtx, sx));
        JS_SetPropertyStr(mCtx, pt, "screenY", JS_NewFloat64(mCtx, sy));
        JS_SetPropertyUint32(mCtx, touchesArr, arrIdx++, pt);
    }
    JS_SetPropertyStr(mCtx, extra, "touches", touchesArr);
    emitDomEvent(nodeId, type, x, y, bubble, extra);
}

void DomBridge::onTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
    if (!mActiveRoot || pointerSlot >= kOfMaxTouchSlots) return;
    if (pointerSlot > 0) {
        auto &slot = mTouchSlots[pointerSlot];
        if (phase == TouchPhase::Down) {
            ensureLayout();
            DomNode *rawHit = nullptr;
            DomNode *hit = hitTestTouchAdjusted(lx, ly, rawHit);
            slot.active = true;
            slot.targetNodeId = hit ? hit->id : 0;
            slot.clickTargetId = findClickTargetIdInChain(hit);
            slot.hasTouchListener = hasTouchListenerInChain(hit);
            slot.clickValid = true;
            slot.downX = slot.lx = lx;
            slot.downY = slot.ly = ly;
            if (slot.targetNodeId > 0 && slot.hasTouchListener) {
                emitTouchSlotEvent(pointerSlot, slot.targetNodeId, "touchstart", lx, ly, true);
            }
        } else if (phase == TouchPhase::Move) {
            if (!slot.active) return;
            slot.lx = lx;
            slot.ly = ly;
            if (std::hypot(lx - slot.downX, ly - slot.downY) > 24.0f) {
                slot.clickValid = false;
            }
            if (slot.targetNodeId > 0 && slot.hasTouchListener) {
                emitTouchSlotEvent(pointerSlot, slot.targetNodeId, "touchmove", lx, ly, true);
            }
        } else if (phase == TouchPhase::Up) {
            if (!slot.active) return;
            slot.lx = lx;
            slot.ly = ly;
            int targetId = slot.targetNodeId;
            bool hasTouch = slot.hasTouchListener;
            slot = TouchSlotState{};
            if (targetId > 0 && hasTouch) {
                emitTouchSlotEvent(pointerSlot, targetId, "touchend", lx, ly, true);
            }
        } else if (phase == TouchPhase::Cancel) {
            if (!slot.active) return;
            slot.lx = lx;
            slot.ly = ly;
            int targetId = slot.targetNodeId;
            bool hasTouch = slot.hasTouchListener;
            slot = TouchSlotState{};
            if (targetId > 0 && hasTouch) {
                emitTouchSlotEvent(pointerSlot, targetId, "touchcancel", lx, ly, true);
            }
        }
        return;
    }
    const auto &prof = activeDeviceProfile();
    const float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    const float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    const float baseSlopX = std::clamp(vw * 0.016f, 13.0f, 15.5f);
    const float baseSlopY = std::clamp(vh * 0.048f, 12.0f, 13.5f);
    const float fastSlopX = 9.5f;
    const float fastSlopY = 7.5f;
    const bool fastCanvas = (mTouchModePref == TouchModePref::Game) ||
                            (mTouchModePref == TouchModePref::Auto && mImmersiveMode);
    mTouchCond.setResponsiveCanvasMode(fastCanvas);
    int64_t nowMs = (eventTimeMs > 0) ? eventTimeMs : bridgeMonotonicMs();

    auto resetGestureState = [&]() {
        mSeenMove = false;
        mDownNodeId = 0;
        mRawDownNodeId = 0;
        mScrollNodeId = 0;
        mSeekbarNodeId = 0;
        mSeekbarDragging = false;
        mClickTargetId = 0;
        mLongPressNodeId = 0;
        mClickValid = false;
        mAbsorbedFlingTap = false;
        mLongPressFired = false;
        mTouchCancelledToChild = false;
        mDownHasTouchListener = false;
        mDragging = false;
        mScrollStartedEmitted = false;
    };

    if (phase == TouchPhase::Down) {
        ensureLayout();
        mPointerDown = true;
        resetGestureState();
        mDownTimeMs = nowMs;
        mDownX = mLastX = mLastRawX = lx;
        mDownY = mLastY = mLastRawY = ly;
        mTouchCond.onDown(lx, ly, nowMs);
        mVelTracker.reset();
        mVelTracker.addSample(lx, ly, nowMs, /*isMoveEvent=*/false);

        DomNode *rawHit = nullptr;
        DomNode *hit = hitTestTouchAdjusted(lx, ly, rawHit);
        mDownNodeId = hit ? hit->id : 0;
        mRawDownNodeId = rawHit ? rawHit->id : mDownNodeId;
        mDownHasTouchListener = hasTouchListenerInChain(hit);

        // If user taps while a scroll/slider animation is active on an ancestor, brake cleanly
        if (mScrollAnim.active) {
            int animNodeId = mScrollAnim.nodeId;
            bool animHoriz = mScrollAnim.horizontal;
            bool animIsSlider = mScrollAnim.isSlider;
            float animTarget = mScrollAnim.targetPos;
            float animVel = animIsSlider ? 0.0f : mFlingScroller.currentVelocity();
            float animRem = 0.0f;
            bool isAncestor = false;
            for (DomNode *cur = hit ? hit : rawHit; cur; cur = cur->parent) {
                if (cur->id == animNodeId) {
                    isAncestor = true;
                    break;
                }
            }
            if (!isAncestor) {
                if (DomNode *animNode = getNode(animNodeId)) {
                    float rx = 0, ry = 0, rw = 0, rh = 0;
                    if (computeNodeScreenRect(animNode, vw, vh, rx, ry, rw, rh) &&
                        lx >= rx && lx <= rx + rw && ly >= ry && ly <= ry + rh) {
                        isAncestor = true;
                    }
                }
            }
            if (isAncestor) {
                if (DomNode *animNode = getNode(animNodeId)) {
                    float curPos = animHoriz ? animNode->scrollX : animNode->scrollY;
                    if (animIsSlider) {
                        if (std::fabs(animTarget - curPos) >= 18.0f) {
                            mAbsorbedFlingTap = true;
                            mClickValid = false;
                            mLongPressNodeId = 0;
                            return;
                        }
                        if (animHoriz) { animNode->scrollX = animTarget; animNode->scrollY = 0.0f; }
                        else { animNode->scrollY = animTarget; animNode->scrollX = 0.0f; }
                        cancelScrollAnimation();
                        markWindowDirty();
                        if (animNode->hasEventScrollEnd) {
                            emitDomEvent(animNodeId, "scrollend", lx, ly, false);
                        }
                        ensureLayout();
                        hit = hitTestTouchAdjusted(lx, ly, rawHit);
                        mDownNodeId = hit ? hit->id : 0;
                        mRawDownNodeId = rawHit ? rawHit->id : mDownNodeId;
                        mDownHasTouchListener = hasTouchListenerInChain(hit);
                    } else {
                        animRem = mFlingScroller.remainingDistance(curPos);
                        // Only swallow tap as a brake if list is actively coasting; allow direct tap when nearly settled
                        bool fastFling = (std::fabs(animVel) >= 110.0f && animRem >= 8.0f);
                        cancelScrollAnimation();
                        markWindowDirty();
                        if (animNode->hasEventScrollEnd) {
                            emitDomEvent(animNodeId, "scrollend", lx, ly, false);
                        }
                        ensureLayout();
                        hit = hitTestTouchAdjusted(lx, ly, rawHit);
                        mDownNodeId = hit ? hit->id : 0;
                        mRawDownNodeId = rawHit ? rawHit->id : mDownNodeId;
                        mDownHasTouchListener = hasTouchListenerInChain(hit);
                        if (fastFling) {
                            mAbsorbedFlingTap = true;
                            mClickValid = false;
                            mLongPressNodeId = 0;
                            return;
                        }
                    }
                } else {
                    cancelScrollAnimation();
                }
            } else {
                if (!animIsSlider) cancelScrollAnimation();
            }
        }

        if (DomNode *sb = findSeekbarTarget(hit)) {
            mSeekbarNodeId = sb->id;
            mSeekbarDragging = false;
            mLastSeekbarEmitMs = 0;
            mLastSeekbarVal = -1e9;
            if (auto itVal = sb->attrs.find("value"); itVal != sb->attrs.end() && !itVal->second.empty()) {
                mLastSeekbarVal = std::strtod(itVal->second.c_str(), nullptr);
            }
            return;
        }

        mClickTargetId = findClickTargetIdInChain(hit);
        mLongPressNodeId = findLongPressTargetIdInChain(hit);
        mClickValid = true;
        int pressRootId = (mClickTargetId > 0) ? mClickTargetId
                        : ((mLongPressNodeId > 0) ? mLongPressNodeId : findActiveStyledAncestorId(hit));
        activatePressForTarget(pressRootId, nowMs);

        mTouchSlots[0].active = true;
        mTouchSlots[0].downX = mTouchSlots[0].lx = lx;
        mTouchSlots[0].downY = mTouchSlots[0].ly = ly;
        mTouchSlots[0].targetNodeId = mDownNodeId;
        mTouchSlots[0].hasTouchListener = mDownHasTouchListener;

        if (mDownNodeId > 0 && mDownHasTouchListener) {
            emitTouchSlotEvent(0, mDownNodeId, "touchstart", lx, ly, true);
        }
    } else if (phase == TouchPhase::Move) {
        if (!mPointerDown) return;
        bool firstMove = !mSeenMove;
        mSeenMove = true;
        mLastRawX = lx;
        mLastRawY = ly;

        if (firstMove && !mDragging && !mSeekbarDragging &&
            (nowMs - mDownTimeMs) <= 10 &&
            std::hypot(lx - mDownX, ly - mDownY) > (mSeekbarNodeId == 0 ? 95.0f : 110.0f)) {
            // Re-anchor touch-down if the controller emitted a stale slot position just before the real coordinate
            if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
                mTouchSlots[0].active = false;
                emitTouchSlotEvent(0, mDownNodeId, "touchcancel", lx, ly, true);
            }
            resetGestureState();
            mPointerDown = true;
            mSeenMove = true;
            mDownTimeMs = nowMs;
            mDownX = mLastX = mLastRawX = lx;
            mDownY = mLastY = mLastRawY = ly;
            mTouchCond.onDown(lx, ly, nowMs);
            mVelTracker.reset();
            mVelTracker.addSample(lx, ly, nowMs, /*isMoveEvent=*/false);
            ensureLayout();
            DomNode *rawReHit = nullptr;
            DomNode *reHit = hitTestTouchAdjusted(lx, ly, rawReHit);
            mDownNodeId = reHit ? reHit->id : 0;
            mRawDownNodeId = rawReHit ? rawReHit->id : mDownNodeId;
            mDownHasTouchListener = hasTouchListenerInChain(reHit);
            if (DomNode *sb = findSeekbarTarget(reHit)) {
                mSeekbarNodeId = sb->id;
                mSeekbarDragging = false;
                mLastSeekbarEmitMs = 0;
                mLastSeekbarVal = -1e9;
                if (auto itVal = sb->attrs.find("value"); itVal != sb->attrs.end() && !itVal->second.empty()) {
                    mLastSeekbarVal = std::strtod(itVal->second.c_str(), nullptr);
                }
                return;
            }
            mClickTargetId = findClickTargetIdInChain(reHit);
            mLongPressNodeId = findLongPressTargetIdInChain(reHit);
            mClickValid = true;
            int pressRootId = (mClickTargetId > 0) ? mClickTargetId
                            : ((mLongPressNodeId > 0) ? mLongPressNodeId : findActiveStyledAncestorId(reHit));
            activatePressForTarget(pressRootId, nowMs);
            if (mDownNodeId > 0 && mDownHasTouchListener) {
                emitDomEvent(mDownNodeId, "touchstart", lx, ly, true);
            }
            return;
        }

        float fx = lx, fy = ly;
        mTouchCond.onMove(lx, ly, nowMs, mDragging || mSeekbarDragging, fx, fy);
        mVelTracker.addSample(fx, fy, nowMs, /*isMoveEvent=*/true);

        if (mSeekbarNodeId > 0) {
            DomNode *sb = getNode(mSeekbarNodeId);
            if (!sb) {
                mSeekbarNodeId = 0;
                return;
            }
            if (!mSeekbarDragging) {
                float adx = std::fabs(fx - mDownX);
                float ady = std::fabs(fy - mDownY);
                if (ady > 14.0f && ady > adx * 1.45f) {
                    // Yield vertical gesture back to parent scroller
                    mSeekbarNodeId = 0;
                } else if (adx >= 4.5f) {
                    mSeekbarDragging = true;
                    mTouchCond.primeDragAnchor(fx, fy, nowMs);
                } else {
                    return;
                }
            }
            if (mSeekbarNodeId > 0) {
                mLastX = fx;
                mLastY = fy;
                double val = updateSeekbarFromTouch(sb, fx, fy, vw, vh);
                markWindowDirty();
                if (sb->hasEventChanging) {
                    int64_t intervalMs = 100;
                    if (auto itInt = sb->attrs.find("changingInterval"); itInt != sb->attrs.end() && !itInt->second.empty()) {
                        intervalMs = std::max<int64_t>(16, std::strtoll(itInt->second.c_str(), nullptr, 10));
                    }
                    if (std::fabs(val - mLastSeekbarVal) > 1e-4 &&
                        (mLastSeekbarEmitMs == 0 || nowMs - mLastSeekbarEmitMs >= intervalMs)) {
                        mLastSeekbarVal = val;
                        mLastSeekbarEmitMs = nowMs;
                        emitDomEvent(sb->id, "changing", fx, fy, false, makeValueExtra(mCtx, val));
                    }
                }
                return;
            }
        }

        float dx = fx - mLastX;
        float dy = fy - mLastY;
        float totalDx = fx - mDownX;
        float totalDy = fy - mDownY;
        mLastX = fx;
        mLastY = fy;

        if (!mDragging) {
            float liveVx = 0.0f, liveVy = 0.0f;
            mVelTracker.computeVelocity(nowMs, liveVx, liveVy);

            auto effectiveAxisSlop = [&](bool horiz, float totalDelta, float axisVel) -> float {
                float baseSlop = horiz ? baseSlopX : baseSlopY;
                float fastSlop = horiz ? fastSlopX : fastSlopY;
                if (mTouchCond.consistentSteps(horiz) >= 2 &&
                    mTouchCond.axisStraightness(horiz, totalDelta) >= 0.78f) {
                    float speedFactor = std::clamp((std::fabs(axisVel) - 120.0f) / 260.0f, 0.0f, 1.0f);
                    return baseSlop - (baseSlop - fastSlop) * speedFactor;
                }
                return baseSlop;
            };

            const float effSlopX = effectiveAxisSlop(true, totalDx, liveVx);
            const float effSlopY = effectiveAxisSlop(false, totalDy, liveVy);
            const float adx = std::fabs(totalDx);
            const float ady = std::fabs(totalDy);

            if (adx > effSlopX || ady > effSlopY) {
                ensureLayout();
                const bool horizPrimary = (adx / effSlopX) >= (ady / effSlopY);
                const bool horizSec = !horizPrimary;
                const float priAbs = horizPrimary ? adx : ady;
                const float secAbs = horizPrimary ? ady : adx;
                const float priSlop = horizPrimary ? effSlopX : effSlopY;
                const float secSlop = horizSec ? effSlopX : effSlopY;
                const float priVel = horizPrimary ? liveVx : liveVy;
                const float secVel = horizSec ? liveVx : liveVy;

                DomNode *startHit = getNode(mDownNodeId);
                DomNode *rawStartHit = getNode(mRawDownNodeId);

                auto findScroller = [&](bool checkHoriz, bool requireCanScroll, bool &outLocalHoriz) -> DomNode * {
                    for (DomNode *rootCand : {startHit, rawStartHit}) {
                        for (DomNode *cur = rootCand; cur; cur = cur->parent) {
                            float locDx = 0.0f, locDy = 0.0f;
                            rotateVectorToNodeLocal(cur, totalDx, totalDy, locDx, locDy);
                            float locUX = 0.0f, locUY = 0.0f;
                            rotateVectorToNodeLocal(cur, checkHoriz ? 1.0f : 0.0f, checkHoriz ? 0.0f : 1.0f,
                                                    locUX, locUY);
                            bool locHoriz = (std::fabs(locUX) >= std::fabs(locUY));
                            float locDelta = locHoriz ? locDx : locDy;
                            if (requireCanScroll ? canScrollInDelta(cur, locHoriz, locDelta)
                                                 : isScrollableDirectionEnabled(cur, locHoriz)) {
                                outLocalHoriz = locHoriz;
                                return cur;
                            }
                        }
                    }
                    return nullptr;
                };

                DomNode *dirSc = nullptr;
                bool horizGesture = horizPrimary;
                bool localHorizChosen = horizPrimary;
                float chosenSlop = priSlop;

                if (priAbs > priSlop &&
                    mTouchCond.isSwipeConfirmed(horizPrimary, horizPrimary ? totalDx : totalDy, priVel)) {
                    dirSc = findScroller(horizPrimary, /*requireCanScroll=*/true, localHorizChosen);
                    if (dirSc) {
                        horizGesture = horizPrimary;
                        chosenSlop = priSlop;
                    }
                }
                if (!dirSc && secAbs > secSlop && priAbs <= secAbs * 2.1f &&
                    mTouchCond.isSwipeConfirmed(horizSec, horizSec ? totalDx : totalDy, secVel)) {
                    dirSc = findScroller(horizSec, /*requireCanScroll=*/true, localHorizChosen);
                    if (dirSc) {
                        horizGesture = horizSec;
                        chosenSlop = secSlop;
                    }
                }

                if (dirSc) {
                    if (mScrollAnim.active && mScrollAnim.isSlider) {
                        if (DomNode *an = getNode(mScrollAnim.nodeId); an && an->id != dirSc->id) {
                            if (mScrollAnim.horizontal) {
                                an->scrollX = mScrollAnim.targetPos;
                                an->scrollY = 0.0f;
                            } else {
                                an->scrollY = mScrollAnim.targetPos;
                                an->scrollX = 0.0f;
                            }
                        }
                    }
                    cancelScrollAnimation();
                    clearActivePressImmediate();
                    mDragging = true;
                    mClickValid = false;
                    mLongPressNodeId = 0;
                    mScrollNodeId = dirSc->id;
                    mScrollAxisHorizontal = localHorizChosen;
                    mScrollStartOffset = localHorizChosen ? dirSc->scrollX : dirSc->scrollY;

                    // Smooth slop subtraction (greenui / LVGL): avoid both 20px initial jump and 0px dead frame
                    float gestureTotal = horizGesture ? totalDx : totalDy;
                    float overSlop = std::max(0.0f, std::fabs(gestureTotal) - chosenSlop);
                    float initStep = std::copysign(std::min(overSlop, 6.0f), gestureTotal);
                    dx = horizGesture ? initStep : 0.0f;
                    dy = horizGesture ? 0.0f : initStep;

                    mTouchCond.primeDragAnchor(fx, fy, nowMs);
                    mVelTracker.reset();
                    mVelTracker.addSample(fx, fy, nowMs, /*isMoveEvent=*/true);
                    if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
                        mTouchCancelledToChild = true;
                        emitDomEvent(mDownNodeId, "touchcancel", fx, fy, true);
                    }
                } else {
                    // Check if user is pulling against a hard boundary of an overflowable scroller
                    DomNode *boundarySc = nullptr;
                    bool dummyHoriz = false;
                    bool boundaryConfirmed = false;
                    if (priAbs > 17.5f ||
                        (priAbs > 12.0f && mTouchCond.consistentSteps(horizPrimary) >= 2 && std::fabs(priVel) >= 220.0f)) {
                        boundarySc = findScroller(horizPrimary, /*requireCanScroll=*/false, dummyHoriz);
                        boundaryConfirmed = (boundarySc != nullptr);
                    }
                    if (!boundaryConfirmed &&
                        (secAbs > 17.5f ||
                         (secAbs > 12.0f && mTouchCond.consistentSteps(horizSec) >= 2 && std::fabs(secVel) >= 220.0f)) &&
                        priAbs <= secAbs * 1.8f) {
                        boundarySc = findScroller(horizSec, /*requireCanScroll=*/false, dummyHoriz);
                        boundaryConfirmed = (boundarySc != nullptr);
                    }

                    if (boundaryConfirmed || std::hypot(totalDx, totalDy) > 16.0f) {
                        clearActivePressImmediate();
                        mClickValid = false;
                        mLongPressNodeId = 0;
                        if (boundaryConfirmed && mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
                            mTouchCancelledToChild = true;
                            emitDomEvent(mDownNodeId, "touchcancel", fx, fy, true);
                        }
                    }
                }
            }
        }

        if (!mDragging && mClickValid && mClickTargetId > 0) {
            ensureLayout();
            float rx = 0, ry = 0, rw = 0, rh = 0;
            if (DomNode *ct = getNode(mClickTargetId);
                ct && computeNodeScreenRect(ct, vw, vh, rx, ry, rw, rh) && rw > 0.5f && rh > 0.5f) {
                const float kOutSlop = 20.0f;
                if (fx < rx - kOutSlop || fx > rx + rw + kOutSlop ||
                    fy < ry - kOutSlop || fy > ry + rh + kOutSlop) {
                    clearActivePressImmediate();
                    mClickValid = false;
                    mLongPressNodeId = 0;
                }
            }
        }

        if (mDragging && mScrollNodeId > 0) {
            ensureLayout();
            if (DomNode *sc = getNode(mScrollNodeId)) {
                float locDx = dx, locDy = dy;
                rotateVectorToNodeLocal(sc, dx, dy, locDx, locDy);
                float maxY = std::max(0.0f, sc->layout.contentH - sc->layout.h);
                float maxX = std::max(0.0f, sc->layout.contentW - sc->layout.w);
                float nextX = mScrollAxisHorizontal ? std::clamp(sc->scrollX - locDx, 0.0f, maxX) : sc->scrollX;
                float nextY = mScrollAxisHorizontal ? sc->scrollY : std::clamp(sc->scrollY - locDy, 0.0f, maxY);
                if (sc->isSliderCarousel()) {
                    if (sc->isHorizontalScroller()) nextY = 0.0f;
                    else nextX = 0.0f;
                }
                if (std::fabs(nextY - sc->scrollY) > 0.01f || std::fabs(nextX - sc->scrollX) > 0.01f) {
                    if (!mScrollStartedEmitted && sc->hasEventScrollStart) {
                        mScrollStartedEmitted = true;
                        int sid = sc->id;
                        emitDomEvent(sid, "scrollstart", fx, fy, false);
                        sc = getNode(sid);
                        if (!sc) return;
                    } else if (!mScrollStartedEmitted) {
                        mScrollStartedEmitted = true;
                    }
                    sc->scrollY = nextY;
                    sc->scrollX = nextX;
                    markWindowDirty();
                    if (sc->hasEventScroll || sc->hasEventLoadmore || sc->hasEventScrollToLower) {
                        mPendingScrollNodeId = sc->id;
                        mPendingScrollLx = fx;
                        mPendingScrollLy = fy;
                    }
                }
            }
        }
        mTouchSlots[0].lx = fx;
        mTouchSlots[0].ly = fy;
        if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
            emitTouchSlotEvent(0, mDownNodeId, "touchmove", fx, fy, true);
        }
    } else if (phase == TouchPhase::Up) {
        if (!mPointerDown) return;
        mPointerDown = false;

        bool wasPeelJump = false;
        float ux = lx, uy = ly;
        mTouchCond.stabilizeRelease(lx, ly, nowMs, ux, uy, wasPeelJump);
        if (!wasPeelJump && std::hypot(lx - mLastRawX, ly - mLastRawY) >= 1.0f) {
            mVelTracker.addSample(ux, uy, nowMs, /*isMoveEvent=*/true);
        }
        if (!mDragging && !wasPeelJump && std::hypot(lx - mDownX, ly - mDownY) > 16.0f) {
            mClickValid = false;
            mLongPressNodeId = 0;
        }

        if (mSeekbarNodeId > 0) {
            int sbId = mSeekbarNodeId;
            float sbX = ux;
            float sbY = uy;
            if (mSeekbarDragging) {
                mTouchCond.stabilizeDragRelease(lx, ly, nowMs, mLastX, mLastY, sbX, sbY);
            }
            if (DomNode *sb = getNode(sbId)) {
                double val = updateSeekbarFromTouch(sb, sbX, sbY, vw, vh);
                markWindowDirty();
                if (sb->hasEventInput) {
                    mLastSeekbarVal = val;
                    emitDomEvent(sb->id, "change", sbX, sbY, false, makeValueExtra(mCtx, val));
                } else if (sb->hasEventChanging && std::fabs(val - mLastSeekbarVal) > 1e-4) {
                    mLastSeekbarVal = val;
                    emitDomEvent(sb->id, "changing", sbX, sbY, false, makeValueExtra(mCtx, val));
                }
            }
            resetGestureState();
            return;
        }

        flushPreRenderEvents(true);
        float vx = 0.0f, vy = 0.0f;
        mVelTracker.computeVelocity(nowMs, vx, vy);

        bool startedAnim = false;
        if (mDragging && mScrollNodeId > 0) {
            if (DomNode *sc = getNode(mScrollNodeId)) {
                float locVx = vx, locVy = vy;
                rotateVectorToNodeLocal(sc, vx, vy, locVx, locVy);
                if (sc->isSliderCarousel()) {
                    bool horiz = sc->isHorizontalScroller();
                    float pageSize = horiz ? sc->layout.w : sc->layout.h;
                    float contentSize = horiz ? sc->layout.contentW : sc->layout.contentH;
                    if (pageSize > 1.0f) {
                        int pageCount = std::max(1, static_cast<int>(std::round(contentSize / pageSize)));
                        int prevIdx = std::clamp(static_cast<int>(std::round(mScrollStartOffset / pageSize)),
                                                 0, pageCount - 1);
                        float curPos = horiz ? sc->scrollX : sc->scrollY;
                        float delta = curPos - mScrollStartOffset;
                        float vAxis = horiz ? -locVx : -locVy;
                        int targetIdx = prevIdx;
                        if (std::fabs(vAxis) >= 165.0f) {
                            targetIdx = std::clamp(prevIdx + (vAxis > 0.0f ? 1 : -1), 0, pageCount - 1);
                        } else if (std::fabs(delta) > pageSize * 0.18f) {
                            targetIdx = std::clamp(prevIdx + (delta > 0.0f ? 1 : -1), 0, pageCount - 1);
                        } else {
                            targetIdx = std::clamp(static_cast<int>(std::round(curPos / pageSize)),
                                                   0, pageCount - 1);
                        }
                        float maxPos = std::max(0.0f, contentSize - pageSize);
                        float targetPos = std::clamp(targetIdx * pageSize, 0.0f, maxPos);
                        if (std::fabs(targetPos - curPos) > 0.5f) {
                            mScrollAnim.active = true;
                            mScrollAnim.nodeId = sc->id;
                            mScrollAnim.isSlider = true;
                            mScrollAnim.horizontal = horiz;
                            mScrollAnim.startPos = curPos;
                            mScrollAnim.targetPos = targetPos;
                            mScrollAnim.velocity = 0.0f;
                            mScrollAnim.startMs = nowMs;
                            mScrollAnim.durationMs = 220;
                            mScrollAnim.lastTickMs = nowMs;
                            startedAnim = true;
                        } else {
                            if (horiz) {
                                sc->scrollX = targetPos;
                                sc->scrollY = 0.0f;
                            } else {
                                sc->scrollY = targetPos;
                                sc->scrollX = 0.0f;
                            }
                        }
                        sc->attrs["index"] = std::to_string(targetIdx);
                        markWindowDirty();
                        if (targetIdx != prevIdx && sc->hasEventInput) {
                            int sid = sc->id;
                            JSValue extra = JS_NewObject(mCtx);
                            JS_SetPropertyStr(mCtx, extra, "index", JS_NewInt32(mCtx, targetIdx));
                            JSValue det = JS_NewObject(mCtx);
                            JS_SetPropertyStr(mCtx, det, "index", JS_NewInt32(mCtx, targetIdx));
                            JS_SetPropertyStr(mCtx, extra, "detail", det);
                            emitDomEvent(sid, "change", ux, uy, false, extra);
                        }
                    }
                } else {
                    float vAxis = mScrollAxisHorizontal ? -locVx : -locVy;
                    float curPos = mScrollAxisHorizontal ? sc->scrollX : sc->scrollY;
                    float maxPos = mScrollAxisHorizontal
                        ? std::max(0.0f, sc->layout.contentW - sc->layout.w)
                        : std::max(0.0f, sc->layout.contentH - sc->layout.h);
                    bool atEdge = (curPos <= 0.5f && vAxis < 0.0f) || (curPos >= maxPos - 0.5f && vAxis > 0.0f);
                    if (!atEdge && mFlingScroller.startFling(curPos, vAxis, 0.0f, maxPos, nowMs)) {
                        mScrollAnim.active = true;
                        mScrollAnim.nodeId = sc->id;
                        mScrollAnim.isSlider = false;
                        mScrollAnim.horizontal = mScrollAxisHorizontal;
                        mScrollAnim.startPos = curPos;
                        mScrollAnim.targetPos = mFlingScroller.targetPos();
                        mScrollAnim.velocity = vAxis;
                        mScrollAnim.startMs = nowMs;
                        mScrollAnim.durationMs = 0;
                        mScrollAnim.lastTickMs = nowMs;
                        startedAnim = true;
                        markWindowDirty();
                    }
                }
            }
        } else if (!mDragging && !wasPeelJump && !mAbsorbedFlingTap && !mSeekbarDragging) {
            const float upTotalDx = lx - mDownX;
            const float upTotalDy = ly - mDownY;
            const float upDist = std::hypot(upTotalDx, upTotalDy);
            if (upDist > 16.0f && (std::fabs(vx) >= 180.0f || std::fabs(vy) >= 180.0f)) {
                ensureLayout();
                const bool horizPri = std::fabs(upTotalDx) >= std::fabs(upTotalDy);
                DomNode *sHit = getNode(mDownNodeId);
                DomNode *rsHit = getNode(mRawDownNodeId);
                for (bool checkH : {horizPri, !horizPri}) {
                    DomNode *foundSc = nullptr;
                    bool foundLocH = checkH;
                    for (DomNode *cand : {sHit, rsHit}) {
                        for (DomNode *cur = cand; cur; cur = cur->parent) {
                            float ldx = 0.0f, ldy = 0.0f;
                            rotateVectorToNodeLocal(cur, upTotalDx, upTotalDy, ldx, ldy);
                            float lux = 0.0f, luy = 0.0f;
                            rotateVectorToNodeLocal(cur, checkH ? 1.0f : 0.0f, checkH ? 0.0f : 1.0f, lux, luy);
                            bool locH = (std::fabs(lux) >= std::fabs(luy));
                            float locDelta = locH ? ldx : ldy;
                            if (canScrollInDelta(cur, locH, locDelta)) {
                                foundSc = cur;
                                foundLocH = locH;
                                break;
                            }
                        }
                        if (foundSc) break;
                    }
                    if (foundSc && !foundSc->isSliderCarousel()) {
                        float locVx = vx, locVy = vy;
                        rotateVectorToNodeLocal(foundSc, vx, vy, locVx, locVy);
                        float vAxis = foundLocH ? -locVx : -locVy;
                        float curPos = foundLocH ? foundSc->scrollX : foundSc->scrollY;
                        float maxPos = foundLocH
                            ? std::max(0.0f, foundSc->layout.contentW - foundSc->layout.w)
                            : std::max(0.0f, foundSc->layout.contentH - foundSc->layout.h);
                        bool atEdge = (curPos <= 0.5f && vAxis < 0.0f) || (curPos >= maxPos - 0.5f && vAxis > 0.0f);
                        if (!atEdge && std::fabs(vAxis) >= 180.0f &&
                            mFlingScroller.startFling(curPos, vAxis, 0.0f, maxPos, nowMs)) {
                            cancelScrollAnimation();
                            mScrollAnim.active = true;
                            mScrollAnim.nodeId = foundSc->id;
                            mScrollAnim.isSlider = false;
                            mScrollAnim.horizontal = foundLocH;
                            mScrollAnim.startPos = curPos;
                            mScrollAnim.targetPos = mFlingScroller.targetPos();
                            mScrollAnim.velocity = vAxis;
                            mScrollAnim.startMs = nowMs;
                            mScrollAnim.durationMs = 0;
                            mScrollAnim.lastTickMs = nowMs;
                            startedAnim = true;
                            markWindowDirty();
                            break;
                        }
                    }
                }
            }
        }
        if (!startedAnim && mScrollStartedEmitted && mScrollNodeId > 0) {
            if (DomNode *sc = getNode(mScrollNodeId)) {
                if (sc->hasEventScrollEnd) {
                    emitDomEvent(sc->id, "scrollend", ux, uy, false);
                }
            }
        }
        mTouchSlots[0] = TouchSlotState{};
        if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
            emitTouchSlotEvent(0, mDownNodeId, "touchend", ux, uy, true);
        }
        if (!mDragging && mClickValid && !mLongPressFired && !mAbsorbedFlingTap) {
            ensureLayout();
            DomNode *stickyNode = (mClickTargetId > 0) ? getNode(mClickTargetId) : getNode(mDownNodeId);
            if (stickyNode && stickyNode->tag == "modal") {
                auto itCan = stickyNode->attrs.find("cancelable");
                if (itCan == stickyNode->attrs.end() || (itCan->second != "false" && itCan->second != "0")) {
                    if (stickyNode->hasEventDismiss) {
                        int mid = stickyNode->id;
                        emitDomEvent(mid, "dismiss", ux, uy, false);
                    }
                }
            }
            bool inBounds = true;
            DomNode *liveClickNode = nullptr;
            if (mClickTargetId > 0) {
                if (DomNode *ct = getNode(mClickTargetId);
                    ct && isNodeAttachedToActiveRoot(ct, mActiveRoot) &&
                    (ct->hasEventClick || ct->hasEventItemClick || ct->tag == "input" || ct->tag == "textarea" || ct->tag == "modal")) {
                    liveClickNode = ct;
                    float rx = 0, ry = 0, rw = 0, rh = 0;
                    if (computeNodeScreenRect(ct, vw, vh, rx, ry, rw, rh) && rw > 0.5f && rh > 0.5f) {
                        const float kOutSlop = 20.0f;
                        if (ux < rx - kOutSlop || ux > rx + rw + kOutSlop ||
                            uy < ry - kOutSlop || uy > ry + rh + kOutSlop) {
                            inBounds = false;
                        }
                    }
                }
            }
            if (inBounds) {
                int clickTarget = 0;
                if (liveClickNode) {
                    clickTarget = liveClickNode->id;
                } else {
                    DomNode *rawUp = nullptr;
                    DomNode *upHit = hitTestTouchAdjusted(ux, uy, rawUp);
                    int upClickId = findClickTargetIdInChain(upHit);
                    if (upClickId > 0) {
                        clickTarget = upClickId;
                    } else if (mDownNodeId > 0) {
                        if (DomNode *dn = getNode(mDownNodeId); dn && isNodeAttachedToActiveRoot(dn, mActiveRoot)) {
                            clickTarget = dn->id;
                        }
                    }
                    if (clickTarget == 0 && upHit) {
                        clickTarget = upHit->id;
                    }
                }
                if (clickTarget > 0) {
                    DomNode *clickNode = getNode(clickTarget);
                    if (clickNode && clickNode->tag == "richtext") {
                        float locUx = 0, locUy = 0;
                        bool hitFrag = false;
                        std::string pseudoRef;
                        int srcNodeId = 0;
                        float rw = clickNode->layout.w;
                        float rh = clickNode->layout.h;
                        if (rw > 0.1f && rh > 0.1f) {
                            mapScreenPointToNodeLocal(clickNode, ux, uy, vw, vh, locUx, locUy);
                            const ComputedStyle &st = clickNode->style;
                            float padL = st.paddingLeft.resolve(rw, vw, vh);
                            float padR = st.paddingRight.resolve(rw, vw, vh);
                            float padT = st.paddingTop.resolve(rw, vw, vh);
                            float padB = st.paddingBottom.resolve(rw, vw, vh);
                            if (std::isnan(padL)) padL = 0;
                            if (std::isnan(padR)) padR = 0;
                            if (std::isnan(padT)) padT = 0;
                            if (std::isnan(padB)) padB = 0;
                            padL += st.borderLeftWidth;
                            padR += st.borderRightWidth;
                            padT += st.borderTopWidth;
                            padB += st.borderBottomWidth;
                            float availW = std::max(1.0f, rw - padL - padR);
                            cairo_t *mcr = mWindow ? mWindow->getMeasureContext() : nullptr;
                            RichTextLayout rtl = computeRichTextLayout(clickNode, availW, vw, vh, 1.0f, mcr);
                            float baseLineH = st.lineHeight > 0.0f
                                                  ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                                                  : std::round(st.fontSize * 1.32f);
                            float baseTop = padT;
                            if (rtl.height > 0.5f && rh > rtl.height + padT + padB && rtl.height <= baseLineH * 1.25f) {
                                baseTop = std::max(padT, (rh - rtl.height) * 0.5f);
                            }
                            hitFrag = hitTestRichText(rtl, locUx - padL, locUy - baseTop, pseudoRef, srcNodeId);
                        }
                        if (hitFrag && clickNode->hasEventItemClick && (!pseudoRef.empty() || srcNodeId > 0)) {
                            JSValue extra = JS_NewObject(mCtx);
                            if (!pseudoRef.empty()) {
                                JS_SetPropertyStr(mCtx, extra, "pseudoRef", JS_NewString(mCtx, pseudoRef.c_str()));
                            }
                            if (srcNodeId > 0) {
                                JS_SetPropertyStr(mCtx, extra, "sourceNodeId", JS_NewInt32(mCtx, srcNodeId));
                            }
                            JSValue det = JS_NewObject(mCtx);
                            if (!pseudoRef.empty()) {
                                JS_SetPropertyStr(mCtx, det, "pseudoRef", JS_NewString(mCtx, pseudoRef.c_str()));
                            }
                            JS_SetPropertyStr(mCtx, extra, "detail", det);
                            emitDomEvent(clickTarget, "itemclick", ux, uy, true, extra);
                        }
                        if (hitFrag && srcNodeId > 0 && srcNodeId != clickTarget) {
                            if (DomNode *sn = getNode(srcNodeId); sn && sn->hasEventClick) {
                                emitDomEvent(srcNodeId, "click", ux, uy, true);
                            } else if (DomNode *cn = getNode(clickTarget); cn && cn->hasEventClick) {
                                emitDomEvent(clickTarget, "click", ux, uy, true);
                            }
                        } else if (DomNode *cn = getNode(clickTarget); cn && cn->hasEventClick) {
                            emitDomEvent(clickTarget, "click", ux, uy, true);
                        }
                    } else {
                        emitDomEvent(clickTarget, "click", ux, uy, true);
                    }
                }
            }
        }
        if (mDragging || !mClickValid) {
            clearActivePressImmediate();
        } else {
            releaseActivePress(nowMs);
        }
        resetGestureState();
    } else if (phase == TouchPhase::Cancel) {
        clearActivePressImmediate();
        if (!mPointerDown) return;
        mPointerDown = false;
        if (mSeekbarNodeId > 0) {
            if (mSeekbarDragging) {
                if (DomNode *sb = getNode(mSeekbarNodeId)) {
                    double val = updateSeekbarFromTouch(sb, mLastX, mLastY, vw, vh);
                    markWindowDirty();
                    if (sb->hasEventInput) {
                        mLastSeekbarVal = val;
                        emitDomEvent(sb->id, "change", mLastX, mLastY, false, makeValueExtra(mCtx, val));
                    } else if (sb->hasEventChanging && std::fabs(val - mLastSeekbarVal) > 1e-4) {
                        mLastSeekbarVal = val;
                        emitDomEvent(sb->id, "changing", mLastX, mLastY, false, makeValueExtra(mCtx, val));
                    }
                }
            }
            resetGestureState();
            return;
        }
        if (mDragging && mScrollNodeId > 0) {
            if (DomNode *sc = getNode(mScrollNodeId); sc && sc->isSliderCarousel()) {
                bool horiz = sc->isHorizontalScroller();
                float pageSize = horiz ? sc->layout.w : sc->layout.h;
                float contentSize = horiz ? sc->layout.contentW : sc->layout.contentH;
                if (pageSize > 1.0f) {
                    int pageCount = std::max(1, static_cast<int>(std::round(contentSize / pageSize)));
                    int targetIdx = std::clamp(static_cast<int>(std::round((horiz ? sc->scrollX : sc->scrollY) / pageSize)),
                                               0, pageCount - 1);
                    float maxPos = std::max(0.0f, contentSize - pageSize);
                    float targetPos = std::clamp(targetIdx * pageSize, 0.0f, maxPos);
                    if (horiz) { sc->scrollX = targetPos; sc->scrollY = 0.0f; }
                    else { sc->scrollY = targetPos; sc->scrollX = 0.0f; }
                    markWindowDirty();
                }
            }
            if (mScrollStartedEmitted) {
                if (DomNode *sc = getNode(mScrollNodeId); sc && sc->hasEventScrollEnd) {
                    emitDomEvent(sc->id, "scrollend", lx, ly, false);
                }
            }
        }
        mTouchSlots[0] = TouchSlotState{};
        if (mDownNodeId > 0 && mDownHasTouchListener && !mTouchCancelledToChild) {
            emitTouchSlotEvent(0, mDownNodeId, "touchcancel", lx, ly, true);
        }
        resetGestureState();
    }
}

bool DomBridge::dispatchNavigateBack() {
    if (!mCtx) return false;
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_handle_back");
    bool handled = false;
    if (JS_IsFunction(mCtx, fn)) {
        JSValue ret = JS_Call(mCtx, fn, global, 0, nullptr);
        handled = JS_ToBool(mCtx, ret) > 0;
        JS_FreeValue(mCtx, ret);
        drainPendingMicrotasks(mCtx);
    }
    JS_FreeValue(mCtx, fn);
    JS_FreeValue(mCtx, global);
    return handled;
}

void DomBridge::dispatchHardwareKey(const std::string &keyName, int action) {
    if (!mCtx) return;
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue falcon = JS_GetPropertyStr(mCtx, global, "$falcon");
    if (JS_IsObject(falcon)) {
        JSValue trig = JS_GetPropertyStr(mCtx, falcon, "trigger");
        if (JS_IsFunction(mCtx, trig)) {
            JSValue payload = JS_NewObject(mCtx);
            JS_SetPropertyStr(mCtx, payload, "key", JS_NewString(mCtx, keyName.c_str()));
            JS_SetPropertyStr(mCtx, payload, "action", JS_NewInt32(mCtx, action));
            JSValue args[2] = { JS_NewString(mCtx, "buttonEvent"), payload };
            JSValue r = JS_Call(mCtx, trig, falcon, 2, args);
            JS_FreeValue(mCtx, r);
            JS_FreeValue(mCtx, args[0]);
            JS_FreeValue(mCtx, args[1]);
            drainPendingMicrotasks(mCtx);
        }
        JS_FreeValue(mCtx, trig);
    }
    JS_FreeValue(mCtx, falcon);
    JS_FreeValue(mCtx, global);
}

void DomBridge::dispatchLifecycleAppShow(bool visible) {
    if (!mCtx) return;
    JSValue global = JS_GetGlobalObject(mCtx);
    JSValue fn = JS_GetPropertyStr(mCtx, global, "__of_notify_visibility");
    if (JS_IsFunction(mCtx, fn)) {
        JSValue arg = JS_NewBool(mCtx, visible);
        JSValue r = JS_Call(mCtx, fn, global, 1, &arg);
        JS_FreeValue(mCtx, r);
        JS_FreeValue(mCtx, arg);
        drainPendingMicrotasks(mCtx);
    }
    JS_FreeValue(mCtx, fn);
    JS_FreeValue(mCtx, global);
}

bool isVerboseJsLogEnabled() {
    return jsLogRing().verbose.load(std::memory_order_acquire);
}

void setVerboseJsLogEnabled(bool enabled) {
    (void)jsLogRing();
    jsLogRing().verbose.store(enabled, std::memory_order_release);
}

std::string exportJsLogRingJson(size_t tail, bool clear) {
    auto &ring = jsLogRing();
    std::lock_guard<std::mutex> lk(ring.mtx);
    std::string out = "{\"verbose\":";
    out += ring.verbose.load(std::memory_order_acquire) ? "true" : "false";
    out += ",\"buffered\":" + std::to_string(ring.entries.size());
    out += ",\"bytes\":" + std::to_string(ring.totalBytes);
    out += ",\"dropped\":" + std::to_string(ring.dropped);
    out += ",\"entries\":[";
    const size_t n = ring.entries.size();
    const size_t start = (tail > 0 && tail < n) ? (n - tail) : 0;
    for (size_t i = start; i < n; ++i) {
        if (i > start) out += ",";
        const auto &e = ring.entries[i];
        char lbuf[2] = {e.lvl, '\0'};
        out += "{\"tsMs\":" + std::to_string(e.tsMs) +
               ",\"lvl\":\"" + std::string(lbuf) + "\"" +
               ",\"appId\":\"" + jsonEscapeLogStr(e.appId) + "\"" +
               ",\"msg\":\"" + jsonEscapeLogStr(e.msg) + "\"}";
    }
    out += "]}";
    if (clear) {
        ring.entries.clear();
        ring.totalBytes = 0;
        ring.dropped = 0;
    }
    return out;
}

void recordJsErrorDiagnostic(const std::string &appId,
                             const std::string &source,
                             const std::string &message) {
    const int64_t nowMs = bridgeMonotonicMs();
    std::string clippedMsg = clipDiagStr(message, 768);
    std::string clippedSrc = clipDiagStr(source, 96);

    auto &st = jsErrorDiagState();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (!st.entries.empty()) {
        auto &back = st.entries.back();
        if (back.appId == appId && back.source == clippedSrc && back.message == clippedMsg) {
            back.tsMs = nowMs;
            ++back.count;
            return;
        }
    }
    JsErrorDiagEntry e;
    e.tsMs = nowMs;
    e.seq = st.nextSeq++;
    e.count = 1;
    e.appId = appId;
    e.source = std::move(clippedSrc);
    e.message = std::move(clippedMsg);
    if (st.entries.size() >= 64) {
        st.entries.pop_front();
    }
    st.entries.push_back(std::move(e));
}

void recordPendingJsException(JSContext *ctx, const char *source) {
    if (!ctx) return;
    JSValue ex = JS_GetException(ctx);
    if (JS_IsUndefined(ex) || JS_IsNull(ex)) {
        JS_FreeValue(ctx, ex);
        return;
    }
    DomBridge *bridge = DomBridge::fromContext(ctx);
    std::string appId = bridge ? bridge->appId() : std::string();
    std::string msg = formatJsValueAndStack(ctx, ex);
    JS_FreeValue(ctx, ex);
    std::string src = (source && source[0]) ? source : "exception";
    recordJsErrorDiagnostic(appId, src, msg);
    appendJsLogRing('E', appId, ("[" + src + "] " + msg).c_str());
}

void drainPendingMicrotasksAndRejections(JSRuntime *rt, JSContext *hintCtx) {
    if (!rt) return;
    JSContext *ctx1 = hintCtx;
    for (int i = 0; i < 4096; ++i) {
        int err = JS_ExecutePendingJob(rt, &ctx1);
        if (err == 0) break;
        if (err < 0) {
            JSContext *errCtx = ctx1 ? ctx1 : hintCtx;
            if (errCtx) recordPendingJsException(errCtx, "microtask");
        }
    }

    const uintptr_t rtPtr = reinterpret_cast<uintptr_t>(rt);
    std::vector<PendingUnhandledRejection> flushed;
    {
        auto &st = jsErrorDiagState();
        std::lock_guard<std::mutex> lk(st.mtx);
        for (auto it = st.pending.begin(); it != st.pending.end();) {
            if (it->rtPtr == rtPtr) {
                flushed.push_back(std::move(*it));
                it = st.pending.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto &rej : flushed) {
        recordJsErrorDiagnostic(rej.appId, "unhandled_rejection", rej.summary);
        appendJsLogRing('E', rej.appId, ("[unhandled_rejection] " + rej.summary).c_str());
    }
}

std::string exportJsErrorDiagJson(size_t tail, bool clear) {
    auto &st = jsErrorDiagState();
    std::lock_guard<std::mutex> lk(st.mtx);
    std::string out = "{\"count\":" + std::to_string(st.entries.size()) + ",\"entries\":[";
    const size_t n = st.entries.size();
    const size_t start = (tail > 0 && tail < n) ? (n - tail) : 0;
    for (size_t i = start; i < n; ++i) {
        if (i > start) out += ",";
        const auto &e = st.entries[i];
        out += "{\"seq\":" + std::to_string(e.seq) +
               ",\"tsMs\":" + std::to_string(e.tsMs) +
               ",\"count\":" + std::to_string(e.count) +
               ",\"appId\":\"" + jsonEscapeLogStr(e.appId) + "\"" +
               ",\"source\":\"" + jsonEscapeLogStr(e.source) + "\"" +
               ",\"message\":\"" + jsonEscapeLogStr(e.message) + "\"}";
    }
    out += "]}";
    if (clear) {
        st.entries.clear();
        st.pending.clear();
    }
    return out;
}

// ---------------------------------------------------------------------------
// FFmpeg + HostAudioMixer backed <video> element implementation
// ---------------------------------------------------------------------------
struct PendingVideoEvent {
    std::string type;
    int state = 0;
    int duration = 0;
    int position = 0;
    int bufferPercent = 100;
    int width = 0;
    int height = 0;
    int code = 0;
    std::string msg;
};

struct VideoPlayerState : public std::enable_shared_from_this<VideoPlayerState> {
    std::mutex mtx;
    std::condition_variable pauseCv;
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> pausedAtomic{false};
    std::atomic<uint64_t> runGen{0};
    std::thread worker;

    pid_t videoPid = -1;
    pid_t audioPid = -1;

    bool playing = false;
    bool paused = false;
    bool loop = false;
    bool muted = false;
    double volume = 1.0;
    double rate = 1.0;
    double curPosSec = 0.0;
    double durationSec = 0.0;
    int outW = 480;
    int outH = 266;
    int srcW = 0;
    int srcH = 0;
    std::string activeSrc;
    std::string lastStartedSrc;
    std::string appId;
    std::string titleHint;
    std::vector<std::pair<std::string, std::string>> headers;

    std::shared_ptr<HostAudioMixer::InternalStream> mixerStream;
    std::shared_ptr<MpvWorkerSession> mpvSession;

    std::vector<uint8_t> frontBgra;
    int frontW = 0;
    int frontH = 0;
    uint64_t pendingFrameSeq = 0;
    uint64_t appliedFrameSeq = 0;

    std::vector<PendingVideoEvent> events;
    bool uiSyncScheduled = false;

    JQuick::sp<JQuick::Looper> looper;
    JSContext *ctx = nullptr;
    uint64_t ctxGen = 0;
    int nodeId = 0;
};

namespace {

std::string resolveVideoMediaBinary(const char *name) {
    if (!name || !*name) return {};
    static const char *kDirs[] = {
        "/userdisk/openfalcon/bin",
        "/usr/local/bin",
        "/usr/bin",
        "/bin",
    };
    for (const char *dir : kDirs) {
        std::string cand = std::string(dir) + "/" + name;
        if (::access(cand.c_str(), X_OK) == 0) {
            return cand;
        }
    }
    if (const char *pathEnv = std::getenv("PATH")) {
        std::string ps(pathEnv);
        size_t pos = 0;
        while (pos <= ps.size()) {
            size_t colon = ps.find(':', pos);
            std::string dir = (colon == std::string::npos) ? ps.substr(pos) : ps.substr(pos, colon - pos);
            if (!dir.empty()) {
                std::string cand = dir + "/" + name;
                if (::access(cand.c_str(), X_OK) == 0) {
                    return cand;
                }
            }
            if (colon == std::string::npos) break;
            pos = colon + 1;
        }
    }
    return {};
}

std::string extractVideoTitleHint(const std::string &src) {
    if (src.empty()) return {};
    size_t q = src.find('?');
    std::string clean = (q == std::string::npos) ? src : src.substr(0, q);
    size_t sl = clean.rfind('/');
    return (sl == std::string::npos) ? clean : clean.substr(sl + 1);
}

bool spawnMediaChild(const std::vector<std::string> &args,
                     int captureFd,
                     pid_t &outPid,
                     int &outReadFd) {
    outPid = -1;
    outReadFd = -1;
    if (args.empty()) return false;

    int fds[2] = {-1, -1};
    if (captureFd > 0) {
#ifdef __linux__
        if (::pipe2(fds, O_CLOEXEC) != 0) return false;
#else
        if (::pipe(fds) != 0) return false;
#endif
    }

    pid_t pid = ::fork();
    if (pid < 0) {
        if (captureFd > 0) {
            ::close(fds[0]);
            ::close(fds[1]);
        }
        return false;
    }

    if (pid == 0) {
        (void)::setpgid(0, 0);
        (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (const char *ldp = ::getenv("LD_LIBRARY_PATH")) {
            if (std::strstr(ldp, "compat32") != nullptr) {
                ::unsetenv("LD_LIBRARY_PATH");
            }
        }
        int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            if (captureFd != STDOUT_FILENO) ::dup2(devNull, STDOUT_FILENO);
            ::dup2(devNull, STDERR_FILENO);
            if (devNull > 2) ::close(devNull);
        }
        if (captureFd > 0) {
            if (fds[1] != captureFd) {
                ::dup2(fds[1], captureFd);
                ::close(fds[1]);
            }
            int fl = ::fcntl(captureFd, F_GETFD);
            if (fl >= 0) {
                (void)::fcntl(captureFd, F_SETFD, fl & ~FD_CLOEXEC);
            }
            if (fds[0] != captureFd) {
                ::close(fds[0]);
            }
        }
        for (int fd = 3; fd < 256; ++fd) {
            if (fd != captureFd) ::close(fd);
        }
        std::vector<char *> cArgs;
        cArgs.reserve(args.size() + 1);
        for (const auto &a : args) {
            cArgs.push_back(const_cast<char *>(a.c_str()));
        }
        cArgs.push_back(nullptr);
        ::execv(cArgs[0], cArgs.data());
        _exit(127);
    }

    if (captureFd > 0) {
        ::close(fds[1]);
        outReadFd = fds[0];
    }
    outPid = pid;
    return true;
}

void killAndReapPid(pid_t pid) {
    if (pid <= 0) return;
    ::kill(-pid, SIGTERM);
    ::kill(pid, SIGTERM);
    for (int i = 0; i < 4; ++i) {
        int st = 0;
        pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        ::usleep(15000);
    }
    ::kill(-pid, SIGKILL);
    ::kill(pid, SIGKILL);
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

class VideoUiSyncTask : public JQuick::Task {
public:
    explicit VideoUiSyncTask(std::shared_ptr<VideoPlayerState> st) : mState(std::move(st)) {}

    void run() override {
        if (!mState) return;
        JSContext *ctx = nullptr;
        uint64_t ctxGen = 0;
        int nodeId = 0;
        std::vector<PendingVideoEvent> evs;
        std::vector<uint8_t> frameCopy;
        int fw = 0, fh = 0;
        bool hasFrame = false;

        {
            std::lock_guard<std::mutex> lk(mState->mtx);
            mState->uiSyncScheduled = false;
            ctx = mState->ctx;
            ctxGen = mState->ctxGen;
            nodeId = mState->nodeId;
            evs.swap(mState->events);
            if (mState->pendingFrameSeq != mState->appliedFrameSeq &&
                !mState->frontBgra.empty() && mState->frontW > 0 && mState->frontH > 0) {
                frameCopy.swap(mState->frontBgra);
                fw = mState->frontW;
                fh = mState->frontH;
                mState->appliedFrameSeq = mState->pendingFrameSeq;
                hasFrame = true;
            }
        }

        DomBridge *bridge = DomBridge::fromContext(ctx);
        if (!bridge || bridge->contextGeneration() != ctxGen) return;
        DomNode *n = bridge->getNode(nodeId);
        if (!n) return;

        if (hasFrame && fw > 0 && fh > 0) {
            if (!n->canvasSurface ||
                cairo_image_surface_get_width(n->canvasSurface) != fw ||
                cairo_image_surface_get_height(n->canvasSurface) != fh) {
                if (n->canvasSurface) cairo_surface_destroy(n->canvasSurface);
                n->canvasSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, fw, fh);
            }
            if (n->canvasSurface) {
                cairo_surface_flush(n->canvasSurface);
                uint8_t *dst = cairo_image_surface_get_data(n->canvasSurface);
                const int dstStride = cairo_image_surface_get_stride(n->canvasSurface);
                const size_t rowBytes = static_cast<size_t>(fw) * 4ULL;
                if (dst && frameCopy.size() >= rowBytes * static_cast<size_t>(fh)) {
                    for (int row = 0; row < fh; ++row) {
                        std::memcpy(dst + static_cast<size_t>(row) * static_cast<size_t>(dstStride),
                                    frameCopy.data() + static_cast<size_t>(row) * rowBytes,
                                    rowBytes);
                    }
                    cairo_surface_mark_dirty(n->canvasSurface);
                    ++n->canvasGen;
                    bridge->markWindowDirty();
                }
            }
        }

        for (const auto &ev : evs) {
            if (DomBridge::fromContext(ctx) != bridge || bridge->contextGeneration() != ctxGen) {
                break;
            }
            if (!bridge->getNode(nodeId)) break;
            JSValue extra = JS_NewObject(ctx);
            if (ev.type == "state") {
                JS_SetPropertyStr(ctx, extra, "state", JS_NewInt32(ctx, ev.state));
            } else if (ev.type == "info" || ev.type == "loadedmetadata") {
                JS_SetPropertyStr(ctx, extra, "duration", JS_NewInt32(ctx, ev.duration));
                JS_SetPropertyStr(ctx, extra, "width", JS_NewInt32(ctx, ev.width));
                JS_SetPropertyStr(ctx, extra, "height", JS_NewInt32(ctx, ev.height));
            } else if (ev.type == "position" || ev.type == "timeupdate") {
                JS_SetPropertyStr(ctx, extra, "position", JS_NewInt32(ctx, ev.position));
            } else if (ev.type == "bufferPercent") {
                JS_SetPropertyStr(ctx, extra, "bufferPercent", JS_NewInt32(ctx, ev.bufferPercent));
            } else if (ev.type == "error") {
                JS_SetPropertyStr(ctx, extra, "code", JS_NewInt32(ctx, ev.code));
                JS_SetPropertyStr(ctx, extra, "msg", JS_NewString(ctx, ev.msg.c_str()));
            }
            bridge->emitDomEvent(nodeId, ev.type.c_str(), 0.0f, 0.0f, false, extra);
        }
        if (!evs.empty()) {
            drainPendingMicrotasks(ctx);
        }
    }

private:
    std::shared_ptr<VideoPlayerState> mState;
};

void enqueueVideoUiSyncLocked(const std::shared_ptr<VideoPlayerState> &st) {
    if (st->uiSyncScheduled || !st->looper.get()) return;
    st->uiSyncScheduled = true;
    st->looper->enqueueAt(new VideoUiSyncTask(st), jquick_get_current_time(), 0);
}

void pushVideoEvent(const std::shared_ptr<VideoPlayerState> &st, PendingVideoEvent ev) {
    std::lock_guard<std::mutex> lk(st->mtx);
    st->events.push_back(std::move(ev));
    enqueueVideoUiSyncLocked(st);
}

std::string buildAudioTempoFilter(double rate) {
    std::string af = "aresample=48000";
    double r = std::clamp(rate, 0.25, 4.0);
    if (std::fabs(r - 1.0) > 0.01) {
        while (r < 0.5) {
            af += ",atempo=0.5";
            r *= 2.0;
        }
        while (r > 2.0) {
            af += ",atempo=2.0";
            r *= 0.5;
        }
        if (std::fabs(r - 1.0) > 0.005) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), ",atempo=%.4f", r);
            af += buf;
        }
    }
    return af;
}

bool probeMediaStream(const std::shared_ptr<VideoPlayerState> &st,
                      uint64_t myGen,
                      const std::string &ffprobeBin,
                      const std::string &src,
                      double &outDurationSec,
                      int &outW,
                      int &outH,
                      bool &outHasAudio,
                      std::string &outVideoCodec) {
    outDurationSec = 0.0;
    outW = 0;
    outH = 0;
    outHasAudio = false;
    outVideoCodec.clear();
    if (ffprobeBin.empty()) return false;

    std::vector<std::string> args = {
        ffprobeBin, "-v", "error",
        "-rw_timeout", "8000000",
        "-show_entries", "format=duration",
        "-show_entries", "stream=codec_type,codec_name,width,height",
        "-of", "default=noprint_wrappers=1",
        src
    };
    pid_t pid = -1;
    int rfd = -1;
    if (!spawnMediaChild(args, STDOUT_FILENO, pid, rfd)) return false;

    std::string output;
    char buf[1024];
    for (;;) {
        if (st->stopRequested.load(std::memory_order_acquire) ||
            st->runGen.load(std::memory_order_acquire) != myGen) {
            break;
        }
        struct pollfd pfd{rfd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        ssize_t n = ::read(rfd, buf, sizeof(buf));
        if (n <= 0) break;
        output.append(buf, static_cast<size_t>(n));
        if (output.size() > 32768) break;
    }
    ::close(rfd);
    killAndReapPid(pid);

    if (output.empty()) return false;
    std::istringstream iss(output);
    std::string line;
    bool sawVideo = false;
    bool inVideoStream = false;
    std::string pendingCodec;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("codec_name=", 0) == 0) {
            pendingCodec = line.substr(11);
            if (inVideoStream && outVideoCodec.empty()) {
                outVideoCodec = pendingCodec;
            }
        } else if (line == "codec_type=audio") {
            inVideoStream = false;
            outHasAudio = true;
            pendingCodec.clear();
        } else if (line == "codec_type=video") {
            sawVideo = true;
            inVideoStream = true;
            if (outVideoCodec.empty() && !pendingCodec.empty()) {
                outVideoCodec = pendingCodec;
            }
        } else if (line.rfind("width=", 0) == 0 && outW <= 0) {
            outW = std::atoi(line.c_str() + 6);
        } else if (line.rfind("height=", 0) == 0 && outH <= 0) {
            outH = std::atoi(line.c_str() + 7);
        } else if (line.rfind("duration=", 0) == 0) {
            double d = std::strtod(line.c_str() + 9, nullptr);
            if (std::isfinite(d) && d > 0.0) outDurationSec = d;
        }
    }
    return sawVideo || outHasAudio || outDurationSec > 0.0;
}

std::string mapSafeSoftwareVideoDecoder(const std::string &codecName) {
    if (codecName == "h264" || codecName == "hevc" ||
        codecName == "vp8" || codecName == "vp9") {
        return codecName;
    }
    return {};
}

bool runMpvVideoWorker(const std::shared_ptr<VideoPlayerState> &st,
                       uint64_t myGen,
                       const std::string &src,
                       double startPosSec,
                       double rate,
                       int targetW,
                       int targetH) {
    auto aborted = [&]() -> bool {
        return st->stopRequested.load(std::memory_order_acquire) ||
               st->runGen.load(std::memory_order_acquire) != myGen;
    };

    bool initLoop = false;
    bool initMuted = false;
    double initVol = 1.0;
    std::vector<std::pair<std::string, std::string>> initHeaders;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        initLoop = st->loop;
        initMuted = st->muted;
        initVol = st->volume;
        initHeaders = st->headers;
    }

    auto mpv = std::make_shared<MpvWorkerSession>();
    if (!mpv->start(st->appId, targetW, targetH, initHeaders)) {
        return false;
    }
    if (aborted()) {
        mpv->stop();
        return true;
    }
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->mpvSession = mpv;
    }

    const double effRate = std::clamp(rate, 0.25, 4.0);
    if (!mpv->load(src, startPosSec, initLoop, effRate, initVol, initMuted)) {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->mpvSession == mpv) st->mpvSession.reset();
        mpv->stop();
        return false;
    }

    int ctrlFd = mpv->ctrlFd();
    int fl = ::fcntl(ctrlFd, F_GETFL, 0);
    if (fl >= 0) {
        (void)::fcntl(ctrlFd, F_SETFL, fl | O_NONBLOCK);
    }

    uint64_t lastFrameSeq = 0;
    uint64_t frameCountTotal = 0;
    int lastReportedPos = static_cast<int>(startPosSec);
    double prevPosSec = startPosSec;
    double curDurSec = 0.0;
    int64_t durMs = -1;
    bool eofClean = false;
    bool workerDone = false;
    std::string errMsg;
    std::string lineAcc;
    std::vector<uint8_t> frameBuf;
    char rbuf[2048];

    auto processLine = [&](const std::string &line) {
        if (line.empty()) return;
        if (line.rfind("META ", 0) == 0) {
            double d = 0.0;
            int w = 0, h = 0;
            if (std::sscanf(line.c_str() + 5, "%lf %d %d", &d, &w, &h) >= 1) {
                if (d > 0.0) {
                    curDurSec = d;
                    durMs = static_cast<int64_t>(std::llround(d * 1000.0));
                }
                int durInt = (curDurSec > 0.0) ? static_cast<int>(std::llround(curDurSec)) : 0;
                {
                    std::lock_guard<std::mutex> lk(st->mtx);
                    if (durInt > 0) st->durationSec = curDurSec;
                    if (w > 0) st->srcW = w;
                    if (h > 0) st->srcH = h;
                }
                if (durInt > 0 || w > 0) {
                    for (const char *evN : {"info", "loadedmetadata"}) {
                        PendingVideoEvent infoEv;
                        infoEv.type = evN;
                        infoEv.duration = durInt;
                        infoEv.width = (w > 0) ? w : targetW;
                        infoEv.height = (h > 0) ? h : targetH;
                        pushVideoEvent(st, std::move(infoEv));
                    }
                    double curRateNow = effRate;
                    double curPosNow = startPosSec;
                    bool isPausedNow = false;
                    {
                        std::lock_guard<std::mutex> lk(st->mtx);
                        curRateNow = st->rate;
                        curPosNow = st->curPosSec;
                        isPausedNow = st->paused;
                    }
                    MediaSessionManager::instance().reportImplicitActivity(
                        st->appId, !isPausedNow, isPausedNow, st->titleHint,
                        static_cast<int64_t>(std::llround(curPosNow * 1000.0)), durMs, curRateNow);
                }
            }
            return;
        }
        if (line.rfind("FRAME ", 0) == 0) {
            int fw = 0, fh = 0;
            if (!mpv->copyLatestVideoFrame(lastFrameSeq, frameBuf, fw, fh) ||
                fw != targetW || fh != targetH) {
                return;
            }
            bool reportFirst = false;
            double posForSession = 0.0;
            double rateForSession = effRate;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->frontBgra.swap(frameBuf);
                st->frontW = fw;
                st->frontH = fh;
                ++st->pendingFrameSeq;
                posForSession = st->curPosSec;
                rateForSession = st->rate;
                if (frameCountTotal == 0) {
                    const int curSecInt = static_cast<int>(posForSession);
                    PendingVideoEvent bufEv;
                    bufEv.type = "bufferPercent";
                    bufEv.bufferPercent = 100;
                    st->events.push_back(std::move(bufEv));

                    PendingVideoEvent stEv;
                    stEv.type = "state";
                    stEv.state = 4; // PLAYING
                    st->events.push_back(std::move(stEv));

                    for (const char *evN : {"resumed", "play"}) {
                        PendingVideoEvent pEv;
                        pEv.type = evN;
                        st->events.push_back(std::move(pEv));
                    }
                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    reportFirst = true;
                }
                enqueueVideoUiSyncLocked(st);
            }
            ++frameCountTotal;
            if (reportFirst) {
                MediaSessionManager::instance().reportImplicitActivity(
                    st->appId, true, false, st->titleHint,
                    static_cast<int64_t>(std::llround(posForSession * 1000.0)), durMs, rateForSession);
            }
            return;
        }
        if (line.rfind("POS ", 0) == 0) {
            double posSec = std::strtod(line.c_str() + 4, nullptr);
            if (!std::isfinite(posSec) || posSec < 0.0) posSec = 0.0;
            const int curSecInt = static_cast<int>(posSec);
            const bool wrapped = (posSec + 0.5 < prevPosSec);
            prevPosSec = posSec;
            bool shouldReport = false;
            bool isPausedNow = false;
            double rateNow = effRate;
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->curPosSec = posSec;
                isPausedNow = st->paused;
                rateNow = st->rate;
                if (frameCountTotal > 0 && (wrapped || curSecInt != lastReportedPos)) {
                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    shouldReport = true;
                    enqueueVideoUiSyncLocked(st);
                }
            }
            if (shouldReport && !isPausedNow) {
                MediaSessionManager::instance().reportImplicitActivity(
                    st->appId, true, false, st->titleHint,
                    static_cast<int64_t>(std::llround(posSec * 1000.0)), durMs, rateNow);
            }
            return;
        }
        if (line == "EOF") {
            eofClean = true;
            workerDone = true;
            return;
        }
        if (line.rfind("ERR ", 0) == 0) {
            errMsg = line.substr(4);
            workerDone = true;
            return;
        }
    };

    while (!aborted() && !workerDone) {
        struct pollfd pfd{ctrlFd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & POLLIN) {
            for (;;) {
                ssize_t n = ::read(ctrlFd, rbuf, sizeof(rbuf));
                if (n > 0) {
                    lineAcc.append(rbuf, static_cast<size_t>(n));
                    size_t nlPos = 0;
                    while ((nlPos = lineAcc.find('\n')) != std::string::npos) {
                        std::string one = lineAcc.substr(0, nlPos);
                        if (!one.empty() && one.back() == '\r') one.pop_back();
                        lineAcc.erase(0, nlPos + 1);
                        processLine(one);
                        if (workerDone) break;
                    }
                    if (workerDone) break;
                } else if (n == 0) {
                    workerDone = true;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    break;
                }
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            workerDone = true;
        }
    }

    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->mpvSession == mpv) st->mpvSession.reset();
    }
    mpv->stop();

    if (frameCountTotal == 0 && !aborted() &&
        errMsg.rfind("dlopen libmpv failed", 0) == 0) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (!aborted()) {
            st->playing = false;
            st->paused = false;
            st->pausedAtomic.store(false, std::memory_order_release);
        }
    }
    if (aborted()) return true;

    MediaSessionManager::instance().reportImplicitActivity(st->appId, false, false);
    if (frameCountTotal > 0 && eofClean) {
        PendingVideoEvent stEv;
        stEv.type = "state";
        stEv.state = 1; // NULL / finished
        pushVideoEvent(st, std::move(stEv));
        for (const char *evN : {"complete", "ended"}) {
            PendingVideoEvent cmpEv;
            cmpEv.type = evN;
            pushVideoEvent(st, std::move(cmpEv));
        }
    } else if (frameCountTotal == 0) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -1;
        errEv.msg = !errMsg.empty() ? errMsg : "mpv produced no video frames";
        pushVideoEvent(st, std::move(errEv));
    }
    return true;
}

void runVideoWorker(std::shared_ptr<VideoPlayerState> st,
                    uint64_t myGen,
                    std::string src,
                    double startPosSec,
                    double rate,
                    int targetW,
                    int targetH) {
    auto aborted = [&]() -> bool {
        return st->stopRequested.load(std::memory_order_acquire) ||
               st->runGen.load(std::memory_order_acquire) != myGen;
    };

    if (isLowRamVideoConstrainedDevice()) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -2;
        errEv.msg = "video playback disabled on <256MB low-RAM device";
        pushVideoEvent(st, std::move(errEv));
        return;
    }

    if (isMpvWorkerAvailable() &&
        runMpvVideoWorker(st, myGen, src, startPosSec, rate, targetW, targetH)) {
        return;
    }
    if (aborted()) return;

    const std::string ffmpegBin = resolveVideoMediaBinary("ffmpeg");
    const std::string ffprobeBin = resolveVideoMediaBinary("ffprobe");
    if (ffmpegBin.empty()) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -1;
        errEv.msg = "ffmpeg not found for <video> decoding";
        pushVideoEvent(st, std::move(errEv));
        return;
    }

    double probedDur = 0.0;
    int probedW = 0, probedH = 0;
    bool hasAudio = false;
    std::string probedVideoCodec;
    (void)probeMediaStream(st, myGen, ffprobeBin, src, probedDur, probedW, probedH, hasAudio, probedVideoCodec);
    if (aborted()) return;
    const std::string swVideoDec = mapSafeSoftwareVideoDecoder(probedVideoCodec);

    int durInt = (probedDur > 0.0) ? static_cast<int>(std::llround(probedDur)) : 0;
    int64_t durMs = (probedDur > 0.0) ? static_cast<int64_t>(std::llround(probedDur * 1000.0)) : -1;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (durInt > 0) st->durationSec = probedDur;
        if (probedW > 0) st->srcW = probedW;
        if (probedH > 0) st->srcH = probedH;
    }
    if (durInt > 0 || probedW > 0) {
        for (const char *evN : {"info", "loadedmetadata"}) {
            PendingVideoEvent infoEv;
            infoEv.type = evN;
            infoEv.duration = durInt;
            infoEv.width = (probedW > 0) ? probedW : targetW;
            infoEv.height = (probedH > 0) ? probedH : targetH;
            pushVideoEvent(st, std::move(infoEv));
        }
        MediaSessionManager::instance().reportImplicitActivity(
            st->appId, true, false, st->titleHint,
            static_cast<int64_t>(std::llround(startPosSec * 1000.0)), durMs, rate);
    }

    constexpr double kFps = 24.0;
    const double effRate = std::clamp(rate, 0.5, 2.0);
    const std::string vfFilter =
        "fps=24,scale=" + std::to_string(targetW) + ":" + std::to_string(targetH) +
        ":force_original_aspect_ratio=decrease,pad=" +
        std::to_string(targetW) + ":" + std::to_string(targetH) +
        ":(ow-iw)/2:(oh-ih)/2:black";

    auto mixerStream = HostAudioMixer::instance().createInternalStream(st->appId);
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->mixerStream = mixerStream;
        if (mixerStream) {
            mixerStream->setGain(st->muted ? 0.0 : st->volume);
            mixerStream->setPaused(st->paused);
        }
    }

    double passStartSec = startPosSec;
    uint64_t frameCountTotal = 0;
    bool eofClean = false;

    for (;;) {
        if (aborted()) break;
        eofClean = false;

        std::vector<std::string> vArgs = {
            ffmpegBin, "-nostdin", "-hide_banner", "-loglevel", "error"
        };
        if (passStartSec > 0.1) {
            char ssBuf[32];
            std::snprintf(ssBuf, sizeof(ssBuf), "%.3f", passStartSec);
            vArgs.emplace_back("-ss");
            vArgs.emplace_back(ssBuf);
        }
        if (!swVideoDec.empty()) {
            vArgs.emplace_back("-threads");
            vArgs.emplace_back("2");
            vArgs.emplace_back("-c:v");
            vArgs.push_back(swVideoDec);
        }
        vArgs.emplace_back("-i");
        vArgs.push_back(src);
        vArgs.emplace_back("-an");
        vArgs.emplace_back("-vf");
        vArgs.push_back(vfFilter);
        vArgs.emplace_back("-f");
        vArgs.emplace_back("rawvideo");
        vArgs.emplace_back("-pix_fmt");
        vArgs.emplace_back("bgra");
        vArgs.emplace_back("pipe:3");

        pid_t vPid = -1;
        int vFd = -1;
        if (!spawnMediaChild(vArgs, 3, vPid, vFd)) {
            PendingVideoEvent errEv;
            errEv.type = "error";
            errEv.code = -1;
            errEv.msg = "ffmpeg spawn failed";
            pushVideoEvent(st, std::move(errEv));
            break;
        }

        pid_t aPid = -1;
        int aFd = -1;
        std::thread audioThread;
        if (hasAudio && mixerStream && !aborted()) {
            std::vector<std::string> aArgs = {
                ffmpegBin, "-nostdin", "-hide_banner", "-loglevel", "error"
            };
            if (passStartSec > 0.1) {
                char ssBuf[32];
                std::snprintf(ssBuf, sizeof(ssBuf), "%.3f", passStartSec);
                aArgs.emplace_back("-ss");
                aArgs.emplace_back(ssBuf);
            }
            if (!swVideoDec.empty()) {
                aArgs.emplace_back("-c:v");
                aArgs.push_back(swVideoDec);
            }
            aArgs.emplace_back("-i");
            aArgs.push_back(src);
            aArgs.emplace_back("-vn");
            aArgs.emplace_back("-af");
            aArgs.push_back(buildAudioTempoFilter(effRate));
            aArgs.emplace_back("-ac");
            aArgs.emplace_back("2");
            aArgs.emplace_back("-ar");
            aArgs.emplace_back("48000");
            aArgs.emplace_back("-f");
            aArgs.emplace_back("s16le");
            aArgs.emplace_back("-acodec");
            aArgs.emplace_back("pcm_s16le");
            aArgs.emplace_back("pipe:3");
            if (spawnMediaChild(aArgs, 3, aPid, aFd) && aFd >= 0) {
                audioThread = std::thread([st, mixerStream, aFd, myGen]() {
                    constexpr size_t kAudFrames = 1024;
                    constexpr size_t kAudBytes = kAudFrames * 2 * sizeof(int16_t);
                    std::vector<uint8_t> buf(kAudBytes);
                    for (;;) {
                        if (st->stopRequested.load(std::memory_order_acquire) ||
                            st->runGen.load(std::memory_order_acquire) != myGen) {
                            break;
                        }
                        if (st->pausedAtomic.load(std::memory_order_acquire)) {
                            std::unique_lock<std::mutex> lk(st->mtx);
                            st->pauseCv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                                return st->stopRequested.load(std::memory_order_acquire) ||
                                       st->runGen.load(std::memory_order_acquire) != myGen ||
                                       !st->pausedAtomic.load(std::memory_order_acquire);
                            });
                            continue;
                        }
                        size_t fill = 0;
                        while (fill < kAudBytes &&
                               !st->stopRequested.load(std::memory_order_acquire) &&
                               st->runGen.load(std::memory_order_acquire) == myGen) {
                            struct pollfd pfd{aFd, POLLIN, 0};
                            int pr = ::poll(&pfd, 1, 100);
                            if (pr < 0) {
                                if (errno == EINTR) continue;
                                break;
                            }
                            if (pr == 0) {
                                if (st->pausedAtomic.load(std::memory_order_acquire)) break;
                                continue;
                            }
                            ssize_t n = ::read(aFd, buf.data() + fill, kAudBytes - fill);
                            if (n > 0) fill += static_cast<size_t>(n);
                            else if (n == 0) break;
                            else if (errno != EINTR) break;
                        }
                        size_t usable = fill - (fill % (2 * sizeof(int16_t)));
                        if (usable == 0) {
                            if (st->pausedAtomic.load(std::memory_order_acquire)) continue;
                            break;
                        }
                        mixerStream->writePcm(reinterpret_cast<const int16_t *>(buf.data()),
                                              usable / (2 * sizeof(int16_t)));
                        if (fill < kAudBytes && !st->pausedAtomic.load(std::memory_order_acquire)) {
                            break;
                        }
                    }
                    ::close(aFd);
                });
            }
        }

        {
            std::lock_guard<std::mutex> lk(st->mtx);
            if (aborted()) {
                killAndReapPid(vPid);
                killAndReapPid(aPid);
                ::close(vFd);
                if (audioThread.joinable()) audioThread.join();
                break;
            }
            st->videoPid = vPid;
            st->audioPid = aPid;
        }

        const size_t frameBytes = static_cast<size_t>(targetW) * static_cast<size_t>(targetH) * 4ULL;
        std::vector<uint8_t> frameBuf(frameBytes);
        uint64_t frameCountPass = 0;
        int64_t firstFrameMs = 0;
        int64_t pausedAccumMs = 0;
        int lastReportedPos = static_cast<int>(passStartSec);

        while (!aborted()) {
            if (st->pausedAtomic.load(std::memory_order_acquire)) {
                int64_t pStart = bridgeMonotonicMs();
                {
                    std::unique_lock<std::mutex> lk(st->mtx);
                    st->pauseCv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                        return aborted() || !st->pausedAtomic.load(std::memory_order_acquire);
                    });
                }
                pausedAccumMs += std::max<int64_t>(0, bridgeMonotonicMs() - pStart);
                continue;
            }

            size_t got = 0;
            while (got < frameBytes && !aborted()) {
                if (st->pausedAtomic.load(std::memory_order_acquire)) break;
                struct pollfd pfd{vFd, POLLIN, 0};
                int pr = ::poll(&pfd, 1, 100);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pr == 0) continue;
                ssize_t n = ::read(vFd, frameBuf.data() + got, frameBytes - got);
                if (n < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (n == 0) {
                    eofClean = (got == 0);
                    break;
                }
                got += static_cast<size_t>(n);
            }
            if (st->pausedAtomic.load(std::memory_order_acquire) && got < frameBytes) {
                // Drain partial frame after resume or break on abort
                while (got < frameBytes && !aborted()) {
                    if (st->pausedAtomic.load(std::memory_order_acquire)) {
                        int64_t pStart = bridgeMonotonicMs();
                        std::unique_lock<std::mutex> lk(st->mtx);
                        st->pauseCv.wait_for(lk, std::chrono::milliseconds(150), [&]() {
                            return aborted() || !st->pausedAtomic.load(std::memory_order_acquire);
                        });
                        pausedAccumMs += std::max<int64_t>(0, bridgeMonotonicMs() - pStart);
                        continue;
                    }
                    struct pollfd pfd{vFd, POLLIN, 0};
                    int pr = ::poll(&pfd, 1, 100);
                    if (pr <= 0) continue;
                    ssize_t n = ::read(vFd, frameBuf.data() + got, frameBytes - got);
                    if (n <= 0) break;
                    got += static_cast<size_t>(n);
                }
            }
            if (aborted() || got < frameBytes) {
                if (got == 0 && !aborted()) eofClean = true;
                break;
            }

            for (size_t px = 3; px < frameBytes; px += 4) {
                frameBuf[px] = 0xFF;
            }

            const int64_t nowMs = bridgeMonotonicMs();
            if (frameCountPass == 0) {
                firstFrameMs = nowMs - pausedAccumMs;
            } else {
                const int64_t targetMs = firstFrameMs + pausedAccumMs +
                    static_cast<int64_t>((static_cast<double>(frameCountPass) * 1000.0) / (kFps * effRate));
                const int64_t waitMs = targetMs - nowMs;
                if (waitMs > 2 && waitMs < 500) {
                    ::usleep(static_cast<useconds_t>(waitMs * 1000));
                    if (aborted()) break;
                }
            }

            const double curSec = passStartSec + (static_cast<double>(frameCountPass) / kFps);
            const int curSecInt = static_cast<int>(curSec);
            bool shouldReportSession = false;

            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->frontBgra.swap(frameBuf);
                frameBuf.resize(frameBytes);
                st->frontW = targetW;
                st->frontH = targetH;
                ++st->pendingFrameSeq;
                st->curPosSec = curSec;

                if (frameCountTotal == 0) {
                    PendingVideoEvent bufEv;
                    bufEv.type = "bufferPercent";
                    bufEv.bufferPercent = 100;
                    st->events.push_back(std::move(bufEv));

                    PendingVideoEvent stEv;
                    stEv.type = "state";
                    stEv.state = 4; // PLAYING
                    st->events.push_back(std::move(stEv));

                    for (const char *evN : {"resumed", "play"}) {
                        PendingVideoEvent pEv;
                        pEv.type = evN;
                        st->events.push_back(std::move(pEv));
                    }

                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    shouldReportSession = true;
                } else if (curSecInt != lastReportedPos) {
                    for (const char *evN : {"position", "timeupdate"}) {
                        PendingVideoEvent posEv;
                        posEv.type = evN;
                        posEv.position = curSecInt;
                        st->events.push_back(std::move(posEv));
                    }
                    lastReportedPos = curSecInt;
                    shouldReportSession = true;
                }
                enqueueVideoUiSyncLocked(st);
            }
            if (shouldReportSession) {
                MediaSessionManager::instance().reportImplicitActivity(
                    st->appId, true, false, st->titleHint,
                    static_cast<int64_t>(std::llround(curSec * 1000.0)), durMs, effRate);
            }
            ++frameCountPass;
            ++frameCountTotal;
        }

        ::close(vFd);
        pid_t remV = -1, remA = -1;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            remV = st->videoPid;
            remA = st->audioPid;
            st->videoPid = -1;
            st->audioPid = -1;
        }
        killAndReapPid(remV);
        killAndReapPid(remA);
        if (audioThread.joinable()) audioThread.join();

        bool shouldLoop = false;
        {
            std::lock_guard<std::mutex> lk(st->mtx);
            shouldLoop = st->loop;
        }
        if (aborted() || !eofClean || !shouldLoop || frameCountTotal == 0) {
            break;
        }
        passStartSec = 0.0;
        lastReportedPos = -1;
    }

    if (mixerStream) {
        mixerStream->close();
    }
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        st->mixerStream.reset();
        if (!aborted()) {
            st->playing = false;
            st->paused = false;
            st->pausedAtomic.store(false, std::memory_order_release);
        }
    }

    if (aborted()) return;

    MediaSessionManager::instance().reportImplicitActivity(st->appId, false, false);
    if (frameCountTotal > 0 && eofClean) {
        PendingVideoEvent stEv;
        stEv.type = "state";
        stEv.state = 1; // NULL / finished
        pushVideoEvent(st, std::move(stEv));

        for (const char *evN : {"complete", "ended"}) {
            PendingVideoEvent cmpEv;
            cmpEv.type = evN;
            pushVideoEvent(st, std::move(cmpEv));
        }
    } else if (frameCountTotal == 0) {
        PendingVideoEvent errEv;
        errEv.type = "error";
        errEv.code = -1;
        errEv.msg = "ffmpeg produced no video frames";
        pushVideoEvent(st, std::move(errEv));
    }
}

void haltVideoWorker(const std::shared_ptr<VideoPlayerState> &st) {
    if (!st) return;
    st->stopRequested.store(true, std::memory_order_release);
    st->pausedAtomic.store(false, std::memory_order_release);
    st->runGen.fetch_add(1, std::memory_order_acq_rel);

    pid_t vPid = -1, aPid = -1;
    std::shared_ptr<HostAudioMixer::InternalStream> mStream;
    std::shared_ptr<MpvWorkerSession> mpvSess;
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        vPid = st->videoPid;
        aPid = st->audioPid;
        st->videoPid = -1;
        st->audioPid = -1;
        mStream = st->mixerStream;
        mpvSess = std::move(st->mpvSession);
        if (st->worker.joinable()) {
            toJoin = std::move(st->worker);
        }
    }
    st->pauseCv.notify_all();
    if (mpvSess) mpvSess->stop();
    if (mStream) mStream->close();
    killAndReapPid(vPid);
    killAndReapPid(aPid);
    if (toJoin.joinable() && toJoin.get_id() != std::this_thread::get_id()) {
        toJoin.join();
    }
}

std::string resolveVideoSourceUrl(const DomBridge *bridge, const std::string &rawInput) {
    if (rawInput.empty()) return {};
    std::string rawSrc = (rawInput.rfind("bundle://", 0) == 0)
                             ? (std::string("app://") + rawInput.substr(9))
                             : rawInput;
    if (rawSrc.rfind("http://", 0) == 0 || rawSrc.rfind("https://", 0) == 0 ||
        rawSrc.rfind("rtsp://", 0) == 0 || rawSrc.rfind("rtmp://", 0) == 0) {
        return rawSrc;
    }
    if (rawSrc.rfind("file://", 0) == 0) {
        return rawSrc.substr(7);
    }
    if (bridge) {
        bool isVirt = false;
        std::string virt = resolveVirtualUriPath(
            rawSrc, bridge->workspaceDir(), bridge->dataDir(), bridge->appId(), &isVirt, nullptr);
        if (isVirt && !virt.empty()) {
            return virt;
        }
    }
    if (rawSrc[0] == '/') return rawSrc;
    if (rawSrc.rfind("falcon://", 0) == 0) {
        std::string rel = rawSrc.substr(9);
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        if (bridge && !bridge->workspaceDir().empty()) {
            return bridge->workspaceDir() + "/" + rel;
        }
        return rel;
    }
    if (bridge && !bridge->workspaceDir().empty()) {
        return bridge->workspaceDir() + "/" + rawSrc;
    }
    return rawSrc;
}

} // namespace

void DomBridge::stopVideoPlayer(int nodeId) {
    auto it = mVideoPlayers.find(nodeId);
    if (it == mVideoPlayers.end()) return;
    std::shared_ptr<VideoPlayerState> st = std::move(it->second);
    mVideoPlayers.erase(it);
    haltVideoWorker(st);
    MediaSessionManager::instance().reportImplicitActivity(mAppId, false, false);
}

bool DomBridge::hasActiveVideoPlayer() const {
    for (const auto &kv : mVideoPlayers) {
        if (!kv.second) continue;
        std::lock_guard<std::mutex> lk(kv.second->mtx);
        if (kv.second->playing || kv.second->paused) return true;
    }
    return false;
}

bool DomBridge::isPlayingVideo() const {
    for (const auto &kv : mVideoPlayers) {
        if (!kv.second) continue;
        std::lock_guard<std::mutex> lk(kv.second->mtx);
        if (kv.second->playing && !kv.second->paused) return true;
    }
    return false;
}

bool DomBridge::isVideoNodePlaying(int nodeId) const {
    auto it = mVideoPlayers.find(nodeId);
    if (it == mVideoPlayers.end() || !it->second) return false;
    std::lock_guard<std::mutex> lk(it->second->mtx);
    return it->second->playing;
}

bool DomBridge::dispatchVideoMediaControl(MediaControlAction action, int64_t seekMs) {
    int targetId = -1;
    bool isPaused = false;
    for (const auto &kv : mVideoPlayers) {
        if (!kv.second) continue;
        std::lock_guard<std::mutex> lk(kv.second->mtx);
        if (kv.second->playing || kv.second->paused) {
            targetId = kv.first;
            isPaused = kv.second->paused;
            if (kv.second->playing && !kv.second->paused) break;
        }
    }
    if (targetId < 0) return false;
    switch (action) {
        case MediaControlAction::Play:
            return handleVideoCommand(targetId, "resume", 0.0);
        case MediaControlAction::Pause:
            return handleVideoCommand(targetId, "pause", 0.0);
        case MediaControlAction::Toggle:
            return handleVideoCommand(targetId, isPaused ? "resume" : "pause", 0.0);
        case MediaControlAction::Stop:
            return handleVideoCommand(targetId, "stop", 0.0);
        case MediaControlAction::Seek:
            return handleVideoCommand(targetId, "seekto", static_cast<double>(seekMs) / 1000.0);
        default:
            return false;
    }
}

bool DomBridge::handleVideoCommand(int nodeId, const std::string &cmd, double numArg) {
    DomNode *n = getNode(nodeId);
    if (!n || !mCtx) return false;

    auto &sp = mVideoPlayers[nodeId];
    if (!sp) {
        sp = std::make_shared<VideoPlayerState>();
    }

    auto readBoolAttr = [&](const char *k) -> bool {
        auto it = n->attrs.find(k);
        return it != n->attrs.end() && !it->second.empty() && it->second != "false" && it->second != "0";
    };

    auto startWorkerFrom = [&](const std::string &resolvedSrc, double startSec, double rateVal) {
        haltVideoWorker(sp);

        ensureLayout();
        const auto &prof = activeDeviceProfile();
        int vw = (n->layout.w > 16.0f) ? static_cast<int>(std::lround(n->layout.w))
                                        : ((mWindow && mWindow->logicalWidth() > 0) ? mWindow->logicalWidth()
                                                                                    : prof.screenWidth);
        int vh = (n->layout.h > 16.0f) ? static_cast<int>(std::lround(n->layout.h))
                                        : ((mWindow && mWindow->logicalHeight() > 0) ? mWindow->logicalHeight()
                                                                                     : prof.screenHeight);
        vw = std::clamp((vw + 1) & ~1, 16, 960);
        vh = std::clamp((vh + 1) & ~1, 16, 540);

        bool loopAttr = readBoolAttr("loop");
        bool mutedAttr = readBoolAttr("muted");
        std::vector<std::pair<std::string, std::string>> parsedHeaders;
        if (auto hit = n->attrs.find("headers"); hit != n->attrs.end() && !hit->second.empty()) {
            JSValue hObj = JS_ParseJSON(mCtx, hit->second.c_str(), hit->second.size(), "<video-headers>");
            if (!JS_IsException(hObj) && JS_IsObject(hObj)) {
                JSPropertyEnum *props = nullptr;
                uint32_t propLen = 0;
                if (JS_GetOwnPropertyNames(mCtx, &props, &propLen, hObj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0 && props) {
                    for (uint32_t pi = 0; pi < propLen; ++pi) {
                        const char *pk = JS_AtomToCString(mCtx, props[pi].atom);
                        if (pk) {
                            JSValue pv = JS_GetProperty(mCtx, hObj, props[pi].atom);
                            const char *pvs = JS_ToCString(mCtx, pv);
                            if (pvs && pvs[0]) {
                                parsedHeaders.emplace_back(pk, pvs);
                            }
                            if (pvs) JS_FreeCString(mCtx, pvs);
                            JS_FreeValue(mCtx, pv);
                            JS_FreeCString(mCtx, pk);
                        }
                        JS_FreeAtom(mCtx, props[pi].atom);
                    }
                    js_free(mCtx, props);
                }
            }
            JS_FreeValue(mCtx, hObj);
        }

        MediaSessionManager::instance().requestAudioFocus(mAppId, AudioFocusType::Gain);

        JQuick::sp<JQuick::Looper> lp = JQuick::getJSLooper(JS_GetRuntime(mCtx));
        uint64_t nextGen = sp->runGen.load(std::memory_order_acquire) + 1;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->stopRequested.store(false, std::memory_order_release);
            sp->pausedAtomic.store(false, std::memory_order_release);
            sp->runGen.store(nextGen, std::memory_order_release);
            sp->playing = true;
            sp->paused = false;
            sp->loop = sp->loop || loopAttr;
            sp->muted = sp->muted || mutedAttr;
            sp->rate = rateVal;
            sp->curPosSec = std::max(0.0, startSec);
            sp->outW = vw;
            sp->outH = vh;
            sp->activeSrc = resolvedSrc;
            sp->lastStartedSrc = resolvedSrc;
            sp->appId = mAppId;
            sp->titleHint = extractVideoTitleHint(resolvedSrc);
            sp->headers = std::move(parsedHeaders);
            sp->looper = lp;
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            PendingVideoEvent pendEv;
            pendEv.type = "state";
            pendEv.state = 0; // PENDING
            sp->events.push_back(std::move(pendEv));
            enqueueVideoUiSyncLocked(sp);
            sp->worker = std::thread(runVideoWorker, sp, nextGen, resolvedSrc,
                                     sp->curPosSec, rateVal, vw, vh);
        }
    };

    if (cmd == "setLoop") {
        std::shared_ptr<MpvWorkerSession> mpv;
        bool val = (numArg > 0.5);
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->loop = val;
            mpv = sp->mpvSession;
        }
        if (mpv) mpv->setLoop(val);
        return true;
    }

    if (cmd == "setMuted") {
        std::shared_ptr<MpvWorkerSession> mpv;
        bool val = (numArg > 0.5);
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->muted = val;
            if (sp->mixerStream) sp->mixerStream->setGain(sp->muted ? 0.0 : sp->volume);
            mpv = sp->mpvSession;
        }
        if (mpv) mpv->setMuted(val);
        return true;
    }

    if (cmd == "setVolume") {
        double vol = std::isfinite(numArg) ? std::clamp(numArg, 0.0, 1.0) : 1.0;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->volume = vol;
            if (sp->mixerStream) sp->mixerStream->setGain(sp->muted ? 0.0 : sp->volume);
            mpv = sp->mpvSession;
        }
        if (mpv) mpv->setVolume(vol);
        return true;
    }

    if (cmd == "play") {
        std::string rawSrc;
        if (auto it = n->attrs.find("src"); it != n->attrs.end()) rawSrc = it->second;
        std::string resolved = resolveVideoSourceUrl(this, rawSrc);
        if (resolved.empty()) {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            PendingVideoEvent errEv;
            errEv.type = "error";
            errEv.code = -1;
            errEv.msg = "empty video src";
            sp->events.push_back(std::move(errEv));
            enqueueVideoUiSyncLocked(sp);
            return false;
        }
        bool sameSrc = false;
        bool wasPausedSame = false;
        bool workerAlive = false;
        double rateVal = 1.0;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sameSrc = (!sp->lastStartedSrc.empty() && sp->lastStartedSrc == resolved);
            wasPausedSame = sameSrc && sp->paused && !sp->playing;
            workerAlive = sp->worker.joinable();
            rateVal = sp->rate;
            if (!sameSrc) {
                sp->durationSec = 0.0;
                PendingVideoEvent rstPos;
                rstPos.type = "position";
                rstPos.position = 0;
                sp->events.push_back(std::move(rstPos));
            }
        }
        if (wasPausedSame && workerAlive && numArg <= 0.0) {
            return handleVideoCommand(nodeId, "resume", 0.0);
        }
        double startPos = sameSrc ? std::max(0.0, numArg) : 0.0;
        startWorkerFrom(resolved, startPos, rateVal);
        return true;
    }

    if (cmd == "pause") {
        int64_t posMs = 0, durMs = -1;
        double rVal = 1.0;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            if (!sp->playing && sp->paused) return true;
            sp->paused = true;
            sp->playing = false;
            sp->pausedAtomic.store(true, std::memory_order_release);
            if (sp->mixerStream) sp->mixerStream->setPaused(true);
            mpv = sp->mpvSession;
            sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            posMs = static_cast<int64_t>(std::llround(sp->curPosSec * 1000.0));
            if (sp->durationSec > 0.0) durMs = static_cast<int64_t>(std::llround(sp->durationSec * 1000.0));
            rVal = sp->rate;
            PendingVideoEvent stEv;
            stEv.type = "state";
            stEv.state = 3; // PAUSE
            sp->events.push_back(std::move(stEv));
            PendingVideoEvent pEv;
            pEv.type = "pause";
            sp->events.push_back(std::move(pEv));
            enqueueVideoUiSyncLocked(sp);
        }
        if (mpv) mpv->setPaused(true);
        sp->pauseCv.notify_all();
        MediaSessionManager::instance().reportImplicitActivity(mAppId, false, true, "", posMs, durMs, rVal);
        return true;
    }

    if (cmd == "resume") {
        std::string rawSrc;
        if (auto it = n->attrs.find("src"); it != n->attrs.end()) rawSrc = it->second;
        std::string resolved = resolveVideoSourceUrl(this, rawSrc);
        double pos = 0.0, rateVal = 1.0, durSec = 0.0;
        bool alreadyPlaying = false;
        bool resumedInPlace = false;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            if (resolved.empty()) resolved = sp->activeSrc;
            pos = sp->curPosSec;
            rateVal = sp->rate;
            durSec = sp->durationSec;
            alreadyPlaying = sp->playing;
            if (!alreadyPlaying && sp->paused && sp->worker.joinable() &&
                !sp->stopRequested.load(std::memory_order_acquire) &&
                resolved == sp->activeSrc) {
                sp->paused = false;
                sp->playing = true;
                sp->pausedAtomic.store(false, std::memory_order_release);
                if (sp->mixerStream) sp->mixerStream->setPaused(false);
                mpv = sp->mpvSession;
                sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
                sp->ctx = mCtx;
                sp->ctxGen = mContextGen;
                sp->nodeId = nodeId;
                PendingVideoEvent stEv;
                stEv.type = "state";
                stEv.state = 4;
                sp->events.push_back(std::move(stEv));
                for (const char *evN : {"resumed", "play"}) {
                    PendingVideoEvent pEv;
                    pEv.type = evN;
                    sp->events.push_back(std::move(pEv));
                }
                enqueueVideoUiSyncLocked(sp);
                resumedInPlace = true;
            }
        }
        if (alreadyPlaying) return true;
        if (resumedInPlace) {
            if (mpv) mpv->setPaused(false);
            sp->pauseCv.notify_all();
            MediaSessionManager::instance().requestAudioFocus(mAppId, AudioFocusType::Gain);
            MediaSessionManager::instance().reportImplicitActivity(
                mAppId, true, false, extractVideoTitleHint(resolved),
                static_cast<int64_t>(std::llround(pos * 1000.0)),
                durSec > 0.0 ? static_cast<int64_t>(std::llround(durSec * 1000.0)) : -1,
                rateVal);
            return true;
        }
        if (resolved.empty()) return false;
        startWorkerFrom(resolved, pos, rateVal);
        return true;
    }

    if (cmd == "stop") {
        haltVideoWorker(sp);
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->playing = false;
            sp->paused = false;
            sp->pausedAtomic.store(false, std::memory_order_release);
            sp->curPosSec = 0.0;
            sp->looper = JQuick::getJSLooper(JS_GetRuntime(mCtx));
            sp->ctx = mCtx;
            sp->ctxGen = mContextGen;
            sp->nodeId = nodeId;
            PendingVideoEvent stEv;
            stEv.type = "state";
            stEv.state = 1; // NULL / STOPPED
            sp->events.push_back(std::move(stEv));
            enqueueVideoUiSyncLocked(sp);
        }
        MediaSessionManager::instance().reportImplicitActivity(mAppId, false, false);
        return true;
    }

    if (cmd == "seekto") {
        std::string resolved;
        double rateVal = 1.0;
        double targetPos = std::max(0.0, numArg);
        bool wasPlaying = false;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->curPosSec = targetPos;
            resolved = sp->activeSrc;
            rateVal = sp->rate;
            wasPlaying = sp->playing;
            mpv = sp->mpvSession;
        }
        if (mpv) {
            mpv->seek(targetPos);
            return true;
        }
        if (resolved.empty()) {
            if (auto it = n->attrs.find("src"); it != n->attrs.end()) {
                resolved = resolveVideoSourceUrl(this, it->second);
            }
        }
        if (wasPlaying && !resolved.empty()) {
            startWorkerFrom(resolved, targetPos, rateVal);
        }
        return true;
    }

    if (cmd == "setRate") {
        double nr = std::clamp(numArg, 0.25, 4.0);
        std::string resolved;
        double pos = 0.0;
        bool wasPlaying = false;
        std::shared_ptr<MpvWorkerSession> mpv;
        {
            std::lock_guard<std::mutex> lk(sp->mtx);
            sp->rate = nr;
            resolved = sp->activeSrc;
            pos = sp->curPosSec;
            wasPlaying = sp->playing;
            mpv = sp->mpvSession;
        }
        if (mpv) {
            mpv->setRate(nr);
            return true;
        }
        if (wasPlaying && !resolved.empty()) {
            startWorkerFrom(resolved, pos, nr);
        }
        return true;
    }

    return false;
}

} // namespace openfalcon

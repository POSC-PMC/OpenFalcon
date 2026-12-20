// SPDX-License-Identifier: MIT
#include "openfalcon/compat_audit.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/dom_style_fastpath.h"
#include "dom_internal.h"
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
#include <sstream>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace openfalcon {

namespace dom_internal {

int64_t bridgeMonotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

} // namespace dom_internal

namespace {

using dom_internal::bridgeMonotonicMs;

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

} // namespace

namespace dom_internal {

void drainPendingMicrotasks(JSContext *ctx) {
    if (!ctx) return;
    drainPendingMicrotasksAndRejections(JS_GetRuntime(ctx), ctx);
}

} // namespace dom_internal

namespace {

using dom_internal::drainPendingMicrotasks;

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

static void parseStyleObjectInto(JSContext *ctx, JSValueConst obj, ComputedStyle &out,
                                 float vw, float vh, float pxScale, float designH) {
    JSPropertyEnum *tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, obj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
        for (uint32_t i = 0; i < len; ++i) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            JSValue v = JS_GetProperty(ctx, obj, tab[i].atom);
            const char *vs = JS_ToCString(ctx, v);
            if (k && vs) {
                applyStyleProp(out, k, vs, vw, vh, pxScale, designH);
            }
            if (vs) JS_FreeCString(ctx, vs);
            if (k) JS_FreeCString(ctx, k);
            JS_FreeValue(ctx, v);
            JS_FreeAtom(ctx, tab[i].atom);
        }
        js_free(ctx, tab);
    }
}

JSValue js_of_apply_style_batch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 2 || !JS_IsObject(argv[1])) return JS_UNDEFINED;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);

    ComputedStyle fresh;
    const auto &prof = activeDeviceProfile();
    float vw = bridge->window() ? static_cast<float>(bridge->window()->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = bridge->window() ? static_cast<float>(bridge->window()->logicalHeight()) : static_cast<float>(prof.screenHeight);
    const float pxScale = bridge->pxScale();
    const float designH = bridge->designViewportHeight();

    parseStyleObjectInto(ctx, argv[1], fresh, vw, vh, pxScale, designH);

    if (argc >= 3 && JS_IsString(argv[2])) {
        const char *ck = JS_ToCString(ctx, argv[2]);
        if (ck && ck[0]) {
            bridge->storeCachedStyle(ck, fresh);
        }
        if (ck) JS_FreeCString(ctx, ck);
    }
    if (argc >= 5 && JS_IsString(argv[3]) && JS_IsObject(argv[4])) {
        const char *bk = JS_ToCString(ctx, argv[3]);
        if (bk && bk[0]) {
            ComputedStyle baseStyle;
            parseStyleObjectInto(ctx, argv[4], baseStyle, vw, vh, pxScale, designH);
            bridge->storeCachedStyle(bk, baseStyle);
        }
        if (bk) JS_FreeCString(ctx, bk);
    }

    DomNode *n = bridge->getNode(id);
    if (!n) return JS_UNDEFINED;
    bridge->commitNodeStyle(n, fresh);
    return JS_UNDEFINED;
}

JSValue js_of_apply_inline_style(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    DomBridge *bridge = DomBridge::fromContext(ctx);
    if (!bridge || argc < 3 || !JS_IsObject(argv[2])) return JS_FALSE;
    int32_t id = 0;
    JS_ToInt32(ctx, &id, argv[0]);

    ComputedStyle fresh;
    if (JS_IsString(argv[1])) {
        const char *bk = JS_ToCString(ctx, argv[1]);
        if (bk && bk[0]) {
            if (!bridge->lookupCachedStyle(bk, fresh)) {
                JS_FreeCString(ctx, bk);
                return JS_FALSE;
            }
        }
        if (bk) JS_FreeCString(ctx, bk);
    }

    const auto &prof = activeDeviceProfile();
    float vw = bridge->window() ? static_cast<float>(bridge->window()->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = bridge->window() ? static_cast<float>(bridge->window()->logicalHeight()) : static_cast<float>(prof.screenHeight);
    parseStyleObjectInto(ctx, argv[2], fresh, vw, vh, bridge->pxScale(), bridge->designViewportHeight());

    DomNode *n = bridge->getNode(id);
    if (n) {
        bridge->commitNodeStyle(n, fresh);
    }
    return JS_TRUE;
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
        dom_internal::computeNodeScreenRect(n, vw, vh, x, y, w, h);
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
    regFn("__of_apply_style_Batch", js_of_apply_style_batch, 5);
    regFn("__of_apply_inline_style", js_of_apply_inline_style, 3);
    regFn("__of_apply_cached_style", js_of_apply_cached_style, 2);
    regFn("__of_set_event_flag", js_of_set_event_flag, 3);
    regFn("__of_get_rect", js_of_get_rect, 1);
    regFn("__of_set_active_root", js_of_set_active_root, 2);
    regFn("__of_scroll_to_node", js_of_scroll_to_node, 2);
    regFn("__of_canvas_cmd", dom_internal::js_of_canvas_cmd, 11);
    regFn("__of_canvas_batch", dom_internal::js_of_canvas_batch, 2);
    regFn("__of_image_probe", dom_internal::js_of_image_probe, 1);
    regFn("__of_canvas_get_image_data", dom_internal::js_of_canvas_get_image_data, 5);
    regFn("__of_canvas_put_image_data", dom_internal::js_of_canvas_put_image_data, 7);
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

bool DomBridge::lookupCachedStyle(const std::string &cacheKey, ComputedStyle &outStyle) {
    auto it = mStyleCache.find(cacheKey);
    if (it == mStyleCache.end()) return false;
    it->second.lastUseSeq = ++mStyleCacheSeq;
    outStyle = it->second.style;
    return true;
}

void DomBridge::commitNodeStyle(DomNode *n, ComputedStyle &fresh) {
    if (!n) return;
    if (fresh.maxLines == 0) {
        auto itLines = n->attrs.find("lines");
        if (itLines != n->attrs.end() && !itLines->second.empty()) {
            fresh.maxLines = std::max(0, std::atoi(itLines->second.c_str()));
        }
    }
    const auto &prof = activeDeviceProfile();
    float vw = mWindow ? static_cast<float>(mWindow->logicalWidth()) : static_cast<float>(prof.screenWidth);
    float vh = mWindow ? static_cast<float>(mWindow->logicalHeight()) : static_cast<float>(prof.screenHeight);
    if (n->tag == "modal") {
        enforceModalStyle(n, fresh, vw, vh);
    }
    if (!tryApplyAnimatedStyleFastPath(n, fresh, vw, vh)) {
        n->style = fresh;
        n->markLayoutDirty();
    }
    markWindowDirty();
}

bool DomBridge::applyCachedStyle(int nodeId, const std::string &cacheKey) {
    ComputedStyle fresh;
    if (!lookupCachedStyle(cacheKey, fresh)) return false;
    DomNode *n = getNode(nodeId);
    if (!n) return true;
    commitNodeStyle(n, fresh);
    return true;
}

void DomBridge::storeCachedStyle(const std::string &cacheKey, const ComputedStyle &st) {
    auto it = mStyleCache.find(cacheKey);
    if (it != mStyleCache.end()) {
        it->second.style = st;
        it->second.lastUseSeq = ++mStyleCacheSeq;
        return;
    }
    if (mStyleCache.size() >= 2048) {
        std::vector<std::pair<uint64_t, std::string>> entries;
        entries.reserve(mStyleCache.size());
        for (const auto &kv : mStyleCache) {
            entries.emplace_back(kv.second.lastUseSeq, kv.first);
        }
        const size_t evictCount = std::max<size_t>(1, entries.size() / 4);
        std::nth_element(entries.begin(), entries.begin() + static_cast<ptrdiff_t>(evictCount), entries.end(),
                         [](const auto &a, const auto &b) { return a.first < b.first; });
        for (size_t i = 0; i < evictCount; ++i) {
            mStyleCache.erase(entries[i].second);
        }
    }
    mStyleCache.emplace(cacheKey, CachedStyleEntry{st, ++mStyleCacheSeq});
}

void DomBridge::ensureLayout() {
    if (!mActiveRoot || !mWindow) return;
    computeFlexLayout(mActiveRoot,
                      static_cast<float>(mWindow->logicalWidth()),
                      static_cast<float>(mWindow->logicalHeight()),
                      mWindow->getMeasureContext());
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

} // namespace openfalcon

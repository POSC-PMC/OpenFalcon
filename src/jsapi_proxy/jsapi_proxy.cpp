// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace {
std::mutex g_cmod_mutex;
std::map<std::string, JQuickCModuleLoaderFn> g_cmod_loaders;
std::mutex g_plugin_cache_mutex;
std::map<std::string, std::map<std::string, JQuickCModuleLoaderFn>> g_plugin_loader_cache;
std::mutex g_lifecycle_mutex;
std::vector<JQuick::AppLifecycleCallback> g_lifecycle_cbs;
std::atomic<bool> g_screen_flipped{false};
void (*g_screen_flipped_cb)(bool) = nullptr;

std::mutex g_app_ctrl_mutex;
JQuick::StartAppFunc g_start_app_func = nullptr;
JQuick::StartAppFunc g_start_app_service_func = nullptr;
JQuick::CloseAppFunc g_close_app_func = nullptr;
JQuick::StartTextEditHook g_start_text_edit_hook;
JQuick::CloseTextEditHook g_close_text_edit_hook;
std::atomic<bool> g_slider_echo_suppression{false};
std::atomic<JQuick::SeekbarDraggingQueryFn> g_seekbar_dragging_fn{nullptr};
std::atomic<JQuick::CompatAuditObjectHookFn> g_compat_audit_obj_hook{nullptr};
bool (*g_inject_key_func)(JQuick::KeyAction, KeyCode, int) = nullptr;
std::string (*g_get_app_data_dir_func)(const std::string &) = nullptr;
std::string (*g_exchange_appid_func)(const std::string &) = nullptr;
std::string g_top_app;
std::map<std::string, std::string> g_prev_app_map;
std::string g_last_prev_app;
std::map<std::string, std::string> g_curr_page_map;
std::atomic<bool> g_is_secondary_startup{false};

std::mutex g_env_mutex;
std::map<std::string, std::string> g_custom_env_str = {
    {"platform", "x3s_platform"},
    {"deviceModel", "Youdao Dictionary Pen X3S"},
};
std::map<std::string, int> g_custom_env_int = {
    {"screenWidth", 800},
    {"screenHeight", 254},
};
std::map<std::string, bool> g_custom_env_bool;
std::map<std::string, double> g_custom_env_double;
std::vector<void (*)(const std::string &)> g_env_listeners;
} // namespace

extern "C" void registerCModuleLoader(const char *module_name, JQuickCModuleLoaderFn loader) {
    if (!module_name || !loader) return;
    std::lock_guard<std::mutex> lk(g_cmod_mutex);
    g_cmod_loaders[module_name] = loader;
}

extern "C" void dumpQJSValue(JSContext *ctx, JSValueConst val) {
    if (!ctx) return;
    const char *s = JS_ToCString(ctx, val);
    fprintf(stderr, "[QJS] %s\n", s ? s : "(null)");
    if (s) JS_FreeCString(ctx, s);
    if (JS_IsError(ctx, val)) {
        JSValue st = JS_GetPropertyStr(ctx, val, "stack");
        if (!JS_IsUndefined(st)) {
            const char *ss = JS_ToCString(ctx, st);
            if (ss && ss[0]) fprintf(stderr, "[QJS stack] %s\n", ss);
            if (ss) JS_FreeCString(ctx, ss);
        }
        JS_FreeValue(ctx, st);
    }
}

extern "C" void dumpQJSException(JSContext *ctx) {
    if (!ctx) return;
    JSValue exc = JS_GetException(ctx);
    dumpQJSValue(ctx, exc);
    JS_FreeValue(ctx, exc);
}

namespace JQuick {

static std::string readGlobalStrProp(JSContext *ctx, const char *prop_name) {
    if (!ctx) return {};
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue val = JS_GetPropertyStr(ctx, global, prop_name);
    std::string out;
    if (JS_IsString(val)) {
        const char *cstr = JS_ToCString(ctx, val);
        if (cstr) {
            out = cstr;
            JS_FreeCString(ctx, cstr);
        }
    }
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, global);
    return out;
}

void registerAppLifecycle(AppLifecycleCallback cb) {
    if (!cb) return;
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    if (std::find(g_lifecycle_cbs.begin(), g_lifecycle_cbs.end(), cb) == g_lifecycle_cbs.end()) {
        g_lifecycle_cbs.push_back(cb);
    }
}

void unregisterAppLifecycle(AppLifecycleCallback cb) {
    if (!cb) return;
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    g_lifecycle_cbs.erase(std::remove(g_lifecycle_cbs.begin(), g_lifecycle_cbs.end(), cb),
                          g_lifecycle_cbs.end());
}

void notifyAppLifecycle(LifecycleState state, const std::string &appid) {
    std::vector<AppLifecycleCallback> copy;
    {
        std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
        copy = g_lifecycle_cbs;
    }
    for (auto fn : copy) {
        if (fn) fn(state, appid);
    }
}

void setScreenFlip(bool flip) {
    g_screen_flipped.store(flip, std::memory_order_release);
    void (*cb)(bool) = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
        cb = g_screen_flipped_cb;
    }
    fprintf(stderr, "[OpenFalcon] JQuick::setScreenFlip(%s)\n", flip ? "true" : "false");
    if (cb) cb(flip);
}

bool isScreenFlipped() {
    return g_screen_flipped.load(std::memory_order_acquire);
}

void registerScreenFlippedCallback(void (*cb)(bool)) {
    std::lock_guard<std::mutex> lk(g_lifecycle_mutex);
    g_screen_flipped_cb = cb;
}

void registerStartAppFunc(StartAppFunc fn) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_start_app_func = fn;
}

void registerStartAppServiceFunc(StartAppFunc fn) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_start_app_service_func = fn;
}

void startApp(const std::string &appid, const std::string &page,
              const std::map<std::string, std::string> &params) {
    StartAppFunc fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
        fn = g_start_app_func;
    }
    if (fn) {
        fn(appid, page, params);
    } else {
        fprintf(stderr, "[OpenFalcon] JQuick::startApp(%s, %s) skipped (not initialized)\n",
                appid.c_str(), page.c_str());
    }
}

void startAppService(const std::string &appid, const std::string &page,
                     const std::map<std::string, std::string> &params) {
    StartAppFunc fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
        fn = g_start_app_service_func ? g_start_app_service_func : g_start_app_func;
    }
    if (fn) {
        fn(appid, page, params);
    }
}

void registerCloseAppFunc(CloseAppFunc fn) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_close_app_func = fn;
}

void registerTextEditHooks(StartTextEditHook startFn, CloseTextEditHook closeFn) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_start_text_edit_hook = std::move(startFn);
    g_close_text_edit_hook = std::move(closeFn);
}

StartTextEditHook getStartTextEditHook() {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    return g_start_text_edit_hook;
}

CloseTextEditHook getCloseTextEditHook() {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    return g_close_text_edit_hook;
}

void setSliderEchoSuppression(bool enabled) {
    g_slider_echo_suppression.store(enabled, std::memory_order_release);
}

bool isSliderEchoSuppressionEnabled() {
    return g_slider_echo_suppression.load(std::memory_order_acquire);
}

void registerSeekbarDraggingQuery(SeekbarDraggingQueryFn fn) {
    g_seekbar_dragging_fn.store(fn, std::memory_order_release);
}

bool isContextDraggingSeekbar(JSContext *ctx) {
    SeekbarDraggingQueryFn fn = g_seekbar_dragging_fn.load(std::memory_order_acquire);
    return (fn && ctx) ? fn(ctx) : false;
}

void registerCompatAuditObjectHook(CompatAuditObjectHookFn fn) {
    g_compat_audit_obj_hook.store(fn, std::memory_order_release);
}

void invokeCompatAuditObjectHook(JSContext *ctx, JSValueConst obj, const char *scopeLabel) {
    CompatAuditObjectHookFn fn = g_compat_audit_obj_hook.load(std::memory_order_relaxed);
    if (fn && ctx) {
        fn(ctx, obj, scopeLabel);
    }
}

void closeAppForce(const std::string &appid, bool force) {
    CloseAppFunc fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
        fn = g_close_app_func;
    }
    if (fn) {
        fn(appid, force);
    } else {
        fprintf(stderr, "[OpenFalcon] JQuick::closeAppForce(%s, %d) skipped (not initialized)\n",
                appid.c_str(), force ? 1 : 0);
    }
}

void closeApp(const std::string &appid) {
    closeAppForce(appid, true);
}

std::string getTopApp() {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    return g_top_app;
}

void setTopApp(const std::string &appid) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    if (!g_top_app.empty() && g_top_app != appid) {
        g_last_prev_app = g_top_app;
        if (!appid.empty()) {
            g_prev_app_map[appid] = g_top_app;
        }
    }
    g_top_app = appid;
}

std::string getPreviousAppId(const std::string &appid) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    auto it = g_prev_app_map.find(appid);
    if (it != g_prev_app_map.end()) return it->second;
    return g_last_prev_app;
}

void setPreviousAppId(const std::string &appid, const std::string &prevAppid) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_last_prev_app = prevAppid;
    if (!appid.empty()) {
        g_prev_app_map[appid] = prevAppid;
    }
}

std::string getCurrentPageName(const std::string &appid) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    auto it = g_curr_page_map.find(appid);
    if (it != g_curr_page_map.end()) return it->second;
    if (!g_top_app.empty()) {
        auto tit = g_curr_page_map.find(g_top_app);
        if (tit != g_curr_page_map.end()) return tit->second;
    }
    return {};
}

void setCurrentPageName(const std::string &appid, const std::string &pageName) {
    if (appid.empty()) return;
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_curr_page_map[appid] = pageName;
}

void setIsSecondaryStartUp(bool val) {
    g_is_secondary_startup.store(val, std::memory_order_release);
}

bool isSecondaryStartUp() {
    return g_is_secondary_startup.load(std::memory_order_acquire);
}

bool injectKeyEvent(KeyAction action, KeyCode code, int flags) {
    bool (*fn)(KeyAction, KeyCode, int) = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
        fn = g_inject_key_func;
    }
    return fn ? fn(action, code, flags) : false;
}

bool injectKeyEvent(KeyAction action, JKKeyCode code, int flags) {
    return injectKeyEvent(action, static_cast<KeyCode>(code), flags);
}

bool injectKeyEvent(KeyAction action, JKKeyCode code, int flags, int /*a*/, int /*b*/) {
    return injectKeyEvent(action, static_cast<KeyCode>(code), flags);
}

void registerInjectKeyEventFunc(bool (*fn)(KeyAction, KeyCode, int)) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_inject_key_func = fn;
}

static std::mutex g_page_finish_mutex;
static std::vector<PageCreateFinishCallback> g_page_finish_cbs;

void registerPageCreateFinishCallback(PageCreateFinishCallback cb) {
    if (!cb) return;
    std::lock_guard<std::mutex> lk(g_page_finish_mutex);
    if (std::find(g_page_finish_cbs.begin(), g_page_finish_cbs.end(), cb) == g_page_finish_cbs.end()) {
        g_page_finish_cbs.push_back(cb);
    }
}

void unregisterPageCreateFinishCallback(PageCreateFinishCallback cb) {
    std::lock_guard<std::mutex> lk(g_page_finish_mutex);
    g_page_finish_cbs.erase(
        std::remove(g_page_finish_cbs.begin(), g_page_finish_cbs.end(), cb),
        g_page_finish_cbs.end());
}

void notifyPageCreateFinish(const std::string &appId, const std::string &pageName, int64_t timeMs) {
    std::vector<PageCreateFinishCallback> snap;
    {
        std::lock_guard<std::mutex> lk(g_page_finish_mutex);
        snap = g_page_finish_cbs;
    }
    for (auto cb : snap) {
        if (cb) cb(appId, pageName, timeMs);
    }
}

std::string getAppid(JSContext *ctx) {
    if (!ctx) return {};
    auto *opaque = static_cast<AppContextOpaque *>(JS_GetContextOpaque(ctx));
    if (opaque && !opaque->appid.empty()) {
        return opaque->appid;
    }
    return readGlobalStrProp(ctx, "$appid");
}

std::string getDataDir(JSContext *ctx) {
    std::string s = readGlobalStrProp(ctx, "$dataDir");
    if (!s.empty()) return s;
    auto *opaque = static_cast<AppContextOpaque *>(ctx ? JS_GetContextOpaque(ctx) : nullptr);
    return opaque ? opaque->dataDir : std::string();
}

std::string getDataDir(const std::string &appid) {
    std::string (*fn)(const std::string &) = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
        fn = g_get_app_data_dir_func;
    }
    if (fn) return fn(appid);
    if (appid.empty()) return {};
    return "/userdisk/miniapp/data/mini_app/data/" + appid;
}

void registerGetAppDataDirFunc(std::string (*fn)(const std::string &)) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_get_app_data_dir_func = fn;
}

std::string exchangeAppidIfNeeded(const std::string &appid) {
    std::string (*fn)(const std::string &) = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
        fn = g_exchange_appid_func;
    }
    return fn ? fn(appid) : appid;
}

void registerExchangeAppidFunc(std::string (*fn)(const std::string &)) {
    std::lock_guard<std::mutex> lk(g_app_ctrl_mutex);
    g_exchange_appid_func = fn;
}

std::string getWorkspace(JSContext *ctx) {
    std::string s = readGlobalStrProp(ctx, "$workspace");
    if (!s.empty()) return s;
    auto *opaque = static_cast<AppContextOpaque *>(ctx ? JS_GetContextOpaque(ctx) : nullptr);
    return opaque ? opaque->workspace : std::string();
}

sp<Looper> getJSLooper(JSRuntime *rt) {
    if (!rt) return sp<Looper>();
    auto *rop = static_cast<RuntimeOpaque *>(JS_GetRuntimeOpaque(rt));
    if (rop && rop->mainHandler) {
        return rop->mainHandler->getLooper();
    }
    if (rop && rop->mainLooper.get()) {
        return rop->mainLooper;
    }
    return sp<Looper>();
}

sp<Looper> getJSLooper(JSContext *ctx) {
    return ctx ? getJSLooper(JS_GetRuntime(ctx)) : sp<Looper>();
}

bool is_main_jsthread(JSRuntime *rt) {
    sp<Looper> lp = getJSLooper(rt);
    if (!lp.get()) return true;
    return jquick_thread_get_current() == lp->getThreadId();
}

bool is_main_jsthread(JSContext *ctx) {
    return ctx ? is_main_jsthread(JS_GetRuntime(ctx)) : true;
}

bool is_main_process() {
    return true;
}

void *getJQuickJSRuntime(JSRuntime *rt) {
    return rt ? JS_GetRuntimeOpaque(rt) : nullptr;
}

void *getJQuickJSContext(JSContext *ctx) {
    return ctx ? JS_GetContextOpaque(ctx) : nullptr;
}

static void notifyEnvListenersLocked(const std::string &key) {
    auto cbs = g_env_listeners;
    for (auto cb : cbs) {
        if (cb) cb(key);
    }
}

int getEnv(std::string &out) {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    auto it = g_custom_env_str.find("platform");
    out = (it != g_custom_env_str.end()) ? it->second : "x3s_platform";
    return 0;
}

int getEnvInt(const std::string &key, int &out) { return getCustomEnvInt(key, out); }
int getEnvBool(const std::string &key, bool &out) { return getCustomEnvBool(key, out); }
int getEnvDouble(const std::string &key, double &out) { return getCustomEnvDouble(key, out); }
int getEnvString(const std::string &key, std::string &out) { return getCustomEnvString(key, out); }
int getEnvJson(const std::string &key, std::string &out) { return getCustomEnvJson(key, out); }

int getCustomEnvInt(const std::string &key, int &out) {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    auto it = g_custom_env_int.find(key);
    if (it != g_custom_env_int.end()) { out = it->second; return 0; }
    auto sit = g_custom_env_str.find(key);
    if (sit != g_custom_env_str.end()) { out = std::atoi(sit->second.c_str()); return 0; }
    return -1;
}

int getCustomEnvBool(const std::string &key, bool &out) {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    auto it = g_custom_env_bool.find(key);
    if (it != g_custom_env_bool.end()) { out = it->second; return 0; }
    return -1;
}

int getCustomEnvDouble(const std::string &key, double &out) {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    auto it = g_custom_env_double.find(key);
    if (it != g_custom_env_double.end()) { out = it->second; return 0; }
    auto iit = g_custom_env_int.find(key);
    if (iit != g_custom_env_int.end()) { out = static_cast<double>(iit->second); return 0; }
    return -1;
}

int getCustomEnvString(const std::string &key, std::string &out) {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    auto it = g_custom_env_str.find(key);
    if (it != g_custom_env_str.end()) { out = it->second; return 0; }
    return -1;
}

int getCustomEnvJson(const std::string &key, std::string &out) {
    return getCustomEnvString(key, out);
}

static std::string escapeJsonString(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            char hex[8];
            snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned int>(c));
            out += hex;
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

int setCustomEnvInt(const std::string &key, int val) {
    {
        std::lock_guard<std::mutex> lk(g_env_mutex);
        auto it = g_custom_env_int.find(key);
        if (it != g_custom_env_int.end() && it->second == val) return 0;
        g_custom_env_bool.erase(key);
        g_custom_env_double.erase(key);
        g_custom_env_str.erase(key);
        g_custom_env_int[key] = val;
        notifyEnvListenersLocked(key);
    }
    return 0;
}

int setCustomEnvBool(const std::string &key, bool val) {
    {
        std::lock_guard<std::mutex> lk(g_env_mutex);
        auto it = g_custom_env_bool.find(key);
        if (it != g_custom_env_bool.end() && it->second == val) return 0;
        g_custom_env_int.erase(key);
        g_custom_env_double.erase(key);
        g_custom_env_str.erase(key);
        g_custom_env_bool[key] = val;
        notifyEnvListenersLocked(key);
    }
    return 0;
}

int setCustomEnvDouble(const std::string &key, double val) {
    {
        std::lock_guard<std::mutex> lk(g_env_mutex);
        auto it = g_custom_env_double.find(key);
        if (it != g_custom_env_double.end() && it->second == val) return 0;
        g_custom_env_bool.erase(key);
        g_custom_env_int.erase(key);
        g_custom_env_str.erase(key);
        g_custom_env_double[key] = val;
        notifyEnvListenersLocked(key);
    }
    return 0;
}

int setCustomEnvString(const std::string &key, const std::string &val) {
    {
        std::lock_guard<std::mutex> lk(g_env_mutex);
        auto it = g_custom_env_str.find(key);
        if (it != g_custom_env_str.end() && it->second == val) return 0;
        g_custom_env_bool.erase(key);
        g_custom_env_int.erase(key);
        g_custom_env_double.erase(key);
        g_custom_env_str[key] = val;
        notifyEnvListenersLocked(key);
    }
    return 0;
}

int setCustomEnvJson(const std::string &key, const std::string &val) {
    return setCustomEnvString(key, val);
}

std::string exportCustomEnvJson() {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    std::string out = "{";
    bool first = true;
    auto sep = [&]() {
        if (!first) out += ",";
        first = false;
    };
    for (const auto &kv : g_custom_env_bool) {
        sep();
        out += "\"" + escapeJsonString(kv.first) + "\":" + (kv.second ? "true" : "false");
    }
    for (const auto &kv : g_custom_env_int) {
        sep();
        out += "\"" + escapeJsonString(kv.first) + "\":" + std::to_string(kv.second);
    }
    for (const auto &kv : g_custom_env_double) {
        char numBuf[64];
        snprintf(numBuf, sizeof(numBuf), "%.12g", kv.second);
        sep();
        out += "\"" + escapeJsonString(kv.first) + "\":" + numBuf;
    }
    for (const auto &kv : g_custom_env_str) {
        sep();
        out += "\"" + escapeJsonString(kv.first) + "\":\"" + escapeJsonString(kv.second) + "\"";
    }
    out += "}";
    return out;
}

bool formatCustomEnvJsValue(const std::string &key, std::string &outJsLiteral) {
    std::lock_guard<std::mutex> lk(g_env_mutex);
    auto bit = g_custom_env_bool.find(key);
    if (bit != g_custom_env_bool.end()) {
        outJsLiteral = bit->second ? "true" : "false";
        return true;
    }
    auto iit = g_custom_env_int.find(key);
    if (iit != g_custom_env_int.end()) {
        outJsLiteral = std::to_string(iit->second);
        return true;
    }
    auto dit = g_custom_env_double.find(key);
    if (dit != g_custom_env_double.end()) {
        char numBuf[64];
        snprintf(numBuf, sizeof(numBuf), "%.12g", dit->second);
        outJsLiteral = numBuf;
        return true;
    }
    auto sit = g_custom_env_str.find(key);
    if (sit != g_custom_env_str.end()) {
        outJsLiteral = "\"" + escapeJsonString(sit->second) + "\"";
        return true;
    }
    return false;
}

int addCustomEnvChangeListener(void (*cb)(const std::string &)) {
    if (!cb) return -1;
    std::lock_guard<std::mutex> lk(g_env_mutex);
    if (std::find(g_env_listeners.begin(), g_env_listeners.end(), cb) == g_env_listeners.end()) {
        g_env_listeners.push_back(cb);
    }
    return 0;
}

int removeCustomEnvChangeListener(void (*cb)(const std::string &)) {
    if (!cb) return -1;
    std::lock_guard<std::mutex> lk(g_env_mutex);
    g_env_listeners.erase(std::remove(g_env_listeners.begin(), g_env_listeners.end(), cb),
                          g_env_listeners.end());
    return 0;
}

JQuickCModuleLoaderFn findCModuleLoader(const char *module_name) {
    if (!module_name) return nullptr;
    std::lock_guard<std::mutex> lk(g_cmod_mutex);
    auto it = g_cmod_loaders.find(module_name);
    return (it != g_cmod_loaders.end()) ? it->second : nullptr;
}

std::map<std::string, JQuickCModuleLoaderFn> snapshotCModuleLoaders() {
    std::lock_guard<std::mutex> lk(g_cmod_mutex);
    return g_cmod_loaders;
}

void restoreCModuleLoaders(const std::map<std::string, JQuickCModuleLoaderFn> &loaders) {
    std::lock_guard<std::mutex> lk(g_cmod_mutex);
    for (const auto &kv : loaders) {
        if (!kv.first.empty() && kv.second) {
            g_cmod_loaders[kv.first] = kv.second;
        }
    }
}

void clearCModuleLoaders() {
    std::lock_guard<std::mutex> lk(g_cmod_mutex);
    g_cmod_loaders.clear();
}

static bool loadNativeJsapiPluginImpl(const char *so_path, int dl_flags, void **out_handle = nullptr, std::string *out_error = nullptr) {
    if (out_error) out_error->clear();
    if (!so_path) {
        if (out_error) *out_error = "null plugin path";
        return false;
    }
    std::string key(so_path);
    {
        std::lock_guard<std::mutex> clk(g_plugin_cache_mutex);
        auto cit = g_plugin_loader_cache.find(key);
        if (cit != g_plugin_loader_cache.end()) {
            restoreCModuleLoaders(cit->second);
            if (out_handle) *out_handle = dlopen(so_path, RTLD_LAZY | RTLD_NOLOAD);
            return true;
        }
    }

    auto before = snapshotCModuleLoaders();
#if defined(__UCLIBC__)
    // uClibc ld.so does not expose the standalone binary's DT_NEEDED libs into RTLD_GLOBAL for RTLD_LOCAL plugin dlopen().
    static std::once_flag sPromoteUclibcOnce;
    std::call_once(sPromoteUclibcOnce, []() {
        for (const char *rtLib : {"libquickjs.so", "libJQuickBase.so", "libjsapi_proxy.so",
                                  "libstdc++.so.6", "libgcc_s.so.1", "libatomic.so.1"}) {
            (void)dlopen(rtLib, RTLD_LAZY | RTLD_GLOBAL);
        }
    });
#endif
    void *handle = dlopen(so_path, dl_flags);
    if (!handle) {
        const char *raw = dlerror();
        std::string err = raw ? raw : "dlopen failed";
        fprintf(stderr, "[OpenFalcon] dlopen(%s) failed: %s\n", so_path, err.c_str());
        if (out_error) *out_error = std::move(err);
        return false;
    }
    if (out_handle) *out_handle = handle;
    using InitFn = void (*)(void);
    auto init_core = reinterpret_cast<InitFn>(dlsym(handle, "custom_init_jsapi_core"));
    auto init_apis = reinterpret_cast<InitFn>(dlsym(handle, "custom_init_jsapis"));
    auto init_mods = reinterpret_cast<InitFn>(dlsym(handle, "custom_init_jsmodules"));
    if (!init_core && !init_apis && !init_mods) {
        fprintf(stderr, "[OpenFalcon] %s exports neither custom_init_jsapis nor custom_init_jsmodules\n", so_path);
        if (out_error) *out_error = "missing custom_init_jsapis / custom_init_jsmodules";
        return false;
    }
    if (init_core) init_core();
    if (init_apis) init_apis();
    if (init_mods) init_mods();

    auto after = snapshotCModuleLoaders();
    std::map<std::string, JQuickCModuleLoaderFn> delta;
    for (const auto &kv : after) {
        auto bit = before.find(kv.first);
        if (bit == before.end() || bit->second != kv.second) {
            delta[kv.first] = kv.second;
        }
    }
    {
        std::lock_guard<std::mutex> clk(g_plugin_cache_mutex);
        g_plugin_loader_cache[key] = std::move(delta);
    }
    return true;
}

bool loadNativeJsapiPlugin(const char *so_path) {
    // Match stock JQuick::dynamic_load_jsapi (RTLD_LAZY | RTLD_LOCAL) so per-app C++ template
    // symbols (e.g. RapidJSON / nlohmann) stay isolated within each plugin's own link map.
    return loadNativeJsapiPluginImpl(so_path, RTLD_LAZY | RTLD_LOCAL);
}

bool loadNativeJsapiPlugin(const char *so_path, std::string *out_error) {
    return loadNativeJsapiPluginImpl(so_path, RTLD_LAZY | RTLD_LOCAL, nullptr, out_error);
}

bool loadSystemJsapiPlugin(const char *so_path, void **out_handle) {
    // Keep libjsapi_export.so (and transitive libopencc.so) in RTLD_LOCAL so its older
    // RapidJSON template instantiations never interpose over MiniApp C++ plugins!
    return loadNativeJsapiPluginImpl(so_path, RTLD_LAZY | RTLD_LOCAL, out_handle);
}

} // namespace JQuick

namespace {
std::mutex g_falcon_mod_mutex;
std::string g_falcon_js_ctx;
std::map<std::string, falcon::QJSModuleLoaderStrFn> g_falcon_str_loaders;
std::map<std::string, std::map<std::string, falcon::QJSModuleLoaderStrFn>> g_falcon_app_str_loaders;
std::map<std::string, std::vector<void *>> g_falcon_lib_handles;
std::atomic<bool (*)(void (*)(void *, int, char **), void *, int, char **)> g_post_msg_fn{nullptr};

struct StrLoaderSlot {
    std::string modName;
    falcon::QJSModuleLoaderStrFn fn = nullptr;
};
constexpr size_t kMaxStrLoaders = 64;
std::array<StrLoaderSlot, kMaxStrLoaders> g_str_slots;

template <size_t Idx>
JSModuleDef *strLoaderTrampoline(JSContext *ctx, const char *name) {
    falcon::QJSModuleLoaderStrFn fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
        fn = g_str_slots[Idx].fn;
    }
    return fn ? fn(ctx, std::string(name ? name : "")) : nullptr;
}

template <size_t... Is>
JQuickCModuleLoaderFn getTrampolineByIdx(size_t idx, std::index_sequence<Is...>) {
    static constexpr JQuickCModuleLoaderFn table[sizeof...(Is)] = { &strLoaderTrampoline<Is>... };
    return idx < sizeof...(Is) ? table[idx] : nullptr;
}

void registerStrLoaderBridge(const std::string &modName, falcon::QJSModuleLoaderStrFn fn) {
    if (modName.empty() || !fn) return;
    size_t chosen = kMaxStrLoaders;
    {
        std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
        for (size_t i = 0; i < kMaxStrLoaders; ++i) {
            if (g_str_slots[i].fn == nullptr || g_str_slots[i].modName == modName) {
                g_str_slots[i].modName = modName;
                g_str_slots[i].fn = fn;
                chosen = i;
                break;
            }
        }
    }
    if (chosen < kMaxStrLoaders) {
        if (auto cfn = getTrampolineByIdx(chosen, std::make_index_sequence<kMaxStrLoaders>{})) {
            ::registerCModuleLoader(modName.c_str(), cfn);
        }
    }
}
} // namespace

namespace falcon {
void setJSModuleContext(const std::string &appid) {
    std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
    g_falcon_js_ctx = appid;
}

bool hasJSModules(const std::string &appid) {
    std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
    auto it = g_falcon_app_str_loaders.find(appid);
    return it != g_falcon_app_str_loaders.end() && !it->second.empty();
}

void clearJSModules(const std::string &appid) {
    std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
    g_falcon_app_str_loaders.erase(appid);
    g_falcon_lib_handles.erase(appid);
}

JSModuleDef *loadQJSModule(JSContext *ctx, const std::string &moduleName) {
    if (!ctx) return nullptr;
    if (auto cfn = JQuick::findCModuleLoader(moduleName.c_str())) {
        return cfn(ctx, moduleName.c_str());
    }
    QJSModuleLoaderStrFn fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
        auto it = g_falcon_str_loaders.find(moduleName);
        if (it != g_falcon_str_loaders.end()) fn = it->second;
    }
    return fn ? fn(ctx, moduleName) : nullptr;
}

JSModuleDef *loadQJSModule(const std::string &appid, JSContext *ctx, const std::string &moduleName) {
    if (!ctx) return nullptr;
    QJSModuleLoaderStrFn fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
        auto ait = g_falcon_app_str_loaders.find(appid);
        if (ait != g_falcon_app_str_loaders.end()) {
            auto mit = ait->second.find(moduleName);
            if (mit != ait->second.end()) fn = mit->second;
        }
    }
    if (fn) return fn(ctx, moduleName);
    return loadQJSModule(ctx, moduleName);
}

void recordLibHandle(const std::string &appid, void *handle) {
    if (!handle) return;
    std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
    g_falcon_lib_handles[appid].push_back(handle);
}

void setPostMessageFunction(bool (*fn)(void (*)(void *, int, char **), void *, int, char **)) {
    g_post_msg_fn.store(fn, std::memory_order_release);
}

QJSModuleExtension::QJSModuleExtension() = default;

QJSModuleExtension *QJSModuleExtension::singleton() {
    static QJSModuleExtension sExt;
    return &sExt;
}

void QJSModuleExtension::registerModuleLoader(const std::string &moduleName, JQuickCModuleLoaderFn loader) {
    ::registerCModuleLoader(moduleName.c_str(), loader);
}

void QJSModuleExtension::registerModuleLoader(const std::string &moduleName, QJSModuleLoaderStrFn loader) {
    {
        std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
        g_falcon_str_loaders[moduleName] = loader;
        if (!g_falcon_js_ctx.empty()) {
            g_falcon_app_str_loaders[g_falcon_js_ctx][moduleName] = loader;
        }
    }
    registerStrLoaderBridge(moduleName, loader);
}

void QJSModuleExtension::registerModuleLoader(const std::string &appid,
                                              const std::string &moduleName,
                                              QJSModuleLoaderStrFn loader) {
    if (appid.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_falcon_mod_mutex);
        g_falcon_app_str_loaders[appid][moduleName] = loader;
    }
    registerStrLoaderBridge(moduleName, loader);
}

bool QJSModuleExtension::postMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv) {
    auto fn = g_post_msg_fn.load(std::memory_order_acquire);
    return fn ? fn(cb, opaque, argc, argv) : false;
}
} // namespace falcon

extern "C" void postJSMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv) {
    falcon::QJSModuleExtension::singleton()->postMessage(cb, opaque, argc, argv);
}

namespace {

struct AriverPendingCb {
    JSContext *ctx = nullptr;
    std::string appId;
    std::string fullApiName;
    int64_t createdMs = 0;
    JSValue resolveFn = JS_UNDEFINED;
    JSValue userCb = JS_UNDEFINED;
};

using AriverApiMap = std::map<std::string, ariver::iot::AriverJsapiHandlerFn>;
std::mutex g_ariver_mutex;
std::map<std::string, AriverApiMap> g_ariver_sys_modules;
std::map<std::string, std::map<std::string, AriverApiMap>> g_ariver_app_modules;
std::map<std::string, AriverPendingCb> g_ariver_pending;
std::map<JSContext *, std::string> g_ariver_contexts;
std::atomic<uint64_t> g_ariver_cb_seq{1};

struct ScopedAriverLooper {
    JQuick::sp<JQuick::Looper> prev;
    explicit ScopedAriverLooper(JSContext *ctx) : prev(JQuick::Looper::getMainLooper()) {
        if (ctx) {
            auto looper = JQuick::getJSLooper(JS_GetRuntime(ctx));
            if (looper.get()) JQuick::Looper::setMainLooper(looper);
        }
    }
    ~ScopedAriverLooper() {
        JQuick::Looper::setMainLooper(prev);
    }
};

void drainAriverMicrotasks(JSContext *ctx) {
    JSRuntime *rt = ctx ? JS_GetRuntime(ctx) : nullptr;
    if (!rt) return;
    JSContext *pctx = nullptr;
    int guard = 0;
    while (guard++ < 128) {
        int r = JS_ExecutePendingJob(rt, &pctx);
        if (r <= 0) break;
    }
}

std::string jsonEscAriver(const std::string &s) {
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
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

struct AriverCallbackTask {
    std::string callbackId;
    int status = 0;
    std::string resultJson;
    std::vector<uint8_t> rawBuf;
    bool hasBuf = false;
};

struct AriverEventTask {
    std::string appId;
    std::string eventName;
    std::string payloadJson;
};

void dispatchAriverCallbackOnMain(void *opaque, int, char **) {
    std::unique_ptr<AriverCallbackTask> task(static_cast<AriverCallbackTask *>(opaque));
    if (!task) return;

    AriverPendingCb pending;
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        auto it = g_ariver_pending.find(task->callbackId);
        if (it != g_ariver_pending.end()) {
            pending = it->second;
            g_ariver_pending.erase(it);
            found = (pending.ctx != nullptr && g_ariver_contexts.find(pending.ctx) != g_ariver_contexts.end());
        }
    }
    if (!found || !pending.ctx) return;

    JSContext *ctx = pending.ctx;
    ScopedAriverLooper looperScope(ctx);
    JSValue parsed = JS_UNDEFINED;
    if (!task->resultJson.empty()) {
        parsed = JS_ParseJSON(ctx, task->resultJson.c_str(), task->resultJson.size(), "<ariver_cb>");
        if (JS_IsException(parsed)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            parsed = JS_NewStringLen(ctx, task->resultJson.c_str(), task->resultJson.size());
        }
    } else {
        parsed = JS_NewObject(ctx);
    }
    if (task->hasBuf) {
        if (!JS_IsObject(parsed)) {
            JSValue wrap = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, wrap, "result", parsed);
            parsed = wrap;
        }
        JSValue ab = JS_NewArrayBufferCopy(ctx, task->rawBuf.data(), task->rawBuf.size());
        JS_SetPropertyStr(ctx, parsed, "_bufferData", JS_DupValue(ctx, ab));
        JS_SetPropertyStr(ctx, parsed, "arrayBuffer", ab);
    }

    if (JS_IsFunction(ctx, pending.userCb)) {
        JSValue r = JS_Call(ctx, pending.userCb, JS_UNDEFINED, 1, &parsed);
        if (JS_IsException(r)) dumpQJSException(ctx);
        JS_FreeValue(ctx, r);
    }
    if (JS_IsFunction(ctx, pending.resolveFn)) {
        JSValue r = JS_Call(ctx, pending.resolveFn, JS_UNDEFINED, 1, &parsed);
        if (JS_IsException(r)) dumpQJSException(ctx);
        JS_FreeValue(ctx, r);
    }

    JS_FreeValue(ctx, parsed);
    JS_FreeValue(ctx, pending.userCb);
    JS_FreeValue(ctx, pending.resolveFn);
    drainAriverMicrotasks(ctx);
}

void dispatchAriverEventOnMain(void *opaque, int, char **) {
    std::unique_ptr<AriverEventTask> task(static_cast<AriverEventTask *>(opaque));
    if (!task || task->eventName.empty()) return;

    std::vector<std::pair<JSContext *, std::string>> ctxs;
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        ctxs.assign(g_ariver_contexts.begin(), g_ariver_contexts.end());
    }
    for (const auto &kv : ctxs) {
        JSContext *ctx = kv.first;
        if (!ctx) continue;
        if (!task->appId.empty() && kv.second != task->appId) continue;
        {
            std::lock_guard<std::mutex> lk(g_ariver_mutex);
            if (g_ariver_contexts.find(ctx) == g_ariver_contexts.end()) continue;
        }
        ScopedAriverLooper looperScope(ctx);
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue falconObj = JS_GetPropertyStr(ctx, global, "$falcon");
        if (JS_IsObject(falconObj)) {
            JSValue trig = JS_GetPropertyStr(ctx, falconObj, "trigger");
            if (JS_IsFunction(ctx, trig)) {
                JSValue evName = JS_NewStringLen(ctx, task->eventName.c_str(), task->eventName.size());
                JSValue payload = JS_UNDEFINED;
                if (!task->payloadJson.empty()) {
                    payload = JS_ParseJSON(ctx, task->payloadJson.c_str(), task->payloadJson.size(), "<ariver_ev>");
                    if (JS_IsException(payload)) {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                        payload = JS_NewStringLen(ctx, task->payloadJson.c_str(), task->payloadJson.size());
                    }
                }
                JSValue args[2] = {evName, payload};
                JSValue r = JS_Call(ctx, trig, falconObj, 2, args);
                if (JS_IsException(r)) dumpQJSException(ctx);
                JS_FreeValue(ctx, r);
                JS_FreeValue(ctx, evName);
                JS_FreeValue(ctx, payload);
            }
            JS_FreeValue(ctx, trig);
        }
        JS_FreeValue(ctx, falconObj);
        JS_FreeValue(ctx, global);
        drainAriverMicrotasks(ctx);
    }
}

JSValue js_ariver_invoke(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int, JSValue *funcData) {
    const char *modC = JS_ToCString(ctx, funcData[0]);
    std::string modName = modC ? modC : "custom";
    if (modC) JS_FreeCString(ctx, modC);

    const char *apiC = JS_ToCString(ctx, funcData[1]);
    std::string apiName = apiC ? apiC : "";
    if (apiC) JS_FreeCString(ctx, apiC);

    std::string curApp = JQuick::getAppid(ctx);
    ariver::iot::AriverJsapiHandlerFn handler = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        if (!curApp.empty()) {
            auto ait = g_ariver_app_modules.find(curApp);
            if (ait != g_ariver_app_modules.end()) {
                auto mit = ait->second.find(modName);
                if (mit != ait->second.end()) {
                    auto fit = mit->second.find(apiName);
                    if (fit != mit->second.end()) handler = fit->second;
                }
            }
        }
        if (!handler) {
            auto smit = g_ariver_sys_modules.find(modName);
            if (smit != g_ariver_sys_modules.end()) {
                auto fit = smit->second.find(apiName);
                if (fit != smit->second.end()) handler = fit->second;
            }
        }
    }
    if (!handler) return JS_UNDEFINED;

    std::string paramsJson = "{}";
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0]) && !JS_IsFunction(ctx, argv[0])) {
        if (JS_IsString(argv[0])) {
            const char *s = JS_ToCString(ctx, argv[0]);
            if (s) {
                paramsJson = s;
                JS_FreeCString(ctx, s);
            }
        } else {
            JSValue jstr = JS_JSONStringify(ctx, argv[0], JS_UNDEFINED, JS_UNDEFINED);
            if (JS_IsString(jstr)) {
                const char *s = JS_ToCString(ctx, jstr);
                if (s) {
                    paramsJson = s;
                    JS_FreeCString(ctx, s);
                }
            } else if (JS_IsException(jstr)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            JS_FreeValue(ctx, jstr);
        }
    }

    JSValue userCb = JS_UNDEFINED;
    if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
        userCb = JS_DupValue(ctx, argv[1]);
    } else if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        userCb = JS_DupValue(ctx, argv[0]);
    } else if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue scb = JS_GetPropertyStr(ctx, argv[0], "success");
        if (JS_IsFunction(ctx, scb)) {
            userCb = scb;
        } else {
            JS_FreeValue(ctx, scb);
            JSValue ccb = JS_GetPropertyStr(ctx, argv[0], "callback");
            if (JS_IsFunction(ctx, ccb)) userCb = ccb;
            else JS_FreeValue(ctx, ccb);
        }
    }

    JSValue resolvingFuncs[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = JS_NewPromiseCapability(ctx, resolvingFuncs);
    JS_FreeValue(ctx, resolvingFuncs[1]);

    std::string cbId = "ariver_cb_" + std::to_string(g_ariver_cb_seq.fetch_add(1, std::memory_order_relaxed));
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        g_ariver_contexts[ctx] = curApp;
        g_ariver_pending[cbId] = AriverPendingCb{
            ctx, curApp, modName + "." + apiName, jquick_get_current_time(), resolvingFuncs[0], userCb};
    }

    handler(cbId, paramsJson);
    return promise;
}

void collectAriverModuleApiNamesLocked(const std::string &curApp,
                                       const std::string &modName,
                                       std::vector<std::string> &outNames) {
    outNames.clear();
    std::map<std::string, bool> merged;
    auto smit = g_ariver_sys_modules.find(modName);
    if (smit != g_ariver_sys_modules.end()) {
        for (const auto &kv : smit->second) merged[kv.first] = true;
    }
    if (!curApp.empty()) {
        auto ait = g_ariver_app_modules.find(curApp);
        if (ait != g_ariver_app_modules.end()) {
            auto mit = ait->second.find(modName);
            if (mit != ait->second.end()) {
                for (const auto &kv : mit->second) merged[kv.first] = true;
            }
        }
    }
    outNames.reserve(merged.size());
    for (const auto &kv : merged) outNames.push_back(kv.first);
}

int initAriverCustomModule(JSContext *ctx, JSModuleDef *m) {
    JSAtom modAtom = JS_GetModuleName(ctx, m);
    const char *modC = JS_AtomToCString(ctx, modAtom);
    std::string modName = (modC && modC[0]) ? modC : "custom";
    if (modC) JS_FreeCString(ctx, modC);
    JS_FreeAtom(ctx, modAtom);

    std::vector<std::string> names;
    std::string curApp = JQuick::getAppid(ctx);
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        g_ariver_contexts[ctx] = curApp;
        collectAriverModuleApiNamesLocked(curApp, modName, names);
    }
    JSValue defObj = JS_NewObject(ctx);
    JSValue modVal = JS_NewStringLen(ctx, modName.c_str(), modName.size());
    for (const std::string &n : names) {
        JSValue nameVal = JS_NewStringLen(ctx, n.c_str(), n.size());
        JSValue fnData[2] = {modVal, nameVal};
        JSValue fn = JS_NewCFunctionData(ctx, js_ariver_invoke, 2, 0, 2, fnData);
        JS_FreeValue(ctx, nameVal);
        JS_SetPropertyStr(ctx, defObj, n.c_str(), JS_DupValue(ctx, fn));
        JS_SetModuleExport(ctx, m, n.c_str(), fn);
    }
    JS_FreeValue(ctx, modVal);
    JS_SetModuleExport(ctx, m, "default", defObj);
    return 0;
}

JSModuleDef *loadAriverCustomModule(JSContext *ctx, const char *moduleName) {
    std::string effMod = (moduleName && moduleName[0]) ? moduleName : "custom";
    std::string curApp = JQuick::getAppid(ctx);
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        collectAriverModuleApiNamesLocked(curApp, effMod, names);
    }
    if (names.empty()) return nullptr;
    JSModuleDef *m = JS_NewCModule(ctx, effMod.c_str(), initAriverCustomModule);
    if (!m) return nullptr;
    JS_AddModuleExport(ctx, m, "default");
    for (const std::string &n : names) {
        JS_AddModuleExport(ctx, m, n.c_str());
    }
    return m;
}

} // namespace

namespace JQuick {
void pruneAriverContext(JSContext *ctx) {
    if (!ctx) return;
    std::vector<AriverPendingCb> dropped;
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        g_ariver_contexts.erase(ctx);
        for (auto it = g_ariver_pending.begin(); it != g_ariver_pending.end(); ) {
            if (it->second.ctx == ctx) {
                dropped.push_back(it->second);
                it = g_ariver_pending.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto &p : dropped) {
        JS_FreeValue(ctx, p.userCb);
        JS_FreeValue(ctx, p.resolveFn);
    }
}

std::string exportAriverDiagJson() {
    const int64_t nowMs = jquick_get_current_time();
    std::lock_guard<std::mutex> lk(g_ariver_mutex);
    std::string out = "{\"modules\":[";
    bool firstMod = true;
    auto emitModList = [&](const std::string &scope, const std::map<std::string, AriverApiMap> &mods) {
        for (const auto &mkv : mods) {
            if (!firstMod) out += ",";
            firstMod = false;
            out += "{\"scope\":\"" + jsonEscAriver(scope) + "\",\"module\":\"" + jsonEscAriver(mkv.first) +
                   "\",\"apis\":[";
            bool firstApi = true;
            for (const auto &akv : mkv.second) {
                if (!firstApi) out += ",";
                firstApi = false;
                out += "\"" + jsonEscAriver(akv.first) + "\"";
            }
            out += "]}";
        }
    };
    emitModList("system", g_ariver_sys_modules);
    for (const auto &akv : g_ariver_app_modules) {
        emitModList(akv.first, akv.second);
    }
    out += "],\"contextCount\":" + std::to_string(g_ariver_contexts.size()) + ",\"pendingCallbacks\":[";
    bool firstCb = true;
    for (const auto &ckv : g_ariver_pending) {
        if (!firstCb) out += ",";
        firstCb = false;
        int64_t ageMs = (ckv.second.createdMs > 0) ? std::max<int64_t>(0, nowMs - ckv.second.createdMs) : 0;
        out += "{\"callbackId\":\"" + jsonEscAriver(ckv.first) +
               "\",\"appId\":\"" + jsonEscAriver(ckv.second.appId) +
               "\",\"api\":\"" + jsonEscAriver(ckv.second.fullApiName) +
               "\",\"ageMs\":" + std::to_string(ageMs) + "}";
    }
    out += "]}";
    return out;
}
} // namespace JQuick

namespace ariver {
namespace iot {

ExtensionProxy::ExtensionProxy() = default;

ExtensionProxy *ExtensionProxy::instance() {
    static ExtensionProxy sInst;
    return &sInst;
}

void ExtensionProxy::registerProxy(IExtensionProxy *proxy) {
    mDelegate = proxy;
}

void ExtensionProxy::registerJSApi(AriverJsapiHandlerFn fn, const std::string &apiName) {
    registerJSApi(fn, "custom", apiName);
}

void ExtensionProxy::registerJSApi(AriverJsapiHandlerFn fn, const std::string &moduleName, const std::string &apiName) {
    if (!fn || apiName.empty()) return;
    const std::string effMod = moduleName.empty() ? std::string("custom") : moduleName;
    std::string ownerApp;
    {
        std::lock_guard<std::mutex> mlk(g_falcon_mod_mutex);
        ownerApp = g_falcon_js_ctx;
    }
    {
        std::lock_guard<std::mutex> lk(g_ariver_mutex);
        if (ownerApp.empty()) {
            g_ariver_sys_modules[effMod][apiName] = fn;
        } else {
            g_ariver_app_modules[ownerApp][effMod][apiName] = fn;
        }
    }
    if (!JQuick::findCModuleLoader(effMod.c_str())) {
        ::registerCModuleLoader(effMod.c_str(), loadAriverCustomModule);
    }
}

void ExtensionProxy::postCallback(const std::string &callbackId, APIStatus status, const std::string &resultJson) {
    postCallback(callbackId, status, resultJson, nullptr, 0, false);
}

void ExtensionProxy::postCallback(const std::string &callbackId, APIStatus status, const std::string &resultJson,
                                  const char *buf, unsigned int len, bool freeBuf) {
    auto *task = new AriverCallbackTask();
    task->callbackId = callbackId;
    task->status = static_cast<int>(status);
    task->resultJson = resultJson;
    if (buf && len > 0) {
        task->rawBuf.assign(reinterpret_cast<const uint8_t *>(buf),
                            reinterpret_cast<const uint8_t *>(buf) + len);
        task->hasBuf = true;
    }
    if (freeBuf && buf) {
        std::free(const_cast<char *>(buf));
    }
    if (!falcon::QJSModuleExtension::singleton()->postMessage(dispatchAriverCallbackOnMain, task, 0, nullptr)) {
        delete task;
    }
}

void ExtensionProxy::sendCustomEvent(const std::string &eventName, const std::string &payloadJson) {
    sendCustomEvent(std::string(), eventName, payloadJson);
}

void ExtensionProxy::sendCustomEvent(const std::string &moduleName, const std::string &eventName, const std::string &payloadJson) {
    if (eventName.empty()) return;
    std::string fullEv = moduleName.empty() ? eventName : (moduleName + "." + eventName);
    auto *task = new AriverEventTask{std::string(), fullEv, payloadJson};
    if (!falcon::QJSModuleExtension::singleton()->postMessage(dispatchAriverEventOnMain, task, 0, nullptr)) {
        delete task;
    }
}

void ExtensionProxy::sendAppEvent(const std::string &appId, const std::string &eventName, const std::string &payloadJson) {
    sendAppEvent(appId, std::string(), eventName, payloadJson);
}

void ExtensionProxy::sendAppEvent(const std::string &appId, const std::string &moduleName,
                                  const std::string &eventName, const std::string &payloadJson) {
    if (eventName.empty()) return;
    std::string fullEv = moduleName.empty() ? eventName : (moduleName + "." + eventName);
    auto *task = new AriverEventTask{appId, fullEv, payloadJson};
    if (!falcon::QJSModuleExtension::singleton()->postMessage(dispatchAriverEventOnMain, task, 0, nullptr)) {
        delete task;
    }
}

ExtensionProxyBase *getJSApiExtensionProxy() {
    return ExtensionProxy::instance();
}

} // namespace iot
} // namespace ariver

ariver::iot::ExtensionProxyBase *getExtensionProxy() {
    return ariver::iot::ExtensionProxy::instance();
}

void jq_dump_error(JSContext *ctx) {
    dumpQJSException(ctx);
}

bool jq_eval_binary_with_exc(JSContext *ctx, const uint8_t *buf, unsigned long len) {
    if (!ctx || !buf || len == 0) return false;
    JSValue obj = JS_ReadObject(ctx, buf, len, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(obj)) {
        jq_dump_error(ctx);
        return false;
    }
    if (JS_VALUE_GET_TAG(obj) == JS_TAG_MODULE) {
        if (JS_ResolveModule(ctx, obj) < 0) {
            JS_FreeValue(ctx, obj);
            jq_dump_error(ctx);
            return false;
        }
    }
    JSValue res = JS_EvalFunction(ctx, obj);
    if (JS_IsException(res)) {
        JS_FreeValue(ctx, res);
        jq_dump_error(ctx);
        return false;
    }
    JS_FreeValue(ctx, res);
    return true;
}

JSValue jq_call_return(JSContext *ctx, JSValue fn, const std::vector<JSValue> &args, JSValue thisObj) {
    if (!ctx) return JS_UNDEFINED;
    JSValue *argv = args.empty() ? nullptr : const_cast<JSValue *>(args.data());
    JSValue ret = JS_Call(ctx, fn, thisObj, static_cast<int>(args.size()), argv);
    if (JS_IsException(ret)) {
        jq_dump_error(ctx);
    }
    return ret;
}

void jq_call_void(JSContext *ctx, JSValue fn, const std::vector<JSValue> &args, JSValue thisObj) {
    JSValue ret = jq_call_return(ctx, fn, args, thisObj);
    if (ctx) JS_FreeValue(ctx, ret);
}

JSValue jq_bind_obj_func(JSContext *ctx, JSValue obj, const std::string &name) {
    if (!ctx) return JS_UNDEFINED;
    JSValue fn = JS_GetPropertyStr(ctx, obj, name.c_str());
    if (!JS_IsFunction(ctx, fn)) {
        return fn;
    }
    JSValue bindFn = JS_GetPropertyStr(ctx, fn, "bind");
    JSValue bound = JS_UNDEFINED;
    if (JS_IsFunction(ctx, bindFn)) {
        bound = JS_Call(ctx, bindFn, fn, 1, &obj);
    }
    JS_FreeValue(ctx, bindFn);
    if (JS_IsUndefined(bound) || JS_IsException(bound)) {
        if (JS_IsException(bound)) JS_FreeValue(ctx, JS_GetException(ctx));
        return fn;
    }
    JS_FreeValue(ctx, fn);
    return bound;
}

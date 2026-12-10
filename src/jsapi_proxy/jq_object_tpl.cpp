// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace {

int64_t jqSteadyNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::atomic<int64_t> g_lastSetVolumeMs{0};
std::atomic<int32_t> g_lastSetVolumeVal{-1};
std::atomic<int64_t> g_lastSetBrightnessMs{0};

JSClassID g_jq_base_ref_class_id = 0;
JSClassID g_jq_base_obj_class_id = 0;
std::mutex g_tpl_rt_mutex;
std::unordered_map<const JQTemplate *, JSRuntime *> g_tpl_runtimes;

std::mutex g_async_pool_mutex;
std::map<std::string, JQuick::HandlerThread *> g_async_module_threads;

JQuick::sp<JQuick::Looper> getOrCreateModuleAsyncLooper(const std::string &modName) {
    std::string key = modName.empty() ? "default" : modName;
    std::lock_guard<std::mutex> lk(g_async_pool_mutex);
    auto it = g_async_module_threads.find(key);
    if (it != g_async_module_threads.end() && it->second) {
        return it->second->getLooper();
    }
    std::string thName = "JQ-" + key;
    if (thName.size() > 15) thName.resize(15);
    auto *ht = new JQuick::HandlerThread(thName, nullptr);
    ht->start();
    g_async_module_threads[key] = ht;
    return ht->getLooper();
}

static JQBaseRef *promoteWeakRef(JQuick::weakref_impl *w) {
    if (!w) return nullptr;
    jquick_atomic_inc(&w->mWeak);
    int32_t cur = jquick_atomic_acquire_load(&w->mStrong);
    while (cur > 0) {
        if (jquick_atomic_cas(cur, cur + 1, &w->mStrong)) {
            if (!w->mBase) {
                jquick_atomic_dec(&w->mStrong);
                w->deref_weak();
                return nullptr;
            }
            return static_cast<JQBaseRef *>(w->mBase);
        }
        cur = jquick_atomic_acquire_load(&w->mStrong);
    }
    w->deref_weak();
    return nullptr;
}

} // namespace

// ============================================================================
// JQAsyncCallbackInfo
// ============================================================================

JQAsyncCallbackInfo::JQAsyncCallbackInfo(const JQAsyncCallbackInfo &other)
    : mCallbackId(other.mCallbackId),
      mParamsJson(other.mParamsJson),
      mThisWeak(other.mThisWeak),
      mHolderWeak(other.mHolderWeak) {
    if (mThisWeak) jquick_atomic_inc(&mThisWeak->mWeak);
    if (mHolderWeak) jquick_atomic_inc(&mHolderWeak->mWeak);
}

JQAsyncCallbackInfo &JQAsyncCallbackInfo::operator=(const JQAsyncCallbackInfo &other) {
    if (this == &other) return *this;
    mCallbackId = other.mCallbackId;
    mParamsJson = other.mParamsJson;
    if (other.mThisWeak) jquick_atomic_inc(&other.mThisWeak->mWeak);
    if (mThisWeak) mThisWeak->deref_weak();
    mThisWeak = other.mThisWeak;
    if (other.mHolderWeak) jquick_atomic_inc(&other.mHolderWeak->mWeak);
    if (mHolderWeak) mHolderWeak->deref_weak();
    mHolderWeak = other.mHolderWeak;
    return *this;
}

JQAsyncCallbackInfo::~JQAsyncCallbackInfo() {
    if (mHolderWeak) {
        mHolderWeak->deref_weak();
        mHolderWeak = nullptr;
    }
    if (mThisWeak) {
        mThisWeak->deref_weak();
        mThisWeak = nullptr;
    }
}

void JQAsyncCallbackInfo::postCallbackJSON(const std::string &json) {
    if (!mThisWeak || mCallbackId == 0) return;
    JQBaseRef *promoted = promoteWeakRef(mThisWeak);
    if (!promoted) return;
    auto *baseObj = static_cast<JQBaseObject *>(promoted);
    JQuick::sp<JQuick::Handler> handler = baseObj->mHandler;
    uint32_t cbId = mCallbackId;

    class CallbackJsonTask : public JQuick::Task {
    public:
        JQuick::sp<JQBaseObject> target;
        uint32_t id;
        std::string payload;
        CallbackJsonTask(JQBaseObject *obj, uint32_t cb, std::string data)
            : target(obj), id(cb), payload(std::move(data)) {}
        void run() override {
            if (target.get()) {
                target->_OnCallbackJSON(id, payload);
            }
        }
    };

    if (handler.get()) {
        handler->postDelayed(new CallbackJsonTask(baseObj, cbId, json), 0, -1);
    }
    // Release strong ref acquired by promoteWeakRef()
    baseObj->decStrong();
}

// ============================================================================
// JQBaseRef
// ============================================================================

JQBaseRef::JQBaseRef()
    : mThreadId(jquick_thread_get_current()) {
    JQuick::sp<JQuick::Looper> lp = JQuick::Looper::myLooper();
    if (!lp.get()) {
        lp = JQuick::Looper::getMainLooper();
    }
    mHandler = JQuick::sp<JQuick::Handler>(new JQuick::Handler(lp));
}

JQBaseRef::~JQBaseRef() {
    if (mHandler.get()) {
        mHandler->removeTasksAndMessages();
    }
}

void JQBaseRef::__js_ref_gc_mark(JSRuntime *, JSValue, JS_MarkFunc *) {}

void JQBaseRef::__js_ref_finalizer(JSRuntime *, JSValue val) {
    if (!g_jq_base_ref_class_id) return;
    auto *ref = static_cast<JQBaseRef *>(JS_GetOpaque(val, g_jq_base_ref_class_id));
    if (!ref) return;
    JS_SetOpaque(val, nullptr);
    ref->decStrong();
}

int JQBaseRef::__js_init_ref_class(JSContext *ctx) {
    if (!g_jq_base_ref_class_id) {
        JS_NewClassID(&g_jq_base_ref_class_id);
    }
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_jq_base_ref_class_id)) {
        JSClassDef def{};
        def.class_name = "JQBaseRefClass";
        def.finalizer = JQBaseRef::__js_ref_finalizer;
        def.gc_mark = JQBaseRef::__js_ref_gc_mark;
        return JS_NewClass(rt, g_jq_base_ref_class_id, &def);
    }
    return 0;
}

JSValue JQBaseRef::NewRefObject(JSContext *ctx, JQBaseRef *ref) {
    if (!ctx || !ref) return JS_UNDEFINED;
    __js_init_ref_class(ctx);
    JSValue obj = JS_NewObjectClass(ctx, static_cast<int>(g_jq_base_ref_class_id));
    if (JS_IsException(obj)) return obj;
    ref->incStrong();
    JS_SetOpaque(obj, ref);
    return obj;
}

JQBaseRef *JQBaseRef::FromJSObject(JSValue val) {
    if (JS_VALUE_GET_TAG(val) != JS_TAG_OBJECT || !g_jq_base_ref_class_id) return nullptr;
    return static_cast<JQBaseRef *>(JS_GetOpaque(val, g_jq_base_ref_class_id));
}

// ============================================================================
// JQBaseObject
// ============================================================================

JQBaseObject::JQBaseObject(JSContext *ctx, JSValue jsObj)
    : JQBaseRef(),
      mCtx(ctx ? JS_DupContext(ctx) : nullptr),
      mJsObj(jsObj) {}

JQBaseObject::~JQBaseObject() {
    _on_js_detach();
}

void JQBaseObject::OnInit() {}
void JQBaseObject::OnCtor(JQFunctionCallbackInfo &) {}
void JQBaseObject::OnGCCollect() {}
void JQBaseObject::OnGCMark(JSRuntime *, JSValue, JS_MarkFunc *) {}

void JQBaseObject::_on_js_attach(JSContext *ctx, JSValue val) {
    JQuick::sp<JQBaseObject> keepAlive(this);
    if (mCtx) {
        if (!JS_IsUndefined(mJsObj) && JS_VALUE_GET_TAG(mJsObj) == JS_TAG_OBJECT &&
            g_jq_base_obj_class_id != 0 &&
            JS_GetOpaque(mJsObj, g_jq_base_obj_class_id) == this) {
            JS_SetOpaque(mJsObj, nullptr);
            this->decStrong();
        }
        __OnGCCollect();
        JS_FreeContext(mCtx);
        mCtx = nullptr;
        mJsObj = JS_UNDEFINED;
    }
    mCtx = ctx ? JS_DupContext(ctx) : nullptr;
    mJsObj = val;
    if (ctx) {
        JQuick::sp<JQuick::Looper> lp = JQuick::getJSLooper(ctx);
        if (!lp.get()) lp = JQuick::Looper::myLooper();
        if (!lp.get()) lp = JQuick::Looper::getMainLooper();
        if (lp.get() && (!mHandler.get() || mHandler->mLooper != lp.get())) {
            mHandler = JQuick::sp<JQuick::Handler>(new JQuick::Handler(lp));
        }
    }
    OnInit();
}

void JQBaseObject::__OnGCCollect() {
    if (mCtx) {
        for (auto &fn : mGCCollectHooks) {
            if (fn) fn(this, mCtx);
        }
        for (auto &kv : mSignalListeners) {
            for (auto &entry : kv.second) {
                JS_FreeValue(mCtx, entry.second);
            }
        }
        mSignalListeners.clear();
        for (auto &kv : mCallbacks) {
            JS_FreeValue(mCtx, kv.second);
        }
        mCallbacks.clear();
    } else {
        mSignalListeners.clear();
        mCallbacks.clear();
    }
}

void JQBaseObject::_on_js_detach() {
    __OnGCCollect();
    OnGCCollect();
    mGCCollectHooks.clear();
    mGCMarkHooks.clear();
    if (mCtx) {
        JS_FreeContext(mCtx);
        mCtx = nullptr;
    }
    mJsObj = JS_UNDEFINED;
}

void JQBaseObject::__OnGCMark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func) {
    for (auto &fn : mGCMarkHooks) {
        if (fn) fn(this, rt, val, mark_func);
    }
    for (auto &kv : mSignalListeners) {
        for (auto &entry : kv.second) {
            JS_MarkValue(rt, entry.second, mark_func);
        }
    }
    for (auto &kv : mCallbacks) {
        JS_MarkValue(rt, kv.second, mark_func);
    }
}

void JQBaseObject::_on_js_gc_mark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func) {
    if (mCtx && JS_GetRuntime(mCtx) == rt) {
        QJS_MarkContext(rt, mCtx, mark_func);
    }
    __OnGCMark(rt, val, mark_func);
    OnGCMark(rt, val, mark_func);
}

void JQBaseObject::hookGCCollect(std::function<void(JQBaseObject *, JSContext *)> fn) {
    if (fn) mGCCollectHooks.push_back(std::move(fn));
}

void JQBaseObject::hookGCMark(std::function<void(JQBaseObject *, JSRuntime *, JSValue, JS_MarkFunc *)> fn) {
    if (fn) mGCMarkHooks.push_back(std::move(fn));
}

uint32_t JQBaseObject::_AddCallback(JSContext *ctx, JSValue cb) {
    uint32_t id = ++mNextCallbackId;
    mCallbacks[id] = JS_DupValue(ctx, cb);
    return id;
}

void JQBaseObject::_OnCallbackJSON(uint32_t callbackId, const std::string &json) {
    if (!mCtx || JS_IsUndefined(mJsObj)) return;
    if (JQuick::isJsapiRecordActive()) {
        JQuick::recordJsapiAsyncCallback(mCtx, callbackId, json);
    }
    auto it = mCallbacks.find(callbackId);
    if (it == mCallbacks.end()) return;

    JSValue cbFn = JS_DupValue(mCtx, it->second);
    JS_FreeValue(mCtx, it->second);
    mCallbacks.erase(it);

    JSContext *ctx = JS_DupContext(mCtx);
    if (json.empty()) {
        JSValue ret = JS_Call(ctx, cbFn, JS_UNDEFINED, 0, nullptr);
        if (JS_IsException(ret)) {
            jq_dump_error(ctx);
        }
        JS_FreeValue(ctx, ret);
    } else {
        JSValue parsed = JS_ParseJSON(ctx, json.c_str(), json.size(), "_OnCallbackJSON.res");
        if (JS_IsException(parsed)) {
            jq_dump_error(ctx);
        } else {
            JSValue ret = JS_Call(ctx, cbFn, JS_UNDEFINED, 1, &parsed);
            if (JS_IsException(ret)) {
                jq_dump_error(ctx);
            }
            JS_FreeValue(ctx, ret);
            JS_FreeValue(ctx, parsed);
        }
    }
    JS_FreeValue(ctx, cbFn);
    JS_FreeContext(ctx);
}

void JQBaseObject::__js_object_finalizer(JSRuntime *, JSValue val) {
    if (!g_jq_base_obj_class_id) return;
    auto *obj = static_cast<JQBaseObject *>(JS_GetOpaque(val, g_jq_base_obj_class_id));
    if (!obj) return;
    obj->_on_js_detach();
    JS_SetOpaque(val, nullptr);
    obj->decStrong();
}

void JQBaseObject::__js_object_gc_mark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func) {
    if (!g_jq_base_obj_class_id) return;
    auto *obj = static_cast<JQBaseObject *>(JS_GetOpaque(val, g_jq_base_obj_class_id));
    if (obj) obj->_on_js_gc_mark(rt, val, mark_func);
}

int JQBaseObject::__js_init_object_class(JSContext *ctx) {
    if (!g_jq_base_obj_class_id) {
        JS_NewClassID(&g_jq_base_obj_class_id);
    }
    JSRuntime *rt = JS_GetRuntime(ctx);
    if (!JS_IsRegisteredClass(rt, g_jq_base_obj_class_id)) {
        JSClassDef def{};
        def.class_name = "JQBaseObjectClass";
        def.finalizer = JQBaseObject::__js_object_finalizer;
        def.gc_mark = JQBaseObject::__js_object_gc_mark;
        return JS_NewClass(rt, g_jq_base_obj_class_id, &def);
    }
    return 0;
}

JSValue JQBaseObject::NewObject(JSContext *ctx, JQBaseObject *obj) {
    if (!ctx || !obj) return JS_UNDEFINED;
    __js_init_object_class(ctx);
    JSValue jsObj = JS_NewObjectClass(ctx, static_cast<int>(g_jq_base_obj_class_id));
    if (JS_IsException(jsObj)) return jsObj;
    obj->incStrong();
    JS_SetOpaque(jsObj, obj);
    obj->_on_js_attach(ctx, jsObj);
    return jsObj;
}

JQBaseObject *JQBaseObject::FromJSObject(JSValue val) {
    if (JS_VALUE_GET_TAG(val) != JS_TAG_OBJECT || !g_jq_base_obj_class_id) return nullptr;
    return static_cast<JQBaseObject *>(JS_GetOpaque(val, g_jq_base_obj_class_id));
}

JSValue JQBaseObject::_SignalSubscribe(JSContext *ctx, JSValueConst, int argc,
                                       JSValueConst *argv, int magic, JSValue *func_data) {
    auto *ref = JQBaseRef::FromJSObject(func_data[1]);
    auto *cppObj = static_cast<JQBaseObject *>(ref);
    if (!cppObj) return JS_ThrowInternalError(ctx, "no cppObj to be subscribed");
    if (argc <= 0 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "arg 1 must be function");
    }
    int token = static_cast<int>(++cppObj->mNextCallbackId);
    cppObj->mSignalListeners[static_cast<uint32_t>(magic)].emplace_back(token, JS_DupValue(ctx, argv[0]));
    if (JQuick::isJsapiRecordActive()) {
        auto *tpl = static_cast<JQObjectTemplate *>(JQBaseRef::FromJSObject(func_data[0]));
        const char *sigName = JS_AtomToCString(ctx, static_cast<JSAtom>(magic));
        if (sigName) {
            JQuick::recordJsapiSignalEvent(
                ctx, "signal_sub", tpl ? tpl->mModuleName.c_str() : "", sigName, 0, nullptr);
            JS_FreeCString(ctx, sigName);
        }
    }
    return JS_NewInt32(ctx, token);
}

JSValue JQBaseObject::_SignalUnsubscribe(JSContext *ctx, JSValueConst, int argc,
                                         JSValueConst *argv, int magic, JSValue *func_data) {
    auto *ref = JQBaseRef::FromJSObject(func_data[1]);
    auto *cppObj = static_cast<JQBaseObject *>(ref);
    if (!cppObj) return JS_ThrowInternalError(ctx, "no cppObj to be unsubscribed");
    auto it = cppObj->mSignalListeners.find(static_cast<uint32_t>(magic));
    if (it == cppObj->mSignalListeners.end()) return JS_UNDEFINED;

    auto &vec = it->second;
    if (argc <= 0 || JS_IsUndefined(argv[0])) {
        for (auto &entry : vec) JS_FreeValue(ctx, entry.second);
        vec.clear();
        return JS_UNDEFINED;
    }
    if (JS_IsNumber(argv[0])) {
        int32_t token = 0;
        JS_ToInt32(ctx, &token, argv[0]);
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (vit->first == token) {
                JS_FreeValue(ctx, vit->second);
                vec.erase(vit);
                break;
            }
        }
    } else if (JS_IsFunction(ctx, argv[0])) {
        void *targetPtr = JS_VALUE_GET_PTR(argv[0]);
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (JS_VALUE_GET_PTR(vit->second) == targetPtr) {
                JS_FreeValue(ctx, vit->second);
                vec.erase(vit);
                break;
            }
        }
    }
    return JS_UNDEFINED;
}

void JQBaseObject::_SignalDoPublish(JQBaseObject *obj, unsigned int prop,
                                    JSContext *ctx, std::vector<JSValue> &args) {
    if (!obj || !ctx) return;
    if (JQuick::isSliderEchoSuppressionEnabled()) {
        const char *sigName = JS_AtomToCString(ctx, static_cast<JSAtom>(prop));
        if (sigName) {
            if (std::strcmp(sigName, "callBackVolumeValue") == 0) {
                if (JQuick::isContextDraggingSeekbar(ctx)) {
                    JS_FreeCString(ctx, sigName);
                    return;
                }
                int64_t setMs = g_lastSetVolumeMs.load(std::memory_order_relaxed);
                int32_t targetV = g_lastSetVolumeVal.load(std::memory_order_relaxed);
                if (setMs > 0 && (jqSteadyNowMs() - setMs) < 600 && !args.empty()) {
                    int32_t cbV = -1;
                    if (JS_ToInt32(ctx, &cbV, args[0]) == 0 &&
                        cbV >= 0 && targetV >= 0 && std::abs(cbV - targetV) > 1) {
                        JS_FreeCString(ctx, sigName);
                        return;
                    }
                }
            } else if (std::strcmp(sigName, "brightnessChanged") == 0) {
                int64_t setMs = g_lastSetBrightnessMs.load(std::memory_order_relaxed);
                if (JQuick::isContextDraggingSeekbar(ctx) ||
                    (setMs > 0 && (jqSteadyNowMs() - setMs) < 350)) {
                    JS_FreeCString(ctx, sigName);
                    return;
                }
            }
            JS_FreeCString(ctx, sigName);
        }
    }
    if (JQuick::isJsapiRecordActive()) {
        const char *sigName = JS_AtomToCString(ctx, static_cast<JSAtom>(prop));
        if (sigName) {
            JQuick::recordJsapiSignalEvent(
                ctx, "signal_pub", "", sigName,
                static_cast<int>(args.size()),
                args.empty() ? nullptr : args.data());
            JS_FreeCString(ctx, sigName);
        }
    }
    JSContext *dupCtx = JS_DupContext(ctx);
    obj->incStrong();

    auto it = obj->mSignalListeners.find(prop);
    if (it != obj->mSignalListeners.end() && !it->second.empty()) {
        auto snapshot = it->second;
        for (auto &entry : snapshot) {
            JS_DupValue(dupCtx, entry.second);
        }
        JSValue *argv = args.empty() ? nullptr : args.data();
        int argc = static_cast<int>(args.size());
        for (auto &entry : snapshot) {
            JSValue ret = JS_Call(dupCtx, entry.second, JS_UNDEFINED, argc, argv);
            if (JS_IsException(ret)) {
                jq_dump_error(dupCtx);
            }
            JS_FreeValue(dupCtx, ret);
            JS_FreeValue(dupCtx, entry.second);
        }
    }

    obj->decStrong();
    JS_FreeContext(dupCtx);
}

// ============================================================================
// JQTemplate & JQObjectProperty
// ============================================================================

JQTemplate::JQTemplate(JSContext *ctx)
    : JQBaseObject(nullptr, JS_UNDEFINED), mTplCtx(ctx) {
    if (ctx) {
        std::lock_guard<std::mutex> lk(g_tpl_rt_mutex);
        g_tpl_runtimes[this] = JS_GetRuntime(ctx);
    }
}

JQTemplate::~JQTemplate() {
    std::lock_guard<std::mutex> lk(g_tpl_rt_mutex);
    g_tpl_runtimes.erase(this);
}

JQObjectProperty::JQObjectProperty() = default;

JQObjectProperty::JQObjectProperty(const JQObjectProperty &other)
    : type(other.type),
      c_getter(other.c_getter),
      tpl_getter(other.tpl_getter),
      c_setter(other.c_setter),
      tpl_setter(other.tpl_setter),
      fn_getter(other.fn_getter),
      fn_setter(other.fn_setter),
      flags(other.flags),
      u(other.u),
      obj_tpl(other.obj_tpl),
      str_val(other.str_val),
      fn_signal_binder(other.fn_signal_binder),
      fn_prop_sig_setter(other.fn_prop_sig_setter),
      fn_prop_sig_getter(other.fn_prop_sig_getter),
      fn_async(other.fn_async) {}

JQObjectProperty::~JQObjectProperty() = default;

// ============================================================================
// JQObjectTemplate
// ============================================================================

JQObjectTemplate::JQObjectTemplate(JSContext *ctx) : JQTemplate(ctx) {}

JQObjectTemplate::~JQObjectTemplate() {
    JSRuntime *rt = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_tpl_rt_mutex);
        auto it = g_tpl_runtimes.find(this);
        if (it != g_tpl_runtimes.end()) {
            rt = it->second;
        }
    }
    if (rt && QJS_IsLiveRuntime(rt) && !mProperties.empty()) {
        if (JQuick::is_main_jsthread(rt) || !JQuick::getJSLooper(rt).get()) {
            for (auto &kv : mProperties) {
                JS_FreeAtomRT(rt, kv.first);
            }
        } else {
            std::vector<uint32_t> atoms;
            atoms.reserve(mProperties.size());
            for (const auto &kv : mProperties) {
                atoms.push_back(kv.first);
            }
            class FreeAtomsTask : public JQuick::Task {
            public:
                JSRuntime *rt;
                std::vector<uint32_t> atoms;
                FreeAtomsTask(JSRuntime *r, std::vector<uint32_t> a)
                    : rt(r), atoms(std::move(a)) {}
                void run() override {
                    if (!QJS_IsLiveRuntime(rt)) return;
                    for (uint32_t a : atoms) {
                        JS_FreeAtomRT(rt, a);
                    }
                }
            };
            if (auto lp = JQuick::getJSLooper(rt); lp.get()) {
                auto *task = new FreeAtomsTask(rt, std::move(atoms));
                if (!lp->enqueueIfRunning(task, jquick_get_current_time(), 0)) {
                    delete task;
                }
            }
        }
    }
    mProperties.clear();
}

JQuick::sp<JQObjectTemplate> JQObjectTemplate::New(JSContext *ctx) {
    return JQuick::sp<JQObjectTemplate>(new JQObjectTemplate(ctx));
}

JQObjectProperty *JQObjectTemplate::_setProperty(unsigned int prop, const JQObjectProperty &val) {
    auto existing = mProperties.find(prop);
    if (existing != mProperties.end()) {
        existing->second = val;
        return &existing->second;
    }
    JSAtom dup = mTplCtx ? JS_DupAtom(mTplCtx, prop) : prop;
    auto res = mProperties.emplace(dup, val);
    return &res.first->second;
}

void JQObjectTemplate::_Set(const char *name,
                            std::function<void(JQFunctionCallbackInfo &)> fn,
                            int flags) {
    if (!mTplCtx || !name) return;
    JSAtom atom = JS_NewAtom(mTplCtx, name);
    JQObjectProperty prop;
    prop.type = JQObjectProperty::PROP_FN_CB;
    prop.fn_getter = std::move(fn);
    prop.flags = flags;
    _setProperty(atom, prop);
    JS_FreeAtom(mTplCtx, atom);
}

void JQObjectTemplate::_Set(unsigned int prop,
                            std::function<void(JQFunctionCallbackInfo &)> fn,
                            int flags) {
    if (!mTplCtx) return;
    const char *s = JS_AtomToCString(mTplCtx, prop);
    if (!s) return;
    _Set(s, std::move(fn), flags);
    JS_FreeCString(mTplCtx, s);
}

JQObjectProperty *JQObjectTemplate::_SetAsync(const char *name,
                                              std::function<void(JQAsyncCallbackInfo &)> fn,
                                              int flags) {
    if (!mTplCtx || !name) return nullptr;
    JSAtom atom = JS_NewAtom(mTplCtx, name);
    JQObjectProperty prop;
    prop.type = JQObjectProperty::PROP_ASYNC;
    prop.fn_async = std::move(fn);
    prop.flags = flags;
    JQObjectProperty *ret = _setProperty(atom, prop);
    JS_FreeAtom(mTplCtx, atom);
    return ret;
}

JQObjectProperty *JQObjectTemplate::_SetAsync(unsigned int prop,
                                              std::function<void(JQAsyncCallbackInfo &)> fn,
                                              int flags) {
    if (!mTplCtx) return nullptr;
    const char *s = JS_AtomToCString(mTplCtx, prop);
    if (!s) return nullptr;
    JQObjectProperty *ret = _SetAsync(s, std::move(fn), flags);
    JS_FreeCString(mTplCtx, s);
    return ret;
}

void JQObjectTemplate::SetAccessor(unsigned int prop,
                                   std::function<void(JQFunctionCallbackInfo &)> getter,
                                   std::function<void(JQFunctionCallbackInfo &)> setter,
                                   int flags) {
    JQObjectProperty p;
    p.type = JQObjectProperty::PROP_FN_GETSET;
    p.fn_getter = std::move(getter);
    p.fn_setter = std::move(setter);
    p.flags = flags;
    _setProperty(prop, p);
}

bool JQObjectTemplate::_hasAsyncProperty() const {
    for (const auto &kv : mProperties) {
        if (kv.second.type == JQObjectProperty::PROP_ASYNC) return true;
    }
    return false;
}

JSValue JQObjectTemplate::FuncCaller(JSContext *ctx, JSValueConst this_val, int argc,
                                     JSValueConst *argv, int magic, JSValue *func_data) {
    return Caller(ctx, this_val, argc, argv, magic, 0, func_data);
}

JSValue JQObjectTemplate::GetterCaller(JSContext *ctx, JSValueConst this_val, int argc,
                                       JSValueConst *argv, int magic, JSValue *func_data) {
    return Caller(ctx, this_val, argc, argv, magic, 0, func_data);
}

JSValue JQObjectTemplate::SetterCaller(JSContext *ctx, JSValueConst this_val, int argc,
                                       JSValueConst *argv, int magic, JSValue *func_data) {
    return Caller(ctx, this_val, argc, argv, magic, 1, func_data);
}

JSValue JQObjectTemplate::Caller(JSContext *ctx, JSValueConst this_val, int argc,
                                 JSValueConst *argv, int propAtom, int isSetter,
                                 JSValue *func_data) {
    auto *tplRef = JQBaseRef::FromJSObject(func_data[0]);
    auto *tpl = static_cast<JQObjectTemplate *>(tplRef);
    if (!tpl) {
        return JS_ThrowInternalError(ctx, "cannot get JQObjectTemplate");
    }
    auto it = tpl->mProperties.find(static_cast<uint32_t>(propAtom));
    if (it == tpl->mProperties.end()) {
        return JS_ThrowInternalError(ctx, "cannot get JQObjectTemplate property");
    }
    const JQObjectProperty &prop = it->second;

    JQFunctionCallbackInfo info;
    info.mCtx = ctx;
    info.mArgc = argc;
    info.mArgv = const_cast<JSValue *>(argv);
    info.mThisVal = this_val;
    info.mHolderVal = func_data[1];
    info.mNewTarget = this_val;
    info.mIsConstructorCall = false;
    info.mReturnValue = JQReturnValue(ctx);

    const bool suppressEcho = JQuick::isSliderEchoSuppressionEnabled();
    const auto startEditHook = JQuick::getStartTextEditHook();
    const auto closeEditHook = JQuick::getCloseTextEditHook();
    if (!isSetter && (suppressEcho || startEditHook || closeEditHook) &&
        (prop.type == JQObjectProperty::PROP_FN_CB ||
         prop.type == JQObjectProperty::PROP_CFUNC)) {
        const char *propName = JS_AtomToCString(ctx, static_cast<JSAtom>(propAtom));
        bool isStartTextEdit = (startEditHook && propName && std::strcmp(propName, "startTextEdit") == 0);
        bool isCloseTextEdit = (closeEditHook && propName && std::strcmp(propName, "closeTextEdit") == 0);
        bool isSetVolume = (suppressEcho && propName && std::strcmp(propName, "setVolume") == 0);
        bool isSetBrightness = (suppressEcho && propName && std::strcmp(propName, "setBrightness") == 0);
        if (propName) JS_FreeCString(ctx, propName);

        if (isSetVolume && argc > 0) {
            int32_t v = -1;
            if (JS_ToInt32(ctx, &v, argv[0]) == 0) {
                g_lastSetVolumeVal.store(v, std::memory_order_relaxed);
                g_lastSetVolumeMs.store(jqSteadyNowMs(), std::memory_order_relaxed);
            }
        } else if (isSetBrightness && argc > 0) {
            g_lastSetBrightnessMs.store(jqSteadyNowMs(), std::memory_order_relaxed);
        } else if (isStartTextEdit) {
            {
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
                            opts = JS_ParseJSON(ctx, s, std::strlen(s), "<stock_ime_opts>");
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

                static std::atomic<uint64_t> sTextEditSeq{1};
                char uuidBuf[40];
                std::snprintf(uuidBuf, sizeof(uuidBuf), "a56a98a0-0000-4000-8000-%012llx",
                              static_cast<unsigned long long>(sTextEditSeq.fetch_add(1)));
                std::string uuid(uuidBuf);

                JQBaseObject *cppObj = JQBaseObject::FromJSObject(this_val);
                if (!cppObj) {
                    cppObj = static_cast<JQBaseObject *>(JQBaseRef::FromJSObject(func_data[1]));
                }
                std::shared_ptr<JQuick::weakref_impl> weakTarget;
                if (cppObj && cppObj->mRefs) {
                    jquick_atomic_inc(&cppObj->mRefs->mWeak);
                    weakTarget = std::shared_ptr<JQuick::weakref_impl>(
                        cppObj->mRefs, [](JQuick::weakref_impl *r) {
                            if (r) r->deref_weak();
                        });
                }

                if (startEditHook(ctx, uuid, initText, placeholder, maxLen, initialPage,
                              [weakTarget](const std::string &id,
                                           const std::string &jsonPayload) {
                                  if (!weakTarget) return;
                                  JQBaseRef *ref = promoteWeakRef(weakTarget.get());
                                  if (!ref) return;
                                  auto *targetObj = static_cast<JQBaseObject *>(ref);
                                  JSContext *targetCtx = targetObj->mCtx;
                                  if (targetCtx && !JS_IsUndefined(targetObj->mJsObj)) {
                                      JSAtom sigAtom = JS_NewAtom(targetCtx, "textEditFinished");
                                      std::vector<JSValue> sigArgs = {
                                          JS_NewString(targetCtx, id.c_str()),
                                          JS_NewString(targetCtx, jsonPayload.c_str())
                                      };
                                      JQBaseObject::_SignalDoPublish(
                                          targetObj, sigAtom, targetCtx, sigArgs);
                                      JS_FreeValue(targetCtx, sigArgs[0]);
                                      JS_FreeValue(targetCtx, sigArgs[1]);
                                      JS_FreeAtom(targetCtx, sigAtom);
                                  }
                                  ref->decStrong();
                              })) {
                    return JS_NewString(ctx, uuid.c_str());
                }
            }
        } else if (isCloseTextEdit) {
            std::string uuid;
            if (argc > 0 && JS_IsString(argv[0])) {
                const char *s = JS_ToCString(ctx, argv[0]);
                if (s) { uuid = s; JS_FreeCString(ctx, s); }
            }
            if (closeEditHook(ctx, uuid)) {
                return JS_TRUE;
            }
        }
    }

    const bool traceActive = JQuick::isJsapiTraceActive();
    const char *tracePropName = traceActive ? JS_AtomToCString(ctx, static_cast<JSAtom>(propAtom)) : nullptr;
    struct TracePropNameGuard {
        JSContext *c;
        const char *s;
        ~TracePropNameGuard() { if (s) JS_FreeCString(c, s); }
    } traceGuard{ctx, tracePropName};

    auto runSyncWithTrace = [&](auto &&invokeFn) -> JSValue {
        if (traceActive && !isSetter && tracePropName && JQuick::isJsapiReplayActive()) {
            JSValue replayed = JS_UNDEFINED;
            if (JQuick::tryReplayJsapiSyncCall(ctx, tpl->mModuleName.c_str(), tracePropName,
                                               argc, argv, replayed)) {
                if (JQuick::isJsapiRecordActive()) {
                    JQuick::recordJsapiSyncCall(ctx, tpl->mModuleName.c_str(), tracePropName,
                                                false, argc, argv, replayed);
                }
                return replayed;
            }
        }
        JSValue ret = invokeFn();
        if (traceActive && tracePropName && JQuick::isJsapiRecordActive() && !JS_IsException(ret)) {
            JQuick::recordJsapiSyncCall(ctx, tpl->mModuleName.c_str(), tracePropName,
                                        isSetter != 0, argc, argv, ret);
        }
        return ret;
    };

    switch (prop.type) {
        case JQObjectProperty::PROP_CFUNC_GETSET: {
            return runSyncWithTrace([&]() -> JSValue {
                JSCFunction *fn = isSetter ? prop.c_setter : prop.c_getter;
                return fn ? fn(ctx, this_val, argc, argv) : JS_UNDEFINED;
            });
        }
        case JQObjectProperty::PROP_CFUNC: {
            return runSyncWithTrace([&]() -> JSValue {
                return prop.c_getter ? prop.c_getter(ctx, this_val, argc, argv) : JS_UNDEFINED;
            });
        }
        case JQObjectProperty::PROP_FN_GETSET: {
            return runSyncWithTrace([&]() -> JSValue {
                const auto &fn = isSetter ? prop.fn_setter : prop.fn_getter;
                if (fn) fn(info);
                return info.mReturnValue.Get();
            });
        }
        case JQObjectProperty::PROP_FN_CB: {
            return runSyncWithTrace([&]() -> JSValue {
                if (prop.fn_getter) prop.fn_getter(info);
                return info.mReturnValue.Get();
            });
        }
        case JQObjectProperty::PROP_PROP_SIGNAL: {
            return runSyncWithTrace([&]() -> JSValue {
                const auto &fn = isSetter ? prop.fn_prop_sig_setter : prop.fn_prop_sig_getter;
                if (fn) fn(info);
                return info.mReturnValue.Get();
            });
        }
        case JQObjectProperty::PROP_ASYNC: {
            JQAsyncCallbackInfo asyncInfo;
            JQBaseObject *cppObj = JQBaseObject::FromJSObject(this_val);
            if (!cppObj) {
                cppObj = static_cast<JQBaseObject *>(JQBaseRef::FromJSObject(func_data[1]));
            }
            JQBaseRef *holderRef = JQBaseRef::FromJSObject(func_data[1]);

            if (argc > 0) {
                JSValue jsonStrVal = JS_JSONStringify(ctx, argv[0], JS_UNDEFINED, JS_UNDEFINED);
                if (JS_IsException(jsonStrVal)) {
                    return jsonStrVal;
                }
                const char *cstr = JS_ToCString(ctx, jsonStrVal);
                if (cstr) {
                    asyncInfo.mParamsJson = cstr;
                    JS_FreeCString(ctx, cstr);
                } else {
                    asyncInfo.mParamsJson = "{}";
                }
                JS_FreeValue(ctx, jsonStrVal);
            } else {
                asyncInfo.mParamsJson = "{}";
            }

            if (argc > 1 && cppObj && JS_IsFunction(ctx, argv[1])) {
                asyncInfo.mCallbackId = cppObj->_AddCallback(ctx, argv[1]);
            } else {
                asyncInfo.mCallbackId = 0;
            }

            if (cppObj && cppObj->mRefs) {
                asyncInfo.mThisWeak = cppObj->mRefs;
                jquick_atomic_inc(&asyncInfo.mThisWeak->mWeak);
            }
            if (holderRef && holderRef->mRefs) {
                asyncInfo.mHolderWeak = holderRef->mRefs;
                jquick_atomic_inc(&asyncInfo.mHolderWeak->mWeak);
            }

            if (traceActive && tracePropName) {
                if (JQuick::isJsapiRecordActive()) {
                    JQuick::recordJsapiAsyncCall(ctx, tpl->mModuleName.c_str(), tracePropName,
                                                 asyncInfo.mCallbackId, asyncInfo.mParamsJson);
                }
                if (JQuick::isJsapiReplayActive()) {
                    std::string replayPayload;
                    if (JQuick::tryReplayJsapiAsyncCall(tpl->mModuleName.c_str(), tracePropName, replayPayload)) {
                        asyncInfo.postCallbackJSON(replayPayload);
                        return JS_UNDEFINED;
                    }
                }
            }

            auto asyncFn = prop.fn_async;
            if (asyncFn) {
                class AsyncInvokeTask : public JQuick::Task {
                public:
                    std::function<void(JQAsyncCallbackInfo &)> fn;
                    JQAsyncCallbackInfo info;
                    AsyncInvokeTask(std::function<void(JQAsyncCallbackInfo &)> f,
                                    const JQAsyncCallbackInfo &i)
                        : fn(std::move(f)), info(i) {}
                    void run() override {
                        if (fn) fn(info);
                    }
                };
                JQuick::sp<JQuick::Looper> lp = getOrCreateModuleAsyncLooper(tpl->mModuleName);
                if (lp.get()) {
                    lp->enqueueAt(new AsyncInvokeTask(std::move(asyncFn), asyncInfo), 0, 0);
                } else {
                    asyncFn(asyncInfo);
                }
            }
            return JS_UNDEFINED;
        }
        default:
            return JS_UNDEFINED;
    }
}

void JQObjectTemplate::injectProperties(JSValue targetObj, int dataLen,
                                        JSValue *dataArr, JQBaseObject *cppObj) {
    if (!mTplCtx) return;
    JSContext *ctx = mTplCtx;
    for (auto &kv : mProperties) {
        JSAtom atom = kv.first;
        JQObjectProperty &p = kv.second;
        switch (p.type) {
            case JQObjectProperty::PROP_CFUNC_GETSET:
            case JQObjectProperty::PROP_FN_GETSET: {
                JSValue getter = JS_NewCFunctionData(ctx, GetterCaller, 0, static_cast<int>(atom), dataLen, dataArr);
                JSValue setter = JS_NewCFunctionData(ctx, SetterCaller, 1, static_cast<int>(atom), dataLen, dataArr);
                JS_DefinePropertyGetSet(ctx, targetObj, atom, getter, setter, p.flags);
                break;
            }
            case JQObjectProperty::PROP_TPL_GETSET: {
                JSValue getter = p.tpl_getter.get() ? p.tpl_getter->GetFunction() : JS_UNDEFINED;
                JSValue setter = p.tpl_setter.get() ? p.tpl_setter->GetFunction() : JS_UNDEFINED;
                JS_DefinePropertyGetSet(ctx, targetObj, atom, getter, setter, p.flags);
                break;
            }
            case JQObjectProperty::PROP_CFUNC:
            case JQObjectProperty::PROP_FN_CB:
            case JQObjectProperty::PROP_ASYNC: {
                JSValue fn = JS_NewCFunctionData(ctx, FuncCaller, 0, static_cast<int>(atom), dataLen, dataArr);
                JS_DefinePropertyValue(ctx, targetObj, atom, fn, p.flags);
                break;
            }
            case JQObjectProperty::PROP_FUNC_TPL: {
                JSValue fn = p.tpl_getter.get() ? p.tpl_getter->GetFunction() : JS_UNDEFINED;
                JS_DefinePropertyValue(ctx, targetObj, atom, fn, p.flags);
                break;
            }
            case JQObjectProperty::PROP_OBJ_TPL: {
                JSValue inst = p.obj_tpl.get() ? p.obj_tpl->NewInstance(false) : JS_NewObject(ctx);
                JS_DefinePropertyValue(ctx, targetObj, atom, inst, p.flags);
                break;
            }
            case JQObjectProperty::PROP_BOOL: {
                JS_DefinePropertyValue(ctx, targetObj, atom, JS_NewBool(ctx, p.u.val_bool ? 1 : 0), p.flags);
                break;
            }
            case JQObjectProperty::PROP_INT32: {
                JS_DefinePropertyValue(ctx, targetObj, atom, JS_NewInt32(ctx, p.u.val_i32), p.flags);
                break;
            }
            case JQObjectProperty::PROP_UINT32: {
                JS_DefinePropertyValue(ctx, targetObj, atom, JS_NewUint32(ctx, p.u.val_u32), p.flags);
                break;
            }
            case JQObjectProperty::PROP_FLOAT64: {
                JS_DefinePropertyValue(ctx, targetObj, atom, JS_NewFloat64(ctx, p.u.val_f64), p.flags);
                break;
            }
            case JQObjectProperty::PROP_STRING: {
                JS_DefinePropertyValue(ctx, targetObj, atom,
                                       JS_NewStringLen(ctx, p.str_val.data(), p.str_val.size()),
                                       p.flags);
                break;
            }
            case JQObjectProperty::PROP_SIGNAL: {
                if (cppObj && p.fn_signal_binder) {
                    p.fn_signal_binder(cppObj, atom);
                }
                JSValue sigObj = JS_NewObject(ctx);
                JSValue onFn = JS_NewCFunctionData(ctx, JQBaseObject::_SignalSubscribe, 1,
                                                   static_cast<int>(atom), dataLen, dataArr);
                JSValue offFn = JS_NewCFunctionData(ctx, JQBaseObject::_SignalUnsubscribe, 1,
                                                    static_cast<int>(atom), dataLen, dataArr);
                JS_DefinePropertyValueStr(ctx, sigObj, "on", onFn, JS_PROP_C_W_E);
                JS_DefinePropertyValueStr(ctx, sigObj, "off", offFn, JS_PROP_C_W_E);
                JS_DefinePropertyValue(ctx, targetObj, atom, sigObj, p.flags);
                break;
            }
            case JQObjectProperty::PROP_PROP_SIGNAL: {
                if (cppObj && p.fn_signal_binder) {
                    p.fn_signal_binder(cppObj, atom);
                }
                JSValue sigObj = JS_NewObject(ctx);
                JSValue onFn = JS_NewCFunctionData(ctx, JQBaseObject::_SignalSubscribe, 1,
                                                   static_cast<int>(atom), dataLen, dataArr);
                JSValue offFn = JS_NewCFunctionData(ctx, JQBaseObject::_SignalUnsubscribe, 1,
                                                    static_cast<int>(atom), dataLen, dataArr);
                JS_DefinePropertyValueStr(ctx, sigObj, "on", onFn, JS_PROP_C_W_E);
                JS_DefinePropertyValueStr(ctx, sigObj, "off", offFn, JS_PROP_C_W_E);
                JSValue getter = JS_NewCFunctionData(ctx, GetterCaller, 0,
                                                     static_cast<int>(atom), dataLen, dataArr);
                JSValue setter = JS_NewCFunctionData(ctx, SetterCaller, 1,
                                                     static_cast<int>(atom), dataLen, dataArr);
                JSAtom valAtom = JS_NewAtom(ctx, "value");
                JS_DefinePropertyGetSet(ctx, sigObj, valAtom, getter, setter, JS_PROP_C_W_E);
                JS_FreeAtom(ctx, valAtom);
                JS_DefinePropertyValue(ctx, targetObj, atom, sigObj, p.flags);
                break;
            }
            default:
                break;
        }
    }
    JQuick::invokeCompatAuditObjectHook(
        ctx, targetObj, mModuleName.empty() ? "jq_object" : mModuleName.c_str());
}

JSValue JQObjectTemplate::NewInstance(bool forceBaseObj) {
    if (!mTplCtx) return JS_UNDEFINED;
    JSContext *ctx = mTplCtx;
    JQBaseObject *cppObj = nullptr;
    JSValue jsObj = JS_UNDEFINED;
    JSValue dataArr[2] = {JS_UNDEFINED, JS_UNDEFINED};

    bool hasAsync = forceBaseObj || _hasAsyncProperty();
    if (mObjCreator) {
        cppObj = mObjCreator();
        if (!cppObj) {
            return JS_ThrowInternalError(ctx, "got NULL, cpp creator should create a BaseObject instance.");
        }
        jsObj = JQBaseObject::NewObject(ctx, cppObj);
        dataArr[1] = JQBaseRef::NewRefObject(ctx, cppObj);
    } else if (hasAsync) {
        cppObj = new JQBaseObject(nullptr, JS_UNDEFINED);
        jsObj = JQBaseObject::NewObject(ctx, cppObj);
        dataArr[1] = JQBaseRef::NewRefObject(ctx, cppObj);
    } else {
        jsObj = JS_NewObject(ctx);
    }

    dataArr[0] = JQBaseRef::NewRefObject(ctx, this);
    injectProperties(jsObj, 2, dataArr, cppObj);
    JS_FreeValue(ctx, dataArr[0]);
    JS_FreeValue(ctx, dataArr[1]);
    return jsObj;
}

// ============================================================================
// JQFunctionTemplate
// ============================================================================

JQFunctionTemplate::JQFunctionTemplate(JSContext *ctx, const std::string &className)
    : JQTemplate(ctx), mClassName(className) {}

JQFunctionTemplate::~JQFunctionTemplate() = default;

JQuick::sp<JQFunctionTemplate> JQFunctionTemplate::New(JSContext *ctx, const std::string &className) {
    return JQuick::sp<JQFunctionTemplate>(new JQFunctionTemplate(ctx, className));
}

JQuick::sp<JQObjectTemplate> JQFunctionTemplate::InstanceTemplate() {
    if (!mInstanceTpl.get()) {
        mInstanceTpl = JQObjectTemplate::New(mTplCtx);
        if (mInstanceTpl.get() && mInstanceTpl->mModuleName.empty()) {
            mInstanceTpl->mModuleName = mClassName;
        }
    }
    return mInstanceTpl;
}

JQuick::sp<JQObjectTemplate> JQFunctionTemplate::PrototypeTemplate() {
    if (!mProtoTpl.get()) {
        mProtoTpl = JQObjectTemplate::New(mTplCtx);
        if (mProtoTpl.get() && mProtoTpl->mModuleName.empty()) {
            mProtoTpl->mModuleName = mClassName;
        }
    }
    return mProtoTpl;
}

JSValue JQFunctionTemplate::InstanceCtor(JSContext *ctx, JSValueConst new_target,
                                         int argc, JSValueConst *argv,
                                         int /*magic*/, JSValue *func_data) {
    auto *tplRef = JQBaseRef::FromJSObject(func_data[0]);
    auto *fnTpl = static_cast<JQFunctionTemplate *>(tplRef);
    if (!fnTpl) {
        return JS_ThrowInternalError(ctx, "cannot get __tplObj ptr");
    }

    if (fnTpl->mProtoTpl.get() && JS_IsUndefined(new_target)) {
        return JS_ThrowInternalError(ctx, "%s prototype function should create instance by new operator",
                                     fnTpl->mClassName.c_str());
    }

    JSValue proto = JS_UNDEFINED;
    if (!JS_IsUndefined(new_target)) {
        proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsException(proto)) return proto;
    }

    bool hasProtoAsync = false;
    if (fnTpl->mProtoTpl.get() && fnTpl->mProtoTpl->_hasAsyncProperty()) {
        hasProtoAsync = true;
        fnTpl->InstanceTemplate();
        if (fnTpl->mProtoTpl->mModuleName.empty()) {
            fnTpl->mProtoTpl->mModuleName = fnTpl->mClassName;
        }
    }

    JSValue instance = JS_UNDEFINED;
    if (fnTpl->mInstanceTpl.get()) {
        if (fnTpl->mInstanceTpl->mModuleName.empty()) {
            fnTpl->mInstanceTpl->mModuleName = fnTpl->mClassName;
        }
        instance = fnTpl->mInstanceTpl->NewInstance(hasProtoAsync);
        if (JS_IsException(instance)) {
            JS_FreeValue(ctx, proto);
            return instance;
        }
        if (JS_IsObject(proto)) {
            JS_SetPrototype(ctx, instance, proto);
        }
    } else {
        if (JS_IsObject(proto)) {
            instance = JS_NewObjectProto(ctx, proto);
        } else {
            instance = JS_NewObject(ctx);
        }
    }
    JS_FreeValue(ctx, proto);

    JQBaseObject *cppObj = JQBaseObject::FromJSObject(instance);
    if (cppObj || fnTpl->mCallHandler) {
        JQuick::sp<JQBaseObject> cppPin(cppObj);
        JQFunctionCallbackInfo info;
        info.mCtx = ctx;
        info.mArgc = argc;
        info.mArgv = const_cast<JSValue *>(argv);
        info.mThisVal = instance;
        info.mHolderVal = JS_UNDEFINED;
        info.mNewTarget = new_target;
        info.mIsConstructorCall = !JS_IsUndefined(new_target);
        info.mReturnValue = JQReturnValue(ctx);

        if (fnTpl->mCallHandler) {
            fnTpl->mCallHandler(info);
            JSValue ret = info.mReturnValue.Get();
            if (!JS_IsUndefined(ret)) {
                JS_FreeValue(ctx, instance);
                info.mReturnValue.mVal = JS_UNDEFINED;
                if (JS_IsException(ret) || JQBaseObject::FromJSObject(ret) != cppObj) {
                    return ret;
                }
                instance = ret;
                info.mThisVal = instance;
            }
        }
        if (cppObj) {
            cppObj->OnCtor(info);
            JSValue ret = info.mReturnValue.Get();
            if (!JS_IsUndefined(ret)) {
                JS_FreeValue(ctx, instance);
                info.mReturnValue.mVal = JS_UNDEFINED;
                return ret;
            }
        }
    }

    return instance;
}

JSValue JQFunctionTemplate::GetFunction() {
    if (!mTplCtx) return JS_UNDEFINED;
    JSContext *ctx = mTplCtx;
    JSValue tplRef = JQBaseRef::NewRefObject(ctx, this);
    JSValue ctorFn = JS_NewCFunctionData(ctx, InstanceCtor, 0, 0, 1, &tplRef);
    JS_FreeValue(ctx, tplRef);

    JSValue protoObj = JS_UNDEFINED;
    if (mProtoTpl.get()) {
        if (mProtoTpl->mModuleName.empty()) {
            mProtoTpl->mModuleName = mClassName;
        }
        protoObj = mProtoTpl->NewInstance(false);
    }
    if (!JS_IsObject(protoObj)) {
        JS_FreeValue(ctx, protoObj);
        protoObj = JS_NewObject(ctx);
    }
    JS_SetConstructor(ctx, ctorFn, protoObj);
    JS_FreeValue(ctx, protoObj);
    JS_SetConstructorBit(ctx, ctorFn, 1);
    return ctorFn;
}

// ============================================================================
// JQPublishObject
// ============================================================================

JQPublishObject::JQPublishObject() : JQBaseObject(nullptr, JS_UNDEFINED) {
    hookGCMark([](JQBaseObject *self, JSRuntime *rt, JSValue, JS_MarkFunc *mark_func) {
        auto *pub = static_cast<JQPublishObject *>(self);
        if (!pub) return;
        for (const auto &kv : pub->mTopicListeners) {
            for (const auto &entry : kv.second) {
                JS_MarkValue(rt, entry.second, mark_func);
            }
        }
    });
    hookGCCollect([](JQBaseObject *self, JSContext *ctx) {
        auto *pub = static_cast<JQPublishObject *>(self);
        if (!pub) return;
        if (ctx) {
            for (auto &kv : pub->mTopicListeners) {
                for (auto &entry : kv.second) {
                    JS_FreeValue(ctx, entry.second);
                }
            }
        }
        pub->mTopicListeners.clear();
    });
}

JQPublishObject::~JQPublishObject() {
    if (mCtx) {
        for (auto &kv : mTopicListeners) {
            for (auto &entry : kv.second) {
                JS_FreeValue(mCtx, entry.second);
            }
        }
    }
    mTopicListeners.clear();
}

void JQPublishObject::onSubscribe(const char *) {}
void JQPublishObject::onUnsubscribe(const char *) {}

void JQPublishObject::_SubscribeTopic(JQFunctionCallbackInfo &info) {
    JSContext *ctx = info.GetContext();
    if (info.Length() < 2 || !JS_IsString(info[0]) || !JS_IsFunction(ctx, info[1])) {
        info.GetReturnValue().ThrowTypeError("subscribe requires (topic: string, cb: function)");
        return;
    }
    const char *topic = JS_ToCString(ctx, info[0]);
    if (!topic) return;
    int token = static_cast<int>(++mNextToken);
    mTopicListeners[topic].emplace_back(token, JS_DupValue(ctx, info[1]));
    info.GetReturnValue().Set(token);
    onSubscribe(topic);
    JS_FreeCString(ctx, topic);
}

void JQPublishObject::_UnsubscribeTopic(JQFunctionCallbackInfo &info) {
    JSContext *ctx = info.GetContext();
    if (info.Length() <= 0) return;
    if (JS_IsNumber(info[0])) {
        int32_t token = 0;
        JS_ToInt32(ctx, &token, info[0]);
        for (auto &kv : mTopicListeners) {
            auto &vec = kv.second;
            for (auto it = vec.begin(); it != vec.end(); ++it) {
                if (it->first == token) {
                    JS_FreeValue(ctx, it->second);
                    vec.erase(it);
                    onUnsubscribe(kv.first.c_str());
                    return;
                }
            }
        }
        return;
    }
    if (JS_IsString(info[0])) {
        const char *topic = JS_ToCString(ctx, info[0]);
        if (!topic) return;
        auto it = mTopicListeners.find(topic);
        if (it != mTopicListeners.end()) {
            for (auto &entry : it->second) JS_FreeValue(ctx, entry.second);
            it->second.clear();
            onUnsubscribe(topic);
        }
        JS_FreeCString(ctx, topic);
    }
}

// ============================================================================
// JQValue & JQObject
// ============================================================================

JQValue::JQValue(const JQValue &other)
    : mCtx(other.mCtx),
      mVal((other.mAutoFree && other.mCtx) ? JS_DupValue(other.mCtx, other.mVal) : other.mVal),
      mAutoFree(other.mAutoFree) {}

JQValue &JQValue::operator=(const JQValue &other) {
    if (this == &other) return *this;
    if (mAutoFree && mCtx) {
        JS_FreeValue(mCtx, mVal);
    }
    mCtx = other.mCtx;
    mAutoFree = other.mAutoFree;
    mVal = (mAutoFree && mCtx) ? JS_DupValue(mCtx, other.mVal) : other.mVal;
    return *this;
}

JQValue::~JQValue() {
    if (mAutoFree && mCtx) {
        JS_FreeValue(mCtx, mVal);
    }
}

JQObject::JQObject(const JQObject &other)
    : JQValue(other) {
    if (mCtx) {
        for (const auto &kv : other.mKeyValueMap) {
            mKeyValueMap.emplace(kv.first, JS_DupValue(mCtx, kv.second));
        }
    }
}

JQObject &JQObject::operator=(const JQObject &other) {
    if (this == &other) return *this;
    _clearKeyValueMap();
    JQValue::operator=(other);
    if (mCtx) {
        for (const auto &kv : other.mKeyValueMap) {
            mKeyValueMap.emplace(kv.first, JS_DupValue(mCtx, kv.second));
        }
    }
    return *this;
}

JQObject::~JQObject() {
    _clearKeyValueMap();
}

void JQObject::_clearKeyValueMap() {
    if (mCtx) {
        for (auto &kv : mKeyValueMap) {
            JS_FreeValue(mCtx, kv.second);
        }
    }
    mKeyValueMap.clear();
}

bool JQObject::_tryExtract() {
    if (!mCtx || !JS_IsObject(mVal)) return false;
    JSPropertyEnum *tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(mCtx, &tab, &len, mVal, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) < 0) {
        return false;
    }
    bool ok = true;
    for (uint32_t i = 0; i < len; ++i) {
        const char *key = JS_AtomToCString(mCtx, tab[i].atom);
        if (!key) {
            ok = false;
            break;
        }
        std::string kstr(key);
        JS_FreeCString(mCtx, key);
        if (mKeyValueMap.find(kstr) == mKeyValueMap.end()) {
            JSValue v = JS_GetProperty(mCtx, mVal, tab[i].atom);
            if (JS_IsException(v)) {
                ok = false;
                break;
            }
            mKeyValueMap[std::move(kstr)] = v;
        }
    }
    for (uint32_t i = 0; i < len; ++i) {
        JS_FreeAtom(mCtx, tab[i].atom);
    }
    js_free(mCtx, tab);
    return ok;
}

JSValue JQObject::getValue(const std::string &key) {
    auto it = mKeyValueMap.find(key);
    if (it != mKeyValueMap.end()) {
        return it->second;
    }
    if (!mCtx || !JS_IsObject(mVal)) return JS_UNDEFINED;
    JSValue v = JS_GetPropertyStr(mCtx, mVal, key.c_str());
    mKeyValueMap[key] = v;
    return v;
}

bool JQObject::getBool(const std::string &key) {
    if (!mCtx) return false;
    JSValue v = getValue(key);
    return !JS_IsException(v) && JS_ToBool(mCtx, v) == 1;
}

std::string JQObject::getString(const std::string &key) {
    if (!mCtx) return {};
    JSValue v = getValue(key);
    if (JS_IsUndefined(v) || JS_IsNull(v) || JS_IsException(v)) return {};
    size_t len = 0;
    const char *s = JS_ToCStringLen(mCtx, &len, v);
    if (!s) return {};
    std::string out(s, len);
    JS_FreeCString(mCtx, s);
    return out;
}

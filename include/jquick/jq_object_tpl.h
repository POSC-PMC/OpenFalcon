// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"

class JQBaseRef;
class JQBaseObject;
class JQTemplate;
class JQObjectTemplate;
class JQFunctionTemplate;
class JQPublishObject;
class JQFunctionCallbackInfo;
class JQAsyncCallbackInfo;

class JQReturnValue {
public:
    JSContext *mCtx = nullptr;      // +0
    JSValue mVal = JS_UNDEFINED;    // +8..23

    JQReturnValue() = default;
    explicit JQReturnValue(JSContext *ctx) : mCtx(ctx), mVal(JS_UNDEFINED) {}

    void Set(JSValue val) {
        if (mCtx && !JS_IsUndefined(mVal)) {
            JS_FreeValue(mCtx, mVal);
        }
        mVal = val;
    }
    void Set(bool v) { Set(JS_NewBool(mCtx, v ? 1 : 0)); }
    void Set(int32_t v) { Set(JS_NewInt32(mCtx, v)); }
    void Set(uint32_t v) { Set(JS_NewUint32(mCtx, v)); }
    void Set(double v) { Set(JS_NewFloat64(mCtx, v)); }
    void Set(const std::string &s) {
        if (mCtx) Set(JS_NewStringLen(mCtx, s.data(), s.size()));
    }
    void SetNull() { Set(JS_NULL); }
    void SetUndefined() { Set(JS_UNDEFINED); }
    void ThrowTypeError(const char *msg) {
        if (mCtx) Set(JS_ThrowTypeError(mCtx, "%s", msg ? msg : "TypeError"));
    }
    void ThrowInternalError(const char *msg) {
        if (mCtx) Set(JS_ThrowInternalError(mCtx, "%s", msg ? msg : "InternalError"));
    }
    JSValue Get() const { return mVal; }
};
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(JQReturnValue) == 24, "JQReturnValue ABI size must be 24");
#else
static_assert(sizeof(JQReturnValue) == 16, "JQReturnValue 32-bit ABI size must be 16");
#endif

class JQFunctionCallbackInfo {
public:
    JSContext *mCtx = nullptr;          // +0
    int mArgc = 0;                      // +8 (LP64) / +4 (ILP32)
    JSValue *mArgv = nullptr;           // +16 (LP64) / +8 (ILP32)
    JSValue mThisVal = JS_UNDEFINED;    // +24..39 (LP64) / +16..23 (ILP32)
    JSValue mHolderVal = JS_UNDEFINED;  // +40..55 (LP64) / +24..31 (ILP32)
    JSValue mNewTarget = JS_UNDEFINED;  // +56..71 (LP64) / +32..39 (ILP32)
    bool mIsConstructorCall = false;    // +72 (LP64) / +40 (ILP32)
    JQReturnValue mReturnValue;         // +80..103 (LP64) / +48..63 (ILP32)

    JSContext *GetContext() const { return mCtx; }
    int Length() const { return mArgc; }
    JSValue operator[](int idx) const {
        return (idx >= 0 && idx < mArgc && mArgv) ? mArgv[idx] : JS_UNDEFINED;
    }
    JSValue This() const { return mThisVal; }
    JSValue Holder() const { return mHolderVal; }
    bool IsConstructorCall() const { return mIsConstructorCall; }
    JQReturnValue &GetReturnValue() { return mReturnValue; }
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(JQFunctionCallbackInfo, mThisVal) == 24, "mThisVal offset must be 24");
static_assert(offsetof(JQFunctionCallbackInfo, mHolderVal) == 40, "mHolderVal offset must be 40");
static_assert(offsetof(JQFunctionCallbackInfo, mReturnValue) == 80, "mReturnValue offset must be 80");
static_assert(sizeof(JQFunctionCallbackInfo) == 104, "JQFunctionCallbackInfo ABI size must be 104");
#else
static_assert(offsetof(JQFunctionCallbackInfo, mThisVal) == 16, "mThisVal 32-bit offset must be 16");
static_assert(offsetof(JQFunctionCallbackInfo, mHolderVal) == 24, "mHolderVal 32-bit offset must be 24");
static_assert(offsetof(JQFunctionCallbackInfo, mReturnValue) == 48, "mReturnValue 32-bit offset must be 48");
static_assert(sizeof(JQFunctionCallbackInfo) == 64, "JQFunctionCallbackInfo 32-bit ABI size must be 64");
#endif

class JQAsyncCallbackInfo {
public:
    uint32_t mCallbackId = 0;                       // +0
    std::string mParamsJson;                        // +8..39 (LP64) / +4..27 (ILP32)
    JQuick::weakref_impl *mThisWeak = nullptr;      // +40 (LP64) / +28 (ILP32)
    JQuick::weakref_impl *mHolderWeak = nullptr;    // +48 (LP64) / +32 (ILP32)

    JQAsyncCallbackInfo() = default;
    JQAsyncCallbackInfo(const JQAsyncCallbackInfo &other);
    JQAsyncCallbackInfo &operator=(const JQAsyncCallbackInfo &other);
    ~JQAsyncCallbackInfo();

    const std::string &params() const { return mParamsJson; }
    void postCallbackJSON(const std::string &json);
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(JQAsyncCallbackInfo, mParamsJson) == 8, "mParamsJson offset must be 8");
static_assert(offsetof(JQAsyncCallbackInfo, mThisWeak) == 40, "mThisWeak offset must be 40");
static_assert(sizeof(JQAsyncCallbackInfo) == 56, "JQAsyncCallbackInfo ABI size must be 56");
#else
static_assert(offsetof(JQAsyncCallbackInfo, mParamsJson) == 4, "mParamsJson 32-bit offset must be 4");
static_assert(offsetof(JQAsyncCallbackInfo, mThisWeak) == 28, "mThisWeak 32-bit offset must be 28");
static_assert(sizeof(JQAsyncCallbackInfo) == 36, "JQAsyncCallbackInfo 32-bit ABI size must be 36");
#endif

class JQBaseRef : public JQuick::REF_BASE {
public:
    JQuick::sp<JQuick::Handler> mHandler;   // +16 (LP64) / +8 (ILP32)
    uintptr_t mThreadId = 0;                // +24 (LP64) / +12 (ILP32)

    JQBaseRef();
    ~JQBaseRef() override;

    static int __js_init_ref_class(JSContext *ctx);
    static void __js_ref_finalizer(JSRuntime *rt, JSValue val);
    static void __js_ref_gc_mark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func);
    static JSValue NewRefObject(JSContext *ctx, JQBaseRef *ref);
    static JQBaseRef *FromJSObject(JSValue val);
};
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(JQBaseRef) == 32, "JQBaseRef ABI size must be 32");
#else
static_assert(sizeof(JQBaseRef) == 16, "JQBaseRef 32-bit ABI size must be 16");
#endif

class JQBaseObject : public JQBaseRef {
public:
    JSContext *mCtx = nullptr;                                                                          // +32 (LP64) / +16 (ILP32)
    JSValue mJsObj = JS_UNDEFINED;                                                                      // +40..55 (LP64) / +24..31 (ILP32)
    std::map<uint32_t, std::vector<std::pair<int, JSValue>>> mSignalListeners;                          // +56..103 (LP64) / +32..55 (ILP32)
    uint32_t mNextCallbackId = 0;                                                                       // +104 (LP64) / +56 (ILP32)
    std::map<uint32_t, JSValue> mCallbacks;                                                             // +112..159 (LP64) / +60..83 (ILP32)
    std::vector<std::function<void(JQBaseObject *, JSRuntime *, JSValue, JS_MarkFunc *)>> mGCMarkHooks; // +160..183 (LP64) / +84..95 (ILP32)
    std::vector<std::function<void(JQBaseObject *, JSContext *)>> mGCCollectHooks;                      // +184..207 (LP64) / +96..107 (ILP32)

    JQBaseObject(JSContext *ctx = nullptr, JSValue jsObj = JS_UNDEFINED);
    ~JQBaseObject() override;

    virtual void OnInit();
    virtual void OnCtor(JQFunctionCallbackInfo &info);
    virtual void OnGCCollect();
    virtual void OnGCMark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func);

    JSContext *getContext() const { return mCtx; }
    JSValue getJSObject() const { return mJsObj; }

    void _on_js_attach(JSContext *ctx, JSValue val);
    void _on_js_detach();
    void __OnGCCollect();
    void __OnGCMark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func);
    void _on_js_gc_mark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func);
    void hookGCCollect(std::function<void(JQBaseObject *, JSContext *)> fn);
    void hookGCMark(std::function<void(JQBaseObject *, JSRuntime *, JSValue, JS_MarkFunc *)> fn);

    uint32_t _AddCallback(JSContext *ctx, JSValue cb);
    void _OnCallbackJSON(uint32_t callbackId, const std::string &json);

    static int __js_init_object_class(JSContext *ctx);
    static void __js_object_finalizer(JSRuntime *rt, JSValue val);
    static void __js_object_gc_mark(JSRuntime *rt, JSValue val, JS_MarkFunc *mark_func);
    static JSValue NewObject(JSContext *ctx, JQBaseObject *obj);
    static JQBaseObject *FromJSObject(JSValue val);
    static JSValue _SignalSubscribe(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *func_data);
    static JSValue _SignalUnsubscribe(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *func_data);
    static void _SignalDoPublish(JQBaseObject *obj, unsigned int prop, JSContext *ctx, std::vector<JSValue> &args);
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(JQBaseObject, mCtx) == 32, "mCtx offset must be 32");
static_assert(offsetof(JQBaseObject, mSignalListeners) == 56, "mSignalListeners offset must be 56");
static_assert(offsetof(JQBaseObject, mNextCallbackId) == 104, "mNextCallbackId offset must be 104");
static_assert(offsetof(JQBaseObject, mCallbacks) == 112, "mCallbacks offset must be 112");
static_assert(offsetof(JQBaseObject, mGCMarkHooks) == 160, "mGCMarkHooks offset must be 160");
static_assert(offsetof(JQBaseObject, mGCCollectHooks) == 184, "mGCCollectHooks offset must be 184");
static_assert(sizeof(JQBaseObject) == 208, "JQBaseObject ABI size must be 208 (0xD0)");
#else
static_assert(offsetof(JQBaseObject, mCtx) == 16, "mCtx 32-bit offset must be 16");
static_assert(offsetof(JQBaseObject, mSignalListeners) == 32, "mSignalListeners 32-bit offset must be 32");
static_assert(offsetof(JQBaseObject, mNextCallbackId) == 56, "mNextCallbackId 32-bit offset must be 56");
static_assert(offsetof(JQBaseObject, mCallbacks) == 60, "mCallbacks 32-bit offset must be 60");
static_assert(offsetof(JQBaseObject, mGCMarkHooks) == 84, "mGCMarkHooks 32-bit offset must be 84");
static_assert(offsetof(JQBaseObject, mGCCollectHooks) == 96, "mGCCollectHooks 32-bit offset must be 96");
static_assert(sizeof(JQBaseObject) == 112, "JQBaseObject 32-bit ABI size must be 112 (0x70)");
#endif

class JQTemplate : public JQBaseObject {
public:
    JSContext *mTplCtx = nullptr;   // +208 (LP64) / +108 (ILP32)

    explicit JQTemplate(JSContext *ctx);
    ~JQTemplate() override;
};
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(JQTemplate) == 216, "JQTemplate ABI size must be 216");
#else
static_assert(sizeof(JQTemplate) == 112, "JQTemplate 32-bit ABI size must be 112 (0x70)");
#endif

class JQObjectProperty {
public:
    enum PropType : int {
        PROP_NONE = 0,
        PROP_CFUNC_GETSET = 1,
        PROP_TPL_GETSET = 2,
        PROP_FN_GETSET = 3,
        PROP_CFUNC = 4,
        PROP_FUNC_TPL = 5,
        PROP_FN_CB = 6,
        PROP_OBJ_TPL = 7,
        PROP_BOOL = 8,
        PROP_INT32 = 9,
        PROP_UINT32 = 10,
        PROP_FLOAT64 = 11,
        PROP_STRING = 12,
        PROP_SIGNAL = 13,
        PROP_PROP_SIGNAL = 14,
        PROP_ASYNC = 15,
    };

    int type = 0;                                                           // +0
    JSCFunction *c_getter = nullptr;                                        // +8
    JQuick::sp<JQFunctionTemplate> tpl_getter;                              // +16
    JSCFunction *c_setter = nullptr;                                        // +24
    JQuick::sp<JQFunctionTemplate> tpl_setter;                              // +32
    std::function<void(JQFunctionCallbackInfo &)> fn_getter;                // +40..71
    std::function<void(JQFunctionCallbackInfo &)> fn_setter;                // +72..103
    int flags = 0;                                                          // +104
    union {
        bool val_bool;
        int32_t val_i32;
        uint32_t val_u32;
        double val_f64;
        uint64_t raw;
    } u = {0};                                                              // +112
    JQuick::sp<JQObjectTemplate> obj_tpl;                                   // +120
    std::string str_val;                                                    // +128..159
    std::function<void(JQBaseObject *, uint32_t)> fn_signal_binder;         // +160..191
    std::function<void(JQFunctionCallbackInfo &)> fn_prop_sig_setter;       // +192..223
    std::function<void(JQFunctionCallbackInfo &)> fn_prop_sig_getter;       // +224..255
    std::function<void(JQAsyncCallbackInfo &)> fn_async;                    // +256..287

    JQObjectProperty();
    JQObjectProperty(const JQObjectProperty &other);
    JQObjectProperty &operator=(const JQObjectProperty &other) = default;
    ~JQObjectProperty();
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(JQObjectProperty, fn_getter) == 40, "fn_getter offset must be 40");
static_assert(offsetof(JQObjectProperty, fn_setter) == 72, "fn_setter offset must be 72");
static_assert(offsetof(JQObjectProperty, flags) == 104, "flags offset must be 104");
static_assert(offsetof(JQObjectProperty, u) == 112, "u offset must be 112");
static_assert(offsetof(JQObjectProperty, obj_tpl) == 120, "obj_tpl offset must be 120");
static_assert(offsetof(JQObjectProperty, str_val) == 128, "str_val offset must be 128");
static_assert(offsetof(JQObjectProperty, fn_signal_binder) == 160, "fn_signal_binder offset must be 160");
static_assert(offsetof(JQObjectProperty, fn_async) == 256, "fn_async offset must be 256");
static_assert(sizeof(JQObjectProperty) == 288, "JQObjectProperty ABI size must be 288 (0x120)");
#else
static_assert(offsetof(JQObjectProperty, fn_getter) == 20, "fn_getter 32-bit offset must be 20");
static_assert(offsetof(JQObjectProperty, fn_setter) == 36, "fn_setter 32-bit offset must be 36");
static_assert(offsetof(JQObjectProperty, flags) == 52, "flags 32-bit offset must be 52");
static_assert(offsetof(JQObjectProperty, u) == 56, "u 32-bit offset must be 56");
static_assert(offsetof(JQObjectProperty, obj_tpl) == 64, "obj_tpl 32-bit offset must be 64");
static_assert(offsetof(JQObjectProperty, str_val) == 68, "str_val 32-bit offset must be 68");
static_assert(offsetof(JQObjectProperty, fn_signal_binder) == 92, "fn_signal_binder 32-bit offset must be 92");
static_assert(offsetof(JQObjectProperty, fn_async) == 140, "fn_async 32-bit offset must be 140");
static_assert(sizeof(JQObjectProperty) == 160, "JQObjectProperty 32-bit ABI size must be 160 (0xA0)");
#endif

class JQObjectTemplate : public JQTemplate {
public:
    int mInternalFieldCount = 0;                        // +216 (LP64) / +112 (ILP32)
    std::map<uint32_t, JQObjectProperty> mProperties;   // +224..271 (LP64) / +116..139 (ILP32)
    std::function<JQBaseObject *()> mObjCreator;        // +272..303 (LP64) / +140..155 (ILP32)
    std::string mModuleName;                            // +304..335 (LP64) / +156..179 (ILP32)

    explicit JQObjectTemplate(JSContext *ctx);
    ~JQObjectTemplate() override;

    static JQuick::sp<JQObjectTemplate> New(JSContext *ctx);

    JQObjectProperty *_setProperty(unsigned int prop, const JQObjectProperty &val);
    void _Set(const char *name, std::function<void(JQFunctionCallbackInfo &)> fn, int flags = JS_PROP_C_W_E);
    void _Set(unsigned int prop, std::function<void(JQFunctionCallbackInfo &)> fn, int flags = JS_PROP_C_W_E);
    JQObjectProperty *_SetAsync(const char *name, std::function<void(JQAsyncCallbackInfo &)> fn, int flags = JS_PROP_C_W_E);
    JQObjectProperty *_SetAsync(unsigned int prop, std::function<void(JQAsyncCallbackInfo &)> fn, int flags = JS_PROP_C_W_E);
    void SetAccessor(unsigned int prop,
                     std::function<void(JQFunctionCallbackInfo &)> getter,
                     std::function<void(JQFunctionCallbackInfo &)> setter,
                     int flags = JS_PROP_C_W_E);

    void SetObjectCreator(std::function<JQBaseObject *()> creator) {
        mObjCreator = std::move(creator);
    }
    bool _hasAsyncProperty() const;
    JSValue NewInstance(bool forceBaseObj = false);
    void injectProperties(JSValue targetObj, int dataLen, JSValue *dataArr, JQBaseObject *cppObj);

    static JSValue Caller(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                          int propAtom, int isSetter, JSValue *func_data);
    static JSValue FuncCaller(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                              int magic, JSValue *func_data);
    static JSValue GetterCaller(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                                int magic, JSValue *func_data);
    static JSValue SetterCaller(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                                int magic, JSValue *func_data);
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(JQObjectTemplate, mProperties) == 224, "mProperties offset must be 224");
static_assert(offsetof(JQObjectTemplate, mObjCreator) == 272, "mObjCreator offset must be 272");
static_assert(offsetof(JQObjectTemplate, mModuleName) == 304, "mModuleName offset must be 304");
static_assert(sizeof(JQObjectTemplate) == 336, "JQObjectTemplate ABI size must be 336 (0x150)");
#else
static_assert(offsetof(JQObjectTemplate, mProperties) == 116, "mProperties 32-bit offset must be 116");
static_assert(offsetof(JQObjectTemplate, mObjCreator) == 140, "mObjCreator 32-bit offset must be 140");
static_assert(offsetof(JQObjectTemplate, mModuleName) == 156, "mModuleName 32-bit offset must be 156");
static_assert(sizeof(JQObjectTemplate) == 184, "JQObjectTemplate 32-bit ABI size must be 184");
#endif

class JQFunctionTemplate : public JQTemplate {
public:
    std::function<void(JQFunctionCallbackInfo &)> mCallHandler; // +216..247 (LP64) / +112..127 (ILP32)
    JQuick::sp<JQObjectTemplate> mInstanceTpl;                  // +248 (LP64) / +128 (ILP32)
    JQuick::sp<JQObjectTemplate> mProtoTpl;                     // +256 (LP64) / +132 (ILP32)
    std::string mClassName;                                     // +264..295 (LP64) / +136..159 (ILP32)

    JQFunctionTemplate(JSContext *ctx, const std::string &className);
    ~JQFunctionTemplate() override;

    static JQuick::sp<JQFunctionTemplate> New(JSContext *ctx, const std::string &className = "");

    JQuick::sp<JQObjectTemplate> InstanceTemplate();
    JQuick::sp<JQObjectTemplate> PrototypeTemplate();
    JSValue GetFunction();

    static JSValue InstanceCtor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv,
                                int magic, JSValue *func_data);
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(JQFunctionTemplate, mInstanceTpl) == 248, "mInstanceTpl offset must be 248");
static_assert(offsetof(JQFunctionTemplate, mProtoTpl) == 256, "mProtoTpl offset must be 256");
static_assert(offsetof(JQFunctionTemplate, mClassName) == 264, "mClassName offset must be 264");
static_assert(sizeof(JQFunctionTemplate) == 296, "JQFunctionTemplate ABI size must be 296 (0x128)");
#else
static_assert(offsetof(JQFunctionTemplate, mInstanceTpl) == 128, "mInstanceTpl 32-bit offset must be 128");
static_assert(offsetof(JQFunctionTemplate, mProtoTpl) == 132, "mProtoTpl 32-bit offset must be 132");
static_assert(offsetof(JQFunctionTemplate, mClassName) == 136, "mClassName 32-bit offset must be 136");
static_assert(sizeof(JQFunctionTemplate) == 160, "JQFunctionTemplate 32-bit ABI size must be 160");
#endif

class JQPublishObject : public JQBaseObject {
public:
    std::map<std::string, std::vector<std::pair<int, JSValue>>> mTopicListeners; // +208..255
    uint32_t mNextToken = 0;                                                     // +256

    JQPublishObject();
    ~JQPublishObject() override;

    virtual void onSubscribe(const char *topic);
    virtual void onUnsubscribe(const char *topic);

    void _SubscribeTopic(JQFunctionCallbackInfo &info);
    void _UnsubscribeTopic(JQFunctionCallbackInfo &info);
};

class JQValue {
public:
    JSContext *mCtx = nullptr;      // +0
    JSValue mVal = JS_UNDEFINED;    // +8..23 (LP64) / +8..15 (ILP32)
    bool mAutoFree = false;         // +24 (LP64) / +16 (ILP32)

    JQValue() = default;
    JQValue(JSContext *ctx, JSValue val, bool autoFree = false)
        : mCtx(ctx), mVal(val), mAutoFree(autoFree) {}
    JQValue(const JQValue &other);
    JQValue &operator=(const JQValue &other);
    ~JQValue();
};
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(JQValue) == 32, "JQValue ABI size must be 32");
#else
static_assert(sizeof(JQValue) == 24, "JQValue 32-bit ABI size must be 24");
#endif

class JQObject : public JQValue {
public:
    std::map<std::string, JSValue> mKeyValueMap;    // +40..87 (LP64) / +28..51 (ILP32)

    JQObject() = default;
    JQObject(JSContext *ctx, JSValue val, bool autoFree = false)
        : JQValue(ctx, val, autoFree) {}
    JQObject(const JQObject &other);
    JQObject &operator=(const JQObject &other);
    virtual ~JQObject();

    void _clearKeyValueMap();
    bool _tryExtract();
    JSValue getValue(const std::string &key);
    bool getBool(const std::string &key);
    std::string getString(const std::string &key);
};
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(JQObject) == 88, "JQObject ABI size must be 88");
#else
static_assert(sizeof(JQObject) == 56, "JQObject 32-bit ABI size must be 56");
#endif

#pragma GCC diagnostic pop

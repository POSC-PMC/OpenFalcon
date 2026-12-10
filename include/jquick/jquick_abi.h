// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

enum KeyCode : int {
    KEYCODE_UNKNOWN = 0,
};

enum JKKeyCode : int {
    JK_KEYCODE_UNKNOWN = 0,
};

extern "C" {
#include "quickjs.h"

int32_t jquick_atomic_inc(volatile int32_t *ptr);
int32_t jquick_atomic_dec(volatile int32_t *ptr);
int32_t jquick_atomic_add(int32_t delta, volatile int32_t *ptr);
bool jquick_atomic_cas(int32_t oldval, int32_t newval, volatile int32_t *ptr);
int32_t jquick_atomic_acquire_load(volatile const int32_t *ptr);
int32_t jquick_atomic_release_load(volatile const int32_t *ptr);
void jquick_atomic_acquire_store(int32_t val, volatile int32_t *ptr);
void jquick_atomic_release_store(int32_t val, volatile int32_t *ptr);
bool jquick_atomic_acquire_cas(int32_t oldval, int32_t newval, volatile int32_t *ptr);
bool jquick_atomic_release_cas(int32_t oldval, int32_t newval, volatile int32_t *ptr);
int32_t jquick_atomic_and(int32_t val, volatile int32_t *ptr);
int32_t jquick_atomic_or(int32_t val, volatile int32_t *ptr);

void *jquick_mutex_create(void);
void jquick_mutex_destroy(void *mutex);
int jquick_mutex_lock(void *mutex);
int jquick_mutex_unlock(void *mutex);

void *jquick_condition_create(void);
void jquick_condition_destroy(void *cond);
int jquick_condition_signal(void *cond);
int jquick_condition_broadcast(void *cond);
int jquick_condition_wait(void *cond, void *mutex);
int jquick_condition_wait_with_timeout(void *cond, void *mutex, int32_t timeout_ms);

void *jquick_thread_create(const char *name, void *(*fn)(void *), void *arg);
void *jquick_thread_create_with_stack_size(const char *name, void *(*fn)(void *), void *arg, int stack_size);
int jquick_thread_destroy(void *thread);
uintptr_t jquick_thread_get_current(void);
void jquick_thread_set_current_name(const char *name);
void jquick_thread_set_name(void *thread, const char *name);
void jquick_thread_set_priority(void *thread, int priority);

int64_t jquick_get_current_time(void);
int64_t jquick_get_current_time_ns(void);
int64_t jquick_get_real_time(void);
void jquick_sleep(int32_t ms);
void jquick_compiler_barrier(void);
void jquick_memory_barrier(void);

typedef JSModuleDef *(*JQuickCModuleLoaderFn)(JSContext *ctx, const char *module_name);
void registerCModuleLoader(const char *module_name, JQuickCModuleLoaderFn loader);
void postJSMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv);
void dumpQJSValue(JSContext *ctx, JSValueConst val);
void dumpQJSException(JSContext *ctx);
}

namespace JQuick {

class REF_BASE;

class weakref_impl {
public:
    virtual ~weakref_impl();
    volatile int32_t mStrong; // +8
    volatile int32_t mWeak;   // +12
    REF_BASE *mBase;          // +16

    explicit weakref_impl(REF_BASE *base)
        : mStrong(0), mWeak(0), mBase(base) {}
    void deref_weak();
};

class REF_BASE {
public:
    virtual ~REF_BASE();
    weakref_impl *mRefs; // +8

    REF_BASE();
    REF_BASE(const REF_BASE &) = delete;
    REF_BASE &operator=(const REF_BASE &) = delete;

    void UNREF();

    void incStrong() const {
        if (mRefs) {
            jquick_atomic_inc(&mRefs->mStrong);
            jquick_atomic_inc(&mRefs->mWeak);
        }
    }

    void decStrong() const {
        if (!mRefs) return;
        weakref_impl *refs = mRefs;
        int32_t prevStrong = jquick_atomic_dec(&refs->mStrong);
        if (prevStrong == 1) {
            REF_BASE *base = refs->mBase;
            refs->mBase = nullptr;
            delete base;
            if (jquick_atomic_dec(&refs->mWeak) == 1) {
                delete refs;
            }
        } else {
            if (jquick_atomic_dec(&refs->mWeak) == 1) {
                delete refs;
            }
        }
    }
};

template <typename T>
class sp {
public:
    T *m_ptr;

    sp() : m_ptr(nullptr) {}
    sp(T *p) : m_ptr(p) {
        if (m_ptr) m_ptr->incStrong();
    }
    sp(const sp<T> &o) : m_ptr(o.m_ptr) {
        if (m_ptr) m_ptr->incStrong();
    }
    ~sp() {
        T *old = m_ptr;
        m_ptr = nullptr;
        if (old) old->decStrong();
    }
    sp<T> &operator=(const sp<T> &o) {
        T *old = m_ptr;
        m_ptr = o.m_ptr;
        if (m_ptr) m_ptr->incStrong();
        if (old) old->decStrong();
        return *this;
    }
    T *get() const { return m_ptr; }
    T *operator->() const { return m_ptr; }
    T &operator*() const { return *m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }
};

// Exact vtable slot order required by binary plugins:
// slot 0 (+0): run()
// slot 1 (+8): ~Task() D1
// slot 2 (+16): ~Task() D0
// slot 3 (+24): tryCleanup()
class Task {
public:
    bool mAutoCleanup = true; // +8
    virtual void run() = 0;
    virtual ~Task();
    virtual void tryCleanup();
};

class FunctionImplBase : public REF_BASE {
public:
    ~FunctionImplBase() override;
    virtual void operator()() = 0; // slot 2 (+16)
};

template <typename Sig>
class Function;

template <>
class Function<void ()> {
public:
    sp<FunctionImplBase> mImpl;
    Function() = default;
    explicit Function(FunctionImplBase *impl) : mImpl(impl) {}
    Function(const Function &o) : mImpl(o.mImpl) {}
    ~Function() = default;
    void operator()() const {
        if (mImpl.get()) (*mImpl.get())();
    }
};

struct ScheduledTask {
    int64_t due_ms;
    int what;
    Task *task;
};

class Handler;
class Worker;

struct Message {
    int what = 0;
    int arg1 = 0;
    int arg2 = 0;
    void *obj = nullptr;
    Task *callback = nullptr;
    int64_t when = 0;
    int flags = 0;
    sp<Handler> target;
    Message *next = nullptr;
};
#if INTPTR_MAX == INT64_MAX
static_assert(offsetof(Message, callback) == 24, "Message::callback 64-bit offset must be 24");
static_assert(offsetof(Message, when) == 32, "Message::when 64-bit offset must be 32");
static_assert(offsetof(Message, flags) == 40, "Message::flags 64-bit offset must be 40");
static_assert(sizeof(Message) == 64, "Message 64-bit ABI size must be 64");
#else
static_assert(offsetof(Message, callback) == 16, "Message::callback 32-bit offset must be 16");
static_assert(offsetof(Message, when) == 24, "Message::when 32-bit offset must be 24");
static_assert(offsetof(Message, flags) == 32, "Message::flags 32-bit offset must be 32");
static_assert(sizeof(Message) == 48, "Message 32-bit ABI size must be 48");
#endif

uint32_t JenkinsHashMix(uint32_t hash, uint32_t data);
uint32_t JenkinsHashWhiten(uint32_t hash);
uint32_t JenkinsHashMixBytes(uint32_t hash, const uint8_t *bytes, uint32_t size);
uint32_t JenkinsHashMixShorts(uint32_t hash, const uint16_t *shorts, uint32_t size);

// Offset +64 on LP64 / +32 on ILP32 MUST hold mThreadId and +80 / +40 MUST hold mContext for ABI compatibility!
class Looper : public REF_BASE {
public:
#if INTPTR_MAX == INT64_MAX
    void *mQueueMutex;                      // +16
    void *mQueueCond;                       // +24
    int mWakeEventFd;                       // +32
    int mRunning;                           // +36
    void *mInternalQueue;                   // +40
    uint64_t mReserved1;                    // +48
    uint64_t mReserved2;                    // +56
    uintptr_t mThreadId;                    // +64
    void (*mCallback)(sp<Looper>, Message *);// +72
    void *mContext;                         // +80
    int mTimeoutThreshold;                  // +88
    int mFlags;                             // +92
#else
    void *mQueueMutex;                      // +8
    void *mQueueCond;                       // +12
    int mWakeEventFd;                       // +16
    int mRunning;                           // +20
    void *mInternalQueue;                   // +24
    uintptr_t mReserved1;                   // +28
    uintptr_t mThreadId;                    // +32
    void (*mCallback)(sp<Looper>, Message *);// +36
    void *mContext;                         // +40
    int mTimeoutThreshold;                  // +44
    int mFlags;                             // +48
#endif

    Looper();
    explicit Looper(bool allowNonCallbacks);
    ~Looper() override;

    static sp<Looper> myLooper();
    static sp<Looper> getMainLooper();
    static void setMainLooper(sp<Looper> looper);
    static void prepare();
    static void prepare(bool allowNonCallbacks);
    static void prepare(void *threadId, sp<Looper> looper);
    static void prepareMainLooper();
    static void prepareMainLooper(sp<Looper> looper);

    uintptr_t getThreadId() const;
    int getWakeFd() const { return mWakeEventFd; }
    void loop();
    void loopOnce();
    void quit(bool safe = false);
    void setContext(void *ctx);
    void *getContext();
    void setTimeoutThreshold(int ms);
    void setCallback(void (*cb)(sp<Looper>, Message *));

    void enqueueAt(Task *task, int64_t due_ms, int what, Handler *owner = nullptr, void *obj = nullptr);
    bool enqueueIfRunning(Task *task, int64_t due_ms, int what, Handler *owner = nullptr, void *obj = nullptr);
    void removeTasks(Handler *owner, Task *task, int what, bool matchTask, bool matchWhat);
    bool hasTasksOrMessages(Handler *owner, Task *task, int what, void *obj, bool matchTask, bool matchWhat);
    int64_t peekNextDelayMs(); // lock-light check: 0 if due now, >0 if future, -1 if empty
    int64_t drainDueTasks(); // executes due tasks and returns ms until next timer (-1 if empty)
    void clearPendingTasks();
    void stop();
};

class Handler : public REF_BASE {
public:
    Looper *mLooper; // +16
    void *mMutex;    // +24
    void *mCond;     // +32

    Handler();
    explicit Handler(sp<Looper> looper);
    ~Handler() override;

    virtual void removeTasksAndMessages();
    virtual void dispatchMessage(Message *msg);
    virtual void handleMessage(Message *msg);
    virtual void handleRecycleMessage(Message *msg);

    sp<Looper> getLooper() const;
    bool postAtTime(Task *task, long long uptimeMillis, int what);
    bool postDelayed(Task *task, long long delayMillis, int what);
    bool postAndWait(Task *task);
    bool run(Task *task);
    void removeTask(Task *task);
    void removeMessages(int what);
    bool hasMessages(int what, void *obj);
    bool hasTasks(Task *task, void *obj);
    bool sendMessageAtTime(int what, int arg1, int arg2, void *obj, long long uptimeMillis, int flags);
    bool sendMessageDelayed(int what, int arg1, int arg2, void *obj, long long delayMillis, int flags);
};

class Thread {
public:
    bool mRunning = false;                    // +8
    void *mThread = nullptr;                  // +16
    int mPriority = 0;                        // +24
    void (*mReleaseFunc)(Thread *) = nullptr; // +32
    std::string mName;                        // +40
    void *mMutex = nullptr;                   // +72
    void *mCond = nullptr;                    // +80

    Thread();
    Thread(const std::string &name, int priority, void (*releaseFunc)(Thread *));
    virtual ~Thread();
    virtual int getStackSize() const;
    virtual int getPriority() const;
    virtual void start();
    virtual void run();
};

void ReleaseThread(Thread *thread);
std::string newThreadName(const std::string &prefix, int idx);

class HandlerThread : public Thread {
public:
    sp<Looper> mLooper; // +88

    HandlerThread(const std::string &name, void (*releaseFunc)(Thread *));
    HandlerThread(const std::string &name, int priority, void (*releaseFunc)(Thread *));
    ~HandlerThread() override;

    void start() override;
    void run() override;
    void stop();
    sp<Looper> getLooper();
};

class ThreadPoolTask : public Task {
public:
    std::string mGroup;        // +16
    std::string mName;         // +48
    Task *mInnerTask = nullptr;// +80

    ThreadPoolTask();
    explicit ThreadPoolTask(Task *task);
    ThreadPoolTask(const std::string &group, const std::string &name, Function<void ()> fn);
    ThreadPoolTask(const std::string &group, const std::string &name, Task *task);
    ~ThreadPoolTask() override;

    void run() override;
    virtual void runTask();
};

class ThreadPool {
public:
    void *mImpl;
    uint64_t mReserved[24] = {};

    ThreadPool();
    ThreadPool(const std::string &name, int coreSize, int maxSize, size_t idleTimeoutMs);
    ~ThreadPool();
    static ThreadPool *instance();
    void execute(Function<void ()> fn);
    void execute(const std::string &group, const std::string &name, Function<void ()> fn);
    void execute(ThreadPoolTask *task);
    bool removeTask(ThreadPoolTask *task);
    void removeTaskGroup(const std::string &group);
    void shutdown();
    void tryCleanup();
    void addCoreWorker();
    void addDynamicWorker();
    void removeWorker(Worker *worker);
};

struct AppContextOpaque {
    void *vptr_placeholder = nullptr; // +0
    std::string appid;                // +8 (matches JQuick::getAppid offset +8!)
    std::string workspace;
    std::string dataDir;
};

struct RuntimeOpaque {
    void *vptr_placeholder = nullptr; // +0
    Handler *mainHandler = nullptr;   // +8 (matches getJSLooper deref [opaque + 8]!)
    sp<Looper> mainLooper;
    sp<Handler> mainHandlerSp;
};

enum LifecycleState : int {
    LifecycleOnCreate = 0,
    LifecycleOnLaunch = 1,
    LifecycleOnShow = 2,
    LifecycleOnHide = 3,
    LifecycleOnDestroy = 4,
};

using AppLifecycleCallback = void (*)(LifecycleState, const std::string &);
void registerAppLifecycle(AppLifecycleCallback cb);
void unregisterAppLifecycle(AppLifecycleCallback cb);
void notifyAppLifecycle(LifecycleState state, const std::string &appid);

void setScreenFlip(bool flip);
bool isScreenFlipped();
void registerScreenFlippedCallback(void (*cb)(bool));

using StartAppFunc = void (*)(const std::string &, const std::string &, const std::map<std::string, std::string> &);
using CloseAppFunc = void (*)(const std::string &, bool);
using StartTextEditHook = std::function<bool(
    JSContext *ctx,
    const std::string &uuid,
    const std::string &initText,
    const std::string &placeholder,
    int32_t maxLen,
    int initialPage,
    std::function<void(const std::string &id, const std::string &jsonPayload)> onFinish)>;
using CloseTextEditHook = std::function<bool(JSContext *ctx, const std::string &uuid)>;
using SeekbarDraggingQueryFn = bool (*)(JSContext *ctx);
using CompatAuditObjectHookFn = void (*)(JSContext *ctx, JSValueConst obj, const char *scopeLabel);
void registerTextEditHooks(StartTextEditHook startFn, CloseTextEditHook closeFn);
StartTextEditHook getStartTextEditHook();
CloseTextEditHook getCloseTextEditHook();
void setSliderEchoSuppression(bool enabled);
bool isSliderEchoSuppressionEnabled();
void registerSeekbarDraggingQuery(SeekbarDraggingQueryFn fn);
bool isContextDraggingSeekbar(JSContext *ctx);
void registerCompatAuditObjectHook(CompatAuditObjectHookFn fn);
void invokeCompatAuditObjectHook(JSContext *ctx, JSValueConst obj, const char *scopeLabel);

// JSAPI JSONL Flight Recorder & Host Replayer
extern std::atomic<uint8_t> g_jsapiTraceFlags;
inline bool isJsapiTraceActive() {
    return g_jsapiTraceFlags.load(std::memory_order_relaxed) != 0;
}
inline bool isJsapiRecordActive() {
    return (g_jsapiTraceFlags.load(std::memory_order_relaxed) & 1u) != 0;
}
inline bool isJsapiReplayActive() {
    return (g_jsapiTraceFlags.load(std::memory_order_relaxed) & 2u) != 0;
}
void initJsapiTraceFromEnv();
bool startJsapiRecord(const std::string &jsonlPath);
bool startJsapiReplay(JSContext *parseCtx, const std::string &jsonlPath, std::string &outErr);
void stopJsapiTrace();
std::string exportJsapiTraceStatusJson();
void recordJsapiSyncCall(JSContext *ctx, const char *modName, const char *memberName,
                         bool isSetter, int argc, JSValueConst *argv, JSValueConst retVal);
bool tryReplayJsapiSyncCall(JSContext *ctx, const char *modName, const char *memberName,
                            int argc, JSValueConst *argv, JSValue &outRet);
void recordJsapiAsyncCall(JSContext *ctx, const char *modName, const char *memberName,
                          uint32_t cbId, const std::string &paramsJson);
void recordJsapiAsyncCallback(JSContext *ctx, uint32_t cbId, const std::string &payloadJson);
bool tryReplayJsapiAsyncCall(const char *modName, const char *memberName,
                             std::string &outPayloadJson);
void recordJsapiSignalEvent(JSContext *ctx, const char *kind, const char *modName,
                            const char *sigName, int argc, JSValueConst *argv);
void registerStartAppFunc(StartAppFunc fn);
void registerStartAppServiceFunc(StartAppFunc fn);
void startApp(const std::string &appid, const std::string &page, const std::map<std::string, std::string> &params);
void startAppService(const std::string &appid, const std::string &page, const std::map<std::string, std::string> &params);
void registerCloseAppFunc(CloseAppFunc fn);
void closeAppForce(const std::string &appid, bool force);
void closeApp(const std::string &appid);
std::string getTopApp();
void setTopApp(const std::string &appid);
std::string getPreviousAppId(const std::string &appid);
void setPreviousAppId(const std::string &appid, const std::string &prevAppid);
std::string getCurrentPageName(const std::string &appid);
void setCurrentPageName(const std::string &appid, const std::string &pageName);
void setIsSecondaryStartUp(bool val);
bool isSecondaryStartUp();

enum KeyAction : int {
    KeyDown = 1,
    KeyUp = 2,
};
bool injectKeyEvent(KeyAction action, KeyCode code, int flags);
bool injectKeyEvent(KeyAction action, JKKeyCode code, int flags);
bool injectKeyEvent(KeyAction action, JKKeyCode code, int flags, int a, int b);
void registerInjectKeyEventFunc(bool (*fn)(KeyAction, KeyCode, int));

using PageCreateFinishCallback = void (*)(const std::string &, const std::string &, int64_t);
void registerPageCreateFinishCallback(PageCreateFinishCallback cb);
void unregisterPageCreateFinishCallback(PageCreateFinishCallback cb);
void notifyPageCreateFinish(const std::string &appId, const std::string &pageName, int64_t timeMs);

std::string getAppid(JSContext *ctx);
std::string getDataDir(JSContext *ctx);
std::string getDataDir(const std::string &appid);
void registerGetAppDataDirFunc(std::string (*fn)(const std::string &));
std::string exchangeAppidIfNeeded(const std::string &appid);
void registerExchangeAppidFunc(std::string (*fn)(const std::string &));
std::string getWorkspace(JSContext *ctx);
sp<Looper> getJSLooper(JSRuntime *rt);
sp<Looper> getJSLooper(JSContext *ctx);
bool is_main_jsthread(JSRuntime *rt);
bool is_main_jsthread(JSContext *ctx);
bool is_main_process();
void *getJQuickJSRuntime(JSRuntime *rt);
void *getJQuickJSContext(JSContext *ctx);

int getEnv(std::string &out);
int getEnvInt(const std::string &key, int &out);
int getEnvBool(const std::string &key, bool &out);
int getEnvDouble(const std::string &key, double &out);
int getEnvString(const std::string &key, std::string &out);
int getEnvJson(const std::string &key, std::string &out);
int getCustomEnvInt(const std::string &key, int &out);
int getCustomEnvBool(const std::string &key, bool &out);
int getCustomEnvDouble(const std::string &key, double &out);
int getCustomEnvString(const std::string &key, std::string &out);
int getCustomEnvJson(const std::string &key, std::string &out);
int setCustomEnvInt(const std::string &key, int val);
int setCustomEnvBool(const std::string &key, bool val);
int setCustomEnvDouble(const std::string &key, double val);
int setCustomEnvString(const std::string &key, const std::string &val);
int setCustomEnvJson(const std::string &key, const std::string &val);
int addCustomEnvChangeListener(void (*cb)(const std::string &));
int removeCustomEnvChangeListener(void (*cb)(const std::string &));
std::string exportCustomEnvJson();
bool formatCustomEnvJsValue(const std::string &key, std::string &outJsLiteral);

JQuickCModuleLoaderFn findCModuleLoader(const char *module_name);
std::map<std::string, JQuickCModuleLoaderFn> snapshotCModuleLoaders();
void restoreCModuleLoaders(const std::map<std::string, JQuickCModuleLoaderFn> &loaders);
bool loadNativeJsapiPlugin(const char *so_path);
bool loadNativeJsapiPlugin(const char *so_path, std::string *out_error);
bool loadSystemJsapiPlugin(const char *so_path, void **out_handle = nullptr);
void clearCModuleLoaders();
void pruneAriverContext(JSContext *ctx);
std::string exportAriverDiagJson();

} // namespace JQuick

namespace falcon {
using QJSModuleLoaderStrFn = JSModuleDef *(*)(JSContext *, const std::string &);
void setJSModuleContext(const std::string &appid);
bool hasJSModules(const std::string &appid);
void clearJSModules(const std::string &appid);
JSModuleDef *loadQJSModule(JSContext *ctx, const std::string &moduleName);
JSModuleDef *loadQJSModule(const std::string &appid, JSContext *ctx, const std::string &moduleName);
void recordLibHandle(const std::string &appid, void *handle);
void setPostMessageFunction(bool (*fn)(void (*)(void *, int, char **), void *, int, char **));

class QJSModuleExtension {
public:
    QJSModuleExtension();
    static QJSModuleExtension *singleton();
    void registerModuleLoader(const std::string &moduleName, JQuickCModuleLoaderFn loader);
    void registerModuleLoader(const std::string &moduleName, QJSModuleLoaderStrFn loader);
    void registerModuleLoader(const std::string &appid, const std::string &moduleName, QJSModuleLoaderStrFn loader);
    bool postMessage(void (*cb)(void *, int, char **), void *opaque, int argc, char **argv);
};
} // namespace falcon

namespace ariver {
namespace iot {

enum APIStatus : int {
    API_OK = 0,
    API_ERR = 1,
};

using AriverJsapiHandlerFn = void (*)(const std::string &, const std::string &);

class ExtensionProxyBase {
public:
    virtual void registerJSApi(AriverJsapiHandlerFn fn, const std::string &apiName) = 0;
    virtual void registerJSApi(AriverJsapiHandlerFn fn, const std::string &moduleName, const std::string &apiName) = 0;
    virtual void postCallback(const std::string &callbackId, APIStatus status, const std::string &resultJson) = 0;
    virtual void postCallback(const std::string &callbackId, APIStatus status, const std::string &resultJson,
                              const char *buf, unsigned int len, bool freeBuf) = 0;
    virtual void sendCustomEvent(const std::string &eventName, const std::string &payloadJson) = 0;
    virtual void sendCustomEvent(const std::string &moduleName, const std::string &eventName, const std::string &payloadJson) = 0;
    virtual void sendAppEvent(const std::string &appId, const std::string &eventName, const std::string &payloadJson) = 0;
    virtual void sendAppEvent(const std::string &appId, const std::string &moduleName,
                              const std::string &eventName, const std::string &payloadJson) = 0;
};

class ExtensionProxy : public ExtensionProxyBase {
public:
    class IExtensionProxy {
    public:
        virtual ~IExtensionProxy() = default;
    };

    ExtensionProxy();
    static ExtensionProxy *instance();
    void registerProxy(IExtensionProxy *proxy);

    void registerJSApi(AriverJsapiHandlerFn fn, const std::string &apiName) override;
    void registerJSApi(AriverJsapiHandlerFn fn, const std::string &moduleName, const std::string &apiName) override;
    void postCallback(const std::string &callbackId, APIStatus status, const std::string &resultJson) override;
    void postCallback(const std::string &callbackId, APIStatus status, const std::string &resultJson,
                      const char *buf, unsigned int len, bool freeBuf) override;
    void sendCustomEvent(const std::string &eventName, const std::string &payloadJson) override;
    void sendCustomEvent(const std::string &moduleName, const std::string &eventName, const std::string &payloadJson) override;
    void sendAppEvent(const std::string &appId, const std::string &eventName, const std::string &payloadJson) override;
    void sendAppEvent(const std::string &appId, const std::string &moduleName,
                      const std::string &eventName, const std::string &payloadJson) override;

private:
    // Matches stock libjsapi_proxy.so ExtensionProxy object layout (24-byte std::map + mDelegate at +28 on ILP32)
    uintptr_t mReservedMap[6]{};
    IExtensionProxy *mDelegate = nullptr;
};

static_assert(sizeof(void *) != 4 || sizeof(ExtensionProxy) == 32,
              "X5 stock ExtensionProxy ABI size mismatch");

ExtensionProxyBase *getJSApiExtensionProxy();

} // namespace iot
} // namespace ariver

ariver::iot::ExtensionProxyBase *getExtensionProxy();

void jq_dump_error(JSContext *ctx);
bool jq_eval_binary_with_exc(JSContext *ctx, const uint8_t *buf, unsigned long len);
JSValue jq_call_return(JSContext *ctx, JSValue fn, const std::vector<JSValue> &args, JSValue thisObj);
void jq_call_void(JSContext *ctx, JSValue fn, const std::vector<JSValue> &args, JSValue thisObj);
JSValue jq_bind_obj_func(JSContext *ctx, JSValue obj, const std::string &name);

#include "jquick/jq_object_tpl.h"

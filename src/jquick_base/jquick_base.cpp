// SPDX-License-Identifier: MIT
#include "jquick/jquick_abi.h"

#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <unistd.h>

extern "C" {

int32_t jquick_atomic_inc(volatile int32_t *ptr) {
    return __atomic_fetch_add(ptr, 1, __ATOMIC_SEQ_CST);
}

int32_t jquick_atomic_dec(volatile int32_t *ptr) {
    return __atomic_fetch_sub(ptr, 1, __ATOMIC_SEQ_CST);
}

int32_t jquick_atomic_add(int32_t delta, volatile int32_t *ptr) {
    return __atomic_fetch_add(ptr, delta, __ATOMIC_SEQ_CST);
}

bool jquick_atomic_cas(int32_t oldval, int32_t newval, volatile int32_t *ptr) {
    int32_t expected = oldval;
    bool ok = __atomic_compare_exchange_n(ptr, &expected, newval, false,
                                          __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return !ok;
}

int32_t jquick_atomic_acquire_load(volatile const int32_t *ptr) {
    return __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
}

int32_t jquick_atomic_release_load(volatile const int32_t *ptr) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return *ptr;
}

void jquick_atomic_acquire_store(int32_t val, volatile int32_t *ptr) {
    *ptr = val;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void jquick_atomic_release_store(int32_t val, volatile int32_t *ptr) {
    __atomic_store_n(ptr, val, __ATOMIC_RELEASE);
}

bool jquick_atomic_acquire_cas(int32_t oldval, int32_t newval, volatile int32_t *ptr) {
    int32_t expected = oldval;
    bool ok = __atomic_compare_exchange_n(ptr, &expected, newval, false,
                                          __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE);
    return !ok;
}

bool jquick_atomic_release_cas(int32_t oldval, int32_t newval, volatile int32_t *ptr) {
    int32_t expected = oldval;
    bool ok = __atomic_compare_exchange_n(ptr, &expected, newval, false,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return !ok;
}

int32_t jquick_atomic_and(int32_t val, volatile int32_t *ptr) {
    return __atomic_fetch_and(ptr, val, __ATOMIC_SEQ_CST);
}

int32_t jquick_atomic_or(int32_t val, volatile int32_t *ptr) {
    return __atomic_fetch_or(ptr, val, __ATOMIC_SEQ_CST);
}

void *jquick_mutex_create(void) {
    auto *m = static_cast<pthread_mutex_t *>(malloc(sizeof(pthread_mutex_t)));
    if (!m) return nullptr;
    if (pthread_mutex_init(m, nullptr) != 0) {
        free(m);
        return nullptr;
    }
    return m;
}

void jquick_mutex_destroy(void *mutex) {
    if (!mutex) return;
    pthread_mutex_destroy(static_cast<pthread_mutex_t *>(mutex));
    free(mutex);
}

int jquick_mutex_lock(void *mutex) {
    if (!mutex) return -1;
    return pthread_mutex_lock(static_cast<pthread_mutex_t *>(mutex));
}

int jquick_mutex_unlock(void *mutex) {
    if (!mutex) return -1;
    return pthread_mutex_unlock(static_cast<pthread_mutex_t *>(mutex));
}

void *jquick_condition_create(void) {
    auto *c = static_cast<pthread_cond_t *>(malloc(sizeof(pthread_cond_t)));
    if (!c) return nullptr;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    int rc = pthread_cond_init(c, &attr);
    pthread_condattr_destroy(&attr);
    if (rc != 0) {
        free(c);
        return nullptr;
    }
    return c;
}

void jquick_condition_destroy(void *cond) {
    if (!cond) return;
    pthread_cond_destroy(static_cast<pthread_cond_t *>(cond));
    free(cond);
}

int jquick_condition_signal(void *cond) {
    if (!cond) return -1;
    return pthread_cond_signal(static_cast<pthread_cond_t *>(cond));
}

int jquick_condition_broadcast(void *cond) {
    if (!cond) return -1;
    return pthread_cond_broadcast(static_cast<pthread_cond_t *>(cond));
}

int jquick_condition_wait(void *cond, void *mutex) {
    if (!cond || !mutex) return -1;
    return pthread_cond_wait(static_cast<pthread_cond_t *>(cond),
                             static_cast<pthread_mutex_t *>(mutex));
}

int jquick_condition_wait_with_timeout(void *cond, void *mutex, int32_t timeout_ms) {
    if (!cond || !mutex) return -1;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (timeout_ms > 0) {
        ts.tv_sec += timeout_ms / 1000;
        ts.tv_nsec += static_cast<long>(timeout_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
    }
    return pthread_cond_timedwait(static_cast<pthread_cond_t *>(cond),
                                  static_cast<pthread_mutex_t *>(mutex), &ts);
}

void *jquick_thread_create_with_stack_size(const char *name, void *(*fn)(void *), void *arg, int stack_size) {
    auto *th = static_cast<pthread_t *>(malloc(sizeof(pthread_t)));
    if (!th) return nullptr;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (stack_size >= 65536) {
        pthread_attr_setstacksize(&attr, static_cast<size_t>(stack_size));
    }
    int rc = pthread_create(th, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(th);
        return nullptr;
    }
    if (name && name[0]) {
        char short_name[16];
        snprintf(short_name, sizeof(short_name), "%s", name);
        pthread_setname_np(*th, short_name);
    }
    return th;
}

void *jquick_thread_create(const char *name, void *(*fn)(void *), void *arg) {
    return jquick_thread_create_with_stack_size(name, fn, arg, 0);
}

int jquick_thread_destroy(void *thread) {
    if (!thread) return -1;
    free(thread);
    return 0;
}

uintptr_t jquick_thread_get_current(void) {
    return static_cast<uintptr_t>(pthread_self());
}

void jquick_thread_set_current_name(const char *name) {
    if (!name) return;
    char short_name[16];
    snprintf(short_name, sizeof(short_name), "%s", name);
    pthread_setname_np(pthread_self(), short_name);
}

void jquick_thread_set_name(void *thread, const char *name) {
    if (!thread || !name) return;
    char short_name[16];
    snprintf(short_name, sizeof(short_name), "%s", name);
    pthread_setname_np(*static_cast<pthread_t *>(thread), short_name);
}

void jquick_thread_set_priority(void * /*thread*/, int /*priority*/) {
    // Non-RT Linux default scheduling policy; intentionally no-op.
}

int64_t jquick_get_current_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL +
           static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

int64_t jquick_get_current_time_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL +
           static_cast<int64_t>(ts.tv_nsec);
}

int64_t jquick_get_real_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL +
           static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

void jquick_sleep(int32_t ms) {
    if (ms <= 0) return;
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    nanosleep(&req, nullptr);
}

void jquick_compiler_barrier(void) {
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
}

void jquick_memory_barrier(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

} // extern "C"

namespace JQuick {

weakref_impl::~weakref_impl() = default;

void weakref_impl::deref_weak() {
    if (jquick_atomic_dec(&mWeak) == 1) {
        delete this;
    }
}

REF_BASE::REF_BASE() : mRefs(new weakref_impl(this)) {}

REF_BASE::~REF_BASE() {
    if (mRefs) {
        if (mRefs->mBase == this) {
            mRefs->mBase = nullptr;
        }
        if (jquick_atomic_acquire_load(&mRefs->mStrong) == 0 &&
            jquick_atomic_acquire_load(&mRefs->mWeak) == 0) {
            delete mRefs;
        }
        mRefs = nullptr;
    }
}

void REF_BASE::UNREF() {
    decStrong();
}

Task::~Task() = default;

void Task::tryCleanup() {
    if (mAutoCleanup) {
        delete this;
    }
}

FunctionImplBase::~FunctionImplBase() = default;

uint32_t JenkinsHashMix(uint32_t hash, uint32_t data) {
    hash += data;
    hash += (hash << 10);
    hash ^= (hash >> 6);
    return hash;
}

uint32_t JenkinsHashWhiten(uint32_t hash) {
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);
    return hash;
}

uint32_t JenkinsHashMixBytes(uint32_t hash, const uint8_t *bytes, uint32_t size) {
    hash = JenkinsHashMix(hash, size);
    uint32_t i = 0;
    while (i + 4 <= size) {
        uint32_t v = static_cast<uint32_t>(bytes[i]) |
                     (static_cast<uint32_t>(bytes[i + 1]) << 8) |
                     (static_cast<uint32_t>(bytes[i + 2]) << 16) |
                     (static_cast<uint32_t>(bytes[i + 3]) << 24);
        hash = JenkinsHashMix(hash, v);
        i += 4;
    }
    uint32_t rem = size & 3;
    if (rem != 0) {
        uint32_t v = bytes[i];
        if (rem >= 2) v |= static_cast<uint32_t>(bytes[i + 1]) << 8;
        if (rem == 3) v |= static_cast<uint32_t>(bytes[i + 2]) << 16;
        hash = JenkinsHashMix(hash, v);
    }
    return hash;
}

uint32_t JenkinsHashMixShorts(uint32_t hash, const uint16_t *shorts, uint32_t size) {
    hash = JenkinsHashMix(hash, size);
    uint32_t i = 0;
    while (i + 2 <= size) {
        uint32_t v = static_cast<uint32_t>(shorts[i]) |
                     (static_cast<uint32_t>(shorts[i + 1]) << 16);
        hash = JenkinsHashMix(hash, v);
        i += 2;
    }
    if ((size & 1) != 0) {
        hash = JenkinsHashMix(hash, shorts[i]);
    }
    return hash;
}

struct InternalTaskEntry {
    int64_t due_ms;
    int what;
    Task *task;
    uint64_t seq;
    Handler *owner;
    void *obj;
};

struct LooperQueueImpl {
    std::deque<InternalTaskEntry> tasks;
    uint64_t next_seq = 1;
};

static void insertTaskLocked(LooperQueueImpl *q, Task *task, int64_t due_ms, int what,
                             Handler *owner, void *obj) {
    uint64_t seq = q->next_seq++;
    auto it = std::upper_bound(q->tasks.begin(), q->tasks.end(), due_ms,
                               [](int64_t ms, const InternalTaskEntry &item) {
                                   return ms < item.due_ms;
                               });
    q->tasks.insert(it, InternalTaskEntry{due_ms, what, task, seq, owner, obj});
}

static thread_local Looper *tls_looper = nullptr;
static std::mutex g_main_looper_mutex;
static std::map<uintptr_t, sp<Looper>> g_thread_loopers;
static sp<Looper> g_main_looper;

Looper::Looper() : Looper(true) {}

Looper::Looper(bool allowNonCallbacks)
    : mQueueMutex(jquick_mutex_create()),
      mQueueCond(jquick_condition_create()),
      mWakeEventFd(eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)),
      mRunning(1),
      mInternalQueue(new LooperQueueImpl()),
      mReserved1(allowNonCallbacks ? 1U : 0U),
#if INTPTR_MAX == INT64_MAX
      mReserved2(0),
#endif
      mThreadId(jquick_thread_get_current()),
      mCallback(nullptr),
      mContext(nullptr),
      mTimeoutThreshold(0),
      mFlags(allowNonCallbacks ? 1 : 0) {
#if INTPTR_MAX == INT64_MAX
    static_assert(offsetof(Looper, mThreadId) == 64, "Looper::mThreadId ABI offset must be 64");
    static_assert(offsetof(Looper, mContext) == 80, "Looper::mContext ABI offset must be 80");
    static_assert(offsetof(Looper, mTimeoutThreshold) == 88, "Looper::mTimeoutThreshold ABI offset must be 88");
#else
    static_assert(offsetof(Looper, mThreadId) == 32, "Looper::mThreadId 32-bit ABI offset must be 32");
    static_assert(offsetof(Looper, mContext) == 40, "Looper::mContext 32-bit ABI offset must be 40");
    static_assert(offsetof(Looper, mTimeoutThreshold) == 44, "Looper::mTimeoutThreshold 32-bit ABI offset must be 44");
#endif
    if (!tls_looper) tls_looper = this;
}

Looper::~Looper() {
    if (tls_looper == this) tls_looper = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        for (auto it = g_thread_loopers.begin(); it != g_thread_loopers.end(); ) {
            if (it->second.get() == this) {
                it = g_thread_loopers.erase(it);
            } else {
                ++it;
            }
        }
    }
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    if (q) {
        for (auto &st : q->tasks) {
            if (st.task) st.task->tryCleanup();
        }
        delete q;
    }
    if (mWakeEventFd >= 0) close(mWakeEventFd);
    jquick_condition_destroy(mQueueCond);
    jquick_mutex_destroy(mQueueMutex);
}

sp<Looper> Looper::myLooper() {
    uintptr_t tid = jquick_thread_get_current();
    {
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        auto it = g_thread_loopers.find(tid);
        if (it != g_thread_loopers.end()) return it->second;
    }
    if (tls_looper && tls_looper->getThreadId() == tid) {
        return sp<Looper>(tls_looper);
    }
    return sp<Looper>();
}

sp<Looper> Looper::getMainLooper() {
    std::lock_guard<std::mutex> lk(g_main_looper_mutex);
    if (g_main_looper.get()) return g_main_looper;
    return sp<Looper>(tls_looper);
}

static void replaceThreadLooperLocked(uintptr_t tid, const sp<Looper> &looper, sp<Looper> &outOld) {
    auto it = g_thread_loopers.find(tid);
    if (it != g_thread_loopers.end()) {
        if (it->second.get() != looper.get()) {
            outOld = std::move(it->second);
            it->second = looper;
        }
    } else {
        g_thread_loopers.emplace(tid, looper);
    }
}

void Looper::setMainLooper(sp<Looper> looper) {
    uintptr_t tid = jquick_thread_get_current();
    sp<Looper> oldMain;
    sp<Looper> oldThread;
    {
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        if (g_main_looper.get() != looper.get()) {
            oldMain = std::move(g_main_looper);
            g_main_looper = looper;
        }
        tls_looper = looper.get();
        if (looper.get()) {
            replaceThreadLooperLocked(tid, looper, oldThread);
        }
    }
}

void Looper::prepare() {
    prepare(true);
}

void Looper::prepare(bool allowNonCallbacks) {
    uintptr_t tid = jquick_thread_get_current();
    if (!tls_looper) {
        sp<Looper> l(new Looper(allowNonCallbacks));
        sp<Looper> oldThread;
        {
            std::lock_guard<std::mutex> lk(g_main_looper_mutex);
            replaceThreadLooperLocked(tid, l, oldThread);
        }
    }
}

void Looper::prepare(void *threadId, sp<Looper> looper) {
    sp<Looper> oldThread;
    {
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        replaceThreadLooperLocked(reinterpret_cast<uintptr_t>(threadId), looper, oldThread);
    }
}

void Looper::prepareMainLooper() {
    prepare(false);
    sp<Looper> cur = myLooper();
    sp<Looper> oldMain;
    {
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        if (g_main_looper.get() != cur.get()) {
            oldMain = std::move(g_main_looper);
            g_main_looper = cur;
        }
    }
}

void Looper::prepareMainLooper(sp<Looper> looper) {
    uintptr_t tid = looper.get() ? looper->getThreadId() : jquick_thread_get_current();
    sp<Looper> oldMain;
    sp<Looper> oldThread;
    {
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        replaceThreadLooperLocked(tid, looper, oldThread);
        if (g_main_looper.get() != looper.get()) {
            oldMain = std::move(g_main_looper);
            g_main_looper = looper;
        }
    }
}

uintptr_t Looper::getThreadId() const {
    return mThreadId;
}

void Looper::setContext(void *ctx) {
    mContext = ctx;
}

void *Looper::getContext() {
    return mContext;
}

void Looper::setTimeoutThreshold(int ms) {
    mTimeoutThreshold = ms;
}

void Looper::setCallback(void (*cb)(sp<Looper>, Message *)) {
    mCallback = cb;
}

void Looper::loopOnce() {
    int64_t waitMs = drainDueTasks();
    if (__atomic_load_n(&mRunning, __ATOMIC_ACQUIRE) == 0) return;
    if (waitMs == 0) return;
    jquick_mutex_lock(mQueueMutex);
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    bool shouldWait = (__atomic_load_n(&mRunning, __ATOMIC_ACQUIRE) != 0) &&
                      (!q || q->tasks.empty() || q->tasks.front().due_ms > jquick_get_current_time());
    if (shouldWait) {
        if (waitMs > 0) {
            jquick_condition_wait_with_timeout(mQueueCond, mQueueMutex,
                                               static_cast<int32_t>(std::min<int64_t>(waitMs, 5000)));
        } else {
            jquick_condition_wait(mQueueCond, mQueueMutex);
        }
    }
    jquick_mutex_unlock(mQueueMutex);
}

void Looper::loop() {
    while (__atomic_load_n(&mRunning, __ATOMIC_ACQUIRE) != 0) {
        loopOnce();
    }
}

void Looper::quit(bool /*safe*/) {
    stop();
}

void Looper::enqueueAt(Task *task, int64_t due_ms, int what, Handler *owner, void *obj) {
    if (!task) return;
    jquick_mutex_lock(mQueueMutex);
    if (__atomic_load_n(&mRunning, __ATOMIC_ACQUIRE) == 0) {
        jquick_mutex_unlock(mQueueMutex);
        task->tryCleanup();
        return;
    }
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    insertTaskLocked(q, task, due_ms, what, owner, obj);
    jquick_condition_signal(mQueueCond);
    jquick_mutex_unlock(mQueueMutex);
    if (mWakeEventFd >= 0) {
        uint64_t one = 1;
        (void)write(mWakeEventFd, &one, sizeof(one));
    }
}

bool Looper::enqueueIfRunning(Task *task, int64_t due_ms, int what, Handler *owner, void *obj) {
    if (!task) return false;
    jquick_mutex_lock(mQueueMutex);
    if (__atomic_load_n(&mRunning, __ATOMIC_RELAXED) == 0) {
        jquick_mutex_unlock(mQueueMutex);
        return false;
    }
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    insertTaskLocked(q, task, due_ms, what, owner, obj);
    jquick_condition_signal(mQueueCond);
    jquick_mutex_unlock(mQueueMutex);
    if (mWakeEventFd >= 0) {
        uint64_t one = 1;
        (void)write(mWakeEventFd, &one, sizeof(one));
    }
    return true;
}

void Looper::removeTasks(Handler *owner, Task *task, int what, bool matchTask, bool matchWhat) {
    std::deque<InternalTaskEntry> removed;
    jquick_mutex_lock(mQueueMutex);
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    if (q) {
        for (auto it = q->tasks.begin(); it != q->tasks.end(); ) {
            bool ok = (!owner || it->owner == owner);
            if (ok && matchTask && it->task != task) ok = false;
            if (ok && matchWhat && it->what != what) ok = false;
            if (ok) {
                removed.push_back(*it);
                it = q->tasks.erase(it);
            } else {
                ++it;
            }
        }
    }
    jquick_mutex_unlock(mQueueMutex);
    for (auto &st : removed) {
        if (st.task) st.task->tryCleanup();
    }
}

bool Looper::hasTasksOrMessages(Handler *owner, Task *task, int what, void *obj,
                                bool matchTask, bool matchWhat) {
    jquick_mutex_lock(mQueueMutex);
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    bool found = false;
    if (q) {
        for (const auto &it : q->tasks) {
            if (owner && it.owner != owner) continue;
            if (matchTask && it.task != task) continue;
            if (matchWhat && it.what != what) continue;
            if (obj && it.obj != obj) continue;
            found = true;
            break;
        }
    }
    jquick_mutex_unlock(mQueueMutex);
    return found;
}

int64_t Looper::peekNextDelayMs() {
    if (mWakeEventFd >= 0) {
        uint64_t val = 0;
        while (read(mWakeEventFd, &val, sizeof(val)) > 0) {}
    }
    int64_t wait_ms = -1;
    const int64_t now = jquick_get_current_time();
    jquick_mutex_lock(mQueueMutex);
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    if (q && !q->tasks.empty()) {
        int64_t rem = q->tasks.front().due_ms - now;
        wait_ms = rem > 0 ? rem : 0;
    }
    jquick_mutex_unlock(mQueueMutex);
    return wait_ms;
}

int64_t Looper::drainDueTasks() {
    if (mWakeEventFd >= 0) {
        uint64_t val = 0;
        while (read(mWakeEventFd, &val, sizeof(val)) > 0) {}
    }
    const int64_t batch_now = jquick_get_current_time();
    jquick_mutex_lock(mQueueMutex);
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    const uint64_t max_seq = q ? q->next_seq : 0;
    jquick_mutex_unlock(mQueueMutex);

    for (;;) {
        Task *next_task = nullptr;
        int64_t wait_ms = -1;

        jquick_mutex_lock(mQueueMutex);
        q = static_cast<LooperQueueImpl *>(mInternalQueue);
        if (q && !q->tasks.empty()) {
            for (auto it = q->tasks.begin(); it != q->tasks.end() && it->due_ms <= batch_now; ++it) {
                if (it->seq < max_seq) {
                    next_task = it->task;
                    q->tasks.erase(it);
                    break;
                }
            }
            if (!next_task && !q->tasks.empty()) {
                int64_t rem = q->tasks.front().due_ms - jquick_get_current_time();
                wait_ms = rem > 0 ? rem : 0;
            }
        }
        jquick_mutex_unlock(mQueueMutex);

        if (!next_task) {
            return wait_ms;
        }
        next_task->run();
        next_task->tryCleanup();
    }
}

void Looper::clearPendingTasks() {
    if (mWakeEventFd >= 0) {
        uint64_t val = 0;
        while (read(mWakeEventFd, &val, sizeof(val)) > 0) {}
    }
    std::deque<InternalTaskEntry> drained;
    jquick_mutex_lock(mQueueMutex);
    auto *q = static_cast<LooperQueueImpl *>(mInternalQueue);
    if (q) {
        drained.swap(q->tasks);
    }
    jquick_mutex_unlock(mQueueMutex);

    for (auto &st : drained) {
        if (st.task) {
            st.task->tryCleanup();
        }
    }
}

void Looper::stop() {
    jquick_mutex_lock(mQueueMutex);
    __atomic_store_n(&mRunning, 0, __ATOMIC_RELEASE);
    jquick_condition_broadcast(mQueueCond);
    jquick_mutex_unlock(mQueueMutex);
    clearPendingTasks();
}

Handler::Handler()
    : mLooper(tls_looper),
      mMutex(jquick_mutex_create()),
      mCond(jquick_condition_create()) {
    if (mLooper) mLooper->incStrong();
}

Handler::Handler(sp<Looper> looper)
    : mLooper(looper.get()),
      mMutex(jquick_mutex_create()),
      mCond(jquick_condition_create()) {
    if (mLooper) mLooper->incStrong();
}

Handler::~Handler() {
    if (mLooper) mLooper->decStrong();
    jquick_condition_destroy(mCond);
    jquick_mutex_destroy(mMutex);
}

sp<Looper> Handler::getLooper() const {
    return sp<Looper>(mLooper);
}

void Handler::removeTasksAndMessages() {
    if (mLooper) mLooper->removeTasks(this, nullptr, 0, false, false);
}

void Handler::dispatchMessage(Message *msg) {
    if (!msg) return;
    if (msg->callback) {
        msg->callback->run();
    } else {
        handleMessage(msg);
    }
}

void Handler::handleMessage(Message * /*msg*/) {}

void Handler::handleRecycleMessage(Message * /*msg*/) {}

bool Handler::postAtTime(Task *task, long long uptimeMillis, int what) {
    if (!mLooper || !task) return false;
    mLooper->enqueueAt(task, uptimeMillis > 0 ? uptimeMillis : 0, what, this, nullptr);
    return true;
}

bool Handler::postDelayed(Task *task, long long delayMillis, int what) {
    if (!mLooper || !task) return false;
    int64_t due = jquick_get_current_time() + (delayMillis > 0 ? delayMillis : 0);
    mLooper->enqueueAt(task, due, what, this, nullptr);
    return true;
}

namespace {
struct SyncBarrierState {
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
};

class SyncBarrierTask : public Task {
public:
    Task *mInner;
    std::shared_ptr<SyncBarrierState> mState;

    SyncBarrierTask(Task *inner, std::shared_ptr<SyncBarrierState> state)
        : mInner(inner), mState(std::move(state)) {
        mAutoCleanup = true;
    }

    void run() override {
        Task *inner = mInner;
        mInner = nullptr;
        if (inner) {
            inner->run();
            inner->tryCleanup();
        }
        if (mState) {
            auto st = std::move(mState);
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->done = true;
            }
            st->cv.notify_all();
        }
    }

    void tryCleanup() override {
        if (mInner) {
            Task *inner = mInner;
            mInner = nullptr;
            inner->tryCleanup();
        }
        if (mState) {
            auto st = std::move(mState);
            {
                std::lock_guard<std::mutex> lk(st->mtx);
                st->done = true;
            }
            st->cv.notify_all();
        }
        if (mAutoCleanup) {
            delete this;
        }
    }
};
} // namespace

bool Handler::postAndWait(Task *task) {
    if (!mLooper || !task) return false;
    if (jquick_thread_get_current() == mLooper->getThreadId()) {
        if (__atomic_load_n(&mLooper->mRunning, __ATOMIC_ACQUIRE) == 0) {
            task->tryCleanup();
            return false;
        }
        task->run();
        task->tryCleanup();
        return true;
    }
    auto state = std::make_shared<SyncBarrierState>();
    auto *barrier = new SyncBarrierTask(task, state);
    if (!mLooper->enqueueIfRunning(barrier, jquick_get_current_time(), 0)) {
        barrier->mInner = nullptr;
        barrier->mState.reset();
        delete barrier;
        task->tryCleanup();
        return false;
    }
    std::unique_lock<std::mutex> lk(state->mtx);
    state->cv.wait(lk, [&]() { return state->done; });
    return true;
}

void Handler::removeTask(Task *task) {
    if (mLooper) mLooper->removeTasks(this, task, 0, true, false);
}

void Handler::removeMessages(int what) {
    if (mLooper) mLooper->removeTasks(this, nullptr, what, false, true);
}

bool Handler::hasMessages(int what, void *obj) {
    return mLooper && mLooper->hasTasksOrMessages(this, nullptr, what, obj, false, true);
}

bool Handler::hasTasks(Task *task, void *obj) {
    return mLooper && mLooper->hasTasksOrMessages(this, task, 0, obj, true, false);
}

bool Handler::sendMessageAtTime(int what, int arg1, int arg2, void *obj, long long uptimeMillis, int flags) {
    if (!mLooper) return false;
    class MsgTask : public Task {
    public:
        sp<Handler> owner;
        Message msg;
        MsgTask(Handler *h, int w, int a1, int a2, void *o, long long when, int fl)
            : owner(h) {
            msg.what = w;
            msg.arg1 = a1;
            msg.arg2 = a2;
            msg.obj = o;
            msg.when = when;
            msg.flags = fl;
            msg.target = owner;
        }
        void run() override {
            if (owner.get()) owner->dispatchMessage(&msg);
        }
        void tryCleanup() override {
            if (owner.get()) owner->handleRecycleMessage(&msg);
            Task::tryCleanup();
        }
    };
    auto *t = new MsgTask(this, what, arg1, arg2, obj, uptimeMillis, flags);
    mLooper->enqueueAt(t, uptimeMillis > 0 ? uptimeMillis : 0, what, this, obj);
    return true;
}

bool Handler::sendMessageDelayed(int what, int arg1, int arg2, void *obj, long long delayMillis, int flags) {
    return sendMessageAtTime(what, arg1, arg2, obj,
                             jquick_get_current_time() + (delayMillis > 0 ? delayMillis : 0), flags);
}

bool Handler::run(Task *task) {
    if (!mLooper || !task) return false;
    if (jquick_thread_get_current() == mLooper->getThreadId()) {
        if (__atomic_load_n(&mLooper->mRunning, __ATOMIC_ACQUIRE) == 0) {
            task->tryCleanup();
            return false;
        }
        task->run();
        task->tryCleanup();
        return true;
    }
    // Stock libJQuickBase.so ABI: cross-thread Handler::run posts asynchronously via postDelayed(task, 0, -1),
    // preventing AB-BA deadlocks when worker threads emit JQSignals while holding observer mutexes.
    return postDelayed(task, 0, -1);
}

namespace {
struct DetachedFnRunner {
    Function<void ()> fn;
};

void *detached_pool_worker(void *arg) {
    auto *runner = static_cast<DetachedFnRunner *>(arg);
    runner->fn();
    delete runner;
    return nullptr;
}
} // namespace

ThreadPool::ThreadPool() : mImpl(nullptr) {}
ThreadPool::ThreadPool(const std::string & /*name*/, int /*coreSize*/, int /*maxSize*/, size_t /*idleTimeoutMs*/)
    : mImpl(nullptr) {}
ThreadPool::~ThreadPool() = default;

ThreadPool *ThreadPool::instance() {
    static ThreadPool sPool;
    return &sPool;
}

void ThreadPool::execute(Function<void ()> fn) {
    execute("", "jq_pool", fn);
}

void ThreadPool::execute(const std::string & /*group*/, const std::string &name, Function<void ()> fn) {
    auto *runner = new DetachedFnRunner{fn};
    void *th = jquick_thread_create(name.empty() ? "jq_pool" : name.c_str(), detached_pool_worker, runner);
    jquick_thread_destroy(th);
}

static void *detached_task_worker(void *arg) {
    auto *t = static_cast<ThreadPoolTask *>(arg);
    if (t) {
        t->run();
        t->tryCleanup();
    }
    return nullptr;
}

void ThreadPool::execute(ThreadPoolTask *task) {
    if (!task) return;
    const char *nm = task->mName.empty() ? "jq_task" : task->mName.c_str();
    void *th = jquick_thread_create(nm, detached_task_worker, task);
    jquick_thread_destroy(th);
}

bool ThreadPool::removeTask(ThreadPoolTask * /*task*/) { return false; }
void ThreadPool::removeTaskGroup(const std::string & /*group*/) {}
void ThreadPool::shutdown() {}
void ThreadPool::tryCleanup() {}
void ThreadPool::addCoreWorker() {}
void ThreadPool::addDynamicWorker() {}
void ThreadPool::removeWorker(Worker * /*worker*/) {}

ThreadPoolTask::ThreadPoolTask() { mAutoCleanup = true; }
ThreadPoolTask::ThreadPoolTask(Task *task) : mInnerTask(task) { mAutoCleanup = true; }
ThreadPoolTask::ThreadPoolTask(const std::string &group, const std::string &name, Function<void ()> fn)
    : mGroup(group), mName(name) {
    mAutoCleanup = true;
    class FnTask : public Task {
    public:
        Function<void ()> f;
        explicit FnTask(Function<void ()> func) : f(std::move(func)) {}
        void run() override { f(); }
    };
    mInnerTask = new FnTask(std::move(fn));
}
ThreadPoolTask::ThreadPoolTask(const std::string &group, const std::string &name, Task *task)
    : mGroup(group), mName(name), mInnerTask(task) {
    mAutoCleanup = true;
}
ThreadPoolTask::~ThreadPoolTask() {
    if (mInnerTask) {
        mInnerTask->tryCleanup();
        mInnerTask = nullptr;
    }
}
void ThreadPoolTask::runTask() {}
void ThreadPoolTask::run() {
    if (mInnerTask) {
        mInnerTask->run();
        mInnerTask->tryCleanup();
        mInnerTask = nullptr;
    }
    runTask();
}

static void *jquick_thread_entry(void *arg) {
    auto *th = static_cast<Thread *>(arg);
    if (!th) return nullptr;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    // Synchronize with Thread::start() so mThread/mRunning are published before run().
    jquick_mutex_lock(th->mMutex);
    void *handle = th->mThread;
    jquick_mutex_unlock(th->mMutex);
    if (!th->mName.empty()) {
        jquick_thread_set_current_name(th->mName.c_str());
        if (handle) jquick_thread_set_name(handle, th->mName.c_str());
    }
    th->run();
    {
        uintptr_t tid = jquick_thread_get_current();
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        g_thread_loopers.erase(tid);
        tls_looper = nullptr;
    }
    jquick_mutex_lock(th->mMutex);
    th->mRunning = false;
    void *toDestroy = th->mThread;
    th->mThread = nullptr;
    jquick_mutex_unlock(th->mMutex);
    if (toDestroy) {
        jquick_thread_destroy(toDestroy);
    }
    if (th->mReleaseFunc) {
        th->mReleaseFunc(th);
    } else {
        delete th;
    }
    return nullptr;
}

Thread::Thread()
    : mName("jq_thread"),
      mMutex(jquick_mutex_create()),
      mCond(jquick_condition_create()) {
#if INTPTR_MAX == INT64_MAX
    static_assert(offsetof(Thread, mRunning) == 8, "Thread::mRunning ABI offset must be 8");
    static_assert(offsetof(Thread, mThread) == 16, "Thread::mThread ABI offset must be 16");
    static_assert(offsetof(Thread, mPriority) == 24, "Thread::mPriority ABI offset must be 24");
    static_assert(offsetof(Thread, mReleaseFunc) == 32, "Thread::mReleaseFunc ABI offset must be 32");
    static_assert(offsetof(Thread, mName) == 40, "Thread::mName ABI offset must be 40");
    static_assert(offsetof(Thread, mMutex) == 72, "Thread::mMutex ABI offset must be 72");
    static_assert(offsetof(Thread, mCond) == 80, "Thread::mCond ABI offset must be 80");
#else
    static_assert(offsetof(Thread, mRunning) == 4, "Thread::mRunning 32-bit ABI offset must be 4");
    static_assert(offsetof(Thread, mThread) == 8, "Thread::mThread 32-bit ABI offset must be 8");
    static_assert(offsetof(Thread, mPriority) == 12, "Thread::mPriority 32-bit ABI offset must be 12");
    static_assert(offsetof(Thread, mReleaseFunc) == 16, "Thread::mReleaseFunc 32-bit ABI offset must be 16");
    static_assert(offsetof(Thread, mName) == 20, "Thread::mName 32-bit ABI offset must be 20");
    static_assert(offsetof(Thread, mMutex) == 44, "Thread::mMutex 32-bit ABI offset must be 44");
    static_assert(offsetof(Thread, mCond) == 48, "Thread::mCond 32-bit ABI offset must be 48");
#endif
}

Thread::Thread(const std::string &name, int priority, void (*releaseFunc)(Thread *))
    : mPriority(priority),
      mReleaseFunc(releaseFunc),
      mName(name),
      mMutex(jquick_mutex_create()),
      mCond(jquick_condition_create()) {}

Thread::~Thread() {
    if (mThread) {
        jquick_thread_destroy(mThread);
        mThread = nullptr;
    }
    jquick_condition_destroy(mCond);
    jquick_mutex_destroy(mMutex);
}

int Thread::getStackSize() const { return 0; }
int Thread::getPriority() const { return mPriority; }
void Thread::run() {}
void Thread::start() {
    jquick_mutex_lock(mMutex);
    if (!mRunning) {
        const char *name = mName.empty() ? "jq_thread" : mName.c_str();
        int stackSize = getStackSize();
        mThread = (stackSize > 0)
                      ? jquick_thread_create_with_stack_size(name, jquick_thread_entry, this, stackSize)
                      : jquick_thread_create(name, jquick_thread_entry, this);
        if (mThread) {
            int prio = getPriority();
            if (prio >= 1 && prio <= 199) {
                jquick_thread_set_priority(mThread, prio);
            }
            mRunning = true;
        }
    }
    jquick_mutex_unlock(mMutex);
}

void ReleaseThread(Thread *thread) {
    delete thread;
}

std::string newThreadName(const std::string &prefix, int idx) {
    return prefix + "-" + std::to_string(idx);
}

static void *handler_thread_entry(void *arg) {
    auto *ht = static_cast<HandlerThread *>(arg);
    if (!ht) return nullptr;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr);
    jquick_mutex_lock(ht->mMutex);
    void *handle = ht->mThread;
    jquick_mutex_unlock(ht->mMutex);
    if (!ht->mName.empty()) {
        jquick_thread_set_current_name(ht->mName.c_str());
        if (handle) jquick_thread_set_name(handle, ht->mName.c_str());
    }
    Looper::prepare();
    jquick_mutex_lock(ht->mMutex);
    ht->mLooper = Looper::myLooper();
    jquick_condition_broadcast(ht->mCond);
    jquick_mutex_unlock(ht->mMutex);
    ht->run();
    {
        uintptr_t tid = jquick_thread_get_current();
        std::lock_guard<std::mutex> lk(g_main_looper_mutex);
        g_thread_loopers.erase(tid);
        tls_looper = nullptr;
    }
    jquick_mutex_lock(ht->mMutex);
    ht->mRunning = false;
    void *toDestroy = ht->mThread;
    ht->mThread = nullptr;
    jquick_condition_broadcast(ht->mCond);
    jquick_mutex_unlock(ht->mMutex);
    if (toDestroy) {
        jquick_thread_destroy(toDestroy);
    }
    if (ht->mReleaseFunc) {
        ht->mReleaseFunc(ht);
    } else {
        delete ht;
    }
    return nullptr;
}

HandlerThread::HandlerThread(const std::string &name, void (*releaseFunc)(Thread *))
    : Thread(name, 0, releaseFunc) {
#if INTPTR_MAX == INT64_MAX
    static_assert(offsetof(HandlerThread, mLooper) == 88, "HandlerThread::mLooper ABI offset must be 88");
#else
    static_assert(offsetof(HandlerThread, mLooper) == 52, "HandlerThread::mLooper 32-bit ABI offset must be 52");
#endif
}

HandlerThread::HandlerThread(const std::string &name, int priority, void (*releaseFunc)(Thread *))
    : Thread(name, priority, releaseFunc) {}

HandlerThread::~HandlerThread() {
    stop();
}

void HandlerThread::start() {
    jquick_mutex_lock(mMutex);
    if (!mRunning) {
        const char *name = mName.empty() ? "jq_ht" : mName.c_str();
        int stackSize = getStackSize();
        mThread = (stackSize > 0)
                      ? jquick_thread_create_with_stack_size(name, handler_thread_entry, this, stackSize)
                      : jquick_thread_create(name, handler_thread_entry, this);
        if (mThread) {
            int prio = getPriority();
            if (prio >= 1 && prio <= 199) {
                jquick_thread_set_priority(mThread, prio);
            }
            mRunning = true;
            while (mRunning && !mLooper.get()) {
                jquick_condition_wait(mCond, mMutex);
            }
        }
    }
    jquick_mutex_unlock(mMutex);
}

void HandlerThread::run() {
    sp<Looper> lp = getLooper();
    if (lp.get()) lp->loop();
}

void HandlerThread::stop() {
    sp<Looper> lp = mLooper;
    if (lp.get()) lp->quit(false);
}

sp<Looper> HandlerThread::getLooper() {
    jquick_mutex_lock(mMutex);
    while (mRunning && !mLooper.get()) {
        jquick_condition_wait(mCond, mMutex);
    }
    sp<Looper> lp = mLooper;
    jquick_mutex_unlock(mMutex);
    return lp;
}

} // namespace JQuick

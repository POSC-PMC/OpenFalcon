// SPDX-License-Identifier: MIT
#ifdef _FORTIFY_SOURCE
#undef _FORTIFY_SOURCE
#endif
#define _FORTIFY_SOURCE 0

#include "openfalcon/stock_ocr_voice.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {
namespace {

constexpr const char *kYdImAppKey = "417f20b7c2c211e9";
constexpr const char *kYdImAppSecret = "wlY6ONzhNvNIOtPeVEDAORoLKqwaB6Pt";

enum class VoiceState : int {
    Idle = 0,
    Listening = 1,
    Stopping = 2,
};

struct BridgeImpl {
    std::mutex mutex;
    bool inited = false;
    bool preloadMode = false;
    std::string platformId;
    StockOcrVoiceCallbacks callbacks;

    // OCR hook state
    std::atomic<bool> ocrStrokeCaptured{false};
    std::atomic<bool> suppressNextScanFinish{false};
    std::atomic<int64_t> ocrReleaseDeadlineMs{0};
    std::atomic<int64_t> ocrPostCompleteUntilMs{0};

    // Original DAL OCR function pointers
    void (*origHeadPress0)(void *) = nullptr;
    void (*origHeadPress2)(void *, unsigned int, bool) = nullptr;
    void (*origHeadRelese0)(void *) = nullptr;
    void (*origHeadRelese2)(void *, unsigned int, bool) = nullptr;
    void (*origBtnHeadRelese0)(void *) = nullptr;
    void (*origBtnHeadRelese1)(void *, unsigned int) = nullptr;
    void *(*origOcrScanning)(void *, const std::string *) = nullptr;
    void *(*origOcrComplete2)(void *, const std::string *, int) = nullptr;
    void *(*origOcrComplete3)(void *, const std::string *, int, const int *) = nullptr;
    void *(*origScanFinish2)(void *, const std::string *, int) = nullptr;
    void *(*origScanFinish3)(void *, const std::string *, int, const int *) = nullptr;

    // Original DAL Voice/Record function pointers
    void (*origOnTextMsg64)(void *, char *, unsigned long, void *) = nullptr;
    void (*origOnTextMsg32)(void *, char *, unsigned int, void *) = nullptr;

    // UBus + YRecordCenter state
    std::atomic<bool> recordCenterInited{false};
    bool is5ArgStartSpeech = false;
    bool shortParamSent = false;
    bool shortServiceStarted = false;
    std::atomic<int> voiceState{static_cast<int>(VoiceState::Idle)};
    std::atomic<int64_t> voiceStartMs{0};
    std::atomic<int64_t> voiceStopMs{0};
    std::atomic<int64_t> voiceTailUntilMs{0};
    uint64_t voiceSeq = 0;
    std::string taskId;
    std::string speechType;
    std::string sessionText;
    std::string shortCommitted;

    std::unordered_set<uintptr_t> patchedSlots;
};

BridgeImpl &impl() {
    static BridgeImpl *s = new BridgeImpl();
    return *s;
}

int64_t monoNowMs() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') continue;
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) continue;
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

void emitEvent(const std::string &evType, const std::string &rawJson) {
    StockOcrVoiceCallbacks cbs;
    {
        std::lock_guard<std::mutex> lk(impl().mutex);
        cbs = impl().callbacks;
    }
    if (cbs.emitAidEvent) {
        cbs.emitAidEvent(evType, rawJson);
    }
}

bool queryCaptureWanted() {
    StockOcrVoiceCallbacks cbs;
    {
        std::lock_guard<std::mutex> lk(impl().mutex);
        if (!impl().inited) return false;
        cbs = impl().callbacks;
    }
    return cbs.isOcrCaptureActive && cbs.isOcrCaptureActive();
}

const std::string &emptyStdString() {
    static const std::string *s = new std::string();
    return *s;
}

std::string normalizeScannedText(const std::string &raw) {
    std::string out = raw;
    for (char &c : out) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void *resolveDalSymbol(const char *sym,
                       uintptr_t selfHookA = 0,
                       uintptr_t selfHookB = 0) {
    if (!sym || !sym[0]) return nullptr;
    static uintptr_t selfBase = 0;
    if (selfBase == 0) {
        Dl_info dli{};
        if (::dladdr(reinterpret_cast<const void *>(&resolveDalSymbol), &dli) && dli.dli_fbase) {
            selfBase = reinterpret_cast<uintptr_t>(dli.dli_fbase);
        }
    }
    auto acceptable = [&](void *p) -> void * {
        if (!p) return nullptr;
        uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        if (addr == selfHookA || addr == selfHookB) return nullptr;
        if (selfBase != 0) {
            Dl_info dli{};
            if (::dladdr(p, &dli) && reinterpret_cast<uintptr_t>(dli.dli_fbase) == selfBase) {
                return nullptr;
            }
        }
        return p;
    };

    if (impl().preloadMode) {
        if (void *p = acceptable(::dlsym(RTLD_NEXT, sym))) {
            return p;
        }
    }

    static const char *const kDalLibs[] = {
        "libyddal_business_core.so",
        "libyddal_business.so",
        "libyddal_common_soundplayer.so",
        "libyddal_common_soundrecord.so",
        "libyddal_adapter_core.so",
        "libyddal_adapter.so",
        "libyddal_base_core.so",
        "libyddal_base.so",
        "/etc/miniapp/jsapis/libjsapi_export_core.so",
        "/oem/secondary/etc/miniapp/jsapis/libjsapi_export.so",
        "/etc/miniapp/jsapis/libjsapi_export.so",
    };
    for (const char *lib : kDalLibs) {
        void *h = ::dlopen(lib, RTLD_LAZY | RTLD_NOLOAD);
        if (!h) continue;
        void *p = acceptable(::dlsym(h, sym));
        ::dlclose(h);
        if (p) return p;
    }

    return acceptable(::dlsym(RTLD_DEFAULT, sym));
}

template <typename Fn>
Fn resolveOrigFn(Fn &cache, const char *sym, uintptr_t hookAddr, uintptr_t extraExclude = 0) {
    Fn cur = __atomic_load_n(&cache, __ATOMIC_ACQUIRE);
    if (cur) return cur;
    void *p = resolveDalSymbol(sym, hookAddr, extraExclude);
    if (p) {
        cur = reinterpret_cast<Fn>(p);
        __atomic_store_n(&cache, cur, __ATOMIC_RELEASE);
    }
    return cur;
}

// ---------- Hook Functions (OCR) ----------

void notifyOcrCompleteText(const std::string &rawText) {
    std::string cleaned = normalizeScannedText(rawText);
    if (cleaned.empty()) {
        emitEvent("scan_result", "{\"ok\":false,\"text\":\"\"}");
    } else {
        emitEvent("scan_result", "{\"ok\":true,\"text\":\"" + jsonEscape(cleaned) + "\"}");
    }
}

void hookOnHeadButtonPress0(void *self) {
    auto orig = resolveOrigFn(
        impl().origHeadPress0,
        "_ZN7YDALAPI11YOCRManager17onHeadButtonPressEv",
        reinterpret_cast<uintptr_t>(&hookOnHeadButtonPress0));
    const bool want = queryCaptureWanted();
    impl().ocrStrokeCaptured.store(want, std::memory_order_release);
    impl().ocrReleaseDeadlineMs.store(0, std::memory_order_release);
    impl().ocrPostCompleteUntilMs.store(want ? (monoNowMs() + 650) : 0, std::memory_order_release);
    if (want) {
        emitEvent("scan_start", "{\"ok\":true}");
    }
    if (orig) orig(self);
}

void hookOnHeadButtonPress2(void *self, unsigned int a1, bool a2) {
    auto orig = resolveOrigFn(
        impl().origHeadPress2,
        "_ZN7YDALAPI11YOCRManager17onHeadButtonPressEjb",
        reinterpret_cast<uintptr_t>(&hookOnHeadButtonPress2));
    const bool want = queryCaptureWanted();
    impl().ocrStrokeCaptured.store(want, std::memory_order_release);
    impl().ocrReleaseDeadlineMs.store(0, std::memory_order_release);
    impl().ocrPostCompleteUntilMs.store(want ? (monoNowMs() + 650) : 0, std::memory_order_release);
    if (want) {
        emitEvent("scan_start", "{\"ok\":true}");
    }
    if (orig) orig(self, a1, a2);
}

void scheduleReleaseTimeoutIfCaptured() {
    if (impl().ocrStrokeCaptured.load(std::memory_order_acquire)) {
        impl().ocrReleaseDeadlineMs.store(monoNowMs() + 1400, std::memory_order_release);
    }
}

void hookOnHeadButtonRelese0(void *self) {
    auto orig = resolveOrigFn(
        impl().origHeadRelese0,
        "_ZN7YDALAPI11YOCRManager18onHeadButtonReleseEv",
        reinterpret_cast<uintptr_t>(&hookOnHeadButtonRelese0));
    if (orig) orig(self);
    scheduleReleaseTimeoutIfCaptured();
}

void hookOnHeadButtonRelese2(void *self, unsigned int a1, bool a2) {
    auto orig = resolveOrigFn(
        impl().origHeadRelese2,
        "_ZN7YDALAPI11YOCRManager18onHeadButtonReleseEjb",
        reinterpret_cast<uintptr_t>(&hookOnHeadButtonRelese2));
    if (orig) orig(self, a1, a2);
    scheduleReleaseTimeoutIfCaptured();
}

void hookBtnHeadButtonRelese0(void *self) {
    auto orig = resolveOrigFn(
        impl().origBtnHeadRelese0,
        "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onHeadButtonReleseEv",
        reinterpret_cast<uintptr_t>(&hookBtnHeadButtonRelese0));
    if (orig) orig(self);
    scheduleReleaseTimeoutIfCaptured();
}

void hookBtnHeadButtonRelese1(void *self, unsigned int a1) {
    auto orig = resolveOrigFn(
        impl().origBtnHeadRelese1,
        "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onHeadButtonReleseEj",
        reinterpret_cast<uintptr_t>(&hookBtnHeadButtonRelese1));
    if (orig) orig(self, a1);
    scheduleReleaseTimeoutIfCaptured();
}

void *hookOnOcrScanning(void *self, const std::string *partial) {
    auto orig = resolveOrigFn(
        impl().origOcrScanning,
        "_ZN7YDALAPI11YOCRManager13onOcrScanningERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE",
        reinterpret_cast<uintptr_t>(&hookOnOcrScanning));
    if (impl().ocrStrokeCaptured.load(std::memory_order_acquire) || queryCaptureWanted()) {
        if (!impl().ocrStrokeCaptured.exchange(true, std::memory_order_acq_rel)) {
            emitEvent("scan_start", "{\"ok\":true}");
        }
        return orig ? orig(self, &emptyStdString()) : nullptr;
    }
    return orig ? orig(self, partial) : nullptr;
}

void *hookOnOcrComplete2(void *self, const std::string *res, int scanType) {
    auto orig = resolveOrigFn(
        impl().origOcrComplete2,
        "_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEi",
        reinterpret_cast<uintptr_t>(&hookOnOcrComplete2));
    if (impl().ocrStrokeCaptured.load(std::memory_order_acquire) || queryCaptureWanted()) {
        std::string captured = res ? *res : std::string();
        impl().suppressNextScanFinish.store(true, std::memory_order_release);
        impl().ocrStrokeCaptured.store(false, std::memory_order_release);
        impl().ocrReleaseDeadlineMs.store(0, std::memory_order_release);
        impl().ocrPostCompleteUntilMs.store(monoNowMs() + 650, std::memory_order_release);
        void *ret = orig ? orig(self, &emptyStdString(), scanType) : nullptr;
        impl().suppressNextScanFinish.store(false, std::memory_order_release);
        notifyOcrCompleteText(captured);
        return ret;
    }
    return orig ? orig(self, res, scanType) : nullptr;
}

void *hookOnOcrComplete3(void *self, const std::string *res, int scanType, const int *extra) {
    auto orig = resolveOrigFn(
        impl().origOcrComplete3,
        "_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEiRKi",
        reinterpret_cast<uintptr_t>(&hookOnOcrComplete3));
    if (impl().ocrStrokeCaptured.load(std::memory_order_acquire) || queryCaptureWanted()) {
        std::string captured = res ? *res : std::string();
        impl().suppressNextScanFinish.store(true, std::memory_order_release);
        impl().ocrStrokeCaptured.store(false, std::memory_order_release);
        impl().ocrReleaseDeadlineMs.store(0, std::memory_order_release);
        impl().ocrPostCompleteUntilMs.store(monoNowMs() + 650, std::memory_order_release);
        void *ret = orig ? orig(self, &emptyStdString(), scanType, extra) : nullptr;
        impl().suppressNextScanFinish.store(false, std::memory_order_release);
        notifyOcrCompleteText(captured);
        return ret;
    }
    return orig ? orig(self, res, scanType, extra) : nullptr;
}

void *hookOnScanFinish2(void *self, const std::string *res, int scanType) {
    auto orig = resolveOrigFn(
        impl().origScanFinish2,
        "_ZN7YDALAPI11YOCRManager12onScanFinishERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEi",
        reinterpret_cast<uintptr_t>(&hookOnScanFinish2));
    if (impl().suppressNextScanFinish.load(std::memory_order_acquire) ||
        impl().ocrStrokeCaptured.load(std::memory_order_acquire)) {
        impl().suppressNextScanFinish.store(false, std::memory_order_release);
        return nullptr;
    }
    return orig ? orig(self, res, scanType) : nullptr;
}

void *hookOnScanFinish3(void *self, const std::string *res, int scanType, const int *extra) {
    auto orig = resolveOrigFn(
        impl().origScanFinish3,
        "_ZN7YDALAPI11YOCRManager12onScanFinishERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEiRKi",
        reinterpret_cast<uintptr_t>(&hookOnScanFinish3));
    if (impl().suppressNextScanFinish.load(std::memory_order_acquire) ||
        impl().ocrStrokeCaptured.load(std::memory_order_acquire)) {
        impl().suppressNextScanFinish.store(false, std::memory_order_release);
        return nullptr;
    }
    return orig ? orig(self, res, scanType, extra) : nullptr;
}

// ---------- Minimal UTF-8 / \uXXXX JSON Extractor for SoundRecord Payloads ----------

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int parseHex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; ++i) {
        int d = hexVal(p[i]);
        if (d < 0) return -1;
        v = (v << 4) | d;
    }
    return v;
}

void appendUtf8Cp(std::string &out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

const char *decodeJsonString(const char *q, const char *end, std::string &out) {
    out.clear();
    if (!q || q >= end || *q != '"') return nullptr;
    const char *p = q + 1;
    while (p < end && *p) {
        char c = *p++;
        if (c == '"') return p;
        if (c == '\\' && p < end && *p) {
            char esc = *p++;
            switch (esc) {
                case '"': case '\\': case '/': out.push_back(esc); break;
                case 'n': out.push_back('\n'); break;
                case 'r': break;
                case 't': out.push_back(' '); break;
                case 'u':
                    if (p + 4 <= end) {
                        int u1 = parseHex4(p);
                        if (u1 >= 0) {
                            p += 4;
                            uint32_t cp = static_cast<uint32_t>(u1);
                            if (cp >= 0xD800u && cp <= 0xDBFFu &&
                                p + 6 <= end && p[0] == '\\' && p[1] == 'u') {
                                int u2 = parseHex4(p + 2);
                                if (u2 >= 0xDC00 && u2 <= 0xDFFF) {
                                    p += 6;
                                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (static_cast<uint32_t>(u2) - 0xDC00u));
                                }
                            }
                            appendUtf8Cp(out, cp);
                        }
                    }
                    break;
                default:
                    out.push_back(esc);
                    break;
            }
        } else {
            out.push_back(c);
        }
    }
    return nullptr;
}

const char *findJsonKeyVal(const char *start, const char *end, const char *key) {
    std::string pat = std::string("\"") + key + "\"";
    const char *p = start;
    while (p < end && static_cast<size_t>(end - p) > pat.size()) {
        const void *found = ::memmem(p, static_cast<size_t>(end - p), pat.data(), pat.size());
        if (!found) return nullptr;
        const char *hit = static_cast<const char *>(found);
        const char *q = hit + pat.size();
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) ++q;
        if (q < end && *q == ':') {
            ++q;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) ++q;
            return q;
        }
        p = hit + pat.size();
    }
    return nullptr;
}

bool jsonGetStr(const char *start, const char *end, const char *key, std::string &out) {
    const char *v = findJsonKeyVal(start, end, key);
    if (!v || v >= end || *v != '"') return false;
    return decodeJsonString(v, end, out) != nullptr;
}

bool jsonGetBool(const char *start, const char *end, const char *key, bool defVal) {
    const char *v = findJsonKeyVal(start, end, key);
    if (!v || v >= end) return defVal;
    if ((end - v) >= 4 && std::strncmp(v, "true", 4) == 0) return true;
    if ((end - v) >= 5 && std::strncmp(v, "false", 5) == 0) return false;
    if (*v == '1') return true;
    if (*v == '0') return false;
    return defVal;
}

int jsonGetInt(const char *start, const char *end, const char *key, int defVal) {
    const char *v = findJsonKeyVal(start, end, key);
    if (!v || v >= end) return defVal;
    if (*v == '"') ++v;
    char *ep = nullptr;
    long n = std::strtol(v, &ep, 10);
    if (ep == v) return defVal;
    return static_cast<int>(n);
}

// ---------- Multi-Gen SoundRecord / UBus Sender ----------

bool sendVoiceUbusRaw(const char *json) {
    if (!json || !json[0]) return false;

    using InstFn = void *(*)();
    using SendFn = int (*)(void *, int, const char *);

    // Gen 3 (R3 / X7P): YDALBASEAPI::YUbusSender::Instance() + YDALBASEAPI::YUbusSender::sendMessage(int, const char*)
    auto sendBase = reinterpret_cast<SendFn>(
        resolveDalSymbol("_ZN11YDALBASEAPI11YUbusSender11sendMessageEiPKc"));
    auto instBase = reinterpret_cast<InstFn>(
        resolveDalSymbol("_ZN11YDALBASEAPI11YUbusSender8InstanceEv"));
    if (sendBase && instBase) {
        if (void *sender = instBase()) {
            sendBase(sender, 80, json);
            return true;
        }
    }

    // Gen 1 & Gen 2 (P5 / X3S / X5 / X6P): YADAPTERAPI::YUbusSender::sendMessage(int, const char*)
    auto sendAdapter = reinterpret_cast<SendFn>(
        resolveDalSymbol("_ZN11YADAPTERAPI11YUbusSender11sendMessageEiPKc"));
    if (sendAdapter) {
        void *sender = nullptr;
        if (auto instFn = reinterpret_cast<InstFn>(
                resolveDalSymbol("_ZN11YDALBASEAPI10YSingletonIN11YADAPTERAPI11YUbusSenderEE8instanceEv"))) {
            sender = instFn();
        }
        void **singletonPtr = reinterpret_cast<void **>(
            resolveDalSymbol("_ZN11YDALBASEAPI10YSingletonIN11YADAPTERAPI11YUbusSenderEE1tE"));
        if (!sender && singletonPtr && *singletonPtr) {
            sender = *singletonPtr;
        }
        if (!sender) {
            if (auto createFn = reinterpret_cast<InstFn>(
                    resolveDalSymbol("_ZN11YADAPTERAPI11YUbusSender6createEv"))) {
                sender = createFn();
                if (sender && singletonPtr) *singletonPtr = sender;
            }
        }
        if (!sender) {
            using CtorFn = void (*)(void *);
            if (auto ctorFn = reinterpret_cast<CtorFn>(
                    resolveDalSymbol("_ZN11YADAPTERAPI11YUbusSenderC1Ev"))) {
                static void *sFallbackSender = std::calloc(1, 64);
                static bool sFallbackCtorDone = false;
                if (sFallbackSender && !sFallbackCtorDone) {
                    sFallbackCtorDone = true;
                    ctorFn(sFallbackSender);
                }
                sender = sFallbackSender;
                if (sender && singletonPtr && !*singletonPtr) *singletonPtr = sender;
            }
        }
        if (sender) {
            sendAdapter(sender, 80, json);
            return true;
        }
    }
    return false;
}

bool ensureVoiceDalReady() {
    auto &st = impl();
    if (!st.recordCenterInited.load(std::memory_order_acquire)) {
        using InstFn = void *(*)();
        void *rc = nullptr;
        if (auto instFn = reinterpret_cast<InstFn>(resolveDalSymbol("_ZN7YDALAPI13YRecordCenter8InstanceEv"))) {
            rc = instFn();
        }
        if (!rc) {
            if (auto instFn = reinterpret_cast<InstFn>(
                    resolveDalSymbol("_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YRecordCenterEE8instanceEv"))) {
                rc = instFn();
            }
        }
        void **singletonPtr = reinterpret_cast<void **>(
            resolveDalSymbol("_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YRecordCenterEE1tE"));
        if (!rc && singletonPtr && *singletonPtr) {
            rc = *singletonPtr;
        }
        if (!rc) {
            if (auto createFn = reinterpret_cast<InstFn>(
                    resolveDalSymbol("_ZN7YDALAPI13YRecordCenter6createEv"))) {
                rc = createFn();
                if (rc && singletonPtr) *singletonPtr = rc;
            }
        }
        if (!rc) {
            using CtorFn = void (*)(void *);
            if (auto ctorFn = reinterpret_cast<CtorFn>(
                    resolveDalSymbol("_ZN7YDALAPI13YRecordCenterC1Ev"))) {
                static void *sFallbackRc = std::calloc(1, 256);
                static bool sFallbackRcDone = false;
                if (sFallbackRc && !sFallbackRcDone) {
                    sFallbackRcDone = true;
                    ctorFn(sFallbackRc);
                }
                rc = sFallbackRc;
                if (rc && singletonPtr && !*singletonPtr) *singletonPtr = rc;
            }
        }
        if (rc) {
            st.recordCenterInited.store(true, std::memory_order_release);
            std::fprintf(stderr, "[StockOcrVoice] YRecordCenter initialized (%p)\n", rc);
        }
    }

    st.is5ArgStartSpeech =
        (resolveDalSymbol("_ZN13YDALCOMMONAPI21YSoundRecordInterface11startSpeechENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES6_S6_S6_S6_") != nullptr) ||
        (st.platformId == "y11_platform");

    // Probe that either UBusSender works
    bool hasUbus =
        (resolveDalSymbol("_ZN11YDALBASEAPI11YUbusSender11sendMessageEiPKc") &&
         resolveDalSymbol("_ZN11YDALBASEAPI11YUbusSender8InstanceEv")) ||
        (resolveDalSymbol("_ZN11YADAPTERAPI11YUbusSender11sendMessageEiPKc") != nullptr);
    return hasUbus;
}

bool isKernelNetworkOnline() {
    FILE *fp = std::fopen("/proc/net/route", "r");
    if (!fp) return false;
    char line[256];
    bool online = false;
    bool first = true;
    while (std::fgets(line, sizeof(line), fp)) {
        if (first) {
            first = false;
            continue;
        }
        char iface[64] = {};
        unsigned long dest = 0, gw = 0, flags = 0;
        if (std::sscanf(line, "%63s %lx %lx %lx", iface, &dest, &gw, &flags) >= 4) {
            if (std::strcmp(iface, "lo") != 0 && dest == 0UL && (flags & 0x1UL) != 0) {
                online = true;
                break;
            }
        }
    }
    std::fclose(fp);
    return online;
}

bool hasLocalAsrModel() {
    static const char *const kModelPaths[] = {
        "/oem/YoudaoDictPen/output/asr/conf.json",
        "/oem/YoudaoDictPen/output/asr/words.txt",
        "/userdisk/uresource/asr/conf.json",
        "/oem/secondary/YoudaoDictPen/output/asr/conf.json",
        "/oem/YoudaoDictPen/output/model/asr/conf.json",
    };
    for (const char *p : kModelPaths) {
        if (::access(p, R_OK) == 0) return true;
    }
    return false;
}

void sendSetOnlineAsr(bool enableOnline) {
    std::string json = "{\"action\":\"setUseYDOnlineASR\",\"langType\":\"enzh\",\"appKey\":\"";
    if (enableOnline) json += kYdImAppKey;
    json += "\",\"appSecret\":\"";
    if (enableOnline) json += kYdImAppSecret;
    json += enableOnline ? "\",\"closeOnlineasr\":false}" : "\",\"closeOnlineasr\":true}";
    (void)sendVoiceUbusRaw(json.c_str());
}

void sendStopSpeechLocked(BridgeImpl &st) {
    std::string tid = st.taskId.empty() ? std::string("ofv_0") : st.taskId;
    std::string stype = st.speechType.empty() ? std::string("speechtrans") : st.speechType;
    std::string json = "{\"action\":\"stopSpeech\",\"taskId\":\"" + jsonEscape(tid) +
                       "\",\"saveAudioFileName\":\"\",\"speechType\":\"" + jsonEscape(stype) + "\"}";
    (void)sendVoiceUbusRaw(json.c_str());
}

void finalizeVoiceSuccessLocked(BridgeImpl &st,
                                int64_t nowMs,
                                bool sendStopUbus,
                                std::string &outFinalText,
                                bool &outStopShort) {
    outFinalText = st.sessionText;
    if (sendStopUbus) {
        sendStopSpeechLocked(st);
    }
    st.voiceState.store(static_cast<int>(VoiceState::Idle), std::memory_order_release);
    st.voiceTailUntilMs.store(nowMs + 300, std::memory_order_release);
    outStopShort = st.shortServiceStarted;
    st.shortServiceStarted = false;
    st.sessionText.clear();
    st.shortCommitted.clear();
}

void handleAsrLocalPayload(const char *json, size_t len) {
    const char *end = json + len;
    int code = jsonGetInt(json, end, "code", 0);
    std::string event;
    (void)jsonGetStr(json, end, "event", event);

    const char *dataVal = findJsonKeyVal(json, end, "data");
    const char *scope = (dataVal && dataVal < end && *dataVal == '{') ? dataVal : json;

    std::string binId;
    if (jsonGetStr(scope, end, "binary_id", binId) && !binId.empty() &&
        binId != "decode_thread_func_unknown") {
        std::lock_guard<std::mutex> lk(impl().mutex);
        if (!impl().taskId.empty() && binId != impl().taskId) {
            return;
        }
    }

    int64_t now = monoNowMs();
    if (code != 0) {
        if (code == 10003 || event == "audio.end") {
            std::string finalTxt;
            bool stopShort = false;
            bool wasActive = false;
            {
                std::lock_guard<std::mutex> lk(impl().mutex);
                int vs = impl().voiceState.load(std::memory_order_acquire);
                if (vs != static_cast<int>(VoiceState::Idle)) {
                    wasActive = true;
                    finalizeVoiceSuccessLocked(
                        impl(), now, vs == static_cast<int>(VoiceState::Listening), finalTxt, stopShort);
                }
            }
            if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
            if (wasActive) {
                emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalTxt) + "\"}");
            }
            return;
        }

        std::string finalTxt;
        bool stopShort = false;
        bool wasStopping = false;
        {
            std::lock_guard<std::mutex> lk(impl().mutex);
            if (impl().voiceState.load(std::memory_order_acquire) == static_cast<int>(VoiceState::Stopping)) {
                wasStopping = true;
                finalizeVoiceSuccessLocked(impl(), now, false, finalTxt, stopShort);
            }
        }
        if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
        if (wasStopping) {
            emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalTxt) + "\"}");
        }
        return;
    }

    if (event == "asr.result" || findJsonKeyVal(scope, end, "asr_result") != nullptr) {
        std::string asrTxt;
        (void)jsonGetStr(scope, end, "asr_result", asrTxt);
        bool isFinal = jsonGetBool(scope, end, "is_final", false);

        std::string partialToEmit;
        std::string finalToEmit;
        bool emitFinal = false;
        bool stopShort = false;
        {
            std::lock_guard<std::mutex> lk(impl().mutex);
            int vs = impl().voiceState.load(std::memory_order_acquire);
            if (vs == static_cast<int>(VoiceState::Idle)) return;
            if (!asrTxt.empty() || isFinal) {
                impl().sessionText = asrTxt;
            }
            if (isFinal) {
                emitFinal = true;
                finalizeVoiceSuccessLocked(
                    impl(), now, vs == static_cast<int>(VoiceState::Listening), finalToEmit, stopShort);
            } else if (!impl().sessionText.empty()) {
                partialToEmit = impl().sessionText;
            }
        }
        if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
        if (emitFinal) {
            emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalToEmit) + "\"}");
        } else if (!partialToEmit.empty()) {
            emitEvent("asr_partial", "{\"ok\":true,\"text\":\"" + jsonEscape(partialToEmit) + "\"}");
        }
        return;
    }

    if (event == "audio.end") {
        std::string finalTxt;
        bool stopShort = false;
        bool emitFinal = false;
        {
            std::lock_guard<std::mutex> lk(impl().mutex);
            if (impl().voiceState.load(std::memory_order_acquire) == static_cast<int>(VoiceState::Stopping)) {
                emitFinal = true;
                finalizeVoiceSuccessLocked(impl(), now, false, finalTxt, stopShort);
            }
        }
        if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
        if (emitFinal) {
            emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalTxt) + "\"}");
        }
    }
}

void handleAsrShortPayload(const char *json, size_t len) {
    const char *end = json + len;
    std::string action;
    (void)jsonGetStr(json, end, "action", action);

    std::string errCode;
    if (jsonGetStr(json, end, "errorCode", errCode) && !errCode.empty() && errCode != "0") {
        int64_t now = monoNowMs();
        std::string finalTxt;
        bool stopShort = false;
        bool wasActive = false;
        {
            std::lock_guard<std::mutex> lk(impl().mutex);
            if (impl().voiceState.load(std::memory_order_acquire) != static_cast<int>(VoiceState::Idle)) {
                wasActive = true;
                finalizeVoiceSuccessLocked(impl(), now, false, finalTxt, stopShort);
            }
        }
        if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
        if (!wasActive) return;
        if (errCode == "304" || !finalTxt.empty()) {
            emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalTxt) + "\"}");
        } else {
            emitEvent("asr_result", "{\"ok\":false,\"error\":\"errorCode=" + jsonEscape(errCode) + "\"}");
        }
        return;
    }

    if (action == "started") return;

    const char *resArr = findJsonKeyVal(json, end, "result");
    if (!resArr || resArr >= end || *resArr != '[') return;

    std::string partialBuf;
    std::string newlyCommitted;
    bool sawAny = false;
    bool sawPartial = false;

    const char *p = resArr + 1;
    while (p < end && *p && *p != ']') {
        while (p < end && *p && *p != '{' && *p != ']') ++p;
        if (p >= end || *p != '{') break;
        const char *objStart = p;
        int depth = 0;
        bool inStr = false;
        while (p < end && *p) {
            char c = *p++;
            if (inStr) {
                if (c == '\\' && p < end) ++p;
                else if (c == '"') inStr = false;
            } else {
                if (c == '"') inStr = true;
                else if (c == '{') ++depth;
                else if (c == '}') {
                    if (--depth == 0) break;
                }
            }
        }
        const char *objEnd = p;

        std::string sent;
        if (jsonGetStr(objStart, objEnd, "sentence", sent)) {
            bool isPart = jsonGetBool(objStart, objEnd, "partial", false);
            sawAny = true;
            if (isPart) {
                sawPartial = true;
                partialBuf += sent;
            } else if (!sent.empty()) {
                newlyCommitted += sent;
            }
        }
    }
    if (!sawAny) return;

    bool streamEnd = jsonGetBool(json, end, "end", false);
    int64_t now = monoNowMs();
    std::string partialToEmit;
    std::string finalToEmit;
    bool emitFinal = false;
    bool stopShort = false;
    {
        std::lock_guard<std::mutex> lk(impl().mutex);
        int vs = impl().voiceState.load(std::memory_order_acquire);
        if (vs == static_cast<int>(VoiceState::Idle)) return;
        if (!newlyCommitted.empty()) {
            impl().shortCommitted += newlyCommitted;
        }
        impl().sessionText = impl().shortCommitted + partialBuf;
        bool isFinal = streamEnd || (vs == static_cast<int>(VoiceState::Stopping) && !sawPartial);
        if (isFinal) {
            emitFinal = true;
            finalizeVoiceSuccessLocked(impl(), now, false, finalToEmit, stopShort);
        } else if (!impl().sessionText.empty()) {
            partialToEmit = impl().sessionText;
        }
    }
    if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
    if (emitFinal) {
        emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalToEmit) + "\"}");
    } else if (!partialToEmit.empty()) {
        emitEvent("asr_partial", "{\"ok\":true,\"text\":\"" + jsonEscape(partialToEmit) + "\"}");
    }
}

void processTextMsgCommon(void *self, char *data, size_t len, void *ud, bool is64) {
    int64_t now = monoNowMs();
    int vs = impl().voiceState.load(std::memory_order_acquire);
    int64_t tail = impl().voiceTailUntilMs.load(std::memory_order_acquire);
    if (vs == static_cast<int>(VoiceState::Idle) && now >= tail) {
        if (is64) {
            auto orig = resolveOrigFn(
                impl().origOnTextMsg64,
                "_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcmPv",
                0);
            if (orig) orig(self, data, static_cast<unsigned long>(len), ud);
        } else {
            auto orig = resolveOrigFn(
                impl().origOnTextMsg32,
                "_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcjPv",
                0);
            if (orig) orig(self, data, static_cast<unsigned int>(len), ud);
        }
        return;
    }

    if (vs == static_cast<int>(VoiceState::Idle)) {
        // Swallow cancelled tail packets cleanly
        return;
    }

    if (!data) return;
    size_t maxScan = (len > 0 && len < 16000u) ? len : 16000u;
    size_t slen = 0;
    while (slen < maxScan && data[slen] != '\0') ++slen;
    if (slen == 0) return;

    if (slen > 8 && std::strncmp(data, "AsrLocal", 8) == 0) {
        handleAsrLocalPayload(data + 8, slen - 8);
    } else if (slen > 8 && std::strncmp(data, "AsrShort", 8) == 0) {
        handleAsrShortPayload(data + 8, slen - 8);
    }
}

void hookOnTextMsgReceived64(void *self, char *data, unsigned long len, void *ud) {
    processTextMsgCommon(self, data, static_cast<size_t>(len), ud, true);
}

void hookOnTextMsgReceived32(void *self, char *data, unsigned int len, void *ud) {
    processTextMsgCommon(self, data, static_cast<size_t>(len), ud, false);
}

// ---------- ELF GOT/PLT Patching ----------

struct HookTarget {
    const char *sym;
    void *hook;
    void **origOut;
};

const HookTarget *lookupHookTarget(const char *sym) {
    static const HookTarget kTargets[] = {
        {"_ZN7YDALAPI11YOCRManager17onHeadButtonPressEv",
         reinterpret_cast<void *>(&hookOnHeadButtonPress0),
         reinterpret_cast<void **>(&impl().origHeadPress0)},
        {"_ZN7YDALAPI11YOCRManager17onHeadButtonPressEjb",
         reinterpret_cast<void *>(&hookOnHeadButtonPress2),
         reinterpret_cast<void **>(&impl().origHeadPress2)},
        {"_ZN7YDALAPI11YOCRManager18onHeadButtonReleseEv",
         reinterpret_cast<void *>(&hookOnHeadButtonRelese0),
         reinterpret_cast<void **>(&impl().origHeadRelese0)},
        {"_ZN7YDALAPI11YOCRManager18onHeadButtonReleseEjb",
         reinterpret_cast<void *>(&hookOnHeadButtonRelese2),
         reinterpret_cast<void **>(&impl().origHeadRelese2)},
        {"_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onHeadButtonReleseEv",
         reinterpret_cast<void *>(&hookBtnHeadButtonRelese0),
         reinterpret_cast<void **>(&impl().origBtnHeadRelese0)},
        {"_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onHeadButtonReleseEj",
         reinterpret_cast<void *>(&hookBtnHeadButtonRelese1),
         reinterpret_cast<void **>(&impl().origBtnHeadRelese1)},
        {"_ZN7YDALAPI11YOCRManager13onOcrScanningERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE",
         reinterpret_cast<void *>(&hookOnOcrScanning),
         reinterpret_cast<void **>(&impl().origOcrScanning)},
        {"_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEi",
         reinterpret_cast<void *>(&hookOnOcrComplete2),
         reinterpret_cast<void **>(&impl().origOcrComplete2)},
        {"_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEiRKi",
         reinterpret_cast<void *>(&hookOnOcrComplete3),
         reinterpret_cast<void **>(&impl().origOcrComplete3)},
        {"_ZN7YDALAPI11YOCRManager12onScanFinishERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEi",
         reinterpret_cast<void *>(&hookOnScanFinish2),
         reinterpret_cast<void **>(&impl().origScanFinish2)},
        {"_ZN7YDALAPI11YOCRManager12onScanFinishERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEiRKi",
         reinterpret_cast<void *>(&hookOnScanFinish3),
         reinterpret_cast<void **>(&impl().origScanFinish3)},
        {"_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcmPv",
         reinterpret_cast<void *>(&hookOnTextMsgReceived64),
         reinterpret_cast<void **>(&impl().origOnTextMsg64)},
        {"_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcjPv",
         reinterpret_cast<void *>(&hookOnTextMsgReceived32),
         reinterpret_cast<void **>(&impl().origOnTextMsg32)},
    };
    if (!sym || !sym[0]) return nullptr;
    for (const auto &t : kTargets) {
        if (std::strcmp(sym, t.sym) == 0) return &t;
    }
    return nullptr;
}

bool shouldInspectModule(const char *name) {
    if (!name || !name[0]) return false;
    if (std::strstr(name, "libfalcon.so") ||
        std::strstr(name, "libof_stock_sidecar.so") ||
        std::strstr(name, "libc.so") ||
        std::strstr(name, "libuClibc") ||
        std::strstr(name, "libstdc++")) {
        return false;
    }
    return std::strstr(name, "libyddal_business") != nullptr ||
           std::strstr(name, "libjsapi_export") != nullptr ||
           std::strstr(name, "libjsapi_lookup") != nullptr ||
           std::strstr(name, "libjsapi_record") != nullptr ||
           std::strstr(name, "libbusiness_record") != nullptr;
}

bool isJumpOrGlobRelocType(uintptr_t rType) {
#if defined(__aarch64__)
    return rType == R_AARCH64_JUMP_SLOT || rType == R_AARCH64_GLOB_DAT;
#elif defined(__arm__)
    return rType == R_ARM_JUMP_SLOT || rType == R_ARM_GLOB_DAT;
#elif defined(__x86_64__)
    return rType == R_X86_64_JUMP_SLOT || rType == R_X86_64_GLOB_DAT;
#else
    (void)rType;
    return false;
#endif
}

struct PhdrScanCtx {
    size_t patchedCount = 0;
};

int onIteratePhdr(struct dl_phdr_info *info, size_t /*size*/, void *data) {
    if (!info || !shouldInspectModule(info->dlpi_name)) return 0;

    uintptr_t minV = UINTPTR_MAX;
    uintptr_t maxV = 0;
    const ElfW(Dyn) *dyn = nullptr;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr) &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_LOAD) {
            minV = std::min<uintptr_t>(minV, ph.p_vaddr);
            maxV = std::max<uintptr_t>(maxV, ph.p_vaddr + ph.p_memsz);
        } else if (ph.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const ElfW(Dyn) *>(info->dlpi_addr + ph.p_vaddr);
        }
    }
    if (!dyn || minV >= maxV) return 0;

    const uintptr_t mapLo = info->dlpi_addr + minV;
    const uintptr_t mapHi = info->dlpi_addr + maxV;
    auto fixDynPtr = [&](uintptr_t raw) -> uintptr_t {
        if (raw == 0) return 0;
        if (raw >= mapLo && raw < mapHi) return raw;
        uintptr_t rebased = info->dlpi_addr + raw;
        if (rebased >= mapLo && rebased < mapHi) return rebased;
        return 0;
    };

    uintptr_t strtabRaw = 0, symtabRaw = 0;
    uintptr_t jmprelRaw = 0, pltrelsz = 0, pltrel = 0;
    uintptr_t relaRaw = 0, relasz = 0;
    uintptr_t relRaw = 0, relsz = 0;

    for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_STRTAB:   strtabRaw = d->d_un.d_ptr; break;
            case DT_SYMTAB:   symtabRaw = d->d_un.d_ptr; break;
            case DT_JMPREL:   jmprelRaw = d->d_un.d_ptr; break;
            case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
            case DT_PLTREL:   pltrel = d->d_un.d_val; break;
            case DT_RELA:     relaRaw = d->d_un.d_ptr; break;
            case DT_RELASZ:   relasz = d->d_un.d_val; break;
            case DT_REL:      relRaw = d->d_un.d_ptr; break;
            case DT_RELSZ:    relsz = d->d_un.d_val; break;
            default: break;
        }
    }

    const char *strtab = reinterpret_cast<const char *>(fixDynPtr(strtabRaw));
    const ElfW(Sym) *symtab = reinterpret_cast<const ElfW(Sym) *>(fixDynPtr(symtabRaw));
    if (!strtab || !symtab) return 0;

    const uintptr_t pageSize = static_cast<uintptr_t>(::sysconf(_SC_PAGESIZE));
    auto *scanCtx = static_cast<PhdrScanCtx *>(data);

    auto processReloc = [&](uintptr_t rOffset, uintptr_t symIdx, uintptr_t rType) {
        if (!isJumpOrGlobRelocType(rType)) return;
        const char *symName = strtab + symtab[symIdx].st_name;
        const HookTarget *target = lookupHookTarget(symName);
        if (!target) return;

        uintptr_t slotAddr = info->dlpi_addr + rOffset;
        if (slotAddr < mapLo || slotAddr + sizeof(uintptr_t) > mapHi) return;

        auto *slotPtr = reinterpret_cast<uintptr_t *>(slotAddr);
        uintptr_t curVal = __atomic_load_n(slotPtr, __ATOMIC_ACQUIRE);
        uintptr_t hookAddr = reinterpret_cast<uintptr_t>(target->hook);
        if (curVal == hookAddr) return;

        void *origPtr = resolveDalSymbol(target->sym, hookAddr);
        if (!origPtr) return;
        if (target->origOut && !__atomic_load_n(target->origOut, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(target->origOut, origPtr, __ATOMIC_RELEASE);
        }

        uintptr_t pageStart = slotAddr & ~(pageSize - 1);
        uintptr_t pageLen = ((slotAddr + sizeof(uintptr_t) - pageStart + pageSize - 1) / pageSize) * pageSize;
        if (::mprotect(reinterpret_cast<void *>(pageStart), pageLen, PROT_READ | PROT_WRITE) != 0) {
            std::fprintf(stderr, "[StockOcrVoice] mprotect failed for %s in %s: %s\n",
                         target->sym, info->dlpi_name, std::strerror(errno));
            return;
        }
        __atomic_store_n(slotPtr, hookAddr, __ATOMIC_RELEASE);
        impl().patchedSlots.insert(slotAddr);
        ++scanCtx->patchedCount;
    };

    if (uintptr_t jmpBase = fixDynPtr(jmprelRaw); jmpBase && pltrelsz > 0) {
        if (pltrel == DT_REL) {
            const size_t cnt = pltrelsz / sizeof(ElfW(Rel));
            const auto *rels = reinterpret_cast<const ElfW(Rel) *>(jmpBase);
            for (size_t i = 0; i < cnt; ++i) {
#if INTPTR_MAX == INT64_MAX
                processReloc(rels[i].r_offset, ELF64_R_SYM(rels[i].r_info), ELF64_R_TYPE(rels[i].r_info));
#else
                processReloc(rels[i].r_offset, ELF32_R_SYM(rels[i].r_info), ELF32_R_TYPE(rels[i].r_info));
#endif
            }
        } else {
            const size_t cnt = pltrelsz / sizeof(ElfW(Rela));
            const auto *relas = reinterpret_cast<const ElfW(Rela) *>(jmpBase);
            for (size_t i = 0; i < cnt; ++i) {
#if INTPTR_MAX == INT64_MAX
                processReloc(relas[i].r_offset, ELF64_R_SYM(relas[i].r_info), ELF64_R_TYPE(relas[i].r_info));
#else
                processReloc(relas[i].r_offset, ELF32_R_SYM(relas[i].r_info), ELF32_R_TYPE(relas[i].r_info));
#endif
            }
        }
    }

    if (uintptr_t rBase = fixDynPtr(relaRaw); rBase && relasz > 0) {
        const size_t cnt = relasz / sizeof(ElfW(Rela));
        const auto *relas = reinterpret_cast<const ElfW(Rela) *>(rBase);
        for (size_t i = 0; i < cnt; ++i) {
#if INTPTR_MAX == INT64_MAX
            processReloc(relas[i].r_offset, ELF64_R_SYM(relas[i].r_info), ELF64_R_TYPE(relas[i].r_info));
#else
            processReloc(relas[i].r_offset, ELF32_R_SYM(relas[i].r_info), ELF32_R_TYPE(relas[i].r_info));
#endif
        }
    }

    if (uintptr_t rBase = fixDynPtr(relRaw); rBase && relsz > 0) {
        const size_t cnt = relsz / sizeof(ElfW(Rel));
        const auto *rels = reinterpret_cast<const ElfW(Rel) *>(rBase);
        for (size_t i = 0; i < cnt; ++i) {
#if INTPTR_MAX == INT64_MAX
            processReloc(rels[i].r_offset, ELF64_R_SYM(rels[i].r_info), ELF64_R_TYPE(rels[i].r_info));
#else
            processReloc(rels[i].r_offset, ELF32_R_SYM(rels[i].r_info), ELF32_R_TYPE(rels[i].r_info));
#endif
        }
    }

    return 0;
}

} // namespace

StockOcrVoiceBridge &StockOcrVoiceBridge::instance() {
    static StockOcrVoiceBridge sInstance;
    return sInstance;
}

void StockOcrVoiceBridge::init(const std::string &platformId,
                               bool preloadMode,
                               const StockOcrVoiceCallbacks &cbs) {
    std::lock_guard<std::mutex> lk(impl().mutex);
    impl().platformId = platformId;
    impl().preloadMode = preloadMode;
    impl().callbacks = cbs;
    impl().inited = true;
}

void StockOcrVoiceBridge::shutdown() {
    onImeClosed();
    std::lock_guard<std::mutex> lk(impl().mutex);
    impl().inited = false;
    impl().callbacks = StockOcrVoiceCallbacks{};
}

size_t StockOcrVoiceBridge::installHooks() {
    PhdrScanCtx ctx;
    {
        std::lock_guard<std::mutex> lk(impl().mutex);
        ::dl_iterate_phdr(onIteratePhdr, &ctx);
    }
    if (ctx.patchedCount > 0) {
        std::fprintf(stderr, "[StockOcrVoice] Installed %zu GOT/PLT hook slot(s) (platform=%s, preload=%d)\n",
                     ctx.patchedCount,
                     impl().platformId.empty() ? "unknown" : impl().platformId.c_str(),
                     impl().preloadMode ? 1 : 0);
    }
    return ctx.patchedCount;
}

void StockOcrVoiceBridge::onImeClosed() {
    impl().ocrStrokeCaptured.store(false, std::memory_order_release);
    impl().suppressNextScanFinish.store(false, std::memory_order_release);
    impl().ocrReleaseDeadlineMs.store(0, std::memory_order_release);
    impl().ocrPostCompleteUntilMs.store(0, std::memory_order_release);
    controlVoice(StockVoiceAction::Cancel);
}

bool StockOcrVoiceBridge::isOcrCaptureBusy() const {
    const auto &st = impl();
    if (st.ocrStrokeCaptured.load(std::memory_order_acquire) ||
        st.suppressNextScanFinish.load(std::memory_order_acquire)) {
        return true;
    }
    const int64_t until = st.ocrPostCompleteUntilMs.load(std::memory_order_acquire);
    return until > 0 && monoNowMs() < until;
}

void StockOcrVoiceBridge::controlVoice(StockVoiceAction action) {
    auto &st = impl();
    int curState = st.voiceState.load(std::memory_order_acquire);

    if (action == StockVoiceAction::Toggle) {
        if (curState == static_cast<int>(VoiceState::Listening)) {
            action = StockVoiceAction::Stop;
        } else if (curState == static_cast<int>(VoiceState::Idle)) {
            action = StockVoiceAction::Start;
        } else {
            return;
        }
    }

    if (action == StockVoiceAction::Cancel) {
        bool needUbusStop = false;
        bool needShortStop = false;
        bool wasActive = false;
        std::string stype;
        std::string tid;
        {
            std::lock_guard<std::mutex> lk(st.mutex);
            int vs = st.voiceState.load(std::memory_order_acquire);
            if (vs == static_cast<int>(VoiceState::Listening) || vs == static_cast<int>(VoiceState::Stopping)) {
                wasActive = true;
                needUbusStop = (vs == static_cast<int>(VoiceState::Listening));
                tid = st.taskId;
                stype = st.speechType;
                st.voiceState.store(static_cast<int>(VoiceState::Idle), std::memory_order_release);
                st.voiceTailUntilMs.store(monoNowMs() + 350, std::memory_order_release);
                st.sessionText.clear();
                st.shortCommitted.clear();
                needShortStop = st.shortServiceStarted;
                st.shortServiceStarted = false;
            }
        }
        if (needUbusStop) {
            std::string json = "{\"action\":\"stopSpeech\",\"taskId\":\"" + jsonEscape(tid.empty() ? "ofv_0" : tid) +
                               "\",\"saveAudioFileName\":\"\",\"speechType\":\"" +
                               jsonEscape(stype.empty() ? "speechtrans" : stype) + "\"}";
            (void)sendVoiceUbusRaw(json.c_str());
        }
        if (needShortStop) {
            (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
        }
        if (wasActive) {
            emitEvent("asr_cancel", "{\"ok\":true}");
        }
        return;
    }

    if (action == StockVoiceAction::Stop) {
        std::string tid;
        std::string stype;
        {
            std::lock_guard<std::mutex> lk(st.mutex);
            if (st.voiceState.load(std::memory_order_acquire) != static_cast<int>(VoiceState::Listening)) {
                return;
            }
            int64_t now = monoNowMs();
            st.voiceState.store(static_cast<int>(VoiceState::Stopping), std::memory_order_release);
            st.voiceStopMs.store(now, std::memory_order_release);
            st.voiceTailUntilMs.store(now + 2400, std::memory_order_release);
            tid = st.taskId;
            stype = st.speechType;
        }
        std::string json = "{\"action\":\"stopSpeech\",\"taskId\":\"" + jsonEscape(tid.empty() ? "ofv_0" : tid) +
                           "\",\"saveAudioFileName\":\"\",\"speechType\":\"" +
                           jsonEscape(stype.empty() ? "speechtrans" : stype) + "\"}";
        (void)sendVoiceUbusRaw(json.c_str());
        emitEvent("asr_stop", "{\"ok\":true}");
        return;
    }

    if (action == StockVoiceAction::Start) {
        if (!ensureVoiceDalReady()) {
            emitEvent("__toast__", "原厂语音组件未就绪");
            return;
        }

        const bool localModel = hasLocalAsrModel();
        const bool netOnline = isKernelNetworkOnline();
        if (!localModel && !netOnline) {
            emitEvent("asr_result", "{\"ok\":false,\"error\":\"当前设备无离线语音模型，请先连接Wi-Fi\"}");
            return;
        }

        bool prevListening = false;
        std::string prevTid, prevStype;
        std::string newTid, newStype, startJson;
        bool needOnlineAsrCmd = false;
        bool enableOnlineAsr = false;
        bool needShortParamCmd = false;
        bool needStartShortSvcCmd = false;

        {
            std::lock_guard<std::mutex> lk(st.mutex);
            if (st.voiceState.load(std::memory_order_acquire) == static_cast<int>(VoiceState::Listening)) {
                prevListening = true;
                prevTid = st.taskId;
                prevStype = st.speechType;
            }

            newTid = "ofv_" + std::to_string(++st.voiceSeq);
            st.sessionText.clear();
            st.shortCommitted.clear();

            if (localModel) {
                needOnlineAsrCmd = true;
                enableOnlineAsr = netOnline;
                newStype = "speechtrans";
            } else {
                if (!st.shortParamSent) {
                    needShortParamCmd = true;
                    st.shortParamSent = true;
                }
                if (!st.shortServiceStarted) {
                    needStartShortSvcCmd = true;
                    st.shortServiceStarted = true;
                }
                newStype = "shortzy";
            }

            st.taskId = newTid;
            st.speechType = newStype;
            st.voiceStartMs.store(monoNowMs(), std::memory_order_release);
            st.voiceStopMs.store(0, std::memory_order_release);
            st.voiceTailUntilMs.store(0, std::memory_order_release);
            st.voiceState.store(static_cast<int>(VoiceState::Listening), std::memory_order_release);

            if (st.is5ArgStartSpeech) {
                startJson = "{\"action\":\"startSpeech\",\"taskId\":\"" + jsonEscape(newTid) +
                            "\",\"speechType\":\"" + jsonEscape(newStype) +
                            "\",\"genieConfig\":\"{\\\"onlineStatus\\\":-1,\\\"yid\\\":\\\"Youdao_dict_pen\\\",\\\"ydSpiritApps\\\":[]}\""
                            ",\"language\":\"\",\"forceOffline\":\"" +
                            std::string(netOnline ? "0" : "1") + "\"}";
            } else {
                startJson = "{\"action\":\"startSpeech\",\"taskId\":\"" + jsonEscape(newTid) +
                            "\",\"speechType\":\"" + jsonEscape(newStype) + "\",\"genieConfig\":\"\"}";
            }
        }

        if (prevListening) {
            std::string stopPrev = "{\"action\":\"stopSpeech\",\"taskId\":\"" + jsonEscape(prevTid) +
                                   "\",\"saveAudioFileName\":\"\",\"speechType\":\"" + jsonEscape(prevStype) + "\"}";
            (void)sendVoiceUbusRaw(stopPrev.c_str());
        }
        if (needOnlineAsrCmd) {
            sendSetOnlineAsr(enableOnlineAsr);
        }
        if (needShortParamCmd) {
            std::string pJson = std::string("{\"action\":\"setSpeechParam\",\"appKey\":\"") + kYdImAppKey +
                                "\",\"appSecret\":\"" + kYdImAppSecret +
                                "\",\"langType\":\"enzh\",\"wavLength\":1920000,\"isSaveWavFile\":false,"
                                "\"version\":\"v1\",\"signType\":\"v4\",\"fileMaxNum\":500}";
            (void)sendVoiceUbusRaw(pJson.c_str());
        }
        if (needStartShortSvcCmd) {
            (void)sendVoiceUbusRaw("{\"action\":\"startSpeechShortService\"}");
        }

        emitEvent("asr_start", "{\"ok\":true}");
        std::fprintf(stderr, "[StockOcrVoice] startSpeech: %s\n", startJson.c_str());
        (void)sendVoiceUbusRaw(startJson.c_str());
    }
}

bool StockOcrVoiceBridge::isVoiceRecording() const {
    return impl().voiceState.load(std::memory_order_acquire) == static_cast<int>(VoiceState::Listening);
}

int64_t StockOcrVoiceBridge::tick(int64_t nowMs) {
    auto &st = impl();
    int64_t ocrDl = st.ocrReleaseDeadlineMs.load(std::memory_order_acquire);
    if (st.ocrStrokeCaptured.load(std::memory_order_acquire) && ocrDl > 0 && nowMs >= ocrDl) {
        st.ocrStrokeCaptured.store(false, std::memory_order_release);
        st.ocrReleaseDeadlineMs.store(0, std::memory_order_release);
        emitEvent("scan_result", "{\"ok\":false,\"text\":\"\"}");
    }

    int vs = st.voiceState.load(std::memory_order_acquire);
    if (vs == static_cast<int>(VoiceState::Listening)) {
        int64_t startMs = st.voiceStartMs.load(std::memory_order_acquire);
        if (startMs > 0 && (nowMs - startMs) >= 58000) {
            controlVoice(StockVoiceAction::Stop);
        }
        return 150;
    }

    if (vs == static_cast<int>(VoiceState::Stopping)) {
        int64_t stopMs = st.voiceStopMs.load(std::memory_order_acquire);
        if (stopMs > 0 && (nowMs - stopMs) >= 2200) {
            std::string finalTxt;
            bool stopShort = false;
            bool didFinalize = false;
            {
                std::lock_guard<std::mutex> lk(st.mutex);
                if (st.voiceState.load(std::memory_order_acquire) == static_cast<int>(VoiceState::Stopping)) {
                    didFinalize = true;
                    finalizeVoiceSuccessLocked(st, nowMs, false, finalTxt, stopShort);
                }
            }
            if (stopShort) (void)sendVoiceUbusRaw("{\"action\":\"stopSpeechShortService\"}");
            if (didFinalize) {
                emitEvent("asr_result", "{\"ok\":true,\"text\":\"" + jsonEscape(finalTxt) + "\"}");
            }
            return -1;
        }
        return 150;
    }

    ocrDl = st.ocrReleaseDeadlineMs.load(std::memory_order_acquire);
    if (st.ocrStrokeCaptured.load(std::memory_order_acquire) && ocrDl > 0) {
        return std::max<int64_t>(50, ocrDl - nowMs);
    }
    return -1;
}

void StockOcrVoiceBridge::handlePreloadTextMsg(void *self, char *data, size_t len, void *ud) {
    processTextMsgCommon(self, data, len, ud, sizeof(void *) == 8);
}

void StockOcrVoiceBridge::injectSyntheticOcrForTest(const std::string &text) {
    void *mgr = nullptr;
    using InstFn = void *(*)();
    if (auto fn = reinterpret_cast<InstFn>(resolveDalSymbol("_ZN7YDALAPI11YOCRManager8InstanceEv"))) {
        mgr = fn();
    } else if (auto fn = reinterpret_cast<InstFn>(
                   resolveDalSymbol("_ZN11YDALBASEAPI10YSingletonIN7YDALAPI11YOCRManagerEE8instanceEv"))) {
        mgr = fn();
    } else if (void **pT = reinterpret_cast<void **>(
                   resolveDalSymbol("_ZN11YDALBASEAPI10YSingletonIN7YDALAPI11YOCRManagerEE1tE"))) {
        if (*pT) mgr = *pT;
        else if (auto cr = reinterpret_cast<InstFn>(resolveDalSymbol("_ZN7YDALAPI11YOCRManager6createEv"))) {
            mgr = cr();
            if (mgr) *pT = mgr;
        }
    }

    if (queryCaptureWanted()) {
        impl().ocrStrokeCaptured.store(true, std::memory_order_release);
        emitEvent("scan_start", "{\"ok\":true}");
    }
    if (mgr) {
        if (resolveDalSymbol("_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEi")) {
            (void)hookOnOcrComplete2(mgr, &text, 0);
        } else if (resolveDalSymbol("_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEiRKi")) {
            int extra = 0;
            (void)hookOnOcrComplete3(mgr, &text, 0, &extra);
        } else {
            notifyOcrCompleteText(text);
        }
    } else {
        notifyOcrCompleteText(text);
    }
}

bool StockOcrVoiceBridge::selectStockAudioOutput(int stockType,
                                                 const std::string &btMac,
                                                 const std::string &deviceName) {
    bool dispatched = false;

    using InstFn = void *(*)();
    using SelectHeadsetFn = void (*)(void *, int, const std::string &, const std::string &);
    auto getHeadSetInst = reinterpret_cast<InstFn>(resolveDalSymbol(
        "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI14YHeadSetModuleEE8instanceEv"));
    auto selectHeadset = reinterpret_cast<SelectHeadsetFn>(resolveDalSymbol(
        "_ZN7YDALAPI14YHeadSetModule13selectHeadsetEiRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES8_"));

    void *hsInst = getHeadSetInst ? getHeadSetInst() : nullptr;
    if (!hsInst) {
        if (void **pT = reinterpret_cast<void **>(resolveDalSymbol(
                "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI14YHeadSetModuleEE1tE"))) {
            hsInst = *pT;
        }
    }
    if (hsInst && selectHeadset) {
        selectHeadset(hsInst, stockType, btMac, deviceName);
        dispatched = true;
    }

    // Read back /tmp/headSetStatus: if YHeadSetModule coerced type=4 -> 0 (e.g. cached btAddr empty)
    // or YHeadSetModule was unavailable, invoke YSoundPlayerInterface::onHeadSetStatusChanged directly.
    int curCode = -1;
    if (FILE *fp = ::fopen("/tmp/headSetStatus", "rb")) {
        char buf[96] = {};
        size_t n = ::fread(buf, 1, sizeof(buf) - 1, fp);
        ::fclose(fp);
        if (n > 0) {
            curCode = std::atoi(buf);
        }
    }

    if (curCode != stockType) {
        using SoundPlayerChangedFn = void (*)(void *, int, std::string);
        auto getSpInst = reinterpret_cast<InstFn>(resolveDalSymbol(
            "_ZN11YDALBASEAPI10YSingletonIN13YDALCOMMONAPI21YSoundPlayerInterfaceEE8instanceEv"));
        auto onSpChanged = reinterpret_cast<SoundPlayerChangedFn>(resolveDalSymbol(
            "_ZN13YDALCOMMONAPI21YSoundPlayerInterface22onHeadSetStatusChangedEiNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
        void *spInst = getSpInst ? getSpInst() : nullptr;
        if (!spInst) {
            if (void **pSp = reinterpret_cast<void **>(resolveDalSymbol(
                    "_ZN11YDALBASEAPI10YSingletonIN13YDALCOMMONAPI21YSoundPlayerInterfaceEE1tE"))) {
                spInst = *pSp;
            }
        }
        if (spInst && onSpChanged) {
            onSpChanged(spInst, stockType, btMac);
            dispatched = true;
        }

        using SetOutDevTypeFn = void (*)(void *, int, const std::string &);
        auto getVolInst = reinterpret_cast<InstFn>(resolveDalSymbol(
            "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YVolumeModuleEE8instanceEv"));
        auto setOutDevType = reinterpret_cast<SetOutDevTypeFn>(resolveDalSymbol(
            "_ZN7YDALAPI13YVolumeModule19setOutputDeviceTypeEiRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
        void *volInst = getVolInst ? getVolInst() : nullptr;
        if (!volInst) {
            if (void **pVol = reinterpret_cast<void **>(resolveDalSymbol(
                    "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YVolumeModuleEE1tE"))) {
                volInst = *pVol;
            }
        }
        if (volInst && setOutDevType) {
            setOutDevType(volInst, stockType, btMac);
        }
    }

    std::fprintf(stderr, "[StockOcrVoice] selectStockAudioOutput(type=%d, mac='%s', dispatched=%d)\n",
                 stockType, btMac.c_str(), dispatched ? 1 : 0);
    return dispatched;
}

} // namespace openfalcon

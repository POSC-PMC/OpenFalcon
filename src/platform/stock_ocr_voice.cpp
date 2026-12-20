// SPDX-License-Identifier: MIT
#ifdef _FORTIFY_SOURCE
#undef _FORTIFY_SOURCE
#endif
#define _FORTIFY_SOURCE 0

#include "openfalcon/stock_ocr_voice.h"
#include "openfalcon/elf_got_patcher.h"
#include "openfalcon/mini_json.h"
#include "openfalcon/stock_dal_symbols.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <string_view>
#include <time.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {
namespace {

const char *stockAsrAppKey() {
    if (const char *env = std::getenv("OPENFALCON_STOCK_ASR_APP_KEY"); env && env[0]) {
        return env;
    }
    return "417f20b7c2c211e9";
}

const char *stockAsrAppSecret() {
    if (const char *env = std::getenv("OPENFALCON_STOCK_ASR_APP_SECRET"); env && env[0]) {
        return env;
    }
    return "wlY6ONzhNvNIOtPeVEDAORoLKqwaB6Pt";
}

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
    size_t patchedGotSlots = 0;
    size_t restoredRelroPages = 0;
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

// ---------- RFC 8259 JSON Helpers (via shared mini_json) ----------

bool parsePayloadObject(const char *json, size_t len, mini_json::Value &out) {
    if (!json || len == 0) return false;
    std::string_view sv(json, len);
    std::string_view slice = mini_json::extractFirstJsonObjectSlice(sv);
    if (slice.empty()) return false;
    return mini_json::parse(slice, out) && out.isObject();
}

// ---------- Multi-Gen SoundRecord / UBus Sender ----------

bool sendVoiceUbusRaw(const char *json) {
    if (!json || !json[0]) return false;

    using SendFn = int (*)(void *, int, const char *);

    // Gen 3 (R3 / X7P): YDALBASEAPI::YUbusSender::Instance() + YDALBASEAPI::YUbusSender::sendMessage(int, const char*)
    auto sendBase = reinterpret_cast<SendFn>(
        resolveDalSymbol("_ZN11YDALBASEAPI11YUbusSender11sendMessageEiPKc"));
    if (sendBase) {
        StockDalSingletonSpec spec;
        spec.label = "YDALBASEAPI::YUbusSender";
        spec.instanceSym = "_ZN11YDALBASEAPI11YUbusSender8InstanceEv";
        if (void *sender = acquireStockDalSingleton(spec)) {
            sendBase(sender, 80, json);
            return true;
        }
    }

    // Gen 1 & Gen 2 (P5 / X3S / X5 / X6P): YADAPTERAPI::YUbusSender::sendMessage(int, const char*)
    auto sendAdapter = reinterpret_cast<SendFn>(
        resolveDalSymbol("_ZN11YADAPTERAPI11YUbusSender11sendMessageEiPKc"));
    if (sendAdapter) {
        StockDalSingletonSpec spec;
        spec.label = "YADAPTERAPI::YUbusSender";
        spec.singletonFnSym = "_ZN11YDALBASEAPI10YSingletonIN11YADAPTERAPI11YUbusSenderEE8instanceEv";
        spec.singletonPtrSym = "_ZN11YDALBASEAPI10YSingletonIN11YADAPTERAPI11YUbusSenderEE1tE";
        spec.createSym = "_ZN11YADAPTERAPI11YUbusSender6createEv";
        spec.ctorC1Sym = "_ZN11YADAPTERAPI11YUbusSenderC1Ev";
        spec.guardedFallbackBytes = 16384u;
        if (void *sender = acquireStockDalSingleton(spec)) {
            sendAdapter(sender, 80, json);
            return true;
        }
    }
    return false;
}

bool ensureVoiceDalReady() {
    auto &st = impl();
    if (!st.recordCenterInited.load(std::memory_order_acquire)) {
        StockDalSingletonSpec spec;
        spec.label = "YRecordCenter";
        spec.instanceSym = "_ZN7YDALAPI13YRecordCenter8InstanceEv";
        spec.singletonFnSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YRecordCenterEE8instanceEv";
        spec.singletonPtrSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YRecordCenterEE1tE";
        spec.createSym = "_ZN7YDALAPI13YRecordCenter6createEv";
        spec.ctorC1Sym = "_ZN7YDALAPI13YRecordCenterC1Ev";
        spec.guardedFallbackBytes = 16384u;
        if (void *rc = acquireStockDalSingleton(spec)) {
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
    if (enableOnline) json += stockAsrAppKey();
    json += "\",\"appSecret\":\"";
    if (enableOnline) json += stockAsrAppSecret();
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
    mini_json::Value root;
    if (!parsePayloadObject(json, len, root)) return;

    const int code = static_cast<int>(root.getInt("code", 0));
    const std::string event = root.getString("event");
    const mini_json::Value *dataObj = root.find("data");
    const mini_json::Value &scope = (dataObj && dataObj->isObject()) ? *dataObj : root;

    const std::string binId = scope.getString("binary_id");
    if (!binId.empty() && binId != "decode_thread_func_unknown") {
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

    if (event == "asr.result" || scope.hasKey("asr_result")) {
        const std::string asrTxt = scope.getString("asr_result");
        const bool isFinal = scope.getBool("is_final", false);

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
    mini_json::Value root;
    if (!parsePayloadObject(json, len, root)) return;

    const std::string action = root.getString("action");
    std::string errCode;
    if (const mini_json::Value *ecv = root.find("errorCode")) {
        if (ecv->isString()) errCode = ecv->strVal;
        else if (ecv->isNumber() && static_cast<int64_t>(ecv->numVal) != 0) {
            errCode = std::to_string(static_cast<int64_t>(ecv->numVal));
        }
    }
    if (!errCode.empty() && errCode != "0") {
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

    const mini_json::Value *resArr = root.find("result");
    if (!resArr || !resArr->isArray()) return;

    std::string partialBuf;
    std::string newlyCommitted;
    bool sawAny = false;
    bool sawPartial = false;

    for (const auto &item : resArr->arrVal) {
        if (!item.isObject() || !item.hasKey("sentence")) continue;
        const std::string sent = item.getString("sentence");
        const bool isPart = item.getBool("partial", false);
        sawAny = true;
        if (isPart) {
            sawPartial = true;
            partialBuf += sent;
        } else if (!sent.empty()) {
            newlyCommitted += sent;
        }
    }
    if (!sawAny) return;

    const bool streamEnd = root.getBool("end", false);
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

// ---------- ELF GOT/PLT Patching (via shared elf_got_patcher with RELRO restore) ----------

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
    const ElfGotHookSpec kHooks[] = {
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

    ElfGotPatchOptions opts;
    opts.hooks = kHooks;
    opts.hookCount = sizeof(kHooks) / sizeof(kHooks[0]);
    opts.shouldInspectModule = [](const struct dl_phdr_info *, const char *dlpiName, uintptr_t, uintptr_t) {
        return shouldInspectModule(dlpiName);
    };
    opts.resolveOriginal = [](const char *sym, uintptr_t replacementAddr) -> void * {
        return resolveDalSymbol(sym, replacementAddr);
    };

    ElfGotPatchStats stats;
    {
        std::lock_guard<std::mutex> lk(impl().mutex);
        stats = patchLoadedElfGotSlots(opts);
        impl().patchedGotSlots += stats.patchedSlots;
        impl().restoredRelroPages += stats.restoredRelroPages;
    }
    if (stats.patchedSlots > 0) {
        std::fprintf(stderr,
                     "[StockOcrVoice] Installed %zu GOT/PLT hook slot(s) (relro_restored=%zu, platform=%s, preload=%d)\n",
                     stats.patchedSlots,
                     stats.restoredRelroPages,
                     impl().platformId.empty() ? "unknown" : impl().platformId.c_str(),
                     impl().preloadMode ? 1 : 0);
    }
    return stats.patchedSlots;
}

void StockOcrVoiceBridge::onImeClosed() {
    impl().ocrStrokeCaptured.store(false, std::memory_order_release);
    impl().suppressNextScanFinish.store(false, std::memory_order_release);
    impl().ocrReleaseDeadlineMs.store(0, std::memory_order_release);
    impl().ocrPostCompleteUntilMs.store(0, std::memory_order_release);
    controlVoice(StockVoiceAction::Cancel);
}

bool StockOcrVoiceBridge::hasOfflineAsrModel() const {
    return hasLocalAsrModel();
}

StockOcrVoiceDiagSnapshot StockOcrVoiceBridge::getDiagSnapshot() const {
    StockOcrVoiceDiagSnapshot snap;
    auto &st = impl();
    {
        std::lock_guard<std::mutex> lk(st.mutex);
        snap.inited = st.inited;
        snap.preloadMode = st.preloadMode;
        snap.patchedGotSlots = st.patchedGotSlots;
        snap.restoredRelroPages = st.restoredRelroPages;
        snap.is5ArgStartSpeech = st.is5ArgStartSpeech;
    }
    snap.voiceRecording = isVoiceRecording();
    snap.ocrCaptureBusy = isOcrCaptureBusy();
    snap.offlineAsrModel = hasLocalAsrModel();
    return snap;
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
            std::string pJson = std::string("{\"action\":\"setSpeechParam\",\"appKey\":\"") + stockAsrAppKey() +
                                "\",\"appSecret\":\"" + stockAsrAppSecret() +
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

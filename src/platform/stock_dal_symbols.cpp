// SPDX-License-Identifier: MIT
#include "openfalcon/stock_dal_symbols.h"
#include "openfalcon/mini_json.h"

#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace openfalcon {

namespace {

std::mutex g_dalMutex;
std::vector<void *> g_dalHandles;
bool g_dalHandlesScanned = false;
std::unordered_map<std::string, void *> g_guardedFallbackObjs;

const char *const kStockDalCandidates[] = {
    "/oem/YoudaoDictPen/output/libs/libyddal_business.so",
    "/oem/secondary/YoudaoDictPen/output/libs/libyddal_business.so",
    "/oem/YoudaoDictPen/output/libs/libyddal_adapter.so",
    "/oem/secondary/YoudaoDictPen/output/libs/libyddal_adapter.so",
    "/oem/YoudaoDictPen/output/libs/libyddal_base.so",
    "/oem/secondary/YoudaoDictPen/output/libs/libyddal_base.so",
    "/oem/YoudaoDictPen/output/libs/libyddal_common_soundrecord.so",
    "/oem/secondary/YoudaoDictPen/output/libs/libyddal_common_soundrecord.so",
    "/oem/YoudaoDictPen/output/libs/libyddal_common_soundplayer.so",
    "/oem/secondary/YoudaoDictPen/output/libs/libyddal_common_soundplayer.so",
    "/oem/YoudaoDictPen/output/libs/libyddal_system.so",
    "/oem/secondary/YoudaoDictPen/output/libs/libyddal_system.so",
    "/usr/lib/libyddal_business.so",
    "/usr/lib/libyddal_adapter.so",
    "/usr/lib/libyddal_base.so",
    "/etc/miniapp/jsapis/libjsapi_export.so",
    "/oem/secondary/etc/miniapp/jsapis/libjsapi_export.so",
    "/etc/miniapp/jsapis/libjsapi_export_core.so",
    "libyddal_business.so",
    "libyddal_adapter.so",
    "libyddal_base.so",
    "libyddal_common_soundrecord.so",
    "libyddal_common_soundplayer.so",
    "libyddal_system.so",
};

void ensureDalHandlesScannedLocked() {
    if (g_dalHandlesScanned) return;
    g_dalHandlesScanned = true;
    for (const char *path : kStockDalCandidates) {
        if (void *h = ::dlopen(path, RTLD_LAZY | RTLD_NOLOAD)) {
            bool dup = false;
            for (void *existing : g_dalHandles) {
                if (existing == h) {
                    dup = true;
                    break;
                }
            }
            if (!dup) g_dalHandles.push_back(h);
        }
    }
}

void *resolveStockDalSymbolLocked(const char *sym, uintptr_t excludeAddr, void *explicitHandle) {
    if (!sym || !sym[0]) return nullptr;
    if (explicitHandle) {
        if (void *p = ::dlsym(explicitHandle, sym)) {
            if (reinterpret_cast<uintptr_t>(p) != excludeAddr) return p;
        }
    }
    ensureDalHandlesScannedLocked();
    for (void *h : g_dalHandles) {
        if (void *p = ::dlsym(h, sym)) {
            if (reinterpret_cast<uintptr_t>(p) != excludeAddr) return p;
        }
    }
    if (void *p = ::dlsym(RTLD_DEFAULT, sym)) {
        if (reinterpret_cast<uintptr_t>(p) != excludeAddr) return p;
    }
    return nullptr;
}

} // namespace

void *allocateGuardedDalObjectBuffer(size_t payloadBytes) {
    const long pageSzRaw = ::sysconf(_SC_PAGESIZE);
    const size_t pageSize = static_cast<size_t>(pageSzRaw > 0 ? pageSzRaw : 4096);
    const size_t minBytes = payloadBytes > 0 ? payloadBytes : pageSize;
    const size_t usableBytes = ((minBytes + pageSize - 1u) / pageSize) * pageSize;
    const size_t totalBytes = usableBytes + pageSize;

    void *mem = ::mmap(nullptr, totalBytes, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        return nullptr;
    }
    // Trailing guard page turns any oversized C1Ev member write into an immediate SIGSEGV
    // instead of silent heap corruption across Gen1/Gen2/Gen3 firmware.
    void *guardPage = static_cast<uint8_t *>(mem) + usableBytes;
    (void)::mprotect(guardPage, pageSize, PROT_NONE);
    return mem;
}

void *resolveStockDalSymbol(const char *sym, uintptr_t excludeAddr, void *explicitHandle) {
    std::lock_guard<std::mutex> lk(g_dalMutex);
    return resolveStockDalSymbolLocked(sym, excludeAddr, explicitHandle);
}

void *acquireStockDalSingleton(const StockDalSingletonSpec &spec, void *explicitHandle) {
    using InstFn = void *(*)();
    using CtorFn = void (*)(void *);

    void *obj = nullptr;
    if (spec.instanceSym) {
        if (auto fn = reinterpret_cast<InstFn>(resolveStockDalSymbol(spec.instanceSym, 0, explicitHandle))) {
            obj = fn();
        }
    }
    if (!obj && spec.singletonFnSym) {
        if (auto fn = reinterpret_cast<InstFn>(resolveStockDalSymbol(spec.singletonFnSym, 0, explicitHandle))) {
            obj = fn();
        }
    }
    void **singletonPtr = nullptr;
    if (spec.singletonPtrSym) {
        singletonPtr = reinterpret_cast<void **>(resolveStockDalSymbol(spec.singletonPtrSym, 0, explicitHandle));
        if (!obj && singletonPtr && *singletonPtr) {
            obj = *singletonPtr;
        }
    }
    if (!obj && spec.createSym) {
        if (auto cr = reinterpret_cast<InstFn>(resolveStockDalSymbol(spec.createSym, 0, explicitHandle))) {
            obj = cr();
            if (obj && singletonPtr && !*singletonPtr) *singletonPtr = obj;
        }
    }
    if (!obj && spec.ctorC1Sym) {
        if (auto ctor = reinterpret_cast<CtorFn>(resolveStockDalSymbol(spec.ctorC1Sym, 0, explicitHandle))) {
            const std::string key = spec.label ? spec.label : spec.ctorC1Sym;
            std::lock_guard<std::mutex> lk(g_dalMutex);
            auto it = g_guardedFallbackObjs.find(key);
            if (it != g_guardedFallbackObjs.end()) {
                obj = it->second;
            } else {
                obj = allocateGuardedDalObjectBuffer(spec.guardedFallbackBytes);
                if (obj) {
                    g_guardedFallbackObjs[key] = obj;
                    std::fprintf(stderr,
                                 "[StockDal] WARN: %s singleton factory missing; using %zuB guarded C1Ev buffer (%p)\n",
                                 key.c_str(), spec.guardedFallbackBytes, obj);
                    ctor(obj);
                    if (singletonPtr && !*singletonPtr) *singletonPtr = obj;
                }
            }
        }
    }
    return obj;
}

int stockDalGetScreenState(void *explicitHandle) {
    using GetFn = int (*)(void *);
    StockDalSingletonSpec spec;
    spec.label = "YBrightnessModule";
    spec.singletonFnSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI17YBrightnessModuleEE8instanceEv";
    spec.singletonPtrSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI17YBrightnessModuleEE1tE";
    void *inst = acquireStockDalSingleton(spec, explicitHandle);
    if (!inst) return -1;
    if (auto fn = reinterpret_cast<GetFn>(
            resolveStockDalSymbol("_ZN7YDALAPI17YBrightnessModule14getScreenStateEv", 0, explicitHandle))) {
        return fn(inst);
    }
    return -1;
}

bool stockDalSetScreenOnOff(bool on, void *explicitHandle) {
    using SetFn = int (*)(void *, int);
    StockDalSingletonSpec spec;
    spec.label = "YBrightnessModule";
    spec.singletonFnSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI17YBrightnessModuleEE8instanceEv";
    spec.singletonPtrSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI17YBrightnessModuleEE1tE";
    void *inst = acquireStockDalSingleton(spec, explicitHandle);
    if (!inst) return false;
    if (auto fn = reinterpret_cast<SetFn>(
            resolveStockDalSymbol("_ZN7YDALAPI17YBrightnessModule11screenOnOffEi", 0, explicitHandle))) {
        (void)fn(inst, on ? 1 : 0);
        return true;
    }
    return false;
}

int stockDalQueryPersistedRightHand(bool gripRightRotates180, void *explicitHandle) {
    using InstFn = void *(*)();
    using BoolSelfFn = bool (*)(void *);

    if (auto instFn = reinterpret_cast<InstFn>(
            resolveStockDalSymbol("_ZN7YDALAPI17YSystemInfoModule8InstanceEv", 0, explicitHandle))) {
        if (auto flippedFn = reinterpret_cast<BoolSelfFn>(
                resolveStockDalSymbol("_ZN7YDALAPI17YSystemInfoModule15getScreenFlipedEv", 0, explicitHandle))) {
            if (void *inst = instFn()) {
                const bool flipped = flippedFn(inst);
                const bool isRight = gripRightRotates180 ? flipped : !flipped;
                return isRight ? 1 : 0;
            }
        }
    }
    if (auto instFn = reinterpret_cast<InstFn>(resolveStockDalSymbol(
            "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI21YSettingManagerModuleEE8instanceEv", 0, explicitHandle))) {
        if (auto rhFn = reinterpret_cast<BoolSelfFn>(resolveStockDalSymbol(
                "_ZNK7YDALAPI21YSettingManagerModule15isRightHandModeEv", 0, explicitHandle))) {
            if (void *inst = instFn()) {
                return rhFn(inst) ? 1 : 0;
            }
        }
    }
    return -1;
}

bool stockDalNotifyConnectivityToggle(bool isBluetooth, bool enabled) {
    using SetBoolFn = void (*)(void *, bool);
    if (!isBluetooth) {
        StockDalSingletonSpec spec;
        spec.label = "YWifiModule";
        spec.instanceSym = "_ZN7YDALAPI11YWifiModule8InstanceEv";
        spec.singletonFnSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI11YWifiModuleEE8instanceEv";
        spec.singletonPtrSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI11YWifiModuleEE1tE";
        void *inst = acquireStockDalSingleton(spec);
        if (!inst) return false;
        const char *syms[] = {
            "_ZN7YDALAPI11YWifiModule14setWifiEnabledEb",
            "_ZN7YDALAPI11YWifiModule10enableWifiEb",
        };
        for (const char *s : syms) {
            if (auto fn = reinterpret_cast<SetBoolFn>(resolveStockDalSymbol(s))) {
                fn(inst, enabled);
                return true;
            }
        }
        return false;
    }

    StockDalSingletonSpec spec;
    spec.label = "YBluetoothModule";
    spec.instanceSym = "_ZN7YDALAPI16YBluetoothModule8InstanceEv";
    spec.singletonFnSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI16YBluetoothModuleEE8instanceEv";
    spec.singletonPtrSym = "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI16YBluetoothModuleEE1tE";
    void *inst = acquireStockDalSingleton(spec);
    if (!inst) return false;
    const char *syms[] = {
        "_ZN7YDALAPI16YBluetoothModule19setBluetoothEnabledEb",
        "_ZN7YDALAPI16YBluetoothModule15enableBluetoothEb",
        "_ZN7YDALAPI16YBluetoothModule12setBtEnabledEb",
    };
    for (const char *s : syms) {
        if (auto fn = reinterpret_cast<SetBoolFn>(resolveStockDalSymbol(s))) {
            fn(inst, enabled);
            return true;
        }
    }
    return false;
}

std::string exportStockDiagJson(bool sidecarMode,
                                const std::string &platformId,
                                const StockOcrVoiceDiagSnapshot *ocrVoiceSnap) {
    struct SymProbe {
        const char *group;
        const char *sym;
    };
    static const SymProbe kProbes[] = {
        {"ocr", "_ZN7YDALAPI11YOCRManager8InstanceEv"},
        {"ocr", "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI11YOCRManagerEE8instanceEv"},
        {"ocr", "_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEi"},
        {"ocr", "_ZN7YDALAPI11YOCRManager13onOcrCompleteERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEiRKi"},
        {"voice", "_ZN7YDALAPI13YRecordCenter8InstanceEv"},
        {"voice", "_ZN11YDALBASEAPI10YSingletonIN7YDALAPI13YRecordCenterEE8instanceEv"},
        {"voice", "_ZN11YDALBASEAPI11YUbusSender11sendMessageEiPKc"},
        {"voice", "_ZN11YADAPTERAPI11YUbusSender11sendMessageEiPKc"},
        {"voice", "_ZN13YDALCOMMONAPI21YSoundRecordInterface11startSpeechENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES6_S6_S6_S6_"},
        {"audio", "_ZN7YDALAPI14YHeadSetModule13selectHeadsetEiRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES8_"},
        {"audio", "_ZN13YDALCOMMONAPI21YSoundPlayerInterface22onHeadSetStatusChangedEiNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"},
        {"audio", "_ZN7YDALAPI13YVolumeModule19setOutputDeviceTypeEiRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"},
        {"display", "_ZN7YDALAPI17YBrightnessModule14getScreenStateEv"},
        {"display", "_ZN7YDALAPI17YBrightnessModule11screenOnOffEi"},
        {"system", "_ZN7YDALAPI17YSystemInfoModule15getScreenFlipedEv"},
        {"system", "_ZNK7YDALAPI21YSettingManagerModule15isRightHandModeEv"},
        {"wifi", "_ZN7YDALAPI11YWifiModule8InstanceEv"},
        {"bt", "_ZN7YDALAPI16YBluetoothModule8InstanceEv"},
        {"dbus", "_ZN11YDALBASEAPI15YDBusConnectionC1Ev"},
    };

    size_t loadedLibCount = 0;
    {
        std::lock_guard<std::mutex> lk(g_dalMutex);
        ensureDalHandlesScannedLocked();
        loadedLibCount = g_dalHandles.size();
    }

    std::string out = "{\"ok\":true,\"sidecarMode\":";
    out += (sidecarMode ? "true" : "false");
    out += ",\"platformId\":\"" + mini_json::escapeString(platformId) + "\"";
    out += ",\"loadedDalLibs\":" + std::to_string(loadedLibCount);

    if (ocrVoiceSnap) {
        out += ",\"ocrVoice\":{\"inited\":" + std::string(ocrVoiceSnap->inited ? "true" : "false") +
               ",\"preloadMode\":" + std::string(ocrVoiceSnap->preloadMode ? "true" : "false") +
               ",\"patchedGotSlots\":" + std::to_string(ocrVoiceSnap->patchedGotSlots) +
               ",\"restoredRelroPages\":" + std::to_string(ocrVoiceSnap->restoredRelroPages) +
               ",\"voiceRecording\":" + std::string(ocrVoiceSnap->voiceRecording ? "true" : "false") +
               ",\"ocrCaptureBusy\":" + std::string(ocrVoiceSnap->ocrCaptureBusy ? "true" : "false") +
               ",\"offlineAsrModel\":" + std::string(ocrVoiceSnap->offlineAsrModel ? "true" : "false") +
               ",\"is5ArgStartSpeech\":" + std::string(ocrVoiceSnap->is5ArgStartSpeech ? "true" : "false") + "}";
    }

    out += ",\"symbols\":[";
    for (size_t i = 0; i < sizeof(kProbes) / sizeof(kProbes[0]); ++i) {
        if (i > 0) out += ",";
        const bool found = (resolveStockDalSymbol(kProbes[i].sym) != nullptr);
        out += "{\"group\":\"" + std::string(kProbes[i].group) +
               "\",\"symbol\":\"" + mini_json::escapeString(kProbes[i].sym) +
               "\",\"resolved\":" + (found ? "true" : "false") + "}";
    }
    out += "]}";
    return out;
}

} // namespace openfalcon

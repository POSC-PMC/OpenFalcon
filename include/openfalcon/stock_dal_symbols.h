// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace openfalcon {

struct StockDalSingletonSpec {
    const char *label = "unknown";
    const char *instanceSym = nullptr;      // T::Instance()
    const char *singletonFnSym = nullptr;   // YSingleton<T>::instance()
    const char *singletonPtrSym = nullptr;  // YSingleton<T>::t
    const char *createSym = nullptr;        // T::create()
    const char *ctorC1Sym = nullptr;        // T::T() fallback (uses guarded mmap buffer)
    size_t guardedFallbackBytes = 16384u;
};

struct StockOcrVoiceDiagSnapshot {
    bool inited = false;
    bool preloadMode = false;
    size_t patchedGotSlots = 0;
    size_t restoredRelroPages = 0;
    bool voiceRecording = false;
    bool ocrCaptureBusy = false;
    bool offlineAsrModel = false;
    bool is5ArgStartSpeech = false;
};

// Allocates a zero-initialized page-aligned buffer backed by a trailing PROT_NONE guard page.
// Prevents silent heap corruption when stock C++ constructors grow across firmware generations.
void *allocateGuardedDalObjectBuffer(size_t payloadBytes = 16384u);

// Unified symbol resolver across loaded stock libyddal_*.so / libjsapi_export*.so / RTLD_DEFAULT.
// Zero QuickJS / JQuick dependencies so it is safe inside libof_stock_sidecar.so.
void *resolveStockDalSymbol(const char *sym, uintptr_t excludeAddr = 0, void *explicitHandle = nullptr);

// Acquires a stock DAL singleton safely: Instance -> YSingleton::instance -> *YSingleton::t -> create -> guarded C1Ev.
void *acquireStockDalSingleton(const StockDalSingletonSpec &spec, void *explicitHandle = nullptr);

// Centralized wrappers for stock DAL settings/power/connectivity modules.
int stockDalGetScreenState(void *explicitHandle = nullptr); // -1 if unavailable
bool stockDalSetScreenOnOff(bool on, void *explicitHandle = nullptr);
// Returns 1=right-hand, 0=left-hand, -1=unavailable.
int stockDalQueryPersistedRightHand(bool gripRightRotates180, void *explicitHandle = nullptr);
// Best-effort stock module notification when Host toggles Wi-Fi or Bluetooth (never throws).
bool stockDalNotifyConnectivityToggle(bool isBluetooth, bool enabled);

// Exports JSON report of resolved stock DAL symbols, libraries, and OCR/Voice hook stats.
std::string exportStockDiagJson(bool sidecarMode,
                                const std::string &platformId,
                                const StockOcrVoiceDiagSnapshot *ocrVoiceSnap = nullptr);

} // namespace openfalcon

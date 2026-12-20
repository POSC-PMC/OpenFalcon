// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/stock_dal_symbols.h"

#include <cstdint>
#include <functional>
#include <string>

namespace openfalcon {

enum class StockVoiceAction : uint32_t {
    Toggle = 0,
    Start  = 1,
    Stop   = 2,
    Cancel = 3,
};

struct StockOcrVoiceCallbacks {
    std::function<void(const std::string &evType, const std::string &rawJson)> emitAidEvent;
    std::function<bool()> isOcrCaptureActive;
};

class StockOcrVoiceBridge {
public:
    static StockOcrVoiceBridge &instance();

    void init(const std::string &platformId,
              bool preloadMode,
              const StockOcrVoiceCallbacks &cbs);
    void shutdown();

    // Scans loaded DAL shared libraries via dl_iterate_phdr and installs GOT/PLT hooks.
    // Safe & idempotent to call multiple times (e.g. after /oem/secondary mounts on X7 Pro).
    size_t installHooks();

    // Called when OpenFalcon IME closes so active voice dictation or latched scan state resets.
    void onImeClosed();

    // Controls stock SoundRecord ASR session (Toggle / Start / Stop / Cancel).
    void controlVoice(StockVoiceAction action);
    bool isVoiceRecording() const;
    bool isOcrCaptureBusy() const;
    bool hasOfflineAsrModel() const;
    StockOcrVoiceDiagSnapshot getDiagSnapshot() const;

    // Periodic timer tick. Returns ms until next required wakeup, or -1 when idle.
    int64_t tick(int64_t nowMs);

    // Entrypoint also callable from LD_PRELOAD extern "C" wrapper in stock_sidecar_preload.cpp
    void handlePreloadTextMsg(void *self, char *data, size_t len, void *ud);

    // Diagnostic/test helper to exercise the real YOCRManager hook & lookup-suppression pipeline
    void injectSyntheticOcrForTest(const std::string &text);

    // Syncs stock audio output route (0=speaker, 4=bluetooth) through YHeadSetModule / SoundPlayer
    bool selectStockAudioOutput(int stockType, const std::string &btMac, const std::string &deviceName);
};

} // namespace openfalcon

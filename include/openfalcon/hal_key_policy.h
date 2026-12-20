// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/platform_config.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon::hal_key {

constexpr int64_t kHomeLongPressMs = 480;
constexpr int64_t kPowerLongPressMs = 750;

struct HalKeyDispatchResult {
    bool wakeScreen = false;
    bool fireHome = false;
    bool fireHomeLong = false;
    bool firePowerShort = false;
    bool firePowerMenu = false;
    const char *mediaAction = nullptr;
    bool emitRawKey = false;
    std::string rawKeyName;
};

inline std::string rawKeyNameForCode(int code, const HardwareHalConfig &hal) {
    if (hal.isPenTipKey(code)) return (code == 184) ? "PEN_BTN" : "PEN_TIP";
    if (code == hal.powerKeyCode) return "POWER";
    if (hal.isFuncKey(code) || hal.isHomeKey(code)) return "FUNC";
    if (code == 114) return "VOLUMEDOWN";
    if (code == 115) return "VOLUMEUP";
    return "KEY_" + std::to_string(code);
}

inline const char *mediaActionForKeyCode(int code) {
    switch (code) {
        case 164: return "toggle"; // KEY_PLAYPAUSE
        case 200:
        case 207: return "play";   // KEY_PLAYCD / KEY_PLAY
        case 201:
        case 119: return "pause";  // KEY_PAUSECD / KEY_PAUSE
        case 166:
        case 128: return "stop";   // KEY_STOPCD / KEY_STOP
        case 163: return "next";   // KEY_NEXTSONG
        case 165: return "prev";   // KEY_PREVIOUSSONG
        default:  return nullptr;
    }
}

struct HalKeyStateMachine {
    int heldHomeCode = 0;
    int64_t homeDownMs = 0;
    bool homeHoldConsumed = false;
    bool homeWakeConsumed = false;

    bool powerKeyHeld = false;
    int64_t powerDownMs = 0;
    bool powerHoldConsumed = false;
    bool powerWakeConsumed = false;

    void reset() {
        heldHomeCode = 0;
        homeDownMs = 0;
        homeHoldConsumed = false;
        homeWakeConsumed = false;
        powerKeyHeld = false;
        powerDownMs = 0;
        powerHoldConsumed = false;
        powerWakeConsumed = false;
    }

    HalKeyDispatchResult onKeyEvent(int code,
                                    bool down,
                                    int64_t nowMs,
                                    bool screenOff,
                                    bool screenAsleep,
                                    bool keyMonEnabled,
                                    bool hasRawKeyHandler,
                                    const HardwareHalConfig &hal) {
        HalKeyDispatchResult res;
        if (hasRawKeyHandler && !screenOff && code != hal.powerKeyCode) {
            res.emitRawKey = true;
            res.rawKeyName = rawKeyNameForCode(code, hal);
        }
        if (!keyMonEnabled) return res;
        if (hal.isPenTipKey(code)) return res;

        if (hal.isHomeKey(code)) {
            if (down) {
                heldHomeCode = code;
                homeDownMs = nowMs;
                homeHoldConsumed = false;
                if (screenAsleep) {
                    homeWakeConsumed = true;
                    res.wakeScreen = true;
                } else {
                    homeWakeConsumed = false;
                }
            } else {
                const bool wakeOnly = homeWakeConsumed;
                const bool holdDone = homeHoldConsumed;
                const bool matchCode = (heldHomeCode == code);
                heldHomeCode = 0;
                homeHoldConsumed = false;
                homeWakeConsumed = false;
                if (screenAsleep) {
                    res.wakeScreen = true;
                } else if (matchCode && !holdDone && !wakeOnly) {
                    res.fireHome = true;
                }
            }
        } else if (code == hal.powerKeyCode) {
            if (down) {
                powerKeyHeld = true;
                powerDownMs = nowMs;
                powerHoldConsumed = false;
                if (screenAsleep) {
                    powerWakeConsumed = true;
                    res.wakeScreen = true;
                } else {
                    powerWakeConsumed = false;
                }
            } else {
                const bool wasHeld = powerKeyHeld;
                const bool holdDone = powerHoldConsumed;
                const bool wakeDone = powerWakeConsumed;
                powerKeyHeld = false;
                powerHoldConsumed = false;
                powerWakeConsumed = false;
                // If kernel PMIC mem-suspend wakeup swallowed the KEY_POWER press edge,
                // releasing while still asleep must wake the screen on this single press.
                if (screenAsleep) {
                    res.wakeScreen = true;
                } else if (wasHeld && !holdDone && !wakeDone) {
                    res.firePowerShort = true;
                }
            }
        } else if (down) {
            res.mediaAction = mediaActionForKeyCode(code);
        }
        return res;
    }

    int64_t onTimerTick(int64_t nowMs,
                        bool keyMonEnabled,
                        bool &outFireHomeLong,
                        bool &outFirePowerMenu) {
        outFireHomeLong = false;
        outFirePowerMenu = false;
        if (!keyMonEnabled) return -1;

        int64_t nextMs = -1;
        auto mergeMs = [&](int64_t t) {
            if (t < 0) return;
            if (nextMs < 0 || t < nextMs) nextMs = t;
        };

        if (heldHomeCode != 0 && !homeHoldConsumed) {
            const int64_t elapsed = std::max<int64_t>(0, nowMs - homeDownMs);
            if (elapsed >= kHomeLongPressMs) {
                homeHoldConsumed = true;
                outFireHomeLong = true;
            } else {
                mergeMs(kHomeLongPressMs - elapsed);
            }
        }
        if (powerKeyHeld && !powerHoldConsumed) {
            const int64_t elapsed = std::max<int64_t>(0, nowMs - powerDownMs);
            if (elapsed >= kPowerLongPressMs) {
                powerHoldConsumed = true;
                outFirePowerMenu = true;
            } else {
                mergeMs(kPowerLongPressMs - elapsed);
            }
        }
        return nextMs;
    }
};

} // namespace openfalcon::hal_key

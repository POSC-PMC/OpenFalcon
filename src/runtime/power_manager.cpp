// SPDX-License-Identifier: MIT
#include "openfalcon/power_manager.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/platform_config.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {

namespace {

const int64_t kDimTimeoutMs = 20000;       // 20s idle -> dim
const int64_t kScreenOffTimeoutMs = 45000; // 45s idle -> 0 + 0fps freeze
const int64_t kPowerHoldMs = 750;
const int64_t kFuncHoldVoiceMs = 520;      // Long-press side func key -> toggle Voice Input (ASR)
const int64_t kFuncDoubleClickMs = 270;    // Double-click side func key -> Go Home

int64_t nowMonotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

} // namespace

PowerManager::PowerManager(WlCairoWindow *window, DomBridge *domBridge)
    : mWindow(window), mDomBridge(domBridge) {}

PowerManager::~PowerManager() {
    shutdown();
}

int PowerManager::readBacklight() const {
    if (DeviceHalHub::instance().isInitialized()) {
        return DeviceHalHub::instance().getBacklightRaw();
    }
    const auto &hal = activeDeviceProfile().hal;
    int defVal = std::clamp(hal.backlightDefault, 1, std::max(1, hal.backlightMax));
    if (hal.backlightPath.empty()) return defVal;
    FILE *fp = fopen(hal.backlightPath.c_str(), "r");
    if (!fp) return defVal;
    int v = defVal;
    if (fscanf(fp, "%d", &v) != 1) v = defVal;
    fclose(fp);
    return std::clamp(v, 0, std::max(1, hal.backlightMax));
}

void PowerManager::writeBacklight(int val) {
    if (DeviceHalHub::instance().isInitialized()) {
        (void)DeviceHalHub::instance().setBacklightRawTransient(val);
        return;
    }
    const auto &hal = activeDeviceProfile().hal;
    if (hal.backlightPath.empty()) return;
    val = std::clamp(val, 0, std::max(1, hal.backlightMax));
    FILE *fp = fopen(hal.backlightPath.c_str(), "w");
    if (!fp) return;
    fprintf(fp, "%d\n", val);
    fclose(fp);
}

void PowerManager::setAppKeepScreenOn(bool on) {
    if (mAppKeepScreenOn == on) return;
    mAppKeepScreenOn = on;
    if (on) {
        if (mScreenOff) setScreenOff(false);
        notifyUserActivity();
    } else {
        mLastActivityMs = nowMonotonicMs();
    }
}

void PowerManager::init() {
    const auto &hal = activeDeviceProfile().hal;
    int maxBl = std::max(1, hal.backlightMax);
    int defBl = std::clamp(hal.backlightDefault, 1, maxBl);
    int cur = readBacklight();
    mActiveBrightness = (cur >= 10 && cur <= maxBl) ? cur : defBl;
    writeBacklight(mActiveBrightness);
    mLastActivityMs = nowMonotonicMs();

    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != nullptr) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        std::string p = std::string("/dev/input/") + ent->d_name;
        int fd = open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;

        unsigned long evbits = 0;
        unsigned long absbits = 0;
        ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), &evbits);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), &absbits);
        // Only attach pure hardware button devices here (touch goes via Wayland seat)
        if ((evbits & (1UL << EV_KEY)) && !(evbits & (1UL << EV_ABS))) {
            mEvdevFds.push_back(fd);
        } else {
            close(fd);
        }
    }
    closedir(d);
}

void PowerManager::shutdown() {
    for (int fd : mEvdevFds) {
        if (fd >= 0) close(fd);
    }
    mEvdevFds.clear();
}

void PowerManager::appendPollFds(std::vector<struct pollfd> &pfds) const {
    for (int fd : mEvdevFds) {
        pfds.push_back(pollfd{fd, POLLIN, 0});
    }
}

void PowerManager::notifyUserActivity() {
    mLastActivityMs = nowMonotonicMs();
    if (mScreenOff) {
        setScreenOff(false);
        return;
    }
    if (mDimmed) {
        mDimmed = false;
        writeBacklight(mActiveBrightness);
    }
}

void PowerManager::setScreenOff(bool off) {
    if (mScreenOff == off) return;
    mScreenOff = off;
    if (off) {
        mDimmed = false;
        writeBacklight(0);
        if (mDomBridge) mDomBridge->dispatchLifecycleAppShow(false);
    } else {
        mLastActivityMs = nowMonotonicMs();
        mDimmed = false;
        writeBacklight(mActiveBrightness);
        if (mDomBridge) mDomBridge->dispatchLifecycleAppShow(true);
        if (mWindow) mWindow->markDirty();
    }
}

void PowerManager::setBrightness(int level) {
    int maxBl = std::max(8, activeDeviceProfile().hal.backlightMax);
    mActiveBrightness = std::clamp(level, 8, maxBl);
    mDimmed = false;
    mLastActivityMs = nowMonotonicMs();
    if (!mScreenOff) {
        if (DeviceHalHub::instance().isInitialized()) {
            (void)DeviceHalHub::instance().setBacklightRaw(mActiveBrightness);
        } else {
            writeBacklight(mActiveBrightness);
        }
    }
}

void PowerManager::executePowerAction(PowerAction action) {
    switch (action) {
        case PowerAction::ScreenOff:
            setScreenOff(true);
            break;
        case PowerAction::SwitchStock:
            sync();
            if (access("/usr/local/sbin/openpenos-kexec-stock", X_OK) == 0) {
                (void)system("/usr/local/sbin/openpenos-kexec-stock &");
            } else if (access("/usr/sbin/openpenos-kexec-stock", X_OK) == 0) {
                (void)system("/usr/sbin/openpenos-kexec-stock &");
            } else {
                // In OpenPenOS dual-boot, regular reboot boots stock unless OpenPenOS trigger is held
                (void)system("systemctl reboot");
            }
            break;
        case PowerAction::Reboot:
            sync();
            (void)system("systemctl reboot");
            break;
        case PowerAction::PowerOff:
            writeBacklight(0);
            sync();
            (void)system("systemctl poweroff");
            break;
        case PowerAction::Cancel:
        default:
            break;
    }
}

void PowerManager::performSingleBackClick() {
    if (mWindow && mWindow->isPowerMenuActive()) {
        mWindow->closePowerMenu();
    } else if (mWindow && mWindow->isImeActive()) {
        mWindow->closeIme("", true);
    } else {
        if (!mDomBridge || !mDomBridge->dispatchNavigateBack()) {
            if (mGoHomeCb) mGoHomeCb();
        }
    }
}

void PowerManager::processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) {
    const auto &hal = activeDeviceProfile().hal;
    int64_t now = nowMonotonicMs();
    for (size_t i = 0; i < mEvdevFds.size() && (startIdx + i) < pfds.size(); ++i) {
        if (!(pfds[startIdx + i].revents & POLLIN)) continue;
        struct input_event ev{};
        while (read(mEvdevFds[i], &ev, sizeof(ev)) == sizeof(ev)) {
            if (ev.type != EV_KEY) continue;
            if (ev.value == 2) continue; // kernel key auto-repeat

            int code = ev.code;
            bool down = (ev.value == 1);

            auto keyNameForCode = [&](int c) -> std::string {
                if (hal.isPenTipKey(c)) {
                    return (c == 184) ? "PEN_BTN" : "PEN_TIP";
                }
                if (c == hal.powerKeyCode) return "POWER";
                if (hal.isFuncKey(c)) return "FUNC";
                if (c == KEY_VOLUMEDOWN) return "VOLUMEDOWN";
                if (c == KEY_VOLUMEUP) return "VOLUMEUP";
                return "KEY_" + std::to_string(c);
            };

            // Pen-tip micro-switch: handled by openpen-aid for scan stitching;
            // here we wake/keep screen awake and forward optional raw hardware key event without
            // interfering with Power / Side-Function-Key hold state!
            if (hal.isPenTipKey(code)) {
                if (down) {
                    if (mScreenOff) setScreenOff(false);
                    notifyUserActivity();
                } else {
                    notifyUserActivity();
                }
                const std::string kname = keyNameForCode(code);
                if (mDomBridge) {
                    mDomBridge->dispatchHardwareKey(kname, down ? 1 : 0);
                }
                if (mRawKeyCb) {
                    mRawKeyCb(kname, down, static_cast<uint32_t>(code));
                }
                continue;
            }

            if (down) {
                mHeldKeyCode = code;
                mKeyDownMs = now;
                mKeyHoldTriggered = false;
                if (code != hal.powerKeyCode && !mScreenOff) {
                    const std::string kname = keyNameForCode(code);
                    if (mRawKeyCb) mRawKeyCb(kname, true, static_cast<uint32_t>(code));
                    if (!hal.isFuncKey(code) && mDomBridge) {
                        mDomBridge->dispatchHardwareKey(kname, 1);
                    }
                }
            } else {
                int64_t heldMs = (mHeldKeyCode == code) ? (now - mKeyDownMs) : 0;
                bool alreadyHandled = mKeyHoldTriggered;
                mHeldKeyCode = 0;
                mKeyHoldTriggered = false;
                if (code != hal.powerKeyCode && !mScreenOff && mRawKeyCb) {
                    mRawKeyCb(keyNameForCode(code), false, static_cast<uint32_t>(code));
                }
                if (alreadyHandled) continue;

                if (code == hal.powerKeyCode) {
                    if (mWindow && mWindow->isPowerMenuActive()) {
                        mWindow->closePowerMenu();
                    } else if (mScreenOff) {
                        setScreenOff(false);
                    } else if (heldMs >= kPowerHoldMs) {
                        notifyUserActivity();
                        mWindow->openPowerMenu([this](PowerAction act) { executePowerAction(act); });
                    } else {
                        setScreenOff(true);
                    }
                    continue;
                }

                // Non-power button wakes screen first
                if (mScreenOff) {
                    setScreenOff(false);
                    continue;
                }
                notifyUserActivity();

                if (hal.isFuncKey(code)) {
                    // Long press (if released right around threshold before timer tick) -> Voice toggle
                    if (heldMs >= kFuncHoldVoiceMs) {
                        mPendingFuncClicks = 0;
                        if (mVoiceToggleCb) mVoiceToggleCb("func_key");
                        continue;
                    }

                    // If voice recording is currently active, a single short press stops & transcribes immediately!
                    if (mVoiceActiveCb && mVoiceActiveCb()) {
                        mPendingFuncClicks = 0;
                        if (mVoiceToggleCb) mVoiceToggleCb("func_key");
                        continue;
                    }

                    // Double-click detection: 2 short clicks within kFuncDoubleClickMs -> Go Home!
                    if (mPendingFuncClicks == 1 && (now - mFirstFuncClickUpMs) <= kFuncDoubleClickMs) {
                        mPendingFuncClicks = 0;
                        if (mWindow && mWindow->isPowerMenuActive()) mWindow->closePowerMenu();
                        if (mWindow && mWindow->isImeActive()) mWindow->closeIme("", true);
                        if (mGoHomeCb) mGoHomeCb();
                    } else {
                        mPendingFuncClicks = 1;
                        mFirstFuncClickUpMs = now;
                    }
                } else {
                    if (mDomBridge) mDomBridge->dispatchHardwareKey(keyNameForCode(code), 0);
                }
            }
        }
    }
}

int64_t PowerManager::checkIdleAndHoldTimers(int64_t nowMs) {
    const auto &hal = activeDeviceProfile().hal;
    int64_t nextWake = -1;

    // Pending single-click vs double-click disambiguation timer on side function key
    if (mPendingFuncClicks == 1 && mHeldKeyCode == 0) {
        int64_t sinceClick = nowMs - mFirstFuncClickUpMs;
        if (sinceClick >= kFuncDoubleClickMs) {
            mPendingFuncClicks = 0;
            performSingleBackClick();
        } else {
            nextWake = kFuncDoubleClickMs - sinceClick;
        }
    }

    // Long-press detection while button is still held down
    if (mHeldKeyCode != 0 && !mKeyHoldTriggered) {
        int64_t threshold = (mHeldKeyCode == hal.powerKeyCode) ? kPowerHoldMs : kFuncHoldVoiceMs;
        int64_t elapsed = nowMs - mKeyDownMs;
        if (elapsed >= threshold) {
            mKeyHoldTriggered = true;
            mPendingFuncClicks = 0;
            if (mHeldKeyCode == hal.powerKeyCode) {
                if (mScreenOff) setScreenOff(false);
                notifyUserActivity();
                if (mWindow) {
                    mWindow->openPowerMenu([this](PowerAction act) { executePowerAction(act); });
                }
            } else if (hal.isFuncKey(mHeldKeyCode)) {
                if (mScreenOff) setScreenOff(false);
                notifyUserActivity();
                if (mVoiceToggleCb) {
                    mVoiceToggleCb("func_key");
                }
            }
        } else {
            int64_t rem = threshold - elapsed;
            nextWake = (nextWake < 0) ? rem : std::min(nextWake, rem);
        }
    }

    // Screen idle dim / off policy (skip when remote debug keep-awake flag or app wakelock is active)
    const char *keepEnv = std::getenv("OPENFALCON_KEEP_AWAKE");
    const bool keepAwake = mAppKeepScreenOn ||
                           (keepEnv && std::strcmp(keepEnv, "1") == 0) ||
                           (::access("/tmp/of_keep_awake", F_OK) == 0);
    if (!mScreenOff && !keepAwake) {
        int64_t idle = nowMs - mLastActivityMs;
        if (idle >= kScreenOffTimeoutMs) {
            setScreenOff(true);
        } else if (idle >= kDimTimeoutMs) {
            if (!mDimmed) {
                mDimmed = true;
                writeBacklight(std::min(std::max(1, hal.backlightDim), mActiveBrightness));
            }
            int64_t rem = kScreenOffTimeoutMs - idle;
            nextWake = (nextWake < 0) ? rem : std::min(nextWake, rem);
        } else {
            int64_t rem = kDimTimeoutMs - idle;
            nextWake = (nextWake < 0) ? rem : std::min(nextWake, rem);
        }
    }
    return nextWake;
}

} // namespace openfalcon

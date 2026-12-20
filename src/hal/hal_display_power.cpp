// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "device_hal_internal.h"
#include "openfalcon/display_power_policy.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace openfalcon {

namespace hal_internal {

const std::vector<std::string> &writableTouchSuspendNodes() {
    static const std::vector<std::string> sNodes = []() {
        std::vector<std::string> candidates = {
            "/sys/devices/platform/ff220000.spi/spi_master/spi0/spi0.0/sitronix_ts_spi.0/ts_suspend",
            "/sys/devices/platform/ff270000.spi/spi_master/spi0/spi0.0/sitronix_ts_spi.0/ts_suspend",
            "/sys/devices/platform/4190000.spi1/spi_master/spi1/spi1.0/sitronix_ts_spi.0/ts_suspend",
            "/sys/kernel/touchscreen/tp_suspend",
        };
        if (DIR *plat = ::opendir("/sys/devices/platform")) {
            struct dirent *de = nullptr;
            while ((de = ::readdir(plat)) != nullptr) {
                if (std::strstr(de->d_name, ".spi") == nullptr) continue;
                for (const char *bus : {"spi0", "spi1"}) {
                    std::string devDir = std::string("/sys/devices/platform/") + de->d_name +
                                         "/spi_master/" + bus + "/" + bus + ".0";
                    if (DIR *sd = ::opendir(devDir.c_str())) {
                        struct dirent *se = nullptr;
                        while ((se = ::readdir(sd)) != nullptr) {
                            if (std::strncmp(se->d_name, "sitronix", 8) == 0 ||
                                std::strstr(se->d_name, "_ts") != nullptr) {
                                std::string p = devDir + "/" + se->d_name + "/ts_suspend";
                                if (std::find(candidates.begin(), candidates.end(), p) == candidates.end()) {
                                    candidates.push_back(std::move(p));
                                }
                            }
                        }
                        ::closedir(sd);
                    }
                }
            }
            ::closedir(plat);
        }
        std::vector<std::string> writable;
        for (const auto &path : candidates) {
            struct stat st{};
            // Explicitly check mode write bits because CAP_DAC_OVERRIDE makes access(W_OK) pass on 0400 debugfs files.
            if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0222) != 0) {
                writable.push_back(path);
            }
        }
        return writable;
    }();
    return sNodes;
}

bool isAnyTouchscreenSuspended() {
    for (const auto &path : writableTouchSuspendNodes()) {
        const std::string cur = readSmallText(path);
        if (cur == "1" || cur == "true") {
            return true;
        }
    }
    return false;
}

void resumeKnownTouchscreenNodes() {
    for (const auto &path : writableTouchSuspendNodes()) {
        const std::string cur = readSmallText(path);
        if (cur != "0" && cur != "false") {
            writeSmallText(path, "0\n");
        }
    }
}

} // namespace hal_internal

using hal_internal::halNowMs;
using hal_internal::isAnyTouchscreenSuspended;
using hal_internal::isWifiIfaceUp;
using hal_internal::readSmallText;
using hal_internal::resumeKnownTouchscreenNodes;
using hal_internal::runBinaryWaitTimeout;
using hal_internal::spawnDetachedShell;
using hal_internal::writableTouchSuspendNodes;
using hal_internal::writeSmallText;

int DeviceHalHub::getBacklightRaw() const {
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hal = mProfile.hal;
    }
    int maxBl = std::max(1, hal.backlightMax);
    if (!hal.backlightPath.empty()) {
        std::string txt = readSmallText(hal.backlightPath);
        if (!txt.empty()) {
            int v = std::clamp(std::atoi(txt.c_str()), 0, maxBl);
            mCachedBrightnessRaw = v;
            return v;
        }
    }
    return std::clamp(mCachedBrightnessRaw, 0, maxBl);
}

void DeviceHalHub::persistStockBrightnessConfig(int pct) const {
    const std::string val = std::to_string(std::clamp(pct, 1, 100));
    (void)detail::writeSysConfigValue("brightness", val);

    struct stat stUser{}, stData{};
    if (::stat(detail::kSysConfigPath, &stUser) == 0 &&
        ::stat("/data/cfg", &stData) == 0 && S_ISDIR(stData.st_mode)) {
        struct stat stDataCfg{};
        bool sameFile = (::stat("/data/cfg/sys_config.conf", &stDataCfg) == 0 &&
                         stDataCfg.st_dev == stUser.st_dev &&
                         stDataCfg.st_ino == stUser.st_ino);
        if (!sameFile) {
            (void)detail::writeSysConfigValueToFile("/data/cfg/sys_config.conf", "brightness", val);
        }
    }
}

void DeviceHalHub::scheduleHalScreenBrightnessSync(int pct) {
    if (::access("/usr/bin/hal-screen", X_OK) != 0) return;
    pct = std::clamp(pct, 1, 100);
    std::lock_guard<std::mutex> lk(mHalScreenSyncMtx);
    mPendingHalScreenPct = pct;
    if (!mHalScreenSyncThreadStarted) {
        mHalScreenSyncStopping = false;
        mHalScreenSyncThreadStarted = true;
        mHalScreenSyncThread = std::thread([this]() {
            for (;;) {
                int targetPct = -1;
                {
                    std::unique_lock<std::mutex> ulk(mHalScreenSyncMtx);
                    mHalScreenSyncCv.wait(ulk, [this]() {
                        return mHalScreenSyncStopping || mPendingHalScreenPct >= 0;
                    });
                    if (mHalScreenSyncStopping) break;
                    // Coalesce rapid slider drags (~90ms) so we don't fork hal-screen per tick.
                    while (!mHalScreenSyncStopping) {
                        int cur = mPendingHalScreenPct;
                        if (mHalScreenSyncCv.wait_for(ulk, std::chrono::milliseconds(90)) == std::cv_status::timeout) {
                            break;
                        }
                        if (mPendingHalScreenPct == cur && !mHalScreenSyncStopping) break;
                    }
                    if (mHalScreenSyncStopping) break;
                    targetPct = mPendingHalScreenPct;
                    mPendingHalScreenPct = -1;
                }
                if (targetPct < 1 || mLogicalScreenOff.load(std::memory_order_acquire)) {
                    continue;
                }
                char pctBuf[16];
                std::snprintf(pctBuf, sizeof(pctBuf), "%d", targetPct);
                char *const argv[] = {
                    const_cast<char *>("hal-screen"),
                    const_cast<char *>("set"),
                    pctBuf,
                    nullptr
                };
                if (runBinaryWaitTimeout("/usr/bin/hal-screen", argv, 1500) &&
                    !mLogicalScreenOff.load(std::memory_order_acquire)) {
                    const std::string rawTxt = readSmallText(resolveBacklightBrightnessPath());
                    if (!rawTxt.empty()) {
                        int hwRaw = std::atoi(rawTxt.c_str());
                        if (hwRaw > 0) {
                            mCachedBrightnessRaw = hwRaw;
                            mSavedPreOffBrightnessRaw.store(hwRaw, std::memory_order_release);
                            mUserBrightnessRawExpected.store(hwRaw, std::memory_order_release);
                        }
                    }
                }
            }
        });
    }
    mHalScreenSyncCv.notify_one();
}

void DeviceHalHub::stopHalScreenSyncWorker() {
    {
        std::lock_guard<std::mutex> lk(mHalScreenSyncMtx);
        if (!mHalScreenSyncThreadStarted) return;
        mHalScreenSyncStopping = true;
        mHalScreenSyncCv.notify_all();
    }
    if (mHalScreenSyncThread.joinable()) {
        mHalScreenSyncThread.join();
    }
    std::lock_guard<std::mutex> lk(mHalScreenSyncMtx);
    mHalScreenSyncThreadStarted = false;
    mHalScreenSyncStopping = false;
    mPendingHalScreenPct = -1;
}

bool DeviceHalHub::setBacklightRawInternal(int raw, bool syncStockStore) {
    HardwareHalConfig hal;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hal = mProfile.hal;
    }
    int maxBl = std::max(1, hal.backlightMax);
    int clamped = std::clamp(raw, 0, maxBl);
    mCachedBrightnessRaw = clamped;
    if (clamped > 0) {
        mSavedPreOffBrightnessRaw.store(clamped, std::memory_order_release);
    }

    bool wrote = false;
    if (!hal.backlightPath.empty()) {
        if (FILE *fp = ::fopen(hal.backlightPath.c_str(), "w")) {
            std::fprintf(fp, "%d\n", clamped);
            ::fclose(fp);
            wrote = true;
        }
    }
    if (clamped > 0 && ::access("/usr/bin/hal-screen", X_OK) == 0) {
        static bool sCheckedScreen = false;
        if (!sCheckedScreen) {
            sCheckedScreen = true;
            char *const onArgv[] = {
                const_cast<char *>("hal-screen"),
                const_cast<char *>("on"),
                nullptr
            };
            (void)runBinaryWaitTimeout("/usr/bin/hal-screen", onArgv, 1500);
        }
    }
    if (syncStockStore && clamped > 0) {
        int pct = std::clamp(static_cast<int>(std::lround((static_cast<double>(clamped) * 100.0) / static_cast<double>(maxBl))), 1, 100);
        mUserBrightnessPct.store(pct, std::memory_order_release);
        mUserBrightnessRawExpected.store(clamped, std::memory_order_release);
        mUserBrightnessSetMs.store(halNowMs(), std::memory_order_release);
        persistStockBrightnessConfig(pct);
        scheduleHalScreenBrightnessSync(pct);
    }
    return wrote;
}

bool DeviceHalHub::setBacklightRaw(int raw) {
    return setBacklightRawInternal(raw, /*syncStockStore=*/true);
}

bool DeviceHalHub::setBacklightRawTransient(int raw) {
    return setBacklightRawInternal(raw, /*syncStockStore=*/false);
}

int DeviceHalHub::getBrightnessPercent() const {
    int maxBl = 255;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        maxBl = std::max(1, mProfile.hal.backlightMax);
    }
    int raw = getBacklightRaw();
    const int userPct = mUserBrightnessPct.load(std::memory_order_acquire);
    const int expectedRaw = mUserBrightnessRawExpected.load(std::memory_order_acquire);
    const int64_t setAgeMs = halNowMs() - mUserBrightnessSetMs.load(std::memory_order_acquire);
    if (userPct >= 1 && userPct <= 100 && raw > 5 &&
        ((expectedRaw > 0 && std::abs(raw - expectedRaw) <= 6) || (setAgeMs >= 0 && setAgeMs < 1500))) {
        return userPct;
    }
    return std::clamp(static_cast<int>(std::lround((static_cast<double>(raw) * 100.0) / static_cast<double>(maxBl))), 1, 100);
}

bool DeviceHalHub::setBrightnessPercent(int pct) {
    int maxBl = 255;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        maxBl = std::max(1, mProfile.hal.backlightMax);
    }
    pct = std::clamp(pct, 1, 100);
    int raw = std::clamp(static_cast<int>(std::lround((static_cast<double>(pct) * static_cast<double>(maxBl)) / 100.0)), 1, maxBl);
    mUserBrightnessPct.store(pct, std::memory_order_release);
    mUserBrightnessRawExpected.store(raw, std::memory_order_release);
    mUserBrightnessSetMs.store(halNowMs(), std::memory_order_release);
    bool ok = setBacklightRawInternal(raw, /*syncStockStore=*/false);
    persistStockBrightnessConfig(pct);
    scheduleHalScreenBrightnessSync(pct);
    return ok;
}

std::string DeviceHalHub::resolveBacklightBrightnessPath() const {
    std::lock_guard<std::mutex> lk(mMutex);
    if (!mProfile.hal.backlightPath.empty()) {
        return mProfile.hal.backlightPath;
    }
    return "/sys/class/backlight/backlight/brightness";
}

std::string DeviceHalHub::resolveBacklightPowerPath() const {
    std::string bpath = resolveBacklightBrightnessPath();
    size_t sl = bpath.rfind('/');
    if (sl != std::string::npos && sl > 0) {
        return bpath.substr(0, sl) + "/bl_power";
    }
    return "/sys/class/backlight/backlight/bl_power";
}

bool DeviceHalHub::isScreenOff() const {
    const int64_t now = halNowMs();
    const int64_t lastMs = mLastScreenTransitionMs.load(std::memory_order_acquire);
    if (lastMs > 0 && now >= lastMs && (now - lastMs) < 350) {
        return mLogicalScreenOff.load(std::memory_order_acquire);
    }
    const int64_t lastProbe = mLastScreenProbeMs.load(std::memory_order_acquire);
    if (lastProbe > 0 && now >= lastProbe && (now - lastProbe) < 400) {
        return mLogicalScreenOff.load(std::memory_order_acquire);
    }
    mLastScreenProbeMs.store(now, std::memory_order_release);

    display_power::DisplayHardwareSample sample;
    sample.westonConfState = display_power::parseWestonDrmConfState(readSmallText("/tmp/.weston_drm.conf"));
    const std::string blPowerTxt = readSmallText(resolveBacklightPowerPath());
    const std::string blBrightTxt = readSmallText(resolveBacklightBrightnessPath());
    sample.blPower = !blPowerTxt.empty() ? std::atoi(blPowerTxt.c_str()) : 0;
    sample.backlightRaw = !blBrightTxt.empty() ? std::atoi(blBrightTxt.c_str()) : -1;

    const bool prevOff = mLogicalScreenOff.load(std::memory_order_acquire);
    const bool off = display_power::evaluatePhysicalScreenOff(sample, prevOff);
    mLogicalScreenOff.store(off, std::memory_order_release);
    return off;
}

bool DeviceHalHub::isScreenDimmed() const {
    if (isScreenOff()) return false;
    int maxBl = 255;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        maxBl = std::max(1, mProfile.hal.backlightMax);
    }
    const std::string rawTxt = readSmallText(resolveBacklightBrightnessPath());
    if (rawTxt.empty()) return false;
    const int raw = std::atoi(rawTxt.c_str());
    const int cachedPct = std::clamp(
        static_cast<int>(std::lround((static_cast<double>(mCachedBrightnessRaw) * 100.0) / static_cast<double>(maxBl))),
        1, 100);
    return (raw > 0 && raw <= 5 && cachedPct > 8);
}

void DeviceHalHub::healStrandedWifiIfNeeded(const std::string &iface) const {
    if (iface.empty()) return;
    if (mLogicalScreenOff.load(std::memory_order_acquire) ||
        mUserDisabledWifi.load(std::memory_order_acquire)) {
        return;
    }
    bool exists = false;
    if (isWifiIfaceUp(iface, &exists) || !exists) {
        return;
    }
    // Leave interface alone while stock bes_dev_suspend / sleep transition is legitimately active.
    if (::access("/tmp/.bes2600_suspended", F_OK) == 0 ||
        ::access("/tmp/wifi_status", F_OK) == 0) {
        return;
    }
    if (detail::readSysConfigValue("wifi") != "1") {
        return;
    }
    const int64_t now = halNowMs();
    int64_t prev = mLastWifiAutoHealMs.load(std::memory_order_acquire);
    if (prev > 0 && (now - prev) < 30000) {
        return;
    }
    if (!mLastWifiAutoHealMs.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) {
        return;
    }
    std::string cmd = "ifconfig " + iface + " up >/dev/null 2>&1; "
                      "wpa_cli -i " + iface + " enable_network all >/dev/null 2>&1; "
                      "wpa_cli -i " + iface + " reconnect >/dev/null 2>&1";
    spawnDetachedShell(cmd.c_str());
}

int64_t DeviceHalHub::pollScreenAndTouchHealth(int64_t nowMs) {
    const bool hasHalScreen = (::access("/usr/bin/hal-screen", X_OK) == 0);
    HalWindowBridge winBridge;
    std::string blPath;
    std::string dpmsPath;
    std::string wifiIface = "wlan0";
    std::function<void()> wakeCb;
    bool initialized = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        initialized = mInitialized;
        winBridge = mWindowBridge;
        blPath = mProfile.hal.backlightPath;
        dpmsPath = mDrmDpmsPath;
        if (!mProfile.hal.wifiIface.empty()) wifiIface = mProfile.hal.wifiIface;
        wakeCb = mScreenWakeHandler;
    }
    if (!initialized || blPath.empty() || !hasHalScreen) {
        return -1;
    }

    const bool hasWritableTouchSuspend = !writableTouchSuspendNodes().empty();
    const bool selfCompActive = winBridge.isSelfManagedCompositorActive && winBridge.isSelfManagedCompositorActive();
    const bool needsPeriodicPoll = hasWritableTouchSuspend || selfCompActive;
    constexpr int64_t kHealthIntervalMs = 1500;
    const int64_t nextRet = needsPeriodicPoll ? kHealthIntervalMs : -1;

    if (mLastHealthCheckMs > 0) {
        if (!needsPeriodicPoll) {
            return -1;
        }
        if ((nowMs - mLastHealthCheckMs) < kHealthIntervalMs) {
            return kHealthIntervalMs - (nowMs - mLastHealthCheckMs);
        }
    }
    mLastHealthCheckMs = nowMs;

    const std::string blTxt = readSmallText(blPath);
    if (blTxt.empty()) return nextRet;
    const std::string blPowerTxt = readSmallText(resolveBacklightPowerPath());

    display_power::DisplayHardwareSample sample;
    sample.backlightRaw = std::atoi(blTxt.c_str());
    sample.blPower = !blPowerTxt.empty() ? std::atoi(blPowerTxt.c_str()) : 0;
    sample.westonConfState = display_power::parseWestonDrmConfState(readSmallText("/tmp/.weston_drm.conf"));
    sample.drmDpms = display_power::readDrmConnectorDpmsState(dpmsPath);
    sample.anyTouchSuspended = hasWritableTouchSuspend && isAnyTouchscreenSuspended();

    const bool wasLogicalOff = mLogicalScreenOff.load(std::memory_order_acquire);
    const bool wasPhysOff = mLastObservedPhysicalOff.load(std::memory_order_acquire);
    const int64_t lastTransMs = mLastScreenTransitionMs.load(std::memory_order_acquire);
    const int64_t sinceTransMs = (lastTransMs > 0 && nowMs >= lastTransMs) ? (nowMs - lastTransMs) : -1;

    const auto tr = display_power::evaluateExternalHealthTransition(
        wasLogicalOff, wasPhysOff, sinceTransMs, sample);

    mLogicalScreenOff.store(tr.nextLogicalOff, std::memory_order_release);
    mLastObservedPhysicalOff.store(tr.nextObservedPhysOff, std::memory_order_release);

    if (tr.transitionedToOff) {
        if (winBridge.setScreenPower) winBridge.setScreenPower(false);
        return nextRet;
    }
    if (tr.nextLogicalOff) {
        return nextRet;
    }

    if (tr.externalWoke) {
        // Panel is already awake (or waking via input-event-daemon / charger);
        // do NOT call /usr/bin/hal-screen on (which re-touches /tmp/.screen_state).
        if (winBridge.onDisplayHardwareWoke) {
            winBridge.onDisplayHardwareWoke();
        }
        if (wakeCb) {
            wakeCb();
        }
        healStrandedWifiIfNeeded(wifiIface);
    }

    const auto touchAct = display_power::evaluateTouchResumeAction(hasWritableTouchSuspend, sample);
    if (touchAct != display_power::TouchResumeAction::None && nowMs >= mTouchResumeCooldownUntilMs) {
        mTouchResumeCooldownUntilMs = nowMs + 8000;
        const bool needHalScreenOn = (touchAct == display_power::TouchResumeAction::RunHalScreenOnThenResume);
        std::thread([needHalScreenOn]() {
            if (needHalScreenOn) {
                char *const onArgv[] = {
                    const_cast<char *>("hal-screen"),
                    const_cast<char *>("on"),
                    nullptr
                };
                (void)runBinaryWaitTimeout("/usr/bin/hal-screen", onArgv, 1500);
            }
            ::usleep(60000);
            resumeKnownTouchscreenNodes();
        }).detach();
    }
    return nextRet;
}

bool DeviceHalHub::setScreenOff(bool off) {
    const int64_t now = halNowMs();
    const bool wasLogicalOff = mLogicalScreenOff.exchange(off, std::memory_order_acq_rel);
    const bool wasPhysOff = mLastObservedPhysicalOff.load(std::memory_order_acquire);
    mLastScreenTransitionMs.store(now, std::memory_order_release);
    mLastScreenProbeMs.store(now, std::memory_order_release);

    HalWindowBridge winBridge;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        winBridge = mWindowBridge;
    }

    const bool hasHalScreen = (::access("/usr/bin/hal-screen", X_OK) == 0);
    const bool hasScreenOnoff = (::access("/usr/bin/screen_onoff", X_OK) == 0);
    const bool hasWestonConf = (::access("/tmp/.weston_drm.conf", F_OK) == 0);

    if (off) {
        if (winBridge.setScreenPower) winBridge.setScreenPower(false);
        mLastObservedPhysicalOff.store(true, std::memory_order_release);
        const std::string curBlTxt = readSmallText(resolveBacklightBrightnessPath());
        const int curBlRaw = !curBlTxt.empty() ? std::atoi(curBlTxt.c_str()) : 0;
        if (curBlRaw > 0) {
            mSavedPreOffBrightnessRaw.store(curBlRaw, std::memory_order_release);
        } else if (mSavedPreOffBrightnessRaw.load(std::memory_order_acquire) <= 0) {
            mSavedPreOffBrightnessRaw.store(std::max(12, mCachedBrightnessRaw), std::memory_order_release);
        }

        if (hasHalScreen) {
            spawnDetachedShell("/usr/bin/hal-screen off");
        } else if (hasScreenOnoff) {
            spawnDetachedShell("/usr/bin/screen_onoff off");
        } else {
            if (hasWestonConf) {
                writeSmallText("/tmp/.weston_drm.conf", "compositor:state:off\n");
            }
            writeSmallText(resolveBacklightPowerPath(), "4\n");
            writeSmallText(resolveBacklightBrightnessPath(), "0\n");
        }
        return true;
    }

    mLastObservedPhysicalOff.store(false, std::memory_order_release);
    // Never write to sitronix_ts_spi.0/ts_suspend before /usr/bin/hal-screen on powers the MIPI-DSI bridge,
    // or TDDI SPI firmware download fails (`sitronix_spi_hdl_fw fail`).
    if (!hasHalScreen) {
        resumeKnownTouchscreenNodes();
        writeSmallText(resolveBacklightPowerPath(), "0\n");
    }
    if (hasWestonConf) {
        writeSmallText("/tmp/.weston_drm.conf", "compositor:state:on\n");
    }
    int restoreRaw = mSavedPreOffBrightnessRaw.load(std::memory_order_acquire);
    if (restoreRaw <= 0) restoreRaw = std::max(12, mCachedBrightnessRaw);
    const std::string blPath = resolveBacklightBrightnessPath();
    const std::string curBlTxt = blPath.empty() ? std::string() : readSmallText(blPath);
    const int curBlRaw = !curBlTxt.empty() ? std::atoi(curBlTxt.c_str()) : -1;

    // Fast path: display is already powered on; never re-invoke hal-screen on or rebound/kill self-managed Weston.
    if (!wasLogicalOff && !wasPhysOff && curBlRaw > 0) {
        if (!blPath.empty() && curBlRaw < restoreRaw && isScreenDimmed()) {
            writeSmallText(blPath, (std::to_string(restoreRaw) + "\n").c_str());
        }
        if (winBridge.setScreenPower) winBridge.setScreenPower(true);
        if (winBridge.markDirty) winBridge.markDirty();
        return true;
    }

    if (!hasHalScreen && !hasScreenOnoff) {
        if (curBlRaw <= 0 && !blPath.empty()) {
            writeSmallText(blPath, (std::to_string(restoreRaw) + "\n").c_str());
        }
    }
    if (hasHalScreen) {
        char *const onArgv[] = {
            const_cast<char *>("hal-screen"),
            const_cast<char *>("on"),
            nullptr
        };
        (void)runBinaryWaitTimeout("/usr/bin/hal-screen", onArgv, 1500);
        ::usleep(60000);
        resumeKnownTouchscreenNodes();
        if (!blPath.empty()) {
            const std::string wakeBlTxt = readSmallText(blPath);
            const int wakeBlRaw = !wakeBlTxt.empty() ? std::atoi(wakeBlTxt.c_str()) : 0;
            if (wakeBlRaw <= 0) {
                writeSmallText(blPath, (std::to_string(restoreRaw) + "\n").c_str());
            }
        }
        spawnDetachedShell(
            "if [ -e /tmp/.bes2600_suspended ] || [ -e /tmp/wifi_status ]; then /usr/bin/system_post_wakeup; fi; "
            "if [ -x /usr/bin/hal-gsensor ]; then /usr/bin/hal-gsensor wakeup 0; fi");
    } else if (hasScreenOnoff) {
        std::string cmd = "/usr/bin/screen_onoff on";
        if (!blPath.empty()) {
            cmd += "; b=$(cat '" + blPath + "' 2>/dev/null || echo 0); "
                   "[ \"${b:-0}\" -le 0 ] 2>/dev/null && echo " + std::to_string(restoreRaw) + " > '" + blPath + "'";
        }
        spawnDetachedShell(cmd.c_str());
    }

    if (winBridge.onDisplayHardwareWoke) {
        winBridge.onDisplayHardwareWoke();
    }

    std::string wakeWifiIface = "wlan0";
    std::function<void()> wakeCb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!mProfile.hal.wifiIface.empty()) wakeWifiIface = mProfile.hal.wifiIface;
        wakeCb = mScreenWakeHandler;
    }
    healStrandedWifiIfNeeded(wakeWifiIface);
    if (wakeCb) wakeCb();
    return true;
}

} // namespace openfalcon

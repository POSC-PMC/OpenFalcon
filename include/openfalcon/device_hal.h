// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/device_identity.h"
#include "openfalcon/hal_key_policy.h"
#include "openfalcon/platform_config.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <vector>

namespace openfalcon {

struct HalWindowBridge {
    std::function<PenGripHand()> getGripHand;
    std::function<void(PenGripHand)> setGripHand;
    std::function<bool()> isRotated180;
    std::function<void()> markDirty;
    std::function<void(bool)> setScreenPower;
    std::function<void()> onDisplayHardwareWoke;
    std::function<bool()> isSelfManagedCompositorActive;

    explicit operator bool() const {
        return static_cast<bool>(getGripHand) ||
               static_cast<bool>(setGripHand) ||
               static_cast<bool>(markDirty) ||
               static_cast<bool>(setScreenPower) ||
               static_cast<bool>(onDisplayHardwareWoke) ||
               static_cast<bool>(isSelfManagedCompositorActive);
    }
};

enum class AudioOutputKind : uint8_t {
    Speaker = 0,
    BluetoothA2dp = 1,
    UsbDigitalHeadset = 2,
    AnalogHeadset = 3,
};

const char *audioOutputKindToString(AudioOutputKind kind);

// Pure in-process ALSA mixer probe helper (zero `amixer` shell forks).
std::string probeFirstAvailableAlsaPlaybackControl(int card, const std::vector<std::string> &candidates);

struct AudioRouteState {
    AudioOutputKind kind = AudioOutputKind::Speaker;
    std::string alsaPcm = "default";
    std::string deviceName = "扬声器";
    std::string btMac;
    bool btConnected = false;
    bool manualSpeakerOverride = false;
};

struct HalBatteryStatus {
    int level = 100;
    bool charging = false;
};

struct HalWifiSummary {
    bool enabled = true;
    bool connected = false;
    std::string ssid;
    std::string ip;
};

struct HalWifiScanEntry {
    std::string ssid;
    std::string bssid;
    int rssi = -100;
    int freq = 0;
    std::string flags;
    std::string security; // "OPEN", "PSK", "EAP"
    bool secure = false;
};

struct HalWifiConnectParams {
    std::string ssid;
    std::string password;
    std::string security; // "" / "OPEN" / "PSK" / "EAP"
    std::string identity;
};

std::string unescapeWpaSsidString(const std::string &in);
std::vector<HalWifiScanEntry> parseWpaScanResultsText(const std::string &raw);

struct HalBluetoothSummary {
    bool supported = false;
    bool enabled = false;
    bool connected = false;
    std::string deviceName;
    std::string deviceMac;
};

class DeviceHalHub {
public:
    using RouteChangedCallback = std::function<void(const AudioRouteState &prev,
                                                    const AudioRouteState &curr,
                                                    bool hardwareDisconnect)>;
    using StockRouteSyncCallback = std::function<void(int stockType,
                                                      const std::string &btMac,
                                                      const std::string &deviceName)>;
    using GripHandChangedCallback = std::function<void(PenGripHand hand, int rotationDeg, bool rotated180)>;
    using ConnectivityToggleHook = std::function<bool(bool enable)>;
    using PowerActionCallback = std::function<void(int actionCode)>;
    using RawKeyCallback = std::function<void(const std::string &keyName, bool down, uint32_t rawCode)>;

    static DeviceHalHub &instance();

    void init(const RuntimePlatformProfile &profile, HalWindowBridge windowBridge = {}, bool enableKeyMonitor = false);
    void shutdown();
    bool isInitialized() const;

    // Event-loop integration for inotify (/tmp/headSetStatus, /dev/input) + evdev hardware keys
    void appendPollFds(std::vector<struct pollfd> &pfds) const;
    void processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx);
    int64_t checkTimers(int64_t nowMs);
    void refreshAudioRoute(bool triggerCallbacks = true);

    AudioRouteState currentAudioRoute() const;
    bool setManualSpeakerOverride(bool forceSpeaker);

    // Normalized 0..100 route-aware volume (Bluetooth A2DP mixer when BT active, else codec mixer)
    int getVolumePercent() const;
    bool setVolumePercent(int pct);

    // Normalized 1..100 display brightness
    int getBrightnessPercent() const;
    bool setBrightnessPercent(int pct);
    int getBacklightRaw() const;
    bool setBacklightRaw(int raw);
    // Transient backlight write (used by idle dim/off so saved user brightness is preserved)
    bool setBacklightRawTransient(int raw);

    // Left/Right-hand grip
    PenGripHand getGripHand() const;
    bool setGripHand(PenGripHand hand, bool writeWestonSpinConf = true);

    // Battery / Wi-Fi / Bluetooth status & toggles
    HalBatteryStatus getBatteryStatus() const;
    HalWifiSummary getWifiSummary(bool forceRefresh = false) const;
    std::vector<HalWifiScanEntry> getCachedWifiScanResults(bool allowQuickSocketRead = true) const;
    void requestWifiScanAsync(std::function<void(std::vector<HalWifiScanEntry>)> cb);
    bool connectWifi(const HalWifiConnectParams &params);
    bool disconnectWifi();
    bool setWifiEnabled(bool enable);
    HalBluetoothSummary getBluetoothSummary(bool forceRefresh = false) const;
    bool setBluetoothEnabled(bool enable);

    void setRouteChangedCallback(RouteChangedCallback cb);
    void setStockRouteSyncCallback(StockRouteSyncCallback cb);
    void setGripHandChangedCallback(GripHandChangedCallback cb);
    void setWifiToggleHook(ConnectivityToggleHook hook);
    void setBluetoothToggleHook(ConnectivityToggleHook hook);
    void setPowerMenuHandler(std::function<void()> cb);
    void triggerPowerMenu();
    void setHomeKeyHandler(std::function<void()> cb);
    void setHomeLongPressHandler(std::function<void()> cb);
    void setMediaKeyHandler(std::function<void(const char *action)> cb);
    void setPowerShortPressHandler(std::function<void()> cb);
    void setScreenWakeHandler(std::function<void()> cb);
    void setRawKeyHandler(RawKeyCallback cb);

    bool isScreenOff() const;
    bool isScreenDimmed() const;
    bool setScreenOff(bool off);
    std::string resolveAlsaCapturePcm() const;
    static std::string resolveAlsaCapturePcmForProfile(const RuntimePlatformProfile &prof);

private:
    struct KeyEvdevDev {
        int fd = -1;
        std::string path;
    };

    DeviceHalHub() = default;
    ~DeviceHalHub() = default;
    DeviceHalHub(const DeviceHalHub &) = delete;
    DeviceHalHub &operator=(const DeviceHalHub &) = delete;

    AudioRouteState probeAudioRouteLocked();
    void writeDynamicAsoundConf(const std::string &alsaPcm) const;
    bool hasPcmSpeakerInAsoundConf() const;
    std::string probeBluealsaDeviceName(const std::string &mac) const;
    void rescanInputKeyDevicesLocked();
    void closeInputKeyDevicesLocked();
    std::string resolveBacklightPowerPath() const;
    std::string resolveBacklightBrightnessPath() const;
    bool setBacklightRawInternal(int raw, bool syncStockStore);
    void persistStockBrightnessConfig(int pct) const;
    void scheduleHalScreenBrightnessSync(int pct);
    void stopHalScreenSyncWorker();
    void enqueueConnectivityWifiRefresh(const std::string &iface) const;
    void enqueueConnectivityWifiToggle(const std::string &iface, bool enable);
    void enqueueConnectivityBtToggle(bool enable);
    void ensureConnectivityWorkerLocked() const;
    void stopConnectivityWorker();
    int64_t pollScreenAndTouchHealth(int64_t nowMs);
    void healStrandedWifiIfNeeded(const std::string &iface) const;

    mutable std::mutex mMutex;
    RuntimePlatformProfile mProfile;
    HalWindowBridge mWindowBridge;
    bool mInitialized = false;
    bool mEnableKeyMonitor = false;
    int mInotifyFd = -1;
    int mInotifyWd = -1;
    int mInputInotifyWd = -1;
    std::vector<KeyEvdevDev> mKeyEvdevDevs;

    hal_key::HalKeyStateMachine mKeyState;
    mutable std::atomic<bool> mLogicalScreenOff{false};
    mutable std::atomic<int64_t> mLastScreenTransitionMs{0};
    mutable std::atomic<int64_t> mLastScreenProbeMs{0};
    mutable std::atomic<int> mSavedPreOffBrightnessRaw{0};
    std::string mDrmDpmsPath;

    AudioRouteState mRoute;
    bool mManualSpeakerOverride = false;
    bool mPendingOpenFalconSpeakerOverride = false;
    int mLastHeadSetFileCode = -1;
    std::string mLastHeadSetFileMac;
    mutable int mCachedVolumePct = 65;
    mutable int mCachedBtVolumePct = 70;
    mutable int mCachedBrightnessRaw = 80;
    mutable std::atomic<int> mUserBrightnessPct{-1};
    mutable std::atomic<int> mUserBrightnessRawExpected{-1};
    mutable std::atomic<int64_t> mUserBrightnessSetMs{0};
    std::atomic<bool> mLastObservedPhysicalOff{false};
    int64_t mLastHealthCheckMs = 0;
    int64_t mTouchResumeCooldownUntilMs = 0;
    mutable std::atomic<bool> mUserDisabledWifi{false};
    mutable std::atomic<int64_t> mLastWifiAutoHealMs{0};

    std::mutex mHalScreenSyncMtx;
    std::condition_variable mHalScreenSyncCv;
    int mPendingHalScreenPct = -1;
    bool mHalScreenSyncThreadStarted = false;
    bool mHalScreenSyncStopping = false;
    std::thread mHalScreenSyncThread;

    mutable std::mutex mConnMtx;
    mutable std::condition_variable mConnCv;
    mutable bool mConnStopping = false;
    mutable bool mConnThreadStarted = false;
    mutable bool mConnWifiRefreshPending = false;
    mutable std::string mConnWifiRefreshIface;
    mutable int mConnWifiToggleTarget = -1; // -1=none, 0=off, 1=on
    mutable std::string mConnWifiToggleIface;
    mutable int mConnBtToggleTarget = -1;   // -1=none, 0=off, 1=on
    mutable bool mConnWifiScanPending = false;
    mutable std::string mConnWifiScanIface;
    mutable std::vector<std::function<void(std::vector<HalWifiScanEntry>)>> mConnWifiScanCbs;
    mutable bool mConnWifiConnectPending = false;
    mutable std::string mConnWifiConnectIface;
    mutable HalWifiConnectParams mConnWifiConnectParams;
    mutable bool mConnWifiDisconnectPending = false;
    mutable std::string mConnWifiDisconnectIface;
    mutable std::thread mConnThread;

    mutable int64_t mLastWifiProbeMs = 0;
    mutable HalWifiSummary mCachedWifi;
    mutable std::vector<HalWifiScanEntry> mCachedWifiScan;
    mutable int64_t mLastBtProbeMs = 0;
    mutable HalBluetoothSummary mCachedBt;

    RouteChangedCallback mRouteChangedCb;
    StockRouteSyncCallback mStockRouteSyncCb;
    GripHandChangedCallback mGripHandChangedCb;
    ConnectivityToggleHook mWifiToggleHook;
    ConnectivityToggleHook mBtToggleHook;
    std::function<void()> mPowerMenuHandler;
    std::function<void()> mPowerShortPressHandler;
    std::function<void()> mScreenWakeHandler;
    std::function<void()> mHomeKeyHandler;
    std::function<void()> mHomeLongPressHandler;
    std::function<void(const char *)> mMediaKeyHandler;
    RawKeyCallback mRawKeyCb;
};

} // namespace openfalcon

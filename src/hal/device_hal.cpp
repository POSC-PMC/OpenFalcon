// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "device_hal_internal.h"
#include "jquick/jquick_abi.h"
#include "openfalcon/display_power_policy.h"
#include "openfalcon/gst_pipeline_underlay.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace openfalcon {

namespace hal_internal {

int64_t halNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string readSmallText(const std::string &path) {
    if (path.empty()) return {};
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::string out((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '\0')) {
        out.pop_back();
    }
    return out;
}

void spawnDetachedShell(const char *cmd) {
    if (!cmd || !cmd[0]) return;
    pid_t pid = ::fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t grand = ::fork();
        if (grand == 0) {
            int nullFd = ::open("/dev/null", O_RDWR);
            if (nullFd >= 0) {
                ::dup2(nullFd, STDIN_FILENO);
                ::dup2(nullFd, STDOUT_FILENO);
                ::dup2(nullFd, STDERR_FILENO);
                if (nullFd > STDERR_FILENO) ::close(nullFd);
            }
            ::execl("/bin/sh", "sh", "-c", cmd, static_cast<char *>(nullptr));
            ::_exit(127);
        }
        ::_exit(0);
    }
    int st = 0;
    while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

bool runBinaryWaitTimeout(const char *path, char *const argv[], int timeoutMs) {
    if (!path || !path[0] || ::access(path, X_OK) != 0) return false;
    pid_t pid = ::fork();
    if (pid < 0) return false;
    if (pid == 0) {
        int nullFd = ::open("/dev/null", O_RDWR);
        if (nullFd >= 0) {
            ::dup2(nullFd, STDIN_FILENO);
            ::dup2(nullFd, STDOUT_FILENO);
            ::dup2(nullFd, STDERR_FILENO);
            if (nullFd > STDERR_FILENO) ::close(nullFd);
        }
        ::execv(path, argv);
        ::_exit(127);
    }
    const int64_t deadline = halNowMs() + std::max(50, timeoutMs);
    for (;;) {
        int st = 0;
        pid_t r = ::waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            return WIFEXITED(st) && WEXITSTATUS(st) == 0;
        }
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (halNowMs() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            return false;
        }
        ::usleep(10000);
    }
}

std::string runBinaryCaptureTimeout(const char *path, char *const argv[], int timeoutMs) {
    if (!path || !path[0] || ::access(path, X_OK) != 0) return {};
    int pfd[2] = {-1, -1};
#ifdef O_CLOEXEC
    if (::pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) return {};
#else
    if (::pipe(pfd) != 0) return {};
    (void)::fcntl(pfd[0], F_SETFL, O_NONBLOCK);
#endif
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pfd[0]);
        ::close(pfd[1]);
        return {};
    }
    if (pid == 0) {
        ::close(pfd[0]);
        int nullFd = ::open("/dev/null", O_RDWR);
        if (nullFd >= 0) {
            ::dup2(nullFd, STDIN_FILENO);
            ::dup2(nullFd, STDERR_FILENO);
            if (nullFd > STDERR_FILENO) ::close(nullFd);
        }
        ::dup2(pfd[1], STDOUT_FILENO);
        if (pfd[1] > STDERR_FILENO) ::close(pfd[1]);
        ::execv(path, argv);
        ::_exit(127);
    }
    ::close(pfd[1]);

    std::string out;
    char buf[512];
    const int64_t deadline = halNowMs() + std::max(50, timeoutMs);
    bool pipeOpen = true;
    while (pipeOpen) {
        const int64_t remain = deadline - halNowMs();
        if (remain <= 0) {
            ::kill(pid, SIGKILL);
            break;
        }
        struct pollfd p{};
        p.fd = pfd[0];
        p.events = POLLIN;
        int pr = ::poll(&p, 1, static_cast<int>(std::min<int64_t>(remain, 50)));
        if (pr > 0 && (p.revents & (POLLIN | POLLHUP))) {
            for (;;) {
                ssize_t n = ::read(pfd[0], buf, sizeof(buf));
                if (n > 0) {
                    if (out.size() < 32768) {
                        out.append(buf, static_cast<size_t>(n));
                    }
                } else if (n == 0) {
                    pipeOpen = false;
                    break;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else {
                    pipeOpen = false;
                    break;
                }
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
    }
    ::close(pfd[0]);
    int st = 0;
    while (::waitpid(pid, &st, WNOHANG) == 0) {
        if (halNowMs() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            break;
        }
        ::usleep(5000);
    }
    return out;
}

bool writeSmallText(const std::string &path, const char *text) {
    if (path.empty() || !text) return false;
    int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = std::strlen(text);
    ssize_t wr = ::write(fd, text, len);
    ::close(fd);
    return wr == static_cast<ssize_t>(len);
}

bool isWifiIfaceUp(const std::string &iface, bool *outExists) {
    const std::string flagsPath = "/sys/class/net/" + iface + "/flags";
    if (::access(flagsPath.c_str(), F_OK) != 0) {
        if (outExists) *outExists = false;
        return false;
    }
    if (outExists) *outExists = true;
    const std::string txt = readSmallText(flagsPath);
    if (txt.empty()) return false;
    const unsigned long fl = std::strtoul(txt.c_str(), nullptr, 0);
    return (fl & 0x1UL) != 0;
}

bool isValidMacAddress(const std::string &s) {
    if (s.size() != 17) return false;
    for (size_t i = 0; i < 17; ++i) {
        if ((i % 3) == 2) {
            if (s[i] != ':') return false;
        } else {
            if (!std::isxdigit(static_cast<unsigned char>(s[i]))) return false;
        }
    }
    return true;
}

} // namespace hal_internal

namespace {

using hal_internal::isWifiIfaceUp;
using hal_internal::readSmallText;
using hal_internal::resumeKnownTouchscreenNodes;

void syncWestonSpinConf(PenGripHand hand, const RuntimePlatformProfile &prof, bool forceCreate) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!prof.supportsLeftHandMode) return;
    constexpr const char *kSpinConf = "/tmp/.weston_spin_drm.conf";
    constexpr const char *kSpinTmp = "/tmp/.weston_spin_drm.conf.tmp";
    if (!forceCreate && ::access(kSpinConf, F_OK) != 0) return;
    const bool rot180 = (gripHandScreenRotationDeg(hand, prof.gripRightRotates180, prof.supportsLeftHandMode) == 180);
    const char *payload = rot180 ? "output:all:rotate180\n" : "output:all:rotate0\n";
    if (FILE *fp = std::fopen(kSpinTmp, "wb")) {
        std::fputs(payload, fp);
        std::fclose(fp);
        (void)::rename(kSpinTmp, kSpinConf);
    }
#else
    (void)hand;
    (void)prof;
    (void)forceCreate;
#endif
}

} // namespace

DeviceHalHub &DeviceHalHub::instance() {
    static DeviceHalHub sInst;
    return sInst;
}

bool DeviceHalHub::isInitialized() const {
    std::lock_guard<std::mutex> lk(mMutex);
    return mInitialized;
}

void DeviceHalHub::init(const RuntimePlatformProfile &profile, HalWindowBridge windowBridge, bool enableKeyMonitor) {
    {
        std::lock_guard<std::mutex> lk(mMutex);
        mProfile = profile;
        mWindowBridge = std::move(windowBridge);
        mEnableKeyMonitor = enableKeyMonitor;
        mManualSpeakerOverride = false;
        mCachedBrightnessRaw = std::clamp(profile.hal.backlightDefault, 1, std::max(1, profile.hal.backlightMax));
        mDrmDpmsPath = display_power::resolveConnectedDrmDpmsPath(profile.display.drmDevice);

        if (mInotifyFd < 0) {
            mInotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            if (mInotifyFd >= 0) {
                mInotifyWd = ::inotify_add_watch(
                    mInotifyFd, "/tmp",
                    IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE);
                if (mEnableKeyMonitor || mRawKeyCb) {
                    mInputInotifyWd = ::inotify_add_watch(
                        mInotifyFd, "/dev/input",
                        IN_CREATE | IN_DELETE | IN_ATTRIB);
                }
            }
        }
        if (mEnableKeyMonitor || mRawKeyCb) {
            rescanInputKeyDevicesLocked();
        } else {
            closeInputKeyDevicesLocked();
        }
        mInitialized = true;
    }

    PenGripHand initGrip = PenGripHand::Right;
    bool hasWinGrip = false;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (mWindowBridge.getGripHand) {
            initGrip = mWindowBridge.getGripHand();
            hasWinGrip = true;
        }
    }
    if (profile.quirks.westonHandlesSpinRotation && hasWinGrip && hasSavedGripHandPref()) {
        syncWestonSpinConf(initGrip, profile, /*forceCreate=*/true);
    } else if (hasSavedGripHandPref() && hasWinGrip && profile.supportsLeftHandMode) {
        syncWestonSpinConf(initGrip, profile, /*forceCreate=*/false);
    }

    if (mEnableKeyMonitor || (::access("/usr/bin/hal-screen", X_OK) == 0)) {
        const std::string bootBl = readSmallText(resolveBacklightBrightnessPath());
        const int bootBlVal = !bootBl.empty() ? std::atoi(bootBl.c_str()) : 1;
        if (bootBlVal > 0 || (::access("/usr/bin/hal-screen", X_OK) != 0)) {
            resumeKnownTouchscreenNodes();
        }
        if (bootBlVal > 0) {
            const std::string iface = profile.hal.wifiIface.empty() ? std::string("wlan0") : profile.hal.wifiIface;
            healStrandedWifiIfNeeded(iface);
        }
    }
    {
        const int curRaw = getBacklightRaw();
        if (curRaw > 5) {
            const std::string cfgBr = detail::readSysConfigValue("brightness");
            if (!cfgBr.empty()) {
                int cfgPct = std::atoi(cfgBr.c_str());
                if (cfgPct >= 1 && cfgPct <= 100) {
                    mUserBrightnessPct.store(cfgPct, std::memory_order_release);
                    mUserBrightnessRawExpected.store(curRaw, std::memory_order_release);
                }
            }
        }
        mLastObservedPhysicalOff.store(curRaw <= 0, std::memory_order_release);
    }
    refreshAudioRoute(/*triggerCallbacks=*/false);
    std::fprintf(stderr, "[OpenFalcon/HAL] Initialized audio route: kind=%s pcm='%s' dev='%s' keyMon=%d\n",
                 audioOutputKindToString(mRoute.kind),
                 mRoute.alsaPcm.c_str(),
                 mRoute.deviceName.c_str(),
                 mEnableKeyMonitor ? 1 : 0);
}

void DeviceHalHub::shutdown() {
    stopHalScreenSyncWorker();
    stopConnectivityWorker();
    std::lock_guard<std::mutex> lk(mMutex);
    closeInputKeyDevicesLocked();
    if (mInotifyFd >= 0) {
        if (mInotifyWd >= 0) {
            ::inotify_rm_watch(mInotifyFd, mInotifyWd);
            mInotifyWd = -1;
        }
        if (mInputInotifyWd >= 0) {
            ::inotify_rm_watch(mInotifyFd, mInputInotifyWd);
            mInputInotifyWd = -1;
        }
        ::close(mInotifyFd);
        mInotifyFd = -1;
    }
    mWindowBridge = {};
    mInitialized = false;
}

PenGripHand DeviceHalHub::getGripHand() const {
    std::function<PenGripHand()> getter;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        getter = mWindowBridge.getGripHand;
    }
    if (getter) return getter();
    return queryGripHand();
}

bool DeviceHalHub::setGripHand(PenGripHand hand, bool writeWestonSpinConf) {
    HalWindowBridge winBridge;
    RuntimePlatformProfile profCopy;
    GripHandChangedCallback gripCb;
    bool supportsLeft = true;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        winBridge = mWindowBridge;
        profCopy = mProfile;
        gripCb = mGripHandChangedCb;
        supportsLeft = mProfile.supportsLeftHandMode;
    }
    if (!supportsLeft) hand = PenGripHand::Right;
    saveGripHand(hand);
    if (writeWestonSpinConf) {
        syncWestonSpinConf(hand, profCopy, /*forceCreate=*/profCopy.quirks.westonHandlesSpinRotation);
    }
    if (winBridge.setGripHand) {
        winBridge.setGripHand(hand);
    }
    bool rotated180 = false;
    if (winBridge.isRotated180) {
        rotated180 = winBridge.isRotated180();
        setActiveWindowRotated180(rotated180);
    } else {
        rotated180 = (gripHandScreenRotationDeg(hand, profCopy.gripRightRotates180, supportsLeft) != 0);
    }
    if (winBridge.markDirty) {
        winBridge.markDirty();
    }
    JQuick::setCustomEnvBool("IsRightHandMode", hand == PenGripHand::Right);
    if (gripCb) {
        const int rotDeg = gripHandScreenRotationDeg(hand, profCopy.gripRightRotates180, supportsLeft);
        gripCb(hand, rotDeg, rotated180);
    }
    return true;
}

void DeviceHalHub::setRouteChangedCallback(RouteChangedCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mRouteChangedCb = std::move(cb);
}

void DeviceHalHub::setStockRouteSyncCallback(StockRouteSyncCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mStockRouteSyncCb = std::move(cb);
}

void DeviceHalHub::setGripHandChangedCallback(GripHandChangedCallback cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mGripHandChangedCb = std::move(cb);
}

void DeviceHalHub::setWifiToggleHook(ConnectivityToggleHook hook) {
    std::lock_guard<std::mutex> lk(mMutex);
    mWifiToggleHook = std::move(hook);
}

void DeviceHalHub::setBluetoothToggleHook(ConnectivityToggleHook hook) {
    std::lock_guard<std::mutex> lk(mMutex);
    mBtToggleHook = std::move(hook);
}

void DeviceHalHub::setPowerMenuHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mPowerMenuHandler = std::move(cb);
}

void DeviceHalHub::triggerPowerMenu() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        cb = mPowerMenuHandler;
    }
    if (cb) cb();
}

void DeviceHalHub::setHomeKeyHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mHomeKeyHandler = std::move(cb);
}

void DeviceHalHub::setHomeLongPressHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mHomeLongPressHandler = std::move(cb);
}

void DeviceHalHub::setMediaKeyHandler(std::function<void(const char *action)> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mMediaKeyHandler = std::move(cb);
}

void DeviceHalHub::setPowerShortPressHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mPowerShortPressHandler = std::move(cb);
}

void DeviceHalHub::setScreenWakeHandler(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mMutex);
    mScreenWakeHandler = std::move(cb);
}

} // namespace openfalcon

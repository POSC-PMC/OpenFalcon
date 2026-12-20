// SPDX-License-Identifier: MIT
#include "openfalcon/device_hal.h"
#include "device_hal_internal.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <net/if.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace openfalcon {

namespace {

using hal_internal::halNowMs;
using hal_internal::isWifiIfaceUp;
using hal_internal::readSmallText;
using hal_internal::runBinaryCaptureTimeout;
using hal_internal::runBinaryWaitTimeout;

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif

struct HciDevInfoMinimal {
    uint16_t dev_id;
    char name[8];
    uint8_t bdaddr[6];
    uint32_t flags;
    uint8_t type;
    uint8_t features[8];
    uint32_t pkt_type;
    uint32_t link_policy;
    uint32_t link_mode;
    uint16_t acl_mtu;
    uint16_t acl_pkts;
    uint16_t sco_mtu;
    uint16_t sco_pkts;
    uint32_t stat[10];
};

bool probeBluetoothHciUpInProcess(const char *hciName = "hci0") {
    const int fd = ::socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    if (fd >= 0) {
        HciDevInfoMinimal di{};
        di.dev_id = 0;
        if (hciName && std::strncmp(hciName, "hci", 3) == 0) {
            di.dev_id = static_cast<uint16_t>(std::atoi(hciName + 3));
        }
        const unsigned long cmd = _IOR('H', 211, int); // HCIGETDEVINFO
        const int rc = ::ioctl(fd, cmd, &di);
        ::close(fd);
        if (rc == 0) {
            return (di.flags & 1U) != 0; // HCI_UP
        }
    }
    // Fallback: rfkill sysfs (zero fork)
    if (DIR *d = ::opendir("/sys/class/rfkill")) {
        struct dirent *de = nullptr;
        while ((de = ::readdir(d)) != nullptr) {
            if (de->d_name[0] == '.') continue;
            const std::string base = std::string("/sys/class/rfkill/") + de->d_name;
            if (readSmallText(base + "/type") == "bluetooth") {
                const std::string st = readSmallText(base + "/state");
                ::closedir(d);
                return st == "1";
            }
        }
        ::closedir(d);
    }
    return false;
}

std::string probeInterfaceIpv4InProcess(const std::string &iface) {
    if (iface.empty() || iface.size() >= IFNAMSIZ) return {};
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, iface.c_str(), IFNAMSIZ - 1);
    std::string out;
    if (::ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
        auto *sin = reinterpret_cast<struct sockaddr_in *>(&ifr.ifr_addr);
        char buf[INET_ADDRSTRLEN]{};
        if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
            out = buf;
        }
    }
    ::close(fd);
    return out;
}

std::string extractKeyValueLine(const std::string &out, const char *key) {
    std::string k = std::string(key) + "=";
    size_t searchFrom = 0;
    size_t pos = std::string::npos;
    while ((pos = out.find(k, searchFrom)) != std::string::npos) {
        if (pos == 0 || out[pos - 1] == '\n') break;
        searchFrom = pos + 1;
    }
    if (pos == std::string::npos) return {};
    size_t start = pos + k.size();
    size_t end = out.find('\n', start);
    std::string val = (end == std::string::npos) ? out.substr(start) : out.substr(start, end - start);
    while (!val.empty() && (val.back() == '\r' || val.back() == ' ')) val.pop_back();
    return val;
}

std::string queryWpaSupplicantStatusSocket(const std::string &iface) {
    static std::atomic<uint32_t> sSeq{0};
    const std::string cands[2] = {
        "/var/run/wpa_supplicant/" + iface,
        "/tmp/wpa_supplicant/" + iface,
    };
    std::string target;
    for (const auto &p : cands) {
        if (::access(p.c_str(), F_OK) == 0) {
            target = p;
            break;
        }
    }
    if (target.empty()) return {};

    int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};

    struct sockaddr_un local{};
    local.sun_family = AF_UNIX;
    std::snprintf(local.sun_path, sizeof(local.sun_path),
                  "/tmp/.of_wpa_%ld_%u", static_cast<long>(::getpid()), ++sSeq);
    ::unlink(local.sun_path);
    if (::bind(fd, reinterpret_cast<struct sockaddr *>(&local), sizeof(local)) != 0) {
        ::close(fd);
        return {};
    }

    struct sockaddr_un dest{};
    dest.sun_family = AF_UNIX;
    std::snprintf(dest.sun_path, sizeof(dest.sun_path), "%s", target.c_str());

    std::string reply;
    if (::connect(fd, reinterpret_cast<struct sockaddr *>(&dest), sizeof(dest)) == 0 &&
        ::send(fd, "STATUS", 6, MSG_NOSIGNAL) == 6) {
        struct pollfd p{};
        p.fd = fd;
        p.events = POLLIN;
        if (::poll(&p, 1, 80) > 0 && (p.revents & POLLIN)) {
            char buf[2048];
            ssize_t n = ::recv(fd, buf, sizeof(buf) - 1, 0);
            if (n > 0) {
                buf[n] = '\0';
                reply.assign(buf, static_cast<size_t>(n));
            }
        }
    }
    ::close(fd);
    ::unlink(local.sun_path);
    return reply;
}

void parseWpaStatusIntoSummary(const std::string &out, bool iffUp, const std::string &iface, HalWifiSummary &res) {
    if (out.empty()) return;
    std::string state = extractKeyValueLine(out, "wpa_state");
    res.enabled = iffUp && (state != "INTERFACE_DISABLED");
    res.ssid = extractKeyValueLine(out, "ssid");
    res.ip = extractKeyValueLine(out, "ip_address");
    if (res.ip.empty() && state == "COMPLETED") {
        res.ip = probeInterfaceIpv4InProcess(iface);
    }
    res.connected = res.enabled && (state == "COMPLETED");
}

} // namespace

HalBatteryStatus DeviceHalHub::getBatteryStatus() const {
    HalBatteryStatus st;
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        paths = mProfile.hal.batteryPaths;
    }
    for (const auto &bp : paths) {
        if (bp.empty()) continue;
        std::string capTxt = readSmallText(bp + "/capacity");
        if (!capTxt.empty()) {
            st.level = std::clamp(std::atoi(capTxt.c_str()), 0, 100);
            std::string statusTxt = readSmallText(bp + "/status");
            st.charging = (statusTxt.find("Charging") != std::string::npos ||
                           statusTxt.find("Full") != std::string::npos);
            return st;
        }
    }
    return st;
}

void DeviceHalHub::ensureConnectivityWorkerLocked() const {
    if (mConnThreadStarted) return;
    mConnStopping = false;
    mConnThreadStarted = true;
    mConnThread = std::thread([this]() {
        for (;;) {
            bool doWifiRefresh = false;
            std::string refreshIface;
            int wifiToggle = -1;
            std::string wifiToggleIface;
            int btToggle = -1;
            {
                std::unique_lock<std::mutex> ulk(mConnMtx);
                mConnCv.wait(ulk, [this]() {
                    return mConnStopping || mConnWifiRefreshPending ||
                           mConnWifiToggleTarget >= 0 || mConnBtToggleTarget >= 0;
                });
                if (mConnStopping) break;
                if (mConnWifiToggleTarget >= 0) {
                    wifiToggle = mConnWifiToggleTarget;
                    wifiToggleIface = mConnWifiToggleIface;
                    mConnWifiToggleTarget = -1;
                }
                if (mConnBtToggleTarget >= 0) {
                    btToggle = mConnBtToggleTarget;
                    mConnBtToggleTarget = -1;
                }
                if (mConnWifiRefreshPending) {
                    doWifiRefresh = true;
                    refreshIface = mConnWifiRefreshIface;
                    mConnWifiRefreshPending = false;
                }
            }

            if (wifiToggle >= 0) {
                const bool en = (wifiToggle != 0);
                char *const ifArgv[] = {
                    const_cast<char *>("ifconfig"),
                    const_cast<char *>(wifiToggleIface.c_str()),
                    const_cast<char *>(en ? "up" : "down"),
                    nullptr
                };
                if (!runBinaryWaitTimeout("/sbin/ifconfig", ifArgv, 1000)) {
                    (void)runBinaryWaitTimeout("/usr/sbin/ifconfig", ifArgv, 1000);
                }
                if (en) {
                    char *const enArgv[] = {
                        const_cast<char *>("wpa_cli"),
                        const_cast<char *>("-i"),
                        const_cast<char *>(wifiToggleIface.c_str()),
                        const_cast<char *>("enable_network"),
                        const_cast<char *>("all"),
                        nullptr
                    };
                    char *const recArgv[] = {
                        const_cast<char *>("wpa_cli"),
                        const_cast<char *>("-i"),
                        const_cast<char *>(wifiToggleIface.c_str()),
                        const_cast<char *>("reconnect"),
                        nullptr
                    };
                    (void)(runBinaryWaitTimeout("/usr/bin/wpa_cli", enArgv, 1000) ||
                           runBinaryWaitTimeout("/sbin/wpa_cli", enArgv, 1000));
                    (void)(runBinaryWaitTimeout("/usr/bin/wpa_cli", recArgv, 1000) ||
                           runBinaryWaitTimeout("/sbin/wpa_cli", recArgv, 1000));
                }
                std::lock_guard<std::mutex> lk(mMutex);
                mLastWifiProbeMs = 0;
            }

            if (btToggle >= 0) {
                const bool en = (btToggle != 0);
                char *const btArgv[] = {
                    const_cast<char *>("bluetoothctl"),
                    const_cast<char *>("power"),
                    const_cast<char *>(en ? "on" : "off"),
                    nullptr
                };
                if (!runBinaryWaitTimeout("/usr/bin/bluetoothctl", btArgv, 1500)) {
                    char *const hciArgv[] = {
                        const_cast<char *>("hciconfig"),
                        const_cast<char *>("hci0"),
                        const_cast<char *>(en ? "up" : "down"),
                        nullptr
                    };
                    (void)(runBinaryWaitTimeout("/usr/bin/hciconfig", hciArgv, 1000) ||
                           runBinaryWaitTimeout("/bin/hciconfig", hciArgv, 1000));
                }
                std::lock_guard<std::mutex> lk(mMutex);
                mLastBtProbeMs = 0;
            }

            if (doWifiRefresh && !refreshIface.empty()) {
                bool exists = false;
                const bool iffUp = isWifiIfaceUp(refreshIface, &exists);
                HalWifiSummary res;
                if (!exists) {
                    res.enabled = false;
                    res.connected = false;
                } else {
                    res.enabled = iffUp;
                    std::string out = queryWpaSupplicantStatusSocket(refreshIface);
                    if (out.empty()) {
                        char *const wpaArgv[] = {
                            const_cast<char *>("wpa_cli"),
                            const_cast<char *>("-i"),
                            const_cast<char *>(refreshIface.c_str()),
                            const_cast<char *>("status"),
                            nullptr
                        };
                        out = runBinaryCaptureTimeout("/usr/bin/wpa_cli", wpaArgv, 600);
                        if (out.empty()) {
                            out = runBinaryCaptureTimeout("/sbin/wpa_cli", wpaArgv, 600);
                        }
                    }
                    parseWpaStatusIntoSummary(out, iffUp, refreshIface, res);
                }
                std::lock_guard<std::mutex> lk(mMutex);
                mCachedWifi = res;
                mLastWifiProbeMs = halNowMs();
            }
        }
    });
}

void DeviceHalHub::enqueueConnectivityWifiRefresh(const std::string &iface) const {
    std::lock_guard<std::mutex> lk(mConnMtx);
    mConnWifiRefreshPending = true;
    mConnWifiRefreshIface = iface;
    ensureConnectivityWorkerLocked();
    mConnCv.notify_one();
}

void DeviceHalHub::enqueueConnectivityWifiToggle(const std::string &iface, bool enable) {
    std::lock_guard<std::mutex> lk(mConnMtx);
    mConnWifiToggleTarget = enable ? 1 : 0;
    mConnWifiToggleIface = iface;
    ensureConnectivityWorkerLocked();
    mConnCv.notify_one();
}

void DeviceHalHub::enqueueConnectivityBtToggle(bool enable) {
    std::lock_guard<std::mutex> lk(mConnMtx);
    mConnBtToggleTarget = enable ? 1 : 0;
    ensureConnectivityWorkerLocked();
    mConnCv.notify_one();
}

void DeviceHalHub::stopConnectivityWorker() {
    {
        std::lock_guard<std::mutex> lk(mConnMtx);
        if (!mConnThreadStarted) return;
        mConnStopping = true;
        mConnCv.notify_all();
    }
    if (mConnThread.joinable()) {
        mConnThread.join();
    }
    std::lock_guard<std::mutex> lk(mConnMtx);
    mConnThreadStarted = false;
    mConnStopping = false;
    mConnWifiRefreshPending = false;
    mConnWifiToggleTarget = -1;
    mConnBtToggleTarget = -1;
}

HalWifiSummary DeviceHalHub::getWifiSummary(bool forceRefresh) const {
    int64_t now = halNowMs();
    std::string iface;
    HalWifiSummary cached;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!forceRefresh && mLastWifiProbeMs > 0 && (now - mLastWifiProbeMs) < 1500) {
            return mCachedWifi;
        }
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
        cached = mCachedWifi;
    }

    bool ifaceExists = false;
    const bool iffUp = isWifiIfaceUp(iface, &ifaceExists);
    if (!ifaceExists) {
        HalWifiSummary res;
        res.enabled = false;
        res.connected = false;
        std::lock_guard<std::mutex> lk(mMutex);
        mCachedWifi = res;
        mLastWifiProbeMs = now;
        return res;
    }
    if (!iffUp) {
        healStrandedWifiIfNeeded(iface);
    }

    // Zero-fork path: direct UNIX control socket to wpa_supplicant.
    std::string sockOut = queryWpaSupplicantStatusSocket(iface);
    if (!sockOut.empty()) {
        HalWifiSummary res;
        res.enabled = iffUp;
        parseWpaStatusIntoSummary(sockOut, iffUp, iface, res);
        std::lock_guard<std::mutex> lk(mMutex);
        mCachedWifi = res;
        mLastWifiProbeMs = now;
        return res;
    }

    // Non-blocking fallback: return latest cached state immediately and refresh via background worker.
    enqueueConnectivityWifiRefresh(iface);
    cached.enabled = iffUp;
    return cached;
}

bool DeviceHalHub::setWifiEnabled(bool enable) {
    mUserDisabledWifi.store(!enable, std::memory_order_release);
    (void)detail::writeSysConfigValue("wifi", enable ? "1" : "0");

    ConnectivityToggleHook hook;
    std::string iface;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hook = mWifiToggleHook;
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
        mCachedWifi.enabled = enable;
        if (!enable) mCachedWifi.connected = false;
        mLastWifiProbeMs = 0;
    }
    if (hook && hook(enable)) {
        return true;
    }
    enqueueConnectivityWifiToggle(iface, enable);
    return true;
}

HalBluetoothSummary DeviceHalHub::getBluetoothSummary(bool forceRefresh) const {
    int64_t now = halNowMs();
    AudioRouteState route;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        if (!forceRefresh && mLastBtProbeMs > 0 && (now - mLastBtProbeMs) < 1500) {
            return mCachedBt;
        }
        route = mRoute;
    }

    HalBluetoothSummary res;
    res.supported = (::access("/sys/class/bluetooth/hci0", F_OK) == 0);
    if (res.supported) {
        if (route.btConnected) {
            res.enabled = true;
            res.connected = true;
            res.deviceName = route.deviceName;
            res.deviceMac = route.btMac;
        } else {
            // Zero-fork in-process HCI ioctl (with rfkill sysfs fallback).
            res.enabled = probeBluetoothHciUpInProcess("hci0");
        }
    }

    std::lock_guard<std::mutex> lk(mMutex);
    mCachedBt = res;
    mLastBtProbeMs = now;
    return res;
}

bool DeviceHalHub::setBluetoothEnabled(bool enable) {
    ConnectivityToggleHook hook;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        hook = mBtToggleHook;
        mCachedBt.enabled = enable;
        if (!enable) mCachedBt.connected = false;
        mLastBtProbeMs = 0;
    }
    if (hook && hook(enable)) {
        return true;
    }
    enqueueConnectivityBtToggle(enable);
    return true;
}

} // namespace openfalcon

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
#include <sstream>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>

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

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string toHexAscii(const std::string &in) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        out.push_back(kHex[(c >> 4) & 0xF]);
        out.push_back(kHex[c & 0xF]);
    }
    return out;
}

std::string wpaDoubleQuoted(const std::string &val) {
    std::string out = "\"";
    out.reserve(val.size() + 4);
    for (char c : val) {
        if (c == '\\' || c == '"') out.push_back('\\');
        if (c == '\r' || c == '\n' || c == '\0') continue;
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::string sendWpaSupplicantCommandSocket(const std::string &iface,
                                           const std::string &cmd,
                                           int timeoutMs = 400,
                                           size_t maxReplyBytes = 32768) {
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
        ::send(fd, cmd.data(), cmd.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(cmd.size())) {
        struct pollfd p{};
        p.fd = fd;
        p.events = POLLIN;
        if (::poll(&p, 1, timeoutMs) > 0 && (p.revents & POLLIN)) {
            std::string buf(maxReplyBytes > 0 ? maxReplyBytes : 4096, '\0');
            ssize_t n = ::recv(fd, buf.data(), buf.size() - 1, 0);
            if (n > 0) {
                buf.resize(static_cast<size_t>(n));
                reply = std::move(buf);
            }
        }
    }
    ::close(fd);
    ::unlink(local.sun_path);
    return reply;
}

std::string runWpaCommand(const std::string &iface,
                          const std::string &cmd,
                          const std::vector<std::string> &cliArgs,
                          int timeoutMs = 400) {
    std::string out = sendWpaSupplicantCommandSocket(iface, cmd, timeoutMs);
    if (!out.empty()) return out;
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>("wpa_cli"));
    argv.push_back(const_cast<char *>("-i"));
    argv.push_back(const_cast<char *>(iface.c_str()));
    for (const auto &a : cliArgs) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);
    out = runBinaryCaptureTimeout("/usr/bin/wpa_cli", argv.data(), timeoutMs);
    if (out.empty()) {
        out = runBinaryCaptureTimeout("/sbin/wpa_cli", argv.data(), timeoutMs);
    }
    return out;
}

void parseWpaStatusIntoSummary(const std::string &out, bool iffUp, const std::string &iface, HalWifiSummary &res) {
    if (out.empty()) return;
    std::string state = extractKeyValueLine(out, "wpa_state");
    res.enabled = iffUp && (state != "INTERFACE_DISABLED");
    res.ssid = unescapeWpaSsidString(extractKeyValueLine(out, "ssid"));
    res.ip = extractKeyValueLine(out, "ip_address");
    if (res.ip.empty() && state == "COMPLETED") {
        res.ip = probeInterfaceIpv4InProcess(iface);
    }
    res.connected = res.enabled && (state == "COMPLETED");
}

void renewDhcpNoShell(const std::string &iface) {
    if (::access("/bin/networkctl", X_OK) == 0 || ::access("/usr/bin/networkctl", X_OK) == 0) {
        char *const args[] = {
            const_cast<char *>("networkctl"),
            const_cast<char *>("reconfigure"),
            const_cast<char *>(iface.c_str()),
            nullptr
        };
        if (runBinaryWaitTimeout("/bin/networkctl", args, 1500) ||
            runBinaryWaitTimeout("/usr/bin/networkctl", args, 1500)) {
            return;
        }
    }
    if (::access("/sbin/dhcpcd", X_OK) == 0) {
        char *const args[] = {
            const_cast<char *>("dhcpcd"),
            const_cast<char *>("-n"),
            const_cast<char *>(iface.c_str()),
            nullptr
        };
        if (runBinaryWaitTimeout("/sbin/dhcpcd", args, 1500)) return;
    }
    if (::access("/sbin/udhcpc", X_OK) == 0 || ::access("/usr/sbin/udhcpc", X_OK) == 0) {
        char *const args[] = {
            const_cast<char *>("udhcpc"),
            const_cast<char *>("-n"),
            const_cast<char *>("-q"),
            const_cast<char *>("-i"),
            const_cast<char *>(iface.c_str()),
            nullptr
        };
        if (!runBinaryWaitTimeout("/sbin/udhcpc", args, 3000)) {
            (void)runBinaryWaitTimeout("/usr/sbin/udhcpc", args, 3000);
        }
    }
}

void bringWifiIfaceUpOrDown(const std::string &iface, bool up) {
    char *const ifArgv[] = {
        const_cast<char *>("ifconfig"),
        const_cast<char *>(iface.c_str()),
        const_cast<char *>(up ? "up" : "down"),
        nullptr
    };
    if (!runBinaryWaitTimeout("/sbin/ifconfig", ifArgv, 1000)) {
        (void)runBinaryWaitTimeout("/usr/sbin/ifconfig", ifArgv, 1000);
    }
}

int findOrCreateWpaNetworkIdNoShell(const std::string &iface, const std::string &targetSsid) {
    std::string raw = runWpaCommand(iface, "LIST_NETWORKS", {"list_networks"}, 600);
    std::istringstream iss(raw);
    std::string ln;
    bool first = true;
    while (std::getline(iss, ln)) {
        if (first) { first = false; continue; }
        size_t t1 = ln.find('\t');
        if (t1 == std::string::npos) continue;
        size_t t2 = ln.find('\t', t1 + 1);
        std::string idStr = ln.substr(0, t1);
        std::string ssid = unescapeWpaSsidString(
            t2 == std::string::npos ? ln.substr(t1 + 1) : ln.substr(t1 + 1, t2 - t1 - 1));
        if (ssid == targetSsid && !idStr.empty()) {
            return std::atoi(idStr.c_str());
        }
    }
    std::string netId = runWpaCommand(iface, "ADD_NETWORK", {"add_network"}, 600);
    if (netId.empty() || netId.find("FAIL") != std::string::npos) return -1;
    return std::atoi(netId.c_str());
}

} // namespace

std::string unescapeWpaSsidString(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '\\' && i + 1 < in.size()) {
            char n = in[i + 1];
            if (n == 'x' && i + 3 < in.size()) {
                int hi = hexNibble(in[i + 2]);
                int lo = hexNibble(in[i + 3]);
                if (hi >= 0 && lo >= 0) {
                    char byte = static_cast<char>((hi << 4) | lo);
                    if (byte != '\0') out.push_back(byte);
                    i += 3;
                    continue;
                }
            } else if (n == '\\' || n == '"' || n == '\'') {
                out.push_back(n);
                ++i;
                continue;
            } else if (n == 't') {
                out.push_back('\t');
                ++i;
                continue;
            } else if (n == 'n') {
                out.push_back('\n');
                ++i;
                continue;
            }
        }
        if (in[i] != '\r' && in[i] != '\n' && in[i] != '\0') {
            out.push_back(in[i]);
        }
    }
    return out;
}

std::vector<HalWifiScanEntry> parseWpaScanResultsText(const std::string &raw) {
    std::istringstream iss(raw);
    std::string ln;
    bool first = true;
    std::unordered_map<std::string, size_t> bySsid;
    std::vector<HalWifiScanEntry> list;

    while (std::getline(iss, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        if (first) {
            first = false;
            if (ln.find("bssid") != std::string::npos && ln.find("ssid") != std::string::npos) {
                continue;
            }
        }
        // bssid \t freq \t signal \t flags \t ssid
        std::vector<std::string> cols;
        size_t pos = 0;
        for (int c = 0; c < 4; ++c) {
            size_t tab = ln.find('\t', pos);
            if (tab == std::string::npos) break;
            cols.push_back(ln.substr(pos, tab - pos));
            pos = tab + 1;
        }
        if (cols.size() != 4 || pos > ln.size()) continue;
        std::string ssid = unescapeWpaSsidString(ln.substr(pos));
        bool nonSpace = false;
        for (unsigned char ch : ssid) {
            if (ch > 0x20) { nonSpace = true; break; }
        }
        if (!nonSpace) continue;

        HalWifiScanEntry e;
        e.bssid = cols[0];
        e.freq = std::atoi(cols[1].c_str());
        e.rssi = std::atoi(cols[2].c_str());
        e.flags = cols[3];
        e.ssid = std::move(ssid);
        if (e.flags.find("EAP") != std::string::npos) {
            e.security = "EAP";
            e.secure = true;
        } else if (e.flags.find("WPA") != std::string::npos ||
                   e.flags.find("SAE") != std::string::npos ||
                   e.flags.find("WEP") != std::string::npos) {
            e.security = "PSK";
            e.secure = true;
        } else {
            e.security = "OPEN";
            e.secure = false;
        }

        auto it = bySsid.find(e.ssid);
        if (it == bySsid.end()) {
            bySsid[e.ssid] = list.size();
            list.push_back(std::move(e));
        } else if (e.rssi > list[it->second].rssi) {
            list[it->second] = std::move(e);
        }
    }

    std::sort(list.begin(), list.end(), [](const HalWifiScanEntry &a, const HalWifiScanEntry &b) {
        return a.rssi > b.rssi;
    });
    return list;
}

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
            bool doWifiScan = false;
            std::string scanIface;
            std::vector<std::function<void(std::vector<HalWifiScanEntry>)>> scanCbs;
            bool doWifiConnect = false;
            std::string connectIface;
            HalWifiConnectParams connectParams;
            bool doWifiDisconnect = false;
            std::string disconnectIface;
            {
                std::unique_lock<std::mutex> ulk(mConnMtx);
                mConnCv.wait(ulk, [this]() {
                    return mConnStopping || mConnWifiRefreshPending ||
                           mConnWifiToggleTarget >= 0 || mConnBtToggleTarget >= 0 ||
                           mConnWifiScanPending || mConnWifiConnectPending ||
                           mConnWifiDisconnectPending;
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
                if (mConnWifiDisconnectPending) {
                    doWifiDisconnect = true;
                    disconnectIface = mConnWifiDisconnectIface;
                    mConnWifiDisconnectPending = false;
                }
                if (mConnWifiConnectPending) {
                    doWifiConnect = true;
                    connectIface = mConnWifiConnectIface;
                    connectParams = std::move(mConnWifiConnectParams);
                    mConnWifiConnectPending = false;
                }
                if (mConnWifiScanPending) {
                    doWifiScan = true;
                    scanIface = mConnWifiScanIface;
                    scanCbs.swap(mConnWifiScanCbs);
                    mConnWifiScanPending = false;
                }
                if (mConnWifiRefreshPending) {
                    doWifiRefresh = true;
                    refreshIface = mConnWifiRefreshIface;
                    mConnWifiRefreshPending = false;
                }
            }

            if (wifiToggle >= 0) {
                const bool en = (wifiToggle != 0);
                if (!en) {
                    (void)runWpaCommand(wifiToggleIface, "DISCONNECT", {"disconnect"}, 400);
                }
                bringWifiIfaceUpOrDown(wifiToggleIface, en);
                if (en) {
                    (void)runWpaCommand(wifiToggleIface, "ENABLE_NETWORK all", {"enable_network", "all"}, 800);
                    (void)runWpaCommand(wifiToggleIface, "RECONNECT", {"reconnect"}, 800);
                }
                std::lock_guard<std::mutex> lk(mMutex);
                mLastWifiProbeMs = 0;
            }

            if (doWifiDisconnect && !disconnectIface.empty()) {
                (void)runWpaCommand(disconnectIface, "DISCONNECT", {"disconnect"}, 600);
                std::lock_guard<std::mutex> lk(mMutex);
                mCachedWifi.connected = false;
                mLastWifiProbeMs = 0;
            }

            if (doWifiConnect && !connectIface.empty() && !connectParams.ssid.empty()) {
                bringWifiIfaceUpOrDown(connectIface, true);
                const int nid = findOrCreateWpaNetworkIdNoShell(connectIface, connectParams.ssid);
                if (nid >= 0) {
                    const std::string nidStr = std::to_string(nid);
                    const std::string hexSsid = toHexAscii(connectParams.ssid);
                    (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " ssid " + hexSsid,
                                        {"set_network", nidStr, "ssid", hexSsid}, 600);
                    (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " scan_ssid 1",
                                        {"set_network", nidStr, "scan_ssid", "1"}, 600);
                    if (connectParams.security == "EAP") {
                        std::string identity = connectParams.identity;
                        std::string pass = connectParams.password;
                        if (identity.empty()) {
                            size_t col = pass.find(':');
                            if (col != std::string::npos) {
                                identity = pass.substr(0, col);
                                pass = pass.substr(col + 1);
                            }
                        }
                        (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " key_mgmt WPA-EAP",
                                            {"set_network", nidStr, "key_mgmt", "WPA-EAP"}, 600);
                        (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " eap PEAP",
                                            {"set_network", nidStr, "eap", "PEAP"}, 600);
                        (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " phase2 \"auth=MSCHAPV2\"",
                                            {"set_network", nidStr, "phase2", "\"auth=MSCHAPV2\""}, 600);
                        if (!identity.empty()) {
                            std::string qid = wpaDoubleQuoted(identity);
                            (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " identity " + qid,
                                                {"set_network", nidStr, "identity", qid}, 600);
                        }
                        if (!pass.empty()) {
                            std::string qpw = wpaDoubleQuoted(pass);
                            (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " password " + qpw,
                                                {"set_network", nidStr, "password", qpw}, 600);
                        }
                    } else if (connectParams.security == "OPEN" || connectParams.password.empty()) {
                        (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " key_mgmt NONE",
                                            {"set_network", nidStr, "key_mgmt", "NONE"}, 600);
                    } else {
                        std::string qpsk = wpaDoubleQuoted(connectParams.password);
                        (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " key_mgmt WPA-PSK",
                                            {"set_network", nidStr, "key_mgmt", "WPA-PSK"}, 600);
                        (void)runWpaCommand(connectIface, "SET_NETWORK " + nidStr + " psk " + qpsk,
                                            {"set_network", nidStr, "psk", qpsk}, 600);
                    }
                    (void)runWpaCommand(connectIface, "ENABLE_NETWORK " + nidStr,
                                        {"enable_network", nidStr}, 600);
                    (void)runWpaCommand(connectIface, "SELECT_NETWORK " + nidStr,
                                        {"select_network", nidStr}, 600);
                    (void)runWpaCommand(connectIface, "SAVE_CONFIG", {"save_config"}, 600);
                    renewDhcpNoShell(connectIface);
                }
                std::lock_guard<std::mutex> lk(mMutex);
                mLastWifiProbeMs = 0;
            }

            if (doWifiScan && !scanIface.empty()) {
                bringWifiIfaceUpOrDown(scanIface, true);
                (void)runWpaCommand(scanIface, "SCAN", {"scan"}, 600);
                std::vector<HalWifiScanEntry> entries;
                for (int attempt = 0; attempt < 12; ++attempt) {
                    {
                        std::lock_guard<std::mutex> clk(mConnMtx);
                        if (mConnStopping) break;
                    }
                    ::usleep(200000);
                    std::string raw = runWpaCommand(scanIface, "SCAN_RESULTS", {"scan_results"}, 600);
                    if (!raw.empty()) {
                        entries = parseWpaScanResultsText(raw);
                        if (!entries.empty() && attempt >= 7) break;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mMutex);
                    mCachedWifiScan = entries;
                }
                for (auto &cb : scanCbs) {
                    if (cb) cb(entries);
                }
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
                    std::string out = runWpaCommand(refreshIface, "STATUS", {"status"}, 600);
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
    mConnWifiScanPending = false;
    mConnWifiScanCbs.clear();
    mConnWifiConnectPending = false;
    mConnWifiDisconnectPending = false;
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
    std::string sockOut = sendWpaSupplicantCommandSocket(iface, "STATUS", 80, 4096);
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

std::vector<HalWifiScanEntry> DeviceHalHub::getCachedWifiScanResults(bool allowQuickSocketRead) const {
    std::string iface;
    std::vector<HalWifiScanEntry> cached;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
        cached = mCachedWifiScan;
    }
    if (allowQuickSocketRead) {
        std::string raw = sendWpaSupplicantCommandSocket(iface, "SCAN_RESULTS", 120, 32768);
        if (!raw.empty()) {
            auto parsed = parseWpaScanResultsText(raw);
            if (!parsed.empty()) {
                std::lock_guard<std::mutex> lk(mMutex);
                mCachedWifiScan = parsed;
                return parsed;
            }
        }
    }
    return cached;
}

void DeviceHalHub::requestWifiScanAsync(std::function<void(std::vector<HalWifiScanEntry>)> cb) {
    std::string iface;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
    }
    std::lock_guard<std::mutex> clk(mConnMtx);
    mConnWifiScanPending = true;
    mConnWifiScanIface = iface;
    if (cb) {
        mConnWifiScanCbs.push_back(std::move(cb));
    }
    ensureConnectivityWorkerLocked();
    mConnCv.notify_one();
}

bool DeviceHalHub::connectWifi(const HalWifiConnectParams &params) {
    if (params.ssid.empty()) return false;
    std::string iface;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
    }
    std::lock_guard<std::mutex> clk(mConnMtx);
    mConnWifiConnectPending = true;
    mConnWifiConnectIface = iface;
    mConnWifiConnectParams = params;
    ensureConnectivityWorkerLocked();
    mConnCv.notify_one();
    return true;
}

bool DeviceHalHub::disconnectWifi() {
    std::string iface;
    {
        std::lock_guard<std::mutex> lk(mMutex);
        iface = mProfile.hal.wifiIface.empty() ? std::string("wlan0") : mProfile.hal.wifiIface;
    }
    std::lock_guard<std::mutex> clk(mConnMtx);
    mConnWifiDisconnectPending = true;
    mConnWifiDisconnectIface = iface;
    ensureConnectivityWorkerLocked();
    mConnCv.notify_one();
    return true;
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
    (void)detail::writeSysConfigValue("bluetooth", enable ? "1" : "0");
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

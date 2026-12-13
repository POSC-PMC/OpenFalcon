// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace openfalcon {

namespace detail {

struct RkVendorReq {
    uint32_t tag;
    uint16_t id;
    uint16_t len;
    uint8_t data[256];
};

constexpr uint32_t kRkVendorReqTag = 0x56524551U;
constexpr uint16_t kVendorSnId = 1;
constexpr uint16_t kVendorWifiMacId = 2;
constexpr uint16_t kVendorBtMacId = 4;
constexpr uint16_t kVendorSkuId = 14; // VENDOR_CUSTOM_ID_0E
constexpr const char *kSysConfigPath = "/userdata/cfg/sys_config.conf";

inline std::string &fallbackSysConfigPathStorage() {
    static std::string sPath = "/tmp/openfalcon_sys_config.conf";
    return sPath;
}

inline void setFallbackSysConfigPath(const std::string &path) {
    if (!path.empty()) {
        fallbackSysConfigPathStorage() = path;
    }
}

inline const char *fallbackSysConfigPath() {
    return fallbackSysConfigPathStorage().c_str();
}

} // namespace detail

enum class PenGripHand : uint8_t {
    Left = 0,  // Left-hand grip: native Weston rotate-270 view (0 deg), left-hand OCR stitch axis
    Right = 1  // Right-hand grip: 180-deg rotated view & touch, reversed 180-deg OCR stitch axis
};

enum class OcrStitchDirection : int8_t {
    LeftHand = 1,
    RightHand = -1
};

namespace detail {

inline std::string trimAscii(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n' || s[b] == '\0')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n' || s[e - 1] == '\0')) {
        --e;
    }
    return s.substr(b, e - b);
}

inline std::string readFirstLine(const char *path) {
    std::ifstream ifs(path);
    if (!ifs) return {};
    std::string line;
    std::getline(ifs, line);
    return trimAscii(line);
}

inline bool readVendorStorageRaw(uint16_t id, std::vector<uint8_t> &out) {
    int fd = open("/dev/vendor_storage", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    RkVendorReq req{};
    req.tag = kRkVendorReqTag;
    req.id = id;
    req.len = sizeof(req.data) - 1;
    unsigned long cmd = _IOW('v', 0x01, uint32_t);
    int rc = ioctl(fd, cmd, &req);
    close(fd);
    if (rc != 0 || req.len == 0 || req.len > sizeof(req.data)) return false;
    out.assign(req.data, req.data + req.len);
    return true;
}

inline std::string readVendorStorageString(uint16_t id) {
    std::vector<uint8_t> raw;
    if (!readVendorStorageRaw(id, raw)) return {};
    std::string out;
    out.reserve(raw.size());
    for (uint8_t c : raw) {
        if (c == 0) break;
        if (c >= 0x20 && c < 0x7f) out.push_back(static_cast<char>(c));
    }
    return trimAscii(out);
}

inline std::string readSysConfigValueFromFile(const char *cfgPath, const char *targetKey) {
    std::ifstream ifs(cfgPath);
    if (!ifs) return {};
    std::string ln;
    while (std::getline(ifs, ln)) {
        size_t eq = ln.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trimAscii(ln.substr(0, eq));
        if (k == targetKey) {
            return trimAscii(ln.substr(eq + 1));
        }
    }
    return {};
}

inline std::string readSysConfigValue(const char *targetKey) {
    std::string v = readSysConfigValueFromFile(kSysConfigPath, targetKey);
    if (!v.empty()) return v;
    return readSysConfigValueFromFile(fallbackSysConfigPath(), targetKey);
}

inline bool writeSysConfigValueToFile(const char *cfgPath, const char *key, const std::string &val) {
    if (!cfgPath || !key || !key[0] || val.empty()) return false;
    std::vector<std::pair<std::string, std::string>> entries;
    {
        std::ifstream ifs(cfgPath);
        if (ifs) {
            std::string ln;
            while (std::getline(ifs, ln)) {
                size_t eq = ln.find('=');
                if (eq == std::string::npos) continue;
                std::string k = trimAscii(ln.substr(0, eq));
                std::string v = trimAscii(ln.substr(eq + 1));
                if (k.empty() || k[0] == '-') continue;
                bool updated = false;
                for (auto &kv : entries) {
                    if (kv.first == k) {
                        kv.second = v;
                        updated = true;
                        break;
                    }
                }
                if (!updated) entries.emplace_back(k, v);
            }
        }
    }
    bool found = false;
    for (auto &kv : entries) {
        if (kv.first == key) {
            kv.second = val;
            found = true;
            break;
        }
    }
    if (!found) entries.emplace_back(key, val);

    std::string tmpPath = std::string(cfgPath) + ".tmp." + std::to_string(getpid());
    FILE *fp = fopen(tmpPath.c_str(), "wb");
    if (!fp) return false;
    for (const auto &kv : entries) {
        fprintf(fp, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    chmod(tmpPath.c_str(), 0644);
    if (rename(tmpPath.c_str(), cfgPath) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

inline bool writeSysConfigValue(const char *key, const std::string &val) {
    mkdir("/userdata", 0755);
    mkdir("/userdata/cfg", 0755);
    if (writeSysConfigValueToFile(kSysConfigPath, key, val)) {
        return true;
    }
    return writeSysConfigValueToFile(fallbackSysConfigPath(), key, val);
}

} // namespace detail

inline PenGripHand parseGripHand(const std::string &raw, PenGripHand fallback = PenGripHand::Right) {
    std::string s = detail::trimAscii(raw);
    for (char &c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (s == "left" || s == "l" || s == "left_hand" || s == "lefthand" || s == "0") {
        return PenGripHand::Left;
    }
    if (s == "right" || s == "r" || s == "right_hand" || s == "righthand" || s == "1") {
        return PenGripHand::Right;
    }
    return fallback;
}

inline const char *gripHandToString(PenGripHand hand) {
    return (hand == PenGripHand::Left) ? "left" : "right";
}

inline int gripHandScreenRotationDeg(PenGripHand hand, bool rightHandRotates180 = true, bool supportsLeftHandMode = true) {
    if (!supportsLeftHandMode) return 0;
    // On rotate-270 strip panels (e.g. X3S/P5), Left-Hand perspective is 0 deg and Right-Hand rotates 180 deg.
    // Boards mounted in rotate-90 orientation can set gripRightRotates180=false in device_profile.json.
    const bool rot180 = rightHandRotates180 ? (hand == PenGripHand::Right) : (hand == PenGripHand::Left);
    return rot180 ? 180 : 0;
}

inline OcrStitchDirection gripHandToOcrStitchDirection(PenGripHand hand) {
    return (hand == PenGripHand::Left) ? OcrStitchDirection::LeftHand : OcrStitchDirection::RightHand;
}

inline const char *ocrStitchDirectionToString(PenGripHand hand) {
    return (hand == PenGripHand::Left) ? "left_hand" : "right_hand";
}

inline bool isOcrSensorRotated180(PenGripHand hand, bool rightHandRotates180 = true, bool supportsLeftHandMode = true) {
    if (!supportsLeftHandMode) return false;
    return rightHandRotates180 ? (hand == PenGripHand::Right) : (hand == PenGripHand::Left);
}

inline PenGripHand queryGripHand() {
    if (const char *envGrip = getenv("OPENFALCON_GRIP_HAND")) {
        if (envGrip[0]) return parseGripHand(envGrip, PenGripHand::Right);
    }
    std::string cfg = detail::readSysConfigValue("grip_hand");
    if (cfg.empty()) cfg = detail::readSysConfigValue("hand_mode");
    if (!cfg.empty()) return parseGripHand(cfg, PenGripHand::Right);
    return PenGripHand::Right;
}

inline bool saveGripHand(PenGripHand hand) {
    return detail::writeSysConfigValue("grip_hand", gripHandToString(hand));
}

inline bool hasSavedGripHandPref() {
    return !detail::readSysConfigValue("grip_hand").empty() ||
           !detail::readSysConfigValue("hand_mode").empty();
}

inline std::string queryDeviceSerial(const std::string &fallbackSn = "OPENPENOS-X3S") {
    std::string vs = detail::readVendorStorageString(detail::kVendorSnId);
    if (!vs.empty()) return vs;

    std::string cmdline = detail::readFirstLine("/proc/cmdline");
    for (const char *tag : {"androidboot.serialno=", "serialno="}) {
        size_t pos = cmdline.find(tag);
        if (pos != std::string::npos) {
            pos += strlen(tag);
            size_t end = cmdline.find(' ', pos);
            std::string sn = detail::trimAscii(
                cmdline.substr(pos, end == std::string::npos ? std::string::npos : end - pos));
            if (!sn.empty()) return sn;
        }
    }

    std::string dtSn = detail::readFirstLine("/sys/firmware/devicetree/base/serial-number");
    if (!dtSn.empty()) return dtSn;

    std::string cfgSn = detail::readSysConfigValue("dev_sn");
    if (!cfgSn.empty()) return cfgSn;

    return fallbackSn;
}

inline std::string queryDeviceSku(const std::string &fallbackSku = "OVERHEAD_X3S_SKU_CHN_STD") {
    std::string vs = detail::readVendorStorageString(detail::kVendorSkuId);
    if (!vs.empty()) return vs;

    std::string cfgSku = detail::readSysConfigValue("sku");
    if (!cfgSku.empty()) return cfgSku;

    return fallbackSku;
}

inline std::string queryDeviceWifiMac(const std::string &wifiIface = "wlan0") {
    std::vector<uint8_t> raw;
    if (detail::readVendorStorageRaw(detail::kVendorWifiMacId, raw) && raw.size() >= 6) {
        bool nonZero = false;
        for (int i = 0; i < 6; ++i) {
            if (raw[i] != 0) { nonZero = true; break; }
        }
        if (nonZero) {
            char buf[24];
            snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                     raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]);
            return buf;
        }
    }
    std::string iface = wifiIface.empty() ? "wlan0" : wifiIface;
    std::string sysMacPath = "/sys/class/net/" + iface + "/address";
    std::string sysMac = detail::readFirstLine(sysMacPath.c_str());
    if (!sysMac.empty()) return sysMac;
    return "00:00:00:00:00:00";
}

inline void ensureSysConfigFile(const std::string &fallbackSn = "OPENPENOS-X3S",
                                const std::string &fallbackSku = "OVERHEAD_X3S_SKU_CHN_STD",
                                int defaultBrightness = 65) {
    mkdir("/userdata", 0755);
    mkdir("/userdata/cfg", 0755);
    mkdir("/userdata/pstore", 0755);

    std::vector<std::pair<std::string, std::string>> entries;
    bool fileExisted = false;
    {
        std::ifstream ifs(detail::kSysConfigPath);
        if (ifs) {
            fileExisted = true;
            std::string ln;
            while (std::getline(ifs, ln)) {
                size_t eq = ln.find('=');
                if (eq == std::string::npos) continue;
                std::string k = detail::trimAscii(ln.substr(0, eq));
                std::string v = detail::trimAscii(ln.substr(eq + 1));
                if (k.empty() || k[0] == '-') continue;
                bool updated = false;
                for (auto &kv : entries) {
                    if (kv.first == k) {
                        kv.second = v;
                        updated = true;
                        break;
                    }
                }
                if (!updated) entries.emplace_back(k, v);
            }
        }
    }

    bool dirty = !fileExisted;
    auto upsert = [&](const std::string &k, const std::string &v, bool forceIfMismatch) {
        if (v.empty()) return;
        for (auto &kv : entries) {
            if (kv.first == k) {
                if (kv.second.empty() || (forceIfMismatch && kv.second != v)) {
                    kv.second = v;
                    dirty = true;
                }
                return;
            }
        }
        entries.emplace_back(k, v);
        dirty = true;
    };

    const std::string sn = queryDeviceSerial(fallbackSn);
    const std::string sku = queryDeviceSku(fallbackSku);

    // Hardware identity keys come from vendor_storage/cmdline and must always be populated
    upsert("dev_sn", sn, !fallbackSn.empty() && sn != fallbackSn);
    upsert("sku", sku, false);
    upsert("brightness", std::to_string(defaultBrightness), false);
    upsert("spk-volume", "60", false);
    upsert("bt-volume", "50", false);
    upsert("hp-volume", "50", false);
    upsert("dig_hp_volume", "50", false);
    upsert("audio_output_dev", "spk", false);
    upsert("wifi", "1", false);
    upsert("bt", "0", false);
    upsert("ble", "client", false);
    upsert("grip_hand", "right", false);

    if (!dirty) return;

    std::string tmpPath = std::string(detail::kSysConfigPath) + ".tmp";
    FILE *fp = fopen(tmpPath.c_str(), "wb");
    if (!fp) return;
    for (const auto &kv : entries) {
        fprintf(fp, "%s=%s\n", kv.first.c_str(), kv.second.c_str());
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    chmod(tmpPath.c_str(), 0644);
    rename(tmpPath.c_str(), detail::kSysConfigPath);
}

} // namespace openfalcon

// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <string>

namespace openfalcon {

enum class PenGripHand : uint8_t {
    Left = 0,  // Left-hand grip: native Weston rotate-270 view (0 deg), left-hand OCR stitch axis
    Right = 1  // Right-hand grip: 180-deg rotated view & touch, reversed 180-deg OCR stitch axis
};

enum class OcrStitchDirection : int8_t {
    LeftHand = 1,
    RightHand = -1
};

namespace detail {

constexpr const char *kSysConfigPath = "/userdata/cfg/sys_config.conf";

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

void setFallbackSysConfigPath(const std::string &path);
const char *fallbackSysConfigPath();
constexpr uint16_t kVendorSkuId = 14; // VENDOR_CUSTOM_ID_0E
std::string readVendorStorageString(uint16_t id);
std::string readSysConfigValueFromFile(const char *cfgPath, const char *targetKey);
std::string readSysConfigValue(const char *targetKey);
bool writeSysConfigValueToFile(const char *cfgPath, const char *key, const std::string &val);
bool writeSysConfigValue(const char *key, const std::string &val);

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

PenGripHand queryGripHand();
bool saveGripHand(PenGripHand hand);
bool hasSavedGripHandPref();

std::string queryDeviceSerial(const std::string &fallbackSn = "OPENPENOS-X3S");
std::string queryDeviceSku(const std::string &fallbackSku = "OVERHEAD_X3S_SKU_CHN_STD");
std::string queryDeviceWifiMac(const std::string &wifiIface = "wlan0");
void ensureSysConfigFile(const std::string &fallbackSn = "OPENPENOS-X3S",
                         const std::string &fallbackSku = "OVERHEAD_X3S_SKU_CHN_STD",
                         int defaultBrightness = 65);

} // namespace openfalcon

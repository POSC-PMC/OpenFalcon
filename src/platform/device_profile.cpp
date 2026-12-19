// SPDX-License-Identifier: MIT
#include "openfalcon/platform_config.h"
#include "openfalcon/platform_backend.h"
#include "openfalcon/runtime_env.h"
#include "jquick/jquick_abi.h"
#include "jquick/jquick_json.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/intent_broker.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace openfalcon {

namespace {

constexpr const char *kDefaultDeviceProfilePath = "/etc/openfalcon/device_profile.json";
constexpr const char *kStockCfgPath = "/etc/miniapp/resources/cfg.json";

std::mutex g_profileMutex;
RuntimePlatformProfile g_activeProfile;

std::string readWholeFile(const std::string &path) {
    if (path.empty()) return {};
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool fileExists(const std::string &path) {
    if (path.empty()) return false;
    struct stat st{};
    return stat(path.c_str(), &st) == 0;
}

bool dirExists(const std::string &path) {
    if (path.empty()) return false;
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

size_t detectSystemMemTotalKb() {
    std::ifstream ifs("/proc/meminfo");
    if (!ifs) return 0;
    std::string key;
    size_t val = 0;
    std::string unit;
    while (ifs >> key >> val) {
        if (key == "MemTotal:") {
            return val;
        }
        std::getline(ifs, unit);
    }
    return 0;
}

struct StockModelPreset {
    const char *skuToken;
    int matchWidth;
    const char *boardId;
    const char *platformId;
    const char *deviceModel;
    const char *shortModel;
    bool supportsLeftHandMode;
    bool gripRightRotates180;
};

constexpr StockModelPreset kKnownYoudaoModels[] = {
    {"Y11",        640,  "youdao-r3",    "y11_platform",        "Youdao Dictionary Pen R3",     "Youdao R3",     false, false},
    {"Y09P",       1020, "youdao-y09p",  "y09p_platform",       "Youdao Dictionary Pen Y09P",   "Youdao Y09P",   true,  false},
    {"P5",         960,  "youdao-p5",    "almond_platform",     "Youdao Dictionary Pen P5",     "Youdao P5",     true,  false},
    {"ALMOND",     960,  "youdao-p5",    "almond_platform",     "Youdao Dictionary Pen P5",     "Youdao P5",     true,  false},
    {"Y02-1",      0,    "youdao-x7pro", "y02_1_platform",      "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"YDPY02",     936,  "youdao-x7pro", "popcorn_platform",    "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"Y02",        936,  "youdao-x7pro", "popcorn_platform",    "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"POPCORN",    936,  "youdao-x7pro", "popcorn_platform",    "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"X7PRO",      0,    "youdao-x7pro", "popcorn_platform",    "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"X7 PRO",     0,    "youdao-x7pro", "popcorn_platform",    "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"X7P",        0,    "youdao-x7pro", "popcorn_platform",    "Youdao Dictionary Pen X7 Pro", "Youdao X7 Pro", true,  false},
    {"Y01",        960,  "youdao-x7",    "orange_platform",     "Youdao Dictionary Pen X7",     "Youdao X7",     true,  false},
    {"ORANGE",     960,  "youdao-x7",    "orange_platform",     "Youdao Dictionary Pen X7",     "Youdao X7",     true,  false},
    {"X7",         960,  "youdao-x7",    "orange_platform",     "Youdao Dictionary Pen X7",     "Youdao X7",     true,  false},
    {"X61",        0,    "youdao-x6pro", "melon_platform",      "Youdao Dictionary Pen X6 Pro", "Youdao X6 Pro", true,  false},
    {"X62",        0,    "youdao-x6pro", "melon_platform",      "Youdao Dictionary Pen X6 Pro", "Youdao X6 Pro", true,  false},
    {"X6",         0,    "youdao-x6pro", "melon_platform",      "Youdao Dictionary Pen X6 Pro", "Youdao X6 Pro", true,  false},
    {"S6",         0,    "youdao-s6",    "plum_platform",       "Youdao Dictionary Pen S6",     "Youdao S6",     true,  false},
    {"X5",         0,    "youdao-x5",    "coco_platform",       "Youdao Dictionary Pen X5",     "Youdao X5",     true,  false},
    {"P61",        960,  "youdao-p6",    "olive_platform",      "Youdao Dictionary Pen P6",     "Youdao P6",     true,  false},
    {"OLIVE",      960,  "youdao-p6",    "olive_platform",      "Youdao Dictionary Pen P6",     "Youdao P6",     true,  false},
    {"P6",         960,  "youdao-p6",    "olive_platform",      "Youdao Dictionary Pen P6",     "Youdao P6",     true,  false},
    {"X3S",        800,  "youdao-x3s",   "x3s_platform",        "Youdao Dictionary Pen X3S",    "Youdao X3S",    true,  false},
    {"CHERRY3566", 800,  "youdao-x3s",   "cherry3566_platform", "Youdao Dictionary Pen X3S",    "Youdao X3S",    true,  false},
    {"D3",         800,  "youdao-x3",    "cherry3326_platform", "Youdao Dictionary Pen X3",     "Youdao X3",     true,  false},
    {"CHERRY3326", 800,  "youdao-x3",    "cherry3326_platform", "Youdao Dictionary Pen X3",     "Youdao X3",     true,  false},
    {"X3",         800,  "youdao-x3",    "cherry3326_platform", "Youdao Dictionary Pen X3",     "Youdao X3",     true,  false},
};

struct StockCfgFacts {
    bool hasScreen = false;
    int screenWidth = 0;
    int screenHeight = 0;
    int xOffset = 0;
    int yOffset = 0;
    bool hasRotation = false;
    int panelRotation = 0;
    bool hasTpDir = false;
    int tpDirection = 0;
    bool hasTpXOff = false;
    int tpXOffset = 0;
    bool hasTpYOff = false;
    int tpYOffset = 0;
    bool hasExistingTouchDev = false;
    std::string touchDevice;
};

void applyStockCfgJson(const JQuick::Json &cfg, RuntimePlatformProfile &prof, StockCfgFacts *facts = nullptr) {
    if (!cfg.is_object()) return;
    if (cfg["platform"].is_string() && !cfg["platform"].string_value().empty()) {
        prof.platformId = cfg["platform"].string_value();
    }
    const JQuick::Json &scr = cfg["screen"];
    if (scr.is_object()) {
        int w = scr["width"].int_value();
        int h = scr["height"].int_value();
        int dir = scr["direction"].is_number() ? scr["direction"].int_value() : 0;
        if ((dir == 90 || dir == 270) && w > 0 && w < h) {
            std::swap(w, h);
        }
        if (w >= 200 && h >= 100) {
            prof.screenWidth = w;
            prof.screenHeight = h;
            prof.xOffset = scr["xoffset"].int_value();
            prof.yOffset = scr["yoffset"].int_value();
            prof.surfaceWidth = scr["surfaceWidth"].is_number() ? scr["surfaceWidth"].int_value() : 0;
            prof.surfaceHeight = scr["surfaceHeight"].is_number() ? scr["surfaceHeight"].int_value() : 0;
            if (facts) {
                facts->hasScreen = true;
                facts->screenWidth = prof.screenWidth;
                facts->screenHeight = prof.screenHeight;
                facts->xOffset = prof.xOffset;
                facts->yOffset = prof.yOffset;
            }
        }
        if (scr["bpp"].is_number() && scr["bpp"].int_value() > 0) {
            prof.display.drmBpp = scr["bpp"].int_value();
        }
        if (scr["direction"].is_number()) {
            prof.display.panelRotation = scr["direction"].int_value();
            if (facts) {
                facts->hasRotation = true;
                facts->panelRotation = prof.display.panelRotation;
            }
        }
        if (scr["tp_direction"].is_number()) {
            prof.display.tpDirection = scr["tp_direction"].int_value();
            if (facts) {
                facts->hasTpDir = true;
                facts->tpDirection = prof.display.tpDirection;
            }
        }
        if (scr["tp_xoffset"].is_number()) {
            prof.display.tpXOffset = scr["tp_xoffset"].int_value();
            if (facts) {
                facts->hasTpXOff = true;
                facts->tpXOffset = prof.display.tpXOffset;
            }
        }
        if (scr["tp_yoffset"].is_number()) {
            prof.display.tpYOffset = scr["tp_yoffset"].int_value();
            if (facts) {
                facts->hasTpYOff = true;
                facts->tpYOffset = prof.display.tpYOffset;
            }
        }
    } else {
        int w = cfg["width"].int_value();
        int h = cfg["height"].int_value();
        if (w >= 200 && h >= 100) {
            prof.screenWidth = w;
            prof.screenHeight = h;
            prof.surfaceWidth = 0;
            prof.surfaceHeight = 0;
            if (facts) {
                facts->hasScreen = true;
                facts->screenWidth = w;
                facts->screenHeight = h;
                facts->xOffset = prof.xOffset;
                facts->yOffset = prof.yOffset;
            }
        }
    }
    const JQuick::Json &dev = cfg["device"];
    if (dev.is_object()) {
        if (dev["tp"].is_string() && !dev["tp"].string_value().empty()) {
            prof.display.touchDevice = dev["tp"].string_value();
            if (facts && ::access(prof.display.touchDevice.c_str(), F_OK) == 0) {
                facts->hasExistingTouchDev = true;
                facts->touchDevice = prof.display.touchDevice;
            }
        }
    }
    const JQuick::Json &imgLdr = cfg["imageloader"];
    if (imgLdr.is_object() && imgLdr["image_cache_size"].is_number()) {
        int sz = imgLdr["image_cache_size"].int_value();
        if (sz >= 512 * 1024) {
            prof.memory.imageCacheMaxBytes = static_cast<size_t>(sz);
        }
    }
}

void inferModelFromSkuAndScreenWithDt(const std::string &sku,
                                      const std::string &dtModel,
                                      RuntimePlatformProfile &prof) {
    auto applyPreset = [&](const StockModelPreset &m) {
        prof.boardId = m.boardId;
        prof.platformId = m.platformId;
        prof.deviceModel = m.deviceModel;
        prof.shortModel = m.shortModel;
        prof.supportsLeftHandMode = m.supportsLeftHandMode;
        prof.gripRightRotates180 = m.gripRightRotates180;
        prof.theme = deriveThemeFromPlatformId(prof.platformId);
    };
    auto findPresetByToken = [&](const char *tok) -> const StockModelPreset * {
        if (!tok || !tok[0]) return nullptr;
        for (const auto &m : kKnownYoudaoModels) {
            if (std::strcmp(m.skuToken, tok) == 0) return &m;
        }
        return nullptr;
    };

    std::string dtLower = dtModel;
    for (char &c : dtLower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    // Step A: Specific board names in DeviceTree take priority so cross-SoC SKU collisions (e.g. OVERHEAD_Y01 on Y09P vs X7) never misroute.
    const char *specificDtToken = nullptr;
    if (dtLower.find("y09p") != std::string::npos) {
        specificDtToken = "Y09P";
    } else if (dtLower.find("almond") != std::string::npos) {
        specificDtToken = "ALMOND";
    } else if (dtLower.find("melon") != std::string::npos) {
#if defined(__aarch64__)
        specificDtToken = "X62";
#else
        specificDtToken = (dtLower.find("rk3562") != std::string::npos) ? "X62" : "X61";
#endif
    } else if (dtLower.find("plum") != std::string::npos) {
        specificDtToken = "S6";
    } else if (dtLower.find("orange") != std::string::npos) {
        specificDtToken = "ORANGE";
    } else if (dtLower.find("olive") != std::string::npos) {
        specificDtToken = "OLIVE";
    } else if (dtLower.find("y02-1") != std::string::npos) {
        specificDtToken = "Y02-1";
    } else if (dtLower.find("y02") != std::string::npos) {
        specificDtToken = "Y02";
    } else if (dtLower.find("rk3326") != std::string::npos && dtLower.find("cherry") != std::string::npos) {
        specificDtToken = "CHERRY3326";
    } else if (dtLower.find("cherry3566") != std::string::npos ||
               (dtLower.find("rk3566") != std::string::npos && dtLower.find("cherry") != std::string::npos)) {
        specificDtToken = "CHERRY3566";
    } else if (dtLower.find("cv182") != std::string::npos ||
               dtLower.find("youdao cherry") != std::string::npos) {
        specificDtToken = "X5";
    }
    if (const StockModelPreset *m = findPresetByToken(specificDtToken)) {
        applyPreset(*m);
        return;
    }

    // Step B: SKU match (respecting panel width when both matchWidth and screenWidth are known).
    if (prof.platformId == "melon_pro_platform" && sku.find("X62") != std::string::npos) {
        prof.boardId = "youdao-x6pro";
        prof.deviceModel = "Youdao Dictionary Pen X6 Pro";
        prof.shortModel = "Youdao X6 Pro";
        prof.supportsLeftHandMode = true;
        prof.gripRightRotates180 = false;
        prof.theme = deriveThemeFromPlatformId(prof.platformId);
        return;
    }
    for (const auto &m : kKnownYoudaoModels) {
        if (!sku.empty() && m.skuToken[0] && sku.find(m.skuToken) != std::string::npos) {
            if (m.matchWidth > 0 && prof.screenWidth > 0 && prof.screenWidth != m.matchWidth) {
                continue;
            }
            applyPreset(m);
            return;
        }
    }

    // Step C: Generic SoC DT fallback when neither specific DT nor SKU matched.
    if (dtLower.find("rk3566") != std::string::npos) {
        const char *socToken = (prof.screenWidth == 960) ? "P5" : "X3S";
        if (const StockModelPreset *m = findPresetByToken(socToken)) {
            applyPreset(*m);
            return;
        }
    }

    // Step D: Panel width fallback.
    for (const auto &m : kKnownYoudaoModels) {
        if (m.matchWidth > 0 && prof.screenWidth == m.matchWidth) {
            applyPreset(m);
            return;
        }
    }
}

void inferModelFromSkuAndScreen(const std::string &sku, RuntimePlatformProfile &prof) {
    inferModelFromSkuAndScreenWithDt(sku, readWholeFile("/proc/device-tree/model"), prof);
}

void readJsonStringArray(const JQuick::Json &arr, std::vector<std::string> &out) {
    if (!arr.is_array()) return;
    out.clear();
    for (const auto &it : arr.array_items()) {
        if (it.is_string() && !it.string_value().empty()) {
            out.push_back(it.string_value());
        }
    }
}

void readJsonIntArray(const JQuick::Json &arr, std::vector<int> &out) {
    if (!arr.is_array()) return;
    out.clear();
    for (const auto &it : arr.array_items()) {
        if (it.is_number()) {
            out.push_back(it.int_value());
        }
    }
}

bool isSameBoardSiblingPlatform(const std::string &boardId,
                                const std::string &detectedPlat,
                                const std::string &jsonPlat) {
    if (boardId.empty() || detectedPlat.empty() || jsonPlat.empty() || detectedPlat == jsonPlat) {
        return false;
    }
    if (boardId == "youdao-x7pro") {
        return (detectedPlat == "y02_1_platform" && jsonPlat == "popcorn_platform") ||
               (detectedPlat == "popcorn_platform" && jsonPlat == "y02_1_platform");
    }
    if (boardId == "youdao-x3s") {
        return (detectedPlat == "cherry3566_platform" && jsonPlat == "x3s_platform") ||
               (detectedPlat == "x3s_platform" && jsonPlat == "cherry3566_platform");
    }
    if (boardId == "youdao-x6pro") {
        return (detectedPlat == "melon_pro_platform" && jsonPlat == "melon_platform") ||
               (detectedPlat == "melon_platform" && jsonPlat == "melon_pro_platform");
    }
    return false;
}

void promoteFrontUnique(std::vector<std::string> &vec, const std::string &val) {
    if (val.empty()) return;
    vec.erase(std::remove(vec.begin(), vec.end(), val), vec.end());
    vec.insert(vec.begin(), val);
}

bool applyDeviceProfileJsonText(const std::string &txt,
                                RuntimePlatformProfile &prof,
                                const StockCfgFacts *cfgFacts = nullptr) {
    if (txt.empty()) return false;
    std::string err;
    JQuick::Json j = JQuick::Json::parse(txt, err, JQuick::COMMENTS);
    if (!err.empty() || !j.is_object()) {
        fprintf(stderr, "[OpenFalcon] Invalid device_profile JSON: %s\n", err.c_str());
        return false;
    }

    auto strField = [&](const char *k, std::string &dst) {
        if (j[k].is_string()) dst = j[k].string_value();
    };
    auto intField = [&](const char *k, int &dst) {
        if (j[k].is_number()) dst = j[k].int_value();
    };
    auto boolField = [&](const char *k, bool &dst) {
        if (j[k].is_bool()) dst = j[k].bool_value();
    };

    const std::string prevBoardId = prof.boardId;
    const std::string prevPlatformId = prof.platformId;

    strField("boardId", prof.boardId);
    strField("platformId", prof.platformId);
    strField("platform", prof.platformId);
    bool explicitTheme = j["theme"].is_string() && !j["theme"].string_value().empty();
    if (explicitTheme) prof.theme = j["theme"].string_value();
    strField("deviceModel", prof.deviceModel);
    strField("shortModel", prof.shortModel);
    strField("osName", prof.osName);
    strField("osVersion", prof.osVersion);
    strField("fallbackSn", prof.fallbackSn);
    strField("fallbackSku", prof.fallbackSku);
    strField("defaultFontFamily", prof.defaultFontFamily);
    std::string prevDefaultHome = prof.defaultHomeAppId;
    std::string prevTopPanel = prof.topPanelAppId;
    strField("defaultHomeAppId", prof.defaultHomeAppId);
    strField("topPanelAppId", prof.topPanelAppId);
    strField("stockHomeAppId", prof.stockHomeAppId);
    strField("stockTopPanelAppId", prof.stockTopPanelAppId);
    // Preserve stock IDs if an older custom device_profile.json overwrote defaultHomeAppId/topPanelAppId directly
    if (prof.stockHomeAppId.empty() && prof.defaultHomeAppId != "openpen-home" &&
        !prof.defaultHomeAppId.empty() && prevDefaultHome == "openpen-home") {
        prof.stockHomeAppId = prof.defaultHomeAppId;
    } else if (prof.stockHomeAppId.empty() && !prevDefaultHome.empty() && prevDefaultHome != "openpen-home") {
        prof.stockHomeAppId = prevDefaultHome;
    }
    if (prof.stockTopPanelAppId.empty() && prof.topPanelAppId != "openfalcon-sysui" &&
        !prof.topPanelAppId.empty() && prevTopPanel == "openfalcon-sysui") {
        prof.stockTopPanelAppId = prof.topPanelAppId;
    } else if (prof.stockTopPanelAppId.empty() && !prevTopPanel.empty() && prevTopPanel != "openfalcon-sysui") {
        prof.stockTopPanelAppId = prevTopPanel;
    }

    readJsonStringArray(j["protectedResidentAppIds"], prof.protectedResidentAppIds);
    readJsonStringArray(j["bootServices"], prof.bootServices);
    readJsonStringArray(j["desktopFallbackPlatforms"], prof.desktopFallbackPlatforms);
    readJsonStringArray(j["iconFallbackKeys"], prof.iconFallbackKeys);

    if (!prevBoardId.empty() && prevBoardId == prof.boardId &&
        isSameBoardSiblingPlatform(prof.boardId, prevPlatformId, prof.platformId)) {
        prof.platformId = prevPlatformId;
        prof.theme = deriveThemeFromPlatformId(prof.platformId);
        explicitTheme = true;
        if (prof.platformId == "y02_1_platform" && prof.fallbackSku == "OVERHEAD_Y02_SKU_CHN_PLUS") {
            prof.fallbackSku = "OVERHEAD_Y02-1_SKU_CHN_PLUS";
        }
        promoteFrontUnique(prof.desktopFallbackPlatforms, prof.platformId);
        promoteFrontUnique(prof.iconFallbackKeys, prof.theme);
        promoteFrontUnique(prof.iconFallbackKeys, prof.platformId);
    }

    const JQuick::Json &scr = j["screen"];
    const bool geometryExplicit = scr.is_object() && scr["geometryExplicit"].is_bool() && scr["geometryExplicit"].bool_value();
    if (scr.is_object()) {
        if (!cfgFacts || !cfgFacts->hasScreen || geometryExplicit) {
            if (scr["width"].is_number()) prof.screenWidth = scr["width"].int_value();
            if (scr["height"].is_number()) prof.screenHeight = scr["height"].int_value();
            if (scr["xOffset"].is_number()) prof.xOffset = scr["xOffset"].int_value();
            if (scr["xoffset"].is_number()) prof.xOffset = scr["xoffset"].int_value();
            if (scr["yOffset"].is_number()) prof.yOffset = scr["yOffset"].int_value();
            if (scr["yoffset"].is_number()) prof.yOffset = scr["yoffset"].int_value();
        } else {
            prof.screenWidth = cfgFacts->screenWidth;
            prof.screenHeight = cfgFacts->screenHeight;
            prof.xOffset = cfgFacts->xOffset;
            prof.yOffset = cfgFacts->yOffset;
        }
        if (scr["surfaceWidth"].is_number()) prof.surfaceWidth = scr["surfaceWidth"].int_value();
        if (scr["surfaceHeight"].is_number()) prof.surfaceHeight = scr["surfaceHeight"].int_value();
        if (scr["stripMode"].is_bool()) prof.stripMode = scr["stripMode"].bool_value();
        if (scr["supportsLeftHandMode"].is_bool()) prof.supportsLeftHandMode = scr["supportsLeftHandMode"].bool_value();
        if (scr["gripRightRotates180"].is_bool()) prof.gripRightRotates180 = scr["gripRightRotates180"].bool_value();
    }
    if (!cfgFacts || !cfgFacts->hasScreen || geometryExplicit) {
        intField("screenWidth", prof.screenWidth);
        intField("screenHeight", prof.screenHeight);
        intField("xOffset", prof.xOffset);
        intField("yOffset", prof.yOffset);
    }
    intField("surfaceWidth", prof.surfaceWidth);
    intField("surfaceHeight", prof.surfaceHeight);
    boolField("stripMode", prof.stripMode);
    boolField("supportsLeftHandMode", prof.supportsLeftHandMode);
    boolField("gripRightRotates180", prof.gripRightRotates180);

    const JQuick::Json &qk = j["quirks"];
    if (qk.is_object()) {
        auto qBool = [&](const char *k, bool &dst) {
            if (qk[k].is_bool()) dst = qk[k].bool_value();
        };
        qBool("readOnlyStockFs", prof.quirks.readOnlyStockFs);
        qBool("useStockJsapiExport", prof.quirks.useStockJsapiExport);
        qBool("useStockPackageBridge", prof.quirks.useStockPackageBridge);
        qBool("resolveHomeAliasFromRegistry", prof.quirks.resolveHomeAliasFromRegistry);
        qBool("suppressSliderEcho", prof.quirks.suppressSliderEcho);
        qBool("interceptStockTextEdit", prof.quirks.interceptStockTextEdit);
        qBool("filterSyntheticKeepAwakeTap", prof.quirks.filterSyntheticKeepAwakeTap);
        qBool("enableStockEdgeGestures", prof.quirks.enableStockEdgeGestures);
        qBool("westonHandlesSpinRotation", prof.quirks.westonHandlesSpinRotation);
        qBool("useStockFalconSidecar", prof.quirks.useStockFalconSidecar);
    }

    const JQuick::Json &hal = j["hal"];
    if (hal.is_object()) {
        if (hal["backlightPath"].is_string()) prof.hal.backlightPath = hal["backlightPath"].string_value();
        if (hal["backlightMax"].is_number()) prof.hal.backlightMax = hal["backlightMax"].int_value();
        if (hal["backlightDefault"].is_number()) prof.hal.backlightDefault = hal["backlightDefault"].int_value();
        if (hal["backlightDim"].is_number()) prof.hal.backlightDim = hal["backlightDim"].int_value();
        readJsonStringArray(hal["batteryPaths"], prof.hal.batteryPaths);
        if (hal["wifiIface"].is_string()) prof.hal.wifiIface = hal["wifiIface"].string_value();
        if (hal["alsaCard"].is_number()) prof.hal.alsaCard = hal["alsaCard"].int_value();
        if (hal["alsaVolumeControl"].is_string()) prof.hal.alsaVolumeControl = hal["alsaVolumeControl"].string_value();
        if (hal["alsaFallbackControl"].is_string()) prof.hal.alsaFallbackControl = hal["alsaFallbackControl"].string_value();
        if (hal["alsaCapturePcm"].is_string()) prof.hal.alsaCapturePcm = hal["alsaCapturePcm"].string_value();
        if (hal["volumeCurve"].is_string()) {
            std::string vc = hal["volumeCurve"].string_value();
            prof.hal.volumeCurve = (vc == "linear" || vc == "linear_percent")
                                       ? VolumeCurveKind::LinearPercent
                                       : VolumeCurveKind::Rk817Db;
        }
        if (hal["volumeRawMin"].is_number()) prof.hal.volumeRawMin = hal["volumeRawMin"].int_value();
        if (hal["volumeRawMax"].is_number()) prof.hal.volumeRawMax = hal["volumeRawMax"].int_value();
        if (hal["powerKeyCode"].is_number()) prof.hal.powerKeyCode = hal["powerKeyCode"].int_value();
        readJsonIntArray(hal["homeKeyCodes"], prof.hal.homeKeyCodes);
        readJsonIntArray(hal["penTipKeyCodes"], prof.hal.penTipKeyCodes);
        readJsonIntArray(hal["funcKeyCodes"], prof.hal.funcKeyCodes);
    }

    const JQuick::Json &disp = j["display"];
    if (disp.is_object()) {
        if (disp["drmDevice"].is_string()) prof.display.drmDevice = disp["drmDevice"].string_value();
        if (disp["fbDevice"].is_string()) prof.display.fbDevice = disp["fbDevice"].string_value();
        if (disp["drmConnectorId"].is_number()) prof.display.drmConnectorId = disp["drmConnectorId"].int_value();
        if (disp["bpp"].is_number()) prof.display.drmBpp = disp["bpp"].int_value();
        if (disp["drmBpp"].is_number()) prof.display.drmBpp = disp["drmBpp"].int_value();
        const bool rotExplicit = disp["rotationExplicit"].is_bool() && disp["rotationExplicit"].bool_value();
        if (!cfgFacts || !cfgFacts->hasRotation || rotExplicit) {
            if (disp["rotation"].is_number()) prof.display.panelRotation = disp["rotation"].int_value();
            if (disp["panelRotation"].is_number()) prof.display.panelRotation = disp["panelRotation"].int_value();
        } else {
            prof.display.panelRotation = cfgFacts->panelRotation;
        }
        if (disp["useTslib"].is_bool()) prof.display.useTslib = disp["useTslib"].bool_value();
        const bool touchExplicit = disp["touchDeviceExplicit"].is_bool() && disp["touchDeviceExplicit"].bool_value();
        if (!cfgFacts || !cfgFacts->hasExistingTouchDev || touchExplicit) {
            if (disp["touchDevice"].is_string()) prof.display.touchDevice = disp["touchDevice"].string_value();
        } else {
            prof.display.touchDevice = cfgFacts->touchDevice;
        }
        const bool tpDirExplicit = disp["tpDirectionExplicit"].is_bool() && disp["tpDirectionExplicit"].bool_value();
        if (!cfgFacts || !cfgFacts->hasTpDir || tpDirExplicit) {
            if (disp["tpDirection"].is_number()) prof.display.tpDirection = disp["tpDirection"].int_value();
        } else {
            prof.display.tpDirection = cfgFacts->tpDirection;
        }
        const bool tpXExplicit = disp["tpXOffsetExplicit"].is_bool() && disp["tpXOffsetExplicit"].bool_value();
        if (!cfgFacts || !cfgFacts->hasTpXOff || tpXExplicit) {
            if (disp["tpXOffset"].is_number()) prof.display.tpXOffset = disp["tpXOffset"].int_value();
        } else {
            prof.display.tpXOffset = cfgFacts->tpXOffset;
        }
        const bool tpYExplicit = disp["tpYOffsetExplicit"].is_bool() && disp["tpYOffsetExplicit"].bool_value();
        if (!cfgFacts || !cfgFacts->hasTpYOff || tpYExplicit) {
            if (disp["tpYOffset"].is_number()) prof.display.tpYOffset = disp["tpYOffset"].int_value();
        } else {
            prof.display.tpYOffset = cfgFacts->tpYOffset;
        }
        if (disp["videoSinkPolicy"].is_string()) prof.display.videoSinkPolicy = disp["videoSinkPolicy"].string_value();
        if (disp["drmOverlayPlaneId"].is_number()) prof.display.drmOverlayPlaneId = disp["drmOverlayPlaneId"].int_value();
    }

    const JQuick::Json &mem = j["memory"];
    if (mem.is_object()) {
        if (mem["jsHeapLimitMB"].is_number() && mem["jsHeapLimitMB"].int_value() > 0) {
            prof.memory.jsHeapLimitBytes = static_cast<size_t>(mem["jsHeapLimitMB"].int_value()) * 1024ULL * 1024ULL;
        }
        if (mem["jsHeapLimitBytes"].is_number() && mem["jsHeapLimitBytes"].number_value() > 0) {
            prof.memory.jsHeapLimitBytes = static_cast<size_t>(mem["jsHeapLimitBytes"].number_value());
        }
        if (mem["jsStackLimitKB"].is_number() && mem["jsStackLimitKB"].int_value() > 0) {
            prof.memory.jsStackLimitBytes = static_cast<size_t>(mem["jsStackLimitKB"].int_value()) * 1024ULL;
        }
        if (mem["jsStackLimitBytes"].is_number() && mem["jsStackLimitBytes"].number_value() > 0) {
            prof.memory.jsStackLimitBytes = static_cast<size_t>(mem["jsStackLimitBytes"].number_value());
        }
        if (mem["maxIdleBackgroundApps"].is_number() && mem["maxIdleBackgroundApps"].int_value() >= 0) {
            prof.memory.maxIdleBackgroundApps = static_cast<size_t>(mem["maxIdleBackgroundApps"].int_value());
        }
        if (mem["imageCacheMaxMB"].is_number() && mem["imageCacheMaxMB"].int_value() > 0) {
            prof.memory.imageCacheMaxBytes = static_cast<size_t>(mem["imageCacheMaxMB"].int_value()) * 1024ULL * 1024ULL;
        }
        if (mem["imageCacheMaxBytes"].is_number() && mem["imageCacheMaxBytes"].number_value() > 0) {
            prof.memory.imageCacheMaxBytes = static_cast<size_t>(mem["imageCacheMaxBytes"].number_value());
        }
        if (mem["maxImageDecodeWidth"].is_number() && mem["maxImageDecodeWidth"].int_value() > 0) {
            prof.memory.maxImageDecodeWidth = mem["maxImageDecodeWidth"].int_value();
        }
        if (mem["maxImageDecodeHeight"].is_number() && mem["maxImageDecodeHeight"].int_value() > 0) {
            prof.memory.maxImageDecodeHeight = mem["maxImageDecodeHeight"].int_value();
        }
    }

    const JQuick::Json &cap = j["capabilities"];
    if (cap.is_object()) {
        if (cap["compositor"].is_string()) {
            prof.capabilities.compositor = parseCompositorTopology(cap["compositor"].string_value());
        }
        if (cap["stockSidecar"].is_string()) {
            prof.capabilities.stockSidecar = parseStockSidecarBackend(cap["stockSidecar"].string_value());
        }
        if (cap["gpuBootstrap"].is_string()) {
            prof.capabilities.gpuBootstrap = parseGpuBootstrapPolicy(cap["gpuBootstrap"].string_value());
        }
        if (cap["ramTier"].is_string()) {
            prof.capabilities.ramTier = parseDeviceRamTier(cap["ramTier"].string_value());
        }
    }

    const JQuick::Json &stor = j["storage"];
    if (stor.is_object()) {
        if (stor["tempDir"].is_string() && !stor["tempDir"].string_value().empty()) {
            prof.storage.tempDir = stor["tempDir"].string_value();
        }
        if (stor["sharedDir"].is_string() && !stor["sharedDir"].string_value().empty()) {
            prof.storage.sharedDir = stor["sharedDir"].string_value();
        }
        if (stor["fontsXmlPath"].is_string() && !stor["fontsXmlPath"].string_value().empty()) {
            prof.storage.fontsXmlPath = stor["fontsXmlPath"].string_value();
        }
        readJsonStringArray(stor["extraFontsXmlPaths"], prof.storage.extraFontsXmlPaths);
        readJsonStringArray(stor["packageRegistryFiles"], prof.storage.packageRegistryFiles);
        readJsonStringArray(stor["packageSearchRoots"], prof.storage.packageSearchRoots);
        readJsonStringArray(stor["presetPackageDirs"], prof.storage.presetPackageDirs);
        if (stor["appDataRoot"].is_string() && !stor["appDataRoot"].string_value().empty()) {
            prof.storage.appDataRoot = stor["appDataRoot"].string_value();
        }
        readJsonStringArray(stor["extraAppDataRoots"], prof.storage.extraAppDataRoots);
        readJsonStringArray(stor["stockJsapiLibs"], prof.storage.stockJsapiLibs);
    }

    if (!explicitTheme) {
        prof.theme = deriveThemeFromPlatformId(prof.platformId);
    }
    return true;
}

} // namespace

std::string deriveThemeFromPlatformId(const std::string &platformId) {
    if (platformId.empty()) return "theme-x3s";
    if (platformId.rfind("theme-", 0) == 0) return platformId;
    std::string stem = platformId;
    constexpr const char *kSuffix = "_platform";
    constexpr size_t kSuffixLen = 9;
    if (stem.size() > kSuffixLen && stem.compare(stem.size() - kSuffixLen, kSuffixLen, kSuffix) == 0) {
        stem.erase(stem.size() - kSuffixLen);
    } else {
        size_t sep = stem.find('_');
        if (sep != std::string::npos) stem.erase(sep);
    }
    if (stem.empty()) return "theme-x3s";
    for (char &c : stem) {
        if (c == '_') c = '-';
    }
    return "theme-" + stem;
}

std::string resolveAppDataDirectory(const std::string &appId, const std::string &workspaceDir) {
    auto withTrailingSlash = [](std::string p) -> std::string {
        if (!p.empty() && p.back() != '/') p.push_back('/');
        return p;
    };
    std::string ws = workspaceDir;
    while (ws.size() > 1 && ws.back() == '/') ws.pop_back();
    if (ws.size() > 2) {
        std::string tail = ws.substr(ws.size() - 2);
        if (tail == "/a" || tail == "/b") {
            std::string candidate = ws.substr(0, ws.size() - 2) + "/data";
            if (dirExists(candidate)) {
                return withTrailingSlash(candidate);
            }
        }
    }
    if (appId.empty()) return {};
    const auto &prof = activeDeviceProfile();

    // Prefer sibling .../mini_app/data/<appId> matching the partition of workspaceDir when present
    if (!ws.empty()) {
        size_t pkgPos = ws.find("/mini_app/pkg/");
        if (pkgPos != std::string::npos) {
            std::string partDataBase = ws.substr(0, pkgPos) + "/mini_app/data";
            if (dirExists(partDataBase)) {
                return withTrailingSlash(partDataBase + "/" + appId);
            }
        }
    }

    for (const auto &extraRoot : prof.storage.extraAppDataRoots) {
        if (extraRoot.empty()) continue;
        std::string r = extraRoot;
        while (r.size() > 1 && r.back() == '/') r.pop_back();
        if (dirExists(r + "/" + appId)) {
            return withTrailingSlash(r + "/" + appId);
        }
    }

    std::string root = prof.storage.appDataRoot.empty()
                           ? std::string("/userdisk/miniapp/data/mini_app/data")
                           : prof.storage.appDataRoot;
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    if (prof.quirks.readOnlyStockFs && !dirExists(root)) {
        for (const auto &extraRoot : prof.storage.extraAppDataRoots) {
            if (extraRoot.empty()) continue;
            std::string r = extraRoot;
            while (r.size() > 1 && r.back() == '/') r.pop_back();
            if (dirExists(r)) {
                return withTrailingSlash(r + "/" + appId);
            }
        }
    }
    return withTrailingSlash(root + "/" + appId);
}

namespace {

std::string trimTrailingSlashesLocal(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

void mkdirsLocal(const std::string &path) {
    if (path.empty()) return;
    std::string cur;
    if (path[0] == '/') cur = "/";
    size_t pos = (path[0] == '/') ? 1 : 0;
    while (pos <= path.size()) {
        size_t sl = path.find('/', pos);
        std::string seg = (sl == std::string::npos) ? path.substr(pos) : path.substr(pos, sl - pos);
        if (!seg.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += seg;
            mkdir(cur.c_str(), 0755);
        }
        if (sl == std::string::npos) break;
        pos = sl + 1;
    }
}

// Clamps `.` and `..` segments inside the virtual root so `scheme://../../etc` can never escape.
bool normalizeClampedRelPath(const std::string &rawSub, std::string &outNorm, bool rejectParentEscape = false) {
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= rawSub.size()) {
        size_t sl = rawSub.find('/', pos);
        std::string seg = (sl == std::string::npos) ? rawSub.substr(pos) : rawSub.substr(pos, sl - pos);
        if (seg == "..") {
            if (parts.empty()) {
                if (rejectParentEscape) return false;
            } else {
                parts.pop_back();
            }
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        if (sl == std::string::npos) break;
        pos = sl + 1;
    }
    outNorm.clear();
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) outNorm.push_back('/');
        outNorm += parts[i];
    }
    return true;
}

std::string sanitizeIdSegment(const std::string &id) {
    if (id.empty()) return "_default";
    std::string out;
    out.reserve(id.size());
    for (unsigned char c : id) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    return out.empty() ? "_default" : out;
}

} // namespace

std::string resolveAppTempDirectory(const std::string &appId, const RuntimePlatformProfile &prof) {
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string dir = baseTmp + "/of_tmp/" + sanitizeIdSegment(appId);
    mkdirsLocal(dir);
    return dir;
}

std::string resolveSharedStorageDirectory(const RuntimePlatformProfile &prof) {
    if (!prof.storage.sharedDir.empty()) {
        std::string d = trimTrailingSlashesLocal(prof.storage.sharedDir);
        mkdirsLocal(d);
        return d;
    }
    if (dirExists("/userdisk")) {
        std::string d = "/userdisk/shared";
        mkdirsLocal(d);
        return d;
    }
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string fallback = baseTmp + "/openfalcon-shared";
    mkdirsLocal(fallback);
    return fallback;
}

static std::string toLowerAsciiLocal(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool isBlockedUserStorageTopEntry(const std::string &name) {
    if (name.empty() || name[0] == '.') return true;
    std::string low = toLowerAsciiLocal(name);
    static constexpr const char *const kBlocked[] = {
        "openfalcon",
        "miniapp",
        "secondary",
        "corefile",
        "database",
        "pstore",
        "pstore_perf.log",
        "swap",
        "uresource",
        "lost+found",
        "denial",
        "loli",
        "loliapp",
        "shota",
        "shotaapp",
        "aspchat",
        "bch",
        "skip_re",
        "openpenos-boot.sh",
    };
    for (const char *b : kBlocked) {
        if (low == b) return true;
    }
    return false;
}

std::string resolveUserStorageDirectory(const RuntimePlatformProfile &prof) {
    if (const char *envDir = std::getenv("OPENFALCON_STORAGE_DIR")) {
        if (envDir[0]) {
            std::string d = trimTrailingSlashesLocal(envDir);
            mkdirsLocal(d);
            return d;
        }
    }
    if (!prof.storage.userStorageDir.empty()) {
        std::string d = trimTrailingSlashesLocal(prof.storage.userStorageDir);
        mkdirsLocal(d);
        return d;
    }
    if (dirExists("/userdisk")) {
        return "/userdisk";
    }
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string fallback = baseTmp + "/openfalcon-storage";
    mkdirsLocal(fallback);
    return fallback;
}

std::string resolveOpenFalconRootDir() {
    if (const char *envRoot = std::getenv("OPENFALCON_ROOT"); envRoot && envRoot[0]) {
        std::string r(envRoot);
        while (r.size() > 1 && r.back() == '/') r.pop_back();
        if (!r.empty()) return r;
    }
    static constexpr const char *kRootDirs[] = {
        "/userdisk/openfalcon",
        "/userdata/openfalcon",
        "/data/openfalcon",
    };
    for (const char *d : kRootDirs) {
        if (dirExists(d) && ::access(d, W_OK) == 0) {
            return std::string(d);
        }
    }
    for (const char *d : kRootDirs) {
        if (dirExists(d)) {
            return std::string(d);
        }
    }
    static constexpr const char *kParentMounts[] = {
        "/userdisk",
        "/userdata",
        "/data",
    };
    for (const char *p : kParentMounts) {
        if (dirExists(p) && ::access(p, W_OK) == 0) {
            return std::string(p) + "/openfalcon";
        }
    }
    return "/tmp/openfalcon";
}

void inferModelFromSkuAndScreenForTest(const std::string &sku,
                                       const std::string &dtModel,
                                       RuntimePlatformProfile &prof) {
    inferModelFromSkuAndScreenWithDt(sku, dtModel, prof);
}

std::string resolveConfigStorageDirectory(const RuntimePlatformProfile &prof) {
    if (const char *envDir = std::getenv("OPENFALCON_CONFIG_DIR")) {
        if (envDir[0]) {
            std::string d = trimTrailingSlashesLocal(envDir);
            mkdirsLocal(d);
            return d;
        }
    }
    const std::string root = resolveOpenFalconRootDir();
    if (root != "/tmp/openfalcon") {
        std::string d = root + "/config";
        mkdirsLocal(d);
        if (dirExists(d)) {
            return d;
        }
    }
    std::string baseTmp = trimTrailingSlashesLocal(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
    std::string fallback = baseTmp + "/openfalcon-config";
    mkdirsLocal(fallback);
    return fallback;
}

std::string resolveVirtualUriPath(const std::string &uriOrPath,
                                  const std::string &workspaceDir,
                                  const std::string &dataDir,
                                  const std::string &appId,
                                  bool *outIsVirtual,
                                  bool *outReadOnly) {
    if (outIsVirtual) *outIsVirtual = false;
    if (outReadOnly) *outReadOnly = false;
    if (uriOrPath.empty()) return {};

    auto joinRootAndSub = [](const std::string &root, const std::string &rawSub) -> std::string {
        std::string cleanRoot = trimTrailingSlashesLocal(root.empty() ? "." : root);
        std::string normSub;
        normalizeClampedRelPath(rawSub, normSub, false);
        return normSub.empty() ? cleanRoot : (cleanRoot + "/" + normSub);
    };

    if (uriOrPath.rfind("app://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        if (outReadOnly) *outReadOnly = true;
        return joinRootAndSub(workspaceDir, uriOrPath.substr(6));
    }
    if (uriOrPath.rfind("data://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        std::string effData = dataDir.empty() ? resolveAppDataDirectory(appId, workspaceDir) : dataDir;
        mkdirsLocal(effData);
        return joinRootAndSub(effData, uriOrPath.substr(7));
    }
    if (uriOrPath.rfind("tmp://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        return joinRootAndSub(resolveAppTempDirectory(appId), uriOrPath.substr(6));
    }
    if (uriOrPath.rfind("shared://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        return joinRootAndSub(resolveSharedStorageDirectory(), uriOrPath.substr(9));
    }
    if (uriOrPath.rfind("storage://", 0) == 0) {
        if (outIsVirtual) *outIsVirtual = true;
        std::string normSub;
        if (!normalizeClampedRelPath(uriOrPath.substr(10), normSub, /*rejectParentEscape=*/true)) {
            return {};
        }
        std::string root = trimTrailingSlashesLocal(resolveUserStorageDirectory());
        if (normSub.empty()) {
            return root;
        }
        size_t sl = normSub.find('/');
        std::string topSeg = (sl == std::string::npos) ? normSub : normSub.substr(0, sl);
        if (isBlockedUserStorageTopEntry(topSeg)) {
            return {};
        }
        return root + "/" + normSub;
    }
    if (uriOrPath.rfind("grant://", 0) == 0) {
        return IntentBroker::instance().resolveGrantUriPath(appId, uriOrPath, outIsVirtual, outReadOnly);
    }
    return uriOrPath;
}

namespace {

struct CachedManifestRecord {
    off_t size = 0;
    time_t mtimeSec = 0;
    long mtimeNsec = 0;
    std::string appName;
    AppOpenFalconManifest manifest;
};

std::mutex g_manifestCacheMutex;
std::unordered_map<std::string, CachedManifestRecord> g_manifestCache;

} // namespace

AppOpenFalconManifest parseAppOpenFalconManifest(const std::string &workspaceDir, std::string *outAppName) {
    AppOpenFalconManifest out;
    if (workspaceDir.empty()) return out;
    std::string mPath = trimTrailingSlashesLocal(workspaceDir) + "/manifest.json";
    struct stat st{};
    if (::stat(mPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        std::lock_guard<std::mutex> lk(g_manifestCacheMutex);
        g_manifestCache.erase(mPath);
        return out;
    }
    {
        std::lock_guard<std::mutex> lk(g_manifestCacheMutex);
        auto it = g_manifestCache.find(mPath);
        if (it != g_manifestCache.end() &&
            it->second.size == st.st_size &&
            it->second.mtimeSec == st.st_mtim.tv_sec &&
            it->second.mtimeNsec == st.st_mtim.tv_nsec) {
            if (outAppName && !it->second.appName.empty()) {
                *outAppName = it->second.appName;
            }
            return it->second.manifest;
        }
    }

    std::string txt = readWholeFile(mPath);
    if (txt.empty()) return out;

    std::string err;
    JQuick::Json root = JQuick::Json::parse(txt, err, JQuick::COMMENTS);
    if (!err.empty() || !root.is_object()) return out;

    std::string parsedName;
    if (root["appName"].is_string() && !root["appName"].string_value().empty()) {
        parsedName = root["appName"].string_value();
    } else if (root["name"].is_string() && !root["name"].string_value().empty()) {
        parsedName = root["name"].string_value();
    }
    if (outAppName && !parsedName.empty()) {
        *outAppName = parsedName;
    }

    const JQuick::Json &of = root["openfalcon"];
    if (!of.is_object()) {
        std::lock_guard<std::mutex> lk(g_manifestCacheMutex);
        g_manifestCache[mPath] = CachedManifestRecord{
            st.st_size, st.st_mtim.tv_sec, st.st_mtim.tv_nsec, std::move(parsedName), out};
        return out;
    }
    out.present = true;

    if (of["runtime"].is_string() && !of["runtime"].string_value().empty()) {
        out.runtime = of["runtime"].string_value();
    }
    if (of["role"].is_string() && !of["role"].string_value().empty()) {
        std::string r = of["role"].string_value();
        if (r == "desktop") r = "launcher";
        if (r == "launcher" || r == "sysui" || r == "app") {
            out.role = r;
        }
    }
    auto normSysUiPage = [](std::string p) -> std::string {
        if (p.rfind("./", 0) == 0) p.erase(0, 2);
        while (!p.empty() && p[0] == '/') p.erase(0, 1);
        if (p.size() > 3 && p.compare(p.size() - 3, 3, ".js") == 0) {
            p.erase(p.size() - 3);
        }
        return p;
    };
    const JQuick::Json &sysuiObj = of["sysui"];
    if (sysuiObj.is_object()) {
        if (sysuiObj["shade"].is_string()) {
            out.sysui.shade = normSysUiPage(sysuiObj["shade"].string_value());
        }
        if (sysuiObj["tasks"].is_string()) {
            out.sysui.tasks = normSysUiPage(sysuiObj["tasks"].string_value());
        }
        if (sysuiObj["settings"].is_string()) {
            out.sysui.settings = normSysUiPage(sysuiObj["settings"].string_value());
        }
    }
    if (out.isSysUiRole() && out.sysui.shade.empty()) {
        out.sysui.shade = "index";
    }
    if (of["entry"].is_string() && !of["entry"].string_value().empty()) {
        std::string rawEntry = of["entry"].string_value();
        if (rawEntry.rfind("./", 0) == 0) rawEntry.erase(0, 2);
        while (!rawEntry.empty() && rawEntry[0] == '/') rawEntry.erase(0, 1);
        std::string normEntry;
        if (normalizeClampedRelPath(rawEntry, normEntry, /*rejectParentEscape=*/true) && !normEntry.empty()) {
            out.entry = normEntry;
        }
    }
    if (of["minApiLevel"].is_number()) {
        out.minApiLevel = std::max(0, of["minApiLevel"].int_value());
    }
    if (of["immersive"].is_bool()) {
        out.immersive = of["immersive"].bool_value();
    } else if (out.runtime == "native-game-v1") {
        out.immersive = true;
    }
    if (of["designWidth"].is_number() && of["designWidth"].number_value() >= 100.0) {
        out.designWidth = static_cast<float>(of["designWidth"].number_value());
    }
    if (of["designHeight"].is_number() && of["designHeight"].number_value() >= 60.0) {
        out.designHeight = static_cast<float>(of["designHeight"].number_value());
    }
    if (of["scaleMode"].is_string()) {
        out.scaleMode = of["scaleMode"].string_value();
    }
    readJsonStringArray(of["permissions"], out.permissions);
    readJsonStringArray(of["requires"], out.requiresCapabilities);
    if (out.requiresCapabilities.empty()) {
        readJsonStringArray(of["requiresCapabilities"], out.requiresCapabilities);
    }
    readJsonStringArray(of["optionalCapabilities"], out.optionalCapabilities);
    if (of["intents"].is_array()) {
        for (const auto &item : of["intents"].array_items()) {
            if (!item.is_object()) continue;
            AppIntentFilter flt;
            std::vector<std::string> rawActions, rawMimes, rawExts, rawSchemes;
            readJsonStringArray(item["actions"], rawActions);
            if (rawActions.empty() && item["action"].is_string() && !item["action"].string_value().empty()) {
                rawActions.push_back(item["action"].string_value());
            }
            for (const auto &a : rawActions) {
                std::string low = toLowerAsciiLocal(a);
                if (!low.empty()) flt.actions.push_back(std::move(low));
            }
            readJsonStringArray(item["mimeTypes"], rawMimes);
            for (const auto &m : rawMimes) {
                std::string low = toLowerAsciiLocal(m);
                if (!low.empty()) flt.mimeTypes.push_back(std::move(low));
            }
            readJsonStringArray(item["extensions"], rawExts);
            for (const auto &e : rawExts) {
                std::string low = toLowerAsciiLocal(e);
                if (!low.empty()) {
                    if (low[0] != '.' && low != "*") low = "." + low;
                    flt.extensions.push_back(std::move(low));
                }
            }
            readJsonStringArray(item["schemes"], rawSchemes);
            for (const auto &s : rawSchemes) {
                std::string low = toLowerAsciiLocal(s);
                if (!low.empty()) flt.schemes.push_back(std::move(low));
            }
            if (item["page"].is_string() && !item["page"].string_value().empty()) {
                flt.page = normSysUiPage(item["page"].string_value());
            }
            if (flt.page.empty()) flt.page = "index";
            if (item["label"].is_string()) flt.label = item["label"].string_value();
            if (item["priority"].is_number()) flt.priority = item["priority"].int_value();
            if (!flt.actions.empty() || !flt.extensions.empty() ||
                !flt.mimeTypes.empty() || !flt.schemes.empty()) {
                out.intents.push_back(std::move(flt));
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_manifestCacheMutex);
        g_manifestCache[mPath] = CachedManifestRecord{
            st.st_size, st.st_mtim.tv_sec, st.st_mtim.tv_nsec, std::move(parsedName), out};
    }
    return out;
}

std::string runtimeDeviceTier(const RuntimePlatformProfile &prof) {
    if (prof.memory.maxIdleBackgroundApps == 0 ||
        prof.memory.jsHeapLimitBytes <= 32ULL * 1024ULL * 1024ULL) {
        return "lite";
    }
    return "pro";
}

std::string resolveFlutterV1AddonDir() {
    auto isValidBase = [](const std::string &dir) -> bool {
        if (dir.empty()) return false;
        const std::string bin = dir + "/bin/flutter_subengine";
        const std::string eng = dir + "/lib/libflutter_engine.so";
        const std::string icu = dir + "/share/icudtl.dat";
        return ::access(bin.c_str(), X_OK) == 0 &&
               ::access(eng.c_str(), R_OK) == 0 &&
               ::access(icu.c_str(), R_OK) == 0;
    };
    if (const char *envDir = std::getenv("OPENFALCON_COMPAT_FLUTTER_V1_DIR")) {
        if (envDir[0] && isValidBase(envDir)) return envDir;
    }
    const std::string ofRoot = resolveOpenFalconRootDir();
    std::vector<std::string> cands = {
        ofRoot + "/compat-flutter-v1",
        "/userdisk/openfalcon/compat-flutter-v1",
        "/userdata/openfalcon/compat-flutter-v1",
    };
#if defined(OF_PLATFORM_HOST)
    cands.push_back("./build/host-flutter-v1-pack");
    cands.push_back("./openfalcon/build/host-flutter-v1-pack");
    char exeBuf[512] = {};
    ssize_t exeLen = ::readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
    if (exeLen > 0) {
        exeBuf[exeLen] = '\0';
        std::string exeStr(exeBuf);
        size_t sl = exeStr.rfind('/');
        if (sl != std::string::npos) {
            std::string binDir = exeStr.substr(0, sl);
            cands.push_back(binDir + "/../host-flutter-v1-pack");
            cands.push_back(binDir + "/host-flutter-v1-pack");
        }
    }
#endif
    for (const auto &c : cands) {
        if (isValidBase(c)) return c;
    }
    return {};
}

bool isFlutterV1AddonInstalled() {
    return !resolveFlutterV1AddonDir().empty();
}

std::string resolveAddonDir(const std::string &addonId) {
    if (addonId.empty()) return {};
    if (addonId == "compat-flutter-v1") return resolveFlutterV1AddonDir();

    auto isValidAddon = [&](const std::string &dir) -> bool {
        if (dir.empty()) return false;
        if (addonId == "media-mpv-v1") {
            return (::access((dir + "/lib/libmpv.so.2").c_str(), R_OK) == 0) ||
                   (::access((dir + "/lib/libmpv.so").c_str(), R_OK) == 0);
        }
        return dirExists(dir);
    };

    std::vector<std::string> cands;
    if (const char *envDir = std::getenv("OPENFALCON_ADDONS_DIR")) {
        if (envDir[0]) cands.push_back(std::string(envDir) + "/" + addonId);
    }
    cands.push_back(resolveOpenFalconRootDir() + "/addons/" + addonId);
    cands.push_back("/userdisk/openfalcon/addons/" + addonId);
    cands.push_back("/userdata/openfalcon/addons/" + addonId);
    cands.push_back("/usr/share/openfalcon/addons/" + addonId);
#if defined(OF_PLATFORM_HOST)
    cands.push_back("./build/addon-" + addonId + "-pack");
    cands.push_back("./openfalcon/build/addon-" + addonId + "-pack");
    char exeBuf[512] = {};
    ssize_t exeLen = ::readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
    if (exeLen > 0) {
        exeBuf[exeLen] = '\0';
        std::string exeStr(exeBuf);
        size_t sl = exeStr.rfind('/');
        if (sl != std::string::npos) {
            std::string binDir = exeStr.substr(0, sl);
            cands.push_back(binDir + "/../addon-" + addonId + "-pack");
            cands.push_back(binDir + "/addon-" + addonId + "-pack");
        }
    }
#endif
    for (const auto &c : cands) {
        if (isValidAddon(c)) return c;
    }
    return {};
}

bool isMediaMpvV1AddonInstalled() {
    return !resolveAddonDir("media-mpv-v1").empty();
}

long readDeviceMemTotalKB() {
    static long sCached = -2;
    if (sCached != -2) return sCached;
    sCached = -1;
    FILE *fp = ::fopen("/proc/meminfo", "re");
    if (!fp) return -1;
    char line[128] = {};
    while (::fgets(line, sizeof(line), fp)) {
        long kb = 0;
        if (std::sscanf(line, "MemTotal: %ld kB", &kb) == 1 && kb > 0) {
            sCached = kb;
            break;
        }
    }
    ::fclose(fp);
    return sCached;
}

bool hasHeadlessEglRuntime() {
    if (const char *envDir = std::getenv("OPENFALCON_GPU_RUNTIME"); envDir && envDir[0]) {
        const std::string p = std::string(envDir) + "/mali/lib/libEGL.so.1";
        if (::access(p.c_str(), R_OK) == 0) return true;
    }
    static const char *const kEglPaths[] = {
        "/usr/lib/libEGL.so.1",
        "/usr/lib/aarch64-linux-gnu/libEGL.so.1",
        "/usr/lib/x86_64-linux-gnu/libEGL.so.1",
        "/usr/lib/arm-linux-gnueabihf/libEGL.so.1",
        "/userdisk/openfalcon/gpu-runtime/mali/lib/libEGL.so.1",
        "/userdata/openfalcon/gpu-runtime/mali/lib/libEGL.so.1",
    };
    for (const char *p : kEglPaths) {
        if (::access(p, R_OK) == 0) return true;
    }
    return false;
}

bool supportsNativeGameV1(const RuntimePlatformProfile &prof) {
#if defined(__UCLIBC__)
    (void)prof;
    return false;
#else
    if (prof.boardId == "youdao-r3") return false;
    const long memKb = readDeviceMemTotalKB();
    if (memKb > 0 && memKb < 200 * 1024) return false;
    return true;
#endif
}

bool hasRuntimeCapability(const std::string &cap, bool isGpuAccel, const RuntimePlatformProfile &prof) {
    if (cap == "openfalcon" || cap == "spx" || cap == "virtual_fs" ||
        cap == "fs" || cap == "sqlite" || cap == "zip" || cap == "crypto" ||
        cap == "http" || cap == "kv" || cap == "canvas.2d" ||
        cap == "http.stream" || cap == "http.download" || cap == "zip.pack" ||
        cap == "crypto.sha256" || cap == "crypto.hmac" || cap == "clipboard" ||
        cap == "wakelock" || cap == "dev.inspector" || cap == "dev.shell" || cap == "broadcast" ||
        cap == "ime.prompt" || cap == "intent" || cap == "storage.public" ||
        cap == "canvas.framebuffer" || cap == "input.multitouch" ||
        cap == "audio.sfx" || cap == "game.immersive") {
        return true;
    }
    if (cap == "http.websocket") {
        void *h = RTLD_DEFAULT;
        if (dlsym(h, "curl_easy_send") && dlsym(h, "curl_easy_recv")) return true;
        for (const char *lib : {"libcurl.so.4", "libcurl-gnutls.so.4", "libcurl.so"}) {
            void *lh = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
            if (lh) {
                bool ok = (dlsym(lh, "curl_easy_send") != nullptr) &&
                          (dlsym(lh, "curl_easy_recv") != nullptr);
                dlclose(lh);
                if (ok) return true;
            }
        }
        return false;
    }
    if (cap == "hand.left" || cap == "grip.flip180") {
        return prof.supportsLeftHandMode;
    }
    if (cap == "gpu.gles2") {
        return isGpuAccel || hasHeadlessEglRuntime();
    }
    if (cap == "canvas.glesBatch") {
        return isGpuAccel;
    }
    if (cap == "gfx.2d_accel") {
        return false;
    }
    if (cap == "ai.aid") {
        return !prof.quirks.useStockJsapiExport;
    }
    if (cap == "background.multiTask") {
        return prof.memory.maxIdleBackgroundApps > 0;
    }
    if (cap == "display.32bpp") {
        return prof.display.drmBpp >= 24;
    }
    if (cap == "runtime.flutter.v1") {
        return (sizeof(void *) == 8) &&
               (runtimeDeviceTier(prof) == "pro") &&
               isFlutterV1AddonInstalled();
    }
    if (cap == "runtime.native_game.v1") {
        return supportsNativeGameV1(prof);
    }
    if (cap == "addon.media.mpv.v1") {
        return (sizeof(void *) == 8) && isMediaMpvV1AddonInstalled();
    }
    return false;
}

std::vector<std::string> listRuntimeCapabilities(bool isGpuAccel, const RuntimePlatformProfile &prof) {
    static const char *const kKnownCaps[] = {
        "openfalcon", "spx", "virtual_fs", "fs", "sqlite", "zip",
        "crypto", "http", "kv", "canvas.2d", "http.stream", "http.download", "http.websocket",
        "zip.pack", "crypto.sha256", "crypto.hmac", "clipboard",
        "wakelock", "dev.inspector", "dev.shell", "broadcast", "ime.prompt",
        "intent", "storage.public",
        "hand.left", "grip.flip180",
        "gpu.gles2", "canvas.glesBatch", "gfx.2d_accel", "ai.aid", "background.multiTask",
        "canvas.framebuffer", "input.multitouch", "audio.sfx", "game.immersive",
        "display.32bpp", "runtime.flutter.v1", "runtime.native_game.v1", "addon.media.mpv.v1"
    };
    std::vector<std::string> out;
    for (const char *c : kKnownCaps) {
        if (hasRuntimeCapability(c, isGpuAccel, prof)) {
            out.emplace_back(c);
        }
    }
    return out;
}

const RuntimePlatformProfile &activeDeviceProfile() {
    std::lock_guard<std::mutex> lk(g_profileMutex);
    return g_activeProfile;
}

MemoryPolicyConfig activeMemoryProfile() {
    std::lock_guard<std::mutex> lk(g_profileMutex);
    return g_activeProfile.memory;
}

std::string activeDefaultFontFamily() {
    std::lock_guard<std::mutex> lk(g_profileMutex);
    return g_activeProfile.defaultFontFamily;
}

void setActiveDeviceProfile(const RuntimePlatformProfile &profile) {
    {
        std::lock_guard<std::mutex> lk(g_profileMutex);
        g_activeProfile = profile;
    }
    if (!profile.storage.tempDir.empty()) {
        detail::setFallbackSysConfigPath(profile.storage.tempDir + "/openfalcon_sys_config.conf");
    }
    JQuick::setCustomEnvString("platform", profile.platformId);
    JQuick::setCustomEnvString("theme", profile.theme);
    JQuick::setCustomEnvString("deviceModel", profile.deviceModel);
    JQuick::setCustomEnvString("osName", profile.osName);
    JQuick::setCustomEnvInt("screenWidth", profile.screenWidth);
    JQuick::setCustomEnvInt("screenHeight", profile.screenHeight);
    const PenGripHand initGrip = profile.supportsLeftHandMode ? queryGripHand() : PenGripHand::Right;
    JQuick::setCustomEnvBool("IsRightHandMode", initGrip == PenGripHand::Right);
    JQuick::setSliderEchoSuppression(profile.quirks.suppressSliderEcho);
    clearLayoutFontCaches();
}

const char *compositorTopologyToString(CompositorTopology v) {
    switch (v) {
        case CompositorTopology::ExternalWayland: return "external_wayland";
        case CompositorTopology::SelfManagedWeston: return "self_managed_weston";
        case CompositorTopology::DirectDrm: return "direct_drm";
        case CompositorTopology::DirectFbdev: return "direct_fbdev";
        default: return "auto";
    }
}

CompositorTopology parseCompositorTopology(const std::string &s) {
    if (s == "external_wayland") return CompositorTopology::ExternalWayland;
    if (s == "self_managed_weston") return CompositorTopology::SelfManagedWeston;
    if (s == "direct_drm") return CompositorTopology::DirectDrm;
    if (s == "direct_fbdev") return CompositorTopology::DirectFbdev;
    return CompositorTopology::Auto;
}

const char *stockSidecarBackendToString(StockSidecarBackend v) {
    switch (v) {
        case StockSidecarBackend::Disabled: return "disabled";
        case StockSidecarBackend::WaylandWlShell: return "wayland_wl_shell";
        case StockSidecarBackend::WaylandXdg: return "wayland_xdg";
        case StockSidecarBackend::DrmEvdev: return "drm_evdev";
        case StockSidecarBackend::FbdevEvdev: return "fbdev_evdev";
        default: return "auto";
    }
}

StockSidecarBackend parseStockSidecarBackend(const std::string &s) {
    if (s == "disabled") return StockSidecarBackend::Disabled;
    if (s == "wayland_wl_shell") return StockSidecarBackend::WaylandWlShell;
    if (s == "wayland_xdg") return StockSidecarBackend::WaylandXdg;
    if (s == "drm_evdev") return StockSidecarBackend::DrmEvdev;
    if (s == "fbdev_evdev") return StockSidecarBackend::FbdevEvdev;
    return StockSidecarBackend::Auto;
}

const char *gpuBootstrapPolicyToString(GpuBootstrapPolicy v) {
    switch (v) {
        case GpuBootstrapPolicy::None: return "none";
        case GpuBootstrapPolicy::PreloadedFwMali: return "preloaded_fw_mali";
        case GpuBootstrapPolicy::GuardedKernelModule: return "guarded_kernel_module";
        default: return "auto";
    }
}

GpuBootstrapPolicy parseGpuBootstrapPolicy(const std::string &s) {
    if (s == "none") return GpuBootstrapPolicy::None;
    if (s == "preloaded_fw_mali") return GpuBootstrapPolicy::PreloadedFwMali;
    if (s == "guarded_kernel_module") return GpuBootstrapPolicy::GuardedKernelModule;
    return GpuBootstrapPolicy::Auto;
}

const char *deviceRamTierToString(DeviceRamTier v) {
    switch (v) {
        case DeviceRamTier::Sub192M: return "sub_192m";
        case DeviceRamTier::Sub256M: return "sub_256m";
        case DeviceRamTier::Standard512M: return "standard_512m";
        case DeviceRamTier::High1GPlus: return "high_1g_plus";
        default: return "auto";
    }
}

DeviceRamTier parseDeviceRamTier(const std::string &s) {
    if (s == "sub_192m") return DeviceRamTier::Sub192M;
    if (s == "sub_256m") return DeviceRamTier::Sub256M;
    if (s == "standard_512m") return DeviceRamTier::Standard512M;
    if (s == "high_1g_plus") return DeviceRamTier::High1GPlus;
    return DeviceRamTier::Auto;
}

static std::string jsonEscDiag(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string exportEffectiveProfileDiagJson(const RuntimePlatformProfile &prof) {
    std::string out = "{";
    out += "\"ret\":0,\"code\":0";
    out += ",\"version\":\"" + jsonEscDiag(kOpenFalconVersion) + "\"";
    out += ",\"apiLevel\":" + std::to_string(kOpenFalconApiLevel);
    out += ",\"boardId\":\"" + jsonEscDiag(prof.boardId) + "\"";
    out += ",\"platformId\":\"" + jsonEscDiag(prof.platformId) + "\"";
    out += ",\"osName\":\"" + jsonEscDiag(prof.osName) + "\"";
    out += ",\"deviceModel\":\"" + jsonEscDiag(prof.deviceModel) + "\"";
    out += ",\"screen\":{\"width\":" + std::to_string(prof.screenWidth) +
           ",\"height\":" + std::to_string(prof.screenHeight) +
           ",\"xOffset\":" + std::to_string(prof.xOffset) +
           ",\"yOffset\":" + std::to_string(prof.yOffset) +
           ",\"surfaceWidth\":" + std::to_string(prof.surfaceWidth) +
           ",\"surfaceHeight\":" + std::to_string(prof.surfaceHeight) +
           ",\"supportsLeftHandMode\":" + std::string(prof.supportsLeftHandMode ? "true" : "false") +
           ",\"gripRightRotates180\":" + std::string(prof.gripRightRotates180 ? "true" : "false") + "}";
    out += ",\"capabilities\":{";
    out += "\"compositor\":\"" + std::string(compositorTopologyToString(prof.effectiveCompositorTopology())) + "\"";
    out += ",\"stockSidecar\":\"" + std::string(stockSidecarBackendToString(prof.effectiveStockSidecarBackend())) + "\"";
    out += ",\"gpuBootstrap\":\"" + std::string(gpuBootstrapPolicyToString(prof.effectiveGpuBootstrapPolicy())) + "\"";
    out += ",\"ramTier\":\"" + std::string(deviceRamTierToString(prof.effectiveRamTier())) + "\"";
    out += "}";
    out += ",\"memory\":{\"detectedMemTotalKb\":" + std::to_string(prof.detectedMemTotalKb) +
           ",\"jsHeapLimitBytes\":" + std::to_string(prof.memory.jsHeapLimitBytes) +
           ",\"maxIdleBackgroundApps\":" + std::to_string(prof.memory.maxIdleBackgroundApps) +
           ",\"protectedResidentCount\":" + std::to_string(prof.protectedResidentAppIds.size()) + "}";
    out += ",\"quirks\":{\"readOnlyStockFs\":" + std::string(prof.quirks.readOnlyStockFs ? "true" : "false") +
           ",\"useStockFalconSidecar\":" + std::string(prof.quirks.useStockFalconSidecar ? "true" : "false") +
           ",\"westonHandlesSpinRotation\":" + std::string(prof.quirks.westonHandlesSpinRotation ? "true" : "false") +
           ",\"filterSyntheticKeepAwakeTap\":" + std::string(prof.quirks.filterSyntheticKeepAwakeTap ? "true" : "false") + "}";
    out += ",\"resolutionTrace\":[";
    for (size_t i = 0; i < prof.resolutionTrace.size(); ++i) {
        if (i > 0) out += ",";
        out += "\"" + jsonEscDiag(prof.resolutionTrace[i]) + "\"";
    }
    out += "]";
    out += ",\"activeEnv\":" + dumpActiveOpenFalconEnvJson();
    out += "}";
    return out;
}

namespace {

RuntimePlatformProfile resolvePlatformProfileCore(bool stripModeFlag,
                                                  int stripOverride,
                                                  bool youdaoStockDefaults,
                                                  size_t memTotalKb,
                                                  const std::string &stockCfgJsonText,
                                                  const std::string &sku,
                                                  const std::string *dtModelOverride,
                                                  const std::string &boardProfileJsonText,
                                                  const std::string &explicitProfileJsonText,
                                                  bool hasExplicitProfile,
                                                  bool applyEnvAndShellPrefs) {
    RuntimePlatformProfile prof;
    prof.stripMode = stripModeFlag;
    prof.detectedMemTotalKb = memTotalKb;
    const RuntimeEnvConfig envCfg = applyEnvAndShellPrefs ? readRuntimeEnvSnapshot() : RuntimeEnvConfig{};

    if (youdaoStockDefaults) {
        prof.resolutionTrace.emplace_back("base:youdao_stock");
        prof.osName = "YoudaoOS";
        prof.osVersion = "YoudaoOS";
        prof.defaultFontFamily = "Noto Sans SC";
        prof.defaultHomeAppId = "openpen-home";
        prof.topPanelAppId = "openfalcon-sysui";
        prof.stockHomeAppId = "8080222437664451";
        prof.stockTopPanelAppId = "8080222501178405";
        prof.protectedResidentAppIds = {"openfalcon-sysui", "8080222501178405"};
        prof.bootServices = {"falcon://8080252464522508/lookup"};
        prof.yOffset = 0;
        prof.quirks.readOnlyStockFs = true;
        prof.quirks.useStockJsapiExport = true;
        prof.quirks.useStockPackageBridge = true;
        prof.quirks.resolveHomeAliasFromRegistry = true;
        prof.quirks.suppressSliderEcho = true;
        prof.quirks.interceptStockTextEdit = true;
        prof.quirks.filterSyntheticKeepAwakeTap = true;
        prof.quirks.enableStockEdgeGestures = true;
    } else {
        prof.resolutionTrace.emplace_back("base:openpenos");
        prof.hal.alsaCard = 0;
        prof.hal.alsaVolumeControl = "DAC Playback Volume";
        prof.hal.alsaFallbackControl = "DAC";
        prof.hal.volumeCurve = VolumeCurveKind::Rk817Db;
        prof.hal.volumeRawMin = 148;
        prof.hal.volumeRawMax = 252;
    }

    // 0. Auto-tune safe RAM defaults (128 MB RV1106 R3 vs <=1.2 GB RK3562 X7P/X3S) before JSON profile overrides
    if (memTotalKb > 0 && memTotalKb < 196608) {
        prof.resolutionTrace.push_back("ram_autotune:sub192m:" + std::to_string(memTotalKb) + "kB");
        if (applyEnvAndShellPrefs) {
            const std::string root = resolveOpenFalconRootDir();
            if (root != "/tmp/openfalcon") {
                mkdir(root.c_str(), 0755);
                mkdir((root + "/tmp").c_str(), 0755);
                if (::access((root + "/tmp").c_str(), W_OK) == 0) {
                    prof.storage.tempDir = root + "/tmp";
                }
            }
        }
        prof.memory.jsHeapLimitBytes = 24ULL * 1024ULL * 1024ULL;
        prof.memory.jsStackLimitBytes = 512ULL * 1024ULL;
        prof.memory.maxIdleBackgroundApps = 0;
        prof.protectedResidentAppIds.clear();
        prof.memory.imageCacheMaxBytes = 4ULL * 1024ULL * 1024ULL;
        prof.memory.maxImageDecodeWidth = 640;
        prof.memory.maxImageDecodeHeight = 320;
    } else if (memTotalKb > 0 && memTotalKb <= 1228800) {
        prof.resolutionTrace.push_back("ram_autotune:mid:" + std::to_string(memTotalKb) + "kB");
        prof.memory.jsHeapLimitBytes = 48ULL * 1024ULL * 1024ULL;
        prof.memory.maxIdleBackgroundApps = 3;
        prof.memory.imageCacheMaxBytes = 8ULL * 1024ULL * 1024ULL;
        prof.memory.maxImageDecodeWidth = 1280;
        prof.memory.maxImageDecodeHeight = 720;
    }

    // 1. Parse /etc/miniapp/resources/cfg.json if present (on both Stock and OpenPenOS)
    StockCfgFacts cfgFacts;
    if (!stockCfgJsonText.empty()) {
        std::string err;
        JQuick::Json cfg = JQuick::Json::parse(stockCfgJsonText, err, JQuick::COMMENTS);
        if (err.empty()) {
            applyStockCfgJson(cfg, prof, &cfgFacts);
            prof.resolutionTrace.push_back("stock_cfg:" + prof.platformId);
        }
    }

    // 2. Auto-detect known Youdao hardware models from vendor_storage / sys_config SKU or viewport
    if (dtModelOverride) {
        inferModelFromSkuAndScreenWithDt(sku, *dtModelOverride, prof);
    } else {
        inferModelFromSkuAndScreen(sku, prof);
    }
    if (!sku.empty()) {
        prof.resolutionTrace.push_back("infer_sku:" + sku + "->" + prof.platformId);
    } else {
        prof.resolutionTrace.push_back("infer_default:" + prof.platformId);
    }
    if (prof.platformId == "y11_platform") {
        prof.supportsLeftHandMode = false;
        prof.gripRightRotates180 = false;
        prof.display.useTslib = true;
    } else if (prof.platformId == "almond_platform") {
        // P5 Stock runs a 960x266 strip centered inside a 960x480 Weston fullscreen surface
        prof.hal.alsaCard = 1;
        prof.hal.alsaVolumeControl = "Master";
        prof.hal.alsaFallbackControl = "Master Playback Volume";
        prof.hal.volumeCurve = VolumeCurveKind::LinearPercent;
        prof.hal.alsaCapturePcm = "hw:0,1";
        prof.hal.powerKeyCode = 116;
        prof.hal.homeKeyCodes = {102, 115};
        prof.hal.penTipKeyCodes = {134, 183, 184};
        if (prof.screenWidth == 960 && prof.screenHeight == 266 && prof.yOffset == 0) {
            prof.yOffset = 107;
            prof.surfaceHeight = 480;
        }
    } else if (prof.platformId == "x3s_platform" || prof.platformId == "cherry3566_platform" ||
               prof.platformId == "cherry3326_platform") {
        // X3S / X3 strip mode (800x254 centered inside 800x480 Weston fullscreen surface)
        if (youdaoStockDefaults) {
            prof.hal.homeKeyCodes = {102, 115};
            prof.hal.penTipKeyCodes = {134, 183, 184};
        }
        if (prof.screenWidth == 800 && prof.screenHeight == 254 && prof.surfaceHeight == 0) {
            if (prof.yOffset == 0) prof.yOffset = 113;
            prof.surfaceWidth = 800;
            prof.surfaceHeight = 480;
        }
        prof.desktopFallbackPlatforms = {
            prof.platformId, "cherry3326_platform", "x3s_platform", "cherry3566_platform",
            "almond_platform", "coco_platform", "apollo_platform"
        };
        prof.iconFallbackKeys = {
            prof.platformId, prof.theme, "cherry3326_platform", "theme-cherry",
            "x3s_platform", "theme-x3s", "cherry3566_platform", "theme-cherry3566",
            "almond_platform", "theme-almond", "coco_platform", "theme-coco", "default"
        };
    } else if (prof.platformId == "melon_platform" || prof.platformId == "melon_pro_platform" ||
               prof.platformId == "olive_platform") {
#if defined(__aarch64__)
        prof.defaultFontFamily = "HarmonyOS Sans SC";
        prof.hal.alsaCard = 1;
        prof.hal.alsaVolumeControl = "Master";
        prof.hal.alsaFallbackControl = "Master";
        prof.hal.volumeCurve = VolumeCurveKind::LinearPercent;
        prof.quirks.westonHandlesSpinRotation = true;
#if defined(OF_DISPLAY_WAYLAND)
        if (prof.screenWidth == 960 && prof.screenHeight == 266 && prof.surfaceHeight == 0) {
            if (prof.yOffset == 0) prof.yOffset = 107;
            prof.surfaceWidth = 960;
            prof.surfaceHeight = 480;
        }
#endif
#endif
        prof.desktopFallbackPlatforms = {
            prof.platformId, "olive_platform", "melon_pro_platform", "melon_platform",
            "popcorn_platform", "coco_platform", "almond_platform", "x3s_platform", "apollo_platform"
        };
        prof.iconFallbackKeys = {
            prof.platformId, prof.theme, "olive_platform", "theme-olive",
            "melon_pro_platform", "theme-melon-pro", "melon_platform", "theme-melon",
            "popcorn_platform", "theme-popcorn", "coco_platform", "theme-coco",
            "almond_platform", "theme-almond", "x3s_platform", "theme-x3s", "default"
        };
    } else if (prof.platformId == "popcorn_platform" || prof.platformId == "y02_1_platform" ||
               prof.platformId == "orange_platform") {
        prof.defaultFontFamily = "HarmonyOS Sans SC";
        prof.desktopFallbackPlatforms = {
            prof.platformId, "orange_platform", "popcorn_platform", "y02_1_platform",
            "coco_platform", "almond_platform", "x3s_platform"
        };
        prof.iconFallbackKeys = {
            prof.platformId, prof.theme, "orange_platform", "theme-orange",
            "popcorn_platform", "theme-popcorn", "y02_1_platform", "theme-y02-1",
            "coco_platform", "theme-coco", "almond_platform", "x3s_platform", "default"
        };
    }

    // 3. Apply board-level device_profile.json
    const StockCfgFacts *cfgFactsForProfile = hasExplicitProfile ? nullptr : &cfgFacts;
    if (!boardProfileJsonText.empty()) {
        applyDeviceProfileJsonText(boardProfileJsonText, prof, cfgFactsForProfile);
        prof.resolutionTrace.push_back("board_json:" + prof.boardId + ":" + prof.platformId);
    }

    // 4. Apply explicit CLI --profile or OPENFALCON_PROFILE override
    if (!explicitProfileJsonText.empty()) {
        applyDeviceProfileJsonText(explicitProfileJsonText, prof, cfgFactsForProfile);
        prof.resolutionTrace.push_back("explicit_json:" + prof.boardId + ":" + prof.platformId);
    }
    if (prof.memory.maxIdleBackgroundApps <= 0) {
        prof.protectedResidentAppIds.clear();
    }

    // 5. Apply runtime CLI/environment overrides (for Host simulation & windowed debugging)
    if (stripOverride == 0) {
        prof.stripMode = false;
    } else if (stripOverride == 1) {
        prof.stripMode = true;
    }
    if (applyEnvAndShellPrefs) {
        if (!envCfg.screenWidthOverride.empty()) {
            int w = std::atoi(envCfg.screenWidthOverride.c_str());
            if (w >= 200 && w <= 3840 && w != prof.screenWidth) {
                prof.screenWidth = w;
                prof.xOffset = 0;
                prof.surfaceWidth = 0;
                prof.resolutionTrace.push_back("env:OPENFALCON_SCREEN_WIDTH=" + std::to_string(w));
            }
        }
        if (!envCfg.screenHeightOverride.empty()) {
            int h = std::atoi(envCfg.screenHeightOverride.c_str());
            if (h >= 100 && h <= 2160 && h != prof.screenHeight) {
                prof.screenHeight = h;
                prof.yOffset = 0;
                prof.surfaceHeight = 0;
                prof.resolutionTrace.push_back("env:OPENFALCON_SCREEN_HEIGHT=" + std::to_string(h));
            }
        }
        if (!envCfg.platformIdOverride.empty()) {
            prof.platformId = envCfg.platformIdOverride;
            prof.theme = deriveThemeFromPlatformId(prof.platformId);
            prof.resolutionTrace.push_back("env:OPENFALCON_PLATFORM_ID=" + prof.platformId);
        }
    }

    if (prof.theme.empty()) {
        prof.theme = deriveThemeFromPlatformId(prof.platformId);
    }
    const int minSurfW = prof.screenWidth + (prof.xOffset > 0 ? prof.xOffset * 2 : 0);
    prof.surfaceWidth = (prof.surfaceWidth >= minSurfW) ? prof.surfaceWidth : minSurfW;
    if (prof.stripMode) {
        if (prof.yOffset > 0) {
            const int minStripH = prof.screenHeight + prof.yOffset;
            const int symStripH = prof.screenHeight + prof.yOffset * 2;
            prof.surfaceHeight = (prof.surfaceHeight >= minStripH) ? prof.surfaceHeight : symStripH;
        } else {
            prof.surfaceHeight = (prof.surfaceHeight >= prof.screenHeight) ? prof.surfaceHeight : prof.screenHeight;
        }
    } else {
        prof.surfaceHeight = prof.screenHeight;
    }

    if (applyEnvAndShellPrefs) {
        ShellPreferences prefs = loadShellPrefs(prof);
        if (!fileExists(shellPrefsPath(prof))) {
            if (!prof.defaultHomeAppId.empty() &&
                prof.defaultHomeAppId != "openpen-home" &&
                prof.defaultHomeAppId != prof.stockHomeAppId) {
                prefs.selectedHomeAppId = prof.defaultHomeAppId;
            }
            if (!prof.topPanelAppId.empty() &&
                prof.topPanelAppId != "openfalcon-sysui" &&
                prof.topPanelAppId != prof.stockTopPanelAppId) {
                prefs.selectedSysUiAppId = prof.topPanelAppId;
            }
        }
        applyShellPrefsToProfile(prof, prefs);
        setActiveDeviceProfile(prof);
    }
    return prof;
}

} // namespace

RuntimePlatformProfile evaluatePlatformProfileForTest(const ProfileDetectTestInputs &in) {
    return resolvePlatformProfileCore(
        in.stripModeFlag,
        in.stripOverride,
        in.simulateYoudaoStockDefaults,
        in.memTotalKb,
        in.stockCfgJsonText,
        in.sku,
        &in.dtModel,
        in.boardProfileJsonText,
        in.explicitProfileJsonText,
        !in.explicitProfileJsonText.empty(),
        /*applyEnvAndShellPrefs=*/false);
}

RuntimePlatformProfile detectPlatformProfile(bool stripModeFlag,
                                             const std::string &explicitProfilePath,
                                             int stripOverride) {
#if defined(OF_PLATFORM_YOUDAO_STOCK)
    const bool youdaoStockDefaults = true;
#else
    const bool youdaoStockDefaults = false;
#endif
    const size_t memTotalKb = detectSystemMemTotalKb();
    std::string cfgTxt;
    if (fileExists(kStockCfgPath)) {
        cfgTxt = readWholeFile(kStockCfgPath);
    }
    std::string sku = detail::readVendorStorageString(detail::kVendorSkuId);
    if (sku.empty()) sku = detail::readSysConfigValue("sku");

    std::string boardProfileTxt;
    const std::string rootDevProfile = resolveOpenFalconRootDir() + "/device_profile.json";
    if (fileExists(kDefaultDeviceProfilePath)) {
        boardProfileTxt = readWholeFile(kDefaultDeviceProfilePath);
    } else if (fileExists(rootDevProfile)) {
        boardProfileTxt = readWholeFile(rootDevProfile);
    } else if (fileExists("/userdisk/openfalcon/device_profile.json")) {
        boardProfileTxt = readWholeFile("/userdisk/openfalcon/device_profile.json");
    }

    std::string overridePath = explicitProfilePath;
    if (overridePath.empty()) {
        overridePath = readRuntimeEnvSnapshot().profilePath;
    }
    std::string explicitTxt;
    if (!overridePath.empty()) {
        explicitTxt = readWholeFile(overridePath);
        if (explicitTxt.empty()) {
            fprintf(stderr, "[OpenFalcon] Warning: failed loading profile '%s'\n", overridePath.c_str());
        }
    }

    return resolvePlatformProfileCore(
        stripModeFlag,
        stripOverride,
        youdaoStockDefaults,
        memTotalKb,
        cfgTxt,
        sku,
        nullptr,
        boardProfileTxt,
        explicitTxt,
        !explicitProfilePath.empty(),
        /*applyEnvAndShellPrefs=*/true);
}

std::string shellPrefsPath(const RuntimePlatformProfile &prof) {
    const std::string root = resolveOpenFalconRootDir();
    if (root != "/tmp/openfalcon") {
        const size_t sl = root.rfind('/');
        const std::string parent = (sl != std::string::npos && sl > 0) ? root.substr(0, sl) : std::string("/");
        if (dirExists(root) || ::access(parent.c_str(), W_OK) == 0) {
            return root + "/shell_prefs.json";
        }
    }
    std::string base = prof.storage.tempDir.empty() ? std::string("/tmp") : prof.storage.tempDir;
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    return base + "/openfalcon_shell_prefs.json";
}

ShellPreferences loadShellPrefs(const RuntimePlatformProfile &prof) {
    ShellPreferences prefs;
    std::string txt = readWholeFile(shellPrefsPath(prof));
    if (txt.empty()) return prefs;
    std::string err;
    JQuick::Json j = JQuick::Json::parse(txt, err);
    if (err.empty() && j.is_object()) {
        if (j["shellMode"].is_string()) {
            const std::string m = j["shellMode"].string_value();
            prefs.shellMode = (m == "stock") ? "stock" : "openfalcon";
        }
        if (j["selectedHomeAppId"].is_string() && !j["selectedHomeAppId"].string_value().empty()) {
            prefs.selectedHomeAppId = j["selectedHomeAppId"].string_value();
        }
        if (j["selectedSysUiAppId"].is_string() && !j["selectedSysUiAppId"].string_value().empty()) {
            prefs.selectedSysUiAppId = j["selectedSysUiAppId"].string_value();
        }
        if (j["touchMode"].is_string()) {
            const std::string tm = j["touchMode"].string_value();
            prefs.touchMode = (tm == "standard" || tm == "game") ? tm : "auto";
        }
        if (j["pinnedApps"].is_array()) {
            for (const auto &it : j["pinnedApps"].array_items()) {
                if (!it.is_string()) continue;
                const std::string id = it.string_value();
                if (id.empty()) continue;
                if (std::find(prefs.pinnedApps.begin(), prefs.pinnedApps.end(), id) == prefs.pinnedApps.end()) {
                    prefs.pinnedApps.push_back(id);
                    if (prefs.pinnedApps.size() >= 16) break;
                }
            }
        }
    }
    return prefs;
}

static std::string jsonEscapeShellField(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

bool saveShellPrefs(const ShellPreferences &prefs, const RuntimePlatformProfile &prof) {
    ShellPreferences norm;
    norm.shellMode = (prefs.shellMode == "stock") ? "stock" : "openfalcon";
    norm.selectedHomeAppId = prefs.selectedHomeAppId.empty() ? std::string("openpen-home") : prefs.selectedHomeAppId;
    norm.selectedSysUiAppId = prefs.selectedSysUiAppId.empty() ? std::string("openfalcon-sysui") : prefs.selectedSysUiAppId;
    norm.touchMode = (prefs.touchMode == "standard" || prefs.touchMode == "game") ? prefs.touchMode : std::string("auto");
    for (const auto &id : prefs.pinnedApps) {
        if (id.empty()) continue;
        if (std::find(norm.pinnedApps.begin(), norm.pinnedApps.end(), id) == norm.pinnedApps.end()) {
            norm.pinnedApps.push_back(id);
            if (norm.pinnedApps.size() >= 16) break;
        }
    }
    std::string pinnedJson = "[";
    for (size_t i = 0; i < norm.pinnedApps.size(); ++i) {
        if (i > 0) pinnedJson += ", ";
        pinnedJson += "\"" + jsonEscapeShellField(norm.pinnedApps[i]) + "\"";
    }
    pinnedJson += "]";

    const std::string path = shellPrefsPath(prof);
    size_t sl = path.rfind('/');
    if (sl != std::string::npos) {
        mkdir(path.substr(0, sl).c_str(), 0755);
    }
    const std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    std::string payload =
        "{\n"
        "  \"shellMode\": \"" + jsonEscapeShellField(norm.shellMode) + "\",\n"
        "  \"selectedHomeAppId\": \"" + jsonEscapeShellField(norm.selectedHomeAppId) + "\",\n"
        "  \"selectedSysUiAppId\": \"" + jsonEscapeShellField(norm.selectedSysUiAppId) + "\",\n"
        "  \"touchMode\": \"" + jsonEscapeShellField(norm.touchMode) + "\",\n"
        "  \"pinnedApps\": " + pinnedJson + "\n"
        "}\n";
    size_t wr = std::fwrite(payload.data(), 1, payload.size(), fp);
    std::fflush(fp);
    fsync(fileno(fp));
    std::fclose(fp);
    if (wr != payload.size()) {
        unlink(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

void applyShellPrefsToProfile(RuntimePlatformProfile &prof, const ShellPreferences &prefs) {
    const std::string customHome =
        prefs.selectedHomeAppId.empty() ? std::string("openpen-home") : prefs.selectedHomeAppId;
    const std::string customSysUi =
        prefs.selectedSysUiAppId.empty() ? std::string("openfalcon-sysui") : prefs.selectedSysUiAppId;
    if (prefs.shellMode == "stock" && !prof.stockHomeAppId.empty()) {
        prof.defaultHomeAppId = prof.stockHomeAppId;
        if (prof.quirks.useStockFalconSidecar) {
            prof.topPanelAppId = customSysUi;
        } else if (!prof.stockTopPanelAppId.empty()) {
            prof.topPanelAppId = prof.stockTopPanelAppId;
        } else {
            prof.topPanelAppId = customSysUi;
        }
    } else {
        prof.defaultHomeAppId = customHome;
        prof.topPanelAppId = customSysUi;
    }
    if (prof.memory.maxIdleBackgroundApps > 0) {
        auto addProtected = [&](const std::string &id) {
            if (!id.empty() &&
                std::find(prof.protectedResidentAppIds.begin(),
                          prof.protectedResidentAppIds.end(), id) == prof.protectedResidentAppIds.end()) {
                prof.protectedResidentAppIds.push_back(id);
            }
        };
        addProtected(customHome);
        addProtected(customSysUi);
        addProtected(prof.topPanelAppId);
        addProtected(prof.stockTopPanelAppId);
        addProtected("openfalcon-sysui");
    }
}

std::string loadShellModePref(const RuntimePlatformProfile &prof) {
    return loadShellPrefs(prof).shellMode;
}

bool saveShellModePref(const std::string &mode, const RuntimePlatformProfile &prof) {
    ShellPreferences prefs = loadShellPrefs(prof);
    prefs.shellMode = (mode == "stock") ? "stock" : "openfalcon";
    return saveShellPrefs(prefs, prof);
}

void applyShellModeToProfile(RuntimePlatformProfile &prof, const std::string &mode) {
    ShellPreferences prefs = loadShellPrefs(prof);
    prefs.shellMode = (mode == "stock") ? "stock" : "openfalcon";
    applyShellPrefsToProfile(prof, prefs);
}

std::string loadTouchModePref(const RuntimePlatformProfile &prof) {
    return loadShellPrefs(prof).touchMode;
}

bool saveTouchModePref(const std::string &mode, const RuntimePlatformProfile &prof) {
    ShellPreferences prefs = loadShellPrefs(prof);
    prefs.touchMode = (mode == "standard" || mode == "game") ? mode : "auto";
    return saveShellPrefs(prefs, prof);
}

bool EdgeGestureRecognizer::onTouch(const RuntimePlatformProfile &profile,
                                    WlCairoWindow *window,
                                    TouchPhase phase,
                                    float lx,
                                    float ly,
                                    int64_t eventTimeMs,
                                    const std::string &currentAppId,
                                    const std::string &homeAppId,
                                    DomBridge *dom,
                                    const PlatformHostCallbacks &hostCbs,
                                    bool allowLeftSwipeBack,
                                    bool immersiveMode) {
    if ((!profile.quirks.enableStockEdgeGestures && profile.topPanelAppId.empty()) || !window) return false;
    const std::string &panelId = profile.topPanelAppId;
    const bool effectiveImmersive = immersiveMode || (dom && dom->isImmersiveMode());

    if (phase == TouchPhase::Down) {
        mKind = Kind::None;
        mConsumed = false;
        mDownX = mLastX = lx;
        mDownY = mLastY = ly;
        mVelY = 0.0f;
        mDownMs = mLastSampleMs = eventTimeMs;

        const float vw = static_cast<float>(window->logicalWidth());
        const float vh = static_cast<float>(window->logicalHeight());
        const float xCornerMargin = std::max(44.0f, vw * 0.05f);

        const bool onTopPanelOverlay =
            !panelId.empty() && currentAppId == panelId &&
            (!dom || dom->activePageName().empty() ||
             (dom->activePageName() != "tasks" && dom->activePageName() != "settings"));

        if (onTopPanelOverlay && ly >= vh - 30.0f &&
            lx >= xCornerMargin && lx <= vw - xCornerMargin) {
            mKind = Kind::BottomClosePanel;
        } else if (!panelId.empty() && currentAppId != panelId) {
            const float topBandH = effectiveImmersive ? 9.0f : 26.0f;
            const float topMinX = effectiveImmersive ? (vw * 0.38f) : xCornerMargin;
            const float topMaxX = effectiveImmersive ? (vw * 0.62f) : (vw - xCornerMargin);
            if (ly <= topBandH && lx >= topMinX && lx <= topMaxX) {
                mKind = Kind::TopOpenPanel;
            } else if (!effectiveImmersive && allowLeftSwipeBack && lx <= 22.0f && currentAppId != homeAppId &&
                       !onTopPanelOverlay &&
                       (!dom || !dom->canHorizontalScrollRightAt(lx, ly))) {
                mKind = Kind::LeftSwipeBack;
            }
        } else if (!effectiveImmersive && allowLeftSwipeBack && lx <= 22.0f && currentAppId != homeAppId &&
                   !onTopPanelOverlay &&
                   (!dom || !dom->canHorizontalScrollRightAt(lx, ly))) {
            mKind = Kind::LeftSwipeBack;
        }
        return false; // Never block TouchPhase::Down so edge buttons remain 1-tap clickable
    }

    if (eventTimeMs > mLastSampleMs) {
        const float dtSec = static_cast<float>(eventTimeMs - mLastSampleMs) * 0.001f;
        if (dtSec >= 0.002f && dtSec <= 0.25f) {
            const float instVy = std::clamp((ly - mLastY) / dtSec, -6000.0f, 6000.0f);
            mVelY = (std::fabs(mVelY) < 1.0f) ? instVy : (mVelY * 0.45f + instVy * 0.55f);
        }
        mLastSampleMs = eventTimeMs;
    }

    if (phase == TouchPhase::Cancel || phase == TouchPhase::Up) {
        bool wasConsumed = mConsumed;
        Kind prevKind = mKind;
        mKind = Kind::None;
        mConsumed = false;
        if (wasConsumed && (prevKind == Kind::TopOpenPanel || prevKind == Kind::BottomClosePanel)) {
            if (hostCbs.onPanelPullRelease) {
                hostCbs.onPanelPullRelease(prevKind == Kind::TopOpenPanel, ly, mVelY,
                                           phase == TouchPhase::Cancel, eventTimeMs);
            }
        }
        mVelY = 0.0f;
        return wasConsumed;
    }

    if (mConsumed) {
        mLastX = lx;
        mLastY = ly;
        if ((mKind == Kind::TopOpenPanel || mKind == Kind::BottomClosePanel) && hostCbs.onPanelPullMove) {
            hostCbs.onPanelPullMove(mKind == Kind::TopOpenPanel, ly, eventTimeMs);
        }
        return true;
    }
    if (mKind == Kind::None) return false;
    if (eventTimeMs - mDownMs > 1200 || (dom && dom->isDraggingSeekbar())) {
        mKind = Kind::None;
        return false;
    }

    const float dx = lx - mDownX;
    const float dy = ly - mDownY;
    const float adx = std::fabs(dx);
    const float ady = std::fabs(dy);

    if (mKind == Kind::LeftSwipeBack) {
        if (lx < mLastX - 3.5f || (ady > 18.0f && ady > adx)) {
            mKind = Kind::None;
            return false;
        }
        if (dx >= 40.0f && dx > ady * 1.7f && (!dom || !dom->isDraggingHorizontalScroller())) {
            mConsumed = true;
            if (dom) dom->onTouch(TouchPhase::Cancel, lx, ly, eventTimeMs);
            if (hostCbs.navigateBack) hostCbs.navigateBack();
            return true;
        }
    } else if (mKind == Kind::TopOpenPanel) {
        if (ly < mLastY - 3.5f || (adx > 18.0f && adx > ady)) {
            mKind = Kind::None;
            return false;
        }
        const float topPullThresh = effectiveImmersive ? 36.0f : 12.0f;
        const float topSlopeRatio = effectiveImmersive ? 1.6f : 1.25f;
        if (dy >= topPullThresh && dy > adx * topSlopeRatio && !panelId.empty()) {
            mConsumed = true;
            mLastX = lx;
            mLastY = ly;
            if (dom) dom->onTouch(TouchPhase::Cancel, lx, ly, eventTimeMs);
            if (hostCbs.onPanelPullMove) {
                hostCbs.onPanelPullMove(/*pullingToShow=*/true, ly, eventTimeMs);
            } else if (hostCbs.launchApp) {
                hostCbs.launchApp(panelId, "index");
            }
            return true;
        }
    } else if (mKind == Kind::BottomClosePanel) {
        if (ly > mLastY + 3.5f || (adx > 20.0f && adx > ady)) {
            mKind = Kind::None;
            return false;
        }
        if (-dy >= 14.0f && -dy > adx * 1.25f) {
            mConsumed = true;
            mLastX = lx;
            mLastY = ly;
            if (dom) dom->onTouch(TouchPhase::Cancel, lx, ly, eventTimeMs);
            if (hostCbs.onPanelPullMove) {
                hostCbs.onPanelPullMove(/*pullingToShow=*/false, ly, eventTimeMs);
            } else if (hostCbs.navigateBack) {
                hostCbs.navigateBack();
            }
            return true;
        }
    }

    mLastX = lx;
    mLastY = ly;
    return false;
}

} // namespace openfalcon

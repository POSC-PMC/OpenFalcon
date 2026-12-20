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
        qBool("migrateInvertedGripHandOnce", prof.quirks.migrateInvertedGripHandOnce);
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
        if (mem["stockSidecarIdleTimeoutSec"].is_number() && mem["stockSidecarIdleTimeoutSec"].int_value() >= 0) {
            prof.memory.stockSidecarIdleTimeoutSec = mem["stockSidecarIdleTimeoutSec"].int_value();
        }
        if (mem["stockSidecarAbundantMemMB"].is_number() && mem["stockSidecarAbundantMemMB"].int_value() >= 0) {
            prof.memory.stockSidecarAbundantMemMB = mem["stockSidecarAbundantMemMB"].int_value();
        }
        if (mem["stockSidecarPressureMemMB"].is_number() && mem["stockSidecarPressureMemMB"].int_value() >= 0) {
            prof.memory.stockSidecarPressureMemMB = mem["stockSidecarPressureMemMB"].int_value();
        }
        if (mem["stockSidecarCriticalMemMB"].is_number() && mem["stockSidecarCriticalMemMB"].int_value() >= 0) {
            prof.memory.stockSidecarCriticalMemMB = mem["stockSidecarCriticalMemMB"].int_value();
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

void inferModelFromSkuAndScreenForTest(const std::string &sku,
                                       const std::string &dtModel,
                                       RuntimePlatformProfile &prof) {
    inferModelFromSkuAndScreenWithDt(sku, dtModel, prof);
}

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
           ",\"protectedResidentCount\":" + std::to_string(prof.protectedResidentAppIds.size()) +
           ",\"stockSidecarIdleTimeoutSec\":" + std::to_string(prof.memory.stockSidecarIdleTimeoutSec) +
           ",\"stockSidecarAbundantMemMB\":" + std::to_string(prof.memory.stockSidecarAbundantMemMB) +
           ",\"stockSidecarPressureMemMB\":" + std::to_string(prof.memory.stockSidecarPressureMemMB) +
           ",\"stockSidecarCriticalMemMB\":" + std::to_string(prof.memory.stockSidecarCriticalMemMB) + "}";
    out += ",\"quirks\":{\"readOnlyStockFs\":" + std::string(prof.quirks.readOnlyStockFs ? "true" : "false") +
           ",\"useStockFalconSidecar\":" + std::string(prof.quirks.useStockFalconSidecar ? "true" : "false") +
           ",\"westonHandlesSpinRotation\":" + std::string(prof.quirks.westonHandlesSpinRotation ? "true" : "false") +
           ",\"filterSyntheticKeepAwakeTap\":" + std::string(prof.quirks.filterSyntheticKeepAwakeTap ? "true" : "false") +
           ",\"migrateInvertedGripHandOnce\":" + std::string(prof.quirks.migrateInvertedGripHandOnce ? "true" : "false") + "}";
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

} // namespace openfalcon

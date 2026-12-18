// SPDX-License-Identifier: MIT
#include "openfalcon/pkg_manager.h"
#include "jquick/jquick_json.h"
#include "openfalcon/device_identity.h"
#include "openfalcon/intent_broker.h"
#include "openfalcon/platform_config.h"

#include <zlib.h>

#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace openfalcon {

namespace {

const char *kUserPkgRoot = "/userdisk/miniapp/data/mini_app/pkg";
const char *kUserDataRoot = "/userdisk/miniapp/data/mini_app/data";
const char *kUserPackagesJson = "/userdisk/miniapp/data/mini_app/pkg/packages.json";
const char *kSysPackagesJson = "/etc/miniapp/resources/local_packages.json";
const char *kSysCfgJson = "/etc/miniapp/resources/cfg.json";

void mkdirp(const std::string &dir) {
    std::string cur;
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    if (!cur.empty()) mkdir(cur.c_str(), 0755);
}

void rmrf(const std::string &path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        DIR *d = opendir(path.c_str());
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != nullptr) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
                rmrf(path + "/" + ent->d_name);
            }
            closedir(d);
        }
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

std::string readFileText(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool writeFileAtomic(const std::string &path, const std::string &content) {
    size_t slash = path.rfind('/');
    if (slash != std::string::npos) mkdirp(path.substr(0, slash));
    std::string tmp = path + ".tmp";
    FILE *fp = fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    size_t wr = fwrite(content.data(), 1, content.size(), fp);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    if (wr != content.size()) {
        unlink(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}

uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool isSafeRelativePath(const std::string &rel) {
    if (rel.empty() || rel[0] == '/') return false;
    if (rel.find("..") != std::string::npos) return false;
    return true;
}

std::string jsPropStr(JSContext *ctx, JSValueConst obj, const char *key, const std::string &def = "") {
    if (!JS_IsObject(obj)) return def;
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    std::string out = def;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) { out = s; JS_FreeCString(ctx, s); }
    }
    JS_FreeValue(ctx, v);
    return out;
}

bool evaluateDesktopVisibility(JSContext *ctx, JSValueConst propsObj) {
    if (!JS_IsObject(propsObj)) return true;
    JSValue addDesk = JS_GetPropertyStr(ctx, propsObj, "addDesktop");
    bool vis = true;
    if (JS_IsBool(addDesk)) {
        vis = JS_ToBool(ctx, addDesk) != 0;
    } else if (JS_IsObject(addDesk)) {
        const auto &prof = activeDeviceProfile();
        std::string activePlat = prof.platformId;
        std::string envPlat;
        if (JQuick::getEnv(envPlat) == 0 && !envPlat.empty()) {
            activePlat = envPlat;
        }
        JSValue pv = JS_GetPropertyStr(ctx, addDesk, activePlat.c_str());
        if (JS_IsBool(pv)) {
            vis = JS_ToBool(ctx, pv) != 0;
        } else {
            for (const auto &fbPlat : prof.desktopFallbackPlatforms) {
                if (fbPlat.empty() || fbPlat == activePlat) continue;
                JSValue fbv = JS_GetPropertyStr(ctx, addDesk, fbPlat.c_str());
                if (JS_IsBool(fbv)) {
                    vis = JS_ToBool(ctx, fbv) != 0;
                    JS_FreeValue(ctx, fbv);
                    break;
                }
                JS_FreeValue(ctx, fbv);
            }
        }
        JS_FreeValue(ctx, pv);
    }
    JS_FreeValue(ctx, addDesk);
    return vis;
}

void extractBootupAliases(JSContext *ctx, JSValueConst propsObj, std::vector<std::string> &out) {
    if (!JS_IsObject(propsObj)) return;
    JSValue bootup = JS_GetPropertyStr(ctx, propsObj, "Bootup");
    if (JS_IsArray(ctx, bootup)) {
        uint32_t blen = 0;
        JSValue lv = JS_GetPropertyStr(ctx, bootup, "length");
        JS_ToUint32(ctx, &blen, lv);
        JS_FreeValue(ctx, lv);
        for (uint32_t j = 0; j < blen; ++j) {
            JSValue bv = JS_GetPropertyUint32(ctx, bootup, j);
            if (JS_IsString(bv)) {
                const char *s = JS_ToCString(ctx, bv);
                if (s && s[0]) out.emplace_back(s);
                if (s) JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, bv);
        }
    }
    JS_FreeValue(ctx, bootup);
}

std::string stripTrailingSlashes(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

std::string locateUnpackedPkgDir(const std::string &appId, const std::string &hintDir, int slotBPref = -1) {
    struct stat st{};
    auto isDir = [&](const std::string &p) -> bool {
        return !p.empty() && stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    };
    auto hasAppEntry = [&](const std::string &d) -> bool {
        if (!isDir(d)) return false;
        if (stat((d + "/app.js.bin").c_str(), &st) == 0 ||
            stat((d + "/app.js").c_str(), &st) == 0) {
            return true;
        }
        if (stat((d + "/manifest.json").c_str(), &st) == 0) {
            AppOpenFalconManifest ofm = parseAppOpenFalconManifest(d);
            if (!ofm.entry.empty()) {
                return stat((d + "/" + ofm.entry).c_str(), &st) == 0 ||
                       stat((d + "/" + ofm.entry + ".bin").c_str(), &st) == 0;
            }
        }
        return false;
    };
    const char *const kSubOrderDefault[3] = {"", "/b", "/a"};
    const char *const kSubOrderB[3] = {"/b", "/a", ""};
    const char *const kSubOrderA[3] = {"/a", "/b", ""};
    const char *const *subOrder = (slotBPref == 1) ? kSubOrderB
                                : (slotBPref == 0) ? kSubOrderA
                                                   : kSubOrderDefault;

    std::string cleanHint = stripTrailingSlashes(hintDir);
    if (isDir(cleanHint)) {
        for (int si = 0; si < 3; ++si) {
            std::string cand = cleanHint + subOrder[si];
            if (hasAppEntry(cand)) return cand;
        }
    }
    if (!appId.empty()) {
        const auto &roots = activeDeviceProfile().storage.packageSearchRoots;
        if (!roots.empty()) {
            for (const auto &rawRoot : roots) {
                std::string root = stripTrailingSlashes(rawRoot);
                if (root.empty()) continue;
                std::string appBase = root + "/" + appId;
                if (!isDir(appBase)) continue;
                for (int si = 0; si < 3; ++si) {
                    std::string cand = appBase + subOrder[si];
                    if (hasAppEntry(cand)) return cand;
                }
            }
        } else {
            std::string appBase = std::string(kUserPkgRoot) + "/" + appId;
            if (isDir(appBase)) {
                for (int si = 0; si < 3; ++si) {
                    std::string cand = appBase + subOrder[si];
                    if (hasAppEntry(cand)) return cand;
                }
            }
        }
        std::string tmpDir = stripTrailingSlashes(activeDeviceProfile().storage.tempDir);
        if (!tmpDir.empty()) {
            std::string presetTmp = tmpDir + "/openfalcon-preset/" + appId;
            if (hasAppEntry(presetTmp)) return presetTmp;
        }
    }
    return {};
}

std::string resolvePreferredIcon(JSContext *ctx, JSValueConst propsObj,
                                 const std::string &pkgDir, const std::string &defaultIcon) {
    if (JS_IsObject(propsObj)) {
        JSValue icons = JS_GetPropertyStr(ctx, propsObj, "Icons");
        if (JS_IsObject(icons)) {
            const auto &prof = activeDeviceProfile();
            std::string activePlat = prof.platformId;
            JQuick::getEnv(activePlat);
            std::vector<std::string> candidates = {activePlat, prof.theme};
            for (const auto &fb : prof.iconFallbackKeys) {
                if (!fb.empty()) candidates.push_back(fb);
            }
            for (const auto &k : candidates) {
                if (k.empty()) continue;
                std::string cand = jsPropStr(ctx, icons, k.c_str());
                if (!cand.empty()) {
                    std::string full = (cand[0] == '/') ? cand : (pkgDir + "/" + cand);
                    struct stat st{};
                    if (stat(full.c_str(), &st) == 0) {
                        JS_FreeValue(ctx, icons);
                        return full;
                    }
                }
            }
        }
        JS_FreeValue(ctx, icons);
    }
    if (!defaultIcon.empty()) {
        std::string full = (defaultIcon[0] == '/') ? defaultIcon : (pkgDir + "/" + defaultIcon);
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) return full;
    }
    for (const char *fb : {"icon.png", "app_icon.png", "assets/icons/pstore.png", "assets/icon.png"}) {
        std::string full = pkgDir + "/" + fb;
        struct stat st{};
        if (stat(full.c_str(), &st) == 0) return full;
    }
    return {};
}

std::string ensureTrailingSlash(std::string p) {
    if (!p.empty() && p.back() != '/') p.push_back('/');
    return p;
}

std::string basenameOfPath(const std::string &p) {
    size_t sl = p.rfind('/');
    return (sl == std::string::npos) ? p : p.substr(sl + 1);
}

std::set<std::string> loadSystemPresetAppIds(JSContext *ctx) {
    std::set<std::string> ids;
    std::set<std::string> explicitNonSystemIds;
    std::vector<std::string> presetFiles = {
        "/etc/miniapp/resources/local_packages.json",
        "/etc/miniapp/resources/local_packages_thirdparty.json",
        "/etc/miniapp/resources/local_packages_secondary.json",
        "/oem/YoudaoDictPen/output/resources/local_packages.json",
        "/oem/secondary/etc/miniapp/resources/local_packages.json",
    };
    const auto &prof = activeDeviceProfile();
    for (const auto &reg : prof.storage.packageRegistryFiles) {
        std::string base = basenameOfPath(reg);
        if (base.find("local_packages") != std::string::npos) {
            presetFiles.push_back(reg);
        }
    }
    if (ctx) {
        for (const std::string &path : presetFiles) {
            std::string txt = readFileText(path);
            if (txt.empty()) continue;
            JSValue root = JS_ParseJSON(ctx, txt.c_str(), txt.size(), path.c_str());
            if (JS_IsObject(root)) {
                JSValue arr = JS_GetPropertyStr(ctx, root, "PackageList");
                if (!JS_IsArray(ctx, arr)) {
                    JS_FreeValue(ctx, arr);
                    arr = JS_GetPropertyStr(ctx, root, "packages");
                }
                if (JS_IsArray(ctx, arr)) {
                    uint32_t len = 0;
                    JSValue lv = JS_GetPropertyStr(ctx, arr, "length");
                    JS_ToUint32(ctx, &len, lv);
                    JS_FreeValue(ctx, lv);
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue item = JS_GetPropertyUint32(ctx, arr, i);
                        std::string id = jsPropStr(ctx, item, "id");
                        if (id.empty()) id = jsPropStr(ctx, item, "appid");
                        std::string cat = jsPropStr(ctx, item, "category");
                        if (cat.empty()) cat = jsPropStr(ctx, item, "Category");
                        bool sysApp = true;
                        JSValue sa = JS_GetPropertyStr(ctx, item, "SystemApp");
                        if (JS_IsBool(sa)) sysApp = (JS_ToBool(ctx, sa) != 0);
                        JS_FreeValue(ctx, sa);
                        if (!id.empty()) {
                            if (sysApp) {
                                ids.insert(id);
                            } else {
                                explicitNonSystemIds.insert(id);
                            }
                            if (isStockSystemCategory(cat)) {
                                ids.insert(id);
                            }
                        }
                        JS_FreeValue(ctx, item);
                    }
                }
                JS_FreeValue(ctx, arr);
            }
            JS_FreeValue(ctx, root);
        }
    }
    std::vector<std::string> presetDirs = prof.storage.presetPackageDirs;
    presetDirs.push_back("/etc/miniapp/resources/presetpkgs");
    presetDirs.push_back("/oem/secondary/etc/miniapp/resources/presetpkgs");
    presetDirs.push_back("/oem/YoudaoDictPen/output/resources/presetpkgs");
    for (const std::string &pdir : presetDirs) {
        if (pdir.empty()) continue;
        DIR *dp = opendir(pdir.c_str());
        if (!dp) continue;
        struct dirent *de = nullptr;
        while ((de = readdir(dp)) != nullptr) {
            std::string fn = de->d_name;
            if (fn.size() <= 4 || fn.compare(fn.size() - 4, 4, ".amr") != 0) continue;
            std::string stem = fn.substr(0, fn.size() - 4);
            bool allDigits = !stem.empty();
            for (char c : stem) {
                if (c < '0' || c > '9') {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits && !explicitNonSystemIds.count(stem)) {
                ids.insert(stem);
            }
        }
        closedir(dp);
    }
    return ids;
}

bool getJsonBoolOrDefault(JSContext *ctx, JSValueConst obj, const char *key, bool defVal, bool *outHasKey = nullptr) {
    if (!JS_IsObject(obj)) {
        if (outHasKey) *outHasKey = false;
        return defVal;
    }
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    bool res = defVal;
    bool has = false;
    if (JS_IsBool(v)) {
        res = (JS_ToBool(ctx, v) != 0);
        has = true;
    } else if (JS_IsNumber(v)) {
        int32_t iv = 0;
        if (JS_ToInt32(ctx, &iv, v) == 0) {
            res = (iv != 0);
            has = true;
        }
    }
    JS_FreeValue(ctx, v);
    if (outHasKey) *outHasKey = has;
    return res;
}

int32_t getJsonInt32OrDefault(JSContext *ctx, JSValueConst obj, const char *key, int32_t defVal, bool *outHasKey = nullptr) {
    if (!JS_IsObject(obj)) {
        if (outHasKey) *outHasKey = false;
        return defVal;
    }
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    int32_t res = defVal;
    bool has = false;
    if (JS_IsNumber(v) && JS_ToInt32(ctx, &res, v) == 0) {
        has = true;
    }
    JS_FreeValue(ctx, v);
    if (outHasKey) *outHasKey = has;
    return res;
}

std::string jsValueToCompactJson(JSContext *ctx, JSValueConst v) {
    if (!ctx || JS_IsUndefined(v) || JS_IsNull(v)) return {};
    JSValue j = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    std::string out;
    if (JS_IsString(j)) {
        const char *cs = JS_ToCString(ctx, j);
        if (cs) {
            out = cs;
            JS_FreeCString(ctx, cs);
        }
    } else if (JS_IsException(j)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, j);
    return out;
}

bool evalAddDesktopJsonForPlatform(const JQuick::Json &ad, const std::string &platformId, bool defVal = true) {
    if (ad.is_bool()) return ad.bool_value();
    if (ad.is_string()) return ad.string_value() != "false";
    if (ad.is_object()) {
        if (!platformId.empty()) {
            const JQuick::Json &pv = ad[platformId];
            if (pv.is_bool()) return pv.bool_value();
        }
        const auto &prof = activeDeviceProfile();
        for (const auto &fbPlat : prof.desktopFallbackPlatforms) {
            if (fbPlat.empty() || fbPlat == platformId) continue;
            const JQuick::Json &fbv = ad[fbPlat];
            if (fbv.is_bool()) return fbv.bool_value();
        }
    }
    return defVal;
}

struct StoredVisibilityRule {
    bool present = false;
    bool hasOpenFalcon = false;
    bool showOnOpenFalcon = true;
    bool hasStock = false;
    bool showOnStock = true;
    bool hasOrigStock = false;
    bool origStockAddDesktop = true;
};

StoredVisibilityRule readStoredVisibilityRule(const std::string &appId) {
    StoredVisibilityRule rule;
    if (appId.empty()) return rule;
    std::string txt = readFileText(appVisibilityConfigPath());
    if (txt.empty()) return rule;
    std::string err;
    JQuick::Json root = JQuick::Json::parse(txt, err);
    if (!err.empty() || !root.is_object()) return rule;
    const JQuick::Json &apps = root["apps"];
    if (!apps.is_object()) return rule;
    const JQuick::Json &ent = apps[appId];
    if (!ent.is_object()) return rule;
    rule.present = true;
    if (ent["showOnOpenFalcon"].is_bool()) {
        rule.hasOpenFalcon = true;
        rule.showOnOpenFalcon = ent["showOnOpenFalcon"].bool_value();
    }
    if (ent["showOnStock"].is_bool()) {
        rule.hasStock = true;
        rule.showOnStock = ent["showOnStock"].bool_value();
    }
    if (ent["origStockAddDesktop"].is_bool()) {
        rule.hasOrigStock = true;
        rule.origStockAddDesktop = ent["origStockAddDesktop"].bool_value();
    }
    return rule;
}

std::string jsonEscSimple(const std::string &s) {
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
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool writeVisibilityMapFile(const std::map<std::string, StoredVisibilityRule> &rules) {
    std::string out = "{\n  \"version\": 1,\n  \"apps\": {\n";
    bool first = true;
    for (const auto &kv : rules) {
        if (!first) out += ",\n";
        first = false;
        out += "    \"" + jsonEscSimple(kv.first) + "\": { \"showOnOpenFalcon\": ";
        out += (kv.second.showOnOpenFalcon ? "true" : "false");
        out += ", \"showOnStock\": ";
        out += (kv.second.showOnStock ? "true" : "false");
        out += ", \"origStockAddDesktop\": ";
        out += (kv.second.origStockAddDesktop ? "true" : "false");
        out += " }";
    }
    out += "\n  }\n}\n";
    return writeFileAtomic(appVisibilityConfigPath(), out);
}

std::map<std::string, StoredVisibilityRule> loadAllStoredVisibilityRules() {
    std::map<std::string, StoredVisibilityRule> out;
    std::string txt = readFileText(appVisibilityConfigPath());
    if (txt.empty()) return out;
    std::string err;
    JQuick::Json root = JQuick::Json::parse(txt, err);
    if (!err.empty() || !root.is_object()) return out;
    const JQuick::Json &apps = root["apps"];
    if (!apps.is_object()) return out;
    for (const auto &kv : apps.object_items()) {
        if (!kv.second.is_object()) continue;
        StoredVisibilityRule r;
        r.present = true;
        if (kv.second["showOnOpenFalcon"].is_bool()) {
            r.hasOpenFalcon = true;
            r.showOnOpenFalcon = kv.second["showOnOpenFalcon"].bool_value();
        }
        if (kv.second["showOnStock"].is_bool()) {
            r.hasStock = true;
            r.showOnStock = kv.second["showOnStock"].bool_value();
        }
        if (kv.second["origStockAddDesktop"].is_bool()) {
            r.hasOrigStock = true;
            r.origStockAddDesktop = kv.second["origStockAddDesktop"].bool_value();
        }
        out[kv.first] = r;
    }
    return out;
}

} // namespace

bool isSystemNonDesktopCategory(const std::string &category) {
    if (category.empty()) return false;
    return category == "HOME" ||
           category == "TOP_PANEL" ||
           category == "GUIDE" ||
           category == "Youdao_IM" ||
           category == "INPUT_METHOD" ||
           category == "IM_PANEL_DICT";
}

bool isStockSystemCategory(const std::string &category) {
    if (category.empty()) return false;
    return isSystemNonDesktopCategory(category) ||
           category == "DICT_SYSTEM" ||
           category == "SYS_APP" ||
           category == "SYSTEM";
}

bool isBackgroundOrOverlayStockCategory(const std::string &category) {
    if (category.empty()) return false;
    return category == "GUIDE" ||
           category == "IM_PANEL_DICT" ||
           category == "IM_PANEL" ||
           category == "Youdao_IM" ||
           category == "INPUT_METHOD" ||
           category == "PARENTCONTROL" ||
           category == "USER_CENTER" ||
           category == "RECORD_SERVICES" ||
           category == "HOME_MODE";
}

bool isSystemShellOrOverlayAppId(const std::string &appId) {
    if (appId.empty()) return true;
    const auto &prof = activeDeviceProfile();
    const auto prefs = loadShellPrefs(prof);
    if (appId == "openpen-home" || appId == "openfalcon-sysui" ||
        (!prof.defaultHomeAppId.empty() && appId == prof.defaultHomeAppId) ||
        (!prof.topPanelAppId.empty() && appId == prof.topPanelAppId) ||
        (!prefs.selectedHomeAppId.empty() && appId == prefs.selectedHomeAppId) ||
        (!prefs.selectedSysUiAppId.empty() && appId == prefs.selectedSysUiAppId) ||
        (!prof.stockHomeAppId.empty() && appId == prof.stockHomeAppId) ||
        (!prof.stockTopPanelAppId.empty() && appId == prof.stockTopPanelAppId) ||
        appId == "8080222437664451" || appId == "8080222501178405" ||
        appId == "8080282888534774" || appId == "8001666679481944" ||
        appId == "8080272540443923") {
        return true;
    }
    return false;
}

bool isCoreNonOverwritableSystemApp(const std::string &appId,
                                    const std::string &category,
                                    uint32_t flag) {
    if (appId.empty()) return false;
    if (appId == "openpen-home" || appId == "openfalcon-sysui" ||
        appId == "openfalcon-video" ||
        appId == "8080261207849201" ||
        appId == "8080222437664451" || appId == "8080222501178405" ||
        appId == "8080282888534774") {
        return true;
    }
    const auto &prof = activeDeviceProfile();
    const auto prefs = loadShellPrefs(prof);
    if ((!prof.defaultHomeAppId.empty() && appId == prof.defaultHomeAppId) ||
        (!prof.topPanelAppId.empty() && appId == prof.topPanelAppId) ||
        (!prefs.selectedHomeAppId.empty() && appId == prefs.selectedHomeAppId) ||
        (!prefs.selectedSysUiAppId.empty() && appId == prefs.selectedSysUiAppId) ||
        (!prof.stockHomeAppId.empty() && appId == prof.stockHomeAppId) ||
        (!prof.stockTopPanelAppId.empty() && appId == prof.stockTopPanelAppId)) {
        return true;
    }
    if (category == "HOME" || category == "TOP_PANEL" || category == "GUIDE") {
        return true;
    }
    (void)flag;
    return false;
}

std::string appVisibilityConfigPath() {
    const std::string root = resolveOpenFalconRootDir();
    if (root != "/tmp/openfalcon") {
        struct stat st{};
        const size_t sl = root.rfind('/');
        const std::string parent = (sl != std::string::npos && sl > 0) ? root.substr(0, sl) : std::string("/");
        if (stat(root.c_str(), &st) == 0 || ::access(parent.c_str(), W_OK) == 0) {
            return root + "/app_visibility.json";
        }
    }
    std::string tmp = activeDeviceProfile().storage.tempDir;
    if (tmp.empty()) tmp = "/tmp";
    while (tmp.size() > 1 && tmp.back() == '/') tmp.pop_back();
    return tmp + "/openfalcon_app_visibility.json";
}

bool isOpenFalconExclusiveManifest(const std::string &appId,
                                   const std::string &pkgDir,
                                   std::string *outRuntime) {
    if (outRuntime) outRuntime->clear();
    if (appId == "8080261207849201") {
        // OpenFalcon Hub always supports both runtimes
        return false;
    }
    if (pkgDir.empty()) {
        return appId == "org.openpen.starter";
    }
    AppOpenFalconManifest ofm = parseAppOpenFalconManifest(pkgDir);
    if (outRuntime) *outRuntime = ofm.runtime;
    if (!ofm.present) return false;
    if (ofm.isShellProviderRole() || ofm.runtime == "flutter-v1" ||
        ofm.runtime == "native-game-v1" ||
        !ofm.requiresCapabilities.empty() || ofm.minApiLevel > 0) {
        return true;
    }
    return appId == "org.openpen.starter";
}

bool evaluateEffectiveDesktopVisibility(const std::string &appId,
                                        bool stockAddDesktop,
                                        const std::string &pkgDir,
                                        const std::string &shellMode,
                                        const std::string &category) {
    if (isSystemShellOrOverlayAppId(appId) || isSystemNonDesktopCategory(category)) return false;
    if (!pkgDir.empty() && parseAppOpenFalconManifest(pkgDir).isShellProviderRole()) {
        return false;
    }
    const std::string mode = shellMode.empty() ? loadShellModePref() : shellMode;
    StoredVisibilityRule rule = readStoredVisibilityRule(appId);
    if (appId == "8080261207849201") {
        if (mode == "stock") return true;
        return rule.hasOpenFalcon ? rule.showOnOpenFalcon : true;
    }
    const bool isOfExcl = isOpenFalconExclusiveManifest(appId, pkgDir);
    if (mode == "stock") {
        if (rule.hasStock) return rule.showOnStock;
        return isOfExcl ? false : stockAddDesktop;
    }
    if (rule.hasOpenFalcon) return rule.showOnOpenFalcon;
    return isOfExcl ? true : stockAddDesktop;
}

PackageManager::PackageManager() = default;
PackageManager::~PackageManager() = default;

void PackageManager::invalidateCache() {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    mCacheValid = false;
    mVisCacheValid = false;
    mCachedVisApps.clear();
}

std::string PackageManager::registryFilePath() const {
    const auto &prof = activeDeviceProfile();
    for (auto it = prof.storage.packageRegistryFiles.rbegin(); it != prof.storage.packageRegistryFiles.rend(); ++it) {
        if (it->empty()) continue;
        if (it->rfind("/etc/", 0) == 0 || it->rfind("/oem/", 0) == 0) continue;
        struct stat st{};
        if (stat(it->c_str(), &st) == 0) return *it;
    }
    return kUserPackagesJson;
}

bool PackageManager::reload(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    mCacheValid = false;
    mVisCacheValid = false;
    mCachedVisApps.clear();
    ensureDirectoriesAndRegistry(parseCtx);
    (void)listInstalledApps(parseCtx, true);
    return true;
}

bool PackageManager::reloadIfChanged(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    std::string fp = computeRegistryFingerprint();
    if (mCacheValid && fp == mCacheFingerprint) {
        return false;
    }
    return reload(parseCtx);
}

std::string PackageManager::computeRegistryFingerprint() const {
    std::string fp;
    fp.reserve(256);
    auto appendStat = [&](const std::string &p) {
        if (p.empty()) return;
        struct stat st{};
        if (stat(p.c_str(), &st) == 0) {
            char buf[96];
            snprintf(buf, sizeof(buf), ":%lld:%ld:%lld;",
                     static_cast<long long>(st.st_mtime),
                     static_cast<long>(st.st_mtim.tv_nsec),
                     static_cast<long long>(st.st_size));
            fp += p;
            fp += buf;
        } else {
            fp += p;
            fp += ":missing;";
        }
    };
    const auto &prof = activeDeviceProfile();
    fp += prof.platformId;
    fp.push_back('|');
    if (!prof.storage.packageRegistryFiles.empty()) {
        for (const auto &path : prof.storage.packageRegistryFiles) {
            appendStat(path);
        }
    } else {
        appendStat(kSysPackagesJson);
        appendStat(kUserPackagesJson);
    }
    if (!mReadOnlyStockMode) {
        appendStat(kUserPkgRoot);
    }
    appendStat(appVisibilityConfigPath());
    appendStat(shellPrefsPath(prof));
    return fp;
}

bool PackageManager::extractZipArchive(const std::string &zipPath, const std::string &destDir, std::string &outErr) {
    FILE *fp = fopen(zipPath.c_str(), "rb");
    if (!fp) {
        outErr = "Cannot open archive: " + zipPath;
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long fileSize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fileSize < 22 || fileSize > 256L * 1024L * 1024L) {
        fclose(fp);
        outErr = "Invalid archive size";
        return false;
    }

    std::vector<uint8_t> data(static_cast<size_t>(fileSize));
    if (fread(data.data(), 1, data.size(), fp) != data.size()) {
        fclose(fp);
        outErr = "Failed reading archive";
        return false;
    }
    fclose(fp);

    // Locate End of Central Directory (0x06054b50)
    long eocdPos = -1;
    long minSearch = std::max(0L, fileSize - 65558L);
    for (long p = fileSize - 22; p >= minSearch; --p) {
        if (rdLe32(&data[p]) == 0x06054b50u) {
            eocdPos = p;
            break;
        }
    }
    if (eocdPos < 0) {
        outErr = "Not a valid ZIP/.amr archive (missing EOCD)";
        return false;
    }

    uint16_t totalEntries = rdLe16(&data[eocdPos + 10]);
    uint32_t cdSize = rdLe32(&data[eocdPos + 12]);
    uint32_t cdOffset = rdLe32(&data[eocdPos + 16]);
    if (cdOffset > data.size() || cdSize > data.size() - cdOffset) {
        outErr = "Corrupt ZIP central directory";
        return false;
    }

    mkdirp(destDir);
    size_t pos = cdOffset;
    for (uint16_t i = 0; i < totalEntries && data.size() >= 46 && pos <= data.size() - 46; ++i) {
        if (rdLe32(&data[pos]) != 0x02014b50u) {
            outErr = "Corrupt central directory entry";
            return false;
        }
        uint16_t method = rdLe16(&data[pos + 10]);
        uint32_t compSize = rdLe32(&data[pos + 20]);
        uint32_t uncompSize = rdLe32(&data[pos + 24]);
        uint16_t nameLen = rdLe16(&data[pos + 28]);
        uint16_t extraLen = rdLe16(&data[pos + 30]);
        uint16_t commentLen = rdLe16(&data[pos + 32]);
        uint32_t localHdrOff = rdLe32(&data[pos + 42]);

        const size_t entryMetaLen = static_cast<size_t>(nameLen) +
                                    static_cast<size_t>(extraLen) +
                                    static_cast<size_t>(commentLen);
        if (entryMetaLen > data.size() - 46 - pos) break;
        std::string entryName(reinterpret_cast<const char *>(&data[pos + 46]), nameLen);
        pos += 46 + entryMetaLen;

        while (!entryName.empty() && entryName[0] == '/') entryName.erase(0, 1);
        if (entryName.empty() || !isSafeRelativePath(entryName)) continue;

        std::string outPath = destDir + "/" + entryName;
        if (entryName.back() == '/') {
            mkdirp(outPath);
            continue;
        }

        size_t slash = outPath.rfind('/');
        if (slash != std::string::npos) mkdirp(outPath.substr(0, slash));

        if (data.size() < 30 || localHdrOff > data.size() - 30 ||
            rdLe32(&data[localHdrOff]) != 0x04034b50u) {
            outErr = "Corrupt local file header for " + entryName;
            return false;
        }
        uint16_t lfNameLen = rdLe16(&data[localHdrOff + 26]);
        uint16_t lfExtraLen = rdLe16(&data[localHdrOff + 28]);
        const size_t lfVarLen = static_cast<size_t>(lfNameLen) + static_cast<size_t>(lfExtraLen);
        if (lfVarLen > data.size() - 30 - localHdrOff) {
            outErr = "Corrupt local file header lengths for " + entryName;
            return false;
        }
        const size_t payloadOff = static_cast<size_t>(localHdrOff) + 30 + lfVarLen;
        if (compSize > data.size() - payloadOff) {
            outErr = "Truncated entry data for " + entryName;
            return false;
        }
        if (uncompSize > 256u * 1024u * 1024u) {
            outErr = "Entry too large: " + entryName;
            return false;
        }

        std::vector<uint8_t> outBuf(uncompSize);
        if (method == 0) {
            if (compSize != uncompSize) {
                outErr = "Stored size mismatch in " + entryName;
                return false;
            }
            if (uncompSize > 0) memcpy(outBuf.data(), &data[payloadOff], uncompSize);
        } else if (method == 8) {
            z_stream strm{};
            if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
                outErr = "zlib init failed";
                return false;
            }
            strm.next_in = const_cast<Bytef *>(&data[payloadOff]);
            strm.avail_in = compSize;
            strm.next_out = outBuf.data();
            strm.avail_out = uncompSize;
            int zrc = inflate(&strm, Z_FINISH);
            inflateEnd(&strm);
            if (zrc != Z_STREAM_END && !(uncompSize == 0 && zrc == Z_OK)) {
                outErr = "zlib inflate failed on " + entryName;
                return false;
            }
        } else {
            outErr = "Unsupported ZIP compression method " + std::to_string(method);
            return false;
        }

        FILE *ofp = fopen(outPath.c_str(), "wb");
        if (!ofp) {
            outErr = "Cannot write file " + outPath;
            return false;
        }
        if (!outBuf.empty()) fwrite(outBuf.data(), 1, outBuf.size(), ofp);
        fclose(ofp);

        if (entryName.size() > 3 && entryName.substr(entryName.size() - 3) == ".so") {
            chmod(outPath.c_str(), 0755);
        }
    }
    return true;
}

namespace {

void writeLe16(std::vector<uint8_t> &buf, size_t off, uint16_t v) {
    buf[off] = static_cast<uint8_t>(v & 0xffu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

void writeLe32(std::vector<uint8_t> &buf, size_t off, uint32_t v) {
    buf[off] = static_cast<uint8_t>(v & 0xffu);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

struct CollectedPackFile {
    std::string relPath;
    std::string fullPath;
    bool executable = false;
};

void collectPackFilesRecursive(const std::string &rootDir,
                               const std::string &relDir,
                               const std::string &skipAbsOut,
                               std::vector<CollectedPackFile> &out) {
    const std::string curDir = relDir.empty() ? rootDir : (rootDir + "/" + relDir);
    DIR *d = opendir(curDir.c_str());
    if (!d) return;
    struct dirent *ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        std::string rel = relDir.empty() ? std::string(ent->d_name) : (relDir + "/" + ent->d_name);
        std::string full = rootDir + "/" + rel;
        struct stat st{};
        if (lstat(full.c_str(), &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) {
            collectPackFilesRecursive(rootDir, rel, skipAbsOut, out);
        } else if (S_ISREG(st.st_mode)) {
            if (!skipAbsOut.empty()) {
                char resolvedBuf[PATH_MAX];
                if (realpath(full.c_str(), resolvedBuf) != nullptr && skipAbsOut == resolvedBuf) {
                    continue;
                }
                if (full == skipAbsOut) continue;
            }
            bool isExec = (st.st_mode & S_IXUSR) != 0 ||
                          (rel.size() > 3 && rel.compare(rel.size() - 3, 3, ".so") == 0);
            out.push_back(CollectedPackFile{std::move(rel), std::move(full), isExec});
        }
    }
    closedir(d);
}

bool deflateRawBytes(const std::vector<uint8_t> &src, std::vector<uint8_t> &dst) {
    z_stream zs{};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return false;
    }
    uLong bound = deflateBound(&zs, static_cast<uLong>(src.size()));
    dst.resize(static_cast<size_t>(bound));
    zs.next_in = const_cast<Bytef *>(src.data());
    zs.avail_in = static_cast<uInt>(src.size());
    zs.next_out = dst.data();
    zs.avail_out = static_cast<uInt>(dst.size());
    int rc = deflate(&zs, Z_FINISH);
    size_t outLen = static_cast<size_t>(zs.total_out);
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        dst.clear();
        return false;
    }
    dst.resize(outLen);
    return true;
}

} // namespace

bool PackageManager::packDirectoryToZip(const std::string &srcDir,
                                        const std::string &outZipPath,
                                        int &outFileCount,
                                        size_t &outByteSize,
                                        std::string &outErr) {
    outFileCount = 0;
    outByteSize = 0;
    struct stat srcSt{};
    if (srcDir.empty() || stat(srcDir.c_str(), &srcSt) != 0 || !S_ISDIR(srcSt.st_mode)) {
        outErr = "Source directory does not exist: " + srcDir;
        return false;
    }
    if (outZipPath.empty()) {
        outErr = "Empty output ZIP path";
        return false;
    }

    std::string cleanSrc = stripTrailingSlashes(srcDir);
    std::string absOut = outZipPath;
    {
        size_t sl = outZipPath.rfind('/');
        std::string parentDir = (sl == std::string::npos) ? std::string(".") : outZipPath.substr(0, sl);
        if (!parentDir.empty()) mkdirp(parentDir);
        char parentReal[PATH_MAX];
        if (realpath(parentDir.c_str(), parentReal) != nullptr) {
            std::string base = (sl == std::string::npos) ? outZipPath : outZipPath.substr(sl + 1);
            absOut = std::string(parentReal) + "/" + base;
        }
    }

    std::vector<CollectedPackFile> files;
    collectPackFilesRecursive(cleanSrc, "", absOut, files);
    std::sort(files.begin(), files.end(), [](const CollectedPackFile &a, const CollectedPackFile &b) {
        return a.relPath < b.relPath;
    });
    if (files.size() > 65535u) {
        outErr = "Too many files for ZIP archive";
        return false;
    }

    std::string tmpPath = outZipPath + ".tmp." + std::to_string(getpid());
    FILE *fp = fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        outErr = "Cannot open output ZIP for writing: " + outZipPath;
        return false;
    }

    std::vector<uint8_t> centralDir;
    uint64_t offset = 0;
    bool writeOk = true;

    for (const auto &f : files) {
        std::ifstream ifs(f.fullPath, std::ios::binary | std::ios::ate);
        if (!ifs) {
            outErr = "Cannot read file: " + f.fullPath;
            writeOk = false;
            break;
        }
        std::streamsize sz = ifs.tellg();
        if (sz < 0 || static_cast<uint64_t>(sz) > 0xffffffffULL) {
            outErr = "File size out of ZIP32 range: " + f.relPath;
            writeOk = false;
            break;
        }
        ifs.seekg(0, std::ios::beg);
        std::vector<uint8_t> raw(static_cast<size_t>(sz));
        if (sz > 0 && !ifs.read(reinterpret_cast<char *>(raw.data()), sz)) {
            outErr = "Failed reading file: " + f.relPath;
            writeOk = false;
            break;
        }

        uint32_t fileCrc = static_cast<uint32_t>(
            crc32(0L, raw.empty() ? Z_NULL : raw.data(), static_cast<uInt>(raw.size())));
        std::vector<uint8_t> compressed;
        bool useDeflate = !raw.empty() && deflateRawBytes(raw, compressed) && compressed.size() < raw.size();
        const uint8_t *bodyPtr = useDeflate ? compressed.data() : raw.data();
        const uint32_t bodySize = static_cast<uint32_t>(useDeflate ? compressed.size() : raw.size());
        const uint32_t rawSize = static_cast<uint32_t>(raw.size());
        const uint16_t method = useDeflate ? 8u : 0u;

        if (f.relPath.size() > 65535u || offset > 0xffffffffULL) {
            outErr = "ZIP offset or filename overflow";
            writeOk = false;
            break;
        }
        const uint16_t nameLen = static_cast<uint16_t>(f.relPath.size());

        std::vector<uint8_t> lfh(30 + nameLen, 0);
        writeLe32(lfh, 0, 0x04034b50u);
        writeLe16(lfh, 4, 20u);
        writeLe16(lfh, 6, 0x0800u); // UTF-8 filename flag
        writeLe16(lfh, 8, method);
        writeLe16(lfh, 10, 0u);
        writeLe16(lfh, 12, 0x0021u);
        writeLe32(lfh, 14, fileCrc);
        writeLe32(lfh, 18, bodySize);
        writeLe32(lfh, 22, rawSize);
        writeLe16(lfh, 26, nameLen);
        writeLe16(lfh, 28, 0u);
        memcpy(lfh.data() + 30, f.relPath.data(), nameLen);

        if (fwrite(lfh.data(), 1, lfh.size(), fp) != lfh.size() ||
            (bodySize > 0 && fwrite(bodyPtr, 1, bodySize, fp) != bodySize)) {
            outErr = "Failed writing ZIP entry: " + f.relPath;
            writeOk = false;
            break;
        }

        const size_t cdBase = centralDir.size();
        centralDir.resize(cdBase + 46 + nameLen, 0);
        uint8_t *cdh = centralDir.data() + cdBase;
        cdh[0] = 0x50; cdh[1] = 0x4b; cdh[2] = 0x01; cdh[3] = 0x02;
        cdh[4] = 0x1e; cdh[5] = 0x03; // Unix, 3.0
        cdh[6] = 20; cdh[7] = 0;
        cdh[8] = 0x00; cdh[9] = 0x08; // UTF-8 flag
        cdh[10] = static_cast<uint8_t>(method & 0xffu);
        cdh[11] = static_cast<uint8_t>((method >> 8) & 0xffu);
        cdh[14] = 0x21; cdh[15] = 0x00;
        // Write CRC, sizes, nameLen, extAttr, localOffset
        auto set32 = [&](size_t p, uint32_t v) {
            cdh[p] = static_cast<uint8_t>(v & 0xffu);
            cdh[p + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
            cdh[p + 2] = static_cast<uint8_t>((v >> 16) & 0xffu);
            cdh[p + 3] = static_cast<uint8_t>((v >> 24) & 0xffu);
        };
        auto set16 = [&](size_t p, uint16_t v) {
            cdh[p] = static_cast<uint8_t>(v & 0xffu);
            cdh[p + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
        };
        set16(12, 0u);
        set16(14, 0x0021u);
        set32(16, fileCrc);
        set32(20, bodySize);
        set32(24, rawSize);
        set16(28, nameLen);
        const uint32_t mode = f.executable ? 0100755u : 0100644u;
        set32(38, mode << 16);
        set32(42, static_cast<uint32_t>(offset));
        memcpy(cdh + 46, f.relPath.data(), nameLen);

        offset += lfh.size() + bodySize;
    }

    if (writeOk) {
        if (offset > 0xffffffffULL || centralDir.size() > 0xffffffffULL) {
            outErr = "ZIP archive exceeds 4GB ZIP32 limit";
            writeOk = false;
        }
    }

    if (writeOk) {
        std::vector<uint8_t> eocd(22, 0);
        writeLe32(eocd, 0, 0x06054b50u);
        writeLe16(eocd, 8, static_cast<uint16_t>(files.size()));
        writeLe16(eocd, 10, static_cast<uint16_t>(files.size()));
        writeLe32(eocd, 12, static_cast<uint32_t>(centralDir.size()));
        writeLe32(eocd, 16, static_cast<uint32_t>(offset));
        if ((!centralDir.empty() && fwrite(centralDir.data(), 1, centralDir.size(), fp) != centralDir.size()) ||
            fwrite(eocd.data(), 1, eocd.size(), fp) != eocd.size()) {
            outErr = "Failed writing ZIP central directory";
            writeOk = false;
        } else {
            outFileCount = static_cast<int>(files.size());
            outByteSize = static_cast<size_t>(offset) + centralDir.size() + eocd.size();
        }
    }

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);

    if (!writeOk || rename(tmpPath.c_str(), outZipPath.c_str()) != 0) {
        if (writeOk) outErr = "Failed moving ZIP into place: " + outZipPath;
        unlink(tmpPath.c_str());
        return false;
    }
    return true;
}

bool PackageManager::listZipEntries(const std::string &zipPath,
                                    std::vector<ZipEntrySummary> &outEntries,
                                    std::string &outErr) {
    outEntries.clear();
    FILE *fp = fopen(zipPath.c_str(), "rb");
    if (!fp) {
        outErr = "Cannot open archive: " + zipPath;
        return false;
    }
    fseek(fp, 0, SEEK_END);
    long fileSize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fileSize < 22 || fileSize > 256L * 1024L * 1024L) {
        fclose(fp);
        outErr = "Invalid archive size";
        return false;
    }
    std::vector<uint8_t> data(static_cast<size_t>(fileSize));
    if (fread(data.data(), 1, data.size(), fp) != data.size()) {
        fclose(fp);
        outErr = "Failed reading archive";
        return false;
    }
    fclose(fp);

    long eocdPos = -1;
    long minSearch = std::max(0L, fileSize - 65558L);
    for (long p = fileSize - 22; p >= minSearch; --p) {
        if (rdLe32(&data[p]) == 0x06054b50u) {
            eocdPos = p;
            break;
        }
    }
    if (eocdPos < 0) {
        outErr = "Not a valid ZIP/.amr archive (missing EOCD)";
        return false;
    }

    uint16_t totalEntries = rdLe16(&data[eocdPos + 10]);
    uint32_t cdSize = rdLe32(&data[eocdPos + 12]);
    uint32_t cdOffset = rdLe32(&data[eocdPos + 16]);
    if (cdOffset > data.size() || cdSize > data.size() - cdOffset) {
        outErr = "Corrupt ZIP central directory";
        return false;
    }

    size_t pos = cdOffset;
    for (uint16_t i = 0; i < totalEntries && data.size() >= 46 && pos <= data.size() - 46; ++i) {
        if (rdLe32(&data[pos]) != 0x02014b50u) {
            outErr = "Corrupt central directory entry";
            return false;
        }
        uint32_t compSize = rdLe32(&data[pos + 20]);
        uint32_t uncompSize = rdLe32(&data[pos + 24]);
        uint16_t nameLen = rdLe16(&data[pos + 28]);
        uint16_t extraLen = rdLe16(&data[pos + 30]);
        uint16_t commentLen = rdLe16(&data[pos + 32]);
        const size_t entryMetaLen = static_cast<size_t>(nameLen) +
                                    static_cast<size_t>(extraLen) +
                                    static_cast<size_t>(commentLen);
        if (entryMetaLen > data.size() - 46 - pos) break;
        std::string entryName(reinterpret_cast<const char *>(&data[pos + 46]), nameLen);
        pos += 46 + entryMetaLen;
        while (!entryName.empty() && entryName[0] == '/') entryName.erase(0, 1);
        if (entryName.empty() || !isSafeRelativePath(entryName)) continue;

        ZipEntrySummary sum;
        sum.isDirectory = (!entryName.empty() && entryName.back() == '/');
        sum.name = std::move(entryName);
        sum.uncompressedSize = uncompSize;
        sum.compressedSize = compSize;
        outEntries.push_back(std::move(sum));
    }
    return true;
}

bool PackageManager::readManifestFile(JSContext *ctx, const std::string &pkgDir, MiniAppInfo &outInfo) {
    std::string txt = readFileText(pkgDir + "/manifest.json");
    if (txt.empty() || !ctx) return false;
    JSValue m = JS_ParseJSON(ctx, txt.c_str(), txt.size(), "manifest.json");
    if (!JS_IsObject(m)) {
        JS_FreeValue(ctx, m);
        return false;
    }
    outInfo.appid = jsPropStr(ctx, m, "appid");
    outInfo.appName = jsPropStr(ctx, m, "appName", outInfo.appid);
    outInfo.version = jsPropStr(ctx, m, "version", "1.0.0");
    outInfo.pkgDir = pkgDir;
    std::string rawIcon = jsPropStr(ctx, m, "icon", "icon.png");

    JSValue props = JS_GetPropertyStr(ctx, m, "props");
    outInfo.showOnDesktop = evaluateDesktopVisibility(ctx, props);
    outInfo.iconPath = resolvePreferredIcon(ctx, props, pkgDir, rawIcon);
    extractBootupAliases(ctx, props, outInfo.bootupAliases);
    if (JS_IsObject(props)) {
        JSValue su = JS_GetPropertyStr(ctx, props, "supportUnInstall");
        if (JS_IsBool(su)) outInfo.supportUninstall = JS_ToBool(ctx, su) != 0;
        JS_FreeValue(ctx, su);
    }
    JS_FreeValue(ctx, props);
    JS_FreeValue(ctx, m);
    outInfo.intents = parseAppOpenFalconManifest(pkgDir).intents;
    return !outInfo.appid.empty();
}

void PackageManager::ensureDirectoriesAndRegistry(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    const auto &prof = activeDeviceProfile();
    if (!mReadOnlyStockMode) {
        mkdirp(kUserPkgRoot);
        mkdirp(kUserDataRoot);
        mkdirp("/userdisk/pstore");
        mkdirp("/userdisk/loli/datas");
        mkdirp("/userdata/cfg");
        mkdirp("/userdata/pstore");
        mkdirp("/userdata/applog");
        mkdirp("/etc/miniapp/resources");
        ensureSysConfigFile(prof.fallbackSn, prof.fallbackSku, prof.hal.backlightDefault);

        struct stat st{};
        if (stat(kSysCfgJson, &st) != 0) {
            char cfgBuf[512];
            snprintf(cfgBuf, sizeof(cfgBuf),
                     "{\n"
                     "  \"width\": %d,\n"
                     "  \"height\": %d,\n"
                     "  \"screen\": { \"width\": %d, \"height\": %d, \"xoffset\": %d, \"yoffset\": %d },\n"
                     "  \"platform\": \"%s\"\n"
                     "}\n",
                     prof.screenWidth, prof.screenHeight,
                     prof.screenWidth, prof.screenHeight, prof.xOffset, prof.yOffset,
                     prof.platformId.c_str());
            writeFileAtomic(kSysCfgJson, cfgBuf);
        }
        if (stat(kSysPackagesJson, &st) != 0) {
            writeFileAtomic(kSysPackagesJson, "{\n  \"packages\": []\n}\n");
        }
    }

    if (!parseCtx) return;

    if (mReadOnlyStockMode) {
        // On Youdao Stock OS, Stock PMS (libfalcon.so) owns packages.json.
        // Never rewrite Stock flags or strip Stock fields such as packageDir.
        return;
    }

    const std::string targetRegPath = registryFilePath();
    std::string regTxt = readFileText(targetRegPath);

    // Synchronize packages.json with any unpacked directories in /userdisk/miniapp/data/mini_app/pkg/
    // and normalize stock/OpenFalcon entries (name, installPath trailing '/', b, category, 0x4000 flag)
    // while preserving user props (e.g. PStore addDesktop toggles).
    JSValue rootObj = regTxt.empty() ? JS_UNDEFINED : JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), "packages.json");
    if (!JS_IsObject(rootObj)) {
        if (mReadOnlyStockMode) {
            JS_FreeValue(parseCtx, rootObj);
            return;
        }
        JS_FreeValue(parseCtx, rootObj);
        rootObj = JS_NewObject(parseCtx);
    }
    JSValue pkgsArr = JS_GetPropertyStr(parseCtx, rootObj, "packages");
    if (!JS_IsArray(parseCtx, pkgsArr)) {
        JS_FreeValue(parseCtx, pkgsArr);
        if (mReadOnlyStockMode) {
            JS_FreeValue(parseCtx, rootObj);
            return;
        }
        pkgsArr = JS_NewArray(parseCtx);
        JS_SetPropertyStr(parseCtx, rootObj, "packages", JS_DupValue(parseCtx, pkgsArr));
    }

    const std::set<std::string> systemPresetIds = loadSystemPresetAppIds(parseCtx);
    std::map<std::string, uint32_t> existingIds;
    uint32_t arrLen = 0;
    JSValue lenVal = JS_GetPropertyStr(parseCtx, pkgsArr, "length");
    JS_ToUint32(parseCtx, &arrLen, lenVal);
    JS_FreeValue(parseCtx, lenVal);

    bool modified = (regTxt.empty());

    auto computeNormalizedFlag = [&](const std::string &id,
                                     const std::string &cat,
                                     int32_t curFlag,
                                     bool hasFlag,
                                     JSValueConst propsObj) -> int32_t {
        bool supportUninstIsFalse = false;
        bool isInvisibleProp = false;
        if (JS_IsObject(propsObj)) {
            bool hasSu = false;
            bool su = getJsonBoolOrDefault(parseCtx, propsObj, "supportUnInstall", true, &hasSu);
            if (hasSu && !su) supportUninstIsFalse = true;
            isInvisibleProp = getJsonBoolOrDefault(parseCtx, propsObj, "Invisible", false, nullptr);
        }
        bool isSystem = (systemPresetIds.count(id) > 0) ||
                        ((curFlag & 0x3) != 0) ||
                        supportUninstIsFalse ||
                        isSystemShellOrOverlayAppId(id) ||
                        isStockSystemCategory(cat);
        int32_t outFlag = curFlag;
        if (isSystem && (outFlag & 0x3) == 0) {
            outFlag |= 0x3;
        }
        if (isInvisibleProp) {
            outFlag |= 0x2000;
        }
        if (!isSystem && (outFlag & 0x4000) == 0) {
            outFlag |= 0x4000;
        }
        (void)hasFlag;
        return outFlag;
    };

    for (uint32_t i = 0; i < arrLen; ++i) {
        JSValue item = JS_GetPropertyUint32(parseCtx, pkgsArr, i);
        if (!JS_IsObject(item)) {
            JS_FreeValue(parseCtx, item);
            continue;
        }
        std::string id = jsPropStr(parseCtx, item, "appid");
        if (id.empty()) id = jsPropStr(parseCtx, item, "id");
        if (!id.empty()) existingIds[id] = i;

        std::string name = jsPropStr(parseCtx, item, "name");
        std::string altName = jsPropStr(parseCtx, item, "appName");
        std::string installPath = jsPropStr(parseCtx, item, "installPath");
        std::string altPath = jsPropStr(parseCtx, item, "path");

        std::string resolvedPath = installPath.empty() ? altPath : installPath;
        bool hasB = false;
        bool bVal = getJsonBoolOrDefault(parseCtx, item, "b", false, &hasB);
        if (!hasB && resolvedPath.size() >= 2) {
            std::string cleanP = stripTrailingSlashes(resolvedPath);
            if (cleanP.size() >= 2 && cleanP.compare(cleanP.size() - 2, 2, "/b") == 0) bVal = true;
        }
        if (resolvedPath.empty() && !id.empty()) {
            resolvedPath = locateUnpackedPkgDir(id, "", hasB ? (bVal ? 1 : 0) : -1);
        }
        std::string normInstallPath = resolvedPath.empty() ? std::string() : ensureTrailingSlash(resolvedPath);

        JSValue propsVal = JS_GetPropertyStr(parseCtx, item, "props");
        std::string manifestDir = resolvedPath.empty() ? std::string() : stripTrailingSlashes(resolvedPath);
        if ((name.empty() && altName.empty()) || jsPropStr(parseCtx, item, "icon").empty() ||
            jsPropStr(parseCtx, item, "version").empty()) {
            if (!manifestDir.empty()) {
                std::string mfTxt = readFileText(manifestDir + "/manifest.json");
                if (!mfTxt.empty()) {
                    JSValue mf = JS_ParseJSON(parseCtx, mfTxt.c_str(), mfTxt.size(), "manifest.json");
                    if (JS_IsObject(mf)) {
                        if (name.empty() && altName.empty()) {
                            altName = jsPropStr(parseCtx, mf, "appName", id);
                        }
                        if (jsPropStr(parseCtx, item, "icon").empty()) {
                            std::string mIcon = jsPropStr(parseCtx, mf, "icon");
                            if (!mIcon.empty()) {
                                JS_SetPropertyStr(parseCtx, item, "icon", JS_NewString(parseCtx, mIcon.c_str()));
                                modified = true;
                            }
                        }
                        if (jsPropStr(parseCtx, item, "version").empty()) {
                            std::string mVer = jsPropStr(parseCtx, mf, "version", "1.0.0");
                            JS_SetPropertyStr(parseCtx, item, "version", JS_NewString(parseCtx, mVer.c_str()));
                            modified = true;
                        }
                    }
                    JS_FreeValue(parseCtx, mf);
                }
            }
        }

        if (name.empty()) {
            std::string chosenName = !altName.empty() ? altName : id;
            if (!chosenName.empty()) {
                JS_SetPropertyStr(parseCtx, item, "name", JS_NewString(parseCtx, chosenName.c_str()));
                modified = true;
            }
        }
        if (!altName.empty()) {
            JSAtom anAtom = JS_NewAtom(parseCtx, "appName");
            JS_DeleteProperty(parseCtx, item, anAtom, 0);
            JS_FreeAtom(parseCtx, anAtom);
            modified = true;
        }
        if (!normInstallPath.empty() && installPath != normInstallPath) {
            JS_SetPropertyStr(parseCtx, item, "installPath", JS_NewString(parseCtx, normInstallPath.c_str()));
            modified = true;
        }
        if (!altPath.empty()) {
            JSAtom pAtom = JS_NewAtom(parseCtx, "path");
            JS_DeleteProperty(parseCtx, item, pAtom, 0);
            JS_FreeAtom(parseCtx, pAtom);
            modified = true;
        }
        if (!hasB) {
            JS_SetPropertyStr(parseCtx, item, "b", JS_NewBool(parseCtx, bVal ? 1 : 0));
            modified = true;
        }
        JSValue catVal = JS_GetPropertyStr(parseCtx, item, "category");
        if (!JS_IsString(catVal)) {
            JS_SetPropertyStr(parseCtx, item, "category", JS_NewString(parseCtx, ""));
            modified = true;
        }
        JS_FreeValue(parseCtx, catVal);

        bool hasFlag = false;
        int32_t curFlag = getJsonInt32OrDefault(parseCtx, item, "flag", 0, &hasFlag);
        std::string catStr = jsPropStr(parseCtx, item, "category");
        if (catStr.empty()) catStr = jsPropStr(parseCtx, item, "Category");
        int32_t newFlag = computeNormalizedFlag(id, catStr, curFlag, hasFlag, propsVal);
        if (!hasFlag || newFlag != curFlag) {
            JS_SetPropertyStr(parseCtx, item, "flag", JS_NewInt32(parseCtx, newFlag));
            modified = true;
        }

        JS_FreeValue(parseCtx, propsVal);
        JS_FreeValue(parseCtx, item);
    }

    std::string pkgRoot = kUserPkgRoot;
    if (size_t sl = targetRegPath.rfind('/'); sl != std::string::npos) {
        pkgRoot = targetRegPath.substr(0, sl);
    }
    DIR *d = opendir(pkgRoot.c_str());
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string subDir = pkgRoot + "/" + ent->d_name;
            std::string mfDir = locateUnpackedPkgDir(ent->d_name, subDir, -1);
            if (mfDir.empty()) mfDir = subDir;
            std::string mfTxt = readFileText(mfDir + "/manifest.json");
            if (mfTxt.empty()) continue;

            JSValue mf = JS_ParseJSON(parseCtx, mfTxt.c_str(), mfTxt.size(), "manifest.json");
            if (!JS_IsObject(mf)) {
                JS_FreeValue(parseCtx, mf);
                continue;
            }
            std::string id = jsPropStr(parseCtx, mf, "appid");
            if (!id.empty() && !existingIds.count(id)) {
                bool isB = (mfDir.size() >= 2 && mfDir.compare(mfDir.size() - 2, 2, "/b") == 0);
                JSValue props = JS_GetPropertyStr(parseCtx, mf, "props");
                std::string appCat = jsPropStr(parseCtx, mf, "category", "");
                if (appCat.empty()) appCat = jsPropStr(parseCtx, mf, "Category", "");
                int32_t flag = computeNormalizedFlag(id, appCat, 0, false, props);
                bool sysApp = (systemPresetIds.count(id) > 0) ||
                              isSystemShellOrOverlayAppId(id) ||
                              isStockSystemCategory(appCat);
                if (sysApp && (flag & 0x3) == 0) flag |= 3;

                JSValue entry = JS_NewObject(parseCtx);
                JS_SetPropertyStr(parseCtx, entry, "appid", JS_NewString(parseCtx, id.c_str()));
                JS_SetPropertyStr(parseCtx, entry, "b", JS_NewBool(parseCtx, isB ? 1 : 0));
                JS_SetPropertyStr(parseCtx, entry, "category", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "category", "").c_str()));
                JS_SetPropertyStr(parseCtx, entry, "flag", JS_NewInt32(parseCtx, flag));
                JS_SetPropertyStr(parseCtx, entry, "icon", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "icon", "icon.png").c_str()));
                JS_SetPropertyStr(parseCtx, entry, "installPath", JS_NewString(parseCtx, ensureTrailingSlash(mfDir).c_str()));
                JS_SetPropertyStr(parseCtx, entry, "name", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "appName", id).c_str()));
                if (JS_IsObject(props)) {
                    JS_SetPropertyStr(parseCtx, entry, "props", props);
                } else {
                    JS_FreeValue(parseCtx, props);
                    JS_SetPropertyStr(parseCtx, entry, "props", JS_NULL);
                }
                JS_SetPropertyStr(parseCtx, entry, "version", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "version", "1.0.0").c_str()));
                JS_SetPropertyUint32(parseCtx, pkgsArr, arrLen++, entry);
                existingIds[id] = arrLen - 1;
                modified = true;
            }
            JS_FreeValue(parseCtx, mf);
        }
        closedir(d);
    }

    if (modified) {
        JSValue jsonStr = JS_JSONStringify(parseCtx, rootObj, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
        const char *cs = JS_ToCString(parseCtx, jsonStr);
        if (cs) {
            writeFileAtomic(targetRegPath, std::string(cs) + "\n");
            JS_FreeCString(parseCtx, cs);
        }
        JS_FreeValue(parseCtx, jsonStr);
    }

    JS_FreeValue(parseCtx, pkgsArr);
    JS_FreeValue(parseCtx, rootObj);
}

std::vector<MiniAppInfo> PackageManager::listInstalledApps(JSContext *parseCtx, bool includeHidden) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    std::string preFp = computeRegistryFingerprint();
    if (mCacheValid && preFp == mCacheFingerprint) {
        if (includeHidden) return mCachedAllApps;
        std::vector<MiniAppInfo> visible;
        visible.reserve(mCachedAllApps.size());
        for (const auto &a : mCachedAllApps) {
            if (a.showOnDesktop) visible.push_back(a);
        }
        return visible;
    }

    ensureDirectoriesAndRegistry(parseCtx);
    std::vector<MiniAppInfo> result;
    if (!parseCtx) return result;

    const std::set<std::string> systemPresetIds = loadSystemPresetAppIds(parseCtx);
    std::map<std::string, MiniAppInfo> byId;

    auto scanRegistry = [&](const std::string &jsonPath, bool isSys) {
        std::string txt = readFileText(jsonPath);
        if (txt.empty()) return;
        JSValue root = JS_ParseJSON(parseCtx, txt.c_str(), txt.size(), jsonPath.c_str());
        JSValue arr = JS_UNDEFINED;
        if (JS_IsArray(parseCtx, root)) {
            arr = JS_DupValue(parseCtx, root);
        } else if (JS_IsObject(root)) {
            arr = JS_GetPropertyStr(parseCtx, root, "packages");
            if (!JS_IsArray(parseCtx, arr)) {
                JS_FreeValue(parseCtx, arr);
                arr = JS_GetPropertyStr(parseCtx, root, "PackageList");
            }
        }
        if (JS_IsArray(parseCtx, arr)) {
            uint32_t len = 0;
            JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
            JS_ToUint32(parseCtx, &len, lv);
            JS_FreeValue(parseCtx, lv);

            for (uint32_t i = 0; i < len; ++i) {
                JSValue item = JS_GetPropertyUint32(parseCtx, arr, i);
                std::string id = jsPropStr(parseCtx, item, "appid");
                if (id.empty()) id = jsPropStr(parseCtx, item, "id");
                std::string rawPath = jsPropStr(parseCtx, item, "path");
                if (rawPath.empty()) rawPath = jsPropStr(parseCtx, item, "installPath");
                int slotBPref = -1;
                JSValue bVal = JS_GetPropertyStr(parseCtx, item, "b");
                if (JS_IsBool(bVal)) {
                    slotBPref = (JS_ToBool(parseCtx, bVal) != 0) ? 1 : 0;
                } else if (JS_IsNumber(bVal)) {
                    int32_t bi = 0;
                    if (JS_ToInt32(parseCtx, &bi, bVal) == 0) slotBPref = (bi != 0) ? 1 : 0;
                }
                JS_FreeValue(parseCtx, bVal);
                std::string pkgDir = locateUnpackedPkgDir(id, rawPath, slotBPref);
                if (id.empty()) {
                    JS_FreeValue(parseCtx, item);
                    continue;
                }

                std::string regName = jsPropStr(parseCtx, item, "name");
                if (regName.empty()) regName = jsPropStr(parseCtx, item, "appName");
                if (regName.empty()) regName = jsPropStr(parseCtx, item, "Name");
                std::string regVer = jsPropStr(parseCtx, item, "version");
                if (regVer.empty()) regVer = jsPropStr(parseCtx, item, "Version");
                std::string regCat = jsPropStr(parseCtx, item, "category");
                if (regCat.empty()) regCat = jsPropStr(parseCtx, item, "Category");
                int32_t regFlag = getJsonInt32OrDefault(parseCtx, item, "flag", 0);
                if ((regFlag & 0x1000) != 0) {
                    byId.erase(id);
                    JS_FreeValue(parseCtx, item);
                    continue;
                }
                if (pkgDir.empty()) {
                    JS_FreeValue(parseCtx, item);
                    continue;
                }
                JSValue regProps = JS_GetPropertyStr(parseCtx, item, "props");

                MiniAppInfo info;
                const bool hasInlineMeta =
                    JS_IsObject(regProps) && !regName.empty() && !regVer.empty();
                if (hasInlineMeta) {
                    info.appid = id;
                    info.appName = regName;
                    info.version = regVer;
                    info.pkgDir = pkgDir;
                    info.intents = parseAppOpenFalconManifest(pkgDir).intents;
                } else if (!readManifestFile(parseCtx, pkgDir, info)) {
                    info.appid = id;
                    info.pkgDir = pkgDir;
                }
                info.installPath = ensureTrailingSlash(pkgDir);
                info.flag = regFlag;
                info.isSystemPreset = isSys;
                if (!regName.empty()) info.appName = regName;
                if (!regVer.empty()) info.version = regVer;
                if (!regCat.empty()) info.category = regCat;

                // Top-level local_packages.json metadata (AddDesktop / Invisible / SystemApp)
                bool topHasInvisible = false;
                if (getJsonBoolOrDefault(parseCtx, item, "Invisible", false, nullptr) ||
                    getJsonBoolOrDefault(parseCtx, item, "invisible", false, nullptr)) {
                    info.flag |= 0x2000;
                    topHasInvisible = true;
                }
                bool topHasAddDesktop = false;
                bool topAddDesktop = true;
                {
                    bool h1 = false, h2 = false;
                    bool v1 = getJsonBoolOrDefault(parseCtx, item, "addDesktop", true, &h1);
                    bool v2 = getJsonBoolOrDefault(parseCtx, item, "AddDesktop", true, &h2);
                    if (h1) { topHasAddDesktop = true; topAddDesktop = v1; }
                    else if (h2) { topHasAddDesktop = true; topAddDesktop = v2; }
                }

                // Registry props override manifest props (e.g. PStore desktop visibility & icon preferences!)
                bool stockShow = info.showOnDesktop;
                if (topHasAddDesktop && !topAddDesktop) stockShow = false;
                if (topHasInvisible) stockShow = false;
                bool hasExplicitSupportUninstall = false;
                bool hadRegPropsObj = JS_IsObject(regProps);
                if (hadRegPropsObj) {
                    info.propsJson = jsValueToCompactJson(parseCtx, regProps);
                    stockShow = evaluateDesktopVisibility(parseCtx, regProps);
                    if (topHasAddDesktop && !topAddDesktop) stockShow = false;
                    if (getJsonBoolOrDefault(parseCtx, regProps, "Invisible", false)) {
                        info.flag |= 0x2000;
                        stockShow = false;
                    }
                    std::string ovrIcon = resolvePreferredIcon(parseCtx, regProps, pkgDir, jsPropStr(parseCtx, item, "icon"));
                    if (!ovrIcon.empty()) info.iconPath = ovrIcon;
                    extractBootupAliases(parseCtx, regProps, info.bootupAliases);
                    JSValue su = JS_GetPropertyStr(parseCtx, regProps, "supportUnInstall");
                    if (JS_IsBool(su)) {
                        hasExplicitSupportUninstall = true;
                        info.supportUninstall = JS_ToBool(parseCtx, su) != 0;
                    }
                    JS_FreeValue(parseCtx, su);
                }
                JS_FreeValue(parseCtx, regProps);

                auto prevIt = !info.appid.empty() ? byId.find(info.appid) : byId.end();
                if (prevIt != byId.end()) {
                    if (info.category.empty() && !prevIt->second.category.empty()) {
                        info.category = prevIt->second.category;
                    }
                    if (!hadRegPropsObj && info.propsJson.empty() && !prevIt->second.propsJson.empty()) {
                        info.propsJson = prevIt->second.propsJson;
                    }
                    if (!hadRegPropsObj && !topHasAddDesktop && !prevIt->second.stockShowOnDesktop) {
                        stockShow = false;
                    }
                    if (prevIt->second.isSystemPreset) {
                        info.isSystemPreset = true;
                    }
                    if (prevIt->second.isSystem) {
                        info.isSystem = true;
                    }
                    if ((prevIt->second.flag & 0x3) != 0 && (info.flag & 0x3) == 0) {
                        info.flag |= (prevIt->second.flag & 0x3);
                    }
                    if ((prevIt->second.flag & 0x2000) != 0) {
                        info.flag |= 0x2000;
                    }
                    if (info.flag == 0 && prevIt->second.flag != 0) {
                        info.flag = prevIt->second.flag;
                    }
                }

                if ((info.flag & 0x3000) != 0) {
                    stockShow = false;
                }
                info.stockShowOnDesktop = stockShow;
                info.showOnDesktop = evaluateEffectiveDesktopVisibility(info.appid, stockShow, info.pkgDir, "", info.category);

                bool itemPreset = isSys || info.isSystemPreset ||
                                  (systemPresetIds.count(info.appid) > 0) ||
                                  ((info.flag & 0x3) != 0);
                bool itemSystem = itemPreset || info.isSystem ||
                                  isSystemShellOrOverlayAppId(info.appid) ||
                                  isStockSystemCategory(info.category);
                if (itemSystem && (info.flag & 0x3) == 0) {
                    info.flag |= 0x3;
                }
                info.isSystemPreset = itemPreset;
                info.isSystem = itemSystem;
                if (itemSystem || (info.flag & 0x1) != 0 ||
                    isCoreNonOverwritableSystemApp(info.appid, info.category, info.flag)) {
                    info.supportUninstall = false;
                } else if (!hasExplicitSupportUninstall && (info.flag & 0x4000) != 0) {
                    info.supportUninstall = true;
                }
                if (!info.appid.empty()) {
                    byId[info.appid] = info;
                }
                JS_FreeValue(parseCtx, item);
            }
        }
        JS_FreeValue(parseCtx, arr);
        JS_FreeValue(parseCtx, root);
    };

    const auto &regFiles = activeDeviceProfile().storage.packageRegistryFiles;
    if (!regFiles.empty()) {
        for (const auto &path : regFiles) {
            if (path.empty()) continue;
            bool isSys = (path.rfind("/etc/", 0) == 0 || path.rfind("/oem/", 0) == 0);
            scanRegistry(path, isSys);
        }
    } else {
        scanRegistry(kSysPackagesJson, true);
        scanRegistry(kUserPackagesJson, false);
    }

    if (byId.find("openfalcon-video") == byId.end()) {
        std::string vdir;
        static const char *kVidDirs[] = {
            "/userdisk/openfalcon/current/apps/openfalcon-video",
            "/userdisk/openfalcon/apps/openfalcon-video",
            "/userdata/openfalcon/current/apps/openfalcon-video",
            "/usr/share/openfalcon/apps/openfalcon-video",
            "./apps/openfalcon-video",
            "../apps/openfalcon-video",
        };
        for (const char *cand : kVidDirs) {
            if (::access((std::string(cand) + "/manifest.json").c_str(), R_OK) == 0) {
                vdir = cand;
                break;
            }
        }
        if (!vdir.empty()) {
            MiniAppInfo vi;
            (void)readManifestFile(parseCtx, vdir, vi);
            vi.appid = "openfalcon-video";
            if (vi.appName.empty()) vi.appName = "媒体播放器";
            if (vi.version.empty()) vi.version = "1.0.0";
            vi.pkgDir = vdir;
            vi.installPath = ensureTrailingSlash(vdir);
            if (vi.iconPath.empty() && ::access((vdir + "/icon.png").c_str(), R_OK) == 0) {
                vi.iconPath = vdir + "/icon.png";
            }
            vi.flag = 0x3;
            vi.isSystem = true;
            vi.isSystemPreset = false;
            vi.supportUninstall = false;
            vi.stockShowOnDesktop = true;
            vi.showOnDesktop = evaluateEffectiveDesktopVisibility("openfalcon-video", true, vdir, "", "");
            byId[vi.appid] = std::move(vi);
        }
    }

    mCachedAllApps.clear();
    mCachedAllApps.reserve(byId.size());
    for (const auto &kv : byId) {
        mCachedAllApps.push_back(kv.second);
        if (includeHidden || kv.second.showOnDesktop) {
            result.push_back(kv.second);
        }
    }
    mCacheFingerprint = computeRegistryFingerprint();
    mCacheValid = true;
    return result;
}

bool PackageManager::findApp(JSContext *parseCtx, const std::string &appId, MiniAppInfo &outInfo) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    auto all = listInstalledApps(parseCtx, true);
    for (const auto &a : all) {
        if (a.appid == appId) {
            outInfo = a;
            return true;
        }
    }
    for (const auto &a : all) {
        if (!a.category.empty() && a.category == appId) {
            outInfo = a;
            return true;
        }
        for (const auto &alias : a.bootupAliases) {
            if (alias == appId) {
                outInfo = a;
                return true;
            }
        }
    }
    // Direct fallback check in pkg root (supports both <appid> and stock <appid>/{b,a})
    std::string dir = locateUnpackedPkgDir(appId, "");
    if (!dir.empty() && readManifestFile(parseCtx, dir, outInfo)) {
        return true;
    }

    // On-demand fallback: if a preset .amr exists in presetPackageDirs (e.g. fresh wipe or Host simulation),
    // resolve category/alias from local_packages.json if needed and unpack once into tempDir/openfalcon-preset/<id>.
    const auto &prof = activeDeviceProfile();
    std::string targetId = appId;
    if (parseCtx) {
        for (const auto &regPath : prof.storage.packageRegistryFiles) {
            std::string txt = readFileText(regPath);
            if (txt.empty()) continue;
            JSValue root = JS_ParseJSON(parseCtx, txt.c_str(), txt.size(), regPath.c_str());
            JSValue arr = JS_IsObject(root) ? JS_GetPropertyStr(parseCtx, root, "PackageList") : JS_UNDEFINED;
            if (JS_IsArray(parseCtx, arr)) {
                uint32_t len = 0;
                JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
                JS_ToUint32(parseCtx, &len, lv);
                JS_FreeValue(parseCtx, lv);
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue item = JS_GetPropertyUint32(parseCtx, arr, i);
                    std::string id = jsPropStr(parseCtx, item, "id");
                    if (id.empty()) id = jsPropStr(parseCtx, item, "appid");
                    std::string cat = jsPropStr(parseCtx, item, "Category");
                    if (cat.empty()) cat = jsPropStr(parseCtx, item, "category");
                    JS_FreeValue(parseCtx, item);
                    if (!id.empty() && (id == appId || (!cat.empty() && cat == appId))) {
                        targetId = id;
                        break;
                    }
                }
            }
            JS_FreeValue(parseCtx, arr);
            JS_FreeValue(parseCtx, root);
            if (targetId != appId) break;
        }
    }
    if (!targetId.empty() && isSafeRelativePath(targetId)) {
        for (const auto &pdir : prof.storage.presetPackageDirs) {
            if (pdir.empty()) continue;
            std::string amrPath = stripTrailingSlashes(pdir) + "/" + targetId + ".amr";
            struct stat st{};
            if (stat(amrPath.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                std::string tmpBase = stripTrailingSlashes(prof.storage.tempDir.empty() ? "/tmp" : prof.storage.tempDir);
                std::string unpackDest = tmpBase + "/openfalcon-preset/" + targetId;
                std::string err;
                if (extractZipArchive(amrPath, unpackDest, err) && readManifestFile(parseCtx, unpackDest, outInfo)) {
                    mCacheValid = false;
                    fprintf(stderr, "[OpenFalcon/Pkg] Unpacked preset archive %s -> %s\n",
                            amrPath.c_str(), unpackDest.c_str());
                    return true;
                }
            }
        }
    }
    return false;
}

std::string PackageManager::resolveAppIdAlias(JSContext *parseCtx, const std::string &idOrAlias) {
    if (idOrAlias.empty()) return {};
    MiniAppInfo info;
    if (findApp(parseCtx, idOrAlias, info) && !info.appid.empty()) {
        return info.appid;
    }
    return idOrAlias;
}

bool PackageManager::installAmr(JSContext *parseCtx, const std::string &amrPath,
                                std::string &outAppId, std::string &outErr) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (!parseCtx) {
        outErr = "No JS parser context";
        return false;
    }
    ensureDirectoriesAndRegistry(parseCtx);
    const std::string targetRegPath = registryFilePath();
    std::string regParentRoot = kUserPkgRoot;
    if (size_t sl = targetRegPath.rfind('/'); sl != std::string::npos) {
        regParentRoot = targetRegPath.substr(0, sl);
    }

    static uint32_t sInstallSeq = 1;
    std::string stageDir = regParentRoot + "/.installing_" +
                           std::to_string(getpid()) + "_" + std::to_string(sInstallSeq++);
    rmrf(stageDir);
    if (!extractZipArchive(amrPath, stageDir, outErr)) {
        rmrf(stageDir);
        return false;
    }

    MiniAppInfo info;
    if (!readManifestFile(parseCtx, stageDir, info) || info.appid.empty()) {
        rmrf(stageDir);
        outErr = "Invalid or missing manifest.json in .amr package";
        return false;
    }
    if (info.appid[0] == '.' ||
        info.appid.find('/') != std::string::npos ||
        info.appid.find('\\') != std::string::npos ||
        info.appid.find("..") != std::string::npos) {
        rmrf(stageDir);
        outErr = "Invalid appid in manifest.json";
        return false;
    }
    outAppId = info.appid;

    std::string regTxt = readFileText(targetRegPath);
    JSValue root = regTxt.empty() ? JS_UNDEFINED : JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), "packages.json");
    if (!JS_IsObject(root)) {
        JS_FreeValue(parseCtx, root);
        root = JS_NewObject(parseCtx);
    }
    JSValue arr = JS_GetPropertyStr(parseCtx, root, "packages");
    if (!JS_IsArray(parseCtx, arr)) {
        JS_FreeValue(parseCtx, arr);
        arr = JS_NewArray(parseCtx);
        JS_SetPropertyStr(parseCtx, root, "packages", JS_DupValue(parseCtx, arr));
    }

    uint32_t len = 0;
    JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
    JS_ToUint32(parseCtx, &len, lv);
    JS_FreeValue(parseCtx, lv);

    const std::set<std::string> systemPresetIds = loadSystemPresetAppIds(parseCtx);
    bool existingFound = false;
    bool existingB = false;
    std::string existingCategory;
    std::string existingInstallPath;
    std::string existingPackageDir;
    int32_t existingFlag = 0;
    JSValue existingAddDesktop = JS_UNDEFINED;
    for (uint32_t i = 0; i < len; ++i) {
        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
        if (jsPropStr(parseCtx, it, "appid") == info.appid) {
            existingFound = true;
            existingB = getJsonBoolOrDefault(parseCtx, it, "b", false);
            existingCategory = jsPropStr(parseCtx, it, "category");
            if (existingCategory.empty()) existingCategory = jsPropStr(parseCtx, it, "Category");
            existingInstallPath = jsPropStr(parseCtx, it, "installPath");
            existingPackageDir = jsPropStr(parseCtx, it, "packageDir");
            existingFlag = getJsonInt32OrDefault(parseCtx, it, "flag", 0);
            JSValue oldProps = JS_GetPropertyStr(parseCtx, it, "props");
            if (JS_IsObject(oldProps)) {
                JSValue ad = JS_GetPropertyStr(parseCtx, oldProps, "addDesktop");
                if (JS_IsObject(ad) || JS_IsBool(ad)) {
                    existingAddDesktop = ad;
                } else {
                    JS_FreeValue(parseCtx, ad);
                }
            }
            JS_FreeValue(parseCtx, oldProps);
            JS_FreeValue(parseCtx, it);
            break;
        }
        JS_FreeValue(parseCtx, it);
    }

    std::string mfTxt = readFileText(stageDir + "/manifest.json");
    JSValue mf = JS_ParseJSON(parseCtx, mfTxt.c_str(), mfTxt.size(), "manifest.json");
    std::string mfCat = jsPropStr(parseCtx, mf, "category", "");
    if (mfCat.empty()) mfCat = jsPropStr(parseCtx, mf, "Category", "");
    std::string finalCat = !mfCat.empty() ? mfCat : existingCategory;

    if (isCoreNonOverwritableSystemApp(info.appid, finalCat, static_cast<uint32_t>(existingFlag))) {
        JS_FreeValue(parseCtx, existingAddDesktop);
        JS_FreeValue(parseCtx, mf);
        JS_FreeValue(parseCtx, arr);
        JS_FreeValue(parseCtx, root);
        rmrf(stageDir);
        outErr = "cannot overwrite core system app: " + info.appid;
        return false;
    }

    // Determine A/B slot vs flat layout and preserve <pkgBase>/data + opposite slot.
    std::string appBaseDir;
    bool useAbSlots = false;
    std::string cleanExisting = stripTrailingSlashes(existingInstallPath);
    auto endsWithSlot = [](const std::string &p, const char *slot) -> bool {
        const size_t sl = strlen(slot);
        return p.size() > sl && p.compare(p.size() - sl, sl, slot) == 0;
    };
    if (!cleanExisting.empty() &&
        cleanExisting.rfind("/etc/", 0) != 0 &&
        cleanExisting.rfind("/oem/", 0) != 0) {
        if (endsWithSlot(cleanExisting, "/a") || endsWithSlot(cleanExisting, "/b")) {
            useAbSlots = true;
            appBaseDir = cleanExisting.substr(0, cleanExisting.size() - 2);
        } else {
            appBaseDir = cleanExisting;
        }
    }
    if (appBaseDir.empty()) {
        std::string secondaryPkgRoot = "/userdisk/secondary/miniapp/data/mini_app/pkg";
        struct stat secSt{};
        if (targetRegPath.rfind("/userdata/", 0) == 0 && stat(secondaryPkgRoot.c_str(), &secSt) == 0) {
            appBaseDir = secondaryPkgRoot + "/" + info.appid;
            useAbSlots = true;
        } else {
            appBaseDir = regParentRoot + "/" + info.appid;
        }
    }
    if (!useAbSlots) {
        struct stat slotASt{}, slotBSt{};
        if (stat((appBaseDir + "/a").c_str(), &slotASt) == 0 ||
            stat((appBaseDir + "/b").c_str(), &slotBSt) == 0 ||
            !existingPackageDir.empty()) {
            useAbSlots = true;
        }
    }

    bool nextB = existingB;
    std::string installTargetDir;
    std::string backupDir;
    if (useAbSlots) {
        nextB = existingFound ? !existingB : false;
        mkdirp(appBaseDir);
        mkdirp(appBaseDir + "/data");
        installTargetDir = appBaseDir + (nextB ? "/b" : "/a");
        backupDir = installTargetDir + ".old";
        rmrf(backupDir);
        struct stat st{};
        if (stat(installTargetDir.c_str(), &st) == 0) {
            rename(installTargetDir.c_str(), backupDir.c_str());
        }
        if (rename(stageDir.c_str(), installTargetDir.c_str()) != 0) {
            if (stat(backupDir.c_str(), &st) == 0) rename(backupDir.c_str(), installTargetDir.c_str());
            JS_FreeValue(parseCtx, existingAddDesktop);
            JS_FreeValue(parseCtx, mf);
            JS_FreeValue(parseCtx, arr);
            JS_FreeValue(parseCtx, root);
            rmrf(stageDir);
            outErr = "Failed moving extracted package into " + installTargetDir;
            return false;
        }
        rmrf(backupDir);
    } else {
        installTargetDir = appBaseDir;
        backupDir = installTargetDir + ".old";
        rmrf(backupDir);
        struct stat st{};
        if (stat(installTargetDir.c_str(), &st) == 0) {
            rename(installTargetDir.c_str(), backupDir.c_str());
        }
        if (rename(stageDir.c_str(), installTargetDir.c_str()) != 0) {
            if (stat(backupDir.c_str(), &st) == 0) rename(backupDir.c_str(), installTargetDir.c_str());
            JS_FreeValue(parseCtx, existingAddDesktop);
            JS_FreeValue(parseCtx, mf);
            JS_FreeValue(parseCtx, arr);
            JS_FreeValue(parseCtx, root);
            rmrf(stageDir);
            outErr = "Failed moving extracted package into " + installTargetDir;
            return false;
        }
        // Preserve existing app data directory across flat upgrades.
        struct stat dataSt{};
        std::string oldData = backupDir + "/data";
        std::string newData = installTargetDir + "/data";
        if (stat(oldData.c_str(), &dataSt) == 0) {
            rmrf(newData);
            if (rename(oldData.c_str(), newData.c_str()) != 0) {
                mkdirp(newData);
            }
        }
        rmrf(backupDir);
        mkdirp(appBaseDir + "/data");
    }
    mkdirp(std::string(kUserDataRoot) + "/" + info.appid);

    JSValue mfProps = JS_GetPropertyStr(parseCtx, mf, "props");
    bool isSystem = (systemPresetIds.count(info.appid) > 0) ||
                    (existingFound && (existingFlag & 0x3) != 0) ||
                    isStockSystemCategory(finalCat);
    if (!isSystem && JS_IsObject(mfProps)) {
        bool hasSu = false;
        bool su = getJsonBoolOrDefault(parseCtx, mfProps, "supportUnInstall", true, &hasSu);
        if (hasSu && !su) isSystem = true;
    }
    int32_t finalFlag = isSystem
        ? ((existingFound && existingFlag != 0) ? ((existingFlag & ~0x1000) | 0x3) : 3)
        : (((existingFound ? existingFlag : 0) & ~0x1003) | 0x4000);
    if (JS_IsObject(mfProps) && getJsonBoolOrDefault(parseCtx, mfProps, "Invisible", false)) {
        finalFlag |= 0x2000;
    }

    JSValue finalProps = JS_UNDEFINED;
    if (JS_IsObject(mfProps)) {
        finalProps = mfProps;
    } else {
        JS_FreeValue(parseCtx, mfProps);
        finalProps = JS_NewObject(parseCtx);
    }
    if (!JS_IsUndefined(existingAddDesktop)) {
        JS_SetPropertyStr(parseCtx, finalProps, "addDesktop", existingAddDesktop);
    } else if (parseAppOpenFalconManifest(installTargetDir).isShellProviderRole()) {
        JSValue curAd = JS_GetPropertyStr(parseCtx, finalProps, "addDesktop");
        if (JS_IsUndefined(curAd) || JS_IsNull(curAd)) {
            JS_SetPropertyStr(parseCtx, finalProps, "addDesktop", JS_FALSE);
        }
        JS_FreeValue(parseCtx, curAd);
    }

    JSValue newEntry = JS_NewObject(parseCtx);
    JS_SetPropertyStr(parseCtx, newEntry, "appid", JS_NewString(parseCtx, info.appid.c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "b", JS_NewBool(parseCtx, nextB ? 1 : 0));
    JS_SetPropertyStr(parseCtx, newEntry, "category", JS_NewString(parseCtx, finalCat.c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "flag", JS_NewInt32(parseCtx, finalFlag));
    JS_SetPropertyStr(parseCtx, newEntry, "icon", JS_NewString(parseCtx, jsPropStr(parseCtx, mf, "icon", "icon.png").c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "installPath", JS_NewString(parseCtx, ensureTrailingSlash(installTargetDir).c_str()));
    if (!existingPackageDir.empty() || useAbSlots) {
        std::string pkgDataDir = !existingPackageDir.empty()
            ? existingPackageDir
            : ensureTrailingSlash(appBaseDir + "/data");
        JS_SetPropertyStr(parseCtx, newEntry, "packageDir", JS_NewString(parseCtx, pkgDataDir.c_str()));
    }
    JS_SetPropertyStr(parseCtx, newEntry, "name", JS_NewString(parseCtx, info.appName.c_str()));
    JS_SetPropertyStr(parseCtx, newEntry, "props", finalProps);
    JS_SetPropertyStr(parseCtx, newEntry, "version", JS_NewString(parseCtx, info.version.c_str()));

    bool replaced = false;
    for (uint32_t i = 0; i < len; ++i) {
        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
        if (jsPropStr(parseCtx, it, "appid") == info.appid) {
            JS_SetPropertyUint32(parseCtx, arr, i, JS_DupValue(parseCtx, newEntry));
            replaced = true;
            JS_FreeValue(parseCtx, it);
            break;
        }
        JS_FreeValue(parseCtx, it);
    }
    if (!replaced) {
        JS_SetPropertyUint32(parseCtx, arr, len, JS_DupValue(parseCtx, newEntry));
    }
    JS_FreeValue(parseCtx, newEntry);
    JS_FreeValue(parseCtx, mf);

    JSValue outJson = JS_JSONStringify(parseCtx, root, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
    const char *cs = JS_ToCString(parseCtx, outJson);
    if (cs) {
        writeFileAtomic(targetRegPath, std::string(cs) + "\n");
        JS_FreeCString(parseCtx, cs);
    }
    JS_FreeValue(parseCtx, outJson);
    JS_FreeValue(parseCtx, arr);
    JS_FreeValue(parseCtx, root);
    mCacheValid = false;
    sync();
    return true;
}

std::set<std::string> PackageManager::collectProtectedPackageIds(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    std::set<std::string> protectedIds = loadSystemPresetAppIds(parseCtx);
    protectedIds.insert("openpen-home");
    protectedIds.insert("openfalcon-sysui");
    protectedIds.insert("openfalcon-video");
    protectedIds.insert("8080261207849201");
    protectedIds.insert("8080222437664451");
    protectedIds.insert("8080222501178405");
    protectedIds.insert("8080282888534774");
    protectedIds.insert("8001666679481944");
    protectedIds.insert("8080272540443923");
    const auto all = listInstalledApps(parseCtx, true);
    for (const auto &app : all) {
        if (app.appid.empty()) continue;
        if (app.isSystem || app.isSystemPreset ||
            (app.flag & 0x3) != 0 ||
            isSystemShellOrOverlayAppId(app.appid) ||
            isStockSystemCategory(app.category) ||
            isCoreNonOverwritableSystemApp(app.appid, app.category, app.flag)) {
            protectedIds.insert(app.appid);
        }
    }
    return protectedIds;
}

bool PackageManager::canUninstallApp(JSContext *parseCtx,
                                     const std::string &appId,
                                     std::string *outReason,
                                     int *outStockCode) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    auto fail = [&](int code, const std::string &reason) -> bool {
        if (outStockCode) *outStockCode = code;
        if (outReason) *outReason = reason;
        return false;
    };
    if (appId.empty()) {
        return fail(50, "missing appID");
    }
    if (isSystemShellOrOverlayAppId(appId) ||
        isCoreNonOverwritableSystemApp(appId, "", 0)) {
        return fail(51, "[PMS]remove package(" + appId + ") failed, not allowed to remove system app.");
    }
    const std::set<std::string> systemPresetIds = loadSystemPresetAppIds(parseCtx);
    if (systemPresetIds.count(appId) > 0) {
        return fail(51, "[PMS]remove package(" + appId + ") failed, not allowed to remove system app.");
    }
    MiniAppInfo info;
    if (!findApp(parseCtx, appId, info)) {
        return fail(50, "package not installed: " + appId);
    }
    if (info.isSystem || info.isSystemPreset ||
        (info.flag & 0x1) != 0 ||
        isStockSystemCategory(info.category) ||
        isCoreNonOverwritableSystemApp(info.appid, info.category, info.flag)) {
        return fail(51, "[PMS]remove package(" + appId + ") failed, not allowed to remove system app.");
    }
    // Also honor props.supportUnInstall == false when not explicitly overridable.
    std::string regTxt;
    for (const std::string &regPath : activeDeviceProfile().storage.packageRegistryFiles) {
        std::string txt = readFileText(regPath);
        if (!txt.empty() && parseCtx) {
            JSValue root = JS_ParseJSON(parseCtx, txt.c_str(), txt.size(), regPath.c_str());
            if (JS_IsObject(root)) {
                JSValue arr = JS_GetPropertyStr(parseCtx, root, "packages");
                if (!JS_IsArray(parseCtx, arr)) {
                    JS_FreeValue(parseCtx, arr);
                    arr = JS_GetPropertyStr(parseCtx, root, "PackageList");
                }
                if (JS_IsArray(parseCtx, arr)) {
                    uint32_t len = 0;
                    JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
                    JS_ToUint32(parseCtx, &len, lv);
                    JS_FreeValue(parseCtx, lv);
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue item = JS_GetPropertyUint32(parseCtx, arr, i);
                        std::string id = jsPropStr(parseCtx, item, "appid");
                        if (id.empty()) id = jsPropStr(parseCtx, item, "id");
                        if (id == appId) {
                            JSValue props = JS_GetPropertyStr(parseCtx, item, "props");
                            bool hasSu = false;
                            bool su = getJsonBoolOrDefault(parseCtx, props, "supportUnInstall", true, &hasSu);
                            JS_FreeValue(parseCtx, props);
                            if (hasSu && !su) {
                                JS_FreeValue(parseCtx, item);
                                JS_FreeValue(parseCtx, arr);
                                JS_FreeValue(parseCtx, root);
                                return fail(51, "[PMS]remove package(" + appId + ") failed, not allowed to remove system app.");
                            }
                        }
                        JS_FreeValue(parseCtx, item);
                    }
                }
                JS_FreeValue(parseCtx, arr);
            }
            JS_FreeValue(parseCtx, root);
        }
    }
    if (outStockCode) *outStockCode = 0;
    if (outReason) outReason->clear();
    return true;
}

bool PackageManager::uninstallApp(JSContext *parseCtx, const std::string &appId, std::string &outErr, int *outStockCode) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (appId.empty()) {
        outErr = "missing appID";
        if (outStockCode) *outStockCode = 50;
        return false;
    }
    if (appId[0] == '.' ||
        appId.find('/') != std::string::npos ||
        appId.find('\\') != std::string::npos ||
        appId.find("..") != std::string::npos) {
        outErr = "Invalid appID";
        if (outStockCode) *outStockCode = 50;
        return false;
    }
    std::string denyReason;
    int stockCode = 0;
    if (!canUninstallApp(parseCtx, appId, &denyReason, &stockCode)) {
        outErr = denyReason;
        if (outStockCode) *outStockCode = stockCode;
        return false;
    }

    MiniAppInfo existing;
    const bool hadInfo = findApp(parseCtx, appId, existing);
    auto removeWritablePkgDir = [&](const std::string &dir) {
        std::string clean = stripTrailingSlashes(dir);
        if (clean.empty()) return;
        if (clean.rfind("/etc/", 0) == 0 || clean.rfind("/oem/", 0) == 0 || clean.rfind("/usr/", 0) == 0) {
            return;
        }
        if (clean.size() > 2 &&
            (clean.compare(clean.size() - 2, 2, "/a") == 0 ||
             clean.compare(clean.size() - 2, 2, "/b") == 0)) {
            clean = clean.substr(0, clean.size() - 2);
        }
        rmrf(clean);
    };
    if (hadInfo && !existing.pkgDir.empty()) {
        removeWritablePkgDir(existing.pkgDir);
    }
    for (const std::string &root : activeDeviceProfile().storage.packageSearchRoots) {
        if (root.empty()) continue;
        removeWritablePkgDir(root + "/" + appId);
    }
    removeWritablePkgDir(std::string(kUserPkgRoot) + "/" + appId);

    if (parseCtx) {
        std::vector<std::string> regCandidates = {registryFilePath(), kUserPackagesJson};
        for (const std::string &p : activeDeviceProfile().storage.packageRegistryFiles) {
            if (p.empty() || p.rfind("/etc/", 0) == 0 || p.rfind("/oem/", 0) == 0) continue;
            if (basenameOfPath(p) == "packages.json") regCandidates.push_back(p);
        }
        std::set<std::string> seenRegs;
        for (const std::string &regPath : regCandidates) {
            if (regPath.empty() || !seenRegs.insert(regPath).second) continue;
            std::string regTxt = readFileText(regPath);
            if (regTxt.empty()) continue;
            JSValue root = JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), regPath.c_str());
            if (JS_IsObject(root)) {
                JSValue arr = JS_GetPropertyStr(parseCtx, root, "packages");
                if (JS_IsArray(parseCtx, arr)) {
                    JSValue filtered = JS_NewArray(parseCtx);
                    uint32_t len = 0, outIdx = 0;
                    JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
                    JS_ToUint32(parseCtx, &len, lv);
                    JS_FreeValue(parseCtx, lv);
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
                        std::string itId = jsPropStr(parseCtx, it, "appid");
                        if (itId.empty()) itId = jsPropStr(parseCtx, it, "id");
                        if (itId != appId) {
                            JS_SetPropertyUint32(parseCtx, filtered, outIdx++, it);
                        } else {
                            JS_FreeValue(parseCtx, it);
                        }
                    }
                    JS_SetPropertyStr(parseCtx, root, "packages", filtered);
                    JSValue outJson = JS_JSONStringify(parseCtx, root, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
                    const char *cs = JS_ToCString(parseCtx, outJson);
                    if (cs) {
                        writeFileAtomic(regPath, std::string(cs) + "\n");
                        JS_FreeCString(parseCtx, cs);
                    }
                    JS_FreeValue(parseCtx, outJson);
                }
                JS_FreeValue(parseCtx, arr);
            }
            JS_FreeValue(parseCtx, root);
        }
    }
    mCacheValid = false;
    mVisCacheValid = false;
    mCachedVisApps.clear();
    IntentBroker::instance().onAppUninstalled(appId);
    sync();
    return true;
}

static std::string fileStatFingerprint(const std::string &path) {
    if (path.empty()) return "empty";
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return "missing";
    char buf[96];
    snprintf(buf, sizeof(buf), "%lld:%ld:%lld",
             static_cast<long long>(st.st_mtime),
             static_cast<long>(st.st_mtim.tv_nsec),
             static_cast<long long>(st.st_size));
    return std::string(buf);
}

std::vector<AppVisibilityInfo> PackageManager::listAppsWithVisibility(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    auto all = listInstalledApps(parseCtx, true);
    const std::string platId = activeDeviceProfile().platformId;
    const std::string regPath = registryFilePath();
    std::string visKey = mCacheFingerprint + "|" + platId + "|" +
                         fileStatFingerprint(appVisibilityConfigPath()) + "|" +
                         fileStatFingerprint(regPath);
    if (mVisCacheValid && mVisCacheKey == visKey) {
        return mCachedVisApps;
    }

    const auto rules = loadAllStoredVisibilityRules();

    std::set<std::string> writableIds;
    std::map<std::string, bool> writableStockAdd;
    {
        std::string regTxt = readFileText(regPath);
        if (!regTxt.empty()) {
            std::string err;
            JQuick::Json regJson = JQuick::Json::parse(regTxt, err);
            if (err.empty() && regJson.is_object() && regJson["packages"].is_array()) {
                for (const auto &it : regJson["packages"].array_items()) {
                    std::string id = it["appid"].is_string() ? it["appid"].string_value() : std::string();
                    if (id.empty()) continue;
                    writableIds.insert(id);
                    if (it["props"].is_object() && !it["props"]["addDesktop"].is_null()) {
                        writableStockAdd[id] = evalAddDesktopJsonForPlatform(it["props"]["addDesktop"], platId, true);
                    }
                }
            }
        }
    }

    std::vector<AppVisibilityInfo> out;
    for (const auto &a : all) {
        if (isSystemShellOrOverlayAppId(a.appid)) continue;
        if (isSystemNonDesktopCategory(a.category)) continue;
        if ((a.flag & 0x3000) != 0) continue;
        if (a.category == "HOME" || a.category == "TOP_PANEL" || a.category == "GUIDE" || a.category == "Youdao_IM") {
            continue;
        }
        const AppOpenFalconManifest ofm = parseAppOpenFalconManifest(a.pkgDir);
        if (ofm.isShellProviderRole()) continue;
        bool stockShow = a.stockShowOnDesktop;
        auto wsIt = writableStockAdd.find(a.appid);
        if (wsIt != writableStockAdd.end()) {
            stockShow = wsIt->second;
        } else if (!a.propsJson.empty()) {
            std::string err;
            JQuick::Json p = JQuick::Json::parse(a.propsJson, err);
            if (err.empty() && p.is_object() && !p["addDesktop"].is_null()) {
                stockShow = evalAddDesktopJsonForPlatform(p["addDesktop"], platId, true);
            }
            if (err.empty() && p.is_object() && p["Invisible"].is_bool() && p["Invisible"].bool_value()) {
                stockShow = false;
            }
        }

        std::string rt = ofm.runtime;
        const bool isOfExcl =
            (a.appid != "8080261207849201") &&
            (a.pkgDir.empty()
                 ? (a.appid == "org.openpen.starter")
                 : (ofm.present
                        ? (ofm.isShellProviderRole() || ofm.runtime == "flutter-v1" ||
                           ofm.runtime == "native-game-v1" || !ofm.requiresCapabilities.empty() ||
                           ofm.minApiLevel > 0 || a.appid == "org.openpen.starter")
                        : (a.appid == "org.openpen.starter")));
        auto ruleIt = rules.find(a.appid);
        const bool hasRule = (ruleIt != rules.end());
        const bool origStock = (hasRule && ruleIt->second.hasOrigStock)
                                   ? ruleIt->second.origStockAddDesktop
                                   : stockShow;
        if (!isOfExcl && a.appid != "8080261207849201" && (a.flag & 0x3) != 0 &&
            !origStock && !(hasRule && (ruleIt->second.showOnOpenFalcon || ruleIt->second.showOnStock))) {
            continue;
        }

        AppVisibilityInfo v;
        v.appid = a.appid;
        v.appName = a.appName.empty() ? a.appid : a.appName;
        v.version = a.version;
        v.iconPath = a.iconPath;
        v.pkgDir = a.pkgDir;
        v.runtime = rt;
        v.isOpenFalconExclusive = isOfExcl;
        v.isSystemPreset = (a.isSystemPreset || a.isSystem);
        v.onlyArm32Hint =
            !a.pkgDir.empty() &&
            ((::access((a.pkgDir + "/libs/armeabi-v7a").c_str(), F_OK) == 0 ||
              ::access((a.pkgDir + "/libs/armeabi").c_str(), F_OK) == 0) &&
             ::access((a.pkgDir + "/libs/arm64-v8a").c_str(), F_OK) != 0);
        v.origStockAddDesktop = origStock;
        v.lockedOnStock = (a.appid == "8080261207849201");
        v.canToggleOpenFalcon = true;
        v.canToggleStock = (!v.lockedOnStock && writableIds.count(a.appid) > 0 && (a.flag & 0x3) == 0);
        v.showOnOpenFalcon = (hasRule && ruleIt->second.hasOpenFalcon)
                                 ? ruleIt->second.showOnOpenFalcon
                                 : (isOfExcl || a.appid == "8080261207849201" ? true : origStock);
        v.showOnStock = v.lockedOnStock
                            ? true
                            : ((hasRule && ruleIt->second.hasStock)
                                   ? ruleIt->second.showOnStock
                                   : (isOfExcl ? false : stockShow));
        out.push_back(std::move(v));
    }
    mCachedVisApps = out;
    mVisCacheKey = std::move(visKey);
    mVisCacheValid = true;
    return out;
}

std::vector<ShellProviderInfo> PackageManager::listInstalledShellProviders(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    auto all = listInstalledApps(parseCtx, true);
    std::vector<ShellProviderInfo> out;
    for (const auto &a : all) {
        if (a.appid.empty() || a.pkgDir.empty()) continue;
        if (a.appid == "openpen-home" || a.appid == "openfalcon-sysui") continue;
        const AppOpenFalconManifest ofm = parseAppOpenFalconManifest(a.pkgDir);
        if (!ofm.isShellProviderRole()) continue;
        ShellProviderInfo sp;
        sp.appid = a.appid;
        sp.appName = a.appName.empty() ? a.appid : a.appName;
        sp.version = a.version.empty() ? std::string("1.0.0") : a.version;
        sp.iconPath = a.iconPath;
        sp.pkgDir = a.pkgDir;
        sp.role = ofm.role;
        sp.runtime = ofm.runtime;
        sp.isBuiltin = false;
        if (ofm.isSysUiRole()) {
            sp.shadePage = ofm.sysui.shade.empty() ? std::string("index") : ofm.sysui.shade;
            sp.tasksPage = ofm.sysui.tasks;
            sp.settingsPage = ofm.sysui.settings;
        }
        out.push_back(std::move(sp));
    }
    return out;
}

bool PackageManager::setAppVisibility(JSContext *parseCtx,
                                      const std::string &appId,
                                      bool hasOpenFalcon,
                                      bool showOnOpenFalcon,
                                      bool hasStock,
                                      bool showOnStock) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    if (appId.empty() || isSystemShellOrOverlayAppId(appId)) return false;

    const std::string platId = activeDeviceProfile().platformId;
    auto rules = loadAllStoredVisibilityRules();
    StoredVisibilityRule r = rules[appId];

    MiniAppInfo info;
    if (!findApp(parseCtx, appId, info)) return false;
    if (isSystemNonDesktopCategory(info.category) || (info.flag & 0x3000) != 0) return false;
    bool curStockAdd = info.stockShowOnDesktop;
    if (!info.propsJson.empty()) {
        std::string err;
        JQuick::Json p = JQuick::Json::parse(info.propsJson, err);
        if (err.empty() && p.is_object() && !p["addDesktop"].is_null()) {
            curStockAdd = evalAddDesktopJsonForPlatform(p["addDesktop"], platId, true);
        }
    }
    const bool isOfExcl = isOpenFalconExclusiveManifest(appId, info.pkgDir);
    if (!r.present) {
        r.origStockAddDesktop = curStockAdd;
        r.showOnOpenFalcon = (isOfExcl || appId == "8080261207849201") ? true : curStockAdd;
        r.showOnStock = (appId == "8080261207849201") ? true : (isOfExcl ? false : curStockAdd);
    }
    if (!r.hasOrigStock) {
        r.origStockAddDesktop = curStockAdd;
        r.hasOrigStock = true;
    }
    if (hasOpenFalcon) {
        r.showOnOpenFalcon = showOnOpenFalcon;
        r.hasOpenFalcon = true;
    }
    if (hasStock) {
        r.showOnStock = (appId == "8080261207849201") ? true : showOnStock;
        r.hasStock = true;
    }
    rules[appId] = r;
    if (!writeVisibilityMapFile(rules)) return false;

    if (hasStock && appId != "8080261207849201" && (info.flag & 0x3) == 0 && parseCtx) {
        const std::string targetRegPath = registryFilePath();
        std::string regTxt = readFileText(targetRegPath);
        if (!regTxt.empty()) {
            JSValue root = JS_ParseJSON(parseCtx, regTxt.c_str(), regTxt.size(), "packages.json");
            if (JS_IsObject(root)) {
                JSValue arr = JS_GetPropertyStr(parseCtx, root, "packages");
                if (JS_IsArray(parseCtx, arr)) {
                    uint32_t len = 0;
                    JSValue lv = JS_GetPropertyStr(parseCtx, arr, "length");
                    JS_ToUint32(parseCtx, &len, lv);
                    JS_FreeValue(parseCtx, lv);
                    bool touched = false;
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue it = JS_GetPropertyUint32(parseCtx, arr, i);
                        if (jsPropStr(parseCtx, it, "appid") == appId) {
                            JSValue props = JS_GetPropertyStr(parseCtx, it, "props");
                            if (!JS_IsObject(props)) {
                                JS_FreeValue(parseCtx, props);
                                props = JS_NewObject(parseCtx);
                                JS_SetPropertyStr(parseCtx, it, "props", JS_DupValue(parseCtx, props));
                            }
                            JSValue ad = JS_GetPropertyStr(parseCtx, props, "addDesktop");
                            if (JS_IsObject(ad) && !platId.empty()) {
                                JS_SetPropertyStr(parseCtx, ad, platId.c_str(), JS_NewBool(parseCtx, r.showOnStock ? 1 : 0));
                            } else {
                                JS_SetPropertyStr(parseCtx, props, "addDesktop", JS_NewBool(parseCtx, r.showOnStock ? 1 : 0));
                            }
                            JS_FreeValue(parseCtx, ad);
                            JS_FreeValue(parseCtx, props);
                            touched = true;
                            JS_FreeValue(parseCtx, it);
                            break;
                        }
                        JS_FreeValue(parseCtx, it);
                    }
                    if (touched) {
                        JSValue outJson = JS_JSONStringify(parseCtx, root, JS_UNDEFINED, JS_NewInt32(parseCtx, 2));
                        const char *cs = JS_ToCString(parseCtx, outJson);
                        if (cs) {
                            writeFileAtomic(targetRegPath, std::string(cs) + "\n");
                            JS_FreeCString(parseCtx, cs);
                        }
                        JS_FreeValue(parseCtx, outJson);
                    }
                }
                JS_FreeValue(parseCtx, arr);
            }
            JS_FreeValue(parseCtx, root);
        }
    }

    mCacheValid = false;
    mVisCacheValid = false;
    mCachedVisApps.clear();
    IntentBroker::instance().onAppUninstalled(appId);
    sync();
    return true;
}

bool PackageManager::hideOpenFalconExclusiveOnStock(JSContext *parseCtx) {
    std::lock_guard<std::recursive_mutex> lk(mMutex);
    auto apps = listAppsWithVisibility(parseCtx);
    bool any = false;
    for (const auto &a : apps) {
        if (a.isOpenFalconExclusive && a.canToggleStock) {
            if (setAppVisibility(parseCtx, a.appid, false, false, true, false)) {
                any = true;
            }
        }
    }
    return any;
}

// ControlSocketServer
ControlSocketServer::ControlSocketServer() = default;
ControlSocketServer::~ControlSocketServer() {
    stop();
}

bool ControlSocketServer::start(const std::string &socketPath, CommandHandler asyncHandler) {
    stop();
    mSocketPath = socketPath;
    size_t slash = socketPath.rfind('/');
    if (slash != std::string::npos) mkdirp(socketPath.substr(0, slash));
    unlink(socketPath.c_str());

    mListenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (mListenFd < 0) return false;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socketPath.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(mListenFd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(mListenFd);
        mListenFd = -1;
        return false;
    }
    chmod(socketPath.c_str(), 0666);
    if (listen(mListenFd, 16) != 0) {
        close(mListenFd);
        mListenFd = -1;
        return false;
    }

    if (asyncHandler) {
        if (pipe2(mWakePipe, O_NONBLOCK | O_CLOEXEC) != 0) {
            mWakePipe[0] = mWakePipe[1] = -1;
        }
        mHandler = std::move(asyncHandler);
        mRunning.store(true);
        mWorkerThread = std::thread([this]() {
            while (mRunning.load()) {
                struct pollfd pfds[2]{};
                nfds_t nfds = 0;
                if (mListenFd >= 0) {
                    pfds[nfds++] = pollfd{mListenFd, POLLIN, 0};
                }
                if (mWakePipe[0] >= 0) {
                    pfds[nfds++] = pollfd{mWakePipe[0], POLLIN, 0};
                }
                if (nfds == 0) break;
                int prc = poll(pfds, nfds, -1);
                if (prc <= 0) continue;
                if (!mRunning.load()) break;
                if (pfds[0].revents & POLLIN) {
                    acceptAndHandle(mHandler);
                }
                if (nfds > 1 && (pfds[1].revents & POLLIN)) {
                    char drain[32];
                    while (read(mWakePipe[0], drain, sizeof(drain)) > 0) {}
                }
            }
        });
    }
    return true;
}

void ControlSocketServer::stop() {
    mRunning.store(false);
    if (mWakePipe[1] >= 0) {
        char wake = 1;
        (void)write(mWakePipe[1], &wake, 1);
    }
    if (mWorkerThread.joinable()) {
        if (std::this_thread::get_id() == mWorkerThread.get_id()) {
            mWorkerThread.detach();
        } else {
            mWorkerThread.join();
        }
    }
    if (mWakePipe[0] >= 0) { close(mWakePipe[0]); mWakePipe[0] = -1; }
    if (mWakePipe[1] >= 0) { close(mWakePipe[1]); mWakePipe[1] = -1; }
    mHandler = nullptr;

    if (mListenFd >= 0) {
        close(mListenFd);
        mListenFd = -1;
    }
    if (!mSocketPath.empty()) {
        unlink(mSocketPath.c_str());
        mSocketPath.clear();
    }
}

void ControlSocketServer::acceptAndHandle(const CommandHandler &handler) {
    if (mListenFd < 0) return;
    for (;;) {
        int cfd = accept4(mListenFd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) break;

        struct timeval tv{2, 0};
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        std::string req;
        char buf[4096];
        size_t headerEnd = std::string::npos;
        size_t contentLen = 0;
        while (req.size() < 65536) {
            ssize_t n = recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
            if (headerEnd == std::string::npos) {
                headerEnd = req.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    std::string hdrs = req.substr(0, headerEnd);
                    for (char &c : hdrs) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                    size_t clPos = hdrs.find("content-length:");
                    if (clPos != std::string::npos) {
                        contentLen = static_cast<size_t>(std::strtoul(hdrs.c_str() + clPos + 15, nullptr, 10));
                    }
                }
            }
            if (headerEnd != std::string::npos && req.size() >= headerEnd + 4 + contentLen) {
                break;
            }
        }

        std::string method = "GET";
        std::string path = "/";
        std::string body;
        size_t firstLineEnd = req.find("\r\n");
        if (firstLineEnd != std::string::npos) {
            std::string firstLine = req.substr(0, firstLineEnd);
            size_t sp1 = firstLine.find(' ');
            size_t sp2 = (sp1 != std::string::npos) ? firstLine.find(' ', sp1 + 1) : std::string::npos;
            if (sp1 != std::string::npos && sp2 != std::string::npos) {
                method = firstLine.substr(0, sp1);
                path = firstLine.substr(sp1 + 1, sp2 - sp1 - 1);
            }
        }
        if (headerEnd != std::string::npos) {
            body = req.substr(headerEnd + 4, contentLen);
        }

        std::string respJson = handler ? handler(method, path, body) : "{\"code\":-1,\"message\":\"no handler\"}";
        std::string httpResp =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/json; charset=utf-8\r\n"
            "Connection: close\r\n"
            "Content-Length: " + std::to_string(respJson.size()) + "\r\n\r\n" +
            respJson;
        (void)send(cfd, httpResp.data(), httpResp.size(), MSG_NOSIGNAL);
        close(cfd);
    }
}

} // namespace openfalcon

// SPDX-License-Identifier: MIT
#include "openfalcon/platform_config.h"
#include "jquick/jquick_json.h"
#include "platform_fs_utils.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace openfalcon {
using platform_internal::dirExists;
using platform_internal::fileExists;
using platform_internal::mkdirsLocal;
using platform_internal::readWholeFile;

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

std::string normalizeStockSettingsPage(const std::string &rawPage) {
    if (rawPage.empty() || rawPage == "main" || rawPage == "index") {
        return "index?explicit=1";
    }
    if (rawPage == "bluetooth" || rawPage == "bt") {
        return "bt";
    }
    if (rawPage == "wifi" || rawPage == "wlan") {
        return "wifi";
    }
    return rawPage;
}

} // namespace openfalcon

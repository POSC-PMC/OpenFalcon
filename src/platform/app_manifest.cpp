// SPDX-License-Identifier: MIT
#include "openfalcon/platform_config.h"
#include "jquick/jquick_json.h"
#include "platform_fs_utils.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unordered_map>

namespace openfalcon {
using platform_internal::normalizeClampedRelPath;
using platform_internal::readJsonStringArray;
using platform_internal::readWholeFile;
using platform_internal::toLowerAsciiLocal;
using platform_internal::trimTrailingSlashesLocal;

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

} // namespace openfalcon

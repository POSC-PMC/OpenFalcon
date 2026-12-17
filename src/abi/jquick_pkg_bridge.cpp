// SPDX-License-Identifier: MIT
#include "jquick/jquick_pkg_bridge.h"
#include "jquick/jquick_json.h"
#include "openfalcon/pkg_manager.h"
#include "openfalcon/platform_config.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace JQuick {

namespace {

bool pathExists(const std::string &p) {
    if (p.empty()) return false;
    struct stat st{};
    return stat(p.c_str(), &st) == 0;
}

std::string readTextFile(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::string jsonEsc(const std::string &s) {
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
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool isShownOnPlatform(const PackageInfo &pkg, const std::string &platformId) {
    if ((pkg.flag & 0x3000) != 0) return false;
    if (openfalcon::isSystemShellOrOverlayAppId(pkg.appid) ||
        openfalcon::isSystemNonDesktopCategory(pkg.category)) {
        return false;
    }
    bool stockShow = true;
    if (pkg.props.is_object()) {
        const Json &inv = pkg.props["Invisible"];
        if ((inv.is_bool() && inv.bool_value()) ||
            (inv.is_string() && inv.string_value() == "true") ||
            (inv.is_number() && inv.int_value() != 0)) {
            stockShow = false;
        }
        const Json &ad = pkg.props["addDesktop"];
        if (ad.is_bool()) stockShow = stockShow && ad.bool_value();
        else if (ad.is_string() && ad.string_value() == "false") stockShow = false;
        else if (ad.is_object() && !platformId.empty()) {
            const Json &pv = ad[platformId];
            if (pv.is_bool() && !pv.bool_value()) stockShow = false;
        }
    }
    return openfalcon::evaluateEffectiveDesktopVisibility(pkg.appid, stockShow, pkg.installPath, "", pkg.category);
}

std::vector<std::string> resolveRegistryFiles() {
    const auto &prof = openfalcon::activeDeviceProfile();
    if (!prof.storage.packageRegistryFiles.empty()) {
        return prof.storage.packageRegistryFiles;
    }
    return {
        "/etc/miniapp/resources/local_packages.json",
        "/userdata/miniapp/data/mini_app/pkg/packages.json",
        "/userdisk/miniapp/data/mini_app/pkg/packages.json",
    };
}

std::string computeFilesFingerprint(const std::vector<std::string> &files) {
    std::string fp;
    fp.reserve(256);
    for (const auto &path : files) {
        if (path.empty()) continue;
        struct stat st{};
        if (stat(path.c_str(), &st) == 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), ":%lld:%ld:%lld;",
                          static_cast<long long>(st.st_mtim.tv_sec),
                          static_cast<long>(st.st_mtim.tv_nsec),
                          static_cast<long long>(st.st_size));
            fp += path;
            fp += buf;
        } else {
            fp += path;
            fp += ":missing;";
        }
    }
    auto appendExtra = [&](const std::string &path) {
        if (path.empty()) return;
        struct stat st{};
        if (stat(path.c_str(), &st) == 0) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), ":%lld:%ld:%lld;",
                          static_cast<long long>(st.st_mtim.tv_sec),
                          static_cast<long>(st.st_mtim.tv_nsec),
                          static_cast<long long>(st.st_size));
            fp += path;
            fp += buf;
        } else {
            fp += path;
            fp += ":missing;";
        }
    };
    appendExtra(openfalcon::appVisibilityConfigPath());
    appendExtra(openfalcon::shellPrefsPath());
    return fp;
}

class OpenFalconJQuickPackageManager final : public PackageManager {
public:
    OpenFalconJQuickPackageManager() {
        reloadFromDiskLocked();
    }

    ~OpenFalconJQuickPackageManager() override = default;

    void installPackage(
        const std::string & /*pkgPath*/,
        std::function<void(int, const PackageInfo &)> cb,
        int /*flags*/) override {
        // Read-only protection on stock OS: report unsupported (-1) without mutating stock packages.json
        if (cb) {
            PackageInfo empty{};
            cb(-1, empty);
        }
    }

    int installPackageSync(
        const std::string & /*pkgPath*/,
        PackageInfo * /*outInfo*/,
        int /*flags*/) override {
        return -1;
    }

    void removePackage(
        const std::string & /*appId*/,
        std::function<void(int, const PackageInfo &)> cb) override {
        if (cb) {
            PackageInfo empty{};
            cb(-1, empty);
        }
    }

    std::vector<PackageInfo> getInstalledPackages() override {
        std::lock_guard<std::mutex> lk(mMtx);
        std::vector<PackageInfo> out;
        out.reserve(mPackages.size());
        for (const auto &kv : mPackages) {
            if ((kv.second.flag & 0x1000) == 0) {
                out.push_back(kv.second);
            }
        }
        return out;
    }

    std::vector<PackageInfo> getPackagesByCategory(const std::string &category) override {
        std::lock_guard<std::mutex> lk(mMtx);
        std::vector<PackageInfo> out;
        if (category.empty()) return out;
        for (const auto &kv : mPackages) {
            if (kv.second.category == category && (kv.second.flag & 0x1000) == 0) {
                out.push_back(kv.second);
            }
        }
        return out;
    }

    bool getPackageInfo(const std::string &appId, PackageInfo &outInfo) override {
        std::lock_guard<std::mutex> lk(mMtx);
        auto it = mPackages.find(appId);
        if (it == mPackages.end()) return false;
        outInfo = it->second;
        return true;
    }

    bool getPackageByCategory(const std::string &category, PackageInfo &outInfo) override {
        std::lock_guard<std::mutex> lk(mMtx);
        if (category.empty()) return false;
        const PackageInfo *fallback = nullptr;
        for (const auto &kv : mPackages) {
            if (kv.second.category == category) {
                if ((kv.second.flag & 0x1000) == 0) {
                    outInfo = kv.second;
                    return true;
                }
                if (!fallback) fallback = &kv.second;
            }
        }
        if (fallback) {
            outInfo = *fallback;
            return true;
        }
        return false;
    }

    void addObserver(PackageObserver *obs) override {
        if (!obs) return;
        std::lock_guard<std::mutex> lk(mMtx);
        if (std::find(mObservers.begin(), mObservers.end(), obs) == mObservers.end()) {
            mObservers.push_back(obs);
        }
    }

    void removeObserver(PackageObserver *obs) override {
        std::lock_guard<std::mutex> lk(mMtx);
        mObservers.erase(std::remove(mObservers.begin(), mObservers.end(), obs), mObservers.end());
    }

    int addObserver(std::function<void(ObserverType, const PackageInfo &)> cb) override {
        std::lock_guard<std::mutex> lk(mMtx);
        int id = mNextObsId++;
        if (cb) {
            mFuncObservers[id] = std::move(cb);
        }
        return id;
    }

    void removeObserver(int observerId) override {
        std::lock_guard<std::mutex> lk(mMtx);
        mFuncObservers.erase(observerId);
    }

    void reloadAndNotify(openfalcon::StockPkgReloadSummary *outSummary = nullptr) {
        struct PendingNotify {
            ObserverType type;
            PackageInfo info;
            PackageInfo oldInfo;
        };
        openfalcon::StockPkgReloadSummary summary;
        std::vector<PendingNotify> events;
        std::vector<PackageObserver *> obsCopy;
        std::vector<std::function<void(ObserverType, const PackageInfo &)>> fnCopy;
        {
            std::lock_guard<std::mutex> lk(mMtx);
            std::map<std::string, PackageInfo> prev = std::move(mPackages);
            reloadFromDiskLocked();
            const std::string platId = openfalcon::activeDeviceProfile().platformId;

            for (const auto &kv : prev) {
                const auto &prevPkg = kv.second;
                if ((prevPkg.flag & 0x1000) != 0) continue;
                if (mPackages.find(kv.first) == mPackages.end()) {
                    summary.removed.push_back(kv.first);
                    PackageInfo cleanPkg = prevPkg;
                    cleanPkg.props = JQuick::Json();
                    events.push_back({OBS_REMOVED, std::move(cleanPkg), PackageInfo{}});
                }
            }

            for (const auto &kv : mPackages) {
                const auto &currPkg = kv.second;
                if ((currPkg.flag & 0x1000) != 0) continue;
                auto prevIt = prev.find(kv.first);
                if (prevIt == prev.end()) {
                    summary.installed.push_back(kv.first);
                    if (isShownOnPlatform(currPkg, platId)) {
                        events.push_back({OBS_INSTALLED, currPkg, PackageInfo{}});
                    }
                } else {
                    const auto &prevPkg = prevIt->second;
                    bool wasShown = isShownOnPlatform(prevPkg, platId);
                    bool nowShown = isShownOnPlatform(currPkg, platId);
                    if (wasShown && !nowShown) {
                        summary.desktopHidden.push_back(kv.first);
                        PackageInfo cleanPkg = currPkg;
                        cleanPkg.props = JQuick::Json();
                        events.push_back({OBS_REMOVED, std::move(cleanPkg), PackageInfo{}});
                    } else if (!wasShown && nowShown) {
                        summary.desktopShown.push_back(kv.first);
                        events.push_back({OBS_INSTALLED, currPkg, PackageInfo{}});
                    } else if (nowShown &&
                               (prevPkg.version != currPkg.version ||
                                prevPkg.icon != currPkg.icon ||
                                prevPkg.name != currPkg.name ||
                                prevPkg.installPath != currPkg.installPath)) {
                        summary.updated.push_back(kv.first);
                        events.push_back({OBS_UPDATED, currPkg, prevPkg});
                    }
                }
            }

            summary.changed = !events.empty() || !summary.installed.empty() || !summary.removed.empty() ||
                              !summary.updated.empty() || !summary.desktopShown.empty() ||
                              !summary.desktopHidden.empty();

            if (!events.empty()) {
                obsCopy = mObservers;
                for (const auto &fnKv : mFuncObservers) {
                    if (fnKv.second) fnCopy.push_back(fnKv.second);
                }
            }
        }
        if (outSummary) {
            *outSummary = summary;
        }
        for (const auto &ev : events) {
            for (auto *obs : obsCopy) {
                if (!obs) continue;
                if (ev.type == OBS_INSTALLED) obs->packageInstalled(ev.info);
                else if (ev.type == OBS_REMOVED) obs->packageRemoved(ev.info);
                else if (ev.type == OBS_UPDATED) obs->packageUpdated(ev.oldInfo, ev.info);
            }
            for (const auto &fn : fnCopy) {
                fn(ev.type, ev.info);
            }
        }
    }

    bool hasDiskChanged() {
        std::string curFp = computeFilesFingerprint(resolveRegistryFiles());
        std::lock_guard<std::mutex> lk(mMtx);
        return curFp != mLastDiskFingerprint;
    }

    std::string exportDiagJson() {
        std::lock_guard<std::mutex> lk(mMtx);
        const std::string platId = openfalcon::activeDeviceProfile().platformId;
        std::string out = "{\"platformId\":\"" + jsonEsc(platId) +
                          "\",\"fingerprint\":\"" + jsonEsc(mLastDiskFingerprint) +
                          "\",\"observerCount\":" + std::to_string(mObservers.size()) +
                          ",\"funcObserverCount\":" + std::to_string(mFuncObservers.size()) +
                          ",\"packages\":[";
        bool first = true;
        for (const auto &kv : mPackages) {
            const auto &p = kv.second;
            if (!first) out += ",";
            first = false;
            out += "{\"appid\":\"" + jsonEsc(p.appid) +
                   "\",\"name\":\"" + jsonEsc(p.name) +
                   "\",\"version\":\"" + jsonEsc(p.version) +
                   "\",\"flag\":" + std::to_string(p.flag) +
                   ",\"isThirdParty0x4000\":" + ((p.flag & 0x4000) ? "true" : "false") +
                   ",\"installPath\":\"" + jsonEsc(p.installPath) +
                   "\",\"icon\":\"" + jsonEsc(p.icon) +
                   "\",\"shownOnPlatform\":" + (isShownOnPlatform(p, platId) ? "true" : "false") +
                   "}";
        }
        out += "]}";
        return out;
    }

private:
    void reloadFromDiskLocked() {
        mPackages.clear();

        const auto &prof = openfalcon::activeDeviceProfile();
        // Load static /etc & /oem base registries first, then let mutable user
        // registries override updated fields while preserving non-empty base metadata
        // such as Category/props.
        std::vector<std::string> pkgFiles = resolveRegistryFiles();
        mLastDiskFingerprint = computeFilesFingerprint(pkgFiles);

        for (const std::string &path : pkgFiles) {
            std::string raw = readTextFile(path);
            if (raw.empty()) continue;
            std::string err;
            Json root = Json::parse(raw, err, JsonParse::STANDARD);
            if (!err.empty() || !root.is_object()) continue;

            const Json &arr = root["packages"].is_array() ? root["packages"] : root["PackageList"];
            if (!arr.is_array()) continue;

            for (const auto &item : arr.array_items()) {
                if (!item.is_object()) continue;
                std::string id = item["appid"].string_value();
                if (id.empty()) id = item["id"].string_value();
                if (id.empty()) continue;

                PackageInfo info;
                info.appid = id;
                info.name = item["name"].is_string() ? item["name"].string_value()
                          : (item["appName"].is_string() ? item["appName"].string_value()
                          : item["Name"].string_value());
                std::string regVer = item["version"].is_string() ? item["version"].string_value()
                                   : item["Version"].string_value();
                info.props = item["props"];
                info.category = item["category"].is_string() ? item["category"].string_value()
                              : item["Category"].string_value();
                info.icon = item["icon"].string_value();
                info.installPath = item["installPath"].is_string() ? item["installPath"].string_value()
                                 : (item["pkgDir"].is_string() ? item["pkgDir"].string_value()
                                 : item["path"].string_value());

                auto prevIt = mPackages.find(id);
                if (prevIt != mPackages.end()) {
                    if (info.name.empty()) info.name = prevIt->second.name;
                    if (regVer.empty()) regVer = prevIt->second.version;
                    if (info.props.is_null()) info.props = prevIt->second.props;
                    if (info.category.empty()) info.category = prevIt->second.category;
                    if (info.icon.empty()) info.icon = prevIt->second.icon;
                }

                auto hasBundleFiles = [](const std::string &d) -> bool {
                    return !d.empty() &&
                           (pathExists(d + "/manifest.json") ||
                            pathExists(d + "/app.js.bin") ||
                            pathExists(d + "/app.js"));
                };
                if (!info.installPath.empty() && !hasBundleFiles(info.installPath)) {
                    info.installPath.clear();
                }
                if (info.installPath.empty()) {
                    const char *const kSubDefault[3] = {"", "/b", "/a"};
                    const char *const kSubB[3] = {"/b", "/a", ""};
                    const char *const kSubA[3] = {"/a", "/b", ""};
                    const char *const *subs = kSubDefault;
                    if (item["b"].is_bool()) {
                        subs = item["b"].bool_value() ? kSubB : kSubA;
                    } else if (item["b"].is_number()) {
                        subs = (item["b"].int_value() != 0) ? kSubB : kSubA;
                    }
                    for (const std::string &rawRoot : prof.storage.packageSearchRoots) {
                        std::string base = rawRoot + "/" + id;
                        for (int si = 0; si < 3; ++si) {
                            std::string cand = base + subs[si];
                            if (hasBundleFiles(cand)) {
                                info.installPath = cand;
                                break;
                            }
                        }
                        if (!info.installPath.empty()) break;
                    }
                }
                if (info.installPath.empty() && !prof.storage.tempDir.empty()) {
                    std::string presetDir = prof.storage.tempDir + "/openfalcon-preset/" + id;
                    if (pathExists(presetDir)) info.installPath = presetDir;
                }
                if (info.installPath.empty()) {
                    if (prevIt != mPackages.end() && !prevIt->second.installPath.empty()) {
                        info.installPath = prevIt->second.installPath;
                        while (info.installPath.size() > 1 && info.installPath.back() == '/') {
                            info.installPath.pop_back();
                        }
                    } else {
                        continue;
                    }
                }
                std::string cleanInstallDir = info.installPath;
                while (cleanInstallDir.size() > 1 && cleanInstallDir.back() == '/') {
                    cleanInstallDir.pop_back();
                }

                // Populate missing metadata from <installPath>/manifest.json only when registry lacks props/version/name
                if (info.props.is_null() || regVer.empty() || info.name.empty()) {
                    std::string mRaw = readTextFile(cleanInstallDir + "/manifest.json");
                    if (!mRaw.empty()) {
                        std::string mErr;
                        Json mRoot = Json::parse(mRaw, mErr, JsonParse::STANDARD);
                        if (mErr.empty() && mRoot.is_object()) {
                            if (info.name.empty() && mRoot["appName"].is_string()) {
                                info.name = mRoot["appName"].string_value();
                            }
                            if (regVer.empty() && mRoot["version"].is_string()) {
                                regVer = mRoot["version"].string_value();
                            }
                            if (info.icon.empty() && mRoot["icon"].is_string()) {
                                info.icon = mRoot["icon"].string_value();
                            }
                            if (info.props.is_null() && mRoot["props"].is_object()) {
                                info.props = mRoot["props"];
                            }
                        }
                    }
                }
                info.installPath = cleanInstallDir + "/";
                info.version = regVer.empty() ? "1.0.0" : regVer;
                info.dataDir = openfalcon::resolveAppDataDirectory(id, cleanInstallDir);
                int flagVal = item["flag"].is_number()
                                  ? item["flag"].int_value()
                                  : (prevIt != mPackages.end() ? prevIt->second.flag : 0);
                if ((flagVal & 0x1000) != 0) {
                    mPackages.erase(id);
                    continue;
                }
                if (prevIt != mPackages.end()) {
                    if ((prevIt->second.flag & 0x3) != 0 && (flagVal & 0x3) == 0) {
                        flagVal |= (prevIt->second.flag & 0x3);
                    }
                    if ((prevIt->second.flag & 0x2000) != 0) {
                        flagVal |= 0x2000;
                    }
                }
                if ((item["Invisible"].is_bool() && item["Invisible"].bool_value()) ||
                    (item["invisible"].is_bool() && item["invisible"].bool_value())) {
                    flagVal |= 0x2000;
                }
                if ((item["AddDesktop"].is_bool() && !item["AddDesktop"].bool_value()) ||
                    (item["addDesktop"].is_bool() && !item["addDesktop"].bool_value())) {
                    if (!info.props.is_object()) {
                        info.props = Json::object{{"addDesktop", false}};
                    } else if (info.props["addDesktop"].is_null()) {
                        Json::object obj = info.props.object_items();
                        obj["addDesktop"] = false;
                        info.props = Json(std::move(obj));
                    }
                }
                if ((flagVal & 0x3) == 0 &&
                    (openfalcon::isSystemShellOrOverlayAppId(id) ||
                     openfalcon::isStockSystemCategory(info.category))) {
                    flagVal |= 0x3;
                }
                if (info.props.is_object()) {
                    const Json &inv = info.props["Invisible"];
                    if ((inv.is_bool() && inv.bool_value()) ||
                        (inv.is_string() && inv.string_value() == "true") ||
                        (inv.is_number() && inv.int_value() != 0)) {
                        flagVal |= 0x2000;
                    }
                    const Json &su = info.props["supportUnInstall"];
                    if (su.is_bool() && !su.bool_value() && (flagVal & 0x3) == 0) {
                        flagVal |= 0x1;
                    }
                }
                info.flag = flagVal;
                mPackages[id] = std::move(info);
            }
        }
    }

    std::mutex mMtx;
    std::string mLastDiskFingerprint;
    std::map<std::string, PackageInfo> mPackages;
    std::vector<PackageObserver *> mObservers;
    std::map<int, std::function<void(ObserverType, const PackageInfo &)>> mFuncObservers;
    int mNextObsId = 1;
};

OpenFalconJQuickPackageManager &stockPkgBridgeImpl() {
    static OpenFalconJQuickPackageManager sInstance;
    return sInstance;
}

} // namespace

PackageManager::~PackageManager() = default;

PackageManager *PackageManager::instance() {
    return &stockPkgBridgeImpl();
}

namespace Updater {

namespace {
std::mutex g_updaterCbMutex;
} // namespace

AppUpdateManager::AppUpdateManager() = default;
AppUpdateManager::~AppUpdateManager() = default;

AppUpdateManager *AppUpdateManager::getInstance() {
    static AppUpdateManager sInstance;
    return &sInstance;
}

std::string AppUpdateManager::getExtInfo() {
    return "";
}

void AppUpdateManager::updateAppInfo(const std::string & /*infoJson*/) {
    // No-op in stock compatibility runtime to preserve stock package state
}

void AppUpdateManager::registerAppUpdateInfoCallback(const UpdateInfoCb &cb) {
    std::lock_guard<std::mutex> lk(g_updaterCbMutex);
    mInfoCb = cb;
}

void AppUpdateManager::registerAppUpdateInfoReportCallback(const UpdateReportCb &cb) {
    std::lock_guard<std::mutex> lk(g_updaterCbMutex);
    mReportCb = cb;
}

void AppUpdateManager::startDownload(
    const std::string & /*appId*/,
    const std::function<void(DownloadResult, int)> &cb) {
    if (cb) cb(DOWNLOAD_FAILED, 0);
}

void AppUpdateManager::installUpdate(
    const std::string & /*appId*/,
    const std::function<void(InstallResult)> &cb) {
    if (cb) cb(INSTALL_FAILED);
}

} // namespace Updater

} // namespace JQuick

namespace openfalcon {

void reloadStockPackageBridge(StockPkgReloadSummary *outSummary) {
    JQuick::stockPkgBridgeImpl().reloadAndNotify(outSummary);
}

bool hasStockPackageBridgeChangedOnDisk() {
    return JQuick::stockPkgBridgeImpl().hasDiskChanged();
}

std::string exportStockPackageBridgeDiagJson() {
    return JQuick::stockPkgBridgeImpl().exportDiagJson();
}

} // namespace openfalcon

namespace FileUtil {

__attribute__((visibility("default"))) bool FileExists(const std::string &path) {
    if (path.empty()) return false;
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
}

__attribute__((visibility("default"))) bool DirExists(const std::string &path) {
    if (path.empty()) return false;
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

__attribute__((visibility("default"))) bool MakeDir(const std::string &path) {
    if (path.empty()) return false;
    return mkdir(path.c_str(), 0755) == 0 || DirExists(path);
}

__attribute__((visibility("default"))) bool MakeDirs(const std::string &path) {
    if (path.empty()) return false;
    if (DirExists(path)) return true;
    for (size_t pos = 0; pos < path.size();) {
        size_t sl = path.find('/', pos + 1);
        std::string cur = (sl == std::string::npos) ? path : path.substr(0, sl);
        if (!cur.empty() && !DirExists(cur)) {
            mkdir(cur.c_str(), 0755);
        }
        if (sl == std::string::npos) break;
        pos = sl;
    }
    return DirExists(path);
}

__attribute__((visibility("default"))) bool DeleteDir(const std::string &path) {
    if (path.empty()) return false;
    if (!DirExists(path)) return true;
    DIR *dir = opendir(path.c_str());
    if (!dir) return false;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        std::string child = path + "/" + ent->d_name;
        struct stat st{};
        if (lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            DeleteDir(child);
        } else {
            remove(child.c_str());
        }
    }
    closedir(dir);
    return rmdir(path.c_str()) == 0;
}

__attribute__((visibility("default"))) bool DeleteFile(const std::string &path) {
    if (FileExists(path)) return remove(path.c_str()) == 0;
    if (DirExists(path)) return DeleteDir(path);
    return true;
}

__attribute__((visibility("default"))) bool WriteStringToFile(const std::string &path, const std::string &content) {
    if (path.empty()) return false;
    size_t sl = path.rfind('/');
    if (sl != std::string::npos && sl > 0) {
        MakeDirs(path.substr(0, sl));
    }
    std::ofstream ofs(path, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    return ofs.good();
}

__attribute__((visibility("default"))) bool appendStringToFile(const std::string &path, const std::string &content) {
    if (path.empty()) return false;
    size_t sl = path.rfind('/');
    if (sl != std::string::npos && sl > 0) {
        MakeDirs(path.substr(0, sl));
    }
    std::ofstream ofs(path, std::ios::out | std::ios::binary | std::ios::app);
    if (!ofs.is_open()) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    return ofs.good();
}

__attribute__((visibility("default"))) std::string ReadFileAsString(const std::string &path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

__attribute__((visibility("default"))) bool ReadFileAsBinary(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    std::streamsize sz = ifs.tellg();
    if (sz < 0) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0) ifs.read(reinterpret_cast<char *>(out.data()), sz);
    return ifs.good() || ifs.eof();
}

__attribute__((visibility("default"))) long GetFileSize(const std::string &path) {
    struct stat st{};
    if (path.empty() || stat(path.c_str(), &st) != 0) return -1;
    return static_cast<long>(st.st_size);
}

} // namespace FileUtil

namespace falcon {

struct __attribute__((visibility("default"))) SecondaryStartup {
    static bool sSecondaryStartValid;
    static void setSecondaryStartIsValid(bool valid);
};

bool SecondaryStartup::sSecondaryStartValid = false;

void SecondaryStartup::setSecondaryStartIsValid(bool valid) {
    sSecondaryStartValid = valid;
    JQuick::setIsSecondaryStartUp(valid);
    if (valid) {
        std::ofstream ofs("/tmp/SecondaryStartupFlag", std::ios::out | std::ios::trunc);
        (void)ofs;
    }
}

} // namespace falcon

namespace greenui {

class __attribute__((visibility("default"))) WindowManager {
public:
    static WindowManager *instance();
    void setVisible(bool v);
    bool isVisible() const;

private:
#if INTPTR_MAX == INT64_MAX
    uint8_t mPad[48]{};
#else
    uint8_t mPad[24]{};
#endif
    bool mVisible = true;
    uint8_t mTailReserved[256]{};
};

WindowManager *WindowManager::instance() {
    static WindowManager sInst;
    return &sInst;
}

void WindowManager::setVisible(bool v) {
    mVisible = v;
}

bool WindowManager::isVisible() const {
    return mVisible;
}

} // namespace greenui

// SPDX-License-Identifier: MIT
#include "jquick/jquick_pkg_bridge.h"
#include "jquick/jquick_json.h"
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

    void reloadAndNotify() {
        std::vector<PackageInfo> added;
        std::vector<PackageObserver *> obsCopy;
        std::vector<std::function<void(ObserverType, const PackageInfo &)>> fnCopy;
        {
            std::lock_guard<std::mutex> lk(mMtx);
            std::map<std::string, PackageInfo> prev = std::move(mPackages);
            reloadFromDiskLocked();
            for (const auto &kv : mPackages) {
                if (prev.find(kv.first) == prev.end() && (kv.second.flag & 0x1000) == 0) {
                    added.push_back(kv.second);
                }
            }
            if (!added.empty()) {
                obsCopy = mObservers;
                for (const auto &fnKv : mFuncObservers) {
                    if (fnKv.second) fnCopy.push_back(fnKv.second);
                }
            }
        }
        for (const auto &pkg : added) {
            for (auto *obs : obsCopy) {
                if (obs) obs->packageInstalled(pkg);
            }
            for (const auto &fn : fnCopy) {
                fn(OBS_INSTALLED, pkg);
            }
        }
    }

private:
    void reloadFromDiskLocked() {
        mPackages.clear();

        const auto &prof = openfalcon::activeDeviceProfile();
        // Load static /etc & /oem base registries first, then let mutable user
        // registries override updated fields while preserving non-empty base metadata
        // such as Category/props.
        std::vector<std::string> pkgFiles = prof.storage.packageRegistryFiles;
        if (pkgFiles.empty()) {
            pkgFiles = {
                "/etc/miniapp/resources/local_packages.json",
                "/userdata/miniapp/data/mini_app/pkg/packages.json",
                "/userdisk/miniapp/data/mini_app/pkg/packages.json",
            };
        }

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
                                 : item["pkgDir"].string_value();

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
                info.flag = item["flag"].is_number()
                                ? item["flag"].int_value()
                                : (prevIt != mPackages.end() ? prevIt->second.flag : 0);
                mPackages[id] = std::move(info);
            }
        }
    }

    std::mutex mMtx;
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
    mInfoCb = cb;
}

void AppUpdateManager::registerAppUpdateInfoReportCallback(const UpdateReportCb &cb) {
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

void reloadStockPackageBridge() {
    JQuick::stockPkgBridgeImpl().reloadAndNotify();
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
    uint8_t mPad[24]{};
    bool mVisible = true;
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

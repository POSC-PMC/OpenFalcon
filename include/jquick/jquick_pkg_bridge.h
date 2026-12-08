// SPDX-License-Identifier: MIT
// Clean-room ABI implementation of JQuick::PackageManager and
// JQuick::Updater::AppUpdateManager for Youdao Stock OS OEM libraries
// (e.g. libyddal_business.so, libbusiness_appstore, libbusiness_listening).
#pragma once

#include "jquick/jquick_json.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace openfalcon {
class PackageManager;
struct StockPkgReloadSummary {
    bool changed = false;
    std::vector<std::string> installed;
    std::vector<std::string> removed;
    std::vector<std::string> updated;
    std::vector<std::string> desktopShown;
    std::vector<std::string> desktopHidden;
};
void reloadStockPackageBridge(StockPkgReloadSummary *outSummary = nullptr);
bool hasStockPackageBridgeChangedOnDisk();
std::string exportStockPackageBridgeDiagJson();
}

namespace JQuick {

struct PackageInfo {
    std::string appid;        // +0x00
    std::string name;         // +0x20
    std::string version;      // +0x40
    JQuick::Json props;       // +0x60
    std::string category;     // +0x68
    std::string icon;         // +0x88
    std::string installPath;  // +0xa8
    std::string dataDir;      // +0xc8
    int32_t flag = 0;         // +0xe8
};

#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(PackageInfo) == 240, "JQuick::PackageInfo ABI size must be 240 bytes");
static_assert(offsetof(PackageInfo, props) == 96, "PackageInfo::props offset mismatch");
static_assert(offsetof(PackageInfo, category) == 104, "PackageInfo::category offset mismatch");
static_assert(offsetof(PackageInfo, installPath) == 168, "PackageInfo::installPath offset mismatch");
static_assert(offsetof(PackageInfo, dataDir) == 200, "PackageInfo::dataDir offset mismatch");
static_assert(offsetof(PackageInfo, flag) == 232, "PackageInfo::flag offset mismatch");
#else
static_assert(sizeof(PackageInfo) == 176, "JQuick::PackageInfo ABI size must be 176 bytes on ILP32");
static_assert(offsetof(PackageInfo, props) == 72, "PackageInfo::props offset mismatch on ILP32");
static_assert(offsetof(PackageInfo, category) == 76, "PackageInfo::category offset mismatch on ILP32");
static_assert(offsetof(PackageInfo, installPath) == 124, "PackageInfo::installPath offset mismatch on ILP32");
static_assert(offsetof(PackageInfo, dataDir) == 148, "PackageInfo::dataDir offset mismatch on ILP32");
static_assert(offsetof(PackageInfo, flag) == 172, "PackageInfo::flag offset mismatch on ILP32");
#endif

enum ObserverType : int {
    OBS_INSTALLED = 0,
    OBS_REMOVED = 1,
    OBS_UPDATED = 2,
};

class PackageObserver {
public:
    virtual ~PackageObserver() = default;
    virtual void packageInstalled(const PackageInfo &info) = 0;
    virtual void packageRemoved(const PackageInfo &info) = 0;
    virtual void packageUpdated(const PackageInfo &oldInfo, const PackageInfo &newInfo) = 0;
};

// Exact 13-method vtable layout matching JQuick::IotPackageManager / JQuick::PackageManager
class PackageManager {
public:
    virtual ~PackageManager();

    virtual void installPackage(
        const std::string &pkgPath,
        std::function<void(int, const PackageInfo &)> cb,
        int flags) = 0;

    virtual int installPackageSync(
        const std::string &pkgPath,
        PackageInfo *outInfo,
        int flags) = 0;

    virtual void removePackage(
        const std::string &appId,
        std::function<void(int, const PackageInfo &)> cb) = 0;

    virtual std::vector<PackageInfo> getInstalledPackages() = 0;

    virtual std::vector<PackageInfo> getPackagesByCategory(const std::string &category) = 0;

    virtual bool getPackageInfo(const std::string &appId, PackageInfo &outInfo) = 0;

    virtual bool getPackageByCategory(const std::string &category, PackageInfo &outInfo) = 0;

    virtual void addObserver(PackageObserver *obs) = 0;

    virtual void removeObserver(PackageObserver *obs) = 0;

    virtual int addObserver(std::function<void(ObserverType, const PackageInfo &)> cb) = 0;

    virtual void removeObserver(int observerId) = 0;

    static PackageManager *instance();
};

namespace Updater {

enum DownloadResult : int {
    DOWNLOAD_SUCCESS = 0,
    DOWNLOAD_FAILED = -1,
};

enum InstallResult : int {
    INSTALL_SUCCESS = 0,
    INSTALL_FAILED = -1,
};

class AppUpdateManager {
public:
    using UpdateInfoCb = std::function<void(const std::string &)>;
    using UpdateReportCb = std::function<void(
        int,
        const std::string &,
        const std::string &,
        const std::string &,
        const std::string &)>;

    AppUpdateManager();
    ~AppUpdateManager();

    static AppUpdateManager *getInstance();

    std::string getExtInfo();
    void updateAppInfo(const std::string &infoJson);
    void registerAppUpdateInfoCallback(const UpdateInfoCb &cb);
    void registerAppUpdateInfoReportCallback(const UpdateReportCb &cb);
    void startDownload(
        const std::string &appId,
        const std::function<void(DownloadResult, int)> &cb);
    void installUpdate(
        const std::string &appId,
        const std::function<void(InstallResult)> &cb);

private:
    UpdateInfoCb mInfoCb;
    UpdateReportCb mReportCb;
};

} // namespace Updater

} // namespace JQuick

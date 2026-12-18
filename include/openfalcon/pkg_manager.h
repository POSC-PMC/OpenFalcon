// SPDX-License-Identifier: MIT
#pragma once

#include "jquick/jquick_abi.h"
#include "openfalcon/platform_config.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace openfalcon {

struct MiniAppInfo {
    std::string appid;
    std::string appName;
    std::string version;
    std::string iconPath;
    std::string pkgDir;
    std::string installPath;
    std::string category;
    std::string propsJson;
    std::vector<std::string> bootupAliases;
    std::vector<AppIntentFilter> intents;
    int32_t flag = 0;
    bool stockShowOnDesktop = true;
    bool showOnDesktop = true;
    bool isSystem = false;
    bool isSystemPreset = false;
    bool supportUninstall = true;
};

struct AppVisibilityInfo {
    std::string appid;
    std::string appName;
    std::string version;
    std::string iconPath;
    std::string pkgDir;
    std::string runtime;
    bool isOpenFalconExclusive = false;
    bool isSystemPreset = false;
    bool onlyArm32Hint = false;
    bool canToggleOpenFalcon = true;
    bool canToggleStock = true;
    bool lockedOnStock = false;
    bool showOnOpenFalcon = true;
    bool showOnStock = true;
    bool origStockAddDesktop = true;
};

struct ShellProviderInfo {
    std::string appid;
    std::string appName;
    std::string version;
    std::string iconPath;
    std::string pkgDir;
    std::string role;    // "launcher" | "sysui"
    std::string runtime; // "" | "quickjs" | "flutter-v1"
    bool isBuiltin = false;
    std::string shadePage;
    std::string tasksPage;
    std::string settingsPage;
};

std::string appVisibilityConfigPath();
bool isSystemShellOrOverlayAppId(const std::string &appId);
bool isSystemNonDesktopCategory(const std::string &category);
bool isStockSystemCategory(const std::string &category);
bool isBackgroundOrOverlayStockCategory(const std::string &category);
bool isCoreNonOverwritableSystemApp(const std::string &appId,
                                    const std::string &category,
                                    uint32_t flag);
bool isOpenFalconExclusiveManifest(const std::string &appId,
                                   const std::string &pkgDir,
                                   std::string *outRuntime = nullptr);
bool evaluateEffectiveDesktopVisibility(const std::string &appId,
                                        bool stockAddDesktop,
                                        const std::string &pkgDir,
                                        const std::string &shellMode = "",
                                        const std::string &category = "");

class PackageManager {
public:
    PackageManager();
    ~PackageManager();

    void setReadOnlyStockMode(bool ro) { mReadOnlyStockMode = ro; }
    bool isReadOnlyStockMode() const { return mReadOnlyStockMode; }

    void ensureDirectoriesAndRegistry(JSContext *parseCtx);
    void invalidateCache();
    bool reload(JSContext *parseCtx);
    bool reloadIfChanged(JSContext *parseCtx);
    std::string registryFilePath() const;
    std::vector<MiniAppInfo> listInstalledApps(JSContext *parseCtx, bool includeHidden = false);
    std::vector<AppVisibilityInfo> listAppsWithVisibility(JSContext *parseCtx);
    std::vector<ShellProviderInfo> listInstalledShellProviders(JSContext *parseCtx);
    bool setAppVisibility(JSContext *parseCtx,
                          const std::string &appId,
                          bool hasOpenFalcon,
                          bool showOnOpenFalcon,
                          bool hasStock,
                          bool showOnStock);
    bool hideOpenFalconExclusiveOnStock(JSContext *parseCtx);
    bool findApp(JSContext *parseCtx, const std::string &appId, MiniAppInfo &outInfo);
    std::string resolveAppIdAlias(JSContext *parseCtx, const std::string &idOrAlias);
    std::set<std::string> collectProtectedPackageIds(JSContext *parseCtx);
    bool canUninstallApp(JSContext *parseCtx,
                         const std::string &appId,
                         std::string *outReason = nullptr,
                         int *outStockCode = nullptr);

    bool installAmr(JSContext *parseCtx, const std::string &amrPath, std::string &outAppId, std::string &outErr);
    bool uninstallApp(JSContext *parseCtx,
                      const std::string &appId,
                      std::string &outErr,
                      int *outStockCode = nullptr);

    struct ZipEntrySummary {
        std::string name;
        uint64_t uncompressedSize = 0;
        uint64_t compressedSize = 0;
        bool isDirectory = false;
    };

    static bool extractZipArchive(const std::string &zipPath, const std::string &destDir, std::string &outErr);
    static bool packDirectoryToZip(const std::string &srcDir,
                                   const std::string &outZipPath,
                                   int &outFileCount,
                                   size_t &outByteSize,
                                   std::string &outErr);
    static bool listZipEntries(const std::string &zipPath,
                               std::vector<ZipEntrySummary> &outEntries,
                               std::string &outErr);

private:
    bool readManifestFile(JSContext *ctx, const std::string &pkgDir, MiniAppInfo &outInfo);
    std::string computeRegistryFingerprint() const;
    mutable std::recursive_mutex mMutex;
    bool mReadOnlyStockMode = false;
    bool mCacheValid = false;
    std::string mCacheFingerprint;
    std::vector<MiniAppInfo> mCachedAllApps;
    bool mVisCacheValid = false;
    std::string mVisCacheKey;
    std::vector<AppVisibilityInfo> mCachedVisApps;
};

class ControlSocketServer {
public:
    using CommandHandler = std::function<std::string(const std::string &method,
                                                     const std::string &path,
                                                     const std::string &body)>;

    ControlSocketServer();
    ~ControlSocketServer();

    bool start(const std::string &socketPath = "/var/run/miniapp-dbg.socket",
               CommandHandler asyncHandler = nullptr);
    void stop();
    int fd() const { return mListenFd; }
    void acceptAndHandle(const CommandHandler &handler);

private:
    int mListenFd = -1;
    int mWakePipe[2] = {-1, -1};
    std::atomic<bool> mRunning{false};
    std::thread mWorkerThread;
    CommandHandler mHandler;
    std::string mSocketPath;
};

} // namespace openfalcon

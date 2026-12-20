// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon {

constexpr int kOpenFalconApiLevel = 3;
#ifndef OF_VERSION_STRING
#define OF_VERSION_STRING "0.4.3-beta.32"
#endif
constexpr const char *kOpenFalconVersion = OF_VERSION_STRING;

enum class VolumeCurveKind : uint8_t {
    LinearPercent = 0,
    Rk817Db = 1,
};

enum class CompositorTopology : uint8_t {
    Auto = 0,
    ExternalWayland = 1,
    SelfManagedWeston = 2,
    DirectDrm = 3,
    DirectFbdev = 4,
};

enum class StockSidecarBackend : uint8_t {
    Auto = 0,
    Disabled = 1,
    WaylandWlShell = 2,
    WaylandXdg = 3,
    DrmEvdev = 4,
    FbdevEvdev = 5,
};

enum class GpuBootstrapPolicy : uint8_t {
    Auto = 0,
    None = 1,
    PreloadedFwMali = 2,
    GuardedKernelModule = 3,
};

enum class DeviceRamTier : uint8_t {
    Auto = 0,
    Sub192M = 1,
    Sub256M = 2,
    Standard512M = 3,
    High1GPlus = 4,
};

const char *compositorTopologyToString(CompositorTopology v);
CompositorTopology parseCompositorTopology(const std::string &s);
const char *stockSidecarBackendToString(StockSidecarBackend v);
StockSidecarBackend parseStockSidecarBackend(const std::string &s);
const char *gpuBootstrapPolicyToString(GpuBootstrapPolicy v);
GpuBootstrapPolicy parseGpuBootstrapPolicy(const std::string &s);
const char *deviceRamTierToString(DeviceRamTier v);
DeviceRamTier parseDeviceRamTier(const std::string &s);

struct PlatformCapabilitiesConfig {
    CompositorTopology compositor = CompositorTopology::Auto;
    StockSidecarBackend stockSidecar = StockSidecarBackend::Auto;
    GpuBootstrapPolicy gpuBootstrap = GpuBootstrapPolicy::Auto;
    DeviceRamTier ramTier = DeviceRamTier::Auto;
};

struct PlatformQuirks {
    bool readOnlyStockFs = false;
    bool useStockJsapiExport = false;
    bool useStockPackageBridge = false;
    bool resolveHomeAliasFromRegistry = false;
    bool suppressSliderEcho = false;
    bool interceptStockTextEdit = false;
    bool filterSyntheticKeepAwakeTap = false;
    bool enableStockEdgeGestures = false;
    bool westonHandlesSpinRotation = false;
    bool useStockFalconSidecar = false;
    bool migrateInvertedGripHandOnce = false;
};

struct HardwareHalConfig {
    std::string backlightPath = "/sys/class/backlight/backlight/brightness";
    int backlightMax = 255;
    int backlightDefault = 65;
    int backlightDim = 12;
    std::vector<std::string> batteryPaths = {
        "/sys/class/power_supply/battery",
        "/sys/class/power_supply/rk817-battery"
    };
    std::string wifiIface = "wlan0";
    int alsaCard = 0;
    std::string alsaVolumeControl = "Master";
    std::string alsaFallbackControl = "DAC Playback Volume";
    std::string alsaCapturePcm;
    VolumeCurveKind volumeCurve = VolumeCurveKind::LinearPercent;
    int volumeRawMin = 0;
    int volumeRawMax = 255;
    int powerKeyCode = 116; // KEY_POWER
    std::vector<int> homeKeyCodes = {102}; // KEY_HOME (board profiles may add e.g. 115)
    std::vector<int> penTipKeyCodes = {183, 184}; // KEY_F13, KEY_F14
    std::vector<int> funcKeyCodes = {115, 1, 158}; // KEY_VOLUMEUP, KEY_ESC, KEY_BACK

    bool isHomeKey(int code) const {
        return std::find(homeKeyCodes.begin(), homeKeyCodes.end(), code) != homeKeyCodes.end();
    }
    bool isPenTipKey(int code) const {
        return std::find(penTipKeyCodes.begin(), penTipKeyCodes.end(), code) != penTipKeyCodes.end();
    }
    bool isFuncKey(int code) const {
        return std::find(funcKeyCodes.begin(), funcKeyCodes.end(), code) != funcKeyCodes.end();
    }
};

struct DisplayHalConfig {
    std::string drmDevice = "/dev/dri/card0";
    std::string fbDevice = "/dev/fb0";
    int drmConnectorId = -1;
    int drmBpp = 32;
    int panelRotation = 0;
    bool useTslib = false;
    std::string touchDevice;
    int tpDirection = 0;
    int tpXOffset = 0;
    int tpYOffset = 0;
    std::string videoSinkPolicy = "auto"; // "auto" | "waylandsink" | "kmssink" | "block"
    int drmOverlayPlaneId = -1;           // -1 = auto-detect unused overlay plane
};

struct MemoryPolicyConfig {
    size_t jsHeapLimitBytes = 96ULL * 1024ULL * 1024ULL;
    size_t jsStackLimitBytes = 2ULL * 1024ULL * 1024ULL;
    size_t maxIdleBackgroundApps = 2;
    size_t imageCacheMaxBytes = 32ULL * 1024ULL * 1024ULL;
    int maxImageDecodeWidth = 1600;
    int maxImageDecodeHeight = 1200;
    // Optional StockSidecar residency overrides (-1 = auto-derive from effectiveRamTier()).
    int stockSidecarIdleTimeoutSec = -1;
    int stockSidecarAbundantMemMB = -1;
    int stockSidecarPressureMemMB = -1;
    int stockSidecarCriticalMemMB = -1;
};

struct StoragePathsConfig {
    std::string tempDir = "/tmp";
    std::string sharedDir;
    std::string userStorageDir;
    std::string fontsXmlPath = "/etc/miniapp/resources/fonts/fonts.xml";
    std::vector<std::string> extraFontsXmlPaths = {
        "/oem/secondary/etc/miniapp/resources/fonts/fonts.xml",
    };
    std::vector<std::string> packageRegistryFiles = {
        "/etc/miniapp/resources/local_packages.json",
        "/oem/secondary/etc/miniapp/resources/local_packages.json",
        "/etc/miniapp/resources/local_packages_thirdparty.json",
        "/userdata/miniapp/data/mini_app/pkg/packages.json",
        "/userdisk/secondary/miniapp/data/mini_app/pkg/packages.json",
        "/userdisk/miniapp/data/mini_app/pkg/packages.json",
    };
    std::vector<std::string> packageSearchRoots = {
        "/userdisk/miniapp/data/mini_app/pkg",
        "/userdata/miniapp/data/mini_app/pkg",
        "/userdisk/secondary/miniapp/data/mini_app/pkg",
    };
    std::vector<std::string> presetPackageDirs = {
        "/etc/miniapp/resources/presetpkgs",
        "/oem/secondary/etc/miniapp/resources/presetpkgs",
    };
    std::string appDataRoot = "/userdisk/miniapp/data/mini_app/data";
    std::vector<std::string> extraAppDataRoots = {
        "/userdata/miniapp/data/mini_app/data",
        "/userdisk/secondary/miniapp/data/mini_app/data",
    };
    std::vector<std::string> stockJsapiLibs = {
        "/etc/miniapp/jsapis/libjsapi_export_core.so",
        "/oem/secondary/etc/miniapp/jsapis/libjsapi_export.so",
        "/etc/miniapp/jsapis/libjsapi_export.so",
    };
};

struct RuntimePlatformProfile {
    std::string boardId = "youdao-x3s";
    std::string platformId = "x3s_platform";
    std::string theme = "theme-x3s";
    std::string deviceModel = "Youdao Dictionary Pen X3S";
    std::string shortModel = "Youdao X3S";
    std::string osName = "OpenPenOS";
    std::string osVersion = "OpenPenOS 1.0";
    std::string fallbackSn = "OPENPENOS-X3S";
    std::string fallbackSku = "OVERHEAD_X3S_SKU_CHN_STD";
    std::string defaultFontFamily = "WenQuanYi Micro Hei";

    std::string defaultHomeAppId = "openpen-home";
    std::string topPanelAppId = "openfalcon-sysui";
    std::string stockHomeAppId;
    std::string stockTopPanelAppId;
    std::vector<std::string> protectedResidentAppIds = {"openfalcon-sysui"};
    std::vector<std::string> bootServices;
    std::vector<std::string> desktopFallbackPlatforms = {"x3s_platform"};
    std::vector<std::string> iconFallbackKeys = {"x3s_platform", "theme-coco", "default"};

    int screenWidth = 800;
    int screenHeight = 254;
    int xOffset = 0;
    int yOffset = 113;
    int surfaceWidth = 0;
    int surfaceHeight = 0;
    bool stripMode = true;
    bool supportsLeftHandMode = true;
    bool gripRightRotates180 = true;

    PlatformQuirks quirks;
    PlatformCapabilitiesConfig capabilities;
    HardwareHalConfig hal;
    DisplayHalConfig display;
    MemoryPolicyConfig memory;
    StoragePathsConfig storage;
    size_t detectedMemTotalKb = 0;
    std::vector<std::string> resolutionTrace;

    CompositorTopology effectiveCompositorTopology() const {
        if (capabilities.compositor != CompositorTopology::Auto) {
            return capabilities.compositor;
        }
        if (platformId == "y11_platform") return CompositorTopology::DirectDrm;
        if (platformId == "coco_platform" || (platformId == "melon_platform" && display.drmDevice.empty())) {
            return CompositorTopology::DirectFbdev;
        }
        if (platformId == "popcorn_platform" || platformId == "y02_1_platform" || platformId == "orange_platform") {
            return CompositorTopology::SelfManagedWeston;
        }
        return CompositorTopology::ExternalWayland;
    }

    StockSidecarBackend effectiveStockSidecarBackend() const {
        if (capabilities.stockSidecar != StockSidecarBackend::Auto) {
            return capabilities.stockSidecar;
        }
        if (!quirks.useStockFalconSidecar) return StockSidecarBackend::Disabled;
        if (platformId == "melon_pro_platform" || platformId == "olive_platform" ||
            (platformId == "melon_platform" && !display.drmDevice.empty())) {
            return StockSidecarBackend::WaylandXdg;
        }
        if (platformId == "popcorn_platform" || platformId == "y02_1_platform" || platformId == "orange_platform") {
            return StockSidecarBackend::DrmEvdev;
        }
        if (platformId == "y11_platform" || platformId == "coco_platform" ||
            (platformId == "melon_platform" && display.drmDevice.empty())) {
            return StockSidecarBackend::FbdevEvdev;
        }
        return StockSidecarBackend::WaylandWlShell;
    }

    GpuBootstrapPolicy effectiveGpuBootstrapPolicy() const {
        // On sibling Y02-1 hardware sharing youdao-x7pro-stock.json, preloaded firmware Mali always wins.
        if (platformId == "y02_1_platform" || platformId == "melon_pro_platform" || platformId == "olive_platform") {
            return GpuBootstrapPolicy::PreloadedFwMali;
        }
        if (capabilities.gpuBootstrap != GpuBootstrapPolicy::Auto) {
            return capabilities.gpuBootstrap;
        }
        if (platformId == "popcorn_platform" || platformId == "orange_platform") {
            return GpuBootstrapPolicy::GuardedKernelModule;
        }
        return GpuBootstrapPolicy::None;
    }

    DeviceRamTier effectiveRamTier(size_t memKbOverride = 0) const {
        const size_t kb = (memKbOverride > 0) ? memKbOverride : detectedMemTotalKb;
        if (capabilities.ramTier != DeviceRamTier::Auto) {
            return capabilities.ramTier;
        }
        if (kb > 0 && kb < 196608) return DeviceRamTier::Sub192M;
        if (memory.maxIdleBackgroundApps == 0 || (kb > 0 && kb <= 262144)) return DeviceRamTier::Sub256M;
        if (kb > 0 && kb <= 786432) return DeviceRamTier::Standard512M;
        return DeviceRamTier::High1GPlus;
    }

    bool isLowMemorySub256M(size_t memKbOverride = 0) const {
        const DeviceRamTier t = effectiveRamTier(memKbOverride);
        return t == DeviceRamTier::Sub192M || t == DeviceRamTier::Sub256M;
    }

    bool isProtectedResidentApp(const std::string &appId) const {
        if (appId.empty() || memory.maxIdleBackgroundApps <= 0) return false;
        if (!topPanelAppId.empty() && appId == topPanelAppId) {
            return true;
        }
        return std::find(protectedResidentAppIds.begin(),
                         protectedResidentAppIds.end(),
                         appId) != protectedResidentAppIds.end();
    }
};

using DeviceProfile = RuntimePlatformProfile;

struct AppSysUiPages {
    std::string shade = "index";
    std::string tasks;
    std::string settings;
};

struct AppIntentFilter {
    std::vector<std::string> actions;    // lowercase, e.g. "view", "edit", "pick", "share"
    std::vector<std::string> mimeTypes;  // lowercase, e.g. "text/plain", "text/*"
    std::vector<std::string> extensions; // lowercase with leading '.', e.g. ".txt", ".md"
    std::vector<std::string> schemes;    // lowercase without "://", e.g. "book"
    std::string page = "index";
    std::string label;
    int priority = 0;
};

struct AppOpenFalconManifest {
    bool present = false;
    std::string runtime;         // "" | "quickjs" | "flutter-v1" | "native-game-v1"
    std::string entry;           // Normalized relative path, e.g. "of_app/app.js" (empty => default "app.js")
    std::string role;            // "" | "app" | "launcher" | "sysui"
    AppSysUiPages sysui;
    int minApiLevel = 0;
    bool immersive = false;
    float designWidth = 0.0f;
    float designHeight = 240.0f; // Default strip design height for `spx` units
    std::string scaleMode;       // "" | "fixed-height" | "fit"
    std::vector<std::string> permissions;
    std::vector<std::string> requiresCapabilities;
    std::vector<std::string> optionalCapabilities;
    std::vector<AppIntentFilter> intents;

    bool isLauncherRole() const { return role == "launcher"; }
    bool isSysUiRole() const { return role == "sysui"; }
    bool isShellProviderRole() const { return isLauncherRole() || isSysUiRole(); }
    bool hasPermission(const std::string &perm) const {
        if (perm.empty()) return true;
        if (std::find(permissions.begin(), permissions.end(), perm) != permissions.end()) {
            return true;
        }
        if (perm == "shell.launcher" && isLauncherRole()) return true;
        if (perm == "shell.sysui" && isSysUiRole()) return true;
        if (perm == "shell.settings" && isSysUiRole() && !sysui.settings.empty()) return true;
        return false;
    }
};

struct ShellPreferences {
    std::string shellMode = "openfalcon";         // "openfalcon" | "stock"
    std::string selectedHomeAppId = "openpen-home";
    std::string selectedSysUiAppId = "openfalcon-sysui";
    std::string touchMode = "auto";               // "auto" | "standard" | "game"
    std::vector<std::string> pinnedApps;          // User keep-alive apps exempted from Clear All & idle LRU
};

const RuntimePlatformProfile &activeDeviceProfile();
void setActiveDeviceProfile(const RuntimePlatformProfile &profile);
MemoryPolicyConfig activeMemoryProfile();
std::string activeDefaultFontFamily();

std::string deriveThemeFromPlatformId(const std::string &platformId);
std::string resolveOpenFalconRootDir();
void inferModelFromSkuAndScreenForTest(const std::string &sku,
                                       const std::string &dtModel,
                                       RuntimePlatformProfile &prof);
std::string resolveAppDataDirectory(const std::string &appId, const std::string &workspaceDir = "");
std::string resolveAppTempDirectory(const std::string &appId,
                                    const RuntimePlatformProfile &prof = activeDeviceProfile());
std::string resolveSharedStorageDirectory(const RuntimePlatformProfile &prof = activeDeviceProfile());
std::string resolveUserStorageDirectory(const RuntimePlatformProfile &prof = activeDeviceProfile());
std::string resolveConfigStorageDirectory(const RuntimePlatformProfile &prof = activeDeviceProfile());
bool isBlockedUserStorageTopEntry(const std::string &name);
std::string resolveVirtualUriPath(const std::string &uriOrPath,
                                  const std::string &workspaceDir,
                                  const std::string &dataDir,
                                  const std::string &appId = "",
                                  bool *outIsVirtual = nullptr,
                                  bool *outReadOnly = nullptr);

AppOpenFalconManifest parseAppOpenFalconManifest(const std::string &workspaceDir,
                                                 std::string *outAppName = nullptr);
std::string runtimeDeviceTier(const RuntimePlatformProfile &prof = activeDeviceProfile());
std::string resolveFlutterV1AddonDir();
bool isFlutterV1AddonInstalled();
std::string resolveAddonDir(const std::string &addonId);
bool isMediaMpvV1AddonInstalled();
bool hasRuntimeCapability(const std::string &cap,
                          bool isGpuAccel = false,
                          const RuntimePlatformProfile &prof = activeDeviceProfile());
std::vector<std::string> listRuntimeCapabilities(bool isGpuAccel = false,
                                                 const RuntimePlatformProfile &prof = activeDeviceProfile());

struct ProfileDetectTestInputs {
    bool stripModeFlag = true;
    int stripOverride = -1;
    bool simulateYoudaoStockDefaults = false;
    size_t memTotalKb = 524288; // default 512 MiB
    std::string stockCfgJsonText;
    std::string sku;
    std::string dtModel;
    std::string boardProfileJsonText;
    std::string explicitProfileJsonText;
};

RuntimePlatformProfile evaluatePlatformProfileForTest(const ProfileDetectTestInputs &in);

RuntimePlatformProfile detectPlatformProfile(bool stripModeFlag,
                                             const std::string &explicitProfilePath = "",
                                             int stripOverride = -1);

std::string exportEffectiveProfileDiagJson(const RuntimePlatformProfile &prof = activeDeviceProfile());

std::string shellPrefsPath(const RuntimePlatformProfile &prof = activeDeviceProfile());
ShellPreferences loadShellPrefs(const RuntimePlatformProfile &prof = activeDeviceProfile());
bool saveShellPrefs(const ShellPreferences &prefs, const RuntimePlatformProfile &prof = activeDeviceProfile());
void applyShellPrefsToProfile(RuntimePlatformProfile &prof, const ShellPreferences &prefs);
std::string loadShellModePref(const RuntimePlatformProfile &prof = activeDeviceProfile());
bool saveShellModePref(const std::string &mode, const RuntimePlatformProfile &prof = activeDeviceProfile());
void applyShellModeToProfile(RuntimePlatformProfile &prof, const std::string &mode);
std::string loadTouchModePref(const RuntimePlatformProfile &prof = activeDeviceProfile());
bool saveTouchModePref(const std::string &mode, const RuntimePlatformProfile &prof = activeDeviceProfile());
std::string normalizeStockSettingsPage(const std::string &rawPage);

} // namespace openfalcon

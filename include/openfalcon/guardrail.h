// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "quickjs.h"
}

namespace openfalcon {

enum class GuardrailMode : uint8_t {
    Off = 0,
    Warn = 1,
    Enforce = 2,
};

enum class AppEngineChoice : uint8_t {
    Auto = 0,
    OpenFalcon = 1,
    StockSidecar = 2,
};

enum class AppGuardrailChoice : uint8_t {
    Inherit = 0,
    Enforce = 1,
    Warn = 2,
    Off = 3,
};

enum GuardrailCategoryFlags : uint32_t {
    kGuardProtectInputGrab     = 1u << 0,
    kGuardProtectSystemFs      = 1u << 1,
    kGuardProtectCoreDaemons   = 1u << 2,
    kGuardProtectDisplayHijack = 1u << 3,
    kGuardProtectAllDefault    = 0x0Fu,
};

struct AppRuntimeOverride {
    AppEngineChoice engine = AppEngineChoice::Auto;
    AppGuardrailChoice guardrail = AppGuardrailChoice::Inherit;
};

struct RuntimeGuardrailPolicy {
    GuardrailMode globalMode = GuardrailMode::Enforce;
    uint32_t categoryFlags = kGuardProtectAllDefault;
    AppEngineChoice thirdPartyPreferEngine = AppEngineChoice::StockSidecar;
    std::map<std::string, AppRuntimeOverride> perApp;
};

struct GuardrailEventRecord {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string appId;
    std::string engine;   // "openfalcon" | "stock"
    std::string action;   // "blocked" | "sanitized" | "warned"
    std::string category;
    std::string api;
    std::string target;
    std::string detail;
};

struct GuardrailStats {
    uint64_t blockedCount = 0;
    uint64_t sanitizedCount = 0;
    uint64_t warnedCount = 0;
    uint64_t reapedGrabCount = 0;
};

struct GuardrailVerdict {
    bool blocked = false;
    bool neutralizeSuccess = false; // Return code=0 empty output instead of failure (e.g. dualkey auto-launch)
    std::string category;           // input_grab, drm_hijack, adb_kill, runtime_kill, boot_or_sys_mutation
    std::string target;
    std::string reason;
};

extern std::atomic<uint8_t> g_guardrailMode;
extern std::atomic<bool> g_cmodTraceEnabled;
extern std::atomic<uint32_t> g_guardrailCategoryFlags;

inline GuardrailMode guardrailMode() {
    return static_cast<GuardrailMode>(g_guardrailMode.load(std::memory_order_relaxed));
}

inline uint32_t guardrailCategoryFlags() {
    return g_guardrailCategoryFlags.load(std::memory_order_relaxed);
}

inline bool isGuardrailEnabled() {
    return g_guardrailMode.load(std::memory_order_relaxed) != static_cast<uint8_t>(GuardrailMode::Off);
}

inline bool isGuardrailEnforcing() {
    return g_guardrailMode.load(std::memory_order_relaxed) == static_cast<uint8_t>(GuardrailMode::Enforce);
}

inline bool isCModuleTraceEnabled() {
    return g_cmodTraceEnabled.load(std::memory_order_relaxed);
}

void initGuardrailFromEnv();
void setGuardrailMode(GuardrailMode mode);
GuardrailMode parseGuardrailModeStr(const std::string &s);
const char *guardrailModeName(GuardrailMode mode);

const char *appEngineChoiceName(AppEngineChoice c);
AppEngineChoice parseAppEngineChoiceStr(const std::string &s, AppEngineChoice fallback = AppEngineChoice::Auto);
const char *appGuardrailChoiceName(AppGuardrailChoice c);
AppGuardrailChoice parseAppGuardrailChoiceStr(const std::string &s, AppGuardrailChoice fallback = AppGuardrailChoice::Inherit);

std::string runtimeGuardrailPolicyPath();
bool reloadRuntimeGuardrailPolicyFromDisk(bool force = false);
RuntimeGuardrailPolicy getRuntimeGuardrailPolicy();
bool saveRuntimeGuardrailPolicy(const RuntimeGuardrailPolicy &policy);
bool updateGlobalGuardrailPolicy(const GuardrailMode *globalMode,
                                 const uint32_t *categoryFlags,
                                 const AppEngineChoice *thirdPartyPreferEngine);
bool setAppRuntimePolicyOverride(const std::string &appId,
                                 const AppEngineChoice *engine,
                                 const AppGuardrailChoice *guardrail);
AppRuntimeOverride getAppRuntimePolicyOverride(const std::string &appId);

AppEngineChoice resolveEffectiveEngine(const std::string &appId,
                                       bool isSystemPreset,
                                       bool isOfExclusive,
                                       bool requires32BitCompat,
                                       bool stockSidecarAvailable);
GuardrailMode resolveEffectiveGuardrailMode(const std::string &appId);
void setActiveGuardrailAppContext(const std::string &appId,
                                  GuardrailMode effectiveMode,
                                  uint32_t categoryFlags);

GuardrailStats getGuardrailStats();
std::vector<GuardrailEventRecord> getRecentGuardrailEvents(size_t maxCount = 16);
void clearGuardrailEvents();

void setCModuleTraceEnabled(bool enabled);

using GuardrailToastCallback = std::function<void(const std::string &message)>;
void setGuardrailToastCallback(GuardrailToastCallback cb);

// Hardware capability probe: returns true only if kmssink and overlay planeId are valid/safe on this device.
bool probeDrmOverlayPlane(int planeId);

// Track active compositor window 180-degree flip state (left vs right grip hand) for video virtualization.
void setActiveWindowRotated180(bool rotated180);
bool isActiveWindowRotated180();

// Patch third-party plugin ELF GOT/PLT hooks (e.g. VHAL + gst_parse_launch via dlsym) and register media cleanup callbacks.
void installPluginMediaHooks(const std::string &pluginSoPath);
void forceReleasePluginMediaPipelines();
void forceReleasePluginMediaPipelinesForApp(const std::string &appId);
std::string rewriteGstPipelineForDevice(const std::string &desc);

// Shared BGRx underlay frame bridge when third-party GStreamer pipelines (e.g. shota/loli)
// run inside an active Wayland compositor without Rockchip bottom-layer waylandsink.
uint64_t getExternalVideoUnderlaySeq();
bool lockExternalVideoUnderlayFrame(const uint32_t **outArgb,
                                    int *outW,
                                    int *outH,
                                    int *outStrideBytes,
                                    uint64_t *outSeq);
void unlockExternalVideoUnderlayFrame();
void clearExternalVideoUnderlayFrame();
void setExternalVideoUnderlayWakeCallback(std::function<void()> cb);

// Classifies a shell command string (and any referenced script file on disk) for hazardous operations.
GuardrailVerdict classifyShellCommand(const std::string &cmd, const std::string &appId = "");
GuardrailVerdict classifyShellCommandForPolicy(const std::string &cmd,
                                               uint32_t categoryFlags,
                                               const std::string &appId = "");
bool isProtectedSystemMutationPath(const std::string &rawPath, std::string *reasonOut = nullptr);
void setGuardrailProtectedPackageIds(const std::vector<std::string> &ids);
bool isProtectedMiniAppPackagePath(const std::string &rawPath, std::string *reasonOut = nullptr);

// Checks whether a filesystem mutation (write/mkdir/rm/unlink/rename) is confined outside protected system/runtime paths.
bool checkFsMutationAllowed(const std::string &appId,
                            const std::string &dataDir,
                            const std::string &apiName,
                            const std::string &resolvedPath,
                            std::string &outReason,
                            bool recordIfBlocked = true);

// Records a guardrail event into the in-memory diagnostic ring and triggers a non-intrusive toast on first block.
void recordGuardrailEvent(const std::string &appId,
                          const std::string &category,
                          const std::string &api,
                          const std::string &action,
                          const std::string &target,
                          const std::string &reason,
                          const std::string &engine = "openfalcon");

// Reaps stray background `evtest --grab` / `shota_dualkey` / `loli_dualkey` daemons so physical keys stay responsive.
int reapStrayInputGrabs(const std::string &callerReason = "startup");

// Hook registered on JSRuntime via JS_SetCModulePostInitFunc.
// Introspects exported symbols for /mod-diag, wraps dangerous external CModule methods with guardrails,
// and attaches optional non-intrusive call tracing.
int onCModuleInitialized(JSContext *ctx, JSModuleDef *m, void *opaque);

// Diagnostic JSON exports for /guardrail, /mod-diag, /doctor, and /trace.
std::string exportGuardrailDiagJson(size_t tail = 50, bool clear = false);
std::string exportGuardrailSummaryJson();
std::string exportCModuleSchemasJson(const std::string &appId);
std::string exportCModuleTraceJson(size_t tail = 50, bool clear = false);

} // namespace openfalcon

// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

extern "C" {
#include "quickjs.h"
}

namespace openfalcon {

enum class GuardrailMode : uint8_t {
    Off = 0,
    Warn = 1,
    Enforce = 2,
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

inline GuardrailMode guardrailMode() {
    return static_cast<GuardrailMode>(g_guardrailMode.load(std::memory_order_relaxed));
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
std::string rewriteGstPipelineForDevice(const std::string &desc);

// Classifies a shell command string (and any referenced script file on disk) for hazardous operations.
GuardrailVerdict classifyShellCommand(const std::string &cmd, const std::string &appId = "");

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
                          const std::string &reason);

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

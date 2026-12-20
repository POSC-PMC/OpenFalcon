// SPDX-License-Identifier: MIT
#pragma once

#include "openfalcon/platform_config.h"

#include <cstdint>
#include <string>
#include <vector>

namespace openfalcon {

// Tiered StockSidecar retention thresholds (KB / ms).
// abundantIdleTimeoutMs == 0 means infinite warm residency while MemAvailable >= abundantMemKB.
struct StockSidecarThresholds {
    DeviceRamTier ramTier = DeviceRamTier::High1GPlus;
    long abundantMemKB = 280L * 1024L;
    int64_t abundantIdleTimeoutMs = 0;
    long pressureMemKB = 150L * 1024L;
    int64_t pressureIdleTimeoutMs = 300LL * 1000LL;
    long criticalMemKB = 120L * 1024L;
    long heavySubEngineCoexistMemKB = 260L * 1024L;
};

struct StockSidecarEvalInput {
    bool sidecarAlive = false;
    bool stockInForeground = false;
    bool stockShellMode = false;
    bool overlayPinned = false;
    bool playingAudio = false;
    bool imeVoiceRecording = false;
    bool imeOcrCapturing = false;
    bool heavySubEngineLaunching = false;
    bool hasBackStackStockSession = false;
    bool hasKeepAlivePinnedStockSession = false;
    long memAvailableKB = -1;
    int64_t hiddenElapsedMs = 0;
    StockSidecarThresholds thresholds;
};

struct StockSidecarEvalDecision {
    bool shouldHibernate = false;
    bool resetHiddenTimer = false;
    const char *reason = "";
    int64_t nextCheckAfterMs = -1; // -1 = no timer wakeup needed
};

StockSidecarThresholds resolveStockSidecarThresholds(const RuntimePlatformProfile &prof);
StockSidecarEvalDecision evaluateStockSidecarRetention(const StockSidecarEvalInput &in);

struct RegisteredAddonInfo {
    std::string id;
    std::string dir;
    std::string layout; // "canonical" | "legacy" | "env" | "dev" | "missing"
    std::string version;
    std::string channel;
    std::string entryBin;
    bool installed = false;
    bool isSymlink = false;
};

struct GpuRuntimePaths {
    std::string rootDir;
    std::string maliLibDir;
    std::string gpuLibDir;
    bool hasHeadlessEgl = false;
};

struct BookwormLoaderPaths {
    std::string baseDir;
    std::string libDir;
    std::string ldLinuxPath;
    bool valid = false;
};

RegisteredAddonInfo inspectRegisteredAddon(const std::string &addonId,
                                           const std::string &modDir = {},
                                           const std::string &exeDir = {});
std::string resolveRegisteredAddonDir(const std::string &addonId,
                                      const std::string &modDir = {},
                                      const std::string &exeDir = {});
std::vector<std::string> resolveRegisteredExtraLibsDirs(const std::string &modDir = {},
                                                        const std::string &exeDir = {});
GpuRuntimePaths resolveGpuRuntimePaths(const std::string &modDir = {},
                                       const std::string &exeDir = {});
BookwormLoaderPaths resolveBookwormCompatLoader(const std::string &modDir = {},
                                                const std::string &exeDir = {});
std::string resolveRuntimeWorkerBinary(const char *envVar,
                                       const char *binName,
                                       const std::string &modDir = {},
                                       const std::string &exeDir = {});
std::string resolveStockSidecarPreloadSo(const std::string &modDir = {},
                                         const std::string &exeDir = {});
std::string ensureScopedRuntimeTempDir();
std::string exportRegisteredAddonsDiagJson(const std::string &modDir = {},
                                           const std::string &exeDir = {});

} // namespace openfalcon

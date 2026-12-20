// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace openfalcon {

using VhalFbUpdateCallback = std::function<void(uint32_t yOffset)>;
using VhalFbActiveCallback = std::function<void(bool active)>;

// Configure an external shared memfd to back virtual /dev/fb0 (e.g. in OF_DISPLAY=shm_proxy).
// If not configured externally, VHAL lazily creates an internal memfd when a plugin opens
// /dev/fb0 on a device where /dev/fb0 does not physically exist.
void vhalConfigureExternalVfb(int memfd,
                              int width,
                              int height,
                              VhalFbUpdateCallback onUpdate = nullptr,
                              VhalFbActiveCallback onActiveChange = nullptr);

// When enabled (inside the isolated sub-engine process), VHAL also patches file/exec symbols
// in the sub-engine's private C++ runtime (e.g. compat32 libstdc++.so.6) so C++ std::ifstream /
// std::filesystem hardware probes are also intercepted.
void vhalSetSubEngineMode(bool enabled);

// Set / read current appId for VHAL audit attribution.
void vhalSetCurrentAppId(const std::string &appId);
std::string vhalCurrentAppId();
void vhalSetForegroundAppId(const std::string &appId);
void vhalRegisterModuleAddressRange(uintptr_t start, uintptr_t end, const std::string &appId);
void vhalClearModuleAddressRangesForApp(const std::string &appId);
void vhalResetThreadPluginAppId();
std::string vhalResolveCallerAppId(const void *retAddr);
void vhalNotifyLogicalTouch(int phase, int lx, int ly, int screenW, int screenH);
void vhalCleanupForSessionClosing(const std::string &appId);

// Patch third-party plugin ELF GOT/PLT tables for VHAL interception:
// - Layer 2: popen, pclose, system, execvp, execlp, execl (guardrails + cmd translation)
// - Layer 3: open, open64, openat, fopen, fopen64, stat*, lstat*, access, ioctl, close, dlopen, dlsym
void installPluginVhalHooks(const std::string &pluginSoPath, const std::string &ownerAppId = "");

// Intercept GST pipelines from plugin dlsym("gst_parse_launch") lookups.
void *vhalLookupPluginDlsym(void *handle, const char *symbol);

// Record and inspect the VHAL hardware access audit ring buffer.
void recordVhalAudit(const std::string &op,
                     const std::string &target,
                     const std::string &resolved,
                     const std::string &action,
                     int errNo = 0);

std::string exportVhalAuditJsonArray(size_t tail = 48, bool clear = false);
std::string exportVhalStatsJsonObject();

} // namespace openfalcon

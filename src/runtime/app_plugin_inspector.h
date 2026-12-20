// SPDX-License-Identifier: MIT
#pragma once

#if !defined(OF_DISPLAY_SHM_PROXY)

#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"

#include <cstdint>
#include <string>

namespace openfalcon::runtime_internal {

enum class SubEngineKind : uint8_t {
    None = 0,
    Compat32Uclibc = 1,
    Compat32Glibc = 2,
    FlutterV1 = 3,
    StockFalcon = 4,
    Compat64Glibc = 5,
    NativeGameV1 = 6,
};

struct SubEngineCandidate {
    bool needed = false;
    SubEngineKind kind = SubEngineKind::None;
    std::string libcKind;
    std::string compatBaseDir;
    std::string binPath;
    std::string libDir;
    std::string ldLinuxPath;
    std::string guardTitle;
    std::string guardDetail;
};

struct AppBinaryProfile {
    std::string workspaceDir;
    int64_t dirMtimeSec = 0;
    int64_t dirMtimeNsec = 0;
    SubEngineCandidate subEngine;
    bool hasExclusiveDrmTakeover = false;
    bool hasHostVhalVideoPlugin = false;
    int maxPluginGlibcMinor = 0;
    int maxPluginGlibcxxPatch = 0;
};

// Single-pass cached scanner combining ELF ABI detection, exclusive DRM takeover
// check (bounded 64KB chunk streaming), and Host VHAL video plugin detection.
AppBinaryProfile inspectAppBinaryProfile(const std::string &workspaceDir,
                                         const openfalcon::AppOpenFalconManifest &ofManifest,
                                         const std::string &appNameForUi,
                                         const openfalcon::RuntimePlatformProfile &profile);

void invalidateAppBinaryProfileCache(const std::string &workspaceDir = {});

std::string exportAppPluginCacheDiagJson();

} // namespace openfalcon::runtime_internal

#endif // !defined(OF_DISPLAY_SHM_PROXY)

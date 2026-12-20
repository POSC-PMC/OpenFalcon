// SPDX-License-Identifier: MIT
#pragma once

#include <string>

namespace openfalcon {

struct RuntimeEnvConfig {
    std::string rootDir;
    std::string configDir;
    std::string storageDir;
    std::string addonsDir;
    std::string extraLibsDir;
    std::string gpuRuntimeDir;
    std::string profilePath;
    std::string platformIdOverride;
    std::string screenWidthOverride;
    std::string screenHeightOverride;
    std::string designHeightOverride;
    std::string fontFamilyOverride;
    std::string rendererOverride;
    std::string dirtyRectOverride;
    std::string textAtlasOverride;
    std::string subpixelTextOverride;
    std::string subengineDmaBufOverride;
    std::string westonTransformOverride;
    std::string gripHandOverride;
    std::string socketPath;
    std::string extraSocketPath;
    std::string agentSocketPath;
    std::string bootApp;
    std::string guardrailMode;
    std::string compatAuditMode;
    std::string compatAuditFile;
    std::string traceJsapi;
    std::string replayJsapi;
    std::string traceCmod;
    std::string jsLogVerbose;
    std::string keepAwake;
    std::string windowed;
    std::string noMpv;
    std::string noGst;
    std::string noFfmpeg;
    std::string forceEnableVideo;
    std::string videoSinkOverride;
    std::string stockSidecarEnabled;
    std::string stockSidecarMode;
    std::string stockSidecarIdleSec;
    std::string stockSidecarPressureMb;
    std::string stockPlatformId;
    std::string stockHomeId;
    std::string stockPanelId;
    std::string stockDrmDev;
    std::string stockTouchDev;
    std::string stockDbgSocket;
    std::string compat32UclibcBin;
    std::string compat32GlibcBin;
    std::string compat64GlibcBin;
    std::string compatFlutterV1Dir;
    std::string openpenAiSock;
};

// Reads a fresh snapshot of all recognized OPENFALCON_* / OF_* / OPENPEN_* environment variables.
RuntimeEnvConfig readRuntimeEnvSnapshot();

// Serializes all currently-set OPENFALCON_*, OF_*, OPENPEN_*, WAYLAND_DISPLAY, and XDG_RUNTIME_DIR
// variables into a JSON object for runtime diagnostics (`miniapp_cli profile-diag`).
std::string dumpActiveOpenFalconEnvJson();

} // namespace openfalcon

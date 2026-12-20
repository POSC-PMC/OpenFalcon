// SPDX-License-Identifier: MIT
#include "openfalcon/runtime_env.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

extern char **environ;

namespace openfalcon {

namespace {

std::string getEnvStr(const char *name) {
    if (!name || !name[0]) return {};
    const char *v = std::getenv(name);
    return (v && v[0]) ? std::string(v) : std::string();
}

std::string escapeJson(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool isRelevantDiagEnvKey(const std::string &k) {
    return k.rfind("OPENFALCON_", 0) == 0 ||
           k.rfind("OF_", 0) == 0 ||
           k.rfind("OPENPEN_", 0) == 0 ||
           k == "WAYLAND_DISPLAY" ||
           k == "XDG_RUNTIME_DIR";
}

} // namespace

RuntimeEnvConfig readRuntimeEnvSnapshot() {
    RuntimeEnvConfig c;
    c.rootDir = getEnvStr("OPENFALCON_ROOT");
    c.configDir = getEnvStr("OPENFALCON_CONFIG_DIR");
    c.storageDir = getEnvStr("OPENFALCON_STORAGE_DIR");
    c.addonsDir = getEnvStr("OPENFALCON_ADDONS_DIR");
    c.extraLibsDir = getEnvStr("OPENFALCON_EXTRA_LIBS_DIR");
    c.gpuRuntimeDir = getEnvStr("OPENFALCON_GPU_RUNTIME");
    c.profilePath = getEnvStr("OPENFALCON_PROFILE");
    c.platformIdOverride = getEnvStr("OPENFALCON_PLATFORM_ID");
    c.screenWidthOverride = getEnvStr("OPENFALCON_SCREEN_WIDTH");
    c.screenHeightOverride = getEnvStr("OPENFALCON_SCREEN_HEIGHT");
    c.designHeightOverride = getEnvStr("OPENFALCON_DESIGN_HEIGHT");
    c.fontFamilyOverride = getEnvStr("OPENFALCON_FONT_FAMILY");
    c.rendererOverride = getEnvStr("OPENFALCON_RENDERER");
    c.dirtyRectOverride = getEnvStr("OPENFALCON_DIRTY_RECT");
    c.textAtlasOverride = getEnvStr("OPENFALCON_TEXT_ATLAS");
    c.subpixelTextOverride = getEnvStr("OPENFALCON_SUBPIXEL_TEXT");
    c.subengineDmaBufOverride = getEnvStr("OPENFALCON_SUBENGINE_DMABUF");
    c.westonTransformOverride = getEnvStr("OPENFALCON_WESTON_TRANSFORM");
    c.gripHandOverride = getEnvStr("OPENFALCON_GRIP_HAND");
    c.socketPath = getEnvStr("OPENFALCON_SOCKET");
    c.extraSocketPath = getEnvStr("OPENFALCON_EXTRA_SOCKET");
    c.agentSocketPath = getEnvStr("OPENFALCON_AGENT_SOCKET");
    c.bootApp = getEnvStr("OPENFALCON_BOOT_APP");
    c.guardrailMode = getEnvStr("OPENFALCON_GUARDRAIL");
    c.compatAuditMode = getEnvStr("OPENFALCON_COMPAT_AUDIT");
    c.compatAuditFile = getEnvStr("OPENFALCON_COMPAT_AUDIT_FILE");
    c.traceJsapi = getEnvStr("OPENFALCON_TRACE_JSAPI");
    c.replayJsapi = getEnvStr("OPENFALCON_REPLAY_JSAPI");
    c.traceCmod = getEnvStr("OPENFALCON_TRACE_CMOD");
    c.jsLogVerbose = getEnvStr("OPENFALCON_JS_LOG");
    c.keepAwake = getEnvStr("OPENFALCON_KEEP_AWAKE");
    c.windowed = getEnvStr("OPENFALCON_WINDOWED");
    c.noMpv = getEnvStr("OPENFALCON_NO_MPV");
    c.noGst = getEnvStr("OPENFALCON_NO_GST");
    c.noFfmpeg = getEnvStr("OPENFALCON_NO_FFMPEG");
    c.forceEnableVideo = getEnvStr("OPENFALCON_FORCE_ENABLE_VIDEO");
    c.videoSinkOverride = getEnvStr("OPENFALCON_VIDEO_SINK");
    c.stockSidecarEnabled = getEnvStr("OPENFALCON_STOCK_SIDECAR");
    c.stockSidecarMode = getEnvStr("OPENFALCON_STOCK_SIDECAR_MODE");
    c.stockSidecarIdleSec = getEnvStr("OPENFALCON_STOCK_SIDECAR_IDLE_SEC");
    c.stockSidecarPressureMb = getEnvStr("OPENFALCON_STOCK_SIDECAR_PRESSURE_MB");
    c.stockPlatformId = getEnvStr("OPENFALCON_STOCK_PLATFORM_ID");
    c.stockHomeId = getEnvStr("OPENFALCON_STOCK_HOME_ID");
    c.stockPanelId = getEnvStr("OPENFALCON_STOCK_PANEL_ID");
    c.stockDrmDev = getEnvStr("OPENFALCON_STOCK_DRM_DEV");
    c.stockTouchDev = getEnvStr("OPENFALCON_STOCK_TOUCH_DEV");
    c.stockDbgSocket = getEnvStr("OPENFALCON_STOCK_DBG_SOCKET");
    c.compat32UclibcBin = getEnvStr("OPENFALCON_COMPAT32_UCLIBC_BIN");
    c.compat32GlibcBin = getEnvStr("OPENFALCON_COMPAT32_GLIBC_BIN");
    c.compat64GlibcBin = getEnvStr("OPENFALCON_COMPAT64_GLIBC_BIN");
    c.compatFlutterV1Dir = getEnvStr("OPENFALCON_COMPAT_FLUTTER_V1_DIR");
    c.openpenAiSock = getEnvStr("OPENPEN_AI_SOCK");
    return c;
}

std::string dumpActiveOpenFalconEnvJson() {
    std::vector<std::pair<std::string, std::string>> entries;
    if (environ) {
        for (char **ep = environ; *ep; ++ep) {
            const char *eq = std::strchr(*ep, '=');
            if (!eq) continue;
            std::string k(*ep, static_cast<size_t>(eq - *ep));
            if (!isRelevantDiagEnvKey(k)) continue;
            std::string v(eq + 1);
            entries.emplace_back(std::move(k), std::move(v));
        }
    }
    std::sort(entries.begin(), entries.end());
    std::string out = "{";
    for (size_t i = 0; i < entries.size(); ++i) {
        if (i > 0) out += ",";
        out += "\"" + escapeJson(entries[i].first) + "\":\"" + escapeJson(entries[i].second) + "\"";
    }
    out += "}";
    return out;
}

} // namespace openfalcon

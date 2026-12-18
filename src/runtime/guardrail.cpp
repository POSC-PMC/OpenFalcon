// SPDX-License-Identifier: MIT
#include "openfalcon/guardrail.h"
#include "jquick/jquick_json.h"
#include "openfalcon/dom_bridge.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/renderer.h"
#include "openfalcon/vhal.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#if defined(__linux__)
#include <elf.h>
#include <link.h>
#include <sys/mman.h>
#endif
#include <fstream>
#include <map>
#include <mutex>
#include <pthread.h>
#include <set>
#include <unordered_set>
#include <signal.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {

std::atomic<uint8_t> g_guardrailMode{static_cast<uint8_t>(GuardrailMode::Enforce)};
std::atomic<bool> g_cmodTraceEnabled{false};
std::atomic<uint32_t> g_guardrailCategoryFlags{kGuardProtectAllDefault};

namespace {

struct GuardrailEventEntry {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string appId;
    std::string engine = "openfalcon";
    std::string category;
    std::string api;
    std::string action;
    std::string target;
    std::string reason;
};

struct CModuleTraceEntry {
    uint64_t seq = 0;
    int64_t timestampMs = 0;
    std::string appId;
    std::string memberPath;
    std::string argsJson;
    std::string resultJson;
    int64_t durationUs = 0;
    bool blocked = false;
    bool isException = false;
};

struct CModuleSchemaInfo {
    std::string moduleName;
    bool external = false;
    std::map<std::string, std::string> exports; // exportName -> kind / member list
};

std::mutex g_guardMutex;
std::deque<GuardrailEventEntry> g_guardEvents;
uint64_t g_nextGuardSeq = 1;
uint64_t g_totalBlockedCount = 0;
uint64_t g_totalSanitizedCount = 0;
uint64_t g_totalWarnedCount = 0;
uint64_t g_totalReapedGrabCount = 0;
std::set<std::pair<std::string, std::string>> g_toastedCategories;
GuardrailToastCallback g_toastCb;

std::mutex g_policyMutex;
RuntimeGuardrailPolicy g_policy;
std::string g_activeGuardAppId;
struct timespec g_lastPolicyMtim{0, 0};
off_t g_lastPolicySize = -1;
bool g_hasPolicyStat = false;

std::mutex g_cmodDiagMutex;
// key: appId -> moduleName -> CModuleSchemaInfo
std::map<std::string, std::map<std::string, CModuleSchemaInfo>> g_cmodSchemas;
std::deque<CModuleTraceEntry> g_cmodTraceRing;
uint64_t g_nextCmodTraceSeq = 1;

std::once_flag g_drmProbeOnce;
bool g_drmPlane75Valid = false;
std::string g_drmProbeDetail;

std::atomic<bool> g_windowRotated180{false};
std::string resolveRealOrNearestParent(const std::string &path);

enum class VideoSinkKind : uint8_t {
    Blocked = 0,
    WaylandBottom = 1,
    KmsOverlay = 2,
    AppSinkUnderlay = 3,
};

struct VideoProbeFacts {
    bool hasKmsSink = false;
    bool hasWaylandSink = false;
    bool hasRockchipWaylandLayer = false;
    bool mppHasRotation = false;
    bool hasPlane75Free = false;
    int preferredFreePlaneId = -1;
    int activePrimaryPlaneId = -1;
    std::map<int, std::pair<bool, std::string>> planes; // id -> (busy, name)
    std::string planesSeen;
};

struct ResolvedVideoBackend {
    VideoSinkKind kind = VideoSinkKind::Blocked;
    int kmsPlaneId = -1;
    bool mppHasRotation = false;
    std::string summary = "block";
};

bool binaryFileContainsLiteral(const std::string &path, const char *needle) {
    if (path.empty() || !needle || !needle[0]) return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::string buf((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return buf.find(needle) != std::string::npos;
}

std::string findGstPluginPath(const char *soName) {
    static const char *kDirs[] = {
        "/usr/lib/gstreamer-1.0",
        "/usr/lib/aarch64-linux-gnu/gstreamer-1.0",
        "/usr/lib/arm-linux-gnueabihf/gstreamer-1.0",
    };
    for (const char *d : kDirs) {
        std::string p = std::string(d) + "/" + soName;
        struct stat st{};
        if (::stat(p.c_str(), &st) == 0) return p;
    }
    return {};
}

bool hasActiveWaylandCompositorSocket() {
    const char *wlDpy = std::getenv("WAYLAND_DISPLAY");
    const char *xdgDir = std::getenv("XDG_RUNTIME_DIR");
    if (wlDpy && wlDpy[0] && xdgDir && xdgDir[0]) {
        std::string p = (wlDpy[0] == '/') ? std::string(wlDpy)
                                          : (std::string(xdgDir) + "/" + wlDpy);
        struct stat st{};
        if (::stat(p.c_str(), &st) == 0) return true;
    }
    static const char *kSocks[] = {
        "/tmp/of-wayland/wayland-of-0",
        "/var/run/wayland-0",
        "/run/wayland-0",
        "/tmp/wayland-0",
    };
    for (const char *s : kSocks) {
        struct stat st{};
        if (::stat(s, &st) == 0) return true;
    }
    return false;
}

const VideoProbeFacts &probeVideoFacts() {
    static std::once_flag sOnce;
    static VideoProbeFacts sFacts;
    std::call_once(sOnce, []() {
        const std::string kmsPath = findGstPluginPath("libgstkms.so");
        const std::string wlPath = findGstPluginPath("libgstwaylandsink.so");
        const std::string mppPath = findGstPluginPath("libgstrockchipmpp.so");

        sFacts.hasKmsSink = !kmsPath.empty();
        sFacts.hasWaylandSink = !wlPath.empty() && hasActiveWaylandCompositorSocket();
        sFacts.hasRockchipWaylandLayer =
            sFacts.hasWaylandSink && binaryFileContainsLiteral(wlPath, "GstWlWindowLayer");
        sFacts.mppHasRotation =
            !mppPath.empty() && binaryFileContainsLiteral(mppPath, "Rotate angle");

        std::ifstream ifs("/sys/kernel/debug/dri/0/state");
        if (ifs.is_open()) {
            int curPlaneId = -1;
            std::string curPlaneName;
            bool curBusy = false;
            auto flushPlane = [&]() {
                if (curPlaneId < 0) return;
                sFacts.planes[curPlaneId] = {curBusy, curPlaneName};
                if (!sFacts.planesSeen.empty()) sFacts.planesSeen += ",";
                sFacts.planesSeen += std::to_string(curPlaneId);
                if (curPlaneId == 75 && !curBusy) {
                    sFacts.hasPlane75Free = true;
                }
                if (curBusy && sFacts.activePrimaryPlaneId < 0) {
                    sFacts.activePrimaryPlaneId = curPlaneId;
                }
                curPlaneId = -1;
                curPlaneName.clear();
                curBusy = false;
            };
            std::string line;
            while (std::getline(ifs, line)) {
                if (line.rfind("plane[", 0) == 0) {
                    flushPlane();
                    size_t rb = line.find(']');
                    if (rb != std::string::npos) {
                        curPlaneId = std::atoi(line.c_str() + 6);
                        size_t col = line.find(':', rb);
                        if (col != std::string::npos) {
                            curPlaneName = line.substr(col + 1);
                            while (!curPlaneName.empty() && (curPlaneName.front() == ' ' || curPlaneName.front() == '\t')) {
                                curPlaneName.erase(curPlaneName.begin());
                            }
                        }
                    }
                } else if (line.rfind("crtc[", 0) == 0 || line.rfind("connector[", 0) == 0) {
                    flushPlane();
                } else if (curPlaneId >= 0) {
                    std::string trimmed = line;
                    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
                        trimmed.erase(trimmed.begin());
                    }
                    if (trimmed.rfind("crtc=", 0) == 0 && trimmed != "crtc=(null)") {
                        curBusy = true;
                    } else if (trimmed.rfind("fb=", 0) == 0 && trimmed != "fb=0") {
                        curBusy = true;
                    }
                }
            }
            flushPlane();
        }

        {
            // Prefer Rockchip Cluster/Esmart full-scaler overlay planes before Smart planes; use plane 75 only as same-tier tiebreaker.
            int bestTier = 99;
            int bestId = -1;
            for (const auto &kv : sFacts.planes) {
                if (kv.second.first) continue; // skip busy planes
                const std::string &nm = kv.second.second;
                int tier = 3;
                if (nm.find("Cluster") != std::string::npos) tier = 0;
                else if (nm.find("Esmart") != std::string::npos) tier = 1;
                else if (nm.find("Smart") != std::string::npos) tier = 2;
                if (tier < bestTier || (tier == bestTier && kv.first == 75)) {
                    bestTier = tier;
                    bestId = kv.first;
                }
            }
            sFacts.preferredFreePlaneId = bestId;
        }
    });
    return sFacts;
}

ResolvedVideoBackend resolveVideoBackend() {
    ResolvedVideoBackend out;
    const VideoProbeFacts &facts = probeVideoFacts();
    out.mppHasRotation = facts.mppHasRotation;

    const auto &prof = activeDeviceProfile();
    std::string policy = prof.display.videoSinkPolicy;
    if (const char *env = std::getenv("OPENFALCON_VIDEO_SINK")) {
        if (env[0]) policy = env;
    }
    for (char &c : policy) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (policy.empty()) policy = "auto";

    auto pickKmsPlane = [&]() -> int {
        if (!facts.hasKmsSink) return -1;
        int cfgPlane = prof.display.drmOverlayPlaneId;
        if (cfgPlane > 0) {
            auto it = facts.planes.find(cfgPlane);
            if (it == facts.planes.end()) {
                return facts.planes.empty() ? cfgPlane : -1;
            }
            if (!it->second.first) return cfgPlane;
            return -1;
        }
        return facts.preferredFreePlaneId;
    };

    if (policy == "block" || policy == "off" || policy == "none") {
        out.kind = VideoSinkKind::Blocked;
        out.summary = "block";
        return out;
    }
    if (policy == "wayland" || policy == "waylandsink") {
        if (facts.hasRockchipWaylandLayer) {
            out.kind = VideoSinkKind::WaylandBottom;
            out.summary = "waylandsink";
        } else {
            out.kind = VideoSinkKind::Blocked;
            out.summary = "block(no-waylandsink-layer)";
        }
        return out;
    }
    if (policy == "kms" || policy == "kmssink") {
        int pid = pickKmsPlane();
        if (pid > 0) {
            out.kind = VideoSinkKind::KmsOverlay;
            out.kmsPlaneId = pid;
            out.summary = "kmssink:plane-" + std::to_string(pid);
        } else {
            out.kind = VideoSinkKind::Blocked;
            out.summary = "block(no-kms-plane)";
        }
        return out;
    }

    if (policy == "appsink" || policy == "underlay" || policy == "appsink-underlay") {
        out.kind = VideoSinkKind::AppSinkUnderlay;
        out.summary = "appsink-underlay";
        return out;
    }

    // "auto":
    // 1. Prefer virtualized appsink underlay when a Wayland compositor owns the display
    //    so portrait DRM pipelines composite cleanly at exact <hole> geometry;
    // 2. Else free KMS overlay plane when no Wayland compositor owns /dev/dri/card0;
    // 3. Else virtualized appsink underlay fallback.
    const bool wlActive = hasActiveWaylandCompositorSocket();
    if (wlActive) {
        out.kind = VideoSinkKind::AppSinkUnderlay;
        out.summary = "appsink-underlay";
        return out;
    }
    int pid = pickKmsPlane();
    if (pid > 0) {
        out.kind = VideoSinkKind::KmsOverlay;
        out.kmsPlaneId = pid;
        out.summary = "kmssink:plane-" + std::to_string(pid);
        return out;
    }
    out.kind = VideoSinkKind::AppSinkUnderlay;
    out.summary = "appsink-underlay";
    return out;
}

void replaceAllInStr(std::string &s, const std::string &from, const std::string &to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

void replaceOrStripKmsPlaneId(std::string &s, int replacementPlaneId) {
    const std::string key = "plane-id=";
    size_t pos = 0;
    while ((pos = s.find(key, pos)) != std::string::npos) {
        size_t valStart = pos + key.size();
        size_t valEnd = valStart;
        while (valEnd < s.size() && std::isdigit(static_cast<unsigned char>(s[valEnd]))) {
            ++valEnd;
        }
        if (valEnd == valStart) {
            pos = valStart;
            continue;
        }
        if (replacementPlaneId > 0) {
            const std::string rep = std::to_string(replacementPlaneId);
            s.replace(valStart, valEnd - valStart, rep);
            pos = valStart + rep.size();
        } else {
            size_t eraseStart = pos;
            if (eraseStart > 0 && s[eraseStart - 1] == ' ') {
                --eraseStart;
            }
            s.erase(eraseStart, valEnd - eraseStart);
            pos = eraseStart;
        }
    }
}

void stripQuarterTurnVideoFlipElements(std::string &s) {
    size_t pos = 0;
    while ((pos = s.find("videoflip", pos)) != std::string::npos) {
        const bool okLeft = (pos == 0) || !std::isalnum(static_cast<unsigned char>(s[pos - 1]));
        const size_t afterName = pos + 9;
        const bool okRight = (afterName == s.size()) ||
                             std::isspace(static_cast<unsigned char>(s[afterName])) ||
                             s[afterName] == '!';
        if (!okLeft || !okRight) {
            pos = afterName;
            continue;
        }

        // Find enclosing GStreamer pipeline element boundaries (`!` or quote delimiter)
        size_t stageStart = pos;
        while (stageStart > 0) {
            char c = s[stageStart - 1];
            if (c == '!' || c == '"' || c == '\'') break;
            --stageStart;
        }
        size_t stageEnd = afterName;
        while (stageEnd < s.size()) {
            char c = s[stageEnd];
            if (c == '!' || c == '"' || c == '\'') break;
            ++stageEnd;
        }

        const std::string stage = s.substr(stageStart, stageEnd - stageStart);
        const bool isQuarterTurn =
            (stage.find("video-direction=90l") != std::string::npos) ||
            (stage.find("video-direction=90r") != std::string::npos) ||
            (stage.find("method=1") != std::string::npos) ||
            (stage.find("method=3") != std::string::npos) ||
            (stage.find("method=clockwise") != std::string::npos) ||
            (stage.find("method=counterclockwise") != std::string::npos);
        if (!isQuarterTurn) {
            pos = stageEnd;
            continue;
        }

        if (stageEnd < s.size() && s[stageEnd] == '!') {
            size_t eraseEnd = stageEnd + 1;
            while (eraseEnd < s.size() && (s[eraseEnd] == ' ' || s[eraseEnd] == '\t')) {
                ++eraseEnd;
            }
            size_t eraseStart = pos;
            s.erase(eraseStart, eraseEnd - eraseStart);
            pos = eraseStart;
        } else {
            size_t eraseStart = stageStart;
            if (eraseStart > 0 && s[eraseStart - 1] == '!') {
                --eraseStart;
                while (eraseStart > 0 && (s[eraseStart - 1] == ' ' || s[eraseStart - 1] == '\t')) {
                    --eraseStart;
                }
            }
            size_t eraseEnd = stageEnd;
            while (eraseEnd > eraseStart && (s[eraseEnd - 1] == ' ' || s[eraseEnd - 1] == '\t')) {
                --eraseEnd;
            }
            s.erase(eraseStart, eraseEnd - eraseStart);
            pos = eraseStart;
        }
    }
}

std::string rewriteGstPipelineForDeviceImpl(const std::string &desc) {
    if (desc.empty()) return desc;
    const ResolvedVideoBackend vb = resolveVideoBackend();
    if (vb.kind == VideoSinkKind::Blocked) return desc;
    if (desc.find("kmssink") == std::string::npos) {
        if (!vb.mppHasRotation && desc.find("fakesink") != std::string::npos &&
            desc.find("mppvideodec rotation=") != std::string::npos) {
            std::string out = desc;
            replaceAllInStr(out, "mppvideodec rotation=270", "mppvideodec");
            replaceAllInStr(out, "mppvideodec rotation=90", "mppvideodec");
            replaceAllInStr(out, "mppvideodec rotation=180", "mppvideodec");
            replaceAllInStr(out, "mppvideodec rotation=0", "mppvideodec");
            return out;
        }
        return desc;
    }

    ::setenv("GST_VIDEO_FLIP_USE_RGA", "1", 0);
    const bool rot180 = isActiveWindowRotated180();
    std::string out = desc;

    if (vb.kind == VideoSinkKind::WaylandBottom) {
        const bool hadRotate270 = (out.find("rotation=270") != std::string::npos) ||
                                  (out.find("video-direction=90l") != std::string::npos);
        replaceAllInStr(out, "mppvideodec rotation=270",
                        rot180 ? "mppvideodec ! videoflip video-direction=180 qos=false" : "mppvideodec");
        replaceAllInStr(out, "videoconvert ! videoflip video-direction=90l qos=false ! ",
                        rot180 ? "videoconvert ! videoflip video-direction=180 qos=false ! " : "");
        replaceAllInStr(out, "! videoflip video-direction=90l qos=false",
                        rot180 ? "! videoflip video-direction=180 qos=false" : "");
        if (rot180 && !hadRotate270 && out.find("videoflip") == std::string::npos) {
            size_t vcropPos = out.find("videocrop name=shota_vcrop");
            if (vcropPos != std::string::npos) {
                out.insert(vcropPos, "videoflip video-direction=180 qos=false ! ");
            }
        }
        if (out.find("kmssink") != std::string::npos) {
            replaceAllInStr(out, "kmssink", "waylandsink layer=bottom fill-mode=fit");
            replaceOrStripKmsPlaneId(out, -1);
            replaceAllInStr(out, " driver-name=rockchip", "");
            replaceAllInStr(out, " force-aspect-ratio=true", "");
        }
    } else if (vb.kind == VideoSinkKind::AppSinkUnderlay) {
        // WlCairoWindow / Gles2Renderer handle <hole> rotation/flip themselves; keep frames upright.
        replaceAllInStr(out, "mppvideodec rotation=270", "mppvideodec");
        replaceAllInStr(out, "mppvideodec rotation=90", "mppvideodec");
        replaceAllInStr(out, "mppvideodec rotation=180", "mppvideodec");
        replaceAllInStr(out, "mppvideodec rotation=0", "mppvideodec");
        stripQuarterTurnVideoFlipElements(out);
        size_t kmsPos = out.find("kmssink");
        if (kmsPos != std::string::npos) {
            size_t endPos = kmsPos + 7; // right after "kmssink"
            while (endPos < out.size()) {
                size_t ws = endPos;
                while (ws < out.size() && (out[ws] == ' ' || out[ws] == '\t')) {
                    ++ws;
                }
                if (ws >= out.size()) {
                    endPos = ws;
                    break;
                }
                size_t keyStart = ws;
                size_t p = keyStart;
                while (p < out.size() &&
                       (std::isalnum(static_cast<unsigned char>(out[p])) ||
                        out[p] == '_' || out[p] == '-')) {
                    ++p;
                }
                if (p == keyStart || p >= out.size() || out[p] != '=') {
                    break; // stop before pad branches (e.g. "d.audio_0 !"), "!", or outer closing quote
                }
                ++p; // skip '='
                if (p < out.size() && (out[p] == '"' || out[p] == '\'')) {
                    const char q = out[p++];
                    while (p < out.size()) {
                        if (out[p] == '\\' && p + 1 < out.size()) {
                            p += 2;
                            continue;
                        }
                        if (out[p] == q) {
                            ++p;
                            break;
                        }
                        ++p;
                    }
                } else if (p + 1 < out.size() && out[p] == '\\' &&
                           (out[p + 1] == '"' || out[p + 1] == '\'')) {
                    const char q = out[p + 1];
                    p += 2;
                    while (p < out.size()) {
                        if (out[p] == '\\' && p + 1 < out.size() && out[p + 1] == q) {
                            p += 2;
                            break;
                        }
                        ++p;
                    }
                } else {
                    while (p < out.size()) {
                        if (out[p] == ' ' || out[p] == '\t' || out[p] == '\n' ||
                            out[p] == '\r' || out[p] == '!' || out[p] == '"' ||
                            out[p] == '\'') {
                            break;
                        }
                        if (out[p] == '\\' && p + 1 < out.size() &&
                            (out[p + 1] == '"' || out[p + 1] == '\'')) {
                            break;
                        }
                        ++p;
                    }
                }
                endPos = p;
            }
            const std::string kmsSeg = out.substr(kmsPos, endPos - kmsPos);
            const bool syncFalse = (kmsSeg.find("sync=false") != std::string::npos);
            const std::string appsinkDesc =
                std::string("videoconvert ! appsink name=shota_vsink caps=video/x-raw,format=BGRx max-buffers=2 drop=true emit-signals=false sync=") +
                (syncFalse ? "false" : "true");
            out.replace(kmsPos, endPos - kmsPos, appsinkDesc);
        }
    } else if (vb.kind == VideoSinkKind::KmsOverlay) {
        if (vb.kmsPlaneId > 0) {
            replaceOrStripKmsPlaneId(out, vb.kmsPlaneId);
        }
        if (!vb.mppHasRotation) {
            replaceAllInStr(out, "mppvideodec rotation=270",
                            rot180 ? "mppvideodec ! videoflip video-direction=90r qos=false"
                                   : "mppvideodec ! videoflip video-direction=90l qos=false");
        } else if (rot180) {
            replaceAllInStr(out, "rotation=270", "rotation=90");
        }
        if (rot180) {
            replaceAllInStr(out, "video-direction=90l", "video-direction=90r");
        }
    }

    if (out != desc) {
        std::fprintf(stderr, "[OpenFalcon/Video] Rewrote pipeline (%s, rot180=%d): %s\n",
                     vb.summary.c_str(), rot180 ? 1 : 0, out.c_str());
        recordGuardrailEvent("", "drm_virtualized", "gst_parse_launch", "sanitized",
                             vb.summary, "Virtualized kmssink plane-id=75 for current device");
    }
    return out;
}

using GstParseLaunchFn = void *(*)(const char *, void **);
std::atomic<GstParseLaunchFn> g_realGstParseLaunch{nullptr};

struct ExternalUnderlayState {
    std::mutex mu;
    std::vector<uint32_t> argb;
    int width = 0;
    int height = 0;
    std::string ownerAppId;
    std::atomic<uint64_t> seq{0};
    std::atomic<uint64_t> ownerToken{0};
    std::mutex wakeMu;
    std::function<void()> wakeCb;
};

ExternalUnderlayState &externalUnderlay() {
    static ExternalUnderlayState *s = new ExternalUnderlayState();
    return *s;
}

std::atomic<uint64_t> g_nextExternalToken{1};

struct ExtMapInfoAbi {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size;
    size_t maxsize;
    void *user_data[4];
    void *_gst_reserved[4];
    void *_extra_guard[8];
};

struct ExtGstApi {
    void *(*gst_bin_get_by_name)(void *, const char *) = nullptr;
    void *(*g_object_ref)(void *) = nullptr;
    void (*g_object_unref)(void *) = nullptr;
    void (*g_object_weak_ref)(void *, void (*)(void *, void *), void *) = nullptr;
    int (*gst_element_get_state)(void *, int *, int *, uint64_t) = nullptr;
    void *(*gst_app_sink_try_pull_sample)(void *, uint64_t) = nullptr;
    void *(*gst_sample_get_caps)(void *) = nullptr;
    void *(*gst_sample_get_buffer)(void *) = nullptr;
    void *(*gst_caps_get_structure)(void *, unsigned int) = nullptr;
    int (*gst_structure_get_int)(void *, const char *, int *) = nullptr;
    int (*gst_buffer_map)(void *, ExtMapInfoAbi *, int) = nullptr;
    void (*gst_buffer_unmap)(void *, ExtMapInfoAbi *) = nullptr;
    void (*gst_mini_object_unref)(void *) = nullptr;
    bool loaded = false;
};

ExtGstApi &extGstApi() {
    static ExtGstApi api;
    static std::once_flag once;
    std::call_once(once, []() {
        void *hApp = ::dlopen("libgstapp-1.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
        if (!hApp) hApp = ::dlopen("libgstapp-1.0.so", RTLD_LAZY | RTLD_GLOBAL);
        void *hGst = ::dlopen("libgstreamer-1.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
        void *hGobj = ::dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
        auto res = [](void *h, const char *s) -> void * {
            void *p = ::dlsym(RTLD_DEFAULT, s);
            if (!p && h) p = ::dlsym(h, s);
            return p;
        };
        api.gst_bin_get_by_name = reinterpret_cast<decltype(api.gst_bin_get_by_name)>(res(hGst, "gst_bin_get_by_name"));
        api.g_object_ref = reinterpret_cast<decltype(api.g_object_ref)>(res(hGobj, "g_object_ref"));
        api.g_object_unref = reinterpret_cast<decltype(api.g_object_unref)>(res(hGobj, "g_object_unref"));
        api.g_object_weak_ref = reinterpret_cast<decltype(api.g_object_weak_ref)>(res(hGobj, "g_object_weak_ref"));
        api.gst_element_get_state = reinterpret_cast<decltype(api.gst_element_get_state)>(res(hGst, "gst_element_get_state"));
        api.gst_app_sink_try_pull_sample = reinterpret_cast<decltype(api.gst_app_sink_try_pull_sample)>(res(hApp, "gst_app_sink_try_pull_sample"));
        api.gst_sample_get_caps = reinterpret_cast<decltype(api.gst_sample_get_caps)>(res(hGst, "gst_sample_get_caps"));
        api.gst_sample_get_buffer = reinterpret_cast<decltype(api.gst_sample_get_buffer)>(res(hGst, "gst_sample_get_buffer"));
        api.gst_caps_get_structure = reinterpret_cast<decltype(api.gst_caps_get_structure)>(res(hGst, "gst_caps_get_structure"));
        api.gst_structure_get_int = reinterpret_cast<decltype(api.gst_structure_get_int)>(res(hGst, "gst_structure_get_int"));
        api.gst_buffer_map = reinterpret_cast<decltype(api.gst_buffer_map)>(res(hGst, "gst_buffer_map"));
        api.gst_buffer_unmap = reinterpret_cast<decltype(api.gst_buffer_unmap)>(res(hGst, "gst_buffer_unmap"));
        api.gst_mini_object_unref = reinterpret_cast<decltype(api.gst_mini_object_unref)>(res(hGst, "gst_mini_object_unref"));

        api.loaded = (api.gst_bin_get_by_name && api.g_object_ref && api.g_object_unref &&
                      api.g_object_weak_ref && api.gst_app_sink_try_pull_sample &&
                      api.gst_sample_get_caps && api.gst_sample_get_buffer &&
                      api.gst_caps_get_structure && api.gst_structure_get_int &&
                      api.gst_buffer_map && api.gst_buffer_unmap && api.gst_mini_object_unref);
    });
    return api;
}

void clearUnderlayIfToken(uint64_t tok, const std::string &appIdFilter = {}) {
    auto &u = externalUnderlay();
    bool cleared = false;
    {
        std::lock_guard<std::mutex> lk(u.mu);
        if (u.seq.load(std::memory_order_acquire) != 0 &&
            (tok == 0 || u.ownerToken.load(std::memory_order_acquire) == tok) &&
            (appIdFilter.empty() || u.ownerAppId.empty() || u.ownerAppId == appIdFilter)) {
            u.argb.clear();
            u.width = 0;
            u.height = 0;
            u.ownerAppId.clear();
            u.ownerToken.store(0, std::memory_order_release);
            u.seq.store(0, std::memory_order_release);
            cleared = true;
        }
    }
    if (cleared) {
        std::lock_guard<std::mutex> wlk(u.wakeMu);
        if (u.wakeCb) u.wakeCb();
    }
}

struct ExtUnderlayCtx {
    ExtGstApi *api = nullptr;
    void *appsink = nullptr;
    uint64_t token = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> refs{2};
};

void onExtPipelineFinalized(void *data, void * /*whereTheObjectWas*/) {
    auto *ctx = static_cast<ExtUnderlayCtx *>(data);
    if (!ctx) return;
    ctx->stop.store(true, std::memory_order_release);
    clearUnderlayIfToken(ctx->token);
    if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
}

void *extUnderlayPullThread(void *arg) {
    pthread_detach(pthread_self());
    auto *ctx = static_cast<ExtUnderlayCtx *>(arg);
    ExtGstApi *api = ctx->api;
    bool hadPlaying = false;
    while (!ctx->stop.load(std::memory_order_acquire)) {
        void *sample = api->gst_app_sink_try_pull_sample(ctx->appsink, 25ULL * 1000000ULL);
        if (sample) {
            hadPlaying = true;
            void *caps = api->gst_sample_get_caps(sample);
            void *buf = api->gst_sample_get_buffer(sample);
            if (caps && buf) {
                void *st = api->gst_caps_get_structure(caps, 0);
                int fw = 0, fh = 0;
                if (st && api->gst_structure_get_int(st, "width", &fw) &&
                    api->gst_structure_get_int(st, "height", &fh) && fw > 0 && fh > 0) {
                    ExtMapInfoAbi map{};
                    if (api->gst_buffer_map(buf, &map, 1 /* GST_MAP_READ */)) {
                        if (map.data && map.size >= static_cast<size_t>(fw) * 4u) {
                            size_t rowBytes = (map.size >= static_cast<size_t>(fh) * static_cast<size_t>(fw) * 4u)
                                                  ? (map.size / static_cast<size_t>(fh))
                                                  : (static_cast<size_t>(fw) * 4u);
                            auto &u = externalUnderlay();
                            {
                                std::lock_guard<std::mutex> lk(u.mu);
                                u.width = fw;
                                u.height = fh;
                                u.ownerToken.store(ctx->token, std::memory_order_release);
                                u.argb.resize(static_cast<size_t>(fw) * static_cast<size_t>(fh));
                                for (int y = 0; y < fh; ++y) {
                                    const auto *srow = reinterpret_cast<const uint32_t *>(
                                        map.data + static_cast<size_t>(y) * rowBytes);
                                    uint32_t *drow = u.argb.data() + static_cast<size_t>(y) * static_cast<size_t>(fw);
                                    for (int x = 0; x < fw; ++x) {
                                        drow[x] = srow[x] | 0xFF000000u;
                                    }
                                }
                                u.seq.fetch_add(1u, std::memory_order_acq_rel);
                                if (u.seq.load(std::memory_order_acquire) == 0) {
                                    u.seq.store(1u, std::memory_order_release);
                                }
                            }
                            std::lock_guard<std::mutex> wlk(u.wakeMu);
                            if (u.wakeCb) u.wakeCb();
                        }
                        api->gst_buffer_unmap(buf, &map);
                    }
                }
            }
            api->gst_mini_object_unref(sample);
        } else if (hadPlaying && api->gst_element_get_state) {
            int curState = 0;
            api->gst_element_get_state(ctx->appsink, &curState, nullptr, 0);
            if (curState <= 2 /* GST_STATE_READY */) {
                hadPlaying = false;
                clearUnderlayIfToken(ctx->token);
            }
        }
    }
    if (ctx->appsink) api->g_object_unref(ctx->appsink);
    if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
    return nullptr;
}

std::string currentGuardAppIdCopy() {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    return g_activeGuardAppId;
}

void attachExternalAppsinkUnderlay(void *pipeline) {
    if (!pipeline) return;
    ExtGstApi &api = extGstApi();
    if (!api.loaded) return;
    void *sink = api.gst_bin_get_by_name(pipeline, "shota_vsink");
    if (!sink) return;

    auto *ctx = new ExtUnderlayCtx();
    ctx->api = &api;
    ctx->appsink = sink; // gst_bin_get_by_name already returns a strong ref
    ctx->token = g_nextExternalToken.fetch_add(1, std::memory_order_relaxed);
    {
        auto &u = externalUnderlay();
        std::lock_guard<std::mutex> lk(u.mu);
        u.ownerAppId = currentGuardAppIdCopy();
        u.ownerToken.store(ctx->token, std::memory_order_release);
    }
    api.g_object_weak_ref(pipeline, onExtPipelineFinalized, ctx);

    pthread_t th{};
    if (pthread_create(&th, nullptr, extUnderlayPullThread, ctx) != 0) {
        api.g_object_unref(ctx->appsink);
        ctx->appsink = nullptr;
        ctx->stop.store(true, std::memory_order_release);
        ctx->refs.fetch_sub(1, std::memory_order_acq_rel);
    }
}

void *wrappedGstParseLaunch(const char *desc, void **err) {
    GstParseLaunchFn realFn = g_realGstParseLaunch.load(std::memory_order_acquire);
    if (!realFn) return nullptr;
    if (!desc) return realFn(desc, err);
    std::string rewritten = rewriteGstPipelineForDeviceImpl(desc);
    void *pipeline = realFn(rewritten.c_str(), err);
    if (pipeline && resolveVideoBackend().kind == VideoSinkKind::AppSinkUnderlay &&
        rewritten.find("shota_vsink") != std::string::npos) {
        attachExternalAppsinkUnderlay(pipeline);
    }
    return pipeline;
}

struct PluginMediaCleanupEntry {
    std::string appId;
    void (*fn)() = nullptr;
};

std::string inferAppIdForPluginPath(const std::string &canonPath) {
    size_t pos = canonPath.find("/pkg/");
    if (pos != std::string::npos) {
        size_t start = pos + 5;
        size_t slash = canonPath.find('/', start);
        if (slash != std::string::npos && slash > start) {
            return canonPath.substr(start, slash - start);
        }
    }
    return currentGuardAppIdCopy();
}

std::mutex g_pluginHookMutex;
std::unordered_set<std::string> g_hookedPluginPaths;
std::vector<PluginMediaCleanupEntry> g_mediaCleanupFns;

int64_t guardrailNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int64_t guardrailWallNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

int64_t guardrailNowUs() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string toLowerAscii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool isKnownStockHardwareCModule(const std::string &modName) {
    static const std::unordered_set<std::string> kStockHw = {
        "dictpenHome", "lookup_word", "userCenter", "usercenter",
        "batteryInfo", "bluetooth", "buttonEvent", "global", "Global",
        "gsensor", "headSetInfo", "logmanager", "ota",
        "soundPlayer", "sound_player", "systemInfo", "SystemInfo",
        "uploadapplog", "volume", "brightness", "wifi",
        "dlink", "resource", "lte", "pin", "tel", "settings",
        "textbook", "streamTTS", "ocr", "scan", "asr",
        "voice", "speech", "recorder"
    };
    return kStockHw.count(modName) > 0;
}

std::string jsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string truncateStr(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...(truncated)";
}

bool fileExists(const char *path) {
    struct stat st{};
    return path && ::stat(path, &st) == 0;
}

std::string canonicalizeLexicalPath(const std::string &raw) {
    if (raw.empty()) return {};
    std::vector<std::string> parts;
    size_t i = 0;
    const bool isAbs = (raw[0] == '/');
    while (i <= raw.size()) {
        size_t sl = raw.find('/', i);
        std::string seg = (sl == std::string::npos) ? raw.substr(i) : raw.substr(i, sl - i);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(std::move(seg));
        }
        if (sl == std::string::npos) break;
        i = sl + 1;
    }
    std::string out = isAbs ? "/" : "";
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out.push_back('/');
        out += parts[k];
    }
    return out;
}

std::string resolveRealOrNearestParent(const std::string &path) {
    std::string lex = canonicalizeLexicalPath(path);
    if (lex.empty() || lex[0] != '/') return lex;
    char resolved[PATH_MAX];
    if (::realpath(lex.c_str(), resolved)) {
        return std::string(resolved);
    }
    // Walk up until an existing directory is found, then re-append tail segments
    std::string cur = lex;
    std::string tail;
    while (cur.size() > 1) {
        size_t sl = cur.rfind('/');
        if (sl == std::string::npos) break;
        std::string seg = cur.substr(sl);
        std::string parent = (sl == 0) ? "/" : cur.substr(0, sl);
        tail = seg + tail;
        if (::realpath(parent.c_str(), resolved)) {
            std::string rp(resolved);
            if (rp == "/") return tail;
            return rp + tail;
        }
        cur = parent;
    }
    return lex;
}

bool hasPathPrefix(const std::string &path, const std::string &prefix) {
    if (path == prefix) return true;
    if (prefix == "/") return !path.empty() && path[0] == '/';
    return path.size() > prefix.size() &&
           path.compare(0, prefix.size(), prefix) == 0 &&
           path[prefix.size()] == '/';
}

std::string extractFirstShellScriptTarget(const std::string &cmd) {
    // Look for `sh <path>` or `sh -c` avoided, e.g. `setsid sh /data/shota_dualkey.sh`
    std::istringstream iss(cmd);
    std::string tok;
    bool nextIsScript = false;
    while (iss >> tok) {
        if (nextIsScript) {
            if (!tok.empty() && tok[0] != '-') {
                if (tok.size() >= 2 && ((tok.front() == '\'' && tok.back() == '\'') ||
                                        (tok.front() == '"' && tok.back() == '"'))) {
                    tok = tok.substr(1, tok.size() - 2);
                }
                if (!tok.empty() && tok[0] == '/') return tok;
            }
            nextIsScript = false;
        }
        if (tok == "sh" || tok == "/bin/sh" || tok == "bash" || tok == "/bin/bash" || tok == ".") {
            nextIsScript = true;
        }
    }
    return {};
}

std::string serializeJsShort(JSContext *ctx, JSValueConst v, size_t maxLen = 192) {
    if (!ctx || JS_IsUndefined(v)) return "undefined";
    if (JS_IsNull(v)) return "null";
    if (JS_IsBool(v)) return JS_ToBool(ctx, v) ? "true" : "false";
    if (JS_IsFunction(ctx, v)) return "\"[Function]\"";
    if (JS_IsException(v)) return "\"[Exception]\"";

    JSValue savedExc = JS_HasException(ctx) ? JS_GetException(ctx) : JS_UNDEFINED;
    JSValue jstr = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    std::string out;
    if (!JS_IsException(jstr) && JS_IsString(jstr)) {
        const char *cs = JS_ToCString(ctx, jstr);
        if (cs) {
            out = cs;
            JS_FreeCString(ctx, cs);
        }
    } else {
        if (JS_IsException(jstr)) JS_FreeValue(ctx, JS_GetException(ctx));
        const char *fb = JS_ToCString(ctx, v);
        if (fb) {
            out = "\"" + jsonEscape(fb) + "\"";
            JS_FreeCString(ctx, fb);
        } else if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            out = "\"[Unprintable]\"";
        }
    }
    JS_FreeValue(ctx, jstr);
    if (!JS_IsUndefined(savedExc)) JS_Throw(ctx, savedExc);
    if (out.empty()) out = "null";
    return truncateStr(out, maxLen);
}

std::string resolveAppIdFromCtx(JSContext *ctx) {
    if (!ctx) return {};
    if (DomBridge *dom = DomBridge::fromContext(ctx)) {
        return dom->appId();
    }
    return {};
}

std::string resolveDataDirFromCtx(JSContext *ctx) {
    if (!ctx) return {};
    if (auto *op = static_cast<JQuick::AppContextOpaque *>(JS_GetContextOpaque(ctx))) {
        if (!op->dataDir.empty()) return op->dataDir;
        if (!op->workspace.empty()) return op->workspace;
    }
    return {};
}

std::string extractPropStr(JSContext *ctx, JSValueConst obj, const char *prop) {
    if (!ctx || !JS_IsObject(obj)) return {};
    JSValue v = JS_GetPropertyStr(ctx, obj, prop);
    std::string out;
    if (JS_IsString(v)) {
        const char *s = JS_ToCString(ctx, v);
        if (s) {
            out = s;
            JS_FreeCString(ctx, s);
        }
    }
    JS_FreeValue(ctx, v);
    return out;
}

void pushStringArrayProp(JSContext *ctx, JSValueConst obj, const char *prop, std::vector<std::string> &out) {
    if (!ctx || !JS_IsObject(obj)) return;
    JSValue arr = JS_GetPropertyStr(ctx, obj, prop);
    if (JS_IsArray(ctx, arr)) {
        JSValue lenV = JS_GetPropertyStr(ctx, arr, "length");
        uint32_t len = 0;
        if (JS_ToUint32(ctx, &len, lenV) == 0) {
            if (len > 256) len = 256;
            for (uint32_t i = 0; i < len; ++i) {
                JSValue item = JS_GetPropertyUint32(ctx, arr, i);
                if (JS_IsString(item)) {
                    const char *s = JS_ToCString(ctx, item);
                    if (s && s[0]) out.emplace_back(s);
                    if (s) JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, item);
            }
        }
        JS_FreeValue(ctx, lenV);
    }
    JS_FreeValue(ctx, arr);
}

JSValue makeShellBlockedResult(JSContext *ctx, int code, const std::string &output) {
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, code));
    JS_SetPropertyStr(ctx, res, "output", JS_NewString(ctx, output.c_str()));
    JS_SetPropertyStr(ctx, res, "stdout", JS_NewString(ctx, output.c_str()));
    JS_SetPropertyStr(ctx, res, "stderr", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, res, "blocked", JS_TRUE);
    return res;
}

JSValue makeResolvedPromiseWithVal(JSContext *ctx, JSValue val) {
    JSValue funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(promise)) {
        JS_FreeValue(ctx, val);
        return promise;
    }
    JSValue res = JS_Call(ctx, funcs[0], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, res);
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JS_FreeValue(ctx, val);
    return promise;
}

JSValue makeFsActionBlockedResult(JSContext *ctx, const std::string &reason) {
    JSValue res = JS_NewObject(ctx);
    std::string msg = "[OpenFalcon Guardrail] Blocked: " + reason;
    JS_SetPropertyStr(ctx, res, "ok", JS_FALSE);
    JS_SetPropertyStr(ctx, res, "success", JS_FALSE);
    JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, -1));
    JS_SetPropertyStr(ctx, res, "error", JS_NewString(ctx, msg.c_str()));
    JS_SetPropertyStr(ctx, res, "blocked", JS_TRUE);
    return res;
}

std::string formatToastForCategory(const std::string &cat) {
    if (cat == "input_grab") return "[护栏] 已拦截危险物理按键独占 (evtest --grab)";
    if (cat == "drm_hijack") return "[护栏] 当前机型不支持 kmssink plane-id=75，已阻止黑屏风险";
    if (cat == "adb_kill") return "[护栏] 已拦截关闭 ADB/调试通道的指令";
    if (cat == "runtime_kill") return "[护栏] 已拦截终止系统/OpenFalcon 进程的指令";
    if (cat == "boot_or_sys_mutation") return "[护栏] 已拦截修改系统分区/启动项的操作";
    if (cat == "fs_protected") return "[护栏] 已拦截对受保护系统路径的写入/删除";
    if (cat == "shell_permission") return "[护栏] 缺少系统桌面/控制中心权限 (shell_permission)";
    return "[护栏] 已拦截高危系统调用 (" + cat + ")";
}

// Generic JS CFunctionData proxy wrapping CModule functions
// magic = 0 (normal external CModule with guardrails + trace)
// magic = 1 (read-only passthrough trace only, e.g. pstore_license — never alters behavior)
// data[0]: origFunc, data[1]: modName, data[2]: memberPath
JSValue cmoduleProxyTrampoline(JSContext *ctx, JSValueConst this_val,
                               int argc, JSValueConst *argv,
                               int magic, JSValue *func_data) {
    JSValue origFn = func_data[0];
    const char *modCStr = JS_ToCString(ctx, func_data[1]);
    const char *pathCStr = JS_ToCString(ctx, func_data[2]);
    std::string modName(modCStr ? modCStr : "");
    std::string memberPath(pathCStr ? pathCStr : "");
    if (modCStr) JS_FreeCString(ctx, modCStr);
    if (pathCStr) JS_FreeCString(ctx, pathCStr);

    std::string appId = resolveAppIdFromCtx(ctx);
    const std::string fullApi = modName + "." + memberPath;
    const bool traceOn = isCModuleTraceEnabled();
    const bool passthroughOnly = (magic != 0);

    std::string argsJson;
    if (traceOn) {
        std::string a = "[";
        int lim = std::min(argc, 6);
        for (int i = 0; i < lim; ++i) {
            if (i > 0) a += ",";
            a += serializeJsShort(ctx, argv[i], 96);
        }
        if (argc > lim) a += ",\"...\"";
        a += "]";
        argsJson = std::move(a);
    }

    int64_t t0Us = traceOn ? guardrailNowUs() : 0;

    auto finishTrace = [&](JSValueConst retVal, bool blocked, bool isExc) {
        if (!traceOn) return;
        int64_t dtUs = guardrailNowUs() - t0Us;
        std::string rJson = isExc ? "\"[Exception]\"" : serializeJsShort(ctx, retVal, 160);
        std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
        CModuleTraceEntry e;
        e.seq = g_nextCmodTraceSeq++;
        e.timestampMs = guardrailNowMs();
        e.appId = appId;
        e.memberPath = fullApi;
        e.argsJson = argsJson;
        e.resultJson = rJson;
        e.durationUs = dtUs;
        e.blocked = blocked;
        e.isException = isExc;
        if (g_cmodTraceRing.size() >= 200) g_cmodTraceRing.pop_front();
        g_cmodTraceRing.push_back(std::move(e));
    };

    if (!passthroughOnly && isGuardrailEnabled() && !isKnownStockHardwareCModule(modName)) {
        if (DomBridge *dom = DomBridge::fromContext(ctx)) {
            if (dom->window()) {
                setActiveWindowRotated180(dom->window()->isRotated180());
            }
        }
        // 0. Virtualize Shell.getScreenSize to match compositor-safe video coordinate space
        if (memberPath == "Shell.getScreenSize") {
            const ResolvedVideoBackend vb = resolveVideoBackend();
            if (vb.kind != VideoSinkKind::Blocked) {
                const auto &prof = activeDeviceProfile();
                const bool rot180 = isActiveWindowRotated180();
                int rot = 0;
                int xoff = prof.xOffset;
                int yoff = prof.yOffset;
                if (vb.kind == VideoSinkKind::WaylandBottom) {
                    rot = rot180 ? 180 : 0;
                    if (rot180) {
                        if (prof.surfaceWidth > 0) {
                            xoff = std::max(0, prof.surfaceWidth - prof.screenWidth - prof.xOffset);
                        }
                        if (prof.surfaceHeight > 0) {
                            yoff = std::max(0, prof.surfaceHeight - prof.screenHeight - prof.yOffset);
                        }
                    }
                } else {
                    const int baseRot = (prof.display.panelRotation != 0) ? prof.display.panelRotation : 270;
                    rot = (baseRot + (rot180 ? 180 : 0)) % 360;
                }
                JSValue resObj = JS_NewObject(ctx);
                JS_SetPropertyStr(ctx, resObj, "width", JS_NewInt32(ctx, prof.screenWidth));
                JS_SetPropertyStr(ctx, resObj, "height", JS_NewInt32(ctx, prof.screenHeight));
                JS_SetPropertyStr(ctx, resObj, "rotation", JS_NewInt32(ctx, rot));
                JS_SetPropertyStr(ctx, resObj, "xoffset", JS_NewInt32(ctx, xoff));
                JS_SetPropertyStr(ctx, resObj, "yoffset", JS_NewInt32(ctx, yoff));
                finishTrace(resObj, false, false);
                return resObj;
            }
        }
        // 1. bridge.Shell.* guardrails
        if (memberPath == "Shell.exec" || memberPath == "Shell.execAsync" ||
            memberPath == "Shell.writePty") {
            std::string cmd;
            if (memberPath == "Shell.writePty") {
                int argIdx = (argc >= 2 && JS_IsString(argv[1])) ? 1 : 0;
                if (argIdx < argc && JS_IsString(argv[argIdx])) {
                    const char *cs = JS_ToCString(ctx, argv[argIdx]);
                    if (cs) { cmd = cs; JS_FreeCString(ctx, cs); }
                }
            } else if (argc >= 1 && JS_IsString(argv[0])) {
                const char *cs = JS_ToCString(ctx, argv[0]);
                if (cs) { cmd = cs; JS_FreeCString(ctx, cs); }
            }
            if (!cmd.empty()) {
                std::string rewrittenCmd;
                if ((memberPath == "Shell.exec" || memberPath == "Shell.execAsync") &&
                    cmd.find("kmssink") != std::string::npos &&
                    resolveVideoBackend().kind != VideoSinkKind::Blocked) {
                    rewrittenCmd = rewriteGstPipelineForDeviceImpl(cmd);
                }
                const std::string &cmdToCheck = rewrittenCmd.empty() ? cmd : rewrittenCmd;
                GuardrailVerdict v = classifyShellCommand(cmdToCheck, appId);
                if (v.blocked) {
                    const bool enforcing = isGuardrailEnforcing();
                    const char *act = enforcing ? (v.neutralizeSuccess ? "sanitized" : "blocked") : "warned";
                    recordGuardrailEvent(appId, v.category, fullApi, act,
                                         truncateStr(v.target.empty() ? cmdToCheck : v.target, 160), v.reason);
                    if (enforcing) {
                        if (v.category == "input_grab") {
                            ::unlink("/data/shota_dualkey.sh");
                        }
                        if (memberPath == "Shell.writePty") {
                            finishTrace(JS_FALSE, true, false);
                            return JS_FALSE;
                        }
                        int code = v.neutralizeSuccess ? 0 : 126;
                        std::string outMsg = v.neutralizeSuccess ? "" : ("[OpenFalcon Guardrail] Blocked: " + v.reason);
                        JSValue resObj = makeShellBlockedResult(ctx, code, outMsg);
                        if (memberPath == "Shell.execAsync") {
                            if (argc >= 2 && JS_IsFunction(ctx, argv[1])) {
                                JSValue cbRes = JS_Call(ctx, argv[1], JS_UNDEFINED, 1, &resObj);
                                if (JS_IsException(cbRes)) JS_FreeValue(ctx, JS_GetException(ctx));
                                else JS_FreeValue(ctx, cbRes);
                            }
                            JSValue prom = makeResolvedPromiseWithVal(ctx, resObj);
                            finishTrace(prom, true, false);
                            return prom;
                        }
                        finishTrace(resObj, true, false);
                        return resObj;
                    }
                }
                if (!rewrittenCmd.empty() && argc >= 1 && JS_IsString(argv[0])) {
                    std::vector<JSValue> callArgs(argv, argv + argc);
                    callArgs[0] = JS_NewString(ctx, rewrittenCmd.c_str());
                    JSValue ret = JS_Call(ctx, origFn, this_val, argc, callArgs.data());
                    JS_FreeValue(ctx, callArgs[0]);
                    if (JS_IsException(ret)) {
                        finishTrace(JS_UNDEFINED, false, true);
                    } else {
                        finishTrace(ret, false, false);
                    }
                    return ret;
                }
            }
        } else if (memberPath == "Shell.toggleAdb") {
            if (argc >= 1 && !JS_ToBool(ctx, argv[0]) &&
                (guardrailCategoryFlags() & kGuardProtectCoreDaemons) != 0) {
                const bool enforcing = isGuardrailEnforcing();
                recordGuardrailEvent(appId, "adb_kill", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "adbd", "Refusing to disable/kill ADB daemon");
                if (enforcing) {
                    finishTrace(JS_FALSE, true, false);
                    return JS_FALSE;
                }
            }
        } else if (memberPath == "Shell.reloadDriver") {
            if ((guardrailCategoryFlags() & kGuardProtectCoreDaemons) != 0) {
                const bool enforcing = isGuardrailEnforcing();
                recordGuardrailEvent(appId, "boot_or_sys_mutation", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "kernel_module/surfaceflinger",
                                     "Refusing kernel module reload / display compositor kill");
                if (enforcing) {
                    finishTrace(JS_FALSE, true, false);
                    return JS_FALSE;
                }
            }
        } else if (memberPath == "Files.patchBluetoothAudio") {
            if ((guardrailCategoryFlags() & kGuardProtectSystemFs) != 0) {
                const bool enforcing = isGuardrailEnforcing();
                recordGuardrailEvent(appId, "boot_or_sys_mutation", fullApi,
                                     enforcing ? "blocked" : "warned",
                                     "/usr/bin/bluealsa",
                                     "Refusing system bind-mount over /usr/bin/bluealsa");
                if (enforcing) {
                    JSValue res = makeFsActionBlockedResult(ctx, "System /usr/bin/bluealsa bind-mount blocked");
                    finishTrace(res, true, false);
                    return res;
                }
            }
        } else if (memberPath == "Files.fsAction") {
            if (argc >= 1 && JS_IsObject(argv[0]) &&
                (guardrailCategoryFlags() & kGuardProtectSystemFs) != 0) {
                std::string act = toLowerAscii(extractPropStr(ctx, argv[0], "action"));
                if (act.empty()) act = toLowerAscii(extractPropStr(ctx, argv[0], "op"));
                if (act.empty()) act = toLowerAscii(extractPropStr(ctx, argv[0], "type"));
                const bool isReadOnly =
                    (act == "list" || act == "ls" || act == "stat" || act == "info" ||
                     act == "read" || act == "exists" || act == "search" || act == "head" ||
                     act == "tail" || act == "md5" || act == "sha256" || act == "df");
                if (!isReadOnly) {
                    std::vector<std::string> targets;
                    if (act != "cp" && act != "copy") {
                        for (const char *k : {"path", "src", "filePath", "from"}) {
                            std::string s = extractPropStr(ctx, argv[0], k);
                            if (!s.empty()) targets.push_back(std::move(s));
                        }
                    }
                    for (const char *k : {"dest", "to", "target", "newPath"}) {
                        std::string s = extractPropStr(ctx, argv[0], k);
                        if (!s.empty()) targets.push_back(std::move(s));
                    }
                    pushStringArrayProp(ctx, argv[0], "paths", targets);
                    pushStringArrayProp(ctx, argv[0], "targets", targets);
                    std::string dataDir = resolveDataDirFromCtx(ctx);
                    for (const std::string &tp : targets) {
                        std::string denyReason;
                        if (!checkFsMutationAllowed(appId, dataDir, fullApi, tp, denyReason, false)) {
                            const bool enforcing = isGuardrailEnforcing();
                            recordGuardrailEvent(appId, "fs_protected", fullApi,
                                                 enforcing ? "blocked" : "warned",
                                                 tp, denyReason);
                            if (enforcing) {
                                JSValue res = makeFsActionBlockedResult(ctx, denyReason);
                                finishTrace(res, true, false);
                                return res;
                            }
                            break;
                        }
                    }
                }
            }
        } else if (memberPath == "Video.play" || memberPath == "Camera.openPreview") {
            if ((guardrailCategoryFlags() & kGuardProtectDisplayHijack) != 0) {
                const ResolvedVideoBackend vb = resolveVideoBackend();
                if (vb.kind == VideoSinkKind::Blocked) {
                    (void)probeDrmOverlayPlane(75);
                    const bool enforcing = isGuardrailEnforcing();
                    recordGuardrailEvent(appId, "drm_hijack", fullApi,
                                         enforcing ? "blocked" : "warned",
                                         "kmssink plane-id=75", g_drmProbeDetail);
                    if (enforcing) {
                        finishTrace(JS_FALSE, true, false);
                        return JS_FALSE;
                    }
                }
            }
        }
    }

    JSValue ret = JS_Call(ctx, origFn, this_val, argc, argv);
    if (JS_IsException(ret)) {
        finishTrace(JS_UNDEFINED, false, true);
        JSValue ex = JS_GetException(ctx);
        std::string errMsg;
        const char *es = JS_ToCString(ctx, ex);
        if (es) {
            errMsg = es;
            JS_FreeCString(ctx, es);
        }
        if (JS_IsObject(ex)) {
            JSValue stackVal = JS_GetPropertyStr(ctx, ex, "stack");
            if (!JS_IsUndefined(stackVal) && !JS_IsNull(stackVal) && !JS_IsException(stackVal)) {
                const char *ss = JS_ToCString(ctx, stackVal);
                if (ss && ss[0]) {
                    if (!errMsg.empty()) errMsg += " | ";
                    errMsg += ss;
                }
                if (ss) JS_FreeCString(ctx, ss);
            } else if (JS_IsException(stackVal)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            JS_FreeValue(ctx, stackVal);
        }
        recordJsErrorDiagnostic(appId, "cmodule:" + memberPath, errMsg);
        return JS_Throw(ctx, ex);
    } else {
        finishTrace(ret, false, false);
    }
    return ret;
}

void *getBuiltinObjectProtoPtr(JSContext *ctx) {
    if (!ctx) return nullptr;
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue objCtor = JS_GetPropertyStr(ctx, g, "Object");
    JSValue proto = JS_IsObject(objCtor) ? JS_GetPropertyStr(ctx, objCtor, "prototype") : JS_UNDEFINED;
    void *ptr = JS_IsObject(proto) ? JS_VALUE_GET_PTR(proto) : nullptr;
    JS_FreeValue(ctx, proto);
    JS_FreeValue(ctx, objCtor);
    JS_FreeValue(ctx, g);
    return ptr;
}

void protectCModuleObjectFromVueReactivity(JSContext *ctx,
                                           JSValueConst obj,
                                           int depth,
                                           std::unordered_set<void *> &visited) {
    if (!ctx || !JS_IsObject(obj) || depth > 3 || JS_IsFunction(ctx, obj) || JS_IsArray(ctx, obj)) {
        return;
    }
    void *ptr = JS_VALUE_GET_PTR(obj);
    if (!ptr || ptr == getBuiltinObjectProtoPtr(ctx) || !visited.insert(ptr).second) {
        return;
    }

    // Define non-enumerable `_isVue: true` so Vue 2's observe() never installs
    // reactiveGetter/reactiveSetter on native CModule namespaces like bridge.Fetch.
    JSAtom vueAtom = JS_NewAtom(ctx, "_isVue");
    if (vueAtom != JS_ATOM_NULL) {
        JSPropertyDescriptor existing{};
        int has = JS_GetOwnProperty(ctx, &existing, obj, vueAtom);
        if (has > 0) {
            JS_FreeValue(ctx, existing.value);
            JS_FreeValue(ctx, existing.getter);
            JS_FreeValue(ctx, existing.setter);
        } else if (has == 0) {
            if (JS_DefinePropertyValue(ctx, obj, vueAtom, JS_TRUE, JS_PROP_CONFIGURABLE) < 0) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
        JS_FreeAtom(ctx, vueAtom);
    }

    if (depth >= 3) return;
    JSPropertyEnum *tab = nullptr;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, obj, JS_GPN_STRING_MASK) < 0) {
        return;
    }
    for (uint32_t i = 0; i < len; ++i) {
        JSAtom atom = tab[i].atom;
        const char *kCStr = JS_AtomToCString(ctx, atom);
        if (!kCStr) continue;
        std::string propName(kCStr);
        JS_FreeCString(ctx, kCStr);
        if (propName == "__proto__" || propName == "constructor" ||
            propName == "_isVue" || propName == "__ob__") {
            continue;
        }
        JSPropertyDescriptor desc{};
        if (JS_GetOwnProperty(ctx, &desc, obj, atom) > 0) {
            if ((desc.flags & JS_PROP_GETSET) == 0 && JS_IsObject(desc.value)) {
                protectCModuleObjectFromVueReactivity(ctx, desc.value, depth + 1, visited);
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }
    }
    JS_FreePropertyEnum(ctx, tab, len);
}

std::string summarizeJsObjectSchema(JSContext *ctx, JSValueConst obj, int depth) {
    if (!ctx) return "undefined";
    if (JS_IsFunction(ctx, obj)) {
        if (JS_IsConstructor(ctx, obj) && depth == 0) {
            std::vector<std::string> methods;
            JSValue cproto = JS_GetPropertyStr(ctx, obj, "prototype");
            if (JS_IsObject(cproto)) {
                JSPropertyEnum *tab = nullptr;
                uint32_t len = 0;
                if (JS_GetOwnPropertyNames(ctx, &tab, &len, cproto, JS_GPN_STRING_MASK) >= 0) {
                    for (uint32_t i = 0; i < len && methods.size() < 40; ++i) {
                        const char *k = JS_AtomToCString(ctx, tab[i].atom);
                        if (k) {
                            if (std::strcmp(k, "constructor") != 0 && std::strcmp(k, "__esModule") != 0 &&
                                std::strcmp(k, "__ob__") != 0 && std::strcmp(k, "_isVue") != 0) {
                                methods.emplace_back(k);
                            }
                            JS_FreeCString(ctx, k);
                        }
                    }
                    JS_FreePropertyEnum(ctx, tab, len);
                }
            }
            JS_FreeValue(ctx, cproto);
            if (methods.empty()) return "class";
            std::string s = "class{";
            size_t lim = std::min<size_t>(methods.size(), 24);
            for (size_t i = 0; i < lim; ++i) {
                if (i > 0) s += ",";
                s += methods[i];
            }
            if (methods.size() > lim) s += ",...";
            s += "}";
            return s;
        }
        return "function";
    }
    if (!JS_IsObject(obj) || depth > 1) return JS_IsArray(ctx, obj) ? "array" : "value";

    std::vector<std::string> names;
    auto collectFrom = [&](JSValueConst target) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, target, JS_GPN_STRING_MASK) < 0) return;
        for (uint32_t i = 0; i < len && names.size() < 40; ++i) {
            const char *k = JS_AtomToCString(ctx, tab[i].atom);
            if (k) {
                if (std::strcmp(k, "constructor") != 0 && std::strcmp(k, "__esModule") != 0 &&
                    std::strcmp(k, "__ob__") != 0 && std::strcmp(k, "_isVue") != 0) {
                    if (std::find(names.begin(), names.end(), k) == names.end()) {
                        names.emplace_back(k);
                    }
                }
                JS_FreeCString(ctx, k);
            }
        }
        JS_FreePropertyEnum(ctx, tab, len);
    };

    collectFrom(obj);
    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    JSValue proto = JS_GetPrototype(ctx, obj);
    if (JS_IsObject(proto) && JS_VALUE_GET_PTR(proto) != objProtoPtr) {
        collectFrom(proto);
    }
    JS_FreeValue(ctx, proto);

    std::string s = "object{";
    size_t lim = std::min<size_t>(names.size(), 24);
    for (size_t i = 0; i < lim; ++i) {
        if (i > 0) s += ",";
        s += names[i];
    }
    if (names.size() > lim) s += ",...";
    s += "}";
    return s;
}

void wrapExternalModuleObject(JSContext *ctx,
                              JSValueConst obj,
                              const std::string &modName,
                              const std::string &prefix,
                              bool passthroughOnly,
                              int depth,
                              std::unordered_set<void *> &visited) {
    if (!ctx || !JS_IsObject(obj) || depth > 2) return;
    void *ptr = JS_VALUE_GET_PTR(obj);
    if (!ptr || !visited.insert(ptr).second) return;

    auto wrapOwnOnTarget = [&](JSValueConst target) {
        JSPropertyEnum *tab = nullptr;
        uint32_t len = 0;
        if (JS_GetOwnPropertyNames(ctx, &tab, &len, target, JS_GPN_STRING_MASK) < 0) {
            return;
        }

        for (uint32_t i = 0; i < len; ++i) {
            JSAtom atom = tab[i].atom;
            const char *kCStr = JS_AtomToCString(ctx, atom);
            if (!kCStr) continue;
            std::string propName(kCStr);
            JS_FreeCString(ctx, kCStr);
            if (propName == "__esModule" || propName == "constructor" || propName == "__proto__" ||
                propName == "__ob__" || propName == "_isVue") {
                continue;
            }

            JSPropertyDescriptor desc{};
            int gop = JS_GetOwnProperty(ctx, &desc, target, atom);
            if (gop <= 0) continue;

            const bool isGetSet = (desc.flags & JS_PROP_GETSET) != 0;
            if (!isGetSet) {
                std::string memberPath = prefix.empty() ? propName : (prefix + "." + propName);
                if (JS_IsFunction(ctx, desc.value)) {
                    if (JS_IsConstructor(ctx, desc.value)) {
                        // Never replace a constructor function (JS_NewCFunctionData drops constructor bit & .prototype).
                        if (depth < 2) {
                            JSValue cproto = JS_GetPropertyStr(ctx, desc.value, "prototype");
                            if (JS_IsObject(cproto) && JS_VALUE_GET_PTR(cproto) != getBuiltinObjectProtoPtr(ctx)) {
                                wrapExternalModuleObject(ctx, cproto, modName, memberPath + ".prototype",
                                                         passthroughOnly, depth + 1, visited);
                            }
                            JS_FreeValue(ctx, cproto);
                        }
                    } else if ((desc.flags & (JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE)) != 0) {
                        JSValue data[3] = {
                            JS_DupValue(ctx, desc.value),
                            JS_NewString(ctx, modName.c_str()),
                            JS_NewString(ctx, memberPath.c_str())
                        };
                        JSValue wrapped = JS_NewCFunctionData(ctx, cmoduleProxyTrampoline, 0,
                                                              passthroughOnly ? 1 : 0, 3, data);
                        JS_FreeValue(ctx, data[0]);
                        JS_FreeValue(ctx, data[1]);
                        JS_FreeValue(ctx, data[2]);
                        if (!JS_IsException(wrapped)) {
                            if (JS_DefinePropertyValue(ctx, target, atom, wrapped,
                                                       desc.flags & JS_PROP_C_W_E) < 0) {
                                JS_FreeValue(ctx, JS_GetException(ctx));
                            }
                        } else {
                            JS_FreeValue(ctx, JS_GetException(ctx));
                        }
                    }
                } else if (JS_IsObject(desc.value) && depth < 2) {
                    wrapExternalModuleObject(ctx, desc.value, modName, memberPath,
                                             passthroughOnly, depth + 1, visited);
                }
            }
            JS_FreeValue(ctx, desc.value);
            JS_FreeValue(ctx, desc.getter);
            JS_FreeValue(ctx, desc.setter);
        }

        JS_FreePropertyEnum(ctx, tab, len);
    };

    wrapOwnOnTarget(obj);

    // Also inspect & wrap non-Object.prototype class prototypes (e.g. ShellBridge, FilesBridge, VideoBridge, CameraBridge)
    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    JSValue proto = JS_GetPrototype(ctx, obj);
    if (JS_IsObject(proto)) {
        void *pptr = JS_VALUE_GET_PTR(proto);
        if (pptr && pptr != objProtoPtr && visited.insert(pptr).second) {
            wrapOwnOnTarget(proto);
        }
    }
    JS_FreeValue(ctx, proto);
}

} // namespace

GuardrailMode parseGuardrailModeStr(const std::string &s) {
    std::string lv = toLowerAscii(s);
    if (lv == "0" || lv == "off" || lv == "false" || lv == "disable") {
        return GuardrailMode::Off;
    }
    if (lv == "1" || lv == "warn" || lv == "audit") {
        return GuardrailMode::Warn;
    }
    return GuardrailMode::Enforce;
}

const char *guardrailModeName(GuardrailMode mode) {
    switch (mode) {
        case GuardrailMode::Off: return "off";
        case GuardrailMode::Warn: return "warn";
        case GuardrailMode::Enforce:
        default: return "enforce";
    }
}

const char *appEngineChoiceName(AppEngineChoice c) {
    switch (c) {
        case AppEngineChoice::OpenFalcon:   return "openfalcon";
        case AppEngineChoice::StockSidecar: return "stock";
        case AppEngineChoice::Auto:
        default:                            return "auto";
    }
}

AppEngineChoice parseAppEngineChoiceStr(const std::string &s, AppEngineChoice fallback) {
    std::string lv = toLowerAscii(s);
    if (lv == "auto" || lv == "default") return AppEngineChoice::Auto;
    if (lv == "openfalcon" || lv == "native" || lv == "of") return AppEngineChoice::OpenFalcon;
    if (lv == "stock" || lv == "sidecar" || lv == "falcon") return AppEngineChoice::StockSidecar;
    return fallback;
}

const char *appGuardrailChoiceName(AppGuardrailChoice c) {
    switch (c) {
        case AppGuardrailChoice::Enforce: return "enforce";
        case AppGuardrailChoice::Warn:    return "warn";
        case AppGuardrailChoice::Off:     return "off";
        case AppGuardrailChoice::Inherit:
        default:                          return "inherit";
    }
}

AppGuardrailChoice parseAppGuardrailChoiceStr(const std::string &s, AppGuardrailChoice fallback) {
    std::string lv = toLowerAscii(s);
    if (lv == "inherit" || lv == "auto" || lv == "global") return AppGuardrailChoice::Inherit;
    if (lv == "enforce" || lv == "strict" || lv == "2") return AppGuardrailChoice::Enforce;
    if (lv == "warn" || lv == "audit" || lv == "1") return AppGuardrailChoice::Warn;
    if (lv == "off" || lv == "disable" || lv == "0") return AppGuardrailChoice::Off;
    return fallback;
}

std::string runtimeGuardrailPolicyPath() {
    if (const char *env = std::getenv("OPENFALCON_POLICY_PATH"); env && env[0]) {
        return std::string(env);
    }
    const std::string root = resolveOpenFalconRootDir();
    struct stat st{};
    if (root != "/tmp/openfalcon" && ::stat(root.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        return root + "/runtime_guardrail_policy.json";
    }
    return "/tmp/openfalcon_runtime_guardrail_policy.json";
}

namespace {

RuntimeGuardrailPolicy parsePolicyJsonText(const std::string &txt) {
    RuntimeGuardrailPolicy pol;
    if (txt.empty()) return pol;
    std::string err;
    JQuick::Json root = JQuick::Json::parse(txt, err);
    if (!err.empty() || !root.is_object()) return pol;

    if (root["globalMode"].is_string()) {
        pol.globalMode = parseGuardrailModeStr(root["globalMode"].string_value());
    }
    if (root["categoryFlags"].is_number()) {
        pol.categoryFlags = static_cast<uint32_t>(root["categoryFlags"].int_value()) & kGuardProtectAllDefault;
    } else {
        uint32_t flags = pol.categoryFlags;
        auto optFlag = [&](const char *k, uint32_t bit) {
            if (root[k].is_bool()) {
                if (root[k].bool_value()) flags |= bit;
                else flags &= ~bit;
            }
        };
        optFlag("protectInputGrab", kGuardProtectInputGrab);
        optFlag("protectSystemFs", kGuardProtectSystemFs);
        optFlag("protectCoreDaemons", kGuardProtectCoreDaemons);
        optFlag("protectDisplayHijack", kGuardProtectDisplayHijack);
        pol.categoryFlags = flags;
    }
    if (root["thirdPartyPreferEngine"].is_string()) {
        AppEngineChoice pref = parseAppEngineChoiceStr(
            root["thirdPartyPreferEngine"].string_value(), AppEngineChoice::StockSidecar);
        pol.thirdPartyPreferEngine = (pref == AppEngineChoice::OpenFalcon)
                                         ? AppEngineChoice::OpenFalcon
                                         : AppEngineChoice::StockSidecar;
    }
    const JQuick::Json &perApp = root["perApp"];
    if (perApp.is_object()) {
        for (const auto &kv : perApp.object_items()) {
            if (kv.first.empty() || !kv.second.is_object()) continue;
            AppRuntimeOverride ov;
            if (kv.second["engine"].is_string()) {
                ov.engine = parseAppEngineChoiceStr(kv.second["engine"].string_value(), AppEngineChoice::Auto);
            }
            if (kv.second["guardrail"].is_string()) {
                ov.guardrail = parseAppGuardrailChoiceStr(
                    kv.second["guardrail"].string_value(), AppGuardrailChoice::Inherit);
            }
            if (ov.engine != AppEngineChoice::Auto || ov.guardrail != AppGuardrailChoice::Inherit) {
                pol.perApp[kv.first] = ov;
            }
        }
    }
    return pol;
}

bool writePolicyFileAtomic(const RuntimeGuardrailPolicy &pol) {
    JQuick::Json::object perAppObj;
    for (const auto &kv : pol.perApp) {
        if (kv.first.empty()) continue;
        if (kv.second.engine == AppEngineChoice::Auto &&
            kv.second.guardrail == AppGuardrailChoice::Inherit) {
            continue;
        }
        JQuick::Json::object entry;
        entry["engine"] = std::string(appEngineChoiceName(kv.second.engine));
        entry["guardrail"] = std::string(appGuardrailChoiceName(kv.second.guardrail));
        perAppObj[kv.first] = JQuick::Json(std::move(entry));
    }

    JQuick::Json::object root;
    root["version"] = 1;
    root["globalMode"] = std::string(guardrailModeName(pol.globalMode));
    root["categoryFlags"] = static_cast<int>(pol.categoryFlags);
    root["protectInputGrab"] = (pol.categoryFlags & kGuardProtectInputGrab) != 0;
    root["protectSystemFs"] = (pol.categoryFlags & kGuardProtectSystemFs) != 0;
    root["protectCoreDaemons"] = (pol.categoryFlags & kGuardProtectCoreDaemons) != 0;
    root["protectDisplayHijack"] = (pol.categoryFlags & kGuardProtectDisplayHijack) != 0;
    root["thirdPartyPreferEngine"] = std::string(appEngineChoiceName(pol.thirdPartyPreferEngine));
    root["perApp"] = JQuick::Json(std::move(perAppObj));

    const std::string jsonOut = JQuick::Json(std::move(root)).dump() + "\n";
    const std::string dst = runtimeGuardrailPolicyPath();
    const std::string tmp = dst + ".tmp";
    FILE *fp = ::fopen(tmp.c_str(), "wb");
    if (!fp) return false;
    const size_t wr = std::fwrite(jsonOut.data(), 1, jsonOut.size(), fp);
    std::fflush(fp);
    (void)::fsync(::fileno(fp));
    ::fclose(fp);
    if (wr != jsonOut.size()) {
        ::unlink(tmp.c_str());
        return false;
    }
    const bool ok = (::rename(tmp.c_str(), dst.c_str()) == 0);
    if (ok) {
        struct stat st{};
        if (::stat(dst.c_str(), &st) == 0) {
            std::lock_guard<std::mutex> lk(g_policyMutex);
            g_lastPolicyMtim = st.st_mtim;
            g_lastPolicySize = st.st_size;
            g_hasPolicyStat = true;
        }
    }
    return ok;
}

GuardrailMode resolveEffectiveGuardrailModeLocked(const std::string &appId) {
    auto it = g_policy.perApp.find(appId);
    if (it != g_policy.perApp.end()) {
        switch (it->second.guardrail) {
            case AppGuardrailChoice::Enforce: return GuardrailMode::Enforce;
            case AppGuardrailChoice::Warn:    return GuardrailMode::Warn;
            case AppGuardrailChoice::Off:     return GuardrailMode::Off;
            case AppGuardrailChoice::Inherit:
            default:                          break;
        }
    }
    return g_policy.globalMode;
}

bool reloadPolicyLocked(bool force) {
    const std::string path = runtimeGuardrailPolicyPath();
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
        return false;
    }
    if (!force && g_hasPolicyStat &&
        st.st_mtim.tv_sec == g_lastPolicyMtim.tv_sec &&
        st.st_mtim.tv_nsec == g_lastPolicyMtim.tv_nsec &&
        st.st_size == g_lastPolicySize) {
        return false;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    RuntimeGuardrailPolicy loaded = parsePolicyJsonText(txt);
    g_policy = std::move(loaded);
    g_lastPolicyMtim = st.st_mtim;
    g_lastPolicySize = st.st_size;
    g_hasPolicyStat = true;
    const GuardrailMode eff = resolveEffectiveGuardrailModeLocked(g_activeGuardAppId);
    g_guardrailMode.store(static_cast<uint8_t>(eff), std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(g_policy.categoryFlags, std::memory_order_relaxed);
    return true;
}

} // namespace

void initGuardrailFromEnv() {
    RuntimeGuardrailPolicy loaded;
    struct stat policySt{};
    bool hasPolicySt = false;
    {
        const std::string path = runtimeGuardrailPolicyPath();
        if (::stat(path.c_str(), &policySt) == 0) {
            hasPolicySt = true;
        }
        std::ifstream ifs(path, std::ios::binary);
        if (ifs.is_open()) {
            std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            loaded = parsePolicyJsonText(txt);
        }
    }

    GuardrailMode activeMode = loaded.globalMode;
    if (const char *env = std::getenv("OPENFALCON_GUARDRAIL")) {
        if (env[0]) activeMode = parseGuardrailModeStr(env);
    }

    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_policy = loaded;
        if (hasPolicySt) {
            g_lastPolicyMtim = policySt.st_mtim;
            g_lastPolicySize = policySt.st_size;
            g_hasPolicyStat = true;
        }
    }
    g_guardrailMode.store(static_cast<uint8_t>(activeMode), std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(loaded.categoryFlags, std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/Guardrail] Initialized mode=%s flags=0x%x prefer3p=%s (overrides=%zu)\n",
                 guardrailModeName(activeMode),
                 loaded.categoryFlags,
                 appEngineChoiceName(loaded.thirdPartyPreferEngine),
                 loaded.perApp.size());

    if (const char *tc = std::getenv("OPENFALCON_TRACE_CMOD")) {
        if (tc[0] == '1' || toLowerAscii(tc) == "true" || toLowerAscii(tc) == "on") {
            g_cmodTraceEnabled.store(true, std::memory_order_relaxed);
            std::fprintf(stderr, "[OpenFalcon/CModTrace] Enabled via OPENFALCON_TRACE_CMOD\n");
        }
    }
}

void setGuardrailMode(GuardrailMode mode) {
    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_policy.globalMode = mode;
    }
    g_guardrailMode.store(static_cast<uint8_t>(mode), std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/Guardrail] Mode switched to %s\n", guardrailModeName(mode));
}

bool reloadRuntimeGuardrailPolicyFromDisk(bool force) {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    return reloadPolicyLocked(force);
}

RuntimeGuardrailPolicy getRuntimeGuardrailPolicy() {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    (void)reloadPolicyLocked(false);
    return g_policy;
}

bool saveRuntimeGuardrailPolicy(const RuntimeGuardrailPolicy &policy) {
    RuntimeGuardrailPolicy clean = policy;
    clean.categoryFlags &= kGuardProtectAllDefault;
    if (clean.thirdPartyPreferEngine == AppEngineChoice::Auto) {
        clean.thirdPartyPreferEngine = AppEngineChoice::StockSidecar;
    }
    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_policy = clean;
    }
    g_guardrailMode.store(static_cast<uint8_t>(resolveEffectiveGuardrailMode(g_activeGuardAppId)),
                          std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(clean.categoryFlags, std::memory_order_relaxed);
    return writePolicyFileAtomic(clean);
}

bool updateGlobalGuardrailPolicy(const GuardrailMode *globalMode,
                                 const uint32_t *categoryFlags,
                                 const AppEngineChoice *thirdPartyPreferEngine) {
    RuntimeGuardrailPolicy copy = getRuntimeGuardrailPolicy();
    if (globalMode) copy.globalMode = *globalMode;
    if (categoryFlags) copy.categoryFlags = (*categoryFlags) & kGuardProtectAllDefault;
    if (thirdPartyPreferEngine) {
        copy.thirdPartyPreferEngine = (*thirdPartyPreferEngine == AppEngineChoice::OpenFalcon)
                                          ? AppEngineChoice::OpenFalcon
                                          : AppEngineChoice::StockSidecar;
    }
    return saveRuntimeGuardrailPolicy(copy);
}

bool setAppRuntimePolicyOverride(const std::string &appId,
                                 const AppEngineChoice *engine,
                                 const AppGuardrailChoice *guardrail) {
    if (appId.empty()) return false;
    RuntimeGuardrailPolicy copy = getRuntimeGuardrailPolicy();
    AppRuntimeOverride cur = copy.perApp[appId];
    if (engine) cur.engine = *engine;
    if (guardrail) cur.guardrail = *guardrail;
    if (cur.engine == AppEngineChoice::Auto && cur.guardrail == AppGuardrailChoice::Inherit) {
        copy.perApp.erase(appId);
    } else {
        copy.perApp[appId] = cur;
    }
    return saveRuntimeGuardrailPolicy(copy);
}

AppRuntimeOverride getAppRuntimePolicyOverride(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    auto it = g_policy.perApp.find(appId);
    if (it != g_policy.perApp.end()) return it->second;
    return {};
}

AppEngineChoice resolveEffectiveEngine(const std::string &appId,
                                       bool isSystemPreset,
                                       bool isOfExclusive,
                                       bool requires32BitCompat,
                                       bool stockSidecarAvailable) {
    if (isOfExclusive || !stockSidecarAvailable) {
        return AppEngineChoice::OpenFalcon;
    }
    RuntimeGuardrailPolicy copy = getRuntimeGuardrailPolicy();
    auto it = copy.perApp.find(appId);
    if (it != copy.perApp.end() && it->second.engine != AppEngineChoice::Auto) {
        return it->second.engine;
    }
    if (requires32BitCompat) {
        return AppEngineChoice::OpenFalcon;
    }
    if (isSystemPreset) {
        return AppEngineChoice::StockSidecar;
    }
    return (copy.thirdPartyPreferEngine == AppEngineChoice::OpenFalcon)
               ? AppEngineChoice::OpenFalcon
               : AppEngineChoice::StockSidecar;
}

GuardrailMode resolveEffectiveGuardrailMode(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_policyMutex);
    (void)reloadPolicyLocked(false);
    return resolveEffectiveGuardrailModeLocked(appId);
}

void setActiveGuardrailAppContext(const std::string &appId,
                                  GuardrailMode effectiveMode,
                                  uint32_t categoryFlags) {
    {
        std::lock_guard<std::mutex> lk(g_policyMutex);
        g_activeGuardAppId = appId;
    }
    g_guardrailMode.store(static_cast<uint8_t>(effectiveMode), std::memory_order_relaxed);
    g_guardrailCategoryFlags.store(categoryFlags & kGuardProtectAllDefault, std::memory_order_relaxed);
}

GuardrailStats getGuardrailStats() {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    return GuardrailStats{
        g_totalBlockedCount,
        g_totalSanitizedCount,
        g_totalWarnedCount,
        g_totalReapedGrabCount,
    };
}

std::vector<GuardrailEventRecord> getRecentGuardrailEvents(size_t maxCount) {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    std::vector<GuardrailEventRecord> out;
    const size_t n = std::min(maxCount, g_guardEvents.size());
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const auto &e = g_guardEvents[g_guardEvents.size() - 1 - i];
        out.push_back(GuardrailEventRecord{
            e.seq, e.timestampMs, e.appId, e.engine, e.action, e.category, e.api, e.target, e.reason});
    }
    return out;
}

void clearGuardrailEvents() {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    g_guardEvents.clear();
    g_toastedCategories.clear();
}

void setCModuleTraceEnabled(bool enabled) {
    g_cmodTraceEnabled.store(enabled, std::memory_order_relaxed);
    std::fprintf(stderr, "[OpenFalcon/CModTrace] %s\n", enabled ? "enabled" : "disabled");
}

void setGuardrailToastCallback(GuardrailToastCallback cb) {
    std::lock_guard<std::mutex> lk(g_guardMutex);
    g_toastCb = std::move(cb);
}

void setActiveWindowRotated180(bool rotated180) {
    g_windowRotated180.store(rotated180, std::memory_order_relaxed);
}

bool isActiveWindowRotated180() {
    return g_windowRotated180.load(std::memory_order_relaxed);
}

void installPluginMediaHooks(const std::string &pluginSoPath) {
    if (pluginSoPath.empty()) return;
    std::string canon = resolveRealOrNearestParent(pluginSoPath);
    if (canon.empty()) canon = pluginSoPath;
    if (hasPathPrefix(canon, "/etc/miniapp") || hasPathPrefix(canon, "/oem") ||
        hasPathPrefix(canon, "/usr/lib")) {
        return;
    }

    {
        std::lock_guard<std::mutex> lk(g_pluginHookMutex);
        if (!g_hookedPluginPaths.insert(canon).second) return;
    }

    ::setenv("GST_VIDEO_FLIP_USE_RGA", "1", 0);

    if (void *h = ::dlopen(canon.c_str(), RTLD_LAZY | RTLD_NOLOAD)) {
        using CleanupFn = void (*)();
        auto vidClean = reinterpret_cast<CleanupFn>(::dlsym(h, "_ZN11VideoBridge15ForceReleaseAllEv"));
        auto camClean = reinterpret_cast<CleanupFn>(::dlsym(h, "_ZN12CameraBridge15ForceReleaseAllEv"));
        const std::string ownerAppId = inferAppIdForPluginPath(canon);
        auto addEntry = [&](CleanupFn fn) {
            if (!fn) return;
            for (const auto &existing : g_mediaCleanupFns) {
                if (existing.fn == fn && existing.appId == ownerAppId) return;
            }
            g_mediaCleanupFns.push_back({ownerAppId, fn});
        };
        {
            std::lock_guard<std::mutex> lk(g_pluginHookMutex);
            addEntry(vidClean);
            addEntry(camClean);
        }
        ::dlclose(h);
    }

    openfalcon::installPluginVhalHooks(canon);
    const ResolvedVideoBackend vb = resolveVideoBackend();
    std::fprintf(stderr,
                 "[OpenFalcon/Video] Hooked plugin %s (backend=%s)\n",
                 canon.c_str(), vb.summary.c_str());
}

void *vhalLookupPluginDlsym(void *handle, const char *symbol) {
    void *sym = ::dlsym(handle, symbol);
    if (sym && symbol && std::strcmp(symbol, "gst_parse_launch") == 0) {
        g_realGstParseLaunch.store(reinterpret_cast<GstParseLaunchFn>(sym), std::memory_order_release);
        return reinterpret_cast<void *>(&wrappedGstParseLaunch);
    }
    return sym;
}

std::string rewriteGstPipelineForDevice(const std::string &desc) {
    return rewriteGstPipelineForDeviceImpl(desc);
}

void forceReleasePluginMediaPipelines() {
    clearUnderlayIfToken(0);
    std::vector<PluginMediaCleanupEntry> entries;
    {
        std::lock_guard<std::mutex> lk(g_pluginHookMutex);
        entries = g_mediaCleanupFns;
    }
    for (const auto &e : entries) {
        if (e.fn) e.fn();
    }
}

void forceReleasePluginMediaPipelinesForApp(const std::string &appId) {
    if (appId.empty()) return;
    clearUnderlayIfToken(0, appId);
    std::vector<PluginMediaCleanupEntry> entries;
    {
        std::lock_guard<std::mutex> lk(g_pluginHookMutex);
        entries = g_mediaCleanupFns;
    }
    for (const auto &e : entries) {
        if (e.fn && e.appId == appId) e.fn();
    }
}

uint64_t getExternalVideoUnderlaySeq() {
    return externalUnderlay().seq.load(std::memory_order_acquire);
}

bool lockExternalVideoUnderlayFrame(const uint32_t **outArgb,
                                    int *outW,
                                    int *outH,
                                    int *outStrideBytes,
                                    uint64_t *outSeq) {
    auto &u = externalUnderlay();
    u.mu.lock();
    const uint64_t s = u.seq.load(std::memory_order_acquire);
    if (s == 0 || u.argb.empty() || u.width <= 0 || u.height <= 0) {
        u.mu.unlock();
        return false;
    }
    if (outArgb) *outArgb = u.argb.data();
    if (outW) *outW = u.width;
    if (outH) *outH = u.height;
    if (outStrideBytes) *outStrideBytes = u.width * 4;
    if (outSeq) *outSeq = s;
    return true;
}

void unlockExternalVideoUnderlayFrame() {
    externalUnderlay().mu.unlock();
}

void clearExternalVideoUnderlayFrame() {
    clearUnderlayIfToken(0);
}

void setExternalVideoUnderlayWakeCallback(std::function<void()> cb) {
    auto &u = externalUnderlay();
    std::lock_guard<std::mutex> lk(u.wakeMu);
    u.wakeCb = std::move(cb);
}

bool probeDrmOverlayPlane(int planeId) {
    const VideoProbeFacts &facts = probeVideoFacts();
    auto probeDynamic = [&](int pid) -> bool {
        if (!facts.hasKmsSink) {
            g_drmProbeDetail = "Device lacks libgstkms.so";
            return false;
        }
        if (pid <= 0) {
            const bool ok = (facts.preferredFreePlaneId > 0);
            g_drmProbeDetail = ok
                ? ("libgstkms.so and free plane[" + std::to_string(facts.preferredFreePlaneId) + "] present")
                : (std::string("Device lacks free kmssink overlay plane (hasKmsSink=true") +
                   (facts.planesSeen.empty() ? "" : (", drmPlanes=[" + facts.planesSeen + "]")) + ")");
            return ok;
        }
        auto it = facts.planes.find(pid);
        const bool ok = (it != facts.planes.end()) && !it->second.first;
        g_drmProbeDetail = ok
            ? ("libgstkms.so and free plane[" + std::to_string(pid) + "] present")
            : (std::string("Device lacks kmssink overlay plane ") + std::to_string(pid) +
               " (hasKmsSink=true" +
               (facts.planesSeen.empty() ? "" : (", drmPlanes=[" + facts.planesSeen + "]")) + ")");
        return ok;
    };

    if (planeId != 75) {
        return probeDynamic(planeId);
    }

    std::call_once(g_drmProbeOnce, [&facts, &probeDynamic]() {
        (void)facts;
        g_drmPlane75Valid = probeDynamic(75);
    });
    return g_drmPlane75Valid;
}

// Strip benign /dev/null and fd-dup redirections (e.g. `2>/dev/null`, `2>&1`) before checking `>` file writes.
std::string stripBenignShellRedirections(const std::string &low) {
    std::string out = low;
    for (const char *fdDup : {"2>&1", "1>&2", ">&2", ">&1"}) {
        size_t pos = 0;
        const size_t n = std::strlen(fdDup);
        while ((pos = out.find(fdDup, pos)) != std::string::npos) {
            out.replace(pos, n, " ");
        }
    }
    size_t pos = 0;
    while ((pos = out.find('>', pos)) != std::string::npos) {
        size_t start = pos;
        if (start > 0 && (out[start - 1] == '1' || out[start - 1] == '2' || out[start - 1] == '&')) {
            if (start == 1 || std::isspace(static_cast<unsigned char>(out[start - 2])) ||
                out[start - 2] == ';' || out[start - 2] == '|' || out[start - 2] == '&' || out[start - 2] == '(') {
                --start;
            }
        }
        size_t p = pos + 1;
        if (p < out.size() && out[p] == '>') ++p;
        while (p < out.size() && (out[p] == ' ' || out[p] == '\t')) ++p;
        if (out.compare(p, 9, "/dev/null") == 0) {
            size_t end = p + 9;
            if (end == out.size() || std::isspace(static_cast<unsigned char>(out[end])) ||
                out[end] == ';' || out[end] == '|' || out[end] == '&' || out[end] == ')' || out[end] == '"' || out[end] == '\'') {
                out.replace(start, end - start, " ");
                pos = start;
                continue;
            }
        }
        ++pos;
    }
    return out;
}

GuardrailVerdict classifyShellCommand(const std::string &cmd, const std::string &appId) {
    return classifyShellCommandForPolicy(cmd, guardrailCategoryFlags(), appId);
}

GuardrailVerdict classifyShellCommandForPolicy(const std::string &cmd,
                                               uint32_t categoryFlags,
                                               const std::string & /*appId*/) {
    GuardrailVerdict out;
    if (cmd.empty()) return out;

    std::string combined = cmd;
    std::string scriptPath = extractFirstShellScriptTarget(cmd);
    if (!scriptPath.empty()) {
        std::ifstream ifs(scriptPath, std::ios::binary);
        if (ifs.is_open()) {
            std::string buf(65536, '\0');
            ifs.read(&buf[0], static_cast<std::streamsize>(buf.size()));
            buf.resize(static_cast<size_t>(ifs.gcount()));
            if (!buf.empty()) {
                combined.push_back('\n');
                combined += buf;
            }
        }
    }

    const std::string low = toLowerAscii(combined);

    // 1. Exclusive evdev grab / dualkey button hijacking
    if ((categoryFlags & kGuardProtectInputGrab) != 0 &&
        ((low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) ||
         low.find("shota_dualkey") != std::string::npos ||
         low.find("loli_dualkey") != std::string::npos ||
         low.find("dualkey_final.sh") != std::string::npos)) {
        out.blocked = true;
        out.neutralizeSuccess = true;
        out.category = "input_grab";
        out.target = scriptPath.empty() ? "evtest --grab" : scriptPath;
        out.reason = "Exclusive input device grab (evtest --grab / dualkey daemon) can permanently disable HOME/POWER keys";
        return out;
    }

    // 2. Killing ADB / SSH recovery paths
    if ((categoryFlags & kGuardProtectCoreDaemons) != 0 &&
        (((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos ||
           low.find("kill ") != std::string::npos) &&
          (low.find("adbd") != std::string::npos || low.find("sshd") != std::string::npos ||
           low.find("remote_debug") != std::string::npos)) ||
         (low.find("rm ") != std::string::npos && low.find(".adb_auth_verified") != std::string::npos))) {
        out.blocked = true;
        out.category = "adb_kill";
        out.target = "adbd/sshd";
        out.reason = "Killing adbd/sshd or removing ADB auth marker severs device recovery";
        return out;
    }

    // 3. Killing active UI/runtime/compositor processes
    const bool isSafeMiniappRestart =
        (low.find("miniapp_cli ") != std::string::npos &&
         low.find("pkill") == std::string::npos &&
         low.find("killall") == std::string::npos);
    if ((categoryFlags & kGuardProtectCoreDaemons) != 0 && !isSafeMiniappRestart &&
        (low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos)) {
        for (const char *proc : {"of-agent", "weston", "surfaceflinger", "guardian_run", "rundictpen", "bluealsa"}) {
            if (low.find(proc) != std::string::npos) {
                out.blocked = true;
                out.category = "runtime_kill";
                out.target = proc;
                out.reason = std::string("Killing critical system/runtime daemon '") + proc + "' risks black screen";
                return out;
            }
        }
        // Check exact token `miniapp` (avoid false match on something else? still only inside pkill/killall)
        if (low.find("miniapp") != std::string::npos && low.find("miniapp_cli") == std::string::npos) {
            out.blocked = true;
            out.category = "runtime_kill";
            out.target = "miniapp";
            out.reason = "Killing miniapp runtime directly risks UI black screen";
            return out;
        }
    }

    // 4. Hardcoded kmssink DRM overlay hijack
    if ((categoryFlags & kGuardProtectDisplayHijack) != 0 &&
        low.find("kmssink") != std::string::npos) {
        int planeId = -1;
        size_t pos = low.find("plane-id=");
        if (pos != std::string::npos) {
            planeId = std::atoi(low.c_str() + pos + 9);
        }
        const VideoProbeFacts &facts = probeVideoFacts();
        const bool busyPrimary = (planeId > 0 && facts.activePrimaryPlaneId == planeId);
        if (planeId < 0 || busyPrimary || !probeDrmOverlayPlane(planeId)) {
            out.blocked = true;
            out.category = "drm_hijack";
            out.target = (planeId >= 0) ? ("kmssink plane-id=" + std::to_string(planeId)) : "kmssink";
            out.reason = (planeId >= 0)
                             ? ("Unsupported or unsafe DRM plane-id=" + std::to_string(planeId) + " for kmssink")
                             : "kmssink DRM overlay is unsafe under compositor";
            return out;
        }
    }

    if ((categoryFlags & kGuardProtectDisplayHijack) != 0) {
        for (const char *drmProc : {"pen-gpu-owner", "browser-supervisor", "pen_browser", "scp-web-host",
                                    "retro-wrap", "gbaplayer2", "nesplayer", "gbplayer"}) {
            if (low.find(drmProc) != std::string::npos) {
                out.blocked = true;
                out.category = "drm_hijack";
                out.target = drmProc;
                out.reason = "Standalone DRM-master compositor/display binary conflicts with active OpenFalcon display controller";
                return out;
            }
        }
    }

    // 5a. Block-device / kernel module / system remount mutation
    if ((categoryFlags & kGuardProtectCoreDaemons) != 0 &&
        (low.find("of=/dev/mmcblk") != std::string::npos ||
         low.find("of=/dev/mtd") != std::string::npos ||
         low.find("flashcp") != std::string::npos ||
         low.find("nandwrite") != std::string::npos ||
         low.find("mtd_debug") != std::string::npos ||
         low.find("mkfs") != std::string::npos ||
         low.find("fdisk ") != std::string::npos ||
         low.find("parted ") != std::string::npos ||
         low.find("insmod ") != std::string::npos ||
         low.find("rmmod ") != std::string::npos ||
         low.find("modprobe ") != std::string::npos ||
         (low.find("mount ") != std::string::npos &&
          (low.find("--bind") != std::string::npos || low.find("remount,rw") != std::string::npos) &&
          (low.find("/usr") != std::string::npos || low.find("/etc") != std::string::npos ||
           low.find("/oem") != std::string::npos || low.find("/lib") != std::string::npos ||
           low.find("/system") != std::string::npos || low.find("/boot") != std::string::npos)))) {
        out.blocked = true;
        out.category = "boot_or_sys_mutation";
        out.target = truncateStr(cmd, 120);
        out.reason = "Destructive block-device, kernel-module, or system mount mutation";
        return out;
    }

    // 5b. Boot script / system partition / OpenFalcon / package registry mutation
    const std::string lowRedir = stripBenignShellRedirections(low);
    const std::string lowRoot = toLowerAscii(resolveOpenFalconRootDir());
    if ((categoryFlags & kGuardProtectSystemFs) != 0 &&
        (low.find("/userdisk/skip_re") != std::string::npos ||
         low.find("/userdisk/openfalcon") != std::string::npos ||
         low.find("/userdata/openfalcon") != std::string::npos ||
         low.find("/data/openfalcon") != std::string::npos ||
         (!lowRoot.empty() && lowRoot != "/tmp/openfalcon" && low.find(lowRoot) != std::string::npos) ||
         low.find("/userdisk/.openpenos_root") != std::string::npos ||
         low.find("my_bluealsa") != std::string::npos ||
         low.find("/etc/hosts") != std::string::npos ||
         ((low.find("cp ") != std::string::npos || low.find("mv ") != std::string::npos ||
           low.find("rm ") != std::string::npos || low.find("chmod ") != std::string::npos ||
           low.find("tee ") != std::string::npos || low.find("ln ") != std::string::npos ||
           lowRedir.find(">") != std::string::npos) &&
          (low.find("/oem/") != std::string::npos || low.find("/etc/") != std::string::npos ||
           low.find("/usr/") != std::string::npos || low.find("/boot/") != std::string::npos ||
           low.find("packages.json") != std::string::npos)))) {
        out.blocked = true;
        out.category = "boot_or_sys_mutation";
        out.target = truncateStr(cmd, 120);
        out.reason = "Shell command mutates protected system directory, boot hook, or package registry";
        return out;
    }

    return out;
}

namespace {
std::mutex &protectedPkgMutex() {
    static std::mutex m;
    return m;
}
std::vector<std::string> &protectedPkgIdsStorage() {
    static std::vector<std::string> v = {
        "8080261207849201",
        "8080222437664451",
        "8080222501178405",
        "8080282888534774",
        "8001666679481944",
        "8080272540443923",
    };
    return v;
}
} // namespace

void setGuardrailProtectedPackageIds(const std::vector<std::string> &ids) {
    std::lock_guard<std::mutex> lk(protectedPkgMutex());
    auto &dst = protectedPkgIdsStorage();
    dst.clear();
    std::unordered_set<std::string> seen;
    auto pushUnique = [&](const std::string &s) {
        if (!s.empty() && seen.insert(s).second) dst.push_back(s);
    };
    pushUnique("8080261207849201");
    pushUnique("8080222437664451");
    pushUnique("8080222501178405");
    pushUnique("8080282888534774");
    pushUnique("8001666679481944");
    pushUnique("8080272540443923");
    for (const auto &id : ids) pushUnique(id);
}

bool isProtectedMiniAppPackagePath(const std::string &rawPath, std::string *reasonOut) {
    if (rawPath.empty()) return false;
    std::string p = rawPath;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    const char *const kRoots[] = {
        "/userdisk/miniapp/data/mini_app/pkg/",
        "/userdisk/secondary/miniapp/data/mini_app/pkg/",
        "/userdata/miniapp/data/mini_app/pkg/",
    };
    for (const char *root : kRoots) {
        const size_t rlen = strlen(root);
        if (p.compare(0, rlen, root) != 0) continue;
        std::string rest = p.substr(rlen);
        if (rest == "packages.json" || rest == "packages.json.tmp" || rest == "packages.json.bak") {
            if (reasonOut) *reasonOut = "protected stock package registry: " + rawPath;
            return true;
        }
        size_t sl = rest.find('/');
        std::string appId = (sl == std::string::npos) ? rest : rest.substr(0, sl);
        std::string sub = (sl == std::string::npos) ? std::string() : rest.substr(sl + 1);
        // Preserve mutable app data (<pkgRoot>/<id>/data/...).
        if (sub == "data" || sub.compare(0, 5, "data/") == 0) {
            return false;
        }
        std::lock_guard<std::mutex> lk(protectedPkgMutex());
        for (const auto &pid : protectedPkgIdsStorage()) {
            if (appId == pid) {
                if (reasonOut) *reasonOut = "protected system MiniApp package dir: " + rawPath;
                return true;
            }
        }
    }
    return false;
}

bool isProtectedSystemMutationPath(const std::string &rawPath, std::string *reasonOut) {
    if (isProtectedMiniAppPackagePath(rawPath, reasonOut)) {
        return true;
    }
    std::string canon = resolveRealOrNearestParent(rawPath);
    if (canon.empty() || canon[0] != '/') {
        canon = canonicalizeLexicalPath(rawPath);
    }

    static constexpr const char *kProtectedPrefixes[] = {
        "/oem", "/usr", "/etc", "/lib", "/lib64", "/bin", "/sbin", "/boot",
        "/system", "/dev", "/proc", "/sys", "/root",
        "/userdisk/openfalcon", "/userdata/openfalcon", "/data/openfalcon",
        "/userdisk/.openpenos_root",
        "/userdisk/.cache_sys", "/userdisk/skip_re",
    };

    for (const char *pref : kProtectedPrefixes) {
        if (hasPathPrefix(canon, pref)) {
            if (reasonOut) *reasonOut = std::string("Protected system/runtime path '") + canon + "'";
            return true;
        }
    }
    const std::string ofRoot = resolveOpenFalconRootDir();
    if (!ofRoot.empty() && ofRoot != "/tmp/openfalcon" && hasPathPrefix(canon, ofRoot.c_str())) {
        if (reasonOut) *reasonOut = std::string("Protected system/runtime path '") + canon + "'";
        return true;
    }

    std::string low = toLowerAscii(canon);
    if (low.rfind("/packages.json") != std::string::npos ||
        low.rfind("/local_packages.json") != std::string::npos ||
        low.rfind("/local_packages_thirdparty.json") != std::string::npos ||
        canon == "/tmp/openfalcon-dbg.socket" ||
        canon == "/var/run/miniapp-dbg.socket" ||
        canon == "/tmp/.adb_auth_verified" ||
        canon == "/data/shota_dualkey.sh" ||
        canon == "/data/my_bluealsa") {
        if (reasonOut) *reasonOut = "Protected runtime/package control file '" + canon + "'";
        return true;
    }
    return false;
}

bool checkFsMutationAllowed(const std::string &appId,
                            const std::string &dataDir,
                            const std::string &apiName,
                            const std::string &rawPath,
                            std::string &outReason,
                            bool recordIfBlocked) {
    if (rawPath.empty()) {
        outReason = "Empty filesystem mutation path";
        return false;
    }
    if (!isGuardrailEnabled() || (guardrailCategoryFlags() & kGuardProtectSystemFs) == 0) {
        return true;
    }

    std::string canon = resolveRealOrNearestParent(rawPath);
    if (canon.empty() || canon[0] != '/') {
        // Non-absolute unresolved relative path: evaluate safely if not escaping
        canon = canonicalizeLexicalPath(rawPath);
    }

    std::string deniedReason;
    (void)isProtectedSystemMutationPath(canon, &deniedReason);

    if (deniedReason.empty() && canon[0] == '/') {
        std::string canonDataDir = dataDir.empty() ? "" : resolveRealOrNearestParent(dataDir);
        const bool inAllowedRoot =
            (!canonDataDir.empty() && hasPathPrefix(canon, canonDataDir)) ||
            hasPathPrefix(canon, "/userdata/miniapp/data/mini_app/data") ||
            hasPathPrefix(canon, "/userdata/applog") ||
            hasPathPrefix(canon, "/userdisk") ||
            hasPathPrefix(canon, "/data") ||
            hasPathPrefix(canon, "/tmp") ||
            hasPathPrefix(canon, "/var/tmp");
        if (!inAllowedRoot) {
            deniedReason = "Path outside writable user/app storage roots: '" + canon + "'";
        }
    }

    if (deniedReason.empty()) return true;

    outReason = deniedReason;
    const bool enforcing = isGuardrailEnforcing();
    if (recordIfBlocked) {
        recordGuardrailEvent(appId, "fs_protected", apiName,
                             enforcing ? "blocked" : "warned", canon, deniedReason);
    }
    return !enforcing;
}

void recordGuardrailEvent(const std::string &appId,
                          const std::string &category,
                          const std::string &api,
                          const std::string &action,
                          const std::string &target,
                          const std::string &reason,
                          const std::string &engine) {
    std::string effAppId = appId;
    if (effAppId.empty()) {
        std::lock_guard<std::mutex> plk(g_policyMutex);
        effAppId = g_activeGuardAppId;
    }
    const std::string effEngine = engine.empty() ? std::string("openfalcon") : engine;
    GuardrailToastCallback toastCopy;
    bool shouldToast = false;
    {
        std::lock_guard<std::mutex> lk(g_guardMutex);
        GuardrailEventEntry ev;
        ev.seq = g_nextGuardSeq++;
        ev.timestampMs = guardrailWallNowMs();
        ev.appId = effAppId;
        ev.engine = effEngine;
        ev.category = category;
        ev.api = api;
        ev.action = action;
        ev.target = target;
        ev.reason = reason;
        if (g_guardEvents.size() >= 256) g_guardEvents.pop_front();
        g_guardEvents.push_back(std::move(ev));

        if (action == "blocked") ++g_totalBlockedCount;
        else if (action == "sanitized") ++g_totalSanitizedCount;
        else ++g_totalWarnedCount;

        if ((action == "blocked" || action == "sanitized") && category != "drm_virtualized" && g_toastCb) {
            auto key = std::make_pair(effAppId, category);
            if (g_toastedCategories.insert(key).second) {
                shouldToast = true;
                toastCopy = g_toastCb;
            }
        }
    }

    std::fprintf(stderr, "[OpenFalcon/Guardrail:%s] %s app=%s cat=%s api=%s target=%s reason=%s\n",
                 effEngine.c_str(), action.c_str(), effAppId.c_str(), category.c_str(), api.c_str(),
                 target.c_str(), reason.c_str());
    if (shouldToast && toastCopy) {
        std::string toastMsg = formatToastForCategory(category);
        if (effEngine == "stock") {
            toastMsg += " [Sidecar]";
        }
        toastCopy(toastMsg);
    }
}

int reapStrayInputGrabs(const std::string &callerReason) {
    DIR *dir = ::opendir("/proc");
    if (!dir) return 0;

    int killed = 0;
    const pid_t selfPid = ::getpid();
    struct dirent *de = nullptr;
    while ((de = ::readdir(dir)) != nullptr) {
        if (!std::isdigit(static_cast<unsigned char>(de->d_name[0]))) continue;
        char *endp = nullptr;
        long pidL = std::strtol(de->d_name, &endp, 10);
        if (!endp || *endp != '\0' || pidL <= 1) continue;
        pid_t pid = static_cast<pid_t>(pidL);
        if (pid == selfPid) continue;

        char cmdPath[64];
        std::snprintf(cmdPath, sizeof(cmdPath), "/proc/%ld/cmdline", pidL);
        std::ifstream ifs(cmdPath, std::ios::binary);
        if (!ifs.is_open()) continue;
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (raw.empty()) continue;
        for (char &ch : raw) {
            if (ch == '\0') ch = ' ';
        }
        std::string low = toLowerAscii(raw);
        const bool isHazardProc =
            (low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) ||
            low.find("shota_dualkey") != std::string::npos ||
            low.find("loli_dualkey") != std::string::npos ||
            low.find("dualkey_final.sh") != std::string::npos;
        if (isHazardProc) {
            if (::kill(pid, SIGKILL) == 0) {
                ++killed;
                {
                    std::lock_guard<std::mutex> lk(g_guardMutex);
                    ++g_totalReapedGrabCount;
                }
                recordGuardrailEvent("system", "input_grab", "reapStrayInputGrabs",
                                     "sanitized", truncateStr(raw, 120),
                                     "Killed stray evtest/dualkey process during " + callerReason);
            }
        }
    }
    ::closedir(dir);
    return killed;
}

int onCModuleInitialized(JSContext *ctx, JSModuleDef *m, void * /*opaque*/) {
    if (!ctx || !m) return 0;

    JSAtom modAtom = JS_GetModuleName(ctx, m);
    const char *mCStr = (modAtom != JS_ATOM_NULL) ? JS_AtomToCString(ctx, modAtom) : nullptr;
    std::string modName(mCStr ? mCStr : "");
    if (mCStr) JS_FreeCString(ctx, mCStr);
    if (modAtom != JS_ATOM_NULL) JS_FreeAtom(ctx, modAtom);
    if (modName.empty()) return 0;

    DomBridge *dom = DomBridge::fromContext(ctx);
    std::string appId = dom ? dom->appId() : "";
    bool isExternal = false;
    if (dom) {
        JQuickCModuleLoaderFn loader = dom->findCModuleLoader(modName);
        if (!loader) loader = JQuick::findCModuleLoader(modName.c_str());
        if (loader) {
            isExternal = dom->isExternalCModuleLoader(modName, loader);
        }
    }
    if (!isExternal && (modName == "bridge" || modName == "pstore_license")) {
        isExternal = true;
    }

    const int expCount = JS_GetModuleExportCount(m);
    CModuleSchemaInfo schema;
    schema.moduleName = modName;
    schema.external = isExternal;

    // Never alter behavior of pstore_license or stock Youdao hardware CModules; only inspect schema and passthrough-trace if tracing is on.
    const bool isLicenseMod = (modName == "pstore_license");
    const bool isStockHwMod = isKnownStockHardwareCModule(modName);
    const bool passthroughOnly = isLicenseMod || isStockHwMod;
    const bool shouldWrap = isExternal && (!passthroughOnly || isCModuleTraceEnabled());

    void *objProtoPtr = getBuiltinObjectProtoPtr(ctx);
    std::unordered_set<void *> visitedObjs;
    std::unordered_set<void *> vueProtectedObjs;
    for (int i = 0; i < expCount; ++i) {
        JSAtom expAtom = JS_ATOM_NULL;
        JSValue expVal = JS_GetModuleExportValueAt(ctx, m, i, &expAtom);
        const char *eCStr = (expAtom != JS_ATOM_NULL) ? JS_AtomToCString(ctx, expAtom) : nullptr;
        std::string expName(eCStr ? eCStr : "");
        if (eCStr) JS_FreeCString(ctx, eCStr);
        if (expAtom != JS_ATOM_NULL) JS_FreeAtom(ctx, expAtom);

        if (JS_IsObject(expVal)) {
            protectCModuleObjectFromVueReactivity(ctx, expVal, 0, vueProtectedObjs);
        }

        if (!expName.empty()) {
            schema.exports[expName] = summarizeJsObjectSchema(ctx, expVal, 0);
        }

        if (shouldWrap && !expName.empty()) {
            if (JS_IsFunction(ctx, expVal)) {
                if (JS_IsConstructor(ctx, expVal)) {
                    JSValue cproto = JS_GetPropertyStr(ctx, expVal, "prototype");
                    if (JS_IsObject(cproto) && JS_VALUE_GET_PTR(cproto) != objProtoPtr) {
                        wrapExternalModuleObject(ctx, cproto, modName, expName + ".prototype",
                                                 passthroughOnly, 1, visitedObjs);
                    }
                    JS_FreeValue(ctx, cproto);
                } else {
                    JSValue data[3] = {
                        JS_DupValue(ctx, expVal),
                        JS_NewString(ctx, modName.c_str()),
                        JS_NewString(ctx, expName.c_str())
                    };
                    JSValue wrapped = JS_NewCFunctionData(ctx, cmoduleProxyTrampoline, 0,
                                                          passthroughOnly ? 1 : 0, 3, data);
                    JS_FreeValue(ctx, data[0]);
                    JS_FreeValue(ctx, data[1]);
                    JS_FreeValue(ctx, data[2]);
                    if (!JS_IsException(wrapped)) {
                        JS_SetModuleExport(ctx, m, expName.c_str(), wrapped); // consumes wrapped
                    } else {
                        JS_FreeValue(ctx, JS_GetException(ctx));
                    }
                }
            } else if (JS_IsObject(expVal)) {
                const std::string subPrefix = (expName == "default") ? "" : expName;
                wrapExternalModuleObject(ctx, expVal, modName, subPrefix, passthroughOnly, 1, visitedObjs);
            }
        }

        JS_FreeValue(ctx, expVal);
    }

    {
        std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
        g_cmodSchemas[appId][modName] = std::move(schema);
    }
    return 0;
}

std::string exportGuardrailSummaryJson() {
    const ResolvedVideoBackend vb = resolveVideoBackend();
    const std::string vhalStats = exportVhalStatsJsonObject();
    std::lock_guard<std::mutex> lk(g_guardMutex);
    return std::string("{\"mode\":\"") + guardrailModeName(guardrailMode()) +
           "\",\"videoBackend\":\"" + jsonEscape(vb.summary) +
           "\",\"blockedCount\":" + std::to_string(g_totalBlockedCount) +
           ",\"sanitizedCount\":" + std::to_string(g_totalSanitizedCount) +
           ",\"warnedCount\":" + std::to_string(g_totalWarnedCount) +
           ",\"eventCount\":" + std::to_string(g_guardEvents.size()) +
           ",\"vhalStats\":" + vhalStats + "}";
}

std::string exportGuardrailDiagJson(size_t tail, bool clear) {
    const ResolvedVideoBackend vb = resolveVideoBackend();
    const std::string vhalStats = exportVhalStatsJsonObject();
    const std::string vhalAudit = exportVhalAuditJsonArray(tail, clear);
    std::lock_guard<std::mutex> lk(g_guardMutex);
    std::string out = "{\"ret\":0,\"code\":0";
    out += ",\"mode\":\"" + std::string(guardrailModeName(guardrailMode())) + "\"";
    out += ",\"videoBackend\":\"" + jsonEscape(vb.summary) + "\"";
    out += ",\"blockedCount\":" + std::to_string(g_totalBlockedCount);
    out += ",\"sanitizedCount\":" + std::to_string(g_totalSanitizedCount);
    out += ",\"warnedCount\":" + std::to_string(g_totalWarnedCount);
    out += ",\"reapedCount\":" + std::to_string(g_totalReapedGrabCount);
    out += ",\"vhalStats\":" + vhalStats;
    out += ",\"vhalAudit\":" + vhalAudit;
    out += ",\"events\":[";
    size_t start = (tail < g_guardEvents.size()) ? (g_guardEvents.size() - tail) : 0;
    for (size_t i = start; i < g_guardEvents.size(); ++i) {
        const auto &e = g_guardEvents[i];
        if (i > start) out += ",";
        out += "{\"seq\":" + std::to_string(e.seq) +
               ",\"tsMs\":" + std::to_string(e.timestampMs) +
               ",\"appId\":\"" + jsonEscape(e.appId) +
               "\",\"engine\":\"" + jsonEscape(e.engine) +
               "\",\"category\":\"" + jsonEscape(e.category) +
               "\",\"api\":\"" + jsonEscape(e.api) +
               "\",\"action\":\"" + jsonEscape(e.action) +
               "\",\"target\":\"" + jsonEscape(e.target) +
               "\",\"reason\":\"" + jsonEscape(e.reason) + "\"}";
    }
    out += "]}";
    if (clear) {
        g_guardEvents.clear();
        g_toastedCategories.clear();
    }
    return out;
}

std::string exportCModuleSchemasJson(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
    auto it = g_cmodSchemas.find(appId);
    if (it == g_cmodSchemas.end()) return "{}";
    std::string out = "{";
    bool firstMod = true;
    for (const auto &mkv : it->second) {
        if (!mkv.second.external) continue; // Keep /mod-diag concise: detail external CModules
        if (!firstMod) out += ",";
        firstMod = false;
        out += "\"" + jsonEscape(mkv.first) + "\":{";
        bool firstExp = true;
        for (const auto &ekv : mkv.second.exports) {
            if (!firstExp) out += ",";
            firstExp = false;
            out += "\"" + jsonEscape(ekv.first) + "\":\"" + jsonEscape(ekv.second) + "\"";
        }
        out += "}";
    }
    out += "}";
    return out;
}

std::string exportCModuleTraceJson(size_t tail, bool clear) {
    std::lock_guard<std::mutex> lk(g_cmodDiagMutex);
    std::string out = "{\"enabled\":" + std::string(isCModuleTraceEnabled() ? "true" : "false") +
                      ",\"count\":" + std::to_string(g_cmodTraceRing.size()) + ",\"calls\":[";
    size_t start = (tail < g_cmodTraceRing.size()) ? (g_cmodTraceRing.size() - tail) : 0;
    for (size_t i = start; i < g_cmodTraceRing.size(); ++i) {
        const auto &c = g_cmodTraceRing[i];
        if (i > start) out += ",";
        out += "{\"seq\":" + std::to_string(c.seq) +
               ",\"tsMs\":" + std::to_string(c.timestampMs) +
               ",\"appId\":\"" + jsonEscape(c.appId) +
               "\",\"member\":\"" + jsonEscape(c.memberPath) +
               "\",\"args\":" + (c.argsJson.empty() ? "[]" : c.argsJson) +
               ",\"result\":" + (c.resultJson.empty() ? "null" : c.resultJson) +
               ",\"durationUs\":" + std::to_string(c.durationUs) +
               ",\"blocked\":" + (c.blocked ? "true" : "false") +
               ",\"exception\":" + (c.isException ? "true" : "false") + "}";
    }
    out += "]}";
    if (clear) {
        g_cmodTraceRing.clear();
    }
    return out;
}

} // namespace openfalcon

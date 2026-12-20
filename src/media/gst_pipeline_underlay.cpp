// SPDX-License-Identifier: MIT
#include "openfalcon/gst_pipeline_underlay.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/guardrail_rules.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/vhal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <map>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace openfalcon {

namespace {

std::once_flag g_drmProbeOnce;
bool g_drmPlane75Valid = false;
std::string g_drmProbeDetail;
std::mutex g_drmDetailMutex;
std::atomic<bool> g_windowRotated180{false};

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

        // Prefer Rockchip Cluster/Esmart full-scaler overlay planes before Smart planes; use plane 75 only as same-tier tiebreaker.
        int bestTier = 99;
        int bestId = -1;
        for (const auto &kv : sFacts.planes) {
            if (kv.second.first) continue;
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
    policy = guardrailToLowerAscii(policy);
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

    if (hasActiveWaylandCompositorSocket()) {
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
        replaceAllInStr(out, "mppvideodec rotation=270", "mppvideodec");
        replaceAllInStr(out, "mppvideodec rotation=90", "mppvideodec");
        replaceAllInStr(out, "mppvideodec rotation=180", "mppvideodec");
        replaceAllInStr(out, "mppvideodec rotation=0", "mppvideodec");
        stripQuarterTurnVideoFlipElements(out);
        size_t kmsPos = out.find("kmssink");
        if (kmsPos != std::string::npos) {
            size_t endPos = kmsPos + 7;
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
                    break;
                }
                ++p;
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

void attachExternalAppsinkUnderlay(void *pipeline) {
    if (!pipeline) return;
    ExtGstApi &api = extGstApi();
    if (!api.loaded) return;
    void *sink = api.gst_bin_get_by_name(pipeline, "shota_vsink");
    if (!sink) return;

    auto *ctx = new ExtUnderlayCtx();
    ctx->api = &api;
    ctx->appsink = sink;
    ctx->token = g_nextExternalToken.fetch_add(1, std::memory_order_relaxed);
    {
        auto &u = externalUnderlay();
        std::lock_guard<std::mutex> lk(u.mu);
        u.ownerAppId = activeGuardrailAppId();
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
    return activeGuardrailAppId();
}

std::mutex g_pluginHookMutex;
std::unordered_set<std::string> g_hookedPluginPaths;
std::vector<PluginMediaCleanupEntry> g_mediaCleanupFns;

struct VideoBackendSummaryRegistrar {
    VideoBackendSummaryRegistrar() {
        setGuardrailVideoBackendSummaryProvider([]() -> std::string {
            return resolveVideoBackend().summary;
        });
        setGuardrailKmssinkPlaneValidator([](int planeId) -> bool {
            return isKmssinkOverlayPlaneSafe(planeId);
        });
    }
} g_videoBackendSummaryRegistrar;

} // namespace

void setActiveWindowRotated180(bool rotated180) {
    g_windowRotated180.store(rotated180, std::memory_order_relaxed);
}

bool isActiveWindowRotated180() {
    return g_windowRotated180.load(std::memory_order_relaxed);
}

bool isVideoBackendBlocked() {
    return resolveVideoBackend().kind == VideoSinkKind::Blocked;
}

std::string queryVideoBackendSummary() {
    return resolveVideoBackend().summary;
}

std::string queryDrmOverlayProbeDetail() {
    std::lock_guard<std::mutex> lk(g_drmDetailMutex);
    return g_drmProbeDetail;
}

bool computeVirtualizedScreenSizeForVideo(VideoVirtualizedScreenSize &out) {
    const ResolvedVideoBackend vb = resolveVideoBackend();
    if (vb.kind == VideoSinkKind::Blocked) return false;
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
    out.width = prof.screenWidth;
    out.height = prof.screenHeight;
    out.rotation = rot;
    out.xoffset = xoff;
    out.yoffset = yoff;
    return true;
}

bool isKmssinkOverlayPlaneSafe(int planeId) {
    const VideoProbeFacts &facts = probeVideoFacts();
    const bool busyPrimary = (planeId > 0 && facts.activePrimaryPlaneId == planeId);
    return (planeId > 0 && !busyPrimary && probeDrmOverlayPlane(planeId));
}

void installPluginMediaHooks(const std::string &pluginSoPath, const std::string &ownerAppIdArg) {
    if (pluginSoPath.empty()) return;
    std::string canon = guardrailResolveRealOrNearestParent(pluginSoPath);
    if (canon.empty()) canon = pluginSoPath;
    if (guardrailHasPathPrefix(canon, "/etc/miniapp") || guardrailHasPathPrefix(canon, "/oem") ||
        guardrailHasPathPrefix(canon, "/usr/lib")) {
        return;
    }

    {
        std::lock_guard<std::mutex> lk(g_pluginHookMutex);
        if (!g_hookedPluginPaths.insert(canon).second) return;
    }

    ::setenv("GST_VIDEO_FLIP_USE_RGA", "1", 0);

    const std::string ownerAppId = ownerAppIdArg.empty() ? inferAppIdForPluginPath(canon) : ownerAppIdArg;
    if (void *h = ::dlopen(canon.c_str(), RTLD_LAZY | RTLD_NOLOAD)) {
        using CleanupFn = void (*)();
        auto vidClean = reinterpret_cast<CleanupFn>(::dlsym(h, "_ZN11VideoBridge15ForceReleaseAllEv"));
        auto camClean = reinterpret_cast<CleanupFn>(::dlsym(h, "_ZN12CameraBridge15ForceReleaseAllEv"));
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

    openfalcon::installPluginVhalHooks(canon, ownerAppId);
    const ResolvedVideoBackend vb = resolveVideoBackend();
    std::fprintf(stderr,
                 "[OpenFalcon/Video] Hooked plugin %s (app=%s, backend=%s)\n",
                 canon.c_str(), ownerAppId.c_str(), vb.summary.c_str());
}

void *vhalLookupGstPluginDlsym(void *handle, const char *symbol) {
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
            std::lock_guard<std::mutex> lk(g_drmDetailMutex);
            g_drmProbeDetail = "Device lacks libgstkms.so";
            return false;
        }
        if (pid <= 0) {
            const bool ok = (facts.preferredFreePlaneId > 0);
            std::lock_guard<std::mutex> lk(g_drmDetailMutex);
            g_drmProbeDetail = ok
                ? ("libgstkms.so and free plane[" + std::to_string(facts.preferredFreePlaneId) + "] present")
                : (std::string("Device lacks free kmssink overlay plane (hasKmsSink=true") +
                   (facts.planesSeen.empty() ? "" : (", drmPlanes=[" + facts.planesSeen + "]")) + ")");
            return ok;
        }
        auto it = facts.planes.find(pid);
        const bool ok = (it != facts.planes.end()) && !it->second.first;
        std::lock_guard<std::mutex> lk(g_drmDetailMutex);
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

    std::call_once(g_drmProbeOnce, [&probeDynamic]() {
        g_drmPlane75Valid = probeDynamic(75);
    });
    return g_drmPlane75Valid;
}

} // namespace openfalcon

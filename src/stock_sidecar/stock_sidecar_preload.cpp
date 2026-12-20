// SPDX-License-Identifier: MIT
// LD_PRELOAD shim embedding Stock Youdao `/usr/bin/miniapp` + `/usr/lib/libfalcon.so`
// as a persistent headless Wayland / DRM / FBDEV + lifecycle sidecar inside OpenFalcon Host.

#include "sidecar_internal.h"

namespace openfalcon::sidecar_internal {

GuardHookScope::GuardHookScope() : prev(t_inGuardHook) { t_inGuardHook = true; }
GuardHookScope::~GuardHookScope() { t_inGuardHook = prev; }

SidecarGuardrailState &guardState() {
    static SidecarGuardrailState *s = new SidecarGuardrailState();
    return *s;
}


__thread bool t_inGuardHook = false;
std::string sidecarUrlEncodeComponent(const std::string &s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string sidecarUrlDecodeComponent(const std::string &s) {
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hexVal(s[i + 1]);
            int lo = hexVal(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

void splitStockPageAndParams(const std::string &rawPage,
                             std::string &outCleanPage,
                             std::map<std::string, std::string> &outParams,
                             bool &outExplicitMarker) {
    outParams.clear();
    outExplicitMarker = false;
    size_t qPos = rawPage.find('?');
    if (qPos == std::string::npos) {
        outCleanPage = rawPage.empty() ? std::string("index") : rawPage;
        return;
    }
    outCleanPage = rawPage.substr(0, qPos);
    if (outCleanPage.empty()) outCleanPage = "index";
    if (rawPage == "index?explicit=1") {
        outExplicitMarker = true;
        return;
    }
    std::string query = rawPage.substr(qPos + 1);
    size_t start = 0;
    while (start <= query.size()) {
        size_t amp = query.find('&', start);
        std::string part = (amp == std::string::npos) ? query.substr(start) : query.substr(start, amp - start);
        if (!part.empty()) {
            size_t eq = part.find('=');
            if (eq != std::string::npos) {
                std::string k = sidecarUrlDecodeComponent(part.substr(0, eq));
                std::string v = sidecarUrlDecodeComponent(part.substr(eq + 1));
                if (!k.empty()) outParams[k] = v;
            } else {
                std::string k = sidecarUrlDecodeComponent(part);
                if (!k.empty()) outParams[k] = "";
            }
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
}

SidecarRuntimeState &runtimeState() {
    static SidecarRuntimeState *s = new SidecarRuntimeState();
    return *s;
}

bool g_sidecarEnabled = false;
pid_t g_ownerPid = 0;
char g_stockDbgSockPath[108] = "/tmp/of-stock-miniapp-dbg.socket";
char g_stockWlSockName[64] = "";
char g_stockHomeId[64] = "8080222437664451";
char g_stockPanelId[64] = "8080222501178405";
char g_ofRootDir[128] = "";

int g_shmFd = -1;
int g_ipcFd = -1;
uint8_t *g_shmMap = nullptr;
size_t g_shmSize = 0;
openfalcon::OfSubEngineShmHeader *g_hdr = nullptr;
int g_curSlot = 0;

int g_xOffset = 0;
int g_yOffset = 107;
int g_surfaceW = 960;
int g_surfaceH = 480;



SidecarDisplayMode g_displayMode = SidecarDisplayMode::FbdevEvdev;

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
struct wl_display *g_wlDisplay = nullptr;
struct wl_event_loop *g_wlLoop = nullptr;
struct wl_event_source *g_ipcEvSrc = nullptr;
pthread_t g_wlThread{};
bool g_wlThreadStarted = false;

struct wl_resource *g_mainSurface = nullptr;
struct wl_resource *g_touchResources[kMaxTouchResources] = {};
size_t g_touchResourceCount = 0;
#endif

int g_fbRotation = 270;
int g_tpDirection = 270;
int g_tpXOffset = 113;
int g_tpYOffset = 0;
char g_touchDevPath[256] = "/dev/input/by-path/platform-4020000.i2c-event";
char g_touchRealPath[256] = "";

int g_vfbMemfd = -1;
uint8_t *g_vfbMap = nullptr;
size_t g_vfbSize = 0;
struct fb_fix_screeninfo g_vfbFix{};
struct fb_var_screeninfo g_vfbVar{};

int g_vdrmMemfd = -1;
char g_drmDevPath[256] = "/dev/dri/card0";
char g_drmRealPath[256] = "";
uint32_t g_vdrmPhysW = 280;
uint32_t g_vdrmPhysH = 936;

CachedTouchCaps g_cachedTouchCaps;
std::mutex g_fbEvdevMutex;
int g_primaryVfbFd = -1;
std::unordered_set<int> g_vfbFds;
std::unordered_set<int> g_secondaryVfbFds;
bool g_primaryTouchSeen = false;
std::unordered_map<int, VirtualInputFdInfo> g_virtualInputFds;
std::atomic<uint32_t> g_vfbPresentedSeq{0};
pthread_t g_fbThread{};
bool g_fbThreadStarted = false;
bool g_running = false;
bool g_touchActive = false;

bool g_visible = false;
bool g_allowStockHome = false;
bool g_bootCompleted = false;
bool g_bootHomeSeen = false;
std::atomic<bool> g_hostImeCaptureWanted{false};
std::atomic<uint32_t> g_vdrmLatestFbId{0};
std::atomic<bool> g_vdrmPendingWhileHidden{false};
std::atomic<bool> g_choreoBarrierActive{false};
std::atomic<int> g_inFlightCloseCount{0};
std::atomic<int64_t> g_suppressCloseResumeUntilMs{0};

uint32_t monotonicMs32() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint32_t>(
        static_cast<uint64_t>(ts.tv_sec) * 1000ULL + static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL);
}

int64_t monotonicMs64() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

int parseEnvInt(const char *name, int fallback) {
    const char *v = std::getenv(name);
    if (!v || !v[0]) return fallback;
    char *endp = nullptr;
    long val = std::strtol(v, &endp, 10);
    if (!endp || *endp != '\0') return fallback;
    return static_cast<int>(val);
}

bool dirOrFileExists(const std::string &p) {
    struct stat st{};
    return !p.empty() && ::lstat(p.c_str(), &st) == 0;
}

bool isHostImeOrOcrCapturing() {
    return g_hostImeCaptureWanted.load(std::memory_order_acquire) ||
           openfalcon::StockOcrVoiceBridge::instance().isOcrCaptureBusy();
}

bool isOpenFalconOwnedApp(const std::string &appId) {
    if (appId.empty()) return false;
    {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        if (gs.ofOwnedApps.count(appId) > 0) return true;
    }
    if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "8080261207849201") {
        return true;
    }
    if (appId.rfind("org.openpen.", 0) == 0) {
        return true;
    }
    const char *roots[] = {
        "/userdisk/miniapp/data/mini_app/pkg/",
        "/userdisk/secondary/miniapp/data/mini_app/pkg/",
        "/userdata/miniapp/data/mini_app/pkg/",
    };
    const char *markers[] = {
        "/of_flutter",
        "/b/of_flutter",
        "/a/of_flutter",
        "/of_game",
        "/b/of_game",
        "/a/of_game",
        "/of_app/app.js",
        "/b/of_app/app.js",
        "/a/of_app/app.js",
        "/of_app/app.js.bin",
        "/b/of_app/app.js.bin",
        "/a/of_app/app.js.bin",
    };
    for (const char *r : roots) {
        for (const char *m : markers) {
            if (dirOrFileExists(std::string(r) + appId + m)) {
                return true;
            }
        }
    }
    return false;
}

std::string sidecarToLower(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string sidecarTruncate(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...";
}

bool sidecarHasPathPrefix(const std::string &path, const std::string &prefix) {
    if (path == prefix) return true;
    if (prefix == "/") return !path.empty() && path[0] == '/';
    return path.size() > prefix.size() &&
           path.compare(0, prefix.size(), prefix) == 0 &&
           path[prefix.size()] == '/';
}

std::string sidecarCanonicalLexPath(const std::string &raw) {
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

std::string sidecarResolvePath(const char *rawPath, int dirfd) {
    if (!rawPath || !rawPath[0]) return {};
    std::string absPath;
    if (rawPath[0] == '/') {
        absPath = rawPath;
    } else {
        char baseBuf[PATH_MAX] = {};
        if (dirfd != AT_FDCWD && dirfd >= 0) {
            char fdLink[64];
            std::snprintf(fdLink, sizeof(fdLink), "/proc/self/fd/%d", dirfd);
            ssize_t rl = ::readlink(fdLink, baseBuf, sizeof(baseBuf) - 1);
            if (rl > 0) baseBuf[rl] = '\0';
        }
        if (!baseBuf[0]) {
            if (!::getcwd(baseBuf, sizeof(baseBuf))) {
                return sidecarCanonicalLexPath(rawPath);
            }
        }
        absPath = std::string(baseBuf) + "/" + rawPath;
    }
    std::string lex = sidecarCanonicalLexPath(absPath);
    char resolved[PATH_MAX];
    if (::realpath(lex.c_str(), resolved)) {
        return std::string(resolved);
    }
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
            return (rp == "/") ? tail : (rp + tail);
        }
        cur = parent;
    }
    return lex;
}

void sidecarParsePolicyJson(const std::string &json,
                            std::unordered_set<std::string> &outPresets,
                            std::unordered_map<std::string, int> &outOverrides,
                            std::unordered_set<std::string> *outOfApps = nullptr) {
    outPresets.clear();
    outOverrides.clear();
    if (outOfApps) outOfApps->clear();
    if (json.empty()) return;

    auto extractQuoted = [](const std::string &s, size_t pos, size_t &nextPos) -> std::string {
        if (pos >= s.size() || s[pos] != '"') return {};
        size_t p = pos + 1;
        std::string val;
        while (p < s.size() && s[p] != '"') {
            if (s[p] == '\\' && p + 1 < s.size()) {
                ++p;
            }
            val.push_back(s[p++]);
        }
        nextPos = (p < s.size()) ? (p + 1) : s.size();
        return val;
    };

    auto parseStrArray = [&](const char *key, std::unordered_set<std::string> &dst) {
        size_t kPos = json.find(std::string("\"") + key + "\"");
        if (kPos == std::string::npos) return;
        size_t lb = json.find('[', kPos);
        size_t rb = (lb != std::string::npos) ? json.find(']', lb) : std::string::npos;
        if (lb == std::string::npos || rb == std::string::npos) return;
        size_t i = lb + 1;
        while (i < rb) {
            if (json[i] == '"') {
                size_t np = i;
                std::string id = extractQuoted(json, i, np);
                if (!id.empty()) dst.insert(id);
                i = np;
            } else {
                ++i;
            }
        }
    };
    parseStrArray("presets", outPresets);
    if (outOfApps) parseStrArray("ofApps", *outOfApps);

    size_t oPos = json.find("\"overrides\"");
    if (oPos != std::string::npos) {
        size_t lc = json.find('{', oPos);
        size_t rc = (lc != std::string::npos) ? json.find('}', lc) : std::string::npos;
        if (lc != std::string::npos && rc != std::string::npos) {
            size_t i = lc + 1;
            while (i < rc) {
                if (json[i] == '"') {
                    size_t np = i;
                    std::string id = extractQuoted(json, i, np);
                    i = np;
                    while (i < rc && (json[i] == ' ' || json[i] == ':')) ++i;
                    if (i < rc && (json[i] >= '0' && json[i] <= '2')) {
                        int mv = json[i] - '0';
                        if (!id.empty()) outOverrides[id] = mv;
                    }
                } else {
                    ++i;
                }
            }
        }
    }
}



EffectiveSidecarPolicy querySidecarPolicy() {
    EffectiveSidecarPolicy eff;
    if (!g_sidecarEnabled) {
        eff.mode = 0;
        return eff;
    }
    auto &gs = guardState();
    std::lock_guard<std::mutex> lk(gs.mutex);
    eff.flags = gs.categoryFlags;
    eff.appId = gs.activeAppId;
    const bool booted = __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE);

    if ((!booted && gs.activeAppId.empty()) ||
        gs.activeAppId == g_stockHomeId ||
        gs.activeAppId == g_stockPanelId) {
        eff.presetOnlyOpenFalconGuard = true;
        eff.mode = 2;
        return eff;
    }
    auto ovIt = gs.appOverrides.find(gs.activeAppId);
    if (ovIt != gs.appOverrides.end()) {
        eff.presetOnlyOpenFalconGuard = false;
        eff.mode = ovIt->second;
        return eff;
    }
    if (gs.activeIsPreset || (!gs.activeAppId.empty() && gs.presetApps.count(gs.activeAppId) > 0)) {
        eff.presetOnlyOpenFalconGuard = true;
        eff.mode = 2;
        return eff;
    }
    eff.presetOnlyOpenFalconGuard = false;
    eff.mode = gs.hasExplicitActiveMode ? gs.explicitActiveMode : gs.globalMode;
    return eff;
}

void reportSidecarGuardrail(const std::string &appId,
                            int actionCode, // 0=blocked, 1=sanitized, 2=warned
                            const std::string &category,
                            const std::string &api,
                            const std::string &target,
                            const std::string &reason) {
    bool sendNow = true;
    {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        const int64_t nowMs = monotonicMs32();
        auto key = std::make_pair(appId, category);
        auto it = gs.lastEventSentMs.find(key);
        if (it != gs.lastEventSentMs.end() && nowMs >= it->second && (nowMs - it->second) < 1000) {
            sendNow = false;
        } else {
            gs.lastEventSentMs[key] = nowMs;
        }
    }
    std::fprintf(stderr, "[StockSidecar/Guardrail] act=%d app=%s cat=%s api=%s target=%s reason=%s\n",
                 actionCode, appId.c_str(), category.c_str(), api.c_str(), target.c_str(), reason.c_str());
    if (!sendNow || g_ipcFd < 0) return;

    auto cleanSeg = [](std::string s, size_t maxL) {
        for (char &c : s) {
            if (c == '|' || c == '\n' || c == '\r') c = ' ';
        }
        if (s.size() > maxL) s.resize(maxL);
        return s;
    };
    std::string payload = cleanSeg(category, 48) + "|" + cleanSeg(api, 48) + "|" +
                          cleanSeg(target, 160) + "|" + cleanSeg(reason, 256);
    openfalcon::OfSubEngineMsg msg{};
    msg.type = static_cast<uint32_t>(openfalcon::OfSubMsgType::GuardrailEvent);
    msg.param0 = static_cast<uint32_t>(actionCode);
    if (!appId.empty()) {
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
    }
    std::snprintf(msg.text, sizeof(msg.text), "%s", payload.c_str());
    (void)::send(g_ipcFd, &msg, sizeof(msg), MSG_DONTWAIT | MSG_NOSIGNAL);
}

bool checkSidecarProtectedPath(const std::string &canon,
                               const EffectiveSidecarPolicy &eff,
                               std::string &outReason) {
    if (canon.empty()) return false;
    if (openfalcon::isOpenFalconRuntimeProtectedPath(canon, g_ofRootDir, &outReason)) {
        return true;
    }
    if (eff.presetOnlyOpenFalconGuard || eff.mode == 0 ||
        (eff.flags & openfalcon::kGuardProtectSystemFs) == 0) {
        return false;
    }
    auto extraPresetPred = [](const std::string &appId) -> bool {
        if (appId.empty()) return false;
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        return gs.presetApps.count(appId) > 0;
    };
    return openfalcon::isProtectedSystemMutationPathRules(
        canon, openfalcon::FsGuardSurface::SidecarPreload, g_ofRootDir, extraPresetPred, &outReason);
}



SidecarCmdVerdict evaluateSidecarCommand(const std::string &rawCmd,
                                         const EffectiveSidecarPolicy &eff,
                                         std::string &outSanitized,
                                         std::string &outCategory,
                                         std::string &outReason) {
    if (rawCmd.empty()) return SidecarCmdVerdict::Allow;

    if (openfalcon::isOpenFalconRuntimeMutationCommand(rawCmd, g_ofRootDir, &outReason)) {
        outCategory = "boot_or_sys_mutation";
        return SidecarCmdVerdict::Block;
    }
    if (eff.presetOnlyOpenFalconGuard || eff.mode == 0) {
        return SidecarCmdVerdict::Allow;
    }

    const openfalcon::GuardrailVerdict v =
        openfalcon::classifyShellCommandRules(rawCmd, eff.flags, g_ofRootDir, nullptr);
    if (!v.blocked) {
        return SidecarCmdVerdict::Allow;
    }
    outCategory = v.category;
    outReason = v.reason;
    if (v.neutralizeSuccess) {
        // Unified: evtest --grab and dualkey daemons are neutralized to no-op instead of stripping --grab.
        outSanitized = ":";
        return SidecarCmdVerdict::Sanitize;
    }
    if (v.category == "drm_hijack" &&
        openfalcon::guardrailToLowerAscii(rawCmd).find("kmssink") != std::string::npos) {
        outSanitized = openfalcon::sanitizeKmssinkCommandToFakesink(rawCmd);
        outReason = "Replaced kmssink DRM hijack with fakesink inside Stock Sidecar";
        return SidecarCmdVerdict::Sanitize;
    }
    return SidecarCmdVerdict::Block;
}

bool checkSidecarPathMutationHook(const char *rawPath,
                                  int dirfd,
                                  const char *apiName,
                                  std::string *outResolved) {
    if (!g_sidecarEnabled || !rawPath || !rawPath[0]) return true;
    EffectiveSidecarPolicy eff = querySidecarPolicy();
    if (eff.mode == 0 && !eff.presetOnlyOpenFalconGuard) return true;

    std::string canon = sidecarResolvePath(rawPath, dirfd);
    if (outResolved) *outResolved = canon;
    std::string reason;
    if (!checkSidecarProtectedPath(canon, eff, reason)) {
        return true;
    }
    const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
    reportSidecarGuardrail(eff.appId, enforcing ? 0 : 2, "fs_protected", apiName, canon, reason);
    return !enforcing;
}

void sendHostMsg(openfalcon::OfSubMsgType type,
                 uint32_t p0,
                 uint32_t p1,
                 const std::string &appId,
                 const std::string &text) {
    if (g_ipcFd < 0) return;
    static std::mutex sHostSendMtx;
    std::lock_guard<std::mutex> lk(sHostSendMtx);
    (void)openfalcon::sendOfSubEngineTextMsg(
        g_ipcFd, type, p0, p1, appId, text, /*peerSupportsChunking=*/true);
}



void setSidecarChoreographerPaused(bool pause) {
    using ChoreoMainFn = void *(*)();
    using ChoreoBarrierFn = void (*)(void *);
    using MallocTrimFn = int (*)(size_t);
    static auto fnMain = reinterpret_cast<ChoreoMainFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui13Choreographer12mainInstanceEv"));
    static auto fnStartBarrier = reinterpret_cast<ChoreoBarrierFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui13Choreographer12startBarrierEv"));
    static auto fnStopBarrier = reinterpret_cast<ChoreoBarrierFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui13Choreographer11stopBarrierEv"));
    static auto fnMallocTrim = reinterpret_cast<MallocTrimFn>(::dlsym(RTLD_DEFAULT, "malloc_trim"));

    if (!fnMain) return;
    void *inst = fnMain();
    if (!inst) return;

    if (pause) {
        const bool booted = __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE);
        const bool bootFrameDone = (g_hdr && __atomic_load_n(&g_hdr->bootDone, __ATOMIC_ACQUIRE) != 0);
        if (!booted || !bootFrameDone) return;
        if (fnStartBarrier) {
            fnStartBarrier(inst);
        }
        if (!g_choreoBarrierActive.exchange(true, std::memory_order_acq_rel) && fnMallocTrim) {
            (void)fnMallocTrim(0);
        }
    } else {
        if (fnStopBarrier) {
            fnStopBarrier(inst);
        }
        g_choreoBarrierActive.store(false, std::memory_order_release);
    }
}

void onSidecarVisibilityChanged(bool vis) {
    __atomic_store_n(&g_visible, vis, __ATOMIC_RELEASE);
    if (vis) {
        setSidecarChoreographerPaused(false);
        if (g_vdrmPendingWhileHidden.exchange(false, std::memory_order_acq_rel)) {
            uint32_t fb = g_vdrmLatestFbId.load(std::memory_order_acquire);
            if (fb != 0) {
                presentVirtualDrmFbToHostShm(fb);
            }
        }
    } else {
        setSidecarChoreographerPaused(true);
    }
}



SidecarCompositorState &sidecarComp() {
    static SidecarCompositorState *s = new SidecarCompositorState();
    return *s;
}

void compositeAndPresentLocked(SidecarCompositorState &comp, bool notifyHost) {
    if (!g_shmMap || !g_hdr || comp.uiBuf.empty() || comp.uiW <= 0 || comp.uiH <= 0) return;

    const int lw = static_cast<int>(g_hdr->width);
    const int lh = static_cast<int>(g_hdr->height);
    const int dstStride32 = static_cast<int>(g_hdr->stride / 4);
    if (lw <= 0 || lh <= 0 || dstStride32 < lw || lw != comp.uiW || lh != comp.uiH) return;

    const int nextSlot = g_curSlot ^ 1;
    auto *dst32 = reinterpret_cast<uint32_t *>(g_shmMap + g_hdr->uiOffset[nextSlot]);

    const bool hasVid = comp.videoActive && !comp.videoBuf.empty() && comp.videoW > 0 && comp.videoH > 0;
    if (!hasVid) {
        for (int y = 0; y < lh; ++y) {
            const uint32_t *uRow = comp.uiBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(lw);
            uint32_t *dRow = dst32 + static_cast<size_t>(y) * static_cast<size_t>(dstStride32);
            for (int x = 0; x < lw; ++x) {
                dRow[x] = uRow[x] | 0xFF000000u;
            }
        }
    } else {
        int vx0 = 0, vy0 = 0, vwDst = lw, vhDst = lh;
        if (comp.videoExplicitRect && comp.videoDstW > 0 && comp.videoDstH > 0) {
            vx0 = comp.videoDstX;
            vy0 = comp.videoDstY;
            vwDst = comp.videoDstW;
            vhDst = comp.videoDstH;
        } else {
            double sxScale = static_cast<double>(lw) / static_cast<double>(comp.videoW);
            double syScale = static_cast<double>(lh) / static_cast<double>(comp.videoH);
            double sc = std::min(sxScale, syScale);
            vwDst = std::max(1, std::min(lw, static_cast<int>(comp.videoW * sc)));
            vhDst = std::max(1, std::min(lh, static_cast<int>(comp.videoH * sc)));
            vx0 = (lw - vwDst) / 2;
            vy0 = (lh - vhDst) / 2;
        }

        const int vwSrc = comp.videoW;
        const int vhSrc = comp.videoH;
        const uint32_t *vid = comp.videoBuf.data();
        const bool alphaCutout = comp.uiHasAlphaCutout;

        for (int y = 0; y < lh; ++y) {
            const uint32_t *uRow = comp.uiBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(lw);
            uint32_t *dRow = dst32 + static_cast<size_t>(y) * static_cast<size_t>(dstStride32);
            const bool yInVid = (y >= vy0 && y < vy0 + vhDst);
            const uint32_t *vRow = nullptr;
            if (yInVid) {
                int sy = static_cast<int>((static_cast<int64_t>(y - vy0) * vhSrc) / vhDst);
                if (sy < 0) sy = 0;
                if (sy >= vhSrc) sy = vhSrc - 1;
                vRow = vid + static_cast<size_t>(sy) * static_cast<size_t>(vwSrc);
            }
            for (int x = 0; x < lw; ++x) {
                uint32_t bg = 0xFF000000u;
                if (vRow && x >= vx0 && x < vx0 + vwDst) {
                    int sx = static_cast<int>((static_cast<int64_t>(x - vx0) * vwSrc) / vwDst);
                    if (sx < 0) sx = 0;
                    if (sx >= vwSrc) sx = vwSrc - 1;
                    bg = vRow[sx] | 0xFF000000u;
                }
                const uint32_t fg = uRow[x];
                if (alphaCutout) {
                    const uint32_t a = (fg >> 24) & 0xFFu;
                    if (a >= 250u) {
                        dRow[x] = fg | 0xFF000000u;
                    } else if (a <= 5u) {
                        dRow[x] = bg;
                    } else {
                        const uint32_t inv = 255u - a;
                        const uint32_t r = ((((fg >> 16) & 0xFFu) * a) + (((bg >> 16) & 0xFFu) * inv)) / 255u;
                        const uint32_t g = ((((fg >> 8) & 0xFFu) * a) + (((bg >> 8) & 0xFFu) * inv)) / 255u;
                        const uint32_t b = (((fg & 0xFFu) * a) + ((bg & 0xFFu) * inv)) / 255u;
                        dRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
                    }
                } else {
                    if ((fg & 0x00FFFFFFu) != 0u) {
                        dRow[x] = fg | 0xFF000000u;
                    } else {
                        dRow[x] = bg;
                    }
                }
            }
        }
    }

    g_curSlot = nextSlot;
    __atomic_store_n(&g_hdr->uiReadySlot, static_cast<uint32_t>(nextSlot), __ATOMIC_RELEASE);
    const uint32_t seq = __atomic_add_fetch(&g_hdr->uiFrameSeq, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_hdr->bootDone, 1u | openfalcon::kOfSubBootCapChunkedIpc, __ATOMIC_RELEASE);
    if (notifyHost) {
        sendHostMsg(openfalcon::OfSubMsgType::FramePresented, seq, static_cast<uint32_t>(nextSlot));
    }
}

void updateSidecarVideoFrame(uint64_t token,
                             const uint32_t *argbPixels,
                             int vw,
                             int vh,
                             int srcStridePixels,
                             bool explicitRect,
                             int dstX,
                             int dstY,
                             int dstW,
                             int dstH) {
    if (!argbPixels || vw <= 0 || vh <= 0 || srcStridePixels < vw) return;
    if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE)) return;

    auto &comp = sidecarComp();
    std::lock_guard<std::mutex> lk(comp.mu);
    comp.videoActive = true;
    comp.videoToken = token;
    comp.videoW = vw;
    comp.videoH = vh;
    comp.videoExplicitRect = explicitRect;
    comp.videoDstX = dstX;
    comp.videoDstY = dstY;
    comp.videoDstW = dstW;
    comp.videoDstH = dstH;
    comp.videoBuf.resize(static_cast<size_t>(vw) * static_cast<size_t>(vh));
    for (int y = 0; y < vh; ++y) {
        const uint32_t *src = argbPixels + static_cast<size_t>(y) * static_cast<size_t>(srcStridePixels);
        uint32_t *dst = comp.videoBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(vw);
        for (int x = 0; x < vw; ++x) {
            dst[x] = src[x] | 0xFF000000u;
        }
    }
    compositeAndPresentLocked(comp, true);
}

void clearSidecarVideoFrameIfToken(uint64_t token) {
    auto &comp = sidecarComp();
    std::lock_guard<std::mutex> lk(comp.mu);
    if (!comp.videoActive) return;
    if (token != 0 && comp.videoToken != token) return;
    comp.videoActive = false;
    comp.videoToken = 0;
    comp.videoBuf.clear();
    comp.videoW = 0;
    comp.videoH = 0;
    if (__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE)) {
        compositeAndPresentLocked(comp, true);
    }
}

std::atomic<uint64_t> g_nextVideoToken{1};

void callStockStartApp(const std::string &appId,
                       const std::string &page,
                       const std::map<std::string, std::string> &params) {
    if (appId.empty()) return;
    setSidecarChoreographerPaused(false);
    static auto fn = reinterpret_cast<StartFalconAppFn>(::dlsym(
        RTLD_DEFAULT,
        "_ZN6falcon14startFalconAppERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_RKSt3mapIS5_S5_St4lessIS5_ESaISt4pairIS6_S5_EEE"));
    if (!fn) {
        std::fprintf(stderr, "[StockSidecar] Missing falcon::startFalconApp symbol\n");
        return;
    }
    std::string effectivePage = page.empty() ? std::string("index") : page;
    std::map<std::string, std::string> effectiveParams = params;
    if (effectiveParams.empty() && effectivePage.find('?') != std::string::npos) {
        bool explicitMarker = false;
        std::string splitPage;
        splitStockPageAndParams(effectivePage, splitPage, effectiveParams, explicitMarker);
        effectivePage = splitPage;
    }
    std::fprintf(stderr, "[StockSidecar] startFalconApp('%s', page='%s', params=%zu)\n",
                 appId.c_str(), effectivePage.c_str(), effectiveParams.size());
    fn(appId, effectivePage, effectiveParams);
}

void callStockCloseApp(const std::string &appId, bool force) {
    if (appId.empty() || appId == g_stockHomeId) return;
    setSidecarChoreographerPaused(false);
    static auto fn = reinterpret_cast<CloseFalconAppFn>(::dlsym(
        RTLD_DEFAULT,
        "_ZN6falcon14closeFalconAppERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEb"));
    if (!fn) {
        std::fprintf(stderr, "[StockSidecar] Missing falcon::closeFalconApp symbol\n");
        return;
    }
    fn(appId, force);
}

bool onStockStartAppIntercept(const std::string &appId,
                              const std::string &page,
                              const std::map<std::string, std::string> &params) {
    if (!g_sidecarEnabled) return false;
    if (isHostImeOrOcrCapturing() && !isOpenFalconOwnedApp(appId)) {
        std::fprintf(stderr, "[StockSidecar] Suppressed stock startApp('%s') while Host IME/OCR capture is active\n",
                     appId.c_str());
        return true;
    }
    if (appId == g_stockPanelId) {
        std::fprintf(stderr, "[StockSidecar] Intercepted stock SettingPanel '%s'; opening OpenFalcon Control Shade\n",
                     appId.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, "SYSTEM_UI", "index");
        return true;
    }
    if (appId == g_stockHomeId &&
        __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
        std::fprintf(stderr, "[StockSidecar] Intercepted return to stock home '%s'; bouncing to openpen-home\n",
                     appId.c_str());
        onSidecarVisibilityChanged(false);
        {
            auto &rs = runtimeState();
            std::lock_guard<std::mutex> lk(rs.mutex);
            rs.hostTrackedApp.clear();
            rs.currentStockPage = "index";
        }
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, "", "index");
        return true;
    }
    if (!isOpenFalconOwnedApp(appId)) {
        return false;
    }
    std::string forwardedPage = page.empty() ? std::string("index") : page;
    if (!params.empty()) {
        std::string qs;
        for (const auto &kv : params) {
            if (!qs.empty()) qs.push_back('&');
            qs += sidecarUrlEncodeComponent(kv.first) + "=" + sidecarUrlEncodeComponent(kv.second);
        }
        if (!qs.empty()) {
            forwardedPage += (forwardedPage.find('?') == std::string::npos ? "?" : "&") + qs;
        }
    }
    std::fprintf(stderr, "[StockSidecar] Intercepted OpenFalcon-owned app '%s' (page='%s'); bouncing to Host\n",
                 appId.c_str(), forwardedPage.c_str());
    onSidecarVisibilityChanged(false);
    sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, appId, forwardedPage);
    return true;
}

void emitTouchEventToSidecar(uint32_t phase, float lx, float ly, int64_t tsMs) {
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
    if (g_displayMode == SidecarDisplayMode::Wayland) {
        emitTouchEventToWayland(phase, lx, ly, tsMs);
        return;
    }
#endif
    using MotionCtor64Fn = void (*)(void *, const int *, float, float, long, int);
    using MotionCtor32Fn = void (*)(void *, const int *, float, float, int64_t, int);
    using InputTouchFn = int (*)(void *, const void *);

    static auto pWin = reinterpret_cast<void **>(::dlsym(RTLD_DEFAULT, "_ZN7greenui7_windowE"));
    static auto fnCtor64 = reinterpret_cast<MotionCtor64Fn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui11MotionEventC1ERK6Actionffli"));
    static auto fnCtor32 = reinterpret_cast<MotionCtor32Fn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui11MotionEventC1ERK6Actionffxi"));
    static auto fnInputFb = reinterpret_cast<InputTouchFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui14FBNativeWindow15inputTouchEventERKNS_11MotionEventE"));
    static auto fnInputDrm = reinterpret_cast<InputTouchFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN7greenui15DRMNativeWindow15inputTouchEventERKNS_11MotionEventE"));

    InputTouchFn fnInput = (g_displayMode == SidecarDisplayMode::DrmEvdev)
                               ? (fnInputDrm ? fnInputDrm : fnInputFb)
                               : (fnInputFb ? fnInputFb : fnInputDrm);

    if (pWin && *pWin && (fnCtor64 || fnCtor32) && fnInput) {
        const int action = (phase == 0) ? 1 : (phase == 1) ? 3 : (phase == 2) ? 2 : 4;
        const int64_t effTs = (tsMs > 0) ? tsMs : monotonicMs64();
        alignas(8) uint8_t evBuf[96] = {};
        if (fnCtor64) {
            fnCtor64(evBuf, &action, lx, ly, static_cast<long>(effTs), 0);
        } else {
            fnCtor32(evBuf, &action, lx, ly, effTs, 0);
        }
        fnInput(*pWin, evBuf);
        void *vecBegin = *reinterpret_cast<void **>(evBuf + sizeof(void *));
        if (vecBegin) {
            ::operator delete(vecBegin);
        }
        g_touchActive = (phase == 0 || phase == 1);
    }

    writeSecondaryEvdevTouch(phase, lx, ly, tsMs);
}

void emitSyntheticBackSwipe() {
    setSidecarChoreographerPaused(false);
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
    if (g_displayMode == SidecarDisplayMode::Wayland) {
        emitSyntheticBackSwipeToWayland();
        return;
    }
#endif
    const float midY = (g_hdr && g_hdr->height > 0) ? (static_cast<float>(g_hdr->height) * 0.5f) : 127.0f;
    const int64_t t0 = monotonicMs64();
    emitTouchEventToSidecar(0, 6.0f, midY, t0);
    emitTouchEventToSidecar(1, 30.0f, midY, t0 + 12);
    emitTouchEventToSidecar(1, 72.0f, midY, t0 + 24);
    emitTouchEventToSidecar(2, 72.0f, midY, t0 + 36);
}

int onHostIpcReadable(int fd, uint32_t mask, void * /*data*/) {
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
    if (g_displayMode == SidecarDisplayMode::Wayland) {
        if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
            __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
            return 0;
        }
    } else
#endif
    {
        if (mask & (POLLHUP | POLLERR)) {
            __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
            return 0;
        }
    }
    static openfalcon::OfSubIpcChunkAssembler sAssembler;
    for (;;) {
        openfalcon::OfSubEngineMsg msg{};
        ssize_t n = ::recv(fd, &msg, sizeof(msg), MSG_DONTWAIT);
        if (n <= 0) {
            if (n == 0) {
                __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
            }
            break;
        }
        if (static_cast<size_t>(n) < sizeof(msg)) continue;
        std::string fullText;
        if (!sAssembler.consume(msg, fullText)) {
            continue;
        }

        const auto mtype = static_cast<openfalcon::OfSubMsgType>(msg.type);
        switch (mtype) {
            case openfalcon::OfSubMsgType::TouchEvent:
                emitTouchEventToSidecar(msg.param0, msg.x, msg.y, msg.timestampMs);
                break;

            case openfalcon::OfSubMsgType::LaunchStockApp: {
                std::string targetApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                std::string targetPage = fullText;
                if (targetPage.empty()) targetPage = "index";
                {
                    auto &gs = guardState();
                    std::lock_guard<std::mutex> lk(gs.mutex);
                    gs.activeAppId = targetApp;
                    gs.activeIsPreset = ((msg.param1 & 0x10000u) != 0) || (gs.presetApps.count(targetApp) > 0);
                    gs.hasExplicitActiveMode = ((msg.param1 & 0x20000u) != 0);
                    if (msg.param1 != 0) {
                        gs.explicitActiveMode = static_cast<int>(msg.param1 & 0xFFu);
                        if (((msg.param1 >> 8) & 0xFFu) != 0) {
                            gs.categoryFlags = (msg.param1 >> 8) & 0xFFu;
                        }
                    } else {
                        gs.explicitActiveMode = gs.globalMode;
                    }
                }
                if (targetApp == g_stockHomeId && msg.param0 == 0 &&
                    !__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
                    break;
                }
                onSidecarVisibilityChanged(true);

                std::string cleanPage;
                std::map<std::string, std::string> launchParams;
                bool explicitMarker = false;
                splitStockPageAndParams(targetPage, cleanPage, launchParams, explicitMarker);
                const bool explicitPageNav =
                    explicitMarker || !launchParams.empty() ||
                    (!cleanPage.empty() && cleanPage != "index" && cleanPage != "__stock_resumed__");
                bool needLaunchNow = false;
                {
                    auto &rs = runtimeState();
                    std::lock_guard<std::mutex> lk(rs.mutex);
                    rs.hostTrackedApp = targetApp;
                    if (!__atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                        rs.hasPendingLaunch = true;
                        rs.pendingApp = targetApp;
                        rs.pendingPage = cleanPage;
                        rs.pendingParams = launchParams;
                    } else if (rs.currentStockApp != targetApp ||
                               (targetApp != g_stockHomeId && explicitPageNav)) {
                        needLaunchNow = true;
                        rs.currentStockPage = cleanPage;
                    }
                }
                if (needLaunchNow) {
                    callStockStartApp(targetApp, cleanPage, launchParams);
                }
                break;
            }

            case openfalcon::OfSubMsgType::SetGuardrailPolicy: {
                std::string jsonTxt = std::move(fullText);
                std::unordered_set<std::string> presets;
                std::unordered_set<std::string> ofApps;
                std::unordered_map<std::string, int> overrides;
                sidecarParsePolicyJson(jsonTxt, presets, overrides, &ofApps);
                auto &gs = guardState();
                std::lock_guard<std::mutex> lk(gs.mutex);
                gs.globalMode = static_cast<int>(std::min<uint32_t>(msg.param0, 2u));
                gs.categoryFlags = msg.param1 & kGuardProtectAllDefault;
                gs.presetApps.swap(presets);
                gs.ofOwnedApps.swap(ofApps);
                gs.appOverrides.swap(overrides);
                gs.activeIsPreset = (!gs.activeAppId.empty() && gs.presetApps.count(gs.activeAppId) > 0);
                auto it = gs.appOverrides.find(gs.activeAppId);
                gs.hasExplicitActiveMode = (it != gs.appOverrides.end());
                gs.explicitActiveMode = gs.hasExplicitActiveMode ? it->second : gs.globalMode;
                break;
            }

            case openfalcon::OfSubMsgType::SetShellMode:
                __atomic_store_n(&g_allowStockHome, msg.param0 != 0, __ATOMIC_RELEASE);
                if (msg.param0 != 0) {
                    setSidecarChoreographerPaused(false);
                }
                break;

            case openfalcon::OfSubMsgType::SetImeCapture: {
                const bool want = (msg.param0 != 0);
                g_hostImeCaptureWanted.store(want, std::memory_order_release);
                if (!want) {
                    openfalcon::StockOcrVoiceBridge::instance().onImeClosed();
                }
                break;
            }

            case openfalcon::OfSubMsgType::VoiceControl:
                openfalcon::StockOcrVoiceBridge::instance().controlVoice(
                    static_cast<openfalcon::StockVoiceAction>(msg.param0));
                break;

            case openfalcon::OfSubMsgType::InjectTestOcr:
                openfalcon::StockOcrVoiceBridge::instance().injectSyntheticOcrForTest(fullText);
                break;

            case openfalcon::OfSubMsgType::SyncStockToggle:
                (void)openfalcon::stockDalNotifyConnectivityToggle(msg.param0 != 0u, msg.param1 != 0u);
                break;

            case openfalcon::OfSubMsgType::SetAudioRoute: {
                std::string btMac(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                std::string devName = std::move(fullText);
                (void)openfalcon::StockOcrVoiceBridge::instance().selectStockAudioOutput(
                    static_cast<int>(msg.param0), btMac, devName);
                break;
            }

            case openfalcon::OfSubMsgType::CloseStockApp: {
                std::string targetApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                g_inFlightCloseCount.fetch_add(1, std::memory_order_acq_rel);
                g_suppressCloseResumeUntilMs.store(monotonicMs64() + 1500, std::memory_order_release);
                callStockCloseApp(targetApp, msg.param0 != 0);
                g_suppressCloseResumeUntilMs.store(monotonicMs64() + 1500, std::memory_order_release);
                g_inFlightCloseCount.fetch_sub(1, std::memory_order_acq_rel);
                break;
            }

            case openfalcon::OfSubMsgType::NavigateBack:
                emitSyntheticBackSwipe();
                break;

            case openfalcon::OfSubMsgType::LifecycleShow: {
                const bool vis = (msg.param0 != 0);
                onSidecarVisibilityChanged(vis);
                if (!vis && g_touchActive) {
                    emitTouchEventToSidecar(3, 0.0f, 0.0f, monotonicMs32());
                }
                break;
            }

            case openfalcon::OfSubMsgType::Shutdown:
                ::_exit(0);
                break;

            default:
                break;
        }
    }
    return 0;
}

bool isSidecarEnabled() { return g_sidecarEnabled; }

bool isSidecarOwner() {
    return g_sidecarEnabled && g_ownerPid > 0 && ::getpid() == g_ownerPid;
}

const char *maybeRedirectDbgPath(const char *path) {
    if (isSidecarOwner() && path && std::strcmp(path, kDefaultRealDbgSocket) == 0) {
        return g_stockDbgSockPath;
    }
    return path;
}

struct sockaddr_un makeRedirectedUnixAddr(const struct sockaddr *addr,
                                        socklen_t addrlen,
                                        bool &outRedirected,
                                        socklen_t &outLen) {
    struct sockaddr_un un{};
    outRedirected = false;
    outLen = addrlen;
    if (!isSidecarOwner() || !addr || addr->sa_family != AF_UNIX ||
        addrlen < sizeof(sa_family_t) + 2) {
        return un;
    }
    const auto *origUn = reinterpret_cast<const struct sockaddr_un *>(addr);
    size_t maxPath = std::min<size_t>(sizeof(origUn->sun_path) - 1,
                                      static_cast<size_t>(addrlen) - offsetof(struct sockaddr_un, sun_path));
    size_t dbgLen = std::strlen(g_stockDbgSockPath);
    if (origUn->sun_path[0] != '\0' &&
        std::strncmp(origUn->sun_path, kDefaultRealDbgSocket, maxPath) == 0 &&
        dbgLen > 0 && dbgLen < sizeof(un.sun_path)) {
        un.sun_family = AF_UNIX;
        std::snprintf(un.sun_path, sizeof(un.sun_path), "%s", g_stockDbgSockPath);
        outRedirected = true;
        outLen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + dbgLen + 1);
    }
    return un;
}

void stripSelfFromLdPreload() {
    const char *cur = std::getenv("LD_PRELOAD");
    if (!cur || !cur[0]) return;
    std::string kept;
    const char *p = cur;
    while (*p) {
        while (*p == ':' || *p == ' ') ++p;
        if (!*p) break;
        const char *q = p;
        while (*q && *q != ':' && *q != ' ') ++q;
        std::string tok(p, static_cast<size_t>(q - p));
        if (tok.find("libof_stock_sidecar.so") == std::string::npos) {
            if (!kept.empty()) kept.push_back(':');
            kept += tok;
        }
        p = q;
    }
    if (kept.empty()) {
        ::unsetenv("LD_PRELOAD");
    } else {
        ::setenv("LD_PRELOAD", kept.c_str(), 1);
    }
}

bool containsAsciiBytes(const uint8_t *hay, size_t hayLen, const char *needle) {
    if (!hay || !needle) return false;
    const size_t nlen = std::strlen(needle);
    if (nlen == 0 || hayLen < nlen) return false;
    const uint8_t first = static_cast<uint8_t>(needle[0]);
    for (size_t i = 0; i + nlen <= hayLen; ++i) {
        if (hay[i] == first && std::memcmp(hay + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

SidecarDisplayMode detectStockDisplayMode() {
    if (const char *m = std::getenv("OPENFALCON_STOCK_SIDECAR_MODE"); m && m[0]) {
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
        if (std::strcmp(m, "wayland") == 0) return SidecarDisplayMode::Wayland;
#endif
        if (std::strcmp(m, "drm") == 0) return SidecarDisplayMode::DrmEvdev;
        if (std::strcmp(m, "fbdev") == 0) return SidecarDisplayMode::FbdevEvdev;
    }

    const int fd = static_cast<int>(::syscall(SYS_openat, AT_FDCWD, "/usr/lib/libfalcon.so", O_RDONLY | O_CLOEXEC, 0));
    if (fd >= 0) {
        struct stat st{};
        if (::fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= (64LL * 1024LL * 1024LL)) {
            const size_t sz = static_cast<size_t>(st.st_size);
            void *map = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
            if (map != MAP_FAILED) {
                const uint8_t *bytes = static_cast<const uint8_t *>(map);
                const bool hasWl = containsAsciiBytes(bytes, sz, "_ZN7greenui14WLNativeWindow");
                const bool hasDrm = containsAsciiBytes(bytes, sz, "_ZN7greenui15DRMNativeWindow");
                const bool hasFb = containsAsciiBytes(bytes, sz, "_ZN7greenui14FBNativeWindow");
                ::munmap(map, sz);
                ::close(fd);
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
                if (hasWl) return SidecarDisplayMode::Wayland;
#else
                (void)hasWl;
#endif
                if (hasDrm) return SidecarDisplayMode::DrmEvdev;
                if (hasFb) return SidecarDisplayMode::FbdevEvdev;
            } else {
                ::close(fd);
            }
        } else {
            ::close(fd);
        }
    }

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
    if (::access("/var/run/wayland-0", F_OK) == 0 || ::access("/usr/bin/weston", X_OK) == 0) {
        return SidecarDisplayMode::Wayland;
    }
    if (::access("/dev/dri/card0", F_OK) == 0 && ::access("/dev/fb0", F_OK) != 0) {
        return SidecarDisplayMode::DrmEvdev;
    }
    return SidecarDisplayMode::Wayland;
#else
    if (::access("/dev/dri/card0", F_OK) == 0 && ::access("/dev/fb0", F_OK) != 0) {
        return SidecarDisplayMode::DrmEvdev;
    }
    return SidecarDisplayMode::FbdevEvdev;
#endif
}

__attribute__((constructor)) void initStockSidecar() {
    const char *en = std::getenv("OPENFALCON_STOCK_SIDECAR");
    if (!en || std::strcmp(en, "1") != 0) {
        return;
    }

    char exeBuf[256] = {};
    ssize_t exeLen = ::readlink("/proc/self/exe", exeBuf, sizeof(exeBuf) - 1);
    if (exeLen <= 0) {
        return;
    }
    exeBuf[exeLen] = '\0';
    const char *slash = std::strrchr(exeBuf, '/');
    const char *base = slash ? (slash + 1) : exeBuf;
    if (std::strcmp(base, "miniapp") != 0) {
        return;
    }

    g_ownerPid = ::getpid();
    ::unsetenv("OPENFALCON_STOCK_SIDECAR");
    stripSelfFromLdPreload();

    std::snprintf(g_stockDbgSockPath, sizeof(g_stockDbgSockPath), "%s", kDefaultStockDbgSocket);
    if (const char *dbgEnv = std::getenv("OPENFALCON_STOCK_DBG_SOCKET"); dbgEnv && dbgEnv[0]) {
        std::snprintf(g_stockDbgSockPath, sizeof(g_stockDbgSockPath), "%s", dbgEnv);
    }
    if (const char *homeEnv = std::getenv("OPENFALCON_STOCK_HOME_ID"); homeEnv && homeEnv[0]) {
        std::snprintf(g_stockHomeId, sizeof(g_stockHomeId), "%s", homeEnv);
    }
    if (const char *panelEnv = std::getenv("OPENFALCON_STOCK_PANEL_ID"); panelEnv && panelEnv[0]) {
        std::snprintf(g_stockPanelId, sizeof(g_stockPanelId), "%s", panelEnv);
    }
    if (const char *rootEnv = std::getenv("OPENFALCON_ROOT"); rootEnv && rootEnv[0]) {
        std::snprintf(g_ofRootDir, sizeof(g_ofRootDir), "%s", rootEnv);
        size_t len = std::strlen(g_ofRootDir);
        while (len > 1 && g_ofRootDir[len - 1] == '/') {
            g_ofRootDir[--len] = '\0';
        }
    }

    g_shmFd = parseEnvInt("OPENFALCON_SHM_FD", -1);
    g_ipcFd = parseEnvInt("OPENFALCON_IPC_FD", -1);
    __atomic_store_n(&g_allowStockHome, parseEnvInt("OPENFALCON_STOCK_ALLOW_HOME", 0) != 0, __ATOMIC_RELEASE);
    {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        gs.globalMode = std::max(0, std::min(2, parseEnvInt("OPENFALCON_GUARDRAIL_MODE", 2)));
        gs.categoryFlags = static_cast<uint32_t>(parseEnvInt("OPENFALCON_GUARDRAIL_FLAGS", kGuardProtectAllDefault)) &
                           kGuardProtectAllDefault;
        gs.explicitActiveMode = gs.globalMode;
    }
    g_xOffset = parseEnvInt("OPENFALCON_STOCK_XOFFSET", 0);
    g_yOffset = parseEnvInt("OPENFALCON_STOCK_YOFFSET", 107);
    g_surfaceW = parseEnvInt("OPENFALCON_STOCK_SURFACE_W", 960);
    g_surfaceH = parseEnvInt("OPENFALCON_STOCK_SURFACE_H", 480);

    if (g_shmFd >= 0) (void)::fcntl(g_shmFd, F_SETFD, FD_CLOEXEC);
    if (g_ipcFd >= 0) (void)::fcntl(g_ipcFd, F_SETFD, FD_CLOEXEC);
    ::unsetenv("OPENFALCON_SHM_FD");
    ::unsetenv("OPENFALCON_IPC_FD");

    if (g_shmFd < 0 || g_ipcFd < 0) {
        std::fprintf(stderr, "[StockSidecar] Missing OPENFALCON_SHM_FD / OPENFALCON_IPC_FD\n");
        return;
    }

    struct stat st{};
    if (::fstat(g_shmFd, &st) != 0 || st.st_size < static_cast<off_t>(openfalcon::kOfSubEngineShmPageAlign)) {
        std::fprintf(stderr, "[StockSidecar] Invalid SHM memfd size\n");
        return;
    }
    g_shmSize = static_cast<size_t>(st.st_size);
    void *mapped = ::mmap(nullptr, g_shmSize, PROT_READ | PROT_WRITE, MAP_SHARED, g_shmFd, 0);
    if (mapped == MAP_FAILED) {
        std::fprintf(stderr, "[StockSidecar] mmap failed: %s\n", std::strerror(errno));
        return;
    }
    g_shmMap = static_cast<uint8_t *>(mapped);
    g_hdr = reinterpret_cast<openfalcon::OfSubEngineShmHeader *>(g_shmMap);

    int fl = ::fcntl(g_ipcFd, F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(g_ipcFd, F_SETFL, fl | O_NONBLOCK);

    g_displayMode = detectStockDisplayMode();

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
    if (g_displayMode == SidecarDisplayMode::Wayland) {
        g_wlDisplay = wl_display_create();
        if (!g_wlDisplay) {
            std::fprintf(stderr, "[StockSidecar] wl_display_create failed\n");
            return;
        }

        std::snprintf(g_stockWlSockName, sizeof(g_stockWlSockName), "of-stock-wl-%d", static_cast<int>(g_ownerPid));

        // Force embedded Wayland server socket into /tmp so we never clash with Weston's /var/run/wayland-0.
        ::setenv("XDG_RUNTIME_DIR", "/tmp", 1);
        std::string fullWlSock = std::string("/tmp/") + g_stockWlSockName;
        ::unlink(fullWlSock.c_str());
        if (wl_display_add_socket(g_wlDisplay, g_stockWlSockName) != 0) {
            std::fprintf(stderr, "[StockSidecar] wl_display_add_socket('%s') failed\n", g_stockWlSockName);
            wl_display_destroy(g_wlDisplay);
            g_wlDisplay = nullptr;
            return;
        }
        ::setenv("WAYLAND_DISPLAY", g_stockWlSockName, 1);

        wl_display_init_shm(g_wlDisplay);
        wl_global_create(g_wlDisplay, &wl_compositor_interface, 4, nullptr, bindCompositor);
        wl_global_create(g_wlDisplay, &wl_subcompositor_interface, 1, nullptr, bindSubcompositor);
        wl_global_create(g_wlDisplay, &wl_output_interface, 3, nullptr, bindOutput);
        wl_global_create(g_wlDisplay, &wl_shell_interface, 1, nullptr, bindShell);
        wl_global_create(g_wlDisplay, &xdg_wm_base_interface, 3, nullptr, bindXdgWmBase);
        wl_global_create(g_wlDisplay, &wl_seat_interface, 3, nullptr, bindSeat);

        g_wlLoop = wl_display_get_event_loop(g_wlDisplay);
        if (g_wlLoop) {
            g_ipcEvSrc = wl_event_loop_add_fd(g_wlLoop, g_ipcFd, WL_EVENT_READABLE, onHostIpcReadable, nullptr);
        }

        g_sidecarEnabled = true;
        __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
        if (::pthread_create(&g_wlThread, nullptr, waylandServerThread, nullptr) == 0) {
            __atomic_store_n(&g_wlThreadStarted, true, __ATOMIC_RELEASE);
            ::pthread_setname_np(g_wlThread, "of_stock_wl");
        }
        std::fprintf(stderr,
                     "[StockSidecar] Embedded Wayland server '%s' ready (%dx%d surface, offset=%d,%d, dbg=%s)\n",
                     fullWlSock.c_str(), g_surfaceW, g_surfaceH, g_xOffset, g_yOffset, g_stockDbgSockPath);
        return;
    }
#endif

    g_fbRotation = parseEnvInt("OPENFALCON_STOCK_ROTATION", 270);
    g_tpDirection = parseEnvInt("OPENFALCON_STOCK_TP_DIRECTION", 270);
    g_tpXOffset = parseEnvInt("OPENFALCON_STOCK_TP_XOFFSET",
                              (g_displayMode == SidecarDisplayMode::DrmEvdev) ? 0 : 113);
    g_tpYOffset = parseEnvInt("OPENFALCON_STOCK_TP_YOFFSET", 0);
    if (const char *tdEnv = std::getenv("OPENFALCON_STOCK_TOUCH_DEV"); tdEnv && tdEnv[0]) {
        std::snprintf(g_touchDevPath, sizeof(g_touchDevPath), "%s", tdEnv);
    }
    if (const char *ddEnv = std::getenv("OPENFALCON_STOCK_DRM_DEV"); ddEnv && ddEnv[0]) {
        std::snprintf(g_drmDevPath, sizeof(g_drmDevPath), "%s", ddEnv);
    }
    {
        char resolved[PATH_MAX] = {};
        if (::realpath(g_drmDevPath, resolved)) {
            std::snprintf(g_drmRealPath, sizeof(g_drmRealPath), "%s", resolved);
        }
    }
    if (g_touchDevPath[0]) {
        char resolved[PATH_MAX] = {};
        if (::realpath(g_touchDevPath, resolved)) {
            std::snprintf(g_touchRealPath, sizeof(g_touchRealPath), "%s", resolved);
        }
    }

    if (g_displayMode == SidecarDisplayMode::DrmEvdev) {
        const uint32_t lw = (g_hdr->width > 0) ? g_hdr->width : 936u;
        const uint32_t lh = (g_hdr->height > 0) ? g_hdr->height : 280u;
        const uint32_t surfW = (g_surfaceW > static_cast<int>(lw)) ? static_cast<uint32_t>(g_surfaceW) : lw;
        const uint32_t surfH = (g_surfaceH > static_cast<int>(lh)) ? static_cast<uint32_t>(g_surfaceH) : lh;
        const int rot = ((g_fbRotation % 360) + 360) % 360;
        const bool swapped = (rot == 90 || rot == 270);
        g_vdrmPhysW = swapped ? surfH : surfW;
        g_vdrmPhysH = swapped ? surfW : surfH;
        g_vdrmMemfd = static_cast<int>(::syscall(SYS_memfd_create, "of-sidecar-vdrm0", MFD_CLOEXEC));
        if (g_vdrmMemfd < 0) {
            std::fprintf(stderr, "[StockSidecar] Failed to allocate virtual drm memfd (%s)\n", std::strerror(errno));
            return;
        }
    } else {
        // Probe real /dev/fb0 once BEFORE activating hooks so geometry matches hardware/cfg.json
        std::memset(&g_vfbFix, 0, sizeof(g_vfbFix));
        std::memset(&g_vfbVar, 0, sizeof(g_vfbVar));
        bool probedFb = false;
        {
            int rfd = ::open("/dev/fb0", O_RDONLY | O_CLOEXEC);
            if (rfd >= 0) {
                if (::ioctl(rfd, FBIOGET_FSCREENINFO, &g_vfbFix) == 0 &&
                    ::ioctl(rfd, FBIOGET_VSCREENINFO, &g_vfbVar) == 0 &&
                    g_vfbVar.xres > 0 && g_vfbVar.yres > 0) {
                    probedFb = true;
                }
                ::close(rfd);
            }
        }
        if (!probedFb) {
            const uint32_t lw = (g_hdr->width > 0) ? g_hdr->width : 800u;
            const uint32_t lh = (g_hdr->height > 0) ? g_hdr->height : 254u;
            const uint32_t surfW = (g_surfaceW > static_cast<int>(lw)) ? static_cast<uint32_t>(g_surfaceW) : lw;
            const uint32_t surfH = (g_surfaceH > static_cast<int>(lh)) ? static_cast<uint32_t>(g_surfaceH) : lh;
            const bool swapped = (g_fbRotation == 90 || g_fbRotation == 270);
            const uint32_t physW = swapped ? surfH : surfW;
            const uint32_t physH = swapped ? surfW : surfH;
            std::snprintf(g_vfbFix.id, sizeof(g_vfbFix.id), "of-sidecar-vfb");
            g_vfbFix.type = FB_TYPE_PACKED_PIXELS;
            g_vfbFix.visual = FB_VISUAL_TRUECOLOR;
            g_vfbFix.ypanstep = 1;
            g_vfbFix.line_length = ((physW * 4u + 63u) & ~63u);
            if (g_vfbFix.line_length < physW * 4u) g_vfbFix.line_length = physW * 4u;
            g_vfbVar.xres = physW;
            g_vfbVar.yres = physH;
            g_vfbVar.xres_virtual = g_vfbFix.line_length / 4u;
            g_vfbVar.yres_virtual = physH * 2u;
            g_vfbVar.bits_per_pixel = 32;
            g_vfbVar.red = {16, 8, 0};
            g_vfbVar.green = {8, 8, 0};
            g_vfbVar.blue = {0, 8, 0};
            g_vfbVar.transp = {24, 8, 0};
            g_vfbFix.smem_len = g_vfbFix.line_length * g_vfbVar.yres_virtual;
        }
        if (g_vfbVar.yres_virtual < g_vfbVar.yres) g_vfbVar.yres_virtual = g_vfbVar.yres;
        if (g_vfbFix.line_length < g_vfbVar.xres * 4u) g_vfbFix.line_length = g_vfbVar.xres * 4u;
        const size_t minVfbBytes = static_cast<size_t>(g_vfbFix.line_length) * static_cast<size_t>(g_vfbVar.yres_virtual);
        if (g_vfbFix.smem_len < minVfbBytes) {
            g_vfbFix.smem_len = static_cast<__u32>(minVfbBytes);
        }

        g_vfbSize = static_cast<size_t>(g_vfbFix.smem_len);
        g_vfbMemfd = static_cast<int>(::syscall(SYS_memfd_create, "of-sidecar-vfb0", MFD_CLOEXEC));
        if (g_vfbMemfd < 0 || ::ftruncate(g_vfbMemfd, static_cast<off_t>(g_vfbSize)) != 0) {
            std::fprintf(stderr, "[StockSidecar] Failed to allocate virtual fb memfd (%s)\n", std::strerror(errno));
            if (g_vfbMemfd >= 0) { ::close(g_vfbMemfd); g_vfbMemfd = -1; }
            return;
        }
        void *vfbMapped = ::mmap(nullptr, g_vfbSize, PROT_READ | PROT_WRITE, MAP_SHARED, g_vfbMemfd, 0);
        if (vfbMapped == MAP_FAILED) {
            std::fprintf(stderr, "[StockSidecar] Failed to mmap virtual fb (%s)\n", std::strerror(errno));
            ::close(g_vfbMemfd);
            g_vfbMemfd = -1;
            return;
        }
        g_vfbMap = static_cast<uint8_t *>(vfbMapped);
        std::memset(g_vfbMap, 0, g_vfbSize);
    }

    // Probe real touchscreen evdev caps once BEFORE activating /dev/input/* isolation
    {
        const char *probeDev = g_touchRealPath[0] ? g_touchRealPath : g_touchDevPath;
        int tfd = (probeDev && probeDev[0]) ? ::open(probeDev, O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1;
        if (tfd >= 0) {
            (void)::ioctl(tfd, EVIOCGID, &g_cachedTouchCaps.id);
            (void)::ioctl(tfd, EVIOCGNAME(sizeof(g_cachedTouchCaps.name) - 1), g_cachedTouchCaps.name);
            (void)::ioctl(tfd, EVIOCGBIT(0, sizeof(g_cachedTouchCaps.evBits)), g_cachedTouchCaps.evBits);
            (void)::ioctl(tfd, EVIOCGBIT(EV_KEY, sizeof(g_cachedTouchCaps.keyBits)), g_cachedTouchCaps.keyBits);
            (void)::ioctl(tfd, EVIOCGBIT(EV_ABS, sizeof(g_cachedTouchCaps.absBits)), g_cachedTouchCaps.absBits);
            for (int code = 0; code < ABS_CNT; ++code) {
                if ((g_cachedTouchCaps.absBits[code / 8] & (1u << (code % 8))) != 0) {
                    (void)::ioctl(tfd, EVIOCGABS(code), &g_cachedTouchCaps.absInfo[code]);
                }
            }
            g_cachedTouchCaps.valid = true;
            ::close(tfd);
        }
    }

    g_sidecarEnabled = true;
    __atomic_store_n(&g_running, true, __ATOMIC_RELEASE);
    if (::pthread_create(&g_fbThread, nullptr, fbdevSidecarLoopThread, nullptr) == 0) {
        __atomic_store_n(&g_fbThreadStarted, true, __ATOMIC_RELEASE);
        ::pthread_setname_np(g_fbThread,
                             (g_displayMode == SidecarDisplayMode::DrmEvdev) ? "of_stock_drm" : "of_stock_fb");
    }
    if (g_displayMode == SidecarDisplayMode::DrmEvdev) {
        std::fprintf(stderr,
                     "[StockSidecar] Embedded drm+evdev sidecar ready (%ux%u rot=%d tp=%s dbg=%s)\n",
                     g_vdrmPhysW, g_vdrmPhysH, g_fbRotation, g_touchDevPath, g_stockDbgSockPath);
    } else {
        std::fprintf(stderr,
                     "[StockSidecar] Embedded fbdev+evdev sidecar ready (%ux%u rot=%d tp=%s dbg=%s)\n",
                     g_vfbVar.xres, g_vfbVar.yres, g_fbRotation, g_touchDevPath, g_stockDbgSockPath);
    }
}

__attribute__((destructor)) void finiStockSidecar() {
    if (!isSidecarOwner()) {
        return;
    }
    __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
    if (g_displayMode == SidecarDisplayMode::Wayland) {
        if (__atomic_load_n(&g_wlThreadStarted, __ATOMIC_ACQUIRE)) {
            ::pthread_join(g_wlThread, nullptr);
            __atomic_store_n(&g_wlThreadStarted, false, __ATOMIC_RELEASE);
        }
        if (g_ipcEvSrc) {
            wl_event_source_remove(g_ipcEvSrc);
            g_ipcEvSrc = nullptr;
        }
        if (g_wlDisplay) {
            wl_display_destroy(g_wlDisplay);
            g_wlDisplay = nullptr;
        }
        if (g_stockWlSockName[0]) {
            std::string fullWl = std::string("/tmp/") + g_stockWlSockName;
            ::unlink(fullWl.c_str());
        }
    }
#endif
    if (g_displayMode != SidecarDisplayMode::Wayland) {
        if (__atomic_load_n(&g_fbThreadStarted, __ATOMIC_ACQUIRE)) {
            ::pthread_join(g_fbThread, nullptr);
            __atomic_store_n(&g_fbThreadStarted, false, __ATOMIC_RELEASE);
        }
        cleanupVirtualDisplayOnFini();
        if (g_vdrmMemfd >= 0) {
            ::close(g_vdrmMemfd);
            g_vdrmMemfd = -1;
        }
        if (g_vfbMap && g_vfbSize > 0) {
            ::munmap(g_vfbMap, g_vfbSize);
            g_vfbMap = nullptr;
            g_vfbSize = 0;
        }
        if (g_vfbMemfd >= 0) {
            ::close(g_vfbMemfd);
            g_vfbMemfd = -1;
        }
    }
    if (g_stockDbgSockPath[0] && std::strcmp(g_stockDbgSockPath, kDefaultRealDbgSocket) != 0) {
        ::unlink(g_stockDbgSockPath);
    }
}


std::string querySidecarFallbackAppId() {
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        if (!rs.currentStockApp.empty()) return rs.currentStockApp;
    }
    {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        return gs.activeAppId;
    }
}

} // namespace openfalcon::sidecar_internal

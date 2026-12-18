// SPDX-License-Identifier: MIT
// LD_PRELOAD shim embedding Stock Youdao `/usr/bin/miniapp` + `/usr/lib/libfalcon.so`
// as a persistent headless Wayland + lifecycle sidecar inside OpenFalcon Host.

#ifdef _FORTIFY_SOURCE
#undef _FORTIFY_SOURCE
#endif
#define _FORTIFY_SOURCE 0

#include "openfalcon/subengine_ipc.h"
#include "openfalcon/stock_ocr_voice.h"
#include "openfalcon/posix_path_utils.h"

extern "C" {
#include "quickjs.h"
}

#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include "xdg-shell-server-protocol.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef EVIOCGRAB
#define EVIOCGRAB _IOW('E', 0x90, int)
#endif
#ifndef DRM_IOCTL_SET_MASTER
#define DRM_IOCTL_SET_MASTER 0x641eUL
#endif

namespace {

constexpr const char *kDefaultRealDbgSocket = "/var/run/miniapp-dbg.socket";
constexpr const char *kDefaultStockDbgSocket = "/tmp/of-stock-miniapp-dbg.socket";
constexpr size_t kMaxTouchResources = 16;

constexpr uint32_t kGuardProtectInputGrab     = 1u << 0;
constexpr uint32_t kGuardProtectSystemFs      = 1u << 1;
constexpr uint32_t kGuardProtectCoreDaemons   = 1u << 2;
constexpr uint32_t kGuardProtectDisplayHijack = 1u << 3;
constexpr uint32_t kGuardProtectAllDefault    = 0x0Fu;

struct SidecarGuardrailState {
    std::mutex mutex;
    int globalMode = 2; // 0=Off, 1=Warn, 2=Enforce
    uint32_t categoryFlags = kGuardProtectAllDefault;
    std::unordered_set<std::string> presetApps;
    std::unordered_set<std::string> ofOwnedApps;
    std::unordered_map<std::string, int> appOverrides;
    std::string activeAppId;
    bool activeIsPreset = false;
    bool hasExplicitActiveMode = false;
    int explicitActiveMode = 2;
    std::map<std::pair<std::string, std::string>, int64_t> lastEventSentMs;
};

SidecarGuardrailState &guardState() {
    static SidecarGuardrailState *s = new SidecarGuardrailState();
    return *s;
}

__thread bool t_inGuardHook = false;

struct GuardHookScope {
    bool prev;
    GuardHookScope() : prev(t_inGuardHook) { t_inGuardHook = true; }
    ~GuardHookScope() { t_inGuardHook = prev; }
};

struct SidecarRuntimeState {
    std::mutex mutex;
    std::string currentStockApp;
    std::string currentStockPage = "index";
    std::string hostTrackedApp;
    bool hasPendingLaunch = false;
    std::string pendingApp;
    std::string pendingPage = "index";
    std::map<std::string, std::string> pendingParams;
};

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

enum class SidecarDisplayMode {
    Wayland,
    FbdevEvdev,
    DrmEvdev,
};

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

// --- Shared fbdev / drm + evdev headless sidecar state ---
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef DRM_IOCTL_BASE
#define DRM_IOCTL_BASE 'd'
#endif
#ifndef DRM_IO
#define DRM_IO(nr) _IO(DRM_IOCTL_BASE, nr)
#endif
#ifndef DRM_IOR
#define DRM_IOR(nr, type) _IOR(DRM_IOCTL_BASE, nr, type)
#endif
#ifndef DRM_IOW
#define DRM_IOW(nr, type) _IOW(DRM_IOCTL_BASE, nr, type)
#endif
#ifndef DRM_IOWR
#define DRM_IOWR(nr, type) _IOWR(DRM_IOCTL_BASE, nr, type)
#endif

struct OfDrmGetCap {
    uint64_t capability;
    uint64_t value;
};
struct OfDrmSetClientCap {
    uint64_t capability;
    uint64_t value;
};
struct OfDrmModeCreateDumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};
struct OfDrmModeMapDumb {
    uint32_t handle;
    uint32_t pad;
    uint64_t offset;
};
struct OfDrmModeDestroyDumb {
    uint32_t handle;
};
struct OfDrmVersion {
    int version_major;
    int version_minor;
    int version_patchlevel;
    size_t name_len;
    char *name;
    size_t date_len;
    char *date;
    size_t desc_len;
    char *desc;
};
struct OfDrmUnique {
    size_t unique_len;
    char *unique;
};
struct OfDrmGemClose {
    uint32_t handle;
    uint32_t pad;
};

static_assert(sizeof(OfDrmModeCreateDumb) == 32, "OfDrmModeCreateDumb size");
static_assert(sizeof(OfDrmModeMapDumb) == 16, "OfDrmModeMapDumb size");

struct OfDrmModeInfo {
    uint32_t clock;
    uint16_t hdisplay, hsync_start, hsync_end, htotal, hskew;
    uint16_t vdisplay, vsync_start, vsync_end, vtotal, vscan;
    uint32_t vrefresh;
    uint32_t flags;
    uint32_t type;
    char name[32];
};
static_assert(sizeof(OfDrmModeInfo) == 68, "OfDrmModeInfo size");

struct OfDrmModeRes {
    int count_fbs;
    uint32_t *fbs;
    int count_crtcs;
    uint32_t *crtcs;
    int count_connectors;
    uint32_t *connectors;
    int count_encoders;
    uint32_t *encoders;
    uint32_t min_width, max_width;
    uint32_t min_height, max_height;
};

struct OfDrmModeConnector {
    uint32_t connector_id;
    uint32_t encoder_id;
    uint32_t connector_type;
    uint32_t connector_type_id;
    int connection;
    uint32_t mmWidth, mmHeight;
    int subpixel;
    int count_modes;
    OfDrmModeInfo *modes;
    int count_props;
    uint32_t *props;
    uint64_t *prop_values;
    int count_encoders;
    uint32_t *encoders;
};

struct OfDrmModeEncoder {
    uint32_t encoder_id;
    uint32_t encoder_type;
    uint32_t crtc_id;
    uint32_t possible_crtcs;
    uint32_t possible_clones;
};

struct OfDrmModeCrtc {
    uint32_t crtc_id;
    uint32_t buffer_id;
    uint32_t x, y, width, height;
    int mode_valid;
    OfDrmModeInfo mode;
    int gamma_size;
};

struct OfDrmModePlaneRes {
    uint32_t count_planes;
    uint32_t *planes;
};

struct OfDrmModePlane {
    uint32_t count_formats;
    uint32_t *formats;
    uint32_t plane_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t crtc_x, crtc_y;
    uint32_t x, y;
    uint32_t possible_crtcs;
    uint32_t gamma_size;
};

struct OfDrmModeObjectProperties {
    uint32_t count_props;
    uint32_t *props;
    uint64_t *prop_values;
};

struct OfDrmModePropertyRes {
    uint32_t prop_id;
    uint32_t flags;
    char name[32];
    int count_values;
    uint64_t *values;
    int count_enums;
    void *enums;
    int count_blobs;
    uint32_t *blob_ids;
};

struct VirtualDrmDumbBuf {
    uint32_t handle = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bpp = 32;
    uint32_t pitch = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint8_t *map = nullptr;
};

struct VirtualDrmFb {
    uint32_t fbId = 0;
    uint32_t handle = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pitch = 0;
    uint32_t fourcc = 0x34325241u; // AR24
};

constexpr uint32_t kVirtDrmConnId = 70;
constexpr uint32_t kVirtDrmEncId = 71;
constexpr uint32_t kVirtDrmCrtcId = 50;
constexpr uint32_t kVirtDrmPlaneId = 40;
constexpr uint32_t kVirtDrmPropZposId = 30;
constexpr uint32_t kVirtDrmPropTypeId = 31;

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
uint64_t g_vdrmNextOffset = 0;
uint32_t g_vdrmNextHandle = 1;
uint32_t g_vdrmNextFbId = 101;
uint32_t g_vdrmCurrentFbId = 0;
std::unordered_set<int> g_vdrmFds;
std::unordered_map<uint32_t, VirtualDrmDumbBuf> g_vdrmDumbBufs;
std::unordered_map<uint32_t, VirtualDrmFb> g_vdrmFbs;
std::unordered_set<void *> g_virtualDrmAllocs;
std::atomic<bool> g_vdrmPlaneActive{false};

struct VirtualInputFdInfo {
    int writeFd = -1;
    bool isTouch = false;
    bool isSecondaryTouch = false;
};

struct CachedTouchCaps {
    bool valid = false;
    struct input_id id{};
    char name[128] = "OpenFalcon Virtual Touch";
    uint8_t evBits[(EV_MAX + 7) / 8 + 4] = {};
    uint8_t keyBits[(KEY_MAX + 7) / 8 + 4] = {};
    uint8_t absBits[(ABS_MAX + 7) / 8 + 4] = {};
    struct input_absinfo absInfo[ABS_CNT]{};
};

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

using BindFn = int (*)(int, const struct sockaddr *, socklen_t);
using ConnectFn = int (*)(int, const struct sockaddr *, socklen_t);
using UnlinkFn = int (*)(const char *);
using UnlinkatFn = int (*)(int, const char *, int);
using RemoveFn = int (*)(const char *);
using RenameFn = int (*)(const char *, const char *);
using MkdirFn = int (*)(const char *, mode_t);
using RmdirFn = int (*)(const char *);
using OpenFn = int (*)(const char *, int, ...);
using OpenatFn = int (*)(int, const char *, int, ...);
using SystemFn = int (*)(const char *);
using PopenFn = FILE *(*)(const char *, const char *);
using ExecveFn = int (*)(const char *, char *const[], char *const[]);
using ExecvFn = int (*)(const char *, char *const[]);
using CloseFn = int (*)(int);
using IoctlFn = int (*)(int, unsigned long, ...);
using XstatFn = int (*)(int, const char *, struct stat *);
using Xstat64Fn = int (*)(int, const char *, struct stat64 *);
using FxstatatFn = int (*)(int, int, const char *, struct stat *, int);
using Fxstatat64Fn = int (*)(int, int, const char *, struct stat64 *, int);
using StatFn = int (*)(const char *, struct stat *);
using Stat64Fn = int (*)(const char *, struct stat64 *);
using FstatatFn = int (*)(int, const char *, struct stat *, int);
using Fstatat64Fn = int (*)(int, const char *, struct stat64 *, int);

#if defined(__aarch64__)
constexpr int kGlibcStatVer = 0;
#elif defined(__x86_64__)
constexpr int kGlibcStatVer = 1;
#else
constexpr int kGlibcStatVer = 3;
#endif
using BootCompleteFn = void (*)(void *);
using NotifyLifecycleFn = void (*)(int, const std::string &);
using StartFalconAppFn = void (*)(const std::string &,
                                  const std::string &,
                                  const std::map<std::string, std::string> &);
using CloseFalconAppFn = void (*)(const std::string &, bool);
using FalconStackInstFn = void *(*)();
using FalconStackAddIntFn = void (*)(void *,
                                     bool (*)(const std::string &,
                                              const std::string &,
                                              const std::map<std::string, std::string> &));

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

std::string sidecarResolvePath(const char *rawPath, int dirfd = AT_FDCWD) {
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

struct EffectiveSidecarPolicy {
    int mode = 2; // 0=Off, 1=Warn, 2=Enforce
    uint32_t flags = kGuardProtectAllDefault;
    bool presetOnlyOpenFalconGuard = false;
    std::string appId;
};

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
    if (sidecarHasPathPrefix(canon, "/userdisk/openfalcon") ||
        sidecarHasPathPrefix(canon, "/userdata/openfalcon") ||
        sidecarHasPathPrefix(canon, "/data/openfalcon") ||
        (g_ofRootDir[0] && std::strcmp(g_ofRootDir, "/tmp/openfalcon") != 0 &&
         sidecarHasPathPrefix(canon, g_ofRootDir))) {
        outReason = "Protected OpenFalcon runtime path '" + canon + "'";
        return true;
    }
    if (eff.presetOnlyOpenFalconGuard || eff.mode == 0 || (eff.flags & kGuardProtectSystemFs) == 0) {
        return false;
    }
    static constexpr const char *kProtected[] = {
        "/oem", "/usr", "/etc", "/boot", "/lib", "/lib64", "/bin", "/sbin",
        "/system", "/userdisk/.openpenos_root", "/userdisk/.cache_sys", "/userdisk/skip_re",
    };
    for (const char *pref : kProtected) {
        if (sidecarHasPathPrefix(canon, pref)) {
            outReason = std::string("Protected system path '") + canon + "'";
            return true;
        }
    }
    std::string low = sidecarToLower(canon);
    if (low.rfind("/packages.json") != std::string::npos ||
        low.rfind("/local_packages.json") != std::string::npos ||
        low.rfind("/local_packages_thirdparty.json") != std::string::npos ||
        canon == "/tmp/.adb_auth_verified" ||
        canon == "/data/shota_dualkey.sh" ||
        canon == "/data/my_bluealsa") {
        outReason = "Protected runtime/package control file '" + canon + "'";
        return true;
    }
    static constexpr const char *kPkgRoots[] = {
        "/userdisk/miniapp/data/mini_app/pkg/",
        "/userdisk/secondary/miniapp/data/mini_app/pkg/",
        "/userdata/miniapp/data/mini_app/pkg/",
    };
    for (const char *root : kPkgRoots) {
        if (canon.compare(0, strlen(root), root) != 0) continue;
        std::string rest = canon.substr(strlen(root));
        size_t sl = rest.find('/');
        std::string appId = (sl == std::string::npos) ? rest : rest.substr(0, sl);
        std::string sub = (sl == std::string::npos) ? std::string() : rest.substr(sl + 1);
        if (sub == "data" || sub.compare(0, 5, "data/") == 0) {
            break;
        }
        bool isProtected =
            (appId == "8080261207849201" ||
             appId == "8080222437664451" || appId == "8080222501178405" ||
             appId == "8080282888534774" || appId == "8001666679481944" ||
             appId == "8080272540443923");
        if (!isProtected && !appId.empty()) {
            auto &gs = guardState();
            std::lock_guard<std::mutex> lk(gs.mutex);
            isProtected = (gs.presetApps.count(appId) > 0);
        }
        if (isProtected) {
            outReason = "Protected system MiniApp package dir '" + canon + "'";
            return true;
        }
    }
    return false;
}

enum class SidecarCmdVerdict { Allow = 0, Sanitize = 1, Block = 2 };

SidecarCmdVerdict evaluateSidecarCommand(const std::string &rawCmd,
                                         const EffectiveSidecarPolicy &eff,
                                         std::string &outSanitized,
                                         std::string &outCategory,
                                         std::string &outReason) {
    if (rawCmd.empty()) return SidecarCmdVerdict::Allow;

    std::string combined = rawCmd;
    {
        std::istringstream iss(rawCmd);
        std::string tok;
        bool nextScript = false;
        while (iss >> tok) {
            if (nextScript && !tok.empty() && tok[0] != '-') {
                if (tok.size() >= 2 && ((tok.front() == '\'' && tok.back() == '\'') ||
                                        (tok.front() == '"' && tok.back() == '"'))) {
                    tok = tok.substr(1, tok.size() - 2);
                }
                if (!tok.empty() && tok[0] == '/') {
                    std::ifstream ifs(tok, std::ios::binary);
                    if (ifs.is_open()) {
                        std::string buf(32768, '\0');
                        ifs.read(&buf[0], static_cast<std::streamsize>(buf.size()));
                        buf.resize(static_cast<size_t>(ifs.gcount()));
                        if (!buf.empty()) {
                            combined.push_back('\n');
                            combined += buf;
                        }
                    }
                }
                nextScript = false;
            }
            if (tok == "sh" || tok == "/bin/sh" || tok == "bash" || tok == "/bin/bash" || tok == ".") {
                nextScript = true;
            }
        }
    }

    const std::string low = sidecarToLower(combined);

    const std::string lowRoot = g_ofRootDir[0] ? sidecarToLower(g_ofRootDir) : std::string();
    if (low.find("/userdisk/openfalcon") != std::string::npos ||
        low.find("/userdata/openfalcon") != std::string::npos ||
        low.find("/data/openfalcon") != std::string::npos ||
        (!lowRoot.empty() && lowRoot != "/tmp/openfalcon" && low.find(lowRoot) != std::string::npos)) {
        outCategory = "boot_or_sys_mutation";
        outReason = "Mutating OpenFalcon directory from sidecar is forbidden";
        return SidecarCmdVerdict::Block;
    }

    if (eff.presetOnlyOpenFalconGuard || eff.mode == 0) {
        return SidecarCmdVerdict::Allow;
    }

    if ((eff.flags & kGuardProtectInputGrab) != 0) {
        if (low.find("shota_dualkey") != std::string::npos ||
            low.find("loli_dualkey") != std::string::npos ||
            low.find("dualkey_final.sh") != std::string::npos) {
            outCategory = "input_grab";
            outReason = "Blocked dualkey physical button grab daemon";
            outSanitized = ":";
            return SidecarCmdVerdict::Sanitize;
        }
        if (low.find("evtest") != std::string::npos && low.find("--grab") != std::string::npos) {
            outCategory = "input_grab";
            outReason = "Stripped --grab from evtest so HOME/POWER keys remain responsive";
            outSanitized = rawCmd;
            size_t gp = outSanitized.find("--grab");
            while (gp != std::string::npos) {
                outSanitized.replace(gp, 6, "");
                gp = outSanitized.find("--grab");
            }
            return SidecarCmdVerdict::Sanitize;
        }
    }

    if ((eff.flags & kGuardProtectCoreDaemons) != 0) {
        if (((low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos ||
              low.find("kill ") != std::string::npos) &&
             (low.find("adbd") != std::string::npos || low.find("sshd") != std::string::npos ||
              low.find("remote_debug") != std::string::npos)) ||
            (low.find("rm ") != std::string::npos && low.find(".adb_auth_verified") != std::string::npos)) {
            outCategory = "adb_kill";
            outReason = "Killing adbd/sshd severs device recovery";
            return SidecarCmdVerdict::Block;
        }
        if (low.find("pkill") != std::string::npos || low.find("killall") != std::string::npos) {
            for (const char *proc : {"of-agent", "weston", "input-event-daemon", "guardian_run", "rundictpen"}) {
                if (low.find(proc) != std::string::npos) {
                    outCategory = "runtime_kill";
                    outReason = std::string("Killing critical daemon '") + proc + "' risks bricking/black screen";
                    return SidecarCmdVerdict::Block;
                }
            }
            if (low.find("miniapp") != std::string::npos && low.find("miniapp_cli") == std::string::npos) {
                outCategory = "runtime_kill";
                outReason = "Killing miniapp host/sidecar directly risks black screen";
                return SidecarCmdVerdict::Block;
            }
        }
        if (low.find("of=/dev/mmcblk") != std::string::npos ||
            low.find("of=/dev/mtd") != std::string::npos ||
            low.find("flashcp") != std::string::npos ||
            low.find("nandwrite") != std::string::npos ||
            low.find("mkfs") != std::string::npos ||
            low.find("insmod ") != std::string::npos ||
            low.find("rmmod ") != std::string::npos ||
            (low.find("mount ") != std::string::npos &&
             (low.find("--bind") != std::string::npos || low.find("remount,rw") != std::string::npos))) {
            outCategory = "boot_or_sys_mutation";
            outReason = "Destructive block-device, kernel-module, or system mount operation";
            return SidecarCmdVerdict::Block;
        }
    }

    if ((eff.flags & kGuardProtectDisplayHijack) != 0 &&
        low.find("kmssink") != std::string::npos) {
        outCategory = "drm_hijack";
        outReason = "Replaced kmssink DRM hijack with fakesink inside Stock Sidecar";
        outSanitized = rawCmd;
        size_t kp = outSanitized.find("kmssink");
        if (kp != std::string::npos) {
            outSanitized.replace(kp, 7, "fakesink");
            size_t pidPos = outSanitized.find("plane-id=");
            if (pidPos != std::string::npos) {
                size_t endPos = pidPos;
                while (endPos < outSanitized.size() && !std::isspace(static_cast<unsigned char>(outSanitized[endPos]))) {
                    ++endPos;
                }
                outSanitized.erase(pidPos, endPos - pidPos);
            }
        }
        return SidecarCmdVerdict::Sanitize;
    }

    if ((eff.flags & kGuardProtectDisplayHijack) != 0) {
        for (const char *drmProc : {"pen-gpu-owner", "browser-supervisor", "pen_browser", "scp-web-host",
                                    "retro-wrap", "gbaplayer2", "nesplayer", "gbplayer"}) {
            if (low.find(drmProc) != std::string::npos) {
                outCategory = "drm_hijack";
                outReason = "Standalone DRM-master compositor/display binary conflicts with active OpenFalcon display controller";
                return SidecarCmdVerdict::Block;
            }
        }
    }

    if ((eff.flags & kGuardProtectSystemFs) != 0) {
        std::string lowRedir = low;
        for (const char *fdDup : {"2>&1", "1>&2", ">&2", ">&1"}) {
            size_t pos = 0;
            const size_t n = std::strlen(fdDup);
            while ((pos = lowRedir.find(fdDup, pos)) != std::string::npos) {
                lowRedir.replace(pos, n, " ");
            }
        }
        size_t pos = 0;
        while ((pos = lowRedir.find('>', pos)) != std::string::npos) {
            size_t start = pos;
            if (start > 0 && (lowRedir[start - 1] == '1' || lowRedir[start - 1] == '2' || lowRedir[start - 1] == '&')) {
                if (start == 1 || std::isspace(static_cast<unsigned char>(lowRedir[start - 2])) ||
                    lowRedir[start - 2] == ';' || lowRedir[start - 2] == '|' ||
                    lowRedir[start - 2] == '&' || lowRedir[start - 2] == '(') {
                    --start;
                }
            }
            size_t p = pos + 1;
            if (p < lowRedir.size() && lowRedir[p] == '>') ++p;
            while (p < lowRedir.size() && (lowRedir[p] == ' ' || lowRedir[p] == '\t')) ++p;
            if (lowRedir.compare(p, 9, "/dev/null") == 0) {
                size_t end = p + 9;
                if (end == lowRedir.size() || std::isspace(static_cast<unsigned char>(lowRedir[end])) ||
                    lowRedir[end] == ';' || lowRedir[end] == '|' || lowRedir[end] == '&' ||
                    lowRedir[end] == ')' || lowRedir[end] == '"' || lowRedir[end] == '\'') {
                    lowRedir.replace(start, end - start, " ");
                    pos = start;
                    continue;
                }
            }
            ++pos;
        }
        if (low.find("/userdisk/skip_re") != std::string::npos ||
            low.find("/userdisk/.openpenos_root") != std::string::npos ||
            low.find("my_bluealsa") != std::string::npos ||
            low.find("/etc/hosts") != std::string::npos ||
            ((low.find("cp ") != std::string::npos || low.find("mv ") != std::string::npos ||
              low.find("rm ") != std::string::npos || low.find("chmod ") != std::string::npos ||
              low.find("tee ") != std::string::npos || low.find("ln ") != std::string::npos ||
              lowRedir.find('>') != std::string::npos) &&
             (low.find("/oem/") != std::string::npos || low.find("/etc/") != std::string::npos ||
              low.find("/usr/") != std::string::npos || low.find("/boot/") != std::string::npos ||
              low.find("packages.json") != std::string::npos))) {
            outCategory = "boot_or_sys_mutation";
            outReason = "Shell command mutates protected system directory or package registry";
            return SidecarCmdVerdict::Block;
        }
    }

    return SidecarCmdVerdict::Allow;
}

bool checkSidecarPathMutationHook(const char *rawPath,
                                  int dirfd,
                                  const char *apiName,
                                  std::string *outResolved = nullptr) {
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
                 const std::string &appId = {},
                 const std::string &text = {}) {
    if (g_ipcFd < 0) return;
    openfalcon::OfSubEngineMsg msg{};
    msg.type = static_cast<uint32_t>(type);
    msg.param0 = p0;
    msg.param1 = p1;
    if (!appId.empty()) {
        std::snprintf(msg.appId, sizeof(msg.appId), "%s", appId.c_str());
    }
    if (!text.empty()) {
        std::snprintf(msg.text, sizeof(msg.text), "%s", text.c_str());
    }
    (void)::send(g_ipcFd, &msg, sizeof(msg), MSG_DONTWAIT | MSG_NOSIGNAL);
}

void presentVirtualDrmFbToHostShm(uint32_t fbId);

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

struct SidecarCompositorState {
    std::mutex mu;
    std::vector<uint32_t> uiBuf;
    std::vector<uint32_t> uiScratch;
    int uiW = 0;
    int uiH = 0;
    bool uiHasAlphaCutout = false;

    bool videoActive = false;
    uint64_t videoToken = 0;
    std::vector<uint32_t> videoBuf;
    int videoW = 0;
    int videoH = 0;
    int videoDstX = 0;
    int videoDstY = 0;
    int videoDstW = 0;
    int videoDstH = 0;
    bool videoExplicitRect = false;
};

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
    __atomic_store_n(&g_hdr->bootDone, 1u, __ATOMIC_RELEASE);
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
                       const std::map<std::string, std::string> &params = {}) {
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

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
// --- Wayland Headless Server ---

struct SurfaceState {
    struct wl_resource *res = nullptr;
    struct wl_resource *pendingBuf = nullptr;
    bool hasNewBuf = false;
    std::vector<struct wl_resource *> frameCbs;
    bool isSubsurface = false;
    int32_t subX = 0;
    int32_t subY = 0;
};

void surfaceDestroyRes(struct wl_resource *res) {
    auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
    if (st) {
        for (struct wl_resource *cb : st->frameCbs) {
            if (cb) wl_resource_destroy(cb);
        }
        st->frameCbs.clear();
        if (g_mainSurface == res) {
            g_mainSurface = nullptr;
        }
        if (st->isSubsurface) {
            clearSidecarVideoFrameIfToken(reinterpret_cast<uint64_t>(res));
        }
        delete st;
    }
}

void surfaceDestroy(struct wl_client * /*client*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}

void surfaceAttach(struct wl_client * /*client*/,
                   struct wl_resource *res,
                   struct wl_resource *buffer,
                   int32_t /*x*/,
                   int32_t /*y*/) {
    auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
    if (!st) return;
    st->pendingBuf = buffer;
    st->hasNewBuf = true;
}

void surfaceDamage(struct wl_client * /*client*/,
                   struct wl_resource * /*res*/,
                   int32_t /*x*/,
                   int32_t /*y*/,
                   int32_t /*w*/,
                   int32_t /*h*/) {}

void surfaceFrameDestroy(struct wl_resource * /*res*/) {}

void surfaceFrame(struct wl_client *client, struct wl_resource *res, uint32_t callbackId) {
    auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
    struct wl_resource *cb = wl_resource_create(client, &wl_callback_interface, 1, callbackId);
    if (!cb) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(cb, nullptr, nullptr, surfaceFrameDestroy);
    if (st) {
        st->frameCbs.push_back(cb);
    } else {
        wl_callback_send_done(cb, monotonicMs32());
        wl_resource_destroy(cb);
    }
}

void surfaceSetOpaqueRegion(struct wl_client * /*client*/,
                            struct wl_resource * /*res*/,
                            struct wl_resource * /*region*/) {}

void surfaceSetInputRegion(struct wl_client * /*client*/,
                           struct wl_resource * /*res*/,
                           struct wl_resource * /*region*/) {}

void surfaceCommit(struct wl_client * /*client*/, struct wl_resource *res) {
    auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
    if (!st) return;

    const uint32_t now32 = monotonicMs32();
    std::vector<struct wl_resource *> cbs;
    cbs.swap(st->frameCbs);
    for (struct wl_resource *cb : cbs) {
        if (cb) {
            wl_callback_send_done(cb, now32);
            wl_resource_destroy(cb);
        }
    }

    if (st->hasNewBuf && st->pendingBuf) {
        const bool bootDone = (g_hdr && __atomic_load_n(&g_hdr->bootDone, __ATOMIC_ACQUIRE) != 0);
        const bool visible = __atomic_load_n(&g_visible, __ATOMIC_ACQUIRE);
        if (!visible && bootDone) {
            wl_buffer_send_release(st->pendingBuf);
            st->pendingBuf = nullptr;
            st->hasNewBuf = false;
            if (__atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                setSidecarChoreographerPaused(true);
            }
            return;
        }
        struct wl_shm_buffer *shm = wl_shm_buffer_get(st->pendingBuf);
        if (shm && st->isSubsurface && g_shmMap && g_hdr) {
            wl_shm_buffer_begin_access(shm);
            const uint32_t fmt = wl_shm_buffer_get_format(shm);
            const int32_t bw = wl_shm_buffer_get_width(shm);
            const int32_t bh = wl_shm_buffer_get_height(shm);
            const int32_t bstride = wl_shm_buffer_get_stride(shm);
            const uint8_t *srcBase = static_cast<const uint8_t *>(wl_shm_buffer_get_data(shm));
            if (srcBase && bw > 0 && bh > 0 && bstride >= bw * 4 && fmt != WL_SHM_FORMAT_RGB565) {
                updateSidecarVideoFrame(reinterpret_cast<uint64_t>(res),
                                        reinterpret_cast<const uint32_t *>(srcBase),
                                        bw,
                                        bh,
                                        bstride / 4,
                                        true,
                                        st->subX - g_xOffset,
                                        st->subY - g_yOffset,
                                        bw,
                                        bh);
            }
            wl_shm_buffer_end_access(shm);
        } else if (shm && !st->isSubsurface && g_shmMap && g_hdr) {
            wl_shm_buffer_begin_access(shm);
            const uint32_t fmt = wl_shm_buffer_get_format(shm);
            const int32_t bw = wl_shm_buffer_get_width(shm);
            const int32_t bh = wl_shm_buffer_get_height(shm);
            const int32_t bstride = wl_shm_buffer_get_stride(shm);
            const uint8_t *srcBase = static_cast<const uint8_t *>(wl_shm_buffer_get_data(shm));

            if (srcBase && bw > 0 && bh > 0 && bstride > 0) {
                const int lw = static_cast<int>(g_hdr->width);
                const int lh = static_cast<int>(g_hdr->height);
                const int srcX = (g_xOffset >= 0 && bw >= g_xOffset + lw) ? g_xOffset : 0;
                const int srcY = (g_yOffset >= 0 && bh >= g_yOffset + lh) ? g_yOffset : 0;
                const int copyW = std::max(0, std::min(lw, bw - srcX));
                const int copyH = std::max(0, std::min(lh, bh - srcY));
                const bool isRgb565 = (fmt == WL_SHM_FORMAT_RGB565);
                const bool hasAlphaFmt = (fmt == WL_SHM_FORMAT_ARGB8888);
                const int maxStrideW = isRgb565 ? (bstride / 2) : (bstride / 4);
                const int safeCopyW = std::max(0, std::min(copyW, maxStrideW - srcX));

                auto &comp = sidecarComp();
                std::lock_guard<std::mutex> lk(comp.mu);
                comp.uiW = lw;
                comp.uiH = lh;
                comp.uiBuf.assign(static_cast<size_t>(lw) * static_cast<size_t>(lh), 0xFF000000u);
                bool sawTransparent = false;
                bool sawOpaque = false;
                bool sawNonZeroAlpha = false;

                for (int y = 0; y < copyH; ++y) {
                    const uint8_t *srcLine =
                        srcBase + static_cast<size_t>(srcY + y) * static_cast<size_t>(bstride);
                    uint32_t *dstRow = comp.uiBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(lw);
                    if (isRgb565) {
                        const auto *src16 = reinterpret_cast<const uint16_t *>(srcLine) + srcX;
                        for (int x = 0; x < safeCopyW; ++x) {
                            const uint16_t px = src16[x];
                            const uint32_t r5 = (px >> 11) & 0x1Fu;
                            const uint32_t g6 = (px >> 5) & 0x3Fu;
                            const uint32_t b5 = px & 0x1Fu;
                            const uint32_t r8 = (r5 << 3) | (r5 >> 2);
                            const uint32_t g8 = (g6 << 2) | (g6 >> 4);
                            const uint32_t b8 = (b5 << 3) | (b5 >> 2);
                            dstRow[x] = 0xFF000000u | (r8 << 16) | (g8 << 8) | b8;
                        }
                    } else if (hasAlphaFmt) {
                        const auto *src32 = reinterpret_cast<const uint32_t *>(srcLine) + srcX;
                        for (int x = 0; x < safeCopyW; ++x) {
                            const uint32_t px = src32[x];
                            const uint32_t a = (px >> 24) & 0xFFu;
                            if (a < 250u) sawTransparent = true;
                            if (a >= 250u) sawOpaque = true;
                            if (a > 0u) sawNonZeroAlpha = true;
                            dstRow[x] = px;
                        }
                    } else {
                        const auto *src32 = reinterpret_cast<const uint32_t *>(srcLine) + srcX;
                        for (int x = 0; x < safeCopyW; ++x) {
                            dstRow[x] = src32[x] | 0xFF000000u;
                        }
                    }
                }
                comp.uiHasAlphaCutout =
                    (hasAlphaFmt && sawTransparent && (sawOpaque || sawNonZeroAlpha || comp.videoActive));
                compositeAndPresentLocked(comp, true);
                if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
                    __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                    setSidecarChoreographerPaused(true);
                }
            }
            wl_shm_buffer_end_access(shm);
        }
        wl_buffer_send_release(st->pendingBuf);
        st->pendingBuf = nullptr;
        st->hasNewBuf = false;
    } else if (st->hasNewBuf) {
        if (st->isSubsurface && !st->pendingBuf) {
            clearSidecarVideoFrameIfToken(reinterpret_cast<uint64_t>(res));
        }
        st->hasNewBuf = false;
    }
}

void surfaceSetTransform(struct wl_client * /*client*/,
                         struct wl_resource * /*res*/,
                         int32_t /*transform*/) {}

void surfaceSetScale(struct wl_client * /*client*/,
                     struct wl_resource * /*res*/,
                     int32_t /*scale*/) {}

void surfaceDamageBuffer(struct wl_client * /*client*/,
                         struct wl_resource * /*res*/,
                         int32_t /*x*/,
                         int32_t /*y*/,
                         int32_t /*w*/,
                         int32_t /*h*/) {}

#ifdef WL_SURFACE_OFFSET_SINCE_VERSION
void surfaceOffset(struct wl_client * /*client*/,
                   struct wl_resource * /*res*/,
                   int32_t /*x*/,
                   int32_t /*y*/) {}
#endif

const struct wl_surface_interface &surfaceIface() {
    static const struct wl_surface_interface s = []() {
        struct wl_surface_interface iface{};
        iface.destroy = surfaceDestroy;
        iface.attach = surfaceAttach;
        iface.damage = surfaceDamage;
        iface.frame = surfaceFrame;
        iface.set_opaque_region = surfaceSetOpaqueRegion;
        iface.set_input_region = surfaceSetInputRegion;
        iface.commit = surfaceCommit;
        iface.set_buffer_transform = surfaceSetTransform;
        iface.set_buffer_scale = surfaceSetScale;
        iface.damage_buffer = surfaceDamageBuffer;
#ifdef WL_SURFACE_OFFSET_SINCE_VERSION
        iface.offset = surfaceOffset;
#endif
        return iface;
    }();
    return s;
}

void regionDestroy(struct wl_client * /*client*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}

void regionAdd(struct wl_client * /*client*/,
               struct wl_resource * /*res*/,
               int32_t /*x*/,
               int32_t /*y*/,
               int32_t /*w*/,
               int32_t /*h*/) {}

void regionSubtract(struct wl_client * /*client*/,
                    struct wl_resource * /*res*/,
                    int32_t /*x*/,
                    int32_t /*y*/,
                    int32_t /*w*/,
                    int32_t /*h*/) {}

const struct wl_region_interface kRegionIface = {
    regionDestroy,
    regionAdd,
    regionSubtract,
};

void compositorCreateSurface(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *sres = wl_resource_create(
        client, &wl_surface_interface, wl_resource_get_version(res), id);
    if (!sres) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *st = new SurfaceState();
    st->res = sres;
    wl_resource_set_implementation(sres, &surfaceIface(), st, surfaceDestroyRes);
    if (!g_mainSurface) {
        g_mainSurface = sres;
    }
}

void compositorCreateRegion(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *rres = wl_resource_create(
        client, &wl_region_interface, wl_resource_get_version(res), id);
    if (!rres) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(rres, &kRegionIface, nullptr, nullptr);
}

const struct wl_compositor_interface kCompositorIface = {
    compositorCreateSurface,
    compositorCreateRegion,
};

void bindCompositor(struct wl_client *client, void * /*data*/, uint32_t version, uint32_t id) {
    uint32_t ver = std::min<uint32_t>(version, 4u);
    struct wl_resource *res = wl_resource_create(client, &wl_compositor_interface, ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kCompositorIface, nullptr, nullptr);
}

// wl_subcompositor / wl_subsurface (needed if GStreamer waylandsink binds subcompositor)
void subsurfaceDestroy(struct wl_client * /*client*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
void subsurfaceSetPos(struct wl_client * /*client*/,
                      struct wl_resource *res,
                      int32_t x,
                      int32_t y) {
    auto *st = static_cast<SurfaceState *>(wl_resource_get_user_data(res));
    if (st) {
        st->subX = x;
        st->subY = y;
    }
}
void subsurfacePlaceAbove(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*s*/) {}
void subsurfacePlaceBelow(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*s*/) {}
void subsurfaceSetSync(struct wl_client * /*c*/, struct wl_resource * /*r*/) {}
void subsurfaceSetDesync(struct wl_client * /*c*/, struct wl_resource * /*r*/) {}

const struct wl_subsurface_interface kSubsurfaceIface = {
    subsurfaceDestroy,
    subsurfaceSetPos,
    subsurfacePlaceAbove,
    subsurfacePlaceBelow,
    subsurfaceSetSync,
    subsurfaceSetDesync,
};

void subcompDestroy(struct wl_client * /*client*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}

void subcompGetSubsurface(struct wl_client *client,
                          struct wl_resource *res,
                          uint32_t id,
                          struct wl_resource *surface,
                          struct wl_resource * /*parent*/) {
    auto *st = surface ? static_cast<SurfaceState *>(wl_resource_get_user_data(surface)) : nullptr;
    if (st) st->isSubsurface = true;
    struct wl_resource *subRes = wl_resource_create(
        client, &wl_subsurface_interface, wl_resource_get_version(res), id);
    if (!subRes) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(subRes, &kSubsurfaceIface, st, nullptr);
}

const struct wl_subcompositor_interface kSubcompositorIface = {
    subcompDestroy,
    subcompGetSubsurface,
};

void bindSubcompositor(struct wl_client *client, void * /*data*/, uint32_t version, uint32_t id) {
    uint32_t ver = std::min<uint32_t>(version, 1u);
    struct wl_resource *res = wl_resource_create(client, &wl_subcompositor_interface, ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kSubcompositorIface, nullptr, nullptr);
}

// wl_shell / wl_shell_surface
void shellSurfPong(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*serial*/) {}
void shellSurfMove(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*s*/, uint32_t /*serial*/) {}
void shellSurfResize(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*s*/, uint32_t /*serial*/, uint32_t /*edges*/) {}
void shellSurfSetToplevel(struct wl_client * /*c*/, struct wl_resource *r) {
    wl_shell_surface_send_configure(r, 0, g_surfaceW, g_surfaceH);
}
void shellSurfSetTransient(struct wl_client * /*c*/, struct wl_resource *r, struct wl_resource * /*p*/, int32_t /*x*/, int32_t /*y*/, uint32_t /*f*/) {
    wl_shell_surface_send_configure(r, 0, g_surfaceW, g_surfaceH);
}
void shellSurfSetFullscreen(struct wl_client * /*c*/, struct wl_resource *r, uint32_t /*method*/, uint32_t /*fr*/, struct wl_resource * /*out*/) {
    wl_shell_surface_send_configure(r, 0, g_surfaceW, g_surfaceH);
}
void shellSurfSetPopup(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*s*/, uint32_t /*ser*/, struct wl_resource * /*p*/, int32_t /*x*/, int32_t /*y*/, uint32_t /*f*/) {}
void shellSurfSetMaximized(struct wl_client * /*c*/, struct wl_resource *r, struct wl_resource * /*out*/) {
    wl_shell_surface_send_configure(r, 0, g_surfaceW, g_surfaceH);
}
void shellSurfSetTitle(struct wl_client * /*c*/, struct wl_resource * /*r*/, const char * /*title*/) {}
void shellSurfSetClass(struct wl_client * /*c*/, struct wl_resource * /*r*/, const char * /*cls*/) {}

const struct wl_shell_surface_interface kShellSurfaceIface = {
    shellSurfPong,
    shellSurfMove,
    shellSurfResize,
    shellSurfSetToplevel,
    shellSurfSetTransient,
    shellSurfSetFullscreen,
    shellSurfSetPopup,
    shellSurfSetMaximized,
    shellSurfSetTitle,
    shellSurfSetClass,
};

void shellGetShellSurface(struct wl_client *client,
                          struct wl_resource *res,
                          uint32_t id,
                          struct wl_resource *surface) {
    if (surface) {
        g_mainSurface = surface;
    }
    struct wl_resource *ss = wl_resource_create(
        client, &wl_shell_surface_interface, wl_resource_get_version(res), id);
    if (!ss) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(ss, &kShellSurfaceIface, surface, nullptr);
    wl_shell_surface_send_configure(ss, 0, g_surfaceW, g_surfaceH);
}

const struct wl_shell_interface kShellIface = {
    shellGetShellSurface,
};

void bindShell(struct wl_client *client, void * /*data*/, uint32_t version, uint32_t id) {
    uint32_t ver = std::min<uint32_t>(version, 1u);
    struct wl_resource *res = wl_resource_create(client, &wl_shell_interface, ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kShellIface, nullptr, nullptr);
}

// xdg_wm_base / xdg_surface / xdg_toplevel / xdg_popup / xdg_positioner
struct XdgSurfaceState {
    struct wl_resource *wlSurf = nullptr;
    struct wl_resource *xdgSurf = nullptr;
    struct wl_resource *xdgToplevel = nullptr;
    bool maximized = false;
    bool fullscreen = false;
};

void sendXdgToplevelConfigure(XdgSurfaceState *xst) {
    if (!xst || !xst->xdgSurf || !xst->xdgToplevel || !g_wlDisplay) return;
    struct wl_array states;
    wl_array_init(&states);
    if (xst->maximized) {
        if (auto *s = static_cast<uint32_t *>(wl_array_add(&states, sizeof(uint32_t)))) {
            *s = XDG_TOPLEVEL_STATE_MAXIMIZED;
        }
    }
    if (xst->fullscreen) {
        if (auto *s = static_cast<uint32_t *>(wl_array_add(&states, sizeof(uint32_t)))) {
            *s = XDG_TOPLEVEL_STATE_FULLSCREEN;
        }
    }
    if (auto *s = static_cast<uint32_t *>(wl_array_add(&states, sizeof(uint32_t)))) {
        *s = XDG_TOPLEVEL_STATE_ACTIVATED;
    }
    xdg_toplevel_send_configure(xst->xdgToplevel, g_surfaceW, g_surfaceH, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(xst->xdgSurf, wl_display_next_serial(g_wlDisplay));
}

void xdgPosDestroy(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
void xdgPosSetSize(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*w*/, int32_t /*h*/) {}
void xdgPosSetAnchorRect(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*x*/, int32_t /*y*/, int32_t /*w*/, int32_t /*h*/) {}
void xdgPosSetAnchor(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*a*/) {}
void xdgPosSetGravity(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*g*/) {}
void xdgPosSetConstraintAdj(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*ca*/) {}
void xdgPosSetOffset(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*x*/, int32_t /*y*/) {}
void xdgPosSetReactive(struct wl_client * /*c*/, struct wl_resource * /*r*/) {}
void xdgPosSetParentSize(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*w*/, int32_t /*h*/) {}
void xdgPosSetParentConfigure(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*serial*/) {}

const struct xdg_positioner_interface kXdgPositionerIface = {
    xdgPosDestroy,
    xdgPosSetSize,
    xdgPosSetAnchorRect,
    xdgPosSetAnchor,
    xdgPosSetGravity,
    xdgPosSetConstraintAdj,
    xdgPosSetOffset,
    xdgPosSetReactive,
    xdgPosSetParentSize,
    xdgPosSetParentConfigure,
};

void xdgToplevelDestroyRes(struct wl_resource *res) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst && xst->xdgToplevel == res) {
        xst->xdgToplevel = nullptr;
    }
}
void xdgToplevelDestroy(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
void xdgToplevelSetParent(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*p*/) {}
void xdgToplevelSetTitle(struct wl_client * /*c*/, struct wl_resource * /*r*/, const char * /*title*/) {}
void xdgToplevelSetAppId(struct wl_client * /*c*/, struct wl_resource * /*r*/, const char * /*app_id*/) {}
void xdgToplevelShowWindowMenu(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*seat*/, uint32_t /*serial*/, int32_t /*x*/, int32_t /*y*/) {}
void xdgToplevelMove(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*seat*/, uint32_t /*serial*/) {}
void xdgToplevelResize(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*seat*/, uint32_t /*serial*/, uint32_t /*edges*/) {}
void xdgToplevelSetMaxSize(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*w*/, int32_t /*h*/) {}
void xdgToplevelSetMinSize(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*w*/, int32_t /*h*/) {}
void xdgToplevelSetMaximized(struct wl_client * /*c*/, struct wl_resource *res) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst) {
        xst->maximized = true;
        sendXdgToplevelConfigure(xst);
    }
}
void xdgToplevelUnsetMaximized(struct wl_client * /*c*/, struct wl_resource *res) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst) {
        xst->maximized = false;
        sendXdgToplevelConfigure(xst);
    }
}
void xdgToplevelSetFullscreen(struct wl_client * /*c*/, struct wl_resource *res, struct wl_resource * /*output*/) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst) {
        xst->fullscreen = true;
        sendXdgToplevelConfigure(xst);
    }
}
void xdgToplevelUnsetFullscreen(struct wl_client * /*c*/, struct wl_resource *res) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst) {
        xst->fullscreen = false;
        sendXdgToplevelConfigure(xst);
    }
}
void xdgToplevelSetMinimized(struct wl_client * /*c*/, struct wl_resource * /*r*/) {}

const struct xdg_toplevel_interface kXdgToplevelIface = {
    xdgToplevelDestroy,
    xdgToplevelSetParent,
    xdgToplevelSetTitle,
    xdgToplevelSetAppId,
    xdgToplevelShowWindowMenu,
    xdgToplevelMove,
    xdgToplevelResize,
    xdgToplevelSetMaxSize,
    xdgToplevelSetMinSize,
    xdgToplevelSetMaximized,
    xdgToplevelUnsetMaximized,
    xdgToplevelSetFullscreen,
    xdgToplevelUnsetFullscreen,
    xdgToplevelSetMinimized,
};

void xdgPopupDestroy(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
void xdgPopupGrab(struct wl_client * /*c*/, struct wl_resource * /*r*/, struct wl_resource * /*seat*/, uint32_t /*serial*/) {}
void xdgPopupReposition(struct wl_client * /*c*/, struct wl_resource *res, struct wl_resource * /*pos*/, uint32_t token) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    xdg_popup_send_repositioned(res, token);
    xdg_popup_send_configure(res, 0, 0, g_surfaceW, g_surfaceH);
    if (xst && xst->xdgSurf && g_wlDisplay) {
        xdg_surface_send_configure(xst->xdgSurf, wl_display_next_serial(g_wlDisplay));
    }
}

const struct xdg_popup_interface kXdgPopupIface = {
    xdgPopupDestroy,
    xdgPopupGrab,
    xdgPopupReposition,
};

void xdgSurfaceDestroyRes(struct wl_resource *res) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    delete xst;
}
void xdgSurfaceDestroy(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
void xdgSurfaceGetToplevel(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst && xst->wlSurf) {
        g_mainSurface = xst->wlSurf;
    }
    struct wl_resource *tr = wl_resource_create(
        client, &xdg_toplevel_interface, wl_resource_get_version(res), id);
    if (!tr) {
        wl_client_post_no_memory(client);
        return;
    }
    if (xst) {
        xst->xdgToplevel = tr;
    }
    wl_resource_set_implementation(tr, &kXdgToplevelIface, xst, xdgToplevelDestroyRes);
    sendXdgToplevelConfigure(xst);
}
void xdgSurfaceGetPopup(struct wl_client *client,
                        struct wl_resource *res,
                        uint32_t id,
                        struct wl_resource * /*parent*/,
                        struct wl_resource * /*positioner*/) {
    auto *xst = static_cast<XdgSurfaceState *>(wl_resource_get_user_data(res));
    if (xst && xst->wlSurf && !g_mainSurface) {
        g_mainSurface = xst->wlSurf;
    }
    struct wl_resource *pr = wl_resource_create(
        client, &xdg_popup_interface, wl_resource_get_version(res), id);
    if (!pr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(pr, &kXdgPopupIface, xst, nullptr);
    xdg_popup_send_configure(pr, 0, 0, g_surfaceW, g_surfaceH);
    if (g_wlDisplay) {
        xdg_surface_send_configure(res, wl_display_next_serial(g_wlDisplay));
    }
}
void xdgSurfaceSetWindowGeom(struct wl_client * /*c*/, struct wl_resource * /*r*/, int32_t /*x*/, int32_t /*y*/, int32_t /*w*/, int32_t /*h*/) {}
void xdgSurfaceAckConfigure(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*serial*/) {}

const struct xdg_surface_interface kXdgSurfaceIface = {
    xdgSurfaceDestroy,
    xdgSurfaceGetToplevel,
    xdgSurfaceGetPopup,
    xdgSurfaceSetWindowGeom,
    xdgSurfaceAckConfigure,
};

void xdgWmDestroy(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
void xdgWmCreatePositioner(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *pr = wl_resource_create(
        client, &xdg_positioner_interface, wl_resource_get_version(res), id);
    if (!pr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(pr, &kXdgPositionerIface, nullptr, nullptr);
}
void xdgWmGetXdgSurface(struct wl_client *client,
                        struct wl_resource *res,
                        uint32_t id,
                        struct wl_resource *surface) {
    if (surface && !g_mainSurface) {
        g_mainSurface = surface;
    }
    struct wl_resource *xs = wl_resource_create(
        client, &xdg_surface_interface, wl_resource_get_version(res), id);
    if (!xs) {
        wl_client_post_no_memory(client);
        return;
    }
    auto *xst = new XdgSurfaceState();
    xst->wlSurf = surface;
    xst->xdgSurf = xs;
    wl_resource_set_implementation(xs, &kXdgSurfaceIface, xst, xdgSurfaceDestroyRes);
}
void xdgWmPong(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*serial*/) {}

const struct xdg_wm_base_interface kXdgWmBaseIface = {
    xdgWmDestroy,
    xdgWmCreatePositioner,
    xdgWmGetXdgSurface,
    xdgWmPong,
};

void bindXdgWmBase(struct wl_client *client, void * /*data*/, uint32_t version, uint32_t id) {
    uint32_t ver = std::min<uint32_t>(version, 3u);
    struct wl_resource *res = wl_resource_create(client, &xdg_wm_base_interface, ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kXdgWmBaseIface, nullptr, nullptr);
}

// wl_output
void outputRelease(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
const struct wl_output_interface kOutputIface = {
    outputRelease,
};
void bindOutput(struct wl_client *client, void * /*data*/, uint32_t version, uint32_t id) {
    uint32_t ver = std::min<uint32_t>(version, 3u);
    struct wl_resource *res = wl_resource_create(client, &wl_output_interface, ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kOutputIface, nullptr, nullptr);
    wl_output_send_geometry(res, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN,
                            "OpenFalcon", "VirtualOutput", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(res, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        g_surfaceW, g_surfaceH, 60000);
    if (ver >= 2) {
        wl_output_send_scale(res, 1);
        wl_output_send_done(res);
    }
}

// wl_seat / wl_touch
void touchDestroyRes(struct wl_resource *res) {
    for (size_t i = 0; i < g_touchResourceCount; ++i) {
        if (g_touchResources[i] == res) {
            for (size_t j = i + 1; j < g_touchResourceCount; ++j) {
                g_touchResources[j - 1] = g_touchResources[j];
            }
            g_touchResources[--g_touchResourceCount] = nullptr;
            break;
        }
    }
}

void touchRelease(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}

const struct wl_touch_interface kTouchIface = {
    touchRelease,
};

void pointerSetCursor(struct wl_client * /*c*/, struct wl_resource * /*r*/, uint32_t /*s*/, struct wl_resource * /*surf*/, int32_t /*hx*/, int32_t /*hy*/) {}
void pointerRelease(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
const struct wl_pointer_interface kPointerIface = {
    pointerSetCursor,
    pointerRelease,
};

void keyboardRelease(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}
const struct wl_keyboard_interface kKeyboardIface = {
    keyboardRelease,
};

void seatGetPointer(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *pr = wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(res), id);
    if (!pr) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(pr, &kPointerIface, nullptr, nullptr);
}

void seatGetKeyboard(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *kr = wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(res), id);
    if (!kr) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(kr, &kKeyboardIface, nullptr, nullptr);
}

void seatGetTouch(struct wl_client *client, struct wl_resource *res, uint32_t id) {
    struct wl_resource *tr = wl_resource_create(client, &wl_touch_interface, wl_resource_get_version(res), id);
    if (!tr) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(tr, &kTouchIface, nullptr, touchDestroyRes);
    if (g_touchResourceCount < kMaxTouchResources) {
        g_touchResources[g_touchResourceCount++] = tr;
    }
}

void seatRelease(struct wl_client * /*c*/, struct wl_resource *res) {
    wl_resource_destroy(res);
}

const struct wl_seat_interface &seatIface() {
    static const struct wl_seat_interface s = []() {
        struct wl_seat_interface iface{};
        iface.get_pointer = seatGetPointer;
        iface.get_keyboard = seatGetKeyboard;
        iface.get_touch = seatGetTouch;
        iface.release = seatRelease;
        return iface;
    }();
    return s;
}

void bindSeat(struct wl_client *client, void * /*data*/, uint32_t version, uint32_t id) {
    uint32_t ver = std::min<uint32_t>(version, 3u);
    struct wl_resource *res = wl_resource_create(client, &wl_seat_interface, ver, id);
    if (!res) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &seatIface(), nullptr, nullptr);
    wl_seat_send_capabilities(res, WL_SEAT_CAPABILITY_TOUCH);
}

void emitTouchEventToWayland(uint32_t phase, float lx, float ly, int64_t tsMs) {
    if (!g_wlDisplay || !g_mainSurface || g_touchResourceCount == 0) return;
    const wl_fixed_t wx = wl_fixed_from_double(static_cast<double>(lx) + static_cast<double>(g_xOffset));
    const wl_fixed_t wy = wl_fixed_from_double(static_cast<double>(ly) + static_cast<double>(g_yOffset));
    const uint32_t t32 = static_cast<uint32_t>(tsMs > 0 ? tsMs : monotonicMs32());

    for (size_t i = 0; i < g_touchResourceCount; ++i) {
        struct wl_resource *tr = g_touchResources[i];
        if (!tr) continue;
        if (phase == 0) {
            const uint32_t serial = wl_display_next_serial(g_wlDisplay);
            wl_touch_send_down(tr, serial, t32, g_mainSurface, 0, wx, wy);
            wl_touch_send_frame(tr);
            g_touchActive = true;
        } else if (phase == 1) {
            wl_touch_send_motion(tr, t32, 0, wx, wy);
            wl_touch_send_frame(tr);
        } else if (phase == 2) {
            const uint32_t serial = wl_display_next_serial(g_wlDisplay);
            wl_touch_send_up(tr, serial, t32, 0);
            wl_touch_send_frame(tr);
            g_touchActive = false;
        } else if (phase == 3) {
            wl_touch_send_cancel(tr);
            g_touchActive = false;
        }
    }
    wl_display_flush_clients(g_wlDisplay);
}

void emitSyntheticBackSwipeToWayland() {
    if (!g_wlDisplay || !g_mainSurface || g_touchResourceCount == 0) return;
    const float midY = (g_hdr && g_hdr->height > 0) ? (static_cast<float>(g_hdr->height) * 0.5f) : 133.0f;
    const int64_t t0 = monotonicMs32();
    emitTouchEventToWayland(0, 6.0f, midY, t0);
    emitTouchEventToWayland(1, 30.0f, midY, t0 + 12);
    emitTouchEventToWayland(1, 72.0f, midY, t0 + 24);
    emitTouchEventToWayland(2, 72.0f, midY, t0 + 36);
}
#endif // OF_SIDECAR_HAS_WAYLAND

// --- Direct fbdev / DRM + evdev Headless Sidecar Backends (e.g. X5 CV1826, X7P RK3562) ---

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, __u32)
#endif

void presentRotatedOrLinearBufferToHostShm(const uint8_t *srcBase,
                                           uint32_t physW,
                                           uint32_t physH,
                                           uint32_t lineLen,
                                           bool is16bppRgb565) {
    if (!g_shmMap || !g_hdr || !srcBase || lineLen < 2 || physW == 0 || physH == 0) return;

    const int lw = static_cast<int>(g_hdr->width);
    const int lh = static_cast<int>(g_hdr->height);
    const int dstStride32 = static_cast<int>(g_hdr->stride / 4);
    if (lw <= 0 || lh <= 0 || dstStride32 < lw) return;

    auto &comp = sidecarComp();
    std::lock_guard<std::mutex> lk(comp.mu);
    comp.uiW = lw;
    comp.uiH = lh;
    comp.uiHasAlphaCutout = false;
    comp.uiBuf.resize(static_cast<size_t>(lw) * static_cast<size_t>(lh));
    uint32_t *dst32 = comp.uiBuf.data();
    const int rot = ((g_fbRotation % 360) + 360) % 360;

    auto rgb565ToXrgb8888 = [](uint16_t p) -> uint32_t {
        uint32_t r = ((p >> 11) & 0x1Fu);
        uint32_t g = ((p >> 5) & 0x3Fu);
        uint32_t b = (p & 0x1Fu);
        r = (r << 3) | (r >> 2);
        g = (g << 2) | (g >> 4);
        b = (b << 3) | (b >> 2);
        return 0xFF000000u | (r << 16) | (g << 8) | b;
    };

    const bool swapped = (rot == 90 || rot == 270);
    const int spanAlongW = static_cast<int>(swapped ? physH : physW);
    const int spanAlongH = static_cast<int>(swapped ? physW : physH);
    const int offX = (g_xOffset > 0 && spanAlongW >= lw + g_xOffset) ? g_xOffset : 0;
    const int offY = (g_yOffset > 0 && spanAlongH >= lh + g_yOffset) ? g_yOffset : 0;

    if (is16bppRgb565) {
        const uint16_t *src16 = reinterpret_cast<const uint16_t *>(srcBase);
        const int srcStride16 = static_cast<int>(lineLen / 2);
        if (rot == 270 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(src16[static_cast<size_t>(offX + lw - 1 - lx) * static_cast<size_t>(srcStride16) + (offY + ly)]);
                }
            }
        } else if (rot == 90 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(src16[static_cast<size_t>(offX + lx) * static_cast<size_t>(srcStride16) + (offY + lh - 1 - ly)]);
                }
            }
        } else if (rot == 180 && static_cast<int>(physW) >= offX + lw && static_cast<int>(physH) >= offY + lh) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint16_t *srow = src16 + static_cast<size_t>(offY + lh - 1 - ly) * static_cast<size_t>(srcStride16);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(srow[offX + lw - 1 - lx]);
                }
            }
        } else {
            const int availW = std::max(0, static_cast<int>(physW) - offX);
            const int availH = std::max(0, static_cast<int>(physH) - offY);
            const int copyW = std::min<int>(lw, availW);
            const int copyH = std::min<int>(lh, availH);
            for (int ly = 0; ly < copyH; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint16_t *srow = src16 + static_cast<size_t>(offY + ly) * static_cast<size_t>(srcStride16) + offX;
                for (int lx = 0; lx < copyW; ++lx) {
                    drow[lx] = rgb565ToXrgb8888(srow[lx]);
                }
                for (int lx = copyW; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
            for (int ly = copyH; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
        }
    } else {
        const uint32_t *src32 = reinterpret_cast<const uint32_t *>(srcBase);
        const int vfbStride32 = static_cast<int>(lineLen / 4);
        if (rot == 270 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = src32[static_cast<size_t>(offX + lw - 1 - lx) * static_cast<size_t>(vfbStride32) + (offY + ly)] | 0xFF000000u;
                }
            }
        } else if (rot == 90 && static_cast<int>(physW) >= offY + lh && static_cast<int>(physH) >= offX + lw) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = src32[static_cast<size_t>(offX + lx) * static_cast<size_t>(vfbStride32) + (offY + lh - 1 - ly)] | 0xFF000000u;
                }
            }
        } else if (rot == 180 && static_cast<int>(physW) >= offX + lw && static_cast<int>(physH) >= offY + lh) {
            for (int ly = 0; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint32_t *srow = src32 + static_cast<size_t>(offY + lh - 1 - ly) * static_cast<size_t>(vfbStride32);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = srow[offX + lw - 1 - lx] | 0xFF000000u;
                }
            }
        } else {
            const int availW = std::max(0, static_cast<int>(physW) - offX);
            const int availH = std::max(0, static_cast<int>(physH) - offY);
            const int copyW = std::min<int>(lw, availW);
            const int copyH = std::min<int>(lh, availH);
            for (int ly = 0; ly < copyH; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                const uint32_t *srow = src32 + static_cast<size_t>(offY + ly) * static_cast<size_t>(vfbStride32) + offX;
                for (int lx = 0; lx < copyW; ++lx) {
                    drow[lx] = srow[lx] | 0xFF000000u;
                }
                for (int lx = copyW; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
            for (int ly = copyH; ly < lh; ++ly) {
                uint32_t *drow = dst32 + static_cast<size_t>(ly) * static_cast<size_t>(lw);
                for (int lx = 0; lx < lw; ++lx) {
                    drow[lx] = 0xFF000000u;
                }
            }
        }
    }

    compositeAndPresentLocked(comp, true);
    g_vfbPresentedSeq.fetch_add(1u, std::memory_order_release);
}

void presentVirtualFbToHostShm() {
    if (!g_shmMap || !g_hdr || !g_vfbMap || g_vfbSize == 0) return;

    uint32_t physW = g_vfbVar.xres;
    uint32_t physH = g_vfbVar.yres;
    uint32_t lineLen = g_vfbFix.line_length;
    uint32_t yOff = g_vfbVar.yoffset;
    if (lineLen < 4 || physW == 0 || physH == 0) return;
    if (static_cast<size_t>(yOff + physH) * static_cast<size_t>(lineLen) > g_vfbSize) {
        yOff = 0;
    }

    const uint8_t *srcBase = g_vfbMap + static_cast<size_t>(yOff) * static_cast<size_t>(lineLen);
    presentRotatedOrLinearBufferToHostShm(srcBase, physW, physH, lineLen, g_vfbVar.bits_per_pixel == 16);
}

void presentVirtualDrmFbToHostShm(uint32_t fbId) {
    if (fbId == 0) return;
    g_vdrmLatestFbId.store(fbId, std::memory_order_release);
    if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
        g_hdr && __atomic_load_n(&g_hdr->bootDone, __ATOMIC_ACQUIRE) != 0) {
        g_vdrmPendingWhileHidden.store(true, std::memory_order_release);
        if (__atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
            setSidecarChoreographerPaused(true);
        }
        return;
    }
    const uint8_t *srcMap = nullptr;
    uint32_t w = 0, h = 0, pitch = 0, fourcc = 0;
    uint64_t mapSize = 0;
    {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        auto fit = g_vdrmFbs.find(fbId);
        if (fit == g_vdrmFbs.end()) return;
        auto dit = g_vdrmDumbBufs.find(fit->second.handle);
        if (dit == g_vdrmDumbBufs.end() || !dit->second.map) return;
        g_vdrmCurrentFbId = fbId;
        srcMap = dit->second.map;
        mapSize = dit->second.size;
        w = fit->second.width ? fit->second.width : dit->second.width;
        h = fit->second.height ? fit->second.height : dit->second.height;
        pitch = fit->second.pitch ? fit->second.pitch : dit->second.pitch;
        fourcc = fit->second.fourcc;
    }
    if (!srcMap || w == 0 || h == 0 || pitch == 0) return;
    if (static_cast<uint64_t>(pitch) * static_cast<uint64_t>(h) > mapSize) return;
    const bool is16 = (fourcc == 0x36314752u); // RG16 / RGB565
    presentRotatedOrLinearBufferToHostShm(srcMap, w, h, pitch, is16);
    if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
        setSidecarChoreographerPaused(true);
    }
}

bool isVirtualFbPath(const char *path) {
    if (!path || !path[0]) return false;
    return std::strcmp(path, "/dev/fb0") == 0 || std::strcmp(path, "/dev/graphics/fb0") == 0;
}

bool isVirtualDrmPath(const char *path) {
    if (!path || !path[0]) return false;
    if (std::strcmp(path, g_drmDevPath) == 0) return true;
    if (g_drmRealPath[0] && std::strcmp(path, g_drmRealPath) == 0) return true;
    char resolved[PATH_MAX] = {};
    if (::realpath(path, resolved)) {
        if (std::strcmp(resolved, g_drmDevPath) == 0) return true;
        if (g_drmRealPath[0] && std::strcmp(resolved, g_drmRealPath) == 0) return true;
    }
    return false;
}

bool isVirtualDrmFd(int fd) {
    if (fd < 0) return false;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    return g_vdrmFds.count(fd) > 0;
}

void registerVirtualDrmAlloc(void *p) {
    if (!p) return;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    g_virtualDrmAllocs.insert(p);
}

bool takeVirtualDrmAlloc(void *p) {
    if (!p) return false;
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    return g_virtualDrmAllocs.erase(p) > 0;
}

void fillVirtualModeInfo(OfDrmModeInfo &m) {
    std::memset(&m, 0, sizeof(m));
    const uint16_t w = static_cast<uint16_t>(g_vdrmPhysW);
    const uint16_t h = static_cast<uint16_t>(g_vdrmPhysH);
    m.clock = 18000;
    m.hdisplay = w;
    m.hsync_start = static_cast<uint16_t>(w + 10);
    m.hsync_end = static_cast<uint16_t>(w + 20);
    m.htotal = static_cast<uint16_t>(w + 40);
    m.vdisplay = h;
    m.vsync_start = static_cast<uint16_t>(h + 4);
    m.vsync_end = static_cast<uint16_t>(h + 8);
    m.vtotal = static_cast<uint16_t>(h + 16);
    m.vrefresh = 60;
    m.flags = 0;
    m.type = 0x48; // DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED
    std::snprintf(m.name, sizeof(m.name), "%ux%u", g_vdrmPhysW, g_vdrmPhysH);
}

int handleVirtualDrmIoctl(unsigned long request, void *argPtr) {
    const unsigned long req32 = request & 0xFFFFFFFFUL;
    const unsigned long cmdVersion = static_cast<unsigned long>(DRM_IOWR(0x00, OfDrmVersion)) & 0xFFFFFFFFUL;
    const unsigned long cmdGetUnique = static_cast<unsigned long>(DRM_IOWR(0x01, OfDrmUnique)) & 0xFFFFFFFFUL;
    const unsigned long cmdGemClose = static_cast<unsigned long>(DRM_IOW(0x09, OfDrmGemClose)) & 0xFFFFFFFFUL;
    const unsigned long cmdGetCap = static_cast<unsigned long>(DRM_IOWR(0x0C, OfDrmGetCap)) & 0xFFFFFFFFUL;
    const unsigned long cmdSetClientCap = static_cast<unsigned long>(DRM_IOW(0x0D, OfDrmSetClientCap)) & 0xFFFFFFFFUL;
    const unsigned long cmdCreateDumb = static_cast<unsigned long>(DRM_IOWR(0xB2, OfDrmModeCreateDumb)) & 0xFFFFFFFFUL;
    const unsigned long cmdMapDumb = static_cast<unsigned long>(DRM_IOWR(0xB3, OfDrmModeMapDumb)) & 0xFFFFFFFFUL;
    const unsigned long cmdDestroyDumb = static_cast<unsigned long>(DRM_IOWR(0xB4, OfDrmModeDestroyDumb)) & 0xFFFFFFFFUL;

    auto copyDrmField = [](char *dst, size_t &dstLen, const char *src) {
        const size_t slen = std::strlen(src);
        if (dst && dstLen > 0) {
            const size_t n = std::min(dstLen, slen);
            if (n > 0) std::memcpy(dst, src, n);
            if (dstLen > n) dst[n] = '\0';
        }
        dstLen = slen;
    };

    if (req32 == cmdVersion && argPtr) {
        auto *v = static_cast<OfDrmVersion *>(argPtr);
        v->version_major = 1;
        v->version_minor = 0;
        v->version_patchlevel = 0;
        copyDrmField(v->name, v->name_len, "rockchip");
        copyDrmField(v->date, v->date_len, "20140818");
        copyDrmField(v->desc, v->desc_len, "OpenFalcon Virtual Rockchip DRM");
        return 0;
    }
    if (req32 == cmdGetUnique && argPtr) {
        auto *u = static_cast<OfDrmUnique *>(argPtr);
        copyDrmField(u->unique, u->unique_len, "platform:display-subsystem");
        return 0;
    }
    if (req32 == cmdGemClose) {
        return 0;
    }

    if (req32 == cmdGetCap && argPtr) {
        auto *cap = static_cast<OfDrmGetCap *>(argPtr);
        cap->value = 1;
        return 0;
    }
    if (req32 == cmdSetClientCap) {
        return 0;
    }
    if (req32 == cmdCreateDumb && argPtr && g_vdrmMemfd >= 0) {
        auto *cd = static_cast<OfDrmModeCreateDumb *>(argPtr);
        const uint32_t bpp = cd->bpp ? cd->bpp : 32u;
        const uint32_t bytesPerPx = (bpp + 7u) / 8u;
        const uint32_t pitch = cd->width * bytesPerPx;
        const uint64_t rawSize = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(cd->height);
        const uint64_t alignedSize = (rawSize + 4095ULL) & ~4095ULL;
        if (alignedSize == 0) {
            errno = EINVAL;
            return -1;
        }
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        const uint64_t offset = g_vdrmNextOffset;
        if (::ftruncate(g_vdrmMemfd, static_cast<off_t>(offset + alignedSize)) != 0) {
            return -1;
        }
        void *mapped = ::mmap(nullptr, static_cast<size_t>(alignedSize),
                              PROT_READ | PROT_WRITE, MAP_SHARED, g_vdrmMemfd,
                              static_cast<off_t>(offset));
        if (mapped == MAP_FAILED) {
            return -1;
        }
        std::memset(mapped, 0, static_cast<size_t>(alignedSize));
        const uint32_t handle = g_vdrmNextHandle++;
        g_vdrmNextOffset = offset + alignedSize;

        VirtualDrmDumbBuf db;
        db.handle = handle;
        db.width = cd->width;
        db.height = cd->height;
        db.bpp = bpp;
        db.pitch = pitch;
        db.offset = offset;
        db.size = alignedSize;
        db.map = static_cast<uint8_t *>(mapped);
        g_vdrmDumbBufs[handle] = db;

        cd->handle = handle;
        cd->pitch = pitch;
        cd->size = rawSize;
        return 0;
    }
    if (req32 == cmdMapDumb && argPtr) {
        auto *md = static_cast<OfDrmModeMapDumb *>(argPtr);
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        auto it = g_vdrmDumbBufs.find(md->handle);
        if (it == g_vdrmDumbBufs.end()) {
            errno = ENOENT;
            return -1;
        }
        md->pad = 0;
        md->offset = it->second.offset;
        return 0;
    }
    if (req32 == cmdDestroyDumb && argPtr) {
        auto *dd = static_cast<OfDrmModeDestroyDumb *>(argPtr);
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        auto it = g_vdrmDumbBufs.find(dd->handle);
        if (it != g_vdrmDumbBufs.end()) {
            if (it->second.map && it->second.size > 0) {
                ::munmap(it->second.map, static_cast<size_t>(it->second.size));
            }
            g_vdrmDumbBufs.erase(it);
        }
        return 0;
    }
    return 0;
}

bool isVirtualInputPath(const char *path) {
    if (!path || !path[0]) return false;
    return std::strncmp(path, "/dev/input/", 11) == 0 || std::strcmp(path, "/dev/input") == 0;
}

bool isTouchscreenPath(const char *path) {
    if (!path || !path[0]) return false;
    if (g_touchDevPath[0] && std::strcmp(path, g_touchDevPath) == 0) return true;
    if (g_touchRealPath[0] && std::strcmp(path, g_touchRealPath) == 0) return true;
    char resolved[PATH_MAX] = {};
    if (::realpath(path, resolved)) {
        if (g_touchRealPath[0] && std::strcmp(resolved, g_touchRealPath) == 0) return true;
        if (g_touchDevPath[0] && std::strcmp(resolved, g_touchDevPath) == 0) return true;
    }
    return std::strstr(path, "i2c-event") != nullptr ||
           std::strstr(path, "touch") != nullptr ||
           std::strstr(path, "sitronix") != nullptr ||
           std::strstr(path, "hyn_ts") != nullptr ||
           std::strstr(path, "axs_ts") != nullptr ||
           std::strstr(path, "ts_spi") != nullptr;
}

bool hasSecondaryVfbOpen() {
    std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
    return !g_secondaryVfbFds.empty();
}

uint64_t sampleVfbPageHash() {
    if (!g_vfbMap || g_vfbSize == 0 || g_vfbVar.yres == 0 || g_vfbFix.line_length < 4) return 0;
    uint32_t yOff = g_vfbVar.yoffset;
    if (static_cast<size_t>(yOff + g_vfbVar.yres) * static_cast<size_t>(g_vfbFix.line_length) > g_vfbSize) {
        yOff = 0;
    }
    const size_t base = static_cast<size_t>(yOff) * static_cast<size_t>(g_vfbFix.line_length);
    const size_t pageBytes = static_cast<size_t>(g_vfbVar.yres) * static_cast<size_t>(g_vfbFix.line_length);
    const size_t wordCount = std::min(pageBytes, g_vfbSize - base) / 4;
    if (wordCount == 0) return 0;
    const uint32_t *p = reinterpret_cast<const uint32_t *>(g_vfbMap + base);
    const size_t step = std::max<size_t>(1, wordCount / 96);
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0; i < wordCount; i += step) {
        h ^= p[i];
        h *= 0x100000001B3ULL;
    }
    return h;
}

void writeSecondaryEvdevTouch(uint32_t phase, float lx, float ly, int64_t tsMs) {
    std::vector<int> writeFds;
    {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        for (const auto &kv : g_virtualInputFds) {
            if (kv.second.isSecondaryTouch && kv.second.writeFd >= 0) {
                writeFds.push_back(kv.second.writeFd);
            }
        }
    }
    if (writeFds.empty()) return;

    const int lw = (g_hdr && g_hdr->width > 0) ? static_cast<int>(g_hdr->width) : 800;
    const int lh = (g_hdr && g_hdr->height > 0) ? static_cast<int>(g_hdr->height) : 254;
    const int tpDir = ((g_tpDirection % 360) + 360) % 360;
    int rx = 0;
    int ry = 0;
    if (tpDir == 270) {
        rx = g_tpXOffset + static_cast<int>(ly);
        ry = g_tpYOffset + std::max(0, (lw - 1) - static_cast<int>(lx));
    } else if (tpDir == 90) {
        rx = g_tpXOffset + std::max(0, (lh - 1) - static_cast<int>(ly));
        ry = g_tpYOffset + static_cast<int>(lx);
    } else if (tpDir == 180) {
        rx = g_tpXOffset + std::max(0, (lw - 1) - static_cast<int>(lx));
        ry = g_tpYOffset + std::max(0, (lh - 1) - static_cast<int>(ly));
    } else {
        rx = g_tpXOffset + static_cast<int>(lx);
        ry = g_tpYOffset + static_cast<int>(ly);
    }

    struct input_event evs[8]{};
    int cnt = 0;
    const int64_t effMs = (tsMs > 0) ? tsMs : monotonicMs64();
    auto pushEv = [&](uint16_t type, uint16_t code, int32_t val) {
        if (cnt >= 8) return;
        evs[cnt].time.tv_sec = static_cast<long>(effMs / 1000LL);
        evs[cnt].time.tv_usec = static_cast<long>((effMs % 1000LL) * 1000LL);
        evs[cnt].type = type;
        evs[cnt].code = code;
        evs[cnt].value = val;
        ++cnt;
    };

    pushEv(EV_ABS, ABS_MT_SLOT, 0);
    if (phase == 0 || phase == 1) {
        if (phase == 0) {
            pushEv(EV_ABS, ABS_MT_TRACKING_ID, 1);
            pushEv(EV_KEY, BTN_TOUCH, 1);
        }
        pushEv(EV_ABS, ABS_MT_POSITION_X, rx);
        pushEv(EV_ABS, ABS_MT_POSITION_Y, ry);
        pushEv(EV_ABS, ABS_X, rx);
        pushEv(EV_ABS, ABS_Y, ry);
    } else {
        pushEv(EV_ABS, ABS_MT_TRACKING_ID, -1);
        pushEv(EV_KEY, BTN_TOUCH, 0);
    }
    pushEv(EV_SYN, SYN_REPORT, 0);

    const size_t bytes = static_cast<size_t>(cnt) * sizeof(struct input_event);
    for (int wfd : writeFds) {
        (void)::write(wfd, evs, bytes);
    }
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
        alignas(16) uint8_t evBuf[96] = {};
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

        const auto mtype = static_cast<openfalcon::OfSubMsgType>(msg.type);
        switch (mtype) {
            case openfalcon::OfSubMsgType::TouchEvent:
                emitTouchEventToSidecar(msg.param0, msg.x, msg.y, msg.timestampMs);
                break;

            case openfalcon::OfSubMsgType::LaunchStockApp: {
                std::string targetApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                std::string targetPage(msg.text, strnlen(msg.text, sizeof(msg.text)));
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
                std::string jsonTxt(msg.text, strnlen(msg.text, sizeof(msg.text)));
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
                if (msg.param0 == 99u) {
                    std::string synText(msg.text, strnlen(msg.text, sizeof(msg.text)));
                    openfalcon::StockOcrVoiceBridge::instance().injectSyntheticOcrForTest(synText);
                } else {
                    openfalcon::StockOcrVoiceBridge::instance().controlVoice(
                        static_cast<openfalcon::StockVoiceAction>(msg.param0));
                }
                break;

            case openfalcon::OfSubMsgType::SetAudioRoute: {
                std::string btMac(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                std::string devName(msg.text, strnlen(msg.text, sizeof(msg.text)));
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

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
void *waylandServerThread(void * /*arg*/) {
    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        if (g_wlLoop && g_wlDisplay) {
            wl_event_loop_dispatch(g_wlLoop, 50);
            wl_display_flush_clients(g_wlDisplay);
        } else {
            ::usleep(20000);
        }
        openfalcon::StockOcrVoiceBridge::instance().tick(monotonicMs64());
    }
    return nullptr;
}
#endif

void *fbdevSidecarLoopThread(void * /*arg*/) {
    uint64_t lastHash = 0;
    bool hasHash = false;
    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        struct pollfd pfd{g_ipcFd, POLLIN, 0};
        int prc = ::poll(&pfd, 1, 30);
        if (prc > 0) {
            onHostIpcReadable(g_ipcFd, static_cast<uint32_t>(pfd.revents), nullptr);
        }
        openfalcon::StockOcrVoiceBridge::instance().tick(monotonicMs64());
        if (g_displayMode == SidecarDisplayMode::FbdevEvdev &&
            __atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) && hasSecondaryVfbOpen()) {
            uint64_t h = sampleVfbPageHash();
            if (!hasHash || h != lastHash) {
                lastHash = h;
                hasHash = true;
                presentVirtualFbToHostShm();
            }
        }
    }
    return nullptr;
}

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
        {
            std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
            for (auto &kv : g_virtualInputFds) {
                if (kv.second.writeFd >= 0) ::close(kv.second.writeFd);
            }
            g_virtualInputFds.clear();
            g_vfbFds.clear();
            g_secondaryVfbFds.clear();
            g_vdrmFds.clear();
            for (auto &kv : g_vdrmDumbBufs) {
                if (kv.second.map && kv.second.size > 0) {
                    ::munmap(kv.second.map, static_cast<size_t>(kv.second.size));
                }
            }
            g_vdrmDumbBufs.clear();
            g_vdrmFbs.clear();
        }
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

int openVirtualSidecarDevice(const char *pathname, int flags) {
    if (!pathname || !pathname[0] || !isSidecarOwner() || g_displayMode == SidecarDisplayMode::Wayland) return -2;
    if (g_displayMode == SidecarDisplayMode::DrmEvdev && isVirtualDrmPath(pathname) && g_vdrmMemfd >= 0) {
        int dupFd = ::fcntl(g_vdrmMemfd, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
        if (dupFd < 0) return -1;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        g_vdrmFds.insert(dupFd);
        return dupFd;
    }
    if (g_displayMode == SidecarDisplayMode::FbdevEvdev && isVirtualFbPath(pathname) && g_vfbMemfd >= 0) {
        int dupFd = ::fcntl(g_vfbMemfd, (flags & O_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
        if (dupFd < 0) return -1;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        if (g_primaryVfbFd < 0) {
            g_primaryVfbFd = dupFd;
        } else {
            g_secondaryVfbFds.insert(dupFd);
        }
        g_vfbFds.insert(dupFd);
        return dupFd;
    }
    if (isVirtualInputPath(pathname)) {
        if (std::strncmp(pathname, "/dev/input/mouse", 16) == 0) {
            errno = ENOENT;
            return -1;
        }
        int pfd[2] = {-1, -1};
        if (::pipe(pfd) != 0) {
            return -1;
        }
        if (flags & O_CLOEXEC) (void)::fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
        if (flags & O_NONBLOCK) (void)::fcntl(pfd[0], F_SETFL, O_NONBLOCK);
        (void)::fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(pfd[1], F_SETFL, O_NONBLOCK);

        const bool isTouch = isTouchscreenPath(pathname);
        VirtualInputFdInfo info;
        info.writeFd = pfd[1];
        info.isTouch = isTouch;
        {
            std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
            if (isTouch) {
                info.isSecondaryTouch = g_primaryTouchSeen;
                g_primaryTouchSeen = true;
            }
            g_virtualInputFds[pfd[0]] = info;
        }
        return pfd[0];
    }
    return -2;
}

// --- Zero-Link-Dependency QuickJS Polyfills for Older Stock libfalcon.so ('fs'/'path'/'storage'/'util') ---

struct SidecarQjsApi {
    using RegisterCModFn = void (*)(const char *, JSModuleDef *(*)(JSContext *, const char *));
    using NewCModFn = JSModuleDef *(*)(JSContext *, const char *, int (*)(JSContext *, JSModuleDef *));
    using AddModExpFn = int (*)(JSContext *, JSModuleDef *, const char *);
    using SetModExpFn = int (*)(JSContext *, JSModuleDef *, const char *, JSValue);
    using NewObjFn = JSValue (*)(JSContext *);
    using NewArrFn = JSValue (*)(JSContext *);
    using NewStrLenFn = JSValue (*)(JSContext *, const char *, size_t);
    using NewCFunc2Fn = JSValue (*)(JSContext *, JSCFunction *, const char *, int, JSCFunctionEnum, int);
    using FreeValFn = void (*)(JSContext *, JSValue);
    using GetGlobalFn = JSValue (*)(JSContext *);
    using GetPropStrFn = JSValue (*)(JSContext *, JSValueConst, const char *);
    using SetPropStrFn = int (*)(JSContext *, JSValueConst, const char *, JSValue);
    using DefPropStrFn = int (*)(JSContext *, JSValueConst, const char *, JSValue, int);
    using SetPropU32Fn = int (*)(JSContext *, JSValueConst, uint32_t, JSValue);
    using ToCStrLen2Fn = const char *(*)(JSContext *, size_t *, JSValueConst, JS_BOOL);
    using FreeCStrFn = void (*)(JSContext *, const char *);
    using ToBoolFn = int (*)(JSContext *, JSValueConst);
    using ToInt32Fn = int (*)(JSContext *, int32_t *, JSValueConst);
    using ToInt64Fn = int (*)(JSContext *, int64_t *, JSValueConst);
    using IsFnFn = JS_BOOL (*)(JSContext *, JSValueConst);
    using NewAbCopyFn = JSValue (*)(JSContext *, const uint8_t *, size_t);
    using GetAbFn = uint8_t *(*)(JSContext *, size_t *, JSValueConst);
    using GetTaBufFn = JSValue (*)(JSContext *, JSValueConst, size_t *, size_t *, size_t *);
    using NewPromCapFn = JSValue (*)(JSContext *, JSValue *);
    using CallFn = JSValue (*)(JSContext *, JSValueConst, JSValueConst, int, JSValueConst *);
    using NewErrFn = JSValue (*)(JSContext *);
    using GetExcFn = JSValue (*)(JSContext *);
    using JsonStrFn = JSValue (*)(JSContext *, JSValueConst, JSValueConst, JSValueConst);
    using EvalFn = JSValue (*)(JSContext *, const char *, size_t, const char *, int);

    RegisterCModFn registerCModuleLoader = nullptr;
    NewCModFn newCModule = nullptr;
    AddModExpFn addModuleExport = nullptr;
    SetModExpFn setModuleExport = nullptr;
    NewObjFn newObject = nullptr;
    NewArrFn newArray = nullptr;
    NewStrLenFn newStringLen = nullptr;
    NewCFunc2Fn newCFunction2 = nullptr;
    FreeValFn freeValue = nullptr;
    GetGlobalFn getGlobalObject = nullptr;
    GetPropStrFn getPropertyStr = nullptr;
    SetPropStrFn setPropertyStr = nullptr;
    DefPropStrFn definePropertyValueStr = nullptr;
    SetPropU32Fn setPropertyUint32 = nullptr;
    ToCStrLen2Fn toCStringLen2 = nullptr;
    FreeCStrFn freeCString = nullptr;
    ToBoolFn toBool = nullptr;
    ToInt32Fn toInt32 = nullptr;
    ToInt64Fn toInt64 = nullptr;
    IsFnFn isFunction = nullptr;
    NewAbCopyFn newArrayBufferCopy = nullptr;
    GetAbFn getArrayBuffer = nullptr;
    GetTaBufFn getTypedArrayBuffer = nullptr;
    NewPromCapFn newPromiseCapability = nullptr;
    CallFn call = nullptr;
    NewErrFn newError = nullptr;
    GetExcFn getException = nullptr;
    JsonStrFn jsonStringify = nullptr;
    EvalFn eval = nullptr;

    void resolve() {
        registerCModuleLoader = reinterpret_cast<RegisterCModFn>(::dlsym(RTLD_DEFAULT, "registerCModuleLoader"));
        newCModule = reinterpret_cast<NewCModFn>(::dlsym(RTLD_DEFAULT, "JS_NewCModule"));
        addModuleExport = reinterpret_cast<AddModExpFn>(::dlsym(RTLD_DEFAULT, "JS_AddModuleExport"));
        setModuleExport = reinterpret_cast<SetModExpFn>(::dlsym(RTLD_DEFAULT, "JS_SetModuleExport"));
        newObject = reinterpret_cast<NewObjFn>(::dlsym(RTLD_DEFAULT, "JS_NewObject"));
        newArray = reinterpret_cast<NewArrFn>(::dlsym(RTLD_DEFAULT, "JS_NewArray"));
        newStringLen = reinterpret_cast<NewStrLenFn>(::dlsym(RTLD_DEFAULT, "JS_NewStringLen"));
        newCFunction2 = reinterpret_cast<NewCFunc2Fn>(::dlsym(RTLD_DEFAULT, "JS_NewCFunction2"));
        freeValue = reinterpret_cast<FreeValFn>(::dlsym(RTLD_DEFAULT, "__JS_FreeValue"));
        getGlobalObject = reinterpret_cast<GetGlobalFn>(::dlsym(RTLD_DEFAULT, "JS_GetGlobalObject"));
        getPropertyStr = reinterpret_cast<GetPropStrFn>(::dlsym(RTLD_DEFAULT, "JS_GetPropertyStr"));
        setPropertyStr = reinterpret_cast<SetPropStrFn>(::dlsym(RTLD_DEFAULT, "JS_SetPropertyStr"));
        definePropertyValueStr = reinterpret_cast<DefPropStrFn>(::dlsym(RTLD_DEFAULT, "JS_DefinePropertyValueStr"));
        setPropertyUint32 = reinterpret_cast<SetPropU32Fn>(::dlsym(RTLD_DEFAULT, "JS_SetPropertyUint32"));
        toCStringLen2 = reinterpret_cast<ToCStrLen2Fn>(::dlsym(RTLD_DEFAULT, "JS_ToCStringLen2"));
        freeCString = reinterpret_cast<FreeCStrFn>(::dlsym(RTLD_DEFAULT, "JS_FreeCString"));
        toBool = reinterpret_cast<ToBoolFn>(::dlsym(RTLD_DEFAULT, "JS_ToBool"));
        toInt32 = reinterpret_cast<ToInt32Fn>(::dlsym(RTLD_DEFAULT, "JS_ToInt32"));
        toInt64 = reinterpret_cast<ToInt64Fn>(::dlsym(RTLD_DEFAULT, "JS_ToInt64"));
        isFunction = reinterpret_cast<IsFnFn>(::dlsym(RTLD_DEFAULT, "JS_IsFunction"));
        newArrayBufferCopy = reinterpret_cast<NewAbCopyFn>(::dlsym(RTLD_DEFAULT, "JS_NewArrayBufferCopy"));
        getArrayBuffer = reinterpret_cast<GetAbFn>(::dlsym(RTLD_DEFAULT, "JS_GetArrayBuffer"));
        getTypedArrayBuffer = reinterpret_cast<GetTaBufFn>(::dlsym(RTLD_DEFAULT, "JS_GetTypedArrayBuffer"));
        newPromiseCapability = reinterpret_cast<NewPromCapFn>(::dlsym(RTLD_DEFAULT, "JS_NewPromiseCapability"));
        call = reinterpret_cast<CallFn>(::dlsym(RTLD_DEFAULT, "JS_Call"));
        newError = reinterpret_cast<NewErrFn>(::dlsym(RTLD_DEFAULT, "JS_NewError"));
        getException = reinterpret_cast<GetExcFn>(::dlsym(RTLD_DEFAULT, "JS_GetException"));
        jsonStringify = reinterpret_cast<JsonStrFn>(::dlsym(RTLD_DEFAULT, "JS_JSONStringify"));
        eval = reinterpret_cast<EvalFn>(::dlsym(RTLD_DEFAULT, "JS_Eval"));
    }

    bool ready() const {
        return registerCModuleLoader && newCModule && addModuleExport && setModuleExport &&
               newObject && newArray && newStringLen && newCFunction2 && freeValue &&
               getGlobalObject && getPropertyStr && setPropertyStr && definePropertyValueStr &&
               setPropertyUint32 && toCStringLen2 && freeCString && toBool && toInt32 &&
               toInt64 && isFunction && newArrayBufferCopy && getArrayBuffer &&
               getTypedArrayBuffer && newPromiseCapability && call && newError &&
               getException && jsonStringify;
    }
};

SidecarQjsApi g_scQjs;
std::once_flag g_scJqPolyfillOnce;
std::mutex g_scStorageMutex;

inline void scJsFreeValue(JSContext *ctx, JSValue v) {
    if (JS_VALUE_HAS_REF_COUNT(v)) {
        auto *p = reinterpret_cast<JSRefCountHeader *>(JS_VALUE_GET_PTR(v));
        if (--p->ref_count <= 0 && g_scQjs.freeValue) {
            g_scQjs.freeValue(ctx, v);
        }
    }
}

inline JSValue scJsNewString(JSContext *ctx, const std::string &s) {
    return g_scQjs.newStringLen(ctx, s.data(), s.size());
}

inline JSValue scJsNewCStr(JSContext *ctx, const char *s) {
    const char *p = s ? s : "";
    return g_scQjs.newStringLen(ctx, p, std::strlen(p));
}

inline JSValue scJsNewFunc(JSContext *ctx, JSCFunction *fn, const char *name, int nargs) {
    return g_scQjs.newCFunction2(ctx, fn, name, nargs, JS_CFUNC_generic, 0);
}

inline JSValue scJsNewFuncMagic(JSContext *ctx, JSCFunctionMagic *fn, const char *name,
                                int nargs, int magic) {
    return g_scQjs.newCFunction2(ctx, reinterpret_cast<JSCFunction *>(fn),
                                 name, nargs, JS_CFUNC_generic_magic, magic);
}

std::string scJsToStdString(JSContext *ctx, JSValueConst v, bool *outOk = nullptr) {
    size_t len = 0;
    const char *s = g_scQjs.toCStringLen2(ctx, &len, v, 0);
    if (!s) {
        if (outOk) *outOk = false;
        return {};
    }
    std::string out(s, len);
    g_scQjs.freeCString(ctx, s);
    if (outOk) *outOk = true;
    return out;
}

std::string scExtractOptStrProp(JSContext *ctx, JSValueConst v, const char *prop, const std::string &def) {
    if (!JS_IsObject(v)) return def;
    JSValue pv = g_scQjs.getPropertyStr(ctx, v, prop);
    std::string out = def;
    if (JS_IsString(pv)) {
        out = scJsToStdString(ctx, pv);
    }
    scJsFreeValue(ctx, pv);
    return out;
}

JSValue scMakeResolvedPromise(JSContext *ctx, JSValue val) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = g_scQjs.newPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        scJsFreeValue(ctx, val);
        return promise;
    }
    JSValue ret = g_scQjs.call(ctx, resolving[0], JS_UNDEFINED, 1, &val);
    scJsFreeValue(ctx, ret);
    scJsFreeValue(ctx, resolving[0]);
    scJsFreeValue(ctx, resolving[1]);
    scJsFreeValue(ctx, val);
    return promise;
}

JSValue scMakeRejectedPromise(JSContext *ctx, const std::string &msg) {
    JSValue resolving[2] = {JS_UNDEFINED, JS_UNDEFINED};
    JSValue promise = g_scQjs.newPromiseCapability(ctx, resolving);
    if (JS_IsException(promise)) {
        return promise;
    }
    JSValue err = g_scQjs.newError(ctx);
    g_scQjs.setPropertyStr(ctx, err, "message", scJsNewString(ctx, msg));
    JSValue ret = g_scQjs.call(ctx, resolving[1], JS_UNDEFINED, 1, &err);
    scJsFreeValue(ctx, ret);
    scJsFreeValue(ctx, err);
    scJsFreeValue(ctx, resolving[0]);
    scJsFreeValue(ctx, resolving[1]);
    return promise;
}

void resolveSidecarJsAppDirs(JSContext *ctx,
                              std::string &outDataDir,
                              std::string &outWorkspace,
                              std::string &outAppId) {
    outDataDir.clear();
    outWorkspace.clear();
    outAppId.clear();

    JSValue global = g_scQjs.getGlobalObject(ctx);
    if (JS_IsObject(global)) {
        outDataDir = scExtractOptStrProp(ctx, global, "$dataDir", "");
        outWorkspace = scExtractOptStrProp(ctx, global, "$workspace", "");
        outAppId = scExtractOptStrProp(ctx, global, "$appid", "");
    }
    scJsFreeValue(ctx, global);

    if (outAppId.empty()) {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        outAppId = rs.currentStockApp;
    }
    if (outAppId.empty()) {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        outAppId = gs.activeAppId;
    }

    auto trimTrailingSlash = [](std::string &s) {
        while (s.size() > 1 && s.back() == '/') s.pop_back();
    };
    trimTrailingSlash(outDataDir);
    trimTrailingSlash(outWorkspace);

    if (outDataDir.empty() && !outAppId.empty()) {
        const std::string cands[] = {
            "/userdisk/Favorite/data/" + outAppId,
            "/userdisk/miniapp/data/mini_app/data/" + outAppId,
            "/userdisk/secondary/miniapp/data/mini_app/data/" + outAppId,
            "/data/miniapp/data/" + outAppId,
            "/userdisk/data/" + outAppId,
        };
        for (const auto &c : cands) {
            struct stat st{};
            if (::stat(c.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                outDataDir = c;
                break;
            }
        }
    }
    if (outDataDir.empty()) {
        if (!outWorkspace.empty()) {
            outDataDir = outWorkspace;
        } else if (!outAppId.empty()) {
            outDataDir = "/tmp/of-sidecar-data/" + outAppId;
        } else {
            outDataDir = "/tmp/of-sidecar-data/default";
        }
    }
    if (outWorkspace.empty()) {
        outWorkspace = outDataDir;
    }
}

bool scMkdirRecursivePosix(const std::string &path) {
    if (path.empty()) return false;
    std::string cur;
    if (path[0] == '/') cur = "/";
    std::stringstream ss(path);
    std::string seg;
    while (std::getline(ss, seg, '/')) {
        if (seg.empty()) continue;
        if (!cur.empty() && cur.back() != '/') cur += '/';
        cur += seg;
        if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
            struct stat st{};
            if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                return false;
            }
        }
    }
    return true;
}

bool scEnsureParentDirPosix(const std::string &filePath) {
    size_t pos = filePath.find_last_of('/');
    if (pos == std::string::npos || pos == 0) return true;
    return scMkdirRecursivePosix(filePath.substr(0, pos));
}

bool scRemoveRecursivePosix(const std::string &path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        return errno == ENOENT;
    }
    if (!S_ISDIR(st.st_mode)) {
        return ::unlink(path.c_str()) == 0;
    }
    DIR *d = ::opendir(path.c_str());
    if (!d) return false;
    bool ok = true;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (!scRemoveRecursivePosix(path + "/" + ent->d_name)) ok = false;
    }
    ::closedir(d);
    if (::rmdir(path.c_str()) != 0) ok = false;
    return ok;
}

std::string scExtractFsPathArg(JSContext *ctx, JSValueConst v) {
    if (JS_IsString(v)) {
        return scJsToStdString(ctx, v);
    }
    if (JS_IsObject(v)) {
        return scExtractOptStrProp(ctx, v, "path", scExtractOptStrProp(ctx, v, "filePath", ""));
    }
    return {};
}

std::string resolveSidecarFsPath(JSContext *ctx,
                                 const std::string &rawIn,
                                 bool forWrite,
                                 const char *opName,
                                 std::string &outErr) {
    std::string dataDir, workspace, appId;
    resolveSidecarJsAppDirs(ctx, dataDir, workspace, appId);

    std::string p = rawIn;
    if (p.empty()) {
        p = dataDir;
    } else if (p.rfind("bundle://", 0) == 0) {
        p = std::string("app://") + p.substr(9);
    }

    auto stripLeadingSlashes = [](std::string rel) -> std::string {
        while (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
        return rel;
    };

    std::string resolved;
    if (p[0] == '/') {
        resolved = p;
    } else if (p.rfind("file://", 0) == 0) {
        std::string sub = p.substr(7);
        resolved = (!sub.empty() && sub[0] == '/') ? sub : (dataDir + "/" + stripLeadingSlashes(sub));
    } else if (p.rfind("data://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(7));
        resolved = rel.empty() ? dataDir : (dataDir + "/" + rel);
    } else if (p.rfind("app://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(6));
        resolved = rel.empty() ? workspace : (workspace + "/" + rel);
    } else if (p.rfind("internal://files/", 0) == 0) {
        resolved = dataDir + "/files/" + stripLeadingSlashes(p.substr(17));
    } else if (p.rfind("internal://cache/", 0) == 0) {
        resolved = dataDir + "/cache/" + stripLeadingSlashes(p.substr(17));
    } else if (p.rfind("internal://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(11));
        resolved = rel.empty() ? dataDir : (dataDir + "/" + rel);
    } else if (p.rfind("falcon://", 0) == 0) {
        std::string rel = stripLeadingSlashes(p.substr(9));
        resolved = rel.empty() ? workspace : (workspace + "/" + rel);
    } else {
        std::string dataCand = dataDir + "/" + p;
        if (!forWrite && ::access(dataCand.c_str(), F_OK) != 0 && !workspace.empty()) {
            std::string wsCand = workspace + "/" + p;
            if (::access(wsCand.c_str(), F_OK) == 0) {
                dataCand = wsCand;
            }
        }
        resolved = dataCand;
    }

    std::string lex = sidecarCanonicalLexPath(resolved);
    if (forWrite) {
        if (lex.empty() || lex == "/" || lex == "/userdisk" || lex == "/userdata") {
            outErr = "EACCES: refusing protected root mutation: " + rawIn;
            return {};
        }
        if (g_sidecarEnabled && !checkSidecarPathMutationHook(resolved.c_str(), AT_FDCWD, opName)) {
            outErr = "EACCES: protected system path: " + rawIn;
            return {};
        }
    }
    return resolved;
}

bool scExtractBinaryData(JSContext *ctx, JSValueConst v, const uint8_t **outPtr, size_t *outLen,
                         const char *&cstrToFree) {
    cstrToFree = nullptr;
    if (JS_IsObject(v)) {
        size_t sz = 0;
        uint8_t *ab = g_scQjs.getArrayBuffer(ctx, &sz, v);
        if (ab) {
            *outPtr = ab;
            *outLen = sz;
            return true;
        }
        scJsFreeValue(ctx, g_scQjs.getException(ctx));

        size_t byteOff = 0, byteLen = 0, bytesPerEl = 0;
        JSValue backed = g_scQjs.getTypedArrayBuffer(ctx, v, &byteOff, &byteLen, &bytesPerEl);
        if (!JS_IsException(backed)) {
            size_t fullSz = 0;
            uint8_t *buf = g_scQjs.getArrayBuffer(ctx, &fullSz, backed);
            if (!buf) scJsFreeValue(ctx, g_scQjs.getException(ctx));
            scJsFreeValue(ctx, backed);
            if (buf && byteOff + byteLen <= fullSz) {
                *outPtr = buf + byteOff;
                *outLen = byteLen;
                return true;
            }
        } else {
            scJsFreeValue(ctx, g_scQjs.getException(ctx));
        }
    }
    size_t clen = 0;
    const char *cs = g_scQjs.toCStringLen2(ctx, &clen, v, 0);
    if (cs) {
        cstrToFree = cs;
        *outPtr = reinterpret_cast<const uint8_t *>(cs);
        *outLen = clen;
        return true;
    }
    return false;
}

// --- Sidecar 'fs' Module ---

JSValue sc_fs_existsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.exists", err);
    return JS_NewBool(ctx, !p.empty() && ::access(p.c_str(), F_OK) == 0);
}

JSValue sc_fs_exists(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return scMakeResolvedPromise(ctx, sc_fs_existsSync(ctx, thisVal, argc, argv));
}

JSValue scBuildStatObject(JSContext *ctx, const std::string &path, bool *outOk) {
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) {
        *outOk = false;
        return JS_UNDEFINED;
    }
    struct stat lst{};
    const bool isLink = (::lstat(path.c_str(), &lst) == 0 && S_ISLNK(lst.st_mode));
    *outOk = true;
    JSValue obj = g_scQjs.newObject(ctx);
    const double atimeMs = static_cast<double>(st.st_atim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_atim.tv_nsec) / 1000000.0;
    const double mtimeMs = static_cast<double>(st.st_mtim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_mtim.tv_nsec) / 1000000.0;
    const double ctimeMs = static_cast<double>(st.st_ctim.tv_sec) * 1000.0 +
                           static_cast<double>(st.st_ctim.tv_nsec) / 1000000.0;
    g_scQjs.setPropertyStr(ctx, obj, "dev", JS_NewFloat64(ctx, static_cast<double>(st.st_dev)));
    g_scQjs.setPropertyStr(ctx, obj, "ino", JS_NewFloat64(ctx, static_cast<double>(st.st_ino)));
    g_scQjs.setPropertyStr(ctx, obj, "mode", JS_NewInt32(ctx, static_cast<int32_t>(st.st_mode)));
    g_scQjs.setPropertyStr(ctx, obj, "nlink", JS_NewFloat64(ctx, static_cast<double>(st.st_nlink)));
    g_scQjs.setPropertyStr(ctx, obj, "uid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_uid)));
    g_scQjs.setPropertyStr(ctx, obj, "gid", JS_NewInt64(ctx, static_cast<int64_t>(st.st_gid)));
    g_scQjs.setPropertyStr(ctx, obj, "rdev", JS_NewFloat64(ctx, static_cast<double>(st.st_rdev)));
    g_scQjs.setPropertyStr(ctx, obj, "size", JS_NewInt64(ctx, static_cast<int64_t>(st.st_size)));
    g_scQjs.setPropertyStr(ctx, obj, "blocks", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blocks)));
    g_scQjs.setPropertyStr(ctx, obj, "blksize", JS_NewInt64(ctx, static_cast<int64_t>(st.st_blksize)));
    g_scQjs.setPropertyStr(ctx, obj, "mtime", JS_NewInt64(ctx, static_cast<int64_t>(st.st_mtime)));
    g_scQjs.setPropertyStr(ctx, obj, "atimeMs", JS_NewFloat64(ctx, atimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "mtimeMs", JS_NewFloat64(ctx, mtimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "ctimeMs", JS_NewFloat64(ctx, ctimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "birthtimeMs", JS_NewFloat64(ctx, ctimeMs));
    g_scQjs.setPropertyStr(ctx, obj, "isFile", JS_NewBool(ctx, S_ISREG(st.st_mode)));
    g_scQjs.setPropertyStr(ctx, obj, "isDirectory", JS_NewBool(ctx, S_ISDIR(st.st_mode)));
    g_scQjs.setPropertyStr(ctx, obj, "isSymbolicLink", JS_NewBool(ctx, isLink));
    return obj;
}

JSValue sc_fs_statSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.stat", err);
    bool ok = false;
    JSValue obj = scBuildStatObject(ctx, p, &ok);
    return ok ? obj : JS_NULL;
}

JSValue sc_fs_stat(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "stat: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, false, "fs.stat", err);
    bool ok = false;
    JSValue obj = scBuildStatObject(ctx, p, &ok);
    if (!ok) return scMakeRejectedPromise(ctx, "ENOENT: no such file or directory: " + raw);
    return scMakeResolvedPromise(ctx, obj);
}

bool scIsWithFileTypesOpt(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2 || !JS_IsObject(argv[1])) return false;
    JSValue v = g_scQjs.getPropertyStr(ctx, argv[1], "withFileTypes");
    bool res = (g_scQjs.toBool(ctx, v) > 0);
    scJsFreeValue(ctx, v);
    return res;
}

int scResolveDirentType(const std::string &dirPath, const struct dirent *ent) {
    if (!ent) return DT_UNKNOWN;
    if (ent->d_type != DT_UNKNOWN) return ent->d_type;
    struct stat lst{};
    if (::lstat((dirPath + "/" + ent->d_name).c_str(), &lst) != 0) return DT_UNKNOWN;
    switch (lst.st_mode & S_IFMT) {
    case S_IFREG: return DT_REG;
    case S_IFDIR: return DT_DIR;
    case S_IFLNK: return DT_LNK;
    case S_IFBLK: return DT_BLK;
    case S_IFCHR: return DT_CHR;
    case S_IFIFO: return DT_FIFO;
    case S_IFSOCK: return DT_SOCK;
    default: return DT_UNKNOWN;
    }
}

JSValue sc_fs_dirent_isType(JSContext *ctx, JSValueConst thisVal, int, JSValueConst *, int magic) {
    JSValue dtVal = g_scQjs.getPropertyStr(ctx, thisVal, "__of_dtype");
    int32_t dt = DT_UNKNOWN;
    g_scQjs.toInt32(ctx, &dt, dtVal);
    scJsFreeValue(ctx, dtVal);
    return JS_NewBool(ctx, dt == magic);
}

JSValue scMakeDirentObject(JSContext *ctx, const char *name, int dtype) {
    JSValue obj = g_scQjs.newObject(ctx);
    g_scQjs.setPropertyStr(ctx, obj, "name", scJsNewCStr(ctx, name));
    g_scQjs.definePropertyValueStr(ctx, obj, "__of_dtype", JS_NewInt32(ctx, dtype), 0);
    static const struct {
        const char *name;
        int dt;
    } kDirentMethods[] = {
        {"isBlockDevice", DT_BLK},
        {"isCharacterDevice", DT_CHR},
        {"isDirectory", DT_DIR},
        {"isFIFO", DT_FIFO},
        {"isFile", DT_REG},
        {"isSocket", DT_SOCK},
        {"isSymbolicLink", DT_LNK},
    };
    for (const auto &m : kDirentMethods) {
        g_scQjs.setPropertyStr(ctx, obj, m.name,
                               scJsNewFuncMagic(ctx, sc_fs_dirent_isType, m.name, 0, m.dt));
    }
    return obj;
}

JSValue scCollectReaddirArray(JSContext *ctx, const std::string &dirPath, DIR *d, bool withFileTypes) {
    JSValue arr = g_scQjs.newArray(ctx);
    uint32_t idx = 0;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(d)) != nullptr) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        JSValue item = withFileTypes
            ? scMakeDirentObject(ctx, ent->d_name, scResolveDirentType(dirPath, ent))
            : scJsNewCStr(ctx, ent->d_name);
        g_scQjs.setPropertyUint32(ctx, arr, idx++, item);
    }
    return arr;
}

JSValue sc_fs_readdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return g_scQjs.newArray(ctx);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.readdir", err);
    const bool withFileTypes = scIsWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return g_scQjs.newArray(ctx);
    JSValue arr = scCollectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return arr;
}

JSValue sc_fs_readdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "readdir: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, false, "fs.readdir", err);
    const bool withFileTypes = scIsWithFileTypesOpt(ctx, argc, argv);
    DIR *d = p.empty() ? nullptr : ::opendir(p.c_str());
    if (!d) return scMakeRejectedPromise(ctx, "ENOENT: cannot open directory: " + raw);
    JSValue arr = scCollectReaddirArray(ctx, p, d, withFileTypes);
    ::closedir(d);
    return scMakeResolvedPromise(ctx, arr);
}

bool scIsBinaryReadOpts(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 2) return false;
    std::string enc;
    if (JS_IsString(argv[1])) {
        enc = scJsToStdString(ctx, argv[1]);
    } else if (JS_IsObject(argv[1])) {
        enc = scExtractOptStrProp(ctx, argv[1], "encoding", "");
    }
    return enc == "binary" || enc == "arraybuffer" || enc == "buffer";
}

JSValue sc_fs_readFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_UNDEFINED;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.readFile", err);
    if (p.empty()) return JS_UNDEFINED;
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return JS_UNDEFINED;
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) return JS_UNDEFINED;
    if (scIsBinaryReadOpts(ctx, argc, argv)) {
        return g_scQjs.newArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size());
    }
    return scJsNewString(ctx, buf);
}

JSValue sc_fs_readFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "readFile: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, false, "fs.readFile", err);
    if (p.empty()) return scMakeRejectedPromise(ctx, err.empty() ? ("EACCES: invalid path: " + raw) : err);
    std::ifstream ifs(p, std::ios::binary | std::ios::ate);
    if (!ifs) return scMakeRejectedPromise(ctx, "ENOENT: cannot read file: " + raw);
    std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(std::max<std::streamsize>(0, sz)), '\0');
    if (sz > 0 && !ifs.read(&buf[0], sz)) {
        return scMakeRejectedPromise(ctx, "EIO: failed reading file: " + raw);
    }
    JSValue out = scIsBinaryReadOpts(ctx, argc, argv)
        ? g_scQjs.newArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(buf.data()), buf.size())
        : scJsNewString(ctx, buf);
    return scMakeResolvedPromise(ctx, out);
}

bool scWriteFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut, bool forceAppend) {
    if (argc < 2) { errOut = "writeFile: missing arguments"; return false; }
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string p = resolveSidecarFsPath(ctx, raw, true, forceAppend ? "fs.appendFile" : "fs.writeFile", errOut);
    if (p.empty() || !scEnsureParentDirPosix(p)) {
        if (errOut.empty()) errOut = "EACCES: invalid write path: " + raw;
        return false;
    }
    bool append = forceAppend;
    if (!append && argc >= 3) {
        if (JS_IsString(argv[2])) {
            std::string m = scJsToStdString(ctx, argv[2]);
            append = (m == "a" || m == "a+" || m == "append");
        } else if (JS_IsObject(argv[2])) {
            JSValue av = g_scQjs.getPropertyStr(ctx, argv[2], "append");
            if (g_scQjs.toBool(ctx, av) > 0) append = true;
            scJsFreeValue(ctx, av);
            std::string flag = scExtractOptStrProp(ctx, argv[2], "flag", "");
            if (!flag.empty() && flag[0] == 'a') append = true;
        }
    }
    const uint8_t *ptr = nullptr;
    size_t len = 0;
    const char *cstr = nullptr;
    if (!scExtractBinaryData(ctx, argv[1], &ptr, &len, cstr)) {
        errOut = "data should be string or ArrayBuffer";
        return false;
    }
    std::ios::openmode mode = std::ios::binary | (append ? std::ios::app : std::ios::trunc);
    std::ofstream ofs(p, mode);
    bool ok = false;
    if (ofs) {
        if (len > 0) ofs.write(reinterpret_cast<const char *>(ptr), static_cast<std::streamsize>(len));
        ok = ofs.good();
    }
    if (cstr) g_scQjs.freeCString(ctx, cstr);
    if (!ok) errOut = "EIO: failed writing file: " + raw;
    return ok;
}

JSValue sc_fs_writeFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scWriteFileImpl(ctx, argc, argv, err, false));
}

JSValue sc_fs_writeFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scWriteFileImpl(ctx, argc, argv, err, false)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_appendFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scWriteFileImpl(ctx, argc, argv, err, true));
}

JSValue sc_fs_appendFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scWriteFileImpl(ctx, argc, argv, err, true)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_mkdirSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.mkdir", err);
    return JS_NewBool(ctx, !p.empty() && scMkdirRecursivePosix(p));
}

JSValue sc_fs_mkdir(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "mkdir: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, true, "fs.mkdir", err);
    if (p.empty() || !scMkdirRecursivePosix(p)) {
        return scMakeRejectedPromise(ctx, err.empty() ? ("EIO: mkdir failed: " + raw) : err);
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_rmSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.rm", err);
    return JS_NewBool(ctx, !p.empty() && scRemoveRecursivePosix(p));
}

JSValue sc_fs_rm(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scMakeRejectedPromise(ctx, "rm: missing path");
    std::string raw = scExtractFsPathArg(ctx, argv[0]);
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, raw, true, "fs.rm", err);
    if (p.empty() || !scRemoveRecursivePosix(p)) {
        return scMakeRejectedPromise(ctx, err.empty() ? ("EIO: rm failed: " + raw) : err);
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_fs_unlinkSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string err;
    std::string p = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.unlink", err);
    return JS_NewBool(ctx, !p.empty() && (::unlink(p.c_str()) == 0 || errno == ENOENT));
}

JSValue sc_fs_unlink(JSContext *ctx, JSValueConst thisVal, int argc, JSValueConst *argv) {
    return scMakeResolvedPromise(ctx, sc_fs_unlinkSync(ctx, thisVal, argc, argv));
}

bool scRenameFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut) {
    if (argc < 2) { errOut = "rename: missing arguments"; return false; }
    std::string oldP = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), true, "fs.rename", errOut);
    if (oldP.empty()) return false;
    std::string newP = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[1]), true, "fs.rename", errOut);
    if (newP.empty() || !scEnsureParentDirPosix(newP)) {
        if (errOut.empty()) errOut = "EACCES: invalid rename destination";
        return false;
    }
    if (::rename(oldP.c_str(), newP.c_str()) != 0) {
        errOut = std::string("rename failed: ") + std::strerror(errno);
        return false;
    }
    return true;
}

JSValue sc_fs_renameSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scRenameFileImpl(ctx, argc, argv, err));
}

JSValue sc_fs_rename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scRenameFileImpl(ctx, argc, argv, err)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

bool scCopyFileImpl(JSContext *ctx, int argc, JSValueConst *argv, std::string &errOut) {
    if (argc < 2) { errOut = "copyFile: missing arguments"; return false; }
    std::string srcP = resolveSidecarFsPath(ctx, scExtractFsPathArg(ctx, argv[0]), false, "fs.copyFile", errOut);
    std::string dstRaw = scExtractFsPathArg(ctx, argv[1]);
    std::string dstP = resolveSidecarFsPath(ctx, dstRaw, true, "fs.copyFile", errOut);
    if (srcP.empty() || dstP.empty() || !scEnsureParentDirPosix(dstP)) {
        if (errOut.empty()) errOut = "EACCES: invalid copyFile path";
        return false;
    }
    bool allowOverwrite = true;
    if (argc >= 3 && !JS_IsUndefined(argv[2])) {
        if (JS_IsBool(argv[2])) {
            allowOverwrite = (g_scQjs.toBool(ctx, argv[2]) > 0);
        } else if (JS_IsNumber(argv[2])) {
            int32_t flags = 0;
            g_scQjs.toInt32(ctx, &flags, argv[2]);
            if ((flags & 1) != 0) allowOverwrite = false;
        }
    }
    if (!allowOverwrite && ::access(dstP.c_str(), F_OK) == 0) {
        errOut = "EEXIST: destination file already exists: " + dstRaw;
        return false;
    }
    std::ifstream ifs(srcP, std::ios::binary);
    if (!ifs) {
        errOut = "ENOENT: cannot open source file";
        return false;
    }
    std::ofstream ofs(dstP, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        errOut = "EIO: cannot open destination file";
        return false;
    }
    char buf[32768];
    while (ifs) {
        ifs.read(buf, sizeof(buf));
        std::streamsize n = ifs.gcount();
        if (n > 0) {
            ofs.write(buf, n);
            if (!ofs) { errOut = "EIO: copyFile write failed"; return false; }
        }
    }
    ofs.flush();
    return ofs.good();
}

JSValue sc_fs_copyFileSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    return JS_NewBool(ctx, scCopyFileImpl(ctx, argc, argv, err));
}

JSValue sc_fs_copyFile(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string err;
    if (!scCopyFileImpl(ctx, argc, argv, err)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue scBuildStatfsObject(JSContext *ctx, const std::string &rawPath,
                            bool allowFallback, std::string &errOut) {
    const bool hasExplicit = !rawPath.empty();
    std::string errTmp;
    std::string p = resolveSidecarFsPath(ctx, hasExplicit ? rawPath : "data://", false, "fs.statfs", errTmp);
    if (p.empty() && allowFallback) p = "/userdisk";
    struct statvfs vfs{};
    if (p.empty() || ::statvfs(p.c_str(), &vfs) != 0) {
        if (!allowFallback ||
            (::statvfs("/userdisk", &vfs) != 0 && ::statvfs("/", &vfs) != 0)) {
            errOut = std::string("can not statvfs ") + (p.empty() ? rawPath : p) +
                     ", error: " + std::strerror(errno);
            return JS_UNDEFINED;
        }
    }
    const double fr = static_cast<double>(vfs.f_frsize ? vfs.f_frsize : vfs.f_bsize);
    const double totalBytes = static_cast<double>(vfs.f_blocks) * fr;
    const double freeBytes = static_cast<double>(vfs.f_bfree) * fr;
    const double availBytes = static_cast<double>(vfs.f_bavail) * fr;
    JSValue obj = g_scQjs.newObject(ctx);
    g_scQjs.setPropertyStr(ctx, obj, "total", JS_NewFloat64(ctx, totalBytes));
    g_scQjs.setPropertyStr(ctx, obj, "free", JS_NewFloat64(ctx, freeBytes));
    g_scQjs.setPropertyStr(ctx, obj, "avail", JS_NewFloat64(ctx, availBytes));
    g_scQjs.setPropertyStr(ctx, obj, "bsize", JS_NewFloat64(ctx, fr));
    g_scQjs.setPropertyStr(ctx, obj, "blocks", JS_NewFloat64(ctx, static_cast<double>(vfs.f_blocks)));
    g_scQjs.setPropertyStr(ctx, obj, "bfree", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bfree)));
    g_scQjs.setPropertyStr(ctx, obj, "bavail", JS_NewFloat64(ctx, static_cast<double>(vfs.f_bavail)));
    g_scQjs.setPropertyStr(ctx, obj, "totalBytes", JS_NewFloat64(ctx, totalBytes));
    g_scQjs.setPropertyStr(ctx, obj, "freeBytes", JS_NewFloat64(ctx, freeBytes));
    g_scQjs.setPropertyStr(ctx, obj, "availableBytes", JS_NewFloat64(ctx, availBytes));
    return obj;
}

JSValue sc_fs_statvfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scExtractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = scBuildStatfsObject(ctx, raw, true, err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue sc_fs_statfsSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scExtractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = scBuildStatfsObject(ctx, raw, raw.empty(), err);
    return JS_IsUndefined(obj) ? JS_NULL : obj;
}

JSValue sc_fs_statfs(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scExtractFsPathArg(ctx, argv[0]) : "";
    std::string err;
    JSValue obj = scBuildStatfsObject(ctx, raw, raw.empty(), err);
    if (JS_IsUndefined(obj)) return scMakeRejectedPromise(ctx, err);
    return scMakeResolvedPromise(ctx, obj);
}

struct ScExportEntry {
    const char *name;
    JSCFunction *fn;
    int nargs;
};

int sidecarInitSimpleCModule(JSContext *ctx,
                             JSModuleDef *m,
                             const ScExportEntry *entries,
                             size_t count,
                             const char *extraStrName1 = nullptr,
                             const char *extraStrVal1 = nullptr,
                             const char *extraStrName2 = nullptr,
                             const char *extraStrVal2 = nullptr) {
    JSValue defObj = g_scQjs.newObject(ctx);
    for (size_t i = 0; i < count; ++i) {
        JSValue fnVal = scJsNewFunc(ctx, entries[i].fn, entries[i].name, entries[i].nargs);
        g_scQjs.setPropertyStr(ctx, defObj, entries[i].name, JS_DupValue(ctx, fnVal));
        g_scQjs.setModuleExport(ctx, m, entries[i].name, fnVal);
    }
    if (extraStrName1 && extraStrVal1) {
        JSValue v1 = scJsNewCStr(ctx, extraStrVal1);
        g_scQjs.setPropertyStr(ctx, defObj, extraStrName1, JS_DupValue(ctx, v1));
        g_scQjs.setModuleExport(ctx, m, extraStrName1, v1);
    }
    if (extraStrName2 && extraStrVal2) {
        JSValue v2 = scJsNewCStr(ctx, extraStrVal2);
        g_scQjs.setPropertyStr(ctx, defObj, extraStrName2, JS_DupValue(ctx, v2));
        g_scQjs.setModuleExport(ctx, m, extraStrName2, v2);
    }
    g_scQjs.setModuleExport(ctx, m, "default", defObj);
    return 0;
}

const ScExportEntry kSidecarFsEntries[] = {
    {"exists", sc_fs_exists, 1},
    {"existsSync", sc_fs_existsSync, 1},
    {"stat", sc_fs_stat, 1},
    {"statSync", sc_fs_statSync, 1},
    {"readdir", sc_fs_readdir, 2},
    {"readdirSync", sc_fs_readdirSync, 2},
    {"readFile", sc_fs_readFile, 2},
    {"readFileSync", sc_fs_readFileSync, 2},
    {"writeFile", sc_fs_writeFile, 3},
    {"writeFileSync", sc_fs_writeFileSync, 3},
    {"appendFile", sc_fs_appendFile, 3},
    {"appendFileSync", sc_fs_appendFileSync, 3},
    {"mkdir", sc_fs_mkdir, 2},
    {"mkdirSync", sc_fs_mkdirSync, 2},
    {"rm", sc_fs_rm, 2},
    {"rmSync", sc_fs_rmSync, 2},
    {"unlink", sc_fs_unlink, 1},
    {"unlinkSync", sc_fs_unlinkSync, 1},
    {"rmdir", sc_fs_rm, 2},
    {"rmdirSync", sc_fs_rmSync, 2},
    {"rename", sc_fs_rename, 2},
    {"renameSync", sc_fs_renameSync, 2},
    {"copyFile", sc_fs_copyFile, 3},
    {"copyFileSync", sc_fs_copyFileSync, 3},
    {"statvfs", sc_fs_statvfs, 1},
    {"statfs", sc_fs_statfs, 1},
    {"statfsSync", sc_fs_statfsSync, 1},
};

int sidecarInitFsModule(JSContext *ctx, JSModuleDef *m) {
    return sidecarInitSimpleCModule(ctx, m, kSidecarFsEntries,
                                    sizeof(kSidecarFsEntries) / sizeof(kSidecarFsEntries[0]));
}

JSModuleDef *sidecarLoadFsModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitFsModule);
    if (!m) return nullptr;
    for (const auto &e : kSidecarFsEntries) {
        g_scQjs.addModuleExport(ctx, m, e.name);
    }
    g_scQjs.addModuleExport(ctx, m, "default");
    return m;
}

// --- Sidecar 'path' Module ---

std::vector<std::string> scExtractPathArgs(JSContext *ctx, int argc, JSValueConst *argv) {
    std::vector<std::string> parts;
    parts.reserve(static_cast<size_t>(std::max(0, argc)));
    for (int i = 0; i < argc; ++i) {
        if (JS_IsUndefined(argv[i]) || JS_IsNull(argv[i])) continue;
        bool ok = false;
        std::string s = scJsToStdString(ctx, argv[i], &ok);
        if (ok) parts.push_back(std::move(s));
    }
    return parts;
}

JSValue sc_path_join(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    return scJsNewString(ctx, openfalcon::pathutil::joinPosixPaths(scExtractPathArgs(ctx, argc, argv)));
}

JSValue sc_path_dirname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, ".");
    return scJsNewString(ctx, openfalcon::pathutil::dirnamePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_basename(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, "");
    std::string raw = scJsToStdString(ctx, argv[0]);
    std::string ext = (argc >= 2 && JS_IsString(argv[1])) ? scJsToStdString(ctx, argv[1]) : std::string();
    return scJsNewString(ctx, openfalcon::pathutil::basenamePosixPath(raw, ext));
}

JSValue sc_path_extname(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, "");
    return scJsNewString(ctx, openfalcon::pathutil::extnamePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_normalize(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return scJsNewCStr(ctx, ".");
    return scJsNewString(ctx, openfalcon::pathutil::normalizePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_resolve(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string dataDir, workspace, appId;
    resolveSidecarJsAppDirs(ctx, dataDir, workspace, appId);
    return scJsNewString(ctx, openfalcon::pathutil::resolvePosixPaths(scExtractPathArgs(ctx, argc, argv), dataDir));
}

JSValue sc_path_isAbsolute(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    return JS_NewBool(ctx, openfalcon::pathutil::isAbsolutePosixPath(scJsToStdString(ctx, argv[0])));
}

JSValue sc_path_parse(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    std::string raw = (argc >= 1) ? scJsToStdString(ctx, argv[0]) : std::string();
    std::string root = openfalcon::pathutil::isAbsolutePosixPath(raw) ? "/" : "";
    std::string dir = raw.empty() ? "" : openfalcon::pathutil::dirnamePosixPath(raw);
    if (dir == "." && raw.find('/') == std::string::npos && raw.find('\\') == std::string::npos) {
        dir.clear();
    }
    std::string base = openfalcon::pathutil::basenamePosixPath(raw);
    if (base.empty() && root == "/") base.clear();
    std::string ext = openfalcon::pathutil::extnamePosixPath(raw);
    std::string name = (!ext.empty() && base.size() >= ext.size())
        ? base.substr(0, base.size() - ext.size())
        : base;
    JSValue obj = g_scQjs.newObject(ctx);
    g_scQjs.setPropertyStr(ctx, obj, "root", scJsNewString(ctx, root));
    g_scQjs.setPropertyStr(ctx, obj, "dir", scJsNewString(ctx, dir));
    g_scQjs.setPropertyStr(ctx, obj, "base", scJsNewString(ctx, base));
    g_scQjs.setPropertyStr(ctx, obj, "ext", scJsNewString(ctx, ext));
    g_scQjs.setPropertyStr(ctx, obj, "name", scJsNewString(ctx, name));
    return obj;
}

JSValue sc_path_format(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1 || !JS_IsObject(argv[0])) return scJsNewCStr(ctx, "");
    std::string dir = scExtractOptStrProp(ctx, argv[0], "dir", "");
    std::string root = scExtractOptStrProp(ctx, argv[0], "root", "");
    std::string base = scExtractOptStrProp(ctx, argv[0], "base", "");
    if (base.empty()) {
        std::string name = scExtractOptStrProp(ctx, argv[0], "name", "");
        std::string ext = scExtractOptStrProp(ctx, argv[0], "ext", "");
        if (!ext.empty() && ext[0] != '.') ext.insert(ext.begin(), '.');
        base = name + ext;
    }
    std::string prefix = !dir.empty() ? dir : root;
    std::string out;
    if (prefix.empty()) {
        out = base;
    } else if (prefix.back() == '/' || prefix.back() == '\\') {
        out = prefix + base;
    } else {
        out = prefix + "/" + base;
    }
    return scJsNewString(ctx, out);
}

const ScExportEntry kSidecarPathEntries[] = {
    {"join", sc_path_join, 2},
    {"dirname", sc_path_dirname, 1},
    {"basename", sc_path_basename, 2},
    {"extname", sc_path_extname, 1},
    {"normalize", sc_path_normalize, 1},
    {"resolve", sc_path_resolve, 2},
    {"isAbsolute", sc_path_isAbsolute, 1},
    {"parse", sc_path_parse, 1},
    {"format", sc_path_format, 1},
};

int sidecarInitPathModule(JSContext *ctx, JSModuleDef *m) {
    const size_t count = sizeof(kSidecarPathEntries) / sizeof(kSidecarPathEntries[0]);
    JSValue defObj = g_scQjs.newObject(ctx);
    JSValue posixObj = g_scQjs.newObject(ctx);
    for (size_t i = 0; i < count; ++i) {
        JSValue fnVal = scJsNewFunc(ctx, kSidecarPathEntries[i].fn,
                                    kSidecarPathEntries[i].name,
                                    kSidecarPathEntries[i].nargs);
        g_scQjs.setPropertyStr(ctx, posixObj, kSidecarPathEntries[i].name, JS_DupValue(ctx, fnVal));
        g_scQjs.setPropertyStr(ctx, defObj, kSidecarPathEntries[i].name, JS_DupValue(ctx, fnVal));
        g_scQjs.setModuleExport(ctx, m, kSidecarPathEntries[i].name, fnVal);
    }
    g_scQjs.setPropertyStr(ctx, posixObj, "sep", scJsNewCStr(ctx, "/"));
    g_scQjs.setPropertyStr(ctx, posixObj, "delimiter", scJsNewCStr(ctx, ":"));
    g_scQjs.setPropertyStr(ctx, defObj, "sep", scJsNewCStr(ctx, "/"));
    g_scQjs.setPropertyStr(ctx, defObj, "delimiter", scJsNewCStr(ctx, ":"));
    g_scQjs.setPropertyStr(ctx, defObj, "posix", JS_DupValue(ctx, posixObj));
    g_scQjs.setModuleExport(ctx, m, "sep", scJsNewCStr(ctx, "/"));
    g_scQjs.setModuleExport(ctx, m, "delimiter", scJsNewCStr(ctx, ":"));
    g_scQjs.setModuleExport(ctx, m, "posix", posixObj);
    g_scQjs.setModuleExport(ctx, m, "default", defObj);
    return 0;
}

JSModuleDef *sidecarLoadPathModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitPathModule);
    if (!m) return nullptr;
    for (const auto &e : kSidecarPathEntries) {
        g_scQjs.addModuleExport(ctx, m, e.name);
    }
    g_scQjs.addModuleExport(ctx, m, "sep");
    g_scQjs.addModuleExport(ctx, m, "delimiter");
    g_scQjs.addModuleExport(ctx, m, "posix");
    g_scQjs.addModuleExport(ctx, m, "default");
    return m;
}

// --- Sidecar 'storage' Module ---

std::string scEscapeJsonStr(const std::string &in) {
    std::string out;
    out.reserve(in.size() + 8);
    out.push_back('"');
    for (unsigned char c : in) {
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
                char hex[7];
                std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                out += hex;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

std::string scParseJsonStringToken(const std::string &s, size_t &pos) {
    if (pos >= s.size() || s[pos] != '"') return {};
    ++pos;
    std::string out;
    while (pos < s.size()) {
        char ch = s[pos++];
        if (ch == '"') break;
        if (ch == '\\' && pos < s.size()) {
            char esc = s[pos++];
            switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u':
                if (pos + 4 <= s.size()) {
                    unsigned int code = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = s[pos + i];
                        code <<= 4;
                        if (h >= '0' && h <= '9') code |= static_cast<unsigned int>(h - '0');
                        else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned int>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned int>(h - 'A' + 10);
                    }
                    out.push_back(static_cast<char>(code & 0xFFu));
                    pos += 4;
                }
                break;
            default: out.push_back(esc); break;
            }
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string scStorageFilePath(JSContext *ctx) {
    std::string dataDir, ws, appId;
    resolveSidecarJsAppDirs(ctx, dataDir, ws, appId);
    return dataDir + "/.of_jq_storage.json";
}

std::map<std::string, std::string> scReadStorageMap(const std::string &path) {
    std::map<std::string, std::string> m;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return m;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string raw = oss.str();
    size_t pos = 0;
    auto skipWs = [&]() {
        while (pos < raw.size() && (raw[pos] == ' ' || raw[pos] == '\n' || raw[pos] == '\r' || raw[pos] == '\t')) ++pos;
    };
    skipWs();
    if (pos >= raw.size() || raw[pos] != '{') return m;
    ++pos;
    while (pos < raw.size()) {
        skipWs();
        if (pos >= raw.size() || raw[pos] == '}') break;
        if (raw[pos] == ',') { ++pos; continue; }
        if (raw[pos] != '"') break;
        std::string k = scParseJsonStringToken(raw, pos);
        skipWs();
        if (pos >= raw.size() || raw[pos] != ':') break;
        ++pos;
        skipWs();
        if (pos >= raw.size() || raw[pos] != '"') break;
        std::string v = scParseJsonStringToken(raw, pos);
        m[std::move(k)] = std::move(v);
    }
    return m;
}

void scWriteStorageMap(const std::string &path, const std::map<std::string, std::string> &m) {
    if (!scEnsureParentDirPosix(path)) return;
    std::string errUnused;
    if (g_sidecarEnabled && !checkSidecarPathMutationHook(path.c_str(), AT_FDCWD, "storage.write")) {
        return;
    }
    std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs) return;
        ofs << "{\n";
        bool first = true;
        for (const auto &kv : m) {
            if (!first) ofs << ",\n";
            first = false;
            ofs << "  " << scEscapeJsonStr(kv.first) << ": " << scEscapeJsonStr(kv.second);
        }
        ofs << "\n}\n";
        ofs.flush();
        if (!ofs.good()) return;
    }
    (void)::rename(tmp.c_str(), path.c_str());
}

std::string scSerializeStorageVal(JSContext *ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return "";
    if (JS_IsString(v)) return scJsToStdString(ctx, v);
    if (JS_IsObject(v)) {
        JSValue json = g_scQjs.jsonStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(json) && JS_IsString(json)) {
            std::string out = scJsToStdString(ctx, json);
            scJsFreeValue(ctx, json);
            return out;
        }
        if (JS_IsException(json)) scJsFreeValue(ctx, g_scQjs.getException(ctx));
        scJsFreeValue(ctx, json);
    }
    return scJsToStdString(ctx, v);
}

void scInvokeSuccessOpt(JSContext *ctx, int argc, JSValueConst *argv, JSValueConst payload) {
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue fn = g_scQjs.getPropertyStr(ctx, argv[0], "success");
        if (g_scQjs.isFunction(ctx, fn)) {
            JSValue r = g_scQjs.call(ctx, fn, argv[0], 1, &payload);
            scJsFreeValue(ctx, r);
        }
        scJsFreeValue(ctx, fn);
    }
}

JSValue sc_storage_get(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = scExtractOptStrProp(ctx, argv[0], "key", "");
        bool found = false;
        std::string val;
        {
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            auto it = m.find(key);
            if (it != m.end()) { found = true; val = it->second; }
        }
        JSValue dataVal = JS_UNDEFINED;
        bool hasDef = false;
        if (found) {
            dataVal = scJsNewString(ctx, val);
        } else {
            JSValue defProp = g_scQjs.getPropertyStr(ctx, argv[0], "default");
            hasDef = !JS_IsUndefined(defProp);
            dataVal = hasDef ? defProp : scJsNewCStr(ctx, "");
        }
        const bool ok = found || hasDef;
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_NewBool(ctx, ok));
        g_scQjs.setPropertyStr(ctx, res, "error", JS_NewInt32(ctx, ok ? 0 : 1));
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, ok ? 0 : -1));
        g_scQjs.setPropertyStr(ctx, res, "data", dataVal);
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    std::string key = (argc > 0) ? scJsToStdString(ctx, argv[0]) : std::string();
    bool found = false;
    std::string val;
    if (!key.empty()) {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        auto m = scReadStorageMap(spath);
        auto it = m.find(key);
        if (it != m.end()) { found = true; val = it->second; }
    }
    if (found) return scMakeResolvedPromise(ctx, scJsNewString(ctx, val));
    if (argc > 1 && !JS_IsUndefined(argv[1])) return scMakeResolvedPromise(ctx, JS_DupValue(ctx, argv[1]));
    return scMakeResolvedPromise(ctx, JS_UNDEFINED);
}

JSValue sc_storage_set(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = scExtractOptStrProp(ctx, argv[0], "key", "");
        JSValue raw = g_scQjs.getPropertyStr(ctx, argv[0], "data");
        if (JS_IsUndefined(raw)) {
            scJsFreeValue(ctx, raw);
            raw = g_scQjs.getPropertyStr(ctx, argv[0], "value");
        }
        if (!key.empty()) {
            std::string sv = scSerializeStorageVal(ctx, raw);
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m[key] = sv;
            scWriteStorageMap(spath, m);
        }
        scJsFreeValue(ctx, raw);
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    if (argc >= 2) {
        std::string key = scJsToStdString(ctx, argv[0]);
        if (!key.empty()) {
            std::string sv = scSerializeStorageVal(ctx, argv[1]);
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m[key] = sv;
            scWriteStorageMap(spath, m);
        }
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_storage_keys(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    JSValue arr = g_scQjs.newArray(ctx);
    {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        auto m = scReadStorageMap(spath);
        uint32_t i = 0;
        for (const auto &kv : m) {
            g_scQjs.setPropertyUint32(ctx, arr, i++, scJsNewString(ctx, kv.first));
        }
    }
    if (argc > 0 && (JS_IsObject(argv[0]) || g_scQjs.isFunction(ctx, argv[0]))) {
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        g_scQjs.setPropertyStr(ctx, res, "data", JS_DupValue(ctx, arr));
        g_scQjs.setPropertyStr(ctx, res, "keys", arr);
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    return scMakeResolvedPromise(ctx, arr);
}

JSValue sc_storage_remove(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    if (argc > 0 && JS_IsObject(argv[0])) {
        std::string key = scExtractOptStrProp(ctx, argv[0], "key", "");
        if (!key.empty()) {
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m.erase(key);
            scWriteStorageMap(spath, m);
        }
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    if (argc > 0) {
        std::string key = scJsToStdString(ctx, argv[0]);
        if (!key.empty()) {
            std::lock_guard<std::mutex> lk(g_scStorageMutex);
            auto m = scReadStorageMap(spath);
            m.erase(key);
            scWriteStorageMap(spath, m);
        }
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_storage_clear(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    const std::string spath = scStorageFilePath(ctx);
    {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        scWriteStorageMap(spath, {});
    }
    if (argc > 0 && (JS_IsObject(argv[0]) || g_scQjs.isFunction(ctx, argv[0]))) {
        JSValue res = g_scQjs.newObject(ctx);
        g_scQjs.setPropertyStr(ctx, res, "success", JS_TRUE);
        g_scQjs.setPropertyStr(ctx, res, "code", JS_NewInt32(ctx, 0));
        scInvokeSuccessOpt(ctx, argc, argv, res);
        return scMakeResolvedPromise(ctx, res);
    }
    return scMakeResolvedPromise(ctx, JS_TRUE);
}

JSValue sc_storage_getItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_NULL;
    std::string key = scJsToStdString(ctx, argv[0]);
    if (key.empty()) return JS_NULL;
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    auto m = scReadStorageMap(scStorageFilePath(ctx));
    auto it = m.find(key);
    return (it == m.end()) ? JS_NULL : scJsNewString(ctx, it->second);
}

JSValue sc_storage_setItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 2) return JS_FALSE;
    std::string key = scJsToStdString(ctx, argv[0]);
    if (key.empty()) return JS_FALSE;
    std::string val = scSerializeStorageVal(ctx, argv[1]);
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    auto m = scReadStorageMap(scStorageFilePath(ctx));
    m[key] = val;
    scWriteStorageMap(scStorageFilePath(ctx), m);
    return JS_TRUE;
}

JSValue sc_storage_removeItemSync(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 1) return JS_FALSE;
    std::string key = scJsToStdString(ctx, argv[0]);
    if (!key.empty()) {
        std::lock_guard<std::mutex> lk(g_scStorageMutex);
        auto m = scReadStorageMap(scStorageFilePath(ctx));
        m.erase(key);
        scWriteStorageMap(scStorageFilePath(ctx), m);
    }
    return JS_TRUE;
}

JSValue sc_storage_clearSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    scWriteStorageMap(scStorageFilePath(ctx), {});
    return JS_TRUE;
}

JSValue sc_storage_keysSync(JSContext *ctx, JSValueConst, int, JSValueConst *) {
    JSValue arr = g_scQjs.newArray(ctx);
    std::lock_guard<std::mutex> lk(g_scStorageMutex);
    auto m = scReadStorageMap(scStorageFilePath(ctx));
    uint32_t i = 0;
    for (const auto &kv : m) {
        g_scQjs.setPropertyUint32(ctx, arr, i++, scJsNewString(ctx, kv.first));
    }
    return arr;
}

const ScExportEntry kSidecarStorageEntries[] = {
    {"getStorage", sc_storage_get, 2},
    {"setStorage", sc_storage_set, 2},
    {"getStorageKeys", sc_storage_keys, 1},
    {"removeStorage", sc_storage_remove, 1},
    {"clearStorage", sc_storage_clear, 1},
    {"getItem", sc_storage_getItemSync, 1},
    {"setItem", sc_storage_setItemSync, 2},
    {"removeItem", sc_storage_removeItemSync, 1},
    {"clear", sc_storage_clearSync, 0},
    {"keysSync", sc_storage_keysSync, 0},
    {"getKeysSync", sc_storage_keysSync, 0},
};

int sidecarInitStorageModule(JSContext *ctx, JSModuleDef *m) {
    return sidecarInitSimpleCModule(ctx, m, kSidecarStorageEntries,
                                    sizeof(kSidecarStorageEntries) / sizeof(kSidecarStorageEntries[0]));
}

JSModuleDef *sidecarLoadStorageModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitStorageModule);
    if (!m) return nullptr;
    for (const auto &e : kSidecarStorageEntries) {
        g_scQjs.addModuleExport(ctx, m, e.name);
    }
    g_scQjs.addModuleExport(ctx, m, "default");
    return m;
}

// --- Sidecar 'util' Module ---

int sidecarInitUtilModule(JSContext *ctx, JSModuleDef *m) {
    static const char kUtilScript[] = R"JS((function(){
  function inspect(v) {
    if (typeof v === "string") return JSON.stringify(v);
    if (v && typeof v === "object") { try { return JSON.stringify(v); } catch (_) {} }
    return String(v);
  }
  function format(fmt) {
    var args = Array.prototype.slice.call(arguments, 1);
    if (typeof fmt !== "string") {
      return Array.prototype.map.call(arguments, function(a) {
        return typeof a === "string" ? a : inspect(a);
      }).join(" ");
    }
    var i = 0;
    var out = fmt.replace(/%[sdjifO%]/g, function(tok) {
      if (tok === "%%") return "%";
      if (i >= args.length) return tok;
      var v = args[i++];
      if (tok === "%s") return String(v);
      if (tok === "%d" || tok === "%i") return String(parseInt(v, 10));
      if (tok === "%f") return String(parseFloat(v));
      try { return JSON.stringify(v); } catch (_) { return String(v); }
    });
    while (i < args.length) out += " " + inspect(args[i++]);
    return out;
  }
  function inherits(ctor, superCtor) {
    if (ctor && superCtor) {
      ctor.super_ = superCtor;
      Object.setPrototypeOf(ctor.prototype, superCtor.prototype);
    }
  }
  function promisify(fn) {
    return function() {
      var args = Array.prototype.slice.call(arguments);
      var self = this;
      return new Promise(function(resolve, reject) {
        args.push(function(err, res) {
          if (err) reject(err);
          else resolve(res);
        });
        fn.apply(self, args);
      });
    };
  }
  return { inherits: inherits, format: format, inspect: inspect, promisify: promisify };
})())JS";

    JSValue obj = JS_UNDEFINED;
    if (g_scQjs.eval) {
        obj = g_scQjs.eval(ctx, kUtilScript, sizeof(kUtilScript) - 1, "<of-util>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(obj)) {
            scJsFreeValue(ctx, g_scQjs.getException(ctx));
            obj = g_scQjs.newObject(ctx);
        }
    } else {
        obj = g_scQjs.newObject(ctx);
    }
    for (const char *k : {"inherits", "format", "inspect", "promisify"}) {
        JSValue prop = g_scQjs.getPropertyStr(ctx, obj, k);
        g_scQjs.setModuleExport(ctx, m, k, prop);
    }
    g_scQjs.setModuleExport(ctx, m, "default", obj);
    return 0;
}

JSModuleDef *sidecarLoadUtilModule(JSContext *ctx, const char *name) {
    JSModuleDef *m = g_scQjs.newCModule(ctx, name, sidecarInitUtilModule);
    if (!m) return nullptr;
    for (const char *k : {"inherits", "format", "inspect", "promisify", "default"}) {
        g_scQjs.addModuleExport(ctx, m, k);
    }
    return m;
}

bool isSidecarPolyfillTestEnabled() {
    const char *e = std::getenv("OF_SIDECAR_TEST_POLYFILL");
    return (e && std::strcmp(e, "1") == 0);
}

void ensureStockSidecarJqPolyfills() {
    if (!isSidecarOwner() && !isSidecarPolyfillTestEnabled()) {
        return;
    }
    std::call_once(g_scJqPolyfillOnce, []() {
        const char *forceEnv = std::getenv("OF_SIDECAR_FORCE_JQ_POLYFILL");
        const bool force = (forceEnv && std::strcmp(forceEnv, "1") == 0);
        if (!force && ::dlsym(RTLD_DEFAULT, "_Z17register_jq_jsapiv") != nullptr) {
            std::fprintf(stderr,
                         "[StockSidecar] Stock libfalcon already provides register_jq_jsapi(); skipping jq polyfills\n");
            return;
        }
        g_scQjs.resolve();
        if (!g_scQjs.ready()) {
            std::fprintf(stderr,
                         "[StockSidecar] QuickJS/JQuick symbols incomplete; skipping jq polyfills\n");
            return;
        }
        g_scQjs.registerCModuleLoader("fs", sidecarLoadFsModule);
        g_scQjs.registerCModuleLoader("node:fs", sidecarLoadFsModule);
        g_scQjs.registerCModuleLoader("path", sidecarLoadPathModule);
        g_scQjs.registerCModuleLoader("node:path", sidecarLoadPathModule);
        g_scQjs.registerCModuleLoader("storage", sidecarLoadStorageModule);
        g_scQjs.registerCModuleLoader("util", sidecarLoadUtilModule);
        std::fprintf(stderr,
                     "[StockSidecar] Registered non-invasive jq polyfills: fs, node:fs, path, node:path, storage, util\n");
    });
}

} // namespace

// --- LD_PRELOAD libc & Stock Falcon Interpositions ---

extern "C" int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    static auto orig = reinterpret_cast<BindFn>(::dlsym(RTLD_NEXT, "bind"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    bool redirected = false;
    socklen_t newLen = addrlen;
    struct sockaddr_un redir = makeRedirectedUnixAddr(addr, addrlen, redirected, newLen);
    if (redirected) {
        return orig(sockfd, reinterpret_cast<const struct sockaddr *>(&redir), newLen);
    }
    return orig(sockfd, addr, addrlen);
}

extern "C" int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    static auto orig = reinterpret_cast<ConnectFn>(::dlsym(RTLD_NEXT, "connect"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    bool redirected = false;
    socklen_t newLen = addrlen;
    struct sockaddr_un redir = makeRedirectedUnixAddr(addr, addrlen, redirected, newLen);
    if (redirected) {
        return orig(sockfd, reinterpret_cast<const struct sockaddr *>(&redir), newLen);
    }
    return orig(sockfd, addr, addrlen);
}

extern "C" int unlink(const char *pathname) {
    static auto orig = reinterpret_cast<UnlinkFn>(::dlsym(RTLD_NEXT, "unlink"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    const char *effPath = maybeRedirectDbgPath(pathname);
    if (!t_inGuardHook && g_sidecarEnabled && effPath && effPath == pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "unlink")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(effPath);
}

extern "C" int unlinkat(int dirfd, const char *pathname, int flags) {
    static auto orig = reinterpret_cast<UnlinkatFn>(::dlsym(RTLD_NEXT, "unlinkat"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    const char *effPath = maybeRedirectDbgPath(pathname);
    if (!t_inGuardHook && g_sidecarEnabled && effPath && effPath == pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, dirfd, "unlinkat")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(dirfd, effPath, flags);
}

extern "C" int remove(const char *pathname) {
    static auto orig = reinterpret_cast<RemoveFn>(::dlsym(RTLD_NEXT, "remove"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    const char *effPath = maybeRedirectDbgPath(pathname);
    if (!t_inGuardHook && g_sidecarEnabled && effPath && effPath == pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "remove")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(effPath);
}

extern "C" int rename(const char *oldpath, const char *newpath) {
    static auto orig = reinterpret_cast<RenameFn>(::dlsym(RTLD_NEXT, "rename"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(oldpath, AT_FDCWD, "rename") ||
            !checkSidecarPathMutationHook(newpath, AT_FDCWD, "rename")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(oldpath, newpath);
}

extern "C" int mkdir(const char *pathname, mode_t mode) {
    static auto orig = reinterpret_cast<MkdirFn>(::dlsym(RTLD_NEXT, "mkdir"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "mkdir")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(pathname, mode);
}

extern "C" int rmdir(const char *pathname) {
    static auto orig = reinterpret_cast<RmdirFn>(::dlsym(RTLD_NEXT, "rmdir"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "rmdir")) {
            errno = EACCES;
            return -1;
        }
    }
    return orig(pathname);
}

extern "C" int open(const char *pathname, int flags, ...) {
    static auto orig = reinterpret_cast<OpenFn>(::dlsym(RTLD_NEXT, "open"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    mode_t mode = 0;
    bool hasMode = ((flags & O_CREAT) != 0);
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) hasMode = true;
#endif
    if (hasMode) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname &&
        (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) != 0) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "open")) {
            errno = EACCES;
            return -1;
        }
    }
    if (!t_inGuardHook && g_displayMode != SidecarDisplayMode::Wayland) {
        GuardHookScope scope;
        int vfd = openVirtualSidecarDevice(pathname, flags);
        if (vfd != -2) return vfd;
    }
    return hasMode ? orig(pathname, flags, mode) : orig(pathname, flags);
}

extern "C" int open64(const char *pathname, int flags, ...) {
    static auto orig = reinterpret_cast<OpenFn>(::dlsym(RTLD_NEXT, "open64"));
    if (!orig) {
        orig = reinterpret_cast<OpenFn>(::dlsym(RTLD_NEXT, "open"));
    }
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    mode_t mode = 0;
    bool hasMode = ((flags & O_CREAT) != 0);
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) hasMode = true;
#endif
    if (hasMode) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname &&
        (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) != 0) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, AT_FDCWD, "open64")) {
            errno = EACCES;
            return -1;
        }
    }
    if (!t_inGuardHook && g_displayMode != SidecarDisplayMode::Wayland) {
        GuardHookScope scope;
        int vfd = openVirtualSidecarDevice(pathname, flags);
        if (vfd != -2) return vfd;
    }
    return hasMode ? orig(pathname, flags, mode) : orig(pathname, flags);
}

extern "C" int openat(int dirfd, const char *pathname, int flags, ...) {
    static auto orig = reinterpret_cast<OpenatFn>(::dlsym(RTLD_NEXT, "openat"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    mode_t mode = 0;
    bool hasMode = ((flags & O_CREAT) != 0);
#ifdef O_TMPFILE
    if ((flags & O_TMPFILE) == O_TMPFILE) hasMode = true;
#endif
    if (hasMode) {
        va_list ap;
        va_start(ap, flags);
        mode = static_cast<mode_t>(va_arg(ap, int));
        va_end(ap);
    }
    if (!t_inGuardHook && g_sidecarEnabled && pathname &&
        (flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)) != 0) {
        GuardHookScope scope;
        if (!checkSidecarPathMutationHook(pathname, dirfd, "openat")) {
            errno = EACCES;
            return -1;
        }
    }
    if (!t_inGuardHook && g_displayMode != SidecarDisplayMode::Wayland &&
        (dirfd == AT_FDCWD || (pathname && pathname[0] == '/'))) {
        GuardHookScope scope;
        int vfd = openVirtualSidecarDevice(pathname, flags);
        if (vfd != -2) return vfd;
    }
    return hasMode ? orig(dirfd, pathname, flags, mode) : orig(dirfd, pathname, flags);
}

extern "C" int close(int fd) {
    static auto orig = reinterpret_cast<CloseFn>(::dlsym(RTLD_NEXT, "close"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    int writeFdToClose = -1;
    if (isSidecarOwner() && g_displayMode != SidecarDisplayMode::Wayland && fd >= 0) {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        g_vdrmFds.erase(fd);
        if (g_vfbFds.erase(fd) > 0) {
            if (g_primaryVfbFd == fd) g_primaryVfbFd = -1;
            g_secondaryVfbFds.erase(fd);
        }
        auto it = g_virtualInputFds.find(fd);
        if (it != g_virtualInputFds.end()) {
            writeFdToClose = it->second.writeFd;
            g_virtualInputFds.erase(it);
        }
    }
    int rc = orig(fd);
    if (writeFdToClose >= 0) {
        (void)orig(writeFdToClose);
    }
    return rc;
}

extern "C" int system(const char *command) {
    static auto orig = reinterpret_cast<SystemFn>(::dlsym(RTLD_NEXT, "system"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!t_inGuardHook && g_sidecarEnabled && command && command[0]) {
        GuardHookScope scope;
        EffectiveSidecarPolicy eff = querySidecarPolicy();
        if (eff.mode != 0 || eff.presetOnlyOpenFalconGuard) {
            std::string san, cat, reason;
            SidecarCmdVerdict v = evaluateSidecarCommand(command, eff, san, cat, reason);
            if (v != SidecarCmdVerdict::Allow) {
                const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
                reportSidecarGuardrail(eff.appId,
                                       enforcing ? ((v == SidecarCmdVerdict::Sanitize) ? 1 : 0) : 2,
                                       cat, "system", sidecarTruncate(command, 140), reason);
                if (enforcing) {
                    if (v == SidecarCmdVerdict::Sanitize) {
                        if (san == ":") return 0;
                        return orig(san.c_str());
                    }
                    errno = EPERM;
                    return -1;
                }
            }
        }
    }
    return orig(command);
}

extern "C" FILE *popen(const char *command, const char *type) {
    static auto orig = reinterpret_cast<PopenFn>(::dlsym(RTLD_NEXT, "popen"));
    if (!orig) {
        errno = ENOSYS;
        return nullptr;
    }
    if (!t_inGuardHook && g_sidecarEnabled && command && command[0]) {
        GuardHookScope scope;
        EffectiveSidecarPolicy eff = querySidecarPolicy();
        if (eff.mode != 0 || eff.presetOnlyOpenFalconGuard) {
            std::string san, cat, reason;
            SidecarCmdVerdict v = evaluateSidecarCommand(command, eff, san, cat, reason);
            if (v != SidecarCmdVerdict::Allow) {
                const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
                reportSidecarGuardrail(eff.appId,
                                       enforcing ? ((v == SidecarCmdVerdict::Sanitize) ? 1 : 0) : 2,
                                       cat, "popen", sidecarTruncate(command, 140), reason);
                if (enforcing) {
                    if (v == SidecarCmdVerdict::Sanitize) {
                        return orig(san.c_str(), type ? type : "r");
                    }
                    errno = EPERM;
                    return nullptr;
                }
            }
        }
    }
    return orig(command, type);
}

namespace {

std::string joinExecArgs(const char *file, char *const argv[]) {
    std::string out = file ? std::string(file) : std::string();
    if (argv) {
        for (int i = 1; argv[i] != nullptr && i < 32; ++i) {
            out.push_back(' ');
            out += argv[i];
        }
    }
    return out;
}

bool checkSidecarExecHook(const char *file, char *const argv[], const char *apiName) {
    if (t_inGuardHook || !g_sidecarEnabled || !file) return true;
    GuardHookScope scope;
    EffectiveSidecarPolicy eff = querySidecarPolicy();
    if (eff.mode == 0 && !eff.presetOnlyOpenFalconGuard) return true;
    std::string joined = joinExecArgs(file, argv);
    std::string san, cat, reason;
    SidecarCmdVerdict v = evaluateSidecarCommand(joined, eff, san, cat, reason);
    if (v == SidecarCmdVerdict::Allow) return true;
    const bool enforcing = eff.presetOnlyOpenFalconGuard || (eff.mode == 2);
    reportSidecarGuardrail(eff.appId, enforcing ? 0 : 2, cat, apiName, sidecarTruncate(joined, 140), reason);
    return !enforcing;
}

} // namespace

extern "C" int execve(const char *pathname, char *const argv[], char *const envp[]) {
    static auto orig = reinterpret_cast<ExecveFn>(::dlsym(RTLD_NEXT, "execve"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!checkSidecarExecHook(pathname, argv, "execve")) {
        errno = EPERM;
        return -1;
    }
    return orig(pathname, argv, envp);
}

extern "C" int execv(const char *pathname, char *const argv[]) {
    static auto orig = reinterpret_cast<ExecvFn>(::dlsym(RTLD_NEXT, "execv"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!checkSidecarExecHook(pathname, argv, "execv")) {
        errno = EPERM;
        return -1;
    }
    return orig(pathname, argv);
}

extern "C" int execvp(const char *file, char *const argv[]) {
    static auto orig = reinterpret_cast<ExecvFn>(::dlsym(RTLD_NEXT, "execvp"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    if (!checkSidecarExecHook(file, argv, "execvp")) {
        errno = EPERM;
        return -1;
    }
    return orig(file, argv);
}

extern "C" int ioctl(int fd, unsigned long request, ...) {
    static auto orig = reinterpret_cast<IoctlFn>(::dlsym(RTLD_NEXT, "ioctl"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    va_list ap;
    va_start(ap, request);
    void *argPtr = va_arg(ap, void *);
    va_end(ap);

    if (!t_inGuardHook && isSidecarOwner()) {
        if (g_displayMode != SidecarDisplayMode::Wayland) {
            bool isVfb = false;
            bool isVdrm = false;
            bool isVirtIn = false;
            bool isTouchIn = false;
            {
                std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
                isVfb = (g_vfbFds.count(fd) > 0);
                isVdrm = (g_vdrmFds.count(fd) > 0);
                auto itIn = g_virtualInputFds.find(fd);
                if (itIn != g_virtualInputFds.end()) {
                    isVirtIn = true;
                    isTouchIn = itIn->second.isTouch;
                }
            }
            if (isVdrm) {
                return handleVirtualDrmIoctl(request, argPtr);
            }
            if (isVfb) {
                switch (request) {
                    case FBIOGET_FSCREENINFO:
                        if (argPtr) {
                            std::memcpy(argPtr, &g_vfbFix, sizeof(g_vfbFix));
                        }
                        return 0;
                    case FBIOGET_VSCREENINFO:
                        if (argPtr) {
                            std::memcpy(argPtr, &g_vfbVar, sizeof(g_vfbVar));
                        }
                        return 0;
                    case FBIOPUT_VSCREENINFO:
                        if (argPtr) {
                            const auto *reqVar = static_cast<const struct fb_var_screeninfo *>(argPtr);
                            uint32_t maxY = (g_vfbVar.yres_virtual > g_vfbVar.yres)
                                                ? (g_vfbVar.yres_virtual - g_vfbVar.yres)
                                                : 0;
                            g_vfbVar.yoffset = std::min(reqVar->yoffset, maxY);
                            presentVirtualFbToHostShm();
                        }
                        return 0;
                    case FBIOPAN_DISPLAY:
                        if (argPtr) {
                            const auto *reqVar = static_cast<const struct fb_var_screeninfo *>(argPtr);
                            uint32_t maxY = (g_vfbVar.yres_virtual > g_vfbVar.yres)
                                                ? (g_vfbVar.yres_virtual - g_vfbVar.yres)
                                                : 0;
                            g_vfbVar.yoffset = std::min(reqVar->yoffset, maxY);
                            presentVirtualFbToHostShm();
                        }
                        return 0;
                    case FBIO_WAITFORVSYNC:
                        ::usleep(__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) ? 8000 : 25000);
                        return 0;
                    case FBIOBLANK:
                        return 0;
                    default:
                        return 0;
                }
            }
            if (isVirtIn && _IOC_TYPE(request) == 'E') {
                if (request != static_cast<unsigned long>(EVIOCGRAB)) {
                    const unsigned long nr = _IOC_NR(request);
                    const unsigned long sz = _IOC_SIZE(request);
                    if (nr == 0x01 && argPtr) { // EVIOCGVERSION
                        *static_cast<int *>(argPtr) = 0x010001;
                        return 0;
                    }
                    if (nr == 0x02 && argPtr && isTouchIn && g_cachedTouchCaps.valid) { // EVIOCGID
                        std::memcpy(argPtr, &g_cachedTouchCaps.id,
                                    std::min<size_t>(sz, sizeof(g_cachedTouchCaps.id)));
                        return 0;
                    }
                    if (nr == 0x06 && argPtr && sz > 0) { // EVIOCGNAME
                        const char *nm = (isTouchIn && g_cachedTouchCaps.valid)
                                             ? g_cachedTouchCaps.name
                                             : "OpenFalcon Virtual Input";
                        std::snprintf(static_cast<char *>(argPtr), sz, "%s", nm);
                        return static_cast<int>(std::min<size_t>(sz, std::strlen(static_cast<char *>(argPtr)) + 1));
                    }
                    if (nr >= 0x20 && nr < 0x40 && argPtr && sz > 0) { // EVIOCGBIT
                        std::memset(argPtr, 0, sz);
                        if (isTouchIn && g_cachedTouchCaps.valid) {
                            const unsigned long ev = nr - 0x20;
                            if (ev == 0) {
                                std::memcpy(argPtr, g_cachedTouchCaps.evBits,
                                            std::min<size_t>(sz, sizeof(g_cachedTouchCaps.evBits)));
                            } else if (ev == EV_KEY) {
                                std::memcpy(argPtr, g_cachedTouchCaps.keyBits,
                                            std::min<size_t>(sz, sizeof(g_cachedTouchCaps.keyBits)));
                            } else if (ev == EV_ABS) {
                                std::memcpy(argPtr, g_cachedTouchCaps.absBits,
                                            std::min<size_t>(sz, sizeof(g_cachedTouchCaps.absBits)));
                            }
                        }
                        return static_cast<int>(sz);
                    }
                    if (nr >= 0x40 && nr < 0x80 && argPtr) { // EVIOCGABS
                        const unsigned long code = nr - 0x40;
                        if (isTouchIn && g_cachedTouchCaps.valid && code < ABS_CNT) {
                            std::memcpy(argPtr, &g_cachedTouchCaps.absInfo[code],
                                        sizeof(struct input_absinfo));
                        } else {
                            std::memset(argPtr, 0, sizeof(struct input_absinfo));
                        }
                        return 0;
                    }
                    return 0;
                }
            }
        }
        if (request == static_cast<unsigned long>(EVIOCGRAB) ||
            request == static_cast<unsigned long>(DRM_IOCTL_SET_MASTER)) {
            GuardHookScope scope;
            EffectiveSidecarPolicy eff = querySidecarPolicy();
            if (!eff.presetOnlyOpenFalconGuard && eff.mode != 0) {
                if (request == static_cast<unsigned long>(EVIOCGRAB) &&
                    argPtr != nullptr &&
                    (eff.flags & kGuardProtectInputGrab) != 0) {
                    const bool enforcing = (eff.mode == 2);
                    reportSidecarGuardrail(eff.appId, enforcing ? 1 : 2, "input_grab", "ioctl",
                                           "EVIOCGRAB", "Neutralized exclusive evdev grab inside Stock Sidecar");
                    if (enforcing) return 0;
                } else if (request == static_cast<unsigned long>(DRM_IOCTL_SET_MASTER) &&
                           (eff.flags & kGuardProtectDisplayHijack) != 0) {
                    const bool enforcing = (eff.mode == 2);
                    reportSidecarGuardrail(eff.appId, enforcing ? 0 : 2, "drm_hijack", "ioctl",
                                           "DRM_IOCTL_SET_MASTER", "Denied DRM master takeover inside Stock Sidecar");
                    if (enforcing) {
                        errno = EACCES;
                        return -1;
                    }
                }
            }
        }
    }
    return orig(fd, request, argPtr);
}

extern "C" int __xstat(int ver, const char *path, struct stat *statbuf) {
    static auto orig = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__xstat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origStat = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "stat"));
    if (origStat) return origStat(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __xstat64(int ver, const char *path, struct stat64 *statbuf) {
    static auto orig = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__xstat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origStat64 = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "stat64"));
    if (origStat64) return origStat64(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __lxstat(int ver, const char *path, struct stat *statbuf) {
    static auto orig = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__lxstat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origLstat = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "lstat"));
    if (origLstat) return origLstat(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __lxstat64(int ver, const char *path, struct stat64 *statbuf) {
    static auto orig = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__lxstat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, effPath, statbuf);
    static auto origLstat64 = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "lstat64"));
    if (origLstat64) return origLstat64(effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __fxstatat(int ver, int dirfd, const char *path, struct stat *statbuf, int flags) {
    static auto orig = reinterpret_cast<FxstatatFn>(::dlsym(RTLD_NEXT, "__fxstatat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, dirfd, effPath, statbuf, flags);
    static auto origFstatat = reinterpret_cast<FstatatFn>(::dlsym(RTLD_NEXT, "fstatat"));
    if (origFstatat) return origFstatat(dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int __fxstatat64(int ver, int dirfd, const char *path, struct stat64 *statbuf, int flags) {
    static auto orig = reinterpret_cast<Fxstatat64Fn>(::dlsym(RTLD_NEXT, "__fxstatat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(ver, dirfd, effPath, statbuf, flags);
    static auto origFstatat64 = reinterpret_cast<Fstatat64Fn>(::dlsym(RTLD_NEXT, "fstatat64"));
    if (origFstatat64) return origFstatat64(dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}

#if !defined(OF_GLIBC_COMPAT_229)
#if !defined(__USE_FILE_OFFSET64)
extern "C" int stat(const char *path, struct stat *statbuf) noexcept {
    static auto orig = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "stat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__xstat"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int lstat(const char *path, struct stat *statbuf) noexcept {
    static auto orig = reinterpret_cast<StatFn>(::dlsym(RTLD_NEXT, "lstat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__lxstat"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int fstatat(int dirfd, const char *path, struct stat *statbuf, int flags) noexcept {
    static auto orig = reinterpret_cast<FstatatFn>(::dlsym(RTLD_NEXT, "fstatat"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(dirfd, effPath, statbuf, flags);
    static auto origX = reinterpret_cast<FxstatatFn>(::dlsym(RTLD_NEXT, "__fxstatat"));
    if (origX) return origX(kGlibcStatVer, dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}
#endif

#if defined(__USE_LARGEFILE64)
extern "C" int stat64(const char *path, struct stat64 *statbuf) noexcept {
    static auto orig = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "stat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__xstat64"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, 0));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int lstat64(const char *path, struct stat64 *statbuf) noexcept {
    static auto orig = reinterpret_cast<Stat64Fn>(::dlsym(RTLD_NEXT, "lstat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(effPath, statbuf);
    static auto origX = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__lxstat64"));
    if (origX) return origX(kGlibcStatVer, effPath, statbuf);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, AT_FDCWD, effPath, statbuf, AT_SYMLINK_NOFOLLOW));
#else
    errno = ENOSYS;
    return -1;
#endif
}

extern "C" int fstatat64(int dirfd, const char *path, struct stat64 *statbuf, int flags) noexcept {
    static auto orig = reinterpret_cast<Fstatat64Fn>(::dlsym(RTLD_NEXT, "fstatat64"));
    const char *effPath = maybeRedirectDbgPath(path);
    if (orig) return orig(dirfd, effPath, statbuf, flags);
    static auto origX = reinterpret_cast<Fxstatat64Fn>(::dlsym(RTLD_NEXT, "__fxstatat64"));
    if (origX) return origX(kGlibcStatVer, dirfd, effPath, statbuf, flags);
#ifdef SYS_newfstatat
    return static_cast<int>(::syscall(SYS_newfstatat, dirfd, effPath, statbuf, flags));
#else
    errno = ENOSYS;
    return -1;
#endif
}
#endif
#endif // !OF_GLIBC_COMPAT_229

extern "C" JSContext *JS_NewContext(JSRuntime *rt) {
    using Fn = JSContext *(*)(JSRuntime *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "JS_NewContext"));
    ensureStockSidecarJqPolyfills();
    return orig ? orig(rt) : nullptr;
}

extern "C" void _ZN6falcon16initSettingPanelEv() {
    ensureStockSidecarJqPolyfills();
    if (isSidecarOwner()) {
        static bool sLogged = false;
        if (!sLogged) {
            sLogged = true;
            std::fprintf(stderr, "[StockSidecar] Suppressed stock falcon::initSettingPanel()\n");
        }
        return;
    }
    using Fn = void (*)();
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "_ZN6falcon16initSettingPanelEv"));
    if (orig) orig();
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeButtonClickEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeButtonClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeDoubleClickEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate17onHomeDoubleClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate21onHomeButtonLongPressEv(void *self) {
    if (isSidecarOwner() && g_hostImeCaptureWanted.load(std::memory_order_acquire)) {
        return;
    }
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate21onHomeButtonLongPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcmPv(
    void *self, char *data, unsigned long len, void *ud) {
    if (isSidecarOwner()) {
        openfalcon::StockOcrVoiceBridge::instance().handlePreloadTextMsg(
            self, data, static_cast<size_t>(len), ud);
        return;
    }
    using Fn = void (*)(void *, char *, unsigned long, void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcmPv"));
    if (orig) orig(self, data, len, ud);
}

extern "C" void _ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcjPv(
    void *self, char *data, unsigned int len, void *ud) {
    if (isSidecarOwner()) {
        openfalcon::StockOcrVoiceBridge::instance().handlePreloadTextMsg(
            self, data, static_cast<size_t>(len), ud);
        return;
    }
    using Fn = void (*)(void *, char *, unsigned int, void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal20YRecordCenterPrivate17onTextMsgReceivedEPcjPv"));
    if (orig) orig(self, data, len, ud);
}

extern "C" int _ZN7greenui7post_fbEPvRKNS_4RectEii(void *src, const void *dirty, int w, int h) {
    using Fn = int (*)(void *, const void *, int, int);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7greenui7post_fbEPvRKNS_4RectEii"));
    const uint32_t beforeSeq = g_vfbPresentedSeq.load(std::memory_order_acquire);
    int rc = 0;
    if (orig) {
        rc = orig(src, dirty, w, h);
    }
    if (isSidecarOwner() && g_displayMode == SidecarDisplayMode::FbdevEvdev &&
        g_vfbPresentedSeq.load(std::memory_order_acquire) == beforeSeq) {
        presentVirtualFbToHostShm();
    }
    return rc;
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate22onPowerButtonLongPressEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate22onPowerButtonLongPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonPressEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate19onPowerButtonReleseEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate19onPowerButtonReleseEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonClickEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN6JQuick13setScreenFlipEb(bool flip) {
    if (isSidecarOwner()) {
        // OpenFalcon Host (WlCairoWindow) already handles 180-degree compositing & touch transform;
        // suppress stock internal buffer flip to prevent double-rotation.
        return;
    }
    using Fn = void (*)(bool);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "_ZN6JQuick13setScreenFlipEb"));
    if (orig) orig(flip);
}

extern "C" void _ZN7greenui12NativeWindow12bootCompleteEv(void *self) {
    static auto orig = reinterpret_cast<BootCompleteFn>(
        ::dlsym(RTLD_NEXT, "_ZN7greenui12NativeWindow12bootCompleteEv"));
    if (orig) {
        orig(self);
    }
    if (!isSidecarOwner()) return;
    ensureStockSidecarJqPolyfills();

    auto stackInstFn = reinterpret_cast<FalconStackInstFn>(
        ::dlsym(RTLD_DEFAULT, "_ZN6falcon11FalconStack8instanceEv"));
    auto addIntFn = reinterpret_cast<FalconStackAddIntFn>(::dlsym(
        RTLD_DEFAULT,
        "_ZN6falcon11FalconStack22addStartAppInterceptorEPFbRKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES8_RKSt3mapIS6_S6_St4lessIS6_ESaISt4pairIS7_S6_EEEE"));
    if (stackInstFn && addIntFn) {
        if (void *st = stackInstFn()) {
            addIntFn(st, onStockStartAppIntercept);
        }
    }

    {
        openfalcon::StockOcrVoiceCallbacks cbs;
        cbs.emitAidEvent = [](const std::string &evType, const std::string &rawJson) {
            sendHostMsg(openfalcon::OfSubMsgType::AidEvent, 0u, 0u, evType, rawJson);
        };
        cbs.isOcrCaptureActive = []() {
            return g_hostImeCaptureWanted.load(std::memory_order_acquire);
        };
        const char *platEnv = std::getenv("OPENFALCON_STOCK_PLATFORM_ID");
        const char *platId = (platEnv && platEnv[0]) ? platEnv : "almond_platform";
        openfalcon::StockOcrVoiceBridge::instance().init(platId, /*preloadMode=*/true, cbs);
        openfalcon::StockOcrVoiceBridge::instance().installHooks();
    }

    std::string pendingApp, pendingPage;
    std::map<std::string, std::string> pendingParams;
    bool hasPending = false;
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        __atomic_store_n(&g_bootCompleted, true, __ATOMIC_RELEASE);
        if (rs.hasPendingLaunch && !rs.pendingApp.empty()) {
            hasPending = true;
            pendingApp = std::move(rs.pendingApp);
            pendingPage = std::move(rs.pendingPage);
            pendingParams = std::move(rs.pendingParams);
            rs.pendingParams.clear();
            rs.hasPendingLaunch = false;
        }
    }
    std::fprintf(stderr, "[StockSidecar] Stock bootComplete() finished (pendingLaunch=%s)\n",
                 hasPending ? pendingApp.c_str() : "none");
    if (hasPending) {
        callStockStartApp(pendingApp, pendingPage, pendingParams);
    } else if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
               g_hdr && __atomic_load_n(&g_hdr->bootDone, __ATOMIC_ACQUIRE) != 0) {
        setSidecarChoreographerPaused(true);
    }
}

static bool isSidecarBgOrOverlayCategory(const std::string &cat) {
    return cat == "GUIDE" ||
           cat == "IM_PANEL_DICT" ||
           cat == "IM_PANEL" ||
           cat == "Youdao_IM" ||
           cat == "INPUT_METHOD" ||
           cat == "PARENTCONTROL" ||
           cat == "USER_CENTER" ||
           cat == "RECORD_SERVICES" ||
           cat == "HOME_MODE";
}

static bool extractJsonStringFieldAfter(const std::string &txt, size_t start, size_t limit,
                                        const char *key, std::string &out) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t kpos = txt.find(pat, start);
    if (kpos == std::string::npos || kpos >= limit) return false;
    size_t p = txt.find(':', kpos + pat.size());
    if (p == std::string::npos || p >= limit) return false;
    ++p;
    while (p < limit && (txt[p] == ' ' || txt[p] == '\t' || txt[p] == '\n' || txt[p] == '\r')) ++p;
    if (p >= limit || txt[p] != '"') return false;
    ++p;
    std::string val;
    while (p < limit && txt[p] != '"') {
        if (txt[p] == '\\' && p + 1 < limit) {
            ++p;
        }
        val.push_back(txt[p++]);
    }
    out = std::move(val);
    return !out.empty();
}

static void collectSidecarBgIdsFromRegistry(const char *path, std::unordered_set<std::string> &out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return;
    std::string txt((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (txt.empty()) return;

    size_t i = 0;
    bool inStr = false;
    while (i < txt.size()) {
        char c = txt[i];
        if (c == '"' && (i == 0 || txt[i - 1] != '\\')) {
            inStr = !inStr;
            ++i;
            continue;
        }
        if (inStr) {
            ++i;
            continue;
        }
        if (c == '{') {
            size_t objStart = i;
            int depth = 1;
            size_t j = i + 1;
            bool innerStr = false;
            while (j < txt.size() && depth > 0) {
                char jc = txt[j];
                if (jc == '"' && txt[j - 1] != '\\') {
                    innerStr = !innerStr;
                } else if (!innerStr) {
                    if (jc == '{') ++depth;
                    else if (jc == '}') --depth;
                }
                ++j;
            }
            if (depth == 0) {
                std::string appId, cat;
                if (!extractJsonStringFieldAfter(txt, objStart, j, "id", appId)) {
                    (void)extractJsonStringFieldAfter(txt, objStart, j, "appid", appId);
                }
                if (!appId.empty()) {
                    if (!extractJsonStringFieldAfter(txt, objStart, j, "Category", cat)) {
                        (void)extractJsonStringFieldAfter(txt, objStart, j, "category", cat);
                    }
                    const bool hasInvisible = (txt.find("\"Invisible\":true", objStart) < j) ||
                                              (txt.find("\"Invisible\": true", objStart) < j);
                    if (isSidecarBgOrOverlayCategory(cat) || hasInvisible) {
                        out.insert(appId);
                    }
                }
            }
        }
        ++i;
    }
}

static bool isSidecarBgOrOverlayStockApp(const std::string &appId) {
    if (appId.empty()) return false;
    if (appId == "8001671616562847" || // PARENTCONTROL usage timer daemon
        appId == "8080282263329158" || // userCenter background daemon
        appId == "8080282888534774" || // stock power overlay
        appId == "8001666679481944" || // stock guide / IME overlay
        appId == "8080272540443923") { // legacy X3S IME
        return true;
    }
    static std::once_flag sOnce;
    static std::unordered_set<std::string> *sBgIds = new std::unordered_set<std::string>();
    std::call_once(sOnce, []() {
        collectSidecarBgIdsFromRegistry("/etc/miniapp/resources/local_packages.json", *sBgIds);
        collectSidecarBgIdsFromRegistry("/oem/secondary/etc/miniapp/resources/local_packages.json", *sBgIds);
    });
    return sBgIds->count(appId) > 0;
}

extern "C" void _ZN6JQuick18notifyAppLifecycleENS_14LifecycleStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE(
    int state,
    const std::string &appId) {
    static auto orig = reinterpret_cast<NotifyLifecycleFn>(::dlsym(
        RTLD_NEXT,
        "_ZN6JQuick18notifyAppLifecycleENS_14LifecycleStateERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEE"));
    if (orig) {
        orig(state, appId);
    }
    if (!isSidecarOwner() || appId.empty()) {
        return;
    }
    if (state == 4) {
        if (appId != g_stockHomeId && appId != g_stockPanelId && !isOpenFalconOwnedApp(appId)) {
            {
                auto &rs = runtimeState();
                std::lock_guard<std::mutex> lk(rs.mutex);
                if (rs.currentStockApp == appId) {
                    rs.currentStockApp.clear();
                    rs.currentStockPage = "index";
                }
                if (rs.hostTrackedApp == appId) {
                    rs.hostTrackedApp.clear();
                }
            }
            sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, appId, "__stock_destroyed__");
        }
        return;
    }
    if (state != 2) {
        return;
    }
    if (isHostImeOrOcrCapturing() && !isOpenFalconOwnedApp(appId)) {
        return;
    }
    {
        auto &gs = guardState();
        std::lock_guard<std::mutex> lk(gs.mutex);
        gs.activeAppId = appId;
        gs.activeIsPreset = (gs.presetApps.count(appId) > 0);
        auto it = gs.appOverrides.find(appId);
        gs.hasExplicitActiveMode = (it != gs.appOverrides.end());
        gs.explicitActiveMode = gs.hasExplicitActiveMode ? it->second : gs.globalMode;
    }

    std::string notifyApp;
    std::string notifyPage;
    bool hideToHostHome = false;
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        if (rs.currentStockApp != appId) {
            rs.currentStockPage = "index";
        }
        rs.currentStockApp = appId;
        if (appId == g_stockHomeId) {
            const bool hadBootHome = __atomic_exchange_n(&g_bootHomeSeen, true, __ATOMIC_ACQ_REL);
            if (hadBootHome && __atomic_load_n(&g_visible, __ATOMIC_ACQUIRE)) {
                if (!__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
                    onSidecarVisibilityChanged(false);
                    rs.hostTrackedApp.clear();
                    hideToHostHome = true;
                } else if (rs.hostTrackedApp != appId) {
                    rs.hostTrackedApp = appId;
                    notifyApp = appId;
                    notifyPage = "__stock_resumed__";
                }
            }
        } else if (appId != g_stockPanelId && !isOpenFalconOwnedApp(appId)) {
            const bool isBgStockDaemon = isSidecarBgOrOverlayStockApp(appId);
            if (!isBgStockDaemon) {
                const bool closeInducedResume =
                    (g_inFlightCloseCount.load(std::memory_order_acquire) > 0) ||
                    (monotonicMs64() < g_suppressCloseResumeUntilMs.load(std::memory_order_acquire));
                if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
                    __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                    if (!closeInducedResume) {
                        onSidecarVisibilityChanged(true);
                        rs.hostTrackedApp = appId;
                        notifyApp = appId;
                        notifyPage = "__stock_resumed__";
                    }
                } else if (__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) && appId != rs.hostTrackedApp) {
                    rs.hostTrackedApp = appId;
                    notifyApp = appId;
                    notifyPage = "__stock_resumed__";
                }
            }
        }
    }

    if (hideToHostHome) {
        std::fprintf(stderr, "[StockSidecar] Stock returned to stock home '%s'; returning to OpenFalcon home\n",
                     appId.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, "", "index");
    } else if (!notifyApp.empty()) {
        std::fprintf(stderr, "[StockSidecar] Stock resumed '%s'; syncing foreground to OpenFalcon Host\n",
                     notifyApp.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, notifyApp, notifyPage);
    }
}

// --- Virtual DRM (KMS Dumb Buffer) Interpositions for DRMNativeWindow (e.g. X7P) ---

namespace {

bool shouldInterposeDrm(int fd) {
    return isSidecarOwner() && g_displayMode == SidecarDisplayMode::DrmEvdev && isVirtualDrmFd(fd);
}

template <typename T>
T *allocZeroed(size_t count = 1) {
    return static_cast<T *>(std::calloc(count, sizeof(T)));
}

} // namespace

extern "C" int drmIoctl(int fd, unsigned long request, void *arg) {
    if (shouldInterposeDrm(fd)) {
        return handleVirtualDrmIoctl(request, arg);
    }
    using Fn = int (*)(int, unsigned long, void *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmIoctl"));
    if (orig) return orig(fd, request, arg);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    if (shouldInterposeDrm(fd)) {
        (void)capability;
        if (value) *value = 1;
        return 0;
    }
    using Fn = int (*)(int, uint64_t, uint64_t *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmGetCap"));
    if (orig) return orig(fd, capability, value);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmSetClientCap(int fd, uint64_t capability, uint64_t value) {
    if (shouldInterposeDrm(fd)) {
        (void)capability;
        (void)value;
        return 0;
    }
    using Fn = int (*)(int, uint64_t, uint64_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmSetClientCap"));
    if (orig) return orig(fd, capability, value);
    errno = ENOSYS;
    return -1;
}

extern "C" OfDrmModeRes *drmModeGetResources(int fd) {
    if (shouldInterposeDrm(fd)) {
        auto *res = allocZeroed<OfDrmModeRes>();
        if (!res) return nullptr;
        res->count_crtcs = 1;
        res->crtcs = allocZeroed<uint32_t>(1);
        res->crtcs[0] = kVirtDrmCrtcId;
        res->count_connectors = 1;
        res->connectors = allocZeroed<uint32_t>(1);
        res->connectors[0] = kVirtDrmConnId;
        res->count_encoders = 1;
        res->encoders = allocZeroed<uint32_t>(1);
        res->encoders[0] = kVirtDrmEncId;
        res->min_width = 0;
        res->max_width = 4096;
        res->min_height = 0;
        res->max_height = 4096;
        registerVirtualDrmAlloc(res);
        return res;
    }
    using Fn = OfDrmModeRes *(*)(int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetResources"));
    return orig ? orig(fd) : nullptr;
}

extern "C" void drmModeFreeResources(OfDrmModeRes *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->fbs);
        std::free(ptr->crtcs);
        std::free(ptr->connectors);
        std::free(ptr->encoders);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeRes *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeResources"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeConnector *drmModeGetConnector(int fd, uint32_t connectorId) {
    if (shouldInterposeDrm(fd)) {
        (void)connectorId;
        auto *conn = allocZeroed<OfDrmModeConnector>();
        if (!conn) return nullptr;
        conn->connector_id = kVirtDrmConnId;
        conn->encoder_id = kVirtDrmEncId;
        conn->connector_type = 16; // DRM_MODE_CONNECTOR_DSI
        conn->connector_type_id = 1;
        conn->connection = 1; // DRM_MODE_CONNECTED
        conn->mmWidth = 30;
        conn->mmHeight = 100;
        conn->subpixel = 1;
        conn->count_modes = 1;
        conn->modes = allocZeroed<OfDrmModeInfo>(1);
        fillVirtualModeInfo(conn->modes[0]);
        conn->count_encoders = 1;
        conn->encoders = allocZeroed<uint32_t>(1);
        conn->encoders[0] = kVirtDrmEncId;
        registerVirtualDrmAlloc(conn);
        return conn;
    }
    using Fn = OfDrmModeConnector *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetConnector"));
    return orig ? orig(fd, connectorId) : nullptr;
}

extern "C" void drmModeFreeConnector(OfDrmModeConnector *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->modes);
        std::free(ptr->props);
        std::free(ptr->prop_values);
        std::free(ptr->encoders);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeConnector *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeConnector"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeEncoder *drmModeGetEncoder(int fd, uint32_t encoder_id) {
    if (shouldInterposeDrm(fd)) {
        (void)encoder_id;
        auto *enc = allocZeroed<OfDrmModeEncoder>();
        if (!enc) return nullptr;
        enc->encoder_id = kVirtDrmEncId;
        enc->encoder_type = 5; // DRM_MODE_ENCODER_DSI
        enc->crtc_id = kVirtDrmCrtcId;
        enc->possible_crtcs = 1;
        enc->possible_clones = 1;
        registerVirtualDrmAlloc(enc);
        return enc;
    }
    using Fn = OfDrmModeEncoder *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetEncoder"));
    return orig ? orig(fd, encoder_id) : nullptr;
}

extern "C" void drmModeFreeEncoder(OfDrmModeEncoder *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeEncoder *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeEncoder"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeCrtc *drmModeGetCrtc(int fd, uint32_t crtcId) {
    if (shouldInterposeDrm(fd)) {
        (void)crtcId;
        auto *crtc = allocZeroed<OfDrmModeCrtc>();
        if (!crtc) return nullptr;
        crtc->crtc_id = kVirtDrmCrtcId;
        {
            std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
            crtc->buffer_id = g_vdrmCurrentFbId;
        }
        crtc->width = g_vdrmPhysW;
        crtc->height = g_vdrmPhysH;
        crtc->mode_valid = 1;
        fillVirtualModeInfo(crtc->mode);
        registerVirtualDrmAlloc(crtc);
        return crtc;
    }
    using Fn = OfDrmModeCrtc *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetCrtc"));
    return orig ? orig(fd, crtcId) : nullptr;
}

extern "C" void drmModeFreeCrtc(OfDrmModeCrtc *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeCrtc *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeCrtc"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModePlaneRes *drmModeGetPlaneResources(int fd) {
    if (shouldInterposeDrm(fd)) {
        auto *pr = allocZeroed<OfDrmModePlaneRes>();
        if (!pr) return nullptr;
        pr->count_planes = 1;
        pr->planes = allocZeroed<uint32_t>(1);
        pr->planes[0] = kVirtDrmPlaneId;
        registerVirtualDrmAlloc(pr);
        return pr;
    }
    using Fn = OfDrmModePlaneRes *(*)(int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetPlaneResources"));
    return orig ? orig(fd) : nullptr;
}

extern "C" void drmModeFreePlaneResources(OfDrmModePlaneRes *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->planes);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModePlaneRes *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreePlaneResources"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModePlane *drmModeGetPlane(int fd, uint32_t plane_id) {
    if (shouldInterposeDrm(fd)) {
        (void)plane_id;
        auto *pl = allocZeroed<OfDrmModePlane>();
        if (!pl) return nullptr;
        pl->count_formats = 2;
        pl->formats = allocZeroed<uint32_t>(2);
        pl->formats[0] = 0x34325241u; // AR24
        pl->formats[1] = 0x36314752u; // RG16
        pl->plane_id = kVirtDrmPlaneId;
        pl->crtc_id = kVirtDrmCrtcId;
        pl->possible_crtcs = 1;
        registerVirtualDrmAlloc(pl);
        return pl;
    }
    using Fn = OfDrmModePlane *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetPlane"));
    return orig ? orig(fd, plane_id) : nullptr;
}

extern "C" void drmModeFreePlane(OfDrmModePlane *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->formats);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModePlane *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreePlane"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModeObjectProperties *drmModeObjectGetProperties(int fd,
                                                                 uint32_t object_id,
                                                                 uint32_t object_type) {
    if (shouldInterposeDrm(fd)) {
        (void)object_id;
        (void)object_type;
        auto *ops = allocZeroed<OfDrmModeObjectProperties>();
        if (!ops) return nullptr;
        ops->count_props = 2;
        ops->props = allocZeroed<uint32_t>(2);
        ops->prop_values = allocZeroed<uint64_t>(2);
        ops->props[0] = kVirtDrmPropTypeId;
        ops->prop_values[0] = 1; // DRM_PLANE_TYPE_PRIMARY
        ops->props[1] = kVirtDrmPropZposId;
        ops->prop_values[1] = 1;
        registerVirtualDrmAlloc(ops);
        return ops;
    }
    using Fn = OfDrmModeObjectProperties *(*)(int, uint32_t, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeObjectGetProperties"));
    return orig ? orig(fd, object_id, object_type) : nullptr;
}

extern "C" void drmModeFreeObjectProperties(OfDrmModeObjectProperties *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->props);
        std::free(ptr->prop_values);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeObjectProperties *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeObjectProperties"));
    if (orig) orig(ptr);
}

extern "C" OfDrmModePropertyRes *drmModeGetProperty(int fd, uint32_t propertyId) {
    if (shouldInterposeDrm(fd)) {
        auto *prop = allocZeroed<OfDrmModePropertyRes>();
        if (!prop) return nullptr;
        prop->prop_id = propertyId;
        prop->flags = 2; // DRM_MODE_PROP_RANGE
        if (propertyId == kVirtDrmPropTypeId) {
            std::snprintf(prop->name, sizeof(prop->name), "type");
        } else {
            std::snprintf(prop->name, sizeof(prop->name), "zpos");
        }
        prop->count_values = 2;
        prop->values = allocZeroed<uint64_t>(2);
        prop->values[0] = 0;
        prop->values[1] = 7;
        registerVirtualDrmAlloc(prop);
        return prop;
    }
    using Fn = OfDrmModePropertyRes *(*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeGetProperty"));
    return orig ? orig(fd, propertyId) : nullptr;
}

extern "C" void drmModeFreeProperty(OfDrmModePropertyRes *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr->values);
        std::free(ptr->enums);
        std::free(ptr->blob_ids);
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModePropertyRes *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeProperty"));
    if (orig) orig(ptr);
}

extern "C" void drmModeFreeModeInfo(OfDrmModeInfo *ptr) {
    if (!ptr) return;
    if (takeVirtualDrmAlloc(ptr)) {
        std::free(ptr);
        return;
    }
    using Fn = void (*)(OfDrmModeInfo *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeFreeModeInfo"));
    if (orig) orig(ptr);
}

extern "C" int drmModeObjectSetProperty(int fd,
                                        uint32_t object_id,
                                        uint32_t object_type,
                                        uint32_t property_id,
                                        uint64_t value) {
    if (shouldInterposeDrm(fd)) {
        (void)object_id;
        (void)object_type;
        (void)property_id;
        (void)value;
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, uint64_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeObjectSetProperty"));
    if (orig) return orig(fd, object_id, object_type, property_id, value);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeCreatePropertyBlob(int fd, const void *data, size_t size, uint32_t *id) {
    if (shouldInterposeDrm(fd)) {
        (void)data;
        (void)size;
        if (id) *id = 1;
        return 0;
    }
    using Fn = int (*)(int, const void *, size_t, uint32_t *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeCreatePropertyBlob"));
    if (orig) return orig(fd, data, size, id);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeDestroyPropertyBlob(int fd, uint32_t id) {
    if (shouldInterposeDrm(fd)) {
        (void)id;
        return 0;
    }
    using Fn = int (*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeDestroyPropertyBlob"));
    if (orig) return orig(fd, id);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeAddFB(int fd,
                            uint32_t width,
                            uint32_t height,
                            uint8_t depth,
                            uint8_t bpp,
                            uint32_t pitch,
                            uint32_t bo_handle,
                            uint32_t *buf_id) {
    if (shouldInterposeDrm(fd)) {
        (void)depth;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        const uint32_t fbId = g_vdrmNextFbId++;
        VirtualDrmFb fb;
        fb.fbId = fbId;
        fb.handle = bo_handle;
        fb.width = width;
        fb.height = height;
        fb.pitch = pitch;
        fb.fourcc = (bpp == 16) ? 0x36314752u : 0x34325241u;
        g_vdrmFbs[fbId] = fb;
        if (buf_id) *buf_id = fbId;
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint8_t, uint8_t, uint32_t, uint32_t, uint32_t *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeAddFB"));
    if (orig) return orig(fd, width, height, depth, bpp, pitch, bo_handle, buf_id);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeAddFB2(int fd,
                             uint32_t width,
                             uint32_t height,
                             uint32_t pixel_format,
                             const uint32_t bo_handles[4],
                             const uint32_t pitches[4],
                             const uint32_t offsets[4],
                             uint32_t *buf_id,
                             uint32_t flags) {
    if (shouldInterposeDrm(fd)) {
        (void)offsets;
        (void)flags;
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        const uint32_t fbId = g_vdrmNextFbId++;
        VirtualDrmFb fb;
        fb.fbId = fbId;
        fb.handle = bo_handles ? bo_handles[0] : 0;
        fb.width = width;
        fb.height = height;
        fb.pitch = pitches ? pitches[0] : 0;
        fb.fourcc = pixel_format;
        g_vdrmFbs[fbId] = fb;
        if (buf_id) *buf_id = fbId;
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, const uint32_t[4],
                       const uint32_t[4], const uint32_t[4], uint32_t *, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeAddFB2"));
    if (orig) return orig(fd, width, height, pixel_format, bo_handles, pitches, offsets, buf_id, flags);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeRmFB(int fd, uint32_t bufferId) {
    if (shouldInterposeDrm(fd)) {
        std::lock_guard<std::mutex> lk(g_fbEvdevMutex);
        g_vdrmFbs.erase(bufferId);
        return 0;
    }
    using Fn = int (*)(int, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeRmFB"));
    if (orig) return orig(fd, bufferId);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeSetCrtc(int fd,
                              uint32_t crtcId,
                              uint32_t bufferId,
                              uint32_t x,
                              uint32_t y,
                              uint32_t *connectors,
                              int count,
                              void *mode) {
    if (shouldInterposeDrm(fd)) {
        (void)crtcId;
        (void)x;
        (void)y;
        (void)connectors;
        (void)count;
        (void)mode;
        if (bufferId != 0 && !g_vdrmPlaneActive.load(std::memory_order_acquire)) {
            presentVirtualDrmFbToHostShm(bufferId);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t *, int, void *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeSetCrtc"));
    if (orig) return orig(fd, crtcId, bufferId, x, y, connectors, count, mode);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeSetPlane(int fd,
                               uint32_t plane_id,
                               uint32_t crtc_id,
                               uint32_t fb_id,
                               uint32_t flags,
                               int32_t crtc_x,
                               int32_t crtc_y,
                               uint32_t crtc_w,
                               uint32_t crtc_h,
                               uint32_t src_x,
                               uint32_t src_y,
                               uint32_t src_w,
                               uint32_t src_h) {
    if (shouldInterposeDrm(fd)) {
        (void)plane_id;
        (void)crtc_id;
        (void)flags;
        (void)crtc_x;
        (void)crtc_y;
        (void)crtc_w;
        (void)crtc_h;
        (void)src_x;
        (void)src_y;
        (void)src_w;
        (void)src_h;
        if (fb_id != 0) {
            g_vdrmPlaneActive.store(true, std::memory_order_release);
            presentVirtualDrmFbToHostShm(fb_id);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, uint32_t,
                       int32_t, int32_t, uint32_t, uint32_t,
                       uint32_t, uint32_t, uint32_t, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeSetPlane"));
    if (orig) return orig(fd, plane_id, crtc_id, fb_id, flags,
                          crtc_x, crtc_y, crtc_w, crtc_h,
                          src_x, src_y, src_w, src_h);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModePageFlip(int fd, uint32_t crtc_id, uint32_t fb_id, uint32_t flags, void *user_data) {
    if (shouldInterposeDrm(fd)) {
        (void)crtc_id;
        (void)flags;
        (void)user_data;
        if (fb_id != 0) {
            presentVirtualDrmFbToHostShm(fb_id);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, uint32_t, uint32_t, void *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModePageFlip"));
    if (orig) return orig(fd, crtc_id, fb_id, flags, user_data);
    errno = ENOSYS;
    return -1;
}

extern "C" int drmModeDirtyFB(int fd, uint32_t bufferId, void *clips, uint32_t num_clips) {
    if (shouldInterposeDrm(fd)) {
        (void)clips;
        (void)num_clips;
        if (bufferId != 0) {
            presentVirtualDrmFbToHostShm(bufferId);
        }
        return 0;
    }
    using Fn = int (*)(int, uint32_t, void *, uint32_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "drmModeDirtyFB"));
    if (orig) return orig(fd, bufferId, clips, num_clips);
    errno = ENOSYS;
    return -1;
}

// Suppress stock HAL keep-awake synthetic taps inside hosted StockSidecar so they cannot
// write raw (1024, 1024) evdev packets into the shared touchscreen device.
extern "C" int yd_hal_tap(uint64_t packedXY, unsigned int action) {
    if (isSidecarOwner()) {
        (void)packedXY;
        (void)action;
        return 0;
    }
    using Fn = int (*)(uint64_t, unsigned int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "yd_hal_tap"));
    if (orig) return orig(packedXY, action);
    return 0;
}

// Virtualize Stock GStreamer video sinks (kmssink / waylandsink / rkximagesink) inside
// StockSidecar into an appsink feeding updateSidecarVideoFrame(), fixing black-screen playback
// on both DRM and Wayland devices without hardware plane collisions.
namespace {

struct SidecarGstMapInfoAbi {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size;
    size_t maxsize;
    void *user_data[4];
    void *_gst_reserved[4];
    void *_extra_guard[8];
};

struct SidecarGstApi {
    void *hApp = nullptr;
    void (*g_object_set)(void *, const char *, ...) = nullptr;
    void *(*g_object_ref)(void *) = nullptr;
    void (*g_object_unref)(void *) = nullptr;
    void (*g_object_weak_ref)(void *, void (*)(void *, void *), void *) = nullptr;
    void *(*gst_element_factory_make)(const char *, const char *) = nullptr;
    void *(*gst_bin_new)(const char *) = nullptr;
    void (*gst_bin_add_many)(void *, void *, ...) = nullptr;
    int (*gst_element_link_many)(void *, void *, ...) = nullptr;
    void *(*gst_element_get_static_pad)(void *, const char *) = nullptr;
    void *(*gst_ghost_pad_new)(const char *, void *) = nullptr;
    int (*gst_element_add_pad)(void *, void *) = nullptr;
    int (*gst_element_get_state)(void *, int *, int *, uint64_t) = nullptr;
    void *(*gst_caps_from_string)(const char *) = nullptr;
    void *(*gst_sample_get_buffer)(void *) = nullptr;
    void *(*gst_sample_get_caps)(void *) = nullptr;
    void *(*gst_caps_get_structure)(void *, unsigned int) = nullptr;
    int (*gst_structure_get_int)(void *, const char *, int *) = nullptr;
    int (*gst_buffer_map)(void *, SidecarGstMapInfoAbi *, int) = nullptr;
    void (*gst_buffer_unmap)(void *, SidecarGstMapInfoAbi *) = nullptr;
    void (*gst_mini_object_unref)(void *) = nullptr;
    void (*gst_app_sink_set_caps)(void *, void *) = nullptr;
    void (*gst_app_sink_set_drop)(void *, int) = nullptr;
    void (*gst_app_sink_set_emit_signals)(void *, int) = nullptr;
    void (*gst_app_sink_set_max_buffers)(void *, unsigned int) = nullptr;
    void (*gst_app_sink_set_wait_on_eos)(void *, int) = nullptr;
    void *(*gst_app_sink_try_pull_sample)(void *, uint64_t) = nullptr;
    bool loaded = false;
};

SidecarGstApi &sidecarGstApi(void *(*origFactory)(const char *, const char *)) {
    static SidecarGstApi api;
    static std::once_flag once;
    std::call_once(once, [origFactory]() {
        api.gst_element_factory_make = origFactory;
        auto resolve = [](void *hAlt, const char *sym) -> void * {
            void *p = ::dlsym(RTLD_DEFAULT, sym);
            if (!p && hAlt) p = ::dlsym(hAlt, sym);
            return p;
        };
        api.hApp = ::dlopen("libgstapp-1.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
        if (!api.hApp) api.hApp = ::dlopen("libgstapp-1.0.so", RTLD_LAZY | RTLD_GLOBAL);
        void *hGst = ::dlopen("libgstreamer-1.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
        void *hGobj = ::dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);

        api.g_object_set = reinterpret_cast<decltype(api.g_object_set)>(resolve(hGobj, "g_object_set"));
        api.g_object_ref = reinterpret_cast<decltype(api.g_object_ref)>(resolve(hGobj, "g_object_ref"));
        api.g_object_unref = reinterpret_cast<decltype(api.g_object_unref)>(resolve(hGobj, "g_object_unref"));
        api.g_object_weak_ref = reinterpret_cast<decltype(api.g_object_weak_ref)>(resolve(hGobj, "g_object_weak_ref"));
        api.gst_bin_new = reinterpret_cast<decltype(api.gst_bin_new)>(resolve(hGst, "gst_bin_new"));
        api.gst_bin_add_many = reinterpret_cast<decltype(api.gst_bin_add_many)>(resolve(hGst, "gst_bin_add_many"));
        api.gst_element_link_many = reinterpret_cast<decltype(api.gst_element_link_many)>(resolve(hGst, "gst_element_link_many"));
        api.gst_element_get_static_pad = reinterpret_cast<decltype(api.gst_element_get_static_pad)>(resolve(hGst, "gst_element_get_static_pad"));
        api.gst_ghost_pad_new = reinterpret_cast<decltype(api.gst_ghost_pad_new)>(resolve(hGst, "gst_ghost_pad_new"));
        api.gst_element_add_pad = reinterpret_cast<decltype(api.gst_element_add_pad)>(resolve(hGst, "gst_element_add_pad"));
        api.gst_element_get_state = reinterpret_cast<decltype(api.gst_element_get_state)>(resolve(hGst, "gst_element_get_state"));
        api.gst_caps_from_string = reinterpret_cast<decltype(api.gst_caps_from_string)>(resolve(hGst, "gst_caps_from_string"));
        api.gst_sample_get_buffer = reinterpret_cast<decltype(api.gst_sample_get_buffer)>(resolve(hGst, "gst_sample_get_buffer"));
        api.gst_sample_get_caps = reinterpret_cast<decltype(api.gst_sample_get_caps)>(resolve(hGst, "gst_sample_get_caps"));
        api.gst_caps_get_structure = reinterpret_cast<decltype(api.gst_caps_get_structure)>(resolve(hGst, "gst_caps_get_structure"));
        api.gst_structure_get_int = reinterpret_cast<decltype(api.gst_structure_get_int)>(resolve(hGst, "gst_structure_get_int"));
        api.gst_buffer_map = reinterpret_cast<decltype(api.gst_buffer_map)>(resolve(hGst, "gst_buffer_map"));
        api.gst_buffer_unmap = reinterpret_cast<decltype(api.gst_buffer_unmap)>(resolve(hGst, "gst_buffer_unmap"));
        api.gst_mini_object_unref = reinterpret_cast<decltype(api.gst_mini_object_unref)>(resolve(hGst, "gst_mini_object_unref"));

        api.gst_app_sink_set_caps = reinterpret_cast<decltype(api.gst_app_sink_set_caps)>(resolve(api.hApp, "gst_app_sink_set_caps"));
        api.gst_app_sink_set_drop = reinterpret_cast<decltype(api.gst_app_sink_set_drop)>(resolve(api.hApp, "gst_app_sink_set_drop"));
        api.gst_app_sink_set_emit_signals = reinterpret_cast<decltype(api.gst_app_sink_set_emit_signals)>(resolve(api.hApp, "gst_app_sink_set_emit_signals"));
        api.gst_app_sink_set_max_buffers = reinterpret_cast<decltype(api.gst_app_sink_set_max_buffers)>(resolve(api.hApp, "gst_app_sink_set_max_buffers"));
        api.gst_app_sink_set_wait_on_eos = reinterpret_cast<decltype(api.gst_app_sink_set_wait_on_eos)>(resolve(api.hApp, "gst_app_sink_set_wait_on_eos"));
        api.gst_app_sink_try_pull_sample = reinterpret_cast<decltype(api.gst_app_sink_try_pull_sample)>(resolve(api.hApp, "gst_app_sink_try_pull_sample"));

        api.loaded = (api.gst_element_factory_make && api.g_object_set && api.g_object_ref &&
                      api.g_object_unref && api.g_object_weak_ref && api.gst_bin_new &&
                      api.gst_bin_add_many && api.gst_element_link_many &&
                      api.gst_element_get_static_pad && api.gst_ghost_pad_new &&
                      api.gst_element_add_pad && api.gst_caps_from_string &&
                      api.gst_sample_get_buffer && api.gst_sample_get_caps &&
                      api.gst_caps_get_structure && api.gst_structure_get_int &&
                      api.gst_buffer_map && api.gst_buffer_unmap && api.gst_mini_object_unref &&
                      api.gst_app_sink_set_caps && api.gst_app_sink_set_drop &&
                      api.gst_app_sink_set_emit_signals && api.gst_app_sink_set_max_buffers &&
                      api.gst_app_sink_set_wait_on_eos && api.gst_app_sink_try_pull_sample);
    });
    return api;
}

struct SidecarGstSinkCtx {
    SidecarGstApi *api = nullptr;
    void *bin = nullptr;
    void *appsink = nullptr;
    uint64_t token = 0;
    std::atomic<bool> hasExplicitRect{false};
    std::atomic<int> rectX{0};
    std::atomic<int> rectY{0};
    std::atomic<int> rectW{0};
    std::atomic<int> rectH{0};
    std::atomic<bool> stop{false};
    std::atomic<int> refs{2};
};

std::mutex g_sidecarSinkBinsMutex;
std::unordered_map<void *, SidecarGstSinkCtx *> g_sidecarSinkBins;

void onSidecarGstBinFinalized(void *data, void * /*whereTheObjectWas*/) {
    auto *ctx = static_cast<SidecarGstSinkCtx *>(data);
    if (!ctx) return;
    {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        if (ctx->bin) {
            g_sidecarSinkBins.erase(ctx->bin);
        }
    }
    ctx->stop.store(true, std::memory_order_release);
    clearSidecarVideoFrameIfToken(ctx->token);
    if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
}

void *sidecarGstVideoPullThread(void *arg) {
    pthread_detach(pthread_self());
    auto *ctx = static_cast<SidecarGstSinkCtx *>(arg);
    SidecarGstApi *api = ctx->api;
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
                    SidecarGstMapInfoAbi map{};
                    if (api->gst_buffer_map(buf, &map, 1 /* GST_MAP_READ */)) {
                        if (map.data && map.size >= static_cast<size_t>(fw) * 4u) {
                            size_t rowBytes = (map.size >= static_cast<size_t>(fh) * static_cast<size_t>(fw) * 4u)
                                                  ? (map.size / static_cast<size_t>(fh))
                                                  : (static_cast<size_t>(fw) * 4u);
                            int stridePx = static_cast<int>(rowBytes / 4u);
                            if (stridePx >= fw) {
                                const bool hasRect = ctx->hasExplicitRect.load(std::memory_order_acquire);
                                const int dx = hasRect ? ctx->rectX.load(std::memory_order_relaxed) : 0;
                                const int dy = hasRect ? ctx->rectY.load(std::memory_order_relaxed) : 0;
                                const int dw = hasRect ? ctx->rectW.load(std::memory_order_relaxed) : 0;
                                const int dh = hasRect ? ctx->rectH.load(std::memory_order_relaxed) : 0;
                                updateSidecarVideoFrame(ctx->token,
                                                        reinterpret_cast<const uint32_t *>(map.data),
                                                        fw, fh, stridePx,
                                                        hasRect, dx, dy, dw, dh);
                            }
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
                clearSidecarVideoFrameIfToken(ctx->token);
            }
        }
    }
    if (ctx->appsink) api->g_object_unref(ctx->appsink);
    if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
    return nullptr;
}

} // namespace

extern "C" int gst_video_overlay_set_render_rectangle(void *overlay, int x, int y, int width, int height) {
    using Fn = int (*)(void *, int, int, int, int);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "gst_video_overlay_set_render_rectangle"));

    SidecarGstSinkCtx *foundCtx = nullptr;
    if (overlay && isSidecarOwner()) {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        auto it = g_sidecarSinkBins.find(overlay);
        if (it != g_sidecarSinkBins.end()) {
            foundCtx = it->second;
        }
    }
    if (foundCtx) {
        const int offX = (g_displayMode == SidecarDisplayMode::Wayland) ? g_xOffset : 0;
        const int offY = (g_displayMode == SidecarDisplayMode::Wayland) ? g_yOffset : 0;
        const int adjX = x - offX;
        const int adjY = y - offY;
        if (width > 0 && height > 0) {
            foundCtx->rectX.store(adjX, std::memory_order_relaxed);
            foundCtx->rectY.store(adjY, std::memory_order_relaxed);
            foundCtx->rectW.store(width, std::memory_order_relaxed);
            foundCtx->rectH.store(height, std::memory_order_relaxed);
            foundCtx->hasExplicitRect.store(true, std::memory_order_release);
            auto &comp = sidecarComp();
            std::lock_guard<std::mutex> lk(comp.mu);
            if (comp.videoActive && comp.videoToken == foundCtx->token) {
                comp.videoExplicitRect = true;
                comp.videoDstX = adjX;
                comp.videoDstY = adjY;
                comp.videoDstW = width;
                comp.videoDstH = height;
                if (__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE)) {
                    compositeAndPresentLocked(comp, true);
                }
            }
        }
        return 1;
    }
    return orig ? orig(overlay, x, y, width, height) : 0;
}

extern "C" void gst_video_overlay_set_window_handle(void *overlay, uintptr_t handle) {
    using Fn = void (*)(void *, uintptr_t);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "gst_video_overlay_set_window_handle"));

    if (overlay && isSidecarOwner()) {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        if (g_sidecarSinkBins.find(overlay) != g_sidecarSinkBins.end()) {
            return;
        }
    }
    if (orig) orig(overlay, handle);
}

extern "C" void *gst_element_factory_make(const char *factoryname, const char *name) {
    using Fn = void *(*)(const char *, const char *);
    static auto orig = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "gst_element_factory_make"));
    if (!orig) return nullptr;

    if (!isSidecarOwner() || !g_shmMap || !g_hdr || !factoryname) {
        return orig(factoryname, name);
    }

    if (std::strcmp(factoryname, "souphttpsrc") == 0) {
        void *src = orig(factoryname, name);
        if (src) {
            SidecarGstApi &api = sidecarGstApi(orig);
            if (api.g_object_set) {
                api.g_object_set(src, "ssl-strict", 0, nullptr);
            }
        }
        return src;
    }

    const bool isKms = (std::strcmp(factoryname, "kmssink") == 0);
    const bool isWayland = (std::strcmp(factoryname, "waylandsink") == 0);
    const bool isRk = (std::strcmp(factoryname, "rkximagesink") == 0);
    if (!isKms && !isWayland && !isRk) {
        return orig(factoryname, name);
    }

    SidecarGstApi &api = sidecarGstApi(orig);
    if (!api.loaded) {
        return orig(factoryname, name);
    }

    const int rot = ((g_fbRotation % 360) + 360) % 360;
    int flipMethod = 0;
    if (isKms && g_displayMode != SidecarDisplayMode::Wayland) {
        if (rot == 270) flipMethod = 1;       /* clockwise */
        else if (rot == 90) flipMethod = 3;   /* counterclockwise */
        else if (rot == 180) flipMethod = 2;  /* rotate-180 */
    }
    const bool needFlip = (flipMethod != 0);

    void *bin = api.gst_bin_new(name ? name : "of_sidecar_vsink_bin");
    void *conv = orig("videoconvert", nullptr);
    void *flip = needFlip ? orig("videoflip", nullptr) : nullptr;
    void *appsink = orig("appsink", "of_sidecar_appsink");
    if (!bin || !conv || !appsink || (needFlip && !flip)) {
        if (bin) api.g_object_unref(bin);
        if (conv) api.g_object_unref(conv);
        if (flip) api.g_object_unref(flip);
        if (appsink) api.g_object_unref(appsink);
        return orig(factoryname, name);
    }

    if (flip) {
        // Undo Stock DRM VideoPlayer's pre-kmssink rotation so composite receives landscape frames
        api.g_object_set(flip, "method", flipMethod, nullptr);
    }

    void *caps = api.gst_caps_from_string("video/x-raw,format=BGRx");
    if (caps) {
        api.gst_app_sink_set_caps(appsink, caps);
        api.gst_mini_object_unref(caps);
    }
    api.gst_app_sink_set_emit_signals(appsink, 0);
    api.gst_app_sink_set_drop(appsink, 1);
    api.gst_app_sink_set_max_buffers(appsink, 2u);
    api.gst_app_sink_set_wait_on_eos(appsink, 0);
    api.g_object_set(appsink, "sync", 1, nullptr);

    bool linked = false;
    if (flip) {
        api.gst_bin_add_many(bin, conv, flip, appsink, nullptr);
        linked = (api.gst_element_link_many(conv, flip, appsink, nullptr) != 0);
    } else {
        api.gst_bin_add_many(bin, conv, appsink, nullptr);
        linked = (api.gst_element_link_many(conv, appsink, nullptr) != 0);
    }
    void *sinkPad = linked ? api.gst_element_get_static_pad(conv, "sink") : nullptr;
    if (!linked || !sinkPad) {
        if (sinkPad) api.g_object_unref(sinkPad);
        api.g_object_unref(bin);
        return orig(factoryname, name);
    }
    void *ghost = api.gst_ghost_pad_new("sink", sinkPad);
    api.gst_element_add_pad(bin, ghost);
    api.g_object_unref(sinkPad);

    auto *ctx = new SidecarGstSinkCtx();
    ctx->api = &api;
    ctx->bin = bin;
    ctx->appsink = api.g_object_ref(appsink);
    ctx->token = g_nextVideoToken.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_sidecarSinkBinsMutex);
        g_sidecarSinkBins[bin] = ctx;
    }
    api.g_object_weak_ref(bin, onSidecarGstBinFinalized, ctx);

    pthread_t th{};
    if (pthread_create(&th, nullptr, sidecarGstVideoPullThread, ctx) != 0) {
        api.g_object_unref(ctx->appsink);
        ctx->appsink = nullptr;
        ctx->stop.store(true, std::memory_order_release);
        ctx->refs.fetch_sub(1, std::memory_order_acq_rel);
    }
    std::fprintf(stderr, "[StockSidecar] Virtualized GStreamer '%s' into appsink compositor (token=%llu)\n",
                 factoryname, static_cast<unsigned long long>(ctx->token));
    return bin;
}

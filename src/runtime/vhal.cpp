// SPDX-License-Identifier: MIT
#include "openfalcon/vhal.h"
#include "../hal/alsa_dyn.h"
#include "openfalcon/device_hal.h"
#include "openfalcon/guardrail.h"
#include "openfalcon/platform_config.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <mutex>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__)
#include <elf.h>
#include <link.h>
#endif

#ifndef FBIO_WAITFORVSYNC
#define FBIO_WAITFORVSYNC _IOW('F', 0x20, uint32_t)
#endif

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

#ifndef O_TMPFILE
#define O_TMPFILE 0
#endif

namespace openfalcon {

namespace {

int64_t vhalNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string vhalJsonEscape(const std::string &s) {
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

std::string vhalTruncate(const std::string &s, size_t maxLen) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen) + "...(truncated)";
}

std::string canonicalizeVhalPath(const std::string &raw) {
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

std::string resolvePathReal(const std::string &path) {
    std::string lex = canonicalizeVhalPath(path);
    if (lex.empty() || lex[0] != '/') return lex;
    char resolved[PATH_MAX];
    if (::realpath(lex.c_str(), resolved)) {
        return std::string(resolved);
    }
    return lex;
}

bool startsWith(const std::string &s, const char *pref) {
    if (!pref) return false;
    size_t n = std::strlen(pref);
    return s.size() >= n && s.compare(0, n, pref) == 0;
}

bool hasDirPrefix(const std::string &path, const char *prefix) {
    if (!prefix) return false;
    size_t n = std::strlen(prefix);
    if (path.size() < n) return false;
    if (path.compare(0, n, prefix) != 0) return false;
    return path.size() == n || path[n] == '/';
}

// ---------------------------------------------------------------------------
// Global VHAL configuration, state & audit ring
// ---------------------------------------------------------------------------
struct VhalAuditEntry {
    uint64_t seq = 0;
    int64_t tsMs = 0;
    std::string op;
    std::string target;
    std::string resolved;
    std::string action; // virtualized | remapped | blocked | rewritten | synthesized | failed | ok
    int errNo = 0;
    uint64_t count = 1;
};

std::mutex g_vhalMutex;
std::atomic<bool> g_vhalSubEngineMode{false};
std::string g_vhalAppId;
std::string g_vhalForegroundAppId;
std::deque<VhalAuditEntry> g_vhalAuditRing;
uint64_t g_nextVhalAuditSeq = 1;
uint64_t g_vhalVirtualizedCount = 0;
uint64_t g_vhalRemappedCount = 0;
uint64_t g_vhalSynthesizedCount = 0;
uint64_t g_vhalCmdBlockedCount = 0;
uint64_t g_vhalCmdRewrittenCount = 0;
uint64_t g_vhalFsBlockedCount = 0;

// Virtual /dev/fb0 state
int g_vfbMemfd = -1;
bool g_vfbExternal = false;
int g_vfbWidth = 0;
int g_vfbHeight = 0;
uint32_t g_vfbYOffset = 0;
VhalFbUpdateCallback g_vfbUpdateCb;
VhalFbActiveCallback g_vfbActiveCb;
std::unordered_set<int> g_vfbOpenFds;

// Synthetic popen FILE* tracking
struct SyntheticPipeInfo {
    int exitStatus = 0;
};
std::unordered_map<FILE *, SyntheticPipeInfo> g_syntheticPipes;

// Hooked module tracking
std::unordered_set<std::string> g_vhalHookedMods;

// VHAL 2.0 virtual touchscreen evdev + semantic sysfs (backlight & leds)
struct VirtualEvdevEntry {
    int readFd = -1;
    int writeFd = -1;
    std::string ownerAppId;
};
std::unordered_map<int, VirtualEvdevEntry> g_vhalEvdevFds;
std::atomic<bool> g_hasOpenVhalEvdev{false};

enum class TrackedSysfsKind : uint8_t {
    Backlight = 0,
    Led = 1,
};

struct TrackedSysfsEntry {
    TrackedSysfsKind kind = TrackedSysfsKind::Backlight;
    std::string sourcePath;
    std::string realPath;
    std::string ownerAppId;
    int maxVal = 255;
};
std::unordered_map<int, TrackedSysfsEntry> g_vhalSysfsFds;
std::unordered_map<FILE *, TrackedSysfsEntry> g_vhalSysfsFiles;
std::vector<std::pair<std::string, std::string>> g_vhalDirtyLeds; // (appId, realPath)

// Re-entrancy guard per thread so VHAL audit/sysfs checks never recurse
thread_local bool g_inVhalHook = false;

struct ScopedVhalGuard {
    bool prev = false;
    ScopedVhalGuard() : prev(g_inVhalHook) { g_inVhalHook = true; }
    ~ScopedVhalGuard() { g_inVhalHook = prev; }
};

// ---------------------------------------------------------------------------
// Real libc / libdl function table (resolved via dlsym to avoid header macros)
// ---------------------------------------------------------------------------
struct RealLibcFns {
    void *(*dlopen)(const char *, int) = nullptr;
    void *(*dlsym)(void *, const char *) = nullptr;
    FILE *(*popen)(const char *, const char *) = nullptr;
    int (*pclose)(FILE *) = nullptr;
    int (*system)(const char *) = nullptr;
    int (*execvp)(const char *, char *const[]) = nullptr;
    int (*execv)(const char *, char *const[]) = nullptr;
    int (*open)(const char *, int, ...) = nullptr;
    int (*open64)(const char *, int, ...) = nullptr;
    int (*openat)(int, const char *, int, ...) = nullptr;
    FILE *(*fopen)(const char *, const char *) = nullptr;
    FILE *(*fopen64)(const char *, const char *) = nullptr;
    int (*stat)(const char *, void *) = nullptr;
    int (*xstat)(int, const char *, void *) = nullptr;
    int (*stat64)(const char *, void *) = nullptr;
    int (*xstat64)(int, const char *, void *) = nullptr;
    int (*lstat)(const char *, void *) = nullptr;
    int (*lxstat)(int, const char *, void *) = nullptr;
    int (*lstat64)(const char *, void *) = nullptr;
    int (*lxstat64)(int, const char *, void *) = nullptr;
    int (*access)(const char *, int) = nullptr;
    int (*ioctl)(int, unsigned long, ...) = nullptr;
    ssize_t (*write)(int, const void *, size_t) = nullptr;
    size_t (*fwrite)(const void *, size_t, size_t, FILE *) = nullptr;
    int (*fclose)(FILE *) = nullptr;
    int (*close)(int) = nullptr;
};

RealLibcFns &realLibc() {
    static std::once_flag sOnce;
    static RealLibcFns sFns;
    std::call_once(sOnce, []() {
        auto res = [](const char *name) -> void * {
            return ::dlsym(RTLD_DEFAULT, name);
        };
        sFns.dlopen   = reinterpret_cast<decltype(sFns.dlopen)>(res("dlopen"));
        sFns.dlsym    = reinterpret_cast<decltype(sFns.dlsym)>(res("dlsym"));
        sFns.popen    = reinterpret_cast<decltype(sFns.popen)>(res("popen"));
        sFns.pclose   = reinterpret_cast<decltype(sFns.pclose)>(res("pclose"));
        sFns.system   = reinterpret_cast<decltype(sFns.system)>(res("system"));
        sFns.execvp   = reinterpret_cast<decltype(sFns.execvp)>(res("execvp"));
        sFns.execv    = reinterpret_cast<decltype(sFns.execv)>(res("execv"));
        sFns.open     = reinterpret_cast<decltype(sFns.open)>(res("open"));
        sFns.open64   = reinterpret_cast<decltype(sFns.open64)>(res("open64"));
        sFns.openat   = reinterpret_cast<decltype(sFns.openat)>(res("openat"));
        sFns.fopen    = reinterpret_cast<decltype(sFns.fopen)>(res("fopen"));
        sFns.fopen64  = reinterpret_cast<decltype(sFns.fopen64)>(res("fopen64"));
        sFns.stat     = reinterpret_cast<decltype(sFns.stat)>(res("stat"));
        sFns.xstat    = reinterpret_cast<decltype(sFns.xstat)>(res("__xstat"));
        sFns.stat64   = reinterpret_cast<decltype(sFns.stat64)>(res("stat64"));
        sFns.xstat64  = reinterpret_cast<decltype(sFns.xstat64)>(res("__xstat64"));
        sFns.lstat    = reinterpret_cast<decltype(sFns.lstat)>(res("lstat"));
        sFns.lxstat   = reinterpret_cast<decltype(sFns.lxstat)>(res("__lxstat"));
        sFns.lstat64  = reinterpret_cast<decltype(sFns.lstat64)>(res("lstat64"));
        sFns.lxstat64 = reinterpret_cast<decltype(sFns.lxstat64)>(res("__lxstat64"));
        sFns.access   = reinterpret_cast<decltype(sFns.access)>(res("access"));
        sFns.ioctl    = reinterpret_cast<decltype(sFns.ioctl)>(res("ioctl"));
        sFns.write    = reinterpret_cast<decltype(sFns.write)>(res("write"));
        sFns.fwrite   = reinterpret_cast<decltype(sFns.fwrite)>(res("fwrite"));
        sFns.fclose   = reinterpret_cast<decltype(sFns.fclose)>(res("fclose"));
        sFns.close    = reinterpret_cast<decltype(sFns.close)>(res("close"));
    });
    return sFns;
}

bool realPathAccessible(const char *path) {
    if (!path || !path[0]) return false;
    const auto &rf = realLibc();
    if (rf.access) return rf.access(path, F_OK) == 0;
    return ::access(path, F_OK) == 0;
}

bool realPathExecutable(const char *path) {
    if (!path || !path[0]) return false;
    const auto &rf = realLibc();
    if (rf.access) return rf.access(path, X_OK) == 0;
    return ::access(path, X_OK) == 0;
}

// ---------------------------------------------------------------------------
// Virtual /dev/fb0 & sysfs path resolution helpers
// ---------------------------------------------------------------------------
void getVfbGeometry(int &outW, int &outH) {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    if (g_vfbWidth > 0 && g_vfbHeight > 0) {
        outW = g_vfbWidth;
        outH = g_vfbHeight;
        return;
    }
    const auto &prof = activeDeviceProfile();
    outW = (prof.screenWidth > 0) ? prof.screenWidth : 800;
    outH = (prof.screenHeight > 0) ? prof.screenHeight : 254;
}

bool isFbDevicePath(const char *path) {
    if (!path) return false;
    return std::strcmp(path, "/dev/fb0") == 0 ||
           std::strcmp(path, "/dev/graphics/fb0") == 0;
}

bool isMiniappCfgPath(const std::string &lexPath) {
    return lexPath == "/etc/miniapp/resources/cfg.json";
}

int openVirtualMiniappCfgFd() {
    int w = 800, h = 254;
    getVfbGeometry(w, h);
    const auto &prof = activeDeviceProfile();
    const std::string tpDev = prof.display.touchDevice.empty()
                                  ? std::string("/dev/input/by-path/platform-4020000.i2c-event")
                                  : prof.display.touchDevice;
    char buf[1024];
    int len = std::snprintf(
        buf, sizeof(buf),
        "{\n"
        "  \"resLocation\": \"/etc/miniapp/resources/\",\n"
        "  \"storageLocation\": \"/userdisk/miniapp/\",\n"
        "  \"screen\": {\n"
        "    \"width\": %d,\n"
        "    \"height\": %d,\n"
        "    \"xoffset\": 0,\n"
        "    \"yoffset\": 0,\n"
        "    \"dbuffer\": true,\n"
        "    \"direction\": 0,\n"
        "    \"tp_direction\": 0,\n"
        "    \"tp_xoffset\": 0,\n"
        "    \"tp_yoffset\": 0\n"
        "  },\n"
        "  \"device\": {\n"
        "    \"fb\": \"/dev/fb0\",\n"
        "    \"tp\": \"%s\"\n"
        "  }\n"
        "}\n",
        w, h, tpDev.c_str());
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(buf)) return -1;
    int fd = static_cast<int>(::syscall(SYS_memfd_create, "of-vhal-cfg", MFD_CLOEXEC));
    if (fd < 0) return -1;
    if (::write(fd, buf, static_cast<size_t>(len)) != len || ::lseek(fd, 0, SEEK_SET) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool shouldVirtualizeFb0() {
    if (g_vhalSubEngineMode.load(std::memory_order_relaxed)) {
        return true;
    }
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        if (g_vfbExternal && g_vfbMemfd >= 0) return true;
    }
    return !realPathAccessible("/dev/fb0");
}

int ensureVfbMemfdLocked() {
    if (g_vfbMemfd >= 0) return g_vfbMemfd;
    const auto &prof = activeDeviceProfile();
    if (g_vfbWidth <= 0) g_vfbWidth = (prof.screenWidth > 0) ? prof.screenWidth : 800;
    if (g_vfbHeight <= 0) g_vfbHeight = (prof.screenHeight > 0) ? prof.screenHeight : 254;
    size_t sz = static_cast<size_t>(g_vfbWidth) * 4ULL * static_cast<size_t>(g_vfbHeight) * 2ULL;
    int fd = static_cast<int>(::syscall(SYS_memfd_create, "of-vfb0", MFD_CLOEXEC));
    if (fd < 0) return -1;
    if (::ftruncate(fd, static_cast<off_t>(sz)) != 0) {
        ::close(fd);
        return -1;
    }
    g_vfbMemfd = fd;
    return fd;
}

int openVirtualFbFd(const char *rawPath, bool *outFirstActive = nullptr) {
    VhalFbActiveCallback activeCb;
    bool becameActive = false;
    int dupFd = -1;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        int backing = ensureVfbMemfdLocked();
        if (backing < 0) return -1;
        dupFd = ::fcntl(backing, F_DUPFD_CLOEXEC, 3);
        if (dupFd < 0) return -1;
        becameActive = g_vfbOpenFds.empty();
        g_vfbOpenFds.insert(dupFd);
        if (becameActive) {
            activeCb = g_vfbActiveCb;
        }
    }
    if (outFirstActive) *outFirstActive = becameActive;
    if (becameActive && activeCb) {
        activeCb(true);
    }
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        ++g_vhalVirtualizedCount;
    }
    recordVhalAudit("open", rawPath ? rawPath : "/dev/fb0", "memfd:of-vfb0", "virtualized", 0);
    return dupFd;
}

std::string tryRemapSysfsPath(const char *rawPath) {
    if (!rawPath || !startsWith(rawPath, "/sys/")) return {};
    if (realPathAccessible(rawPath)) return {};

    std::string p(rawPath);
    const auto &prof = activeDeviceProfile();

    // 1. Battery / charger power_supply nodes
    size_t psPos = p.find("/power_supply/");
    if (psPos != std::string::npos) {
        size_t afterPs = psPos + std::strlen("/power_supply/");
        size_t sl = p.find('/', afterPs);
        if (sl != std::string::npos && sl + 1 < p.size()) {
            std::string leaf = p.substr(sl + 1);
            for (const std::string &base : prof.hal.batteryPaths) {
                if (base.empty()) continue;
                std::string cand = base + "/" + leaf;
                if (realPathAccessible(cand.c_str())) {
                    return cand;
                }
            }
        }
    }

    // 2. Backlight sysfs nodes
    static constexpr const char *kBlPref = "/sys/class/backlight/";
    if (startsWith(p, kBlPref) && !prof.hal.backlightPath.empty()) {
        size_t afterBl = std::strlen(kBlPref);
        size_t sl = p.find('/', afterBl);
        std::string blDir = prof.hal.backlightPath;
        size_t lastSl = blDir.rfind('/');
        if (lastSl != std::string::npos) {
            blDir = blDir.substr(0, lastSl);
            if (sl != std::string::npos && sl + 1 < p.size()) {
                std::string leaf = p.substr(sl + 1);
                std::string cand = blDir + "/" + leaf;
                if (realPathAccessible(cand.c_str())) {
                    return cand;
                }
            } else if (realPathAccessible(blDir.c_str())) {
                return blDir;
            }
        }
    }

    return {};
}

bool isHardwareProbePath(const char *path) {
    if (!path) return false;
    return startsWith(path, "/dev/") ||
           startsWith(path, "/sys/") ||
           startsWith(path, "/proc/asound/");
}

bool isWriteIntentOflag(int oflag) {
    int acc = oflag & O_ACCMODE;
    if (acc == O_WRONLY || acc == O_RDWR) return true;
    if (oflag & (O_CREAT | O_TRUNC | O_APPEND)) return true;
    return false;
}

bool isWriteIntentMode(const char *mode) {
    if (!mode) return false;
    for (const char *p = mode; *p; ++p) {
        if (*p == 'w' || *p == 'a' || *p == '+') return true;
    }
    return false;
}

bool checkFsWriteGuard(const char *rawPath, const char *opName) {
    if (!rawPath || !rawPath[0] || !isGuardrailEnabled()) return true;
    if (startsWith(rawPath, "/dev/")) return true; // /dev handled separately (fb0/evdev)
    std::string reason;
    if (!checkFsMutationAllowed(vhalCurrentAppId(), "", opName, rawPath, reason, true)) {
        {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalFsBlockedCount;
        }
        recordVhalAudit(opName, rawPath, "", "blocked", EACCES);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Layer 2: Synthetic popen & shell command translation
// ---------------------------------------------------------------------------
FILE *makeSyntheticPopenReadPipe(const std::string &content, int exitStatus) {
    int fds[2] = {-1, -1};
#ifdef __linux__
    if (::pipe2(fds, O_CLOEXEC) != 0) return nullptr;
#else
    if (::pipe(fds) != 0) return nullptr;
#endif
    if (!content.empty()) {
        size_t off = 0;
        while (off < content.size()) {
            ssize_t n = ::write(fds[1], content.data() + off, content.size() - off);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            off += static_cast<size_t>(n);
        }
    }
    ::close(fds[1]);
    FILE *fp = ::fdopen(fds[0], "r");
    if (!fp) {
        ::close(fds[0]);
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_syntheticPipes[fp] = SyntheticPipeInfo{exitStatus};
    }
    return fp;
}

FILE *makeSyntheticPopenWriteSink(int exitStatus) {
    const auto &rf = realLibc();
    FILE *fp = rf.fopen ? rf.fopen("/dev/null", "w") : ::fopen("/dev/null", "w");
    if (!fp) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_syntheticPipes[fp] = SyntheticPipeInfo{exitStatus};
    }
    return fp;
}

const std::string &resolvePreferredAlsaControl() {
    static std::once_flag sOnce;
    static std::string sCtrl;
    std::call_once(sOnce, []() {
        const auto &rf = realLibc();
        const auto &hal = activeDeviceProfile().hal;
        std::vector<std::string> cands;
        if (hal.alsaVolumeControl == "DAC Playback Volume") {
            cands.emplace_back("Master");
            cands.push_back(hal.alsaVolumeControl);
        } else if (!hal.alsaVolumeControl.empty()) {
            cands.push_back(hal.alsaVolumeControl);
            cands.emplace_back("Master");
        } else {
            cands.emplace_back("Master");
        }
        if (!hal.alsaFallbackControl.empty()) cands.push_back(hal.alsaFallbackControl);
        cands.emplace_back("Speaker");
        cands.emplace_back("PCM");
        for (const auto &c : cands) {
            std::string cmd = "amixer -c " + std::to_string(hal.alsaCard) +
                              " sget '" + c + "' >/dev/null 2>&1";
            int rc = rf.system ? rf.system(cmd.c_str()) : -1;
            if (rc == 0) {
                sCtrl = c;
                return;
            }
        }
        sCtrl = hal.alsaVolumeControl.empty() ? std::string("Master") : hal.alsaVolumeControl;
    });
    return sCtrl;
}

struct ShellRewriteResult {
    bool blocked = false;
    int exitCode = 0;
    std::string blockMessage;
    bool synthesized = false;
    std::string synthStdout;
    std::string rewrittenCmd;
};

ShellRewriteResult evaluateAndAdaptShellCommand(const std::string &rawCmd, const char *opName) {
    ShellRewriteResult res;
    if (rawCmd.empty()) return res;

    std::string work = rawCmd;
    if (work.find("kmssink") != std::string::npos ||
        work.find("mppvideodec rotation=") != std::string::npos) {
        std::string gstRewritten = rewriteGstPipelineForDevice(work);
        if (!gstRewritten.empty() && gstRewritten != work) {
            work = std::move(gstRewritten);
            res.rewrittenCmd = work;
            {
                std::lock_guard<std::mutex> lk(g_vhalMutex);
                ++g_vhalCmdRewrittenCount;
            }
            recordVhalAudit(opName, vhalTruncate(rawCmd, 96), vhalTruncate(work, 96), "rewritten", 0);
        }
    }

    if (isGuardrailEnabled()) {
        GuardrailVerdict v = classifyShellCommand(work, vhalCurrentAppId());
        if (v.blocked) {
            const bool enforcing = isGuardrailEnforcing();
            recordGuardrailEvent(vhalCurrentAppId(), v.category,
                                 std::string("vhal.") + opName,
                                 enforcing ? (v.neutralizeSuccess ? "sanitized" : "blocked") : "warned",
                                 vhalTruncate(v.target.empty() ? work : v.target, 160),
                                 v.reason);
            recordVhalAudit(opName, vhalTruncate(work, 120), v.category,
                            enforcing ? (v.neutralizeSuccess ? "sanitized" : "blocked") : "warned",
                            enforcing ? EPERM : 0);
            if (enforcing) {
                {
                    std::lock_guard<std::mutex> lk(g_vhalMutex);
                    ++g_vhalCmdBlockedCount;
                }
                res.blocked = true;
                res.exitCode = v.neutralizeSuccess ? 0 : 126;
                res.blockMessage = v.neutralizeSuccess
                                       ? ""
                                       : ("[OpenFalcon VHAL] Blocked: " + v.reason + "\n");
                return res;
            }
        }
    }

    // Synthesize `fbset ... /dev/fb0` when /dev/fb0 is virtualized
    if (work.find("fbset") != std::string::npos &&
        (work.find("/dev/fb0") != std::string::npos || work.find("/dev/graphics/fb0") != std::string::npos) &&
        shouldVirtualizeFb0()) {
        int w = 0, h = 0;
        getVfbGeometry(w, h);
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "mode \"%dx%d-60\"\n"
                      "    geometry %d %d %d %d 32\n"
                      "    timings 0 0 0 0 0 0 0\n"
                      "    rgba 8/16,8/8,8/0,8/24\n"
                      "endmode\n",
                      w, h, w, h, w, h * 2);
        res.synthesized = true;
        res.exitCode = 0;
        res.synthStdout = buf;
        {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalSynthesizedCount;
        }
        recordVhalAudit(opName, vhalTruncate(work, 96), "virtual:fbset", "synthesized", 0);
        return res;
    }

    // Synthesize `hal-audio-state` when binary is absent (e.g. P5 / Debian rootfs)
    if (work.find("hal-audio-state") != std::string::npos &&
        !realPathExecutable("/usr/bin/hal-audio-state") &&
        !realPathExecutable("/bin/hal-audio-state")) {
        res.synthesized = true;
        res.exitCode = 0;
        res.synthStdout = "speaker\n";
        {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalSynthesizedCount;
        }
        recordVhalAudit(opName, vhalTruncate(work, 96), "speaker", "synthesized", 0);
        return res;
    }

    // Semantic amixer interception: route volume queries/updates to DeviceHalHub when BT A2DP is active
    if (work.find("amixer") != std::string::npos) {
        auto &hal = DeviceHalHub::instance();
        const AudioRouteState route = hal.currentAudioRoute();
        if (route.kind == AudioOutputKind::BluetoothA2dp) {
            if (work.find("sset") != std::string::npos || work.find("cset") != std::string::npos) {
                int pct = -1;
                for (size_t i = 0; i < work.size(); ++i) {
                    if (work[i] == '%' && i > 0 && std::isdigit(static_cast<unsigned char>(work[i - 1]))) {
                        size_t j = i;
                        while (j > 0 && std::isdigit(static_cast<unsigned char>(work[j - 1]))) --j;
                        pct = std::clamp(std::atoi(work.substr(j, i - j).c_str()), 0, 100);
                        break;
                    }
                }
                if (pct >= 0) {
                    hal.setVolumePercent(pct);
                    res.synthesized = true;
                    res.synthStdout = "Simple mixer control 'Master',0\n  Front Left: Playback [" +
                                      std::to_string(pct) + "%]\n";
                    {
                        std::lock_guard<std::mutex> lk(g_vhalMutex);
                        ++g_vhalSynthesizedCount;
                    }
                    recordVhalAudit(opName, vhalTruncate(rawCmd, 96), "bluealsa:" + std::to_string(pct) + "%", "synthesized", 0);
                    return res;
                }
            } else if (work.find("sget") != std::string::npos || work.find("cget") != std::string::npos) {
                int pct = hal.getVolumePercent();
                res.synthesized = true;
                res.synthStdout = "Simple mixer control 'Master',0\n  Front Left: Playback [" +
                                  std::to_string(pct) + "%]\n";
                {
                    std::lock_guard<std::mutex> lk(g_vhalMutex);
                    ++g_vhalSynthesizedCount;
                }
                recordVhalAudit(opName, vhalTruncate(rawCmd, 96), "bluealsa:" + std::to_string(pct) + "%", "synthesized", 0);
                return res;
            }
        }
    }

    // Translate standalone `amixer ... 'Speaker'` / 'Headphone' when no `||` fallback exists
    if (work.find("amixer") != std::string::npos && work.find("||") == std::string::npos &&
        work.find("'Master'") == std::string::npos) {
        const std::string &prefCtrl = resolvePreferredAlsaControl();
        if (!prefCtrl.empty() && prefCtrl != "Speaker" &&
            (work.find("'Speaker'") != std::string::npos || work.find("\"Speaker\"") != std::string::npos)) {
            std::string replaced = work;
            for (const char *pat : {"'Speaker'", "\"Speaker\""}) {
                size_t pos = 0;
                std::string rep = "'" + prefCtrl + "'";
                while ((pos = replaced.find(pat, pos)) != std::string::npos) {
                    replaced.replace(pos, std::strlen(pat), rep);
                    pos += rep.size();
                }
            }
            if (replaced != work) {
                work = std::move(replaced);
                res.rewrittenCmd = work;
                {
                    std::lock_guard<std::mutex> lk(g_vhalMutex);
                    ++g_vhalCmdRewrittenCount;
                }
                recordVhalAudit(opName, vhalTruncate(rawCmd, 96), vhalTruncate(work, 96), "rewritten", 0);
            }
        }
    }

    if (res.rewrittenCmd.empty()) {
        recordVhalAudit(opName, vhalTruncate(rawCmd, 120), "", "ok", 0);
    }
    return res;
}

// ---------------------------------------------------------------------------
// GOT/PLT hook wrappers (called from patched third-party ELF modules)
// ---------------------------------------------------------------------------
void *vhal_dlsym(void *handle, const char *symbol) {
    return vhalLookupPluginDlsym(handle, symbol);
}

void *vhal_dlopen(const char *filename, int flag) {
    const auto &rf = realLibc();
    if (!rf.dlopen) return nullptr;
    void *h = rf.dlopen(filename, flag);
    if (g_inVhalHook || !h || !filename || !filename[0]) {
        return h;
    }
    ScopedVhalGuard guard;
    std::string canon = resolvePathReal(filename);
    if (!hasDirPrefix(canon, "/etc") &&
        !hasDirPrefix(canon, "/oem") &&
        !hasDirPrefix(canon, "/usr") &&
        !hasDirPrefix(canon, "/lib") &&
        !hasDirPrefix(canon, "/lib64") &&
        !hasDirPrefix(canon, "/userdisk/openfalcon/compat32-uclibc/lib") &&
        !hasDirPrefix(canon, "/userdisk/openfalcon/compat32-glibc/lib") &&
        canon.find("/compat32-uclibc/lib/") == std::string::npos &&
        canon.find("/compat32-glibc/lib/") == std::string::npos) {
        installPluginVhalHooks(canon);
    }
    return h;
}

FILE *vhal_popen(const char *command, const char *type) {
    const auto &rf = realLibc();
    if (!rf.popen) return nullptr;
    if (g_inVhalHook || !command || !command[0]) {
        return rf.popen(command, type);
    }
    ScopedVhalGuard guard;
    const bool writeMode = (type && type[0] == 'w');
    ShellRewriteResult r = evaluateAndAdaptShellCommand(command, "popen");
    if (r.blocked) {
        return writeMode ? makeSyntheticPopenWriteSink(r.exitCode)
                         : makeSyntheticPopenReadPipe(r.blockMessage, r.exitCode);
    }
    if (r.synthesized) {
        return writeMode ? makeSyntheticPopenWriteSink(r.exitCode)
                         : makeSyntheticPopenReadPipe(r.synthStdout, r.exitCode);
    }
    const char *execCmd = r.rewrittenCmd.empty() ? command : r.rewrittenCmd.c_str();
    return rf.popen(execCmd, type);
}

int vhal_pclose(FILE *stream) {
    const auto &rf = realLibc();
    if (!stream) return -1;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        auto it = g_syntheticPipes.find(stream);
        if (it != g_syntheticPipes.end()) {
            int st = (it->second.exitStatus & 0xff) << 8;
            g_syntheticPipes.erase(it);
            ::fclose(stream);
            return st;
        }
    }
    return rf.pclose ? rf.pclose(stream) : ::pclose(stream);
}

int vhal_system(const char *command) {
    const auto &rf = realLibc();
    if (!rf.system) return -1;
    if (g_inVhalHook || !command || !command[0]) {
        return rf.system(command);
    }
    ScopedVhalGuard guard;
    ShellRewriteResult r = evaluateAndAdaptShellCommand(command, "system");
    if (r.blocked) {
        return (r.exitCode & 0xff) << 8;
    }
    if (r.synthesized) {
        return 0;
    }
    const char *execCmd = r.rewrittenCmd.empty() ? command : r.rewrittenCmd.c_str();
    return rf.system(execCmd);
}

int runExecvCommon(bool usePath, const char *file, char *const argv[]) {
    const auto &rf = realLibc();
    if (!file || !argv) {
        errno = EINVAL;
        return -1;
    }
    if (!g_inVhalHook) {
        ScopedVhalGuard guard;
        std::string joined;
        for (int i = 0; i < 64 && argv[i]; ++i) {
            if (i > 0) joined.push_back(' ');
            joined += argv[i];
        }
        if (joined.empty()) joined = file;
        ShellRewriteResult r = evaluateAndAdaptShellCommand(joined, "exec");
        if (r.blocked) {
            errno = EPERM;
            return -1;
        }
        std::string base = file;
        size_t sl = base.rfind('/');
        if (sl != std::string::npos) base = base.substr(sl + 1);
        if (base == "amixer") {
            const std::string &prefCtrl = resolvePreferredAlsaControl();
            if (!prefCtrl.empty() && prefCtrl != "Speaker") {
                std::vector<const char *> patched;
                bool changed = false;
                for (int i = 0; i < 64 && argv[i]; ++i) {
                    if (std::strcmp(argv[i], "Speaker") == 0) {
                        patched.push_back(prefCtrl.c_str());
                        changed = true;
                    } else {
                        patched.push_back(argv[i]);
                    }
                }
                if (changed) {
                    patched.push_back(nullptr);
                    recordVhalAudit("exec", joined, "amixer:" + prefCtrl, "rewritten", 0);
                    return usePath
                               ? (rf.execvp ? rf.execvp(file, const_cast<char *const *>(patched.data())) : -1)
                               : (rf.execv ? rf.execv(file, const_cast<char *const *>(patched.data())) : -1);
                }
            }
        }
    }
    if (usePath) {
        return rf.execvp ? rf.execvp(file, argv) : ::execvp(file, argv);
    }
    return rf.execv ? rf.execv(file, argv) : ::execv(file, argv);
}

int vhal_execvp(const char *file, char *const argv[]) {
    return runExecvCommon(true, file, argv);
}

int vhal_execlp(const char *file, const char *arg, ...) {
    std::vector<char *> args;
    args.push_back(const_cast<char *>(arg));
    if (arg) {
        va_list ap;
        va_start(ap, arg);
        for (int i = 0; i < 63; ++i) {
            char *next = va_arg(ap, char *);
            args.push_back(next);
            if (!next) break;
        }
        va_end(ap);
    } else {
        args.push_back(nullptr);
    }
    return runExecvCommon(true, file, args.data());
}

int vhal_execl(const char *path, const char *arg, ...) {
    std::vector<char *> args;
    args.push_back(const_cast<char *>(arg));
    if (arg) {
        va_list ap;
        va_start(ap, arg);
        for (int i = 0; i < 63; ++i) {
            char *next = va_arg(ap, char *);
            args.push_back(next);
            if (!next) break;
        }
        va_end(ap);
    } else {
        args.push_back(nullptr);
    }
    return runExecvCommon(false, path, args.data());
}

bool endsWith(const std::string &s, const char *suf) {
    if (!suf) return false;
    size_t n = std::strlen(suf);
    return s.size() >= n && s.compare(s.size() - n, n, suf) == 0;
}

bool isEvdevTouchPath(const std::string &p) {
    return startsWith(p, "/dev/input/event") || startsWith(p, "/dev/input/by-path/");
}

bool isBacklightBrightnessPath(const std::string &p) {
    return startsWith(p, "/sys/class/backlight/") && endsWith(p, "/brightness");
}

bool isLedBrightnessPath(const std::string &p) {
    return startsWith(p, "/sys/class/leds/") && endsWith(p, "/brightness");
}

int readSiblingMaxBrightness(const std::string &brightnessPath) {
    size_t sl = brightnessPath.rfind('/');
    if (sl == std::string::npos) return 255;
    std::string maxPath = brightnessPath.substr(0, sl + 1) + "max_brightness";
    FILE *fp = realLibc().fopen ? realLibc().fopen(maxPath.c_str(), "r") : ::fopen(maxPath.c_str(), "r");
    int maxV = 255;
    if (fp) {
        char buf[32]{};
        if (std::fgets(buf, sizeof(buf), fp)) {
            int parsed = std::atoi(buf);
            if (parsed > 0) maxV = parsed;
        }
        if (realLibc().fclose) realLibc().fclose(fp);
        else ::fclose(fp);
    }
    return std::max(1, maxV);
}

int openVirtualEvdevFd(const std::string &rawPath) {
    int pfd[2] = {-1, -1};
#ifdef O_NONBLOCK
    if (::pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) return -1;
#else
    if (::pipe(pfd) != 0) return -1;
    (void)::fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    (void)::fcntl(pfd[1], F_SETFL, O_NONBLOCK);
#endif
    VirtualEvdevEntry ent;
    ent.readFd = pfd[0];
    ent.writeFd = pfd[1];
    ent.ownerAppId = vhalCurrentAppId();
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_vhalEvdevFds[pfd[0]] = std::move(ent);
        g_hasOpenVhalEvdev.store(true, std::memory_order_release);
        ++g_vhalVirtualizedCount;
    }
    recordVhalAudit("open", rawPath, "virtual:evdev", "virtualized", 0);
    return pfd[0];
}

bool handleSysfsSemanticWrite(const TrackedSysfsEntry &ent, const void *buf, size_t count) {
    if (!buf || count == 0) return false;
    std::string valStr(static_cast<const char *>(buf), std::min<size_t>(count, 64));
    int rawVal = std::atoi(valStr.c_str());
    if (ent.kind == TrackedSysfsKind::Backlight) {
        int maxV = std::max(1, ent.maxVal);
        int pct = std::clamp(static_cast<int>(std::lround((static_cast<double>(rawVal) * 100.0) / static_cast<double>(maxV))),
                             1, 100);
        DeviceHalHub::instance().setBrightnessPercent(pct);
        {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalVirtualizedCount;
        }
        recordVhalAudit("write", ent.sourcePath, "DeviceHalHub:brightness=" + std::to_string(pct) + "%", "virtualized", 0);
        return true;
    }
    if (ent.kind == TrackedSysfsKind::Led && rawVal > 0 && !ent.realPath.empty() && !ent.ownerAppId.empty()) {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        auto key = std::make_pair(ent.ownerAppId, ent.realPath);
        if (std::find(g_vhalDirtyLeds.begin(), g_vhalDirtyLeds.end(), key) == g_vhalDirtyLeds.end()) {
            g_vhalDirtyLeds.push_back(std::move(key));
        }
    }
    return false;
}

int handleOpenPathCommon(const char *path, int oflag, mode_t mode, bool hasMode, bool isOpen64, int dirfd = -1, bool isOpenAt = false) {
    const auto &rf = realLibc();
    auto forwardReal = [&](const char *target) -> int {
        if (isOpenAt && rf.openat) {
            return hasMode ? rf.openat(dirfd, target, oflag, mode) : rf.openat(dirfd, target, oflag);
        }
        if (isOpen64 && rf.open64) {
            return hasMode ? rf.open64(target, oflag, mode) : rf.open64(target, oflag);
        }
        if (rf.open) {
            return hasMode ? rf.open(target, oflag, mode) : rf.open(target, oflag);
        }
        errno = ENOSYS;
        return -1;
    };

    if (g_inVhalHook || !path || !path[0]) {
        return forwardReal(path);
    }

    const std::string lexPath = canonicalizeVhalPath(path);
    const bool writeIntent = isWriteIntentOflag(oflag);
    const bool evdevProbe = !g_vhalSubEngineMode.load(std::memory_order_acquire) && isEvdevTouchPath(lexPath);
    const bool blWrite = writeIntent && isBacklightBrightnessPath(lexPath);
    const bool ledWrite = writeIntent && isLedBrightnessPath(lexPath);
    const bool cfgProbe = !writeIntent && shouldVirtualizeFb0() && isMiniappCfgPath(lexPath);
    const bool hwProbe = isHardwareProbePath(path);
    if (!writeIntent && !hwProbe && !evdevProbe && !cfgProbe) {
        return forwardReal(path);
    }

    ScopedVhalGuard guard;
    if (cfgProbe) {
        int cfd = openVirtualMiniappCfgFd();
        if (cfd >= 0) {
            recordVhalAudit("open", path, "memfd:of-vhal-cfg", "virtualized", 0);
            return cfd;
        }
    }
    if (evdevProbe) {
        int efd = openVirtualEvdevFd(path);
        if (efd >= 0) return efd;
    }
    if (isFbDevicePath(path) && shouldVirtualizeFb0()) {
        int fd = openVirtualFbFd(path);
        if (fd >= 0) return fd;
    }
    if (blWrite) {
        int fd = forwardReal("/dev/null");
        if (fd >= 0) {
            TrackedSysfsEntry ent;
            ent.kind = TrackedSysfsKind::Backlight;
            ent.sourcePath = lexPath;
            ent.maxVal = readSiblingMaxBrightness(lexPath);
            ent.ownerAppId = vhalCurrentAppId();
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            g_vhalSysfsFds[fd] = std::move(ent);
        }
        return fd;
    }

    if (writeIntent && (!isOpenAt || path[0] == '/') && !ledWrite) {
        if (!checkFsWriteGuard(path, "open")) {
            errno = EACCES;
            return -1;
        }
    }

    std::string remapped = tryRemapSysfsPath(path);
    const char *eff = remapped.empty() ? path : remapped.c_str();
    int ret = forwardReal(eff);
    int savedErr = errno;

    if (ret >= 0 && ledWrite) {
        TrackedSysfsEntry ent;
        ent.kind = TrackedSysfsKind::Led;
        ent.sourcePath = lexPath;
        ent.realPath = eff;
        ent.ownerAppId = vhalCurrentAppId();
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_vhalSysfsFds[ret] = std::move(ent);
    }
    if (!remapped.empty()) {
        if (ret >= 0) {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalRemappedCount;
        }
        recordVhalAudit("open", path, remapped, ret >= 0 ? "remapped" : "failed", ret >= 0 ? 0 : savedErr);
    } else if (hwProbe && ret < 0) {
        recordVhalAudit("open", path, "", "failed", savedErr);
    }
    errno = savedErr;
    return ret;
}

int vhal_open(const char *path, int oflag, ...) {
    mode_t mode = 0;
    const bool hasMode = (oflag & O_CREAT) != 0 || (O_TMPFILE != 0 && (oflag & O_TMPFILE) == O_TMPFILE);
    if (hasMode) {
        va_list ap;
        va_start(ap, oflag);
        mode = static_cast<mode_t>(va_arg(ap, unsigned int));
        va_end(ap);
    }
    return handleOpenPathCommon(path, oflag, mode, hasMode, false);
}

int vhal_open64(const char *path, int oflag, ...) {
    mode_t mode = 0;
    const bool hasMode = (oflag & O_CREAT) != 0 || (O_TMPFILE != 0 && (oflag & O_TMPFILE) == O_TMPFILE);
    if (hasMode) {
        va_list ap;
        va_start(ap, oflag);
        mode = static_cast<mode_t>(va_arg(ap, unsigned int));
        va_end(ap);
    }
    return handleOpenPathCommon(path, oflag, mode, hasMode, true);
}

int vhal_openat(int dirfd, const char *path, int oflag, ...) {
    mode_t mode = 0;
    const bool hasMode = (oflag & O_CREAT) != 0 || (O_TMPFILE != 0 && (oflag & O_TMPFILE) == O_TMPFILE);
    if (hasMode) {
        va_list ap;
        va_start(ap, oflag);
        mode = static_cast<mode_t>(va_arg(ap, unsigned int));
        va_end(ap);
    }
    return handleOpenPathCommon(path, oflag, mode, hasMode, false, dirfd, true);
}

FILE *handleFopenCommon(const char *path, const char *mode, bool is64) {
    const auto &rf = realLibc();
    auto forwardReal = [&](const char *target) -> FILE * {
        if (is64 && rf.fopen64) return rf.fopen64(target, mode);
        if (rf.fopen) return rf.fopen(target, mode);
        errno = ENOSYS;
        return nullptr;
    };

    if (g_inVhalHook || !path || !path[0]) {
        return forwardReal(path);
    }
    const std::string lexPath = canonicalizeVhalPath(path);
    const bool writeIntent = isWriteIntentMode(mode);
    const bool blWrite = writeIntent && isBacklightBrightnessPath(lexPath);
    const bool ledWrite = writeIntent && isLedBrightnessPath(lexPath);
    const bool cfgProbe = !writeIntent && shouldVirtualizeFb0() && isMiniappCfgPath(lexPath);
    const bool hwProbe = isHardwareProbePath(path);
    if (!writeIntent && !hwProbe && !cfgProbe) {
        return forwardReal(path);
    }

    ScopedVhalGuard guard;
    if (cfgProbe) {
        int cfd = openVirtualMiniappCfgFd();
        if (cfd >= 0) {
            FILE *fp = ::fdopen(cfd, mode ? mode : "r");
            if (fp) {
                recordVhalAudit("fopen", path, "memfd:of-vhal-cfg", "virtualized", 0);
                return fp;
            }
            ::close(cfd);
        }
    }
    if (isFbDevicePath(path) && shouldVirtualizeFb0()) {
        int fd = openVirtualFbFd(path);
        if (fd >= 0) {
            FILE *fp = ::fdopen(fd, mode ? mode : "r+");
            if (fp) return fp;
            ::close(fd);
        }
    }
    if (blWrite) {
        FILE *fp = forwardReal("/dev/null");
        if (fp) {
            TrackedSysfsEntry ent;
            ent.kind = TrackedSysfsKind::Backlight;
            ent.sourcePath = lexPath;
            ent.maxVal = readSiblingMaxBrightness(lexPath);
            ent.ownerAppId = vhalCurrentAppId();
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            g_vhalSysfsFiles[fp] = std::move(ent);
        }
        return fp;
    }

    if (writeIntent && !ledWrite && !checkFsWriteGuard(path, "fopen")) {
        errno = EACCES;
        return nullptr;
    }

    std::string remapped = tryRemapSysfsPath(path);
    const char *eff = remapped.empty() ? path : remapped.c_str();
    FILE *ret = forwardReal(eff);
    int savedErr = errno;
    if (ret && ledWrite) {
        TrackedSysfsEntry ent;
        ent.kind = TrackedSysfsKind::Led;
        ent.sourcePath = lexPath;
        ent.realPath = eff;
        ent.ownerAppId = vhalCurrentAppId();
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_vhalSysfsFiles[ret] = std::move(ent);
    }
    if (!remapped.empty()) {
        if (ret != nullptr) {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalRemappedCount;
        }
        recordVhalAudit("fopen", path, remapped, ret ? "remapped" : "failed", ret ? 0 : savedErr);
    } else if (hwProbe && !ret) {
        recordVhalAudit("fopen", path, "", "failed", savedErr);
    }
    errno = savedErr;
    return ret;
}

FILE *vhal_fopen(const char *path, const char *mode) {
    return handleFopenCommon(path, mode, false);
}

FILE *vhal_fopen64(const char *path, const char *mode) {
    return handleFopenCommon(path, mode, true);
}

template <typename Fn>
int handleStatCommon(const char *opName, const char *path, Fn forwardFn) {
    if (g_inVhalHook || !path || !path[0]) {
        return forwardFn(path);
    }
    const bool hwProbe = isHardwareProbePath(path);
    if (!hwProbe) {
        return forwardFn(path);
    }
    ScopedVhalGuard guard;
    if (isFbDevicePath(path) && shouldVirtualizeFb0()) {
        recordVhalAudit(opName, path, "/dev/null", "virtualized", 0);
        return forwardFn("/dev/null");
    }
    std::string remapped = tryRemapSysfsPath(path);
    const char *eff = remapped.empty() ? path : remapped.c_str();
    int ret = forwardFn(eff);
    int savedErr = errno;
    if (!remapped.empty()) {
        if (ret == 0) {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalRemappedCount;
        }
        recordVhalAudit(opName, path, remapped, ret == 0 ? "remapped" : "failed", ret == 0 ? 0 : savedErr);
    } else if (ret != 0) {
        recordVhalAudit(opName, path, "", "failed", savedErr);
    }
    errno = savedErr;
    return ret;
}

int vhal_stat(const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("stat", path, [&](const char *p) {
        if (rf.stat) return rf.stat(p, buf);
        if (rf.xstat) return rf.xstat(0, p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal___xstat(int ver, const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("stat", path, [&](const char *p) {
        if (rf.xstat) return rf.xstat(ver, p, buf);
        if (rf.stat) return rf.stat(p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal_stat64(const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("stat64", path, [&](const char *p) {
        if (rf.stat64) return rf.stat64(p, buf);
        if (rf.xstat64) return rf.xstat64(0, p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal___xstat64(int ver, const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("stat64", path, [&](const char *p) {
        if (rf.xstat64) return rf.xstat64(ver, p, buf);
        if (rf.stat64) return rf.stat64(p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal_lstat(const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("lstat", path, [&](const char *p) {
        if (rf.lstat) return rf.lstat(p, buf);
        if (rf.lxstat) return rf.lxstat(0, p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal___lxstat(int ver, const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("lstat", path, [&](const char *p) {
        if (rf.lxstat) return rf.lxstat(ver, p, buf);
        if (rf.lstat) return rf.lstat(p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal_lstat64(const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("lstat64", path, [&](const char *p) {
        if (rf.lstat64) return rf.lstat64(p, buf);
        if (rf.lxstat64) return rf.lxstat64(0, p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal___lxstat64(int ver, const char *path, void *buf) {
    const auto &rf = realLibc();
    return handleStatCommon("lstat64", path, [&](const char *p) {
        if (rf.lxstat64) return rf.lxstat64(ver, p, buf);
        if (rf.lstat64) return rf.lstat64(p, buf);
        errno = ENOSYS;
        return -1;
    });
}

int vhal_access(const char *path, int amode) {
    const auto &rf = realLibc();
    auto forwardReal = [&](const char *p) -> int {
        return rf.access ? rf.access(p, amode) : ::access(p, amode);
    };
    if (g_inVhalHook || !path || !path[0]) {
        return forwardReal(path);
    }
    const bool hwProbe = isHardwareProbePath(path);
    if (!hwProbe) {
        return forwardReal(path);
    }
    ScopedVhalGuard guard;
    if (isFbDevicePath(path) && shouldVirtualizeFb0()) {
        recordVhalAudit("access", path, "virtual:fb0", "virtualized", 0);
        return 0;
    }
    std::string remapped = tryRemapSysfsPath(path);
    const char *eff = remapped.empty() ? path : remapped.c_str();
    int ret = forwardReal(eff);
    int savedErr = errno;
    if (!remapped.empty()) {
        if (ret == 0) {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            ++g_vhalRemappedCount;
        }
        recordVhalAudit("access", path, remapped, ret == 0 ? "remapped" : "failed", ret == 0 ? 0 : savedErr);
    } else if (ret != 0) {
        recordVhalAudit("access", path, "", "failed", savedErr);
    }
    errno = savedErr;
    return ret;
}

int vhal_ioctl(int fd, unsigned long request, ...) {
    va_list ap;
    va_start(ap, request);
    void *argPtr = va_arg(ap, void *);
    va_end(ap);

    const auto &rf = realLibc();
    if (g_inVhalHook) {
        return rf.ioctl ? rf.ioctl(fd, request, argPtr) : -1;
    }
    ScopedVhalGuard guard;

    bool isVfbFd = false;
    bool isEvdevFd = false;
    int w = 0, h = 0;
    uint32_t curY = 0;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        isVfbFd = g_vfbOpenFds.count(fd) > 0;
        isEvdevFd = g_vhalEvdevFds.count(fd) > 0;
        if (isVfbFd || isEvdevFd) {
            const auto &prof = activeDeviceProfile();
            w = (g_vfbWidth > 0) ? g_vfbWidth : ((prof.screenWidth > 0) ? prof.screenWidth : 800);
            h = (g_vfbHeight > 0) ? g_vfbHeight : ((prof.screenHeight > 0) ? prof.screenHeight : 254);
            curY = g_vfbYOffset;
        }
    }

    if (isEvdevFd && _IOC_TYPE(request) == 'E') {
        const unsigned int nr = _IOC_NR(request);
        const size_t sz = _IOC_SIZE(request);
        if (request == EVIOCGVERSION && argPtr) {
            *static_cast<int *>(argPtr) = EV_VERSION;
            return 0;
        }
        if (request == EVIOCGID && argPtr) {
            auto *id = static_cast<struct input_id *>(argPtr);
            std::memset(id, 0, sizeof(*id));
            id->bustype = BUS_VIRTUAL;
            return 0;
        }
        if (nr == 0x06 && argPtr && sz > 0) { // EVIOCGNAME(len)
            const char *vname = "openfalcon-vtouch";
            size_t cp = std::min(sz - 1, std::strlen(vname));
            std::memcpy(argPtr, vname, cp);
            static_cast<char *>(argPtr)[cp] = '\0';
            return static_cast<int>(cp);
        }
        if (nr >= 0x20 && nr < 0x40 && argPtr && sz > 0) { // EVIOCGBIT(ev, len)
            std::memset(argPtr, 0, sz);
            auto setBit = [&](unsigned int bit) {
                size_t byteIdx = bit / 8;
                if (byteIdx < sz) {
                    static_cast<uint8_t *>(argPtr)[byteIdx] |= static_cast<uint8_t>(1u << (bit % 8));
                }
            };
            unsigned int ev = nr - 0x20;
            if (ev == 0) {
                setBit(EV_SYN);
                setBit(EV_KEY);
                setBit(EV_ABS);
            } else if (ev == EV_KEY) {
                setBit(BTN_TOUCH);
            } else if (ev == EV_ABS) {
                setBit(ABS_X);
                setBit(ABS_Y);
                setBit(ABS_MT_SLOT);
                setBit(ABS_MT_POSITION_X);
                setBit(ABS_MT_POSITION_Y);
                setBit(ABS_MT_TRACKING_ID);
            }
            return static_cast<int>(sz);
        }
        if (nr >= 0x40 && nr < 0x80 && argPtr && sz >= sizeof(struct input_absinfo)) { // EVIOCGABS(abs)
            auto *absInfo = static_cast<struct input_absinfo *>(argPtr);
            std::memset(absInfo, 0, sizeof(*absInfo));
            unsigned int absCode = nr - 0x40;
            if (absCode == ABS_X || absCode == ABS_MT_POSITION_X) {
                absInfo->maximum = std::max(1, w - 1);
                absInfo->resolution = 1;
            } else if (absCode == ABS_Y || absCode == ABS_MT_POSITION_Y) {
                absInfo->maximum = std::max(1, h - 1);
                absInfo->resolution = 1;
            } else if (absCode == ABS_MT_TRACKING_ID) {
                absInfo->maximum = 65535;
            }
            return 0;
        }
        return 0;
    }

    if (isVfbFd) {
        if (request == FBIOGET_FSCREENINFO && argPtr) {
            auto *finfo = static_cast<struct fb_fix_screeninfo *>(argPtr);
            std::memset(finfo, 0, sizeof(*finfo));
            std::snprintf(finfo->id, sizeof(finfo->id), "of_vfb0");
            finfo->line_length = static_cast<uint32_t>(w * 4);
            finfo->smem_len = finfo->line_length * static_cast<uint32_t>(h * 2);
            finfo->type = FB_TYPE_PACKED_PIXELS;
            finfo->visual = FB_VISUAL_TRUECOLOR;
            finfo->ypanstep = 1;
            return 0;
        }
        if (request == FBIOGET_VSCREENINFO && argPtr) {
            auto *vinfo = static_cast<struct fb_var_screeninfo *>(argPtr);
            std::memset(vinfo, 0, sizeof(*vinfo));
            vinfo->xres = static_cast<uint32_t>(w);
            vinfo->yres = static_cast<uint32_t>(h);
            vinfo->xres_virtual = static_cast<uint32_t>(w);
            vinfo->yres_virtual = static_cast<uint32_t>(h * 2);
            vinfo->xoffset = 0;
            vinfo->yoffset = curY;
            vinfo->bits_per_pixel = 32;
            vinfo->red = {16, 8, 0};
            vinfo->green = {8, 8, 0};
            vinfo->blue = {0, 8, 0};
            vinfo->transp = {24, 8, 0};
            vinfo->activate = FB_ACTIVATE_NOW;
            return 0;
        }
        if ((request == FBIOPUT_VSCREENINFO || request == FBIOPAN_DISPLAY) && argPtr) {
            const auto *vinfo = static_cast<const struct fb_var_screeninfo *>(argPtr);
            uint32_t maxY = (h > 0) ? static_cast<uint32_t>(h) : 0U;
            uint32_t newY = (vinfo->yoffset <= maxY) ? vinfo->yoffset : 0U;
            VhalFbUpdateCallback cb;
            {
                std::lock_guard<std::mutex> lk(g_vhalMutex);
                g_vfbYOffset = newY;
                cb = g_vfbUpdateCb;
            }
            if (cb) cb(newY);
            return 0;
        }
        if (request == FBIO_WAITFORVSYNC) {
            ::usleep(16000);
            return 0;
        }
        if (request == FBIOBLANK || ((request >> 8) & 0xff) == 'F') {
            return 0;
        }
    }

    if (request == EVIOCGRAB) {
        int grabFlag = static_cast<int>(reinterpret_cast<uintptr_t>(argPtr));
        if (grabFlag != 0 && isGuardrailEnabled() &&
            (guardrailCategoryFlags() & kGuardProtectInputGrab) != 0) {
            const bool enforcing = isGuardrailEnforcing();
            recordGuardrailEvent(vhalCurrentAppId(), "input_grab", "vhal.ioctl",
                                 enforcing ? "sanitized" : "warned",
                                 "EVIOCGRAB", "Blocked exclusive evdev EVIOCGRAB ioctl");
            recordVhalAudit("ioctl", "EVIOCGRAB", "", enforcing ? "blocked" : "warned", 0);
            if (enforcing) {
                return 0;
            }
        }
    }

    return rf.ioctl ? rf.ioctl(fd, request, argPtr) : -1;
}

ssize_t vhal_write(int fd, const void *buf, size_t count) {
    const auto &rf = realLibc();
    if (!g_inVhalHook && fd >= 0 && buf && count > 0) {
        TrackedSysfsEntry ent;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            auto it = g_vhalSysfsFds.find(fd);
            if (it != g_vhalSysfsFds.end()) {
                ent = it->second;
                found = true;
            }
        }
        if (found) {
            ScopedVhalGuard guard;
            if (handleSysfsSemanticWrite(ent, buf, count)) {
                return static_cast<ssize_t>(count);
            }
        }
    }
    return rf.write ? rf.write(fd, buf, count) : ::write(fd, buf, count);
}

size_t vhal_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream) {
    const auto &rf = realLibc();
    if (!g_inVhalHook && stream && ptr && size > 0 && nmemb > 0) {
        TrackedSysfsEntry ent;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_vhalMutex);
            auto it = g_vhalSysfsFiles.find(stream);
            if (it != g_vhalSysfsFiles.end()) {
                ent = it->second;
                found = true;
            }
        }
        if (found) {
            ScopedVhalGuard guard;
            if (handleSysfsSemanticWrite(ent, ptr, size * nmemb)) {
                return nmemb;
            }
        }
    }
    return rf.fwrite ? rf.fwrite(ptr, size, nmemb, stream) : std::fwrite(ptr, size, nmemb, stream);
}

int vhal_fclose(FILE *stream) {
    const auto &rf = realLibc();
    if (stream) {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_vhalSysfsFiles.erase(stream);
    }
    return rf.fclose ? rf.fclose(stream) : std::fclose(stream);
}

int vhal_snd_pcm_open(snd_pcm_t **pcm, const char *name, int stream, int mode) {
    auto &alsa = AlsaDyn::instance();
    const char *effName = name;
    std::string btRoutePcm;
    if (stream == OF_SND_PCM_STREAM_PLAYBACK) {
        const AudioRouteState route = DeviceHalHub::instance().currentAudioRoute();
        if (route.kind == AudioOutputKind::BluetoothA2dp && !route.alsaPcm.empty()) {
            const std::string orig = name ? std::string(name) : std::string("default");
            if (orig.empty() || orig == "default" || orig == "sysdefault" || orig == "speaker" ||
                orig == "hw:0,0" || orig == "plughw:0,0" || orig == "hw:1,0" || orig == "plughw:1,0") {
                btRoutePcm = route.alsaPcm;
                effName = btRoutePcm.c_str();
                recordVhalAudit("snd_pcm_open", orig, btRoutePcm, "rewritten", 0);
            }
        }
    }
    if (alsa.snd_pcm_open) {
        return alsa.snd_pcm_open(pcm, effName, stream, mode);
    }
    using Fn = int (*)(snd_pcm_t **, const char *, int, int);
    static Fn sReal = reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, "snd_pcm_open"));
    if (sReal) return sReal(pcm, effName, stream, mode);
    return -ENOSYS;
}

int vhal_close(int fd) {
    const auto &rf = realLibc();
    bool closedLastVfb = false;
    int evdevWriteToClose = -1;
    VhalFbActiveCallback activeCb;
    if (fd >= 0) {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        g_vhalSysfsFds.erase(fd);
        auto evIt = g_vhalEvdevFds.find(fd);
        if (evIt != g_vhalEvdevFds.end()) {
            evdevWriteToClose = evIt->second.writeFd;
            g_vhalEvdevFds.erase(evIt);
            g_hasOpenVhalEvdev.store(!g_vhalEvdevFds.empty(), std::memory_order_release);
        }
        auto it = g_vfbOpenFds.find(fd);
        if (it != g_vfbOpenFds.end()) {
            g_vfbOpenFds.erase(it);
            if (g_vfbOpenFds.empty()) {
                g_vfbYOffset = 0;
                closedLastVfb = true;
                activeCb = g_vfbActiveCb;
            }
        }
    }
    int ret = rf.close ? rf.close(fd) : ::close(fd);
    if (evdevWriteToClose >= 0) {
        if (rf.close) rf.close(evdevWriteToClose);
        else ::close(evdevWriteToClose);
    }
    if (closedLastVfb && activeCb) {
        activeCb(false);
    }
    return ret;
}

// ---------------------------------------------------------------------------
// Unified ELF GOT/PLT patcher
// ---------------------------------------------------------------------------
#if defined(__linux__)
#if defined(__LP64__) || defined(_LP64) || UINTPTR_MAX == 0xffffffffffffffffULL
using VhalElfSym  = Elf64_Sym;
using VhalElfRel  = Elf64_Rel;
using VhalElfRela = Elf64_Rela;
using VhalElfDyn  = Elf64_Dyn;
using VhalElfPhdr = Elf64_Phdr;
using VhalElfAddr = Elf64_Addr;
#define VHAL_ELF_R_SYM(i) ELF64_R_SYM(i)
#else
using VhalElfSym  = Elf32_Sym;
using VhalElfRel  = Elf32_Rel;
using VhalElfRela = Elf32_Rela;
using VhalElfDyn  = Elf32_Dyn;
using VhalElfPhdr = Elf32_Phdr;
using VhalElfAddr = Elf32_Addr;
#define VHAL_ELF_R_SYM(i) ELF32_R_SYM(i)
#endif

struct VhalHookSlotSpec {
    const char *symName;
    void *replacement;
};

const std::vector<VhalHookSlotSpec> &vhalHookTable(bool fsAndOpenOnly) {
    static const std::vector<VhalHookSlotSpec> kFull = {
        {"dlsym",      reinterpret_cast<void *>(&vhal_dlsym)},
        {"dlopen",     reinterpret_cast<void *>(&vhal_dlopen)},
        {"popen",      reinterpret_cast<void *>(&vhal_popen)},
        {"pclose",     reinterpret_cast<void *>(&vhal_pclose)},
        {"system",     reinterpret_cast<void *>(&vhal_system)},
        {"execvp",     reinterpret_cast<void *>(&vhal_execvp)},
        {"execlp",     reinterpret_cast<void *>(&vhal_execlp)},
        {"execl",      reinterpret_cast<void *>(&vhal_execl)},
        {"open",       reinterpret_cast<void *>(&vhal_open)},
        {"open64",     reinterpret_cast<void *>(&vhal_open64)},
        {"openat",     reinterpret_cast<void *>(&vhal_openat)},
        {"fopen",      reinterpret_cast<void *>(&vhal_fopen)},
        {"fopen64",    reinterpret_cast<void *>(&vhal_fopen64)},
        {"stat",       reinterpret_cast<void *>(&vhal_stat)},
        {"__xstat",    reinterpret_cast<void *>(&vhal___xstat)},
        {"stat64",     reinterpret_cast<void *>(&vhal_stat64)},
        {"__xstat64",  reinterpret_cast<void *>(&vhal___xstat64)},
        {"lstat",      reinterpret_cast<void *>(&vhal_lstat)},
        {"__lxstat",   reinterpret_cast<void *>(&vhal___lxstat)},
        {"lstat64",    reinterpret_cast<void *>(&vhal_lstat64)},
        {"__lxstat64", reinterpret_cast<void *>(&vhal___lxstat64)},
        {"access",       reinterpret_cast<void *>(&vhal_access)},
        {"ioctl",        reinterpret_cast<void *>(&vhal_ioctl)},
        {"write",        reinterpret_cast<void *>(&vhal_write)},
        {"fwrite",       reinterpret_cast<void *>(&vhal_fwrite)},
        {"fclose",       reinterpret_cast<void *>(&vhal_fclose)},
        {"close",        reinterpret_cast<void *>(&vhal_close)},
        {"snd_pcm_open", reinterpret_cast<void *>(&vhal_snd_pcm_open)},
    };
    static const std::vector<VhalHookSlotSpec> kFsOnly = {
        {"open",       reinterpret_cast<void *>(&vhal_open)},
        {"open64",     reinterpret_cast<void *>(&vhal_open64)},
        {"openat",     reinterpret_cast<void *>(&vhal_openat)},
        {"fopen",      reinterpret_cast<void *>(&vhal_fopen)},
        {"fopen64",    reinterpret_cast<void *>(&vhal_fopen64)},
        {"stat",       reinterpret_cast<void *>(&vhal_stat)},
        {"__xstat",    reinterpret_cast<void *>(&vhal___xstat)},
        {"stat64",     reinterpret_cast<void *>(&vhal_stat64)},
        {"__xstat64",  reinterpret_cast<void *>(&vhal___xstat64)},
        {"lstat",      reinterpret_cast<void *>(&vhal_lstat)},
        {"__lxstat",   reinterpret_cast<void *>(&vhal___lxstat)},
        {"lstat64",    reinterpret_cast<void *>(&vhal_lstat64)},
        {"__lxstat64", reinterpret_cast<void *>(&vhal___lxstat64)},
        {"access",     reinterpret_cast<void *>(&vhal_access)},
    };
    return fsAndOpenOnly ? kFsOnly : kFull;
}

struct VhalGotPatchCtx {
    std::string targetCanon;
    std::string targetBase;
    bool matchSubEngineStdcpp = false;
    int patchedSlots = 0;
};

int dlIteratePatchVhalCb(struct dl_phdr_info *info, size_t /*size*/, void *data) {
    if (!info || !info->dlpi_name || !info->dlpi_name[0] || !data) return 0;
    auto *pctx = static_cast<VhalGotPatchCtx *>(data);

    std::string curName(info->dlpi_name);
    std::string curCanon = resolvePathReal(curName);
    size_t sl = curName.rfind('/');
    std::string curBase = (sl == std::string::npos) ? curName : curName.substr(sl + 1);

    bool matchedPrimary = (curCanon == pctx->targetCanon || curName == pctx->targetCanon ||
                           curBase == pctx->targetBase);
    bool matchedStdcpp = pctx->matchSubEngineStdcpp &&
                         (curBase == "libstdc++.so.6" || curBase.rfind("libstdc++.so.", 0) == 0);
    if (!matchedPrimary && !matchedStdcpp) return 0;

    // Never patch shared OS/vendor libs outside third-party apps (except compat32 stdc++ in sub-engine)
    if (!matchedStdcpp &&
        (hasDirPrefix(curCanon, "/etc") || hasDirPrefix(curCanon, "/oem") ||
         hasDirPrefix(curCanon, "/usr") || hasDirPrefix(curCanon, "/lib") ||
         hasDirPrefix(curCanon, "/lib64"))) {
        return 0;
    }

    const VhalElfDyn *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const VhalElfPhdr &ph = info->dlpi_phdr[i];
        if (ph.p_type == PT_DYNAMIC) {
            dyn = reinterpret_cast<const VhalElfDyn *>(info->dlpi_addr + ph.p_vaddr);
            break;
        }
    }
    if (!dyn) return 0;

    VhalElfAddr strtabAddr = 0;
    VhalElfAddr symtabAddr = 0;
    VhalElfAddr jmprelAddr = 0;
    size_t jmprelSize = 0;
    VhalElfAddr pltrelType = DT_RELA;
    VhalElfAddr relaAddr = 0;
    size_t relaSize = 0;
    VhalElfAddr relAddr = 0;
    size_t relSize = 0;

    auto normAddr = [&](VhalElfAddr val) -> VhalElfAddr {
        if (val == 0) return 0;
        return (val < info->dlpi_addr) ? (info->dlpi_addr + val) : val;
    };

    for (const VhalElfDyn *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_STRTAB:   strtabAddr = normAddr(d->d_un.d_ptr); break;
            case DT_SYMTAB:   symtabAddr = normAddr(d->d_un.d_ptr); break;
            case DT_JMPREL:   jmprelAddr = normAddr(d->d_un.d_ptr); break;
            case DT_PLTRELSZ: jmprelSize = static_cast<size_t>(d->d_un.d_val); break;
            case DT_PLTREL:   pltrelType = static_cast<VhalElfAddr>(d->d_un.d_val); break;
            case DT_RELA:     relaAddr   = normAddr(d->d_un.d_ptr); break;
            case DT_RELASZ:   relaSize   = static_cast<size_t>(d->d_un.d_val); break;
            case DT_REL:      relAddr    = normAddr(d->d_un.d_ptr); break;
            case DT_RELSZ:    relSize    = static_cast<size_t>(d->d_un.d_val); break;
            default: break;
        }
    }
    if (!strtabAddr || !symtabAddr) return 0;

    const char *strtab = reinterpret_cast<const char *>(strtabAddr);
    const VhalElfSym *symtab = reinterpret_cast<const VhalElfSym *>(symtabAddr);
    const long pageSz = ::sysconf(_SC_PAGESIZE);
    const size_t pageBytes = static_cast<size_t>(pageSz > 0 ? pageSz : 4096);
    const uintptr_t pageMask = ~(static_cast<uintptr_t>(pageBytes) - 1);
    const auto &table = vhalHookTable(!matchedPrimary && matchedStdcpp);

    auto patchSlot = [&](VhalElfAddr rOffset, unsigned long rSym) {
        if (rSym == 0) return;
        const VhalElfSym &sym = symtab[rSym];
        const char *sname = strtab + sym.st_name;
        if (!sname || !sname[0]) return;
        for (const auto &spec : table) {
            if (std::strcmp(sname, spec.symName) == 0) {
                void **slot = reinterpret_cast<void **>(info->dlpi_addr + rOffset);
                uintptr_t page = reinterpret_cast<uintptr_t>(slot) & pageMask;
                if (::mprotect(reinterpret_cast<void *>(page), pageBytes,
                               PROT_READ | PROT_WRITE) == 0) {
                    *slot = spec.replacement;
                    ++pctx->patchedSlots;
                }
                break;
            }
        }
    };

    if (jmprelAddr && jmprelSize > 0) {
        if (pltrelType == DT_RELA) {
            const auto *ents = reinterpret_cast<const VhalElfRela *>(jmprelAddr);
            size_t cnt = jmprelSize / sizeof(VhalElfRela);
            for (size_t i = 0; i < cnt; ++i) {
                patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
            }
        } else {
            const auto *ents = reinterpret_cast<const VhalElfRel *>(jmprelAddr);
            size_t cnt = jmprelSize / sizeof(VhalElfRel);
            for (size_t i = 0; i < cnt; ++i) {
                patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
            }
        }
    }
    if (relaAddr && relaSize > 0) {
        const auto *ents = reinterpret_cast<const VhalElfRela *>(relaAddr);
        size_t cnt = relaSize / sizeof(VhalElfRela);
        for (size_t i = 0; i < cnt; ++i) {
            patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
        }
    }
    if (relAddr && relSize > 0) {
        const auto *ents = reinterpret_cast<const VhalElfRel *>(relAddr);
        size_t cnt = relSize / sizeof(VhalElfRel);
        for (size_t i = 0; i < cnt; ++i) {
            patchSlot(ents[i].r_offset, VHAL_ELF_R_SYM(ents[i].r_info));
        }
    }
    return 0;
}
#endif

} // namespace

void vhalConfigureExternalVfb(int memfd,
                              int width,
                              int height,
                              VhalFbUpdateCallback onUpdate,
                              VhalFbActiveCallback onActiveChange) {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    if (memfd >= 0) {
        g_vfbMemfd = memfd;
        g_vfbExternal = true;
    }
    if (width > 0) g_vfbWidth = width;
    if (height > 0) g_vfbHeight = height;
    g_vfbUpdateCb = std::move(onUpdate);
    g_vfbActiveCb = std::move(onActiveChange);
}

void vhalSetSubEngineMode(bool enabled) {
    g_vhalSubEngineMode.store(enabled, std::memory_order_release);
}

void vhalSetCurrentAppId(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    g_vhalAppId = appId;
}

std::string vhalCurrentAppId() {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    return g_vhalAppId;
}

void vhalSetForegroundAppId(const std::string &appId) {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    g_vhalForegroundAppId = appId;
}

void vhalNotifyLogicalTouch(int phase, int lx, int ly, int screenW, int screenH) {
    if (!g_hasOpenVhalEvdev.load(std::memory_order_acquire)) return;
    std::vector<int> writeFds;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        for (const auto &kv : g_vhalEvdevFds) {
            if (!kv.second.ownerAppId.empty() && kv.second.ownerAppId == g_vhalForegroundAppId &&
                kv.second.writeFd >= 0) {
                writeFds.push_back(kv.second.writeFd);
            }
        }
    }
    if (writeFds.empty()) return;

    struct timeval tv{};
    ::gettimeofday(&tv, nullptr);
    const int x = std::clamp(lx, 0, std::max(0, screenW - 1));
    const int y = std::clamp(ly, 0, std::max(0, screenH - 1));
    struct input_event evs[8]{};
    int cnt = 0;
    auto pushEv = [&](uint16_t type, uint16_t code, int32_t value) {
        if (cnt >= 8) return;
        evs[cnt].time = tv;
        evs[cnt].type = type;
        evs[cnt].code = code;
        evs[cnt].value = value;
        ++cnt;
    };
    if (phase == 0) { // Down
        pushEv(EV_ABS, ABS_MT_TRACKING_ID, 1);
        pushEv(EV_ABS, ABS_MT_POSITION_X, x);
        pushEv(EV_ABS, ABS_MT_POSITION_Y, y);
        pushEv(EV_KEY, BTN_TOUCH, 1);
        pushEv(EV_ABS, ABS_X, x);
        pushEv(EV_ABS, ABS_Y, y);
        pushEv(EV_SYN, SYN_REPORT, 0);
    } else if (phase == 1) { // Move
        pushEv(EV_ABS, ABS_MT_POSITION_X, x);
        pushEv(EV_ABS, ABS_MT_POSITION_Y, y);
        pushEv(EV_ABS, ABS_X, x);
        pushEv(EV_ABS, ABS_Y, y);
        pushEv(EV_SYN, SYN_REPORT, 0);
    } else { // Up or Cancel
        pushEv(EV_ABS, ABS_MT_TRACKING_ID, -1);
        pushEv(EV_KEY, BTN_TOUCH, 0);
        pushEv(EV_SYN, SYN_REPORT, 0);
    }

    const size_t bytes = static_cast<size_t>(cnt) * sizeof(struct input_event);
    for (int wfd : writeFds) {
        (void)::write(wfd, evs, bytes);
    }
}

void vhalCleanupForSessionClosing(const std::string &appId) {
    if (appId.empty()) return;
    std::vector<std::string> ledsToReset;
    std::vector<int> evdevWritesToClose;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        if (g_vhalForegroundAppId == appId) {
            g_vhalForegroundAppId.clear();
        }
        for (auto it = g_vhalDirtyLeds.begin(); it != g_vhalDirtyLeds.end(); ) {
            if (it->first == appId) {
                ledsToReset.push_back(it->second);
                it = g_vhalDirtyLeds.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_vhalEvdevFds.begin(); it != g_vhalEvdevFds.end(); ) {
            if (it->second.ownerAppId == appId) {
                if (it->second.writeFd >= 0) evdevWritesToClose.push_back(it->second.writeFd);
                it = g_vhalEvdevFds.erase(it);
            } else {
                ++it;
            }
        }
        g_hasOpenVhalEvdev.store(!g_vhalEvdevFds.empty(), std::memory_order_release);
    }
    const auto &rf = realLibc();
    for (int wfd : evdevWritesToClose) {
        if (rf.close) rf.close(wfd);
        else ::close(wfd);
    }
    for (const auto &ledPath : ledsToReset) {
        ScopedVhalGuard guard;
        FILE *fp = rf.fopen ? rf.fopen(ledPath.c_str(), "w") : ::fopen(ledPath.c_str(), "w");
        if (fp) {
            std::fputs("0\n", fp);
            if (rf.fclose) rf.fclose(fp);
            else ::fclose(fp);
            recordVhalAudit("led_cleanup", ledPath, "0", "virtualized", 0);
        }
    }
}

void installPluginVhalHooks(const std::string &pluginSoPath) {
    if (pluginSoPath.empty()) return;
    std::string canon = resolvePathReal(pluginSoPath);
    if (canon.empty()) canon = pluginSoPath;
    if (hasDirPrefix(canon, "/etc/miniapp") || hasDirPrefix(canon, "/oem") ||
        hasDirPrefix(canon, "/usr/lib")) {
        return;
    }

    (void)realLibc();

    bool alreadyHooked = false;
    {
        std::lock_guard<std::mutex> lk(g_vhalMutex);
        alreadyHooked = !g_vhalHookedMods.insert(canon).second;
    }
    if (alreadyHooked) return;

#if defined(__linux__)
    VhalGotPatchCtx ctx;
    ctx.targetCanon = canon;
    size_t sl = canon.rfind('/');
    ctx.targetBase = (sl == std::string::npos) ? canon : canon.substr(sl + 1);
    ctx.matchSubEngineStdcpp = g_vhalSubEngineMode.load(std::memory_order_acquire);
    dl_iterate_phdr(dlIteratePatchVhalCb, &ctx);
    std::fprintf(stderr,
                 "[OpenFalcon/VHAL] Hooked plugin %s (got_slots=%d, subEngine=%d)\n",
                 ctx.targetBase.c_str(), ctx.patchedSlots,
                 ctx.matchSubEngineStdcpp ? 1 : 0);
#endif
}

void recordVhalAudit(const std::string &op,
                     const std::string &target,
                     const std::string &resolved,
                     const std::string &action,
                     int errNo) {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    const int64_t now = vhalNowMs();
    for (auto it = g_vhalAuditRing.rbegin(); it != g_vhalAuditRing.rend(); ++it) {
        if (it->op == op && it->target == target && it->resolved == resolved &&
            it->action == action && it->errNo == errNo) {
            it->tsMs = now;
            ++it->count;
            return;
        }
    }
    VhalAuditEntry e;
    e.seq = g_nextVhalAuditSeq++;
    e.tsMs = now;
    e.op = op;
    e.target = target;
    e.resolved = resolved;
    e.action = action;
    e.errNo = errNo;
    e.count = 1;
    if (g_vhalAuditRing.size() >= 128) g_vhalAuditRing.pop_front();
    g_vhalAuditRing.push_back(std::move(e));
}

std::string exportVhalStatsJsonObject() {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    return std::string("{\"virtualized\":") + std::to_string(g_vhalVirtualizedCount) +
           ",\"remapped\":" + std::to_string(g_vhalRemappedCount) +
           ",\"synthesized\":" + std::to_string(g_vhalSynthesizedCount) +
           ",\"cmdBlocked\":" + std::to_string(g_vhalCmdBlockedCount) +
           ",\"cmdRewritten\":" + std::to_string(g_vhalCmdRewrittenCount) +
           ",\"fsBlocked\":" + std::to_string(g_vhalFsBlockedCount) +
           ",\"vfbActive\":" + (g_vfbOpenFds.empty() ? "false" : "true") +
           ",\"auditCount\":" + std::to_string(g_vhalAuditRing.size()) + "}";
}

std::string exportVhalAuditJsonArray(size_t tail, bool clear) {
    std::lock_guard<std::mutex> lk(g_vhalMutex);
    std::string out = "[";
    size_t start = (tail < g_vhalAuditRing.size()) ? (g_vhalAuditRing.size() - tail) : 0;
    for (size_t i = start; i < g_vhalAuditRing.size(); ++i) {
        const auto &e = g_vhalAuditRing[i];
        if (i > start) out += ",";
        out += "{\"seq\":" + std::to_string(e.seq) +
               ",\"tsMs\":" + std::to_string(e.tsMs) +
               ",\"op\":\"" + vhalJsonEscape(e.op) +
               "\",\"target\":\"" + vhalJsonEscape(e.target) +
               "\",\"resolved\":\"" + vhalJsonEscape(e.resolved) +
               "\",\"action\":\"" + vhalJsonEscape(e.action) +
               "\",\"errno\":" + std::to_string(e.errNo) +
               ",\"count\":" + std::to_string(e.count) + "}";
    }
    out += "]";
    if (clear) {
        g_vhalAuditRing.clear();
    }
    return out;
}

} // namespace openfalcon

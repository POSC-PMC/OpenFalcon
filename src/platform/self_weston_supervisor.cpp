// SPDX-License-Identifier: MIT
#include "openfalcon/self_weston_supervisor.h"
#include "openfalcon/platform_config.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace openfalcon {
namespace {

std::string trimAsciiWhitespace(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t' || s.back() == '\0')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\n' || s[start] == '\r')) {
        ++start;
    }
    return (start > 0) ? s.substr(start) : s;
}

std::string readSmallSysfsText(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256]{};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    buf[n] = '\0';
    return trimAsciiWhitespace(std::string(buf));
}

std::string readDtSmallText(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256]{};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\0') buf[i] = ' ';
    }
    buf[n] = '\0';
    return trimAsciiWhitespace(std::string(buf));
}

bool isDtGpuNodeAvailable() {
    if (access("/proc/device-tree/gpu@ff320000", F_OK) != 0) {
        return true;
    }
    std::string status = readDtSmallText("/proc/device-tree/gpu@ff320000/status");
    if (status.empty()) {
        return true;
    }
    return status == "okay" || status == "ok";
}

bool isLowerHex16(const std::string &s) {
    if (s.size() != 16) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool isKernelModuleLoaded(const char *modName) {
    if (!modName || !modName[0]) return false;
    return access((std::string("/sys/module/") + modName).c_str(), F_OK) == 0;
}

bool loadKernelModuleFile(const std::string &koPath, const char *params, const char *modName) {
    int fd = open(koPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[OpenFalcon/GPU] Cannot open %s: %s\n", koPath.c_str(), strerror(errno));
        return false;
    }
    int rc = static_cast<int>(syscall(SYS_finit_module, fd, params ? params : "", 0));
    int err = errno;
    close(fd);
    if (rc != 0 && err == EEXIST && isKernelModuleLoaded(modName)) {
        fprintf(stderr, "[OpenFalcon/GPU] Loaded kernel module %s (already loaded)\n", modName);
        return true;
    }
    if (rc != 0) {
        fprintf(stderr, "[OpenFalcon/GPU] finit_module(%s, '%s') failed: %s\n",
                modName, params ? params : "", strerror(err));
        return false;
    }
    fprintf(stderr, "[OpenFalcon/GPU] Loaded kernel module %s\n", modName);
    return true;
}

void killStaleSelfWestonProcesses(const std::string &westonBin, const std::string &sockArg) {
    const pid_t selfPid = getpid();
    DIR *procDir = opendir("/proc");
    if (!procDir) return;
    std::vector<pid_t> stale;
    struct dirent *ent = nullptr;
    while ((ent = readdir(procDir)) != nullptr) {
        if (ent->d_name[0] < '1' || ent->d_name[0] > '9') continue;
        pid_t pid = static_cast<pid_t>(std::atoi(ent->d_name));
        if (pid <= 1 || pid == selfPid) continue;
        std::string cmdPath = std::string("/proc/") + ent->d_name + "/cmdline";
        int fd = open(cmdPath.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        char buf[1024]{};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == '\0') buf[i] = ' ';
        }
        std::string cmd(buf, static_cast<size_t>(n));
        if (cmd.find(westonBin) != std::string::npos || cmd.find(sockArg) != std::string::npos) {
            stale.push_back(pid);
        }
    }
    closedir(procDir);
    if (stale.empty()) return;

    for (pid_t pid : stale) {
        fprintf(stderr, "[OpenFalcon/Weston] Stopping stale self-managed weston pid=%d\n", static_cast<int>(pid));
        kill(pid, SIGTERM);
    }
    for (int i = 0; i < 15; ++i) {
        bool anyAlive = false;
        for (pid_t pid : stale) {
            if (kill(pid, 0) == 0) {
                anyAlive = true;
                break;
            }
        }
        if (!anyAlive) return;
        usleep(20000);
    }
    for (pid_t pid : stale) {
        if (kill(pid, 0) == 0) {
            kill(pid, SIGKILL);
        }
    }
    usleep(50000);
}

std::string trimTrailingSlashes(std::string p) {
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

std::string canonicalizeGpuRoot(const std::string &cand) {
    if (cand.empty()) return {};
    if (char *rp = realpath(cand.c_str(), nullptr)) {
        std::string resolved(rp);
        free(rp);
        return trimTrailingSlashes(std::move(resolved));
    }
    return trimTrailingSlashes(cand);
}

std::string discoverFirstBacklightBrightnessPath() {
    if (::access("/sys/class/backlight/backlight/brightness", F_OK) == 0) {
        return "/sys/class/backlight/backlight/brightness";
    }
    if (DIR *d = ::opendir("/sys/class/backlight")) {
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string cand = std::string("/sys/class/backlight/") + ent->d_name + "/brightness";
            if (::access(cand.c_str(), F_OK) == 0) {
                ::closedir(d);
                return cand;
            }
        }
        ::closedir(d);
    }
    return "/sys/class/backlight/backlight/brightness";
}

std::string detectConnectedDrmOutputName(const std::string &drmCard) {
    const std::string prefix = (drmCard.empty() ? std::string("card0") : drmCard) + "-";
    if (DIR *d = ::opendir("/sys/class/drm")) {
        struct dirent *ent = nullptr;
        while ((ent = ::readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            std::string nm(ent->d_name);
            if (nm.rfind(prefix, 0) != 0) continue;
            std::string st = readSmallSysfsText((std::string("/sys/class/drm/") + nm + "/status").c_str());
            if (st.rfind("connected", 0) == 0) {
                ::closedir(d);
                return nm.substr(prefix.size());
            }
        }
        ::closedir(d);
    }
    return "DSI-1";
}

std::string resolveSelfWestonGpuRoot() {
    if (const char *envRoot = getenv("OPENFALCON_GPU_RUNTIME"); envRoot && envRoot[0]) {
        return trimTrailingSlashes(std::string(envRoot));
    }
    Dl_info dli{};
    if (dladdr(reinterpret_cast<const void *>(&resolveSelfWestonGpuRoot), &dli) != 0 &&
        dli.dli_fname && dli.dli_fname[0]) {
        std::string fname(dli.dli_fname);
        size_t sl = fname.rfind('/');
        if (sl != std::string::npos) {
            std::string soDir = fname.substr(0, sl);
            for (const std::string &cand : {soDir + "/../gpu-runtime", soDir + "/gpu-runtime"}) {
                if (access((cand + "/bin/weston").c_str(), F_OK) == 0) {
                    return canonicalizeGpuRoot(cand);
                }
            }
        }
    }
    const std::string rootGpu = openfalcon::resolveOpenFalconRootDir() + "/gpu-runtime";
    for (const std::string &fallback : {
             rootGpu,
             std::string("/userdisk/openfalcon/gpu-runtime"),
             std::string("/userdata/openfalcon/gpu-runtime"),
         }) {
        if (access((fallback + "/bin/weston").c_str(), F_OK) == 0) {
            return canonicalizeGpuRoot(fallback);
        }
    }
    return rootGpu;
}


} // namespace

SelfWestonSessionResult bootstrapSelfManagedWestonSession(int bufW, int bufH) {
    SelfWestonSessionResult res;
    std::string gpuRoot = resolveSelfWestonGpuRoot();

    const std::string westonBin = gpuRoot + "/bin/weston";
    if (access(westonBin.c_str(), F_OK) != 0) {
        return res;
    }
    // Existing of-agent OTA unpackers mark bin/* as 0755, but gpu-runtime/bin/weston may be 0644; self-heal here.
    if (access(westonBin.c_str(), X_OK) != 0) {
        (void)chmod(westonBin.c_str(), 0755);
    }
    if (access(westonBin.c_str(), X_OK) != 0) {
        return res;
    }

    const auto &prof = activeDeviceProfile();

    // 1. Ensure Mali Bifrost kernel driver (/dev/mali0) & system DMA heap (/dev/dma_heap/system) are active
    struct utsname uts{};
    std::string krel = (uname(&uts) == 0 && uts.release[0]) ? std::string(uts.release) : std::string("5.10.160");
    std::string modDir = gpuRoot + "/modules/" + krel;
    struct stat mst{};
    if ((stat(modDir.c_str(), &mst) != 0 || !S_ISDIR(mst.st_mode)) &&
        krel.rfind("5.10.160", 0) == 0) {
        modDir = gpuRoot + "/modules/5.10.160";
    }

    const bool hasFwMali = (::access("/usr/lib/libmali.so.1", R_OK) == 0);
    const bool isY021FwGpu =
        (prof.effectiveGpuBootstrapPolicy() == GpuBootstrapPolicy::PreloadedFwMali && hasFwMali);

    if (!isY021FwGpu && access("/dev/mali0", R_OK | W_OK) != 0) {
        if (access("/sys/module/pen_gpu_power", F_OK) != 0) {
            if (!loadKernelModuleFile(modDir + "/pen_gpu_power.ko", "", "pen_gpu_power")) {
                return res;
            }
        }
        std::string trial = "6f70656e66616c63";
        if (!isKernelModuleLoaded("pen_gpu_platform")) {
            const bool hasGpuPlatformDev = (access("/sys/bus/platform/devices/ff320000.gpu", F_OK) == 0);
            const bool preferAdmitEnabled = isDtGpuNodeAvailable() || hasGpuPlatformDev;
            const char *primaryAdmit = preferAdmitEnabled ? "admit_enabled=1" : "admit_disabled=1";
            const char *fallbackAdmit = preferAdmitEnabled ? "admit_disabled=1" : "admit_enabled=1";
            std::string primaryParams = std::string(primaryAdmit) + " trial=" + trial;
            if (!loadKernelModuleFile(modDir + "/pen_gpu_platform.ko", primaryParams.c_str(), "pen_gpu_platform")) {
                if (!isKernelModuleLoaded("pen_gpu_platform")) {
                    std::string fallbackParams = std::string(fallbackAdmit) + " trial=" + trial;
                    if (!loadKernelModuleFile(modDir + "/pen_gpu_platform.ko", fallbackParams.c_str(), "pen_gpu_platform")) {
                        return res;
                    }
                }
            }
        } else {
            std::string ov = readSmallSysfsText("/sys/bus/platform/devices/ff320000.gpu/driver_override");
            const std::string prefix = "pen-gpu-hold-";
            if (ov.rfind(prefix, 0) == 0) {
                std::string tok = ov.substr(prefix.size());
                if (isLowerHex16(tok)) {
                    trial = tok;
                }
            } else {
                std::string paramTrial = readSmallSysfsText("/sys/module/pen_gpu_platform/parameters/trial");
                if (isLowerHex16(paramTrial)) {
                    trial = paramTrial;
                }
            }
        }
        if (access("/sys/module/bifrost_kbase", F_OK) != 0) {
            std::string kbaseParams = "pen_platform_trial=" + trial;
            if (!loadKernelModuleFile(modDir + "/bifrost_kbase.ko", kbaseParams.c_str(), "bifrost_kbase")) {
                return res;
            }
        }
        for (int i = 0; i < 50; ++i) {
            if (access("/dev/mali0", R_OK | W_OK) == 0) break;
            usleep(20000);
        }
        if (access("/dev/mali0", R_OK | W_OK) != 0) {
            fprintf(stderr, "[OpenFalcon/GPU] Timed out waiting for /dev/mali0\n");
            return res;
        }
    }

    const bool useFirmwareMali =
        isY021FwGpu ||
        (hasFwMali && ::access("/sys/module/pen_gpu_platform", F_OK) != 0);

    if (!useFirmwareMali && access("/dev/dma_heap/system", R_OK | W_OK) != 0) {
        if (access("/sys/module/pen_system_heap", F_OK) != 0) {
            (void)loadKernelModuleFile(modDir + "/pen_system_heap.ko", "", "pen_system_heap");
        }
        for (int i = 0; i < 25; ++i) {
            if (access("/dev/dma_heap/system", R_OK | W_OK) == 0) break;
            usleep(10000);
        }
        if (access("/dev/dma_heap/system", R_OK | W_OK) != 0) {
            fprintf(stderr, "[OpenFalcon/GPU] Warning: /dev/dma_heap/system unavailable after pen_system_heap load\n");
        }
    }

    // 2. Wake stock panel backlight if off so initial DRM/KMS mode probe succeeds cleanly
    if (access("/usr/bin/hal-screen", X_OK) == 0) {
        const std::string blPath =
            !prof.hal.backlightPath.empty() ? prof.hal.backlightPath : discoverFirstBacklightBrightnessPath();
        std::string bl = readSmallSysfsText(blPath.c_str());
        if (bl == "0") {
            (void)system("/usr/bin/hal-screen on >/dev/null 2>&1");
            usleep(60000);
        }
    }

    // 3. Reap any stale self-managed weston still holding DRM card
    const std::string sockName = "wayland-of-0";
    killStaleSelfWestonProcesses(westonBin, "--socket=" + sockName);

    const std::string runtimeDir = "/tmp/of-wayland";
    mkdir(runtimeDir.c_str(), 0700);
    chmod(runtimeDir.c_str(), 0700);
    const std::string sockPath = runtimeDir + "/" + sockName;
    unlink(sockPath.c_str());
    unlink((sockPath + ".lock").c_str());

    int rot = ((prof.display.panelRotation % 360) + 360) % 360;
    std::string transform = "normal";
    // KmsDisplayBackend's 270 deg CW (dx=sy, dy=W-1-sx) corresponds to Weston's WL_OUTPUT_TRANSFORM_90.
    if (rot == 270) transform = "rotate-90";
    else if (rot == 90) transform = "rotate-270";
    else if (rot == 180) transform = "rotate-180";
    if (const char *envTr = getenv("OPENFALCON_WESTON_TRANSFORM")) {
        if (envTr[0]) transform = envTr;
    }

    std::string drmCard = "card0";
    if (!prof.display.drmDevice.empty()) {
        size_t sl = prof.display.drmDevice.rfind('/');
        drmCard = (sl != std::string::npos) ? prof.display.drmDevice.substr(sl + 1) : prof.display.drmDevice;
    }
    const std::string outName = detectConnectedDrmOutputName(drmCard);

    const std::string cfgPath = runtimeDir + "/weston.ini";
    if (FILE *fp = fopen(cfgPath.c_str(), "wb")) {
        fprintf(fp,
                "[core]\n"
                "idle-time=0\n"
                "require-input=false\n\n"
                "[output]\n"
                "name=%s\n"
                "mode=current\n"
                "transform=%s\n",
                outName.c_str(),
                transform.c_str());
        fclose(fp);
    }

    const std::string westonLogPath = openfalcon::resolveOpenFalconRootDir() + "/logs/weston.log";

    const pid_t parentPid = getpid();
    const pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[OpenFalcon/Weston] fork failed: %s\n", strerror(errno));
        return res;
    }

    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parentPid) _exit(1);

        int logFd = open(westonLogPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (logFd < 0) {
            logFd = open((runtimeDir + "/weston.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        }
        if (logFd >= 0) {
            dup2(logFd, STDOUT_FILENO);
            dup2(logFd, STDERR_FILENO);
            if (logFd > STDERR_FILENO) close(logFd);
        }

        std::string ldPreload = gpuRoot + "/mali/lib/libpen-mali-gbm-compat.so:";
        std::string ldLibPath;
        if (useFirmwareMali) {
            if (::access("/usr/lib/libmali_hook.so.1", R_OK) == 0) {
                ldPreload += "/usr/lib/libmali_hook.so.1:";
            }
            ldPreload += "/usr/lib/libmali.so.1";
            for (const char* fwLib : {"/usr/lib/libgbm.so.1", "/usr/lib/libEGL.so.1", "/usr/lib/libGLESv2.so.2"}) {
                if (::access(fwLib, R_OK) == 0) {
                    ldPreload += ":";
                    ldPreload += fwLib;
                }
            }
            ldLibPath = gpuRoot + "/lib:/usr/lib:/lib";
        } else {
            ldPreload += gpuRoot + "/mali/lib/libmali.so.1";
            ldLibPath = gpuRoot + "/mali/lib:" + gpuRoot + "/lib:/usr/lib:/lib";
        }
        const std::string modMap =
            "drm-backend.so=" + gpuRoot + "/weston-modules/drm-backend.so;"
            "gl-renderer.so=" + gpuRoot + "/weston-modules/gl-renderer.so;"
            "pen-shell.so=" + gpuRoot + "/weston-modules/pen-shell.so";
        const std::string xkbRoot = gpuRoot + "/share/X11/xkb";

        char pwBuf[32], phBuf[32];
        snprintf(pwBuf, sizeof(pwBuf), "%d", bufW);
        snprintf(phBuf, sizeof(phBuf), "%d", bufH);

        setenv("XDG_RUNTIME_DIR", runtimeDir.c_str(), 1);
        setenv("LD_PRELOAD", ldPreload.c_str(), 1);
        setenv("LD_LIBRARY_PATH", ldLibPath.c_str(), 1);
        setenv("WESTON_MODULE_MAP", modMap.c_str(), 1);
        setenv("XKB_CONFIG_ROOT", xkbRoot.c_str(), 1);
        setenv("GBM_DRIVERS_PATH", "/dev/null", 1);
        setenv("LIBGL_DRIVERS_PATH", "/dev/null", 1);
        setenv("GBM_BACKENDS_PATH", "/dev/null", 1);
        setenv("__EGL_VENDOR_LIBRARY_DIRS", "/dev/null", 1);
        setenv("__EGL_VENDOR_LIBRARY_FILENAMES", "", 1);
        setenv("CHROMIUM_PANEL_WIDTH", pwBuf, 1);
        setenv("CHROMIUM_PANEL_HEIGHT", phBuf, 1);
        setenv("CHROMIUM_CONTENT_X", "0", 1);
        setenv("CHROMIUM_CONTENT_Y", "0", 1);

        const std::string drmArg = "--drm-device=" + drmCard;
        const std::string sockArg = "--socket=" + sockName;
        const std::string cfgArg = "--config=" + cfgPath;
        execl(westonBin.c_str(),
              "weston",
              "--backend=drm-backend.so",
              drmArg.c_str(),
              "--tty=1",
              "--continue-without-input",
              "--shell=pen-shell.so",
              "--idle-time=0",
              sockArg.c_str(),
              cfgArg.c_str(),
              static_cast<char *>(nullptr));
        _exit(127);
    }

    res.pid = static_cast<int>(pid);
    res.runtimeDir = runtimeDir;
    res.socketPath = sockPath;

    bool ready = false;
    for (int i = 0; i < 175; ++i) {
        int st = 0;
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) {
            fprintf(stderr, "[OpenFalcon/Weston] Self-managed weston exited early (status=%d)\n", st);
            res.pid = -1;
            return res;
        }
        struct stat sb{};
        if (stat(sockPath.c_str(), &sb) == 0) {
            ready = true;
            break;
        }
        usleep(20000);
    }

    if (!ready) {
        fprintf(stderr, "[OpenFalcon/Weston] Timed out waiting for %s\n", sockPath.c_str());
        stopSelfManagedWestonSession(res.pid, res.socketPath);
        return res;
    }

    setenv("XDG_RUNTIME_DIR", runtimeDir.c_str(), 1);
    setenv("WAYLAND_DISPLAY", sockName.c_str(), 1);
    fprintf(stderr, "[OpenFalcon/Weston] Compositor ready pid=%d socket=%s (%dx%d %s)\n",
            res.pid, sockPath.c_str(), bufW, bufH, transform.c_str());
    res.ok = true;
    return res;
}


void stopSelfManagedWestonSession(int &mSelfWestonPid, std::string &mSelfWestonSocketPath) {
    if (mSelfWestonPid > 0) {
        pid_t pid = static_cast<pid_t>(mSelfWestonPid);
        mSelfWestonPid = -1;
        kill(pid, SIGTERM);
        bool reaped = false;
        for (int i = 0; i < 20; ++i) {
            int st = 0;
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            usleep(20000);
        }
        if (!reaped) {
            kill(pid, SIGKILL);
            int st = 0;
            (void)waitpid(pid, &st, 0);
        }
    }
    if (!mSelfWestonSocketPath.empty()) {
        unlink(mSelfWestonSocketPath.c_str());
        unlink((mSelfWestonSocketPath + ".lock").c_str());
        mSelfWestonSocketPath.clear();
    }
}


} // namespace openfalcon

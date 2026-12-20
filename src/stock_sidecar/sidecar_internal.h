// SPDX-License-Identifier: MIT
#pragma once

// Disable glibc fortify inline wrappers before any system header so LD_PRELOAD
// interpositions (open/open64/openat) never collide with macro-expanded names.
#ifdef _FORTIFY_SOURCE
#undef _FORTIFY_SOURCE
#endif
#define _FORTIFY_SOURCE 0

#include "openfalcon/guardrail_rules.h"
#include "openfalcon/subengine_ipc.h"

using openfalcon::kGuardProtectAllDefault;
using openfalcon::kGuardProtectCoreDaemons;
using openfalcon::kGuardProtectDisplayHijack;
using openfalcon::kGuardProtectInputGrab;
using openfalcon::kGuardProtectSystemFs;
#include "openfalcon/stock_dal_symbols.h"
#include "openfalcon/stock_ocr_voice.h"
#include "openfalcon/posix_path_utils.h"

extern "C" {
#include "quickjs.h"
}
#include "sidecar_qjs_polyfills.h"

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

#pragma GCC visibility push(hidden)
namespace openfalcon::sidecar_internal {

constexpr const char *kDefaultRealDbgSocket = "/var/run/miniapp-dbg.socket";
constexpr const char *kDefaultStockDbgSocket = "/tmp/of-stock-miniapp-dbg.socket";
constexpr size_t kMaxTouchResources = 16;

struct SidecarGuardrailState {
    std::mutex mutex;
    int globalMode = 2; // 0=Off, 1=Warn, 2=Enforce
    uint32_t categoryFlags = openfalcon::kGuardProtectAllDefault;
    std::unordered_set<std::string> presetApps;
    std::unordered_set<std::string> ofOwnedApps;
    std::unordered_map<std::string, int> appOverrides;
    std::string activeAppId;
    bool activeIsPreset = false;
    bool hasExplicitActiveMode = false;
    int explicitActiveMode = 2;
    std::map<std::pair<std::string, std::string>, int64_t> lastEventSentMs;
};

struct GuardHookScope {
    bool prev;
    GuardHookScope();
    ~GuardHookScope();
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

enum class SidecarDisplayMode {
    Wayland,
    FbdevEvdev,
    DrmEvdev,
};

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

struct EffectiveSidecarPolicy {
    int mode = 2; // 0=Off, 1=Warn, 2=Enforce
    uint32_t flags = openfalcon::kGuardProtectAllDefault;
    bool presetOnlyOpenFalconGuard = false;
    std::string appId;
};

enum class SidecarCmdVerdict { Allow = 0, Sanitize = 1, Block = 2 };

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


extern __thread bool t_inGuardHook;
extern bool g_sidecarEnabled;
extern pid_t g_ownerPid;
extern char g_stockDbgSockPath[108];
extern char g_stockWlSockName[64];
extern char g_stockHomeId[64];
extern char g_stockPanelId[64];
extern char g_ofRootDir[128];

extern int g_shmFd;
extern int g_ipcFd;
extern uint8_t *g_shmMap;
extern size_t g_shmSize;
extern openfalcon::OfSubEngineShmHeader *g_hdr;
extern int g_curSlot;

extern int g_xOffset;
extern int g_yOffset;
extern int g_surfaceW;
extern int g_surfaceH;

extern SidecarDisplayMode g_displayMode;

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
extern struct wl_display *g_wlDisplay;
extern struct wl_event_loop *g_wlLoop;
extern struct wl_event_source *g_ipcEvSrc;
extern pthread_t g_wlThread;
extern bool g_wlThreadStarted;
extern struct wl_resource *g_mainSurface;
extern struct wl_resource *g_touchResources[kMaxTouchResources];
extern size_t g_touchResourceCount;
#endif

extern int g_fbRotation;
extern int g_tpDirection;
extern int g_tpXOffset;
extern int g_tpYOffset;
extern char g_touchDevPath[256];
extern char g_touchRealPath[256];

extern int g_vfbMemfd;
extern uint8_t *g_vfbMap;
extern size_t g_vfbSize;
extern struct fb_fix_screeninfo g_vfbFix;
extern struct fb_var_screeninfo g_vfbVar;

extern int g_vdrmMemfd;
extern char g_drmDevPath[256];
extern char g_drmRealPath[256];
extern uint32_t g_vdrmPhysW;
extern uint32_t g_vdrmPhysH;

extern CachedTouchCaps g_cachedTouchCaps;
extern std::mutex g_fbEvdevMutex;
extern int g_primaryVfbFd;
extern std::unordered_set<int> g_vfbFds;
extern std::unordered_set<int> g_secondaryVfbFds;
extern bool g_primaryTouchSeen;
extern std::unordered_map<int, VirtualInputFdInfo> g_virtualInputFds;
extern std::atomic<uint32_t> g_vfbPresentedSeq;
extern pthread_t g_fbThread;
extern bool g_fbThreadStarted;
extern bool g_running;
extern bool g_touchActive;

extern bool g_visible;
extern bool g_allowStockHome;
extern bool g_bootCompleted;
extern bool g_bootHomeSeen;
extern std::atomic<bool> g_hostImeCaptureWanted;
extern std::atomic<uint32_t> g_vdrmLatestFbId;
extern std::atomic<bool> g_vdrmPendingWhileHidden;
extern std::atomic<bool> g_choreoBarrierActive;
extern std::atomic<int> g_inFlightCloseCount;
extern std::atomic<int64_t> g_suppressCloseResumeUntilMs;
extern std::atomic<uint64_t> g_nextVideoToken;

// Core helpers (stock_sidecar_preload.cpp)
SidecarGuardrailState &guardState();
SidecarRuntimeState &runtimeState();
SidecarCompositorState &sidecarComp();
uint32_t monotonicMs32();
int64_t monotonicMs64();
bool isHostImeOrOcrCapturing();
bool isOpenFalconOwnedApp(const std::string &appId);
EffectiveSidecarPolicy querySidecarPolicy();
void reportSidecarGuardrail(const std::string &appId, int actionCode,
                            const std::string &cat, const std::string &api,
                            const std::string &target, const std::string &reason);
std::string sidecarTruncate(const std::string &s, size_t maxLen);
std::string sidecarResolvePath(const char *rawPath, int dirfd = AT_FDCWD);
bool checkSidecarProtectedPath(const std::string &canon, const EffectiveSidecarPolicy &eff, std::string &outReason);
SidecarCmdVerdict evaluateSidecarCommand(const std::string &rawCmd, const EffectiveSidecarPolicy &eff,
                                         std::string &outSanitized, std::string &outCategory, std::string &outReason);
const char *maybeRedirectDbgPath(const char *path);
struct sockaddr_un makeRedirectedUnixAddr(const struct sockaddr *addr, socklen_t addrlen,
                                          bool &outRedirected, socklen_t &outLen);
void sendHostMsg(openfalcon::OfSubMsgType type, uint32_t p0, uint32_t p1,
                 const std::string &appId = {}, const std::string &text = {});
void setSidecarChoreographerPaused(bool pause);
void onSidecarVisibilityChanged(bool vis);
void compositeAndPresentLocked(SidecarCompositorState &comp, bool notifyHost);
void updateSidecarVideoFrame(uint64_t token,
                             const uint32_t *argbPixels,
                             int vw,
                             int vh,
                             int srcStridePixels,
                             bool explicitRect,
                             int dstX,
                             int dstY,
                             int dstW,
                             int dstH);
void clearSidecarVideoFrameIfToken(uint64_t token);
void callStockStartApp(const std::string &appId, const std::string &page,
                       const std::map<std::string, std::string> &params = {});
bool onStockStartAppIntercept(const std::string &appId, const std::string &page,
                              const std::map<std::string, std::string> &params);
int onHostIpcReadable(int fd, uint32_t mask, void *data);
void emitTouchEventToSidecar(uint32_t phase, float lx, float ly, int64_t tsMs);
void emitSyntheticBackSwipe();

// Wayland headless server (sidecar_wayland_server.cpp)
#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
void bindCompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void bindSubcompositor(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void bindOutput(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void bindShell(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void bindXdgWmBase(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void bindSeat(struct wl_client *client, void *data, uint32_t version, uint32_t id);
void emitTouchEventToWayland(uint32_t phase, float lx, float ly, int64_t tsMs);
void emitSyntheticBackSwipeToWayland();
void *waylandServerThread(void *arg);
#endif

// Virtual DRM/FBDEV/Evdev backends (sidecar_virtual_drm_fb.cpp)
void presentVirtualDrmFbToHostShm(uint32_t fbId);
void presentVirtualFbToHostShm();
void writeSecondaryEvdevTouch(uint32_t phase, float lx, float ly, int64_t tsMs);
void *fbdevSidecarLoopThread(void *arg);
int openVirtualSidecarDevice(const char *pathname, int flags);
int closeVirtualSidecarFd(int fd);
int handleVirtualFbEvdevIoctl(int fd, unsigned long request, void *argPtr);
int handleVirtualDrmIoctl(unsigned long request, void *arg);
void cleanupVirtualDisplayOnFini();

} // namespace openfalcon::sidecar_internal
#pragma GCC visibility pop

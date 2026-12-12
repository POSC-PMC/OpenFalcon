// SPDX-License-Identifier: MIT
// LD_PRELOAD shim embedding Stock Youdao `/usr/bin/miniapp` + `/usr/lib/libfalcon.so`
// as a persistent headless Wayland + lifecycle sidecar inside OpenFalcon Host.

#include "openfalcon/subengine_ipc.h"

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr const char *kDefaultRealDbgSocket = "/var/run/miniapp-dbg.socket";
constexpr const char *kDefaultStockDbgSocket = "/tmp/of-stock-miniapp-dbg.socket";
constexpr size_t kMaxTouchResources = 16;

struct SidecarRuntimeState {
    std::mutex mutex;
    std::string currentStockApp;
    std::string hostTrackedApp;
    bool hasPendingLaunch = false;
    std::string pendingApp;
    std::string pendingPage = "index";
};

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

struct wl_display *g_wlDisplay = nullptr;
struct wl_event_loop *g_wlLoop = nullptr;
struct wl_event_source *g_ipcEvSrc = nullptr;
pthread_t g_wlThread{};
bool g_wlThreadStarted = false;
bool g_running = false;

struct wl_resource *g_mainSurface = nullptr;
struct wl_resource *g_touchResources[kMaxTouchResources] = {};
size_t g_touchResourceCount = 0;
bool g_touchActive = false;

bool g_visible = false;
bool g_allowStockHome = false;
bool g_bootCompleted = false;
bool g_bootHomeSeen = false;

using BindFn = int (*)(int, const struct sockaddr *, socklen_t);
using ConnectFn = int (*)(int, const struct sockaddr *, socklen_t);
using UnlinkFn = int (*)(const char *);
using RemoveFn = int (*)(const char *);
using XstatFn = int (*)(int, const char *, struct stat *);
using Xstat64Fn = int (*)(int, const char *, struct stat64 *);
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

bool isOpenFalconOwnedApp(const std::string &appId) {
    if (appId.empty()) return false;
    if (appId == "openpen-home" || appId == "openfalcon-sysui" || appId == "8080261207849201") {
        return true;
    }
    if (appId.rfind("org.openpen.", 0) == 0) {
        return true;
    }
    const char *roots[] = {
        "/userdisk/miniapp/data/mini_app/pkg/",
        "/userdata/miniapp/data/mini_app/pkg/",
    };
    const char *markers[] = {
        "/of_flutter",
        "/b/of_flutter",
        "/a/of_flutter",
        "/of_app/app.js",
        "/b/of_app/app.js",
        "/a/of_app/app.js",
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

void callStockStartApp(const std::string &appId, const std::string &page) {
    if (appId.empty()) return;
    static auto fn = reinterpret_cast<StartFalconAppFn>(::dlsym(
        RTLD_DEFAULT,
        "_ZN6falcon14startFalconAppERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_RKSt3mapIS5_S5_St4lessIS5_ESaISt4pairIS6_S5_EEE"));
    if (!fn) {
        std::fprintf(stderr, "[StockSidecar] Missing falcon::startFalconApp symbol\n");
        return;
    }
    std::string effectivePage = page.empty() ? std::string("index") : page;
    std::map<std::string, std::string> emptyParams;
    fn(appId, effectivePage, emptyParams);
}

void callStockCloseApp(const std::string &appId, bool force) {
    if (appId.empty() || appId == g_stockHomeId) return;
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
                              const std::map<std::string, std::string> & /*params*/) {
    if (!g_sidecarEnabled) return false;
    if (appId == g_stockPanelId) {
        std::fprintf(stderr, "[StockSidecar] Intercepted stock SettingPanel '%s'; opening OpenFalcon Control Shade\n",
                     appId.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, "openfalcon-sysui", "index");
        return true;
    }
    if (appId == g_stockHomeId &&
        __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
        std::fprintf(stderr, "[StockSidecar] Intercepted return to stock home '%s'; bouncing to openpen-home\n",
                     appId.c_str());
        __atomic_store_n(&g_visible, false, __ATOMIC_RELEASE);
        {
            auto &rs = runtimeState();
            std::lock_guard<std::mutex> lk(rs.mutex);
            rs.hostTrackedApp.clear();
        }
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, "openpen-home", "index");
        return true;
    }
    if (!isOpenFalconOwnedApp(appId)) {
        return false;
    }
    std::fprintf(stderr, "[StockSidecar] Intercepted OpenFalcon-owned app '%s' (page='%s'); bouncing to Host\n",
                 appId.c_str(), page.c_str());
    __atomic_store_n(&g_visible, false, __ATOMIC_RELEASE);
    sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, appId, page);
    return true;
}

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
        struct wl_shm_buffer *shm = wl_shm_buffer_get(st->pendingBuf);
        if (shm && !st->isSubsurface && g_shmMap && g_hdr) {
            wl_shm_buffer_begin_access(shm);
            const int32_t bw = wl_shm_buffer_get_width(shm);
            const int32_t bh = wl_shm_buffer_get_height(shm);
            const int32_t bstride = wl_shm_buffer_get_stride(shm);
            const uint8_t *srcBase = static_cast<const uint8_t *>(wl_shm_buffer_get_data(shm));

            if (srcBase && bw > 0 && bh > 0 && bstride > 0) {
                const int lw = static_cast<int>(g_hdr->width);
                const int lh = static_cast<int>(g_hdr->height);
                const int dstStride = static_cast<int>(g_hdr->stride);
                const int srcX = (g_xOffset >= 0 && bw >= g_xOffset + lw) ? g_xOffset : 0;
                const int srcY = (g_yOffset >= 0 && bh >= g_yOffset + lh) ? g_yOffset : 0;
                const int copyW = std::max(0, std::min(lw, bw - srcX));
                const int copyH = std::max(0, std::min(lh, bh - srcY));

                const int nextSlot = g_curSlot ^ 1;
                uint8_t *dstBase = g_shmMap + g_hdr->uiOffset[nextSlot];
                for (int y = 0; y < copyH; ++y) {
                    const auto *srcRow = reinterpret_cast<const uint32_t *>(
                        srcBase + static_cast<size_t>(srcY + y) * static_cast<size_t>(bstride)) + srcX;
                    auto *dstRow = reinterpret_cast<uint32_t *>(
                        dstBase + static_cast<size_t>(y) * static_cast<size_t>(dstStride));
                    for (int x = 0; x < copyW; ++x) {
                        dstRow[x] = srcRow[x] | 0xFF000000u;
                    }
                    if (copyW < lw) {
                        for (int x = copyW; x < lw; ++x) {
                            dstRow[x] = 0xFF000000u;
                        }
                    }
                }
                for (int y = copyH; y < lh; ++y) {
                    auto *dstRow = reinterpret_cast<uint32_t *>(
                        dstBase + static_cast<size_t>(y) * static_cast<size_t>(dstStride));
                    for (int x = 0; x < lw; ++x) {
                        dstRow[x] = 0xFF000000u;
                    }
                }
                g_curSlot = nextSlot;
                __atomic_store_n(&g_hdr->uiReadySlot, static_cast<uint32_t>(nextSlot), __ATOMIC_RELEASE);
                const uint32_t seq = __atomic_add_fetch(&g_hdr->uiFrameSeq, 1u, __ATOMIC_ACQ_REL);
                __atomic_store_n(&g_hdr->bootDone, 1u, __ATOMIC_RELEASE);
                sendHostMsg(openfalcon::OfSubMsgType::FramePresented,
                            seq, static_cast<uint32_t>(nextSlot));
            }
            wl_shm_buffer_end_access(shm);
        }
        wl_buffer_send_release(st->pendingBuf);
        st->pendingBuf = nullptr;
        st->hasNewBuf = false;
    } else if (st->hasNewBuf) {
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

void emitSyntheticBackSwipe() {
    if (!g_wlDisplay || !g_mainSurface || g_touchResourceCount == 0) return;
    const float midY = (g_hdr && g_hdr->height > 0) ? (static_cast<float>(g_hdr->height) * 0.5f) : 133.0f;
    const int64_t t0 = monotonicMs32();
    emitTouchEventToWayland(0, 6.0f, midY, t0);
    emitTouchEventToWayland(1, 30.0f, midY, t0 + 12);
    emitTouchEventToWayland(1, 72.0f, midY, t0 + 24);
    emitTouchEventToWayland(2, 72.0f, midY, t0 + 36);
}

int onHostIpcReadable(int fd, uint32_t mask, void * /*data*/) {
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
        return 0;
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
                emitTouchEventToWayland(msg.param0, msg.x, msg.y, msg.timestampMs);
                break;

            case openfalcon::OfSubMsgType::LaunchStockApp: {
                std::string targetApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                std::string targetPage(msg.text, strnlen(msg.text, sizeof(msg.text)));
                if (targetPage.empty()) targetPage = "index";
                if (targetApp == g_stockHomeId && msg.param0 == 0 &&
                    !__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
                    break;
                }
                __atomic_store_n(&g_visible, true, __ATOMIC_RELEASE);

                bool needLaunchNow = false;
                {
                    auto &rs = runtimeState();
                    std::lock_guard<std::mutex> lk(rs.mutex);
                    rs.hostTrackedApp = targetApp;
                    if (!__atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                        rs.hasPendingLaunch = true;
                        rs.pendingApp = targetApp;
                        rs.pendingPage = targetPage;
                    } else if (rs.currentStockApp != targetApp || targetPage != "index") {
                        needLaunchNow = true;
                    }
                }
                if (needLaunchNow) {
                    callStockStartApp(targetApp, targetPage);
                }
                break;
            }

            case openfalcon::OfSubMsgType::SetShellMode:
                __atomic_store_n(&g_allowStockHome, msg.param0 != 0, __ATOMIC_RELEASE);
                break;

            case openfalcon::OfSubMsgType::CloseStockApp: {
                std::string targetApp(msg.appId, strnlen(msg.appId, sizeof(msg.appId)));
                callStockCloseApp(targetApp, msg.param0 != 0);
                break;
            }

            case openfalcon::OfSubMsgType::NavigateBack:
                emitSyntheticBackSwipe();
                break;

            case openfalcon::OfSubMsgType::LifecycleShow: {
                const bool vis = (msg.param0 != 0);
                __atomic_store_n(&g_visible, vis, __ATOMIC_RELEASE);
                if (!vis && g_touchActive) {
                    emitTouchEventToWayland(3, 0.0f, 0.0f, monotonicMs32());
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

void *waylandServerThread(void * /*arg*/) {
    while (__atomic_load_n(&g_running, __ATOMIC_ACQUIRE)) {
        if (g_wlLoop && g_wlDisplay) {
            wl_event_loop_dispatch(g_wlLoop, 50);
            wl_display_flush_clients(g_wlDisplay);
        } else {
            ::usleep(20000);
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

    g_shmFd = parseEnvInt("OPENFALCON_SHM_FD", -1);
    g_ipcFd = parseEnvInt("OPENFALCON_IPC_FD", -1);
    __atomic_store_n(&g_allowStockHome, parseEnvInt("OPENFALCON_STOCK_ALLOW_HOME", 0) != 0, __ATOMIC_RELEASE);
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
    wl_global_create(g_wlDisplay, &wl_shell_interface, 1, nullptr, bindShell);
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
}

__attribute__((destructor)) void finiStockSidecar() {
    if (!isSidecarOwner()) {
        return;
    }
    __atomic_store_n(&g_running, false, __ATOMIC_RELEASE);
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
    if (g_stockDbgSockPath[0] && std::strcmp(g_stockDbgSockPath, kDefaultRealDbgSocket) != 0) {
        ::unlink(g_stockDbgSockPath);
    }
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
    return orig(maybeRedirectDbgPath(pathname));
}

extern "C" int remove(const char *pathname) {
    static auto orig = reinterpret_cast<RemoveFn>(::dlsym(RTLD_NEXT, "remove"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    return orig(maybeRedirectDbgPath(pathname));
}

extern "C" int __xstat(int ver, const char *path, struct stat *statbuf) {
    static auto orig = reinterpret_cast<XstatFn>(::dlsym(RTLD_NEXT, "__xstat"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    return orig(ver, maybeRedirectDbgPath(path), statbuf);
}

extern "C" int __xstat64(int ver, const char *path, struct stat64 *statbuf) {
    static auto orig = reinterpret_cast<Xstat64Fn>(::dlsym(RTLD_NEXT, "__xstat64"));
    if (!orig) {
        errno = ENOSYS;
        return -1;
    }
    return orig(ver, maybeRedirectDbgPath(path), statbuf);
}

extern "C" void _ZN6falcon16initSettingPanelEv() {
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

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate22onPowerButtonLongPressEv(void *self) {
    if (isSidecarOwner()) return;
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate22onPowerButtonLongPressEv"));
    if (orig) orig(self);
}

static std::atomic<int64_t> g_lastPowerPressMs{0};

static int64_t powerHoldMonotonicMs() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonPressEv(void *self) {
    if (isSidecarOwner()) {
        g_lastPowerPressMs.store(powerHoldMonotonicMs(), std::memory_order_release);
    }
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonPressEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonClickEv(void *self) {
    if (isSidecarOwner()) {
        const int64_t downMs = g_lastPowerPressMs.load(std::memory_order_acquire);
        const int64_t elapsed = (downMs > 0) ? (powerHoldMonotonicMs() - downMs) : 0;
        if (downMs > 0 && elapsed >= 700) {
            return;
        }
    }
    using Fn = void (*)(void *);
    static auto orig = reinterpret_cast<Fn>(
        ::dlsym(RTLD_NEXT, "_ZN7YDALAPI8Internal25YButtonEventModulePrivate18onPowerButtonClickEv"));
    if (orig) orig(self);
}

extern "C" void _ZN7greenui12NativeWindow12bootCompleteEv(void *self) {
    static auto orig = reinterpret_cast<BootCompleteFn>(
        ::dlsym(RTLD_NEXT, "_ZN7greenui12NativeWindow12bootCompleteEv"));
    if (orig) {
        orig(self);
    }
    if (!isSidecarOwner()) return;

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

    std::string pendingApp, pendingPage;
    bool hasPending = false;
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        __atomic_store_n(&g_bootCompleted, true, __ATOMIC_RELEASE);
        if (rs.hasPendingLaunch && !rs.pendingApp.empty()) {
            hasPending = true;
            pendingApp = std::move(rs.pendingApp);
            pendingPage = std::move(rs.pendingPage);
            rs.hasPendingLaunch = false;
        }
    }
    std::fprintf(stderr, "[StockSidecar] Stock bootComplete() finished (pendingLaunch=%s)\n",
                 hasPending ? pendingApp.c_str() : "none");
    if (hasPending) {
        callStockStartApp(pendingApp, pendingPage);
    }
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
    if (!isSidecarOwner() || state != 2 || appId.empty()) {
        return;
    }

    std::string notifyApp;
    std::string notifyPage;
    bool hideToHostHome = false;
    {
        auto &rs = runtimeState();
        std::lock_guard<std::mutex> lk(rs.mutex);
        rs.currentStockApp = appId;
        if (appId == g_stockHomeId) {
            const bool hadBootHome = __atomic_exchange_n(&g_bootHomeSeen, true, __ATOMIC_ACQ_REL);
            if (hadBootHome && __atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&g_allowStockHome, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&g_visible, false, __ATOMIC_RELEASE);
                rs.hostTrackedApp.clear();
                hideToHostHome = true;
            }
        } else if (appId != g_stockPanelId && !isOpenFalconOwnedApp(appId)) {
            if (!__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&g_bootCompleted, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&g_visible, true, __ATOMIC_RELEASE);
                rs.hostTrackedApp = appId;
                notifyApp = appId;
                notifyPage = "__stock_resumed__";
            } else if (__atomic_load_n(&g_visible, __ATOMIC_ACQUIRE) && appId != rs.hostTrackedApp) {
                rs.hostTrackedApp = appId;
                notifyApp = appId;
                notifyPage = "__stock_resumed__";
            }
        }
    }

    if (hideToHostHome) {
        std::fprintf(stderr, "[StockSidecar] Stock returned to stock home '%s'; returning to OpenFalcon home\n",
                     appId.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 1u, 0u, "openpen-home", "index");
    } else if (!notifyApp.empty()) {
        std::fprintf(stderr, "[StockSidecar] Stock resumed '%s'; syncing foreground to OpenFalcon Host\n",
                     notifyApp.c_str());
        sendHostMsg(openfalcon::OfSubMsgType::NavRequest, 0u, 0u, notifyApp, notifyPage);
    }
}

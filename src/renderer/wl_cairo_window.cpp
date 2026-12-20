// SPDX-License-Identifier: MIT
#include "openfalcon/renderer.h"
#include "wl_window_internal.h"
#include "openfalcon/display_power_policy.h"
#include "openfalcon/self_weston_supervisor.h"
#include "openfalcon/font_manager.h"
#include "openfalcon/gst_pipeline_underlay.h"
#include "openfalcon/ime/ime_controller.h"
#include "openfalcon/platform_config.h"
#include "openfalcon/qrcode_gen.h"
#include "openfalcon/richtext.h"
#include "openfalcon/runtime_env.h"
#include "openfalcon/vhal.h"

#if defined(OF_DISPLAY_KMS)
#include "openfalcon/kms_display.h"
#endif

#if defined(OF_DISPLAY_SHM_PROXY)
#include "openfalcon/shm_proxy_display.h"
#endif

#if defined(OF_DISPLAY_WAYLAND)
#include "wl_gles_renderer.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#endif

#include <jpeglib.h>

#include <csetjmp>
#include <cstdarg>

#if defined(OF_DISPLAY_WAYLAND) && (defined(OF_GLIBC_COMPAT_229) || defined(OF_GLIBC_COMPAT_236))
// Wayland < 1.20 (e.g. Youdao P5 Buildroot libwayland-client.so.0) lacks wl_proxy_marshal_flags.
// Implement it in terms of wl_proxy_marshal_array_constructor[_versioned] + wl_proxy_destroy.
extern "C" __attribute__((visibility("hidden"))) struct wl_proxy *wl_proxy_marshal_flags(
    struct wl_proxy *proxy,
    uint32_t opcode,
    const struct wl_interface *interface,
    uint32_t version,
    uint32_t flags,
    ...) {
    if (!proxy) return nullptr;
    union wl_argument args[20]{};
    const struct wl_interface *proxyIface = *reinterpret_cast<const struct wl_interface *const *>(proxy);
    const char *sig = (proxyIface && proxyIface->methods)
        ? proxyIface->methods[opcode].signature
        : "";

    va_list ap;
    va_start(ap, flags);
    int idx = 0;
    for (const char *p = sig ? sig : ""; *p && idx < 20; ++p) {
        switch (*p) {
            case 'i': args[idx++].i = va_arg(ap, int32_t); break;
            case 'u': args[idx++].u = va_arg(ap, uint32_t); break;
            case 'f': args[idx++].f = va_arg(ap, wl_fixed_t); break;
            case 'h': args[idx++].h = va_arg(ap, int32_t); break;
            case 's': args[idx++].s = va_arg(ap, const char *); break;
            case 'o': args[idx++].o = va_arg(ap, struct wl_object *); break;
            case 'n': args[idx++].o = va_arg(ap, struct wl_object *); break;
            case 'a': args[idx++].a = va_arg(ap, struct wl_array *); break;
            default: break; // skip leading version digits and '?' nullable markers
        }
    }
    va_end(ap);

    struct wl_proxy *ret = interface
        ? wl_proxy_marshal_array_constructor_versioned(proxy, opcode, args, interface, version)
        : wl_proxy_marshal_array_constructor(proxy, opcode, args, nullptr);

    if (flags & 1u) { // WL_MARSHAL_FLAG_DESTROY
        wl_proxy_destroy(proxy);
    }
    return ret;
}
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#if defined(__GLIBC__) && !defined(__UCLIBC__)
#include <malloc.h>
#endif

namespace openfalcon {

namespace window_internal {

int64_t windowMonotonicMs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

size_t windowNextUtf8(const std::string &s, size_t pos) {
    if (pos >= s.size()) return s.size();
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) return pos + 1;
    if ((c & 0xE0) == 0xC0) return std::min(s.size(), pos + 2);
    if ((c & 0xF0) == 0xE0) return std::min(s.size(), pos + 3);
    if ((c & 0xF8) == 0xF0) return std::min(s.size(), pos + 4);
    return pos + 1;
}

void windowPopLastUtf8(std::string &s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
        --i;
    }
    s.erase(i);
}

void windowRoundedRectPath(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (w <= 0 || h <= 0) return;
    r = std::clamp(r, 0.0, std::min(w, h) * 0.5);
    if (r <= 0.5) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    const double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -90 * deg, 0 * deg);
    cairo_arc(cr, x + w - r, y + h - r, r, 0 * deg, 90 * deg);
    cairo_arc(cr, x + r, y + h - r, r, 90 * deg, 180 * deg);
    cairo_arc(cr, x + r, y + r, r, 180 * deg, 270 * deg);
    cairo_close_path(cr);
}

void windowRoundedRectPath4(cairo_t *cr, double x, double y, double w, double h,
                      double tl, double tr, double br, double bl) {
    if (w <= 0 || h <= 0) return;
    tl = std::max(0.0, tl);
    tr = std::max(0.0, tr);
    br = std::max(0.0, br);
    bl = std::max(0.0, bl);
    double scale = 1.0;
    if (tl + tr > w && tl + tr > 0.0) scale = std::min(scale, w / (tl + tr));
    if (bl + br > w && bl + br > 0.0) scale = std::min(scale, w / (bl + br));
    if (tl + bl > h && tl + bl > 0.0) scale = std::min(scale, h / (tl + bl));
    if (tr + br > h && tr + br > 0.0) scale = std::min(scale, h / (tr + br));
    tl *= scale;
    tr *= scale;
    br *= scale;
    bl *= scale;
    if (tl <= 0.5 && tr <= 0.5 && br <= 0.5 && bl <= 0.5) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    const double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    if (tr > 0.5) cairo_arc(cr, x + w - tr, y + tr, tr, -90 * deg, 0 * deg);
    else cairo_move_to(cr, x + w, y);
    if (br > 0.5) cairo_arc(cr, x + w - br, y + h - br, br, 0 * deg, 90 * deg);
    else cairo_line_to(cr, x + w, y + h);
    if (bl > 0.5) cairo_arc(cr, x + bl, y + h - bl, bl, 90 * deg, 180 * deg);
    else cairo_line_to(cr, x, y + h);
    if (tl > 0.5) cairo_arc(cr, x + tl, y + tl, tl, 180 * deg, 270 * deg);
    else cairo_line_to(cr, x, y);
    cairo_close_path(cr);
}

void windowNodeRoundedRectPath(cairo_t *cr, double x, double y, double w, double h,
                         const ComputedStyle &st, double inset) {
    if (st.hasPerCornerRadius) {
        windowRoundedRectPath4(cr, x, y, w, h,
                         std::max(0.0, static_cast<double>(st.borderRadiusTL) - inset),
                         std::max(0.0, static_cast<double>(st.borderRadiusTR) - inset),
                         std::max(0.0, static_cast<double>(st.borderRadiusBR) - inset),
                         std::max(0.0, static_cast<double>(st.borderRadiusBL) - inset));
    } else {
        windowRoundedRectPath(cr, x, y, w, h,
                        std::max(0.0, static_cast<double>(st.borderRadius) - inset));
    }
}


} // namespace window_internal

namespace {

bool isSyntheticKeepAwakePoint(const WlCairoWindow *win, double sx, double sy) {
    if (!win || !activeDeviceProfile().quirks.filterSyntheticKeepAwakeTap) return false;
    const double maxW = static_cast<double>(win->surfaceWidth());
    const double maxH = static_cast<double>(win->surfaceHeight());
    // Stock HAL yd_hal_tap() injects off-panel (1024,1024)/(1025,1025) evdev coordinates
    // to poke input-event-daemon; ignore them so they never corrupt real finger tracking.
    return sx < -64.0 || sy < -64.0 || sx > maxW + 64.0 || sy > maxH + 64.0;
}

#if defined(OF_DISPLAY_WAYLAND)
// Wayland C callbacks
void bufferRelease(void *data, struct wl_buffer * /*wl_buffer*/) {
    auto *buf = static_cast<ShmBuffer *>(data);
    buf->busy = false;
}

const struct wl_buffer_listener kBufferListener = {
    bufferRelease,
};

void wmBasePing(void * /*data*/, struct xdg_wm_base *wm_base, uint32_t serial) {
    xdg_wm_base_pong(wm_base, serial);
}

const struct xdg_wm_base_listener kWmBaseListener = {
    wmBasePing,
};

void xdgSurfaceConfigure(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
    xdg_surface_ack_configure(xdg_surface, serial);
    auto *win = static_cast<WlCairoWindow *>(data);
    win->setConfigured(true);
}

const struct xdg_surface_listener kXdgSurfaceListener = {
    xdgSurfaceConfigure,
};

void xdgToplevelConfigure(void * /*data*/, struct xdg_toplevel * /*toplevel*/,
                          int32_t /*w*/, int32_t /*h*/, struct wl_array * /*states*/) {}
void xdgToplevelClose(void * /*data*/, struct xdg_toplevel * /*toplevel*/) {}
void xdgToplevelConfigureBounds(void * /*data*/, struct xdg_toplevel * /*toplevel*/, int32_t, int32_t) {}
void xdgToplevelWmCapabilities(void * /*data*/, struct xdg_toplevel * /*toplevel*/, struct wl_array *) {}

const struct xdg_toplevel_listener kXdgToplevelListener = {
    xdgToplevelConfigure,
    xdgToplevelClose,
    xdgToplevelConfigureBounds,
    xdgToplevelWmCapabilities,
};

void pointerEnter(void *data, struct wl_pointer *, uint32_t, struct wl_surface *,
                  wl_fixed_t sx, wl_fixed_t sy) {
    auto *win = static_cast<WlCairoWindow *>(data);
    win->onSurfaceInput(TouchPhase::Move, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
}
void pointerLeave(void *, struct wl_pointer *, uint32_t, struct wl_surface *) {}
void pointerMotion(void *data, struct wl_pointer *, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    auto *win = static_cast<WlCairoWindow *>(data);
    (void)time;
    win->onSurfaceInput(TouchPhase::Move, wl_fixed_to_double(sx), wl_fixed_to_double(sy), -1);
}
void pointerButton(void *data, struct wl_pointer *, uint32_t, uint32_t time, uint32_t button, uint32_t state) {
    if (button != BTN_LEFT) return;
    auto *win = static_cast<WlCairoWindow *>(data);
    (void)time;
    win->onSurfaceInput(state == WL_POINTER_BUTTON_STATE_PRESSED ? TouchPhase::Down : TouchPhase::Up,
                        -9999.0, -9999.0, -1);
}
void pointerAxis(void *, struct wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
void pointerFrame(void *, struct wl_pointer *) {}
void pointerAxisSource(void *, struct wl_pointer *, uint32_t) {}
void pointerAxisStop(void *, struct wl_pointer *, uint32_t, uint32_t) {}
void pointerAxisDiscrete(void *, struct wl_pointer *, uint32_t, int32_t) {}

const struct wl_pointer_listener kPointerListener = {
    pointerEnter, pointerLeave, pointerMotion, pointerButton,
    pointerAxis, pointerFrame, pointerAxisSource, pointerAxisStop, pointerAxisDiscrete
};

void frameDone(void *data, struct wl_callback * /*cb*/, uint32_t /*time*/) {
    static_cast<WlCairoWindow *>(data)->onSurfaceFrameDone();
}

const struct wl_callback_listener kFrameListener = {
    frameDone,
};

struct TouchTracker {
    struct Slot {
        bool active = false;
        int32_t id = -1;
        double lastX = 0.0;
        double lastY = 0.0;
        uint32_t baseWlTime = 0;
        int64_t baseMonoMs = 0;
        int64_t lastEventMs = 0;
        int64_t synthHoldUntilMs = 0;
        bool hasTimeAnchor = false;
        bool downPending = false;
        bool motionPending = false;
        bool holdingSynthUp = false;

        int64_t anchorDownTime(uint32_t wlTime) {
            baseWlTime = wlTime;
            baseMonoMs = std::max<int64_t>(1, window_internal::windowMonotonicMs());
            lastEventMs = baseMonoMs;
            hasTimeAnchor = true;
            return lastEventMs;
        }

        int64_t mapWlTime(uint32_t wlTime) {
            if (!hasTimeAnchor) {
                return anchorDownTime(wlTime);
            }
            uint32_t delta = wlTime - baseWlTime;
            if (delta < 0x80000000u) {
                int64_t mapped = baseMonoMs + static_cast<int64_t>(delta);
                if (mapped > lastEventMs) lastEventMs = mapped;
            }
            return lastEventMs;
        }

        void reset() {
            active = false;
            id = -1;
            synthHoldUntilMs = 0;
            hasTimeAnchor = false;
            downPending = false;
            motionPending = false;
            holdingSynthUp = false;
        }
    };

    Slot slots[kOfMaxTouchSlots]{};

    int findSlotById(int32_t id) const {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            if (slots[i].active && !slots[i].holdingSynthUp && slots[i].id == id) return static_cast<int>(i);
        }
        return -1;
    }

    int findHeldSynthSlotNear(double sx, double sy, int64_t nowMs) const {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            const auto &s = slots[i];
            if (s.active && s.holdingSynthUp && nowMs <= s.synthHoldUntilMs &&
                std::hypot(sx - s.lastX, sy - s.lastY) <= 32.0) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    int allocSlotForId(int32_t id) {
        int existing = findSlotById(id);
        if (existing >= 0) return existing;
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            if (!slots[i].active) {
                slots[i].reset();
                slots[i].active = true;
                slots[i].id = id;
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    bool anyActive() const {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            if (slots[i].active) return true;
        }
        return false;
    }

    void clear() {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            slots[i].reset();
        }
    }
};
static TouchTracker g_touch;

void touchDown(void *data, struct wl_touch *, uint32_t, uint32_t time, struct wl_surface *,
               int32_t id, wl_fixed_t x, wl_fixed_t y) {
    auto *win = static_cast<WlCairoWindow *>(data);
    double sx = wl_fixed_to_double(x);
    double sy = wl_fixed_to_double(y);
    if (isSyntheticKeepAwakePoint(win, sx, sy)) return;
    int64_t nowMs = std::max<int64_t>(1, window_internal::windowMonotonicMs());
    int heldSlot = g_touch.findHeldSynthSlotNear(sx, sy, nowMs);
    if (heldSlot >= 0) {
        auto &s = g_touch.slots[heldSlot];
        s.id = id;
        s.holdingSynthUp = false;
        s.synthHoldUntilMs = 0;
        s.lastX = sx;
        s.lastY = sy;
        s.mapWlTime(time);
        s.motionPending = true;
        return;
    }
    int slotIdx = g_touch.allocSlotForId(id);
    if (slotIdx < 0) return;
    auto &s = g_touch.slots[slotIdx];
    s.lastX = sx;
    s.lastY = sy;
    s.anchorDownTime(time);
    s.downPending = true;
    s.motionPending = false;
}

void touchUp(void *data, struct wl_touch *, uint32_t, uint32_t time, int32_t id) {
    int slotIdx = g_touch.findSlotById(id);
    if (slotIdx < 0) return;
    auto &s = g_touch.slots[slotIdx];
    int64_t nowMs = std::max<int64_t>(1, window_internal::windowMonotonicMs());
    if (!s.downPending && s.synthHoldUntilMs > 0 && nowMs <= s.synthHoldUntilMs) {
        s.mapWlTime(time);
        s.holdingSynthUp = true;
        s.id = -1;
        s.motionPending = false;
        s.synthHoldUntilMs = nowMs + 55;
        return;
    }
    bool needDown = s.downPending;
    double lx = s.lastX;
    double ly = s.lastY;
    int64_t downMs = s.baseMonoMs;
    int64_t upMs = s.mapWlTime(time);
    s.reset();
    auto *win = static_cast<WlCairoWindow *>(data);
    if (needDown) {
        win->onSurfaceInput(TouchPhase::Down, lx, ly, downMs, static_cast<uint32_t>(slotIdx));
    }
    win->onSurfaceInput(TouchPhase::Up, lx, ly, upMs, static_cast<uint32_t>(slotIdx));
}

void touchMotion(void *data, struct wl_touch *, uint32_t time, int32_t id, wl_fixed_t x, wl_fixed_t y) {
    auto *win = static_cast<WlCairoWindow *>(data);
    int slotIdx = g_touch.findSlotById(id);
    if (slotIdx < 0) return;
    double sx = wl_fixed_to_double(x);
    double sy = wl_fixed_to_double(y);
    if (isSyntheticKeepAwakePoint(win, sx, sy)) {
        g_touch.slots[slotIdx].synthHoldUntilMs = std::max<int64_t>(1, window_internal::windowMonotonicMs()) + 140;
        return;
    }
    auto &s = g_touch.slots[slotIdx];
    s.synthHoldUntilMs = 0;
    s.lastX = sx;
    s.lastY = sy;
    s.mapWlTime(time);
    if (!s.downPending) {
        s.motionPending = true;
    }
}

void touchFrame(void *data, struct wl_touch *) {
    auto *win = static_cast<WlCairoWindow *>(data);
    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        auto &s = g_touch.slots[i];
        if (!s.active) continue;
        if (s.downPending) {
            s.downPending = false;
            s.motionPending = false;
            win->onSurfaceInput(TouchPhase::Down, s.lastX, s.lastY, s.lastEventMs, i);
        } else if (s.motionPending) {
            s.motionPending = false;
            win->onSurfaceInput(TouchPhase::Move, s.lastX, s.lastY, s.lastEventMs, i);
        }
    }
}

void touchCancel(void *data, struct wl_touch *) {
    auto *win = static_cast<WlCairoWindow *>(data);
    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        auto &s = g_touch.slots[i];
        if (!s.active) continue;
        bool hadDeliveredDown = !s.downPending;
        double lx = s.lastX;
        double ly = s.lastY;
        int64_t evMs = s.lastEventMs;
        s.reset();
        if (hadDeliveredDown) {
            win->onSurfaceInput(TouchPhase::Cancel, lx, ly, evMs, i);
        }
    }
}
void touchShape(void *, struct wl_touch *, int32_t, wl_fixed_t, wl_fixed_t) {}
void touchOrientation(void *, struct wl_touch *, int32_t, wl_fixed_t) {}

const struct wl_touch_listener kTouchListener = {
    touchDown, touchUp, touchMotion, touchFrame, touchCancel, touchShape, touchOrientation
};

void seatCapabilities(void *data, struct wl_seat *, uint32_t caps) {
    static_cast<WlCairoWindow *>(data)->onSeatCapabilities(caps);
}
void seatName(void *, struct wl_seat *, const char *) {}

const struct wl_seat_listener kSeatListener = {
    seatCapabilities, seatName
};

void registryGlobal(void *data, struct wl_registry *, uint32_t name, const char *iface, uint32_t version) {
    static_cast<WlCairoWindow *>(data)->onGlobal(name, iface, version);
}
void registryGlobalRemove(void *, struct wl_registry *, uint32_t) {}

const struct wl_registry_listener kRegistryListener = {
    registryGlobal, registryGlobalRemove
};
#endif // OF_DISPLAY_WAYLAND

} // namespace

WlCairoWindow::WlCairoWindow() {
    mMeasureSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    mMeasureCr = cairo_create(mMeasureSurface);
    mIme = std::make_unique<ime::ImeController>();
}

WlCairoWindow::~WlCairoWindow() {
    if (mDownloadState) {
        std::vector<CompletedImageDecode> leftover;
        {
            std::lock_guard<std::mutex> lk(mDownloadState->mtx);
            mDownloadState->windowAlive = false;
            ++mDownloadState->cacheEpoch;
            leftover.swap(mDownloadState->completedDecodes);
            mDownloadState->hasCompletedDecodes.store(false, std::memory_order_release);
        }
        for (auto &d : leftover) {
            if (d.surface) cairo_surface_destroy(d.surface);
        }
    }
    shutdown();
    trimImageCache();
    if (mMeasureCr) {
        cairo_destroy(mMeasureCr);
        mMeasureCr = nullptr;
    }
    if (mMeasureSurface) {
        cairo_surface_destroy(mMeasureSurface);
        mMeasureSurface = nullptr;
    }
}

void WlCairoWindow::onGlobal(uint32_t name, const char *interface, uint32_t version) {
#if defined(OF_DISPLAY_WAYLAND)
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        mCompositor = static_cast<wl_compositor *>(
            wl_registry_bind(mRegistry, name, &wl_compositor_interface, std::min(version, 4u)));
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        mShm = static_cast<wl_shm *>(
            wl_registry_bind(mRegistry, name, &wl_shm_interface, 1));
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        mWmBase = static_cast<xdg_wm_base *>(
            wl_registry_bind(mRegistry, name, &xdg_wm_base_interface, std::min(version, 2u)));
        xdg_wm_base_add_listener(mWmBase, &kWmBaseListener, this);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        mSeat = static_cast<wl_seat *>(
            wl_registry_bind(mRegistry, name, &wl_seat_interface, std::min(version, 5u)));
        wl_seat_add_listener(mSeat, &kSeatListener, this);
    }
#else
    (void)name;
    (void)interface;
    (void)version;
#endif
}

void WlCairoWindow::onSeatCapabilities(uint32_t caps) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && g_touch.anyActive()) {
        for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
            auto &s = g_touch.slots[i];
            if (!s.active) continue;
            bool hadDeliveredDown = !s.downPending;
            double lx = s.lastX;
            double ly = s.lastY;
            int64_t evMs = s.lastEventMs;
            s.reset();
            if (hadDeliveredDown) {
                onSurfaceInput(TouchPhase::Cancel, lx, ly, evMs, i);
            }
        }
    }
    if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !mTouch) {
        mTouch = wl_seat_get_touch(mSeat);
        wl_touch_add_listener(mTouch, &kTouchListener, this);
        closeWaylandEvdevFallback();
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !mPointer) {
        mPointer = wl_seat_get_pointer(mSeat);
        wl_pointer_add_listener(mPointer, &kPointerListener, this);
    }
#else
    (void)caps;
#endif
}

void WlCairoWindow::onSurfaceInput(TouchPhase phase, double sx, double sy, int64_t eventTimeMs, uint32_t pointerSlot) {
    if (pointerSlot >= kOfMaxTouchSlots) return;
    if (pointerSlot == 0) {
        if (sx > -9000.0) {
            if (isSyntheticKeepAwakePoint(this, sx, sy)) {
                return;
            }
            mPointerX = sx;
            mPointerY = sy;
        } else {
            sx = mPointerX;
            sy = mPointerY;
            if (phase == TouchPhase::Down) mPointerDown = true;
            else if (phase == TouchPhase::Up || phase == TouchPhase::Cancel) mPointerDown = false;
        }
#if defined(OF_DISPLAY_WAYLAND)
        if (phase == TouchPhase::Move && sx > -9000.0 && !g_touch.anyActive() && !mPointerDown && !mWlEvdevTracker.anyDown()) {
            return; // hover without button/touch held
        }
#endif
    } else if (sx <= -9000.0 || isSyntheticKeepAwakePoint(this, sx, sy)) {
        return;
    }

    float rawX = static_cast<float>(sx);
    float rawY = static_cast<float>(sy);
    if (mRotate180) {
        rawX = static_cast<float>(mBufW - 1) - rawX;
        rawY = static_cast<float>(mBufH - 1) - rawY;
    }
    float lx = rawX;
    float ly = rawY - static_cast<float>(mStripMode ? mOffsetY : 0);
    injectLogicalTouch(phase, lx, ly, eventTimeMs, pointerSlot);
}

void WlCairoWindow::injectLogicalTouch(TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
    if (pointerSlot >= kOfMaxTouchSlots) return;
    lx = std::clamp(lx, 0.0f, static_cast<float>(mLogicalW - 1));
    ly = std::clamp(ly, 0.0f, static_cast<float>(mLogicalH - 1));
    int64_t resolvedMs = (eventTimeMs > 0) ? eventTimeMs : window_internal::windowMonotonicMs();
    if (pointerSlot == 0) {
        mHasLastTouch = true;
        mLastTouchLx = lx;
        mLastTouchLy = ly;
        mLastTouchPhase = phase;
        mLastTouchMs = resolvedMs;
        if (mTouchDiagOverlay) mDirty = true;

        if (mPreTouchCb && !mPreTouchCb(phase)) {
            return;
        }
    }

    if (mPowerMenu.active) {
        if (pointerSlot == 0) handlePowerMenuTouch(phase, lx, ly);
        return;
    }
    if (mIntentChooser.active) {
        if (pointerSlot == 0) handleIntentChooserTouch(phase, lx, ly);
        return;
    }
    if (isImeActive()) {
        if (pointerSlot == 0) handleImeTouch(phase, lx, ly);
        return;
    }
    if (pointerSlot == 0 && handleHeadsUpTouch(phase, lx, ly)) {
        return;
    }
    if (mTouchCb) {
        mTouchCb(phase, lx, ly, resolvedMs, pointerSlot);
    }
}

#if defined(OF_DISPLAY_WAYLAND)
bool WlCairoWindow::createShmBuffer(ShmBuffer &buf, int w, int h) {
    buf.width = w;
    buf.height = h;
    buf.stride = w * 4;
    buf.size = static_cast<size_t>(buf.stride) * static_cast<size_t>(h);
    buf.paintedGen = 0;

    int fd = memfd_create("openfalcon-shm", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (ftruncate(fd, static_cast<off_t>(buf.size)) != 0) {
        close(fd);
        return false;
    }
    buf.data = mmap(nullptr, buf.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf.data == MAP_FAILED) {
        buf.data = nullptr;
        close(fd);
        return false;
    }
    memset(buf.data, 0, buf.size);

    struct wl_shm_pool *pool = wl_shm_create_pool(mShm, fd, static_cast<int32_t>(buf.size));
    buf.buffer = wl_shm_pool_create_buffer(pool, 0, w, h, buf.stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);

    wl_buffer_add_listener(buf.buffer, &kBufferListener, &buf);
    buf.cairoSurface = cairo_image_surface_create_for_data(
        static_cast<unsigned char *>(buf.data), CAIRO_FORMAT_ARGB32, w, h, buf.stride);
    return true;
}

void WlCairoWindow::destroyShmBuffer(ShmBuffer &buf) {
    if (buf.cairoSurface) {
        cairo_surface_destroy(buf.cairoSurface);
        buf.cairoSurface = nullptr;
    }
    if (buf.buffer) {
        wl_buffer_destroy(buf.buffer);
        buf.buffer = nullptr;
    }
    if (buf.data) {
        munmap(buf.data, buf.size);
        buf.data = nullptr;
    }
}
#endif

#if defined(OF_DISPLAY_WAYLAND)
namespace {

bool wlTestBit(const unsigned long *bits, int bit) {
    constexpr int kBits = static_cast<int>(sizeof(unsigned long) * 8);
    return (bits[bit / kBits] & (1UL << (bit % kBits))) != 0;
}

std::string findWlTouchEvdevPath(const std::string &configuredPath) {
    if (!configuredPath.empty() && access(configuredPath.c_str(), R_OK) == 0) {
        return configuredPath;
    }
    for (const char *cand : {
             "/dev/input/by-path/sitronix_ts_spi",
             "/dev/input/by-path/platform-4020000.i2c-event",
             "/dev/input/by-path/platform-ffa00000.i2c-event",
             "/dev/input/by-path/axs_ts",
             "/dev/input/touchscreen0"}) {
        if (access(cand, R_OK) == 0) return cand;
    }
    DIR *dir = opendir("/dev/input");
    if (!dir) return {};
    std::string fallback;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        std::string p = std::string("/dev/input/") + ent->d_name;
        int fd = open(p.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long evBits[(EV_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)]{};
        unsigned long absBits[(ABS_MAX + sizeof(unsigned long) * 8) / (sizeof(unsigned long) * 8)]{};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), evBits) >= 0 && wlTestBit(evBits, EV_ABS) &&
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absBits)), absBits) >= 0) {
            if (wlTestBit(absBits, ABS_MT_POSITION_X) && wlTestBit(absBits, ABS_MT_POSITION_Y)) {
                close(fd);
                closedir(dir);
                return p;
            }
            if (fallback.empty() && wlTestBit(absBits, ABS_X) && wlTestBit(absBits, ABS_Y)) {
                fallback = p;
            }
        }
        close(fd);
    }
    closedir(dir);
    return fallback;
}

std::string trimAsciiWhitespace(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string readSmallSysfsText(const char *path) {
    if (!path || !path[0]) return {};
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[128]{};
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return {};
    std::string out(buf, static_cast<size_t>(n));
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ' || out.back() == '\0')) {
        out.pop_back();
    }
    return out;
}

} // namespace

bool WlCairoWindow::bootstrapSelfManagedWeston(int bufW, int bufH) {
    SelfWestonSessionResult res = bootstrapSelfManagedWestonSession(bufW, bufH);
    mSelfWestonPid = res.pid;
    if (!res.runtimeDir.empty()) mSelfWestonRuntimeDir = res.runtimeDir;
    if (!res.socketPath.empty()) mSelfWestonSocketPath = res.socketPath;
    if (res.ok) {
        mSelfManagedWestonActive = true;
        mSelfWestonDrmDpmsPath = display_power::resolveConnectedDrmDpmsPath(activeDeviceProfile().display.drmDevice);
    }
    return res.ok;
}

void WlCairoWindow::stopSelfManagedWeston() {
    stopSelfManagedWestonSession(mSelfWestonPid, mSelfWestonSocketPath);
}

void WlCairoWindow::closeWaylandEvdevFallback() {
    if (mWlEvdevFd >= 0) {
        close(mWlEvdevFd);
        mWlEvdevFd = -1;
    }
    mWlEvdevTracker.reset();
}

void WlCairoWindow::initWaylandEvdevFallback() {
    if (mWlEvdevFd >= 0) return;
    const auto &prof = activeDeviceProfile();
    if (prof.display.touchDevice.empty() && mSelfWestonPid <= 0) {
        return;
    }
    std::string dev = findWlTouchEvdevPath(prof.display.touchDevice);
    if (dev.empty()) return;

    int fd = open(dev.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "[OpenFalcon/Wayland] Failed to open evdev touch fallback %s: %s\n",
                dev.c_str(), strerror(errno));
        return;
    }

    mWlEvdevFd = fd;
    EvdevTouchConfig tcfg{};
    tcfg.targetWidth = mBufW;
    tcfg.targetHeight = mBufH;
    tcfg.contentWidth = (mLogicalW > 0) ? mLogicalW : mBufW;
    tcfg.contentHeight = (mLogicalH > 0) ? mLogicalH : mBufH;
    tcfg.stripOffsetY = mStripMode ? mOffsetY : 0;
    tcfg.spanWidth = mBufW;
    tcfg.spanHeight = mBufH;
    tcfg.tpDirection = prof.display.tpDirection;
    tcfg.tpXOffset = prof.display.tpXOffset;
    tcfg.tpYOffset = prof.display.tpYOffset;
    tcfg.filterSyntheticTap = prof.quirks.filterSyntheticKeepAwakeTap;
    mWlEvdevTracker.configure(tcfg);
    mWlEvdevTracker.initFromFd(fd);

    fprintf(stderr, "[OpenFalcon/Wayland] Direct evdev touch enabled: %s (fd=%d, tpDir=%d, range=[%d..%d]x[%d..%d])\n",
            dev.c_str(), mWlEvdevFd, mWlEvdevTracker.config().tpDirection,
            mWlEvdevTracker.minX(), mWlEvdevTracker.maxX(), mWlEvdevTracker.minY(), mWlEvdevTracker.maxY());
}

void WlCairoWindow::emitMappedWaylandEvdevTouch(TouchPhase phase, int rawX, int rawY, int64_t eventTimeMs, uint32_t pointerSlot) {
    double sx = 0.0;
    double sy = 0.0;
    EvdevTouchTracker::mapRawToTarget(mWlEvdevTracker.config(), rawX, rawY, sx, sy);
    onSurfaceInput(phase, sx, sy, eventTimeMs, pointerSlot);
}

void WlCairoWindow::drainWaylandEvdevEvents() {
    if (mWlEvdevFd < 0) return;
    bool disconnected = false;
    mWlEvdevTracker.drainFd(
        mWlEvdevFd, window_internal::windowMonotonicMs(),
        [this](TouchPhase phase, int rawX, int rawY, int64_t evMs, uint32_t slot) {
            emitMappedWaylandEvdevTouch(phase, rawX, rawY, evMs, slot);
        },
        nullptr,
        &disconnected);
    if (disconnected) {
        closeWaylandEvdevFallback();
    }
}
#endif

bool WlCairoWindow::init(bool x3sStripMode, int logicalW, int logicalH, int stripOffsetY, bool manageSysConfig) {
    if (!mMeasureSurface) {
        mMeasureSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 16, 16);
    }
    if (!mMeasureCr && mMeasureSurface) {
        mMeasureCr = cairo_create(mMeasureSurface);
    }
    const auto &prof = activeDeviceProfile();
    const auto envCfg = readRuntimeEnvSnapshot();
    mDirtyRectEnabled = !(envCfg.dirtyRectOverride == "0" || envCfg.dirtyRectOverride == "false" ||
                          envCfg.dirtyRectOverride == "FALSE" || envCfg.dirtyRectOverride == "off" ||
                          envCfg.dirtyRectOverride == "OFF");
    invalidateDirtyTracking();
    mStripMode = x3sStripMode;
    mLogicalW = logicalW;
    mLogicalH = logicalH;
    if (mIme) mIme->setViewportHint(mLogicalW, mLogicalH);
    mOffsetY = x3sStripMode ? stripOffsetY : 0;
    mBufW = x3sStripMode ? std::max(logicalW, prof.surfaceWidth) : logicalW;
    mBufH = x3sStripMode
                ? (prof.surfaceHeight >= logicalH + mOffsetY
                       ? prof.surfaceHeight
                       : (mOffsetY > 0 ? logicalH + mOffsetY * 2 : logicalH))
                : logicalH;

    if (manageSysConfig) {
        ensureSysConfigFile(prof.fallbackSn, prof.fallbackSku, prof.hal.backlightDefault);
    }
#if !defined(OF_DISPLAY_SHM_PROXY)
    initHostVfb();
#endif
    mGripHand = prof.supportsLeftHandMode ? queryGripHand() : PenGripHand::Right;
    mRotate180 = !prof.quirks.westonHandlesSpinRotation &&
                 (gripHandScreenRotationDeg(mGripHand, prof.gripRightRotates180, prof.supportsLeftHandMode) == 180);
    fprintf(stderr, "[OpenFalcon] Grip hand: %s (screen rotation=%d deg, OCR stitch=%s)\n",
            gripHandToString(mGripHand),
            screenRotationDeg(),
            ocrStitchDirectionToString(mGripHand));
    openfalcon::setExternalVideoUnderlayWakeCallback([this]() {
        mDirty.store(true, std::memory_order_release);
    });

#if defined(OF_DISPLAY_KMS)
    mKms = std::make_unique<KmsDisplayBackend>();
    mKms->setTouchCallback([this](TouchPhase phase, double sx, double sy, int64_t eventTimeMs, uint32_t pointerSlot) {
        onSurfaceInput(phase, sx, sy, eventTimeMs, pointerSlot);
    });
    if (!mKms->init(prof, mBufW, mBufH)) {
        mKms.reset();
        return false;
    }
    mConfigured = true;
    mDirty = true;
    return true;
#elif defined(OF_DISPLAY_SHM_PROXY)
    // 64-bit host handles final 180-degree grip rotation and strip offset; sub-engine draws upright 0..logicalW/H.
    mRotate180 = false;
    mShmProxy = std::make_unique<ShmProxyDisplayBackend>();
    mShmProxy->setTouchCallback([this](TouchPhase phase, float lx, float ly, int64_t eventTimeMs, uint32_t pointerSlot) {
        injectLogicalTouch(phase, lx, ly, eventTimeMs, pointerSlot);
    });
    mShmProxy->setWakeCallback([this]() {
        mDirty = true;
        if (mAsyncWakeCb) mAsyncWakeCb();
    });
    if (!mShmProxy->init(mLogicalW, mLogicalH)) {
        mShmProxy.reset();
        return false;
    }
    mConfigured = true;
    mDirty = true;
    return true;
#elif defined(OF_DISPLAY_WAYLAND)
    return connectWaylandClientAndRenderer(/*allowBootstrapWeston=*/true);
#else
    return false;
#endif
}

#if defined(OF_DISPLAY_WAYLAND)
bool WlCairoWindow::connectWaylandClientAndRenderer(bool allowBootstrapWeston) {
    mDisplay = wl_display_connect(nullptr);
    if (!mDisplay && allowBootstrapWeston && bootstrapSelfManagedWeston(mBufW, mBufH)) {
        for (int attempt = 0; attempt < 5 && !mDisplay; ++attempt) {
            mDisplay = wl_display_connect(nullptr);
            if (!mDisplay) usleep(30000);
        }
    }
    if (!mDisplay) {
        fprintf(stderr, "[OpenFalcon] Failed to connect to Wayland display (XDG_RUNTIME_DIR=%s)\n",
                getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(unset)");
        stopSelfManagedWeston();
        return false;
    }

    mRegistry = wl_display_get_registry(mDisplay);
    wl_registry_add_listener(mRegistry, &kRegistryListener, this);
    wl_display_roundtrip(mDisplay);
    wl_display_roundtrip(mDisplay);

    if (!mCompositor || !mWmBase) {
        fprintf(stderr, "[OpenFalcon] Missing Wayland globals (compositor=%p shm=%p wm_base=%p)\n",
                (void *)mCompositor, (void *)mShm, (void *)mWmBase);
        disconnectWaylandClientOnly();
        stopSelfManagedWeston();
        return false;
    }

    if (!mTouch) {
        initWaylandEvdevFallback();
    }

    mConfigured = false;
    mSurface = wl_compositor_create_surface(mCompositor);
    mXdgSurface = xdg_wm_base_get_xdg_surface(mWmBase, mSurface);
    xdg_surface_add_listener(mXdgSurface, &kXdgSurfaceListener, this);
    mXdgToplevel = xdg_surface_get_toplevel(mXdgSurface);
    xdg_toplevel_add_listener(mXdgToplevel, &kXdgToplevelListener, this);
    xdg_toplevel_set_title(mXdgToplevel, "OpenFalcon MiniApp");
    xdg_toplevel_set_app_id(mXdgToplevel, "org.openpenos.openfalcon");

    if (mStripMode) {
        xdg_toplevel_set_fullscreen(mXdgToplevel, nullptr);
    }

    struct wl_region *region = wl_compositor_create_region(mCompositor);
    wl_region_add(region, 0, 0, mBufW, mBufH);
    wl_surface_set_opaque_region(mSurface, region);
    wl_region_destroy(region);
    mOpaqueRegionSig = "full";

    wl_surface_commit(mSurface);
    while (!mConfigured && wl_display_roundtrip(mDisplay) != -1) {}
    if (!mConfigured) {
        disconnectWaylandClientOnly();
        stopSelfManagedWeston();
        return false;
    }

    mGlRenderer = std::make_unique<Gles2Renderer>();
    if (!mGlRenderer->init(mDisplay, mSurface, mBufW, mBufH)) {
        mGlRenderer.reset();
        if (!mShm ||
            !createShmBuffer(mBuffers[0], mBufW, mBufH) ||
            !createShmBuffer(mBuffers[1], mBufW, mBufH)) {
            disconnectWaylandClientOnly();
            stopSelfManagedWeston();
            return false;
        }
        fprintf(stderr, "[OpenFalcon] Using software Cairo-SHM renderer (%dx%d)\n", mBufW, mBufH);
    } else if (!mWorkspaceDir.empty()) {
        mGlRenderer->setWorkspaceDir(mWorkspaceDir);
    }
    mDirty = true;
    return true;
}

void WlCairoWindow::disconnectWaylandClientOnly() {
    if (mFrameCallback) {
        wl_callback_destroy(mFrameCallback);
        mFrameCallback = nullptr;
    }
    mFrameCallbackPending = false;
    mFrameCallbackArmedMs = 0;
    mDpmsWaitStartMs = 0;
    mWakeFrameProbeArmed = false;
    mWakeFrameProbeDeadlineMs = 0;
    if (mGlRenderer) {
        mGlRenderer->shutdown();
        mGlRenderer.reset();
    }
    destroyShmBuffer(mBuffers[0]);
    destroyShmBuffer(mBuffers[1]);
    mCurBuf = 0;
    if (mTouch) { wl_touch_destroy(mTouch); mTouch = nullptr; }
    if (mPointer) { wl_pointer_destroy(mPointer); mPointer = nullptr; }
    if (mSeat) { wl_seat_destroy(mSeat); mSeat = nullptr; }
    if (mXdgToplevel) { xdg_toplevel_destroy(mXdgToplevel); mXdgToplevel = nullptr; }
    if (mXdgSurface) { xdg_surface_destroy(mXdgSurface); mXdgSurface = nullptr; }
    if (mSurface) { wl_surface_destroy(mSurface); mSurface = nullptr; }
    if (mWmBase) { xdg_wm_base_destroy(mWmBase); mWmBase = nullptr; }
    if (mShm) { wl_shm_destroy(mShm); mShm = nullptr; }
    if (mCompositor) { wl_compositor_destroy(mCompositor); mCompositor = nullptr; }
    if (mRegistry) { wl_registry_destroy(mRegistry); mRegistry = nullptr; }
    if (mDisplay) { wl_display_disconnect(mDisplay); mDisplay = nullptr; }
    mOpaqueRegionSig = "full";
    mConfigured = false;
}

bool WlCairoWindow::rebindSelfManagedWeston() {
    if (!mSelfManagedWestonActive && mSelfWestonPid <= 0) {
        return false;
    }
    mLastWestonRebindMs = window_internal::windowMonotonicMs();
    disconnectWaylandClientOnly();
    stopSelfManagedWeston();
    if (!connectWaylandClientAndRenderer(/*allowBootstrapWeston=*/true)) {
        fprintf(stderr, "[OpenFalcon/Weston] Rebind failed\n");
        return false;
    }
    mLastPresentMs = 0;
    invalidateDirtyTracking();
    mDirty = true;
    fprintf(stderr, "[OpenFalcon/Weston] Rebound self-managed compositor pid=%d\n", mSelfWestonPid);
    return true;
}
#endif

void WlCairoWindow::shutdown() {
    openfalcon::setExternalVideoUnderlayWakeCallback(nullptr);
    openfalcon::clearExternalVideoUnderlayFrame();
#if !defined(OF_DISPLAY_SHM_PROXY)
    shutdownHostVfb();
#endif
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        mKms->shutdown();
        mKms.reset();
    }
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy) {
        mShmProxy->shutdown();
        mShmProxy.reset();
    }
#elif defined(OF_DISPLAY_WAYLAND)
    disconnectWaylandClientOnly();
    closeWaylandEvdevFallback();
    stopSelfManagedWeston();
    mSelfManagedWestonActive = false;
#endif
    clearScaledSprites();
    if (mMeasureCr) {
        cairo_destroy(mMeasureCr);
        mMeasureCr = nullptr;
    }
    if (mMeasureSurface) {
        cairo_surface_destroy(mMeasureSurface);
        mMeasureSurface = nullptr;
    }
    mConfigured = false;
}

int WlCairoWindow::getDisplayFd() const {
#if defined(OF_DISPLAY_WAYLAND)
    return mDisplay ? wl_display_get_fd(mDisplay) : -1;
#else
    return -1;
#endif
}

bool WlCairoWindow::dispatchPending() {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    if (wl_display_dispatch_pending(mDisplay) < 0) return false;
    if (wl_display_prepare_read(mDisplay) == 0) {
        wl_display_read_events(mDisplay);
    }
    return wl_display_dispatch_pending(mDisplay) >= 0;
#else
    return true;
#endif
}

bool WlCairoWindow::tryPrepareRead() {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    if (wl_display_prepare_read(mDisplay) != 0) {
        return false;
    }
    wl_display_flush(mDisplay);
    return true;
#else
    return false;
#endif
}

bool WlCairoWindow::dispatchPendingOnly() {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    return wl_display_dispatch_pending(mDisplay) >= 0;
#else
    return true;
#endif
}

bool WlCairoWindow::finishRead(bool hasInput) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mDisplay) return false;
    if (hasInput) {
        if (wl_display_read_events(mDisplay) < 0) return false;
    } else {
        wl_display_cancel_read(mDisplay);
    }
    return wl_display_dispatch_pending(mDisplay) >= 0;
#else
    (void)hasInput;
    return true;
#endif
}

void WlCairoWindow::flush() {
#if defined(OF_DISPLAY_WAYLAND)
    if (mDisplay) wl_display_flush(mDisplay);
#endif
}

void WlCairoWindow::onSurfaceFrameDone() {
#if defined(OF_DISPLAY_WAYLAND)
    if (mFrameCallback) {
        wl_callback_destroy(mFrameCallback);
        mFrameCallback = nullptr;
    }
    mWakeFrameProbeArmed = false;
    mWakeFrameProbeDeadlineMs = 0;
#endif
    mFrameCallbackPending = false;
    mFrameCallbackArmedMs = 0;
}

bool WlCairoWindow::canPresentFrame(int64_t nowMs) const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->canPresentFrame(nowMs) : true;
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->canPresentFrame(nowMs) : true;
#else
    return !mFrameCallbackPending || (nowMs - mLastPresentMs >= 25);
#endif
}

int64_t WlCairoWindow::nextFrameWaitMs(int64_t nowMs) const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->nextFrameWaitMs(nowMs) : 0;
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->nextFrameWaitMs(nowMs) : 0;
#else
    if (!mFrameCallbackPending) return 0;
    int64_t elapsed = nowMs - mLastPresentMs;
    if (elapsed >= 25) return 0;
    return std::max<int64_t>(1, 25 - elapsed);
#endif
}

void WlCairoWindow::appendPollFds(std::vector<struct pollfd> &pfds) const {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->appendPollFds(pfds);
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy) mShmProxy->appendPollFds(pfds);
#elif defined(OF_DISPLAY_WAYLAND)
    if (mWlEvdevFd >= 0) {
        pfds.push_back(pollfd{mWlEvdevFd, POLLIN, 0});
    }
#else
    (void)pfds;
#endif
}

void WlCairoWindow::processPollEvents(const std::vector<struct pollfd> &pfds, size_t startIdx) {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->processPollEvents(pfds, startIdx);
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy) mShmProxy->processPollEvents(pfds, startIdx);
#elif defined(OF_DISPLAY_WAYLAND)
    if (mWlEvdevFd >= 0 && startIdx < pfds.size() &&
        (pfds[startIdx].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))) {
        drainWaylandEvdevEvents();
    }
#else
    (void)pfds;
    (void)startIdx;
#endif
}

int64_t WlCairoWindow::checkTouchTimers(int64_t nowMs) {
    int64_t best = -1;
    auto mergeWait = [&](int64_t dueMs) {
        if (dueMs <= 0) return;
        int64_t rem = (dueMs > nowMs) ? (dueMs - nowMs) : 0;
        if (best < 0 || rem < best) best = rem;
    };
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        int64_t kmsWait = mKms->checkTouchTimers(nowMs);
        if (kmsWait >= 0 && (best < 0 || kmsWait < best)) best = kmsWait;
    }
#elif defined(OF_DISPLAY_WAYLAND)
    int64_t evdevWait = mWlEvdevTracker.checkTimers(
        nowMs, [this](TouchPhase phase, int rawX, int rawY, int64_t evMs, uint32_t slot) {
            emitMappedWaylandEvdevTouch(phase, rawX, rawY, evMs, slot);
        });
    if (evdevWait >= 0 && (best < 0 || evdevWait < best)) best = evdevWait;

    for (uint32_t i = 0; i < kOfMaxTouchSlots; ++i) {
        auto &slot = g_touch.slots[i];
        if (slot.active && slot.holdingSynthUp) {
            if (nowMs >= slot.synthHoldUntilMs) {
                double lx = slot.lastX;
                double ly = slot.lastY;
                slot.reset();
                onSurfaceInput(TouchPhase::Up, lx, ly, nowMs, i);
            } else {
                mergeWait(slot.synthHoldUntilMs);
            }
        }
    }
#else
    (void)nowMs;
    (void)mergeWait;
#endif
    return best;
}

void WlCairoWindow::setScreenPower(bool on) {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->setScreenPower(on);
#elif defined(OF_DISPLAY_WAYLAND)
    // Hardware /usr/bin/hal-screen transitions are owned by DeviceHalHub::setScreenOff to avoid racing duplicate calls.
    if (!on) {
        mWlEvdevTracker.cancelAll(
            window_internal::windowMonotonicMs(), [this](TouchPhase phase, int rawX, int rawY, int64_t evMs, uint32_t slot) {
                emitMappedWaylandEvdevTouch(phase, rawX, rawY, evMs, slot);
            });
        mDpmsWaitStartMs = 0;
        mWakeFrameProbeArmed = false;
        mWakeFrameProbeDeadlineMs = 0;
    }
    mWlScreenPowerOff = !on;
    if (on) {
        invalidateDirtyTracking();
        mDirty = true;
    }
#else
    (void)on;
#endif
}

void WlCairoWindow::onDisplayHardwareWoke() {
#if defined(OF_DISPLAY_WAYLAND)
    setScreenPower(true);
    if (!mTouch) {
        closeWaylandEvdevFallback();
        initWaylandEvdevFallback();
    }
    if (mSelfManagedWestonActive || mSelfWestonPid > 0) {
        bool deadCompositor = false;
        if (mSelfWestonPid > 0) {
            int wst = 0;
            pid_t wr = waitpid(static_cast<pid_t>(mSelfWestonPid), &wst, WNOHANG);
            if (wr == static_cast<pid_t>(mSelfWestonPid) || (wr < 0 && errno == ECHILD)) {
                mSelfWestonPid = -1;
                deadCompositor = true;
            }
        } else {
            deadCompositor = true;
        }
        if (deadCompositor) {
            (void)rebindSelfManagedWeston();
        } else {
            // Avoid unconditional Weston teardown on every wake (causes visible screen flash).
            // Defer commits until DRM DPMS reaches On, and arm a fast post-wake frame probe.
            mDpmsWaitStartMs = 0;
            mWakeFrameProbeArmed = true;
            mWakeFrameProbeDeadlineMs = 0;
            invalidateDirtyTracking();
            mDirty = true;
        }
    } else {
        invalidateDirtyTracking();
        mDirty = true;
    }
#else
    setScreenPower(true);
    invalidateDirtyTracking();
    mDirty = true;
#endif
}

void WlCairoWindow::setAppWorkspace(const std::string &workspaceDir,
                                    const std::string &dataDir,
                                    const std::string &appId) {
    if (mWorkspaceDir != workspaceDir || mDataDir != dataDir || mAppId != appId) {
        invalidateDirtyTracking();
    }
    mWorkspaceDir = workspaceDir;
    mDataDir = dataDir;
    mAppId = appId;
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer) mGlRenderer->setWorkspaceDir(workspaceDir);
#endif
}

int64_t WlCairoWindow::checkTimers(int64_t nowMs) {
    int64_t nextWait = -1;
    auto mergeWait = [&](int64_t t) {
        if (t < 0) return;
        if (nextWait < 0 || t < nextWait) nextWait = t;
    };

    if (!mToast.text.empty()) {
        if (nowMs >= mToast.expireMs) {
            mToast.text.clear();
            mToast.expireMs = 0;
            mDirty = true;
        } else {
            mergeWait(mToast.expireMs - nowMs);
        }
    }
    if (mHeadsUp.active && !mHeadsUp.dragging) {
        if (nowMs >= mHeadsUp.expireMs) {
            dismissHeadsUpBanner();
        } else {
            mergeWait(mHeadsUp.expireMs - nowMs);
        }
    }
    if (mIme && mIme->isActive()) {
        std::string beforeSig = mIme->modalSignature();
        int64_t imeWait = mIme->checkTimers(nowMs);
        if (mIme->modalSignature() != beforeSig) {
            mDirty = true;
        }
        mergeWait(imeWait);
    }
#if defined(OF_DISPLAY_SHM_PROXY)
    if (mShmProxy && mShmProxy->needsVfbPoll()) {
        mDirty = true;
        mergeWait(33);
    }
#else
    if (mHostVfbActive.load(std::memory_order_acquire)) {
        mDirty = true;
        mergeWait(33);
    }
#endif
#if defined(OF_DISPLAY_WAYLAND)
    if (mSelfManagedWestonActive || mSelfWestonPid > 0) {
        if (!mWlScreenPowerOff && mDpmsWaitStartMs > 0) {
            mergeWait(20);
        }
        const bool fastWakeProbe = (mWakeFrameProbeDeadlineMs > 0);
        const int64_t stallLimitMs = fastWakeProbe ? 220 : 900;
        const int64_t rebindCooldownMs = fastWakeProbe ? 600 : 3000;
        const bool canRecover = !mWlScreenPowerOff &&
                                (mLastWestonRebindMs == 0 || (nowMs - mLastWestonRebindMs) >= rebindCooldownMs);
        bool deadCompositor = false;
        if (mSelfWestonPid > 0) {
            int wst = 0;
            pid_t wr = waitpid(static_cast<pid_t>(mSelfWestonPid), &wst, WNOHANG);
            if (wr == static_cast<pid_t>(mSelfWestonPid) || (wr < 0 && errno == ECHILD)) {
                mSelfWestonPid = -1;
                deadCompositor = true;
            }
        } else if (mSelfManagedWestonActive) {
            deadCompositor = true;
        }
        bool stalledFrame = false;
        if (!deadCompositor && canRecover && mFrameCallbackPending) {
            const int64_t armedSince = (mFrameCallbackArmedMs > 0) ? mFrameCallbackArmedMs : mLastPresentMs;
            if (armedSince > 0) {
                const int64_t pendingMs = nowMs - armedSince;
                if (pendingMs >= stallLimitMs) {
                    const auto &prof = activeDeviceProfile();
                    const std::string blTxt = prof.hal.backlightPath.empty()
                                                  ? std::string()
                                                  : readSmallSysfsText(prof.hal.backlightPath.c_str());
                    const int blVal = !blTxt.empty() ? std::atoi(blTxt.c_str()) : 1;
                    const auto dpms = display_power::readDrmConnectorDpmsState(mSelfWestonDrmDpmsPath);
                    if (blVal > 0 && dpms != display_power::DrmDpmsState::Off) {
                        stalledFrame = true;
                    }
                } else {
                    mergeWait(stallLimitMs - pendingMs);
                }
            }
        }
        if (canRecover && (deadCompositor || stalledFrame)) {
            fprintf(stderr, "[OpenFalcon/Weston] Recovering %s compositor...\n",
                    deadCompositor ? "exited" : "wedged");
            (void)rebindSelfManagedWeston();
            return 0;
        }
    }
#endif
    const uint64_t extVidSeq = openfalcon::getExternalVideoUnderlaySeq();
    if (extVidSeq != mLastExternalVideoSeq) {
        mLastExternalVideoSeq = extVidSeq;
        mDirty.store(true, std::memory_order_release);
    }
    if (extVidSeq != 0) {
        mergeWait(33);
    }
    return nextWait;
}

#if !defined(OF_DISPLAY_SHM_PROXY)
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

void WlCairoWindow::initHostVfb() {
    if (mLogicalW <= 0 || mLogicalH <= 0) return;
    const size_t expectedSize = static_cast<size_t>(mLogicalW) * 4ULL * static_cast<size_t>(mLogicalH) * 2ULL;
    if (mHostVfbFd >= 0 && mHostVfbMap && mHostVfbSize == expectedSize) {
        return;
    }
    shutdownHostVfb();

    int fd = static_cast<int>(::syscall(SYS_memfd_create, "of-host-vfb", MFD_CLOEXEC));
    if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(expectedSize)) != 0) {
        if (fd >= 0) ::close(fd);
        return;
    }
    void *mapped = ::mmap(nullptr, expectedSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        ::close(fd);
        return;
    }
    mHostVfbFd = fd;
    mHostVfbMap = static_cast<uint8_t *>(mapped);
    mHostVfbSize = expectedSize;
    std::memset(mHostVfbMap, 0, mHostVfbSize);

    vhalConfigureExternalVfb(
        mHostVfbFd, mLogicalW, mLogicalH,
        [this](uint32_t yOffset) {
            mHostVfbYOffset.store(yOffset, std::memory_order_release);
            mHostVfbActive.store(true, std::memory_order_release);
            mHostVfbPanCount.fetch_add(1u, std::memory_order_release);
            mHostVfbEverVisible = true;
            mDirty.store(true, std::memory_order_release);
            if (mAsyncWakeCb) mAsyncWakeCb();
        },
        [this](bool active) {
            mHostVfbActive.store(active, std::memory_order_release);
            if (!active) {
                mHostVfbYOffset.store(0u, std::memory_order_release);
                mHostVfbPanCount.store(0u, std::memory_order_release);
                mHostVfbEverVisible = false;
            }
            mDirty.store(true, std::memory_order_release);
            if (mAsyncWakeCb) mAsyncWakeCb();
        });
}

void WlCairoWindow::shutdownHostVfb() {
    mHostVfbActive.store(false, std::memory_order_release);
    mHostVfbEverVisible = false;
    vhalConfigureExternalVfb(-1, 0, 0, nullptr, nullptr);
    if (mHostVfbMap && mHostVfbSize > 0) {
        ::munmap(mHostVfbMap, mHostVfbSize);
        mHostVfbMap = nullptr;
        mHostVfbSize = 0;
    }
    if (mHostVfbFd >= 0) {
        ::close(mHostVfbFd);
        mHostVfbFd = -1;
    }
}

bool WlCairoWindow::hasNonZeroHostVfbPixels(uint32_t yOffset) const {
    if (!mHostVfbMap || mHostVfbSize == 0 || mLogicalW <= 0 || mLogicalH <= 0) return false;
    const size_t stride = static_cast<size_t>(mLogicalW) * 4ULL;
    const size_t byteOff = static_cast<size_t>(yOffset) * stride;
    const size_t planeBytes = static_cast<size_t>(mLogicalH) * stride;
    if (byteOff + planeBytes > mHostVfbSize) return false;
    const auto *p = reinterpret_cast<const uint32_t *>(mHostVfbMap + byteOff);
    const size_t count = planeBytes / 4ULL;
    const size_t step = std::max<size_t>(1, count / 128);
    for (size_t i = 0; i < count; i += step) {
        if ((p[i] & 0x00FFFFFFu) != 0) return true;
    }
    return false;
}

void WlCairoWindow::paintHostVfbLayer(cairo_t *cr, DomNode *root) {
    if (!mHostVfbActive.load(std::memory_order_acquire) || !mHostVfbMap || mHostVfbSize == 0 ||
        mLogicalW <= 0 || mLogicalH <= 0) {
        return;
    }
    uint32_t yOff = mHostVfbYOffset.load(std::memory_order_acquire);
    if (yOff > static_cast<uint32_t>(mLogicalH)) yOff = 0;
    const int stride = mLogicalW * 4;
    const size_t byteOff = static_cast<size_t>(yOff) * static_cast<size_t>(stride);
    const size_t planeBytes = static_cast<size_t>(mLogicalH) * static_cast<size_t>(stride);
    if (byteOff + planeBytes > mHostVfbSize) return;

    bool hasHole = false;
    auto checkHole = [&](auto &self, DomNode *n) -> void {
        if (!n || hasHole || n->style.displayNone) return;
        if (!n->style.visibilityHidden && n->style.opacity > 0.002f &&
            n->layout.w > 0.5f && n->layout.h > 0.5f && n->tag == "hole") {
            hasHole = true;
            return;
        }
        for (DomNode *ch : n->children) {
            self(self, ch);
            if (hasHole) return;
        }
    };
    if (root) checkHole(checkHole, root);

    if (!mHostVfbEverVisible &&
        (mHostVfbPanCount.load(std::memory_order_acquire) > 0 || hasNonZeroHostVfbPixels(yOff))) {
        mHostVfbEverVisible = true;
    }
    if (!hasHole && !mHostVfbEverVisible) return;

    cairo_surface_t *vfbSurf = cairo_image_surface_create_for_data(
        mHostVfbMap + byteOff, CAIRO_FORMAT_RGB24, mLogicalW, mLogicalH, stride);
    if (vfbSurf && cairo_surface_status(vfbSurf) == CAIRO_STATUS_SUCCESS) {
        cairo_save(cr);
        cairo_set_operator(cr, hasHole ? CAIRO_OPERATOR_DEST_OVER : CAIRO_OPERATOR_OVER);
        cairo_set_source_surface(cr, vfbSurf, 0.0, 0.0);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    if (vfbSurf) cairo_surface_destroy(vfbSurf);
}
#endif

bool WlCairoWindow::isGpuAccelerated() const {
#if defined(OF_DISPLAY_WAYLAND)
    return mGlRenderer && mGlRenderer->isReady();
#else
    return false;
#endif
}

std::string WlCairoWindow::rendererName() const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->rendererName() : "Cairo-KMS";
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->rendererName() : "Cairo-SHM-Proxy";
#elif defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer && mGlRenderer->isReady()) {
        return mGlRenderer->rendererSummary();
    }
    return "Cairo-SHM";
#else
    return "Cairo-None";
#endif
}

size_t WlCairoWindow::glTextureCacheCount() const {
#if defined(OF_DISPLAY_WAYLAND)
    return (mGlRenderer && mGlRenderer->isReady()) ? mGlRenderer->textureCacheCount() : 0;
#else
    return 0;
#endif
}

int64_t WlCairoWindow::lastFrameUs() const {
#if defined(OF_DISPLAY_KMS)
    return mKms ? mKms->lastFrameUs() : 0;
#elif defined(OF_DISPLAY_SHM_PROXY)
    return mShmProxy ? mShmProxy->lastFrameUs() : 0;
#elif defined(OF_DISPLAY_WAYLAND)
    return (mGlRenderer && mGlRenderer->isReady()) ? mGlRenderer->lastFrameUs() : mLastShmFrameUs;
#else
    return 0;
#endif
}

void WlCairoWindow::replayDisplayList(cairo_t *cr, const DisplayList &dl) {
    for (const DisplayCommand &cmd : dl.commands) {
        switch (cmd.kind) {
            case DisplayCmdKind::PushFixedViewport: {
                cairo_save(cr);
                if (cr == mActiveSceneCr) {
                    // Reset transform & clip to logical viewport origin for position: fixed,
                    // while preserving any active physical dirty-rectangle damage clip.
                    cairo_reset_clip(cr);
                    cairo_identity_matrix(cr);
                    if (!mActivePhysicalDamageRects.empty()) {
                        for (const auto &dr : mActivePhysicalDamageRects) {
                            cairo_rectangle(cr, static_cast<double>(dr.x), static_cast<double>(dr.y),
                                            static_cast<double>(dr.w), static_cast<double>(dr.h));
                        }
                        cairo_clip(cr);
                    }
                    if (mSceneFlip180) {
                        cairo_translate(cr, mBufW, mBufH);
                        cairo_rotate(cr, M_PI);
                    }
                    cairo_translate(cr, 0.0, mStripMode ? mOffsetY : 0.0);
                    cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
                    cairo_clip(cr);
                    if (std::fabs(mActiveLayerOffsetY) > 0.05f) {
                        cairo_translate(cr, 0.0, mActiveLayerOffsetY);
                        cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
                        cairo_clip(cr);
                    }
                }
                break;
            }
            case DisplayCmdKind::PopFixedViewport: {
                cairo_restore(cr);
                break;
            }
            case DisplayCmdKind::PushTransform: {
                cairo_save(cr);
                cairo_translate(cr, cmd.lx, cmd.ly);
                const bool hasScale = (cmd.flags & kDisplayFlagHasScale) != 0;
                const bool hasRotate = (cmd.flags & kDisplayFlagHasRotate) != 0;
                if (hasScale || hasRotate) {
                    cairo_translate(cr, cmd.pivX, cmd.pivY);
                    if (hasRotate) cairo_rotate(cr, cmd.rotateDeg * (M_PI / 180.0));
                    if (hasScale) cairo_scale(cr, cmd.scaleX, cmd.scaleY);
                    cairo_translate(cr, -cmd.pivX, -cmd.pivY);
                }
                break;
            }
            case DisplayCmdKind::PopTransform: {
                cairo_restore(cr);
                break;
            }
            case DisplayCmdKind::PushGroupOpacity: {
                cairo_push_group(cr);
                break;
            }
            case DisplayCmdKind::PopGroupOpacity: {
                cairo_pop_group_to_source(cr);
                cairo_paint_with_alpha(cr, cmd.effOpacity);
                break;
            }
            case DisplayCmdKind::PushClip: {
                cairo_save(cr);
                if ((cmd.flags & kDisplayFlagRectOnlyClip) != 0 || !cmd.radii.hasAny(0.5f)) {
                    cairo_rectangle(cr, cmd.lx, cmd.ly, std::round(cmd.w), std::round(cmd.h));
                } else {
                    window_internal::windowRoundedRectPath4(cr, cmd.lx, cmd.ly, cmd.w, cmd.h,
                                     cmd.radii.tl, cmd.radii.tr, cmd.radii.br, cmd.radii.bl);
                }
                cairo_clip(cr);
                break;
            }
            case DisplayCmdKind::PopClip: {
                cairo_restore(cr);
                break;
            }
            case DisplayCmdKind::RotatedSubtreeFallback: {
                break;
            }
            case DisplayCmdKind::PrefetchImage: {
                if (cmd.strIdx != 0) {
                    (void)resolveImageSurface(dl.getString(cmd.strIdx), cmd.node);
                }
                break;
            }
            case DisplayCmdKind::SolidRoundedRect: {
                if (cmd.color.a <= 0.002f) break;
                if (cmd.radii.hasAny(0.25f)) {
                    window_internal::windowRoundedRectPath4(cr, cmd.lx, cmd.ly, cmd.w, cmd.h,
                                     cmd.radii.tl, cmd.radii.tr, cmd.radii.br, cmd.radii.bl);
                } else {
                    cairo_rectangle(cr, cmd.lx, cmd.ly, cmd.w, cmd.h);
                }
                cairo_set_source_rgba(cr, cmd.color.r, cmd.color.g, cmd.color.b, cmd.color.a);
                cairo_fill(cr);
                break;
            }
            case DisplayCmdKind::LinearGradientRect: {
                DomNode *node = cmd.node;
                if (!node) break;
                const ComputedStyle &st = node->style;
                if (!st.bgGradient.active || st.bgGradient.stops.size() < 2) break;
                const double rad = static_cast<double>(st.bgGradient.angleDeg) * (M_PI / 180.0);
                const double dx = std::sin(rad);
                const double dy = -std::cos(rad);
                const double halfLen = 0.5 * (std::fabs(cmd.w * dx) + std::fabs(cmd.h * dy));
                const double cx = cmd.lx + cmd.w * 0.5;
                const double cy = cmd.ly + cmd.h * 0.5;
                const double bx0 = cx - dx * halfLen;
                const double by0 = cy - dy * halfLen;
                const double bx1 = cx + dx * halfLen;
                const double by1 = cy + dy * halfLen;
                double minOff = st.bgGradient.stops.front().offset;
                double maxOff = st.bgGradient.stops.back().offset;
                for (const auto &gs : st.bgGradient.stops) {
                    minOff = std::min(minOff, static_cast<double>(gs.offset));
                    maxOff = std::max(maxOff, static_cast<double>(gs.offset));
                }
                const double offSpan = maxOff - minOff;
                const double gx0 = (offSpan > 1e-4) ? (bx0 + (bx1 - bx0) * minOff) : bx0;
                const double gy0 = (offSpan > 1e-4) ? (by0 + (by1 - by0) * minOff) : by0;
                const double gx1 = (offSpan > 1e-4) ? (bx0 + (bx1 - bx0) * maxOff) : bx1;
                const double gy1 = (offSpan > 1e-4) ? (by0 + (by1 - by0) * maxOff) : by1;
                cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
                for (const auto &gs : st.bgGradient.stops) {
                    double normOff = (offSpan > 1e-4) ? std::clamp((static_cast<double>(gs.offset) - minOff) / offSpan, 0.0, 1.0) : 0.0;
                    cairo_pattern_add_color_stop_rgba(pat, normOff, gs.color.r, gs.color.g, gs.color.b, gs.color.a);
                }
                window_internal::windowNodeRoundedRectPath(cr, cmd.lx, cmd.ly, cmd.w, cmd.h, st);
                cairo_set_source(cr, pat);
                cairo_fill(cr);
                cairo_pattern_destroy(pat);
                break;
            }
            case DisplayCmdKind::ImageQuad: {
                if (cmd.strIdx == 0) break;
                const std::string &src = dl.getString(cmd.strIdx);
                const bool isBg = (cmd.flags & kDisplayFlagBgImage) != 0;
                cairo_surface_t *img = resolveImageSurface(src, isBg ? nullptr : cmd.node);
                if (!img) break;
                const int iw = cairo_image_surface_get_width(img);
                const int ih = cairo_image_surface_get_height(img);
                if (iw <= 0 || ih <= 0) break;
                const int tw = std::max(1, static_cast<int>(std::lround(cmd.w)));
                const int th = std::max(1, static_cast<int>(std::lround(cmd.h)));
                const ComputedStyle *stp = cmd.node ? &cmd.node->style : nullptr;
                if (isBg) {
                    cairo_surface_t *sp = (stp && stp->hasPerCornerRadius)
                                              ? nullptr
                                              : resolveScaledSprite(src, img, tw, th, stp ? stp->borderRadius : 0.0f, "bg");
                    if (sp) {
                        cairo_save(cr);
                        cairo_set_source_surface(cr, sp, cmd.lx, cmd.ly);
                        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
                        cairo_paint(cr);
                        cairo_restore(cr);
                    } else {
                        cairo_save(cr);
                        if (stp) window_internal::windowNodeRoundedRectPath(cr, cmd.lx, cmd.ly, cmd.w, cmd.h, *stp);
                        else cairo_rectangle(cr, cmd.lx, cmd.ly, cmd.w, cmd.h);
                        cairo_clip(cr);
                        cairo_translate(cr, cmd.lx, cmd.ly);
                        cairo_scale(cr, cmd.w / static_cast<double>(iw), cmd.h / static_cast<double>(ih));
                        cairo_set_source_surface(cr, img, 0, 0);
                        cairo_paint(cr);
                        cairo_restore(cr);
                    }
                } else {
                    std::string resizeKey;
                    const ImageFitMode mode = resolveNodeImageFitMode(cmd.node, &resizeKey);
                    const bool isLeaf = (cmd.flags & kDisplayFlagLeafImage) != 0;
                    const bool parentClipped = (cmd.flags & kDisplayFlagParentClipped) != 0;
                    const bool skipCache = (cmd.flags & kDisplayFlagSkipScaledCache) != 0;
                    const float bakeRadius = (isLeaf && !parentClipped && stp) ? stp->borderRadius : 0.0f;
                    cairo_surface_t *sp = skipCache
                                              ? nullptr
                                              : resolveScaledSprite(src, img, tw, th, bakeRadius, resizeKey);
                    if (sp) {
                        cairo_save(cr);
                        cairo_set_source_surface(cr, sp, cmd.lx, cmd.ly);
                        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
                        cairo_paint(cr);
                        cairo_restore(cr);
                    } else {
                        float dx = 0.0f, dy = 0.0f, dw = cmd.w, dh = cmd.h;
                        computeImageFitRect(mode, cmd.w, cmd.h, iw, ih, dx, dy, dw, dh);
                        cairo_save(cr);
                        if (bakeRadius > 0.5f && stp) {
                            window_internal::windowNodeRoundedRectPath(cr, cmd.lx, cmd.ly, cmd.w, cmd.h, *stp);
                            cairo_clip(cr);
                        }
                        cairo_translate(cr, cmd.lx + dx, cmd.ly + dy);
                        cairo_scale(cr, dw / static_cast<double>(iw), dh / static_cast<double>(ih));
                        cairo_set_source_surface(cr, img, 0, 0);
                        cairo_paint(cr);
                        cairo_restore(cr);
                    }
                }
                break;
            }
            case DisplayCmdKind::HoleUnderlay: {
                const uint32_t *vidPx = nullptr;
                int vw = 0, vh = 0, vstride = 0;
                uint64_t vseq = 0;
                if (openfalcon::lockExternalVideoUnderlayFrame(&vidPx, &vw, &vh, &vstride, &vseq)) {
                    cairo_save(cr);
                    cairo_rectangle(cr, cmd.lx, cmd.ly, cmd.w, cmd.h);
                    cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
                    cairo_fill_preserve(cr);
                    cairo_clip(cr);
                    cairo_surface_t *vsuf = cairo_image_surface_create_for_data(
                        reinterpret_cast<unsigned char *>(const_cast<uint32_t *>(vidPx)),
                        CAIRO_FORMAT_ARGB32, vw, vh, vstride);
                    if (vsuf && cairo_surface_status(vsuf) == CAIRO_STATUS_SUCCESS && vw > 0 && vh > 0) {
                        float dx = 0.0f, dy = 0.0f, dw = cmd.w, dh = cmd.h;
                        computeImageFitRect(ImageFitMode::Contain, cmd.w, cmd.h, vw, vh, dx, dy, dw, dh);
                        cairo_translate(cr, cmd.lx + dx, cmd.ly + dy);
                        cairo_scale(cr, dw / static_cast<double>(vw), dh / static_cast<double>(vh));
                        cairo_set_source_surface(cr, vsuf, 0.0, 0.0);
                        cairo_paint(cr);
                    }
                    if (vsuf) cairo_surface_destroy(vsuf);
                    cairo_restore(cr);
                    openfalcon::unlockExternalVideoUnderlayFrame();
                } else {
                    cairo_save(cr);
                    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
                    cairo_rectangle(cr, cmd.lx, cmd.ly, cmd.w, cmd.h);
                    cairo_fill(cr);
                    cairo_restore(cr);
                }
                break;
            }
            case DisplayCmdKind::CanvasOrVideo: {
                DomNode *node = cmd.node;
                if (!node) break;
                if (node->canvasSurface) {
                    int cw = cairo_image_surface_get_width(node->canvasSurface);
                    int ch = cairo_image_surface_get_height(node->canvasSurface);
                    if (cw > 0 && ch > 0) {
                        bool wantNearest = false;
                        if (auto it = node->attrs.find("imageRendering"); it != node->attrs.end() && it->second == "pixelated") {
                            wantNearest = true;
                        } else if (auto it2 = node->attrs.find("image-rendering"); it2 != node->attrs.end() && it2->second == "pixelated") {
                            wantNearest = true;
                        }
                        cairo_save(cr);
                        cairo_translate(cr, cmd.lx, cmd.ly);
                        cairo_scale(cr, cmd.w / cw, cmd.h / ch);
                        cairo_set_source_surface(cr, node->canvasSurface, 0, 0);
                        if (wantNearest) {
                            cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
                        }
                        cairo_paint(cr);
                        cairo_restore(cr);
                    }
                } else if (node->tag == "video") {
                    cairo_save(cr);
                    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, node->style.opacity);
                    cairo_rectangle(cr, cmd.lx, cmd.ly, cmd.w, cmd.h);
                    cairo_fill(cr);
                    if (cmd.strIdx != 0) {
                        cairo_surface_t *posterImg = resolveImageSurface(dl.getString(cmd.strIdx), node);
                        if (posterImg) {
                            int iw = cairo_image_surface_get_width(posterImg);
                            int ih = cairo_image_surface_get_height(posterImg);
                            if (iw > 0 && ih > 0) {
                                float dx = 0.0f, dy = 0.0f, dw = cmd.w, dh = cmd.h;
                                computeImageFitRect(ImageFitMode::Contain, cmd.w, cmd.h, iw, ih, dx, dy, dw, dh);
                                cairo_translate(cr, cmd.lx + dx, cmd.ly + dy);
                                cairo_scale(cr, dw / static_cast<double>(iw), dh / static_cast<double>(ih));
                                cairo_set_source_surface(cr, posterImg, 0, 0);
                                cairo_paint_with_alpha(cr, node->style.opacity);
                            }
                        }
                    }
                    cairo_restore(cr);
                }
                break;
            }
            case DisplayCmdKind::RichText: {
                DomNode *node = cmd.node;
                if (!node) break;
                const ComputedStyle &st = node->style;
                float padL = st.paddingLeft.resolve(cmd.w, mLogicalW, mLogicalH);
                float padR = st.paddingRight.resolve(cmd.w, mLogicalW, mLogicalH);
                float padT = st.paddingTop.resolve(cmd.w, mLogicalW, mLogicalH);
                float padB = st.paddingBottom.resolve(cmd.w, mLogicalW, mLogicalH);
                if (std::isnan(padL)) padL = 0;
                if (std::isnan(padR)) padR = 0;
                if (std::isnan(padT)) padT = 0;
                if (std::isnan(padB)) padB = 0;
                padL += st.borderLeftWidth;
                padR += st.borderRightWidth;
                padT += st.borderTopWidth;
                padB += st.borderBottomWidth;
                float availW = std::max(1.0f, cmd.w - padL - padR);
                RichTextLayout rtl = computeRichTextLayout(node, availW, mLogicalW, mLogicalH, 1.0f, cr);
                if (!rtl.fragments.empty()) {
                    float baseLineH = st.lineHeight > 0.0f
                                          ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                                          : std::round(st.fontSize * 1.32f);
                    float baseTop = padT;
                    if (rtl.height > 0.5f && cmd.h > rtl.height + padT + padB && rtl.height <= baseLineH * 1.25f) {
                        baseTop = std::max(padT, (cmd.h - rtl.height) * 0.5f);
                    }
                    paintRichTextLayout(cr, rtl, node, cmd.lx + padL, cmd.ly + baseTop, 1.0f,
                                        [this](const std::string &src, DomNode *owner) {
                                            return resolveImageSurface(src, owner);
                                        });
                }
                break;
            }
            case DisplayCmdKind::Text: {
                DomNode *node = cmd.node;
                if (!node || !cmd.textPtr || cmd.textPtr->empty()) break;
                const ComputedStyle &st = node->style;
                const std::string &txt = *cmd.textPtr;
                float padL = st.paddingLeft.resolve(cmd.w, mLogicalW, mLogicalH);
                float padR = st.paddingRight.resolve(cmd.w, mLogicalW, mLogicalH);
                float padT = st.paddingTop.resolve(cmd.w, mLogicalW, mLogicalH);
                if (std::isnan(padL)) padL = 0;
                if (std::isnan(padR)) padR = 0;
                if (std::isnan(padT)) padT = 0;
                padL += st.borderLeftWidth;
                padR += st.borderRightWidth;
                padT += st.borderTopWidth;

                float availW = std::max(1.0f, cmd.w - padL - padR);
                float lineH = st.lineHeight > 0.0f
                                  ? (st.lineHeight <= 4.0f ? st.fontSize * st.lineHeight : st.lineHeight)
                                  : std::round(st.fontSize * 1.32f);

                selectUiFontFace(cr, defaultUiFontFamily(),
                                 st.fontItalic ? CAIRO_FONT_SLANT_ITALIC : CAIRO_FONT_SLANT_NORMAL,
                                 st.fontWeight >= 600 ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
                cairo_set_font_size(cr, st.fontSize);
                cairo_font_extents_t fext{};
                cairo_font_extents(cr, &fext);
                cairo_set_source_rgba(cr, cmd.color.r, cmd.color.g, cmd.color.b, cmd.color.a);

                std::vector<std::string> drawLines;
                std::vector<size_t> cpOffsets;
                std::string subBuf;
                size_t lineStart = 0;
                while (lineStart <= txt.size()) {
                    size_t nl = txt.find('\n', lineStart);
                    std::string para = (nl == std::string::npos) ? txt.substr(lineStart)
                                                                 : txt.substr(lineStart, nl - lineStart);
                    if (para.empty()) {
                        drawLines.emplace_back("");
                    } else {
                        double fullW = measureCairoTextWithFallback(
                            cr, para.c_str(), st.fontSize, st.fontWeight, st.fontItalic);
                        if (fullW <= availW + 1.5) {
                            drawLines.push_back(std::move(para));
                            if (st.maxLines > 0 && static_cast<int>(drawLines.size()) >= st.maxLines &&
                                nl != std::string::npos && !drawLines.back().empty()) {
                                window_internal::windowPopLastUtf8(drawLines.back());
                                drawLines.back() += "…";
                            }
                        } else {
                            cpOffsets.clear();
                            cpOffsets.push_back(0);
                            for (size_t p = 0; p < para.size();) {
                                p = window_internal::windowNextUtf8(para, p);
                                cpOffsets.push_back(p);
                            }
                            size_t idx = 0;
                            const size_t nCp = cpOffsets.size() - 1;
                            while (idx < nCp) {
                                size_t lo = idx + 1;
                                size_t hi = nCp;
                                size_t bestIdx = idx + 1;
                                while (lo <= hi) {
                                    size_t mid = lo + (hi - lo) / 2;
                                    subBuf.assign(para, cpOffsets[idx], cpOffsets[mid] - cpOffsets[idx]);
                                    double w = measureCairoTextWithFallback(
                                        cr, subBuf.c_str(), st.fontSize, st.fontWeight, st.fontItalic);
                                    if (w <= availW + 1.5 || mid == idx + 1) {
                                        bestIdx = mid;
                                        lo = mid + 1;
                                    } else {
                                        hi = mid - 1;
                                    }
                                }
                                drawLines.push_back(para.substr(cpOffsets[idx], cpOffsets[bestIdx] - cpOffsets[idx]));
                                idx = bestIdx;
                                if (st.maxLines > 0 && static_cast<int>(drawLines.size()) >= st.maxLines) {
                                    if (idx < nCp || nl != std::string::npos) {
                                        if (!drawLines.back().empty()) {
                                            window_internal::windowPopLastUtf8(drawLines.back());
                                            drawLines.back() += "…";
                                        }
                                    }
                                    break;
                                }
                            }
                        }
                    }
                    if (st.maxLines > 0 && static_cast<int>(drawLines.size()) >= st.maxLines) break;
                    if (nl == std::string::npos) break;
                    lineStart = nl + 1;
                }

                float totalTextH = static_cast<float>(drawLines.size()) * lineH;
                float baseTop = padT;
                if (drawLines.size() == 1 && cmd.h > totalTextH + padT) {
                    baseTop = std::max(padT, (cmd.h - lineH) * 0.5f);
                }

                for (size_t i = 0; i < drawLines.size(); ++i) {
                    const std::string &ln = drawLines[i];
                    if (ln.empty()) continue;
                    double tw = measureCairoTextWithFallback(
                        cr, ln.c_str(), st.fontSize, st.fontWeight, st.fontItalic);
                    double tx = cmd.lx + padL;
                    if (st.textAlign == TextAlign::Center) {
                        tx = cmd.lx + padL + std::max(0.0, (availW - tw) * 0.5);
                    } else if (st.textAlign == TextAlign::Right) {
                        tx = cmd.lx + padL + std::max(0.0, availW - tw);
                    }
                    double ty = computeOpticalBaselineY(cmd.ly + baseTop + i * lineH, lineH,
                                                        st.fontSize, fext.ascent, fext.descent);
                    drawCairoTextWithFallback(cr, tx, ty, ln.c_str(),
                                              st.fontSize, st.fontWeight, st.fontItalic);

                    if (st.textDecoration != TextDecoration::None && tw > 0.5) {
                        double lw = std::max(1.0, std::round(st.fontSize * 0.06));
                        double decY = (st.textDecoration == TextDecoration::Underline)
                                          ? (ty + std::max(2.0, st.fontSize * 0.12))
                                          : (ty - st.fontSize * 0.30);
                        cairo_set_line_width(cr, lw);
                        cairo_move_to(cr, tx, decY);
                        cairo_line_to(cr, tx + tw, decY);
                        cairo_stroke(cr);
                    }
                }
                break;
            }
            case DisplayCmdKind::BorderBox: {
                DomNode *node = cmd.node;
                if (!node) break;
                const ComputedStyle &st = node->style;
                const float bw = std::max({st.borderTopWidth, st.borderRightWidth,
                                           st.borderBottomWidth, st.borderLeftWidth});
                if (bw > 0.1f) {
                    cairo_set_source_rgba(cr, cmd.color.r, cmd.color.g, cmd.color.b, cmd.color.a);
                    cairo_set_line_width(cr, bw);
                    if (st.borderTopWidth > 0 && st.borderRightWidth > 0 &&
                        st.borderBottomWidth > 0 && st.borderLeftWidth > 0) {
                        window_internal::windowNodeRoundedRectPath(cr, cmd.lx + bw * 0.5, cmd.ly + bw * 0.5,
                                            cmd.w - bw, cmd.h - bw, st, bw * 0.5);
                        cairo_stroke(cr);
                    } else {
                        if (st.borderTopWidth > 0) {
                            cairo_set_line_width(cr, st.borderTopWidth);
                            cairo_move_to(cr, cmd.lx, cmd.ly + st.borderTopWidth * 0.5);
                            cairo_line_to(cr, cmd.lx + cmd.w, cmd.ly + st.borderTopWidth * 0.5);
                            cairo_stroke(cr);
                        }
                        if (st.borderBottomWidth > 0) {
                            cairo_set_line_width(cr, st.borderBottomWidth);
                            cairo_move_to(cr, cmd.lx, cmd.ly + cmd.h - st.borderBottomWidth * 0.5);
                            cairo_line_to(cr, cmd.lx + cmd.w, cmd.ly + cmd.h - st.borderBottomWidth * 0.5);
                            cairo_stroke(cr);
                        }
                        if (st.borderLeftWidth > 0) {
                            cairo_set_line_width(cr, st.borderLeftWidth);
                            cairo_move_to(cr, cmd.lx + st.borderLeftWidth * 0.5, cmd.ly);
                            cairo_line_to(cr, cmd.lx + st.borderLeftWidth * 0.5, cmd.ly + cmd.h);
                            cairo_stroke(cr);
                        }
                        if (st.borderRightWidth > 0) {
                            cairo_set_line_width(cr, st.borderRightWidth);
                            cairo_move_to(cr, cmd.lx + cmd.w - st.borderRightWidth * 0.5, cmd.ly);
                            cairo_line_to(cr, cmd.lx + cmd.w - st.borderRightWidth * 0.5, cmd.ly + cmd.h);
                            cairo_stroke(cr);
                        }
                    }
                }
                break;
            }
        }
    }
}

void WlCairoWindow::paintNode(cairo_t *cr, DomNode *node) {
    if (!cr || !node) return;
    double cx1 = 0.0, cy1 = 0.0, cx2 = 0.0, cy2 = 0.0;
    cairo_clip_extents(cr, &cx1, &cy1, &cx2, &cy2);

    DisplayListRecordParams rp{};
    rp.originX = 0.0f;
    rp.originY = 0.0f;
    rp.fixedOriginY = 0.0f;
    rp.logicalW = mLogicalW;
    rp.logicalH = mLogicalH;
    if (cx2 > cx1 && cy2 > cy1) {
        rp.hasRootClip = true;
        rp.rootClipX0 = static_cast<float>(cx1);
        rp.rootClipY0 = static_cast<float>(cy1);
        rp.rootClipX1 = static_cast<float>(cx2);
        rp.rootClipY1 = static_cast<float>(cy2);
    }
    rp.delegateRotatedContainerSubtree = false;
    rp.emitImagePrefetch = false;

    const bool useMemberList = (mCairoReplayDepth == 0);
    DisplayList localList;
    DisplayList &dl = useMemberList ? mCairoDisplayList : localList;
    struct DepthGuard {
        int &d;
        DepthGuard(int &ref) : d(ref) { ++d; }
        ~DepthGuard() { --d; }
    } guard{mCairoReplayDepth};

    recordDomDisplayList(node, rp, dl);
    replayDisplayList(cr, dl);
}

void WlCairoWindow::setGripHand(PenGripHand hand) {
    const auto &prof = activeDeviceProfile();
    if (!prof.supportsLeftHandMode) {
        hand = PenGripHand::Right;
    }
    bool rot180 = !prof.quirks.westonHandlesSpinRotation &&
                  (gripHandScreenRotationDeg(hand, prof.gripRightRotates180, prof.supportsLeftHandMode) == 180);
    if (mGripHand == hand && mRotate180 == rot180) return;
    mGripHand = hand;
    mRotate180 = rot180;
    invalidateDirtyTracking();
    mDirty = true;
}

void WlCairoWindow::invalidateDirtyTracking() {
    mSceneDirtyTracker.invalidateAll();
    mSurfaceDamageHistory.invalidateAll();
    mActivePhysicalDamageRects.clear();
#if defined(OF_DISPLAY_WAYLAND)
    mBuffers[0].paintedGen = 0;
    mBuffers[1].paintedGen = 0;
#endif
}

SceneDirtyTracker::SceneParams WlCairoWindow::buildDirtySceneParams(const DomNode *root,
                                                                    bool hasModal,
                                                                    const std::string &modalSig) const {
    SceneDirtyTracker::SceneParams params;
    params.root = root;
    params.slideOverlayRoot = mSlideOverlay.root;
    params.slideOverlayOffsetY = mSlideOverlay.offsetY;
    params.bufW = mBufW;
    params.bufH = mBufH;
    params.logicalW = mLogicalW;
    params.logicalH = mLogicalH;
    params.offsetY = mOffsetY;
    params.stripMode = mStripMode;
    params.flip180 = mRotate180;
    params.hasModal = hasModal;
    params.modalSig = modalSig;
    params.hudSig = hudOverlaySignature();
#if !defined(OF_DISPLAY_SHM_PROXY)
    params.hostVfbActive = mHostVfbActive.load(std::memory_order_relaxed);
    params.hostVfbYOffset = mHostVfbYOffset.load(std::memory_order_relaxed);
    params.hostVfbPanCount = mHostVfbPanCount.load(std::memory_order_relaxed);
#endif
    params.touchDiagOverlay = mTouchDiagOverlay;
    params.videoUnderlaySeq = openfalcon::getExternalVideoUnderlaySeq();
    params.imageCacheEpoch = mImageCacheMutationEpoch;
    params.fontEpoch = layoutFontEpoch();
    return params;
}

void WlCairoWindow::setSlideOverlay(DomNode *overlayRoot,
                                    float overlayOffsetY,
                                    const std::string &overlayWorkspaceDir,
                                    const std::string &overlayDataDir,
                                    const std::string &overlayAppId) {
    const bool changed = (mSlideOverlay.root != overlayRoot) ||
                         (std::fabs(mSlideOverlay.offsetY - overlayOffsetY) > 0.1f) ||
                         (mSlideOverlay.workspaceDir != overlayWorkspaceDir);
    mSlideOverlay.root = overlayRoot;
    mSlideOverlay.offsetY = overlayOffsetY;
    mSlideOverlay.workspaceDir = overlayWorkspaceDir;
    mSlideOverlay.dataDir = overlayDataDir;
    mSlideOverlay.appId = overlayAppId;
    if (changed) mDirty = true;
}

void WlCairoWindow::clearSlideOverlay() {
    if (!mSlideOverlay.root) return;
    mSlideOverlay.root = nullptr;
    mSlideOverlay.offsetY = 0.0f;
    mSlideOverlay.workspaceDir.clear();
    mSlideOverlay.dataDir.clear();
    mSlideOverlay.appId.clear();
    mDirty = true;
}

void WlCairoWindow::paintScene(cairo_t *cr, DomNode *root, bool flip180) {
    // Pure-black 0xFF000000 across the entire physical surface (including off-strip rows!)
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);
    cairo_paint(cr);
    cairo_restore(cr);

    bool prevFlip = mSceneFlip180;
    cairo_t *prevSceneCr = mActiveSceneCr;
    mSceneFlip180 = flip180;
    mActiveSceneCr = cr;

    cairo_save(cr);
    if (flip180) {
        cairo_translate(cr, mBufW, mBufH);
        cairo_rotate(cr, M_PI);
    }
    cairo_translate(cr, 0.0, mStripMode ? mOffsetY : 0.0);
    cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
    cairo_clip(cr);

    if (mPowerMenu.active) {
        paintPowerMenuOverlay(cr);
    } else if (mIntentChooser.active) {
        paintIntentChooserOverlay(cr);
    } else if (isImeActive()) {
        paintImeOverlay(cr);
    } else {
        const bool overlayCoversAll = (mSlideOverlay.root != nullptr && mSlideOverlay.offsetY >= -0.5f);
        mActiveLayerOffsetY = 0.0f;
        if (root && !overlayCoversAll) {
            computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
            paintNode(cr, root);
#if !defined(OF_DISPLAY_SHM_PROXY)
            paintHostVfbLayer(cr, root);
#endif
            if (mSlideOverlay.root && mSlideOverlay.offsetY > -static_cast<float>(mLogicalH) + 0.5f) {
                float progress = std::clamp(1.0f + mSlideOverlay.offsetY / std::max(1.0f, static_cast<float>(mLogicalH)),
                                            0.0f, 1.0f);
                if (progress > 0.01f) {
                    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.42 * progress);
                    cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
                    cairo_fill(cr);
                }
            }
        }
        if (mSlideOverlay.root && mSlideOverlay.offsetY > -static_cast<float>(mLogicalH) + 0.5f) {
            std::string savedWs = mWorkspaceDir;
            std::string savedData = mDataDir;
            std::string savedApp = mAppId;
            if (!mSlideOverlay.workspaceDir.empty()) {
                mWorkspaceDir = mSlideOverlay.workspaceDir;
                mDataDir = mSlideOverlay.dataDir;
                mAppId = mSlideOverlay.appId;
            }
            float dy = std::round(mSlideOverlay.offsetY);
            mActiveLayerOffsetY = dy;
            cairo_save(cr);
            cairo_translate(cr, 0.0, dy);
            cairo_rectangle(cr, 0.0, 0.0, mLogicalW, mLogicalH);
            cairo_clip(cr);
            computeFlexLayout(mSlideOverlay.root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
            paintNode(cr, mSlideOverlay.root);
            cairo_restore(cr);
            mActiveLayerOffsetY = 0.0f;
            mWorkspaceDir = std::move(savedWs);
            mDataDir = std::move(savedData);
            mAppId = std::move(savedApp);
        }
    }
    paintHudOverlays(cr);
    if (mTouchDiagOverlay && mHasLastTouch) {
        cairo_save(cr);
        const double cx = mLastTouchLx;
        const double cy = mLastTouchLy;
        cairo_set_source_rgba(cr, 0.0, 0.95, 0.45, 0.92);
        cairo_set_line_width(cr, 1.5);
        cairo_move_to(cr, cx - 14.0, cy);
        cairo_line_to(cr, cx + 14.0, cy);
        cairo_move_to(cr, cx, cy - 14.0);
        cairo_line_to(cr, cx, cy + 14.0);
        cairo_stroke(cr);
        cairo_arc(cr, cx, cy, 6.0, 0.0, 2.0 * M_PI);
        cairo_stroke(cr);

        char tbuf[48];
        snprintf(tbuf, sizeof(tbuf), "(%.0f,%.0f)", cx, cy);
        cairo_set_font_size(cr, 12.0);
        double tx = std::clamp(cx + 10.0, 4.0, std::max(4.0, static_cast<double>(mLogicalW) - 86.0));
        double ty = (cy > 24.0) ? (cy - 18.0) : (cy + 8.0);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.78);
        cairo_rectangle(cr, tx - 3.0, ty, 78.0, 16.0);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 0.2, 1.0, 0.55, 1.0);
        cairo_move_to(cr, tx, ty + 12.0);
        cairo_show_text(cr, tbuf);
        cairo_restore(cr);
    }
    cairo_restore(cr);
    mActiveSceneCr = prevSceneCr;
    mSceneFlip180 = prevFlip;
}

void WlCairoWindow::renderAndPresent(DomNode *root) {
#if defined(OF_DISPLAY_KMS)
    if (!mConfigured || !mKms || !mKms->isReady()) return;
    drainCompletedImageDecodes();
    const bool hasModal = mPowerMenu.active || mIntentChooser.active || isImeActive();
    std::string modalSig;
    if (mPowerMenu.active) {
        modalSig = "PWR:" + std::to_string(mPowerMenu.openSeq) + ":" + mPowerMenu.pressedAction;
    } else if (mIntentChooser.active) {
        modalSig = "CHOOSER:" + std::to_string(mIntentChooser.openSeq) + ":" +
                   std::to_string(mIntentChooser.pressedIdx) + ":" +
                   (mIntentChooser.alwaysChecked ? "1" : "0") + ":" +
                   std::to_string(static_cast<int>(std::lround(mIntentChooser.scrollX)));
    } else if (isImeActive()) {
        modalSig = mIme->modalSignature();
    }
    const bool overlayCoversAll = (mSlideOverlay.root != nullptr && mSlideOverlay.offsetY >= -0.5f);
    if (!hasModal && root && !overlayCoversAll) {
        computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
    }
    DirtyRectSet canvasDmg(mBufW, mBufH);
    if (!mDirtyRectEnabled) {
        canvasDmg.markFull();
    } else {
        canvasDmg = mSceneDirtyTracker.computeNextDamage(buildDirtySceneParams(root, hasModal, modalSig));
    }
    mLastDirtyRectCount = canvasDmg.isFull() ? 1 : canvasDmg.rects().size();
    mLastDirtyAreaPct = canvasDmg.areaPercent();
    mKms->renderAndPresent(
        [this, root](cairo_t *cr, const std::vector<DirtyRectI> &activeClipRects) {
            mActivePhysicalDamageRects = activeClipRects;
            paintScene(cr, root, mRotate180);
            mActivePhysicalDamageRects.clear();
        },
        &canvasDmg);
    mLastPresentMs = window_internal::windowMonotonicMs();
    mDirty = false;
#elif defined(OF_DISPLAY_SHM_PROXY)
    if (!mConfigured || !mShmProxy || !mShmProxy->isReady()) return;
    bool hasHole = false;
    auto checkHole = [&](auto &self, DomNode *n) -> void {
        if (!n || hasHole || n->style.displayNone) return;
        if (!n->style.visibilityHidden && n->style.opacity > 0.002f &&
            n->layout.w > 0.5f && n->layout.h > 0.5f && n->tag == "hole") {
            hasHole = true;
            return;
        }
        for (DomNode *ch : n->children) {
            self(self, ch);
            if (hasHole) return;
        }
    };
    if (root) {
        computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
        checkHole(checkHole, root);
    }
    bool savedStrip = mStripMode;
    mStripMode = false;
    mShmProxy->renderAndPresent([this, root](cairo_t *cr) {
        paintScene(cr, root, false);
    }, hasHole);
    mStripMode = savedStrip;
    mLastPresentMs = window_internal::windowMonotonicMs();
    mDirty = false;
#elif defined(OF_DISPLAY_WAYLAND)
    if (!mConfigured || !mSurface || !mDisplay || mWlScreenPowerOff) return;
    if (mSelfManagedWestonActive) {
        const auto &prof = activeDeviceProfile();
        display_power::DisplayHardwareSample gateSample;
        if (!prof.hal.backlightPath.empty()) {
            const std::string blTxt = readSmallSysfsText(prof.hal.backlightPath.c_str());
            if (!blTxt.empty()) {
                gateSample.backlightRaw = std::atoi(blTxt.c_str());
            }
            const size_t sl = prof.hal.backlightPath.rfind('/');
            if (sl != std::string::npos && sl > 0) {
                const std::string blPowPath = prof.hal.backlightPath.substr(0, sl) + "/bl_power";
                const std::string blPowTxt = readSmallSysfsText(blPowPath.c_str());
                if (!blPowTxt.empty()) {
                    gateSample.blPower = std::atoi(blPowTxt.c_str());
                }
            }
        }
        gateSample.drmDpms = display_power::readDrmConnectorDpmsState(mSelfWestonDrmDpmsPath);
        const int64_t nowGateMs = window_internal::windowMonotonicMs();
        const int64_t dpmsElapsed = (mDpmsWaitStartMs > 0) ? (nowGateMs - mDpmsWaitStartMs) : 0;
        const auto gate = display_power::evaluateSelfWestonCommitGate(
            true, mWlScreenPowerOff, gateSample, dpmsElapsed, 450);
        if (gate == display_power::SelfWestonCommitGate::BlockScreenOff) {
            mWlScreenPowerOff = true;
            mDpmsWaitStartMs = 0;
            mDirty = true;
            return;
        }
        if (gate == display_power::SelfWestonCommitGate::DeferWaitForDpmsOn) {
            if (mDpmsWaitStartMs == 0) {
                mDpmsWaitStartMs = nowGateMs;
            }
            mDirty = true;
            return;
        }
        mDpmsWaitStartMs = 0;
    }

    auto syncOpaqueRegionForHoles = [&]() {
        if (!mCompositor || !mSurface) return;
        struct HoleRect { int x, y, w, h; };
        std::vector<HoleRect> holes;
        auto collectHoles = [&](auto &self, DomNode *n, float offX, float offY) -> void {
            if (!n || n->style.displayNone) return;
            const float x = offX + n->layout.x;
            const float y = offY + n->layout.y;
            const float w = n->layout.w;
            const float h = n->layout.h;
            if (!n->style.visibilityHidden && n->style.opacity > 0.002f &&
                w > 0.5f && h > 0.5f && n->tag == "hole") {
                float px = x;
                float py = y + (mStripMode ? static_cast<float>(mOffsetY) : 0.0f);
                float pw = w;
                float ph = h;
                if (mRotate180) {
                    px = static_cast<float>(mBufW) - (px + pw);
                    py = static_cast<float>(mBufH) - (py + ph);
                }
                int ix0 = std::clamp(static_cast<int>(std::floor(px)), 0, mBufW);
                int iy0 = std::clamp(static_cast<int>(std::floor(py)), 0, mBufH);
                int ix1 = std::clamp(static_cast<int>(std::ceil(px + pw)), 0, mBufW);
                int iy1 = std::clamp(static_cast<int>(std::ceil(py + ph)), 0, mBufH);
                if (ix1 > ix0 && iy1 > iy0) {
                    holes.push_back({ix0, iy0, ix1 - ix0, iy1 - iy0});
                }
            }
            for (DomNode *ch : n->children) {
                self(self, ch, x - n->scrollX, y - n->scrollY);
            }
        };
        if (!mPowerMenu.active && !isImeActive() && openfalcon::getExternalVideoUnderlaySeq() == 0) {
            const bool overlayCoversAll = (mSlideOverlay.root != nullptr && mSlideOverlay.offsetY >= -0.5f);
            if (root && !overlayCoversAll) {
                computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
                collectHoles(collectHoles, root, 0.0f, 0.0f);
            }
            if (mSlideOverlay.root && mSlideOverlay.offsetY > -static_cast<float>(mLogicalH) + 0.5f) {
                computeFlexLayout(mSlideOverlay.root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
                collectHoles(collectHoles, mSlideOverlay.root, 0.0f, std::round(mSlideOverlay.offsetY));
            }
        }
        std::string nextSig;
        if (holes.empty()) {
            nextSig = "full";
        } else {
            for (const auto &hr : holes) {
                nextSig += std::to_string(hr.x) + "," + std::to_string(hr.y) + "," +
                           std::to_string(hr.w) + "," + std::to_string(hr.h) + ";";
            }
        }
        if (nextSig != mOpaqueRegionSig) {
            mOpaqueRegionSig = std::move(nextSig);
            struct wl_region *region = wl_compositor_create_region(mCompositor);
            wl_region_add(region, 0, 0, mBufW, mBufH);
            for (const auto &hr : holes) {
                wl_region_subtract(region, hr.x, hr.y, hr.w, hr.h);
            }
            wl_surface_set_opaque_region(mSurface, region);
            wl_region_destroy(region);
        }
    };
    drainCompletedImageDecodes();
    syncOpaqueRegionForHoles();

    auto attachFrameCallback = [&]() {
        const int64_t presentNow = window_internal::windowMonotonicMs();
        if (!mFrameCallback && mSurface) {
            mFrameCallback = wl_surface_frame(mSurface);
            if (mFrameCallback) {
                wl_callback_add_listener(mFrameCallback, &kFrameListener, this);
                mFrameCallbackPending = true;
                mFrameCallbackArmedMs = presentNow;
                if (mWakeFrameProbeArmed) {
                    mWakeFrameProbeDeadlineMs = presentNow + 220;
                    mWakeFrameProbeArmed = false;
                }
            }
        }
        mLastPresentMs = presentNow;
    };

    if (mGlRenderer && mGlRenderer->isReady()) {
        bool hasModal = mPowerMenu.active || mIntentChooser.active || isImeActive();
        std::string modalSig;
        if (mPowerMenu.active) {
            modalSig = "PWR:" + std::to_string(mPowerMenu.openSeq) + ":" + mPowerMenu.pressedAction;
        } else if (mIntentChooser.active) {
            modalSig = "CHOOSER:" + std::to_string(mIntentChooser.openSeq) + ":" +
                       std::to_string(mIntentChooser.pressedIdx) + ":" +
                       (mIntentChooser.alwaysChecked ? "1" : "0") + ":" +
                       std::to_string(static_cast<int>(std::lround(mIntentChooser.scrollX)));
        } else if (isImeActive()) {
            modalSig = mIme->modalSignature();
        }
        auto overlayResolver = [this](const std::string &src, DomNode *owner) -> cairo_surface_t * {
            if (mSlideOverlay.workspaceDir.empty()) return resolveImageSurface(src, owner);
            std::string savedWs = mWorkspaceDir;
            std::string savedData = mDataDir;
            std::string savedApp = mAppId;
            mWorkspaceDir = mSlideOverlay.workspaceDir;
            mDataDir = mSlideOverlay.dataDir;
            mAppId = mSlideOverlay.appId;
            cairo_surface_t *res = resolveImageSurface(src, owner);
            mWorkspaceDir = std::move(savedWs);
            mDataDir = std::move(savedData);
            mAppId = std::move(savedApp);
            return res;
        };
        attachFrameCallback();
        mGlRenderer->setSubtreePainter([this](cairo_t *rcr, DomNode *subRoot) {
            if (!rcr || !subRoot) return;
            const float sx = subRoot->layout.x;
            const float sy = subRoot->layout.y;
            const float sRot = subRoot->style.rotateDeg;
            const float sSx = subRoot->style.scaleX;
            const float sSy = subRoot->style.scaleY;
            subRoot->layout.x = 0.0f;
            subRoot->layout.y = 0.0f;
            subRoot->style.rotateDeg = 0.0f;
            subRoot->style.scaleX = 1.0f;
            subRoot->style.scaleY = 1.0f;
            paintNode(rcr, subRoot);
            subRoot->layout.x = sx;
            subRoot->layout.y = sy;
            subRoot->style.rotateDeg = sRot;
            subRoot->style.scaleX = sSx;
            subRoot->style.scaleY = sSy;
        });
        mGlRenderer->renderAndPresent(
            root,
            mStripMode,
            mLogicalW,
            mLogicalH,
            mOffsetY,
            mMeasureCr,
            [this](const std::string &src, DomNode *owner) { return resolveImageSurface(src, owner); },
            hasModal,
            modalSig,
            [this](cairo_t *cr) {
                if (mPowerMenu.active) paintPowerMenuOverlay(cr);
                else if (mIntentChooser.active) paintIntentChooserOverlay(cr);
                else if (isImeActive()) paintImeOverlay(cr);
            },
            hudOverlaySignature(),
            [this](cairo_t *cr) { paintHudOverlays(cr); },
            mRotate180,
            mSlideOverlay.root,
            mSlideOverlay.offsetY,
            mSlideOverlay.workspaceDir,
            overlayResolver);
        wl_display_flush(mDisplay);
        mDirty = false;
        return;
    }

    struct timespec ts0{}, ts1{};
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    int idx = mBuffers[mCurBuf].busy ? (1 - mCurBuf) : mCurBuf;
    if (mBuffers[idx].busy) {
        // Both buffers busy; keep dirty flag set for next dispatch
        return;
    }
    mCurBuf = 1 - idx;
    ShmBuffer &buf = mBuffers[idx];

    const bool hasModal = mPowerMenu.active || mIntentChooser.active || isImeActive();
    std::string modalSig;
    if (mPowerMenu.active) {
        modalSig = "PWR:" + std::to_string(mPowerMenu.openSeq) + ":" + mPowerMenu.pressedAction;
    } else if (mIntentChooser.active) {
        modalSig = "CHOOSER:" + std::to_string(mIntentChooser.openSeq) + ":" +
                   std::to_string(mIntentChooser.pressedIdx) + ":" +
                   (mIntentChooser.alwaysChecked ? "1" : "0") + ":" +
                   std::to_string(static_cast<int>(std::lround(mIntentChooser.scrollX)));
    } else if (isImeActive()) {
        modalSig = mIme->modalSignature();
    }
    const bool overlayCoversAll = (mSlideOverlay.root != nullptr && mSlideOverlay.offsetY >= -0.5f);
    if (!hasModal && root && !overlayCoversAll) {
        computeFlexLayout(root, static_cast<float>(mLogicalW), static_cast<float>(mLogicalH), mMeasureCr);
    }

    DirtyRectSet frameDmg(mBufW, mBufH);
    if (!mDirtyRectEnabled || mWakeFrameProbeArmed) {
        frameDmg.markFull();
    } else {
        frameDmg = mSceneDirtyTracker.computeNextDamage(buildDirtySceneParams(root, hasModal, modalSig));
    }
    if (mSurfaceDamageHistory.currentGen() == 0) {
        frameDmg.markFull();
    }
    if (!frameDmg.empty()) {
        mSurfaceDamageHistory.pushFrameDamage(frameDmg);
    }
    DirtyRectSet bufDmg = mSurfaceDamageHistory.damageSince(buf.paintedGen, mBufW, mBufH);
    if (bufDmg.empty()) {
        mLastDirtyRectCount = 0;
        mLastDirtyAreaPct = 0;
        mDirty = false;
        return;
    }

    mLastDirtyRectCount = bufDmg.isFull() ? 1 : bufDmg.rects().size();
    mLastDirtyAreaPct = bufDmg.areaPercent();

    cairo_t *cr = cairo_create(buf.cairoSurface);
    if (!bufDmg.isFull()) {
        mActivePhysicalDamageRects = bufDmg.rects();
        for (const auto &dr : bufDmg.rects()) {
            cairo_rectangle(cr, static_cast<double>(dr.x), static_cast<double>(dr.y),
                            static_cast<double>(dr.w), static_cast<double>(dr.h));
        }
        cairo_clip(cr);
    }
    paintScene(cr, root, mRotate180);
    mActivePhysicalDamageRects.clear();
    cairo_destroy(cr);
    cairo_surface_flush(buf.cairoSurface);

    attachFrameCallback();
    buf.busy = true;
    buf.paintedGen = mSurfaceDamageHistory.currentGen();
    wl_surface_attach(mSurface, buf.buffer, 0, 0);
    if (bufDmg.isFull()) {
        wl_surface_damage_buffer(mSurface, 0, 0, mBufW, mBufH);
    } else {
        for (const auto &dr : bufDmg.rects()) {
            wl_surface_damage_buffer(mSurface, dr.x, dr.y, dr.w, dr.h);
        }
    }
    wl_surface_commit(mSurface);
    wl_display_flush(mDisplay);
    mDirty = false;

    clock_gettime(CLOCK_MONOTONIC, &ts1);
    mLastShmFrameUs = (static_cast<int64_t>(ts1.tv_sec - ts0.tv_sec) * 1000000LL) +
                      (ts1.tv_nsec - ts0.tv_nsec) / 1000LL;
#else
    (void)root;
#endif
}

bool WlCairoWindow::captureViewportPng(const std::string &outPath, DomNode *root) {
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer && mGlRenderer->isReady()) {
        bool hasModal = mPowerMenu.active || mIntentChooser.active || isImeActive();
        std::string modalSig;
        if (mPowerMenu.active) {
            modalSig = "PWR:" + std::to_string(mPowerMenu.openSeq) + ":" + mPowerMenu.pressedAction;
        } else if (mIntentChooser.active) {
            modalSig = "CHOOSER:" + std::to_string(mIntentChooser.openSeq) + ":" +
                       std::to_string(mIntentChooser.pressedIdx) + ":" +
                       (mIntentChooser.alwaysChecked ? "1" : "0") + ":" +
                       std::to_string(static_cast<int>(std::lround(mIntentChooser.scrollX)));
        } else if (isImeActive()) {
            modalSig = mIme->modalSignature();
        }
        auto overlayResolver = [this](const std::string &src, DomNode *owner) -> cairo_surface_t * {
            if (mSlideOverlay.workspaceDir.empty()) return resolveImageSurface(src, owner);
            std::string savedWs = mWorkspaceDir;
            std::string savedData = mDataDir;
            std::string savedApp = mAppId;
            mWorkspaceDir = mSlideOverlay.workspaceDir;
            mDataDir = mSlideOverlay.dataDir;
            mAppId = mSlideOverlay.appId;
            cairo_surface_t *res = resolveImageSurface(src, owner);
            mWorkspaceDir = std::move(savedWs);
            mDataDir = std::move(savedData);
            mAppId = std::move(savedApp);
            return res;
        };
        mGlRenderer->setSubtreePainter([this](cairo_t *rcr, DomNode *subRoot) {
            if (!rcr || !subRoot) return;
            const float sx = subRoot->layout.x;
            const float sy = subRoot->layout.y;
            const float sRot = subRoot->style.rotateDeg;
            const float sSx = subRoot->style.scaleX;
            const float sSy = subRoot->style.scaleY;
            subRoot->layout.x = 0.0f;
            subRoot->layout.y = 0.0f;
            subRoot->style.rotateDeg = 0.0f;
            subRoot->style.scaleX = 1.0f;
            subRoot->style.scaleY = 1.0f;
            paintNode(rcr, subRoot);
            subRoot->layout.x = sx;
            subRoot->layout.y = sy;
            subRoot->style.rotateDeg = sRot;
            subRoot->style.scaleX = sSx;
            subRoot->style.scaleY = sSy;
        });
        if (mGlRenderer->captureViewportPng(
                outPath,
                root,
                mLogicalW,
                mLogicalH,
                mMeasureCr,
                [this](const std::string &src, DomNode *owner) { return resolveImageSurface(src, owner); },
                hasModal,
                modalSig,
                [this](cairo_t *cr) {
                    if (mPowerMenu.active) paintPowerMenuOverlay(cr);
                    else if (mIntentChooser.active) paintIntentChooserOverlay(cr);
                    else if (isImeActive()) paintImeOverlay(cr);
                },
                hudOverlaySignature(),
                [this](cairo_t *cr) { paintHudOverlays(cr); },
                mSlideOverlay.root,
                mSlideOverlay.offsetY,
                mSlideOverlay.workspaceDir,
                overlayResolver)) {
            return true;
        }
    }
#endif
    cairo_surface_t *cap = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, mLogicalW, mLogicalH);
    cairo_t *cr = cairo_create(cap);
    bool savedStrip = mStripMode;
    mStripMode = false;
    paintScene(cr, root);
    mStripMode = savedStrip;
    cairo_destroy(cr);
    cairo_surface_flush(cap);
    cairo_status_t st = cairo_surface_write_to_png(cap, outPath.c_str());
    cairo_surface_destroy(cap);
    return st == CAIRO_STATUS_SUCCESS;
}

bool WlCairoWindow::captureRawFramebufferPng(const std::string &outPath, DomNode *root) {
#if defined(OF_DISPLAY_KMS)
    if (mKms && mKms->captureRawFramebufferPng(outPath)) {
        return true;
    }
#endif
    return captureViewportPng(outPath, root);
}

bool WlCairoWindow::supportsExternalDmaBuf() const {
#if defined(OF_DISPLAY_WAYLAND)
    return mGlRenderer && mGlRenderer->supportsDmaBufImport();
#else
    return false;
#endif
}

bool WlCairoWindow::importExternalDmaBufRing(int nodeId,
                                             uint64_t ringId,
                                             int w,
                                             int h,
                                             uint32_t drmFourcc,
                                             const int fds[4],
                                             const uint32_t pitches[4]) {
#if defined(OF_DISPLAY_WAYLAND)
    if (!mGlRenderer || !mGlRenderer->supportsDmaBufImport()) {
        return false;
    }
    return mGlRenderer->importDmaBufRing(nodeId, ringId, w, h, drmFourcc, fds, pitches);
#else
    (void)nodeId; (void)ringId; (void)w; (void)h; (void)drmFourcc; (void)fds; (void)pitches;
    return false;
#endif
}

void WlCairoWindow::releaseExternalDmaBufRing(int nodeId) {
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer) {
        mGlRenderer->releaseDmaBufRing(nodeId);
    }
#else
    (void)nodeId;
#endif
}

std::string WlCairoWindow::exportDisplayDiagJson() const {
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        return mKms->exportDisplayDiagJson();
    }
#endif
    uint32_t lastDrawCalls = 0;
    size_t atlasPages = 0;
    size_t dmabufRings = 0;
#if defined(OF_DISPLAY_WAYLAND)
    if (mGlRenderer && mGlRenderer->isReady()) {
        lastDrawCalls = mGlRenderer->lastFrameDrawCalls();
        atlasPages = mGlRenderer->textAtlasPageCount();
        dmabufRings = mGlRenderer->activeDmaBufRingCount();
    }
#endif
    char buf[704];
    snprintf(buf, sizeof(buf),
             "{\"backend\":\"%s\",\"logicalW\":%d,\"logicalH\":%d,"
             "\"surfaceW\":%d,\"surfaceH\":%d,\"rotate180\":%s,"
             "\"gpuAccelerated\":%s,\"glTextureCacheCount\":%zu,\"lastFrameUs\":%lld,"
             "\"lastDrawCalls\":%u,\"atlasPages\":%zu,\"dmabufRings\":%zu,"
             "\"lastDirtyRects\":%zu,\"lastDirtyAreaPct\":%d}",
             rendererName().c_str(),
             mLogicalW, mLogicalH, mBufW, mBufH,
             mRotate180 ? "true" : "false",
             isGpuAccelerated() ? "true" : "false",
             glTextureCacheCount(),
             static_cast<long long>(lastFrameUs()),
             lastDrawCalls,
             atlasPages,
             dmabufRings,
             mLastDirtyRectCount,
             mLastDirtyAreaPct);
    return buf;
}

std::string WlCairoWindow::exportTouchDiagJson() const {
#if defined(OF_DISPLAY_KMS)
    if (mKms) {
        return mKms->exportTouchDiagJson();
    }
#endif
    const char *drv = "wayland";
#if defined(OF_DISPLAY_WAYLAND)
    if (mWlEvdevFd >= 0) drv = "wayland-evdev";
#endif
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"driver\":\"%s\",\"overlay\":%s,\"hasLastTouch\":%s,\"lx\":%.1f,\"ly\":%.1f,\"tsMs\":%lld}",
             drv,
             mTouchDiagOverlay ? "true" : "false",
             mHasLastTouch ? "true" : "false",
             mLastTouchLx, mLastTouchLy,
             static_cast<long long>(mLastTouchMs));
    return buf;
}

void WlCairoWindow::clearTouchDiag() {
#if defined(OF_DISPLAY_KMS)
    if (mKms) mKms->clearTouchDiag();
#endif
    mHasLastTouch = false;
}

} // namespace openfalcon

// SPDX-License-Identifier: MIT
#include "sidecar_internal.h"

#if defined(OF_SIDECAR_HAS_WAYLAND) && OF_SIDECAR_HAS_WAYLAND
using namespace openfalcon::sidecar_internal;

namespace openfalcon::sidecar_internal {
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

} // namespace openfalcon::sidecar_internal
#endif // OF_SIDECAR_HAS_WAYLAND

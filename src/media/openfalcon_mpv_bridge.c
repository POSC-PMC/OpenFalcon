/* SPDX-License-Identifier: MIT */
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include "dart_native_api.h"

typedef bool (*OfDartPostCObjectFn)(Dart_Port, Dart_CObject *);
static OfDartPostCObjectFn g_post_c_object = NULL;

struct OfMpvSwBridge {
    mpv_handle *mpv;
    mpv_render_context *render_ctx;
    Dart_Port send_port;
    atomic_int notify_pending;
    int has_rga;
    atomic_int hwdec_guard_frames;
};

static int of_mpv_has_rkmpp_rga2(void) {
    const char *disable = getenv("OPENFALCON_MPV_DISABLE_RGA");
    if (disable && disable[0] == '1' && disable[1] == '\0') {
        return 0;
    }
    if (access("/dev/mpp_service", R_OK | W_OK) != 0) {
        return 0;
    }
    if (access("/dev/rga", R_OK | W_OK) != 0) {
        return 0;
    }
    return (access("/usr/lib/librga.so.2", R_OK) == 0 ||
            access("/lib/librga.so.2", R_OK) == 0 ||
            access("/usr/lib/aarch64-linux-gnu/librga.so.2", R_OK) == 0);
}

static void of_mpv_enforce_rkmpp(mpv_handle *mpv) {
    if (!mpv) return;
    char *cur_hwdec = mpv_get_property_string(mpv, "hwdec");
    if (cur_hwdec) {
        if (strcmp(cur_hwdec, "rkmpp-copy") == 0 ||
            strcmp(cur_hwdec, "auto") == 0 ||
            strcmp(cur_hwdec, "auto-copy") == 0 ||
            strcmp(cur_hwdec, "auto-safe") == 0 ||
            strcmp(cur_hwdec, "auto-copy-safe") == 0) {
            (void)mpv_set_property_string(mpv, "hwdec", "rkmpp");
        }
        mpv_free(cur_hwdec);
    }
}

void of_mpv_bridge_init_dart(void *post_c_object_fn) {
    g_post_c_object = (OfDartPostCObjectFn)post_c_object_fn;
}

static void on_mpv_update(void *userdata) {
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)userdata;
    if (!b || !g_post_c_object || b->send_port == 0) return;
    int expected = 0;
    if (atomic_compare_exchange_strong(&b->notify_pending, &expected, 1)) {
        Dart_CObject obj;
        obj.type = Dart_CObject_kInt64;
        obj.value.as_int64 = 1;
        if (!g_post_c_object(b->send_port, &obj)) {
            atomic_store(&b->notify_pending, 0);
        }
    }
}

void *of_mpv_sw_create(void *mpv_ctx, int64_t dart_send_port) {
    if (!mpv_ctx) return NULL;
    mpv_handle *mpv = (mpv_handle *)mpv_ctx;
    const int has_rga = of_mpv_has_rkmpp_rga2();
    /* Upgrade legacy/prebuilt Flutter apps from rkmpp-copy/auto* to zero-copy rkmpp (DRMPRIME -> RGA2). */
    if (has_rga) {
        of_mpv_enforce_rkmpp(mpv);
    }
    (void)mpv_set_property_string(mpv, "sws-scaler", "fast-bilinear");
    (void)mpv_set_property_string(mpv, "sws-fast", "yes");
    (void)mpv_set_property_string(mpv, "vd-lavc-threads", "2");

    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, (void *)MPV_RENDER_API_TYPE_SW},
        {MPV_RENDER_PARAM_INVALID, NULL},
    };
    mpv_render_context *rctx = NULL;
    if (mpv_render_context_create(&rctx, mpv, params) < 0 || !rctx) {
        return NULL;
    }
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)calloc(1, sizeof(*b));
    if (!b) {
        mpv_render_context_free(rctx);
        return NULL;
    }
    b->mpv = mpv;
    b->render_ctx = rctx;
    b->send_port = (Dart_Port)dart_send_port;
    b->has_rga = has_rga;
    atomic_init(&b->notify_pending, 0);
    atomic_init(&b->hwdec_guard_frames, has_rga ? 16 : 0);
    mpv_render_context_set_update_callback(rctx, on_mpv_update, b);
    return b;
}

int of_mpv_sw_render_bgra(void *bridge_ctx, int width, int height, uint8_t *out_bgra) {
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)bridge_ctx;
    if (!b || !b->render_ctx || width <= 0 || height <= 0 || !out_bgra) return -1;
    atomic_store(&b->notify_pending, 0);
    uint64_t flags = mpv_render_context_update(b->render_ctx);
    if (!(flags & MPV_RENDER_UPDATE_FRAME)) {
        return 1;
    }
    if (b->has_rga && atomic_load(&b->hwdec_guard_frames) > 0) {
        atomic_fetch_sub(&b->hwdec_guard_frames, 1);
        of_mpv_enforce_rkmpp(b->mpv);
    }
    int size[2] = {width, height};
    size_t stride = (size_t)width * 4u;
    int block_for_target = 0;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_SW_SIZE, size},
        {MPV_RENDER_PARAM_SW_FORMAT, (void *)"bgra"},
        {MPV_RENDER_PARAM_SW_STRIDE, &stride},
        {MPV_RENDER_PARAM_SW_POINTER, out_bgra},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block_for_target},
        {MPV_RENDER_PARAM_INVALID, NULL},
    };
    int rc = mpv_render_context_render(b->render_ctx, params);
    if (rc == 0) {
        mpv_render_context_report_swap(b->render_ctx);
    }
    return rc;
}

void of_mpv_sw_destroy(void *bridge_ctx) {
    struct OfMpvSwBridge *b = (struct OfMpvSwBridge *)bridge_ctx;
    if (!b) return;
    if (b->render_ctx) {
        mpv_render_context_set_update_callback(b->render_ctx, NULL, NULL);
        mpv_render_context_free(b->render_ctx);
        b->render_ctx = NULL;
    }
    free(b);
}

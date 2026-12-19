#include "config.h"
#include "libmpv/render_gl.h"
#include "libmpv.h"
#include "sub/osd.h"
#include "video/mp_image_pool.h"
#include "video/sws_utils.h"

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <libavutil/hwcontext_drm.h>

/* IDA Pro 9.3 verified ABI for P5 /usr/lib/librga.so.2.0.0 */
#define OF_DRM_FORMAT_NV12       0x3231564Eu /* 'N','V','1','2' */
#define OF_RK_FORMAT_RGBA_8888   0x0000
#define OF_RK_FORMAT_BGRA_8888   0x0300
#define OF_RK_FORMAT_YCbCr_420_SP 0x0a00

typedef struct OfRgaBo {
    int32_t fd;
    int32_t _pad0;
    void *ptr;
    size_t size;
    size_t offset;
    size_t pitch;
    uint32_t handle;
    uint8_t _tail[20];
} OfRgaBo;

typedef union OfRgaInfo {
    uint8_t raw[680];
    struct {
        int32_t fd;            /* +0 */
        int32_t _p0;           /* +4 */
        void *virAddr;         /* +8 */
        void *phyAddr;         /* +16 */
        uint32_t hnd;          /* +24 */
        int32_t format_legacy; /* +28 */
        int32_t rect_x;        /* +32 */
        int32_t rect_y;        /* +36 */
        int32_t rect_w;        /* +40 */
        int32_t rect_h;        /* +44 */
        int32_t rect_ws;       /* +48 */
        int32_t rect_hs;       /* +52 */
        int32_t rect_fmt;      /* +56 */
        int32_t _p1;           /* +60 */
        uint32_t blend;        /* +64 */
        int32_t bufferSize;    /* +68 */
        int32_t rotation;      /* +72 */
        int32_t color;         /* +76 */
        int32_t testLog;       /* +80 */
        int32_t mmuFlag;       /* +84 */
    };
} OfRgaInfo;

_Static_assert(sizeof(OfRgaInfo) == 680, "OfRgaInfo size must match rga_info_t (0x2A8)");
_Static_assert(offsetof(OfRgaInfo, rect_x) == 32, "OfRgaInfo rect_x offset mismatch");
_Static_assert(offsetof(OfRgaInfo, mmuFlag) == 84, "OfRgaInfo mmuFlag offset mismatch");
_Static_assert(offsetof(OfRgaBo, ptr) == 8, "OfRgaBo ptr offset mismatch");
_Static_assert(offsetof(OfRgaBo, size) == 16, "OfRgaBo size offset mismatch");
_Static_assert(offsetof(OfRgaBo, pitch) == 32, "OfRgaBo pitch offset mismatch");
_Static_assert(offsetof(OfRgaBo, handle) == 40, "OfRgaBo handle offset mismatch");

struct priv {
    struct libmpv_gpu_context *context;

    struct mp_sws_context *sws;
    struct mp_image_pool *hw_dl_pool;
    struct osd_state *osd;

    struct mp_image_params src_params, dst_params;
    struct mp_rect src_rc, dst_rc;
    struct mp_osd_res osd_rc;
    bool anything_changed;

    /* Rockchip RGA2 runtime dlopen state */
    void *rga_dl;
    int (*rga_init)(void);
    int (*rga_blit)(void *src, void *dst, void *src1);
    int (*rga_alloc_cache)(OfRgaBo *bo, int w, int h, int bpp);
    int (*rga_mmap)(OfRgaBo *bo);
    int (*rga_unmap)(OfRgaBo *bo);
    int (*rga_free)(OfRgaBo *bo);
    int (*rga_get_fd)(OfRgaBo *bo, int *fd);
    bool has_rga;
    bool vir_dst_failed;
    OfRgaBo bounce_bo;
    int bounce_fd;
    int bounce_w;
    int bounce_h;
};

static void rga_release_bounce(struct priv *p)
{
    if (p->bounce_fd >= 0) {
        close(p->bounce_fd);
        p->bounce_fd = -1;
    }
    if (p->bounce_bo.ptr && p->rga_unmap) {
        p->rga_unmap(&p->bounce_bo);
        p->bounce_bo.ptr = NULL;
    }
    if (p->bounce_bo.handle && p->rga_free) {
        p->rga_free(&p->bounce_bo);
    }
    memset(&p->bounce_bo, 0, sizeof(p->bounce_bo));
    p->bounce_w = 0;
    p->bounce_h = 0;
}

static bool rga_ensure_bounce(struct priv *p, int w, int h)
{
    if (p->bounce_fd >= 0 && p->bounce_bo.ptr && p->bounce_w == w && p->bounce_h == h)
        return true;
    rga_release_bounce(p);
    if (!p->rga_alloc_cache || !p->rga_mmap || !p->rga_get_fd)
        return false;
    memset(&p->bounce_bo, 0, sizeof(p->bounce_bo));
    p->bounce_bo.fd = -1;
    /* Note: vendor c_RkRgaGetAllocBufferCache / c_RkRgaGetMmap always return 0;
       validate bo.handle, bo.ptr, and exported dma-buf fd explicitly. */
    (void)p->rga_alloc_cache(&p->bounce_bo, w, h, 32);
    if (!p->bounce_bo.handle) {
        rga_release_bounce(p);
        return false;
    }
    (void)p->rga_mmap(&p->bounce_bo);
    if (!p->bounce_bo.ptr) {
        rga_release_bounce(p);
        return false;
    }
    int fd = -1;
    if (p->rga_get_fd(&p->bounce_bo, &fd) != 0 || fd < 0) {
        rga_release_bounce(p);
        return false;
    }
    p->bounce_fd = fd;
    p->bounce_w = w;
    p->bounce_h = h;
    return true;
}

static void rga_try_open(struct priv *p)
{
    if (access("/dev/rga", R_OK | W_OK) != 0)
        return;
    static const char *const kRga2Paths[] = {
        "/usr/lib/librga.so.2",
        "/lib/librga.so.2",
        "/usr/lib/aarch64-linux-gnu/librga.so.2",
        "librga.so.2",
    };
    void *dl = NULL;
    for (size_t i = 0; i < sizeof(kRga2Paths) / sizeof(kRga2Paths[0]); ++i) {
        dl = dlopen(kRga2Paths[i], RTLD_NOW | RTLD_LOCAL);
        if (dl)
            break;
    }
    if (!dl)
        return;

    p->rga_init = dlsym(dl, "c_RkRgaInit");
    p->rga_blit = dlsym(dl, "c_RkRgaBlit");
    p->rga_alloc_cache = dlsym(dl, "c_RkRgaGetAllocBufferCache");
    p->rga_mmap = dlsym(dl, "c_RkRgaGetMmap");
    p->rga_unmap = dlsym(dl, "c_RkRgaUnmap");
    p->rga_free = dlsym(dl, "c_RkRgaFree");
    p->rga_get_fd = dlsym(dl, "c_RkRgaGetBufferFd");

    if (!p->rga_init || !p->rga_blit) {
        dlclose(dl);
        p->rga_init = NULL;
        p->rga_blit = NULL;
        return;
    }
    if (p->rga_init() != 0) {
        dlclose(dl);
        return;
    }
    p->rga_dl = dl;
    p->has_rga = true;
}

static void clear_letterbox_opaque_black(uint8_t *dst_ptr, size_t stride,
                                         int full_w, int full_h,
                                         int dx, int dy, int dw, int dh)
{
    const uint32_t black = 0xFF000000u;
    int x1 = dx + dw;
    int y1 = dy + dh;
    if (y1 > full_h) y1 = full_h;
    if (x1 > full_w) x1 = full_w;
    for (int y = 0; y < dy && y < full_h; ++y) {
        uint32_t *row = (uint32_t *)(dst_ptr + (size_t)y * stride);
        for (int x = 0; x < full_w; ++x) row[x] = black;
    }
    for (int y = y1; y < full_h; ++y) {
        uint32_t *row = (uint32_t *)(dst_ptr + (size_t)y * stride);
        for (int x = 0; x < full_w; ++x) row[x] = black;
    }
    if (dx > 0 || x1 < full_w) {
        for (int y = dy; y < y1; ++y) {
            uint32_t *row = (uint32_t *)(dst_ptr + (size_t)y * stride);
            for (int x = 0; x < dx && x < full_w; ++x) row[x] = black;
            for (int x = x1; x < full_w; ++x) row[x] = black;
        }
    }
}

static int dst_fmt_to_rk_format(const char *fmt)
{
    if (!fmt) return -1;
    if (strcmp(fmt, "bgra") == 0 || strcmp(fmt, "bgr0") == 0)
        return OF_RK_FORMAT_BGRA_8888;
    if (strcmp(fmt, "rgba") == 0 || strcmp(fmt, "rgb0") == 0)
        return OF_RK_FORMAT_RGBA_8888;
    return -1;
}

static bool try_rga_blit_drmprime(struct priv *p, struct mp_image *img,
                                  uint8_t *dst_ptr, size_t dst_stride,
                                  int full_w, int full_h, int dst_rk_fmt)
{
    if (!p->has_rga || !img || img->imgfmt != IMGFMT_DRMPRIME || dst_rk_fmt < 0)
        return false;

    const AVDRMFrameDescriptor *desc = (const AVDRMFrameDescriptor *)img->planes[0];
    if (!desc || desc->nb_objects < 1 || desc->objects[0].fd < 0 ||
        desc->nb_layers < 1 || desc->layers[0].format != OF_DRM_FORMAT_NV12 ||
        desc->layers[0].nb_planes < 2 || desc->layers[0].planes[0].offset != 0)
        return false;

    int pitch = (int)desc->layers[0].planes[0].pitch;
    int uv_off = (int)desc->layers[0].planes[1].offset;
    if (pitch <= 0 || uv_off < pitch * img->h || (uv_off % pitch) != 0)
        return false;
    int ver_stride = uv_off / pitch;

    int sx = p->src_rc.x0 & ~1;
    int sy = p->src_rc.y0 & ~1;
    int sw = mp_rect_w(p->src_rc) & ~1;
    int sh = mp_rect_h(p->src_rc) & ~1;
    int dx = p->dst_rc.x0 & ~1;
    int dy = p->dst_rc.y0 & ~1;
    int dw = mp_rect_w(p->dst_rc) & ~1;
    int dh = mp_rect_h(p->dst_rc) & ~1;
    if (sw < 2 || sh < 2 || dw < 2 || dh < 2)
        return false;
    if (dx < 0) dx = 0;
    if (dy < 0) dy = 0;
    if (dx + dw > full_w) dw = (full_w - dx) & ~1;
    if (dy + dh > full_h) dh = (full_h - dy) & ~1;
    if (dw < 2 || dh < 2)
        return false;

    OfRgaInfo srcInfo;
    memset(&srcInfo, 0, sizeof(srcInfo));
    srcInfo.fd = desc->objects[0].fd;
    srcInfo.rect_x = sx;
    srcInfo.rect_y = sy;
    srcInfo.rect_w = sw;
    srcInfo.rect_h = sh;
    srcInfo.rect_ws = pitch;
    srcInfo.rect_hs = ver_stride;
    srcInfo.rect_fmt = OF_RK_FORMAT_YCbCr_420_SP;
    srcInfo.mmuFlag = 1;

    /* Attempt 1: zero-copy blit straight into SHM dst_ptr */
    if (!p->vir_dst_failed) {
        OfRgaInfo dstInfo;
        memset(&dstInfo, 0, sizeof(dstInfo));
        dstInfo.fd = -1;
        dstInfo.virAddr = dst_ptr;
        dstInfo.rect_x = dx;
        dstInfo.rect_y = dy;
        dstInfo.rect_w = dw;
        dstInfo.rect_h = dh;
        dstInfo.rect_ws = (int)(dst_stride / 4u);
        dstInfo.rect_hs = full_h;
        dstInfo.rect_fmt = dst_rk_fmt;
        dstInfo.mmuFlag = 1;

        if (p->rga_blit(&srcInfo, &dstInfo, NULL) == 0) {
            clear_letterbox_opaque_black(dst_ptr, dst_stride, full_w, full_h, dx, dy, dw, dh);
            return true;
        }
        p->vir_dst_failed = true;
    }

    /* Attempt 2: cached RGA DMA-BUF bounce BO if kernel rejects memfd virAddr */
    if (!rga_ensure_bounce(p, full_w, full_h))
        return false;

    OfRgaInfo dstInfo;
    memset(&dstInfo, 0, sizeof(dstInfo));
    dstInfo.fd = p->bounce_fd;
    dstInfo.virAddr = NULL;
    dstInfo.rect_x = dx;
    dstInfo.rect_y = dy;
    dstInfo.rect_w = dw;
    dstInfo.rect_h = dh;
    dstInfo.rect_ws = full_w;
    dstInfo.rect_hs = full_h;
    dstInfo.rect_fmt = dst_rk_fmt;
    dstInfo.mmuFlag = 1;

    if (p->rga_blit(&srcInfo, &dstInfo, NULL) != 0)
        return false;

    const size_t b_stride = (size_t)full_w * 4u;
    const size_t copy_bytes = (size_t)dw * 4u;
    const uint8_t *b_ptr = (const uint8_t *)p->bounce_bo.ptr;
    for (int y = dy; y < dy + dh; ++y) {
        memcpy(dst_ptr + (size_t)y * dst_stride + (size_t)dx * 4u,
               b_ptr + (size_t)y * b_stride + (size_t)dx * 4u,
               copy_bytes);
    }
    clear_letterbox_opaque_black(dst_ptr, dst_stride, full_w, full_h, dx, dy, dw, dh);
    return true;
}

static int init(struct render_backend *ctx, mpv_render_param *params)
{
    ctx->priv = talloc_zero(NULL, struct priv);
    struct priv *p = ctx->priv;

    char *api = get_mpv_render_param(params, MPV_RENDER_PARAM_API_TYPE, NULL);
    if (!api)
        return MPV_ERROR_INVALID_PARAMETER;

    if (strcmp(api, MPV_RENDER_API_TYPE_SW) != 0)
        return MPV_ERROR_NOT_IMPLEMENTED;

    p->sws = mp_sws_alloc(p);
    mp_sws_enable_cmdline_opts(p->sws, ctx->global);
    p->hw_dl_pool = mp_image_pool_new(p);
    p->bounce_fd = -1;
    rga_try_open(p);

    p->anything_changed = true;

    return 0;
}

static bool check_format(struct render_backend *ctx, int imgfmt)
{
    struct priv *p = ctx->priv;

    if (p->has_rga && imgfmt == IMGFMT_DRMPRIME)
        return true;

    return mp_sws_supports_formats(p->sws, IMGFMT_RGB0, imgfmt);
}

static int set_parameter(struct render_backend *ctx, mpv_render_param param)
{
    return MPV_ERROR_NOT_IMPLEMENTED;
}

static void reconfig(struct render_backend *ctx, struct mp_image_params *params)
{
    struct priv *p = ctx->priv;

    p->src_params = *params;
    p->anything_changed = true;
}

static void reset(struct render_backend *ctx)
{
    // stateless
}

static void update_external(struct render_backend *ctx, struct vo *vo)
{
    struct priv *p = ctx->priv;

    p->osd = vo ? vo->osd : NULL;
}

static void resize(struct render_backend *ctx, struct mp_rect *src,
                   struct mp_rect *dst, struct mp_osd_res *osd)
{
    struct priv *p = ctx->priv;

    p->src_rc = *src;
    p->dst_rc = *dst;
    p->osd_rc = *osd;
    p->anything_changed = true;
}

static int get_target_size(struct render_backend *ctx, mpv_render_param *params,
                           int *out_w, int *out_h)
{
    int *sz = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_SIZE, NULL);
    if (!sz)
        return MPV_ERROR_INVALID_PARAMETER;

    *out_w = sz[0];
    *out_h = sz[1];
    return 0;
}

static int render(struct render_backend *ctx, mpv_render_param *params,
                  struct vo_frame *frame)
{
    struct priv *p = ctx->priv;

    int *sz = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_SIZE, NULL);
    char *fmt = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_FORMAT, NULL);
    size_t *stride = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_STRIDE, NULL);
    void *ptr = get_mpv_render_param(params, MPV_RENDER_PARAM_SW_POINTER, NULL);

    if (!sz || !fmt || !stride || !ptr)
        return MPV_ERROR_INVALID_PARAMETER;

    char *prev_fmt = mp_imgfmt_to_name(p->dst_params.imgfmt);
    if (strcmp(prev_fmt, fmt) != 0)
        p->anything_changed = true;

    if (sz[0] != p->dst_params.w || sz[1] != p->dst_params.h)
        p->anything_changed = true;

    if (p->anything_changed) {
        p->dst_params = (struct mp_image_params){
            .imgfmt = mp_imgfmt_from_name(bstr0(fmt)),
            .w = sz[0],
            .h = sz[1],
        };

        struct mp_imgfmt_desc desc = mp_imgfmt_get_desc(p->dst_params.imgfmt);
        if (!(desc.flags & MP_IMGFLAG_COLOR_RGB) ||
            !(desc.flags & (MP_IMGFLAG_TYPE_UINT | MP_IMGFLAG_TYPE_FLOAT)) ||
            (desc.flags & MP_IMGFLAG_TYPE_PAL8) ||
            !(desc.flags & MP_IMGFLAG_BYTE_ALIGNED) ||
            desc.num_planes != 1)
            return MPV_ERROR_UNSUPPORTED;

        mp_image_params_guess_csp(&p->dst_params);

        if (p->src_params.imgfmt && p->src_params.imgfmt != IMGFMT_DRMPRIME) {
            p->sws->src = p->src_params;
            p->sws->src.w = mp_rect_w(p->src_rc);
            p->sws->src.h = mp_rect_h(p->src_rc);

            p->sws->dst = p->dst_params;
            p->sws->dst.w = mp_rect_w(p->dst_rc);
            p->sws->dst.h = mp_rect_h(p->dst_rc);

            if (mp_sws_reinit(p->sws) < 0)
                return MPV_ERROR_UNSUPPORTED;
        }

        p->anything_changed = false;
    }

    struct mp_image wrap_img = {0};
    mp_image_set_params(&wrap_img, &p->dst_params);

    size_t bpp = wrap_img.fmt.bpp[0] / 8;
    if (!bpp || bpp * wrap_img.w > *stride || *stride % bpp)
        return MPV_ERROR_INVALID_PARAMETER;

    wrap_img.planes[0] = ptr;
    wrap_img.stride[0] = *stride;

    struct mp_image *img = frame->current;
    if (img) {
        assert(p->src_params.imgfmt);

        if (img->imgfmt == IMGFMT_DRMPRIME) {
            int dst_rk_fmt = dst_fmt_to_rk_format(fmt);
            if (try_rga_blit_drmprime(p, img, (uint8_t *)ptr, *stride,
                                      wrap_img.w, wrap_img.h, dst_rk_fmt)) {
                if (p->osd)
                    osd_draw_on_image(p->osd, p->osd_rc, img->pts, 0, &wrap_img);
                return 0;
            }

            /* Software fallback if RGA cannot handle this DRM_PRIME frame */
            struct mp_image *sw_img = mp_image_hw_download(img, p->hw_dl_pool);
            if (!sw_img) {
                mp_image_clear(&wrap_img, 0, 0, wrap_img.w, wrap_img.h);
                return MPV_ERROR_GENERIC;
            }
            p->sws->src = sw_img->params;
            p->sws->src.w = mp_rect_w(p->src_rc);
            p->sws->src.h = mp_rect_h(p->src_rc);
            p->sws->dst = p->dst_params;
            p->sws->dst.w = mp_rect_w(p->dst_rc);
            p->sws->dst.h = mp_rect_h(p->dst_rc);
            if (mp_sws_reinit(p->sws) < 0) {
                talloc_free(sw_img);
                mp_image_clear(&wrap_img, 0, 0, wrap_img.w, wrap_img.h);
                return MPV_ERROR_UNSUPPORTED;
            }
            mp_image_clear_rc_inv(&wrap_img, p->dst_rc);
            struct mp_image src = *sw_img;
            struct mp_rect src_rc = p->src_rc;
            src_rc.x0 = MP_ALIGN_DOWN(src_rc.x0, src.fmt.align_x);
            src_rc.y0 = MP_ALIGN_DOWN(src_rc.y0, src.fmt.align_y);
            mp_image_crop_rc(&src, src_rc);
            struct mp_image dst = wrap_img;
            mp_image_crop_rc(&dst, p->dst_rc);
            int sw_rc = mp_sws_scale(p->sws, &dst, &src);
            talloc_free(sw_img);
            if (sw_rc < 0) {
                mp_image_clear(&wrap_img, 0, 0, wrap_img.w, wrap_img.h);
                return MPV_ERROR_GENERIC;
            }
        } else {
            mp_image_clear_rc_inv(&wrap_img, p->dst_rc);

            struct mp_image src = *img;
            struct mp_rect src_rc = p->src_rc;
            src_rc.x0 = MP_ALIGN_DOWN(src_rc.x0, src.fmt.align_x);
            src_rc.y0 = MP_ALIGN_DOWN(src_rc.y0, src.fmt.align_y);
            mp_image_crop_rc(&src, src_rc);

            struct mp_image dst = wrap_img;
            mp_image_crop_rc(&dst, p->dst_rc);

            if (mp_sws_scale(p->sws, &dst, &src) < 0) {
                mp_image_clear(&wrap_img, 0, 0, wrap_img.w, wrap_img.h);
                return MPV_ERROR_GENERIC;
            }
        }
    } else {
        mp_image_clear(&wrap_img, 0, 0, wrap_img.w, wrap_img.h);
    }

    if (p->osd)
        osd_draw_on_image(p->osd, p->osd_rc, img ? img->pts : 0, 0, &wrap_img);

    return 0;
}

static void destroy(struct render_backend *ctx)
{
    struct priv *p = ctx->priv;
    if (!p)
        return;
    rga_release_bounce(p);
    if (p->rga_dl) {
        dlclose(p->rga_dl);
        p->rga_dl = NULL;
    }
    p->has_rga = false;
}

const struct render_backend_fns render_backend_sw = {
    .init = init,
    .check_format = check_format,
    .set_parameter = set_parameter,
    .reconfig = reconfig,
    .reset = reset,
    .update_external = update_external,
    .resize = resize,
    .get_target_size = get_target_size,
    .render = render,
    .destroy = destroy,
};

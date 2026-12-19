/* SPDX-License-Identifier: MIT */
/*
 * Pure-C GStreamer media worker (dlopen libgstreamer-1.0 / libgstapp-1.0)
 * Implements the same control socket + SHM video/audio protocol as of-mpv-worker
 * so <video> tags, bilibili/third-party apps, and openfalcon-video work on all
 * Youdao pen devices using firmware GStreamer codecs without requiring libmpv.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "openfalcon/mpv_worker_shm.h"

/* Must match openfalcon::OfAudioShmRing in include/openfalcon/host_audio_mixer.h */
#define OF_AUDIO_SHM_MAGIC       0x4F464155u /* "OFAU" */
#define OF_AUDIO_SHM_VERSION     1u
#define OF_AUDIO_SAMPLE_RATE     48000u
#define OF_AUDIO_CHANNELS        2u
#define OF_AUDIO_RING_FRAMES     8192u

typedef struct __attribute__((aligned(64))) OfAudioShmRingC {
    uint32_t magic;
    uint32_t version;
    uint32_t sampleRate;
    uint32_t channels;
    uint32_t capacityFrames;
    uint32_t active;
    uint32_t paused;
    uint32_t reserved0;
    __attribute__((aligned(64))) uint64_t writeFrame;
    __attribute__((aligned(64))) uint64_t readFrame;
    __attribute__((aligned(64))) int16_t pcm[OF_AUDIO_RING_FRAMES * OF_AUDIO_CHANNELS];
} OfAudioShmRingC;

typedef char of_assert_audio_write_off[(offsetof(OfAudioShmRingC, writeFrame) == 64) ? 1 : -1];
typedef char of_assert_audio_read_off[(offsetof(OfAudioShmRingC, readFrame) == 128) ? 1 : -1];
typedef char of_assert_audio_pcm_off[(offsetof(OfAudioShmRingC, pcm) == 192) ? 1 : -1];

/* Minimal ABI-stable GLib / GStreamer typedefs and constants */
typedef int gboolean;
typedef int gint;
typedef unsigned int guint;
typedef size_t gsize;
typedef int64_t gint64;
typedef uint64_t guint64;
typedef uint8_t guint8;
typedef double gdouble;
typedef void *gpointer;
typedef char gchar;

#define GST_STATE_VOID_PENDING 0
#define GST_STATE_NULL         1
#define GST_STATE_READY        2
#define GST_STATE_PAUSED       3
#define GST_STATE_PLAYING      4

#define GST_STATE_CHANGE_FAILURE    0
#define GST_STATE_CHANGE_SUCCESS    1
#define GST_STATE_CHANGE_ASYNC      2
#define GST_STATE_CHANGE_NO_PREROLL 3

#define GST_FORMAT_TIME 3

#define GST_SEEK_FLAG_FLUSH    (1 << 0)
#define GST_SEEK_FLAG_KEY_UNIT (1 << 2)
#define GST_SEEK_TYPE_NONE     0
#define GST_SEEK_TYPE_SET      1

#define GST_MESSAGE_EOS           (1u << 0)
#define GST_MESSAGE_ERROR         (1u << 1)
#define GST_MESSAGE_STATE_CHANGED (1u << 6)
#define GST_MESSAGE_ASYNC_DONE    (1u << 20)

#define GST_MAP_READ (1 << 0)
#define GST_SECOND   ((gint64)1000000000LL)

typedef struct GstMapInfoAbi {
    gpointer memory;
    gint flags;
    guint8 *data;
    gsize size;
    gsize maxsize;
    gpointer user_data[4];
    gpointer _gst_reserved[4];
    gpointer _extra_guard[8];
} GstMapInfoAbi;

typedef struct GstApi {
    void *h_glib;
    void *h_gobj;
    void *h_gst;
    void *h_gstapp;

    /* glib */
    void (*g_free)(gpointer mem);

    /* gobject */
    void (*g_object_set)(gpointer object, const gchar *first_property_name, ...);
    void (*g_object_unref)(gpointer object);
    gpointer (*g_object_class_find_property)(gpointer oclass, const gchar *property_name);
    unsigned long (*g_signal_connect_data)(gpointer instance, const gchar *detailed_signal,
                                           void (*c_handler)(void), gpointer data,
                                           void (*destroy_data)(gpointer, gpointer), gint connect_flags);

    /* gstreamer */
    gboolean (*gst_init_check)(int *argc, char ***argv, void **error);
    void (*gst_deinit)(void);
    gpointer (*gst_element_factory_make)(const gchar *factoryname, const gchar *name);
    gpointer (*gst_bin_new)(const gchar *name);
    void (*gst_bin_add_many)(gpointer bin, gpointer element_1, ...);
    gboolean (*gst_element_link_many)(gpointer element_1, gpointer element_2, ...);
    gpointer (*gst_element_get_static_pad)(gpointer element, const gchar *name);
    gpointer (*gst_ghost_pad_new)(const gchar *name, gpointer target);
    gboolean (*gst_element_add_pad)(gpointer element, gpointer pad);
    gint (*gst_element_set_state)(gpointer element, gint state);
    gint (*gst_element_get_state)(gpointer element, gint *state, gint *pending, guint64 timeout);
    gpointer (*gst_element_get_bus)(gpointer element);
    gboolean (*gst_element_query_position)(gpointer element, gint format, gint64 *cur);
    gboolean (*gst_element_query_duration)(gpointer element, gint format, gint64 *duration);
    gboolean (*gst_element_seek)(gpointer element, gdouble rate, gint format, gint flags,
                                 gint start_type, gint64 start, gint stop_type, gint64 stop);
    gpointer (*gst_bus_pop_filtered)(gpointer bus, guint types);
    gpointer (*gst_bus_pop)(gpointer bus);
    void (*gst_message_parse_error)(gpointer message, void **gerror, gchar **debug);
    void (*gst_mini_object_unref)(gpointer mini_object);
    gpointer (*gst_caps_from_string)(const gchar *string);
    gpointer (*gst_sample_get_buffer)(gpointer sample);
    gpointer (*gst_sample_get_caps)(gpointer sample);
    gpointer (*gst_caps_get_structure)(gpointer caps, guint index);
    gboolean (*gst_structure_get_int)(gpointer structure, const gchar *fieldname, gint *value);
    gboolean (*gst_buffer_map)(gpointer buffer, GstMapInfoAbi *info, gint flags);
    void (*gst_buffer_unmap)(gpointer buffer, GstMapInfoAbi *info);
    gpointer (*gst_pad_get_current_caps)(gpointer pad); /* optional */
    gpointer (*gst_structure_from_string)(const gchar *string, const gchar **end); /* optional */
    void (*gst_structure_free)(gpointer structure); /* optional */

    /* gstapp */
    void (*gst_app_sink_set_caps)(gpointer appsink, gpointer caps);
    void (*gst_app_sink_set_drop)(gpointer appsink, gboolean drop);
    void (*gst_app_sink_set_emit_signals)(gpointer appsink, gboolean emit);
    void (*gst_app_sink_set_max_buffers)(gpointer appsink, guint max);
    void (*gst_app_sink_set_wait_on_eos)(gpointer appsink, gboolean wait);
    gpointer (*gst_app_sink_try_pull_sample)(gpointer appsink, guint64 timeout);
} GstApi;

static void *dlopen_any(const char *a, const char *b, int flags) {
    void *h = dlopen(a, flags);
    if (!h && b) h = dlopen(b, flags);
    return h;
}

static int load_gst_api(GstApi *api) {
    memset(api, 0, sizeof(*api));
    const int flags = RTLD_LAZY | RTLD_GLOBAL;
    api->h_glib = dlopen_any("libglib-2.0.so.0", "libglib-2.0.so", flags);
    api->h_gobj = dlopen_any("libgobject-2.0.so.0", "libgobject-2.0.so", flags);
    api->h_gst = dlopen_any("libgstreamer-1.0.so.0", "libgstreamer-1.0.so", flags);
    api->h_gstapp = dlopen_any("libgstapp-1.0.so.0", "libgstapp-1.0.so", flags);
    if (!api->h_glib || !api->h_gobj || !api->h_gst || !api->h_gstapp) {
        return -1;
    }

#define LOAD_SYM(h, field, sym) \
    do { \
        api->field = dlsym(h, sym); \
        if (!api->field) return -1; \
    } while (0)

    LOAD_SYM(api->h_glib, g_free, "g_free");
    LOAD_SYM(api->h_gobj, g_object_set, "g_object_set");
    LOAD_SYM(api->h_gobj, g_object_unref, "g_object_unref");

    LOAD_SYM(api->h_gst, gst_init_check, "gst_init_check");
    LOAD_SYM(api->h_gst, gst_deinit, "gst_deinit");
    LOAD_SYM(api->h_gst, gst_element_factory_make, "gst_element_factory_make");
    LOAD_SYM(api->h_gst, gst_bin_new, "gst_bin_new");
    LOAD_SYM(api->h_gst, gst_bin_add_many, "gst_bin_add_many");
    LOAD_SYM(api->h_gst, gst_element_link_many, "gst_element_link_many");
    LOAD_SYM(api->h_gst, gst_element_get_static_pad, "gst_element_get_static_pad");
    LOAD_SYM(api->h_gst, gst_ghost_pad_new, "gst_ghost_pad_new");
    LOAD_SYM(api->h_gst, gst_element_add_pad, "gst_element_add_pad");
    LOAD_SYM(api->h_gst, gst_element_set_state, "gst_element_set_state");
    LOAD_SYM(api->h_gst, gst_element_get_state, "gst_element_get_state");
    LOAD_SYM(api->h_gst, gst_element_get_bus, "gst_element_get_bus");
    LOAD_SYM(api->h_gst, gst_element_query_position, "gst_element_query_position");
    LOAD_SYM(api->h_gst, gst_element_query_duration, "gst_element_query_duration");
    LOAD_SYM(api->h_gst, gst_element_seek, "gst_element_seek");
    LOAD_SYM(api->h_gst, gst_bus_pop_filtered, "gst_bus_pop_filtered");
    LOAD_SYM(api->h_gst, gst_bus_pop, "gst_bus_pop");
    LOAD_SYM(api->h_gst, gst_message_parse_error, "gst_message_parse_error");
    LOAD_SYM(api->h_gst, gst_mini_object_unref, "gst_mini_object_unref");
    LOAD_SYM(api->h_gst, gst_caps_from_string, "gst_caps_from_string");
    LOAD_SYM(api->h_gst, gst_sample_get_buffer, "gst_sample_get_buffer");
    LOAD_SYM(api->h_gst, gst_sample_get_caps, "gst_sample_get_caps");
    LOAD_SYM(api->h_gst, gst_caps_get_structure, "gst_caps_get_structure");
    LOAD_SYM(api->h_gst, gst_structure_get_int, "gst_structure_get_int");
    LOAD_SYM(api->h_gst, gst_buffer_map, "gst_buffer_map");
    LOAD_SYM(api->h_gst, gst_buffer_unmap, "gst_buffer_unmap");
    api->gst_pad_get_current_caps = dlsym(api->h_gst, "gst_pad_get_current_caps");
    api->g_object_class_find_property = dlsym(api->h_gobj, "g_object_class_find_property");
    api->g_signal_connect_data = dlsym(api->h_gobj, "g_signal_connect_data");
    api->gst_structure_from_string = dlsym(api->h_gst, "gst_structure_from_string");
    api->gst_structure_free = dlsym(api->h_gst, "gst_structure_free");

    LOAD_SYM(api->h_gstapp, gst_app_sink_set_caps, "gst_app_sink_set_caps");
    LOAD_SYM(api->h_gstapp, gst_app_sink_set_drop, "gst_app_sink_set_drop");
    LOAD_SYM(api->h_gstapp, gst_app_sink_set_emit_signals, "gst_app_sink_set_emit_signals");
    LOAD_SYM(api->h_gstapp, gst_app_sink_set_max_buffers, "gst_app_sink_set_max_buffers");
    LOAD_SYM(api->h_gstapp, gst_app_sink_set_wait_on_eos, "gst_app_sink_set_wait_on_eos");
    LOAD_SYM(api->h_gstapp, gst_app_sink_try_pull_sample, "gst_app_sink_try_pull_sample");
#undef LOAD_SYM
    return 0;
}

static int64_t now_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

typedef struct WorkerState {
    int ctrl_fd;
    pthread_mutex_t ctrl_mu;
    pthread_mutex_t state_mu;

    GstApi api;
    gpointer playbin;
    gpointer bus;
    gpointer vconv_sink_pad;
    gpointer vsink;
    gpointer asink;

    OfMpvVideoShmHeader *vshm;
    size_t vshm_bytes;
    OfAudioShmRingC *ashm;
    size_t ashm_bytes;

    volatile int quit;
    volatile int loaded_sent;
    volatile int has_media;
    int paused;
    int loop;
    double rate;
    double volume; /* 0..100 */
    int mute;
    double start_sec;
    int seek_start_pending;

    double cur_dur;
    int64_t cur_vw;
    int64_t cur_vh;
    double last_pos_val;
    int64_t last_pos_emit_ms;
    char active_uri[4096];

    pthread_t video_thread;
    int has_video_thread;
    pthread_t audio_thread;
    int has_audio_thread;
} WorkerState;

static void ctrl_printf(WorkerState *ws, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)((n < (int)sizeof(buf)) ? n : (int)sizeof(buf) - 1);
        pthread_mutex_lock(&ws->ctrl_mu);
        write_all(ws->ctrl_fd, buf, len);
        pthread_mutex_unlock(&ws->ctrl_mu);
    }
}

static void maybe_emit_meta(WorkerState *ws, double dur, int64_t vw, int64_t vh) {
    int emit = 0;
    pthread_mutex_lock(&ws->state_mu);
    if (dur > 0.0 && fabs(dur - ws->cur_dur) > 0.01) {
        ws->cur_dur = dur;
        emit = 1;
    }
    if (vw > 0 && vh > 0 && (vw != ws->cur_vw || vh != ws->cur_vh)) {
        ws->cur_vw = vw;
        ws->cur_vh = vh;
        emit = 1;
    }
    double out_d = ws->cur_dur;
    int64_t out_w = ws->cur_vw;
    int64_t out_h = ws->cur_vh;
    pthread_mutex_unlock(&ws->state_mu);
    if (emit) {
        ctrl_printf(ws, "META %.3f %lld %lld\n", out_d, (long long)out_w, (long long)out_h);
    }
}

static void write_video_sample_to_shm(WorkerState *ws, gpointer sample) {
    if (!ws->vshm || !sample) return;

    gpointer caps = ws->api.gst_sample_get_caps(sample);
    gpointer buf = ws->api.gst_sample_get_buffer(sample);
    if (!caps || !buf) return;

    gpointer st = ws->api.gst_caps_get_structure(caps, 0);
    if (!st) return;

    gint fw = 0, fh = 0;
    if (!ws->api.gst_structure_get_int(st, "width", &fw) ||
        !ws->api.gst_structure_get_int(st, "height", &fh) ||
        fw <= 0 || fh <= 0) {
        return;
    }

    GstMapInfoAbi map;
    memset(&map, 0, sizeof(map));
    if (!ws->api.gst_buffer_map(buf, &map, GST_MAP_READ)) {
        return;
    }
    if (!map.data || map.size < (size_t)fw * 4u) {
        ws->api.gst_buffer_unmap(buf, &map);
        return;
    }

    /* Check source dimensions before scaling for aspect-ratio metadata */
    int64_t src_w = fw, src_h = fh;
    if (ws->vconv_sink_pad && ws->api.gst_pad_get_current_caps) {
        gpointer scaps = ws->api.gst_pad_get_current_caps(ws->vconv_sink_pad);
        if (scaps) {
            gpointer sst = ws->api.gst_caps_get_structure(scaps, 0);
            if (sst) {
                gint sw = 0, sh = 0;
                if (ws->api.gst_structure_get_int(sst, "width", &sw) &&
                    ws->api.gst_structure_get_int(sst, "height", &sh) &&
                    sw > 0 && sh > 0) {
                    src_w = sw;
                    src_h = sh;
                }
            }
            ws->api.gst_mini_object_unref(scaps);
        }
    }
    maybe_emit_meta(ws, 0.0, src_w, src_h);

    OfMpvVideoShmHeader *hdr = ws->vshm;
    uint32_t dw = hdr->width;
    uint32_t dh = hdr->height;
    uint32_t dstride = hdr->stride;
    if (dw == 0 || dh == 0 || dstride < dw * 4u || hdr->slotBytes < dstride * dh) {
        ws->api.gst_buffer_unmap(buf, &map);
        return;
    }

    uint32_t cur_slot = __atomic_load_n(&hdr->activeSlot, __ATOMIC_ACQUIRE);
    uint32_t next_slot = (cur_slot == 0u) ? 1u : 0u;
    uint8_t *slot_base = (uint8_t *)(hdr + 1) + (size_t)next_slot * hdr->slotBytes;

    size_t src_stride = (map.size >= (size_t)fh * (size_t)fw * 4u)
                            ? (map.size / (size_t)fh)
                            : ((size_t)fw * 4u);
    if (src_stride < (size_t)fw * 4u) src_stride = (size_t)fw * 4u;

    /* Fill whole slot black if sizes don't match cleanly, otherwise copy BGRx -> opaque ARGB32 */
    if ((uint32_t)fw == dw && (uint32_t)fh == dh) {
        for (uint32_t y = 0; y < dh; ++y) {
            if ((size_t)(y + 1u) * src_stride > map.size + (src_stride - (size_t)fw * 4u)) break;
            const uint32_t *srow = (const uint32_t *)(map.data + (size_t)y * src_stride);
            uint32_t *drow = (uint32_t *)(slot_base + (size_t)y * dstride);
            for (uint32_t x = 0; x < dw; ++x) {
                drow[x] = srow[x] | 0xFF000000u;
            }
        }
    } else {
        /* Aspect-preserving nearest fit when sink caps weren't fixed by videoscale */
        for (uint32_t y = 0; y < dh; ++y) {
            uint32_t *drow = (uint32_t *)(slot_base + (size_t)y * dstride);
            for (uint32_t x = 0; x < dw; ++x) drow[x] = 0xFF000000u;
        }
        double sx_scale = (double)dw / (double)fw;
        double sy_scale = (double)dh / (double)fh;
        double scale = (sx_scale < sy_scale) ? sx_scale : sy_scale;
        uint32_t rw = (uint32_t)(fw * scale);
        uint32_t rh = (uint32_t)(fh * scale);
        if (rw < 1u) rw = 1u;
        if (rw > dw) rw = dw;
        if (rh < 1u) rh = 1u;
        if (rh > dh) rh = dh;
        uint32_t ox = (dw - rw) / 2u;
        uint32_t oy = (dh - rh) / 2u;
        for (uint32_t y = 0; y < rh; ++y) {
            uint32_t sy = (uint32_t)(((uint64_t)y * (uint64_t)fh) / rh);
            if (sy >= (uint32_t)fh) sy = (uint32_t)fh - 1u;
            const uint32_t *srow = (const uint32_t *)(map.data + (size_t)sy * src_stride);
            uint32_t *drow = (uint32_t *)(slot_base + (size_t)(oy + y) * dstride) + ox;
            for (uint32_t x = 0; x < rw; ++x) {
                uint32_t sx = (uint32_t)(((uint64_t)x * (uint64_t)fw) / rw);
                if (sx >= (uint32_t)fw) sx = (uint32_t)fw - 1u;
                drow[x] = srow[sx] | 0xFF000000u;
            }
        }
    }

    ws->api.gst_buffer_unmap(buf, &map);

    __atomic_store_n(&hdr->activeSlot, next_slot, __ATOMIC_RELEASE);
    uint64_t new_seq = hdr->frameSeq + 1u;
    __atomic_store_n(&hdr->frameSeq, new_seq, __ATOMIC_RELEASE);
    ctrl_printf(ws, "FRAME %llu\n", (unsigned long long)new_seq);
}

static void *video_pull_loop(void *arg) {
    WorkerState *ws = (WorkerState *)arg;
    while (!ws->quit) {
        if (!ws->vsink) {
            usleep(20000);
            continue;
        }
        gpointer sample = ws->api.gst_app_sink_try_pull_sample(ws->vsink, 50ULL * 1000000ULL);
        if (sample) {
            write_video_sample_to_shm(ws, sample);
            ws->api.gst_mini_object_unref(sample);
        }
    }
    return NULL;
}

static void push_audio_sample_to_shm(WorkerState *ws, gpointer sample) {
    OfAudioShmRingC *ring = ws->ashm;
    if (!ring || !sample) return;

    gpointer buf = ws->api.gst_sample_get_buffer(sample);
    if (!buf) return;

    GstMapInfoAbi map;
    memset(&map, 0, sizeof(map));
    if (!ws->api.gst_buffer_map(buf, &map, GST_MAP_READ)) {
        return;
    }
    if (!map.data || map.size < 4u) {
        ws->api.gst_buffer_unmap(buf, &map);
        return;
    }

    size_t total_frames = map.size / (OF_AUDIO_CHANNELS * sizeof(int16_t));
    const int16_t *src = (const int16_t *)map.data;

    __atomic_store_n(&ring->active, 1u, __ATOMIC_RELEASE);

    size_t pushed = 0;
    while (pushed < total_frames && !ws->quit) {
        pthread_mutex_lock(&ws->state_mu);
        double gain = ws->mute ? 0.0 : (ws->volume / 100.0);
        int is_paused = ws->paused;
        pthread_mutex_unlock(&ws->state_mu);

        __atomic_store_n(&ring->paused, is_paused ? 1u : 0u, __ATOMIC_RELEASE);
        if (is_paused) {
            usleep(5000);
            break;
        }

        uint64_t wf = __atomic_load_n(&ring->writeFrame, __ATOMIC_RELAXED);
        uint64_t rf = __atomic_load_n(&ring->readFrame, __ATOMIC_ACQUIRE);
        uint64_t used = (wf >= rf) ? (wf - rf) : 0;
        if (used >= ring->capacityFrames) {
            usleep(2000);
            continue;
        }
        size_t free_frames = (size_t)(ring->capacityFrames - used);
        size_t chunk = total_frames - pushed;
        if (chunk > free_frames) chunk = free_frames;

        for (size_t i = 0; i < chunk; ++i) {
            size_t slot = (size_t)((wf + i) % ring->capacityFrames);
            int32_t l = (int32_t)lrint((double)src[(pushed + i) * 2u] * gain);
            int32_t r = (int32_t)lrint((double)src[(pushed + i) * 2u + 1u] * gain);
            if (l > 32767) l = 32767;
            if (l < -32768) l = -32768;
            if (r > 32767) r = 32767;
            if (r < -32768) r = -32768;
            ring->pcm[slot * 2u] = (int16_t)l;
            ring->pcm[slot * 2u + 1u] = (int16_t)r;
        }
        __atomic_store_n(&ring->writeFrame, wf + chunk, __ATOMIC_RELEASE);
        pushed += chunk;
    }

    ws->api.gst_buffer_unmap(buf, &map);
}

static void *audio_pull_loop(void *arg) {
    WorkerState *ws = (WorkerState *)arg;
    while (!ws->quit) {
        if (!ws->asink || !ws->ashm) {
            usleep(20000);
            continue;
        }
        gpointer sample = ws->api.gst_app_sink_try_pull_sample(ws->asink, 50ULL * 1000000ULL);
        if (sample) {
            push_audio_sample_to_shm(ws, sample);
            ws->api.gst_mini_object_unref(sample);
        }
    }
    return NULL;
}

static void sync_non_shm_volume(WorkerState *ws) {
    if (!ws->playbin || ws->ashm) return;
    pthread_mutex_lock(&ws->state_mu);
    double vol = ws->volume / 100.0;
    int m = ws->mute;
    pthread_mutex_unlock(&ws->state_mu);
    if (vol < 0.0) vol = 0.0;
    if (vol > 1.0) vol = 1.0;
    ws->api.g_object_set(ws->playbin, "volume", (gdouble)vol, "mute", (gboolean)(m ? 1 : 0), NULL);
}

static int source_has_prop(WorkerState *ws, gpointer klass, const char *name) {
    if (!ws || !klass || !ws->api.g_object_class_find_property || !name) return 0;
    return ws->api.g_object_class_find_property(klass, name) != NULL;
}

static void on_playbin_source_setup(gpointer playbin, gpointer source, gpointer user_data) {
    (void)playbin;
    WorkerState *ws = (WorkerState *)user_data;
    if (!ws || !source || !ws->api.g_object_set) return;

    gpointer klass = *(gpointer *)source;
    if (source_has_prop(ws, klass, "ssl-strict")) {
        ws->api.g_object_set(source, "ssl-strict", (gboolean)0, NULL);
    }
    if (source_has_prop(ws, klass, "user-agent")) {
        const char *ua = "Mozilla/5.0 (X11; Linux aarch64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36";
        const char *envHdrs = getenv("OF_VIDEO_HEADERS");
        char customUa[1024];
        customUa[0] = '\0';
        if (envHdrs && *envHdrs) {
            const char *line = envHdrs;
            while (*line) {
                const char *nl = strchr(line, '\n');
                size_t len = nl ? (size_t)(nl - line) : strlen(line);
                if (len > 11 && strncasecmp(line, "User-Agent:", 11) == 0) {
                    const char *v = line + 11;
                    size_t vlen = len - 11;
                    while (vlen > 0 && (*v == ' ' || *v == '\t')) { ++v; --vlen; }
                    if (vlen >= sizeof(customUa)) vlen = sizeof(customUa) - 1;
                    memcpy(customUa, v, vlen);
                    customUa[vlen] = '\0';
                    ua = customUa;
                    break;
                }
                line = nl ? (nl + 1) : (line + len);
            }
        }
        ws->api.g_object_set(source, "user-agent", ua, NULL);
    }
    if (source_has_prop(ws, klass, "extra-headers") &&
        ws->api.gst_structure_from_string && ws->api.gst_structure_free) {
        const char *envHdrs = getenv("OF_VIDEO_HEADERS");
        int hasExplicitReferer = 0;
        char structBuf[4096];
        size_t pos = (size_t)snprintf(structBuf, sizeof(structBuf), "extra-headers");
        int extraCount = 0;
        if (envHdrs && *envHdrs) {
            const char *line = envHdrs;
            while (*line && pos + 64 < sizeof(structBuf)) {
                const char *nl = strchr(line, '\n');
                size_t len = nl ? (size_t)(nl - line) : strlen(line);
                const char *colon = (const char *)memchr(line, ':', len);
                if (colon && colon > line) {
                    size_t klen = (size_t)(colon - line);
                    const char *val = colon + 1;
                    size_t vlen = len - klen - 1;
                    while (vlen > 0 && (*val == ' ' || *val == '\t')) { ++val; --vlen; }
                    if (klen == 10 && strncasecmp(line, "User-Agent", 10) == 0) {
                        /* Already applied via user-agent property */
                    } else if (vlen > 0 && pos + klen + vlen + 16 < sizeof(structBuf)) {
                        if (klen == 7 && strncasecmp(line, "Referer", 7) == 0) {
                            hasExplicitReferer = 1;
                        }
                        pos += (size_t)snprintf(structBuf + pos, sizeof(structBuf) - pos, ", ");
                        memcpy(structBuf + pos, line, klen);
                        pos += klen;
                        pos += (size_t)snprintf(structBuf + pos, sizeof(structBuf) - pos, "=(string)\"");
                        for (size_t i = 0; i < vlen && pos + 4 < sizeof(structBuf); ++i) {
                            char c = val[i];
                            if (c == '"' || c == '\\') structBuf[pos++] = '\\';
                            structBuf[pos++] = c;
                        }
                        structBuf[pos++] = '"';
                        structBuf[pos] = '\0';
                        ++extraCount;
                    }
                }
                line = nl ? (nl + 1) : (line + len);
            }
        }
        if (!hasExplicitReferer) {
            char uri_copy[4096];
            pthread_mutex_lock(&ws->state_mu);
            snprintf(uri_copy, sizeof(uri_copy), "%s", ws->active_uri);
            pthread_mutex_unlock(&ws->state_mu);
            if (strstr(uri_copy, "bilivideo.") || strstr(uri_copy, "bilibili.") ||
                strstr(uri_copy, "hdslb.") || strstr(uri_copy, "akamaized.")) {
                if (pos + 64 < sizeof(structBuf)) {
                    snprintf(structBuf + pos, sizeof(structBuf) - pos,
                             ", Referer=(string)\"https://www.bilibili.com/\"");
                    ++extraCount;
                }
            }
        }
        if (extraCount > 0) {
            gpointer hdrs = ws->api.gst_structure_from_string(structBuf, NULL);
            if (hdrs) {
                ws->api.g_object_set(source, "extra-headers", hdrs, NULL);
                ws->api.gst_structure_free(hdrs);
            }
        }
    }
}

static void apply_seek_and_rate(WorkerState *ws, double sec, double rate) {
    if (!ws->playbin) return;
    if (sec < 0.0) sec = 0.0;
    if (rate < 0.25) rate = 0.25;
    if (rate > 4.0) rate = 4.0;
    gint64 pos_ns = (gint64)(sec * (double)GST_SECOND);
    (void)ws->api.gst_element_seek(
        ws->playbin,
        (gdouble)rate,
        GST_FORMAT_TIME,
        GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT,
        GST_SEEK_TYPE_SET,
        pos_ns,
        GST_SEEK_TYPE_NONE,
        -1);
}

static void handle_ctrl_line(WorkerState *ws, char *line) {
    if (!line || !*line) return;
    if (strcmp(line, "QUIT") == 0) {
        ws->quit = 1;
        return;
    }
    if (strncmp(line, "LOAD ", 5) == 0) {
        char *p = line + 5;
        double start_sec = strtod(p, &p);
        long loop_flag = strtol(p, &p, 10);
        double rate = strtod(p, &p);
        double vol = strtod(p, &p);
        long mute_flag = strtol(p, &p, 10);
        while (*p == ' ') ++p;
        if (!*p) return;

        if (rate < 0.25) rate = 1.0;
        if (vol < 0.0) vol = 0.0;
        if (vol > 100.0) vol = 100.0;

        char uri_buf[4096];
        if (strstr(p, "://")) {
            snprintf(uri_buf, sizeof(uri_buf), "%s", p);
        } else {
            snprintf(uri_buf, sizeof(uri_buf), "file://%s", p);
        }

        ws->api.gst_element_set_state(ws->playbin, GST_STATE_READY);

        pthread_mutex_lock(&ws->state_mu);
        ws->cur_dur = 0.0;
        ws->cur_vw = 0;
        ws->cur_vh = 0;
        ws->last_pos_val = -1.0;
        ws->last_pos_emit_ms = 0;
        ws->loaded_sent = 0;
        ws->has_media = 1;
        ws->paused = 0;
        ws->loop = loop_flag ? 1 : 0;
        ws->rate = rate;
        ws->volume = vol;
        ws->mute = mute_flag ? 1 : 0;
        ws->start_sec = (start_sec > 0.05) ? start_sec : 0.0;
        ws->seek_start_pending = (start_sec > 0.05 || fabs(rate - 1.0) > 0.01) ? 1 : 0;
        snprintf(ws->active_uri, sizeof(ws->active_uri), "%s", uri_buf);
        pthread_mutex_unlock(&ws->state_mu);

        if (ws->ashm) {
            __atomic_store_n(&ws->ashm->paused, 0u, __ATOMIC_RELEASE);
        } else {
            sync_non_shm_volume(ws);
        }

        ws->api.g_object_set(ws->playbin, "uri", uri_buf, NULL);
        gint ret = ws->api.gst_element_set_state(ws->playbin, GST_STATE_PLAYING);
        if (ret == GST_STATE_CHANGE_FAILURE) {
            ctrl_printf(ws, "ERR gst_element_set_state PLAYING failed\n");
        }
        return;
    }
    if (strncmp(line, "PAUSE ", 6) == 0) {
        int pval = (atoi(line + 6) != 0) ? 1 : 0;
        pthread_mutex_lock(&ws->state_mu);
        ws->paused = pval;
        int has_media = ws->has_media;
        pthread_mutex_unlock(&ws->state_mu);
        if (ws->ashm) {
            __atomic_store_n(&ws->ashm->paused, pval ? 1u : 0u, __ATOMIC_RELEASE);
        }
        if (has_media && ws->playbin) {
            ws->api.gst_element_set_state(ws->playbin, pval ? GST_STATE_PAUSED : GST_STATE_PLAYING);
        }
        return;
    }
    if (strncmp(line, "SEEK ", 5) == 0) {
        double sec = strtod(line + 5, NULL);
        if (sec < 0.0) sec = 0.0;
        pthread_mutex_lock(&ws->state_mu);
        double r = ws->rate;
        ws->last_pos_emit_ms = 0;
        pthread_mutex_unlock(&ws->state_mu);
        apply_seek_and_rate(ws, sec, r);
        return;
    }
    if (strncmp(line, "SPEED ", 6) == 0) {
        double r = strtod(line + 6, NULL);
        if (r < 0.25) r = 0.25;
        if (r > 4.0) r = 4.0;
        pthread_mutex_lock(&ws->state_mu);
        ws->rate = r;
        int has_media = ws->has_media;
        pthread_mutex_unlock(&ws->state_mu);
        if (has_media && ws->playbin) {
            gint64 cur_ns = 0;
            double sec = 0.0;
            if (ws->api.gst_element_query_position(ws->playbin, GST_FORMAT_TIME, &cur_ns) && cur_ns > 0) {
                sec = (double)cur_ns / (double)GST_SECOND;
            }
            apply_seek_and_rate(ws, sec, r);
        }
        return;
    }
    if (strncmp(line, "VOL ", 4) == 0) {
        double v = strtod(line + 4, NULL);
        if (v < 0.0) v = 0.0;
        if (v > 100.0) v = 100.0;
        pthread_mutex_lock(&ws->state_mu);
        ws->volume = v;
        pthread_mutex_unlock(&ws->state_mu);
        sync_non_shm_volume(ws);
        return;
    }
    if (strncmp(line, "MUTE ", 5) == 0) {
        int m = (atoi(line + 5) != 0) ? 1 : 0;
        pthread_mutex_lock(&ws->state_mu);
        ws->mute = m;
        pthread_mutex_unlock(&ws->state_mu);
        sync_non_shm_volume(ws);
        return;
    }
    if (strncmp(line, "LOOP ", 5) == 0) {
        int lp = (atoi(line + 5) != 0) ? 1 : 0;
        pthread_mutex_lock(&ws->state_mu);
        ws->loop = lp;
        pthread_mutex_unlock(&ws->state_mu);
        return;
    }
}

static void pump_gst_bus_and_pos(WorkerState *ws) {
    if (!ws->bus) return;

    for (;;) {
        gpointer msg = ws->api.gst_bus_pop_filtered(ws->bus, GST_MESSAGE_ERROR);
        if (!msg) break;
        gchar *dbg = NULL;
        ws->api.gst_message_parse_error(msg, NULL, &dbg);
        ctrl_printf(ws, "ERR %s\n", dbg ? dbg : "GStreamer playback error");
        if (dbg) ws->api.g_free(dbg);
        ws->api.gst_mini_object_unref(msg);
    }

    for (;;) {
        gpointer msg = ws->api.gst_bus_pop_filtered(ws->bus, GST_MESSAGE_EOS);
        if (!msg) break;
        ws->api.gst_mini_object_unref(msg);
        pthread_mutex_lock(&ws->state_mu);
        int do_loop = ws->loop;
        double rate = ws->rate;
        pthread_mutex_unlock(&ws->state_mu);
        if (do_loop) {
            apply_seek_and_rate(ws, 0.0, rate);
            ws->api.gst_element_set_state(ws->playbin, GST_STATE_PLAYING);
        } else {
            ws->has_media = 0;
            if (ws->ashm) {
                __atomic_store_n(&ws->ashm->active, 0u, __ATOMIC_RELEASE);
            }
            ctrl_printf(ws, "EOF\n");
        }
    }

    for (;;) {
        gpointer msg = ws->api.gst_bus_pop(ws->bus);
        if (!msg) break;
        ws->api.gst_mini_object_unref(msg);
    }

    if (!ws->has_media) return;

    gint st = GST_STATE_NULL;
    gint pending = GST_STATE_VOID_PENDING;
    gint gsr = ws->api.gst_element_get_state(ws->playbin, &st, &pending, 0);
    if ((gsr == GST_STATE_CHANGE_SUCCESS || gsr == GST_STATE_CHANGE_NO_PREROLL) &&
        (st == GST_STATE_PAUSED || st == GST_STATE_PLAYING)) {
        if (!ws->loaded_sent) {
            ws->loaded_sent = 1;
            ctrl_printf(ws, "LOADED\n");
        }
        if (ws->seek_start_pending) {
            pthread_mutex_lock(&ws->state_mu);
            double s = ws->start_sec;
            double r = ws->rate;
            ws->seek_start_pending = 0;
            pthread_mutex_unlock(&ws->state_mu);
            apply_seek_and_rate(ws, s, r);
        }
    }

    gint64 dur_ns = 0;
    if (ws->api.gst_element_query_duration(ws->playbin, GST_FORMAT_TIME, &dur_ns) && dur_ns > 0) {
        maybe_emit_meta(ws, (double)dur_ns / (double)GST_SECOND, 0, 0);
    }

    int64_t now = now_monotonic_ms();
    if (now - ws->last_pos_emit_ms >= 200) {
        gint64 pos_ns = 0;
        if (ws->api.gst_element_query_position(ws->playbin, GST_FORMAT_TIME, &pos_ns) && pos_ns >= 0) {
            double sec = (double)pos_ns / (double)GST_SECOND;
            if (fabs(sec - ws->last_pos_val) >= 0.05) {
                ws->last_pos_val = sec;
                ws->last_pos_emit_ms = now;
                ctrl_printf(ws, "POS %.3f\n", sec);
            }
        }
    }
}

static gpointer build_video_bin(WorkerState *ws) {
    if (!ws->vshm) return NULL;
    gpointer bin = ws->api.gst_bin_new("of_video_bin");
    gpointer conv = ws->api.gst_element_factory_make("videoconvert", NULL);
    gpointer scale = ws->api.gst_element_factory_make("videoscale", NULL);
    gpointer sink = ws->api.gst_element_factory_make("appsink", "of_vsink");
    if (!bin || !conv || !scale || !sink) {
        if (bin) ws->api.g_object_unref(bin);
        if (conv) ws->api.g_object_unref(conv);
        if (scale) ws->api.g_object_unref(scale);
        if (sink) ws->api.g_object_unref(sink);
        return NULL;
    }

    ws->api.g_object_set(scale, "add-borders", (gboolean)1, NULL);

    char caps_str[256];
    snprintf(caps_str, sizeof(caps_str),
             "video/x-raw,format=BGRx,width=%u,height=%u,pixel-aspect-ratio=1/1",
             ws->vshm->width, ws->vshm->height);
    gpointer caps = ws->api.gst_caps_from_string(caps_str);
    if (caps) {
        ws->api.gst_app_sink_set_caps(sink, caps);
        ws->api.gst_mini_object_unref(caps);
    }
    ws->api.gst_app_sink_set_emit_signals(sink, 0);
    ws->api.gst_app_sink_set_drop(sink, 1);
    ws->api.gst_app_sink_set_max_buffers(sink, 2u);
    ws->api.gst_app_sink_set_wait_on_eos(sink, 0);
    ws->api.g_object_set(sink, "sync", (gboolean)1, NULL);

    ws->api.gst_bin_add_many(bin, conv, scale, sink, NULL);
    if (!ws->api.gst_element_link_many(conv, scale, sink, NULL)) {
        ws->api.g_object_unref(bin);
        return NULL;
    }

    gpointer pad = ws->api.gst_element_get_static_pad(conv, "sink");
    if (!pad) {
        ws->api.g_object_unref(bin);
        return NULL;
    }
    ws->vconv_sink_pad = pad;
    gpointer ghost = ws->api.gst_ghost_pad_new("sink", pad);
    ws->api.gst_element_add_pad(bin, ghost);

    ws->vsink = sink;
    return bin;
}

static gpointer build_audio_bin(WorkerState *ws) {
    if (!ws->ashm) return NULL;
    gpointer bin = ws->api.gst_bin_new("of_audio_bin");
    gpointer conv = ws->api.gst_element_factory_make("audioconvert", NULL);
    gpointer resamp = ws->api.gst_element_factory_make("audioresample", NULL);
    gpointer sink = ws->api.gst_element_factory_make("appsink", "of_asink");
    if (!bin || !conv || !resamp || !sink) {
        if (bin) ws->api.g_object_unref(bin);
        if (conv) ws->api.g_object_unref(conv);
        if (resamp) ws->api.g_object_unref(resamp);
        if (sink) ws->api.g_object_unref(sink);
        return NULL;
    }

    gpointer caps = ws->api.gst_caps_from_string(
        "audio/x-raw,format=S16LE,channels=2,rate=48000,layout=interleaved");
    if (caps) {
        ws->api.gst_app_sink_set_caps(sink, caps);
        ws->api.gst_mini_object_unref(caps);
    }
    ws->api.gst_app_sink_set_emit_signals(sink, 0);
    ws->api.gst_app_sink_set_drop(sink, 0);
    ws->api.gst_app_sink_set_max_buffers(sink, 8u);
    ws->api.gst_app_sink_set_wait_on_eos(sink, 0);
    ws->api.g_object_set(sink, "sync", (gboolean)1, NULL);

    ws->api.gst_bin_add_many(bin, conv, resamp, sink, NULL);
    if (!ws->api.gst_element_link_many(conv, resamp, sink, NULL)) {
        ws->api.g_object_unref(bin);
        return NULL;
    }

    gpointer pad = ws->api.gst_element_get_static_pad(conv, "sink");
    if (!pad) {
        ws->api.g_object_unref(bin);
        return NULL;
    }
    gpointer ghost = ws->api.gst_ghost_pad_new("sink", pad);
    ws->api.gst_element_add_pad(bin, ghost);
    ws->api.g_object_unref(pad);

    ws->asink = sink;
    return bin;
}

int main(void) {
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
    (void)signal(SIGPIPE, SIG_IGN);
    (void)setlocale(LC_NUMERIC, "C");

    const char *ctrl_env = getenv("OPENFALCON_MPV_CTRL_FD");
    if (!ctrl_env || !ctrl_env[0]) return 2;
    int ctrl_fd = atoi(ctrl_env);
    if (ctrl_fd < 0) return 2;

    OfMpvVideoShmHeader *vshm = NULL;
    size_t vshm_bytes = 0;
    const char *vfd_env = getenv("OPENFALCON_MPV_VIDEO_SHM_FD");
    if (vfd_env && vfd_env[0]) {
        int vfd = atoi(vfd_env);
        if (vfd >= 0) {
            void *hdr_map = mmap(NULL, sizeof(OfMpvVideoShmHeader), PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0);
            if (hdr_map != MAP_FAILED) {
                OfMpvVideoShmHeader tmp;
                memcpy(&tmp, hdr_map, sizeof(tmp));
                munmap(hdr_map, sizeof(OfMpvVideoShmHeader));
                if (tmp.magic == OF_MPV_VIDEO_SHM_MAGIC &&
                    tmp.version == OF_MPV_VIDEO_SHM_VERSION &&
                    tmp.width > 0 && tmp.height > 0 && tmp.slotBytes >= tmp.width * 4u) {
                    vshm_bytes = sizeof(OfMpvVideoShmHeader) + (size_t)tmp.slotBytes * 2u;
                    void *full_map = mmap(NULL, vshm_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, 0);
                    if (full_map != MAP_FAILED) {
                        vshm = (OfMpvVideoShmHeader *)full_map;
                    }
                }
            }
        }
    }

    OfAudioShmRingC *ashm = NULL;
    size_t ashm_bytes = 0;
    const char *afd_env = getenv("OPENFALCON_AUDIO_SHM_FD");
    if (afd_env && afd_env[0]) {
        int afd = atoi(afd_env);
        if (afd >= 0) {
            ashm_bytes = sizeof(OfAudioShmRingC);
            void *amap = mmap(NULL, ashm_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, afd, 0);
            if (amap != MAP_FAILED) {
                OfAudioShmRingC *cand = (OfAudioShmRingC *)amap;
                if (cand->magic == OF_AUDIO_SHM_MAGIC && cand->version == OF_AUDIO_SHM_VERSION &&
                    cand->capacityFrames == OF_AUDIO_RING_FRAMES) {
                    ashm = cand;
                } else {
                    munmap(amap, ashm_bytes);
                    ashm_bytes = 0;
                }
            }
        }
    }

    WorkerState ws;
    memset(&ws, 0, sizeof(ws));
    ws.ctrl_fd = ctrl_fd;
    pthread_mutex_init(&ws.ctrl_mu, NULL);
    pthread_mutex_init(&ws.state_mu, NULL);
    ws.vshm = vshm;
    ws.vshm_bytes = vshm_bytes;
    ws.ashm = ashm;
    ws.ashm_bytes = ashm_bytes;
    ws.rate = 1.0;
    ws.volume = 100.0;
    ws.last_pos_val = -1.0;

    if (load_gst_api(&ws.api) != 0) {
        const char *dlerr = dlerror();
        ctrl_printf(&ws, "ERR dlopen GStreamer failed: %s\n", dlerr ? dlerr : "unknown");
        if (ashm) munmap(ashm, ashm_bytes);
        if (vshm) munmap(vshm, vshm_bytes);
        return 3;
    }

    if (!ws.api.gst_init_check(NULL, NULL, NULL)) {
        ctrl_printf(&ws, "ERR gst_init_check failed\n");
        if (ashm) munmap(ashm, ashm_bytes);
        if (vshm) munmap(vshm, vshm_bytes);
        return 4;
    }

    ws.playbin = ws.api.gst_element_factory_make("playbin", "of_playbin");
    if (!ws.playbin) {
        ctrl_printf(&ws, "ERR playbin creation failed\n");
        if (ashm) munmap(ashm, ashm_bytes);
        if (vshm) munmap(vshm, vshm_bytes);
        return 5;
    }

    gpointer vbin = build_video_bin(&ws);
    if (vbin) {
        ws.api.g_object_set(ws.playbin, "video-sink", vbin, NULL);
    }
    gpointer abin = build_audio_bin(&ws);
    if (abin) {
        ws.api.g_object_set(ws.playbin, "audio-sink", abin, NULL);
    }
    if (ws.api.g_signal_connect_data) {
        ws.api.g_signal_connect_data(
            ws.playbin, "source-setup", (void (*)(void))on_playbin_source_setup, &ws, NULL, 0);
    }
    ws.bus = ws.api.gst_element_get_bus(ws.playbin);

    if (ws.vsink && pthread_create(&ws.video_thread, NULL, video_pull_loop, &ws) == 0) {
        ws.has_video_thread = 1;
    }
    if (ws.asink && pthread_create(&ws.audio_thread, NULL, audio_pull_loop, &ws) == 0) {
        ws.has_audio_thread = 1;
    }

    set_nonblock(ctrl_fd);
    ctrl_printf(&ws, "READY\n");

    char cmd_buf[4096];
    size_t cmd_len = 0;

    while (!ws.quit) {
        struct pollfd pfd;
        pfd.fd = ctrl_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, 50);
        if (pr < 0 && errno == EINTR) continue;

        if (pfd.revents & POLLIN) {
            for (;;) {
                if (cmd_len >= sizeof(cmd_buf) - 1) cmd_len = 0;
                ssize_t n = read(ctrl_fd, cmd_buf + cmd_len, sizeof(cmd_buf) - 1 - cmd_len);
                if (n > 0) {
                    cmd_len += (size_t)n;
                    cmd_buf[cmd_len] = '\0';
                    char *start = cmd_buf;
                    for (;;) {
                        char *nl = strchr(start, '\n');
                        if (!nl) break;
                        *nl = '\0';
                        if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
                        handle_ctrl_line(&ws, start);
                        start = nl + 1;
                    }
                    size_t rem = strlen(start);
                    if (rem > 0 && start != cmd_buf) {
                        memmove(cmd_buf, start, rem);
                    }
                    cmd_len = rem;
                } else if (n == 0) {
                    ws.quit = 1;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    break;
                }
            }
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            ws.quit = 1;
        }

        pump_gst_bus_and_pos(&ws);
    }

    if (ws.ashm) {
        __atomic_store_n(&ws.ashm->active, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&ws.ashm->paused, 0u, __ATOMIC_RELEASE);
    }
    if (ws.playbin) {
        ws.api.gst_element_set_state(ws.playbin, GST_STATE_NULL);
    }
    if (ws.has_video_thread) pthread_join(ws.video_thread, NULL);
    if (ws.has_audio_thread) pthread_join(ws.audio_thread, NULL);

    if (ws.vconv_sink_pad) ws.api.g_object_unref(ws.vconv_sink_pad);
    if (ws.bus) ws.api.g_object_unref(ws.bus);
    if (ws.playbin) ws.api.g_object_unref(ws.playbin);
    if (ashm) munmap(ashm, ashm_bytes);
    if (vshm) munmap(vshm, vshm_bytes);
    pthread_mutex_destroy(&ws.state_mu);
    pthread_mutex_destroy(&ws.ctrl_mu);
    return 0;
}
